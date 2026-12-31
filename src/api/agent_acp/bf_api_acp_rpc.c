/**
 ******************************************************************************
 * @file    bf_api_acp_rpc.c
 * @brief   L4 ACP Local RPC 扩展分发器（agent.vendor.list / pool.list / pool.config /
 *          turn.cancel / acp.trace）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.rpc"

#include "bf_api_acp_judge.h"
#include "bf_api_acp_priv.h"
#include "svc/usage/bf_svc_usage_ext.h"

int bf_acp_rules_mount_rpc_telemetry(dm_in bf_acp_rpc_done_cb pfDone, dm_io void *pvDoneUser);

#include <stdio.h>
#include <string.h>

typedef struct bf_acp_cancel_rpc_ctx
{
  bf_acp_rpc_done_cb pfDone;
  void *pvUser;
  int64 i64TurnID;
  int64 i64BotID;
} bf_acp_cancel_rpc_ctx_st;

/* ========================================================================== */
/* L4 Local RPC 扩展分发（5377..5381）                                        */
/* ========================================================================== */

static void bf_acp__rpc_emit_err(dm_in bf_acp_rpc_done_cb pfDone, dm_io void *pvUser,
                                 dm_in int iErr, dm_in const char *pcMsgOpt)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[96];
  const char *pcName = bf_errno_name(iErr);
  const char *pcMsg = (NULL != pcMsgOpt) ? pcMsgOpt : pcName;

  if (NULL == pfDone)
  {
    return;
  }
  (void)snprintf(acHead, sizeof(acHead), "{\"ok\":false,\"error\":{\"code\":%d,\"name\":", iErr);
  if ((DM_OK == bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead)) &&
      (DM_OK == bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcName)) &&
      (DM_OK == bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"message\":")) &&
      (DM_OK == bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcMsg)) &&
      (DM_OK == bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}}")))
  {
    pfDone(iErr, pcBuf, uLen, pvUser);
  }
  else
  {
    pfDone(iErr, "{\"ok\":false}", 12u, pvUser);
  }
  if (NULL != pcBuf)
  {
    dm_free_tag(pcBuf);
  }
}

static const char *bf_acp__slot_state_str(dm_in bf_acp_slot_state_et eSt)
{
  switch (eSt)
  {
  case BF_ACP_ST_STARTING:
    return "starting";
  case BF_ACP_ST_HANDSHAKING:
    return "handshaking";
  case BF_ACP_ST_READY:
    return "ready";
  case BF_ACP_ST_DRAINING:
    return "draining";
  case BF_ACP_ST_STOPPING:
    return "stopping";
  case BF_ACP_ST_GONE:
    return "gone";
  default:
    return "free";
  }
}

static bool_t bf_acp__has_any_live_model(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_VENDOR_COUNT; u32I++)
  {
    uint32 u32Cnt = 0u;
    if ((DM_TRUE ==
         catalog_runtime_models_get(g_astBfVendors[u32I].pcID, NULL, 0u, NULL, 0u, &u32Cnt)) &&
        (u32Cnt > 0u))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static int bf_acp__rpc_append_model_item(dm_io char **ppcBuf, dm_io size_t *puLen,
                                         dm_io size_t *puCap, dm_in bool_t bComma,
                                         dm_in const char *pcVendorID, dm_in const char *pcModelID,
                                         dm_in const char *pcDisplayName,
                                         dm_in uint32 u32ContextWindow)
{
  char acWin[64];
  int iRc = DM_OK;

  if (DM_TRUE == bComma)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "{\"vendor\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pcVendorID);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"id\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pcModelID);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"display_name\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pcDisplayName);
  if (DM_OK == iRc)
  {
    (void)snprintf(acWin, sizeof(acWin), ",\"context_window\":%u}", (unsigned)u32ContextWindow);
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, acWin);
  }
  return iRc;
}

static int bf_acp__rpc_append_vendor_item(dm_io char **ppcBuf, dm_io size_t *puLen,
                                          dm_io size_t *puCap, dm_in const bf_cat_vendor_st *pstV,
                                          dm_in const bf_cat_probe_item_st *pstP,
                                          dm_in bool_t bAnyLive)
{
  char acFlags[416];
  char acDefModel[128];
  bf_acp_vendor_caps_st stMux;
  bf_cat_runtime_thoughts_st stTh;
  bool_t bSupportsSteer = DM_FALSE;
  bool_t bModelsLive =
      catalog_runtime_models_get(pstV->pcID, acDefModel, sizeof(acDefModel), NULL, 0u, NULL);
  const char *pcDefOut =
      (DM_TRUE == bModelsLive) ? acDefModel : ((DM_FALSE == bAnyLive) ? pstV->pcDefaultModel : "");
  bool_t bHasTh = catalog_runtime_thoughts_get(pstV->pcID, &stTh);
  uint32 u32T = 0u;
  int iRc = DM_OK;

  memset(&stMux, 0, sizeof(stMux));
  (void)bf_acp_vendor_mux_caps_get(pstV->pcID, &stMux);
  bSupportsSteer = (BF_ACP_STEER_NONE != stMux.eSteerMode) ? DM_TRUE : DM_FALSE;

  iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "{\"id\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstV->pcID);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"label\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstV->pcLabel);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"exe_name\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstV->pcExeName);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"default_model\":");
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pcDefOut);
  }
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"default_perm_mode\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstV->pcDefaultPermMode);
  if (DM_OK == iRc)
  {
    (void)snprintf(acFlags, sizeof(acFlags),
                   ",\"models_live\":%s,\"cap_extra_dirs\":%s,\"cap_audio\":%s,\"cap_resume\":%s,"
                   "\"supports_mux\":%s,\"supports_session_load\":%s,\"supports_steer\":%s,"
                   "\"steer_mode\":\"%s\",\"available\":%s",
                   (DM_TRUE == bModelsLive) ? "true" : "false",
                   (DM_TRUE == pstV->bCapExtraDirs) ? "true" : "false",
                   (DM_TRUE == pstV->bCapAudio) ? "true" : "false",
                   (DM_TRUE == pstV->bCapResume) ? "true" : "false",
                   (DM_TRUE == stMux.bSupportsMux) ? "true" : "false",
                   (DM_TRUE == stMux.bSupportsSessionLoad) ? "true" : "false",
                   (DM_TRUE == bSupportsSteer) ? "true" : "false",
                   (DM_TRUE == bSupportsSteer) ? "native" : "none",
                   ((NULL != pstP) && (DM_TRUE == pstP->bAvailable)) ? "true" : "false");
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, acFlags);
  }
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"bin_name\":");
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, (NULL != pstP) ? pstP->acBinName : "");
  }
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"resolved_path\":");
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap,
                                     (NULL != pstP) ? pstP->acResolvedPath : "");
  }
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"version\":");
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, (NULL != pstP) ? pstP->acVersion : "");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"current_thought_level\":");
  }
  if (DM_OK == iRc)
  {
    iRc =
        bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, (DM_TRUE == bHasTh) ? stTh.acCurrent : "");
  }
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"thought_levels\":[");
  for (u32T = 0u; (DM_OK == iRc) && (DM_TRUE == bHasTh) && (u32T < stTh.u32Count); u32T++)
  {
    if (u32T > 0u)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, stTh.aacLevels[u32T]);
  }
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "]}");
  return iRc;
}

static int bf_acp__rpc_vendor_list(dm_in bf_acp_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_cat_probe_item_st astProbes[BF_VENDOR_COUNT];
  bf_cat_runtime_model_st *pastRt = NULL;
  uint32 u32ProbeCnt = 0u;
  uint32 u32MOut = 0u;
  bool_t bAnyLive = bf_acp__has_any_live_model();
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  memset(astProbes, 0, sizeof(astProbes));
  u32ProbeCnt = catalog_probe_results_get(astProbes, BF_VENDOR_COUNT);
  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"vendors\":[");
  for (u32I = 0u; (DM_OK == iRc) && (u32I < BF_VENDOR_COUNT); u32I++)
  {
    const bf_cat_vendor_st *pstV = &g_astBfVendors[u32I];
    const bf_cat_probe_item_st *pstP = NULL;
    uint32 u32J = 0u;
    for (u32J = 0u; u32J < u32ProbeCnt; u32J++)
    {
      if (0 == strcmp(astProbes[u32J].acVendorID, pstV->pcID))
      {
        pstP = &astProbes[u32J];
        break;
      }
    }
    if (u32I > 0u)
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    if (DM_OK == iRc)
      iRc = bf_acp__rpc_append_vendor_item(&pcBuf, &uLen, &uCap, pstV, pstP, bAnyLive);
  }
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "],\"models\":[");
  pastRt = (bf_cat_runtime_model_st *)dm_calloc_tag(BF_CAT_RUNTIME_MODELS_MAX, sizeof(*pastRt),
                                                    DM_MEM_TAG_SCENARIO);
  if (NULL == pastRt)
    iRc = DM_ALLOC;
  for (u32I = 0u; (DM_OK == iRc) && (u32I < BF_VENDOR_COUNT); u32I++)
  {
    const bf_cat_vendor_st *pstV = &g_astBfVendors[u32I];
    uint32 u32RtCnt = 0u;
    uint32 u32K = 0u;
    if (DM_TRUE != catalog_runtime_models_get(pstV->pcID, NULL, 0u, pastRt,
                                              BF_CAT_RUNTIME_MODELS_MAX, &u32RtCnt))
    {
      continue;
    }
    for (u32K = 0u; (DM_OK == iRc) && (u32K < u32RtCnt); u32K++)
    {
      iRc = bf_acp__rpc_append_model_item(
          &pcBuf, &uLen, &uCap, (u32MOut > 0u) ? DM_TRUE : DM_FALSE, pstV->pcID,
          pastRt[u32K].acModelID, pastRt[u32K].acDisplayName, pastRt[u32K].u32ContextWindow);
      u32MOut++;
    }
  }
  if ((DM_OK == iRc) && (0u == u32MOut))
  {
    for (u32I = 0u; (DM_OK == iRc) && (u32I < BF_CATALOG_MODEL_COUNT); u32I++)
    {
      const bf_cat_model_st *pstM = &g_astBfModels[u32I];
      iRc = bf_acp__rpc_append_model_item(&pcBuf, &uLen, &uCap, (u32MOut > 0u) ? DM_TRUE : DM_FALSE,
                                          pstM->pcVendorID, pstM->pcModelID, pstM->pcDisplayName,
                                          pstM->u32ContextWindow);
      u32MOut++;
    }
  }
  if (NULL != pastRt)
    dm_free_tag(pastRt);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]}");
  if (DM_OK != iRc)
  {
    if (NULL != pcBuf)
      dm_free_tag(pcBuf);
    bf_acp__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  if (NULL != pfDone)
    pfDone(DM_OK, pcBuf, uLen, pvUser);
  dm_free_tag(pcBuf);
  return DM_OK;
}

#define BF_ACP_POOL_LIST_JSON_MAX (896u * 1024u)

static int bf_acp__rpc_pool_list(dm_in bf_acp_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_acp_slot_view_st *pastViews = NULL;
  bf_acp_pool_cfg_st stCfg;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  bool_t bTruncated = DM_FALSE;
  char acTail[256];
  int iRc = DM_OK;

  memset(&stCfg, 0, sizeof(stCfg));
  iRc = bf_acp_pool_config_get(&stCfg);
  if (DM_OK != iRc)
  {
    bf_acp__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  pastViews = (bf_acp_slot_view_st *)dm_calloc_tag(BF_ACP_SLOT_MAX, sizeof(*pastViews),
                                                   DM_MEM_TAG_SCENARIO);
  if (NULL == pastViews)
  {
    bf_acp__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  iRc = bf_acp_pool_list(pastViews, BF_ACP_SLOT_MAX, &u32Cnt);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"slots\":[");
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Cnt); u32I++)
  {
    const bf_acp_slot_view_st *pstV = &pastViews[u32I];
    char acNum[224];
    if (uLen >= BF_ACP_POOL_LIST_JSON_MAX)
    {
      bTruncated = DM_TRUE;
      break;
    }
    if (u32I > 0u)
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    if (DM_OK == iRc)
    {
      (void)snprintf(
          acNum, sizeof(acNum),
          "{\"slot_id\":%u,\"proc_id\":%u,\"shared_mux\":%s,\"state\":", (unsigned)pstV->u32SlotID,
          (unsigned)pstV->u32ProcID, (DM_TRUE == pstV->bSharedMux) ? "true" : "false");
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acNum);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, bf_acp__slot_state_str(pstV->eState));
    }
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"vendor\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstV->acVendor);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"perm_mode\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstV->acPermMode);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"model\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstV->acModel);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"effort\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstV->acEffort);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"service_tier\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstV->acServiceTier);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"native_session_id\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstV->acNativeSessID);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"cwd\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstV->acCwd);
    if (DM_OK == iRc)
    {
      (void)snprintf(acNum, sizeof(acNum),
                     ",\"skip_perms\":%s,\"active_turns\":%u,\"turn_count\":%u,"
                     "\"watermark_pct\":%u,\"last_active_ms\":%llu}",
                     (DM_TRUE == pstV->bSkipPerms) ? "true" : "false",
                     (unsigned)pstV->u32ActiveTurns, (unsigned)pstV->u32TurnCount,
                     (unsigned)pstV->u32WatermarkPct,
                     (unsigned long long)pstV->u64LastActiveMonoMs);
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acNum);
    }
  }
  dm_free_tag(pastViews);
  if (DM_OK == iRc)
  {
    (void)snprintf(acTail, sizeof(acTail),
                   "],\"max_sessions\":%u,\"idle_close_sec\":%u,\"soft_mux_cap\":%u,"
                   "\"scale_down_sec\":%u,\"max_live_procs\":%u,\"total_slots\":%u,"
                   "\"truncated\":%s}",
                   (unsigned)stCfg.u32MaxSessions, (unsigned)stCfg.u32IdleCloseSec,
                   (unsigned)stCfg.u32SoftMuxCap, (unsigned)stCfg.u32ScaleDownSec,
                   (unsigned)stCfg.u32MaxLiveProcs, (unsigned)u32Cnt,
                   (DM_TRUE == bTruncated) ? "true" : "false");
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acTail);
  }
  if (DM_OK != iRc)
  {
    if (NULL != pcBuf)
      dm_free_tag(pcBuf);
    bf_acp__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  if (NULL != pfDone)
    pfDone(DM_OK, pcBuf, uLen, pvUser);
  dm_free_tag(pcBuf);
  return DM_OK;
}

static void bf_acp__on_cancel_rpc_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_acp_cancel_rpc_ctx_st *pstC = (bf_acp_cancel_rpc_ctx_st *)pvUser;
  if (NULL == pstC)
  {
    return;
  }
  if (DM_OK == iRc)
  {
    if (NULL != pstC->pfDone)
    {
      pstC->pfDone(DM_OK, "{\"ok\":true}", 11u, pstC->pvUser);
    }
  }
  else
  {
    bf_acp__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, NULL);
  }
  dm_free_tag(pstC);
}

static void bf_acp__on_remote_cancel_rpc_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_acp_cancel_rpc_ctx_st *pstC = (bf_acp_cancel_rpc_ctx_st *)pvUser;
  int iDbRc = DM_OK;

  if (NULL == pstC)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf_acp__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, NULL);
    dm_free_tag(pstC);
    return;
  }
  if (pstC->i64TurnID <= 0)
  {
    if (NULL != pstC->pfDone)
    {
      pstC->pfDone(DM_OK, "{\"ok\":true}", 11u, pstC->pvUser);
    }
    dm_free_tag(pstC);
    return;
  }
  iDbRc = bf_chat_turn_cancel(pstC->i64TurnID, pstC->i64BotID, bf_acp__on_cancel_rpc_done, pstC);
  if (DM_OK != iDbRc)
  {
    bf_acp__rpc_emit_err(pstC->pfDone, pstC->pvUser, iDbRc, NULL);
    dm_free_tag(pstC);
  }
}

static int bf_acp__rpc_handle_turn_cancel(dm_in const dm_json_val_t *pstRoot,
                                          dm_in bf_acp_rpc_done_cb pfDone, dm_io void *pvDoneUser)
{
  int64 i64Turn = dm_json_int(pstRoot, "/turn_id", 0);
  int64 i64Bot = dm_json_int(pstRoot, "/bot_id", 0);
  const char *pcTurnUid = dm_json_str(pstRoot, "/turn_uid", "");
  const char *pcBotUid = dm_json_str(pstRoot, "/bot_uid", "");
  bf_acp_cancel_rpc_ctx_st *pstC = NULL;
  int iLocalCancelRc = DM_NOT_FOUND;
  int iRemoteCancelRc = DM_NOT_FOUND;
  int iRc = DM_OK;

  if ((i64Bot <= 0) && (NULL != pcBotUid) && ('\0' != pcBotUid[0]))
  {
    i64Bot = bf_chat_bot_find_id_by_uid_cached(pcBotUid);
  }
  if ((i64Turn <= 0) && (i64Bot > 0))
  {
    i64Turn = bf_acp__runner_active_turn_for_bot(i64Bot);
  }
  iLocalCancelRc = bf_acp_cancel_turn_by_id(i64Turn, i64Bot);
  if ((DM_OK != iLocalCancelRc) && (NULL != g_stAcpMgr.stHooks.pfRemoteCancelAsync))
  {
    pstC = (bf_acp_cancel_rpc_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
    if (NULL == pstC)
    {
      bf_acp__rpc_emit_err(pfDone, pvDoneUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
    pstC->pfDone = pfDone;
    pstC->pvUser = pvDoneUser;
    pstC->i64TurnID = i64Turn;
    pstC->i64BotID = i64Bot;
    iRemoteCancelRc = g_stAcpMgr.stHooks.pfRemoteCancelAsync(pcTurnUid, i64Turn, i64Bot, pcBotUid,
                                                             bf_acp__on_remote_cancel_rpc_done,
                                                             pstC, g_stAcpMgr.stHooks.pvUser);
    if (DM_OK == iRemoteCancelRc)
    {
      return DM_OK;
    }
    dm_free_tag(pstC);
    pstC = NULL;
    if (DM_NOT_FOUND != iRemoteCancelRc)
    {
      bf_acp__rpc_emit_err(pfDone, pvDoneUser, iRemoteCancelRc, NULL);
      return iRemoteCancelRc;
    }
  }
  else if ((DM_OK != iLocalCancelRc) && (NULL != g_stAcpMgr.stHooks.pfRemoteCancel))
  {
    iRemoteCancelRc = g_stAcpMgr.stHooks.pfRemoteCancel(i64Turn, i64Bot, g_stAcpMgr.stHooks.pvUser);
  }
  if ((DM_OK != iLocalCancelRc) && (DM_OK == iRemoteCancelRc) && (i64Turn <= 0))
  {
    if (NULL != pfDone)
    {
      pfDone(DM_OK, "{\"ok\":true}", 11u, pvDoneUser);
    }
    return DM_OK;
  }
  pstC = (bf_acp_cancel_rpc_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    bf_acp__rpc_emit_err(pfDone, pvDoneUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstC->pfDone = pfDone;
  pstC->pvUser = pvDoneUser;
  iRc = bf_chat_turn_cancel(i64Turn, i64Bot, bf_acp__on_cancel_rpc_done, pstC);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstC);
    bf_acp__rpc_emit_err(pfDone, pvDoneUser, iRc, NULL);
  }
  return iRc;
}

static int bf_acp__rpc_trace_list(dm_in const dm_json_val_t *pstRoot,
                                  dm_in bf_acp_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_acp_trace_item_st *pastFrames = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  int64 i64TurnID = dm_json_int(pstRoot, "/turn_id", 0);
  int iRc = DM_OK;

  pastFrames = (bf_acp_trace_item_st *)dm_calloc_tag(BF_ACP_TRACE_RING_MAX, sizeof(*pastFrames),
                                                     DM_MEM_TAG_SCENARIO);
  if (NULL == pastFrames)
  {
    bf_acp__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  iRc = bf_acp_trace_list(i64TurnID, pastFrames, BF_ACP_TRACE_RING_MAX, &u32Cnt);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"frames\":[");
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Cnt); u32I++)
  {
    char acHead[128];
    if (u32I > 0u)
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    if (DM_OK == iRc)
    {
      (void)snprintf(acHead, sizeof(acHead), "{\"turn_id\":%lld,\"ts_ms\":%lld,\"dir\":",
                     (long long)pastFrames[u32I].i64TurnID, (long long)pastFrames[u32I].i64TsMs);
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
    }
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pastFrames[u32I].acDir);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"frame\":");
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pastFrames[u32I].acFrame);
    }
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
  }
  dm_free_tag(pastFrames);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]}");
  if (DM_OK != iRc)
  {
    if (NULL != pcBuf)
      dm_free_tag(pcBuf);
    bf_acp__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  if (NULL != pfDone)
    pfDone(DM_OK, pcBuf, uLen, pvUser);
  dm_free_tag(pcBuf);
  return DM_OK;
}

int bf_acp_rpc_dispatch(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                        dm_in const char *pcReqJson, dm_in size_t uReqLen,
                        dm_in bf_acp_rpc_done_cb pfDone, dm_io void *pvDoneUser,
                        dm_io void *pvExtUser)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iErr = DM_OK;
  int iRc = DM_OK;

  (void)u32Role;
  (void)u8Flags;
  (void)pvExtUser;

  if (DM_TRUE != g_stAcpMgr.bInited)
  {
    bf_acp__rpc_emit_err(pfDone, pvDoneUser, DM_LINK_ERR_STATE, "acp module not initialized");
    return DM_LINK_ERR_STATE;
  }
  pstDoc = ((NULL != pcReqJson) && (uReqLen > 0u)) ? dm_json_read(pcReqJson, uReqLen, 0u, &iErr)
                                                   : dm_json_read("{}", 2u, 0u, &iErr);
  if (NULL == pstDoc)
  {
    int iCode = (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
    bf_acp__rpc_emit_err(pfDone, pvDoneUser, iCode, "invalid json");
    return iCode;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  switch (u32LinkID)
  {
  case BF_RPC_AGENT_VENDOR_LIST:
    iRc = bf_acp__rpc_vendor_list(pfDone, pvDoneUser);
    break;
  case BF_RPC_AGENT_POOL_LIST:
    iRc = bf_acp__rpc_pool_list(pfDone, pvDoneUser);
    break;
  case BF_RPC_AGENT_POOL_CONFIG:
  {
    bf_acp_pool_cfg_st stCfg;
    int64 i64Max = 0;
    int64 i64Idle = 0;
    memset(&stCfg, 0, sizeof(stCfg));
    (void)bf_acp_pool_config_get(&stCfg);
    i64Max = dm_json_int(pstRoot, "/max_sessions", (int64)stCfg.u32MaxSessions);
    i64Idle = dm_json_int(pstRoot, "/idle_close_sec", (int64)stCfg.u32IdleCloseSec);
    if ((i64Max < 0) || (i64Max > (int64)BF_ACP_MAX_SESSIONS_LIMIT) || (i64Idle < 0) ||
        (i64Idle > (int64)BF_ACP_MAX_IDLE_SEC))
    {
      iRc = DM_RANGE;
      bf_acp__rpc_emit_err(pfDone, pvDoneUser, DM_RANGE, "pool config out of range");
      break;
    }
    stCfg.u32MaxSessions = (uint32)i64Max;
    stCfg.u32IdleCloseSec = (uint32)i64Idle;
    {
      int64 i64Sil =
          dm_json_int(pstRoot, "/turn_silence_timeout_ms", (int64)stCfg.u32TurnSilenceTimeoutMs);
      int64 i64Tick = dm_json_int(pstRoot, "/watchdog_tick_ms", (int64)stCfg.u32WatchdogTickMs);
      int64 i64Soft = dm_json_int(pstRoot, "/soft_mux_cap", (int64)stCfg.u32SoftMuxCap);
      int64 i64Scale = dm_json_int(pstRoot, "/scale_down_sec", (int64)stCfg.u32ScaleDownSec);
      int64 i64Live = dm_json_int(pstRoot, "/max_live_procs", (int64)stCfg.u32MaxLiveProcs);
      if ((i64Soft < 0) || (i64Soft > (int64)BF_ACP_MAX_SESSIONS_LIMIT) || (i64Scale < 0) ||
          (i64Scale > (int64)BF_ACP_MAX_IDLE_SEC) || (i64Live < 0) ||
          (i64Live > (int64)BF_ACP_PROC_MAX))
      {
        iRc = DM_RANGE;
        bf_acp__rpc_emit_err(pfDone, pvDoneUser, DM_RANGE, "pool config out of range");
        break;
      }
      if (i64Sil >= 0)
        stCfg.u32TurnSilenceTimeoutMs = (uint32)i64Sil;
      if (i64Tick >= 0)
        stCfg.u32WatchdogTickMs = (uint32)i64Tick;
      stCfg.u32SoftMuxCap = (uint32)i64Soft;
      stCfg.u32ScaleDownSec = (uint32)i64Scale;
      stCfg.u32MaxLiveProcs = (uint32)i64Live;
    }
    iRc = bf_acp_pool_config_set(&stCfg);
    if (DM_OK == iRc)
    {
      if (NULL != pfDone)
        pfDone(DM_OK, "{\"ok\":true}", 11u, pvDoneUser);
    }
    else
    {
      bf_acp__rpc_emit_err(pfDone, pvDoneUser, iRc, NULL);
    }
    break;
  }
  case BF_RPC_AGENT_TURN_CANCEL:
    iRc = bf_acp__rpc_handle_turn_cancel(pstRoot, pfDone, pvDoneUser);
    break;
  case BF_RPC_AGENT_ACP_TRACE:
    iRc = bf_acp__rpc_trace_list(pstRoot, pfDone, pvDoneUser);
    break;
  case BF_RPC_AGENT_RULES_GET:
    iRc = bf_acp_rules_mount_rpc_telemetry(pfDone, pvDoneUser);
    break;
  case BF_RPC_AGENT_SEMANTIC_JUDGE:
    iRc = bf_acp_semantic_judge_rpc(pstRoot, pfDone, pvDoneUser);
    if (DM_OK != iRc)
    {
      bf_acp__rpc_emit_err(pfDone, pvDoneUser, iRc, NULL);
    }
    break;
  default:
    iRc = DM_LINK_ERR_NOT_FOUND;
    bf_acp__rpc_emit_err(pfDone, pvDoneUser, DM_LINK_ERR_NOT_FOUND, NULL);
    break;
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}
