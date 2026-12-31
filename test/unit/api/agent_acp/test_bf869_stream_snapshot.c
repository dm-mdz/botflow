/**
 ******************************************************************************
 * @file    test_bf869_stream_snapshot.c
 * @brief   BF-869 Part B Unit Suite:
 *          1) TOPIC_TURN_STREAM(5) canonical 2-event consolidation (turn_delta &
 *             turn_snapshot; 0 legacy acp/segment_reset emissions);
 *          2) 16-enum step_kind (+ mcp_server/image_path) on live tool deltas &
 *             5929 chat.stream.resume snapshot blocks;
 *          3) 5929 1:1 turn_snapshot parity incl. FE Q7 fields & full telemetry;
 *          4) bf_acp_on_remote_stream_ev canonical ingestion & rturn liveness
 *             watchdog reset rule.
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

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

typedef struct push_rec
{
  uint16 u16Topic;
  char acPayload[4096];
} push_rec_st;

static push_rec_st g_astPush[32];
static uint32 g_u32PushCnt = 0u;
static uint32 g_u32LegacyHits = 0u;

static void reset_push_cap(void)
{
  memset(g_astPush, 0, sizeof(g_astPush));
  g_u32PushCnt = 0u;
  g_u32LegacyHits = 0u;
}

static int spy_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                         dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)u64ConnID;
  (void)pvUser;
  if ((BF_CHAT_TOPIC_TURN_STREAM == u16TopicID) && (NULL != pvJson) && (u32Len > 0u))
  {
    const char *pcS = (const char *)pvJson;
    if ((NULL != strstr(pcS, "\"acp.chunk\"")) || (NULL != strstr(pcS, "\"acp.thought\"")) ||
        (NULL != strstr(pcS, "\"acp.heartbeat\"")) || (NULL != strstr(pcS, "\"acp.tool\"")) ||
        (NULL != strstr(pcS, "\"acp.phase\"")) || (NULL != strstr(pcS, "\"acp.terminal\"")) ||
        (NULL != strstr(pcS, "\"turn.segment_reset\"")))
    {
      g_u32LegacyHits++;
    }
    if (g_u32PushCnt < 32u)
    {
      size_t uCp = (u32Len < sizeof(g_astPush[0].acPayload) - 1u)
                       ? (size_t)u32Len
                       : (sizeof(g_astPush[0].acPayload) - 1u);
      g_astPush[g_u32PushCnt].u16Topic = u16TopicID;
      memcpy(g_astPush[g_u32PushCnt].acPayload, pvJson, uCp);
      g_astPush[g_u32PushCnt].acPayload[uCp] = '\0';
      g_u32PushCnt++;
    }
  }
  return DM_OK;
}

static int spy_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                       dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)pcPeerID;
  (void)u8ChanID;
  (void)pu8Frame;
  (void)u32Len;
  (void)pvUser;
  return DM_OK;
}

static void pump_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

typedef struct sql_job
{
  int iPending;
  int iRc;
  const char *pcSql;
} sql_job_st;

static int sql_exec_db(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  return dm_db_exec(pstDb, pstJ->pcSql);
}

static void sql_done_cb(dm_in int iRc, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static int exec_sql_sync(dm_in const char *pcSql)
{
  sql_job_st stJ = {1, DM_FAILD, pcSql};
  if (DM_OK != dm_db_submit(sql_exec_db, sql_done_cb, &stJ))
    return DM_FAILD;
  while (0 != stJ.iPending)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  return stJ.iRc;
}

static int tc_stream_delta_snapshot_and_5929(void)
{
  bf_acp_slot_st *pstSlot = &g_stAcpMgr.astSlots[0];
  bf_acp_turn_runner_st *pstRun = &g_astAcpRunners[0];
  bf_acp_update_ev_st stEv;
  char *pcSnap = NULL;
  size_t uSnapLen = 0u;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  uint64 u64Seq1 = 0u;
  uint64 u64Seq2 = 0u;
  int iErr = DM_OK;

  reset_push_cap();
  memset(pstSlot, 0, sizeof(*pstSlot));
  memset(pstRun, 0, sizeof(*pstRun));
  g_stAcpMgr.bInited = DM_TRUE;

  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->i64ProjID = 1;
  pstSlot->i64BotID = 10;
  pstSlot->i64ConvID = 100;
  pstSlot->i64ActiveTurnID = 500;
  pstSlot->i64TurnStartMs = bf_now_utc_ms() - 1200;
  bf_str_copy(pstSlot->acTurnUID, sizeof(pstSlot->acTurnUID), "tu_869");
  bf_str_copy(pstSlot->acModel, sizeof(pstSlot->acModel), "gemini-4-neon");
  bf_str_copy(pstSlot->acLastContextSource, sizeof(pstSlot->acLastContextSource), "authoritative");
  pstSlot->bHasContextThisTurn = DM_TRUE;
  pstSlot->u64LastUsedTokens = 2500u;
  pstSlot->u64LastContextWindow = 100000u;
  pstSlot->u64LastRawIn = 1800u;
  pstSlot->u64LastRawOut = 700u;
  pstSlot->u64LastRawCacheRead = 1200u;
  pstSlot->i64LastTtftMs = 150;
  pstSlot->dLastOutputTps = 48.5;
  pstSlot->dLastCacheHitRate = 0.6667;
  pstSlot->dLastCostUsd = 0.015;

  pstRun->bUsed = DM_TRUE;
  pstRun->bPromptSent = DM_TRUE;
  pstRun->u32SlotID = 1u;
  pstRun->i64ProjID = 1;
  pstRun->i64BotID = 10;
  pstRun->i64ConvID = 100;
  pstRun->i64TurnID = 500;
  pstRun->i64StreamingMsgID = 501;
  pstRun->i64StreamingConvSeq = 9;
  pstRun->i64StartedAtMs = pstSlot->i64TurnStartMs;
  bf_str_copy(pstRun->acTurnUID, sizeof(pstRun->acTurnUID), "tu_869");
  bf_str_copy(pstRun->acBotUID, sizeof(pstRun->acBotUID), "bot_10");
  bf_str_copy(pstRun->acConvUID, sizeof(pstRun->acConvUID), "conv_100");
  bf_str_copy(pstRun->acMsgUID, sizeof(pstRun->acMsgUID), "msg_501");
  bf_str_copy(pstRun->acDeviceID, sizeof(pstRun->acDeviceID), "local");

  /* 1. Thinking turn_delta */
  memset(&stEv, 0, sizeof(stEv));
  stEv.eKind = BF_ACP_U_THOUGHT_CHUNK;
  stEv.i64ConvID = 100;
  stEv.i64BotID = 10;
  stEv.i64TurnID = 500;
  stEv.i64MsgID = 501;
  stEv.i64ConvSeq = 9;
  stEv.i64TtftMs = 150;
  stEv.dOutputTps = 48.5;
  stEv.u64InputTokens = 1800u;
  stEv.u64OutputTokens = 700u;
  stEv.u64CacheReadTokens = 1200u;
  bf_str_copy(stEv.acText, sizeof(stEv.acText), "Reasoning step 1");
  bf_acp__stream_state_ingest_ev(pstSlot, &stEv);
  bf_acp__telemetry_emit_chunk_push(pstSlot, &stEv, DM_TRUE);
  ASSERT_EQ(g_u32PushCnt, 1u);
  pstDoc = dm_json_read(g_astPush[0].acPayload, strlen(g_astPush[0].acPayload), 16384u, &iErr);
  ASSERT_TRUE(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  ASSERT_STR_EQ(dm_json_str(pstR, "/event", ""), "turn_delta");
  ASSERT_STR_EQ(dm_json_str(pstR, "/delta_kind", ""), "thinking");
  ASSERT_STR_EQ(dm_json_str(pstR, "/step_kind", ""), "thinking");
  ASSERT_STR_EQ(dm_json_str(pstR, "/text", ""), "Reasoning step 1");
  ASSERT_EQ(dm_json_u64(pstR, "/telemetry/prompt_tokens", 0u), 1800u);
  ASSERT_EQ(dm_json_u64(pstR, "/telemetry/total_tokens", 0u), 2500u);
  u64Seq1 = dm_json_u64(pstR, "/seq", 0u);
  ASSERT_TRUE(u64Seq1 > 0u);
  dm_json_doc_free(pstDoc);

  /* 2. Tool turn_deltas with 16-enum step_kind (+ mcp_server & image_path) */
  memset(&stEv, 0, sizeof(stEv));
  stEv.eKind = BF_ACP_U_TOOL_CALL;
  stEv.i64ConvID = 100;
  stEv.i64BotID = 10;
  stEv.i64TurnID = 500;
  stEv.i64MsgID = 501;
  stEv.i64ConvSeq = 9;
  bf_str_copy(stEv.acToolID, sizeof(stEv.acToolID), "t_mcp");
  bf_str_copy(stEv.acToolName, sizeof(stEv.acToolName), "windows-mcp: click");
  bf_str_copy(stEv.acToolStatus, sizeof(stEv.acToolStatus), "running");
  bf_acp__stream_state_ingest_ev(pstSlot, &stEv);
  bf_acp__stream_state_emit_tool_push(pstSlot, &stEv);
  ASSERT_EQ(g_u32PushCnt, 2u);
  pstDoc = dm_json_read(g_astPush[1].acPayload, strlen(g_astPush[1].acPayload), 16384u, &iErr);
  ASSERT_TRUE(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  ASSERT_STR_EQ(dm_json_str(pstR, "/event", ""), "turn_delta");
  ASSERT_STR_EQ(dm_json_str(pstR, "/delta_kind", ""), "tool_start");
  ASSERT_STR_EQ(dm_json_str(pstR, "/step_kind", ""), "mcp");
  ASSERT_STR_EQ(dm_json_str(pstR, "/mcp_server", ""), "windows-mcp");
  dm_json_doc_free(pstDoc);

  bf_str_copy(stEv.acToolID, sizeof(stEv.acToolID), "t_img");
  bf_str_copy(stEv.acToolName, sizeof(stEv.acToolName), "file /work/shot.png");
  bf_str_copy(stEv.acToolStatus, sizeof(stEv.acToolStatus), "done");
  bf_str_copy(stEv.acToolDetail, sizeof(stEv.acToolDetail), "captured");
  bf_acp__stream_state_ingest_ev(pstSlot, &stEv);
  bf_acp__stream_state_emit_tool_push(pstSlot, &stEv);
  ASSERT_EQ(g_u32PushCnt, 3u);
  pstDoc = dm_json_read(g_astPush[2].acPayload, strlen(g_astPush[2].acPayload), 16384u, &iErr);
  ASSERT_TRUE(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  ASSERT_STR_EQ(dm_json_str(pstR, "/delta_kind", ""), "tool_end");
  ASSERT_STR_EQ(dm_json_str(pstR, "/step_kind", ""), "image");
  ASSERT_STR_EQ(dm_json_str(pstR, "/image_path", ""), "/work/shot.png");
  dm_json_doc_free(pstDoc);

  /* 3. Text turn_delta */
  memset(&stEv, 0, sizeof(stEv));
  stEv.eKind = BF_ACP_U_TEXT_CHUNK;
  stEv.i64ConvID = 100;
  stEv.i64BotID = 10;
  stEv.i64TurnID = 500;
  stEv.i64MsgID = 501;
  stEv.i64ConvSeq = 9;
  bf_str_copy(stEv.acText, sizeof(stEv.acText), "Final reply");
  (void)bf_acp__sb_append_cstr(&pstRun->pcReplyBuf, &pstRun->uReplyLen, &pstRun->uReplyCap,
                               "Final reply");
  bf_acp__stream_state_ingest_ev(pstSlot, &stEv);
  bf_acp__telemetry_emit_chunk_push(pstSlot, &stEv, DM_FALSE);
  ASSERT_EQ(g_u32PushCnt, 4u);
  pstDoc = dm_json_read(g_astPush[3].acPayload, strlen(g_astPush[3].acPayload), 16384u, &iErr);
  ASSERT_TRUE(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  ASSERT_STR_EQ(dm_json_str(pstR, "/event", ""), "turn_delta");
  ASSERT_STR_EQ(dm_json_str(pstR, "/delta_kind", ""), "text");
  ASSERT_STR_EQ(dm_json_str(pstR, "/step_kind", ""), "text");
  u64Seq2 = dm_json_u64(pstR, "/seq", 0u);
  ASSERT_TRUE(u64Seq2 > u64Seq1);
  dm_json_doc_free(pstDoc);

  /* 4. Phase turn_snapshot (working_silent=true) */
  bf_acp__runner_emit_phase_labeled(pstRun, "working_silent", "building");
  ASSERT_EQ(g_u32PushCnt, 5u);
  pstDoc = dm_json_read(g_astPush[4].acPayload, strlen(g_astPush[4].acPayload), 16384u, &iErr);
  ASSERT_TRUE(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  ASSERT_STR_EQ(dm_json_str(pstR, "/event", ""), "turn_snapshot");
  ASSERT_STR_EQ(dm_json_str(pstR, "/reason", ""), "phase");
  ASSERT_STR_EQ(dm_json_str(pstR, "/phase", ""), "working_silent");
  ASSERT_STR_EQ(dm_json_str(pstR, "/phase_label", ""), "building");
  ASSERT_EQ(dm_json_bool(pstR, "/working_silent", DM_FALSE), DM_TRUE);
  ASSERT_TRUE(dm_json_int(pstR, "/turn_started_ms", 0) > 0);
  ASSERT_TRUE(dm_json_int(pstR, "/server_now_ms", 0) > 0);
  dm_json_doc_free(pstDoc);

  /* 5. Terminal turn_snapshot: error (can_continue=true) & cancelled (can_continue=false) */
  bf_acp__emit_terminal_ev(100, 10, 500, 501, 9, "error", 1500, "EXEC_CRASH", "boom");
  ASSERT_EQ(g_u32PushCnt, 6u);
  pstDoc = dm_json_read(g_astPush[5].acPayload, strlen(g_astPush[5].acPayload), 16384u, &iErr);
  ASSERT_TRUE(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  ASSERT_STR_EQ(dm_json_str(pstR, "/event", ""), "turn_snapshot");
  ASSERT_STR_EQ(dm_json_str(pstR, "/reason", ""), "terminal");
  ASSERT_STR_EQ(dm_json_str(pstR, "/phase", ""), "error");
  ASSERT_STR_EQ(dm_json_str(pstR, "/abort_reason", ""), "exec_crash");
  ASSERT_EQ(dm_json_bool(pstR, "/can_continue", DM_FALSE), DM_TRUE);
  ASSERT_EQ(dm_json_int(pstR, "/terminal_msg_id", 0), 501);
  dm_json_doc_free(pstDoc);

  bf_acp__emit_terminal_ev(100, 10, 500, 501, 9, "cancelled", 1600, "USER_STOP", "stopped");
  ASSERT_EQ(g_u32PushCnt, 7u);
  pstDoc = dm_json_read(g_astPush[6].acPayload, strlen(g_astPush[6].acPayload), 16384u, &iErr);
  ASSERT_TRUE(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  ASSERT_STR_EQ(dm_json_str(pstR, "/phase", ""), "cancelled");
  ASSERT_STR_EQ(dm_json_str(pstR, "/abort_reason", ""), "user_stop");
  ASSERT_EQ(dm_json_bool(pstR, "/can_continue", DM_TRUE), DM_FALSE);
  dm_json_doc_free(pstDoc);

  /* 6. 5929 chat.stream.resume snapshot parity (FE Q7 + full telemetry + step_kind) */
  ASSERT_EQ(bf_acp_active_stream_snapshot(100, 10, &pcSnap, &uSnapLen, NULL), DM_OK);
  ASSERT_TRUE((NULL != pcSnap) && (uSnapLen > 0u));
  pstDoc = dm_json_read(pcSnap, uSnapLen, 65536u, &iErr);
  ASSERT_TRUE(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  ASSERT_STR_EQ(dm_json_str(pstR, "/event", ""), "turn_snapshot");
  ASSERT_STR_EQ(dm_json_str(pstR, "/reason", ""), "resume");
  ASSERT_EQ(dm_json_bool(pstR, "/active", DM_FALSE), DM_TRUE);
  ASSERT_STR_EQ(dm_json_str(pstR, "/reply_text", ""), "Final reply");
  ASSERT_STR_EQ(dm_json_str(pstR, "/thinking_text", ""), "Reasoning step 1");
  ASSERT_TRUE(dm_json_u64(pstR, "/block_seq", 0u) >= 3u);
  ASSERT_TRUE(NULL != dm_json_obj_get(pstR, "plan"));
  ASSERT_STR_EQ(dm_json_str(pstR, "/abort_reason", "x"), "");
  ASSERT_EQ(dm_json_bool(pstR, "/can_continue", DM_TRUE), DM_FALSE);
  ASSERT_STR_EQ(dm_json_str(pstR, "/blocks/0/step_kind", ""), "thinking");
  ASSERT_STR_EQ(dm_json_str(pstR, "/blocks/1/step_kind", ""), "mcp");
  ASSERT_STR_EQ(dm_json_str(pstR, "/blocks/1/mcp_server", ""), "windows-mcp");
  ASSERT_STR_EQ(dm_json_str(pstR, "/blocks/2/step_kind", ""), "image");
  ASSERT_STR_EQ(dm_json_str(pstR, "/blocks/2/image_path", ""), "/work/shot.png");
  ASSERT_STR_EQ(dm_json_str(pstR, "/blocks/3/step_kind", ""), "text");
  ASSERT_EQ(dm_json_int(pstR, "/telemetry/ttft_ms", 0), 150);
  ASSERT_EQ(dm_json_u64(pstR, "/telemetry/prompt_tokens", 0u), 1800u);
  ASSERT_EQ(dm_json_u64(pstR, "/telemetry/completion_tokens", 0u), 700u);
  ASSERT_EQ(dm_json_u64(pstR, "/telemetry/total_tokens", 0u), 2500u);
  ASSERT_EQ(dm_json_u64(pstR, "/telemetry/context_window", 0u), 100000u);
  ASSERT_TRUE(dm_json_double(pstR, "/telemetry/context_pct", 0.0) > 2.0);
  ASSERT_TRUE(dm_json_double(pstR, "/telemetry/output_tps", 0.0) > 40.0);
  dm_json_doc_free(pstDoc);
  dm_free_tag(pcSnap);

  ASSERT_EQ(g_u32LegacyHits, 0u);

  /* Free runner dynamic buffers */
  bf_acp__stream_state_on_runner_clear(pstRun);
  if (NULL != pstRun->pcReplyBuf)
  {
    dm_free_tag(pstRun->pcReplyBuf);
    pstRun->pcReplyBuf = NULL;
  }
  memset(pstRun, 0, sizeof(*pstRun));
  memset(pstSlot, 0, sizeof(*pstSlot));
  return 0;
}

static int tc_remote_ingest_and_rturn_watchdog(void)
{
  bf_chat_dispatch_out_st stDisp;

  /* 1. Canonical bf_acp_on_remote_stream_ev ingestion (text, thinking, tool_start, snapshot) */
  {
    const char *pcD1 = "{\"event\":\"turn_delta\",\"delta_kind\":\"text\",\"text\":\"hi\"}";
    const char *pcD2 = "{\"event\":\"turn_delta\",\"delta_kind\":\"thinking\",\"text\":\"hmm\"}";
    const char *pcD3 =
        "{\"event\":\"turn_delta\",\"delta_kind\":\"tool_start\",\"tool_name\":\"git status\"}";
    const char *pcS1 =
        "{\"event\":\"turn_snapshot\",\"reason\":\"resume\",\"reply_text\":\"hi all\"}";
    bf_acp_on_remote_stream_ev(901, 100, 10, "turn_delta", pcD1, strlen(pcD1), NULL);
    bf_acp_on_remote_stream_ev(901, 100, 10, "turn_delta", pcD2, strlen(pcD2), NULL);
    bf_acp_on_remote_stream_ev(901, 100, 10, "turn_delta", pcD3, strlen(pcD3), NULL);
    bf_acp_on_remote_stream_ev(901, 100, 10, "turn_snapshot", pcS1, strlen(pcS1), NULL);
    bf_acp_on_remote_stream_ev(901, 100, 10, NULL, NULL, 0u, NULL);
  }

  /* 2. Remote-turn liveness watchdog: silent heartbeat MUST NOT reset; turn_delta & phase MUST
   * reset */
  ASSERT_EQ(
      exec_sql_sync(
          "INSERT OR REPLACE INTO chat_proj(id,proj_uid,name,created_ms,updated_ms) "
          "VALUES(1,'prj_869','P869',1,1);"
          "INSERT OR REPLACE INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,created_ms,"
          "updated_ms) VALUES(10,'bot_10',1,'Bot10','dev_remote',1,1);"
          "INSERT OR REPLACE INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) "
          "VALUES(100,'conv_100',1,'dm_human','H10',1,1);"
          "INSERT OR REPLACE INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,"
          "finished_ms) VALUES(701,'tu_701',1,100,10,'streaming',1,0),"
          "(702,'tu_702',1,100,10,'streaming',1,0);"),
      DM_OK);
  bf_cluster_rturn_set_watchdog_cfg(130u, 30u);
  memset(&stDisp, 0, sizeof(stDisp));
  stDisp.i64TurnID = 701;
  stDisp.i64ConvID = 100;
  stDisp.i64BotID = 10;
  bf_str_copy(stDisp.acTurnUID, sizeof(stDisp.acTurnUID), "tu_701");
  bf_str_copy(stDisp.acExecDeviceID, sizeof(stDisp.acExecDeviceID), "dev_remote");
  stDisp.pcMergedPrompt = "work";
  ASSERT_EQ(bf_cluster_rturn_dispatch(&stDisp, NULL), DM_TRUE);
  pump_ms(30u);
  bf_cluster_rturn_note_stream_activity(
      701, "turn_snapshot",
      "{\"event\":\"turn_snapshot\",\"reason\":\"heartbeat\",\"working_silent\":true}");
  dm_sleep(145u);
  pump_ms(60u);
  ASSERT_EQ(bf_cluster_rturn_has_active(), DM_FALSE);

  stDisp.i64TurnID = 702;
  bf_str_copy(stDisp.acTurnUID, sizeof(stDisp.acTurnUID), "tu_702");
  ASSERT_EQ(bf_cluster_rturn_dispatch(&stDisp, NULL), DM_TRUE);
  pump_ms(40u);
  bf_cluster_rturn_note_stream_activity(
      702, "turn_delta", "{\"event\":\"turn_delta\",\"delta_kind\":\"text\",\"text\":\"ok\"}");
  pump_ms(60u);
  bf_cluster_rturn_note_stream_activity(702, "turn_snapshot",
                                        "{\"event\":\"turn_snapshot\",\"reason\":\"phase\","
                                        "\"phase\":\"streaming\",\"working_silent\":false}");
  pump_ms(60u);
  ASSERT_EQ(bf_cluster_rturn_has_active(), DM_TRUE);
  bf_cluster_rturn_on_reconciled(702);
  bf_cluster_rturn_set_watchdog_cfg(0u, 0u);
  return 0;
}

int main(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[576];
  bf_biz_workspace_hooks_st stWs = {
      .pcLocalDeviceID = "local", .pcLocalOs = dm_os_platform_tag(), .pcBackupDir = acDir};
  bf_biz_chat_hooks_st stChatHooks = {.pcLocalDeviceID = "local", .u32QueueMaxPerConv = 16u};
  bf_svc_push_hooks_st stPushHooks;
  bf_biz_cluster_opt_st stClOpt;
  size_t uLeaked = 0u;
  int iRc = 0;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  ASSERT_EQ(bf_test_db_fixture_make_dir("bf869_stream", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/stream.db", acDir);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = spy_push_send;
  ASSERT_EQ(bf_svc_push_init(&stPushHooks), DM_OK);
  ASSERT_EQ(bf_svc_push_sub_add_local_only(1u, 0xFFFFFFFFu), DM_OK);
  ASSERT_EQ(
      bf_svc_sync_init(&(bf_svc_sync_opt_st){.pcLocalDeviceID = "local", .u32DebounceMs = 50u}),
      DM_OK);
  ASSERT_EQ(bf_biz_workspace_init(&stWs), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "local";
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  ASSERT_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);
  ASSERT_EQ(bf_svc_sync_transport_start(0u, NULL), DM_OK);
  ASSERT_EQ(sync_peer_register("dev_remote", NULL, DM_TRUE, spy_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev_remote", DM_TRUE);

  if (0 == iRc)
    iRc = tc_stream_delta_snapshot_and_5929();
  if (0 == iRc)
    iRc = tc_remote_ingest_and_rturn_watchdog();

  bf_biz_cluster_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_transport_stop();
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
    (void)fprintf(stderr, "[FAIL] test_bf869_stream_snapshot rc=%d\n", iRc);
    return 1;
  }
  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
    (void)fprintf(stderr, "[FAIL] leaked_bytes=%zu\n", uLeaked);
    return 1;
  }
  (void)printf("[ALL PASS] test_bf869_stream_snapshot (leaked_bytes=0)\n");
  return 0;
}
