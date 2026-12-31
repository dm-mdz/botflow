/**
 ******************************************************************************
 * @file    test_bf676_preempt_priority_and_queued_claim.c
 * @brief   P0 BF-676 (#39348 / #39360) 跨窗抢占 dm_human 优先防 dm_bot 饿死 +
 *          DM 原子认领历史 QUEUED（named_group 隔离防误抢）+ cancel_settled 竞态清理 +
 *          DM_NOT_FOUND/DM_BUSY 兜底排空 L1 回归单测（TC-BF676-01..04 + 0B 泄漏）。
 ******************************************************************************
 */

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define bf676_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define bf676_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
#endif

typedef void (*bf_dfx_log_sink_fn)(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                   dm_io void *pvUser);
extern void bf_dfx_log_set_sink(dm_in bf_dfx_log_sink_fn pfSink, dm_io void *pvUser);

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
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
      (void)fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, \
                    #b, _vb);                                                                      \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

static void pump_until(dm_in const int *piPending, dm_in uint32 u32MaxMs)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32MaxMs;
  while ((0 != *piPending) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf676_sleep_ms(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void pump_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf676_sleep_ms(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

typedef struct dfx_cap
{
  uint32 u32Count;
  char aacLines[32][512];
} dfx_cap_st;

static void on_dfx_line(dm_in dm_log_level_et eLevel, dm_in const char *pcLine, dm_io void *pvUser)
{
  dfx_cap_st *pstC = (dfx_cap_st *)pvUser;
  (void)eLevel;
  if ((NULL != pstC) && (NULL != pcLine) && (pstC->u32Count < 32u))
  {
    bf_str_copy(pstC->aacLines[pstC->u32Count], sizeof(pstC->aacLines[0]), pcLine);
    pstC->u32Count++;
  }
}

static bool_t dfx_has(dm_in const dfx_cap_st *pstC, dm_in const char *pcN1, dm_in const char *pcN2)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < pstC->u32Count; u32I++)
  {
    if ((NULL != strstr(pstC->aacLines[u32I], pcN1)) &&
        ((NULL == pcN2) || (NULL != strstr(pstC->aacLines[u32I], pcN2))))
      return DM_TRUE;
  }
  return DM_FALSE;
}

typedef struct disp_cap
{
  uint32 u32DispCnt;
  int64 i64LastConvID;
  int64 i64LastBotID;
  int64 i64LastTurnID;
  uint32 u32LastFedCnt;
  char acLastPrompt[2048];
  uint32 u32SteerCnt;
  uint32 u32SteerFedCnt;
  char acLastSteerPrompt[2048];
  int iSteerForceRc;
  uint32 u32InterruptCnt;
  int64 i64LastInterruptConv;
  int64 i64LastInterruptMsg;
} disp_cap_st;

static disp_cap_st g_stCap;
static bool_t g_bAllowSteer = DM_TRUE;

static void on_dispatch_spy(dm_in const bf_chat_dispatch_out_st *pstOut, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL == pstOut)
    return;
  g_stCap.u32DispCnt++;
  g_stCap.i64LastConvID = pstOut->i64ConvID;
  g_stCap.i64LastBotID = pstOut->i64BotID;
  g_stCap.i64LastTurnID = pstOut->i64TurnID;
  g_stCap.u32LastFedCnt = pstOut->u32FedCount;
  bf_str_copy(g_stCap.acLastPrompt, sizeof(g_stCap.acLastPrompt),
              (NULL != pstOut->pcMergedPrompt) ? pstOut->pcMergedPrompt : "");
}

static bool_t on_can_steer_spy(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                               dm_in const char *pcVendor, dm_io void *pvUser)
{
  (void)i64BotID;
  (void)i64ConvID;
  (void)pcVendor;
  (void)pvUser;
  return g_bAllowSteer;
}

static int on_steer_spy(dm_in const bf_chat_dispatch_out_st *pstDisp, dm_io void *pvUser)
{
  (void)pvUser;
  g_stCap.u32SteerCnt++;
  if (NULL != pstDisp)
  {
    g_stCap.u32SteerFedCnt = pstDisp->u32FedCount;
    bf_str_copy(g_stCap.acLastSteerPrompt, sizeof(g_stCap.acLastSteerPrompt),
                (NULL != pstDisp->pcMergedPrompt) ? pstDisp->pcMergedPrompt : "");
  }
  return g_stCap.iSteerForceRc;
}

static int on_interrupt_spy(dm_in int64 i64OldTurnID, dm_in int64 i64BotID,
                            dm_in int64 i64NewConvID, dm_in int64 i64NewMsgID,
                            dm_in bool_t bResumeOldConv, dm_io void *pvUser)
{
  (void)i64OldTurnID;
  (void)i64BotID;
  (void)bResumeOldConv;
  (void)pvUser;
  g_stCap.u32InterruptCnt++;
  g_stCap.i64LastInterruptConv = i64NewConvID;
  g_stCap.i64LastInterruptMsg = i64NewMsgID;
  return DM_OK;
}

typedef struct rc_wait
{
  int iPending;
  int iRc;
} rc_wait_st;

static void on_rc_done(dm_in int iRc, dm_io void *pvUser)
{
  rc_wait_st *pstW = (rc_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

static void on_id_done(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid,
                       dm_io void *pvUser)
{
  rc_wait_st *pstW = (rc_wait_st *)pvUser;
  (void)i64ID;
  (void)pcUid;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

typedef struct send_wait
{
  int iPending;
  int iRc;
  bf_chat_msg_send_out_st stOut;
} send_wait_st;

static void on_send_done(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut,
                         dm_io void *pvUser)
{
  send_wait_st *pstW = (send_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
}

typedef struct sql_job
{
  int iPending;
  int iRc;
  bool_t bReadStr;
  char acSql[2048];
  int64 i64Val;
  char acStr[64];
} sql_job_st;

static int db_exec_sql_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sql_job_st *pstJ = (sql_job_st *)pvUser;
  return dm_db_exec(pstDb, pstJ->acSql);
}

static int db_query_i64_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sql_job_st *pstJ = (sql_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->acSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    pstJ->i64Val = dm_db_col_int64(pstS, 0);
    if (DM_TRUE == pstJ->bReadStr)
      bf_str_copy(pstJ->acStr, sizeof(pstJ->acStr), dm_db_col_text(pstS, 1));
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static void on_sql_done(dm_in int iRc, dm_io void *pvUser)
{
  sql_job_st *pstJ = (sql_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static int exec_sql_sync(dm_in const char *pcSql)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  bf_str_copy(stJ.acSql, sizeof(stJ.acSql), pcSql);
  if (DM_OK != dm_db_submit(db_exec_sql_db, on_sql_done, &stJ))
    return DM_INVALID;
  pump_until(&stJ.iPending, 2000u);
  return stJ.iRc;
}

static int64 query_i64_sync(dm_in const char *pcSql, dm_out char *pcStrOut, dm_in size_t uCap)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  stJ.bReadStr = ((NULL != pcStrOut) && (uCap > 0u)) ? DM_TRUE : DM_FALSE;
  bf_str_copy(stJ.acSql, sizeof(stJ.acSql), pcSql);
  if (DM_OK != dm_db_submit(db_query_i64_db, on_sql_done, &stJ))
    return -1;
  pump_until(&stJ.iPending, 2000u);
  if ((NULL != pcStrOut) && (uCap > 0u))
    bf_str_copy(pcStrOut, uCap, stJ.acStr);
  return stJ.i64Val;
}

static int send_msg_sync(dm_in int64 i64ConvID, dm_in const char *pcSender,
                         dm_in int64 i64SenderBot, dm_in const char *pcBody,
                         dm_out bf_chat_msg_send_out_st *pstOut)
{
  bf_chat_msg_send_in_st stIn;
  send_wait_st stW;

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64ConvID = i64ConvID;
  stIn.pcSenderType = pcSender;
  stIn.i64SenderBotID = i64SenderBot;
  stIn.pcBodyText = pcBody;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  if (DM_OK != bf_chat_msg_send(&stIn, on_send_done, &stW))
    return DM_INVALID;
  pump_until(&stW.iPending, 2000u);
  if (NULL != pstOut)
    *pstOut = stW.stOut;
  return stW.iRc;
}

static int finish_turn_sync(dm_in int64 i64TurnID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                            dm_in const char *pcStatus)
{
  rc_wait_st stW;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  if (DM_OK != bf_chat_turn_finish(i64TurnID, i64ConvID, i64BotID,
                                   (0 == strcmp(pcStatus, "done")) ? "ok" : "", "{}", pcStatus,
                                   on_id_done, &stW))
    return DM_INVALID;
  pump_until(&stW.iPending, 2000u);
  return stW.iRc;
}

static int test_bf676_tc01_preempt_reservation_cas_and_eviction(void)
{
  bf_chat_msg_send_out_st stBotOut, stHumOut;
  rc_wait_st stRc;
  char acSql[512];
  int64 i64Now = bf_now_utc_ms();
  int64 i64BotTurn = 0;
  int64 i64Dummy = 0;

  /* 1. Start same-conv active turn on conv=100 (non-steer vendor) + seed dm_bot unread_pending */
  g_bAllowSteer = DM_FALSE;
  memset(&g_stCap, 0, sizeof(g_stCap));
  ASSERT_EQ(send_msg_sync(100, "human", 0, "initial conv100 work", &stBotOut), DM_OK);
  ASSERT_TRUE(stBotOut.i64TurnID > 0);
  i64BotTurn = stBotOut.i64TurnID;
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_msg(id, msg_uid, conv_id, conv_seq, sender_type, sender_bot_id, body_text, "
      "queue_state, status, created_ms, updated_ms) "
      "VALUES(6101, 'm-6101', 101, 99, 'bot', 11, 'dm_bot unread wake', 'SENT', 'done', %lld, "
      "%lld);"
      "INSERT INTO chat_unread_pending(conv_id, bot_id, msg_id, conv_seq, want_wake, "
      "consumed_turn_id, created_ms) VALUES(101, 10, 6101, 99, 2, 0, %lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);

  /* 2. BF-648: same-conv non-steer human send in conv=100 arms mailbox preempt reservation */
  memset(&g_stCap, 0, sizeof(g_stCap));
  ASSERT_EQ(send_msg_sync(100, "human", 0, "boss preempt 16:24:23", &stHumOut), DM_OK);
  ASSERT_EQ(g_stCap.u32InterruptCnt, 1u);
  ASSERT_EQ(bf_chat_mailbox_preempt_conv(10), 100);

  /* 3. Turn finish(aborted) arrives BEFORE cancel_settled: dm_bot MUST NOT steal slot */
  ASSERT_EQ(finish_turn_sync(i64BotTurn, 100, 10, "aborted"), DM_OK);
  pump_ms(60u);
  ASSERT_EQ(g_stCap.u32DispCnt, 0u);
  ASSERT_EQ(bf_chat_mailbox_preempt_conv(10), 100);
  g_bAllowSteer = DM_TRUE;

  /* 4. Human dispatch_single_msg succeeds and clears preempt reservation */
  memset(&stRc, 0, sizeof(stRc));
  stRc.iPending = 1;
  ASSERT_EQ(bf_chat_dispatch_single_msg(100, 10, stHumOut.i64MsgID, on_rc_done, &stRc), DM_OK);
  pump_until(&stRc.iPending, 2000u);
  ASSERT_EQ(stRc.iRc, DM_OK);
  ASSERT_EQ(g_stCap.u32DispCnt, 1u);
  ASSERT_EQ(g_stCap.i64LastConvID, 100);
  ASSERT_EQ(bf_chat_mailbox_preempt_conv(10), 0);
  ASSERT_EQ(finish_turn_sync(g_stCap.i64LastTurnID, 100, 10, "done"), DM_OK);
  pump_ms(40u);
  if (g_stCap.i64LastTurnID > 0)
  {
    (void)finish_turn_sync(g_stCap.i64LastTurnID, g_stCap.i64LastConvID, 10, "done");
    pump_ms(30u);
  }
  ASSERT_EQ(exec_sql_sync("DELETE FROM chat_unread_pending;"), DM_OK);

  /* 5. CAS clear_preempt(bot, expected_conv) does not clobber convB with stale convA */
  bf_chat_mailbox_mark_cancelling_preempt(10, 0, 100);
  bf_chat_mailbox_mark_cancelling_preempt(10, 0, 102);
  bf_chat_mailbox_clear_preempt(10, 100);
  ASSERT_EQ(bf_chat_mailbox_preempt_conv(10), 102);

  /* 6. bf_mb__alloc eviction guard preserves IDLE slot holding active preempt */
  bf_chat_mailbox_mark_idle(10, 0);
  ASSERT_EQ(bf_chat_mailbox_preempt_conv(10), 102);
  for (i64Dummy = 500; i64Dummy < 770; i64Dummy++)
  {
    bf_chat_mailbox_mark_active(i64Dummy, "u", i64Dummy, "t", 100, "dev-local");
    bf_chat_mailbox_mark_idle(i64Dummy, i64Dummy);
  }
  ASSERT_EQ(bf_chat_mailbox_preempt_conv(10), 102);
  bf_chat_mailbox_clear_preempt(10, 102);
  ASSERT_EQ(bf_chat_mailbox_preempt_conv(10), 0);
  bf_chat_mailbox_reset();
  printf("  [PASS] TC-BF676-01 preempt reservation + CAS clear + bf_mb__alloc eviction guard\n");
  return 0;
}

static int test_bf676_tc02_cancel_settled_race_and_fallback(dm_io dfx_cap_st *pstDfx)
{
  bf_chat_msg_send_out_st stHumOut, stQOut;
  bf_acp_slot_st *pstSlot = &g_stAcpMgr.astSlots[0];
  bf_acp_turn_runner_st *pstR = &g_astAcpRunners[0];
  char acStatus[64] = "";
  char acSql[512];
  int64 i64Now = bf_now_utc_ms();

  /* 1. Seed same-conv preempted turn 8801 on conv=100 */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_turn(id, turn_uid, proj_id, conv_id, bot_id, trigger_by, status, "
      "started_ms) VALUES(8801, 'turn-old-8801', 1, 100, 10, 'human', 'running', %lld);",
      (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  /* BF-648: arm preempt via same-conv non-steer send while bot has active turn 8801 in conv=100 */
  g_bAllowSteer = DM_FALSE;
  bf_chat_mailbox_mark_active(10, "bot-10", 8801, "turn-old-8801", 100, "dev-local");
  memset(&g_stCap, 0, sizeof(g_stCap));
  ASSERT_EQ(send_msg_sync(100, "human", 0, "human preempt wins race", &stHumOut), DM_OK);
  ASSERT_EQ(bf_chat_mailbox_preempt_conv(10), 100);
  g_bAllowSteer = DM_TRUE;

  /* Arm ACP waiter while slot is cancelling (cancels 8801, leaves raced 8802 running) */
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->i64BotID = 10;
  pstSlot->i64ConvID = 100;
  pstSlot->i64ActiveTurnID = 8801;
  pstSlot->bCancellingTurn = DM_TRUE;
  pstSlot->u32ActiveTurns = 1u;
  ASSERT_EQ(bf_acp_arm_preempt_for_human(8801, 10, 100, stHumOut.i64MsgID, DM_FALSE, NULL), DM_OK);
  /* Re-arm same bot -> in-place single-waiter reuse returns DM_OK immediately */
  ASSERT_EQ(bf_acp_arm_preempt_for_human(8801, 10, 100, stHumOut.i64MsgID, DM_FALSE, NULL), DM_OK);
  pump_ms(60u);
  ASSERT_EQ(bf_acp__has_pending_human_preempt(10), DM_TRUE);

  /* Inject raced non-dm_human bWaitCancelSettle runner holding live turn 8802 */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_turn(id, turn_uid, proj_id, conv_id, bot_id, trigger_by, status, "
      "started_ms) VALUES(8802, 'turn-raced-8802', 1, 101, 10, 'dm_bot_reply', 'running', %lld);",
      (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  memset(pstR, 0, sizeof(*pstR));
  pstR->bUsed = DM_TRUE;
  pstR->bWaitCancelSettle = DM_TRUE;
  pstR->i64BotID = 10;
  pstR->i64ConvID = 101;
  pstR->i64TurnID = 8802;
  bf_str_copy(pstR->acConvKind, sizeof(pstR->acConvKind), "dm_bot");

  /* Settle slot -> Step 2 aborts 8802 on FIFO DB queue before Step 3 launches human conv=100 */
  pstSlot->bCancellingTurn = DM_FALSE;
  pstSlot->u32ActiveTurns = 0u;
  bf_acp__runner_on_cancel_settled(10, 100);
  pump_ms(120u);
  ASSERT_EQ(pstR->bWaitCancelSettle, DM_FALSE);
  ASSERT_EQ(pstR->bUsed, DM_FALSE);
  (void)query_i64_sync("SELECT id, status FROM chat_turn WHERE id=8802;", acStatus,
                       sizeof(acStatus));
  ASSERT_TRUE(0 == strcmp(acStatus, "aborted"));
  ASSERT_EQ(g_stCap.u32DispCnt, 1u);
  ASSERT_EQ(g_stCap.i64LastConvID, 100);
  ASSERT_TRUE(NULL != strstr(g_stCap.acLastPrompt, "human preempt wins race"));
  ASSERT_EQ(finish_turn_sync(g_stCap.i64LastTurnID, 100, 10, "done"), DM_OK);
  pump_ms(40u);

  /* 2. DM_NOT_FOUND fallback: missing msgID emits PREEMPT_DISPATCH_FAIL, clears preempt,
   * and drains remaining QUEUED msg via dispatch_queued */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_msg(msg_uid, conv_id, conv_seq, sender_type, body_text, queue_state, "
      "status, created_ms, updated_ms) VALUES('msg-fb-676', 100, 900, 'human', "
      "'FALLBACK_DRAIN_676', 'QUEUED', 'done', %lld, %lld);",
      (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  memset(&g_stCap, 0, sizeof(g_stCap));
  memset(pstDfx, 0, sizeof(*pstDfx));
  bf_chat_mailbox_mark_cancelling_preempt(10, 0, 100);
  pstSlot->bCancellingTurn = DM_FALSE;
  ASSERT_EQ(bf_acp_arm_preempt_for_human(8801, 10, 100, 999999, DM_FALSE, NULL), DM_OK);
  pump_ms(120u);
  ASSERT_TRUE(DM_TRUE == dfx_has(pstDfx, "PREEMPT_DISPATCH_FAIL", "msg=999999"));
  ASSERT_EQ(bf_chat_mailbox_preempt_conv(10), 0);
  ASSERT_EQ(g_stCap.u32DispCnt, 1u);
  ASSERT_TRUE(NULL != strstr(g_stCap.acLastPrompt, "FALLBACK_DRAIN_676"));
  ASSERT_EQ(finish_turn_sync(g_stCap.i64LastTurnID, 100, 10, "done"), DM_OK);
  pump_ms(40u);
  (void)stQOut;
  pstSlot->bUsed = DM_FALSE;
  printf("  [PASS] TC-BF676-02 cancel_settled race abort + DM_NOT_FOUND DFX & queue fallback\n");
  return 0;
}

static int test_bf676_tc03_dm_atomic_queued_claim_and_group_isolation(void)
{
  bf_chat_msg_send_out_st stOut;
  rc_wait_st stRc;
  char acSql[1024];
  int64 i64Now = bf_now_utc_ms();
  int64 i64MsgA = 0, i64MsgB = 0, i64Grp1 = 0, i64Grp2 = 0, i64ActiveTurn = 0;

  /* 1. dm_human atomic claim: hist QUEUED A + target B -> merged [A, B], 0 QUEUED left */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_msg(id, msg_uid, conv_id, conv_seq, sender_type, body_text, queue_state, "
      "status, created_ms, updated_ms) VALUES"
      "(7101, 'm-7101', 100, 910, 'human', 'HIST_QUEUED_A_676', 'QUEUED', 'done', %lld, %lld),"
      "(7102, 'm-7102', 100, 911, 'human', 'TARGET_B_676', 'QUEUED', 'done', %lld, %lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  i64MsgA = 7101;
  i64MsgB = 7102;
  memset(&g_stCap, 0, sizeof(g_stCap));
  memset(&stRc, 0, sizeof(stRc));
  stRc.iPending = 1;
  ASSERT_EQ(bf_chat_dispatch_single_msg(100, 10, i64MsgB, on_rc_done, &stRc), DM_OK);
  pump_until(&stRc.iPending, 2000u);
  ASSERT_EQ(stRc.iRc, DM_OK);
  ASSERT_EQ(g_stCap.u32LastFedCnt, 2u);
  {
    const char *pcA = strstr(g_stCap.acLastPrompt, "HIST_QUEUED_A_676");
    const char *pcB = strstr(g_stCap.acLastPrompt, "TARGET_B_676");
    ASSERT_TRUE((NULL != pcA) && (NULL != pcB) && (pcA < pcB));
  }
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_msg WHERE conv_id=100 AND "
                           "queue_state='QUEUED';",
                           NULL, 0u),
            0);
  i64ActiveTurn = g_stCap.i64LastTurnID;
  (void)i64MsgA;

  /* 2. DM STEER absorbs historical QUEUED; failure rolls back ALL, success claims ALL */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_msg(id, msg_uid, conv_id, conv_seq, sender_type, body_text, queue_state, "
      "status, created_ms, updated_ms) VALUES"
      "(7103, 'm-7103', 100, 912, 'human', 'STEER_HIST_Q1', 'QUEUED', 'done', %lld, %lld);",
      (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  g_stCap.u32SteerCnt = 0u;
  g_stCap.iSteerForceRc = DM_BUSY;
  ASSERT_EQ(send_msg_sync(100, "human", 0, "STEER_FAIL_S2", &stOut), DM_OK);
  pump_ms(60u);
  ASSERT_EQ(g_stCap.u32SteerCnt, 1u);
  ASSERT_EQ(g_stCap.u32SteerFedCnt, 2u);
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_msg WHERE conv_id=100 AND "
                           "queue_state='QUEUED';",
                           NULL, 0u),
            2);

  g_stCap.u32SteerCnt = 0u;
  g_stCap.iSteerForceRc = DM_OK;
  ASSERT_EQ(send_msg_sync(100, "human", 0, "STEER_OK_S3", &stOut), DM_OK);
  pump_ms(60u);
  ASSERT_EQ(g_stCap.u32SteerCnt, 1u);
  ASSERT_EQ(g_stCap.u32SteerFedCnt, 3u);
  ASSERT_TRUE(NULL != strstr(g_stCap.acLastSteerPrompt, "STEER_HIST_Q1"));
  ASSERT_TRUE(NULL != strstr(g_stCap.acLastSteerPrompt, "STEER_FAIL_S2"));
  ASSERT_TRUE(NULL != strstr(g_stCap.acLastSteerPrompt, "STEER_OK_S3"));
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_msg WHERE conv_id=100 AND "
                           "queue_state='QUEUED';",
                           NULL, 0u),
            0);
  ASSERT_EQ(finish_turn_sync(i64ActiveTurn, 100, 10, "done"), DM_OK);
  pump_ms(40u);

  /* 3. named_group isolation: Bot10 dispatch_single_msg MUST NOT steal @Peer11 QUEUED */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_msg(id, msg_uid, conv_id, conv_seq, sender_type, body_text, queue_state, "
      "status, created_ms, updated_ms) VALUES"
      "(7201, 'm-7201', 200, 1, 'human', '@Peer11 private work', 'QUEUED', 'done', %lld, %lld),"
      "(7202, 'm-7202', 200, 2, 'human', '@Core10 target work', 'QUEUED', 'done', %lld, %lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  i64Grp1 = 7201;
  i64Grp2 = 7202;
  memset(&g_stCap, 0, sizeof(g_stCap));
  memset(&stRc, 0, sizeof(stRc));
  stRc.iPending = 1;
  ASSERT_EQ(bf_chat_dispatch_single_msg(200, 10, i64Grp2, on_rc_done, &stRc), DM_OK);
  pump_until(&stRc.iPending, 2000u);
  ASSERT_EQ(stRc.iRc, DM_OK);
  ASSERT_EQ(g_stCap.u32LastFedCnt, 1u);
  ASSERT_TRUE(NULL != strstr(g_stCap.acLastPrompt, "@Core10 target work"));
  ASSERT_TRUE(NULL == strstr(g_stCap.acLastPrompt, "@Peer11 private work"));
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_msg WHERE id=7201 AND queue_state='QUEUED';",
                           NULL, 0u),
            1);
  ASSERT_EQ(finish_turn_sync(g_stCap.i64LastTurnID, 200, 10, "done"), DM_OK);
  pump_ms(40u);
  ASSERT_EQ(exec_sql_sync("DELETE FROM chat_msg WHERE conv_id=200;"), DM_OK);
  (void)i64Grp1;
  printf("  [PASS] TC-BF676-03 DM atomic QUEUED claim + STEER rollback + named_group isolation\n");
  return 0;
}

static int test_bf676_tc04_cross_conv_dm_human_priority(void)
{
  bf_chat_msg_send_out_st stBotOut;
  char acSql[1024];
  int64 i64Now = bf_now_utc_ms();
  int64 i64BotTurn = 0;

  /* Start active dm_bot turn on conv=101 */
  memset(&g_stCap, 0, sizeof(g_stCap));
  ASSERT_EQ(send_msg_sync(101, "bot", 11, "dm_bot running turn", &stBotOut), DM_OK);
  i64BotTurn = stBotOut.i64TurnID;
  ASSERT_TRUE(i64BotTurn > 0);

  /* Seed EARLIER dm_bot QUEUED (id=7301) + unread_pending AND LATER dm_human QUEUED (id=7302) */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_msg(id, msg_uid, conv_id, conv_seq, sender_type, sender_bot_id, body_text, "
      "queue_state, status, created_ms, updated_ms) VALUES"
      "(7301, 'm-7301', 101, 950, 'bot', 11, 'EARLIER_DM_BOT_Q', 'QUEUED', 'done', %lld, %lld),"
      "(7302, 'm-7302', 100, 951, 'human', 0, 'LATER_DM_HUMAN_Q', 'QUEUED', 'done', %lld, %lld);"
      "INSERT INTO chat_unread_pending(conv_id, bot_id, msg_id, conv_seq, want_wake, "
      "consumed_turn_id, created_ms) VALUES(101, 10, 7301, 950, 2, 0, %lld);",
      (long long)i64Now, (long long)i64Now, (long long)(i64Now + 10), (long long)(i64Now + 10),
      (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);

  /* Finishing dm_bot turn(done) MUST prioritize dm_human conv=100 over earlier dm_bot conv=101 */
  memset(&g_stCap, 0, sizeof(g_stCap));
  ASSERT_EQ(finish_turn_sync(i64BotTurn, 101, 10, "done"), DM_OK);
  pump_ms(100u);
  ASSERT_EQ(g_stCap.u32DispCnt, 1u);
  ASSERT_EQ(g_stCap.i64LastConvID, 100);
  ASSERT_TRUE(NULL != strstr(g_stCap.acLastPrompt, "LATER_DM_HUMAN_Q"));
  ASSERT_EQ(finish_turn_sync(g_stCap.i64LastTurnID, 100, 10, "done"), DM_OK);
  pump_ms(60u);
  printf("  [PASS] TC-BF676-04 cross-conv turn_finish prioritizes dm_human over earlier dm_bot\n");
  return 0;
}

static bf_acp_turn_runner_st *find_runner_by_turn(dm_in int64 i64TurnID)
{
  for (uint32 u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    if ((DM_TRUE == g_astAcpRunners[u32I].bUsed) && (DM_FALSE == g_astAcpRunners[u32I].bFinished) &&
        (g_astAcpRunners[u32I].i64TurnID == i64TurnID))
    {
      return &g_astAcpRunners[u32I];
    }
  }
  return NULL;
}

static void reset_bot10_test_slot(dm_in uint32 u32Gen)
{
  bf_push_presence_set_st stIdle = {.i64BotID = 10, .eState = BF_BOT_ST_IDLE};
  for (uint32 u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    if (DM_TRUE == g_astAcpRunners[u32I].bUsed)
    {
      bf_acp__runner_clear(&g_astAcpRunners[u32I]);
    }
    if ((u32I > 0u) && (DM_TRUE == g_stAcpMgr.astSlots[u32I].bUsed))
    {
      (void)bf_acp_stop_slot(g_stAcpMgr.astSlots[u32I].u32SlotID);
    }
  }
  pump_ms(20u);
  bf_acp__steer_reset_all();
  memset(&g_stAcpMgr.astSlots[0], 0, sizeof(g_stAcpMgr.astSlots[0]));
  g_stAcpMgr.astSlots[0].bUsed = DM_TRUE;
  g_stAcpMgr.astSlots[0].u32SlotID = 1u;
  g_stAcpMgr.astSlots[0].u32Gen = u32Gen;
  g_stAcpMgr.astSlots[0].i64BotID = 10;
  g_stAcpMgr.astSlots[0].i64ConvID = 101;
  g_stAcpMgr.astSlots[0].i64LastAsyncOriginConvID = 101;
  g_stAcpMgr.astSlots[0].eState = BF_ACP_ST_READY;
  bf_str_copy(g_stAcpMgr.astSlots[0].acDeviceID, sizeof(g_stAcpMgr.astSlots[0].acDeviceID),
              "dev-local");
  bf_str_copy(g_stAcpMgr.astSlots[0].acVendor, sizeof(g_stAcpMgr.astSlots[0].acVendor), "codex");
  (void)push_presence_set(&stIdle);
}

static int test_bf690_tc05_cancel_settled_no_zombie_async_busy(dm_io dfx_cap_st *pstDfx)
{
  bf_acp_update_ev_st stEv;
  bf_chat_dispatch_out_st stDisp;
  bf_acp_turn_runner_st *pstRun = NULL;
  bool_t bOrigDispatch = g_stAcpMgr.stHooks.bDispatchToBiz;

  g_stAcpMgr.stHooks.bDispatchToBiz = DM_TRUE;
  reset_bot10_test_slot(11u);
  memset(pstDfx, 0, sizeof(*pstDfx));
  memset(&stEv, 0, sizeof(stEv));
  stEv.eKind = BF_ACP_U_TEXT_CHUNK;
  bf_str_copy(stEv.acText, sizeof(stEv.acText), "trailing chunk after cancel_settled");

  /* 1. While human preempt waiter is armed, trailing unsolicited chunk is rejected (0 runner) */
  g_stAcpMgr.astSlots[0].bLastCancelWasPreempt = DM_TRUE;
  ASSERT_EQ(bf_acp_arm_preempt_for_human(0, 10, 100, 8101, DM_FALSE, NULL), DM_OK);
  ASSERT_EQ(bf_acp__async_on_unsolicited_ev(&g_stAcpMgr.astSlots[0], &stEv), DM_FALSE);
  ASSERT_TRUE(NULL == bf_acp__runner_find_by_slot(1u));

  /* 2. Even after waiter clears (interrupt_try_fire +1ms DB window), fence blocks trailing chunk */
  bf_acp__steer_reset_all();
  bf_acp__async_fence_bot_other_slots(10, 0u, "human_preempt");
  ASSERT_EQ(g_stAcpMgr.astSlots[0].bAsyncFenced, DM_TRUE);
  ASSERT_EQ(bf_acp__async_on_unsolicited_ev(&g_stAcpMgr.astSlots[0], &stEv), DM_FALSE);
  ASSERT_TRUE(NULL == bf_acp__runner_find_by_slot(1u));

  /* 3. Human turn dispatch succeeds with ZERO DM_BUSY false rejection */
  memset(&stDisp, 0, sizeof(stDisp));
  stDisp.i64ConvID = 100;
  stDisp.i64BotID = 10;
  stDisp.i64TurnID = 9101;
  bf_str_copy(stDisp.acBotUID, sizeof(stDisp.acBotUID), "bot-10");
  bf_str_copy(stDisp.acConvUID, sizeof(stDisp.acConvUID), "conv-100");
  bf_str_copy(stDisp.acTurnUID, sizeof(stDisp.acTurnUID), "trn-9101");
  bf_str_copy(stDisp.acExecDeviceID, sizeof(stDisp.acExecDeviceID), "dev-local");
  bf_acp_on_chat_dispatch(&stDisp, NULL);
  ASSERT_EQ(dfx_has(pstDfx, "DISPATCH_REJECT_BUSY", NULL), DM_FALSE);
  pstRun = find_runner_by_turn(9101);
  ASSERT_TRUE(NULL != pstRun);
  ASSERT_EQ(pstRun->i64BotID, 10);

  reset_bot10_test_slot(12u);
  pump_ms(40u);
  g_stAcpMgr.stHooks.bDispatchToBiz = bOrigDispatch;
  printf("  [PASS] TC-BF690-05 cancel_settled +1ms trailing chunk fenced & 0 DM_BUSY\n");
  return 0;
}

static int install_mock_codex_cli(dm_in const char *pcDir, dm_out char *pcOrigPath,
                                  dm_in size_t uOrigCap)
{
  static const char *const s_apcBins[] = {"codex", "agy", "claude"};
  char acBinDir[320];
  char acScript[384];
  char acNewPath[2048];
  const char *pcOld = getenv("PATH");
  uint32 u32I = 0u;

  bf_str_copy(pcOrigPath, uOrigCap, (NULL != pcOld) ? pcOld : "");
  (void)snprintf(acBinDir, sizeof(acBinDir), "%s/bin", pcDir);
  if (DM_OK != dm_fs_mkdir_p(acBinDir, 0755u))
  {
    return DM_IO;
  }
  for (u32I = 0u; u32I < (uint32)(sizeof(s_apcBins) / sizeof(s_apcBins[0])); u32I++)
  {
    FILE *pf = NULL;
#ifdef _WIN32
    (void)snprintf(acScript, sizeof(acScript), "%s\\%s.cmd", acBinDir, s_apcBins[u32I]);
    pf = fopen(acScript, "wb");
    if (NULL == pf)
    {
      return DM_IO;
    }
    (void)fprintf(pf, "@echo off\r\nfindstr \"^$\" >nul\r\n");
    (void)fclose(pf);
#else
    dm_fs_st stFs;
    (void)snprintf(acScript, sizeof(acScript), "%s/%s", acBinDir, s_apcBins[u32I]);
    pf = fopen(acScript, "wb");
    if (NULL == pf)
    {
      return DM_IO;
    }
    (void)fprintf(pf, "#!/bin/sh\nwhile IFS= read -r _l; do :; done\n");
    (void)fclose(pf);
    memset(&stFs, 0, sizeof(stFs));
    (void)dm_fs_chmod(NULL, &stFs, acScript, 0755, NULL);
    dm_fs_req_cleanup(&stFs);
#endif
  }
#ifdef _WIN32
  (void)snprintf(acNewPath, sizeof(acNewPath), "%s;%s", acBinDir, pcOrigPath);
  if (0 != _putenv_s("PATH", acNewPath))
  {
    return DM_IO;
  }
#else
  (void)snprintf(acNewPath, sizeof(acNewPath), "%s:%s", acBinDir, pcOrigPath);
  if (0 != setenv("PATH", acNewPath, 1))
  {
    return DM_IO;
  }
#endif
  return DM_OK;
}

static void restore_path_env(dm_in const char *pcOrigPath)
{
#ifdef _WIN32
  (void)_putenv_s("PATH", (NULL != pcOrigPath) ? pcOrigPath : "");
#else
  (void)setenv("PATH", (NULL != pcOrigPath) ? pcOrigPath : "", 1);
#endif
}

static void wait_bot10_orphan_turn_aborted(dm_in uint32 u32MaxMs)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32MaxMs;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    int64 i64Active = 0;
    int64 i64Aborted = 0;
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    i64Active = query_i64_sync("SELECT COUNT(1) FROM chat_turn WHERE bot_id=10 "
                               "AND status IN ('starting','streaming','running');",
                               NULL, 0u);
    i64Aborted = query_i64_sync(
        "SELECT COUNT(1) FROM chat_turn WHERE bot_id=10 AND status='aborted';", NULL, 0u);
    if ((0 == i64Active) && (i64Aborted >= 1))
    {
      break;
    }
    bf676_sleep_ms(5u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static int test_bf690_tc06_dispatch_evicts_speculative_async_turn0(dm_io dfx_cap_st *pstDfx)
{
  bf_acp_update_ev_st stEv;
  bf_chat_dispatch_out_st stDisp;
  bf_acp_turn_runner_st *pstRun = NULL;
  char acSql[512];
  int64 i64Now = bf_now_utc_ms();
  bool_t bOrigDispatch = g_stAcpMgr.stHooks.bDispatchToBiz;

  g_stAcpMgr.stHooks.bDispatchToBiz = DM_TRUE;
  ASSERT_EQ(exec_sql_sync("DELETE FROM chat_turn WHERE bot_id=10;"), DM_OK);
  reset_bot10_test_slot(21u);
  memset(pstDfx, 0, sizeof(*pstDfx));
  memset(&stEv, 0, sizeof(stEv));
  stEv.eKind = BF_ACP_U_TEXT_CHUNK;
  bf_str_copy(stEv.acText, sizeof(stEv.acText), "speculative async chunk before dispatch");

  /* 1. Trigger real unsolicited async wake -> speculative turn=0 runner + async DB open in flight
   */
  ASSERT_EQ(bf_acp__async_on_unsolicited_ev(&g_stAcpMgr.astSlots[0], &stEv), DM_TRUE);
  pstRun = bf_acp__runner_find_by_slot(1u);
  ASSERT_TRUE(NULL != pstRun);
  ASSERT_EQ(pstRun->bIsImplicitAsync, DM_TRUE);
  ASSERT_EQ(pstRun->bPrecreateInFlight, DM_TRUE);
  ASSERT_EQ(pstRun->i64TurnID, 0);

  /* 2. Real human dispatch arrives BEFORE async DB open returns -> Layer 1 evicts turn=0 runner */
  memset(&stDisp, 0, sizeof(stDisp));
  stDisp.i64ConvID = 100;
  stDisp.i64BotID = 10;
  stDisp.i64TurnID = 9201;
  bf_str_copy(stDisp.acBotUID, sizeof(stDisp.acBotUID), "bot-10");
  bf_str_copy(stDisp.acConvUID, sizeof(stDisp.acConvUID), "conv-100");
  bf_str_copy(stDisp.acTurnUID, sizeof(stDisp.acTurnUID), "trn-9201");
  bf_str_copy(stDisp.acExecDeviceID, sizeof(stDisp.acExecDeviceID), "dev-local");
  bf_acp_on_chat_dispatch(&stDisp, NULL);
  ASSERT_EQ(dfx_has(pstDfx, "ACP_EVICT_SPEC_ASYNC", "new_turn=9201"), DM_TRUE);
  ASSERT_EQ(g_stAcpMgr.astSlots[0].bAsyncFenced, DM_TRUE);
  ASSERT_EQ(g_stAcpMgr.astSlots[0].bAsyncStreamActive, DM_FALSE);
  ASSERT_TRUE(NULL != find_runner_by_turn(9201));

  /* 3. Pump DB so stale bf_acp__async_on_turn_opened(DM_OK) fires -> aborts orphan DB turn safely
   */
  wait_bot10_orphan_turn_aborted(2000u);
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_turn WHERE bot_id=10 "
                           "AND status IN ('starting','streaming','running');",
                           NULL, 0u),
            0);
  ASSERT_TRUE(query_i64_sync("SELECT COUNT(1) FROM chat_turn WHERE bot_id=10 AND status='aborted';",
                             NULL, 0u) >= 1);
  ASSERT_TRUE(NULL != find_runner_by_turn(9201));

  /* 4. Real active turn (i64TurnID=9201 > 0) MUST still trigger BF-639 E-1 DM_BUSY rejection */
  memset(pstDfx, 0, sizeof(*pstDfx));
  stDisp.i64TurnID = 9203;
  bf_str_copy(stDisp.acTurnUID, sizeof(stDisp.acTurnUID), "trn-9203");
  bf_acp_on_chat_dispatch(&stDisp, NULL);
  ASSERT_EQ(dfx_has(pstDfx, "DISPATCH_REJECT_BUSY", "active_turn=9201"), DM_TRUE);
  ASSERT_TRUE(NULL != find_runner_by_turn(9201));
  ASSERT_TRUE(NULL == find_runner_by_turn(9203));

  /* 5. Stale DM_BUSY async_on_turn_opened path when DB already owns active turn 9204 */
  reset_bot10_test_slot(22u);
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_turn(id, turn_uid, proj_id, conv_id, bot_id, status, started_ms) "
      "VALUES(9204, 'trn-9204', 1, 100, 10, 'streaming', %lld);",
      (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  ASSERT_EQ(bf_acp__async_on_unsolicited_ev(&g_stAcpMgr.astSlots[0], &stEv), DM_TRUE);
  stDisp.i64TurnID = 9204;
  bf_str_copy(stDisp.acTurnUID, sizeof(stDisp.acTurnUID), "trn-9204");
  bf_acp_on_chat_dispatch(&stDisp, NULL);
  ASSERT_TRUE(NULL != find_runner_by_turn(9204));
  pump_ms(80u);
  ASSERT_TRUE(NULL != find_runner_by_turn(9204));

  reset_bot10_test_slot(23u);
  ASSERT_EQ(exec_sql_sync("DELETE FROM chat_turn WHERE bot_id=10;"), DM_OK);
  pump_ms(40u);
  g_stAcpMgr.stHooks.bDispatchToBiz = bOrigDispatch;
  printf("  [PASS] TC-BF690-06 speculative turn=0 eviction + stale DM_OK/DM_BUSY + BF-639 lock\n");
  return 0;
}

typedef struct rpc5910_wait
{
  int iPending;
  int iRc;
  char acJson[2048];
} rpc5910_wait_st;

static void on_rpc5910_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                            dm_io void *pvUser)
{
  rpc5910_wait_st *pstW = (rpc5910_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->acJson[0] = '\0';
  if ((NULL != pcJson) && (uLen > 0u))
  {
    size_t uCp = (uLen < (sizeof(pstW->acJson) - 1u)) ? uLen : (sizeof(pstW->acJson) - 1u);
    memcpy(pstW->acJson, pcJson, uCp);
    pstW->acJson[uCp] = '\0';
  }
  pstW->iPending = 0;
}

static int call_5910_mobile(dm_in const char *pcReqJson, dm_out rpc5910_wait_st *pstW)
{
  memset(pstW, 0, sizeof(*pstW));
  pstW->iPending = 1;
  if (DM_OK != bf_api_local_rpc_dispatch_async(DM_ROLE_MOBILE, 0u, BF_RPC_CHAT_MSG_SEND, pcReqJson,
                                               strlen(pcReqJson), on_rpc5910_done, pstW))
  {
    return DM_INVALID;
  }
  pump_until(&pstW->iPending, 2000u);
  return pstW->iRc;
}

/* V-T4-BE-11: T4-ISS-08 Mobile 5910 interrupt parity on local-busy & remote-busy cross-conv bot */
static int test_v_t4_be_11_mobile_interrupt_parity(dm_in const char *pcDir)
{
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_chat_msg_send_out_st stBotOut;
  bf_push_presence_set_st stStart = {.i64BotID = 10, .eState = BF_BOT_ST_STARTING};
  bf_push_presence_set_st stBusy = {.i64BotID = 10, .eState = BF_BOT_ST_STREAMING};
  bf_push_presence_set_st stIdle = {.i64BotID = 10, .eState = BF_BOT_ST_IDLE};
  rpc5910_wait_st stW;

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcDataDir = pcDir;
  stRpcOpt.pcLocalDeviceID = "dev-local";
  ASSERT_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);

  /* Case A: Local-busy cross-conv (bot 10 running conv=101; Mobile sends to conv=100) */
  bf_chat_mailbox_reset();
  ASSERT_EQ(exec_sql_sync("DELETE FROM chat_turn WHERE bot_id=10; DELETE FROM chat_msg WHERE "
                          "conv_id IN (100,101);"),
            DM_OK);
  memset(&g_stCap, 0, sizeof(g_stCap));
  ASSERT_EQ(send_msg_sync(101, "bot", 11, "local busy conv101", &stBotOut), DM_OK);
  ASSERT_TRUE(stBotOut.i64TurnID > 0);

  ASSERT_EQ(call_5910_mobile("{\"conv_id\":100,\"sender_type\":\"human\",\"body_text\":\"auto Q\","
                             "\"delivery_mode\":\"auto\"}",
                             &stW),
            DM_OK);
  ASSERT_TRUE(NULL != strstr(stW.acJson, "\"effective_queue_state\":\"QUEUED\""));
  ASSERT_TRUE(NULL != strstr(stW.acJson, "\"actual_delivery_mode\":\"queued\""));
  ASSERT_TRUE(NULL != strstr(stW.acJson, "\"can_withdraw\":true"));

  memset(&g_stCap, 0, sizeof(g_stCap));
  ASSERT_EQ(call_5910_mobile(
                "{\"conv_id\":100,\"sender_type\":\"human\",\"body_text\":\"local interrupt\","
                "\"delivery_mode\":\"interrupt\"}",
                &stW),
            DM_OK);
  ASSERT_EQ(g_stCap.u32InterruptCnt, 1u);
  ASSERT_TRUE(NULL != strstr(stW.acJson, "\"effective_queue_state\":\"DISPATCHED\""));
  ASSERT_TRUE(NULL != strstr(stW.acJson, "\"actual_delivery_mode\":\"interrupted\""));
  ASSERT_TRUE(NULL != strstr(stW.acJson, "\"can_withdraw\":false"));

  ASSERT_EQ(finish_turn_sync(stBotOut.i64TurnID, 101, 10, "aborted"), DM_OK);
  bf_chat_mailbox_reset();

  /* Case B: Remote-busy cross-conv (mailbox remote BUSY, 0 local chat_turn -> i64ActiveTurnID<=0)
   */
  ASSERT_EQ(exec_sql_sync("DELETE FROM chat_turn WHERE bot_id=10; DELETE FROM chat_msg WHERE "
                          "conv_id IN (100,101);"),
            DM_OK);
  ASSERT_EQ(push_presence_set(&stStart), DM_OK);
  ASSERT_EQ(push_presence_set(&stBusy), DM_OK);
  bf_chat_mailbox_mark_active(10, "bot-10", 0, "trn-remote", 101, "dev-remote");
  ASSERT_EQ(
      call_5910_mobile("{\"conv_id\":100,\"sender_type\":\"human\",\"body_text\":\"remote auto Q\","
                       "\"delivery_mode\":\"auto\"}",
                       &stW),
      DM_OK);
  ASSERT_TRUE(NULL != strstr(stW.acJson, "\"effective_queue_state\":\"QUEUED\""));
  ASSERT_TRUE(NULL != strstr(stW.acJson, "\"actual_delivery_mode\":\"queued\""));
  ASSERT_TRUE(NULL != strstr(stW.acJson, "\"can_withdraw\":true"));

  memset(&g_stCap, 0, sizeof(g_stCap));
  ASSERT_EQ(call_5910_mobile(
                "{\"conv_id\":100,\"sender_type\":\"human\",\"body_text\":\"remote interrupt\","
                "\"delivery_mode\":\"interrupt\"}",
                &stW),
            DM_OK);
  ASSERT_EQ(g_stCap.u32InterruptCnt, 1u);
  ASSERT_TRUE(NULL != strstr(stW.acJson, "\"effective_queue_state\":\"DISPATCHED\""));
  ASSERT_TRUE(NULL != strstr(stW.acJson, "\"actual_delivery_mode\":\"interrupted\""));
  ASSERT_TRUE(NULL != strstr(stW.acJson, "\"can_withdraw\":false"));

  ASSERT_EQ(push_presence_set(&stIdle), DM_OK);
  bf_chat_mailbox_reset();
  bf_api_local_rpc_fini();
  pump_ms(20u);
  printf(
      "  [PASS] V-T4-BE-11 Mobile 5910 interrupt parity (local-busy & remote-busy cross-conv)\n");
  return 0;
}

int main(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[576];
  char acOrigPath[1536];
  char acSeed[2048];
  bf_biz_workspace_hooks_st stWs;
  bf_biz_chat_hooks_st stHooks;
  bf_api_acp_hooks_st stAcp;
  dfx_cap_st stDfx;
  int64 i64Now = 0;
  size_t uLeaked = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  ASSERT_EQ(bf_test_db_fixture_make_dir("bf676", acDir, sizeof(acDir)), DM_OK);
  ASSERT_EQ(install_mock_codex_cli(acDir, acOrigPath, sizeof(acOrigPath)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/chat.db", acDir);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(
      bf_svc_sync_init(&(bf_svc_sync_opt_st){.pcLocalDeviceID = "dev-local", .u32DebounceMs = 50u}),
      DM_OK);
  memset(&stWs, 0, sizeof(stWs));
  stWs.pcLocalDeviceID = "dev-local";
  stWs.pcLocalOs = dm_os_platform_tag();
  stWs.pcBackupDir = acDir;
  bf_ws_wire_default_hooks(&stWs);
  ASSERT_EQ(bf_biz_workspace_init(&stWs), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcLocalDeviceID = "dev-local";
  bf_chat_wire_default_hooks(&stHooks);
  stHooks.pfOnDispatch = on_dispatch_spy;
  stHooks.pfCanSteer = on_can_steer_spy;
  stHooks.pfOnSteer = on_steer_spy;
  stHooks.pfOnInterruptAndSend = on_interrupt_spy;
  ASSERT_EQ(bf_biz_chat_init(&stHooks), DM_OK);
  memset(&stAcp, 0, sizeof(stAcp));
  stAcp.pcDataDir = acDir;
  ASSERT_EQ(bf_api_acp_init(&stAcp), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stDfx, 0, sizeof(stDfx));
  bf_dfx_log_set_sink(on_dfx_line, &stDfx);

  i64Now = bf_now_utc_ms();
  (void)snprintf(
      acSeed, sizeof(acSeed),
      "INSERT INTO chat_proj(id, proj_uid, name, created_ms, updated_ms) "
      "VALUES(1, 'proj-676', 'BF676Proj', %lld, %lld);"
      "INSERT INTO chat_bot(id, bot_uid, proj_id, name, exec_device_id, created_ms, updated_ms) "
      "VALUES(10, 'bot-10', 1, 'Core10', 'dev-local', %lld, %lld),"
      "(11, 'bot-11', 1, 'Peer11', 'dev-local', %lld, %lld);"
      "INSERT INTO chat_conv(id, conv_uid, proj_id, kind, title, created_ms, updated_ms) VALUES"
      "(100, 'conv-100', 1, 'dm_human', 'BossDM', %lld, %lld),"
      "(101, 'conv-101', 1, 'dm_bot', 'PeerDM', %lld, %lld),"
      "(102, 'conv-102', 1, 'dm_human', 'BossDM2', %lld, %lld),"
      "(200, 'conv-200', 1, 'named_group', 'Group200', %lld, %lld);"
      "INSERT INTO chat_conv_member(conv_id, bot_id, joined_ms) VALUES"
      "(100,10,%lld),(101,10,%lld),(101,11,%lld),(102,10,%lld),(200,10,%lld),(200,11,%lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSeed), DM_OK);
  bf_chat__cache_upsert(10, "bot-10", 1, "dev-local", 1, "codex");
  bf_chat__cache_upsert(11, "bot-11", 1, "dev-local", 1, "codex");

  ASSERT_EQ(test_bf676_tc01_preempt_reservation_cas_and_eviction(), 0);
  ASSERT_EQ(test_bf676_tc02_cancel_settled_race_and_fallback(&stDfx), 0);
  ASSERT_EQ(test_bf676_tc03_dm_atomic_queued_claim_and_group_isolation(), 0);
  ASSERT_EQ(test_bf676_tc04_cross_conv_dm_human_priority(), 0);
  ASSERT_EQ(test_bf690_tc05_cancel_settled_no_zombie_async_busy(&stDfx), 0);
  ASSERT_EQ(test_bf690_tc06_dispatch_evicts_speculative_async_turn0(&stDfx), 0);
  ASSERT_EQ(test_v_t4_be_11_mobile_interrupt_parity(acDir), 0);

  bf_dfx_log_set_sink(NULL, NULL);
  bf_api_acp_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  pump_ms(30u);
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  (void)dm_loop_close(dm_default_loop());
  restore_path_env(acOrigPath);
  (void)dm_fs_rm_rf(acDir);

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
    dm_mem_dump();
  ASSERT_EQ(uLeaked, 0u);
  printf("ALL BF-676/BF-690/T4-ISS-08 L1 TESTS PASSED (7/7 TCs, leaked=0B)\n");
  return 0;
}
