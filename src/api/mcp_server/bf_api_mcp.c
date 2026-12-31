/**
 ******************************************************************************
 * @file    bf_api_mcp.c
 * @brief   L4 本地 MCP Streamable HTTP (POST /mcp) + SSE (GET /mcp) 服务端网关：
 *          - 强制 bLocalhostOnly=DM_TRUE 防 DNS 重绑定；
 *          - M4 gate_token_verify 校验一次性 Bot Bearer Token（用完立即擦零）；
 *          - 单 Bot 速率限流（-204004）、参数/JSON 校验（-204002）、越权拦截（-204003）；
 *          - 24 项内置 MCP 工具元数据注册表与 JSON-RPC 2.0 协议分发。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.mcp"

#include "bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <stdio.h>
#include <string.h>

typedef struct bf_mcp_active_dfx
{
  bool_t bValid;
  int64 i64BotID;
  uint64 u64StartMonoMs;
  char acMethod[64];
  char acTool[64];
} bf_mcp_active_dfx_st;

bf_mcp_srv_st g_stMcpSrv;
static bf_dfx_rl_bucket_st g_stMcpRl429Bkt;
static bf_dfx_rl_bucket_st g_stMcpRlAuthBkt;
static bf_dfx_rl_bucket_st g_stMcpRl4xxBkt;
static bf_dfx_rl_bucket_st g_stMcpSlowWriteRlBkt;
static bf_mcp_active_dfx_st g_stMcpActiveDfx;

/* ========================================================================== */
/* 基础工具与动态 JSON 构建辅助                                                */
/* ========================================================================== */

static bool_t bf_mcp__accepts_sse(dm_in const char *pcAccept)
{
  static const char s_acNeedle[] = "text/event-stream";
  const size_t uNeedleLen = sizeof(s_acNeedle) - 1u;
  size_t uI = 0u;

  if (NULL == pcAccept)
  {
    return DM_FALSE;
  }
  for (uI = 0u; '\0' != pcAccept[uI]; uI++)
  {
    size_t uJ = 0u;
    while ((uJ < uNeedleLen) && ('\0' != pcAccept[uI + uJ]))
    {
      char cA = pcAccept[uI + uJ];
      if ((cA >= 'A') && (cA <= 'Z'))
      {
        cA = (char)(cA + ('a' - 'A'));
      }
      if (cA != s_acNeedle[uJ])
      {
        break;
      }
      uJ++;
    }
    if (uJ == uNeedleLen)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

uint64 bf_mcp__now_mono_ms(void)
{
  if (NULL != g_stMcpSrv.stOpt.pfNowMonoMs)
  {
    return g_stMcpSrv.stOpt.pfNowMonoMs(g_stMcpSrv.stOpt.pvUser);
  }
  return (uint64)bf_now_mono_ms();
}

int bf_mcp__sb_append(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                      dm_in const char *pcData, dm_in size_t uDataLen)
{
  size_t uNeed = 0u;
  size_t uNewCap = 0u;
  char *pcNew = NULL;

  if ((NULL == ppcBuf) || (NULL == puLen) || (NULL == puCap))
  {
    return DM_INVALID;
  }
  if (0u == uDataLen)
  {
    return DM_OK;
  }
  if (NULL == pcData)
  {
    return DM_INVALID;
  }
  uNeed = *puLen + uDataLen + 1u;
  if (uNeed > *puCap)
  {
    uNewCap = (*puCap > 0u) ? *puCap : 256u;
    while (uNewCap < uNeed)
    {
      if (uNewCap > (4u * 1024u * 1024u))
      {
        return DM_OVERFLOW;
      }
      uNewCap *= 2u;
    }
    if (NULL == *ppcBuf)
    {
      pcNew = (char *)dm_malloc_tag(uNewCap, BF_MEM_TAG_HTTP);
    }
    else
    {
      pcNew = (char *)dm_realloc_tag(*ppcBuf, uNewCap);
    }
    if (NULL == pcNew)
    {
      return DM_ALLOC;
    }
    *ppcBuf = pcNew;
    *puCap = uNewCap;
  }
  memcpy(*ppcBuf + *puLen, pcData, uDataLen);
  *puLen += uDataLen;
  (*ppcBuf)[*puLen] = '\0';
  return DM_OK;
}

int bf_mcp__sb_append_cstr(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                           dm_in const char *pcStr)
{
  if (NULL == pcStr)
  {
    return DM_OK;
  }
  return bf_mcp__sb_append(ppcBuf, puLen, puCap, pcStr, strlen(pcStr));
}

int bf_mcp__sb_append_json_str(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                               dm_in const char *pcStr)
{
  const unsigned char *puCur = (const unsigned char *)((NULL != pcStr) ? pcStr : "");
  int iRc = DM_OK;

  iRc = bf_mcp__sb_append(ppcBuf, puLen, puCap, "\"", 1u);
  while ((DM_OK == iRc) && ('\0' != *puCur))
  {
    unsigned char uc = *puCur++;
    char acEsc[8];
    if ('"' == uc)
    {
      iRc = bf_mcp__sb_append(ppcBuf, puLen, puCap, "\\\"", 2u);
    }
    else if ('\\' == uc)
    {
      iRc = bf_mcp__sb_append(ppcBuf, puLen, puCap, "\\\\", 2u);
    }
    else if ('\n' == uc)
    {
      iRc = bf_mcp__sb_append(ppcBuf, puLen, puCap, "\\n", 2u);
    }
    else if ('\r' == uc)
    {
      iRc = bf_mcp__sb_append(ppcBuf, puLen, puCap, "\\r", 2u);
    }
    else if ('\t' == uc)
    {
      iRc = bf_mcp__sb_append(ppcBuf, puLen, puCap, "\\t", 2u);
    }
    else if (uc < 0x20u)
    {
      int iN = snprintf(acEsc, sizeof(acEsc), "\\u%04x", (unsigned)uc);
      if (iN > 0)
      {
        iRc = bf_mcp__sb_append(ppcBuf, puLen, puCap, acEsc, (size_t)iN);
      }
    }
    else
    {
      char cCh = (char)uc;
      iRc = bf_mcp__sb_append(ppcBuf, puLen, puCap, &cCh, 1u);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append(ppcBuf, puLen, puCap, "\"", 1u);
  }
  return iRc;
}

static bool_t bf_mcp__starts_with_bearer(dm_in const char *pcHdr)
{
  static const char s_acPref[8] = "bearer ";
  uint32 u32I = 0u;

  if (NULL == pcHdr)
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < 7u; u32I++)
  {
    if (('\0' == pcHdr[u32I]) || (bf_ascii_lower(pcHdr[u32I]) != s_acPref[u32I]))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

/* ========================================================================== */
/* 统一 JSON-RPC 2.0 响应构造                                                  */
/* ========================================================================== */

int bf_mcp__http_status_for_err(dm_in int iErrCode)
{
  switch (iErrCode)
  {
  case BF_MCP_E_UNAUTH:
  case BF_SEC_E_BAD_TOKEN:
    return 401;
  case BF_MCP_E_FORBIDDEN:
  case DM_PERM:
  case BF_SEC_E_FORBIDDEN_CMD:
  case BF_CLUSTER_E_REMOTE_EXEC_DENIED:
    return 403;
  case BF_MCP_E_RATE_LIMIT:
    return 429;
  case BF_MCP_E_BAD_REQ:
  case DM_INVALID:
  case DM_RANGE:
  case DM_OVERFLOW:
  case DM_JSON_SYNTAX:
    return 400;
  case DM_NOT_FOUND:
  case BF_TASK_E_NOT_FOUND:
    return 404;
  case BF_CHAT_E_REDLINE_CONFLICT:
    return 409;
  case DM_LINK_ERR_STATE:
    return 503;
  case DM_TIMEOUT:
    return 504;
  default:
    return 200; /* 业务错误仍以合法 JSON-RPC error 载荷回传 */
  }
}

void bf_mcp__set_active_dfx(dm_in int64 i64BotID, dm_in const char *pcMethod,
                            dm_in const char *pcToolName, dm_in uint64 u64StartMonoMs)
{
  g_stMcpActiveDfx.bValid = DM_TRUE;
  g_stMcpActiveDfx.i64BotID = i64BotID;
  g_stMcpActiveDfx.u64StartMonoMs = u64StartMonoMs;
  bf_str_copy(g_stMcpActiveDfx.acMethod, sizeof(g_stMcpActiveDfx.acMethod),
              (NULL != pcMethod) ? pcMethod : "-");
  bf_str_copy(g_stMcpActiveDfx.acTool, sizeof(g_stMcpActiveDfx.acTool),
              (NULL != pcToolName) ? pcToolName : "-");
}

void bf_mcp__clear_active_dfx(void)
{
  memset(&g_stMcpActiveDfx, 0, sizeof(g_stMcpActiveDfx));
}

static bool_t bf_mcp__is_readonly_poll_tool(dm_in const char *pcToolName)
{
  size_t uLen = 0u;
  if ((NULL == pcToolName) || ('\0' == pcToolName[0]))
  {
    return DM_FALSE;
  }
  uLen = strlen(pcToolName);
  if (((uLen >= 5u) && (0 == strcmp(pcToolName + (uLen - 5u), "_list"))) ||
      ((uLen >= 4u) && (0 == strcmp(pcToolName + (uLen - 4u), "_get"))) ||
      (NULL != strstr(pcToolName, "_list_")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

void bf_mcp__log_tool_done(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                           dm_in const char *pcToolName, dm_in uint64 u64StartMonoMs,
                           dm_in bool_t bWriteOp)
{
  uint64 u64Now = bf_mcp__now_mono_ms();
  int64 i64Ms =
      (u64StartMonoMs > 0u && u64Now >= u64StartMonoMs) ? (int64)(u64Now - u64StartMonoMs) : 0;
  bool_t bReadOnlyPoll =
      ((DM_FALSE == bWriteOp) || (DM_TRUE == bf_mcp__is_readonly_poll_tool(pcToolName))) ? DM_TRUE
                                                                                         : DM_FALSE;
  bf_dfx_ctx_st stDfx = {.pcOp = "MCP_TOOL_DONE",
                         .i64ConvID = i64ConvID,
                         .i64BotID = i64BotID,
                         .i32Rc = DM_OK,
                         .i64Ms = i64Ms};
  if (((DM_TRUE == bReadOnlyPoll) || (DM_TRUE == bWriteOp)) && (i64Ms <= 200))
  {
    BF_DFX_DEBUG(&stDfx, "tool=%s", (NULL != pcToolName) ? pcToolName : "-");
  }
  else
  {
    BF_DFX_INFO_RL(&g_stMcpSlowWriteRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx, "tool=%s",
                   (NULL != pcToolName) ? pcToolName : "-");
  }
}

void bf_mcp__reply_rpc_ok(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcRpcIDRaw,
                          dm_in const char *pcResultJson)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  const char *pcID = ((NULL != pcRpcIDRaw) && ('\0' != pcRpcIDRaw[0])) ? pcRpcIDRaw : "null";
  const char *pcRes = (NULL != pcResultJson) ? pcResultJson : "{}";
  int iRc = DM_OK;

  iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"jsonrpc\":\"2.0\",\"id\":");
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, pcID);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"result\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, pcRes);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
  }
  if ((DM_OK == iRc) && (NULL != pcBuf))
  {
    if (DM_TRUE != bf_mcp__sse_wait_try_finish(u64ConnID, pcBuf))
    {
      (void)dm_http_reply(u64ConnID, 200, "application/json", pcBuf, (uint32)uLen);
    }
  }
  dm_free_tag(pcBuf);
  return;
}

void bf_mcp__reply_tool_ok(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcRpcIDRaw,
                           dm_in const char *pcDataJson)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  const char *pcData = (NULL != pcDataJson) ? pcDataJson : "{}";
  int iRc = DM_OK;

  iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"content\":[{\"type\":\"text\",\"text\":");
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcData);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}],\"data\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, pcData);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"isError\":false}");
  }
  if ((DM_OK == iRc) && (NULL != pcBuf))
  {
    bf_mcp__reply_rpc_ok(u64ConnID, pcRpcIDRaw, pcBuf);
  }
  dm_free_tag(pcBuf);
  return;
}

static const char *bf_mcp__err_name(dm_in int iErrCode)
{
  const char *pcName = bf_errno_name(iErrCode);
  if ((NULL != pcName) && (0 != strcmp(pcName, "UNKNOWN")))
  {
    return pcName;
  }
  switch (iErrCode)
  {
  case DM_FAILD:
    return "DM_FAILD";
  case DM_INVALID:
    return "DM_INVALID";
  case DM_ALLOC:
    return "DM_ALLOC";
  case DM_NOT_FOUND:
    return "DM_NOT_FOUND";
  case DM_EXISTS:
    return "DM_EXISTS";
  case DM_BUSY:
    return "DM_BUSY";
  case DM_IO:
    return "DM_IO";
  case DM_TIMEOUT:
    return "DM_TIMEOUT";
  case DM_PERM:
    return "DM_PERM";
  case DM_RANGE:
    return "DM_RANGE";
  case DM_OVERFLOW:
    return "DM_OVERFLOW";
  case DM_LINK_ERR_ARG:
    return "DM_LINK_ERR_ARG";
  case DM_LINK_ERR_STATE:
    return "DM_LINK_ERR_STATE";
  case DM_LINK_ERR_NO_BEFORE:
    return "DM_LINK_ERR_NO_BEFORE";
  case DM_LINK_ERR_NOT_FOUND:
    return "DM_LINK_ERR_NOT_FOUND";
  case DM_LINK_ERR_REREGIST:
    return "DM_LINK_ERR_REREGIST";
  case DM_LINK_ERR_WIRE:
    return "DM_LINK_ERR_WIRE";
  case DM_UNSUPPORTED:
    return "DM_UNSUPPORTED";
  case DM_JSON_SYNTAX:
    return "DM_JSON_SYNTAX";
  default:
    return "UNKNOWN";
  }
}

void bf_mcp__reply_rpc_err(dm_in dm_conn_id_t u64ConnID, dm_in int iHttpStatus,
                           dm_in const char *pcRpcIDRaw, dm_in int iErrCode,
                           dm_in const char *pcMsg)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acCode[96];
  const char *pcID = ((NULL != pcRpcIDRaw) && ('\0' != pcRpcIDRaw[0])) ? pcRpcIDRaw : "null";
  const char *pcName = bf_mcp__err_name(iErrCode);
  const char *pcUseMsg = (NULL != pcMsg) ? pcMsg : pcName;
  int iRc = DM_OK;

  if ((iHttpStatus >= 400) || (DM_OK != iErrCode))
  {
    uint64 u64Now = bf_mcp__now_mono_ms();
    int64 i64Ms = ((DM_TRUE == g_stMcpActiveDfx.bValid) && (g_stMcpActiveDfx.u64StartMonoMs > 0u) &&
                   (u64Now >= g_stMcpActiveDfx.u64StartMonoMs))
                      ? (int64)(u64Now - g_stMcpActiveDfx.u64StartMonoMs)
                      : 0;
    const char *pcMethod =
        ((DM_TRUE == g_stMcpActiveDfx.bValid) && ('\0' != g_stMcpActiveDfx.acMethod[0]))
            ? g_stMcpActiveDfx.acMethod
            : "-";
    const char *pcTool =
        ((DM_TRUE == g_stMcpActiveDfx.bValid) && ('\0' != g_stMcpActiveDfx.acTool[0]))
            ? g_stMcpActiveDfx.acTool
            : "-";
    bf_dfx_ctx_st stDfx = {.pcOp = (iHttpStatus >= 400) ? "MCP_HTTP_ERR" : "MCP_RPC_ERR",
                           .i64BotID =
                               (DM_TRUE == g_stMcpActiveDfx.bValid) ? g_stMcpActiveDfx.i64BotID : 0,
                           .i32Rc = iErrCode,
                           .i64Ms = i64Ms};
    if (429 == iHttpStatus)
    {
      stDfx.pcOp = "MCP_RATE_LIMIT";
      bf_dfx_log_emit_rl(DM_LOG_LEVEL_WARN, DM_LOG_MOD, __FILE__, __LINE__, &g_stMcpRl429Bkt,
                         BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                         "http=%d method=%s tool=%s msg=%.96s", iHttpStatus, pcMethod, pcTool,
                         pcUseMsg);
    }
    else if (iHttpStatus >= 500)
    {
      BF_DFX_ERROR(&stDfx, "http=%d method=%s tool=%s msg=%.96s", iHttpStatus, pcMethod, pcTool,
                   pcUseMsg);
    }
    else
    {
      bf_dfx_rl_bucket_st *pstBkt =
          ((401 == iHttpStatus) || (403 == iHttpStatus)) ? &g_stMcpRlAuthBkt : &g_stMcpRl4xxBkt;
      BF_DFX_WARN_RL(pstBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                     "http=%d method=%s tool=%s msg=%.96s", iHttpStatus, pcMethod, pcTool,
                     pcUseMsg);
    }
  }

  (void)snprintf(acCode, sizeof(acCode), ",\"error\":{\"code\":%d,\"message\":", iErrCode);
  iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"jsonrpc\":\"2.0\",\"id\":");
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, pcID);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acCode);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcUseMsg);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"data\":{\"name\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcName);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}}}");
  }
  if ((DM_OK == iRc) && (NULL != pcBuf))
  {
    if (DM_TRUE != bf_mcp__sse_wait_try_finish(u64ConnID, pcBuf))
    {
      (void)dm_http_reply(u64ConnID, iHttpStatus, "application/json", pcBuf, (uint32)uLen);
    }
  }
  dm_free_tag(pcBuf);
  return;
}

void bf_mcp__reply_rpc_err_data(dm_in dm_conn_id_t u64ConnID, dm_in int iHttpStatus,
                                dm_in const char *pcRpcIDRaw, dm_in int iErrCode,
                                dm_in const char *pcMsg, dm_in const char *pcDataJson)
{
  const char *pcID = ((NULL != pcRpcIDRaw) && ('\0' != pcRpcIDRaw[0])) ? pcRpcIDRaw : "null";
  const char *pcUseMsg = ((NULL != pcMsg) && ('\0' != pcMsg[0])) ? pcMsg : bf_errno_name(iErrCode);
  const char *pcUseData = ((NULL != pcDataJson) && ('\0' != pcDataJson[0])) ? pcDataJson : "{}";
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acCode[64];
  int iRc = DM_OK;

  (void)snprintf(acCode, sizeof(acCode), ",\"error\":{\"code\":%d,\"message\":", iErrCode);
  iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"jsonrpc\":\"2.0\",\"id\":");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, pcID);
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acCode);
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcUseMsg);
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"data\":");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, pcUseData);
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}}");
  if ((DM_OK == iRc) && (NULL != pcBuf))
  {
    if (DM_TRUE != bf_mcp__sse_wait_try_finish(u64ConnID, pcBuf))
    {
      (void)dm_http_reply(u64ConnID, iHttpStatus, "application/json", pcBuf, (uint32)uLen);
    }
  }
  dm_free_tag(pcBuf);
}

/* ========================================================================== */
/* Bearer Token 鉴权与单 Bot 速率限流                                          */
/* ========================================================================== */

static int bf_mcp__auth_request(dm_in const dm_http_req_st *pstReq,
                                dm_out bf_sec_token_info_st *pstTokOut)
{
  char acTok[128];
  const char *pcRaw = NULL;
  size_t uLen = 0u;
  int iRc = DM_OK;

  if ((NULL == pstReq) || (NULL == pstTokOut) || (NULL == pstReq->pcAuthHeader))
  {
    return BF_MCP_E_UNAUTH;
  }
  if (DM_TRUE != bf_mcp__starts_with_bearer(pstReq->pcAuthHeader))
  {
    return BF_MCP_E_UNAUTH;
  }
  pcRaw = pstReq->pcAuthHeader + 7u;
  while (' ' == *pcRaw)
  {
    pcRaw++;
  }
  uLen = strlen(pcRaw);
  while ((uLen > 0u) && ((' ' == pcRaw[uLen - 1u]) || ('\t' == pcRaw[uLen - 1u])))
  {
    uLen--;
  }
  if ((0u == uLen) || (uLen >= sizeof(acTok)))
  {
    return BF_MCP_E_UNAUTH;
  }
  memcpy(acTok, pcRaw, uLen);
  acTok[uLen] = '\0';

  iRc = gate_token_verify(acTok, pstTokOut);
  dm_crypto_zero(acTok, sizeof(acTok));
  if (DM_OK != iRc)
  {
    return BF_MCP_E_UNAUTH;
  }
  return DM_OK;
}

static bool_t bf_mcp__rate_allow(dm_in int64 i64BotID)
{
  uint64 u64Now = bf_mcp__now_mono_ms();
  uint32 u32Limit = (g_stMcpSrv.u32RateLimitPerSec > 0u) ? g_stMcpSrv.u32RateLimitPerSec
                                                         : BF_MCP_DEFAULT_RATE_LIMIT_PER_SEC;
  uint32 u32I = 0u;
  bf_mcp_rate_slot_st *pstSlot = NULL;
  bf_mcp_rate_slot_st *pstOldest = &g_stMcpSrv.astRates[0];

  for (u32I = 0u; u32I < BF_MCP_RATE_SLOTS; u32I++)
  {
    bf_mcp_rate_slot_st *pstCur = &g_stMcpSrv.astRates[u32I];
    if ((DM_TRUE == pstCur->bUsed) && (pstCur->i64BotID == i64BotID))
    {
      pstSlot = pstCur;
      break;
    }
    if ((DM_TRUE != pstCur->bUsed) && (NULL == pstSlot))
    {
      pstSlot = pstCur;
    }
    if (pstCur->u64WindowStartMs < pstOldest->u64WindowStartMs)
    {
      pstOldest = pstCur;
    }
  }
  if (NULL == pstSlot)
  {
    pstSlot = pstOldest;
    pstSlot->bUsed = DM_FALSE;
  }
  if ((DM_TRUE != pstSlot->bUsed) || (pstSlot->i64BotID != i64BotID) ||
      (u64Now < pstSlot->u64WindowStartMs) || ((u64Now - pstSlot->u64WindowStartMs) >= 1000ull))
  {
    pstSlot->bUsed = DM_TRUE;
    pstSlot->i64BotID = i64BotID;
    pstSlot->u64WindowStartMs = u64Now;
    pstSlot->u32Count = 1u;
    return DM_TRUE;
  }
  if (pstSlot->u32Count >= u32Limit)
  {
    return DM_FALSE;
  }
  pstSlot->u32Count++;
  return DM_TRUE;
}

static void bf_mcp__sse_sweep_closed(void)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_MCP_SSE_MAX_CONNS; u32I++)
  {
    bf_mcp_sse_slot_st *pstSlot = &g_stMcpSrv.astSse[u32I];
    if (DM_TRUE != pstSlot->bUsed)
    {
      continue;
    }
    if (dm_link_conn_user_get(pstSlot->u64ConnID) != (void *)pstSlot)
    {
      pstSlot->bUsed = DM_FALSE;
      pstSlot->u64ConnID = DM_CONN_ID_INVALID;
      pstSlot->i64ProjID = 0;
      pstSlot->i64BotID = 0;
    }
  }
  return;
}

static bool_t bf_mcp__sse_has_free_slot(void)
{
  uint32 u32I = 0u;

  bf_mcp__sse_sweep_closed();
  for (u32I = 0u; u32I < BF_MCP_SSE_MAX_CONNS; u32I++)
  {
    if (DM_TRUE != g_stMcpSrv.astSse[u32I].bUsed)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static int bf_mcp__sse_register(dm_in dm_conn_id_t u64ConnID, dm_in int64 i64ProjID,
                                dm_in int64 i64BotID)
{
  uint32 u32I = 0u;

  bf_mcp__sse_sweep_closed();
  for (u32I = 0u; u32I < BF_MCP_SSE_MAX_CONNS; u32I++)
  {
    bf_mcp_sse_slot_st *pstSlot = &g_stMcpSrv.astSse[u32I];
    if (DM_TRUE != pstSlot->bUsed)
    {
      if (DM_OK != dm_link_conn_user_set(u64ConnID, pstSlot))
      {
        return DM_LINK_ERR_STATE;
      }
      pstSlot->bUsed = DM_TRUE;
      pstSlot->u64ConnID = u64ConnID;
      pstSlot->i64ProjID = i64ProjID;
      pstSlot->i64BotID = i64BotID;
      return DM_OK;
    }
  }
  return DM_BUSY;
}

/* ========================================================================== */
/* JSON-RPC 2.0 内置方法（initialize / tools/list / tools/call）               */
/* ========================================================================== */

static size_t bf_mcp__utf8_char_len(dm_in unsigned char uLead)
{
  if (uLead < 0x80u)
  {
    return 1u;
  }
  if ((uLead & 0xE0u) == 0xC0u)
  {
    return 2u;
  }
  if ((uLead & 0xF0u) == 0xE0u)
  {
    return 3u;
  }
  if ((uLead & 0xF8u) == 0xF0u)
  {
    return 4u;
  }
  return 1u;
}

static void bf_mcp__format_bounded_json_str(dm_in const char *pcStr, dm_out char *pcOut,
                                            dm_in size_t uCap)
{
  const unsigned char *puCur = (const unsigned char *)((NULL != pcStr) ? pcStr : "");
  size_t uPos = 0u;

  if ((NULL == pcOut) || (uCap < 3u))
  {
    if ((NULL != pcOut) && (uCap > 0u))
    {
      pcOut[0] = '\0';
    }
    return;
  }
  pcOut[uPos++] = '"';
  while ('\0' != *puCur)
  {
    unsigned char uc = *puCur;
    char acEsc[8];
    const char *pcTok = NULL;
    size_t uTokLen = 0u;
    size_t uAdv = 1u;

    if ('"' == uc)
    {
      pcTok = "\\\"";
      uTokLen = 2u;
    }
    else if ('\\' == uc)
    {
      pcTok = "\\\\";
      uTokLen = 2u;
    }
    else if ('\n' == uc)
    {
      pcTok = "\\n";
      uTokLen = 2u;
    }
    else if ('\r' == uc)
    {
      pcTok = "\\r";
      uTokLen = 2u;
    }
    else if ('\t' == uc)
    {
      pcTok = "\\t";
      uTokLen = 2u;
    }
    else if (uc < 0x20u)
    {
      int iN = snprintf(acEsc, sizeof(acEsc), "\\u%04x", (unsigned)uc);
      pcTok = acEsc;
      uTokLen = (iN > 0) ? (size_t)iN : 0u;
    }
    else
    {
      size_t uSeq = bf_mcp__utf8_char_len(uc);
      size_t uK = 1u;
      while ((uK < uSeq) && ('\0' != puCur[uK]))
      {
        uK++;
      }
      uAdv = uK;
      pcTok = (const char *)puCur;
      uTokLen = uK;
    }
    /* 预留结尾 '"' 与 '\0'，确保任何长度截断均闭合引号且不切碎转义/UTF-8 序列 */
    if ((uPos + uTokLen + 2u) > uCap)
    {
      break;
    }
    if (uTokLen > 0u)
    {
      memcpy(pcOut + uPos, pcTok, uTokLen);
      uPos += uTokLen;
    }
    puCur += uAdv;
  }
  pcOut[uPos++] = '"';
  pcOut[uPos] = '\0';
  return;
}

static void bf_mcp__extract_rpc_id(dm_in const dm_json_val_t *pstRoot, dm_out char *pcOut,
                                   dm_in size_t uCap)
{
  const char *pcStr = dm_json_str(pstRoot, "/id", NULL);
  if (NULL != pcStr)
  {
    bf_mcp__format_bounded_json_str(pcStr, pcOut, uCap);
    return;
  }
  {
    int64 i64Num = dm_json_int(pstRoot, "/id", -9223372036854775807LL);
    if (i64Num != -9223372036854775807LL)
    {
      (void)snprintf(pcOut, uCap, "%lld", (long long)i64Num);
      return;
    }
  }
  bf_str_copy(pcOut, uCap, "null");
  return;
}

bool_t bf_mcp__is_director_bot(dm_in int64 i64ProjID, dm_in int64 i64BotID)
{
  if ((NULL != g_stMcpSrv.stOpt.pfIsManagerBot) &&
      (DM_TRUE == g_stMcpSrv.stOpt.pfIsManagerBot(i64ProjID, i64BotID, g_stMcpSrv.stOpt.pvUser)))
  {
    return DM_TRUE;
  }
  return bf_ws_is_manager_bot(i64ProjID, i64BotID);
}

static bool_t bf_mcp__host_is_loopback(dm_in const char *pcHost)
{
  if ((NULL == pcHost) || ('\0' == pcHost[0]))
  {
    return DM_TRUE;
  }
  if ((0 == strncmp(pcHost, "127.0.0.1", 9u)) && (('\0' == pcHost[9]) || (':' == pcHost[9])))
  {
    return DM_TRUE;
  }
  if ((0 == strncmp(pcHost, "localhost", 9u)) && (('\0' == pcHost[9]) || (':' == pcHost[9])))
  {
    return DM_TRUE;
  }
  if ((0 == strncmp(pcHost, "[::1]", 5u)) && (('\0' == pcHost[5]) || (':' == pcHost[5])))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf_mcp__has_rpc_id(dm_in const dm_json_val_t *pstRoot)
{
  if (NULL == pstRoot)
  {
    return DM_FALSE;
  }
  if (NULL != dm_json_str(pstRoot, "/id", NULL))
  {
    return DM_TRUE;
  }
  if (dm_json_int(pstRoot, "/id", -9223372036854775807LL) != -9223372036854775807LL)
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf_mcp__is_optional_probe_method(dm_in const char *pcMethod)
{
  return ((0 == strcmp(pcMethod, "server/discover")) || (0 == strcmp(pcMethod, "resources/list")) ||
          (0 == strcmp(pcMethod, "resources/templates/list")) ||
          (0 == strcmp(pcMethod, "resources/read")) || (0 == strcmp(pcMethod, "prompts/list")) ||
          (0 == strcmp(pcMethod, "prompts/get")) || (0 == strcmp(pcMethod, "logging/setLevel")) ||
          (0 == strcmp(pcMethod, "completion/complete")))
             ? DM_TRUE
             : DM_FALSE;
}

static void bf_mcp__reply_method_not_found(dm_io bf_mcp_call_ctx_st *pstCtx)
{
  char acBuf[256];
  const char *pcID = ('\0' != pstCtx->acRpcIDRaw[0]) ? pstCtx->acRpcIDRaw : "null";
  int iN = snprintf(acBuf, sizeof(acBuf),
                    "{\"jsonrpc\":\"2.0\",\"id\":%s,"
                    "\"error\":{\"code\":-32601,\"message\":\"Method not found\"}}",
                    pcID);
  if ((iN > 0) && ((size_t)iN < sizeof(acBuf)))
    (void)dm_http_reply(pstCtx->u64ConnID, 200, "application/json", acBuf, (uint32)iN);
}

static void bf_mcp__dispatch_jsonrpc(dm_io bf_mcp_call_ctx_st *pstCtx,
                                     dm_in const dm_json_val_t *pstRoot, dm_in const char *pcMethod)
{
  if (0 == strcmp(pcMethod, "initialize"))
  {
    bf_mcp__reply_rpc_ok(pstCtx->u64ConnID, pstCtx->acRpcIDRaw,
                         "{\"protocolVersion\":\"2025-03-26\",\"capabilities\":{\"tools\":{}},"
                         "\"serverInfo\":{\"name\":\"botflow-mcp\",\"version\":\"3.1.0\"}}");
  }
  else if (0 == strcmp(pcMethod, "ping"))
  {
    bf_mcp__reply_rpc_ok(pstCtx->u64ConnID, pstCtx->acRpcIDRaw, "{}");
  }
  else if (0 == strncmp(pcMethod, "notifications/", 14u))
  {
    bool_t bHasId = bf_mcp__has_rpc_id(pstRoot);
    if (DM_TRUE == bHasId)
    {
      bf_mcp__reply_rpc_ok(pstCtx->u64ConnID, pstCtx->acRpcIDRaw, "{}");
    }
    else
    {
      (void)dm_http_reply(pstCtx->u64ConnID, 202, "application/json", "", 0u);
    }
  }
  else if (0 == strcmp(pcMethod, "tools/list"))
  {
    bf_mcp__resolve_tier_and_list_tools(pstCtx);
  }
  else if (0 == strcmp(pcMethod, "tools/call"))
  {
    const char *pcToolName = dm_json_str(pstRoot, "/params/name", NULL);
    if ((NULL == pcToolName) || ('\0' == pcToolName[0]))
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                            "missing params.name");
    }
    else
    {
      pstCtx->pcToolName = pcToolName;
      bf_mcp__set_active_dfx(pstCtx->i64BotID, pcMethod, pcToolName, pstCtx->u64StartMonoMs);
      bf_mcp__resolve_tier_and_dispatch_tool(pstCtx, pcToolName, pstRoot);
    }
  }
  else if (DM_TRUE == bf_mcp__is_optional_probe_method(pcMethod))
  {
    bf_mcp__reply_method_not_found(pstCtx);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "unsupported MCP method");
  }
}

static void bf_mcp__on_http_req(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser)
{
  bf_sec_token_info_st stTok;
  bf_mcp_call_ctx_st stCtx;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcMethod = NULL;
  uint64 u64StartMs = bf_mcp__now_mono_ms();
  int iErr = DM_OK;

  (void)pvUser;
  if ((NULL == pstReq) || (DM_TRUE != g_stMcpSrv.bRunning))
  {
    if (NULL != pstReq)
    {
      bf_dfx_ctx_st stDfx = {.pcOp = "MCP_HTTP_ERR", .i32Rc = DM_LINK_ERR_STATE};
      BF_DFX_ERROR(&stDfx, "http=503 method=%s msg=mcp_server_stopped",
                   (NULL != pstReq->pcMethod) ? pstReq->pcMethod : "-");
      (void)dm_http_reply(pstReq->u64ConnID, 503, "application/json",
                          "{\"error\":\"mcp_server_stopped\"}", 32u);
    }
    return;
  }
  bf_mcp__set_active_dfx(0, (NULL != pstReq->pcMethod) ? pstReq->pcMethod : "-", "-", u64StartMs);
  if ((DM_TRUE != bf_mcp__host_is_loopback(dm_http_req_header_get(pstReq, "Host"))) ||
      ((NULL != pstReq->pcOrigin) && ('\0' != pstReq->pcOrigin[0]) &&
       (NULL == strstr(pstReq->pcOrigin, "://127.0.0.1")) &&
       (NULL == strstr(pstReq->pcOrigin, "://localhost")) &&
       (NULL == strstr(pstReq->pcOrigin, "://[::1]"))))
  {
    bf_mcp__reply_rpc_err(pstReq->u64ConnID, 403, "null", BF_MCP_E_FORBIDDEN,
                          "non-loopback Host/Origin header rejected");
    bf_mcp__clear_active_dfx();
    return;
  }

  /* 1. 强校验 M4 一次性 Bot Bearer Token（失效/缺失返 -204001） */
  memset(&stTok, 0, sizeof(stTok));
  if (DM_OK != bf_mcp__auth_request(pstReq, &stTok))
  {
    bf_mcp__reply_rpc_err(pstReq->u64ConnID, 401, "null", BF_MCP_E_UNAUTH,
                          "invalid or missing Bot Bearer token");
    bf_mcp__clear_active_dfx();
    return;
  }
  bf_mcp__set_active_dfx(stTok.i64BotID, (NULL != pstReq->pcMethod) ? pstReq->pcMethod : "-", "-",
                         u64StartMs);

  /* 2. 单 Bot 速率限流检查（超限返 -204004） */
  if (DM_TRUE != bf_mcp__rate_allow(stTok.i64BotID))
  {
    bf_mcp__reply_rpc_err(pstReq->u64ConnID, 429, "null", BF_MCP_E_RATE_LIMIT,
                          "bot MCP rate limit exceeded");
    bf_mcp__clear_active_dfx();
    return;
  }

  /* 3. GET /mcp -> Streamable HTTP SSE 通道（先扫死连回收槽位，满载返 503） */
  if ((NULL != pstReq->pcMethod) && (0 == strcmp(pstReq->pcMethod, "GET")))
  {
    if (DM_TRUE != bf_mcp__sse_has_free_slot())
    {
      bf_mcp__reply_rpc_err(pstReq->u64ConnID, 503, "null", DM_BUSY, "SSE connection pool full");
      bf_mcp__clear_active_dfx();
      return;
    }
    if (DM_OK == dm_http_sse_begin(pstReq->u64ConnID))
    {
      if (DM_OK == bf_mcp__sse_register(pstReq->u64ConnID, stTok.i64ProjID, stTok.i64BotID))
      {
        (void)dm_http_sse_send(pstReq->u64ConnID, "endpoint", "/mcp");
      }
    }
    bf_mcp__clear_active_dfx();
    return;
  }

  /* 4. 仅接受 POST /mcp JSON-RPC 2.0 */
  if ((NULL == pstReq->pcMethod) || (0 != strcmp(pstReq->pcMethod, "POST")))
  {
    bf_mcp__reply_rpc_err(pstReq->u64ConnID, 405, "null", BF_MCP_E_BAD_REQ, "method not allowed");
    bf_mcp__clear_active_dfx();
    return;
  }
  if ((NULL == pstReq->pu8Body) || (0u == pstReq->u32BodyLen))
  {
    bf_mcp__reply_rpc_err(pstReq->u64ConnID, 400, "null", BF_MCP_E_BAD_REQ, "empty JSON-RPC body");
    bf_mcp__clear_active_dfx();
    return;
  }

  pstDoc = dm_json_read((const char *)pstReq->pu8Body, (size_t)pstReq->u32BodyLen, 0u, &iErr);
  if (NULL == pstDoc)
  {
    bf_mcp__reply_rpc_err(pstReq->u64ConnID, 400, "null", BF_MCP_E_BAD_REQ, "malformed JSON");
    bf_mcp__clear_active_dfx();
    return;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.u64ConnID = pstReq->u64ConnID;
  stCtx.i64ProjID = stTok.i64ProjID;
  stCtx.i64BotID = stTok.i64BotID;
  stCtx.u64StartMonoMs = u64StartMs;
  stCtx.pcRawBody = (const char *)pstReq->pu8Body;
  stCtx.uRawBodyLen = (size_t)pstReq->u32BodyLen;
  stCtx.bIsManager = bf_mcp__is_director_bot(stTok.i64ProjID, stTok.i64BotID);
  stCtx.eCallerTier = (DM_TRUE == stCtx.bIsManager) ? BF_MCP_TIER_DIRECTOR : BF_MCP_TIER_WORKER;
  stCtx.bAcceptSse = bf_mcp__accepts_sse(dm_http_req_header_get(pstReq, "Accept"));
  bf_mcp__extract_rpc_id(pstRoot, stCtx.acRpcIDRaw, sizeof(stCtx.acRpcIDRaw));

  pcMethod = dm_json_str(pstRoot, "/method", NULL);
  if ((NULL == pcMethod) || ('\0' == pcMethod[0]))
  {
    bf_mcp__reply_rpc_err(stCtx.u64ConnID, 400, stCtx.acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing JSON-RPC method");
    dm_json_doc_free(pstDoc);
    bf_mcp__clear_active_dfx();
    return;
  }
  stCtx.pcMethod = pcMethod;
  bf_mcp__set_active_dfx(stCtx.i64BotID, pcMethod, "-", u64StartMs);
  bf_mcp__dispatch_jsonrpc(&stCtx, pstRoot, pcMethod);

  dm_json_doc_free(pstDoc);
  bf_mcp__clear_active_dfx();
  return;
}

/* ========================================================================== */
/* 服务生命周期与 SSE 广播                                                     */
/* ========================================================================== */

int bf_api_mcp_start(dm_in const bf_api_mcp_opt_st *pstOpt)
{
  dm_http_opt_st stHttpOpt;
  int iRc = DM_OK;

  if (NULL == pstOpt)
  {
    return DM_INVALID;
  }
  if (DM_TRUE == g_stMcpSrv.bRunning)
  {
    return DM_EXISTS;
  }

  memset(&g_stMcpSrv, 0, sizeof(g_stMcpSrv));
  memset(&g_stMcpRl429Bkt, 0, sizeof(g_stMcpRl429Bkt));
  memset(&g_stMcpRlAuthBkt, 0, sizeof(g_stMcpRlAuthBkt));
  memset(&g_stMcpRl4xxBkt, 0, sizeof(g_stMcpRl4xxBkt));
  memset(&g_stMcpActiveDfx, 0, sizeof(g_stMcpActiveDfx));
  bf_mcp__sse_wait_set_keepalive_ms(0u);
  g_stMcpSrv.stOpt = *pstOpt;
  g_stMcpSrv.u16Port = pstOpt->u16Port;
  g_stMcpSrv.u32RateLimitPerSec = (pstOpt->u32RateLimitPerSec > 0u)
                                      ? pstOpt->u32RateLimitPerSec
                                      : BF_MCP_DEFAULT_RATE_LIMIT_PER_SEC;

  if (DM_TRUE != pstOpt->bPreserveHttpConfig)
  {
    /* 独立模式强制本机回环防 DNS 重绑定；与 local_rpc 共存时由 Host 校验与 127.0.0.1 绑定防护 */
    memset(&stHttpOpt, 0, sizeof(stHttpOpt));
    stHttpOpt.bLocalhostOnly = DM_TRUE;
    iRc = dm_http_config_set(&stHttpOpt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  iRc = dm_ext_http_register();
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_http_route(BF_MCP_PATH_DEFAULT, bf_mcp__on_http_req, NULL);
  if ((DM_OK != iRc) && (DM_EXISTS != iRc))
  {
    return iRc;
  }
  g_stMcpSrv.bRouteRegistered = DM_TRUE;

  if (DM_TRUE != pstOpt->bSkipListen)
  {
    iRc = dm_link_listen(DM_LINK_PROTO_HTTP, "127.0.0.1", pstOpt->u16Port);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    if (0u == g_stMcpSrv.u16Port)
    {
      g_stMcpSrv.u16Port = dm_http_last_bound_port();
    }
  }
  g_stMcpSrv.bRunning = DM_TRUE;
  return DM_OK;
}

uint32 bf_api_mcp_drop_all_sessions(void)
{
  uint32 u32I = 0u;
  uint32 u32Dropped = 0u;

  for (u32I = 0u; u32I < BF_MCP_SSE_MAX_CONNS; u32I++)
  {
    if (DM_TRUE == g_stMcpSrv.astSse[u32I].bUsed)
    {
      (void)dm_link_conn_user_set(g_stMcpSrv.astSse[u32I].u64ConnID, NULL);
      (void)dm_link_close(g_stMcpSrv.astSse[u32I].u64ConnID);
      g_stMcpSrv.astSse[u32I].bUsed = DM_FALSE;
      g_stMcpSrv.astSse[u32I].u64ConnID = DM_CONN_ID_INVALID;
      g_stMcpSrv.astSse[u32I].i64ProjID = 0;
      g_stMcpSrv.astSse[u32I].i64BotID = 0;
      u32Dropped++;
    }
  }
  bf_mcp__sse_wait_cleanup_all();
  bf_mcp__term_waits_clear();
  bf_mcp__admin_gate_cleanup_all();
  bf_mcp__exec_vault_clear();
  bf_mcp__sched_bot_reset();
  return u32Dropped;
}

void bf_api_mcp_stop(void)
{
  if (DM_TRUE != bf_api_mcp_is_running())
  {
    return;
  }
  if (bf_api_mcp_sse_active_count() > 0u)
  {
    (void)bf_api_mcp_sse_broadcast("shutdown", "{}");
  }
  if ((bf_mcp__sse_wait_active_count() > 0u) || (gate_vault_card_active_count() > 0u))
  {
    BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "MCP_STOP_DRAIN"}), "sse_waits=%u vault_cards=%u",
                (unsigned)bf_mcp__sse_wait_active_count(),
                (unsigned)gate_vault_card_active_count());
  }
  (void)bf_api_mcp_drop_all_sessions();
  g_stMcpSrv.bRunning = DM_FALSE;
  return;
}

bool_t bf_api_mcp_is_running(void)
{
  return g_stMcpSrv.bRunning;
}

uint16 bf_api_mcp_port(void)
{
  return g_stMcpSrv.u16Port;
}

int bf_mcp_tools_list(dm_out bf_mcp_tool_meta_st *pastOut, dm_in uint32 u32Cap,
                      dm_out uint32 *pu32Count)
{
  uint32 u32I = 0u;

  if (NULL == pu32Count)
  {
    return DM_INVALID;
  }
  for (u32I = 0u; (u32I < BF_MCP_BUILTIN_TOOL_COUNT) && (NULL != pastOut) && (u32I < u32Cap);
       u32I++)
  {
    pastOut[u32I] = g_astMcpBuiltinTools[u32I];
  }
  *pu32Count = BF_MCP_BUILTIN_TOOL_COUNT;
  return DM_OK;
}

int bf_mcp_rpc_dispatch(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                        dm_in const char *pcReqJson, dm_in size_t uReqLen,
                        dm_in bf_mcp_rpc_done_cb pfDone, dm_io void *pvDoneUser,
                        dm_io void *pvExtUser)
{
  bf_mcp_tool_meta_st astTools[BF_MCP_BUILTIN_TOOL_COUNT];
  uint32 u32Count = 0u;
  uint32 u32I = 0u;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acTail[160];
  int iRc = DM_OK;

  (void)u32Role;
  (void)u8Flags;
  (void)pcReqJson;
  (void)uReqLen;
  (void)pvExtUser;

  if (BF_RPC_MCP_TOOLS_LIST != u32LinkID)
  {
    static const char s_acNotFound[] = "{\"ok\":false,\"error\":{\"code\":-10002,\"name\":\"DM_"
                                       "LINK_ERR_NOT_FOUND\",\"message\":\"not found\"}}";
    if (NULL != pfDone)
    {
      pfDone(DM_LINK_ERR_NOT_FOUND, s_acNotFound, sizeof(s_acNotFound) - 1u, pvDoneUser);
    }
    return DM_LINK_ERR_NOT_FOUND;
  }

  memset(astTools, 0, sizeof(astTools));
  iRc = bf_mcp_tools_list(astTools, BF_MCP_BUILTIN_TOOL_COUNT, &u32Count);
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"tools\":[");
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Count); u32I++)
  {
    const bf_mcp_tool_meta_st *pstT = &astTools[u32I];
    if (u32I > 0u)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"name\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstT->pcName);
    if (DM_OK == iRc)
    {
      (void)snprintf(acTail, sizeof(acTail),
                     ",\"perm_level\":%d,\"manager_only\":%s,\"required_tier\":\"%s\","
                     "\"owner_mod\":",
                     (int)pstT->ePermLevel, (DM_TRUE == pstT->bManagerOnly) ? "true" : "false",
                     bf_mcp_tier_required_str(pstT->eMinTier));
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acTail);
    }
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstT->pcOwnerMod);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"description\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstT->pcDescription);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
  }
  if (DM_OK == iRc)
  {
    (void)snprintf(acTail, sizeof(acTail), "],\"count\":%u,\"running\":%s,\"port\":%u}",
                   (unsigned)u32Count, (DM_TRUE == bf_api_mcp_is_running()) ? "true" : "false",
                   (unsigned)g_stMcpSrv.u16Port);
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acTail);
  }
  if (DM_OK != iRc)
  {
    if (NULL != pcBuf)
      dm_free_tag(pcBuf);
    if (NULL != pfDone)
      pfDone(iRc, "{\"ok\":false}", 12u, pvDoneUser);
    return iRc;
  }
  if (NULL != pfDone)
  {
    pfDone(DM_OK, pcBuf, uLen, pvDoneUser);
  }
  dm_free_tag(pcBuf);
  return DM_OK;
}

uint32 bf_api_mcp_sse_broadcast(dm_in const char *pcEvent, dm_in const char *pcData)
{
  uint32 u32I = 0u;
  uint32 u32Sent = 0u;

  if (DM_TRUE != g_stMcpSrv.bRunning)
  {
    return 0u;
  }
  bf_mcp__sse_sweep_closed();
  for (u32I = 0u; u32I < BF_MCP_SSE_MAX_CONNS; u32I++)
  {
    int iRc = DM_OK;
    if (DM_TRUE != g_stMcpSrv.astSse[u32I].bUsed)
    {
      continue;
    }
    iRc = dm_http_sse_send(g_stMcpSrv.astSse[u32I].u64ConnID, pcEvent, pcData);
    if (DM_OK == iRc)
    {
      u32Sent++;
    }
    else if (DM_LINK_ERR_STATE == iRc)
    {
      g_stMcpSrv.astSse[u32I].bUsed = DM_FALSE;
      g_stMcpSrv.astSse[u32I].u64ConnID = DM_CONN_ID_INVALID;
    }
  }
  return u32Sent;
}

uint32 bf_api_mcp_sse_active_count(void)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;

  if (DM_TRUE != g_stMcpSrv.bRunning)
  {
    return 0u;
  }
  bf_mcp__sse_sweep_closed();
  for (u32I = 0u; u32I < BF_MCP_SSE_MAX_CONNS; u32I++)
  {
    if (DM_TRUE == g_stMcpSrv.astSse[u32I].bUsed)
    {
      u32Cnt++;
    }
  }
  return u32Cnt;
}

void bf_api_mcp_on_conn_close(dm_in dm_conn_id_t u64ConnID)
{
  uint32 u32I = 0u;

  bf_mcp__sse_wait_drop_conn(u64ConnID);
  bf_mcp__term_waits_drop_conn(u64ConnID);
  bf_mcp__admin_gate_drop_conn(u64ConnID);
  bf_mcp__exec_vault_drop_conn(u64ConnID);

  for (u32I = 0u; u32I < BF_MCP_SSE_MAX_CONNS; u32I++)
  {
    if ((DM_TRUE == g_stMcpSrv.astSse[u32I].bUsed) &&
        (g_stMcpSrv.astSse[u32I].u64ConnID == u64ConnID))
    {
      g_stMcpSrv.astSse[u32I].bUsed = DM_FALSE;
      g_stMcpSrv.astSse[u32I].u64ConnID = DM_CONN_ID_INVALID;
      g_stMcpSrv.astSse[u32I].i64ProjID = 0;
      g_stMcpSrv.astSse[u32I].i64BotID = 0;
      break;
    }
  }
  return;
}
