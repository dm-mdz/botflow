/**
 ******************************************************************************
 * @file    test_bf653_midturn_steer_seq_split.c
 * @brief   BF-653 中段插队预建占位残留、conv_seq 倒挂与跨轮拼串 + BF-639-D 补漏 L1 单测：
 *          - TC-BF653-01: 防线 1 活跃 pre-steer 空占位废弃（含 bPrecreateInFlight）->
 *                         物理删 M1 推 msg_deleted + turn_segment_reset(empty_discarded)
 *          - TC-BF653-02: 防线 1 P0-1 stale/post-finish discard(..., DM_FALSE) 仅推
 *                         msg_deleted 严禁推 turn_segment_reset；非空行不被误删
 *          - TC-BF653-03: 防线 2 DB 硬不变量（promote + 开机恢复删旧插新、先 msg_deleted
 *                         再 msg_created、新 id/seq 严格单调大于 U2、保留载荷与 reply_msg_id）
 *          - TC-BF653-04: 防线 3 astPromptRoutes[] 全量绑定与重置清零
 *          - TC-BF653-05: 防线 4 P0-2 + P1-1（text->thinking 切段前移至 ingest_thought 之前、
 *                         同步 turn_segment_reset 早于 acp.thought、不重发异步 reset、
 *                         thinking2 完整留 Reply #2、budget==0 普通轮不切段）
 *          - TC-BF653-06: BF-639-D turn_cancel 兼容 'running' 且必推 abort_reason + turn_uid
 ******************************************************************************
 */

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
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

#ifdef _WIN32
#include <windows.h>
#define bf653_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define bf653_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
#endif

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

typedef struct push_ev_item
{
  uint16 u16Topic;
  char acJson[1024];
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
    return DM_OK;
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
    return push_emit(u16Topic, (NULL != pcTag) ? pcTag : "", pcJson, u32Len);
  return DM_OK;
}

static void pump_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf653_sleep_ms(3u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

typedef struct wait_rc
{
  int iPending;
  int iRc;
  int64 i64ID;
} wait_rc_st;

static void on_rc_cb(dm_in int iRc, dm_io void *pvUser)
{
  wait_rc_st *pstW = (wait_rc_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending--;
}

static void on_id_cb(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid, dm_io void *pvUser)
{
  wait_rc_st *pstW = (wait_rc_st *)pvUser;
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
    pstW->stOut = *pstOut;
  pstW->iPending--;
}

static int setup_env(dm_out char *pcDir, dm_in size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  char acDb[512];
  bf_svc_push_hooks_st stPushHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_api_acp_hooks_st stAcpHooks;

  memset(&g_stPush, 0, sizeof(g_stPush));
  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ(dm_os_tmpdir(acTmp, &uLen), 0);
  (void)snprintf(pcDir, uCap, "%s/bf653_test_%lld", acTmp, (long long)bf_now_utc_ms());
  ASSERT_EQ(dm_fs_mkdir_p(pcDir, 0700), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf653.db", pcDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_proc_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = on_push_send;
  ASSERT_EQ(bf_svc_push_init(&stPushHooks), DM_OK);
  ASSERT_EQ(bf_svc_push_sub_add_local_only(1u, 0xFFFFFFFFu), DM_OK);

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_local";
  stChatHooks.pfPushEmit = on_chat_push_emit;
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);

  memset(&stAcpHooks, 0, sizeof(stAcpHooks));
  stAcpHooks.pcDataDir = pcDir;
  stAcpHooks.bDispatchToBiz = DM_TRUE;
  ASSERT_EQ(bf_api_acp_init(&stAcpHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);
  return 0;
}

static void teardown_env(dm_in const char *pcDir)
{
  bf_api_acp_fini();
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  bf_svc_proc_fini();
  dm_db_close();
  pump_ms(50u);
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  if ((NULL != pcDir) && ('\0' != pcDir[0]))
    (void)dm_fs_rm_rf(pcDir);
}

static int seed_conv_and_turn_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  (void)pvUser;
  (void)dm_db_exec(pstDb, "INSERT INTO chat_conv (id, conv_uid, proj_id, kind, title, last_seq, "
                          "created_ms, updated_ms) "
                          "VALUES (100, 'conv_uid_100', 1, 'dm_human', 'BF653', 2, 1000, 1000);");
  (void)dm_db_exec(pstDb, "INSERT INTO chat_turn (id, turn_uid, proj_id, conv_id, bot_id, status, "
                          "exec_device_id, started_ms, fed_msg_ids_json) "
                          "VALUES (500, 'trn_uid_500', 1, 100, 10, 'streaming', 'dev_local', 1000, "
                          "'[1]');");
  (void)dm_db_exec(pstDb,
                   "INSERT INTO chat_msg (id, msg_uid, conv_id, conv_seq, client_msg_id, "
                   "sender_type, sender_bot_id, msg_kind, body_text, card_json, attachments_json, "
                   "queue_state, reply_to_msg_id, fed_turn_id, turn_id, status, origin_device_id, "
                   "created_ms, updated_ms) "
                   "VALUES (1, 'msg_u1', 100, 1, '', 'human', 0, 'text', 'hi', '{}', '[]', "
                   "'SENT', 0, 500, 0, 'done', 'dev_local', 1000, 1000);");
  return DM_OK;
}

typedef struct sql_exec_job
{
  const char *pcSql;
} sql_exec_job_st;

static int run_sql_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sql_exec_job_st *pstJ = (sql_exec_job_st *)pvUser;
  return dm_db_exec(pstDb, pstJ->pcSql);
}

typedef struct query_i64_job
{
  const char *pcSql;
  int64 i64Val;
  int64 i64Val2;
  char acText[128];
} query_i64_job_st;

static int run_query_i64_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  query_i64_job_st *pstJ = (query_i64_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    pstJ->i64Val = dm_db_col_int64(pstS, 0);
    pstJ->i64Val2 = dm_db_col_int64(pstS, 1);
    bf_str_copy(pstJ->acText, sizeof(pstJ->acText), dm_db_col_text(pstS, 2));
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static void on_nop_done(dm_in int iRc, dm_io void *pvUser)
{
  (void)iRc;
  (void)pvUser;
}

static int query3_sync(dm_in const char *pcSql, dm_out int64 *pi64A, dm_out int64 *pi64B,
                       dm_out char *pcText, dm_in size_t uCap)
{
  query_i64_job_st stQ;
  memset(&stQ, 0, sizeof(stQ));
  stQ.pcSql = pcSql;
  if (DM_OK != dm_db_submit(run_query_i64_job, on_nop_done, &stQ))
    return DM_FAILD;
  pump_ms(60u);
  if (NULL != pi64A)
    *pi64A = stQ.i64Val;
  if (NULL != pi64B)
    *pi64B = stQ.i64Val2;
  if ((NULL != pcText) && (uCap > 0u))
    bf_str_copy(pcText, uCap, stQ.acText);
  return DM_OK;
}

static int exec_sql_wait(dm_in const char *pcSql)
{
  sql_exec_job_st stJ = {pcSql};
  if (DM_OK != dm_db_submit(run_sql_job, on_nop_done, &stJ))
    return DM_FAILD;
  pump_ms(60u);
  return DM_OK;
}

static int seed_sync(void)
{
  if (DM_OK != dm_db_submit(seed_conv_and_turn_db, on_nop_done, NULL))
    return DM_FAILD;
  pump_ms(60u);
  return DM_OK;
}

/* TC-BF653-01 & TC-BF653-02: 防线 1 活跃 pre-steer 空占位废弃 + stale-gen/post-finish 隔离 */
static int test_tc_bf653_01_02_discard_and_stale_fence(void)
{
  char acDir[512];
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_turn_runner_st *pstRun = NULL;
  bf_chat_stream_msg_precreate_in_st stPre;
  wait_pre_st stPreW;
  int64 i64Cnt = -1;
  uint32 u32I = 0u;
  bool_t bSawDel = DM_FALSE;
  bool_t bSawEmptyReset = DM_FALSE;

  ASSERT_EQ(setup_env(acDir, sizeof(acDir)), 0);
  ASSERT_EQ(seed_sync(), DM_OK);

  memset(&stPre, 0, sizeof(stPre));
  memset(&stPreW, 0, sizeof(stPreW));
  stPre.i64TurnID = 500;
  stPre.i64ConvID = 100;
  stPre.i64BotID = 10;
  stPre.pcLocalDeviceID = "dev_local";
  stPreW.iPending = 1;
  ASSERT_EQ(bf_chat_turn_precreate_msg(&stPre, on_pre_cb, &stPreW), DM_OK);
  while (stPreW.iPending > 0)
    pump_ms(10u);
  ASSERT_EQ(stPreW.iRc, DM_OK);
  ASSERT_TRUE(stPreW.stOut.i64MsgID > 1);

  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->i64BotID = 10;
  pstSlot->i64ConvID = 100;
  pstSlot->i64ActiveTurnID = 500;
  pstSlot->u32ActiveTurns = 1u;
  pstSlot->stCaps.bCapSteer = DM_TRUE;
  bf_acp__copy_str(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");
  ASSERT_EQ(bf_acp__slot_push_prompt_route(pstSlot, 1001u, 100, 500, stPreW.stOut.i64MsgID,
                                           stPreW.stOut.i64ConvSeq),
            DM_TRUE);

  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u64RunSeq = 77u;
  pstRun->i64TurnID = 500;
  pstRun->i64ConvID = 100;
  pstRun->i64BotID = 10;
  pstRun->bPromptSent = DM_TRUE;
  pstRun->i64StreamingMsgID = stPreW.stOut.i64MsgID;
  pstRun->i64StreamingConvSeq = stPreW.stOut.i64ConvSeq;
  bf_acp__copy_str(pstRun->acVendor, sizeof(pstRun->acVendor), "agy");
  bf_acp__copy_str(pstRun->acTurnUID, sizeof(pstRun->acTurnUID), "trn_uid_500");
  bf_acp__runner_bind_slot(pstRun, 1u);

  g_stPush.u32Cnt = 0u;
  bf_acp_flush_partial_for_steer(100, 10, NULL);
  pump_ms(80u);

  ASSERT_EQ(pstRun->i64StreamingMsgID, 0);
  ASSERT_EQ(pstRun->u32StreamSegGen, 1u);
  ASSERT_EQ(pstSlot->astPromptRoutes[0].i64MsgID, 0);
  ASSERT_EQ(query3_sync("SELECT COUNT(*), 0, '' FROM chat_msg WHERE status='streaming';", &i64Cnt,
                        NULL, NULL, 0u),
            DM_OK);
  ASSERT_EQ(i64Cnt, 0);
  for (u32I = 0u; u32I < g_stPush.u32Cnt; u32I++)
  {
    if (NULL != strstr(g_stPush.astItems[u32I].acJson, "\"msg_deleted\""))
      bSawDel = DM_TRUE;
    if ((NULL != strstr(g_stPush.astItems[u32I].acJson, "\"empty_discarded\"")) &&
        (NULL != strstr(g_stPush.astItems[u32I].acJson, "\"next_msg_id\":0")))
      bSawEmptyReset = DM_TRUE;
  }
  ASSERT_EQ(bSawDel, DM_TRUE);
  ASSERT_EQ(bSawEmptyReset, DM_TRUE);

  /* TC-BF653-02: stale/post-finish discard(..., DM_FALSE) 仅推 msg_deleted 严禁推 reset */
  memset(&stPreW, 0, sizeof(stPreW));
  stPreW.iPending = 1;
  ASSERT_EQ(bf_chat_turn_precreate_msg(&stPre, on_pre_cb, &stPreW), DM_OK);
  while (stPreW.iPending > 0)
    pump_ms(10u);
  g_stPush.u32Cnt = 0u;
  ASSERT_EQ(bf_chat_turn_discard_streaming_msg(500, 100, 10, stPreW.stOut.i64MsgID, DM_FALSE),
            DM_OK);
  pump_ms(80u);
  bSawDel = DM_FALSE;
  bSawEmptyReset = DM_FALSE;
  for (u32I = 0u; u32I < g_stPush.u32Cnt; u32I++)
  {
    if (NULL != strstr(g_stPush.astItems[u32I].acJson, "\"msg_deleted\""))
      bSawDel = DM_TRUE;
    if (NULL != strstr(g_stPush.astItems[u32I].acJson, "\"reason\":\"segment_reset\""))
      bSawEmptyReset = DM_TRUE;
  }
  ASSERT_EQ(bSawDel, DM_TRUE);
  ASSERT_EQ(bSawEmptyReset, DM_FALSE);

  g_stPush.u32Cnt = 0u;
  ASSERT_EQ(bf_chat_turn_discard_streaming_msg(500, 100, 10, stPreW.stOut.i64MsgID, DM_TRUE),
            DM_OK);
  pump_ms(80u);
  ASSERT_EQ(g_stPush.u32Cnt, 0u);

  teardown_env(acDir);
  return 0;
}

typedef struct boot_rec_job
{
  int64 i64NowMs;
} boot_rec_job_st;

static int run_boot_rec_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  boot_rec_job_st *pstJ = (boot_rec_job_st *)pvUser;
  bf_chat__db_recover_streaming_on_boot(pstDb, "dev_local", pstJ->i64NowMs);
  return DM_OK;
}

/* TC-BF653-03: 防线 2 DB 硬不变量（promote + 开机恢复删旧插新、0 原位 SET conv_seq） */
static int test_tc_bf653_03_db_relocate_invariant(void)
{
  char acDir[512];
  bf_chat_stream_msg_precreate_in_st stPre;
  wait_pre_st stPreW;
  wait_rc_st stFinW;
  bf_chat_turn_finish_in_st stFin;
  int64 i64OldID = 0;
  int64 i64U2ID = 0;
  int64 i64U2Seq = 0;
  int64 i64NewID = 0;
  int64 i64NewSeq = 0;
  int64 i64OldCnt = -1;
  int32 i32DelIdx = -1;
  int32 i32NewIdx = -1;
  uint32 u32I = 0u;

  ASSERT_EQ(setup_env(acDir, sizeof(acDir)), 0);
  ASSERT_EQ(seed_sync(), DM_OK);

  memset(&stPre, 0, sizeof(stPre));
  memset(&stPreW, 0, sizeof(stPreW));
  stPre.i64TurnID = 500;
  stPre.i64ConvID = 100;
  stPre.i64BotID = 10;
  stPre.pcLocalDeviceID = "dev_local";
  stPreW.iPending = 1;
  ASSERT_EQ(bf_chat_turn_precreate_msg(&stPre, on_pre_cb, &stPreW), DM_OK);
  while (stPreW.iPending > 0)
    pump_ms(10u);
  i64OldID = stPreW.stOut.i64MsgID;

  ASSERT_EQ(
      exec_sql_wait("INSERT INTO chat_msg (msg_uid, conv_id, conv_seq, client_msg_id, sender_type, "
                    "sender_bot_id, msg_kind, body_text, card_json, attachments_json, queue_state, "
                    "reply_to_msg_id, fed_turn_id, turn_id, status, origin_device_id, created_ms, "
                    "updated_ms) VALUES ('msg_u2', 100, 4, '', 'human', 0, 'text', 'steer2', '{}', "
                    "'[]', 'SENT', 0, 500, 0, 'done', 'dev_local', 2000, 2000);"
                    "UPDATE chat_conv SET last_seq=4 WHERE id=100;"),
      DM_OK);
  ASSERT_EQ(query3_sync("SELECT id, conv_seq, '' FROM chat_msg WHERE msg_uid='msg_u2';", &i64U2ID,
                        &i64U2Seq, NULL, 0u),
            DM_OK);
  ASSERT_TRUE(i64U2ID > i64OldID);

  g_stPush.u32Cnt = 0u;
  memset(&stFin, 0, sizeof(stFin));
  memset(&stFinW, 0, sizeof(stFinW));
  stFin.i64TurnID = 500;
  stFin.i64ConvID = 100;
  stFin.i64BotID = 10;
  stFin.pcReplyText = "reply after steer2";
  stFin.pcBlocksJson = "[]";
  stFin.pcUsageJson = "{}";
  stFin.pcStatus = "done";
  stFinW.iPending = 1;
  ASSERT_EQ(bf_chat_turn_finish_v2(&stFin, on_id_cb, &stFinW), DM_OK);
  while (stFinW.iPending > 0)
    pump_ms(10u);
  ASSERT_EQ(stFinW.iRc, DM_OK);
  ASSERT_TRUE(stFinW.i64ID > i64U2ID);
  ASSERT_EQ(query3_sync("SELECT id, conv_seq, '' FROM chat_msg WHERE turn_id=500 AND "
                        "status='done';",
                        &i64NewID, &i64NewSeq, NULL, 0u),
            DM_OK);
  ASSERT_EQ(i64NewID, stFinW.i64ID);
  ASSERT_TRUE(i64NewSeq > i64U2Seq);
  ASSERT_EQ(
      query3_sync("SELECT COUNT(*), 0, '' FROM chat_msg WHERE id=2;", &i64OldCnt, NULL, NULL, 0u),
      DM_OK);
  ASSERT_EQ(i64OldCnt, 0);
  for (u32I = 0u; u32I < g_stPush.u32Cnt; u32I++)
  {
    if ((i32DelIdx < 0) && (NULL != strstr(g_stPush.astItems[u32I].acJson, "\"msg_deleted\"")))
      i32DelIdx = (int32)u32I;
    if ((i32NewIdx < 0) && (NULL != strstr(g_stPush.astItems[u32I].acJson, "\"msg_created\"")))
      i32NewIdx = (int32)u32I;
  }
  ASSERT_TRUE((i32DelIdx >= 0) && (i32NewIdx > i32DelIdx));

  /* 开机恢复倒挂流式行：删旧插新、保留 body_text 并回填 chat_turn.reply_msg_id */
  ASSERT_EQ(exec_sql_wait(
                "INSERT INTO chat_turn (id, turn_uid, proj_id, conv_id, bot_id, status, "
                "exec_device_id, started_ms, fed_msg_ids_json) "
                "VALUES (501, 'trn_uid_501', 1, 100, 10, 'streaming', 'dev_local', 3000, '[]');"
                "INSERT INTO chat_msg (id, msg_uid, conv_id, conv_seq, client_msg_id, sender_type, "
                "sender_bot_id, msg_kind, body_text, card_json, attachments_json, queue_state, "
                "reply_to_msg_id, fed_turn_id, turn_id, status, origin_device_id, created_ms, "
                "updated_ms, thinking_text, blocks_json) VALUES (50, 'msg_boot_old', 100, 6, '', "
                "'bot', 10, 'text', 'boot_preserved', '{}', '[]', 'SENT', 0, 0, 501, 'streaming', "
                "'dev_local', 3000, 3000, 'think_boot', '[]');"
                "INSERT INTO chat_msg (id, msg_uid, conv_id, conv_seq, client_msg_id, sender_type, "
                "sender_bot_id, msg_kind, body_text, card_json, attachments_json, queue_state, "
                "reply_to_msg_id, fed_turn_id, turn_id, status, origin_device_id, created_ms, "
                "updated_ms) VALUES (51, 'msg_boot_u', 100, 7, '', 'human', 0, 'text', 'u_after', "
                "'{}', '[]', 'SENT', 0, 501, 0, 'done', 'dev_local', 3100, 3100);"
                "UPDATE chat_conv SET last_seq=7 WHERE id=100;"),
            DM_OK);
  {
    boot_rec_job_st stRec = {4000};
    ASSERT_EQ(dm_db_submit(run_boot_rec_job, on_nop_done, &stRec), DM_OK);
    pump_ms(80u);
  }
  {
    int64 i64BootID = 0;
    int64 i64BootSeq = 0;
    int64 i64ReplyRef = 0;
    char acBody[128] = "";
    ASSERT_EQ(query3_sync("SELECT id, conv_seq, body_text FROM chat_msg WHERE turn_id=501 AND "
                          "status='interrupted';",
                          &i64BootID, &i64BootSeq, acBody, sizeof(acBody)),
              DM_OK);
    ASSERT_TRUE(i64BootID > 51);
    ASSERT_TRUE(i64BootSeq > 7);
    ASSERT_EQ(strcmp(acBody, "boot_preserved"), 0);
    ASSERT_EQ(query3_sync("SELECT reply_msg_id, 0, '' FROM chat_turn WHERE id=501;", &i64ReplyRef,
                          NULL, NULL, 0u),
              DM_OK);
    ASSERT_EQ(i64ReplyRef, i64BootID);
  }

  teardown_env(acDir);
  return 0;
}

/* TC-BF653-04 & TC-BF653-05: 路由全量同步 + text->thinking 切段前移 + 同步 reset + 抑制异步 reset
 */
static int test_tc_bf653_04_05_routes_and_thought_split(void)
{
  char acDir[512];
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_turn_runner_st *pstRun = NULL;
  bf_acp_update_ev_st stEv;
  const char *pcTh1 = "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                      "\"sessionId\":\"sid_s\",\"update\":{\"sessionUpdate\":"
                      "\"agent_thought_chunk\",\"content\":{\"type\":\"text\","
                      "\"text\":\"THINK_1_BODY\"}}}}";
  const char *pcTxt1 = "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                       "\"sessionId\":\"sid_s\",\"update\":{\"sessionUpdate\":"
                       "\"agent_message_chunk\",\"content\":{\"type\":\"text\","
                       "\"text\":\"REPLY_1_BODY\"}}}}";
  const char *pcTh2 = "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                      "\"sessionId\":\"sid_s\",\"update\":{\"sessionUpdate\":"
                      "\"agent_thought_chunk\",\"content\":{\"type\":\"text\","
                      "\"text\":\"THINK_2_FIRST_CHUNK\"}}}}";
  uint32 u32I = 0u;
  int32 i32ResetIdx = -1;
  int32 i32Th2Idx = -1;
  uint32 u32ResetCnt = 0u;

  ASSERT_EQ(setup_env(acDir, sizeof(acDir)), 0);
  ASSERT_EQ(seed_sync(), DM_OK);

  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 3u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->i64BotID = 10;
  pstSlot->i64ConvID = 100;
  pstSlot->i64ActiveTurnID = 500;
  pstSlot->u32ActiveTurns = 1u;
  bf_acp__copy_str(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");
  bf_acp__copy_str(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "sid_s");

  ASSERT_EQ(bf_acp__slot_push_prompt_route(pstSlot, 2001u, 100, 500, 0, 0), DM_TRUE);
  ASSERT_EQ(bf_acp__slot_push_prompt_route(pstSlot, 2002u, 100, 500, 0, 0), DM_TRUE);
  bf_acp__slot_bind_route_msg(pstSlot, 500, 888, 9);
  ASSERT_EQ(pstSlot->astPromptRoutes[0].i64MsgID, 888);
  ASSERT_EQ(pstSlot->astPromptRoutes[1].i64MsgID, 888);
  bf_acp__slot_clear_route_msg(pstSlot, 500);
  ASSERT_EQ(pstSlot->astPromptRoutes[0].i64MsgID, 0);
  ASSERT_EQ(pstSlot->astPromptRoutes[1].i64MsgID, 0);

  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u64RunSeq = 88u;
  pstRun->i64TurnID = 500;
  pstRun->i64ConvID = 100;
  pstRun->i64BotID = 10;
  pstRun->bPromptSent = DM_TRUE;
  pstRun->i64StreamingMsgID = 10;
  pstRun->u32SteerSplitBudget = 1u;
  bf_acp__copy_str(pstRun->acVendor, sizeof(pstRun->acVendor), "agy");
  bf_acp__copy_str(pstRun->acTurnUID, sizeof(pstRun->acTurnUID), "trn_uid_500");
  bf_acp__runner_bind_slot(pstRun, 1u);

  memset(&stEv, 0, sizeof(stEv));
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcTh1, strlen(pcTh1), &stEv), DM_OK);
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcTxt1, strlen(pcTxt1), &stEv), DM_OK);
  ASSERT_TRUE(pstRun->uReplyLen > 0u);
  ASSERT_TRUE(pstRun->u32BlockCount > 0u);

  g_stPush.u32Cnt = 0u;
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcTh2, strlen(pcTh2), &stEv), DM_OK);
  pump_ms(100u);

  ASSERT_EQ(pstRun->u32SteerSplitBudget, 0u);
  ASSERT_TRUE(NULL != pstSlot->pcThinkingBuf);
  ASSERT_EQ(strcmp(pstSlot->pcThinkingBuf, "THINK_2_FIRST_CHUNK"), 0);
  ASSERT_EQ(pstRun->uReplyLen, 0u);

  for (u32I = 0u; u32I < g_stPush.u32Cnt; u32I++)
  {
    if (NULL != strstr(g_stPush.astItems[u32I].acJson, "\"reason\":\"segment_reset\""))
    {
      u32ResetCnt++;
      if (i32ResetIdx < 0)
        i32ResetIdx = (int32)u32I;
      ASSERT_TRUE(NULL != strstr(g_stPush.astItems[u32I].acJson, "\"next_msg_id\":0"));
    }
    if ((i32Th2Idx < 0) && (NULL != strstr(g_stPush.astItems[u32I].acJson, "THINK_2_FIRST_CHUNK")))
    {
      i32Th2Idx = (int32)u32I;
    }
  }
  ASSERT_EQ(u32ResetCnt, 1u);
  ASSERT_TRUE((i32ResetIdx >= 0) && (i32Th2Idx > i32ResetIdx));

  ASSERT_EQ(bf_acp_decode_update_line(1u, pcTxt1, strlen(pcTxt1), &stEv), DM_OK);
  g_stPush.u32Cnt = 0u;
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcTh2, strlen(pcTh2), &stEv), DM_OK);
  pump_ms(60u);
  for (u32I = 0u; u32I < g_stPush.u32Cnt; u32I++)
  {
    ASSERT_TRUE(NULL == strstr(g_stPush.astItems[u32I].acJson, "\"reason\":\"segment_reset\""));
  }

  teardown_env(acDir);
  return 0;
}

/* TC-BF653-06 (§4 BF-639-D): turn_cancel 兼容 'running' 且推 abort_reason:"user_stop" + turn_uid */
static int test_tc_bf653_06_turn_cancel_abort_reason(void)
{
  char acDir[512];
  wait_rc_st stW = {1, DM_OK, 0};
  uint32 u32I = 0u;
  bool_t bSawCancel = DM_FALSE;
  char acStatus[64] = "";

  ASSERT_EQ(setup_env(acDir, sizeof(acDir)), 0);
  ASSERT_EQ(seed_sync(), DM_OK);
  ASSERT_EQ(exec_sql_wait("UPDATE chat_turn SET status='running' WHERE id=500;"), DM_OK);

  g_stPush.u32Cnt = 0u;
  ASSERT_EQ(bf_chat_turn_cancel(500, 10, on_rc_cb, &stW), DM_OK);
  while (stW.iPending > 0)
    pump_ms(10u);
  ASSERT_EQ(stW.iRc, DM_OK);
  ASSERT_EQ(query3_sync("SELECT id, 0, status FROM chat_turn WHERE id=500;", NULL, NULL, acStatus,
                        sizeof(acStatus)),
            DM_OK);
  ASSERT_EQ(strcmp(acStatus, "aborted"), 0);

  for (u32I = 0u; u32I < g_stPush.u32Cnt; u32I++)
  {
    if ((BF_CHAT_TOPIC_TURN_STREAM == g_stPush.astItems[u32I].u16Topic) &&
        (NULL != strstr(g_stPush.astItems[u32I].acJson, "\"kind\":\"cancelled\"")))
    {
      bSawCancel = DM_TRUE;
      ASSERT_TRUE(NULL != strstr(g_stPush.astItems[u32I].acJson, "\"abort_reason\":\"user_stop\""));
      ASSERT_TRUE(NULL != strstr(g_stPush.astItems[u32I].acJson, "\"turn_uid\":\"trn_uid_500\""));
    }
  }
  ASSERT_EQ(bSawCancel, DM_TRUE);

  teardown_env(acDir);
  return 0;
}

typedef struct query_text2_job
{
  const char *pcSql;
  char acCol0[512];
  char acCol1[512];
} query_text2_job_st;

static int run_query_text2_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  query_text2_job_st *pstJ = (query_text2_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    bf_str_copy(pstJ->acCol0, sizeof(pstJ->acCol0), dm_db_col_text(pstS, 0));
    bf_str_copy(pstJ->acCol1, sizeof(pstJ->acCol1), dm_db_col_text(pstS, 1));
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static int query_text2_sync(dm_in const char *pcSql, dm_out char *pcCol0, dm_in size_t uCap0,
                            dm_out char *pcCol1, dm_in size_t uCap1)
{
  query_text2_job_st stQ;
  memset(&stQ, 0, sizeof(stQ));
  stQ.pcSql = pcSql;
  if (DM_OK != dm_db_submit(run_query_text2_job, on_nop_done, &stQ))
    return DM_FAILD;
  pump_ms(60u);
  if ((NULL != pcCol0) && (uCap0 > 0u))
    bf_str_copy(pcCol0, uCap0, stQ.acCol0);
  if ((NULL != pcCol1) && (uCap1 > 0u))
    bf_str_copy(pcCol1, uCap1, stQ.acCol1);
  return DM_OK;
}

static const char *g_pcSelfExe = NULL;

/* TC-BF681-01: 尾字吸收回写前段气泡 + blocks_json="[]" 合法拼接 + 在途 pcDetachedTail 移交 */
static int test_tc_bf681_01_tail_absorb_empty_arr_and_detach(void)
{
  char acDir[512];
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_turn_runner_st *pstRun = NULL;
  bf_chat_stream_msg_precreate_in_st stPre;
  wait_pre_st stPreW;
  bf_acp_update_ev_st stEv;
  char acBody[512] = "";
  char acBlocks[512] = "";
  bool_t bSawMsgUpdated = DM_FALSE;
  uint32 u32I = 0u;
  const char *pcPreText = "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                          "\"sessionId\":\"sid_681\",\"update\":{\"sessionUpdate\":"
                          "\"agent_message_chunk\",\"content\":{\"type\":\"text\","
                          "\"text\":\"已修好后端并\"}}}}";
  const char *pcTailText = "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                           "\"sessionId\":\"sid_681\",\"update\":{\"sessionUpdate\":"
                           "\"agent_message_chunk\",\"content\":{\"type\":\"text\","
                           "\"text\":\"好并单刷 iPad。\\n\"}}}}";
  const char *pcThink2 = "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                         "\"sessionId\":\"sid_681\",\"update\":{\"sessionUpdate\":"
                         "\"agent_thought_chunk\",\"content\":{\"type\":\"text\","
                         "\"text\":\"Initial testing logs...\"}}}}";
  const char *pcReply2 = "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                         "\"sessionId\":\"sid_681\",\"update\":{\"sessionUpdate\":"
                         "\"agent_message_chunk\",\"content\":{\"type\":\"text\","
                         "\"text\":\"新段独立回复\"}}}}";
  const char *pcDetPre = "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                         "\"sessionId\":\"sid_681\",\"update\":{\"sessionUpdate\":"
                         "\"agent_message_chunk\",\"content\":{\"type\":\"text\","
                         "\"text\":\"seg_detach_\"}}}}";
  const char *pcDetTail = "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                          "\"sessionId\":\"sid_681\",\"update\":{\"sessionUpdate\":"
                          "\"agent_message_chunk\",\"content\":{\"type\":\"text\","
                          "\"text\":\"detached_tail!\"}}}}";

  ASSERT_EQ(setup_env(acDir, sizeof(acDir)), 0);
  ASSERT_EQ(seed_sync(), DM_OK);

  /* 子场景 A: 复现 1530046 -> PRE_STEER -> 尾字 "好并单刷 iPad。\n" -> thinking -> U2 reply */
  memset(&stPre, 0, sizeof(stPre));
  memset(&stPreW, 0, sizeof(stPreW));
  stPre.i64TurnID = 500;
  stPre.i64ConvID = 100;
  stPre.i64BotID = 10;
  stPre.pcLocalDeviceID = "dev_local";
  stPreW.iPending = 1;
  ASSERT_EQ(bf_chat_turn_precreate_msg(&stPre, on_pre_cb, &stPreW), DM_OK);
  while (stPreW.iPending > 0)
    pump_ms(10u);
  ASSERT_EQ(stPreW.iRc, DM_OK);

  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->i64BotID = 10;
  pstSlot->i64ConvID = 100;
  pstSlot->i64ActiveTurnID = 500;
  pstSlot->u32ActiveTurns = 2u;
  pstSlot->stCaps.bCapSteer = DM_TRUE;
  bf_acp__copy_str(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");
  bf_acp__copy_str(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "sid_681");
  ASSERT_EQ(bf_acp__slot_push_prompt_route(pstSlot, 3001u, 100, 500, stPreW.stOut.i64MsgID,
                                           stPreW.stOut.i64ConvSeq),
            DM_TRUE);
  ASSERT_EQ(bf_acp__slot_push_prompt_route(pstSlot, 3002u, 100, 500, 0, 0), DM_TRUE);

  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u64RunSeq = 181u;
  pstRun->i64TurnID = 500;
  pstRun->i64ConvID = 100;
  pstRun->i64BotID = 10;
  pstRun->bPromptSent = DM_TRUE;
  pstRun->i64StreamingMsgID = stPreW.stOut.i64MsgID;
  pstRun->i64StreamingConvSeq = stPreW.stOut.i64ConvSeq;
  bf_acp__copy_str(pstRun->acVendor, sizeof(pstRun->acVendor), "agy");
  bf_acp__copy_str(pstRun->acTurnUID, sizeof(pstRun->acTurnUID), "trn_uid_500");
  bf_acp__runner_bind_slot(pstRun, 1u);

  memset(&stEv, 0, sizeof(stEv));
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcPreText, strlen(pcPreText), &stEv), DM_OK);
  ASSERT_TRUE(pstRun->uReplyLen > 0u);

  g_stPush.u32Cnt = 0u;
  bf_acp_flush_partial_for_steer(100, 10, NULL);
  ASSERT_EQ(pstRun->bTailAbsorbArmed, DM_TRUE);
  ASSERT_EQ(pstRun->bPreSteerFlushInFlight, DM_TRUE);
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcTailText, strlen(pcTailText), &stEv), DM_OK);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_UNKNOWN);
  ASSERT_EQ(pstRun->uReplyLen, 0u);

  ASSERT_EQ(bf_acp_decode_update_line(1u, pcThink2, strlen(pcThink2), &stEv), DM_OK);
  ASSERT_EQ(pstRun->bTailAbsorbArmed, DM_FALSE);
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcReply2, strlen(pcReply2), &stEv), DM_OK);
  pump_ms(120u);

  ASSERT_EQ(query_text2_sync("SELECT body_text, blocks_json FROM chat_msg WHERE turn_id=500 AND "
                             "sender_type='bot' AND status='done' ORDER BY id ASC LIMIT 1;",
                             acBody, sizeof(acBody), acBlocks, sizeof(acBlocks)),
            DM_OK);
  ASSERT_EQ(strcmp(acBody, "已修好后端并好并单刷 iPad。\n"), 0);
  ASSERT_TRUE(NULL != strstr(acBlocks, "已修好后端并好并单刷 iPad。"));
  ASSERT_TRUE((NULL != pstRun->pcReplyBuf) && (0 == strcmp(pstRun->pcReplyBuf, "新段独立回复")));
  ASSERT_TRUE(NULL == strstr(pstRun->pcReplyBuf, "好并单刷"));
  for (u32I = 0u; u32I < g_stPush.u32Cnt; u32I++)
  {
    if ((NULL != strstr(g_stPush.astItems[u32I].acJson, "\"event\":\"msg_updated\"")) &&
        (NULL != strstr(g_stPush.astItems[u32I].acJson, "\\\"segment\\\":true")))
    {
      bSawMsgUpdated = DM_TRUE;
      break;
    }
  }
  ASSERT_EQ(bSawMsgUpdated, DM_TRUE);

  /* 子场景 B ([P1-2]#1): blocks_json="[]" 合法拼接绝无 [,{...}] */
  ASSERT_EQ(exec_sql_wait(
                "INSERT INTO chat_msg (id, msg_uid, conv_id, conv_seq, client_msg_id, sender_type, "
                "sender_bot_id, msg_kind, body_text, card_json, attachments_json, queue_state, "
                "reply_to_msg_id, fed_turn_id, turn_id, status, origin_device_id, created_ms, "
                "updated_ms, thinking_text, blocks_json) VALUES (700, 'msg_empty_blk', 100, 20, "
                "'', 'bot', 10, 'text', 'prev_', '{\"segment\":true}', '[]', 'SENT', 0, 0, 500, "
                "'done', 'dev_local', 2000, 2000, '', '[]');"),
            DM_OK);
  ASSERT_EQ(bf_chat_msg_append_tail_text(700, 100, 10, 500, "tail_ok"), DM_OK);
  pump_ms(80u);
  ASSERT_EQ(query_text2_sync("SELECT body_text, blocks_json FROM chat_msg WHERE id=700;", acBody,
                             sizeof(acBody), acBlocks, sizeof(acBlocks)),
            DM_OK);
  ASSERT_EQ(strcmp(acBody, "prev_tail_ok"), 0);
  ASSERT_EQ(strcmp(acBlocks,
                   "[{\"seq\":0,\"kind\":\"text\",\"step_kind\":\"text\",\"text\":\"tail_ok\"}]"),
            0);
  ASSERT_TRUE(NULL == strstr(acBlocks, "[,"));

  /* 子场景 C ([P1-3]): bPreSteerFlushInFlight==DM_TRUE 且 pcPendingTailBuf 非空时 runner_clear
   * 移交 pcDetachedTail，回执后成功落盘且 0B 泄漏 */
  bf_acp__runner_clear(pstRun);
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u64RunSeq = 182u;
  pstRun->i64TurnID = 500;
  pstRun->i64ConvID = 100;
  pstRun->i64BotID = 10;
  pstRun->bPromptSent = DM_TRUE;
  bf_acp__copy_str(pstRun->acVendor, sizeof(pstRun->acVendor), "agy");
  bf_acp__copy_str(pstRun->acTurnUID, sizeof(pstRun->acTurnUID), "trn_uid_500");
  bf_acp__runner_bind_slot(pstRun, 1u);

  ASSERT_EQ(bf_acp_decode_update_line(1u, pcDetPre, strlen(pcDetPre), &stEv), DM_OK);
  bf_acp_flush_partial_for_steer(100, 10, NULL);
  ASSERT_EQ(pstRun->bPreSteerFlushInFlight, DM_TRUE);
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcDetTail, strlen(pcDetTail), &stEv), DM_OK);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_UNKNOWN);
  ASSERT_TRUE(pstRun->uPendingTailLen > 0u);
  bf_acp__runner_clear(pstRun);
  pump_ms(140u);

  ASSERT_EQ(query_text2_sync("SELECT body_text, blocks_json FROM chat_msg WHERE turn_id=500 AND "
                             "body_text LIKE 'seg_detach_%' ORDER BY id DESC LIMIT 1;",
                             acBody, sizeof(acBody), acBlocks, sizeof(acBlocks)),
            DM_OK);
  ASSERT_EQ(strcmp(acBody, "seg_detach_detached_tail!"), 0);

  teardown_env(acDir);
  return 0;
}

/* TC-BF681-02: 惰性建泡 + [P1-1] 早期 connecting 空段插队丢弃 + 方案 A turn_trace 兼容 */
static int test_tc_bf681_02_lazy_precreate_early_discard_and_turn_trace(void)
{
  char acDir[512];
  bf_proc_spawn_opt_st stPSpawn;
  bf_proc_h hSink = BF_PROC_H_INVALID;
  const char *apcArgs[3];
  bf_acp_proc_st *pstProc = NULL;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_turn_runner_st *pstRun = NULL;
  bf_chat_stream_msg_precreate_in_st stPre;
  wait_pre_st stPreW;
  bf_chat_dispatch_out_st stDisp;
  bf_acp_update_ev_st stEv;
  int64 i64StreamCnt = -1;
  int64 i64TraceCnt = -1;
  int64 i64EmptyTextCnt = -1;
  const char *pcTh = "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                     "\"sessionId\":\"sid_681b\",\"update\":{\"sessionUpdate\":"
                     "\"agent_thought_chunk\",\"content\":{\"type\":\"text\","
                     "\"text\":\"lazy_think_start\"}}}}";
  const char *pcTool = "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                       "\"sessionId\":\"sid_681b\",\"update\":{\"sessionUpdate\":\"tool_call\","
                       "\"toolCallId\":\"tc_1\",\"title\":\"read_file\",\"status\":\"running\"}}}";

  ASSERT_EQ(setup_env(acDir, sizeof(acDir)), 0);
  ASSERT_EQ(seed_sync(), DM_OK);

  apcArgs[0] = g_pcSelfExe;
  apcArgs[1] = "--mock-sink";
  apcArgs[2] = NULL;
  memset(&stPSpawn, 0, sizeof(stPSpawn));
  stPSpawn.pcLabel = "bf681_sink";
  stPSpawn.pcProgram = g_pcSelfExe;
  stPSpawn.ppcArgs = apcArgs;
  stPSpawn.pcCwd = acDir;
  stPSpawn.u8Kind = BF_PROC_OWNED;
  ASSERT_EQ(proc_spawn_managed(&stPSpawn, &hSink), DM_OK);

  memset(&stPre, 0, sizeof(stPre));
  memset(&stPreW, 0, sizeof(stPreW));
  stPre.i64TurnID = 500;
  stPre.i64ConvID = 100;
  stPre.i64BotID = 10;
  stPre.pcLocalDeviceID = "dev_local";
  stPreW.iPending = 1;
  ASSERT_EQ(bf_chat_turn_precreate_msg(&stPre, on_pre_cb, &stPreW), DM_OK);
  while (stPreW.iPending > 0)
    pump_ms(10u);
  ASSERT_EQ(stPreW.iRc, DM_OK);

  pstProc = &g_stAcpMgr.astProcs[0];
  memset(pstProc, 0, sizeof(*pstProc));
  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = 1u;
  pstProc->u32Gen = 1u;
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->hProc = hSink;
  pstProc->u32AttachedSlots = 1u;
  pstProc->u32ActiveTurns = 1u;
  bf_acp__copy_str(pstProc->acVendor, sizeof(pstProc->acVendor), "agy");

  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->u32ProcID = 1u;
  pstSlot->u32ProcGen = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->hProc = hSink;
  pstSlot->i64BotID = 10;
  pstSlot->i64ConvID = 100;
  pstSlot->i64ActiveTurnID = 500;
  pstSlot->u32ActiveTurns = 1u;
  pstSlot->stCaps.bCapSteer = DM_TRUE;
  bf_acp__copy_str(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");
  bf_acp__copy_str(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "sid_681b");
  ASSERT_EQ(bf_acp__slot_push_prompt_route(pstSlot, 4001u, 100, 500, stPreW.stOut.i64MsgID,
                                           stPreW.stOut.i64ConvSeq),
            DM_TRUE);

  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u64RunSeq = 281u;
  pstRun->i64TurnID = 500;
  pstRun->i64ConvID = 100;
  pstRun->i64BotID = 10;
  pstRun->bPromptSent = DM_TRUE;
  pstRun->i64StreamingMsgID = stPreW.stOut.i64MsgID;
  pstRun->i64StreamingConvSeq = stPreW.stOut.i64ConvSeq;
  bf_acp__copy_str(pstRun->acVendor, sizeof(pstRun->acVendor), "agy");
  bf_acp__copy_str(pstRun->acTurnUID, sizeof(pstRun->acTurnUID), "trn_uid_500");
  bf_acp__runner_bind_slot(pstRun, 1u);

  /* [P1-1] 早期空段 PRE_STEER 丢弃 -> bHasFlushedSegment=DM_TRUE, i64StreamingMsgID=0 */
  bf_acp_flush_partial_for_steer(100, 10, NULL);
  pump_ms(80u);
  ASSERT_EQ(pstRun->bHasFlushedSegment, DM_TRUE);
  ASSERT_EQ(pstRun->i64StreamingMsgID, 0);
  ASSERT_EQ(pstRun->u32StreamSegGen, 1u);

  /* bf_acp_on_chat_steer 绝不提前预建空占位 */
  memset(&stDisp, 0, sizeof(stDisp));
  stDisp.i64TurnID = 500;
  stDisp.i64ConvID = 100;
  stDisp.i64BotID = 10;
  stDisp.pcMergedPrompt = "steer while connecting";
  ASSERT_EQ(bf_acp_on_chat_steer(&stDisp, NULL), DM_OK);
  pump_ms(80u);
  ASSERT_EQ(pstRun->i64StreamingMsgID, 0);
  ASSERT_EQ(pstRun->bSegPrecreateInFlight, DM_FALSE);
  ASSERT_EQ(query3_sync("SELECT COUNT(*), 0, '' FROM chat_msg WHERE turn_id=500 AND "
                        "status='streaming';",
                        &i64StreamCnt, NULL, NULL, 0u),
            DM_OK);
  ASSERT_EQ(i64StreamCnt, 0);

  /* 首条 thought 抵达 -> 惰性建泡成功绑定新 i64StreamingMsgID > 0 并标脏 */
  memset(&stEv, 0, sizeof(stEv));
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcTh, strlen(pcTh), &stEv), DM_OK);
  ASSERT_EQ(pstRun->bSegPrecreateInFlight, DM_TRUE);
  pump_ms(100u);
  ASSERT_TRUE(pstRun->i64StreamingMsgID > 0);
  ASSERT_EQ(pstRun->bSegPrecreateInFlight, DM_FALSE);
  ASSERT_EQ(pstRun->bPersistDirty, DM_TRUE);

  /* 仅 thinking + tool 期插队 -> 按方案 A 落盘 msg_kind='turn_trace'，0 条空 text 行 */
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcTool, strlen(pcTool), &stEv), DM_OK);
  bf_acp_flush_partial_for_steer(100, 10, NULL);
  pump_ms(100u);
  ASSERT_EQ(query3_sync("SELECT COUNT(*), 0, '' FROM chat_msg WHERE turn_id=500 AND "
                        "msg_kind='turn_trace';",
                        &i64TraceCnt, NULL, NULL, 0u),
            DM_OK);
  ASSERT_EQ(i64TraceCnt, 1);
  ASSERT_EQ(query3_sync("SELECT COUNT(*), 0, '' FROM chat_msg WHERE turn_id=500 AND "
                        "msg_kind='text' AND body_text='';",
                        &i64EmptyTextCnt, NULL, NULL, 0u),
            DM_OK);
  ASSERT_EQ(i64EmptyTextCnt, 0);

  (void)proc_kill(hSink);
  pstSlot->hProc = BF_PROC_H_INVALID;
  pstProc->hProc = BF_PROC_H_INVALID;
  teardown_env(acDir);
  return 0;
}

/* TC-BF681-03: Codex 单 Prompt 宽限窗/思考分流 + [P1-2]#2 多空行精准删并逐推 msg.deleted */
static int test_tc_bf681_03_codex_grace_and_multi_empty_dedup(void)
{
  char acDir[512];
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_turn_runner_st *pstRun = NULL;
  bf_acp_update_ev_st stEv;
  bf_chat_stream_msg_precreate_in_st stPre;
  wait_pre_st stPreW;
  char acBody[512] = "";
  char acBlocks[512] = "";
  int64 i64StreamCnt = -1;
  uint32 u32I = 0u;
  uint32 u32DelCnt = 0u;
  bool_t bSawDel801 = DM_FALSE;
  bool_t bSawDel802 = DM_FALSE;
  const char *pcCdxSeg1 = "{\"jsonrpc\":\"2.0\",\"method\":\"item/agentMessage/delta\",\"params\":{"
                          "\"threadId\":\"th_681\",\"delta\":\"codex_seg1_\"}}";
  const char *pcCdxTail = "{\"jsonrpc\":\"2.0\",\"method\":\"item/agentMessage/delta\",\"params\":{"
                          "\"threadId\":\"th_681\",\"delta\":\"tail_in_grace\"}}";
  const char *pcCdxReas =
      "{\"jsonrpc\":\"2.0\",\"method\":\"item/reasoning/summaryTextDelta\",\"params\":{"
      "\"threadId\":\"th_681\",\"delta\":\"codex_reason2\"}}";
  const char *pcCdxSeg2 = "{\"jsonrpc\":\"2.0\",\"method\":\"item/agentMessage/delta\",\"params\":{"
                          "\"threadId\":\"th_681\",\"delta\":\"codex_seg2_\"}}";
  const char *pcCdxAfter =
      "{\"jsonrpc\":\"2.0\",\"method\":\"item/agentMessage/delta\",\"params\":{"
      "\"threadId\":\"th_681\",\"delta\":\"fresh_after_timeout\"}}";

  ASSERT_EQ(setup_env(acDir, sizeof(acDir)), 0);
  ASSERT_EQ(seed_sync(), DM_OK);

  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->i64BotID = 10;
  pstSlot->i64ConvID = 100;
  pstSlot->i64ActiveTurnID = 500;
  pstSlot->u32ActiveTurns = 1u;
  pstSlot->stCaps.bCapSteer = DM_TRUE;
  bf_acp__copy_str(pstSlot->acVendor, sizeof(pstSlot->acVendor), "codex");
  bf_acp__copy_str(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "th_681");
  ASSERT_EQ(bf_acp__slot_push_prompt_route(pstSlot, 5001u, 100, 500, 0, 0), DM_TRUE);

  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u64RunSeq = 381u;
  pstRun->i64TurnID = 500;
  pstRun->i64ConvID = 100;
  pstRun->i64BotID = 10;
  pstRun->bPromptSent = DM_TRUE;
  bf_acp__copy_str(pstRun->acVendor, sizeof(pstRun->acVendor), "codex");
  bf_acp__copy_str(pstRun->acTurnUID, sizeof(pstRun->acTurnUID), "trn_uid_500");
  bf_acp__runner_bind_slot(pstRun, 1u);

  /* 单 Prompt <=1500ms 宽限窗吸收尾字 + item/reasoning/summaryTextDelta 立刻 disarm 回写 */
  memset(&stEv, 0, sizeof(stEv));
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcCdxSeg1, strlen(pcCdxSeg1), &stEv), DM_OK);
  bf_acp_flush_partial_for_steer(100, 10, NULL);
  pump_ms(80u);
  ASSERT_EQ(pstRun->bTailAbsorbArmed, DM_TRUE);
  ASSERT_TRUE(pstRun->i64LastPreSteerTextMsgID > 0);

  ASSERT_EQ(bf_acp_decode_update_line(1u, pcCdxTail, strlen(pcCdxTail), &stEv), DM_OK);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_UNKNOWN);
  ASSERT_EQ(pstRun->uReplyLen, 0u);

  ASSERT_EQ(bf_acp_decode_update_line(1u, pcCdxReas, strlen(pcCdxReas), &stEv), DM_OK);
  ASSERT_EQ(pstRun->bTailAbsorbArmed, DM_FALSE);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_THOUGHT_CHUNK);
  pump_ms(100u);
  ASSERT_EQ(query_text2_sync("SELECT body_text, blocks_json FROM chat_msg WHERE turn_id=500 AND "
                             "body_text LIKE 'codex_seg1_%' LIMIT 1;",
                             acBody, sizeof(acBody), acBlocks, sizeof(acBlocks)),
            DM_OK);
  ASSERT_EQ(strcmp(acBody, "codex_seg1_tail_in_grace"), 0);

  /* 超过 1500ms 宽限窗自动 disarm 且新正文不丢失 */
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcCdxSeg2, strlen(pcCdxSeg2), &stEv), DM_OK);
  bf_acp_flush_partial_for_steer(100, 10, NULL);
  pump_ms(80u);
  ASSERT_EQ(pstRun->bTailAbsorbArmed, DM_TRUE);
  pstRun->u64TailAbsorbArmedMonoMs =
      ((uint64)bf_now_mono_ms() > 2000u) ? ((uint64)bf_now_mono_ms() - 2000u) : 0u;
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcCdxAfter, strlen(pcCdxAfter), &stEv), DM_OK);
  ASSERT_EQ(pstRun->bTailAbsorbArmed, DM_FALSE);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_TEXT_CHUNK);
  ASSERT_TRUE((NULL != pstRun->pcReplyBuf) &&
              (0 == strcmp(pstRun->pcReplyBuf, "fresh_after_timeout")));

  /* [P1-2]#2: 同 turn_id 预先插入 2 条全空 streaming 占位 -> precreate 删尽 2 条并逐推 2 条
   * msg.deleted */
  ASSERT_EQ(exec_sql_wait(
                "DELETE FROM chat_msg WHERE turn_id=500 AND status='streaming';"
                "INSERT INTO chat_msg (id, msg_uid, conv_id, conv_seq, client_msg_id, sender_type, "
                "sender_bot_id, msg_kind, body_text, card_json, attachments_json, queue_state, "
                "reply_to_msg_id, fed_turn_id, turn_id, status, origin_device_id, created_ms, "
                "updated_ms, thinking_text, blocks_json) VALUES "
                "(801, 'empty_801', 100, 30, '', 'bot', 10, 'text', '', '{}', '[]', 'SENT', 0, 0, "
                "500, 'streaming', 'dev_local', 3000, 3000, '', '[]'),"
                "(802, 'empty_802', 100, 31, '', 'bot', 10, 'text', '', '{}', '[]', 'SENT', 0, 0, "
                "500, 'streaming', 'dev_local', 3001, 3001, '', '[]');"),
            DM_OK);
  g_stPush.u32Cnt = 0u;
  memset(&stPre, 0, sizeof(stPre));
  memset(&stPreW, 0, sizeof(stPreW));
  stPre.i64TurnID = 500;
  stPre.i64ConvID = 100;
  stPre.i64BotID = 10;
  stPre.bIsSegment = DM_TRUE;
  stPre.pcLocalDeviceID = "dev_local";
  stPreW.iPending = 1;
  ASSERT_EQ(bf_chat_turn_precreate_msg(&stPre, on_pre_cb, &stPreW), DM_OK);
  while (stPreW.iPending > 0)
    pump_ms(10u);
  ASSERT_EQ(stPreW.iRc, DM_OK);
  ASSERT_TRUE(stPreW.stOut.i64MsgID > 802);

  ASSERT_EQ(query3_sync("SELECT COUNT(*), 0, '' FROM chat_msg WHERE turn_id=500 AND "
                        "status='streaming';",
                        &i64StreamCnt, NULL, NULL, 0u),
            DM_OK);
  ASSERT_EQ(i64StreamCnt, 1);
  for (u32I = 0u; u32I < g_stPush.u32Cnt; u32I++)
  {
    if (NULL != strstr(g_stPush.astItems[u32I].acJson, "\"msg_deleted\""))
    {
      u32DelCnt++;
      if (NULL != strstr(g_stPush.astItems[u32I].acJson, "\"id\":801"))
        bSawDel801 = DM_TRUE;
      if (NULL != strstr(g_stPush.astItems[u32I].acJson, "\"id\":802"))
        bSawDel802 = DM_TRUE;
    }
  }
  ASSERT_EQ(u32DelCnt, 2u);
  ASSERT_EQ(bSawDel801, DM_TRUE);
  ASSERT_EQ(bSawDel802, DM_TRUE);

  teardown_env(acDir);
  return 0;
}

int main(int argc, char **argv)
{
  size_t uLeak = 0u;

  if ((argc >= 2) && (0 == strcmp(argv[1], "--mock-sink")))
  {
    char acBuf[256];
    while (NULL != fgets(acBuf, (int)sizeof(acBuf), stdin))
    {
    }
    return 0;
  }
  g_pcSelfExe = (argc >= 1) ? argv[0] : "";

  dm_set_loop_thread();
  dm_mem_tag_init();
  if (0 != test_tc_bf653_01_02_discard_and_stale_fence())
    return 1;
  if (0 != test_tc_bf653_03_db_relocate_invariant())
    return 1;
  if (0 != test_tc_bf653_04_05_routes_and_thought_split())
    return 1;
  if (0 != test_tc_bf653_06_turn_cancel_abort_reason())
    return 1;
  if (0 != test_tc_bf681_01_tail_absorb_empty_arr_and_detach())
    return 1;
  if (0 != test_tc_bf681_02_lazy_precreate_early_discard_and_turn_trace())
    return 1;
  if (0 != test_tc_bf681_03_codex_grace_and_multi_empty_dedup())
    return 1;

  (void)dm_loop_close(dm_default_loop());
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    fprintf(stderr, "[FAIL] memory leak: leaked_bytes=%zu\n", uLeak);
    dm_mem_dump();
    return 1;
  }
  printf("[PASS] test_bf653_midturn_steer_seq_split (9/9 TCs, leaked_bytes=0)\n");
  return 0;
}
