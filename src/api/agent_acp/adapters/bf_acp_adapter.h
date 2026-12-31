/**
 ******************************************************************************
 * @file    bf_acp_adapter.h
 * @brief   BF-693 / BF-687 Layer-3 Declarative Harness Vendor Adapter VTable:
 *          isolates protocol-specific framing, rollout transcript discovery,
 *          context window calibration, and post-compaction policy from the
 *          vendor-agnostic Layer-1 session governance core.
 ******************************************************************************
 */
#ifndef BF_ACP_ADAPTER_H
#define BF_ACP_ADAPTER_H

#include "api/agent_acp/bf_api_acp_priv.h"
#include "api/agent_acp/bf_vendor_caps_gen.h"

#ifdef __cplusplus
extern "C"
{
#endif

typedef struct bf_acp_context_window_res
{
  uint64 u64EffectiveWindow;
  bool_t bIsNative;
  bool_t bWindowKnown;
} bf_acp_context_window_res_st;

typedef struct bf_acp_compaction_eval
{
  bool_t bContextKnown;
  bool_t bShouldShift;
  uint32 u32NextCompactCount;
} bf_acp_compaction_eval_st;

typedef struct bf_acp_adapter_vtbl
{
  const char *pcProtocol; /* "acp_stdio" | "codex_app_server" */
  int (*pfFillExtraCmdArgs)(dm_in const bf_vendor_harness_caps_st *pstCaps,
                            dm_in const bf_cat_perm_mode_st *pstPerm,
                            dm_in const char *pcServiceTier, dm_io bf_acp_cmd_spec_st *pstOut);
  bool_t (*pfResolveTranscriptPath)(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                    dm_in const char *pcSessID, dm_in const char *pcDataDirOpt,
                                    dm_out char *pcPathOut, dm_in size_t uCap);
  const char *(*pfMapPermToWire)(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                 dm_in const char *pcPermMode);
  const char *(*pfMapPermFromWire)(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                   dm_in const char *pcWireMode);
  void (*pfResolveGuardLaunch)(dm_in const bf_vendor_harness_caps_st *pstCaps,
                               dm_in bool_t bRestrictSubagents, dm_in const char *pcExtraFlagsIn,
                               dm_out char *pcExtraOut, dm_in size_t uExtraCap,
                               dm_out char *pcEnvEntryOut, dm_in size_t uEnvCap);
  bool_t (*pfShouldSkipSessionSetMode)(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                       dm_in const char *pcPermMode);
  void (*pfApplyHandshakeCaps)(dm_in const bf_vendor_harness_caps_st *pstCaps,
                               dm_io bf_acp_proc_st *pstProc, dm_in const dm_json_val_t *pstRoot);
  void (*pfResolveContextWindow)(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                 dm_in uint64 u64NativeWindow, dm_in bool_t bExplicitZeroWin,
                                 dm_in uint64 u64CatalogWindow,
                                 dm_out bf_acp_context_window_res_st *pstOut);
  void (*pfEvalPostCompaction)(dm_in const bf_vendor_harness_caps_st *pstCaps,
                               dm_in uint32 u32PrevCompacts, dm_in uint64 u64AfterTokens,
                               dm_out bf_acp_compaction_eval_st *pstOut);
} bf_acp_adapter_vtbl_st;

/**
 * @brief Lookup Layer-3 adapter vtable for a vendor ID using bf_vendor_caps_gen.h.
 *        Returns NULL if pcVendor is unknown.
 */
const bf_acp_adapter_vtbl_st *bf_acp_adapter_get(dm_in const char *pcVendor);

/**
 * @brief Populate bf_acp_vendor_caps_st from schema/vendors.json declarative caps.
 */
int bf_acp_adapter_fill_vendor_mux_caps(dm_in const char *pcVendor,
                                        dm_out bf_acp_vendor_caps_st *pstOut);

/**
 * @brief BF-687: Resolve effective context window separating native modelContextWindow
 *        from catalog/policy fallback (native > 0 is never overwritten by fallback).
 */
bool_t bf_acp_adapter_resolve_context_window(dm_in const char *pcVendor,
                                             dm_in uint64 u64NativeWindow,
                                             dm_in bool_t bExplicitZeroWin,
                                             dm_in uint64 u64CatalogWindow,
                                             dm_out bf_acp_context_window_res_st *pstOut);

/**
 * @brief BF-687: Evaluate post-compaction state honoring compaction_zero_tokens_is_unknown
 *        and max_native_compactions_before_shift.
 */
void bf_acp_adapter_eval_post_compaction(dm_in const char *pcVendor, dm_in uint32 u32PrevCompacts,
                                         dm_in uint64 u64AfterTokens,
                                         dm_out bf_acp_compaction_eval_st *pstOut);

/**
 * @brief BF-687: Locate Codex rollout JSONL under nested sessions/YYYY/MM/DD/rollout-*-<id>.jsonl
 *        (falling back to flat sessions/<id>.jsonl if present). Pure DM FS, 0 OS macros.
 */
bool_t bf_acp_adapter_codex_find_rollout(dm_in const char *pcSessionsRoot,
                                         dm_in const char *pcThreadID, dm_out char *pcPathOut,
                                         dm_in size_t uCap);

#ifdef __cplusplus
}
#endif

#endif /* BF_ACP_ADAPTER_H */
