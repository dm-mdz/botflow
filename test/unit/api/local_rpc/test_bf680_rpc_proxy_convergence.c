/**
 ******************************************************************************
 * @file    test_bf680_rpc_proxy_convergence.c
 * @brief   BF-680 Slice 2 L4 bf__rpc_proxy_forward + local_rpc convergence CTest:
 *          1. TC-BF680-L4-01: explicit peer forward via Channel-2 loopback (0 hot logs);
 *          2. TC-BF680-L4-02: primary forward (pcTargetDevOpt=NULL) on Follower vs
 *             Standalone/Primary DM_UNSUPPORTED;
 *          3. TC-BF680-L4-03: sync+async errno parity (-209007 BF_CLUSTER_E_DEVICE_OFFLINE
 *             vs -207003 BF_CHAT_E_EXEC_OFFLINE) + structured remote JSON passthrough;
 *          4. TC-BF680-L4-04: P0-1 force_promote preserves bf_cluster_sync_remote_epoch()
 *             and PRIMARY_HANDOVER_FAIL DFX when offline;
 *          5. TC-BF680-L4-05: DM_FRAME_F_SENSITIVE wire flag preserved + 0 secret logging;
 *          6. TC-BF680-L4-06: P1-1 g_astRemoteTerms[32] (bWrapTermOpen) preserved + 0B leak.
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "api/local_rpc/bf_rpc_proxy_chat.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include <dm.h>
#include <dm/adapter.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*bf_dfx_log_sink_fn)(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                   dm_io void *pvUser);
extern void bf_dfx_log_set_sink(dm_in bf_dfx_log_sink_fn pfSink, dm_io void *pvUser);
extern int sync_peer_register(dm_in const char *pcPeerID, dm_in const uint8 *pu8Ed25519PubOpt,
                              dm_in bool_t bAllowlisted, dm_in bf_sync_peer_tx_fn pfTx,
                              dm_io void *pvUser);
extern void sync_peer_set_authed(dm_in const char *pcPeerID, dm_in bool_t bAuthed);
extern bool_t bf__rpc_try_proxy_chat_promote(dm_in uint32 u32Role, dm_in const char *pcReqJson,
                                             dm_in size_t uReqLen,
                                             dm_in const dm_json_val_t *pstRoot,
                                             dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                             dm_out int *piRcOut);

#define T680_CHECK(expr)                                                                           \
  do                                                                                               \
  {                                                                                                \
    if (!(expr))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

typedef struct t680_rpc_cap
{
  bool_t bDone;
  int iRc;
  char acJson[4096];
} t680_rpc_cap_st;

typedef struct t680_dfx_cap
{
  uint32 u32ProxyLines;
  bool_t bSawSecret;
  bool_t bSawHandoverFail;
  bool_t bSawTargetPeerOffline;
} t680_dfx_cap_st;

typedef struct t680_peer_wire
{
  uint32 u32ReqCount;
  uint32 u32LastLinkID;
  uint8 u8LastFlags;
  char acLastPeer[64];
  char acLastReq[512];
  int iReplyRc;
  char acReplyJson[1024];
  bool_t bReplyRawEmpty;
} t680_peer_wire_st;

static t680_dfx_cap_st g_stDfx;
static t680_peer_wire_st g_stWire;

static uint32 t680__get_u32_be(dm_in const uint8 au8[4])
{
  return ((uint32)au8[0] << 24u) | ((uint32)au8[1] << 16u) | ((uint32)au8[2] << 8u) |
         (uint32)au8[3];
}

static void t680__put_u32_be(dm_out uint8 au8[4], dm_in uint32 u32V)
{
  au8[0] = (uint8)((u32V >> 24u) & 0xFFu);
  au8[1] = (uint8)((u32V >> 16u) & 0xFFu);
  au8[2] = (uint8)((u32V >> 8u) & 0xFFu);
  au8[3] = (uint8)(u32V & 0xFFu);
}

static void t680__dfx_sink(dm_in dm_log_level_et eLevel, dm_in const char *pcLine, dm_io void *pvU)
{
  t680_dfx_cap_st *pstC = (t680_dfx_cap_st *)pvU;
  (void)eLevel;
  if ((NULL == pstC) || (NULL == pcLine))
  {
    return;
  }
  if (NULL != strstr(pcLine, "api.local_rpc.proxy"))
  {
    pstC->u32ProxyLines++;
  }
  if (NULL != strstr(pcLine, "SUPER_SECRET_KEY_BF680"))
  {
    pstC->bSawSecret = DM_TRUE;
  }
  if (NULL != strstr(pcLine, "PRIMARY_HANDOVER_FAIL"))
  {
    pstC->bSawHandoverFail = DM_TRUE;
    if (NULL != strstr(pcLine, "target_peer_offline"))
    {
      pstC->bSawTargetPeerOffline = DM_TRUE;
    }
  }
}

typedef struct t680_sql_job
{
  const char *pcSql;
  bool_t bDone;
  int iRc;
} t680_sql_job_st;

static int t680__sql_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  t680_sql_job_st *pstJ = (t680_sql_job_st *)pvU;
  return dm_db_exec(pstDb, pstJ->pcSql);
}

static void t680__sql_done(dm_in int iRc, dm_io void *pvU)
{
  t680_sql_job_st *pstJ = (t680_sql_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->bDone = DM_TRUE;
}

static void t680__exec_sql(dm_in const char *pcSql)
{
  t680_sql_job_st stJ = {pcSql, DM_FALSE, DM_OK};
  uint32 u32I = 0u;
  T680_CHECK(DM_OK == dm_db_submit(t680__sql_fn, t680__sql_done, &stJ));
  while ((DM_FALSE == stJ.bDone) && (u32I < 2000u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    u32I++;
  }
  T680_CHECK((DM_TRUE == stJ.bDone) && (DM_OK == stJ.iRc));
}

static void t680__wait_cap(dm_in const t680_rpc_cap_st *pstCap)
{
  uint32 u32I = 0u;
  while ((DM_FALSE == pstCap->bDone) && (u32I < 2000u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    u32I++;
  }
  T680_CHECK(DM_TRUE == pstCap->bDone);
}

static void t680__drain(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < 32u; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static void t680__on_rpc(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen, dm_io void *pvU)
{
  t680_rpc_cap_st *pstC = (t680_rpc_cap_st *)pvU;
  size_t uCopy = (uLen < sizeof(pstC->acJson)) ? uLen : (sizeof(pstC->acJson) - 1u);
  pstC->iRc = iRc;
  if ((NULL != pcJson) && (uCopy > 0u))
  {
    memcpy(pstC->acJson, pcJson, uCopy);
  }
  pstC->acJson[uCopy] = '\0';
  pstC->bDone = DM_TRUE;
}

static int t680__mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                              dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvU)
{
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32PayLen = 0u;
  (void)pvU;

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
  if ((BF_SYNC_RPC_OP_REQ == stHead.u.stNotify.u16TopicID) && (u32PayLen >= 10u))
  {
    uint32 u32ReqID = t680__get_u32_be(pu8Pay);
    uint32 u32LinkID = t680__get_u32_be(pu8Pay + 4u);
    uint32 u32Off = 10u + (uint32)pu8Pay[8] + (uint32)pu8Pay[9];
    size_t uReqLen = (u32PayLen > u32Off) ? (size_t)(u32PayLen - u32Off) : 0u;
    size_t uCopy = (uReqLen < sizeof(g_stWire.acLastReq)) ? uReqLen : (sizeof(g_stWire.acLastReq) - 1u);
    size_t uReplyLen = (DM_TRUE == g_stWire.bReplyRawEmpty) ? 0u : strlen(g_stWire.acReplyJson);
    size_t uRespPayLen = 10u + uReplyLen;
    uint8 *pu8Resp = NULL;

    g_stWire.u32ReqCount++;
    g_stWire.u32LastLinkID = u32LinkID;
    g_stWire.u8LastFlags = stHead.u8Flag;
    bf_str_copy(g_stWire.acLastPeer, sizeof(g_stWire.acLastPeer), pcPeerID);
    if (uCopy > 0u)
    {
      memcpy(g_stWire.acLastReq, pu8Pay + u32Off, uCopy);
    }
    g_stWire.acLastReq[uCopy] = '\0';

    pu8Resp = (uint8 *)dm_calloc_tag(1u, uRespPayLen, DM_MEM_TAG_SCENARIO);
    T680_CHECK(NULL != pu8Resp);
    t680__put_u32_be(pu8Resp, u32ReqID);
    t680__put_u32_be(pu8Resp + 4u, (uint32)g_stWire.iReplyRc);
    pu8Resp[8] = 0u;
    pu8Resp[9] = 0u;
    if (uReplyLen > 0u)
    {
      memcpy(pu8Resp + 10u, g_stWire.acReplyJson, uReplyLen);
    }
    sync__rpc_on_frame(pcPeerID, BF_SYNC_RPC_OP_RESP, 0u, pu8Resp, (uint32)uRespPayLen);
    dm_free_tag(pu8Resp);
  }
  return DM_OK;
}

static int t680__mock_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                                dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvU)
{
  (void)u64ConnID;
  (void)u16TopicID;
  (void)pvJson;
  (void)u32Len;
  (void)pvU;
  return DM_OK;
}

int main(void)
{
  char acTmpDir[256];
  char acDbPath[320];
  size_t uTmpLen = sizeof(acTmpDir);
  bf_svc_push_hooks_st stPushHooks;
  bf_svc_sync_opt_st stSyncOpt;
  bf_svc_sync_transport_hooks_st stTrHooks;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_rpc_fwd_opt_st stOpt;
  t680_rpc_cap_st stCap;
  int iRc = DM_OK;

  memset(acTmpDir, 0, sizeof(acTmpDir));
  if ((0 != dm_os_tmpdir(acTmpDir, &uTmpLen)) || ('\0' == acTmpDir[0]))
  {
    bf_str_copy(acTmpDir, sizeof(acTmpDir), ".");
  }
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/bf_t3w3_bf680_slice2.db", acTmpDir);
  (void)remove(acDbPath);

  dm_set_loop_thread();
  memset(&g_stDfx, 0, sizeof(g_stDfx));
  memset(&g_stWire, 0, sizeof(g_stWire));
  bf_dfx_log_set_sink(t680__dfx_sink, &g_stDfx);

  dm_set_init_phase(DM_TRUE);
  T680_CHECK(DM_OK == dm_db_open(acDbPath));
  T680_CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = t680__mock_push_send;
  T680_CHECK(DM_OK == bf_svc_push_init(&stPushHooks));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_follower_a";
  T680_CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_follower_a";
  stClOpt.pcLocalName = "FollowerA";
  stClOpt.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stClOpt.eInitialRole = BF_CROLE_FOLLOWER_SYNCED;
  T680_CHECK(DM_OK == bf_biz_cluster_init(&stClOpt));
  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_follower_a";
  T680_CHECK(DM_OK == bf_api_local_rpc_init(&stRpcOpt));
  dm_set_init_phase(DM_FALSE);

  memset(&stTrHooks, 0, sizeof(stTrHooks));
  T680_CHECK(DM_OK == bf_svc_sync_transport_start(0u, &stTrHooks));
  T680_CHECK(DM_OK == sync_peer_register("dev_primary_b", NULL, DM_TRUE, t680__mock_peer_tx, NULL));
  sync_peer_set_authed("dev_primary_b", DM_TRUE);
  bf_svc_sync_set_epoch(2u, DM_FALSE);
  bf_svc_sync_set_primary("dev_primary_b");

  printf("[test_bf680_rpc_proxy_convergence] start\n");

  /* TC-BF680-L4-01: explicit peer forward + 0 hot-path logs */
  g_stWire.iReplyRc = DM_OK;
  g_stWire.bReplyRawEmpty = DM_FALSE;
  bf_str_copy(g_stWire.acReplyJson, sizeof(g_stWire.acReplyJson), "{\"ok\":true,\"peer\":\"b\"}");
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcTargetDevOpt = "dev_primary_b";
  stOpt.u32LinkID = BF_RPC_DEV_PRIMARY_HANDOVER;
  stOpt.pcReqJson = "{\"ping\":1}";
  stOpt.uReqLen = strlen(stOpt.pcReqJson);
  memset(&stCap, 0, sizeof(stCap));
  iRc = bf__rpc_proxy_forward(&stOpt, t680__on_rpc, &stCap);
  T680_CHECK((DM_OK == iRc) && (DM_TRUE == stCap.bDone) && (DM_OK == stCap.iRc));
  T680_CHECK(NULL != strstr(stCap.acJson, "\"peer\":\"b\""));
  T680_CHECK(0u == g_stDfx.u32ProxyLines);
  printf("  [PASS] TC-BF680-L4-01: explicit peer forward + 0 hot-path logs\n");

  /* TC-BF680-L4-02: primary forward (NULL target) on Follower vs Standalone DM_UNSUPPORTED */
  g_stWire.u32ReqCount = 0u;
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcTargetDevOpt = NULL;
  stOpt.u32LinkID = BF_RPC_CHAT_BOT_WORKER_RETIRE;
  stOpt.pcReqJson = "{\"bot_uid\":\"u1\"}";
  stOpt.uReqLen = strlen(stOpt.pcReqJson);
  memset(&stCap, 0, sizeof(stCap));
  iRc = bf__rpc_proxy_forward(&stOpt, t680__on_rpc, &stCap);
  T680_CHECK((DM_OK == iRc) && (1u == g_stWire.u32ReqCount));
  T680_CHECK(0 == strcmp(g_stWire.acLastPeer, "dev_primary_b"));

  /* Standalone (bIsPrimary=FALSE && primary==local) MUST return DM_UNSUPPORTED */
  bf_svc_sync_set_epoch(2u, DM_FALSE);
  bf_svc_sync_set_primary("dev_follower_a");
  memset(&stCap, 0, sizeof(stCap));
  iRc = bf__rpc_proxy_forward(&stOpt, t680__on_rpc, &stCap);
  T680_CHECK((DM_UNSUPPORTED == iRc) && (DM_TRUE == stCap.bDone) && (DM_UNSUPPORTED == stCap.iRc));
  bf_svc_sync_set_epoch(2u, DM_FALSE);
  bf_svc_sync_set_primary("dev_primary_b");
  printf("  [PASS] TC-BF680-L4-02: primary forward Follower vs Standalone DM_UNSUPPORTED\n");

  /* TC-BF680-L4-03: -209007 vs -207003 sync+async parity + structured JSON passthrough */
  sync_peer_set_authed("dev_primary_b", DM_FALSE);
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcTargetDevOpt = "dev_offline_x";
  stOpt.u32LinkID = BF_RPC_DEV_PRIMARY_HANDOVER;
  stOpt.pcReqJson = "{}";
  stOpt.uReqLen = 2u;
  stOpt.iOfflineErrOpt = BF_CLUSTER_E_DEVICE_OFFLINE;
  stOpt.pcOfflineMsgOpt = "primary device offline";
  memset(&stCap, 0, sizeof(stCap));
  iRc = bf__rpc_proxy_forward(&stOpt, t680__on_rpc, &stCap);
  T680_CHECK((BF_CLUSTER_E_DEVICE_OFFLINE == iRc) && (BF_CLUSTER_E_DEVICE_OFFLINE == stCap.iRc));

  /* chat_sess.c parity: offline -> -207003, async non-JSON err -> -207003, JSON err -> verbatim */
  stOpt.iOfflineErrOpt = BF_CHAT_E_EXEC_OFFLINE;
  stOpt.iAsyncTransportErrOpt = BF_CHAT_E_EXEC_OFFLINE;
  stOpt.pcOfflineMsgOpt = "remote exec device offline";
  stOpt.pcErrMsgOpt = "remote exec device unreachable";
  memset(&stCap, 0, sizeof(stCap));
  iRc = bf__rpc_proxy_forward(&stOpt, t680__on_rpc, &stCap);
  T680_CHECK((BF_CHAT_E_EXEC_OFFLINE == iRc) && (BF_CHAT_E_EXEC_OFFLINE == stCap.iRc));

  sync_peer_set_authed("dev_primary_b", DM_TRUE);
  stOpt.pcTargetDevOpt = "dev_primary_b";
  g_stWire.iReplyRc = DM_TIMEOUT;
  g_stWire.bReplyRawEmpty = DM_TRUE;
  memset(&stCap, 0, sizeof(stCap));
  iRc = bf__rpc_proxy_forward(&stOpt, t680__on_rpc, &stCap);
  T680_CHECK((DM_OK == iRc) && (DM_TRUE == stCap.bDone) && (BF_CHAT_E_EXEC_OFFLINE == stCap.iRc));

  /* worker.c parity: iAsyncTransportErrOpt=0 keeps raw async DM_TIMEOUT */
  stOpt.iAsyncTransportErrOpt = 0;
  memset(&stCap, 0, sizeof(stCap));
  iRc = bf__rpc_proxy_forward(&stOpt, t680__on_rpc, &stCap);
  T680_CHECK((DM_OK == iRc) && (DM_TRUE == stCap.bDone) && (DM_TIMEOUT == stCap.iRc));

  /* Structured remote JSON error passes verbatim even when iAsyncTransportErrOpt != 0 */
  stOpt.iAsyncTransportErrOpt = BF_CHAT_E_EXEC_OFFLINE;
  g_stWire.iReplyRc = DM_BUSY;
  g_stWire.bReplyRawEmpty = DM_FALSE;
  bf_str_copy(g_stWire.acReplyJson, sizeof(g_stWire.acReplyJson),
              "{\"ok\":false,\"error\":{\"code\":-100007,\"message\":\"bot busy\"}}");
  memset(&stCap, 0, sizeof(stCap));
  iRc = bf__rpc_proxy_forward(&stOpt, t680__on_rpc, &stCap);
  T680_CHECK((DM_OK == iRc) && (DM_BUSY == stCap.iRc));
  T680_CHECK(NULL != strstr(stCap.acJson, "bot busy"));
  printf("  [PASS] TC-BF680-L4-03: -209007 vs -207003 sync+async & structured JSON parity\n");

  /* TC-BF680-L4-04: P0-1 force_promote preserves bf_cluster_sync_remote_epoch + DFX */
  {
    bf_cluster_node_st stNode;
    bf_cluster_status_st stClSt;
    static const char s_acForceReq[] =
        "{\"target_device_id\":\"dev_primary_b\",\"force\":true}";
    static const char s_acOffReq[] =
        "{\"target_device_id\":\"dev_offline_c\",\"force\":true}";

    memset(&stNode, 0, sizeof(stNode));
    bf_str_copy(stNode.acDeviceID, sizeof(stNode.acDeviceID), "dev_primary_b");
    bf_str_copy(stNode.acName, sizeof(stNode.acName), "PrimaryB");
    stNode.u32RoleTier = BF_ROLE_TIER_DESKTOP;
    stNode.bOnline = DM_TRUE;
    T680_CHECK(DM_OK == bf_cluster_node_upsert(&stNode));
    bf_str_copy(stNode.acDeviceID, sizeof(stNode.acDeviceID), "dev_offline_c");
    bf_str_copy(stNode.acName, sizeof(stNode.acName), "OfflineC");
    stNode.bOnline = DM_TRUE;
    T680_CHECK(DM_OK == bf_cluster_node_upsert(&stNode));

    g_stWire.iReplyRc = DM_OK;
    g_stWire.bReplyRawEmpty = DM_FALSE;
    bf_str_copy(g_stWire.acReplyJson, sizeof(g_stWire.acReplyJson),
                "{\"ok\":true,\"cluster_epoch\":9}");
    memset(&stCap, 0, sizeof(stCap));
    iRc = bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_DEV_PRIMARY_PROMOTE, s_acForceReq,
                                          sizeof(s_acForceReq) - 1u, t680__on_rpc, &stCap);
    T680_CHECK((DM_OK == iRc) && (DM_TRUE == stCap.bDone) && (DM_OK == stCap.iRc));
    memset(&stClSt, 0, sizeof(stClSt));
    T680_CHECK(DM_OK == bf_cluster_status_get(&stClSt));
    T680_CHECK(9u == stClSt.u64ClusterEpoch);
    T680_CHECK(0 == strcmp(stClSt.acPrimaryDeviceID, "dev_primary_b"));

    sync_peer_set_authed("dev_primary_b", DM_FALSE);
    g_stDfx.bSawHandoverFail = DM_FALSE;
    g_stDfx.bSawTargetPeerOffline = DM_FALSE;
    memset(&stCap, 0, sizeof(stCap));
    iRc = bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_DEV_PRIMARY_PROMOTE, s_acOffReq,
                                          sizeof(s_acOffReq) - 1u, t680__on_rpc, &stCap);
    T680_CHECK((BF_CLUSTER_E_DEVICE_OFFLINE == stCap.iRc) && (DM_TRUE == g_stDfx.bSawHandoverFail));
    T680_CHECK(DM_TRUE == g_stDfx.bSawTargetPeerOffline);
    sync_peer_set_authed("dev_primary_b", DM_TRUE);
  }
  printf("  [PASS] TC-BF680-L4-04: force_promote preserves remote epoch sync + DFX\n");

  /* TC-BF680-L4-05: DM_FRAME_F_SENSITIVE wire flag preserved + 0 secret logging */
  g_stWire.u8LastFlags = 0u;
  g_stWire.iReplyRc = DM_OK;
  bf_str_copy(g_stWire.acReplyJson, sizeof(g_stWire.acReplyJson), "{\"ok\":true}");
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcTargetDevOpt = "dev_primary_b";
  stOpt.u32LinkID = BF_RPC_VOICE_ASR_CONFIG_SET;
  stOpt.u8FrameFlags = (uint8)DM_FRAME_F_SENSITIVE;
  stOpt.pcReqJson = "{\"api_key\":\"SUPER_SECRET_KEY_BF680\"}";
  stOpt.uReqLen = strlen(stOpt.pcReqJson);
  memset(&stCap, 0, sizeof(stCap));
  iRc = bf__rpc_proxy_forward(&stOpt, t680__on_rpc, &stCap);
  T680_CHECK((DM_OK == iRc) && (DM_OK == stCap.iRc));
  T680_CHECK(0u != (g_stWire.u8LastFlags & (uint8)DM_FRAME_F_SENSITIVE));
  T680_CHECK(DM_FALSE == g_stDfx.bSawSecret);
  printf("  [PASS] TC-BF680-L4-05: DM_FRAME_F_SENSITIVE preserved + 0 secret log leak\n");

  /* TC-BF680-L4-06: P1-1 g_astRemoteTerms[32] (bWrapTermOpen) preserved */
  {
    static const char s_acOpen[] = "{\"device_id\":\"dev_primary_b\",\"cols\":80,\"rows\":24}";
    dm_json_doc_t *pstD = dm_json_read(s_acOpen, sizeof(s_acOpen) - 1u, 4096u, NULL);
    int iOutRc = DM_OK;
    uint32 u32FoundPid = 0u;
    T680_CHECK(NULL != pstD);
    g_stWire.iReplyRc = DM_OK;
    bf_str_copy(g_stWire.acReplyJson, sizeof(g_stWire.acReplyJson),
                "{\"term_id\":42,\"pid\":1234}");
    memset(&stCap, 0, sizeof(stCap));
    T680_CHECK(DM_TRUE == bf__rpc_try_proxy_term(BF_RPC_TOOL_TERM_OPEN, s_acOpen,
                                                 sizeof(s_acOpen) - 1u, dm_json_doc_root(pstD),
                                                 t680__on_rpc, &stCap, &iOutRc));
    dm_json_doc_free(pstD);
    T680_CHECK((DM_OK == iOutRc) && (DM_OK == stCap.iRc));
    T680_CHECK(DM_TRUE == bf__rpc_peer_proxy_find_proxy_term("dev_primary_b", 42u, &u32FoundPid));
    T680_CHECK(u32FoundPid >= 65536u);
    bf__rpc_peer_proxy_on_peer_lost("dev_primary_b");
    T680_CHECK(DM_FALSE == bf__rpc_peer_proxy_find_proxy_term("dev_primary_b", 42u, &u32FoundPid));
  }
  printf("  [PASS] TC-BF680-L4-06: g_astRemoteTerms[32] bWrapTermOpen preserved\n");

  /* TC-BF680-L4-07: QA-BF680-P1-1 proxy_chat DM_UNSUPPORTED sync fallback + async STALE_EPOCH */
  {
    static const char s_acSendSync[] =
        "{\"conv_uid\":\"conv_u1\",\"bot_uid\":\"bot_u1\",\"text\":\"hello\"}";
    static const char s_acContSync[] = "{\"conv_uid\":\"conv_u1\",\"bot_uid\":\"bot_u1\"}";
    static const char s_acPromSync[] = "{\"conv_uid\":\"conv_u1\",\"msg_uid\":\"msg_u1\"}";
    static const char s_acSendAsync[] =
        "{\"conv_uid\":\"conv_u1\",\"bot_uid\":\"bot_u1\",\"text\":\"hi\",\"reply_to_msg_id\":7001}";
    static const char s_acPromAsync[] = "{\"conv_uid\":\"conv_u1\",\"msg_id\":7001}";
    dm_json_doc_t *pstD = NULL;
    int iOutRc = DM_OK;

    t680__exec_sql("CREATE TABLE IF NOT EXISTS chat_msg ("
                   "id INTEGER PRIMARY KEY, msg_uid TEXT);"
                   "INSERT OR REPLACE INTO chat_msg(id, msg_uid) VALUES(7001, 'msg_uid_7001');");

    /* Simulate L3/L2 role skew: L3 cluster=Follower(dev_primary_b), L2 sync=Primary */
    bf_svc_sync_set_epoch(10u, DM_TRUE);

    pstD = dm_json_read(s_acSendSync, sizeof(s_acSendSync) - 1u, 4096u, NULL);
    T680_CHECK(NULL != pstD);
    memset(&stCap, 0, sizeof(stCap));
    T680_CHECK(DM_FALSE == bf__rpc_try_proxy_chat_msg_send(DM_ROLE_UI, s_acSendSync,
                                                           sizeof(s_acSendSync) - 1u,
                                                           dm_json_doc_root(pstD), t680__on_rpc,
                                                           &stCap, &iOutRc));
    dm_json_doc_free(pstD);
    T680_CHECK((DM_OK == iOutRc) && (DM_FALSE == stCap.bDone));

    pstD = dm_json_read(s_acContSync, sizeof(s_acContSync) - 1u, 4096u, NULL);
    T680_CHECK(NULL != pstD);
    memset(&stCap, 0, sizeof(stCap));
    T680_CHECK(DM_FALSE == bf__rpc_try_proxy_chat_continue(DM_ROLE_UI, s_acContSync,
                                                           sizeof(s_acContSync) - 1u,
                                                           dm_json_doc_root(pstD), t680__on_rpc,
                                                           &stCap, &iOutRc));
    dm_json_doc_free(pstD);
    T680_CHECK((DM_OK == iOutRc) && (DM_FALSE == stCap.bDone));

    pstD = dm_json_read(s_acPromSync, sizeof(s_acPromSync) - 1u, 4096u, NULL);
    T680_CHECK(NULL != pstD);
    memset(&stCap, 0, sizeof(stCap));
    T680_CHECK(DM_FALSE == bf__rpc_try_proxy_chat_promote(DM_ROLE_UI, s_acPromSync,
                                                          sizeof(s_acPromSync) - 1u,
                                                          dm_json_doc_root(pstD), t680__on_rpc,
                                                          &stCap, &iOutRc));
    dm_json_doc_free(pstD);
    T680_CHECK((DM_OK == iOutRc) && (DM_FALSE == stCap.bDone));

    /* Async DB lookup paths MUST invoke pfDone with BF_CLUSTER_E_STALE_EPOCH (0 hang/leak) */
    pstD = dm_json_read(s_acSendAsync, sizeof(s_acSendAsync) - 1u, 4096u, NULL);
    T680_CHECK(NULL != pstD);
    memset(&stCap, 0, sizeof(stCap));
    T680_CHECK(DM_TRUE == bf__rpc_try_proxy_chat_msg_send(DM_ROLE_UI, s_acSendAsync,
                                                          sizeof(s_acSendAsync) - 1u,
                                                          dm_json_doc_root(pstD), t680__on_rpc,
                                                          &stCap, &iOutRc));
    dm_json_doc_free(pstD);
    T680_CHECK(DM_OK == iOutRc);
    t680__wait_cap(&stCap);
    T680_CHECK(BF_CLUSTER_E_STALE_EPOCH == stCap.iRc);

    pstD = dm_json_read(s_acPromAsync, sizeof(s_acPromAsync) - 1u, 4096u, NULL);
    T680_CHECK(NULL != pstD);
    memset(&stCap, 0, sizeof(stCap));
    T680_CHECK(DM_TRUE == bf__rpc_try_proxy_chat_promote(DM_ROLE_UI, s_acPromAsync,
                                                         sizeof(s_acPromAsync) - 1u,
                                                         dm_json_doc_root(pstD), t680__on_rpc,
                                                         &stCap, &iOutRc));
    dm_json_doc_free(pstD);
    T680_CHECK(DM_OK == iOutRc);
    t680__wait_cap(&stCap);
    T680_CHECK(BF_CLUSTER_E_STALE_EPOCH == stCap.iRc);

    bf_svc_sync_set_epoch(2u, DM_FALSE);
    bf_svc_sync_set_primary("dev_primary_b");
  }
  printf("  [PASS] TC-BF680-L4-07: proxy_chat DM_UNSUPPORTED sync fallback + async STALE_EPOCH\n");

  bf_svc_sync_transport_stop();
  t680__drain();
  bf_api_local_rpc_fini();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  t680__drain();
  (void)dm_loop_close(dm_default_loop());
  bf_dfx_log_set_sink(NULL, NULL);
  (void)remove(acDbPath);

  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
    T680_CHECK(0u == dm_mem_leaked_bytes());
  }
  printf("[test_bf680_rpc_proxy_convergence] ALL PASS (0B leaked)\n");
  return 0;
}
