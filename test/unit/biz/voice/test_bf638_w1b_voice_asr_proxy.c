/**
 ******************************************************************************
 * @file    test_bf638_w1b_voice_asr_proxy.c
 * @brief   BF-638 W1-B 语音 ASR 跨机代理（5720..5723）与 R-1 敏感帧标记端到端单测：
 *          1. Follower 5720/5721/5722/5723 透明转发至 Primary；
 *          2. 5721 在 Channel 2 发帧、星型中继转发及 bf_api_local_rpc_on_peer_req 端到端
 *             完整保留 DM_FRAME_F_SENSITIVE，且缺 0x04 立即拒收 BF_SEC_E_SENSITIVE_REQUIRED；
 *          3. Primary 离线时直接返回 BF_CLUSTER_E_DEVICE_OFFLINE（0 本地回退、0 泄漏）。
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_priv.h"
#include "biz/voice/bf_biz_voice_asr.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/sync/bf_wire_gen.h"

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

#define V_CHECK(cond)                                                                              \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define V_CHECK_EQ(a, b)                                                                           \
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

typedef struct voice_rpc_cap
{
  bool_t bDone;
  int iRc;
  char acJson[4096];
} voice_rpc_cap_st;

typedef struct voice_wire_cap
{
  uint32 u32TxCount;
  uint8 u8LastFlags;
  uint16 u16LastOpID;
  uint32 u32LastLinkID;
  uint32 u32LastReqID;
  char acLastPeer[64];
  bool_t bDeliverToPrimary;
  bool_t bRelayCaptureOnly;
  uint8 u8RelayedFlags;
  uint32 u32RelayCount;
  char acLastRespJson[2048];
  int iLastRespRc;
} voice_wire_cap_st;

static voice_wire_cap_st g_stWire;

static uint32 v__get_u32_be(dm_in const uint8 au8[4])
{
  return ((uint32)au8[0] << 24u) | ((uint32)au8[1] << 16u) | ((uint32)au8[2] << 8u) |
         (uint32)au8[3];
}

static void v__put_u32_be(dm_out uint8 au8[4], dm_in uint32 u32V)
{
  au8[0] = (uint8)((u32V >> 24u) & 0xFFu);
  au8[1] = (uint8)((u32V >> 16u) & 0xFFu);
  au8[2] = (uint8)((u32V >> 8u) & 0xFFu);
  au8[3] = (uint8)(u32V & 0xFFu);
}

static void v__on_rpc_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                           dm_io void *pvUser)
{
  voice_rpc_cap_st *pstC = (voice_rpc_cap_st *)pvUser;
  size_t uCopy = uRespLen;

  pstC->iRc = iRc;
  if (uCopy >= sizeof(pstC->acJson))
  {
    uCopy = sizeof(pstC->acJson) - 1u;
  }
  if ((NULL != pcRespJson) && (uCopy > 0u))
  {
    memcpy(pstC->acJson, pcRespJson, uCopy);
  }
  pstC->acJson[uCopy] = '\0';
  pstC->bDone = DM_TRUE;
}

static void v__drain(void)
{
  int iI = 0;
  for (iI = 0; iI < 12; iI++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static void v__wait_done(dm_in const voice_rpc_cap_st *pstC)
{
  int iLim = 0;
  while ((DM_FALSE == pstC->bDone) && (iLim < 2000))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    iLim++;
  }
  V_CHECK(DM_TRUE == pstC->bDone);
}

static int v__mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                           dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32PayLen = 0u;
  uint8 u8SrcLen = 0u;
  uint8 u8DstLen = 0u;
  uint32 u32Off = 0u;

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
  if ((u32PayLen < 10u) || ((DM_FRAME_HEAD + u32PayLen) > u32Len))
  {
    return DM_OK;
  }
  u8SrcLen = pu8Pay[8];
  u8DstLen = pu8Pay[9];
  u32Off = 10u + (uint32)u8SrcLen + (uint32)u8DstLen;
  if (u32Off > u32PayLen)
  {
    return DM_OK;
  }

  if (DM_TRUE == g_stWire.bRelayCaptureOnly)
  {
    g_stWire.u32RelayCount++;
    g_stWire.u8RelayedFlags = stHead.u8Flag;
    return DM_OK;
  }

  if (BF_SYNC_RPC_OP_REQ == stHead.u.stNotify.u16TopicID)
  {
    g_stWire.u32TxCount++;
    g_stWire.u8LastFlags = stHead.u8Flag;
    g_stWire.u16LastOpID = stHead.u.stNotify.u16TopicID;
    g_stWire.u32LastReqID = v__get_u32_be(pu8Pay);
    g_stWire.u32LastLinkID = v__get_u32_be(pu8Pay + 4u);
    bf_str_copy(g_stWire.acLastPeer, sizeof(g_stWire.acLastPeer), pcPeerID);

    if (DM_TRUE == g_stWire.bDeliverToPrimary)
    {
      /* Deliver wire frame straight into Primary RPC handler preserving u8Flag */
      bf_api_local_rpc_on_peer_req("dev-follower", g_stWire.u32LastReqID, g_stWire.u32LastLinkID,
                                   stHead.u8Flag, (const char *)(pu8Pay + u32Off),
                                   (size_t)(u32PayLen - u32Off), NULL);
    }
    else
    {
      const char *pcSrc = pcPeerID;
      const char *pcDst = "dev-follower";
      const char *pcReply =
          "{\"ok\":true,\"enabled\":true,\"mode\":\"local\",\"has_api_key\":true}";
      uint8 au8Resp[512];
      size_t uSL = strlen(pcSrc);
      size_t uDL = strlen(pcDst);
      size_t uRL = strlen(pcReply);
      uint32 u32RespLen = (uint32)(10u + uSL + uDL + uRL);
      v__put_u32_be(au8Resp, g_stWire.u32LastReqID);
      v__put_u32_be(au8Resp + 4u, (uint32)DM_OK);
      au8Resp[8] = (uint8)uSL;
      au8Resp[9] = (uint8)uDL;
      memcpy(au8Resp + 10u, pcSrc, uSL);
      memcpy(au8Resp + 10u + uSL, pcDst, uDL);
      memcpy(au8Resp + 10u + uSL + uDL, pcReply, uRL);
      sync__rpc_on_frame(pcPeerID, BF_SYNC_RPC_OP_RESP, 0u, au8Resp, u32RespLen);
    }
  }
  else if (BF_SYNC_RPC_OP_RESP == stHead.u.stNotify.u16TopicID)
  {
    /* Loop Primary's reply frame back to Follower's pending RPC table */
    sync__rpc_on_frame("dev-primary", BF_SYNC_RPC_OP_RESP, 0u, pu8Pay, u32PayLen);
  }
  return DM_OK;
}

static void v__make_tmpdir(dm_out char *pcOut, dm_in size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8R[4];

  memset(acTmp, 0, sizeof(acTmp));
  V_CHECK_EQ(dm_os_tmpdir(acTmp, &uLen), 0);
  memset(au8R, 0, sizeof(au8R));
  V_CHECK_EQ(dm_crypto_random(au8R, sizeof(au8R)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf638_voice_px_%u_%02x%02x%02x%02x", acTmp,
                 (unsigned)dm_os_getpid(), (unsigned)au8R[0], (unsigned)au8R[1], (unsigned)au8R[2],
                 (unsigned)au8R[3]);
  V_CHECK_EQ(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

int main(void)
{
  char acDir[512];
  char acDb[576];
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  voice_rpc_cap_st stCap;
  dm_json_doc_t *pstDoc = NULL;

  v__make_tmpdir(acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/voice_px.db", acDir);

  V_CHECK_EQ(dm_db_open(acDb), DM_OK);
  dm_set_init_phase(DM_TRUE);
  V_CHECK_EQ(bf_svc_push_init(NULL), DM_OK);
  V_CHECK_EQ(bf_svc_sec_init(NULL), DM_OK);

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev-follower";
  V_CHECK_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);
  bf_svc_sync_set_epoch(2u, DM_FALSE);
  bf_svc_sync_set_primary("dev-primary");
  {
    bf_svc_sync_transport_hooks_st stTrH;
    memset(&stTrH, 0, sizeof(stTrH));
    stTrH.pfOnRpcReq = bf_api_local_rpc_on_peer_req;
    V_CHECK_EQ(bf_svc_sync_transport_start(0u, &stTrH), DM_OK);
  }

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev-follower";
  stClOpt.pcLocalName = "follower-mac";
  V_CHECK_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);
  g_stCluster.stStatus.eRole = BF_CROLE_FOLLOWER_SYNCED;
  bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
              sizeof(g_stCluster.stStatus.acPrimaryDeviceID), "dev-primary");

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcDataDir = acDir;
  stRpcOpt.pcLocalDeviceID = "dev-follower";
  V_CHECK_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* Register authed Primary peer + reverse peer entry for Primary reply loopback */
  V_CHECK_EQ(sync_peer_register("dev-primary", NULL, DM_TRUE, v__mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev-primary", DM_TRUE);
  V_CHECK_EQ(sync_peer_register("dev-follower", NULL, DM_TRUE, v__mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev-follower", DM_TRUE);

  /* 1. Follower 5721 WITHOUT DM_FRAME_F_SENSITIVE fails fast with BF_SEC_E_SENSITIVE_REQUIRED */
  memset(&g_stWire, 0, sizeof(g_stWire));
  memset(&stCap, 0, sizeof(stCap));
  {
    const char *pcReq = "{\"enabled\":true,\"mode\":\"cloud\","
                        "\"endpoint_url\":\"https://api.openai.com/v1/audio/transcriptions\","
                        "\"api_key\":\"sk-test-secret-01\"}";
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_VOICE_ASR_CONFIG_SET, pcReq,
                                          strlen(pcReq), v__on_rpc_done, &stCap);
    v__wait_done(&stCap);
  }
  V_CHECK_EQ(stCap.iRc, BF_SEC_E_SENSITIVE_REQUIRED);
  V_CHECK_EQ(g_stWire.u32TxCount, 0u);

  /* 2. Follower 5721 WITH DM_FRAME_F_SENSITIVE preserves flag end-to-end into Primary handler */
  memset(&g_stWire, 0, sizeof(g_stWire));
  g_stWire.bDeliverToPrimary = DM_TRUE;
  memset(&stCap, 0, sizeof(stCap));
  {
    const char *pcReq = "{\"enabled\":true,\"mode\":\"cloud\","
                        "\"endpoint_url\":\"https://api.openai.com/v1/audio/transcriptions\","
                        "\"model\":\"whisper-1\",\"api_key\":\"sk-test-secret-e2e\"}";
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                          BF_RPC_VOICE_ASR_CONFIG_SET, pcReq, strlen(pcReq),
                                          v__on_rpc_done, &stCap);
    v__wait_done(&stCap);
  }
  V_CHECK_EQ(stCap.iRc, DM_OK);
  /* 1) Follower->Primary 5721 + 2) Primary->Follower 0x04 Vault replica (anti-loop: exact 2 tx) */
  V_CHECK_EQ(g_stWire.u32TxCount, 2u);
  V_CHECK_EQ(g_stWire.u32LastLinkID, BF_RPC_VOICE_ASR_CONFIG_SET);
  V_CHECK(0u != (g_stWire.u8LastFlags & (uint8)DM_FRAME_F_SENSITIVE));
  pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 4096u, NULL);
  V_CHECK(NULL != pstDoc);
  V_CHECK(DM_TRUE == dm_json_bool(dm_json_doc_root(pstDoc), "/has_api_key", DM_FALSE));
  V_CHECK(NULL != strstr(stCap.acJson, "\"proxy_candidates\""));
  V_CHECK(NULL == strstr(stCap.acJson, "sk-test-secret-e2e")); /* 0 plaintext echo */
  dm_json_doc_free(pstDoc);

  /* 3. Star-relay on Primary preserves DM_FRAME_F_SENSITIVE across hop (Follower-A -> Target) */
  bf_svc_sync_set_epoch(2u, DM_TRUE);
  bf_str_copy(g_stSync.acLocalDevID, sizeof(g_stSync.acLocalDevID), "dev-primary");
  V_CHECK_EQ(sync_peer_register("dev-target-b", NULL, DM_TRUE, v__mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev-target-b", DM_TRUE);
  memset(&g_stWire, 0, sizeof(g_stWire));
  g_stWire.bRelayCaptureOnly = DM_TRUE;
  {
    const char *pcSrc = "dev-follower-a";
    const char *pcDst = "dev-target-b";
    const char *pcBody = "{\"enabled\":true}";
    uint8 au8Pay[256];
    size_t uSL = strlen(pcSrc);
    size_t uDL = strlen(pcDst);
    size_t uBL = strlen(pcBody);
    v__put_u32_be(au8Pay, 77u);
    v__put_u32_be(au8Pay + 4u, BF_RPC_VOICE_ASR_CONFIG_SET);
    au8Pay[8] = (uint8)uSL;
    au8Pay[9] = (uint8)uDL;
    memcpy(au8Pay + 10u, pcSrc, uSL);
    memcpy(au8Pay + 10u + uSL, pcDst, uDL);
    memcpy(au8Pay + 10u + uSL + uDL, pcBody, uBL);
    sync__rpc_on_frame("dev-follower-a", BF_SYNC_RPC_OP_REQ, DM_FRAME_F_SENSITIVE, au8Pay,
                       (uint32)(10u + uSL + uDL + uBL));
  }
  V_CHECK_EQ(g_stWire.u32RelayCount, 1u);
  V_CHECK(0u != (g_stWire.u8RelayedFlags & (uint8)DM_FRAME_F_SENSITIVE));

  /* Restore Follower identity for 5720 / 5722 / 5723 proxy + offline tests */
  bf_svc_sync_set_epoch(2u, DM_FALSE);
  bf_str_copy(g_stSync.acLocalDevID, sizeof(g_stSync.acLocalDevID), "dev-follower");
  bf_svc_sync_set_primary("dev-primary");

  /* 4. Follower 5720 (synced local) + 5722 / 5723 proxy to Primary */
  {
    memset(&g_stWire, 0, sizeof(g_stWire));
    memset(&stCap, 0, sizeof(stCap));
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_VOICE_ASR_CONFIG_GET, "{}", 2u,
                                          v__on_rpc_done, &stCap);
    v__wait_done(&stCap);
    V_CHECK_EQ(stCap.iRc, DM_OK);
    V_CHECK(NULL != strstr(stCap.acJson, "\"proxy_candidates\""));
    V_CHECK(NULL != strstr(stCap.acJson, "\"active_proxy_device_id\""));
  }
  {
    static const uint32 s_au32Ids[2] = {BF_RPC_VOICE_ASR_TEST, BF_RPC_VOICE_ASR_TRANSCRIBE};
    const char *pcPrefPrimary = "{\"proxy_device_id\":\"dev-primary\"}";
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < 2u; u32I++)
    {
      memset(&g_stWire, 0, sizeof(g_stWire));
      memset(&stCap, 0, sizeof(stCap));
      (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, s_au32Ids[u32I], pcPrefPrimary,
                                            strlen(pcPrefPrimary), v__on_rpc_done, &stCap);
      v__wait_done(&stCap);
      V_CHECK_EQ(stCap.iRc, DM_OK);
      V_CHECK_EQ(g_stWire.u32TxCount, 1u);
      V_CHECK_EQ(g_stWire.u32LastLinkID, s_au32Ids[u32I]);
      V_CHECK(0 == strcmp(g_stWire.acLastPeer, "dev-primary"));
    }
  }

  /* 5. Offline Primary: pinned 5722/5723 fail fast with BF_CLUSTER_E_DEVICE_OFFLINE */
  sync_peer_disconnect("dev-primary");
  {
    const char *pcPin = "{\"proxy_device_id\":\"dev-primary\",\"proxy_policy\":\"pinned\"}";
    static const uint32 s_au32Ids[2] = {BF_RPC_VOICE_ASR_TEST, BF_RPC_VOICE_ASR_TRANSCRIBE};
    uint32 u32I = 0u;

    memset(&stCap, 0, sizeof(stCap));
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                          BF_RPC_VOICE_ASR_CONFIG_SET, pcPin, strlen(pcPin),
                                          v__on_rpc_done, &stCap);
    v__wait_done(&stCap);
    V_CHECK_EQ(stCap.iRc, DM_OK);

    for (u32I = 0u; u32I < 2u; u32I++)
    {
      memset(&stCap, 0, sizeof(stCap));
      (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, s_au32Ids[u32I], "{}", 2u,
                                            v__on_rpc_done, &stCap);
      v__wait_done(&stCap);
      V_CHECK_EQ(stCap.iRc, BF_CLUSTER_E_DEVICE_OFFLINE);
      V_CHECK(NULL != strstr(stCap.acJson, "\"proxy_candidates\""));
    }
  }

  /* Teardown + 0B leak check */
  bf_api_local_rpc_fini();
  bf_biz_cluster_fini();
  bf_svc_sync_transport_stop();
  bf_svc_sync_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  v__drain();
  dm_db_close();
  v__drain();
  (void)dm_fs_rm_rf(acDir);
  (void)dm_loop_close(dm_default_loop());

  V_CHECK_EQ(dm_mem_leaked_bytes(), 0u);
  (void)printf("test_bf638_w1b_voice_asr_proxy: ALL PASSED (leaked_bytes=0)\n");
  return 0;
}
