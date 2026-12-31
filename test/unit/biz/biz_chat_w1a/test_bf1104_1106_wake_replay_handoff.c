/**
 ******************************************************************************
 * @file    test_bf1104_1106_wake_replay_handoff.c
 * @brief   BF-1104 (durable restart wake replay + orphan QUEUED msg + remote
 *          interrupted turn recovery + storm breaker + Follower no-op) &
 *          BF-1106 (settled-idle seamless auto-handoff for RED/YELLOW boundaries
 *          + bPendingAfterTurn drain + mid-turn/queued/approval/rework/G3/G4 guards).
 ******************************************************************************
 */

#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_priv.h"
#include "biz/task/bf_biz_task.h"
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

typedef struct wait_db
{
  int iPending;
  int iRc;
} wait_db_st;

typedef struct sync_job_wrap
{
  dm_db_job_fn pfInner;
  void *pvInner;
  wait_db_st stW;
} sync_job_wrap_st;

static uint32 g_u32DispCnt = 0u;
static int64 g_ai64DispBots[32];
static char g_acOnlineDev[64] = "dev_remote_online";

static void pump_until(dm_in const int *piPending)
{
  while (*piPending > 0)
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
  pstJ->stW.iRc = iRc;
  pstJ->stW.iPending--;
}

static int exec_db_job(dm_in dm_db_job_fn pfJob, dm_io void *pvCtx)
{
  sync_job_wrap_st stWrap;
  memset(&stWrap, 0, sizeof(stWrap));
  stWrap.pfInner = pfJob;
  stWrap.pvInner = pvCtx;
  stWrap.stW.iPending = 1;
  T_CHECK(DM_OK == dm_db_submit(sync_job_tramp, sync_job_done, &stWrap));
  pump_until(&stWrap.stW.iPending);
  return stWrap.stW.iRc;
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
  char acText[64];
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
    const char *pcTxt = dm_db_col_text(pstS, 0);
    pstQ->i64Val = dm_db_col_int64(pstS, 0);
    if (NULL != pcTxt)
    {
      bf_str_copy(pstQ->acText, sizeof(pstQ->acText), pcTxt);
    }
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static int64 query_i64(dm_in const char *pcSql)
{
  scalar_q_st stQ;
  memset(&stQ, 0, sizeof(stQ));
  stQ.pcSql = pcSql;
  T_CHECK(DM_OK == exec_db_job(scalar_q_job, &stQ));
  return stQ.i64Val;
}

static void query_str(dm_in const char *pcSql, dm_out char *pcOut, dm_in size_t uCap)
{
  scalar_q_st stQ;
  memset(&stQ, 0, sizeof(stQ));
  stQ.pcSql = pcSql;
  T_CHECK(DM_OK == exec_db_job(scalar_q_job, &stQ));
  bf_str_copy(pcOut, uCap, stQ.acText);
}

static void hook_on_dispatch(dm_in const bf_chat_dispatch_out_st *pstOut, dm_io void *pvU)
{
  (void)pvU;
  if ((NULL != pstOut) && (g_u32DispCnt < 32u))
  {
    g_ai64DispBots[g_u32DispCnt++] = pstOut->i64BotID;
  }
}

static bool_t hook_dev_online(dm_in const char *pcDevID, dm_io void *pvU)
{
  (void)pvU;
  if ((NULL == pcDevID) || ('\0' == pcDevID[0]) || (0 == strcmp(pcDevID, "local")) ||
      (0 == strcmp(pcDevID, "dev_primary")))
  {
    return DM_TRUE;
  }
  return (0 == strcmp(pcDevID, g_acOnlineDev)) ? DM_TRUE : DM_FALSE;
}

static bool_t disp_contains_bot(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < g_u32DispCnt; u32I++)
  {
    if (g_ai64DispBots[u32I] == i64BotID)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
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

static void setup_env(dm_out char *pcTmpDir, dm_in size_t uCap)
{
  char acDbPath[512];
  bf_biz_chat_hooks_st stHooks;
  const char *pcBase = getenv("TMPDIR");
  if ((NULL == pcBase) || ('\0' == pcBase[0]))
  {
    pcBase = "/tmp";
  }
  (void)snprintf(pcTmpDir, uCap, "%s/bf1104_1106_ut_%llu", pcBase, (unsigned long long)dm_hrtime());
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
  T_CHECK(DM_OK == bf_biz_task_init(NULL));
  dm_set_init_phase(DM_FALSE);

  /* Create sec_gate_pending table for BF-1106 pending-approval guard testing */
  exec_sql("CREATE TABLE IF NOT EXISTS sec_gate_pending ("
           "  todo_id TEXT PRIMARY KEY, bot_id INTEGER NOT NULL DEFAULT 0,"
           "  status TEXT NOT NULL DEFAULT 'pending');");
}

static void teardown_env(dm_in const char *pcTmpDir)
{
  bf_chat_boot_resume_cancel();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  dm_db_close();
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  memset(&g_stCluster, 0, sizeof(g_stCluster));
  (void)dm_fs_rm_rf(pcTmpDir);
}

static void seed_basic_entities(void)
{
  int64 i64Now = bf_now_utc_ms();
  char acSql[2048];
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj "
      "(id,proj_uid,name,stage,description,stages_json,created_ms,updated_ms) "
      "VALUES (1,'proj_1','P1','S4','','[]',%lld,%lld);"
      "INSERT INTO chat_bot "
      "(id,bot_uid,proj_id,name,exec_device_id,bind_epoch,created_ms,updated_ms) "
      "VALUES "
      "(10,'bot_10',1,'LocalWakeBot','dev_primary',1,%lld,%lld),"
      "(11,'bot_11',1,'QueuedMsgBot','dev_primary',1,%lld,%lld),"
      "(12,'bot_12',1,'RemoteTurnBot','dev_remote_online',1,%lld,%lld),"
      "(13,'bot_13',1,'OfflineTurnBot','dev_remote_offline',1,%lld,%lld),"
      "(20,'bot_20',1,'HandoffRedBot','dev_primary',1,%lld,%lld),"
      "(21,'bot_21',1,'HandoffYellowBot','dev_primary',1,%lld,%lld);"
      "INSERT INTO chat_conv (id,conv_uid,proj_id,kind,title,dissolved,created_ms,updated_ms) "
      "VALUES "
      "(100,'conv_100',1,'dm_bot','DM10',0,%lld,%lld),"
      "(101,'conv_101',1,'dm_human','DM11',0,%lld,%lld),"
      "(102,'conv_102',1,'dm_human','DM12',0,%lld,%lld),"
      "(103,'conv_103',1,'dm_human','DM13',0,%lld,%lld),"
      "(200,'conv_200',1,'dm_human','DM20',0,%lld,%lld),"
      "(201,'conv_201',1,'dm_human','DM21',0,%lld,%lld);"
      "INSERT INTO chat_conv_member (conv_id,bot_id,joined_ms) VALUES "
      "(100,10,%lld),(101,11,%lld),(102,12,%lld),(103,13,%lld),(200,20,%lld),(201,21,%lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now);
  exec_sql(acSql);
}

typedef struct collect_ctx
{
  int64 i64NowMs;
  uint32 u32Collected;
  bf_chat_wake_replay_cand_st astCands[32];
} collect_ctx_st;

static int job_collect_resume(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  collect_ctx_st *pstC = (collect_ctx_st *)pvU;
  bf_chat__resume_collect_candidates_db(pstDb, "dev_primary", pstC->i64NowMs);
  return DM_OK;
}

static int job_collect_wake_only(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  collect_ctx_st *pstC = (collect_ctx_st *)pvU;
  pstC->u32Collected = bf_chat__wake_replay_collect_db(pstDb, pstC->i64NowMs, pstC->astCands, 32u);
  return DM_OK;
}

typedef struct claim_ctx
{
  const char *pcUid;
  int64 i64Conv;
  int64 i64Bot;
  int64 i64NowMs;
  bool_t bOk;
} claim_ctx_st;

static int job_claim_wake(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  claim_ctx_st *pstC = (claim_ctx_st *)pvU;
  pstC->bOk = bf_chat__wake_replay_claim_db(pstDb, pstC->pcUid, pstC->i64Conv, pstC->i64Bot,
                                            pstC->i64NowMs);
  return DM_OK;
}

typedef struct can_idle_ctx
{
  int64 i64BotID;
  int64 i64ConvID;
  bool_t bCanIdle;
} can_idle_ctx_st;

static int job_can_idle(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  can_idle_ctx_st *pstC = (can_idle_ctx_st *)pvU;
  pstC->bCanIdle = bf_chat__handoff_db_can_auto_idle(pstDb, pstC->i64BotID, pstC->i64ConvID);
  return DM_OK;
}

static bool_t db_can_auto_idle(dm_in int64 i64BotID, dm_in int64 i64ConvID)
{
  can_idle_ctx_st stC = {i64BotID, i64ConvID, DM_FALSE};
  T_CHECK(DM_OK == exec_db_job(job_can_idle, &stC));
  return stC.bCanIdle;
}

/* ======================== TC-1: Durable wake + orphan QUEUED + online remote turn
 * ======================== */

static void tc_01_bf1104_durable_wake_and_orphan_queued_replay(void)
{
  int64 i64Now = bf_now_utc_ms();
  char acSql[1024];
  char acQState[64] = "";
  char acWStatus[64] = "";
  collect_ctx_st stCol;

  /* 1) Durable wake intent for (100, 10) */
  (void)snprintf(acSql, sizeof(acSql),
                 "INSERT INTO chat_wake_intent "
                 "(intent_uid,conv_id,bot_id,kind,payload_hash,task_id,retry_count,max_retries,"
                 "created_ms,expires_ms,status) VALUES "
                 "('wi_tc1_bot10',100,10,'wake_coalesced','h1',0,0,2,%lld,%lld,'pending');",
                 (long long)(i64Now - 10000LL), (long long)(i64Now + 600000LL));
  exec_sql(acSql);

  /* 2) Orphan QUEUED human msg for (101, 11) */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_msg "
      "(id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,msg_kind,body_text,"
      "queue_state,created_ms,updated_ms) VALUES "
      "(5001,'msg_q_5001',101,1,'human',0,'text','please resume queued work','QUEUED',%lld,%lld);",
      (long long)(i64Now - 5000LL), (long long)(i64Now - 5000LL));
  exec_sql(acSql);

  /* 3) Interrupted remote turn on ONLINE device (102, 12) + OFFLINE device (103, 13) */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_turn "
      "(turn_uid,proj_id,conv_id,bot_id,exec_device_id,bind_epoch,trigger_by,status,"
      "error_msg,started_ms) VALUES "
      "('dev_remote_online:1:102:11111111-2222-4333-8444-555555555555',1,102,12,"
      "'dev_remote_online',1,'human_send','interrupted','core shutdown before turn finished',%lld),"
      "('dev_remote_offline:1:103:11111111-2222-4333-8444-666666666666',1,103,13,"
      "'dev_remote_offline',1,'human_send','interrupted','core shutdown before turn "
      "finished',%lld);",
      (long long)(i64Now - 15000LL), (long long)(i64Now - 15000LL));
  exec_sql(acSql);

  /* Simulate boot collection + staggered schedule */
  g_u32DispCnt = 0u;
  memset(&stCol, 0, sizeof(stCol));
  stCol.i64NowMs = i64Now;
  T_CHECK(DM_OK == exec_db_job(job_collect_resume, &stCol));
  bf_chat_boot_resume_schedule();
  drain_loop_ms(4500u, 3u);

  T_CHECK(3u == g_u32DispCnt);
  T_CHECK(DM_TRUE == disp_contains_bot(10));
  T_CHECK(DM_TRUE == disp_contains_bot(11));
  T_CHECK(DM_TRUE == disp_contains_bot(12));
  T_CHECK(DM_FALSE == disp_contains_bot(13)); /* Offline remote device skipped */

  /* Orphan QUEUED msg transitioned to DISPATCHED */
  query_str("SELECT queue_state FROM chat_msg WHERE id=5001;", acQState, sizeof(acQState));
  T_CHECK(0 == strcmp(acQState, "DISPATCHED"));
  /* Bot 10 wake intent incremented retry_count to 1 */
  T_CHECK(1 ==
          query_i64("SELECT retry_count FROM chat_wake_intent WHERE intent_uid='wi_tc1_bot10';"));

  /* Clear in-memory active turns & mark bot 10's resumed turn 'done' -> next boot skips & acks */
  bf_chat__cache_set_active_turn(10, 0, 0);
  bf_chat__cache_set_active_turn(11, 0, 0);
  bf_chat__cache_set_active_turn(12, 0, 0);
  bf_chat_mailbox_mark_idle(10, 0);
  bf_chat_mailbox_mark_idle(11, 0);
  bf_chat_mailbox_mark_idle(12, 0);
  (void)snprintf(acSql, sizeof(acSql),
                 "UPDATE chat_turn SET status='done', finished_ms=%lld WHERE bot_id IN (10,11,12);",
                 (long long)(i64Now + 1000LL));
  exec_sql(acSql);

  memset(&stCol, 0, sizeof(stCol));
  stCol.i64NowMs = i64Now + 2000LL;
  T_CHECK(DM_OK == exec_db_job(job_collect_wake_only, &stCol));
  T_CHECK(0u == stCol.u32Collected);
  query_str("SELECT status FROM chat_wake_intent WHERE intent_uid='wi_tc1_bot10';", acWStatus,
            sizeof(acWStatus));
  T_CHECK(0 == strcmp(acWStatus, "acked"));
}

/* ======================== TC-2: Skip done turn / terminal task / expired / Follower
 * ======================== */

static void tc_02_bf1104_skip_done_terminal_expired_follower(void)
{
  int64 i64Now = bf_now_utc_ms();
  char acSql[1536];
  char acSt[64] = "";
  collect_ctx_st stCol;

  /* Terminal task_item rows */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO task_item "
      "(id,task_uid,proj_id,assignee_bot_id,title,status,created_ms,updated_ms) "
      "VALUES "
      "(901,'tsk_901',1,10,'DoneTask','ACCEPTED',%lld,%lld),"
      "(902,'tsk_902',1,10,'RevTask','REVIEW',%lld,%lld),"
      "(903,'tsk_903',1,10,'CanTask','CANCELLED',%lld,%lld);"
      "INSERT INTO chat_wake_intent "
      "(intent_uid,conv_id,bot_id,kind,task_id,retry_count,max_retries,created_ms,expires_ms,"
      "status) "
      "VALUES "
      "('wi_term_901',100,10,'task_wake',901,0,2,%lld,%lld,'pending'),"
      "('wi_term_902',100,10,'task_wake',902,0,2,%lld,%lld,'pending'),"
      "('wi_term_903',100,10,'task_wake',903,0,2,%lld,%lld,'pending'),"
      "('wi_expired',100,10,'wake_coalesced',0,0,2,%lld,%lld,'pending'),"
      "('wi_valid_follower',100,10,'wake_coalesced',0,0,2,%lld,%lld,'pending');",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)(i64Now + 5000LL), (long long)(i64Now + 600000LL),
      (long long)(i64Now + 5000LL), (long long)(i64Now + 600000LL), (long long)(i64Now + 5000LL),
      (long long)(i64Now + 600000LL), (long long)(i64Now - 2000000LL), (long long)(i64Now - 1000LL),
      (long long)(i64Now + 5000LL), (long long)(i64Now + 600000LL));
  exec_sql(acSql);

  memset(&stCol, 0, sizeof(stCol));
  stCol.i64NowMs = i64Now + 6000LL;
  T_CHECK(DM_OK == exec_db_job(job_collect_wake_only, &stCol));
  /* Only wi_valid_follower should remain; terminal tasks -> acked, expired -> expired */
  T_CHECK(1u == stCol.u32Collected);
  T_CHECK(0 == strcmp(stCol.astCands[0].acIntentUid, "wi_valid_follower"));

  query_str("SELECT status FROM chat_wake_intent WHERE intent_uid='wi_term_901';", acSt,
            sizeof(acSt));
  T_CHECK(0 == strcmp(acSt, "acked"));
  query_str("SELECT status FROM chat_wake_intent WHERE intent_uid='wi_expired';", acSt,
            sizeof(acSt));
  T_CHECK(0 == strcmp(acSt, "expired"));

  /* Follower role MUST skip collection and scheduling (strict no-op) */
  g_stCluster.bInited = DM_TRUE;
  g_stCluster.stStatus.eRole = BF_CROLE_FOLLOWER_SYNCED;
  bf_str_copy(g_stCluster.stStatus.acLocalDeviceID, sizeof(g_stCluster.stStatus.acLocalDeviceID),
              "dev_follower");
  bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
              sizeof(g_stCluster.stStatus.acPrimaryDeviceID), "dev_primary");
  g_u32DispCnt = 0u;
  T_CHECK(DM_OK == exec_db_job(job_collect_resume, &stCol));
  bf_chat_boot_resume_schedule();
  drain_loop_ms(300u, 0u);
  T_CHECK(0u == g_u32DispCnt);
  /* Restore standalone role */
  memset(&g_stCluster, 0, sizeof(g_stCluster));

  /* Clean up wi_valid_follower for next TC */
  exec_sql("UPDATE chat_wake_intent SET status='acked' WHERE intent_uid='wi_valid_follower';");
}

/* ======================== TC-3: Storm breaker (max_retries=2) + <=16/boot cap
 * ======================== */

static void tc_03_bf1104_storm_breaker_and_boot_cap(void)
{
  int64 i64Now = bf_now_utc_ms();
  char acSql[1024];
  char acSt[64] = "";
  claim_ctx_st stClaim;
  collect_ctx_st stCol;
  int iIdx = 0;

  (void)snprintf(acSql, sizeof(acSql),
                 "INSERT INTO chat_wake_intent "
                 "(intent_uid,conv_id,bot_id,kind,task_id,retry_count,max_retries,created_ms,"
                 "expires_ms,status) "
                 "VALUES ('wi_storm_1',100,10,'wake_coalesced',0,0,2,%lld,%lld,'pending');",
                 (long long)(i64Now + 10000LL), (long long)(i64Now + 600000LL));
  exec_sql(acSql);

  /* Claim #1 -> succeeds, retry_count=1, still pending */
  stClaim = (claim_ctx_st){"wi_storm_1", 100, 10, i64Now + 11000LL, DM_FALSE};
  T_CHECK(DM_OK == exec_db_job(job_claim_wake, &stClaim));
  T_CHECK(DM_TRUE == stClaim.bOk);
  T_CHECK(1 ==
          query_i64("SELECT retry_count FROM chat_wake_intent WHERE intent_uid='wi_storm_1';"));
  query_str("SELECT status FROM chat_wake_intent WHERE intent_uid='wi_storm_1';", acSt,
            sizeof(acSt));
  T_CHECK(0 == strcmp(acSt, "pending"));

  /* Claim #2 -> succeeds, retry_count=2, transitions to 'exhausted' */
  stClaim.bOk = DM_FALSE;
  T_CHECK(DM_OK == exec_db_job(job_claim_wake, &stClaim));
  T_CHECK(DM_TRUE == stClaim.bOk);
  T_CHECK(2 ==
          query_i64("SELECT retry_count FROM chat_wake_intent WHERE intent_uid='wi_storm_1';"));
  query_str("SELECT status FROM chat_wake_intent WHERE intent_uid='wi_storm_1';", acSt,
            sizeof(acSt));
  T_CHECK(0 == strcmp(acSt, "exhausted"));

  /* Claim #3 -> BLOCKED by storm breaker */
  stClaim.bOk = DM_TRUE;
  T_CHECK(DM_OK == exec_db_job(job_claim_wake, &stClaim));
  T_CHECK(DM_FALSE == stClaim.bOk);

  /* Boot cap <= 16: insert 20 distinct bots/convs/intents */
  for (iIdx = 0; iIdx < 20; iIdx++)
  {
    int64 i64B = 300 + iIdx;
    int64 i64C = 400 + iIdx;
    (void)snprintf(
        acSql, sizeof(acSql),
        "INSERT INTO chat_bot "
        "(id,bot_uid,proj_id,name,exec_device_id,bind_epoch,created_ms,updated_ms) "
        "VALUES (%lld,'bot_%lld',1,'CapBot','dev_primary',1,%lld,%lld);"
        "INSERT INTO chat_conv (id,conv_uid,proj_id,kind,title,dissolved,created_ms,updated_ms) "
        "VALUES (%lld,'conv_%lld',1,'dm_bot','CapConv',0,%lld,%lld);"
        "INSERT INTO chat_wake_intent "
        "(intent_uid,conv_id,bot_id,kind,task_id,retry_count,max_retries,created_ms,expires_ms,"
        "status) "
        "VALUES ('wi_cap_%d',%lld,%lld,'wake_coalesced',0,0,2,%lld,%lld,'pending');",
        (long long)i64B, (long long)i64B, (long long)i64Now, (long long)i64Now, (long long)i64C,
        (long long)i64C, (long long)i64Now, (long long)i64Now, iIdx, (long long)i64C,
        (long long)i64B, (long long)(i64Now + 10000LL), (long long)(i64Now + 600000LL));
    exec_sql(acSql);
  }
  memset(&stCol, 0, sizeof(stCol));
  stCol.i64NowMs = i64Now + 12000LL;
  T_CHECK(DM_OK == exec_db_job(job_collect_wake_only, &stCol));
  T_CHECK(BF_WAKE_REPLAY_MAX_BOOT == stCol.u32Collected);
}

/* ======================== TC-4: BF-1106 RED/YELLOW idle-boundary auto-handoff & drain
 * ======================== */

static void tc_04_bf1106_idle_boundary_auto_handoff_red_yellow_and_drain(void)
{
  bf_chat_handoff_eval_in_st stIn;
  bf_chat_handoff_eval_out_st stOut;
  int64 i64HandoffMsgsBefore = 0;
  int64 i64HandoffMsgsAfter = 0;

  bf_chat__handoff_reset_state();

  /* 1) Evaluate contract: 82% YELLOW requires BOTH bTaskBoundary && bIsIdleBoundary */
  g_astHandoffSlots[0].bUsed = DM_TRUE;
  g_astHandoffSlots[0].i64BotID = 21;
  g_astHandoffSlots[0].i64ConvID = 201;
  g_astHandoffSlots[0].u32TurnsSinceHandoff = 3u;

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64BotID = 21;
  stIn.i64ConvID = 201;
  stIn.u32ContextPct = 82u;
  stIn.u64ContextWindow = 1000000ULL;
  stIn.u64UsedTokens = 820000ULL;
  stIn.bIsIdleBoundary = DM_TRUE;
  stIn.bTaskBoundary = DM_FALSE;
  T_CHECK(DM_OK == bf_chat_handoff_evaluate(&stIn, &stOut));
  T_CHECK(BF_HANDOFF_ACT_PRE_COMPACT_SYNC_ADVISED == stOut.eAction);

  stIn.bTaskBoundary = DM_TRUE;
  T_CHECK(DM_OK == bf_chat_handoff_evaluate(&stIn, &stOut));
  T_CHECK(BF_HANDOFF_ACT_AUTO_HANDOFF == stOut.eAction);
  T_CHECK(0 == strcmp(stOut.acReason, "context_80_yellow_boundary"));

  /* 2) Settled-idle RED + bPendingAfterTurn drain on bot 20 (conv 200) */
  bf_chat__handoff_reset_state();
  g_astHandoffSlots[0].bUsed = DM_TRUE;
  g_astHandoffSlots[0].i64BotID = 20;
  g_astHandoffSlots[0].i64ConvID = 200;
  g_astHandoffSlots[0].u32CompactCount = 5u;
  g_astHandoffSlots[0].u32TurnsSinceHandoff = 4u;
  g_astHandoffSlots[0].bPendingAfterTurn = DM_TRUE;
  bf_str_copy(g_astHandoffSlots[0].acWatermarkZone, sizeof(g_astHandoffSlots[0].acWatermarkZone),
              "RED");

  i64HandoffMsgsBefore =
      query_i64("SELECT COUNT(1) FROM chat_msg WHERE conv_id=200 AND msg_kind='session_handoff';");
  T_CHECK(DM_OK == bf_chat_handoff_on_turn_idle(20, 200));
  drain_loop_ms(300u, 0u);
  T_CHECK(DM_FALSE == g_astHandoffSlots[0].bPendingAfterTurn);
  i64HandoffMsgsAfter =
      query_i64("SELECT COUNT(1) FROM chat_msg WHERE conv_id=200 AND msg_kind='session_handoff';");
  T_CHECK(i64HandoffMsgsAfter == (i64HandoffMsgsBefore + 1));

  /* 3) Settled-idle YELLOW (>=80%, 0 active tasks) via bf_chat__handoff_trigger_idle_eval on bot 21
   */
  g_astHandoffSlots[1].bUsed = DM_TRUE;
  g_astHandoffSlots[1].i64BotID = 21;
  g_astHandoffSlots[1].i64ConvID = 201;
  g_astHandoffSlots[1].u32TurnsSinceHandoff = 3u;
  bf_chat__handoff_sync_metrics(21, 201, 84u, 0u, 0u);
  i64HandoffMsgsBefore =
      query_i64("SELECT COUNT(1) FROM chat_msg WHERE conv_id=201 AND msg_kind='session_handoff';");
  bf_chat__handoff_trigger_idle_eval(21, 201, 840000ULL, 1000000ULL, "yellow_idle_boundary");
  drain_loop_ms(300u, 0u);
  i64HandoffMsgsAfter =
      query_i64("SELECT COUNT(1) FROM chat_msg WHERE conv_id=201 AND msg_kind='session_handoff';");
  T_CHECK(i64HandoffMsgsAfter == (i64HandoffMsgsBefore + 1));
}

/* ======================== TC-5: BF-1106 Guardrails (mid-turn/queued/approval/rework/G3/G4)
 * ======================== */

static void tc_05_bf1106_guardrails_mid_turn_queued_rework_and_g3_g4(void)
{
  int64 i64Now = bf_now_utc_ms();
  char acSql[1024];
  bf_chat_handoff_eval_in_st stIn;
  bf_chat_handoff_eval_out_st stOut;
  int64 i64Before = 0;

  /* Baseline: bot 20 is clean idle */
  T_CHECK(DM_TRUE == db_can_auto_idle(20, 200));

  /* (a) Active streaming & cancelling turns block */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_turn (id,turn_uid,proj_id,conv_id,bot_id,exec_device_id,status,started_ms) "
      "VALUES (7001,'tu_act_7001',1,200,20,'dev_primary','streaming',%lld);",
      (long long)i64Now);
  exec_sql(acSql);
  T_CHECK(DM_FALSE == db_can_auto_idle(20, 200));
  exec_sql("UPDATE chat_turn SET status='cancelling' WHERE id=7001;");
  T_CHECK(DM_FALSE == db_can_auto_idle(20, 200));
  exec_sql("UPDATE chat_turn SET status='done' WHERE id=7001;");
  T_CHECK(DM_TRUE == db_can_auto_idle(20, 200));

  /* (b) Queued chat_msg & unconsumed chat_unread_pending block; consumed row MUST NOT block */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_msg (id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,msg_kind,"
      "body_text,queue_state,created_ms,updated_ms) VALUES "
      "(7002,'msg_q_7002',200,99,'human',0,'text','wait for me','QUEUED',%lld,%lld);",
      (long long)i64Now, (long long)i64Now);
  exec_sql(acSql);
  T_CHECK(DM_FALSE == db_can_auto_idle(20, 200));
  exec_sql("UPDATE chat_msg SET queue_state='DISPATCHED' WHERE id=7002;");
  T_CHECK(DM_TRUE == db_can_auto_idle(20, 200));

  /* Persisted consumed unread row (want_wake=1, consumed_turn_id=42) does NOT block auto-handoff */
  (void)snprintf(acSql, sizeof(acSql),
                 "INSERT INTO chat_unread_pending "
                 "(conv_id,bot_id,msg_id,conv_seq,want_wake,consumed_turn_id,created_ms) "
                 "VALUES (200,20,7002,99,1,42,%lld);",
                 (long long)i64Now);
  exec_sql(acSql);
  T_CHECK(DM_TRUE == db_can_auto_idle(20, 200));
  /* Unconsumed unread row (want_wake=1, consumed_turn_id=0) DOES block auto-handoff */
  (void)snprintf(acSql, sizeof(acSql),
                 "INSERT INTO chat_unread_pending "
                 "(conv_id,bot_id,msg_id,conv_seq,want_wake,consumed_turn_id,created_ms) "
                 "VALUES (200,20,7003,100,1,0,%lld);",
                 (long long)i64Now);
  exec_sql(acSql);
  T_CHECK(DM_FALSE == db_can_auto_idle(20, 200));
  exec_sql("UPDATE chat_unread_pending SET consumed_turn_id=43 WHERE msg_id=7003;");
  T_CHECK(DM_TRUE == db_can_auto_idle(20, 200));

  /* End-to-end proof: persisted consumed unread rows (consumed_turn_id=42,43) do NOT block live
   * settled-idle auto-handoff! */
  bf_chat__handoff_reset_state();
  g_astHandoffSlots[0].bUsed = DM_TRUE;
  g_astHandoffSlots[0].i64BotID = 20;
  g_astHandoffSlots[0].i64ConvID = 200;
  g_astHandoffSlots[0].u32CompactCount = 5u;
  g_astHandoffSlots[0].u32TurnsSinceHandoff = 4u;
  g_astHandoffSlots[0].bPendingAfterTurn = DM_TRUE;
  i64Before =
      query_i64("SELECT COUNT(1) FROM chat_msg WHERE conv_id=200 AND msg_kind='session_handoff';");
  T_CHECK(DM_OK == bf_chat_handoff_on_turn_idle(20, 200));
  drain_loop_ms(300u, 0u);
  T_CHECK(DM_FALSE == g_astHandoffSlots[0].bPendingAfterTurn);
  T_CHECK(
      (i64Before + 1) ==
      query_i64("SELECT COUNT(1) FROM chat_msg WHERE conv_id=200 AND msg_kind='session_handoff';"));

  /* (c) Pending approval blocks */
  exec_sql("INSERT INTO sec_gate_pending (todo_id,bot_id,status) VALUES ('td_1',20,'pending');");
  T_CHECK(DM_FALSE == db_can_auto_idle(20, 200));
  exec_sql("UPDATE sec_gate_pending SET status='approved' WHERE todo_id='td_1';");
  T_CHECK(DM_TRUE == db_can_auto_idle(20, 200));

  /* (d) Active / rework task blocks & MUST NOT fire settled-idle handoff */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO task_item (id,task_uid,proj_id,assignee_bot_id,title,status,reject_count,"
      "created_ms,updated_ms) VALUES (950,'tsk_rework_950',1,20,'ReworkTask','DOING',1,%lld,%lld);",
      (long long)i64Now, (long long)i64Now);
  exec_sql(acSql);
  T_CHECK(DM_FALSE == db_can_auto_idle(20, 200));

  bf_chat__handoff_reset_state();
  g_astHandoffSlots[0].bUsed = DM_TRUE;
  g_astHandoffSlots[0].i64BotID = 20;
  g_astHandoffSlots[0].i64ConvID = 200;
  g_astHandoffSlots[0].u32CompactCount = 5u;
  g_astHandoffSlots[0].u32TurnsSinceHandoff = 5u;
  g_astHandoffSlots[0].bPendingAfterTurn = DM_TRUE;
  i64Before =
      query_i64("SELECT COUNT(1) FROM chat_msg WHERE conv_id=200 AND msg_kind='session_handoff';");
  T_CHECK(DM_OK == bf_chat_handoff_on_turn_idle(20, 200));
  drain_loop_ms(200u, 0u);
  T_CHECK(
      i64Before ==
      query_i64("SELECT COUNT(1) FROM chat_msg WHERE conv_id=200 AND msg_kind='session_handoff';"));
  /* Pending flag preserved while blocked by rework task */
  T_CHECK(DM_TRUE == g_astHandoffSlots[0].bPendingAfterTurn);

  /* Once rework task moves to REVIEW, bot is clear */
  exec_sql("UPDATE task_item SET status='REVIEW' WHERE id=950;");
  T_CHECK(DM_TRUE == db_can_auto_idle(20, 200));

  /* (e) G3 hourly cap (=3) & G4 same_blocker_streak (=2) still block */
  bf_chat__handoff_reset_state();
  g_astHandoffSlots[0].bUsed = DM_TRUE;
  g_astHandoffSlots[0].i64BotID = 20;
  g_astHandoffSlots[0].i64ConvID = 200;
  g_astHandoffSlots[0].u32TurnsSinceHandoff = 5u;
  g_astHandoffSlots[0].u32HourlyTsCnt = 3u;
  g_astHandoffSlots[0].ai64HourlyTsMs[0] = i64Now - 600000LL;
  g_astHandoffSlots[0].ai64HourlyTsMs[1] = i64Now - 400000LL;
  g_astHandoffSlots[0].ai64HourlyTsMs[2] = i64Now - 200000LL;
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64BotID = 20;
  stIn.i64ConvID = 200;
  stIn.u32CompactCount = 5u;
  stIn.bIsIdleBoundary = DM_TRUE;
  stIn.bTaskBoundary = DM_TRUE;
  stIn.i64NowMs = i64Now;
  T_CHECK(DM_OK == bf_chat_handoff_evaluate(&stIn, &stOut));
  T_CHECK(BF_HANDOFF_ACT_BLOCKED_GUARD == stOut.eAction);
  T_CHECK(0 == strcmp(stOut.acGuardCode, "G3"));

  g_astHandoffSlots[0].u32HourlyTsCnt = 0u;
  bf_str_copy(g_astHandoffSlots[0].acLastBlockerFp, sizeof(g_astHandoffSlots[0].acLastBlockerFp),
              "link_err_same");
  g_astHandoffSlots[0].u32SameBlockerStreak = 2u;
  stIn.pcBlockerFpOpt = "link_err_same";
  T_CHECK(DM_OK == bf_chat_handoff_evaluate(&stIn, &stOut));
  T_CHECK(BF_HANDOFF_ACT_CIRCUIT_OPEN == stOut.eAction);
  T_CHECK(0 == strcmp(stOut.acGuardCode, "G4"));
}

int main(void)
{
  char acTmpDir[384];

  setup_env(acTmpDir, sizeof(acTmpDir));
  seed_basic_entities();

  tc_01_bf1104_durable_wake_and_orphan_queued_replay();
  tc_02_bf1104_skip_done_terminal_expired_follower();
  tc_03_bf1104_storm_breaker_and_boot_cap();
  tc_04_bf1106_idle_boundary_auto_handoff_red_yellow_and_drain();
  tc_05_bf1106_guardrails_mid_turn_queued_rework_and_g3_g4();

  teardown_env(acTmpDir);
  T_CHECK(0u == dm_mem_leaked_bytes());
  (void)printf("[PASS] test_bf1104_1106_wake_replay_handoff (5/5, 0B leak)\n");
  return 0;
}
