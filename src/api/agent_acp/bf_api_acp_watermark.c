/**
 ******************************************************************************
 * @file    bf_api_acp_watermark.c
 * @brief   BF-490 / BF-639 P0-13: 上下文双表水位与经济水位帽（min(pct, abs)）、
 *          Turn-1 膨胀诊断（ACP_TURN1_BLOAT）、DB 水位同步与空闲边界无感换班钩子。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.watermark"

#include "adapters/bf_acp_adapter.h"
#include "bf_api_acp_handoff_ctx.h"
#include "bf_api_acp_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "svc/push/bf_dfx_log.h"

#include <stdio.h>
#include <string.h>

static const char *bf_acp__watermark_zone_str(dm_in uint8 u8Zone)
{
  if (2u == u8Zone)
  {
    return "RED";
  }
  if (1u == u8Zone)
  {
    return "YELLOW";
  }
  return "GREEN";
}

uint64 bf_acp__mode_b_token_threshold(dm_in uint64 u64ContextWindow)
{
  if (u64ContextWindow > 0u)
  {
    return (u64ContextWindow * (uint64)BF_ACP_WATERMARK_RED_PCT) / 100u;
  }
  return BF_ACP_MODE_B_ABS_TOKENS;
}

void bf_acp__watermark_resolve_caps(dm_in const bf_acp_slot_st *pstSlot,
                                    dm_in uint64 u64ContextWindow,
                                    dm_out bf_acp_econ_caps_st *pstOut)
{
  bf_acp_context_window_res_st stWinRes;
  uint64 u64EffWin = u64ContextWindow;

  if (NULL == pstOut)
  {
    return;
  }
  if ((NULL != pstSlot) && ('\0' != pstSlot->acVendor[0]) && (u64ContextWindow > 0u) &&
      (DM_TRUE == bf_acp_adapter_resolve_context_window(pstSlot->acVendor, u64ContextWindow,
                                                        DM_FALSE, 0u, &stWinRes)))
  {
    u64EffWin = stWinRes.u64EffectiveWindow;
  }
  if (u64EffWin > 0u)
  {
    pstOut->u64YellowTokens = (u64EffWin * (uint64)BF_ACP_WATERMARK_SYNC_PCT) / 100u;
    pstOut->u64RedTokens = bf_acp__mode_b_token_threshold(u64EffWin);
    pstOut->u64HandoffTokens = pstOut->u64RedTokens;
    return;
  }
  pstOut->u64YellowTokens = BF_ACP_FALLBACK_SYNC_TOKENS;
  pstOut->u64RedTokens = BF_ACP_MODE_B_ABS_TOKENS;
  pstOut->u64HandoffTokens = BF_ACP_MODE_B_ABS_TOKENS;
}

void bf_acp__watermark_reset_slot(dm_io bf_acp_slot_st *pstSlot)
{
  if (NULL == pstSlot)
  {
    return;
  }
  pstSlot->u32TurnCount = 0u;
  pstSlot->u64CumTokens = 0u;
  pstSlot->u64LastUsedTokens = 0u;
  pstSlot->u64LastContextWindow = 0u;
  pstSlot->u64NativeContextWindow = 0u;
  bf_acp__billing_reset_thread(pstSlot);
  pstSlot->bHasContextThisTurn = DM_FALSE;
  pstSlot->u32ToolCallsThisTurn = 0u;
  pstSlot->acLastContextSource[0] = '\0';
  pstSlot->u32WatermarkPct = 0u;
  pstSlot->u32WatermarkLevel = 0u;
  pstSlot->u32CompactCount = 0u;
  pstSlot->u32RedPctStreak = 0u;
  pstSlot->u8WatermarkZone = 0u;
  pstSlot->bPreCompactSynced = DM_FALSE;
  pstSlot->bWatermarkWarned = DM_FALSE;
  pstSlot->bWatermarkHandoffPending = DM_FALSE;
  pstSlot->bWatermarkHandoffDone = DM_FALSE;
  pstSlot->bHandoffPendingIdle = DM_FALSE;
  pstSlot->bHandoffInFlight = DM_FALSE;
  pstSlot->acHandoffReason[0] = '\0';
  pstSlot->i64LastChannelConvID = 0;
  pstSlot->acLastChannelKind[0] = '\0';
  bf_acp_handoff_slot_cleanup(pstSlot);
}

uint8 bf_acp__watermark_calc_zone(dm_in const bf_acp_slot_st *pstSlot)
{
  bf_acp_econ_caps_st stCaps;
  uint64 u64Used = 0u;
  bool_t bWinKnown = DM_FALSE;

  if (NULL == pstSlot)
  {
    return 0u;
  }
  bf_acp__watermark_resolve_caps(pstSlot, pstSlot->u64LastContextWindow, &stCaps);
  u64Used = pstSlot->u64LastUsedTokens;
  bWinKnown = ((pstSlot->u64LastContextWindow > 0u) || (pstSlot->u32WatermarkPct > 0u)) ? DM_TRUE
                                                                                        : DM_FALSE;
  if ((pstSlot->u32CompactCount >= BF_ACP_COMPACT_RED_CNT) || (pstSlot->u32RedPctStreak >= 2u))
  {
    return 2u;
  }
  if ((pstSlot->u32CompactCount >= BF_ACP_COMPACT_YELLOW_CNT) ||
      ((DM_TRUE == bWinKnown) && (pstSlot->u32WatermarkPct >= BF_ACP_WATERMARK_SYNC_PCT)) ||
      ((DM_FALSE == bWinKnown) && (u64Used > 0u) && (u64Used >= stCaps.u64YellowTokens)))
  {
    return 1u;
  }
  return 0u;
}

static void bf_acp__watermark_sync_zone_db(dm_in const bf_acp_slot_st *pstSlot,
                                           dm_in uint8 u8PrevZone)
{
  if ((NULL == pstSlot) || (pstSlot->i64BotID <= 0) || (pstSlot->u8WatermarkZone == u8PrevZone) ||
      (DM_TRUE != g_stAcpMgr.stHooks.bDispatchToBiz))
  {
    return;
  }
  (void)bf_chat_handoff_zone_sync(pstSlot->i64BotID, pstSlot->i64ConvID,
                                  bf_acp__watermark_zone_str(pstSlot->u8WatermarkZone));
}

static void bf_acp__handoff_emit_hook(dm_in const bf_acp_slot_st *pstSlot,
                                      dm_in const char *pcReason, dm_in bool_t bTrigger)
{
  bf_acp_handoff_ev_st stEv;

  if ((NULL == pstSlot) || (NULL == g_stAcpMgr.stHooks.pfOnHandoffBoundary))
  {
    return;
  }
  memset(&stEv, 0, sizeof(stEv));
  stEv.i64BotID = pstSlot->i64BotID;
  stEv.i64ConvID = pstSlot->i64ConvID;
  stEv.u32SlotID = pstSlot->u32SlotID;
  stEv.u64UsedTokens =
      (pstSlot->u64LastUsedTokens > 0u) ? pstSlot->u64LastUsedTokens : pstSlot->u64CumTokens;
  stEv.u64ContextWindow = pstSlot->u64LastContextWindow;
  stEv.u32ContextPct = pstSlot->u32WatermarkPct;
  stEv.u32CompactCount = pstSlot->u32CompactCount;
  stEv.u32RedPctStreak = pstSlot->u32RedPctStreak;
  stEv.u32TurnCount = pstSlot->u32TurnCount;
  stEv.u8Zone = pstSlot->u8WatermarkZone;
  stEv.bTriggerHandoff = bTrigger;
  bf_acp__copy_str(stEv.acReason, sizeof(stEv.acReason), (NULL != pcReason) ? pcReason : "");
  bf_acp__copy_str(stEv.acOldSessID, sizeof(stEv.acOldSessID), pstSlot->acNativeSessID);
  g_stAcpMgr.stHooks.pfOnHandoffBoundary(&stEv, g_stAcpMgr.stHooks.pvUser);
}

static void bf_acp__handoff_try_idle_boundary(dm_io bf_acp_slot_st *pstSlot)
{
  char acMsg[192];
  char acReason[32];
  bool_t bIsModeBReason = DM_FALSE;

  if ((NULL == pstSlot) || (DM_TRUE != pstSlot->bHandoffPendingIdle) ||
      (pstSlot->u32ActiveTurns > 0u) || (DM_TRUE == pstSlot->bCancellingTurn) ||
      (DM_TRUE == pstSlot->bHandoffInFlight) || (pstSlot->i64BotID <= 0) ||
      (pstSlot->i64ConvID <= 0) ||
      (DM_TRUE == bf_acp__runner_has_active_for_conv(pstSlot->i64BotID, pstSlot->i64ConvID)))
  {
    return;
  }
  bf_acp__copy_str(acReason, sizeof(acReason),
                   ('\0' != pstSlot->acHandoffReason[0]) ? pstSlot->acHandoffReason
                                                         : "watermark_handoff");
  bIsModeBReason = (0 == strcmp(acReason, "mode_b_watermark")) ? DM_TRUE : DM_FALSE;

  /* W7.5 增补1: 严格在轮末空闲边界优先走 Mode B 45s 静默自写退场（含五岗路由与 QA 纯冷盲），
   * 不再被 pfOnHandoffBoundary 提前截断降级为 Mode C；未挂 pfOnHandoffBoundary 且 reason 为
   * 传统 watermark_handoff 时保留旧 bf_chat_handoff_persist 路径。 */
  if ((DM_TRUE == bIsModeBReason) ||
      ((2u == pstSlot->u8WatermarkZone) && ((NULL != g_stAcpMgr.stHooks.pfOnHandoffBoundary) ||
                                            (0 != strcmp(acReason, "watermark_handoff")))))
  {
    if (DM_TRUE ==
        bf_acp_handoff_try_retire_or_fallback(pstSlot, acReason, BF_ACP_RETIRE_TIMEOUT_MS))
    {
      return;
    }
    if (DM_TRUE == bIsModeBReason)
    {
      /* Mode B 护栏（如 G2<2轮 / G3 / G4）拒绝对齐防震荡，不绕行 pfOnHandoffBoundary */
      pstSlot->bHandoffPendingIdle = DM_FALSE;
      pstSlot->acHandoffReason[0] = '\0';
      return;
    }
  }
  if (NULL != g_stAcpMgr.stHooks.pfOnHandoffBoundary)
  {
    pstSlot->bHandoffInFlight = DM_TRUE;
    pstSlot->bHandoffPendingIdle = DM_FALSE;
    pstSlot->bWatermarkHandoffPending = DM_FALSE;
    bf_acp__handoff_emit_hook(pstSlot, acReason, DM_TRUE);
    pstSlot->bHandoffInFlight = DM_FALSE;
    return;
  }
  if (DM_TRUE == pstSlot->bWatermarkHandoffDone)
  {
    return;
  }
  pstSlot->bWatermarkHandoffDone = DM_TRUE;
  pstSlot->bWatermarkHandoffPending = DM_FALSE;
  pstSlot->bHandoffPendingIdle = DM_FALSE;
  {
    uint64 u64EffTok =
        (pstSlot->u64LastUsedTokens > 0u) ? pstSlot->u64LastUsedTokens : pstSlot->u64CumTokens;
    if (pstSlot->i64ActiveTurnID > 0)
    {
      char acActionId[96];
      const char *pcSess =
          ('\0' != pstSlot->acNativeSessID[0]) ? pstSlot->acNativeSessID : "nosess";
      (void)snprintf(acActionId, sizeof(acActionId), "%.64s:%lld", pcSess,
                     (long long)pstSlot->i64ActiveTurnID);
      (void)bf_chat_handoff_persist_ex(pstSlot->i64BotID, pstSlot->i64ConvID, u64EffTok,
                                       pstSlot->u64LastContextWindow, NULL, acActionId, NULL, NULL);
    }
    else
    {
      (void)bf_chat_handoff_persist(pstSlot->i64BotID, pstSlot->i64ConvID, u64EffTok,
                                    pstSlot->u64LastContextWindow, NULL, NULL, NULL);
    }
  }
  (void)snprintf(
      acMsg, sizeof(acMsg),
      "会话上下文已达临界水位（%u%%），已持久化 handoff_summary，下一轮将平滑切入干净新会话。",
      (unsigned)pstSlot->u32WatermarkPct);
  (void)bf_acp_handoff_ctx_record_slot(pstSlot->i64ConvID, "checkpoint", BF_STATE_RING_T, acMsg,
                                       (int64)pstSlot->u32TurnCount);
  bf_acp__emit_acp_notice(pstSlot->i64ConvID, pstSlot->i64BotID, "info", "ACP_WATERMARK_HANDOFF",
                          acMsg);
  pstSlot->eState = BF_ACP_ST_DRAINING;
  bf_acp__watermark_reset_slot(pstSlot);
  bf_acp__telemetry_on_compaction_done(pstSlot, 0u);
}

void bf_acp__watermark_on_usage(dm_io bf_acp_slot_st *pstSlot, dm_in uint64 u64UsedTokens,
                                dm_in uint64 u64ContextWindow, dm_in uint32 u32Pct)
{
  bf_acp_econ_caps_st stCaps;
  uint32 u32EffPct = u32Pct;
  uint8 u8PrevZone = 0u;
  uint64 u64EffUsed = 0u;
  bool_t bWinKnown = DM_FALSE;
  bool_t bPreSyncHit = DM_FALSE;
  bool_t bLegacyOnly = (NULL == g_stAcpMgr.stHooks.pfOnHandoffBoundary) ? DM_TRUE : DM_FALSE;

  if (NULL == pstSlot)
  {
    return;
  }
  u8PrevZone = pstSlot->u8WatermarkZone;
  if (u64UsedTokens > 0u)
  {
    pstSlot->u64LastUsedTokens = u64UsedTokens;
  }
  if (u64ContextWindow > 0u)
  {
    pstSlot->u64LastContextWindow = u64ContextWindow;
  }
  if ((0u == u32EffPct) && (pstSlot->u64LastContextWindow > 0u) &&
      (pstSlot->u64LastUsedTokens > 0u))
  {
    uint64 u64Calc = (pstSlot->u64LastUsedTokens >= pstSlot->u64LastContextWindow)
                         ? 100u
                         : ((pstSlot->u64LastUsedTokens * 100u) / pstSlot->u64LastContextWindow);
    u32EffPct = (uint32)((u64Calc > 100u) ? 100u : u64Calc);
  }
  pstSlot->u32WatermarkPct = u32EffPct;
  bf_acp__watermark_resolve_caps(pstSlot, pstSlot->u64LastContextWindow, &stCaps);
  u64EffUsed = pstSlot->u64LastUsedTokens;
  bWinKnown = ((pstSlot->u64LastContextWindow > 0u) || (u32EffPct > 0u)) ? DM_TRUE : DM_FALSE;
  bPreSyncHit =
      ((DM_TRUE == bWinKnown) ? (u32EffPct >= BF_ACP_WATERMARK_SYNC_PCT)
                              : ((u64EffUsed > 0u) && (u64EffUsed >= stCaps.u64YellowTokens)))
          ? DM_TRUE
          : DM_FALSE;
  pstSlot->u8WatermarkZone = bf_acp__watermark_calc_zone(pstSlot);
  bf_acp__watermark_sync_zone_db(pstSlot, u8PrevZone);

  /* Turn-1 上下文超黄线 DFX 诊断（仅记录，不强杀交接，60s 限频防刷屏） */
  if ((0u == pstSlot->u32TurnCount) && (u64EffUsed >= stCaps.u64YellowTokens) &&
      (DM_FALSE == pstSlot->bPreCompactSynced) && (DM_FALSE == pstSlot->bWatermarkWarned))
  {
    static bf_dfx_rl_bucket_st s_stTurn1BloatRl;
    bf_dfx_ctx_st stDfx;
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "ACP_TURN1_BLOAT";
    stDfx.i64ConvID = pstSlot->i64ConvID;
    stDfx.i64BotID = pstSlot->i64BotID;
    stDfx.u32SlotID = pstSlot->u32SlotID;
    BF_DFX_WARN_RL(&s_stTurn1BloatRl, 0u, 1u, &stDfx,
                   "used_tokens=%llu context_window=%llu yellow_cap=%llu role=%s",
                   (unsigned long long)u64EffUsed,
                   (unsigned long long)pstSlot->u64LastContextWindow,
                   (unsigned long long)stCaps.u64YellowTokens,
                   (DM_TRUE == pstSlot->bIsManager) ? "director" : "worker");
  }

  /* BF-490 / BF-665 表 A: >=70%（或未知窗口 >=400K）仅触发压前落盘同步提醒，绝不抢跑换班 */
  if ((DM_TRUE == bPreSyncHit) && (DM_FALSE == pstSlot->bPreCompactSynced))
  {
    pstSlot->bPreCompactSynced = DM_TRUE;
    bf_acp__handoff_emit_hook(pstSlot, "pre_compact_sync", DM_FALSE);
  }

  if (DM_TRUE == bLegacyOnly)
  {
    if ((u32EffPct >= BF_ACP_WATERMARK_HANDOFF_PCT) ||
        (pstSlot->u32TurnCount >= BF_ACP_WATERMARK_HANDOFF_TURNS))
    {
      pstSlot->u32WatermarkLevel = 2u;
      pstSlot->bWatermarkHandoffPending = DM_TRUE;
    }
    else if ((u32EffPct >= BF_ACP_WATERMARK_WARN_PCT) ||
             (pstSlot->u32TurnCount >= BF_ACP_WATERMARK_WARN_TURNS))
    {
      pstSlot->u32WatermarkLevel = 1u;
    }
    else if ((u32EffPct + 10u) < BF_ACP_WATERMARK_WARN_PCT)
    {
      u8PrevZone = pstSlot->u8WatermarkZone;
      pstSlot->u32WatermarkLevel = 0u;
      pstSlot->bPreCompactSynced = DM_FALSE;
      pstSlot->u32RedPctStreak = 0u;
      pstSlot->bWatermarkWarned = DM_FALSE;
      pstSlot->bWatermarkHandoffPending = DM_FALSE;
      pstSlot->bWatermarkHandoffDone = DM_FALSE;
      pstSlot->u8WatermarkZone = bf_acp__watermark_calc_zone(pstSlot);
      bf_acp__watermark_sync_zone_db(pstSlot, u8PrevZone);
    }
  }
  else
  {
    bool_t bDaoWarn =
        ((pstSlot->u32CompactCount >= BF_ACP_COMPACT_YELLOW_CNT) ||
         ((DM_TRUE == bWinKnown) && (u32EffPct >= BF_ACP_WATERMARK_RED_PCT)) ||
         ((DM_FALSE == bWinKnown) && (u64EffUsed > 0u) && (u64EffUsed >= stCaps.u64RedTokens)))
            ? DM_TRUE
            : DM_FALSE;
    if (DM_TRUE == bDaoWarn)
    {
      pstSlot->u32WatermarkLevel =
          ((pstSlot->u32CompactCount >= BF_ACP_COMPACT_RED_CNT) || (pstSlot->u32RedPctStreak >= 2u))
              ? 2u
              : 1u;
    }
    else if ((DM_FALSE == bPreSyncHit) && (pstSlot->u32CompactCount < BF_ACP_COMPACT_YELLOW_CNT))
    {
      u8PrevZone = pstSlot->u8WatermarkZone;
      pstSlot->u32WatermarkLevel = 0u;
      pstSlot->bPreCompactSynced = DM_FALSE;
      pstSlot->u32RedPctStreak = 0u;
      pstSlot->bWatermarkWarned = DM_FALSE;
      pstSlot->u8WatermarkZone = bf_acp__watermark_calc_zone(pstSlot);
      bf_acp__watermark_sync_zone_db(pstSlot, u8PrevZone);
    }
  }

  if ((pstSlot->u32WatermarkLevel >= 1u) && (DM_FALSE == pstSlot->bWatermarkWarned))
  {
    char acMsg[240];
    pstSlot->bWatermarkWarned = DM_TRUE;
    (void)snprintf(
        acMsg, sizeof(acMsg),
        "会话上下文已达临界警戒水位（%llu/%llu tokens, %u%%, 累计折叠 %u 次），建议轮末"
        "空闲边界调用 botflow_chat_handoff_trigger(defer_after_turn=true) 或等待自动换班。",
        (unsigned long long)u64EffUsed, (unsigned long long)stCaps.u64HandoffTokens,
        (unsigned)pstSlot->u32WatermarkPct, (unsigned)pstSlot->u32CompactCount);
    bf_acp__emit_acp_notice(pstSlot->i64ConvID, pstSlot->i64BotID, "warn", "ACP_WATERMARK_WARN",
                            acMsg);
  }
}

void bf_acp__watermark_on_compaction_done(dm_io bf_acp_slot_st *pstSlot,
                                          dm_in uint64 u64AfterTokens)
{
  bf_acp_compaction_eval_st stEval;
  uint8 u8PrevZone = 0u;

  if (NULL == pstSlot)
  {
    return;
  }
  bf_acp_adapter_eval_post_compaction(pstSlot->acVendor, pstSlot->u32CompactCount, u64AfterTokens,
                                      &stEval);
  u8PrevZone = pstSlot->u8WatermarkZone;
  pstSlot->u32CompactCount = stEval.u32NextCompactCount;
  pstSlot->u32RedPctStreak = 0u;
  pstSlot->bPreCompactSynced = DM_FALSE;
  pstSlot->bCompactionDoneInTurn = DM_TRUE;
  if (DM_FALSE == stEval.bContextKnown)
  {
    pstSlot->bHasContextThisTurn = DM_FALSE;
  }
  pstSlot->u8WatermarkZone = bf_acp__watermark_calc_zone(pstSlot);
  bf_acp__watermark_sync_zone_db(pstSlot, u8PrevZone);

  if (DM_TRUE == stEval.bShouldShift)
  {
    pstSlot->u32WatermarkLevel = 2u;
    pstSlot->bHandoffPendingIdle = DM_TRUE;
    bf_acp__copy_str(pstSlot->acHandoffReason, sizeof(pstSlot->acHandoffReason), "compact_red");
    bf_acp__handoff_try_idle_boundary(pstSlot);
  }
  else if (pstSlot->u32CompactCount >= BF_ACP_COMPACT_YELLOW_CNT)
  {
    pstSlot->u32WatermarkLevel = 1u;
    bf_acp__handoff_emit_hook(pstSlot, "compact_yellow", DM_FALSE);
  }
}

void bf_acp__watermark_on_turn_done(dm_io bf_acp_slot_st *pstSlot, dm_in uint64 u64InTokens,
                                    dm_in uint64 u64OutTokens)
{
  bf_acp_econ_caps_st stCaps;
  uint8 u8PrevZone = 0u;
  bool_t bWinKnown = DM_FALSE;

  if (NULL == pstSlot)
  {
    return;
  }
  u8PrevZone = pstSlot->u8WatermarkZone;
  pstSlot->u32TurnCount++;
  pstSlot->u64CumTokens += (u64InTokens + u64OutTokens);
  bf_acp_probe_slot_compacts(pstSlot);
  bf_acp__watermark_resolve_caps(pstSlot, pstSlot->u64LastContextWindow, &stCaps);
  bWinKnown = ((pstSlot->u64LastContextWindow > 0u) || (pstSlot->u32WatermarkPct > 0u)) ? DM_TRUE
                                                                                        : DM_FALSE;

  /* 表 2：累计折叠 >= 5 次进入红区，轮末空闲边界自动无缝换班 */
  if (pstSlot->u32CompactCount >= BF_ACP_COMPACT_RED_CNT)
  {
    pstSlot->u32WatermarkLevel = 2u;
    pstSlot->bHandoffPendingIdle = DM_TRUE;
    bf_acp__copy_str(pstSlot->acHandoffReason, sizeof(pstSlot->acHandoffReason), "compact_red");
  }

  /* 表 1：已知窗口仅在 >=92% 连续 2 轮压不动时触发 context_92_2turns；未知窗口仅 >=520K 连 2 轮兜底
   */
  if (DM_TRUE == bWinKnown)
  {
    if (pstSlot->u32WatermarkPct >= BF_ACP_WATERMARK_RED_PCT)
    {
      pstSlot->u32RedPctStreak++;
      if ((pstSlot->u32RedPctStreak >= 2u) && (DM_FALSE == pstSlot->bHandoffPendingIdle))
      {
        pstSlot->u32WatermarkLevel = 2u;
        pstSlot->bHandoffPendingIdle = DM_TRUE;
        bf_acp__copy_str(pstSlot->acHandoffReason, sizeof(pstSlot->acHandoffReason),
                         "context_92_2turns");
      }
    }
    else
    {
      pstSlot->u32RedPctStreak = 0u;
    }
  }
  else
  {
    if ((pstSlot->u64LastUsedTokens > 0u) && (pstSlot->u64LastUsedTokens >= stCaps.u64RedTokens))
    {
      pstSlot->u32RedPctStreak++;
      if ((pstSlot->u32RedPctStreak >= 2u) && (DM_FALSE == pstSlot->bHandoffPendingIdle))
      {
        pstSlot->u32WatermarkLevel = 2u;
        pstSlot->bHandoffPendingIdle = DM_TRUE;
        bf_acp__copy_str(pstSlot->acHandoffReason, sizeof(pstSlot->acHandoffReason),
                         "mode_b_watermark");
      }
    }
    else
    {
      pstSlot->u32RedPctStreak = 0u;
    }
  }
  pstSlot->u8WatermarkZone = bf_acp__watermark_calc_zone(pstSlot);
  bf_acp__watermark_sync_zone_db(pstSlot, u8PrevZone);

  /* BF-1106: 黄区（折叠>=3 或 已知窗口>=80%）轮末空闲边界触发无感换班评估（由 biz
   * 校验零任务/排队/审批） */
  if ((NULL != g_stAcpMgr.stHooks.pfOnHandoffBoundary) &&
      (DM_FALSE == pstSlot->bHandoffPendingIdle) && (1u == pstSlot->u8WatermarkZone) &&
      ((pstSlot->u32CompactCount >= BF_ACP_COMPACT_YELLOW_CNT) ||
       ((DM_TRUE == bWinKnown) && (pstSlot->u32WatermarkPct >= 80u))))
  {
    pstSlot->bHandoffPendingIdle = DM_TRUE;
    bf_acp__copy_str(pstSlot->acHandoffReason, sizeof(pstSlot->acHandoffReason),
                     "yellow_idle_boundary");
  }

  if ((NULL == g_stAcpMgr.stHooks.pfOnHandoffBoundary) &&
      ((pstSlot->u32TurnCount >= BF_ACP_WATERMARK_HANDOFF_TURNS) ||
       (pstSlot->u32WatermarkPct >= BF_ACP_WATERMARK_HANDOFF_PCT)))
  {
    pstSlot->u32WatermarkLevel = 2u;
    pstSlot->bWatermarkHandoffPending = DM_TRUE;
    pstSlot->bHandoffPendingIdle = DM_TRUE;
    if ('\0' == pstSlot->acHandoffReason[0])
    {
      bf_acp__copy_str(pstSlot->acHandoffReason, sizeof(pstSlot->acHandoffReason),
                       "watermark_handoff");
    }
  }
  else if ((NULL == g_stAcpMgr.stHooks.pfOnHandoffBoundary) &&
           (pstSlot->u32TurnCount >= BF_ACP_WATERMARK_WARN_TURNS) &&
           (DM_FALSE == pstSlot->bWatermarkWarned))
  {
    bf_acp__watermark_on_usage(pstSlot, pstSlot->u64LastUsedTokens, pstSlot->u64LastContextWindow,
                               pstSlot->u32WatermarkPct);
  }
  bf_acp__handoff_try_idle_boundary(pstSlot);
}
