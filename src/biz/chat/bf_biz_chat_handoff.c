/**
 ******************************************************************************
 * @file    bf_biz_chat_handoff.c
 * @brief   BF-490 Bot 与 dao 强绑定双表水位无感换班：
 *          - 表 A（>=70% 仅同步不换；>=92% 连 2 轮无法压缩兜底）+ 表 B（压缩 0-2 绿 / 3-4 黄 / >=5
 * 红）；
 *          - 防震荡护栏 G1-G7（空闲边界、最少 2 轮 + 120s 冷却、每小时 <=3 次、同卡点连换 2
 * 次熔断、 单一在途互斥、自写<=2KB/内核兜底、先落盘后切会话）；
 *          - 落库 chat_bot.handoff_summary_text、STATE.md、chat_msg(msg_kind='session_handoff')
 *            并推送 BF_CHAT_TOPIC_MSG / BF_CHAT_TOPIC_TURN_STREAM。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.handoff"

#include "bf_biz_chat_priv.h"
#include "common/bf_common_util.h"

#include <dm.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64 bf_handoff__mode_b_abs_tokens(void)
{
  char acEnv[64];
  if (DM_TRUE == bf_env_get("BF_HANDOFF_MODE_B_TOKENS", acEnv, sizeof(acEnv)))
  {
    unsigned long long ullVal = strtoull(acEnv, NULL, 10);
    if ((ullVal >= BF_CHAT_HANDOFF_MODE_B_MIN_TOKENS) &&
        (ullVal <= BF_CHAT_HANDOFF_MODE_B_MAX_TOKENS))
    {
      return (uint64)ullVal;
    }
  }
  return BF_CHAT_HANDOFF_MODE_B_ABS_TOKENS;
}

#define BF_CHAT_HANDOFF_HOUR_MS 3600000LL

typedef struct bf_handoff_job_ext
{
  bf_chat_handoff_trigger_job_st stBase;
  char acActionId[96];
  bool_t bDedupHit;
} bf_handoff_job_ext_st;

typedef struct bf_handoff_def_ext
{
  bf_handoff_deferred_req_st stBase;
  char acActionId[96];
} bf_handoff_def_ext_st;

int bf_handoff__insert_msg_ex_db(dm_in dm_db_st *pstDb, dm_io bf_chat_handoff_trigger_job_st *pstJ,
                                 dm_in const char *pcActionIdOpt, dm_out bool_t *pbDedupHitOut);

static void bf_handoff__deferred_free(dm_io bf_handoff_deferred_req_st *pstDef)
{
  if (NULL == pstDef)
    return;
  if (NULL != pstDef->pcSelfSummary)
    dm_free_tag(pstDef->pcSelfSummary);
  if (NULL != pstDef->pcMustReadJson)
    dm_free_tag(pstDef->pcMustReadJson);
  dm_free_tag(pstDef);
}

bf_handoff_slot_st g_astHandoffSlots[BF_CHAT_HANDOFF_SLOTS];
static bf_chat_manual_retire_fn g_pfManualRetireHook = NULL;

void bf_chat_handoff_set_manual_retire_hook(dm_in bf_chat_manual_retire_fn pfFn)
{
  g_pfManualRetireHook = pfFn;
}

static const char *bf_handoff__zone_str(dm_in bf_chat_watermark_zone_en eZone)
{
  if (BF_WM_ZONE_RED == eZone)
    return "RED";
  if (BF_WM_ZONE_YELLOW == eZone)
    return "YELLOW";
  return "GREEN";
}

static bf_handoff_slot_st *bf_handoff__slot_find(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                                 dm_in bool_t bAlloc)
{
  uint32 u32I = 0u;
  int iFree = -1;

  for (u32I = 0u; u32I < BF_CHAT_HANDOFF_SLOTS; u32I++)
  {
    bf_handoff_slot_st *pstS = &g_astHandoffSlots[u32I];
    if (pstS->bUsed && (pstS->i64BotID == i64BotID))
    {
      if (i64ConvID > 0)
      {
        pstS->i64ConvID = i64ConvID;
      }
      return pstS;
    }
    if ((!pstS->bUsed) && (iFree < 0))
    {
      iFree = (int)u32I;
    }
  }
  if (!bAlloc)
  {
    return NULL;
  }
  if (iFree < 0)
  {
    iFree = 0;
    bf_handoff__deferred_free(g_astHandoffSlots[0].pstDeferred);
  }
  memset(&g_astHandoffSlots[iFree], 0, sizeof(g_astHandoffSlots[iFree]));
  g_astHandoffSlots[iFree].bUsed = DM_TRUE;
  g_astHandoffSlots[iFree].i64BotID = i64BotID;
  g_astHandoffSlots[iFree].i64ConvID = i64ConvID;
  bf_chat__copy_str(g_astHandoffSlots[iFree].acWatermarkZone,
                    sizeof(g_astHandoffSlots[iFree].acWatermarkZone), "GREEN");
  return &g_astHandoffSlots[iFree];
}

static uint32 bf_handoff__prune_hourly(dm_io bf_handoff_slot_st *pstS, dm_in int64 i64NowMs)
{
  uint32 u32I = 0u;
  uint32 u32Keep = 0u;

  for (u32I = 0u; u32I < pstS->u32HourlyTsCnt; u32I++)
  {
    if ((i64NowMs >= pstS->ai64HourlyTsMs[u32I]) &&
        ((i64NowMs - pstS->ai64HourlyTsMs[u32I]) < BF_CHAT_HANDOFF_HOUR_MS))
    {
      pstS->ai64HourlyTsMs[u32Keep++] = pstS->ai64HourlyTsMs[u32I];
    }
  }
  pstS->u32HourlyTsCnt = u32Keep;
  return u32Keep;
}

static void bf_handoff__record_hourly(dm_io bf_handoff_slot_st *pstS, dm_in int64 i64NowMs)
{
  uint32 u32Cnt = bf_handoff__prune_hourly(pstS, i64NowMs);
  if (u32Cnt >= (uint32)ARRAY_SIZE(pstS->ai64HourlyTsMs))
  {
    memmove(&pstS->ai64HourlyTsMs[0], &pstS->ai64HourlyTsMs[1],
            (ARRAY_SIZE(pstS->ai64HourlyTsMs) - 1u) * sizeof(pstS->ai64HourlyTsMs[0]));
    u32Cnt = (uint32)ARRAY_SIZE(pstS->ai64HourlyTsMs) - 1u;
  }
  pstS->ai64HourlyTsMs[u32Cnt] = i64NowMs;
  pstS->u32HourlyTsCnt = u32Cnt + 1u;
}

static void bf_handoff__norm_blocker_fp(dm_in const char *pcIn, dm_out char *pcOut,
                                        dm_in size_t uCap)
{
  size_t uI = 0u;
  size_t uO = 0u;
  bool_t bPrevSp = DM_FALSE;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  pcOut[0] = '\0';
  if ((NULL == pcIn) || ('\0' == pcIn[0]))
  {
    return;
  }
  for (uI = 0u; ('\0' != pcIn[uI]) && ((uO + 1u) < uCap); uI++)
  {
    char c = pcIn[uI];
    if (('\r' == c) || ('\n' == c) || ('\t' == c))
    {
      c = ' ';
    }
    if (' ' == c)
    {
      if ((0u == uO) || bPrevSp)
      {
        continue;
      }
      bPrevSp = DM_TRUE;
    }
    else
    {
      bPrevSp = DM_FALSE;
    }
    pcOut[uO++] = c;
  }
  while ((uO > 0u) && (' ' == pcOut[uO - 1u]))
  {
    uO--;
  }
  pcOut[uO] = '\0';
}

void bf_chat__handoff_reset_state(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_CHAT_HANDOFF_SLOTS; u32I++)
    bf_handoff__deferred_free(g_astHandoffSlots[u32I].pstDeferred);
  memset(g_astHandoffSlots, 0, sizeof(g_astHandoffSlots));
  bf_chat__wake_replay_reset_mem();
}

/* ======================== 双表水位判定 + G1-G5 护栏评估 ======================== */

static void bf_handoff__emit_guard_notice(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                          dm_in const char *pcLevel, dm_in const char *pcCode,
                                          dm_in const char *pcMsg)
{
  bf_chat_notice_ev_st stNotice;
  memset(&stNotice, 0, sizeof(stNotice));
  stNotice.i64ConvID = i64ConvID;
  stNotice.i64BotID = i64BotID;
  stNotice.pcLevel = pcLevel;
  stNotice.pcCode = pcCode;
  stNotice.pcMessage = pcMsg;
  (void)bf_chat_on_notice(&stNotice);
}

static uint32 bf_handoff__resolve_eff_pct(dm_in const bf_chat_handoff_eval_in_st *pstIn)
{
  uint64 u64Raw = 0ULL;

  if (pstIn->u32ContextPct > 0u)
  {
    return (pstIn->u32ContextPct > 100u) ? 100u : pstIn->u32ContextPct;
  }
  if ((pstIn->u64ContextWindow > 0ULL) && (pstIn->u64UsedTokens > 0ULL))
  {
    u64Raw = (pstIn->u64UsedTokens >= pstIn->u64ContextWindow)
                 ? 100ULL
                 : ((pstIn->u64UsedTokens * 100ULL) / pstIn->u64ContextWindow);
    return (uint32)((u64Raw > 100ULL) ? 100ULL : u64Raw);
  }
  return 0u;
}

static void bf_handoff__eval_guards(dm_io bf_handoff_slot_st *pstS,
                                    dm_in const bf_chat_handoff_eval_in_st *pstIn,
                                    dm_in int64 i64Now, dm_in const char *pcNormFp,
                                    dm_io bf_chat_handoff_eval_out_st *pstOut)
{
  uint32 u32Hourly = bf_handoff__prune_hourly(pstS, i64Now);
  pstOut->u32HourlyCount = u32Hourly;
  pstOut->u32TurnsSinceHandoff = pstS->u32TurnsSinceHandoff;
  pstOut->u32SameBlockerStreak = pstS->u32SameBlockerStreak;

  if ((DM_TRUE == pstS->bHandoffInFlight) || (NULL != pstS->pstDeferred))
  {
    pstOut->eAction = BF_HANDOFF_ACT_BLOCKED_GUARD;
    bf_chat__copy_str(pstOut->acGuardCode, sizeof(pstOut->acGuardCode), "G5");
    return;
  }
  if (!pstIn->bManualTrigger)
  {
    bool_t bSameFpHit = (('\0' != pcNormFp[0]) && (0 == strcmp(pstS->acLastBlockerFp, pcNormFp)) &&
                         (pstS->u32SameBlockerStreak >= BF_CHAT_HANDOFF_SAME_BLOCKER_CAP))
                            ? DM_TRUE
                            : DM_FALSE;
    if ((DM_TRUE == pstS->bCircuitOpen) || (DM_TRUE == bSameFpHit))
    {
      pstS->bCircuitOpen = DM_TRUE;
      pstOut->eAction = BF_HANDOFF_ACT_CIRCUIT_OPEN;
      bf_chat__copy_str(pstOut->acGuardCode, sizeof(pstOut->acGuardCode), "G4");
      bf_handoff__emit_guard_notice(pstIn->i64ConvID, pstIn->i64BotID, "error",
                                    "HANDOFF_SAME_BLOCKER_CIRCUIT_OPEN",
                                    "同一卡点连续换班 2 次仍未突破，已熔断自动换班，请人工介入");
      return;
    }
  }
  if ((!pstIn->bCrashRecovery) &&
      ((DM_FALSE == pstIn->bIsIdleBoundary) || (DM_TRUE == pstIn->bHasPendingApproval) ||
       (DM_TRUE == bf_chat_mailbox_is_launch_reserved(pstIn->i64BotID))))
  {
    pstS->bPendingAfterTurn = DM_TRUE;
    pstOut->eAction = BF_HANDOFF_ACT_BLOCKED_GUARD;
    bf_chat__copy_str(pstOut->acGuardCode, sizeof(pstOut->acGuardCode), "G1");
    return;
  }
  if ((!pstIn->bManualTrigger) && (!pstIn->bCrashRecovery))
  {
    bool_t bLowTurns =
        (pstS->u32TurnsSinceHandoff < BF_CHAT_HANDOFF_MIN_TURNS) ? DM_TRUE : DM_FALSE;
    bool_t bCooling = ((pstS->i64LastHandoffMs > 0) &&
                       ((i64Now - pstS->i64LastHandoffMs) < BF_CHAT_HANDOFF_COOLDOWN_MS))
                          ? DM_TRUE
                          : DM_FALSE;
    if (bLowTurns || bCooling)
    {
      pstOut->eAction = BF_HANDOFF_ACT_BLOCKED_GUARD;
      bf_chat__copy_str(pstOut->acGuardCode, sizeof(pstOut->acGuardCode), "G2");
      return;
    }
    if (u32Hourly >= BF_CHAT_HANDOFF_HOURLY_CAP)
    {
      pstOut->eAction = BF_HANDOFF_ACT_BLOCKED_GUARD;
      bf_chat__copy_str(pstOut->acGuardCode, sizeof(pstOut->acGuardCode), "G3");
      bf_handoff__emit_guard_notice(pstIn->i64ConvID, pstIn->i64BotID, "warn",
                                    "HANDOFF_HOURLY_CAP_REACHED",
                                    "60 分钟内自动换班已达 3 次上限，已熔断自动换班，请人工确认");
      return;
    }
  }
  pstOut->eAction = BF_HANDOFF_ACT_AUTO_HANDOFF;
}

int bf_chat_handoff_evaluate(dm_in const bf_chat_handoff_eval_in_st *pstIn,
                             dm_out bf_chat_handoff_eval_out_st *pstOut)
{
  bf_handoff_slot_st *pstS = NULL;
  int64 i64Now = 0;
  uint32 u32EffPct = 0u;
  bool_t bWindowKnown = DM_FALSE;
  bool_t bUnkFallbackRed = DM_FALSE;
  bool_t bWant = DM_FALSE;
  char acNormFp[128];

  if ((NULL == pstIn) || (NULL == pstOut) || (pstIn->i64BotID <= 0))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  pstS = bf_handoff__slot_find(pstIn->i64BotID, pstIn->i64ConvID, DM_TRUE);
  if (NULL == pstS)
  {
    return DM_ALLOC;
  }
  i64Now = (pstIn->i64NowMs > 0) ? pstIn->i64NowMs : bf_now_utc_ms();
  bWindowKnown =
      ((pstIn->u64ContextWindow > 0ULL) || (pstIn->u32ContextPct > 0u)) ? DM_TRUE : DM_FALSE;
  u32EffPct = bf_handoff__resolve_eff_pct(pstIn);
  pstS->u32LastContextPct = u32EffPct;
  pstS->u32CompactCount = pstIn->u32CompactCount;
  bf_handoff__norm_blocker_fp(pstIn->pcBlockerFpOpt, acNormFp, sizeof(acNormFp));

  /* BF-665: 严格恢复 dao 0.2.1 表 A（>=70% 仅预同步落盘不换；>=92% 连 2 轮压不动兜底；
   * 绝对 token 阈值仅在未上报 context_window 时兜底，绝不覆盖真实大窗与折叠计数） */
  if (DM_TRUE == bWindowKnown)
  {
    if (u32EffPct >= BF_CHAT_HANDOFF_BURST_PCT)
    {
      pstS->u32HighPctStreak++;
      pstOut->eTableAZone = (pstS->u32HighPctStreak >= 2u) ? BF_WM_ZONE_RED : BF_WM_ZONE_YELLOW;
    }
    else if (u32EffPct >= BF_CHAT_HANDOFF_PRE_SYNC_PCT)
    {
      pstS->u32HighPctStreak = 0u;
      pstOut->eTableAZone = BF_WM_ZONE_YELLOW;
    }
    else
    {
      pstS->u32HighPctStreak = 0u;
      pstOut->eTableAZone = BF_WM_ZONE_GREEN;
    }
  }
  else
  {
    uint64 u64UnkBurst = bf_handoff__mode_b_abs_tokens();
    if ((pstIn->u64UsedTokens > 0ULL) && (pstIn->u64UsedTokens >= u64UnkBurst))
    {
      pstS->u32HighPctStreak++;
      bUnkFallbackRed = (pstS->u32HighPctStreak >= 2u) ? DM_TRUE : DM_FALSE;
      pstOut->eTableAZone = (DM_TRUE == bUnkFallbackRed) ? BF_WM_ZONE_RED : BF_WM_ZONE_YELLOW;
    }
    else if ((pstIn->u64UsedTokens > 0ULL) &&
             (pstIn->u64UsedTokens >= BF_CHAT_HANDOFF_FALLBACK_SYNC_TOKENS))
    {
      pstS->u32HighPctStreak = 0u;
      pstOut->eTableAZone = BF_WM_ZONE_YELLOW;
    }
    else
    {
      pstS->u32HighPctStreak = 0u;
      pstOut->eTableAZone = BF_WM_ZONE_GREEN;
    }
  }

  /* 表 B：累计原生压缩次数（0-2 绿绝不换 / 3-4 黄仅边界或手动 / >=5 红空闲边界自动换） */
  if (pstIn->u32CompactCount >= BF_CHAT_HANDOFF_COMPACT_RED)
    pstOut->eTableBZone = BF_WM_ZONE_RED;
  else if (pstIn->u32CompactCount >= BF_CHAT_HANDOFF_COMPACT_YELLOW)
    pstOut->eTableBZone = BF_WM_ZONE_YELLOW;
  else
    pstOut->eTableBZone = BF_WM_ZONE_GREEN;

  pstOut->eOverallZone =
      (pstOut->eTableAZone > pstOut->eTableBZone) ? pstOut->eTableAZone : pstOut->eTableBZone;
  bf_chat__copy_str(pstS->acWatermarkZone, sizeof(pstS->acWatermarkZone),
                    bf_handoff__zone_str(pstOut->eOverallZone));
  pstOut->u32HighPctStreak = pstS->u32HighPctStreak;
  pstOut->u32TurnsSinceHandoff = pstS->u32TurnsSinceHandoff;
  pstOut->u32HourlyCount = bf_handoff__prune_hourly(pstS, i64Now);
  pstOut->u32SameBlockerStreak = pstS->u32SameBlockerStreak;

  if (DM_TRUE == pstIn->bManualTrigger)
  {
    bWant = DM_TRUE;
    bf_chat__copy_str(pstOut->acReason, sizeof(pstOut->acReason), "manual");
  }
  else if (DM_TRUE == pstIn->bCrashRecovery)
  {
    bWant = DM_TRUE;
    bf_chat__copy_str(pstOut->acReason, sizeof(pstOut->acReason), "crash_recovery");
  }
  else if (BF_WM_ZONE_RED == pstOut->eTableBZone)
  {
    bWant = DM_TRUE;
    bf_chat__copy_str(pstOut->acReason, sizeof(pstOut->acReason), "compact_red");
  }
  else if ((DM_TRUE == bWindowKnown) && (pstS->u32HighPctStreak >= 2u))
  {
    bWant = DM_TRUE;
    bf_chat__copy_str(pstOut->acReason, sizeof(pstOut->acReason), "context_92_2turns");
  }
  else if ((DM_FALSE == bWindowKnown) && (DM_TRUE == bUnkFallbackRed))
  {
    bWant = DM_TRUE;
    bf_chat__copy_str(pstOut->acReason, sizeof(pstOut->acReason), "mode_b_watermark");
  }
  else if ((BF_WM_ZONE_YELLOW == pstOut->eTableBZone) && (DM_TRUE == pstIn->bTaskBoundary))
  {
    bWant = DM_TRUE;
    bf_chat__copy_str(pstOut->acReason, sizeof(pstOut->acReason), "compact_yellow_boundary");
  }
  else if ((DM_TRUE == bWindowKnown) && (u32EffPct >= 80u) && (DM_TRUE == pstIn->bTaskBoundary) &&
           (DM_TRUE == pstIn->bIsIdleBoundary))
  {
    bWant = DM_TRUE;
    bf_chat__copy_str(pstOut->acReason, sizeof(pstOut->acReason), "context_80_yellow_boundary");
  }

  if (DM_FALSE == bWant)
  {
    if (BF_WM_ZONE_YELLOW == pstOut->eTableAZone)
    {
      pstOut->eAction = BF_HANDOFF_ACT_PRE_COMPACT_SYNC_ADVISED;
      bf_chat__copy_str(pstOut->acReason, sizeof(pstOut->acReason), "pre_compact_sync_advised");
    }
    else if (BF_WM_ZONE_YELLOW == pstOut->eTableBZone)
    {
      pstOut->eAction = BF_HANDOFF_ACT_YELLOW_BOUNDARY_ONLY;
      bf_chat__copy_str(pstOut->acReason, sizeof(pstOut->acReason), "compact_yellow_wait_boundary");
    }
    else
    {
      pstOut->eAction = BF_HANDOFF_ACT_NONE;
      bf_chat__copy_str(pstOut->acReason, sizeof(pstOut->acReason), "green");
    }
    return DM_OK;
  }
  bf_handoff__eval_guards(pstS, pstIn, i64Now, acNormFp, pstOut);
  return DM_OK;
}

/* ======================== 运行态联结钩子（usage / compaction / turn_finish）
 * ======================== */

void bf_chat__handoff_on_usage_pct(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in uint32 u32Pct)
{
  bf_handoff_slot_st *pstS = NULL;

  if ((i64BotID <= 0) || (NULL == (pstS = bf_handoff__slot_find(i64BotID, i64ConvID, DM_TRUE))))
    return;
  pstS->u32LastContextPct = u32Pct;
  if ((u32Pct >= BF_CHAT_HANDOFF_PRE_SYNC_PCT) && (DM_FALSE == pstS->bPreSyncEmitted))
  {
    char acJson[256];
    pstS->bPreSyncEmitted = DM_TRUE;
    (void)snprintf(acJson, sizeof(acJson),
                   "{\"event\":\"PRE_COMPACT_SYNC_ADVISED\",\"bot_id\":%lld,\"conv_id\":%lld,"
                   "\"context_pct\":%u,\"compact_count\":%u,\"watermark_zone\":\"YELLOW\"}",
                   (long long)i64BotID, (long long)i64ConvID, u32Pct, pstS->u32CompactCount);
    bf_chat__emit_push(BF_CHAT_TOPIC_BOT, "PRE_COMPACT_SYNC_ADVISED", acJson);
  }
  else if (u32Pct < 60u)
    pstS->bPreSyncEmitted = DM_FALSE;
}

void bf_chat__handoff_on_compaction_done_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                            dm_in int64 i64ConvID, dm_in int64 i64NowMs,
                                            dm_out uint32 *pu32CompactCntOut)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cnt = 1u;
  const char *pcZone = "GREEN";

  if (NULL != pu32CompactCntOut)
  {
    *pu32CompactCntOut = 0u;
  }
  (void)i64ConvID;
  if ((NULL == pstDb) || (i64BotID <= 0))
  {
    return;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT compact_count FROM chat_session_ref "
                          "WHERE bot_id=?1 ORDER BY updated_ms DESC LIMIT 1;",
                          &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64BotID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      int iPrev = dm_db_col_int(pstStmt, 0);
      u32Cnt = (iPrev >= 0) ? ((uint32)iPrev + 1u) : 1u;
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (u32Cnt >= BF_CHAT_HANDOFF_COMPACT_RED)
  {
    pcZone = "RED";
  }
  else if (u32Cnt >= BF_CHAT_HANDOFF_COMPACT_YELLOW)
  {
    pcZone = "YELLOW";
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "UPDATE chat_session_ref SET compact_count=?1, watermark_zone=?2, "
                          "last_compact_ms=?3, updated_ms=?3 WHERE bot_id=?4;",
                          &pstStmt))
  {
    (void)dm_db_bind_int(pstStmt, 1, (int)u32Cnt);
    (void)dm_db_bind_text(pstStmt, 2, pcZone, -1);
    (void)dm_db_bind_int64(pstStmt, 3, i64NowMs);
    (void)dm_db_bind_int64(pstStmt, 4, i64BotID);
    (void)dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  if (NULL != pu32CompactCntOut)
  {
    *pu32CompactCntOut = u32Cnt;
  }
}

void bf_chat__handoff_on_compaction_done_mem(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                             dm_in uint32 u32CompactCnt, dm_in int64 i64NowMs)
{
  bf_handoff_slot_st *pstS = NULL;

  if (i64BotID <= 0)
  {
    return;
  }
  pstS = bf_handoff__slot_find(i64BotID, i64ConvID, DM_TRUE);
  if (NULL == pstS)
  {
    return;
  }
  pstS->u32CompactCount =
      (u32CompactCnt > pstS->u32CompactCount) ? u32CompactCnt : (pstS->u32CompactCount + 1u);
  pstS->i64LastCompactMs = i64NowMs;
  pstS->u32HighPctStreak = 0u;
  pstS->bPreSyncEmitted = DM_FALSE;
  if (pstS->u32CompactCount >= BF_CHAT_HANDOFF_COMPACT_RED)
  {
    bf_chat__copy_str(pstS->acWatermarkZone, sizeof(pstS->acWatermarkZone), "RED");
  }
  else if (pstS->u32CompactCount >= BF_CHAT_HANDOFF_COMPACT_YELLOW)
  {
    bf_chat__copy_str(pstS->acWatermarkZone, sizeof(pstS->acWatermarkZone), "YELLOW");
  }
  else
  {
    bf_chat__copy_str(pstS->acWatermarkZone, sizeof(pstS->acWatermarkZone), "GREEN");
  }
}

void bf_chat__handoff_on_turn_finished(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                       dm_in uint64 u64UsedTokens, dm_in uint64 u64ContextWindow)
{
  bf_handoff_slot_st *pstS = NULL;

  if ((i64BotID <= 0) || (NULL == (pstS = bf_handoff__slot_find(i64BotID, i64ConvID, DM_TRUE))))
    return;
  pstS->u32TurnsSinceHandoff++;
  if (u64ContextWindow > 0ULL)
  {
    uint64 u64Raw = (u64UsedTokens * 100ULL) / u64ContextWindow;
    pstS->u32LastContextPct = (u64Raw > 100ULL) ? 100u : (uint32)u64Raw;
  }
  if ((NULL != pstS->pstDeferred) || (DM_TRUE == pstS->bPendingAfterTurn))
    (void)bf_chat_handoff_on_turn_idle(i64BotID, i64ConvID);
}

/* ======================== 5930 chat.handoff.status 异步查询 ======================== */

typedef struct handoff_status_job
{
  int64 i64BotID;
  int64 i64ConvID;
  bf_chat_handoff_status_st stOut;
  bf_chat_handoff_status_cb pfDone;
  void *pvUser;
} handoff_status_job_st;

static int bf_handoff__status_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  handoff_status_job_st *pstJ = (handoff_status_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;

  if ((pstJ->i64BotID <= 0) && (pstJ->i64ConvID > 0))
  {
    (void)bf_chat__db_find_dm_member(pstDb, pstJ->i64ConvID, &pstJ->i64BotID);
    pstJ->stOut.i64BotID = pstJ->i64BotID;
  }
  if (pstJ->i64BotID > 0)
  {
    if (DM_OK == dm_db_prep(pstDb,
                            "SELECT native_sess_id, compact_count, watermark_zone, "
                            "       last_handoff_ms, last_compact_ms, handoff_count "
                            "FROM chat_session_ref WHERE bot_id=?1 "
                            "ORDER BY updated_ms DESC LIMIT 1;",
                            &pstStmt))
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        bf_chat__copy_str(pstJ->stOut.acOldSessID, sizeof(pstJ->stOut.acOldSessID),
                          dm_db_col_text(pstStmt, 0));
        pstJ->stOut.u32CompactCount = (uint32)dm_db_col_int(pstStmt, 1);
        bf_chat__copy_str(pstJ->stOut.acWatermarkZone, sizeof(pstJ->stOut.acWatermarkZone),
                          dm_db_col_text(pstStmt, 2));
        pstJ->stOut.i64LastHandoffMs = dm_db_col_int64(pstStmt, 3);
        pstJ->stOut.i64LastCompactMs = dm_db_col_int64(pstStmt, 4);
        pstJ->stOut.u32HandoffCount = (uint32)dm_db_col_int(pstStmt, 5);
      }
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
    bf_chat__redline_fill_status_db(pstDb, pstJ->i64BotID, pstJ->i64ConvID, &pstJ->stOut.stRedline);
  }
  if (pstJ->i64BotID > 0)
  {
    if (DM_OK == dm_db_prep(pstDb,
                            "SELECT handoff_summary_text, handoff_updated_ms FROM chat_bot "
                            "WHERE id=?1;",
                            &pstStmt))
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        const char *pcTxt = dm_db_col_text(pstStmt, 0);
        int64 i64Upd = dm_db_col_int64(pstStmt, 1);
        if ((NULL != pcTxt) && ('\0' != pcTxt[0]))
        {
          bf_chat__copy_str(pstJ->stOut.acSummary, sizeof(pstJ->stOut.acSummary), pcTxt);
        }
        if ((0 == pstJ->stOut.i64LastHandoffMs) && (i64Upd > 0))
        {
          pstJ->stOut.i64LastHandoffMs = i64Upd;
        }
      }
      dm_db_finalize(pstStmt);
    }
  }
  return DM_OK;
}

static void bf_handoff__status_done(dm_in int iRc, dm_io void *pvUser)
{
  handoff_status_job_st *pstJ = (handoff_status_job_st *)pvUser;
  if (DM_OK == iRc)
  {
    bf_handoff_slot_st *pstS = bf_handoff__slot_find(pstJ->i64BotID, pstJ->i64ConvID, DM_FALSE);
    if (NULL != pstS)
    {
      if (pstS->u32CompactCount > pstJ->stOut.u32CompactCount)
      {
        pstJ->stOut.u32CompactCount = pstS->u32CompactCount;
      }
      if (pstS->u32HandoffCount > pstJ->stOut.u32HandoffCount)
      {
        pstJ->stOut.u32HandoffCount = pstS->u32HandoffCount;
      }
      if (pstS->i64LastHandoffMs > pstJ->stOut.i64LastHandoffMs)
      {
        pstJ->stOut.i64LastHandoffMs = pstS->i64LastHandoffMs;
      }
      if ('\0' != pstS->acWatermarkZone[0])
      {
        bf_chat__copy_str(pstJ->stOut.acWatermarkZone, sizeof(pstJ->stOut.acWatermarkZone),
                          pstS->acWatermarkZone);
      }
      pstJ->stOut.u32LastContextPct = pstS->u32LastContextPct;
      pstJ->stOut.u32HighPctStreak = pstS->u32HighPctStreak;
      pstJ->stOut.u32TurnsSinceHandoff = pstS->u32TurnsSinceHandoff;
      pstJ->stOut.u32HourlyCount = bf_handoff__prune_hourly(pstS, bf_now_utc_ms());
      pstJ->stOut.u32SameBlockerStreak = pstS->u32SameBlockerStreak;
      pstJ->stOut.bCircuitOpen = pstS->bCircuitOpen;
      pstJ->stOut.bPendingAfterTurn = pstS->bPendingAfterTurn;
      if (('\0' == pstJ->stOut.acSummary[0]) && ('\0' != pstS->acLastSummary[0]))
      {
        bf_chat__copy_str(pstJ->stOut.acSummary, sizeof(pstJ->stOut.acSummary),
                          pstS->acLastSummary);
      }
    }
    if ('\0' == pstJ->stOut.acWatermarkZone[0])
    {
      bf_chat__copy_str(pstJ->stOut.acWatermarkZone, sizeof(pstJ->stOut.acWatermarkZone), "GREEN");
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_handoff_status_get(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                               dm_in bf_chat_handoff_status_cb pfDone, dm_io void *pvUser)
{
  handoff_status_job_st *pstJ = NULL;
  int iRc = DM_OK;

  pstJ = (handoff_status_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64BotID = i64BotID;
  pstJ->i64ConvID = i64ConvID;
  pstJ->stOut.i64BotID = i64BotID;
  pstJ->stOut.i64ConvID = i64ConvID;
  bf_chat__copy_str(pstJ->stOut.acWatermarkZone, sizeof(pstJ->stOut.acWatermarkZone), "GREEN");
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_handoff__status_db_job, bf_handoff__status_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== 双层交接单拼装 + 原子落盘切会话（5931） ======================== */

static void bf_handoff__resolve_summary_db(dm_in dm_db_st *pstDb,
                                           dm_io bf_chat_handoff_trigger_job_st *pstJ)
{
  /* W7.5 QA 纯冷盲交接：跳过历史摘要写入与前导注入；常规岗位走 Mode A/B 自写或 Mode C 内核兜底
   */
  if (DM_TRUE == pstJ->bSkipSummary)
  {
    pstJ->stOut.acSummary[0] = '\0';
    if (BF_CHAT_HANDOFF_MODE_CLEAN == pstJ->eMode)
    {
      bf_chat__copy_str(pstJ->stOut.acMode, sizeof(pstJ->stOut.acMode), "clean");
    }
    else if ('\0' == pstJ->stOut.acMode[0])
    {
      bf_chat__copy_str(pstJ->stOut.acMode, sizeof(pstJ->stOut.acMode), "cold_blind");
    }
    return;
  }
  if ((!pstJ->bForceFallback) && (NULL != pstJ->pcSelfSummary) && ('\0' != pstJ->pcSelfSummary[0]))
  {
    size_t uSafe = bf_handoff__safe_trim_boundary(pstJ->pcSelfSummary, strlen(pstJ->pcSelfSummary),
                                                  BF_CHAT_HANDOFF_SUMMARY_MAX);
    memcpy(pstJ->stOut.acSummary, pstJ->pcSelfSummary, uSafe);
    pstJ->stOut.acSummary[uSafe] = '\0';
    if ('\0' == pstJ->stOut.acMode[0])
    {
      bf_chat__copy_str(pstJ->stOut.acMode, sizeof(pstJ->stOut.acMode),
                        pstJ->bManual ? "manual" : "self_write");
    }
    return;
  }
  if ((!pstJ->bForceFallback) && ('\0' != pstJ->acHandoffFile[0]))
  {
    char *pcFile = NULL;
    size_t uFLen = 0u;
    if ((DM_OK == dm_fs_read_file(pstJ->acHandoffFile, 64u * 1024u, &pcFile, &uFLen)) &&
        (NULL != pcFile) && (uFLen > 0u))
    {
      size_t uSafe = bf_handoff__safe_trim_boundary(pcFile, uFLen, BF_CHAT_HANDOFF_SUMMARY_MAX);
      memcpy(pstJ->stOut.acSummary, pcFile, uSafe);
      pstJ->stOut.acSummary[uSafe] = '\0';
      dm_free(pcFile);
      if ('\0' == pstJ->stOut.acMode[0])
      {
        bf_chat__copy_str(pstJ->stOut.acMode, sizeof(pstJ->stOut.acMode), "self_write");
      }
      return;
    }
    if (NULL != pcFile)
    {
      dm_free(pcFile);
    }
  }
  bf_handoff__build_fallback_db(pstDb, pstJ);
  bf_chat__copy_str(pstJ->stOut.acMode, sizeof(pstJ->stOut.acMode), "kernel_fallback");
}

static int bf_handoff__trigger_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_handoff_job_ext_st *pstExt = (bf_handoff_job_ext_st *)pvUser;
  bf_chat_handoff_trigger_job_st *pstJ = &pstExt->stBase;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  pstJ->i64NowMs = bf_now_utc_ms();
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT native_sess_id, compact_count, handoff_count "
                          "FROM chat_session_ref WHERE bot_id=?1 "
                          "ORDER BY updated_ms DESC LIMIT 1;",
                          &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      if ('\0' == pstJ->stOut.acOldSess[0])
      {
        bf_chat__copy_str(pstJ->stOut.acOldSess, sizeof(pstJ->stOut.acOldSess),
                          dm_db_col_text(pstStmt, 0));
      }
      if ((uint32)dm_db_col_int(pstStmt, 1) > pstJ->u32CompactCount)
      {
        pstJ->u32CompactCount = (uint32)dm_db_col_int(pstStmt, 1);
      }
      pstJ->stOut.u32HandoffSeq = (uint32)dm_db_col_int(pstStmt, 2) + 1u;
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (0u == pstJ->stOut.u32HandoffSeq)
  {
    pstJ->stOut.u32HandoffSeq = 1u;
  }

  if (DM_FALSE == pstJ->bClearRedlines)
  {
    char *pcPrevMeta = NULL;
    if (DM_OK ==
        bf_chat__redline_load_meta_json_db(pstDb, pstJ->i64BotID, pstJ->i64ConvID, &pcPrevMeta))
    {
      bf_handoff__inherit_prev_meta_db(pstDb, pcPrevMeta, pstJ);
      if (NULL != pcPrevMeta)
        dm_free_tag(pcPrevMeta);
    }
  }
  bf_handoff__resolve_summary_db(pstDb, pstJ);

  if (DM_TRUE == pstJ->bClearRedlines)
  {
    pstJ->acStateFile[0] = '\0';
    pstJ->acHandoffFile[0] = '\0';
    pstJ->acWorkDir[0] = '\0';
    if (NULL != pstJ->pcMustReadJson)
    {
      dm_free_tag(pstJ->pcMustReadJson);
      pstJ->pcMustReadJson = NULL;
    }
  }
  iRc = bf_handoff__build_meta_json(pstJ);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = bf_handoff__build_card_json(pstJ);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  /* 1. 幂等插入 session_handoff 锚点消息（命中 dedup 则 0 重复写入/0 重置） */
  if ('\0' != pstExt->acActionId[0])
    iRc = bf_handoff__insert_msg_ex_db(pstDb, pstJ, pstExt->acActionId, &pstExt->bDedupHit);
  else
    iRc = bf_handoff__insert_msg_db(pstDb, pstJ);
  /* 2. 落库 chat_bot.handoff_summary_text（冷盲交接清空旧摘要） */
  if ((DM_OK == iRc) && (DM_FALSE == pstExt->bDedupHit))
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_bot SET handoff_summary_text=?1, handoff_updated_ms=?2, "
                     "updated_ms=?2 WHERE id=?3;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->stOut.acSummary, -1);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64NowMs);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64BotID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }
  /* 3. G7：交接单已落库后按 bot_id 软重置 chat_session_ref（永不物理 DELETE） */
  if ((DM_OK == iRc) && (DM_FALSE == pstExt->bDedupHit))
  {
    bf_chat_soft_reset_in_st stSr;
    memset(&stSr, 0, sizeof(stSr));
    stSr.i64BotID = pstJ->i64BotID;
    stSr.i64ConvID = pstJ->i64ConvID;
    stSr.pcNewSessOpt = pstJ->stOut.acNewSess;
    stSr.bPendingInject =
        ((DM_TRUE == pstJ->bSkipSummary) || (BF_CHAT_HANDOFF_MODE_CLEAN == pstJ->eMode)) ? DM_FALSE
                                                                                         : DM_TRUE;
    stSr.bClearRedlines = pstJ->bClearRedlines;
    stSr.pcSummaryOpt = pstJ->stOut.acSummary;
    stSr.pcMetaJsonOpt = pstJ->pcMetaJson;
    stSr.u32HandoffSeqOpt = pstJ->stOut.u32HandoffSeq;
    stSr.i64NowMs = pstJ->i64NowMs;
    iRc = bf_chat__session_soft_reset_db(pstDb, &stSr);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

static void bf_handoff__clear_compact_mem(dm_in int64 i64BotID, dm_in int64 i64ConvID)
{
  bf_chat_compact_slot_st *pstC = bf_chat__compact_slot_find(i64BotID, i64ConvID, DM_FALSE);
  if (NULL != pstC)
  {
    pstC->bPreCompactFired = DM_FALSE;
    pstC->bPreambleIsHandoff = DM_FALSE;
    if (NULL != pstC->pcPreamble)
    {
      dm_free_tag(pstC->pcPreamble);
      pstC->pcPreamble = NULL;
      pstC->uPreambleLen = 0u;
    }
    if (NULL != pstC->pcLastSummary)
    {
      dm_free_tag(pstC->pcLastSummary);
      pstC->pcLastSummary = NULL;
    }
  }
  if (NULL != g_stBfChatMgr.pfPreambleInvalidate)
  {
    g_stBfChatMgr.pfPreambleInvalidate(i64BotID, i64ConvID, g_stBfChatMgr.pvPreambleInvalidateUser);
  }
}

static void bf_handoff__trigger_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_handoff_job_ext_st *pstExt = (bf_handoff_job_ext_st *)pvUser;
  bf_chat_handoff_trigger_job_st *pstJ = &pstExt->stBase;
  bf_handoff_slot_st *pstS = bf_handoff__slot_find(pstJ->i64BotID, pstJ->i64ConvID, DM_TRUE);

  if (NULL != pstS)
  {
    pstS->bHandoffInFlight = DM_FALSE;
    if ((DM_OK == iRc) && (DM_FALSE == pstExt->bDedupHit))
    {
      pstS->u32CompactCount = 0u;
      pstS->u32TurnsSinceHandoff = 0u;
      pstS->u32HighPctStreak = 0u;
      pstS->bPendingAfterTurn = DM_FALSE;
      pstS->bPreSyncEmitted = DM_FALSE;
      pstS->i64LastHandoffMs = pstJ->i64NowMs;
      pstS->u32HandoffCount++;
      bf_handoff__record_hourly(pstS, pstJ->i64NowMs);
      bf_chat__copy_str(pstS->acWatermarkZone, sizeof(pstS->acWatermarkZone), "GREEN");
      bf_chat__copy_str(pstS->acLastSummary, sizeof(pstS->acLastSummary), pstJ->stOut.acSummary);
      if ('\0' != pstJ->acBlockerFp[0])
      {
        if (0 == strcmp(pstS->acLastBlockerFp, pstJ->acBlockerFp))
        {
          pstS->u32SameBlockerStreak++;
        }
        else
        {
          bf_chat__copy_str(pstS->acLastBlockerFp, sizeof(pstS->acLastBlockerFp),
                            pstJ->acBlockerFp);
          pstS->u32SameBlockerStreak = 1u;
        }
        if (pstS->u32SameBlockerStreak >= BF_CHAT_HANDOFF_SAME_BLOCKER_CAP)
        {
          pstS->bCircuitOpen = DM_TRUE;
        }
      }
      else
      {
        pstS->acLastBlockerFp[0] = '\0';
        pstS->u32SameBlockerStreak = 0u;
        pstS->bCircuitOpen = DM_FALSE;
      }
    }
  }
  if ((DM_OK == iRc) && (DM_TRUE == pstExt->bDedupHit))
  {
    pstJ->stOut.bOk = DM_TRUE;
  }
  else if (DM_OK == iRc)
  {
    pstJ->stOut.bOk = DM_TRUE;
    if (DM_TRUE == pstJ->bClearRedlines)
    {
      bf_chat__redline_clear_mem(pstJ->i64BotID, pstJ->i64ConvID);
    }
    else if (DM_TRUE == pstJ->bSkipSummary)
    {
      bf_handoff__clear_compact_mem(pstJ->i64BotID, pstJ->i64ConvID);
    }
    else
    {
      bf_chat__compact_store_handoff_preamble(pstJ->i64BotID, pstJ->i64ConvID,
                                              pstJ->stOut.acSummary, pstJ->pcMetaJson);
    }
    if ((DM_TRUE == pstJ->bForceCancel) && (NULL != g_stBfChatMgr.stHooks.pfOnSessionReset))
    {
      g_stBfChatMgr.stHooks.pfOnSessionReset(pstJ->i64BotID, pstJ->i64ConvID, 0ULL,
                                             g_stBfChatMgr.stHooks.pvUser);
    }
    else if (NULL != g_stBfChatMgr.stHooks.pfOnHandoffReset)
    {
      g_stBfChatMgr.stHooks.pfOnHandoffReset(pstJ->i64BotID, pstJ->i64ConvID,
                                             g_stBfChatMgr.stHooks.pvUser);
    }
    else if (NULL != g_stBfChatMgr.stHooks.pfOnSessionReset)
    {
      g_stBfChatMgr.stHooks.pfOnSessionReset(pstJ->i64BotID, pstJ->i64ConvID, 0ULL,
                                             g_stBfChatMgr.stHooks.pvUser);
    }
    bf_handoff__emit_push(pstJ);
    {
      bool_t bCircuitOpen =
          ((NULL != pstS) && (DM_TRUE == pstS->bCircuitOpen)) ? DM_TRUE : DM_FALSE;
      const char *pcTrig = ((DM_FALSE == pstJ->bForceCancel) && (DM_FALSE == pstJ->bSkipSummary) &&
                            (DM_FALSE == pstJ->bClearRedlines) && (DM_FALSE == bCircuitOpen) &&
                            (BF_CHAT_HANDOFF_MODE_CLEAN != pstJ->eMode))
                               ? "handoff_done_resume"
                               : "handoff_done";
      bf_chat__retire_exit_drain(pstJ->i64ConvID, pstJ->i64BotID, pcTrig);
    }
  }
  else
  {
    bf_chat__retire_exit_drain(pstJ->i64ConvID, pstJ->i64BotID, "handoff_done");
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  }
  if (NULL != pstJ->pcSelfSummary)
    dm_free_tag(pstJ->pcSelfSummary);
  if (NULL != pstJ->pcMustReadJson)
    dm_free_tag(pstJ->pcMustReadJson);
  if (NULL != pstJ->pcMetaJson)
    dm_free_tag(pstJ->pcMetaJson);
  if (NULL != pstJ->pcCardJson)
    dm_free_tag(pstJ->pcCardJson);
  dm_free_tag(pstJ);
}

static int bf_handoff__arm_deferred(dm_io bf_handoff_slot_st *pstS,
                                    dm_in const bf_chat_handoff_trigger_in_st *pstIn,
                                    dm_in bf_chat_handoff_trigger_cb pfDone, dm_io void *pvUser)
{
  bf_handoff_def_ext_st *pstDefExt =
      (bf_handoff_def_ext_st *)dm_calloc_tag(1u, sizeof(*pstDefExt), DM_MEM_TAG_SCENARIO);
  bf_handoff_deferred_req_st *pstDef = (NULL != pstDefExt) ? &pstDefExt->stBase : NULL;
  bf_chat_handoff_trigger_out_st stOut;

  if (NULL == pstDef)
    return DM_ALLOC;
  if ((NULL != pstIn->pcActionIdOpt) && ('\0' != pstIn->pcActionIdOpt[0]))
    bf_chat__copy_str(pstDefExt->acActionId, sizeof(pstDefExt->acActionId), pstIn->pcActionIdOpt);
  pstDef->i64BotID = pstIn->i64BotID;
  pstDef->i64ConvID = pstIn->i64ConvID;
  pstDef->u64BeforeTokens = pstIn->u64BeforeTokens;
  pstDef->u64ContextWindow = pstIn->u64ContextWindow;
  pstDef->bManual = pstIn->bManual;
  pstDef->bForceFallback = pstIn->bForceFallback;
  pstDef->bSkipSummary = pstIn->bSkipSummary;
  pstDef->eMode = pstIn->eMode;
  pstDef->bClearRedlines = pstIn->bClearRedlines;
  bf_chat__copy_str(pstDef->acReason, sizeof(pstDef->acReason),
                    ((NULL != pstIn->pcReasonOpt) && ('\0' != pstIn->pcReasonOpt[0]))
                        ? pstIn->pcReasonOpt
                        : "ai_self_handoff");
  bf_chat__copy_str(pstDef->acMode, sizeof(pstDef->acMode), pstIn->pcModeOpt);
  bf_chat__copy_str(pstDef->acOldSess, sizeof(pstDef->acOldSess), pstIn->pcOldSessOpt);
  bf_chat__copy_str(pstDef->acNewSess, sizeof(pstDef->acNewSess), pstIn->pcNewSessOpt);
  bf_chat__copy_str(pstDef->acBlockerFp, sizeof(pstDef->acBlockerFp), pstIn->pcBlockerFpOpt);
  bf_chat__copy_str(pstDef->acHandoffFile, sizeof(pstDef->acHandoffFile), pstIn->pcHandoffFileOpt);
  bf_chat__copy_str(pstDef->acStateFile, sizeof(pstDef->acStateFile), pstIn->pcStateFileOpt);
  if ((NULL != pstIn->pcSelfSummaryOpt) && ('\0' != pstIn->pcSelfSummaryOpt[0]))
    pstDef->pcSelfSummary = bf_chat__strdup(pstIn->pcSelfSummaryOpt);
  if ((NULL != pstIn->pcMustReadJsonOpt) && ('\0' != pstIn->pcMustReadJsonOpt[0]))
    pstDef->pcMustReadJson = bf_chat__strdup(pstIn->pcMustReadJsonOpt);
  bf_handoff__deferred_free(pstS->pstDeferred);
  pstS->pstDeferred = pstDef;
  pstS->bPendingAfterTurn = DM_TRUE;

  memset(&stOut, 0, sizeof(stOut));
  stOut.bOk = DM_TRUE;
  stOut.bDeferred = DM_TRUE;
  bf_chat__copy_str(stOut.acMode, sizeof(stOut.acMode), "deferred");
  bf_chat__copy_str(stOut.acReason, sizeof(stOut.acReason), pstDef->acReason);
  if (NULL != pfDone)
    pfDone(DM_OK, &stOut, pvUser);
  return DM_OK;
}

static bool_t bf_handoff__should_try_manual_retire(dm_in const bf_chat_handoff_trigger_in_st *pstIn,
                                                   dm_in bf_chat_handoff_mode_en eEffMode,
                                                   dm_in bool_t bEffSkip, dm_in bool_t bWasBusy)
{
  if ((NULL == g_pfManualRetireHook) || (DM_TRUE != pstIn->bManual) ||
      (BF_CHAT_HANDOFF_MODE_HANDOFF != eEffMode) || (DM_TRUE == bEffSkip) ||
      (DM_TRUE == pstIn->bForceFallback) || (DM_TRUE == bWasBusy))
  {
    return DM_FALSE;
  }
  if ((NULL != pstIn->pcSelfSummaryOpt) && ('\0' != pstIn->pcSelfSummaryOpt[0]))
  {
    return DM_FALSE;
  }
  if ((NULL != pstIn->pcHandoffFileOpt) && ('\0' != pstIn->pcHandoffFileOpt[0]))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

static void bf_handoff__cancel_busy_turn(dm_in int64 i64BotID)
{
  if (NULL != g_stBfChatMgr.stHooks.pfOnWorkerForceCancelTurn)
  {
    (void)g_stBfChatMgr.stHooks.pfOnWorkerForceCancelTurn(i64BotID, g_stBfChatMgr.stHooks.pvUser);
  }
  bf_chat__cache_set_active_turn(i64BotID, 0, 0);
  (void)bf_chat_turn_cancel(0, i64BotID, NULL, NULL);
}

static int bf_handoff__retire_fail(dm_in int64 i64ConvID, dm_in int64 i64BotID, dm_in int iRc)
{
  bf_chat__retire_exit_drain(i64ConvID, i64BotID, "handoff_done");
  return iRc;
}

int bf_chat_handoff_trigger(dm_in const bf_chat_handoff_trigger_in_st *pstIn,
                            dm_in bf_chat_handoff_trigger_cb pfDone, dm_io void *pvUser)
{
  bf_handoff_slot_st *pstS = NULL;
  bf_chat_handoff_trigger_job_st *pstJ = NULL;
  char acNormFp[128];
  bool_t bIsClean = DM_FALSE;
  bf_chat_handoff_mode_en eEffMode = BF_CHAT_HANDOFF_MODE_HANDOFF;
  bool_t bEffSkip = DM_FALSE;
  bool_t bLaunchRes = DM_FALSE;
  bool_t bWasBusy = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstIn) || (pstIn->i64BotID <= 0) || (pstIn->i64ConvID <= 0))
    return ((NULL != pstIn) && (pstIn->i64BotID > 0))
               ? bf_handoff__retire_fail(0, pstIn->i64BotID, DM_INVALID)
               : DM_INVALID;
  pstS = bf_handoff__slot_find(pstIn->i64BotID, pstIn->i64ConvID, DM_TRUE);
  if (NULL == pstS)
    return bf_handoff__retire_fail(pstIn->i64ConvID, pstIn->i64BotID, DM_ALLOC);
  bf_handoff__norm_blocker_fp(pstIn->pcBlockerFpOpt, acNormFp, sizeof(acNormFp));
  if ((!pstIn->bManual) || ('\0' != acNormFp[0]))
  {
    bool_t bSameFpHit = (('\0' != acNormFp[0]) && (0 == strcmp(pstS->acLastBlockerFp, acNormFp)) &&
                         (pstS->u32SameBlockerStreak >= BF_CHAT_HANDOFF_SAME_BLOCKER_CAP))
                            ? DM_TRUE
                            : DM_FALSE;
    if ((DM_TRUE == pstS->bCircuitOpen) || (DM_TRUE == bSameFpHit))
    {
      pstS->bCircuitOpen = DM_TRUE;
      bf_handoff__emit_guard_notice(pstIn->i64ConvID, pstIn->i64BotID, "error",
                                    "HANDOFF_SAME_BLOCKER_CIRCUIT_OPEN",
                                    "同一卡点连续换班 2 次仍未突破，已熔断自动换班，请人工介入");
      return bf_handoff__retire_fail(pstIn->i64ConvID, pstIn->i64BotID, DM_BUSY);
    }
  }
  if ((!pstIn->bManual) &&
      (bf_handoff__prune_hourly(pstS, bf_now_utc_ms()) >= BF_CHAT_HANDOFF_HOURLY_CAP))
  {
    bf_handoff__emit_guard_notice(pstIn->i64ConvID, pstIn->i64BotID, "warn",
                                  "HANDOFF_HOURLY_CAP_REACHED",
                                  "60 分钟内自动换班已达 3 次上限，已熔断自动换班，请人工确认");
    return bf_handoff__retire_fail(pstIn->i64ConvID, pstIn->i64BotID, DM_BUSY);
  }
  bIsClean = ((BF_CHAT_HANDOFF_MODE_CLEAN == pstIn->eMode) ||
              ((NULL != pstIn->pcModeOpt) && (0 == strcmp(pstIn->pcModeOpt, "clean"))))
                 ? DM_TRUE
                 : DM_FALSE;
  eEffMode = bIsClean ? BF_CHAT_HANDOFF_MODE_CLEAN : BF_CHAT_HANDOFF_MODE_HANDOFF;
  bEffSkip = (bIsClean || (DM_TRUE == pstIn->bSkipSummary) ||
              ((NULL != pstIn->pcModeOpt) && (0 == strcmp(pstIn->pcModeOpt, "cold_blind"))))
                 ? DM_TRUE
                 : DM_FALSE;
  bLaunchRes = bf_chat_mailbox_is_launch_reserved(pstIn->i64BotID);
  if (DM_TRUE == bLaunchRes)
    return ((DM_TRUE == pstIn->bDeferAfterTurn) || (DM_TRUE == pstIn->bManual))
               ? bf_handoff__arm_deferred(pstS, pstIn, pfDone, pvUser)
               : DM_BUSY;
  bWasBusy = (bf_chat__cache_bot_has_active_turn(pstIn->i64BotID, NULL) ||
              bf_chat_mailbox_is_bot_busy(pstIn->i64BotID, NULL, NULL))
                 ? DM_TRUE
                 : DM_FALSE;
  if (DM_TRUE == bWasBusy)
  {
    if (DM_TRUE == pstIn->bForceCancel)
      bf_handoff__cancel_busy_turn(pstIn->i64BotID);
    else if ((DM_TRUE == pstIn->bDeferAfterTurn) || (DM_TRUE == pstIn->bManual))
      return bf_handoff__arm_deferred(pstS, pstIn, pfDone, pvUser);
  }
  if (DM_TRUE == pstS->bHandoffInFlight)
    return DM_BUSY;
  if (DM_TRUE == bf_handoff__should_try_manual_retire(pstIn, eEffMode, bEffSkip, bWasBusy))
  {
    int iRetRc = g_pfManualRetireHook(pstIn, pfDone, pvUser);
    if ((DM_OK == iRetRc) || (DM_BUSY == iRetRc))
      return iRetRc;
  }
  {
    bf_handoff_job_ext_st *pstExt =
        (bf_handoff_job_ext_st *)dm_calloc_tag(1u, sizeof(*pstExt), DM_MEM_TAG_SCENARIO);
    pstJ = (NULL != pstExt) ? &pstExt->stBase : NULL;
    if (NULL == pstJ)
      return bf_handoff__retire_fail(pstIn->i64ConvID, pstIn->i64BotID, DM_ALLOC);
    if ((NULL != pstIn->pcActionIdOpt) && ('\0' != pstIn->pcActionIdOpt[0]))
      bf_chat__copy_str(pstExt->acActionId, sizeof(pstExt->acActionId), pstIn->pcActionIdOpt);
  }
  pstJ->i64BotID = pstIn->i64BotID;
  pstJ->i64ConvID = pstIn->i64ConvID;
  pstJ->u64BeforeTokens = pstIn->u64BeforeTokens;
  pstJ->u64ContextWindow = pstIn->u64ContextWindow;
  pstJ->u32CompactCount = pstS->u32CompactCount;
  pstJ->bManual = pstIn->bManual;
  pstJ->bForceFallback = pstIn->bForceFallback;
  pstJ->bSkipSummary = bEffSkip;
  pstJ->eMode = eEffMode;
  pstJ->bClearRedlines = pstIn->bClearRedlines;
  pstJ->bForceCancel = pstIn->bForceCancel;
  bf_chat__copy_str(pstJ->acLocalDeviceID, sizeof(pstJ->acLocalDeviceID),
                    g_stBfChatMgr.acLocalDeviceID);
  bf_chat__copy_str(pstJ->acStateFile, sizeof(pstJ->acStateFile),
                    ((NULL != pstIn->pcStateFileOpt) && ('\0' != pstIn->pcStateFileOpt[0]))
                        ? pstIn->pcStateFileOpt
                        : g_stBfChatMgr.stCompactCfg.acStateFile);
  if (NULL != pstIn->pcHandoffFileOpt)
    bf_chat__copy_str(pstJ->acHandoffFile, sizeof(pstJ->acHandoffFile), pstIn->pcHandoffFileOpt);
  bf_chat__copy_str(pstJ->acZone, sizeof(pstJ->acZone), pstS->acWatermarkZone);
  bf_handoff__norm_blocker_fp(pstIn->pcBlockerFpOpt, pstJ->acBlockerFp, sizeof(pstJ->acBlockerFp));
  bf_chat__copy_str(pstJ->stOut.acReason, sizeof(pstJ->stOut.acReason),
                    ((NULL != pstIn->pcReasonOpt) && ('\0' != pstIn->pcReasonOpt[0]))
                        ? pstIn->pcReasonOpt
                        : (pstIn->bManual ? "manual" : "compact_red"));
  if ((NULL != pstIn->pcModeOpt) && ('\0' != pstIn->pcModeOpt[0]))
    bf_chat__copy_str(pstJ->stOut.acMode, sizeof(pstJ->stOut.acMode), pstIn->pcModeOpt);
  if (NULL != pstIn->pcOldSessOpt)
    bf_chat__copy_str(pstJ->stOut.acOldSess, sizeof(pstJ->stOut.acOldSess), pstIn->pcOldSessOpt);
  if (NULL != pstIn->pcNewSessOpt)
    bf_chat__copy_str(pstJ->stOut.acNewSess, sizeof(pstJ->stOut.acNewSess), pstIn->pcNewSessOpt);
  if ((NULL != pstIn->pcSelfSummaryOpt) && ('\0' != pstIn->pcSelfSummaryOpt[0]))
  {
    pstJ->pcSelfSummary = bf_chat__strdup(pstIn->pcSelfSummaryOpt);
    if (NULL == pstJ->pcSelfSummary)
    {
      dm_free_tag(pstJ);
      return bf_handoff__retire_fail(pstIn->i64ConvID, pstIn->i64BotID, DM_ALLOC);
    }
  }
  if ((NULL != pstIn->pcMustReadJsonOpt) && ('\0' != pstIn->pcMustReadJsonOpt[0]))
    pstJ->pcMustReadJson = bf_chat__strdup(pstIn->pcMustReadJsonOpt);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  pstS->bHandoffInFlight = DM_TRUE;

  iRc = dm_db_submit(bf_handoff__trigger_db_job, bf_handoff__trigger_done, pstJ);
  if (DM_OK != iRc)
  {
    pstS->bHandoffInFlight = DM_FALSE;
    if (NULL != pstJ->pcSelfSummary)
      dm_free_tag(pstJ->pcSelfSummary);
    if (NULL != pstJ->pcMustReadJson)
      dm_free_tag(pstJ->pcMustReadJson);
    dm_free_tag(pstJ);
    return bf_handoff__retire_fail(pstIn->i64ConvID, pstIn->i64BotID, iRc);
  }
  return iRc;
}

int bf_chat_handoff_on_turn_idle(dm_in int64 i64BotID, dm_in int64 i64ConvID)
{
  uint32 u32I = 0u;
  bool_t bRanDeferred = DM_FALSE;
  if (i64BotID <= 0)
    return DM_INVALID;
  if (bf_chat__cache_bot_has_active_turn(i64BotID, NULL) ||
      bf_chat_mailbox_is_bot_busy(i64BotID, NULL, NULL))
    return DM_OK;
  for (u32I = 0u; u32I < BF_CHAT_HANDOFF_SLOTS; u32I++)
  {
    bf_handoff_slot_st *pstS = &g_astHandoffSlots[u32I];
    bf_handoff_deferred_req_st *pstDef = NULL;
    bf_chat_handoff_trigger_in_st stIn;
    if ((!pstS->bUsed) || (pstS->i64BotID != i64BotID) || (NULL == pstS->pstDeferred))
      continue;
    bRanDeferred = DM_TRUE;
    pstDef = pstS->pstDeferred;
    pstS->pstDeferred = NULL;
    pstS->bPendingAfterTurn = DM_FALSE;
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64BotID = pstDef->i64BotID;
    stIn.i64ConvID = pstDef->i64ConvID;
    stIn.pcReasonOpt = pstDef->acReason;
    stIn.pcModeOpt = pstDef->acMode;
    stIn.pcSelfSummaryOpt = pstDef->pcSelfSummary;
    stIn.pcOldSessOpt = pstDef->acOldSess;
    stIn.pcNewSessOpt = pstDef->acNewSess;
    stIn.pcBlockerFpOpt = pstDef->acBlockerFp;
    stIn.u64BeforeTokens = pstDef->u64BeforeTokens;
    stIn.u64ContextWindow = pstDef->u64ContextWindow;
    stIn.bManual = pstDef->bManual;
    stIn.bForceFallback = pstDef->bForceFallback;
    stIn.bDeferAfterTurn = DM_FALSE;
    stIn.bSkipSummary = pstDef->bSkipSummary;
    stIn.eMode = pstDef->eMode;
    stIn.bClearRedlines = pstDef->bClearRedlines;
    stIn.pcHandoffFileOpt = pstDef->acHandoffFile;
    stIn.pcStateFileOpt = pstDef->acStateFile;
    stIn.pcMustReadJsonOpt = pstDef->pcMustReadJson;
    stIn.pcActionIdOpt = ((bf_handoff_def_ext_st *)pstDef)->acActionId;
    (void)bf_chat_handoff_trigger(&stIn, NULL, NULL);
    bf_handoff__deferred_free(pstDef);
  }
  if (DM_FALSE == bRanDeferred)
    bf_chat__handoff_on_idle_settled(i64BotID, i64ConvID);
  return DM_OK;
}

typedef struct handoff_csync_job
{
  int64 i64BotID;
  int64 i64ConvID;
  uint32 u32CompactCount;
  char acZone[16];
  int64 i64NowMs;
} handoff_csync_job_st;

static int bf_handoff__compact_sync_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  handoff_csync_job_st *pstJ = (handoff_csync_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(pstDb,
                       "UPDATE chat_session_ref SET compact_count=MAX(compact_count, ?1), "
                       "watermark_zone=?2, last_compact_ms=?3, updated_ms=?3 "
                       "WHERE bot_id=?4;",
                       &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int(pstStmt, 1, (int)pstJ->u32CompactCount);
    (void)dm_db_bind_text(pstStmt, 2, pstJ->acZone, -1);
    (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64NowMs);
    (void)dm_db_bind_int64(pstStmt, 4, pstJ->i64BotID);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  return iRc;
}

static void bf_handoff__compact_sync_done(dm_in int iRc, dm_io void *pvUser)
{
  (void)iRc;
  dm_free_tag(pvUser);
}

int bf_chat_handoff_compact_sync(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                 dm_in uint32 u32CompactCount)
{
  bf_handoff_slot_st *pstS = NULL;
  handoff_csync_job_st *pstJ = NULL;
  const char *pcZone = "GREEN";
  int iRc = DM_OK;

  if (i64BotID <= 0)
    return DM_INVALID;
  pstS = bf_handoff__slot_find(i64BotID, i64ConvID, DM_TRUE);
  if (NULL != pstS)
  {
    if (u32CompactCount > pstS->u32CompactCount)
      pstS->u32CompactCount = u32CompactCount;
    if (pstS->u32CompactCount >= BF_CHAT_HANDOFF_COMPACT_RED)
      pcZone = "RED";
    else if (pstS->u32CompactCount >= BF_CHAT_HANDOFF_COMPACT_YELLOW)
      pcZone = "YELLOW";
    bf_chat__copy_str(pstS->acWatermarkZone, sizeof(pstS->acWatermarkZone), pcZone);
    u32CompactCount = pstS->u32CompactCount;
  }
  pstJ = (handoff_csync_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->i64BotID = i64BotID;
  pstJ->i64ConvID = i64ConvID;
  pstJ->u32CompactCount = u32CompactCount;
  bf_chat__copy_str(pstJ->acZone, sizeof(pstJ->acZone), pcZone);
  pstJ->i64NowMs = bf_now_utc_ms();
  iRc = dm_db_submit(bf_handoff__compact_sync_db_job, bf_handoff__compact_sync_done, pstJ);
  if (DM_OK != iRc)
    dm_free_tag(pstJ);
  return iRc;
}

static int bf_handoff__zone_sync_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  handoff_csync_job_st *pstJ = (handoff_csync_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(pstDb,
                       "UPDATE chat_session_ref SET watermark_zone=?1, updated_ms=?2 "
                       "WHERE bot_id=?3;",
                       &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, pstJ->acZone, -1);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64NowMs);
    (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64BotID);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  return iRc;
}

int bf_chat_handoff_zone_sync(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in const char *pcZone)
{
  bf_handoff_slot_st *pstS = NULL;
  handoff_csync_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64BotID <= 0) || (NULL == pcZone) || ('\0' == pcZone[0]))
    return DM_INVALID;
  pstS = bf_handoff__slot_find(i64BotID, i64ConvID, DM_TRUE);
  if (NULL != pstS)
    bf_chat__copy_str(pstS->acWatermarkZone, sizeof(pstS->acWatermarkZone), pcZone);
  pstJ = (handoff_csync_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->i64BotID = i64BotID;
  pstJ->i64ConvID = i64ConvID;
  bf_chat__copy_str(pstJ->acZone, sizeof(pstJ->acZone), pcZone);
  pstJ->i64NowMs = bf_now_utc_ms();
  iRc = dm_db_submit(bf_handoff__zone_sync_db_job, bf_handoff__compact_sync_done, pstJ);
  if (DM_OK != iRc)
    dm_free_tag(pstJ);
  return iRc;
}
