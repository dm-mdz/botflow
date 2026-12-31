/**
 ******************************************************************************
 * @file    bf_api_acp_mcp_ext.c
 * @brief   BF-525 / BF-526 外部 MCP 统一解析与跨引擎注入（标准 ACP + Codex）
 *          及中转池环境变量注入（含 opencode）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.mcp_ext"

#include "bf_api_acp_priv.h"
#include "svc/cua/bf_svc_cua_mgr.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm/crypto.h>
#include <dm/json.h>

#include <stdio.h>
#include <string.h>

/* ========================================================================== */
/* 1. 轻量 JSON 字符串/对象扫描辅助（兼容对象 {K:V} 与数组 [{name,value}]）   */
/* ========================================================================== */

static bool_t bf_acp__is_ws(dm_in char cCh)
{
  return ((' ' == cCh) || ('\t' == cCh) || ('\n' == cCh) || ('\r' == cCh)) ? DM_TRUE : DM_FALSE;
}

static size_t bf_acp__skip_ws(dm_in const char *pcS, dm_in size_t uPos, dm_in size_t uLen)
{
  while ((uPos < uLen) && (DM_TRUE == bf_acp__is_ws(pcS[uPos])))
  {
    uPos++;
  }
  return uPos;
}

static bool_t bf_acp__read_json_str_tok(dm_in const char *pcS, dm_in size_t uLen,
                                        dm_io size_t *puPos, dm_out char *pcOut, dm_in size_t uCap)
{
  size_t uP = (NULL != puPos) ? *puPos : 0u;
  size_t uW = 0u;

  if ((NULL == pcS) || (NULL == puPos) || (uP >= uLen) || ('"' != pcS[uP]))
  {
    return DM_FALSE;
  }
  uP++;
  while ((uP < uLen) && ('"' != pcS[uP]))
  {
    char cCh = pcS[uP++];
    if (('\\' == cCh) && (uP < uLen))
    {
      char cEsc = pcS[uP++];
      if ('n' == cEsc)
        cCh = '\n';
      else if ('r' == cEsc)
        cCh = '\r';
      else if ('t' == cEsc)
        cCh = '\t';
      else
        cCh = cEsc;
    }
    if ((NULL != pcOut) && (uCap > 1u) && (uW + 1u < uCap))
    {
      pcOut[uW++] = cCh;
    }
  }
  if ((uP >= uLen) || ('"' != pcS[uP]))
  {
    return DM_FALSE;
  }
  if ((NULL != pcOut) && (uCap > 0u))
  {
    pcOut[uW] = '\0';
  }
  *puPos = uP + 1u;
  return DM_TRUE;
}

static size_t bf_acp__skip_json_val(dm_in const char *pcS, dm_in size_t uPos, dm_in size_t uLen)
{
  int iDepth = 0;
  bool_t bInStr = DM_FALSE;

  uPos = bf_acp__skip_ws(pcS, uPos, uLen);
  if (uPos >= uLen)
  {
    return uLen;
  }
  if ('"' == pcS[uPos])
  {
    size_t uTmp = uPos;
    return (DM_TRUE == bf_acp__read_json_str_tok(pcS, uLen, &uTmp, NULL, 0u)) ? uTmp : uLen;
  }
  if (('{' != pcS[uPos]) && ('[' != pcS[uPos]))
  {
    while ((uPos < uLen) && (',' != pcS[uPos]) && ('}' != pcS[uPos]) && (']' != pcS[uPos]) &&
           (DM_FALSE == bf_acp__is_ws(pcS[uPos])))
    {
      uPos++;
    }
    return uPos;
  }
  while (uPos < uLen)
  {
    char cCh = pcS[uPos++];
    if (DM_TRUE == bInStr)
    {
      if (('\\' == cCh) && (uPos < uLen))
      {
        uPos++;
      }
      else if ('"' == cCh)
      {
        bInStr = DM_FALSE;
      }
      continue;
    }
    if ('"' == cCh)
    {
      bInStr = DM_TRUE;
    }
    else if (('{' == cCh) || ('[' == cCh))
    {
      iDepth++;
    }
    else if (('}' == cCh) || (']' == cCh))
    {
      iDepth--;
      if (iDepth <= 0)
      {
        return uPos;
      }
    }
  }
  return uLen;
}

static bool_t bf_acp__find_top_key_val(dm_in const char *pcJson, dm_in size_t uLen,
                                       dm_in const char *pcKey, dm_out size_t *puValPos)
{
  size_t uP = bf_acp__skip_ws(pcJson, 0u, uLen);

  if ((uP >= uLen) || ('{' != pcJson[uP]))
  {
    return DM_FALSE;
  }
  uP++;
  while (uP < uLen)
  {
    char acK[64];
    uP = bf_acp__skip_ws(pcJson, uP, uLen);
    if ((uP >= uLen) || ('}' == pcJson[uP]))
    {
      return DM_FALSE;
    }
    if (DM_FALSE == bf_acp__read_json_str_tok(pcJson, uLen, &uP, acK, sizeof(acK)))
    {
      return DM_FALSE;
    }
    uP = bf_acp__skip_ws(pcJson, uP, uLen);
    if ((uP >= uLen) || (':' != pcJson[uP]))
    {
      return DM_FALSE;
    }
    uP = bf_acp__skip_ws(pcJson, uP + 1u, uLen);
    if (0 == strcmp(acK, pcKey))
    {
      *puValPos = uP;
      return DM_TRUE;
    }
    uP = bf_acp__skip_json_val(pcJson, uP, uLen);
    uP = bf_acp__skip_ws(pcJson, uP, uLen);
    if ((uP < uLen) && (',' == pcJson[uP]))
    {
      uP++;
    }
  }
  return DM_FALSE;
}

static void bf_acp__parse_kv_field(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcSpecJson,
                                   dm_in const char *pcField, dm_out bf_acp_ext_mcp_kv_st *pastOut,
                                   dm_out uint32 *pu32Count)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;
  size_t uLen = 0u;
  size_t uPos = 0u;

  *pu32Count = 0u;
  for (u32I = 0u; u32I < BF_ACP_EXT_MCP_ARR_MAX; u32I++)
  {
    char acKPtr[80];
    char acVPtr[80];
    const char *pcK = NULL;
    const char *pcV = NULL;
    (void)snprintf(acKPtr, sizeof(acKPtr), "/%s/%u/name", pcField, (unsigned)u32I);
    (void)snprintf(acVPtr, sizeof(acVPtr), "/%s/%u/value", pcField, (unsigned)u32I);
    pcK = dm_json_str(pstRoot, acKPtr, NULL);
    if ((NULL == pcK) || ('\0' == pcK[0]))
    {
      break;
    }
    pcV = dm_json_str(pstRoot, acVPtr, "");
    bf_acp__copy_str(pastOut[u32Cnt].acKey, sizeof(pastOut[u32Cnt].acKey), pcK);
    bf_acp__copy_str(pastOut[u32Cnt].acVal, sizeof(pastOut[u32Cnt].acVal), pcV);
    u32Cnt++;
  }
  if (u32Cnt > 0u)
  {
    *pu32Count = u32Cnt;
    return;
  }
  uLen = (NULL != pcSpecJson) ? strlen(pcSpecJson) : 0u;
  if ((DM_FALSE == bf_acp__find_top_key_val(pcSpecJson, uLen, pcField, &uPos)) || (uPos >= uLen) ||
      ('{' != pcSpecJson[uPos]))
  {
    return;
  }
  uPos++;
  while ((uPos < uLen) && (u32Cnt < BF_ACP_EXT_MCP_ARR_MAX))
  {
    char acK[128];
    char acV[512];
    uPos = bf_acp__skip_ws(pcSpecJson, uPos, uLen);
    if ((uPos >= uLen) || ('}' == pcSpecJson[uPos]))
    {
      break;
    }
    if (DM_FALSE == bf_acp__read_json_str_tok(pcSpecJson, uLen, &uPos, acK, sizeof(acK)))
    {
      break;
    }
    uPos = bf_acp__skip_ws(pcSpecJson, uPos, uLen);
    if ((uPos >= uLen) || (':' != pcSpecJson[uPos]))
    {
      break;
    }
    uPos = bf_acp__skip_ws(pcSpecJson, uPos + 1u, uLen);
    if ((uPos < uLen) && ('"' == pcSpecJson[uPos]))
    {
      if (DM_TRUE == bf_acp__read_json_str_tok(pcSpecJson, uLen, &uPos, acV, sizeof(acV)))
      {
        if ('\0' != acK[0])
        {
          bf_acp__copy_str(pastOut[u32Cnt].acKey, sizeof(pastOut[u32Cnt].acKey), acK);
          bf_acp__copy_str(pastOut[u32Cnt].acVal, sizeof(pastOut[u32Cnt].acVal), acV);
          u32Cnt++;
        }
      }
      else
      {
        break;
      }
    }
    else
    {
      uPos = bf_acp__skip_json_val(pcSpecJson, uPos, uLen);
    }
    uPos = bf_acp__skip_ws(pcSpecJson, uPos, uLen);
    if ((uPos < uLen) && (',' == pcSpecJson[uPos]))
    {
      uPos++;
    }
  }
  *pu32Count = u32Cnt;
}

/* ========================================================================== */
/* 2. stdio 引号感知分词兜底与统一 spec_json 解析器                             */
/* ========================================================================== */

static void bf_acp__split_shell_cmd(dm_in const char *pcRaw, dm_out char *pcCmdOut,
                                    dm_in size_t uCmdCap,
                                    dm_out char aacArgs[BF_ACP_EXT_MCP_ARR_MAX][256],
                                    dm_out uint32 *pu32ArgCnt)
{
  const char *pcP = pcRaw;
  bool_t bGotCmd = DM_FALSE;

  *pu32ArgCnt = 0u;
  pcCmdOut[0] = '\0';
  if (NULL == pcP)
  {
    return;
  }
  while ('\0' != *pcP)
  {
    char acTok[256];
    size_t uW = 0u;
    char cQuote = '\0';

    while ((' ' == *pcP) || ('\t' == *pcP))
    {
      pcP++;
    }
    if ('\0' == *pcP)
    {
      break;
    }
    while ('\0' != *pcP)
    {
      char cCh = *pcP;
      if (('\0' == cQuote) && ((' ' == cCh) || ('\t' == cCh)))
      {
        break;
      }
      pcP++;
      if (('\0' == cQuote) && (('\'' == cCh) || ('"' == cCh)))
      {
        cQuote = cCh;
        continue;
      }
      if (('\0' != cQuote) && (cCh == cQuote))
      {
        cQuote = '\0';
        continue;
      }
      if (('\\' == cCh) && ('\'' != cQuote) && ('\0' != *pcP))
      {
        cCh = *pcP++;
      }
      if ((uW + 1u) < sizeof(acTok))
      {
        acTok[uW++] = cCh;
      }
    }
    acTok[uW] = '\0';
    if (DM_FALSE == bGotCmd)
    {
      bf_acp__copy_str(pcCmdOut, uCmdCap, acTok);
      bGotCmd = DM_TRUE;
    }
    else if (*pu32ArgCnt < BF_ACP_EXT_MCP_ARR_MAX)
    {
      bf_acp__copy_str(aacArgs[*pu32ArgCnt], sizeof(aacArgs[0]), acTok);
      (*pu32ArgCnt)++;
    }
  }
}

static bool_t bf_acp__looks_like_http_url(dm_in const char *pcS)
{
  return ((NULL != pcS) &&
          ((0 == strncmp(pcS, "http://", 7u)) || (0 == strncmp(pcS, "https://", 8u))))
             ? DM_TRUE
             : DM_FALSE;
}

bool_t bf_acp__parse_ext_mcp_spec(dm_in const bf_acct_asset_item_st *pstAsset,
                                  dm_out bf_acp_ext_mcp_spec_st *pstOut)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  const char *pcTrans = NULL;
  const char *pcUrl = NULL;
  const char *pcCmd = NULL;
  int iErr = DM_OK;
  uint32 u32I = 0u;

  if ((NULL == pstAsset) || (NULL == pstOut) || ('\0' == pstAsset->acName[0]) ||
      (0 == strcmp(pstAsset->acName, "botflow")))
  {
    return DM_FALSE;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  pstDoc = dm_json_read(pstAsset->acSpecJson, strlen(pstAsset->acSpecJson), 0u, &iErr);
  if (NULL == pstDoc)
  {
    return DM_FALSE;
  }
  pstR = dm_json_doc_root(pstDoc);
  if (DM_FALSE == dm_json_bool(pstR, "/enabled", DM_TRUE))
  {
    dm_json_doc_free(pstDoc);
    return DM_FALSE;
  }
  bf_acp__copy_str(pstOut->acName, sizeof(pstOut->acName), pstAsset->acName);
  pcTrans = dm_json_str(pstR, "/transport", NULL);
  if ((NULL == pcTrans) || ('\0' == pcTrans[0]))
  {
    pcTrans = dm_json_str(pstR, "/type", NULL);
  }
  pcUrl = dm_json_str(pstR, "/url", NULL);
  pcCmd = dm_json_str(pstR, "/command", NULL);

  if ((NULL != pcTrans) && ((0 == strcmp(pcTrans, "http")) || (0 == strcmp(pcTrans, "sse"))))
  {
    pstOut->bIsHttp = DM_TRUE;
    bf_acp__copy_str(pstOut->acTransport, sizeof(pstOut->acTransport), pcTrans);
    if (((NULL == pcUrl) || ('\0' == pcUrl[0])) && (DM_TRUE == bf_acp__looks_like_http_url(pcCmd)))
    {
      pcUrl = pcCmd;
    }
  }
  else if ((NULL != pcTrans) && (0 == strcmp(pcTrans, "stdio")))
  {
    pstOut->bIsHttp = DM_FALSE;
    bf_acp__copy_str(pstOut->acTransport, sizeof(pstOut->acTransport), "stdio");
  }
  else if ((NULL != pcUrl) && ('\0' != pcUrl[0]))
  {
    pstOut->bIsHttp = DM_TRUE;
    bf_acp__copy_str(pstOut->acTransport, sizeof(pstOut->acTransport), "http");
  }
  else if (DM_TRUE == bf_acp__looks_like_http_url(pcCmd))
  {
    pstOut->bIsHttp = DM_TRUE;
    bf_acp__copy_str(pstOut->acTransport, sizeof(pstOut->acTransport), "http");
    pcUrl = pcCmd;
  }
  else
  {
    pstOut->bIsHttp = DM_FALSE;
    bf_acp__copy_str(pstOut->acTransport, sizeof(pstOut->acTransport), "stdio");
  }

  if (DM_TRUE == pstOut->bIsHttp)
  {
    if ((NULL == pcUrl) || ('\0' == pcUrl[0]))
    {
      dm_json_doc_free(pstDoc);
      return DM_FALSE;
    }
    bf_acp__copy_str(pstOut->acUrl, sizeof(pstOut->acUrl), pcUrl);
    bf_acp__parse_kv_field(pstR, pstAsset->acSpecJson, "headers", pstOut->astHeaders,
                           &pstOut->u32HeaderCount);
    dm_json_doc_free(pstDoc);
    return DM_TRUE;
  }

  if ((NULL == pcCmd) || ('\0' == pcCmd[0]))
  {
    dm_json_doc_free(pstDoc);
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_EXT_MCP_ARR_MAX; u32I++)
  {
    char acPtr[48];
    const char *pcArg = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/args/%u", (unsigned)u32I);
    pcArg = dm_json_str(pstR, acPtr, NULL);
    if (NULL == pcArg)
    {
      break;
    }
    bf_acp__copy_str(pstOut->aacArgs[pstOut->u32ArgCount], sizeof(pstOut->aacArgs[0]), pcArg);
    pstOut->u32ArgCount++;
  }
  if ((0u == pstOut->u32ArgCount) &&
      ((NULL != strchr(pcCmd, ' ')) || (NULL != strchr(pcCmd, '\t'))))
  {
    bf_acp__split_shell_cmd(pcCmd, pstOut->acCommand, sizeof(pstOut->acCommand), pstOut->aacArgs,
                            &pstOut->u32ArgCount);
  }
  else
  {
    bf_acp__copy_str(pstOut->acCommand, sizeof(pstOut->acCommand), pcCmd);
  }
  bf_acp__parse_kv_field(pstR, pstAsset->acSpecJson, "env", pstOut->astEnv, &pstOut->u32EnvCount);
  dm_json_doc_free(pstDoc);
  return ('\0' != pstOut->acCommand[0]) ? DM_TRUE : DM_FALSE;
}

/* ========================================================================== */
/* 3. 序列化辅助：标准 ACP mcpServers[] 与 Codex config.mcp_servers{}          */
/* ========================================================================== */

static int bf_acp__append_kv_nv_array(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                      dm_in const bf_acp_ext_mcp_kv_st *pastKvs,
                                      dm_in uint32 u32Cnt)
{
  uint32 u32I = 0u;
  int iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "[");

  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Cnt); u32I++)
  {
    if (u32I > 0u)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "{\"name\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pastKvs[u32I].acKey);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"value\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pastKvs[u32I].acVal);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "}");
  }
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "]");
  return iRc;
}

static int bf_acp__append_kv_obj(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                 dm_in const bf_acp_ext_mcp_kv_st *pastKvs, dm_in uint32 u32Cnt)
{
  uint32 u32I = 0u;
  int iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "{");

  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Cnt); u32I++)
  {
    if (u32I > 0u)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pastKvs[u32I].acKey);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pastKvs[u32I].acVal);
  }
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "}");
  return iRc;
}

static int bf_acp__append_args_arr(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                   dm_in const char aacArgs[BF_ACP_EXT_MCP_ARR_MAX][256],
                                   dm_in uint32 u32Cnt)
{
  uint32 u32I = 0u;
  int iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "[");

  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Cnt); u32I++)
  {
    if (u32I > 0u)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, aacArgs[u32I]);
  }
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "]");
  return iRc;
}

static int bf_acp__emit_one_acp_ext(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                    dm_in const bf_acp_ext_mcp_spec_st *pstSp)
{
  int iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "{\"name\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstSp->acName);
  if (DM_TRUE == pstSp->bIsHttp)
  {
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"type\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstSp->acTransport);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"url\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstSp->acUrl);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"headers\":");
    if (DM_OK == iRc)
      iRc = bf_acp__append_kv_nv_array(ppcBuf, puLen, puCap, pstSp->astHeaders,
                                       pstSp->u32HeaderCount);
  }
  else
  {
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"command\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstSp->acCommand);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"args\":");
    if (DM_OK == iRc)
      iRc = bf_acp__append_args_arr(ppcBuf, puLen, puCap, pstSp->aacArgs, pstSp->u32ArgCount);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"env\":");
    if (DM_OK == iRc)
      iRc = bf_acp__append_kv_nv_array(ppcBuf, puLen, puCap, pstSp->astEnv, pstSp->u32EnvCount);
  }
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "}");
  return iRc;
}

static int bf_acp__emit_one_codex_ext(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                      dm_in const bf_acp_ext_mcp_spec_st *pstSp)
{
  int iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstSp->acName);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ":{");
  if (DM_TRUE == pstSp->bIsHttp)
  {
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "\"url\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstSp->acUrl);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"http_headers\":");
    if (DM_OK == iRc)
      iRc = bf_acp__append_kv_obj(ppcBuf, puLen, puCap, pstSp->astHeaders, pstSp->u32HeaderCount);
  }
  else
  {
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "\"command\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstSp->acCommand);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"args\":");
    if (DM_OK == iRc)
      iRc = bf_acp__append_args_arr(ppcBuf, puLen, puCap, pstSp->aacArgs, pstSp->u32ArgCount);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"env\":");
    if (DM_OK == iRc)
      iRc = bf_acp__append_kv_obj(ppcBuf, puLen, puCap, pstSp->astEnv, pstSp->u32EnvCount);
  }
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "}");
  return iRc;
}

static int bf_acp__maybe_inject_cua_mcp(dm_io char **ppcBuf, dm_io size_t *puLen,
                                        dm_io size_t *puCap, dm_in const bf_acp_slot_st *pstSlot,
                                        dm_in bool_t bCodexFmt, dm_io uint32 *pu32Emitted)
{
  bf_cua_resolve_info_st stCua;
  bf_acp_ext_mcp_spec_st stSp;
  int iRc = DM_OK;

  if (DM_FALSE == bf_acp__mcp_profile_allows_asset(pstSlot, NULL, "cua-driver"))
  {
    return DM_OK;
  }
  memset(&stCua, 0, sizeof(stCua));
  if ((DM_OK != bf_svc_cua_resolve(&stCua)) || (DM_FALSE == stCua.bInstalled) ||
      ('\0' == stCua.acPath[0]))
  {
    return DM_OK;
  }
  memset(&stSp, 0, sizeof(stSp));
  bf_acp__copy_str(stSp.acName, sizeof(stSp.acName), "cua-driver");
  bf_acp__copy_str(stSp.acTransport, sizeof(stSp.acTransport), "stdio");
  bf_acp__copy_str(stSp.acCommand, sizeof(stSp.acCommand), stCua.acPath);
  if (*pu32Emitted > 0u)
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
  }
  if (DM_OK == iRc)
  {
    iRc = (DM_TRUE == bCodexFmt) ? bf_acp__emit_one_codex_ext(ppcBuf, puLen, puCap, &stSp)
                                 : bf_acp__emit_one_acp_ext(ppcBuf, puLen, puCap, &stSp);
  }
  if (DM_OK == iRc)
  {
    (*pu32Emitted)++;
  }
  return iRc;
}

static int bf_acp__append_decl_mcp_common(dm_io char **ppcBuf, dm_io size_t *puLen,
                                          dm_io size_t *puCap, dm_in const bf_acp_slot_st *pstSlot,
                                          dm_in bool_t bCodexFmt, dm_io uint32 *pu32Emitted)
{
  bf_acp_ext_mcp_spec_st *pastSpecs = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  pastSpecs = (bf_acp_ext_mcp_spec_st *)dm_calloc_tag(
      BF_ACP_EXT_MCP_MAX, sizeof(bf_acp_ext_mcp_spec_st), DM_MEM_TAG_SCENARIO);
  if (NULL == pastSpecs)
  {
    return DM_ALLOC;
  }
  iRc = bf_acp__mcp_bind_resolve_ext_specs(pstSlot, pastSpecs, BF_ACP_EXT_MCP_MAX, &u32Cnt);
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Cnt); u32I++)
  {
    if (*pu32Emitted > 0u)
    {
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
    }
    if (DM_OK == iRc)
    {
      iRc = (DM_TRUE == bCodexFmt)
                ? bf_acp__emit_one_codex_ext(ppcBuf, puLen, puCap, &pastSpecs[u32I])
                : bf_acp__emit_one_acp_ext(ppcBuf, puLen, puCap, &pastSpecs[u32I]);
    }
    if (DM_OK == iRc)
    {
      (*pu32Emitted)++;
    }
    dm_crypto_zero(&pastSpecs[u32I], sizeof(pastSpecs[0]));
  }
  dm_crypto_zero(pastSpecs, BF_ACP_EXT_MCP_MAX * sizeof(bf_acp_ext_mcp_spec_st));
  dm_free_tag(pastSpecs);
  return iRc;
}

int bf_acp__append_ext_mcp_acp(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                               dm_in const bf_acp_slot_st *pstSlot, dm_io uint32 *pu32Emitted)
{
  bf_acct_asset_item_st *pastExt = NULL;
  bf_acp_ext_mcp_spec_st *pstSpec = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  bool_t bHasCua = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstSlot) || (pstSlot->i64ProjID <= 0) || (pstSlot->i64BotID <= 0) ||
      (NULL == pu32Emitted))
  {
    return DM_OK;
  }
  if (DM_TRUE == bf_acp__mcp_bind_has_declarative(pstSlot))
  {
    return bf_acp__append_decl_mcp_common(ppcBuf, puLen, puCap, pstSlot, DM_FALSE, pu32Emitted);
  }
  pastExt = (bf_acct_asset_item_st *)dm_calloc_tag(
      BF_ACP_EXT_MCP_MAX, sizeof(bf_acct_asset_item_st), DM_MEM_TAG_SCENARIO);
  pstSpec = (bf_acp_ext_mcp_spec_st *)dm_calloc_tag(1u, sizeof(*pstSpec), DM_MEM_TAG_SCENARIO);
  if ((NULL != pastExt) && (NULL != pstSpec))
  {
    u32Cnt = catalog_mcp_assets_for_bot(pstSlot->i64ProjID, pstSlot->i64BotID, pastExt,
                                        BF_ACP_EXT_MCP_MAX);
    for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Cnt); u32I++)
    {
      if ((DM_FALSE == bf_acp__parse_ext_mcp_spec(&pastExt[u32I], pstSpec)) ||
          (DM_FALSE == bf_acp__mcp_profile_allows_asset(pstSlot, &pastExt[u32I], pstSpec->acName)))
      {
        dm_crypto_zero(pstSpec, sizeof(*pstSpec));
        continue;
      }
      if (0 == strcmp(pstSpec->acName, "cua-driver"))
      {
        bHasCua = DM_TRUE;
      }
      if (*pu32Emitted > 0u)
      {
        iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
      }
      if (DM_OK == iRc)
      {
        iRc = bf_acp__emit_one_acp_ext(ppcBuf, puLen, puCap, pstSpec);
      }
      if (DM_OK == iRc)
      {
        (*pu32Emitted)++;
      }
      dm_crypto_zero(pstSpec, sizeof(*pstSpec));
    }
  }
  if ((DM_OK == iRc) && (DM_FALSE == bHasCua))
  {
    iRc = bf_acp__maybe_inject_cua_mcp(ppcBuf, puLen, puCap, pstSlot, DM_FALSE, pu32Emitted);
  }
  if (NULL != pstSpec)
  {
    dm_crypto_zero(pstSpec, sizeof(*pstSpec));
    dm_free_tag(pstSpec);
  }
  if (NULL != pastExt)
  {
    dm_crypto_zero(pastExt, BF_ACP_EXT_MCP_MAX * sizeof(bf_acct_asset_item_st));
    dm_free_tag(pastExt);
  }
  return iRc;
}

int bf_acp__append_ext_mcp_codex(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                 dm_in const bf_acp_slot_st *pstSlot, dm_io uint32 *pu32Emitted)
{
  bf_acct_asset_item_st *pastExt = NULL;
  bf_acp_ext_mcp_spec_st *pstSpec = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  bool_t bHasCua = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstSlot) || (pstSlot->i64ProjID <= 0) || (pstSlot->i64BotID <= 0) ||
      (NULL == pu32Emitted))
  {
    return DM_OK;
  }
  if (DM_TRUE == bf_acp__mcp_bind_has_declarative(pstSlot))
  {
    return bf_acp__append_decl_mcp_common(ppcBuf, puLen, puCap, pstSlot, DM_TRUE, pu32Emitted);
  }
  pastExt = (bf_acct_asset_item_st *)dm_calloc_tag(
      BF_ACP_EXT_MCP_MAX, sizeof(bf_acct_asset_item_st), DM_MEM_TAG_SCENARIO);
  pstSpec = (bf_acp_ext_mcp_spec_st *)dm_calloc_tag(1u, sizeof(*pstSpec), DM_MEM_TAG_SCENARIO);
  if ((NULL != pastExt) && (NULL != pstSpec))
  {
    u32Cnt = catalog_mcp_assets_for_bot(pstSlot->i64ProjID, pstSlot->i64BotID, pastExt,
                                        BF_ACP_EXT_MCP_MAX);
    for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Cnt); u32I++)
    {
      if ((DM_FALSE == bf_acp__parse_ext_mcp_spec(&pastExt[u32I], pstSpec)) ||
          (DM_FALSE == bf_acp__mcp_profile_allows_asset(pstSlot, &pastExt[u32I], pstSpec->acName)))
      {
        dm_crypto_zero(pstSpec, sizeof(*pstSpec));
        continue;
      }
      if (0 == strcmp(pstSpec->acName, "cua-driver"))
      {
        bHasCua = DM_TRUE;
      }
      if (*pu32Emitted > 0u)
      {
        iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
      }
      if (DM_OK == iRc)
      {
        iRc = bf_acp__emit_one_codex_ext(ppcBuf, puLen, puCap, pstSpec);
      }
      if (DM_OK == iRc)
      {
        (*pu32Emitted)++;
      }
      dm_crypto_zero(pstSpec, sizeof(*pstSpec));
    }
  }
  if ((DM_OK == iRc) && (DM_FALSE == bHasCua))
  {
    iRc = bf_acp__maybe_inject_cua_mcp(ppcBuf, puLen, puCap, pstSlot, DM_TRUE, pu32Emitted);
  }
  if (NULL != pstSpec)
  {
    dm_crypto_zero(pstSpec, sizeof(*pstSpec));
    dm_free_tag(pstSpec);
  }
  if (NULL != pastExt)
  {
    dm_crypto_zero(pastExt, BF_ACP_EXT_MCP_MAX * sizeof(bf_acct_asset_item_st));
    dm_free_tag(pastExt);
  }
  return iRc;
}

/* ========================================================================== */
/* 4. 出站代理 + 中转池环境变量注入（8 厂商前缀路由 + OpenCode 动态合并 BF-794）*/
/* ========================================================================== */

void bf_acp__append_proxy_env(dm_in const char *pcProxyUrl, dm_in const char *pcNoProxy,
                              dm_io char aacProxyEnv[8][800], dm_io const char **ppcEnv,
                              dm_io uint32 *pu32Cnt)
{
  static const char *const s_apcKeys[6] = {"HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY",
                                           "http_proxy", "https_proxy", "all_proxy"};
  uint32 u32I = 0u;

  if ((NULL == pcProxyUrl) || ('\0' == pcProxyUrl[0]) || (NULL == ppcEnv) || (NULL == pu32Cnt))
  {
    return;
  }
  for (u32I = 0u; u32I < 6u; u32I++)
  {
    (void)snprintf(aacProxyEnv[u32I], sizeof(aacProxyEnv[0]), "%s=%s", s_apcKeys[u32I], pcProxyUrl);
    ppcEnv[(*pu32Cnt)++] = aacProxyEnv[u32I];
  }
  if ((NULL != pcNoProxy) && ('\0' != pcNoProxy[0]))
  {
    (void)snprintf(aacProxyEnv[6], sizeof(aacProxyEnv[0]), "NO_PROXY=%s", pcNoProxy);
    (void)snprintf(aacProxyEnv[7], sizeof(aacProxyEnv[0]), "no_proxy=%s", pcNoProxy);
    ppcEnv[(*pu32Cnt)++] = aacProxyEnv[6];
    ppcEnv[(*pu32Cnt)++] = aacProxyEnv[7];
  }
}

void bf_acp__append_relay_env(dm_in const char *pcVendor, dm_in const char *pcModelOpt,
                              dm_in const char *pcBaseUrl, dm_in const char *pcTok,
                              dm_io char aacBufs[BF_ACP_RELAY_ENV_MAX][640],
                              dm_io const char **ppcEnv, dm_io uint32 *pu32Cnt)
{
  uint32 u32Idx = 0u;
  const char *pcModel = ((NULL != pcModelOpt) && ('\0' != pcModelOpt[0])) ? pcModelOpt : NULL;

  if ((NULL == pcVendor) || (NULL == pcBaseUrl) || (NULL == pcTok) || (NULL == pu32Cnt))
  {
    return;
  }
  if (0 == strcmp(pcVendor, "claude"))
  {
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "ANTHROPIC_BASE_URL=%s/r/anthropic",
                   pcBaseUrl);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "ANTHROPIC_API_KEY=%s", pcTok);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "ANTHROPIC_AUTH_TOKEN=%s", pcTok);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
  }
  else if (0 == strcmp(pcVendor, "codex"))
  {
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "OPENAI_BASE_URL=%s/r/openai/v1",
                   pcBaseUrl);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "OPENAI_API_KEY=%s", pcTok);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
  }
  else if ((0 == strcmp(pcVendor, "gemini")) || (0 == strcmp(pcVendor, "agy")))
  {
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "GOOGLE_GEMINI_BASE_URL=%s", pcBaseUrl);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "GEMINI_API_KEY=%s", pcTok);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
  }
  else if (0 == strcmp(pcVendor, "deepseek"))
  {
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "DEEPSEEK_BASE_URL=%s", pcBaseUrl);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "OPENAI_BASE_URL=%s/r/openai/v1",
                   pcBaseUrl);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "DEEPSEEK_API_KEY=%s", pcTok);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "OPENAI_API_KEY=%s", pcTok);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
  }
  else if (0 == strcmp(pcVendor, "opencode"))
  {
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "OPENAI_BASE_URL=%s/r/openai/v1",
                   pcBaseUrl);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "OPENAI_API_KEY=%s", pcTok);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "ANTHROPIC_BASE_URL=%s/r/anthropic",
                   pcBaseUrl);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "ANTHROPIC_API_KEY=%s", pcTok);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
  }
  else if (0 == strcmp(pcVendor, "qwen"))
  {
    const char *pcQwenModel = (NULL != pcModel) ? pcModel : "qwen3.8-max";
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "OPENAI_BASE_URL=%s/r/qwen/v1", pcBaseUrl);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "OPENAI_API_KEY=%s", pcTok);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "DASHSCOPE_API_KEY=%s", pcTok);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "OPENAI_MODEL=%s", pcQwenModel);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
  }
  else if (0 == strcmp(pcVendor, "kimi"))
  {
    const char *pcKimiModel = (NULL != pcModel) ? pcModel : "kimi-k3.1-pro";
    /* BF-794 R2 F2: real kimi 2.11.0 applyEnvModelConfig reads KIMI_MODEL_* */
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "KIMI_MODEL_BASE_URL=%s/r/kimi/v1",
                   pcBaseUrl);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "KIMI_MODEL_API_KEY=%s", pcTok);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "KIMI_MODEL_NAME=%s", pcKimiModel);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "KIMI_MODEL_PROVIDER_TYPE=kimi");
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    /* Retain legacy env vars for older/compat wrappers */
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "KIMI_BASE_URL=%s/r/kimi/v1", pcBaseUrl);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "KIMI_API_KEY=%s", pcTok);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "MOONSHOT_API_KEY=%s", pcTok);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "OPENAI_BASE_URL=%s/r/kimi/v1", pcBaseUrl);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
    (void)snprintf(aacBufs[u32Idx], sizeof(aacBufs[0]), "OPENAI_API_KEY=%s", pcTok);
    ppcEnv[(*pu32Cnt)++] = aacBufs[u32Idx++];
  }
}

void bf_acp__append_relay_spawn_args(dm_in const char *pcVendor, dm_in bool_t bHasRelay,
                                     dm_io bf_acp_spawn_cmd_st *pstSpawnCmd)
{
  uint32 u32I = 0u;

  if ((DM_TRUE != bHasRelay) || (NULL == pcVendor) || (NULL == pstSpawnCmd) ||
      (0 != strcmp(pcVendor, "qwen")))
  {
    return;
  }
  for (u32I = 0u; u32I < pstSpawnCmd->u32ArgCount; u32I++)
  {
    if ((NULL != pstSpawnCmd->apcArgs[u32I]) &&
        (0 == strncmp(pstSpawnCmd->apcArgs[u32I], "--auth-type", 11u)))
    {
      return;
    }
  }
  if (pstSpawnCmd->u32ArgCount < (BF_ACP_CMD_ARGS_MAX + 2u))
  {
    pstSpawnCmd->apcArgs[pstSpawnCmd->u32ArgCount++] = "--auth-type=openai";
    pstSpawnCmd->apcArgs[pstSpawnCmd->u32ArgCount] = NULL;
  }
}

char *bf_acp__build_opencode_cfg_env(dm_in const char *pcVendor, dm_in bool_t bRestrictSubagents,
                                     dm_in bf_acp_opencode_cfg_fn pfBuilder, dm_io void *pvUser,
                                     dm_out size_t *puBufCapOut)
{
  const char *pcPrefix = "OPENCODE_CONFIG_CONTENT=";
  size_t uPrefixLen = 24u;
  size_t uAllocCap = BF_ACP_OPENCODE_ENV_MAX + 1u;
  size_t uJsonCap = (BF_ACP_OPENCODE_ENV_MAX - uPrefixLen) + 1u;
  char *pcJsonBuf = NULL;
  char *pcEnvBuf = NULL;
  const char *pcJson = NULL;
  size_t uJsonLen = 0u;

  if (NULL != puBufCapOut)
  {
    *puBufCapOut = 0u;
  }
  if ((NULL == pcVendor) || (0 != strcmp(pcVendor, "opencode")) || (NULL == pfBuilder))
  {
    return NULL;
  }
  pcJsonBuf = (char *)dm_calloc_tag(1u, uAllocCap, DM_MEM_TAG_SCENARIO);
  pcEnvBuf = (char *)dm_calloc_tag(1u, uAllocCap, DM_MEM_TAG_SCENARIO);
  if ((NULL == pcJsonBuf) || (NULL == pcEnvBuf))
  {
    bf_acp__free_opencode_cfg_env(&pcJsonBuf, uAllocCap);
    bf_acp__free_opencode_cfg_env(&pcEnvBuf, uAllocCap);
    return NULL;
  }
  if (DM_TRUE == pfBuilder(bRestrictSubagents, pcJsonBuf, uJsonCap, pvUser))
  {
    pcJson = (0 == strncmp(pcJsonBuf, pcPrefix, uPrefixLen)) ? (pcJsonBuf + uPrefixLen) : pcJsonBuf;
    uJsonLen = strlen(pcJson);
    if ((uJsonLen >= 2u) && ('{' == pcJson[0]) && ('}' == pcJson[uJsonLen - 1u]) &&
        ((uPrefixLen + uJsonLen) <= BF_ACP_OPENCODE_ENV_MAX) && (NULL == strchr(pcJson, '\r')) &&
        (NULL == strchr(pcJson, '\n')))
    {
      memcpy(pcEnvBuf, pcPrefix, uPrefixLen);
      memcpy(pcEnvBuf + uPrefixLen, pcJson, uJsonLen);
      pcEnvBuf[uPrefixLen + uJsonLen] = '\0';
      bf_acp__free_opencode_cfg_env(&pcJsonBuf, uAllocCap);
      if (NULL != puBufCapOut)
      {
        *puBufCapOut = uAllocCap;
      }
      return pcEnvBuf;
    }
  }
  bf_acp__free_opencode_cfg_env(&pcJsonBuf, uAllocCap);
  bf_acp__free_opencode_cfg_env(&pcEnvBuf, uAllocCap);
  return NULL;
}

void bf_acp__free_opencode_cfg_env(dm_io char **ppcEnvBuf, dm_in size_t uBufCap)
{
  if ((NULL == ppcEnvBuf) || (NULL == *ppcEnvBuf))
  {
    return;
  }
  if (uBufCap > 0u)
  {
    dm_crypto_zero(*ppcEnvBuf, uBufCap);
  }
  dm_free_tag(*ppcEnvBuf);
  *ppcEnvBuf = NULL;
}
