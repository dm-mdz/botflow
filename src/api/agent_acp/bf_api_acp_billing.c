/**
 ******************************************************************************
 * @file    bf_api_acp_billing.c
 * @brief   BF-689 Codex 多调用累计计费账本与窗口快照分离引擎：
 *          - 窗口快照（used_tokens / context_window）严格取自 tokenUsage.last；
 *          - 轮次计费账本（acct_usage / turn summary）严格取自单调 tokenUsage.total 差分，
 *            支持重复事件幂等、跨线程/进程重启/压缩回绕防下溢及单调用厂商无损回退。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.billing"

#include "bf_api_acp_priv.h"

#include <stdio.h>
#include <string.h>

static bool_t bf_acp__bill_counters_equal(dm_in const bf_acp_billing_counters_st *pstA,
                                          dm_in const bf_acp_billing_counters_st *pstB)
{
  return ((pstA->u64In == pstB->u64In) && (pstA->u64CacheRead == pstB->u64CacheRead) &&
          (pstA->u64CacheCreate == pstB->u64CacheCreate) && (pstA->u64Out == pstB->u64Out) &&
          (pstA->u64Reasoning == pstB->u64Reasoning) && (pstA->u64Total == pstB->u64Total))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf_acp__bill_counters_nonzero(dm_in const bf_acp_billing_counters_st *pstC)
{
  return ((pstC->u64In > 0u) || (pstC->u64Out > 0u) || (pstC->u64CacheRead > 0u) ||
          (pstC->u64CacheCreate > 0u) || (pstC->u64Reasoning > 0u) || (pstC->u64Total > 0u))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf_acp__bill_detect_reset(dm_in const bf_acp_billing_counters_st *pstPrev,
                                        dm_in const bf_acp_billing_counters_st *pstCur)
{
  if ((pstCur->u64In < pstPrev->u64In) || (pstCur->u64Out < pstPrev->u64Out) ||
      (pstCur->u64CacheRead < pstPrev->u64CacheRead) ||
      (pstCur->u64CacheCreate < pstPrev->u64CacheCreate) ||
      (pstCur->u64Reasoning < pstPrev->u64Reasoning))
  {
    return DM_TRUE;
  }
  if ((pstCur->u64Total > 0u) && (pstCur->u64Total < pstPrev->u64Total))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static void bf_acp__bill_accum_delta(dm_io bf_acp_billing_counters_st *pstDst,
                                     dm_in const bf_acp_billing_counters_st *pstDelta)
{
  pstDst->u64In += pstDelta->u64In;
  pstDst->u64CacheRead += pstDelta->u64CacheRead;
  pstDst->u64CacheCreate += pstDelta->u64CacheCreate;
  pstDst->u64Out += pstDelta->u64Out;
  pstDst->u64Reasoning += pstDelta->u64Reasoning;
  pstDst->u64Total += pstDelta->u64Total;
}

void bf_acp__billing_reset_thread(dm_io bf_acp_slot_st *pstSlot)
{
  if (NULL == pstSlot)
  {
    return;
  }
  memset(&pstSlot->stBilling, 0, sizeof(pstSlot->stBilling));
}

void bf_acp__billing_on_turn_start(dm_io bf_acp_slot_st *pstSlot)
{
  if (NULL == pstSlot)
  {
    return;
  }
  memset(&pstSlot->stBilling.stTurnDelta, 0, sizeof(pstSlot->stBilling.stTurnDelta));
  pstSlot->stBilling.bHasTurnDelta = DM_FALSE;
  pstSlot->stBilling.u32TurnBillEvents = 0u;
}

void bf_acp__billing_ingest_total(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcThreadID,
                                  dm_in const bf_acp_billing_counters_st *pstCurTotal)
{
  bf_acp_billing_state_st *pstB = NULL;
  bf_acp_billing_counters_st stDelta;
  const char *pcEffTid = NULL;
  bool_t bThreadChanged = DM_FALSE;

  if ((NULL == pstSlot) || (NULL == pstCurTotal))
  {
    return;
  }
  if (DM_FALSE == bf_acp__bill_counters_nonzero(pstCurTotal))
  {
    return;
  }
  pstB = &pstSlot->stBilling;
  pcEffTid =
      ((NULL != pcThreadID) && ('\0' != pcThreadID[0])) ? pcThreadID : pstSlot->acNativeSessID;
  if (NULL == pcEffTid)
  {
    pcEffTid = "";
  }

  /* 非活跃轮次（握手/恢复/空闲通知）仅更新基线水位，不记入当前轮次计费差分 */
  if (0u == pstSlot->u32ActiveTurns)
  {
    pstB->bHasThreadBase = DM_TRUE;
    bf_acp__copy_str(pstB->acThreadID, sizeof(pstB->acThreadID), pcEffTid);
    pstB->stPrevTotal = *pstCurTotal;
    return;
  }

  bThreadChanged = ((DM_TRUE == pstB->bHasThreadBase) && ('\0' != pcEffTid[0]) &&
                    ('\0' != pstB->acThreadID[0]) && (0 != strcmp(pstB->acThreadID, pcEffTid)))
                       ? DM_TRUE
                       : DM_FALSE;

  memset(&stDelta, 0, sizeof(stDelta));
  if ((DM_FALSE == pstB->bHasThreadBase) || (DM_TRUE == bThreadChanged))
  {
    stDelta = *pstCurTotal;
    pstB->bHasThreadBase = DM_TRUE;
    bf_acp__copy_str(pstB->acThreadID, sizeof(pstB->acThreadID), pcEffTid);
    pstB->stPrevTotal = *pstCurTotal;
  }
  else if (DM_TRUE == bf_acp__bill_counters_equal(&pstB->stPrevTotal, pstCurTotal))
  {
    /* 重复相同的 total 快照：严格幂等，delta == 0 */
    return;
  }
  else if (DM_TRUE == bf_acp__bill_detect_reset(&pstB->stPrevTotal, pstCurTotal))
  {
    /* 进程重启 / 会话重置 / 压缩回绕：零下溢，以 cur 作为新起算增量并重置基线 */
    stDelta = *pstCurTotal;
    pstB->stPrevTotal = *pstCurTotal;
  }
  else
  {
    stDelta.u64In = pstCurTotal->u64In - pstB->stPrevTotal.u64In;
    stDelta.u64CacheRead = pstCurTotal->u64CacheRead - pstB->stPrevTotal.u64CacheRead;
    stDelta.u64CacheCreate = pstCurTotal->u64CacheCreate - pstB->stPrevTotal.u64CacheCreate;
    stDelta.u64Out = pstCurTotal->u64Out - pstB->stPrevTotal.u64Out;
    stDelta.u64Reasoning = pstCurTotal->u64Reasoning - pstB->stPrevTotal.u64Reasoning;
    stDelta.u64Total = (pstCurTotal->u64Total >= pstB->stPrevTotal.u64Total)
                           ? (pstCurTotal->u64Total - pstB->stPrevTotal.u64Total)
                           : (stDelta.u64In + stDelta.u64Out);
    pstB->stPrevTotal = *pstCurTotal;
  }

  if (DM_TRUE == bf_acp__bill_counters_nonzero(&stDelta))
  {
    bf_acp__bill_accum_delta(&pstB->stTurnDelta, &stDelta);
    pstB->bHasTurnDelta = DM_TRUE;
    pstB->u32TurnBillEvents++;
    pstSlot->bHasUsageThisTurn = DM_TRUE;
  }
}

bool_t bf_acp__billing_resolve_turn(dm_in const bf_acp_slot_st *pstSlot,
                                    dm_out bf_acp_billing_counters_st *pstOut)
{
  if (NULL == pstOut)
  {
    return DM_FALSE;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  if (NULL == pstSlot)
  {
    return DM_FALSE;
  }
  if (DM_TRUE == pstSlot->stBilling.bHasTurnDelta)
  {
    *pstOut = pstSlot->stBilling.stTurnDelta;
    if (0u == pstOut->u64Total)
    {
      pstOut->u64Total = pstOut->u64In + pstOut->u64Out;
    }
    return DM_TRUE;
  }
  pstOut->u64In = pstSlot->u64LastRawIn;
  pstOut->u64CacheRead = pstSlot->u64LastRawCacheRead;
  pstOut->u64CacheCreate = pstSlot->u64LastRawCacheCreate;
  pstOut->u64Out = pstSlot->u64LastRawOut;
  pstOut->u64Reasoning = pstSlot->u64LastRawReasoning;
  pstOut->u64Total = pstOut->u64In + pstOut->u64Out;
  return DM_FALSE;
}

void bf_acp__billing_apply_to_usage_rec(dm_in const bf_acp_slot_st *pstSlot,
                                        dm_io bf_usage_turn_in_st *pstRec)
{
  bf_acp_billing_counters_st stBill;

  if ((NULL == pstSlot) || (NULL == pstRec))
  {
    return;
  }
  (void)bf_acp__billing_resolve_turn(pstSlot, &stBill);
  pstRec->i64RawInputTokens = (int64)stBill.u64In;
  pstRec->i64RawOutputTokens = (int64)stBill.u64Out;
  pstRec->i64RawCacheReadTokens = (int64)stBill.u64CacheRead;
  pstRec->i64RawCacheCreateTokens = (int64)stBill.u64CacheCreate;
  pstRec->i64RawReasoningTokens = (int64)stBill.u64Reasoning;
}

void bf_acp__billing_apply_to_turn_ev(dm_in const bf_acp_slot_st *pstSlot,
                                      dm_io bf_acp_update_ev_st *pstEv)
{
  bf_acp_billing_counters_st stBill;

  if ((NULL == pstSlot) || (NULL == pstEv))
  {
    return;
  }
  if (DM_TRUE == bf_acp__billing_resolve_turn(pstSlot, &stBill))
  {
    pstEv->u64InputTokens = stBill.u64In;
    pstEv->u64OutputTokens = stBill.u64Out;
    pstEv->u64CacheReadTokens = stBill.u64CacheRead;
    pstEv->u64CacheCreateTokens = stBill.u64CacheCreate;
    pstEv->u64ReasoningTokens = stBill.u64Reasoning;
  }
}

void bf_acp__billing_append_summary_json(dm_in const bf_acp_slot_st *pstSlot,
                                         dm_in uint64 u64UsedTokens, dm_in uint64 u64ContextWindow,
                                         dm_in uint64 u64BillIn, dm_in uint64 u64BillOut,
                                         dm_in uint64 u64BillCacheRead,
                                         dm_in uint64 u64BillCacheCreate, dm_io char *pcOut,
                                         dm_in size_t uCap)
{
  size_t uLen = 0u;
  uint64 u64Reason = 0u;
  uint32 u32Calls = 0u;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  uLen = strlen(pcOut);
  if ((0u == uLen) || ('}' != pcOut[uLen - 1u]))
  {
    return;
  }
  if (NULL != pstSlot)
  {
    bf_acp_billing_counters_st stBill;
    if (DM_TRUE == bf_acp__billing_resolve_turn(pstSlot, &stBill))
    {
      u64Reason = stBill.u64Reasoning;
      u32Calls = pstSlot->stBilling.u32TurnBillEvents;
    }
    else
    {
      u64Reason = pstSlot->u64LastRawReasoning;
      u32Calls = (DM_TRUE == pstSlot->bHasUsageThisTurn) ? 1u : 0u;
    }
  }
  (void)snprintf(pcOut + uLen - 1u, uCap - (uLen - 1u),
                 ",\"context\":{\"used\":%llu,\"window\":%llu},"
                 "\"billing\":{\"in\":%llu,\"out\":%llu,\"cache_read\":%llu,"
                 "\"cache_create\":%llu,\"reasoning\":%llu,\"calls\":%u}}",
                 (unsigned long long)u64UsedTokens, (unsigned long long)u64ContextWindow,
                 (unsigned long long)u64BillIn, (unsigned long long)u64BillOut,
                 (unsigned long long)u64BillCacheRead, (unsigned long long)u64BillCacheCreate,
                 (unsigned long long)u64Reason, (unsigned)u32Calls);
}
