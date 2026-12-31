/**
 ******************************************************************************
 * @file    test_bf923_sync_p0b_guard.c
 * @brief   BF-923 P0b unit tests:
 *          - TC-BF923-01 (F1): chat_sync__msg_apply_db monotonic queue_state
 *            (DISPATCHED/SENT/WITHDRAWN never regress to QUEUED) + clamp stale
 *            (>300s) or superseded (conv_seq < existing DISPATCHED/SENT) remote
 *            QUEUED -> SENT while preserving fresh tail failover QUEUED;
 *          - TC-BF923-02 (F2): bf_chat__db_claim_fed_rows pre-claim quarantine
 *            of stale remote QUEUED rows while preserving fresh remote failover
 *            rows and local human delivery_mode='queue' / preempt rows;
 *          - TC-BF923-03 (F3): bf_biz_task_sync.c LWW (updated_ms) + monotonic
 *            terminal guard on task_item (ACCEPTED/DONE/CANCELED) & task_batch
 *            (DONE/TIMED_OUT), plus forward progress still allowed;
 *          - TC-BF923-04 (F4): bf_biz_task_stall.c active-window (12h) guard
 *            suppresses ancient synced TODOs while alerting recent stalled TODOs.
 ******************************************************************************
 */

#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/task/bf_biz_task.h"
#include "biz/task/bf_biz_task_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include "../../common/bf_test_db_fixture.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define t923_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define t923_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
#endif

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define CHECK_EQ(a, b)                                                                             \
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

typedef struct t923_disp_cap
{
  uint32 u32StallGuard;
  int64 ai64BotIDs[8];
  char aacPrompts[8][512];
} t923_disp_cap_st;

static t923_disp_cap_st g_stDisp;

static void t923__pump_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    t923_sleep_ms(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void t923__on_dispatch(dm_in const bf_chat_dispatch_out_st *pstOut, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL == pstOut)
    return;
  if ((NULL != pstOut->pcMergedPrompt) && (NULL != strstr(pstOut->pcMergedPrompt, "[STALL_GUARD")))
  {
    if (g_stDisp.u32StallGuard < 8u)
    {
      g_stDisp.ai64BotIDs[g_stDisp.u32StallGuard] = pstOut->i64BotID;
      bf_str_copy(g_stDisp.aacPrompts[g_stDisp.u32StallGuard], sizeof(g_stDisp.aacPrompts[0]),
                  pstOut->pcMergedPrompt);
    }
    g_stDisp.u32StallGuard++;
  }
  bf_chat__cache_set_active_turn(pstOut->i64BotID, 0, 0);
  bf_chat_mailbox_mark_idle(pstOut->i64BotID, pstOut->i64TurnID);
}

typedef struct t923_db_ctx
{
  const char *pcSql;
  const char *pcEntity;
  const char *pcUid;
  const char *pcJson;
  char acOut1[128];
  char acOut2[128];
  int64 i64Out1;
  uint32 u32ClaimedCnt;
  int64 ai64ClaimedIDs[BF_CHAT_BATCH_MSG_MAX];
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TurnID;
  int64 i64Now;
  int iPending;
  int iRc;
} t923_db_ctx_st;

static void t923__db_done(dm_in int iRc, dm_io void *pvU)
{
  t923_db_ctx_st *pstC = (t923_db_ctx_st *)pvU;
  pstC->iRc = iRc;
  pstC->iPending = 0;
}

static int t923__run_db(dm_in int (*pfWork)(dm_in dm_db_st *, dm_io void *),
                        dm_io t923_db_ctx_st *pstC)
{
  int iRc = DM_OK;
  pstC->iPending = 1;
  pstC->iRc = DM_FAILD;
  iRc = dm_db_submit(pfWork, t923__db_done, pstC);
  if (DM_OK != iRc)
    return iRc;
  while (0 != pstC->iPending)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    t923_sleep_ms(2u);
  }
  return pstC->iRc;
}

static int t923__exec_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  t923_db_ctx_st *pstC = (t923_db_ctx_st *)pvU;
  return dm_db_exec(pstDb, pstC->pcSql);
}

static int t923__exec_sql(dm_in const char *pcSql)
{
  t923_db_ctx_st stC;
  memset(&stC, 0, sizeof(stC));
  stC.pcSql = pcSql;
  return t923__run_db(t923__exec_job, &stC);
}

static int t923__apply_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  t923_db_ctx_st *pstC = (t923_db_ctx_st *)pvU;
  bf__sync_entity_st *pstEnt = sync__find_entity(pstC->pcEntity);
  if ((NULL == pstEnt) || (NULL == pstEnt->stReg.pfApply))
    return DM_NOT_FOUND;
  return pstEnt->stReg.pfApply(pstDb, pstC->pcUid, pstC->pcJson, pstEnt->stReg.pvCtx);
}

static int t923__sync_apply(dm_in const char *pcEntity, dm_in const char *pcUid,
                            dm_in const char *pcJson)
{
  t923_db_ctx_st stC;
  memset(&stC, 0, sizeof(stC));
  stC.pcEntity = pcEntity;
  stC.pcUid = pcUid;
  stC.pcJson = pcJson;
  return t923__run_db(t923__apply_job, &stC);
}

static int t923__query_str2_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  t923_db_ctx_st *pstC = (t923_db_ctx_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstC->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    bf_str_copy(pstC->acOut1, sizeof(pstC->acOut1), dm_db_col_text(pstS, 0));
    bf_str_copy(pstC->acOut2, sizeof(pstC->acOut2), dm_db_col_text(pstS, 1));
    pstC->i64Out1 = dm_db_col_int64(pstS, 2);
  }
  else
  {
    iRc = DM_NOT_FOUND;
  }
  dm_db_finalize(pstS);
  return iRc;
}

static int t923__query_str2(dm_in const char *pcSql, dm_out char *pcOut1, dm_in size_t uCap1,
                            dm_out char *pcOut2, dm_in size_t uCap2, dm_out int64 *pi64Out)
{
  t923_db_ctx_st stC;
  int iRc = DM_OK;
  memset(&stC, 0, sizeof(stC));
  stC.pcSql = pcSql;
  iRc = t923__run_db(t923__query_str2_job, &stC);
  if (DM_OK == iRc)
  {
    if (NULL != pcOut1)
      bf_str_copy(pcOut1, uCap1, stC.acOut1);
    if (NULL != pcOut2)
      bf_str_copy(pcOut2, uCap2, stC.acOut2);
    if (NULL != pi64Out)
      *pi64Out = stC.i64Out1;
  }
  return iRc;
}

static int t923__claim_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  t923_db_ctx_st *pstC = (t923_db_ctx_st *)pvU;
  bf_fed_msg_row_st astRows[BF_CHAT_BATCH_MSG_MAX];
  bf_chat_rt_snap_st stSnap;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  memset(astRows, 0, sizeof(astRows));
  memset(&stSnap, 0, sizeof(stSnap));
  bf_str_copy(stSnap.acLocalDeviceID, sizeof(stSnap.acLocalDeviceID), "dev_local");
  iRc = bf_chat__db_claim_fed_rows(pstDb, DM_FALSE, pstC->i64ConvID, pstC->i64BotID,
                                   pstC->i64TurnID, pstC->i64Now, &stSnap, astRows,
                                   pstC->ai64ClaimedIDs, &pstC->u32ClaimedCnt);
  for (u32I = 0u; u32I < pstC->u32ClaimedCnt; u32I++)
  {
    if (NULL != astRows[u32I].pcBodyText)
      dm_free_tag(astRows[u32I].pcBodyText);
    if (NULL != astRows[u32I].pcAttachmentsJson)
      dm_free_tag(astRows[u32I].pcAttachmentsJson);
  }
  return iRc;
}

static int t923__init_env(dm_in const char *pcDbPath)
{
  bf_svc_push_hooks_st stPushH;
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_chat_hooks_st stChatH;

  dm_set_init_phase(DM_TRUE);
  if (DM_OK != dm_db_open(pcDbPath))
    goto fail;
  if (DM_OK != bf_svc_sched_init(DM_TRUE, 1u))
    goto fail;
  memset(&stPushH, 0, sizeof(stPushH));
  if (DM_OK != bf_svc_push_init(&stPushH))
    goto fail;
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_local";
  (void)bf_svc_sync_init(&stSyncOpt);
  bf_svc_sync_set_epoch(1u, DM_TRUE);
  if (DM_OK != bf_biz_workspace_init(NULL))
    goto fail;
  memset(&stChatH, 0, sizeof(stChatH));
  stChatH.pcLocalDeviceID = "dev_local";
  stChatH.pfOnDispatch = t923__on_dispatch;
  if (DM_OK != bf_biz_chat_init(&stChatH))
    goto fail;
  if (DM_OK != bf_biz_task_init_with_defaults(NULL, NULL))
    goto fail;
  dm_set_init_phase(DM_FALSE);
  return DM_OK;
fail:
  dm_set_init_phase(DM_FALSE);
  return DM_FAILD;
}

static void t923__fini_env(void)
{
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  t923__pump_ms(10u);
}

static int tc_bf923_01_chat_sync_queued_clamp_and_monotonic(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[576];
  char acSql[1536];
  char acJson[1024];
  char acQ[64];
  char acBody[128];
  int64 i64Now = bf_now_utc_ms();
  int64 i64Stale = i64Now - 600000LL;
  int64 i64Fresh = i64Now - 10000LL;
  int64 i64Dummy = 0;

  CHECK_EQ(bf_test_db_fixture_make_dir("bf923_01", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/t923_01.sqlite", acDir);
  CHECK_EQ(t923__init_env(acDb), DM_OK);

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id,proj_uid,name,manager_bot_id,created_ms,updated_ms) "
      "VALUES(1,'prj_923','P923',10,%lld,%lld);"
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,created_ms,updated_ms) "
      "VALUES(10,'bot_923',1,'B923','dev_local',%lld,%lld);"
      "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,last_seq,created_ms,updated_ms) "
      "VALUES(100,'conv_923',1,'dm_human','DM',5,%lld,%lld);"
      "INSERT INTO chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,msg_kind,body_text,"
      "queue_state,status,origin_device_id,created_ms,updated_ms) VALUES "
      "(1,'m_disp',100,1,'human','text','local_disp','DISPATCHED','done','dev_local',%lld,%lld),"
      "(2,'m_sent',100,2,'human','text','local_sent','SENT','done','dev_local',%lld,%lld),"
      "(3,'m_wd',100,3,'human','text','local_wd','WITHDRAWN','done','dev_local',%lld,%lld),"
      "(5,'m_hi',100,5,'human','text','hi_sent','SENT','done','dev_local',%lld,%lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now);
  CHECK_EQ(t923__exec_sql(acSql), DM_OK);

  /* (a) Monotonic ON CONFLICT: local DISPATCHED/SENT/WITHDRAWN never regress to QUEUED */
  {
    static const char *const kUids[3] = {"m_disp", "m_sent", "m_wd"};
    static const char *const kExpect[3] = {"DISPATCHED", "SENT", "WITHDRAWN"};
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < 3u; u32I++)
    {
      (void)snprintf(
          acJson, sizeof(acJson),
          "{\"conv_uid\":\"conv_923\",\"conv_seq\":%u,\"sender_type\":\"human\","
          "\"body_text\":\"stale_overwrite\",\"queue_state\":\"QUEUED\",\"status\":\"done\","
          "\"origin_device_id\":\"dev_local\",\"created_ms\":%lld,\"updated_ms\":%lld}",
          (unsigned)(u32I + 1u), (long long)i64Fresh, (long long)(i64Now + 1000LL));
      CHECK_EQ(t923__sync_apply("msg", kUids[u32I], acJson), DM_OK);
      (void)snprintf(acSql, sizeof(acSql),
                     "SELECT queue_state, body_text, id FROM chat_msg WHERE msg_uid='%s';",
                     kUids[u32I]);
      CHECK_EQ(t923__query_str2(acSql, acQ, sizeof(acQ), acBody, sizeof(acBody), &i64Dummy), DM_OK);
      CHECK(0 == strcmp(acQ, kExpect[u32I]));
    }
  }

  /* (b1) Stale remote QUEUED (>300s) -> clamped to SENT, history preserved */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"conv_uid\":\"conv_923\",\"conv_seq\":6,\"sender_type\":\"human\","
                 "\"body_text\":\"old_remote_body\",\"queue_state\":\"QUEUED\",\"status\":\"done\","
                 "\"origin_device_id\":\"dev_peer_a\",\"created_ms\":%lld,\"updated_ms\":%lld}",
                 (long long)i64Stale, (long long)i64Stale);
  CHECK_EQ(t923__sync_apply("msg", "m_stale_rem", acJson), DM_OK);
  CHECK_EQ(t923__query_str2(
               "SELECT queue_state, body_text, id FROM chat_msg WHERE msg_uid='m_stale_rem';", acQ,
               sizeof(acQ), acBody, sizeof(acBody), &i64Dummy),
           DM_OK);
  CHECK(0 == strcmp(acQ, "SENT"));
  CHECK(0 == strcmp(acBody, "old_remote_body"));

  /* (b2) Fresh remote QUEUED with lower conv_seq (4 < existing 5) -> clamped to SENT */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"conv_uid\":\"conv_923\",\"conv_seq\":4,\"sender_type\":\"human\","
                 "\"body_text\":\"superseded_rem\",\"queue_state\":\"QUEUED\",\"status\":\"done\","
                 "\"origin_device_id\":\"dev_peer_b\",\"created_ms\":%lld,\"updated_ms\":%lld}",
                 (long long)i64Fresh, (long long)i64Fresh);
  CHECK_EQ(t923__sync_apply("msg", "m_low_seq_rem", acJson), DM_OK);
  CHECK_EQ(t923__query_str2(
               "SELECT queue_state, body_text, id FROM chat_msg WHERE msg_uid='m_low_seq_rem';",
               acQ, sizeof(acQ), acBody, sizeof(acBody), &i64Dummy),
           DM_OK);
  CHECK(0 == strcmp(acQ, "SENT"));
  CHECK(0 == strcmp(acBody, "superseded_rem"));

  /* (b3) Live Primary failover: fresh remote tail QUEUED (conv_seq=20 > max) stays QUEUED */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"conv_uid\":\"conv_923\",\"conv_seq\":20,\"sender_type\":\"human\","
                 "\"body_text\":\"live_failover\",\"queue_state\":\"QUEUED\",\"status\":\"done\","
                 "\"origin_device_id\":\"dev_peer_a\",\"created_ms\":%lld,\"updated_ms\":%lld}",
                 (long long)i64Fresh, (long long)i64Fresh);
  CHECK_EQ(t923__sync_apply("msg", "m_live_tail", acJson), DM_OK);
  CHECK_EQ(t923__query_str2(
               "SELECT queue_state, body_text, id FROM chat_msg WHERE msg_uid='m_live_tail';", acQ,
               sizeof(acQ), acBody, sizeof(acBody), &i64Dummy),
           DM_OK);
  CHECK(0 == strcmp(acQ, "QUEUED"));
  CHECK(0 == strcmp(acBody, "live_failover"));

  t923__fini_env();
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

static int tc_bf923_02_claim_pre_quarantine_preserves_local_queue(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[576];
  char acSql[1536];
  char acQ[64];
  char acBody[128];
  int64 i64Now = bf_now_utc_ms();
  int64 i64Stale = i64Now - 600000LL;
  int64 i64Fresh = i64Now - 10000LL;
  int64 i64Fed = 0;
  t923_db_ctx_st stClaim;

  CHECK_EQ(bf_test_db_fixture_make_dir("bf923_02", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/t923_02.sqlite", acDir);
  CHECK_EQ(t923__init_env(acDb), DM_OK);

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id,proj_uid,name,manager_bot_id,created_ms,updated_ms) "
      "VALUES(1,'prj_c','PC',10,%lld,%lld);"
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,created_ms,updated_ms) "
      "VALUES(10,'bot_c',1,'BC','dev_local',%lld,%lld);"
      "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,last_seq,created_ms,updated_ms) "
      "VALUES(200,'conv_c',1,'dm_human','DM',4,%lld,%lld);"
      "INSERT INTO chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,msg_kind,body_text,"
      "queue_state,fed_turn_id,status,origin_device_id,created_ms,updated_ms) VALUES "
      "(201,'m_rem_stale',200,1,'human','text','stale_rem','QUEUED',0,'done','dev_peer',%lld,%lld),"
      "(202,'m_loc_old',200,2,'human','text','local_q_preempt','QUEUED',0,'done','dev_local',%lld,"
      "%lld),"
      "(203,'m_empty_dev',200,3,'human','text','legacy_local','QUEUED',0,'done','',%lld,%lld),"
      "(204,'m_rem_fresh',200,4,'human','text','fresh_failover','QUEUED',0,'done','dev_peer',%lld,"
      "%lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Stale, (long long)i64Stale, (long long)i64Stale,
      (long long)i64Stale, (long long)i64Stale, (long long)i64Stale, (long long)i64Fresh,
      (long long)i64Fresh);
  CHECK_EQ(t923__exec_sql(acSql), DM_OK);

  memset(&stClaim, 0, sizeof(stClaim));
  stClaim.i64ConvID = 200;
  stClaim.i64BotID = 10;
  stClaim.i64TurnID = 9001;
  stClaim.i64Now = i64Now;
  CHECK_EQ(t923__run_db(t923__claim_job, &stClaim), DM_OK);
  CHECK_EQ(stClaim.u32ClaimedCnt, 3u);
  CHECK_EQ(stClaim.ai64ClaimedIDs[0], 202);
  CHECK_EQ(stClaim.ai64ClaimedIDs[1], 203);
  CHECK_EQ(stClaim.ai64ClaimedIDs[2], 204);

  /* Stale remote row #201 quarantined to SENT with fed_turn_id=0 */
  CHECK_EQ(
      t923__query_str2("SELECT queue_state, body_text, fed_turn_id FROM chat_msg WHERE id=201;",
                       acQ, sizeof(acQ), acBody, sizeof(acBody), &i64Fed),
      DM_OK);
  CHECK(0 == strcmp(acQ, "SENT"));
  CHECK_EQ(i64Fed, 0);

  /* Local human queued row #202 (>300s old) MUST remain claimable and be DISPATCHED */
  CHECK_EQ(
      t923__query_str2("SELECT queue_state, body_text, fed_turn_id FROM chat_msg WHERE id=202;",
                       acQ, sizeof(acQ), acBody, sizeof(acBody), &i64Fed),
      DM_OK);
  CHECK(0 == strcmp(acQ, "DISPATCHED"));
  CHECK_EQ(i64Fed, 9001);

  t923__fini_env();
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

static int tc_bf923_03_task_sync_lww_and_monotonic_terminal(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[576];
  char acSql[1536];
  char acJson[1024];
  char acSt[64];
  char acTitle[128];
  int64 i64Now = bf_now_utc_ms();
  int64 i64Upd = 0;

  CHECK_EQ(bf_test_db_fixture_make_dir("bf923_03", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/t923_03.sqlite", acDir);
  CHECK_EQ(t923__init_env(acDb), DM_OK);

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id,proj_uid,name,manager_bot_id,created_ms,updated_ms) "
      "VALUES(1,'prj_t','PT',10,%lld,%lld);"
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,created_ms,updated_ms) "
      "VALUES(10,'bot_t',1,'BT','dev_local',%lld,%lld);"
      "INSERT INTO task_batch(id,batch_uid,proj_id,title,mode,total_cnt,done_cnt,wakeup_bot_id,"
      "status,created_ms,updated_ms) VALUES "
      "(1,'bat_done',1,'BatchDone','ALL',1,1,10,'DONE',%lld,%lld),"
      "(2,'bat_to',1,'BatchTO','ALL',1,0,10,'TIMED_OUT',%lld,%lld);"
      "INSERT INTO task_item(id,task_uid,proj_id,assignee_bot_id,title,status,created_ms,"
      "updated_ms) VALUES "
      "(10,'tsk_acc',1,10,'AccTask','ACCEPTED',%lld,%lld),"
      "(11,'tsk_done',1,10,'DoneTask','DONE',%lld,%lld),"
      "(12,'tsk_can',1,10,'CanTask','CANCELED',%lld,%lld),"
      "(13,'tsk_fwd',1,10,'FwdTask','TODO',%lld,%lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now);
  CHECK_EQ(t923__exec_sql(acSql), DM_OK);

  /* (a) Stale LWW rejected on active task (updated_ms < existing) */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"proj_uid\":\"prj_t\",\"assignee_bot_uid\":\"bot_t\",\"title\":\"StaleOld\","
                 "\"status\":\"DOING\",\"created_ms\":%lld,\"updated_ms\":%lld}",
                 (long long)(i64Now - 9000LL), (long long)(i64Now - 5000LL));
  CHECK_EQ(t923__sync_apply("task", "tsk_fwd", acJson), DM_OK);
  CHECK_EQ(t923__query_str2("SELECT status, title, updated_ms FROM task_item WHERE id=13;", acSt,
                            sizeof(acSt), acTitle, sizeof(acTitle), &i64Upd),
           DM_OK);
  CHECK(0 == strcmp(acSt, "TODO"));
  CHECK(0 == strcmp(acTitle, "FwdTask"));

  /* (b) Terminal task_item resurrection blocked even with newer updated_ms */
  {
    static const char *const kUids[3] = {"tsk_acc", "tsk_done", "tsk_can"};
    static const char *const kExpect[3] = {"ACCEPTED", "DONE", "CANCELED"};
    static const char *const kTry[3] = {"TODO", "DOING", "REVIEW"};
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < 3u; u32I++)
    {
      (void)snprintf(acJson, sizeof(acJson),
                     "{\"proj_uid\":\"prj_t\",\"assignee_bot_uid\":\"bot_t\",\"title\":\"Zombie\","
                     "\"status\":\"%s\",\"created_ms\":%lld,\"updated_ms\":%lld}",
                     kTry[u32I], (long long)i64Now, (long long)(i64Now + 5000LL));
      CHECK_EQ(t923__sync_apply("task", kUids[u32I], acJson), DM_OK);
      (void)snprintf(acSql, sizeof(acSql),
                     "SELECT status, title, updated_ms FROM task_item WHERE task_uid='%s';",
                     kUids[u32I]);
      CHECK_EQ(t923__query_str2(acSql, acSt, sizeof(acSt), acTitle, sizeof(acTitle), &i64Upd),
               DM_OK);
      CHECK(0 == strcmp(acSt, kExpect[u32I]));
    }
  }

  /* (c) Terminal task_batch (DONE / TIMED_OUT) never regress to OPEN even with newer updated_ms */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"proj_uid\":\"prj_t\",\"title\":\"ZombieBat\",\"status\":\"OPEN\","
                 "\"done_cnt\":0,\"created_ms\":%lld,\"updated_ms\":%lld}",
                 (long long)i64Now, (long long)(i64Now + 5000LL));
  CHECK_EQ(t923__sync_apply("task_batch", "bat_done", acJson), DM_OK);
  CHECK_EQ(t923__sync_apply("task_batch", "bat_to", acJson), DM_OK);
  CHECK_EQ(t923__query_str2("SELECT status, title, updated_ms FROM task_batch WHERE id=1;", acSt,
                            sizeof(acSt), acTitle, sizeof(acTitle), &i64Upd),
           DM_OK);
  CHECK(0 == strcmp(acSt, "DONE"));
  CHECK_EQ(t923__query_str2("SELECT status, title, updated_ms FROM task_batch WHERE id=2;", acSt,
                            sizeof(acSt), acTitle, sizeof(acTitle), &i64Upd),
           DM_OK);
  CHECK(0 == strcmp(acSt, "TIMED_OUT"));

  /* (d) Legitimate forward progression (TODO -> ACCEPTED with newer updated_ms) succeeds */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"proj_uid\":\"prj_t\",\"assignee_bot_uid\":\"bot_t\",\"title\":\"FwdDone\","
                 "\"status\":\"ACCEPTED\",\"created_ms\":%lld,\"updated_ms\":%lld}",
                 (long long)i64Now, (long long)(i64Now + 2000LL));
  CHECK_EQ(t923__sync_apply("task", "tsk_fwd", acJson), DM_OK);
  CHECK_EQ(t923__query_str2("SELECT status, title, updated_ms FROM task_item WHERE id=13;", acSt,
                            sizeof(acSt), acTitle, sizeof(acTitle), &i64Upd),
           DM_OK);
  CHECK(0 == strcmp(acSt, "ACCEPTED"));
  CHECK(0 == strcmp(acTitle, "FwdDone"));

  t923__fini_env();
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

static int tc_bf923_04_stall_guard_active_window(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[576];
  char acSql[1536];
  int64 i64Now = bf_now_utc_ms();
  int64 i64Ancient = i64Now - (24LL * 3600LL * 1000LL);
  int64 i64Recent = i64Now - 5000LL;

  CHECK_EQ(bf_test_db_fixture_make_dir("bf923_04", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/t923_04.sqlite", acDir);
  memset(&g_stDisp, 0, sizeof(g_stDisp));
  CHECK_EQ(t923__init_env(acDb), DM_OK);
  bf_task_stall_configure(40u, 60000u);

  (void)snprintf(acSql, sizeof(acSql),
                 "INSERT INTO chat_proj(id,proj_uid,name,manager_bot_id,created_ms,updated_ms) "
                 "VALUES(1,'prj_s','PS',10,%lld,%lld);"
                 "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,org_role,retired_ms,"
                 "created_ms,updated_ms) VALUES "
                 "(10,'b_sup',1,'Sup','dev_local','director',0,%lld,%lld),"
                 "(11,'b_old',1,'Old','dev_local','worker',0,%lld,%lld),"
                 "(12,'b_new',1,'New','dev_local','worker',0,%lld,%lld);"
                 "INSERT INTO task_item(id,task_uid,proj_id,assignee_bot_id,creator_bot_id,title,"
                 "status,created_ms,updated_ms) VALUES "
                 "(301,'tsk_ancient',1,11,10,'Ancient 24h synced TODO','TODO',%lld,%lld),"
                 "(302,'tsk_recent',1,12,10,'Recent stalled TODO','TODO',%lld,%lld);",
                 (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
                 (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
                 (long long)i64Ancient, (long long)i64Ancient, (long long)i64Recent,
                 (long long)i64Recent);
  CHECK_EQ(t923__exec_sql(acSql), DM_OK);

  t923__pump_ms(60u);
  CHECK_EQ(bf_task_stall_sweep_now(), DM_OK);
  t923__pump_ms(120u);

  /* Only recent #302 triggers STALL_GUARD; ancient 24h #301 MUST NOT fire */
  CHECK_EQ(g_stDisp.u32StallGuard, 1u);
  CHECK_EQ(g_stDisp.ai64BotIDs[0], 10);
  CHECK(NULL != strstr(g_stDisp.aacPrompts[0], "#302"));
  CHECK(NULL == strstr(g_stDisp.aacPrompts[0], "#301"));

  t923__fini_env();
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

int main(void)
{
  if (0 != tc_bf923_01_chat_sync_queued_clamp_and_monotonic())
    return 1;
  if (0 != tc_bf923_02_claim_pre_quarantine_preserves_local_queue())
    return 1;
  if (0 != tc_bf923_03_task_sync_lww_and_monotonic_terminal())
    return 1;
  if (0 != tc_bf923_04_stall_guard_active_window())
    return 1;
  (void)printf("[PASS] test_bf923_sync_p0b_guard (4/4)\n");
  return 0;
}
