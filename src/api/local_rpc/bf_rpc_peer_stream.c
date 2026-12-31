/**
 ******************************************************************************
 * @file    bf_rpc_peer_stream.c
 * @brief   BF-523 L4 跨机 PTY 与 CUA 实时推流、分片重组、drop-oldest 背压与 peer_lost 清理：
 *          - 远端侧：按需登记远程 PTY 虚拟订阅（拦截 BF_TOPIC_TERM_STREAM -> Channel 2 0x3022u）
 *            及远程 CUA 观察者表（原始 JPEG 经 Channel 4 0x20u <=240KB 直发或 <=200KB/片）；
 *          - 发送背压：单目标单槽 drop-oldest 最新帧覆写，绝不堆积队列；
 *          - 控制端侧：重组分片转 data:image/jpeg;base64 推本地 UI，重写远端 PTY term_id；
 *          - 断连清理：peer_lost 释放所有订阅/重组缓冲/定时器，确保空载 0 定时器 0 泄漏。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.pstream"

#include "bf_rpc_priv.h"
#include "common/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int bf_svc_push_sub_add(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32TopicMask);
extern void bf_svc_push_sub_remove(dm_in dm_conn_id_t u64ConnID);

#define BF_CUA_WIRE_MAGIC 0x4243u
#define BF_CUA_WIRE_HDR_BYTES 24u
#define BF_CUA_WIRE_KIND_JPEG_CHUNK 1u
#define BF_CUA_WIRE_KIND_STATE_JSON 2u
#define BF_CUA_DIRECT_FRAME_MAX (240u * 1024u)
#define BF_CUA_CHUNK_PAYLOAD_MAX (200u * 1024u)
#define BF_CUA_FRAME_MAX_CHUNKS 16u
#define BF_CUA_FRAME_MAX_TOTAL (2u * 1024u * 1024u)
#define BF_CUA_REMOTE_SUB_MAX 4u
#define BF_CUA_REASM_MAX 4u
#define BF_TERM_REMOTE_SUB_MAX 32u
#define BF_CUA_DRAIN_RETRY_MS 20u

typedef struct bf__cua_peer_sub
{
  bool_t bUsed;
  char acPeerID[64];
  uint32 u32StreamID;
  bool_t bTxBusy;
  bool_t bHasPending;
  uint8 *pu8PendingJpeg;
  size_t uPendingLen;
  uint32 u32PendingSeq;
  uint16 u16PendingW;
  uint16 u16PendingH;
  uint32 u32PendingLatencyMs;
  uint64 u64DroppedFrames;
  bf_sched_deadline_st stDrainDl;
  bool_t bDrainDlInit;
} bf__cua_peer_sub_st;

typedef struct bf__cua_reasm_slot
{
  bool_t bUsed;
  char acSrcPeerID[64];
  uint32 u32StreamID;
  uint32 u32FrameSeq;
  uint16 u16ChunkCnt;
  uint16 u16ReceivedMask;
  uint16 u16Width;
  uint16 u16Height;
  uint32 u32LatencyMs;
  uint8 *pu8Buf;
  size_t uBufCap;
  size_t uTotalLen;
} bf__cua_reasm_slot_st;

typedef struct bf__term_peer_sub
{
  bool_t bUsed;
  uint32 u32LocalTermID;
  char acPeerID[64];
} bf__term_peer_sub_st;

static bf__cua_peer_sub_st g_astCuaSubs[BF_CUA_REMOTE_SUB_MAX];
static bf__cua_reasm_slot_st g_astCuaReasm[BF_CUA_REASM_MAX];
static bf__term_peer_sub_st g_astTermSubs[BF_TERM_REMOTE_SUB_MAX];
static uint32 g_u32TermSubCount = 0u;
static uint32 g_u32NextCuaStreamID = 1u;
static uint64 g_u64TotalCuaDropped = 0u;
static bf_dfx_rl_bucket_st s_stPsDirectReqRl;

/* ======================== 大端编解码辅助 ======================== */

static void bf__ps_put_u16_be(dm_out uint8 au8[2], dm_in uint16 u16V)
{
  au8[0] = (uint8)((u16V >> 8u) & 0xFFu);
  au8[1] = (uint8)(u16V & 0xFFu);
}

static void bf__ps_put_u32_be(dm_out uint8 au8[4], dm_in uint32 u32V)
{
  au8[0] = (uint8)((u32V >> 24u) & 0xFFu);
  au8[1] = (uint8)((u32V >> 16u) & 0xFFu);
  au8[2] = (uint8)((u32V >> 8u) & 0xFFu);
  au8[3] = (uint8)(u32V & 0xFFu);
}

static uint16 bf__ps_get_u16_be(dm_in const uint8 au8[2])
{
  return (uint16)(((uint16)au8[0] << 8u) | (uint16)au8[1]);
}

static uint32 bf__ps_get_u32_be(dm_in const uint8 au8[4])
{
  return ((uint32)au8[0] << 24u) | ((uint32)au8[1] << 16u) | ((uint32)au8[2] << 8u) |
         (uint32)au8[3];
}

static void bf__ps_cua_sub_reset_fields(dm_io bf__cua_peer_sub_st *pstS)
{
  pstS->bUsed = DM_FALSE;
  pstS->acPeerID[0] = '\0';
  pstS->u32StreamID = 0u;
  pstS->bTxBusy = DM_FALSE;
  pstS->bHasPending = DM_FALSE;
  pstS->pu8PendingJpeg = NULL;
  pstS->uPendingLen = 0u;
  pstS->u32PendingSeq = 0u;
  pstS->u16PendingW = 0u;
  pstS->u16PendingH = 0u;
  pstS->u32PendingLatencyMs = 0u;
  pstS->u64DroppedFrames = 0u;
}

static void bf__ps_cua_sub_clear(dm_io bf__cua_peer_sub_st *pstS)
{
  if (NULL == pstS)
  {
    return;
  }
  if (DM_TRUE == pstS->bDrainDlInit)
  {
    bf_sched_deadline_fini(&pstS->stDrainDl);
    pstS->bDrainDlInit = DM_FALSE;
  }
  if (NULL != pstS->pu8PendingJpeg)
  {
    dm_free_tag(pstS->pu8PendingJpeg);
    pstS->pu8PendingJpeg = NULL;
  }
  bf__ps_cua_sub_reset_fields(pstS);
}

static void bf__ps_reasm_clear(dm_io bf__cua_reasm_slot_st *pstR)
{
  if (NULL == pstR)
  {
    return;
  }
  if (NULL != pstR->pu8Buf)
  {
    dm_free_tag(pstR->pu8Buf);
    pstR->pu8Buf = NULL;
  }
  memset(pstR, 0, sizeof(*pstR));
}

static void bf__ps_emit_direct_peer_required(dm_in const char *pcPeerID)
{
  bf_jbuf_st stB;
  bf_dfx_ctx_st stDfx = {.pcOp = "CUA_DIRECT_PEER_REQUIRED"};

  BF_DFX_WARN_RL(&s_stPsDirectReqRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx, "peer=%s",
                 (NULL != pcPeerID) ? pcPeerID : "-");
  bf__jbuf_init(&stB, 192u);
  bf__jbuf_append(&stB, "{\"kind\":\"cua_state\",\"status\":\"disconnected\"");
  bf__jbuf_kv_str(&stB, DM_TRUE, "target_device_id", g_stLocalRpc.acLocalDeviceID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "error", "direct_peer_required");
  bf__jbuf_append(&stB, "}");
  if (NULL != stB.pcBuf)
  {
    (void)bf_svc_sync_stream_push_pty(pcPeerID, BF_TOPIC_TOOL_STATE, stB.pcBuf, (uint32)stB.uLen);
  }
  bf__jbuf_fini(&stB);
}

/* ======================== 1. 远端 CUA 订阅、分片发送与 drop-oldest 背压 ========================
 */

static int bf__ps_cua_tx_now(dm_io bf__cua_peer_sub_st *pstS, dm_in const uint8 *pu8Jpeg,
                             dm_in size_t uLen, dm_in uint32 u32Seq, dm_in uint16 u16W,
                             dm_in uint16 u16H, dm_in uint32 u32LatencyMs)
{
  uint16 u16ChunkCnt = 1u;
  uint16 u16Idx = 0u;
  uint8 *pu8Pkt = NULL;
  size_t uMaxPay = 0u;
  int iRc = DM_OK;

  if ((NULL == pu8Jpeg) || (0u == uLen) || (uLen > BF_CUA_FRAME_MAX_TOTAL))
  {
    return DM_OVERFLOW;
  }
  if (uLen <= BF_CUA_DIRECT_FRAME_MAX)
  {
    u16ChunkCnt = 1u;
    uMaxPay = uLen;
  }
  else
  {
    u16ChunkCnt = (uint16)((uLen + BF_CUA_CHUNK_PAYLOAD_MAX - 1u) / BF_CUA_CHUNK_PAYLOAD_MAX);
    if (u16ChunkCnt > BF_CUA_FRAME_MAX_CHUNKS)
    {
      return DM_OVERFLOW;
    }
    uMaxPay = BF_CUA_CHUNK_PAYLOAD_MAX;
  }

  pu8Pkt = (uint8 *)dm_malloc_tag(BF_CUA_WIRE_HDR_BYTES + uMaxPay, BF_RPC_MEM_TAG);
  if (NULL == pu8Pkt)
  {
    return DM_ALLOC;
  }
  for (u16Idx = 0u; u16Idx < u16ChunkCnt; u16Idx++)
  {
    size_t uOff = (1u == u16ChunkCnt) ? 0u : ((size_t)u16Idx * BF_CUA_CHUNK_PAYLOAD_MAX);
    size_t uRem = uLen - uOff;
    size_t uPay = (uRem > uMaxPay) ? uMaxPay : uRem;

    bf__ps_put_u16_be(pu8Pkt + 0u, BF_CUA_WIRE_MAGIC);
    pu8Pkt[2u] = BF_CUA_WIRE_KIND_JPEG_CHUNK;
    pu8Pkt[3u] = 0u;
    bf__ps_put_u32_be(pu8Pkt + 4u, pstS->u32StreamID);
    bf__ps_put_u32_be(pu8Pkt + 8u, u32Seq);
    bf__ps_put_u16_be(pu8Pkt + 12u, u16Idx);
    bf__ps_put_u16_be(pu8Pkt + 14u, u16ChunkCnt);
    bf__ps_put_u16_be(pu8Pkt + 16u, u16W);
    bf__ps_put_u16_be(pu8Pkt + 18u, u16H);
    bf__ps_put_u32_be(pu8Pkt + 20u, u32LatencyMs);
    memcpy(pu8Pkt + BF_CUA_WIRE_HDR_BYTES, pu8Jpeg + uOff, uPay);

    iRc = bf_svc_sync_stream_push_media(pstS->acPeerID, BF_BLOB_SUB_STREAM_PUSH_CUA, pu8Pkt,
                                        (uint32)(BF_CUA_WIRE_HDR_BYTES + uPay));
    if (DM_OK != iRc)
    {
      break;
    }
  }
  dm_free_tag(pu8Pkt);
  return iRc;
}

static void bf__ps_cua_store_pending(dm_io bf__cua_peer_sub_st *pstS, dm_in const uint8 *pu8Jpeg,
                                     dm_in size_t uLen, dm_in uint32 u32Seq, dm_in uint16 u16W,
                                     dm_in uint16 u16H, dm_in uint32 u32LatencyMs)
{
  uint8 *pu8Copy = (uint8 *)dm_malloc_tag(uLen, BF_RPC_MEM_TAG);
  if (NULL == pu8Copy)
  {
    return;
  }
  memcpy(pu8Copy, pu8Jpeg, uLen);
  if (DM_TRUE == pstS->bHasPending)
  {
    pstS->u64DroppedFrames++;
    g_u64TotalCuaDropped++;
  }
  if (NULL != pstS->pu8PendingJpeg)
  {
    dm_free_tag(pstS->pu8PendingJpeg);
  }
  pstS->pu8PendingJpeg = pu8Copy;
  pstS->uPendingLen = uLen;
  pstS->u32PendingSeq = u32Seq;
  pstS->u16PendingW = u16W;
  pstS->u16PendingH = u16H;
  pstS->u32PendingLatencyMs = u32LatencyMs;
  pstS->bHasPending = DM_TRUE;
}

static void bf__ps_cua_drain_timer_cb(dm_io void *pvUser)
{
  bf__cua_peer_sub_st *pstS = (bf__cua_peer_sub_st *)pvUser;
  int iRc = DM_OK;

  if ((NULL == pstS) || (DM_FALSE == pstS->bUsed) || (DM_FALSE == pstS->bHasPending))
  {
    return;
  }
  if (DM_FALSE == bf_svc_sync_is_direct_peer(pstS->acPeerID))
  {
    bf__ps_emit_direct_peer_required(pstS->acPeerID);
    bf__ps_cua_sub_clear(pstS);
    return;
  }
  iRc = bf__ps_cua_tx_now(pstS, pstS->pu8PendingJpeg, pstS->uPendingLen, pstS->u32PendingSeq,
                          pstS->u16PendingW, pstS->u16PendingH, pstS->u32PendingLatencyMs);
  if (DM_BUSY == iRc)
  {
    bf_sched_deadline_rearm(&pstS->stDrainDl, DM_TRUE,
                            (uint64)bf_now_mono_ms() + BF_CUA_DRAIN_RETRY_MS);
    return;
  }
  if (NULL != pstS->pu8PendingJpeg)
  {
    dm_free_tag(pstS->pu8PendingJpeg);
    pstS->pu8PendingJpeg = NULL;
  }
  pstS->uPendingLen = 0u;
  pstS->bHasPending = DM_FALSE;
  pstS->bTxBusy = DM_FALSE;
}

static void bf__ps_cua_arm_drain(dm_io bf__cua_peer_sub_st *pstS)
{
  if (DM_FALSE == pstS->bDrainDlInit)
  {
    bf_sched_deadline_init(&pstS->stDrainDl, bf__ps_cua_drain_timer_cb, pstS);
    pstS->bDrainDlInit = DM_TRUE;
  }
  bf_sched_deadline_rearm(&pstS->stDrainDl, DM_TRUE,
                          (uint64)bf_now_mono_ms() + BF_CUA_DRAIN_RETRY_MS);
}

int bf__rpc_peer_stream_cua_sub_add(dm_in const char *pcPeerID)
{
  uint32 u32I = 0u;
  bf__cua_peer_sub_st *pstFree = NULL;

  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return DM_INVALID;
  }
  if (DM_FALSE == bf_svc_sync_is_direct_peer(pcPeerID))
  {
    bf__ps_emit_direct_peer_required(pcPeerID);
    return DM_UNSUPPORTED;
  }
  for (u32I = 0u; u32I < BF_CUA_REMOTE_SUB_MAX; u32I++)
  {
    if ((DM_TRUE == g_astCuaSubs[u32I].bUsed) &&
        (0 == strcmp(g_astCuaSubs[u32I].acPeerID, pcPeerID)))
    {
      g_astCuaSubs[u32I].u32StreamID = g_u32NextCuaStreamID++;
      return DM_OK;
    }
    if ((DM_FALSE == g_astCuaSubs[u32I].bUsed) && (NULL == pstFree))
    {
      pstFree = &g_astCuaSubs[u32I];
    }
  }
  if (NULL == pstFree)
  {
    return DM_BUSY;
  }
  bf__ps_cua_sub_reset_fields(pstFree);
  pstFree->bUsed = DM_TRUE;
  pstFree->u32StreamID = g_u32NextCuaStreamID++;
  bf_str_copy(pstFree->acPeerID, sizeof(pstFree->acPeerID), pcPeerID);
  BF_DFX_DEBUG((&(bf_dfx_ctx_st){.pcOp = "CUA_SUB_ADD"}), "peer=%s stream_id=%u", pcPeerID,
               (unsigned)pstFree->u32StreamID);
  return DM_OK;
}

void bf__rpc_peer_stream_cua_sub_remove(dm_in const char *pcPeerID)
{
  uint32 u32I = 0u;
  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_CUA_REMOTE_SUB_MAX; u32I++)
  {
    if ((DM_TRUE == g_astCuaSubs[u32I].bUsed) &&
        (0 == strcmp(g_astCuaSubs[u32I].acPeerID, pcPeerID)))
    {
      bf__ps_cua_sub_clear(&g_astCuaSubs[u32I]);
    }
  }
}

uint32 bf__rpc_peer_stream_cua_sub_count(void)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;
  for (u32I = 0u; u32I < BF_CUA_REMOTE_SUB_MAX; u32I++)
  {
    if (DM_TRUE == g_astCuaSubs[u32I].bUsed)
    {
      u32Cnt++;
    }
  }
  return u32Cnt;
}

uint64 bf__rpc_peer_stream_cua_dropped_count(void)
{
  return g_u64TotalCuaDropped;
}

void bf__rpc_peer_stream_cua_flush_pending(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_CUA_REMOTE_SUB_MAX; u32I++)
  {
    bf__cua_peer_sub_st *pstS = &g_astCuaSubs[u32I];
    if ((DM_TRUE == pstS->bUsed) && (DM_TRUE == pstS->bHasPending))
    {
      int iRc =
          bf__ps_cua_tx_now(pstS, pstS->pu8PendingJpeg, pstS->uPendingLen, pstS->u32PendingSeq,
                            pstS->u16PendingW, pstS->u16PendingH, pstS->u32PendingLatencyMs);
      if (DM_BUSY != iRc)
      {
        if (NULL != pstS->pu8PendingJpeg)
        {
          dm_free_tag(pstS->pu8PendingJpeg);
          pstS->pu8PendingJpeg = NULL;
        }
        pstS->uPendingLen = 0u;
        pstS->bHasPending = DM_FALSE;
        pstS->bTxBusy = DM_FALSE;
      }
    }
  }
}

void bf__rpc_peer_stream_cua_broadcast(dm_in const uint8 *pu8Jpeg, dm_in size_t uLen,
                                       dm_in uint32 u32Seq, dm_in uint16 u16W, dm_in uint16 u16H,
                                       dm_in uint32 u32LatencyMs)
{
  uint32 u32I = 0u;

  if ((NULL == pu8Jpeg) || (0u == uLen) || (uLen > BF_CUA_FRAME_MAX_TOTAL))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_CUA_REMOTE_SUB_MAX; u32I++)
  {
    bf__cua_peer_sub_st *pstS = &g_astCuaSubs[u32I];
    int iRc = DM_OK;

    if (DM_FALSE == pstS->bUsed)
    {
      continue;
    }
    if (DM_FALSE == bf_svc_sync_is_direct_peer(pstS->acPeerID))
    {
      bf__ps_emit_direct_peer_required(pstS->acPeerID);
      bf__ps_cua_sub_clear(pstS);
      continue;
    }
    if (DM_TRUE == pstS->bTxBusy)
    {
      bf__ps_cua_store_pending(pstS, pu8Jpeg, uLen, u32Seq, u16W, u16H, u32LatencyMs);
      continue;
    }
    pstS->bTxBusy = DM_TRUE;
    iRc = bf__ps_cua_tx_now(pstS, pu8Jpeg, uLen, u32Seq, u16W, u16H, u32LatencyMs);
    if (DM_BUSY == iRc)
    {
      bf__ps_cua_store_pending(pstS, pu8Jpeg, uLen, u32Seq, u16W, u16H, u32LatencyMs);
      bf__ps_cua_arm_drain(pstS);
      continue;
    }
    pstS->bTxBusy = DM_FALSE;
    if (DM_TRUE == pstS->bHasPending)
    {
      bf__rpc_peer_stream_cua_flush_pending();
    }
  }
}

void bf__rpc_peer_stream_cua_state_broadcast(dm_in const char *pcStateJson, dm_in size_t uJsonLen)
{
  uint32 u32I = 0u;
  uint8 *pu8Pkt = NULL;

  if ((NULL == pcStateJson) || (0u == uJsonLen) ||
      ((BF_CUA_WIRE_HDR_BYTES + uJsonLen) > (BF_CHAN_MAX_FRAME_BLOB_MEDIA - DM_FRAME_HEAD)))
  {
    return;
  }
  pu8Pkt = (uint8 *)dm_malloc_tag(BF_CUA_WIRE_HDR_BYTES + uJsonLen, BF_RPC_MEM_TAG);
  if (NULL == pu8Pkt)
  {
    return;
  }
  for (u32I = 0u; u32I < BF_CUA_REMOTE_SUB_MAX; u32I++)
  {
    bf__cua_peer_sub_st *pstS = &g_astCuaSubs[u32I];
    if (DM_FALSE == pstS->bUsed)
    {
      continue;
    }
    bf__ps_put_u16_be(pu8Pkt + 0u, BF_CUA_WIRE_MAGIC);
    pu8Pkt[2u] = BF_CUA_WIRE_KIND_STATE_JSON;
    pu8Pkt[3u] = 0u;
    bf__ps_put_u32_be(pu8Pkt + 4u, pstS->u32StreamID);
    bf__ps_put_u32_be(pu8Pkt + 8u, 0u);
    bf__ps_put_u16_be(pu8Pkt + 12u, 0u);
    bf__ps_put_u16_be(pu8Pkt + 14u, 1u);
    bf__ps_put_u16_be(pu8Pkt + 16u, 0u);
    bf__ps_put_u16_be(pu8Pkt + 18u, 0u);
    bf__ps_put_u32_be(pu8Pkt + 20u, 0u);
    memcpy(pu8Pkt + BF_CUA_WIRE_HDR_BYTES, pcStateJson, uJsonLen);
    if (DM_OK != bf_svc_sync_stream_push_media(pstS->acPeerID, BF_BLOB_SUB_STREAM_PUSH_CUA, pu8Pkt,
                                               (uint32)(BF_CUA_WIRE_HDR_BYTES + uJsonLen)))
    {
      (void)bf_svc_sync_stream_push_pty(pstS->acPeerID, BF_TOPIC_TOOL_STATE, pcStateJson,
                                        (uint32)uJsonLen);
    }
  }
  dm_free_tag(pu8Pkt);
}

/* ======================== 2. 远端 PTY 虚拟订阅与拦截转发 ======================== */

void bf__rpc_peer_stream_term_sub_add(dm_in uint32 u32LocalTermID, dm_in const char *pcPeerID)
{
  uint32 u32I = 0u;
  bf__term_peer_sub_st *pstFree = NULL;

  if ((0u == u32LocalTermID) || (NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_TERM_REMOTE_SUB_MAX; u32I++)
  {
    if ((DM_TRUE == g_astTermSubs[u32I].bUsed) &&
        (g_astTermSubs[u32I].u32LocalTermID == u32LocalTermID))
    {
      bf_str_copy(g_astTermSubs[u32I].acPeerID, sizeof(g_astTermSubs[u32I].acPeerID), pcPeerID);
      return;
    }
    if ((DM_FALSE == g_astTermSubs[u32I].bUsed) && (NULL == pstFree))
    {
      pstFree = &g_astTermSubs[u32I];
    }
  }
  if (NULL == pstFree)
  {
    return;
  }
  pstFree->bUsed = DM_TRUE;
  pstFree->u32LocalTermID = u32LocalTermID;
  bf_str_copy(pstFree->acPeerID, sizeof(pstFree->acPeerID), pcPeerID);
  if (0u == g_u32TermSubCount)
  {
    (void)bf_svc_push_sub_add(BF_RPC_PEER_TERM_SUB_CONN_ID, (1u << BF_TOPIC_TERM_STREAM));
  }
  g_u32TermSubCount++;
}

void bf__rpc_peer_stream_term_sub_remove_by_term(dm_in uint32 u32LocalTermID)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_TERM_REMOTE_SUB_MAX; u32I++)
  {
    if ((DM_TRUE == g_astTermSubs[u32I].bUsed) &&
        (g_astTermSubs[u32I].u32LocalTermID == u32LocalTermID))
    {
      memset(&g_astTermSubs[u32I], 0, sizeof(g_astTermSubs[u32I]));
      if (g_u32TermSubCount > 0u)
      {
        g_u32TermSubCount--;
      }
    }
  }
  if (0u == g_u32TermSubCount)
  {
    bf_svc_push_sub_remove(BF_RPC_PEER_TERM_SUB_CONN_ID);
  }
}

int bf__rpc_peer_stream_on_local_term_push(dm_in uint16 u16TopicID, dm_in const char *pcJson,
                                           dm_in uint32 u32Len)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  uint32 u32Tid = 0u;
  bool_t bExited = DM_FALSE;
  uint32 u32I = 0u;
  char acPeer[64] = "";

  if ((BF_TOPIC_TERM_STREAM != u16TopicID) || (NULL == pcJson) || (0u == u32Len))
  {
    return DM_OK;
  }
  pstDoc = dm_json_read(pcJson, (size_t)u32Len, 1048576u, &iErr);
  if (NULL == pstDoc)
  {
    return DM_OK;
  }
  pstR = dm_json_doc_root(pstDoc);
  u32Tid = (uint32)dm_json_u64(pstR, "/term_id", 0u);
  bExited = dm_json_bool(pstR, "/exited", DM_FALSE);
  dm_json_doc_free(pstDoc);
  if (0u == u32Tid)
  {
    return DM_OK;
  }
  for (u32I = 0u; u32I < BF_TERM_REMOTE_SUB_MAX; u32I++)
  {
    if ((DM_TRUE == g_astTermSubs[u32I].bUsed) && (g_astTermSubs[u32I].u32LocalTermID == u32Tid))
    {
      bf_str_copy(acPeer, sizeof(acPeer), g_astTermSubs[u32I].acPeerID);
      break;
    }
  }
  if ('\0' != acPeer[0])
  {
    (void)bf_svc_sync_stream_push_pty(acPeer, u16TopicID, pcJson, u32Len);
    if (DM_TRUE == bExited)
    {
      bf__rpc_peer_stream_term_sub_remove_by_term(u32Tid);
    }
  }
  return DM_OK;
}

/* ======================== 3. 控制端入站重组与 PTY 重写 ======================== */

static void bf__ps_deliver_cua_frame(dm_in const char *pcSrcPeerID, dm_in const uint8 *pu8Jpeg,
                                     dm_in size_t uJpegLen, dm_in uint32 u32Seq, dm_in uint32 u32W,
                                     dm_in uint32 u32H, dm_in uint32 u32LatencyMs)
{
  char *pcDataUrl = NULL;
  bf_jbuf_st stPush;

  pcDataUrl = bf__rpc_cua_encode_frame_data_url(pu8Jpeg, uJpegLen, "image/jpeg", &u32W, &u32H);
  if (NULL == pcDataUrl)
  {
    return;
  }
  bf__jbuf_init(&stPush, strlen(pcDataUrl) + 256u);
  bf__jbuf_append(&stPush, "{\"kind\":\"cua_frame\"");
  bf__jbuf_kv_str(&stPush, DM_TRUE, "target_device_id", pcSrcPeerID);
  bf__jbuf_kv_str(&stPush, DM_TRUE, "frame_data_url", pcDataUrl);
  bf__jbuf_kv_u64(&stPush, DM_TRUE, "width", (uint64)u32W);
  bf__jbuf_kv_u64(&stPush, DM_TRUE, "height", (uint64)u32H);
  bf__jbuf_kv_u64(&stPush, DM_TRUE, "frame_seq", (uint64)u32Seq);
  bf__jbuf_kv_u64(&stPush, DM_TRUE, "latency_ms", (uint64)u32LatencyMs);
  bf__jbuf_append(&stPush, "}");
  if (NULL != stPush.pcBuf)
  {
    (void)bf__rpc_ws_send_to_role(DM_ROLE_UI | DM_ROLE_MOBILE, BF_TOPIC_TOOL_STATE, stPush.pcBuf,
                                  (uint32)stPush.uLen, DM_FALSE);
  }
  bf__jbuf_fini(&stPush);
  dm_free_tag(pcDataUrl);
}

static bf__cua_reasm_slot_st *bf__ps_reasm_find_or_alloc(dm_in const char *pcSrcPeerID)
{
  uint32 u32I = 0u;
  bf__cua_reasm_slot_st *pstFree = NULL;

  for (u32I = 0u; u32I < BF_CUA_REASM_MAX; u32I++)
  {
    if ((DM_TRUE == g_astCuaReasm[u32I].bUsed) &&
        (0 == strcmp(g_astCuaReasm[u32I].acSrcPeerID, pcSrcPeerID)))
    {
      return &g_astCuaReasm[u32I];
    }
    if ((DM_FALSE == g_astCuaReasm[u32I].bUsed) && (NULL == pstFree))
    {
      pstFree = &g_astCuaReasm[u32I];
    }
  }
  if (NULL == pstFree)
  {
    bf__ps_reasm_clear(&g_astCuaReasm[0]);
    pstFree = &g_astCuaReasm[0];
  }
  memset(pstFree, 0, sizeof(*pstFree));
  pstFree->bUsed = DM_TRUE;
  bf_str_copy(pstFree->acSrcPeerID, sizeof(pstFree->acSrcPeerID), pcSrcPeerID);
  return pstFree;
}

static void bf__ps_on_cua_media_rx(dm_in const char *pcSrcPeerID, dm_in const uint8 *pu8Data,
                                   dm_in uint32 u32Len)
{
  uint16 u16Magic = 0u;
  uint8 u8Kind = 0u;
  uint32 u32StreamID = 0u;
  uint32 u32Seq = 0u;
  uint16 u16Idx = 0u;
  uint16 u16Cnt = 0u;
  uint16 u16W = 0u;
  uint16 u16H = 0u;
  uint32 u32LatencyMs = 0u;
  const uint8 *pu8Pay = NULL;
  size_t uPayLen = 0u;
  bf__cua_reasm_slot_st *pstSlot = NULL;
  size_t uOff = 0u;

  if ((NULL == pcSrcPeerID) || (NULL == pu8Data) || (u32Len < BF_CUA_WIRE_HDR_BYTES) ||
      (u32Len > (BF_CHAN_MAX_FRAME_BLOB_MEDIA - DM_FRAME_HEAD)))
  {
    return;
  }
  u16Magic = bf__ps_get_u16_be(pu8Data + 0u);
  if (BF_CUA_WIRE_MAGIC != u16Magic)
  {
    return;
  }
  u8Kind = pu8Data[2u];
  u32StreamID = bf__ps_get_u32_be(pu8Data + 4u);
  u32Seq = bf__ps_get_u32_be(pu8Data + 8u);
  u16Idx = bf__ps_get_u16_be(pu8Data + 12u);
  u16Cnt = bf__ps_get_u16_be(pu8Data + 14u);
  u16W = bf__ps_get_u16_be(pu8Data + 16u);
  u16H = bf__ps_get_u16_be(pu8Data + 18u);
  u32LatencyMs = bf__ps_get_u32_be(pu8Data + 20u);
  pu8Pay = pu8Data + BF_CUA_WIRE_HDR_BYTES;
  uPayLen = (size_t)(u32Len - BF_CUA_WIRE_HDR_BYTES);

  if (BF_CUA_WIRE_KIND_STATE_JSON == u8Kind)
  {
    if (uPayLen > 0u)
    {
      (void)bf__rpc_ws_send_to_role(DM_ROLE_UI | DM_ROLE_MOBILE, BF_TOPIC_TOOL_STATE, pu8Pay,
                                    (uint32)uPayLen, DM_FALSE);
    }
    return;
  }
  if ((BF_CUA_WIRE_KIND_JPEG_CHUNK != u8Kind) || (0u == u16Cnt) ||
      (u16Cnt > BF_CUA_FRAME_MAX_CHUNKS) || (u16Idx >= u16Cnt) || (0u == uPayLen))
  {
    return;
  }
  if (1u == u16Cnt)
  {
    bf__ps_deliver_cua_frame(pcSrcPeerID, pu8Pay, uPayLen, u32Seq, (uint32)u16W, (uint32)u16H,
                             u32LatencyMs);
    return;
  }
  if (((u16Idx + 1u) < u16Cnt) && (BF_CUA_CHUNK_PAYLOAD_MAX != uPayLen))
  {
    return;
  }
  uOff = (size_t)u16Idx * BF_CUA_CHUNK_PAYLOAD_MAX;
  if ((uOff + uPayLen) > BF_CUA_FRAME_MAX_TOTAL)
  {
    return;
  }

  pstSlot = bf__ps_reasm_find_or_alloc(pcSrcPeerID);
  if ((pstSlot->u32StreamID != u32StreamID) || (u32Seq > pstSlot->u32FrameSeq))
  {
    size_t uCap = (size_t)u16Cnt * BF_CUA_CHUNK_PAYLOAD_MAX;
    if (uCap > BF_CUA_FRAME_MAX_TOTAL)
    {
      uCap = BF_CUA_FRAME_MAX_TOTAL;
    }
    if (NULL != pstSlot->pu8Buf)
    {
      dm_free_tag(pstSlot->pu8Buf);
      pstSlot->pu8Buf = NULL;
    }
    pstSlot->pu8Buf = (uint8 *)dm_malloc_tag(uCap, BF_RPC_MEM_TAG);
    if (NULL == pstSlot->pu8Buf)
    {
      bf__ps_reasm_clear(pstSlot);
      return;
    }
    pstSlot->uBufCap = uCap;
    pstSlot->u32StreamID = u32StreamID;
    pstSlot->u32FrameSeq = u32Seq;
    pstSlot->u16ChunkCnt = u16Cnt;
    pstSlot->u16ReceivedMask = 0u;
    pstSlot->u16Width = u16W;
    pstSlot->u16Height = u16H;
    pstSlot->u32LatencyMs = u32LatencyMs;
    pstSlot->uTotalLen = 0u;
  }
  else if ((u32Seq < pstSlot->u32FrameSeq) || (u16Cnt != pstSlot->u16ChunkCnt) ||
           (NULL == pstSlot->pu8Buf) || ((uOff + uPayLen) > pstSlot->uBufCap))
  {
    return;
  }

  memcpy(pstSlot->pu8Buf + uOff, pu8Pay, uPayLen);
  pstSlot->u16ReceivedMask |= (uint16)(1u << u16Idx);
  if ((u16Idx + 1u) == u16Cnt)
  {
    pstSlot->uTotalLen = uOff + uPayLen;
  }
  if ((pstSlot->u16ReceivedMask == (uint16)((1u << pstSlot->u16ChunkCnt) - 1u)) &&
      (pstSlot->uTotalLen > 0u))
  {
    bf__ps_deliver_cua_frame(pcSrcPeerID, pstSlot->pu8Buf, pstSlot->uTotalLen, pstSlot->u32FrameSeq,
                             (uint32)pstSlot->u16Width, (uint32)pstSlot->u16Height,
                             pstSlot->u32LatencyMs);
    bf__ps_reasm_clear(pstSlot);
  }
}

static void bf__ps_on_pty_rx(dm_in const char *pcSrcPeerID, dm_in uint16 u16TopicID,
                             dm_in const uint8 *pu8Data, dm_in uint32 u32Len)
{
  const char *pcJson = (const char *)pu8Data;
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  uint32 u32RemoteTid = 0u;
  uint32 u32ProxyTid = 0u;
  bool_t bExited = DM_FALSE;
  const char *pcKeyPos = NULL;
  const char *pcValStart = NULL;
  const char *pcValEnd = NULL;
  bf_jbuf_st stOut;

  if ((NULL == pcJson) || (0u == u32Len))
  {
    return;
  }
  if (BF_TOPIC_TOOL_STATE == u16TopicID)
  {
    (void)push_emit_remote(BF_TOPIC_TOOL_STATE, "cua_state", pcJson, u32Len);
    return;
  }
  if ((BF_TOPIC_BOT == u16TopicID) || (BF_TOPIC_TURN_STREAM == u16TopicID) ||
      (BF_TOPIC_TURN_METRIC == u16TopicID) || (BF_TOPIC_TASK == u16TopicID) ||
      (BF_TOPIC_TODO == u16TopicID))
  {
    bf__rpc_peer_push_on_remote_rx(pcSrcPeerID, u16TopicID, pcJson, u32Len);
    return;
  }
  if (BF_TOPIC_TERM_STREAM != u16TopicID)
  {
    return;
  }

  pstDoc = dm_json_read(pcJson, (size_t)u32Len, 1048576u, &iErr);
  if (NULL == pstDoc)
  {
    return;
  }
  pstR = dm_json_doc_root(pstDoc);
  u32RemoteTid = (uint32)dm_json_u64(pstR, "/term_id", 0u);
  bExited = dm_json_bool(pstR, "/exited", DM_FALSE);
  dm_json_doc_free(pstDoc);

  if ((0u == u32RemoteTid) ||
      (DM_FALSE == bf__rpc_peer_proxy_find_proxy_term(pcSrcPeerID, u32RemoteTid, &u32ProxyTid)))
  {
    return;
  }

  /* 精确重写顶层 "term_id":<remote> 为 <proxy>，其余字节 100% 无损保留 */
  bf__jbuf_init(&stOut, (size_t)u32Len + 32u);
  pcKeyPos = strstr(pcJson, "\"term_id\"");
  if ((NULL != pcKeyPos) && ((size_t)(pcKeyPos - pcJson) < (size_t)u32Len))
  {
    pcValStart = strchr(pcKeyPos + 9u, ':');
    if (NULL != pcValStart)
    {
      pcValStart++;
      while ((pcValStart < (pcJson + u32Len)) && ((' ' == *pcValStart) || ('\t' == *pcValStart)))
      {
        pcValStart++;
      }
      pcValEnd = pcValStart;
      while ((pcValEnd < (pcJson + u32Len)) && (*pcValEnd >= '0') && (*pcValEnd <= '9'))
      {
        pcValEnd++;
      }
      bf__jbuf_append_n(&stOut, pcJson, (size_t)(pcValStart - pcJson));
      bf__jbuf_append_u64(&stOut, (uint64)u32ProxyTid);
      bf__jbuf_append_n(&stOut, pcValEnd, (size_t)((pcJson + u32Len) - pcValEnd));
    }
  }
  if ((NULL != stOut.pcBuf) && (stOut.uLen > 0u))
  {
    (void)push_emit(BF_TOPIC_TERM_STREAM, (DM_TRUE == bExited) ? "term.exit" : "term.output",
                    stOut.pcBuf, (uint32)stOut.uLen);
  }
  bf__jbuf_fini(&stOut);

  if (DM_TRUE == bExited)
  {
    bf__rpc_peer_proxy_remove_proxy_term(u32ProxyTid);
  }
}

void bf__rpc_peer_stream_on_sync_rx(dm_in const char *pcSrcPeerID, dm_in uint8 u8ChanID,
                                    dm_in uint16 u16SubOp, dm_in const uint8 *pu8Data,
                                    dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)pvUser;
  if (BF_CHAN_ID_BLOB_MEDIA == u8ChanID)
  {
    if (BF_BLOB_SUB_STREAM_PUSH_CUA == u16SubOp)
    {
      bf__ps_on_cua_media_rx(pcSrcPeerID, pu8Data, u32Len);
    }
  }
  else if (BF_CHAN_ID_RPC == u8ChanID)
  {
    bf__ps_on_pty_rx(pcSrcPeerID, u16SubOp, pu8Data, u32Len);
  }
}

void bf__rpc_peer_stream_on_peer_lost(dm_in const char *pcPeerID, dm_io void *pvUser)
{
  uint32 u32I = 0u;
  uint32 u32CuaBefore = 0u;
  uint32 u32CuaAfter = 0u;
  uint32 u32Removed = 0u;
  bool_t bHadReasm = DM_FALSE;

  (void)pvUser;
  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return;
  }

  /* 1. 远端侧：移除该对端 CUA 订阅，归零且无本地订阅时立刻销毁抓帧定时器 */
  u32CuaBefore = bf__rpc_peer_stream_cua_sub_count();
  bf__rpc_peer_stream_cua_sub_remove(pcPeerID);
  u32CuaAfter = bf__rpc_peer_stream_cua_sub_count();
  if (u32CuaBefore > u32CuaAfter)
  {
    u32Removed += (u32CuaBefore - u32CuaAfter);
  }
  if ((DM_FALSE == bf__rpc_cua_has_local_sub()) && (0u == u32CuaAfter))
  {
    bf__rpc_cua_stream_stop_internal(DM_FALSE);
  }

  /* 2. 远端侧：移除该对端 PTY 订阅，归零时摘除虚拟推送订阅 */
  for (u32I = 0u; u32I < BF_TERM_REMOTE_SUB_MAX; u32I++)
  {
    if ((DM_TRUE == g_astTermSubs[u32I].bUsed) &&
        (0 == strcmp(g_astTermSubs[u32I].acPeerID, pcPeerID)))
    {
      memset(&g_astTermSubs[u32I], 0, sizeof(g_astTermSubs[u32I]));
      if (g_u32TermSubCount > 0u)
      {
        g_u32TermSubCount--;
      }
      u32Removed++;
    }
  }
  if (0u == g_u32TermSubCount)
  {
    bf_svc_push_sub_remove(BF_RPC_PEER_TERM_SUB_CONN_ID);
  }

  /* 3. 控制端侧：清理远程终端映射并向本地 UI 补发 term.exit(-1) */
  bf__rpc_peer_proxy_on_peer_lost(pcPeerID);

  /* 3.5 BF-617: 清零来自该断线节点的远端非 IDLE Bot 在席状态，防残留假忙碌 */
  bf__rpc_peer_push_on_peer_lost(pcPeerID);

  /* 4. 控制端侧：清理 CUA 重组槽并向本地 UI 补发 cua_state(disconnected) */
  for (u32I = 0u; u32I < BF_CUA_REASM_MAX; u32I++)
  {
    if ((DM_TRUE == g_astCuaReasm[u32I].bUsed) &&
        (0 == strcmp(g_astCuaReasm[u32I].acSrcPeerID, pcPeerID)))
    {
      bf__ps_reasm_clear(&g_astCuaReasm[u32I]);
      bHadReasm = DM_TRUE;
      u32Removed++;
    }
  }
  if (DM_TRUE == bHadReasm)
  {
    bf_jbuf_st stB;
    bf__jbuf_init(&stB, 160u);
    bf__jbuf_append(&stB, "{\"kind\":\"cua_state\",\"status\":\"disconnected\"");
    bf__jbuf_kv_str(&stB, DM_TRUE, "target_device_id", pcPeerID);
    bf__jbuf_append(&stB, "}");
    if (NULL != stB.pcBuf)
    {
      (void)push_emit(BF_TOPIC_TOOL_STATE, "cua_state", stB.pcBuf, (uint32)stB.uLen);
    }
    bf__jbuf_fini(&stB);
  }

  if (0u != u32Removed)
  {
    bf_dfx_ctx_st stDfx = {.pcOp = "PEER_STREAM_CLEANUP", .i32Rc = DM_OK};
    BF_DFX_INFO(&stDfx, "peer=%s removed=%u", pcPeerID, (unsigned)u32Removed);
  }
}

void bf__rpc_peer_stream_fini(void)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_CUA_REMOTE_SUB_MAX; u32I++)
  {
    bf__ps_cua_sub_clear(&g_astCuaSubs[u32I]);
  }
  for (u32I = 0u; u32I < BF_CUA_REASM_MAX; u32I++)
  {
    bf__ps_reasm_clear(&g_astCuaReasm[u32I]);
  }
  memset(g_astTermSubs, 0, sizeof(g_astTermSubs));
  if (g_u32TermSubCount > 0u)
  {
    bf_svc_push_sub_remove(BF_RPC_PEER_TERM_SUB_CONN_ID);
    g_u32TermSubCount = 0u;
  }
  g_u32NextCuaStreamID = 1u;
  g_u64TotalCuaDropped = 0u;
}
