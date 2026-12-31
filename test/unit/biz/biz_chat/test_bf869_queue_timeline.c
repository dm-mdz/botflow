/**
 ******************************************************************************
 * @file    test_bf869_queue_timeline.c
 * @brief   BF-869 Part A (V-869-01 & V-869-02) Unit Suite:
 *          P1-1 Queue Authority & deferred msg_created push ordering,
 *          5938 chat.bot_timeline.list single-pass keyset pagination & conv_meta,
 *          16-enum step_kind classifier, and notice_kind + batch_review classifier.
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "common/bf_jbuf.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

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

typedef struct bf869_spy
{
  bool_t bDevOnline;
  int iInterruptRc;
  uint32 u32Seq;
  uint32 u32DispCnt;
  int64 i64LastTurnID;
  uint32 u32InterruptCnt;
  uint32 u32InterruptOrder;
  uint32 u32MsgPushOrder;
  char acLastMsgPush[4096];
} bf869_spy_st;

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

typedef struct wait_json
{
  int iPending;
  int iRc;
  char *pcJson;
} wait_json_st;

typedef struct wait_hist
{
  int iPending;
  int iRc;
  char *pcJson;
} wait_hist_st;

typedef struct sql_job
{
  int iPending;
  int iRc;
  char acSql[2048];
  int64 i64Val;
  char acText[128];
} sql_job_st;

static bf869_spy_st g_stSpy;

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

static bool_t spy_dev_online(dm_in const char *pcDev, dm_io void *pvU)
{
  (void)pcDev;
  (void)pvU;
  return g_stSpy.bDevOnline;
}

static bool_t spy_can_steer(dm_in int64 i64B, dm_in int64 i64C, dm_in const char *pcV,
                            dm_io void *pvU)
{
  (void)i64B;
  (void)i64C;
  (void)pcV;
  (void)pvU;
  return DM_FALSE;
}

static void spy_on_dispatch(dm_in const bf_chat_dispatch_out_st *pstOut, dm_io void *pvU)
{
  (void)pvU;
  g_stSpy.u32DispCnt++;
  if (NULL != pstOut)
    g_stSpy.i64LastTurnID = pstOut->i64TurnID;
}

static int spy_on_steer(dm_in const bf_chat_dispatch_out_st *pstOut, dm_io void *pvU)
{
  (void)pstOut;
  (void)pvU;
  return DM_OK;
}

static int spy_on_interrupt(dm_in int64 i64OldTurnID, dm_in int64 i64BotID, dm_in int64 i64ConvID,
                            dm_in int64 i64MsgID, dm_in bool_t bResumeOld, dm_io void *pvU)
{
  (void)i64OldTurnID;
  (void)i64BotID;
  (void)i64ConvID;
  (void)i64MsgID;
  (void)bResumeOld;
  (void)pvU;
  g_stSpy.u32InterruptCnt++;
  g_stSpy.u32InterruptOrder = ++g_stSpy.u32Seq;
  return g_stSpy.iInterruptRc;
}

static int spy_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                         dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvU)
{
  (void)u64ConnID;
  (void)pvU;
  if ((BF_CHAT_TOPIC_MSG == u16TopicID) && (NULL != pvJson) && (u32Len > 0u))
  {
    size_t uCp = (u32Len < sizeof(g_stSpy.acLastMsgPush) - 1u)
                     ? (size_t)u32Len
                     : (sizeof(g_stSpy.acLastMsgPush) - 1u);
    if (NULL != strstr((const char *)pvJson, "\"msg_created\""))
    {
      memcpy(g_stSpy.acLastMsgPush, pvJson, uCp);
      g_stSpy.acLastMsgPush[uCp] = '\0';
      g_stSpy.u32MsgPushOrder = ++g_stSpy.u32Seq;
    }
  }
  return DM_OK;
}

static void on_send_cb(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut, dm_io void *pvU)
{
  wait_send_st *pstW = (wait_send_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
}

static void on_rc_cb(dm_in int iRc, dm_io void *pvU)
{
  wait_rc_st *pstW = (wait_rc_st *)pvU;
  pstW->iRc = iRc;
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

static void on_raw_json_cb(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                           dm_io void *pvU)
{
  wait_json_st *pstW = (wait_json_st *)pvU;
  pstW->iRc = iRc;
  if ((DM_OK == iRc) && (NULL != pcJson))
  {
    pstW->pcJson = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL != pstW->pcJson)
    {
      memcpy(pstW->pcJson, pcJson, uLen);
      pstW->pcJson[uLen] = '\0';
    }
  }
  pstW->iPending = 0;
}

static void on_hist_ex_cb(dm_in int iRc, dm_in const bf_chat_msg_st *pastMsgs,
                          dm_in uint32 u32Count, dm_in bool_t bHasMore,
                          dm_in const bf_chat_conv_telemetry_st *pstTelOpt, dm_io void *pvU)
{
  wait_hist_st *pstW = (wait_hist_st *)pvU;
  bf_jbuf_st stB;
  pstW->iRc = iRc;
  if (DM_OK == iRc)
  {
    if (DM_OK == bf_jbuf_init(&stB, 512u, DM_MEM_TAG_SCENARIO))
    {
      if (DM_OK == bf_chat_history_serialize_json(pastMsgs, u32Count, bHasMore, pstTelOpt, &stB))
      {
        pstW->pcJson = (char *)dm_malloc_tag(stB.uLen + 1u, DM_MEM_TAG_SCENARIO);
        if (NULL != pstW->pcJson)
        {
          memcpy(pstW->pcJson, stB.pcBuf, stB.uLen);
          pstW->pcJson[stB.uLen] = '\0';
        }
      }
      bf_jbuf_fini(&stB);
    }
  }
  pstW->iPending = 0;
}

static int sql_exec_db(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  return dm_db_exec(pstDb, pstJ->acSql);
}

static int sql_query_text_db(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->acSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
    bf_str_copy(pstJ->acText, sizeof(pstJ->acText), dm_db_col_text(pstS, 0));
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
    return DM_FAILD;
  pump_until(&stJ.iPending, 2000u);
  return stJ.iRc;
}

static void query_text(dm_in const char *pcSql, dm_out char *pcOut, dm_in size_t uCap)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  bf_str_copy(stJ.acSql, sizeof(stJ.acSql), pcSql);
  if (DM_OK == dm_db_submit(sql_query_text_db, sql_done_cb, &stJ))
    pump_until(&stJ.iPending, 2000u);
  bf_str_copy(pcOut, uCap, stJ.acText);
}

static int send_msg(dm_in int64 i64ConvID, dm_in int64 i64TargetBot, dm_in const char *pcSenderType,
                    dm_in int64 i64SenderBot, dm_in const char *pcCid, dm_in const char *pcBody,
                    dm_in bf_chat_delivery_mode_en eMode, dm_out wait_send_st *pstOut)
{
  bf_chat_msg_send_in_st stIn;
  memset(&stIn, 0, sizeof(stIn));
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->iPending = 1;
  stIn.i64ConvID = i64ConvID;
  stIn.i64TargetBotID = i64TargetBot;
  stIn.pcSenderType = pcSenderType;
  stIn.i64SenderBotID = i64SenderBot;
  stIn.pcClientMsgID = pcCid;
  stIn.pcBodyText = pcBody;
  stIn.eDeliveryMode = eMode;
  if (DM_OK != bf_chat_msg_send(&stIn, on_send_cb, pstOut))
    return DM_FAILD;
  pump_until(&pstOut->iPending, 2500u);
  return pstOut->iRc;
}

static int seed_entities(void)
{
  const char *pcSql =
      "INSERT INTO chat_proj(id,proj_uid,name,created_ms,updated_ms) VALUES"
      "(1,'prj_alpha','ProjAlpha',1,1),(2,'prj_beta','ProjBeta',1,1);"
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,created_ms,updated_ms) VALUES"
      "(10,'bot_10',1,'BotA','local',1,1),"
      "(11,'bot_11',2,'BotBetaPeer','local',1,1),"
      "(12,'bot_12',1,'BotSamePeer','local',1,1);"
      "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) VALUES"
      "(100,'conv_h',1,'dm_human','Human-BotA',1,1),"
      "(101,'conv_b',1,'dm_bot','BotBetaPeer-BotA',1,1),"
      "(103,'conv_g',1,'named_group','WarRoom',1,1),"
      "(104,'conv_b_same',1,'dm_bot','BotSamePeer-BotA',1,1);"
      "INSERT INTO chat_conv_member(conv_id,bot_id,joined_ms) VALUES"
      "(100,10,1),(101,10,1),(101,11,1),(103,10,1),(103,11,1),(104,10,1),(104,12,1);";
  ASSERT_EQ(exec_sql(pcSql), DM_OK);
  bf_chat__cache_upsert(10, "bot_10", 1, "local", 1, "agy");
  bf_chat__cache_upsert(11, "bot_11", 2, "local", 1, "agy");
  bf_chat__cache_upsert(12, "bot_12", 1, "local", 1, "agy");
  return 0;
}

/* ==================== V-869-01: P1-1 Queue Authority & Deferred Push ==================== */

static int tc_v869_01_queue_authority(void)
{
  wait_send_st stBotSend;
  wait_send_st stPreempt;
  wait_send_st stPreemptFail;
  wait_send_st stQueueOn;
  wait_send_st stQueueOff;
  wait_rc_st stRc;
  wait_hist_st stHist;
  char acDbState[64];
  char acSql[256];
  char acIdx[64];

  memset(&g_stSpy, 0, sizeof(g_stSpy));
  g_stSpy.bDevOnline = DM_TRUE;
  g_stSpy.iInterruptRc = DM_OK;

  /* Verify covering index migration #14 exists */
  query_text("SELECT name FROM sqlite_master WHERE type='index' "
             "AND name='idx_chat_msg_conv_ts_id';",
             acIdx, sizeof(acIdx));
  ASSERT_STR_EQ(acIdx, "idx_chat_msg_conv_ts_id");

  /* 1. Start BotA active turn on same-project dm_bot conv=104 */
  ASSERT_EQ(send_msg(104, 10, "bot", 12, "cid_b1", "peer ping", BF_DELIVERY_AUTO, &stBotSend),
            DM_OK);
  ASSERT_TRUE(stBotSend.stOut.i64TurnID > 0);
  ASSERT_EQ(stBotSend.stOut.eQueueState, BF_QSTATE_DISPATCHED);

  /* 2. Human explicit interrupt on conv=100 triggers PREEMPT_HUMAN */
  g_stSpy.u32InterruptOrder = 0u;
  g_stSpy.u32MsgPushOrder = 0u;
  g_stSpy.acLastMsgPush[0] = '\0';
  ASSERT_EQ(
      send_msg(100, 10, "human", 0, "cid_h_preempt", "urgent!", BF_DELIVERY_INTERRUPT, &stPreempt),
      DM_OK);

  /* P1-1: msg_created push MUST be deferred AFTER pfOnInterruptAndSend */
  ASSERT_TRUE(g_stSpy.u32InterruptOrder > 0u);
  ASSERT_TRUE(g_stSpy.u32MsgPushOrder > g_stSpy.u32InterruptOrder);
  ASSERT_EQ(stPreempt.stOut.eQueueState, BF_QSTATE_DISPATCHED);
  ASSERT_STR_EQ(stPreempt.stOut.acActualDeliveryMode, "interrupted");

  /* P1-1: DB row stays QUEUED until bf_biz_chat_dispatch claims it */
  (void)snprintf(acSql, sizeof(acSql), "SELECT queue_state FROM chat_msg WHERE id=%lld;",
                 (long long)stPreempt.stOut.i64MsgID);
  query_text(acSql, acDbState, sizeof(acDbState));
  ASSERT_STR_EQ(acDbState, "QUEUED");

  /* Mailbox preempt-armed check + TOPIC_MSG wire projection */
  ASSERT_EQ(bf_chat_mailbox_is_preempt_armed_msg(100, stPreempt.stOut.i64MsgID), DM_TRUE);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgPush, "\"effective_queue_state\":\"DISPATCHED\""));
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgPush, "\"queue_state\":\"DISPATCHED\""));
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgPush, "\"can_withdraw\":false"));
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgPush, "\"can_promote\":false"));
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgPush, "\"actual_delivery_mode\":\"interrupted\""));

  /* 5911 history projects armed preempt msg as effective_queue_state=DISPATCHED */
  memset(&stHist, 0, sizeof(stHist));
  stHist.iPending = 1;
  ASSERT_EQ(bf_chat_msg_history_ex(100, 0, 20u, on_hist_ex_cb, &stHist), DM_OK);
  pump_until(&stHist.iPending, 2500u);
  ASSERT_EQ(stHist.iRc, DM_OK);
  ASSERT_TRUE(NULL != stHist.pcJson);
  ASSERT_TRUE(NULL != strstr(stHist.pcJson, "\"effective_queue_state\":\"DISPATCHED\""));
  ASSERT_TRUE(NULL != strstr(stHist.pcJson, "\"can_withdraw\":false"));
  dm_free_tag(stHist.pcJson);
  stHist.pcJson = NULL;

  /* Finish old turn on 104, then dispatch single preempt msg -> DB transitions QUEUED->DISPATCHED
   * & preempt clears */
  stRc.iPending = 1;
  ASSERT_EQ(bf_chat_turn_finish(stBotSend.stOut.i64TurnID, 104, 10, "interrupted", "{}",
                                "cancelled", on_id_cb, &stRc),
            DM_OK);
  pump_until(&stRc.iPending, 2500u);

  stRc.iPending = 1;
  ASSERT_EQ(
      bf_chat_dispatch_single_msg_ex(100, 10, stPreempt.stOut.i64MsgID, DM_TRUE, on_rc_cb, &stRc),
      DM_OK);
  pump_until(&stRc.iPending, 2500u);
  ASSERT_EQ(stRc.iRc, DM_OK);
  query_text(acSql, acDbState, sizeof(acDbState));
  ASSERT_STR_EQ(acDbState, "DISPATCHED");
  ASSERT_EQ(bf_chat_mailbox_is_preempt_armed_msg(100, stPreempt.stOut.i64MsgID), DM_FALSE);

  /* Finish the claimed turn on 100 */
  {
    int64 i64CurTurn = g_stSpy.i64LastTurnID;
    ASSERT_TRUE(i64CurTurn > 0);
    stRc.iPending = 1;
    ASSERT_EQ(bf_chat_turn_finish(i64CurTurn, 100, 10, "done", "{}", "done", on_id_cb, &stRc),
              DM_OK);
    pump_until(&stRc.iPending, 2500u);
  }

  /* 3. Preempt failure fallback: pfOnInterruptAndSend returns DM_IO -> stays QUEUED on wire */
  ASSERT_EQ(send_msg(104, 10, "bot", 12, "cid_b2", "peer 2", BF_DELIVERY_AUTO, &stBotSend), DM_OK);
  g_stSpy.iInterruptRc = DM_IO;
  g_stSpy.acLastMsgPush[0] = '\0';
  ASSERT_EQ(send_msg(100, 10, "human", 0, "cid_h_fail", "try preempt", BF_DELIVERY_INTERRUPT,
                     &stPreemptFail),
            DM_OK);
  ASSERT_EQ(stPreemptFail.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_STR_EQ(stPreemptFail.stOut.acActualDeliveryMode, "queued");
  ASSERT_EQ(bf_chat_mailbox_is_preempt_armed_msg(100, stPreemptFail.stOut.i64MsgID), DM_FALSE);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgPush, "\"effective_queue_state\":\"QUEUED\""));
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgPush, "\"can_withdraw\":true"));
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgPush, "\"can_promote\":true"));
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgPush, "\"actual_delivery_mode\":\"queued\""));

  /* 4. Explicit QUEUE online (can_promote=true) vs offline (can_promote=false) */
  g_stSpy.iInterruptRc = DM_OK;
  g_stSpy.acLastMsgPush[0] = '\0';
  ASSERT_EQ(
      send_msg(100, 10, "human", 0, "cid_q_on", "queue online", BF_DELIVERY_QUEUE, &stQueueOn),
      DM_OK);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgPush, "\"can_withdraw\":true"));
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgPush, "\"can_promote\":true"));

  g_stSpy.bDevOnline = DM_FALSE;
  g_stSpy.acLastMsgPush[0] = '\0';
  ASSERT_EQ(
      send_msg(100, 10, "human", 0, "cid_q_off", "queue offline", BF_DELIVERY_QUEUE, &stQueueOff),
      DM_OK);
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgPush, "\"can_withdraw\":true"));
  ASSERT_TRUE(NULL != strstr(g_stSpy.acLastMsgPush, "\"can_promote\":false"));

  /* Clean up active turn */
  g_stSpy.bDevOnline = DM_TRUE;
  stRc.iPending = 1;
  ASSERT_EQ(
      bf_chat_turn_finish(stBotSend.stOut.i64TurnID, 104, 10, "ok", "{}", "done", on_id_cb, &stRc),
      DM_OK);
  pump_until(&stRc.iPending, 2500u);
  return 0;
}

/* ==================== V-869-02a: 16-Enum Step & Notice Classifiers ==================== */

static int tc_v869_02_classifiers(void)
{
  bf_chat_step_class_st stS;
  bf_chat_notice_class_st stN;

  /* Non-tool block kinds */
  ASSERT_STR_EQ(bf_chat_classify_step_kind("text", "", &stS), "text");
  ASSERT_STR_EQ(bf_chat_classify_step_kind("thinking", "", &stS), "thinking");

  /* All 16 FE Q8 ActivityCategory values */
  ASSERT_STR_EQ(bf_chat_classify_step_kind("tool", "windows-mcp: click", &stS), "mcp");
  ASSERT_STR_EQ(stS.acMcpServer, "windows-mcp");
  ASSERT_STR_EQ(bf_chat_classify_step_kind("tool", "run_command cmake --build", &stS), "command");
  ASSERT_STR_EQ(bf_chat_classify_step_kind("tool", "start background daemon", &stS), "bg_terminal");
  ASSERT_STR_EQ(bf_chat_classify_step_kind("tool", "read_file src/main.c", &stS), "read_file");
  ASSERT_STR_EQ(bf_chat_classify_step_kind("tool", "list_dir packages/ui", &stS), "list_dir");
  ASSERT_STR_EQ(bf_chat_classify_step_kind("tool", "grep_search foo", &stS), "search_code");
  ASSERT_STR_EQ(bf_chat_classify_step_kind("tool", "edit_file src/a.c", &stS), "edit_file");
  ASSERT_STR_EQ(bf_chat_classify_step_kind("tool", "git status -sb", &stS), "git");
  ASSERT_STR_EQ(bf_chat_classify_step_kind("tool", "search_web https://example.com", &stS), "web");
  ASSERT_STR_EQ(bf_chat_classify_step_kind("tool", "browser open tab", &stS), "browser");
  ASSERT_STR_EQ(bf_chat_classify_step_kind("tool", "file /tmp/shot.png", &stS), "image");
  ASSERT_STR_EQ(stS.acImagePath, "/tmp/shot.png");
  ASSERT_STR_EQ(bf_chat_classify_step_kind("tool", "read_file /a/b/SKILL.md", &stS), "skill");
  ASSERT_STR_EQ(bf_chat_classify_step_kind("tool", "compact context", &stS), "compact");
  ASSERT_STR_EQ(bf_chat_classify_step_kind("tool", "approval check", &stS), "approval");
  ASSERT_STR_EQ(bf_chat_classify_step_kind("tool", "invoke_subagent research", &stS), "subagent");
  ASSERT_STR_EQ(bf_chat_classify_step_kind("tool", "mystery_op_xyz", &stS), "tool");

  /* Notice kinds + batch_review structured parsing */
  ASSERT_STR_EQ(bf_chat_classify_notice_kind("human", "text", "hello", "{}", &stN), "none");
  ASSERT_EQ(stN.bIsCritical, DM_FALSE);
  ASSERT_STR_EQ(bf_chat_classify_notice_kind("system", "session_handoff", "h", "{}", &stN),
                "handoff");
  ASSERT_STR_EQ(bf_chat_classify_notice_kind("compaction", "compaction", "c", "{}", &stN),
                "compact");
  ASSERT_STR_EQ(
      bf_chat_classify_notice_kind(
          "system", "text", "[\xE4\xBB\xBB\xE5\x8A\xA1\xE6\xB4\xBE\xE5\x8F\x91 #1] go", "{}", &stN),
      "task_dispatch");
  ASSERT_STR_EQ(bf_chat_classify_notice_kind(
                    "system", "text", "[\xE4\xBB\xBB\xE5\x8A\xA1\xE6\x8F\x90\xE5\xAE\xA1 #1] done",
                    "{}", &stN),
                "task_submit");
  ASSERT_STR_EQ(
      bf_chat_classify_notice_kind(
          "system", "text", "[\xE4\xBB\xBB\xE5\x8A\xA1\xE9\xAA\x8C\xE6\x94\xB6 #1] ok", "{}", &stN),
      "task_review");
  ASSERT_STR_EQ(bf_chat_classify_notice_kind("system", "text", "need approval",
                                             "{\"kind\":\"decision\"}", &stN),
                "decision");
  ASSERT_EQ(stN.bIsCritical, DM_TRUE);
  ASSERT_STR_EQ(
      bf_chat_classify_notice_kind(
          "system", "text", "[\xE5\xAE\x9A\xE6\x97\xB6\xE4\xBB\xBB\xE5\x8A\xA1] tick", "{}", &stN),
      "schedule");
  ASSERT_STR_EQ(
      bf_chat_classify_notice_kind("system", "text", "[FATAL] boot_resume_breaker", "{}", &stN),
      "system_warn");
  ASSERT_EQ(stN.bIsCritical, DM_TRUE);
  ASSERT_STR_EQ(bf_chat_classify_notice_kind("system", "notice", "plain notice", "{}", &stN),
                "other");
  ASSERT_TRUE('\0' != stN.acCollapsedSummary[0]);

  /* Batch rollup parsing */
  {
    const char *pcRollup =
        "[\xE6\x89\xB9\xE6\xAC\xA1\xE6\x8F\x90\xE5\xAE\xA1\xE6\xB1\x87\xE6\x80\xBB #42] "
        "\xE8\xBF\x9B\xE5\xBA\xA6 2/3 (\xE5\xBE\x85\xE9\xAA\x8C\xE6\x94\xB6)\n"
        "- #1001 [bot=10] Fix Queue (DONE): passed 3x\n"
        "- #1002 [bot=11] Fix UI (BLOCKED): waiting\n"
        "... (\xE5\xB7\xB2\xE6\x88\xAA\xE6\x96\xAD)";
    ASSERT_STR_EQ(bf_chat_classify_notice_kind("system", "text", pcRollup, "{}", &stN),
                  "batch_rollup");
    ASSERT_EQ(stN.stBatchReview.bPresent, DM_TRUE);
    ASSERT_EQ(stN.stBatchReview.i64BatchID, 42);
    ASSERT_EQ(stN.stBatchReview.u32DoneCount, 2);
    ASSERT_EQ(stN.stBatchReview.u32TotalCount, 3);
    ASSERT_EQ(stN.stBatchReview.bTruncated, DM_TRUE);
    ASSERT_EQ(stN.stBatchReview.u32ItemCount, 2);
    ASSERT_EQ(stN.stBatchReview.astItems[0].i64TaskID, 1001);
    ASSERT_EQ(stN.stBatchReview.astItems[0].i64BotID, 10);
    ASSERT_STR_EQ(stN.stBatchReview.astItems[0].acTitle, "Fix Queue");
    ASSERT_STR_EQ(stN.stBatchReview.astItems[0].acStatus, "DONE");
    ASSERT_STR_EQ(stN.stBatchReview.astItems[0].acDetail, "passed 3x");
  }
  return 0;
}

/* ==================== V-869-02b: 5938 chat.bot_timeline.list ==================== */

static int tc_v869_02_bot_timeline_rpc(void)
{
  wait_json_st stP1;
  wait_json_st stP2;
  wait_json_st stFilt;
  dm_json_doc_t *pstD1 = NULL;
  dm_json_doc_t *pstD2 = NULL;
  dm_json_doc_t *pstDF = NULL;
  const dm_json_val_t *pstR1 = NULL;
  const dm_json_val_t *pstR2 = NULL;
  const dm_json_val_t *pstRF = NULL;
  int64 i64CurTs = 0;
  int64 i64CurId = 0;
  char acReq2[256];
  int iErr = DM_OK;

  /* Clean chat_msg for deterministic 5938 pagination test */
  ASSERT_EQ(exec_sql("DELETE FROM chat_msg;"), DM_OK);
  ASSERT_EQ(
      exec_sql("INSERT INTO chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,"
               "msg_kind,body_text,card_json,attachments_json,blocks_json,queue_state,status,"
               "created_ms,updated_ms,finished_at_ms) VALUES"
               "(9001,'m1',100,1,'human',0,'text','msg-human','{}',"
               "'[{\"name\":\"a.png\",\"size\":12}]','[]','DISPATCHED','done',1000,1000,1000),"
               "(9002,'m2',101,1,'bot',11,'text','msg-cross','{}','[]',"
               "'[{\"kind\":\"tool\",\"title\":\"git status\",\"status\":\"done\"}]',"
               "'DISPATCHED','done',2000,2000,2000),"
               "(9003,'m3',103,1,'system',0,'text','[FATAL] boot_resume_breaker','{}','[]',"
               "'[]','DISPATCHED','done',2000,2000,2000),"
               "(9004,'m4',100,2,'human',0,'text','withdrawn-skip','{}','[]','[]',"
               "'WITHDRAWN','done',3000,3000,3000);"),
      DM_OK);

  /* Page 1: limit=2 -> expects id 9003 (ts=2000, id=9003) then 9002 (ts=2000, id=9002); 9004
   * excluded */
  memset(&stP1, 0, sizeof(stP1));
  stP1.iPending = 1;
  {
    const char *pcReq1 = "{\"proj_id\":1,\"bot_id\":10,\"limit\":2}";
    ASSERT_EQ(bf_chat_bot_timeline_list_from_json(pcReq1, strlen(pcReq1), on_raw_json_cb, &stP1),
              DM_OK);
  }
  pump_until(&stP1.iPending, 2500u);
  ASSERT_EQ(stP1.iRc, DM_OK);
  ASSERT_TRUE(NULL != stP1.pcJson);

  pstD1 = dm_json_read(stP1.pcJson, strlen(stP1.pcJson), 65536u, &iErr);
  ASSERT_TRUE(NULL != pstD1);
  pstR1 = dm_json_doc_root(pstD1);
  ASSERT_EQ(dm_json_int(pstR1, "/items/0/msg_id", 0), 9003);
  ASSERT_STR_EQ(dm_json_str(pstR1, "/items/0/notice_kind", ""), "system_warn");
  ASSERT_EQ(dm_json_bool(pstR1, "/items/0/is_critical", DM_FALSE), DM_TRUE);
  ASSERT_EQ(dm_json_int(pstR1, "/items/1/msg_id", 0), 9002);
  ASSERT_STR_EQ(dm_json_str(pstR1, "/items/1/blocks/0/step_kind", ""), "git");
  ASSERT_EQ(dm_json_bool(pstR1, "/has_more", DM_FALSE), DM_TRUE);
  /* FE Q6 conv_meta: conv 103 is_group=true; conv 101 cross_project=true, peer_proj_name=ProjBeta
   */
  ASSERT_EQ(dm_json_bool(pstR1, "/conv_meta/103/is_group", DM_FALSE), DM_TRUE);
  ASSERT_EQ(dm_json_bool(pstR1, "/conv_meta/101/cross_project", DM_FALSE), DM_TRUE);
  ASSERT_STR_EQ(dm_json_str(pstR1, "/conv_meta/101/peer_proj_name", ""), "ProjBeta");
  i64CurTs = dm_json_int(pstR1, "/next_cursor/before_ts_ms", 0);
  i64CurId = dm_json_int(pstR1, "/next_cursor/before_msg_id", 0);
  ASSERT_EQ(i64CurTs, 2000);
  ASSERT_EQ(i64CurId, 9002);

  /* Page 2 using keyset cursor -> expects id 9001 only, has_more=false, next_cursor=null */
  (void)snprintf(
      acReq2, sizeof(acReq2),
      "{\"proj_id\":1,\"bot_id\":10,\"limit\":2,\"before_ts_ms\":%lld,\"before_msg_id\":%lld}",
      (long long)i64CurTs, (long long)i64CurId);
  memset(&stP2, 0, sizeof(stP2));
  stP2.iPending = 1;
  ASSERT_EQ(bf_chat_bot_timeline_list_from_json(acReq2, strlen(acReq2), on_raw_json_cb, &stP2),
            DM_OK);
  pump_until(&stP2.iPending, 2500u);
  ASSERT_EQ(stP2.iRc, DM_OK);
  ASSERT_TRUE(NULL != stP2.pcJson);
  ASSERT_TRUE(NULL != strstr(stP2.pcJson, "\"next_cursor\":null"));
  pstD2 = dm_json_read(stP2.pcJson, strlen(stP2.pcJson), 65536u, &iErr);
  ASSERT_TRUE(NULL != pstD2);
  pstR2 = dm_json_doc_root(pstD2);
  ASSERT_EQ(dm_json_int(pstR2, "/items/0/msg_id", 0), 9001);
  ASSERT_STR_EQ(dm_json_str(pstR2, "/items/0/attachments/0/name", ""), "a.png");
  ASSERT_EQ(dm_json_bool(pstR2, "/has_more", DM_TRUE), DM_FALSE);

  /* Filter conv_kinds=["dm_bot"] -> only msg 9002 */
  memset(&stFilt, 0, sizeof(stFilt));
  stFilt.iPending = 1;
  {
    const char *pcReqF = "{\"proj_id\":1,\"bot_id\":10,\"conv_kinds\":[\"dm_bot\"],\"limit\":10}";
    ASSERT_EQ(bf_chat_bot_timeline_list_from_json(pcReqF, strlen(pcReqF), on_raw_json_cb, &stFilt),
              DM_OK);
  }
  pump_until(&stFilt.iPending, 2500u);
  ASSERT_EQ(stFilt.iRc, DM_OK);
  pstDF = dm_json_read(stFilt.pcJson, strlen(stFilt.pcJson), 65536u, &iErr);
  ASSERT_TRUE(NULL != pstDF);
  pstRF = dm_json_doc_root(pstDF);
  ASSERT_EQ(dm_json_int(pstRF, "/items/0/msg_id", 0), 9002);
  ASSERT_EQ(dm_json_int(pstRF, "/items/1/msg_id", -1), -1);

  dm_json_doc_free(pstD1);
  dm_json_doc_free(pstD2);
  dm_json_doc_free(pstDF);
  dm_free_tag(stP1.pcJson);
  dm_free_tag(stP2.pcJson);
  dm_free_tag(stFilt.pcJson);
  return 0;
}

int main(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[576];
  bf_biz_workspace_hooks_st stWs = {
      .pcLocalDeviceID = "local", .pcLocalOs = dm_os_platform_tag(), .pcBackupDir = acDir};
  bf_biz_chat_hooks_st stHooks = {.pcLocalDeviceID = "local", .u32QueueMaxPerConv = 16u};
  bf_svc_push_hooks_st stPushHooks;
  size_t uLeaked = 0u;
  int iRc = 0;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  ASSERT_EQ(bf_test_db_fixture_make_dir("bf869", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/chat.db", acDir);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = spy_push_send;
  ASSERT_EQ(bf_svc_push_init(&stPushHooks), DM_OK);
  ASSERT_EQ(bf_svc_push_sub_add_local_only(1u, 0xFFFFFFFFu), DM_OK);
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
  ASSERT_EQ(bf_biz_chat_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);
  ASSERT_EQ(seed_entities(), 0);

  if (0 == iRc)
    iRc = tc_v869_01_queue_authority();
  if (0 == iRc)
    iRc = tc_v869_02_classifiers();
  if (0 == iRc)
    iRc = tc_v869_02_bot_timeline_rpc();

  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  pump_until(NULL, 30u);
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  if (0 != iRc)
  {
    (void)fprintf(stderr, "[FAIL] test_bf869_queue_timeline rc=%d\n", iRc);
    return 1;
  }
  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
    (void)fprintf(stderr, "[FAIL] leaked_bytes=%zu\n", uLeaked);
    return 1;
  }
  (void)printf("[ALL PASS] test_bf869_queue_timeline (leaked_bytes=0)\n");
  return 0;
}
