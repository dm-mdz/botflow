/**
 ******************************************************************************
 * @file    test_bf742_dispatch_busy_race.c
 * @brief   BF-742 L1 单元测试：ACP active_turn_uid 空窗态 + DRAINING_FINISH +
 *          11 条回放突发 + 并发人类发送 + 100x 压力循环（0 BOT_BUSY，0B 泄漏）。
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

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

static uint32 g_u32BotBusyCount = 0u;

static void t742__on_remote_finish(dm_in const bf_cluster_rturn_finish_in_st *pstIn,
                                   dm_io void *pvUser)
{
  (void)pvUser;
  if ((NULL != pstIn) && (NULL != pstIn->pcErrCode) && (0 == strcmp(pstIn->pcErrCode, "BOT_BUSY")))
  {
    g_u32BotBusyCount++;
  }
}

static void t742__drain_loop(uint32 u32Turns)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Turns; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

typedef struct t742_db_check
{
  int64 i64ConvID;
  int64 i64QueuedCnt;
  int64 i64ErrorBubbleCnt;
} t742_db_check_st;

static int t742__seed_conv_msgs_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  int64 i64ConvID = *(int64 *)pvUser;
  int iRc = dm_db_begin(pstDb);
  int64 i64I = 0;
  dm_stmt_st *pstStmt = NULL;

  if (DM_OK != iRc)
    return iRc;
  iRc = dm_db_prep(
      pstDb,
      "INSERT OR REPLACE INTO chat_msg "
      "(id, msg_uid, conv_id, conv_seq, sender_type, sender_bot_id, body_text, queue_state, "
      " fed_turn_id, card_json, created_ms, updated_ms) "
      "VALUES (?1, ?2, ?3, ?4, 'human', 0, ?5, 'DISPATCHED', ?6, '{}', 1000, 1000);",
      &pstStmt);
  if (DM_OK != iRc)
  {
    (void)dm_db_rollback(pstDb);
    return iRc;
  }
  for (i64I = 1; i64I <= 20; i64I++)
  {
    char acUid[48];
    char acBody[64];
    (void)snprintf(acUid, sizeof(acUid), "msg_742_%lld", (long long)i64I);
    (void)snprintf(acBody, sizeof(acBody), "human message #%lld", (long long)i64I);
    dm_db_reset(pstStmt);
    (void)dm_db_bind_int64(pstStmt, 1, 74200 + i64I);
    (void)dm_db_bind_text(pstStmt, 2, acUid, -1);
    (void)dm_db_bind_int64(pstStmt, 3, i64ConvID);
    (void)dm_db_bind_int64(pstStmt, 4, i64I);
    (void)dm_db_bind_text(pstStmt, 5, acBody, -1);
    (void)dm_db_bind_int64(pstStmt, 6, 1898 + i64I);
    iRc = dm_db_step(pstStmt);
    if (DM_OK != iRc)
      break;
  }
  dm_db_finalize(pstStmt);
  if (DM_OK == iRc)
    return dm_db_commit(pstDb);
  (void)dm_db_rollback(pstDb);
  return iRc;
}

static int t742__count_state_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  t742_db_check_st *pstC = (t742_db_check_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(
      pstDb, "SELECT COUNT(*) FROM chat_msg WHERE conv_id=?1 AND queue_state='QUEUED';", &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstC->i64ConvID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
      pstC->i64QueuedCnt = dm_db_col_int64(pstStmt, 0);
    dm_db_finalize(pstStmt);
  }
  iRc = dm_db_prep(
      pstDb, "SELECT COUNT(*) FROM chat_msg WHERE conv_id=?1 AND body_text LIKE '%BOT_BUSY%';",
      &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstC->i64ConvID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
      pstC->i64ErrorBubbleCnt = dm_db_col_int64(pstStmt, 0);
    dm_db_finalize(pstStmt);
  }
  return DM_OK;
}

static void t742__noop_done(dm_in int iRc, dm_io void *pvUser)
{
  int *piDone = (int *)pvUser;
  (void)iRc;
  if (NULL != piDone)
    *piDone = 1;
}

static void t742__submit_wait(int (*pfJob)(dm_in dm_db_st *, dm_io void *), void *pvUser)
{
  int iDone = 0;
  if (DM_OK == dm_db_submit(pfJob, t742__noop_done, &iDone))
  {
    (void)pvUser;
  }
}

typedef struct t742_sync_wrap
{
  int (*pfJob)(dm_in dm_db_st *, dm_io void *);
  void *pvUser;
  int iDone;
} t742_sync_wrap_st;

static int t742__sync_trampoline(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  t742_sync_wrap_st *pstW = (t742_sync_wrap_st *)pvUser;
  return pstW->pfJob(pstDb, pstW->pvUser);
}

static void t742__sync_done(dm_in int iRc, dm_io void *pvUser)
{
  t742_sync_wrap_st *pstW = (t742_sync_wrap_st *)pvUser;
  (void)iRc;
  pstW->iDone = 1;
}

static void t742__run_db_sync(int (*pfJob)(dm_in dm_db_st *, dm_io void *), void *pvUser)
{
  t742_sync_wrap_st stW = {pfJob, pvUser, 0};
  (void)t742__submit_wait;
  if (DM_OK == dm_db_submit(t742__sync_trampoline, t742__sync_done, &stW))
  {
    while (0 == stW.iDone)
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void make_human_disp(bf_chat_dispatch_out_st *pstDisp, int64 i64BotID, int64 i64ConvID,
                            int64 i64TurnID, int64 i64MsgID, const char *pcTurnUid)
{
  memset(pstDisp, 0, sizeof(*pstDisp));
  pstDisp->i64BotID = i64BotID;
  pstDisp->i64ConvID = i64ConvID;
  pstDisp->i64TurnID = i64TurnID;
  pstDisp->i64LastMsgID = i64MsgID;
  pstDisp->u32FedCount = 1u;
  pstDisp->ai64FedMsgIDs[0] = i64MsgID;
  bf_str_copy(pstDisp->acConvKind, sizeof(pstDisp->acConvKind), "dm_human");
  bf_str_copy(pstDisp->acBotUID, sizeof(pstDisp->acBotUID), "bot_uid_742");
  bf_str_copy(pstDisp->acConvUID, sizeof(pstDisp->acConvUID), "conv_uid_742");
  bf_str_copy(pstDisp->acExecDeviceID, sizeof(pstDisp->acExecDeviceID), "dev_742");
  if (NULL != pcTurnUid)
    bf_str_copy(pstDisp->acTurnUID, sizeof(pstDisp->acTurnUID), pcTurnUid);
}

/* TC-BF742-01: Canonical non-empty turn_uid guarantee */
static int tc_bf742_01_canonical_uid(void)
{
  bf_acp_turn_runner_st stRun;
  memset(&stRun, 0, sizeof(stRun));
  stRun.i64BotID = 742;
  stRun.i64TurnID = 1898;
  bf_str_copy(stRun.acDeviceID, sizeof(stRun.acDeviceID), "mac_mini");
  bf_acp__guard_ensure_turn_uid(&stRun);
  ASSERT_TRUE('\0' != stRun.acTurnUID[0]);
  ASSERT_TRUE(0 == strcmp(stRun.acTurnUID, "turn_mac_mini_1898"));

  memset(&stRun, 0, sizeof(stRun));
  stRun.i64BotID = 742;
  stRun.u64RunSeq = 9u;
  bf_acp__guard_ensure_turn_uid(&stRun);
  ASSERT_TRUE('\0' != stRun.acTurnUID[0]);
  printf("  [PASS] TC-BF742-01: canonical non-empty turn_uid bound for turn & async runners\n");
  return 0;
}

/* TC-BF742-02: 11-message replay burst + concurrent human send + empty acTurnUID window */
static int tc_bf742_02_replay_burst_and_human_requeue(int64 i64ConvID)
{
  bf_chat_dispatch_out_st stDisp;
  t742_db_check_st stChk;
  uint32 u32I = 0u;

  g_u32BotBusyCount = 0u;
  bf_acp__runners_init();

  /* Simulate legacy replay active runner with empty acTurnUID & active_turn=1898 */
  memset(&g_astAcpRunners[0], 0, sizeof(g_astAcpRunners[0]));
  g_astAcpRunners[0].bUsed = DM_TRUE;
  g_astAcpRunners[0].ePhase = BF_ACP_RPHASE_STREAMING;
  g_astAcpRunners[0].u64RunSeq = 1u;
  g_astAcpRunners[0].i64BotID = 742;
  g_astAcpRunners[0].i64ConvID = i64ConvID;
  g_astAcpRunners[0].i64TurnID = 1898;
  g_astAcpRunners[0].acTurnUID[0] = '\0'; /* Empty window! */
  bf_str_copy(g_astAcpRunners[0].acBotUID, sizeof(g_astAcpRunners[0].acBotUID), "bot_uid_742");
  bf_str_copy(g_astAcpRunners[0].acDeviceID, sizeof(g_astAcpRunners[0].acDeviceID), "dev_742");

  /* Fire 11 replay/human concurrent dispatches into the empty-UID active window */
  for (u32I = 1u; u32I <= 11u; u32I++)
  {
    make_human_disp(&stDisp, 742, i64ConvID, 1898 + (int64)u32I, 74200 + (int64)u32I, "");
    bf_acp_on_chat_dispatch(&stDisp, NULL);
  }
  /* Also test duplicate identical turn_id (1898) idempotency */
  make_human_disp(&stDisp, 742, i64ConvID, 1898, 74212, "");
  bf_acp_on_chat_dispatch(&stDisp, NULL);

  t742__drain_loop(64u);
  /* Runner[0] MUST have been healed with a non-empty canonical acTurnUID */
  ASSERT_TRUE('\0' != g_astAcpRunners[0].acTurnUID[0]);
  ASSERT_EQ(g_u32BotBusyCount, 0LL);

  memset(&stChk, 0, sizeof(stChk));
  stChk.i64ConvID = i64ConvID;
  t742__run_db_sync(t742__count_state_db, &stChk);
  ASSERT_EQ(stChk.i64QueuedCnt, 11LL);
  ASSERT_EQ(stChk.i64ErrorBubbleCnt, 0LL);

  bf_acp__runners_fini();
  bf_chat_mailbox_mark_idle(742, 0);
  printf("  [PASS] TC-BF742-02: 11-msg burst + empty-UID race -> 11/11 queued, 0 BOT_BUSY\n");
  return 0;
}

/* TC-BF742-03: DRAINING_FINISH 1-deep parking + immediate drain + 100x stress (0B leaks) */
static int tc_bf742_03_draining_finish_and_100x_stress(int64 i64ConvID)
{
  uint32 u32Iter = 0u;
  int64 ai64Turns[8];
  uint32 u32Cnt = 0u;

  g_u32BotBusyCount = 0u;
  bf_acp__runners_init();

  for (u32Iter = 0u; u32Iter < 100u; u32Iter++)
  {
    bf_chat_dispatch_out_st stDisp;
    int64 i64TurnOld = 5000 + (int64)(u32Iter * 2u);
    int64 i64TurnNew = i64TurnOld + 1;
    char acPrompt[64];

    /* Enter DRAINING_FINISH async DB window for bot 742 */
    bf_acp__guard_mark_draining(742, i64TurnOld, "turn_old_drain");
    ASSERT_EQ(bf_acp__guard_is_draining(742), DM_TRUE);

    make_human_disp(&stDisp, 742, i64ConvID, i64TurnNew, 74201, "turn_parked_next");
    (void)snprintf(acPrompt, sizeof(acPrompt), "stress prompt #%u", (unsigned)u32Iter);
    stDisp.pcMergedPrompt = acPrompt;

    /* Incoming dispatch parks cleanly without BOT_BUSY */
    bf_acp_on_chat_dispatch(&stDisp, NULL);
    ASSERT_EQ(g_u32BotBusyCount, 0LL);
    ASSERT_EQ(bf_acp_list_active_turns(ai64Turns, 8u, NULL), 0u);

    /* Async DB commit finishes -> guard drains parked dispatch immediately */
    bf_acp__presence_set(742, 0, 0, "", BF_BOT_ST_IDLE);
    bf_acp__guard_clear_and_drain(742);
    u32Cnt = bf_acp_list_active_turns(ai64Turns, 8u, NULL);
    ASSERT_EQ(u32Cnt, 1LL);
    ASSERT_EQ(ai64Turns[0], i64TurnNew);

    /* Clean runner for next stress cycle */
    bf_acp__runner_clear(&g_astAcpRunners[0]);
    bf_acp__presence_set(742, 0, 0, "", BF_BOT_ST_IDLE);
    t742__drain_loop(8u);
  }

  bf_acp__runners_fini();
  bf_chat_mailbox_mark_idle(742, 0);
  ASSERT_EQ(g_u32BotBusyCount, 0LL);
  printf("  [PASS] TC-BF742-03: 100x DRAINING_FINISH park->drain stress (0 BOT_BUSY)\n");
  return 0;
}

int main(void)
{
  bf_test_db_fixture_st stFix;
  bf_svc_push_hooks_st stPushH;
  bf_biz_chat_hooks_st stChatH;
  bf_api_acp_hooks_st stHooks;
  int64 i64ConvID = 7421;
  size_t uLeakBefore = 0u;
  int iRc = 0;

  dm_set_loop_thread();
  dm_mem_tag_init();
  (void)dm_log_init(NULL, "test_bf742", DM_LOG_LEVEL_WARN, 0, 0);
  dm_log_set_console(0);
  uLeakBefore = dm_mem_leaked_bytes();
  printf("[test_bf742_dispatch_busy_race] running...\n");
  ASSERT_EQ(bf_test_db_fixture_open_ex(&stFix, "bf742", NULL, DM_TRUE), DM_OK);
  memset(&stPushH, 0, sizeof(stPushH));
  ASSERT_EQ(bf_svc_push_init(&stPushH), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stChatH, 0, sizeof(stChatH));
  ASSERT_EQ(bf_biz_chat_init(&stChatH), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfRemoteFinish = t742__on_remote_finish;
  stHooks.pcDataDir = stFix.acDir;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  t742__run_db_sync(t742__seed_conv_msgs_db, &i64ConvID);
  t742__drain_loop(16u);

  if (0 != tc_bf742_01_canonical_uid())
    iRc = 1;
  if ((0 == iRc) && (0 != tc_bf742_02_replay_burst_and_human_requeue(i64ConvID)))
    iRc = 1;
  if ((0 == iRc) && (0 != tc_bf742_03_draining_finish_and_100x_stress(i64ConvID)))
    iRc = 1;

  t742__drain_loop(32u);
  bf_api_acp_fini();
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  t742__drain_loop(32u);
  bf_test_db_fixture_close(&stFix);
  t742__drain_loop(16u);
  (void)dm_loop_close(dm_default_loop());
  dm_log_close();

  if (0 == iRc)
  {
    ASSERT_EQ(dm_mem_leaked_bytes(), uLeakBefore);
    printf("[test_bf742_dispatch_busy_race] ALL PASS (0 BOT_BUSY, 0B leaked)\n");
  }
  return iRc;
}
