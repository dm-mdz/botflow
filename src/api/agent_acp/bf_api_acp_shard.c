/**
 ******************************************************************************
 * @file    bf_api_acp_shard.c
 * @brief   BF-644 混合项目亲和分池（>=5 独享 / <=4 拼车 / 5-2 滞回防抖）、
 *          四阶段最少负载路由、20m 低峰温和 bDraining 缩容、全机默认 10 进程硬顶
 *          三级退让与轮次边界无损迁槽（保留 MCP 令牌与 native_sess_id）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.shard"

#include "bf_api_acp_priv.h"

#include "common/bf_dfx_log.h"

#include <string.h>

typedef struct bf_acp_proj_pool_ent
{
  bool_t bUsed;
  int64 i64ProjID;
  bool_t bExclusive;
  uint32 u32LastBotCount;
  uint64 u64LastChangedMonoMs;
} bf_acp_proj_pool_ent_st;

typedef struct bf_acp_pool_scale_track
{
  bool_t bUsed;
  char acVendor[32];
  char acEnvFp[64];
  bool_t bSkipPerms;
  char acLaunchFp[65];
  int64 i64OwnerProjID;
  uint64 u64LowLoadSinceMonoMs;
} bf_acp_pool_scale_track_st;

typedef struct bf_acp_pick_opt
{
  const char *pcVendor;
  const char *pcEnvFp;
  bool_t bProcSkip;
  const char *pcLaunchFp;
  int64 i64OwnerProjID;
  int64 i64ReqProjID;
  uint32 u32CapLimit;
  bool_t bAllowCancelling;
  bool_t bAllowCongested;
  bool_t bAllowDraining;
  bool_t bAnyOwnerPool;
} bf_acp_pick_opt_st;

static bf_acp_proj_pool_ent_st g_astProjPools[BF_ACP_PROJ_POOL_MAX];
static bf_acp_pool_scale_track_st g_astPoolScaleTrack[BF_ACP_PROC_MAX];

void bf_acp__shard_reset(void)
{
  memset(g_astProjPools, 0, sizeof(g_astProjPools));
  memset(g_astPoolScaleTrack, 0, sizeof(g_astPoolScaleTrack));
}

static bool_t bf_acp__shard_proc_is_live(dm_in const bf_acp_proc_st *pstP)
{
  return ((NULL != pstP) && (DM_TRUE == pstP->bUsed) &&
          ((BF_ACP_ST_STARTING == pstP->eState) || (BF_ACP_ST_HANDSHAKING == pstP->eState) ||
           (BF_ACP_ST_READY == pstP->eState)))
             ? DM_TRUE
             : DM_FALSE;
}

static uint32 bf_acp__shard_effective_max_live_procs(void)
{
  uint32 u32Cap = (g_stAcpMgr.stCfg.u32MaxLiveProcs > 0u) ? g_stAcpMgr.stCfg.u32MaxLiveProcs
                                                          : BF_ACP_DEFAULT_MAX_LIVE_PROCS;
  return (u32Cap > BF_ACP_PROC_MAX) ? BF_ACP_PROC_MAX : u32Cap;
}

static bool_t bf_acp__shard_has_free_proc_slot(void)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    if (DM_TRUE != g_stAcpMgr.astProcs[u32I].bUsed)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

uint32 bf_acp__shard_live_proc_count(void)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;

  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    if (DM_TRUE == bf_acp__shard_proc_is_live(&g_stAcpMgr.astProcs[u32I]))
    {
      u32Cnt++;
    }
  }
  return u32Cnt;
}

bool_t bf_acp__shard_has_spawn_budget(void)
{
  return ((bf_acp__shard_live_proc_count() < bf_acp__shard_effective_max_live_procs()) &&
          (DM_TRUE == bf_acp__shard_has_free_proc_slot()))
             ? DM_TRUE
             : DM_FALSE;
}

bf_acp_proc_st *bf_acp__shard_alloc_proc_slot(void)
{
  uint32 u32I = 0u;

  if (DM_FALSE == bf_acp__shard_has_spawn_budget())
  {
    (void)bf_acp__shard_reclaim_one_empty_proc();
    if (DM_FALSE == bf_acp__shard_has_spawn_budget())
    {
      return NULL;
    }
  }
  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    if (DM_TRUE != g_stAcpMgr.astProcs[u32I].bUsed)
    {
      bf_acp_proc_st *pstProc = &g_stAcpMgr.astProcs[u32I];
      memset(pstProc, 0, sizeof(*pstProc));
      pstProc->bUsed = DM_TRUE;
      pstProc->u32ProcID = u32I + 1u;
      g_stAcpMgr.u32NextProcGen = (g_stAcpMgr.u32NextProcGen + 1u) & 0xFFFFFFu;
      if (0u == g_stAcpMgr.u32NextProcGen)
      {
        g_stAcpMgr.u32NextProcGen = 1u;
      }
      pstProc->u32Gen = g_stAcpMgr.u32NextProcGen;
      pstProc->eState = BF_ACP_ST_STARTING;
      pstProc->hProc = BF_PROC_H_INVALID;
      return pstProc;
    }
  }
  return NULL;
}

static bf_acp_proj_pool_ent_st *bf_acp__shard_find_or_alloc_pool(dm_in int64 i64ProjID)
{
  uint32 u32I = 0u;
  bf_acp_proj_pool_ent_st *pstFree = NULL;
  bf_acp_proj_pool_ent_st *pstOldest = NULL;

  for (u32I = 0u; u32I < BF_ACP_PROJ_POOL_MAX; u32I++)
  {
    bf_acp_proj_pool_ent_st *pstE = &g_astProjPools[u32I];
    if (DM_FALSE == pstE->bUsed)
    {
      if (NULL == pstFree)
      {
        pstFree = pstE;
      }
      continue;
    }
    if (pstE->i64ProjID == i64ProjID)
    {
      return pstE;
    }
    if ((NULL == pstOldest) || (pstE->u64LastChangedMonoMs < pstOldest->u64LastChangedMonoMs))
    {
      pstOldest = pstE;
    }
  }
  if (NULL != pstFree)
  {
    memset(pstFree, 0, sizeof(*pstFree));
    pstFree->bUsed = DM_TRUE;
    pstFree->i64ProjID = i64ProjID;
    return pstFree;
  }
  if (NULL != pstOldest)
  {
    memset(pstOldest, 0, sizeof(*pstOldest));
    pstOldest->bUsed = DM_TRUE;
    pstOldest->i64ProjID = i64ProjID;
    return pstOldest;
  }
  return NULL;
}

static uint32 bf_acp__shard_effective_soft_cap(dm_in uint32 u32HardCap)
{
  uint32 u32Soft = (g_stAcpMgr.stCfg.u32SoftMuxCap > 0u) ? g_stAcpMgr.stCfg.u32SoftMuxCap
                                                         : BF_ACP_DEFAULT_SOFT_MUX_CAP;
  if (0u == u32HardCap)
  {
    return 1u;
  }
  return (u32Soft > u32HardCap) ? u32HardCap : u32Soft;
}

bool_t bf_acp__shard_slot_can_drain_now(dm_in const bf_acp_slot_st *pstSlot)
{
  if ((NULL == pstSlot) || (DM_TRUE != pstSlot->bUsed))
  {
    return DM_FALSE;
  }
  return ((BF_ACP_ST_READY == pstSlot->eState) && (0u == pstSlot->u32ActiveTurns) &&
          (DM_FALSE == pstSlot->bCancellingTurn) && (DM_FALSE == pstSlot->bAsyncStreamActive) &&
          (DM_FALSE == pstSlot->bAsyncSubagentArmed) &&
          (DM_FALSE == bf_acp__slot_has_active_runner(pstSlot->u32SlotID)))
             ? DM_TRUE
             : DM_FALSE;
}

void bf_acp__shard_drain_migrating_slot(dm_io bf_acp_slot_st *pstSlot)
{
  bf_acp_vendor_caps_st stVCaps;

  if ((NULL == pstSlot) || (DM_TRUE != pstSlot->bUsed))
  {
    return;
  }
  memset(&stVCaps, 0, sizeof(stVCaps));
  (void)bf_acp_vendor_mux_caps_get(pstSlot->acVendor, &stVCaps);
  if ('\0' != pstSlot->acNativeSessID[0])
  {
    bf_acp__persist_session_ref(pstSlot);
  }
  BF_DFX_DEBUG((&(bf_dfx_ctx_st){.pcOp = "SHARD_MIGRATE",
                                 .i64BotID = pstSlot->i64BotID,
                                 .u32SlotID = pstSlot->u32SlotID}),
               "proj=%lld proc=%u sess=%s", (long long)pstSlot->i64ProjID,
               (unsigned)pstSlot->u32ProcID, pstSlot->acNativeSessID);
  pstSlot->bPendingMigrate = DM_FALSE;
  bf_acp__proc_detach_slot(pstSlot, stVCaps.bSupportsSessionClose);
  bf_acp__slot_release_resources_ex(pstSlot, DM_FALSE);
}

void bf_acp__shard_mark_proj_slots_migrate(dm_in int64 i64ProjID)
{
  uint32 u32I = 0u;

  if (i64ProjID <= 0)
  {
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    const bf_acp_proc_st *pstP = NULL;
    if ((DM_TRUE != pstS->bUsed) || (pstS->i64ProjID != i64ProjID) ||
        (0 == strcmp(pstS->acVendor, "codex")))
    {
      continue;
    }
    pstP = bf_acp__slot_proc(pstS);
    if ((NULL == pstP) || (DM_TRUE != pstP->bSharedMux) || (0 != pstP->i64OwnerProjID))
    {
      continue;
    }
    if (DM_TRUE == bf_acp__shard_slot_can_drain_now(pstS))
    {
      bf_acp__shard_drain_migrating_slot(pstS);
    }
    else
    {
      pstS->bPendingMigrate = DM_TRUE;
    }
  }
}

int64 bf_acp__shard_resolve_owner_proj(dm_in int64 i64ProjID, dm_in uint32 u32ProjActiveBotCount,
                                       dm_out bool_t *pbPromotedOut)
{
  bf_acp_proj_pool_ent_st *pstE = NULL;
  uint64 u64Now = 0u;
  bool_t bPromoted = DM_FALSE;

  if (NULL != pbPromotedOut)
  {
    *pbPromotedOut = DM_FALSE;
  }
  if (i64ProjID <= 0)
  {
    return 0;
  }
  pstE = bf_acp__shard_find_or_alloc_pool(i64ProjID);
  if (NULL == pstE)
  {
    return (u32ProjActiveBotCount >= BF_ACP_POOL_PROMOTE_BOTS) ? i64ProjID : 0;
  }
  u64Now = (uint64)bf_now_mono_ms();
  if (0u == pstE->u64LastChangedMonoMs)
  {
    pstE->bExclusive = (u32ProjActiveBotCount >= BF_ACP_POOL_PROMOTE_BOTS) ? DM_TRUE : DM_FALSE;
    pstE->u32LastBotCount = u32ProjActiveBotCount;
    pstE->u64LastChangedMonoMs = u64Now;
  }
  else if (u32ProjActiveBotCount > 0u)
  {
    pstE->u32LastBotCount = u32ProjActiveBotCount;
    if ((DM_FALSE == pstE->bExclusive) && (u32ProjActiveBotCount >= BF_ACP_POOL_PROMOTE_BOTS))
    {
      pstE->bExclusive = DM_TRUE;
      pstE->u64LastChangedMonoMs = u64Now;
      bPromoted = DM_TRUE;
    }
    else if ((DM_TRUE == pstE->bExclusive) && (u32ProjActiveBotCount <= BF_ACP_POOL_DEMOTE_BOTS))
    {
      pstE->bExclusive = DM_FALSE;
      pstE->u64LastChangedMonoMs = u64Now;
      BF_DFX_DEBUG((&(bf_dfx_ctx_st){.pcOp = "SHARD_DEMOTE_CARPOOL"}),
                   "proj=%lld bots=%u thresh=%u", (long long)i64ProjID,
                   (unsigned)u32ProjActiveBotCount, (unsigned)BF_ACP_POOL_DEMOTE_BOTS);
    }
  }
  if (DM_TRUE == bPromoted)
  {
    BF_DFX_DEBUG((&(bf_dfx_ctx_st){.pcOp = "SHARD_PROMOTE_EXCL"}), "proj=%lld bots=%u thresh=%u",
                 (long long)i64ProjID, (unsigned)u32ProjActiveBotCount,
                 (unsigned)BF_ACP_POOL_PROMOTE_BOTS);
    bf_acp__shard_mark_proj_slots_migrate(i64ProjID);
    if (NULL != pbPromotedOut)
    {
      *pbPromotedOut = DM_TRUE;
    }
  }
  return (DM_TRUE == pstE->bExclusive) ? i64ProjID : 0;
}

uint32 bf_acp__shard_proc_active_turns(dm_in const bf_acp_proc_st *pstProc)
{
  uint32 u32I = 0u;
  uint32 u32Sum = 0u;

  if ((NULL == pstProc) || (DM_TRUE != pstProc->bUsed))
  {
    return 0u;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE == pstS->bUsed) && (pstS->u32ProcID == pstProc->u32ProcID) &&
        (pstS->u32ProcGen == pstProc->u32Gen))
    {
      u32Sum += pstS->u32ActiveTurns;
    }
  }
  return (u32Sum > pstProc->u32ActiveTurns) ? u32Sum : pstProc->u32ActiveTurns;
}

static bool_t bf_acp__shard_proc_all_slots_drainable(dm_in const bf_acp_proc_st *pstProc)
{
  uint32 u32I = 0u;

  if ((NULL == pstProc) || (0u != bf_acp__shard_proc_active_turns(pstProc)))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE == pstS->bUsed) && (pstS->u32ProcID == pstProc->u32ProcID) &&
        (pstS->u32ProcGen == pstProc->u32Gen) &&
        (DM_FALSE == bf_acp__shard_slot_can_drain_now(pstS)))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static bool_t bf_acp__shard_reclaim_proc_now(dm_io bf_acp_proc_st *pstProc,
                                             dm_in const char *pcReason)
{
  bf_acp_vendor_caps_st stVCaps;
  uint32 u32S = 0u;

  if ((NULL == pstProc) || (DM_TRUE != pstProc->bUsed))
  {
    return DM_FALSE;
  }
  memset(&stVCaps, 0, sizeof(stVCaps));
  (void)bf_acp_vendor_mux_caps_get(pstProc->acVendor, &stVCaps);
  for (u32S = 0u; u32S < BF_ACP_SLOT_MAX; u32S++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32S];
    if ((DM_TRUE != pstS->bUsed) || (pstS->u32ProcID != pstProc->u32ProcID) ||
        (pstS->u32ProcGen != pstProc->u32Gen))
    {
      continue;
    }
    if ('\0' != pstS->acNativeSessID[0])
    {
      bf_acp__persist_session_ref(pstS);
    }
    bf_acp__proc_detach_slot(pstS, stVCaps.bSupportsSessionClose);
    bf_acp__slot_release_resources_ex(pstS, DM_FALSE);
  }
  pstProc->bDraining = DM_FALSE;
  pstProc->u64DrainingSinceMs = 0u;
  if ((DM_TRUE == pstProc->bUsed) && (BF_ACP_ST_STOPPING != pstProc->eState))
  {
    (void)bf_acp__proc_stop(pstProc);
  }
  BF_DFX_DEBUG((&(bf_dfx_ctx_st){.pcOp = "SHARD_RECLAIM"}),
               "proc=%u vendor=%s owner=%lld reason=%s", (unsigned)pstProc->u32ProcID,
               pstProc->acVendor, (long long)pstProc->i64OwnerProjID,
               (NULL != pcReason) ? pcReason : "reclaim");
  return ((DM_FALSE == pstProc->bUsed) || (BF_ACP_ST_STOPPING == pstProc->eState) ||
          (BF_ACP_ST_GONE == pstProc->eState))
             ? DM_TRUE
             : DM_FALSE;
}

bool_t bf_acp__shard_try_reap_drained_proc(dm_io bf_acp_proc_st *pstProc)
{
  bool_t bReaped = DM_FALSE;

  if ((NULL == pstProc) || (DM_TRUE != pstProc->bUsed) || (DM_TRUE != pstProc->bDraining) ||
      (BF_ACP_ST_READY != pstProc->eState) || (DM_TRUE == bf_acp__proc_is_primary(pstProc)))
  {
    return DM_FALSE;
  }
  if (DM_FALSE == bf_acp__shard_proc_all_slots_drainable(pstProc))
  {
    return DM_FALSE;
  }
  bReaped = bf_acp__shard_reclaim_proc_now(pstProc, "draining_reap");
  bf_acp__sweep_timer_sync();
  return bReaped;
}

static uint8 bf_acp__shard_reclaim_tier(dm_in const bf_acp_proc_st *pstP)
{
  if (0u == pstP->u32AttachedSlots)
  {
    return (DM_TRUE == pstP->bDraining) ? 0u : 1u;
  }
  return (DM_TRUE == pstP->bDraining) ? 2u : 3u;
}

bool_t bf_acp__shard_reclaim_one_empty_proc(void)
{
  bf_acp_proc_st *pstBest = NULL;
  uint8 u8BestTier = 255u;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[u32I];
    uint8 u8Tier = 0u;
    if ((DM_TRUE != pstP->bUsed) || (BF_ACP_ST_READY != pstP->eState) ||
        (DM_TRUE == bf_acp__proc_is_primary(pstP)) ||
        (DM_FALSE == bf_acp__shard_proc_all_slots_drainable(pstP)))
    {
      continue;
    }
    u8Tier = bf_acp__shard_reclaim_tier(pstP);
    if ((NULL == pstBest) || (u8Tier < u8BestTier) ||
        ((u8Tier == u8BestTier) && ((pstP->u64LastActiveMonoMs < pstBest->u64LastActiveMonoMs) ||
                                    ((pstP->u64LastActiveMonoMs == pstBest->u64LastActiveMonoMs) &&
                                     (pstP->u32Gen < pstBest->u32Gen)))))
    {
      pstBest = pstP;
      u8BestTier = u8Tier;
    }
  }
  if (NULL == pstBest)
  {
    return DM_FALSE;
  }
  return bf_acp__shard_reclaim_proc_now(pstBest, "max_live_reclaim");
}

static bool_t bf_acp__shard_proc_has_proj_slot(dm_in const bf_acp_proc_st *pstProc,
                                               dm_in int64 i64ProjID)
{
  uint32 u32I = 0u;

  if ((NULL == pstProc) || (i64ProjID <= 0))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE == pstS->bUsed) && (pstS->u32ProcID == pstProc->u32ProcID) &&
        (pstS->u32ProcGen == pstProc->u32Gen) && (pstS->i64ProjID == i64ProjID))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf_acp__shard_proc_matches_pool(dm_in const bf_acp_proc_st *pstP,
                                              dm_in const char *pcVendor, dm_in const char *pcEnvFp,
                                              dm_in bool_t bProcSkip, dm_in const char *pcLaunchFp,
                                              dm_in int64 i64OwnerProjID, dm_in bool_t bAnyOwner)
{
  bool_t bIgnoreOwner =
      ((DM_TRUE == bAnyOwner) || (0 == strcmp(pcVendor, "codex"))) ? DM_TRUE : DM_FALSE;

  if ((DM_TRUE != pstP->bUsed) || (DM_TRUE != pstP->bSharedMux) ||
      ((BF_ACP_ST_READY != pstP->eState) && (BF_ACP_ST_HANDSHAKING != pstP->eState)))
  {
    return DM_FALSE;
  }
  if (((DM_FALSE == bIgnoreOwner) && (pstP->i64OwnerProjID != i64OwnerProjID)) ||
      (0 != strcmp(pstP->acVendor, pcVendor)) || (0 != strcmp(pstP->acEnvFp, pcEnvFp)) ||
      (pstP->bSkipPerms != bProcSkip) || (0 != strcmp(pstP->acLaunchFp, pcLaunchFp)))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bf_acp_pool_scale_track_st *
bf_acp__shard_find_scale_track(dm_in const char *pcVendor, dm_in const char *pcEnvFp,
                               dm_in bool_t bSkipPerms, dm_in const char *pcLaunchFp,
                               dm_in int64 i64OwnerProjID, dm_in bool_t bCreate)
{
  uint32 u32I = 0u;
  bf_acp_pool_scale_track_st *pstFree = NULL;
  bf_acp_pool_scale_track_st *pstOldest = NULL;

  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    bf_acp_pool_scale_track_st *pstT = &g_astPoolScaleTrack[u32I];
    if (DM_FALSE == pstT->bUsed)
    {
      if (NULL == pstFree)
      {
        pstFree = pstT;
      }
      continue;
    }
    if ((pstT->i64OwnerProjID == i64OwnerProjID) && (pstT->bSkipPerms == bSkipPerms) &&
        (0 == strcmp(pstT->acVendor, pcVendor)) && (0 == strcmp(pstT->acEnvFp, pcEnvFp)) &&
        (0 == strcmp(pstT->acLaunchFp, pcLaunchFp)))
    {
      return pstT;
    }
    if ((NULL == pstOldest) || (pstT->u64LowLoadSinceMonoMs < pstOldest->u64LowLoadSinceMonoMs))
    {
      pstOldest = pstT;
    }
  }
  if (DM_FALSE == bCreate)
  {
    return NULL;
  }
  pstFree = (NULL != pstFree) ? pstFree : pstOldest;
  if (NULL != pstFree)
  {
    memset(pstFree, 0, sizeof(*pstFree));
    pstFree->bUsed = DM_TRUE;
    bf_acp__copy_str(pstFree->acVendor, sizeof(pstFree->acVendor), pcVendor);
    bf_acp__copy_str(pstFree->acEnvFp, sizeof(pstFree->acEnvFp), pcEnvFp);
    pstFree->bSkipPerms = bSkipPerms;
    bf_acp__copy_str(pstFree->acLaunchFp, sizeof(pstFree->acLaunchFp), pcLaunchFp);
    pstFree->i64OwnerProjID = i64OwnerProjID;
  }
  return pstFree;
}

static void bf_acp__shard_cancel_pool_draining(dm_in const char *pcVendor,
                                               dm_in const char *pcEnvFp, dm_in bool_t bSkipPerms,
                                               dm_in const char *pcLaunchFp,
                                               dm_in int64 i64OwnerProjID)
{
  bf_acp_pool_scale_track_st *pstTrack = bf_acp__shard_find_scale_track(
      pcVendor, pcEnvFp, bSkipPerms, pcLaunchFp, i64OwnerProjID, DM_FALSE);
  uint32 u32I = 0u;

  if (NULL != pstTrack)
  {
    pstTrack->u64LowLoadSinceMonoMs = 0u;
  }
  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[u32I];
    if ((DM_TRUE == pstP->bDraining) && (BF_ACP_ST_READY == pstP->eState) &&
        (DM_TRUE == bf_acp__shard_proc_matches_pool(pstP, pcVendor, pcEnvFp, bSkipPerms, pcLaunchFp,
                                                    i64OwnerProjID, DM_FALSE)))
    {
      pstP->bDraining = DM_FALSE;
      pstP->u64DrainingSinceMs = 0u;
    }
  }
}

static bf_acp_proc_st *bf_acp__shard_pick_draining_victim(dm_in const bf_acp_proc_st *pstKey)
{
  bf_acp_proc_st *pstVictim = NULL;
  uint32 u32BestTurns = 0u;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[u32I];
    uint32 u32Turns = 0u;
    if ((BF_ACP_ST_READY != pstP->eState) || (DM_TRUE == pstP->bDraining) ||
        (DM_TRUE == bf_acp__proc_is_primary(pstP)) ||
        (DM_FALSE == bf_acp__shard_proc_matches_pool(pstP, pstKey->acVendor, pstKey->acEnvFp,
                                                     pstKey->bSkipPerms, pstKey->acLaunchFp,
                                                     pstKey->i64OwnerProjID, DM_FALSE)))
    {
      continue;
    }
    u32Turns = bf_acp__shard_proc_active_turns(pstP);
    if ((NULL == pstVictim) || (u32Turns < u32BestTurns) ||
        ((u32Turns == u32BestTurns) && ((pstP->u32AttachedSlots < pstVictim->u32AttachedSlots) ||
                                        ((pstP->u32AttachedSlots == pstVictim->u32AttachedSlots) &&
                                         (pstP->u32Gen > pstVictim->u32Gen)))))
    {
      pstVictim = pstP;
      u32BestTurns = u32Turns;
    }
  }
  return pstVictim;
}

static uint32 bf_acp__shard_sweep_one_pool(dm_in const bf_acp_proc_st *pstKey,
                                           dm_in uint64 u64NowMonoMs, dm_in uint64 u64ScaleDownMs)
{
  uint32 u32Shards = 0u;
  uint32 u32NonDraining = 0u;
  uint32 u32Active = 0u;
  uint32 u32I = 0u;
  bf_acp_pool_scale_track_st *pstTrack = NULL;
  bf_acp_proc_st *pstVictim = NULL;

  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    const bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[u32I];
    if (DM_FALSE == bf_acp__shard_proc_matches_pool(pstP, pstKey->acVendor, pstKey->acEnvFp,
                                                    pstKey->bSkipPerms, pstKey->acLaunchFp,
                                                    pstKey->i64OwnerProjID, DM_FALSE))
    {
      continue;
    }
    u32Shards++;
    if (DM_FALSE == pstP->bDraining)
    {
      u32NonDraining++;
    }
    u32Active += bf_acp__shard_proc_active_turns(pstP);
  }
  if (u32Shards < 2u)
  {
    pstTrack = bf_acp__shard_find_scale_track(pstKey->acVendor, pstKey->acEnvFp, pstKey->bSkipPerms,
                                              pstKey->acLaunchFp, pstKey->i64OwnerProjID, DM_FALSE);
    if (NULL != pstTrack)
    {
      pstTrack->u64LowLoadSinceMonoMs = 0u;
    }
    return 0u;
  }
  if (u32Active >= BF_ACP_POOL_SCALE_DOWN_RECOVER_MIN)
  {
    bf_acp__shard_cancel_pool_draining(pstKey->acVendor, pstKey->acEnvFp, pstKey->bSkipPerms,
                                       pstKey->acLaunchFp, pstKey->i64OwnerProjID);
    return 0u;
  }
  if ((u32Active > BF_ACP_POOL_SCALE_DOWN_ACTIVE_MAX) || (u32NonDraining < 2u))
  {
    pstTrack = bf_acp__shard_find_scale_track(pstKey->acVendor, pstKey->acEnvFp, pstKey->bSkipPerms,
                                              pstKey->acLaunchFp, pstKey->i64OwnerProjID, DM_FALSE);
    if (NULL != pstTrack)
    {
      pstTrack->u64LowLoadSinceMonoMs = 0u;
    }
    return 0u;
  }
  pstTrack = bf_acp__shard_find_scale_track(pstKey->acVendor, pstKey->acEnvFp, pstKey->bSkipPerms,
                                            pstKey->acLaunchFp, pstKey->i64OwnerProjID, DM_TRUE);
  if (NULL == pstTrack)
  {
    return 0u;
  }
  if (0u == pstTrack->u64LowLoadSinceMonoMs)
  {
    pstTrack->u64LowLoadSinceMonoMs = u64NowMonoMs;
    return 0u;
  }
  if ((u64NowMonoMs < pstTrack->u64LowLoadSinceMonoMs) ||
      ((u64NowMonoMs - pstTrack->u64LowLoadSinceMonoMs) < u64ScaleDownMs))
  {
    return 0u;
  }
  pstVictim = bf_acp__shard_pick_draining_victim(pstKey);
  if (NULL == pstVictim)
  {
    return 0u;
  }
  pstVictim->bDraining = DM_TRUE;
  pstVictim->u64DrainingSinceMs = u64NowMonoMs;
  pstTrack->u64LowLoadSinceMonoMs = 0u;
  BF_DFX_DEBUG(
      (&(bf_dfx_ctx_st){.pcOp = "SHARD_MARK_DRAIN"}), "proc=%u pool_proj=%lld active=%u slots=%u",
      (unsigned)pstVictim->u32ProcID, (long long)pstKey->i64OwnerProjID,
      (unsigned)bf_acp__shard_proc_active_turns(pstVictim), (unsigned)pstVictim->u32AttachedSlots);
  return (DM_TRUE == bf_acp__shard_try_reap_drained_proc(pstVictim)) ? 1u : 0u;
}

uint32 bf_acp__shard_sweep_scale_down(dm_in uint64 u64NowMonoMs)
{
  uint32 u32I = 0u;
  uint32 u32J = 0u;
  uint32 u32Stopped = 0u;
  uint32 u32ScaleSec = (g_stAcpMgr.stCfg.u32ScaleDownSec > 0u) ? g_stAcpMgr.stCfg.u32ScaleDownSec
                                                               : BF_ACP_DEFAULT_SCALE_DOWN_SEC;
  uint64 u64ScaleDownMs = (uint64)u32ScaleSec * 1000ull;

  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    if (DM_TRUE == bf_acp__shard_try_reap_drained_proc(&g_stAcpMgr.astProcs[u32I]))
    {
      u32Stopped++;
    }
  }
  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    const bf_acp_proc_st *pstKey = &g_stAcpMgr.astProcs[u32I];
    bool_t bSeen = DM_FALSE;
    if ((DM_TRUE != pstKey->bUsed) || (DM_TRUE != pstKey->bSharedMux) ||
        ((BF_ACP_ST_READY != pstKey->eState) && (BF_ACP_ST_HANDSHAKING != pstKey->eState)))
    {
      continue;
    }
    for (u32J = 0u; u32J < u32I; u32J++)
    {
      if (DM_TRUE == bf_acp__shard_proc_matches_pool(
                         &g_stAcpMgr.astProcs[u32J], pstKey->acVendor, pstKey->acEnvFp,
                         pstKey->bSkipPerms, pstKey->acLaunchFp, pstKey->i64OwnerProjID, DM_FALSE))
      {
        bSeen = DM_TRUE;
        break;
      }
    }
    if (DM_FALSE == bSeen)
    {
      u32Stopped += bf_acp__shard_sweep_one_pool(pstKey, u64NowMonoMs, u64ScaleDownMs);
    }
  }
  return u32Stopped;
}

bool_t bf_acp__shard_has_multi_shard_pool(void)
{
  uint32 u32I = 0u;
  uint32 u32J = 0u;

  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    const bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[u32I];
    if ((DM_TRUE != pstP->bUsed) || (DM_TRUE != pstP->bSharedMux) ||
        ((BF_ACP_ST_READY != pstP->eState) && (BF_ACP_ST_HANDSHAKING != pstP->eState)))
    {
      continue;
    }
    if (DM_TRUE == pstP->bDraining)
    {
      return DM_TRUE;
    }
    for (u32J = u32I + 1u; u32J < BF_ACP_PROC_MAX; u32J++)
    {
      if (DM_TRUE == bf_acp__shard_proc_matches_pool(
                         &g_stAcpMgr.astProcs[u32J], pstP->acVendor, pstP->acEnvFp,
                         pstP->bSkipPerms, pstP->acLaunchFp, pstP->i64OwnerProjID, DM_FALSE))
      {
        return DM_TRUE;
      }
    }
  }
  return DM_FALSE;
}

static bool_t bf_acp__shard_attach_proc(dm_io bf_acp_proc_st *pstProc)
{
  if ((DM_TRUE == pstProc->bRealProc) && (BF_PROC_H_INVALID != pstProc->hProc))
  {
    if (DM_OK != proc_hold(pstProc->hProc))
    {
      return DM_FALSE;
    }
  }
  pstProc->u32AttachedSlots++;
  pstProc->u64LastActiveMonoMs = (uint64)bf_now_mono_ms();
  return DM_TRUE;
}

static bool_t bf_acp__shard_is_better_cand(dm_in const bf_acp_proc_st *pstCand,
                                           dm_in uint32 u32CandTurns, dm_in bool_t bCandLocal,
                                           dm_in const bf_acp_proc_st *pstBest,
                                           dm_in uint32 u32BestTurns, dm_in bool_t bBestLocal)
{
  if (NULL == pstBest)
  {
    return DM_TRUE;
  }
  if (u32CandTurns != u32BestTurns)
  {
    return (u32CandTurns < u32BestTurns) ? DM_TRUE : DM_FALSE;
  }
  if (pstCand->u32AttachedSlots != pstBest->u32AttachedSlots)
  {
    return (pstCand->u32AttachedSlots < pstBest->u32AttachedSlots) ? DM_TRUE : DM_FALSE;
  }
  if (bCandLocal != bBestLocal)
  {
    return (DM_TRUE == bCandLocal) ? DM_TRUE : DM_FALSE;
  }
  return (pstCand->u32Gen < pstBest->u32Gen) ? DM_TRUE : DM_FALSE;
}

static bf_acp_proc_st *bf_acp__shard_pick_least_loaded(dm_in const bf_acp_pick_opt_st *pstOpt)
{
  bf_acp_proc_st *pstBest = NULL;
  uint32 u32BestTurns = 0u;
  bool_t bBestLocal = DM_FALSE;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    bf_acp_proc_st *pstCand = &g_stAcpMgr.astProcs[u32I];
    uint32 u32Turns = 0u;
    bool_t bLocal = DM_FALSE;
    if ((DM_FALSE == bf_acp__shard_proc_matches_pool(
                         pstCand, pstOpt->pcVendor, pstOpt->pcEnvFp, pstOpt->bProcSkip,
                         pstOpt->pcLaunchFp, pstOpt->i64OwnerProjID, pstOpt->bAnyOwnerPool)) ||
        (pstCand->u32AttachedSlots >= pstOpt->u32CapLimit))
    {
      continue;
    }
    if (((DM_FALSE == pstOpt->bAllowDraining) && (DM_TRUE == pstCand->bDraining)) ||
        ((DM_FALSE == pstOpt->bAllowCongested) && (DM_TRUE == pstCand->bWriteCongested)) ||
        ((DM_FALSE == pstOpt->bAllowCancelling) &&
         (DM_TRUE == bf_acp__proc_has_cancelling_slot(pstCand))))
    {
      continue;
    }
    u32Turns = bf_acp__shard_proc_active_turns(pstCand);
    bLocal = ((0 == pstOpt->i64OwnerProjID) && (pstOpt->i64ReqProjID > 0))
                 ? bf_acp__shard_proc_has_proj_slot(pstCand, pstOpt->i64ReqProjID)
                 : DM_FALSE;
    if (DM_TRUE ==
        bf_acp__shard_is_better_cand(pstCand, u32Turns, bLocal, pstBest, u32BestTurns, bBestLocal))
    {
      pstBest = pstCand;
      u32BestTurns = u32Turns;
      bBestLocal = bLocal;
    }
  }
  return pstBest;
}

static bf_acp_proc_st *bf_acp__shard_try_stage3_absorb(dm_io bf_acp_pick_opt_st *pstOpt,
                                                       dm_in uint32 u32HardCap,
                                                       dm_in uint32 u32PoolShards)
{
  bf_acp_proc_st *pstBest = NULL;

  pstOpt->u32CapLimit = u32HardCap;
  pstOpt->bAllowDraining = DM_FALSE;
  pstOpt->bAnyOwnerPool = DM_FALSE;
  pstBest = bf_acp__shard_pick_least_loaded(pstOpt);
  if ((NULL != pstBest) && (DM_TRUE == bf_acp__shard_attach_proc(pstBest)))
  {
    return pstBest;
  }
  pstOpt->bAllowDraining = DM_TRUE;
  pstBest = bf_acp__shard_pick_least_loaded(pstOpt);
  if ((NULL != pstBest) && (DM_TRUE == bf_acp__shard_attach_proc(pstBest)))
  {
    pstBest->bDraining = DM_FALSE;
    pstBest->u64DrainingSinceMs = 0u;
    return pstBest;
  }
  if ((0u == u32PoolShards) && (DM_FALSE == bf_acp__shard_has_spawn_budget()))
  {
    if (pstOpt->i64OwnerProjID > 0)
    {
      pstOpt->i64OwnerProjID = 0;
      pstBest = bf_acp__shard_pick_least_loaded(pstOpt);
    }
    if (NULL == pstBest)
    {
      pstOpt->bAnyOwnerPool = DM_TRUE;
      pstBest = bf_acp__shard_pick_least_loaded(pstOpt);
    }
    if ((NULL != pstBest) && (DM_TRUE == bf_acp__shard_attach_proc(pstBest)))
    {
      pstBest->bDraining = DM_FALSE;
      pstBest->u64DrainingSinceMs = 0u;
      {
        static bf_dfx_rl_bucket_st s_stShardCapRlBkt;
        BF_DFX_WARN_RL(&s_stShardCapRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u,
                       (&(bf_dfx_ctx_st){.pcOp = "SHARD_MAX_PROCS_ABSORB"}), "proc=%u owner=%lld",
                       (unsigned)pstBest->u32ProcID, (long long)pstBest->i64OwnerProjID);
      }
      return pstBest;
    }
  }
  return NULL;
}

bf_acp_proc_st *
bf_acp__shard_try_acquire_proc(dm_in const bf_acp_cmd_spec_st *pstCmd,
                               dm_in const bf_acp_spawn_req_st *pstReq, dm_in const char *pcUseEnv,
                               dm_in const char *pcLaunchFp, dm_in int64 i64TargetOwnerProjID,
                               dm_in uint32 u32HardCap, dm_out bool_t *pbCapBlockedOut)
{
  bf_acp_pick_opt_st stOpt;
  bool_t bIsCodex = (0 == strcmp(pstCmd->acVendor, "codex")) ? DM_TRUE : DM_FALSE;
  uint32 u32MaxPoolShards = (DM_TRUE == bIsCodex) ? 1u : BF_ACP_MAX_SHARDS_PER_POOL;
  uint32 u32SoftCap =
      (DM_TRUE == bIsCodex) ? u32HardCap : bf_acp__shard_effective_soft_cap(u32HardCap);
  uint32 u32PoolShards = 0u;
  uint32 u32PoolActiveTurns = 0u;
  uint32 u32I = 0u;
  bf_acp_proc_st *pstBest = NULL;

  if (NULL != pbCapBlockedOut)
  {
    *pbCapBlockedOut = DM_FALSE;
  }
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcVendor = pstCmd->acVendor;
  stOpt.pcEnvFp = pcUseEnv;
  stOpt.bProcSkip = bf_acp__proc_requires_skip_isolation(pstCmd);
  stOpt.pcLaunchFp = pcLaunchFp;
  stOpt.i64OwnerProjID = i64TargetOwnerProjID;
  stOpt.i64ReqProjID = pstReq->i64ProjID;
  stOpt.u32CapLimit = u32SoftCap;
  if (DM_TRUE == bIsCodex)
  {
    stOpt.bAllowCancelling = DM_TRUE;
    stOpt.bAnyOwnerPool = DM_TRUE;
  }

  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    const bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[u32I];
    if (DM_TRUE == bf_acp__shard_proc_matches_pool(pstP, stOpt.pcVendor, stOpt.pcEnvFp,
                                                   stOpt.bProcSkip, stOpt.pcLaunchFp,
                                                   i64TargetOwnerProjID, stOpt.bAnyOwnerPool))
    {
      u32PoolShards++;
      u32PoolActiveTurns += bf_acp__shard_proc_active_turns(pstP);
    }
  }
  /* 流量回升 0ms 瞬时恢复：新请求进入后总活跃 >5（>=6）立刻解除该池 bDraining */
  if ((u32PoolShards >= 2u) && ((u32PoolActiveTurns + 1u) >= BF_ACP_POOL_SCALE_DOWN_RECOVER_MIN))
  {
    bf_acp__shard_cancel_pool_draining(stOpt.pcVendor, stOpt.pcEnvFp, stOpt.bProcSkip,
                                       stOpt.pcLaunchFp, i64TargetOwnerProjID);
  }

  /* Stage 1: 同池内低于软上限(u32SoftCap)的最少负载优先（跳过 bDraining / 拥塞 / 取消中） */
  pstBest = bf_acp__shard_pick_least_loaded(&stOpt);
  if ((NULL != pstBest) && (DM_TRUE == bf_acp__shard_attach_proc(pstBest)))
  {
    return pstBest;
  }

  /* Stage 2: 软上限已满 -> 0 并发先走同池 LRU 复用；否则检查全机进程硬顶并尝试派生新分片 */
  if ((u32PoolShards > 0u) && (0u == u32PoolActiveTurns))
  {
    pstBest = bf_acp__proc_acquire_via_lru(stOpt.pcVendor, stOpt.pcEnvFp, stOpt.bProcSkip,
                                           stOpt.pcLaunchFp, i64TargetOwnerProjID, u32SoftCap);
    if (NULL != pstBest)
    {
      return pstBest;
    }
  }
  if (u32PoolShards < u32MaxPoolShards)
  {
    if (DM_TRUE == bf_acp__shard_has_spawn_budget())
    {
      return NULL;
    }
    /* Level 1: 触顶先立收 1 个空置非 primary 进程（无需等 20m） */
    if ((DM_TRUE == bf_acp__shard_reclaim_one_empty_proc()) &&
        (DM_TRUE == bf_acp__shard_has_spawn_budget()))
    {
      return NULL;
    }
  }

  /* Stage 3 (Level 2): 硬上限内最少负载吸收（含全忙触顶时跨池回退，严禁强杀活跃进程） */
  pstBest = bf_acp__shard_try_stage3_absorb(&stOpt, u32HardCap, u32PoolShards);
  if (NULL != pstBest)
  {
    return pstBest;
  }

  /* Stage 4 (Level 3): 同池硬上限也满 -> 同池 LRU 淘汰最老空闲槽 */
  pstBest = bf_acp__proc_acquire_via_lru(stOpt.pcVendor, stOpt.pcEnvFp, stOpt.bProcSkip,
                                         stOpt.pcLaunchFp, i64TargetOwnerProjID, u32HardCap);
  if (NULL != pstBest)
  {
    return pstBest;
  }
  if ((NULL != pbCapBlockedOut) && ((DM_FALSE == bf_acp__shard_has_spawn_budget()) ||
                                    ((DM_TRUE == bIsCodex) && (u32PoolShards >= u32MaxPoolShards))))
  {
    *pbCapBlockedOut = DM_TRUE;
  }
  return NULL;
}
