/**
 ******************************************************************************
 * @file    bf_api_mcp_browser.c
 * @brief   BF-487 MCP botflow_browser_cdp 真桥接桌面内置浏览器宿主实现：
 *          - 强制 URL ACL / 双锁校验（Page.navigate 自动提取 params.url 防绕过）；
 *          - 通过 stOpt.pfBrowserCdp 真桥接 Electron 宿主（DM_ROLE_SHELL + 5s 默认超时）；
 *          - 静态代次槽位表防护客户端中途断连误写新连接，0 假回 {ok:true}。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.mcp.browser"

#include "bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/tool/bf_biz_tool_output_filter.h"
#include "svc/push/bf_dfx_log.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define BF_MCP_CDP_WAIT_MAX 64u

typedef struct bf_mcp_cdp_wait
{
  bool_t bUsed;
  bool_t bConnClosed;
  uint32 u32Gen;
  dm_conn_id_t u64ConnID;
  int64 i64ProjID;
  int64 i64BotID;
  uint64 u64StartMonoMs;
  char acMethod[64];
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
} bf_mcp_cdp_wait_st;

static bf_mcp_cdp_wait_st g_astMcpCdpWaits[BF_MCP_CDP_WAIT_MAX];
static uint32 g_u32McpCdpGen = 1u;

void bf_mcp__cdp_waits_clear(void)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_MCP_CDP_WAIT_MAX; u32I++)
  {
    uint32 u32NextGen = g_astMcpCdpWaits[u32I].u32Gen + 1u;
    memset(&g_astMcpCdpWaits[u32I], 0, sizeof(g_astMcpCdpWaits[u32I]));
    g_astMcpCdpWaits[u32I].u32Gen = u32NextGen;
  }
}

void bf_mcp__cdp_waits_drop_conn(dm_in dm_conn_id_t u64ConnID)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_MCP_CDP_WAIT_MAX; u32I++)
  {
    if ((DM_TRUE == g_astMcpCdpWaits[u32I].bUsed) &&
        (g_astMcpCdpWaits[u32I].u64ConnID == u64ConnID))
    {
      g_astMcpCdpWaits[u32I].bConnClosed = DM_TRUE;
    }
  }
}

static size_t bf_mcp__json_skip_str(dm_in const char *pcJson, dm_in size_t uLen, dm_in size_t uPos)
{
  uPos++;
  while (uPos < uLen)
  {
    if ('\\' == pcJson[uPos])
    {
      uPos += 2u;
      continue;
    }
    if ('"' == pcJson[uPos])
    {
      return uPos + 1u;
    }
    uPos++;
  }
  return uLen + 1u;
}

static size_t bf_mcp__json_skip_val(dm_in const char *pcJson, dm_in size_t uLen, dm_in size_t uPos)
{
  int iDepth = 0;

  if (uPos >= uLen)
  {
    return uLen + 1u;
  }
  if ('"' == pcJson[uPos])
  {
    return bf_mcp__json_skip_str(pcJson, uLen, uPos);
  }
  if (('{' != pcJson[uPos]) && ('[' != pcJson[uPos]))
  {
    while ((uPos < uLen) && (',' != pcJson[uPos]) && ('}' != pcJson[uPos]) &&
           (']' != pcJson[uPos]) && (0 == isspace((unsigned char)pcJson[uPos])))
    {
      uPos++;
    }
    return uPos;
  }
  while (uPos < uLen)
  {
    char cCh = pcJson[uPos];
    if ('"' == cCh)
    {
      uPos = bf_mcp__json_skip_str(pcJson, uLen, uPos);
      if (uPos > uLen)
      {
        return uLen + 1u;
      }
      continue;
    }
    if (('{' == cCh) || ('[' == cCh))
    {
      iDepth++;
    }
    else if (('}' == cCh) || (']' == cCh))
    {
      iDepth--;
      if (0 == iDepth)
      {
        return uPos + 1u;
      }
    }
    uPos++;
  }
  return uLen + 1u;
}

static bool_t bf_mcp__json_extract_obj_key(dm_in const char *pcJson, dm_in size_t uLen,
                                           dm_in const char *pcKey, dm_out const char **ppcOut,
                                           dm_out size_t *puOutLen)
{
  size_t uPos = 0u;
  size_t uWantLen = strlen(pcKey);

  if ((NULL == pcJson) || (0u == uLen))
  {
    return DM_FALSE;
  }
  while ((uPos < uLen) && (0 != isspace((unsigned char)pcJson[uPos])))
  {
    uPos++;
  }
  if ((uPos >= uLen) || ('{' != pcJson[uPos]))
  {
    return DM_FALSE;
  }
  uPos++;
  while (uPos < uLen)
  {
    size_t uKeyStart = 0u;
    size_t uKeyEnd = 0u;
    size_t uValStart = 0u;
    size_t uValEnd = 0u;
    bool_t bMatch = DM_FALSE;

    while ((uPos < uLen) && ((0 != isspace((unsigned char)pcJson[uPos])) || (',' == pcJson[uPos])))
    {
      uPos++;
    }
    if ((uPos >= uLen) || ('}' == pcJson[uPos]) || ('"' != pcJson[uPos]))
    {
      return DM_FALSE;
    }
    uKeyStart = uPos + 1u;
    uKeyEnd = bf_mcp__json_skip_str(pcJson, uLen, uPos);
    if (uKeyEnd > uLen)
    {
      return DM_FALSE;
    }
    bMatch = (((uKeyEnd - 1u - uKeyStart) == uWantLen) &&
              (0 == memcmp(pcJson + uKeyStart, pcKey, uWantLen)))
                 ? DM_TRUE
                 : DM_FALSE;
    uPos = uKeyEnd;
    while ((uPos < uLen) && (0 != isspace((unsigned char)pcJson[uPos])))
    {
      uPos++;
    }
    if ((uPos >= uLen) || (':' != pcJson[uPos]))
    {
      return DM_FALSE;
    }
    uPos++;
    while ((uPos < uLen) && (0 != isspace((unsigned char)pcJson[uPos])))
    {
      uPos++;
    }
    uValStart = uPos;
    uValEnd = bf_mcp__json_skip_val(pcJson, uLen, uValStart);
    if (uValEnd > uLen)
    {
      return DM_FALSE;
    }
    if (DM_TRUE == bMatch)
    {
      if ('{' != pcJson[uValStart])
      {
        return DM_FALSE;
      }
      *ppcOut = pcJson + uValStart;
      *puOutLen = uValEnd - uValStart;
      return DM_TRUE;
    }
    uPos = uValEnd;
  }
  return DM_FALSE;
}

static char *bf_mcp__cdp_extract_params(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                        dm_in const dm_json_val_t *pstRoot)
{
  const char *pcP1 = NULL;
  size_t uL1 = 0u;
  const char *pcP2 = NULL;
  size_t uL2 = 0u;
  const char *pcP3 = NULL;
  size_t uL3 = 0u;
  const char *pcStr = NULL;
  char *pcCopy = NULL;

  if ((NULL != pstCtx->pcRawBody) && (pstCtx->uRawBodyLen > 0u) &&
      (DM_TRUE == bf_mcp__json_extract_obj_key(pstCtx->pcRawBody, pstCtx->uRawBodyLen, "params",
                                               &pcP1, &uL1)) &&
      (DM_TRUE == bf_mcp__json_extract_obj_key(pcP1, uL1, "arguments", &pcP2, &uL2)) &&
      (DM_TRUE == bf_mcp__json_extract_obj_key(pcP2, uL2, "params", &pcP3, &uL3)))
  {
    pcCopy = (char *)dm_malloc_tag(uL3 + 1u, BF_MEM_TAG_HTTP);
    if (NULL != pcCopy)
    {
      memcpy(pcCopy, pcP3, uL3);
      pcCopy[uL3] = '\0';
    }
    return pcCopy;
  }
  pcStr = dm_json_str(pstRoot, "/params/arguments/params_json", NULL);
  if ((NULL != pcStr) && ('\0' != pcStr[0]))
  {
    size_t uLen = strlen(pcStr);
    pcCopy = (char *)dm_malloc_tag(uLen + 1u, BF_MEM_TAG_HTTP);
    if (NULL != pcCopy)
    {
      memcpy(pcCopy, pcStr, uLen + 1u);
    }
    return pcCopy;
  }
  return NULL;
}

static void bf_mcp__cdp_map_err(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                                dm_out int *piHttpOut, dm_out char *pcMsgOut, dm_in size_t uMsgCap)
{
  if (DM_LINK_ERR_STATE == iRc)
  {
    *piHttpOut = 503;
    bf_str_copy(pcMsgOut, uMsgCap, "desktop browser host not connected (shell offline)");
    return;
  }
  if (DM_BUSY == iRc)
  {
    *piHttpOut = 429;
    bf_str_copy(pcMsgOut, uMsgCap, "too many pending browser CDP requests");
    return;
  }
  if (DM_TIMEOUT == iRc)
  {
    *piHttpOut = 504;
    bf_str_copy(pcMsgOut, uMsgCap, "desktop browser CDP timeout");
    return;
  }
  if ((BF_TOOL_E_ACL_DENIED == iRc) || (BF_TOOL_E_BROWSER_LOCKED == iRc) || (DM_PERM == iRc))
  {
    *piHttpOut = 403;
    bf_str_copy(pcMsgOut, uMsgCap, bf_errno_name(iRc));
    return;
  }
  if (DM_FAILD == iRc)
  {
    *piHttpOut = 200;
    bf_str_copy(pcMsgOut, uMsgCap, "desktop browser CDP failed");
    if ((NULL != pcRespJson) && (uRespLen > 0u))
    {
      int iJsonErr = DM_OK;
      dm_json_doc_t *pstDoc = dm_json_read(pcRespJson, uRespLen, 0u, &iJsonErr);
      if (NULL != pstDoc)
      {
        const char *pcErr = dm_json_str(dm_json_doc_root(pstDoc), "/error/message", NULL);
        if ((NULL != pcErr) && ('\0' != pcErr[0]))
        {
          bf_str_copy(pcMsgOut, uMsgCap, pcErr);
        }
        dm_json_doc_free(pstDoc);
      }
    }
    return;
  }
  *piHttpOut = bf_mcp__http_status_for_err(iRc);
  bf_str_copy(pcMsgOut, uMsgCap, bf_errno_name(iRc));
}

static void bf_mcp__on_cdp_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                                dm_io void *pvUser)
{
  uint32 u32Tok = (uint32)(uintptr_t)pvUser;
  uint32 u32Idx = u32Tok & 0xFFu;
  uint32 u32ExpectGen = (u32Tok >> 8u) & 0x00FFFFFFu;
  bf_mcp_cdp_wait_st stCopy;

  if ((u32Idx >= BF_MCP_CDP_WAIT_MAX) || (DM_TRUE != g_astMcpCdpWaits[u32Idx].bUsed) ||
      ((g_astMcpCdpWaits[u32Idx].u32Gen & 0x00FFFFFFu) != u32ExpectGen))
  {
    return;
  }
  stCopy = g_astMcpCdpWaits[u32Idx];
  memset(&g_astMcpCdpWaits[u32Idx], 0, sizeof(g_astMcpCdpWaits[u32Idx]));
  g_astMcpCdpWaits[u32Idx].u32Gen = stCopy.u32Gen + 1u;

  if (DM_TRUE == stCopy.bConnClosed)
  {
    bf_dfx_ctx_st stDfx = {.pcOp = "MCP_CDP_CONN_CLOSED",
                           .i64BotID = stCopy.i64BotID,
                           .i32Rc = iRc,
                           .i64Ms = (int64)(bf_mcp__now_mono_ms() - stCopy.u64StartMonoMs)};
    BF_DFX_WARN(&stDfx, "cdp_method=%s", stCopy.acMethod);
    return;
  }

  bf_mcp__set_active_dfx(stCopy.i64BotID, "tools/call", "botflow_browser_cdp",
                         stCopy.u64StartMonoMs);
  if (DM_OK == iRc)
  {
    if ((NULL != pcRespJson) && (uRespLen > 0u))
    {
      if (uRespLen > BF_TOOL_OUT_BYTE_THRESHOLD)
      {
        bf_tool_out_filter_req_st stFReq;
        bf_tool_out_filter_res_st stFRes;
        char *pcOut = NULL;
        size_t uOutLen = 0u;
        size_t uOutCap = 0u;
        char acMeta[256];
        int iB = DM_OK;
        memset(&stFReq, 0, sizeof(stFReq));
        memset(&stFRes, 0, sizeof(stFRes));
        stFReq.eKind = BF_TOOL_OUT_BROWSER_CDP;
        stFReq.i64ProjID = stCopy.i64ProjID;
        stFReq.i64BotID = stCopy.i64BotID;
        stFReq.pcToolName = "botflow_browser_cdp";
        stFReq.pcRaw = pcRespJson;
        stFReq.uRawLen = uRespLen;
        if ((DM_OK == bf_tool_output_filter_apply(&stFReq, &stFRes)) &&
            (DM_TRUE == stFRes.bFiltered) && (NULL != stFRes.pcFilteredText))
        {
          (void)snprintf(acMeta, sizeof(acMeta),
                         "{\"ok\":true,\"filtered\":true,\"total_bytes\":%zu,"
                         "\"omitted_bytes\":%zu,\"full_output_file\":",
                         stFRes.uTotalBytes, stFRes.uOmittedBytes);
          iB = bf_mcp__sb_append_cstr(&pcOut, &uOutLen, &uOutCap, acMeta);
          if (DM_OK == iB)
            iB = bf_mcp__sb_append_json_str(&pcOut, &uOutLen, &uOutCap, stFRes.acSpillPath);
          if (DM_OK == iB)
            iB = bf_mcp__sb_append_cstr(&pcOut, &uOutLen, &uOutCap, ",\"excerpt\":");
          if (DM_OK == iB)
            iB = bf_mcp__sb_append_json_str(&pcOut, &uOutLen, &uOutCap, stFRes.pcFilteredText);
          if (DM_OK == iB)
            iB = bf_mcp__sb_append_cstr(&pcOut, &uOutLen, &uOutCap, "}");
          bf_tool_output_filter_free(&stFRes);
          if ((DM_OK == iB) && (NULL != pcOut))
            bf_mcp__reply_tool_ok(stCopy.u64ConnID, stCopy.acRpcIDRaw, pcOut);
          else
            bf_mcp__reply_rpc_err(stCopy.u64ConnID, 500, stCopy.acRpcIDRaw, DM_ALLOC,
                                  "out of memory");
          dm_free_tag(pcOut);
          bf_mcp__log_tool_done(stCopy.i64BotID, 0, "botflow_browser_cdp", stCopy.u64StartMonoMs,
                                DM_TRUE);
          bf_mcp__clear_active_dfx();
          return;
        }
        bf_tool_output_filter_free(&stFRes);
      }
      char *pcBuf = (char *)dm_malloc_tag(uRespLen + 1u, BF_MEM_TAG_HTTP);
      if (NULL != pcBuf)
      {
        memcpy(pcBuf, pcRespJson, uRespLen);
        pcBuf[uRespLen] = '\0';
        bf_mcp__reply_tool_ok(stCopy.u64ConnID, stCopy.acRpcIDRaw, pcBuf);
        dm_free_tag(pcBuf);
      }
      else
      {
        bf_mcp__reply_rpc_err(stCopy.u64ConnID, 500, stCopy.acRpcIDRaw, DM_ALLOC, "out of memory");
      }
    }
    else
    {
      bf_mcp__reply_tool_ok(stCopy.u64ConnID, stCopy.acRpcIDRaw, "{\"ok\":true,\"result\":{}}");
    }
    bf_mcp__log_tool_done(stCopy.i64BotID, 0, "botflow_browser_cdp", stCopy.u64StartMonoMs,
                          DM_TRUE);
  }
  else
  {
    int iHttpStatus = 500;
    char acErrMsg[160];
    bf_mcp__cdp_map_err(iRc, pcRespJson, uRespLen, &iHttpStatus, acErrMsg, sizeof(acErrMsg));
    bf_mcp__reply_rpc_err(stCopy.u64ConnID, iHttpStatus, stCopy.acRpcIDRaw, iRc, acErrMsg);
  }
  bf_mcp__clear_active_dfx();
}

void bf_mcp__browser_cdp(dm_in const bf_mcp_call_ctx_st *pstCtx, dm_in const dm_json_val_t *pstRoot)
{
  const char *pcMethod = dm_json_str(pstRoot, "/params/arguments/method", NULL);
  const char *pcUrl = dm_json_str(pstRoot, "/params/arguments/url", NULL);
  uint32 u32TmoMs = (uint32)dm_json_u64(pstRoot, "/params/arguments/timeout_ms", 5000u);
  uint32 u32SlotIdx = BF_MCP_CDP_WAIT_MAX;
  uint32 u32MyGen = 0u;
  uint32 u32I = 0u;
  char *pcParamsBuf = NULL;
  void *pvToken = NULL;
  int iRc = DM_OK;

  if ((NULL == pcMethod) || ('\0' == pcMethod[0]))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing method");
    return;
  }
  if (((NULL == pcUrl) || ('\0' == pcUrl[0])) && (0 == strcmp(pcMethod, "Page.navigate")))
  {
    pcUrl = dm_json_str(pstRoot, "/params/arguments/params/url", NULL);
  }
  if ((NULL == pcUrl) || ('\0' == pcUrl[0]))
  {
    pcUrl = dm_json_str(pstRoot, "/params/arguments/target_url", NULL);
  }
  if (0u == u32TmoMs)
  {
    u32TmoMs = 5000u;
  }
  if (u32TmoMs > 30000u)
  {
    u32TmoMs = 30000u;
  }

  iRc = bf_biz_tool_browser_cdp_check(pstCtx->i64ProjID, pcMethod, pcUrl, 0u, 15000u);
  if (DM_OK != iRc)
  {
    int iHttp = ((BF_TOOL_E_ACL_DENIED == iRc) || (BF_TOOL_E_BROWSER_LOCKED == iRc) ||
                 (BF_TOOL_E_TAKEOVER_ACTIVE == iRc) || (DM_PERM == iRc))
                    ? 403
                    : bf_mcp__http_status_for_err(iRc);
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, iHttp, pstCtx->acRpcIDRaw, iRc, bf_errno_name(iRc));
    return;
  }
  if (NULL == g_stMcpSrv.stOpt.pfBrowserCdp)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 503, pstCtx->acRpcIDRaw, DM_LINK_ERR_STATE,
                          "desktop browser host not connected (shell offline)");
    return;
  }
  for (u32I = 0u; u32I < BF_MCP_CDP_WAIT_MAX; u32I++)
  {
    if (DM_TRUE != g_astMcpCdpWaits[u32I].bUsed)
    {
      u32SlotIdx = u32I;
      break;
    }
  }
  if (u32SlotIdx >= BF_MCP_CDP_WAIT_MAX)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 429, pstCtx->acRpcIDRaw, DM_BUSY,
                          "too many pending browser CDP requests");
    return;
  }

  g_u32McpCdpGen = (g_u32McpCdpGen + 1u) & 0x00FFFFFFu;
  if (0u == g_u32McpCdpGen)
  {
    g_u32McpCdpGen = 1u;
  }
  u32MyGen = g_u32McpCdpGen;
  memset(&g_astMcpCdpWaits[u32SlotIdx], 0, sizeof(g_astMcpCdpWaits[u32SlotIdx]));
  g_astMcpCdpWaits[u32SlotIdx].bUsed = DM_TRUE;
  g_astMcpCdpWaits[u32SlotIdx].u32Gen = u32MyGen;
  g_astMcpCdpWaits[u32SlotIdx].u64ConnID = pstCtx->u64ConnID;
  g_astMcpCdpWaits[u32SlotIdx].i64ProjID = pstCtx->i64ProjID;
  g_astMcpCdpWaits[u32SlotIdx].i64BotID = pstCtx->i64BotID;
  g_astMcpCdpWaits[u32SlotIdx].u64StartMonoMs = pstCtx->u64StartMonoMs;
  bf_str_copy(g_astMcpCdpWaits[u32SlotIdx].acMethod, sizeof(g_astMcpCdpWaits[u32SlotIdx].acMethod),
              pcMethod);
  bf_str_copy(g_astMcpCdpWaits[u32SlotIdx].acRpcIDRaw,
              sizeof(g_astMcpCdpWaits[u32SlotIdx].acRpcIDRaw), pstCtx->acRpcIDRaw);
  pvToken = (void *)(uintptr_t)((u32MyGen << 8u) | (u32SlotIdx & 0xFFu));

  pcParamsBuf = bf_mcp__cdp_extract_params(pstCtx, pstRoot);
  iRc = g_stMcpSrv.stOpt.pfBrowserCdp(pstCtx->i64ProjID, pcMethod, pcUrl,
                                      (NULL != pcParamsBuf) ? pcParamsBuf : "{}", u32TmoMs,
                                      bf_mcp__on_cdp_done, pvToken, g_stMcpSrv.stOpt.pvUser);
  if (NULL != pcParamsBuf)
  {
    dm_free_tag(pcParamsBuf);
  }
  if ((DM_OK != iRc) && (DM_TRUE == g_astMcpCdpWaits[u32SlotIdx].bUsed) &&
      (g_astMcpCdpWaits[u32SlotIdx].u32Gen == u32MyGen))
  {
    bf_mcp__on_cdp_done(iRc, NULL, 0u, pvToken);
  }
}
