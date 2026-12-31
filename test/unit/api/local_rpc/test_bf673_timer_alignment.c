/**
 ******************************************************************************
 * @file    test_bf673_timer_alignment.c
 * @brief   BF-673 (#37898) 跨设备计时对齐单元测试（TC-BF673-01..04）：
 *          - TC-BF673-01: bf_acp__stream_append_runner_uids（5929 快照与流事件）及
 *            bf_acp__fmt_phase_json（acp.phase 带/不带 phase_label）均输出同源
 *            turn_started_ms + server_now_ms（server_now_ms >= turn_started_ms > 0）；
 *          - TC-BF673-02: 5929 多分支与 chat.snapshot 均含顶层 server_now_ms，
 *            且跨机远端流项保留执行机原始 (turn_started_ms, server_now_ms) 不覆写；
 *          - TC-BF673-03: bf_acp__presence_set (STARTING/THINKING/STREAMING/TOOL_CALLING)
 *            透传权威 turn_started_ms，IDLE/ERROR 自动清零；
 *          - TC-BF673-04: bf__pp_rx_presence 模拟 +66,000ms 与 -60,000ms NTP 偏斜，
 *            换算后 local_now - i64TurnStartedMs 误差 <= 1000ms，老对端降级为 0，0B 泄漏。
 ******************************************************************************
 */

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/frame.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void bf_svc_push_set_mono_ms(dm_in uint64 u64NowMonoMs);
extern int bf_svc_push_sub_add(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32TopicMask);

#define T673_CHECK(cond)                                                                           \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct t673_push_cap
{
  uint32 u32Count;
  uint16 u16LastTopic;
  char acLastJson[4096];
} t673_push_cap_st;

static t673_push_cap_st g_stPushCap;

static int t673__push_send_cb(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                              dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  size_t uCopy = 0u;
  (void)u64ConnID;
  (void)pvUser;
  g_stPushCap.u32Count++;
  g_stPushCap.u16LastTopic = u16TopicID;
  uCopy = ((size_t)u32Len < (sizeof(g_stPushCap.acLastJson) - 1u))
              ? (size_t)u32Len
              : (sizeof(g_stPushCap.acLastJson) - 1u);
  if ((NULL != pvJson) && (uCopy > 0u))
  {
    memcpy(g_stPushCap.acLastJson, pvJson, uCopy);
  }
  g_stPushCap.acLastJson[uCopy] = '\0';
  return DM_OK;
}

typedef struct t673_rpc_cap
{
  bool_t bDone;
  int iRc;
  char acJson[8192];
} t673_rpc_cap_st;

static void t673__rpc_done_cb(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                              dm_io void *pvUser)
{
  t673_rpc_cap_st *pstC = (t673_rpc_cap_st *)pvUser;
  size_t uCopy = 0u;
  if (NULL == pstC)
  {
    return;
  }
  pstC->bDone = DM_TRUE;
  pstC->iRc = iRc;
  uCopy = (uRespLen < (sizeof(pstC->acJson) - 1u)) ? uRespLen : (sizeof(pstC->acJson) - 1u);
  if ((NULL != pcRespJson) && (uCopy > 0u))
  {
    memcpy(pstC->acJson, pcRespJson, uCopy);
  }
  pstC->acJson[uCopy] = '\0';
}

static void t673__drain_loop(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < 32u; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static int t673__parse_i64(dm_in const char *pcJson, dm_in const char *pcPtr, dm_out int64 *pi64Out)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 65536u, &iErr);
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  *pi64Out = dm_json_int(dm_json_doc_root(pstDoc), pcPtr, -1);
  dm_json_doc_free(pstDoc);
  return DM_OK;
}

/* TC-BF673-01: stream snapshot + acp.phase (with & without label) emit turn_started_ms &
 * server_now_ms */
static int test_tc_bf673_01_stream_and_phase(void)
{
  bf_acp_turn_runner_st *pstRun = &g_astAcpRunners[0];
  int64 i64Start = bf_now_utc_ms() - 4500LL;
  int64 i64TurnStart = 0;
  int64 i64SrvNow = 0;
  char *pcSnap = NULL;
  size_t uSnapLen = 0u;

  memset(g_astAcpRunners, 0, sizeof(g_astAcpRunners));
  g_stAcpMgr.bInited = DM_TRUE;
  pstRun->bUsed = DM_TRUE;
  pstRun->i64ConvID = 701;
  pstRun->i64BotID = 801;
  pstRun->i64TurnID = 901;
  pstRun->i64StreamingMsgID = 1001;
  pstRun->i64StreamingConvSeq = 5;
  pstRun->i64StartedAtMs = i64Start;
  bf_str_copy(pstRun->acTurnUID, sizeof(pstRun->acTurnUID), "trn_bf673_01");
  bf_str_copy(pstRun->acBotUID, sizeof(pstRun->acBotUID), "bot_bf673_01");
  bf_str_copy(pstRun->acConvUID, sizeof(pstRun->acConvUID), "cnv_bf673_01");
  bf_acp__stream_state_on_runner_start(pstRun);

  /* 1a. acp.phase without phase_label */
  memset(&g_stPushCap, 0, sizeof(g_stPushCap));
  bf_acp__runner_emit_phase(pstRun, "thinking");
  T673_CHECK(g_stPushCap.u32Count >= 1u);
  T673_CHECK(DM_OK == t673__parse_i64(g_stPushCap.acLastJson, "/turn_started_ms", &i64TurnStart));
  T673_CHECK(DM_OK == t673__parse_i64(g_stPushCap.acLastJson, "/server_now_ms", &i64SrvNow));
  T673_CHECK(i64TurnStart == i64Start);
  T673_CHECK(i64SrvNow >= i64TurnStart);

  /* 1b. acp.phase with phase_label */
  memset(&g_stPushCap, 0, sizeof(g_stPushCap));
  bf_acp__runner_emit_phase_labeled(pstRun, "working_silent", "running tests");
  T673_CHECK(g_stPushCap.u32Count >= 1u);
  T673_CHECK(NULL != strstr(g_stPushCap.acLastJson, "\"phase_label\":\"running tests\""));
  T673_CHECK(DM_OK == t673__parse_i64(g_stPushCap.acLastJson, "/turn_started_ms", &i64TurnStart));
  T673_CHECK(DM_OK == t673__parse_i64(g_stPushCap.acLastJson, "/server_now_ms", &i64SrvNow));
  T673_CHECK(i64TurnStart == i64Start);
  T673_CHECK(i64SrvNow >= i64TurnStart);

  /* 1c. 5929 snapshot via bf_acp__stream_append_runner_uids */
  T673_CHECK(DM_OK == bf_acp_active_stream_snapshot(701, 0, &pcSnap, &uSnapLen, NULL));
  T673_CHECK((NULL != pcSnap) && (uSnapLen > 0u));
  T673_CHECK(DM_OK == t673__parse_i64(pcSnap, "/turn_started_ms", &i64TurnStart));
  T673_CHECK(DM_OK == t673__parse_i64(pcSnap, "/server_now_ms", &i64SrvNow));
  T673_CHECK(i64TurnStart == i64Start);
  T673_CHECK(i64SrvNow >= i64TurnStart);
  dm_free_tag(pcSnap);

  bf_acp__stream_state_on_runner_clear(pstRun);
  memset(g_astAcpRunners, 0, sizeof(g_astAcpRunners));
  g_stAcpMgr.bInited = DM_FALSE;
  printf("[PASS] TC-BF673-01 stream & acp.phase turn_started_ms + server_now_ms\n");
  return 0;
}

/* TC-BF673-02: 5929 branches + chat.snapshot top-level server_now_ms + remote stream clock
 * preservation */
static int test_tc_bf673_02_5929_and_snapshot(void)
{
  bf_acp_turn_runner_st *pstRun = &g_astAcpRunners[0];
  t673_rpc_cap_st stCap;
  int64 i64Start = bf_now_utc_ms() - 3000LL;
  int64 i64SrvNow = 0;
  int64 i64TurnStart = 0;

  /* 2a. 5929 unknown conv_uid branch */
  memset(&stCap, 0, sizeof(stCap));
  {
    const char *pcReq = "{\"conv_uid\":\"cnv_nonexistent_673\"}";
    T673_CHECK(DM_OK == bf__rpc_dispatch_chat_stream(DM_ROLE_UI, 0u, BF_RPC_CHAT_STREAM_RESUME,
                                                     pcReq, strlen(pcReq), t673__rpc_done_cb,
                                                     &stCap));
  }
  T673_CHECK(DM_TRUE == stCap.bDone);
  T673_CHECK(DM_OK == t673__parse_i64(stCap.acJson, "/server_now_ms", &i64SrvNow));
  T673_CHECK(i64SrvNow > 0);

  /* 2b. 5929 single conv miss branch */
  memset(&stCap, 0, sizeof(stCap));
  {
    const char *pcReq = "{\"conv_id\":79999}";
    T673_CHECK(DM_OK == bf__rpc_dispatch_chat_stream(DM_ROLE_UI, 0u, BF_RPC_CHAT_STREAM_RESUME,
                                                     pcReq, strlen(pcReq), t673__rpc_done_cb,
                                                     &stCap));
  }
  T673_CHECK(DM_TRUE == stCap.bDone);
  T673_CHECK(DM_OK == t673__parse_i64(stCap.acJson, "/server_now_ms", &i64SrvNow));
  T673_CHECK(i64SrvNow > 0);

  /* 2c. 5929 global empty active_streams branch */
  memset(&stCap, 0, sizeof(stCap));
  T673_CHECK(DM_OK == bf__rpc_dispatch_chat_stream(DM_ROLE_UI, 0u, BF_RPC_CHAT_STREAM_RESUME, "{}",
                                                   2u, t673__rpc_done_cb, &stCap));
  T673_CHECK(DM_TRUE == stCap.bDone);
  T673_CHECK(DM_OK == t673__parse_i64(stCap.acJson, "/server_now_ms", &i64SrvNow));
  T673_CHECK(i64SrvNow > 0);

  /* 2d. 5929 single conv hit branch + global hit branch */
  memset(g_astAcpRunners, 0, sizeof(g_astAcpRunners));
  g_stAcpMgr.bInited = DM_TRUE;
  pstRun->bUsed = DM_TRUE;
  pstRun->i64ConvID = 702;
  pstRun->i64BotID = 802;
  pstRun->i64TurnID = 902;
  pstRun->i64StartedAtMs = i64Start;
  bf_str_copy(pstRun->acTurnUID, sizeof(pstRun->acTurnUID), "trn_bf673_02");
  bf_str_copy(pstRun->acBotUID, sizeof(pstRun->acBotUID), "bot_bf673_02");
  bf_str_copy(pstRun->acConvUID, sizeof(pstRun->acConvUID), "cnv_bf673_02");
  bf_acp__stream_state_on_runner_start(pstRun);
  g_stLocalRpc.stOpt.pfGetActiveStream = bf_acp_active_stream_snapshot;

  memset(&stCap, 0, sizeof(stCap));
  {
    const char *pcReq = "{\"conv_id\":702}";
    T673_CHECK(DM_OK == bf__rpc_dispatch_chat_stream(DM_ROLE_UI, 0u, BF_RPC_CHAT_STREAM_RESUME,
                                                     pcReq, strlen(pcReq), t673__rpc_done_cb,
                                                     &stCap));
  }
  T673_CHECK(DM_TRUE == stCap.bDone);
  T673_CHECK(DM_OK == t673__parse_i64(stCap.acJson, "/server_now_ms", &i64SrvNow));
  T673_CHECK(i64SrvNow > 0);
  T673_CHECK(DM_OK ==
             t673__parse_i64(stCap.acJson, "/active_stream/turn_started_ms", &i64TurnStart));
  T673_CHECK(i64TurnStart == i64Start);

  memset(&stCap, 0, sizeof(stCap));
  T673_CHECK(DM_OK == bf__rpc_dispatch_chat_stream(DM_ROLE_UI, 0u, BF_RPC_CHAT_STREAM_RESUME, "{}",
                                                   2u, t673__rpc_done_cb, &stCap));
  T673_CHECK(DM_TRUE == stCap.bDone);
  T673_CHECK(DM_OK == t673__parse_i64(stCap.acJson, "/server_now_ms", &i64SrvNow));
  T673_CHECK(i64SrvNow > 0);

  bf_acp__stream_state_on_runner_clear(pstRun);
  memset(g_astAcpRunners, 0, sizeof(g_astAcpRunners));
  g_stAcpMgr.bInited = DM_FALSE;
  g_stLocalRpc.stOpt.pfGetActiveStream = NULL;

  /* 2e. chat.snapshot top-level server_now_ms & active presence turn_started_ms */
  {
    bf_push_presence_set_st stSet;
    dm_json_doc_t *pstReqDoc = NULL;
    int iErr = DM_OK;
    uint32 u32I = 0u;

    memset(&stSet, 0, sizeof(stSet));
    stSet.i64BotID = 802;
    stSet.eState = BF_BOT_ST_STARTING;
    stSet.i64ActiveTurnID = 902;
    stSet.i64ActiveConvID = 702;
    stSet.pcBotUID = "bot_bf673_02";
    stSet.i64TurnStartedMs = i64Start;
    T673_CHECK(DM_OK == push_presence_set(&stSet));

    pstReqDoc = dm_json_read("{}", 2u, 1024u, &iErr);
    T673_CHECK(NULL != pstReqDoc);
    memset(&stCap, 0, sizeof(stCap));
    T673_CHECK(DM_OK == bf__rpc_dispatch_chat_snapshot(dm_json_doc_root(pstReqDoc),
                                                       t673__rpc_done_cb, &stCap));
    dm_json_doc_free(pstReqDoc);
    for (u32I = 0u; (u32I < 200u) && (DM_FALSE == stCap.bDone); u32I++)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    T673_CHECK(DM_TRUE == stCap.bDone);
    T673_CHECK(DM_OK == t673__parse_i64(stCap.acJson, "/server_now_ms", &i64SrvNow));
    T673_CHECK(i64SrvNow > 0);
    T673_CHECK(NULL != strstr(stCap.acJson, "\"turn_started_ms\":"));

    stSet.eState = BF_BOT_ST_IDLE;
    stSet.i64TurnStartedMs = 0;
    T673_CHECK(DM_OK == push_presence_set(&stSet));
  }

  printf("[PASS] TC-BF673-02 5929 branches + chat.snapshot server_now_ms & turn_started_ms\n");
  return 0;
}

/* TC-BF673-03: bf_acp__presence_set propagates turn_started_ms and zeroes on IDLE/ERROR */
static int test_tc_bf673_03_presence_transitions(void)
{
  bf_acp_turn_runner_st *pstRun = &g_astAcpRunners[0];
  bf_push_presence_st stCur;
  int64 i64AuthStart = bf_now_utc_ms() - 7200LL;
  int64 i64JsonStart = 0;
  int64 i64JsonNow = 0;

  memset(g_astAcpRunners, 0, sizeof(g_astAcpRunners));
  g_stAcpMgr.bInited = DM_TRUE;
  pstRun->bUsed = DM_TRUE;
  pstRun->i64ConvID = 703;
  pstRun->i64BotID = 803;
  pstRun->i64TurnID = 903;
  pstRun->i64StartedAtMs = i64AuthStart;
  bf_str_copy(pstRun->acTurnUID, sizeof(pstRun->acTurnUID), "trn_bf673_03");
  bf_str_copy(pstRun->acBotUID, sizeof(pstRun->acBotUID), "bot_bf673_03");
  bf_str_copy(pstRun->acConvUID, sizeof(pstRun->acConvUID), "cnv_bf673_03");

  /* STARTING -> THINKING -> STREAMING -> TOOL_CALLING */
  bf_acp__presence_set(803, 703, 903, "dev_local", (uint32)BF_BOT_ST_THINKING);
  memset(&stCur, 0, sizeof(stCur));
  T673_CHECK(DM_OK == push_presence_get(803, &stCur));
  T673_CHECK(stCur.eState == BF_BOT_ST_THINKING);
  T673_CHECK(stCur.i64TurnStartedMs == i64AuthStart);
  T673_CHECK(DM_OK == t673__parse_i64(g_stPushCap.acLastJson, "/turn_started_ms", &i64JsonStart));
  T673_CHECK(DM_OK == t673__parse_i64(g_stPushCap.acLastJson, "/server_now_ms", &i64JsonNow));
  T673_CHECK(i64JsonStart == i64AuthStart);
  T673_CHECK(i64JsonNow >= i64AuthStart);

  bf_acp__presence_set(803, 703, 903, "dev_local", (uint32)BF_BOT_ST_STREAMING);
  T673_CHECK(DM_OK == push_presence_get(803, &stCur));
  T673_CHECK(stCur.i64TurnStartedMs == i64AuthStart);

  bf_acp__presence_set(803, 703, 903, "dev_local", (uint32)BF_BOT_ST_TOOL_CALLING);
  T673_CHECK(DM_OK == push_presence_get(803, &stCur));
  T673_CHECK(stCur.i64TurnStartedMs == i64AuthStart);

  /* IDLE zeroes turn_started_ms */
  bf_acp__presence_set(803, 703, 903, "", (uint32)BF_BOT_ST_IDLE);
  T673_CHECK(DM_OK == push_presence_get(803, &stCur));
  T673_CHECK(stCur.eState == BF_BOT_ST_IDLE);
  T673_CHECK(stCur.i64TurnStartedMs == 0);
  T673_CHECK(NULL == strstr(g_stPushCap.acLastJson, "\"turn_started_ms\""));
  T673_CHECK(DM_OK == t673__parse_i64(g_stPushCap.acLastJson, "/server_now_ms", &i64JsonNow));
  T673_CHECK(i64JsonNow > 0);

  /* New turn -> ERROR zeroes turn_started_ms */
  pstRun->i64TurnID = 904;
  bf_acp__presence_set(803, 703, 904, "dev_local", (uint32)BF_BOT_ST_STARTING);
  T673_CHECK(DM_OK == push_presence_get(803, &stCur));
  T673_CHECK(stCur.i64TurnStartedMs == i64AuthStart);

  bf_acp__presence_set(803, 703, 904, "", (uint32)BF_BOT_ST_ERROR);
  T673_CHECK(DM_OK == push_presence_get(803, &stCur));
  T673_CHECK(stCur.eState == BF_BOT_ST_ERROR);
  T673_CHECK(stCur.i64TurnStartedMs == 0);

  bf_acp__presence_set(803, 703, 904, "", (uint32)BF_BOT_ST_IDLE);
  memset(g_astAcpRunners, 0, sizeof(g_astAcpRunners));
  printf("[PASS] TC-BF673-03 presence transitions propagate & zero turn_started_ms\n");
  return 0;
}

/* TC-BF673-04: bf__pp_rx_presence converts +66s and -60s cross-host NTP skew into local clock */
static int test_tc_bf673_04_cross_host_skew(void)
{
  bf_push_presence_st stCur;
  char acPayload[512];
  int64 i64LocalNow = 0;
  int64 i64RemoteNow = 0;
  int64 i64RemoteStart = 0;
  int64 i64Elapsed = 0;
  int64 i64Diff = 0;

  /* Register bot_uid -> local bot_id=804 in chat UID cache */
  memset(&g_stBfChatMgr.astBotUidCache[0], 0, sizeof(g_stBfChatMgr.astBotUidCache[0]));
  g_stBfChatMgr.astBotUidCache[0].bUsed = DM_TRUE;
  g_stBfChatMgr.astBotUidCache[0].i64BotID = 804;
  bf_str_copy(g_stBfChatMgr.astBotUidCache[0].acBotUID,
              sizeof(g_stBfChatMgr.astBotUidCache[0].acBotUID), "bot_bf673_skew");

  /* 4a. Remote host +66,000ms ahead (linux-host-01), true elapsed = 12,000ms */
  i64LocalNow = bf_now_utc_ms();
  i64RemoteNow = i64LocalNow + 66000LL;
  i64RemoteStart = i64RemoteNow - 12000LL;
  (void)snprintf(acPayload, sizeof(acPayload),
                 "{\"bot_uid\":\"bot_bf673_skew\",\"state\":5,\"state_name\":\"STREAMING\","
                 "\"boot_epoch\":10,\"presence_seq\":1,\"turn_uid\":\"trn_skew_1\","
                 "\"exec_device_id\":\"peer_linux-host-01\",\"turn_started_ms\":%lld,"
                 "\"server_now_ms\":%lld}",
                 (long long)i64RemoteStart, (long long)i64RemoteNow);
  bf__rpc_peer_push_on_remote_rx("peer_linux-host-01", (uint16)BF_TOPIC_BOT, acPayload,
                                 (uint32)strlen(acPayload));
  memset(&stCur, 0, sizeof(stCur));
  T673_CHECK(DM_OK == push_presence_get(804, &stCur));
  T673_CHECK(stCur.i64TurnStartedMs > 0);
  i64Elapsed = bf_now_utc_ms() - stCur.i64TurnStartedMs;
  i64Diff = (i64Elapsed >= 12000LL) ? (i64Elapsed - 12000LL) : (12000LL - i64Elapsed);
  T673_CHECK(i64Diff <= 1000LL);

  /* 4b. Remote host -60,000ms behind, true elapsed = 8,000ms */
  i64LocalNow = bf_now_utc_ms();
  i64RemoteNow = i64LocalNow - 60000LL;
  i64RemoteStart = i64RemoteNow - 8000LL;
  (void)snprintf(acPayload, sizeof(acPayload),
                 "{\"bot_uid\":\"bot_bf673_skew\",\"state\":5,\"state_name\":\"STREAMING\","
                 "\"boot_epoch\":10,\"presence_seq\":2,\"turn_uid\":\"trn_skew_1\","
                 "\"exec_device_id\":\"peer_slow\",\"turn_started_ms\":%lld,"
                 "\"server_now_ms\":%lld}",
                 (long long)i64RemoteStart, (long long)i64RemoteNow);
  bf__rpc_peer_push_on_remote_rx("peer_slow", (uint16)BF_TOPIC_BOT, acPayload,
                                 (uint32)strlen(acPayload));
  memset(&stCur, 0, sizeof(stCur));
  T673_CHECK(DM_OK == push_presence_get(804, &stCur));
  T673_CHECK(stCur.i64TurnStartedMs > 0);
  i64Elapsed = bf_now_utc_ms() - stCur.i64TurnStartedMs;
  i64Diff = (i64Elapsed >= 8000LL) ? (i64Elapsed - 8000LL) : (8000LL - i64Elapsed);
  T673_CHECK(i64Diff <= 1000LL);

  /* 4c. Legacy peer without server_now_ms degrades gracefully to 0 after IDLE reset */
  (void)snprintf(acPayload, sizeof(acPayload),
                 "{\"bot_uid\":\"bot_bf673_skew\",\"state\":0,\"state_name\":\"IDLE\","
                 "\"boot_epoch\":10,\"presence_seq\":3,\"exec_device_id\":\"peer_legacy\"}");
  bf__rpc_peer_push_on_remote_rx("peer_legacy", (uint16)BF_TOPIC_BOT, acPayload,
                                 (uint32)strlen(acPayload));
  (void)snprintf(acPayload, sizeof(acPayload),
                 "{\"bot_uid\":\"bot_bf673_skew\",\"state\":5,\"state_name\":\"STREAMING\","
                 "\"boot_epoch\":10,\"presence_seq\":4,\"turn_uid\":\"trn_skew_2\","
                 "\"exec_device_id\":\"peer_legacy\",\"turn_started_ms\":1700000000000}");
  bf__rpc_peer_push_on_remote_rx("peer_legacy", (uint16)BF_TOPIC_BOT, acPayload,
                                 (uint32)strlen(acPayload));
  memset(&stCur, 0, sizeof(stCur));
  T673_CHECK(DM_OK == push_presence_get(804, &stCur));
  T673_CHECK(stCur.i64TurnStartedMs == 0);

  memset(&g_stBfChatMgr.astBotUidCache[0], 0, sizeof(g_stBfChatMgr.astBotUidCache[0]));
  printf("[PASS] TC-BF673-04 cross-host +66s/-60s NTP skew conversion & legacy fallback\n");
  return 0;
}

static char g_acMock5929Resp[2048];

static uint32 t673__get_u32_be(dm_in const uint8 *pu8P)
{
  return ((uint32)pu8P[0] << 24u) | ((uint32)pu8P[1] << 16u) | ((uint32)pu8P[2] << 8u) |
         (uint32)pu8P[3];
}

static void t673__put_u32_be(dm_out uint8 *pu8P, dm_in uint32 u32V)
{
  pu8P[0] = (uint8)((u32V >> 24u) & 0xFFu);
  pu8P[1] = (uint8)((u32V >> 16u) & 0xFFu);
  pu8P[2] = (uint8)((u32V >> 8u) & 0xFFu);
  pu8P[3] = (uint8)(u32V & 0xFFu);
}

static int t673__mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                              dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32PayLen = 0u;
  (void)pvUser;

  if (u32Len < DM_FRAME_HEAD)
  {
    return DM_OK;
  }
  memset(&stHead, 0, sizeof(stHead));
  if (DM_OK != dm_frame_get(pu8Frame, &stHead))
  {
    return DM_OK;
  }
  pu8Pay = pu8Frame + DM_FRAME_HEAD;
  u32PayLen = stHead.u32Len;
  if ((DM_FRAME_HEAD + u32PayLen) > u32Len)
  {
    return DM_OK;
  }
  if ((BF_CHAN_ID_RPC == u8ChanID) && (BF_SYNC_RPC_OP_REQ == stHead.u.stNotify.u16TopicID) &&
      (u32PayLen >= 10u))
  {
    uint32 u32ReqID = t673__get_u32_be(pu8Pay);
    const char *pcSrc = pcPeerID;
    const char *pcDst = "dev_local_673";
    size_t uSL = strlen(pcSrc);
    size_t uDL = strlen(pcDst);
    size_t uRL = strlen(g_acMock5929Resp);
    uint8 au8Resp[2560];
    if ((10u + uSL + uDL + uRL) <= sizeof(au8Resp))
    {
      t673__put_u32_be(au8Resp, u32ReqID);
      t673__put_u32_be(au8Resp + 4u, (uint32)DM_OK);
      au8Resp[8] = (uint8)uSL;
      au8Resp[9] = (uint8)uDL;
      memcpy(au8Resp + 10u, pcSrc, uSL);
      memcpy(au8Resp + 10u + uSL, pcDst, uDL);
      memcpy(au8Resp + 10u + uSL + uDL, g_acMock5929Resp, uRL);
      sync__rpc_on_frame(pcPeerID, BF_SYNC_RPC_OP_RESP, 0u, au8Resp,
                         (uint32)(10u + uSL + uDL + uRL));
    }
  }
  return DM_OK;
}

static int t673__check_rebased_5929(dm_in const char *pcJson, dm_in const char *pcItemPrefix,
                                    dm_in int64 i64TrueElapsedMs)
{
  char acPtr[96];
  int64 i64TopNow = 0;
  int64 i64ItemNow = 0;
  int64 i64TurnStart = 0;
  int64 i64StartedAt = 0;
  int64 i64ConvID = 0;
  int64 i64BotID = 0;
  int64 i64MsgID = -1;
  int64 i64CalcElapsed = 0;
  int64 i64Err = 0;

  T673_CHECK(DM_OK == t673__parse_i64(pcJson, "/server_now_ms", &i64TopNow));
  (void)snprintf(acPtr, sizeof(acPtr), "%s/server_now_ms", pcItemPrefix);
  T673_CHECK(DM_OK == t673__parse_i64(pcJson, acPtr, &i64ItemNow));
  (void)snprintf(acPtr, sizeof(acPtr), "%s/turn_started_ms", pcItemPrefix);
  T673_CHECK(DM_OK == t673__parse_i64(pcJson, acPtr, &i64TurnStart));
  (void)snprintf(acPtr, sizeof(acPtr), "%s/started_at_ms", pcItemPrefix);
  T673_CHECK(DM_OK == t673__parse_i64(pcJson, acPtr, &i64StartedAt));
  (void)snprintf(acPtr, sizeof(acPtr), "%s/conv_id", pcItemPrefix);
  T673_CHECK(DM_OK == t673__parse_i64(pcJson, acPtr, &i64ConvID));
  (void)snprintf(acPtr, sizeof(acPtr), "%s/bot_id", pcItemPrefix);
  T673_CHECK(DM_OK == t673__parse_i64(pcJson, acPtr, &i64BotID));
  (void)snprintf(acPtr, sizeof(acPtr), "%s/msg_id", pcItemPrefix);
  T673_CHECK(DM_OK == t673__parse_i64(pcJson, acPtr, &i64MsgID));

  T673_CHECK(i64TopNow > 0);
  T673_CHECK(i64ItemNow == i64TopNow);
  T673_CHECK(i64TurnStart > 0);
  T673_CHECK(i64StartedAt == i64TurnStart);
  T673_CHECK(i64ConvID == 705);
  T673_CHECK(i64BotID == 805);
  T673_CHECK(i64MsgID == 0);
  i64CalcElapsed = i64ItemNow - i64TurnStart;
  i64Err = (i64CalcElapsed >= i64TrueElapsedMs) ? (i64CalcElapsed - i64TrueElapsedMs)
                                                : (i64TrueElapsedMs - i64CalcElapsed);
  T673_CHECK(i64Err < 200LL);
  return 0;
}

/* TC-BF673-05: 5929 remote single & fanout full-field clock domain rebase (+68.6s, -60s, legacy) */
static int test_tc_bf673_05_5929_remote_clock_rebase(void)
{
  bf_push_presence_set_st stPres;
  t673_rpc_cap_st stCap;
  int64 i64LocalNow = 0;
  int64 i64PeerNow = 0;
  int64 i64PeerStart = 0;

  bf_str_copy(g_stLocalRpc.acLocalDeviceID, sizeof(g_stLocalRpc.acLocalDeviceID), "dev_local_673");
  memset(&g_stBfChatMgr.astBotUidCache[0], 0, sizeof(g_stBfChatMgr.astBotUidCache[0]));
  g_stBfChatMgr.astBotUidCache[0].bUsed = DM_TRUE;
  g_stBfChatMgr.astBotUidCache[0].i64BotID = 805;
  bf_str_copy(g_stBfChatMgr.astBotUidCache[0].acBotUID,
              sizeof(g_stBfChatMgr.astBotUidCache[0].acBotUID), "bot_bf673_05");
  memset(&g_stBfChatMgr.astConvUidCache[0], 0, sizeof(g_stBfChatMgr.astConvUidCache[0]));
  g_stBfChatMgr.astConvUidCache[0].bUsed = DM_TRUE;
  g_stBfChatMgr.astConvUidCache[0].i64ConvID = 705;
  bf_str_copy(g_stBfChatMgr.astConvUidCache[0].acConvUID,
              sizeof(g_stBfChatMgr.astConvUidCache[0].acConvUID), "cnv_bf673_05");

  {
    bf_svc_sync_transport_hooks_st stTrH;
    memset(&stTrH, 0, sizeof(stTrH));
    T673_CHECK(DM_OK == bf_svc_sync_transport_start(0u, &stTrH));
  }
  T673_CHECK(DM_OK ==
             sync_peer_register("peer_linux-host-01", NULL, DM_TRUE, t673__mock_peer_tx, NULL));
  sync_peer_set_authed("peer_linux-host-01", DM_TRUE);

  memset(&stPres, 0, sizeof(stPres));
  stPres.i64BotID = 805;
  stPres.i64ActiveConvID = 705;
  stPres.eState = BF_BOT_ST_STREAMING;
  stPres.pcBotUID = "bot_bf673_05";
  stPres.pcActiveTurnUID = "trn_bf673_05";
  stPres.pcExecDeviceID = "peer_linux-host-01";
  T673_CHECK(DM_OK == push_presence_set_remote("peer_linux-host-01", 10u, 1u, &stPres));

  /* 5a. Single-remote +68.6s ahead (item carries peer server_now_ms), true elapsed = 15,000ms */
  i64LocalNow = bf_now_utc_ms();
  i64PeerNow = i64LocalNow + 68600LL;
  i64PeerStart = i64PeerNow - 15000LL;
  (void)snprintf(
      g_acMock5929Resp, sizeof(g_acMock5929Resp),
      "{\"active\":true,\"active_stream\":{\"conv_id\":99,\"bot_id\":88,\"msg_id\":555,"
      "\"conv_uid\":\"cnv_bf673_05\",\"bot_uid\":\"bot_bf673_05\",\"turn_uid\":\"trn_bf673_05\","
      "\"started_at_ms\":%lld,\"turn_started_ms\":%lld,\"server_now_ms\":%lld,\"elapsed_ms\":15000"
      "},\"server_now_ms\":%lld}",
      (long long)i64PeerStart, (long long)i64PeerStart, (long long)i64PeerNow,
      (long long)i64PeerNow);
  memset(&stCap, 0, sizeof(stCap));
  T673_CHECK(DM_OK == bf__rpc_dispatch_chat_stream(DM_ROLE_UI, 0u, BF_RPC_CHAT_STREAM_RESUME,
                                                   "{\"conv_id\":705}", 15u, t673__rpc_done_cb,
                                                   &stCap));
  T673_CHECK(DM_TRUE == stCap.bDone);
  T673_CHECK(0 == t673__check_rebased_5929(stCap.acJson, "/active_stream", 15000LL));

  /* 5b. Single-remote -60.0s behind (item carries peer server_now_ms), true elapsed = 9,000ms */
  i64LocalNow = bf_now_utc_ms();
  i64PeerNow = i64LocalNow - 60000LL;
  i64PeerStart = i64PeerNow - 9000LL;
  (void)snprintf(
      g_acMock5929Resp, sizeof(g_acMock5929Resp),
      "{\"active\":true,\"active_stream\":{\"conv_id\":99,\"bot_id\":88,\"msg_id\":556,"
      "\"conv_uid\":\"cnv_bf673_05\",\"bot_uid\":\"bot_bf673_05\",\"turn_uid\":\"trn_bf673_05\","
      "\"started_at_ms\":%lld,\"turn_started_ms\":%lld,\"server_now_ms\":%lld},\"server_now_ms\":%"
      "lld}",
      (long long)i64PeerStart, (long long)i64PeerStart, (long long)i64PeerNow,
      (long long)i64PeerNow);
  memset(&stCap, 0, sizeof(stCap));
  T673_CHECK(DM_OK == bf__rpc_dispatch_chat_stream(DM_ROLE_UI, 0u, BF_RPC_CHAT_STREAM_RESUME,
                                                   "{\"conv_id\":705}", 15u, t673__rpc_done_cb,
                                                   &stCap));
  T673_CHECK(DM_TRUE == stCap.bDone);
  T673_CHECK(0 == t673__check_rebased_5929(stCap.acJson, "/active_stream", 9000LL));

  /* 5c. Single-remote legacy peer without server_now_ms -> elapsed_ms fallback + append fields */
  (void)snprintf(
      g_acMock5929Resp, sizeof(g_acMock5929Resp),
      "{\"active\":true,\"active_stream\":{\"conv_id\":99,\"bot_id\":88,\"msg_id\":557,"
      "\"conv_uid\":\"cnv_bf673_05\",\"bot_uid\":\"bot_bf673_05\",\"started_at_ms\":1700000000000,"
      "\"elapsed_ms\":11000}}");
  memset(&stCap, 0, sizeof(stCap));
  T673_CHECK(DM_OK == bf__rpc_dispatch_chat_stream(DM_ROLE_UI, 0u, BF_RPC_CHAT_STREAM_RESUME,
                                                   "{\"conv_id\":705}", 15u, t673__rpc_done_cb,
                                                   &stCap));
  T673_CHECK(DM_TRUE == stCap.bDone);
  T673_CHECK(0 == t673__check_rebased_5929(stCap.acJson, "/active_stream", 11000LL));

  /* 5d. Fanout ({}) +68.6s ahead (item carries peer server_now_ms) */
  i64LocalNow = bf_now_utc_ms();
  i64PeerNow = i64LocalNow + 68600LL;
  i64PeerStart = i64PeerNow - 15000LL;
  (void)snprintf(
      g_acMock5929Resp, sizeof(g_acMock5929Resp),
      "{\"active_streams\":[{\"conv_id\":99,\"bot_id\":88,\"msg_id\":558,"
      "\"conv_uid\":\"cnv_bf673_05\",\"bot_uid\":\"bot_bf673_05\",\"turn_uid\":\"trn_bf673_05\","
      "\"started_at_ms\":%lld,\"turn_started_ms\":%lld,\"server_now_ms\":%lld}],\"server_now_ms\":%"
      "lld}",
      (long long)i64PeerStart, (long long)i64PeerStart, (long long)i64PeerNow,
      (long long)i64PeerNow);
  memset(&stCap, 0, sizeof(stCap));
  T673_CHECK(DM_OK == bf__rpc_dispatch_chat_stream(DM_ROLE_UI, 0u, BF_RPC_CHAT_STREAM_RESUME, "{}",
                                                   2u, t673__rpc_done_cb, &stCap));
  T673_CHECK(DM_TRUE == stCap.bDone);
  T673_CHECK(0 == t673__check_rebased_5929(stCap.acJson, "/active_streams/0", 15000LL));

  /* 5e. Fanout ({}) -60.0s behind */
  i64LocalNow = bf_now_utc_ms();
  i64PeerNow = i64LocalNow - 60000LL;
  i64PeerStart = i64PeerNow - 9000LL;
  (void)snprintf(
      g_acMock5929Resp, sizeof(g_acMock5929Resp),
      "{\"active_streams\":[{\"conv_id\":99,\"bot_id\":88,\"msg_id\":559,"
      "\"conv_uid\":\"cnv_bf673_05\",\"bot_uid\":\"bot_bf673_05\",\"turn_uid\":\"trn_bf673_05\","
      "\"started_at_ms\":%lld,\"turn_started_ms\":%lld,\"server_now_ms\":%lld}],\"server_now_ms\":%"
      "lld}",
      (long long)i64PeerStart, (long long)i64PeerStart, (long long)i64PeerNow,
      (long long)i64PeerNow);
  memset(&stCap, 0, sizeof(stCap));
  T673_CHECK(DM_OK == bf__rpc_dispatch_chat_stream(DM_ROLE_UI, 0u, BF_RPC_CHAT_STREAM_RESUME, "{}",
                                                   2u, t673__rpc_done_cb, &stCap));
  T673_CHECK(DM_TRUE == stCap.bDone);
  T673_CHECK(0 == t673__check_rebased_5929(stCap.acJson, "/active_streams/0", 9000LL));

  /* 5f. Fanout ({}) legacy peer without server_now_ms -> elapsed_ms fallback */
  (void)snprintf(
      g_acMock5929Resp, sizeof(g_acMock5929Resp),
      "{\"active_streams\":[{\"conv_id\":99,\"bot_id\":88,\"msg_id\":560,"
      "\"conv_uid\":\"cnv_bf673_05\",\"bot_uid\":\"bot_bf673_05\",\"started_at_ms\":1700000000000,"
      "\"elapsed_ms\":11000}]}");
  memset(&stCap, 0, sizeof(stCap));
  T673_CHECK(DM_OK == bf__rpc_dispatch_chat_stream(DM_ROLE_UI, 0u, BF_RPC_CHAT_STREAM_RESUME, "{}",
                                                   2u, t673__rpc_done_cb, &stCap));
  T673_CHECK(DM_TRUE == stCap.bDone);
  T673_CHECK(0 == t673__check_rebased_5929(stCap.acJson, "/active_streams/0", 11000LL));

  (void)push_presence_clear_peer("peer_linux-host-01");
  sync_peer_remove("peer_linux-host-01");
  bf_svc_sync_transport_stop();
  t673__drain_loop();
  memset(&g_stBfChatMgr.astBotUidCache[0], 0, sizeof(g_stBfChatMgr.astBotUidCache[0]));
  memset(&g_stBfChatMgr.astConvUidCache[0], 0, sizeof(g_stBfChatMgr.astConvUidCache[0]));
  printf("[PASS] TC-BF673-05 5929 remote single+fanout +68.6s/-60s/legacy full clock rebase\n");
  return 0;
}

int main(void)
{
  char acDir[256];
  const char *pcDir = acDir;
  char acDbPath[320];
  bf_svc_push_hooks_st stPushHooks;
  bf_svc_sync_opt_st stSyncOpt;
  size_t uLeak = 0u;
  int iRc = 0;

  dm_mem_tag_init();
  dm_set_loop_thread();
  (void)dm_log_init(NULL, "test_bf673", DM_LOG_LEVEL_WARN, 0, 0);
  dm_log_set_console(0);

  T673_CHECK(DM_OK == bf_test_db_fixture_make_dir("bf673_timer", acDir, sizeof(acDir)));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/bf673.db", pcDir);

  dm_set_init_phase(DM_TRUE);
  T673_CHECK(DM_OK == dm_db_open(acDbPath));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_local_673";
  T673_CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  T673_CHECK(DM_OK == bf_biz_workspace_init(NULL));
  T673_CHECK(DM_OK == bf_biz_chat_init(NULL));
  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = t673__push_send_cb;
  T673_CHECK(DM_OK == bf_svc_push_init(&stPushHooks));
  bf_svc_push_set_mono_ms(100000u);
  T673_CHECK(DM_OK == bf_svc_push_sub_add(1u, 0xFFFFu));
  dm_set_init_phase(DM_FALSE);

  if (0 == iRc)
    iRc = test_tc_bf673_01_stream_and_phase();
  if (0 == iRc)
    iRc = test_tc_bf673_02_5929_and_snapshot();
  if (0 == iRc)
    iRc = test_tc_bf673_03_presence_transitions();
  if (0 == iRc)
    iRc = test_tc_bf673_04_cross_host_skew();
  if (0 == iRc)
    iRc = test_tc_bf673_05_5929_remote_clock_rebase();

  bf_svc_push_set_mono_ms(0u);
  bf_svc_push_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  dm_db_close();
  t673__drain_loop();
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(pcDir);
  dm_log_close();

  if (0 != iRc)
  {
    return iRc;
  }
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leaked: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[PASS] test_bf673_timer_alignment (ALL 5/5, leaked=0)\n");
  return 0;
}
