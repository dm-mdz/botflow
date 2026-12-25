/**
 ******************************************************************************
 * @file    test_bf640_multihost_quota_proxy.c
 * @brief   Track-640 C11 多机额度代理（4869/4880）单元测试：
 *          1. 本机 4869/4880 回显 device_id + offline:false；
 *          2. 4880 允许 DM_ROLE_MOBILE 与 DM_ROLE_PEER，4869 允许 DM_ROLE_PEER；
 *          3. 远端 target_device_id 经 Channel 2 转发并返回目标主机原始额度 JSON；
 *          4. target_device_id == local / 本机设备 ID 本地执行（0 环路、0 远端发帧）；
 *          5. 目标主机离线时立即返回结构化非阻塞 offline:true JSON（DM_OK）+ 0 字节泄漏。
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_priv.h"
#include "svc/catalog/bf_svc_catalog.h"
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

#define Q_CHECK(cond)                                                                              \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define Q_CHECK_EQ(a, b)                                                                           \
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

typedef struct quota_rpc_cap
{
  bool_t bDone;
  int iRc;
  char acJson[4096];
} quota_rpc_cap_st;

typedef struct quota_peer_cap
{
  uint32 u32TxCount;
  uint32 u32LastLinkID;
  uint32 u32LastReqID;
  char acLastPeer[64];
  char acLastReqJson[1024];
  bool_t bAutoReply;
  int iReplyRc;
  char acReplyJson[1024];
} quota_peer_cap_st;

static quota_peer_cap_st g_stPeerCap;

static uint32 q__get_u32_be(dm_in const uint8 au8[4])
{
  return ((uint32)au8[0] << 24u) | ((uint32)au8[1] << 16u) | ((uint32)au8[2] << 8u) |
         (uint32)au8[3];
}

static void q__put_u32_be(dm_out uint8 au8[4], dm_in uint32 u32V)
{
  au8[0] = (uint8)((u32V >> 24u) & 0xFFu);
  au8[1] = (uint8)((u32V >> 16u) & 0xFFu);
  au8[2] = (uint8)((u32V >> 8u) & 0xFFu);
  au8[3] = (uint8)(u32V & 0xFFu);
}

static void q__on_rpc_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                           dm_io void *pvUser)
{
  quota_rpc_cap_st *pstC = (quota_rpc_cap_st *)pvUser;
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

static void q__wait_done(dm_in const quota_rpc_cap_st *pstC)
{
  int iLim = 0;
  while ((DM_FALSE == pstC->bDone) && (iLim < 2000))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    iLim++;
  }
  Q_CHECK(DM_TRUE == pstC->bDone);
}

static void q__drain(void)
{
  int iI = 0;
  for (iI = 0; iI < 12; iI++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static int q__mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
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
  if ((DM_OK != dm_frame_get(pu8Frame, &stHead)) ||
      (BF_SYNC_RPC_OP_REQ != stHead.u.stNotify.u16TopicID))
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

  g_stPeerCap.u32TxCount++;
  g_stPeerCap.u32LastReqID = q__get_u32_be(pu8Pay);
  g_stPeerCap.u32LastLinkID = q__get_u32_be(pu8Pay + 4u);
  bf_str_copy(g_stPeerCap.acLastPeer, sizeof(g_stPeerCap.acLastPeer), pcPeerID);
  {
    size_t uJL = u32PayLen - u32Off;
    if (uJL >= sizeof(g_stPeerCap.acLastReqJson))
    {
      uJL = sizeof(g_stPeerCap.acLastReqJson) - 1u;
    }
    memcpy(g_stPeerCap.acLastReqJson, pu8Pay + u32Off, uJL);
    g_stPeerCap.acLastReqJson[uJL] = '\0';
  }

  if (DM_TRUE == g_stPeerCap.bAutoReply)
  {
    const char *pcSrc = pcPeerID;
    const char *pcDst = "dev-local-host";
    size_t uSL = strlen(pcSrc);
    size_t uDL = strlen(pcDst);
    size_t uRL = strlen(g_stPeerCap.acReplyJson);
    uint8 au8Resp[1536];
    uint32 u32RespPayLen = (uint32)(10u + uSL + uDL + uRL);

    Q_CHECK(u32RespPayLen <= sizeof(au8Resp));
    q__put_u32_be(au8Resp, g_stPeerCap.u32LastReqID);
    q__put_u32_be(au8Resp + 4u, (uint32)g_stPeerCap.iReplyRc);
    au8Resp[8] = (uint8)uSL;
    au8Resp[9] = (uint8)uDL;
    memcpy(au8Resp + 10u, pcSrc, uSL);
    memcpy(au8Resp + 10u + uSL, pcDst, uDL);
    memcpy(au8Resp + 10u + uSL + uDL, g_stPeerCap.acReplyJson, uRL);
    sync__rpc_on_frame(pcPeerID, BF_SYNC_RPC_OP_RESP, 0u, au8Resp, u32RespPayLen);
  }
  return DM_OK;
}

static void q__make_tmpdir(dm_out char *pcOut, dm_in size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8R[4];

  memset(acTmp, 0, sizeof(acTmp));
  Q_CHECK_EQ(dm_os_tmpdir(acTmp, &uLen), 0);
  memset(au8R, 0, sizeof(au8R));
  Q_CHECK_EQ(dm_crypto_random(au8R, sizeof(au8R)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf640_quota_%u_%02x%02x%02x%02x", acTmp, (unsigned)dm_os_getpid(),
                 (unsigned)au8R[0], (unsigned)au8R[1], (unsigned)au8R[2], (unsigned)au8R[3]);
  Q_CHECK_EQ(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

int main(void)
{
  char acDir[512];
  char acDb[576];
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  quota_rpc_cap_st stCap;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;

  q__make_tmpdir(acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/bf640.db", acDir);

  Q_CHECK_EQ(dm_db_open(acDb), DM_OK);
  dm_set_init_phase(DM_TRUE);
  Q_CHECK_EQ(bf_svc_push_init(NULL), DM_OK);
  Q_CHECK_EQ(bf_svc_sec_init(NULL), DM_OK);

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev-local-host";
  Q_CHECK_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);
  bf_svc_sync_set_epoch(1u, DM_TRUE);
  {
    bf_svc_sync_transport_hooks_st stTrH;
    memset(&stTrH, 0, sizeof(stTrH));
    stTrH.pfOnRpcReq = bf_api_local_rpc_on_peer_req;
    Q_CHECK_EQ(bf_svc_sync_transport_start(0u, &stTrH), DM_OK);
  }

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev-local-host";
  stClOpt.pcLocalName = "local-mac";
  Q_CHECK_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);

  Q_CHECK_EQ(bf_svc_usage_init(NULL), DM_OK);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcDataDir = acDir;
  stRpcOpt.pcLocalDeviceID = "dev-local-host";
  Q_CHECK_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* Register one online peer for remote forwarding tests */
  memset(&g_stPeerCap, 0, sizeof(g_stPeerCap));
  Q_CHECK_EQ(sync_peer_register("dev-remote-mac", NULL, DM_TRUE, q__mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev-remote-mac", DM_TRUE);

  /* 1. Local 4869 (R_DK & R_PR) returns local device_id + offline:false */
  memset(&stCap, 0, sizeof(stCap));
  {
    const char *pcReq = "{\"vendor\":\"codex\"}";
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_ACCT_QUOTA_GET, pcReq,
                                          strlen(pcReq), q__on_rpc_done, &stCap);
    q__wait_done(&stCap);
  }
  Q_CHECK_EQ(stCap.iRc, DM_OK);
  pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 4096u, NULL);
  Q_CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  Q_CHECK(0 == strcmp(dm_json_str(pstR, "/device_id", ""), "dev-local-host"));
  Q_CHECK(DM_FALSE == dm_json_bool(pstR, "/offline", DM_TRUE));
  dm_json_doc_free(pstDoc);

  /* 1b. 4869 accepts DM_ROLE_PEER */
  memset(&stCap, 0, sizeof(stCap));
  {
    const char *pcReq = "{\"vendor\":\"codex\",\"target_device_id\":\"dev-local-host\"}";
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_ACCT_QUOTA_GET, pcReq,
                                          strlen(pcReq), q__on_rpc_done, &stCap);
    q__wait_done(&stCap);
  }
  Q_CHECK_EQ(stCap.iRc, DM_OK);
  Q_CHECK_EQ(g_stPeerCap.u32TxCount, 0u); /* 0-loop: target == local executes locally */

  /* 2. Remote 4869 forwards via Channel 2 and returns target JSON verbatim */
  memset(&g_stPeerCap, 0, sizeof(g_stPeerCap));
  g_stPeerCap.bAutoReply = DM_TRUE;
  g_stPeerCap.iReplyRc = DM_OK;
  bf_str_copy(g_stPeerCap.acReplyJson, sizeof(g_stPeerCap.acReplyJson),
              "{\"device_id\":\"dev-remote-mac\",\"vendor\":\"agy\",\"supported\":true,"
              "\"valid\":true,\"offline\":false,\"remaining_ratio\":0.81,\"buckets\":[]}");
  memset(&stCap, 0, sizeof(stCap));
  {
    const char *pcReq = "{\"vendor\":\"agy\",\"target_device_id\":\"dev-remote-mac\"}";
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_ACCT_QUOTA_GET, pcReq,
                                          strlen(pcReq), q__on_rpc_done, &stCap);
    q__wait_done(&stCap);
  }
  Q_CHECK_EQ(stCap.iRc, DM_OK);
  Q_CHECK_EQ(g_stPeerCap.u32TxCount, 1u);
  Q_CHECK_EQ(g_stPeerCap.u32LastLinkID, BF_RPC_ACCT_QUOTA_GET);
  Q_CHECK(0 == strcmp(g_stPeerCap.acLastPeer, "dev-remote-mac"));
  pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 4096u, NULL);
  Q_CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  Q_CHECK(0 == strcmp(dm_json_str(pstR, "/device_id", ""), "dev-remote-mac"));
  Q_CHECK(DM_TRUE == dm_json_bool(pstR, "/valid", DM_FALSE));
  Q_CHECK(DM_FALSE == dm_json_bool(pstR, "/offline", DM_TRUE));
  dm_json_doc_free(pstDoc);

  /* 3. Remote 4880 (ACCT_QUOTA_PROBE) accepts DM_ROLE_MOBILE and forwards force=true */
  memset(&g_stPeerCap, 0, sizeof(g_stPeerCap));
  g_stPeerCap.bAutoReply = DM_TRUE;
  g_stPeerCap.iReplyRc = DM_OK;
  bf_str_copy(g_stPeerCap.acReplyJson, sizeof(g_stPeerCap.acReplyJson),
              "{\"device_id\":\"dev-remote-mac\",\"vendor\":\"claude\",\"supported\":true,"
              "\"valid\":true,\"offline\":false,\"data_source\":\"probe\",\"buckets\":[]}");
  memset(&stCap, 0, sizeof(stCap));
  {
    const char *pcReq = "{\"vendor\":\"claude\",\"target_device_id\":\"dev-remote-mac\"}";
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_MOBILE, 0u, BF_RPC_ACCT_QUOTA_PROBE, pcReq,
                                          strlen(pcReq), q__on_rpc_done, &stCap);
    q__wait_done(&stCap);
  }
  Q_CHECK_EQ(stCap.iRc, DM_OK);
  Q_CHECK_EQ(g_stPeerCap.u32TxCount, 1u);
  Q_CHECK_EQ(g_stPeerCap.u32LastLinkID, BF_RPC_ACCT_QUOTA_PROBE);
  Q_CHECK(NULL != strstr(g_stPeerCap.acLastReqJson, "\"force\":true"));
  pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 4096u, NULL);
  Q_CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  Q_CHECK(0 == strcmp(dm_json_str(pstR, "/device_id", ""), "dev-remote-mac"));
  Q_CHECK(0 == strcmp(dm_json_str(pstR, "/data_source", ""), "probe"));
  dm_json_doc_free(pstDoc);

  /* 4. Offline remote host returns structured non-blocking offline:true with DM_OK */
  memset(&g_stPeerCap, 0, sizeof(g_stPeerCap));
  memset(&stCap, 0, sizeof(stCap));
  {
    const char *pcReq = "{\"vendor\":\"agy\",\"target_device_id\":\"dev-offline-win\"}";
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_ACCT_QUOTA_GET, pcReq,
                                          strlen(pcReq), q__on_rpc_done, &stCap);
    q__wait_done(&stCap);
  }
  Q_CHECK_EQ(stCap.iRc, DM_OK);
  Q_CHECK_EQ(g_stPeerCap.u32TxCount, 0u);
  pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 4096u, NULL);
  Q_CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  Q_CHECK(0 == strcmp(dm_json_str(pstR, "/device_id", ""), "dev-offline-win"));
  Q_CHECK(DM_TRUE == dm_json_bool(pstR, "/offline", DM_FALSE));
  Q_CHECK(0 == strcmp(dm_json_str(pstR, "/data_source", ""), "offline"));
  Q_CHECK(0 == strcmp(dm_json_str(pstR, "/error_code", ""), "DEVICE_OFFLINE"));
  dm_json_doc_free(pstDoc);

  /* 5. Remote peer returns DM_NOT_FOUND -> structured offline:true */
  memset(&g_stPeerCap, 0, sizeof(g_stPeerCap));
  g_stPeerCap.bAutoReply = DM_TRUE;
  g_stPeerCap.iReplyRc = DM_NOT_FOUND;
  bf_str_copy(g_stPeerCap.acReplyJson, sizeof(g_stPeerCap.acReplyJson), "{}");
  memset(&stCap, 0, sizeof(stCap));
  {
    const char *pcReq = "{\"vendor\":\"agy\",\"target_device_id\":\"dev-remote-mac\"}";
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_ACCT_QUOTA_GET, pcReq,
                                          strlen(pcReq), q__on_rpc_done, &stCap);
    q__wait_done(&stCap);
  }
  Q_CHECK_EQ(stCap.iRc, DM_OK);
  pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 4096u, NULL);
  Q_CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  Q_CHECK(DM_TRUE == dm_json_bool(pstR, "/offline", DM_FALSE));
  Q_CHECK(0 == strcmp(dm_json_str(pstR, "/error_code", ""), "DEVICE_OFFLINE"));
  dm_json_doc_free(pstDoc);

  /* Clean teardown + 0B leak verification */
  bf_api_local_rpc_fini();
  bf_svc_usage_fini();
  bf_biz_cluster_fini();
  bf_svc_sync_transport_stop();
  bf_svc_sync_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  q__drain();
  dm_db_close();
  q__drain();
  (void)dm_fs_rm_rf(acDir);
  (void)dm_loop_close(dm_default_loop());

  Q_CHECK_EQ(dm_mem_leaked_bytes(), 0u);
  (void)printf("test_bf640_multihost_quota_proxy: ALL PASSED (leaked_bytes=0)\n");
  return 0;
}
