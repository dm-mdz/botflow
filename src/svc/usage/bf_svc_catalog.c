/**
 ******************************************************************************
 * @file    bf_svc_catalog.c
 * @brief   M6 模型目录查询、定价计算、经 M1 proc_run_isolated 脱敏执行的 CLI 探针，
 *          以及 acct_provider（含 UPDATE）与 acct_asset / acct_asset_assign 管理实现。
 *          严格直接消费 schema 生成桩 bf_catalog_gen.h（0 手写副本）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.catalog"

#include "../proc/bf_svc_proc.h"
#include "bf_svc_catalog_priv.h"
#include "bf_svc_usage_priv.h"
#include "common/bf_common_util.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#ifndef BF_SEC_E_SENSITIVE_REQUIRED
#define BF_SEC_E_SENSITIVE_REQUIRED (-202004)
#endif

#define BF_CAT_PROBE_TIMEOUT_MS 5000u
#define BF_CAT_PROBE_OUT_CAP 2048u
#define BF_CAT_PROVIDER_LIST_MAX 128u

typedef struct bf_cat_probe_state
{
  bf_cat_probe_item_st astItems[BF_VENDOR_COUNT];
  uint32 u32Count;
} bf_cat_probe_state_st;

static bf_cat_probe_state_st g_stCatProbe;
static bf_cat_probe_state_st g_stCatBasePathProbe;
static uint32 g_u32CatProbeEpoch = 0u;
static uint32 g_u32CatProbeWorkInFlight = 0u;
static _Atomic int g_iCatProbeAbort = 0;
static bf_acct_vault_upsert_fn g_pfCatVaultUpsert = NULL;
static void *g_pvCatVaultUser = NULL;
static bf_cat_probe_updated_fn g_pfCatProbeUpdated = NULL;
static void *g_pvCatProbeUpdatedUser = NULL;

void acct_provider_set_vault_hook(dm_in bf_acct_vault_upsert_fn pfVaultUpsert, dm_io void *pvUser)
{
  g_pfCatVaultUpsert = pfVaultUpsert;
  g_pvCatVaultUser = pvUser;
}

void catalog_probe_set_on_updated_hook(dm_in bf_cat_probe_updated_fn pfHook, dm_io void *pvUser)
{
  g_pfCatProbeUpdated = pfHook;
  g_pvCatProbeUpdatedUser = pvUser;
}

void catalog_probe_drain_shutdown(void)
{
  g_u32CatProbeEpoch++;
  atomic_store_explicit(&g_iCatProbeAbort, 1, memory_order_release);
  while ((g_u32CatProbeWorkInFlight > 0u) && (0 != dm_run(dm_default_loop(), DM_RUN_ONCE)))
  {
  }
}

static void cat__base_path_store(dm_in const bf_cat_probe_item_st *pstIt)
{
  uint32 u32I = 0u;

  if ((NULL == pstIt) || ('\0' == pstIt->acVendorID[0]) || ('\0' != pstIt->acCustomPath[0]))
  {
    return;
  }
  for (u32I = 0u; u32I < g_stCatBasePathProbe.u32Count; u32I++)
  {
    if (0 == strcmp(g_stCatBasePathProbe.astItems[u32I].acVendorID, pstIt->acVendorID))
    {
      g_stCatBasePathProbe.astItems[u32I] = *pstIt;
      return;
    }
  }
  if (g_stCatBasePathProbe.u32Count < BF_VENDOR_COUNT)
  {
    g_stCatBasePathProbe.astItems[g_stCatBasePathProbe.u32Count++] = *pstIt;
  }
}

void cat__probe_reset(void)
{
  catalog_probe_drain_shutdown();
  atomic_store_explicit(&g_iCatProbeAbort, 0, memory_order_release);
  /* BF-836 GAP-CAT-1: strip account-scoped cli_override while preserving machine-global PATH */
  if (DM_TRUE == catalog_cli_override_only_mode())
  {
    memset(&g_stCatProbe, 0, sizeof(g_stCatProbe));
  }
  else
  {
    g_stCatProbe = g_stCatBasePathProbe;
  }
  catalog_refresh_policy_set(0u, 0u);
}

static bool_t cat__ascii_ieq(dm_in const char *pcA, dm_in const char *pcB)
{
  size_t uI = 0u;

  if ((NULL == pcA) || (NULL == pcB))
  {
    return DM_FALSE;
  }
  while (('\0' != pcA[uI]) && ('\0' != pcB[uI]))
  {
    if (bf_ascii_lower(pcA[uI]) != bf_ascii_lower(pcB[uI]))
    {
      return DM_FALSE;
    }
    uI++;
  }
  return (pcA[uI] == pcB[uI]) ? DM_TRUE : DM_FALSE;
}

static bool_t cat__ascii_iprefix(dm_in const char *pcStr, dm_in const char *pcPrefix)
{
  size_t uI = 0u;

  for (uI = 0u; '\0' != pcPrefix[uI]; uI++)
  {
    if (('\0' == pcStr[uI]) || (bf_ascii_lower(pcStr[uI]) != bf_ascii_lower(pcPrefix[uI])))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

/* ======================== 模型目录查询与定价（0 手写副本） ======================== */

int catalog_vendor_find(dm_in const char *pcVendor, dm_out const bf_cat_vendor_st **ppstOut)
{
  const bf_cat_vendor_st *pstV = NULL;

  if ((NULL == pcVendor) || ('\0' == pcVendor[0]))
  {
    return BF_CAT_E_VENDOR_UNKNOWN;
  }
  pstV = bf_cat_vendor_by_id(pcVendor);
  if (NULL == pstV)
  {
    return BF_CAT_E_VENDOR_UNKNOWN;
  }
  if (NULL != ppstOut)
  {
    *ppstOut = pstV;
  }
  return DM_OK;
}

int catalog_perm_mode_check(dm_in const char *pcVendor, dm_in const char *pcModeID,
                            dm_out bool_t *pbSkipPerms)
{
  const bf_cat_perm_mode_st *pstMode = NULL;

  if (NULL == bf_cat_vendor_by_id(pcVendor))
  {
    return BF_CAT_E_VENDOR_UNKNOWN;
  }
  pstMode = bf_cat_perm_mode_find(pcVendor, pcModeID);
  if (NULL == pstMode)
  {
    return DM_INVALID;
  }
  if (NULL != pbSkipPerms)
  {
    *pbSkipPerms = pstMode->bSkipPerms;
  }
  return DM_OK;
}

const bf_cat_model_st *catalog_model_find(dm_in const char *pcVendor, dm_in const char *pcModelID)
{
  const bf_cat_model_st *pstExact = NULL;
  uint32 u32I = 0u;

  if ((NULL == pcVendor) || (NULL == pcModelID) || ('\0' == pcVendor[0]) || ('\0' == pcModelID[0]))
  {
    return NULL;
  }
  pstExact = bf_cat_model_by_id(pcVendor, pcModelID);
  if (NULL != pstExact)
  {
    return pstExact;
  }

  for (u32I = 0u; u32I < BF_CATALOG_MODEL_COUNT; u32I++)
  {
    const bf_cat_model_st *pstM = &g_astBfModels[u32I];
    if (DM_FALSE == cat__ascii_ieq(pstM->pcVendorID, pcVendor))
    {
      continue;
    }
    if (DM_TRUE == cat__ascii_ieq(pstM->pcModelID, pcModelID))
    {
      return pstM;
    }
    {
      size_t uMLen = strlen(pstM->pcModelID);
      if ((strlen(pcModelID) > uMLen) &&
          (DM_TRUE == cat__ascii_iprefix(pcModelID, pstM->pcModelID)) &&
          (('-' == pcModelID[uMLen]) || ('@' == pcModelID[uMLen]) || (':' == pcModelID[uMLen])))
      {
        return pstM;
      }
    }
  }
  return NULL;
}

double catalog_pricing(dm_in const char *pcVendor, dm_in const char *pcModel,
                       dm_in const bf_usage_tokens_st *pstTok)
{
  const bf_cat_model_st *pstM = NULL;
  double dIn = 0.0;
  double dOut = 0.0;
  double dCacheRead = 0.0;
  double dCacheCreate = 0.0;
  double dCost = 0.0;

  if (NULL == pstTok)
  {
    return 0.0;
  }
  pstM = catalog_model_find(pcVendor, pcModel);
  if (NULL == pstM)
  {
    return 0.0;
  }

  dIn = (pstTok->i64InputTokens > 0) ? (double)pstTok->i64InputTokens : 0.0;
  dOut = (pstTok->i64OutputTokens > 0) ? (double)pstTok->i64OutputTokens : 0.0;
  dCacheRead = (pstTok->i64CacheReadTokens > 0) ? (double)pstTok->i64CacheReadTokens : 0.0;
  dCacheCreate = (pstTok->i64CacheCreateTokens > 0) ? (double)pstTok->i64CacheCreateTokens : 0.0;

  dCost =
      ((dIn * pstM->dPriceInputPerM) + (dOut * pstM->dPriceOutputPerM) +
       (dCacheRead * pstM->dPriceCacheReadPerM) + (dCacheCreate * pstM->dPriceCacheCreatePerM)) /
      1000000.0;
  if ((!isfinite(dCost)) || (dCost < 0.0))
  {
    return 0.0;
  }
  return dCost;
}

/* ======================== 本机 CLI 探针（M1 proc_run_isolated 脱敏执行 P0-4）
 * ======================== */

typedef struct cat_probe_work
{
  dm_work_st stWork;
  uint32 u32Epoch;
  uint64 u64SnapGen;
  bf_cat_probe_done_cb pfDone;
  void *pvUser;
  bf_cat_probe_item_st astResults[BF_VENDOR_COUNT];
  uint32 u32Count;
  int iRc;
} cat_probe_work_st;

/* 路径发现（cat__try_bin_in_dir / cat__find_bin_in_path / catalog_find_bin_in_path）定义于
 * bf_svc_catalog_models.c */

static void cat__trim_first_line(dm_in const char *pcSrc, dm_out char *pcDst, dm_in size_t uCap)
{
  size_t uI = 0u;
  size_t uOut = 0u;

  if ((NULL == pcDst) || (0u == uCap))
  {
    return;
  }
  pcDst[0] = '\0';
  if (NULL == pcSrc)
  {
    return;
  }
  while ((' ' == pcSrc[uI]) || ('\t' == pcSrc[uI]) || ('\r' == pcSrc[uI]) || ('\n' == pcSrc[uI]))
  {
    uI++;
  }
  while (('\0' != pcSrc[uI]) && ('\r' != pcSrc[uI]) && ('\n' != pcSrc[uI]) && (uOut + 1u < uCap))
  {
    pcDst[uOut++] = pcSrc[uI++];
  }
  pcDst[uOut] = '\0';
}

static int cat__run_probe_cmd_work(dm_in const char *pcExe, dm_in const char *const *ppcArgs,
                                   dm_in uint32 u32TimeoutMs, dm_out char *pcOut,
                                   dm_in size_t uOutCap, dm_out size_t *puOutLen,
                                   dm_out dm_proc_res_st *pstRes)
{
  dm_proc_opt_st stOpt;
  char **ppcEnv = NULL;
  int iRc = DM_OK;

  memset(&stOpt, 0, sizeof(stOpt));
  memset(pstRes, 0, sizeof(*pstRes));
  memset(pcOut, 0, uOutCap);
  if (DM_OK != cat__build_probe_env_for_exe(pcExe, &ppcEnv))
  {
    ppcEnv = NULL;
  }
  stOpt.pcExe = pcExe;
  stOpt.ppcArgs = ppcArgs;
  stOpt.ppcEnv = (const char *const *)ppcEnv;
  stOpt.u32TimeoutMs = u32TimeoutMs;
  stOpt.u32MaxOutBytes = (uint32)(uOutCap - 1u);
  stOpt.bHideWindow = DM_TRUE;
  stOpt.bMergeStderr = DM_TRUE;
  iRc = proc_run_isolated(&stOpt, pcOut, uOutCap - 1u, puOutLen, pstRes);
  if (NULL != ppcEnv)
  {
    proc_env_free(ppcEnv);
  }
  return iRc;
}

static bool_t cat__probe_version_work(dm_in const char *pcExe, dm_out char *pcVerOut,
                                      dm_in size_t uVerCap, dm_out bool_t *pbTimedOut,
                                      dm_out int *piExitCode)
{
  char acOut[BF_CAT_PROBE_OUT_CAP];
  size_t uOutLen = 0u;
  dm_proc_res_st stRes;
  const char *apcArgs[2] = {"--version", NULL};

  if (NULL != pbTimedOut)
    *pbTimedOut = DM_FALSE;
  if (NULL != piExitCode)
    *piExitCode = -1;
  if ((NULL == pcExe) || ('\0' == pcExe[0]))
    return DM_FALSE;
  if (DM_OK != cat__run_probe_cmd_work(pcExe, apcArgs, BF_CAT_PROBE_TIMEOUT_MS, acOut,
                                       sizeof(acOut), &uOutLen, &stRes))
    return DM_FALSE;
  if (NULL != pbTimedOut)
    *pbTimedOut = stRes.bTimedOut;
  if (NULL != piExitCode)
    *piExitCode = stRes.iExitCode;
  if ((DM_FALSE == stRes.bTimedOut) && (0 == stRes.iExitCode))
  {
    if ((NULL != pcVerOut) && (uVerCap > 0u))
      cat__trim_first_line(acOut, pcVerOut, uVerCap);
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t cat__resolve_companion_bin(dm_in const char *pcBaseExe, dm_in const char *pcBin,
                                         dm_out char *pcOut, dm_in size_t uCap)
{
  const char *pcSlash = NULL;
  if ((NULL == pcBin) || ('\0' == pcBin[0]) || (NULL == pcOut) || (0u == uCap))
    return DM_FALSE;
  memset(pcOut, 0, uCap);
  if ((NULL != pcBaseExe) && ('\0' != pcBaseExe[0]))
  {
    const char *pcSlash2 = strrchr(pcBaseExe, '\\');
    pcSlash = strrchr(pcBaseExe, '/');
    if ((NULL != pcSlash2) && ((NULL == pcSlash) || (pcSlash2 > pcSlash)))
      pcSlash = pcSlash2;
    if ((NULL != pcSlash) && (0 == strcmp(pcSlash + 1, pcBin)))
    {
      bf_str_copy(pcOut, uCap, pcBaseExe);
      return DM_TRUE;
    }
    if ((NULL != pcSlash) && (pcSlash > pcBaseExe) &&
        (DM_TRUE ==
         cat__try_bin_in_dir(pcBaseExe, (size_t)(pcSlash - pcBaseExe), pcBin, pcOut, uCap)))
      return DM_TRUE;
  }
  if (DM_TRUE == catalog_cli_override_only_mode())
  {
    return DM_FALSE;
  }
  return cat__find_bin_in_path(pcBin, pcOut, uCap);
}

static void cat__probe_acp_companion_version(dm_in const char *pcAcpExe,
                                             dm_in const char *pcCompanionBin,
                                             dm_out char *pcVerOut, dm_in size_t uVerCap)
{
  char acCompExe[512];
  if (DM_TRUE == cat__resolve_companion_bin(pcAcpExe, pcCompanionBin, acCompExe, sizeof(acCompExe)))
    (void)cat__probe_version_work(acCompExe, pcVerOut, uVerCap, NULL, NULL);
}

static bool_t cat__probe_claude_auth_work(dm_in const char *pcBaseExe)
{
  char acExe[512], acOut[BF_CAT_PROBE_OUT_CAP];
  size_t uOutLen = 0u;
  dm_proc_res_st stRes;
  const char *apcArgs[3] = {"auth", "status", NULL};

  if (DM_FALSE == cat__resolve_companion_bin(pcBaseExe, "claude", acExe, sizeof(acExe)))
    return DM_FALSE;
  if (DM_OK !=
      cat__run_probe_cmd_work(acExe, apcArgs, 2000u, acOut, sizeof(acOut), &uOutLen, &stRes))
    return DM_FALSE;
  return ((DM_FALSE == stRes.bTimedOut) && (uOutLen > 0u) &&
          ((NULL != strstr(acOut, "\"loggedIn\":false")) ||
           (NULL != strstr(acOut, "\"loggedIn\": false"))))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t cat__probe_codex_auth_work(dm_in const char *pcBaseExe)
{
  char acApiKey[512];
  char acOut[BF_CAT_PROBE_OUT_CAP];
  size_t uKeyLen = sizeof(acApiKey);
  size_t uOutLen = 0u;
  dm_proc_res_st stRes;
  const char *apcArgs[3] = {"login", "status", NULL};
  int iKeyRc = DM_OK;

  if ((NULL == pcBaseExe) || ('\0' == pcBaseExe[0]))
    return DM_FALSE;
  memset(acApiKey, 0, sizeof(acApiKey));
  iKeyRc = dm_os_getenv("OPENAI_API_KEY", acApiKey, &uKeyLen);
  if (((DM_OK == iKeyRc) && ('\0' != acApiKey[0])) || (DM_OVERFLOW == iKeyRc))
  {
    dm_crypto_zero(acApiKey, sizeof(acApiKey));
    return DM_FALSE;
  }
  dm_crypto_zero(acApiKey, sizeof(acApiKey));
  if (DM_OK !=
      cat__run_probe_cmd_work(pcBaseExe, apcArgs, 2000u, acOut, sizeof(acOut), &uOutLen, &stRes))
    return DM_FALSE;
  return ((DM_FALSE == stRes.bTimedOut) && (0 != stRes.iExitCode) && (uOutLen > 0u) &&
          ((DM_TRUE == bf_contains_ci(acOut, "not logged in")) ||
           (DM_TRUE == bf_contains_ci(acOut, "unauthenticated")) ||
           (DM_TRUE == bf_contains_ci(acOut, "login required"))))
             ? DM_TRUE
             : DM_FALSE;
}

static void cat__probe_vendor_auth_work(dm_in const char *pcVendorID,
                                        dm_io bf_cat_probe_item_st *pstItem)
{
  if ((DM_TRUE != pstItem->bAvailable) || (NULL == pcVendorID))
    return;
  if ((0 == strcmp(pcVendorID, "claude")) &&
      (DM_TRUE == cat__probe_claude_auth_work(pstItem->acResolvedPath)))
  {
    pstItem->bAvailable = DM_FALSE;
    pstItem->bAuthRequired = DM_TRUE;
  }
  else if ((0 == strcmp(pcVendorID, "codex")) &&
           (DM_TRUE == cat__probe_codex_auth_work(pstItem->acResolvedPath)))
  {
    pstItem->bAvailable = DM_FALSE;
    pstItem->bAuthRequired = DM_TRUE;
  }
}

static void cat__probe_try_custom(dm_in const bf_cat_vendor_st *pstV,
                                  dm_io bf_cat_probe_item_st *pstItem)
{
  char acCustom[512];
  char acExe[512];
  const char *pcBase = NULL;
  const char *pcBase2 = NULL;
  const char *pcName = NULL;
  bool_t bOverrideOnly = catalog_cli_override_only_mode();

  memset(acCustom, 0, sizeof(acCustom));
  if (DM_TRUE != catalog_cli_override_get(pstV->pcID, acCustom, sizeof(acCustom)))
  {
    return;
  }
  if ((DM_TRUE == bOverrideOnly) && (NULL == strchr(acCustom, '/')) &&
      (NULL == strchr(acCustom, '\\')))
  {
    return;
  }
  bf_str_copy(pstItem->acCustomPath, sizeof(pstItem->acCustomPath), acCustom);
  if (DM_TRUE != cat__find_bin_in_path(acCustom, acExe, sizeof(acExe)))
  {
    return;
  }
  if ((0 == strcmp(pstV->pcID, "gemini")) && (DM_TRUE == cat__is_excluded_gemini_api_bin(acExe)))
  {
    /* 严格排除非交互式 gemini-api，不可当作交互式 gemini CLI 报 ready */
    return;
  }

  pcBase = strrchr(acExe, '/');
  pcBase2 = strrchr(acExe, '\\');
  if ((NULL != pcBase2) && ((NULL == pcBase) || (pcBase2 > pcBase)))
  {
    pcBase = pcBase2;
  }
  pcName = (NULL != pcBase) ? (pcBase + 1) : acExe;
  if (NULL != strstr(pcName, "claude-agent-acp"))
  {
    bf_str_copy(pstItem->acBinName, sizeof(pstItem->acBinName), pcName);
    bf_str_copy(pstItem->acResolvedPath, sizeof(pstItem->acResolvedPath), acExe);
    pstItem->bAvailable = DM_TRUE;
    pstItem->bTimedOut = DM_FALSE;
    pstItem->iExitCode = 0;
    if (DM_FALSE == bOverrideOnly)
    {
      cat__probe_acp_companion_version(acExe, "claude", pstItem->acVersion,
                                       sizeof(pstItem->acVersion));
    }
    return;
  }
  if (DM_TRUE == cat__probe_version_work(acExe, pstItem->acVersion, sizeof(pstItem->acVersion),
                                         &pstItem->bTimedOut, &pstItem->iExitCode))
  {
    bf_str_copy(pstItem->acBinName, sizeof(pstItem->acBinName), pcName);
    bf_str_copy(pstItem->acResolvedPath, sizeof(pstItem->acResolvedPath), acExe);
    pstItem->bAvailable = DM_TRUE;
  }
}

static void cat__probe_worker(dm_io dm_work_st *pstWork)
{
  cat_probe_work_st *pstW = container_of(pstWork, cat_probe_work_st, stWork);
  uint32 u32V = 0u, u32B = 0u;
  bool_t bOverrideOnly = catalog_cli_override_only_mode();
  pstW->u32Count = 0u;
  pstW->iRc = DM_OK;

  for (u32V = 0u; u32V < BF_VENDOR_COUNT; u32V++)
  {
    const bf_cat_vendor_st *pstV = &g_astBfVendors[u32V];
    bf_cat_probe_item_st *pstItem = NULL;

    if (0 != atomic_load_explicit(&g_iCatProbeAbort, memory_order_acquire))
    {
      pstW->iRc = DM_IO;
      break;
    }
    pstItem = &pstW->astResults[pstW->u32Count++];
    memset(pstItem, 0, sizeof(*pstItem));
    bf_str_copy(pstItem->acVendorID, sizeof(pstItem->acVendorID), pstV->pcID);

    cat__probe_try_custom(pstV, pstItem);
    if (DM_TRUE == bOverrideOnly)
    {
      if (0 != atomic_load_explicit(&g_iCatProbeAbort, memory_order_acquire))
      {
        pstW->iRc = DM_IO;
        break;
      }
      cat__probe_vendor_auth_work(pstV->pcID, pstItem);
      continue;
    }

    for (u32B = 0u; (DM_FALSE == pstItem->bAvailable) && (u32B < pstV->u32ProbeBinCount); u32B++)
    {
      const char *pcBin = pstV->apcProbeBins[u32B];
      char acExe[512];
      const char *pcCompanion = NULL;
      if (0 != atomic_load_explicit(&g_iCatProbeAbort, memory_order_acquire))
      {
        pstW->iRc = DM_IO;
        break;
      }
      if (DM_FALSE == cat__find_bin_in_path(pcBin, acExe, sizeof(acExe)))
        continue;
      if ((0 == strcmp(pstV->pcID, "gemini")) &&
          (DM_TRUE == cat__is_excluded_gemini_api_bin(acExe)))
      {
        continue;
      }
      /* claude-agent-acp 常驻 ACP stdio 服务，命中即判可用并查主 CLI 版本号 */
      if (0 == strcmp(pcBin, "claude-agent-acp"))
        pcCompanion = "claude";
      if (NULL != pcCompanion)
      {
        bf_str_copy(pstItem->acBinName, sizeof(pstItem->acBinName), pcBin);
        bf_str_copy(pstItem->acResolvedPath, sizeof(pstItem->acResolvedPath), acExe);
        pstItem->bAvailable = DM_TRUE;
        pstItem->bTimedOut = DM_FALSE;
        pstItem->iExitCode = 0;
        cat__probe_acp_companion_version(acExe, pcCompanion, pstItem->acVersion,
                                         sizeof(pstItem->acVersion));
        break;
      }
      if (DM_TRUE == cat__probe_version_work(acExe, pstItem->acVersion, sizeof(pstItem->acVersion),
                                             &pstItem->bTimedOut, &pstItem->iExitCode))
      {
        bf_str_copy(pstItem->acBinName, sizeof(pstItem->acBinName), pcBin);
        bf_str_copy(pstItem->acResolvedPath, sizeof(pstItem->acResolvedPath), acExe);
        pstItem->bAvailable = DM_TRUE;
        break;
      }
    }

    if (0 != atomic_load_explicit(&g_iCatProbeAbort, memory_order_acquire))
    {
      pstW->iRc = DM_IO;
      break;
    }
    cat__probe_vendor_auth_work(pstV->pcID, pstItem);
  }
}

static void cat__probe_after(dm_io dm_work_st *pstWork, dm_in int iStatus)
{
  cat_probe_work_st *pstW = container_of(pstWork, cat_probe_work_st, stWork);
  bool_t bAborted = DM_FALSE;
  int iRc = (0 == iStatus) ? pstW->iRc : DM_IO;

  if (g_u32CatProbeWorkInFlight > 0u)
  {
    g_u32CatProbeWorkInFlight--;
  }
  bAborted = ((pstW->u32Epoch != g_u32CatProbeEpoch) ||
              (0 != atomic_load_explicit(&g_iCatProbeAbort, memory_order_acquire)))
                 ? DM_TRUE
                 : DM_FALSE;
  if (DM_TRUE == bAborted)
  {
    iRc = DM_IO;
  }
  if (DM_OK == iRc)
  {
    uint64 u64CurGen = catalog_refresh_current_gen(NULL);
    if ((0u == pstW->u64SnapGen) || (pstW->u64SnapGen == u64CurGen))
    {
      uint32 u32I = 0u;
      g_stCatProbe.u32Count = pstW->u32Count;
      memcpy(g_stCatProbe.astItems, pstW->astResults, sizeof(g_stCatProbe.astItems));
      for (u32I = 0u; u32I < pstW->u32Count; u32I++)
      {
        const bf_cat_probe_item_st *pstIt = &pstW->astResults[u32I];
        if ('\0' == pstIt->acCustomPath[0])
        {
          cat__base_path_store(pstIt);
        }
        if ((DM_FALSE == pstIt->bAvailable) && (DM_FALSE == pstIt->bAuthRequired))
        {
          catalog_runtime_models_clear_vendor(pstIt->acVendorID);
        }
      }
      if (NULL != g_pfCatProbeUpdated)
      {
        g_pfCatProbeUpdated(g_pvCatProbeUpdatedUser);
      }
    }
  }
  if (NULL != pstW->pfDone)
  {
    pstW->pfDone(iRc, pstW->pvUser);
  }
  dm_free_tag(pstW);
}

int catalog_probe_local_clis(dm_in bf_cat_probe_done_cb pfDone, dm_io void *pvUser)
{
  cat_probe_work_st *pstW = NULL;
  int iRc = DM_OK;

  if (0 != atomic_load_explicit(&g_iCatProbeAbort, memory_order_acquire))
  {
    return DM_IO;
  }
  pstW = (cat_probe_work_st *)dm_calloc_tag(1u, sizeof(*pstW), DM_MEM_TAG_SCENARIO);
  if (NULL == pstW)
  {
    return DM_ALLOC;
  }
  pstW->u32Epoch = g_u32CatProbeEpoch;
  pstW->u64SnapGen = catalog_refresh_current_gen(NULL);
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;

  iRc = dm_queue_work(dm_default_loop(), &pstW->stWork, cat__probe_worker, cat__probe_after);
  if (0 != iRc)
  {
    dm_free_tag(pstW);
    return DM_IO;
  }
  g_u32CatProbeWorkInFlight++;
  return DM_OK;
}

int catalog_probe_local_clis_ex(dm_in bool_t bForce, dm_in bf_cat_probe_done_cb pfDone,
                                dm_io void *pvUser)
{
  /* BF-686: 不在扫描前破坏性清空 g_stCatProbe，由 cat__probe_after 原子替换与世代栅栏保护 */
  (void)bForce;
  return catalog_probe_local_clis(pfDone, pvUser);
}

bool_t catalog_compute_cli_fingerprint(dm_in const bf_cat_probe_item_st *pstIt, dm_out char *pcOut,
                                       dm_in size_t uCap)
{
  dm_fs_st stReal;
  dm_fs_st stStat;
  char acRealPath[512];
  uint64 u64Size = 0u;
  int64 i64MtimeSec = 0;

  if ((NULL != pcOut) && (uCap > 0u))
  {
    pcOut[0] = '\0';
  }
  if ((NULL == pstIt) || ('\0' == pstIt->acResolvedPath[0]) || (NULL == pcOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  bf_str_copy(acRealPath, sizeof(acRealPath), pstIt->acResolvedPath);
  memset(&stReal, 0, sizeof(stReal));
  if ((0 == dm_fs_realpath(NULL, &stReal, pstIt->acResolvedPath, NULL)) &&
      (NULL != dm_fs_get_ptr(&stReal)))
  {
    bf_str_copy(acRealPath, sizeof(acRealPath), (const char *)dm_fs_get_ptr(&stReal));
  }
  dm_fs_req_cleanup(&stReal);

  memset(&stStat, 0, sizeof(stStat));
  if (0 == dm_fs_stat(NULL, &stStat, acRealPath, NULL))
  {
    const dm_stat_st *pstSb = dm_fs_get_statbuf(&stStat);
    if (NULL != pstSb)
    {
      u64Size = (uint64)pstSb->st_size;
      i64MtimeSec = (int64)pstSb->st_mtim.tv_sec;
    }
  }
  dm_fs_req_cleanup(&stStat);
  (void)snprintf(pcOut, uCap, "%s|%llu|%lld|%s", acRealPath, (unsigned long long)u64Size,
                 (long long)i64MtimeSec, pstIt->acVersion);
  return DM_TRUE;
}

uint32 catalog_probe_results_get(dm_out bf_cat_probe_item_st *pastOut, dm_in uint32 u32Cap)
{
  uint32 u32N = g_stCatProbe.u32Count;

  if ((NULL == pastOut) || (0u == u32Cap))
  {
    return 0u;
  }
  if (u32N > u32Cap)
  {
    u32N = u32Cap;
  }
  if (u32N > 0u)
  {
    memcpy(pastOut, g_stCatProbe.astItems, u32N * sizeof(bf_cat_probe_item_st));
  }
  return u32N;
}

/* ======================== 模型渠道配置（acct_provider，支持 INSERT/UPDATE + 0x04）
 * ======================== */

typedef struct cat_provider_job
{
  uint32 u32Epoch;
  bool_t bDelete;
  bool_t bActivate;
  int64 i64ProviderID;
  char acVendor[32];
  char acName[128];
  char acAuthKind[32];
  char acBaseUrl[256];
  char acDefaultModel[96];
  char acSecretRef[65];
  char acExtraJson[512];
  bool_t bIsActive;
  int64 i64NowMs;
  bf_usage_op_done_cb pfDone;
  void *pvUser;
} cat_provider_job_st;

static int cat__provider_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  cat_provider_job_st *pstJ = (cat_provider_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_TRUE == pstJ->bDelete)
  {
    iRc = dm_db_prep(pstDb, "DELETE FROM acct_provider WHERE id=?1;", &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProviderID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      if ((DM_OK == iRc) && (0 == dm_db_changes(pstDb)))
      {
        iRc = BF_ACCT_E_PROVIDER_NOT_FOUND;
      }
    }
  }
  else if (DM_TRUE == pstJ->bActivate)
  {
    char acVendor[32];
    memset(acVendor, 0, sizeof(acVendor));
    iRc = dm_db_prep(pstDb, "SELECT vendor FROM acct_provider WHERE id=?1;", &pstStmt);
    if (DM_OK == iRc)
    {
      int iStep = DM_OK;
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProviderID);
      iStep = dm_db_step(pstStmt);
      if (DM_DB_ROW == iStep)
      {
        bf_str_copy(acVendor, sizeof(acVendor), dm_db_col_text(pstStmt, 0));
      }
      else
      {
        iRc = (DM_OK == iStep) ? BF_ACCT_E_PROVIDER_NOT_FOUND : iStep;
      }
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
    if (DM_OK == iRc)
    {
      iRc = dm_db_prep(pstDb, "UPDATE acct_provider SET is_active=0 WHERE vendor=?1;", &pstStmt);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_text(pstStmt, 1, acVendor, -1);
        iRc = dm_db_step(pstStmt);
        dm_db_finalize(pstStmt);
        pstStmt = NULL;
      }
    }
    if (DM_OK == iRc)
    {
      iRc = dm_db_prep(pstDb, "UPDATE acct_provider SET is_active=1, updated_ms=?1 WHERE id=?2;",
                       &pstStmt);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64NowMs);
        (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ProviderID);
        iRc = dm_db_step(pstStmt);
        dm_db_finalize(pstStmt);
        pstStmt = NULL;
      }
    }
  }
  else if (pstJ->i64ProviderID > 0)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE acct_provider SET vendor=?1, name=?2, auth_kind=?3, base_url=?4, "
                     "default_model=?5, secret_ref=?6, extra_json=?7, is_active=?8, updated_ms=?9 "
                     "WHERE id=?10;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acVendor, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->acName, -1);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->acAuthKind, -1);
      (void)dm_db_bind_text(pstStmt, 4, pstJ->acBaseUrl, -1);
      (void)dm_db_bind_text(pstStmt, 5, pstJ->acDefaultModel, -1);
      (void)dm_db_bind_text(pstStmt, 6, pstJ->acSecretRef, -1);
      (void)dm_db_bind_text(pstStmt, 7, pstJ->acExtraJson, -1);
      (void)dm_db_bind_int(pstStmt, 8, (DM_TRUE == pstJ->bIsActive) ? 1 : 0);
      (void)dm_db_bind_int64(pstStmt, 9, pstJ->i64NowMs);
      (void)dm_db_bind_int64(pstStmt, 10, pstJ->i64ProviderID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      if ((DM_OK == iRc) && (0 == dm_db_changes(pstDb)))
      {
        iRc = BF_ACCT_E_PROVIDER_NOT_FOUND;
      }
    }
  }
  else
  {
    iRc = dm_db_prep(
        pstDb,
        "INSERT INTO acct_provider("
        "vendor, name, auth_kind, base_url, default_model, secret_ref, extra_json, is_active, "
        "updated_ms) VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9);",
        &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acVendor, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->acName, -1);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->acAuthKind, -1);
      (void)dm_db_bind_text(pstStmt, 4, pstJ->acBaseUrl, -1);
      (void)dm_db_bind_text(pstStmt, 5, pstJ->acDefaultModel, -1);
      (void)dm_db_bind_text(pstStmt, 6, pstJ->acSecretRef, -1);
      (void)dm_db_bind_text(pstStmt, 7, pstJ->acExtraJson, -1);
      (void)dm_db_bind_int(pstStmt, 8, (DM_TRUE == pstJ->bIsActive) ? 1 : 0);
      (void)dm_db_bind_int64(pstStmt, 9, pstJ->i64NowMs);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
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

static void cat__provider_db_done(dm_in int iRc, dm_io void *pvUser)
{
  cat_provider_job_st *pstJ = (cat_provider_job_st *)pvUser;
  bool_t bCurrent = ((pstJ->u32Epoch == usage__epoch_get()) && (DM_TRUE == usage__is_inited()))
                        ? DM_TRUE
                        : DM_FALSE;

  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone((DM_TRUE == bCurrent) ? iRc : BF_ACCT_E_SWITCHING, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int acct_provider_upsert_frame(dm_in uint8 u8FrameFlag, dm_io uint8 *pu8Payload,
                               dm_in size_t uPayloadLen, dm_in bf_usage_op_done_cb pfDone,
                               dm_io void *pvUser)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcVendor = NULL;
  const char *pcName = NULL;
  cat_provider_job_st *pstJ = NULL;
  int iJsonErr = DM_OK;
  int iRc = DM_OK;

  if (0u == (u8FrameFlag & DM_FRAME_F_SENSITIVE))
  {
    if ((NULL != pu8Payload) && (uPayloadLen > 0u))
    {
      dm_crypto_zero(pu8Payload, uPayloadLen);
    }
    return BF_SEC_E_SENSITIVE_REQUIRED;
  }
  if ((NULL == pu8Payload) || (0u == uPayloadLen))
  {
    return DM_INVALID;
  }

  pstDoc = dm_json_read_sensitive((const char *)pu8Payload, uPayloadLen, 0u, &iJsonErr);
  dm_crypto_zero(pu8Payload, uPayloadLen);
  if (NULL == pstDoc)
  {
    return (DM_OK != iJsonErr) ? iJsonErr : DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcVendor = dm_json_str(pstRoot, "/vendor", NULL);
  pcName = dm_json_str(pstRoot, "/name", NULL);
  if ((NULL == pcName) || ('\0' == pcName[0]))
  {
    pcName = dm_json_str(pstRoot, "/label", NULL);
  }
  if ((NULL == pcVendor) || (NULL == pcName) || ('\0' == pcName[0]))
  {
    dm_json_doc_free(pstDoc);
    return DM_INVALID;
  }
  if (NULL == bf_cat_vendor_by_id(pcVendor))
  {
    dm_json_doc_free(pstDoc);
    return BF_CAT_E_VENDOR_UNKNOWN;
  }

  pstJ = (cat_provider_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    dm_json_doc_free(pstDoc);
    return DM_ALLOC;
  }
  pstJ->u32Epoch = usage__epoch_get();
  pstJ->i64ProviderID = dm_json_int(pstRoot, "/id", 0);
  bf_str_copy(pstJ->acVendor, sizeof(pstJ->acVendor), pcVendor);
  bf_str_copy(pstJ->acName, sizeof(pstJ->acName), pcName);
  bf_str_copy(pstJ->acAuthKind, sizeof(pstJ->acAuthKind),
              dm_json_str(pstRoot, "/auth_kind", "api_key"));
  bf_str_copy(pstJ->acBaseUrl, sizeof(pstJ->acBaseUrl), dm_json_str(pstRoot, "/base_url", ""));
  bf_str_copy(pstJ->acDefaultModel, sizeof(pstJ->acDefaultModel),
              dm_json_str(pstRoot, "/default_model", ""));
  bf_str_copy(pstJ->acSecretRef, sizeof(pstJ->acSecretRef),
              dm_json_str(pstRoot, "/secret_ref", ""));
  bf_str_copy(pstJ->acExtraJson, sizeof(pstJ->acExtraJson),
              dm_json_str(pstRoot, "/extra_json", "{}"));
  pstJ->bIsActive = dm_json_bool(pstRoot, "/is_active", dm_json_bool(pstRoot, "/active", DM_FALSE));
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  {
    const char *pcApiKey = dm_json_str(pstRoot, "/api_key", "");
    if (('\0' != pcApiKey[0]) && (NULL != g_pfCatVaultUpsert))
    {
      dm_json_mut_doc_t *pstMut = dm_json_mut_new(DM_TRUE);
      dm_json_mut_val_t *pstObj = (NULL != pstMut) ? dm_json_mut_obj(pstMut) : NULL;
      char *pcVaultJson = NULL;
      size_t uVaultLen = 0u;
      char acRefID[128];
      memset(acRefID, 0, sizeof(acRefID));
      if ((NULL == pstMut) || (NULL == pstObj))
      {
        if (NULL != pstMut)
          dm_json_mut_free(pstMut);
        dm_free_tag(pstJ);
        dm_json_doc_free(pstDoc);
        return DM_ALLOC;
      }
      dm_json_mut_set_root(pstMut, pstObj);
      if ('\0' != pstJ->acSecretRef[0])
      {
        (void)dm_json_mut_obj_add_str(pstMut, pstObj, "ref_id", pstJ->acSecretRef);
      }
      (void)dm_json_mut_obj_add_str(pstMut, pstObj, "scope", "acct_provider");
      (void)dm_json_mut_obj_add_str(pstMut, pstObj, "username", pcVendor);
      (void)dm_json_mut_obj_add_str(pstMut, pstObj, "secret", pcApiKey);
      (void)dm_json_mut_obj_add_str(pstMut, pstObj, "note", pcName);
      pcVaultJson = dm_json_write_sensitive(pstMut, &uVaultLen);
      dm_json_mut_free(pstMut);
      if (NULL == pcVaultJson)
      {
        dm_free_tag(pstJ);
        dm_json_doc_free(pstDoc);
        return DM_ALLOC;
      }
      iRc = g_pfCatVaultUpsert(u8FrameFlag, (uint8 *)pcVaultJson, uVaultLen, acRefID,
                               sizeof(acRefID), g_pvCatVaultUser);
      dm_json_free_sensitive(pcVaultJson);
      if (DM_OK != iRc)
      {
        dm_free_tag(pstJ);
        dm_json_doc_free(pstDoc);
        return iRc;
      }
      if ('\0' != acRefID[0])
      {
        bf_str_copy(pstJ->acSecretRef, sizeof(pstJ->acSecretRef), acRefID);
      }
    }
  }
  dm_json_doc_free(pstDoc);

  iRc = dm_db_submit(cat__provider_db_job, cat__provider_db_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    return iRc;
  }
  return DM_OK;
}

int acct_provider_delete(dm_in int64 i64ProviderID, dm_in bf_usage_op_done_cb pfDone,
                         dm_io void *pvUser)
{
  cat_provider_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64ProviderID <= 0)
  {
    return DM_INVALID;
  }
  pstJ = (cat_provider_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->u32Epoch = usage__epoch_get();
  pstJ->bDelete = DM_TRUE;
  pstJ->i64ProviderID = i64ProviderID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(cat__provider_db_job, cat__provider_db_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    return iRc;
  }
  return DM_OK;
}

typedef struct cat_provider_list_job
{
  uint32 u32Epoch;
  char acVendor[32];
  bf_acct_provider_item_st *pastItems;
  uint32 u32Count;
  bf_acct_provider_list_cb pfDone;
  void *pvUser;
} cat_provider_list_job_st;

static int cat__provider_list_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  cat_provider_list_job_st *pstJ = (cat_provider_list_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ('\0' != pstJ->acVendor[0])
  {
    iRc = dm_db_prep(
        pstDb,
        "SELECT id, vendor, name, auth_kind, base_url, default_model, secret_ref, extra_json, "
        "is_active, updated_ms FROM acct_provider WHERE vendor=?1 "
        "ORDER BY is_active DESC, id ASC;",
        &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acVendor, -1);
    }
  }
  else
  {
    iRc = dm_db_prep(
        pstDb,
        "SELECT id, vendor, name, auth_kind, base_url, default_model, secret_ref, extra_json, "
        "is_active, updated_ms FROM acct_provider "
        "ORDER BY vendor ASC, is_active DESC, id ASC;",
        &pstStmt);
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while ((pstJ->u32Count < BF_CAT_PROVIDER_LIST_MAX) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    bf_acct_provider_item_st *pstIt = &pstJ->pastItems[pstJ->u32Count++];
    memset(pstIt, 0, sizeof(*pstIt));
    pstIt->i64ProviderID = dm_db_col_int64(pstStmt, 0);
    bf_str_copy(pstIt->acVendor, sizeof(pstIt->acVendor), dm_db_col_text(pstStmt, 1));
    bf_str_copy(pstIt->acName, sizeof(pstIt->acName), dm_db_col_text(pstStmt, 2));
    bf_str_copy(pstIt->acAuthKind, sizeof(pstIt->acAuthKind), dm_db_col_text(pstStmt, 3));
    bf_str_copy(pstIt->acBaseUrl, sizeof(pstIt->acBaseUrl), dm_db_col_text(pstStmt, 4));
    bf_str_copy(pstIt->acDefaultModel, sizeof(pstIt->acDefaultModel), dm_db_col_text(pstStmt, 5));
    bf_str_copy(pstIt->acSecretRef, sizeof(pstIt->acSecretRef), dm_db_col_text(pstStmt, 6));
    bf_str_copy(pstIt->acExtraJson, sizeof(pstIt->acExtraJson), dm_db_col_text(pstStmt, 7));
    pstIt->bIsActive = (0 != dm_db_col_int(pstStmt, 8)) ? DM_TRUE : DM_FALSE;
    pstIt->i64UpdatedMs = dm_db_col_int64(pstStmt, 9);
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static void cat__provider_list_db_done(dm_in int iRc, dm_io void *pvUser)
{
  cat_provider_list_job_st *pstJ = (cat_provider_list_job_st *)pvUser;
  bool_t bCurrent = ((pstJ->u32Epoch == usage__epoch_get()) && (DM_TRUE == usage__is_inited()))
                        ? DM_TRUE
                        : DM_FALSE;
  if (NULL != pstJ->pfDone)
    pstJ->pfDone((DM_TRUE == bCurrent) ? iRc : BF_ACCT_E_SWITCHING,
                 (DM_TRUE == bCurrent) ? pstJ->pastItems : NULL,
                 (DM_TRUE == bCurrent) ? pstJ->u32Count : 0u, pstJ->pvUser);
  if (NULL != pstJ->pastItems)
    dm_free_tag(pstJ->pastItems);
  dm_free_tag(pstJ);
}

int acct_provider_list(dm_in const char *pcVendorOpt, dm_in bf_acct_provider_list_cb pfDone,
                       dm_io void *pvUser)
{
  cat_provider_list_job_st *pstJ = NULL;
  int iRc = DM_OK;
  if (NULL == pfDone)
    return DM_INVALID;
  pstJ = (cat_provider_list_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->pastItems = (bf_acct_provider_item_st *)dm_calloc_tag(
      BF_CAT_PROVIDER_LIST_MAX, sizeof(bf_acct_provider_item_st), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->pastItems)
  {
    dm_free_tag(pstJ);
    return DM_ALLOC;
  }
  if ((NULL != pcVendorOpt) && ('\0' != pcVendorOpt[0]))
    bf_str_copy(pstJ->acVendor, sizeof(pstJ->acVendor), pcVendorOpt);
  pstJ->u32Epoch = usage__epoch_get();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(cat__provider_list_db_job, cat__provider_list_db_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ->pastItems);
    dm_free_tag(pstJ);
    return iRc;
  }
  return DM_OK;
}

int acct_provider_activate(dm_in int64 i64ProviderID, dm_in bf_usage_op_done_cb pfDone,
                           dm_io void *pvUser)
{
  cat_provider_job_st *pstJ = NULL;
  int iRc = DM_OK;
  if (i64ProviderID <= 0)
    return DM_INVALID;
  pstJ = (cat_provider_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->u32Epoch = usage__epoch_get();
  pstJ->bActivate = DM_TRUE;
  pstJ->i64ProviderID = i64ProviderID;
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(cat__provider_db_job, cat__provider_db_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    return iRc;
  }
  return DM_OK;
}
