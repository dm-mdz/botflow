/**
 ******************************************************************************
 * @file    bf_api_acp_telemetry.c
 * @brief   L4 ACP 实时遥测打点（ttft_ms / output_tps / cache_hit_rate / elapsed_ms /
 *          token 明细）与 TOPIC_TURN_STREAM / TOPIC_TURN_METRIC 贯通。
 *          仅使用 DM 底座单调/墙钟时间，零 OS 头文件与宏。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.telemetry"

#include "bf_api_acp_priv.h"
#include "svc/usage/bf_catalog_gen.h"
#include "svc/push/bf_svc_push.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define BF_ACP_TELEMETRY_EMIT_INTERVAL_MS 250ull

static double bf_acp__tel_nonneg(dm_in double dVal)
{
  if ((!isfinite(dVal)) || (dVal < 0.0))
  {
    return 0.0;
  }
  return dVal;
}

static double bf_acp__tel_clamp_rate(dm_in double dVal)
{
  if ((!isfinite(dVal)) || (dVal <= 0.0))
  {
    return 0.0;
  }
  return (dVal > 1.0) ? 1.0 : dVal;
}

static int64 bf_acp__tel_elapsed_ms(dm_in const bf_acp_slot_st *pstSlot, dm_in int64 i64NowMono)
{
  if ((NULL == pstSlot) || (pstSlot->i64PromptStartMs <= 0) ||
      (i64NowMono < pstSlot->i64PromptStartMs))
  {
    return 0;
  }
  return i64NowMono - pstSlot->i64PromptStartMs;
}

static bool_t bf_acp__tel_is_split_cache_vendor(dm_in const char *pcVendor)
{
  const bf_cat_vendor_st *pstV = NULL;

  if ((NULL == pcVendor) || ('\0' == pcVendor[0]))
  {
    return DM_FALSE;
  }
  pstV = bf_cat_vendor_by_id(pcVendor);
  if (NULL == pstV)
  {
    return DM_FALSE;
  }
  return (DM_FALSE == pstV->bInputIncludesCache) ? DM_TRUE : DM_FALSE;
}

static double bf_acp__tel_calc_cache_rate(dm_in const char *pcVendor, dm_in uint64 u64InTokens,
                                          dm_in uint64 u64CachedInTokens,
                                          dm_in uint64 u64CacheCreateTokens)
{
  uint64 u64Denom = 0u;

  if (0u == u64CachedInTokens)
  {
    return 0.0;
  }
  if (DM_TRUE == bf_acp__tel_is_split_cache_vendor(pcVendor))
  {
    /* agy / claude 分列式口径：input_tokens 为未命中部分，分母为三者之和 */
    u64Denom = u64InTokens + u64CachedInTokens + u64CacheCreateTokens;
  }
  else
  {
    /* codex / OpenAI 包含式口径：input_tokens 已含缓存；若 cached > in 自动防越界 */
    u64Denom = (u64CachedInTokens > u64InTokens)
                   ? (u64InTokens + u64CachedInTokens + u64CacheCreateTokens)
                   : u64InTokens;
  }
  if (0u == u64Denom)
  {
    return 0.0;
  }
  return bf_acp__tel_clamp_rate((double)u64CachedInTokens / (double)u64Denom);
}

static int64 bf_acp__tel_current_tool_exec_ms(dm_in const bf_acp_slot_st *pstSlot,
                                              dm_in int64 i64NowMono)
{
  int64 i64Total = (NULL != pstSlot) ? pstSlot->i64ToolExecMs : 0;
  if ((NULL != pstSlot) && (pstSlot->i64ToolWaitStartMonoMs > 0) &&
      (i64NowMono > pstSlot->i64ToolWaitStartMonoMs))
    i64Total += (i64NowMono - pstSlot->i64ToolWaitStartMonoMs);
  return (i64Total > 0) ? i64Total : 0;
}

static int64 bf_acp__tel_current_active_gen_ms(dm_in const bf_acp_slot_st *pstSlot,
                                               dm_in int64 i64NowMono)
{
  int64 i64Acc = 0, i64Span = 0, i64ToolMs = 0;
  bool_t bHadTools = DM_FALSE;

  if (NULL == pstSlot)
    return 0;
  i64Acc = pstSlot->i64ActiveGenMs;
  if ((DM_TRUE == pstSlot->bGenActive) && (pstSlot->i64GenSegStartMonoMs > 0) &&
      (i64NowMono > pstSlot->i64GenSegStartMonoMs))
    i64Acc += (i64NowMono - pstSlot->i64GenSegStartMonoMs);
  if ((pstSlot->i64FirstChunkMonoMs > 0) && (i64NowMono > pstSlot->i64FirstChunkMonoMs))
    i64Span = i64NowMono - pstSlot->i64FirstChunkMonoMs;
  i64ToolMs = bf_acp__tel_current_tool_exec_ms(pstSlot, i64NowMono);
  bHadTools = ((pstSlot->u32ToolCallsThisTurn > 0u) || (i64ToolMs > 0) ||
               (pstSlot->u32RunningToolCount > 0u))
                  ? DM_TRUE
                  : DM_FALSE;
  if (DM_FALSE == bHadTools)
    return (i64Span > i64Acc) ? i64Span : i64Acc;
  if (i64Acc > 0)
    return i64Acc;
  return (i64Span > i64ToolMs) ? (i64Span - i64ToolMs) : 0;
}

static bool_t bf_acp__tel_mark_first_output(dm_io bf_acp_slot_st *pstSlot, dm_in int64 i64NowMono)
{
  if ((NULL == pstSlot) || (DM_TRUE == pstSlot->bHasFirstOutput))
    return DM_FALSE;
  pstSlot->bHasFirstOutput = DM_TRUE;
  if (0 == pstSlot->i64FirstChunkMonoMs)
    pstSlot->i64FirstChunkMonoMs = i64NowMono;
  if (0 == pstSlot->i64FirstChunkMs)
    pstSlot->i64FirstChunkMs = bf_now_utc_ms();
  if (pstSlot->i64LastTtftMs <= 0)
    pstSlot->i64LastTtftMs = bf_acp__tel_elapsed_ms(pstSlot, i64NowMono);
  return DM_TRUE;
}

static bool_t bf_acp__tel_tool_add(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcToolID)
{
  uint32 u32I = 0u, u32Free = BF_ACP_TEL_ACTIVE_TOOLS_MAX;

  if (NULL == pstSlot)
    return DM_FALSE;
  if ((NULL == pcToolID) || ('\0' == pcToolID[0]))
  {
    if (pstSlot->u32RunningToolCount >= BF_ACP_TEL_ACTIVE_TOOLS_MAX)
      return DM_FALSE;
    pstSlot->u32RunningToolCount++;
    return DM_TRUE;
  }
  for (u32I = 0u; u32I < BF_ACP_TEL_ACTIVE_TOOLS_MAX; u32I++)
  {
    if (DM_TRUE == pstSlot->astRunningTools[u32I].bUsed)
    {
      if (0 == strcmp(pstSlot->astRunningTools[u32I].acToolID, pcToolID))
        return DM_FALSE;
    }
    else if (BF_ACP_TEL_ACTIVE_TOOLS_MAX == u32Free)
      u32Free = u32I;
  }
  if (BF_ACP_TEL_ACTIVE_TOOLS_MAX == u32Free)
    return DM_FALSE;
  pstSlot->astRunningTools[u32Free].bUsed = DM_TRUE;
  bf_acp__copy_str(pstSlot->astRunningTools[u32Free].acToolID,
                   sizeof(pstSlot->astRunningTools[u32Free].acToolID), pcToolID);
  pstSlot->u32RunningToolCount++;
  return DM_TRUE;
}

static bool_t bf_acp__tel_tool_remove(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcToolID)
{
  uint32 u32I = 0u;

  if (NULL == pstSlot)
    return DM_FALSE;
  if ((NULL == pcToolID) || ('\0' == pcToolID[0]))
  {
    if (0u == pstSlot->u32RunningToolCount)
      return DM_FALSE;
    pstSlot->u32RunningToolCount--;
    return DM_TRUE;
  }
  for (u32I = 0u; u32I < BF_ACP_TEL_ACTIVE_TOOLS_MAX; u32I++)
  {
    if ((DM_TRUE == pstSlot->astRunningTools[u32I].bUsed) &&
        (0 == strcmp(pstSlot->astRunningTools[u32I].acToolID, pcToolID)))
    {
      pstSlot->astRunningTools[u32I].bUsed = DM_FALSE;
      pstSlot->astRunningTools[u32I].acToolID[0] = '\0';
      if (pstSlot->u32RunningToolCount > 0u)
        pstSlot->u32RunningToolCount--;
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static double bf_acp__tel_calc_tps(dm_in const bf_acp_slot_st *pstSlot, dm_in uint64 u64OutTokens,
                                   dm_in int64 i64NowMono)
{
  double dTokens = 0.0;
  int64 i64DenomMs = 0, i64ToolMs = 0;
  bool_t bHadTools = DM_FALSE;

  /* 无模型有效输出时（如 /compact），绝不退化用总耗时伪算 output_tps */
  if ((NULL == pstSlot) ||
      ((pstSlot->i64FirstChunkMonoMs <= 0) && (DM_FALSE == pstSlot->bHasFirstOutput)))
    return 0.0;
  dTokens =
      (u64OutTokens > 0u)
          ? (double)u64OutTokens
          : ((pstSlot->u64StreamOutBytes > 0u) ? ((double)pstSlot->u64StreamOutBytes / 4.0) : 0.0);
  if (dTokens <= 0.0)
    return 0.0;
  i64ToolMs = bf_acp__tel_current_tool_exec_ms(pstSlot, i64NowMono);
  bHadTools = ((pstSlot->u32ToolCallsThisTurn > 0u) || (i64ToolMs > 0) ||
               (pstSlot->u32RunningToolCount > 0u))
                  ? DM_TRUE
                  : DM_FALSE;
  i64DenomMs = bf_acp__tel_current_active_gen_ms(pstSlot, i64NowMono);
  if (i64DenomMs <= 0)
  {
    int64 i64El = bf_acp__tel_elapsed_ms(pstSlot, i64NowMono);
    i64DenomMs = (DM_FALSE == bHadTools) ? i64El : ((i64El > i64ToolMs) ? (i64El - i64ToolMs) : 0);
  }
  if (i64DenomMs <= 0)
    i64DenomMs = 1;
  return bf_acp__tel_nonneg(dTokens / ((double)i64DenomMs / 1000.0));
}

void bf_acp__telemetry_on_prompt_start(dm_io bf_acp_slot_st *pstSlot)
{
  if (NULL == pstSlot)
  {
    return;
  }
  pstSlot->i64TurnStartMs = bf_now_utc_ms();
  pstSlot->i64PromptStartMs = (int64)(uint64)bf_now_mono_ms();
  pstSlot->i64FirstChunkMs = 0;
  pstSlot->i64FirstChunkMonoMs = 0;
  pstSlot->u64StreamOutBytes = 0u;
  /* R1: u64LastUsedTokens / u64LastContextWindow 为会话级上下文水位，开轮绝不清零 */
  pstSlot->bHasContextThisTurn = DM_FALSE;
  pstSlot->u32ToolCallsThisTurn = 0u;
  pstSlot->bHasFirstOutput = DM_FALSE;
  pstSlot->bGenActive = DM_FALSE;
  pstSlot->i64GenSegStartMonoMs = 0;
  pstSlot->i64ActiveGenMs = 0;
  pstSlot->i64ToolWaitStartMonoMs = 0;
  pstSlot->i64ToolExecMs = 0;
  pstSlot->i64LastToolDoneMonoMs = 0;
  pstSlot->i64TurnDoneMonoMs = 0;
  pstSlot->u32RunningToolCount = 0u;
  memset(pstSlot->astRunningTools, 0, sizeof(pstSlot->astRunningTools));
  pstSlot->i64LastTtftMs = 0;
  pstSlot->i64LastElapsedMs = 0;
  pstSlot->dLastOutputTps = 0.0;
  pstSlot->dLastCacheHitRate = 0.0;
  pstSlot->u64LastTelemetryEmitMs = 0u;
  pstSlot->u64LastRawIn = 0u;
  pstSlot->u64LastRawOut = 0u;
  pstSlot->u64LastRawCacheRead = 0u;
  pstSlot->u64LastRawCacheCreate = 0u;
  pstSlot->u64LastRawReasoning = 0u;
  pstSlot->dLastCostUsd = 0.0;
  pstSlot->u64HandoffRawIn = 0u;
  pstSlot->u64HandoffRawOut = 0u;
  pstSlot->u64HandoffRawCacheRead = 0u;
  pstSlot->u64HandoffRawCacheCreate = 0u;
  pstSlot->u64HandoffRawReasoning = 0u;
  pstSlot->dHandoffCostUsd = 0.0;
  pstSlot->bHasUsageThisTurn = DM_FALSE;
  bf_acp__billing_on_turn_start(pstSlot);
  pstSlot->uThinkingLen = 0u;
  if (NULL != pstSlot->pcThinkingBuf)
  {
    pstSlot->pcThinkingBuf[0] = '\0';
  }
  pstSlot->i64ThinkStartMonoMs = 0;
  pstSlot->i64ThinkingMs = 0;
  pstSlot->bThinkStopped = DM_FALSE;
}

void bf_acp__telemetry_free_thought(dm_io bf_acp_slot_st *pstSlot)
{
  if (NULL == pstSlot)
  {
    return;
  }
  if (NULL != pstSlot->pcThinkingBuf)
  {
    dm_free_tag(pstSlot->pcThinkingBuf);
    pstSlot->pcThinkingBuf = NULL;
  }
  pstSlot->uThinkingLen = 0u;
  pstSlot->uThinkingCap = 0u;
  pstSlot->i64ThinkStartMonoMs = 0;
  pstSlot->i64ThinkingMs = 0;
  pstSlot->bThinkStopped = DM_FALSE;
}

static bool_t bf_acp__is_ws(dm_in char cCh)
{
  return ((' ' == cCh) || ('\t' == cCh) || ('\r' == cCh) || ('\n' == cCh)) ? DM_TRUE : DM_FALSE;
}

bool_t bf_acp__telemetry_ingest_thought(dm_io bf_acp_slot_st *pstSlot, dm_io char *pcChunkInOut,
                                        dm_in size_t uCap)
{
  size_t uInLen = 0u;
  const char *pcDelta = NULL;
  size_t uDeltaLen = 0u;
  const char *pcAcc = NULL;
  size_t uAccLen = 0u;
  size_t uAccTrim = 0u;
  size_t uInLead = 0u;
  size_t uInTrim = 0u;
  int64 i64NowMono = 0;

  if ((NULL == pstSlot) || (NULL == pcChunkInOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  uInLen = strlen(pcChunkInOut);
  if (0u == uInLen)
  {
    return DM_FALSE;
  }
  pcAcc = (NULL != pstSlot->pcThinkingBuf) ? pstSlot->pcThinkingBuf : "";
  uAccLen = pstSlot->uThinkingLen;
  pcDelta = pcChunkInOut;
  uDeltaLen = uInLen;

  /* 1. 累积快照前缀去重（如 CLI 按全量快照重发 "A" -> "AB" -> "ABC"） */
  if ((uAccLen >= 8u) && (uInLen > uAccLen) && (0 == memcmp(pcChunkInOut, pcAcc, uAccLen)))
  {
    pcDelta = pcChunkInOut + uAccLen;
    uDeltaLen = uInLen - uAccLen;
  }
  /* 2. 全量完全重复块拦截（如流式增量发完又发一次整段 summary_done） */
  else if ((uInLen >= 8u) && (uInLen == uAccLen) && (0 == memcmp(pcChunkInOut, pcAcc, uInLen)))
  {
    pcChunkInOut[0] = '\0';
    return DM_FALSE;
  }
  /* 3. 尾部完整段落/块重复重发去重（兼容前后空白/换行差异，仅对 >=16B 实质块生效） */
  else if (uAccLen > 0u)
  {
    uAccTrim = uAccLen;
    while ((uAccTrim > 0u) && (DM_TRUE == bf_acp__is_ws(pcAcc[uAccTrim - 1u])))
    {
      uAccTrim--;
    }
    while ((uInLead < uInLen) && (DM_TRUE == bf_acp__is_ws(pcChunkInOut[uInLead])))
    {
      uInLead++;
    }
    uInTrim = uInLen;
    while ((uInTrim > uInLead) && (DM_TRUE == bf_acp__is_ws(pcChunkInOut[uInTrim - 1u])))
    {
      uInTrim--;
    }
    if (((uInTrim - uInLead) >= 16u) && (uAccTrim >= (uInTrim - uInLead)) &&
        (0 == memcmp(pcAcc + (uAccTrim - (uInTrim - uInLead)), pcChunkInOut + uInLead,
                     uInTrim - uInLead)))
    {
      pcChunkInOut[0] = '\0';
      return DM_FALSE;
    }
  }

  if (0u == uDeltaLen)
  {
    pcChunkInOut[0] = '\0';
    return DM_FALSE;
  }
  if ((pstSlot->uThinkingLen + uDeltaLen) <= (256u * 1024u))
  {
    (void)bf_acp__sb_append(&pstSlot->pcThinkingBuf, &pstSlot->uThinkingLen, &pstSlot->uThinkingCap,
                            pcDelta, uDeltaLen);
  }
  if (pcDelta != pcChunkInOut)
  {
    size_t uCopy = (uDeltaLen >= uCap) ? (uCap - 1u) : uDeltaLen;
    memmove(pcChunkInOut, pcDelta, uCopy);
    pcChunkInOut[uCopy] = '\0';
  }
  i64NowMono = (int64)(uint64)bf_now_mono_ms();
  if (0 == pstSlot->i64ThinkStartMonoMs)
  {
    pstSlot->i64ThinkStartMonoMs =
        (pstSlot->i64PromptStartMs > 0) ? pstSlot->i64PromptStartMs : i64NowMono;
  }
  pstSlot->i64ThinkingMs =
      (i64NowMono > pstSlot->i64ThinkStartMonoMs) ? (i64NowMono - pstSlot->i64ThinkStartMonoMs) : 1;
  pstSlot->bThinkStopped = DM_FALSE;
  return DM_TRUE;
}

void bf_acp__telemetry_stop_thinking(dm_io bf_acp_slot_st *pstSlot)
{
  int64 i64NowMono = 0;
  int64 i64Diff = 0;

  if ((NULL == pstSlot) || (pstSlot->i64ThinkStartMonoMs <= 0) ||
      (DM_TRUE == pstSlot->bThinkStopped))
  {
    return;
  }
  i64NowMono = (int64)(uint64)bf_now_mono_ms();
  i64Diff =
      (i64NowMono > pstSlot->i64ThinkStartMonoMs) ? (i64NowMono - pstSlot->i64ThinkStartMonoMs) : 1;
  if (i64Diff > pstSlot->i64ThinkingMs)
  {
    pstSlot->i64ThinkingMs = i64Diff;
  }
  pstSlot->bThinkStopped = DM_TRUE;
}

void bf_acp__telemetry_emit_turn_metric(dm_in const bf_acp_slot_st *pstSlot,
                                        dm_in const bf_acp_update_ev_st *pstEv,
                                        dm_in bool_t bExplicitZeroWin)
{
  bf_chat_usage_ev_st stUEv;
  bf_chat_metric_out_st stMOut;

  if ((DM_TRUE != g_stAcpMgr.stHooks.bDispatchToBiz) || (NULL == pstEv))
  {
    return;
  }
  memset(&stUEv, 0, sizeof(stUEv));
  stUEv.i64ProjID = pstEv->i64ProjID;
  stUEv.i64ConvID = pstEv->i64ConvID;
  stUEv.i64TurnID = pstEv->i64TurnID;
  stUEv.i64BotID = pstEv->i64BotID;
  stUEv.pcVendor = pstEv->acVendor;
  stUEv.pcModel = pstEv->acModel;
  if ((DM_TRUE == pstEv->bContextKnown) && (0 == strcmp(pstEv->acContextSource, "compacted")))
  {
    stUEv.u64UsedTokens = pstEv->u64UsedTokens;
  }
  else
  {
    stUEv.u64UsedTokens = (pstEv->u64UsedTokens > 0u)
                              ? pstEv->u64UsedTokens
                              : ((NULL != pstSlot) ? pstSlot->u64LastUsedTokens : 0u);
  }
  stUEv.bContextKnown = pstEv->bContextKnown;
  stUEv.pcContextSource = ('\0' != pstEv->acContextSource[0])
                              ? pstEv->acContextSource
                              : ((NULL != pstSlot) ? pstSlot->acLastContextSource : "");
  if (DM_TRUE == bExplicitZeroWin)
  {
    stUEv.u64ContextWindow = 0u;
    stUEv.bZeroWindowExplicit = DM_TRUE;
  }
  else
  {
    stUEv.u64ContextWindow = (pstEv->u64ContextWindow > 0u)
                                 ? pstEv->u64ContextWindow
                                 : ((NULL != pstSlot) ? pstSlot->u64LastContextWindow : 0u);
    stUEv.bZeroWindowExplicit = DM_FALSE;
  }
  stUEv.u64InTokens = (pstEv->u64InputTokens > 0u)
                          ? pstEv->u64InputTokens
                          : ((NULL != pstSlot) ? pstSlot->u64LastRawIn : 0u);
  stUEv.u64OutTokens = (pstEv->u64OutputTokens > 0u)
                           ? pstEv->u64OutputTokens
                           : ((NULL != pstSlot) ? pstSlot->u64LastRawOut : 0u);
  stUEv.u64CachedInputTokens = (pstEv->u64CacheReadTokens > 0u)
                                   ? pstEv->u64CacheReadTokens
                                   : ((NULL != pstSlot) ? pstSlot->u64LastRawCacheRead : 0u);
  stUEv.dOutputTps = (pstEv->dOutputTps > 0.0)
                         ? pstEv->dOutputTps
                         : ((NULL != pstSlot) ? pstSlot->dLastOutputTps : 0.0);
  stUEv.dCacheHitRate = (pstEv->dCacheHitRate > 0.0)
                            ? pstEv->dCacheHitRate
                            : ((NULL != pstSlot) ? pstSlot->dLastCacheHitRate : 0.0);
  stUEv.i64TtftMs =
      (pstEv->i64TtftMs > 0) ? pstEv->i64TtftMs : ((NULL != pstSlot) ? pstSlot->i64LastTtftMs : 0);
  stUEv.i64ElapsedMs = (pstEv->i64ElapsedMs > 0)
                           ? pstEv->i64ElapsedMs
                           : ((NULL != pstSlot) ? pstSlot->i64LastElapsedMs : 0);
  (void)bf_chat_on_usage(&stUEv, &stMOut);
}

void bf_acp__telemetry_on_stream_chunk(dm_io bf_acp_slot_st *pstSlot,
                                       dm_io bf_acp_update_ev_st *pstEv, dm_in const char *pcText,
                                       dm_in bool_t bIsThought)
{
  int64 i64NowMono = 0;
  size_t uTextLen = 0u;
  bool_t bFirstChunk = DM_FALSE;
  double dTps = 0.0;

  (void)bIsThought;
  if ((NULL == pstSlot) || (NULL == pstEv))
  {
    return;
  }
  uTextLen = (NULL != pcText) ? strlen(pcText) : 0u;
  if (0u == uTextLen)
  {
    return;
  }

  i64NowMono = (int64)(uint64)bf_now_mono_ms();
  bFirstChunk = bf_acp__tel_mark_first_output(pstSlot, i64NowMono);
  if (DM_FALSE == pstSlot->bGenActive)
  {
    if ((pstSlot->i64ToolWaitStartMonoMs > 0) && (i64NowMono > pstSlot->i64ToolWaitStartMonoMs))
    {
      pstSlot->i64ToolExecMs += (i64NowMono - pstSlot->i64ToolWaitStartMonoMs);
    }
    pstSlot->i64ToolWaitStartMonoMs = 0;
    pstSlot->bGenActive = DM_TRUE;
    pstSlot->i64GenSegStartMonoMs = i64NowMono;
    pstSlot->i64LastToolDoneMonoMs = 0;
  }

  pstSlot->u64StreamOutBytes += (uint64)uTextLen;
  pstSlot->i64LastElapsedMs = bf_acp__tel_elapsed_ms(pstSlot, i64NowMono);
  dTps = bf_acp__tel_calc_tps(pstSlot, pstSlot->u64LastRawOut, i64NowMono);
  if (dTps > 0.0)
  {
    pstSlot->dLastOutputTps = dTps;
  }

  pstEv->i64TtftMs = pstSlot->i64LastTtftMs;
  pstEv->i64ElapsedMs = pstSlot->i64LastElapsedMs;
  pstEv->dOutputTps = pstSlot->dLastOutputTps;
  pstEv->dCacheHitRate = pstSlot->dLastCacheHitRate;
  pstEv->u64InputTokens = pstSlot->u64LastRawIn;
  pstEv->u64OutputTokens = pstSlot->u64LastRawOut;
  pstEv->u64CacheReadTokens = pstSlot->u64LastRawCacheRead;
  pstEv->u64UsedTokens = pstSlot->u64LastUsedTokens;
  pstEv->u64ContextWindow = pstSlot->u64LastContextWindow;
  pstEv->bContextKnown = pstSlot->bHasContextThisTurn;
  bf_acp__copy_str(pstEv->acContextSource, sizeof(pstEv->acContextSource),
                   ('\0' != pstSlot->acLastContextSource[0]) ? pstSlot->acLastContextSource
                                                             : "none");

  if ((DM_TRUE == bFirstChunk) || (0u == pstSlot->u64LastTelemetryEmitMs) ||
      (((uint64)i64NowMono >= pstSlot->u64LastTelemetryEmitMs) &&
       (((uint64)i64NowMono - pstSlot->u64LastTelemetryEmitMs) >=
        BF_ACP_TELEMETRY_EMIT_INTERVAL_MS)))
  {
    pstSlot->u64LastTelemetryEmitMs = (uint64)i64NowMono;
    bf_acp__telemetry_emit_turn_metric(pstSlot, pstEv, DM_FALSE);
  }
}

void bf_acp__telemetry_on_tool_call(dm_io bf_acp_slot_st *pstSlot, dm_io bf_acp_update_ev_st *pstEv)
{
  int64 i64NowMono = 0;

  if ((NULL == pstSlot) || (NULL == pstEv) || (DM_TRUE == pstSlot->bSilentRetireTurn))
    return;
  i64NowMono = (int64)(uint64)bf_now_mono_ms();
  if (0 == strcmp(pstEv->acToolStatus, "running"))
  {
    bool_t bFirst = bf_acp__tel_mark_first_output(pstSlot, i64NowMono);
    if (DM_TRUE == pstSlot->bGenActive)
    {
      if ((pstSlot->i64GenSegStartMonoMs > 0) && (i64NowMono > pstSlot->i64GenSegStartMonoMs))
        pstSlot->i64ActiveGenMs += (i64NowMono - pstSlot->i64GenSegStartMonoMs);
      pstSlot->bGenActive = DM_FALSE;
      pstSlot->i64GenSegStartMonoMs = 0;
    }
    else if (pstSlot->i64LastToolDoneMonoMs > 0)
    {
      if (i64NowMono > pstSlot->i64LastToolDoneMonoMs)
        pstSlot->i64ActiveGenMs += (i64NowMono - pstSlot->i64LastToolDoneMonoMs);
      pstSlot->i64LastToolDoneMonoMs = 0;
    }
    (void)bf_acp__tel_tool_add(pstSlot, pstEv->acToolID);
    if (0 == pstSlot->i64ToolWaitStartMonoMs)
      pstSlot->i64ToolWaitStartMonoMs = i64NowMono;
    pstSlot->i64LastElapsedMs = bf_acp__tel_elapsed_ms(pstSlot, i64NowMono);
    pstEv->i64TtftMs = pstSlot->i64LastTtftMs;
    pstEv->i64ElapsedMs = pstSlot->i64LastElapsedMs;
    pstEv->dOutputTps = pstSlot->dLastOutputTps;
    pstEv->dCacheHitRate = pstSlot->dLastCacheHitRate;
    if (DM_TRUE == bFirst)
    {
      pstSlot->u64LastTelemetryEmitMs = (uint64)i64NowMono;
      bf_acp__telemetry_emit_turn_metric(pstSlot, pstEv, DM_FALSE);
    }
  }
  else if ((0 == strcmp(pstEv->acToolStatus, "done")) ||
           (0 == strcmp(pstEv->acToolStatus, "error")))
  {
    (void)bf_acp__tel_tool_remove(pstSlot, pstEv->acToolID);
    if (0u == pstSlot->u32RunningToolCount)
    {
      if ((pstSlot->i64ToolWaitStartMonoMs > 0) && (i64NowMono > pstSlot->i64ToolWaitStartMonoMs))
        pstSlot->i64ToolExecMs += (i64NowMono - pstSlot->i64ToolWaitStartMonoMs);
      pstSlot->i64ToolWaitStartMonoMs = 0;
      pstSlot->i64LastToolDoneMonoMs = i64NowMono;
    }
  }
}

static void bf_acp__tel_apply_usage_context(dm_io bf_acp_slot_st *pstSlot,
                                            dm_io bf_acp_update_ev_st *pstEv,
                                            dm_in bool_t bExplicitZeroWin)
{
  if (pstEv->u64UsedTokens > 0u)
  {
    pstSlot->u64LastUsedTokens = pstEv->u64UsedTokens;
    pstSlot->bHasContextThisTurn = DM_TRUE;
    bf_acp__copy_str(pstSlot->acLastContextSource, sizeof(pstSlot->acLastContextSource),
                     "authoritative");
    pstEv->bContextKnown = DM_TRUE;
    bf_acp__copy_str(pstEv->acContextSource, sizeof(pstEv->acContextSource), "authoritative");
  }
  else
  {
    pstEv->u64UsedTokens = pstSlot->u64LastUsedTokens;
    pstEv->bContextKnown = DM_FALSE;
    bf_acp__copy_str(pstEv->acContextSource, sizeof(pstEv->acContextSource),
                     ('\0' != pstSlot->acLastContextSource[0]) ? pstSlot->acLastContextSource
                                                               : "none");
  }
  if ((DM_FALSE == bExplicitZeroWin) && (pstEv->u64ContextWindow > 0u))
  {
    pstSlot->u64NativeContextWindow = pstEv->u64ContextWindow;
    pstSlot->u64LastContextWindow = pstEv->u64ContextWindow;
  }
  else if ((DM_FALSE == bExplicitZeroWin) && (0u == pstEv->u64ContextWindow) &&
           (pstSlot->u64LastContextWindow > 0u))
  {
    pstEv->u64ContextWindow = pstSlot->u64LastContextWindow;
  }
  if ((DM_FALSE == bExplicitZeroWin) && (pstSlot->u64LastContextWindow > 0u) &&
      (pstSlot->u64LastUsedTokens > 0u))
  {
    if (0u == pstEv->u32ContextPct)
    {
      uint64 u64Calc = (pstSlot->u64LastUsedTokens >= pstSlot->u64LastContextWindow)
                           ? 100u
                           : ((pstSlot->u64LastUsedTokens * 100u) / pstSlot->u64LastContextWindow);
      pstEv->u32ContextPct = (uint32)((u64Calc > 100u) ? 100u : u64Calc);
    }
    bf_acp__watermark_on_usage(pstSlot, pstSlot->u64LastUsedTokens, pstSlot->u64LastContextWindow,
                               pstEv->u32ContextPct);
  }
}

void bf_acp__telemetry_on_usage_update(dm_io bf_acp_slot_st *pstSlot,
                                       dm_io bf_acp_update_ev_st *pstEv,
                                       dm_in bool_t bExplicitZeroWin)
{
  int64 i64NowMono = (int64)(uint64)bf_now_mono_ms();
  double dCalcCache = 0.0;
  double dCalcTps = 0.0;

  if (NULL == pstEv)
  {
    return;
  }

  const char *pcVendor =
      ((NULL != pstSlot) && ('\0' != pstSlot->acVendor[0])) ? pstSlot->acVendor : pstEv->acVendor;

  /* 先尝试基于本包 input/cached_input/cache_create 按厂商口径计算缓存命中率，限制在 [0.0, 1.0] */
  if (pstEv->dCacheHitRate > 0.0)
  {
    pstEv->dCacheHitRate = bf_acp__tel_clamp_rate(pstEv->dCacheHitRate);
  }
  else
  {
    dCalcCache = bf_acp__tel_calc_cache_rate(
        pcVendor, pstEv->u64InputTokens, pstEv->u64CacheReadTokens, pstEv->u64CacheCreateTokens);
    if (dCalcCache > 0.0)
    {
      pstEv->dCacheHitRate = dCalcCache;
    }
  }

  if (NULL == pstSlot)
  {
    return;
  }

  if (pstEv->u64InputTokens > 0u)
    pstSlot->u64LastRawIn = pstEv->u64InputTokens;
  if (pstEv->u64OutputTokens > 0u)
    pstSlot->u64LastRawOut = pstEv->u64OutputTokens;
  if (pstEv->u64CacheReadTokens > 0u)
    pstSlot->u64LastRawCacheRead = pstEv->u64CacheReadTokens;
  if (pstEv->u64CacheCreateTokens > 0u)
  {
    pstSlot->u64LastRawCacheCreate = pstEv->u64CacheCreateTokens;
  }
  if (pstEv->u64ReasoningTokens > 0u)
    pstSlot->u64LastRawReasoning = pstEv->u64ReasoningTokens;
  if (pstEv->dCostUsd > 0.0)
    pstSlot->dLastCostUsd = pstEv->dCostUsd;
  pstSlot->bHasUsageThisTurn = DM_TRUE;
  bf_acp__tel_apply_usage_context(pstSlot, pstEv, bExplicitZeroWin);

  /* elapsed_ms */
  pstSlot->i64LastElapsedMs = bf_acp__tel_elapsed_ms(pstSlot, i64NowMono);
  pstEv->i64ElapsedMs = pstSlot->i64LastElapsedMs;

  /* ttft_ms：远端显式 > 0 优先，否则保留本地已打点真值 */
  if (pstEv->i64TtftMs > 0)
  {
    pstSlot->i64LastTtftMs = pstEv->i64TtftMs;
  }
  else if (pstSlot->i64LastTtftMs > 0)
  {
    pstEv->i64TtftMs = pstSlot->i64LastTtftMs;
  }

  /* cache_hit_rate：优先远端显式值；其次当本包同时携带新 input/cached 才重算，否则保留既有真值 */
  if (pstEv->dCacheHitRate > 0.0)
  {
    pstSlot->dLastCacheHitRate = pstEv->dCacheHitRate;
  }
  else if (pstSlot->dLastCacheHitRate > 0.0)
  {
    pstEv->dCacheHitRate = pstSlot->dLastCacheHitRate;
  }
  else
  {
    dCalcCache =
        bf_acp__tel_calc_cache_rate(pcVendor, pstSlot->u64LastRawIn, pstSlot->u64LastRawCacheRead,
                                    pstSlot->u64LastRawCacheCreate);
    if (dCalcCache > 0.0)
    {
      pstSlot->dLastCacheHitRate = dCalcCache;
      pstEv->dCacheHitRate = dCalcCache;
    }
  }

  /* output_tps：远端显式 > 0 优先，否则用真实 output_tokens 或估算字节数重算 */
  if (pstEv->dOutputTps > 0.0)
  {
    pstSlot->dLastOutputTps = bf_acp__tel_nonneg(pstEv->dOutputTps);
    pstEv->dOutputTps = pstSlot->dLastOutputTps;
  }
  else
  {
    dCalcTps = bf_acp__tel_calc_tps(pstSlot, pstSlot->u64LastRawOut, i64NowMono);
    if (dCalcTps > 0.0)
    {
      pstSlot->dLastOutputTps = dCalcTps;
      pstEv->dOutputTps = dCalcTps;
    }
    else if (pstSlot->dLastOutputTps > 0.0)
    {
      pstEv->dOutputTps = pstSlot->dLastOutputTps;
    }
  }

  /* 保证不抹零已有 token 字段 */
  if (0u == pstEv->u64InputTokens)
    pstEv->u64InputTokens = pstSlot->u64LastRawIn;
  if (0u == pstEv->u64OutputTokens)
    pstEv->u64OutputTokens = pstSlot->u64LastRawOut;
  if (0u == pstEv->u64CacheReadTokens)
    pstEv->u64CacheReadTokens = pstSlot->u64LastRawCacheRead;
}

static void bf_acp__telemetry_resolve_turn_context(dm_io bf_acp_slot_st *pstSlot,
                                                   dm_io bf_acp_update_ev_st *pstEv)
{
  /* BF-529: 权威 usage_update 最高优先；无权威事件时放开 claude 与工具轮次估算并按窗口防溢出 */
  if ((DM_TRUE == pstSlot->bHasContextThisTurn) && (pstSlot->u64LastUsedTokens > 0u))
  {
    pstEv->u64UsedTokens = pstSlot->u64LastUsedTokens;
    pstEv->bContextKnown = DM_TRUE;
    bf_acp__copy_str(pstEv->acContextSource, sizeof(pstEv->acContextSource),
                     ('\0' != pstSlot->acLastContextSource[0]) ? pstSlot->acLastContextSource
                                                               : "authoritative");
    return;
  }
  {
    const char *pcV = ('\0' != pstSlot->acVendor[0]) ? pstSlot->acVendor : pstEv->acVendor;
    uint64 u64Est = 0u;
    if (DM_TRUE == bf_acp__tel_is_split_cache_vendor(pcV))
    {
      u64Est = pstEv->u64InputTokens + pstEv->u64CacheReadTokens + pstEv->u64CacheCreateTokens;
    }
    else
    {
      u64Est = (pstEv->u64CacheReadTokens > pstEv->u64InputTokens) ? pstEv->u64CacheReadTokens
                                                                   : pstEv->u64InputTokens;
    }
    if ((u64Est > 0u) && ((0u == pstEv->u64ContextWindow) || (u64Est <= pstEv->u64ContextWindow)))
    {
      pstSlot->u64LastUsedTokens = u64Est;
      bf_acp__copy_str(pstSlot->acLastContextSource, sizeof(pstSlot->acLastContextSource),
                       "estimated");
      pstEv->u64UsedTokens = u64Est;
      pstEv->bContextKnown = DM_TRUE;
      bf_acp__copy_str(pstEv->acContextSource, sizeof(pstEv->acContextSource), "estimated");
    }
    else if ((u64Est > 0u) && (pstEv->u64ContextWindow > 0u) && (u64Est > pstEv->u64ContextWindow))
    {
      uint64 u64Use =
          (pstSlot->u64LastUsedTokens > 0u) ? pstSlot->u64LastUsedTokens : pstEv->u64ContextWindow;
      if (u64Use > pstEv->u64ContextWindow)
      {
        u64Use = pstEv->u64ContextWindow;
      }
      pstSlot->u64LastUsedTokens = u64Use;
      bf_acp__copy_str(pstSlot->acLastContextSource, sizeof(pstSlot->acLastContextSource),
                       "estimated");
      pstEv->u64UsedTokens = u64Use;
      pstEv->bContextKnown = DM_TRUE;
      bf_acp__copy_str(pstEv->acContextSource, sizeof(pstEv->acContextSource), "estimated");
    }
    else
    {
      pstEv->u64UsedTokens = pstSlot->u64LastUsedTokens;
      pstEv->bContextKnown = (pstSlot->u64LastUsedTokens > 0u) ? DM_TRUE : DM_FALSE;
      bf_acp__copy_str(pstEv->acContextSource, sizeof(pstEv->acContextSource),
                       ('\0' != pstSlot->acLastContextSource[0]) ? pstSlot->acLastContextSource
                                                                 : "none");
    }
  }
}

void bf_acp__telemetry_on_turn_done(dm_io bf_acp_slot_st *pstSlot, dm_io bf_acp_update_ev_st *pstEv)
{
  int64 i64NowMono = (int64)(uint64)bf_now_mono_ms();
  double dFinalTps = 0.0;
  double dFinalCache = 0.0;

  if ((NULL == pstSlot) || (NULL == pstEv))
  {
    return;
  }

  /* 刷新轮末最终 elapsed_ms 与思考耗时兜底 */
  pstSlot->i64LastElapsedMs = bf_acp__tel_elapsed_ms(pstSlot, i64NowMono);
  pstEv->i64ElapsedMs = pstSlot->i64LastElapsedMs;
  if ((pstSlot->uThinkingLen > 0u) && (pstSlot->i64ThinkingMs <= 0))
  {
    pstSlot->i64ThinkingMs = (pstSlot->i64LastElapsedMs > 0) ? pstSlot->i64LastElapsedMs : 1;
  }

  /* 保留或回填 token 明细与上下文窗口，不把已算出的值清零；BF-689 轮末优先用累计计费差分 */
  bf_acp__billing_apply_to_turn_ev(pstSlot, pstEv);
  if (0u == pstEv->u64InputTokens)
    pstEv->u64InputTokens = pstSlot->u64LastRawIn;
  if (0u == pstEv->u64OutputTokens)
    pstEv->u64OutputTokens = pstSlot->u64LastRawOut;
  if (0u == pstEv->u64CacheReadTokens)
    pstEv->u64CacheReadTokens = pstSlot->u64LastRawCacheRead;
  if (0u == pstEv->u64CacheCreateTokens)
  {
    pstEv->u64CacheCreateTokens = pstSlot->u64LastRawCacheCreate;
  }
  if (0u == pstEv->u64ReasoningTokens)
    pstEv->u64ReasoningTokens = pstSlot->u64LastRawReasoning;
  if (0u == pstSlot->u64LastContextWindow)
  {
    pstSlot->u64NativeContextWindow = 0u;
  }
  if (pstSlot->u64NativeContextWindow > 0u)
  {
    pstEv->u64ContextWindow = pstSlot->u64NativeContextWindow;
    pstSlot->u64LastContextWindow = pstSlot->u64NativeContextWindow;
  }
  else if (0u == pstEv->u64ContextWindow)
  {
    pstEv->u64ContextWindow = pstSlot->u64LastContextWindow;
  }
  if (0u == pstEv->u64ContextWindow)
  {
    const char *pcV = ('\0' != pstSlot->acVendor[0]) ? pstSlot->acVendor : pstEv->acVendor;
    const char *pcM = ('\0' != pstSlot->acModel[0]) ? pstSlot->acModel : pstEv->acModel;
    uint32 u32Win = catalog_resolve_context_window(pcV, pcM);
    if (u32Win > 0u)
    {
      pstEv->u64ContextWindow = (uint64)u32Win;
      pstSlot->u64LastContextWindow = (uint64)u32Win;
    }
  }
  bf_acp__telemetry_resolve_turn_context(pstSlot, pstEv);

  /* ttft_ms */
  if (pstEv->i64TtftMs <= 0)
  {
    pstEv->i64TtftMs = pstSlot->i64LastTtftMs;
  }
  else
  {
    pstSlot->i64LastTtftMs = pstEv->i64TtftMs;
  }

  /* 封口未结算的活跃生成段与工具等待段 */
  if ((DM_TRUE == pstSlot->bGenActive) && (pstSlot->i64GenSegStartMonoMs > 0) &&
      (i64NowMono > pstSlot->i64GenSegStartMonoMs))
  {
    pstSlot->i64ActiveGenMs += (i64NowMono - pstSlot->i64GenSegStartMonoMs);
  }
  pstSlot->bGenActive = DM_FALSE;
  pstSlot->i64GenSegStartMonoMs = 0;
  if ((pstSlot->i64ToolWaitStartMonoMs > 0) && (i64NowMono > pstSlot->i64ToolWaitStartMonoMs))
  {
    pstSlot->i64ToolExecMs += (i64NowMono - pstSlot->i64ToolWaitStartMonoMs);
  }
  pstSlot->i64ToolWaitStartMonoMs = 0;
  pstSlot->i64TurnDoneMonoMs = i64NowMono;
  pstSlot->i64ActiveGenMs = bf_acp__tel_current_active_gen_ms(pstSlot, i64NowMono);

  /* output_tps：仅当本轮有真实模型有效输出才以真值/估算刷新，否则保持 0.0 */
  if ((pstSlot->i64FirstChunkMonoMs > 0) || (DM_TRUE == pstSlot->bHasFirstOutput))
  {
    if (pstSlot->u64LastRawOut > 0u)
    {
      dFinalTps = bf_acp__tel_calc_tps(pstSlot, pstSlot->u64LastRawOut, i64NowMono);
    }
    else if (pstSlot->u64StreamOutBytes > 0u)
    {
      dFinalTps = bf_acp__tel_calc_tps(pstSlot, 0u, i64NowMono);
    }
    if (dFinalTps > 0.0)
    {
      pstSlot->dLastOutputTps = dFinalTps;
    }
  }
  else
  {
    pstSlot->dLastOutputTps = 0.0;
  }
  pstEv->dOutputTps = pstSlot->dLastOutputTps;

  /* cache_hit_rate：轮末按厂商分列/包含口径刷新，不归零 */
  {
    const char *pcVendor = ('\0' != pstSlot->acVendor[0]) ? pstSlot->acVendor : pstEv->acVendor;
    dFinalCache = bf_acp__tel_calc_cache_rate(
        pcVendor, pstEv->u64InputTokens, pstEv->u64CacheReadTokens, pstEv->u64CacheCreateTokens);
  }
  if (dFinalCache > 0.0)
  {
    pstSlot->dLastCacheHitRate = dFinalCache;
  }
  pstEv->dCacheHitRate = pstSlot->dLastCacheHitRate;

  /* 轮末向 TOPIC_TURN_METRIC 下发完整最终遥测（水位热切由上层 runner 结案后统一触发） */
  bf_acp__telemetry_emit_turn_metric(pstSlot, pstEv, DM_FALSE);
  bf_acp__runner_on_usage_metric(pstSlot, pstEv);
}

void bf_acp__telemetry_on_compaction_done(dm_io bf_acp_slot_st *pstSlot,
                                          dm_in uint64 u64AfterTokens)
{
  bf_acp_update_ev_st stEv;

  if (NULL == pstSlot)
  {
    return;
  }
  pstSlot->u64LastUsedTokens = u64AfterTokens;
  pstSlot->bHasContextThisTurn = DM_TRUE;
  bf_acp__copy_str(pstSlot->acLastContextSource, sizeof(pstSlot->acLastContextSource), "compacted");
  pstSlot->u32WatermarkPct = 0u;
  pstSlot->u32WatermarkLevel = 0u;
  pstSlot->bWatermarkWarned = DM_FALSE;
  pstSlot->bWatermarkHandoffPending = DM_FALSE;
  pstSlot->bWatermarkHandoffDone = DM_FALSE;

  bf_acp__fill_ev_slot_ctx(pstSlot, &stEv);
  stEv.eKind = BF_ACP_U_USAGE;
  stEv.u64UsedTokens = u64AfterTokens;
  stEv.u64ContextWindow = pstSlot->u64LastContextWindow;
  stEv.bContextKnown = DM_TRUE;
  bf_acp__copy_str(stEv.acContextSource, sizeof(stEv.acContextSource), "compacted");
  bf_acp__telemetry_emit_turn_metric(pstSlot, &stEv, DM_FALSE);
  bf_acp__runner_on_usage_metric(pstSlot, &stEv);
}

void bf_acp__telemetry_on_handshake_usage(dm_io bf_acp_slot_st *pstSlot,
                                          dm_in const dm_json_val_t *pstRoot)
{
  int64 i64Used = -1;
  int64 i64Size = -1;

  if ((NULL == pstSlot) || (NULL == pstRoot))
  {
    return;
  }
  i64Used = dm_json_int(pstRoot, "/params/update/used", -1);
  if (i64Used < 0)
  {
    i64Used = dm_json_int(pstRoot, "/params/used", -1);
  }
  i64Size = dm_json_int(pstRoot, "/params/update/size", -1);
  if (i64Size < 0)
  {
    i64Size = dm_json_int(pstRoot, "/params/size", -1);
  }
  if (i64Used > 0)
  {
    pstSlot->u64LastUsedTokens = (uint64)i64Used;
    bf_acp__copy_str(pstSlot->acLastContextSource, sizeof(pstSlot->acLastContextSource),
                     "authoritative");
  }
  if (i64Size > 0)
  {
    pstSlot->u64LastContextWindow = (uint64)i64Size;
  }
}

static uint64 bf_acp__tel_u64_pair(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcA,
                                   dm_in const char *pcB, dm_in uint64 u64Def)
{
  int64 i64V = dm_json_int(pstRoot, pcA, -1);
  if ((i64V < 0) && (NULL != pcB))
  {
    i64V = dm_json_int(pstRoot, pcB, -1);
  }
  return (i64V >= 0) ? (uint64)i64V : u64Def;
}

void bf_acp__parse_usage_update(dm_io bf_acp_slot_st *pstSlot, dm_in const dm_json_val_t *pstRoot,
                                dm_io bf_acp_update_ev_st *pstOut)
{
  uint64 u64Used = bf_acp__tel_u64_pair(pstRoot, "/params/update/used", "/params/used", 0u);
  int64 i64RawSize = dm_json_int(pstRoot, "/params/update/size", -1);
  bool_t bExplicitZeroWin = DM_FALSE;
  uint64 u64Size = 0u;
  uint32 u32Pct = 0u;
  int64 i64ExpIn = dm_json_int(pstRoot, "/params/update/inputTokens", -1);

  if (i64RawSize < 0)
  {
    i64RawSize = dm_json_int(pstRoot, "/params/size", -1);
  }
  bExplicitZeroWin = (0 == i64RawSize) ? DM_TRUE : DM_FALSE;
  u64Size = (i64RawSize > 0) ? (uint64)i64RawSize : 0u;
  if (u64Size > 0u)
  {
    uint64 u64Calc = (u64Used >= u64Size) ? 100u : ((u64Used * 100u) / u64Size);
    u32Pct = (uint32)((u64Calc > 100u) ? 100u : u64Calc);
  }
  pstOut->eKind = BF_ACP_U_USAGE;
  pstOut->u64UsedTokens = u64Used;
  pstOut->u64ContextWindow = u64Size;
  pstOut->u32ContextPct = u32Pct;
  pstOut->bExplicitZeroWin = bExplicitZeroWin;
  if (i64ExpIn < 0)
  {
    i64ExpIn = dm_json_int(pstRoot, "/params/update/input_tokens", -1);
  }
  pstOut->u64InputTokens = (i64ExpIn >= 0) ? (uint64)i64ExpIn : 0u;
  pstOut->u64OutputTokens = bf_acp__tel_u64_pair(pstRoot, "/params/update/outputTokens",
                                                 "/params/update/output_tokens", 0u);
  pstOut->u64CacheReadTokens = bf_acp__tel_u64_pair(pstRoot, "/params/update/cacheReadTokens",
                                                    "/params/update/cache_read_tokens", 0u);
  if (0u == pstOut->u64CacheReadTokens)
  {
    pstOut->u64CacheReadTokens = bf_acp__tel_u64_pair(pstRoot, "/params/update/cachedInputTokens",
                                                      "/params/update/cached_input_tokens", 0u);
  }
  if (0u == pstOut->u64CacheReadTokens)
  {
    pstOut->u64CacheReadTokens = bf_acp__tel_u64_pair(pstRoot, "/params/update/cachedReadTokens",
                                                      "/params/update/cache_read_input_tokens", 0u);
  }
  pstOut->u64CacheCreateTokens = bf_acp__tel_u64_pair(pstRoot, "/params/update/cacheCreateTokens",
                                                      "/params/update/cache_create_tokens", 0u);
  if (0u == pstOut->u64CacheCreateTokens)
  {
    pstOut->u64CacheCreateTokens =
        bf_acp__tel_u64_pair(pstRoot, "/params/update/cache_creation_input_tokens", NULL, 0u);
  }
  pstOut->u64ReasoningTokens = bf_acp__tel_u64_pair(pstRoot, "/params/update/reasoningTokens",
                                                    "/params/update/reasoning_tokens", 0u);
  pstOut->dCostUsd = bf_acp__tel_nonneg(dm_json_double(pstRoot, "/params/update/costUsd", 0.0));
  if (pstOut->dCostUsd <= 0.0)
  {
    pstOut->dCostUsd =
        bf_acp__tel_nonneg(dm_json_double(pstRoot, "/params/update/cost/amount", 0.0));
  }
  pstOut->dOutputTps = bf_acp__tel_nonneg(dm_json_double(pstRoot, "/params/update/outputTps", 0.0));
  pstOut->dCacheHitRate =
      bf_acp__tel_nonneg(dm_json_double(pstRoot, "/params/update/cacheHitRate", 0.0));
  pstOut->i64TtftMs = dm_json_int(pstRoot, "/params/update/ttftMs", 0);
  if (pstOut->i64TtftMs < 0)
  {
    pstOut->i64TtftMs = 0;
  }
  bf_acp__telemetry_on_usage_update(pstSlot, pstOut, bExplicitZeroWin);
}

void bf_acp__runner_on_usage_metric(dm_in const bf_acp_slot_st *pstSlot,
                                    dm_in const bf_acp_update_ev_st *pstEv)
{
  char acOriginDev[64];
  int64 i64OriginTurn = 0;
  int64 i64OriginConv = 0;
  int64 i64OriginBot = 0;
  uint64 u64Used = 0u;
  uint64 u64Win = 0u;
  uint32 u32Pct = 0u;
  const char *pcSrc = "none";
  char acJson[640];

  if ((NULL == pstSlot) || (NULL == pstEv) || (NULL == g_stAcpMgr.stHooks.pfRemoteStream))
  {
    return;
  }
  if (DM_FALSE == bf_acp__runner_get_remote_origin(pstSlot->u32SlotID, acOriginDev,
                                                   sizeof(acOriginDev), &i64OriginTurn,
                                                   &i64OriginConv, &i64OriginBot))
  {
    return;
  }
  u64Used =
      ((DM_TRUE == pstEv->bContextKnown) && (0 == strcmp(pstEv->acContextSource, "compacted")))
          ? pstEv->u64UsedTokens
          : ((pstEv->u64UsedTokens > 0u) ? pstEv->u64UsedTokens : pstSlot->u64LastUsedTokens);
  if (DM_FALSE == pstEv->bExplicitZeroWin)
  {
    u64Win =
        (pstEv->u64ContextWindow > 0u) ? pstEv->u64ContextWindow : pstSlot->u64LastContextWindow;
    if (0u == u64Win)
    {
      u64Win = (uint64)catalog_resolve_context_window(pstSlot->acVendor, pstSlot->acModel);
    }
    if (u64Win > 0u)
    {
      uint64 u64Raw = (u64Used * 100u) / u64Win;
      u32Pct = (u64Raw > 100u) ? 100u : (uint32)u64Raw;
    }
  }
  if ('\0' != pstEv->acContextSource[0])
  {
    pcSrc = pstEv->acContextSource;
  }
  else if ('\0' != pstSlot->acLastContextSource[0])
  {
    pcSrc = pstSlot->acLastContextSource;
  }
  (void)snprintf(
      acJson, sizeof(acJson),
      "{\"kind\":\"ACP_U_USAGE\",\"conv_id\":%lld,\"bot_id\":%lld,\"turn_id\":%lld,"
      "\"used_tokens\":%llu,\"context_window\":%llu,\"pct\":%u,\"context_known\":%s,"
      "\"context_source\":\"%s\",\"ttft_ms\":%lld,\"output_tps\":%.2f,\"cache_hit_rate\":%.4f,"
      "\"elapsed_ms\":%lld,\"input_tokens\":%llu,\"output_tokens\":%llu,"
      "\"cached_input_tokens\":%llu}",
      (long long)i64OriginConv, (long long)i64OriginBot, (long long)i64OriginTurn,
      (unsigned long long)u64Used, (unsigned long long)u64Win, u32Pct,
      (DM_TRUE == pstEv->bContextKnown) ? "true" : "false", pcSrc,
      (long long)((pstEv->i64TtftMs >= 0) ? pstEv->i64TtftMs : 0),
      bf_acp__tel_nonneg(pstEv->dOutputTps), bf_acp__tel_clamp_rate(pstEv->dCacheHitRate),
      (long long)((pstEv->i64ElapsedMs >= 0) ? pstEv->i64ElapsedMs : 0),
      (unsigned long long)pstEv->u64InputTokens, (unsigned long long)pstEv->u64OutputTokens,
      (unsigned long long)pstEv->u64CacheReadTokens);
  g_stAcpMgr.stHooks.pfRemoteStream(acOriginDev, i64OriginTurn, i64OriginConv, i64OriginBot,
                                    "acp.usage", acJson, strlen(acJson), g_stAcpMgr.stHooks.pvUser);
}

void bf_acp__telemetry_emit_chunk_push(dm_in const bf_acp_slot_st *pstSlot,
                                       dm_in const bf_acp_update_ev_st *pstEv,
                                       dm_in bool_t bIsThought)
{
  static uint64 s_u64TelDeltaSeq = 0u;
  char *pcPush = NULL;
  size_t uPLen = 0u;
  size_t uPCap = 0u;
  char acHead[640];
  int64 i64StartMs = (NULL != pstSlot) ? pstSlot->i64TurnStartMs : 0;
  int64 i64Elapsed = (NULL != pstEv && pstEv->i64ElapsedMs >= 0) ? pstEv->i64ElapsedMs : 0;
  uint32 u32BlkSeq = bf_acp__stream_state_last_seq(pstSlot);
  const char *pcDk = (DM_TRUE == bIsThought) ? "thinking" : "text";
  uint64 u64Seq = ++s_u64TelDeltaSeq;

  if (NULL == pstEv)
    return;
  (void)snprintf(
      acHead, sizeof(acHead),
      "{\"event\":\"turn_delta\",\"delta_kind\":\"%s\",\"step_kind\":\"%s\",\"seq\":%llu,"
      "\"turn_id\":%lld,\"bot_id\":%lld,\"conv_id\":%lld,\"msg_id\":%lld,\"conv_seq\":%lld,"
      "\"block_idx\":%u,\"block_seq\":%u,\"started_at_ms\":%lld,\"elapsed_ms\":%lld,\"ms\":%lld,"
      "\"server_now_ms\":%lld,\"telemetry\":{\"ttft_ms\":%lld,\"output_tps\":%.2f,"
      "\"cache_hit_rate\":%.4f,\"elapsed_ms\":%lld,\"input_tokens\":%llu,\"output_tokens\":%llu,"
      "\"cached_tokens\":%llu,\"prompt_tokens\":%llu,\"completion_tokens\":%llu,"
      "\"total_tokens\":%llu},\"text\":",
      pcDk, pcDk, (unsigned long long)u64Seq, (long long)pstEv->i64TurnID,
      (long long)pstEv->i64BotID, (long long)pstEv->i64ConvID, (long long)pstEv->i64MsgID,
      (long long)pstEv->i64ConvSeq, (unsigned)u32BlkSeq, (unsigned)u32BlkSeq, (long long)i64StartMs,
      (long long)i64Elapsed, (long long)i64Elapsed, (long long)bf_now_utc_ms(),
      (long long)((pstEv->i64TtftMs >= 0) ? pstEv->i64TtftMs : 0),
      bf_acp__tel_nonneg(pstEv->dOutputTps), bf_acp__tel_clamp_rate(pstEv->dCacheHitRate),
      (long long)i64Elapsed, (unsigned long long)pstEv->u64InputTokens,
      (unsigned long long)pstEv->u64OutputTokens, (unsigned long long)pstEv->u64CacheReadTokens,
      (unsigned long long)pstEv->u64InputTokens, (unsigned long long)pstEv->u64OutputTokens,
      (unsigned long long)(pstEv->u64InputTokens + pstEv->u64OutputTokens));
  if ((DM_OK == bf_acp__sb_append_cstr(&pcPush, &uPLen, &uPCap, acHead)) &&
      (DM_OK == bf_acp__sb_append_json_str(&pcPush, &uPLen, &uPCap, pstEv->acText)))
  {
    const bf_acp_turn_runner_st *pstRun =
        (NULL != pstSlot) ? bf_acp__runner_find_by_slot(pstSlot->u32SlotID) : NULL;
    const char *pcTurnUid = ((NULL != pstRun) && ('\0' != pstRun->acTurnUID[0]))
                                ? pstRun->acTurnUID
                                : ((NULL != pstSlot) ? pstSlot->acTurnUID : "");
    int iOk = DM_OK;
    if ('\0' != pcTurnUid[0])
    {
      iOk = bf_acp__sb_append_cstr(&pcPush, &uPLen, &uPCap, ",\"turn_uid\":");
      if (DM_OK == iOk)
        iOk = bf_acp__sb_append_json_str(&pcPush, &uPLen, &uPCap, pcTurnUid);
    }
    if ((DM_OK == iOk) && (NULL != pstRun) && ('\0' != pstRun->acBotUID[0]))
    {
      iOk = bf_acp__sb_append_cstr(&pcPush, &uPLen, &uPCap, ",\"bot_uid\":");
      if (DM_OK == iOk)
        iOk = bf_acp__sb_append_json_str(&pcPush, &uPLen, &uPCap, pstRun->acBotUID);
    }
    if ((DM_OK == iOk) && (NULL != pstRun) && ('\0' != pstRun->acConvUID[0]))
    {
      iOk = bf_acp__sb_append_cstr(&pcPush, &uPLen, &uPCap, ",\"conv_uid\":");
      if (DM_OK == iOk)
        iOk = bf_acp__sb_append_json_str(&pcPush, &uPLen, &uPCap, pstRun->acConvUID);
    }
    if ((DM_OK == iOk) && (NULL != pstRun) && ('\0' != pstRun->acMsgUID[0]))
    {
      iOk = bf_acp__sb_append_cstr(&pcPush, &uPLen, &uPCap, ",\"msg_uid\":");
      if (DM_OK == iOk)
        iOk = bf_acp__sb_append_json_str(&pcPush, &uPLen, &uPCap, pstRun->acMsgUID);
    }
    if ((DM_OK == iOk) && (DM_OK == bf_acp__sb_append_cstr(&pcPush, &uPLen, &uPCap, "}")))
    {
      (void)push_emit((uint16)BF_TOPIC_TURN_STREAM, "turn_delta", pcPush, (uint32)uPLen);
    }
  }
  dm_free_tag(pcPush);
}

static uint64 bf_acp__tel_calc_uncached_input(dm_in const char *pcVendor, dm_in uint64 u64RawIn,
                                              dm_in uint64 u64CacheRead)
{
  const bf_cat_vendor_st *pstV = (NULL != pcVendor) ? bf_cat_vendor_by_id(pcVendor) : NULL;
  if ((NULL != pstV) && (DM_TRUE == pstV->bInputIncludesCache))
  {
    return (u64RawIn >= u64CacheRead) ? (u64RawIn - u64CacheRead) : 0u;
  }
  return u64RawIn;
}

void bf_acp__telemetry_format_usage_json(dm_in const bf_acp_slot_st *pstSlot,
                                         dm_in const bf_acp_update_ev_st *pstEv, dm_out char *pcOut,
                                         dm_in size_t uCap)
{
  uint64 u64Used = 0u;
  uint64 u64Win = 0u;
  const char *pcSrc = "none";
  const char *pcVendor = "";
  uint64 u64In = 0u;
  uint64 u64UncachedIn = 0u;
  uint64 u64Out = 0u;
  uint64 u64CacheRead = 0u;
  uint64 u64CacheCreate = 0u;
  int64 i64Ttft = 0;
  int64 i64Elapsed = 0;
  int64 i64ActiveGen = 0;
  int64 i64ToolExec = 0;
  int64 i64RefMono = ((NULL != pstSlot) && (pstSlot->i64TurnDoneMonoMs > 0))
                         ? pstSlot->i64TurnDoneMonoMs
                         : (int64)(uint64)bf_now_mono_ms();
  double dTps = 0.0;
  double dCache = 0.0;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  if (NULL != pstSlot)
  {
    bf_acp_billing_counters_st stBill;
    bool_t bHasBill = bf_acp__billing_resolve_turn(pstSlot, &stBill);
    u64Used = pstSlot->u64LastUsedTokens;
    u64Win = ((pstSlot->u64LastContextWindow > 0u) && (pstSlot->u64NativeContextWindow > 0u))
                 ? pstSlot->u64NativeContextWindow
                 : pstSlot->u64LastContextWindow;
    if ('\0' != pstSlot->acLastContextSource[0])
    {
      pcSrc = pstSlot->acLastContextSource;
    }
    if ('\0' != pstSlot->acVendor[0])
    {
      pcVendor = pstSlot->acVendor;
    }
    u64In = stBill.u64In;
    u64Out = stBill.u64Out;
    u64CacheRead = stBill.u64CacheRead;
    u64CacheCreate = stBill.u64CacheCreate;
    i64Ttft = pstSlot->i64LastTtftMs;
    i64Elapsed = pstSlot->i64LastElapsedMs;
    i64ActiveGen = bf_acp__tel_current_active_gen_ms(pstSlot, i64RefMono);
    i64ToolExec = bf_acp__tel_current_tool_exec_ms(pstSlot, i64RefMono);
    dTps = pstSlot->dLastOutputTps;
    dCache = (DM_TRUE == bHasBill)
                 ? bf_acp__tel_calc_cache_rate(pcVendor, u64In, u64CacheRead, u64CacheCreate)
                 : pstSlot->dLastCacheHitRate;
  }
  if (NULL != pstEv)
  {
    if (('\0' == pcVendor[0]) && ('\0' != pstEv->acVendor[0]))
      pcVendor = pstEv->acVendor;
    if (pstEv->u64UsedTokens > 0u)
      u64Used = pstEv->u64UsedTokens;
    if (pstEv->u64ContextWindow > 0u)
      u64Win = pstEv->u64ContextWindow;
    if ('\0' != pstEv->acContextSource[0])
      pcSrc = pstEv->acContextSource;
    if (pstEv->u64InputTokens > 0u)
      u64In = pstEv->u64InputTokens;
    if (pstEv->u64OutputTokens > 0u)
      u64Out = pstEv->u64OutputTokens;
    if (pstEv->u64CacheReadTokens > 0u)
      u64CacheRead = pstEv->u64CacheReadTokens;
    if (pstEv->u64CacheCreateTokens > 0u)
      u64CacheCreate = pstEv->u64CacheCreateTokens;
    if (pstEv->i64TtftMs > 0)
      i64Ttft = pstEv->i64TtftMs;
    if (pstEv->i64ElapsedMs > 0)
      i64Elapsed = pstEv->i64ElapsedMs;
    if (pstEv->dOutputTps > 0.0)
      dTps = pstEv->dOutputTps;
    if (pstEv->dCacheHitRate > 0.0)
      dCache = pstEv->dCacheHitRate;
  }
  u64UncachedIn = bf_acp__tel_calc_uncached_input(pcVendor, u64In, u64CacheRead);
  (void)snprintf(pcOut, uCap,
                 "{\"usage_schema_v\":2,\"used_tokens\":%llu,\"context_window\":%llu,"
                 "\"context_source\":\"%s\",\"input_tokens\":%llu,\"uncached_input_tokens\":%llu,"
                 "\"output_tokens\":%llu,\"cached_input_tokens\":%llu,\"cache_read_tokens\":%llu,"
                 "\"cache_create_tokens\":%llu,\"ttft_ms\":%lld,\"output_tps\":%.2f,"
                 "\"cache_hit_rate\":%.4f,\"elapsed_ms\":%lld,\"active_gen_ms\":%lld,"
                 "\"tool_exec_ms\":%lld}",
                 (unsigned long long)u64Used, (unsigned long long)u64Win, pcSrc,
                 (unsigned long long)u64In, (unsigned long long)u64UncachedIn,
                 (unsigned long long)u64Out, (unsigned long long)u64CacheRead,
                 (unsigned long long)u64CacheRead, (unsigned long long)u64CacheCreate,
                 (long long)((i64Ttft >= 0) ? i64Ttft : 0), bf_acp__tel_nonneg(dTps),
                 bf_acp__tel_clamp_rate(dCache), (long long)((i64Elapsed >= 0) ? i64Elapsed : 0),
                 (long long)((i64ActiveGen >= 0) ? i64ActiveGen : 0),
                 (long long)((i64ToolExec >= 0) ? i64ToolExec : 0));
  bf_acp__billing_append_summary_json(pstSlot, u64Used, u64Win, u64In, u64Out, u64CacheRead,
                                      u64CacheCreate, pcOut, uCap);
}
