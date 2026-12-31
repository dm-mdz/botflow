/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_acct_ext.c
 * @brief   L4 Local RPC 账号额度与逐轮用量扩展分发器（P0-1 / P0-2 / P1-4）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.acct"

#include "bf_rpc_priv.h"
#include "bf_rpc_proxy_quota.h"
#include "svc/push/bf_svc_push.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <math.h>
#include <string.h>

static void bf__jbuf_append_quota_obj(dm_io bf_jbuf_st *pstB, dm_in const char *pcVendor,
                                      dm_in const bf_quota_info_st *pstQ)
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
  int64 i64NextPatrol = ((NULL != pstQ) && (pstQ->i64NextPatrolMs > 0))
                            ? pstQ->i64NextPatrolMs
                            : usage_quota_patrol_next_ms();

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

  bf__jbuf_append(pstB, "{");
  bf__jbuf_kv_bool(pstB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(pstB, DM_TRUE, "device_id", g_stLocalRpc.acLocalDeviceID);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "offline", DM_FALSE);
  bf__jbuf_kv_str(pstB, DM_TRUE, "vendor", pcEffVendor);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "supported",
                   ((NULL != pstQ) && (BF_ACCT_E_QUOTA_UNSUPPORTED != pstQ->iLastErr)) ? DM_TRUE
                                                                                       : DM_FALSE);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "valid", (NULL != pstQ) ? pstQ->bValid : DM_FALSE);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "stale", (NULL != pstQ) ? pstQ->bStale : DM_FALSE);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "in_flight", (NULL != pstQ) ? pstQ->bInFlight : DM_FALSE);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "throttled", (NULL != pstQ) ? pstQ->bThrottled : DM_FALSE);
  bf__jbuf_kv_u64(pstB, DM_TRUE, "retry_after_ms",
                  ((NULL != pstQ) && (DM_TRUE == pstQ->bThrottled)) ? (uint64)pstQ->u32RetryAfterMs
                                                                    : 0u);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "probed_at_ms",
                  ((NULL != pstQ) && (pstQ->i64UpdatedMs > 0)) ? pstQ->i64UpdatedMs
                                                               : bf_now_utc_ms());
  bf__jbuf_kv_u64(pstB, DM_TRUE, "patrol_interval_ms", (uint64)BF_QUOTA_PATROL_PERIOD_MS);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "next_patrol_ms", i64NextPatrol);
  if ((NULL != pstQ) && (DM_TRUE == pstQ->bValid) && isfinite(pstQ->dRemainingRatio) &&
      (pstQ->dRemainingRatio >= 0.0))
  {
    bf__jbuf_append(pstB, ",\"remaining_ratio\":");
    bf__jbuf_append_f64(pstB, pstQ->dRemainingRatio);
  }
  if ((NULL != pstQ) && (pstQ->i64ResetMs > 0))
  {
    bf__jbuf_kv_i64(pstB, DM_TRUE, "reset_ms", pstQ->i64ResetMs);
  }
  bf__jbuf_kv_str(pstB, DM_TRUE, "plan", (NULL != pstQ) ? pstQ->acPlan : "");
  if ((NULL != pstQ) && ('\0' != pstQ->acDataSource[0]))
  {
    bf__jbuf_kv_str(pstB, DM_TRUE, "data_source", pstQ->acDataSource);
  }
  bf__jbuf_kv_i64(pstB, DM_TRUE, "updated_ms", (NULL != pstQ) ? pstQ->i64UpdatedMs : 0);
  bf__jbuf_append(pstB, ",\"remaining_usd\":");
  bf__jbuf_append_f64(pstB, (NULL != pstQ) ? pstQ->dRemainingUsd : 0.0);
  bf__jbuf_append(pstB, ",\"used_usd\":");
  bf__jbuf_append_f64(pstB, (NULL != pstQ) ? pstQ->dUsedUsd : 0.0);
  bf__jbuf_append(pstB, ",\"limit_usd\":");
  bf__jbuf_append_f64(pstB, (NULL != pstQ) ? pstQ->dLimitUsd : 0.0);
  bf__jbuf_append(pstB, ",\"buckets\":[");
  if (NULL != pstQ)
  {
    uint32 u32Cnt =
        (pstQ->u32BucketCount <= BF_QUOTA_BUCKET_MAX) ? pstQ->u32BucketCount : BF_QUOTA_BUCKET_MAX;
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      const bf_quota_bucket_st *pstBk = &pstQ->astBuckets[u32I];
      if (u32I > 0u)
      {
        bf__jbuf_append_n(pstB, ",", 1u);
      }
      bf__jbuf_append(pstB, "{");
      bf__jbuf_kv_str(pstB, DM_FALSE, "group", pstBk->acGroup);
      bf__jbuf_kv_str(pstB, DM_TRUE, "window", pstBk->acWindow);
      bf__jbuf_append(pstB, ",\"remaining_ratio\":");
      bf__jbuf_append_f64(pstB, pstBk->dRemainingRatio);
      bf__jbuf_kv_i64(pstB, DM_TRUE, "reset_ms", pstBk->i64ResetMs);
      bf__jbuf_append(pstB, "}");
    }
  }
  bf__jbuf_append(pstB, "]");
  bf__jbuf_kv_str(pstB, DM_TRUE, "status",
                  ((NULL != pstMatch) && (DM_TRUE == pstMatch->bAvailable)) ? "ok" : "missing");
  bf__jbuf_kv_str(pstB, DM_TRUE, "cli_path", (NULL != pstMatch) ? pstMatch->acResolvedPath : "");
  bf__jbuf_kv_str(pstB, DM_TRUE, "version", (NULL != pstMatch) ? pstMatch->acVersion : "");
  bf__jbuf_kv_bool(pstB, DM_TRUE, "daily_enabled",
                   (DM_OK == iDailyRc) ? stDaily.bEnabled : DM_FALSE);
  bf__jbuf_append(pstB, ",\"daily_spent_usd\":");
  bf__jbuf_append_f64(pstB, dDailySpent);
  bf__jbuf_append(pstB, ",\"daily_warn_usd\":");
  bf__jbuf_append_f64(pstB, stDaily.dWarnUsd);
  bf__jbuf_append(pstB, ",\"daily_block_usd\":");
  bf__jbuf_append_f64(pstB, stDaily.dBlockUsd);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "monthly_enabled",
                   (DM_OK == iMonthlyRc) ? stMonthly.bEnabled : DM_FALSE);
  bf__jbuf_append(pstB, ",\"monthly_spent_usd\":");
  bf__jbuf_append_f64(pstB, dMonthlySpent);
  bf__jbuf_append(pstB, ",\"monthly_warn_usd\":");
  bf__jbuf_append_f64(pstB, stMonthly.dWarnUsd);
  bf__jbuf_append(pstB, ",\"monthly_block_usd\":");
  bf__jbuf_append_f64(pstB, stMonthly.dBlockUsd);
  bf__jbuf_append(pstB, "}");
}

static void bf__emit_acct_quota_with_info(dm_in const char *pcVendor,
                                          dm_in const bf_quota_info_st *pstQ, dm_in bool_t bPush,
                                          dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_jbuf_st stB;
  bf_jbuf_st stItem;
  bf__jbuf_init(&stItem, 896u);
  bf__jbuf_append_quota_obj(&stItem, pcVendor, pstQ);
  bf__jbuf_init(&stB, stItem.uLen + 96u);
  if ((stItem.uLen >= 2u) && ('}' == stItem.pcBuf[stItem.uLen - 1u]))
  {
    bf__jbuf_append_n(&stB, stItem.pcBuf, stItem.uLen - 1u);
    bf__jbuf_append(&stB, ",\"items\":[");
    bf__jbuf_append_n(&stB, stItem.pcBuf, stItem.uLen);
    bf__jbuf_append(&stB, "]}");
  }
  else
  {
    bf__jbuf_append_n(&stB, stItem.pcBuf, stItem.uLen);
  }
  bf__jbuf_fini(&stItem);
  if ((DM_TRUE == bPush) && (DM_FALSE == stB.bOom) && (NULL != stB.pcBuf) &&
      ((NULL == pstQ) || (DM_FALSE == pstQ->bThrottled)))
  {
    (void)push_emit((uint16)BF_TOPIC_ACCT, "acct.quota.updated", stB.pcBuf, (uint32)stB.uLen);
  }
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
}

static const char *const g_apcQuotaAllVendors[3] = {"agy", "codex", "claude"};

typedef struct bf__quota_all_ctx
{
  uint32 u32Pending;
  bf_quota_info_st astItems[3];
  bool_t abValid[3];
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__quota_all_ctx_st;

typedef struct bf__quota_all_slot_arg
{
  bf__quota_all_ctx_st *pstAll;
  uint32 u32Idx;
} bf__quota_all_slot_arg_st;

static void bf__emit_acct_quota_all(dm_in const bf_quota_info_st astItems[3],
                                    dm_in const bool_t abHas[3], dm_in bool_t bPush,
                                    dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_jbuf_st stB;
  uint32 u32I = 0u;
  bool_t bAnyThrottled = DM_FALSE;
  uint32 u32MaxRetry = 0u;
  int64 i64ProbedAt = bf_now_utc_ms();

  for (u32I = 0u; u32I < 3u; u32I++)
  {
    if ((DM_TRUE == abHas[u32I]) && (DM_TRUE == astItems[u32I].bThrottled))
    {
      bAnyThrottled = DM_TRUE;
      if (astItems[u32I].u32RetryAfterMs > u32MaxRetry)
        u32MaxRetry = astItems[u32I].u32RetryAfterMs;
    }
    if ((DM_TRUE == abHas[u32I]) && (astItems[u32I].i64UpdatedMs > i64ProbedAt))
      i64ProbedAt = astItems[u32I].i64UpdatedMs;
  }

  bf__jbuf_init(&stB, 2560u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "vendor", "all");
  bf__jbuf_kv_str(&stB, DM_TRUE, "device_id", g_stLocalRpc.acLocalDeviceID);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "offline", DM_FALSE);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "throttled", bAnyThrottled);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "retry_after_ms", (uint64)u32MaxRetry);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "probed_at_ms", i64ProbedAt);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "patrol_interval_ms", (uint64)BF_QUOTA_PATROL_PERIOD_MS);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "next_patrol_ms", usage_quota_patrol_next_ms());
  bf__jbuf_append(&stB, ",\"items\":[");
  for (u32I = 0u; u32I < 3u; u32I++)
  {
    if (u32I > 0u)
      bf__jbuf_append_n(&stB, ",", 1u);
    bf__jbuf_append_quota_obj(&stB, g_apcQuotaAllVendors[u32I],
                              (DM_TRUE == abHas[u32I]) ? &astItems[u32I] : NULL);
  }
  bf__jbuf_append(&stB, "]}");
  if ((DM_TRUE == bPush) && (DM_FALSE == stB.bOom) && (NULL != stB.pcBuf) &&
      (DM_FALSE == bAnyThrottled))
  {
    (void)push_emit((uint16)BF_TOPIC_ACCT, "acct.quota.updated", stB.pcBuf, (uint32)stB.uLen);
  }
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
}

static void bf__on_acct_quota_all_slot(dm_in int iRc, dm_in const bf_quota_info_st *pstQ,
                                       dm_io void *pvUser)
{
  bf__quota_all_slot_arg_st *pstArg = (bf__quota_all_slot_arg_st *)pvUser;
  bf__quota_all_ctx_st *pstAll = NULL;

  if (NULL == pstArg)
    return;
  pstAll = pstArg->pstAll;
  if ((NULL != pstAll) && (pstArg->u32Idx < 3u))
  {
    if ((DM_OK == iRc) && (NULL != pstQ))
    {
      pstAll->astItems[pstArg->u32Idx] = *pstQ;
      pstAll->abValid[pstArg->u32Idx] = DM_TRUE;
    }
    if (pstAll->u32Pending > 0u)
      pstAll->u32Pending--;
    if (0u == pstAll->u32Pending)
    {
      bf__emit_acct_quota_all(pstAll->astItems, pstAll->abValid, DM_TRUE, pstAll->pfDone,
                              pstAll->pvUser);
      dm_free_tag(pstAll);
    }
  }
  dm_free_tag(pstArg);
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
    bf_quota_info_st stCache;
    memset(&stCache, 0, sizeof(stCache));
    if (DM_OK == usage_quota_peek_cache(pstW->acAux, &stCache))
      bf__emit_acct_quota_with_info(pstW->acAux, &stCache, DM_FALSE, pstW->pfDone, pstW->pvUser);
    else
      bf__emit_acct_quota_with_info(pstW->acAux, NULL, DM_FALSE, pstW->pfDone, pstW->pvUser);
    dm_free_tag(pstW);
    return;
  }
  if ((0 != pstW->i64Aux1) && (NULL != pstQ) && (DM_TRUE == pstQ->bValid))
  {
    const char *pcV = ('\0' != pstQ->acVendor[0]) ? pstQ->acVendor : pstW->acAux;
    bf__maybe_reprobe_vendor_after_quota(pcV);
  }
  bf__emit_acct_quota_with_info(pstW->acAux, pstQ, (0 != pstW->i64Aux1) ? DM_TRUE : DM_FALSE,
                                pstW->pfDone, pstW->pvUser);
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

  if (0 == strcmp(pcVendor, "all"))
  {
    uint32 u32I = 0u;
    if (DM_FALSE == bForce)
    {
      bf_quota_info_st astItems[3];
      bool_t abHas[3] = {DM_FALSE, DM_FALSE, DM_FALSE};
      memset(astItems, 0, sizeof(astItems));
      for (u32I = 0u; u32I < 3u; u32I++)
      {
        if (DM_OK == usage_quota_peek_cache(g_apcQuotaAllVendors[u32I], &astItems[u32I]))
          abHas[u32I] = DM_TRUE;
      }
      bf__emit_acct_quota_all(astItems, abHas, DM_FALSE, pfDone, pvUser);
      return DM_OK;
    }
    {
      bf__quota_all_ctx_st *pstAll =
          (bf__quota_all_ctx_st *)dm_calloc_tag(1u, sizeof(*pstAll), BF_RPC_MEM_TAG);
      if (NULL == pstAll)
      {
        bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
        return DM_ALLOC;
      }
      pstAll->u32Pending = 4u;
      pstAll->pfDone = pfDone;
      pstAll->pvUser = pvUser;
      for (u32I = 0u; u32I < 3u; u32I++)
      {
        bf__quota_all_slot_arg_st *pstArg =
            (bf__quota_all_slot_arg_st *)dm_calloc_tag(1u, sizeof(*pstArg), BF_RPC_MEM_TAG);
        if (NULL == pstArg)
        {
          pstAll->u32Pending--;
          continue;
        }
        pstArg->pstAll = pstAll;
        pstArg->u32Idx = u32I;
        if (DM_OK != usage_quota_get(g_apcQuotaAllVendors[u32I], DM_TRUE,
                                     bf__on_acct_quota_all_slot, pstArg))
        {
          dm_free_tag(pstArg);
          pstAll->u32Pending--;
        }
      }
      if (pstAll->u32Pending > 0u)
      {
        pstAll->u32Pending--;
      }
      if (0u == pstAll->u32Pending)
      {
        bf__emit_acct_quota_all(pstAll->astItems, pstAll->abValid, DM_TRUE, pstAll->pfDone,
                                pstAll->pvUser);
        dm_free_tag(pstAll);
      }
      return DM_OK;
    }
  }

  if (DM_FALSE == bForce)
  {
    bf_quota_info_st stInfo;
    memset(&stInfo, 0, sizeof(stInfo));
    if (DM_OK == usage_quota_peek_cache(pcVendor, &stInfo))
    {
      bf__emit_acct_quota_with_info(pcVendor, &stInfo, DM_FALSE, pfDone, pvUser);
    }
    else
    {
      bf__emit_acct_quota_with_info(pcVendor, NULL, DM_FALSE, pfDone, pvUser);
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
    bf_quota_info_st stCache;
    memset(&stCache, 0, sizeof(stCache));
    dm_free_tag(pstW);
    if (DM_OK == usage_quota_peek_cache(pcVendor, &stCache))
      bf__emit_acct_quota_with_info(pcVendor, &stCache, DM_FALSE, pfDone, pvUser);
    else
      bf__emit_acct_quota_with_info(pcVendor, NULL, DM_FALSE, pfDone, pvUser);
    return DM_OK;
  }
  return DM_OK;
}

static void bf__jbuf_append_usage_bucket_metrics(
    dm_io bf_jbuf_st *pstB, dm_in int64 i64Turns, dm_in int64 i64In, dm_in int64 i64Out,
    dm_in int64 i64Cr, dm_in int64 i64Cc, dm_in int64 i64Rs, dm_in int64 i64Tot, dm_in double dCost,
    dm_in double dHitRatio, dm_in double dHitPct, dm_in bool_t bWithPct, dm_in uint32 u32Pct)
{
  bf__jbuf_kv_i64(pstB, DM_TRUE, "turns", i64Turns);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "input_tokens", i64In);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "output_tokens", i64Out);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "cache_read_tokens", i64Cr);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "cache_creation_tokens", i64Cc);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "cache_write_tokens", i64Cc);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "reasoning_tokens", i64Rs);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "total_tokens", i64Tot);
  bf__jbuf_append(pstB, ",\"cost_usd\":");
  bf__jbuf_append_f64(pstB, dCost);
  bf__jbuf_append(pstB, ",\"cache_hit_ratio\":");
  bf__jbuf_append_f64(pstB, dHitRatio);
  bf__jbuf_append(pstB, ",\"cache_hit_pct\":");
  bf__jbuf_append_f64(pstB, dHitPct);
  if (DM_TRUE == bWithPct)
    bf__jbuf_kv_u64(pstB, DM_TRUE, "pct", (uint64)u32Pct);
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
      bf__jbuf_append_n(pstB, ",", 1u);
    bf__jbuf_append(pstB, "{");
    bf__jbuf_kv_str(pstB, DM_FALSE, "date", pstD->acDate);
    bf__jbuf_append_usage_bucket_metrics(
        pstB, pstD->i64Turns, pstD->i64InputTokens, pstD->i64OutputTokens, pstD->i64CacheReadTokens,
        pstD->i64CacheCreateTokens, pstD->i64ReasoningTokens, pstD->i64TotalTokens, pstD->dCostUsd,
        pstD->dCacheHitRatio, pstD->dCacheHitPct, DM_FALSE, 0u);
    bf__jbuf_append(pstB, "}");
  }
  bf__jbuf_append(pstB, "]");
}

static void bf__jbuf_append_usage_hourly(dm_io bf_jbuf_st *pstB,
                                         dm_in const bf_usage_hourly_bucket_st *pastHourly,
                                         dm_in uint32 u32Count)
{
  uint32 u32I = 0u;

  bf__jbuf_append(pstB, ",\"hourly_buckets\":[");
  for (u32I = 0u; (u32I < u32Count) && (NULL != pastHourly); u32I++)
  {
    const bf_usage_hourly_bucket_st *pstH = &pastHourly[u32I];
    if (u32I > 0u)
      bf__jbuf_append_n(pstB, ",", 1u);
    bf__jbuf_append(pstB, "{");
    bf__jbuf_kv_u64(pstB, DM_FALSE, "hour", (uint64)pstH->u32Hour);
    bf__jbuf_kv_str(pstB, DM_TRUE, "date", pstH->acDate);
    bf__jbuf_append_usage_bucket_metrics(
        pstB, pstH->i64Turns, pstH->i64InputTokens, pstH->i64OutputTokens, pstH->i64CacheReadTokens,
        pstH->i64CacheCreateTokens, pstH->i64ReasoningTokens, pstH->i64TotalTokens, pstH->dCostUsd,
        pstH->dCacheHitRatio, pstH->dCacheHitPct, DM_TRUE, pstH->u32Pct);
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
      bf__jbuf_append_n(pstB, ",", 1u);
    bf__jbuf_append(pstB, "{");
    bf__jbuf_kv_str(pstB, DM_FALSE, "vendor", pstV->acVendor);
    bf__jbuf_append_usage_bucket_metrics(
        pstB, pstV->i64Turns, pstV->i64InputTokens, pstV->i64OutputTokens, pstV->i64CacheReadTokens,
        pstV->i64CacheCreateTokens, pstV->i64ReasoningTokens, pstV->i64TotalTokens, pstV->dCostUsd,
        pstV->dCacheHitRatio, pstV->dCacheHitPct, DM_TRUE, pstV->u32Pct);
    bf__jbuf_append(pstB, "}");
  }
  bf__jbuf_append(pstB, "]");
}

static void bf__jbuf_append_usage_models(dm_io bf_jbuf_st *pstB,
                                         dm_in const bf_usage_model_bucket_st *pastModels,
                                         dm_in uint32 u32Count)
{
  uint32 u32I = 0u;

  bf__jbuf_append(pstB, ",\"by_model\":[");
  for (u32I = 0u; (u32I < u32Count) && (NULL != pastModels); u32I++)
  {
    const bf_usage_model_bucket_st *pstM = &pastModels[u32I];
    if (u32I > 0u)
      bf__jbuf_append_n(pstB, ",", 1u);
    bf__jbuf_append(pstB, "{");
    bf__jbuf_kv_str(pstB, DM_FALSE, "model", pstM->acModel);
    bf__jbuf_kv_str(pstB, DM_TRUE, "vendor", pstM->acVendor);
    bf__jbuf_append_usage_bucket_metrics(
        pstB, pstM->i64Turns, pstM->i64InputTokens, pstM->i64OutputTokens, pstM->i64CacheReadTokens,
        pstM->i64CacheCreateTokens, pstM->i64ReasoningTokens, pstM->i64TotalTokens, pstM->dCostUsd,
        pstM->dCacheHitRatio, pstM->dCacheHitPct, DM_TRUE, pstM->u32Pct);
    bf__jbuf_append(pstB, "}");
  }
  bf__jbuf_append(pstB, "]");
}

static void bf__jbuf_append_usage_proj_bot(dm_io bf_jbuf_st *pstB,
                                           dm_in const bf_usage_proj_bucket_st *pastProjs,
                                           dm_in uint32 u32ProjCount,
                                           dm_in const bf_usage_bot_bucket_st *pastBots,
                                           dm_in uint32 u32BotCount)
{
  uint32 u32I = 0u;

  bf__jbuf_append(pstB, ",\"by_project\":[");
  for (u32I = 0u; (u32I < u32ProjCount) && (NULL != pastProjs); u32I++)
  {
    const bf_usage_proj_bucket_st *pstP = &pastProjs[u32I];
    if (u32I > 0u)
      bf__jbuf_append_n(pstB, ",", 1u);
    bf__jbuf_append(pstB, "{");
    bf__jbuf_kv_i64(pstB, DM_FALSE, "proj_id", pstP->i64ProjID);
    bf__jbuf_append_usage_bucket_metrics(
        pstB, pstP->i64Turns, pstP->i64InputTokens, pstP->i64OutputTokens, pstP->i64CacheReadTokens,
        pstP->i64CacheCreateTokens, pstP->i64ReasoningTokens, pstP->i64TotalTokens, pstP->dCostUsd,
        pstP->dCacheHitRatio, pstP->dCacheHitPct, DM_TRUE, pstP->u32Pct);
    bf__jbuf_append(pstB, "}");
  }
  bf__jbuf_append(pstB, "],\"by_bot\":[");
  for (u32I = 0u; (u32I < u32BotCount) && (NULL != pastBots); u32I++)
  {
    const bf_usage_bot_bucket_st *pstBot = &pastBots[u32I];
    if (u32I > 0u)
      bf__jbuf_append_n(pstB, ",", 1u);
    bf__jbuf_append(pstB, "{");
    bf__jbuf_kv_i64(pstB, DM_FALSE, "bot_id", pstBot->i64BotID);
    bf__jbuf_append_usage_bucket_metrics(
        pstB, pstBot->i64Turns, pstBot->i64InputTokens, pstBot->i64OutputTokens,
        pstBot->i64CacheReadTokens, pstBot->i64CacheCreateTokens, pstBot->i64ReasoningTokens,
        pstBot->i64TotalTokens, pstBot->dCostUsd, pstBot->dCacheHitRatio, pstBot->dCacheHitPct,
        DM_TRUE, pstBot->u32Pct);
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
  bf__jbuf_init(&stB, 1024u + (pstRes->u32Count * 224u) + (pstRes->u32DailyCount * 200u) +
                          (pstRes->u32HourlyCount * 200u) + (pstRes->u32VendorCount * 200u) +
                          (pstRes->u32ModelCount * 220u) + (pstRes->u32ProjectCount * 200u) +
                          (pstRes->u32BotCount * 200u));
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
  bf__jbuf_kv_i64(&stB, DM_TRUE, "total_tokens", pstSum->i64TotalTokens);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "effective_billed_tokens", pstSum->i64EffectiveBilledTokens);
  bf__jbuf_append(&stB, ",\"cache_hit_ratio\":");
  bf__jbuf_append_f64(&stB, pstSum->dCacheHitRatio);
  bf__jbuf_append(&stB, ",\"cache_hit_pct\":");
  bf__jbuf_append_f64(&stB, pstSum->dCacheHitPct);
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
  bf__jbuf_kv_i64(&stB, DM_TRUE, "total_tokens", pstSum->i64TotalTokens);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "effective_billed_tokens", pstSum->i64EffectiveBilledTokens);
  bf__jbuf_append(&stB, ",\"cache_hit_ratio\":");
  bf__jbuf_append_f64(&stB, pstSum->dCacheHitRatio);
  bf__jbuf_append(&stB, ",\"cache_hit_pct\":");
  bf__jbuf_append_f64(&stB, pstSum->dCacheHitPct);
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
  bf__jbuf_append_usage_hourly(&stB, pstRes->pastHourly, pstRes->u32HourlyCount);
  bf__jbuf_append_usage_vendors(&stB, pstRes->pastVendors, pstRes->u32VendorCount);
  bf__jbuf_append_usage_models(&stB, pstRes->pastModels, pstRes->u32ModelCount);
  bf__jbuf_append_usage_proj_bot(&stB, pstRes->pastProjects, pstRes->u32ProjectCount,
                                 pstRes->pastBots, pstRes->u32BotCount);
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
