/**
 * @file    bf_svc_remote_verify.c
 * @brief   BF-652 Afar_C 侧车二进制完整性与 macOS TeamID 验签守卫（纯 C11、零 OS 宏、
 *          零硬编码 TeamID；复用 CUA SHA-256 与 codesign 严格验签模式）。
 */

#define DM_LOG_MOD "svc.remote.ver"

#include "bf_svc_remote_priv.h"

#include <dm/fs_util.h>
#include <dm/mem.h>
#include <dm/proc_ext.h>
#include <dm.h>
#include <dm/sha256.h>

#include <ctype.h>
#include <stdio.h>
#include <string.h>

bool_t bf_remote__file_exists_reg(dm_in const char *pcPath)
{
  dm_fs_st stReq;
  bool_t bOk = DM_FALSE;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return DM_FALSE;
  memset(&stReq, 0, sizeof(stReq));
  if (0 == dm_fs_stat(NULL, &stReq, pcPath, NULL))
    bOk = (0x8000u == (stReq.statbuf.st_mode & 0xF000u)) ? DM_TRUE : DM_FALSE;
  dm_fs_req_cleanup(&stReq);
  return bOk;
}

static bool_t bf_remote__getenv_str(dm_in const char *pcKey, dm_out char *pcOut, dm_in size_t uCap)
{
  size_t uSz = uCap;

  if ((NULL == pcKey) || (NULL == pcOut) || (uCap < 2u))
    return DM_FALSE;
  pcOut[0] = '\0';
  if ((0 == dm_os_getenv(pcKey, pcOut, &uSz)) && ('\0' != pcOut[0]))
    return DM_TRUE;
  pcOut[0] = '\0';
  return DM_FALSE;
}

static bool_t bf_remote__read_trimmed(dm_in const char *pcPath, dm_out char *pcOut,
                                      dm_in size_t uCap)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uS = 0u;
  size_t uE = 0u;

  if ((NULL == pcOut) || (uCap < 2u))
    return DM_FALSE;
  pcOut[0] = '\0';
  if (DM_OK != dm_fs_read_file(pcPath, 8192u, &pcBuf, &uLen))
    return DM_FALSE;
  uE = uLen;
  while ((uS < uE) && (0 != isspace((unsigned char)pcBuf[uS])))
    uS++;
  while ((uE > uS) && (0 != isspace((unsigned char)pcBuf[uE - 1u])))
    uE--;
  if (uE > uS)
  {
    size_t uTokEnd = uS;
    size_t uCopy = 0u;
    while ((uTokEnd < uE) && (0 == isspace((unsigned char)pcBuf[uTokEnd])))
      uTokEnd++;
    uCopy = ((uTokEnd - uS) < uCap) ? (uTokEnd - uS) : (uCap - 1u);
    memcpy(pcOut, pcBuf + uS, uCopy);
    pcOut[uCopy] = '\0';
  }
  dm_free_tag(pcBuf);
  return ('\0' != pcOut[0]) ? DM_TRUE : DM_FALSE;
}

static bool_t bf_remote__is_zero_placeholder_hex(dm_in const char *pcHex)
{
  size_t uI = 0u;

  if ((NULL == pcHex) || (64u != strlen(pcHex)))
    return DM_TRUE;
  for (uI = 0u; uI < 64u; uI++)
  {
    if ('0' != pcHex[uI])
      return DM_FALSE;
  }
  return DM_TRUE;
}

bool_t bf_remote__verify_file_sha256(dm_in const char *pcPath, dm_in const char *pcExpectedHex,
                                     dm_out char *pcActualHexOpt, dm_in size_t uActualCap)
{
  uint8 auDig[DM_SHA256_DIGEST_SIZE];
  char acActual[DM_SHA256_HEX_SIZE];
  size_t uI = 0u;

  if ((NULL != pcActualHexOpt) && (uActualCap > 0u))
    pcActualHexOpt[0] = '\0';
  if ((DM_TRUE != bf_remote__file_exists_reg(pcPath)) || (DM_OK != dm_sha256_file(pcPath, auDig)) ||
      (DM_OK != dm_sha256_to_hex(auDig, acActual, sizeof(acActual))))
    return DM_FALSE;
  if ((NULL != pcActualHexOpt) && (uActualCap > 0u))
    bf_str_copy(pcActualHexOpt, uActualCap, acActual);
  if ((NULL == pcExpectedHex) || (64u != strlen(pcExpectedHex)) ||
      (DM_TRUE == bf_remote__is_zero_placeholder_hex(pcExpectedHex)))
    return DM_FALSE;
  for (uI = 0u; uI < 64u; uI++)
  {
    if (bf_ascii_lower(acActual[uI]) != bf_ascii_lower(pcExpectedHex[uI]))
      return DM_FALSE;
  }
  return DM_TRUE;
}

static const char *bf_remote__lock_target_key(void)
{
  const char *pcPlat = dm_os_platform_tag();

  if (0 == strcmp(pcPlat, "macos"))
    return "/targets/darwin-arm64/sha256";
  if (0 == strcmp(pcPlat, "windows"))
    return "/targets/win32-x64/sha256";
  return "/targets/linux-x64/sha256";
}

static bool_t bf_remote__read_expected_sha(dm_in const char *pcBinPath, dm_in bool_t bIsManaged,
                                           dm_out char *pcExpOut, dm_in size_t uExpCap,
                                           dm_out bool_t *pbRequiredOut)
{
  char acTmp[768];

  pcExpOut[0] = '\0';
  /* GAP-06: Fail-closed SHA-256 verification mandatory on ALL 3 OSes (macOS/Win/Linux) */
  *pbRequiredOut = DM_TRUE;
  if (DM_TRUE == bf_remote__getenv_str("BOTFLOW_AFAR_EXPECTED_SHA256", pcExpOut, uExpCap))
    return DM_TRUE;
  if (DM_TRUE == bIsManaged)
  {
    char acDataDir[512];
    if (DM_TRUE == bf_remote__getenv_str("BOTFLOW_DATA_DIR", acDataDir, sizeof(acDataDir)))
    {
      (void)snprintf(acTmp, sizeof(acTmp), "%s/sidecars/afar-host/current.sha256", acDataDir);
      if (DM_TRUE == bf_remote__read_trimmed(acTmp, pcExpOut, uExpCap))
        return DM_TRUE;
    }
    return DM_FALSE;
  }
  if (DM_TRUE == bf_remote__getenv_str("BOTFLOW_AFAR_LOCK_FILE", acTmp, sizeof(acTmp)))
  {
    char *pcJson = NULL;
    size_t uLen = 0u;
    int iErr = DM_OK;
    if (DM_OK == dm_fs_read_file(acTmp, 65536u, &pcJson, &uLen))
    {
      dm_json_doc_t *pstD = dm_json_read(pcJson, uLen, 65536u, &iErr);
      if (NULL != pstD)
      {
        bf_str_copy(pcExpOut, uExpCap,
                    dm_json_str(dm_json_doc_root(pstD), bf_remote__lock_target_key(), ""));
        dm_json_doc_free(pstD);
      }
      dm_free_tag(pcJson);
    }
    return ('\0' != pcExpOut[0]) ? DM_TRUE : DM_FALSE;
  }
  (void)snprintf(acTmp, sizeof(acTmp), "%s.sha256", pcBinPath);
  if (DM_TRUE == bf_remote__file_exists_reg(acTmp))
    return bf_remote__read_trimmed(acTmp, pcExpOut, uExpCap);
  return DM_FALSE;
}

static bool_t bf_remote__extract_team_id(dm_in const char *pcText, dm_out char *pcOut,
                                         dm_in size_t uCap)
{
  const char *pcP = strstr(pcText, "TeamIdentifier=");
  size_t uW = 0u;

  pcOut[0] = '\0';
  if (NULL == pcP)
    return DM_FALSE;
  pcP += strlen("TeamIdentifier=");
  while (('\0' != *pcP) && ('\n' != *pcP) && ('\r' != *pcP) && (uW + 1u < uCap))
    pcOut[uW++] = *pcP++;
  pcOut[uW] = '\0';
  if (('\0' == pcOut[0]) || (0 == strcmp(pcOut, "not set")))
  {
    pcOut[0] = '\0';
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t bf_remote__macos_read_team_worker(dm_in const char *pcBinPath, dm_out char *pcTeamOut,
                                                dm_in size_t uTeamCap)
{
  const char *apcArgs[3] = {"-dv", pcBinPath, NULL};
  dm_proc_opt_st stOpt;
  dm_proc_res_st stRes;
  char acOut[2048];
  size_t uOutLen = 0u;

  pcTeamOut[0] = '\0';
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stRes, 0, sizeof(stRes));
  stOpt.pcExe = "/usr/bin/codesign";
  stOpt.ppcArgs = apcArgs;
  stOpt.u32TimeoutMs = 5000u;
  stOpt.bHideWindow = DM_TRUE;
  stOpt.bMergeStderr = DM_TRUE;
  if ((DM_OK != dm_proc_run_isolated(&stOpt, acOut, sizeof(acOut), &uOutLen, &stRes)) ||
      (0 != stRes.iExitCode))
    return DM_FALSE;
  return bf_remote__extract_team_id(acOut, pcTeamOut, uTeamCap);
}

static bool_t bf_remote__verify_macos_team_worker(dm_in const char *pcBinPath,
                                                  dm_out char *pcErrOut, dm_in size_t uErrCap)
{
  const char *apcVerArgs[4] = {"--verify", "--strict", pcBinPath, NULL};
  dm_proc_opt_st stOpt;
  dm_proc_res_st stRes;
  char acOut[1024];
  char acActual[32];
  char acExpected[32];
  size_t uOutLen = 0u;

  if (0 != strcmp(dm_os_platform_tag(), "macos"))
    return DM_TRUE;
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stRes, 0, sizeof(stRes));
  stOpt.pcExe = "/usr/bin/codesign";
  stOpt.ppcArgs = apcVerArgs;
  stOpt.u32TimeoutMs = 5000u;
  stOpt.bHideWindow = DM_TRUE;
  stOpt.bMergeStderr = DM_TRUE;
  if ((DM_OK != dm_proc_run_isolated(&stOpt, acOut, sizeof(acOut), &uOutLen, &stRes)) ||
      (0 != stRes.iExitCode))
  {
    bf_str_copy(pcErrOut, uErrCap, "macOS codesign --verify --strict failed");
    return DM_FALSE;
  }
  if (DM_FALSE == bf_remote__macos_read_team_worker(pcBinPath, acActual, sizeof(acActual)))
  {
    bf_str_copy(pcErrOut, uErrCap, "macOS binary missing valid TeamIdentifier");
    return DM_FALSE;
  }
  acExpected[0] = '\0';
  if ((DM_FALSE ==
       bf_remote__getenv_str("BF_AFAR_EXPECTED_TEAM_ID", acExpected, sizeof(acExpected))) &&
      (DM_FALSE == bf_remote__getenv_str("BOTFLOW_APPLE_TEAM_ID", acExpected, sizeof(acExpected))))
  {
    char acSelf[512];
    size_t uSz = sizeof(acSelf);
    if (0 == dm_exepath(acSelf, &uSz))
      (void)bf_remote__macos_read_team_worker(acSelf, acExpected, sizeof(acExpected));
  }
  if (('\0' == acExpected[0]) || (0 != strcmp(acActual, acExpected)))
  {
    bf_str_copy(pcErrOut, uErrCap, "macOS TeamIdentifier mismatch");
    return DM_FALSE;
  }
  return DM_TRUE;
}

bool_t bf_remote__verify_sidecar_bin_worker(dm_in const char *pcBinPath, dm_in bool_t bIsManaged,
                                            dm_out char *pcErrOut, dm_in size_t uErrCap)
{
  char acExpSha[80];
  bool_t bShaReq = DM_FALSE;

  if ((NULL != pcErrOut) && (uErrCap > 0u))
    pcErrOut[0] = '\0';
  if (DM_FALSE == bf_remote__file_exists_reg(pcBinPath))
  {
    if ((NULL != pcErrOut) && (uErrCap > 0u))
      bf_str_copy(pcErrOut, uErrCap, "sidecar binary missing or not a regular file");
    return DM_FALSE;
  }
  (void)bf_remote__read_expected_sha(pcBinPath, bIsManaged, acExpSha, sizeof(acExpSha), &bShaReq);
  if ((DM_TRUE == bShaReq) &&
      (DM_FALSE == bf_remote__verify_file_sha256(pcBinPath, acExpSha, NULL, 0u)))
  {
    if ((NULL != pcErrOut) && (uErrCap > 0u))
      bf_str_copy(pcErrOut, uErrCap, "sidecar SHA-256 verification failed");
    return DM_FALSE;
  }
  return bf_remote__verify_macos_team_worker(pcBinPath, (NULL != pcErrOut) ? pcErrOut : acExpSha,
                                             (NULL != pcErrOut) ? uErrCap : sizeof(acExpSha));
}

static uint64 s_u64VerifyGen = 0u;

uint64 bf_remote__verify_gen_bump(void)
{
  return ++s_u64VerifyGen;
}

typedef struct bf_remote_ver_job
{
  dm_work_st stWork;
  uint8 u8PendKind;
  uint64 u64Gen;
  uint64 u64ReqID;
  char acBin[512];
  char acVer[32];
  char acPerm[24];
  bool_t bManaged;
  bool_t bOk;
  bf_remote_open_req_st stNorm;
} bf_remote_ver_job_st;

static void bf_remote__verify_work_cb(dm_io dm_work_st *pstReq)
{
  bf_remote_ver_job_st *pstJ = (bf_remote_ver_job_st *)pstReq->data;
  char acErr[128];

  pstJ->bOk =
      bf_remote__verify_sidecar_bin_worker(pstJ->acBin, pstJ->bManaged, acErr, sizeof(acErr));
}

static void bf_remote__verify_after_cb(dm_io dm_work_st *pstReq, dm_in int iStatus)
{
  bf_remote_ver_job_st *pstJ = (bf_remote_ver_job_st *)pstReq->data;
  int iRc = DM_OK;

  if ((DM_TRUE != g_stRemoteMgr.bInited) || (pstJ->u64Gen != s_u64VerifyGen) ||
      (pstJ->u8PendKind != g_stRemoteMgr.stPend.u8Kind) ||
      (g_stRemoteMgr.stPend.u64ReqID != pstJ->u64ReqID))
  {
    dm_free_tag(pstJ);
    return;
  }
  if ((0 != iStatus) || (DM_TRUE != pstJ->bOk))
  {
    bf_str_copy(g_stRemoteMgr.acSidecarState, sizeof(g_stRemoteMgr.acSidecarState), "stopped");
    bf_remote__complete_pend_err(DM_PERM);
    dm_free_tag(pstJ);
    return;
  }
  iRc = bf_remote__sidecar_spawn_verified(pstJ->acBin, pstJ->acVer, bf_remote__ipc_on_line, NULL);
  if (DM_OK != iRc)
  {
    bf_str_copy(g_stRemoteMgr.acSidecarState, sizeof(g_stRemoteMgr.acSidecarState), "stopped");
    bf_remote__complete_pend_err(iRc);
    dm_free_tag(pstJ);
    return;
  }
  bf_str_copy(g_stRemoteMgr.acSidecarState, sizeof(g_stRemoteMgr.acSidecarState), "running");
  if (BF_REMOTE_IPC_PEND_OPEN == pstJ->u8PendKind)
    iRc = bf_remote__ipc_send_open(pstJ->u64ReqID, g_stRemoteMgr.stPend.stOpenRes.acSessionHex,
                                   g_stRemoteMgr.stPend.stOpenRes.acMasterKeyB64, &pstJ->stNorm);
  else
  {
    if (DM_FALSE == g_stRemoteMgr.stSess.bActive)
      g_stRemoteMgr.i64SidecarIdleSinceMs = bf_remote__now_ms();
    iRc = bf_remote__ipc_send_request_permissions(pstJ->u64ReqID, pstJ->acPerm);
  }
  if (DM_OK != iRc)
    bf_remote__complete_pend_err(iRc);
  dm_free_tag(pstJ);
}

int64 bf_remote__now_ms(void)
{
  return (NULL != g_stRemoteMgr.stOps.pfNowMs) ? g_stRemoteMgr.stOps.pfNowMs() : bf_now_utc_ms();
}

bool_t bf_remote__is_takeover_allowed(void)
{
  return (NULL != g_stRemoteMgr.stHooks.pfIsTakeoverAllowed)
             ? g_stRemoteMgr.stHooks.pfIsTakeoverAllowed()
             : DM_FALSE;
}

void bf_remote__release_cua_lock_if_owned(void)
{
  if (DM_TRUE == g_stRemoteMgr.bCuaLockedByRemote)
  {
    g_stRemoteMgr.bCuaLockedByRemote = DM_FALSE;
    if (NULL != g_stRemoteMgr.stHooks.pfSetCuaTakeoverPaused)
      g_stRemoteMgr.stHooks.pfSetCuaTakeoverPaused(DM_FALSE);
  }
}

void bf_svc_remote_get_cua_status(dm_out bool_t *pbLeaseHeld, dm_out bool_t *pbTakeoverPaused,
                                  dm_out char *pcBorderState, dm_in size_t uBorderCap,
                                  dm_out uint32 *pu32PreemptCount)
{
  if (NULL != pbLeaseHeld)
    *pbLeaseHeld = DM_FALSE;
  if (NULL != pbTakeoverPaused)
    *pbTakeoverPaused = g_stRemoteMgr.bCuaLockedByRemote;
  if ((NULL != pcBorderState) && (uBorderCap > 0u))
    bf_str_copy(pcBorderState, uBorderCap,
                (DM_TRUE == g_stRemoteMgr.bCuaLockedByRemote) ? "paused_human" : "none");
  if (NULL != pu32PreemptCount)
    *pu32PreemptCount = 0u;
  if (NULL != g_stRemoteMgr.stHooks.pfGetCuaStatus)
    g_stRemoteMgr.stHooks.pfGetCuaStatus(pbLeaseHeld, pbTakeoverPaused, pcBorderState, uBorderCap,
                                         pu32PreemptCount);
}

int bf_remote__verify_and_open_async(dm_in const bf_remote_open_req_st *pstNorm,
                                     dm_in const char *pcSidHex, dm_in const char *pcMasterB64,
                                     dm_in bf_remote_open_cb pfDone, dm_io void *pvUser)
{
  char acBin[512];
  char acVer[32];
  bool_t bManaged = DM_FALSE;
  bf_remote_ver_job_st *pstJ = NULL;
  uint64 u64ReqID = 0u;

  if (DM_TRUE == bf_remote__sidecar_is_stopping())
    return DM_BUSY;
  if (DM_TRUE !=
      bf_remote__sidecar_resolve_default_ex(acBin, sizeof(acBin), acVer, sizeof(acVer), &bManaged))
    return DM_IO;
  pstJ = (bf_remote_ver_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  u64ReqID = bf_remote__init_open_sess(pstNorm, pcSidHex, pcMasterB64, pfDone, pvUser);
  bf_str_copy(g_stRemoteMgr.acSidecarState, sizeof(g_stRemoteMgr.acSidecarState), "starting");
  pstJ->u8PendKind = BF_REMOTE_IPC_PEND_OPEN;
  pstJ->u64Gen = s_u64VerifyGen;
  pstJ->u64ReqID = u64ReqID;
  bf_str_copy(pstJ->acBin, sizeof(pstJ->acBin), acBin);
  bf_str_copy(pstJ->acVer, sizeof(pstJ->acVer), acVer);
  pstJ->bManaged = bManaged;
  pstJ->stNorm = *pstNorm;
  pstJ->stWork.data = pstJ;
  if (0 != dm_queue_work(dm_default_loop(), &pstJ->stWork, bf_remote__verify_work_cb,
                         bf_remote__verify_after_cb))
  {
    dm_free_tag(pstJ);
    bf_str_copy(g_stRemoteMgr.acSidecarState, sizeof(g_stRemoteMgr.acSidecarState), "stopped");
    bf_remote__reset_pend();
    bf_remote__clear_session("closed", "verify_queue_failed");
    return DM_FAILD;
  }
  return DM_OK;
}

int bf_remote__verify_and_req_perms_async(dm_in const char *pcPerm,
                                          dm_in bf_remote_status_cb pfDone, dm_io void *pvUser)
{
  char acBin[512];
  char acVer[32];
  bool_t bManaged = DM_FALSE;
  bf_remote_ver_job_st *pstJ = NULL;
  uint64 u64ReqID = 0u;

  if (DM_TRUE == bf_remote__sidecar_is_stopping())
    return DM_BUSY;
  if (DM_TRUE !=
      bf_remote__sidecar_resolve_default_ex(acBin, sizeof(acBin), acVer, sizeof(acVer), &bManaged))
    return DM_IO;
  pstJ = (bf_remote_ver_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  u64ReqID = bf_remote__init_req_perms_pend(pfDone, pvUser);
  bf_str_copy(g_stRemoteMgr.acSidecarState, sizeof(g_stRemoteMgr.acSidecarState), "starting");
  pstJ->u8PendKind = BF_REMOTE_IPC_PEND_REQ_PERMS;
  pstJ->u64Gen = s_u64VerifyGen;
  pstJ->u64ReqID = u64ReqID;
  bf_str_copy(pstJ->acBin, sizeof(pstJ->acBin), acBin);
  bf_str_copy(pstJ->acVer, sizeof(pstJ->acVer), acVer);
  bf_str_copy(pstJ->acPerm, sizeof(pstJ->acPerm), pcPerm);
  pstJ->bManaged = bManaged;
  pstJ->stWork.data = pstJ;
  if (0 != dm_queue_work(dm_default_loop(), &pstJ->stWork, bf_remote__verify_work_cb,
                         bf_remote__verify_after_cb))
  {
    dm_free_tag(pstJ);
    bf_str_copy(g_stRemoteMgr.acSidecarState, sizeof(g_stRemoteMgr.acSidecarState), "stopped");
    bf_remote__reset_pend();
    return DM_FAILD;
  }
  return DM_OK;
}
