/**
 ******************************************************************************
 * @file    bf_svc_push.c
 * @brief   M2 消息与状态推送服务核心（生命周期、2048 槽环形重放缓冲、
 *          订阅管理、512KB 高水位流式背压与必达保底队列）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.push"

#include "bf_svc_push_priv.h"
#include "bf_dfx_log.h"
#include "common/bf_common_util.h"
#include "../sched/bf_svc_sched.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <string.h>

bf__push_mgr_st g_stPush;
static bf_dfx_rl_bucket_st g_stPushBpRlBkt;
static bf_dfx_rl_bucket_st g_stPushRelDropRlBkt;

uint64 bf__push_now_mono_ms(void)
{
  if (0u != g_stPush.u64OverrideMonoMs)
  {
    return g_stPush.u64OverrideMonoMs;
  }
  return (uint64)bf_now_mono_ms();
}

static bool_t bf__push_is_stream_topic(dm_in uint16 u16TopicID)
{
  return ((BF_PUSH__TOPIC_TURN_STREAM == u16TopicID) ||
          (BF_PUSH__TOPIC_TERM_STREAM == u16TopicID) || (BF_PUSH__TOPIC_VOICE == u16TopicID))
             ? DM_TRUE
             : DM_FALSE;
}

static void bf__push_sub_clear_relq(dm_io bf__push_sub_st *pstSub)
{
  while (pstSub->u32RelCnt > 0u)
  {
    bf__push_reliable_item_st *pstIt = &pstSub->astRelQ[pstSub->u32RelHead];
    if (NULL != pstIt->pu8Json)
    {
      dm_free_tag(pstIt->pu8Json);
      pstIt->pu8Json = NULL;
    }
    pstIt->u32Len = 0u;
    pstSub->u32RelHead = (pstSub->u32RelHead + 1u) % BF_PUSH__RELIABLE_Q_CAP;
    pstSub->u32RelCnt--;
  }
  pstSub->u32RelHead = 0u;
  pstSub->u32RelTail = 0u;
  pstSub->u64StallSinceMs = 0u;
}

static int bf__push_sub_enq_reliable(dm_io bf__push_sub_st *pstSub, dm_in uint16 u16TopicID,
                                     dm_in const void *pvJson, dm_in uint32 u32Len,
                                     dm_in uint64 u64NowMonoMs)
{
  uint8 *pu8Copy = NULL;
  bf__push_reliable_item_st *pstSlot = NULL;

  if (0u == pstSub->u64StallSinceMs)
  {
    pstSub->u64StallSinceMs = u64NowMonoMs;
  }
  else if ((int64)(u64NowMonoMs - pstSub->u64StallSinceMs) >= (int64)BF_PUSH__RELIABLE_STALL_MS)
  {
    dm_conn_id_t u64DeadConn = pstSub->u64ConnID;
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "PUSH_RELQ_STALLED"}), "conn=%llu action=disconnect",
                (unsigned long long)u64DeadConn);
    bf__push_sub_clear_relq(pstSub);
    pstSub->bUsed = DM_FALSE;
    if (NULL != g_stPush.pfDisconnect)
    {
      g_stPush.pfDisconnect(u64DeadConn, g_stPush.pvDisconnectUser);
    }
    return DM_TIMEOUT;
  }

  if (pstSub->u32RelCnt >= BF_PUSH__RELIABLE_Q_CAP)
  {
    /* 队满保底丢弃最旧必达帧并记告警，避免越界 */
    bf__push_reliable_item_st *pstOld = &pstSub->astRelQ[pstSub->u32RelHead];
    uint16 u16DropTopic = pstOld->u16TopicID;
    bf_dfx_ctx_st stDfx = {.pcOp = "PUSH_RELIABLE_DROP", .i32Rc = BF_PUSH__E_BACKPRESSURE};
    bf_dfx_log_emit_rl(DM_LOG_LEVEL_WARN, DM_LOG_MOD, __FILE__, __LINE__, &g_stPushRelDropRlBkt,
                       BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                       "conn=%llu drop_topic=%u new_topic=%u cap=%u",
                       (unsigned long long)pstSub->u64ConnID, (unsigned)u16DropTopic,
                       (unsigned)u16TopicID, (unsigned)BF_PUSH__RELIABLE_Q_CAP);
    dm_free_tag(pstOld->pu8Json);
    pstOld->pu8Json = NULL;
    pstSub->u32RelHead = (pstSub->u32RelHead + 1u) % BF_PUSH__RELIABLE_Q_CAP;
    pstSub->u32RelCnt--;
  }

  pu8Copy = (uint8 *)dm_malloc_tag((size_t)u32Len + 1u, DM_MEM_TAG_LINK_TX);
  if (NULL == pu8Copy)
  {
    return DM_ALLOC;
  }
  if (u32Len > 0u)
  {
    memcpy(pu8Copy, pvJson, u32Len);
  }
  pu8Copy[u32Len] = '\0';

  pstSlot = &pstSub->astRelQ[pstSub->u32RelTail];
  pstSlot->u64GlobalSeq = g_stPush.u64CurrentEmitSeq;
  pstSlot->u16TopicID = u16TopicID;
  pstSlot->u32Len = u32Len;
  pstSlot->pu8Json = pu8Copy;
  pstSub->u32RelTail = (pstSub->u32RelTail + 1u) % BF_PUSH__RELIABLE_Q_CAP;
  pstSub->u32RelCnt++;
  return DM_OK;
}

static void bf__push_on_sweep_fire(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  (void)pstCtx;
  (void)pvUser;
  if (DM_TRUE == g_stPush.bInit)
  {
    (void)push_presence_sweep(bf__push_now_mono_ms());
  }
}

uint64 push_get_boot_epoch(void)
{
  return g_stPush.u64BootEpoch;
}

uint64 push_get_global_seq(void)
{
  return (DM_TRUE == g_stPush.bInit) ? g_stPush.u64GlobalSeq : 0u;
}

uint64 push_get_current_emit_seq(void)
{
  return (DM_TRUE == g_stPush.bInit) ? g_stPush.u64CurrentEmitSeq : 0u;
}

int push_check_replay_range(dm_in uint64 u64LastSeq, dm_out bool_t *pbNeedSnapshotOut,
                            dm_out uint32 *pu32PendingCountOut)
{
  uint64 u64Cur = 0u;
  uint64 u64Oldest = 1u;
  uint32 u32Idx = 0u;

  if (NULL != pbNeedSnapshotOut)
  {
    *pbNeedSnapshotOut = DM_FALSE;
  }
  if (NULL != pu32PendingCountOut)
  {
    *pu32PendingCountOut = 0u;
  }
  if (DM_FALSE == g_stPush.bInit)
  {
    return DM_INVALID;
  }
  u64Cur = g_stPush.u64GlobalSeq;
  if (u64LastSeq == u64Cur)
  {
    return DM_OK;
  }
  if (u64LastSeq > u64Cur)
  {
    if (NULL != pbNeedSnapshotOut)
    {
      *pbNeedSnapshotOut = DM_TRUE;
    }
    return DM_OK;
  }
  if (u64Cur > (uint64)BF_PUSH_RING_CAP)
  {
    u64Oldest = u64Cur - (uint64)BF_PUSH_RING_CAP + 1u;
  }
  if ((u64LastSeq + 1u) < u64Oldest)
  {
    if (NULL != pbNeedSnapshotOut)
    {
      *pbNeedSnapshotOut = DM_TRUE;
    }
    return DM_OK;
  }
  u32Idx = (uint32)(u64LastSeq & (BF_PUSH_RING_CAP - 1u));
  if ((g_stPush.astRing[u32Idx].u64GlobalSeq != (u64LastSeq + 1u)) ||
      (NULL == g_stPush.astRing[u32Idx].pu8Payload))
  {
    if (NULL != pbNeedSnapshotOut)
    {
      *pbNeedSnapshotOut = DM_TRUE;
    }
    return DM_OK;
  }
  if (NULL != pu32PendingCountOut)
  {
    *pu32PendingCountOut = (uint32)(u64Cur - u64LastSeq);
  }
  return DM_OK;
}

int bf_svc_push_init(dm_in const bf_svc_push_hooks_st *pstHooks)
{
  static uint64 s_u64PrevBootEpoch = 0u;
  bf_sched_job_req_st stReq;
  uint64 u64NowUtc = 0u;

  if (DM_TRUE == g_stPush.bInit)
  {
    if (NULL != pstHooks)
    {
      g_stPush.stHooks = *pstHooks;
    }
    return DM_OK;
  }
  memset(&g_stPush, 0, sizeof(g_stPush));
  memset(&g_stPushBpRlBkt, 0, sizeof(g_stPushBpRlBkt));
  memset(&g_stPushRelDropRlBkt, 0, sizeof(g_stPushRelDropRlBkt));
  if (NULL != pstHooks)
  {
    g_stPush.stHooks = *pstHooks;
  }
  g_stPush.bInit = DM_TRUE;
  u64NowUtc = (uint64)bf_now_utc_ms();
  g_stPush.u64BootEpoch = (u64NowUtc > s_u64PrevBootEpoch) ? u64NowUtc : (s_u64PrevBootEpoch + 1u);
  s_u64PrevBootEpoch = g_stPush.u64BootEpoch;

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = "push.presence.sweep";
  stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stReq.u32DelayMs = 3000u;
  stReq.u32RepeatMs = 3000u;
  stReq.pfCb = bf__push_on_sweep_fire;
  (void)sched_schedule(&stReq, &g_stPush.u32SweepJobID);
  return DM_OK;
}

void bf_svc_push_reset_account_session(void)
{
  uint32 u32I = 0u;

  if (DM_FALSE == g_stPush.bInit)
  {
    return;
  }
  for (u32I = 0u; u32I < BF_PUSH_RING_CAP; u32I++)
  {
    if (NULL != g_stPush.astRing[u32I].pu8Payload)
    {
      dm_crypto_zero(g_stPush.astRing[u32I].pu8Payload, g_stPush.astRing[u32I].u32PayloadLen + 1u);
      dm_free_tag(g_stPush.astRing[u32I].pu8Payload);
      g_stPush.astRing[u32I].pu8Payload = NULL;
    }
    g_stPush.astRing[u32I].u64GlobalSeq = 0u;
    g_stPush.astRing[u32I].u16TopicID = 0u;
    g_stPush.astRing[u32I].u32PayloadLen = 0u;
  }
  for (u32I = 0u; u32I < BF_PUSH__SUB_MAX; u32I++)
  {
    if (DM_TRUE == g_stPush.astSubs[u32I].bUsed)
    {
      bf__push_sub_clear_relq(&g_stPush.astSubs[u32I]);
      g_stPush.astSubs[u32I].bUsed = DM_FALSE;
    }
  }
  memset(g_stPush.astBots, 0, sizeof(g_stPush.astBots));
  g_stPush.u64CurrentEmitSeq = 0u;
  g_stPush.u64BootEpoch++;
  g_stPush.u64GlobalSeq += 4096u;
}

void bf_svc_push_fini(void)
{
  if (DM_FALSE == g_stPush.bInit)
  {
    return;
  }
  if (0u != g_stPush.u32SweepJobID)
  {
    (void)sched_cancel(g_stPush.u32SweepJobID);
    g_stPush.u32SweepJobID = 0u;
  }
  bf_svc_push_reset_account_session();
  memset(&g_stPush, 0, sizeof(g_stPush));
  memset(&g_stPushBpRlBkt, 0, sizeof(g_stPushBpRlBkt));
  memset(&g_stPushRelDropRlBkt, 0, sizeof(g_stPushRelDropRlBkt));
}

int bf_svc_push_register_hooks(dm_in const bf_svc_push_hooks_st *pstHooks)
{
  if ((DM_FALSE == g_stPush.bInit) || (NULL == pstHooks))
  {
    return DM_INVALID;
  }
  g_stPush.stHooks = *pstHooks;
  return DM_OK;
}

void bf_svc_push_set_mono_ms(dm_in uint64 u64NowMonoMs)
{
  g_stPush.u64OverrideMonoMs = u64NowMonoMs;
}

void bf_svc_push_set_disconnect_cb(dm_in bf_svc_push_disconnect_fn pfDisconnect, dm_io void *pvUser)
{
  g_stPush.pfDisconnect = pfDisconnect;
  g_stPush.pvDisconnectUser = pvUser;
}

void bf_svc_push_set_state_cb(dm_in bf_svc_push_state_cb pfStateCb, dm_io void *pvUser)
{
  g_stPush.pfStateCb = pfStateCb;
  g_stPush.pvStateUser = pvUser;
}

static int bf__push_sub_add_ex(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32TopicMask,
                               dm_in bool_t bLocalOnly)
{
  uint32 u32I = 0u;
  bf__push_sub_st *pstFree = NULL;

  if ((DM_FALSE == g_stPush.bInit) || (0u == u64ConnID))
  {
    return DM_INVALID;
  }
  for (u32I = 0u; u32I < BF_PUSH__SUB_MAX; u32I++)
  {
    if (DM_TRUE == g_stPush.astSubs[u32I].bUsed)
    {
      if (g_stPush.astSubs[u32I].u64ConnID == u64ConnID)
      {
        g_stPush.astSubs[u32I].u32TopicMask = u32TopicMask;
        g_stPush.astSubs[u32I].bLocalOnly = bLocalOnly;
        return DM_OK;
      }
    }
    else if (NULL == pstFree)
    {
      pstFree = &g_stPush.astSubs[u32I];
    }
  }
  if (NULL == pstFree)
  {
    return DM_BUSY;
  }
  memset(pstFree, 0, sizeof(*pstFree));
  pstFree->bUsed = DM_TRUE;
  pstFree->bLocalOnly = bLocalOnly;
  pstFree->u64ConnID = u64ConnID;
  pstFree->u32TopicMask = u32TopicMask;
  return DM_OK;
}

int bf_svc_push_sub_add(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32TopicMask)
{
  return bf__push_sub_add_ex(u64ConnID, u32TopicMask, DM_FALSE);
}

int bf_svc_push_sub_add_local_only(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32TopicMask)
{
  return bf__push_sub_add_ex(u64ConnID, u32TopicMask, DM_TRUE);
}

void bf_svc_push_sub_remove(dm_in dm_conn_id_t u64ConnID)
{
  uint32 u32I = 0u;

  if (DM_FALSE == g_stPush.bInit)
  {
    return;
  }
  for (u32I = 0u; u32I < BF_PUSH__SUB_MAX; u32I++)
  {
    if ((DM_TRUE == g_stPush.astSubs[u32I].bUsed) &&
        (g_stPush.astSubs[u32I].u64ConnID == u64ConnID))
    {
      bf__push_sub_clear_relq(&g_stPush.astSubs[u32I]);
      g_stPush.astSubs[u32I].bUsed = DM_FALSE;
      return;
    }
  }
}

int bf_svc_push_conn_set_queued(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32QueuedBytes)
{
  uint32 u32I = 0u;

  if (DM_FALSE == g_stPush.bInit)
  {
    return DM_LINK_ERR_STATE;
  }
  for (u32I = 0u; u32I < BF_PUSH__SUB_MAX; u32I++)
  {
    if ((DM_TRUE == g_stPush.astSubs[u32I].bUsed) &&
        (g_stPush.astSubs[u32I].u64ConnID == u64ConnID))
    {
      g_stPush.astSubs[u32I].u32TxQueuedBytes = u32QueuedBytes;
      if (u32QueuedBytes < BF_PUSH__STREAM_HWM_BYTES)
      {
        g_stPush.astSubs[u32I].u64StallSinceMs = 0u;
      }
      return DM_OK;
    }
  }
  return DM_NOT_FOUND;
}

static int bf__push_flush_sub_relq(dm_io bf__push_sub_st *pstSub, dm_in dm_conn_id_t u64ConnID,
                                   dm_out uint32 *pu32FlushedOut)
{
  uint32 u32Flushed = 0u;

  while (pstSub->u32RelCnt > 0u)
  {
    bf__push_reliable_item_st stItem = pstSub->astRelQ[pstSub->u32RelHead];
    int iRc = DM_OK;

    /* 先弹出再回调：彻底杜绝回调重入 sub_remove/fini 导致 u32RelCnt-- 下溢死循环 */
    pstSub->astRelQ[pstSub->u32RelHead].pu8Json = NULL;
    pstSub->astRelQ[pstSub->u32RelHead].u32Len = 0u;
    pstSub->u32RelHead = (pstSub->u32RelHead + 1u) % BF_PUSH__RELIABLE_Q_CAP;
    pstSub->u32RelCnt--;

    if (NULL != g_stPush.stHooks.pfSend)
    {
      uint64 u64SavedSeq = g_stPush.u64CurrentEmitSeq;
      g_stPush.u64CurrentEmitSeq = stItem.u64GlobalSeq;
      iRc = g_stPush.stHooks.pfSend(u64ConnID, stItem.u16TopicID, stItem.pu8Json, stItem.u32Len,
                                    g_stPush.stHooks.pvUser);
      if (DM_TRUE == g_stPush.bInit)
      {
        g_stPush.u64CurrentEmitSeq = u64SavedSeq;
      }
    }

    if ((DM_FALSE == g_stPush.bInit) || (DM_FALSE == pstSub->bUsed) ||
        (pstSub->u64ConnID != u64ConnID))
    {
      dm_free_tag(stItem.pu8Json);
      if (DM_OK == iRc)
      {
        u32Flushed++;
      }
      if (NULL != pu32FlushedOut)
      {
        *pu32FlushedOut = u32Flushed;
      }
      return iRc;
    }

    if (DM_OK != iRc)
    {
      if (((DM_BUSY == iRc) || (BF_PUSH__E_BACKPRESSURE == iRc)) &&
          (pstSub->u32RelCnt < BF_PUSH__RELIABLE_Q_CAP))
      {
        pstSub->u32RelHead =
            (pstSub->u32RelHead + BF_PUSH__RELIABLE_Q_CAP - 1u) % BF_PUSH__RELIABLE_Q_CAP;
        pstSub->astRelQ[pstSub->u32RelHead] = stItem;
        pstSub->u32RelCnt++;
      }
      else
      {
        dm_free_tag(stItem.pu8Json);
      }
      if (NULL != pu32FlushedOut)
      {
        *pu32FlushedOut = u32Flushed;
      }
      return iRc;
    }
    dm_free_tag(stItem.pu8Json);
    u32Flushed++;
  }
  pstSub->u64StallSinceMs = 0u;
  if (NULL != pu32FlushedOut)
  {
    *pu32FlushedOut = u32Flushed;
  }
  return DM_OK;
}

int bf_svc_push_conn_flush_reliable(dm_in dm_conn_id_t u64ConnID, dm_out uint32 *pu32FlushedOut)
{
  uint32 u32I = 0u;

  if (NULL != pu32FlushedOut)
  {
    *pu32FlushedOut = 0u;
  }
  if (DM_FALSE == g_stPush.bInit)
  {
    return DM_LINK_ERR_STATE;
  }
  for (u32I = 0u; u32I < BF_PUSH__SUB_MAX; u32I++)
  {
    bf__push_sub_st *pstSub = &g_stPush.astSubs[u32I];
    if ((DM_TRUE == pstSub->bUsed) && (pstSub->u64ConnID == u64ConnID))
    {
      return bf__push_flush_sub_relq(pstSub, u64ConnID, pu32FlushedOut);
    }
  }
  return DM_NOT_FOUND;
}

void bf_svc_push_get_stats(dm_out bf_svc_push_stats_st *pstOut)
{
  if (NULL == pstOut)
  {
    return;
  }
  *pstOut = g_stPush.stStats;
  pstOut->u64GlobalSeq = g_stPush.u64GlobalSeq;
  pstOut->u64PresenceSeq = g_stPush.u64GlobalPresenceSeq;
}

static int bf__push_ring_append(dm_in uint16 u16TopicID, dm_in const void *pvJson,
                                dm_in uint32 u32Len)
{
  uint64 u64Seq = ++g_stPush.u64GlobalSeq;
  uint32 u32Idx = (uint32)((u64Seq - 1u) & (BF_PUSH_RING_CAP - 1u));
  bf_push_ring_ent_st *pstEnt = &g_stPush.astRing[u32Idx];
  uint8 *pu8Copy = (uint8 *)dm_malloc_tag((size_t)u32Len + 1u, DM_MEM_TAG_LINK_FRAME);

  if (NULL == pu8Copy)
  {
    g_stPush.u64GlobalSeq--;
    return DM_ALLOC;
  }
  if (u32Len > 0u)
  {
    memcpy(pu8Copy, pvJson, u32Len);
  }
  pu8Copy[u32Len] = '\0';

  if (NULL != pstEnt->pu8Payload)
  {
    dm_free_tag(pstEnt->pu8Payload);
  }
  pstEnt->u64GlobalSeq = u64Seq;
  pstEnt->u16TopicID = u16TopicID;
  pstEnt->u32PayloadLen = u32Len;
  pstEnt->pu8Payload = pu8Copy;
  return DM_OK;
}

static bool_t bf__push_deliver_sub(dm_io bf__push_sub_st *pstSub, dm_in bool_t bStream,
                                   dm_in uint16 u16TopicID, dm_in const void *pvJson,
                                   dm_in uint32 u32Len, dm_in uint64 u64Now)
{
  int iSendRc = DM_OK;

  if (DM_TRUE == bStream)
  {
    if (pstSub->u32TxQueuedBytes >= BF_PUSH__STREAM_HWM_BYTES)
    {
      g_stPush.stStats.u64BackpressureDrops++;
      return DM_TRUE;
    }
    if (NULL != g_stPush.stHooks.pfSend)
    {
      iSendRc = g_stPush.stHooks.pfSend(pstSub->u64ConnID, u16TopicID, pvJson, u32Len,
                                        g_stPush.stHooks.pvUser);
      if ((DM_BUSY == iSendRc) || (BF_PUSH__E_BACKPRESSURE == iSendRc))
      {
        g_stPush.stStats.u64BackpressureDrops++;
        return DM_TRUE;
      }
    }
    g_stPush.stStats.u64StreamSentCount++;
    return DM_FALSE;
  }

  /* 必达状态帧：若连接写队列积压或发送忙，暂存连接保底队列待恢复读取后完整送达 */
  if ((pstSub->u32RelCnt > 0u) || (pstSub->u32TxQueuedBytes >= BF_PUSH__STREAM_HWM_BYTES))
  {
    (void)bf__push_sub_enq_reliable(pstSub, u16TopicID, pvJson, u32Len, u64Now);
    return DM_FALSE;
  }
  if (NULL != g_stPush.stHooks.pfSend)
  {
    iSendRc = g_stPush.stHooks.pfSend(pstSub->u64ConnID, u16TopicID, pvJson, u32Len,
                                      g_stPush.stHooks.pvUser);
    if ((DM_BUSY == iSendRc) || (BF_PUSH__E_BACKPRESSURE == iSendRc))
    {
      (void)bf__push_sub_enq_reliable(pstSub, u16TopicID, pvJson, u32Len, u64Now);
    }
  }
  return DM_FALSE;
}

int bf__push_emit_internal(dm_in uint16 u16TopicID, dm_in const char *pcKey,
                           dm_in const void *pvJson, dm_in uint32 u32Len,
                           dm_in bool_t bRemoteOrigin)
{
  bool_t bStream = DM_FALSE;
  uint64 u64Now = 0u;
  uint32 u32I = 0u;
  bool_t bHadBackpressure = DM_FALSE;

  (void)pcKey;
  if ((DM_FALSE == g_stPush.bInit) || (0u == u16TopicID))
  {
    return DM_INVALID;
  }
  if ((NULL == pvJson) && (u32Len > 0u))
  {
    return DM_INVALID;
  }
  if (u32Len > BF_PUSH_ITEM_MAX_BYTES)
  {
    return DM_OVERFLOW;
  }

  bStream = bf__push_is_stream_topic(u16TopicID);
  u64Now = bf__push_now_mono_ms();
  g_stPush.stStats.u64EmitCount++;

  if (DM_FALSE == bStream)
  {
    int iRingRc = bf__push_ring_append(u16TopicID, pvJson, u32Len);
    if (DM_OK != iRingRc)
    {
      return iRingRc;
    }
  }

  {
    uint64 u64SavedSeq = g_stPush.u64CurrentEmitSeq;
    g_stPush.u64CurrentEmitSeq = (DM_FALSE == bStream) ? g_stPush.u64GlobalSeq : 0u;
    /* 1:N 推送给全部订阅连接；慢连接流式帧降级丢弃返 -202102，绝不拖垮健康客户端 */
    for (u32I = 0u; u32I < BF_PUSH__SUB_MAX; u32I++)
    {
      bf__push_sub_st *pstSub = &g_stPush.astSubs[u32I];

      if (DM_FALSE == pstSub->bUsed)
      {
        continue;
      }
      if ((DM_TRUE == bRemoteOrigin) && (DM_TRUE == pstSub->bLocalOnly))
      {
        continue;
      }
      if ((0u != pstSub->u32TopicMask) && (u16TopicID < 32u) &&
          (0u == (pstSub->u32TopicMask & (1u << u16TopicID))))
      {
        continue;
      }
      if (DM_TRUE == bf__push_deliver_sub(pstSub, bStream, u16TopicID, pvJson, u32Len, u64Now))
      {
        bHadBackpressure = DM_TRUE;
      }
      if (DM_FALSE == g_stPush.bInit)
      {
        break;
      }
    }
    if (DM_TRUE == g_stPush.bInit)
    {
      g_stPush.u64CurrentEmitSeq = u64SavedSeq;
    }
  }

  if (DM_TRUE == bHadBackpressure)
  {
    bf_dfx_ctx_st stDfx = {.pcOp = "PUSH_BACKPRESSURE_DROP", .i32Rc = BF_PUSH__E_BACKPRESSURE};
    bf_dfx_log_emit_rl(DM_LOG_LEVEL_WARN, DM_LOG_MOD, __FILE__, __LINE__, &g_stPushBpRlBkt,
                       BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx, "topic=%u drops=%llu",
                       (unsigned)u16TopicID,
                       (unsigned long long)g_stPush.stStats.u64BackpressureDrops);
    return BF_PUSH__E_BACKPRESSURE;
  }
  return DM_OK;
}

int push_emit(dm_in uint16 u16TopicID, dm_in const char *pcKey, dm_in const void *pvJson,
              dm_in uint32 u32Len)
{
  return bf__push_emit_internal(u16TopicID, pcKey, pvJson, u32Len, DM_FALSE);
}

int push_emit_remote(dm_in uint16 u16TopicID, dm_in const char *pcKey, dm_in const void *pvJson,
                     dm_in uint32 u32Len)
{
  return bf__push_emit_internal(u16TopicID, pcKey, pvJson, u32Len, DM_TRUE);
}

int push_replay_since(dm_in dm_conn_id_t u64ConnID, dm_in uint64 u64LastSeq,
                      dm_out uint32 *pu32Replayed)
{
  uint64 u64Oldest = 1u;
  uint64 u64Seq = 0u;
  uint32 u32Sent = 0u;

  if (NULL != pu32Replayed)
  {
    *pu32Replayed = 0u;
  }
  if ((DM_FALSE == g_stPush.bInit) || (0u == u64ConnID))
  {
    return DM_INVALID;
  }
  if ((0u == g_stPush.u64GlobalSeq) || (u64LastSeq >= g_stPush.u64GlobalSeq))
  {
    return DM_OK;
  }

  if (g_stPush.u64GlobalSeq > (uint64)BF_PUSH_RING_CAP)
  {
    u64Oldest = g_stPush.u64GlobalSeq - (uint64)BF_PUSH_RING_CAP + 1u;
  }
  if ((u64LastSeq + 1u) < u64Oldest)
  {
    return BF_PUSH__E_REPLAY_GAP;
  }

  for (u64Seq = u64LastSeq + 1u; u64Seq <= g_stPush.u64GlobalSeq; u64Seq++)
  {
    uint32 u32Idx = (uint32)((u64Seq - 1u) & (BF_PUSH_RING_CAP - 1u));
    const bf_push_ring_ent_st *pstEnt = &g_stPush.astRing[u32Idx];

    if ((pstEnt->u64GlobalSeq != u64Seq) || (NULL == pstEnt->pu8Payload))
    {
      if (NULL != pu32Replayed)
      {
        *pu32Replayed = u32Sent;
      }
      return BF_PUSH__E_REPLAY_GAP;
    }
    if (NULL != g_stPush.stHooks.pfSend)
    {
      uint64 u64SavedSeq = g_stPush.u64CurrentEmitSeq;
      int iRc = DM_OK;
      g_stPush.u64CurrentEmitSeq = u64Seq;
      iRc = g_stPush.stHooks.pfSend(u64ConnID, pstEnt->u16TopicID, pstEnt->pu8Payload,
                                    pstEnt->u32PayloadLen, g_stPush.stHooks.pvUser);
      if (DM_TRUE == g_stPush.bInit)
      {
        g_stPush.u64CurrentEmitSeq = u64SavedSeq;
      }
      if ((DM_OK != iRc) || (DM_FALSE == g_stPush.bInit))
      {
        if (NULL != pu32Replayed)
        {
          *pu32Replayed = u32Sent;
        }
        return (DM_OK != iRc) ? iRc : DM_LINK_ERR_STATE;
      }
    }
    u32Sent++;
  }

  if (NULL != pu32Replayed)
  {
    *pu32Replayed = u32Sent;
  }
  return DM_OK;
}
