/**
 ******************************************************************************
 * @file    test_bf638_w1a_rturn_peer_push.c
 * @brief   BF-638 W1-A 跨机 rturn 控制面与 peer_push 单测：
 *          1. Peer RX 无 bZero* 归零，完整保留 canonical UIDs（turn_uid/decision_uid/todo_id）；
 *          2. RTURN-GAP：rturn 发起端 connecting phase 经 push_emit 带 turn_uid 广播给观察端
 *             并排除 target exec device；
 *          3. P0-9：5929 chat.stream.resume 跨机单会话代理与 conv_id==0 多节点扇出重映射；
 *          4. P1-6：bf_cluster_rturn_cancel_async 等待远端 6423 ACK 才回调 pfDone；
 *             bf_cluster_rturn_steer 携带 turn_uid 与 bot_uid。
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_priv.h"
#include "biz/cluster/bf_biz_cluster_rturn_priv.h"
#include "biz/workspace/bf_biz_workspace_priv.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/sync/bf_wire_gen.h"

#include <dm.h>
#include <dm/frame.h>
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

typedef struct cap_tx
{
  uint32 u32Count;
  char aacDst[32][64];
  uint16 au16SubOp[32];
  uint32 au32ReqID[32];
  uint32 au32LinkID[32];
  char aacJson[32][2048];
} cap_tx_st;

static cap_tx_st g_stTx;

static uint32 rd_u32_be(dm_in const uint8 au8[4])
{
  return ((uint32)au8[0] << 24u) | ((uint32)au8[1] << 16u) | ((uint32)au8[2] << 8u) |
         (uint32)au8[3];
}

static void wr_u32_be(dm_out uint8 au8[4], dm_in uint32 u32V)
{
  au8[0] = (uint8)((u32V >> 24u) & 0xFFu);
  au8[1] = (uint8)((u32V >> 16u) & 0xFFu);
  au8[2] = (uint8)((u32V >> 8u) & 0xFFu);
  au8[3] = (uint8)(u32V & 0xFFu);
}

static int mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                        dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32PayLen = 0u;
  uint32 u32Off = 0u;
  uint32 u32Idx = 0u;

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
  pu8Pay = pu8Frame + DM_FRAME_HEAD;
  u32PayLen = stHead.u32Len;
  if ((u32PayLen < 10u) || (DM_FRAME_HEAD + u32PayLen > u32Len) || (g_stTx.u32Count >= 32u))
  {
    return DM_OK;
  }
  u32Off = 10u + (uint32)pu8Pay[8] + (uint32)pu8Pay[9];
  if (u32Off > u32PayLen)
  {
    return DM_OK;
  }
  u32Idx = g_stTx.u32Count++;
  bf_str_copy(g_stTx.aacDst[u32Idx], sizeof(g_stTx.aacDst[u32Idx]), pcPeerID);
  g_stTx.au16SubOp[u32Idx] = stHead.u.stNotify.u16TopicID;
  g_stTx.au32ReqID[u32Idx] = rd_u32_be(pu8Pay);
  g_stTx.au32LinkID[u32Idx] = rd_u32_be(pu8Pay + 4u);
  {
    uint32 u32JLen = u32PayLen - u32Off;
    if (u32JLen >= sizeof(g_stTx.aacJson[u32Idx]))
    {
      u32JLen = (uint32)(sizeof(g_stTx.aacJson[u32Idx]) - 1u);
    }
    memcpy(g_stTx.aacJson[u32Idx], pu8Pay + u32Off, u32JLen);
    g_stTx.aacJson[u32Idx][u32JLen] = '\0';
  }
  return DM_OK;
}

static void inject_rpc_resp(dm_in const char *pcFromPeer, dm_in const char *pcLocalDev,
                            dm_in uint32 u32ReqID, dm_in int iRespRc, dm_in const char *pcRespJson)
{
  size_t uSrcLen = strlen(pcFromPeer);
  size_t uDstLen = strlen(pcLocalDev);
  size_t uJLen = strlen(pcRespJson);
  size_t uPayLen = 10u + uSrcLen + uDstLen + uJLen;
  uint8 *pu8Pay = (uint8 *)dm_malloc_tag(uPayLen, DM_MEM_TAG_SCENARIO);

  T_CHECK(NULL != pu8Pay);
  wr_u32_be(pu8Pay, u32ReqID);
  wr_u32_be(pu8Pay + 4u, (uint32)(int32)iRespRc);
  pu8Pay[8] = (uint8)uSrcLen;
  pu8Pay[9] = (uint8)uDstLen;
  memcpy(pu8Pay + 10u, pcFromPeer, uSrcLen);
  memcpy(pu8Pay + 10u + uSrcLen, pcLocalDev, uDstLen);
  memcpy(pu8Pay + 10u + uSrcLen + uDstLen, pcRespJson, uJLen);
  sync__rpc_on_frame(pcFromPeer, BF_SYNC_RPC_OP_RESP, 0u, pu8Pay, (uint32)uPayLen);
  dm_free_tag(pu8Pay);
}

static int mock_get_active_stream(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                  dm_out char **ppcJsonOut, dm_out size_t *puLenOut,
                                  dm_io void *pvUser)
{
  const char *pcSrc = NULL;
  size_t uLen = 0u;
  char *pcDup = NULL;

  (void)i64BotID;
  (void)pvUser;
  if (601 == i64ConvID)
  {
    pcSrc =
        "{\"conv_id\":601,\"bot_id\":501,\"turn_uid\":\"tu_local_601\",\"text\":\"local single\"}";
  }
  else if (0 == i64ConvID)
  {
    pcSrc =
        "[{\"conv_id\":601,\"bot_id\":501,\"turn_uid\":\"tu_local_601\",\"text\":\"local arr\"}]";
  }
  else
  {
    return DM_NOT_FOUND;
  }
  uLen = strlen(pcSrc);
  pcDup = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcDup)
  {
    return DM_ALLOC;
  }
  memcpy(pcDup, pcSrc, uLen + 1u);
  *ppcJsonOut = pcDup;
  *puLenOut = uLen;
  return DM_OK;
}

static void setup_node_ex(dm_in const char *pcLocalDev, dm_in bool_t bMountActiveStream)
{
  bf_svc_sync_opt_st stSyncOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];

  memset(&g_stTx, 0, sizeof(g_stTx));
  memset(&g_stCluster, 0, sizeof(g_stCluster));
  g_stCluster.bInited = DM_TRUE;
  bf_str_copy(g_stCluster.stStatus.acLocalDeviceID, sizeof(g_stCluster.stStatus.acLocalDeviceID),
              pcLocalDev);
  g_stCluster.stStatus.eRole = BF_CROLE_PRIMARY;

  bf_svc_push_set_mono_ms(700000u);
  T_CHECK(DM_OK == bf_svc_push_init(NULL));

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = pcLocalDev;
  stSyncOpt.u32DebounceMs = 50u;
  T_CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  T_CHECK(DM_OK == bf_svc_sync_transport_start(0u, NULL));

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = pcLocalDev;
  stRpcOpt.pcAuthToken = "tok_w1a";
  if (DM_TRUE == bMountActiveStream)
  {
    stRpcOpt.pfGetActiveStream = mock_get_active_stream;
  }
  T_CHECK(DM_OK == bf_api_local_rpc_init(&stRpcOpt));

  memset(au8Pub, 0x33, sizeof(au8Pub));
  T_CHECK(DM_OK == sync_peer_register("dev_win", au8Pub, DM_TRUE, mock_peer_tx, NULL));
  sync_peer_set_authed("dev_win", DM_TRUE);
  T_CHECK(DM_OK == sync_peer_register("dev_ipad", au8Pub, DM_TRUE, mock_peer_tx, NULL));
  sync_peer_set_authed("dev_ipad", DM_TRUE);
}

static void setup_node(dm_in const char *pcLocalDev)
{
  setup_node_ex(pcLocalDev, DM_FALSE);
}

static void teardown_node(void)
{
  bf_svc_sync_transport_stop();
  bf_api_local_rpc_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  memset(&g_stBfChatMgr, 0, sizeof(g_stBfChatMgr));
  memset(&g_stWsMgr, 0, sizeof(g_stWsMgr));
  memset(&g_stCluster, 0, sizeof(g_stCluster));
}

typedef struct cancel_cb_state
{
  bool_t bCalled;
  uint32 u32Calls;
  int iRc;
} cancel_cb_state_st;

static void on_cancel_ack(dm_in int iRc, dm_io void *pvUser)
{
  cancel_cb_state_st *pstS = (cancel_cb_state_st *)pvUser;
  pstS->bCalled = DM_TRUE;
  pstS->u32Calls++;
  pstS->iRc = iRc;
}

typedef struct rpc_res_cap
{
  bool_t bDone;
  int iRc;
  char acJson[2048];
} rpc_res_cap_st;

static void on_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                        dm_io void *pvUser)
{
  rpc_res_cap_st *pstR = (rpc_res_cap_st *)pvUser;
  size_t uC = (uLen < (sizeof(pstR->acJson) - 1u)) ? uLen : (sizeof(pstR->acJson) - 1u);
  pstR->bDone = DM_TRUE;
  pstR->iRc = iRc;
  if ((NULL != pcJson) && (uC > 0u))
  {
    memcpy(pstR->acJson, pcJson, uC);
  }
  pstR->acJson[uC] = '\0';
}

static void test_rturn_cancel_async_and_steer_and_rturn_gap(void)
{
  bf_push_presence_set_st stSet;
  cancel_cb_state_st stCb;

  setup_node("dev_mac");
  bf_chat__cache_upsert(501, "bot-uid-501", 10, "dev_win", 1, "agy");
  bf_chat__conv_cache_upsert(601, "conv-uid-601");

  /* 模拟远端活跃在席（dev_win 正在运行 turn_uid=tu_remote_1） */
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 501;
  stSet.eState = BF_BOT_ST_STREAMING;
  stSet.i64ActiveConvID = 601;
  stSet.pcBotUID = "bot-uid-501";
  stSet.pcActiveConvUID = "conv-uid-601";
  stSet.pcActiveTurnUID = "tu_remote_1";
  stSet.pcExecDeviceID = "dev_win";
  T_CHECK(DM_OK == push_presence_set_remote("dev_win", 5000u, 1u, &stSet));

  /* 1. 对称 steer：观察端按 presence 远端路由发 6432 且携带 turn_uid + bot_uid */
  g_stTx.u32Count = 0u;
  T_CHECK(DM_OK ==
          bf_cluster_rturn_steer("tu_remote_1", 0, 501, "bot-uid-501", "steer hi", "[]", NULL));
  T_CHECK(1u == g_stTx.u32Count);
  T_CHECK(0 == strcmp(g_stTx.aacDst[0], "dev_win"));
  T_CHECK(6432u == g_stTx.au32LinkID[0]);
  T_CHECK(NULL != strstr(g_stTx.aacJson[0], "\"turn_uid\":\"tu_remote_1\""));
  T_CHECK(NULL != strstr(g_stTx.aacJson[0], "\"bot_uid\":\"bot-uid-501\""));

  /* 2. P1-6 ack-gated cancel_async：发送 6423 后未收到 ACK 前不触发回调，收到 ACK 后立即触发 */
  g_stTx.u32Count = 0u;
  memset(&stCb, 0, sizeof(stCb));
  T_CHECK(DM_OK == bf_cluster_rturn_cancel_async("tu_remote_1", 0, 501, "bot-uid-501",
                                                 on_cancel_ack, &stCb, NULL));
  T_CHECK(DM_FALSE == stCb.bCalled);
  T_CHECK(1u == g_stTx.u32Count);
  T_CHECK(6423u == g_stTx.au32LinkID[0]);
  T_CHECK(NULL != strstr(g_stTx.aacJson[0], "\"turn_uid\":\"tu_remote_1\""));
  inject_rpc_resp("dev_win", "dev_mac", g_stTx.au32ReqID[0], DM_OK, "{\"ok\":true}");
  T_CHECK(DM_TRUE == stCb.bCalled);
  T_CHECK(1u == stCb.u32Calls);
  T_CHECK(DM_OK == stCb.iRc);

  /* 3. P0-A DM 异步契约守卫：同步失败（未命中目标 / 对端离线）返回 !=DM_OK 时绝不调用 pfDone，
   *    且 g_astOutRTurns 槽位在收到 ACK 前绝不提前清空 */
  memset(&stCb, 0, sizeof(stCb));
  T_CHECK(DM_NOT_FOUND == bf_cluster_rturn_cancel_async("tu_missing", 0, 9999, "bot-missing",
                                                        on_cancel_ack, &stCb, NULL));
  T_CHECK(0u == stCb.u32Calls);

  memset(&g_astOutRTurns[0], 0, sizeof(g_astOutRTurns[0]));
  g_astOutRTurns[0].bUsed = DM_TRUE;
  g_astOutRTurns[0].i64TurnID = 777;
  g_astOutRTurns[0].i64ConvID = 601;
  g_astOutRTurns[0].i64BotID = 501;
  bf_str_copy(g_astOutRTurns[0].acTargetDev, sizeof(g_astOutRTurns[0].acTargetDev),
              "dev_offline_peer");
  bf_str_copy(g_astOutRTurns[0].acTurnUid, sizeof(g_astOutRTurns[0].acTurnUid), "tu_out_777");
  bf_str_copy(g_astOutRTurns[0].acBotUid, sizeof(g_astOutRTurns[0].acBotUid), "bot-uid-501");
  memset(&stCb, 0, sizeof(stCb));
  T_CHECK(DM_OK != bf_cluster_rturn_cancel_async("tu_out_777", 777, 501, "bot-uid-501",
                                                 on_cancel_ack, &stCb, NULL));
  T_CHECK(0u == stCb.u32Calls);
  T_CHECK(DM_TRUE == g_astOutRTurns[0].bUsed);

  /* 切换为在线对端 dev_win：返回 DM_OK 时槽位保留至 ACK 到达后再清理 */
  bf_str_copy(g_astOutRTurns[0].acTargetDev, sizeof(g_astOutRTurns[0].acTargetDev), "dev_win");
  g_stTx.u32Count = 0u;
  memset(&stCb, 0, sizeof(stCb));
  T_CHECK(DM_OK == bf_cluster_rturn_cancel_async("tu_out_777", 777, 501, "bot-uid-501",
                                                 on_cancel_ack, &stCb, NULL));
  T_CHECK(0u == stCb.u32Calls);
  T_CHECK(DM_TRUE == g_astOutRTurns[0].bUsed);
  inject_rpc_resp("dev_win", "dev_mac", g_stTx.au32ReqID[0], DM_OK, "{\"ok\":true}");
  T_CHECK(1u == stCb.u32Calls);
  T_CHECK(DM_OK == stCb.iRc);
  T_CHECK(DM_FALSE == g_astOutRTurns[0].bUsed);

  teardown_node();
  (void)printf("[PASS] TC-W1A-RTURN-01 ack-gated cancel_async, P0-A sync-fail 0-cb & steer\n");
}

static void test_5929_remote_stream_resume_proxy_and_fanout(void)
{
  bf_push_presence_set_st stSet;
  rpc_res_cap_st stRes;
  static const char s_acSingleReq[] = "{\"conv_id\":601,\"bot_id\":501}";
  static const char s_acFanoutReq[] = "{\"conv_id\":0}";

  setup_node("dev_mac");
  bf_chat__cache_upsert(501, "bot-uid-501", 10, "dev_win", 1, "agy");
  bf_chat__conv_cache_upsert(601, "conv-uid-601");

  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 501;
  stSet.eState = BF_BOT_ST_STREAMING;
  stSet.i64ActiveConvID = 601;
  stSet.pcBotUID = "bot-uid-501";
  stSet.pcActiveConvUID = "conv-uid-601";
  stSet.pcActiveTurnUID = "tu_5929_remote";
  stSet.pcExecDeviceID = "dev_win";
  T_CHECK(DM_OK == push_presence_set_remote("dev_win", 6000u, 1u, &stSet));

  /* 1. 单会话 5929 转发给 dev_win，并将远端 conv_id=99/bot_id=88 重映射为本机 601/501 保留 turn_uid
   */
  g_stTx.u32Count = 0u;
  memset(&stRes, 0, sizeof(stRes));
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_STREAM_RESUME,
                                                   s_acSingleReq, strlen(s_acSingleReq),
                                                   on_rpc_done, &stRes));
  T_CHECK(DM_FALSE == stRes.bDone);
  T_CHECK(1u == g_stTx.u32Count);
  T_CHECK(0 == strcmp(g_stTx.aacDst[0], "dev_win"));
  T_CHECK(BF_RPC_CHAT_STREAM_RESUME == g_stTx.au32LinkID[0]);
  T_CHECK(NULL != strstr(g_stTx.aacJson[0], "\"conv_uid\":\"conv-uid-601\""));

  inject_rpc_resp("dev_win", "dev_mac", g_stTx.au32ReqID[0], DM_OK,
                  "{\"active\":true,\"active_stream\":{\"conv_id\":99,\"bot_id\":88,"
                  "\"conv_uid\":\"conv-uid-601\",\"bot_uid\":\"bot-uid-501\","
                  "\"turn_uid\":\"tu_5929_remote\",\"text\":\"hello world\"}}");
  T_CHECK(DM_TRUE == stRes.bDone);
  T_CHECK(DM_OK == stRes.iRc);
  T_CHECK(NULL != strstr(stRes.acJson, "\"active\":true"));
  T_CHECK(NULL != strstr(stRes.acJson, "\"conv_id\":601"));
  T_CHECK(NULL != strstr(stRes.acJson, "\"bot_id\":501"));
  T_CHECK(NULL != strstr(stRes.acJson, "\"turn_uid\":\"tu_5929_remote\""));
  T_CHECK(NULL != strstr(stRes.acJson, "\"text\":\"hello world\""));

  /* 2. conv_id==0 全局扇出 5929 至忙碌远端节点：保留可映射项，丢弃未知 UID 与无 UID 外来项（P1-B）
   */
  g_stTx.u32Count = 0u;
  memset(&stRes, 0, sizeof(stRes));
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_STREAM_RESUME,
                                                   s_acFanoutReq, strlen(s_acFanoutReq),
                                                   on_rpc_done, &stRes));
  T_CHECK(DM_FALSE == stRes.bDone);
  T_CHECK(1u == g_stTx.u32Count);
  inject_rpc_resp("dev_win", "dev_mac", g_stTx.au32ReqID[0], DM_OK,
                  "{\"active_streams\":["
                  "{\"conv_id\":99,\"bot_id\":88,\"conv_uid\":\"conv-uid-601\","
                  "\"bot_uid\":\"bot-uid-501\",\"turn_uid\":\"tu_5929_remote\"},"
                  "{\"conv_id\":999,\"bot_id\":888,\"conv_uid\":\"unknown-conv\","
                  "\"bot_uid\":\"unknown-bot\",\"text\":\"drop_unmapped\"},"
                  "{\"conv_id\":777,\"bot_id\":666,\"text\":\"drop_nouid\"}]}");
  T_CHECK(DM_TRUE == stRes.bDone);
  T_CHECK(DM_OK == stRes.iRc);
  T_CHECK(NULL != strstr(stRes.acJson, "\"conv_id\":601"));
  T_CHECK(NULL != strstr(stRes.acJson, "\"bot_id\":501"));
  T_CHECK(NULL != strstr(stRes.acJson, "\"turn_uid\":\"tu_5929_remote\""));
  T_CHECK(NULL == strstr(stRes.acJson, "drop_unmapped"));
  T_CHECK(NULL == strstr(stRes.acJson, "drop_nouid"));
  {
    int iJErr = DM_OK;
    dm_json_doc_t *pstDoc = dm_json_read(stRes.acJson, strlen(stRes.acJson), 16384u, &iJErr);
    const dm_json_val_t *pstRoot = NULL;
    T_CHECK(NULL != pstDoc);
    pstRoot = dm_json_doc_root(pstDoc);
    T_CHECK(NULL != pstRoot);
    T_CHECK(601 == dm_json_int(pstRoot, "/active_streams/0/conv_id", 0));
    T_CHECK(501 == dm_json_int(pstRoot, "/active_streams/0/bot_id", 0));
    T_CHECK(0 == strcmp(dm_json_str(pstRoot, "/active_streams/0/turn_uid", ""), "tu_5929_remote"));
    /* 严格校验 active_streams 仅含 1 条（无索引 1/2，零 999/777/888/666 泄漏且防时间戳撞字） */
    T_CHECK(-1 == dm_json_int(pstRoot, "/active_streams/1/conv_id", -1));
    T_CHECK(-1 == dm_json_int(pstRoot, "/active_streams/1/bot_id", -1));
    T_CHECK(-1 == dm_json_int(pstRoot, "/active_streams/2/conv_id", -1));
    T_CHECK(-1 == dm_json_int(pstRoot, "/active_streams/2/bot_id", -1));
    dm_json_doc_free(pstDoc);
  }

  teardown_node();

  /* 3. P1-B 响应端自动补齐 conv_uid/bot_uid（不修改 agent_acp 目录） */
  setup_node_ex("dev_win", DM_TRUE);
  bf_chat__cache_upsert(501, "bot-uid-501", 10, "dev_win", 1, "agy");
  bf_chat__conv_cache_upsert(601, "conv-uid-601");

  memset(&stRes, 0, sizeof(stRes));
  {
    static const char s_acPeerSingle[] =
        "{\"conv_uid\":\"conv-uid-601\",\"bot_uid\":\"bot-uid-501\"}";
    T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_CHAT_STREAM_RESUME,
                                                     s_acPeerSingle, strlen(s_acPeerSingle),
                                                     on_rpc_done, &stRes));
    T_CHECK(DM_TRUE == stRes.bDone);
    T_CHECK(NULL != strstr(stRes.acJson, "\"conv_uid\":\"conv-uid-601\""));
    T_CHECK(NULL != strstr(stRes.acJson, "\"bot_uid\":\"bot-uid-501\""));
  }
  memset(&stRes, 0, sizeof(stRes));
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_CHAT_STREAM_RESUME,
                                                   s_acFanoutReq, strlen(s_acFanoutReq),
                                                   on_rpc_done, &stRes));
  T_CHECK(DM_TRUE == stRes.bDone);
  T_CHECK(NULL != strstr(stRes.acJson, "\"conv_uid\":\"conv-uid-601\""));
  T_CHECK(NULL != strstr(stRes.acJson, "\"bot_uid\":\"bot-uid-501\""));

  teardown_node();
  (void)printf("[PASS] TC-W1A-RTURN-02 5929 remote stream resume proxy, enrich & P1-B drop\n");
}

static void test_rturn_gap_spectator_broadcast(void)
{
  static const char s_acConnecting[] =
      "{\"kind\":\"phase\",\"conv_id\":601,\"bot_id\":501,\"turn_id\":888,"
      "\"turn_uid\":\"tu_gap_888\",\"msg_id\":0,\"conv_seq\":0,\"phase\":\"connecting\","
      "\"started_at_ms\":1700000000000}";
  uint32 u32I = 0u;
  uint32 u32ToIpad = 0u;
  uint32 u32ToWin = 0u;

  setup_node("dev_mac");
  bf_chat__cache_upsert(501, "bot-uid-501", 10, "dev_win", 1, "agy");
  bf_chat__conv_cache_upsert(601, "conv-uid-601");

  /* 注册正在发往 dev_win 的出站 rturn (turn_id=888, turn_uid=tu_gap_888) */
  memset(&g_astOutRTurns[0], 0, sizeof(g_astOutRTurns[0]));
  g_astOutRTurns[0].bUsed = DM_TRUE;
  g_astOutRTurns[0].i64TurnID = 888;
  g_astOutRTurns[0].i64ConvID = 601;
  g_astOutRTurns[0].i64BotID = 501;
  bf_str_copy(g_astOutRTurns[0].acTargetDev, sizeof(g_astOutRTurns[0].acTargetDev), "dev_win");
  bf_str_copy(g_astOutRTurns[0].acTurnUid, sizeof(g_astOutRTurns[0].acTurnUid), "tu_gap_888");
  bf_str_copy(g_astOutRTurns[0].acBotUid, sizeof(g_astOutRTurns[0].acBotUid), "bot-uid-501");

  g_stTx.u32Count = 0u;
  T_CHECK(DM_OK == push_emit(BF_TOPIC_TURN_STREAM, "turn_snapshot", s_acConnecting,
                             (uint32)strlen(s_acConnecting)));
  for (u32I = 0u; u32I < g_stTx.u32Count; u32I++)
  {
    if (0 == strcmp(g_stTx.aacDst[u32I], "dev_ipad"))
    {
      u32ToIpad++;
      T_CHECK(NULL != strstr(g_stTx.aacJson[u32I], "\"phase\":\"connecting\""));
      T_CHECK(NULL != strstr(g_stTx.aacJson[u32I], "\"turn_uid\":\"tu_gap_888\""));
    }
    else if (0 == strcmp(g_stTx.aacDst[u32I], "dev_win"))
    {
      u32ToWin++;
    }
  }
  T_CHECK(1u == u32ToIpad);
  T_CHECK(0u == u32ToWin);

  memset(&g_astOutRTurns[0], 0, sizeof(g_astOutRTurns[0]));
  teardown_node();
  (void)printf("[PASS] TC-W1A-RTURN-03 RTURN-GAP spectator connecting phase broadcast\n");
}

int main(void)
{
  dm_set_loop_thread();
  dm_mem_tag_init();
  test_rturn_cancel_async_and_steer_and_rturn_gap();
  test_5929_remote_stream_resume_proxy_and_fanout();
  test_rturn_gap_spectator_broadcast();
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  T_CHECK(0 == dm_loop_close(dm_default_loop()));
  dm_mem_dump();
  T_CHECK(0u == dm_mem_leaked_bytes());
  (void)printf("[ALL PASS] test_bf638_w1a_rturn_peer_push (leaked_bytes=0)\n");
  return 0;
}
