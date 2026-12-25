/**
 ******************************************************************************
 * @file    test_bf725_queue_mode_no_preempt.c
 * @brief   BF-725 (#994) R3/3 LLD + R1223-210214 Dual P1 Closure C11 Unit Suite:
 *          TC-BF725-01..07 (same/cross-conv queue, 512/256/256/64 exact caps,
 *          truncation non-stranding, 256-full-mailbox drain retry P1-1,
 *          late race & mid-Phase-2 handoff reservation guard P1-2,
 *          Exit A/B/C/D retiring drain + sched_schedule retry, BF-674 guard,
 *          5937 promote, and uncached/truncated offline exec device coverage).
 ******************************************************************************
 */

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "api/local_rpc/bf_rpc_proxy_chat.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/mem.h>
#include <dm/screen.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

typedef struct bf725_spy
{
  bool_t bDefaultDevOnline;
  char acOfflineDev[64];
  bool_t bCanSteer;
  int64 i64RetiringBotID;
  uint32 u32DispCnt;
  uint32 u32LastFedCnt;
  uint32 u32SteerCnt;
  uint32 u32InterruptCnt;
  uint32 u32FlushPartialCnt;
  int64 i64LastConvID;
  int64 i64LastBotID;
  int64 i64LastTurnID;
  bool_t bLastInterruptResumeOld;
} bf725_spy_st;

typedef struct wait_send
{
  int iPending;
  int iRc;
  bf_chat_msg_send_out_st stOut;
} wait_send_st;

typedef struct wait_rc
{
  int iPending;
  int iRc;
} wait_rc_st;

typedef struct wait_promote
{
  int iPending;
  int iRc;
  bf_chat_promote_out_st stOut;
} wait_promote_st;

typedef struct wait_handoff
{
  int iPending;
  int iRc;
  bf_chat_handoff_trigger_out_st stOut;
} wait_handoff_st;

typedef struct sql_job
{
  int iPending;
  int iRc;
  char acSql[1024];
  int64 i64Val;
  char acText[64];
} sql_job_st;

typedef struct db_block_ctx
{
  dm_mutex_t stMtx;
  bool_t bEntered;
  bool_t bRelease;
  uint32 u32Pending;
} db_block_ctx_st;

static bf725_spy_st g_stSpy;

static int db_blocker_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  db_block_ctx_st *pstC = (db_block_ctx_st *)pvU;
  bool_t bDone = DM_FALSE;
  (void)pstDb;
  dm_mutex_lock(&pstC->stMtx);
  pstC->bEntered = DM_TRUE;
  dm_mutex_unlock(&pstC->stMtx);
  while (DM_FALSE == bDone)
  {
    dm_sleep(1u);
    dm_mutex_lock(&pstC->stMtx);
    bDone = pstC->bRelease;
    dm_mutex_unlock(&pstC->stMtx);
  }
  return DM_OK;
}

static int db_noop_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  (void)pstDb;
  (void)pvU;
  return DM_OK;
}

static void db_block_done(dm_in int iRc, dm_io void *pvU)
{
  db_block_ctx_st *pstC = (db_block_ctx_st *)pvU;
  (void)iRc;
  if (pstC->u32Pending > 0u)
  {
    pstC->u32Pending--;
  }
}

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

static bool_t spy_dev_online(dm_in const char *pcDev, dm_io void *pvUser)
{
  (void)pvUser;
  if ((NULL != pcDev) && ('\0' != g_stSpy.acOfflineDev[0]) &&
      (0 == strcmp(pcDev, g_stSpy.acOfflineDev)))
  {
    return DM_FALSE;
  }
  return g_stSpy.bDefaultDevOnline;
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
  g_stSpy.u32DispCnt++;
  g_stSpy.u32LastFedCnt = pstOut->u32FedCount;
  g_stSpy.i64LastConvID = pstOut->i64ConvID;
  g_stSpy.i64LastBotID = pstOut->i64BotID;
  g_stSpy.i64LastTurnID = pstOut->i64TurnID;
}

static int spy_on_steer(dm_in const bf_chat_dispatch_out_st *pstOut, dm_io void *pvU)
{
  (void)pstOut;
  (void)pvU;
  g_stSpy.u32SteerCnt++;
  return DM_OK;
}

static int spy_on_interrupt(dm_in int64 i64OldTurnID, dm_in int64 i64BotID, dm_in int64 i64ConvID,
                            dm_in int64 i64MsgID, dm_in bool_t bResumeOldConv, dm_io void *pvU)
{
  (void)i64OldTurnID;
  (void)i64BotID;
  (void)i64ConvID;
  (void)i64MsgID;
  (void)pvU;
  g_stSpy.u32InterruptCnt++;
  g_stSpy.bLastInterruptResumeOld = bResumeOldConv;
  return DM_OK;
}

static void spy_flush_partial(dm_in int64 i64ConvID, dm_in int64 i64BotID, dm_io void *pvU)
{
  (void)i64ConvID;
  (void)i64BotID;
  (void)pvU;
  g_stSpy.u32FlushPartialCnt++;
}

static bool_t spy_is_retiring(dm_in int64 i64BotID)
{
  return ((g_stSpy.i64RetiringBotID > 0) && (g_stSpy.i64RetiringBotID == i64BotID)) ? DM_TRUE
                                                                                    : DM_FALSE;
}

static uint32 spy_list_retiring(dm_out int64 *pai64Out, dm_in uint32 u32Cap)
{
  if ((g_stSpy.i64RetiringBotID > 0) && (NULL != pai64Out) && (u32Cap > 0u))
  {
    pai64Out[0] = g_stSpy.i64RetiringBotID;
    return 1u;
  }
  return 0u;
}

static void on_send_cb(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut, dm_io void *pvU)
{
  wait_send_st *pstW = (wait_send_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

static void on_id_cb(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid, dm_io void *pvU)
{
  wait_rc_st *pstW = (wait_rc_st *)pvU;
  (void)i64ID;
  (void)pcUid;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

static void on_promote_cb(dm_in int iRc, dm_in const bf_chat_promote_out_st *pstOut,
                          dm_io void *pvU)
{
  wait_promote_st *pstW = (wait_promote_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

static void on_handoff_cb(dm_in int iRc, dm_in const bf_chat_handoff_trigger_out_st *pstOut,
                          dm_io void *pvU)
{
  wait_handoff_st *pstW = (wait_handoff_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

static int sql_exec_db(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  return dm_db_exec(pstDb, pstJ->acSql);
}

static int sql_query_i64_db(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->acSql, &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    pstJ->i64Val = dm_db_col_int64(pstS, 0);
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static int sql_query_text_db(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->acSql, &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    bf_str_copy(pstJ->acText, sizeof(pstJ->acText), dm_db_col_text(pstS, 0));
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static void sql_done_cb(dm_in int iRc, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static int exec_sql(dm_in const char *pcSql)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  bf_str_copy(stJ.acSql, sizeof(stJ.acSql), pcSql);
  if (DM_OK != dm_db_submit(sql_exec_db, sql_done_cb, &stJ))
  {
    return DM_FAILD;
  }
  pump_until(&stJ.iPending, 2000u);
  return stJ.iRc;
}

static int64 query_i64(dm_in const char *pcSql)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  bf_str_copy(stJ.acSql, sizeof(stJ.acSql), pcSql);
  if (DM_OK != dm_db_submit(sql_query_i64_db, sql_done_cb, &stJ))
  {
    return -1;
  }
  pump_until(&stJ.iPending, 2000u);
  return (DM_OK == stJ.iRc) ? stJ.i64Val : -1;
}

static void query_text(dm_in const char *pcSql, dm_out char *pcOut, dm_in size_t uCap)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  bf_str_copy(stJ.acSql, sizeof(stJ.acSql), pcSql);
  if (DM_OK == dm_db_submit(sql_query_text_db, sql_done_cb, &stJ))
  {
    pump_until(&stJ.iPending, 2000u);
  }
  bf_str_copy(pcOut, uCap, stJ.acText);
}

static int send_msg(dm_in int64 i64ConvID, dm_in const char *pcConvUidOpt, dm_in int64 i64TargetBot,
                    dm_in const char *pcSenderType, dm_in int64 i64SenderBot,
                    dm_in const char *pcClientMsgID, dm_in const char *pcBody,
                    dm_in bf_chat_delivery_mode_en eMode, dm_out wait_send_st *pstOut)
{
  bf_chat_msg_send_in_st stIn;
  memset(&stIn, 0, sizeof(stIn));
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->iPending = 1;
  stIn.i64ConvID = i64ConvID;
  if (NULL != pcConvUidOpt)
  {
    bf_str_copy(stIn.acConvUID, sizeof(stIn.acConvUID), pcConvUidOpt);
  }
  stIn.i64TargetBotID = i64TargetBot;
  stIn.pcSenderType = pcSenderType;
  stIn.i64SenderBotID = i64SenderBot;
  stIn.pcClientMsgID = pcClientMsgID;
  stIn.pcBodyText = pcBody;
  stIn.eDeliveryMode = eMode;
  if (DM_OK != bf_chat_msg_send(&stIn, on_send_cb, pstOut))
  {
    return DM_FAILD;
  }
  pump_until(&pstOut->iPending, 2500u);
  return pstOut->iRc;
}

static int finish_turn(dm_in int64 i64TurnID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                       dm_in const char *pcReply, dm_in const char *pcStatus)
{
  wait_rc_st stW = {1, DM_FAILD};
  int iRc =
      bf_chat_turn_finish(i64TurnID, i64ConvID, i64BotID, pcReply, "{}", pcStatus, on_id_cb, &stW);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  pump_until(&stW.iPending, 2500u);
  pump_ms(30u);
  return stW.iRc;
}

static int seed_base_entities(void)
{
  const char *pcSql =
      "INSERT INTO chat_proj(id,proj_uid,name,created_ms,updated_ms) "
      "VALUES(1,'prj_bf725','BF725',1,1);"
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,created_ms,updated_ms) VALUES"
      "(10,'bot_10',1,'BotA','local',1,1),"
      "(11,'bot_11',1,'BotPeer','local',1,1),"
      "(12,'bot_12',1,'BotGem','local',1,1),"
      "(257,'bot_257',1,'Bot257','dev_257',1,1),"
      "(258,'bot_258',1,'Bot258','dev_uncached_99',1,1);"
      "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) VALUES"
      "(100,'conv_dm_h_10',1,'dm_human','Human-BotA',1,1),"
      "(101,'conv_dm_b_10',1,'dm_bot','BotPeer-BotA',1,1),"
      "(102,'conv_dm_h_12',1,'dm_human','Human-BotGem',1,1),"
      "(257,'conv_dm_257',1,'dm_human','Human-Bot257',1,1),"
      "(258,'conv_dm_258',1,'dm_human','Human-Bot258',1,1);"
      "INSERT INTO chat_conv_member(conv_id,bot_id,joined_ms) VALUES"
      "(100,10,1),(101,10,1),(101,11,1),(102,12,1),(257,257,1),(258,258,1);";
  ASSERT_EQ(exec_sql(pcSql), DM_OK);
  bf_chat__cache_upsert(10, "bot_10", 1, "local", 1, "agy");
  bf_chat__cache_upsert(11, "bot_11", 1, "local", 1, "agy");
  bf_chat__cache_upsert(12, "bot_12", 1, "local", 1, "gemini");
  return 0;
}

static int reset_spy(void)
{
  memset(&g_stSpy, 0, sizeof(g_stSpy));
  g_stSpy.bDefaultDevOnline = DM_TRUE;
  g_stSpy.bCanSteer = DM_TRUE;
  bf_chat_set_bot_retiring_hook(spy_is_retiring);
  bf_chat_set_bot_retiring_list_hook(spy_list_retiring);
  return 0;
}

static int tc_bf725_01_same_conv_queue_no_steer(void)
{
  wait_send_st stS1, stS2, stG1, stG2;
  char acSt[32] = "";

  (void)reset_spy();
  /* Steerable agy (bot 10, conv 100) */
  ASSERT_EQ(send_msg(100, NULL, 10, "human", 0, "tc01-a1", "first", BF_DELIVERY_AUTO, &stS1),
            DM_OK);
  ASSERT_EQ(stS1.stOut.eQueueState, BF_QSTATE_DISPATCHED);
  ASSERT_TRUE(stS1.stOut.i64TurnID > 0);
  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(send_msg(100, NULL, 10, "human", 0, "tc01-a2", "queued", BF_DELIVERY_QUEUE, &stS2),
            DM_OK);
  ASSERT_EQ(stS2.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_STR_EQ(stS2.stOut.acActualDeliveryMode, "queued");
  ASSERT_EQ(stS2.stOut.i64TurnID, 0);
  ASSERT_EQ(g_stSpy.u32SteerCnt, 0u);
  ASSERT_EQ(g_stSpy.u32FlushPartialCnt, 0u);
  ASSERT_EQ(g_stSpy.u32InterruptCnt, 0u);
  ASSERT_EQ(finish_turn(stS1.stOut.i64TurnID, 100, 10, "done1", "done"), DM_OK);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.i64LastConvID, 100);
  query_text("SELECT queue_state FROM chat_msg WHERE client_msg_id='tc01-a2';", acSt, sizeof(acSt));
  ASSERT_STR_EQ(acSt, "DISPATCHED");
  ASSERT_EQ(finish_turn(g_stSpy.i64LastTurnID, 100, 10, "done2", "done"), DM_OK);

  /* Non-steerable gemini (bot 12, conv 102) */
  g_stSpy.bCanSteer = DM_FALSE;
  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(send_msg(102, NULL, 12, "human", 0, "tc01-g1", "gfirst", BF_DELIVERY_AUTO, &stG1),
            DM_OK);
  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(send_msg(102, NULL, 12, "human", 0, "tc01-g2", "gqueue", BF_DELIVERY_QUEUE, &stG2),
            DM_OK);
  ASSERT_EQ(stG2.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(g_stSpy.u32InterruptCnt, 0u);
  ASSERT_EQ(finish_turn(stG1.stOut.i64TurnID, 102, 12, "gd1", "done"), DM_OK);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(finish_turn(g_stSpy.i64LastTurnID, 102, 12, "gd2", "done"), DM_OK);
  return 0;
}

static int tc_bf725_02_cross_conv_dm_bot_to_dm_human(void)
{
  wait_send_st stBotTurn, stHumanQ, stBotTurn2, stHumanQ2;

  (void)reset_spy();
  /* Normal done reply */
  ASSERT_EQ(
      send_msg(101, NULL, 10, "bot", 11, "tc02-b1", "peer work", BF_DELIVERY_AUTO, &stBotTurn),
      DM_OK);
  ASSERT_TRUE(stBotTurn.stOut.i64TurnID > 0);
  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(
      send_msg(100, NULL, 0, "human", 0, "tc02-h1", "human wait", BF_DELIVERY_QUEUE, &stHumanQ),
      DM_OK);
  ASSERT_EQ(stHumanQ.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_STR_EQ(stHumanQ.stOut.acActualDeliveryMode, "queued");
  ASSERT_EQ(g_stSpy.u32InterruptCnt, 0u);
  ASSERT_EQ(finish_turn(stBotTurn.stOut.i64TurnID, 101, 10, "peer done", "done"), DM_OK);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.i64LastConvID, 100);
  ASSERT_EQ(finish_turn(g_stSpy.i64LastTurnID, 100, 10, "human done", "done"), DM_OK);

  /* Empty-reply tool-only done */
  ASSERT_EQ(
      send_msg(101, NULL, 10, "bot", 11, "tc02-b2", "tool work", BF_DELIVERY_AUTO, &stBotTurn2),
      DM_OK);
  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(
      send_msg(100, NULL, 0, "human", 0, "tc02-h2", "human wait 2", BF_DELIVERY_QUEUE, &stHumanQ2),
      DM_OK);
  ASSERT_EQ(stHumanQ2.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(finish_turn(stBotTurn2.stOut.i64TurnID, 101, 10, "", "done"), DM_OK);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.i64LastConvID, 100);
  ASSERT_EQ(finish_turn(g_stSpy.i64LastTurnID, 100, 10, "human done 2", "done"), DM_OK);
  return 0;
}

static int tc_bf725_03_overflow_truncation_and_dual_p1(void)
{
  wait_send_st stS;
  bf_push_presence_set_st stSet;
  bf_chat_rt_snap_st stSnap;
  uint32 u32I = 0u;

  (void)reset_spy();
  /* Fill astExecCache[0..255] with 256 idle bots (bot 257 NOT in cache!) */
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    char acUid[32];
    (void)snprintf(acUid, sizeof(acUid), "idle_%u", (unsigned)u32I);
    bf_chat__cache_upsert((int64)(1000u + u32I), acUid, 1, "local", 1, "agy");
  }

  /* 03(a): ZERO DB turn + >256 M2 remote presence (slot >256 inside 512) + UID-only miss */
  for (u32I = 0u; u32I < 270u; u32I++)
  {
    memset(&stSet, 0, sizeof(stSet));
    stSet.i64BotID = (int64)(2000u + u32I);
    stSet.eState = BF_BOT_ST_IDLE;
    stSet.pcExecDeviceID = "dev_peer_idle";
    ASSERT_EQ(push_presence_set_remote("peer1", 1u, (uint64)(u32I + 1u), &stSet), DM_OK);
  }
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 257;
  stSet.eState = BF_BOT_ST_STREAMING;
  stSet.i64ActiveTurnID = 777;
  stSet.i64ActiveConvID = 999;
  stSet.pcExecDeviceID = "dev_257";
  ASSERT_EQ(push_presence_set_remote("peer257", 1u, 1u, &stSet), DM_OK);
  ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_turn WHERE bot_id=257 AND status='running';"), 0);
  ASSERT_EQ(send_msg(0, "conv_dm_257", 0, "human", 0, "tc03-a", "m2 busy", BF_DELIVERY_QUEUE, &stS),
            DM_OK);
  ASSERT_EQ(stS.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(stS.stOut.i64TurnID, 0);
  ASSERT_EQ(g_stSpy.u32DispCnt, 0u);
  (void)push_presence_clear_peer("peer257");
  (void)push_presence_clear_peer("peer1");
  ASSERT_EQ(exec_sql("DELETE FROM chat_msg WHERE conv_id=257;"), DM_OK);

  /* 03(b): 256-overflow + ZERO DB turn, target busy ONLY via mailbox OR retiring */
  bf_chat_mailbox_mark_active(257, "bot_257", 888, "t888", 999, "dev_257");
  ASSERT_EQ(
      send_msg(0, "conv_dm_257", 0, "human", 0, "tc03-b1", "mb busy", BF_DELIVERY_QUEUE, &stS),
      DM_OK);
  ASSERT_EQ(stS.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(stS.stOut.i64TurnID, 0);
  bf_chat_mailbox_mark_idle(257, 888);
  ASSERT_EQ(exec_sql("DELETE FROM chat_msg WHERE conv_id=257;"), DM_OK);

  g_stSpy.i64RetiringBotID = 257;
  ASSERT_EQ(
      send_msg(0, "conv_dm_257", 0, "human", 0, "tc03-b2", "ret busy", BF_DELIVERY_QUEUE, &stS),
      DM_OK);
  ASSERT_EQ(stS.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(stS.stOut.i64TurnID, 0);
  g_stSpy.i64RetiringBotID = 0;
  ASSERT_EQ(exec_sql("DELETE FROM chat_msg WHERE conv_id=257;"), DM_OK);

  /* 03(c1): Truncated active snap (256 OTHER bots active in M2) + IDLE bot #257 -> NOT stranded! */
  for (u32I = 0u; u32I < 260u; u32I++)
  {
    memset(&stSet, 0, sizeof(stSet));
    stSet.i64BotID = (int64)(3000u + u32I);
    stSet.eState = BF_BOT_ST_STREAMING;
    stSet.i64ActiveTurnID = (int64)(9000u + u32I);
    stSet.pcExecDeviceID = "dev_peer_act";
    ASSERT_EQ(push_presence_set_remote("peer_act", 1u, (uint64)(u32I + 1u), &stSet), DM_OK);
  }
  bf_chat__snap_capture(&stSnap, 0);
  ASSERT_EQ(stSnap.bActiveSnapTruncated, DM_TRUE);
  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(
      send_msg(0, "conv_dm_257", 0, "human", 0, "tc03-c1", "idle promote", BF_DELIVERY_QUEUE, &stS),
      DM_OK);
  ASSERT_EQ(stS.stOut.eQueueState, BF_QSTATE_DISPATCHED);
  ASSERT_STR_EQ(stS.stOut.acActualDeliveryMode, "immediate");
  ASSERT_TRUE(stS.stOut.i64TurnID > 0);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(finish_turn(stS.stOut.i64TurnID, 257, 257, "ok257", "done"), DM_OK);
  (void)push_presence_clear_peer("peer_act");

  /* 03(c2) [J1223-210214 P1-1]: 256 FULL mailbox leases -> reserve fails -> g_astDrainRetries
   * recovers automatically once a lease frees (0 new send, 0 orphan turn)! */
  for (u32I = 0u; u32I < 256u; u32I++)
  {
    bf_chat_mailbox_mark_active((int64)(4000u + u32I), "mb_full", (int64)(5000u + u32I), "t", 1,
                                "local");
  }
  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(
      send_msg(257, NULL, 257, "human", 0, "tc03-c2", "full mb retry", BF_DELIVERY_QUEUE, &stS),
      DM_OK);
  ASSERT_EQ(stS.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(stS.stOut.i64TurnID, 0);
  ASSERT_EQ(g_stSpy.u32DispCnt, 0u);
  /* Free one slot -> bounded 50ms retry drains bot 257 automatically with 0 new send! */
  bf_chat_mailbox_mark_idle(4000, 5000);
  pump_ms(120u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.i64LastBotID, 257);
  ASSERT_EQ(finish_turn(g_stSpy.i64LastTurnID, 257, 257, "ok_c2", "done"), DM_OK);
  bf_chat_mailbox_reset();
  return 0;
}

static int tc_bf725_03b_phase2_fail_and_late_race(void)
{
  wait_send_st stS, stDup;
  bf_chat_handoff_eval_in_st stEvIn;
  bf_chat_handoff_eval_out_st stEvOut;
  bf_chat_handoff_trigger_in_st stHfIn;
  wait_handoff_st stHfWait;

  /* 03(c3) [J1223-210214 P1-1]: Phase-2 DB fail releases reservation, stays QUEUED, and
   * bounded sched_schedule retry auto-drains once DB recovers (0 resend, 0 orphan turn) */
  (void)reset_spy();
  ASSERT_EQ(exec_sql("DELETE FROM chat_turn WHERE conv_id=257; DELETE FROM chat_msg WHERE "
                     "conv_id=257;"),
            DM_OK);
  ASSERT_EQ(exec_sql("CREATE TEMP TRIGGER trg_bf725_fail_p2 BEFORE INSERT ON chat_turn "
                     "WHEN NEW.conv_id=257 BEGIN SELECT RAISE(ABORT,'inject_p2_fail'); END;"),
            DM_OK);
  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(
      send_msg(257, NULL, 257, "human", 0, "tc03-c3", "p2 fail recover", BF_DELIVERY_QUEUE, &stS),
      DM_OK);
  ASSERT_EQ(bf_chat_mailbox_is_launch_reserved(257), DM_FALSE);
  ASSERT_EQ(stS.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_STR_EQ(stS.stOut.acActualDeliveryMode, "queued");
  ASSERT_EQ(stS.stOut.i64TurnID, 0);
  ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_turn WHERE conv_id=257;"), 0);
  ASSERT_EQ(g_stSpy.u32DispCnt, 0u);
  ASSERT_EQ(exec_sql("DROP TRIGGER IF EXISTS temp.trg_bf725_fail_p2;"), DM_OK);
  pump_ms(120u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.i64LastBotID, 257);
  ASSERT_EQ(finish_turn(g_stSpy.i64LastTurnID, 257, 257, "ok_c3", "done"), DM_OK);
  bf_chat_mailbox_reset();

  /* 03(d1) [J1223-201734-2]: Late busy transition before Step-2 probe + concurrent dup 5910 */
  {
    bf_chat_msg_send_in_st stIn1, stIn2;
    memset(&stIn1, 0, sizeof(stIn1));
    memset(&stIn2, 0, sizeof(stIn2));
    memset(&stS, 0, sizeof(stS));
    memset(&stDup, 0, sizeof(stDup));
    stS.iPending = 1;
    stDup.iPending = 1;
    stIn1.i64ConvID = 257;
    stIn1.i64TargetBotID = 257;
    stIn1.pcSenderType = "human";
    stIn1.pcClientMsgID = "tc03-d1-dup";
    stIn1.pcBodyText = "late race";
    stIn1.eDeliveryMode = BF_DELIVERY_QUEUE;
    stIn2 = stIn1;
    ASSERT_EQ(exec_sql("DELETE FROM chat_turn WHERE conv_id=257; DELETE FROM chat_msg WHERE "
                       "conv_id=257;"),
              DM_OK);
    g_stSpy.u32DispCnt = 0u;
    /* Bot 257 is IDLE when stIn1 captures snapshot; mark busy BEFORE pumping Phase-1 done! */
    ASSERT_EQ(bf_chat_msg_send(&stIn1, on_send_cb, &stS), DM_OK);
    bf_chat_mailbox_mark_active(257, "bot_257", 991, "t991", 999, "dev_257");
    ASSERT_EQ(bf_chat_msg_send(&stIn2, on_send_cb, &stDup), DM_OK);
    pump_until(&stS.iPending, 2500u);
    pump_until(&stDup.iPending, 2500u);
    ASSERT_EQ(stS.stOut.eQueueState, BF_QSTATE_QUEUED);
    ASSERT_STR_EQ(stS.stOut.acActualDeliveryMode, "queued");
    ASSERT_EQ(stS.stOut.i64TurnID, 0);
    ASSERT_EQ(stDup.stOut.bDedupHit, DM_TRUE);
    ASSERT_EQ(stDup.stOut.eQueueState, BF_QSTATE_QUEUED);
    ASSERT_STR_EQ(stDup.stOut.acActualDeliveryMode, "queued");
    ASSERT_EQ(stDup.stOut.i64TurnID, 0);
    ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_turn WHERE conv_id=257;"), 0);
    ASSERT_EQ(g_stSpy.u32DispCnt, 0u);
    bf_chat_mailbox_mark_idle(257, 991);
    ASSERT_EQ(exec_sql("DELETE FROM chat_msg WHERE conv_id=257;"), DM_OK);
  }

  /* 03(d2) [J1223-210214-2 P1-2]: Handoff attempting entry AFTER reserve_launch before Phase-2
   * + concurrent duplicate 5910 while reserved returns persisted QUEUED (0 phantom immediate) */
  {
    int64 i64MbTurn = -1;
    int64 i64MbConv = -1;
    wait_send_st stFirst, stDupRes;
    ASSERT_EQ(exec_sql("DELETE FROM chat_turn WHERE conv_id=257; DELETE FROM chat_msg WHERE "
                       "conv_id=257;"),
              DM_OK);
    ASSERT_EQ(bf_chat_mailbox_reserve_launch(257, 257), DM_TRUE);
    ASSERT_EQ(bf_chat_mailbox_is_launch_reserved(257), DM_TRUE);
    ASSERT_EQ(bf_chat_mailbox_is_bot_busy(257, &i64MbTurn, &i64MbConv), DM_TRUE);
    ASSERT_EQ(i64MbTurn, 0);
    ASSERT_EQ(i64MbConv, 257);
    ASSERT_EQ(send_msg(257, NULL, 257, "human", 0, "tc03-d2-dup", "reserved q", BF_DELIVERY_QUEUE,
                       &stFirst),
              DM_OK);
    ASSERT_EQ(send_msg(257, NULL, 257, "human", 0, "tc03-d2-dup", "reserved q", BF_DELIVERY_QUEUE,
                       &stDupRes),
              DM_OK);
    ASSERT_EQ(stFirst.stOut.eQueueState, BF_QSTATE_QUEUED);
    ASSERT_STR_EQ(stFirst.stOut.acActualDeliveryMode, "queued");
    ASSERT_EQ(stFirst.stOut.i64TurnID, 0);
    ASSERT_EQ(stDupRes.stOut.bDedupHit, DM_TRUE);
    ASSERT_EQ(stDupRes.stOut.eQueueState, BF_QSTATE_QUEUED);
    ASSERT_STR_EQ(stDupRes.stOut.acActualDeliveryMode, "queued");
    ASSERT_EQ(stDupRes.stOut.i64TurnID, 0);
    ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_turn WHERE conv_id=257;"), 0);
  }
  memset(&stEvIn, 0, sizeof(stEvIn));
  memset(&stEvOut, 0, sizeof(stEvOut));
  stEvIn.i64BotID = 257;
  stEvIn.i64ConvID = 257;
  stEvIn.u32CompactCount = 6u;
  stEvIn.bIsIdleBoundary = DM_TRUE;
  ASSERT_EQ(bf_chat_handoff_evaluate(&stEvIn, &stEvOut), DM_OK);
  ASSERT_EQ(stEvOut.eAction, BF_HANDOFF_ACT_BLOCKED_GUARD);
  memset(&stHfIn, 0, sizeof(stHfIn));
  stHfIn.i64BotID = 257;
  stHfIn.i64ConvID = 257;
  stHfIn.bManual = DM_FALSE;
  stHfIn.bDeferAfterTurn = DM_FALSE;
  ASSERT_EQ(bf_chat_handoff_trigger(&stHfIn, NULL, NULL), DM_BUSY);
  memset(&stHfWait, 0, sizeof(stHfWait));
  stHfWait.iPending = 1;
  stHfIn.bDeferAfterTurn = DM_TRUE;
  ASSERT_EQ(bf_chat_handoff_trigger(&stHfIn, on_handoff_cb, &stHfWait), DM_OK);
  ASSERT_EQ(stHfWait.iPending, 0);
  ASSERT_EQ(stHfWait.stOut.bDeferred, DM_TRUE);
  bf_chat_mailbox_release_launch(257, 257);
  ASSERT_EQ(bf_chat_mailbox_is_launch_reserved(257), DM_FALSE);
  ASSERT_EQ(exec_sql("DELETE FROM chat_msg WHERE conv_id=257;"), DM_OK);
  bf_chat__handoff_reset_state();
  return 0;
}

static int tc_bf725_03c4_phase2_commit_fail_recovery(void)
{
  wait_send_st stS;

  /* 03(c4) [J1223-233244 P1-1]: Real SQLite deferred-FK COMMIT failure rolls back turn,
   * keeps QUEUED + releases launch reservation, then bounded retry drains ONCE! */
  (void)reset_spy();
  ASSERT_EQ(exec_sql("DELETE FROM chat_turn WHERE conv_id=257; DELETE FROM chat_msg WHERE "
                     "conv_id=257;"),
            DM_OK);
  ASSERT_EQ(exec_sql("PRAGMA foreign_keys=ON;"
                     "CREATE TEMP TABLE IF NOT EXISTS _t_defer_p(id INTEGER PRIMARY KEY);"
                     "CREATE TEMP TABLE IF NOT EXISTS _t_defer_c("
                     "pid INTEGER REFERENCES _t_defer_p(id) DEFERRABLE INITIALLY DEFERRED);"
                     "CREATE TEMP TRIGGER trg_bf725_defer_fk AFTER INSERT ON chat_turn "
                     "WHEN NEW.conv_id=257 BEGIN INSERT INTO _t_defer_c(pid) VALUES(999999); END;"),
            DM_OK);
  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(send_msg(257, NULL, 257, "human", 0, "tc03-c4", "commit fail recover",
                     BF_DELIVERY_QUEUE, &stS),
            DM_OK);
  ASSERT_EQ(bf_chat_mailbox_is_launch_reserved(257), DM_FALSE);
  ASSERT_EQ(stS.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_STR_EQ(stS.stOut.acActualDeliveryMode, "queued");
  ASSERT_EQ(stS.stOut.i64TurnID, 0);
  ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_turn WHERE conv_id=257;"), 0);
  ASSERT_EQ(g_stSpy.u32DispCnt, 0u);
  ASSERT_EQ(exec_sql("DROP TRIGGER IF EXISTS temp.trg_bf725_defer_fk;"
                     "DROP TABLE IF EXISTS temp._t_defer_c;"
                     "DROP TABLE IF EXISTS temp._t_defer_p;"
                     "PRAGMA foreign_keys=OFF;"),
            DM_OK);
  pump_ms(150u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.i64LastBotID, 257);
  ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_turn WHERE conv_id=257;"), 1);
  ASSERT_EQ(finish_turn(g_stSpy.i64LastTurnID, 257, 257, "ok_c4", "done"), DM_OK);
  bf_chat_mailbox_reset();
  return 0;
}

static int tc_bf725_04_retiring_exits_abcd_and_retry(void)
{
  wait_send_st stQ1, stQ2, stAuto;
  bf_chat_handoff_trigger_in_st stIn;
  wait_handoff_st stW;

  (void)reset_spy();
  ASSERT_EQ(exec_sql("DELETE FROM chat_turn WHERE conv_id=100; DELETE FROM chat_msg WHERE "
                     "conv_id=100;"),
            DM_OK);

  /* 04(a): Exit A handoff_done_resume drains 2-msg backlog exactly once */
  g_stSpy.i64RetiringBotID = 10;
  ASSERT_EQ(send_msg(100, NULL, 10, "human", 0, "tc04-a1", "m1", BF_DELIVERY_QUEUE, &stQ1), DM_OK);
  ASSERT_EQ(send_msg(100, NULL, 10, "human", 0, "tc04-a2", "m2", BF_DELIVERY_QUEUE, &stQ2), DM_OK);
  ASSERT_EQ(stQ1.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(stQ2.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(g_stSpy.u32DispCnt, 0u);
  g_stSpy.i64RetiringBotID = 0;
  memset(&stIn, 0, sizeof(stIn));
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  stIn.i64BotID = 10;
  stIn.i64ConvID = 100;
  stIn.bManual = DM_TRUE;
  stIn.pcSelfSummaryOpt = "summary-a";
  ASSERT_EQ(bf_chat_handoff_trigger(&stIn, on_handoff_cb, &stW), DM_OK);
  pump_until(&stW.iPending, 2500u);
  pump_ms(30u);
  ASSERT_EQ(stW.iRc, DM_OK);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.u32LastFedCnt, 2u);
  ASSERT_EQ(finish_turn(g_stSpy.i64LastTurnID, 100, 10, "done4a", "done"), DM_OK);

  /* 04(c3) + (c5): Exit C sync failure (i64ConvID=0 DM_INVALID w/ bot>0) + transient DM_BUSY
   * triggers bounded 50ms sched_schedule retry and drains without new send! */
  g_stSpy.i64RetiringBotID = 10;
  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(send_msg(100, NULL, 10, "human", 0, "tc04-c1", "c1", BF_DELIVERY_QUEUE, &stQ1), DM_OK);
  ASSERT_EQ(send_msg(100, NULL, 10, "human", 0, "tc04-c2", "c2", BF_DELIVERY_QUEUE, &stQ2), DM_OK);
  g_stSpy.i64RetiringBotID = 0;
  /* Simulate transient busy overlap when Exit C fires */
  bf_chat_mailbox_mark_active(10, "bot_10", 555, "t555", 101, "local");
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64BotID = 10;
  stIn.i64ConvID = 0; /* triggers DM_INVALID Exit C */
  ASSERT_EQ(bf_chat_handoff_trigger(&stIn, NULL, NULL), DM_INVALID);
  ASSERT_EQ(g_stSpy.u32DispCnt, 0u);
  /* Clear transient busy -> 50ms sched_schedule retry auto-drains backlog! */
  bf_chat_mailbox_mark_idle(10, 555);
  pump_ms(120u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.u32LastFedCnt, 2u);
  ASSERT_EQ(finish_turn(g_stSpy.i64LastTurnID, 100, 10, "done4c", "done"), DM_OK);

  /* 04(e): Exit D abnormal ACP slot cleanup (slot index >= 64 inside BF_ACP_SLOT_MAX=256) */
  ASSERT_EQ(bf_api_acp_init(NULL), DM_OK);
  g_stAcpMgr.astSlots[80].bUsed = DM_TRUE;
  g_stAcpMgr.astSlots[80].i64BotID = 10;
  g_stAcpMgr.astSlots[80].i64ConvID = 100;
  g_stAcpMgr.astSlots[80].bSilentRetireTurn = DM_TRUE;
  {
    int64 ai64Ret[8];
    ASSERT_EQ(bf_acp_list_retiring_bots(ai64Ret, 8u), 1u);
    ASSERT_EQ(ai64Ret[0], 10);
  }
  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(send_msg(100, NULL, 10, "human", 0, "tc04-d1", "d1", BF_DELIVERY_QUEUE, &stQ1), DM_OK);
  ASSERT_EQ(stQ1.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(g_stSpy.u32DispCnt, 0u);
  bf_acp_handoff_slot_cleanup(&g_stAcpMgr.astSlots[80]);
  pump_ms(80u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(finish_turn(g_stSpy.i64LastTurnID, 100, 10, "done4d", "done"), DM_OK);
  g_stAcpMgr.astSlots[80].bUsed = DM_FALSE;
  bf_api_acp_fini();

  /* 04(g): delivery_mode=AUTO during retiring preserves BF-660 immediate preemption */
  (void)reset_spy();
  g_stSpy.i64RetiringBotID = 10;
  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(
      send_msg(100, NULL, 10, "human", 0, "tc04-g", "auto preempt", BF_DELIVERY_AUTO, &stAuto),
      DM_OK);
  ASSERT_EQ(stAuto.stOut.eQueueState, BF_QSTATE_DISPATCHED);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  g_stSpy.i64RetiringBotID = 0;
  ASSERT_EQ(finish_turn(stAuto.stOut.i64TurnID, 100, 10, "done4g", "done"), DM_OK);
  return 0;
}

static int tc_bf725_04b_retiring_exits_clean_circuit_cap_and_b(void)
{
  wait_send_st stQ;
  bf_chat_handoff_trigger_in_st stIn;
  wait_handoff_st stW;
  int64 i64Now = bf_now_utc_ms();

  /* 04(b): Exit A handoff_done (clean / skipSummary) drains queued backlog */
  (void)reset_spy();
  bf_chat__handoff_reset_state();
  ASSERT_EQ(exec_sql("DELETE FROM chat_turn WHERE conv_id=100; DELETE FROM chat_msg WHERE "
                     "conv_id=100;"),
            DM_OK);
  g_stSpy.i64RetiringBotID = 10;
  ASSERT_EQ(send_msg(100, NULL, 10, "human", 0, "tc04-b1", "clean-q", BF_DELIVERY_QUEUE, &stQ),
            DM_OK);
  ASSERT_EQ(stQ.stOut.eQueueState, BF_QSTATE_QUEUED);
  g_stSpy.i64RetiringBotID = 0;
  memset(&stIn, 0, sizeof(stIn));
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  stIn.i64BotID = 10;
  stIn.i64ConvID = 100;
  stIn.bManual = DM_TRUE;
  stIn.eMode = BF_CHAT_HANDOFF_MODE_CLEAN;
  stIn.bSkipSummary = DM_TRUE;
  ASSERT_EQ(bf_chat_handoff_trigger(&stIn, on_handoff_cb, &stW), DM_OK);
  pump_until(&stW.iPending, 2500u);
  pump_ms(40u);
  ASSERT_EQ(stW.iRc, DM_OK);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(finish_turn(g_stSpy.i64LastTurnID, 100, 10, "done4b", "done"), DM_OK);

  /* 04(c1): Exit C circuit-open drains queued backlog */
  g_stSpy.i64RetiringBotID = 10;
  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(send_msg(100, NULL, 10, "human", 0, "tc04-c1x", "circ-q", BF_DELIVERY_QUEUE, &stQ),
            DM_OK);
  g_stSpy.i64RetiringBotID = 0;
  g_astHandoffSlots[0].bUsed = DM_TRUE;
  g_astHandoffSlots[0].i64BotID = 10;
  g_astHandoffSlots[0].i64ConvID = 100;
  g_astHandoffSlots[0].bCircuitOpen = DM_TRUE;
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64BotID = 10;
  stIn.i64ConvID = 100;
  stIn.bManual = DM_FALSE;
  ASSERT_EQ(bf_chat_handoff_trigger(&stIn, NULL, NULL), DM_BUSY);
  pump_ms(40u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(finish_turn(g_stSpy.i64LastTurnID, 100, 10, "done4c1", "done"), DM_OK);

  /* 04(c2): Exit C hourly-cap drains queued backlog */
  bf_chat__handoff_reset_state();
  g_stSpy.i64RetiringBotID = 10;
  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(send_msg(100, NULL, 10, "human", 0, "tc04-c2x", "cap-q", BF_DELIVERY_QUEUE, &stQ),
            DM_OK);
  g_stSpy.i64RetiringBotID = 0;
  g_astHandoffSlots[0].bUsed = DM_TRUE;
  g_astHandoffSlots[0].i64BotID = 10;
  g_astHandoffSlots[0].i64ConvID = 100;
  g_astHandoffSlots[0].u32HourlyTsCnt = BF_CHAT_HANDOFF_HOURLY_CAP;
  g_astHandoffSlots[0].ai64HourlyTsMs[0] = i64Now;
  g_astHandoffSlots[0].ai64HourlyTsMs[1] = i64Now;
  g_astHandoffSlots[0].ai64HourlyTsMs[2] = i64Now;
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64BotID = 10;
  stIn.i64ConvID = 100;
  stIn.bManual = DM_FALSE;
  ASSERT_EQ(bf_chat_handoff_trigger(&stIn, NULL, NULL), DM_BUSY);
  pump_ms(40u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(finish_turn(g_stSpy.i64LastTurnID, 100, 10, "done4c2", "done"), DM_OK);

  /* 04(d): Exit B DB job failure drains queued backlog without stranding */
  bf_chat__handoff_reset_state();
  g_stSpy.i64RetiringBotID = 10;
  g_stSpy.u32DispCnt = 0u;
  ASSERT_EQ(send_msg(100, NULL, 10, "human", 0, "tc04-dx", "exitb-q", BF_DELIVERY_QUEUE, &stQ),
            DM_OK);
  g_stSpy.i64RetiringBotID = 0;
  ASSERT_EQ(exec_sql("CREATE TEMP TRIGGER trg_bf725_fail_exitb BEFORE INSERT ON chat_msg "
                     "WHEN NEW.conv_id=999999 BEGIN SELECT RAISE(ABORT,'inject_exit_b'); END;"),
            DM_OK);
  memset(&stIn, 0, sizeof(stIn));
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  stIn.i64BotID = 10;
  stIn.i64ConvID = 999999; /* temp trigger forces trigger_db_job error -> Exit B */
  stIn.bManual = DM_TRUE;
  ASSERT_EQ(bf_chat_handoff_trigger(&stIn, on_handoff_cb, &stW), DM_OK);
  pump_until(&stW.iPending, 2500u);
  ASSERT_EQ(exec_sql("DROP TRIGGER IF EXISTS temp.trg_bf725_fail_exitb;"), DM_OK);
  pump_ms(40u);
  ASSERT_TRUE(DM_OK != stW.iRc);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(finish_turn(g_stSpy.i64LastTurnID, 100, 10, "done4d2", "done"), DM_OK);
  bf_chat__handoff_reset_state();

  /* 04(f): bSilentRetireTurn=FALSE + bHandoffInFlight=TRUE holds QUEUE until Exit A drains */
  g_stSpy.i64RetiringBotID = 0;
  g_stSpy.u32DispCnt = 0u;
  g_astHandoffSlots[0].bUsed = DM_TRUE;
  g_astHandoffSlots[0].i64BotID = 10;
  g_astHandoffSlots[0].i64ConvID = 100;
  g_astHandoffSlots[0].bHandoffInFlight = DM_TRUE;
  ASSERT_EQ(send_msg(100, NULL, 10, "human", 0, "tc04-fx", "inflight-q", BF_DELIVERY_QUEUE, &stQ),
            DM_OK);
  ASSERT_EQ(stQ.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(stQ.stOut.i64TurnID, 0);
  ASSERT_EQ(g_stSpy.u32DispCnt, 0u);
  g_astHandoffSlots[0].bHandoffInFlight = DM_FALSE;
  bf_chat__retire_exit_drain(100, 10, "handoff_done");
  pump_ms(40u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(finish_turn(g_stSpy.i64LastTurnID, 100, 10, "done4f", "done"), DM_OK);
  bf_chat__handoff_reset_state();
  return 0;
}

static int tc_bf725_04c4_handoff_db_submit_busy(void)
{
  wait_send_st stQ1, stQ2;
  bf_chat_handoff_trigger_in_st stIn;
  db_block_ctx_st stBlk;
  uint32 u32I = 0u;
  int iFillRc = DM_OK;
  uint64 u64End = 0u;
  bool_t bEntered = DM_FALSE;

  /* 04(c4) [J1223-233244-3 P1-3]: Sync dm_db_submit DM_BUSY in bf_chat_handoff_trigger
   * clears bHandoffInFlight, frees summary/job, and schedules bounded retry draining BOTH msgs! */
  (void)reset_spy();
  bf_chat__handoff_reset_state();
  ASSERT_EQ(exec_sql("DELETE FROM chat_turn WHERE conv_id=100; DELETE FROM chat_msg WHERE "
                     "conv_id=100;"),
            DM_OK);
  g_stSpy.i64RetiringBotID = 10;
  ASSERT_EQ(send_msg(100, NULL, 10, "human", 0, "tc04-c4a", "c4a", BF_DELIVERY_QUEUE, &stQ1),
            DM_OK);
  ASSERT_EQ(send_msg(100, NULL, 10, "human", 0, "tc04-c4b", "c4b", BF_DELIVERY_QUEUE, &stQ2),
            DM_OK);
  ASSERT_EQ(stQ1.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(stQ2.stOut.eQueueState, BF_QSTATE_QUEUED);
  g_stSpy.i64RetiringBotID = 0;
  ASSERT_EQ(g_stSpy.u32DispCnt, 0u);

  memset(&stBlk, 0, sizeof(stBlk));
  ASSERT_EQ(dm_mutex_init(&stBlk.stMtx), DM_OK);
  stBlk.u32Pending = 1u;
  ASSERT_EQ(dm_db_submit(db_blocker_job, db_block_done, &stBlk), DM_OK);
  u64End = (uint64)bf_now_mono_ms() + 1000u;
  while ((DM_FALSE == bEntered) && ((uint64)bf_now_mono_ms() < u64End))
  {
    dm_sleep(1u);
    dm_mutex_lock(&stBlk.stMtx);
    bEntered = stBlk.bEntered;
    dm_mutex_unlock(&stBlk.stMtx);
  }
  ASSERT_EQ(bEntered, DM_TRUE);
  for (u32I = 0u; u32I <= (DM_DB_QUEUE_MAX + 4u); u32I++)
  {
    iFillRc = dm_db_submit(db_noop_job, db_block_done, &stBlk);
    if (DM_OK != iFillRc)
    {
      break;
    }
    stBlk.u32Pending++;
  }
  ASSERT_EQ(iFillRc, DM_BUSY);

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64BotID = 10;
  stIn.i64ConvID = 100;
  stIn.bManual = DM_TRUE;
  stIn.pcSelfSummaryOpt = "summary-c4";
  ASSERT_EQ(bf_chat_handoff_trigger(&stIn, NULL, NULL), DM_BUSY);
  ASSERT_EQ(bf_chat_is_bot_handoff_busy(10), DM_FALSE);
  ASSERT_EQ(g_stSpy.u32DispCnt, 0u);

  dm_mutex_lock(&stBlk.stMtx);
  stBlk.bRelease = DM_TRUE;
  dm_mutex_unlock(&stBlk.stMtx);
  u64End = (uint64)bf_now_mono_ms() + 2500u;
  while ((stBlk.u32Pending > 0u) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  dm_mutex_destroy(&stBlk.stMtx);
  ASSERT_EQ(stBlk.u32Pending, 0u);
  pump_ms(150u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.u32LastFedCnt, 2u);
  ASSERT_EQ(g_stSpy.i64LastBotID, 10);
  ASSERT_EQ(finish_turn(g_stSpy.i64LastTurnID, 100, 10, "done4c4", "done"), DM_OK);
  bf_chat__handoff_reset_state();
  return 0;
}

static int tc_bf725_05_06_bf674_and_promote(void)
{
  wait_send_st stBot, stH1, stH2, stH3, stSys;
  wait_promote_st stProm;

  (void)reset_spy();
  /* TC-BF725-05: BF-674 regression guard */
  ASSERT_EQ(send_msg(101, NULL, 10, "bot", 11, "tc05-b", "dm_bot", BF_DELIVERY_AUTO, &stBot),
            DM_OK);
  ASSERT_EQ(send_msg(100, NULL, 10, "human", 0, "tc05-auto", "a", BF_DELIVERY_AUTO, &stH1), DM_OK);
  ASSERT_EQ(stH1.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(send_msg(100, NULL, 10, "human", 0, "tc05-steer", "s", BF_DELIVERY_STEER, &stH2),
            DM_OK);
  ASSERT_EQ(stH2.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(send_msg(101, NULL, 10, "system", 0, "tc05-sys", "sys", BF_DELIVERY_INTERRUPT, &stSys),
            DM_OK);
  ASSERT_EQ(stSys.stOut.eQueueState, BF_QSTATE_SENT);
  ASSERT_EQ(g_stSpy.u32InterruptCnt, 0u);
  ASSERT_EQ(send_msg(100, NULL, 10, "human", 0, "tc05-int", "now", BF_DELIVERY_INTERRUPT, &stH3),
            DM_OK);
  ASSERT_STR_EQ(stH3.stOut.acActualDeliveryMode, "interrupted");
  ASSERT_EQ(g_stSpy.u32InterruptCnt, 1u);
  ASSERT_EQ(g_stSpy.bLastInterruptResumeOld, DM_TRUE);
  bf_chat_mailbox_clear_preempt(10, 100);
  ASSERT_EQ(finish_turn(stBot.stOut.i64TurnID, 101, 10, "done5", "done"), DM_OK);
  if (g_stSpy.i64LastTurnID > 0)
  {
    (void)finish_turn(g_stSpy.i64LastTurnID, g_stSpy.i64LastConvID, 10, "drain5", "done");
  }

  /* TC-BF725-06: Follower->Primary proxy delivery_mode="queue" & RPC sender_type="system" reject
   * + 5937 chat.msg.promote promotes queued msg cleanly */
  {
    dm_json_doc_t *pstDoc = NULL;
    bf_chat_msg_send_in_st stParsed;
    int64 i64IdxC = 0, i64IdxB = 0;
    int iJErr = 0;
    const char *pcPeerQ = "{\"conv_uid\":\"conv_dm_h_10\",\"text\":\"from follower\","
                          "\"delivery_mode\":\"queue\"}";
    const char *pcSysRej = "{\"conv_id\":100,\"sender_type\":\"system\",\"text\":\"nope\","
                           "\"delivery_mode\":\"interrupt\"}";
    const char *pcUnknown = "{\"conv_id\":100,\"text\":\"unk\",\"delivery_mode\":\"bogus\"}";
    pstDoc = dm_json_read(pcPeerQ, strlen(pcPeerQ), 0u, &iJErr);
    ASSERT_TRUE(NULL != pstDoc);
    ASSERT_EQ(bf__rpc_proxy_chat_parse_send_in(DM_ROLE_PEER, dm_json_doc_root(pstDoc), &stParsed,
                                               &i64IdxC, &i64IdxB),
              DM_OK);
    ASSERT_EQ(stParsed.eDeliveryMode, BF_DELIVERY_QUEUE);
    ASSERT_STR_EQ(stParsed.acConvUID, "conv_dm_h_10");
    dm_json_doc_free(pstDoc);
    pstDoc = dm_json_read(pcSysRej, strlen(pcSysRej), 0u, &iJErr);
    ASSERT_TRUE(NULL != pstDoc);
    ASSERT_EQ(bf__rpc_proxy_chat_parse_send_in(DM_ROLE_UI, dm_json_doc_root(pstDoc), &stParsed,
                                               &i64IdxC, &i64IdxB),
              DM_INVALID);
    dm_json_doc_free(pstDoc);
    pstDoc = dm_json_read(pcUnknown, strlen(pcUnknown), 0u, &iJErr);
    ASSERT_TRUE(NULL != pstDoc);
    ASSERT_EQ(bf__rpc_proxy_chat_parse_send_in(DM_ROLE_UI, dm_json_doc_root(pstDoc), &stParsed,
                                               &i64IdxC, &i64IdxB),
              DM_OK);
    ASSERT_EQ(stParsed.eDeliveryMode, BF_DELIVERY_AUTO);
    dm_json_doc_free(pstDoc);
  }
  bf_chat_mailbox_reset();
  bf_chat__cache_set_active_turn(10, 0, 0);
  ASSERT_EQ(exec_sql("DELETE FROM chat_turn WHERE bot_id=10; DELETE FROM chat_msg WHERE "
                     "conv_id IN (100,101);"),
            DM_OK);
  bf_chat_mailbox_mark_active(10, "bot_10", 666, "t666", 101, "local");
  ASSERT_EQ(send_msg(100, NULL, 10, "human", 0, "tc06-q", "promote me", BF_DELIVERY_QUEUE, &stH1),
            DM_OK);
  ASSERT_EQ(stH1.stOut.eQueueState, BF_QSTATE_QUEUED);
  bf_chat_mailbox_mark_idle(10, 666);
  memset(&stProm, 0, sizeof(stProm));
  stProm.iPending = 1;
  ASSERT_EQ(bf_chat_msg_promote(100, stH1.stOut.i64MsgID, NULL, NULL, on_promote_cb, &stProm),
            DM_OK);
  pump_until(&stProm.iPending, 2500u);
  ASSERT_EQ(stProm.iRc, DM_OK);
  ASSERT_STR_EQ(stProm.stOut.acAction, "dispatched");
  if (stProm.stOut.i64TurnID > 0)
  {
    ASSERT_EQ(finish_turn(stProm.stOut.i64TurnID, 100, 10, "done6", "done"), DM_OK);
  }
  return 0;
}

static int tc_bf725_07_offline_dev_probe_and_drain(void)
{
  wait_send_st stOff1, stOff2, stOff3, stDup;
  bf_push_presence_set_st stSet;
  uint32 u32I = 0u;

  /* TC-BF725-07 [J1223-233244-2 P1-2]: Complete offline exec device coverage incl. >64 devices
   * bDevSnapTruncated, dup-5910 live probe, offline drain probe, and online recovery drain! */
  for (u32I = 0u; u32I < 70u; u32I++)
  {
    char acDev[32];
    (void)snprintf(acDev, sizeof(acDev), "dev_fill_%u", (unsigned)u32I);
    memset(&stSet, 0, sizeof(stSet));
    stSet.i64BotID = (int64)(6000u + u32I);
    stSet.eState = BF_BOT_ST_STREAMING;
    stSet.i64ActiveTurnID = (int64)(7000u + u32I);
    stSet.pcExecDeviceID = acDev;
    ASSERT_EQ(push_presence_set_remote("peer_dev", 1u, (uint64)(u32I + 1u), &stSet), DM_OK);
  }
  {
    static bf_chat_rt_snap_st s_stSnap;
    bool_t bDevFound = DM_TRUE;
    memset(&s_stSnap, 0, sizeof(s_stSnap));
    bf_chat__snap_capture(&s_stSnap, 0);
    ASSERT_EQ(s_stSnap.u32DevCount, BF_CHAT_DEV_SNAP_MAX);
    ASSERT_EQ(s_stSnap.bDevSnapTruncated, DM_TRUE);
    (void)bf_chat__snap_dev_online_ex(&s_stSnap, "dev_uncached_99", &bDevFound);
    ASSERT_EQ(bDevFound, DM_FALSE);
  }
  bf_str_copy(g_stSpy.acOfflineDev, sizeof(g_stSpy.acOfflineDev), "dev_uncached_99");
  ASSERT_EQ(exec_sql("DELETE FROM chat_turn WHERE conv_id=258; DELETE FROM chat_msg WHERE "
                     "conv_id=258;"),
            DM_OK);
  g_stSpy.u32DispCnt = 0u;
  g_stSpy.u32InterruptCnt = 0u;
  ASSERT_EQ(send_msg(258, NULL, 258, "human", 0, "tc07-q", "off q", BF_DELIVERY_QUEUE, &stOff1),
            DM_OK);
  ASSERT_EQ(stOff1.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(stOff1.stOut.bExecDeviceOffline, DM_TRUE);
  ASSERT_EQ(stOff1.stOut.i64TurnID, 0);
  ASSERT_EQ(send_msg(258, NULL, 258, "human", 0, "tc07-a", "off a", BF_DELIVERY_AUTO, &stOff2),
            DM_OK);
  ASSERT_EQ(stOff2.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(stOff2.stOut.bExecDeviceOffline, DM_TRUE);
  ASSERT_EQ(stOff2.stOut.i64TurnID, 0);
  ASSERT_EQ(send_msg(258, NULL, 258, "human", 0, "tc07-i", "off i", BF_DELIVERY_INTERRUPT, &stOff3),
            DM_OK);
  ASSERT_EQ(stOff3.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(stOff3.stOut.bExecDeviceOffline, DM_TRUE);
  ASSERT_EQ(stOff3.stOut.i64TurnID, 0);
  ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_turn WHERE conv_id=258;"), 0);
  ASSERT_EQ(g_stSpy.u32DispCnt, 0u);
  ASSERT_EQ(g_stSpy.u32InterruptCnt, 0u);

  /* (a) Same-ID dup "tc07-q" under astDevs truncation probes live offline accurately */
  ASSERT_EQ(send_msg(258, NULL, 258, "human", 0, "tc07-q", "off q", BF_DELIVERY_QUEUE, &stDup),
            DM_OK);
  ASSERT_EQ(stDup.stOut.bDedupHit, DM_TRUE);
  ASSERT_EQ(stDup.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ(stDup.stOut.bExecDeviceOffline, DM_TRUE);
  ASSERT_EQ(stDup.stOut.i64TurnID, 0);

  /* (b) Retire drain while offline probes live -> BF_CHAT_E_EXEC_OFFLINE, 0 turns & 0 dispatch */
  bf_chat__retire_exit_drain(258, 258, "handoff_done");
  pump_ms(120u);
  ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_turn WHERE conv_id=258;"), 0);
  ASSERT_EQ(g_stSpy.u32DispCnt, 0u);

  /* (c) Bring dev_uncached_99 online & trigger drain -> probes online, forces snap, drains ONCE */
  g_stSpy.acOfflineDev[0] = '\0';
  bf_chat__retire_exit_drain(258, 258, "handoff_done");
  pump_ms(120u);
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(g_stSpy.i64LastBotID, 258);
  ASSERT_EQ(finish_turn(g_stSpy.i64LastTurnID, 258, 258, "done7", "done"), DM_OK);
  (void)push_presence_clear_peer("peer_dev");
  return 0;
}

static int tc_bf725_07b_promote_cached_offline_overflow(void)
{
  static bf_chat_rt_snap_st s_stSnap;
  wait_send_st stQ;
  wait_promote_st stProm;
  bf_push_presence_set_st stSet;
  uint32 u32I = 0u;

  /* TC-BF725-07b [R1224-002103]: RPC 5937 promote must never evict cached idle offline bot
   * under 70 STREAMING filler devices, and must still dispatch cleanly once back online! */
  (void)reset_spy();
  ASSERT_EQ(exec_sql("DELETE FROM chat_turn WHERE conv_id=257; DELETE FROM chat_msg WHERE "
                     "conv_id=257;"),
            DM_OK);
  bf_chat__cache_remove(1000);
  bf_chat__cache_upsert(257, "bot_257", 1, "dev_257", 1, "codex");
  bf_str_copy(g_stSpy.acOfflineDev, sizeof(g_stSpy.acOfflineDev), "dev_257");
  for (u32I = 0u; u32I < 70u; u32I++)
  {
    char acDev[32];
    (void)snprintf(acDev, sizeof(acDev), "dev_fill_%u", (unsigned)u32I);
    memset(&stSet, 0, sizeof(stSet));
    stSet.i64BotID = (int64)(6000u + u32I);
    stSet.eState = BF_BOT_ST_STREAMING;
    stSet.i64ActiveTurnID = (int64)(7000u + u32I);
    stSet.pcExecDeviceID = acDev;
    ASSERT_EQ(push_presence_set_remote("peer_dev", 1u, (uint64)(u32I + 1u), &stSet), DM_OK);
  }
  {
    bool_t bDevFound = DM_FALSE;
    memset(&s_stSnap, 0, sizeof(s_stSnap));
    bf_chat__snap_capture(&s_stSnap, 0);
    ASSERT_EQ(s_stSnap.u32DevCount, BF_CHAT_DEV_SNAP_MAX);
    ASSERT_EQ(s_stSnap.bDevSnapTruncated, DM_TRUE);
    ASSERT_EQ(bf_chat__snap_dev_online_ex(&s_stSnap, "dev_257", &bDevFound), DM_FALSE);
    ASSERT_EQ(bDevFound, DM_TRUE);
  }
  ASSERT_EQ(send_msg(257, NULL, 257, "human", 0, "tc07b-q", "off promote", BF_DELIVERY_QUEUE, &stQ),
            DM_OK);
  ASSERT_EQ(stQ.stOut.eQueueState, BF_QSTATE_QUEUED);
  g_stSpy.u32DispCnt = 0u;
  memset(&stProm, 0, sizeof(stProm));
  stProm.iPending = 1;
  ASSERT_EQ(bf_chat_msg_promote(257, stQ.stOut.i64MsgID, NULL, NULL, on_promote_cb, &stProm),
            DM_OK);
  pump_until(&stProm.iPending, 2500u);
  ASSERT_EQ(stProm.iRc, BF_CHAT_E_EXEC_OFFLINE);
  ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_turn WHERE conv_id=257;"), 0);
  ASSERT_EQ(g_stSpy.u32DispCnt, 0u);
  ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_msg WHERE conv_id=257 AND queue_state='QUEUED';"),
            1);
  /* Bring dev_257 online WHILE all 70 STREAMING fillers stay active -> promote succeeds! */
  g_stSpy.acOfflineDev[0] = '\0';
  memset(&stProm, 0, sizeof(stProm));
  stProm.iPending = 1;
  ASSERT_EQ(bf_chat_msg_promote(257, stQ.stOut.i64MsgID, NULL, NULL, on_promote_cb, &stProm),
            DM_OK);
  pump_until(&stProm.iPending, 2500u);
  ASSERT_EQ(stProm.iRc, DM_OK);
  ASSERT_STR_EQ(stProm.stOut.acAction, "dispatched");
  ASSERT_EQ(g_stSpy.u32DispCnt, 1u);
  ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_turn WHERE conv_id=257;"), 1);
  ASSERT_EQ(finish_turn(stProm.stOut.i64TurnID, 257, 257, "done7b", "done"), DM_OK);
  (void)push_presence_clear_peer("peer_dev");
  return 0;
}

int main(void)
{
  char acDir[256], acDb[320];
  bf_biz_workspace_hooks_st stWs = {
      .pcLocalDeviceID = "local", .pcLocalOs = dm_os_platform_tag(), .pcBackupDir = acDir};
  bf_biz_chat_hooks_st stHooks = {.pcLocalDeviceID = "local", .u32QueueMaxPerConv = 16u};
  size_t uLeaked = 0u;
  int iRc = 0;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  (void)snprintf(acDir, sizeof(acDir), "/tmp/bf725_test_%u", (unsigned)dm_os_getpid());
  (void)dm_fs_rm_rf(acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0755u), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/chat.db", acDir);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(
      bf_svc_sync_init(&(bf_svc_sync_opt_st){.pcLocalDeviceID = "local", .u32DebounceMs = 50u}),
      DM_OK);
  bf_ws_wire_default_hooks(&stWs);
  ASSERT_EQ(bf_biz_workspace_init(&stWs), DM_OK);
  bf_chat_wire_default_hooks(&stHooks);
  stHooks.pfIsDeviceOnline = spy_dev_online;
  stHooks.pfCanSteer = spy_can_steer;
  stHooks.pfOnDispatch = spy_on_dispatch;
  stHooks.pfOnSteer = spy_on_steer;
  stHooks.pfOnInterruptAndSend = spy_on_interrupt;
  stHooks.pfFlushPartial = spy_flush_partial;
  ASSERT_EQ(bf_biz_chat_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);
  ASSERT_EQ(seed_base_entities(), 0);

  if (0 == iRc)
    iRc = tc_bf725_01_same_conv_queue_no_steer();
  if (0 == iRc)
    iRc = tc_bf725_02_cross_conv_dm_bot_to_dm_human();
  if (0 == iRc)
    iRc = tc_bf725_03_overflow_truncation_and_dual_p1();
  if (0 == iRc)
    iRc = tc_bf725_03b_phase2_fail_and_late_race();
  if (0 == iRc)
    iRc = tc_bf725_03c4_phase2_commit_fail_recovery();
  if (0 == iRc)
    iRc = tc_bf725_04_retiring_exits_abcd_and_retry();
  if (0 == iRc)
    iRc = tc_bf725_04b_retiring_exits_clean_circuit_cap_and_b();
  if (0 == iRc)
    iRc = tc_bf725_04c4_handoff_db_submit_busy();
  if (0 == iRc)
    iRc = tc_bf725_05_06_bf674_and_promote();
  if (0 == iRc)
    iRc = tc_bf725_07_offline_dev_probe_and_drain();
  if (0 == iRc)
    iRc = tc_bf725_07b_promote_cached_offline_overflow();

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

  if (0 != iRc)
  {
    (void)fprintf(stderr, "[FAIL] test_bf725_queue_mode_no_preempt rc=%d\n", iRc);
    return 1;
  }
  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
    (void)fprintf(stderr, "[FAIL] leaked_bytes=%zu\n", uLeaked);
    return 1;
  }
  (void)printf("[ALL PASS] test_bf725_queue_mode_no_preempt (leaked_bytes=0)\n");
  return 0;
}
