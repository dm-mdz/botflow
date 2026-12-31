/**
 ******************************************************************************
 * @file    test_bf1186_steer_retract_push.c
 * @brief   P0 BF-1186 BE retraction push hardening L1 regression tests:
 *          1. STREAM_RELOCATE on steer + turn_finish emits:
 *             - TOPIC_MSG msg_deleted(old_id)
 *             - TOPIC_MSG msg_created(new_id, replaced_msg_id=old_id)
 *             - TOPIC_TURN_STREAM turn.finish(done, msg_id=new_id, replaced_msg_id=old_id)
 *             (and non-relocated turn_finish omits replaced_msg_id);
 *          2. bf_chat_turn_precreate_msg pruning old empty streaming row emits:
 *             - TOPIC_MSG msg_deleted(old_id)
 *             - TOPIC_TURN_STREAM segment_reset(empty_discarded, flushed_msg_id=old_id,
 *               next_msg_id=new_id, next_conv_seq=new_seq)
 *             - TOPIC_MSG msg_created(streaming, msg_id=new_id, replaced_msg_id=old_id);
 *          3. bf_chat_turn_flush_segment_v2 relocate emits:
 *             - TOPIC_MSG msg_deleted(old_id)
 *             - TOPIC_MSG msg_created(new_id, replaced_msg_id=old_id)
 *             - TOPIC_TURN_STREAM segment_reset(flushed_msg_id=new_id, replaced_msg_id=old_id);
 *          4. Remote-exec empty pre-steer bf_acp__rstream_cache_flush_for_steer
 *             discards empty streaming row & emits msg_deleted + empty_discarded segment_reset.
 ******************************************************************************
 */

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/mem.h>

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/chat/bf_biz_chat_stream_msg.h"
#include "common/bf_common_util.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define T_CHECK(cond)                                                                              \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

typedef struct push_ev_item
{
  uint16 u16Topic;
  char acJson[1536];
} push_ev_item_st;

typedef struct push_log
{
  push_ev_item_st astItems[64];
  uint32 u32Cnt;
} push_log_st;

static push_log_st g_stPush;

static int on_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                        dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  size_t uCopy = 0u;
  (void)u64ConnID;
  (void)pvUser;
  if ((NULL == pvJson) || (0u == u32Len) || (g_stPush.u32Cnt >= 64u))
  {
    return DM_OK;
  }
  uCopy = (u32Len < (sizeof(g_stPush.astItems[0].acJson) - 1u))
              ? (size_t)u32Len
              : (sizeof(g_stPush.astItems[0].acJson) - 1u);
  g_stPush.astItems[g_stPush.u32Cnt].u16Topic = u16TopicID;
  memcpy(g_stPush.astItems[g_stPush.u32Cnt].acJson, pvJson, uCopy);
  g_stPush.astItems[g_stPush.u32Cnt].acJson[uCopy] = '\0';
  g_stPush.u32Cnt++;
  return DM_OK;
}

static int on_chat_push_emit(dm_in uint16 u16Topic, dm_in const char *pcTag,
                             dm_in const char *pcJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL != pcJson)
  {
    return push_emit(u16Topic, (NULL != pcTag) ? pcTag : "", pcJson, u32Len);
  }
  return DM_OK;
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

static void drain_ms(dm_in uint32 u32Ms)
{
  dm_timer_st stTmr;
  bool_t bTimedOut = DM_FALSE;
  bool_t bClosed = DM_FALSE;

  memset(&stTmr, 0, sizeof(stTmr));
  T_CHECK(0 == dm_timer_init(dm_default_loop(), &stTmr));
  stTmr.data = &bTimedOut;
  T_CHECK(0 == dm_timer_start(&stTmr, on_wait_timer, u32Ms, 0u));
  while (DM_FALSE == bTimedOut)
  {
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

static void pump_until(dm_in const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

typedef struct wait_id
{
  int iPending;
  int iRc;
  int64 i64ID;
} wait_id_st;

static void on_id_cb(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid, dm_io void *pvUser)
{
  wait_id_st *pstW = (wait_id_st *)pvUser;
  (void)pcUid;
  pstW->iRc = iRc;
  pstW->i64ID = i64ID;
  pstW->iPending--;
}

typedef struct wait_pre
{
  int iPending;
  int iRc;
  bf_chat_stream_msg_precreate_out_st stOut;
} wait_pre_st;

static void on_pre_cb(dm_in int iRc, dm_in const bf_chat_stream_msg_precreate_out_st *pstOut,
                      dm_io void *pvUser)
{
  wait_pre_st *pstW = (wait_pre_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending--;
}

typedef struct sql_job
{
  const char *pcSql;
  int iPending;
  int iRc;
} sql_job_st;

static int run_sql_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sql_job_st *pstJ = (sql_job_st *)pvUser;
  return dm_db_exec(pstDb, pstJ->pcSql);
}

static void on_sql_done(dm_in int iRc, dm_io void *pvUser)
{
  sql_job_st *pstJ = (sql_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending--;
}

static void exec_sql(dm_in const char *pcSql)
{
  sql_job_st stJ = {pcSql, 1, DM_OK};
  T_CHECK(DM_OK == dm_db_submit(run_sql_job, on_sql_done, &stJ));
  pump_until(&stJ.iPending);
  T_CHECK(DM_OK == stJ.iRc);
}

typedef struct scalar_job
{
  const char *pcSql;
  int64 i64Val;
  int iPending;
  int iRc;
} scalar_job_st;

static int run_scalar_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  scalar_job_st *pstJ = (scalar_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->pcSql, &pstS);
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

static void on_scalar_done(dm_in int iRc, dm_io void *pvUser)
{
  scalar_job_st *pstJ = (scalar_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending--;
}

static int64 query_i64(dm_in const char *pcSql)
{
  scalar_job_st stJ = {pcSql, 0, 1, DM_OK};
  T_CHECK(DM_OK == dm_db_submit(run_scalar_job, on_scalar_done, &stJ));
  pump_until(&stJ.iPending);
  T_CHECK(DM_OK == stJ.iRc);
  return stJ.i64Val;
}

static void setup_env(dm_out char *pcDir, dm_in size_t uCap)
{
  char acDb[512];
  bf_svc_push_hooks_st stPushHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_api_acp_hooks_st stAcpHooks;
  const char *pcBase = getenv("TMPDIR");
  if ((NULL == pcBase) || ('\0' == pcBase[0]))
  {
    pcBase = "/tmp";
  }

  memset(&g_stPush, 0, sizeof(g_stPush));
  (void)snprintf(pcDir, uCap, "%s/bf1186_ut_%llu", pcBase, (unsigned long long)dm_hrtime());
  T_CHECK(DM_OK == dm_fs_mkdir_p(pcDir, 0700));
  (void)snprintf(acDb, sizeof(acDb), "%s/bf1186.db", pcDir);

  dm_set_init_phase(DM_TRUE);
  T_CHECK(DM_OK == dm_db_open(acDb));
  T_CHECK(DM_OK == bf_svc_proc_init(NULL));
  T_CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = on_push_send;
  T_CHECK(DM_OK == bf_svc_push_init(&stPushHooks));
  T_CHECK(DM_OK == bf_svc_push_sub_add_local_only(1u, 0xFFFFFFFFu));

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_local";
  stChatHooks.pfPushEmit = on_chat_push_emit;
  T_CHECK(DM_OK == bf_biz_chat_init(&stChatHooks));

  memset(&stAcpHooks, 0, sizeof(stAcpHooks));
  stAcpHooks.pcDataDir = pcDir;
  stAcpHooks.bDispatchToBiz = DM_TRUE;
  T_CHECK(DM_OK == bf_api_acp_init(&stAcpHooks));
  dm_set_init_phase(DM_FALSE);

  exec_sql("INSERT INTO chat_conv (id, conv_uid, proj_id, kind, title, last_seq, "
           "created_ms, updated_ms) "
           "VALUES (100, 'conv_uid_100', 1, 'dm_human', 'BF1186', 2, 1000, 1000);"
           "INSERT INTO chat_turn (id, turn_uid, proj_id, conv_id, bot_id, status, "
           "exec_device_id, started_ms, fed_msg_ids_json) "
           "VALUES (500, 'trn_uid_500', 1, 100, 10, 'streaming', 'dev_local', 1000, '[1]'),"
           "(501, 'trn_uid_501', 1, 100, 10, 'streaming', 'dev_local', 1000, '[1]');"
           "INSERT INTO chat_msg (id, msg_uid, conv_id, conv_seq, client_msg_id, "
           "sender_type, sender_bot_id, msg_kind, body_text, card_json, attachments_json, "
           "queue_state, reply_to_msg_id, fed_turn_id, turn_id, status, origin_device_id, "
           "created_ms, updated_ms) "
           "VALUES (1, 'msg_u1', 100, 1, '', 'human', 0, 'text', 'hi', '{}', '[]', "
           "'SENT', 0, 500, 0, 'done', 'dev_local', 1000, 1000);");
}

static void teardown_env(dm_in const char *pcDir)
{
  bf_api_acp_fini();
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  bf_svc_proc_fini();
  dm_db_close();
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  if ((NULL != pcDir) && ('\0' != pcDir[0]))
  {
    (void)dm_fs_rm_rf(pcDir);
  }
}

static bf_chat_stream_msg_precreate_out_st precreate_sync(dm_in int64 i64TurnID,
                                                          dm_in bool_t bIsSegment)
{
  bf_chat_stream_msg_precreate_in_st stPre;
  wait_pre_st stW;

  memset(&stPre, 0, sizeof(stPre));
  memset(&stW, 0, sizeof(stW));
  stPre.i64TurnID = i64TurnID;
  stPre.i64ConvID = 100;
  stPre.i64BotID = 10;
  stPre.bIsSegment = bIsSegment;
  stPre.pcLocalDeviceID = "dev_local";
  stW.iPending = 1;
  T_CHECK(DM_OK == bf_chat_turn_precreate_msg(&stPre, on_pre_cb, &stW));
  pump_until(&stW.iPending);
  T_CHECK(DM_OK == stW.iRc);
  T_CHECK(stW.stOut.i64MsgID > 0);
  return stW.stOut;
}

/* === TC-1: STREAM_RELOCATE on steer + turn_finish emits msg_deleted + replaced_msg_id === */
static void tc_01_turn_finish_relocate_emits_replaced_msg_id(void)
{
  char acDir[512];
  bf_chat_stream_msg_precreate_out_st stOld;
  bf_chat_turn_finish_in_st stFin;
  wait_id_st stFinW;
  char acWantOldId[64];
  char acWantRepId[64];
  char acWantNewId[64];
  int32 i32DelIdx = -1;
  int32 i32NewIdx = -1;
  bool_t bSawStreamReplaced = DM_FALSE;
  uint32 u32I = 0u;

  setup_env(acDir, sizeof(acDir));
  stOld = precreate_sync(500, DM_FALSE);

  /* Human steer message arrives with higher conv_seq -> forces STREAM_RELOCATE on finish */
  exec_sql("INSERT INTO chat_msg (msg_uid, conv_id, conv_seq, client_msg_id, sender_type, "
           "sender_bot_id, msg_kind, body_text, card_json, attachments_json, queue_state, "
           "reply_to_msg_id, fed_turn_id, turn_id, status, origin_device_id, created_ms, "
           "updated_ms) VALUES ('msg_u2', 100, 10, '', 'human', 0, 'text', '[已插队] steer', "
           "'{}', '[]', 'SENT', 0, 500, 0, 'done', 'dev_local', 2000, 2000);"
           "UPDATE chat_conv SET last_seq=10 WHERE id=100;");

  g_stPush.u32Cnt = 0u;
  memset(&stFin, 0, sizeof(stFin));
  memset(&stFinW, 0, sizeof(stFinW));
  stFin.i64TurnID = 500;
  stFin.i64ConvID = 100;
  stFin.i64BotID = 10;
  stFin.pcReplyText = "final reply after steer";
  stFin.pcBlocksJson = "[]";
  stFin.pcUsageJson = "{}";
  stFin.pcStatus = "done";
  stFinW.iPending = 1;
  T_CHECK(DM_OK == bf_chat_turn_finish_v2(&stFin, on_id_cb, &stFinW));
  pump_until(&stFinW.iPending);
  T_CHECK(DM_OK == stFinW.iRc);
  T_CHECK(stFinW.i64ID > stOld.i64MsgID);

  (void)snprintf(acWantOldId, sizeof(acWantOldId), "\"msg_id\":%lld", (long long)stOld.i64MsgID);
  (void)snprintf(acWantRepId, sizeof(acWantRepId), "\"replaced_msg_id\":%lld",
                 (long long)stOld.i64MsgID);
  (void)snprintf(acWantNewId, sizeof(acWantNewId), "\"msg_id\":%lld", (long long)stFinW.i64ID);

  for (u32I = 0u; u32I < g_stPush.u32Cnt; u32I++)
  {
    const push_ev_item_st *pstEv = &g_stPush.astItems[u32I];
    if ((BF_CHAT_TOPIC_MSG == pstEv->u16Topic) &&
        (NULL != strstr(pstEv->acJson, "\"msg_deleted\"")) &&
        (NULL != strstr(pstEv->acJson, acWantOldId)))
    {
      i32DelIdx = (int32)u32I;
    }
    if ((BF_CHAT_TOPIC_MSG == pstEv->u16Topic) &&
        (NULL != strstr(pstEv->acJson, "\"msg_created\"")) &&
        (NULL != strstr(pstEv->acJson, acWantNewId)) &&
        (NULL != strstr(pstEv->acJson, acWantRepId)))
    {
      i32NewIdx = (int32)u32I;
    }
    if ((BF_CHAT_TOPIC_TURN_STREAM == pstEv->u16Topic) &&
        (NULL != strstr(pstEv->acJson, "\"kind\":\"done\"")) &&
        (NULL != strstr(pstEv->acJson, acWantNewId)) &&
        (NULL != strstr(pstEv->acJson, acWantRepId)))
    {
      bSawStreamReplaced = DM_TRUE;
    }
  }
  T_CHECK((i32DelIdx >= 0) && (i32NewIdx > i32DelIdx));
  T_CHECK(DM_TRUE == bSawStreamReplaced);

  /* Negative check: normal in-place promote on turn 501 MUST NOT emit replaced_msg_id */
  {
    bf_chat_stream_msg_precreate_out_st stNoReloc = precreate_sync(501, DM_FALSE);
    g_stPush.u32Cnt = 0u;
    memset(&stFin, 0, sizeof(stFin));
    memset(&stFinW, 0, sizeof(stFinW));
    stFin.i64TurnID = 501;
    stFin.i64ConvID = 100;
    stFin.i64BotID = 10;
    stFin.pcReplyText = "normal in-place reply";
    stFin.pcBlocksJson = "[]";
    stFin.pcUsageJson = "{}";
    stFin.pcStatus = "done";
    stFinW.iPending = 1;
    T_CHECK(DM_OK == bf_chat_turn_finish_v2(&stFin, on_id_cb, &stFinW));
    pump_until(&stFinW.iPending);
    T_CHECK(DM_OK == stFinW.iRc);
    T_CHECK(stFinW.i64ID == stNoReloc.i64MsgID);
    for (u32I = 0u; u32I < g_stPush.u32Cnt; u32I++)
    {
      T_CHECK(NULL == strstr(g_stPush.astItems[u32I].acJson, "\"replaced_msg_id\""));
    }
  }

  teardown_env(acDir);
}

/* === TC-2: precreate_msg pruning old empty streaming emits deleted + reset + replaced_msg_id ===
 */
static void tc_02_precreate_prune_emits_reset_and_replaced_msg_id(void)
{
  char acDir[512];
  bf_chat_stream_msg_precreate_out_st stOld;
  bf_chat_stream_msg_precreate_out_st stNew;
  char acWantOldId[64];
  char acWantFlushOld[64];
  char acWantNextNew[64];
  char acWantNextSeq[64];
  char acWantNewId[64];
  char acWantRepId[64];
  bool_t bSawDel = DM_FALSE;
  bool_t bSawReset = DM_FALSE;
  bool_t bSawCreatedRep = DM_FALSE;
  uint32 u32I = 0u;

  setup_env(acDir, sizeof(acDir));
  stOld = precreate_sync(500, DM_FALSE);

  g_stPush.u32Cnt = 0u;
  stNew = precreate_sync(500, DM_TRUE);
  T_CHECK(stNew.i64MsgID > stOld.i64MsgID);

  (void)snprintf(acWantOldId, sizeof(acWantOldId), "\"msg_id\":%lld", (long long)stOld.i64MsgID);
  (void)snprintf(acWantFlushOld, sizeof(acWantFlushOld), "\"flushed_msg_id\":%lld",
                 (long long)stOld.i64MsgID);
  (void)snprintf(acWantNextNew, sizeof(acWantNextNew), "\"next_msg_id\":%lld",
                 (long long)stNew.i64MsgID);
  (void)snprintf(acWantNextSeq, sizeof(acWantNextSeq), "\"next_conv_seq\":%lld",
                 (long long)stNew.i64ConvSeq);
  (void)snprintf(acWantNewId, sizeof(acWantNewId), "\"msg_id\":%lld", (long long)stNew.i64MsgID);
  (void)snprintf(acWantRepId, sizeof(acWantRepId), "\"replaced_msg_id\":%lld",
                 (long long)stOld.i64MsgID);

  for (u32I = 0u; u32I < g_stPush.u32Cnt; u32I++)
  {
    const push_ev_item_st *pstEv = &g_stPush.astItems[u32I];
    if ((BF_CHAT_TOPIC_MSG == pstEv->u16Topic) &&
        (NULL != strstr(pstEv->acJson, "\"msg_deleted\"")) &&
        (NULL != strstr(pstEv->acJson, acWantOldId)))
    {
      bSawDel = DM_TRUE;
    }
    if ((BF_CHAT_TOPIC_TURN_STREAM == pstEv->u16Topic) &&
        (NULL != strstr(pstEv->acJson, "\"reason\":\"segment_reset\"")) &&
        (NULL != strstr(pstEv->acJson, "\"flushed_kind\":\"empty_discarded\"")) &&
        (NULL != strstr(pstEv->acJson, acWantFlushOld)) &&
        (NULL != strstr(pstEv->acJson, acWantNextNew)) &&
        (NULL != strstr(pstEv->acJson, acWantNextSeq)))
    {
      bSawReset = DM_TRUE;
    }
    if ((BF_CHAT_TOPIC_MSG == pstEv->u16Topic) &&
        (NULL != strstr(pstEv->acJson, "\"msg_created\"")) &&
        (NULL != strstr(pstEv->acJson, "\"status\":\"streaming\"")) &&
        (NULL != strstr(pstEv->acJson, acWantNewId)) &&
        (NULL != strstr(pstEv->acJson, acWantRepId)))
    {
      bSawCreatedRep = DM_TRUE;
    }
  }
  T_CHECK(DM_TRUE == bSawDel);
  T_CHECK(DM_TRUE == bSawReset);
  T_CHECK(DM_TRUE == bSawCreatedRep);

  teardown_env(acDir);
}

/* === TC-3: bf_chat_turn_flush_segment_v2 relocate emits deleted + replaced_msg_id === */
static void tc_03_flush_segment_relocate_emits_replaced_msg_id(void)
{
  char acDir[512];
  bf_chat_stream_msg_precreate_out_st stOld;
  wait_id_st stSegW;
  char acWantOldId[64];
  char acWantRepId[64];
  char acWantNewId[64];
  char acWantFlushNew[64];
  int32 i32DelIdx = -1;
  int32 i32NewIdx = -1;
  bool_t bSawSegResetRep = DM_FALSE;
  uint32 u32I = 0u;

  setup_env(acDir, sizeof(acDir));
  stOld = precreate_sync(500, DM_FALSE);

  /* Interleave steer msg after precreated streaming row to force STREAM_RELOCATE */
  exec_sql("INSERT INTO chat_msg (msg_uid, conv_id, conv_seq, client_msg_id, sender_type, "
           "sender_bot_id, msg_kind, body_text, card_json, attachments_json, queue_state, "
           "reply_to_msg_id, fed_turn_id, turn_id, status, origin_device_id, created_ms, "
           "updated_ms) VALUES ('msg_u3', 100, 12, '', 'human', 0, 'text', 'steer mid-seg', "
           "'{}', '[]', 'SENT', 0, 500, 0, 'done', 'dev_local', 2500, 2500);"
           "UPDATE chat_conv SET last_seq=12 WHERE id=100;");

  g_stPush.u32Cnt = 0u;
  memset(&stSegW, 0, sizeof(stSegW));
  stSegW.iPending = 1;
  T_CHECK(DM_OK == bf_chat_turn_flush_segment_v2(500, 100, 10, "text", "segment text 1", "", 0,
                                                 "[]", 0u, DM_FALSE, on_id_cb, &stSegW));
  pump_until(&stSegW.iPending);
  T_CHECK(DM_OK == stSegW.iRc);
  T_CHECK(stSegW.i64ID > stOld.i64MsgID);

  (void)snprintf(acWantOldId, sizeof(acWantOldId), "\"msg_id\":%lld", (long long)stOld.i64MsgID);
  (void)snprintf(acWantRepId, sizeof(acWantRepId), "\"replaced_msg_id\":%lld",
                 (long long)stOld.i64MsgID);
  (void)snprintf(acWantNewId, sizeof(acWantNewId), "\"msg_id\":%lld", (long long)stSegW.i64ID);
  (void)snprintf(acWantFlushNew, sizeof(acWantFlushNew), "\"flushed_msg_id\":%lld",
                 (long long)stSegW.i64ID);

  for (u32I = 0u; u32I < g_stPush.u32Cnt; u32I++)
  {
    const push_ev_item_st *pstEv = &g_stPush.astItems[u32I];
    if ((BF_CHAT_TOPIC_MSG == pstEv->u16Topic) &&
        (NULL != strstr(pstEv->acJson, "\"msg_deleted\"")) &&
        (NULL != strstr(pstEv->acJson, acWantOldId)))
    {
      i32DelIdx = (int32)u32I;
    }
    if ((BF_CHAT_TOPIC_MSG == pstEv->u16Topic) &&
        (NULL != strstr(pstEv->acJson, "\"msg_created\"")) &&
        (NULL != strstr(pstEv->acJson, acWantNewId)) &&
        (NULL != strstr(pstEv->acJson, acWantRepId)))
    {
      i32NewIdx = (int32)u32I;
    }
    if ((BF_CHAT_TOPIC_TURN_STREAM == pstEv->u16Topic) &&
        (NULL != strstr(pstEv->acJson, "\"reason\":\"segment_reset\"")) &&
        (NULL != strstr(pstEv->acJson, acWantFlushNew)) &&
        (NULL != strstr(pstEv->acJson, acWantRepId)))
    {
      bSawSegResetRep = DM_TRUE;
    }
  }
  T_CHECK((i32DelIdx >= 0) && (i32NewIdx > i32DelIdx));
  T_CHECK(DM_TRUE == bSawSegResetRep);

  teardown_env(acDir);
}

/* === TC-4: Remote-exec pre-steer with 0 buffered content discards empty streaming row === */
static void tc_04_remote_steer_empty_discard_emits_reset(void)
{
  char acDir[512];
  bf_chat_stream_msg_precreate_out_st stOld;
  const char *pcPhase = "{\"phase\":\"thinking\"}";
  char acWantOldId[64];
  char acWantFlushOld[64];
  bool_t bSawDel = DM_FALSE;
  bool_t bSawReset = DM_FALSE;
  uint32 u32I = 0u;

  setup_env(acDir, sizeof(acDir));
  stOld = precreate_sync(500, DM_FALSE);

  /* Register remote active turn in remote stream cache with 0 buffered reply/think/tools */
  bf_acp_on_remote_stream_ev(500, 100, 10, "turn_phase", pcPhase, strlen(pcPhase), NULL);

  g_stPush.u32Cnt = 0u;
  bf_acp__rstream_cache_flush_for_steer(100, 10);
  drain_ms(80u);

  T_CHECK(0 == query_i64("SELECT COUNT(1) FROM chat_msg WHERE status='streaming';"));

  (void)snprintf(acWantOldId, sizeof(acWantOldId), "\"msg_id\":%lld", (long long)stOld.i64MsgID);
  (void)snprintf(acWantFlushOld, sizeof(acWantFlushOld), "\"flushed_msg_id\":%lld",
                 (long long)stOld.i64MsgID);
  for (u32I = 0u; u32I < g_stPush.u32Cnt; u32I++)
  {
    const push_ev_item_st *pstEv = &g_stPush.astItems[u32I];
    if ((BF_CHAT_TOPIC_MSG == pstEv->u16Topic) &&
        (NULL != strstr(pstEv->acJson, "\"msg_deleted\"")) &&
        (NULL != strstr(pstEv->acJson, acWantOldId)))
    {
      bSawDel = DM_TRUE;
    }
    if ((BF_CHAT_TOPIC_TURN_STREAM == pstEv->u16Topic) &&
        (NULL != strstr(pstEv->acJson, "\"reason\":\"segment_reset\"")) &&
        (NULL != strstr(pstEv->acJson, "\"flushed_kind\":\"empty_discarded\"")) &&
        (NULL != strstr(pstEv->acJson, acWantFlushOld)))
    {
      bSawReset = DM_TRUE;
    }
  }
  T_CHECK(DM_TRUE == bSawDel);
  T_CHECK(DM_TRUE == bSawReset);

  teardown_env(acDir);
}

int main(void)
{
  tc_01_turn_finish_relocate_emits_replaced_msg_id();
  tc_02_precreate_prune_emits_reset_and_replaced_msg_id();
  tc_03_flush_segment_relocate_emits_replaced_msg_id();
  tc_04_remote_steer_empty_discard_emits_reset();

  T_CHECK(0u == dm_mem_leaked_bytes());
  (void)printf("[PASS] test_bf1186_steer_retract_push (4/4, 0B leak)\n");
  return 0;
}
