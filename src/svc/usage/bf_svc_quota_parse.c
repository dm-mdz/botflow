/**
 ******************************************************************************
 * @file    bf_svc_quota_parse.c
 * @brief   M6 无状态厂商订阅额度 JSON 解析器（Antigravity + Codex app-server，
 *          自 bf_svc_quota.c 拆出并扁平化 usage_quota_parse_agy_json）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.quota.parse"

#include "bf_svc_usage_priv.h"
#include "common/bf_common_util.h"

#include <dm/json.h>

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define BF_QUOTA_PARSE_AGY_CAP (128u * 1024u)
#define BF_QUOTA_PARSE_CODEX_CAP (128u * 1024u)

/* ======================== Antigravity JSON 解析 ======================== */

static const char *quota__normalize_agy_window(dm_in const char *pcWin)
{
  if ((NULL == pcWin) || ('\0' == pcWin[0]))
  {
    return "unknown";
  }
  if ((0 == strcmp(pcWin, "weekly")) || (0 == strcmp(pcWin, "week")) ||
      (0 == strcmp(pcWin, "7day")) || (0 == strcmp(pcWin, "7days")) ||
      (0 == strcmp(pcWin, "7_day")) || (0 == strcmp(pcWin, "7d")))
  {
    return "7d";
  }
  if ((0 == strcmp(pcWin, "5hour")) || (0 == strcmp(pcWin, "5hours")) ||
      (0 == strcmp(pcWin, "5_hour")) || (0 == strcmp(pcWin, "5h")))
  {
    return "5h";
  }
  return pcWin;
}

static bool_t quota__agy_root_has_group0(dm_in const dm_json_val_t *pstRoot,
                                         dm_in const char *pcRoot)
{
  static const char *const s_apcKeys[] = {"name", "label", "model", "title"};
  char acProbePtr[128];
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcKeys); u32I++)
  {
    (void)snprintf(acProbePtr, sizeof(acProbePtr), "%s/0/%s", pcRoot, s_apcKeys[u32I]);
    if (NULL != dm_json_str(pstRoot, acProbePtr, NULL))
    {
      return DM_TRUE;
    }
  }
  for (u32I = 0u; u32I < 8u; u32I++)
  {
    (void)snprintf(acProbePtr, sizeof(acProbePtr), "%s/0/buckets/%u/remaining_fraction", pcRoot,
                   (unsigned)u32I);
    if (dm_json_double(pstRoot, acProbePtr, -999.0) > -900.0)
    {
      return DM_TRUE;
    }
    (void)snprintf(acProbePtr, sizeof(acProbePtr), "%s/0/buckets/%u/remaining_ratio", pcRoot,
                   (unsigned)u32I);
    if (dm_json_double(pstRoot, acProbePtr, -999.0) > -900.0)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static const char *quota__agy_find_groups_root(dm_in const dm_json_val_t *pstRoot)
{
  static const char *const s_apcRoots[] = {"/command/data/groups", "/data/groups", "/groups"};
  uint32 u32R = 0u;

  for (u32R = 0u; u32R < (uint32)ARRAY_SIZE(s_apcRoots); u32R++)
  {
    if (DM_TRUE == quota__agy_root_has_group0(pstRoot, s_apcRoots[u32R]))
    {
      return s_apcRoots[u32R];
    }
  }
  return NULL;
}

static int64 quota__agy_parse_bucket_reset(dm_in const dm_json_val_t *pstRoot,
                                           dm_in const char *pcGroupRoot, dm_in uint32 u32G,
                                           dm_in uint32 u32B)
{
  char acPtr[128];
  const char *pcReset = NULL;
  int64 i64Reset = 0;

  (void)snprintf(acPtr, sizeof(acPtr), "%s/%u/buckets/%u/reset_time", pcGroupRoot, (unsigned)u32G,
                 (unsigned)u32B);
  pcReset = dm_json_str(pstRoot, acPtr, NULL);
  if ((NULL == pcReset) || ('\0' == pcReset[0]))
  {
    (void)snprintf(acPtr, sizeof(acPtr), "%s/%u/buckets/%u/reset_at", pcGroupRoot, (unsigned)u32G,
                   (unsigned)u32B);
    pcReset = dm_json_str(pstRoot, acPtr, NULL);
  }
  if ((NULL != pcReset) && ('\0' != pcReset[0]))
  {
    i64Reset = quota__parse_iso8601_ms(pcReset);
  }
  if (0 == i64Reset)
  {
    (void)snprintf(acPtr, sizeof(acPtr), "%s/%u/buckets/%u/reset_ms", pcGroupRoot, (unsigned)u32G,
                   (unsigned)u32B);
    i64Reset = quota__normalize_epoch_ms(dm_json_int(pstRoot, acPtr, 0));
  }
  if (0 == i64Reset)
  {
    (void)snprintf(acPtr, sizeof(acPtr), "%s/%u/buckets/%u/reset_at", pcGroupRoot, (unsigned)u32G,
                   (unsigned)u32B);
    i64Reset = quota__normalize_epoch_ms(dm_json_int(pstRoot, acPtr, 0));
  }
  if (0 == i64Reset)
  {
    (void)snprintf(acPtr, sizeof(acPtr), "%s/%u/buckets/%u/reset_epoch", pcGroupRoot,
                   (unsigned)u32G, (unsigned)u32B);
    i64Reset = quota__normalize_epoch_ms(dm_json_int(pstRoot, acPtr, 0));
  }
  return i64Reset;
}

static bool_t quota__agy_bucket_is_tighter(dm_in const bf_quota_bucket_st *pstCand,
                                           dm_in const bf_quota_bucket_st *pstWin)
{
  bool_t bCandGem = DM_FALSE;
  bool_t bWinGem = DM_FALSE;

  if (NULL == pstWin)
  {
    return DM_TRUE;
  }
  if (pstCand->dRemainingRatio < (pstWin->dRemainingRatio - 1e-9))
  {
    return DM_TRUE;
  }
  if (pstCand->dRemainingRatio > (pstWin->dRemainingRatio + 1e-9))
  {
    return DM_FALSE;
  }
  bCandGem = bf_contains_ci(pstCand->acGroup, "gemini");
  bWinGem = bf_contains_ci(pstWin->acGroup, "gemini");
  if (bCandGem != bWinGem)
  {
    return bCandGem;
  }
  if ((pstCand->i64ResetMs > 0) &&
      ((0 == pstWin->i64ResetMs) || (pstCand->i64ResetMs < pstWin->i64ResetMs)))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static void quota__agy_apply_paired_summary(dm_io bf_quota_info_st *pstOut,
                                            dm_in const uint32 *pau32BucketGrpIdx)
{
  const bf_quota_bucket_st *pstWin = NULL;
  uint32 u32WinIdx = 0u;
  uint32 u32WinGrp = 0u;
  int64 i64SameGrpReset = 0;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < pstOut->u32BucketCount; u32I++)
  {
    const bf_quota_bucket_st *pstB = &pstOut->astBuckets[u32I];
    if (DM_TRUE == quota__agy_bucket_is_tighter(pstB, pstWin))
    {
      pstWin = pstB;
      u32WinIdx = u32I;
    }
  }
  if (NULL == pstWin)
  {
    pstOut->dRemainingRatio = 1.0;
    pstOut->i64ResetMs = 0;
    return;
  }
  pstOut->dRemainingRatio = quota__clamp_ratio(pstWin->dRemainingRatio);
  if (pstWin->i64ResetMs > 0)
  {
    pstOut->i64ResetMs = pstWin->i64ResetMs;
    return;
  }
  /* 仅在同源组索引 (pau32BucketGrpIdx) 桶内回退最早非零 reset_ms，严禁按展示名串池 */
  u32WinGrp = pau32BucketGrpIdx[u32WinIdx];
  for (u32I = 0u; u32I < pstOut->u32BucketCount; u32I++)
  {
    const bf_quota_bucket_st *pstB = &pstOut->astBuckets[u32I];
    if ((pau32BucketGrpIdx[u32I] == u32WinGrp) && (pstB->i64ResetMs > 0) &&
        ((0 == i64SameGrpReset) || (pstB->i64ResetMs < i64SameGrpReset)))
    {
      i64SameGrpReset = pstB->i64ResetMs;
    }
  }
  pstOut->i64ResetMs = i64SameGrpReset;
}

static const char *quota__agy_resolve_group_name(dm_in const dm_json_val_t *pstRoot,
                                                 dm_in const char *pcGroupRoot, dm_in uint32 u32G)
{
  static const char *const s_apcKeys[] = {"name", "label", "model", "title"};
  char acPtr[128];
  uint32 u32K = 0u;

  for (u32K = 0u; u32K < (uint32)ARRAY_SIZE(s_apcKeys); u32K++)
  {
    const char *pcVal = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "%s/%u/%s", pcGroupRoot, (unsigned)u32G, s_apcKeys[u32K]);
    pcVal = dm_json_str(pstRoot, acPtr, NULL);
    if ((NULL != pcVal) && ('\0' != pcVal[0]))
    {
      return pcVal;
    }
  }
  return NULL;
}

static bool_t quota__agy_parse_one_group(dm_in const dm_json_val_t *pstRoot,
                                         dm_in const char *pcGroupRoot, dm_in uint32 u32G,
                                         dm_io bf_quota_info_st *pstOut,
                                         dm_io uint32 *pau32BucketGrpIdx)
{
  char acPtr[128];
  const char *pcGrp = NULL;
  uint32 u32B = 0u;
  bool_t bAnyInGroup = DM_FALSE;

  pcGrp = quota__agy_resolve_group_name(pstRoot, pcGroupRoot, u32G);

  for (u32B = 0u; (u32B < 8u) && (pstOut->u32BucketCount < BF_QUOTA_BUCKET_MAX); u32B++)
  {
    double dFrac = -999.0;
    const char *pcWin = NULL;
    int64 i64Reset = 0;
    uint32 u32Idx = 0u;
    bf_quota_bucket_st *pstDst = NULL;

    (void)snprintf(acPtr, sizeof(acPtr), "%s/%u/buckets/%u/remaining_fraction", pcGroupRoot,
                   (unsigned)u32G, (unsigned)u32B);
    dFrac = dm_json_double(pstRoot, acPtr, -999.0);
    if (dFrac < -900.0)
    {
      (void)snprintf(acPtr, sizeof(acPtr), "%s/%u/buckets/%u/remaining_ratio", pcGroupRoot,
                     (unsigned)u32G, (unsigned)u32B);
      dFrac = dm_json_double(pstRoot, acPtr, -999.0);
    }
    if (dFrac < -900.0)
    {
      continue;
    }
    bAnyInGroup = DM_TRUE;
    dFrac = quota__clamp_ratio(dFrac);

    (void)snprintf(acPtr, sizeof(acPtr), "%s/%u/buckets/%u/window", pcGroupRoot, (unsigned)u32G,
                   (unsigned)u32B);
    pcWin = dm_json_str(pstRoot, acPtr, "");
    i64Reset = quota__agy_parse_bucket_reset(pstRoot, pcGroupRoot, u32G, u32B);

    u32Idx = pstOut->u32BucketCount++;
    pau32BucketGrpIdx[u32Idx] = u32G;
    pstDst = &pstOut->astBuckets[u32Idx];
    bf_str_copy(pstDst->acGroup, sizeof(pstDst->acGroup),
                ((NULL != pcGrp) && ('\0' != pcGrp[0])) ? pcGrp : "Antigravity");
    bf_str_copy(pstDst->acWindow, sizeof(pstDst->acWindow), quota__normalize_agy_window(pcWin));
    pstDst->dRemainingRatio = dFrac;
    pstDst->i64ResetMs = i64Reset;
  }
  return ((NULL == pcGrp) && (DM_FALSE == bAnyInGroup)) ? DM_FALSE : DM_TRUE;
}

int usage_quota_parse_agy_json(dm_in const char *pcJson, dm_in size_t uLen,
                               dm_out bf_quota_info_st *pstOut)
{
  const char *pcStart = pcJson;
  size_t uRem = uLen;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcGroupRoot = NULL;
  const char *pcPlan = NULL;
  uint32 au32BucketGrpIdx[BF_QUOTA_BUCKET_MAX];
  uint32 u32G = 0u;

  if ((NULL == pcJson) || (0u == uLen) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  memset(au32BucketGrpIdx, 0, sizeof(au32BucketGrpIdx));
  bf_str_copy(pstOut->acVendor, sizeof(pstOut->acVendor), "agy");
  pstOut->dRemainingRatio = -1.0;

  while ((uRem > 0u) && ('{' != *pcStart))
  {
    pcStart++;
    uRem--;
  }
  if (0u == uRem)
  {
    return DM_INVALID;
  }
  pstDoc = dm_json_read(pcStart, uRem, BF_QUOTA_PARSE_AGY_CAP, NULL);
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcGroupRoot = quota__agy_find_groups_root(pstRoot);
  if (NULL == pcGroupRoot)
  {
    dm_json_doc_free(pstDoc);
    return DM_INVALID;
  }

  for (u32G = 0u; (u32G < 16u) && (pstOut->u32BucketCount < BF_QUOTA_BUCKET_MAX); u32G++)
  {
    if (DM_FALSE ==
        quota__agy_parse_one_group(pstRoot, pcGroupRoot, u32G, pstOut, au32BucketGrpIdx))
    {
      break;
    }
  }

  pcPlan = dm_json_str(pstRoot, "/plan", NULL);
  if ((NULL == pcPlan) || ('\0' == pcPlan[0]))
  {
    pcPlan = dm_json_str(pstRoot, "/command/data/plan", NULL);
  }
  if ((NULL == pcPlan) || ('\0' == pcPlan[0]))
  {
    pcPlan = dm_json_str(pstRoot, "/data/plan", NULL);
  }
  bf_str_copy(pstOut->acPlan, sizeof(pstOut->acPlan),
              ((NULL != pcPlan) && ('\0' != pcPlan[0])) ? pcPlan : "Antigravity");
  dm_json_doc_free(pstDoc);
  if (0u == pstOut->u32BucketCount)
  {
    return DM_INVALID;
  }
  pstOut->bValid = DM_TRUE;
  pstOut->bStale = DM_FALSE;
  quota__agy_apply_paired_summary(pstOut, au32BucketGrpIdx);
  bf_str_copy(pstOut->acDataSource, sizeof(pstOut->acDataSource), "exact");
  pstOut->i64UpdatedMs = bf_now_utc_ms();
  pstOut->iLastErr = DM_OK;
  return DM_OK;
}

/* ======================== BF-400 Codex 原生 app-server 额度 ======================== */

static void quota__format_window_mins(dm_in int64 i64Mins, dm_out char *pcOut, dm_in size_t uCap)
{
  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  pcOut[0] = '\0';
  if (i64Mins <= 0)
  {
    return;
  }
  if (0 == (i64Mins % 1440LL))
  {
    (void)snprintf(pcOut, uCap, "%lldd", (long long)(i64Mins / 1440LL));
  }
  else if (0 == (i64Mins % 60LL))
  {
    (void)snprintf(pcOut, uCap, "%lldh", (long long)(i64Mins / 60LL));
  }
  else
  {
    (void)snprintf(pcOut, uCap, "%lldm", (long long)i64Mins);
  }
}

static bool_t quota__codex_plan_no_5h(dm_in const char *pcPlan)
{
  if ((NULL == pcPlan) || ('\0' == pcPlan[0]))
  {
    return DM_FALSE;
  }
  return ((DM_TRUE == bf_contains_ci(pcPlan, "pro")) ||
          (DM_TRUE == bf_contains_ci(pcPlan, "10x")) ||
          (DM_TRUE == bf_contains_ci(pcPlan, "20x")) || (DM_TRUE == bf_contains_ci(pcPlan, "50x")))
             ? DM_TRUE
             : DM_FALSE;
}

static const char *quota__codex_find_base(dm_in const dm_json_val_t *pstRoot)
{
  static const char *const s_apcBases[] = {"/result/rateLimits", "/result/rate_limits",
                                           "/rateLimits", "/rate_limits", ""};
  static const char *const s_apcProbes[] = {"primary/usedPercent", "secondary/usedPercent",
                                            "primary/used_percent", "secondary/used_percent"};
  uint32 u32B = 0u;
  uint32 u32P = 0u;

  for (u32B = 0u; u32B < (uint32)ARRAY_SIZE(s_apcBases); u32B++)
  {
    for (u32P = 0u; u32P < (uint32)ARRAY_SIZE(s_apcProbes); u32P++)
    {
      char acPtr[128];
      (void)snprintf(acPtr, sizeof(acPtr), "%s/%s", s_apcBases[u32B], s_apcProbes[u32P]);
      if (dm_json_double(pstRoot, acPtr, -1.0) >= 0.0)
      {
        return s_apcBases[u32B];
      }
    }
  }
  return NULL;
}

static const char *quota__codex_read_plan(dm_in const dm_json_val_t *pstRoot,
                                          dm_in const char *pcBase)
{
  static const char *const s_apcFallbacks[] = {"/result/planType", "/result/plan_type", "/planType",
                                               "/plan_type"};
  char acPtr[128];
  const char *pcPlan = NULL;
  uint32 u32I = 0u;

  (void)snprintf(acPtr, sizeof(acPtr), "%s/planType", pcBase);
  pcPlan = dm_json_str(pstRoot, acPtr, NULL);
  if ((NULL == pcPlan) || ('\0' == pcPlan[0]))
  {
    (void)snprintf(acPtr, sizeof(acPtr), "%s/plan_type", pcBase);
    pcPlan = dm_json_str(pstRoot, acPtr, NULL);
  }
  for (u32I = 0u;
       ((NULL == pcPlan) || ('\0' == pcPlan[0])) && (u32I < (uint32)ARRAY_SIZE(s_apcFallbacks));
       u32I++)
  {
    pcPlan = dm_json_str(pstRoot, s_apcFallbacks[u32I], NULL);
  }
  return pcPlan;
}

static void quota__parse_codex_bucket(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcBase,
                                      dm_in const char *pcSlotKey, dm_in bool_t bSkipSubDaily,
                                      dm_in bool_t bForceOverall, dm_io bf_quota_info_st *pstOut,
                                      dm_io double *pdMinRatio, dm_io int64 *pi64EarliestReset)
{
  char acPtr[128];
  double dUsedPct = -1.0;
  int64 i64Mins = 0;
  int64 i64Reset = 0;
  double dRemain = 0.0;
  char acWin[24];
  bf_quota_bucket_st *pstB = NULL;

  if (pstOut->u32BucketCount >= BF_QUOTA_BUCKET_MAX)
  {
    return;
  }
  (void)snprintf(acPtr, sizeof(acPtr), "%s/%s/usedPercent", pcBase, pcSlotKey);
  dUsedPct = dm_json_double(pstRoot, acPtr, -1.0);
  if (dUsedPct < 0.0)
  {
    (void)snprintf(acPtr, sizeof(acPtr), "%s/%s/used_percent", pcBase, pcSlotKey);
    dUsedPct = dm_json_double(pstRoot, acPtr, -1.0);
  }
  if (dUsedPct < 0.0)
  {
    return;
  }

  (void)snprintf(acPtr, sizeof(acPtr), "%s/%s/windowDurationMins", pcBase, pcSlotKey);
  i64Mins = dm_json_int(pstRoot, acPtr, 0);
  if (i64Mins <= 0)
  {
    (void)snprintf(acPtr, sizeof(acPtr), "%s/%s/window_minutes", pcBase, pcSlotKey);
    i64Mins = dm_json_int(pstRoot, acPtr, 0);
  }
  if (i64Mins <= 0)
  {
    (void)snprintf(acPtr, sizeof(acPtr), "%s/%s/window_duration_mins", pcBase, pcSlotKey);
    i64Mins = dm_json_int(pstRoot, acPtr, 0);
  }

  /* BF-766: Pro / 10x / 20x / 50x 账号无 5h 滚动窗限制，过滤亚日级 (<1440m) 窗口 */
  if ((DM_TRUE == bSkipSubDaily) && (i64Mins > 0) && (i64Mins < 1440LL))
  {
    return;
  }

  (void)snprintf(acPtr, sizeof(acPtr), "%s/%s/resetsAt", pcBase, pcSlotKey);
  i64Reset = quota__normalize_epoch_ms(dm_json_int(pstRoot, acPtr, 0));
  if (0 == i64Reset)
  {
    (void)snprintf(acPtr, sizeof(acPtr), "%s/%s/resets_at", pcBase, pcSlotKey);
    i64Reset = quota__normalize_epoch_ms(dm_json_int(pstRoot, acPtr, 0));
  }

  dRemain = quota__clamp_ratio((100.0 - dUsedPct) / 100.0);
  acWin[0] = '\0';
  if (DM_FALSE == bForceOverall)
  {
    quota__format_window_mins(i64Mins, acWin, sizeof(acWin));
  }
  pstB = &pstOut->astBuckets[pstOut->u32BucketCount++];
  bf_str_copy(pstB->acGroup, sizeof(pstB->acGroup), "Codex");
  bf_str_copy(pstB->acWindow, sizeof(pstB->acWindow), ('\0' != acWin[0]) ? acWin : "overall");
  pstB->dRemainingRatio = dRemain;
  pstB->i64ResetMs = i64Reset;

  if (dRemain < *pdMinRatio)
  {
    *pdMinRatio = dRemain;
  }
  if ((i64Reset > 0) && ((0 == *pi64EarliestReset) || (i64Reset < *pi64EarliestReset)))
  {
    *pi64EarliestReset = i64Reset;
  }
}

int usage_quota_parse_codex_app_server_json(dm_in const char *pcJson, dm_in size_t uLen,
                                            dm_out bf_quota_info_st *pstOut)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcBase = NULL;
  const char *pcPlan = NULL;
  bool_t bNo5hPlan = DM_FALSE;
  double dMinRatio = 2.0;
  int64 i64EarliestReset = 0;

  if ((NULL == pcJson) || (0u == uLen) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acVendor, sizeof(pstOut->acVendor), "codex");
  pstOut->dRemainingRatio = -1.0;

  pstDoc = dm_json_read(pcJson, uLen, BF_QUOTA_PARSE_CODEX_CAP, NULL);
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  pcBase = quota__codex_find_base(pstRoot);
  if (NULL == pcBase)
  {
    dm_json_doc_free(pstDoc);
    return DM_INVALID;
  }

  pcPlan = quota__codex_read_plan(pstRoot, pcBase);
  bNo5hPlan = quota__codex_plan_no_5h(pcPlan);
  bf_str_copy(pstOut->acPlan, sizeof(pstOut->acPlan),
              ((NULL != pcPlan) && ('\0' != pcPlan[0])) ? pcPlan : "Codex");

  quota__parse_codex_bucket(pstRoot, pcBase, "primary", bNo5hPlan, DM_FALSE, pstOut, &dMinRatio,
                            &i64EarliestReset);
  quota__parse_codex_bucket(pstRoot, pcBase, "secondary", bNo5hPlan, DM_FALSE, pstOut, &dMinRatio,
                            &i64EarliestReset);
  /* BF-766: 若 Pro/10x-50x 仅下发单槽且无 >=1440m 槽，保底以 overall 展示，绝不合成 5h */
  if ((DM_TRUE == bNo5hPlan) && (0u == pstOut->u32BucketCount))
  {
    quota__parse_codex_bucket(pstRoot, pcBase, "primary", DM_FALSE, DM_TRUE, pstOut, &dMinRatio,
                              &i64EarliestReset);
    quota__parse_codex_bucket(pstRoot, pcBase, "secondary", DM_FALSE, DM_TRUE, pstOut, &dMinRatio,
                              &i64EarliestReset);
  }
  dm_json_doc_free(pstDoc);

  if (0u == pstOut->u32BucketCount)
  {
    return DM_INVALID;
  }
  pstOut->bValid = DM_TRUE;
  pstOut->bStale = DM_FALSE;
  pstOut->dRemainingRatio = (dMinRatio <= 1.0) ? dMinRatio : 1.0;
  pstOut->i64ResetMs = i64EarliestReset;
  bf_str_copy(pstOut->acDataSource, sizeof(pstOut->acDataSource), "exact");
  pstOut->i64UpdatedMs = bf_now_utc_ms();
  pstOut->iLastErr = DM_OK;
  return DM_OK;
}
