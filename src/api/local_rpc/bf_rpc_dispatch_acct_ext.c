/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_acct_ext.c
 * @brief   L4 Local RPC 账号额度与逐轮用量扩展分发器（P0-1 / P0-2 / P1-4）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.acct"

#include "bf_rpc_priv.h"
#include "bf_rpc_proxy_quota.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <math.h>
#include <string.h>

static void bf__emit_acct_quota_with_info(dm_in const char *pcVendor,
                                          dm_in const bf_quota_info_st *pstQ,
                                          dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_usage_budget_cfg_st stDaily;
  bf_usage_budget_cfg_st stMonthly;
  double dDailySpent = 0.0;
  double dMonthlySpent = 0.0;
  int iDailyRc = DM_OK;
  int iMonthlyRc = DM_OK;
  bf_cat_probe_item_st astProbe[16];
  uint32 u32ProbeCnt = 0u;
  uint32 u32I = 0u;
  const bf_cat_probe_item_st *pstMatch = NULL;
  const char *pcEffVendor = "";
  bf_jbuf_st stB;

  memset(&stDaily, 0, sizeof(stDaily));
  memset(&stMonthly, 0, sizeof(stMonthly));
  iDailyRc = usage_budget_get("global", 0, "daily", &stDaily, &dDailySpent);
  iMonthlyRc = usage_budget_get("global", 0, "monthly", &stMonthly, &dMonthlySpent);
  u32ProbeCnt = catalog_probe_results_get(astProbe, 16u);

  for (u32I = 0u; u32I < u32ProbeCnt; u32I++)
  {
    if ((NULL != pcVendor) && ('\0' != pcVendor[0]))
    {
      if (0 == strcmp(astProbe[u32I].acVendorID, pcVendor))
      {
        pstMatch = &astProbe[u32I];
        break;
      }
    }
    else if ((NULL == pstMatch) || (DM_TRUE == astProbe[u32I].bAvailable))
    {
      pstMatch = &astProbe[u32I];
      if (DM_TRUE == astProbe[u32I].bAvailable)
      {
        break;
      }
    }
  }

  if ((NULL != pstQ) && ('\0' != pstQ->acVendor[0]))
  {
    pcEffVendor = pstQ->acVendor;
  }
  else if ((NULL != pcVendor) && ('\0' != pcVendor[0]))
  {
    pcEffVendor = pcVendor;
  }
  else if (NULL != pstMatch)
  {
    pcEffVendor = pstMatch->acVendorID;
  }

  bf__jbuf_init(&stB, 768u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_str(&stB, DM_FALSE, "device_id", g_stLocalRpc.acLocalDeviceID);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "offline", DM_FALSE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "vendor", pcEffVendor);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "supported",
                   ((NULL != pstQ) && (BF_ACCT_E_QUOTA_UNSUPPORTED != pstQ->iLastErr)) ? DM_TRUE
                                                                                       : DM_FALSE);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "valid", (NULL != pstQ) ? pstQ->bValid : DM_FALSE);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "stale", (NULL != pstQ) ? pstQ->bStale : DM_FALSE);
  if ((NULL != pstQ) && (DM_TRUE == pstQ->bValid) && isfinite(pstQ->dRemainingRatio) &&
      (pstQ->dRemainingRatio >= 0.0))
  {
    bf__jbuf_append(&stB, ",\"remaining_ratio\":");
    bf__jbuf_append_f64(&stB, pstQ->dRemainingRatio);
  }
  if ((NULL != pstQ) && (pstQ->i64ResetMs > 0))
  {
    bf__jbuf_kv_i64(&stB, DM_TRUE, "reset_ms", pstQ->i64ResetMs);
  }
  bf__jbuf_kv_str(&stB, DM_TRUE, "plan", (NULL != pstQ) ? pstQ->acPlan : "");
  if ((NULL != pstQ) && ('\0' != pstQ->acDataSource[0]))
  {
    bf__jbuf_kv_str(&stB, DM_TRUE, "data_source", pstQ->acDataSource);
  }
  bf__jbuf_kv_i64(&stB, DM_TRUE, "updated_ms", (NULL != pstQ) ? pstQ->i64UpdatedMs : 0);
  bf__jbuf_append(&stB, ",\"remaining_usd\":");
  bf__jbuf_append_f64(&stB, (NULL != pstQ) ? pstQ->dRemainingUsd : 0.0);
  bf__jbuf_append(&stB, ",\"used_usd\":");
  bf__jbuf_append_f64(&stB, (NULL != pstQ) ? pstQ->dUsedUsd : 0.0);
  bf__jbuf_append(&stB, ",\"limit_usd\":");
  bf__jbuf_append_f64(&stB, (NULL != pstQ) ? pstQ->dLimitUsd : 0.0);
  bf__jbuf_append(&stB, ",\"buckets\":[");
  if (NULL != pstQ)
  {
    uint32 u32Cnt =
        (pstQ->u32BucketCount <= BF_QUOTA_BUCKET_MAX) ? pstQ->u32BucketCount : BF_QUOTA_BUCKET_MAX;
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      const bf_quota_bucket_st *pstB = &pstQ->astBuckets[u32I];
      if (u32I > 0u)
      {
        bf__jbuf_append_n(&stB, ",", 1u);
      }
      bf__jbuf_append(&stB, "{");
      bf__jbuf_kv_str(&stB, DM_FALSE, "group", pstB->acGroup);
      bf__jbuf_kv_str(&stB, DM_TRUE, "window", pstB->acWindow);
      bf__jbuf_append(&stB, ",\"remaining_ratio\":");
      bf__jbuf_append_f64(&stB, pstB->dRemainingRatio);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "reset_ms", pstB->i64ResetMs);
      bf__jbuf_append(&stB, "}");
    }
  }
  bf__jbuf_append(&stB, "]");
  /* 保留既有预算与 CLI 兼容字段 */
  bf__jbuf_kv_str(&stB, DM_TRUE, "status",
                  ((NULL != pstMatch) && (DM_TRUE == pstMatch->bAvailable)) ? "ok" : "missing");
  bf__jbuf_kv_str(&stB, DM_TRUE, "cli_path", (NULL != pstMatch) ? pstMatch->acResolvedPath : "");
  bf__jbuf_kv_str(&stB, DM_TRUE, "version", (NULL != pstMatch) ? pstMatch->acVersion : "");
  bf__jbuf_kv_bool(&stB, DM_TRUE, "daily_enabled",
                   (DM_OK == iDailyRc) ? stDaily.bEnabled : DM_FALSE);
  bf__jbuf_append(&stB, ",\"daily_spent_usd\":");
  bf__jbuf_append_f64(&stB, dDailySpent);
  bf__jbuf_append(&stB, ",\"daily_warn_usd\":");
  bf__jbuf_append_f64(&stB, stDaily.dWarnUsd);
  bf__jbuf_append(&stB, ",\"daily_block_usd\":");
  bf__jbuf_append_f64(&stB, stDaily.dBlockUsd);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "monthly_enabled",
                   (DM_OK == iMonthlyRc) ? stMonthly.bEnabled : DM_FALSE);
  bf__jbuf_append(&stB, ",\"monthly_spent_usd\":");
  bf__jbuf_append_f64(&stB, dMonthlySpent);
  bf__jbuf_append(&stB, ",\"monthly_warn_usd\":");
  bf__jbuf_append_f64(&stB, stMonthly.dWarnUsd);
  bf__jbuf_append(&stB, ",\"monthly_block_usd\":");
  bf__jbuf_append_f64(&stB, stMonthly.dBlockUsd);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
}

static void bf__maybe_reprobe_vendor_after_quota(dm_in const char *pcVendor)
{
  bf_cat_probe_item_st astProbe[16];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  bool_t bReady = DM_FALSE;

  if ((NULL == pcVendor) || ('\0' == pcVendor[0]))
  {
    return;
  }
  u32Cnt = catalog_probe_results_get(astProbe, (uint32)ARRAY_SIZE(astProbe));
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(astProbe[u32I].acVendorID, pcVendor))
    {
      bReady = ((DM_TRUE == astProbe[u32I].bAvailable) && (DM_FALSE == astProbe[u32I].bTimedOut) &&
                (0 == astProbe[u32I].iExitCode))
                   ? DM_TRUE
                   : DM_FALSE;
      break;
    }
  }
  if (DM_FALSE == bReady)
  {
    (void)catalog_probe_local_clis_ex(DM_TRUE, NULL, NULL);
  }
}

static void bf__on_acct_quota_done(dm_in int iRc, dm_in const bf_quota_info_st *pstQ,
                                   dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  if (NULL == pstW)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf__emit_acct_quota_with_info(pstW->acAux, NULL, pstW->pfDone, pstW->pvUser);
    dm_free_tag(pstW);
    return;
  }
  if ((0 != pstW->i64Aux1) && (NULL != pstQ) && (DM_TRUE == pstQ->bValid))
  {
    const char *pcV = ('\0' != pstQ->acVendor[0]) ? pstQ->acVendor : pstW->acAux;
    bf__maybe_reprobe_vendor_after_quota(pcV);
  }
  bf__emit_acct_quota_with_info(pstW->acAux, pstQ, pstW->pfDone, pstW->pvUser);
  dm_free_tag(pstW);
}

int bf__rpc_handle_acct_quota(dm_in uint32 u32LinkID, dm_in const dm_json_val_t *pstRoot,
                              dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  const char *pcVendor = dm_json_str(pstRoot, "/vendor", "");
  bool_t bForce = ((BF_RPC_ACCT_QUOTA_PROBE == u32LinkID) ||
                   (DM_TRUE == dm_json_bool(pstRoot, "/force", DM_FALSE)))
                      ? DM_TRUE
                      : DM_FALSE;
  bf__rpc_async_wrap_st *pstW = NULL;
  int iRc = DM_OK;

  if (DM_TRUE == bf__rpc_try_proxy_acct_quota(u32LinkID, pstRoot, pfDone, pvUser, &iRc))
  {
    return iRc;
  }

  if ('\0' == pcVendor[0])
  {
    bf_cat_probe_item_st astProbe[16];
    uint32 u32Cnt = catalog_probe_results_get(astProbe, 16u);
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      if (DM_TRUE == astProbe[u32I].bAvailable)
      {
        pcVendor = astProbe[u32I].acVendorID;
        break;
      }
    }
    if ('\0' == pcVendor[0])
    {
      pcVendor = "agy";
    }
  }

  if (DM_FALSE == bForce)
  {
    bf_quota_info_st stInfo;
    memset(&stInfo, 0, sizeof(stInfo));
    if (DM_OK == usage_quota_peek_or_kick(pcVendor, &stInfo))
    {
      bf__emit_acct_quota_with_info(pcVendor, &stInfo, pfDone, pvUser);
    }
    else
    {
      bf__emit_acct_quota_with_info(pcVendor, NULL, pfDone, pvUser);
    }
    return DM_OK;
  }

  pstW = (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if (NULL == pstW)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;
  pstW->i64Aux1 = (DM_TRUE == bForce) ? 1 : 0;
  bf_str_copy(pstW->acAux, sizeof(pstW->acAux), pcVendor);
  iRc = usage_quota_get(pcVendor, bForce, bf__on_acct_quota_done, pstW);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__emit_acct_quota_with_info(pcVendor, NULL, pfDone, pvUser);
    return DM_OK;
  }
  return DM_OK;
}

static void bf__jbuf_append_usage_daily(dm_io bf_jbuf_st *pstB,
                                        dm_in const bf_usage_daily_bucket_st *pastDaily,
                                        dm_in uint32 u32Count)
{
  uint32 u32I = 0u;

  bf__jbuf_append(pstB, ",\"daily_buckets\":[");
  for (u32I = 0u; (u32I < u32Count) && (NULL != pastDaily); u32I++)
  {
    const bf_usage_daily_bucket_st *pstD = &pastDaily[u32I];
    if (u32I > 0u)
    {
      bf__jbuf_append_n(pstB, ",", 1u);
    }
    bf__jbuf_append(pstB, "{");
    bf__jbuf_kv_str(pstB, DM_FALSE, "date", pstD->acDate);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "turns", pstD->i64Turns);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "input_tokens", pstD->i64InputTokens);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "output_tokens", pstD->i64OutputTokens);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "cache_read_tokens", pstD->i64CacheReadTokens);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "cache_creation_tokens", pstD->i64CacheCreateTokens);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "cache_write_tokens", pstD->i64CacheCreateTokens);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "reasoning_tokens", pstD->i64ReasoningTokens);
    bf__jbuf_append(pstB, ",\"cost_usd\":");
    bf__jbuf_append_f64(pstB, pstD->dCostUsd);
    bf__jbuf_append(pstB, "}");
  }
  bf__jbuf_append(pstB, "]");
}

static void bf__jbuf_append_usage_vendors(dm_io bf_jbuf_st *pstB,
                                          dm_in const bf_usage_vendor_bucket_st *pastVendors,
                                          dm_in uint32 u32Count)
{
  uint32 u32I = 0u;

  bf__jbuf_append(pstB, ",\"by_vendor\":[");
  for (u32I = 0u; (u32I < u32Count) && (NULL != pastVendors); u32I++)
  {
    const bf_usage_vendor_bucket_st *pstV = &pastVendors[u32I];
    if (u32I > 0u)
    {
      bf__jbuf_append_n(pstB, ",", 1u);
    }
    bf__jbuf_append(pstB, "{");
    bf__jbuf_kv_str(pstB, DM_FALSE, "vendor", pstV->acVendor);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "turns", pstV->i64Turns);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "input_tokens", pstV->i64InputTokens);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "output_tokens", pstV->i64OutputTokens);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "cache_read_tokens", pstV->i64CacheReadTokens);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "cache_creation_tokens", pstV->i64CacheCreateTokens);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "cache_write_tokens", pstV->i64CacheCreateTokens);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "reasoning_tokens", pstV->i64ReasoningTokens);
    bf__jbuf_append(pstB, ",\"cost_usd\":");
    bf__jbuf_append_f64(pstB, pstV->dCostUsd);
    bf__jbuf_append(pstB, "}");
  }
  bf__jbuf_append(pstB, "]");
}

static void bf__on_usage_turns_done(dm_in int iRc, dm_in const bf_usage_query_res_st *pstRes,
                                    dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  const bf_usage_summary_st *pstSum = NULL;
  bf_jbuf_st stB;
  uint32 u32I = 0u;

  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstRes))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  pstSum = &pstRes->stSum;
  bf__jbuf_init(&stB, 512u + (pstRes->u32Count * 224u) + (pstRes->u32DailyCount * 160u) +
                          (pstRes->u32VendorCount * 160u));
  bf__jbuf_append(&stB, "{");
  /* 顶层兼容汇总字段 */
  bf__jbuf_kv_i64(&stB, DM_FALSE, "row_count", pstSum->i64RowCount);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "input_tokens", pstSum->i64InputTokens);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "output_tokens", pstSum->i64OutputTokens);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "cache_read_tokens", pstSum->i64CacheReadTokens);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "cache_creation_tokens", pstSum->i64CacheCreateTokens);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "cache_create_tokens", pstSum->i64CacheCreateTokens);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "cache_write_tokens", pstSum->i64CacheCreateTokens);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "reasoning_tokens", pstSum->i64ReasoningTokens);
  bf__jbuf_append(&stB, ",\"cost_usd\":");
  bf__jbuf_append_f64(&stB, pstSum->dCostUsd);

  /* summary 嵌套汇总对象 */
  bf__jbuf_append(&stB, ",\"summary\":{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "row_count", pstSum->i64RowCount);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "input_tokens", pstSum->i64InputTokens);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "output_tokens", pstSum->i64OutputTokens);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "cache_read_tokens", pstSum->i64CacheReadTokens);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "cache_creation_tokens", pstSum->i64CacheCreateTokens);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "cache_write_tokens", pstSum->i64CacheCreateTokens);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "cache_create_tokens", pstSum->i64CacheCreateTokens);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "reasoning_tokens", pstSum->i64ReasoningTokens);
  bf__jbuf_append(&stB, ",\"cost_usd\":");
  bf__jbuf_append_f64(&stB, pstSum->dCostUsd);
  bf__jbuf_append(&stB, "}");

  /* turns 明细数组 */
  bf__jbuf_append(&stB, ",\"turns\":[");
  for (u32I = 0u; (u32I < pstRes->u32Count) && (NULL != pstRes->pastRows); u32I++)
  {
    const bf_usage_turn_row_st *pstR = &pstRes->pastRows[u32I];
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_i64(&stB, DM_FALSE, "id", pstR->i64ID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "proj_id", pstR->i64ProjID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "bot_id", pstR->i64BotID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "conv_id", pstR->i64ConvID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "turn_id", pstR->i64TurnID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "vendor", pstR->acVendor);
    bf__jbuf_kv_str(&stB, DM_TRUE, "model", pstR->acModel);
    bf__jbuf_kv_str(&stB, DM_TRUE, "model_id", pstR->acModel);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "input_tokens", pstR->i64InputTokens);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "output_tokens", pstR->i64OutputTokens);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "cache_read_tokens", pstR->i64CacheReadTokens);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "cache_write_tokens", pstR->i64CacheCreateTokens);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "cache_creation_tokens", pstR->i64CacheCreateTokens);
    bf__jbuf_append(&stB, ",\"cost_usd\":");
    bf__jbuf_append_f64(&stB, pstR->dCostUsd);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "first_token_ms", pstR->i64TtftMs);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "gen_duration_ms", pstR->i64GenMs);
    bf__jbuf_append(&stB, ",\"output_tps\":");
    bf__jbuf_append_f64(&stB, pstR->dTps);
    bf__jbuf_kv_str(&stB, DM_TRUE, "data_source", pstR->acDataSource);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "created_ms", pstR->i64CreatedMs);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "ts_ms", pstR->i64CreatedMs);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "]");
  bf__jbuf_append_usage_daily(&stB, pstRes->pastDaily, pstRes->u32DailyCount);
  bf__jbuf_append_usage_vendors(&stB, pstRes->pastVendors, pstRes->u32VendorCount);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

int bf__rpc_handle_acct_usage_query(dm_in const dm_json_val_t *pstRoot,
                                    dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int64 i64Proj = dm_json_int(pstRoot, "/proj_id", 0);
  const char *pcVendor = dm_json_str(pstRoot, "/vendor", NULL);
  int64 i64SinceMs = dm_json_int(pstRoot, "/since_ms", 0);
  int64 i64Tz = dm_json_int(pstRoot, "/tz_offset_min", 0);
  uint32 u32Limit = (uint32)dm_json_u64(pstRoot, "/limit", BF_USAGE_TURNS_QUERY_MAX);
  bf__rpc_async_wrap_st *pstW = NULL;
  int iRc = DM_OK;

  if (i64SinceMs <= 0)
  {
    i64SinceMs = dm_json_int(pstRoot, "/from_ms", 0);
  }
  if (i64Tz < -(int64)BF_USAGE_TZ_OFFSET_MIN_LIMIT)
  {
    i64Tz = -(int64)BF_USAGE_TZ_OFFSET_MIN_LIMIT;
  }
  if (i64Tz > (int64)BF_USAGE_TZ_OFFSET_MIN_LIMIT)
  {
    i64Tz = (int64)BF_USAGE_TZ_OFFSET_MIN_LIMIT;
  }
  pstW = (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if (NULL == pstW)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;
  iRc = usage_query_turns(i64Proj, ((NULL != pcVendor) && ('\0' != pcVendor[0])) ? pcVendor : NULL,
                          i64SinceMs, (int32)i64Tz, u32Limit, bf__on_usage_turns_done, pstW);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  return DM_OK;
}

static void bf__log_parse_file_line(dm_in const char *pcLine, dm_in size_t uLen,
                                    dm_out bf__rpc_log_ent_st *pstOut)
{
  const char *pcP = pcLine;
  const char *pcEnd = pcLine + uLen;
  const char *pcSp = NULL;
  char cLvl = 'I';

  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acLevel, sizeof(pstOut->acLevel), "info");
  bf_str_copy(pstOut->acMod, sizeof(pstOut->acMod), "core");

  /* dm_log 格式: "YYYY-MM-DD HH:MM:SS.mmm L Tnn mod file:line  msg" */
  if ((uLen > 28u) && ('-' == pcLine[4]) && ('-' == pcLine[7]) && (' ' == pcLine[10]) &&
      (':' == pcLine[13]) && (':' == pcLine[16]))
  {
    pcP = pcLine + 24;
    if (pcP < pcEnd)
    {
      cLvl = *pcP;
      if ('D' == cLvl)
        bf_str_copy(pstOut->acLevel, sizeof(pstOut->acLevel), "debug");
      else if ('W' == cLvl)
        bf_str_copy(pstOut->acLevel, sizeof(pstOut->acLevel), "warn");
      else if ('E' == cLvl)
        bf_str_copy(pstOut->acLevel, sizeof(pstOut->acLevel), "error");
      else
        bf_str_copy(pstOut->acLevel, sizeof(pstOut->acLevel), "info");
      pcP++;
    }
    while ((pcP < pcEnd) && (' ' == *pcP))
      pcP++;
    /* 跳过 Tnn */
    if ((pcP < pcEnd) && ('T' == *pcP))
    {
      while ((pcP < pcEnd) && (' ' != *pcP))
        pcP++;
      while ((pcP < pcEnd) && (' ' == *pcP))
        pcP++;
    }
    /* 解析 mod */
    pcSp = pcP;
    while ((pcSp < pcEnd) && (' ' != *pcSp))
      pcSp++;
    if (pcSp > pcP)
    {
      size_t uMLen = (size_t)(pcSp - pcP);
      if (uMLen >= sizeof(pstOut->acMod))
        uMLen = sizeof(pstOut->acMod) - 1u;
      memcpy(pstOut->acMod, pcP, uMLen);
      pstOut->acMod[uMLen] = '\0';
    }
    pcP = pcSp;
    while ((pcP < pcEnd) && (' ' == *pcP))
      pcP++;
  }
  {
    size_t uRem = (pcEnd > pcP) ? (size_t)(pcEnd - pcP) : 0u;
    if (uRem >= sizeof(pstOut->acMsg))
      uRem = sizeof(pstOut->acMsg) - 1u;
    if (uRem > 0u)
      memcpy(pstOut->acMsg, pcP, uRem);
    pstOut->acMsg[uRem] = '\0';
  }
}

static void bf__rpc_log_emit_response(dm_in const bf__rpc_log_ent_st *pastOut, dm_in uint32 u32Cnt,
                                      dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  uint32 u32I = 0u;
  bf_jbuf_st stB;

  bf__jbuf_init(&stB, 512u + (u32Cnt * 256u));
  bf__jbuf_append(&stB, "{\"items\":[");
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (u32I > 0u)
      bf__jbuf_append_n(&stB, ",", 1u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_i64(&stB, DM_FALSE, "ts_ms", pastOut[u32I].i64TsMs);
    bf__jbuf_kv_str(&stB, DM_TRUE, "level", pastOut[u32I].acLevel);
    bf__jbuf_kv_str(&stB, DM_TRUE, "mod", pastOut[u32I].acMod);
    bf__jbuf_kv_str(&stB, DM_TRUE, "msg", pastOut[u32I].acMsg);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "],\"lines\":[");
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    char acLineFmt[280];
    if (u32I > 0u)
      bf__jbuf_append_n(&stB, ",", 1u);
    (void)snprintf(acLineFmt, sizeof(acLineFmt), "[%s] [%s] %s", pastOut[u32I].acLevel,
                   pastOut[u32I].acMod, pastOut[u32I].acMsg);
    bf__jbuf_append_jstr(&stB, acLineFmt);
  }
  bf__jbuf_append(&stB, "]}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
}

static bool_t bf__log_ent_matches(dm_in const bf__rpc_log_ent_st *pstE, dm_in const char *pcMod,
                                  dm_in const char *pcLevel, dm_in const char *pcGrep)
{
  if (('\0' != pcMod[0]) && (0 != strcmp(pstE->acMod, pcMod)))
    return DM_FALSE;
  if (('\0' != pcLevel[0]) && (0 != strcmp(pstE->acLevel, pcLevel)))
    return DM_FALSE;
  if (('\0' != pcGrep[0]) && (NULL == strstr(pstE->acMsg, pcGrep)))
    return DM_FALSE;
  return DM_TRUE;
}

static uint32 bf__log_read_file_tail(dm_in const char *pcPath, dm_in const char *pcMod,
                                     dm_in const char *pcLevel, dm_in const char *pcGrep,
                                     dm_io bf__rpc_log_ent_st **ppastOut, dm_in uint32 u32Cap)
{
  FILE *fp = NULL;
  long lSize = 0;
  size_t uReadMax = 65536u;
  size_t uGot = 0u;
  size_t uPos = 0u;
  char *pcBuf = NULL;
  uint32 u32Head = 0u;
  uint32 u32Total = 0u;
  uint32 u32I = 0u;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return 0u;
  fp = fopen(pcPath, "rb");
  if (NULL == fp)
    return 0u;
  if ((0 == fseek(fp, 0, SEEK_END)) && ((lSize = ftell(fp)) > 0))
  {
    long lOff = ((size_t)lSize > uReadMax) ? (lSize - (long)uReadMax) : 0;
    (void)fseek(fp, lOff, SEEK_SET);
    pcBuf = (char *)dm_malloc_tag(uReadMax + 1u, BF_RPC_MEM_TAG);
    if (NULL != pcBuf)
    {
      uGot = fread(pcBuf, 1u, uReadMax, fp);
      pcBuf[uGot] = '\0';
    }
  }
  fclose(fp);
  if ((NULL == pcBuf) || (0u == uGot))
  {
    if (NULL != pcBuf)
      dm_free_tag(pcBuf);
    return 0u;
  }
  if (uGot == uReadMax)
  {
    const char *pcNl = strchr(pcBuf, '\n');
    if (NULL != pcNl)
      uPos = (size_t)(pcNl - pcBuf) + 1u;
  }
  while (uPos < uGot)
  {
    size_t uEnd = uPos;
    size_t uTrimEnd = 0u;
    bf__rpc_log_ent_st stEnt;
    while ((uEnd < uGot) && ('\n' != pcBuf[uEnd]))
      uEnd++;
    uTrimEnd = uEnd;
    while ((uTrimEnd > uPos) && ('\r' == pcBuf[uTrimEnd - 1u]))
      uTrimEnd--;
    if (uTrimEnd > uPos)
    {
      bf__log_parse_file_line(pcBuf + uPos, uTrimEnd - uPos, &stEnt);
      if (DM_TRUE == bf__log_ent_matches(&stEnt, pcMod, pcLevel, pcGrep))
      {
        (*ppastOut)[u32Head] = stEnt;
        u32Head = (u32Head + 1u) % u32Cap;
        if (u32Total < u32Cap)
          u32Total++;
      }
    }
    uPos = (uEnd < uGot) ? (uEnd + 1u) : uGot;
  }
  dm_free_tag(pcBuf);
  if ((u32Total == u32Cap) && (0u != u32Head))
  {
    bf__rpc_log_ent_st *pastOrd =
        (bf__rpc_log_ent_st *)dm_calloc_tag(u32Cap, sizeof(*pastOrd), BF_RPC_MEM_TAG);
    if (NULL != pastOrd)
    {
      for (u32I = 0u; u32I < u32Total; u32I++)
      {
        pastOrd[u32I] = (*ppastOut)[(u32Head + u32I) % u32Cap];
      }
      dm_free_tag(*ppastOut);
      *ppastOut = pastOrd;
    }
  }
  return u32Total;
}

int bf__rpc_handle_dm_log_recent(dm_in const dm_json_val_t *pstRoot,
                                 dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  uint32 u32Limit = (uint32)dm_json_u64(pstRoot, "/limit", 50u);
  const char *pcMod = dm_json_str(pstRoot, "/mod", "");
  const char *pcLevel = dm_json_str(pstRoot, "/level", "");
  const char *pcGrep = dm_json_str(pstRoot, "/grep", "");
  bf__rpc_log_ent_st *pastOut = NULL;
  uint32 u32Cap = 0u;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  if (0u == u32Limit)
    u32Limit = 50u;
  if (u32Limit > 500u)
    u32Limit = 500u;
  u32Cap = u32Limit;
  pastOut = (bf__rpc_log_ent_st *)dm_calloc_tag(u32Cap, sizeof(*pastOut), BF_RPC_MEM_TAG);
  if (NULL == pastOut)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }

  /* 优先读取核心日志尾部 64KB（覆盖 ACP/Proxy/Cluster 全模块 DM_LOG_*） */
  u32Cnt =
      bf__log_read_file_tail(g_stLocalRpc.acLogFilePath, pcMod, pcLevel, pcGrep, &pastOut, u32Cap);

  /* 兜底回退内存环形缓冲 */
  if (0u == u32Cnt)
  {
    uint32 u32Start =
        (g_stLocalRpc.u32LogCount >= BF_RPC_LOG_RING_CAP) ? g_stLocalRpc.u32LogHead : 0u;
    for (u32I = 0u; (u32I < g_stLocalRpc.u32LogCount) && (u32Cnt < u32Cap); u32I++)
    {
      const bf__rpc_log_ent_st *pstE =
          &g_stLocalRpc.astLogRing[(u32Start + u32I) % BF_RPC_LOG_RING_CAP];
      if (DM_FALSE == bf__log_ent_matches(pstE, pcMod, pcLevel, pcGrep))
        continue;
      pastOut[u32Cnt++] = *pstE;
    }
  }

  bf__rpc_log_emit_response(pastOut, u32Cnt, pfDone, pvUser);
  dm_free_tag(pastOut);
  return DM_OK;
}
