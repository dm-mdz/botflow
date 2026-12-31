/**
 ******************************************************************************
 * @file    test_bf1170_error_wake_retry.c
 * @brief   BF-1170 Option A unit tests:
 *          1. Transient 429 error while cross-conv wake_coalesced intent is
 *             pending -> immediate disp==0 (no instant error-storm), then
 *             delivered cleanly within retry window via bf_chat__wake_replay_claim_db
 *             (status='acked', 0 stranded pending, unread consumed);
 *          2. Non-transient error (401 invalid API key / 400 bad request) ->
 *             0 timer armed, 0 retry dispatched, retry_count stays 0;
 *          3. Bounded cap (<=2 retries) + immediate cancellation when bot
 *             starts a new turn before timer fires + 0B leak.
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
} disp_rec_st;

static disp_rec_st g_astDisp[16];
static uint32 g_u32DispCnt = 0u;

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
  (void)pvU;
  if ((NULL == pstOut) || (g_u32DispCnt >= 16u))
  {
    return;
  }
  g_astDisp[g_u32DispCnt].i64ConvID = pstOut->i64ConvID;
  g_astDisp[g_u32DispCnt].i64BotID = pstOut->i64BotID;
  g_astDisp[g_u32DispCnt].i64TurnID = pstOut->i64TurnID;
  g_astDisp[g_u32DispCnt].u32FedCount = pstOut->u32FedCount;
  g_u32DispCnt++;
}

static bool_t hook_dev_online(dm_in const char *pcDevID, dm_io void *pvU)
{
  (void)pcDevID;
  (void)pvU;
  return DM_TRUE;
}

static void reset_captures(void)
{
  g_u32DispCnt = 0u;
  memset(g_astDisp, 0, sizeof(g_astDisp));
}

static void finish_turn_sync(dm_in int64 i64TurnID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                             dm_in const char *pcReply, dm_in const char *pcStatus)
{
  wait_id_st stW;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  T_CHECK(DM_OK == bf_chat_turn_finish(i64TurnID, i64ConvID, i64BotID, pcReply, "{}", pcStatus,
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

static void send_bot_wake_sync(dm_in int64 i64ConvID, dm_in int64 i64SenderBotID,
                               dm_in const char *pcBody)
{
  bf_chat_wake_req_st stReq;
  wait_wake_st stW;
  memset(&stReq, 0, sizeof(stReq));
  memset(&stW, 0, sizeof(stW));
  stReq.i64ConvID = i64ConvID;
  stReq.i64SenderBotID = i64SenderBotID;
  stReq.pcSenderType = "bot";
  stReq.pcBodyText = pcBody;
  stReq.bTriggerWake = DM_TRUE;
  stW.iPending = 1;
  T_CHECK(DM_OK == bf_chat_bot_send_and_wake(&stReq, on_wake_cb, &stW));
  pump_until(&stW.iPending);
  T_CHECK(DM_OK == stW.iRc);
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
  (void)snprintf(pcTmpDir, uCap, "%s/bf1170_ut_%llu", pcBase, (unsigned long long)dm_hrtime());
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
  T_CHECK(DM_OK == bf_biz_chat_init(&stHooks));
  dm_set_init_phase(DM_FALSE);

  {
    int64 i64Now = bf_now_utc_ms();
    char acSql[2048];
    (void)snprintf(
        acSql, sizeof(acSql),
        "INSERT INTO chat_proj (id,proj_uid,name,stage,description,stages_json,created_ms,"
        "updated_ms) VALUES (1,'proj_1','P1','S4','','[]',%lld,%lld);"
        "INSERT INTO chat_bot (id,bot_uid,proj_id,name,exec_device_id,bind_epoch,created_ms,"
        "updated_ms) VALUES "
        "(10,'bot_10',1,'Director','dev_primary',1,%lld,%lld),"
        "(20,'bot_20',1,'WorkerA','dev_primary',1,%lld,%lld),"
        "(30,'bot_30',1,'WorkerB','dev_primary',1,%lld,%lld),"
        "(40,'bot_40',1,'WorkerC','dev_primary',1,%lld,%lld);"
        "INSERT INTO chat_bot_device_binding (bot_id,device_id,vendor,updated_ms) VALUES "
        "(10,'dev_primary','agy',%lld),(20,'dev_primary','agy',%lld),"
        "(30,'dev_primary','agy',%lld),(40,'dev_primary','agy',%lld);"
        "INSERT INTO chat_conv (id,conv_uid,proj_id,kind,title,dissolved,created_ms,updated_ms) "
        "VALUES "
        "(100,'conv_dm_human',1,'dm_human','BossDM',0,%lld,%lld),"
        "(200,'conv_dm_bot_a',1,'dm_bot','BotA',0,%lld,%lld),"
        "(201,'conv_dm_bot_b',1,'dm_bot','BotB',0,%lld,%lld),"
        "(202,'conv_dm_bot_c',1,'dm_bot','BotC',0,%lld,%lld);"
        "INSERT INTO chat_conv_member (conv_id,bot_id,joined_ms) VALUES "
        "(100,10,%lld),(200,10,%lld),(200,20,%lld),"
        "(201,10,%lld),(201,30,%lld),(202,10,%lld),(202,40,%lld);",
        (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
        (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
        (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
        (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
        (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
        (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
        (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
        (long long)i64Now);
    exec_sql(acSql);
  }
}

static void teardown_env(dm_in const char *pcTmpDir)
{
  bf_chat__wake_err_retry_set_backoff_ms(0u, 0u);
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

/* === TC-1: Transient 429 error delivers cross-conv wake_coalesced within retry window === */
static void tc_01_transient_429_retries_cross_conv_wake(void)
{
  bf_chat_msg_send_out_st stActive;

  bf_chat__wake_err_retry_set_backoff_ms(70u, 140u);
  reset_captures();

  /* Bot 10 is busy in conv 100 (dm_human) */
  stActive = send_msg_sync(100, "human", 0, "boss task 1", BF_DELIVERY_INTERRUPT);
  T_CHECK(stActive.i64TurnID > 0);
  T_CHECK(1u == g_u32DispCnt);

  /* Peer Bot 20 sends coalesced cross-conv wake in conv 200 (dm_bot) while Bot 10 is busy */
  send_bot_wake_sync(200, 20, "worker A report ready");
  T_CHECK(1 == query_i64("SELECT COUNT(1) FROM chat_wake_intent WHERE conv_id=200 AND bot_id=10 "
                         "AND kind='wake_coalesced' AND status='pending';"));
  T_CHECK(1 == query_i64("SELECT COUNT(1) FROM chat_unread_pending WHERE conv_id=200 AND bot_id=10 "
                         "AND consumed_turn_id=0 AND want_wake>0;"));

  /* Turn in conv 100 ends with transient 429 error */
  reset_captures();
  finish_turn_sync(stActive.i64TurnID, 100, 10, "HTTP 429 Too Many Requests: rate limit exceeded",
                   "error");

  /* Immediate lockout preserved: 0 instant dispatch before retry backoff! */
  drain_loop_ms(25u, 0u);
  T_CHECK(0u == g_u32DispCnt);

  /* Within retry window: one-shot timer claims intent & delivers conv 200 cleanly */
  drain_loop_ms(300u, 1u);
  T_CHECK(1u == g_u32DispCnt);
  T_CHECK(200 == g_astDisp[0].i64ConvID);
  T_CHECK(10 == g_astDisp[0].i64BotID);

  /* Verify intent acked, retry_count==1, unread consumed, 0 stranded pending */
  T_CHECK(0 == query_i64("SELECT COUNT(1) FROM chat_wake_intent WHERE conv_id=200 AND bot_id=10 "
                         "AND status='pending';"));
  T_CHECK(1 == query_i64("SELECT COUNT(1) FROM chat_wake_intent WHERE conv_id=200 AND bot_id=10 "
                         "AND status='acked' AND retry_count=1;"));
  T_CHECK(0 == query_i64("SELECT COUNT(1) FROM chat_unread_pending WHERE conv_id=200 AND bot_id=10 "
                         "AND consumed_turn_id=0;"));

  /* Complete delivered turn so Bot 10 resets cleanly to IDLE */
  finish_turn_sync(g_astDisp[0].i64TurnID, 200, 10, "acknowledged", "done");
  drain_loop_ms(80u, 0u);
}

/* === TC-2: Non-transient errors (401 / 400) NEVER arm timer or retry === */
static void tc_02_non_transient_error_no_retry(void)
{
  bf_chat_msg_send_out_st stActive;

  bf_chat__wake_err_retry_set_backoff_ms(40u, 80u);
  T_CHECK(DM_TRUE == bf_chat__is_transient_turn_error("HTTP 429 rate limit exceeded"));
  T_CHECK(DM_TRUE == bf_chat__is_transient_turn_error("503 Service Unavailable: overloaded"));
  T_CHECK(DM_FALSE == bf_chat__is_transient_turn_error("HTTP 401 Unauthorized: invalid API key"));
  T_CHECK(DM_FALSE == bf_chat__is_transient_turn_error("HTTP 400 Bad Request: invalid_request"));
  T_CHECK(DM_FALSE == bf_chat__is_transient_turn_error("quota_exhausted (429 billing)"));
  T_CHECK(DM_FALSE == bf_chat__is_transient_turn_error("generic unknown error"));

  /* Subcase 2A: 401 invalid API key */
  reset_captures();
  stActive = send_msg_sync(100, "human", 0, "boss task 2a", BF_DELIVERY_INTERRUPT);
  T_CHECK(stActive.i64TurnID > 0);
  send_bot_wake_sync(200, 20, "worker A msg during 401");

  reset_captures();
  finish_turn_sync(stActive.i64TurnID, 100, 10, "HTTP 401 Unauthorized: invalid API key", "error");
  drain_loop_ms(220u, 0u);
  T_CHECK(0u == g_u32DispCnt);
  T_CHECK(1 == query_i64("SELECT COUNT(1) FROM chat_wake_intent WHERE conv_id=200 AND bot_id=10 "
                         "AND status='pending' AND retry_count=0;"));

  /* Subcase 2B: 400 bad request */
  reset_captures();
  stActive = send_msg_sync(100, "human", 0, "boss task 2b", BF_DELIVERY_INTERRUPT);
  T_CHECK(stActive.i64TurnID > 0);
  reset_captures();
  finish_turn_sync(stActive.i64TurnID, 100, 10, "400 Bad Request: invalid_request", "error");
  drain_loop_ms(220u, 0u);
  T_CHECK(0u == g_u32DispCnt);
  T_CHECK(1 == query_i64("SELECT COUNT(1) FROM chat_wake_intent WHERE conv_id=200 AND bot_id=10 "
                         "AND status='pending' AND retry_count=0;"));

  /* Cleanup conv 200 pending rows before TC-3 */
  exec_sql("UPDATE chat_wake_intent SET status='acked' WHERE bot_id=10;"
           "UPDATE chat_unread_pending SET consumed_turn_id=999 WHERE bot_id=10;");
}

/* === TC-3: Cancel on new turn start + strict bounded cap (<=2 consecutive retries) === */
static void tc_03_cancel_on_turn_start_and_bounded_cap(void)
{
  bf_chat_msg_send_out_st stActive, stNewTurn;

  /* Subcase 3A: Armed timer is cancelled immediately when bot starts a new turn */
  bf_chat__wake_err_retry_set_backoff_ms(140u, 220u);
  reset_captures();
  stActive = send_msg_sync(100, "human", 0, "boss task 3a", BF_DELIVERY_INTERRUPT);
  T_CHECK(stActive.i64TurnID > 0);
  send_bot_wake_sync(200, 20, "worker A msg before cancel");

  reset_captures();
  finish_turn_sync(stActive.i64TurnID, 100, 10, "502 Bad Gateway: temporary network error",
                   "error");
  drain_loop_ms(30u, 0u);
  T_CHECK(0u == g_u32DispCnt);

  /* Before 140ms timer fires, human starts a new turn in conv 100 -> cancels retry timer */
  stNewTurn = send_msg_sync(100, "human", 0, "boss override new turn", BF_DELIVERY_INTERRUPT);
  T_CHECK(stNewTurn.i64TurnID > 0);
  T_CHECK(1u == g_u32DispCnt);
  T_CHECK(100 == g_astDisp[0].i64ConvID);

  /* Wait past the original 140ms window while conv 100 is still active -> no timer fire/claim */
  drain_loop_ms(220u, 0u);
  T_CHECK(1u == g_u32DispCnt);
  T_CHECK(1 == query_i64("SELECT COUNT(1) FROM chat_wake_intent WHERE conv_id=200 AND bot_id=10 "
                         "AND status='pending' AND retry_count=0;"));

  /* Cleanly finish conv 100 with 'done' (drains conv 200 normally & resets error retry state) */
  reset_captures();
  finish_turn_sync(stNewTurn.i64TurnID, 100, 10, "done ok", "done");
  drain_loop_ms(250u, 1u);
  T_CHECK(1u == g_u32DispCnt);
  T_CHECK(200 == g_astDisp[0].i64ConvID);
  finish_turn_sync(g_astDisp[0].i64TurnID, 200, 10, "done conv 200", "done");
  drain_loop_ms(80u, 0u);

  /* Subcase 3B: Bounded cap (<=2 error-triggered retries without any 'done' turn) */
  bf_chat__wake_err_retry_set_backoff_ms(50u, 90u);
  reset_captures();
  stActive = send_msg_sync(100, "human", 0, "boss task 3b", BF_DELIVERY_INTERRUPT);
  T_CHECK(stActive.i64TurnID > 0);

  /* Queue 3 distinct cross-conv wakes (conv 200, 201, 202) while Bot 10 is busy */
  send_bot_wake_sync(200, 20, "wake #1");
  send_bot_wake_sync(201, 30, "wake #2");
  send_bot_wake_sync(202, 40, "wake #3");

  /* Error #1 (429) -> retry #1 fires & delivers conv 200 */
  reset_captures();
  finish_turn_sync(stActive.i64TurnID, 100, 10, "429 rate limit #1", "error");
  drain_loop_ms(250u, 1u);
  T_CHECK(1u == g_u32DispCnt);
  T_CHECK(200 == g_astDisp[0].i64ConvID);

  /* Retry #1 turn ALSO fails with 429 -> retry #2 fires & delivers conv 201 */
  {
    int64 i64Retry1Turn = g_astDisp[0].i64TurnID;
    reset_captures();
    finish_turn_sync(i64Retry1Turn, 200, 10, "429 rate limit #2", "error");
    drain_loop_ms(280u, 1u);
    T_CHECK(1u == g_u32DispCnt);
    T_CHECK(201 == g_astDisp[0].i64ConvID);
  }

  /* Retry #2 turn ALSO fails with 429 -> cap (2) REACHED! conv 202 MUST NOT retry! */
  {
    int64 i64Retry2Turn = g_astDisp[0].i64TurnID;
    reset_captures();
    finish_turn_sync(i64Retry2Turn, 201, 10, "429 rate limit #3", "error");
    drain_loop_ms(260u, 0u);
    T_CHECK(0u == g_u32DispCnt);
    T_CHECK(1 == query_i64("SELECT COUNT(1) FROM chat_wake_intent WHERE conv_id=202 AND bot_id=10 "
                           "AND status='pending' AND retry_count=0;"));
  }
}

int main(void)
{
  char acTmpDir[384];

  setup_env(acTmpDir, sizeof(acTmpDir));
  tc_01_transient_429_retries_cross_conv_wake();
  tc_02_non_transient_error_no_retry();
  tc_03_cancel_on_turn_start_and_bounded_cap();
  teardown_env(acTmpDir);

  T_CHECK(0u == dm_mem_leaked_bytes());
  (void)printf("[PASS] test_bf1170_error_wake_retry (3/3, 0B leak)\n");
  return 0;
}
