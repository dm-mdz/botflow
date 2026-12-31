/**
 ******************************************************************************
 * @file    bf_acp_adapter_reg.c
 * @brief   BF-693 / BF-687 Layer-3 Adapter Registry & Declarative Capability Bridge.
 *          Routes vendors strictly by declarative protocol/caps from
 *          bf_vendor_caps_gen.h with zero scattered strcmp(vendor, ...) branches.
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.adapter.reg"

#include "bf_acp_adapter.h"

#include <string.h>

extern const bf_acp_adapter_vtbl_st *bf_acp_adapter__std_vtbl(void);
extern const bf_acp_adapter_vtbl_st *bf_acp_adapter__codex_vtbl(void);

const bf_acp_adapter_vtbl_st *bf_acp_adapter_get(dm_in const char *pcVendor)
{
  const bf_vendor_harness_caps_st *pstCaps = bf_vendor_harness_caps_by_id(pcVendor);

  if (NULL == pstCaps)
  {
    return NULL;
  }
  if (0 == strcmp(pstCaps->pcProtocol, "codex_app_server"))
  {
    return bf_acp_adapter__codex_vtbl();
  }
  return bf_acp_adapter__std_vtbl();
}

static bf_acp_steer_mode_et bf_adapter__map_steer_kind(dm_in bf_vendor_steer_kind_et eKind)
{
  if (BF_VENDOR_STEER_CONCURRENT_PROMPT == eKind)
  {
    return BF_ACP_STEER_CONCURRENT_PROMPT;
  }
  if (BF_VENDOR_STEER_RPC == eKind)
  {
    return BF_ACP_STEER_RPC;
  }
  return BF_ACP_STEER_NONE;
}

int bf_acp_adapter_fill_vendor_mux_caps(dm_in const char *pcVendor,
                                        dm_out bf_acp_vendor_caps_st *pstOut)
{
  const bf_vendor_harness_caps_st *pstCaps = NULL;

  if ((NULL == pcVendor) || ('\0' == pcVendor[0]) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  pstCaps = bf_vendor_harness_caps_by_id(pcVendor);
  if (NULL == pstCaps)
  {
    return BF_CAT_E_VENDOR_UNKNOWN;
  }
  bf_acp__copy_str(pstOut->acVendor, sizeof(pstOut->acVendor), pstCaps->pcVendorID);
  pstOut->bSupportsMux = (BF_VENDOR_PROC_SHARED_MUX == pstCaps->eProcModel) ? DM_TRUE : DM_FALSE;
  pstOut->bSupportsSessionLoad = pstCaps->bSupportsSessionLoad;
  pstOut->bSupportsSessionClose = pstCaps->bSupportsSessionClose;
  pstOut->u32MaxMuxSessions = pstCaps->u32MaxSessionsPerProc;
  pstOut->eSteerMode = bf_adapter__map_steer_kind(pstCaps->eSteerKind);
  bf_acp__copy_str(pstOut->acHardBoundaryNote, sizeof(pstOut->acHardBoundaryNote),
                   pstCaps->pcHardBoundaryNote);
  return DM_OK;
}

bool_t bf_acp_adapter_resolve_context_window(dm_in const char *pcVendor,
                                             dm_in uint64 u64NativeWindow,
                                             dm_in bool_t bExplicitZeroWin,
                                             dm_in uint64 u64CatalogWindow,
                                             dm_out bf_acp_context_window_res_st *pstOut)
{
  const bf_vendor_harness_caps_st *pstCaps = bf_vendor_harness_caps_by_id(pcVendor);
  const bf_acp_adapter_vtbl_st *pstAdp = bf_acp_adapter_get(pcVendor);

  if (NULL == pstOut)
  {
    return DM_FALSE;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  if ((NULL == pstCaps) || (NULL == pstAdp) || (NULL == pstAdp->pfResolveContextWindow))
  {
    if (u64NativeWindow > 0u)
    {
      pstOut->u64EffectiveWindow = u64NativeWindow;
      pstOut->bIsNative = DM_TRUE;
      pstOut->bWindowKnown = DM_TRUE;
      return DM_TRUE;
    }
    if ((DM_FALSE == bExplicitZeroWin) && (u64CatalogWindow > 0u))
    {
      pstOut->u64EffectiveWindow = u64CatalogWindow;
      pstOut->bWindowKnown = DM_TRUE;
      return DM_TRUE;
    }
    return DM_FALSE;
  }
  pstAdp->pfResolveContextWindow(pstCaps, u64NativeWindow, bExplicitZeroWin, u64CatalogWindow,
                                 pstOut);
  return pstOut->bWindowKnown;
}

void bf_acp_adapter_eval_post_compaction(dm_in const char *pcVendor, dm_in uint32 u32PrevCompacts,
                                         dm_in uint64 u64AfterTokens,
                                         dm_out bf_acp_compaction_eval_st *pstOut)
{
  const bf_vendor_harness_caps_st *pstCaps = bf_vendor_harness_caps_by_id(pcVendor);
  const bf_acp_adapter_vtbl_st *pstAdp = bf_acp_adapter_get(pcVendor);

  if (NULL == pstOut)
  {
    return;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  if ((NULL == pstCaps) || (NULL == pstAdp) || (NULL == pstAdp->pfEvalPostCompaction))
  {
    pstOut->u32NextCompactCount = u32PrevCompacts + 1u;
    pstOut->bContextKnown = (u64AfterTokens > 0u) ? DM_TRUE : DM_FALSE;
    pstOut->bShouldShift =
        (pstOut->u32NextCompactCount >= BF_ACP_COMPACT_RED_CNT) ? DM_TRUE : DM_FALSE;
    return;
  }
  pstAdp->pfEvalPostCompaction(pstCaps, u32PrevCompacts, u64AfterTokens, pstOut);
}
