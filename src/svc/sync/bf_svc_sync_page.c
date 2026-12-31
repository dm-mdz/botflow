/**
 ******************************************************************************
 * @file    bf_svc_sync_page.c
 * @brief   M3 游标分页全量追赶、共享让路定时器（g_stSyncPace）与 RX 准入调度器
 *          （BF-695 / BF-639）：按队列深度微切片让路，保障交互 RPC 低尾延迟。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.sync.page"

#include "bf_svc_sync_priv.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"
#include "svc/sched/bf_svc_sched.h"

#include <dm/mem.h>
#include <string.h>

#define BF_SYNC_PAGE_SIZE_MSG 100u
#define BF_SYNC_PAGE_SIZE_DEFAULT 250u
#define BF_SYNC_PAGE_MAX_PAGES 2000u
#define BF_SYNC_RX_DELTA_INFLIGHT_MAX 2u
#define BF_SYNC_RX_DIGEST_INFLIGHT_MAX 1u
#define BF_SYNC_RX_QUEUE_MAX 2048u
#define BF_SYNC_RX_BP_HIGH_WM 256u
#define BF_SYNC_RX_BP_LOW_WM 128u
#define BF_SYNC_RX_OVERFLOW_RESYNC_WM 64u
#define BF_SYNC_RX_OVERFLOW_RESYNC_COOLDOWN_MS 3000u
#define BF_SYNC_DB_HOL_SLOW_MS 100LL

typedef struct sync__page_slot
{
  bool_t bUsed;
  bool_t bDeferred;
  char acPeerID[BF_SYNC_DEV_CAP];
  uint64 u64Gen;
  uint32 u32EntIdx;
  uint32 u32PageIdx;
  int64 i64SinceMs;
  int64 i64AfterMs;
  char acAfterUid[BF_SYNC_UID_CAP];
} sync__page_slot_st;

typedef struct sync__page_step_job
{
  sync__page_slot_st stReq;
  int64 i64NextMs;
  char acNextUid[BF_SYNC_UID_CAP];
  bool_t bHasMore;
  uint32 u32RowCnt;
  uint64 u64StartMonoMs;
  char acEntityType[BF_SYNC_TYPE_CAP];
} sync__page_step_job_st;

typedef struct sync__pace_mgr
{
  bool_t bTimerActive;
  bool_t bRxBackpressured;
  uint64 u64PaceGen;
  uint32 u32DeltaInFlight;
  uint32 u32DigestInFlight;
  sync__delta_rx_job_st *pstDeltaHead;
  sync__delta_rx_job_st *pstDeltaTail;
  uint32 u32DeltaQ;
  sync__digest_rx_job_st *pstDigestHead;
  sync__digest_rx_job_st *pstDigestTail;
  uint32 u32DigestQ;
} sync__pace_mgr_st;

static sync__page_slot_st g_astPageSlots[BF_SYNC_PEER_MAX];
static uint64 g_u64PageGenSeq = 0u;
static sync__pace_mgr_st g_stSyncPace;
static bf_dfx_rl_bucket_st g_stPageWarnRlBkt;
static bf_dfx_rl_bucket_st g_stPaceSlowRlBkt;
static bf_dfx_rl_bucket_st g_stPaceYieldRlBkt;
static bf_dfx_rl_bucket_st g_stPaceDropRlBkt;
static bf_dfx_rl_bucket_st g_stPaceResyncRlBkt;

static void sync__page_submit_slot(dm_io sync__page_slot_st *pstSlot);
static void sync__rx_pace_pump(dm_in bool_t bFromTimer);

static uint32 sync__page_size_for_entity(dm_in const char *pcType)
{
  if ((NULL != pcType) && (0 == strcmp(pcType, "msg")))
  {
    return BF_SYNC_PAGE_SIZE_MSG;
  }
  return BF_SYNC_PAGE_SIZE_DEFAULT;
}

uint32 sync__pace_delay_ms(dm_out uint32 *pu32QCurOut)
{
  dm_db_stats_st stSt;
  uint32 u32SelfInFlight = 0u;
  uint32 u32OtherQ = 0u;

  memset(&stSt, 0, sizeof(stSt));
  dm_db_stats_get(&stSt);
  u32SelfInFlight = g_stSyncPace.u32DeltaInFlight + g_stSyncPace.u32DigestInFlight;
  u32OtherQ = (stSt.u32QueueCur > u32SelfInFlight) ? (stSt.u32QueueCur - u32SelfInFlight) : 0u;
  if (NULL != pu32QCurOut)
  {
    *pu32QCurOut = u32OtherQ;
  }
  if (0u == u32OtherQ)
  {
    return 0u;
  }
  return (u32OtherQ >= 8u) ? 50u : 20u;
}

void sync__pace_log_slow(dm_in const char *pcOp, dm_in const char *pcEntity, dm_in uint32 u32Rows,
                         dm_in int64 i64ElapsedMs)
{
  dm_db_stats_st stSt;
  bf_dfx_ctx_st stDfx = {.pcOp = "SYNC_DB_HOL_SLOW", .i32Rc = DM_OK, .i64Ms = i64ElapsedMs};

  if (i64ElapsedMs <= BF_SYNC_DB_HOL_SLOW_MS)
  {
    return;
  }
  memset(&stSt, 0, sizeof(stSt));
  dm_db_stats_get(&stSt);
  BF_DFX_WARN_RL(&g_stPaceSlowRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                 "op=%s entity=%s rows=%u db_q_cur=%u db_q_peak=%u", (NULL != pcOp) ? pcOp : "-",
                 (NULL != pcEntity) ? pcEntity : "-", (unsigned)u32Rows, (unsigned)stSt.u32QueueCur,
                 (unsigned)stSt.u32QueuePeak);
}

static void sync__pace_log_yield(dm_in uint32 u32DelayMs, dm_in uint32 u32QCur)
{
  bf_dfx_ctx_st stDfx = {.pcOp = "SYNC_RX_PACE_YIELD", .i32Rc = DM_OK, .i64Ms = (int64)u32DelayMs};

  BF_DFX_INFO_RL(&g_stPaceYieldRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 2u, &stDfx,
                 "pending_delta=%u pending_digest=%u db_q_cur=%u", (unsigned)g_stSyncPace.u32DeltaQ,
                 (unsigned)g_stSyncPace.u32DigestQ, (unsigned)u32QCur);
}

static void sync__pace_on_timer(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  uint32 u32I = 0u;

  (void)pstCtx;
  (void)pvUser;
  g_stSyncPace.bTimerActive = DM_FALSE;
  if (DM_TRUE != g_stSync.bInited)
  {
    return;
  }
  for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
  {
    if ((DM_TRUE == g_astPageSlots[u32I].bUsed) && (DM_TRUE == g_astPageSlots[u32I].bDeferred))
    {
      g_astPageSlots[u32I].bDeferred = DM_FALSE;
      sync__page_submit_slot(&g_astPageSlots[u32I]);
    }
  }
  sync__reconcile_pace_on_timer();
  sync__rx_pace_pump(DM_TRUE);
}

int sync__pace_init(void)
{
  uint64 u64NextGen = g_stSyncPace.u64PaceGen + 1u;

  memset(&g_stSyncPace, 0, sizeof(g_stSyncPace));
  g_stSyncPace.u64PaceGen = u64NextGen;
  return DM_OK;
}

void sync__pace_fini(void)
{
  uint32 u32I = 0u;

  sync__page_catchup_reset();
  sync__reconcile_pace_reset();
  sync__rx_pace_reset();
  for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
  {
    g_stSync.astPeers[u32I].bOplogInFlight = DM_FALSE;
  }
  if (DM_TRUE == g_stSyncPace.bTimerActive)
  {
    g_stSyncPace.bTimerActive = DM_FALSE;
    (void)sched_cancel_key("sync.rx.pace");
  }
}

void sync__pace_arm_timer(dm_in uint32 u32DelayMs)
{
  bf_sched_job_req_st stReq;
  uint32 u32Delay = (u32DelayMs > 0u) ? u32DelayMs : 1u;

  if ((DM_TRUE != g_stSync.bInited) || (DM_TRUE == g_stSyncPace.bTimerActive))
  {
    return;
  }
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = "sync.rx.pace";
  stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stReq.u32DelayMs = u32Delay;
  stReq.u32RepeatMs = 0u;
  stReq.pfCb = sync__pace_on_timer;
  if (DM_OK == sched_schedule(&stReq, NULL))
  {
    g_stSyncPace.bTimerActive = DM_TRUE;
  }
}

static void sync__rx_pace_submit_delta(dm_io sync__delta_rx_job_st *pstJ)
{
  pstJ->pstNext = NULL;
  pstJ->u64PaceGen = g_stSyncPace.u64PaceGen;
  g_stSyncPace.u32DeltaInFlight++;
  if (DM_OK != dm_db_submit(sync__tr_delta_db_job, sync__tr_delta_db_done, pstJ))
  {
    if (g_stSyncPace.u32DeltaInFlight > 0u)
    {
      g_stSyncPace.u32DeltaInFlight--;
    }
    sync__tr_delta_job_free(pstJ);
  }
}

static void sync__rx_pace_submit_digest(dm_io sync__digest_rx_job_st *pstJ)
{
  pstJ->pstNext = NULL;
  pstJ->u64PaceGen = g_stSyncPace.u64PaceGen;
  g_stSyncPace.u32DigestInFlight++;
  if (DM_OK != dm_db_submit(sync__tr_digest_db_job, sync__tr_digest_db_done, pstJ))
  {
    if (g_stSyncPace.u32DigestInFlight > 0u)
    {
      g_stSyncPace.u32DigestInFlight--;
    }
    sync__tr_digest_job_free(pstJ);
  }
}

static void sync__rx_pace_maybe_resume_and_recover(void)
{
  uint32 u32I = 0u;
  uint64 u64Now = 0u;

  if (DM_TRUE != g_stSync.bInited)
  {
    return;
  }
  if ((DM_TRUE == g_stSyncPace.bRxBackpressured) &&
      (g_stSyncPace.u32DeltaQ <= BF_SYNC_RX_BP_LOW_WM) &&
      (g_stSyncPace.u32DigestQ <= BF_SYNC_RX_BP_LOW_WM))
  {
    g_stSyncPace.bRxBackpressured = DM_FALSE;
    sync__tr_rx_backpressure_set(NULL, DM_FALSE);
  }
  if ((g_stSyncPace.u32DeltaQ > BF_SYNC_RX_OVERFLOW_RESYNC_WM) ||
      (g_stSyncPace.u32DigestQ > BF_SYNC_RX_OVERFLOW_RESYNC_WM))
  {
    return;
  }
  u64Now = (uint64)bf_now_mono_ms();
  for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
  {
    bf__sync_peer_st *pstPeer = &g_stSync.astPeers[u32I];
    if ((DM_FALSE == pstPeer->bUsed) || (DM_FALSE == pstPeer->bDeltaOverflowed) ||
        (DM_FALSE == pstPeer->bAuthed) || (DM_FALSE == pstPeer->bConnected))
    {
      continue;
    }
    if ((pstPeer->u64LastOverflowResyncMonoMs > 0u) &&
        (u64Now >= pstPeer->u64LastOverflowResyncMonoMs) &&
        ((u64Now - pstPeer->u64LastOverflowResyncMonoMs) < BF_SYNC_RX_OVERFLOW_RESYNC_COOLDOWN_MS))
    {
      continue;
    }
    pstPeer->bDeltaOverflowed = DM_FALSE;
    pstPeer->u64LastOverflowResyncMonoMs = u64Now;
    {
      bf_dfx_ctx_st stDfx = {.pcOp = "SYNC_RX_OVERFLOW_RESYNC", .i32Rc = DM_OK};
      BF_DFX_INFO_RL(&g_stPaceResyncRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                     "peer=%s drops=%llu q_len=%u", pstPeer->acPeerID,
                     (unsigned long long)pstPeer->u64OverflowDropCnt,
                     (unsigned)g_stSyncPace.u32DeltaQ);
    }
    if ((DM_FALSE == g_stSync.bIsPrimary) &&
        (('\0' == g_stSync.acPrimaryDevID[0]) ||
         (0 == strcmp(pstPeer->acPeerID, g_stSync.acPrimaryDevID))))
    {
      sync__tr_send_oplog_req_from_cursor(pstPeer->acPeerID);
    }
    else if (DM_TRUE == g_stSync.bIsPrimary)
    {
      (void)sync_trigger_reconcile("rx_overflow_recovery");
    }
  }
}

static void sync__rx_pace_pump(dm_in bool_t bFromTimer)
{
  uint32 u32QCur = 0u;
  uint32 u32Delay = 0u;
  uint32 u32DeltaBudget = BF_SYNC_RX_DELTA_INFLIGHT_MAX;
  uint32 u32DigestBudget = BF_SYNC_RX_DIGEST_INFLIGHT_MAX;

  if (DM_TRUE != g_stSync.bInited)
  {
    return;
  }
  if ((0u == g_stSyncPace.u32DeltaQ) && (0u == g_stSyncPace.u32DigestQ))
  {
    sync__rx_pace_maybe_resume_and_recover();
    return;
  }
  u32Delay = sync__pace_delay_ms(&u32QCur);
  if (u32Delay > 0u)
  {
    if (DM_FALSE == bFromTimer)
    {
      sync__pace_log_yield(u32Delay, u32QCur);
      sync__pace_arm_timer(u32Delay);
      return;
    }
    u32DeltaBudget = 1u;
    u32DigestBudget = 1u;
  }
  while ((NULL != g_stSyncPace.pstDeltaHead) && (g_stSyncPace.u32DeltaInFlight < u32DeltaBudget))
  {
    sync__delta_rx_job_st *pstJ = g_stSyncPace.pstDeltaHead;
    g_stSyncPace.pstDeltaHead = pstJ->pstNext;
    if (NULL == g_stSyncPace.pstDeltaHead)
    {
      g_stSyncPace.pstDeltaTail = NULL;
    }
    if (g_stSyncPace.u32DeltaQ > 0u)
    {
      g_stSyncPace.u32DeltaQ--;
    }
    sync__rx_pace_submit_delta(pstJ);
    if (u32Delay > 0u)
    {
      break;
    }
  }
  while ((NULL != g_stSyncPace.pstDigestHead) && (g_stSyncPace.u32DigestInFlight < u32DigestBudget))
  {
    sync__digest_rx_job_st *pstJ = g_stSyncPace.pstDigestHead;
    g_stSyncPace.pstDigestHead = pstJ->pstNext;
    if (NULL == g_stSyncPace.pstDigestHead)
    {
      g_stSyncPace.pstDigestTail = NULL;
    }
    if (g_stSyncPace.u32DigestQ > 0u)
    {
      g_stSyncPace.u32DigestQ--;
    }
    sync__rx_pace_submit_digest(pstJ);
    if (u32Delay > 0u)
    {
      break;
    }
  }
  sync__rx_pace_maybe_resume_and_recover();
  if ((g_stSyncPace.u32DeltaQ > 0u) || (g_stSyncPace.u32DigestQ > 0u))
  {
    uint32 u32NextDelay = sync__pace_delay_ms(&u32QCur);
    if ((u32NextDelay > 0u) ||
        ((0u == g_stSyncPace.u32DeltaInFlight) && (g_stSyncPace.u32DeltaQ > 0u)) ||
        ((0u == g_stSyncPace.u32DigestInFlight) && (g_stSyncPace.u32DigestQ > 0u)))
    {
      sync__pace_arm_timer((u32NextDelay > 0u) ? u32NextDelay : 1u);
    }
  }
}

void sync__rx_pace_enqueue_delta(dm_io sync__delta_rx_job_st *pstJ)
{
  uint32 u32QCur = 0u;
  uint32 u32Delay = 0u;

  if (NULL == pstJ)
  {
    return;
  }
  if (DM_TRUE != g_stSync.bInited)
  {
    sync__tr_delta_job_free(pstJ);
    return;
  }
  u32Delay = sync__pace_delay_ms(&u32QCur);
  if ((0u == g_stSyncPace.u32DeltaQ) &&
      (g_stSyncPace.u32DeltaInFlight < BF_SYNC_RX_DELTA_INFLIGHT_MAX) && (0u == u32Delay))
  {
    sync__rx_pace_submit_delta(pstJ);
    return;
  }
  if (g_stSyncPace.u32DeltaQ >= BF_SYNC_RX_QUEUE_MAX)
  {
    bf__sync_peer_st *pstPeer = sync__find_peer(pstJ->acPeerID);
    bf_dfx_ctx_st stDfx = {.pcOp = "SYNC_RX_QUEUE_DROP", .i32Rc = DM_BUSY};
    if (NULL != pstPeer)
    {
      pstPeer->bDeltaOverflowed = DM_TRUE;
      pstPeer->u64OverflowDropCnt++;
    }
    if (DM_FALSE == g_stSyncPace.bRxBackpressured)
    {
      g_stSyncPace.bRxBackpressured = DM_TRUE;
      sync__tr_rx_backpressure_set(NULL, DM_TRUE);
    }
    BF_DFX_WARN_RL(&g_stPaceDropRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                   "kind=%s peer=%s q_len=%u", "delta", pstJ->acPeerID,
                   (unsigned)g_stSyncPace.u32DeltaQ);
    sync__tr_delta_job_free(pstJ);
    return;
  }
  pstJ->pstNext = NULL;
  if (NULL == g_stSyncPace.pstDeltaTail)
  {
    g_stSyncPace.pstDeltaHead = pstJ;
    g_stSyncPace.pstDeltaTail = pstJ;
  }
  else
  {
    g_stSyncPace.pstDeltaTail->pstNext = pstJ;
    g_stSyncPace.pstDeltaTail = pstJ;
  }
  g_stSyncPace.u32DeltaQ++;
  if ((DM_FALSE == g_stSyncPace.bRxBackpressured) &&
      (g_stSyncPace.u32DeltaQ >= BF_SYNC_RX_BP_HIGH_WM))
  {
    g_stSyncPace.bRxBackpressured = DM_TRUE;
    sync__tr_rx_backpressure_set(NULL, DM_TRUE);
  }
  if (u32Delay > 0u)
  {
    sync__pace_log_yield(u32Delay, u32QCur);
    sync__pace_arm_timer(u32Delay);
  }
  else if (0u == g_stSyncPace.u32DeltaInFlight)
  {
    sync__pace_arm_timer(1u);
  }
}

void sync__rx_pace_on_delta_done(dm_in uint64 u64Gen)
{
  if ((DM_TRUE != g_stSync.bInited) || (u64Gen != g_stSyncPace.u64PaceGen))
  {
    return;
  }
  if (g_stSyncPace.u32DeltaInFlight > 0u)
  {
    g_stSyncPace.u32DeltaInFlight--;
  }
  sync__rx_pace_pump(DM_FALSE);
}

void sync__rx_pace_enqueue_digest(dm_io sync__digest_rx_job_st *pstJ)
{
  uint32 u32QCur = 0u;
  uint32 u32Delay = 0u;

  if (NULL == pstJ)
  {
    return;
  }
  if (DM_TRUE != g_stSync.bInited)
  {
    sync__tr_digest_job_free(pstJ);
    return;
  }
  u32Delay = sync__pace_delay_ms(&u32QCur);
  if ((0u == g_stSyncPace.u32DigestQ) &&
      (g_stSyncPace.u32DigestInFlight < BF_SYNC_RX_DIGEST_INFLIGHT_MAX) && (0u == u32Delay))
  {
    sync__rx_pace_submit_digest(pstJ);
    return;
  }
  if (g_stSyncPace.u32DigestQ >= BF_SYNC_RX_QUEUE_MAX)
  {
    bf__sync_peer_st *pstPeer = sync__find_peer(pstJ->acPeerID);
    bf_dfx_ctx_st stDfx = {.pcOp = "SYNC_RX_QUEUE_DROP", .i32Rc = DM_BUSY};
    if (NULL != pstPeer)
    {
      pstPeer->bDeltaOverflowed = DM_TRUE;
      pstPeer->u64OverflowDropCnt++;
    }
    if (DM_FALSE == g_stSyncPace.bRxBackpressured)
    {
      g_stSyncPace.bRxBackpressured = DM_TRUE;
      sync__tr_rx_backpressure_set(NULL, DM_TRUE);
    }
    BF_DFX_WARN_RL(&g_stPaceDropRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                   "kind=%s peer=%s q_len=%u", "digest", pstJ->acPeerID,
                   (unsigned)g_stSyncPace.u32DigestQ);
    sync__tr_digest_job_free(pstJ);
    return;
  }
  pstJ->pstNext = NULL;
  if (NULL == g_stSyncPace.pstDigestTail)
  {
    g_stSyncPace.pstDigestHead = pstJ;
    g_stSyncPace.pstDigestTail = pstJ;
  }
  else
  {
    g_stSyncPace.pstDigestTail->pstNext = pstJ;
    g_stSyncPace.pstDigestTail = pstJ;
  }
  g_stSyncPace.u32DigestQ++;
  if ((DM_FALSE == g_stSyncPace.bRxBackpressured) &&
      (g_stSyncPace.u32DigestQ >= BF_SYNC_RX_BP_HIGH_WM))
  {
    g_stSyncPace.bRxBackpressured = DM_TRUE;
    sync__tr_rx_backpressure_set(NULL, DM_TRUE);
  }
  if (u32Delay > 0u)
  {
    sync__pace_log_yield(u32Delay, u32QCur);
    sync__pace_arm_timer(u32Delay);
  }
  else if (0u == g_stSyncPace.u32DigestInFlight)
  {
    sync__pace_arm_timer(1u);
  }
}

void sync__rx_pace_on_digest_done(dm_in uint64 u64Gen)
{
  if ((DM_TRUE != g_stSync.bInited) || (u64Gen != g_stSyncPace.u64PaceGen))
  {
    return;
  }
  if (g_stSyncPace.u32DigestInFlight > 0u)
  {
    g_stSyncPace.u32DigestInFlight--;
  }
  sync__rx_pace_pump(DM_FALSE);
}

void sync__rx_pace_reset(void)
{
  sync__delta_rx_job_st *pstD = g_stSyncPace.pstDeltaHead;
  sync__digest_rx_job_st *pstG = g_stSyncPace.pstDigestHead;

  if (DM_TRUE == g_stSyncPace.bRxBackpressured)
  {
    g_stSyncPace.bRxBackpressured = DM_FALSE;
    sync__tr_rx_backpressure_set(NULL, DM_FALSE);
  }
  g_stSyncPace.u64PaceGen++;
  g_stSyncPace.u32DeltaInFlight = 0u;
  g_stSyncPace.u32DigestInFlight = 0u;
  g_stSyncPace.pstDeltaHead = NULL;
  g_stSyncPace.pstDeltaTail = NULL;
  g_stSyncPace.u32DeltaQ = 0u;
  g_stSyncPace.pstDigestHead = NULL;
  g_stSyncPace.pstDigestTail = NULL;
  g_stSyncPace.u32DigestQ = 0u;

  while (NULL != pstD)
  {
    sync__delta_rx_job_st *pstNext = pstD->pstNext;
    sync__tr_delta_job_free(pstD);
    pstD = pstNext;
  }
  while (NULL != pstG)
  {
    sync__digest_rx_job_st *pstNext = pstG->pstNext;
    sync__tr_digest_job_free(pstG);
    pstG = pstNext;
  }
}

static uint32 sync__page_find_next_ent(dm_in uint32 u32From)
{
  for (uint32 u32I = u32From; u32I < BF_SYNC_ENTITY_MAX; u32I++)
  {
    const bf__sync_entity_st *pstE = &g_stSync.astEntities[u32I];
    if ((DM_TRUE == pstE->bUsed) && (NULL != pstE->stReg.pfListPage) &&
        (NULL != pstE->stReg.pfSerialize))
      return u32I;
  }
  return BF_SYNC_ENTITY_MAX;
}

static sync__page_slot_st *sync__page_slot_find(dm_in const char *pcPeerID, dm_in bool_t bAlloc)
{
  sync__page_slot_st *pstFree = NULL;
  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
    return NULL;
  for (uint32 u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
  {
    if ((DM_TRUE == g_astPageSlots[u32I].bUsed) &&
        (0 == strcmp(g_astPageSlots[u32I].acPeerID, pcPeerID)))
      return &g_astPageSlots[u32I];
    if ((DM_FALSE == g_astPageSlots[u32I].bUsed) && (NULL == pstFree))
      pstFree = &g_astPageSlots[u32I];
  }
  if ((DM_TRUE == bAlloc) && (NULL != pstFree))
  {
    memset(pstFree, 0, sizeof(*pstFree));
    pstFree->bUsed = DM_TRUE;
    bf_str_copy(pstFree->acPeerID, sizeof(pstFree->acPeerID), pcPeerID);
    return pstFree;
  }
  return NULL;
}

static void sync__page_emit_uids_db(dm_in dm_db_st *pstDb, dm_in const char *pcPeerID,
                                    dm_in const bf__sync_entity_st *pstEnt,
                                    dm_in const char *pcUidsJson)
{
  size_t uItemsLen = 0u;
  size_t uItemsCap = 1024u;
  uint32 u32ChunkItems = 0u;
  bf__sync_tx_frame_st *pstHead = NULL;
  bf__sync_tx_frame_st *pstTail = NULL;
  size_t uLen = strlen(pcUidsJson);
  size_t uP = sync__skip_ws(pcUidsJson, 0u, uLen);
  char *pcItems = (char *)dm_malloc_tag(uItemsCap, DM_MEM_TAG_SCENARIO);

  if (NULL == pcItems)
    return;
  pcItems[0] = '\0';
  if ((uP < uLen) && ('[' == pcUidsJson[uP]))
  {
    uP++;
    while ((uP < uLen) && (DM_TRUE == g_stSync.bInited))
    {
      size_t uEnd = 0u, uDecLen = 0u;
      char acUid[BF_SYNC_UID_CAP];
      uP = sync__skip_ws(pcUidsJson, uP, uLen);
      if ((uP >= uLen) || (']' == pcUidsJson[uP]) ||
          !sync__scan_json_str(pcUidsJson, uLen, uP, &uEnd))
        break;
      if (sync__json_unescape_str(pcUidsJson + uP + 1u, (uEnd - uP) - 2u, acUid, sizeof(acUid),
                                  &uDecLen))
        sync__tr_append_live_uid_db(pstDb, pcPeerID, pstEnt, acUid, &pcItems, &uItemsLen,
                                    &uItemsCap, &u32ChunkItems, &pstHead, &pstTail);
      uP = sync__skip_ws(pcUidsJson, uEnd, uLen);
      if ((uP < uLen) && (',' == pcUidsJson[uP]))
        uP++;
    }
  }
  if ((u32ChunkItems > 0u) && (DM_TRUE == g_stSync.bInited))
    (void)sync__tr_stage_chunk(pcPeerID, pcItems, uItemsLen, &pstHead, &pstTail);
  dm_free_tag(pcItems);
  if (NULL != pstHead)
  {
    if (DM_TRUE == g_stSync.bInited)
      sync__tx_queue_append_and_wake(pstHead, pstTail);
    else
      sync__tx_frame_list_free(pstHead);
  }
}

static int sync__page_step_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sync__page_step_job_st *pstJ = (sync__page_step_job_st *)pvUser;
  bf__sync_entity_st stEntCopy;
  char *pcUidsJson = NULL;
  uint32 u32RowCnt = 0u;
  uint32 u32PageSize = BF_SYNC_PAGE_SIZE_DEFAULT;
  int iRc = DM_OK;

  if ((NULL == pstJ) || (DM_FALSE == g_stSync.bInited) ||
      (pstJ->stReq.u32EntIdx >= BF_SYNC_ENTITY_MAX))
    return DM_OK;
  stEntCopy = g_stSync.astEntities[pstJ->stReq.u32EntIdx];
  if ((DM_FALSE == stEntCopy.bUsed) || (NULL == stEntCopy.stReg.pfListPage) ||
      (NULL == stEntCopy.stReg.pfSerialize))
    return DM_OK;
  bf_str_copy(pstJ->acEntityType, sizeof(pstJ->acEntityType), stEntCopy.acType);
  u32PageSize = sync__page_size_for_entity(stEntCopy.acType);
  iRc =
      stEntCopy.stReg.pfListPage(pstDb, pstJ->stReq.i64AfterMs, pstJ->stReq.acAfterUid, u32PageSize,
                                 &pcUidsJson, &u32RowCnt, &pstJ->i64NextMs, pstJ->acNextUid,
                                 sizeof(pstJ->acNextUid), &pstJ->bHasMore, stEntCopy.stReg.pvCtx);
  pstJ->u32RowCnt = u32RowCnt;
  if ((DM_OK == iRc) && (DM_TRUE == g_stSync.bInited) && (NULL != pcUidsJson) && (u32RowCnt > 0u))
    sync__page_emit_uids_db(pstDb, pstJ->stReq.acPeerID, &stEntCopy, pcUidsJson);
  else
    pstJ->bHasMore = DM_FALSE;
  if (NULL != pcUidsJson)
    dm_free_tag(pcUidsJson);
  return iRc;
}

static void sync__page_schedule_slot(dm_io sync__page_slot_st *pstSlot)
{
  uint32 u32QCur = 0u;
  uint32 u32Delay = sync__pace_delay_ms(&u32QCur);

  if (u32Delay > 0u)
  {
    sync__pace_log_yield(u32Delay, u32QCur);
    pstSlot->bDeferred = DM_TRUE;
    sync__pace_arm_timer(u32Delay);
    return;
  }
  pstSlot->bDeferred = DM_FALSE;
  sync__page_submit_slot(pstSlot);
}

static void sync__page_arm_ent(dm_io sync__page_slot_st *pstSlot, dm_in uint32 u32Ent,
                               dm_in bool_t bAllowYield)
{
  pstSlot->u32EntIdx = u32Ent;
  pstSlot->u32PageIdx = 0u;
  pstSlot->i64AfterMs = (pstSlot->i64SinceMs > 0) ? pstSlot->i64SinceMs : 0;
  pstSlot->acAfterUid[0] = '\0';
  if (DM_TRUE == bAllowYield)
  {
    sync__page_schedule_slot(pstSlot);
  }
  else
  {
    pstSlot->bDeferred = DM_FALSE;
    sync__page_submit_slot(pstSlot);
  }
}

static void sync__page_step_db_done(dm_in int iRc, dm_io void *pvUser)
{
  sync__page_step_job_st *pstJ = (sync__page_step_job_st *)pvUser;
  sync__page_slot_st *pstSlot = NULL;
  uint64 u64Now = 0u;
  int64 i64Elapsed = 0;

  if (DM_TRUE == g_stSync.bInited)
    sync_drain_main_pending();
  if (NULL == pstJ)
    return;
  u64Now = (uint64)bf_now_mono_ms();
  i64Elapsed = (u64Now >= pstJ->u64StartMonoMs) ? (int64)(u64Now - pstJ->u64StartMonoMs) : 0;
  sync__pace_log_slow("page_catchup", pstJ->acEntityType, pstJ->u32RowCnt, i64Elapsed);
  pstSlot =
      (DM_TRUE == g_stSync.bInited) ? sync__page_slot_find(pstJ->stReq.acPeerID, DM_FALSE) : NULL;
  if ((NULL == pstSlot) || (pstSlot->u64Gen != pstJ->stReq.u64Gen))
  {
    dm_free_tag(pstJ);
    return;
  }
  if ((DM_OK != iRc) || (DM_FALSE == bf_svc_sync_is_direct_peer(pstSlot->acPeerID)))
  {
    if (DM_OK != iRc)
    {
      bf_dfx_ctx_st stDfx = {.pcOp = "SYNC_PAGE_CATCHUP_ERR", .i32Rc = iRc};
      BF_DFX_WARN_RL(&g_stPageWarnRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx, "peer=%s page=%u",
                     pstSlot->acPeerID, (unsigned)pstJ->stReq.u32PageIdx);
    }
    memset(pstSlot, 0, sizeof(*pstSlot));
  }
  else if ((DM_TRUE == pstJ->bHasMore) && ((pstJ->stReq.u32PageIdx + 1u) < BF_SYNC_PAGE_MAX_PAGES))
  {
    pstSlot->i64AfterMs = pstJ->i64NextMs;
    bf_str_copy(pstSlot->acAfterUid, sizeof(pstSlot->acAfterUid), pstJ->acNextUid);
    pstSlot->u32PageIdx = pstJ->stReq.u32PageIdx + 1u;
    sync__page_schedule_slot(pstSlot);
  }
  else
  {
    uint32 u32NextEnt = sync__page_find_next_ent(pstSlot->u32EntIdx + 1u);
    if (u32NextEnt < BF_SYNC_ENTITY_MAX)
      sync__page_arm_ent(pstSlot, u32NextEnt, DM_TRUE);
    else
      memset(pstSlot, 0, sizeof(*pstSlot));
  }
  dm_free_tag(pstJ);
}

static void sync__page_submit_slot(dm_io sync__page_slot_st *pstSlot)
{
  sync__page_step_job_st *pstJ = NULL;
  if ((NULL == pstSlot) || (DM_FALSE == g_stSync.bInited))
    return;
  pstJ = (sync__page_step_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    memset(pstSlot, 0, sizeof(*pstSlot));
    return;
  }
  pstJ->stReq = *pstSlot;
  pstJ->u64StartMonoMs = (uint64)bf_now_mono_ms();
  if (DM_OK != dm_db_submit(sync__page_step_db_job, sync__page_step_db_done, pstJ))
  {
    dm_free_tag(pstJ);
    memset(pstSlot, 0, sizeof(*pstSlot));
  }
}

typedef struct sync__cursor_req_job
{
  char acPeerID[BF_SYNC_DEV_CAP];
  int64 i64LastReconcileMs;
} sync__cursor_req_job_st;

static int sync__tr_cursor_req_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sync__cursor_req_job_st *pstJ = (sync__cursor_req_job_st *)pvUser;
  if ((DM_TRUE != g_stSync.bInited) || (NULL == pstJ))
  {
    return DM_OK;
  }
  (void)sync__cursor_get_db(pstDb, pstJ->acPeerID, &pstJ->i64LastReconcileMs, NULL);
  return DM_OK;
}

static void sync__tr_cursor_req_db_done(dm_in int iRc, dm_io void *pvUser)
{
  sync__cursor_req_job_st *pstJ = (sync__cursor_req_job_st *)pvUser;
  (void)iRc;
  if (NULL == pstJ)
  {
    return;
  }
  if ((DM_TRUE == g_stSync.bInited) && (DM_FALSE == g_stSync.bIsPrimary) &&
      (DM_TRUE == sync_peer_is_connected(pstJ->acPeerID)) &&
      (DM_TRUE == sync_peer_is_authed(pstJ->acPeerID)))
  {
    bf__sync_peer_st *pstPeer = sync__find_peer(pstJ->acPeerID);
    int64 i64Cursor = pstJ->i64LastReconcileMs;
    if (NULL != pstPeer)
    {
      if (i64Cursor > pstPeer->i64LastReconcileMs)
      {
        pstPeer->i64LastReconcileMs = i64Cursor;
      }
      else if (pstPeer->i64LastReconcileMs > i64Cursor)
      {
        i64Cursor = pstPeer->i64LastReconcileMs;
      }
    }
    sync__tr_send_oplog_req(pstJ->acPeerID, sync__cursor_since_ms(i64Cursor, sync__now_ms()));
  }
  dm_free_tag(pstJ);
}

void sync__tr_send_oplog_req_from_cursor(dm_in const char *pcPeerID)
{
  sync__cursor_req_job_st *pstJ = NULL;
  bf__sync_peer_st *pstPeer = NULL;

  if ((DM_TRUE != g_stSync.bInited) || (NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return;
  }
  pstJ = (sync__cursor_req_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL != pstJ)
  {
    bf_str_copy(pstJ->acPeerID, sizeof(pstJ->acPeerID), pcPeerID);
    if (DM_OK == dm_db_submit(sync__tr_cursor_req_db_job, sync__tr_cursor_req_db_done, pstJ))
    {
      return;
    }
    dm_free_tag(pstJ);
  }
  pstPeer = sync__find_peer(pcPeerID);
  sync__tr_send_oplog_req(
      pcPeerID,
      sync__cursor_since_ms((NULL != pstPeer) ? pstPeer->i64LastReconcileMs : 0, sync__now_ms()));
}

void sync__page_catchup_start(dm_in const char *pcPeerID, dm_in int64 i64SinceMs)
{
  uint32 u32Ent = 0u;
  sync__page_slot_st *pstSlot = NULL;
  if ((DM_FALSE == g_stSync.bInited) || (DM_FALSE == bf_svc_sync_is_direct_peer(pcPeerID)))
    return;
  u32Ent = sync__page_find_next_ent(0u);
  pstSlot = (u32Ent < BF_SYNC_ENTITY_MAX) ? sync__page_slot_find(pcPeerID, DM_TRUE) : NULL;
  if (NULL == pstSlot)
    return;
  pstSlot->u64Gen = ++g_u64PageGenSeq;
  pstSlot->i64SinceMs = (i64SinceMs > 0) ? i64SinceMs : 0;
  sync__page_arm_ent(pstSlot, u32Ent, DM_FALSE);
}

void sync__page_catchup_cancel_peer(dm_in const char *pcPeerID)
{
  sync__page_slot_st *pstSlot = sync__page_slot_find(pcPeerID, DM_FALSE);
  bf__sync_peer_st *pstPeer = sync__find_peer(pcPeerID);
  if (NULL != pstSlot)
    memset(pstSlot, 0, sizeof(*pstSlot));
  if (NULL != pstPeer)
    pstPeer->bOplogInFlight = DM_FALSE;
}

void sync__page_catchup_reset(void)
{
  memset(g_astPageSlots, 0, sizeof(g_astPageSlots));
  g_u64PageGenSeq++;
}
