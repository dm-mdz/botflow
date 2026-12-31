/**
 ******************************************************************************
 * @file    bf_acp_adapter_std.c
 * @brief   BF-693 / BF-687 Layer-3 Standard ACP Stdio Adapter
 *          (AGY / Claude / Gemini / DeepSeek / OpenCode — AGY 100% preserved).
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.adapter.std"

#include "bf_acp_adapter.h"
#include "common/bf_common_util.h"

#include <dm/fs_util.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool_t bf_std__path_exists(dm_in const char *pcPath)
{
  dm_fs_st stFs;
  bool_t bOk = DM_FALSE;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_FALSE;
  }
  memset(&stFs, 0, sizeof(stFs));
  if (0 == dm_fs_stat(NULL, &stFs, pcPath, NULL))
  {
    bOk = DM_TRUE;
  }
  dm_fs_req_cleanup(&stFs);
  return bOk;
}

static int bf_std__fill_extra_cmd_args(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                       dm_in const bf_cat_perm_mode_st *pstPerm,
                                       dm_in const char *pcServiceTier,
                                       dm_io bf_acp_cmd_spec_st *pstOut)
{
  if ((NULL == pstCaps) || (NULL == pstPerm) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  if ((NULL != pcServiceTier) && ('\0' != pcServiceTier[0]))
  {
    return DM_INVALID;
  }
  /* Declarative process-level skip-permissions flag (e.g. AGY turbo ->
   * --dangerously-skip-permissions). */
  if (('\0' != pstCaps->pcPermSkipFlag[0]) && ('\0' != pstCaps->pcPermSkipMode[0]) &&
      (0 == strcmp(pstPerm->pcModeID, pstCaps->pcPermSkipMode)))
  {
    if (pstOut->u32ArgCount >= BF_ACP_CMD_ARGS_MAX)
    {
      return DM_OVERFLOW;
    }
    bf_acp__copy_str(pstOut->aacArgs[pstOut->u32ArgCount], sizeof(pstOut->aacArgs[0]),
                     pstCaps->pcPermSkipFlag);
    pstOut->u32ArgCount++;
    pstOut->bSkipPerms = DM_TRUE;
    pstOut->bHasDangerSkipFlag = DM_TRUE;
  }
  return DM_OK;
}

static bool_t bf_std__resolve_transcript_path(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                              dm_in const char *pcSessID,
                                              dm_in const char *pcDataDirOpt,
                                              dm_out char *pcPathOut, dm_in size_t uCap)
{
  char acEnv[512];
  bool_t bHasHome = DM_FALSE;
  int iN = 0;

  if ((NULL == pstCaps) || (DM_FALSE == pstCaps->bSupportsCompactProbe) || (NULL == pcSessID) ||
      ('\0' == pcSessID[0]) || (NULL == pcPathOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcPathOut[0] = '\0';

  /* P1: explicit ANTIGRAVITY_APP_DATA_DIR override */
  if (DM_TRUE == bf_env_get("ANTIGRAVITY_APP_DATA_DIR", acEnv, sizeof(acEnv)))
  {
    iN = snprintf(pcPathOut, uCap, "%s/brain/%s/.system_generated/logs/transcript.jsonl", acEnv,
                  pcSessID);
    return ((iN > 0) && ((size_t)iN < uCap)) ? DM_TRUE : DM_FALSE;
  }

  /* P2 & P3: native ~/.gemini/antigravity-cli then ~/.gemini/antigravity */
  bHasHome = (DM_TRUE == bf_env_get("HOME", acEnv, sizeof(acEnv))) ||
             (DM_TRUE == bf_env_get("USERPROFILE", acEnv, sizeof(acEnv)));
  if (DM_TRUE == bHasHome)
  {
    iN = snprintf(pcPathOut, uCap,
                  "%s/.gemini/antigravity-cli/brain/%s/.system_generated/logs/transcript.jsonl",
                  acEnv, pcSessID);
    if ((iN > 0) && ((size_t)iN < uCap) && (DM_TRUE == bf_std__path_exists(pcPathOut)))
    {
      return DM_TRUE;
    }
    iN = snprintf(pcPathOut, uCap,
                  "%s/.gemini/antigravity/brain/%s/.system_generated/logs/transcript.jsonl", acEnv,
                  pcSessID);
    if ((iN > 0) && ((size_t)iN < uCap) && (DM_TRUE == bf_std__path_exists(pcPathOut)))
    {
      return DM_TRUE;
    }
  }
  /* P4: legacy isolated agy_profiles read-only fallback */
  if ((NULL != pcDataDirOpt) && ('\0' != pcDataDirOpt[0]))
  {
    static const char *const s_apcProfs[] = {"code", "minimal"};
    uint32 u32P = 0u;
    for (u32P = 0u; u32P < (uint32)ARRAY_SIZE(s_apcProfs); u32P++)
    {
      iN = snprintf(pcPathOut, uCap,
                    "%s/agy_profiles/%s/antigravity-cli/brain/%s/.system_generated/logs/"
                    "transcript.jsonl",
                    pcDataDirOpt, s_apcProfs[u32P], pcSessID);
      if ((iN > 0) && ((size_t)iN < uCap) && (DM_TRUE == bf_std__path_exists(pcPathOut)))
      {
        return DM_TRUE;
      }
    }
  }
  /* Default fallback to P2 canonical path */
  if (DM_TRUE == bHasHome)
  {
    iN = snprintf(pcPathOut, uCap,
                  "%s/.gemini/antigravity-cli/brain/%s/.system_generated/logs/transcript.jsonl",
                  acEnv, pcSessID);
    return ((iN > 0) && ((size_t)iN < uCap)) ? DM_TRUE : DM_FALSE;
  }
  pcPathOut[0] = '\0';
  return DM_FALSE;
}

static const char *bf_std__map_perm_to_wire(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                            dm_in const char *pcPermMode)
{
  const bf_cat_vendor_st *pstCat = NULL;

  if ((NULL == pcPermMode) || ('\0' == pcPermMode[0]))
  {
    return "";
  }
  if (NULL == pstCaps)
  {
    return pcPermMode;
  }
  pstCat = bf_cat_vendor_by_id(pstCaps->pcVendorID);
  if ((NULL != pstCat) && (BF_VENDOR_AGY == pstCat->eID) &&
      (0 == strcmp(pcPermMode, "acceptEdits")))
  {
    return "accept-edits";
  }
  if ((NULL != pstCat) && (BF_VENDOR_OPENCODE == pstCat->eID) &&
      (0 == strcmp(pcPermMode, "default")))
  {
    return pstCat->pcDefaultPermMode;
  }
  return pcPermMode;
}

static const char *bf_std__map_perm_from_wire(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                              dm_in const char *pcWireMode)
{
  const bf_cat_vendor_st *pstCat = NULL;

  if ((NULL == pcWireMode) || ('\0' == pcWireMode[0]))
  {
    return "";
  }
  if (NULL != pstCaps)
  {
    pstCat = bf_cat_vendor_by_id(pstCaps->pcVendorID);
    if ((NULL != pstCat) && (BF_VENDOR_AGY == pstCat->eID) &&
        (0 == strcmp(pcWireMode, "accept-edits")))
    {
      return "acceptEdits";
    }
  }
  return pcWireMode;
}

static void bf_std__resolve_guard_launch(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                         dm_in bool_t bRestrictSubagents,
                                         dm_in const char *pcExtraFlagsIn, dm_out char *pcExtraOut,
                                         dm_in size_t uExtraCap, dm_out char *pcEnvEntryOut,
                                         dm_in size_t uEnvCap)
{
  const bf_cat_vendor_st *pstCat = NULL;

  if ((NULL != pcExtraOut) && (uExtraCap > 0u))
  {
    bf_acp__copy_str(pcExtraOut, uExtraCap, (NULL != pcExtraFlagsIn) ? pcExtraFlagsIn : "");
  }
  if ((NULL != pcEnvEntryOut) && (uEnvCap > 0u))
  {
    pcEnvEntryOut[0] = '\0';
  }
  if ((NULL == pstCaps) || (DM_TRUE != bRestrictSubagents))
  {
    return;
  }
  pstCat = bf_cat_vendor_by_id(pstCaps->pcVendorID);
  if ((NULL != pstCat) && (BF_VENDOR_OPENCODE == pstCat->eID) && (NULL != pcEnvEntryOut) &&
      (uEnvCap > 0u))
  {
    bf_acp__copy_str(pcEnvEntryOut, uEnvCap,
                     "OPENCODE_CONFIG_CONTENT={\"permission\":{\"task\":\"deny\"}}");
  }
}

static bool_t bf_std__should_skip_set_mode(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                           dm_in const char *pcPermMode)
{
  if ((NULL == pstCaps) || (NULL == pcPermMode) || ('\0' == pstCaps->pcPermSkipFlag[0]) ||
      ('\0' == pstCaps->pcPermSkipMode[0]))
  {
    return DM_FALSE;
  }
  return (0 == strcmp(pcPermMode, pstCaps->pcPermSkipMode)) ? DM_TRUE : DM_FALSE;
}

static void bf_std__apply_handshake_caps(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                         dm_io bf_acp_proc_st *pstProc,
                                         dm_in const dm_json_val_t *pstRoot)
{
  if ((NULL == pstCaps) || (NULL == pstProc))
  {
    return;
  }
  pstProc->stCaps.bCapMux = pstProc->bSharedMux;
  if ((DM_TRUE == pstCaps->bSteerProbeMeta) && (NULL != pstRoot))
  {
    pstProc->stCaps.bCapSteer = dm_json_bool(
        pstRoot, "/result/_meta/steering/supported",
        dm_json_bool(pstRoot, "/result/agentCapabilities/_meta/steering/supported", DM_FALSE));
  }
  else
  {
    pstProc->stCaps.bCapSteer = pstCaps->bSupportsSteer;
  }
}

static void bf_std__resolve_context_window(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                           dm_in uint64 u64NativeWindow,
                                           dm_in bool_t bExplicitZeroWin,
                                           dm_in uint64 u64CatalogWindow,
                                           dm_out bf_acp_context_window_res_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  if ((u64NativeWindow > 0u) && (DM_TRUE == pstCaps->stCtxPolicy.bTrustNativeWindow))
  {
    pstOut->u64EffectiveWindow = u64NativeWindow;
    pstOut->bIsNative = DM_TRUE;
    pstOut->bWindowKnown = DM_TRUE;
    return;
  }
  if (DM_TRUE == bExplicitZeroWin)
  {
    return;
  }
  if (u64CatalogWindow > 0u)
  {
    pstOut->u64EffectiveWindow = u64CatalogWindow;
    pstOut->bWindowKnown = DM_TRUE;
    return;
  }
  if (pstCaps->stCtxPolicy.u64DefaultFallbackWindow > 0u)
  {
    pstOut->u64EffectiveWindow = pstCaps->stCtxPolicy.u64DefaultFallbackWindow;
    pstOut->bWindowKnown = DM_TRUE;
  }
}

static void bf_std__eval_post_compaction(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                         dm_in uint32 u32PrevCompacts, dm_in uint64 u64AfterTokens,
                                         dm_out bf_acp_compaction_eval_st *pstOut)
{
  uint32 u32Limit = (pstCaps->stCtxPolicy.u32MaxNativeCompactionsBeforeShift > 0u)
                        ? pstCaps->stCtxPolicy.u32MaxNativeCompactionsBeforeShift
                        : BF_ACP_COMPACT_RED_CNT;

  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->u32NextCompactCount = u32PrevCompacts + 1u;
  pstOut->bContextKnown =
      ((0u == u64AfterTokens) && (DM_TRUE == pstCaps->stCtxPolicy.bCompactionZeroTokensIsUnknown))
          ? DM_FALSE
          : DM_TRUE;
  pstOut->bShouldShift = (pstOut->u32NextCompactCount >= u32Limit) ? DM_TRUE : DM_FALSE;
}

static const bf_acp_adapter_vtbl_st g_stAcpStdAdapter = {
    "acp_stdio",
    bf_std__fill_extra_cmd_args,
    bf_std__resolve_transcript_path,
    bf_std__map_perm_to_wire,
    bf_std__map_perm_from_wire,
    bf_std__resolve_guard_launch,
    bf_std__should_skip_set_mode,
    bf_std__apply_handshake_caps,
    bf_std__resolve_context_window,
    bf_std__eval_post_compaction,
};

const bf_acp_adapter_vtbl_st *bf_acp_adapter__std_vtbl(void)
{
  return &g_stAcpStdAdapter;
}
