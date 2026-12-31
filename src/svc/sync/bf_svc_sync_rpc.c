/**
 ******************************************************************************
 * @file    bf_svc_sync_rpc.c
 * @brief   M3 Channel 2 (BF_CHAN_ID_RPC) 跨设备 RPC 请求/响应收发、超时表与星型中继转发。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.sync.rpc"

#include "bf_svc_sync_priv.h"
#include "bf_wire_gen.h"
#include "common/bf_dfx_log.h"
#include "svc/sched/bf_svc_sched.h"

#include <dm/codec.h>

#include <stdio.h>
#include <string.h>

#define BF_SYNC_RPC_PENDING_MAX 64u
#define BF_SYNC_RPC_DEFAULT_TIMEOUT_MS 15000u

typedef struct bf__sync_rpc_pending
{
  bool_t bUsed;
  uint32 u32ReqID;
  char acTargetPeer[BF_SYNC_DEV_CAP];
  uint64 u64DeadlineMonoMs;
  bf_sync_rpc_resp_cb pfCb;
  void *pvUser;
} bf__sync_rpc_pending_st;

typedef struct bf__sync_rpc_due
{
  bf_sync_rpc_resp_cb pfCb;
  void *pvUser;
} bf__sync_rpc_due_st;

static bf__sync_rpc_pending_st g_astRpcPend[BF_SYNC_RPC_PENDING_MAX];
static bf_sched_deadline_st g_stRpcDl;
static bool_t g_bRpcInited = DM_FALSE;
static uint32 g_u32RpcNextID = 1u;
static bf_sync_rpc_req_rx_fn g_pfRpcOnReq = NULL;
static void *g_pvRpcUser = NULL;
static bf_dfx_rl_bucket_st g_stSyncRpcSendFailRlBkt;

static void sync__rpc_put_u32_be(dm_out uint8 au8Out[4], dm_in uint32 u32V)
{
  au8Out[0] = (uint8)((u32V >> 24u) & 0xFFu);
  au8Out[1] = (uint8)((u32V >> 16u) & 0xFFu);
  au8Out[2] = (uint8)((u32V >> 8u) & 0xFFu);
  au8Out[3] = (uint8)(u32V & 0xFFu);
}

static uint32 sync__rpc_get_u32_be(dm_in const uint8 au8In[4])
{
  return ((uint32)au8In[0] << 24u) | ((uint32)au8In[1] << 16u) | ((uint32)au8In[2] << 8u) |
         (uint32)au8In[3];
}

static void sync__rpc_rearm(void)
{
  uint32 u32I = 0u;
  bool_t bHasWork = DM_FALSE;
  uint64 u64MinDl = 0u;

  if (DM_FALSE == g_bRpcInited)
  {
    return;
  }
  for (u32I = 0u; u32I < BF_SYNC_RPC_PENDING_MAX; u32I++)
  {
    const bf__sync_rpc_pending_st *pstS = &g_astRpcPend[u32I];
    if ((DM_FALSE == pstS->bUsed) || (0u == pstS->u64DeadlineMonoMs))
    {
      continue;
    }
    if ((DM_FALSE == bHasWork) || ((int64)(pstS->u64DeadlineMonoMs - u64MinDl) < 0))
    {
      u64MinDl = pstS->u64DeadlineMonoMs;
      bHasWork = DM_TRUE;
    }
  }
  bf_sched_deadline_rearm(&g_stRpcDl, bHasWork, u64MinDl);
}

static void sync__rpc_clear_slot(dm_io bf__sync_rpc_pending_st *pstS)
{
  if (NULL == pstS)
  {
    return;
  }
  memset(pstS, 0, sizeof(*pstS));
}

static void sync__rpc_on_dl_due(dm_io void *pvUser)
{
  bf__sync_rpc_due_st astDue[BF_SYNC_RPC_PENDING_MAX];
  uint32 u32Due = 0u;
  uint32 u32I = 0u;
  uint64 u64Now = (uint64)bf_now_mono_ms();

  (void)pvUser;
  if (DM_FALSE == g_bRpcInited)
  {
    return;
  }
  for (u32I = 0u; u32I < BF_SYNC_RPC_PENDING_MAX; u32I++)
  {
    bf__sync_rpc_pending_st *pstS = &g_astRpcPend[u32I];
    if ((DM_FALSE == pstS->bUsed) || (0u == pstS->u64DeadlineMonoMs))
    {
      continue;
    }
    if ((int64)(u64Now - pstS->u64DeadlineMonoMs) < 0)
    {
      continue;
    }
    astDue[u32Due].pfCb = pstS->pfCb;
    astDue[u32Due].pvUser = pstS->pvUser;
    u32Due++;
    sync__rpc_clear_slot(pstS);
  }
  for (u32I = 0u; u32I < u32Due; u32I++)
  {
    if (NULL != astDue[u32I].pfCb)
    {
      astDue[u32I].pfCb(DM_TIMEOUT, NULL, 0u, astDue[u32I].pvUser);
    }
  }
  if (DM_TRUE == g_bRpcInited)
  {
    sync__rpc_rearm();
  }
}

void bf_svc_sync_set_primary(dm_in const char *pcPrimaryDevID)
{
  bf_str_copy(g_stSync.acPrimaryDevID, sizeof(g_stSync.acPrimaryDevID), pcPrimaryDevID);
}

bool_t bf_svc_sync_is_direct_peer(dm_in const char *pcPeerID)
{
  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return DM_FALSE;
  }
  return ((DM_TRUE == sync_peer_is_connected(pcPeerID)) &&
          (DM_TRUE == sync_peer_is_authed(pcPeerID)))
             ? DM_TRUE
             : DM_FALSE;
}

static const char *sync__rpc_pick_hop(dm_in const char *pcDstPeer)
{
  if ((NULL == pcDstPeer) || ('\0' == pcDstPeer[0]))
  {
    return NULL;
  }
  if (DM_TRUE == bf_svc_sync_is_direct_peer(pcDstPeer))
  {
    return pcDstPeer;
  }
  if (DM_TRUE == g_stSync.bIsPrimary)
  {
    return NULL;
  }
  /* 从机星型中继：仅当主设备已明确设定、非本机、非目标且直连已认证时经主设备中继 */
  if (('\0' != g_stSync.acPrimaryDevID[0]) &&
      (0 != strcmp(g_stSync.acPrimaryDevID, g_stSync.acLocalDevID)) &&
      (0 != strcmp(g_stSync.acPrimaryDevID, pcDstPeer)) &&
      (DM_TRUE == bf_svc_sync_is_direct_peer(g_stSync.acPrimaryDevID)))
  {
    return g_stSync.acPrimaryDevID;
  }
  return NULL;
}

const char *sync__rpc_pick_hop_peer(dm_in const char *pcDstPeer)
{
  return sync__rpc_pick_hop(pcDstPeer);
}

static int sync__rpc_send_raw(dm_in const char *pcHopPeer, dm_in uint16 u16OpID,
                              dm_in uint8 u8FrameFlags, dm_in uint32 u32ReqID,
                              dm_in uint32 u32Field2, dm_in const char *pcSrcDev,
                              dm_in const char *pcDstDev, dm_in const char *pcJson,
                              dm_in size_t uJsonLen)
{
  size_t uSrcLen = (NULL != pcSrcDev) ? strlen(pcSrcDev) : 0u;
  size_t uDstLen = (NULL != pcDstDev) ? strlen(pcDstDev) : 0u;
  size_t uPayLen = 0u;
  uint8 *pu8Frame = NULL;
  uint8 *pu8P = NULL;
  dm_frame_head_st stHead;
  uint8 u8SensFlag = (uint8)(u8FrameFlags & (uint8)DM_FRAME_F_SENSITIVE);
  int iRc = DM_OK;

  if ((NULL == pcHopPeer) || ('\0' == pcHopPeer[0]) || (uSrcLen > 63u) || (uDstLen > 63u))
  {
    return DM_INVALID;
  }
  uPayLen = 10u + uSrcLen + uDstLen + uJsonLen;
  if ((DM_FRAME_HEAD + uPayLen) > BF_CHAN_MAX_FRAME_RPC)
  {
    BF_DFX_WARN_RL(&g_stSyncRpcSendFailRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u,
                   (&(bf_dfx_ctx_st){.pcOp = "SYNC_RPC_SEND_FAIL", .i32Rc = DM_OVERFLOW}),
                   "site=send_raw peer=%s op=%u field2=%u pay_len=%llu", pcHopPeer,
                   (unsigned)u16OpID, (unsigned)u32Field2, (unsigned long long)uPayLen);
    return DM_OVERFLOW;
  }
  pu8Frame = (uint8 *)dm_malloc_tag(DM_FRAME_HEAD + uPayLen, DM_MEM_TAG_LINK_FRAME);
  if (NULL == pu8Frame)
  {
    BF_DFX_WARN_RL(&g_stSyncRpcSendFailRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u,
                   (&(bf_dfx_ctx_st){.pcOp = "SYNC_RPC_SEND_FAIL", .i32Rc = DM_ALLOC}),
                   "site=send_raw peer=%s op=%u field2=%u pay_len=%llu", pcHopPeer,
                   (unsigned)u16OpID, (unsigned)u32Field2, (unsigned long long)uPayLen);
    return DM_ALLOC;
  }
  memset(&stHead, 0, sizeof(stHead));
  stHead.u16Magic = DM_FRAME_MAGIC;
  stHead.u8Ver = DM_FRAME_VER;
  stHead.u8Hlen = DM_FRAME_HLEN_MIN;
  stHead.u8Type = DM_FRAME_T_NOTIFY;
  stHead.u8Flag = u8SensFlag;
  stHead.u.stNotify.u16TopicID = u16OpID;
  stHead.u.stNotify.u32Seq = (uint32)(++g_stSync.u64LocalSeq);
  stHead.u32Len = (uint32)uPayLen;
  (void)dm_frame_put(pu8Frame, &stHead);

  pu8P = pu8Frame + DM_FRAME_HEAD;
  sync__rpc_put_u32_be(pu8P, u32ReqID);
  sync__rpc_put_u32_be(pu8P + 4u, u32Field2);
  pu8P[8u] = (uint8)uSrcLen;
  pu8P[9u] = (uint8)uDstLen;
  pu8P += 10u;
  if (uSrcLen > 0u)
  {
    memcpy(pu8P, pcSrcDev, uSrcLen);
    pu8P += uSrcLen;
  }
  if (uDstLen > 0u)
  {
    memcpy(pu8P, pcDstDev, uDstLen);
    pu8P += uDstLen;
  }
  if ((uJsonLen > 0u) && (NULL != pcJson))
  {
    memcpy(pu8P, pcJson, uJsonLen);
  }
  iRc = peer_send_chan(pcHopPeer, BF_CHAN_ID_RPC, pu8Frame, (uint32)(DM_FRAME_HEAD + uPayLen));
  if (0u != u8SensFlag)
  {
    dm_crypto_zero(pu8Frame, DM_FRAME_HEAD + uPayLen);
  }
  dm_free_tag(pu8Frame);
  return iRc;
}

int sync__rpc_send_framed(dm_in const char *pcHopPeer, dm_in uint16 u16OpID, dm_in uint32 u32ReqID,
                          dm_in uint32 u32Field2, dm_in const char *pcSrcDev,
                          dm_in const char *pcDstDev, dm_in const char *pcJson,
                          dm_in size_t uJsonLen)
{
  return sync__rpc_send_raw(pcHopPeer, u16OpID, 0u, u32ReqID, u32Field2, pcSrcDev, pcDstDev, pcJson,
                            uJsonLen);
}

void sync__rpc_init(dm_in bf_sync_rpc_req_rx_fn pfOnReq, dm_io void *pvUser)
{
  memset(g_astRpcPend, 0, sizeof(g_astRpcPend));
  g_pfRpcOnReq = pfOnReq;
  g_pvRpcUser = pvUser;
  g_bRpcInited = DM_TRUE;
  bf_sched_deadline_init(&g_stRpcDl, sync__rpc_on_dl_due, NULL);
}

void sync__rpc_fini(void)
{
  uint32 u32I = 0u;
  g_bRpcInited = DM_FALSE;
  bf_sched_deadline_fini(&g_stRpcDl);
  g_pfRpcOnReq = NULL;
  g_pvRpcUser = NULL;
  for (u32I = 0u; u32I < BF_SYNC_RPC_PENDING_MAX; u32I++)
  {
    if (DM_TRUE == g_astRpcPend[u32I].bUsed)
    {
      bf_sync_rpc_resp_cb pfCb = g_astRpcPend[u32I].pfCb;
      void *pvUser = g_astRpcPend[u32I].pvUser;
      sync__rpc_clear_slot(&g_astRpcPend[u32I]);
      if (NULL != pfCb)
      {
        pfCb(DM_LINK_ERR_STATE, NULL, 0u, pvUser);
      }
    }
  }
}

bool_t bf_svc_sync_has_authed_peer(dm_in const char *pcPeerIDOpt)
{
  uint32 u32I = 0u;
  if (DM_FALSE == sync__tr_is_running())
  {
    return DM_FALSE;
  }
  if ((NULL == pcPeerIDOpt) || ('\0' == pcPeerIDOpt[0]))
  {
    for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
    {
      if ((DM_TRUE == g_stSync.astPeers[u32I].bUsed) &&
          (DM_TRUE == g_stSync.astPeers[u32I].bConnected) &&
          (DM_TRUE == g_stSync.astPeers[u32I].bAuthed))
      {
        return DM_TRUE;
      }
    }
    return DM_FALSE;
  }
  return (NULL != sync__rpc_pick_hop(pcPeerIDOpt)) ? DM_TRUE : DM_FALSE;
}

int bf_svc_sync_rpc_call(dm_in const char *pcTargetPeerID, dm_in uint32 u32LinkID,
                         dm_in uint8 u8FrameFlags, dm_in const char *pcReqJson,
                         dm_in size_t uReqLen, dm_in uint32 u32TimeoutMs,
                         dm_in bf_sync_rpc_resp_cb pfCb, dm_io void *pvUser)
{
  const char *pcHop = NULL;
  bf__sync_rpc_pending_st *pstS = NULL;
  uint32 u32I = 0u;
  uint32 u32ReqID = 0u;
  uint32 u32EffMs = (u32TimeoutMs > 0u) ? u32TimeoutMs : BF_SYNC_RPC_DEFAULT_TIMEOUT_MS;
  int iRc = DM_OK;

  if ((DM_FALSE == sync__tr_is_running()) || (NULL == pcTargetPeerID) ||
      ('\0' == pcTargetPeerID[0]) || (0u == u32LinkID))
  {
    return DM_INVALID;
  }
  pcHop = sync__rpc_pick_hop(pcTargetPeerID);
  if (NULL == pcHop)
  {
    return DM_NOT_FOUND;
  }
  for (u32I = 0u; u32I < BF_SYNC_RPC_PENDING_MAX; u32I++)
  {
    if (DM_FALSE == g_astRpcPend[u32I].bUsed)
    {
      pstS = &g_astRpcPend[u32I];
      break;
    }
  }
  if (NULL == pstS)
  {
    return DM_BUSY;
  }
  u32ReqID = g_u32RpcNextID++;
  if (0u == u32ReqID)
  {
    u32ReqID = g_u32RpcNextID++;
  }
  memset(pstS, 0, sizeof(*pstS));
  pstS->bUsed = DM_TRUE;
  pstS->u32ReqID = u32ReqID;
  bf_str_copy(pstS->acTargetPeer, sizeof(pstS->acTargetPeer), pcTargetPeerID);
  pstS->pfCb = pfCb;
  pstS->pvUser = pvUser;
  pstS->u64DeadlineMonoMs = (uint64)bf_now_mono_ms() + (uint64)u32EffMs;

  iRc = sync__rpc_send_raw(
      pcHop, BF_SYNC_RPC_OP_REQ, u8FrameFlags, u32ReqID, u32LinkID, g_stSync.acLocalDevID,
      pcTargetPeerID, (NULL != pcReqJson) ? pcReqJson : "{}", (NULL != pcReqJson) ? uReqLen : 2u);
  if (DM_OK != iRc)
  {
    sync__rpc_clear_slot(pstS);
  }
  else
  {
    sync__rpc_rearm();
  }
  return iRc;
}

bool_t bf_svc_sync_rpc_resolve_primary(dm_out char *pcPrimaryOut, dm_in size_t uCap)
{
  if ((NULL == pcPrimaryOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcPrimaryOut[0] = '\0';
  if ((DM_TRUE == g_stSync.bIsPrimary) || ('\0' == g_stSync.acPrimaryDevID[0]) ||
      (0 == strcmp(g_stSync.acPrimaryDevID, "local")) ||
      (('\0' != g_stSync.acLocalDevID[0]) &&
       (0 == strcmp(g_stSync.acPrimaryDevID, g_stSync.acLocalDevID))))
  {
    return DM_FALSE;
  }
  bf_str_copy(pcPrimaryOut, uCap, g_stSync.acPrimaryDevID);
  return DM_TRUE;
}

int bf_svc_sync_rpc_call_peer_checked(dm_in const char *pcTargetPeerID, dm_in uint32 u32LinkID,
                                      dm_in uint8 u8FrameFlags, dm_in const char *pcReqJson,
                                      dm_in size_t uReqLen, dm_in uint32 u32TimeoutMs,
                                      dm_in bf_sync_rpc_resp_cb pfCb, dm_io void *pvUser)
{
  int iRc = DM_OK;

  if ((DM_FALSE == sync__tr_is_running()) || (NULL == pcTargetPeerID) ||
      ('\0' == pcTargetPeerID[0]) || (0u == u32LinkID) || (0 == strcmp(pcTargetPeerID, "local")) ||
      (('\0' != g_stSync.acLocalDevID[0]) && (0 == strcmp(pcTargetPeerID, g_stSync.acLocalDevID))))
  {
    return DM_INVALID;
  }
  if (NULL == sync__rpc_pick_hop(pcTargetPeerID))
  {
    return DM_NOT_FOUND;
  }
  iRc = bf_svc_sync_rpc_call(pcTargetPeerID, u32LinkID, u8FrameFlags, pcReqJson, uReqLen,
                             u32TimeoutMs, pfCb, pvUser);
  if (DM_LINK_ERR_STATE == iRc)
  {
    return DM_NOT_FOUND;
  }
  return iRc;
}

int bf_svc_sync_rpc_call_primary(dm_in uint32 u32LinkID, dm_in uint8 u8FrameFlags,
                                 dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                 dm_in uint32 u32TimeoutMs, dm_in bf_sync_rpc_resp_cb pfCb,
                                 dm_io void *pvUser)
{
  char acPrimary[BF_SYNC_DEV_CAP];
  bool_t bSelfPrimary =
      ((DM_TRUE == g_stSync.bIsPrimary) ||
       (('\0' != g_stSync.acPrimaryDevID[0]) && ('\0' != g_stSync.acLocalDevID[0]) &&
        (0 == strcmp(g_stSync.acPrimaryDevID, g_stSync.acLocalDevID))))
          ? DM_TRUE
          : DM_FALSE;

  if (DM_TRUE == bSelfPrimary)
  {
    return DM_UNSUPPORTED;
  }
  if (DM_FALSE == bf_svc_sync_rpc_resolve_primary(acPrimary, sizeof(acPrimary)))
  {
    return DM_NOT_FOUND;
  }
  return bf_svc_sync_rpc_call_peer_checked(acPrimary, u32LinkID, u8FrameFlags, pcReqJson, uReqLen,
                                           u32TimeoutMs, pfCb, pvUser);
}

int bf_svc_sync_rpc_reply(dm_in const char *pcDstPeerID, dm_in uint32 u32ReqID, dm_in int iRc,
                          dm_in const char *pcRespJson, dm_in size_t uRespLen)
{
  const char *pcHop = NULL;
  if ((DM_FALSE == sync__tr_is_running()) || (NULL == pcDstPeerID) || ('\0' == pcDstPeerID[0]))
  {
    return DM_INVALID;
  }
  pcHop = sync__rpc_pick_hop(pcDstPeerID);
  if (NULL == pcHop)
  {
    return DM_NOT_FOUND;
  }
  return sync__rpc_send_raw(
      pcHop, BF_SYNC_RPC_OP_RESP, 0u, u32ReqID, (uint32)(int32)iRc, g_stSync.acLocalDevID,
      pcDstPeerID, (NULL != pcRespJson) ? pcRespJson : "{}", (NULL != pcRespJson) ? uRespLen : 2u);
}

static void sync__rpc_handle_resp(dm_in uint32 u32ReqID, dm_in int iRc, dm_in const char *pcJson,
                                  dm_in size_t uJsonLen)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_SYNC_RPC_PENDING_MAX; u32I++)
  {
    if ((DM_TRUE == g_astRpcPend[u32I].bUsed) && (g_astRpcPend[u32I].u32ReqID == u32ReqID))
    {
      bf_sync_rpc_resp_cb pfCb = g_astRpcPend[u32I].pfCb;
      void *pvUser = g_astRpcPend[u32I].pvUser;
      sync__rpc_clear_slot(&g_astRpcPend[u32I]);
      sync__rpc_rearm();
      if (NULL != pfCb)
      {
        pfCb(iRc, pcJson, uJsonLen, pvUser);
      }
      return;
    }
  }
}

void sync__rpc_on_frame(dm_in const char *pcFromPeerID, dm_in uint16 u16OpID,
                        dm_in uint8 u8FrameFlags, dm_in const uint8 *pu8Payload,
                        dm_in uint32 u32Len)
{
  uint32 u32ReqID = 0u;
  uint32 u32Field2 = 0u;
  uint8 u8SrcLen = 0u;
  uint8 u8DstLen = 0u;
  char acSrc[BF_SYNC_DEV_CAP];
  char acDst[BF_SYNC_DEV_CAP];
  const char *pcJson = NULL;
  size_t uJsonLen = 0u;

  if ((NULL == pu8Payload) || (u32Len < 10u))
  {
    return;
  }
  u32ReqID = sync__rpc_get_u32_be(pu8Payload);
  u32Field2 = sync__rpc_get_u32_be(pu8Payload + 4u);
  u8SrcLen = pu8Payload[8u];
  u8DstLen = pu8Payload[9u];
  if ((u8SrcLen >= sizeof(acSrc)) || (u8DstLen >= sizeof(acDst)) ||
      ((uint32)(10u + u8SrcLen + u8DstLen) > u32Len))
  {
    return;
  }
  memcpy(acSrc, pu8Payload + 10u, u8SrcLen);
  acSrc[u8SrcLen] = '\0';
  memcpy(acDst, pu8Payload + 10u + u8SrcLen, u8DstLen);
  acDst[u8DstLen] = '\0';
  if ('\0' == acSrc[0])
  {
    bf_str_copy(acSrc, sizeof(acSrc), pcFromPeerID);
  }
  pcJson = (const char *)(pu8Payload + 10u + u8SrcLen + u8DstLen);
  uJsonLen = (size_t)u32Len - (size_t)(10u + u8SrcLen + u8DstLen);

  /* 星型拓扑中继：目标设备不是本机且本机直连目标时透明转发 */
  if (('\0' != acDst[0]) && (0 != strcmp(acDst, g_stSync.acLocalDevID)))
  {
    if ((DM_TRUE == sync_peer_is_connected(acDst)) && (DM_TRUE == sync_peer_is_authed(acDst)))
    {
      (void)sync__rpc_send_raw(acDst, u16OpID, u8FrameFlags, u32ReqID, u32Field2, acSrc, acDst,
                               pcJson, uJsonLen);
    }
    else if (BF_SYNC_RPC_OP_REQ == u16OpID)
    {
      static const char s_acErr[] = "{\"ok\":false,\"error\":{\"code\":-5,\"message\":\"target "
                                    "device offline\"}}";
      (void)sync__rpc_send_raw(pcFromPeerID, BF_SYNC_RPC_OP_RESP, 0u, u32ReqID,
                               (uint32)(int32)DM_NOT_FOUND, g_stSync.acLocalDevID, acSrc, s_acErr,
                               sizeof(s_acErr) - 1u);
    }
    return;
  }

  if ((BF_SYNC_RPC_OP_REQ == u16OpID) || (BF_SYNC_RPC_OP_RESP == u16OpID))
  {
    char *pcCopy = (char *)dm_malloc_tag(uJsonLen + 1u, DM_MEM_TAG_LINK_FRAME);
    if (NULL == pcCopy)
    {
      return;
    }
    if (uJsonLen > 0u)
    {
      memcpy(pcCopy, pcJson, uJsonLen);
    }
    pcCopy[uJsonLen] = '\0';

    if (BF_SYNC_RPC_OP_REQ == u16OpID)
    {
      if (NULL != g_pfRpcOnReq)
      {
        g_pfRpcOnReq(acSrc, u32ReqID, u32Field2, u8FrameFlags, pcCopy, uJsonLen, g_pvRpcUser);
      }
      else
      {
        static const char s_acUn[] = "{\"ok\":false,\"error\":{\"code\":-17,\"message\":\"peer rpc "
                                     "handler not mounted\"}}";
        (void)bf_svc_sync_rpc_reply(acSrc, u32ReqID, DM_UNSUPPORTED, s_acUn, sizeof(s_acUn) - 1u);
      }
    }
    else
    {
      sync__rpc_handle_resp(u32ReqID, (int)(int32)u32Field2, pcCopy, uJsonLen);
    }
    if (0u != (u8FrameFlags & (uint8)DM_FRAME_F_SENSITIVE))
    {
      dm_crypto_zero(pcCopy, uJsonLen);
    }
    dm_free_tag(pcCopy);
  }
  else if (BF_SYNC_RPC_OP_STREAM_PUSH == u16OpID)
  {
    sync__stream_on_pty_frame(acSrc, (uint16)(u32Field2 & 0xFFFFu), (const uint8 *)pcJson,
                              (uint32)uJsonLen);
  }
}

int bf_svc_sync_send_blob(dm_in const char *pcPeerID, dm_in uint16 u16SubOp,
                          dm_in const void *pvPayload, dm_in uint32 u32Len)
{
  uint8 *pu8Frame = NULL;
  dm_frame_head_st stHead;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((DM_FALSE == sync__tr_is_running()) || (u32Len > BF_CHAN_MAX_FRAME_BLOB_MEDIA))
  {
    return DM_OVERFLOW;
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
  if ((NULL != pcPeerID) && ('\0' != pcPeerID[0]))
  {
    iRc = peer_send_chan(pcPeerID, BF_CHAN_ID_BLOB_MEDIA, pu8Frame, DM_FRAME_HEAD + u32Len);
  }
  else
  {
    for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
    {
      if ((DM_TRUE == g_stSync.astPeers[u32I].bUsed) &&
          (DM_TRUE == g_stSync.astPeers[u32I].bAuthed) &&
          (DM_TRUE == g_stSync.astPeers[u32I].bConnected))
      {
        (void)peer_send_chan(g_stSync.astPeers[u32I].acPeerID, BF_CHAN_ID_BLOB_MEDIA, pu8Frame,
                             DM_FRAME_HEAD + u32Len);
      }
    }
  }
  dm_free_tag(pu8Frame);
  return iRc;
}

/* ========================================================================== */
/* 传输辅助：流写帧与 HELLO 编解码                                             */
/* ========================================================================== */

typedef struct bf__sync_stream_wr
{
  dm_write_st stReq;
  uint8 *pu8Buf;
} bf__sync_stream_wr_st;

void sync__tr_hex_encode(dm_in const uint8 *pu8In, dm_in size_t uLen, dm_out char *pcOut)
{
  if ((NULL == pcOut) || ((NULL == pu8In) && (uLen > 0u)))
  {
    return;
  }
  (void)dm_hex_encode(pu8In, uLen, pcOut, (uLen * 2u) + 1u, DM_HEX_FLAG_LOWER);
}

static void sync__tr_on_stream_write_done(dm_io dm_write_st *pstReq, dm_in int iStatus)
{
  bf__sync_stream_wr_st *pstWr = (bf__sync_stream_wr_st *)pstReq->data;
  (void)iStatus;
  if (NULL != pstWr)
  {
    if (NULL != pstWr->pu8Buf)
    {
      dm_free_tag(pstWr->pu8Buf);
    }
    dm_free_tag(pstWr);
  }
}

int sync__tr_write_stream_chan(dm_io dm_tcp_st *pstTcp, dm_in uint8 u8ChanID,
                               dm_in const uint8 *pu8DmFrame, dm_in uint32 u32DmFrameLen)
{
  bf__sync_stream_wr_st *pstWr = NULL;
  dm_buf_st stBuf;

  if ((NULL == pstTcp) || (NULL == pu8DmFrame) || (0u == u32DmFrameLen))
  {
    return DM_LINK_ERR_STATE;
  }
  pstWr = (bf__sync_stream_wr_st *)dm_calloc_tag(1u, sizeof(*pstWr), DM_MEM_TAG_LINK_FRAME);
  if (NULL == pstWr)
  {
    BF_DFX_WARN_RL(&g_stSyncRpcSendFailRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u,
                   (&(bf_dfx_ctx_st){.pcOp = "SYNC_RPC_SEND_FAIL", .i32Rc = DM_ALLOC}),
                   "site=stream_wr_ctx chan=%u frame_len=%u", (unsigned)u8ChanID,
                   (unsigned)u32DmFrameLen);
    return DM_ALLOC;
  }
  pstWr->pu8Buf = (uint8 *)dm_malloc_tag((size_t)u32DmFrameLen + 1u, DM_MEM_TAG_LINK_FRAME);
  if (NULL == pstWr->pu8Buf)
  {
    dm_free_tag(pstWr);
    BF_DFX_WARN_RL(&g_stSyncRpcSendFailRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u,
                   (&(bf_dfx_ctx_st){.pcOp = "SYNC_RPC_SEND_FAIL", .i32Rc = DM_ALLOC}),
                   "site=stream_wr_buf chan=%u frame_len=%u", (unsigned)u8ChanID,
                   (unsigned)u32DmFrameLen);
    return DM_ALLOC;
  }
  pstWr->pu8Buf[0] = u8ChanID;
  memcpy(pstWr->pu8Buf + 1u, pu8DmFrame, u32DmFrameLen);
  pstWr->stReq.data = pstWr;
  stBuf = dm_buf_init((char *)pstWr->pu8Buf, (unsigned int)(u32DmFrameLen + 1u));
  if (0 !=
      dm_write(&pstWr->stReq, (dm_stream_st *)pstTcp, &stBuf, 1u, sync__tr_on_stream_write_done))
  {
    dm_free_tag(pstWr->pu8Buf);
    dm_free_tag(pstWr);
    return DM_IO;
  }
  return DM_OK;
}

int sync__tr_send_stream_framed(dm_io dm_tcp_st *pstTcp, dm_in uint8 u8ChanID, dm_in uint16 u16OpID,
                                dm_in uint32 u32Seq, dm_in const void *pvPayload,
                                dm_in uint32 u32Len)
{
  uint8 *pu8Frame = NULL;
  dm_frame_head_st stHead;
  int iRc = DM_OK;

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
  stHead.u.stNotify.u16TopicID = u16OpID;
  stHead.u.stNotify.u32Seq = u32Seq;
  stHead.u32Len = u32Len;
  (void)dm_frame_put(pu8Frame, &stHead);
  if ((u32Len > 0u) && (NULL != pvPayload))
  {
    memcpy(pu8Frame + DM_FRAME_HEAD, pvPayload, u32Len);
  }
  iRc = sync__tr_write_stream_chan(pstTcp, u8ChanID, pu8Frame, DM_FRAME_HEAD + u32Len);
  dm_free_tag(pu8Frame);
  return iRc;
}

int sync__tr_hello_build_json(dm_in const bf_sync_hello_info_st *pstInfo,
                              dm_in uint16 u16ListenPort, dm_out char **ppcJsonOut,
                              dm_out size_t *puLenOut)
{
  dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
  dm_json_mut_val_t *pstObj = NULL;
  char *pcRaw = NULL;

  *ppcJsonOut = NULL;
  *puLenOut = 0u;
  if (NULL == pstDoc)
  {
    return DM_ALLOC;
  }
  pstObj = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstObj);
  (void)dm_json_mut_obj_add_int(pstDoc, pstObj, "proto_ver", (int64)BF_WIRE_CURRENT_PROTO_VER);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "device_id", pstInfo->acDeviceID);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "name", pstInfo->acName);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "os", pstInfo->acOs);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "device_form_factor", pstInfo->acFormFactor);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "role", pstInfo->acRole);
  (void)dm_json_mut_obj_add_int(pstDoc, pstObj, "role_tier", (int64)pstInfo->u32RoleTier);
  (void)dm_json_mut_obj_add_u64(pstDoc, pstObj, "cluster_epoch", pstInfo->u64ClusterEpoch);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "primary_device_id", pstInfo->acPrimaryDeviceID);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "group_tag", pstInfo->acGroupTag);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "ed25519_pub", pstInfo->acEd25519PubHex);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "nonce", pstInfo->acNonce);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "sig_hex", pstInfo->acSigHex);
  (void)dm_json_mut_obj_add_int(pstDoc, pstObj, "sync_port", (int64)u16ListenPort);
  pcRaw = dm_json_write(pstDoc, puLenOut);
  dm_json_mut_free(pstDoc);
  if (NULL == pcRaw)
  {
    return DM_ALLOC;
  }
  *ppcJsonOut = pcRaw;
  return DM_OK;
}

bool_t sync__tr_hello_parse_json(dm_in const char *pcJson, dm_in uint32 u32Len,
                                 dm_out bf_sync_hello_info_st *pstInfo, dm_out uint16 *pu16SyncPort)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, (size_t)u32Len, 65536u, &iErr);
  const dm_json_val_t *pstR = NULL;

  if (NULL == pstDoc)
  {
    return DM_FALSE;
  }
  pstR = dm_json_doc_root(pstDoc);
  memset(pstInfo, 0, sizeof(*pstInfo));
  bf_str_copy(pstInfo->acDeviceID, sizeof(pstInfo->acDeviceID),
              dm_json_str(pstR, "/device_id", ""));
  bf_str_copy(pstInfo->acName, sizeof(pstInfo->acName),
              dm_json_str(pstR, "/name", pstInfo->acDeviceID));
  bf_str_copy(pstInfo->acOs, sizeof(pstInfo->acOs), dm_json_str(pstR, "/os", "desktop"));
  bf_str_copy(pstInfo->acFormFactor, sizeof(pstInfo->acFormFactor),
              dm_json_str(pstR, "/device_form_factor", "desktop"));
  bf_str_copy(pstInfo->acRole, sizeof(pstInfo->acRole), dm_json_str(pstR, "/role", "follower"));
  pstInfo->u32RoleTier = (uint32)dm_json_u64(pstR, "/role_tier", 20u);
  pstInfo->u64ClusterEpoch = dm_json_u64(pstR, "/cluster_epoch", 1u);
  bf_str_copy(pstInfo->acPrimaryDeviceID, sizeof(pstInfo->acPrimaryDeviceID),
              dm_json_str(pstR, "/primary_device_id", ""));
  bf_str_copy(pstInfo->acGroupTag, sizeof(pstInfo->acGroupTag),
              dm_json_str(pstR, "/group_tag", ""));
  bf_str_copy(pstInfo->acEd25519PubHex, sizeof(pstInfo->acEd25519PubHex),
              dm_json_str(pstR, "/ed25519_pub", ""));
  bf_str_copy(pstInfo->acNonce, sizeof(pstInfo->acNonce), dm_json_str(pstR, "/nonce", ""));
  bf_str_copy(pstInfo->acSigHex, sizeof(pstInfo->acSigHex), dm_json_str(pstR, "/sig_hex", ""));
  *pu16SyncPort = (uint16)dm_json_u64(pstR, "/sync_port", 0u);
  dm_json_doc_free(pstDoc);
  return DM_TRUE;
}
