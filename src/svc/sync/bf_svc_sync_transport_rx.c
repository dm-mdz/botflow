/**
 ******************************************************************************
 * @file    bf_svc_sync_transport_rx.c
 * @brief   M3 同步传输层 HELLO 互认、心跳与 TCP 帧 RX 状态机（自 bf_svc_sync_transport.c 拆出）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.sync.tr"

#include "bf_svc_sync_dfx.h"
#include "bf_svc_sync_transport_priv.h"

#include <stdio.h>
#include <string.h>

int sync__tr_send_hello(dm_io bf__sync_conn_st *pstC)
{
  bf_sync_hello_info_st stInfo;
  uint8 au8Rand[16];
  char acNonce[33];
  char *pcRaw = NULL;
  size_t uLen = 0u;
  int iRc = DM_OK;

  if (NULL == g_stTr.stHooks.pfBuildHello)
  {
    return DM_LINK_ERR_STATE;
  }
  memset(au8Rand, 0, sizeof(au8Rand));
  (void)dm_crypto_random(au8Rand, sizeof(au8Rand));
  sync__tr_hex_encode(au8Rand, sizeof(au8Rand), acNonce);

  memset(&stInfo, 0, sizeof(stInfo));
  iRc = g_stTr.stHooks.pfBuildHello(acNonce, &stInfo, g_stTr.stHooks.pvUser);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = sync__tr_hello_build_json(&stInfo, g_stTr.u16ListenPort, &pcRaw, &uLen);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = sync__tr_send_framed_on_conn(pstC, BF_CHAN_ID_CTRL, BF_SYNC_OP_HELLO, 1u, pcRaw,
                                     (uint32)uLen);
  dm_json_free(pcRaw);
  if (DM_OK == iRc)
  {
    pstC->bHelloSent = DM_TRUE;
  }
  return iRc;
}

static void sync__tr_send_tombstones_req(dm_in const char *pcPeerID)
{
  static const char s_acReq[] = "{\"since_ms\":0,\"need_snapshot\":false,\"tombstones_only\":true}";
  (void)sync__send_framed_chan3(pcPeerID, BF_SYNC_OP_OPLOG_REQ, (uint32)(++g_stSync.u64LocalSeq),
                                s_acReq, (uint32)(sizeof(s_acReq) - 1u));
}

static void sync__tr_handle_hello(dm_io bf__sync_conn_st *pstC, dm_in const char *pcJson,
                                  dm_in uint32 u32Len)
{
  bf_sync_hello_info_st stInfo;
  uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
  const uint8 *pu8PubOpt = NULL;
  uint16 u16PeerSyncPort = 0u;
  bf__sync_conn_st *pstExisting = NULL;

  if (DM_FALSE == sync__tr_hello_parse_json(pcJson, u32Len, &stInfo, &u16PeerSyncPort))
  {
    sync__tr_close_conn(pstC);
    return;
  }

  if (('\0' == stInfo.acDeviceID[0]) || (0 == strcmp(stInfo.acDeviceID, g_stSync.acLocalDevID)))
  {
    sync__tr_close_conn(pstC);
    return;
  }
  if ((NULL != g_stTr.stHooks.pfVerifyPeer) &&
      (DM_OK != g_stTr.stHooks.pfVerifyPeer(&stInfo, pstC->acRemoteIp, u16PeerSyncPort,
                                            g_stTr.stHooks.pvUser)))
  {
    sync__tr_dfx_rx_warn(BF_SYNC_DFX_RX_HELLO_REJECT, stInfo.acDeviceID, pstC->acRemoteIp, 0u, 0u);
    sync__tr_close_conn(pstC);
    return;
  }
  if (sync__hex_decode(stInfo.acEd25519PubHex, au8Pub, sizeof(au8Pub)))
  {
    pu8PubOpt = au8Pub;
  }

  pstExisting = sync__tr_find_authed_conn(stInfo.acDeviceID);
  if ((NULL != pstExisting) && (pstExisting != pstC))
  {
    /* 按连接方向做确定性双向去重（小 device_id 留出站、大 device_id 留入站），杜绝双侧互杀 */
    bool_t bPreferInbound =
        (strcmp(g_stSync.acLocalDevID, stInfo.acDeviceID) > 0) ? DM_TRUE : DM_FALSE;
    if ((pstExisting->bInbound != pstC->bInbound) && (pstExisting->bInbound == bPreferInbound))
    {
      sync__tr_close_conn(pstC);
      return;
    }
  }

  /* P1-2: 先无状态预验签，失败直接拒收绝不关闭既有活连接或污染 astPeers */
  if (DM_OK != sync_peer_preverify_hello(stInfo.acDeviceID, pu8PubOpt, pcJson, (size_t)u32Len))
  {
    sync__tr_dfx_rx_warn(BF_SYNC_DFX_RX_HELLO_BAD_SIG, stInfo.acDeviceID, pstC->acRemoteIp, 0u, 0u);
    sync__tr_close_conn(pstC);
    return;
  }

  if ((NULL != pstExisting) && (pstExisting != pstC))
  {
    pstExisting->bWasAuthed = DM_FALSE;
    pstExisting->bTimedOut = DM_FALSE;
    sync__tr_close_conn(pstExisting);
  }

  bf_str_copy(pstC->acPeerID, sizeof(pstC->acPeerID), stInfo.acDeviceID);
  pstC->u16RemoteSyncPort = u16PeerSyncPort;
  if (DM_OK != sync_peer_register(pstC->acPeerID, pu8PubOpt, DM_TRUE, sync__tr_peer_tx_cb, pstC))
  {
    sync__tr_close_conn(pstC);
    return;
  }
  if (DM_OK != sync_peer_verify_hello(pstC->acPeerID, pcJson, (size_t)u32Len))
  {
    sync__page_catchup_cancel_peer(pstC->acPeerID);
    sync_peer_disconnect(pstC->acPeerID);
    sync__tr_close_conn(pstC);
    return;
  }
  sync_peer_set_authed(pstC->acPeerID, DM_TRUE);
  pstC->bAuthed = DM_TRUE;
  pstC->bWasAuthed = DM_TRUE;
  pstC->u64LastRxMonoMs = (uint64)bf_now_mono_ms();
  pstC->u64LastHbTxMonoMs = pstC->u64LastRxMonoMs;
  pstC->u64LastClusterHbMonoMs = pstC->u64LastRxMonoMs;

  if (DM_FALSE == pstC->bHelloSent)
  {
    (void)sync__tr_send_hello(pstC);
  }
  if ((DM_TRUE == sync_peer_is_connected(pstC->acPeerID)) &&
      (DM_TRUE == sync_peer_is_authed(pstC->acPeerID)))
  {
    sync__tr_dfx_conn_ev(BF_SYNC_DFX_PEER_AUTH, pstC->acPeerID, pstC->acRemoteIp,
                         (int64)pstC->u16RemoteSyncPort, DM_OK);
    if (NULL != g_stTr.stHooks.pfOnHeartbeat)
    {
      g_stTr.stHooks.pfOnHeartbeat(pstC->acPeerID, 1u, stInfo.u64ClusterEpoch,
                                   stInfo.acPrimaryDeviceID, g_stTr.stHooks.pvUser);
    }
    if ((DM_FALSE == g_stSync.bIsPrimary) &&
        (('\0' == g_stSync.acPrimaryDevID[0]) ||
         (0 == strcmp(pstC->acPeerID, g_stSync.acPrimaryDevID))))
    {
      sync__tr_send_oplog_req_from_cursor(pstC->acPeerID);
    }
    else if (DM_TRUE == g_stSync.bIsPrimary)
    {
      sync__tr_send_tombstones_req(pstC->acPeerID);
    }
    if (NULL != g_stTr.stHooks.pfOnPeerAuthed)
    {
      g_stTr.stHooks.pfOnPeerAuthed(pstC->acPeerID, g_stTr.stHooks.pvUser);
    }
    bf_svc_sync_stream_on_peer_authed(pstC->acPeerID);
    if (sync_dirty_count() > 0u)
    {
      sync__wake_main_loop();
    }
  }
}

int sync__tr_send_hb_on_conn(dm_io bf__sync_conn_st *pstC, dm_in uint16 u16OpID,
                             dm_in uint64 u64NowMono)
{
  char acBuf[288];
  int64 i64Wall = sync__now_ms();
  int iLen = snprintf(acBuf, sizeof(acBuf),
                      "{\"device_id\":\"%s\",\"cluster_epoch\":%llu,"
                      "\"primary_device_id\":\"%s\",\"ts_ms\":%lld}",
                      g_stSync.acLocalDevID, (unsigned long long)g_stSync.u64ClusterEpoch,
                      g_stSync.acPrimaryDevID, (long long)i64Wall);
  if ((iLen <= 0) || ((size_t)iLen >= sizeof(acBuf)))
  {
    return DM_OVERFLOW;
  }
  if (BF_SYNC_OP_HB == u16OpID)
  {
    pstC->u64LastHbTxMonoMs = u64NowMono;
    pstC->i64LastHbSentWallMs = i64Wall;
  }
  return sync__tr_send_framed_on_conn(pstC, BF_CHAN_ID_CTRL, u16OpID, 0u, acBuf, (uint32)iLen);
}

static void sync__tr_handle_hb(dm_io bf__sync_conn_st *pstC, dm_in uint16 u16OpID,
                               dm_in const char *pcJson, dm_in uint32 u32Len)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  uint64 u64RemoteEpoch = 0u;
  const char *pcPrimary = "";
  const char *pcJsonDev = NULL;
  uint32 u32RttMs = 1u;
  int iErr = DM_OK;

  if ('\0' == pstC->acPeerID[0])
  {
    return;
  }
  pstDoc = dm_json_read(pcJson, (size_t)u32Len, 8192u, &iErr);
  if (NULL == pstDoc)
  {
    return;
  }
  pstR = dm_json_doc_root(pstDoc);
  pcJsonDev = dm_json_str(pstR, "/device_id", NULL);
  if ((NULL != pcJsonDev) && ('\0' != pcJsonDev[0]) && (0 != strcmp(pcJsonDev, pstC->acPeerID)))
  {
    DM_LOG_WARN("SYNC_HB_SPOOF_DROP auth_peer=%s claimed_dev=%s", pstC->acPeerID, pcJsonDev);
    dm_json_doc_free(pstDoc);
    return;
  }
  u64RemoteEpoch = dm_json_u64(pstR, "/cluster_epoch", 1u);
  pcPrimary = dm_json_str(pstR, "/primary_device_id", "");
  if (BF_SYNC_OP_HB_ACK == u16OpID)
  {
    int64 i64Now = sync__now_ms();
    if ((pstC->i64LastHbSentWallMs > 0) && (i64Now >= pstC->i64LastHbSentWallMs))
    {
      u32RttMs = (uint32)(i64Now - pstC->i64LastHbSentWallMs);
    }
  }
  if (NULL != g_stTr.stHooks.pfOnHeartbeat)
  {
    pstC->u64LastClusterHbMonoMs = pstC->u64LastRxMonoMs;
    g_stTr.stHooks.pfOnHeartbeat(pstC->acPeerID, u32RttMs, u64RemoteEpoch, pcPrimary,
                                 g_stTr.stHooks.pvUser);
  }
  dm_json_doc_free(pstDoc);

  if (BF_SYNC_OP_HB == u16OpID)
  {
    (void)sync__tr_send_hb_on_conn(pstC, BF_SYNC_OP_HB_ACK, (uint64)bf_now_mono_ms());
  }
}

static void sync__tr_process_rx(dm_io bf__sync_conn_st *pstC)
{
  while ((DM_FALSE == pstC->bClosing) && (pstC->uRxLen >= (1u + DM_FRAME_HEAD)))
  {
    const char *pcPeer = pstC->acPeerID;
    const char *pcIp = pstC->acRemoteIp;
    uint8 u8ChanID = pstC->pu8Rx[0];
    uint32 u32ChanMax = sync__chan_max_bytes(u8ChanID);
    dm_frame_head_st stHead;
    size_t uFrameLen = 0u;
    const uint8 *pu8Payload = NULL;

    memset(&stHead, 0, sizeof(stHead));
    if (0 != dm_frame_get(pstC->pu8Rx + 1u, &stHead))
    {
      sync__tr_dfx_rx_warn(BF_SYNC_DFX_RX_BAD_HDR, pcPeer, pcIp, 0u, 0u);
      sync__tr_close_conn(pstC);
      return;
    }
    uFrameLen = (size_t)stHead.u8Hlen * 4u + (size_t)stHead.u32Len;
    if ((0u == u32ChanMax) || (stHead.u32Len > u32ChanMax) ||
        ((uFrameLen + 1u) > BF_SYNC_TR_FRAME_MAX))
    {
      sync__tr_dfx_rx_warn(BF_SYNC_DFX_RX_OVER_LIMIT, pcPeer, pcIp, stHead.u32Len, u32ChanMax);
      sync__tr_close_conn(pstC);
      return;
    }
    if (pstC->uRxLen < (1u + uFrameLen))
      break;
    pu8Payload = pstC->pu8Rx + 1u + ((size_t)stHead.u8Hlen * 4u);

    if (DM_FALSE == pstC->bAuthed)
    {
      uint16 u16Op = stHead.u.stNotify.u16TopicID;
      if ((BF_CHAN_ID_CTRL == u8ChanID) && (BF_SYNC_OP_HELLO == u16Op))
      {
        sync__tr_handle_hello(pstC, (const char *)pu8Payload, stHead.u32Len);
      }
      else
      {
        sync__tr_dfx_rx_warn(BF_SYNC_DFX_RX_UNAUTHED, pcPeer, pcIp, u8ChanID, u16Op);
        sync__tr_close_conn(pstC);
        return;
      }
    }
    else
    {
      dm_frame_head_st stVerified;
      if (DM_OK != sync_peer_on_frame_bytes(pstC->acPeerID, u8ChanID, pstC->pu8Rx + 1u,
                                            (uint32)uFrameLen, &stVerified))
      {
        sync__tr_close_conn(pstC);
        return;
      }
      pstC->u64LastRxMonoMs = (uint64)bf_now_mono_ms();
      if ((NULL != g_stTr.stHooks.pfOnHeartbeat) &&
          ((pstC->u64LastRxMonoMs < pstC->u64LastClusterHbMonoMs) ||
           ((pstC->u64LastRxMonoMs - pstC->u64LastClusterHbMonoMs) >= BF_SYNC_TR_HB_MS)))
      {
        pstC->u64LastClusterHbMonoMs = pstC->u64LastRxMonoMs;
        g_stTr.stHooks.pfOnHeartbeat(pstC->acPeerID, 1u, 0u, "", g_stTr.stHooks.pvUser);
      }
      if (BF_CHAN_ID_CTRL == u8ChanID)
      {
        if ((BF_SYNC_OP_HB == stVerified.u.stNotify.u16TopicID) ||
            (BF_SYNC_OP_HB_ACK == stVerified.u.stNotify.u16TopicID))
        {
          sync__tr_handle_hb(pstC, stVerified.u.stNotify.u16TopicID, (const char *)pu8Payload,
                             stVerified.u32Len);
        }
      }
      else if (BF_CHAN_ID_RPC == u8ChanID)
      {
        sync__rpc_on_frame(pstC->acPeerID, stVerified.u.stNotify.u16TopicID, stVerified.u8Flag,
                           pu8Payload, stVerified.u32Len);
      }
      else if (BF_CHAN_ID_SYNC == u8ChanID)
      {
        sync__tr_handle_sync_op(pstC->acPeerID, stVerified.u.stNotify.u16TopicID,
                                (const char *)pu8Payload, stVerified.u32Len);
      }
      else if ((BF_CHAN_ID_BLOB_MEDIA == u8ChanID) && (NULL != g_stTr.stHooks.pfOnBlobFrame))
      {
        g_stTr.stHooks.pfOnBlobFrame(pstC->acPeerID, stVerified.u.stNotify.u16TopicID, pu8Payload,
                                     stVerified.u32Len, g_stTr.stHooks.pvUser);
      }
    }

    if (DM_TRUE == pstC->bClosing)
    {
      return;
    }
    {
      size_t uConsumed = 1u + uFrameLen;
      if (pstC->uRxLen > uConsumed)
      {
        memmove(pstC->pu8Rx, pstC->pu8Rx + uConsumed, pstC->uRxLen - uConsumed);
      }
      pstC->uRxLen -= uConsumed;
    }
  }
  if ((DM_FALSE == pstC->bClosing) && (0u == pstC->uRxLen) && (pstC->uRxCap > 65536u))
  {
    dm_free_tag(pstC->pu8Rx);
    pstC->pu8Rx = NULL;
    pstC->uRxCap = 0u;
  }
}

void sync__tr_alloc_cb(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  bf__sync_conn_st *pstC = (bf__sync_conn_st *)pstH->data;
  (void)uSug;
  pstB->base = pstC->acScratch;
  pstB->len = sizeof(pstC->acScratch);
}

void sync__tr_read_cb(dm_io dm_stream_st *pstS, dm_in ssize_t nRead, dm_in const dm_buf_st *pstB)
{
  bf__sync_conn_st *pstC = (bf__sync_conn_st *)pstS->data;
  if ((NULL == pstC) || (DM_TRUE == pstC->bClosing))
  {
    return;
  }
  if (nRead < 0)
  {
    sync__tr_dfx_conn_ev(BF_SYNC_DFX_LINK_EOF, pstC->acPeerID, pstC->acRemoteIp, (int64)nRead,
                         (int32)nRead);
    sync__tr_close_conn(pstC);
    return;
  }
  if (0 == nRead)
  {
    return;
  }
  if ((pstC->uRxLen + (size_t)nRead) > BF_SYNC_TR_RX_BUF_MAX)
  {
    sync__tr_dfx_rx_warn(BF_SYNC_DFX_RX_OVERFLOW, pstC->acPeerID, pstC->acRemoteIp, pstC->uRxLen,
                         (uint64)nRead);
    sync__tr_close_conn(pstC);
    return;
  }
  if ((pstC->uRxLen + (size_t)nRead) > pstC->uRxCap)
  {
    size_t uNewCap = (0u == pstC->uRxCap) ? 4096u : pstC->uRxCap;
    uint8 *pu8New = NULL;
    while (uNewCap < (pstC->uRxLen + (size_t)nRead))
      uNewCap *= 2u;
    if (uNewCap > BF_SYNC_TR_RX_BUF_MAX)
      uNewCap = BF_SYNC_TR_RX_BUF_MAX;
    pu8New = (NULL == pstC->pu8Rx) ? (uint8 *)dm_malloc_tag(uNewCap, DM_MEM_TAG_LINK_FRAME)
                                   : (uint8 *)dm_realloc_tag(pstC->pu8Rx, uNewCap);
    if (NULL == pu8New)
    {
      sync__tr_dfx_rx_warn(BF_SYNC_DFX_RX_ALLOC_FAIL, pstC->acPeerID, pstC->acRemoteIp, uNewCap,
                           0u);
      sync__tr_close_conn(pstC);
      return;
    }
    pstC->pu8Rx = pu8New;
    pstC->uRxCap = uNewCap;
  }
  memcpy(pstC->pu8Rx + pstC->uRxLen, pstB->base, (size_t)nRead);
  pstC->uRxLen += (size_t)nRead;
  sync__tr_process_rx(pstC);
}
