/**
 ******************************************************************************
 * @file    test_bf646_acp_stall_teardown_reentrancy.c
 * @brief   BF-646-R1 / BF-655 共享进程 Collective Stall 重入销毁与自愈重试打光单测：
 *          - TC-BF655-01: perm_wait / WAITING_USER 豁免 collective stall（>180s 不误杀）
 *          - TC-BF655-02: 双槽含 perm_wait 触发 teardown -> 先置死进程、0 重入、双 runner
 *                         各仅 1 次 attempt 恢复、0 孤儿槽
 *          - TC-BF655-03: 真实子进程同步复生复用同 astProcs[i] 后旧进程延迟异步
 *                         pfOut/pfExit 被 (u32ProcID, u32Gen) 守卫拦截，新进程 100% 完好
 *          - TC-BF655-04: bf_acp__proc_handle_dead_pipe_slot 先置 GONE 后触发 teardown
 *                         仍正常完成 proc/slot 回收与恢复，绝不空转或锁死 E-1
 *          - TC-BF655-05: pre-prompt 期 (slot.i64ActiveTurnID==0, run.i64TurnID>0) 崩溃
 *                         按 (u32SlotID, u32SlotGen, i64BotID) 正常命中恢复；同 slot_id 新
 *                         slot_gen 绝不误伤新 runner
 ******************************************************************************
 */

#include <dm.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/proc_ext.h>

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "common/bf_common_util.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define bf655_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define bf655_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
#endif

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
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

static char g_acSelfExe[1024];

/* 自举 Mock ACP 服务端（--mock-bf655） */
static int run_mock_bf655_server(void)
{
  char acLine[4096];
  uint32 u32Seq = 1u;

  setvbuf(stdout, NULL, _IONBF, 0);
  while (NULL != fgets(acLine, sizeof(acLine), stdin))
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstDoc = dm_json_read(acLine, strlen(acLine), 0u, &iErr);
    const dm_json_val_t *pstRoot = NULL;
    const char *pcMethod = NULL;
    uint64 u64ID = 0u;

    if (NULL == pstDoc)
      continue;
    pstRoot = dm_json_doc_root(pstDoc);
    pcMethod = dm_json_str(pstRoot, "/method", "");
    u64ID = dm_json_u64(pstRoot, "/id", 0u);
    if (0 == strcmp(pcMethod, "initialize"))
    {
      printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"protocolVersion\":1,"
             "\"agentCapabilities\":{\"loadSession\":true}}}\n",
             (unsigned long long)u64ID);
    }
    else if (0 == strcmp(pcMethod, "session/new"))
    {
      printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"sessionId\":\"sess_655_%u\"}}\n",
             (unsigned long long)u64ID, (unsigned)u32Seq++);
    }
    else if (0 == strcmp(pcMethod, "session/load"))
    {
      const char *pcSid = dm_json_str(pstRoot, "/params/sessionId", "sess_655_loaded");
      printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"sessionId\":\"%s\"}}\n",
             (unsigned long long)u64ID, pcSid);
    }
    dm_json_doc_free(pstDoc);
  }
  return 0;
}

static void pump_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf655_sleep_ms(3u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static int create_mock_agy_in_dir(dm_in const char *pcDir)
{
  char acBinDir[640];
  char acScript[768];
  char acNewPath[4096];
  const char *pcOldPath = getenv("PATH");
  dm_fs_st stFs;
  FILE *pf = NULL;

  (void)snprintf(acBinDir, sizeof(acBinDir), "%s/bin", pcDir);
  if (DM_OK != dm_fs_mkdir_p(acBinDir, 0755))
    return -1;
  (void)snprintf(acScript, sizeof(acScript), "%s/agy", acBinDir);
  pf = fopen(acScript, "wb");
  if (NULL == pf)
    return -1;
  (void)fprintf(pf, "#!/bin/sh\nexec \"%s\" --mock-bf655 \"$@\"\n", g_acSelfExe);
  fclose(pf);
  memset(&stFs, 0, sizeof(stFs));
  (void)dm_fs_chmod(NULL, &stFs, acScript, 0755, NULL);
  dm_fs_req_cleanup(&stFs);
  (void)snprintf(acNewPath, sizeof(acNewPath), "%s:%s", acBinDir,
                 (NULL != pcOldPath) ? pcOldPath : "");
  (void)dm_os_setenv("PATH", acNewPath);
  return 0;
}

static int setup_env(dm_out char *pcDir, dm_in size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  char acDb[512];
  bf_api_acp_hooks_st stAcpHooks;

  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ(dm_os_tmpdir(acTmp, &uLen), 0);
  (void)snprintf(pcDir, uCap, "%s/bf655_test_%lld", acTmp, (long long)bf_now_utc_ms());
  ASSERT_EQ(dm_fs_mkdir_p(pcDir, 0700), DM_OK);
  ASSERT_EQ(create_mock_agy_in_dir(pcDir), 0);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf655.db", pcDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_proc_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);
  memset(&stAcpHooks, 0, sizeof(stAcpHooks));
  stAcpHooks.pcDataDir = pcDir;
  ASSERT_EQ(bf_api_acp_init(&stAcpHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);
  return 0;
}

static void teardown_env(dm_in const char *pcDir)
{
  bf_api_acp_fini();
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  bf_svc_proc_fini();
  dm_db_close();
  pump_ms(50u);
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  if ((NULL != pcDir) && ('\0' != pcDir[0]))
  {
    (void)dm_fs_rm_rf(pcDir);
  }
}

static void inject_perm_wait(dm_io bf_acp_slot_st *pstSlot, dm_in int64 i64ReqID)
{
  const char *pcJson = "{\"jsonrpc\":\"2.0\",\"id\":9001,\"method\":\"session/"
                       "request_permission\",\"params\":{\"toolCall\":{\"title\":\"bash\",\"kind\":"
                       "\"execute\"},\"options\":[{\"optionId\":\"allow_once\",\"kind\":\"allow_"
                       "once\"}]}}";
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 0u, &iErr);
  if (NULL != pstDoc)
  {
    bf_acp__handle_perm_request(pstSlot, dm_json_doc_root(pstDoc), i64ReqID, NULL);
    dm_json_doc_free(pstDoc);
  }
}

static void init_fake_shared_proc_and_two_slots(dm_in uint64 u64OldMs,
                                                dm_out bf_acp_proc_st **ppstProc,
                                                dm_out bf_acp_slot_st **ppstS1,
                                                dm_out bf_acp_slot_st **ppstS2,
                                                dm_out bf_acp_turn_runner_st **ppstR1,
                                                dm_out bf_acp_turn_runner_st **ppstR2)
{
  bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[0];
  bf_acp_slot_st *pstS1 = &g_stAcpMgr.astSlots[0];
  bf_acp_slot_st *pstS2 = &g_stAcpMgr.astSlots[1];
  bf_acp_turn_runner_st *pstR1 = &g_astAcpRunners[0];
  bf_acp_turn_runner_st *pstR2 = &g_astAcpRunners[1];

  memset(pstP, 0, sizeof(*pstP));
  pstP->bUsed = DM_TRUE;
  pstP->u32ProcID = 1u;
  pstP->u32Gen = 7u;
  pstP->eState = BF_ACP_ST_READY;
  pstP->bSharedMux = DM_TRUE;
  pstP->hProc = BF_PROC_H_INVALID;
  pstP->u32AttachedSlots = 2u;
  pstP->u32ActiveTurns = 2u;
  pstP->u64LastRxMonoMs = u64OldMs;
  pstP->u64LastActiveMonoMs = u64OldMs;
  bf_acp__copy_str(pstP->acVendor, sizeof(pstP->acVendor), "agy");

  memset(pstS1, 0, sizeof(*pstS1));
  pstS1->bUsed = DM_TRUE;
  pstS1->u32SlotID = 1u;
  pstS1->u32Gen = 11u;
  pstS1->u32ProcID = 1u;
  pstS1->u32ProcGen = 7u;
  pstS1->eState = BF_ACP_ST_READY;
  pstS1->bSharedMux = DM_TRUE;
  pstS1->i64BotID = 101;
  pstS1->i64ConvID = 201;
  pstS1->i64ActiveTurnID = 301;
  pstS1->u32ActiveTurns = 1u;
  pstS1->u64LastRxMonoMs = u64OldMs;
  bf_acp__copy_str(pstS1->acVendor, sizeof(pstS1->acVendor), "agy");
  bf_acp__copy_str(pstS1->acNativeSessID, sizeof(pstS1->acNativeSessID), "sid_1");

  memset(pstS2, 0, sizeof(*pstS2));
  pstS2->bUsed = DM_TRUE;
  pstS2->u32SlotID = 2u;
  pstS2->u32Gen = 12u;
  pstS2->u32ProcID = 1u;
  pstS2->u32ProcGen = 7u;
  pstS2->eState = BF_ACP_ST_READY;
  pstS2->bSharedMux = DM_TRUE;
  pstS2->i64BotID = 102;
  pstS2->i64ConvID = 202;
  pstS2->i64ActiveTurnID = 302;
  pstS2->u32ActiveTurns = 1u;
  pstS2->u64LastRxMonoMs = u64OldMs;
  bf_acp__copy_str(pstS2->acVendor, sizeof(pstS2->acVendor), "agy");
  bf_acp__copy_str(pstS2->acNativeSessID, sizeof(pstS2->acNativeSessID), "sid_2");

  memset(pstR1, 0, sizeof(*pstR1));
  pstR1->bUsed = DM_TRUE;
  pstR1->u64RunSeq = 1001u;
  pstR1->i64BotID = 101;
  pstR1->i64ConvID = 201;
  pstR1->i64TurnID = 301;
  pstR1->bPromptSent = DM_TRUE;
  pstR1->u64LastProgressMonoMs = u64OldMs;
  bf_acp__copy_str(pstR1->acVendor, sizeof(pstR1->acVendor), "agy");
  bf_acp__copy_str(pstR1->acTurnUID, sizeof(pstR1->acTurnUID), "trn_uid_301");
  bf_acp__runner_bind_slot(pstR1, 1u);

  memset(pstR2, 0, sizeof(*pstR2));
  pstR2->bUsed = DM_TRUE;
  pstR2->u64RunSeq = 1002u;
  pstR2->i64BotID = 102;
  pstR2->i64ConvID = 202;
  pstR2->i64TurnID = 302;
  pstR2->bPromptSent = DM_TRUE;
  pstR2->u64LastProgressMonoMs = u64OldMs;
  bf_acp__copy_str(pstR2->acVendor, sizeof(pstR2->acVendor), "agy");
  bf_acp__copy_str(pstR2->acTurnUID, sizeof(pstR2->acTurnUID), "trn_uid_302");
  bf_acp__runner_bind_slot(pstR2, 2u);

  *ppstProc = pstP;
  *ppstS1 = pstS1;
  *ppstS2 = pstS2;
  *ppstR1 = pstR1;
  *ppstR2 = pstR2;
}

/* TC-BF655-01: perm_wait / WAITING_USER 槽位 >180s 不触发 collective stall */
static int test_tc_bf655_01_watchdog_exempt(void)
{
  char acDir[512];
  bf_acp_proc_st *pstP = NULL;
  bf_acp_slot_st *pstS1 = NULL;
  bf_acp_slot_st *pstS2 = NULL;
  bf_acp_turn_runner_st *pstR1 = NULL;
  bf_acp_turn_runner_st *pstR2 = NULL;
  bf_push_presence_set_st stPres;
  uint64 u64Now = 0u;

  ASSERT_EQ(setup_env(acDir, sizeof(acDir)), 0);
  u64Now = (uint64)bf_now_mono_ms() + 300000u;
  init_fake_shared_proc_and_two_slots(u64Now - 240000u, &pstP, &pstS1, &pstS2, &pstR1, &pstR2);

  /* Case A: 槽 1 存在待审批 perm_wait -> 豁免 collective stall */
  inject_perm_wait(pstS1, 9001);
  ASSERT_EQ(bf_acp__perm_waits_has_slot(1u), DM_TRUE);
  bf_acp__watchdog_tick_shared_procs(u64Now);
  ASSERT_EQ(pstP->bUsed, DM_TRUE);
  ASSERT_EQ(pstP->eState, BF_ACP_ST_READY);

  /* 清除 perm_wait 与 bot 101 WAITING_USER，改置 bot 102 为 WAITING_USER -> 仍豁免 collective stall
   */
  bf_acp__perm_waits_clear_slot(1u);
  ASSERT_EQ(bf_acp__perm_waits_has_slot(1u), DM_FALSE);
  memset(&stPres, 0, sizeof(stPres));
  stPres.i64BotID = 101;
  stPres.i64ActiveConvID = 201;
  stPres.i64ActiveTurnID = 301;
  stPres.eState = BF_BOT_ST_THINKING;
  ASSERT_EQ(push_presence_set(&stPres), DM_OK);
  stPres.i64BotID = 102;
  stPres.i64ActiveConvID = 202;
  stPres.i64ActiveTurnID = 302;
  stPres.eState = BF_BOT_ST_WAITING_USER;
  ASSERT_EQ(push_presence_set(&stPres), DM_OK);
  bf_acp__watchdog_tick_shared_procs(u64Now);
  ASSERT_EQ(pstP->bUsed, DM_TRUE);
  ASSERT_EQ(pstP->eState, BF_ACP_ST_READY);

  /* 恢复 THINKING 后 -> 立即命中 collective stall 熔断（旧 gen=7 置死，双 runner 同步复生至新 gen）
   */
  {
    uint32 u32OldGen = pstP->u32Gen;
    stPres.eState = BF_BOT_ST_THINKING;
    ASSERT_EQ(push_presence_set(&stPres), DM_OK);
    bf_acp__watchdog_tick_shared_procs(u64Now);
    ASSERT_TRUE((DM_FALSE == pstP->bUsed) || (pstP->u32Gen != u32OldGen));
    ASSERT_EQ(pstR1->u8RecoveryAttempts, 1u);
    ASSERT_EQ(pstR2->u8RecoveryAttempts, 1u);
  }

  teardown_env(acDir);
  return 0;
}

/* TC-BF655-02: 双槽含 perm_wait 触发 teardown -> 0 重入、双 runner 各仅 attempt=1、0 孤儿槽 */
static int test_tc_bf655_02_teardown_no_reentrancy(void)
{
  char acDir[512];
  bf_acp_proc_st *pstP = NULL;
  bf_acp_slot_st *pstS1 = NULL;
  bf_acp_slot_st *pstS2 = NULL;
  bf_acp_turn_runner_st *pstR1 = NULL;
  bf_acp_turn_runner_st *pstR2 = NULL;
  uint32 u32OldGen = 0u;

  ASSERT_EQ(setup_env(acDir, sizeof(acDir)), 0);
  init_fake_shared_proc_and_two_slots((uint64)bf_now_mono_ms(), &pstP, &pstS1, &pstS2, &pstR1,
                                      &pstR2);
  u32OldGen = pstP->u32Gen;

  inject_perm_wait(pstS1, 9001);
  ASSERT_EQ(bf_acp__perm_waits_has_slot(1u), DM_TRUE);

  bf_acp__proc_teardown_and_notify(pstP, -1, 0, DM_TRUE, 0u, "collective stall test");
  ASSERT_TRUE((DM_FALSE == pstP->bUsed) || (pstP->u32Gen != u32OldGen));
  ASSERT_EQ(bf_acp__perm_waits_has_slot(1u), DM_FALSE);
  ASSERT_EQ(pstR1->u8RecoveryAttempts, 1u);
  ASSERT_EQ(pstR2->u8RecoveryAttempts, 1u);
  /* 构造已 GONE/!bUsed 进程槽再次调 proc_on_write_result 必须无害早退 */
  {
    bf_acp_proc_st stDead;
    memset(&stDead, 0, sizeof(stDead));
    stDead.bUsed = DM_FALSE;
    stDead.eState = BF_ACP_ST_GONE;
    stDead.hProc = BF_PROC_H_INVALID;
    bf_acp__proc_on_write_result(&stDead, BF_PROC_E_STOPPING);
  }
  ASSERT_EQ(pstR1->u8RecoveryAttempts, 1u);
  ASSERT_EQ(pstR2->u8RecoveryAttempts, 1u);

  teardown_env(acDir);
  return 0;
}

/* TC-BF655-03 (P0-1): 同步复生复用同 astProcs[0] 后旧进程异步 pfExit 不误杀新进程 */
static int test_tc_bf655_03_pvuser_gen_fence(void)
{
  char acDir[512];
  bf_acp_spawn_req_st stReq;
  uint32 u32Slot1 = 0u;
  uint32 u32Slot2 = 0u;
  bf_acp_slot_st *pstS1 = NULL;
  bf_acp_proc_st *pstP1 = NULL;
  bf_acp_proc_st *pstP2 = NULL;
  bf_proc_h hOldProc = BF_PROC_H_INVALID;
  uint32 u32OldProcID = 0u;
  uint32 u32NewGen = 0u;
  uint32 u32Wait = 0u;

  ASSERT_EQ(setup_env(acDir, sizeof(acDir)), 0);
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "agy";
  stReq.pcCwd = acDir;
  stReq.i64ProjID = 10;
  stReq.i64BotID = 201;
  stReq.i64ConvID = 301;
  stReq.pcDeviceID = "dev_local";

  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Slot1), DM_OK);
  pstS1 = bf_acp__slot_by_id(u32Slot1);
  ASSERT_TRUE(NULL != pstS1);
  for (u32Wait = 0u; (u32Wait < 120u) && (BF_ACP_ST_READY != pstS1->eState); u32Wait++)
  {
    pump_ms(20u);
  }
  ASSERT_EQ(pstS1->eState, BF_ACP_ST_READY);
  pstP1 = bf_acp__slot_proc(pstS1);
  ASSERT_TRUE(NULL != pstP1);
  hOldProc = pstP1->hProc;
  u32OldProcID = pstP1->u32ProcID;

  /* 立即 kill 旧 OS 进程并同步 teardown（此时旧 OS 进程的异步 pfExit 尚未到达事件循环） */
  (void)proc_kill(hOldProc);
  bf_acp__proc_teardown_and_notify(pstP1, -1, 0, DM_FALSE, 0u, "sync teardown before pfExit");
  ASSERT_EQ(pstP1->bUsed, DM_FALSE);

  /* 立即同步复生新槽 -> 必然复用到同一 astProcs[0]（同 u32ProcID，新 u32Gen） */
  stReq.i64BotID = 202;
  stReq.i64ConvID = 302;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Slot2), DM_OK);
  pstP2 = bf_acp__slot_proc(bf_acp__slot_by_id(u32Slot2));
  ASSERT_TRUE(NULL != pstP2);
  ASSERT_EQ(pstP2->u32ProcID, u32OldProcID);
  u32NewGen = pstP2->u32Gen;
  ASSERT_TRUE(u32NewGen > 0u);

  for (u32Wait = 0u; (u32Wait < 120u) && (BF_ACP_ST_READY != bf_acp__slot_by_id(u32Slot2)->eState);
       u32Wait++)
  {
    pump_ms(20u);
  }
  pump_ms(80u);
  ASSERT_EQ(pstP2->bUsed, DM_TRUE);
  ASSERT_EQ(pstP2->u32Gen, u32NewGen);
  ASSERT_EQ(pstP2->eState, BF_ACP_ST_READY);

  teardown_env(acDir);
  return 0;
}

/* TC-BF655-04 (P0-2): dead_pipe_slot 先置 eState=GONE 后触发 teardown 绝不空转 */
static int test_tc_bf655_04_dead_pipe_gone_not_skipped(void)
{
  char acDir[512];
  bf_acp_proc_st *pstP = NULL;
  bf_acp_slot_st *pstS1 = NULL;
  bf_acp_slot_st *pstS2 = NULL;
  bf_acp_turn_runner_st *pstR1 = NULL;
  bf_acp_turn_runner_st *pstR2 = NULL;
  char acSaved[128];

  ASSERT_EQ(setup_env(acDir, sizeof(acDir)), 0);
  init_fake_shared_proc_and_two_slots((uint64)bf_now_mono_ms(), &pstP, &pstS1, &pstS2, &pstR1,
                                      &pstR2);
  {
    uint32 u32OldGen = pstP->u32Gen;
    memset(acSaved, 0, sizeof(acSaved));
    ASSERT_EQ(bf_acp__proc_handle_dead_pipe_slot(1u, acSaved, sizeof(acSaved)), DM_TRUE);
    ASSERT_TRUE((DM_FALSE == pstP->bUsed) || (pstP->u32Gen != u32OldGen));
    ASSERT_EQ(pstR2->u8RecoveryAttempts, 1u);
    ASSERT_EQ(pstR1->u8RecoveryAttempts, 0u);
  }

  teardown_env(acDir);
  return 0;
}

/* TC-BF655-05 (P0-3): pre-prompt 期崩溃命中恢复 + 新 slot_gen 不被旧快照误伤 */
static int test_tc_bf655_05_preprompt_and_slot_gen(void)
{
  char acDir[512];
  bf_acp_proc_st *pstP = NULL;
  bf_acp_slot_st *pstS1 = NULL;
  bf_acp_slot_st *pstS2 = NULL;
  bf_acp_turn_runner_st *pstR1 = NULL;
  bf_acp_turn_runner_st *pstR2 = NULL;

  ASSERT_EQ(setup_env(acDir, sizeof(acDir)), 0);
  init_fake_shared_proc_and_two_slots((uint64)bf_now_mono_ms(), &pstP, &pstS1, &pstS2, &pstR1,
                                      &pstR2);
  pstS1->i64ActiveTurnID = 0;
  pstR1->bPromptSent = DM_FALSE;

  ASSERT_TRUE(NULL == bf_acp__runner_find_by_slot_checked(1u, pstS1->u32Gen + 99u, 101, 0));
  ASSERT_TRUE(pstR1 == bf_acp__runner_find_by_slot_checked(1u, pstS1->u32Gen, 101, 0));
  ASSERT_TRUE(NULL == bf_acp__runner_find_by_slot_checked(1u, pstS1->u32Gen, 101, 9999));

  {
    uint32 u32Gen1 = pstS1->u32Gen;
    bf_acp__runner_on_proc_crashed_checked(1u, u32Gen1 + 5u, 101, 0, "old_sid", "stale snap");
    ASSERT_EQ(pstR1->u8RecoveryAttempts, 0u);
    /* 模拟真实 teardown 先释放旧槽，再用快照的 u32Gen1 通知 pre-prompt runner 恢复 */
    bf_acp__slot_release_resources_ex(pstS1, DM_FALSE);
    bf_acp__runner_on_proc_crashed_checked(1u, u32Gen1, 101, 0, "sid_1", "pre-prompt crash");
    ASSERT_EQ(pstR1->u8RecoveryAttempts, 1u);
  }

  teardown_env(acDir);
  return 0;
}

int main(int argc, char **argv)
{
  size_t uLeak = 0u;

  if ((argc >= 2) && (0 == strcmp(argv[1], "--mock-bf655")))
  {
    return run_mock_bf655_server();
  }
  dm_set_loop_thread();
  dm_mem_tag_init();
  bf_acp__copy_str(g_acSelfExe, sizeof(g_acSelfExe), (argc > 0) ? argv[0] : "");

  if (0 != test_tc_bf655_01_watchdog_exempt())
    return 1;
  if (0 != test_tc_bf655_02_teardown_no_reentrancy())
    return 1;
  if (0 != test_tc_bf655_03_pvuser_gen_fence())
    return 1;
  if (0 != test_tc_bf655_04_dead_pipe_gone_not_skipped())
    return 1;
  if (0 != test_tc_bf655_05_preprompt_and_slot_gen())
    return 1;

  (void)dm_loop_close(dm_default_loop());
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    fprintf(stderr, "[FAIL] memory leak: leaked_bytes=%zu\n", uLeak);
    dm_mem_dump();
    return 1;
  }
  printf("[PASS] test_bf646_acp_stall_teardown_reentrancy (5/5 TCs, leaked_bytes=0)\n");
  return 0;
}
