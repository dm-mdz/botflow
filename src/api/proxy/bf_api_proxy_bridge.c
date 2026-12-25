/**
 ******************************************************************************
 * @file    bf_api_proxy_bridge.c
 * @brief   BF-259 独立双向跨协议转换子模块（Anthropic Messages <-> Gemini GenerateContent）。
 *          - 仅在 protocol_bridge_on == 1 且上游 bridge_mode != 'none' 时介入；
 *          - 支持 system/systemInstruction、文本、Base64 图片、Tool Call/Result 双向转译；
 *          - 支持流式 SSE 分片实时转译与 usage 字段精准提取（单行上限 64 KiB）；
 *          - 零裸分配、零 OS 宏、严格走 DM SLUB 内存账本。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.proxy.bridge"

#include "bf_api_proxy_priv.h"

#include <stdio.h>
#include <string.h>

/* ==================== Lightweight Validated-JSON Subtree Slicer ==================== */

static size_t jscan__skip_ws(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos)
{
  while ((uPos < uLen) &&
         ((' ' == pcS[uPos]) || ('\t' == pcS[uPos]) || ('\r' == pcS[uPos]) || ('\n' == pcS[uPos])))
  {
    uPos++;
  }
  return uPos;
}

static size_t jscan__skip_string(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos)
{
  if ((uPos >= uLen) || ('"' != pcS[uPos]))
  {
    return uPos;
  }
  uPos++;
  while (uPos < uLen)
  {
    if ('\\' == pcS[uPos])
    {
      uPos += 2u;
      continue;
    }
    if ('"' == pcS[uPos])
    {
      return uPos + 1u;
    }
    uPos++;
  }
  return uLen;
}

static size_t jscan__skip_value(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos)
{
  int iDepth = 0;

  uPos = jscan__skip_ws(pcS, uLen, uPos);
  if (uPos >= uLen)
  {
    return uLen;
  }
  if ('"' == pcS[uPos])
  {
    return jscan__skip_string(pcS, uLen, uPos);
  }
  if (('{' == pcS[uPos]) || ('[' == pcS[uPos]))
  {
    iDepth = 1;
    uPos++;
    while ((uPos < uLen) && (iDepth > 0))
    {
      if ('"' == pcS[uPos])
      {
        uPos = jscan__skip_string(pcS, uLen, uPos);
        continue;
      }
      if (('{' == pcS[uPos]) || ('[' == pcS[uPos]))
      {
        iDepth++;
      }
      else if (('}' == pcS[uPos]) || (']' == pcS[uPos]))
      {
        iDepth--;
      }
      uPos++;
    }
    return uPos;
  }
  while ((uPos < uLen) && (',' != pcS[uPos]) && ('}' != pcS[uPos]) && (']' != pcS[uPos]) &&
         (' ' != pcS[uPos]) && ('\t' != pcS[uPos]) && ('\r' != pcS[uPos]) && ('\n' != pcS[uPos]))
  {
    uPos++;
  }
  return uPos;
}

/* Find raw JSON value for key pcKey inside JSON object slice stObj */
bool_t bf__jscan_obj_get(dm_in bf_proxy_json_slice_st stObj, dm_in const char *pcKey,
                         dm_out bf_proxy_json_slice_st *pstValOut)
{
  size_t uPos = jscan__skip_ws(stObj.pcStart, stObj.uLen, 0u);
  size_t uKeyLen = strlen(pcKey);

  if ((uPos >= stObj.uLen) || ('{' != stObj.pcStart[uPos]))
  {
    return DM_FALSE;
  }
  uPos++;
  while (uPos < stObj.uLen)
  {
    size_t uKS = 0u;
    size_t uKE = 0u;
    size_t uVS = 0u;
    size_t uVE = 0u;

    uPos = jscan__skip_ws(stObj.pcStart, stObj.uLen, uPos);
    if ((uPos >= stObj.uLen) || ('}' == stObj.pcStart[uPos]))
    {
      break;
    }
    if (',' == stObj.pcStart[uPos])
    {
      uPos++;
      continue;
    }
    if ('"' != stObj.pcStart[uPos])
    {
      break;
    }
    uKS = uPos + 1u;
    uPos = jscan__skip_string(stObj.pcStart, stObj.uLen, uPos);
    if (uPos < (uKS + 1u))
    {
      break;
    }
    uKE = uPos - 1u;
    uPos = jscan__skip_ws(stObj.pcStart, stObj.uLen, uPos);
    if ((uPos >= stObj.uLen) || (':' != stObj.pcStart[uPos]))
    {
      break;
    }
    uPos = jscan__skip_ws(stObj.pcStart, stObj.uLen, uPos + 1u);
    uVS = uPos;
    uVE = jscan__skip_value(stObj.pcStart, stObj.uLen, uPos);
    if (((uKE - uKS) == uKeyLen) && (0 == memcmp(stObj.pcStart + uKS, pcKey, uKeyLen)))
    {
      pstValOut->pcStart = stObj.pcStart + uVS;
      pstValOut->uLen = uVE - uVS;
      return DM_TRUE;
    }
    uPos = uVE;
  }
  return DM_FALSE;
}

/* Get raw JSON element at index uIdx inside JSON array slice stArr */
bool_t bf__jscan_arr_get(dm_in bf_proxy_json_slice_st stArr, dm_in uint32 u32Idx,
                         dm_out bf_proxy_json_slice_st *pstValOut)
{
  size_t uPos = jscan__skip_ws(stArr.pcStart, stArr.uLen, 0u);
  uint32 u32Cur = 0u;

  if ((uPos >= stArr.uLen) || ('[' != stArr.pcStart[uPos]))
  {
    return DM_FALSE;
  }
  uPos++;
  while (uPos < stArr.uLen)
  {
    size_t uVS = 0u;
    size_t uVE = 0u;

    uPos = jscan__skip_ws(stArr.pcStart, stArr.uLen, uPos);
    if ((uPos >= stArr.uLen) || (']' == stArr.pcStart[uPos]))
    {
      break;
    }
    if (',' == stArr.pcStart[uPos])
    {
      uPos++;
      continue;
    }
    uVS = uPos;
    uVE = jscan__skip_value(stArr.pcStart, stArr.uLen, uPos);
    if (u32Cur == u32Idx)
    {
      pstValOut->pcStart = stArr.pcStart + uVS;
      pstValOut->uLen = uVE - uVS;
      return DM_TRUE;
    }
    u32Cur++;
    uPos = uVE;
  }
  return DM_FALSE;
}

/* ==================== Model Mapping Helper ==================== */

static void bridge__map_model(dm_in const char *pcInModel, dm_in const char *pcModelMapJson,
                              dm_out char *pcOut, dm_in size_t uOutCap)
{
  dm_json_doc_t *pstMapDoc = NULL;
  const dm_json_val_t *pstMapRoot = NULL;
  char acPtr[160];
  const char *pcMapped = NULL;

  bf_str_copy(pcOut, uOutCap, (NULL != pcInModel) ? pcInModel : "");
  if ((NULL == pcInModel) || ('\0' == pcInModel[0]) || (NULL == pcModelMapJson) ||
      ('\0' == pcModelMapJson[0]))
  {
    return;
  }
  pstMapDoc = dm_json_read(pcModelMapJson, strlen(pcModelMapJson), 16384u, NULL);
  if (NULL == pstMapDoc)
  {
    return;
  }
  pstMapRoot = dm_json_doc_root(pstMapDoc);
  (void)snprintf(acPtr, sizeof(acPtr), "/%s", pcInModel);
  pcMapped = dm_json_str(pstMapRoot, acPtr, NULL);
  if ((NULL != pcMapped) && ('\0' != pcMapped[0]))
  {
    bf_str_copy(pcOut, uOutCap, pcMapped);
  }
  dm_json_doc_free(pstMapDoc);
}

/* Extract model name from Gemini path like /v1beta/models/gemini-2.5-pro:streamGenerateContent */
static void bridge__extract_gemini_model(dm_in const char *pcPath, dm_out char *pcModel,
                                         dm_in size_t uCap, dm_out bool_t *pbIsStream)
{
  const char *pcMarker = NULL;
  const char *pcEnd = NULL;
  size_t uLen = 0u;

  *pbIsStream = DM_TRUE;
  bf_str_copy(pcModel, uCap, "claude-sonnet-4-5");
  if (NULL == pcPath)
  {
    return;
  }
  if (NULL != strstr(pcPath, ":generateContent"))
  {
    *pbIsStream = DM_FALSE;
  }
  pcMarker = strstr(pcPath, "/models/");
  if (NULL == pcMarker)
  {
    return;
  }
  pcMarker += 8u;
  pcEnd = pcMarker;
  while (('\0' != *pcEnd) && (':' != *pcEnd) && ('/' != *pcEnd) && ('?' != *pcEnd))
  {
    pcEnd++;
  }
  uLen = (size_t)(pcEnd - pcMarker);
  if ((uLen > 0u) && (uLen < uCap))
  {
    memcpy(pcModel, pcMarker, uLen);
    pcModel[uLen] = '\0';
  }
}

static bool_t bridge__is_valid_model_id(dm_in const char *pcModel)
{
  size_t i = 0u;
  size_t uLen = 0u;

  if ((NULL == pcModel) || ('\0' == pcModel[0]))
  {
    return DM_FALSE;
  }
  uLen = strlen(pcModel);
  if (uLen >= 128u)
  {
    return DM_FALSE;
  }
  if (NULL != strstr(pcModel, ".."))
  {
    return DM_FALSE;
  }
  for (i = 0u; i < uLen; i++)
  {
    char c = pcModel[i];
    bool_t bOk = ((c >= 'a') && (c <= 'z')) || ((c >= 'A') && (c <= 'Z')) ||
                 ((c >= '0') && (c <= '9')) || ('.' == c) || ('_' == c) || ('-' == c);
    if (DM_FALSE == bOk)
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

/* ==================== Anthropic -> Gemini Request Translation ==================== */

static int bridge__a2g_emit_system(dm_io bf_jbuf_st *pstOut, dm_in const dm_json_val_t *pstRoot,
                                   dm_io bool_t *pbNeedComma)
{
  const char *pcSys = dm_json_str(pstRoot, "/system", NULL);
  const char *pcSys0 = NULL;
  uint32 u32Idx = 0u;
  int iRc = DM_OK;

  if ((NULL != pcSys) && ('\0' != pcSys[0]))
  {
    iRc = bf_jbuf_append_s(pstOut, "\"systemInstruction\":{\"parts\":[{\"text\":");
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_json_str(pstOut, pcSys);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, "}]}");
      *pbNeedComma = DM_TRUE;
    }
    return iRc;
  }

  pcSys0 = dm_json_str(pstRoot, "/system/0/text", NULL);
  if ((NULL == pcSys0) || ('\0' == pcSys0[0]))
  {
    return DM_OK;
  }
  iRc = bf_jbuf_append_s(pstOut, "\"systemInstruction\":{\"parts\":[");
  for (u32Idx = 0u; (DM_OK == iRc) && (u32Idx < 64u); u32Idx++)
  {
    char acPtr[64];
    const char *pcTxt = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/system/%u/text", u32Idx);
    pcTxt = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcTxt)
    {
      break;
    }
    if (u32Idx > 0u)
    {
      iRc = bf_jbuf_append_c(pstOut, ',');
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, "{\"text\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_json_str(pstOut, pcTxt);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_c(pstOut, '}');
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(pstOut, "]}");
    *pbNeedComma = DM_TRUE;
  }
  return iRc;
}

static int bridge__a2g_emit_block(dm_io bf_jbuf_st *pstOut, dm_in const dm_json_val_t *pstRoot,
                                  dm_in uint32 u32M, dm_in uint32 u32B, dm_in const char *pcType,
                                  dm_in bool_t bHasBlk, dm_in bf_proxy_json_slice_st stBlkSlice)
{
  char acPtr[96];
  int iRc = DM_OK;

  if (0 == strcmp(pcType, "text"))
  {
    const char *pcTxt = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/messages/%u/content/%u/text", u32M, u32B);
    pcTxt = dm_json_str(pstRoot, acPtr, "");
    iRc = bf_jbuf_append_s(pstOut, "{\"text\":");
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_json_str(pstOut, pcTxt);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_c(pstOut, '}');
    }
    return iRc;
  }

  if (0 == strcmp(pcType, "image"))
  {
    const char *pcMime = NULL;
    const char *pcData = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/messages/%u/content/%u/source/media_type", u32M, u32B);
    pcMime = dm_json_str(pstRoot, acPtr, "image/png");
    (void)snprintf(acPtr, sizeof(acPtr), "/messages/%u/content/%u/source/data", u32M, u32B);
    pcData = dm_json_str(pstRoot, acPtr, "");
    iRc = bf_jbuf_append_s(pstOut, "{\"inlineData\":{\"mimeType\":");
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_json_str(pstOut, pcMime);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, ",\"data\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_json_str(pstOut, pcData);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, "}}");
    }
    return iRc;
  }

  if (0 == strcmp(pcType, "tool_use"))
  {
    const char *pcName = NULL;
    bf_proxy_json_slice_st stInputSlice;
    (void)snprintf(acPtr, sizeof(acPtr), "/messages/%u/content/%u/name", u32M, u32B);
    pcName = dm_json_str(pstRoot, acPtr, "tool");
    iRc = bf_jbuf_append_s(pstOut, "{\"functionCall\":{\"name\":");
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_json_str(pstOut, pcName);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, ",\"args\":");
    }
    if (DM_OK == iRc)
    {
      if ((DM_TRUE == bHasBlk) &&
          (DM_TRUE == bf__jscan_obj_get(stBlkSlice, "input", &stInputSlice)))
      {
        iRc = bf_jbuf_append_n(pstOut, stInputSlice.pcStart, stInputSlice.uLen);
      }
      else
      {
        iRc = bf_jbuf_append_s(pstOut, "{}");
      }
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, "}}");
    }
    return iRc;
  }

  {
    const char *pcTid = NULL;
    const char *pcName = NULL;
    const char *pcResStr = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/messages/%u/content/%u/tool_use_id", u32M, u32B);
    pcTid = dm_json_str(pstRoot, acPtr, "tool_call");
    (void)snprintf(acPtr, sizeof(acPtr), "/messages/%u/content/%u/name", u32M, u32B);
    pcName = dm_json_str(pstRoot, acPtr, pcTid);
    (void)snprintf(acPtr, sizeof(acPtr), "/messages/%u/content/%u/content", u32M, u32B);
    pcResStr = dm_json_str(pstRoot, acPtr, "");
    iRc = bf_jbuf_append_s(pstOut, "{\"functionResponse\":{\"name\":");
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_json_str(pstOut, pcName);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, ",\"response\":{\"tool_use_id\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_json_str(pstOut, pcTid);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, ",\"content\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_json_str(pstOut, pcResStr);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, "}}}");
    }
    return iRc;
  }
}

static int bridge__a2g_emit_msg_blocks(dm_io bf_jbuf_st *pstOut, dm_in const dm_json_val_t *pstRoot,
                                       dm_in uint32 u32M, dm_in bool_t bHasContentSlice,
                                       dm_in bf_proxy_json_slice_st stContentSlice)
{
  uint32 u32B = 0u;
  uint32 u32Emitted = 0u;
  int iRc = DM_OK;

  for (u32B = 0u; (DM_OK == iRc) && (u32B < 128u); u32B++)
  {
    char acPtr[96];
    const char *pcType = NULL;
    bf_proxy_json_slice_st stBlkSlice = {0};
    bool_t bHasBlk = DM_FALSE;

    (void)snprintf(acPtr, sizeof(acPtr), "/messages/%u/content/%u/type", u32M, u32B);
    pcType = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcType)
    {
      break;
    }
    /* P1-2: skip unknown content block types (e.g. "thinking") BEFORE emitting comma */
    if ((0 != strcmp(pcType, "text")) && (0 != strcmp(pcType, "image")) &&
        (0 != strcmp(pcType, "tool_use")) && (0 != strcmp(pcType, "tool_result")))
    {
      continue;
    }
    if (DM_TRUE == bHasContentSlice)
    {
      bHasBlk = bf__jscan_arr_get(stContentSlice, u32B, &stBlkSlice);
    }
    if (u32Emitted > 0u)
    {
      iRc = bf_jbuf_append_c(pstOut, ',');
    }
    if (DM_OK != iRc)
    {
      break;
    }
    iRc = bridge__a2g_emit_block(pstOut, pstRoot, u32M, u32B, pcType, bHasBlk, stBlkSlice);
    u32Emitted++;
  }
  return iRc;
}

static int bridge__a2g_emit_messages(dm_io bf_jbuf_st *pstOut, dm_in const dm_json_val_t *pstRoot,
                                     dm_in bf_proxy_json_slice_st stRootSlice,
                                     dm_io bool_t *pbNeedComma)
{
  bf_proxy_json_slice_st stMsgsSlice;
  bool_t bHasMsgsSlice = bf__jscan_obj_get(stRootSlice, "messages", &stMsgsSlice);
  uint32 u32M = 0u;
  int iRc = DM_OK;

  if (DM_TRUE == *pbNeedComma)
  {
    iRc = bf_jbuf_append_c(pstOut, ',');
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(pstOut, "\"contents\":[");
    *pbNeedComma = DM_TRUE;
  }

  for (u32M = 0u; (DM_OK == iRc) && (u32M < 256u); u32M++)
  {
    char acPtr[96];
    const char *pcRole = NULL;
    const char *pcGemRole = "user";
    const char *pcStrContent = NULL;
    bf_proxy_json_slice_st stMsgSlice;
    bf_proxy_json_slice_st stContentSlice = {0};
    bool_t bHasContentSlice = DM_FALSE;

    (void)snprintf(acPtr, sizeof(acPtr), "/messages/%u/role", u32M);
    pcRole = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcRole)
    {
      break;
    }
    if (0 == strcmp(pcRole, "assistant"))
    {
      pcGemRole = "model";
    }
    if (u32M > 0u)
    {
      iRc = bf_jbuf_append_c(pstOut, ',');
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, "{\"role\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_json_str(pstOut, pcGemRole);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, ",\"parts\":[");
    }
    if ((DM_TRUE == bHasMsgsSlice) &&
        (DM_TRUE == bf__jscan_arr_get(stMsgsSlice, u32M, &stMsgSlice)))
    {
      bHasContentSlice = bf__jscan_obj_get(stMsgSlice, "content", &stContentSlice);
    }
    (void)snprintf(acPtr, sizeof(acPtr), "/messages/%u/content", u32M);
    pcStrContent = dm_json_str(pstRoot, acPtr, NULL);
    if ((DM_OK == iRc) && (NULL != pcStrContent))
    {
      iRc = bf_jbuf_append_s(pstOut, "{\"text\":");
      if (DM_OK == iRc)
      {
        iRc = bf_jbuf_append_json_str(pstOut, pcStrContent);
      }
      if (DM_OK == iRc)
      {
        iRc = bf_jbuf_append_c(pstOut, '}');
      }
    }
    else if (DM_OK == iRc)
    {
      iRc = bridge__a2g_emit_msg_blocks(pstOut, pstRoot, u32M, bHasContentSlice, stContentSlice);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, "]}");
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_c(pstOut, ']');
  }
  return iRc;
}

static int bridge__a2g_emit_tools(dm_io bf_jbuf_st *pstOut, dm_in const dm_json_val_t *pstRoot,
                                  dm_in bf_proxy_json_slice_st stRootSlice)
{
  bf_proxy_json_slice_st stToolsSlice;
  uint32 u32T = 0u;
  int iRc = DM_OK;

  if ((DM_FALSE == bf__jscan_obj_get(stRootSlice, "tools", &stToolsSlice)) ||
      (NULL == dm_json_str(pstRoot, "/tools/0/name", NULL)))
  {
    return DM_OK;
  }
  iRc = bf_jbuf_append_s(pstOut, ",\"tools\":[{\"functionDeclarations\":[");
  for (u32T = 0u; (DM_OK == iRc) && (u32T < 64u); u32T++)
  {
    char acPtr[64];
    const char *pcName = NULL;
    const char *pcDesc = NULL;
    bf_proxy_json_slice_st stToolItem;
    bf_proxy_json_slice_st stSchema;

    (void)snprintf(acPtr, sizeof(acPtr), "/tools/%u/name", u32T);
    pcName = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcName)
    {
      break;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "/tools/%u/description", u32T);
    pcDesc = dm_json_str(pstRoot, acPtr, "");
    if (u32T > 0u)
    {
      iRc = bf_jbuf_append_c(pstOut, ',');
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, "{\"name\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_json_str(pstOut, pcName);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, ",\"description\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_json_str(pstOut, pcDesc);
    }
    if ((DM_OK == iRc) && (DM_TRUE == bf__jscan_arr_get(stToolsSlice, u32T, &stToolItem)) &&
        (DM_TRUE == bf__jscan_obj_get(stToolItem, "input_schema", &stSchema)))
    {
      iRc = bf_jbuf_append_s(pstOut, ",\"parameters\":");
      if (DM_OK == iRc)
      {
        iRc = bf_jbuf_append_n(pstOut, stSchema.pcStart, stSchema.uLen);
      }
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_c(pstOut, '}');
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(pstOut, "]}]");
  }
  return iRc;
}

static int bridge__a2g_emit_gen_cfg(dm_io bf_jbuf_st *pstOut, dm_in int64 i64MaxTok,
                                    dm_in double dTemp)
{
  bool_t bGcComma = DM_FALSE;
  int iRc = DM_OK;

  if ((i64MaxTok <= 0) && (dTemp < 0.0))
  {
    return DM_OK;
  }
  iRc = bf_jbuf_append_s(pstOut, ",\"generationConfig\":{");
  if ((DM_OK == iRc) && (i64MaxTok > 0))
  {
    iRc = bf_jbuf_append_s(pstOut, "\"maxOutputTokens\":");
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_i64(pstOut, i64MaxTok);
    }
    bGcComma = DM_TRUE;
  }
  if ((DM_OK == iRc) && (dTemp >= 0.0))
  {
    char acNum[32];
    int iN = snprintf(acNum, sizeof(acNum), "%.4g", dTemp);
    if (DM_TRUE == bGcComma)
    {
      iRc = bf_jbuf_append_c(pstOut, ',');
    }
    if ((DM_OK == iRc) && (iN > 0) && ((size_t)iN < sizeof(acNum)))
    {
      iRc = bf_jbuf_append_s(pstOut, "\"temperature\":");
      if (DM_OK == iRc)
      {
        iRc = bf_jbuf_append_n(pstOut, acNum, (size_t)iN);
      }
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_c(pstOut, '}');
  }
  return iRc;
}

static int bridge__req_a2g(dm_in const dm_json_val_t *pstRoot,
                           dm_in bf_proxy_json_slice_st stRootSlice,
                           dm_in const char *pcModelMapJson, dm_out char *pcOutPath,
                           dm_in size_t uOutPathCap, dm_out char **ppcOutBody,
                           dm_out size_t *puOutLen, dm_out char *pcMappedModel,
                           dm_in size_t uModelCap)
{
  bf_jbuf_st stOut;
  const char *pcModel = dm_json_str(pstRoot, "/model", "gemini-2.5-pro");
  bool_t bStream = dm_json_bool(pstRoot, "/stream", DM_TRUE);
  bool_t bNeedComma = DM_FALSE;
  char acMapped[128];
  int64 i64MaxTok = dm_json_int(pstRoot, "/max_tokens", 0);
  double dTemp = dm_json_double(pstRoot, "/temperature", -1.0);
  int iRc = DM_OK;

  if (DM_FALSE == bridge__is_valid_model_id(pcModel))
  {
    return DM_INVALID;
  }
  bridge__map_model(pcModel, pcModelMapJson, acMapped, sizeof(acMapped));
  if (DM_FALSE == bridge__is_valid_model_id(acMapped))
  {
    return DM_INVALID;
  }
  bf_str_copy(pcMappedModel, uModelCap, acMapped);
  if (DM_TRUE == bStream)
  {
    (void)snprintf(pcOutPath, uOutPathCap, "/v1beta/models/%s:streamGenerateContent?alt=sse",
                   acMapped);
  }
  else
  {
    (void)snprintf(pcOutPath, uOutPathCap, "/v1beta/models/%s:generateContent", acMapped);
  }

  (void)bf_jbuf_init(&stOut, 0u, DM_MEM_TAG_SCENARIO);
  iRc = bf_jbuf_append_c(&stOut, '{');
  if (DM_OK == iRc)
  {
    iRc = bridge__a2g_emit_system(&stOut, pstRoot, &bNeedComma);
  }
  if (DM_OK == iRc)
  {
    iRc = bridge__a2g_emit_messages(&stOut, pstRoot, stRootSlice, &bNeedComma);
  }
  if (DM_OK == iRc)
  {
    iRc = bridge__a2g_emit_tools(&stOut, pstRoot, stRootSlice);
  }
  if (DM_OK == iRc)
  {
    iRc = bridge__a2g_emit_gen_cfg(&stOut, i64MaxTok, dTemp);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_c(&stOut, '}');
  }
  if (DM_OK != iRc)
  {
    bf_jbuf_fini(&stOut);
    return iRc;
  }

  *ppcOutBody = stOut.pcBuf;
  *puOutLen = stOut.uLen;
  return DM_OK;
}

/* ==================== Gemini -> Anthropic Request Translation ==================== */

static int bridge__g2a_emit_fc(dm_io bf_jbuf_st *pstOut, dm_in const char *pcFcName,
                               dm_in bf_proxy_json_slice_st stPartSlice,
                               dm_io uint32 *pu32ToolAutoID)
{
  char acTid[32];
  bf_proxy_json_slice_st stFcSlice;
  bf_proxy_json_slice_st stArgsSlice;
  int iRc = DM_OK;

  (void)snprintf(acTid, sizeof(acTid), "toolu_%u", (*pu32ToolAutoID)++);
  iRc = bf_jbuf_append_s(pstOut, "{\"type\":\"tool_use\",\"id\":");
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_json_str(pstOut, acTid);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(pstOut, ",\"name\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_json_str(pstOut, pcFcName);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(pstOut, ",\"input\":");
  }
  if (DM_OK == iRc)
  {
    if ((DM_TRUE == bf__jscan_obj_get(stPartSlice, "functionCall", &stFcSlice)) &&
        (DM_TRUE == bf__jscan_obj_get(stFcSlice, "args", &stArgsSlice)))
    {
      iRc = bf_jbuf_append_n(pstOut, stArgsSlice.pcStart, stArgsSlice.uLen);
    }
    else
    {
      iRc = bf_jbuf_append_s(pstOut, "{}");
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_c(pstOut, '}');
  }
  return iRc;
}

static int bridge__g2a_emit_fr(dm_io bf_jbuf_st *pstOut, dm_in const dm_json_val_t *pstRoot,
                               dm_in uint32 u32C, dm_in uint32 u32P, dm_in const char *pcFrName,
                               dm_in bf_proxy_json_slice_st stPartSlice)
{
  char acPtr[96];
  const char *pcTid = NULL;
  const char *pcContent = NULL;
  bf_proxy_json_slice_st stFrSlice;
  bf_proxy_json_slice_st stRespSlice;
  int iRc = DM_OK;

  (void)snprintf(acPtr, sizeof(acPtr),
                 "/contents/%u/parts/%u/functionResponse/response/tool_use_id", u32C, u32P);
  pcTid = dm_json_str(pstRoot, acPtr, pcFrName);
  (void)snprintf(acPtr, sizeof(acPtr), "/contents/%u/parts/%u/functionResponse/response/content",
                 u32C, u32P);
  pcContent = dm_json_str(pstRoot, acPtr, NULL);
  iRc = bf_jbuf_append_s(pstOut, "{\"type\":\"tool_result\",\"tool_use_id\":");
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_json_str(pstOut, pcTid);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(pstOut, ",\"content\":");
  }
  if (DM_OK == iRc)
  {
    if (NULL != pcContent)
    {
      iRc = bf_jbuf_append_json_str(pstOut, pcContent);
    }
    else if ((DM_TRUE == bf__jscan_obj_get(stPartSlice, "functionResponse", &stFrSlice)) &&
             (DM_TRUE == bf__jscan_obj_get(stFrSlice, "response", &stRespSlice)))
    {
      iRc = bf__jbuf_append_json_n(pstOut, stRespSlice.pcStart, stRespSlice.uLen);
    }
    else
    {
      iRc = bf_jbuf_append_s(pstOut, "\"\"");
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_c(pstOut, '}');
  }
  return iRc;
}

static int bridge__g2a_emit_part(dm_io bf_jbuf_st *pstOut, dm_in const dm_json_val_t *pstRoot,
                                 dm_in uint32 u32C, dm_in uint32 u32P,
                                 dm_in bf_proxy_json_slice_st stPartSlice,
                                 dm_io uint32 *pu32ToolAutoID, dm_io uint32 *pu32Emitted)
{
  char acPtr[96];
  const char *pcTxt = NULL;
  const char *pcMime = NULL;
  const char *pcFcName = NULL;
  const char *pcFrName = NULL;
  int iRc = DM_OK;

  (void)snprintf(acPtr, sizeof(acPtr), "/contents/%u/parts/%u/text", u32C, u32P);
  pcTxt = dm_json_str(pstRoot, acPtr, NULL);
  (void)snprintf(acPtr, sizeof(acPtr), "/contents/%u/parts/%u/inlineData/mimeType", u32C, u32P);
  pcMime = dm_json_str(pstRoot, acPtr, NULL);
  (void)snprintf(acPtr, sizeof(acPtr), "/contents/%u/parts/%u/functionCall/name", u32C, u32P);
  pcFcName = dm_json_str(pstRoot, acPtr, NULL);
  (void)snprintf(acPtr, sizeof(acPtr), "/contents/%u/parts/%u/functionResponse/name", u32C, u32P);
  pcFrName = dm_json_str(pstRoot, acPtr, NULL);

  if ((NULL == pcTxt) && (NULL == pcMime) && (NULL == pcFcName) && (NULL == pcFrName))
  {
    return DM_OK;
  }
  if (*pu32Emitted > 0u)
  {
    iRc = bf_jbuf_append_c(pstOut, ',');
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  (*pu32Emitted)++;

  if (NULL != pcTxt)
  {
    iRc = bf_jbuf_append_s(pstOut, "{\"type\":\"text\",\"text\":");
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_json_str(pstOut, pcTxt);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_c(pstOut, '}');
    }
    return iRc;
  }

  if (NULL != pcMime)
  {
    const char *pcData = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/contents/%u/parts/%u/inlineData/data", u32C, u32P);
    pcData = dm_json_str(pstRoot, acPtr, "");
    iRc = bf_jbuf_append_s(pstOut,
                           "{\"type\":\"image\",\"source\":{\"type\":\"base64\",\"media_type\":");
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_json_str(pstOut, pcMime);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, ",\"data\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_json_str(pstOut, pcData);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, "}}");
    }
    return iRc;
  }

  if (NULL != pcFcName)
  {
    return bridge__g2a_emit_fc(pstOut, pcFcName, stPartSlice, pu32ToolAutoID);
  }
  return bridge__g2a_emit_fr(pstOut, pstRoot, u32C, u32P, pcFrName, stPartSlice);
}

static int bridge__g2a_emit_contents(dm_io bf_jbuf_st *pstOut, dm_in const dm_json_val_t *pstRoot,
                                     dm_in bf_proxy_json_slice_st stRootSlice,
                                     dm_io uint32 *pu32ToolAutoID)
{
  bf_proxy_json_slice_st stContentsSlice;
  bool_t bHasContents = bf__jscan_obj_get(stRootSlice, "contents", &stContentsSlice);
  uint32 u32C = 0u;
  int iRc = bf_jbuf_append_s(pstOut, ",\"messages\":[");

  for (u32C = 0u; (DM_OK == iRc) && (u32C < 256u); u32C++)
  {
    char acPtr[96];
    const char *pcRole = NULL;
    const char *pcAnthRole = "user";
    bf_proxy_json_slice_st stContentItem;
    bf_proxy_json_slice_st stPartsSlice;
    bool_t bHasParts = DM_FALSE;
    uint32 u32P = 0u;
    uint32 u32Emitted = 0u;

    if ((DM_FALSE == bHasContents) ||
        (DM_FALSE == bf__jscan_arr_get(stContentsSlice, u32C, &stContentItem)))
    {
      break;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "/contents/%u/role", u32C);
    pcRole = dm_json_str(pstRoot, acPtr, "user");
    if (0 == strcmp(pcRole, "model"))
    {
      pcAnthRole = "assistant";
    }
    bHasParts = bf__jscan_obj_get(stContentItem, "parts", &stPartsSlice);

    if (u32C > 0u)
    {
      iRc = bf_jbuf_append_c(pstOut, ',');
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, "{\"role\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_json_str(pstOut, pcAnthRole);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, ",\"content\":[");
    }
    for (u32P = 0u; (DM_OK == iRc) && (DM_TRUE == bHasParts) && (u32P < 128u); u32P++)
    {
      bf_proxy_json_slice_st stPartSlice;
      if (DM_FALSE == bf__jscan_arr_get(stPartsSlice, u32P, &stPartSlice))
      {
        break;
      }
      iRc = bridge__g2a_emit_part(pstOut, pstRoot, u32C, u32P, stPartSlice, pu32ToolAutoID,
                                  &u32Emitted);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, "]}");
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_c(pstOut, ']');
  }
  return iRc;
}

static int bridge__g2a_emit_tools(dm_io bf_jbuf_st *pstOut, dm_in const dm_json_val_t *pstRoot,
                                  dm_in bf_proxy_json_slice_st stRootSlice)
{
  bf_proxy_json_slice_st stToolsSlice;
  bf_proxy_json_slice_st stTool0;
  bf_proxy_json_slice_st stDeclsSlice;
  uint32 u32F = 0u;
  int iRc = DM_OK;

  if ((DM_FALSE == bf__jscan_obj_get(stRootSlice, "tools", &stToolsSlice)) ||
      (NULL == dm_json_str(pstRoot, "/tools/0/functionDeclarations/0/name", NULL)) ||
      (DM_FALSE == bf__jscan_arr_get(stToolsSlice, 0u, &stTool0)) ||
      (DM_FALSE == bf__jscan_obj_get(stTool0, "functionDeclarations", &stDeclsSlice)))
  {
    return DM_OK;
  }

  iRc = bf_jbuf_append_s(pstOut, ",\"tools\":[");
  for (u32F = 0u; (DM_OK == iRc) && (u32F < 64u); u32F++)
  {
    char acPtr[96];
    const char *pcName = NULL;
    const char *pcDesc = NULL;
    bf_proxy_json_slice_st stDeclItem;
    bf_proxy_json_slice_st stParams;

    (void)snprintf(acPtr, sizeof(acPtr), "/tools/0/functionDeclarations/%u/name", u32F);
    pcName = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcName)
    {
      break;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "/tools/0/functionDeclarations/%u/description", u32F);
    pcDesc = dm_json_str(pstRoot, acPtr, "");
    if (u32F > 0u)
    {
      iRc = bf_jbuf_append_c(pstOut, ',');
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, "{\"name\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_json_str(pstOut, pcName);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, ",\"description\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_json_str(pstOut, pcDesc);
    }
    if ((DM_OK == iRc) && (DM_TRUE == bf__jscan_arr_get(stDeclsSlice, u32F, &stDeclItem)) &&
        (DM_TRUE == bf__jscan_obj_get(stDeclItem, "parameters", &stParams)))
    {
      iRc = bf_jbuf_append_s(pstOut, ",\"input_schema\":");
      if (DM_OK == iRc)
      {
        iRc = bf_jbuf_append_n(pstOut, stParams.pcStart, stParams.uLen);
      }
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_c(pstOut, '}');
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_c(pstOut, ']');
  }
  return iRc;
}

static int bridge__req_g2a(dm_in const char *pcInPath, dm_in const dm_json_val_t *pstRoot,
                           dm_in bf_proxy_json_slice_st stRootSlice,
                           dm_in const char *pcModelMapJson, dm_out char *pcOutPath,
                           dm_in size_t uOutPathCap, dm_out char **ppcOutBody,
                           dm_out size_t *puOutLen, dm_out char *pcMappedModel,
                           dm_in size_t uModelCap)
{
  bf_jbuf_st stOut;
  char acInModel[128];
  char acMapped[128];
  bool_t bStream = DM_TRUE;
  int64 i64MaxTok = dm_json_int(pstRoot, "/generationConfig/maxOutputTokens", 4096);
  const char *pcSys0 = dm_json_str(pstRoot, "/systemInstruction/parts/0/text", NULL);
  uint32 u32ToolAutoID = 1u;
  int iRc = DM_OK;

  bridge__extract_gemini_model(pcInPath, acInModel, sizeof(acInModel), &bStream);
  if (DM_FALSE == bridge__is_valid_model_id(acInModel))
  {
    return DM_INVALID;
  }
  bridge__map_model(acInModel, pcModelMapJson, acMapped, sizeof(acMapped));
  if (DM_FALSE == bridge__is_valid_model_id(acMapped))
  {
    return DM_INVALID;
  }
  bf_str_copy(pcMappedModel, uModelCap, acMapped);
  bf_str_copy(pcOutPath, uOutPathCap, "/v1/messages");

  if (i64MaxTok <= 0)
  {
    i64MaxTok = 4096;
  }

  (void)bf_jbuf_init(&stOut, 0u, DM_MEM_TAG_SCENARIO);
  iRc = bf_jbuf_append_s(&stOut, "{\"model\":");
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_json_str(&stOut, acMapped);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, ",\"max_tokens\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_i64(&stOut, i64MaxTok);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stOut, (DM_TRUE == bStream) ? ",\"stream\":true" : ",\"stream\":false");
  }
  if ((DM_OK == iRc) && (NULL != pcSys0) && ('\0' != pcSys0[0]))
  {
    iRc = bf_jbuf_append_s(&stOut, ",\"system\":");
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_json_str(&stOut, pcSys0);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bridge__g2a_emit_contents(&stOut, pstRoot, stRootSlice, &u32ToolAutoID);
  }
  if (DM_OK == iRc)
  {
    iRc = bridge__g2a_emit_tools(&stOut, pstRoot, stRootSlice);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_c(&stOut, '}');
  }
  if (DM_OK != iRc)
  {
    bf_jbuf_fini(&stOut);
    return iRc;
  }

  *ppcOutBody = stOut.pcBuf;
  *puOutLen = stOut.uLen;
  return DM_OK;
}

int bf_proxy_bridge_req_translate(dm_in bf_proxy_bridge_mode_et eMode, dm_in const char *pcInPath,
                                  dm_in const char *pcInBody, dm_in size_t uInLen,
                                  dm_in const char *pcModelMapJson, dm_out char *pcOutPath,
                                  dm_in size_t uOutPathCap, dm_out char **ppcOutBody,
                                  dm_out size_t *puOutLen, dm_out char *pcMappedModel,
                                  dm_in size_t uModelCap)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  bf_proxy_json_slice_st stRootSlice;
  int iJsonErr = DM_OK;
  int iRc = DM_OK;

  if ((NULL == pcInBody) || (0u == uInLen) || (NULL == pcOutPath) || (0u == uOutPathCap) ||
      (NULL == ppcOutBody) || (NULL == puOutLen) || (NULL == pcMappedModel) || (0u == uModelCap))
  {
    return DM_INVALID;
  }
  *ppcOutBody = NULL;
  *puOutLen = 0u;
  pcOutPath[0] = '\0';
  pcMappedModel[0] = '\0';

  if (BF_PROXY_BRIDGE_NONE == eMode)
  {
    char *pcCopy = (char *)dm_malloc_tag(uInLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL == pcCopy)
    {
      return DM_ALLOC;
    }
    memcpy(pcCopy, pcInBody, uInLen);
    pcCopy[uInLen] = '\0';
    bf_str_copy(pcOutPath, uOutPathCap, (NULL != pcInPath) ? pcInPath : "/");
    *ppcOutBody = pcCopy;
    *puOutLen = uInLen;
    return DM_OK;
  }

  pstDoc = dm_json_read(pcInBody, uInLen, BF_PROXY_MAX_REQ_BODY_BYTES, &iJsonErr);
  if (NULL == pstDoc)
  {
    return (DM_OK != iJsonErr) ? iJsonErr : DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  stRootSlice.pcStart = pcInBody;
  stRootSlice.uLen = uInLen;

  if (BF_PROXY_BRIDGE_ANTHROPIC_TO_GEMINI == eMode)
  {
    iRc = bridge__req_a2g(pstRoot, stRootSlice, pcModelMapJson, pcOutPath, uOutPathCap, ppcOutBody,
                          puOutLen, pcMappedModel, uModelCap);
  }
  else if (BF_PROXY_BRIDGE_GEMINI_TO_ANTHROPIC == eMode)
  {
    iRc = bridge__req_g2a(pcInPath, pstRoot, stRootSlice, pcModelMapJson, pcOutPath, uOutPathCap,
                          ppcOutBody, puOutLen, pcMappedModel, uModelCap);
  }
  else
  {
    iRc = DM_INVALID;
  }

  dm_json_doc_free(pstDoc);
  return iRc;
}
