/**
 ******************************************************************************
 * @file    bf_svc_sync.c
 * @brief   M3 跨设备通信与同步核心引擎（_Thread_local 防回声、主/DB 严格线程隔离、
 *          动态扩容 0 丢事件脏队列、事务提交后统一交主线程发帧、pfAfterCommit 回调）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.sync"

#include "bf_svc_sync_priv.h"
#include "common/bf_dfx_log.h"
#include "svc/sched/bf_svc_sched.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bf__sync_state_st g_stSync;
static _Thread_local bool_t t_bSyncApplyingRemote = DM_FALSE;
static bf_dfx_rl_bucket_st g_stSyncFlushFailRlBkt;
static bf_dfx_rl_bucket_st g_stSyncDirtyOverRlBkt;
static bf_dfx_rl_bucket_st g_stSyncFlushOverRlBkt;

typedef struct bf__sync_flush_job
{
  char acTargetPeer[BF_SYNC_DEV_CAP];
  bool_t bHasTarget;
  bf_sync_flush_done_cb pfDone;
  void *pvUser;
} bf__sync_flush_job_st;

bool_t sync__is_applying_remote(void)
{
  return t_bSyncApplyingRemote;
}

void sync__set_applying_remote(dm_in bool_t bApplying)
{
  t_bSyncApplyingRemote = bApplying;
}

/* ========================================================================== */
/* 主线程安全派发队列（DB 线程仅入队+dm_async_send，主线程唯一发包/启定时器） */
/* ========================================================================== */

static void sync__arm_debounce_main(void);
static int sync__flush_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser);
static void sync__flush_db_done(dm_in int iRc, dm_io void *pvUser);

bf__sync_tx_frame_st *sync__tx_frame_new(dm_in const char *pcTargetPeerID, dm_in uint16 u16OpID,
                                         dm_in uint32 u32Seq, dm_in const char *pcPayload,
                                         dm_in uint32 u32Len, dm_in bool_t bCountAsDelta)
{
  bf__sync_tx_frame_st *pstNode = NULL;

  if ((NULL == pcPayload) || (u32Len > BF_CHAN_MAX_FRAME_SYNC))
  {
    return NULL;
  }
  pstNode = (bf__sync_tx_frame_st *)dm_calloc_tag(1u, sizeof(*pstNode), DM_MEM_TAG_LINK_FRAME);
  if (NULL == pstNode)
  {
    return NULL;
  }
  pstNode->pcPayload = (char *)dm_malloc_tag((size_t)u32Len + 1u, DM_MEM_TAG_LINK_FRAME);
  if (NULL == pstNode->pcPayload)
  {
    dm_free_tag(pstNode);
    return NULL;
  }
  memcpy(pstNode->pcPayload, pcPayload, u32Len);
  pstNode->pcPayload[u32Len] = '\0';
  pstNode->u32Len = u32Len;
  pstNode->u16OpID = u16OpID;
  pstNode->u32Seq = u32Seq;
  pstNode->bCountAsDelta = bCountAsDelta;
  if ((NULL != pcTargetPeerID) && ('\0' != pcTargetPeerID[0]))
  {
    bf_str_copy(pstNode->acTargetPeer, sizeof(pstNode->acTargetPeer), pcTargetPeerID);
    pstNode->bHasTarget = DM_TRUE;
  }
  return pstNode;
}

void sync__tx_frame_list_free(dm_io bf__sync_tx_frame_st *pstHead)
{
  while (NULL != pstHead)
  {
    bf__sync_tx_frame_st *pstNext = pstHead->pstNext;
    if (NULL != pstHead->pcPayload)
    {
      dm_free_tag(pstHead->pcPayload);
    }
    dm_free_tag(pstHead);
    pstHead = pstNext;
  }
}

void sync__wake_main_loop(void)
{
  if ((DM_TRUE == g_stSync.bInited) && (DM_TRUE == g_stSync.bWakeInited))
  {
    (void)dm_async_send(&g_stSync.stMainWake);
  }
}

void sync__tx_queue_append_and_wake(dm_io bf__sync_tx_frame_st *pstHead,
                                    dm_io bf__sync_tx_frame_st *pstTail)
{
  if ((NULL == pstHead) || (NULL == pstTail))
  {
    return;
  }
  if (DM_TRUE != g_stSync.bTxLockInited)
  {
    sync__tx_frame_list_free(pstHead);
    return;
  }
  dm_mutex_lock(&g_stSync.stTxLock);
  if (DM_TRUE != g_stSync.bInited)
  {
    dm_mutex_unlock(&g_stSync.stTxLock);
    sync__tx_frame_list_free(pstHead);
    return;
  }
  if (NULL == g_stSync.pstTxTail)
  {
    g_stSync.pstTxHead = pstHead;
    g_stSync.pstTxTail = pstTail;
  }
  else
  {
    g_stSync.pstTxTail->pstNext = pstHead;
    g_stSync.pstTxTail = pstTail;
  }
  dm_mutex_unlock(&g_stSync.stTxLock);
  sync__wake_main_loop();
}

void sync_drain_main_pending(void)
{
  bool_t bArmTimer = DM_FALSE;
  bool_t bImmediateFlush = DM_FALSE;
  bf__sync_tx_frame_st *pstList = NULL;

  if (DM_TRUE != g_stSync.bInited)
  {
    return;
  }

  if (DM_TRUE == g_stSync.bLockInited)
  {
    dm_mutex_lock(&g_stSync.stDirtyLock);
    bArmTimer = g_stSync.bNeedArmTimer;
    g_stSync.bNeedArmTimer = DM_FALSE;
    bImmediateFlush = g_stSync.bNeedImmediateFlush;
    g_stSync.bNeedImmediateFlush = DM_FALSE;
    dm_mutex_unlock(&g_stSync.stDirtyLock);
  }

  if (DM_TRUE == g_stSync.bTxLockInited)
  {
    dm_mutex_lock(&g_stSync.stTxLock);
    pstList = g_stSync.pstTxHead;
    g_stSync.pstTxHead = NULL;
    g_stSync.pstTxTail = NULL;
    dm_mutex_unlock(&g_stSync.stTxLock);
  }

  /* 仅在主循环线程执行 peer_send_chan 与调度器防抖 */
  while (NULL != pstList)
  {
    bf__sync_tx_frame_st *pstCur = pstList;
    const char *pcTarget = (DM_TRUE == pstCur->bHasTarget) ? pstCur->acTargetPeer : NULL;
    if ((BF_SYNC_OP_DIGEST != pstCur->u16OpID) || (DM_TRUE == g_stSync.bIsPrimary))
    {
      int iRc = sync__send_framed_chan3(pcTarget, pstCur->u16OpID, pstCur->u32Seq,
                                        pstCur->pcPayload, pstCur->u32Len);
      if ((DM_OK == iRc) && (DM_TRUE == pstCur->bCountAsDelta))
      {
        g_stSync.stStats.u64DeltaFramesSent++;
      }
    }
    pstList = pstCur->pstNext;
    pstCur->pstNext = NULL;
    sync__tx_frame_list_free(pstCur);
  }

  if (DM_TRUE == bArmTimer)
  {
    sync__arm_debounce_main();
  }
  if (DM_TRUE == bImmediateFlush)
  {
    (void)sync_flush_async(NULL, NULL, NULL);
  }
  sync__drain_pending_after_commit_main();
}

static void sync__on_main_wake(dm_in dm_async_st *pstAsync)
{
  (void)pstAsync;
  sync_drain_main_pending();
}

static void sync__on_wake_closed(dm_in dm_handle_st *pstHandle)
{
  (void)pstHandle;
  g_stSync.bWakeClosed = DM_TRUE;
}

/* ========================================================================== */
/* 算法 A：100ms 防抖脏队列（mutex 保护 + 满 512 自动扩容且触发冲刷 0 丢事件） */
/* ========================================================================== */

static void sync__dirty_clear_slot(dm_io bf__sync_dirty_st *pstSlot)
{
  if (NULL != pstSlot->pcJsonOpt)
  {
    dm_free_tag(pstSlot->pcJsonOpt);
    pstSlot->pcJsonOpt = NULL;
  }
  memset(pstSlot, 0, sizeof(*pstSlot));
}

static int sync__flush_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__sync_flush_job_st *pstJob = (bf__sync_flush_job_st *)pvUser;
  const char *pcTarget =
      ((NULL != pstJob) && (DM_TRUE == pstJob->bHasTarget)) ? pstJob->acTargetPeer : NULL;
  return sync_flush_now(pstDb, pcTarget);
}

static void sync__flush_db_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__sync_flush_job_st *pstJob = (bf__sync_flush_job_st *)pvUser;
  bf_sync_flush_done_cb pfDone = NULL;
  void *pvCbUser = NULL;

  if (DM_OK != iRc)
  {
    BF_DFX_WARN_RL(&g_stSyncFlushFailRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "SYNC_FLUSH_FAIL", .i32Rc = iRc}), NULL);
  }
  if (NULL != pstJob)
  {
    pfDone = pstJob->pfDone;
    pvCbUser = pstJob->pvUser;
    dm_free_tag(pstJob);
  }
  sync_drain_main_pending();
  if (NULL != pfDone)
  {
    pfDone(iRc, pvCbUser);
  }
}

int sync_flush_async(dm_in const char *pcTargetPeerID, dm_in bf_sync_flush_done_cb pfDone,
                     dm_io void *pvUser)
{
  bf__sync_flush_job_st *pstJob = NULL;
  int iRc = DM_OK;

  if (DM_TRUE != g_stSync.bInited)
  {
    return DM_LINK_ERR_STATE;
  }
  pstJob = (bf__sync_flush_job_st *)dm_calloc_tag(1u, sizeof(*pstJob), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJob)
  {
    return DM_ALLOC;
  }
  if ((NULL != pcTargetPeerID) && ('\0' != pcTargetPeerID[0]))
  {
    bf_str_copy(pstJob->acTargetPeer, sizeof(pstJob->acTargetPeer), pcTargetPeerID);
    pstJob->bHasTarget = DM_TRUE;
  }
  pstJob->pfDone = pfDone;
  pstJob->pvUser = pvUser;
  iRc = dm_db_submit(sync__flush_db_job, sync__flush_db_done, pstJob);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJob);
  }
  return iRc;
}

static void sync__on_debounce_timer(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  uint32 u32Cnt = 0u;

  (void)pstCtx;
  (void)pvUser;
  g_stSync.bDebounceArmed = DM_FALSE;
  if (DM_TRUE != g_stSync.bInited)
  {
    return;
  }
  dm_mutex_lock(&g_stSync.stDirtyLock);
  u32Cnt = g_stSync.u32DirtyCnt;
  dm_mutex_unlock(&g_stSync.stDirtyLock);
  if (0u == u32Cnt)
  {
    return;
  }
  (void)sync_flush_async(NULL, NULL, NULL);
}

static void sync__arm_debounce_main(void)
{
  bf_sched_job_req_st stReq;

  if ((DM_TRUE != g_stSync.bInited) || (DM_TRUE == g_stSync.bDebounceArmed))
  {
    return;
  }
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = "sync.dirty.debounce";
  stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stReq.u32DelayMs = g_stSync.u32DebounceMs;
  stReq.u32RepeatMs = 0u;
  stReq.pfCb = sync__on_debounce_timer;
  if (DM_OK == sched_schedule(&stReq, NULL))
  {
    g_stSync.bDebounceArmed = DM_TRUE;
  }
}

static int sync__dirty_enqueue_core(dm_in const char *pcEntityType, dm_in const char *pcUid,
                                    dm_in bool_t bDelete, dm_in const char *pcJsonOpt,
                                    dm_in bool_t bFromDbThread)
{
  uint32 u32I = 0u;
  int iFree = -1;
  bool_t bTriggerFlush = DM_FALSE;

  if (DM_TRUE != g_stSync.bInited)
  {
    return DM_LINK_ERR_STATE;
  }
  if (DM_TRUE == sync__is_applying_remote())
  {
    g_stSync.stStats.u64EchoSuppressed++;
    return DM_OK;
  }
  if ((NULL == pcEntityType) || ('\0' == pcEntityType[0]) || (NULL == pcUid) || ('\0' == pcUid[0]))
  {
    return DM_INVALID;
  }
  if (NULL == sync__find_entity(pcEntityType))
  {
    return BF_SYNC_E_ENTITY_UNREG;
  }

  dm_mutex_lock(&g_stSync.stDirtyLock);
  for (u32I = 0u; u32I < g_stSync.u32DirtyCap; u32I++)
  {
    bf__sync_dirty_st *pstD = &g_stSync.pstDirty[u32I];
    if (DM_FALSE == pstD->bUsed)
    {
      if (iFree < 0)
        iFree = (int)u32I;
      continue;
    }
    if ((0 != strcmp(pstD->acType, pcEntityType)) || (0 != strcmp(pstD->acUid, pcUid)))
      continue;

    if (NULL != pstD->pcJsonOpt)
    {
      dm_free_tag(pstD->pcJsonOpt);
      pstD->pcJsonOpt = NULL;
    }
    pstD->bDelete = bDelete;
    if ((DM_FALSE == bDelete) && (NULL != pcJsonOpt))
    {
      pstD->pcJsonOpt = sync__dup_str(pcJsonOpt);
      if (NULL == pstD->pcJsonOpt)
      {
        dm_mutex_unlock(&g_stSync.stDirtyLock);
        return DM_ALLOC;
      }
    }
    g_stSync.stStats.u64Coalesced++;
    if (DM_TRUE == bFromDbThread)
      g_stSync.bNeedArmTimer = DM_TRUE;
    dm_mutex_unlock(&g_stSync.stDirtyLock);
    if (DM_TRUE == bFromDbThread)
      sync__wake_main_loop();
    else
      sync__arm_debounce_main();
    return DM_OK;
  }

  /* 满槽时动态扩容并立即触发冲刷，严禁静默丢弃事件 */
  if (iFree < 0)
  {
    uint32 u32NewCap = g_stSync.u32DirtyCap * 2u;
    bf__sync_dirty_st *pstNew = NULL;
    if (u32NewCap > BF_SYNC_DIRTY_HARD_MAX)
    {
      u32NewCap = BF_SYNC_DIRTY_HARD_MAX;
    }
    if (u32NewCap <= g_stSync.u32DirtyCap)
    {
      dm_mutex_unlock(&g_stSync.stDirtyLock);
      return DM_BUSY;
    }
    pstNew =
        (bf__sync_dirty_st *)dm_realloc_tag(g_stSync.pstDirty, (size_t)u32NewCap * sizeof(*pstNew));
    if (NULL == pstNew)
    {
      dm_mutex_unlock(&g_stSync.stDirtyLock);
      return DM_ALLOC;
    }
    memset(pstNew + g_stSync.u32DirtyCap, 0,
           (size_t)(u32NewCap - g_stSync.u32DirtyCap) * sizeof(*pstNew));
    iFree = (int)g_stSync.u32DirtyCap;
    g_stSync.pstDirty = pstNew;
    g_stSync.u32DirtyCap = u32NewCap;
    bTriggerFlush = DM_TRUE;
  }

  g_stSync.pstDirty[iFree].bUsed = DM_TRUE;
  g_stSync.pstDirty[iFree].bDelete = bDelete;
  bf_str_copy(g_stSync.pstDirty[iFree].acType, BF_SYNC_TYPE_CAP, pcEntityType);
  bf_str_copy(g_stSync.pstDirty[iFree].acUid, BF_SYNC_UID_CAP, pcUid);
  if ((DM_FALSE == bDelete) && (NULL != pcJsonOpt))
  {
    g_stSync.pstDirty[iFree].pcJsonOpt = sync__dup_str(pcJsonOpt);
    if (NULL == g_stSync.pstDirty[iFree].pcJsonOpt)
    {
      g_stSync.pstDirty[iFree].bUsed = DM_FALSE;
      dm_mutex_unlock(&g_stSync.stDirtyLock);
      return DM_ALLOC;
    }
  }
  g_stSync.u32DirtyCnt++;
  if (g_stSync.u32DirtyCnt >= BF_SYNC_DIRTY_MAX)
  {
    bTriggerFlush = DM_TRUE;
  }
  if (DM_TRUE == bFromDbThread)
  {
    g_stSync.bNeedArmTimer = DM_TRUE;
    if (DM_TRUE == bTriggerFlush)
    {
      g_stSync.bNeedImmediateFlush = DM_TRUE;
    }
  }
  dm_mutex_unlock(&g_stSync.stDirtyLock);

  if (DM_TRUE == bFromDbThread)
  {
    sync__wake_main_loop();
  }
  else
  {
    sync__arm_debounce_main();
    if (DM_TRUE == bTriggerFlush)
    {
      (void)sync_flush_async(NULL, NULL, NULL);
    }
  }
  return DM_OK;
}

int sync__dirty_enqueue_from_db(dm_in const char *pcEntityType, dm_in const char *pcUid,
                                dm_in bool_t bDelete, dm_in const char *pcJsonOpt)
{
  return sync__dirty_enqueue_core(pcEntityType, pcUid, bDelete, pcJsonOpt, DM_TRUE);
}

static int sync__stage_delta_chunk(dm_in const char *pcTargetPeerID, dm_in const char *pcItemsJson,
                                   dm_in size_t uItemsLen, dm_io bf__sync_tx_frame_st **ppstHead,
                                   dm_io bf__sync_tx_frame_st **ppstTail)
{
  char *pcEnv = NULL;
  size_t uLen = 0u;
  size_t uCap = uItemsLen + 320u;
  char acHead[320];
  int iHeadLen = 0;
  bf__sync_tx_frame_st *pstNode = NULL;

  g_stSync.u64LocalSeq++;
  pcEnv = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pcEnv)
  {
    return DM_ALLOC;
  }
  pcEnv[0] = '\0';
  iHeadLen = snprintf(acHead, sizeof(acHead),
                      "{\"type\":\"delta\",\"epoch\":%llu,\"origin_dev\":\"%s\",\"seq\":%llu,"
                      "\"frame_id\":\"%s:%llu:%llu\",\"items\":[",
                      (unsigned long long)g_stSync.u64ClusterEpoch, g_stSync.acLocalDevID,
                      (unsigned long long)g_stSync.u64LocalSeq, g_stSync.acLocalDevID,
                      (unsigned long long)g_stSync.u64ClusterEpoch,
                      (unsigned long long)g_stSync.u64LocalSeq);
  if ((iHeadLen <= 0) || ((size_t)iHeadLen >= sizeof(acHead)) ||
      !sync__buf_append(&pcEnv, &uLen, &uCap, acHead, (size_t)iHeadLen) ||
      !sync__buf_append(&pcEnv, &uLen, &uCap, pcItemsJson, uItemsLen) ||
      !sync__buf_append(&pcEnv, &uLen, &uCap, "]}", 2u))
  {
    dm_free_tag(pcEnv);
    return DM_ALLOC;
  }

  pstNode = sync__tx_frame_new(pcTargetPeerID, BF_SYNC_OP_DELTA, (uint32)g_stSync.u64LocalSeq,
                               pcEnv, (uint32)uLen, DM_TRUE);
  dm_free_tag(pcEnv);
  if (NULL == pstNode)
  {
    return DM_ALLOC;
  }
  if (NULL == *ppstTail)
  {
    *ppstHead = pstNode;
    *ppstTail = pstNode;
  }
  else
  {
    (*ppstTail)->pstNext = pstNode;
    *ppstTail = pstNode;
  }
  return DM_OK;
}

static int sync__format_delta_item(dm_in const bf__sync_dirty_st *pstD,
                                   dm_in const char *pcPayloadOpt, dm_in int64 i64DelMs,
                                   dm_out char **ppcItemOut, dm_out size_t *puItemLen)
{
  char *pcItem = NULL;
  size_t uLen = 0u;
  size_t uCap = 256u;
  bool_t bOk = DM_FALSE;

  pcItem = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pcItem)
  {
    return DM_ALLOC;
  }
  pcItem[0] = '\0';
  bOk = sync__buf_append(&pcItem, &uLen, &uCap, "{\"entity_type\":", 15u) &&
        sync__append_json_escaped(&pcItem, &uLen, &uCap, pstD->acType) &&
        sync__buf_append(&pcItem, &uLen, &uCap, ",\"uid\":", 7u) &&
        sync__append_json_escaped(&pcItem, &uLen, &uCap, pstD->acUid);
  if (DM_TRUE == bOk)
  {
    if (NULL == pcPayloadOpt)
    {
      char acDelMs[32];
      int iDelLen = snprintf(acDelMs, sizeof(acDelMs), "%lld", (long long)i64DelMs);
      bOk = sync__buf_append(&pcItem, &uLen, &uCap, ",\"op\":\"del\",\"deleted_ms\":", 25u) &&
            sync__buf_append(&pcItem, &uLen, &uCap, acDelMs, (size_t)iDelLen) &&
            sync__buf_append(&pcItem, &uLen, &uCap, ",\"payload\":{}}", 14u);
    }
    else
    {
      bOk = sync__buf_append(&pcItem, &uLen, &uCap, ",\"op\":\"put\",\"deleted_ms\":0,\"payload\":",
                             sizeof(",\"op\":\"put\",\"deleted_ms\":0,\"payload\":") - 1u) &&
            sync__buf_append(&pcItem, &uLen, &uCap, pcPayloadOpt, strlen(pcPayloadOpt)) &&
            sync__buf_append(&pcItem, &uLen, &uCap, "}", 1u);
    }
  }
  if (DM_FALSE == bOk)
  {
    dm_free_tag(pcItem);
    return DM_ALLOC;
  }
  *ppcItemOut = pcItem;
  *puItemLen = uLen;
  return DM_OK;
}

static int sync__build_dirty_item_db(dm_in dm_db_st *pstDb, dm_in const bf__sync_dirty_st *pstD,
                                     dm_in int64 i64Now, dm_out char **ppcItemOut,
                                     dm_out size_t *puItemLen)
{
  bf__sync_entity_st *pstEnt = sync__find_entity(pstD->acType);
  int iRc = DM_OK;

  *ppcItemOut = NULL;
  *puItemLen = 0u;
  if (NULL == pstEnt)
  {
    return DM_OK;
  }

  if (DM_TRUE == pstD->bDelete)
  {
    if (DM_FALSE == sync__proj_gate_allow_db(pstDb, pstEnt, pstD->acUid, pstD->pcJsonOpt))
      return DM_OK;
    iRc = sync__tombstone_upsert_db(pstDb, pstD->acType, pstD->acUid, i64Now,
                                    g_stSync.u64ClusterEpoch);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    iRc = sync__hash_delete_db(pstDb, pstD->acType, pstD->acUid);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    return sync__format_delta_item(pstD, NULL, i64Now, ppcItemOut, puItemLen);
  }

  {
    char *pcRaw = NULL;
    bool_t bOwnRaw = DM_FALSE;
    char *pcClean = NULL;
    uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
    char acNewHex[DM_SHA256_HEX_SIZE];
    char acOldHex[DM_SHA256_HEX_SIZE];
    bool_t bHadHash = DM_FALSE;

    if (NULL != pstD->pcJsonOpt)
    {
      pcRaw = pstD->pcJsonOpt;
    }
    else if (NULL != pstEnt->stReg.pfSerialize)
    {
      iRc = pstEnt->stReg.pfSerialize(pstDb, pstD->acUid, &pcRaw, pstEnt->stReg.pvCtx);
      if (DM_OK != iRc)
      {
        return iRc;
      }
      bOwnRaw = DM_TRUE;
    }
    else
    {
      return DM_OK;
    }

    if (DM_FALSE == sync__proj_gate_allow_db(pstDb, pstEnt, pstD->acUid, pcRaw))
    {
      if (DM_TRUE == bOwnRaw)
        dm_json_free(pcRaw);
      return DM_OK;
    }
    iRc = (strlen(pcRaw) > (BF_SYNC_FRAME_MAX - 512u))
              ? DM_OVERFLOW
              : sync_strip_local_paths_json(pcRaw, &pcClean);
    if (DM_TRUE == bOwnRaw)
      dm_json_free(pcRaw);
    if (DM_OVERFLOW == iRc)
    {
      BF_DFX_WARN_RL(&g_stSyncDirtyOverRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                     (&(bf_dfx_ctx_st){.pcOp = "SYNC_DIRTY_OVERSIZED", .i32Rc = iRc}),
                     "type=%s uid=%s", pstD->acType, pstD->acUid);
      return DM_OK;
    }
    if (DM_OK != iRc)
      return iRc;
    (void)dm_sha256_buf(pcClean, strlen(pcClean), au8Dig);
    (void)dm_sha256_to_hex(au8Dig, acNewHex, sizeof(acNewHex));
    iRc = sync__hash_get_db(pstDb, pstD->acType, pstD->acUid, acOldHex, &bHadHash);
    if (DM_OK != iRc)
    {
      dm_free_tag(pcClean);
      return iRc;
    }
    if ((DM_TRUE == bHadHash) && (0 == strcmp(acOldHex, acNewHex)))
    {
      g_stSync.stStats.u64HashSkipped++;
      dm_free_tag(pcClean);
      return DM_OK;
    }

    iRc = sync__hash_upsert_db(pstDb, pstD->acType, pstD->acUid, acNewHex, i64Now);
    if (DM_OK != iRc)
    {
      dm_free_tag(pcClean);
      return iRc;
    }
    iRc = sync__format_delta_item(pstD, pcClean, 0, ppcItemOut, puItemLen);
    dm_free_tag(pcClean);
    return iRc;
  }
}

static uint32 sync__entity_order_idx(dm_in const char *pcType)
{
  bf__sync_entity_st *pstEnt = sync__find_entity(pcType);
  if (NULL == pstEnt)
  {
    return BF_SYNC_ENTITY_MAX;
  }
  return (uint32)(pstEnt - g_stSync.astEntities);
}

static int sync__cmp_dirty_order(const void *pvA, const void *pvB)
{
  const bf__sync_dirty_st *pstA = (const bf__sync_dirty_st *)pvA;
  const bf__sync_dirty_st *pstB = (const bf__sync_dirty_st *)pvB;
  uint32 u32A = sync__entity_order_idx(pstA->acType);
  uint32 u32B = sync__entity_order_idx(pstB->acType);
  if (u32A < u32B)
  {
    return -1;
  }
  if (u32A > u32B)
  {
    return 1;
  }
  return strcmp(pstA->acUid, pstB->acUid);
}

static bf__sync_dirty_st *sync__dirty_take_snapshot(dm_out uint32 *pu32SnapCnt,
                                                    dm_out uint32 *pu32RawCnt)
{
  bf__sync_dirty_st *pstSnap = NULL;
  uint32 u32CapSnap = 0u;
  uint32 u32SnapCnt = 0u;
  uint32 u32I = 0u;

  dm_mutex_lock(&g_stSync.stDirtyLock);
  u32CapSnap = g_stSync.u32DirtyCnt;
  if (u32CapSnap > 0u)
  {
    pstSnap = (bf__sync_dirty_st *)dm_calloc_tag(u32CapSnap, sizeof(*pstSnap), DM_MEM_TAG_SCENARIO);
    if (NULL != pstSnap)
    {
      for (u32I = 0u; (u32I < g_stSync.u32DirtyCap) && (u32SnapCnt < u32CapSnap); u32I++)
      {
        if (DM_TRUE == g_stSync.pstDirty[u32I].bUsed)
        {
          pstSnap[u32SnapCnt++] = g_stSync.pstDirty[u32I];
          memset(&g_stSync.pstDirty[u32I], 0, sizeof(g_stSync.pstDirty[u32I]));
        }
      }
      g_stSync.u32DirtyCnt = 0u;
    }
  }
  dm_mutex_unlock(&g_stSync.stDirtyLock);
  if ((NULL != pstSnap) && (u32SnapCnt > 1u))
  {
    qsort(pstSnap, u32SnapCnt, sizeof(*pstSnap), sync__cmp_dirty_order);
  }
  *pu32RawCnt = u32CapSnap;
  *pu32SnapCnt = u32SnapCnt;
  return pstSnap;
}

int sync_flush_now(dm_in dm_db_st *pstDb, dm_in const char *pcTargetPeerID)
{
  bf__sync_dirty_st *pstSnap = NULL;
  uint32 u32SnapCnt = 0u;
  uint32 u32CapSnap = 0u;
  uint32 u32I = 0u;
  char *pcItems = NULL;
  size_t uItemsLen = 0u;
  size_t uItemsCap = 1024u;
  uint32 u32ChunkItems = 0u;
  bf__sync_tx_frame_st *pstBatchHead = NULL;
  bf__sync_tx_frame_st *pstBatchTail = NULL;
  int64 i64Now = sync__now_ms();
  int iRc = DM_OK;

  if ((DM_TRUE != g_stSync.bInited) || (NULL == pstDb))
  {
    return DM_INVALID;
  }

  pstSnap = sync__dirty_take_snapshot(&u32SnapCnt, &u32CapSnap);
  if (0u == u32CapSnap)
  {
    return DM_OK;
  }
  if (NULL == pstSnap)
  {
    return DM_ALLOC;
  }

  pcItems = (char *)dm_malloc_tag(uItemsCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pcItems)
  {
    iRc = DM_ALLOC;
    goto cleanup;
  }
  pcItems[0] = '\0';

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    goto cleanup;
  }

  /* 先在事务内攒齐所有切片，绝不在 commit 前发包 */
  for (u32I = 0u; u32I < u32SnapCnt; u32I++)
  {
    char *pcItemBuf = NULL;
    size_t uItemLen = 0u;

    iRc = sync__build_dirty_item_db(pstDb, &pstSnap[u32I], i64Now, &pcItemBuf, &uItemLen);
    if (DM_OK != iRc)
    {
      break;
    }
    if (NULL == pcItemBuf)
    {
      continue;
    }
    if ((uItemLen + 320u) > BF_SYNC_FRAME_MAX)
    {
      BF_DFX_WARN_RL(&g_stSyncFlushOverRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                     (&(bf_dfx_ctx_st){.pcOp = "SYNC_FLUSH_OVERSIZED", .i32Rc = DM_OVERFLOW}),
                     "type=%s uid=%s len=%llu", pstSnap[u32I].acType, pstSnap[u32I].acUid,
                     (unsigned long long)uItemLen);
      dm_free_tag(pcItemBuf);
      continue;
    }
    if ((u32ChunkItems > 0u) && ((uItemsLen + uItemLen + 320u) > BF_SYNC_FRAME_MAX))
    {
      iRc =
          sync__stage_delta_chunk(pcTargetPeerID, pcItems, uItemsLen, &pstBatchHead, &pstBatchTail);
      if (DM_OK != iRc)
      {
        dm_free_tag(pcItemBuf);
        break;
      }
      uItemsLen = 0u;
      pcItems[0] = '\0';
      u32ChunkItems = 0u;
    }
    if (((u32ChunkItems > 0u) && !sync__buf_append(&pcItems, &uItemsLen, &uItemsCap, ",", 1u)) ||
        !sync__buf_append(&pcItems, &uItemsLen, &uItemsCap, pcItemBuf, uItemLen))
    {
      dm_free_tag(pcItemBuf);
      iRc = DM_ALLOC;
      break;
    }
    dm_free_tag(pcItemBuf);
    u32ChunkItems++;
  }

  if ((DM_OK == iRc) && (u32ChunkItems > 0u))
  {
    iRc = sync__stage_delta_chunk(pcTargetPeerID, pcItems, uItemsLen, &pstBatchHead, &pstBatchTail);
  }

  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }

  /* 仅当事务提交成功后，才将切片交主线程发送；失败则全部释放 0 发送 */
  if (DM_OK == iRc)
  {
    if (NULL != pstBatchHead)
    {
      sync__tx_queue_append_and_wake(pstBatchHead, pstBatchTail);
      pstBatchHead = NULL;
      pstBatchTail = NULL;
    }
  }
  else
  {
    sync__tx_frame_list_free(pstBatchHead);
    pstBatchHead = NULL;
  }

cleanup:
  if (NULL != pstBatchHead)
  {
    sync__tx_frame_list_free(pstBatchHead);
  }
  if (NULL != pcItems)
  {
    dm_free_tag(pcItems);
  }
  for (u32I = 0u; u32I < u32SnapCnt; u32I++)
  {
    sync__dirty_clear_slot(&pstSnap[u32I]);
  }
  dm_free_tag(pstSnap);
  return iRc;
}

/* ========================================================================== */
/* 远端 delta 帧回放（epoch 围栏 + 路径剥离 + _Thread_local 防回声 + pfAfterCommit）*/
/* ========================================================================== */

static bool_t sync__find_items_array(dm_in const char *pcJson, dm_in size_t uLen,
                                     dm_out size_t *puArrStart, dm_out size_t *puArrEnd)
{
  size_t uP = 0u;
  while (uP < uLen)
  {
    size_t uSE = 0u;
    size_t uC = 0u;
    size_t uA = 0u;
    size_t uEnd = 0u;

    if ('"' != pcJson[uP])
    {
      uP++;
      continue;
    }
    if (!sync__scan_json_str(pcJson, uLen, uP, &uSE))
      return DM_FALSE;
    if ((7u != (uSE - uP)) || (0 != memcmp(pcJson + uP, "\"items\"", 7u)))
    {
      uP = uSE;
      continue;
    }
    uC = sync__skip_ws(pcJson, uSE, uLen);
    if ((uC >= uLen) || (':' != pcJson[uC]))
    {
      uP = uSE;
      continue;
    }
    uA = sync__skip_ws(pcJson, uC + 1u, uLen);
    if ((uA < uLen) && ('[' == pcJson[uA]) && sync__scan_json_val(pcJson, uLen, uA, &uEnd))
    {
      *puArrStart = uA;
      *puArrEnd = uEnd;
      return DM_TRUE;
    }
    uP = uSE;
  }
  return DM_FALSE;
}

static int sync__apply_item_del_db(dm_in dm_db_st *pstDb, dm_in bf__sync_entity_st *pstEnt,
                                   dm_in const char *pcType, dm_in const char *pcUid,
                                   dm_in int64 i64DelMs, dm_in uint64 u64Epoch,
                                   dm_out bool_t *pbChanged)
{
  char aacKids[64][96];
  uint32 u32K = 0u;
  uint32 u32KCnt = 0u;
  bool_t bHadTomb = DM_FALSE;
  bool_t bRowStillExists = DM_FALSE;
  int iRc = DM_OK;

  *pbChanged = DM_FALSE;
  (void)sync__tombstone_exists_db(pstDb, pcType, pcUid, &bHadTomb);
  if (DM_TRUE == bHadTomb)
  {
    if (NULL != pstEnt->stReg.pfSerialize)
    {
      char *pcProbe = NULL;
      if ((DM_OK == pstEnt->stReg.pfSerialize(pstDb, pcUid, &pcProbe, pstEnt->stReg.pvCtx)) &&
          (NULL != pcProbe))
      {
        bRowStillExists = DM_TRUE;
      }
      if (NULL != pcProbe)
      {
        dm_free_tag(pcProbe);
      }
    }
    if (DM_FALSE == bRowStillExists)
    {
      return DM_OK;
    }
  }
  if (NULL != g_stSync.pfChildren)
  {
    u32KCnt = g_stSync.pfChildren(pstDb, pcType, pcUid, aacKids, 64u, g_stSync.pvGuardUser);
    for (u32K = 0u; u32K < u32KCnt; u32K++)
    {
      (void)sync__hash_delete_db(pstDb, NULL, aacKids[u32K]);
      g_stSync.stStats.u64Bf258CascadeCleaned++;
    }
  }
  (void)sync__hash_delete_db(pstDb, pcType, pcUid);
  iRc = sync__tombstone_upsert_db(pstDb, pcType, pcUid, i64DelMs, u64Epoch);
  if ((DM_OK == iRc) && (NULL != pstEnt->stReg.pfDelete))
  {
    iRc = pstEnt->stReg.pfDelete(pstDb, pcUid, pstEnt->stReg.pvCtx);
  }
  if ((DM_OK == iRc) && ((DM_FALSE == bHadTomb) || (DM_TRUE == bRowStillExists)))
  {
    *pbChanged = DM_TRUE;
  }
  return iRc;
}

static int sync__apply_item_put_db(dm_in dm_db_st *pstDb, dm_in bf__sync_entity_st *pstEnt,
                                   dm_in const char *pcType, dm_in const char *pcUid,
                                   dm_in const char *pcItemObj, dm_in size_t uItemLen,
                                   dm_in int64 i64Now, dm_out bool_t *pbApplied,
                                   dm_out bool_t *pbChanged)
{
  size_t uVS = 0u;
  size_t uVE = 0u;
  char *pcRaw = NULL;
  char *pcClean = NULL;
  bool_t bTomb = DM_FALSE;
  bool_t bHadHash = DM_FALSE;
  char acOldHex[DM_SHA256_HEX_SIZE];
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  char acNewHex[DM_SHA256_HEX_SIZE];
  int iRc = DM_OK;

  *pbApplied = DM_FALSE;
  *pbChanged = DM_FALSE;
  if ((DM_OK == sync__tombstone_exists_db(pstDb, pcType, pcUid, &bTomb)) && (DM_TRUE == bTomb))
  {
    return DM_OK;
  }
  if (!sync__extract_field_raw(pcItemObj, uItemLen, "payload", &uVS, &uVE))
  {
    return DM_OK;
  }
  pcRaw = (char *)dm_malloc_tag((uVE - uVS) + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcRaw)
  {
    return DM_ALLOC;
  }
  memcpy(pcRaw, pcItemObj + uVS, uVE - uVS);
  pcRaw[uVE - uVS] = '\0';
  iRc = sync_strip_local_paths_json(pcRaw, &pcClean);
  dm_free_tag(pcRaw);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_FALSE == sync__proj_gate_allow_db(pstDb, pstEnt, pcUid, pcClean))
  {
    dm_free_tag(pcClean);
    return DM_OK;
  }
  memset(acOldHex, 0, sizeof(acOldHex));
  (void)sync__hash_get_db(pstDb, pcType, pcUid, acOldHex, &bHadHash);
  (void)dm_sha256_buf(pcClean, strlen(pcClean), au8Dig);
  (void)dm_sha256_to_hex(au8Dig, acNewHex, sizeof(acNewHex));
  if ((DM_TRUE == bHadHash) && (0 == strcmp(acOldHex, acNewHex)))
  {
    dm_free_tag(pcClean);
    *pbApplied = DM_TRUE;
    return DM_OK;
  }
  {
    int iChg0 = sync__db_total_changes(pstDb);
    bool_t bMut = DM_FALSE;
    if (NULL != pstEnt->stReg.pfApply)
      iRc = pstEnt->stReg.pfApply(pstDb, pcUid, pcClean, pstEnt->stReg.pvCtx);
    bMut = (sync__db_total_changes(pstDb) > iChg0) ? DM_TRUE : DM_FALSE;
    if ((DM_OK == iRc) && ((NULL == pstEnt->stReg.pfApply) || (DM_TRUE == bMut)))
      iRc = sync__hash_upsert_db(pstDb, pcType, pcUid, acNewHex, i64Now);
    dm_free_tag(pcClean);
    if (DM_OK == iRc)
    {
      *pbApplied = DM_TRUE;
      if ((DM_TRUE == bMut) && ((DM_FALSE == bHadHash) || (0 != strcmp(acOldHex, acNewHex))))
        *pbChanged = DM_TRUE;
    }
  }
  return iRc;
}

int sync_apply_delta_frame(dm_in dm_db_st *pstDb, dm_in const char *pcFromPeerID,
                           dm_in const char *pcDeltaJson, dm_in size_t uJsonLen)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iErr = DM_OK;
  uint64 u64Epoch = 0u;
  uint64 u64Seq = 0u;
  size_t uArrStart = 0u;
  size_t uArrEnd = 0u;
  size_t uP = 0u;
  int64 i64Now = sync__now_ms();
  uint32 u32Applied = 0u;
  uint32 u32Changed = 0u;
  uint32 au32EntApplied[BF_SYNC_ENTITY_MAX];
  int iRc = DM_OK;
  bool_t bPrevApplying = sync__is_applying_remote();

  if ((NULL == pstDb) || (NULL == pcDeltaJson) || (0u == uJsonLen))
  {
    return DM_INVALID;
  }
  memset(au32EntApplied, 0, sizeof(au32EntApplied));
  g_stSync.u32LastDeltaApplied = 0u;
  g_stSync.u32LastDeltaChanged = 0u;

  pstDoc = dm_json_read(pcDeltaJson, uJsonLen, BF_SYNC_FRAME_MAX, &iErr);
  if (NULL == pstDoc)
  {
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  u64Epoch = dm_json_u64(pstRoot, "/epoch", 0u);
  u64Seq = dm_json_u64(pstRoot, "/seq", 0u);
  dm_json_doc_free(pstDoc);

  if (u64Epoch < g_stSync.u64ClusterEpoch)
  {
    g_stSync.stStats.u64StaleEpochRejected++;
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  if (!sync__find_items_array(pcDeltaJson, uJsonLen, &uArrStart, &uArrEnd))
  {
    return DM_JSON_SYNTAX;
  }

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  sync__set_applying_remote(DM_TRUE);
  uP = sync__skip_ws(pcDeltaJson, uArrStart + 1u, uArrEnd);
  while ((uP < uArrEnd) && (']' != pcDeltaJson[uP]))
  {
    size_t uObjEnd = 0u;
    dm_json_doc_t *pstIDoc = NULL;
    const dm_json_val_t *pstIRoot = NULL;
    const char *pcType = NULL;
    const char *pcUid = NULL;
    const char *pcOp = NULL;
    int64 i64DelMs = 0;
    bf__sync_entity_st *pstEnt = NULL;

    if (!sync__scan_json_val(pcDeltaJson, uArrEnd, uP, &uObjEnd))
    {
      iRc = DM_JSON_SYNTAX;
      break;
    }
    pstIDoc = dm_json_read(pcDeltaJson + uP, uObjEnd - uP, BF_SYNC_FRAME_MAX, &iErr);
    if (NULL == pstIDoc)
    {
      iRc = DM_JSON_SYNTAX;
      break;
    }
    pstIRoot = dm_json_doc_root(pstIDoc);
    pcType = dm_json_str(pstIRoot, "/entity_type", "");
    pcUid = dm_json_str(pstIRoot, "/uid", "");
    pcOp = dm_json_str(pstIRoot, "/op", "");
    i64DelMs = dm_json_int(pstIRoot, "/deleted_ms", i64Now);
    pstEnt = sync__find_entity(pcType);

    if (NULL != pstEnt)
    {
      bool_t bItemApplied = DM_FALSE;
      bool_t bChanged = DM_FALSE;
      if ((0 == strcmp(pcOp, "del")) &&
          (DM_TRUE == sync__proj_gate_allow_db(pstDb, pstEnt, pcUid, NULL)))
      {
        iRc = sync__apply_item_del_db(pstDb, pstEnt, pcType, pcUid,
                                      (i64DelMs > 0) ? i64DelMs : i64Now, u64Epoch, &bChanged);
        bItemApplied = (DM_OK == iRc) ? DM_TRUE : DM_FALSE;
      }
      else if (0 == strcmp(pcOp, "put"))
      {
        iRc = sync__apply_item_put_db(pstDb, pstEnt, pcType, pcUid, pcDeltaJson + uP, uObjEnd - uP,
                                      i64Now, &bItemApplied, &bChanged);
      }
      if ((DM_OK == iRc) && (DM_TRUE == bItemApplied))
      {
        size_t uEntIdx = (size_t)(pstEnt - g_stSync.astEntities);
        u32Applied++;
        au32EntApplied[uEntIdx] += (DM_TRUE == bChanged) ? 1u : 0u;
        u32Changed += (DM_TRUE == bChanged) ? 1u : 0u;
      }
    }

    dm_json_doc_free(pstIDoc);
    if (DM_OK != iRc)
    {
      break;
    }
    uP = sync__skip_ws(pcDeltaJson, uObjEnd, uArrEnd);
    if ((uP < uArrEnd) && (',' == pcDeltaJson[uP]))
    {
      uP = sync__skip_ws(pcDeltaJson, uP + 1u, uArrEnd);
    }
  }
  sync__set_applying_remote(bPrevApplying);

  if ((DM_OK == iRc) && (NULL != pcFromPeerID) && ('\0' != pcFromPeerID[0]))
  {
    iRc = sync__cursor_upsert_db(pstDb, pcFromPeerID, u64Seq, 0, i64Now);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  if (DM_OK == iRc)
  {
    g_stSync.u32LastDeltaApplied = u32Applied;
    g_stSync.u32LastDeltaChanged = u32Changed;
    g_stSync.stStats.u64DeltaFramesApplied++;
    if (u32Changed > 0u)
    {
      sync__queue_or_dispatch_after_commit(au32EntApplied, u32Changed);
    }
  }
  return iRc;
}

/* ========================================================================== */
/* 冻结契约生命周期与辅助诊断 API                                             */
/* ========================================================================== */

int bf_svc_sync_init(dm_in const bf_svc_sync_opt_st *pstOpt)
{
  dm_db_st *pstDb = NULL;
  uint32 u32Deb = BF_SYNC_DEBOUNCE_DEFAULT_MS;
  int iRc = DM_OK;

  if (DM_TRUE == g_stSync.bInited)
  {
    return DM_OK;
  }
  memset(&g_stSync, 0, sizeof(g_stSync));

  if (NULL != pstOpt)
  {
    bf_str_copy(g_stSync.acLocalDevID, sizeof(g_stSync.acLocalDevID),
                ((NULL != pstOpt->pcLocalDeviceID) && ('\0' != pstOpt->pcLocalDeviceID[0]))
                    ? pstOpt->pcLocalDeviceID
                    : "local");
    if (pstOpt->u32DebounceMs > 0u)
    {
      u32Deb = pstOpt->u32DebounceMs;
      if (u32Deb < BF_SYNC_DEBOUNCE_MIN_MS)
      {
        u32Deb = BF_SYNC_DEBOUNCE_MIN_MS;
      }
      if (u32Deb > BF_SYNC_DEBOUNCE_MAX_MS)
      {
        u32Deb = BF_SYNC_DEBOUNCE_MAX_MS;
      }
    }
    g_stSync.pfOnApplied = pstOpt->pfOnApplied;
    g_stSync.pvUser = pstOpt->pvUser;
  }
  else
  {
    bf_str_copy(g_stSync.acLocalDevID, sizeof(g_stSync.acLocalDevID), "local");
  }
  g_stSync.u32DebounceMs = u32Deb;

  g_stSync.pstDirty = (bf__sync_dirty_st *)dm_calloc_tag(
      BF_SYNC_DIRTY_MAX, sizeof(bf__sync_dirty_st), DM_MEM_TAG_SCENARIO);
  if (NULL == g_stSync.pstDirty)
  {
    return DM_ALLOC;
  }
  g_stSync.u32DirtyCap = BF_SYNC_DIRTY_MAX;

  if (DM_OK != dm_mutex_init(&g_stSync.stDirtyLock))
  {
    iRc = DM_IO;
    goto fail;
  }
  g_stSync.bLockInited = DM_TRUE;

  if (DM_OK != dm_mutex_init(&g_stSync.stTxLock))
  {
    iRc = DM_IO;
    goto fail;
  }
  g_stSync.bTxLockInited = DM_TRUE;

  pstDb = dm_db_init_handle();
  if (NULL != pstDb)
  {
    iRc = sync__schema_migrate(pstDb);
    if (DM_OK != iRc)
    {
      goto fail;
    }
  }

  if (DM_FALSE == g_stSync.bSchedHeld)
  {
    if (DM_OK == bf_svc_sched_ensure_local())
    {
      g_stSync.bSchedHeld = DM_TRUE;
    }
  }

  iRc = dm_async_init(dm_default_loop(), &g_stSync.stMainWake, sync__on_main_wake);
  if (DM_OK != iRc)
  {
    goto fail;
  }
  g_stSync.bWakeInited = DM_TRUE;

  iRc = sync__pace_init();
  if (DM_OK != iRc)
  {
    goto fail;
  }

  g_stSync.bInited = DM_TRUE;
  sync__privacy_reset();
  return DM_OK;

fail:
  g_stSync.bInited = DM_TRUE;
  bf_svc_sync_fini();
  return iRc;
}

void sync_quiesce_drop_pending(void)
{
  uint32 u32I = 0u;
  if (DM_TRUE == g_stSync.bDebounceArmed)
  {
    g_stSync.bDebounceArmed = DM_FALSE;
    (void)sched_cancel_key("sync.dirty.debounce");
  }
  if (DM_TRUE == g_stSync.bTxLockInited)
  {
    bf__sync_tx_frame_st *pstLeft = NULL;
    dm_mutex_lock(&g_stSync.stTxLock);
    pstLeft = g_stSync.pstTxHead;
    g_stSync.pstTxHead = NULL;
    g_stSync.pstTxTail = NULL;
    dm_mutex_unlock(&g_stSync.stTxLock);
    sync__tx_frame_list_free(pstLeft);
  }
  if (DM_TRUE == g_stSync.bLockInited)
  {
    dm_mutex_lock(&g_stSync.stDirtyLock);
    if (NULL != g_stSync.pstDirty)
    {
      for (u32I = 0u; u32I < g_stSync.u32DirtyCap; u32I++)
        if (DM_TRUE == g_stSync.pstDirty[u32I].bUsed)
          sync__dirty_clear_slot(&g_stSync.pstDirty[u32I]);
    }
    g_stSync.u32DirtyCnt = 0u;
    g_stSync.bNeedArmTimer = DM_FALSE;
    g_stSync.bNeedImmediateFlush = DM_FALSE;
    dm_mutex_unlock(&g_stSync.stDirtyLock);
  }
}

void bf_svc_sync_fini(void)
{
  if (DM_TRUE != g_stSync.bInited)
    return;
  g_stSync.bInited = DM_FALSE;
  sync__pace_fini();
  sync_quiesce_drop_pending();
  if (DM_TRUE == g_stSync.bWakeInited)
  {
    if (!dm_is_closing((dm_handle_st *)&g_stSync.stMainWake))
      dm_close((dm_handle_st *)&g_stSync.stMainWake, sync__on_wake_closed);
    while (DM_FALSE == g_stSync.bWakeClosed)
      if (0 == dm_run(dm_default_loop(), DM_RUN_NOWAIT))
        break;
    g_stSync.bWakeInited = DM_FALSE;
  }
  if (DM_TRUE == g_stSync.bTxLockInited)
  {
    g_stSync.bTxLockInited = DM_FALSE;
    dm_mutex_destroy(&g_stSync.stTxLock);
  }
  if (DM_TRUE == g_stSync.bLockInited)
  {
    dm_mutex_lock(&g_stSync.stDirtyLock);
    if (NULL != g_stSync.pstDirty)
    {
      dm_free_tag(g_stSync.pstDirty);
      g_stSync.pstDirty = NULL;
    }
    g_stSync.u32DirtyCap = 0u;
    dm_mutex_unlock(&g_stSync.stDirtyLock);
    g_stSync.bLockInited = DM_FALSE;
    dm_mutex_destroy(&g_stSync.stDirtyLock);
  }
  else if (NULL != g_stSync.pstDirty)
  {
    dm_free_tag(g_stSync.pstDirty);
    g_stSync.pstDirty = NULL;
  }
  if (DM_TRUE == g_stSync.bSchedHeld)
  {
    g_stSync.bSchedHeld = DM_FALSE;
    bf_svc_sched_release_local();
  }
  memset(&g_stSync, 0, sizeof(g_stSync));
}

void bf_svc_sync_set_epoch(dm_in uint64 u64ClusterEpoch, dm_in bool_t bIsPrimary)
{
  g_stSync.u64ClusterEpoch = u64ClusterEpoch;
  g_stSync.bIsPrimary = bIsPrimary;
}

int sync_register_entity(dm_in const bf_sync_entity_reg_st *pstReg)
{
  uint32 u32I = 0u;

  if ((NULL == pstReg) || (NULL == pstReg->pcEntityType) || ('\0' == pstReg->pcEntityType[0]))
  {
    return DM_INVALID;
  }
  if (NULL != sync__find_entity(pstReg->pcEntityType))
  {
    return DM_EXISTS;
  }
  for (u32I = 0u; u32I < BF_SYNC_ENTITY_MAX; u32I++)
  {
    if (DM_FALSE == g_stSync.astEntities[u32I].bUsed)
    {
      g_stSync.astEntities[u32I].bUsed = DM_TRUE;
      bf_str_copy(g_stSync.astEntities[u32I].acType, BF_SYNC_TYPE_CAP, pstReg->pcEntityType);
      g_stSync.astEntities[u32I].stReg = *pstReg;
      g_stSync.astEntities[u32I].stReg.pcEntityType = g_stSync.astEntities[u32I].acType;
      return DM_OK;
    }
  }
  return DM_BUSY;
}

int sync_notify_change(dm_in const char *pcEntityType, dm_in const char *pcUid,
                       dm_in const char *pcJsonOpt)
{
  return sync__dirty_enqueue_core(pcEntityType, pcUid, DM_FALSE, pcJsonOpt, DM_FALSE);
}

int sync_notify_delete(dm_in const char *pcEntityType, dm_in const char *pcUid)
{
  return sync__dirty_enqueue_core(pcEntityType, pcUid, DM_TRUE, NULL, DM_FALSE);
}

int sync_record_delete_tombstone_db(dm_in dm_db_st *pstDb, dm_in const char *pcEntityType,
                                    dm_in const char *pcUid)
{
  dm_stmt_st *pstChk = NULL;
  bool_t bHasTbl = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pcEntityType) || ('\0' == pcEntityType[0]) || (NULL == pcUid) ||
      ('\0' == pcUid[0]))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(
      pstDb, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='sync_tombstone';", &pstChk);
  if (DM_OK != iRc)
  {
    return DM_OK;
  }
  bHasTbl = (DM_DB_ROW == dm_db_step(pstChk)) ? DM_TRUE : DM_FALSE;
  dm_db_finalize(pstChk);
  if (DM_FALSE == bHasTbl)
  {
    return DM_OK;
  }
  iRc = sync__tombstone_upsert_db(pstDb, pcEntityType, pcUid, sync__now_ms(),
                                  g_stSync.u64ClusterEpoch);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)sync__hash_delete_db(pstDb, pcEntityType, pcUid);
  return DM_OK;
}

void sync_set_clock_offset_ms(dm_in int64 i64OffsetMs)
{
  g_stSync.i64ClockOffsetMs = i64OffsetMs;
}

void sync_get_stats(dm_out bf_sync_stats_st *pstOut)
{
  if (NULL != pstOut)
  {
    *pstOut = g_stSync.stStats;
  }
}

uint32 sync_dirty_count(void)
{
  uint32 u32Cnt = 0u;
  if (DM_TRUE != g_stSync.bLockInited)
  {
    return 0u;
  }
  dm_mutex_lock(&g_stSync.stDirtyLock);
  u32Cnt = g_stSync.u32DirtyCnt;
  dm_mutex_unlock(&g_stSync.stDirtyLock);
  return u32Cnt;
}
