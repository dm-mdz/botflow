/**
 ******************************************************************************
 * @file    bf_svc_usage_query.c
 * @brief   M6 4875 acct.usage.query 全维 SQLite GROUP BY 聚合查询引擎（BF-866）：
 *          单次异步 DB 工作项输出 summary / daily_buckets / hourly_buckets(24) /
 *          by_vendor / by_model / by_project / by_bot / turns，彻底消除前端 O(N) 聚合。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.usage.query"

#include "bf_svc_usage_priv.h"

#include <dm/db.h>
#include <dm/mem.h>

#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct usage_turns_job
{
  uint32 u32Epoch;
  int64 i64ProjID;
  char acVendor[32];
  int64 i64SinceMs;
  int64 i64NowMs;
  int32 i32TzOffsetMin;
  uint32 u32Limit;
  bf_usage_summary_st stSum;
  bf_usage_turn_row_st *pastRows;
  uint32 u32Count;
  bf_usage_daily_bucket_st *pastDaily;
  uint32 u32DailyCount;
  bf_usage_hourly_bucket_st *pastHourly;
  uint32 u32HourlyCount;
  bf_usage_vendor_bucket_st *pastVendors;
  uint32 u32VendorCount;
  bf_usage_model_bucket_st *pastModels;
  uint32 u32ModelCount;
  bf_usage_proj_bucket_st *pastProjects;
  uint32 u32ProjectCount;
  bf_usage_bot_bucket_st *pastBots;
  uint32 u32BotCount;
  bf_usage_turns_cb pfDone;
  void *pvUser;
} usage_turns_job_st;

static int64 uq__total_tokens(dm_in int64 i64In, dm_in int64 i64Out, dm_in int64 i64Cr,
                              dm_in int64 i64Cc, dm_in int64 i64Rs)
{
  return i64In + i64Out + i64Cr + i64Cc + i64Rs;
}

static void uq__cache_hit(dm_in int64 i64In, dm_in int64 i64Cr, dm_in int64 i64Cc,
                          dm_out double *pdRatio, dm_out double *pdPct)
{
  int64 i64Denom = i64In + i64Cr + i64Cc;
  double dR = (i64Denom > 0) ? ((double)i64Cr / (double)i64Denom) : 0.0;
  if (!isfinite(dR) || (dR < 0.0))
    dR = 0.0;
  if (dR > 1.0)
    dR = 1.0;
  *pdRatio = dR;
  *pdPct = dR * 100.0;
}

static uint32 uq__share_pct(dm_in int64 i64Part, dm_in int64 i64Grand)
{
  double dP = 0.0;
  if ((i64Part <= 0) || (i64Grand <= 0))
    return 0u;
  dP = ((double)i64Part * 100.0) / (double)i64Grand;
  if (dP < 2.0)
    return 2u;
  if (dP > 100.0)
    return 100u;
  return (uint32)(dP + 0.5);
}

typedef struct uq_filter_bind
{
  bool_t bHasProj;
  bool_t bHasVendor;
  bool_t bHasSince;
  bool_t bHasUntil;
  int64 i64ProjID;
  const char *pcVendor;
  int64 i64SinceMs;
  int64 i64UntilMs;
} uq_filter_bind_st;

static void uq__init_filter(dm_in const usage_turns_job_st *pstJ, dm_in bool_t bForceRange,
                            dm_in int64 i64RangeStartMs, dm_in int64 i64RangeEndMs,
                            dm_out uq_filter_bind_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->bHasProj = (pstJ->i64ProjID > 0) ? DM_TRUE : DM_FALSE;
  pstOut->bHasVendor = ('\0' != pstJ->acVendor[0]) ? DM_TRUE : DM_FALSE;
  pstOut->i64ProjID = pstJ->i64ProjID;
  pstOut->pcVendor = pstJ->acVendor;
  if (DM_TRUE == bForceRange)
  {
    pstOut->bHasSince = DM_TRUE;
    pstOut->bHasUntil = DM_TRUE;
    pstOut->i64SinceMs = i64RangeStartMs;
    pstOut->i64UntilMs = i64RangeEndMs;
  }
  else
  {
    pstOut->bHasSince = (pstJ->i64SinceMs > 0) ? DM_TRUE : DM_FALSE;
    pstOut->i64SinceMs = pstJ->i64SinceMs;
  }
}

static void uq__append_pred(dm_io char *pcBuf, dm_in size_t uCap, dm_io size_t *puPos,
                            dm_io int *piIdx, dm_in const char *pcColOp)
{
  const char *pcSep = (0u == *puPos) ? "WHERE " : " AND ";
  int iN = snprintf(pcBuf + *puPos, uCap - *puPos, "%s%s?%d", pcSep, pcColOp, *piIdx);

  if ((iN > 0) && (((size_t)iN) < (uCap - *puPos)))
  {
    *puPos += (size_t)iN;
  }
  (*piIdx)++;
}

static void uq__build_where(dm_in const uq_filter_bind_st *pstF, dm_out char *pcWhereOut,
                            dm_in size_t uCap, dm_out int *piNextParamOut)
{
  size_t uPos = 0u;
  int iIdx = 1;

  pcWhereOut[0] = '\0';
  if (DM_TRUE == pstF->bHasProj)
  {
    uq__append_pred(pcWhereOut, uCap, &uPos, &iIdx, "proj_id=");
  }
  if (DM_TRUE == pstF->bHasVendor)
  {
    uq__append_pred(pcWhereOut, uCap, &uPos, &iIdx, "vendor=");
  }
  if (DM_TRUE == pstF->bHasSince)
  {
    uq__append_pred(pcWhereOut, uCap, &uPos, &iIdx, "created_ms >= ");
  }
  if (DM_TRUE == pstF->bHasUntil)
  {
    uq__append_pred(pcWhereOut, uCap, &uPos, &iIdx, "created_ms < ");
  }
  if (NULL != piNextParamOut)
  {
    *piNextParamOut = iIdx;
  }
}

static void uq__bind_where(dm_io dm_stmt_st *pstStmt, dm_in const uq_filter_bind_st *pstF)
{
  int iIdx = 1;

  if (DM_TRUE == pstF->bHasProj)
  {
    (void)dm_db_bind_int64(pstStmt, iIdx++, pstF->i64ProjID);
  }
  if (DM_TRUE == pstF->bHasVendor)
  {
    (void)dm_db_bind_text(pstStmt, iIdx++, pstF->pcVendor, -1);
  }
  if (DM_TRUE == pstF->bHasSince)
  {
    (void)dm_db_bind_int64(pstStmt, iIdx++, pstF->i64SinceMs);
  }
  if (DM_TRUE == pstF->bHasUntil)
  {
    (void)dm_db_bind_int64(pstStmt, iIdx++, pstF->i64UntilMs);
  }
}

static int uq__query_summary_db(dm_in dm_db_st *pstDb, dm_io usage_turns_job_st *pstJ)
{
  dm_stmt_st *pstStmt = NULL;
  uq_filter_bind_st stF;
  char acWhere[128];
  char acSql[512];
  int iRc = DM_OK;

  uq__init_filter(pstJ, DM_FALSE, 0, 0, &stF);
  uq__build_where(&stF, acWhere, sizeof(acWhere), NULL);
  (void)snprintf(
      acSql, sizeof(acSql),
      "SELECT COUNT(*), COALESCE(SUM(input_tokens), 0), COALESCE(SUM(output_tokens), 0), "
      "COALESCE(SUM(cache_read_tokens), 0), COALESCE(SUM(cache_creation_tokens), 0), "
      "COALESCE(SUM(reasoning_tokens), 0), COALESCE(SUM(cost_usd), 0.0) "
      "FROM acct_usage %s;",
      acWhere);

  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  uq__bind_where(pstStmt, &stF);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    bf_usage_summary_st *pstS = &pstJ->stSum;
    pstS->i64RowCount = dm_db_col_int64(pstStmt, 0);
    pstS->i64InputTokens = dm_db_col_int64(pstStmt, 1);
    pstS->i64OutputTokens = dm_db_col_int64(pstStmt, 2);
    pstS->i64CacheReadTokens = dm_db_col_int64(pstStmt, 3);
    pstS->i64CacheCreateTokens = dm_db_col_int64(pstStmt, 4);
    pstS->i64ReasoningTokens = dm_db_col_int64(pstStmt, 5);
    pstS->dCostUsd = usage__clamp_usd(dm_db_col_double(pstStmt, 6));
    pstS->i64TotalTokens =
        uq__total_tokens(pstS->i64InputTokens, pstS->i64OutputTokens, pstS->i64CacheReadTokens,
                         pstS->i64CacheCreateTokens, pstS->i64ReasoningTokens);
    pstS->i64EffectiveBilledTokens = pstS->i64InputTokens + pstS->i64OutputTokens +
                                     pstS->i64CacheCreateTokens + pstS->i64ReasoningTokens;
    uq__cache_hit(pstS->i64InputTokens, pstS->i64CacheReadTokens, pstS->i64CacheCreateTokens,
                  &pstS->dCacheHitRatio, &pstS->dCacheHitPct);
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static int uq__query_daily_db(dm_in dm_db_st *pstDb, dm_io usage_turns_job_st *pstJ)
{
  dm_stmt_st *pstStmt = NULL;
  uq_filter_bind_st stF;
  char acWhere[128];
  char acSql[640];
  int iNext = 1;
  int64 i64TzMs = (int64)pstJ->i32TzOffsetMin * 60000LL;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  uq__init_filter(pstJ, DM_FALSE, 0, 0, &stF);
  uq__build_where(&stF, acWhere, sizeof(acWhere), &iNext);
  (void)snprintf(acSql, sizeof(acSql),
                 "SELECT strftime('%%Y-%%m-%%d', (created_ms + ?%d) / 1000.0, 'unixepoch') AS d, "
                 "COUNT(*), COALESCE(SUM(input_tokens), 0), COALESCE(SUM(output_tokens), 0), "
                 "COALESCE(SUM(cache_read_tokens), 0), COALESCE(SUM(cache_creation_tokens), 0), "
                 "COALESCE(SUM(reasoning_tokens), 0), COALESCE(SUM(cost_usd), 0.0) "
                 "FROM acct_usage %s "
                 "GROUP BY d ORDER BY d DESC LIMIT ?%d;",
                 iNext, acWhere, iNext + 1);

  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  uq__bind_where(pstStmt, &stF);
  (void)dm_db_bind_int64(pstStmt, iNext, i64TzMs);
  (void)dm_db_bind_int64(pstStmt, iNext + 1, (int64)BF_USAGE_DAILY_BUCKET_MAX);
  while ((pstJ->u32DailyCount < BF_USAGE_DAILY_BUCKET_MAX) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    bf_usage_daily_bucket_st *pstD = &pstJ->pastDaily[pstJ->u32DailyCount++];
    memset(pstD, 0, sizeof(*pstD));
    bf_str_copy(pstD->acDate, sizeof(pstD->acDate), dm_db_col_text(pstStmt, 0));
    pstD->i64Turns = dm_db_col_int64(pstStmt, 1);
    pstD->i64InputTokens = dm_db_col_int64(pstStmt, 2);
    pstD->i64OutputTokens = dm_db_col_int64(pstStmt, 3);
    pstD->i64CacheReadTokens = dm_db_col_int64(pstStmt, 4);
    pstD->i64CacheCreateTokens = dm_db_col_int64(pstStmt, 5);
    pstD->i64ReasoningTokens = dm_db_col_int64(pstStmt, 6);
    pstD->dCostUsd = usage__clamp_usd(dm_db_col_double(pstStmt, 7));
    pstD->i64TotalTokens =
        uq__total_tokens(pstD->i64InputTokens, pstD->i64OutputTokens, pstD->i64CacheReadTokens,
                         pstD->i64CacheCreateTokens, pstD->i64ReasoningTokens);
    uq__cache_hit(pstD->i64InputTokens, pstD->i64CacheReadTokens, pstD->i64CacheCreateTokens,
                  &pstD->dCacheHitRatio, &pstD->dCacheHitPct);
  }
  dm_db_finalize(pstStmt);
  for (u32I = 0u; u32I < (pstJ->u32DailyCount / 2u); u32I++)
  {
    uint32 u32Opp = pstJ->u32DailyCount - 1u - u32I;
    bf_usage_daily_bucket_st stTmp = pstJ->pastDaily[u32I];
    pstJ->pastDaily[u32I] = pstJ->pastDaily[u32Opp];
    pstJ->pastDaily[u32Opp] = stTmp;
  }
  return DM_OK;
}

static int uq__query_hourly_db(dm_in dm_db_st *pstDb, dm_io usage_turns_job_st *pstJ)
{
  dm_stmt_st *pstStmt = NULL;
  uq_filter_bind_st stF;
  char acWhere[128];
  char acSql[640];
  int iNext = 1;
  int64 i64TzMs = (int64)pstJ->i32TzOffsetMin * 60000LL;
  int64 i64LocalNow = pstJ->i64NowMs + i64TzMs;
  int64 i64Rem = ((i64LocalNow % 86400000LL) + 86400000LL) % 86400000LL;
  int64 i64DayStartUtc = (i64LocalNow - i64Rem) - i64TzMs;
  int64 i64DayEndUtc = i64DayStartUtc + 86400000LL;
  int64 i64EffStart = (pstJ->i64SinceMs > i64DayStartUtc) ? pstJ->i64SinceMs : i64DayStartUtc;
  char acToday[16] = "";
  int64 i64MaxTok = 0;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT strftime('%Y-%m-%d', (?1 + ?2) / 1000.0, 'unixepoch');", &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64DayStartUtc);
    (void)dm_db_bind_int64(pstStmt, 2, i64TzMs);
    if (DM_DB_ROW == dm_db_step(pstStmt))
      bf_str_copy(acToday, sizeof(acToday), dm_db_col_text(pstStmt, 0));
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  for (u32I = 0u; u32I < BF_USAGE_HOURLY_BUCKET_MAX; u32I++)
  {
    memset(&pstJ->pastHourly[u32I], 0, sizeof(pstJ->pastHourly[u32I]));
    pstJ->pastHourly[u32I].u32Hour = u32I;
    bf_str_copy(pstJ->pastHourly[u32I].acDate, sizeof(pstJ->pastHourly[u32I].acDate), acToday);
  }
  pstJ->u32HourlyCount = BF_USAGE_HOURLY_BUCKET_MAX;

  uq__init_filter(pstJ, DM_TRUE, i64EffStart, i64DayEndUtc, &stF);
  uq__build_where(&stF, acWhere, sizeof(acWhere), &iNext);
  (void)snprintf(
      acSql, sizeof(acSql),
      "SELECT CAST(strftime('%%H', (created_ms + ?%d) / 1000.0, 'unixepoch') AS INTEGER) AS h, "
      "COUNT(*), COALESCE(SUM(input_tokens), 0), COALESCE(SUM(output_tokens), 0), "
      "COALESCE(SUM(cache_read_tokens), 0), COALESCE(SUM(cache_creation_tokens), 0), "
      "COALESCE(SUM(reasoning_tokens), 0), COALESCE(SUM(cost_usd), 0.0) "
      "FROM acct_usage %s "
      "GROUP BY h ORDER BY h ASC;",
      iNext, acWhere);

  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  uq__bind_where(pstStmt, &stF);
  (void)dm_db_bind_int64(pstStmt, iNext, i64TzMs);
  while (DM_DB_ROW == dm_db_step(pstStmt))
  {
    int iH = dm_db_col_int(pstStmt, 0);
    if ((iH >= 0) && (iH < (int)BF_USAGE_HOURLY_BUCKET_MAX))
    {
      bf_usage_hourly_bucket_st *pstH = &pstJ->pastHourly[iH];
      pstH->i64Turns = dm_db_col_int64(pstStmt, 1);
      pstH->i64InputTokens = dm_db_col_int64(pstStmt, 2);
      pstH->i64OutputTokens = dm_db_col_int64(pstStmt, 3);
      pstH->i64CacheReadTokens = dm_db_col_int64(pstStmt, 4);
      pstH->i64CacheCreateTokens = dm_db_col_int64(pstStmt, 5);
      pstH->i64ReasoningTokens = dm_db_col_int64(pstStmt, 6);
      pstH->dCostUsd = usage__clamp_usd(dm_db_col_double(pstStmt, 7));
      pstH->i64TotalTokens =
          uq__total_tokens(pstH->i64InputTokens, pstH->i64OutputTokens, pstH->i64CacheReadTokens,
                           pstH->i64CacheCreateTokens, pstH->i64ReasoningTokens);
      uq__cache_hit(pstH->i64InputTokens, pstH->i64CacheReadTokens, pstH->i64CacheCreateTokens,
                    &pstH->dCacheHitRatio, &pstH->dCacheHitPct);
      if (pstH->i64TotalTokens > i64MaxTok)
        i64MaxTok = pstH->i64TotalTokens;
    }
  }
  dm_db_finalize(pstStmt);
  for (u32I = 0u; u32I < BF_USAGE_HOURLY_BUCKET_MAX; u32I++)
  {
    int64 i64T = pstJ->pastHourly[u32I].i64TotalTokens;
    if ((i64T <= 0) || (i64MaxTok <= 0))
      pstJ->pastHourly[u32I].u32Pct = 4u;
    else
    {
      uint32 u32P = (uint32)((((double)i64T * 100.0) / (double)i64MaxTok) + 0.5);
      pstJ->pastHourly[u32I].u32Pct = (u32P < 12u) ? 12u : ((u32P > 100u) ? 100u : u32P);
    }
  }
  return DM_OK;
}

static int uq__query_vendor_db(dm_in dm_db_st *pstDb, dm_io usage_turns_job_st *pstJ)
{
  dm_stmt_st *pstStmt = NULL;
  uq_filter_bind_st stF;
  char acWhere[128];
  char acSql[768];
  int iNext = 1;
  int64 i64Grand = 0;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  uq__init_filter(pstJ, DM_FALSE, 0, 0, &stF);
  uq__build_where(&stF, acWhere, sizeof(acWhere), &iNext);
  (void)snprintf(
      acSql, sizeof(acSql),
      "SELECT vendor, COUNT(*), COALESCE(SUM(input_tokens), 0), COALESCE(SUM(output_tokens), 0), "
      "COALESCE(SUM(cache_read_tokens), 0), COALESCE(SUM(cache_creation_tokens), 0), "
      "COALESCE(SUM(reasoning_tokens), 0), COALESCE(SUM(cost_usd), 0.0) "
      "FROM acct_usage %s "
      "GROUP BY vendor "
      "ORDER BY (COALESCE(SUM(input_tokens), 0) + COALESCE(SUM(output_tokens), 0) + "
      "COALESCE(SUM(cache_read_tokens), 0) + COALESCE(SUM(cache_creation_tokens), 0) + "
      "COALESCE(SUM(reasoning_tokens), 0)) DESC, COALESCE(SUM(cost_usd), 0.0) DESC, vendor ASC "
      "LIMIT ?%d;",
      acWhere, iNext);

  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  uq__bind_where(pstStmt, &stF);
  (void)dm_db_bind_int64(pstStmt, iNext, (int64)BF_USAGE_VENDOR_BUCKET_MAX);
  while ((pstJ->u32VendorCount < BF_USAGE_VENDOR_BUCKET_MAX) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    bf_usage_vendor_bucket_st *pstV = &pstJ->pastVendors[pstJ->u32VendorCount++];
    memset(pstV, 0, sizeof(*pstV));
    bf_str_copy(pstV->acVendor, sizeof(pstV->acVendor), dm_db_col_text(pstStmt, 0));
    pstV->i64Turns = dm_db_col_int64(pstStmt, 1);
    pstV->i64InputTokens = dm_db_col_int64(pstStmt, 2);
    pstV->i64OutputTokens = dm_db_col_int64(pstStmt, 3);
    pstV->i64CacheReadTokens = dm_db_col_int64(pstStmt, 4);
    pstV->i64CacheCreateTokens = dm_db_col_int64(pstStmt, 5);
    pstV->i64ReasoningTokens = dm_db_col_int64(pstStmt, 6);
    pstV->dCostUsd = usage__clamp_usd(dm_db_col_double(pstStmt, 7));
    pstV->i64TotalTokens =
        uq__total_tokens(pstV->i64InputTokens, pstV->i64OutputTokens, pstV->i64CacheReadTokens,
                         pstV->i64CacheCreateTokens, pstV->i64ReasoningTokens);
    uq__cache_hit(pstV->i64InputTokens, pstV->i64CacheReadTokens, pstV->i64CacheCreateTokens,
                  &pstV->dCacheHitRatio, &pstV->dCacheHitPct);
    i64Grand += pstV->i64TotalTokens;
  }
  dm_db_finalize(pstStmt);
  for (u32I = 0u; u32I < pstJ->u32VendorCount; u32I++)
    pstJ->pastVendors[u32I].u32Pct =
        uq__share_pct(pstJ->pastVendors[u32I].i64TotalTokens, i64Grand);
  return DM_OK;
}

static int uq__query_model_db(dm_in dm_db_st *pstDb, dm_io usage_turns_job_st *pstJ)
{
  dm_stmt_st *pstStmt = NULL;
  uq_filter_bind_st stF;
  char acWhere[128];
  char acSql[768];
  int iNext = 1;
  int64 i64Grand = 0;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  uq__init_filter(pstJ, DM_FALSE, 0, 0, &stF);
  uq__build_where(&stF, acWhere, sizeof(acWhere), &iNext);
  (void)snprintf(
      acSql, sizeof(acSql),
      "SELECT COALESCE(NULLIF(TRIM(model), ''), 'unknown') AS m, MIN(vendor), COUNT(*), "
      "COALESCE(SUM(input_tokens), 0), COALESCE(SUM(output_tokens), 0), "
      "COALESCE(SUM(cache_read_tokens), 0), COALESCE(SUM(cache_creation_tokens), 0), "
      "COALESCE(SUM(reasoning_tokens), 0), COALESCE(SUM(cost_usd), 0.0) "
      "FROM acct_usage %s "
      "GROUP BY m "
      "ORDER BY (COALESCE(SUM(input_tokens), 0) + COALESCE(SUM(output_tokens), 0) + "
      "COALESCE(SUM(cache_read_tokens), 0) + COALESCE(SUM(cache_creation_tokens), 0) + "
      "COALESCE(SUM(reasoning_tokens), 0)) DESC, COALESCE(SUM(cost_usd), 0.0) DESC, m ASC "
      "LIMIT ?%d;",
      acWhere, iNext);

  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  uq__bind_where(pstStmt, &stF);
  (void)dm_db_bind_int64(pstStmt, iNext, (int64)BF_USAGE_MODEL_BUCKET_MAX);
  while ((pstJ->u32ModelCount < BF_USAGE_MODEL_BUCKET_MAX) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    bf_usage_model_bucket_st *pstM = &pstJ->pastModels[pstJ->u32ModelCount++];
    memset(pstM, 0, sizeof(*pstM));
    bf_str_copy(pstM->acModel, sizeof(pstM->acModel), dm_db_col_text(pstStmt, 0));
    bf_str_copy(pstM->acVendor, sizeof(pstM->acVendor), dm_db_col_text(pstStmt, 1));
    pstM->i64Turns = dm_db_col_int64(pstStmt, 2);
    pstM->i64InputTokens = dm_db_col_int64(pstStmt, 3);
    pstM->i64OutputTokens = dm_db_col_int64(pstStmt, 4);
    pstM->i64CacheReadTokens = dm_db_col_int64(pstStmt, 5);
    pstM->i64CacheCreateTokens = dm_db_col_int64(pstStmt, 6);
    pstM->i64ReasoningTokens = dm_db_col_int64(pstStmt, 7);
    pstM->dCostUsd = usage__clamp_usd(dm_db_col_double(pstStmt, 8));
    pstM->i64TotalTokens =
        uq__total_tokens(pstM->i64InputTokens, pstM->i64OutputTokens, pstM->i64CacheReadTokens,
                         pstM->i64CacheCreateTokens, pstM->i64ReasoningTokens);
    uq__cache_hit(pstM->i64InputTokens, pstM->i64CacheReadTokens, pstM->i64CacheCreateTokens,
                  &pstM->dCacheHitRatio, &pstM->dCacheHitPct);
    i64Grand += pstM->i64TotalTokens;
  }
  dm_db_finalize(pstStmt);
  for (u32I = 0u; u32I < pstJ->u32ModelCount; u32I++)
    pstJ->pastModels[u32I].u32Pct = uq__share_pct(pstJ->pastModels[u32I].i64TotalTokens, i64Grand);
  return DM_OK;
}

static int uq__query_proj_bot_db(dm_in dm_db_st *pstDb, dm_io usage_turns_job_st *pstJ,
                                 dm_in bool_t bByBot)
{
  dm_stmt_st *pstStmt = NULL;
  uq_filter_bind_st stF;
  char acWhere[128];
  char acSql[768];
  int iNext = 1;
  int64 i64Grand = 0;
  uint32 u32I = 0u;
  const char *pcCol = (DM_TRUE == bByBot) ? "bot_id" : "proj_id";
  uint32 u32Cap = (DM_TRUE == bByBot) ? BF_USAGE_BOT_BUCKET_MAX : BF_USAGE_PROJ_BUCKET_MAX;
  int iRc = DM_OK;

  uq__init_filter(pstJ, DM_FALSE, 0, 0, &stF);
  uq__build_where(&stF, acWhere, sizeof(acWhere), &iNext);
  (void)snprintf(acSql, sizeof(acSql),
                 "SELECT %s, COUNT(*), COALESCE(SUM(input_tokens), 0), "
                 "COALESCE(SUM(output_tokens), 0), COALESCE(SUM(cache_read_tokens), 0), "
                 "COALESCE(SUM(cache_creation_tokens), 0), COALESCE(SUM(reasoning_tokens), 0), "
                 "COALESCE(SUM(cost_usd), 0.0) FROM acct_usage %s GROUP BY %s "
                 "ORDER BY (COALESCE(SUM(input_tokens), 0) + COALESCE(SUM(output_tokens), 0) + "
                 "COALESCE(SUM(cache_read_tokens), 0) + COALESCE(SUM(cache_creation_tokens), 0) + "
                 "COALESCE(SUM(reasoning_tokens), 0)) DESC, COALESCE(SUM(cost_usd), 0.0) DESC, "
                 "%s ASC LIMIT ?%d;",
                 pcCol, acWhere, pcCol, pcCol, iNext);

  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  uq__bind_where(pstStmt, &stF);
  (void)dm_db_bind_int64(pstStmt, iNext, (int64)u32Cap);
  while (DM_DB_ROW == dm_db_step(pstStmt))
  {
    int64 i64Key = dm_db_col_int64(pstStmt, 0);
    int64 i64T = dm_db_col_int64(pstStmt, 1);
    int64 i64In = dm_db_col_int64(pstStmt, 2);
    int64 i64Out = dm_db_col_int64(pstStmt, 3);
    int64 i64Cr = dm_db_col_int64(pstStmt, 4);
    int64 i64Cc = dm_db_col_int64(pstStmt, 5);
    int64 i64Rs = dm_db_col_int64(pstStmt, 6);
    double dUsd = usage__clamp_usd(dm_db_col_double(pstStmt, 7));
    int64 i64Tot = uq__total_tokens(i64In, i64Out, i64Cr, i64Cc, i64Rs);
    double dRatio = 0.0;
    double dPct = 0.0;
    uq__cache_hit(i64In, i64Cr, i64Cc, &dRatio, &dPct);
    i64Grand += i64Tot;
    if ((DM_TRUE == bByBot) && (pstJ->u32BotCount < BF_USAGE_BOT_BUCKET_MAX))
    {
      bf_usage_bot_bucket_st *pstB = &pstJ->pastBots[pstJ->u32BotCount++];
      *pstB = (bf_usage_bot_bucket_st){.i64BotID = i64Key,
                                       .i64Turns = i64T,
                                       .i64InputTokens = i64In,
                                       .i64OutputTokens = i64Out,
                                       .i64CacheReadTokens = i64Cr,
                                       .i64CacheCreateTokens = i64Cc,
                                       .i64ReasoningTokens = i64Rs,
                                       .i64TotalTokens = i64Tot,
                                       .dCacheHitRatio = dRatio,
                                       .dCacheHitPct = dPct,
                                       .dCostUsd = dUsd};
    }
    else if ((DM_FALSE == bByBot) && (pstJ->u32ProjectCount < BF_USAGE_PROJ_BUCKET_MAX))
    {
      bf_usage_proj_bucket_st *pstP = &pstJ->pastProjects[pstJ->u32ProjectCount++];
      *pstP = (bf_usage_proj_bucket_st){.i64ProjID = i64Key,
                                        .i64Turns = i64T,
                                        .i64InputTokens = i64In,
                                        .i64OutputTokens = i64Out,
                                        .i64CacheReadTokens = i64Cr,
                                        .i64CacheCreateTokens = i64Cc,
                                        .i64ReasoningTokens = i64Rs,
                                        .i64TotalTokens = i64Tot,
                                        .dCacheHitRatio = dRatio,
                                        .dCacheHitPct = dPct,
                                        .dCostUsd = dUsd};
    }
  }
  dm_db_finalize(pstStmt);
  if (DM_TRUE == bByBot)
  {
    for (u32I = 0u; u32I < pstJ->u32BotCount; u32I++)
      pstJ->pastBots[u32I].u32Pct = uq__share_pct(pstJ->pastBots[u32I].i64TotalTokens, i64Grand);
  }
  else
  {
    for (u32I = 0u; u32I < pstJ->u32ProjectCount; u32I++)
      pstJ->pastProjects[u32I].u32Pct =
          uq__share_pct(pstJ->pastProjects[u32I].i64TotalTokens, i64Grand);
  }
  return DM_OK;
}

static int uq__query_turns_rows_db(dm_in dm_db_st *pstDb, dm_io usage_turns_job_st *pstJ)
{
  dm_stmt_st *pstStmt = NULL;
  uq_filter_bind_st stF;
  char acWhere[128];
  char acSql[512];
  int iNext = 1;
  int iRc = DM_OK;

  if ((0u == pstJ->u32Limit) || (NULL == pstJ->pastRows))
    return DM_OK;
  uq__init_filter(pstJ, DM_FALSE, 0, 0, &stF);
  uq__build_where(&stF, acWhere, sizeof(acWhere), &iNext);
  (void)snprintf(
      acSql, sizeof(acSql),
      "SELECT id, proj_id, bot_id, conv_id, turn_id, vendor, model, "
      "input_tokens, output_tokens, cache_read_tokens, cache_creation_tokens, reasoning_tokens, "
      "cost_usd, ttft_ms, gen_ms, tps, data_source, created_ms "
      "FROM acct_usage %s "
      "ORDER BY created_ms DESC, id DESC LIMIT ?%d;",
      acWhere, iNext);
  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  uq__bind_where(pstStmt, &stF);
  (void)dm_db_bind_int64(pstStmt, iNext, (int64)pstJ->u32Limit);
  while ((pstJ->u32Count < pstJ->u32Limit) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    bf_usage_turn_row_st *pstR = &pstJ->pastRows[pstJ->u32Count++];
    memset(pstR, 0, sizeof(*pstR));
    pstR->i64ID = dm_db_col_int64(pstStmt, 0);
    pstR->i64ProjID = dm_db_col_int64(pstStmt, 1);
    pstR->i64BotID = dm_db_col_int64(pstStmt, 2);
    pstR->i64ConvID = dm_db_col_int64(pstStmt, 3);
    pstR->i64TurnID = dm_db_col_int64(pstStmt, 4);
    bf_str_copy(pstR->acVendor, sizeof(pstR->acVendor), dm_db_col_text(pstStmt, 5));
    bf_str_copy(pstR->acModel, sizeof(pstR->acModel), dm_db_col_text(pstStmt, 6));
    pstR->i64InputTokens = dm_db_col_int64(pstStmt, 7);
    pstR->i64OutputTokens = dm_db_col_int64(pstStmt, 8);
    pstR->i64CacheReadTokens = dm_db_col_int64(pstStmt, 9);
    pstR->i64CacheCreateTokens = dm_db_col_int64(pstStmt, 10);
    pstR->i64ReasoningTokens = dm_db_col_int64(pstStmt, 11);
    pstR->dCostUsd = usage__clamp_usd(dm_db_col_double(pstStmt, 12));
    pstR->i64TtftMs = dm_db_col_int64(pstStmt, 13);
    pstR->i64GenMs = dm_db_col_int64(pstStmt, 14);
    pstR->dTps = dm_db_col_double(pstStmt, 15);
    bf_str_copy(pstR->acDataSource, sizeof(pstR->acDataSource), dm_db_col_text(pstStmt, 16));
    pstR->i64CreatedMs = dm_db_col_int64(pstStmt, 17);
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static int uq__query_turns_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  usage_turns_job_st *pstJ = (usage_turns_job_st *)pvUser;
  int iRc = uq__query_summary_db(pstDb, pstJ);
  if (DM_OK == iRc)
    iRc = uq__query_daily_db(pstDb, pstJ);
  if (DM_OK == iRc)
    iRc = uq__query_hourly_db(pstDb, pstJ);
  if (DM_OK == iRc)
    iRc = uq__query_vendor_db(pstDb, pstJ);
  if (DM_OK == iRc)
    iRc = uq__query_model_db(pstDb, pstJ);
  if (DM_OK == iRc)
    iRc = uq__query_proj_bot_db(pstDb, pstJ, DM_FALSE);
  if (DM_OK == iRc)
    iRc = uq__query_proj_bot_db(pstDb, pstJ, DM_TRUE);
  if (DM_OK == iRc)
    iRc = uq__query_turns_rows_db(pstDb, pstJ);
  return iRc;
}

static void uq__free_job(dm_io usage_turns_job_st *pstJ)
{
  if (NULL == pstJ)
    return;
  if (NULL != pstJ->pastBots)
    dm_free_tag(pstJ->pastBots);
  if (NULL != pstJ->pastProjects)
    dm_free_tag(pstJ->pastProjects);
  if (NULL != pstJ->pastModels)
    dm_free_tag(pstJ->pastModels);
  if (NULL != pstJ->pastVendors)
    dm_free_tag(pstJ->pastVendors);
  if (NULL != pstJ->pastHourly)
    dm_free_tag(pstJ->pastHourly);
  if (NULL != pstJ->pastDaily)
    dm_free_tag(pstJ->pastDaily);
  if (NULL != pstJ->pastRows)
    dm_free_tag(pstJ->pastRows);
  dm_free_tag(pstJ);
}

static void uq__query_turns_done(dm_in int iRc, dm_io void *pvUser)
{
  usage_turns_job_st *pstJ = (usage_turns_job_st *)pvUser;
  bool_t bCur = ((pstJ->u32Epoch == usage__epoch_get()) && (DM_TRUE == usage__is_inited()))
                    ? DM_TRUE
                    : DM_FALSE;
  bf_usage_query_res_st stRes;

  memset(&stRes, 0, sizeof(stRes));
  stRes.stSum = pstJ->stSum;
  stRes.pastRows = pstJ->pastRows;
  stRes.u32Count = pstJ->u32Count;
  stRes.pastDaily = pstJ->pastDaily;
  stRes.u32DailyCount = pstJ->u32DailyCount;
  stRes.pastHourly = pstJ->pastHourly;
  stRes.u32HourlyCount = pstJ->u32HourlyCount;
  stRes.pastVendors = pstJ->pastVendors;
  stRes.u32VendorCount = pstJ->u32VendorCount;
  stRes.pastModels = pstJ->pastModels;
  stRes.u32ModelCount = pstJ->u32ModelCount;
  stRes.pastProjects = pstJ->pastProjects;
  stRes.u32ProjectCount = pstJ->u32ProjectCount;
  stRes.pastBots = pstJ->pastBots;
  stRes.u32BotCount = pstJ->u32BotCount;
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone((DM_TRUE == bCur) ? iRc : BF_ACCT_E_SWITCHING, (DM_TRUE == bCur) ? &stRes : NULL,
                 pstJ->pvUser);
  }
  uq__free_job(pstJ);
}

int usage_query_turns(dm_in int64 i64ProjID, dm_in const char *pcVendorOpt, dm_in int64 i64SinceMs,
                      dm_in int32 i32TzOffsetMin, dm_in uint32 u32Limit,
                      dm_in bf_usage_turns_cb pfDone, dm_io void *pvUser)
{
  usage_turns_job_st *pstJ = NULL;
  uint32 u32Lim = (0u == u32Limit) ? BF_USAGE_TURNS_QUERY_MAX : u32Limit;
  int32 i32Tz = i32TzOffsetMin;
  int iRc = DM_OK;

  if (NULL == pfDone)
    return DM_INVALID;
  if (u32Lim > BF_USAGE_TURNS_QUERY_MAX)
    u32Lim = BF_USAGE_TURNS_QUERY_MAX;
  if (i32Tz < -BF_USAGE_TZ_OFFSET_MIN_LIMIT)
    i32Tz = -BF_USAGE_TZ_OFFSET_MIN_LIMIT;
  if (i32Tz > BF_USAGE_TZ_OFFSET_MIN_LIMIT)
    i32Tz = BF_USAGE_TZ_OFFSET_MIN_LIMIT;
  pstJ = (usage_turns_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  if (u32Lim > 0u)
    pstJ->pastRows =
        (bf_usage_turn_row_st *)dm_calloc_tag(u32Lim, sizeof(*pstJ->pastRows), DM_MEM_TAG_SCENARIO);
  pstJ->pastDaily = (bf_usage_daily_bucket_st *)dm_calloc_tag(
      BF_USAGE_DAILY_BUCKET_MAX, sizeof(*pstJ->pastDaily), DM_MEM_TAG_SCENARIO);
  pstJ->pastHourly = (bf_usage_hourly_bucket_st *)dm_calloc_tag(
      BF_USAGE_HOURLY_BUCKET_MAX, sizeof(*pstJ->pastHourly), DM_MEM_TAG_SCENARIO);
  pstJ->pastVendors = (bf_usage_vendor_bucket_st *)dm_calloc_tag(
      BF_USAGE_VENDOR_BUCKET_MAX, sizeof(*pstJ->pastVendors), DM_MEM_TAG_SCENARIO);
  pstJ->pastModels = (bf_usage_model_bucket_st *)dm_calloc_tag(
      BF_USAGE_MODEL_BUCKET_MAX, sizeof(*pstJ->pastModels), DM_MEM_TAG_SCENARIO);
  pstJ->pastProjects = (bf_usage_proj_bucket_st *)dm_calloc_tag(
      BF_USAGE_PROJ_BUCKET_MAX, sizeof(*pstJ->pastProjects), DM_MEM_TAG_SCENARIO);
  pstJ->pastBots = (bf_usage_bot_bucket_st *)dm_calloc_tag(
      BF_USAGE_BOT_BUCKET_MAX, sizeof(*pstJ->pastBots), DM_MEM_TAG_SCENARIO);
  if (((u32Lim > 0u) && (NULL == pstJ->pastRows)) || (NULL == pstJ->pastDaily) ||
      (NULL == pstJ->pastHourly) || (NULL == pstJ->pastVendors) || (NULL == pstJ->pastModels) ||
      (NULL == pstJ->pastProjects) || (NULL == pstJ->pastBots))
  {
    uq__free_job(pstJ);
    return DM_ALLOC;
  }
  pstJ->u32Epoch = usage__epoch_get();
  pstJ->i64ProjID = i64ProjID;
  bf_str_copy(pstJ->acVendor, sizeof(pstJ->acVendor), pcVendorOpt);
  pstJ->i64SinceMs = (i64SinceMs > 0) ? i64SinceMs : 0;
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->i32TzOffsetMin = i32Tz;
  pstJ->u32Limit = u32Lim;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(uq__query_turns_job, uq__query_turns_done, pstJ);
  if (DM_OK != iRc)
  {
    uq__free_job(pstJ);
    return iRc;
  }
  return DM_OK;
}
