/**
 ******************************************************************************
 * @file    test_bf662_follower_proxy_and_liveness.c
 * @brief   BF-662(#27565/#33962) P0 从机写转发错误透传、BF-658 限频、dev_node 单属主
 *          与 DB->主线程无竞态合并、以及传输层/本机保活全场景单元测试（0B 泄漏）：
 *          - TC-BF662-01: 主设备真实业务错原样透传（禁伪报 primary unreachable）+ 同步 DM_BUSY
 *            保留 + 60s 内 10 次连续超时限频 <=5 条含 suppressed=N；
 *          - TC-BF662-02: 转发 JSON 严格剥离节点本地整数 ID，仅按 *_uid 跨机寻址；
 *          - TC-BF662-03: 第三方 M3 dev_node(online=0, harnesses="[]") 毒化防护 +
 *            /deleted==true 主线程安全排空 + 非属主 0 M3 广播；
 *          - TC-BF662-04: 数据帧 5s 联动保活不改 epoch + 本机 last_seen_ms 60s 节流本地落盘
 *            （0 M3 广播）。
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_proxy_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_priv.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/sync/bf_wire_gen.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*t662_dfx_sink_fn)(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                 dm_io void *pvUser);
extern void bf_dfx_log_set_mono_ms(dm_in uint64 u64NowMonoMs);
extern void bf_dfx_log_set_sink(dm_in t662_dfx_sink_fn pfSink, dm_io void *pvUser);

#define T662_CHECK(cond)                                                                           \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define T662_EQ(a, b)                                                                              \
  do                                                                                               \
  {                                                                                                \
    int64 _va = (int64)(a);                                                                        \
    int64 _vb = (int64)(b);                                                                        \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a,      \
                    (long long)_va, #b, (long long)_vb);                                           \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

typedef struct t662_dfx_cap
{
  uint32 u32ProxyFailCount;
  uint32 u32SuppressedCount;
  uint32 u32SyncBusyCount;
  uint32 u32BizErrCount;
} t662_dfx_cap_st;

static void t662__dfx_sink(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                           dm_io void *pvUser)
{
  t662_dfx_cap_st *pstC = (t662_dfx_cap_st *)pvUser;
  (void)eLevel;
  if ((NULL == pstC) || (NULL == pcLine))
  {
    return;
  }
  if (NULL != strstr(pcLine, "%%01RPC/4/CHAT_PROXY_FAIL(l):"))
  {
    pstC->u32ProxyFailCount++;
    if (NULL != strstr(pcLine, "suppressed="))
    {
      pstC->u32SuppressedCount++;
    }
    if (NULL != strstr(pcLine, "phase=sync_busy"))
    {
      pstC->u32SyncBusyCount++;
    }
    if (NULL != strstr(pcLine, "phase=biz_err"))
    {
      pstC->u32BizErrCount++;
    }
  }
}

typedef struct t662_rpc_cap
{
  bool_t bDone;
  int iRc;
  char acJson[1024];
} t662_rpc_cap_st;

static void t662__on_rpc_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                              dm_io void *pvUser)
{
  t662_rpc_cap_st *pstC = (t662_rpc_cap_st *)pvUser;
  size_t uCopy = uRespLen;

  if (NULL == pstC)
  {
    return;
  }
  pstC->bDone = DM_TRUE;
  pstC->iRc = iRc;
  if ((NULL != pcRespJson) && (uCopy > 0u))
  {
    if (uCopy >= sizeof(pstC->acJson))
    {
      uCopy = sizeof(pstC->acJson) - 1u;
    }
    memcpy(pstC->acJson, pcRespJson, uCopy);
    pstC->acJson[uCopy] = '\0';
  }
  else
  {
    pstC->acJson[0] = '\0';
  }
}

static void t662__drain(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < 30u; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
}

typedef struct t662_peer_wire
{
  uint32 u32RpcCalls;
  uint32 u32LastLinkID;
  char acLastBody[1024];
  bool_t bAutoReply;
  int iReplyRc;
  char acReplyJson[256];
  uint32 au32HeldReqIDs[128];
  uint32 u32HeldCount;
} t662_peer_wire_st;

static void t662__send_resp(dm_in const char *pcPeerID, dm_in uint32 u32ReqID, dm_in int iRc,
                            dm_in const char *pcJson)
{
  uint8 au8Resp[512];
  size_t uSrcL = strlen(pcPeerID);
  size_t uDstL = strlen(g_stSync.acLocalDevID);
  size_t uRLen = (NULL != pcJson) ? strlen(pcJson) : 0u;
  int32 i32Rc = (int32)iRc;

  au8Resp[0] = (uint8)((u32ReqID >> 24) & 0xFFu);
  au8Resp[1] = (uint8)((u32ReqID >> 16) & 0xFFu);
  au8Resp[2] = (uint8)((u32ReqID >> 8) & 0xFFu);
  au8Resp[3] = (uint8)(u32ReqID & 0xFFu);
  au8Resp[4] = (uint8)(((uint32)i32Rc >> 24) & 0xFFu);
  au8Resp[5] = (uint8)(((uint32)i32Rc >> 16) & 0xFFu);
  au8Resp[6] = (uint8)(((uint32)i32Rc >> 8) & 0xFFu);
  au8Resp[7] = (uint8)((uint32)i32Rc & 0xFFu);
  au8Resp[8] = (uint8)uSrcL;
  au8Resp[9] = (uint8)uDstL;
  memcpy(au8Resp + 10u, pcPeerID, uSrcL);
  memcpy(au8Resp + 10u + uSrcL, g_stSync.acLocalDevID, uDstL);
  if (uRLen > 0u)
  {
    memcpy(au8Resp + 10u + uSrcL + uDstL, pcJson, uRLen);
  }
  sync__rpc_on_frame(pcPeerID, BF_SYNC_RPC_OP_RESP, 0u, au8Resp,
                     (uint32)(10u + uSrcL + uDstL + uRLen));
}

static int t662__peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                         dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  t662_peer_wire_st *pstW = (t662_peer_wire_st *)pvUser;
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32ReqID = 0u;
  uint32 u32LinkID = 0u;
  size_t uBodyOff = 0u;
  size_t uBodyLen = 0u;

  if ((NULL == pstW) || (BF_CHAN_ID_RPC != u8ChanID) || (NULL == pu8Frame) ||
      (u32Len < DM_FRAME_HEAD))
  {
    return DM_OK;
  }
  memset(&stHead, 0, sizeof(stHead));
  if (DM_OK != dm_frame_get(pu8Frame, &stHead))
  {
    return DM_OK;
  }
  if ((BF_SYNC_RPC_OP_REQ != stHead.u.stNotify.u16TopicID) || (stHead.u32Len < 10u))
  {
    return DM_OK;
  }
  pu8Pay = pu8Frame + DM_FRAME_HEAD;
  u32ReqID = ((uint32)pu8Pay[0] << 24) | ((uint32)pu8Pay[1] << 16) | ((uint32)pu8Pay[2] << 8) |
             (uint32)pu8Pay[3];
  u32LinkID = ((uint32)pu8Pay[4] << 24) | ((uint32)pu8Pay[5] << 16) | ((uint32)pu8Pay[6] << 8) |
              (uint32)pu8Pay[7];
  uBodyOff = 10u + (size_t)pu8Pay[8] + (size_t)pu8Pay[9];
  if (uBodyOff > (size_t)stHead.u32Len)
  {
    return DM_OK;
  }
  uBodyLen = (size_t)stHead.u32Len - uBodyOff;
  if (uBodyLen >= sizeof(pstW->acLastBody))
  {
    uBodyLen = sizeof(pstW->acLastBody) - 1u;
  }
  pstW->u32RpcCalls++;
  pstW->u32LastLinkID = u32LinkID;
  memcpy(pstW->acLastBody, pu8Pay + uBodyOff, uBodyLen);
  pstW->acLastBody[uBodyLen] = '\0';

  if (DM_TRUE == pstW->bAutoReply)
  {
    t662__send_resp(pcPeerID, u32ReqID, pstW->iReplyRc, pstW->acReplyJson);
  }
  else if (pstW->u32HeldCount < (uint32)ARRAY_SIZE(pstW->au32HeldReqIDs))
  {
    pstW->au32HeldReqIDs[pstW->u32HeldCount++] = u32ReqID;
  }
  return DM_OK;
}

typedef struct t662_apply_job
{
  const char *pcDeltaJson;
  int iRc;
  uint32 u32Changed;
  int iPending;
} t662_apply_job_st;

static int t662__apply_delta_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  t662_apply_job_st *pstJ = (t662_apply_job_st *)pvUser;
  pstJ->iRc =
      sync_apply_delta_frame(pstDb, "dev_third_662", pstJ->pcDeltaJson, strlen(pstJ->pcDeltaJson));
  pstJ->u32Changed = g_stSync.u32LastDeltaChanged;
  return DM_OK;
}

static void t662__apply_delta_done(dm_in int iRc, dm_io void *pvUser)
{
  t662_apply_job_st *pstJ = (t662_apply_job_st *)pvUser;
  (void)iRc;
  pstJ->iPending = 0;
}

typedef struct t662_db_check
{
  const char *pcDevID;
  int iOnline;
  char acHarnesses[256];
  int64 i64LastSeenMs;
  bool_t bFound;
  int iPending;
} t662_db_check_st;

static int t662__db_check_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  t662_db_check_st *pstC = (t662_db_check_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT online, harnesses_json, last_seen_ms FROM dev_node "
                          "WHERE device_id=?1;",
                          &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pstC->pcDevID, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      pstC->bFound = DM_TRUE;
      pstC->iOnline = dm_db_col_int(pstS, 0);
      bf_str_copy(pstC->acHarnesses, sizeof(pstC->acHarnesses), dm_db_col_text(pstS, 1));
      pstC->i64LastSeenMs = dm_db_col_int64(pstS, 2);
    }
    dm_db_finalize(pstS);
  }
  return DM_OK;
}

static void t662__db_check_done(dm_in int iRc, dm_io void *pvUser)
{
  t662_db_check_st *pstC = (t662_db_check_st *)pvUser;
  (void)iRc;
  pstC->iPending = 0;
}

static void t662__noop_sync_cb(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                               dm_io void *pvUser)
{
  (void)iRc;
  (void)pcRespJson;
  (void)uRespLen;
  (void)pvUser;
}

static int64 g_i64WallMs = 1764820800000LL;
static uint64 g_u64MonoMs = 10000u;

static int64 t662__wall_ms(dm_io void *pvUser)
{
  (void)pvUser;
  return g_i64WallMs;
}

static uint64 t662__mono_ms(dm_io void *pvUser)
{
  (void)pvUser;
  return g_u64MonoMs;
}

int main(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[BF_TEST_DB_PATH_CAP + 64u];
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_cluster_node_st stNode;
  bf_cluster_status_st stCl;
  t662_peer_wire_st stWire;
  t662_dfx_cap_st stDfx;
  t662_rpc_cap_st stCap;
  uint32 u32I = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);

  T662_EQ(bf_test_db_fixture_make_dir("bf662", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf662.db", acDir);

  T662_EQ(dm_db_open(acDb), DM_OK);
  T662_EQ(bf_svc_sched_init(DM_FALSE, 1u), DM_OK);
  T662_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_desktop-win-01_662";
  T662_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_desktop-win-01_662";
  stClOpt.pcLocalName = "desktop-win-01";
  stClOpt.pcLocalOs = "windows";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stClOpt.eInitialRole = BF_CROLE_FOLLOWER_SYNCED;
  stClOpt.pfNowWallMs = t662__wall_ms;
  stClOpt.pfNowMonoMs = t662__mono_ms;
  T662_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  T662_EQ(bf_cluster_sync_transport_start(0u, NULL, NULL), DM_OK);
  T662_EQ(bf_cluster_sync_remote_epoch(5u, "dev_mac_662"), DM_OK);

  memset(&stNode, 0, sizeof(stNode));
  bf_str_copy(stNode.acDeviceID, sizeof(stNode.acDeviceID), "dev_mac_662");
  bf_str_copy(stNode.acName, sizeof(stNode.acName), "primary-mac-01");
  bf_str_copy(stNode.acOs, sizeof(stNode.acOs), "macos");
  bf_str_copy(stNode.acFormFactor, sizeof(stNode.acFormFactor), "desktop");
  bf_str_copy(stNode.acHarnessesJson, sizeof(stNode.acHarnessesJson),
              "[{\"vendor\":\"claude\",\"version\":\"1.0\"}]");
  stNode.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stNode.bOnline = DM_TRUE;
  stNode.i64UpdatedMs = g_i64WallMs;
  T662_EQ(bf_cluster_node_upsert(&stNode), DM_OK);
  t662__drain();

  memset(&stWire, 0, sizeof(stWire));
  stWire.bAutoReply = DM_TRUE;
  T662_EQ(sync_peer_register("dev_mac_662", NULL, DM_TRUE, t662__peer_tx, &stWire), DM_OK);
  sync_peer_set_authed("dev_mac_662", DM_TRUE);
  T662_CHECK(DM_TRUE == bf_svc_sync_is_direct_peer("dev_mac_662"));

  memset(&stDfx, 0, sizeof(stDfx));
  bf_dfx_log_set_mono_ms(100000u);
  bf_dfx_log_set_sink(t662__dfx_sink, &stDfx);

  /* ======================== TC-BF662-02 + TC-BF662-01a: 剥离本地整数 ID + 业务错原样透传
   * ======================== */
  {
    const char *pcReq = "{\"conv_id\":34,\"bot_id\":13,\"sender_bot_id\":99,"
                        "\"reply_to_msg_id\":7,\"reply_to\":7,"
                        "\"conv_uid\":\"conv-uid-662\",\"bot_uid\":\"bot-uid-662\","
                        "\"sender_bot_uid\":\"sbot-uid-99\",\"reply_to_msg_uid\":\"msg-uid-7\","
                        "\"text\":\"hello\"}";
    dm_json_doc_t *pstDoc = dm_json_read(pcReq, strlen(pcReq), 4096u, NULL);
    int iOutRc = DM_OK;

    T662_CHECK(NULL != pstDoc);
    stWire.iReplyRc = BF_CLUSTER_E_BOT_BUSY;
    bf_str_copy(stWire.acReplyJson, sizeof(stWire.acReplyJson),
                "{\"ok\":false,\"error\":\"bot_busy_real\"}");
    memset(&stCap, 0, sizeof(stCap));
    T662_CHECK(DM_TRUE == bf__rpc_try_proxy_chat_msg_send(DM_ROLE_UI, pcReq, strlen(pcReq),
                                                          dm_json_doc_root(pstDoc),
                                                          t662__on_rpc_done, &stCap, &iOutRc));
    T662_CHECK(DM_TRUE == stCap.bDone);
    T662_EQ(stCap.iRc, BF_CLUSTER_E_BOT_BUSY);
    T662_CHECK(NULL != strstr(stCap.acJson, "bot_busy_real"));
    T662_CHECK(NULL == strstr(stCap.acJson, "primary unreachable"));
    T662_CHECK(stDfx.u32BizErrCount >= 1u);

    /* TC-BF662-02: 严禁包含任何节点本地整数 ID，仅保留 *_uid 与 origin_device_id */
    T662_CHECK(NULL == strstr(stWire.acLastBody, "\"conv_id\""));
    T662_CHECK(NULL == strstr(stWire.acLastBody, "\"bot_id\""));
    T662_CHECK(NULL == strstr(stWire.acLastBody, "\"sender_bot_id\""));
    T662_CHECK(NULL == strstr(stWire.acLastBody, "\"reply_to_msg_id\""));
    T662_CHECK(NULL == strstr(stWire.acLastBody, "\"reply_to\""));
    T662_CHECK(NULL != strstr(stWire.acLastBody, "\"conv_uid\":\"conv-uid-662\""));
    T662_CHECK(NULL != strstr(stWire.acLastBody, "\"bot_uid\":\"bot-uid-662\""));
    T662_CHECK(NULL !=
               strstr(stWire.acLastBody, "\"origin_device_id\":\"dev_desktop-win-01_662\""));

    /* 旧主返回 DM_INVALID 真实 JSON 亦必须原样透传 */
    stWire.iReplyRc = DM_INVALID;
    bf_str_copy(stWire.acReplyJson, sizeof(stWire.acReplyJson),
                "{\"ok\":false,\"error\":\"conv_id required\"}");
    memset(&stCap, 0, sizeof(stCap));
    T662_CHECK(DM_TRUE == bf__rpc_try_proxy_chat_msg_send(DM_ROLE_MOBILE, pcReq, strlen(pcReq),
                                                          dm_json_doc_root(pstDoc),
                                                          t662__on_rpc_done, &stCap, &iOutRc));
    T662_EQ(stCap.iRc, DM_INVALID);
    T662_CHECK(NULL != strstr(stCap.acJson, "conv_id required"));
    T662_CHECK(NULL == strstr(stCap.acJson, "primary unreachable"));
    dm_json_doc_free(pstDoc);
  }

  /* ======================== TC-BF662-01b: 60s 限频 <=5 条 + suppressed=N ========================
   */
  {
    const char *pcReq =
        "{\"conv_uid\":\"conv-uid-662\",\"bot_uid\":\"bot-uid-662\",\"text\":\"x\"}";
    dm_json_doc_t *pstDoc = dm_json_read(pcReq, strlen(pcReq), 4096u, NULL);
    int iOutRc = DM_OK;

    T662_CHECK(NULL != pstDoc);
    stDfx.u32ProxyFailCount = 0u;
    stDfx.u32SuppressedCount = 0u;
    bf_dfx_log_set_mono_ms(200000u);
    stWire.iReplyRc = DM_TIMEOUT;
    stWire.acReplyJson[0] = '\0';
    for (u32I = 0u; u32I < 10u; u32I++)
    {
      memset(&stCap, 0, sizeof(stCap));
      T662_CHECK(DM_TRUE == bf__rpc_try_proxy_chat_msg_send(DM_ROLE_UI, pcReq, strlen(pcReq),
                                                            dm_json_doc_root(pstDoc),
                                                            t662__on_rpc_done, &stCap, &iOutRc));
      T662_EQ(stCap.iRc, BF_CLUSTER_E_DEVICE_OFFLINE);
      T662_CHECK(NULL != strstr(stCap.acJson, "primary unreachable"));
    }
    T662_CHECK(stDfx.u32ProxyFailCount <= 5u);

    bf_dfx_log_set_mono_ms(261000u);
    memset(&stCap, 0, sizeof(stCap));
    T662_CHECK(DM_TRUE == bf__rpc_try_proxy_chat_msg_send(DM_ROLE_UI, pcReq, strlen(pcReq),
                                                          dm_json_doc_root(pstDoc),
                                                          t662__on_rpc_done, &stCap, &iOutRc));
    T662_CHECK(stDfx.u32SuppressedCount >= 1u);

    /* ======================== TC-BF662-01c: 同步 DM_BUSY 保留（绝不伪装 OFFLINE）
     * ======================== */
    stWire.bAutoReply = DM_FALSE;
    stWire.u32HeldCount = 0u;
    for (u32I = 0u; u32I < 128u; u32I++)
    {
      if (DM_OK != bf_svc_sync_rpc_call("dev_mac_662", BF_RPC_CHAT_MSG_SEND, 0u, "{}", 2u, 5000u,
                                        t662__noop_sync_cb, NULL))
      {
        break;
      }
    }
    stDfx.u32SyncBusyCount = 0u;
    bf_dfx_log_set_mono_ms(330000u);
    memset(&stCap, 0, sizeof(stCap));
    T662_CHECK(DM_TRUE == bf__rpc_try_proxy_chat_msg_send(DM_ROLE_UI, pcReq, strlen(pcReq),
                                                          dm_json_doc_root(pstDoc),
                                                          t662__on_rpc_done, &stCap, &iOutRc));
    T662_EQ(iOutRc, DM_BUSY);
    T662_EQ(stCap.iRc, DM_BUSY);
    T662_CHECK(NULL != strstr(stCap.acJson, "sync rpc queue busy"));
    T662_CHECK(stDfx.u32SyncBusyCount >= 1u);

    for (u32I = 0u; u32I < stWire.u32HeldCount; u32I++)
    {
      t662__send_resp("dev_mac_662", stWire.au32HeldReqIDs[u32I], DM_OK, "{\"ok\":true}");
    }
    stWire.bAutoReply = DM_TRUE;
    dm_json_doc_free(pstDoc);
  }

  /* ======================== TC-BF662-03: 第三方 M3 dev_node 毒化防护 + /deleted 安全排空
   * ======================== */
  {
    const char *pcPoison =
        "{\"type\":\"delta\",\"epoch\":5,\"seq\":10,\"items\":["
        "{\"entity_type\":\"dev_node\",\"uid\":\"dev_mac_662\",\"op\":\"put\",\"payload\":{"
        "\"device_id\":\"dev_mac_662\",\"name\":\"primary-mac-01\",\"os\":\"macos\","
        "\"device_form_factor\":\"desktop\",\"role_tier\":20,\"is_metered\":0,\"online\":0,"
        "\"harnesses_json\":\"[]\",\"last_sync_seq\":9,\"updated_ms\":1764820999000}}]}";
    const char *pcGonePut =
        "{\"type\":\"delta\",\"epoch\":5,\"seq\":11,\"items\":["
        "{\"entity_type\":\"dev_node\",\"uid\":\"dev_gone_662\",\"op\":\"put\",\"payload\":{"
        "\"device_id\":\"dev_gone_662\",\"name\":\"TempNode\",\"os\":\"linux\","
        "\"device_form_factor\":\"desktop\",\"role_tier\":20,\"is_metered\":0,\"online\":1,"
        "\"harnesses_json\":\"[]\",\"last_sync_seq\":1,\"updated_ms\":1764820801000}}]}";
    const char *pcGoneDel =
        "{\"type\":\"delta\",\"epoch\":5,\"seq\":12,\"items\":["
        "{\"entity_type\":\"dev_node\",\"uid\":\"dev_gone_662\",\"op\":\"put\",\"payload\":{"
        "\"device_id\":\"dev_gone_662\",\"deleted\":true}}]}";
    t662_apply_job_st stApp;
    t662_db_check_st stChk;
    bf_cluster_node_st stGot;

    memset(&stApp, 0, sizeof(stApp));
    stApp.pcDeltaJson = pcPoison;
    stApp.iPending = 1;
    T662_EQ(dm_db_submit(t662__apply_delta_job, t662__apply_delta_done, &stApp), DM_OK);
    t662__drain();
    T662_EQ(stApp.iPending, 0);
    T662_EQ(stApp.iRc, DM_OK);
    bf_cluster_on_sync_applied("dev_node", 1u, NULL);

    /* 内存与 SQLite 均保持 online=1 且 harnesses_json 非空 */
    memset(&stGot, 0, sizeof(stGot));
    T662_EQ(bf_cluster_node_get("dev_mac_662", &stGot), DM_OK);
    T662_CHECK(DM_TRUE == stGot.bOnline);
    T662_CHECK(NULL != strstr(stGot.acHarnessesJson, "claude"));

    memset(&stChk, 0, sizeof(stChk));
    stChk.pcDevID = "dev_mac_662";
    stChk.iPending = 1;
    T662_EQ(dm_db_submit(t662__db_check_job, t662__db_check_done, &stChk), DM_OK);
    t662__drain();
    T662_CHECK(DM_TRUE == stChk.bFound);
    T662_EQ(stChk.iOnline, 1);
    T662_CHECK(NULL != strstr(stChk.acHarnesses, "claude"));

    /* /deleted==true 经 DB 线程入队 -> 主线程安全清槽 */
    memset(&stApp, 0, sizeof(stApp));
    stApp.pcDeltaJson = pcGonePut;
    stApp.iPending = 1;
    T662_EQ(dm_db_submit(t662__apply_delta_job, t662__apply_delta_done, &stApp), DM_OK);
    t662__drain();
    bf_cluster_on_sync_applied("dev_node", 1u, NULL);
    T662_EQ(bf_cluster_node_get("dev_gone_662", &stGot), DM_OK);

    memset(&stApp, 0, sizeof(stApp));
    stApp.pcDeltaJson = pcGoneDel;
    stApp.iPending = 1;
    T662_EQ(dm_db_submit(t662__apply_delta_job, t662__apply_delta_done, &stApp), DM_OK);
    t662__drain();
    bf_cluster_on_sync_applied("dev_node", 1u, NULL);
    T662_EQ(bf_cluster_node_get("dev_gone_662", &stGot), DM_NOT_FOUND);

    /* 非属主 mark_offline / heartbeat 不得入队 M3 dev_node 广播 */
    {
      uint32 u32Before = sync_dirty_count();
      T662_EQ(bf_cluster_node_mark_offline("dev_mac_662"), DM_OK);
      T662_EQ(sync_dirty_count(), u32Before);
      T662_EQ(bf_cluster_node_heartbeat("dev_mac_662", 1u, 0u), DM_OK);
      T662_EQ(sync_dirty_count(), u32Before);
    }
  }

  /* ======================== TC-BF662-04: 数据帧保活不改 epoch + 本机 last_seen_ms 60s 落盘
   * ======================== */
  {
    uint32 u32Before = sync_dirty_count();
    t662_db_check_st stChk;
    bf_cluster_node_st stGot;

    /* 模拟 50s 内仅靠数据帧 5s 节流保活（无单独 HB 帧）：每 5s 刷新 heartbeat，不掉线且 epoch=5
     * 不变 */
    for (u32I = 0u; u32I < 10u; u32I++)
    {
      g_i64WallMs += 5000LL;
      g_u64MonoMs += 5000u;
      T662_EQ(bf_cluster_node_heartbeat("dev_mac_662", 1u, 0u), DM_OK);
      T662_EQ(bf_cluster_watchdog_tick(g_i64WallMs, g_u64MonoMs), DM_OK);
      T662_EQ(bf_cluster_node_get("dev_mac_662", &stGot), DM_OK);
      T662_CHECK(DM_TRUE == stGot.bOnline);
    }
    T662_EQ(bf_cluster_status_get(&stCl), DM_OK);
    T662_EQ(stCl.u64ClusterEpoch, 5u);

    /* 再推进 +20s（累计 +70s >= 60s），验证本机 last_seen_ms 节流落盘到本地 SQLite 且 0 M3 广播 */
    g_i64WallMs += 20000LL;
    g_u64MonoMs += 20000u;
    T662_EQ(bf_cluster_watchdog_tick(g_i64WallMs, g_u64MonoMs), DM_OK);
    t662__drain();
    T662_EQ(sync_dirty_count(), u32Before);

    memset(&stChk, 0, sizeof(stChk));
    stChk.pcDevID = "dev_desktop-win-01_662";
    stChk.iPending = 1;
    T662_EQ(dm_db_submit(t662__db_check_job, t662__db_check_done, &stChk), DM_OK);
    t662__drain();
    T662_CHECK(DM_TRUE == stChk.bFound);
    T662_EQ(stChk.i64LastSeenMs, g_i64WallMs);
  }

  bf_dfx_log_set_sink(NULL, NULL);
  bf_dfx_log_set_mono_ms(0u);
  sync_peer_remove("dev_mac_662");
  t662__drain();
  bf_biz_cluster_fini();
  bf_svc_sync_transport_stop();
  t662__drain();
  dm_db_close();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  t662__drain();
  (void)dm_fs_rm_rf(acDir);
  T662_EQ(dm_loop_close(dm_default_loop()), 0);
  T662_EQ(dm_mem_leaked_bytes(), 0u);
  (void)printf("[PASS] test_bf662_follower_proxy_and_liveness (TC-BF662-01..04, leaked_bytes=0)\n");
  return 0;
}
