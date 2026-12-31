/**
 ******************************************************************************
 * @file    bf_svc_cua_upgrade.c
 * @brief   BF-761 CUA 原子热升级与回滚引擎（5715 tool.cua.upgrade）：
 *          - SHA-256 0 容错校验 + pre-flip --version 冒烟；
 *          - macOS 严格 TeamIdentifier 验签守卫（未签/异签拒切并返 host_app_update）；
 *          - POSIX symlink 原子 rename / Windows NTFS junction 切换 + prev 一键回滚；
 *          - 经 BF_TOPIC_TOOL_STATE 推送 cua_upgrade_progress 进度事件。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.cua.upg"

#include "bf_svc_cua_mgr_priv.h"
#include "common/bf_jbuf.h"
#include "svc/push/bf_svc_push.h"

#include <dm/codec.h>
#include <dm/crypto.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/proc_ext.h>
#include <dm.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>

void bf__cua_emit_upgrade_progress(dm_in const char *pcState, dm_in uint32 u32Pct,
                                   dm_in const char *pcVersion, dm_in const char *pcDetail)
{
  bf_jbuf_st stB;

  if (DM_OK != bf_jbuf_init(&stB, 256u, DM_MEM_TAG_SCENARIO))
  {
    return;
  }
  (void)bf_jbuf_append_s(&stB, "{\"kind\":\"cua_upgrade_progress\",\"state\":");
  (void)bf_jbuf_append_json_str(&stB, (NULL != pcState) ? pcState : "idle");
  (void)bf_jbuf_append_s(&stB, ",\"pct\":");
  (void)bf_jbuf_append_u64(&stB, (uint64)u32Pct);
  (void)bf_jbuf_append_s(&stB, ",\"version\":");
  (void)bf_jbuf_append_json_str(&stB, (NULL != pcVersion) ? pcVersion : "");
  (void)bf_jbuf_append_s(&stB, ",\"detail\":");
  (void)bf_jbuf_append_json_str(&stB, (NULL != pcDetail) ? pcDetail : "");
  (void)bf_jbuf_append_s(&stB, "}");
  (void)push_emit(BF_CUA_TOPIC_TOOL_STATE, "cua_upgrade_progress",
                  (NULL != stB.pcBuf) ? stB.pcBuf : "{}", (uint32)stB.uLen);
  bf_jbuf_fini(&stB);
}

static bool_t bf__cua_readlink_target(dm_in const char *pcLinkPath, dm_out char *pcOut,
                                      dm_in size_t uCap)
{
  dm_fs_st stReq;
  bool_t bOk = DM_FALSE;

  pcOut[0] = '\0';
  memset(&stReq, 0, sizeof(stReq));
  if ((0 == dm_fs_readlink(NULL, &stReq, pcLinkPath, NULL)) && (NULL != stReq.ptr))
  {
    bf_str_copy(pcOut, uCap, (const char *)stReq.ptr);
    bOk = ('\0' != pcOut[0]) ? DM_TRUE : DM_FALSE;
  }
  dm_fs_req_cleanup(&stReq);
  return bOk;
}

static int bf__cua_atomic_swap_link(dm_in const char *pcSidecarRoot, dm_in const char *pcLinkName,
                                    dm_in const char *pcTargetDir)
{
  char acLink[BF_CUA_PATH_CAP];
  char acTmp[BF_CUA_PATH_CAP];
  dm_fs_st stReq;
  int iFlags = (DM_TRUE == bf__cua_is_windows()) ? DM_FS_SYMLINK_JUNCTION : 0;
  int iRc = 0;

  (void)snprintf(acLink, sizeof(acLink), "%s/%s", pcSidecarRoot, pcLinkName);
  (void)snprintf(acTmp, sizeof(acTmp), "%s/.%s.tmp.%llu", pcSidecarRoot, pcLinkName,
                 (unsigned long long)dm_os_getpid());
  memset(&stReq, 0, sizeof(stReq));
  (void)dm_fs_unlink(NULL, &stReq, acTmp, NULL);
  dm_fs_req_cleanup(&stReq);

  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_fs_symlink(NULL, &stReq, pcTargetDir, acTmp, iFlags, NULL);
  dm_fs_req_cleanup(&stReq);
  if (0 != iRc)
  {
    return DM_IO;
  }

  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_fs_rename(NULL, &stReq, acTmp, acLink, NULL);
  dm_fs_req_cleanup(&stReq);
  if (0 != iRc)
  {
    /* Windows NTFS junction replacement fallback: remove old junction then rename */
    memset(&stReq, 0, sizeof(stReq));
    (void)dm_fs_rmdir(NULL, &stReq, acLink, NULL);
    dm_fs_req_cleanup(&stReq);
    memset(&stReq, 0, sizeof(stReq));
    (void)dm_fs_unlink(NULL, &stReq, acLink, NULL);
    dm_fs_req_cleanup(&stReq);
    memset(&stReq, 0, sizeof(stReq));
    iRc = dm_fs_rename(NULL, &stReq, acTmp, acLink, NULL);
    dm_fs_req_cleanup(&stReq);
    if (0 != iRc)
    {
      memset(&stReq, 0, sizeof(stReq));
      (void)dm_fs_unlink(NULL, &stReq, acTmp, NULL);
      dm_fs_req_cleanup(&stReq);
      return DM_IO;
    }
  }
  return DM_OK;
}

static void bf__cua_save_prev_snapshot(dm_in const char *pcSidecarRoot, dm_out char *pcPrevVerOut,
                                       dm_in size_t uPrevVerCap)
{
  char acCurLink[BF_CUA_PATH_CAP];
  char acCurTarget[BF_CUA_PATH_CAP];
  char acCurShaPath[BF_CUA_PATH_CAP];
  char acCurVerPath[BF_CUA_PATH_CAP];
  char acPrevShaPath[BF_CUA_PATH_CAP];
  char acPrevVerPath[BF_CUA_PATH_CAP];
  char acSha[80];

  pcPrevVerOut[0] = '\0';
  (void)snprintf(acCurLink, sizeof(acCurLink), "%s/current", pcSidecarRoot);
  (void)snprintf(acCurShaPath, sizeof(acCurShaPath), "%s/current.sha256", pcSidecarRoot);
  (void)snprintf(acCurVerPath, sizeof(acCurVerPath), "%s/current.version", pcSidecarRoot);
  (void)snprintf(acPrevShaPath, sizeof(acPrevShaPath), "%s/prev.sha256", pcSidecarRoot);
  (void)snprintf(acPrevVerPath, sizeof(acPrevVerPath), "%s/prev.version", pcSidecarRoot);

  if (DM_FALSE == bf__cua_readlink_target(acCurLink, acCurTarget, sizeof(acCurTarget)))
  {
    return;
  }
  (void)bf__cua_atomic_swap_link(pcSidecarRoot, "prev", acCurTarget);
  if (DM_TRUE == bf__cua_read_trimmed(acCurShaPath, acSha, sizeof(acSha)))
  {
    (void)dm_fs_write_atomic(acPrevShaPath, acSha, strlen(acSha), 0644);
  }
  if (DM_TRUE == bf__cua_read_trimmed(acCurVerPath, pcPrevVerOut, uPrevVerCap))
  {
    (void)dm_fs_write_atomic(acPrevVerPath, pcPrevVerOut, strlen(pcPrevVerOut), 0644);
  }
}

static bool_t bf__cua_is_regular_nosymlink(dm_in const char *pcPath, dm_out bool_t *pbIsSymlinkOut)
{
  dm_fs_st stReq;
  uint64 u64Mode = 0u;
  uint64 u64Sz = 0u;
  bool_t bOk = DM_FALSE;

  if (NULL != pbIsSymlinkOut)
  {
    *pbIsSymlinkOut = DM_FALSE;
  }
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_FALSE;
  }
  memset(&stReq, 0, sizeof(stReq));
  if (0 == dm_fs_lstat(NULL, &stReq, pcPath, NULL))
  {
    u64Mode = (uint64)stReq.statbuf.st_mode & 0xF000u;
    u64Sz = (uint64)stReq.statbuf.st_size;
    if ((0xA000u == u64Mode) && (NULL != pbIsSymlinkOut))
    {
      *pbIsSymlinkOut = DM_TRUE;
    }
    if ((0x8000u == u64Mode) && (u64Sz >= 16u) && (u64Sz <= (256u * 1024u * 1024u)))
    {
      bOk = DM_TRUE;
    }
  }
  dm_fs_req_cleanup(&stReq);
  return bOk;
}

static bool_t bf__cua_hex_to_bytes(dm_in const char *pcHex, dm_out uint8 *pu8Out,
                                   dm_in size_t uOutLen)
{
  size_t uHexLen = 0u;
  size_t uDecoded = uOutLen;

  if ((NULL == pcHex) || (NULL == pu8Out))
  {
    return DM_FALSE;
  }
  uHexLen = strlen(pcHex);
  if (uHexLen != (uOutLen * 2u))
  {
    return DM_FALSE;
  }
  if ((DM_OK != dm_hex_decode(pcHex, uHexLen, pu8Out, &uDecoded)) || (uDecoded != uOutLen))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t bf__cua_verify_ed25519_sig_worker(dm_in const char *pcBinPath,
                                                dm_in const char *pcActualSha)
{
  char acPubHex[80];
  char acSigPath[BF_CUA_PATH_CAP + 8u];
  char acMsg[128];
  uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
  char *pcRaw = NULL;
  size_t uRawLen = 0u;
  bool_t bHaveSig = DM_FALSE;
  bool_t bNonZero = DM_FALSE;
  size_t uI = 0u;

  if ((NULL == pcBinPath) || (NULL == pcActualSha) || (64u != strlen(pcActualSha)))
  {
    return DM_FALSE;
  }
  if (DM_FALSE == bf__cua_getenv_str("BOTFLOW_CUA_TRUSTED_PUBKEY_HEX", acPubHex, sizeof(acPubHex)))
  {
    return DM_FALSE;
  }
  if (DM_FALSE == bf__cua_hex_to_bytes(acPubHex, au8Pub, sizeof(au8Pub)))
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < sizeof(au8Pub); uI++)
  {
    if (0u != au8Pub[uI])
    {
      bNonZero = DM_TRUE;
    }
  }
  if (DM_FALSE == bNonZero)
  {
    return DM_FALSE;
  }
  (void)snprintf(acSigPath, sizeof(acSigPath), "%.1023s.sig", pcBinPath);
  if ((DM_OK != dm_fs_read_file(acSigPath, 512u, &pcRaw, &uRawLen)) || (NULL == pcRaw))
  {
    return DM_FALSE;
  }
  if (DM_CRYPTO_ED25519_SIG_LEN == uRawLen)
  {
    memcpy(au8Sig, pcRaw, DM_CRYPTO_ED25519_SIG_LEN);
    bHaveSig = DM_TRUE;
  }
  else
  {
    size_t uStart = 0u;
    size_t uEnd = uRawLen;
    char acHexSig[140];
    while ((uStart < uEnd) && (0 != isspace((unsigned char)pcRaw[uStart])))
      uStart++;
    while ((uEnd > uStart) && (0 != isspace((unsigned char)pcRaw[uEnd - 1u])))
      uEnd--;
    if ((uEnd - uStart) == (DM_CRYPTO_ED25519_SIG_LEN * 2u))
    {
      memcpy(acHexSig, pcRaw + uStart, DM_CRYPTO_ED25519_SIG_LEN * 2u);
      acHexSig[DM_CRYPTO_ED25519_SIG_LEN * 2u] = '\0';
      bHaveSig = bf__cua_hex_to_bytes(acHexSig, au8Sig, sizeof(au8Sig));
    }
  }
  dm_free_tag(pcRaw);
  if (DM_FALSE == bHaveSig)
  {
    return DM_FALSE;
  }
  (void)snprintf(acMsg, sizeof(acMsg), "bf-cua-bin-v1|%s|%.64s", dm_os_platform_tag(), pcActualSha);
  return (DM_OK == dm_crypto_ed25519_verify(au8Pub, (const uint8 *)acMsg, strlen(acMsg), au8Sig))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf__cua_verify_pinned_lock_worker(dm_in const char *pcActualSha)
{
  char acLockPath[BF_CUA_PATH_CAP + 48u];
  char acExe[BF_CUA_PATH_CAP];
  char *pcRaw = NULL;
  size_t uRawLen = 0u;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcPtr = NULL;
  const char *pcLockSha = NULL;
  char acWant[65];
  char acGot[65];
  size_t uI = 0u;
  int iErr = DM_OK;
  bool_t bOk = DM_FALSE;

  if ((NULL == pcActualSha) || (64u != strlen(pcActualSha)))
  {
    return DM_FALSE;
  }
  acLockPath[0] = '\0';
  if (DM_FALSE == bf__cua_getenv_str("BOTFLOW_CUA_TRUSTED_LOCK_PATH", acLockPath, BF_CUA_PATH_CAP))
  {
    size_t uSz = sizeof(acExe);
    if (0 == dm_exepath(acExe, &uSz))
    {
      size_t uLen = strlen(acExe);
      while ((uLen > 0u) && ('/' != acExe[uLen - 1u]) && ('\\' != acExe[uLen - 1u]))
        uLen--;
      if (uLen > 0u)
      {
        acExe[uLen - 1u] = '\0';
      }
      (void)snprintf(acLockPath, sizeof(acLockPath), "%.1023s/cua-source-lock.json", acExe);
      if (DM_FALSE == bf__cua_file_exists_reg(acLockPath))
      {
        (void)snprintf(acLockPath, sizeof(acLockPath), "%.1023s/../Resources/cua-source-lock.json",
                       acExe);
      }
    }
  }
  if (('\0' == acLockPath[0]) || (DM_FALSE == bf__cua_file_exists_reg(acLockPath)) ||
      (DM_OK != dm_fs_read_file(acLockPath, 65536u, &pcRaw, &uRawLen)) || (NULL == pcRaw))
  {
    return DM_FALSE;
  }
  pstDoc = dm_json_read(pcRaw, uRawLen, 65536u, &iErr);
  dm_free_tag(pcRaw);
  if (NULL == pstDoc)
  {
    return DM_FALSE;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  if (DM_TRUE == bf__cua_is_macos())
    pcPtr = "/targets/darwin-arm64/sha256";
  else if (DM_TRUE == bf__cua_is_windows())
    pcPtr = "/targets/win32-x64/sha256";
  else
    pcPtr = "/targets/linux-x64/sha256";
  pcLockSha = dm_json_str(pstRoot, pcPtr, "");
  if (64u == strlen(pcLockSha))
  {
    for (uI = 0u; uI < 64u; uI++)
    {
      acWant[uI] = bf_ascii_lower(pcLockSha[uI]);
      acGot[uI] = bf_ascii_lower(pcActualSha[uI]);
    }
    acWant[64] = '\0';
    acGot[64] = '\0';
    bOk = dm_crypto_const_eq(acWant, acGot, 64u);
  }
  dm_json_doc_free(pstDoc);
  return bOk;
}

static bool_t bf__cua_win_read_thumbprint_worker(dm_in const char *pcBinPath,
                                                 dm_out char *pcThumbOut, dm_in size_t uThumbCap)
{
  char acSysRoot[512];
  char acPsExe[600];
  char acEnvSys[544];
  char acEnvWin[544];
  char acEnvPath[BF_CUA_PATH_CAP + 32u];
  const char *apcEnv[4];
  const char *apcArgs[7];
  dm_proc_opt_st stOpt;
  dm_proc_res_st stRes;
  char acOut[256];
  size_t uOutLen = 0u;
  size_t uW = 0u;
  size_t uI = 0u;

  pcThumbOut[0] = '\0';
  if ((NULL == pcBinPath) || ('\0' == pcBinPath[0]) || (uThumbCap < 41u))
  {
    return DM_FALSE;
  }
  if ((DM_FALSE == bf__cua_getenv_str("SYSTEMROOT", acSysRoot, sizeof(acSysRoot))) &&
      (DM_FALSE == bf__cua_getenv_str("WINDIR", acSysRoot, sizeof(acSysRoot))))
  {
    return DM_FALSE;
  }
  (void)snprintf(acPsExe, sizeof(acPsExe),
                 "%.511s\\System32\\WindowsPowerShell\\v1.0\\powershell.exe", acSysRoot);
  if (DM_FALSE == bf__cua_file_exists_reg(acPsExe))
  {
    return DM_FALSE;
  }
  (void)snprintf(acEnvSys, sizeof(acEnvSys), "SYSTEMROOT=%.511s", acSysRoot);
  (void)snprintf(acEnvWin, sizeof(acEnvWin), "WINDIR=%.511s", acSysRoot);
  (void)snprintf(acEnvPath, sizeof(acEnvPath), "BF_CUA_VERIFY_PATH=%.1023s", pcBinPath);
  apcEnv[0] = acEnvSys;
  apcEnv[1] = acEnvWin;
  apcEnv[2] = acEnvPath;
  apcEnv[3] = NULL;
  apcArgs[0] = "-NoProfile";
  apcArgs[1] = "-NonInteractive";
  apcArgs[2] = "-ExecutionPolicy";
  apcArgs[3] = "Bypass";
  apcArgs[4] = "-Command";
  apcArgs[5] = "$s=Get-AuthenticodeSignature -LiteralPath $env:BF_CUA_VERIFY_PATH;"
               "if($s.Status -eq 'Valid' -and $s.SignerCertificate)"
               "{Write-Output $s.SignerCertificate.Thumbprint}else{exit 2}";
  apcArgs[6] = NULL;

  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stRes, 0, sizeof(stRes));
  stOpt.pcExe = acPsExe;
  stOpt.ppcArgs = apcArgs;
  stOpt.ppcEnv = apcEnv;
  stOpt.u32TimeoutMs = 5000u;
  stOpt.bHideWindow = DM_TRUE;
  stOpt.bMergeStderr = DM_FALSE;
  if ((DM_OK != dm_proc_run_isolated(&stOpt, acOut, sizeof(acOut), &uOutLen, &stRes)) ||
      (0 != stRes.iExitCode))
  {
    return DM_FALSE;
  }
  for (uI = 0u; (uI < uOutLen) && (uW + 1u < uThumbCap); uI++)
  {
    if (0 != isxdigit((unsigned char)acOut[uI]))
    {
      pcThumbOut[uW++] = (char)toupper((unsigned char)acOut[uI]);
    }
  }
  pcThumbOut[uW] = '\0';
  return (40u == uW) ? DM_TRUE : DM_FALSE;
}

static bool_t bf__cua_verify_trusted_binary_worker(dm_in const char *pcBinPath,
                                                   dm_in const char *pcActualSha,
                                                   dm_out char *pcErrOut, dm_in size_t uErrCap)
{
  char acTeam[32];

  pcErrOut[0] = '\0';
  if (DM_TRUE == bf__cua_is_macos())
  {
    return bf__cua_macos_verify_team_worker(pcBinPath, acTeam, sizeof(acTeam), pcErrOut, uErrCap);
  }
  if (DM_TRUE == bf__cua_is_windows())
  {
    char acExpThumb[64];
    char acGotThumb[64];
    char acSelfExe[BF_CUA_PATH_CAP];
    bool_t bHostSigned = DM_FALSE;
    size_t uSz = sizeof(acSelfExe);

    acExpThumb[0] = '\0';
    if (DM_TRUE ==
        bf__cua_getenv_str("BOTFLOW_CUA_WIN_CERT_THUMBPRINT", acExpThumb, sizeof(acExpThumb)))
    {
      bHostSigned = DM_TRUE;
    }
    else if ((0 == dm_exepath(acSelfExe, &uSz)) &&
             (DM_TRUE ==
              bf__cua_win_read_thumbprint_worker(acSelfExe, acExpThumb, sizeof(acExpThumb))))
    {
      bHostSigned = DM_TRUE;
    }
    if ((DM_TRUE == bHostSigned) &&
        (DM_TRUE == bf__cua_win_read_thumbprint_worker(pcBinPath, acGotThumb, sizeof(acGotThumb))))
    {
      size_t uI = 0u;
      for (uI = 0u; '\0' != acExpThumb[uI]; uI++)
        acExpThumb[uI] = (char)toupper((unsigned char)acExpThumb[uI]);
      if ((40u == strlen(acExpThumb)) &&
          (DM_TRUE == dm_crypto_const_eq(acExpThumb, acGotThumb, 40u)))
      {
        return DM_TRUE;
      }
      bf_str_copy(pcErrOut, uErrCap, "Windows Authenticode thumbprint mismatch");
      return DM_FALSE;
    }
    if (DM_TRUE == bHostSigned)
    {
      bf_str_copy(pcErrOut, uErrCap, "Windows Authenticode signature missing or invalid");
      return DM_FALSE;
    }
    if ((DM_TRUE == bf__cua_verify_ed25519_sig_worker(pcBinPath, pcActualSha)) ||
        (DM_TRUE == bf__cua_verify_pinned_lock_worker(pcActualSha)))
    {
      return DM_TRUE;
    }
    bf_str_copy(pcErrOut, uErrCap,
                "untrusted binary rejected (missing Authenticode, Ed25519 .sig, or lock anchor)");
    return DM_FALSE;
  }
  /* Linux: require Ed25519 detached signature or host-bundled pinned lock digest */
  if ((DM_TRUE == bf__cua_verify_ed25519_sig_worker(pcBinPath, pcActualSha)) ||
      (DM_TRUE == bf__cua_verify_pinned_lock_worker(pcActualSha)))
  {
    return DM_TRUE;
  }
  bf_str_copy(pcErrOut, uErrCap,
              "untrusted binary rejected (missing Ed25519 .sig or pinned lock anchor)");
  return DM_FALSE;
}

static int bf__cua_do_rollback_worker(dm_in const char *pcSidecarRoot,
                                      dm_out bf_cua_upgrade_res_st *pstRes)
{
  char acPrevLink[BF_CUA_PATH_CAP];
  char acPrevTarget[768];
  char acPrevBin[BF_CUA_PATH_CAP];
  char acPrevShaPath[BF_CUA_PATH_CAP];
  char acPrevVerPath[BF_CUA_PATH_CAP];
  char acCurShaPath[BF_CUA_PATH_CAP];
  char acCurVerPath[BF_CUA_PATH_CAP];
  char acExpSha[80];
  char acActualSha[65];
  char acPrevVer[BF_CUA_VER_CAP];
  char acTrustErr[192];
  bool_t bIsSym = DM_FALSE;

  (void)snprintf(acPrevLink, sizeof(acPrevLink), "%s/prev", pcSidecarRoot);
  (void)snprintf(acPrevShaPath, sizeof(acPrevShaPath), "%s/prev.sha256", pcSidecarRoot);
  (void)snprintf(acPrevVerPath, sizeof(acPrevVerPath), "%s/prev.version", pcSidecarRoot);
  (void)snprintf(acCurShaPath, sizeof(acCurShaPath), "%s/current.sha256", pcSidecarRoot);
  (void)snprintf(acCurVerPath, sizeof(acCurVerPath), "%s/current.version", pcSidecarRoot);

  (void)bf__cua_read_trimmed(acCurVerPath, pstRes->acPrevVersion, sizeof(pstRes->acPrevVersion));
  if (DM_FALSE == bf__cua_readlink_target(acPrevLink, acPrevTarget, sizeof(acPrevTarget)))
  {
    bf_str_copy(pstRes->acError, sizeof(pstRes->acError),
                "no previous cua-driver version to rollback");
    return DM_NOT_FOUND;
  }
  (void)snprintf(acPrevBin, sizeof(acPrevBin), "%s/%s", acPrevTarget, bf__cua_bin_name());
  if (DM_FALSE == bf__cua_is_regular_nosymlink(acPrevBin, &bIsSym))
  {
    bf_str_copy(pstRes->acError, sizeof(pstRes->acError),
                (DM_TRUE == bIsSym) ? "rollback target symlink forbidden"
                                    : "rollback target binary missing");
    return (DM_TRUE == bIsSym) ? DM_PERM : DM_NOT_FOUND;
  }
  if ((DM_FALSE == bf__cua_read_trimmed(acPrevShaPath, acExpSha, sizeof(acExpSha))) ||
      (DM_FALSE ==
       bf__cua_verify_file_sha256(acPrevBin, acExpSha, acActualSha, sizeof(acActualSha))))
  {
    bf_str_copy(pstRes->acError, sizeof(pstRes->acError),
                "rollback target failed SHA-256 verification");
    return DM_INVALID;
  }
  if (DM_FALSE ==
      bf__cua_verify_trusted_binary_worker(acPrevBin, acActualSha, acTrustErr, sizeof(acTrustErr)))
  {
    bf_str_copy(pstRes->acError, sizeof(pstRes->acError), acTrustErr);
    return DM_PERM;
  }
  if (DM_OK != bf__cua_atomic_swap_link(pcSidecarRoot, "current", acPrevTarget))
  {
    bf_str_copy(pstRes->acError, sizeof(pstRes->acError),
                "atomic symlink swap failed during rollback");
    return DM_IO;
  }
  (void)dm_fs_write_atomic(acCurShaPath, acActualSha, strlen(acActualSha), 0644);
  acPrevVer[0] = '\0';
  if (DM_TRUE == bf__cua_read_trimmed(acPrevVerPath, acPrevVer, sizeof(acPrevVer)))
  {
    (void)dm_fs_write_atomic(acCurVerPath, acPrevVer, strlen(acPrevVer), 0644);
    bf_str_copy(pstRes->acNewVersion, sizeof(pstRes->acNewVersion), acPrevVer);
  }
  (void)snprintf(pstRes->acActivePath, sizeof(pstRes->acActivePath), "%s/current/%s", pcSidecarRoot,
                 bf__cua_bin_name());
  bf_str_copy(pstRes->acSha256, sizeof(pstRes->acSha256), acActualSha);
  pstRes->bOk = DM_TRUE;
  pstRes->bRollbackOk = DM_TRUE;
  return DM_OK;
}

static uint64 s_u64StageSeq = 0u;

bool_t bf_svc_cua_target_version_valid(dm_in const char *pcVer)
{
  size_t uLen = 0u;
  size_t uI = 0u;

  if ((NULL == pcVer) || ('\0' == pcVer[0]) || ('.' == pcVer[0]))
  {
    return DM_FALSE;
  }
  uLen = strlen(pcVer);
  if (uLen > (BF_CUA_VER_CAP - 1u))
  {
    return DM_FALSE;
  }
  if (NULL != strstr(pcVer, ".."))
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < uLen; uI++)
  {
    char cCh = pcVer[uI];
    bool_t bOk = (((cCh >= 'A') && (cCh <= 'Z')) || ((cCh >= 'a') && (cCh <= 'z')) ||
                  ((cCh >= '0') && (cCh <= '9')) || ('.' == cCh) || ('_' == cCh) || ('-' == cCh))
                     ? DM_TRUE
                     : DM_FALSE;
    if (DM_FALSE == bOk)
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static bool_t bf__cua_path_exists(dm_in const char *pcPath)
{
  dm_fs_st stReq;
  bool_t bOk = DM_FALSE;

  memset(&stReq, 0, sizeof(stReq));
  if (0 == dm_fs_stat(NULL, &stReq, pcPath, NULL))
  {
    bOk = DM_TRUE;
  }
  dm_fs_req_cleanup(&stReq);
  return bOk;
}

static int bf__cua_promote_stage_dir(dm_in const char *pcSidecarRoot, dm_in const char *pcStageDir,
                                     dm_in const char *pcVerLabel, dm_in uint64 u64StageSeq,
                                     dm_out char *pcFinalOut, dm_in size_t uFinalCap)
{
  dm_fs_st stReq;
  int iRc = 0;

  (void)snprintf(pcFinalOut, uFinalCap, "%s/releases/%s", pcSidecarRoot, pcVerLabel);
  if (DM_FALSE == bf__cua_path_exists(pcFinalOut))
  {
    memset(&stReq, 0, sizeof(stReq));
    iRc = dm_fs_rename(NULL, &stReq, pcStageDir, pcFinalOut, NULL);
    dm_fs_req_cleanup(&stReq);
    if (0 == iRc)
    {
      return DM_OK;
    }
  }
  /* Target version dir already exists (or rename raced): promote to a unique non-clobbering dir */
  (void)snprintf(pcFinalOut, uFinalCap, "%s/releases/%s-%llu-%llu", pcSidecarRoot, pcVerLabel,
                 (unsigned long long)dm_os_getpid(), (unsigned long long)u64StageSeq);
  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_fs_rename(NULL, &stReq, pcStageDir, pcFinalOut, NULL);
  dm_fs_req_cleanup(&stReq);
  if (0 != iRc)
  {
    (void)dm_fs_rm_rf(pcStageDir);
    return DM_IO;
  }
  return DM_OK;
}

static int bf__cua_stage_and_verify_copy_worker(
    dm_in const char *pcSidecarRoot, dm_in const char *pcSourcePath, dm_in const char *pcActualSha,
    dm_in uint64 u64StageSeq, dm_out char *pcStageDirOut, dm_in size_t uStageCap,
    dm_out char *pcDstBinOut, dm_in size_t uDstCap, dm_out bf_cua_upgrade_res_st *pstRes)
{
  char acSrcSig[BF_CUA_PATH_CAP + 8u];
  char acDstSig[BF_CUA_PATH_CAP + 8u];
  char acErr[192];
  dm_fs_st stReq;

  (void)snprintf(pcStageDirOut, uStageCap, "%s/releases/.stage-%llu-%llu", pcSidecarRoot,
                 (unsigned long long)dm_os_getpid(), (unsigned long long)u64StageSeq);
  if (DM_OK != dm_fs_mkdir_p(pcStageDirOut, 0700))
  {
    bf_str_copy(pstRes->acError, sizeof(pstRes->acError), "failed creating staging directory");
    return DM_IO;
  }
  (void)snprintf(pcDstBinOut, uDstCap, "%s/%s", pcStageDirOut, bf__cua_bin_name());
  memset(&stReq, 0, sizeof(stReq));
  if (0 != dm_fs_copyfile(NULL, &stReq, pcSourcePath, pcDstBinOut, 0, NULL))
  {
    dm_fs_req_cleanup(&stReq);
    (void)dm_fs_rm_rf(pcStageDirOut);
    bf_str_copy(pstRes->acError, sizeof(pstRes->acError), "failed copying staged binary");
    return DM_IO;
  }
  dm_fs_req_cleanup(&stReq);
  (void)snprintf(acSrcSig, sizeof(acSrcSig), "%.1023s.sig", pcSourcePath);
  if (DM_TRUE == bf__cua_is_regular_nosymlink(acSrcSig, NULL))
  {
    (void)snprintf(acDstSig, sizeof(acDstSig), "%.1023s.sig", pcDstBinOut);
    memset(&stReq, 0, sizeof(stReq));
    (void)dm_fs_copyfile(NULL, &stReq, acSrcSig, acDstSig, 0, NULL);
    dm_fs_req_cleanup(&stReq);
  }
  if (DM_FALSE == bf__cua_is_windows())
  {
    memset(&stReq, 0, sizeof(stReq));
    (void)dm_fs_chmod(NULL, &stReq, pcDstBinOut, 0755, NULL);
    dm_fs_req_cleanup(&stReq);
  }
  /* Post-copy TOCTOU re-verify SHA-256 + trust anchor BEFORE executing --version */
  if ((DM_FALSE == bf__cua_verify_file_sha256(pcDstBinOut, pcActualSha, NULL, 0u)) ||
      (DM_FALSE ==
       bf__cua_verify_trusted_binary_worker(pcDstBinOut, pcActualSha, acErr, sizeof(acErr))))
  {
    (void)dm_fs_rm_rf(pcStageDirOut);
    if (DM_TRUE == bf__cua_is_macos())
    {
      bf_str_copy(pstRes->acUpgradeMode, sizeof(pstRes->acUpgradeMode), "host_app_update");
    }
    bf_str_copy(pstRes->acError, sizeof(pstRes->acError),
                ('\0' != acErr[0]) ? acErr : "post-copy verification failed");
    return DM_PERM;
  }
  return DM_OK;
}

static int bf__cua_do_upgrade_worker(dm_in const char *pcSidecarRoot,
                                     dm_in const bf_cua_upgrade_req_st *pstReq,
                                     dm_in uint64 u64StageSeq, dm_out bf_cua_upgrade_res_st *pstRes)
{
  char acActualSha[65];
  char acStageDir[768];
  char acRelDir[768];
  char acDstBin[BF_CUA_PATH_CAP];
  char acCurShaPath[BF_CUA_PATH_CAP];
  char acCurVerPath[BF_CUA_PATH_CAP];
  char acProbedVer[BF_CUA_VER_CAP];
  char acErr[192];
  const char *pcVerLabel = NULL;
  bool_t bIsSym = DM_FALSE;
  int iRc = DM_OK;

  if (('\0' != pstReq->acTargetVersion[0]) &&
      (DM_FALSE == bf_svc_cua_target_version_valid(pstReq->acTargetVersion)))
  {
    bf_str_copy(pstRes->acError, sizeof(pstRes->acError), "invalid target_version");
    return DM_INVALID;
  }
  if (DM_FALSE == bf__cua_is_regular_nosymlink(pstReq->acSourcePath, &bIsSym))
  {
    if (DM_TRUE == bIsSym)
    {
      bf_str_copy(pstRes->acError, sizeof(pstRes->acError), "source_path symlink forbidden");
      return DM_PERM;
    }
    if (DM_TRUE == bf__cua_is_macos())
    {
      bf_str_copy(pstRes->acUpgradeMode, sizeof(pstRes->acUpgradeMode), "host_app_update");
      bf_str_copy(pstRes->acError, sizeof(pstRes->acError),
                  "macOS requires host_app_update or signed BotFlow sidecar package");
      return DM_PERM;
    }
    bf_str_copy(pstRes->acError, sizeof(pstRes->acError), "source_path missing or not a file");
    return DM_NOT_FOUND;
  }
  if (DM_FALSE == bf__cua_verify_file_sha256(pstReq->acSourcePath, pstReq->acExpectedSha256,
                                             acActualSha, sizeof(acActualSha)))
  {
    bf_str_copy(pstRes->acError, sizeof(pstRes->acError),
                "SHA-256 verification failed (tamper reject)");
    return DM_INVALID;
  }
  if (DM_FALSE ==
      bf__cua_verify_trusted_binary_worker(pstReq->acSourcePath, acActualSha, acErr, sizeof(acErr)))
  {
    if (DM_TRUE == bf__cua_is_macos())
    {
      bf_str_copy(pstRes->acUpgradeMode, sizeof(pstRes->acUpgradeMode), "host_app_update");
    }
    bf_str_copy(pstRes->acError, sizeof(pstRes->acError), acErr);
    return DM_PERM;
  }
  iRc = bf__cua_stage_and_verify_copy_worker(pcSidecarRoot, pstReq->acSourcePath, acActualSha,
                                             u64StageSeq, acStageDir, sizeof(acStageDir), acDstBin,
                                             sizeof(acDstBin), pstRes);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_FALSE == bf__cua_probe_bin_version_worker(acDstBin, acProbedVer, sizeof(acProbedVer)))
  {
    /* On macOS, an unnotarized local Developer ID copy may be killed by AMFI on exec
     * even when its SHA-256 and codesign TeamIdentifier are verified intact; fall back
     * to probing the verified source path whose bytes are identical. */
    if ((DM_FALSE == bf__cua_is_macos()) ||
        (DM_FALSE == bf__cua_verify_file_sha256(acDstBin, acActualSha, NULL, 0u)) ||
        (DM_FALSE ==
         bf__cua_probe_bin_version_worker(pstReq->acSourcePath, acProbedVer, sizeof(acProbedVer))))
    {
      (void)dm_fs_rm_rf(acStageDir);
      bf_str_copy(pstRes->acError, sizeof(pstRes->acError),
                  "pre-flip --version smoke check failed");
      return DM_FAILD;
    }
  }
  if (('\0' != pstReq->acTargetVersion[0]) &&
      (0 != bf__cua_semver_cmp(acProbedVer, pstReq->acTargetVersion)))
  {
    (void)dm_fs_rm_rf(acStageDir);
    bf_str_copy(pstRes->acError, sizeof(pstRes->acError),
                "probed --version does not match target_version");
    return DM_INVALID;
  }

  pcVerLabel = ('\0' != pstReq->acTargetVersion[0]) ? pstReq->acTargetVersion : "staged";
  if (DM_OK != bf__cua_promote_stage_dir(pcSidecarRoot, acStageDir, pcVerLabel, u64StageSeq,
                                         acRelDir, sizeof(acRelDir)))
  {
    bf_str_copy(pstRes->acError, sizeof(pstRes->acError), "failed promoting staging directory");
    return DM_IO;
  }

  bf__cua_save_prev_snapshot(pcSidecarRoot, pstRes->acPrevVersion, sizeof(pstRes->acPrevVersion));
  if (DM_OK != bf__cua_atomic_swap_link(pcSidecarRoot, "current", acRelDir))
  {
    (void)dm_fs_rm_rf(acRelDir);
    bf_str_copy(pstRes->acError, sizeof(pstRes->acError), "atomic symlink/junction swap failed");
    return DM_IO;
  }
  (void)snprintf(acCurShaPath, sizeof(acCurShaPath), "%s/current.sha256", pcSidecarRoot);
  (void)snprintf(acCurVerPath, sizeof(acCurVerPath), "%s/current.version", pcSidecarRoot);
  (void)dm_fs_write_atomic(acCurShaPath, acActualSha, strlen(acActualSha), 0644);
  (void)dm_fs_write_atomic(acCurVerPath, acProbedVer, strlen(acProbedVer), 0644);

  (void)snprintf(pstRes->acActivePath, sizeof(pstRes->acActivePath), "%s/current/%s", pcSidecarRoot,
                 bf__cua_bin_name());
  bf_str_copy(pstRes->acNewVersion, sizeof(pstRes->acNewVersion), acProbedVer);
  bf_str_copy(pstRes->acSha256, sizeof(pstRes->acSha256), acActualSha);
  pstRes->bOk = DM_TRUE;
  return DM_OK;
}

typedef struct bf__cua_upgrade_job
{
  dm_work_st stWork;
  bf_cua_upgrade_req_st stReq;
  bf_cua_upgrade_res_st stRes;
  uint64 u64StageSeq;
  int iRc;
  bf_cua_upgrade_cb pfDone;
  void *pvUser;
} bf__cua_upgrade_job_st;

static void bf__cua_upgrade_work_cb(dm_io dm_work_st *pstReq)
{
  bf__cua_upgrade_job_st *pstJ = (bf__cua_upgrade_job_st *)pstReq->data;
  char acRoot[600];
  const char *pcAct = ('\0' != pstJ->stReq.acAction[0]) ? pstJ->stReq.acAction : "upgrade";

  memset(&pstJ->stRes, 0, sizeof(pstJ->stRes));
  bf_str_copy(pstJ->stRes.acAction, sizeof(pstJ->stRes.acAction), pcAct);
  bf_str_copy(pstJ->stRes.acUpgradeMode, sizeof(pstJ->stRes.acUpgradeMode),
              (DM_TRUE == bf__cua_is_macos()) ? "host_app_update" : "hot_sidecar");
  bf__cua_build_sidecar_root(acRoot, sizeof(acRoot));
  if ('\0' == acRoot[0])
  {
    bf_str_copy(pstJ->stRes.acError, sizeof(pstJ->stRes.acError),
                "cua_mgr data_dir not initialized");
    pstJ->iRc = DM_INVALID;
    return;
  }
  if (DM_OK != dm_fs_mkdir_p(acRoot, 0755))
  {
    bf_str_copy(pstJ->stRes.acError, sizeof(pstJ->stRes.acError), "failed creating sidecar root");
    pstJ->iRc = DM_IO;
    return;
  }
  if (0 == strcmp(pcAct, "rollback"))
  {
    pstJ->iRc = bf__cua_do_rollback_worker(acRoot, &pstJ->stRes);
  }
  else if (0 == strcmp(pcAct, "upgrade"))
  {
    pstJ->iRc = bf__cua_do_upgrade_worker(acRoot, &pstJ->stReq, pstJ->u64StageSeq, &pstJ->stRes);
  }
  else
  {
    bf_str_copy(pstJ->stRes.acError, sizeof(pstJ->stRes.acError),
                "invalid action (expected upgrade|rollback)");
    pstJ->iRc = DM_INVALID;
  }
}

static void bf__cua_upgrade_after_cb(dm_io dm_work_st *pstReq, dm_in int iStatus)
{
  bf__cua_upgrade_job_st *pstJ = (bf__cua_upgrade_job_st *)pstReq->data;
  int iRc = (0 == iStatus) ? pstJ->iRc : DM_FAILD;

  if (DM_TRUE == g_stCuaMgr.bInited)
  {
    dm_mutex_lock(&g_stCuaMgr.stLock);
    g_stCuaMgr.bHasCache = DM_FALSE;
    dm_mutex_unlock(&g_stCuaMgr.stLock);
  }
  bf__cua_emit_upgrade_progress((DM_OK == iRc) ? "done" : "failed", (DM_OK == iRc) ? 100u : 0u,
                                pstJ->stRes.acNewVersion,
                                (DM_OK == iRc) ? pstJ->stRes.acActivePath : pstJ->stRes.acError);
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_svc_cua_upgrade_async(dm_in const bf_cua_upgrade_req_st *pstReq,
                             dm_in bf_cua_upgrade_cb pfDone, dm_io void *pvUser)
{
  bf__cua_upgrade_job_st *pstJ = NULL;

  if ((NULL == pstReq) || (NULL == pfDone))
  {
    return DM_INVALID;
  }
  if (('\0' != pstReq->acTargetVersion[0]) &&
      (DM_FALSE == bf_svc_cua_target_version_valid(pstReq->acTargetVersion)))
  {
    return DM_INVALID;
  }
  pstJ = (bf__cua_upgrade_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->stReq = *pstReq;
  pstJ->u64StageSeq = ++s_u64StageSeq;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  pstJ->stWork.data = pstJ;
  bf__cua_emit_upgrade_progress("checking", 10u, pstReq->acTargetVersion,
                                ('\0' != pstReq->acAction[0]) ? pstReq->acAction : "upgrade");
  if (0 != dm_queue_work(dm_default_loop(), &pstJ->stWork, bf__cua_upgrade_work_cb,
                         bf__cua_upgrade_after_cb))
  {
    dm_free_tag(pstJ);
    return DM_FAILD;
  }
  return DM_OK;
}
