/**
 ******************************************************************************
 * @file    bf_api_proxy_sse.c
 * @brief   BF-259 流式 SSE 双向转译器（Gemini SSE <-> Anthropic SSE + usage 提取）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.proxy.sse"

#include "bf_api_proxy_priv.h"

#include <stdio.h>
#include <string.h>

/* ==================== Streaming SSE Bidirectional Translator ==================== */

struct bf_proxy_bridge_sse
{
  bf_proxy_bridge_mode_et eMode;
  char acModel[128];
  bf_proxy_bridge_emit_fn pfEmit;
  void *pvUser;

  bf_jbuf_st stLineBuf;
  char acCurEvent[64];

  /* Anthropic-output state (used in ANTHROPIC_TO_GEMINI mode) */
  bool_t bMsgStarted;
  bool_t bMsgStopped;
  bool_t bTextBlockOpen;
  uint32 u32BlockIndex;
  uint32 u32ToolSeq;
  bool_t bSawToolUse;

  /* Gemini-output state (used in GEMINI_TO_ANTHROPIC mode) */
  bool_t bInToolUseBlock;
  char acCurToolName[128];
  bf_jbuf_st stToolArgsBuf;
  bool_t bGeminiFinished;

  /* Extracted usage metrics */
  bf_proxy_usage_ev_st stUsage;
};

static int sse__emit_buf(dm_io bf_proxy_bridge_sse_st *pstB, dm_in const bf_jbuf_st *pstBuf)
{
  if ((NULL == pstB->pfEmit) || (0u == pstBuf->uLen))
  {
    return DM_OK;
  }
  return pstB->pfEmit(pstBuf->pcBuf, pstBuf->uLen, pstB->pvUser);
}

static int sse__a2g_ensure_msg_start(dm_io bf_proxy_bridge_sse_st *pstB)
{
  bf_jbuf_st stOut;
  int iRc = DM_OK;

  if (DM_TRUE == pstB->bMsgStarted)
  {
    return DM_OK;
  }
  (void)bf_jbuf_init(&stOut, 0u, DM_MEM_TAG_SCENARIO);
  iRc = bf_jbuf_append_s(
      &stOut, "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{"
              "\"id\":\"msg_bfprx\",\"type\":\"message\",\"role\":\"assistant\",\"model\":");
  if (DM_OK == iRc)
  {
    iRc = bf__jbuf_append_json_n(&stOut, pstB->acModel, strlen(pstB->acModel));
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, ",\"content\":[],\"usage\":{\"input_tokens\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_i64(&stOut, pstB->stUsage.i64InputTokens);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, ",\"output_tokens\":0}}}\n\n");
  }
  if (DM_OK == iRc)
  {
    iRc = sse__emit_buf(pstB, &stOut);
  }
  bf_jbuf_fini(&stOut);
  if (DM_OK == iRc)
  {
    pstB->bMsgStarted = DM_TRUE;
  }
  return iRc;
}

static int sse__a2g_close_text_block(dm_io bf_proxy_bridge_sse_st *pstB)
{
  bf_jbuf_st stOut;
  int iRc = DM_OK;

  if (DM_FALSE == pstB->bTextBlockOpen)
  {
    return DM_OK;
  }
  (void)bf_jbuf_init(&stOut, 0u, DM_MEM_TAG_SCENARIO);
  iRc = bf_jbuf_append_s(
      &stOut, "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":");
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_i64(&stOut, (int64)pstB->u32BlockIndex);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, "}\n\n");
  }
  if (DM_OK == iRc)
  {
    iRc = sse__emit_buf(pstB, &stOut);
  }
  bf_jbuf_fini(&stOut);
  if (DM_OK == iRc)
  {
    pstB->bTextBlockOpen = DM_FALSE;
    pstB->u32BlockIndex++;
  }
  return iRc;
}

static int sse__a2g_emit_stop(dm_io bf_proxy_bridge_sse_st *pstB, dm_in const char *pcFinishReason)
{
  bf_jbuf_st stOut;
  const char *pcStopReason = "end_turn";
  int iRc = DM_OK;

  if (DM_TRUE == pstB->bMsgStopped)
  {
    return DM_OK;
  }
  iRc = sse__a2g_ensure_msg_start(pstB);
  if (DM_OK == iRc)
  {
    iRc = sse__a2g_close_text_block(pstB);
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }

  if (DM_TRUE == pstB->bSawToolUse)
  {
    pcStopReason = "tool_use";
  }
  else if ((NULL != pcFinishReason) && (0 == strcmp(pcFinishReason, "MAX_TOKENS")))
  {
    pcStopReason = "max_tokens";
  }

  (void)bf_jbuf_init(&stOut, 0u, DM_MEM_TAG_SCENARIO);
  iRc = bf_jbuf_append_s(
      &stOut,
      "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":");
  if (DM_OK == iRc)
  {
    iRc = bf__jbuf_append_json_n(&stOut, pcStopReason, strlen(pcStopReason));
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, "},\"usage\":{\"input_tokens\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_i64(&stOut, pstB->stUsage.i64InputTokens);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, ",\"output_tokens\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_i64(&stOut, pstB->stUsage.i64OutputTokens);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, ",\"cache_read_input_tokens\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_i64(&stOut, pstB->stUsage.i64CacheReadTokens);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut,
                           "}}\n\nevent: message_stop\ndata: {\"type\":\"message_stop\"}\n\n");
  }
  if (DM_OK == iRc)
  {
    iRc = sse__emit_buf(pstB, &stOut);
  }
  bf_jbuf_fini(&stOut);
  if (DM_OK == iRc)
  {
    pstB->bMsgStopped = DM_TRUE;
  }
  return iRc;
}

static void sse__a2g_extract_usage(dm_io bf_proxy_bridge_sse_st *pstB,
                                   dm_in const dm_json_val_t *pstRoot)
{
  int64 i64In = dm_json_int(pstRoot, "/usageMetadata/promptTokenCount", -1);
  int64 i64Out = dm_json_int(pstRoot, "/usageMetadata/candidatesTokenCount", -1);
  int64 i64Cache = dm_json_int(pstRoot, "/usageMetadata/cachedContentTokenCount", -1);
  int64 i64Think = dm_json_int(pstRoot, "/usageMetadata/thoughtsTokenCount", -1);

  if (i64In >= 0)
  {
    pstB->stUsage.i64InputTokens = i64In;
  }
  if (i64Out >= 0)
  {
    pstB->stUsage.i64OutputTokens = i64Out;
  }
  if (i64Cache >= 0)
  {
    pstB->stUsage.i64CacheReadTokens = i64Cache;
  }
  if (i64Think >= 0)
  {
    pstB->stUsage.i64ReasoningTokens = i64Think;
  }
}

static int sse__a2g_emit_text_part(dm_io bf_proxy_bridge_sse_st *pstB, dm_in const char *pcTxt)
{
  bf_jbuf_st stOut;
  int iRc = DM_OK;

  (void)bf_jbuf_init(&stOut, 0u, DM_MEM_TAG_SCENARIO);
  if (DM_FALSE == pstB->bTextBlockOpen)
  {
    iRc = bf_jbuf_append_s(
        &stOut, "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":");
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_i64(&stOut, (int64)pstB->u32BlockIndex);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(&stOut, ",\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n");
    }
    pstB->bTextBlockOpen = DM_TRUE;
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(
        &stOut, "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_i64(&stOut, (int64)pstB->u32BlockIndex);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, ",\"delta\":{\"type\":\"text_delta\",\"text\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf__jbuf_append_json_n(&stOut, pcTxt, strlen(pcTxt));
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, "}}\n\n");
  }
  if (DM_OK == iRc)
  {
    iRc = sse__emit_buf(pstB, &stOut);
  }
  bf_jbuf_fini(&stOut);
  return iRc;
}

static int sse__a2g_emit_fc_part(dm_io bf_proxy_bridge_sse_st *pstB, dm_in const char *pcFcName,
                                 dm_in bf_proxy_json_slice_st stPartSlice)
{
  bf_jbuf_st stOut;
  char acTid[32];
  bf_proxy_json_slice_st stFcSlice;
  bf_proxy_json_slice_st stArgsSlice;
  const char *pcArgs = "{}";
  size_t uArgsLen = 2u;
  int iRc = sse__a2g_close_text_block(pstB);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  if ((DM_TRUE == bf__jscan_obj_get(stPartSlice, "functionCall", &stFcSlice)) &&
      (DM_TRUE == bf__jscan_obj_get(stFcSlice, "args", &stArgsSlice)))
  {
    pcArgs = stArgsSlice.pcStart;
    uArgsLen = stArgsSlice.uLen;
  }
  pstB->u32ToolSeq++;
  (void)snprintf(acTid, sizeof(acTid), "toolu_bf_%u", pstB->u32ToolSeq);
  pstB->bSawToolUse = DM_TRUE;

  (void)bf_jbuf_init(&stOut, 0u, DM_MEM_TAG_SCENARIO);
  iRc = bf_jbuf_append_s(
      &stOut, "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":");
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_i64(&stOut, (int64)pstB->u32BlockIndex);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, ",\"content_block\":{\"type\":\"tool_use\",\"id\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf__jbuf_append_json_n(&stOut, acTid, strlen(acTid));
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, ",\"name\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf__jbuf_append_json_n(&stOut, pcFcName, strlen(pcFcName));
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, ",\"input\":{}}}\n\nevent: content_block_delta\ndata: "
                                   "{\"type\":\"content_block_delta\",\"index\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_i64(&stOut, (int64)pstB->u32BlockIndex);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, ",\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf__jbuf_append_json_n(&stOut, pcArgs, uArgsLen);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(
        &stOut,
        "}}\n\nevent: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_i64(&stOut, (int64)pstB->u32BlockIndex);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, "}\n\n");
  }
  if (DM_OK == iRc)
  {
    iRc = sse__emit_buf(pstB, &stOut);
  }
  bf_jbuf_fini(&stOut);
  pstB->u32BlockIndex++;
  return iRc;
}

static int sse__a2g_handle_data(dm_io bf_proxy_bridge_sse_st *pstB, dm_in const char *pcData,
                                dm_in size_t uLen)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  bf_proxy_json_slice_st stRootSlice;
  bf_proxy_json_slice_st stCandsSlice;
  bf_proxy_json_slice_st stCand0Slice;
  bf_proxy_json_slice_st stContentSlice;
  bf_proxy_json_slice_st stPartsSlice = {0};
  bool_t bHasParts = DM_FALSE;
  const char *pcFinish = NULL;
  uint32 u32P = 0u;
  int iRc = DM_OK;

  if ((0u == uLen) || ((6u == uLen) && (0 == memcmp(pcData, "[DONE]", 6u))))
  {
    return DM_OK;
  }
  pstDoc = dm_json_read(pcData, uLen, BF_PROXY_MAX_SSE_LINE_BYTES, NULL);
  if (NULL == pstDoc)
  {
    return DM_OK;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  sse__a2g_extract_usage(pstB, pstRoot);
  iRc = sse__a2g_ensure_msg_start(pstB);

  stRootSlice.pcStart = pcData;
  stRootSlice.uLen = uLen;
  if ((DM_OK == iRc) && (DM_TRUE == bf__jscan_obj_get(stRootSlice, "candidates", &stCandsSlice)) &&
      (DM_TRUE == bf__jscan_arr_get(stCandsSlice, 0u, &stCand0Slice)) &&
      (DM_TRUE == bf__jscan_obj_get(stCand0Slice, "content", &stContentSlice)))
  {
    bHasParts = bf__jscan_obj_get(stContentSlice, "parts", &stPartsSlice);
  }

  for (u32P = 0u; (DM_OK == iRc) && (DM_TRUE == bHasParts) && (u32P < 64u); u32P++)
  {
    char acPtr[96];
    const char *pcTxt = NULL;
    const char *pcFcName = NULL;
    bf_proxy_json_slice_st stPartSlice;

    if (DM_FALSE == bf__jscan_arr_get(stPartsSlice, u32P, &stPartSlice))
    {
      break;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "/candidates/0/content/parts/%u/text", u32P);
    pcTxt = dm_json_str(pstRoot, acPtr, NULL);
    (void)snprintf(acPtr, sizeof(acPtr), "/candidates/0/content/parts/%u/functionCall/name", u32P);
    pcFcName = dm_json_str(pstRoot, acPtr, NULL);

    if (NULL != pcTxt)
    {
      iRc = sse__a2g_emit_text_part(pstB, pcTxt);
    }
    else if (NULL != pcFcName)
    {
      iRc = sse__a2g_emit_fc_part(pstB, pcFcName, stPartSlice);
    }
  }

  pcFinish = dm_json_str(pstRoot, "/candidates/0/finishReason", NULL);
  if ((DM_OK == iRc) && (NULL != pcFinish) && ('\0' != pcFinish[0]))
  {
    iRc = sse__a2g_emit_stop(pstB, pcFinish);
  }

  dm_json_doc_free(pstDoc);
  return iRc;
}

/* ==================== Gemini-output (from Anthropic SSE) ==================== */

static int sse__g2a_emit_tool_block(dm_io bf_proxy_bridge_sse_st *pstB)
{
  bf_jbuf_st stOut;
  const char *pcArgs = "{}";
  size_t uArgsLen = 2u;
  int iRc = DM_OK;

  if (DM_FALSE == pstB->bInToolUseBlock)
  {
    return DM_OK;
  }
  if ((NULL != pstB->stToolArgsBuf.pcBuf) && (pstB->stToolArgsBuf.uLen > 0u))
  {
    dm_json_doc_t *pstCheck =
        dm_json_read(pstB->stToolArgsBuf.pcBuf, pstB->stToolArgsBuf.uLen, 65536u, NULL);
    if (NULL != pstCheck)
    {
      dm_json_doc_free(pstCheck);
      pcArgs = pstB->stToolArgsBuf.pcBuf;
      uArgsLen = pstB->stToolArgsBuf.uLen;
    }
  }

  (void)bf_jbuf_init(&stOut, 0u, DM_MEM_TAG_SCENARIO);
  iRc = bf_jbuf_append_s(
      &stOut,
      "data: "
      "{\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{\"functionCall\":{\"name\":");
  if (DM_OK == iRc)
  {
    iRc = bf__jbuf_append_json_n(&stOut, pstB->acCurToolName, strlen(pstB->acCurToolName));
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, ",\"args\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_n(&stOut, pcArgs, uArgsLen);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, "}}]},\"index\":0}]}\n\n");
  }
  if (DM_OK == iRc)
  {
    iRc = sse__emit_buf(pstB, &stOut);
  }
  bf_jbuf_fini(&stOut);

  pstB->bInToolUseBlock = DM_FALSE;
  pstB->acCurToolName[0] = '\0';
  pstB->stToolArgsBuf.uLen = 0u;
  return iRc;
}

static int sse__g2a_emit_final(dm_io bf_proxy_bridge_sse_st *pstB, dm_in const char *pcStopReason)
{
  bf_jbuf_st stOut;
  const char *pcGemFinish = "STOP";
  int64 i64Total = pstB->stUsage.i64InputTokens + pstB->stUsage.i64OutputTokens;
  int iRc = DM_OK;

  if (DM_TRUE == pstB->bGeminiFinished)
  {
    return DM_OK;
  }
  if ((NULL != pcStopReason) && (0 == strcmp(pcStopReason, "max_tokens")))
  {
    pcGemFinish = "MAX_TOKENS";
  }

  (void)bf_jbuf_init(&stOut, 0u, DM_MEM_TAG_SCENARIO);
  iRc = bf_jbuf_append_s(
      &stOut,
      "data: {\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[]},\"finishReason\":");
  if (DM_OK == iRc)
  {
    iRc = bf__jbuf_append_json_n(&stOut, pcGemFinish, strlen(pcGemFinish));
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, ",\"index\":0}],\"usageMetadata\":{\"promptTokenCount\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_i64(&stOut, pstB->stUsage.i64InputTokens);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, ",\"candidatesTokenCount\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_i64(&stOut, pstB->stUsage.i64OutputTokens);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, ",\"totalTokenCount\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_i64(&stOut, i64Total);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, ",\"cachedContentTokenCount\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_i64(&stOut, pstB->stUsage.i64CacheReadTokens);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, "}}\n\n");
  }
  if (DM_OK == iRc)
  {
    iRc = sse__emit_buf(pstB, &stOut);
  }
  bf_jbuf_fini(&stOut);
  if (DM_OK == iRc)
  {
    pstB->bGeminiFinished = DM_TRUE;
  }
  return iRc;
}

static int sse__g2a_handle_data(dm_io bf_proxy_bridge_sse_st *pstB, dm_in const char *pcData,
                                dm_in size_t uLen)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcType = NULL;
  int iRc = DM_OK;

  if (0u == uLen)
  {
    return DM_OK;
  }
  pstDoc = dm_json_read(pcData, uLen, BF_PROXY_MAX_SSE_LINE_BYTES, NULL);
  if (NULL == pstDoc)
  {
    return DM_OK;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcType = dm_json_str(pstRoot, "/type", pstB->acCurEvent);

  if (0 == strcmp(pcType, "message_start"))
  {
    int64 i64In = dm_json_int(pstRoot, "/message/usage/input_tokens", -1);
    int64 i64CacheR = dm_json_int(pstRoot, "/message/usage/cache_read_input_tokens", -1);
    int64 i64CacheC = dm_json_int(pstRoot, "/message/usage/cache_creation_input_tokens", -1);
    if (i64In >= 0)
    {
      pstB->stUsage.i64InputTokens = i64In;
    }
    if (i64CacheR >= 0)
    {
      pstB->stUsage.i64CacheReadTokens = i64CacheR;
    }
    if (i64CacheC >= 0)
    {
      pstB->stUsage.i64CacheCreateTokens = i64CacheC;
    }
  }
  else if (0 == strcmp(pcType, "content_block_start"))
  {
    const char *pcBlkType = dm_json_str(pstRoot, "/content_block/type", "");
    if (0 == strcmp(pcBlkType, "tool_use"))
    {
      const char *pcName = dm_json_str(pstRoot, "/content_block/name", "tool");
      pstB->bInToolUseBlock = DM_TRUE;
      bf_str_copy(pstB->acCurToolName, sizeof(pstB->acCurToolName), pcName);
      pstB->stToolArgsBuf.uLen = 0u;
    }
  }
  else if (0 == strcmp(pcType, "content_block_delta"))
  {
    const char *pcDeltaType = dm_json_str(pstRoot, "/delta/type", "");
    if (0 == strcmp(pcDeltaType, "text_delta"))
    {
      const char *pcTxt = dm_json_str(pstRoot, "/delta/text", NULL);
      if (NULL != pcTxt)
      {
        bf_jbuf_st stOut;
        (void)bf_jbuf_init(&stOut, 0u, DM_MEM_TAG_SCENARIO);
        iRc = bf_jbuf_append_s(
            &stOut,
            "data: {\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{\"text\":");
        if (DM_OK == iRc)
        {
          iRc = bf__jbuf_append_json_n(&stOut, pcTxt, strlen(pcTxt));
        }
        if (DM_OK == iRc)
        {
          iRc = bf_jbuf_append_s(&stOut, "}]},\"index\":0}]}\n\n");
        }
        if (DM_OK == iRc)
        {
          iRc = sse__emit_buf(pstB, &stOut);
        }
        bf_jbuf_fini(&stOut);
      }
    }
    else if (0 == strcmp(pcDeltaType, "input_json_delta"))
    {
      const char *pcPart = dm_json_str(pstRoot, "/delta/partial_json", NULL);
      if ((NULL != pcPart) && (DM_TRUE == pstB->bInToolUseBlock))
      {
        size_t uPartLen = strlen(pcPart);
        if ((uPartLen > BF_PROXY_MAX_TOOL_ARGS_BYTES) ||
            (pstB->stToolArgsBuf.uLen > (BF_PROXY_MAX_TOOL_ARGS_BYTES - uPartLen)))
        {
          iRc = DM_OVERFLOW;
        }
        else
        {
          iRc = bf_jbuf_append_n(&pstB->stToolArgsBuf, pcPart, uPartLen);
        }
      }
    }
  }
  else if (0 == strcmp(pcType, "content_block_stop"))
  {
    iRc = sse__g2a_emit_tool_block(pstB);
  }
  else if (0 == strcmp(pcType, "message_delta"))
  {
    int64 i64Out = dm_json_int(pstRoot, "/usage/output_tokens", -1);
    int64 i64In = dm_json_int(pstRoot, "/usage/input_tokens", -1);
    const char *pcStop = dm_json_str(pstRoot, "/delta/stop_reason", "end_turn");
    if (i64Out >= 0)
    {
      pstB->stUsage.i64OutputTokens = i64Out;
    }
    if (i64In >= 0)
    {
      pstB->stUsage.i64InputTokens = i64In;
    }
    iRc = sse__g2a_emit_final(pstB, pcStop);
  }
  else if (0 == strcmp(pcType, "message_stop"))
  {
    iRc = sse__g2a_emit_final(pstB, "end_turn");
  }

  dm_json_doc_free(pstDoc);
  return iRc;
}

static int sse__process_line(dm_io bf_proxy_bridge_sse_st *pstB, dm_in const char *pcLine,
                             dm_in size_t uLen)
{
  /* Strip trailing '\r' */
  while ((uLen > 0u) && ('\r' == pcLine[uLen - 1u]))
  {
    uLen--;
  }
  if (0u == uLen)
  {
    pstB->acCurEvent[0] = '\0';
    return DM_OK;
  }
  if ((uLen >= 6u) && (0 == memcmp(pcLine, "event:", 6u)))
  {
    const char *pcVal = pcLine + 6u;
    size_t uVLen = uLen - 6u;
    while ((uVLen > 0u) && (' ' == *pcVal))
    {
      pcVal++;
      uVLen--;
    }
    if (uVLen >= sizeof(pstB->acCurEvent))
    {
      uVLen = sizeof(pstB->acCurEvent) - 1u;
    }
    memcpy(pstB->acCurEvent, pcVal, uVLen);
    pstB->acCurEvent[uVLen] = '\0';
    return DM_OK;
  }
  if ((uLen >= 5u) && (0 == memcmp(pcLine, "data:", 5u)))
  {
    const char *pcVal = pcLine + 5u;
    size_t uVLen = uLen - 5u;
    while ((uVLen > 0u) && (' ' == *pcVal))
    {
      pcVal++;
      uVLen--;
    }
    if (BF_PROXY_BRIDGE_ANTHROPIC_TO_GEMINI == pstB->eMode)
    {
      return sse__a2g_handle_data(pstB, pcVal, uVLen);
    }
    if (BF_PROXY_BRIDGE_GEMINI_TO_ANTHROPIC == pstB->eMode)
    {
      return sse__g2a_handle_data(pstB, pcVal, uVLen);
    }
  }
  return DM_OK;
}

bf_proxy_bridge_sse_st *bf_proxy_bridge_sse_create(dm_in bf_proxy_bridge_mode_et eMode,
                                                   dm_in const char *pcModel,
                                                   dm_in bf_proxy_bridge_emit_fn pfEmit,
                                                   dm_io void *pvUser)
{
  bf_proxy_bridge_sse_st *pstB = NULL;

  pstB = (bf_proxy_bridge_sse_st *)dm_calloc_tag(1u, sizeof(*pstB), DM_MEM_TAG_SCENARIO);
  if (NULL == pstB)
  {
    return NULL;
  }
  pstB->eMode = eMode;
  bf_str_copy(pstB->acModel, sizeof(pstB->acModel), (NULL != pcModel) ? pcModel : "");
  bf_str_copy(pstB->stUsage.acModel, sizeof(pstB->stUsage.acModel), pstB->acModel);
  pstB->pfEmit = pfEmit;
  pstB->pvUser = pvUser;
  (void)bf_jbuf_init(&pstB->stLineBuf, 0u, DM_MEM_TAG_SCENARIO);
  (void)bf_jbuf_init(&pstB->stToolArgsBuf, 0u, DM_MEM_TAG_SCENARIO);
  return pstB;
}

int bf_proxy_bridge_sse_feed(dm_io bf_proxy_bridge_sse_st *pstBridge, dm_in const char *pcChunk,
                             dm_in size_t uLen)
{
  size_t i = 0u;
  int iRc = DM_OK;

  if ((NULL == pstBridge) || ((NULL == pcChunk) && (uLen > 0u)))
  {
    return DM_INVALID;
  }
  for (i = 0u; i < uLen; i++)
  {
    if ('\n' == pcChunk[i])
    {
      iRc = sse__process_line(
          pstBridge, (NULL != pstBridge->stLineBuf.pcBuf) ? pstBridge->stLineBuf.pcBuf : "",
          pstBridge->stLineBuf.uLen);
      pstBridge->stLineBuf.uLen = 0u;
      if (NULL != pstBridge->stLineBuf.pcBuf)
      {
        pstBridge->stLineBuf.pcBuf[0] = '\0';
      }
      if (DM_OK != iRc)
      {
        return iRc;
      }
    }
    else
    {
      if (pstBridge->stLineBuf.uLen >= BF_PROXY_MAX_SSE_LINE_BYTES)
      {
        return DM_OVERFLOW;
      }
      iRc = bf_jbuf_append_c(&pstBridge->stLineBuf, pcChunk[i]);
      if (DM_OK != iRc)
      {
        return iRc;
      }
    }
  }
  return DM_OK;
}

int bf_proxy_bridge_sse_finish(dm_io bf_proxy_bridge_sse_st *pstBridge)
{
  int iRc = DM_OK;

  if (NULL == pstBridge)
  {
    return DM_INVALID;
  }
  if (pstBridge->stLineBuf.uLen > 0u)
  {
    iRc = sse__process_line(pstBridge, pstBridge->stLineBuf.pcBuf, pstBridge->stLineBuf.uLen);
    pstBridge->stLineBuf.uLen = 0u;
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  if (BF_PROXY_BRIDGE_ANTHROPIC_TO_GEMINI == pstBridge->eMode)
  {
    if ((DM_TRUE == pstBridge->bMsgStarted) && (DM_FALSE == pstBridge->bMsgStopped))
    {
      iRc = sse__a2g_emit_stop(pstBridge, "STOP");
    }
  }
  else if (BF_PROXY_BRIDGE_GEMINI_TO_ANTHROPIC == pstBridge->eMode)
  {
    if (DM_TRUE == pstBridge->bInToolUseBlock)
    {
      iRc = sse__g2a_emit_tool_block(pstBridge);
    }
    if ((DM_OK == iRc) && (DM_FALSE == pstBridge->bGeminiFinished))
    {
      iRc = sse__g2a_emit_final(pstBridge, "end_turn");
    }
  }
  return iRc;
}

void bf_proxy_bridge_sse_usage_get(dm_in const bf_proxy_bridge_sse_st *pstBridge,
                                   dm_out bf_proxy_usage_ev_st *pstOut)
{
  if ((NULL == pstBridge) || (NULL == pstOut))
  {
    return;
  }
  *pstOut = pstBridge->stUsage;
}

void bf_proxy_bridge_sse_destroy(dm_io bf_proxy_bridge_sse_st *pstBridge)
{
  if (NULL == pstBridge)
  {
    return;
  }
  bf_jbuf_fini(&pstBridge->stLineBuf);
  bf_jbuf_fini(&pstBridge->stToolArgsBuf);
  dm_free_tag(pstBridge);
}
