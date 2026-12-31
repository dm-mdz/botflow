/**
 ******************************************************************************
 * @file    test_bf1162_dm_human_queue_priority.c
 * @brief   P0 BF-1162 unit tests:
 *          1. Exact live repro: busy dm_bot turn + 3 dm_human QUEUED msgs +
 *             botflow_chat_send(bot->dm_human) + competing dm_bot wake ->
 *             dm_human drains FIRST on turn finish, emits TOPIC_MSG
 *             msg_dispatched w/ all 3 fed_msg_ids, 0 stranded QUEUED rows;
 *          2. Incoming dm_bot send when idle bot has pending dm_human QUEUED ->
 *             dm_bot yields to QUEUED & dm_human drains FIRST;
 *          3. Turn finishing with status='error' still drains dm_human QUEUED
 *             while NEVER draining dm_bot QUEUED (no bot-to-bot error loop);
 *          4. Promote-from-QUEUED (BF_DELIVERY_QUEUE on idle bot) emits
 *             TOPIC_MSG msg_dispatched w/ exact fed_msg_ids, fed_turn_id & turn_uid.
 ******************************************************************************
 */

#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void bf_svc_push_set_mono_ms(dm_in uint64 u64NowMonoMs);

#define T_CHECK(expr)                                                                              \
  do                                                                                               \
  {                                                                                                \
    if (!(expr))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

typedef struct sync_job_wrap
{
  dm_db_job_fn pfInner;
  void *pvInner;
  int iPending;
  int iRc;
} sync_job_wrap_st;

typedef struct wait_send
{
  int iPending;
  int iRc;
  bf_chat_msg_send_out_st stOut;
} wait_send_st;

typedef struct wait_id
{
  int iPending;
  int iRc;
  int64 i64ID;
} wait_id_st;

typedef struct wait_wake
{
  int iPending;
  int iRc;
  bf_chat_wake_res_st stRes;
} wait_wake_st;

typedef struct disp_rec
{
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TurnID;
  uint32 u32FedCount;
  int64 ai64Fed[8];
  char acTurnUID[128];
} disp_rec_st;

static disp_rec_st g_astDisp[16];
static uint32 g_u32DispCnt = 0u;
static char g_aacPushDispatched[16][1024];
static uint32 g_u32PushDispatchedCnt = 0u;

static void pump_until(dm_in const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void on_wait_timer(dm_io dm_timer_st *pstTmr)
{
  bool_t *pbDone = (bool_t *)pstTmr->data;
  if (NULL != pbDone)
  {
    *pbDone = DM_TRUE;
  }
}

static void on_wait_closed(dm_io dm_handle_st *pstH)
{
  bool_t *pbClosed = (bool_t *)pstH->data;
  if (NULL != pbClosed)
  {
    *pbClosed = DM_TRUE;
  }
}

static void drain_loop_ms(dm_in uint32 u32MaxMs, dm_in uint32 u32WantDispatches)
{
  dm_timer_st stTmr;
  bool_t bTimedOut = DM_FALSE;
  bool_t bClosed = DM_FALSE;

  memset(&stTmr, 0, sizeof(stTmr));
  T_CHECK(0 == dm_timer_init(dm_default_loop(), &stTmr));
  stTmr.data = &bTimedOut;
  T_CHECK(0 == dm_timer_start(&stTmr, on_wait_timer, u32MaxMs, 0u));
  while (DM_FALSE == bTimedOut)
  {
    if ((u32WantDispatches > 0u) && (g_u32DispCnt >= u32WantDispatches))
    {
      break;
    }
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  (void)dm_timer_stop(&stTmr);
  stTmr.data = &bClosed;
  dm_close((dm_handle_st *)&stTmr, on_wait_closed);
  while (DM_FALSE == bClosed)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static int sync_job_tramp(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sync_job_wrap_st *pstJ = (sync_job_wrap_st *)pvU;
  return pstJ->pfInner(pstDb, pstJ->pvInner);
}

static void sync_job_done(dm_in int iRc, dm_io void *pvU)
{
  sync_job_wrap_st *pstJ = (sync_job_wrap_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPending--;
}

static int exec_db_job(dm_in dm_db_job_fn pfJob, dm_io void *pvCtx)
{
  sync_job_wrap_st stWrap;
  memset(&stWrap, 0, sizeof(stWrap));
  stWrap.pfInner = pfJob;
  stWrap.pvInner = pvCtx;
  stWrap.iPending = 1;
  T_CHECK(DM_OK == dm_db_submit(sync_job_tramp, sync_job_done, &stWrap));
  pump_until(&stWrap.iPending);
  return stWrap.iRc;
}

static int exec_sql_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  return dm_db_exec(pstDb, (const char *)pvU);
}

static void exec_sql(dm_in const char *pcSql)
{
  T_CHECK(DM_OK == exec_db_job(exec_sql_job, (void *)pcSql));
}

typedef struct scalar_q
{
  const char *pcSql;
  int64 i64Val;
} scalar_q_st;

static int scalar_q_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  scalar_q_st *pstQ = (scalar_q_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstQ->pcSql, &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    pstQ->i64Val = dm_db_col_int64(pstS, 0);
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static int64 query_i64(dm_in const char *pcSql)
{
  scalar_q_st stQ = {pcSql, 0};
  T_CHECK(DM_OK == exec_db_job(scalar_q_job, &stQ));
  return stQ.i64Val;
}

static void on_send_cb(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut, dm_io void *pvU)
{
  wait_send_st *pstW = (wait_send_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending--;
}

static void on_id_cb(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid, dm_io void *pvU)
{
  wait_id_st *pstW = (wait_id_st *)pvU;
  (void)pcUid;
  pstW->iRc = iRc;
  pstW->i64ID = i64ID;
  pstW->iPending--;
}

static void on_wake_cb(dm_in int iRc, dm_in const bf_chat_wake_res_st *pstRes, dm_io void *pvU)
{
  wait_wake_st *pstW = (wait_wake_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstRes)
  {
    pstW->stRes = *pstRes;
  }
  pstW->iPending--;
}

static void hook_on_dispatch(dm_in const bf_chat_dispatch_out_st *pstOut, dm_io void *pvU)
{
  uint32 u32I = 0u;
  (void)pvU;
  if ((NULL == pstOut) || (g_u32DispCnt >= 16u))
  {
    return;
  }
  {
    disp_rec_st *pstR = &g_astDisp[g_u32DispCnt++];
    memset(pstR, 0, sizeof(*pstR));
    pstR->i64ConvID = pstOut->i64ConvID;
    pstR->i64BotID = pstOut->i64BotID;
    pstR->i64TurnID = pstOut->i64TurnID;
    pstR->u32FedCount = pstOut->u32FedCount;
    bf_str_copy(pstR->acTurnUID, sizeof(pstR->acTurnUID), pstOut->acTurnUID);
    for (u32I = 0u; (u32I < pstOut->u32FedCount) && (u32I < 8u); u32I++)
    {
      pstR->ai64Fed[u32I] = pstOut->ai64FedMsgIDs[u32I];
    }
  }
}

static bool_t hook_dev_online(dm_in const char *pcDevID, dm_io void *pvU)
{
  (void)pcDevID;
  (void)pvU;
  return DM_TRUE;
}

static int hook_on_push(dm_in uint16 u16TopicID, dm_in const char *pcKey, dm_in const char *pcJson,
                        dm_in uint32 u32Len, dm_io void *pvU)
{
  (void)pcKey;
  (void)u32Len;
  (void)pvU;
  if ((BF_CHAT_TOPIC_MSG == u16TopicID) && (NULL != pcJson) &&
      (NULL != strstr(pcJson, "\"event\":\"msg_dispatched\"")) && (g_u32PushDispatchedCnt < 16u))
  {
    bf_str_copy(g_aacPushDispatched[g_u32PushDispatchedCnt++], sizeof(g_aacPushDispatched[0]),
                pcJson);
  }
  return DM_OK;
}

static void reset_captures(void)
{
  g_u32DispCnt = 0u;
  g_u32PushDispatchedCnt = 0u;
  memset(g_astDisp, 0, sizeof(g_astDisp));
  memset(g_aacPushDispatched, 0, sizeof(g_aacPushDispatched));
}

static void finish_turn_sync(dm_in int64 i64TurnID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                             dm_in const char *pcStatus)
{
  wait_id_st stW;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  T_CHECK(DM_OK == bf_chat_turn_finish(i64TurnID, i64ConvID, i64BotID, "done reply", "{}", pcStatus,
                                       on_id_cb, &stW));
  pump_until(&stW.iPending);
  T_CHECK(DM_OK == stW.iRc);
}

static bf_chat_msg_send_out_st send_msg_sync(dm_in int64 i64ConvID, dm_in const char *pcSenderType,
                                             dm_in int64 i64SenderBotID, dm_in const char *pcBody,
                                             dm_in bf_chat_delivery_mode_en eMode)
{
  bf_chat_msg_send_in_st stIn;
  wait_send_st stW;
  memset(&stIn, 0, sizeof(stIn));
  memset(&stW, 0, sizeof(stW));
  stIn.i64ConvID = i64ConvID;
  stIn.pcSenderType = pcSenderType;
  stIn.i64SenderBotID = i64SenderBotID;
  stIn.pcBodyText = pcBody;
  stIn.eDeliveryMode = eMode;
  stW.iPending = 1;
  T_CHECK(DM_OK == bf_chat_msg_send(&stIn, on_send_cb, &stW));
  pump_until(&stW.iPending);
  T_CHECK(DM_OK == stW.iRc);
  return stW.stOut;
}

static void setup_env(dm_out char *pcTmpDir, dm_in size_t uCap)
{
  char acDbPath[512];
  bf_biz_chat_hooks_st stHooks;
  const char *pcBase = getenv("TMPDIR");
  if ((NULL == pcBase) || ('\0' == pcBase[0]))
  {
    pcBase = "/tmp";
  }
  (void)snprintf(pcTmpDir, uCap, "%s/bf1162_ut_%llu", pcBase, (unsigned long long)dm_hrtime());
  T_CHECK(DM_OK == dm_fs_mkdir_p(pcTmpDir, 0755));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/core.db", pcTmpDir);

  dm_set_init_phase(DM_TRUE);
  T_CHECK(DM_OK == dm_db_open(acDbPath));
  bf_svc_push_set_mono_ms(1000000u);
  T_CHECK(DM_OK == bf_svc_push_init(NULL));
  T_CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  T_CHECK(DM_OK == bf_biz_workspace_init(NULL));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcLocalDeviceID = "dev_primary";
  stHooks.pfOnDispatch = hook_on_dispatch;
  stHooks.pfIsDeviceOnline = hook_dev_online;
  stHooks.pfPushEmit = hook_on_push;
  T_CHECK(DM_OK == bf_biz_chat_init(&stHooks));
  dm_set_init_phase(DM_FALSE);

  {
    int64 i64Now = bf_now_utc_ms();
    char acSql[1536];
    (void)snprintf(
        acSql, sizeof(acSql),
        "INSERT INTO chat_proj (id,proj_uid,name,stage,description,stages_json,created_ms,"
        "updated_ms) VALUES (1,'proj_1','P1','S4','','[]',%lld,%lld);"
        "INSERT INTO chat_bot (id,bot_uid,proj_id,name,exec_device_id,bind_epoch,created_ms,"
        "updated_ms) VALUES "
        "(10,'bot_10',1,'Director','dev_primary',1,%lld,%lld),"
        "(20,'bot_20',1,'Worker','dev_primary',1,%lld,%lld);"
        "INSERT INTO chat_bot_device_binding (bot_id,device_id,vendor,updated_ms) VALUES "
        "(10,'dev_primary','agy',%lld),(20,'dev_primary','agy',%lld);"
        "INSERT INTO chat_conv (id,conv_uid,proj_id,kind,title,dissolved,created_ms,updated_ms) "
        "VALUES "
        "(100,'conv_dm_human',1,'dm_human','BossDM',0,%lld,%lld),"
        "(200,'conv_dm_bot',1,'dm_bot','BotPeerDM',0,%lld,%lld);"
        "INSERT INTO chat_conv_member (conv_id,bot_id,joined_ms) VALUES "
        "(100,10,%lld),(200,10,%lld),(200,20,%lld);",
        (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
        (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
        (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
        (long long)i64Now, (long long)i64Now, (long long)i64Now);
    exec_sql(acSql);
  }
}

static void teardown_env(dm_in const char *pcTmpDir)
{
  bf_chat_boot_resume_cancel();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  dm_db_close();
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  (void)dm_fs_rm_rf(pcTmpDir);
}

/* === TC-1: Exact live repro (busy dm_bot + 3 dm_human QUEUED + bot->dm_human + competing wake) ===
 */
static void tc_01_live_repro_busy_dm_bot_and_3_dm_human_queued(void)
{
  bf_chat_msg_send_out_st stDmBotTurn;
  bf_chat_msg_send_out_st stH1, stH2, stH3;
  bf_chat_wake_req_st stWakeReq;
  wait_wake_st stWake;
  char acWantIds[128];
  char acWantTurn[64];

  reset_captures();
  /* 1) Bot 10 starts an active dm_bot turn in conv 200 */
  stDmBotTurn = send_msg_sync(200, "bot", 20, "worker ping 1", BF_DELIVERY_INTERRUPT);
  T_CHECK(stDmBotTurn.i64TurnID > 0);
  T_CHECK(1u == g_u32DispCnt);
  T_CHECK(200 == g_astDisp[0].i64ConvID);

  /* 2) Human queues 3 messages in dm_human (conv 100) while bot 10 is busy */
  stH1 = send_msg_sync(100, "human", 0, "human queued 1", BF_DELIVERY_QUEUE);
  stH2 = send_msg_sync(100, "human", 0, "human queued 2", BF_DELIVERY_QUEUE);
  stH3 = send_msg_sync(100, "human", 0, "human queued 3", BF_DELIVERY_QUEUE);
  T_CHECK(BF_QSTATE_QUEUED == stH1.eQueueState);
  T_CHECK(BF_QSTATE_QUEUED == stH2.eQueueState);
  T_CHECK(BF_QSTATE_QUEUED == stH3.eQueueState);
  T_CHECK(3 ==
          query_i64("SELECT COUNT(1) FROM chat_msg WHERE conv_id=100 AND queue_state='QUEUED';"));

  /* 3) Bot 10 sends a direct reply into dm_human (botflow_chat_send conv_id=100) */
  memset(&stWakeReq, 0, sizeof(stWakeReq));
  memset(&stWake, 0, sizeof(stWake));
  stWakeReq.i64ConvID = 100;
  stWakeReq.i64SenderBotID = 10;
  stWakeReq.pcSenderType = "bot";
  stWakeReq.pcBodyText = "progress update to boss";
  stWake.iPending = 1;
  T_CHECK(DM_OK == bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWake));
  pump_until(&stWake.iPending);
  T_CHECK(DM_OK == stWake.iRc);

  /* 4) Competing dm_bot wake arrives for bot 10 while busy */
  memset(&stWakeReq, 0, sizeof(stWakeReq));
  memset(&stWake, 0, sizeof(stWake));
  stWakeReq.i64ConvID = 200;
  stWakeReq.i64SenderBotID = 20;
  stWakeReq.pcSenderType = "bot";
  stWakeReq.pcBodyText = "competing dm_bot wake";
  stWakeReq.bTriggerWake = DM_TRUE;
  stWake.iPending = 1;
  T_CHECK(DM_OK == bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWake));
  pump_until(&stWake.iPending);
  T_CHECK(DM_OK == stWake.iRc);

  /* 5) Active dm_bot turn finishes -> dm_human MUST drain FIRST (NOT dm_bot!) */
  reset_captures();
  finish_turn_sync(stDmBotTurn.i64TurnID, 200, 10, "done");
  drain_loop_ms(300u, 1u);

  T_CHECK(1u == g_u32DispCnt);
  T_CHECK(100 == g_astDisp[0].i64ConvID);
  T_CHECK(10 == g_astDisp[0].i64BotID);
  T_CHECK(3u == g_astDisp[0].u32FedCount);
  T_CHECK(stH1.i64MsgID == g_astDisp[0].ai64Fed[0]);
  T_CHECK(stH2.i64MsgID == g_astDisp[0].ai64Fed[1]);
  T_CHECK(stH3.i64MsgID == g_astDisp[0].ai64Fed[2]);

  /* DB: 0 stranded QUEUED rows in dm_human, all 3 DISPATCHED */
  T_CHECK(0 ==
          query_i64("SELECT COUNT(1) FROM chat_msg WHERE conv_id=100 AND queue_state='QUEUED';"));
  T_CHECK(
      3 ==
      query_i64("SELECT COUNT(1) FROM chat_msg WHERE conv_id=100 AND queue_state='DISPATCHED';"));

  /* TOPIC_MSG msg_dispatched emitted with ALL 3 fed_msg_ids & fed_turn_id */
  T_CHECK(g_u32PushDispatchedCnt >= 1u);
  (void)snprintf(acWantIds, sizeof(acWantIds), "\"fed_msg_ids\":[%lld,%lld,%lld]",
                 (long long)stH1.i64MsgID, (long long)stH2.i64MsgID, (long long)stH3.i64MsgID);
  (void)snprintf(acWantTurn, sizeof(acWantTurn), "\"fed_turn_id\":%lld",
                 (long long)g_astDisp[0].i64TurnID);
  T_CHECK(NULL != strstr(g_aacPushDispatched[0], acWantIds));
  T_CHECK(NULL != strstr(g_aacPushDispatched[0], acWantTurn));
  T_CHECK(NULL != strstr(g_aacPushDispatched[0], g_astDisp[0].acTurnUID));

  /* 6) Finish dm_human turn -> competing dm_bot unread wake drains cleanly next */
  {
    int64 i64HumanTurn = g_astDisp[0].i64TurnID;
    reset_captures();
    finish_turn_sync(i64HumanTurn, 100, 10, "done");
    drain_loop_ms(300u, 1u);
    T_CHECK(1u == g_u32DispCnt);
    T_CHECK(200 == g_astDisp[0].i64ConvID);
    finish_turn_sync(g_astDisp[0].i64TurnID, 200, 10, "done");
    drain_loop_ms(100u, 0u);
  }
}

/* === TC-2: Incoming dm_bot send + wake_dispatch while IDLE bot has dm_human QUEUED === */
static void tc_02_competing_dm_bot_send_yields_to_dm_human_queued(void)
{
  int64 i64Now = bf_now_utc_ms();
  char acSql[512];
  bf_chat_msg_send_out_st stBotSend;

  /* Seed a pending dm_human QUEUED row while bot 10 is IDLE */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_msg (id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,msg_kind,"
      "body_text,queue_state,created_ms,updated_ms) VALUES "
      "(8001,'msg_h_8001',100,900,'human',0,'text','urgent boss msg','QUEUED',%lld,%lld);",
      (long long)i64Now, (long long)i64Now);
  exec_sql(acSql);

  /* Competing dm_bot send arrives via bf_chat_msg_send -> MUST yield & wake dm_human FIRST! */
  reset_captures();
  stBotSend = send_msg_sync(200, "bot", 20, "dm_bot try jump queue", BF_DELIVERY_INTERRUPT);
  T_CHECK(BF_QSTATE_QUEUED == stBotSend.eQueueState);
  T_CHECK(0 == stBotSend.i64TurnID);
  drain_loop_ms(300u, 1u);

  T_CHECK(1u == g_u32DispCnt);
  T_CHECK(100 == g_astDisp[0].i64ConvID);
  T_CHECK(8001 == g_astDisp[0].ai64Fed[0]);
  T_CHECK(0 == query_i64("SELECT COUNT(1) FROM chat_msg WHERE id=8001 AND queue_state='QUEUED';"));
  T_CHECK(g_u32PushDispatchedCnt >= 1u);
  T_CHECK(NULL != strstr(g_aacPushDispatched[0], "\"fed_msg_ids\":[8001]"));

  /* Finish dm_human turn -> yielded dm_bot QUEUED message drains second */
  {
    int64 i64HumanTurn = g_astDisp[0].i64TurnID;
    reset_captures();
    finish_turn_sync(i64HumanTurn, 100, 10, "done");
    drain_loop_ms(300u, 1u);
    T_CHECK(1u == g_u32DispCnt);
    T_CHECK(200 == g_astDisp[0].i64ConvID);
    T_CHECK(stBotSend.i64MsgID == g_astDisp[0].ai64Fed[0]);
    finish_turn_sync(g_astDisp[0].i64TurnID, 200, 10, "done");
    drain_loop_ms(100u, 0u);
  }
}

/* === TC-3: Error turn finish drains dm_human QUEUED, but NEVER drains dm_bot QUEUED === */
static void tc_03_error_turn_drains_dm_human_only(void)
{
  bf_chat_msg_send_out_st stActive, stHumanQ, stBotQ;

  /* Subcase A: dm_bot turn errors with pending dm_human QUEUED -> MUST drain dm_human! */
  reset_captures();
  stActive = send_msg_sync(200, "bot", 20, "will error A", BF_DELIVERY_INTERRUPT);
  T_CHECK(stActive.i64TurnID > 0);
  stHumanQ = send_msg_sync(100, "human", 0, "boss msg after error", BF_DELIVERY_QUEUE);
  T_CHECK(BF_QSTATE_QUEUED == stHumanQ.eQueueState);

  reset_captures();
  finish_turn_sync(stActive.i64TurnID, 200, 10, "error");
  drain_loop_ms(300u, 1u);

  T_CHECK(1u == g_u32DispCnt);
  T_CHECK(100 == g_astDisp[0].i64ConvID);
  T_CHECK(stHumanQ.i64MsgID == g_astDisp[0].ai64Fed[0]);
  T_CHECK(0 ==
          query_i64("SELECT COUNT(1) FROM chat_msg WHERE conv_id=100 AND queue_state='QUEUED';"));
  finish_turn_sync(g_astDisp[0].i64TurnID, 100, 10, "done");
  drain_loop_ms(100u, 0u);

  /* Subcase B: dm_bot turn errors with ONLY dm_bot QUEUED (0 dm_human) -> MUST NOT drain dm_bot! */
  reset_captures();
  stActive = send_msg_sync(200, "bot", 20, "will error B", BF_DELIVERY_INTERRUPT);
  T_CHECK(stActive.i64TurnID > 0);
  stBotQ = send_msg_sync(200, "bot", 20, "queued dm_bot msg", BF_DELIVERY_QUEUE);
  T_CHECK((BF_QSTATE_QUEUED == stBotQ.eQueueState) || (BF_QSTATE_SENT == stBotQ.eQueueState));

  reset_captures();
  finish_turn_sync(stActive.i64TurnID, 200, 10, "error");
  drain_loop_ms(250u, 0u);
  T_CHECK(0u == g_u32DispCnt);

  /* Clear leftover dm_bot QUEUED/unread before TC-4 */
  exec_sql(
      "UPDATE chat_msg SET queue_state='DISPATCHED' WHERE conv_id=200 AND queue_state='QUEUED';"
      "UPDATE chat_unread_pending SET consumed_turn_id=999 WHERE bot_id=10;");
}

/* === TC-4: Promote-from-QUEUED on idle bot emits TOPIC_MSG msg_dispatched === */
static void tc_04_promote_from_queued_emits_msg_dispatched(void)
{
  bf_chat_msg_send_out_st stProm;
  char acWantIds[64];
  char acWantTurn[64];

  reset_captures();
  stProm = send_msg_sync(100, "human", 0, "idle queue promote", BF_DELIVERY_QUEUE);
  T_CHECK(BF_QSTATE_DISPATCHED == stProm.eQueueState);
  T_CHECK(stProm.i64TurnID > 0);
  T_CHECK(1u == g_u32DispCnt);
  T_CHECK(100 == g_astDisp[0].i64ConvID);

  /* MUST broadcast TOPIC_MSG event="msg_dispatched" with exact fed_msg_ids & fed_turn_id */
  T_CHECK(1u == g_u32PushDispatchedCnt);
  (void)snprintf(acWantIds, sizeof(acWantIds), "\"fed_msg_ids\":[%lld]",
                 (long long)stProm.i64MsgID);
  (void)snprintf(acWantTurn, sizeof(acWantTurn), "\"fed_turn_id\":%lld",
                 (long long)stProm.i64TurnID);
  T_CHECK(NULL != strstr(g_aacPushDispatched[0], "\"conv_id\":100"));
  T_CHECK(NULL != strstr(g_aacPushDispatched[0], acWantIds));
  T_CHECK(NULL != strstr(g_aacPushDispatched[0], acWantTurn));
  T_CHECK(NULL != strstr(g_aacPushDispatched[0], stProm.acTurnUID));

  finish_turn_sync(stProm.i64TurnID, 100, 10, "done");
  drain_loop_ms(100u, 0u);
}

int main(void)
{
  char acTmpDir[384];

  setup_env(acTmpDir, sizeof(acTmpDir));
  tc_01_live_repro_busy_dm_bot_and_3_dm_human_queued();
  tc_02_competing_dm_bot_send_yields_to_dm_human_queued();
  tc_03_error_turn_drains_dm_human_only();
  tc_04_promote_from_queued_emits_msg_dispatched();
  teardown_env(acTmpDir);

  T_CHECK(0u == dm_mem_leaked_bytes());
  (void)printf("[PASS] test_bf1162_dm_human_queue_priority (4/4, 0B leak)\n");
  return 0;
}
