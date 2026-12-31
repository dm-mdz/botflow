/**
 ******************************************************************************
 * @file    test_bf648_real_queue_and_no_cross_preempt.c
 * @brief   BF-648 (orig BF-683) 废除跨窗自动硬掐断 + 真 DB delivery_mode="queue" +
 *          在线排队 vs 离线暂存线契约 + 非 done/手动停止排空 + 群聊多 Bot 隔离单测。
 *          TC-BF648-01..09 (100% PASS, 0B leak).
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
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

#define ASSERT_STR_EQ(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    if ((NULL == (a)) || (NULL == (b)) || (0 != strcmp((a), (b))))                                 \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s ('%s') != '%s'\n", __FILE__, __LINE__, #a,           \
                    (NULL != (a)) ? (a) : "(null)", (NULL != (b)) ? (b) : "(null)");               \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct bf648_spy
{
  bool_t bDevOnline, bCanSteer, bBotPaused;
  int iSteerRc;
  uint32 u32DispCnt, u32LastFedCnt, u32SteerCnt, u32InterruptCnt, u32FlushPartialCnt;
  uint32 u32MsgRequeuedCnt;
  int64 i64LastConvID, i64LastBotID, i64LastTurnID;
  int64 i64LastInterruptTurnID, i64LastInterruptBotID, i64LastInterruptConvID;
  int64 i64LastInterruptMsgID;
  bool_t bLastInterruptResumeOld;
  bool_t bSpyConsumeExactOnInterrupt;
  bool_t bLastInterruptExactConsumed;
  uint32 u32InterruptSawRequeuedCnt;
  char acLastPrompt[2048];
  char acLastMsgCreatedPush[1024];
  char acLastMsgDispatchedPush[1024];
  char acLastMsgRequeuedPush[1024];
} bf648_spy_st;

typedef struct dfx_cap
{
  uint32 u32Count;
  char aacLines[16][512];
} dfx_cap_st;

typedef struct wait_rc
{
  int iPending, iRc;
} wait_rc_st;

typedef struct wait_send
{
  int iPending, iRc;
  bf_chat_msg_send_out_st stOut;
} wait_send_st;

typedef struct wait_withdraw
{
  int iPending, iRc;
  bf_chat_withdraw_out_st stOut;
} wait_withdraw_st;

typedef struct wait_promote
{
  int iPending, iRc;
  bf_chat_promote_out_st stOut;
} wait_promote_st;

typedef struct wait_rpc
{
  int iPending, iRc;
  char acJson[1024];
} wait_rpc_st;

typedef struct sql_job
{
  int iPending, iRc;
  char acSql[2048];
  int64 i64Val;
} sql_job_st;

static bf648_spy_st g_stSpy;

static void pump_until(dm_in const int *piPending, dm_in uint32 u32MaxMs)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32MaxMs;
  while (((NULL == piPending) || (0 != *piPending)) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void pump_ms(dm_in uint32 u32Ms)
{
  pump_until(NULL, u32Ms);
}

static void on_dfx_line(dm_in dm_log_level_et eLevel, dm_in const char *pcLine, dm_io void *pvUser)
{
  dfx_cap_st *pstC = (dfx_cap_st *)pvUser;
  (void)eLevel;
  if ((NULL != pstC) && (NULL != pcLine) && (pstC->u32Count < 16u))
    bf_str_copy(pstC->aacLines[pstC->u32Count++], sizeof(pstC->aacLines[0]), pcLine);
}

static bool_t spy_dev_online(dm_in const char *pcDevID, dm_io void *pvUser)
{
  (void)pcDevID;
  (void)pvUser;
  return g_stSpy.bDevOnline;
}

static bool_t spy_bot_paused(dm_in int64 i64BotID, dm_out char *pcReason, dm_in size_t uReasonCap,
                             dm_io void *pvUser)
{
  (void)i64BotID;
  (void)pcReason;
  (void)uReasonCap;
  (void)pvUser;
  return g_stSpy.bBotPaused;
}

static bool_t spy_can_steer(dm_in int64 i64B, dm_in int64 i64C, dm_in const char *pcV,
                            dm_io void *pvU)
{
  (void)i64B;
  (void)i64C;
  (void)pcV;
  (void)pvU;
  return g_stSpy.bCanSteer;
}

static void spy_on_dispatch(dm_in const bf_chat_dispatch_out_st *pstOut, dm_io void *pvU)
{
  (void)pvU;
  if (NULL == pstOut)
    return;
  g_stSpy.u32DispCnt++;
  g_stSpy.i64LastConvID = pstOut->i64ConvID;
  g_stSpy.i64LastBotID = pstOut->i64BotID;
  g_stSpy.i64LastTurnID = pstOut->i64TurnID;
  g_stSpy.u32LastFedCnt = pstOut->u32FedCount;
  bf_str_copy(g_stSpy.acLastPrompt, sizeof(g_stSpy.acLastPrompt),
              (NULL != pstOut->pcMergedPrompt) ? pstOut->pcMergedPrompt : "");
}

static int spy_on_steer(dm_in const bf_chat_dispatch_out_st *pstD, dm_io void *pvU)
{
  (void)pstD;
  (void)pvU;
  g_stSpy.u32SteerCnt++;
  return g_stSpy.iSteerRc;
}

static int spy_on_interrupt(dm_in int64 i64T, dm_in int64 i64B, dm_in int64 i64C, dm_in int64 i64M,
                            dm_in bool_t bR, dm_io void *pvU)
{
  (void)pvU;
  g_stSpy.u32InterruptCnt++;
  g_stSpy.i64LastInterruptTurnID = i64T;
  g_stSpy.i64LastInterruptBotID = i64B;
  g_stSpy.i64LastInterruptConvID = i64C;
  g_stSpy.i64LastInterruptMsgID = i64M;
  g_stSpy.bLastInterruptResumeOld = bR;
  g_stSpy.u32InterruptSawRequeuedCnt = g_stSpy.u32MsgRequeuedCnt;
  if (DM_TRUE == g_stSpy.bSpyConsumeExactOnInterrupt)
  {
    g_stSpy.bLastInterruptExactConsumed = bf_chat_promote_consume_exact_single(i64B, i64C, i64M);
  }
  return DM_OK;
}

static void spy_on_flush_partial(dm_in int64 i64C, dm_in int64 i64B, dm_io void *pvU)
{
  (void)i64C;
  (void)i64B;
  (void)pvU;
  g_stSpy.u32FlushPartialCnt++;
}

static int spy_on_push(dm_in uint16 u16T, dm_in const char *pcK, dm_in const char *pcJson,
                       dm_in uint32 u32Len, dm_io void *pvU)
{
  (void)u16T;
  (void)pcK;
  (void)u32Len;
  (void)pvU;
  if ((NULL != pcJson) && (NULL != strstr(pcJson, "\"event\":\"msg_created\"")))
    bf_str_copy(g_stSpy.acLastMsgCreatedPush, sizeof(g_stSpy.acLastMsgCreatedPush), pcJson);
  if ((NULL != pcJson) && (NULL != strstr(pcJson, "\"event\":\"msg_dispatched\"")))
    bf_str_copy(g_stSpy.acLastMsgDispatchedPush, sizeof(g_stSpy.acLastMsgDispatchedPush), pcJson);
  if ((NULL != pcJson) && (NULL != strstr(pcJson, "\"event\":\"msg_requeued\"")))
  {
    g_stSpy.u32MsgRequeuedCnt++;
    bf_str_copy(g_stSpy.acLastMsgRequeuedPush, sizeof(g_stSpy.acLastMsgRequeuedPush), pcJson);
  }
  return DM_OK;
}

static void on_rc_done(dm_in int iRc, dm_io void *pvU)
{
  wait_rc_st *pstW = (wait_rc_st *)pvU;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

static void on_id_done(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid, dm_io void *pvU)
{
  (void)i64ID;
  (void)pcUid;
  on_rc_done(iRc, pvU);
}

static void on_send_done(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut,
                         dm_io void *pvU)
{
  wait_send_st *pstW = (wait_send_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
}

static void on_withdraw_done(dm_in int iRc, dm_in const bf_chat_withdraw_out_st *pstOut,
                             dm_io void *pvU)
{
  wait_withdraw_st *pstW = (wait_withdraw_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut.i64MsgID = pstOut->i64MsgID;
    pstW->stOut.i64ConvID = pstOut->i64ConvID;
    pstW->stOut.pcBodyText =
        (NULL != pstOut->pcBodyText) ? bf_chat__strdup(pstOut->pcBodyText) : NULL;
    pstW->stOut.pcAttachmentsJson =
        (NULL != pstOut->pcAttachmentsJson) ? bf_chat__strdup(pstOut->pcAttachmentsJson) : NULL;
  }
  pstW->iPending = 0;
}

static void on_rpc_done(dm_in int iRc, dm_in const char *pcResp, dm_in size_t uLen, dm_io void *pvU)
{
  wait_rpc_st *pstW = (wait_rpc_st *)pvU;
  (void)uLen;
  pstW->iRc = iRc;
  bf_str_copy(pstW->acJson, sizeof(pstW->acJson), (NULL != pcResp) ? pcResp : "");
  pstW->iPending = 0;
}

static void on_promote_done(dm_in int iRc, dm_in const bf_chat_promote_out_st *pstOut,
                            dm_io void *pvU)
{
  wait_promote_st *pstW = (wait_promote_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
}

static int promote_msg_sync(dm_in int64 i64ConvID, dm_in int64 i64MsgID,
                            dm_in const char *pcConvUid, dm_in const char *pcMsgUid,
                            dm_out bf_chat_promote_out_st *pstOut)
{
  wait_promote_st stW = {.iPending = 1};
  int iSub = bf_chat_msg_promote(i64ConvID, i64MsgID, pcConvUid, pcMsgUid, on_promote_done, &stW);
  if (DM_OK != iSub)
    return iSub;
  pump_until(&stW.iPending, 2000u);
  if (NULL != pstOut)
    *pstOut = stW.stOut;
  return stW.iRc;
}

static int db_exec_sql(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  return dm_db_exec(pstDb, ((sql_job_st *)pvU)->acSql);
}

static int db_query_i64(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->acSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
    pstJ->i64Val = dm_db_col_int64(pstS, 0);
  dm_db_finalize(pstS);
  return DM_OK;
}

static void on_sql_done(dm_in int iRc, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static int exec_sql_sync(dm_in const char *pcSql)
{
  sql_job_st stJ = {.iPending = 1};
  bf_str_copy(stJ.acSql, sizeof(stJ.acSql), pcSql);
  if (DM_OK != dm_db_submit(db_exec_sql, on_sql_done, &stJ))
    return DM_INVALID;
  pump_until(&stJ.iPending, 2000u);
  return stJ.iRc;
}

static int64 query_i64_sync(dm_in const char *pcSql)
{
  sql_job_st stJ = {.iPending = 1};
  bf_str_copy(stJ.acSql, sizeof(stJ.acSql), pcSql);
  if (DM_OK != dm_db_submit(db_query_i64, on_sql_done, &stJ))
    return -1;
  pump_until(&stJ.iPending, 2000u);
  return stJ.i64Val;
}

static int send_msg_ex(dm_in int64 i64ConvID, dm_in const char *pcSender, dm_in int64 i64SenderBot,
                       dm_in const char *pcBody, dm_in const char *pcClientMsgID,
                       dm_in bf_chat_delivery_mode_en eMode, dm_out bf_chat_msg_send_out_st *pstOut)
{
  bf_chat_msg_send_in_st stIn = {.i64ConvID = i64ConvID,
                                 .pcSenderType = pcSender,
                                 .i64SenderBotID = i64SenderBot,
                                 .pcBodyText = pcBody,
                                 .pcClientMsgID = pcClientMsgID,
                                 .eDeliveryMode = eMode};
  wait_send_st stW = {.iPending = 1};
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
  wait_rc_st stW = {.iPending = 1, .iRc = 0};
  if (DM_OK != bf_chat_turn_finish(i64TurnID, i64ConvID, i64BotID,
                                   (0 == strcmp(pcStatus, "done")) ? "ok" : "", "{}", pcStatus,
                                   on_id_done, &stW))
    return DM_INVALID;
  pump_until(&stW.iPending, 2000u);
  return stW.iRc;
}

static int cancel_turn_sync(dm_in int64 i64TurnID, dm_in int64 i64BotID)
{
  wait_rc_st stW = {.iPending = 1, .iRc = 0};
  if (DM_OK != bf_chat_turn_cancel(i64TurnID, i64BotID, on_rc_done, &stW))
    return DM_INVALID;
  pump_until(&stW.iPending, 2000u);
  return stW.iRc;
}

static int reset_runtime_tables(void)
{
  bf_chat_mailbox_reset();
  bf_chat__cache_set_active_turn(10, 0, 0);
  bf_chat__cache_set_active_turn(11, 0, 0);
  ASSERT_EQ(exec_sql_sync("DELETE FROM chat_unread_pending;DELETE FROM chat_msg;"
                          "DELETE FROM chat_turn;UPDATE chat_conv SET dissolved=0, last_seq=0;"),
            DM_OK);
  memset(&g_stSpy, 0, sizeof(g_stSpy));
  g_stSpy.bDevOnline = DM_TRUE;
  g_stSpy.bCanSteer = DM_TRUE;
  return 0;
}

static int tc_bf648_01_cross_conv_no_preempt_and_drain(void)
{
  bf_chat_msg_send_out_st stA, stB;
  ASSERT_EQ(reset_runtime_tables(), 0);
  ASSERT_EQ(send_msg_ex(101, "bot", 11, "conv101 work", NULL, BF_DELIVERY_AUTO, &stA), DM_OK);
  ASSERT_TRUE(stA.i64TurnID > 0);
  g_stSpy.u32DispCnt = 0u;
  g_stSpy.u32InterruptCnt = 0u;

  ASSERT_EQ(send_msg_ex(100, "human", 0, "boss cross conv msg", NULL, BF_DELIVERY_AUTO, &stB),
            DM_OK);
  ASSERT_EQ(g_stSpy.u32InterruptCnt, 0u);
  ASSERT_EQ(stB.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(stB.bExecDeviceOffline, DM_FALSE);
  ASSERT_STR_EQ(stB.acActualDeliveryMode, "queued");
  ASSERT_EQ(stB.i64TurnID, 0);

  ASSERT_EQ(finish_turn_sync(stA.i64TurnID, 101, 10, "done"), DM_OK);
  pump_ms(80u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.i64LastConvID, 100);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastPrompt, "boss cross conv msg"));
  ASSERT_EQ(finish_turn_sync(g_stSpy.i64LastTurnID, 100, 10, "done"), DM_OK);
  printf(
      "  [PASS] TC-BF648-01 cross-conv auto -> 0 preempt, QUEUED, drains after natural finish\n");
  return 0;
}

static int tc_bf648_02_03_same_conv_queue_vs_steer(void)
{
  bf_chat_msg_send_out_st st1, stQ, stS;
  ASSERT_EQ(reset_runtime_tables(), 0);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "turn1", NULL, BF_DELIVERY_AUTO, &st1), DM_OK);
  ASSERT_TRUE(st1.i64TurnID > 0);
  g_stSpy.u32DispCnt = 0u;
  g_stSpy.u32SteerCnt = 0u;
  g_stSpy.u32FlushPartialCnt = 0u;

  ASSERT_EQ(send_msg_ex(100, "human", 0, "explicit queue msg", NULL, BF_DELIVERY_QUEUE, &stQ),
            DM_OK);
  ASSERT_EQ(g_stSpy.u32FlushPartialCnt, 0u);
  ASSERT_EQ(g_stSpy.u32SteerCnt, 0u);
  ASSERT_EQ(stQ.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(stQ.bExecDeviceOffline, DM_FALSE);
  ASSERT_STR_EQ(stQ.acActualDeliveryMode, "queued");
  ASSERT_EQ(finish_turn_sync(st1.i64TurnID, 100, 10, "done"), DM_OK);
  pump_ms(80u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastPrompt, "explicit queue msg"));

  g_stSpy.u32SteerCnt = 0u;
  ASSERT_EQ(send_msg_ex(100, "human", 0, "steer now", NULL, BF_DELIVERY_STEER, &stS), DM_OK);
  ASSERT_EQ(g_stSpy.u32SteerCnt, 1u);
  ASSERT_EQ(stS.eQueueState, BF_QSTATE_DISPATCHED);
  ASSERT_STR_EQ(stS.acActualDeliveryMode, "steered");
  ASSERT_EQ(finish_turn_sync(g_stSpy.i64LastTurnID, 100, 10, "done"), DM_OK);
  printf("  [PASS] TC-BF648-02/03 same-conv explicit queue (0 flush/steer) vs native steer\n");
  return 0;
}

static int tc_bf648_04_withdraw_and_dedup_withdrawn(void)
{
  bf_chat_msg_send_out_st st1, stQ, stDedup;
  wait_withdraw_st stW, stW2;
  ASSERT_EQ(reset_runtime_tables(), 0);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "turn1", NULL, BF_DELIVERY_AUTO, &st1), DM_OK);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "withdraw me body", "cid-wd-04", BF_DELIVERY_QUEUE, &stQ),
            DM_OK);
  ASSERT_EQ(stQ.eQueueState, BF_QSTATE_QUEUED);

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_withdraw(100, stQ.i64MsgID, on_withdraw_done, &stW), DM_OK);
  pump_until(&stW.iPending, 2000u);
  ASSERT_EQ(stW.iRc, DM_OK);
  ASSERT_STR_EQ(stW.stOut.pcBodyText, "withdraw me body");
  ASSERT_STR_EQ(stW.stOut.pcAttachmentsJson, "[]");
  dm_free_tag(stW.stOut.pcBodyText);
  dm_free_tag(stW.stOut.pcAttachmentsJson);

  ASSERT_EQ(
      send_msg_ex(100, "human", 0, "withdraw me body", "cid-wd-04", BF_DELIVERY_QUEUE, &stDedup),
      DM_OK);
  ASSERT_EQ(stDedup.bDedupHit, DM_TRUE);
  ASSERT_EQ(stDedup.eQueueState, BF_QSTATE_WITHDRAWN);
  ASSERT_STR_EQ(stDedup.acActualDeliveryMode, "withdrawn");

  memset(&stW2, 0, sizeof(stW2));
  stW2.iPending = 1;
  ASSERT_EQ(bf_chat_msg_withdraw(100, st1.i64MsgID, on_withdraw_done, &stW2), DM_OK);
  pump_until(&stW2.iPending, 2000u);
  ASSERT_EQ(stW2.iRc, BF_CHAT_E_ALREADY_DISPATCHED);
  ASSERT_EQ(finish_turn_sync(st1.i64TurnID, 100, 10, "done"), DM_OK);
  printf("  [PASS] TC-BF648-04 5921 withdraw CAS + dedup WITHDRAWN + post-claim -207011\n");
  return 0;
}

static int tc_bf648_05_priority_drain_order(void)
{
  bf_chat_msg_send_out_st stAct, stGrpHum, stDmHum;
  int64 i64Now = bf_now_utc_ms();
  char acSql[512];

  ASSERT_EQ(reset_runtime_tables(), 0);
  ASSERT_EQ(send_msg_ex(101, "bot", 11, "active dm_bot", NULL, BF_DELIVERY_AUTO, &stAct), DM_OK);
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_msg(id, msg_uid, conv_id, conv_seq, sender_type, sender_bot_id, body_text, "
      "queue_state, status, created_ms, updated_ms) "
      "VALUES(8101,'m-8101',101,50,'bot',11,'EARLIER_DM_BOT_Q','QUEUED','done',%lld,%lld),"
      "(8102,'m-8102',101,51,'bot',11,'UNREAD_WAKE_ITEM','SENT','done',%lld,%lld);"
      "INSERT INTO chat_unread_pending(conv_id, bot_id, msg_id, conv_seq, want_wake, "
      "consumed_turn_id, created_ms) VALUES(101, 10, 8102, 51, 2, 0, %lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  ASSERT_EQ(
      send_msg_ex(200, "human", 0, "@Core10 GROUP_HUMAN_Q", NULL, BF_DELIVERY_AUTO, &stGrpHum),
      DM_OK);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "DM_HUMAN_Q", NULL, BF_DELIVERY_AUTO, &stDmHum), DM_OK);

  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(finish_turn_sync(stAct.i64TurnID, 101, 10, "done"), DM_OK);
  pump_ms(80u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.i64LastConvID, 100);

  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(finish_turn_sync(g_stSpy.i64LastTurnID, 100, 10, "done"), DM_OK);
  pump_ms(80u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.i64LastConvID, 200);

  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(finish_turn_sync(g_stSpy.i64LastTurnID, 200, 10, "done"), DM_OK);
  pump_ms(80u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.i64LastConvID, 101);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastPrompt, "EARLIER_DM_BOT_Q"));

  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(finish_turn_sync(g_stSpy.i64LastTurnID, 101, 10, "done"), DM_OK);
  pump_ms(80u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.i64LastConvID, 101);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastPrompt, "UNREAD_WAKE_ITEM"));
  ASSERT_EQ(finish_turn_sync(g_stSpy.i64LastTurnID, 101, 10, "done"), DM_OK);
  printf("  [PASS] TC-BF648-05 priority drain: dm_human > group_human > dm_bot > unread_pending\n");
  return 0;
}

static int tc_bf648_06_rpc_5910_and_ws_push_and_dedup_offline(void)
{
  bf_chat_msg_send_out_st stAct, stDedup;
  wait_rpc_st stRpc;
  const char *pcReqOn =
      "{\"conv_id\":100,\"text\":\"rpc online queue\",\"client_msg_id\":\"cid-rpc-06-on\","
      "\"delivery_mode\":\"queue\"}";
  const char *pcReqOff =
      "{\"conv_id\":100,\"text\":\"rpc offline queue\",\"client_msg_id\":\"cid-rpc-06-off\","
      "\"delivery_mode\":\"auto\"}";

  ASSERT_EQ(reset_runtime_tables(), 0);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "busy base", NULL, BF_DELIVERY_AUTO, &stAct), DM_OK);

  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  g_stSpy.acLastMsgCreatedPush[0] = '\0';
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_SEND, pcReqOn,
                                            strlen(pcReqOn), on_rpc_done, &stRpc),
            DM_OK);
  pump_until(&stRpc.iPending, 2000u);
  ASSERT_EQ(stRpc.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stRpc.acJson, "\"queue_state\":\"QUEUED\""));
  ASSERT_TRUE(NULL != strstr(stRpc.acJson, "\"exec_device_offline\":false"));
  ASSERT_TRUE(NULL != strstr(stRpc.acJson, "\"actual_delivery_mode\":\"queued\""));
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgCreatedPush, "\"queue_state\":\"QUEUED\""));
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgCreatedPush, "\"exec_device_offline\":false"));
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgCreatedPush, "\"actual_delivery_mode\":\"queued\""));

  g_stSpy.bDevOnline = DM_FALSE;
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_SEND, pcReqOff,
                                            strlen(pcReqOff), on_rpc_done, &stRpc),
            DM_OK);
  pump_until(&stRpc.iPending, 2000u);
  ASSERT_EQ(stRpc.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stRpc.acJson, "\"queue_state\":\"QUEUED\""));
  ASSERT_TRUE(NULL != strstr(stRpc.acJson, "\"exec_device_offline\":true"));
  ASSERT_TRUE(NULL != strstr(stRpc.acJson, "\"actual_delivery_mode\":\"queued\""));

  ASSERT_EQ(exec_sql_sync("UPDATE chat_conv SET dissolved=1 WHERE id=100;"), DM_OK);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "rpc offline queue", "cid-rpc-06-off", BF_DELIVERY_AUTO,
                        &stDedup),
            DM_OK);
  ASSERT_EQ(stDedup.bDedupHit, DM_TRUE);
  ASSERT_EQ(stDedup.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(stDedup.bExecDeviceOffline, DM_TRUE);
  g_stSpy.bDevOnline = DM_TRUE;
  ASSERT_EQ(send_msg_ex(100, "human", 0, "rpc online queue", "cid-rpc-06-on", BF_DELIVERY_QUEUE,
                        &stDedup),
            DM_OK);
  ASSERT_EQ(stDedup.bDedupHit, DM_TRUE);
  ASSERT_EQ(stDedup.bExecDeviceOffline, DM_FALSE);
  ASSERT_EQ(exec_sql_sync("UPDATE chat_conv SET dissolved=0 WHERE id=100;"), DM_OK);
  ASSERT_EQ(finish_turn_sync(stAct.i64TurnID, 100, 10, "done"), DM_OK);
  pump_ms(60u);
  printf("  [PASS] TC-BF648-06 RPC 5910 + WS push + dissolved-conv dedup offline resolution\n");
  return 0;
}

static int tc_bf648_07_idle_queue_race_and_queue_full_dfx(dm_io dfx_cap_st *pstDfx)
{
  bf_chat_msg_send_out_st stImm, stFull;
  uint32 u32I = 0u;
  bool_t bSawFull = DM_FALSE;
  int iRc = DM_OK;

  ASSERT_EQ(reset_runtime_tables(), 0);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "idle queue race", NULL, BF_DELIVERY_QUEUE, &stImm),
            DM_OK);
  ASSERT_EQ(stImm.eQueueState, BF_QSTATE_DISPATCHED);
  ASSERT_STR_EQ(stImm.acActualDeliveryMode, "immediate");
  ASSERT_TRUE(stImm.i64TurnID > 0);

  for (u32I = 0u; u32I < 3u; u32I++)
    ASSERT_EQ(send_msg_ex(100, "human", 0, "fill item", NULL, BF_DELIVERY_QUEUE, &stFull), DM_OK);
  memset(pstDfx, 0, sizeof(*pstDfx));
  iRc = send_msg_ex(100, "human", 0, "SECRET_BODY_MUST_NOT_LEAK_648", NULL, BF_DELIVERY_QUEUE,
                    &stFull);
  ASSERT_EQ(iRc, BF_CHAT_E_QUEUE_FULL);
  for (u32I = 0u; u32I < pstDfx->u32Count; u32I++)
  {
    ASSERT_TRUE(NULL == strstr(pstDfx->aacLines[u32I], "SECRET_BODY_MUST_NOT_LEAK_648"));
    if ((NULL != strstr(pstDfx->aacLines[u32I], "CHAT_QUEUE_FULL")) &&
        (NULL != strstr(pstDfx->aacLines[u32I], "conv_id=100")))
      bSawFull = DM_TRUE;
  }
  ASSERT_EQ(bSawFull, DM_TRUE);
  ASSERT_EQ(finish_turn_sync(stImm.i64TurnID, 100, 10, "done"), DM_OK);
  pump_ms(60u);
  printf("  [PASS] TC-BF648-07 idle queue race immediate + CHAT_QUEUE_FULL DFX RL (0 PII leak)\n");
  return 0;
}

static int tc_bf648_08_non_done_and_cancel_drain_cross_conv(void)
{
  bf_chat_msg_send_out_st stA, stSameQ, stCrossQ;

  /* BF-845 F2 + BF-1162: status="error" locks out same-conv QUEUED and cross-conv non-dm_human
   * (dm_bot 101), while cross-conv dm_human (100) drains via error_dm_human_drain */
  ASSERT_EQ(reset_runtime_tables(), 0);
  ASSERT_EQ(send_msg_ex(200, "human", 0, "@Core10 convA err lockout", NULL, BF_DELIVERY_AUTO, &stA),
            DM_OK);
  ASSERT_EQ(
      send_msg_ex(200, "human", 0, "@Core10 same conv stay Q", NULL, BF_DELIVERY_QUEUE, &stSameQ),
      DM_OK);
  ASSERT_EQ(send_msg_ex(101, "bot", 11, "dm_bot stay Q on err", NULL, BF_DELIVERY_QUEUE, &stCrossQ),
            DM_OK);
  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(finish_turn_sync(stA.i64TurnID, 200, 10, "error"), DM_OK);
  pump_ms(80u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 0u);
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_msg WHERE conv_id=200 AND "
                           "queue_state='QUEUED';"),
            1);
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_unread_pending WHERE conv_id=101 AND "
                           "bot_id=10 AND consumed_turn_id=0;"),
            1);

  /* Cross-conv dm_human (100) DOES drain on non-dm_human error while same-conv (200) stays QUEUED
   */
  ASSERT_EQ(reset_runtime_tables(), 0);
  ASSERT_EQ(send_msg_ex(200, "human", 0, "@Core10 convA err run", NULL, BF_DELIVERY_AUTO, &stA),
            DM_OK);
  ASSERT_EQ(
      send_msg_ex(200, "human", 0, "@Core10 same conv stay Q", NULL, BF_DELIVERY_QUEUE, &stSameQ),
      DM_OK);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "cross dm_human drain on err", NULL, BF_DELIVERY_AUTO,
                        &stCrossQ),
            DM_OK);
  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(finish_turn_sync(stA.i64TurnID, 200, 10, "error"), DM_OK);
  pump_ms(80u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.i64LastConvID, 100);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastPrompt, "cross dm_human drain on err"));
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_msg WHERE conv_id=200 AND "
                           "queue_state='QUEUED';"),
            1);
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_msg WHERE conv_id=100 AND "
                           "queue_state='QUEUED';"),
            0);

  /* status="aborted": drains cross-conv while keeping same-conv QUEUED */
  ASSERT_EQ(reset_runtime_tables(), 0);
  ASSERT_EQ(send_msg_ex(200, "human", 0, "@Core10 convA abort run", NULL, BF_DELIVERY_AUTO, &stA),
            DM_OK);
  ASSERT_EQ(send_msg_ex(200, "human", 0, "@Core10 same conv stay Q abort", NULL, BF_DELIVERY_QUEUE,
                        &stSameQ),
            DM_OK);
  ASSERT_EQ(
      send_msg_ex(100, "human", 0, "cross conv drain on abort", NULL, BF_DELIVERY_AUTO, &stCrossQ),
      DM_OK);
  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(finish_turn_sync(stA.i64TurnID, 200, 10, "aborted"), DM_OK);
  pump_ms(80u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.i64LastConvID, 100);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastPrompt, "cross conv drain on abort"));
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_msg WHERE conv_id=200 AND "
                           "queue_state='QUEUED';"),
            1);

  /* cancel_turn_sync (status="cancelled"): drains cross-conv while keeping same-conv QUEUED */
  ASSERT_EQ(reset_runtime_tables(), 0);
  ASSERT_EQ(send_msg_ex(200, "human", 0, "@Core10 convA stop run", NULL, BF_DELIVERY_AUTO, &stA),
            DM_OK);
  ASSERT_EQ(
      send_msg_ex(200, "human", 0, "@Core10 same conv stay Q2", NULL, BF_DELIVERY_QUEUE, &stSameQ),
      DM_OK);
  ASSERT_EQ(
      send_msg_ex(100, "human", 0, "cross conv drain on stop", NULL, BF_DELIVERY_AUTO, &stCrossQ),
      DM_OK);
  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(cancel_turn_sync(stA.i64TurnID, 10), DM_OK);
  pump_ms(80u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.i64LastConvID, 100);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastPrompt, "cross conv drain on stop"));
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_msg WHERE conv_id=200 AND "
                           "queue_state='QUEUED';"),
            1);
  printf("  [PASS] TC-BF648-08 error lockout (0 drain) + aborted/Stop(5380) drain cross-conv\n");
  return 0;
}

static int tc_bf648_09_named_group_multibot_no_hol_or_theft(void)
{
  bf_chat_msg_send_out_st stAct10, stAct11, stQ10, stQ11;

  ASSERT_EQ(reset_runtime_tables(), 0);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "bot10 busy", NULL, BF_DELIVERY_AUTO, &stAct10), DM_OK);
  ASSERT_EQ(send_msg_ex(102, "human", 0, "bot11 busy", NULL, BF_DELIVERY_AUTO, &stAct11), DM_OK);
  ASSERT_EQ(send_msg_ex(200, "human", 0, "@Core10 task1", NULL, BF_DELIVERY_AUTO, &stQ10), DM_OK);
  ASSERT_EQ(send_msg_ex(200, "human", 0, "@Peer11 task2", NULL, BF_DELIVERY_AUTO, &stQ11), DM_OK);
  ASSERT_EQ(stQ10.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(stQ11.eQueueState, BF_QSTATE_QUEUED);

  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(finish_turn_sync(stAct11.i64TurnID, 102, 11, "done"), DM_OK);
  pump_ms(80u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.i64LastBotID, 11);
  ASSERT_EQ(g_stSpy.i64LastConvID, 200);
  ASSERT_EQ(g_stSpy.u32LastFedCnt, 1u);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastPrompt, "@Peer11 task2"));
  ASSERT_TRUE(NULL == strstr(g_stSpy.acLastPrompt, "@Core10 task1"));
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_msg WHERE conv_id=200 AND "
                           "queue_state='QUEUED';"),
            1);
  ASSERT_EQ(finish_turn_sync(stAct10.i64TurnID, 100, 10, "done"), DM_OK);
  pump_ms(80u);
  ASSERT_EQ(g_stSpy.i64LastBotID, 10);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastPrompt, "@Core10 task1"));

  ASSERT_EQ(reset_runtime_tables(), 0);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "bot10 busy B", NULL, BF_DELIVERY_AUTO, &stAct10), DM_OK);
  ASSERT_EQ(send_msg_ex(102, "human", 0, "bot11 busy B", NULL, BF_DELIVERY_AUTO, &stAct11), DM_OK);
  ASSERT_EQ(send_msg_ex(200, "human", 0, "@Core10 task1B", NULL, BF_DELIVERY_AUTO, &stQ10), DM_OK);
  ASSERT_EQ(send_msg_ex(200, "human", 0, "@Peer11 task2B", NULL, BF_DELIVERY_AUTO, &stQ11), DM_OK);

  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(finish_turn_sync(stAct10.i64TurnID, 100, 10, "done"), DM_OK);
  pump_ms(80u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.i64LastBotID, 10);
  ASSERT_EQ(g_stSpy.u32LastFedCnt, 1u);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastPrompt, "@Core10 task1B"));
  ASSERT_TRUE(NULL == strstr(g_stSpy.acLastPrompt, "@Peer11 task2B"));
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_msg WHERE conv_id=200 AND "
                           "queue_state='QUEUED';"),
            1);
  ASSERT_EQ(finish_turn_sync(stAct11.i64TurnID, 102, 11, "done"), DM_OK);
  pump_ms(80u);
  ASSERT_EQ(g_stSpy.i64LastBotID, 11);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastPrompt, "@Peer11 task2B"));
  printf("  [PASS] TC-BF648-09 named_group multi-bot isolation (0 head-blocking, 0 theft)\n");
  return 0;
}

static int tc_bf648_10_default_offline_hook_cluster_wiring(void)
{
  bf_biz_chat_hooks_st stProd;
  bf_biz_cluster_opt_st stClOpt;
  bf_cluster_node_st stNodeOn;
  bf_cluster_node_st stNodeOff;
  bf_chat_dev_online_fn pfOldHook = NULL;
  bf_chat_msg_send_out_st stOut;

  memset(&stProd, 0, sizeof(stProd));
  bf_chat_wire_default_hooks(&stProd);
  ASSERT_TRUE(NULL != stProd.pfIsDeviceOnline);
  ASSERT_TRUE(bf_chat__hook_is_device_online == stProd.pfIsDeviceOnline);

  /* Cluster uninitialized -> safe fallback DM_TRUE */
  ASSERT_EQ(stProd.pfIsDeviceOnline(NULL, NULL), DM_TRUE);
  ASSERT_EQ(stProd.pfIsDeviceOnline("", NULL), DM_TRUE);
  ASSERT_EQ(stProd.pfIsDeviceOnline("local", NULL), DM_TRUE);
  ASSERT_EQ(stProd.pfIsDeviceOnline("dev-local", NULL), DM_TRUE);
  ASSERT_EQ(stProd.pfIsDeviceOnline("dev-remote-uninit", NULL), DM_TRUE);

  /* Initialize real cluster + register 1 online & 1 offline remote node */
  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev-local";
  stClOpt.pcLocalName = "LocalWin";
  stClOpt.pcLocalOs = "windows";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stNodeOn, 0, sizeof(stNodeOn));
  bf_str_copy(stNodeOn.acDeviceID, sizeof(stNodeOn.acDeviceID), "dev-mac-on");
  bf_str_copy(stNodeOn.acName, sizeof(stNodeOn.acName), "MacOn");
  bf_str_copy(stNodeOn.acOs, sizeof(stNodeOn.acOs), "macos");
  bf_str_copy(stNodeOn.acFormFactor, sizeof(stNodeOn.acFormFactor), "desktop");
  stNodeOn.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stNodeOn.bOnline = DM_TRUE;
  ASSERT_EQ(bf_cluster_node_upsert(&stNodeOn), DM_OK);

  memset(&stNodeOff, 0, sizeof(stNodeOff));
  bf_str_copy(stNodeOff.acDeviceID, sizeof(stNodeOff.acDeviceID), "dev-mac-off");
  bf_str_copy(stNodeOff.acName, sizeof(stNodeOff.acName), "MacOff");
  bf_str_copy(stNodeOff.acOs, sizeof(stNodeOff.acOs), "macos");
  bf_str_copy(stNodeOff.acFormFactor, sizeof(stNodeOff.acFormFactor), "desktop");
  stNodeOff.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stNodeOff.bOnline = DM_FALSE;
  ASSERT_EQ(bf_cluster_node_upsert(&stNodeOff), DM_OK);
  pump_ms(40u);

  ASSERT_EQ(stProd.pfIsDeviceOnline(NULL, NULL), DM_TRUE);
  ASSERT_EQ(stProd.pfIsDeviceOnline("", NULL), DM_TRUE);
  ASSERT_EQ(stProd.pfIsDeviceOnline("local", NULL), DM_TRUE);
  ASSERT_EQ(stProd.pfIsDeviceOnline("dev-local", NULL), DM_TRUE);
  ASSERT_EQ(stProd.pfIsDeviceOnline("dev-mac-on", NULL), DM_TRUE);
  ASSERT_EQ(stProd.pfIsDeviceOnline("dev-mac-off", NULL), DM_FALSE);
  ASSERT_EQ(stProd.pfIsDeviceOnline("dev-unknown-ghost", NULL), DM_FALSE);

  /* End-to-end send via real production hook (not test spy) */
  ASSERT_EQ(reset_runtime_tables(), 0);
  pfOldHook = g_stBfChatMgr.stHooks.pfIsDeviceOnline;
  g_stBfChatMgr.stHooks.pfIsDeviceOnline = stProd.pfIsDeviceOnline;

  /* 1) Offline remote node -> QUEUED + exec_device_offline=true */
  ASSERT_EQ(exec_sql_sync("UPDATE chat_bot SET exec_device_id='dev-mac-off' WHERE id=10;"), DM_OK);
  bf_chat__cache_upsert(10, "bot-10", 1, "dev-mac-off", 2, "codex");
  ASSERT_EQ(send_msg_ex(100, "human", 0, "offline prod hook", NULL, BF_DELIVERY_AUTO, &stOut),
            DM_OK);
  ASSERT_EQ(stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(stOut.bExecDeviceOffline, DM_TRUE);

  /* 2) Unknown remote device while cluster active -> QUEUED + exec_device_offline=true */
  ASSERT_EQ(exec_sql_sync("UPDATE chat_bot SET exec_device_id='dev-unknown-ghost' WHERE id=10;"),
            DM_OK);
  bf_chat__cache_upsert(10, "bot-10", 1, "dev-unknown-ghost", 3, "codex");
  ASSERT_EQ(send_msg_ex(100, "human", 0, "unknown remote hook", NULL, BF_DELIVERY_AUTO, &stOut),
            DM_OK);
  ASSERT_EQ(stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(stOut.bExecDeviceOffline, DM_TRUE);

  /* 3) Online remote node -> online (exec_device_offline=false) */
  ASSERT_EQ(reset_runtime_tables(), 0);
  ASSERT_EQ(exec_sql_sync("UPDATE chat_bot SET exec_device_id='dev-mac-on' WHERE id=10;"), DM_OK);
  bf_chat__cache_upsert(10, "bot-10", 1, "dev-mac-on", 4, "codex");
  ASSERT_EQ(send_msg_ex(100, "human", 0, "online remote hook", NULL, BF_DELIVERY_AUTO, &stOut),
            DM_OK);
  ASSERT_EQ(stOut.bExecDeviceOffline, DM_FALSE);
  ASSERT_EQ(stOut.eQueueState, BF_QSTATE_DISPATCHED);
  ASSERT_EQ(finish_turn_sync(stOut.i64TurnID, 100, 10, "done"), DM_OK);

  /* 4) Local device -> online (exec_device_offline=false) */
  ASSERT_EQ(exec_sql_sync("UPDATE chat_bot SET exec_device_id='dev-local' WHERE id=10;"), DM_OK);
  bf_chat__cache_upsert(10, "bot-10", 1, "dev-local", 5, "codex");
  ASSERT_EQ(send_msg_ex(100, "human", 0, "local dev hook", NULL, BF_DELIVERY_AUTO, &stOut), DM_OK);
  ASSERT_EQ(stOut.bExecDeviceOffline, DM_FALSE);
  ASSERT_EQ(stOut.eQueueState, BF_QSTATE_DISPATCHED);
  ASSERT_EQ(finish_turn_sync(stOut.i64TurnID, 100, 10, "done"), DM_OK);

  g_stBfChatMgr.stHooks.pfIsDeviceOnline = pfOldHook;
  pump_ms(40u);
  bf_biz_cluster_fini();
  pump_ms(30u);
  printf("  [PASS] TC-BF648-10 prod pfIsDeviceOnline hook wired via bf_chat_wire_default_hooks\n");
  return 0;
}

static int tc_bf674_01_04_cross_conv_interrupt_and_guards(void)
{
  bf_chat_msg_send_out_st stAct, stOut;
  wait_rpc_st stRpc;
  const char *pcReqInt =
      "{\"conv_id\":100,\"text\":\"boss explicit interrupt\",\"delivery_mode\":\"interrupt\"}";

  /* TC-BF674-01: cross-conv human delivery_mode="interrupt" via RPC 5910 */
  ASSERT_EQ(reset_runtime_tables(), 0);
  ASSERT_EQ(send_msg_ex(101, "bot", 11, "conv101 busy", NULL, BF_DELIVERY_AUTO, &stAct), DM_OK);
  ASSERT_TRUE(stAct.i64TurnID > 0);
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_SEND, pcReqInt,
                                            strlen(pcReqInt), on_rpc_done, &stRpc),
            DM_OK);
  pump_until(&stRpc.iPending, 2000u);
  ASSERT_EQ(stRpc.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stRpc.acJson, "\"actual_delivery_mode\":\"interrupted\""));
  ASSERT_TRUE(NULL != strstr(stRpc.acJson, "\"effective_queue_state\":\"DISPATCHED\""));
  ASSERT_TRUE(NULL != strstr(stRpc.acJson, "\"queue_state\":\"DISPATCHED\""));
  ASSERT_TRUE(NULL != strstr(stRpc.acJson, "\"can_withdraw\":false"));
  ASSERT_TRUE(NULL != strstr(stRpc.acJson, "\"can_promote\":false"));
  ASSERT_EQ(g_stSpy.u32InterruptCnt, 1u);
  ASSERT_EQ(g_stSpy.i64LastInterruptTurnID, stAct.i64TurnID);
  ASSERT_EQ(g_stSpy.i64LastInterruptConvID, 100);
  ASSERT_EQ(g_stSpy.bLastInterruptResumeOld, DM_TRUE);
  bf_chat_mailbox_clear_preempt(10, 100);
  ASSERT_EQ(finish_turn_sync(stAct.i64TurnID, 101, 10, "done"), DM_OK);
  pump_ms(60u);
  if (g_stSpy.i64LastTurnID > 0)
    (void)finish_turn_sync(g_stSpy.i64LastTurnID, g_stSpy.i64LastConvID, 10, "done");

  /* TC-BF674-02: cross-conv human queue/auto/steer still preserve natural wait */
  ASSERT_EQ(reset_runtime_tables(), 0);
  ASSERT_EQ(send_msg_ex(101, "bot", 11, "conv101 busy2", NULL, BF_DELIVERY_AUTO, &stAct), DM_OK);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "cross queue", NULL, BF_DELIVERY_QUEUE, &stOut), DM_OK);
  ASSERT_EQ(stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_STR_EQ(stOut.acActualDeliveryMode, "queued");
  ASSERT_EQ(send_msg_ex(100, "human", 0, "cross steer", NULL, BF_DELIVERY_STEER, &stOut), DM_OK);
  ASSERT_EQ(stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_STR_EQ(stOut.acActualDeliveryMode, "queued");
  ASSERT_EQ(g_stSpy.u32InterruptCnt, 0u);

  /* TC-BF674-03: non-human with BF_DELIVERY_INTERRUPT NEVER interrupts */
  ASSERT_EQ(send_msg_ex(200, "bot", 11, "@Core10 bot interrupt attempt", NULL,
                        BF_DELIVERY_INTERRUPT, &stOut),
            DM_OK);
  ASSERT_EQ(g_stSpy.u32InterruptCnt, 0u);
  ASSERT_EQ(stOut.eQueueState, BF_QSTATE_SENT);
  ASSERT_STR_EQ(stOut.acActualDeliveryMode, "immediate");
  ASSERT_EQ(finish_turn_sync(stAct.i64TurnID, 101, 10, "done"), DM_OK);
  pump_ms(60u);
  if (g_stSpy.i64LastTurnID > 0)
    (void)finish_turn_sync(g_stSpy.i64LastTurnID, g_stSpy.i64LastConvID, 10, "done");

  /* TC-BF674-04: same-conv non-steerable interrupt -> preempt with bResumeOldConv=DM_FALSE */
  ASSERT_EQ(reset_runtime_tables(), 0);
  g_stSpy.bCanSteer = DM_FALSE;
  ASSERT_EQ(send_msg_ex(100, "human", 0, "same conv nonsteer", NULL, BF_DELIVERY_AUTO, &stAct),
            DM_OK);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "same conv int", NULL, BF_DELIVERY_INTERRUPT, &stOut),
            DM_OK);
  ASSERT_EQ(g_stSpy.u32InterruptCnt, 1u);
  ASSERT_EQ(g_stSpy.bLastInterruptResumeOld, DM_FALSE);
  ASSERT_STR_EQ(stOut.acActualDeliveryMode, "steered");
  bf_chat_mailbox_clear_preempt(10, 100);
  ASSERT_EQ(finish_turn_sync(stAct.i64TurnID, 100, 10, "done"), DM_OK);
  printf("  [PASS] TC-BF674-01..04 cross-conv interrupt (Opt A) + non-human block + same-conv\n");
  return 0;
}

static int tc_bf675_01_04_promote_branches_and_exact_single(void)
{
  bf_chat_msg_send_out_st stAct, stM1, stM2;
  bf_chat_promote_out_st stPOut;
  wait_rpc_st stRpc;
  wait_rc_st stDispW;
  char acReq[256];

  /* TC-BF675-01: Branch 1 (IDLE) promotes ONLY clicked M2, leaving M1 QUEUED */
  ASSERT_EQ(reset_runtime_tables(), 0);
  g_stSpy.bDevOnline = DM_FALSE;
  ASSERT_EQ(send_msg_ex(100, "human", 0, "PROMOTE_M1_OLDER", NULL, BF_DELIVERY_QUEUE, &stM1),
            DM_OK);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "PROMOTE_M2_TARGET", NULL, BF_DELIVERY_QUEUE, &stM2),
            DM_OK);
  g_stSpy.bDevOnline = DM_TRUE;
  g_stSpy.u32DispCnt = 0u;
  (void)snprintf(acReq, sizeof(acReq), "{\"conv_id\":100,\"msg_id\":%lld}",
                 (long long)stM2.i64MsgID);
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_PROMOTE, acReq,
                                            strlen(acReq), on_rpc_done, &stRpc),
            DM_OK);
  pump_until(&stRpc.iPending, 2000u);
  ASSERT_EQ(stRpc.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stRpc.acJson, "\"ok\":true"));
  ASSERT_TRUE(NULL != strstr(stRpc.acJson, "\"action\":\"dispatched\""));
  ASSERT_TRUE(NULL != strstr(stRpc.acJson, "\"queue_state\":\"DISPATCHED\""));
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.u32LastFedCnt, 1u);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastPrompt, "PROMOTE_M2_TARGET"));
  ASSERT_TRUE(NULL == strstr(g_stSpy.acLastPrompt, "PROMOTE_M1_OLDER"));
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_msg WHERE conv_id=100 AND "
                           "queue_state='QUEUED' AND body_text='PROMOTE_M1_OLDER';"),
            1);
  ASSERT_EQ(finish_turn_sync(g_stSpy.i64LastTurnID, 100, 10, "done"), DM_OK);
  pump_ms(60u);
  if (g_stSpy.i64LastTurnID > 0)
    (void)finish_turn_sync(g_stSpy.i64LastTurnID, 100, 10, "done");

  /* TC-BF675-02: Branch 2 (same-conv busy steerable) -> action="steered", M1 stays QUEUED */
  ASSERT_EQ(reset_runtime_tables(), 0);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "ACTIVE_BASE", NULL, BF_DELIVERY_AUTO, &stAct), DM_OK);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "STEER_M1_STAY", NULL, BF_DELIVERY_QUEUE, &stM1), DM_OK);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "STEER_M2_PROMOTE", NULL, BF_DELIVERY_QUEUE, &stM2),
            DM_OK);
  g_stSpy.u32SteerCnt = 0u;
  g_stSpy.acLastMsgDispatchedPush[0] = '\0';
  ASSERT_EQ(promote_msg_sync(100, stM2.i64MsgID, NULL, NULL, &stPOut), DM_OK);
  ASSERT_STR_EQ(stPOut.acAction, "steered");
  ASSERT_EQ(stPOut.eQueueState, BF_QSTATE_DISPATCHED);
  ASSERT_EQ(stPOut.i64TurnID, stAct.i64TurnID);
  ASSERT_EQ(g_stSpy.u32SteerCnt, 1u);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgDispatchedPush, "\"turn_uid\":\""));
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgDispatchedPush, "\"fed_turn_uid\":\""));
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_msg WHERE conv_id=100 AND "
                           "queue_state='QUEUED' AND body_text='STEER_M1_STAY';"),
            1);

  /* TC-BF675-03: Branch 2 steer fail -> requeue DB commit -> msg_requeued -> interrupt */
  g_stSpy.iSteerRc = DM_FAILD;
  g_stSpy.u32InterruptCnt = 0u;
  g_stSpy.u32MsgRequeuedCnt = 0u;
  g_stSpy.bSpyConsumeExactOnInterrupt = DM_TRUE;
  ASSERT_EQ(promote_msg_sync(100, stM1.i64MsgID, NULL, NULL, &stPOut), DM_OK);
  ASSERT_STR_EQ(stPOut.acAction, "interrupted");
  ASSERT_EQ(stPOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(g_stSpy.u32InterruptCnt, 1u);
  ASSERT_EQ(g_stSpy.u32InterruptSawRequeuedCnt, 1u);
  ASSERT_EQ(g_stSpy.bLastInterruptExactConsumed, DM_TRUE);
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_msg WHERE conv_id=100 AND "
                           "queue_state='QUEUED' AND body_text='STEER_M1_STAY';"),
            1);
  bf_chat_mailbox_clear_preempt(10, 100);
  ASSERT_EQ(finish_turn_sync(stAct.i64TurnID, 100, 10, "done"), DM_OK);
  pump_ms(60u);
  if (g_stSpy.i64LastTurnID > 0)
    (void)finish_turn_sync(g_stSpy.i64LastTurnID, 100, 10, "done");

  /* TC-BF675-04: Branch 3 cross-conv interrupt + bExactSingleOnly=TRUE dispatches ONLY M2 */
  ASSERT_EQ(reset_runtime_tables(), 0);
  ASSERT_EQ(send_msg_ex(101, "bot", 11, "CROSS_BUSY", NULL, BF_DELIVERY_AUTO, &stAct), DM_OK);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "EXACT_M1_STAY", NULL, BF_DELIVERY_QUEUE, &stM1), DM_OK);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "EXACT_M2_ONLY", NULL, BF_DELIVERY_QUEUE, &stM2), DM_OK);
  g_stSpy.bSpyConsumeExactOnInterrupt = DM_TRUE;
  ASSERT_EQ(promote_msg_sync(100, stM2.i64MsgID, NULL, NULL, &stPOut), DM_OK);
  ASSERT_STR_EQ(stPOut.acAction, "interrupted");
  ASSERT_EQ(stPOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(g_stSpy.u32InterruptCnt, 1u);
  ASSERT_EQ(g_stSpy.bLastInterruptResumeOld, DM_TRUE);
  ASSERT_EQ(g_stSpy.bLastInterruptExactConsumed, DM_TRUE);
  ASSERT_EQ(bf_chat_promote_consume_exact_single(10, 100, stM2.i64MsgID), DM_FALSE);
  /* Simulate cancel settle -> bf_chat_dispatch_single_msg_ex(..., DM_TRUE, ...) */
  ASSERT_EQ(cancel_turn_sync(stAct.i64TurnID, 10), DM_OK);
  g_stSpy.u32DispCnt = 0u;
  memset(&stDispW, 0, sizeof(stDispW));
  stDispW.iPending = 1;
  ASSERT_EQ(bf_chat_dispatch_single_msg_ex(100, 10, stM2.i64MsgID, DM_TRUE, on_rc_done, &stDispW),
            DM_OK);
  pump_until(&stDispW.iPending, 2000u);
  ASSERT_EQ(stDispW.iRc, DM_OK);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.u32LastFedCnt, 1u);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastPrompt, "EXACT_M2_ONLY"));
  ASSERT_TRUE(NULL == strstr(g_stSpy.acLastPrompt, "EXACT_M1_STAY"));
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_msg WHERE conv_id=100 AND "
                           "queue_state='QUEUED' AND body_text='EXACT_M1_STAY';"),
            1);
  ASSERT_EQ(finish_turn_sync(g_stSpy.i64LastTurnID, 100, 10, "done"), DM_OK);
  pump_ms(60u);
  if (g_stSpy.i64LastTurnID > 0)
    (void)finish_turn_sync(g_stSpy.i64LastTurnID, 100, 10, "done");
  printf(
      "  [PASS] TC-BF675-01..04 promote IDLE/steer/steer-fail-chain/interrupt+bExactSingleOnly\n");
  return 0;
}

static int tc_bf675_05_08_errors_double_click_and_uid_cas(void)
{
  bf_chat_msg_send_out_st stAct, stM1, stM2;
  bf_chat_promote_out_st stPOut;
  wait_promote_st stW1;
  wait_rc_st stDispW;

  /* TC-BF675-05: offline exec -> -207003 BF_CHAT_E_EXEC_OFFLINE */
  ASSERT_EQ(reset_runtime_tables(), 0);
  g_stSpy.bDevOnline = DM_FALSE;
  ASSERT_EQ(send_msg_ex(100, "human", 0, "OFFLINE_Q", NULL, BF_DELIVERY_AUTO, &stM1), DM_OK);
  ASSERT_EQ(promote_msg_sync(100, stM1.i64MsgID, NULL, NULL, &stPOut), BF_CHAT_E_EXEC_OFFLINE);
  g_stSpy.bDevOnline = DM_TRUE;

  /* TC-BF675-06: already dispatched (-207011), missing/withdrawn, dissolved (-207002), paused */
  ASSERT_EQ(reset_runtime_tables(), 0);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "ACT_ERR", NULL, BF_DELIVERY_AUTO, &stAct), DM_OK);
  ASSERT_EQ(promote_msg_sync(100, stAct.i64MsgID, NULL, NULL, &stPOut),
            BF_CHAT_E_ALREADY_DISPATCHED);
  ASSERT_EQ(promote_msg_sync(100, 999999, NULL, NULL, &stPOut), DM_NOT_FOUND);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "ERR_Q_M2", NULL, BF_DELIVERY_QUEUE, &stM2), DM_OK);
  ASSERT_EQ(exec_sql_sync("UPDATE chat_conv SET dissolved=1 WHERE id=100;"), DM_OK);
  ASSERT_EQ(promote_msg_sync(100, stM2.i64MsgID, NULL, NULL, &stPOut), BF_CHAT_E_DISSOLVED);
  ASSERT_EQ(exec_sql_sync("UPDATE chat_conv SET dissolved=0 WHERE id=100;"), DM_OK);
  g_stSpy.bBotPaused = DM_TRUE;
  ASSERT_EQ(promote_msg_sync(100, stM2.i64MsgID, NULL, NULL, &stPOut), BF_CHAT_E_PAUSED);
  g_stSpy.bBotPaused = DM_FALSE;
  ASSERT_EQ(finish_turn_sync(stAct.i64TurnID, 100, 10, "done"), DM_OK);
  pump_ms(60u);
  if (g_stSpy.i64LastTurnID > 0)
    (void)finish_turn_sync(g_stSpy.i64LastTurnID, 100, 10, "done");

  /* TC-BF675-07: Branch 3 4-window rapid double-click race guard -> DM_BUSY, retryable after clear
   */
  ASSERT_EQ(reset_runtime_tables(), 0);
  g_stSpy.bCanSteer = DM_FALSE;
  ASSERT_EQ(send_msg_ex(100, "human", 0, "RACE_ACT", NULL, BF_DELIVERY_AUTO, &stAct), DM_OK);
  ASSERT_EQ(send_msg_ex(100, "human", 0, "RACE_Q1", NULL, BF_DELIVERY_QUEUE, &stM1), DM_OK);
  memset(&stW1, 0, sizeof(stW1));
  stW1.iPending = 1;
  ASSERT_EQ(bf_chat_msg_promote(100, stM1.i64MsgID, NULL, NULL, on_promote_done, &stW1), DM_OK);
  /* Window 1: pre-DB rapid double click rejected synchronously with DM_BUSY */
  ASSERT_EQ(bf_chat_msg_promote(100, stM1.i64MsgID, NULL, NULL, NULL, NULL), DM_BUSY);
  pump_until(&stW1.iPending, 2000u);
  ASSERT_EQ(stW1.iRc, DM_OK);
  ASSERT_EQ(g_stSpy.u32InterruptCnt, 1u);
  /* Window 2: preempt already armed on mailbox, before settle -> DM_BUSY, 0 double-interrupt */
  ASSERT_EQ(promote_msg_sync(100, stM1.i64MsgID, NULL, NULL, &stPOut), DM_BUSY);
  ASSERT_EQ(g_stSpy.u32InterruptCnt, 1u);
  /* Window 4: cancel failed/cleared -> retryable */
  bf_chat_mailbox_clear_preempt(10, 100);
  ASSERT_EQ(promote_msg_sync(100, stM1.i64MsgID, NULL, NULL, &stPOut), DM_OK);
  ASSERT_EQ(g_stSpy.u32InterruptCnt, 2u);
  bf_chat_mailbox_clear_preempt(10, 100);
  ASSERT_EQ(finish_turn_sync(stAct.i64TurnID, 100, 10, "done"), DM_OK);
  pump_ms(60u);
  if (g_stSpy.i64LastTurnID > 0)
    (void)finish_turn_sync(g_stSpy.i64LastTurnID, 100, 10, "done");

  /* TC-BF675-08: promote by (conv_uid, msg_uid) + dispatch_single_msg_ex CAS on already-claimed */
  ASSERT_EQ(reset_runtime_tables(), 0);
  g_stSpy.bDevOnline = DM_FALSE;
  ASSERT_EQ(send_msg_ex(100, "human", 0, "UID_PROMOTE_TARGET", NULL, BF_DELIVERY_QUEUE, &stM1),
            DM_OK);
  g_stSpy.bDevOnline = DM_TRUE;
  ASSERT_EQ(promote_msg_sync(0, 0, "conv-100", stM1.acMsgUID, &stPOut), DM_OK);
  ASSERT_STR_EQ(stPOut.acAction, "dispatched");
  ASSERT_EQ(stPOut.i64MsgID, stM1.i64MsgID);
  ASSERT_EQ(finish_turn_sync(stPOut.i64TurnID, 100, 10, "done"), DM_OK);
  /* Now stM1 is DISPATCHED -> dispatch_single_msg_ex must reject cleanly */
  memset(&stDispW, 0, sizeof(stDispW));
  stDispW.iPending = 1;
  ASSERT_EQ(bf_chat_dispatch_single_msg_ex(100, 10, stM1.i64MsgID, DM_TRUE, on_rc_done, &stDispW),
            DM_OK);
  pump_until(&stDispW.iPending, 2000u);
  ASSERT_TRUE(DM_OK != stDispW.iRc);
  printf("  [PASS] TC-BF675-05..08 promote errors + 4-window double-click guard + UID/CAS\n");
  return 0;
}

static int tc_bf661_01_02_dispatched_turn_uid_and_requeued_push(void)
{
  bf_chat_msg_send_out_st stAct, stSteerFail;

  /* TC-BF661-01: msg_dispatched carries non-empty turn_uid & fed_turn_uid */
  ASSERT_EQ(reset_runtime_tables(), 0);
  g_stSpy.bDevOnline = DM_FALSE;
  ASSERT_EQ(send_msg_ex(100, "human", 0, "BF661_Q1", NULL, BF_DELIVERY_QUEUE, &stAct), DM_OK);
  g_stSpy.bDevOnline = DM_TRUE;
  g_stSpy.acLastMsgDispatchedPush[0] = '\0';
  ASSERT_EQ(bf_chat_wake_dispatch_queued(100, 10, NULL, NULL), DM_OK);
  pump_ms(80u);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgDispatchedPush, "\"turn_uid\":\""));
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgDispatchedPush, "\"fed_turn_uid\":\""));
  ASSERT_TRUE(NULL == strstr(g_stSpy.acLastMsgDispatchedPush, "\"turn_uid\":\"\""));

  /* TC-BF661-02: normal steer failure rollback emits msg_requeued with queue_state=QUEUED */
  g_stSpy.iSteerRc = DM_FAILD;
  g_stSpy.u32MsgRequeuedCnt = 0u;
  g_stSpy.acLastMsgRequeuedPush[0] = '\0';
  ASSERT_EQ(send_msg_ex(100, "human", 0, "BF661_STEER_FAIL", NULL, BF_DELIVERY_STEER, &stSteerFail),
            DM_OK);
  ASSERT_EQ(stSteerFail.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_STR_EQ(stSteerFail.acActualDeliveryMode, "queued");
  ASSERT_EQ(g_stSpy.u32MsgRequeuedCnt, 1u);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgRequeuedPush, "\"event\":\"msg_requeued\""));
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgRequeuedPush, "\"queue_state\":\"QUEUED\""));
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgRequeuedPush, "\"msg_ids\":["));
  pump_ms(50u);
  ASSERT_EQ(finish_turn_sync(g_stSpy.i64LastTurnID, 100, 10, "done"), DM_OK);
  pump_ms(60u);
  if (g_stSpy.i64LastTurnID > 0)
    (void)finish_turn_sync(g_stSpy.i64LastTurnID, 100, 10, "done");
  printf("  [PASS] TC-BF661-01..02 msg_dispatched turn_uid + steer-fail msg_requeued push\n");
  return 0;
}

int main(void)
{
  char acDir[BF_TEST_DB_PATH_CAP], acDb[576], acSeed[2048];
  bf_biz_workspace_hooks_st stWs = {
      .pcLocalDeviceID = "dev-local", .pcLocalOs = dm_os_platform_tag(), .pcBackupDir = acDir};
  bf_biz_chat_hooks_st stHooks = {.pcLocalDeviceID = "dev-local", .u32QueueMaxPerConv = 3u};
  bf_api_local_rpc_opt_st stRpcOpt = {.pcLocalDeviceID = "dev-local", .pcDataDir = acDir};
  dfx_cap_st stDfx = {0};
  int64 i64Now = 0;
  size_t uLeaked = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  ASSERT_EQ(bf_test_db_fixture_make_dir("bf648", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/chat.db", acDir);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(
      bf_svc_sync_init(&(bf_svc_sync_opt_st){.pcLocalDeviceID = "dev-local", .u32DebounceMs = 50u}),
      DM_OK);
  bf_ws_wire_default_hooks(&stWs);
  ASSERT_EQ(bf_biz_workspace_init(&stWs), DM_OK);
  bf_chat_wire_default_hooks(&stHooks);
  stHooks.pfIsDeviceOnline = spy_dev_online;
  stHooks.pfIsBotPaused = spy_bot_paused;
  stHooks.pfCanSteer = spy_can_steer;
  stHooks.pfOnDispatch = spy_on_dispatch;
  stHooks.pfOnSteer = spy_on_steer;
  stHooks.pfOnInterruptAndSend = spy_on_interrupt;
  stHooks.pfFlushPartial = spy_on_flush_partial;
  stHooks.pfPushEmit = spy_on_push;
  ASSERT_EQ(bf_biz_chat_init(&stHooks), DM_OK);
  ASSERT_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);
  bf_dfx_log_set_sink(on_dfx_line, &stDfx);

  i64Now = bf_now_utc_ms();
  (void)snprintf(
      acSeed, sizeof(acSeed),
      "INSERT INTO chat_proj(id,proj_uid,name,created_ms,updated_ms) "
      "VALUES(1,'proj-648','BF648Proj',%lld,%lld);"
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,created_ms,updated_ms) "
      "VALUES(10,'bot-10',1,'Core10','dev-local',%lld,%lld),"
      "(11,'bot-11',1,'Peer11','dev-local',%lld,%lld);"
      "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) VALUES"
      "(100,'conv-100',1,'dm_human','BossDM10',%lld,%lld),"
      "(101,'conv-101',1,'dm_bot','PeerDM',%lld,%lld),"
      "(102,'conv-102',1,'dm_human','BossDM11',%lld,%lld),"
      "(200,'conv-200',1,'named_group','Group200',%lld,%lld);"
      "INSERT INTO chat_conv_member(conv_id,bot_id,joined_ms) VALUES"
      "(100,10,%lld),(101,10,%lld),(101,11,%lld),(102,11,%lld),(200,10,%lld),(200,11,%lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSeed), DM_OK);
  bf_chat__cache_upsert(10, "bot-10", 1, "dev-local", 1, "codex");
  bf_chat__cache_upsert(11, "bot-11", 1, "dev-local", 1, "codex");

  ASSERT_EQ(tc_bf648_01_cross_conv_no_preempt_and_drain(), 0);
  ASSERT_EQ(tc_bf648_02_03_same_conv_queue_vs_steer(), 0);
  ASSERT_EQ(tc_bf648_04_withdraw_and_dedup_withdrawn(), 0);
  ASSERT_EQ(tc_bf648_05_priority_drain_order(), 0);
  ASSERT_EQ(tc_bf648_06_rpc_5910_and_ws_push_and_dedup_offline(), 0);
  ASSERT_EQ(tc_bf648_07_idle_queue_race_and_queue_full_dfx(&stDfx), 0);
  ASSERT_EQ(tc_bf648_08_non_done_and_cancel_drain_cross_conv(), 0);
  ASSERT_EQ(tc_bf648_09_named_group_multibot_no_hol_or_theft(), 0);
  ASSERT_EQ(tc_bf648_10_default_offline_hook_cluster_wiring(), 0);
  ASSERT_EQ(tc_bf674_01_04_cross_conv_interrupt_and_guards(), 0);
  ASSERT_EQ(tc_bf675_01_04_promote_branches_and_exact_single(), 0);
  ASSERT_EQ(tc_bf675_05_08_errors_double_click_and_uid_cas(), 0);
  ASSERT_EQ(tc_bf661_01_02_dispatched_turn_uid_and_requeued_push(), 0);

  bf_dfx_log_set_sink(NULL, NULL);
  bf_api_local_rpc_fini();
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
  (void)dm_fs_rm_rf(acDir);

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
    dm_mem_dump();
  ASSERT_EQ(uLeaked, 0u);
  printf("ALL BF-648 REAL QUEUE TESTS PASSED (TC-BF648-01..10, leaked=0B)\n");
  return 0;
}
