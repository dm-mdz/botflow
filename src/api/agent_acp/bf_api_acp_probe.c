/**
 ******************************************************************************
 * @file    bf_api_acp_probe.c
 * @brief   L4 ACP 运行时模型动态探测、session/new 模型解析与 session/set_model 下发（BF-P3-053）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.probe"

#include "adapters/bf_acp_adapter.h"
#include "bf_api_acp_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <stdio.h>
#include <string.h>

#define BF_ACP_MPROBE_MAX 16u
#define BF_ACP_MPROBE_RX_MAX (256u * 1024u)

typedef struct bf_acp_mprobe
{
  bool_t bUsed;
  uint32 u32Gen;
  uint64 u64SnapGen;
  char acVendor[32];
  bf_proc_h hProc;
  char *pcRxBuf;
  size_t uRxLen;
  size_t uRxCap;
  size_t uTotalRxBytes;
  uint64 u64StartMonoMs;
  bool_t bSentSessNew;
  bool_t bDone;
  bool_t bReported;
} bf_acp_mprobe_st;

static bf_acp_mprobe_st g_astMProbes[BF_ACP_MPROBE_MAX];
static uint32 g_u32MProbeGen = 1u;
static bf_dfx_rl_bucket_st g_stCatProbeEmptyRlBkt;

static bool_t bf_acp__ascii_ends_with_ci(dm_in const char *pcStr, dm_in const char *pcSuffix)
{
  size_t uStrLen = 0u;
  size_t uSufLen = 0u;
  size_t uI = 0u;

  if ((NULL == pcStr) || (NULL == pcSuffix))
    return DM_FALSE;
  uStrLen = strlen(pcStr);
  uSufLen = strlen(pcSuffix);
  if (uStrLen < uSufLen)
    return DM_FALSE;
  for (uI = 0u; uI < uSufLen; uI++)
  {
    if (bf_ascii_lower(pcStr[uStrLen - uSufLen + uI]) != bf_ascii_lower(pcSuffix[uI]))
      return DM_FALSE;
  }
  return DM_TRUE;
}

void bf_acp__prepare_spawn_cmd(dm_in const char *pcExe, dm_in const char *const *ppcOrigArgs,
                               dm_in uint32 u32OrigCount, dm_out bf_acp_spawn_cmd_st *pstOut)
{
  bool_t bIsBatch = DM_FALSE;
  uint32 u32I = 0u;
  uint32 u32MaxArgs = (uint32)(ARRAY_SIZE(pstOut->apcArgs) - 1u);

  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->pcProgram = pcExe;
  if ((NULL == pcExe) || ('\0' == pcExe[0]))
    return;

  bIsBatch = ((DM_TRUE == bf_acp__ascii_ends_with_ci(pcExe, ".cmd")) ||
              (DM_TRUE == bf_acp__ascii_ends_with_ci(pcExe, ".bat")))
                 ? DM_TRUE
                 : DM_FALSE;
  if ((DM_TRUE == bIsBatch) &&
      (DM_TRUE == catalog_find_bin_in_path("cmd.exe", pstOut->acCmdExe, sizeof(pstOut->acCmdExe))))
  {
    pstOut->pcProgram = pstOut->acCmdExe;
    pstOut->apcArgs[pstOut->u32ArgCount++] = "/d";
    pstOut->apcArgs[pstOut->u32ArgCount++] = "/c";
    pstOut->apcArgs[pstOut->u32ArgCount++] = pcExe;
  }

  if (NULL != ppcOrigArgs)
  {
    for (u32I = 0u; (u32I < u32OrigCount) && (pstOut->u32ArgCount < u32MaxArgs); u32I++)
    {
      if (NULL != ppcOrigArgs[u32I])
      {
        pstOut->apcArgs[pstOut->u32ArgCount++] = ppcOrigArgs[u32I];
      }
    }
  }
  pstOut->apcArgs[pstOut->u32ArgCount] = NULL;
}

const char *bf_acp__map_perm_mode_to_acp(dm_in const char *pcVendor, dm_in const char *pcPermMode)
{
  const bf_vendor_harness_caps_st *pstHC = bf_vendor_harness_caps_by_id(pcVendor);
  const bf_acp_adapter_vtbl_st *pstAdp = bf_acp_adapter_get(pcVendor);

  if ((NULL == pcPermMode) || ('\0' == pcPermMode[0]))
    return "";
  if ((NULL != pstHC) && (NULL != pstAdp) && (NULL != pstAdp->pfMapPermToWire))
    return pstAdp->pfMapPermToWire(pstHC, pcPermMode);
  return pcPermMode;
}

const char *bf_acp__map_perm_mode_from_acp(dm_in const char *pcVendor, dm_in const char *pcAcpMode)
{
  const bf_vendor_harness_caps_st *pstHC = bf_vendor_harness_caps_by_id(pcVendor);
  const bf_acp_adapter_vtbl_st *pstAdp = bf_acp_adapter_get(pcVendor);

  if ((NULL == pcAcpMode) || ('\0' == pcAcpMode[0]))
    return "";
  if ((NULL != pstHC) && (NULL != pstAdp) && (NULL != pstAdp->pfMapPermFromWire))
    return pstAdp->pfMapPermFromWire(pstHC, pcAcpMode);
  return pcAcpMode;
}

typedef bool_t (*bf_acp_cfg_opt_visit_fn)(dm_in const dm_json_val_t *pstRoot,
                                          dm_in const char *pcPrefix, dm_io void *pvCtx);

typedef struct bf_acp_model_collect
{
  const char *pcVendor;
  bf_cat_runtime_model_st *pastBuf;
  uint32 *pu32Cnt;
} bf_acp_model_collect_st;

static bool_t bf_acp__is_cfg_opt_group(dm_in const dm_json_val_t *pstRoot, dm_in uint32 u32Opt,
                                       dm_in uint32 u32K)
{
  static const char *const kSuf[3] = {"group", "name", "options/0/value"};
  char acPtr[112];
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < 3u; u32I++)
  {
    (void)snprintf(acPtr, sizeof(acPtr), "/result/configOptions/%u/options/%u/%s", u32Opt, u32K,
                   kSuf[u32I]);
    if (NULL != dm_json_str(pstRoot, acPtr, NULL))
      return DM_TRUE;
  }
  return DM_FALSE;
}

static void bf_acp__walk_config_opts(dm_in const dm_json_val_t *pstRoot, dm_in uint32 u32Opt,
                                     dm_in uint32 u32InnerMax,
                                     dm_in bf_acp_cfg_opt_visit_fn pfVisit, dm_io void *pvCtx)
{
  uint32 u32K = 0u;

  for (u32K = 0u; u32K < BF_CAT_RUNTIME_MODELS_MAX; u32K++)
  {
    char acPfx[112];
    uint32 u32M = 0u;

    (void)snprintf(acPfx, sizeof(acPfx), "/result/configOptions/%u/options/%u", u32Opt, u32K);
    if (DM_TRUE == pfVisit(pstRoot, acPfx, pvCtx))
      continue;
    if (DM_FALSE == bf_acp__is_cfg_opt_group(pstRoot, u32Opt, u32K))
      break;
    for (u32M = 0u; u32M < u32InnerMax; u32M++)
    {
      (void)snprintf(acPfx, sizeof(acPfx), "/result/configOptions/%u/options/%u/options/%u", u32Opt,
                     u32K, u32M);
      if (DM_FALSE == pfVisit(pstRoot, acPfx, pvCtx))
        break;
    }
  }
}

static bool_t bf_acp__visit_thought_opt(dm_in const dm_json_val_t *pstRoot,
                                        dm_in const char *pcPrefix, dm_io void *pvCtx)
{
  bf_cat_runtime_thoughts_st *pstTh = (bf_cat_runtime_thoughts_st *)pvCtx;
  char acPtr[128];
  const char *pcVal = NULL;
  uint32 u32I = 0u;

  (void)snprintf(acPtr, sizeof(acPtr), "%s/value", pcPrefix);
  pcVal = dm_json_str(pstRoot, acPtr, NULL);
  if ((NULL == pcVal) || ('\0' == pcVal[0]))
    return DM_FALSE;
  if (pstTh->u32Count >= BF_CAT_RUNTIME_THOUGHTS_MAX)
    return DM_TRUE;
  for (u32I = 0u; u32I < pstTh->u32Count; u32I++)
  {
    if (0 == strcmp(pstTh->aacLevels[u32I], pcVal))
      return DM_TRUE;
  }
  bf_acp__copy_str(pstTh->aacLevels[pstTh->u32Count++], sizeof(pstTh->aacLevels[0]), pcVal);
  return DM_TRUE;
}

static void bf_acp__parse_config_options_meta(dm_in const dm_json_val_t *pstRoot,
                                              dm_io bf_acp_slot_st *pstSlotOpt,
                                              dm_in const char *pcVendorOpt)
{
  uint32 u32I = 0u;
  bf_cat_runtime_thoughts_st stTh;
  bool_t bFoundTh = DM_FALSE;

  if (NULL == pstRoot)
    return;
  memset(&stTh, 0, sizeof(stTh));
  if (NULL != pstSlotOpt)
  {
    pstSlotOpt->stCaps.bCapConfigOptions = DM_FALSE;
    pstSlotOpt->bHasModelConfigOpt = DM_FALSE;
    pstSlotOpt->bHasThoughtConfigOpt = DM_FALSE;
    pstSlotOpt->bHasModeConfigOpt = DM_FALSE;
    pstSlotOpt->acConfigModelOptID[0] = '\0';
    pstSlotOpt->acConfigThoughtOptID[0] = '\0';
    pstSlotOpt->acConfigModeOptID[0] = '\0';
  }

  for (u32I = 0u; u32I < 16u; u32I++)
  {
    char acPtrId[80];
    char acPtrCat[80];
    char acPtrCur[80];
    const char *pcOptID = NULL;
    const char *pcCat = NULL;
    const char *pcCur = NULL;

    (void)snprintf(acPtrId, sizeof(acPtrId), "/result/configOptions/%u/id", u32I);
    pcOptID = dm_json_str(pstRoot, acPtrId, NULL);
    if ((NULL == pcOptID) || ('\0' == pcOptID[0]))
      break;

    if (NULL != pstSlotOpt)
      pstSlotOpt->stCaps.bCapConfigOptions = DM_TRUE;
    (void)snprintf(acPtrCat, sizeof(acPtrCat), "/result/configOptions/%u/category", u32I);
    (void)snprintf(acPtrCur, sizeof(acPtrCur), "/result/configOptions/%u/currentValue", u32I);
    pcCat = dm_json_str(pstRoot, acPtrCat, "");
    pcCur = dm_json_str(pstRoot, acPtrCur, "");

    if ((0 == strcmp(pcOptID, "model")) || (0 == strcmp(pcCat, "model")))
    {
      if (NULL != pstSlotOpt)
      {
        pstSlotOpt->bHasModelConfigOpt = DM_TRUE;
        bf_acp__copy_str(pstSlotOpt->acConfigModelOptID, sizeof(pstSlotOpt->acConfigModelOptID),
                         pcOptID);
        if (('\0' == pstSlotOpt->acModel[0]) && ('\0' != pcCur[0]))
        {
          bf_acp__copy_str(pstSlotOpt->acModel, sizeof(pstSlotOpt->acModel), pcCur);
        }
      }
    }
    else if ((0 == strcmp(pcOptID, "thought_level")) || (0 == strcmp(pcCat, "thought_level")) ||
             (0 == strcmp(pcOptID, "reasoning_effort")) || (0 == strcmp(pcOptID, "effort")))
    {
      if (NULL != pstSlotOpt)
      {
        pstSlotOpt->bHasThoughtConfigOpt = DM_TRUE;
        bf_acp__copy_str(pstSlotOpt->acConfigThoughtOptID, sizeof(pstSlotOpt->acConfigThoughtOptID),
                         pcOptID);
      }
      bf_acp__copy_str(stTh.acCurrent, sizeof(stTh.acCurrent), pcCur);
      bf_acp__walk_config_opts(pstRoot, u32I, BF_CAT_RUNTIME_THOUGHTS_MAX,
                               bf_acp__visit_thought_opt, &stTh);
      bFoundTh = DM_TRUE;
    }
    else if ((0 == strcmp(pcOptID, "mode")) || (0 == strcmp(pcCat, "mode")))
    {
      if (NULL != pstSlotOpt)
      {
        pstSlotOpt->bHasModeConfigOpt = DM_TRUE;
        bf_acp__copy_str(pstSlotOpt->acConfigModeOptID, sizeof(pstSlotOpt->acConfigModeOptID),
                         pcOptID);
      }
    }
  }
  if ((DM_TRUE == bFoundTh) && (NULL != pcVendorOpt) && ('\0' != pcVendorOpt[0]))
  {
    (void)catalog_runtime_thoughts_set(pcVendorOpt, &stTh);
  }
}

static uint32 bf_acp__probe_resolve_win(dm_in const dm_json_val_t *pstRoot,
                                        dm_in const char *pcPrefix, dm_in const char *pcVendor,
                                        dm_in const char *pcModelID)
{
  char acPtr[128];
  uint64 u64Win = 0u;

  (void)snprintf(acPtr, sizeof(acPtr), "%s/contextWindow", pcPrefix);
  u64Win = dm_json_u64(pstRoot, acPtr, 0u);
  if (0u == u64Win)
  {
    (void)snprintf(acPtr, sizeof(acPtr), "%s/context_window", pcPrefix);
    u64Win = dm_json_u64(pstRoot, acPtr, 0u);
  }
  if (0u == u64Win)
  {
    (void)snprintf(acPtr, sizeof(acPtr), "%s/inputTokenLimit", pcPrefix);
    u64Win = dm_json_u64(pstRoot, acPtr, 0u);
  }
  return (u64Win > 0u) ? (uint32)u64Win : catalog_resolve_context_window(pcVendor, pcModelID);
}

static bool_t bf_acp__visit_model_opt(dm_in const dm_json_val_t *pstRoot,
                                      dm_in const char *pcPrefix, dm_io void *pvCtx)
{
  bf_acp_model_collect_st *pstC = (bf_acp_model_collect_st *)pvCtx;
  char acPtr[128];
  const char *pcVal = NULL;
  const char *pcName = NULL;
  uint32 u32I = 0u;

  (void)snprintf(acPtr, sizeof(acPtr), "%s/value", pcPrefix);
  pcVal = dm_json_str(pstRoot, acPtr, NULL);
  if ((NULL == pcVal) || ('\0' == pcVal[0]))
    return DM_FALSE;
  if (*pstC->pu32Cnt >= BF_CAT_RUNTIME_MODELS_MAX)
    return DM_TRUE;
  for (u32I = 0u; u32I < *pstC->pu32Cnt; u32I++)
  {
    if (0 == strcmp(pstC->pastBuf[u32I].acModelID, pcVal))
      return DM_TRUE;
  }
  (void)snprintf(acPtr, sizeof(acPtr), "%s/name", pcPrefix);
  pcName = dm_json_str(pstRoot, acPtr, pcVal);
  bf_acp__copy_str(pstC->pastBuf[*pstC->pu32Cnt].acModelID, sizeof(pstC->pastBuf[0].acModelID),
                   pcVal);
  bf_acp__copy_str(pstC->pastBuf[*pstC->pu32Cnt].acDisplayName,
                   sizeof(pstC->pastBuf[0].acDisplayName),
                   ((NULL != pcName) && ('\0' != pcName[0])) ? pcName : pcVal);
  pstC->pastBuf[*pstC->pu32Cnt].u32ContextWindow =
      bf_acp__probe_resolve_win(pstRoot, pcPrefix, pstC->pcVendor, pcVal);
  (*pstC->pu32Cnt)++;
  return DM_TRUE;
}

bool_t bf_acp__ingest_session_models(dm_in const char *pcVendor, dm_in const dm_json_val_t *pstRoot)
{
  const char *pcCur = NULL;
  bf_cat_runtime_model_st *pastBuf = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  if ((NULL == pcVendor) || ('\0' == pcVendor[0]) || (NULL == pstRoot))
    return DM_FALSE;
  bf_acp__parse_config_options_meta(pstRoot, NULL, pcVendor);
  pcCur = dm_json_str(pstRoot, "/result/models/currentModelId", "");

  pastBuf = (bf_cat_runtime_model_st *)dm_calloc_tag(BF_CAT_RUNTIME_MODELS_MAX, sizeof(*pastBuf),
                                                     DM_MEM_TAG_SCENARIO);
  if (NULL == pastBuf)
    return DM_FALSE;

  for (u32I = 0u; u32I < BF_CAT_RUNTIME_MODELS_MAX; u32I++)
  {
    char acPtrId[96];
    char acPtrName[96];
    const char *pcId = NULL;
    const char *pcName = NULL;

    (void)snprintf(acPtrId, sizeof(acPtrId), "/result/models/availableModels/%u/modelId", u32I);
    pcId = dm_json_str(pstRoot, acPtrId, NULL);
    if ((NULL == pcId) || ('\0' == pcId[0]))
    {
      (void)snprintf(acPtrId, sizeof(acPtrId), "/result/models/availableModels/%u/id", u32I);
      pcId = dm_json_str(pstRoot, acPtrId, NULL);
    }
    if ((NULL == pcId) || ('\0' == pcId[0]))
      break;

    (void)snprintf(acPtrName, sizeof(acPtrName), "/result/models/availableModels/%u/name", u32I);
    pcName = dm_json_str(pstRoot, acPtrName, pcId);
    bf_acp__copy_str(pastBuf[u32Cnt].acModelID, sizeof(pastBuf[u32Cnt].acModelID), pcId);
    bf_acp__copy_str(pastBuf[u32Cnt].acDisplayName, sizeof(pastBuf[u32Cnt].acDisplayName),
                     ((NULL != pcName) && ('\0' != pcName[0])) ? pcName : pcId);
    (void)snprintf(acPtrId, sizeof(acPtrId), "/result/models/availableModels/%u", u32I);
    pastBuf[u32Cnt].u32ContextWindow = bf_acp__probe_resolve_win(pstRoot, acPtrId, pcVendor, pcId);
    u32Cnt++;
  }

  if (0u == u32Cnt)
  {
    uint32 u32Opt = 0u;
    for (u32Opt = 0u; u32Opt < 16u; u32Opt++)
    {
      char acPtrOptId[80];
      char acPtrOptCat[80];
      char acPtrOptCur[80];
      const char *pcOptID = NULL;
      const char *pcOptCat = NULL;

      (void)snprintf(acPtrOptId, sizeof(acPtrOptId), "/result/configOptions/%u/id", u32Opt);
      pcOptID = dm_json_str(pstRoot, acPtrOptId, NULL);
      if ((NULL == pcOptID) || ('\0' == pcOptID[0]))
        break;
      (void)snprintf(acPtrOptCat, sizeof(acPtrOptCat), "/result/configOptions/%u/category", u32Opt);
      pcOptCat = dm_json_str(pstRoot, acPtrOptCat, "");
      if ((0 != strcmp(pcOptID, "model")) && (0 != strcmp(pcOptCat, "model")))
        continue;

      if ((NULL == pcCur) || ('\0' == pcCur[0]))
      {
        (void)snprintf(acPtrOptCur, sizeof(acPtrOptCur), "/result/configOptions/%u/currentValue",
                       u32Opt);
        pcCur = dm_json_str(pstRoot, acPtrOptCur, "");
      }
      {
        bf_acp_model_collect_st stMc = {pcVendor, pastBuf, &u32Cnt};
        bf_acp__walk_config_opts(pstRoot, u32Opt, BF_CAT_RUNTIME_MODELS_MAX,
                                 bf_acp__visit_model_opt, &stMc);
      }
      break;
    }
  }

  if (u32Cnt > 0u)
  {
    (void)catalog_runtime_models_set(pcVendor, pcCur, pastBuf, u32Cnt);
  }
  dm_free_tag(pastBuf);
  return (u32Cnt > 0u) ? DM_TRUE : DM_FALSE;
}

int bf_acp__send_session_set_config_option(dm_io bf_acp_slot_st *pstSlot,
                                           dm_in const char *pcConfigID, dm_in const char *pcValue)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[128];
  uint64 u64ReqID = 0u;
  int iRc = DM_OK;

  if ((NULL == pstSlot) || ('\0' == pstSlot->acNativeSessID[0]) || (NULL == pcConfigID) ||
      ('\0' == pcConfigID[0]) || (NULL == pcValue) || ('\0' == pcValue[0]))
    return DM_OK;
  u64ReqID = g_stAcpMgr.u64NextRpcID++;
  (void)snprintf(
      acHead, sizeof(acHead),
      "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"session/set_config_option\",\"params\":{"
      "\"sessionId\":",
      (unsigned long long)u64ReqID);
  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstSlot->acNativeSessID);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"configId\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcConfigID);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"value\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcValue);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}}");
  if (DM_OK == iRc)
    iRc = bf_acp__send_line(pstSlot, pcBuf, uLen);
  if (NULL != pcBuf)
    dm_free_tag(pcBuf);
  return iRc;
}

int bf_acp__send_session_set_mode(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcModeID)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[128];
  uint64 u64ReqID = 0u;
  int iRc = DM_OK;

  if ((NULL == pstSlot) || ('\0' == pstSlot->acNativeSessID[0]) || (NULL == pcModeID) ||
      ('\0' == pcModeID[0]))
    return DM_OK;
  u64ReqID = g_stAcpMgr.u64NextRpcID++;
  (void)snprintf(
      acHead, sizeof(acHead),
      "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"session/set_mode\",\"params\":{\"sessionId\":",
      (unsigned long long)u64ReqID);
  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstSlot->acNativeSessID);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"modeId\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcModeID);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}}");
  if (DM_OK == iRc)
    iRc = bf_acp__send_line(pstSlot, pcBuf, uLen);
  if (NULL != pcBuf)
    dm_free_tag(pcBuf);
  return iRc;
}

void bf_acp__handle_agent_request(dm_io bf_acp_slot_st *pstSlot, dm_in const dm_json_val_t *pstRoot,
                                  dm_in int64 i64ReqID, dm_in const char *pcStrID,
                                  dm_in const char *pcMethod)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  int iRc = DM_OK;

  if ((NULL == pstSlot) || (NULL == pstRoot) || (NULL == pcMethod))
    return;

  if (0 == strcmp(pcMethod, "session/request_permission"))
  {
    bf_acp__handle_perm_request(pstSlot, pstRoot, i64ReqID, pcStrID);
    return;
  }
  if (DM_TRUE == bf_acp__codex_is_approval_method(pcMethod))
  {
    bf_acp__handle_codex_approval_req(pstSlot, pstRoot, i64ReqID, pcStrID, pcMethod);
    return;
  }

  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"jsonrpc\":\"2.0\",\"id\":");
  if (DM_OK == iRc)
  {
    if (i64ReqID >= 0)
    {
      char acNum[32];
      (void)snprintf(acNum, sizeof(acNum), "%lld", (long long)i64ReqID);
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acNum);
    }
    else
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, (NULL != pcStrID) ? pcStrID : "");
    }
  }

  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(
        &pcBuf, &uLen, &uCap, ",\"error\":{\"code\":-32601,\"message\":\"method not supported\"}}");
  }

  if ((DM_OK == iRc) && (NULL != pcBuf) && (uLen > 0u))
  {
    (void)bf_acp__send_line(pstSlot, pcBuf, uLen);
  }
  if (NULL != pcBuf)
    dm_free_tag(pcBuf);
}

static bool_t bf_acp__model_has_tier_suffix(dm_in const char *pcModel)
{
  return ((DM_TRUE == bf_acp__ascii_ends_with_ci(pcModel, "-minimal")) ||
          (DM_TRUE == bf_acp__ascii_ends_with_ci(pcModel, "-low")) ||
          (DM_TRUE == bf_acp__ascii_ends_with_ci(pcModel, "-medium")) ||
          (DM_TRUE == bf_acp__ascii_ends_with_ci(pcModel, "-high")) ||
          (DM_TRUE == bf_acp__ascii_ends_with_ci(pcModel, "-xhigh")) ||
          (DM_TRUE == bf_acp__ascii_ends_with_ci(pcModel, "-max")))
             ? DM_TRUE
             : DM_FALSE;
}

static const char *bf_acp__pick_thought_level(dm_in const bf_cat_runtime_thoughts_st *pstTh,
                                              dm_in const char *pcWanted)
{
  uint32 u32I = 0u;
  const char *pcCurHit = NULL;

  if ((NULL == pstTh) || (0u == pstTh->u32Count))
    return pcWanted;
  for (u32I = 0u; u32I < pstTh->u32Count; u32I++)
  {
    if (0 == strcmp(pstTh->aacLevels[u32I], pcWanted))
      return pcWanted;
    if (('\0' != pstTh->acCurrent[0]) && (0 == strcmp(pstTh->aacLevels[u32I], pstTh->acCurrent)))
      pcCurHit = pstTh->acCurrent;
  }
  return (NULL != pcCurHit) ? pcCurHit : pstTh->aacLevels[0];
}

void bf_acp__apply_slot_config(dm_io bf_acp_slot_st *pstSlot, dm_in const dm_json_val_t *pstRoot)
{
  const char *pcCurModel = NULL;
  const char *pcMappedMode = NULL;

  if ((NULL == pstSlot) || (NULL == pstRoot))
    return;
  /* BF-529: Codex 已通过 thread/start 透传 model/approvalPolicy/sandbox，禁发 ACP
   * set_model/set_mode */
  if (DM_TRUE == bf_acp__is_codex_vendor(pstSlot->acVendor))
    return;
  bf_acp__parse_config_options_meta(pstRoot, pstSlot, pstSlot->acVendor);

  pcCurModel = dm_json_str(pstRoot, "/result/models/currentModelId", "");
  if (('\0' == pstSlot->acModel[0]) && ('\0' != pcCurModel[0]))
  {
    bf_acp__copy_str(pstSlot->acModel, sizeof(pstSlot->acModel), pcCurModel);
  }

  if (DM_TRUE == pstSlot->stCaps.bCapConfigOptions)
  {
    if ('\0' != pstSlot->acModel[0])
    {
      if (DM_TRUE == pstSlot->bHasModelConfigOpt)
      {
        (void)bf_acp__send_session_set_config_option(pstSlot, pstSlot->acConfigModelOptID,
                                                     pstSlot->acModel);
      }
      else
      {
        (void)bf_acp__send_session_set_model(pstSlot, pstSlot->acModel);
      }
    }
    if ((DM_TRUE == pstSlot->bHasThoughtConfigOpt) && ('\0' != pstSlot->acEffort[0]))
    {
      bf_cat_runtime_thoughts_st stTh;
      const char *pcEff = pstSlot->acEffort;
      memset(&stTh, 0, sizeof(stTh));
      if (DM_TRUE == catalog_runtime_thoughts_get(pstSlot->acVendor, &stTh))
        pcEff = bf_acp__pick_thought_level(&stTh, pstSlot->acEffort);
      (void)bf_acp__send_session_set_config_option(pstSlot, pstSlot->acConfigThoughtOptID, pcEff);
    }
  }
  else if ('\0' != pstSlot->acModel[0])
  {
    if (('\0' != pstSlot->acEffort[0]) && (0 != strcmp(pstSlot->acEffort, "default")) &&
        (DM_FALSE == bf_acp__model_has_tier_suffix(pstSlot->acModel)))
    {
      char acWithTier[168];
      (void)snprintf(acWithTier, sizeof(acWithTier), "%s-%s", pstSlot->acModel, pstSlot->acEffort);
      (void)bf_acp__send_session_set_model(pstSlot, acWithTier);
    }
    else
    {
      (void)bf_acp__send_session_set_model(pstSlot, pstSlot->acModel);
    }
  }

  /* Process-level skip-permissions mode (e.g. AGY turbo) must not send set_mode */
  {
    const bf_vendor_harness_caps_st *pstHC = bf_vendor_harness_caps_by_id(pstSlot->acVendor);
    const bf_acp_adapter_vtbl_st *pstAdp = bf_acp_adapter_get(pstSlot->acVendor);
    bool_t bSkipMode =
        ((NULL != pstHC) && (NULL != pstAdp) && (NULL != pstAdp->pfShouldSkipSessionSetMode))
            ? pstAdp->pfShouldSkipSessionSetMode(pstHC, pstSlot->acPermMode)
            : DM_FALSE;
    if (DM_FALSE == bSkipMode)
    {
      pcMappedMode = bf_acp__map_perm_mode_to_acp(pstSlot->acVendor, pstSlot->acPermMode);
      if ('\0' != pcMappedMode[0])
      {
        if (DM_TRUE == pstSlot->bHasModeConfigOpt)
        {
          (void)bf_acp__send_session_set_config_option(pstSlot, pstSlot->acConfigModeOptID,
                                                       pcMappedMode);
        }
        else
        {
          (void)bf_acp__send_session_set_mode(pstSlot, pcMappedMode);
        }
      }
    }
  }
}

int bf_acp__send_session_set_model(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcModelID)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[128];
  uint64 u64ReqID = 0u;
  int iRc = DM_OK;

  if ((NULL == pstSlot) || ('\0' == pstSlot->acNativeSessID[0]) || (NULL == pcModelID) ||
      ('\0' == pcModelID[0]))
    return DM_OK;
  u64ReqID = g_stAcpMgr.u64NextRpcID++;
  (void)snprintf(acHead, sizeof(acHead),
                 "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"session/"
                 "set_model\",\"params\":{\"sessionId\":",
                 (unsigned long long)u64ReqID);
  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstSlot->acNativeSessID);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"modelId\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcModelID);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}}");
  if (DM_OK == iRc)
    iRc = bf_acp__send_line(pstSlot, pcBuf, uLen);
  if (NULL != pcBuf)
    dm_free_tag(pcBuf);
  return iRc;
}

static void bf_acp__mprobe_free_rx(dm_io bf_acp_mprobe_st *pstP)
{
  if (NULL != pstP->pcRxBuf)
  {
    dm_free_tag(pstP->pcRxBuf);
    pstP->pcRxBuf = NULL;
  }
  pstP->uRxLen = 0u;
  pstP->uRxCap = 0u;
}

static void bf_acp__mprobe_stop(dm_io bf_acp_mprobe_st *pstP)
{
  pstP->bDone = DM_TRUE;
  if (BF_PROC_H_INVALID != pstP->hProc)
  {
    bf_proc_h h = pstP->hProc;
    pstP->hProc = BF_PROC_H_INVALID;
    (void)proc_kill(h);
  }
}

static void bf_acp__mprobe_handle_line(dm_io bf_acp_mprobe_st *pstP, dm_in const char *pcLine,
                                       dm_in size_t uLen)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcLine, uLen, BF_ACP_MPROBE_RX_MAX, &iErr);
  const dm_json_val_t *pstRoot = NULL;
  uint64 u64ID = 0u;

  if (NULL == pstDoc)
    return;
  pstRoot = dm_json_doc_root(pstDoc);
  u64ID = dm_json_u64(pstRoot, "/id", 0u);

  if ((1u == u64ID) && (DM_FALSE == pstP->bSentSessNew) && (BF_PROC_H_INVALID != pstP->hProc))
  {
    pstP->bSentSessNew = DM_TRUE;
    if (DM_TRUE == bf_acp__is_codex_vendor(pstP->acVendor))
    {
      static const char kCodexNext[] =
          "{\"jsonrpc\":\"2.0\",\"method\":\"initialized\"}\n"
          "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"model/list\",\"params\":{}}\n";
      (void)proc_write(pstP->hProc, kCodexNext, (uint32)(sizeof(kCodexNext) - 1u));
    }
    else
    {
      char acCwd[512];
      size_t uCwdLen = sizeof(acCwd);
      char *pcReq = NULL;
      size_t uReqLen = 0u;
      size_t uReqCap = 0u;
      int iReqRc = DM_OK;

      memset(acCwd, 0, sizeof(acCwd));
      if ((0 != dm_cwd(acCwd, &uCwdLen)) || ('\0' == acCwd[0]))
      {
        uCwdLen = sizeof(acCwd);
        if ((0 != dm_os_tmpdir(acCwd, &uCwdLen)) || ('\0' == acCwd[0]))
        {
          bf_acp__copy_str(acCwd, sizeof(acCwd), ".");
        }
      }
      iReqRc = bf_acp__sb_append_cstr(
          &pcReq, &uReqLen, &uReqCap,
          "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"session/new\",\"params\":{\"cwd\":");
      if (DM_OK == iReqRc)
        iReqRc = bf_acp__sb_append_json_str(&pcReq, &uReqLen, &uReqCap, acCwd);
      if (DM_OK == iReqRc)
        iReqRc = bf_acp__sb_append_cstr(&pcReq, &uReqLen, &uReqCap, ",\"mcpServers\":[]}}\n");
      if ((DM_OK == iReqRc) && (NULL != pcReq) && (uReqLen > 0u))
      {
        (void)proc_write(pstP->hProc, pcReq, (uint32)uReqLen);
      }
      if (NULL != pcReq)
        dm_free_tag(pcReq);
    }
  }
  else if (2u == u64ID)
  {
    bool_t bCodex = bf_acp__is_codex_vendor(pstP->acVendor);
    uint64 u64CurGen = catalog_refresh_current_gen(pstP->acVendor);
    bool_t bOk = DM_FALSE;
    if ((0u != pstP->u64SnapGen) && (pstP->u64SnapGen != u64CurGen))
    {
      pstP->bReported = DM_TRUE;
      bf_acp__mprobe_stop(pstP);
      dm_json_doc_free(pstDoc);
      return;
    }
    bOk = (DM_TRUE == bCodex) ? bf_acp__codex_ingest_model_list(pstRoot)
                              : bf_acp__ingest_session_models(pstP->acVendor, pstRoot);
    uint64 u64Now = (uint64)bf_now_mono_ms();
    int64 i64Elapsed =
        (u64Now >= pstP->u64StartMonoMs) ? (int64)(u64Now - pstP->u64StartMonoMs) : 0;
    char acDef[128] = "";
    uint32 u32Cnt = 0u;
    (void)catalog_runtime_models_get(pstP->acVendor, acDef, sizeof(acDef), NULL, 0u, &u32Cnt);
    if ((DM_TRUE == bOk) && (u32Cnt > 0u))
    {
      bf_cluster_status_st stCl;
      char acEv[256];
      int iN = 0;
      memset(&stCl, 0, sizeof(stCl));
      (void)bf_cluster_status_get(&stCl);
      BF_DFX_INFO(
          (&(bf_dfx_ctx_st){.pcOp = "CATALOG_PROBE_OK", .i32Rc = DM_OK, .i64Ms = i64Elapsed}),
          "vendor=%s source=%s model_count=%u default_model=%s truncated=%u", pstP->acVendor,
          (DM_TRUE == bCodex) ? "codex_model_list" : "acp_session_new", (unsigned)u32Cnt, acDef,
          (unsigned)(u32Cnt >= BF_CAT_RUNTIME_MODELS_MAX));
      iN = snprintf(acEv, sizeof(acEv),
                    "{\"event\":\"catalog_models_updated\",\"vendor\":\"%s\",\"device_id\":\"%s\","
                    "\"model_count\":%u}",
                    pstP->acVendor, stCl.acLocalDeviceID, (unsigned)u32Cnt);
      if ((iN > 0) && ((size_t)iN < sizeof(acEv)))
        (void)push_emit((uint16)BF_TOPIC_ACCT, "catalog.models_updated", acEv, (uint32)iN);
    }
    else
    {
      BF_DFX_WARN_RL(&g_stCatProbeEmptyRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 1u,
                     (&(bf_dfx_ctx_st){.pcOp = "CATALOG_PROBE_EMPTY",
                                       .i32Rc = DM_NOT_FOUND,
                                       .i64Ms = i64Elapsed}),
                     "vendor=%s exit_code=0 rx_bytes=%llu reason=empty_models", pstP->acVendor,
                     (unsigned long long)pstP->uTotalRxBytes);
    }
    pstP->bReported = DM_TRUE;
    bf_acp__mprobe_stop(pstP);
  }
  dm_json_doc_free(pstDoc);
}

static void bf_acp__mprobe_on_out(dm_in const uint8 *pu8Data, dm_in uint32 u32Len,
                                  dm_io void *pvUser)
{
  bf_acp_mprobe_st *pstP = (bf_acp_mprobe_st *)pvUser;
  uint32 u32Gen = 0u;

  if ((NULL == pstP) || (DM_TRUE != pstP->bUsed) || (DM_TRUE == pstP->bDone) ||
      (DM_TRUE != g_stAcpMgr.bInited) || (NULL == pu8Data) || (0u == u32Len))
  {
    return;
  }
  u32Gen = pstP->u32Gen;
  pstP->uTotalRxBytes += (size_t)u32Len;
  if ((pstP->uRxLen + (size_t)u32Len) > BF_ACP_MPROBE_RX_MAX)
  {
    pstP->uRxLen = 0u;
    return;
  }
  if (DM_OK != bf_acp__sb_append(&pstP->pcRxBuf, &pstP->uRxLen, &pstP->uRxCap,
                                 (const char *)pu8Data, (size_t)u32Len))
  {
    return;
  }

  while ((DM_TRUE == g_stAcpMgr.bInited) && (DM_TRUE == pstP->bUsed) && (pstP->u32Gen == u32Gen) &&
         (DM_FALSE == pstP->bDone) && (NULL != pstP->pcRxBuf) && (pstP->uRxLen > 0u))
  {
    const char *pcNl = (const char *)memchr(pstP->pcRxBuf, '\n', pstP->uRxLen);
    size_t uRawLen = 0u;
    size_t uConsume = 0u;
    size_t uLineLen = 0u;
    char *pcCopy = NULL;

    if (NULL == pcNl)
      break;
    uRawLen = (size_t)(pcNl - pstP->pcRxBuf);
    uConsume = uRawLen + 1u;
    uLineLen = uRawLen;
    while ((uLineLen > 0u) && ('\r' == pstP->pcRxBuf[uLineLen - 1u]))
      uLineLen--;
    if (uLineLen > 0u)
    {
      pcCopy = (char *)dm_malloc_tag(uLineLen + 1u, DM_MEM_TAG_SCENARIO);
      if (NULL != pcCopy)
      {
        memcpy(pcCopy, pstP->pcRxBuf, uLineLen);
        pcCopy[uLineLen] = '\0';
      }
    }
    if (uConsume >= pstP->uRxLen)
    {
      pstP->uRxLen = 0u;
      pstP->pcRxBuf[0] = '\0';
    }
    else
    {
      size_t uRem = pstP->uRxLen - uConsume;
      memmove(pstP->pcRxBuf, pstP->pcRxBuf + uConsume, uRem);
      pstP->uRxLen = uRem;
      pstP->pcRxBuf[uRem] = '\0';
    }
    if (NULL != pcCopy)
    {
      bf_acp__mprobe_handle_line(pstP, pcCopy, uLineLen);
      dm_free_tag(pcCopy);
    }
  }
}

static void bf_acp__mprobe_on_exit(dm_in int iExitCode, dm_in int iSig, dm_io void *pvUser)
{
  bf_acp_mprobe_st *pstP = (bf_acp_mprobe_st *)pvUser;
  if ((NULL == pstP) || (DM_TRUE != pstP->bUsed))
    return;
  if (DM_FALSE == pstP->bReported)
  {
    uint64 u64Now = (uint64)bf_now_mono_ms();
    int64 i64Elapsed =
        (u64Now >= pstP->u64StartMonoMs) ? (int64)(u64Now - pstP->u64StartMonoMs) : 0;
    BF_DFX_WARN_RL(&g_stCatProbeEmptyRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 1u,
                   (&(bf_dfx_ctx_st){.pcOp = "CATALOG_PROBE_EMPTY",
                                     .i32Rc = (0 == iExitCode) ? DM_NOT_FOUND : iExitCode,
                                     .i64Ms = i64Elapsed}),
                   "vendor=%s exit_code=%d rx_bytes=%llu reason=%s", pstP->acVendor, iExitCode,
                   (unsigned long long)pstP->uTotalRxBytes,
                   (0 == iSig) ? "exit_before_models" : "signal_or_timeout");
  }
  catalog_refresh_mark_done(pstP->acVendor, pstP->u64SnapGen);
  pstP->hProc = BF_PROC_H_INVALID;
  pstP->bDone = DM_TRUE;
  bf_acp__mprobe_free_rx(pstP);
  pstP->u32Gen++;
  pstP->bUsed = DM_FALSE;
}

bool_t bf_acp__is_excluded_gemini_api(dm_in const char *pcBinOrPath)
{
  const char *pcSlash1 = NULL;
  const char *pcSlash2 = NULL;
  const char *pcBase = NULL;
  char acNorm[128];
  size_t uLen = 0u;
  size_t uI = 0u;

  if ((NULL == pcBinOrPath) || ('\0' == pcBinOrPath[0]))
    return DM_FALSE;
  pcSlash1 = strrchr(pcBinOrPath, '/');
  pcSlash2 = strrchr(pcBinOrPath, '\\');
  pcBase = pcSlash1;
  if ((NULL != pcSlash2) && ((NULL == pcBase) || (pcSlash2 > pcBase)))
    pcBase = pcSlash2;
  pcBase = (NULL != pcBase) ? (pcBase + 1) : pcBinOrPath;
  uLen = strlen(pcBase);
  if (uLen >= sizeof(acNorm))
    uLen = sizeof(acNorm) - 1u;
  for (uI = 0u; uI < uLen; uI++)
  {
    char cCh = pcBase[uI];
    if ((cCh >= 'A') && (cCh <= 'Z'))
      cCh = (char)(cCh + ('a' - 'A'));
    acNorm[uI] = cCh;
  }
  acNorm[uLen] = '\0';
  if ((uLen > 4u) &&
      ((0 == strcmp(acNorm + uLen - 4u, ".exe")) || (0 == strcmp(acNorm + uLen - 4u, ".cmd")) ||
       (0 == strcmp(acNorm + uLen - 4u, ".bat"))))
  {
    uLen -= 4u;
    acNorm[uLen] = '\0';
  }
  return (0 == strcmp(acNorm, "gemini-api")) ? DM_TRUE : DM_FALSE;
}

static bool_t bf_acp__is_acp_probe_vendor(dm_in const bf_cat_probe_item_st *pstItem)
{
  if ((NULL == pstItem) || (DM_TRUE != pstItem->bAvailable) ||
      (DM_TRUE == pstItem->bAuthRequired) || ('\0' == pstItem->acResolvedPath[0]))
    return DM_FALSE;
  /* 严格排除非 ACP 命令行（如 gemini-api，含完整路径与跨平台扩展名） */
  if ((DM_TRUE == bf_acp__is_excluded_gemini_api(pstItem->acBinName)) ||
      (DM_TRUE == bf_acp__is_excluded_gemini_api(pstItem->acResolvedPath)))
    return DM_FALSE;
  return (NULL != bf_vendor_harness_caps_by_id(pstItem->acVendorID)) ? DM_TRUE : DM_FALSE;
}

static bool_t bf_acp__mprobe_has_active_gen(dm_in const char *pcVendor, dm_in uint64 u64CurGen)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_ACP_MPROBE_MAX; u32I++)
  {
    bf_acp_mprobe_st *pstP = &g_astMProbes[u32I];
    if ((DM_TRUE == pstP->bUsed) && (0 == strcmp(pstP->acVendor, pcVendor)))
    {
      if ((0u == pstP->u64SnapGen) || (pstP->u64SnapGen == u64CurGen))
      {
        return DM_TRUE;
      }
      bf_acp__mprobe_stop(pstP);
      bf_acp__mprobe_free_rx(pstP);
    }
  }
  return DM_FALSE;
}

void bf_acp_probe_vendor_models_force(dm_in bool_t bForce, dm_in const char *pcVendorOpt,
                                      dm_io void *pvUser)
{
  bf_cat_probe_item_st astItems[8];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  bool_t bOverrideOnly = catalog_cli_override_only_mode();
  bool_t bHasFilter = ((NULL != pcVendorOpt) && ('\0' != pcVendorOpt[0])) ? DM_TRUE : DM_FALSE;
  static const char kInit[] = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{"
                              "\"protocolVersion\":1,\"clientCapabilities\":{}}}\n";
  static const char kCodexInit[] =
      "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{"
      "\"clientInfo\":{\"name\":\"botflow\",\"version\":\"3.1.0\"},"
      "\"capabilities\":{\"experimentalApi\":true}}}\n";

  (void)pvUser;
  if (DM_TRUE != g_stAcpMgr.bInited)
  {
    catalog_refresh_mark_done(pcVendorOpt, 0u);
    return;
  }
  /* BF-686: 严禁在探测前清空既有可用缓存，由单飞 + u64SnapGen 栅栏 + 成功原子替换保护 */
  u32Cnt = catalog_probe_results_get(astItems, 8u);

  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    const bf_cat_probe_item_st *pstIt = &astItems[u32I];
    const bf_cat_vendor_st *pstV = NULL;
    bf_acp_mprobe_st *pstP = NULL;
    bf_proc_spawn_opt_st stOpt;
    bf_acp_spawn_cmd_st stSpawnCmd;
    uint64 u64CurGen = 0u;
    uint32 u32S = 0u;

    if ((DM_TRUE == bHasFilter) && (0 != strcmp(pstIt->acVendorID, pcVendorOpt)))
      continue;
    u64CurGen = catalog_refresh_current_gen(pstIt->acVendorID);
    if (DM_TRUE != bf_acp__is_acp_probe_vendor(pstIt))
    {
      catalog_refresh_mark_done(pstIt->acVendorID, u64CurGen);
      continue;
    }
    if ((DM_TRUE == bOverrideOnly) && ('\0' == pstIt->acCustomPath[0]))
    {
      catalog_refresh_mark_done(pstIt->acVendorID, u64CurGen);
      continue;
    }
    if ((DM_FALSE == bForce) &&
        (DM_TRUE == catalog_runtime_models_get(pstIt->acVendorID, NULL, 0u, NULL, 0u, NULL)) &&
        (DM_FALSE == catalog_runtime_vendor_is_stale(pstIt->acVendorID)))
    {
      catalog_refresh_mark_done(pstIt->acVendorID, u64CurGen);
      continue;
    }
    if (DM_TRUE == bf_acp__mprobe_has_active_gen(pstIt->acVendorID, u64CurGen))
      continue;
    if (DM_OK != catalog_vendor_find(pstIt->acVendorID, &pstV))
    {
      catalog_refresh_mark_done(pstIt->acVendorID, u64CurGen);
      continue;
    }

    for (u32S = 0u; u32S < BF_ACP_MPROBE_MAX; u32S++)
    {
      if (DM_FALSE == g_astMProbes[u32S].bUsed)
      {
        pstP = &g_astMProbes[u32S];
        break;
      }
    }
    if (NULL == pstP)
    {
      catalog_refresh_mark_done(pstIt->acVendorID, u64CurGen);
      break;
    }

    memset(pstP, 0, sizeof(*pstP));
    pstP->bUsed = DM_TRUE;
    pstP->u32Gen = g_u32MProbeGen++;
    pstP->u64SnapGen = u64CurGen;
    pstP->u64StartMonoMs = (uint64)bf_now_mono_ms();
    pstP->hProc = BF_PROC_H_INVALID;
    bf_acp__copy_str(pstP->acVendor, sizeof(pstP->acVendor), pstIt->acVendorID);

    bf_acp__prepare_spawn_cmd(pstIt->acResolvedPath, pstV->apcArgs, pstV->u32ArgCount, &stSpawnCmd);

    static const char *const s_apcProbeEnv[] = {
        "BROWSER=/usr/bin/true", "NO_BROWSER=1", "CI=1", "AGY_CLI_DISABLE_AUTO_UPDATE=true", NULL,
    };

    memset(&stOpt, 0, sizeof(stOpt));
    stOpt.pcLabel = "acp-model-probe";
    stOpt.pcProgram = stSpawnCmd.pcProgram;
    stOpt.ppcArgs = (stSpawnCmd.u32ArgCount > 0u) ? stSpawnCmd.apcArgs : NULL;
    stOpt.ppcEnvAdd = s_apcProbeEnv;
    stOpt.pcCwd = ".";
    stOpt.u8Kind = (uint8)BF_PROC_ONESHOT;
    stOpt.bPty = DM_FALSE;
    stOpt.u32MaxSec = 15u;
    stOpt.bExitWatchdog = DM_TRUE;
    stOpt.pfOut = bf_acp__mprobe_on_out;
    stOpt.pfExit = bf_acp__mprobe_on_exit;
    stOpt.pvUser = pstP;

    if (DM_OK != proc_spawn_managed(&stOpt, &pstP->hProc))
    {
      pstP->bUsed = DM_FALSE;
      catalog_refresh_mark_done(pstIt->acVendorID, u64CurGen);
      continue;
    }
    if (DM_TRUE == bf_acp__is_codex_vendor(pstP->acVendor))
    {
      if (DM_OK != proc_write(pstP->hProc, kCodexInit, (uint32)(sizeof(kCodexInit) - 1u)))
      {
        bf_acp__mprobe_stop(pstP);
        catalog_refresh_mark_done(pstIt->acVendorID, u64CurGen);
      }
    }
    else if (DM_OK != proc_write(pstP->hProc, kInit, (uint32)(sizeof(kInit) - 1u)))
    {
      bf_acp__mprobe_stop(pstP);
      catalog_refresh_mark_done(pstIt->acVendorID, u64CurGen);
    }
  }
  if (0u == u32Cnt)
  {
    catalog_refresh_mark_done(pcVendorOpt, 0u);
  }
  if ((DM_FALSE == bHasFilter) && (DM_FALSE == bOverrideOnly))
    (void)usage_quota_prewarm_available();
}

void bf_acp_probe_vendor_models_on_catalog_ready(dm_in int iRc, dm_io void *pvUser)
{
  if (DM_OK == iRc)
    bf_acp_probe_vendor_models_force(DM_FALSE, NULL, pvUser);
}

void bf_acp__model_probes_fini(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_ACP_MPROBE_MAX; u32I++)
  {
    bf_acp_mprobe_st *pstP = &g_astMProbes[u32I];
    if (DM_TRUE != pstP->bUsed)
      continue;
    bf_acp__mprobe_stop(pstP);
    bf_acp__mprobe_free_rx(pstP);
    pstP->u32Gen++;
    pstP->bUsed = DM_FALSE;
  }
}
