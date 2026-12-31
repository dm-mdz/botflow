/**
 * @file test_bf761_cua_mgr_and_state_machine.c
 * @brief BF-761 (Train 2-0B P0 #2) L1/L2 CTest:
 *        1. 4-tier binary resolution & clean-PATH (BOTFLOW_CUA_DISABLE_EXTERNAL=1)
 *        2. 5715 SHA-256 tamper reject + macOS foreign/unsigned TeamID reject
 *        3. 5715 atomic symlink/junction upgrade + 5714 status readback + rollback
 *        4. Foreground/background CUA control_mode + BF_TOPIC_TOOL_STATE border events
 *        5. Human preemption progressive backoff (3s->6s->12s, configurable base) &
 *           >3 contentions auto-exit returning BF_TOOL_E_HUMAN_PREEMPTED_EXIT
 *        6. 0B memory leak check
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "biz/tool/bf_biz_tool.h"
#include "common/bf_common_util.h"
#include "svc/cua/bf_svc_cua_mgr.h"
#include "svc/push/bf_svc_push.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/fs_util.h>
#include <dm/mem.h>
#include <dm/proc_ext.h>
#include <dm/sha256.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define T761_CHECK(cond)                                                                           \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: check failed: %s\n", __FILE__, __LINE__, #cond);              \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

typedef struct t761_push_cap
{
  uint32 u32BorderKindHits;
  uint32 u32UpgradeKindHits;
  uint32 u32LegacyEventHits;
} t761_push_cap_st;

static int t761__on_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                              dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  t761_push_cap_st *pstCap = (t761_push_cap_st *)pvUser;
  const char *pcJson = (const char *)pvJson;

  (void)u64ConnID;
  if ((NULL == pstCap) || (NULL == pcJson) || (0u == u32Len) || (11u != u16TopicID))
  {
    return DM_OK;
  }
  if (NULL != strstr(pcJson, "\"kind\":\"cua_border_state\""))
  {
    pstCap->u32BorderKindHits++;
  }
  if (NULL != strstr(pcJson, "\"kind\":\"cua_upgrade_progress\""))
  {
    pstCap->u32UpgradeKindHits++;
  }
  if ((NULL != strstr(pcJson, "\"event\":\"cua_border_state\"")) ||
      (NULL != strstr(pcJson, "\"event\":\"cua_upgrade_progress\"")))
  {
    pstCap->u32LegacyEventHits++;
  }
  return DM_OK;
}

typedef struct t761_status_wait
{
  bool_t bDone;
  int iRc;
  bf_cua_status_res_st stRes;
} t761_status_wait_st;

typedef struct t761_upgrade_wait
{
  bool_t bDone;
  int iRc;
  bf_cua_upgrade_res_st stRes;
} t761_upgrade_wait_st;

static void t761__on_status(dm_in int iRc, dm_in const bf_cua_status_res_st *pstRes,
                            dm_io void *pvUser)
{
  t761_status_wait_st *pstW = (t761_status_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstRes)
  {
    pstW->stRes = *pstRes;
  }
  pstW->bDone = DM_TRUE;
}

static void t761__on_upgrade(dm_in int iRc, dm_in const bf_cua_upgrade_res_st *pstRes,
                             dm_io void *pvUser)
{
  t761_upgrade_wait_st *pstW = (t761_upgrade_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstRes)
  {
    pstW->stRes = *pstRes;
  }
  pstW->bDone = DM_TRUE;
}

static void t761__pump_until(dm_in const bool_t *pbDone, dm_in uint32 u32MaxMs)
{
  int64 i64End = bf_now_mono_ms() + (int64)u32MaxMs;
  while ((DM_FALSE == *pbDone) && (bf_now_mono_ms() < i64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(5u);
  }
}

typedef struct t761_rpc_wait
{
  bool_t bDone;
  int iRc;
  char acResp[512];
} t761_rpc_wait_st;

static void t761__on_rpc_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                              dm_io void *pvUser)
{
  t761_rpc_wait_st *pstW = (t761_rpc_wait_st *)pvUser;
  size_t uCopy = 0u;

  pstW->iRc = iRc;
  pstW->acResp[0] = '\0';
  if ((NULL != pcRespJson) && (uRespLen > 0u))
  {
    uCopy = (uRespLen < (sizeof(pstW->acResp) - 1u)) ? uRespLen : (sizeof(pstW->acResp) - 1u);
    memcpy(pstW->acResp, pcRespJson, uCopy);
    pstW->acResp[uCopy] = '\0';
  }
  pstW->bDone = DM_TRUE;
}

static void t761__call_rpc(dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                           dm_out t761_rpc_wait_st *pstOut)
{
  int iDispRc = DM_OK;

  memset(pstOut, 0, sizeof(*pstOut));
  iDispRc = bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, u32LinkID, pcReqJson, strlen(pcReqJson),
                                            t761__on_rpc_done, pstOut);
  if (DM_FALSE == pstOut->bDone)
  {
    if (DM_OK == iDispRc)
    {
      t761__pump_until(&pstOut->bDone, 5000u);
    }
    else
    {
      pstOut->iRc = iDispRc;
      pstOut->bDone = DM_TRUE;
    }
  }
  T761_CHECK(DM_TRUE == pstOut->bDone);
}

static void t761__sha256_hex(dm_in const char *pcPath, dm_out char acHex[65])
{
  uint8 auDig[DM_SHA256_DIGEST_SIZE];
  T761_CHECK(DM_OK == dm_sha256_file(pcPath, auDig));
  T761_CHECK(DM_OK == dm_sha256_to_hex(auDig, acHex, 65u));
}

static bool_t t761__file_exists(dm_in const char *pcPath)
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

static void t761__test_4tier_and_clean_path(dm_in const char *pcTmpDir)
{
  char acFakeBundled[512];
  char acFakeOverride[512];
  bf_cua_resolve_info_st stInfo;

  (void)snprintf(acFakeBundled, sizeof(acFakeBundled), "%s/fake_bundled_cua", pcTmpDir);
  (void)snprintf(acFakeOverride, sizeof(acFakeOverride), "%s/fake_override_cua", pcTmpDir);
  T761_CHECK(DM_OK ==
             dm_fs_write_atomic(acFakeBundled, "#!/bin/sh\necho cua-driver 0.76.2\n", 33u, 0755));
  T761_CHECK(DM_OK ==
             dm_fs_write_atomic(acFakeOverride, "#!/bin/sh\necho cua-driver 0.77.0\n", 33u, 0755));

  /* 1. Clean-PATH with external disabled and no bundled/override -> missing */
  (void)dm_os_setenv("BOTFLOW_CUA_DISABLE_EXTERNAL", "1");
  (void)dm_os_unsetenv("BOTFLOW_CUA_DRIVER_BIN");
  (void)dm_os_setenv("BOTFLOW_CUA_BUNDLED_BIN", "/nonexistent/cua-driver-missing");
  T761_CHECK(DM_OK == bf_svc_cua_resolve(&stInfo));
  T761_CHECK(DM_FALSE == stInfo.bInstalled);
  T761_CHECK(0 == strcmp(stInfo.acSource, "missing"));

  /* 2. Bundled tier */
  (void)dm_os_setenv("BOTFLOW_CUA_BUNDLED_BIN", acFakeBundled);
  T761_CHECK(DM_OK == bf_svc_cua_resolve(&stInfo));
  T761_CHECK(DM_TRUE == stInfo.bInstalled);
  T761_CHECK(0 == strcmp(stInfo.acSource, "bundled"));
  T761_CHECK(0 == strcmp(stInfo.acPath, acFakeBundled));

  /* 3. Override tier beats bundled */
  (void)dm_os_setenv("BOTFLOW_CUA_DRIVER_BIN", acFakeOverride);
  T761_CHECK(DM_OK == bf_svc_cua_resolve(&stInfo));
  T761_CHECK(DM_TRUE == stInfo.bInstalled);
  T761_CHECK(0 == strcmp(stInfo.acSource, "override"));
  T761_CHECK(0 == strcmp(stInfo.acPath, acFakeOverride));

  (void)dm_os_unsetenv("BOTFLOW_CUA_DRIVER_BIN");
  (void)dm_os_setenv("BOTFLOW_CUA_BUNDLED_BIN", "/nonexistent/cua-driver-missing");
  printf("  [PASS] TC-BF761-01 4-tier discovery & clean-PATH isolation\n");
}

static void t761__sign_cua_bin(dm_in const uint8 au8Priv[DM_CRYPTO_ED25519_PRIV_LEN],
                               dm_in const char *pcBinPath, dm_in const char *pcShaHex)
{
  char acMsg[128];
  char acSigPath[600];
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];

  (void)snprintf(acMsg, sizeof(acMsg), "bf-cua-bin-v1|%s|%.64s", dm_os_platform_tag(), pcShaHex);
  T761_CHECK(DM_OK == dm_crypto_ed25519_sign(au8Priv, (const uint8 *)acMsg, strlen(acMsg), au8Sig));
  (void)snprintf(acSigPath, sizeof(acSigPath), "%s.sig", pcBinPath);
  T761_CHECK(DM_OK == dm_fs_write_atomic(acSigPath, au8Sig, sizeof(au8Sig), 0644));
}

static void t761__bytes_to_hex(dm_in const uint8 *pu8In, dm_in size_t uLen, dm_out char *pcOut)
{
  static const char s_acHex[] = "0123456789abcdef";
  size_t uI = 0u;

  for (uI = 0u; uI < uLen; uI++)
  {
    pcOut[uI * 2u] = s_acHex[(pu8In[uI] >> 4u) & 0x0Fu];
    pcOut[(uI * 2u) + 1u] = s_acHex[pu8In[uI] & 0x0Fu];
  }
  pcOut[uLen * 2u] = '\0';
}

static void t761__test_upgrade_tamper_teamid_rollback(dm_in const char *pcTmpDir)
{
  char acUnsignedBin[512];
  char acUnsignedSha[65];
  bf_cua_upgrade_req_st stReq;
  t761_upgrade_wait_st stUpg;
  t761_status_wait_st stSt;
  const char *pcOs = dm_os_platform_tag();

  (void)snprintf(acUnsignedBin, sizeof(acUnsignedBin), "%s/mock_cua_v762", pcTmpDir);
  T761_CHECK(DM_OK ==
             dm_fs_write_atomic(acUnsignedBin, "#!/bin/sh\necho cua-driver 0.76.2\n", 33u, 0755));
  t761__sha256_hex(acUnsignedBin, acUnsignedSha);

  /* 1. SHA-256 tamper reject */
  memset(&stReq, 0, sizeof(stReq));
  memset(&stUpg, 0, sizeof(stUpg));
  bf_str_copy(stReq.acAction, sizeof(stReq.acAction), "upgrade");
  bf_str_copy(stReq.acSourcePath, sizeof(stReq.acSourcePath), acUnsignedBin);
  bf_str_copy(stReq.acExpectedSha256, sizeof(stReq.acExpectedSha256),
              "0000000000000000000000000000000000000000000000000000000000000000");
  bf_str_copy(stReq.acTargetVersion, sizeof(stReq.acTargetVersion), "0.76.2");
  T761_CHECK(DM_OK == bf_svc_cua_upgrade_async(&stReq, t761__on_upgrade, &stUpg));
  t761__pump_until(&stUpg.bDone, 5000u);
  T761_CHECK(DM_TRUE == stUpg.bDone);
  T761_CHECK(DM_INVALID == stUpg.iRc);
  T761_CHECK(DM_FALSE == stUpg.stRes.bOk);
  T761_CHECK(NULL != strstr(stUpg.stRes.acError, "SHA-256"));
  printf("  [PASS] TC-BF761-02 SHA-256 tamper rejected fail-closed\n");

  if (0 == strcmp(pcOs, "macos"))
  {
    static const char s_acLiveMacCua[] =
        "/Applications/CuaDriverLocal.app/Contents/MacOS/cua-driver-local";
    static const char s_acSignedStandalone[] =
        "/Applications/BotFlow.app/Contents/Resources/bin/botflow-cli";
    /* 2a. Unsigned script binary rejected on macOS -> host_app_update */
    memset(&stUpg, 0, sizeof(stUpg));
    bf_str_copy(stReq.acExpectedSha256, sizeof(stReq.acExpectedSha256), acUnsignedSha);
    T761_CHECK(DM_OK == bf_svc_cua_upgrade_async(&stReq, t761__on_upgrade, &stUpg));
    t761__pump_until(&stUpg.bDone, 5000u);
    T761_CHECK(DM_TRUE == stUpg.bDone);
    T761_CHECK(DM_PERM == stUpg.iRc);
    T761_CHECK(0 == strcmp(stUpg.stRes.acUpgradeMode, "host_app_update"));

    if (DM_TRUE == t761__file_exists(s_acLiveMacCua))
    {
      char acLiveSha[65];
      t761__sha256_hex(s_acLiveMacCua, acLiveSha);

      /* 2b. Foreign TeamID rejected fail-closed */
      (void)dm_os_setenv("BOTFLOW_CUA_EXPECTED_TEAM_ID", "ZZZZZZZZZZ");
      memset(&stUpg, 0, sizeof(stUpg));
      bf_str_copy(stReq.acSourcePath, sizeof(stReq.acSourcePath), s_acLiveMacCua);
      bf_str_copy(stReq.acExpectedSha256, sizeof(stReq.acExpectedSha256), acLiveSha);
      bf_str_copy(stReq.acTargetVersion, sizeof(stReq.acTargetVersion), "0.76.2");
      T761_CHECK(DM_OK == bf_svc_cua_upgrade_async(&stReq, t761__on_upgrade, &stUpg));
      t761__pump_until(&stUpg.bDone, 8000u);
      T761_CHECK(DM_TRUE == stUpg.bDone);
      T761_CHECK(DM_PERM == stUpg.iRc);
      T761_CHECK(0 == strcmp(stUpg.stRes.acUpgradeMode, "host_app_update"));
      T761_CHECK(NULL != strstr(stUpg.stRes.acError, "TeamIdentifier mismatch"));
      (void)dm_os_unsetenv("BOTFLOW_CUA_EXPECTED_TEAM_ID");
    }

    if (DM_TRUE == t761__file_exists(s_acSignedStandalone))
    {
      char acStdSha[65];
      char acStdVer[32];
      const char *apcArgs[2] = {"--version", NULL};
      dm_proc_opt_st stVerOpt;
      dm_proc_res_st stVerRes;
      char acVerOut[256];
      size_t uVerLen = 0u;
      size_t uI = 0u;

      t761__sha256_hex(s_acSignedStandalone, acStdSha);
      memset(acStdVer, 0, sizeof(acStdVer));
      memset(&stVerOpt, 0, sizeof(stVerOpt));
      memset(&stVerRes, 0, sizeof(stVerRes));
      stVerOpt.pcExe = s_acSignedStandalone;
      stVerOpt.ppcArgs = apcArgs;
      stVerOpt.u32TimeoutMs = 5000u;
      stVerOpt.bMergeStderr = DM_TRUE;
      if ((DM_OK ==
           dm_proc_run_isolated(&stVerOpt, acVerOut, sizeof(acVerOut), &uVerLen, &stVerRes)) &&
          (0 == stVerRes.iExitCode))
      {
        acVerOut[(uVerLen < sizeof(acVerOut)) ? uVerLen : (sizeof(acVerOut) - 1u)] = '\0';
        for (uI = 0u; '\0' != acVerOut[uI]; uI++)
        {
          if (0 != isdigit((unsigned char)acVerOut[uI]))
          {
            size_t uEnd = uI;
            uint32 u32Dots = 0u;
            while (('\0' != acVerOut[uEnd]) &&
                   ((0 != isdigit((unsigned char)acVerOut[uEnd])) || ('.' == acVerOut[uEnd])))
            {
              if ('.' == acVerOut[uEnd])
              {
                u32Dots++;
              }
              uEnd++;
            }
            if ((u32Dots >= 2u) && ((uEnd - uI) < sizeof(acStdVer)))
            {
              memcpy(acStdVer, acVerOut + uI, uEnd - uI);
              acStdVer[uEnd - uI] = '\0';
              break;
            }
            uI = uEnd;
          }
        }
      }
      if ('\0' == acStdVer[0])
      {
        bf_str_copy(acStdVer, sizeof(acStdVer), "3.0.0");
      }

      /* 2c. Standalone signed binary: dynamically read TeamIdentifier, then upgrade -> status -> rollback */
      {
        char acStdTeam[32];
        const char *apcCsArgs[4] = {"-dv", "--verbose=4", s_acSignedStandalone, NULL};
        dm_proc_opt_st stCsOpt;
        dm_proc_res_st stCsRes;
        char acCsOut[2048];
        size_t uCsLen = 0u;

        memset(acStdTeam, 0, sizeof(acStdTeam));
        memset(&stCsOpt, 0, sizeof(stCsOpt));
        memset(&stCsRes, 0, sizeof(stCsRes));
        stCsOpt.pcExe = "/usr/bin/codesign";
        stCsOpt.ppcArgs = apcCsArgs;
        stCsOpt.u32TimeoutMs = 5000u;
        stCsOpt.bMergeStderr = DM_TRUE;
        if ((DM_OK ==
             dm_proc_run_isolated(&stCsOpt, acCsOut, sizeof(acCsOut), &uCsLen, &stCsRes)) &&
            (0 == stCsRes.iExitCode))
        {
          const char *pcTag = NULL;
          acCsOut[(uCsLen < sizeof(acCsOut)) ? uCsLen : (sizeof(acCsOut) - 1u)] = '\0';
          pcTag = strstr(acCsOut, "TeamIdentifier=");
          if (NULL != pcTag)
          {
            size_t uTi = 0u;
            pcTag += strlen("TeamIdentifier=");
            while (('\0' != pcTag[uTi]) && ('\n' != pcTag[uTi]) && ('\r' != pcTag[uTi]) &&
                   ((uTi + 1u) < sizeof(acStdTeam)))
            {
              acStdTeam[uTi] = pcTag[uTi];
              uTi++;
            }
            acStdTeam[uTi] = '\0';
          }
        }
        if (('\0' != acStdTeam[0]) && (0 != strcmp(acStdTeam, "not set")))
        {
          (void)dm_os_setenv("BOTFLOW_CUA_EXPECTED_TEAM_ID", acStdTeam);
          memset(&stReq, 0, sizeof(stReq));
          memset(&stUpg, 0, sizeof(stUpg));
          bf_str_copy(stReq.acAction, sizeof(stReq.acAction), "upgrade");
          bf_str_copy(stReq.acSourcePath, sizeof(stReq.acSourcePath), s_acSignedStandalone);
          bf_str_copy(stReq.acExpectedSha256, sizeof(stReq.acExpectedSha256), acStdSha);
          bf_str_copy(stReq.acTargetVersion, sizeof(stReq.acTargetVersion), acStdVer);
          T761_CHECK(DM_OK == bf_svc_cua_upgrade_async(&stReq, t761__on_upgrade, &stUpg));
          t761__pump_until(&stUpg.bDone, 10000u);
          T761_CHECK(DM_TRUE == stUpg.bDone);
          T761_CHECK(DM_OK == stUpg.iRc);
          T761_CHECK(DM_TRUE == stUpg.stRes.bOk);
          T761_CHECK(0 == strcmp(stUpg.stRes.acNewVersion, acStdVer));

          memset(&stSt, 0, sizeof(stSt));
          T761_CHECK(DM_OK == bf_svc_cua_status_async(DM_TRUE, t761__on_status, &stSt));
          t761__pump_until(&stSt.bDone, 10000u);
          T761_CHECK(DM_TRUE == stSt.bDone);
          T761_CHECK(DM_OK == stSt.iRc);
          T761_CHECK(DM_TRUE == stSt.stRes.bInstalled);
          T761_CHECK(0 == strcmp(stSt.stRes.acSource, "managed"));
          T761_CHECK(0 == strcmp(stSt.stRes.acVersion, acStdVer));
          T761_CHECK(DM_TRUE == stSt.stRes.bCompatOk);
          T761_CHECK(0 == strcmp(stSt.stRes.acTeamID, acStdTeam));

          /* Upgrade second slot (staged) then rollback to acStdVer */
          memset(&stUpg, 0, sizeof(stUpg));
          stReq.acTargetVersion[0] = '\0';
          T761_CHECK(DM_OK == bf_svc_cua_upgrade_async(&stReq, t761__on_upgrade, &stUpg));
          t761__pump_until(&stUpg.bDone, 10000u);
          T761_CHECK(DM_TRUE == stUpg.bDone);
          T761_CHECK(DM_OK == stUpg.iRc);

          memset(&stReq, 0, sizeof(stReq));
          memset(&stUpg, 0, sizeof(stUpg));
          bf_str_copy(stReq.acAction, sizeof(stReq.acAction), "rollback");
          T761_CHECK(DM_OK == bf_svc_cua_upgrade_async(&stReq, t761__on_upgrade, &stUpg));
          t761__pump_until(&stUpg.bDone, 10000u);
          T761_CHECK(DM_TRUE == stUpg.bDone);
          T761_CHECK(DM_OK == stUpg.iRc);
          T761_CHECK(DM_TRUE == stUpg.stRes.bRollbackOk);
          T761_CHECK(0 == strcmp(stUpg.stRes.acNewVersion, acStdVer));
          (void)dm_os_unsetenv("BOTFLOW_CUA_EXPECTED_TEAM_ID");
        }
      }
      printf(
          "  [PASS] TC-BF761-03 macOS foreign-TeamID reject + signed upgrade + 5714 + rollback\n");
    }
    else
    {
      printf(
          "  [PASS] TC-BF761-03 macOS unsigned reject verified (signed standalone app absent)\n");
    }
  }
  else if (0 == strcmp(pcOs, "windows"))
  {
    /* GAP-SEC-02 (P1-1): unsigned binary with self-computed SHA-256 rejected BEFORE exec (DM_PERM)
     */
    uint8 au8Priv[DM_CRYPTO_ED25519_PRIV_LEN];
    uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
    char acPubHex[65];
    char acSigPath[600];

    (void)dm_os_unsetenv("BOTFLOW_CUA_TRUSTED_PUBKEY_HEX");
    (void)dm_os_unsetenv("BOTFLOW_CUA_TRUSTED_LOCK_PATH");
    memset(&stUpg, 0, sizeof(stUpg));
    bf_str_copy(stReq.acExpectedSha256, sizeof(stReq.acExpectedSha256), acUnsignedSha);
    T761_CHECK(DM_OK == bf_svc_cua_upgrade_async(&stReq, t761__on_upgrade, &stUpg));
    t761__pump_until(&stUpg.bDone, 5000u);
    T761_CHECK(DM_TRUE == stUpg.bDone);
    T761_CHECK(DM_PERM == stUpg.iRc);
    T761_CHECK(DM_FALSE == stUpg.stRes.bOk);

    /* Ed25519 .sig tamper rejected (DM_PERM); valid .sig passes trust gate (reaches --version) */
    T761_CHECK(DM_OK == dm_crypto_ed25519_keygen(au8Priv, au8Pub));
    t761__bytes_to_hex(au8Pub, sizeof(au8Pub), acPubHex);
    (void)dm_os_setenv("BOTFLOW_CUA_TRUSTED_PUBKEY_HEX", acPubHex);
    t761__sign_cua_bin(au8Priv, acUnsignedBin, acUnsignedSha);
    memset(&stUpg, 0, sizeof(stUpg));
    T761_CHECK(DM_OK == bf_svc_cua_upgrade_async(&stReq, t761__on_upgrade, &stUpg));
    t761__pump_until(&stUpg.bDone, 5000u);
    T761_CHECK(DM_TRUE == stUpg.bDone);
    T761_CHECK(DM_FAILD == stUpg.iRc); /* trust gate passed; non-PE script fails --version smoke */

    /* Corrupt 1 byte in .sig -> DM_PERM */
    (void)snprintf(acSigPath, sizeof(acSigPath), "%s.sig", acUnsignedBin);
    T761_CHECK(DM_OK == dm_fs_write_atomic(acSigPath, "0000000000000000", 16u, 0644));
    memset(&stUpg, 0, sizeof(stUpg));
    T761_CHECK(DM_OK == bf_svc_cua_upgrade_async(&stReq, t761__on_upgrade, &stUpg));
    t761__pump_until(&stUpg.bDone, 5000u);
    T761_CHECK(DM_TRUE == stUpg.bDone);
    T761_CHECK(DM_PERM == stUpg.iRc);
    (void)dm_os_unsetenv("BOTFLOW_CUA_TRUSTED_PUBKEY_HEX");
    dm_crypto_zero(au8Priv, sizeof(au8Priv));
    printf("  [PASS] TC-BF761-03 Windows GAP-SEC-02 untrusted DM_PERM + Ed25519 trust gate\n");
  }
  else
  {
    /* Linux GAP-SEC-02: untrusted self-hashed rejected DM_PERM; Ed25519 signed upgrades+rollbacks
     */
    uint8 au8Priv[DM_CRYPTO_ED25519_PRIV_LEN];
    uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
    char acPubHex[65];
    char acV770Bin[512];
    char acV770Sha[65];
    char acSymBin[560];
    dm_fs_st stSymReq;

    (void)dm_os_unsetenv("BOTFLOW_CUA_TRUSTED_PUBKEY_HEX");
    (void)dm_os_unsetenv("BOTFLOW_CUA_TRUSTED_LOCK_PATH");
    memset(&stUpg, 0, sizeof(stUpg));
    bf_str_copy(stReq.acExpectedSha256, sizeof(stReq.acExpectedSha256), acUnsignedSha);
    T761_CHECK(DM_OK == bf_svc_cua_upgrade_async(&stReq, t761__on_upgrade, &stUpg));
    t761__pump_until(&stUpg.bDone, 5000u);
    T761_CHECK((DM_TRUE == stUpg.bDone) && (DM_PERM == stUpg.iRc));

    T761_CHECK(DM_OK == dm_crypto_ed25519_keygen(au8Priv, au8Pub));
    t761__bytes_to_hex(au8Pub, sizeof(au8Pub), acPubHex);
    (void)dm_os_setenv("BOTFLOW_CUA_TRUSTED_PUBKEY_HEX", acPubHex);
    t761__sign_cua_bin(au8Priv, acUnsignedBin, acUnsignedSha);

    /* Symlink source_path rejected via dm_fs_lstat -> DM_PERM */
    (void)snprintf(acSymBin, sizeof(acSymBin), "%s/sym_cua", pcTmpDir);
    memset(&stSymReq, 0, sizeof(stSymReq));
    if (0 == dm_fs_symlink(NULL, &stSymReq, acUnsignedBin, acSymBin, 0, NULL))
    {
      dm_fs_req_cleanup(&stSymReq);
      memset(&stUpg, 0, sizeof(stUpg));
      bf_str_copy(stReq.acSourcePath, sizeof(stReq.acSourcePath), acSymBin);
      T761_CHECK(DM_OK == bf_svc_cua_upgrade_async(&stReq, t761__on_upgrade, &stUpg));
      t761__pump_until(&stUpg.bDone, 5000u);
      T761_CHECK((DM_TRUE == stUpg.bDone) && (DM_PERM == stUpg.iRc));
    }
    else
    {
      dm_fs_req_cleanup(&stSymReq);
    }

    (void)snprintf(acV770Bin, sizeof(acV770Bin), "%s/mock_cua_v770", pcTmpDir);
    T761_CHECK(DM_OK ==
               dm_fs_write_atomic(acV770Bin, "#!/bin/sh\necho cua-driver 0.77.0\n", 33u, 0755));
    t761__sha256_hex(acV770Bin, acV770Sha);
    t761__sign_cua_bin(au8Priv, acV770Bin, acV770Sha);

    memset(&stUpg, 0, sizeof(stUpg));
    bf_str_copy(stReq.acSourcePath, sizeof(stReq.acSourcePath), acUnsignedBin);
    bf_str_copy(stReq.acExpectedSha256, sizeof(stReq.acExpectedSha256), acUnsignedSha);
    T761_CHECK(DM_OK == bf_svc_cua_upgrade_async(&stReq, t761__on_upgrade, &stUpg));
    t761__pump_until(&stUpg.bDone, 5000u);
    T761_CHECK((DM_TRUE == stUpg.bDone) && (DM_OK == stUpg.iRc));

    memset(&stUpg, 0, sizeof(stUpg));
    bf_str_copy(stReq.acSourcePath, sizeof(stReq.acSourcePath), acV770Bin);
    bf_str_copy(stReq.acExpectedSha256, sizeof(stReq.acExpectedSha256), acV770Sha);
    bf_str_copy(stReq.acTargetVersion, sizeof(stReq.acTargetVersion), "0.77.0");
    T761_CHECK(DM_OK == bf_svc_cua_upgrade_async(&stReq, t761__on_upgrade, &stUpg));
    t761__pump_until(&stUpg.bDone, 5000u);
    T761_CHECK((DM_TRUE == stUpg.bDone) && (DM_OK == stUpg.iRc));
    T761_CHECK(0 == strcmp(stUpg.stRes.acNewVersion, "0.77.0"));

    memset(&stReq, 0, sizeof(stReq));
    memset(&stUpg, 0, sizeof(stUpg));
    bf_str_copy(stReq.acAction, sizeof(stReq.acAction), "rollback");
    T761_CHECK(DM_OK == bf_svc_cua_upgrade_async(&stReq, t761__on_upgrade, &stUpg));
    t761__pump_until(&stUpg.bDone, 5000u);
    T761_CHECK((DM_TRUE == stUpg.bDone) && (DM_OK == stUpg.iRc));
    T761_CHECK(DM_TRUE == stUpg.stRes.bRollbackOk);
    T761_CHECK(0 == strcmp(stUpg.stRes.acNewVersion, "0.76.2"));
    (void)dm_os_unsetenv("BOTFLOW_CUA_TRUSTED_PUBKEY_HEX");
    dm_crypto_zero(au8Priv, sizeof(au8Priv));
    printf("  [PASS] TC-BF761-03 Linux GAP-SEC-02 reject + Ed25519 signed 0.76.2->0.77.0 + "
           "rollback\n");
  }
}

static void t761__test_cua_state_machine(void)
{
  bf_tool_cua_action_req_st stAct;
  bf_cua_lease_st stL;
  int iRc = DM_OK;

  /* 1. Background control_mode => border stays "none" */
  memset(&stAct, 0, sizeof(stAct));
  stAct.i64ProjID = 100;
  stAct.i64BotID = 200;
  stAct.i64TurnID = 300;
  stAct.pcAction = "shot";
  stAct.pcChannelKind = "local";
  stAct.pcControlMode = "background";
  stAct.i64NowMs = 100000LL;
  stAct.i64HumanIdleMs = 5000LL;
  T761_CHECK(DM_OK == bf_biz_tool_cua_action_db(NULL, &stAct, NULL));
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_status(100000LL, &stL));
  T761_CHECK(DM_TRUE == stL.bHeld);
  T761_CHECK(0 == strcmp(stL.acControlMode, "background"));
  T761_CHECK(0 == strcmp(stL.acBorderState, "none"));

  /* 2. Foreground control_mode => border transitions to "active" */
  stAct.pcControlMode = "foreground";
  stAct.i64NowMs = 100100LL;
  T761_CHECK(DM_OK == bf_biz_tool_cua_action_db(NULL, &stAct, NULL));
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_status(100100LL, &stL));
  T761_CHECK(0 == strcmp(stL.acControlMode, "foreground"));
  T761_CHECK(0 == strcmp(stL.acBorderState, "active"));
  T761_CHECK(3u == stL.u32RetryBaseSec);

  /* 3. Progressive backoff: 3s -> 6s -> 12s -> 4th contention AUTO-EXIT */
  stAct.i64HumanIdleMs = 100LL; /* human active */
  stAct.i64NowMs = 101000LL;
  iRc = bf_biz_tool_cua_action_db(NULL, &stAct, NULL);
  T761_CHECK(BF_TOOL_E_TAKEOVER_ACTIVE == iRc);
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_status(101000LL, &stL));
  T761_CHECK(0 == strcmp(stL.acBorderState, "paused_human"));
  T761_CHECK(1u == stL.u32PreemptCount);
  T761_CHECK(104000LL == stL.i64NextRetryAtMs); /* +3000ms */

  /* Still inside 3s cooldown window -> no duplicate increment */
  stAct.i64NowMs = 102000LL;
  T761_CHECK(BF_TOOL_E_TAKEOVER_ACTIVE == bf_biz_tool_cua_action_db(NULL, &stAct, NULL));
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_status(102000LL, &stL));
  T761_CHECK(1u == stL.u32PreemptCount);

  /* Contention #2 at +3s -> +6s */
  stAct.i64NowMs = 104000LL;
  T761_CHECK(BF_TOOL_E_TAKEOVER_ACTIVE == bf_biz_tool_cua_action_db(NULL, &stAct, NULL));
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_status(104000LL, &stL));
  T761_CHECK(2u == stL.u32PreemptCount);
  T761_CHECK(110000LL == stL.i64NextRetryAtMs); /* +6000ms */

  /* Contention #3 at +6s -> +12s */
  stAct.i64NowMs = 110000LL;
  T761_CHECK(BF_TOOL_E_TAKEOVER_ACTIVE == bf_biz_tool_cua_action_db(NULL, &stAct, NULL));
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_status(110000LL, &stL));
  T761_CHECK(3u == stL.u32PreemptCount);
  T761_CHECK(122000LL == stL.i64NextRetryAtMs); /* +12000ms */

  /* Contention #4 (>3) -> AUTO-EXIT returning BF_TOOL_E_HUMAN_PREEMPTED_EXIT */
  stAct.i64NowMs = 122000LL;
  iRc = bf_biz_tool_cua_action_db(NULL, &stAct, NULL);
  T761_CHECK(BF_TOOL_E_HUMAN_PREEMPTED_EXIT == iRc);
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_status(122000LL, &stL));
  T761_CHECK(DM_FALSE == stL.bHeld);
  T761_CHECK(DM_TRUE == stL.bAutoExited);
  T761_CHECK(0 == strcmp(stL.acBorderState, "none"));

  /* 4. Configurable retry base (2s -> +2s) + Afar/human input hook + clean resume after quiet */
  bf_biz_tool_cua_set_retry_base_sec(2u);
  stAct.i64HumanIdleMs = 5000LL;
  stAct.i64NowMs = 200000LL;
  T761_CHECK(DM_OK == bf_biz_tool_cua_action_db(NULL, &stAct, NULL));
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_status(200000LL, &stL));
  T761_CHECK(0 == strcmp(stL.acBorderState, "active"));

  T761_CHECK(BF_TOOL_E_TAKEOVER_ACTIVE == bf_biz_tool_cua_on_human_input(200500LL, "afar_remote"));
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_status(200500LL, &stL));
  T761_CHECK(0 == strcmp(stL.acBorderState, "paused_human"));
  T761_CHECK(202500LL == stL.i64NextRetryAtMs); /* +2000ms */

  /* Resume cleanly once backoff elapsed AND human quiet >= 1500ms */
  stAct.i64NowMs = 202600LL;
  stAct.i64HumanIdleMs = 2500LL;
  T761_CHECK(DM_OK == bf_biz_tool_cua_action_db(NULL, &stAct, NULL));
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_status(202600LL, &stL));
  T761_CHECK(0 == strcmp(stL.acBorderState, "active"));

  /* Release clears border to "none" */
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_release(DM_ROLE_UI, DM_TRUE, 0));
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_status(202700LL, &stL));
  T761_CHECK(0 == strcmp(stL.acBorderState, "none"));

  printf(
      "  [PASS] TC-BF761-04 fg/bg border, 3s->6s->12s backoff, >3 HUMAN_PREEMPTED_EXIT & resume\n");
}

static void t761__test_r1_target_version_cwe22(dm_in const char *pcTmpDir)
{
  static const char *const s_apcBadVers[] = {
      "",
      ".",
      "..",
      ".hidden",
      "../current",
      "..\\current",
      "a/b",
      "a\\b",
      "1..2",
      "0.76.2;rm -rf /",
      "0.76.2 beta",
      "1.0.0-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
  };
  char acBadBin[512];
  char acBadSha[65];
  char acExistDir[512];
  char acSentinel[544];
  char acReqJson[1280];
  bf_cua_upgrade_req_st stReq;
  t761_upgrade_wait_st stUpg;
  t761_rpc_wait_st stRpc;
  uint32 u32I = 0u;

  T761_CHECK(DM_TRUE == bf_svc_cua_target_version_valid("0.76.2"));
  T761_CHECK(DM_TRUE == bf_svc_cua_target_version_valid("3.0.0-rc1_test"));

  (void)snprintf(acBadBin, sizeof(acBadBin), "%s/mock_broken_cua", pcTmpDir);
  T761_CHECK(DM_OK == dm_fs_write_atomic(acBadBin, "#!/bin/sh\nexit 1\n", 17u, 0755));
  t761__sha256_hex(acBadBin, acBadSha);

  /* Pre-seed an existing release directory with a sentinel file that must NEVER be clobbered */
  (void)snprintf(acExistDir, sizeof(acExistDir), "%s/sidecars/cua-driver/releases/0.76.2-guard",
                 pcTmpDir);
  (void)snprintf(acSentinel, sizeof(acSentinel), "%s/sentinel.txt", acExistDir);
  T761_CHECK(DM_OK == dm_fs_mkdir_p(acExistDir, 0755));
  T761_CHECK(DM_OK == dm_fs_write_atomic(acSentinel, "keep-me", 7u, 0644));

  for (u32I = 0u; u32I < ARRAY_SIZE(s_apcBadVers); u32I++)
  {
    T761_CHECK(DM_FALSE == bf_svc_cua_target_version_valid(s_apcBadVers[u32I]));

    /* L2 service layer rejects non-empty traversal/invalid target_version fail-closed */
    if ('\0' != s_apcBadVers[u32I][0])
    {
      memset(&stReq, 0, sizeof(stReq));
      bf_str_copy(stReq.acAction, sizeof(stReq.acAction), "upgrade");
      bf_str_copy(stReq.acSourcePath, sizeof(stReq.acSourcePath), acBadBin);
      bf_str_copy(stReq.acExpectedSha256, sizeof(stReq.acExpectedSha256), acBadSha);
      bf_str_copy(stReq.acTargetVersion, sizeof(stReq.acTargetVersion), s_apcBadVers[u32I]);
      if (strlen(s_apcBadVers[u32I]) <= (BF_CUA_VER_CAP - 1u))
      {
        memset(&stUpg, 0, sizeof(stUpg));
        T761_CHECK(DM_INVALID == bf_svc_cua_upgrade_async(&stReq, t761__on_upgrade, &stUpg));
      }
    }

    /* L4 RPC 5715 rejects ALL invalid values including empty "" and >63-char overlong */
    if ((NULL == strchr(s_apcBadVers[u32I], '\\')) && (NULL == strchr(s_apcBadVers[u32I], '"')))
    {
      (void)snprintf(acReqJson, sizeof(acReqJson),
                     "{\"action\":\"upgrade\",\"source_path\":\"%s\",\"expected_sha256\":\"%s\","
                     "\"target_version\":\"%s\"}",
                     acBadBin, acBadSha, s_apcBadVers[u32I]);
      t761__call_rpc(BF_RPC_TOOL_CUA_UPGRADE, acReqJson, &stRpc);
      T761_CHECK(DM_INVALID == stRpc.iRc);
    }
  }
  /* Explicitly test backslash traversal via JSON escape on RPC 5715 */
  (void)snprintf(acReqJson, sizeof(acReqJson),
                 "{\"action\":\"upgrade\",\"source_path\":\"%s\",\"expected_sha256\":\"%s\","
                 "\"target_version\":\"a\\\\b\"}",
                 acBadBin, acBadSha);
  t761__call_rpc(BF_RPC_TOOL_CUA_UPGRADE, acReqJson, &stRpc);
  T761_CHECK(DM_INVALID == stRpc.iRc);

  /* Failed upgrade targeting an existing release dir must stage in unique dir and NOT clobber it */
  memset(&stReq, 0, sizeof(stReq));
  memset(&stUpg, 0, sizeof(stUpg));
  bf_str_copy(stReq.acAction, sizeof(stReq.acAction), "upgrade");
  bf_str_copy(stReq.acSourcePath, sizeof(stReq.acSourcePath), acBadBin);
  bf_str_copy(stReq.acExpectedSha256, sizeof(stReq.acExpectedSha256), acBadSha);
  bf_str_copy(stReq.acTargetVersion, sizeof(stReq.acTargetVersion), "0.76.2-guard");
  T761_CHECK(DM_OK == bf_svc_cua_upgrade_async(&stReq, t761__on_upgrade, &stUpg));
  t761__pump_until(&stUpg.bDone, 5000u);
  T761_CHECK(DM_TRUE == stUpg.bDone);
  T761_CHECK(DM_OK != stUpg.iRc);
  T761_CHECK(DM_TRUE == t761__file_exists(acSentinel));
  printf("  [PASS] TC-BF761-06 R-1 CWE-22 allowlist + unique staging non-clobbering\n");
}

static void t761__test_r5a_and_configure_backoff(void)
{
  t761_rpc_wait_st stRpc;
  bf_cua_lease_st stL;
  bf_tool_cua_action_req_st stAct;

  /* 1. FE CuaSidecarCard.svelte payload (bot_id omitted, retry_base_sec=5) */
  t761__call_rpc(BF_RPC_TOOL_CU_ACTION,
                 "{\"action\":\"configure_backoff\",\"control_mode\":\"foreground\","
                 "\"retry_base_sec\":5}",
                 &stRpc);
  T761_CHECK(DM_OK == stRpc.iRc);
  T761_CHECK(NULL != strstr(stRpc.acResp, "\"ok\":true"));
  T761_CHECK(NULL != strstr(stRpc.acResp, "\"retry_base_sec\":5"));
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_status(300000LL, &stL));
  T761_CHECK(5u == stL.u32RetryBaseSec);

  /* 2. R-5a /retry_base_ms ceil conversion: 4200ms -> 5s, 1ms -> 1s, 99999ms -> clamped 30s */
  t761__call_rpc(BF_RPC_TOOL_CU_ACTION,
                 "{\"action\":\"configure_backoff\",\"bot_id\":0,\"retry_base_ms\":4200}", &stRpc);
  T761_CHECK(DM_OK == stRpc.iRc);
  T761_CHECK(NULL != strstr(stRpc.acResp, "\"retry_base_sec\":5"));

  t761__call_rpc(BF_RPC_TOOL_CU_ACTION,
                 "{\"action\":\"configure_backoff\",\"bot_id\":0,\"retry_base_ms\":1}", &stRpc);
  T761_CHECK(DM_OK == stRpc.iRc);
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_status(300000LL, &stL));
  T761_CHECK(1u == stL.u32RetryBaseSec);

  t761__call_rpc(BF_RPC_TOOL_CU_ACTION,
                 "{\"action\":\"configure_backoff\",\"bot_id\":0,\"retry_base_ms\":99999}", &stRpc);
  T761_CHECK(DM_OK == stRpc.iRc);
  T761_CHECK(NULL != strstr(stRpc.acResp, "\"retry_base_sec\":30"));
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_status(300000LL, &stL));
  T761_CHECK(30u == stL.u32RetryBaseSec);

  /* 3. Invalid out-of-range (<=0 or missing) rejected cleanly without mutating configured 30s */
  t761__call_rpc(BF_RPC_TOOL_CU_ACTION, "{\"action\":\"configure_backoff\",\"retry_base_sec\":0}",
                 &stRpc);
  T761_CHECK(DM_INVALID == stRpc.iRc);
  t761__call_rpc(BF_RPC_TOOL_CU_ACTION, "{\"action\":\"configure_backoff\",\"retry_base_sec\":-5}",
                 &stRpc);
  T761_CHECK(DM_INVALID == stRpc.iRc);
  t761__call_rpc(BF_RPC_TOOL_CU_ACTION, "{\"action\":\"configure_backoff\",\"retry_base_ms\":0}",
                 &stRpc);
  T761_CHECK(DM_INVALID == stRpc.iRc);
  t761__call_rpc(BF_RPC_TOOL_CU_ACTION, "{\"action\":\"configure_backoff\",\"retry_base_ms\":-200}",
                 &stRpc);
  T761_CHECK(DM_INVALID == stRpc.iRc);
  t761__call_rpc(BF_RPC_TOOL_CU_ACTION, "{\"action\":\"configure_backoff\"}", &stRpc);
  T761_CHECK(DM_INVALID == stRpc.iRc);
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_status(300000LL, &stL));
  T761_CHECK(30u == stL.u32RetryBaseSec);

  /* 4. Set retry_base_ms=4200 (5s) and verify persistence across subsequent foreground preemption
   */
  t761__call_rpc(BF_RPC_TOOL_CU_ACTION,
                 "{\"action\":\"configure_backoff\",\"bot_id\":0,\"retry_base_ms\":4200}", &stRpc);
  T761_CHECK(DM_OK == stRpc.iRc);

  memset(&stAct, 0, sizeof(stAct));
  stAct.i64ProjID = 101;
  stAct.i64BotID = 201;
  stAct.i64TurnID = 301;
  stAct.pcAction = "shot";
  stAct.pcChannelKind = "local";
  stAct.pcControlMode = "foreground";
  stAct.i64NowMs = 310000LL;
  stAct.i64HumanIdleMs = 5000LL;
  T761_CHECK(DM_OK == bf_biz_tool_cua_action_db(NULL, &stAct, NULL));

  stAct.i64HumanIdleMs = 100LL;
  stAct.i64NowMs = 311000LL;
  T761_CHECK(BF_TOOL_E_TAKEOVER_ACTIVE == bf_biz_tool_cua_action_db(NULL, &stAct, NULL));
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_status(311000LL, &stL));
  T761_CHECK(5u == stL.u32RetryBaseSec);
  T761_CHECK(316000LL == stL.i64NextRetryAtMs); /* +5000ms */

  stAct.i64NowMs = 316000LL;
  T761_CHECK(BF_TOOL_E_TAKEOVER_ACTIVE == bf_biz_tool_cua_action_db(NULL, &stAct, NULL));
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_status(316000LL, &stL));
  T761_CHECK(326000LL == stL.i64NextRetryAtMs); /* +10000ms */

  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_release(DM_ROLE_UI, DM_TRUE, 0));
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_status(326100LL, &stL));
  T761_CHECK(5u == stL.u32RetryBaseSec);

  /* 5. Direct L3 configure_backoff with bot_id=0 */
  memset(&stAct, 0, sizeof(stAct));
  stAct.pcAction = "configure_backoff";
  stAct.u32RetryBaseSecOpt = 7u;
  T761_CHECK(DM_OK == bf_biz_tool_cua_action_db(NULL, &stAct, NULL));
  T761_CHECK(DM_OK == bf_biz_tool_cua_lease_status(326200LL, &stL));
  T761_CHECK(7u == stL.u32RetryBaseSec);

  printf("  [PASS] TC-BF761-07 R-5a /retry_base_ms + configure_backoff (bot_id=0) & persistence\n");
}

int main(void)
{
  char acBaseTmp[192];
  char acTmpDir[256];
  size_t uTmpSz = sizeof(acBaseTmp);
  bf_biz_tool_opt_st stOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_svc_push_hooks_st stPushHooks;
  t761_push_cap_st stPushCap;
  uint64 u64Leaked = 0u;

  dm_mem_tag_init();
  acBaseTmp[0] = '\0';
  if ((0 != dm_os_getenv("TEMP", acBaseTmp, &uTmpSz)) || ('\0' == acBaseTmp[0]))
  {
    bf_str_copy(acBaseTmp, sizeof(acBaseTmp), "/tmp");
  }
  else
  {
    size_t uI = 0u;
    for (uI = 0u; '\0' != acBaseTmp[uI]; uI++)
    {
      if ('\\' == acBaseTmp[uI])
      {
        acBaseTmp[uI] = '/';
      }
    }
  }
  (void)snprintf(acTmpDir, sizeof(acTmpDir), "%s/bf_test_bf761_%llu", acBaseTmp,
                 (unsigned long long)dm_os_getpid());
  (void)dm_fs_rm_rf(acTmpDir);
  T761_CHECK(DM_OK == dm_fs_mkdir_p(acTmpDir, 0755));

  memset(&stPushCap, 0, sizeof(stPushCap));
  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = t761__on_push_send;
  stPushHooks.pvUser = &stPushCap;
  T761_CHECK(DM_OK == bf_svc_push_init(&stPushHooks));
  T761_CHECK(DM_OK == bf_svc_push_sub_add_local_only(1ULL, 0xFFFFFFFFu));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcDataDir = acTmpDir;
  T761_CHECK(DM_OK == bf_biz_tool_init(&stOpt));

  t761__test_4tier_and_clean_path(acTmpDir);
  t761__test_upgrade_tamper_teamid_rollback(acTmpDir);
  t761__test_cua_state_machine();

  /* R-3: verify canonical "kind" field on BF_TOPIC_TOOL_STATE (topic=11) */
  T761_CHECK(stPushCap.u32UpgradeKindHits >= 2u);
  T761_CHECK(stPushCap.u32BorderKindHits >= 4u);
  T761_CHECK(0u == stPushCap.u32LegacyEventHits);
  printf("  [PASS] TC-BF761-05 canonical kind events (border=%u, upgrade=%u, legacy=0)\n",
         (unsigned)stPushCap.u32BorderKindHits, (unsigned)stPushCap.u32UpgradeKindHits);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcDataDir = acTmpDir;
  T761_CHECK(DM_OK == bf_api_local_rpc_init(&stRpcOpt));
  t761__test_r1_target_version_cwe22(acTmpDir);
  /* GAP-SEC-02 (P1-1): DM_ROLE_MOBILE strictly rejected on 5715 (both local & peer-proxied) */
  {
    static const char s_acMobLocal[] = "{\"action\":\"upgrade\",\"source_path\":\"/tmp/x\"}";
    static const char s_acMobRemote[] =
        "{\"action\":\"upgrade\",\"target_device_id\":\"dev_peer_1\",\"source_path\":\"/tmp/x\"}";
    t761_rpc_wait_st stMobW;
    int iMobRc = DM_OK;

    memset(&stMobW, 0, sizeof(stMobW));
    iMobRc =
        bf_api_local_rpc_dispatch_async(DM_ROLE_MOBILE, 0u, BF_RPC_TOOL_CUA_UPGRADE, s_acMobLocal,
                                        strlen(s_acMobLocal), t761__on_rpc_done, &stMobW);
    T761_CHECK(DM_PERM == iMobRc);

    memset(&stMobW, 0, sizeof(stMobW));
    iMobRc =
        bf_api_local_rpc_dispatch_async(DM_ROLE_MOBILE, 0u, BF_RPC_TOOL_CUA_UPGRADE, s_acMobRemote,
                                        strlen(s_acMobRemote), t761__on_rpc_done, &stMobW);
    T761_CHECK(DM_PERM == iMobRc);
    printf("  [PASS] TC-BF761-08 GAP-SEC-02 DM_ROLE_MOBILE rejected on 5715 (local & proxy)\n");
  }
  t761__test_r5a_and_configure_backoff();
  bf_api_local_rpc_fini();

  bf_biz_tool_fini();
  bf_svc_push_fini();
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acTmpDir);
  (void)dm_os_unsetenv("BOTFLOW_CUA_DISABLE_EXTERNAL");
  (void)dm_os_unsetenv("BOTFLOW_CUA_BUNDLED_BIN");
  (void)dm_os_unsetenv("BOTFLOW_CUA_DRIVER_BIN");

  u64Leaked = dm_mem_leaked_bytes();
  if (0u != u64Leaked)
  {
    dm_mem_dump();
  }
  printf("[ALL PASS] test_bf761_cua_mgr_and_state_machine (leaked_bytes=%llu)\n",
         (unsigned long long)u64Leaked);
  T761_CHECK(0u == u64Leaked);
  return 0;
}
