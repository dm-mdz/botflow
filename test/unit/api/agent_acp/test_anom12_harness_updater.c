/**
 ******************************************************************************
 * @file    test_anom12_harness_updater.c
 * @brief   子轨 4D (ANOM-12) 底层 Harness（含 agy update）空闲静默自动更新器 L1 单测：
 *          - TC-A12-01: 5 项空闲锁拦截验证；
 *          - TC-A12-02: 空闲达标静默更新 + 预停本厂商空闲进程 + 24h 节流与重启重载；
 *          - TC-A12-03: 失败静默指数退避（1h -> 6h -> 24h 封顶）与成功后 streak 归零；
 *          - TC-A12-04: 自定义路径覆盖保护与未装厂商跳过；
 *          - TC-A12-05: 同厂商在途保护与异厂商并发放行 + fini 安全清理（0 dm_mem 泄漏）；
 *          - TC-A12-06: 同厂商在途退出前先清 bInFlight 再回调 on_settled（exit 0 与 exit 1）。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "common/bf_common_util.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);          \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ(a, b)                                                                            \
  do                                                                                               \
  {                                                                                                \
    long long _va = (long long)(a);                                                                \
    long long _vb = (long long)(b);                                                                \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, #b,   \
              _vb);                                                                                \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define ASSERT_STR_EQ(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    const char *_sa = (a);                                                                         \
    const char *_sb = (b);                                                                         \
    if ((NULL == _sa) || (NULL == _sb) || (0 != strcmp(_sa, _sb)))                                 \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: '%s' != '%s'\n", __FILE__, __LINE__,                          \
              (NULL != _sa) ? _sa : "(null)", (NULL != _sb) ? _sb : "(null)");                     \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct a12_spawn_ctx
{
  uint32 u32Calls;
  char acLastVendor[32];
  char acLastExe[512];
  char acLastArg0[128];
  char acLastArg1[128];
  char acLastArg2[128];
  uint32 u32LastArgCnt;
  int iNextExitCode;
  char acNextTail[128];
  bool_t bSawAgyBusyDuringHook;
  bool_t bSawCodexBusyDuringHook;
  bool_t bTestRunnerSuspend;
  const char *pcRunnerCwd;
  int iAcquireRcWhileBusy;
  bool_t bRunnerSuspendedWhileBusy;
  bool_t bRunnerFinishedWhileBusy;
  uint8 u8LivenessAliveWhileSuspended;
  bool_t bWatchdogTrippedWhileSuspended;
} a12_spawn_ctx_st;

typedef struct a12_settled_ctx
{
  uint32 u32Calls;
  char acLastVendor[32];
  bool_t bBusyDuringCallback;
} a12_settled_ctx_st;

static a12_settled_ctx_st g_stSettledCtx;

static void a12_on_settled(dm_in const char *pcVendor)
{
  g_stSettledCtx.u32Calls++;
  bf_str_copy(g_stSettledCtx.acLastVendor, sizeof(g_stSettledCtx.acLastVendor), pcVendor);
  g_stSettledCtx.bBusyDuringCallback = bf_acp__updater_is_vendor_busy(pcVendor);
}

static int a12_spawn_hook(dm_in const char *pcVendor, dm_in const char *pcExe,
                          dm_in const char *const *ppcArgs, dm_in uint32 u32ArgCnt,
                          dm_out int *piExitCodeOut, dm_out char *pcTailOut, dm_in size_t uTailCap,
                          dm_io void *pvUser)
{
  a12_spawn_ctx_st *pstC = (a12_spawn_ctx_st *)pvUser;

  pstC->u32Calls++;
  bf_str_copy(pstC->acLastVendor, sizeof(pstC->acLastVendor), pcVendor);
  bf_str_copy(pstC->acLastExe, sizeof(pstC->acLastExe), pcExe);
  pstC->u32LastArgCnt = u32ArgCnt;
  pstC->acLastArg0[0] = '\0';
  pstC->acLastArg1[0] = '\0';
  pstC->acLastArg2[0] = '\0';
  if ((u32ArgCnt > 0u) && (NULL != ppcArgs[0]))
    bf_str_copy(pstC->acLastArg0, sizeof(pstC->acLastArg0), ppcArgs[0]);
  if ((u32ArgCnt > 1u) && (NULL != ppcArgs[1]))
    bf_str_copy(pstC->acLastArg1, sizeof(pstC->acLastArg1), ppcArgs[1]);
  if ((u32ArgCnt > 2u) && (NULL != ppcArgs[2]))
    bf_str_copy(pstC->acLastArg2, sizeof(pstC->acLastArg2), ppcArgs[2]);
  pstC->bSawAgyBusyDuringHook = bf_acp__updater_is_vendor_busy("agy");
  pstC->bSawCodexBusyDuringHook = bf_acp__updater_is_vendor_busy("codex");

  if (DM_TRUE == pstC->bTestRunnerSuspend)
  {
    bf_acp_spawn_req_st stReq;
    uint32 u32Slot = 0u;
    bf_acp_turn_runner_st *pstRun = &g_astAcpRunners[0];

    memset(&stReq, 0, sizeof(stReq));
    stReq.i64BotID = 77;
    stReq.i64ConvID = 101;
    stReq.pcVendor = "agy";
    stReq.pcCwd = pstC->pcRunnerCwd;
    pstC->iAcquireRcWhileBusy = bf_acp_acquire_slot(&stReq, &u32Slot);

    memset(pstRun, 0, sizeof(*pstRun));
    pstRun->bUsed = DM_TRUE;
    pstRun->u64RunSeq = 1u;
    pstRun->i64BotID = 77;
    pstRun->i64ConvID = 101;
    pstRun->i64TurnID = 9001;
    pstRun->u32SlotID = 0u;
    pstRun->u64LastProgressMonoMs = 1000ULL;
    pstRun->bWaitUpdaterSettle = DM_TRUE;
    bf_str_copy(pstRun->acVendor, sizeof(pstRun->acVendor), "agy");
    bf_str_copy(pstRun->acCwd, sizeof(pstRun->acCwd), pstC->pcRunnerCwd);

    /* Calling settled while still busy drives bf_acp__runner_launch -> DM_BUSY -> re-suspends */
    bf_acp__runner_on_updater_settled("agy");
    pstC->bRunnerSuspendedWhileBusy = pstRun->bWaitUpdaterSettle;
    pstC->bRunnerFinishedWhileBusy = pstRun->bFinished;
    pstC->u8LivenessAliveWhileSuspended =
        bf_acp__runner_tick_liveness(pstRun, pstRun->u64LastProgressMonoMs + 900000ULL);
    pstC->bWatchdogTrippedWhileSuspended = pstRun->bWatchdogTripped;
  }

  *piExitCodeOut = pstC->iNextExitCode;
  bf_str_copy(pcTailOut, uTailCap, pstC->acNextTail);
  return DM_OK;
}

static void a12_probe_done(dm_in int iRc, dm_io void *pvUser)
{
  int *piDone = (int *)pvUser;
  (void)iRc;
  *piDone = 1;
}

static int a12_make_tmp_dir(dm_in const char *pcTag, dm_out char *pcOut, dm_in size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8Rand[4];

  memset(acTmp, 0, sizeof(acTmp));
  if (0 != dm_os_tmpdir(acTmp, &uLen))
  {
    return -1;
  }
  memset(au8Rand, 0, sizeof(au8Rand));
  if (DM_OK != dm_crypto_random(au8Rand, sizeof(au8Rand)))
  {
    return -1;
  }
  (void)snprintf(pcOut, uCap, "%s/bf_a12_%s_%u_%02x%02x%02x%02x", acTmp, pcTag,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  return (DM_OK == dm_fs_mkdir_p(pcOut, 0700)) ? 0 : -1;
}

static int a12_write_stub_cli(dm_in const char *pcBinDir, dm_in bool_t bWin,
                              dm_in const char *pcName, dm_in const char *pcVerOut)
{
  char acFile[640];
  char acBody[512];

  if (DM_TRUE == bWin)
  {
    (void)snprintf(acFile, sizeof(acFile), "%s/%s.cmd", pcBinDir, pcName);
    if (0 == strcmp(pcName, "claude"))
    {
      (void)snprintf(acBody, sizeof(acBody),
                     "@echo off\r\nif \"%%1\"==\"auth\" (\r\n  echo {\"loggedIn\":true}\r\n  "
                     "exit /b 0\r\n)\r\necho %s\r\nexit /b 0\r\n",
                     pcVerOut);
    }
    else
    {
      (void)snprintf(acBody, sizeof(acBody), "@echo off\r\necho %s\r\nexit /b 0\r\n", pcVerOut);
    }
    return (DM_OK == dm_fs_write_atomic(acFile, acBody, strlen(acBody), 0755)) ? 0 : -1;
  }

  (void)snprintf(acFile, sizeof(acFile), "%s/%s", pcBinDir, pcName);
  if (0 == strcmp(pcName, "claude"))
  {
    (void)snprintf(acBody, sizeof(acBody),
                   "#!/bin/sh\nif [ \"$1\" = \"auth\" ]; then\n  echo '{\"loggedIn\":true}'\n  "
                   "exit 0\nfi\necho '%s'\nexit 0\n",
                   pcVerOut);
  }
  else
  {
    (void)snprintf(acBody, sizeof(acBody), "#!/bin/sh\necho '%s'\nexit 0\n", pcVerOut);
  }
  return (DM_OK == dm_fs_write_atomic(acFile, acBody, strlen(acBody), 0755)) ? 0 : -1;
}

typedef struct a12_env_backup
{
  char acPath[4096];
  char acHome[512];
  char acUserProfile[512];
  char acAppData[512];
  char acLocalAppData[512];
} a12_env_backup_st;

static void a12_env_save_and_set(dm_in const char *pcKey, dm_in const char *pcVal,
                                 dm_out char *pcBackup, dm_in size_t uCap)
{
  size_t uLen = uCap;
  memset(pcBackup, 0, uCap);
  (void)dm_os_getenv(pcKey, pcBackup, &uLen);
  (void)dm_os_setenv(pcKey, pcVal);
}

static void a12_env_restore(dm_in const char *pcKey, dm_in const char *pcBackup)
{
  if ('\0' != pcBackup[0])
  {
    (void)dm_os_setenv(pcKey, pcBackup);
  }
}

static int a12_setup_fake_path_and_probe(dm_in const char *pcWorkDir,
                                         dm_out a12_env_backup_st *pstEnvBak,
                                         dm_out char *pcBinDirOut, dm_in size_t uBinCap)
{
  char acCmdExe[512];
  char acNewPath[1024];
  bool_t bWin = DM_FALSE;
  int iDone = 0;

  memset(pstEnvBak, 0, sizeof(*pstEnvBak));
  memset(acCmdExe, 0, sizeof(acCmdExe));
  bWin = catalog_find_bin_in_path("cmd.exe", acCmdExe, sizeof(acCmdExe));

  (void)snprintf(pcBinDirOut, uBinCap, "%s/bin", pcWorkDir);
  if (DM_OK != dm_fs_mkdir_p(pcBinDirOut, 0700))
  {
    return -1;
  }
  if ((0 != a12_write_stub_cli(pcBinDirOut, bWin, "agy", "1.4.2")) ||
      (0 != a12_write_stub_cli(pcBinDirOut, bWin, "claude", "2.1.0")) ||
      (0 != a12_write_stub_cli(pcBinDirOut, bWin, "npm", "10.8.0")))
  {
    return -1;
  }

  if (DM_TRUE == bWin)
  {
    char acSysDir[512];
    char *pcSlash = NULL;
    bf_str_copy(acSysDir, sizeof(acSysDir), acCmdExe);
    pcSlash = strrchr(acSysDir, '\\');
    if (NULL == pcSlash)
      pcSlash = strrchr(acSysDir, '/');
    if (NULL != pcSlash)
      *pcSlash = '\0';
    (void)snprintf(acNewPath, sizeof(acNewPath), "%s;%s", pcBinDirOut, acSysDir);
  }
  else
  {
    (void)snprintf(acNewPath, sizeof(acNewPath), "%s:/bin:/usr/bin", pcBinDirOut);
  }
  a12_env_save_and_set("PATH", acNewPath, pstEnvBak->acPath, sizeof(pstEnvBak->acPath));
  a12_env_save_and_set("HOME", pcWorkDir, pstEnvBak->acHome, sizeof(pstEnvBak->acHome));
  a12_env_save_and_set("USERPROFILE", pcWorkDir, pstEnvBak->acUserProfile,
                       sizeof(pstEnvBak->acUserProfile));
  a12_env_save_and_set("APPDATA", pcWorkDir, pstEnvBak->acAppData, sizeof(pstEnvBak->acAppData));
  a12_env_save_and_set("LOCALAPPDATA", pcWorkDir, pstEnvBak->acLocalAppData,
                       sizeof(pstEnvBak->acLocalAppData));

  if (DM_OK != catalog_probe_local_clis_ex(DM_TRUE, a12_probe_done, &iDone))
  {
    return -1;
  }
  while (0 == iDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  return 0;
}

static int a12_read_next_due(dm_in const char *pcStatePath, dm_in const char *pcVendor,
                             dm_out int64 *pi64NextDue, dm_out uint32 *pu32Streak,
                             dm_out int *piExitCode)
{
  char *pcData = NULL;
  size_t uLen = 0u;
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  char acPtr[96];

  if ((DM_OK != dm_fs_read_file(pcStatePath, 65536u, &pcData, &uLen)) || (NULL == pcData))
  {
    return -1;
  }
  pstDoc = dm_json_read(pcData, uLen, 65536u, &iErr);
  dm_free(pcData);
  if (NULL == pstDoc)
  {
    return -1;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  (void)snprintf(acPtr, sizeof(acPtr), "/vendors/%s/next_due_utc_ms", pcVendor);
  *pi64NextDue = dm_json_int(pstRoot, acPtr, -1);
  (void)snprintf(acPtr, sizeof(acPtr), "/vendors/%s/fail_streak", pcVendor);
  *pu32Streak = (uint32)dm_json_u64(pstRoot, acPtr, 999u);
  (void)snprintf(acPtr, sizeof(acPtr), "/vendors/%s/last_exit_code", pcVendor);
  *piExitCode = (int)dm_json_int(pstRoot, acPtr, 999);
  dm_json_doc_free(pstDoc);
  return 0;
}

static void a12_reset_acp_slots_and_procs(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    bf_acp__proc_stop_timer(&g_stAcpMgr.astProcs[u32I]);
    memset(&g_stAcpMgr.astProcs[u32I], 0, sizeof(g_stAcpMgr.astProcs[u32I]));
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp__slot_stop_timer(&g_stAcpMgr.astSlots[u32I]);
    memset(&g_stAcpMgr.astSlots[u32I], 0, sizeof(g_stAcpMgr.astSlots[u32I]));
    memset(&g_astAcpRunners[u32I], 0, sizeof(g_astAcpRunners[u32I]));
  }
}

static int test_tc_a12_01_idle_locks(dm_in const char *pcStatePath)
{
  a12_spawn_ctx_st stCtx;
  bf_acp_updater_test_opt_st stOpt;
  uint64 u64NowMono = 1000000ULL;
  int64 i64NowUtc = 1766100000000LL;

  memset(&stCtx, 0, sizeof(stCtx));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.bEnabled = DM_TRUE;
  stOpt.pcStatePathOpt = pcStatePath;
  stOpt.pfSpawnHook = a12_spawn_hook;
  stOpt.pvUser = &stCtx;

  a12_reset_acp_slots_and_procs();
  bf_acp__updater_fini();
  bf_acp__updater_init();
  bf_acp__updater_set_test_hooks(&stOpt);

  /* Lock 1: active turn on proc/slot */
  g_stAcpMgr.astProcs[0].bUsed = DM_TRUE;
  g_stAcpMgr.astProcs[0].eState = BF_ACP_ST_READY;
  g_stAcpMgr.astProcs[0].u32ActiveTurns = 1u;
  ASSERT_EQ(bf_acp__updater_tick_now(u64NowMono, i64NowUtc), 0u);
  ASSERT_EQ(stCtx.u32Calls, 0u);
  g_stAcpMgr.astProcs[0].u32ActiveTurns = 0u;

  /* Lock 2: pre-slot active runner */
  g_astAcpRunners[0].bUsed = DM_TRUE;
  g_astAcpRunners[0].u32SlotID = 0u;
  ASSERT_EQ(bf_acp__updater_tick_now(u64NowMono, i64NowUtc), 0u);
  ASSERT_EQ(stCtx.u32Calls, 0u);
  g_astAcpRunners[0].bUsed = DM_FALSE;

  /* Lock 3: ANOM-15 async subagent armed / stream active / held prompt req */
  g_stAcpMgr.astSlots[0].bUsed = DM_TRUE;
  g_stAcpMgr.astSlots[0].eState = BF_ACP_ST_READY;
  g_stAcpMgr.astSlots[0].bAsyncSubagentArmed = DM_TRUE;
  ASSERT_EQ(bf_acp__updater_tick_now(u64NowMono, i64NowUtc), 0u);
  g_stAcpMgr.astSlots[0].bAsyncSubagentArmed = DM_FALSE;
  g_stAcpMgr.astSlots[0].bAsyncStreamActive = DM_TRUE;
  ASSERT_EQ(bf_acp__updater_tick_now(u64NowMono, i64NowUtc), 0u);
  g_stAcpMgr.astSlots[0].bAsyncStreamActive = DM_FALSE;
  g_stAcpMgr.astSlots[0].u64HeldAsyncPromptReqID = 42ULL;
  ASSERT_EQ(bf_acp__updater_tick_now(u64NowMono, i64NowUtc), 0u);
  g_stAcpMgr.astSlots[0].u64HeldAsyncPromptReqID = 0u;

  /* Lock 4: transitional slot (bCancellingTurn / bHandoffInFlight / STARTING) */
  g_stAcpMgr.astSlots[0].bCancellingTurn = DM_TRUE;
  ASSERT_EQ(bf_acp__updater_tick_now(u64NowMono, i64NowUtc), 0u);
  g_stAcpMgr.astSlots[0].bCancellingTurn = DM_FALSE;
  g_stAcpMgr.astSlots[0].bHandoffInFlight = DM_TRUE;
  ASSERT_EQ(bf_acp__updater_tick_now(u64NowMono, i64NowUtc), 0u);
  g_stAcpMgr.astSlots[0].bHandoffInFlight = DM_FALSE;
  g_stAcpMgr.astSlots[0].eState = BF_ACP_ST_HANDSHAKING;
  ASSERT_EQ(bf_acp__updater_tick_now(u64NowMono, i64NowUtc), 0u);
  g_stAcpMgr.astSlots[0].eState = BF_ACP_ST_READY;

  /* Lock 5: quiet window < 5m (only 60s elapsed) */
  g_stAcpMgr.astSlots[0].u64LastActiveMonoMs = u64NowMono - 60000ULL;
  ASSERT_EQ(bf_acp__updater_tick_now(u64NowMono, i64NowUtc), 0u);
  ASSERT_EQ(stCtx.u32Calls, 0u);

  a12_reset_acp_slots_and_procs();
  bf_acp__updater_fini();
  return 0;
}

static int test_tc_a12_02_idle_update_drain_and_24h_throttle(dm_in const char *pcStatePath)
{
  a12_spawn_ctx_st stCtx;
  bf_acp_updater_test_opt_st stOpt;
  uint64 u64NowMono = 2000000ULL;
  int64 i64T0 = 1766100000000LL;
  int64 i64NextDue = 0;
  uint32 u32Streak = 0u;
  int iExit = -1;

  (void)dm_fs_rm_rf(pcStatePath);
  memset(&stCtx, 0, sizeof(stCtx));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.bEnabled = DM_TRUE;
  stOpt.pcStatePathOpt = pcStatePath;
  stOpt.pfSpawnHook = a12_spawn_hook;
  stOpt.pvUser = &stCtx;

  a12_reset_acp_slots_and_procs();
  /* Prevent claude from also running by temporarily setting custom override in TC-02 */
  ASSERT_EQ(catalog_cli_override_set("claude", "/custom/claude", NULL, NULL), DM_OK);

  /* Place an idle agy proc + slot (>5m idle) to verify pre-drain without touching SQLite */
  g_stAcpMgr.astProcs[0].bUsed = DM_TRUE;
  g_stAcpMgr.astProcs[0].u32ProcID = 1u;
  g_stAcpMgr.astProcs[0].eState = BF_ACP_ST_READY;
  g_stAcpMgr.astProcs[0].hProc = BF_PROC_H_INVALID;
  g_stAcpMgr.astProcs[0].u32AttachedSlots = 1u;
  g_stAcpMgr.astProcs[0].u64LastActiveMonoMs = u64NowMono - 400000ULL;
  bf_str_copy(g_stAcpMgr.astProcs[0].acVendor, sizeof(g_stAcpMgr.astProcs[0].acVendor), "agy");

  g_stAcpMgr.astSlots[0].bUsed = DM_TRUE;
  g_stAcpMgr.astSlots[0].u32SlotID = 1u;
  g_stAcpMgr.astSlots[0].u32ProcID = 1u;
  g_stAcpMgr.astSlots[0].eState = BF_ACP_ST_READY;
  g_stAcpMgr.astSlots[0].u64LastActiveMonoMs = u64NowMono - 400000ULL;
  bf_str_copy(g_stAcpMgr.astSlots[0].acVendor, sizeof(g_stAcpMgr.astSlots[0].acVendor), "agy");
  bf_str_copy(g_stAcpMgr.astSlots[0].acNativeSessID, sizeof(g_stAcpMgr.astSlots[0].acNativeSessID),
              "sess-keep-db-id");

  bf_acp__updater_fini();
  bf_acp__updater_init();
  bf_acp__updater_set_test_hooks(&stOpt);

  ASSERT_EQ(bf_acp__updater_tick_now(u64NowMono, i64T0), 1u);
  ASSERT_EQ(stCtx.u32Calls, 1u);
  ASSERT_STR_EQ(stCtx.acLastVendor, "agy");
  ASSERT_EQ(stCtx.u32LastArgCnt, 1u);
  ASSERT_STR_EQ(stCtx.acLastArg0, "update");

  /* Idle agy proc was drained & stopped cleanly, slot detached */
  ASSERT_EQ(g_stAcpMgr.astSlots[0].bUsed, DM_FALSE);
  ASSERT_EQ(g_stAcpMgr.astProcs[0].bCleanStopRequested, DM_TRUE);
  ASSERT_EQ(g_stAcpMgr.astProcs[0].eState, BF_ACP_ST_STOPPING);

  /* State file persisted with +24h next_due_utc_ms */
  ASSERT_EQ(a12_read_next_due(pcStatePath, "agy", &i64NextDue, &u32Streak, &iExit), 0);
  ASSERT_EQ(i64NextDue, i64T0 + 86400000LL);
  ASSERT_EQ(u32Streak, 0u);
  ASSERT_EQ(iExit, 0);

  /* Simulate stopped proc exit completed; tick within 24h must be throttled */
  a12_reset_acp_slots_and_procs();
  ASSERT_EQ(bf_acp__updater_tick_now(u64NowMono + 1000ULL, i64T0 + 3600000LL), 0u);
  ASSERT_EQ(stCtx.u32Calls, 1u);

  /* Restart & reload from state file: still throttled within 24h, runs after 24h */
  bf_acp__updater_fini();
  bf_acp__updater_init();
  bf_acp__updater_set_test_hooks(&stOpt);
  ASSERT_EQ(bf_acp__updater_tick_now(u64NowMono + 2000ULL, i64T0 + 86399000LL), 0u);
  ASSERT_EQ(stCtx.u32Calls, 1u);
  ASSERT_EQ(bf_acp__updater_tick_now(u64NowMono + 3000ULL, i64T0 + 86400000LL), 1u);
  ASSERT_EQ(stCtx.u32Calls, 2u);

  ASSERT_EQ(catalog_cli_override_set("claude", "", NULL, NULL), DM_OK);
  bf_acp__updater_fini();
  return 0;
}

static int test_tc_a12_03_fail_backoff_and_recovery(dm_in const char *pcStatePath)
{
  a12_spawn_ctx_st stCtx;
  bf_acp_updater_test_opt_st stOpt;
  uint64 u64Mono = 3000000ULL;
  int64 i64T = 1766200000000LL;
  int64 i64NextDue = 0;
  uint32 u32Streak = 0u;
  int iExit = 0;

  (void)dm_fs_rm_rf(pcStatePath);
  a12_reset_acp_slots_and_procs();
  ASSERT_EQ(catalog_cli_override_set("claude", "/custom/claude", NULL, NULL), DM_OK);

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iNextExitCode = 1;
  bf_str_copy(stCtx.acNextTail, sizeof(stCtx.acNextTail), "network_timeout");

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.bEnabled = DM_TRUE;
  stOpt.pcStatePathOpt = pcStatePath;
  stOpt.pfSpawnHook = a12_spawn_hook;
  stOpt.pvUser = &stCtx;

  bf_acp__updater_fini();
  bf_acp__updater_init();
  bf_acp__updater_set_test_hooks(&stOpt);

  /* Fail #1 -> +1h (3600s) */
  ASSERT_EQ(bf_acp__updater_tick_now(u64Mono, i64T), 1u);
  ASSERT_EQ(a12_read_next_due(pcStatePath, "agy", &i64NextDue, &u32Streak, &iExit), 0);
  ASSERT_EQ(u32Streak, 1u);
  ASSERT_EQ(iExit, 1);
  ASSERT_EQ(i64NextDue, i64T + 3600000LL);
  ASSERT_EQ(bf_acp__updater_tick_now(u64Mono, i64T + 3599000LL), 0u);

  /* Fail #2 -> +6h (21600s) */
  i64T += 3600000LL;
  ASSERT_EQ(bf_acp__updater_tick_now(u64Mono, i64T), 1u);
  ASSERT_EQ(a12_read_next_due(pcStatePath, "agy", &i64NextDue, &u32Streak, &iExit), 0);
  ASSERT_EQ(u32Streak, 2u);
  ASSERT_EQ(i64NextDue, i64T + 21600000LL);

  /* Fail #3 -> +24h (86400s) */
  i64T += 21600000LL;
  ASSERT_EQ(bf_acp__updater_tick_now(u64Mono, i64T), 1u);
  ASSERT_EQ(a12_read_next_due(pcStatePath, "agy", &i64NextDue, &u32Streak, &iExit), 0);
  ASSERT_EQ(u32Streak, 3u);
  ASSERT_EQ(i64NextDue, i64T + 86400000LL);

  /* Fail #4 -> capped at +24h (86400s) */
  i64T += 86400000LL;
  ASSERT_EQ(bf_acp__updater_tick_now(u64Mono, i64T), 1u);
  ASSERT_EQ(a12_read_next_due(pcStatePath, "agy", &i64NextDue, &u32Streak, &iExit), 0);
  ASSERT_EQ(u32Streak, 4u);
  ASSERT_EQ(i64NextDue, i64T + 86400000LL);

  /* Attempt #5 succeeds -> streak resets to 0, normal 24h cycle */
  stCtx.iNextExitCode = 0;
  stCtx.acNextTail[0] = '\0';
  i64T += 86400000LL;
  ASSERT_EQ(bf_acp__updater_tick_now(u64Mono, i64T), 1u);
  ASSERT_EQ(a12_read_next_due(pcStatePath, "agy", &i64NextDue, &u32Streak, &iExit), 0);
  ASSERT_EQ(u32Streak, 0u);
  ASSERT_EQ(iExit, 0);
  ASSERT_EQ(i64NextDue, i64T + 86400000LL);

  ASSERT_EQ(catalog_cli_override_set("claude", "", NULL, NULL), DM_OK);
  bf_acp__updater_fini();
  return 0;
}

static int test_tc_a12_04_override_and_missing_skip(dm_in const char *pcStatePath)
{
  a12_spawn_ctx_st stCtx;
  bf_acp_updater_test_opt_st stOpt;
  uint64 u64Mono = 4000000ULL;
  int64 i64T = 1766300000000LL;

  (void)dm_fs_rm_rf(pcStatePath);
  a12_reset_acp_slots_and_procs();

  memset(&stCtx, 0, sizeof(stCtx));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.bEnabled = DM_TRUE;
  stOpt.pcStatePathOpt = pcStatePath;
  stOpt.pfSpawnHook = a12_spawn_hook;
  stOpt.pvUser = &stCtx;

  /* Override claude -> must be skipped; gemini is not installed -> must be skipped */
  ASSERT_EQ(catalog_cli_override_set("claude", "/custom/claude", NULL, NULL), DM_OK);

  bf_acp__updater_fini();
  bf_acp__updater_init();
  bf_acp__updater_set_test_hooks(&stOpt);

  /* Tick 1 updates agy */
  ASSERT_EQ(bf_acp__updater_tick_now(u64Mono, i64T), 1u);
  ASSERT_STR_EQ(stCtx.acLastVendor, "agy");

  /* Tick 2: claude has custom override, gemini/codex/opencode/deepseek not installed -> 0u */
  ASSERT_EQ(bf_acp__updater_tick_now(u64Mono + 1000ULL, i64T + 1000LL), 0u);
  ASSERT_EQ(stCtx.u32Calls, 1u);

  /* Clear claude override -> Tick 3 updates claude via npm install -g */
  ASSERT_EQ(catalog_cli_override_set("claude", "", NULL, NULL), DM_OK);
  ASSERT_EQ(bf_acp__updater_tick_now(u64Mono + 2000ULL, i64T + 2000LL), 1u);
  ASSERT_EQ(stCtx.u32Calls, 2u);
  ASSERT_STR_EQ(stCtx.acLastVendor, "claude");
  ASSERT_EQ(stCtx.u32LastArgCnt, 3u);
  ASSERT_STR_EQ(stCtx.acLastArg0, "install");
  ASSERT_STR_EQ(stCtx.acLastArg1, "-g");
  ASSERT_STR_EQ(stCtx.acLastArg2, "@anthropic-ai/claude-code@latest");

  /* Tick 4: no more installed vendors due (gemini still skipped) */
  ASSERT_EQ(bf_acp__updater_tick_now(u64Mono + 3000ULL, i64T + 3000LL), 0u);
  ASSERT_EQ(stCtx.u32Calls, 2u);

  bf_acp__updater_fini();
  return 0;
}

static int test_tc_a12_05_and_06_busy_and_settled_order(dm_in const char *pcStatePath)
{
  a12_spawn_ctx_st stCtx;
  bf_acp_updater_test_opt_st stOpt;
  uint64 u64Mono = 5000000ULL;
  int64 i64T = 1766400000000LL;

  (void)dm_fs_rm_rf(pcStatePath);
  a12_reset_acp_slots_and_procs();
  ASSERT_EQ(catalog_cli_override_set("claude", "/custom/claude", NULL, NULL), DM_OK);

  memset(&stCtx, 0, sizeof(stCtx));
  memset(&g_stSettledCtx, 0, sizeof(g_stSettledCtx));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.bEnabled = DM_TRUE;
  stOpt.pcStatePathOpt = pcStatePath;
  stOpt.pfSpawnHook = a12_spawn_hook;
  stOpt.pvUser = &stCtx;

  bf_acp__updater_fini();
  bf_acp__updater_init();
  bf_acp__updater_set_on_settled(a12_on_settled);
  bf_acp__updater_set_test_hooks(&stOpt);

  /* Case A: exit 0 -> busy during hook (agy=TRUE, codex=FALSE), cleared BEFORE on_settled */
  stCtx.iNextExitCode = 0;
  ASSERT_EQ(bf_acp__updater_tick_now(u64Mono, i64T), 1u);
  ASSERT_EQ(stCtx.bSawAgyBusyDuringHook, DM_TRUE);
  ASSERT_EQ(stCtx.bSawCodexBusyDuringHook, DM_FALSE);
  ASSERT_EQ(g_stSettledCtx.u32Calls, 1u);
  ASSERT_STR_EQ(g_stSettledCtx.acLastVendor, "agy");
  ASSERT_EQ(g_stSettledCtx.bBusyDuringCallback, DM_FALSE);
  ASSERT_EQ(bf_acp__updater_is_vendor_busy("agy"), DM_FALSE);

  /* Case B: exit 1 -> still clears bInFlight BEFORE on_settled */
  stCtx.iNextExitCode = 1;
  stCtx.bSawAgyBusyDuringHook = DM_FALSE;
  g_stSettledCtx.bBusyDuringCallback = DM_TRUE;
  ASSERT_EQ(bf_acp__updater_tick_now(u64Mono + 1000ULL, i64T + 86400000LL), 1u);
  ASSERT_EQ(stCtx.bSawAgyBusyDuringHook, DM_TRUE);
  ASSERT_EQ(stCtx.bSawCodexBusyDuringHook, DM_FALSE);
  ASSERT_EQ(g_stSettledCtx.u32Calls, 2u);
  ASSERT_STR_EQ(g_stSettledCtx.acLastVendor, "agy");
  ASSERT_EQ(g_stSettledCtx.bBusyDuringCallback, DM_FALSE);
  ASSERT_EQ(bf_acp__updater_is_vendor_busy("agy"), DM_FALSE);

  /* Case C (TC-A12-06 full glue): runner suspend -> liveness exempt -> settled re-drive */
  a12_reset_acp_slots_and_procs();
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iNextExitCode = 0;
  stCtx.bTestRunnerSuspend = DM_TRUE;
  stCtx.pcRunnerCwd = g_stAcpMgr.acDataDir;
  bf_acp__updater_set_on_settled(bf_acp__runner_on_updater_settled);
  ASSERT_EQ(bf_acp__updater_tick_now(u64Mono + 2000ULL, i64T + 172800000LL), 1u);
  ASSERT_EQ(stCtx.iAcquireRcWhileBusy, DM_BUSY);
  ASSERT_EQ(stCtx.bRunnerSuspendedWhileBusy, DM_TRUE);
  ASSERT_EQ(stCtx.bRunnerFinishedWhileBusy, DM_FALSE);
  ASSERT_EQ(stCtx.u8LivenessAliveWhileSuspended, 1u);
  ASSERT_EQ(stCtx.bWatchdogTrippedWhileSuspended, DM_FALSE);
  ASSERT_EQ(g_astAcpRunners[0].bWaitUpdaterSettle, DM_FALSE);
  ASSERT_TRUE(g_astAcpRunners[0].u32SlotID > 0u);
  bf_acp__updater_fini();
  bf_acp_stop_bot_slots(77);
  {
    uint32 u32Spin = 0u;
    for (u32Spin = 0u; u32Spin < 50u; u32Spin++)
    {
      uint32 u32P = 0u;
      bool_t bAnyProc = DM_FALSE;
      for (u32P = 0u; u32P < BF_ACP_PROC_MAX; u32P++)
      {
        if (DM_TRUE == g_stAcpMgr.astProcs[u32P].bUsed)
        {
          bAnyProc = DM_TRUE;
          break;
        }
      }
      if (DM_FALSE == bAnyProc)
      {
        break;
      }
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
  }
  a12_reset_acp_slots_and_procs();

  ASSERT_EQ(catalog_cli_override_set("claude", "", NULL, NULL), DM_OK);
  return 0;
}

int main(void)
{
  char acWorkDir[384];
  char acBinDir[512];
  char acStatePath[512];
  a12_env_backup_st stEnvBak;
  bf_svc_proc_opt_st stProcOpt;
  bf_api_acp_hooks_st stAcpHooks;
  int iRc = 0;

  dm_mem_tag_init();
  dm_set_loop_thread();
  dm_log_set_level(DM_LOG_LEVEL_WARN);
  ASSERT_EQ(a12_make_tmp_dir("u", acWorkDir, sizeof(acWorkDir)), 0);
  (void)snprintf(acStatePath, sizeof(acStatePath), "%s/harness_updater_state.json", acWorkDir);

  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acWorkDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1ULL), DM_OK);

  memset(&stAcpHooks, 0, sizeof(stAcpHooks));
  stAcpHooks.pcDataDir = acWorkDir;
  ASSERT_EQ(bf_api_acp_init(&stAcpHooks), DM_OK);

  ASSERT_EQ(a12_setup_fake_path_and_probe(acWorkDir, &stEnvBak, acBinDir, sizeof(acBinDir)), 0);

  if (0 == iRc)
    iRc = test_tc_a12_01_idle_locks(acStatePath);
  if (0 == iRc)
    iRc = test_tc_a12_02_idle_update_drain_and_24h_throttle(acStatePath);
  if (0 == iRc)
    iRc = test_tc_a12_03_fail_backoff_and_recovery(acStatePath);
  if (0 == iRc)
    iRc = test_tc_a12_04_override_and_missing_skip(acStatePath);
  if (0 == iRc)
    iRc = test_tc_a12_05_and_06_busy_and_settled_order(acStatePath);

  a12_env_restore("PATH", stEnvBak.acPath);
  a12_env_restore("HOME", stEnvBak.acHome);
  a12_env_restore("USERPROFILE", stEnvBak.acUserProfile);
  a12_env_restore("APPDATA", stEnvBak.acAppData);
  a12_env_restore("LOCALAPPDATA", stEnvBak.acLocalAppData);
  bf_acp__updater_fini();
  bf_api_acp_fini();
  bf_svc_sched_fini();
  bf_svc_proc_fini();
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_fs_rm_rf(acWorkDir);
  (void)dm_loop_close(dm_default_loop());
  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak detected: %llu bytes\n",
            (unsigned long long)dm_mem_leaked_bytes());
    return 1;
  }

  if (0 == iRc)
  {
    printf("[PASS] test_anom12_harness_updater (TC-A12-01..06, leaked_bytes=0)\n");
  }
  return iRc;
}
