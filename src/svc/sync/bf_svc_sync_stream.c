/**
 ******************************************************************************
 * @file    bf_svc_sync_stream.c
 * @brief   BF-523 M3 跨机实时流隧道：
 *          - Channel 2 (BF_CHAN_ID_RPC) 承载 PTY 输出流 (BF_SYNC_RPC_OP_STREAM_PUSH=0x3022u)，
 *            复用星型中继；
 *          - Channel 4 (BF_CHAN_ID_BLOB_MEDIA) 承载直连对等端 CUA 画面帧与状态帧
 *            (BF_BLOB_SUB_STREAM_PUSH_CUA=0x20u)，单帧净载荷严格 <= 262,144B；
 *          - 提供回调登记供 L4 收口，严守 BF-ARCH-01 单向依赖。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.sync.stream"

#include "bf_svc_sync_priv.h"
#include "bf_wire_gen.h"

#include <string.h>

#define BF_SYNC_STREAM_MEDIA_PAY_MAX (BF_CHAN_MAX_FRAME_BLOB_MEDIA - DM_FRAME_HEAD)

static bf_sync_stream_rx_fn g_pfStreamOnRx = NULL;
static void *g_pvStreamRxUser = NULL;
static bf_sync_stream_peer_lost_fn g_pfStreamOnPeerLost = NULL;
static void *g_pvStreamLostUser = NULL;
static bf_sync_stream_peer_authed_fn g_pfStreamOnPeerAuthed = NULL;
static void *g_pvStreamAuthedUser = NULL;
static bf_sync_stream_rx_fn g_pfAfarRelayRx = NULL;
static void *g_pvAfarRelayUser = NULL;

void bf_svc_sync_stream_set_afar_relay_cb(dm_in bf_sync_stream_rx_fn pfOnRx, dm_io void *pvUser)
{
  g_pfAfarRelayRx = pfOnRx;
  g_pvAfarRelayUser = pvUser;
}

void bf_svc_sync_stream_set_rx_cb(dm_in bf_sync_stream_rx_fn pfOnRx, dm_io void *pvUser)
{
  g_pfStreamOnRx = pfOnRx;
  g_pvStreamRxUser = pvUser;
}

void bf_svc_sync_stream_set_peer_lost_cb(dm_in bf_sync_stream_peer_lost_fn pfOnLost,
                                         dm_io void *pvUser)
{
  g_pfStreamOnPeerLost = pfOnLost;
  g_pvStreamLostUser = pvUser;
}

void bf_svc_sync_stream_set_peer_authed_cb(dm_in bf_sync_stream_peer_authed_fn pfOnAuthed,
                                           dm_io void *pvUser)
{
  g_pfStreamOnPeerAuthed = pfOnAuthed;
  g_pvStreamAuthedUser = pvUser;
}

uint32 bf_svc_sync_list_authed_peers(dm_out char aacPeerIDs[][64], dm_in uint32 u32Cap)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;

  if ((DM_FALSE == g_stSync.bInited) || (NULL == aacPeerIDs) || (0u == u32Cap))
  {
    return 0u;
  }
  for (u32I = 0u; (u32I < BF_SYNC_PEER_MAX) && (u32Cnt < u32Cap); u32I++)
  {
    const bf__sync_peer_st *pstP = &g_stSync.astPeers[u32I];
    if ((DM_TRUE == pstP->bUsed) && (DM_TRUE == pstP->bConnected) && (DM_TRUE == pstP->bAuthed) &&
        ('\0' != pstP->acPeerID[0]) && (0 != strcmp(pstP->acPeerID, g_stSync.acLocalDevID)))
    {
      bf_str_copy(aacPeerIDs[u32Cnt], sizeof(aacPeerIDs[u32Cnt]), pstP->acPeerID);
      u32Cnt++;
    }
  }
  return u32Cnt;
}

int bf_svc_sync_stream_push_pty(dm_in const char *pcDstPeerID, dm_in uint16 u16TopicID,
                                dm_in const void *pvJson, dm_in uint32 u32Len)
{
  const char *pcHop = NULL;

  if ((NULL == pcDstPeerID) || ('\0' == pcDstPeerID[0]) || ((u32Len > 0u) && (NULL == pvJson)))
  {
    return DM_INVALID;
  }
  pcHop = sync__rpc_pick_hop_peer(pcDstPeerID);
  if (NULL == pcHop)
  {
    return DM_NOT_FOUND;
  }
  return sync__rpc_send_framed(pcHop, BF_SYNC_RPC_OP_STREAM_PUSH, 0u, (uint32)u16TopicID,
                               g_stSync.acLocalDevID, pcDstPeerID, (const char *)pvJson,
                               (size_t)u32Len);
}

int bf_svc_sync_stream_push_media(dm_in const char *pcDstPeerID, dm_in uint16 u16SubOp,
                                  dm_in const void *pvPayload, dm_in uint32 u32Len)
{
  uint8 *pu8Frame = NULL;
  dm_frame_head_st stHead;
  int iRc = DM_OK;

  if ((NULL == pcDstPeerID) || ('\0' == pcDstPeerID[0]) || ((u32Len > 0u) && (NULL == pvPayload)))
  {
    return DM_INVALID;
  }
  if (u32Len > BF_SYNC_STREAM_MEDIA_PAY_MAX)
  {
    return DM_OVERFLOW;
  }
  if ((BF_BLOB_SUB_AFAR_RELAY == u16SubOp) && (u32Len < 4u))
  {
    return DM_INVALID;
  }
  if (DM_FALSE == bf_svc_sync_is_direct_peer(pcDstPeerID))
  {
    return DM_NOT_FOUND;
  }
  pu8Frame = (uint8 *)dm_malloc_tag(DM_FRAME_HEAD + u32Len, DM_MEM_TAG_LINK_FRAME);
  if (NULL == pu8Frame)
  {
    return DM_ALLOC;
  }
  memset(&stHead, 0, sizeof(stHead));
  stHead.u16Magic = DM_FRAME_MAGIC;
  stHead.u8Ver = DM_FRAME_VER;
  stHead.u8Hlen = DM_FRAME_HLEN_MIN;
  stHead.u8Type = DM_FRAME_T_NOTIFY;
  stHead.u.stNotify.u16TopicID = u16SubOp;
  stHead.u.stNotify.u32Seq = (uint32)(++g_stSync.u64LocalSeq);
  stHead.u32Len = u32Len;
  (void)dm_frame_put(pu8Frame, &stHead);
  if ((u32Len > 0u) && (NULL != pvPayload))
  {
    memcpy(pu8Frame + DM_FRAME_HEAD, pvPayload, u32Len);
  }
  iRc = peer_send_chan(pcDstPeerID, BF_CHAN_ID_BLOB_MEDIA, pu8Frame, DM_FRAME_HEAD + u32Len);
  dm_free_tag(pu8Frame);
  return iRc;
}

void sync__stream_on_pty_frame(dm_in const char *pcSrcPeerID, dm_in uint16 u16TopicID,
                               dm_in const uint8 *pu8Data, dm_in uint32 u32Len)
{
  if (NULL != g_pfStreamOnRx)
  {
    g_pfStreamOnRx(pcSrcPeerID, BF_CHAN_ID_RPC, u16TopicID, pu8Data, u32Len, g_pvStreamRxUser);
  }
}

void bf_svc_sync_stream_on_media_frame(dm_in const char *pcSrcPeerID, dm_in uint16 u16SubOp,
                                       dm_in const uint8 *pu8Data, dm_in uint32 u32Len)
{
  if (BF_BLOB_SUB_AFAR_RELAY == u16SubOp)
  {
    if (NULL != g_pfAfarRelayRx)
    {
      g_pfAfarRelayRx(pcSrcPeerID, BF_CHAN_ID_BLOB_MEDIA, u16SubOp, pu8Data, u32Len,
                      g_pvAfarRelayUser);
    }
    return;
  }
  if (NULL != g_pfStreamOnRx)
  {
    g_pfStreamOnRx(pcSrcPeerID, BF_CHAN_ID_BLOB_MEDIA, u16SubOp, pu8Data, u32Len, g_pvStreamRxUser);
  }
}

void bf_svc_sync_stream_on_peer_lost(dm_in const char *pcPeerID)
{
  if ((NULL != g_pfStreamOnPeerLost) && (NULL != pcPeerID) && ('\0' != pcPeerID[0]))
  {
    g_pfStreamOnPeerLost(pcPeerID, g_pvStreamLostUser);
  }
}

void bf_svc_sync_stream_on_peer_authed(dm_in const char *pcPeerID)
{
  if ((NULL != g_pfStreamOnPeerAuthed) && (NULL != pcPeerID) && ('\0' != pcPeerID[0]))
  {
    g_pfStreamOnPeerAuthed(pcPeerID, g_pvStreamAuthedUser);
  }
}
