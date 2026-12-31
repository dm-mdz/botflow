/**
 ******************************************************************************
 * @file    test_bf617_peer_push.c
 * @brief   BF-617 M2(bf_svc_push) + M3(bf_svc_sync_stream) 全量跨设备实时状态同步单测：
 *          1. M2 在席/流式/指标/瞬态决策/待办跨机广播与 UID 附着、非瞬态过滤；
 *          2. 接收端异构 bot_id/conv_id/proj_id 重映射、前端兼容字段（turn_id=0）与零环路；
 *          3. rturn 发起端双向去重零重复帧与 dev.turn.reconcile 零回声；
 *          4. 对端认证上线补发活跃在席 + 对端断线自动清零远端假忙碌 + 0 泄漏。
 ******************************************************************************
 */

#include "api/agent_acp/bf_api_acp_priv.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "biz/workspace/bf_biz_workspace_priv.h"
#include "common/bf_sync_ref_resolver.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/sync/bf_wire_gen.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void bf_svc_push_set_mono_ms(dm_in uint64 u64NowMonoMs);
extern int sync_peer_register(dm_in const char *pcPeerID, dm_in const uint8 *pu8Ed25519PubOpt,
                              dm_in bool_t bAllowlisted, dm_in bf_sync_peer_tx_fn pfTx,
                              dm_io void *pvUser);
extern void sync_peer_set_authed(dm_in const char *pcPeerID, dm_in bool_t bAuthed);

#define T_CHECK(expr)                                                                              \
  do                                                                                               \
  {                                                                                                \
    if (!(expr))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define CAP_FRAME_MAX 64u
#define CAP_JSON_MAX 4096u

typedef struct cap_peer_frame
{
  char acDstPeer[64];
  char acSrcPeer[64];
  uint16 u16SubOp;
  uint32 u32LinkID;
  uint16 u16TopicID;
  char acJson[CAP_JSON_MAX];
  uint32 u32JsonLen;
} cap_peer_frame_st;

typedef struct cap_peer_tx
{
  uint32 u32Count;
  cap_peer_frame_st astFrames[CAP_FRAME_MAX];
} cap_peer_tx_st;

typedef struct cap_ui_frame
{
  char acJson[CAP_JSON_MAX];
  uint32 u32Len;
} cap_ui_frame_st;

typedef struct cap_ui_ws
{
  uint32 u32Count;
  cap_ui_frame_st astFrames[CAP_FRAME_MAX];
} cap_ui_ws_st;

static cap_peer_tx_st g_stPeerTx;
static cap_ui_ws_st g_stUiWs;
static bool_t g_bDummyRpcDone = DM_FALSE;

static void bf617_dummy_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                                 dm_io void *pvUser)
{
  (void)iRc;
  (void)pcJson;
  (void)uLen;
  (void)pvUser;
  g_bDummyRpcDone = DM_TRUE;
}

static void bf617_dummy_rturn_exec(dm_in const bf_cluster_rturn_exec_st *pstReq, dm_io void *pvUser)
{
  (void)pstReq;
  (void)pvUser;
}

static uint32 bf617_get_u32_be(dm_in const uint8 au8[4])
{
  return ((uint32)au8[0] << 24u) | ((uint32)au8[1] << 16u) | ((uint32)au8[2] << 8u) |
         (uint32)au8[3];
}

static int bf617_mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                              dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32PayLen = 0u;
  uint8 u8SrcLen = 0u;
  uint8 u8DstLen = 0u;
  uint32 u32Off = 0u;
  cap_peer_frame_st *pstOut = NULL;

  (void)pvUser;
  if ((BF_CHAN_ID_RPC != u8ChanID) || (u32Len < DM_FRAME_HEAD))
  {
    return DM_OK;
  }
  memset(&stHead, 0, sizeof(stHead));
  if (DM_OK != dm_frame_get(pu8Frame, &stHead))
  {
    return DM_OK;
  }
  if ((BF_SYNC_RPC_OP_STREAM_PUSH != stHead.u.stNotify.u16TopicID) &&
      (BF_SYNC_RPC_OP_REQ != stHead.u.stNotify.u16TopicID))
  {
    return DM_OK;
  }
  pu8Pay = pu8Frame + DM_FRAME_HEAD;
  u32PayLen = stHead.u32Len;
  if ((u32PayLen < 10u) || (DM_FRAME_HEAD + u32PayLen > u32Len))
  {
    return DM_OK;
  }
  u8SrcLen = pu8Pay[8];
  u8DstLen = pu8Pay[9];
  u32Off = 10u + (uint32)u8SrcLen + (uint32)u8DstLen;
  if ((u32Off > u32PayLen) || (g_stPeerTx.u32Count >= CAP_FRAME_MAX))
  {
    return DM_OK;
  }
  pstOut = &g_stPeerTx.astFrames[g_stPeerTx.u32Count++];
  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acDstPeer, sizeof(pstOut->acDstPeer), pcPeerID);
  if ((u8SrcLen > 0u) && (u8SrcLen < sizeof(pstOut->acSrcPeer)))
  {
    memcpy(pstOut->acSrcPeer, pu8Pay + 10u, u8SrcLen);
    pstOut->acSrcPeer[u8SrcLen] = '\0';
  }
  pstOut->u16SubOp = stHead.u.stNotify.u16TopicID;
  pstOut->u32LinkID = bf617_get_u32_be(pu8Pay + 4u);
  pstOut->u16TopicID =
      (BF_SYNC_RPC_OP_STREAM_PUSH == pstOut->u16SubOp) ? (uint16)pstOut->u32LinkID : 0u;
  pstOut->u32JsonLen = u32PayLen - u32Off;
  if (pstOut->u32JsonLen >= sizeof(pstOut->acJson))
  {
    pstOut->u32JsonLen = (uint32)(sizeof(pstOut->acJson) - 1u);
  }
  memcpy(pstOut->acJson, pu8Pay + u32Off, pstOut->u32JsonLen);
  pstOut->acJson[pstOut->u32JsonLen] = '\0';
  return DM_OK;
}

static void bf617_mock_ui_ws_send(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcFrame,
                                  dm_in size_t uLen, dm_in bool_t bZeroBuf, dm_io void *pvU)
{
  (void)u64ConnID;
  (void)bZeroBuf;
  (void)pvU;
  if ((NULL != pcFrame) && (uLen > 0u) && (g_stUiWs.u32Count < CAP_FRAME_MAX))
  {
    cap_ui_frame_st *pstF = &g_stUiWs.astFrames[g_stUiWs.u32Count++];
    size_t uCopy = (uLen < (CAP_JSON_MAX - 1u)) ? uLen : (CAP_JSON_MAX - 1u);
    memcpy(pstF->acJson, pcFrame, uCopy);
    pstF->acJson[uCopy] = '\0';
    pstF->u32Len = (uint32)uCopy;
  }
}

static void bf617_mount_ui_ws(dm_in dm_conn_id_t u64ConnID)
{
  static const char s_acHello[] =
      "{\"id\":1,\"method\":\"dm.hello\",\"params\":{\"role\":\"ui\",\"token\":\"tok_bf617\"}}";
  uint8 au8Buf[128];

  memcpy(au8Buf, s_acHello, sizeof(s_acHello));
  bf__rpc_handle_ws_msg(u64ConnID, DM_FALSE, au8Buf, (uint32)(sizeof(s_acHello) - 1u),
                        bf617_mock_ui_ws_send, NULL);
  g_stUiWs.u32Count = 0u;
}

static void bf617_setup_node(dm_in const char *pcLocalDev)
{
  bf_svc_sync_opt_st stSyncOpt;
  bf_api_local_rpc_opt_st stRpcOpt;

  memset(&g_stPeerTx, 0, sizeof(g_stPeerTx));
  memset(&g_stUiWs, 0, sizeof(g_stUiWs));

  bf_svc_push_set_mono_ms(500000u);
  T_CHECK(DM_OK == bf_svc_push_init(NULL));

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = pcLocalDev;
  stSyncOpt.u32DebounceMs = 50u;
  T_CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = pcLocalDev;
  stRpcOpt.pcAuthToken = "tok_bf617";
  T_CHECK(DM_OK == bf_api_local_rpc_init(&stRpcOpt));
}

static void bf617_teardown_node(void)
{
  bf_api_local_rpc_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  memset(&g_stBfChatMgr, 0, sizeof(g_stBfChatMgr));
  memset(&g_stWsMgr, 0, sizeof(g_stWsMgr));
}

static void bf617_register_peer(dm_in const char *pcPeerID)
{
  uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
  memset(au8Pub, 0x5Au, sizeof(au8Pub));
  T_CHECK(DM_OK == sync_peer_register(pcPeerID, au8Pub, DM_TRUE, bf617_mock_peer_tx, NULL));
  sync_peer_set_authed(pcPeerID, DM_TRUE);
}

static uint32 bf617_count_peer_topic(dm_in const char *pcDstPeer, dm_in uint16 u16TopicID)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;
  for (u32I = 0u; u32I < g_stPeerTx.u32Count; u32I++)
  {
    if ((0 == strcmp(g_stPeerTx.astFrames[u32I].acDstPeer, pcDstPeer)) &&
        (g_stPeerTx.astFrames[u32I].u16TopicID == u16TopicID))
    {
      u32Cnt++;
    }
  }
  return u32Cnt;
}

static void test_bf617_tx_broadcast_rx_remap_and_anti_loop(void)
{
  cap_peer_frame_st astSaved[32];
  uint32 u32SavedCnt = 0u;
  uint32 u32I = 0u;
  bf_push_presence_set_st stSet;
  bf_push_presence_st stPres;

  /* === 1. 发送侧（Device A: dev_win，本地 ID: bot=101, conv=201, proj=301） === */
  bf617_setup_node("dev_win");
  bf617_register_peer("dev_mac");
  bf617_register_peer("dev_ipad");

  bf_chat__cache_upsert(101, "bot-uid-alpha", 301, "dev_win", 1, "agy");
  bf_chat__conv_cache_upsert(201, "conv-uid-alpha");
  ws__cache_proj_uid_upsert(301, "proj-uid-alpha");

  /* 1a. 在席变更：STARTING -> THINKING -> TOOL_CALLING -> STREAMING */
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 101;
  stSet.eState = BF_BOT_ST_STARTING;
  stSet.i64ActiveTurnID = 77;
  stSet.i64ActiveConvID = 201;
  stSet.pcExecDeviceID = "dev_win";
  T_CHECK(DM_OK == push_presence_set(&stSet));
  stSet.eState = BF_BOT_ST_THINKING;
  T_CHECK(DM_OK == push_presence_set(&stSet));
  stSet.eState = BF_BOT_ST_TOOL_CALLING;
  T_CHECK(DM_OK == push_presence_set(&stSet));
  stSet.eState = BF_BOT_ST_STREAMING;
  T_CHECK(DM_OK == push_presence_set(&stSet));

  /* 非在席 TOPIC_BOT CRUD 通知不应误广播 */
  {
    static const char s_acCrud[] = "{\"event\":\"bot_created\",\"bot_id\":101}";
    T_CHECK(DM_OK == push_emit(BF_TOPIC_BOT, "bot.create", s_acCrud, (uint32)strlen(s_acCrud)));
  }

  /* 1b. 流式思考/工具/正文/心跳 + 指标 */
  {
    static const char s_acThink[] =
        "{\"event\":\"turn_delta\",\"delta_kind\":\"thinking\",\"conv_id\":201,\"bot_id\":101,"
        "\"turn_id\":77,\"msg_id\":900,\"text\":\"analyzing...\"}";
    static const char s_acTool[] =
        "{\"event\":\"turn_delta\",\"delta_kind\":\"tool_start\",\"conv_id\":201,\"bot_id\":101,"
        "\"turn_id\":77,\"tool_id\":\"tc1\",\"tool_name\":\"bash\",\"status\":\"running\","
        "\"args\":{\"cmd\":\"ls -la\"}}";
    static const char s_acHb[] =
        "{\"event\":\"turn_snapshot\",\"reason\":\"heartbeat\",\"conv_id\":201,\"bot_id\":101,"
        "\"turn_id\":77}";
    static const char s_acMetric[] =
        "{\"conv_id\":201,\"bot_id\":101,\"turn_id\":77,\"input_tokens\":120,\"output_tokens\":45}";
    T_CHECK(DM_OK ==
            push_emit(BF_TOPIC_TURN_STREAM, "turn_delta", s_acThink, (uint32)strlen(s_acThink)));
    T_CHECK(DM_OK ==
            push_emit(BF_TOPIC_TURN_STREAM, "turn_delta", s_acTool, (uint32)strlen(s_acTool)));
    T_CHECK(DM_OK ==
            push_emit(BF_TOPIC_TURN_STREAM, "turn_snapshot", s_acHb, (uint32)strlen(s_acHb)));
    T_CHECK(DM_OK ==
            push_emit(BF_TOPIC_TURN_METRIC, "acp.usage", s_acMetric, (uint32)strlen(s_acMetric)));
  }

  /* 1c. 瞬态任务决策/暂停 + 非瞬态过滤 + 待办审批 */
  {
    static const char s_acDec[] =
        "{\"event\":\"decision_created\",\"id\":88,\"decision_uid\":\"dec-uid-1\","
        "\"proj_id\":301,\"bot_id\":101,\"conv_id\":201,\"title\":\"Approve deploy?\"}";
    static const char s_acPauseBot[] =
        "{\"event\":\"pause_changed\",\"scope_type\":\"bot\",\"scope_id\":\"101\","
        "\"paused\":true}";
    static const char s_acNonTrans[] = "{\"event\":\"task_updated\",\"proj_id\":301,\"task_id\":9}";
    static const char s_acTodo[] =
        "{\"event\":\"todo_opened\",\"todo_id\":\"todo-1\",\"kind\":\"acp_perm\","
        "\"status\":\"pending\",\"proj_id\":301,\"conv_id\":201,\"bot_id\":101,"
        "\"decision_id\":88,\"title\":\"Run shell\"}";
    T_CHECK(DM_OK == push_emit(BF_TOPIC_TASK, "dec", s_acDec, (uint32)strlen(s_acDec)));
    T_CHECK(DM_OK == push_emit(BF_TOPIC_TASK, "pause", s_acPauseBot, (uint32)strlen(s_acPauseBot)));
    T_CHECK(DM_OK == push_emit(BF_TOPIC_TASK, "task", s_acNonTrans, (uint32)strlen(s_acNonTrans)));
    T_CHECK(DM_OK == push_emit(BF_TOPIC_TODO, "todo", s_acTodo, (uint32)strlen(s_acTodo)));
  }

  T_CHECK(4u == bf617_count_peer_topic("dev_mac", BF_TOPIC_BOT));
  T_CHECK(4u == bf617_count_peer_topic("dev_ipad", BF_TOPIC_BOT));
  T_CHECK(3u == bf617_count_peer_topic("dev_mac", BF_TOPIC_TURN_STREAM));
  T_CHECK(1u == bf617_count_peer_topic("dev_mac", BF_TOPIC_TURN_METRIC));
  T_CHECK(2u == bf617_count_peer_topic("dev_mac", BF_TOPIC_TASK));
  T_CHECK(1u == bf617_count_peer_topic("dev_mac", BF_TOPIC_TODO));

  /* 保存发往 dev_mac 的全部帧用于回放到 Device B */
  for (u32I = 0u; u32I < g_stPeerTx.u32Count; u32I++)
  {
    if ((0 == strcmp(g_stPeerTx.astFrames[u32I].acDstPeer, "dev_mac")) && (u32SavedCnt < 32u))
    {
      astSaved[u32SavedCnt++] = g_stPeerTx.astFrames[u32I];
    }
  }
  T_CHECK(11u == u32SavedCnt);
  bf617_teardown_node();

  /* === 2. 接收侧（Device B: dev_mac，异构本地 ID: bot=505, conv=606, proj=707） === */
  bf617_setup_node("dev_mac");
  bf617_register_peer("dev_win");
  bf617_register_peer("dev_ipad");
  bf617_mount_ui_ws(8801ULL);

  bf_chat__cache_upsert(505, "bot-uid-alpha", 707, "dev_win", 1, "agy");
  bf_chat__conv_cache_upsert(606, "conv-uid-alpha");
  ws__cache_proj_uid_upsert(707, "proj-uid-alpha");

  /* 前 50s 推进后喂入帧（验证 stream_heartbeat 远端续租不误过期） */
  for (u32I = 0u; u32I < u32SavedCnt; u32I++)
  {
    if (u32I == 6u)
    {
      bf_svc_push_set_mono_ms(550000u);
    }
    bf__rpc_peer_stream_on_sync_rx("dev_win", BF_CHAN_ID_RPC, astSaved[u32I].u16TopicID,
                                   (const uint8 *)astSaved[u32I].acJson, astSaved[u32I].u32JsonLen,
                                   NULL);
  }

  /* 零环路铁证：接收全部 11 帧期间绝无二次外发 */
  T_CHECK(0u == g_stPeerTx.u32Count);

  /* 校验 M2 权威在席表已写入异构本机 ID（505/606）且 100s 总时长后仍被续租存活 */
  T_CHECK(0u == push_presence_sweep(595000u));
  memset(&stPres, 0, sizeof(stPres));
  T_CHECK(DM_OK == push_presence_get(505, &stPres));
  T_CHECK(BF_BOT_ST_STREAMING == stPres.eState);
  T_CHECK(606 == stPres.i64ActiveConvID);
  T_CHECK(0 == strcmp(stPres.acExecDeviceID, "dev_win"));
  T_CHECK(DM_TRUE == stPres.bCanStop);
  T_CHECK(stPres.u64PresenceSeq >= 4u);

  /* 校验本地 UI WS 收到全部 11 帧且完成精确重映射、无 _bf_* 泄漏（BF-638 删除 bZero* 归零） */
  T_CHECK(11u == g_stUiWs.u32Count);
  for (u32I = 0u; u32I < g_stUiWs.u32Count; u32I++)
  {
    T_CHECK(NULL == strstr(g_stUiWs.astFrames[u32I].acJson, "_bf_"));
  }
  /* 帧 4: thinking stream（BF-674 R3：远端流式帧 O(1) 归零 msg_id 避免异机自增 ID 串行） */
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[4].acJson, "\"conv_id\":606"));
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[4].acJson, "\"bot_id\":505"));
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[4].acJson, "\"turn_id\":77"));
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[4].acJson, "\"msg_id\":0"));
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[4].acJson, "analyzing..."));
  /* 帧 5: tool_call 无损保留嵌套 args */
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[5].acJson, "\"cmd\":\"ls -la\""));
  /* 帧 7: metric */
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[7].acJson, "\"input_tokens\":120"));
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[7].acJson, "\"conv_id\":606"));
  /* 帧 8: decision_created (proj=707, bot=505, conv=606, decision_uid 原样保留) */
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[8].acJson, "\"proj_id\":707"));
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[8].acJson, "\"bot_id\":505"));
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[8].acJson, "\"decision_uid\":\"dec-uid-1\""));
  /* 帧 9: pause_changed (scope_id 重映射为 "505") */
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[9].acJson, "\"scope_id\":\"505\""));
  /* 帧 10: todo_opened (proj=707, conv=606, bot=505, todo_id 原样保留) */
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[10].acJson, "\"proj_id\":707"));
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[10].acJson, "\"todo_id\":\"todo-1\""));

  bf617_teardown_node();
  (void)printf("[PASS] TC-BF617-01/02 TX broadcast, UID remap, observer turn_id=0 & zero loop\n");
}

static void test_bf617_rturn_dedup_and_reconcile_no_echo(void)
{
  bf_push_presence_set_st stSet;
  bf_push_presence_st stPres;

  /* === 1. 执行端（dev_win）：登记来自 dev_mac 的 rturn，流式帧跳过 dev_mac 仅发 dev_ipad === */
  bf617_setup_node("dev_win");
  bf617_register_peer("dev_mac");
  bf617_register_peer("dev_ipad");
  bf_chat__cache_upsert(101, "bot-uid-rt", 301, "dev_win", 1, "agy");
  bf_chat__conv_cache_upsert(201, "conv-uid-rt");

  /* 登记活跃 in_rturn（无 DB 时退化用传入 bot_id=101，非空回调保持在途） */
  bf_cluster_rturn_on_incoming("dev_mac", 888, 201, 101, "", "", "hi", "[]", bf617_dummy_rturn_exec,
                               NULL);

  /* 发射流式帧与指标帧：应仅发给 dev_ipad，跳过 origin dev_mac！ */
  {
    static const char s_acDelta[] =
        "{\"event\":\"turn_delta\",\"delta_kind\":\"text\",\"conv_id\":201,\"bot_id\":101,"
        "\"turn_id\":888,\"text\":\"hello\"}";
    static const char s_acMetric[] =
        "{\"conv_id\":201,\"bot_id\":101,\"turn_id\":888,\"output_tokens\":10}";
    T_CHECK(DM_OK ==
            push_emit(BF_TOPIC_TURN_STREAM, "turn_delta", s_acDelta, (uint32)strlen(s_acDelta)));
    T_CHECK(DM_OK ==
            push_emit(BF_TOPIC_TURN_METRIC, "acp.usage", s_acMetric, (uint32)strlen(s_acMetric)));
  }
  T_CHECK(0u == bf617_count_peer_topic("dev_mac", BF_TOPIC_TURN_STREAM));
  T_CHECK(0u == bf617_count_peer_topic("dev_mac", BF_TOPIC_TURN_METRIC));
  T_CHECK(1u == bf617_count_peer_topic("dev_ipad", BF_TOPIC_TURN_STREAM));
  T_CHECK(1u == bf617_count_peer_topic("dev_ipad", BF_TOPIC_TURN_METRIC));

  /* 在席变更仍同时发给 dev_mac 与 dev_ipad */
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 101;
  stSet.eState = BF_BOT_ST_STARTING;
  stSet.i64ActiveTurnID = 888;
  stSet.i64ActiveConvID = 201;
  stSet.pcExecDeviceID = "dev_win";
  T_CHECK(DM_OK == push_presence_set(&stSet));
  T_CHECK(1u == bf617_count_peer_topic("dev_mac", BF_TOPIC_BOT));
  T_CHECK(1u == bf617_count_peer_topic("dev_ipad", BF_TOPIC_BOT));

  bf_cluster_rturn_in_release("dev_mac", 888);
  bf617_teardown_node();

  /* === 2. 发起端（dev_mac）：dev.turn.reconcile 交付 UI 且绝不二次广播回声 === */
  bf617_setup_node("dev_mac");
  bf617_register_peer("dev_win");
  bf617_register_peer("dev_ipad");
  bf617_mount_ui_ws(8802ULL);
  bf_chat__cache_upsert(505, "bot-uid-rt", 707, "dev_win", 1, "agy");
  bf_chat__conv_cache_upsert(606, "conv-uid-rt");

  /* 先模拟发起端收到 dev.turn.reconcile(stream_event=true) */
  {
    static const char s_acRec[] =
        "{\"stream_event\":true,\"event_tag\":\"turn_delta\",\"bot_id\":505,\"conv_id\":606,"
        "\"turn_id\":888,\"payload_json\":\"{\\\"event\\\":\\\"turn_delta\\\",\\\"delta_kind\\\":"
        "\\\"text\\\",\\\"conv_id\\\":606,\\\"bot_id\\\":505,\\\"turn_id\\\":888,"
        "\\\"text\\\":\\\"from_reconcile\\\"}\"}";
    int iErr = DM_OK;
    dm_json_doc_t *pstDoc = dm_json_read(s_acRec, strlen(s_acRec), 65536u, &iErr);
    T_CHECK(NULL != pstDoc);
    g_bDummyRpcDone = DM_FALSE;
    T_CHECK(DM_OK == bf__rpc_handle_dev_turn_reconcile(dm_json_doc_root(pstDoc),
                                                       bf617_dummy_rpc_done, NULL));
    dm_json_doc_free(pstDoc);
    T_CHECK(DM_TRUE == g_bDummyRpcDone);
  }
  /* 发起端 UI 收到增量 + 在席切 STREAMING，且向 peers 外发为 0（无回声环路） */
  T_CHECK(0u == g_stPeerTx.u32Count);
  T_CHECK(g_stUiWs.u32Count >= 1u);
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[0].acJson, "from_reconcile"));
  T_CHECK(DM_OK == push_presence_get(505, &stPres));
  T_CHECK(BF_BOT_ST_STREAMING == stPres.eState);

  bf617_teardown_node();
  (void)printf("[PASS] TC-BF617-03 rturn origin dedup & dev.turn.reconcile zero echo\n");
}

static void test_bf617_peer_authed_catchup_and_peer_lost_cleanup(void)
{
  bf_push_presence_set_st stSet;
  bf_push_presence_st stPres;

  bf617_setup_node("dev_mac");
  bf617_register_peer("dev_win");
  bf617_register_peer("dev_ipad");
  bf617_mount_ui_ws(8803ULL);

  bf_chat__cache_upsert(501, "bot-uid-local", 707, "dev_mac", 1, "agy");
  bf_chat__cache_upsert(502, "bot-uid-remote", 707, "dev_win", 1, "agy");
  bf_chat__conv_cache_upsert(601, "conv-uid-local");
  bf_chat__conv_cache_upsert(602, "conv-uid-remote");

  /* 本机 Bot 501 进入 THINKING，远端 Bot 502 进入 STREAMING(source=dev_win) */
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 501;
  stSet.eState = BF_BOT_ST_STARTING;
  stSet.i64ActiveTurnID = 11;
  stSet.i64ActiveConvID = 601;
  stSet.pcExecDeviceID = "dev_mac";
  T_CHECK(DM_OK == push_presence_set(&stSet));
  stSet.eState = BF_BOT_ST_THINKING;
  T_CHECK(DM_OK == push_presence_set(&stSet));

  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 502;
  stSet.eState = BF_BOT_ST_STREAMING;
  stSet.i64ActiveConvID = 602;
  stSet.pcExecDeviceID = "dev_win";
  T_CHECK(DM_OK == push_presence_set_remote("dev_win", 0u, 5u, &stSet));

  /* 1. 新对端 dev_ipad 认证上线：仅主动补发本机活跃 Bot 501，不重播远端 Bot 502 */
  g_stPeerTx.u32Count = 0u;
  bf_svc_sync_stream_on_peer_authed("dev_ipad");
  T_CHECK(1u == g_stPeerTx.u32Count);
  T_CHECK(0 == strcmp(g_stPeerTx.astFrames[0].acDstPeer, "dev_ipad"));
  T_CHECK(BF_TOPIC_BOT == g_stPeerTx.astFrames[0].u16TopicID);
  T_CHECK(NULL != strstr(g_stPeerTx.astFrames[0].acJson, "bot-uid-local"));
  T_CHECK(NULL != strstr(g_stPeerTx.astFrames[0].acJson, "\"state_name\":\"THINKING\""));

  /* 2. 对端 dev_win 断线：远端 Bot 502 立刻归位 IDLE，本机 Bot 501 保持 THINKING，且零外发 */
  g_stPeerTx.u32Count = 0u;
  g_stUiWs.u32Count = 0u;
  bf_svc_sync_stream_on_peer_lost("dev_win");
  T_CHECK(0u == g_stPeerTx.u32Count);
  T_CHECK(DM_OK == push_presence_get(502, &stPres));
  T_CHECK(BF_BOT_ST_IDLE == stPres.eState);
  T_CHECK(DM_OK == push_presence_get(501, &stPres));
  T_CHECK(BF_BOT_ST_THINKING == stPres.eState);
  T_CHECK(1u == g_stUiWs.u32Count);
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[0].acJson, "\"state_name\":\"IDLE\""));

  bf617_teardown_node();
  (void)printf("[PASS] TC-BF617-04 peer_authed catch-up & peer_lost stale busy cleanup\n");
}

static int bf617_remote_cancel_bridge(dm_in const char *pcOriginDev, dm_in int64 i64OriginTurnID,
                                      dm_in const char *pcBotUid, dm_io void *pvUser)
{
  (void)pvUser;
  return bf_acp_cancel_remote_turn(pcOriginDev, i64OriginTurnID, pcBotUid);
}

static void test_bf617_observer_cancel_precision_and_in_rturn_guard(void)
{
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_svc_sync_opt_st stSyncOpt;
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;

  memset(&g_stPeerTx, 0, sizeof(g_stPeerTx));
  memset(&g_stUiWs, 0, sizeof(g_stUiWs));
  bf_svc_push_set_mono_ms(600000u);
  T_CHECK(DM_OK == bf_svc_push_init(NULL));

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_win";
  stSyncOpt.u32DebounceMs = 50u;
  T_CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_win";
  stRpcOpt.pcAuthToken = "tok_bf617";
  stRpcOpt.pfOnRemoteTurnCancel = bf617_remote_cancel_bridge;
  T_CHECK(DM_OK == bf_api_local_rpc_init(&stRpcOpt));

  bf_chat__cache_upsert(101, "bot-uid-a", 301, "dev_win", 1, "agy");
  bf_chat__cache_upsert(102, "bot-uid-b", 301, "dev_win", 1, "agy");

  /* 登记同一来源 dev_mac 的两个并发在途 rturn（Bot A=701，Bot B=702） */
  bf_cluster_rturn_on_incoming("dev_mac", 701, 201, 101, "", "", "a", "[]", bf617_dummy_rturn_exec,
                               NULL);
  bf_cluster_rturn_on_incoming("dev_mac", 702, 202, 102, "", "", "b", "[]", bf617_dummy_rturn_exec,
                               NULL);
  T_CHECK(DM_TRUE == bf_cluster_rturn_is_in_flight("dev_mac", 701));
  T_CHECK(DM_TRUE == bf_cluster_rturn_is_in_flight("dev_mac", 702));

  /* 构造两个并发 ACP runner（均来自 dev_mac，分别对应 Bot A 与 Bot B） */
  memset(&g_stAcpMgr, 0, sizeof(g_stAcpMgr));
  memset(g_astAcpRunners, 0, sizeof(g_astAcpRunners));
  g_stAcpMgr.bInited = DM_TRUE;
  g_astAcpRunners[0].bUsed = DM_TRUE;
  g_astAcpRunners[0].i64BotID = 101;
  g_astAcpRunners[0].i64ConvID = 201;
  g_astAcpRunners[0].i64TurnID = 701;
  g_astAcpRunners[0].i64OriginTurnID = 701;
  bf_str_copy(g_astAcpRunners[0].acOriginDeviceID, sizeof(g_astAcpRunners[0].acOriginDeviceID),
              "dev_mac");
  g_astAcpRunners[1].bUsed = DM_TRUE;
  g_astAcpRunners[1].i64BotID = 102;
  g_astAcpRunners[1].i64ConvID = 202;
  g_astAcpRunners[1].i64TurnID = 702;
  g_astAcpRunners[1].i64OriginTurnID = 702;
  bf_str_copy(g_astAcpRunners[1].acOriginDeviceID, sizeof(g_astAcpRunners[1].acOriginDeviceID),
              "dev_mac");

  /* 观察端以 origin_turn_id=0 + bot_uid=bot-uid-a 请求停止：只停 Bot A，不误杀 Bot B，不误清 rturn
   * 表 */
  {
    static const char s_acCancelA[] =
        "{\"origin_device_id\":\"dev_mac\",\"origin_turn_id\":0,\"bot_uid\":\"bot-uid-a\"}";
    pstDoc = dm_json_read(s_acCancelA, strlen(s_acCancelA), 4096u, &iErr);
    T_CHECK(NULL != pstDoc);
    g_bDummyRpcDone = DM_FALSE;
    T_CHECK(DM_OK ==
            bf__rpc_handle_dev_turn_cancel(dm_json_doc_root(pstDoc), bf617_dummy_rpc_done, NULL));
    dm_json_doc_free(pstDoc);
    T_CHECK(DM_TRUE == g_bDummyRpcDone);
  }
  T_CHECK(DM_FALSE == g_astAcpRunners[0].bUsed);
  T_CHECK(DM_TRUE == g_astAcpRunners[1].bUsed);
  T_CHECK(DM_TRUE == bf_cluster_rturn_is_in_flight("dev_mac", 701));
  T_CHECK(DM_TRUE == bf_cluster_rturn_is_in_flight("dev_mac", 702));
  T_CHECK(DM_INVALID == bf_acp_cancel_remote_turn("dev_mac", 0, ""));

  bf_cluster_rturn_in_release("dev_mac", 701);
  bf_cluster_rturn_in_release("dev_mac", 702);
  bf_acp__presence_timer_stop();
  memset(g_astAcpRunners, 0, sizeof(g_astAcpRunners));
  memset(&g_stAcpMgr, 0, sizeof(g_stAcpMgr));
  bf617_teardown_node();
  (void)printf("[PASS] TC-BF617-05 observer origin_turn_id=0 cancel precision & rturn guard\n");
}

static void test_bf617_strict_uid_completeness_tx_rx_guard(void)
{
  /* === 1. TX 侧：任一实体 ID(>0) 未命中 UID 缓存时严格拦截不外发 === */
  bf617_setup_node("dev_win");
  bf617_register_peer("dev_mac");
  bf_chat__cache_upsert(101, "bot-uid-ok", 301, "dev_win", 1, "agy");
  bf_chat__conv_cache_upsert(201, "conv-uid-ok");
  ws__cache_proj_uid_upsert(301, "proj-uid-ok");

  {
    static const char s_acMissConv[] =
        "{\"kind\":\"delta\",\"conv_id\":999,\"bot_id\":101,\"turn_id\":1,\"delta\":\"x\"}";
    static const char s_acMissProj[] =
        "{\"event\":\"decision_created\",\"id\":1,\"decision_uid\":\"d1\","
        "\"proj_id\":999,\"bot_id\":101,\"conv_id\":201,\"title\":\"t\"}";
    static const char s_acMissScope[] =
        "{\"event\":\"pause_changed\",\"scope_type\":\"bot\",\"scope_id\":\"999\",\"paused\":true}";
    static const char s_acMissTodoConv[] =
        "{\"event\":\"todo_opened\",\"todo_id\":\"t1\",\"kind\":\"acp_perm\",\"status\":"
        "\"pending\","
        "\"proj_id\":301,\"conv_id\":999,\"bot_id\":101,\"title\":\"t\"}";
    T_CHECK(DM_OK ==
            push_emit(BF_TOPIC_TURN_STREAM, "s", s_acMissConv, (uint32)strlen(s_acMissConv)));
    T_CHECK(DM_OK == push_emit(BF_TOPIC_TASK, "k", s_acMissProj, (uint32)strlen(s_acMissProj)));
    T_CHECK(DM_OK == push_emit(BF_TOPIC_TASK, "p", s_acMissScope, (uint32)strlen(s_acMissScope)));
    T_CHECK(DM_OK ==
            push_emit(BF_TOPIC_TODO, "o", s_acMissTodoConv, (uint32)strlen(s_acMissTodoConv)));
  }
  T_CHECK(0u == g_stPeerTx.u32Count);
  bf617_teardown_node();

  /* === 2. RX 侧：带 >0 实体 ID 或 bot/project pause 但缺对应 _bf_*_uid 一律拦截 === */
  bf617_setup_node("dev_mac");
  bf617_register_peer("dev_win");
  bf617_mount_ui_ws(8809ULL);
  bf_chat__cache_upsert(505, "bot-uid-ok", 707, "dev_win", 1, "agy");
  bf_chat__conv_cache_upsert(606, "conv-uid-ok");
  ws__cache_proj_uid_upsert(707, "proj-uid-ok");

  {
    static const char s_acRxNoConvUid[] =
        "{\"kind\":\"delta\",\"conv_id\":999,\"bot_id\":101,\"turn_id\":1,\"delta\":\"bad\","
        "\"_bf_bot_uid\":\"bot-uid-ok\"}";
    static const char s_acRxNoProjUid[] =
        "{\"event\":\"decision_created\",\"id\":1,\"decision_uid\":\"d1\",\"proj_id\":999,"
        "\"bot_id\":101,\"conv_id\":201,\"_bf_bot_uid\":\"bot-uid-ok\","
        "\"_bf_conv_uid\":\"conv-uid-ok\"}";
    static const char s_acRxNoScopeUid[] =
        "{\"event\":\"pause_changed\",\"scope_type\":\"bot\",\"scope_id\":\"999\",\"paused\":true}";
    static const char s_acRxTodoNoConvUid[] =
        "{\"event\":\"todo_opened\",\"todo_id\":\"t1\",\"proj_id\":301,\"conv_id\":999,"
        "\"bot_id\":101,\"_bf_proj_uid\":\"proj-uid-ok\",\"_bf_bot_uid\":\"bot-uid-ok\"}";
    bf__rpc_peer_stream_on_sync_rx("dev_win", BF_CHAN_ID_RPC, BF_TOPIC_TURN_STREAM,
                                   (const uint8 *)s_acRxNoConvUid, (uint32)strlen(s_acRxNoConvUid),
                                   NULL);
    bf__rpc_peer_stream_on_sync_rx("dev_win", BF_CHAN_ID_RPC, BF_TOPIC_TASK,
                                   (const uint8 *)s_acRxNoProjUid, (uint32)strlen(s_acRxNoProjUid),
                                   NULL);
    bf__rpc_peer_stream_on_sync_rx("dev_win", BF_CHAN_ID_RPC, BF_TOPIC_TASK,
                                   (const uint8 *)s_acRxNoScopeUid,
                                   (uint32)strlen(s_acRxNoScopeUid), NULL);
    T_CHECK(0u == g_stUiWs.u32Count);

    /* BF-652: TOPIC_TODO 仅以 todo_id 为准不丢帧，缺省/未命中 _bf_conv_uid 时显式置 conv_id=0
     * 防外机 ID 泄露 */
    bf__rpc_peer_stream_on_sync_rx("dev_win", BF_CHAN_ID_RPC, BF_TOPIC_TODO,
                                   (const uint8 *)s_acRxTodoNoConvUid,
                                   (uint32)strlen(s_acRxTodoNoConvUid), NULL);
  }
  T_CHECK(1u == g_stUiWs.u32Count);
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[0].acJson, "\"todo_id\":\"t1\""));
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[0].acJson, "\"proj_id\":707"));
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[0].acJson, "\"bot_id\":505"));
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[0].acJson, "\"conv_id\":0"));
  T_CHECK(NULL == strstr(g_stUiWs.astFrames[0].acJson, "\"conv_id\":999"));
  T_CHECK(NULL == strstr(g_stUiWs.astFrames[0].acJson, "_bf_"));
  T_CHECK(0u == g_stPeerTx.u32Count);
  bf617_teardown_node();
  (void)printf("[PASS] TC-BF617-06 strict TX/RX UID completeness blocks raw foreign IDs\n");
}

static void bf618_make_tmp_dir(dm_in const char *pcTag, dm_out char *pcOut, dm_in size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8R[4];

  memset(acTmp, 0, sizeof(acTmp));
  T_CHECK(0 == dm_os_tmpdir(acTmp, &uLen));
  memset(au8R, 0, sizeof(au8R));
  T_CHECK(DM_OK == dm_crypto_random(au8R, sizeof(au8R)));
  (void)snprintf(pcOut, uCap, "%s/bf618_%s_%u_%02x%02x%02x%02x", acTmp, pcTag,
                 (unsigned)dm_os_getpid(), (unsigned)au8R[0], (unsigned)au8R[1], (unsigned)au8R[2],
                 (unsigned)au8R[3]);
  T_CHECK(DM_OK == dm_fs_mkdir_p(pcOut, 0700));
}

typedef struct bf618_rpc_wait
{
  int iPending;
  int iRc;
  char acResp[512];
} bf618_rpc_wait_st;

static void bf618_on_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                              dm_io void *pvUser)
{
  bf618_rpc_wait_st *pstW = (bf618_rpc_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->acResp[0] = '\0';
  if ((NULL != pcJson) && (uLen > 0u))
  {
    size_t uC = (uLen < (sizeof(pstW->acResp) - 1u)) ? uLen : (sizeof(pstW->acResp) - 1u);
    memcpy(pstW->acResp, pcJson, uC);
    pstW->acResp[uC] = '\0';
  }
  pstW->iPending--;
}

static void bf618_pump_pending(dm_in const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static uint32 g_u32Bf618WinReplyCalls = 0u;
static uint32 g_u32Bf618WinReplyLink = 0u;
static char g_acBf618WinReplyAction[32] = "";
static char g_acBf618WinReplyAnsJson[256] = "";

static void bf618_win_on_todo_reply(dm_in uint32 u32ReplyLinkID, dm_in const char *pcTodoID,
                                    dm_in const char *pcAction, dm_in const char *pcAnswerJson,
                                    dm_io void *pvUser)
{
  (void)pcTodoID;
  (void)pvUser;
  g_u32Bf618WinReplyCalls++;
  g_u32Bf618WinReplyLink = u32ReplyLinkID;
  bf_str_copy(g_acBf618WinReplyAction, sizeof(g_acBf618WinReplyAction), pcAction);
  bf_str_copy(g_acBf618WinReplyAnsJson, sizeof(g_acBf618WinReplyAnsJson), pcAnswerJson);
}

typedef struct bf618_db_job_ctx
{
  int iPending;
  int iRc;
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TaskID;
  char acTodoID[65];
  char *pcJson;
  char *pcOutJson;
  char *pcPauseJson;
  char acPauseScopeOut[64];
  char acPauseStageOut[64];
  int64 i64UsageProjOut;
  int64 i64UsageConvOut;
  int64 i64UsageBotOut;
  int64 i64UsageTaskOut;
  int64 i64BudgetScopeOut;
} bf618_db_job_ctx_st;

static void bf618_on_db_done(dm_in int iRc, dm_io void *pvUser)
{
  bf618_db_job_ctx_st *pstC = (bf618_db_job_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending--;
}

static int bf618_seed_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf618_db_job_ctx_st *pstC = (bf618_db_job_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_exec(
      pstDb,
      "CREATE TABLE IF NOT EXISTS chat_proj(id INTEGER PRIMARY KEY, proj_uid TEXT UNIQUE);"
      "CREATE TABLE IF NOT EXISTS chat_conv(id INTEGER PRIMARY KEY, conv_uid TEXT UNIQUE);"
      "CREATE TABLE IF NOT EXISTS chat_bot(id INTEGER PRIMARY KEY, bot_uid TEXT UNIQUE);"
      "CREATE TABLE IF NOT EXISTS task_item(id INTEGER PRIMARY KEY, task_uid TEXT UNIQUE);"
      "CREATE TABLE IF NOT EXISTS task_pause(scope_type TEXT NOT NULL, scope_id TEXT NOT NULL,"
      "proj_id INTEGER NOT NULL DEFAULT 0, reason TEXT NOT NULL DEFAULT '',"
      "paused_ms INTEGER NOT NULL, PRIMARY KEY(scope_type, scope_id));");
  if (DM_OK != iRc)
    return iRc;
  if (DM_OK ==
      dm_db_prep(pstDb, "INSERT OR REPLACE INTO chat_proj(id, proj_uid) VALUES(?1,?2);", &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, pstC->i64ProjID);
    (void)dm_db_bind_text(pstS, 2, "proj_bf618_e2e", -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if ((DM_OK == iRc) &&
      (DM_OK ==
       dm_db_prep(pstDb, "INSERT OR REPLACE INTO chat_conv(id, conv_uid) VALUES(?1,?2);", &pstS)))
  {
    (void)dm_db_bind_int64(pstS, 1, pstC->i64ConvID);
    (void)dm_db_bind_text(pstS, 2, "conv_bf618_e2e", -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if ((DM_OK == iRc) &&
      (DM_OK ==
       dm_db_prep(pstDb, "INSERT OR REPLACE INTO chat_bot(id, bot_uid) VALUES(?1,?2);", &pstS)))
  {
    (void)dm_db_bind_int64(pstS, 1, pstC->i64BotID);
    (void)dm_db_bind_text(pstS, 2, "bot_bf618_e2e", -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if ((DM_OK == iRc) && (pstC->i64TaskID > 0) &&
      (DM_OK == dm_db_prep(pstDb,
                           "INSERT OR REPLACE INTO task_item("
                           "id, task_uid, proj_id, assignee_bot_id, title, created_ms, updated_ms) "
                           "VALUES(?1,?2,?3,?4,'t',1700000000000,1700000000000);",
                           &pstS)))
  {
    (void)dm_db_bind_int64(pstS, 1, pstC->i64TaskID);
    (void)dm_db_bind_text(pstS, 2, "task_bf618_e2e", -1);
    (void)dm_db_bind_int64(pstS, 3, pstC->i64ProjID);
    (void)dm_db_bind_int64(pstS, 4, pstC->i64BotID);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  return iRc;
}

static int bf618_sec_ser_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf618_db_job_ctx_st *pstC = (bf618_db_job_ctx_st *)pvUser;
  bf__sync_entity_st *pstEnt = sync__find_entity("sec_gate_pending");
  if ((NULL == pstEnt) || (NULL == pstEnt->stReg.pfSerialize))
    return DM_NOT_FOUND;
  return pstEnt->stReg.pfSerialize(pstDb, pstC->acTodoID, &pstC->pcOutJson, pstEnt->stReg.pvCtx);
}

static int bf618_sec_apply_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf618_db_job_ctx_st *pstC = (bf618_db_job_ctx_st *)pvUser;
  bf__sync_entity_st *pstEnt = sync__find_entity("sec_gate_pending");
  if ((NULL == pstEnt) || (NULL == pstEnt->stReg.pfApply))
    return DM_NOT_FOUND;
  return pstEnt->stReg.pfApply(pstDb, pstC->acTodoID, pstC->pcJson, pstEnt->stReg.pvCtx);
}

static int bf618_usage_seed_and_ser_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf618_db_job_ctx_st *pstC = (bf618_db_job_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  char *pcU = NULL;
  char *pcB = NULL;
  int iRc = dm_db_prep(
      pstDb,
      "INSERT INTO acct_usage(turn_id, turn_uid, proj_id, conv_id, bot_id, task_id, device_id,"
      "vendor, model, provider_id, input_tokens, output_tokens, cache_read_tokens,"
      "cache_creation_tokens, reasoning_tokens, cost_usd, ttft_ms, gen_ms, tps, data_source,"
      "created_ms) VALUES(77,'tu_bf618',?1,?2,?3,?4,'dev_desktop_win','agy','m1',0,10,5,0,0,0,"
      "0.01,100,200,10.0,'acp',1700000000000);",
      &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, pstC->i64ProjID);
  (void)dm_db_bind_int64(pstS, 2, pstC->i64ConvID);
  (void)dm_db_bind_int64(pstS, 3, pstC->i64BotID);
  (void)dm_db_bind_int64(pstS, 4, pstC->i64TaskID);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  if (DM_OK != iRc)
    return iRc;
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO acct_budget(scope_type, scope_id, period, warn_usd, block_usd,"
                   "warn_tokens, enabled, updated_ms) VALUES('project',?1,'monthly',5.0,10.0,0,1,"
                   "1700000000000);",
                   &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, pstC->i64ProjID);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  if (DM_OK != iRc)
    return iRc;
  iRc = usage_sync_usage_serialize_db(pstDb, "tu_bf618", &pcU);
  if (DM_OK == iRc)
  {
    char acBdgUid[64];
    (void)snprintf(acBdgUid, sizeof(acBdgUid), "project:%lld:monthly", (long long)pstC->i64ProjID);
    iRc = usage_sync_budget_serialize_db(pstDb, acBdgUid, &pcB);
  }
  if ((DM_OK == iRc) && (NULL != pcU) && (NULL != pcB))
  {
    size_t uNeed = strlen(pcU) + strlen(pcB) + 64u;
    pstC->pcOutJson = (char *)dm_malloc_tag(uNeed, DM_MEM_TAG_SCENARIO);
    if (NULL != pstC->pcOutJson)
      (void)snprintf(pstC->pcOutJson, uNeed, "{\"u\":%s,\"b\":%s}", pcU, pcB);
  }
  if (NULL != pcU)
    dm_free_tag(pcU);
  if (NULL != pcB)
    dm_free_tag(pcB);
  if (DM_OK == iRc)
  {
    bf__sync_entity_st *pstPEnt = sync__find_entity("task_pause");
    char acBotScope[32];
    char acBotUidKey[64];
    (void)snprintf(acBotScope, sizeof(acBotScope), "%lld", (long long)pstC->i64BotID);
    (void)snprintf(acBotUidKey, sizeof(acBotUidKey), "bot:%s", acBotScope);
    if ((NULL != pstPEnt) && (NULL != pstPEnt->stReg.pfSerialize) &&
        (DM_OK == dm_db_prep(pstDb,
                             "INSERT OR REPLACE INTO task_pause(scope_type, scope_id, proj_id,"
                             "reason, paused_ms) VALUES('bot',?1,?2,'paused',1700000000000);",
                             &pstS)))
    {
      (void)dm_db_bind_text(pstS, 1, acBotScope, -1);
      (void)dm_db_bind_int64(pstS, 2, pstC->i64ProjID);
      iRc = dm_db_step(pstS);
      dm_db_finalize(pstS);
      if (DM_OK == iRc)
        iRc = pstPEnt->stReg.pfSerialize(pstDb, acBotUidKey, &pstC->pcPauseJson,
                                         pstPEnt->stReg.pvCtx);
    }
  }
  return iRc;
}

static int bf618_usage_apply_and_probe_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf618_db_job_ctx_st *pstC = (bf618_db_job_ctx_st *)pvUser;
  dm_json_doc_t *pstDoc = dm_json_read(pstC->pcJson, strlen(pstC->pcJson), 65536u, NULL);
  const dm_json_val_t *pstR = NULL;
  dm_stmt_st *pstS = NULL;
  const char *pcUStart = NULL;
  const char *pcBStart = NULL;
  int iRc = DM_OK;

  if (NULL == pstDoc)
    return DM_INVALID;
  pstR = dm_json_doc_root(pstDoc);
  (void)pstR;
  dm_json_doc_free(pstDoc);

  pcUStart = strstr(pstC->pcJson, "\"u\":");
  pcBStart = strstr(pstC->pcJson, ",\"b\":");
  if ((NULL == pcUStart) || (NULL == pcBStart))
    return DM_INVALID;
  {
    size_t uULen = (size_t)(pcBStart - (pcUStart + 4u));
    size_t uBLen = strlen(pcBStart + 5u);
    char *pcU = (char *)dm_malloc_tag(uULen + 1u, DM_MEM_TAG_SCENARIO);
    char *pcB = (char *)dm_malloc_tag(uBLen + 1u, DM_MEM_TAG_SCENARIO);
    if ((NULL == pcU) || (NULL == pcB))
    {
      if (NULL != pcU)
        dm_free_tag(pcU);
      if (NULL != pcB)
        dm_free_tag(pcB);
      return DM_ALLOC;
    }
    memcpy(pcU, pcUStart + 4u, uULen);
    pcU[uULen] = '\0';
    memcpy(pcB, pcBStart + 5u, uBLen);
    if ((uBLen > 0u) && ('}' == pcB[uBLen - 1u]))
      pcB[uBLen - 1u] = '\0';
    else
      pcB[uBLen] = '\0';
    iRc = usage_sync_usage_apply_db(pstDb, "tu_bf618", pcU);
    if (DM_OK == iRc)
      iRc = usage_sync_budget_apply_db(pstDb, "project:2:monthly", pcB);
    dm_free_tag(pcU);
    dm_free_tag(pcB);
  }
  if ((DM_OK == iRc) &&
      (DM_OK == dm_db_prep(pstDb,
                           "SELECT proj_id, conv_id, bot_id, task_id FROM acct_usage "
                           "WHERE turn_uid='tu_bf618';",
                           &pstS)))
  {
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      pstC->i64UsageProjOut = dm_db_col_int64(pstS, 0);
      pstC->i64UsageConvOut = dm_db_col_int64(pstS, 1);
      pstC->i64UsageBotOut = dm_db_col_int64(pstS, 2);
      pstC->i64UsageTaskOut = dm_db_col_int64(pstS, 3);
    }
    dm_db_finalize(pstS);
  }
  if ((DM_OK == iRc) &&
      (DM_OK == dm_db_prep(pstDb,
                           "SELECT scope_id FROM acct_budget WHERE scope_type='project' "
                           "AND period='monthly';",
                           &pstS)))
  {
    if (DM_DB_ROW == dm_db_step(pstS))
      pstC->i64BudgetScopeOut = dm_db_col_int64(pstS, 0);
    dm_db_finalize(pstS);
  }
  if ((DM_OK == iRc) && (NULL != pstC->pcPauseJson))
  {
    bf__sync_entity_st *pstPEnt = sync__find_entity("task_pause");
    if ((NULL != pstPEnt) && (NULL != pstPEnt->stReg.pfApply))
    {
      iRc = pstPEnt->stReg.pfApply(pstDb, "bot:16", pstC->pcPauseJson, pstPEnt->stReg.pvCtx);
      if ((DM_OK == iRc) &&
          (DM_OK ==
           dm_db_prep(pstDb, "SELECT scope_id FROM task_pause WHERE scope_type='bot';", &pstS)))
      {
        if (DM_DB_ROW == dm_db_step(pstS))
          bf_str_copy(pstC->acPauseScopeOut, sizeof(pstC->acPauseScopeOut),
                      dm_db_col_text(pstS, 0));
        dm_db_finalize(pstS);
      }
      if (DM_OK == iRc)
      {
        static const char s_acStageJson[] =
            "{\"scope_type\":\"stage\",\"scope_id\":\"2:dev\",\"proj_uid\":\"proj_bf618_e2e\","
            "\"reason\":\"freeze\",\"paused_ms\":1700000000000}";
        iRc = pstPEnt->stReg.pfApply(pstDb, "stage:2:dev", s_acStageJson, pstPEnt->stReg.pvCtx);
        if ((DM_OK == iRc) &&
            (DM_OK ==
             dm_db_prep(pstDb, "SELECT scope_id FROM task_pause WHERE scope_type='stage';", &pstS)))
        {
          if (DM_DB_ROW == dm_db_step(pstS))
            bf_str_copy(pstC->acPauseStageOut, sizeof(pstC->acPauseStageOut),
                        dm_db_col_text(pstS, 0));
          dm_db_finalize(pstS);
        }
      }
    }
  }
  return iRc;
}

extern bool_t bf_ws_sync_ref_proj_db(dm_db_st *pstDb, int iOp, int64 i64LocalID, const char *pcUid,
                                     char *pcUidOut, size_t uCap, int64 *pi64LocalIdOut);
extern bool_t bf_chat_sync_ref_db(dm_db_st *pstDb, bf_sync_ref_kind_et eKind, int iOp,
                                  int64 i64LocalID, const char *pcUid, char *pcUidOut, size_t uCap,
                                  int64 *pi64LocalIdOut);
extern bool_t bf_task_sync_ref_db(dm_db_st *pstDb, int iOp, int64 i64LocalID, const char *pcUid,
                                  char *pcUidOut, size_t uCap, int64 *pi64LocalIdOut);

static bool_t bf618__ref_op(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind, dm_in int iOp,
                            dm_in int64 i64Id, dm_in const char *pcUid, dm_out char *pcUidOut,
                            dm_in size_t uCap, dm_out int64 *pi64IdOut)
{
  if (BF_SYNC_REF_PROJ == eKind)
  {
    return bf_ws_sync_ref_proj_db(pstDb, iOp, i64Id, pcUid, pcUidOut, uCap, pi64IdOut);
  }
  if (BF_SYNC_REF_TASK == eKind)
  {
    return bf_task_sync_ref_db(pstDb, iOp, i64Id, pcUid, pcUidOut, uCap, pi64IdOut);
  }
  return bf_chat_sync_ref_db(pstDb, eKind, iOp, i64Id, pcUid, pcUidOut, uCap, pi64IdOut);
}

static bool_t bf618__ref_ready(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind)
{
  return bf618__ref_op(pstDb, eKind, 0, 0, NULL, NULL, 0u, NULL);
}

static bool_t bf618__ref_uid(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind,
                             dm_in int64 i64Id, dm_out char *pcUidOut, dm_in size_t uCap)
{
  return bf618__ref_op(pstDb, eKind, 1, i64Id, NULL, pcUidOut, uCap, NULL);
}

static bool_t bf618__ref_id(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind,
                            dm_in const char *pcUid, dm_out int64 *pi64IdOut)
{
  return bf618__ref_op(pstDb, eKind, 2, 0, pcUid, NULL, 0u, pi64IdOut);
}

static bool_t bf618__ref_exists(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind,
                                dm_in int64 i64Id)
{
  return bf618__ref_op(pstDb, eKind, 3, i64Id, NULL, NULL, 0u, NULL);
}

static const bf_sync_ref_resolver_vtbl_st g_stBf618RefRes = {bf618__ref_ready, bf618__ref_uid,
                                                             bf618__ref_id, bf618__ref_exists};

static void test_bf618_primary_answer_wakes_remote_origin(void)
{
  char acWinDir[320], acMacDir[320], acWinDb[384], acMacDb[384];
  bf_svc_sec_hooks_st stSecHooks;
  bf_sec_todo_req_st stReq;
  bf_push_presence_set_st stPresSet;
  bf_push_presence_st stPresOut;
  bf618_db_job_ctx_st stDbCtx;
  bf618_rpc_wait_st stRpcWait;
  char acTodoID[65] = "";
  char *pcWinToMacJson = NULL;
  char *pcUsagePairJson = NULL;
  char *pcPauseJson = NULL;
  char acWakeJson[1024] = "";
  bool_t bFoundWakeRpc = DM_FALSE;
  uint32 u32I = 0u;

  bf618_make_tmp_dir("win_rpc", acWinDir, sizeof(acWinDir));
  bf618_make_tmp_dir("mac_rpc", acMacDir, sizeof(acMacDir));
  (void)snprintf(acWinDb, sizeof(acWinDb), "%s/botflow.db", acWinDir);
  (void)snprintf(acMacDb, sizeof(acMacDb), "%s/botflow.db", acMacDir);

  /* === 1. Windows 发起 acp_perm + usage/budget 数据 (2, 11, 16, task=33) === */
  bf_svc_sec_set_ref_resolver(&g_stBf618RefRes);
  bf_svc_usage_set_ref_resolver(&g_stBf618RefRes);
  dm_set_init_phase(DM_TRUE);
  T_CHECK(DM_OK == dm_db_open(acWinDb));
  bf617_setup_node("dev_desktop_win");
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acWinDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  stSecHooks.pfTodoReply = bf618_win_on_todo_reply;
  T_CHECK(DM_OK == bf_svc_sec_init(&stSecHooks));
  bf_svc_sec_set_local_device_id("dev_desktop_win");
  T_CHECK(DM_OK == bf_svc_usage_init(NULL));
  T_CHECK(DM_OK == bf_biz_task_init_with_defaults(NULL, NULL));
  dm_set_init_phase(DM_FALSE);

  memset(&stDbCtx, 0, sizeof(stDbCtx));
  stDbCtx.iPending = 1;
  stDbCtx.i64ProjID = 2;
  stDbCtx.i64ConvID = 11;
  stDbCtx.i64BotID = 16;
  stDbCtx.i64TaskID = 33;
  T_CHECK(DM_OK == dm_db_submit(bf618_seed_db_job, bf618_on_db_done, &stDbCtx));
  bf618_pump_pending(&stDbCtx.iPending);
  T_CHECK(DM_OK == stDbCtx.iRc);

  memset(&stReq, 0, sizeof(stReq));
  stReq.eKind = BF_SEC_TODO_ACP_PERM;
  stReq.i64ProjID = 2;
  stReq.i64ConvID = 11;
  stReq.i64BotID = 16;
  stReq.i64TurnID = 55;
  stReq.u32ReplyLinkID = BF_SEC_REPLY_LINK_ACP_PERM;
  stReq.pcTitle = "MCP Tool botflow_chat_mem_get";
  stReq.pcScopePattern = "botflow_chat_mem_get";
  stReq.pcOptionsJson = "{\"tool\":\"botflow_chat_mem_get\"}";
  T_CHECK(DM_OK == gate_todo_open(&stReq, acTodoID, sizeof(acTodoID)));

  memset(&stDbCtx, 0, sizeof(stDbCtx));
  stDbCtx.iPending = 1;
  bf_str_copy(stDbCtx.acTodoID, sizeof(stDbCtx.acTodoID), acTodoID);
  T_CHECK(DM_OK == dm_db_submit(bf618_sec_ser_job, bf618_on_db_done, &stDbCtx));
  bf618_pump_pending(&stDbCtx.iPending);
  T_CHECK((DM_OK == stDbCtx.iRc) && (NULL != stDbCtx.pcOutJson));
  pcWinToMacJson = stDbCtx.pcOutJson;

  memset(&stDbCtx, 0, sizeof(stDbCtx));
  stDbCtx.iPending = 1;
  stDbCtx.i64ProjID = 2;
  stDbCtx.i64ConvID = 11;
  stDbCtx.i64BotID = 16;
  stDbCtx.i64TaskID = 33;
  T_CHECK(DM_OK == dm_db_submit(bf618_usage_seed_and_ser_job, bf618_on_db_done, &stDbCtx));
  bf618_pump_pending(&stDbCtx.iPending);
  T_CHECK((DM_OK == stDbCtx.iRc) && (NULL != stDbCtx.pcOutJson) && (NULL != stDbCtx.pcPauseJson));
  pcUsagePairJson = stDbCtx.pcOutJson;
  pcPauseJson = stDbCtx.pcPauseJson;

  bf_biz_task_fini();
  bf_svc_usage_fini();
  bf_svc_sec_fini();
  dm_db_close();
  bf617_teardown_node();

  /* === 2. Mac (Primary) 同步接收 (43432, 98369, 86896, task=777) 并直接点 sec.todo.answer === */
  dm_set_init_phase(DM_TRUE);
  T_CHECK(DM_OK == dm_db_open(acMacDb));
  bf617_setup_node("dev_mac_primary");
  T_CHECK(DM_OK == bf_svc_sync_transport_start(0u, NULL));
  bf617_register_peer("dev_desktop_win");
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acMacDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  T_CHECK(DM_OK == bf_svc_sec_init(&stSecHooks));
  bf_svc_sec_set_local_device_id("dev_mac_primary");
  T_CHECK(DM_OK == bf_svc_usage_init(NULL));
  T_CHECK(DM_OK == bf_biz_task_init_with_defaults(NULL, NULL));
  dm_set_init_phase(DM_FALSE);

  memset(&stDbCtx, 0, sizeof(stDbCtx));
  stDbCtx.iPending = 1;
  stDbCtx.i64ProjID = 43432;
  stDbCtx.i64ConvID = 98369;
  stDbCtx.i64BotID = 86896;
  stDbCtx.i64TaskID = 777;
  T_CHECK(DM_OK == dm_db_submit(bf618_seed_db_job, bf618_on_db_done, &stDbCtx));
  bf618_pump_pending(&stDbCtx.iPending);
  T_CHECK(DM_OK == stDbCtx.iRc);

  /* 验证 acct_usage & acct_budget & task_pause 异构库 UID 重映射 */
  memset(&stDbCtx, 0, sizeof(stDbCtx));
  stDbCtx.iPending = 1;
  stDbCtx.pcJson = pcUsagePairJson;
  stDbCtx.pcPauseJson = pcPauseJson;
  T_CHECK(DM_OK == dm_db_submit(bf618_usage_apply_and_probe_job, bf618_on_db_done, &stDbCtx));
  bf618_pump_pending(&stDbCtx.iPending);
  T_CHECK(DM_OK == stDbCtx.iRc);
  T_CHECK(43432 == stDbCtx.i64UsageProjOut);
  T_CHECK(98369 == stDbCtx.i64UsageConvOut);
  T_CHECK(86896 == stDbCtx.i64UsageBotOut);
  T_CHECK(777 == stDbCtx.i64UsageTaskOut);
  T_CHECK(43432 == stDbCtx.i64BudgetScopeOut);
  T_CHECK(0 == strcmp(stDbCtx.acPauseScopeOut, "86896"));
  T_CHECK(0 == strcmp(stDbCtx.acPauseStageOut, "43432:dev"));

  /* 同步 sec_gate_pending 到 Mac + 设置 Mac 远端 WAITING_USER 在席态 */
  memset(&stDbCtx, 0, sizeof(stDbCtx));
  stDbCtx.iPending = 1;
  bf_str_copy(stDbCtx.acTodoID, sizeof(stDbCtx.acTodoID), acTodoID);
  stDbCtx.pcJson = pcWinToMacJson;
  T_CHECK(DM_OK == dm_db_submit(bf618_sec_apply_job, bf618_on_db_done, &stDbCtx));
  bf618_pump_pending(&stDbCtx.iPending);
  T_CHECK(DM_OK == stDbCtx.iRc);
  bf_svc_sec_flush_synced_events();

  memset(&stPresSet, 0, sizeof(stPresSet));
  stPresSet.i64BotID = 86896;
  stPresSet.eState = BF_BOT_ST_WAITING_USER;
  stPresSet.i64ActiveConvID = 98369;
  stPresSet.pcExecDeviceID = "dev_desktop_win";
  stPresSet.pcWaitKind = "approval";
  stPresSet.pcWaitRefID = acTodoID;
  T_CHECK(DM_OK == push_presence_set_remote("dev_desktop_win", 0u, 1u, &stPresSet));

  g_stPeerTx.u32Count = 0u;
  {
    char acReq[384];
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"todo_id\":\"%s\",\"action\":\"allow_always\","
                   "\"answer_json\":\"{\\\"approved\\\":true}\",\"note\":\"mac ok\"}",
                   acTodoID);
    memset(&stRpcWait, 0, sizeof(stRpcWait));
    stRpcWait.iPending = 1;
    T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_SEC_TODO_ANSWER, acReq,
                                                     strlen(acReq), bf618_on_rpc_done, &stRpcWait));
    bf618_pump_pending(&stRpcWait.iPending);
    T_CHECK(DM_OK == stRpcWait.iRc);
    T_CHECK(NULL != strstr(stRpcWait.acResp, "\"ok\":true"));
  }

  /* 核验 Mac 远端在席无损离开 WAITING_USER -> THINKING，保留 exec_device_id=dev_desktop_win
   * 且未反推假 IDLE */
  memset(&stPresOut, 0, sizeof(stPresOut));
  T_CHECK(DM_OK == push_presence_get(86896, &stPresOut));
  T_CHECK(BF_BOT_ST_THINKING == stPresOut.eState);
  T_CHECK(0 == strcmp(stPresOut.acExecDeviceID, "dev_desktop_win"));
  T_CHECK(0u == bf617_count_peer_topic("dev_desktop_win", BF_TOPIC_BOT));

  /* 核验 Mac 主控立即向 Windows 发出 BF_RPC_DEV_SEC_TODO_PROXY_ANSWER 唤醒 RPC 且携带完整载荷 */
  for (u32I = 0u; u32I < g_stPeerTx.u32Count; u32I++)
  {
    if ((0 == strcmp(g_stPeerTx.astFrames[u32I].acDstPeer, "dev_desktop_win")) &&
        (BF_SYNC_RPC_OP_REQ == g_stPeerTx.astFrames[u32I].u16SubOp) &&
        (BF_RPC_DEV_SEC_TODO_PROXY_ANSWER == g_stPeerTx.astFrames[u32I].u32LinkID))
    {
      bFoundWakeRpc = DM_TRUE;
      bf_str_copy(acWakeJson, sizeof(acWakeJson), g_stPeerTx.astFrames[u32I].acJson);
      break;
    }
  }
  T_CHECK(DM_TRUE == bFoundWakeRpc);
  T_CHECK(NULL != strstr(acWakeJson, acTodoID));
  T_CHECK(NULL != strstr(acWakeJson, "\"action\":\"allow_always\""));
  T_CHECK(NULL != strstr(acWakeJson, "\"note\":\"mac ok\""));

  bf_svc_sync_transport_stop();
  bf_biz_task_fini();
  bf_svc_usage_fini();
  bf_svc_sec_fini();
  dm_db_close();
  bf617_teardown_node();

  /* === 3. 将 Mac 发出的唤醒 RPC 投递给 Windows：立即触发 pfTodoReply + sec_grant 落库且零回环 ===
   */
  g_u32Bf618WinReplyCalls = 0u;
  g_u32Bf618WinReplyLink = 0u;
  g_acBf618WinReplyAction[0] = '\0';
  g_acBf618WinReplyAnsJson[0] = '\0';

  dm_set_init_phase(DM_TRUE);
  T_CHECK(DM_OK == dm_db_open(acWinDb));
  bf617_setup_node("dev_desktop_win");
  T_CHECK(DM_OK == bf_svc_sync_transport_start(0u, NULL));
  bf617_register_peer("dev_mac_primary");
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acWinDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  stSecHooks.pfTodoReply = bf618_win_on_todo_reply;
  T_CHECK(DM_OK == bf_svc_sec_init(&stSecHooks));
  bf_svc_sec_set_local_device_id("dev_desktop_win");
  dm_set_init_phase(DM_FALSE);

  g_stPeerTx.u32Count = 0u;
  memset(&stRpcWait, 0, sizeof(stRpcWait));
  stRpcWait.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(
                       DM_ROLE_PEER, 0u, BF_RPC_DEV_SEC_TODO_PROXY_ANSWER, acWakeJson,
                       strlen(acWakeJson), bf618_on_rpc_done, &stRpcWait));
  bf618_pump_pending(&stRpcWait.iPending);
  T_CHECK(DM_OK == stRpcWait.iRc);
  T_CHECK(NULL != strstr(stRpcWait.acResp, "\"ok\":true"));
  T_CHECK(1u == g_u32Bf618WinReplyCalls);
  T_CHECK(0 == strcmp(g_acBf618WinReplyAction, "allow_always"));
  T_CHECK(DM_TRUE == gate_grant_match(2, 16, "botflow_chat_mem_get"));
  /* 零回环：Windows 是 origin_device_id，绝不再反向回发 PROXY_ANSWER 给 Mac */
  for (u32I = 0u; u32I < g_stPeerTx.u32Count; u32I++)
  {
    T_CHECK(BF_SYNC_RPC_OP_REQ != g_stPeerTx.astFrames[u32I].u16SubOp);
  }

  bf_svc_sync_transport_stop();
  bf_svc_sec_fini();
  bf_svc_sec_set_ref_resolver(NULL);
  bf_svc_usage_set_ref_resolver(NULL);
  dm_db_close();
  bf617_teardown_node();

  dm_free_tag(pcWinToMacJson);
  dm_free_tag(pcUsagePairJson);
  dm_free_tag(pcPauseJson);
  (void)dm_fs_rm_rf(acWinDir);
  (void)dm_fs_rm_rf(acMacDir);
  (void)printf(
      "[PASS] TC-BF618-07 primary sec.todo.answer wakes remote origin + usage/budget UID remap\n");
}

static void test_stream_phase_observer_desktop_and_mobile_ws_fanout(void)
{
  static const char s_acPhaseConnecting[] =
      "{\"kind\":\"phase\",\"conv_id\":201,\"bot_id\":101,\"turn_id\":909,\"msg_id\":777,"
      "\"conv_seq\":42,\"phase\":\"connecting\",\"started_at_ms\":1700000001000}";
  static const char s_acPhaseThinking[] =
      "{\"kind\":\"phase\",\"conv_id\":201,\"bot_id\":101,\"turn_id\":909,\"msg_id\":777,"
      "\"conv_seq\":42,\"phase\":\"thinking\",\"started_at_ms\":1700000001000}";
  static const char s_acMobHello[] =
      "{\"id\":2,\"method\":\"dm.hello\",\"params\":{\"role\":\"mobile\",\"token\":\"tok_bf617\"}}";
  cap_peer_frame_st astSaved[4];
  uint32 u32SavedCnt = 0u;
  uint32 u32I = 0u;
  uint8 au8Buf[128];

  /* 1. Exec node (dev_mac) emits kind:phase with non-zero turn_id/msg_id/conv_seq */
  bf617_setup_node("dev_mac");
  bf617_register_peer("dev_win");
  bf_chat__cache_upsert(101, "bot-uid-phase", 301, "dev_mac", 1, "agy");
  bf_chat__conv_cache_upsert(201, "conv-uid-phase");

  T_CHECK(DM_OK == push_emit(BF_TOPIC_TURN_STREAM, "turn_snapshot", s_acPhaseConnecting,
                             (uint32)strlen(s_acPhaseConnecting)));
  T_CHECK(DM_OK == push_emit(BF_TOPIC_TURN_STREAM, "turn_snapshot", s_acPhaseThinking,
                             (uint32)strlen(s_acPhaseThinking)));

  for (u32I = 0u; u32I < g_stPeerTx.u32Count; u32I++)
  {
    if ((0 == strcmp(g_stPeerTx.astFrames[u32I].acDstPeer, "dev_win")) && (u32SavedCnt < 4u))
    {
      astSaved[u32SavedCnt++] = g_stPeerTx.astFrames[u32I];
    }
  }
  T_CHECK(2u == u32SavedCnt);
  bf617_teardown_node();

  /* 2. Observer node (dev_win) with BOTH Desktop UI WS + Mobile WS connected */
  bf617_setup_node("dev_win");
  bf617_register_peer("dev_mac");
  bf617_mount_ui_ws(8810ULL);
  memcpy(au8Buf, s_acMobHello, sizeof(s_acMobHello));
  bf__rpc_handle_ws_msg(8811ULL, DM_FALSE, au8Buf, (uint32)(sizeof(s_acMobHello) - 1u),
                        bf617_mock_ui_ws_send, NULL);
  g_stUiWs.u32Count = 0u;

  bf_chat__cache_upsert(505, "bot-uid-phase", 707, "dev_mac", 1, "agy");
  bf_chat__conv_cache_upsert(606, "conv-uid-phase");

  for (u32I = 0u; u32I < u32SavedCnt; u32I++)
  {
    bf__rpc_peer_stream_on_sync_rx("dev_mac", BF_CHAN_ID_RPC, astSaved[u32I].u16TopicID,
                                   (const uint8 *)astSaved[u32I].acJson, astSaved[u32I].u32JsonLen,
                                   NULL);
  }

  /* Zero echo loop back to peers */
  T_CHECK(0u == g_stPeerTx.u32Count);
  /* 2 phase frames x 2 subscribers (Desktop UI WS + Mobile WS) = 4 delivered frames */
  T_CHECK(4u == g_stUiWs.u32Count);
  for (u32I = 0u; u32I < g_stUiWs.u32Count; u32I++)
  {
    const char *pcF = g_stUiWs.astFrames[u32I].acJson;
    T_CHECK(NULL == strstr(pcF, "_bf_"));
    T_CHECK(NULL != strstr(pcF, "\"kind\":\"phase\""));
    T_CHECK(NULL != strstr(pcF, "\"conv_id\":606"));
    T_CHECK(NULL != strstr(pcF, "\"bot_id\":505"));
    /* BF-638 P0-1 + BF-674 R3: turn_id/conv_seq 保持原值；msg_id 在从机 O(1) 恒置 0 避免异机自增 ID
     * 串行 */
    T_CHECK(NULL == strstr(pcF, "\"turn_id\":0"));
    T_CHECK(NULL != strstr(pcF, "\"msg_id\":0"));
    T_CHECK(NULL == strstr(pcF, "\"conv_seq\":0"));
  }
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[0].acJson, "\"phase\":\"connecting\""));
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[1].acJson, "\"phase\":\"connecting\""));
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[2].acJson, "\"phase\":\"thinking\""));
  T_CHECK(NULL != strstr(g_stUiWs.astFrames[3].acJson, "\"phase\":\"thinking\""));

  bf617_teardown_node();
  (void)printf("[PASS] TC-STREAM-PHASE observer phase fanout to Desktop+Mobile WS "
               "(turn_id/msg_id/conv_seq=0)\n");
}

int main(void)
{
  dm_set_loop_thread();
  dm_mem_tag_init();

  test_bf617_tx_broadcast_rx_remap_and_anti_loop();
  test_bf617_rturn_dedup_and_reconcile_no_echo();
  test_bf617_peer_authed_catchup_and_peer_lost_cleanup();
  test_bf617_observer_cancel_precision_and_in_rturn_guard();
  test_bf617_strict_uid_completeness_tx_rx_guard();
  test_bf618_primary_answer_wakes_remote_origin();
  test_stream_phase_observer_desktop_and_mobile_ws_fanout();

  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  T_CHECK(0 == dm_loop_close(dm_default_loop()));
  dm_mem_dump();
  T_CHECK(0u == dm_mem_leaked_bytes());
  (void)printf("[ALL PASS] test_bf617_peer_push (leaked_bytes=0)\n");
  return 0;
}
