/**
 ******************************************************************************
 * @file    test_svc_proc.c
 * @brief   M1 进程管理服务全量边界单元测试（TC-SVC-001 ~ TC-SVC-005 + PTY/隔离执行 + 0 泄漏）。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/fs_util.h>
#include <dm/mem.h>
#include <dm/proc_ext.h>
#include <dm/pty.h>
#include <dm/screen.h>

#include "api/local_rpc/bf_rpc_gen.h"
#include "svc/proc/bf_svc_proc.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

static char g_acSelfExe[512];
static char g_acTmpDir[256];

/* ============================ 自举跨平台子进程测试桩 ============================ */

static int run_test_helper(int argc, char **argv)
{
  const char *pcMode = (argc >= 2) ? argv[1] : "";

  if (0 == strcmp(pcMode, "--helper-echo"))
  {
    printf("hello_m1\n");
    fflush(stdout);
    return 0;
  }
  if (0 == strcmp(pcMode, "--helper-exit0"))
  {
    return 0;
  }
  if (0 == strcmp(pcMode, "--helper-exit1"))
  {
    return 1;
  }
  if ((0 == strcmp(pcMode, "--helper-sleep")) || (0 == strcmp(pcMode, "--helper-trap")))
  {
    uint32 u32Ms = (argc >= 3) ? (uint32)atoi(argv[2]) : 30000u;
    if (0 == strcmp(pcMode, "--helper-trap"))
    {
      (void)signal(SIGTERM, SIG_IGN);
    }
    dm_sleep(u32Ms);
    return 0;
  }
  if ((0 == strcmp(pcMode, "--helper-grandchild")) ||
      (0 == strcmp(pcMode, "--helper-grandchild-exit1")))
  {
    const char *pcMs = (argc >= 3) ? argv[2] : "30000";
    int iExit = (0 == strcmp(pcMode, "--helper-grandchild-exit1")) ? 1 : 0;
#if defined(_WIN32)
    char acCmd[1024];
    STARTUPINFOA stSi;
    PROCESS_INFORMATION stPi;
    int iCmdN = 0;
    memset(&stSi, 0, sizeof(stSi));
    memset(&stPi, 0, sizeof(stPi));
    stSi.cb = (DWORD)sizeof(stSi);
    iCmdN = snprintf(acCmd, sizeof(acCmd), "\"%.512s\" --helper-sleep %.32s", argv[0], pcMs);
    if ((iCmdN > 0) && ((size_t)iCmdN < sizeof(acCmd)) &&
        (0 != CreateProcessA(argv[0], acCmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &stSi,
                             &stPi)))
    {
      printf("%lu\n", (unsigned long)stPi.dwProcessId);
      fflush(stdout);
      (void)CloseHandle(stPi.hThread);
      (void)CloseHandle(stPi.hProcess);
    }
#else
    pid_t iPid = fork();
    if (0 == iPid)
    {
      (void)execl(argv[0], argv[0], "--helper-sleep", pcMs, (char *)NULL);
      _exit(127);
    }
    if (iPid > 0)
    {
      printf("%d\n", (int)iPid);
      fflush(stdout);
    }
#endif
    return iExit;
  }
  return 2;
}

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

static uint64 now_mono_ms(void)
{
  return dm_hrtime() / 1000000ull;
}

static void on_stop_timer(dm_in dm_timer_st *pstTimer)
{
  (void)pstTimer;
  dm_stop(dm_default_loop());
  return;
}

static void run_loop_ms(dm_in uint32 u32Ms)
{
  dm_timer_st stT;
  memset(&stT, 0, sizeof(stT));
  (void)dm_timer_init(dm_default_loop(), &stT);
  (void)dm_timer_start(&stT, on_stop_timer, u32Ms, 0u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_timer_stop(&stT);
  dm_close((dm_handle_st *)&stT, NULL);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  return;
}

static void drain_loop(void)
{
  int i = 0;
  for (i = 0; i < 8; i++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  return;
}

/* ============================ 回调记录结构 ============================ */

typedef struct change_rec
{
  uint32 u32Events;
  uint8 u8LastEndWhy;
  uint8 u8LastState;
  uint32 u32LastRestarts;
  bf_proc_h hWatchTarget;
  bool_t bTargetFreed;
  uint64 u64TargetFreedMs;
} change_rec_st;

static void on_proc_change(dm_in const bf_proc_info_st *pstInfo, dm_io void *pvUser)
{
  change_rec_st *pstRec = (change_rec_st *)pvUser;
  if (NULL == pstRec)
  {
    return;
  }
  pstRec->u32Events++;
  if ((BF_PROC_H_INVALID == pstRec->hWatchTarget) || (pstInfo->hProc == pstRec->hWatchTarget))
  {
    pstRec->u8LastEndWhy = pstInfo->u8EndWhy;
    pstRec->u8LastState = pstInfo->u8State;
    pstRec->u32LastRestarts = pstInfo->u32Restarts;
    if (BF_PROC_ST_FREE == pstInfo->u8State)
    {
      pstRec->bTargetFreed = DM_TRUE;
      pstRec->u64TargetFreedMs = now_mono_ms();
    }
  }
  return;
}

typedef struct exit_rec
{
  uint32 u32Calls;
  int iLastCode;
  int iLastSig;
  uint64 u64ExitMs;
  char acOut[512];
  size_t uOutLen;
} exit_rec_st;

static void on_proc_out(dm_in const uint8 *pu8Data, dm_in uint32 u32Len, dm_io void *pvUser)
{
  exit_rec_st *pstR = (exit_rec_st *)pvUser;
  size_t uAvail = 0u;
  if (NULL == pstR)
  {
    return;
  }
  uAvail = (sizeof(pstR->acOut) - 1u) - pstR->uOutLen;
  if (u32Len > uAvail)
  {
    u32Len = (uint32)uAvail;
  }
  if (u32Len > 0u)
  {
    memcpy(pstR->acOut + pstR->uOutLen, pu8Data, u32Len);
    pstR->uOutLen += u32Len;
    pstR->acOut[pstR->uOutLen] = '\0';
  }
  return;
}

static void on_proc_exit(dm_in int iExitCode, dm_in int iSig, dm_io void *pvUser)
{
  exit_rec_st *pstR = (exit_rec_st *)pvUser;
  if (NULL == pstR)
  {
    return;
  }
  pstR->u32Calls++;
  pstR->iLastCode = iExitCode;
  pstR->iLastSig = iSig;
  pstR->u64ExitMs = now_mono_ms();
  return;
}

/* ============================ TC-SVC-001 ============================ */

typedef struct iso_work_ctx
{
  int iRcOk;
  int iRcBadCwd;
  int iRcBadBin;
  dm_proc_res_st stRes;
  char acOut[128];
  size_t uOutLen;
  bool_t bDone;
} iso_work_ctx_st;

static void iso_work_cb(dm_in dm_work_st *pstReq)
{
  iso_work_ctx_st *pstCtx = (iso_work_ctx_st *)dm_req_get_data((const dm_req_st *)pstReq);
  static const char *const s_apcArgs[] = {"--helper-echo", NULL};
  dm_proc_opt_st stOpt;
  dm_proc_res_st stDummy;

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcExe = g_acSelfExe;
  stOpt.ppcArgs = s_apcArgs;
  stOpt.pcCwd = g_acTmpDir;
  stOpt.u32TimeoutMs = 5000u;
  stOpt.bHideWindow = DM_TRUE;
  pstCtx->iRcOk = proc_run_isolated(&stOpt, pstCtx->acOut, sizeof(pstCtx->acOut), &pstCtx->uOutLen,
                                    &pstCtx->stRes);

  stOpt.pcCwd = "/nonexistent_bf_dir_xyz_99999";
  pstCtx->iRcBadCwd = proc_run_isolated(&stOpt, NULL, 0u, NULL, &stDummy);

  stOpt.pcCwd = g_acTmpDir;
  stOpt.pcExe = "/nonexistent_bf_bin_xyz_99999";
  pstCtx->iRcBadBin = proc_run_isolated(&stOpt, NULL, 0u, NULL, &stDummy);
  return;
}

static void iso_after_cb(dm_in dm_work_st *pstReq, dm_in int iStatus)
{
  iso_work_ctx_st *pstCtx = (iso_work_ctx_st *)dm_req_get_data((const dm_req_st *)pstReq);
  (void)iStatus;
  pstCtx->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
  return;
}

static int test_tc_svc_001_precheck_and_128_slots(void)
{
  bf_svc_proc_opt_st stInit;
  bf_proc_spawn_opt_st stOpt;
  bf_proc_h ahProcs[BF_PROC_MAX];
  bf_proc_h hExtra = BF_PROC_H_INVALID;
  bf_proc_info_st astList[BF_PROC_MAX];
  uint32 u32Count = 0u;
  uint32 u32Idx = 0u;
  static const char *const s_apcSleep[] = {"--helper-sleep", "30000", NULL};
  static const char *const s_apcTrap[] = {"--helper-trap", "30000", NULL};
  int iRc = 0;

  memset(&stInit, 0, sizeof(stInit));
  ASSERT_EQ(bf_svc_proc_init(&stInit), DM_OK);

  /* 1. 程序缺失 -> BF_PROC_E_BIN_MISSING(-201003) */
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcProgram = "/nonexistent/bf_missing_bin_999";
  stOpt.u8Kind = BF_PROC_OWNED;
  ASSERT_EQ(proc_spawn_managed(&stOpt, &hExtra), BF_PROC_E_BIN_MISSING);

  stOpt.pcProgram = "bf_missing_cmd_not_in_path_999";
  ASSERT_EQ(proc_spawn_managed(&stOpt, &hExtra), BF_PROC_E_BIN_MISSING);

  /* 2. 工作目录不存在 -> BF_PROC_E_BAD_CWD(-201006) */
  stOpt.pcProgram = g_acSelfExe;
  stOpt.pcCwd = "/nonexistent/bf_bad_cwd_999";
  ASSERT_EQ(proc_spawn_managed(&stOpt, &hExtra), BF_PROC_E_BAD_CWD);

  /* 3. proc_run_isolated 主线程护栏与线程池执行 */
  {
    dm_proc_opt_st stIso;
    dm_proc_res_st stRes;
    dm_work_st stWork;
    iso_work_ctx_st stCtx;

    memset(&stIso, 0, sizeof(stIso));
    stIso.pcExe = g_acSelfExe;
    ASSERT_EQ(proc_run_isolated(&stIso, NULL, 0u, NULL, &stRes), DM_PERM);

    memset(&stWork, 0, sizeof(stWork));
    memset(&stCtx, 0, sizeof(stCtx));
    dm_req_set_data((dm_req_st *)&stWork, &stCtx);
    ASSERT_EQ(dm_queue_work(dm_default_loop(), &stWork, iso_work_cb, iso_after_cb), 0);
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
    ASSERT_EQ(stCtx.bDone, DM_TRUE);
    ASSERT_EQ(stCtx.iRcOk, DM_OK);
    ASSERT_EQ(stCtx.stRes.iExitCode, 0);
    ASSERT_TRUE(NULL != strstr(stCtx.acOut, "hello_m1"));
    ASSERT_EQ(stCtx.iRcBadCwd, BF_PROC_E_BAD_CWD);
    ASSERT_EQ(stCtx.iRcBadBin, BF_PROC_E_BIN_MISSING);
  }

  /* 4. 并发 128 槽成功，第 129 个返 BF_PROC_E_FULL(-201005) */
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcProgram = g_acSelfExe;
  stOpt.ppcArgs = s_apcSleep;
  stOpt.u8Kind = BF_PROC_OWNED;
  for (u32Idx = 0u; u32Idx < BF_PROC_MAX; u32Idx++)
  {
    ahProcs[u32Idx] = BF_PROC_H_INVALID;
    iRc = proc_spawn_managed(&stOpt, &ahProcs[u32Idx]);
    ASSERT_EQ(iRc, DM_OK);
    ASSERT_TRUE(BF_PROC_H_INVALID != ahProcs[u32Idx]);
  }
  ASSERT_EQ(proc_spawn_managed(&stOpt, &hExtra), BF_PROC_E_FULL);

  /* proc_list 返回 128 槽 */
  ASSERT_EQ(proc_list(astList, BF_PROC_MAX, &u32Count), DM_OK);
  ASSERT_EQ(u32Count, BF_PROC_MAX);

  /* 非 PTY 槽位调 proc_resize 返 DM_UNSUPPORTED */
  ASSERT_EQ(proc_resize(ahProcs[0], 100u, 30u), DM_UNSUPPORTED);

  /* 杀掉全部 128 槽并回收 */
  for (u32Idx = 0u; u32Idx < BF_PROC_MAX; u32Idx++)
  {
    ASSERT_EQ(proc_kill(ahProcs[u32Idx]), DM_OK);
  }
  for (u32Idx = 0u; (u32Idx < 25u) && (u32Count > 0u); u32Idx++)
  {
    run_loop_ms(100u);
    ASSERT_EQ(proc_list(astList, BF_PROC_MAX, &u32Count), DM_OK);
  }
  ASSERT_EQ(u32Count, 0u);

  /* 5. 旧代次句柄调 proc_write 返 BF_PROC_E_GONE(-201001) */
  ASSERT_EQ(proc_write(ahProcs[0], "x", 1u), BF_PROC_E_GONE);

  /* 6. 停机中调 proc_write 返 BF_PROC_E_STOPPING(-201002) */
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcProgram = g_acSelfExe;
  stOpt.ppcArgs = s_apcTrap;
  stOpt.u8Kind = BF_PROC_OWNED;
  ASSERT_EQ(proc_spawn_managed(&stOpt, &hExtra), DM_OK);
  ASSERT_EQ(proc_stop(hExtra), DM_OK);
  ASSERT_EQ(proc_write(hExtra, "abc", 3u), BF_PROC_E_STOPPING);
  ASSERT_EQ(proc_kill(hExtra), DM_OK);
  for (u32Idx = 0u; u32Idx < 15u; u32Idx++)
  {
    run_loop_ms(80u);
    if (BF_PROC_E_GONE == proc_write(hExtra, "abc", 3u))
    {
      break;
    }
  }
  ASSERT_EQ(proc_write(hExtra, "abc", 3u), BF_PROC_E_GONE);

  /* 7. PTY 打开/调整尺寸/写入/关闭 */
  {
    bf_proc_h hPty = BF_PROC_H_INVALID;
    memset(&stOpt, 0, sizeof(stOpt));
    stOpt.pcProgram = "@shell";
    stOpt.bPty = DM_TRUE;
    stOpt.u8Kind = BF_PROC_OWNED;
    ASSERT_EQ(proc_spawn_managed(&stOpt, &hPty), DM_OK);
    ASSERT_EQ(proc_resize(hPty, 132u, 40u), DM_OK);
    ASSERT_EQ(proc_resize(hPty, 10u, 40u), DM_RANGE);
    ASSERT_EQ(proc_write(hPty, "echo pty_ok\n", 12u), DM_OK);
    run_loop_ms(100u);
    ASSERT_EQ(proc_stop(hPty), DM_OK);
    ASSERT_EQ(proc_write(hPty, "x", 1u), BF_PROC_E_GONE);
  }

  bf_svc_proc_fini();
  drain_loop();
  printf("[PASS] TC-SVC-001 precheck_and_128_slots\n");
  return 0;
}

/* ============================ TC-SVC-002 ============================ */

static int test_tc_svc_002_watchdog_500ms_x2_and_silence(void)
{
  change_rec_st stChg;
  bf_svc_proc_opt_st stInit;
  bf_proc_spawn_opt_st stOpt;
  exit_rec_st stZombExit;
  exit_rec_st stSilExit;
  bf_proc_h hZomb = BF_PROC_H_INVALID;
  bf_proc_h hSil = BF_PROC_H_INVALID;
  static const char *const s_apcGrandchild[] = {"--helper-grandchild", "30000", NULL};
  static const char *const s_apcSleep[] = {"--helper-sleep", "30000", NULL};
  uint64 u64Start = 0u;
  int iGrandPid = 0;

  /* 1. 根进程退出但孙进程占着 stdout 写端 -> 整树强杀（POSIX 2x500ms 置 ZOMBIE_PIPE；Win32
   * JobObject 立即回收） */
  memset(&stChg, 0, sizeof(stChg));
  memset(&stInit, 0, sizeof(stInit));
  stInit.pfOnChange = on_proc_change;
  stInit.pvUser = &stChg;
  ASSERT_EQ(bf_svc_proc_init(&stInit), DM_OK);

  memset(&stZombExit, 0, sizeof(stZombExit));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLabel = "zomb-pipe";
  stOpt.pcProgram = g_acSelfExe;
  stOpt.ppcArgs = s_apcGrandchild;
  stOpt.u8Kind = BF_PROC_OWNED;
  stOpt.bExitWatchdog = DM_TRUE;
  stOpt.u32WatchMs = 500u;
  stOpt.pfOut = on_proc_out;
  stOpt.pfExit = on_proc_exit;
  stOpt.pvUser = &stZombExit;

  u64Start = now_mono_ms();
  ASSERT_EQ(proc_spawn_managed(&stOpt, &hZomb), DM_OK);
  stChg.hWatchTarget = hZomb;

  run_loop_ms(1600u);
  ASSERT_EQ(stZombExit.u32Calls, 1u);
  ASSERT_EQ(stChg.bTargetFreed, DM_TRUE);
#if defined(_WIN32)
  (void)u64Start;
  ASSERT_TRUE((BF_PROC_WHY_ZOMBIE_PIPE == stChg.u8LastEndWhy) ||
              (BF_PROC_WHY_SELF == stChg.u8LastEndWhy));
#else
  ASSERT_EQ(stChg.u8LastEndWhy, BF_PROC_WHY_ZOMBIE_PIPE);
  ASSERT_TRUE((stZombExit.u64ExitMs - u64Start) >= 900ull);
  ASSERT_TRUE((stZombExit.u64ExitMs - u64Start) <= 1550ull);
#endif

  iGrandPid = atoi(stZombExit.acOut);
  ASSERT_TRUE(iGrandPid > 0);
  ASSERT_EQ(dm_proc_is_alive(iGrandPid), DM_FALSE);

  /* 2. 静默槽 u32SilenceMs=1000 -> 1000~1500ms 强杀置 BF_PROC_WHY_SILENCE(6) */
  memset(&stChg, 0, sizeof(stChg));
  memset(&stSilExit, 0, sizeof(stSilExit));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLabel = "silence-slot";
  stOpt.pcProgram = g_acSelfExe;
  stOpt.ppcArgs = s_apcSleep;
  stOpt.u8Kind = BF_PROC_OWNED;
  stOpt.u32SilenceMs = 1000u;
  stOpt.pfExit = on_proc_exit;
  stOpt.pvUser = &stSilExit;

  u64Start = now_mono_ms();
  ASSERT_EQ(proc_spawn_managed(&stOpt, &hSil), DM_OK);
  stChg.hWatchTarget = hSil;

  run_loop_ms(1600u);
  ASSERT_EQ(stSilExit.u32Calls, 1u);
  ASSERT_EQ(stChg.bTargetFreed, DM_TRUE);
  ASSERT_EQ(stChg.u8LastEndWhy, BF_PROC_WHY_SILENCE);
  ASSERT_TRUE((stSilExit.u64ExitMs - u64Start) >= 950ull);
  ASSERT_TRUE((stSilExit.u64ExitMs - u64Start) <= 1550ull);

  bf_svc_proc_fini();
  drain_loop();
  printf("[PASS] TC-SVC-002 watchdog_500ms_x2_and_silence\n");
  return 0;
}

/* ============================ TC-SVC-003 ============================ */

static int test_tc_svc_003_orphan_reap_pid_start_ms(void)
{
  char acDir[320];
  char acPath[384];
  char acJson[512];
  static const char *const s_apcSleep[] = {"--helper-sleep", "30000", NULL};
  dm_proc_opt_st stDmOpt;
  dm_proc_st *pstP1 = NULL;
  dm_proc_st *pstP2 = NULL;
  int iPid1 = 0;
  int iPid2 = 0;
  uint64 u64Start1 = 0u;
  uint64 u64Start2 = 0u;
  bf_svc_proc_opt_st stInit;
  uint32 u32Cleaned = 0u;
  uint32 u32Skipped = 0u;
  char *pcAfter = NULL;
  size_t uAfterLen = 0u;
  int iN = 0;

  (void)snprintf(acDir, sizeof(acDir), "%s/bf_p2a_m1_orphan_%d", g_acTmpDir, (int)dm_os_getpid());
  (void)dm_fs_rm_rf(acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);

  memset(&stDmOpt, 0, sizeof(stDmOpt));
  stDmOpt.pcExe = g_acSelfExe;
  stDmOpt.ppcArgs = s_apcSleep;
  stDmOpt.bHideWindow = DM_TRUE;
  ASSERT_EQ(dm_proc_spawn(&stDmOpt, NULL, NULL, NULL, &pstP1), DM_OK);
  ASSERT_EQ(dm_proc_spawn(&stDmOpt, NULL, NULL, NULL, &pstP2), DM_OK);
  iPid1 = dm_proc_pid(pstP1);
  iPid2 = dm_proc_pid(pstP2);
  ASSERT_TRUE(iPid1 > 0);
  ASSERT_TRUE(iPid2 > 0);
  ASSERT_EQ(dm_proc_start_ms(iPid1, &u64Start1), DM_OK);
  ASSERT_EQ(dm_proc_start_ms(iPid2, &u64Start2), DM_OK);

  (void)snprintf(acPath, sizeof(acPath), "%s/proc_pids.json", acDir);
  iN = snprintf(acJson, sizeof(acJson),
                "{\"schema_version\":1,\"host_pid\":999999,\"updated_ms\":1,\"procs\":["
                "{\"pid\":%d,\"start_ms\":%llu,\"kind\":1,\"label\":\"not-mine\"},"
                "{\"pid\":%d,\"start_ms\":%llu,\"kind\":1,\"label\":\"real-orphan\"}]}",
                iPid1, (unsigned long long)(u64Start1 + 12345ull), iPid2,
                (unsigned long long)u64Start2);
  ASSERT_TRUE(iN > 0);
  ASSERT_EQ(dm_fs_write_atomic(acPath, acJson, (size_t)iN, 0600), DM_OK);

  memset(&stInit, 0, sizeof(stInit));
  stInit.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_proc_init(&stInit), DM_OK);
  ASSERT_EQ(bf_svc_proc_reap_orphans(&u32Cleaned, &u32Skipped), DM_OK);

  ASSERT_EQ(u32Skipped, 1u);
  ASSERT_EQ(u32Cleaned, 1u);
  ASSERT_EQ(dm_proc_is_alive(iPid1), DM_TRUE);

  /* 驱动事件循环让内核回收 P2 僵尸态 */
  run_loop_ms(120u);
  ASSERT_EQ(dm_proc_is_alive(iPid2), DM_FALSE);

  ASSERT_EQ(dm_fs_read_file(acPath, 8192u, &pcAfter, &uAfterLen), DM_OK);
  ASSERT_TRUE(NULL != strstr(pcAfter, "\"procs\":[]"));
  dm_free(pcAfter);

  dm_proc_free(pstP1);
  dm_proc_free(pstP2);
  bf_svc_proc_fini();
  drain_loop();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] TC-SVC-003 orphan_reap_pid_start_ms\n");
  return 0;
}

/* ============================ TC-SVC-004 ============================ */

static bool_t env_has_prefix(dm_in char *const *ppcEnv, dm_in const char *pcPrefix)
{
  size_t uLen = strlen(pcPrefix);
  size_t uIdx = 0u;
  for (uIdx = 0u; NULL != ppcEnv[uIdx]; uIdx++)
  {
    if (0 == strncmp(ppcEnv[uIdx], pcPrefix, uLen))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static int test_tc_svc_004_env_security_and_limits(void)
{
  char **ppcEnv = NULL;
  static const char *const s_apcAdd[] = {"CUSTOM_TOKEN=ok", NULL};

  (void)dm_os_setenv("OPENAI_API_KEY", "sk-1");
  (void)dm_os_setenv("DB_PASSWORD", "p");
  (void)dm_os_setenv("MY_SECRET", "s");
  (void)dm_os_setenv("SSH_AUTH_SOCK", "/tmp/agent.sock");

  ASSERT_EQ(proc_env_build(NULL, DM_TRUE, &ppcEnv), DM_OK);
  ASSERT_EQ(env_has_prefix(ppcEnv, "OPENAI_API_KEY="), DM_FALSE);
  ASSERT_EQ(env_has_prefix(ppcEnv, "DB_PASSWORD="), DM_FALSE);
  ASSERT_EQ(env_has_prefix(ppcEnv, "MY_SECRET="), DM_FALSE);
  ASSERT_EQ(env_has_prefix(ppcEnv, "SSH_AUTH_SOCK=/tmp/agent.sock"), DM_TRUE);
  ASSERT_EQ(env_has_prefix(ppcEnv, "TERM="), DM_TRUE);
  proc_env_free(ppcEnv);
  ppcEnv = NULL;

  /* 显式注入绕过宿主黑名单 */
  ASSERT_EQ(proc_env_build(s_apcAdd, DM_FALSE, &ppcEnv), DM_OK);
  ASSERT_EQ(env_has_prefix(ppcEnv, "CUSTOM_TOKEN=ok"), DM_TRUE);
  ASSERT_EQ(env_has_prefix(ppcEnv, "OPENAI_API_KEY="), DM_FALSE);
  proc_env_free(ppcEnv);
  ppcEnv = NULL;

  /* 单条 > 8192B 返 DM_OVERFLOW */
  {
    char acBig[9000];
    const char *apcBig[2];
    memcpy(acBig, "BIG_VAR=", 8u);
    memset(acBig + 8u, 'A', sizeof(acBig) - 9u);
    acBig[sizeof(acBig) - 1u] = '\0';
    apcBig[0] = acBig;
    apcBig[1] = NULL;
    ASSERT_EQ(proc_env_build(apcBig, DM_FALSE, &ppcEnv), DM_OVERFLOW);
    ASSERT_TRUE(NULL == ppcEnv);
  }

  /* 总块 > 65536B 返 DM_OVERFLOW */
  {
    char aacItems[12][6200];
    const char *apcMany[13];
    int i = 0;
    for (i = 0; i < 12; i++)
    {
      int iN = snprintf(aacItems[i], sizeof(aacItems[i]), "BLK_%02d=", i);
      memset(aacItems[i] + iN, 'B', 6100u);
      aacItems[i][iN + 6100] = '\0';
      apcMany[i] = aacItems[i];
    }
    apcMany[12] = NULL;
    ASSERT_EQ(proc_env_build(apcMany, DM_FALSE, &ppcEnv), DM_OVERFLOW);
    ASSERT_TRUE(NULL == ppcEnv);
  }

  /* 条数 > 256 返 DM_OVERFLOW */
  {
    char aacItems[260][24];
    const char *apcMany[261];
    int i = 0;
    for (i = 0; i < 260; i++)
    {
      (void)snprintf(aacItems[i], sizeof(aacItems[i]), "K_%03d=v", i);
      apcMany[i] = aacItems[i];
    }
    apcMany[260] = NULL;
    ASSERT_EQ(proc_env_build(apcMany, DM_FALSE, &ppcEnv), DM_OVERFLOW);
    ASSERT_TRUE(NULL == ppcEnv);
  }

  (void)dm_os_unsetenv("OPENAI_API_KEY");
  (void)dm_os_unsetenv("DB_PASSWORD");
  (void)dm_os_unsetenv("MY_SECRET");
  (void)dm_os_unsetenv("SSH_AUTH_SOCK");
  printf("[PASS] TC-SVC-004 env_security_and_limits\n");
  return 0;
}

/* ============================ TC-SVC-005 ============================ */

static int test_tc_svc_005_resident_idle_and_backoff(void)
{
  change_rec_st stChg;
  bf_svc_proc_opt_st stInit;
  bf_proc_spawn_opt_st stOpt;
  exit_rec_st stIdleExit;
  exit_rec_st stCrashExit;
  bf_proc_h hIdle = BF_PROC_H_INVALID;
  bf_proc_h hCrash = BF_PROC_H_INVALID;
  static const char *const s_apcSleep[] = {"--helper-sleep", "30000", NULL};
  static const char *const s_apcCrash[] = {"--helper-exit1", NULL};
  uint64 u64Start = 0u;

  memset(&stChg, 0, sizeof(stChg));
  memset(&stInit, 0, sizeof(stInit));
  stInit.pfOnChange = on_proc_change;
  stInit.pvUser = &stChg;
  ASSERT_EQ(bf_svc_proc_init(&stInit), DM_OK);

  /* 1. 常驻进程 u32IdleSec=2：hold 期间 2.3s 不回收，release 后 2.5s 内按 IDLE 回收 */
  memset(&stIdleExit, 0, sizeof(stIdleExit));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLabel = "res-idle";
  stOpt.pcProgram = g_acSelfExe;
  stOpt.ppcArgs = s_apcSleep;
  stOpt.u8Kind = BF_PROC_RESIDENT;
  stOpt.u32IdleSec = 2u;
  stOpt.pfExit = on_proc_exit;
  stOpt.pvUser = &stIdleExit;
  ASSERT_EQ(proc_spawn_managed(&stOpt, &hIdle), DM_OK);
  stChg.hWatchTarget = hIdle;
  ASSERT_EQ(proc_hold(hIdle), DM_OK);

  run_loop_ms(2200u);
  ASSERT_EQ(stIdleExit.u32Calls, 0u);
  ASSERT_EQ(stChg.bTargetFreed, DM_FALSE);

  ASSERT_EQ(proc_release(hIdle), DM_OK);
  {
    uint32 u32WaitStep = 0u;
    /* POSIX SIGTERM 约 2.1s 退出；Win32 无控制台子进程需等 BF__PROC_GRACE_MS(10s)
     * 后整树强杀(约 12.1s) */
    for (u32WaitStep = 0u; (u32WaitStep < 140u) && (0u == stIdleExit.u32Calls); u32WaitStep++)
    {
      run_loop_ms(100u);
    }
  }
  ASSERT_EQ(stIdleExit.u32Calls, 1u);
  ASSERT_EQ(stChg.bTargetFreed, DM_TRUE);
  ASSERT_EQ(stChg.u8LastEndWhy, BF_PROC_WHY_IDLE);

  /* 2. 常驻进程异常退出：100ms -> 200ms -> 400ms 退避重启 3 次后触发最终 pfExit */
  memset(&stChg, 0, sizeof(stChg));
  memset(&stCrashExit, 0, sizeof(stCrashExit));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLabel = "res-crash";
  stOpt.pcProgram = g_acSelfExe;
  stOpt.ppcArgs = s_apcCrash;
  stOpt.u8Kind = BF_PROC_RESIDENT;
  stOpt.bAutoRestart = DM_TRUE;
  stOpt.u32RestartBaseMs = 100u;
  stOpt.u32MaxRestarts = 3u;
  stOpt.pfExit = on_proc_exit;
  stOpt.pvUser = &stCrashExit;

  u64Start = now_mono_ms();
  ASSERT_EQ(proc_spawn_managed(&stOpt, &hCrash), DM_OK);
  stChg.hWatchTarget = hCrash;

  {
    uint32 u32WaitStep = 0u;
    for (u32WaitStep = 0u; (u32WaitStep < 40u) && (0u == stCrashExit.u32Calls); u32WaitStep++)
    {
      run_loop_ms(100u);
    }
  }
  ASSERT_EQ(stCrashExit.u32Calls, 1u);
  ASSERT_EQ(stChg.bTargetFreed, DM_TRUE);
  ASSERT_EQ(stChg.u32LastRestarts, 3u);
  ASSERT_TRUE((stCrashExit.u64ExitMs - u64Start) >= 650ull);

  /* 3. P1-6 回归：bExitWatchdog=TRUE + bAutoRestart=TRUE 常驻进程，孙进程自行退场后正确走退避重启
   */
  {
    static const char *const s_apcShortGrand[] = {"--helper-grandchild-exit1", "50", NULL};
    bf_proc_h hWdRestart = BF_PROC_H_INVALID;
    memset(&stChg, 0, sizeof(stChg));
    memset(&stCrashExit, 0, sizeof(stCrashExit));
    memset(&stOpt, 0, sizeof(stOpt));
    stOpt.pcLabel = "res-wd-restart";
    stOpt.pcProgram = g_acSelfExe;
    stOpt.ppcArgs = s_apcShortGrand;
    stOpt.u8Kind = BF_PROC_RESIDENT;
    stOpt.bExitWatchdog = DM_TRUE;
    stOpt.u32WatchMs = 150u;
    stOpt.bAutoRestart = DM_TRUE;
    stOpt.u32RestartBaseMs = 80u;
    stOpt.u32MaxRestarts = 2u;
    stOpt.pfExit = on_proc_exit;
    stOpt.pvUser = &stCrashExit;

    ASSERT_EQ(proc_spawn_managed(&stOpt, &hWdRestart), DM_OK);
    stChg.hWatchTarget = hWdRestart;

    {
      uint32 u32WaitStep = 0u;
      for (u32WaitStep = 0u; (u32WaitStep < 40u) && (0u == stCrashExit.u32Calls); u32WaitStep++)
      {
        run_loop_ms(100u);
      }
    }
    ASSERT_EQ(stCrashExit.u32Calls, 1u);
    ASSERT_EQ(stChg.bTargetFreed, DM_TRUE);
    ASSERT_EQ(stChg.u32LastRestarts, 2u);
  }

  bf_svc_proc_fini();
  drain_loop();
  printf("[PASS] TC-SVC-005 resident_idle_and_backoff\n");
  return 0;
}

/* ============================ P1-6 回归：异步落盘 + PATHEXT 跨平台探测
 * ============================ */

static int test_tc_svc_proc_async_persist_and_pathext(void)
{
  char acDir[320];
  char acPidsPath[384];
  char acProbeExe[384];
  char acNoExtPath[384];
  char acSavedPathext[256];
  size_t uSavedPathextLen = sizeof(acSavedPathext);
  bool_t bHadPathext = DM_FALSE;
  bf_svc_proc_opt_st stInit;
  bf_proc_spawn_opt_st stOpt;
  bf_proc_h hProc = BF_PROC_H_INVALID;
  bf_proc_h hExt = BF_PROC_H_INVALID;
  static const char *const s_apcSleep[] = {"--helper-sleep", "30000", NULL};
  static const char *const s_apcExit0[] = {"--helper-exit0", NULL};
  char *pcRaw = NULL;
  size_t uRawLen = 0u;
  char *pcSelfBytes = NULL;
  size_t uSelfLen = 0u;
  bf_proc_info_st stInfo;
  uint32 u32Cnt = 0u;
  char acPidMatch[32];

  (void)snprintf(acDir, sizeof(acDir), "%s/bf_p2a_m1_async_%d", g_acTmpDir, (int)dm_os_getpid());
  (void)dm_fs_rm_rf(acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);
  (void)snprintf(acPidsPath, sizeof(acPidsPath), "%s/proc_pids.json", acDir);

  memset(&stInit, 0, sizeof(stInit));
  stInit.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_proc_init(&stInit), DM_OK);

  /* 1. 异步 dm_queue_work 落盘不阻塞主线程，事件循环推进后磁盘可见活跃 PID */
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLabel = "async-persist";
  stOpt.pcProgram = g_acSelfExe;
  stOpt.ppcArgs = s_apcSleep;
  stOpt.u8Kind = BF_PROC_OWNED;
  ASSERT_EQ(proc_spawn_managed(&stOpt, &hProc), DM_OK);
  ASSERT_EQ(proc_list(&stInfo, 1u, &u32Cnt), DM_OK);
  ASSERT_EQ(u32Cnt, 1u);
  ASSERT_TRUE(stInfo.iPid > 0);

  run_loop_ms(150u);
  ASSERT_EQ(dm_fs_read_file(acPidsPath, 8192u, &pcRaw, &uRawLen), DM_OK);
  (void)snprintf(acPidMatch, sizeof(acPidMatch), "\"pid\":%d", stInfo.iPid);
  ASSERT_TRUE(NULL != strstr(pcRaw, acPidMatch));
  dm_free(pcRaw);
  pcRaw = NULL;

  /* 2. PATHEXT 跨平台扩展名探测（复制本测试可执行体为 .exe，跨 macOS/Linux/Win11 均真实可执行） */
  (void)snprintf(acProbeExe, sizeof(acProbeExe), "%s/bf_probe_tool.exe", acDir);
  (void)snprintf(acNoExtPath, sizeof(acNoExtPath), "%s/bf_probe_tool", acDir);
  ASSERT_EQ(dm_fs_read_file(g_acSelfExe, 0u, &pcSelfBytes, &uSelfLen), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acProbeExe, pcSelfBytes, uSelfLen, 0700), DM_OK);
  dm_free(pcSelfBytes);
  pcSelfBytes = NULL;

  acSavedPathext[0] = '\0';
  if (0 == dm_os_getenv("PATHEXT", acSavedPathext, &uSavedPathextLen))
  {
    bHadPathext = DM_TRUE;
  }
  (void)dm_os_setenv("PATHEXT", ".EXE;.CMD;.BAT");

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLabel = "pathext-probe";
  stOpt.pcProgram = acNoExtPath;
  stOpt.ppcArgs = s_apcExit0;
  stOpt.u8Kind = BF_PROC_ONESHOT;
  ASSERT_EQ(proc_spawn_managed(&stOpt, &hExt), DM_OK);
  run_loop_ms(150u);
  if (DM_TRUE == bHadPathext)
  {
    (void)dm_os_setenv("PATHEXT", acSavedPathext);
  }
  else
  {
    (void)dm_os_unsetenv("PATHEXT");
  }

  /* 3. fini 同步清空 proc_pids.json，保证无残留与 0 内存泄漏 */
  bf_svc_proc_fini();
  drain_loop();
  ASSERT_EQ(dm_fs_read_file(acPidsPath, 8192u, &pcRaw, &uRawLen), DM_OK);
  ASSERT_TRUE(NULL != strstr(pcRaw, "\"procs\":[]"));
  dm_free(pcRaw);

  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] P1-6 async_persist_and_pathext\n");
  return 0;
}

/* ==================== TC-W7-575-L1-08: 50ms 定时器闲时自动挂起与事件唤醒 ==================== */

static void count_active_timers_walk_cb(dm_in dm_handle_st *pstHandle, dm_io void *pvArg)
{
  uint32 *pu32Cnt = (uint32 *)pvArg;
  if ((NULL != pstHandle) && (NULL != pu32Cnt) && (DM_TIMER == pstHandle->type) &&
      (0 != dm_is_active(pstHandle)))
  {
    (*pu32Cnt)++;
  }
}

static uint32 count_active_loop_timers(void)
{
  uint32 u32Cnt = 0u;
  dm_walk(dm_default_loop(), count_active_timers_walk_cb, &u32Cnt);
  return u32Cnt;
}

static int test_tc_w7_575_l1_08_timer_suspend_and_wakeup(void)
{
  bf_svc_proc_opt_st stInit;
  bf_proc_spawn_opt_st stOpt;
  bf_proc_h hOwned = BF_PROC_H_INVALID;
  bf_proc_h hRes = BF_PROC_H_INVALID;
  exit_rec_st stOwnedExit;
  exit_rec_st stResExit;
  static const char *const s_apcSleep[] = {"--helper-sleep", "30000", NULL};
  uint32 u32BaseTimers = 0u;
  uint32 u32OwnedTimers = 0u;
  uint32 u32ResActiveTimers = 0u;
  uint32 u32ResHeldTimers = 0u;
  uint32 u32ResReleasedTimers = 0u;
  uint32 u32Step = 0u;

  memset(&stInit, 0, sizeof(stInit));
  ASSERT_EQ(bf_svc_proc_init(&stInit), DM_OK);
  run_loop_ms(40u);
  u32BaseTimers = count_active_loop_timers();

  /* 1. 纯常驻 OWNED 进程（u32SilenceMs=0, u32MaxSec=0, bExitWatchdog=TRUE）：仅 proc_ext 10ms
   * 共享定时器活跃，bf_svc_proc 50ms 定时器自动挂起（相对 proc_ext 净增为 0） */
  memset(&stOwnedExit, 0, sizeof(stOwnedExit));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLabel = "w7-owned-idle";
  stOpt.pcProgram = g_acSelfExe;
  stOpt.ppcArgs = s_apcSleep;
  stOpt.u8Kind = BF_PROC_OWNED;
  stOpt.u32SilenceMs = 0u;
  stOpt.u32MaxSec = 0u;
  stOpt.bExitWatchdog = DM_TRUE;
  stOpt.pfExit = on_proc_exit;
  stOpt.pvUser = &stOwnedExit;
  ASSERT_EQ(proc_spawn_managed(&stOpt, &hOwned), DM_OK);
  run_loop_ms(120u);
  u32OwnedTimers = count_active_loop_timers();
  /* proc_ext 最多占 1 枚共享 10ms 定时器，bf_svc_proc 50ms 定时器必已停止/关闭 */
  ASSERT_TRUE(u32OwnedTimers <= (u32BaseTimers + 1u));

  /* 2. RESIDENT(u32IdleSec=2): 未 hold 时 50ms 定时器运行(+1)；proc_hold 挂起(净增0)；
   * proc_release 立刻恢复(+1) 并按期 WHY_IDLE 回收 */
  memset(&stResExit, 0, sizeof(stResExit));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLabel = "w7-res-idle";
  stOpt.pcProgram = g_acSelfExe;
  stOpt.ppcArgs = s_apcSleep;
  stOpt.u8Kind = BF_PROC_RESIDENT;
  stOpt.u32IdleSec = 2u;
  stOpt.pfExit = on_proc_exit;
  stOpt.pvUser = &stResExit;
  ASSERT_EQ(proc_spawn_managed(&stOpt, &hRes), DM_OK);
  run_loop_ms(80u);
  u32ResActiveTimers = count_active_loop_timers();
  ASSERT_EQ(u32ResActiveTimers, u32OwnedTimers + 1u);

  ASSERT_EQ(proc_hold(hRes), DM_OK);
  run_loop_ms(80u);
  u32ResHeldTimers = count_active_loop_timers();
  ASSERT_EQ(u32ResHeldTimers, u32OwnedTimers);

  ASSERT_EQ(proc_release(hRes), DM_OK);
  run_loop_ms(80u);
  u32ResReleasedTimers = count_active_loop_timers();
  ASSERT_EQ(u32ResReleasedTimers, u32OwnedTimers + 1u);

#ifdef _WIN32
  for (u32Step = 0u; (u32Step < 150u) && (0u == stResExit.u32Calls); u32Step++)
#else
  for (u32Step = 0u; (u32Step < 40u) && (0u == stResExit.u32Calls); u32Step++)
#endif
  {
    run_loop_ms(100u);
  }
  ASSERT_EQ(stResExit.u32Calls, 1u);

  /* 回收 RESIDENT 后仅剩 OWNED，50ms 定时器再次自动挂起 */
  run_loop_ms(80u);
  ASSERT_EQ(count_active_loop_timers(), u32OwnedTimers);

  ASSERT_EQ(proc_kill(hOwned), DM_OK);
  for (u32Step = 0u; (u32Step < 30u) && (0u == stOwnedExit.u32Calls); u32Step++)
  {
    run_loop_ms(50u);
  }
  bf_svc_proc_fini();
  drain_loop();
  printf("[PASS] TC-W7-575-L1-08 bf_svc_proc 50ms timer auto-suspend & event wakeup\n");
  return 0;
}

static int test_w75_bf576_pythonunbuffered_env(void)
{
  char **ppcEnv = NULL;
  const char *apcOverride[] = {"PYTHONUNBUFFERED=0", NULL};
  bool_t bFoundOne = DM_FALSE;
  bool_t bFoundZero = DM_FALSE;
  size_t uI = 0u;

  /* 非 PTY 默认注入 PYTHONUNBUFFERED=1 */
  ASSERT_EQ(proc_env_build(NULL, DM_FALSE, &ppcEnv), DM_OK);
  ASSERT_TRUE(NULL != ppcEnv);
  for (uI = 0u; NULL != ppcEnv[uI]; uI++)
  {
    if (0 == strcmp(ppcEnv[uI], "PYTHONUNBUFFERED=1"))
    {
      bFoundOne = DM_TRUE;
    }
  }
  ASSERT_EQ(bFoundOne, DM_TRUE);
  proc_env_free(ppcEnv);
  ppcEnv = NULL;

  /* PTY 默认同样注入 PYTHONUNBUFFERED=1 */
  bFoundOne = DM_FALSE;
  ASSERT_EQ(proc_env_build(NULL, DM_TRUE, &ppcEnv), DM_OK);
  for (uI = 0u; NULL != ppcEnv[uI]; uI++)
  {
    if (0 == strcmp(ppcEnv[uI], "PYTHONUNBUFFERED=1"))
    {
      bFoundOne = DM_TRUE;
    }
  }
  ASSERT_EQ(bFoundOne, DM_TRUE);
  proc_env_free(ppcEnv);
  ppcEnv = NULL;

  /* 显式传入 PYTHONUNBUFFERED=0 绝不覆写 */
  bFoundOne = DM_FALSE;
  bFoundZero = DM_FALSE;
  ASSERT_EQ(proc_env_build(apcOverride, DM_FALSE, &ppcEnv), DM_OK);
  for (uI = 0u; NULL != ppcEnv[uI]; uI++)
  {
    if (0 == strcmp(ppcEnv[uI], "PYTHONUNBUFFERED=1"))
    {
      bFoundOne = DM_TRUE;
    }
    if (0 == strcmp(ppcEnv[uI], "PYTHONUNBUFFERED=0"))
    {
      bFoundZero = DM_TRUE;
    }
  }
  ASSERT_EQ(bFoundOne, DM_FALSE);
  ASSERT_EQ(bFoundZero, DM_TRUE);
  proc_env_free(ppcEnv);
  printf("[PASS] W7.5 BF-576 Layer1 PYTHONUNBUFFERED=1 default & explicit override\n");
  return 0;
}

/* ==================== BF-278: 动态 next_deadline 降空醒与精准定时 ==================== */

typedef struct timer_inspect
{
  uint32 u32OneShotCount;
  uint64 u64MaxOneShotDueMs;
  uint64 u64MinOneShotDueMs;
} timer_inspect_st;

static void inspect_oneshot_timers_walk_cb(dm_in dm_handle_st *pstHandle, dm_io void *pvArg)
{
  timer_inspect_st *pstIn = (timer_inspect_st *)pvArg;
  if ((NULL != pstHandle) && (NULL != pstIn) && (DM_TIMER == pstHandle->type) &&
      (0 != dm_is_active(pstHandle)))
  {
    const dm_timer_st *pstT = (const dm_timer_st *)pstHandle;
    if (0u == dm_timer_get_repeat(pstT))
    {
      uint64 u64Due = dm_timer_get_due_in(pstT);
      pstIn->u32OneShotCount++;
      if (u64Due > pstIn->u64MaxOneShotDueMs)
      {
        pstIn->u64MaxOneShotDueMs = u64Due;
      }
      if ((0u == pstIn->u64MinOneShotDueMs) || (u64Due < pstIn->u64MinOneShotDueMs))
      {
        pstIn->u64MinOneShotDueMs = u64Due;
      }
    }
  }
}

static int test_tc_bf278_dynamic_next_deadline(void)
{
  bf_svc_proc_opt_st stInit;
  bf_proc_spawn_opt_st stOpt;
  bf_proc_h hRes = BF_PROC_H_INVALID;
  bf_proc_h hSil = BF_PROC_H_INVALID;
  change_rec_st stChg;
  exit_rec_st stSilExit;
  timer_inspect_st stInsp;
  static const char *const s_apcSleep[] = {"--helper-sleep", "30000", NULL};
  uint64 u64T0 = 0u;
  uint64 u64Elapsed = 0u;
  uint32 u32Step = 0u;

  memset(&stChg, 0, sizeof(stChg));
  memset(&stInit, 0, sizeof(stInit));
  stInit.pfOnChange = on_proc_change;
  stInit.pvUser = &stChg;
  ASSERT_EQ(bf_svc_proc_init(&stInit), DM_OK);

  /* 1. 空闲无进程：0 枚 one-shot 共享定时器 */
  memset(&stInsp, 0, sizeof(stInsp));
  dm_walk(dm_default_loop(), inspect_oneshot_timers_walk_cb, &stInsp);
  ASSERT_EQ(stInsp.u32OneShotCount, 0u);

  /* 2. 常驻进程 u32IdleSec=30：挂 1 枚 one-shot (repeat=0) 定时器且 due_in > 20s，绝非 50ms 空醒 */
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLabel = "bf278-res-30s";
  stOpt.pcProgram = g_acSelfExe;
  stOpt.ppcArgs = s_apcSleep;
  stOpt.u8Kind = BF_PROC_RESIDENT;
  stOpt.u32IdleSec = 30u;
  ASSERT_EQ(proc_spawn_managed(&stOpt, &hRes), DM_OK);
  run_loop_ms(80u);

  memset(&stInsp, 0, sizeof(stInsp));
  dm_walk(dm_default_loop(), inspect_oneshot_timers_walk_cb, &stInsp);
  ASSERT_EQ(stInsp.u32OneShotCount, 1u);
  ASSERT_TRUE(stInsp.u64MaxOneShotDueMs >= 20000u);

  /* 3. 新增更早 deadline（u32SilenceMs=250ms）：定时器立即重算提前，精准触发 WHY_SILENCE */
  memset(&stSilExit, 0, sizeof(stSilExit));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLabel = "bf278-sil-250ms";
  stOpt.pcProgram = g_acSelfExe;
  stOpt.ppcArgs = s_apcSleep;
  stOpt.u8Kind = BF_PROC_OWNED;
  stOpt.u32SilenceMs = 250u;
  stOpt.pfExit = on_proc_exit;
  stOpt.pvUser = &stSilExit;
  u64T0 = now_mono_ms();
  ASSERT_EQ(proc_spawn_managed(&stOpt, &hSil), DM_OK);

  memset(&stInsp, 0, sizeof(stInsp));
  dm_walk(dm_default_loop(), inspect_oneshot_timers_walk_cb, &stInsp);
  ASSERT_EQ(stInsp.u32OneShotCount, 1u);
  ASSERT_TRUE(stInsp.u64MinOneShotDueMs <= 400u);

  for (u32Step = 0u; (u32Step < 40u) && (0u == stSilExit.u32Calls); u32Step++)
  {
    run_loop_ms(50u);
  }
  u64Elapsed = now_mono_ms() - u64T0;
  ASSERT_EQ(stSilExit.u32Calls, 1u);
  ASSERT_EQ(stChg.u8LastEndWhy, BF_PROC_WHY_SILENCE);
  ASSERT_TRUE((u64Elapsed >= 180u) && (u64Elapsed <= 2000u));

  /* 4. 短定时结束后自动回弹至 30s 常驻空闲 deadline；hold 后归零 0 空醒 */
  memset(&stInsp, 0, sizeof(stInsp));
  dm_walk(dm_default_loop(), inspect_oneshot_timers_walk_cb, &stInsp);
  ASSERT_EQ(stInsp.u32OneShotCount, 1u);
  ASSERT_TRUE(stInsp.u64MaxOneShotDueMs >= 20000u);

  ASSERT_EQ(proc_hold(hRes), DM_OK);
  run_loop_ms(60u);
  memset(&stInsp, 0, sizeof(stInsp));
  dm_walk(dm_default_loop(), inspect_oneshot_timers_walk_cb, &stInsp);
  ASSERT_EQ(stInsp.u32OneShotCount, 0u);

  ASSERT_EQ(proc_kill(hRes), DM_OK);
  run_loop_ms(120u);
  bf_svc_proc_fini();
  drain_loop();
  printf("[PASS] BF-278 dynamic_next_deadline (0 idle wakeups & precise silence trigger)\n");
  return 0;
}

extern int bf__proc_resolve_program(dm_in const char *pcProgram, dm_out char *pcResolved,
                                    dm_in size_t uCap);

static int test_bf609_win_pathext_and_env_case(void)
{
  char acTmp[256];
  char acDir[320];
  char acShim[384];
  char acCmd[384];
  char acResolved[512];
  char acSavedPathext[256];
  size_t uTmpLen = sizeof(acTmp);
  size_t uSavedPathextLen = sizeof(acSavedPathext);
  bool_t bHadPathext = DM_FALSE;
  char **ppcEnv = NULL;
  const char *apcAdd[] = {"Path=C:\\First", "PATH=C:\\Second", NULL};
  uint32 u32PathCnt = 0u;
  bool_t bSawSecond = DM_FALSE;
  size_t uI = 0u;

  ASSERT_EQ(dm_os_tmpdir(acTmp, &uTmpLen), 0);
  (void)snprintf(acDir, sizeof(acDir), "%s/bf609_proc_env_%d", acTmp, (int)dm_os_getpid());
  (void)dm_fs_rm_rf(acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);

  /* 1. npm/pnpm 同名无扩展名 POSIX shim 与 .cmd 并存：Win 风格优先命中 .cmd */
  (void)snprintf(acShim, sizeof(acShim), "%s/npmshim", acDir);
  (void)snprintf(acCmd, sizeof(acCmd), "%s/npmshim.cmd", acDir);
  ASSERT_EQ(dm_fs_write_atomic(acShim, "#!/bin/sh\necho posix\n", 21u, 0755), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acCmd, "@echo off\r\necho win\r\n", 21u, 0755), DM_OK);

  acSavedPathext[0] = '\0';
  if (0 == dm_os_getenv("PATHEXT", acSavedPathext, &uSavedPathextLen))
  {
    bHadPathext = DM_TRUE;
  }
  (void)dm_os_setenv("PATHEXT", ".EXE;.CMD;.BAT");

  memset(acResolved, 0, sizeof(acResolved));
  ASSERT_EQ(bf__proc_resolve_program(acShim, acResolved, sizeof(acResolved)), DM_OK);
  ASSERT_TRUE((NULL != strstr(acResolved, "npmshim.cmd")) ||
              (NULL != strstr(acResolved, "npmshim.CMD")));

  /* 显式传 .cmd 必须直接命中自身，绝不拼 .cmd.exe */
  memset(acResolved, 0, sizeof(acResolved));
  ASSERT_EQ(bf__proc_resolve_program(acCmd, acResolved, sizeof(acResolved)), DM_OK);
  ASSERT_TRUE((NULL != strstr(acResolved, "npmshim.cmd")) ||
              (NULL != strstr(acResolved, "npmshim.CMD")));
  ASSERT_TRUE(NULL == strstr(acResolved, ".cmd.exe"));

  if (DM_TRUE == bHadPathext)
  {
    (void)dm_os_setenv("PATHEXT", acSavedPathext);
  }
  else
  {
    (void)dm_os_unsetenv("PATHEXT");
  }
  (void)dm_fs_rm_rf(acDir);

  /* 2. Windows 平台环境变量键名大小写无关去重（Path 与 PATH 不重复阴影） */
  ASSERT_EQ(proc_env_build(apcAdd, DM_FALSE, &ppcEnv), DM_OK);
  ASSERT_TRUE(NULL != ppcEnv);
  for (uI = 0u; NULL != ppcEnv[uI]; uI++)
  {
    if ((0 == strncmp(ppcEnv[uI], "PATH=", 5u)) || (0 == strncmp(ppcEnv[uI], "Path=", 5u)) ||
        (0 == strncmp(ppcEnv[uI], "path=", 5u)))
    {
      u32PathCnt++;
      if (0 == strcmp(ppcEnv[uI], "PATH=C:\\Second"))
      {
        bSawSecond = DM_TRUE;
      }
    }
  }
  if (0 == strcmp(dm_os_platform_tag(), "windows"))
  {
    ASSERT_EQ(u32PathCnt, 1u);
    ASSERT_EQ(bSawSecond, DM_TRUE);
  }
  proc_env_free(ppcEnv);
  printf("[PASS] BF-609 D-P1-02 PATHEXT shim priority & Windows env case-insensitive upsert\n");
  return 0;
}

int main(int argc, char **argv)
{
  size_t uSelfCap = sizeof(g_acSelfExe);
  size_t uTmpCap = sizeof(g_acTmpDir);
  size_t uLeaked = 0u;

  if ((argc >= 2) && (0 == strncmp(argv[1], "--helper-", 9u)))
  {
    return run_test_helper(argc, argv);
  }

  dm_set_loop_thread();
  dm_mem_tag_init();

  memset(g_acSelfExe, 0, sizeof(g_acSelfExe));
  if (DM_OK != dm_exepath(g_acSelfExe, &uSelfCap))
  {
    (void)snprintf(g_acSelfExe, sizeof(g_acSelfExe), "%s", argv[0]);
  }
  memset(g_acTmpDir, 0, sizeof(g_acTmpDir));
  if (0 != dm_os_tmpdir(g_acTmpDir, &uTmpCap))
  {
    (void)snprintf(g_acTmpDir, sizeof(g_acTmpDir), "/tmp");
  }

  if (0 != test_tc_svc_001_precheck_and_128_slots())
  {
    return 1;
  }
  if (0 != test_tc_svc_002_watchdog_500ms_x2_and_silence())
  {
    return 1;
  }
  if (0 != test_tc_svc_003_orphan_reap_pid_start_ms())
  {
    return 1;
  }
  if (0 != test_tc_svc_004_env_security_and_limits())
  {
    return 1;
  }
  if (0 != test_tc_svc_005_resident_idle_and_backoff())
  {
    return 1;
  }
  if (0 != test_tc_svc_proc_async_persist_and_pathext())
  {
    return 1;
  }
  if (0 != test_tc_w7_575_l1_08_timer_suspend_and_wakeup())
  {
    return 1;
  }
  if (0 != test_w75_bf576_pythonunbuffered_env())
  {
    return 1;
  }
  if (0 != test_tc_bf278_dynamic_next_deadline())
  {
    return 1;
  }
  if (0 != test_bf609_win_pathext_and_env_case())
  {
    return 1;
  }

  drain_loop();
  (void)dm_loop_close(dm_default_loop());
  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] test_svc_proc leaked %zu bytes\n", uLeaked);
    return 1;
  }
  printf("[PASS] test_svc_proc ALL OK (leaked=0 bytes)\n");
  return 0;
}
