/**
 ******************************************************************************
 * @file    bf_api_mcp_b4_term.c
 * @brief   L4 MCP B4 终端会话工具路由实现（open / write / write_secret / read）
 *          及终端写入审批等待槽与 diff 前缀识别辅助。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.mcp.b4.term"

#include "bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/tool/bf_biz_tool_output_filter.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <stdio.h>
#include <string.h>

#define BF_MCP_TERM_WAIT_MAX 64u

typedef struct bf_mcp_term_wait
{
  bool_t bUsed;
  char acTodoID[65];
  dm_conn_id_t u64ConnID;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  uint32 u32TermID;
  char *pcData;
  uint32 u32DataLen;
} bf_mcp_term_wait_st;

typedef struct bf_mcp_term_open_ctx
{
  dm_conn_id_t u64ConnID;
  int64 i64ProjID;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  char acProgram[256];
  uint16 u16Cols;
  uint16 u16Rows;
  bool_t bPty;
} bf_mcp_term_open_ctx_st;

static bf_mcp_term_wait_st g_astMcpTermWaits[BF_MCP_TERM_WAIT_MAX];

static bool_t bf_mcp__cmd_is_diff_prefix(dm_in const char *pcData)
{
  const char *pcP = pcData;

  if (NULL == pcP)
  {
    return DM_FALSE;
  }
  while ((' ' == *pcP) || ('\t' == *pcP) || ('\r' == *pcP) || ('\n' == *pcP))
  {
    pcP++;
  }
  return ((0 == strncmp(pcP, "git diff", 8u)) || (0 == strncmp(pcP, "git show", 8u)) ||
          (0 == strncmp(pcP, "diff -u", 7u)) || (0 == strncmp(pcP, "diff -Naur", 10u)))
             ? DM_TRUE
             : DM_FALSE;
}

void bf_mcp__b4_term_waits_clear(void)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_MCP_TERM_WAIT_MAX; u32I++)
  {
    if (NULL != g_astMcpTermWaits[u32I].pcData)
    {
      dm_free_tag(g_astMcpTermWaits[u32I].pcData);
    }
    memset(&g_astMcpTermWaits[u32I], 0, sizeof(g_astMcpTermWaits[u32I]));
  }
}

void bf_mcp__b4_term_waits_drop_conn(dm_in dm_conn_id_t u64ConnID)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_MCP_TERM_WAIT_MAX; u32I++)
  {
    if ((DM_TRUE == g_astMcpTermWaits[u32I].bUsed) &&
        (g_astMcpTermWaits[u32I].u64ConnID == u64ConnID))
    {
      if (NULL != g_astMcpTermWaits[u32I].pcData)
      {
        dm_free_tag(g_astMcpTermWaits[u32I].pcData);
      }
      memset(&g_astMcpTermWaits[u32I], 0, sizeof(g_astMcpTermWaits[u32I]));
    }
  }
}

void bf_mcp__b4_term_on_todo_reply(dm_in const char *pcTodoID, dm_in const char *pcAction)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_MCP_TERM_WAIT_MAX; u32I++)
  {
    bf_mcp_term_wait_st stCopy;
    bool_t bAllow = DM_FALSE;
    int iRc = DM_OK;

    if ((DM_TRUE != g_astMcpTermWaits[u32I].bUsed) ||
        (0 != strcmp(g_astMcpTermWaits[u32I].acTodoID, pcTodoID)))
    {
      continue;
    }
    stCopy = g_astMcpTermWaits[u32I];
    memset(&g_astMcpTermWaits[u32I], 0, sizeof(g_astMcpTermWaits[u32I]));
    bAllow = ((NULL != pcAction) &&
              ((0 == strcmp(pcAction, "allow_once")) || (0 == strcmp(pcAction, "allow_always")) ||
               (0 == strcmp(pcAction, "approve"))))
                 ? DM_TRUE
                 : DM_FALSE;
    if (DM_TRUE == bAllow)
    {
      (void)bf_biz_tool_term_set_diff_hint(stCopy.u32TermID,
                                           bf_mcp__cmd_is_diff_prefix(stCopy.pcData));
      iRc = bf_biz_tool_term_write(stCopy.u32TermID, (NULL != stCopy.pcData) ? stCopy.pcData : "",
                                   stCopy.u32DataLen);
      if (DM_OK != iRc)
      {
        bf_mcp__reply_rpc_err(stCopy.u64ConnID, bf_mcp__http_status_for_err(iRc), stCopy.acRpcIDRaw,
                              iRc, bf_errno_name(iRc));
      }
      else
      {
        bf_mcp__reply_tool_ok(stCopy.u64ConnID, stCopy.acRpcIDRaw, "{\"ok\":true}");
      }
    }
    else
    {
      bf_mcp__reply_rpc_err(stCopy.u64ConnID, 403, stCopy.acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                            "terminal write denied or expired");
    }
    if (NULL != stCopy.pcData)
    {
      dm_free_tag(stCopy.pcData);
    }
    return;
  }
}

static void bf_mcp__tool_term_write(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                    dm_in const dm_json_val_t *pstRoot)
{
  uint32 u32TermID = (uint32)dm_json_u64(pstRoot, "/params/arguments/term_id", 0u);
  const char *pcData = dm_json_str(pstRoot, "/params/arguments/data", NULL);
  int64 i64OwnerProj = 0;
  bf_sec_scope_norm_st stNorm;
  bf_sec_todo_req_st stTodo;
  char acTodoID[65];
  uint32 u32FreeIdx = BF_MCP_TERM_WAIT_MAX;
  uint32 u32I = 0u;
  uint32 u32Len = 0u;
  char *pcCopy = NULL;
  int iRc = DM_OK;

  if ((0u == u32TermID) || (NULL == pcData))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing term_id or data");
    return;
  }
  iRc = bf_biz_tool_term_owner_proj(u32TermID, &i64OwnerProj);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    return;
  }
  if (i64OwnerProj != pstCtx->i64ProjID)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "terminal project mismatch");
    return;
  }
  u32Len = (uint32)strlen(pcData);
  memset(&stNorm, 0, sizeof(stNorm));
  (void)gate_scope_normalize(pcData, &stNorm);
  if ((DM_FALSE == stNorm.bDangerous) &&
      (DM_TRUE == gate_grant_match(pstCtx->i64ProjID, pstCtx->i64BotID, pcData)))
  {
    (void)bf_biz_tool_term_set_diff_hint(u32TermID, bf_mcp__cmd_is_diff_prefix(pcData));
    iRc = bf_biz_tool_term_write(u32TermID, pcData, u32Len);
    if (DM_OK != iRc)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                            iRc, bf_errno_name(iRc));
      return;
    }
    bf_mcp__reply_tool_ok(pstCtx->u64ConnID, pstCtx->acRpcIDRaw, "{\"ok\":true}");
    return;
  }
  for (u32I = 0u; u32I < BF_MCP_TERM_WAIT_MAX; u32I++)
  {
    if (DM_FALSE == g_astMcpTermWaits[u32I].bUsed)
    {
      u32FreeIdx = u32I;
      break;
    }
  }
  if (BF_MCP_TERM_WAIT_MAX == u32FreeIdx)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 429, pstCtx->acRpcIDRaw, BF_MCP_E_RATE_LIMIT,
                          "too many pending terminal approvals");
    return;
  }
  pcCopy = (char *)dm_malloc_tag(u32Len + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcCopy)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  memcpy(pcCopy, pcData, u32Len + 1u);
  memset(&stTodo, 0, sizeof(stTodo));
  acTodoID[0] = '\0';
  stTodo.eKind = BF_SEC_TODO_MCP_TOOL;
  stTodo.i64ProjID = pstCtx->i64ProjID;
  stTodo.i64BotID = pstCtx->i64BotID;
  stTodo.u32ReplyLinkID = BF_SEC_REPLY_LINK_MCP_TERM_WRITE;
  stTodo.pcTitle = "terminal write approval";
  stTodo.pcScopePattern = pcData;
  stTodo.pcOptionsJson = "{\"tool\":\"botflow_tool_term_write\"}";
  iRc = gate_todo_open(&stTodo, acTodoID, sizeof(acTodoID));
  if (DM_OK != iRc)
  {
    dm_free_tag(pcCopy);
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    return;
  }
  g_astMcpTermWaits[u32FreeIdx].bUsed = DM_TRUE;
  bf_str_copy(g_astMcpTermWaits[u32FreeIdx].acTodoID,
              sizeof(g_astMcpTermWaits[u32FreeIdx].acTodoID), acTodoID);
  g_astMcpTermWaits[u32FreeIdx].u64ConnID = pstCtx->u64ConnID;
  bf_str_copy(g_astMcpTermWaits[u32FreeIdx].acRpcIDRaw,
              sizeof(g_astMcpTermWaits[u32FreeIdx].acRpcIDRaw), pstCtx->acRpcIDRaw);
  g_astMcpTermWaits[u32FreeIdx].u32TermID = u32TermID;
  g_astMcpTermWaits[u32FreeIdx].pcData = pcCopy;
  g_astMcpTermWaits[u32FreeIdx].u32DataLen = u32Len;
  (void)bf_mcp__sse_wait_upgrade(pstCtx->u64ConnID, pstCtx->bAcceptSse);
}

void bf_mcp__vault_term_secret_exec_now(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                        dm_in uint32 u32TermID, dm_in const char *pcRefID,
                                        dm_in bool_t bAppendNl)
{
  char acSecret[BF_SEC_SECRET_MAX + 2u];
  size_t uSecLen = 0u;
  char acNote[64];
  int iRc = DM_OK;

  memset(acSecret, 0, sizeof(acSecret));
  iRc = gate_vault_fetch_for_fill(pcRefID, acSecret, BF_SEC_SECRET_MAX, &uSecLen);
  if (DM_OK != iRc)
  {
    dm_crypto_zero(acSecret, sizeof(acSecret));
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    return;
  }
  /* GAP-BE-03: fail-closed arm per-PTY real-time secret scrubber BEFORE writing secret to PTY */
  iRc = bf_biz_tool_term_register_secret(u32TermID, acSecret, uSecLen);
  if (DM_OK != iRc)
  {
    dm_crypto_zero(acSecret, sizeof(acSecret));
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, "failed to arm pty secret scrubber");
    return;
  }
  if (DM_TRUE == bAppendNl)
  {
    acSecret[uSecLen++] = '\n';
  }
  (void)bf_biz_tool_term_set_diff_hint(u32TermID, DM_FALSE);
  iRc = bf_biz_tool_term_write(u32TermID, acSecret, (uint32)uSecLen);
  dm_crypto_zero(acSecret, sizeof(acSecret));
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    return;
  }
  (void)snprintf(acNote, sizeof(acNote), "term_id=%u", (unsigned)u32TermID);
  bf_mcp__audit_vault_fill(pstCtx->i64ProjID, pstCtx->i64BotID, "vault_term_fill", pcRefID, acNote);
  bf_mcp__reply_filled_ok(pstCtx->u64ConnID, pstCtx->acRpcIDRaw, pcRefID);
}

static void bf_mcp__tool_term_write_secret(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                           dm_in const dm_json_val_t *pstRoot)
{
  uint32 u32TermID = (uint32)dm_json_u64(pstRoot, "/params/arguments/term_id", 0u);
  const char *pcRefID = dm_json_str(pstRoot, "/params/arguments/ref_id", "");
  bool_t bAppendNl = dm_json_bool(pstRoot, "/params/arguments/append_newline", DM_TRUE);
  int64 i64OwnerProj = 0;
  bool_t bGranted = DM_FALSE;
  int iRc = DM_OK;

  if ('\0' == pcRefID[0])
    pcRefID = dm_json_str(pstRoot, "/params/arguments/vault_ref_id", "");
  if ((0u == u32TermID) || ('\0' == pcRefID[0]))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing term_id or ref_id");
    return;
  }
  iRc = bf_biz_tool_term_owner_proj(u32TermID, &i64OwnerProj);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    return;
  }
  if (i64OwnerProj != pstCtx->i64ProjID)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "terminal project mismatch");
    return;
  }

  /* S1226-200321: 废除按角色/Bot 静态预勾选直通；统一校验 30 分钟活跃租约，过期/未授弹授权卡 */
  bGranted = gate_vault_grant_check_consume(pcRefID, pstCtx->i64BotID, NULL, NULL, "term_secret",
                                            "*", bf_now_utc_ms(), NULL, 0u);
  if (DM_TRUE == bGranted)
  {
    bf_mcp__vault_term_secret_exec_now(pstCtx, u32TermID, pcRefID, bAppendNl);
    return;
  }
  bf_mcp__vault_term_secret_request_card(pstCtx, u32TermID, pcRefID, bAppendNl);
}

static void bf_mcp__term_open_finish(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcRpcIDRaw,
                                     dm_in int64 i64ProjID, dm_in const char *pcProgram,
                                     dm_in const char *pcCwdOpt, dm_in uint16 u16Cols,
                                     dm_in uint16 u16Rows, dm_in bool_t bPty)
{
  bf_tool_term_open_req_st stReq;
  bf_tool_term_info_st stInfo;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[128];
  int iRc = DM_OK;
  int iB = DM_OK;

  memset(&stReq, 0, sizeof(stReq));
  memset(&stInfo, 0, sizeof(stInfo));
  stReq.i64ProjID = i64ProjID;
  stReq.pcProgram = ((NULL != pcProgram) && ('\0' != pcProgram[0])) ? pcProgram : "@shell";
  stReq.pcCwd = ((NULL != pcCwdOpt) && ('\0' != pcCwdOpt[0])) ? pcCwdOpt : NULL;
  stReq.u16Cols = u16Cols;
  stReq.u16Rows = u16Rows;
  stReq.bPty = bPty;
  iRc = bf_biz_tool_term_open(&stReq, &stInfo);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(u64ConnID, bf_mcp__http_status_for_err(iRc), pcRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    return;
  }
  (void)snprintf(acHead, sizeof(acHead),
                 "{\"ok\":true,\"term_id\":%u,\"pid\":%d,\"cwd\":", stInfo.u32TermID, stInfo.iPid);
  iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, (NULL != stReq.pcCwd) ? stReq.pcCwd : "");
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
  if ((DM_OK == iB) && (NULL != pcBuf))
    bf_mcp__reply_tool_ok(u64ConnID, pcRpcIDRaw, pcBuf);
  else
    bf_mcp__reply_rpc_err(u64ConnID, 500, pcRpcIDRaw, DM_ALLOC, "out of memory");
  dm_free_tag(pcBuf);
}

static void bf_mcp__on_term_open_proj_got(dm_in int iRc, dm_in const bf_proj_st *pstProj,
                                          dm_io void *pvUser)
{
  bf_mcp_term_open_ctx_st *pstC = (bf_mcp_term_open_ctx_st *)pvUser;
  const char *pcCwd = NULL;
  if (NULL == pstC)
    return;
  if ((DM_OK == iRc) && (NULL != pstProj) && ('\0' != pstProj->acLocalWorkDir[0]))
    pcCwd = pstProj->acLocalWorkDir;
  bf_mcp__term_open_finish(pstC->u64ConnID, pstC->acRpcIDRaw, pstC->i64ProjID, pstC->acProgram,
                           pcCwd, pstC->u16Cols, pstC->u16Rows, pstC->bPty);
  dm_free_tag(pstC);
}

static void bf_mcp__on_term_open_bot_got(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot,
                                         dm_io void *pvUser)
{
  bf_mcp_term_open_ctx_st *pstC = (bf_mcp_term_open_ctx_st *)pvUser;
  char acBotDir[BF_WS_PATH_CAP];
  bool_t bExists = DM_FALSE;

  if (NULL == pstC)
    return;
  acBotDir[0] = '\0';
  if ((DM_OK == iRc) && (NULL != pstBot) && ('\0' != pstBot->acBotUID[0]))
  {
    if ((DM_OK != bf_ws_resolve_bot_dir(pstBot->acBotUID, pstBot->acExecDeviceID, acBotDir,
                                        sizeof(acBotDir), &bExists)) ||
        ('\0' == acBotDir[0]))
    {
      (void)bf_ws_resolve_bot_dir(pstBot->acBotUID, NULL, acBotDir, sizeof(acBotDir), &bExists);
    }
  }
  if ('\0' != acBotDir[0])
  {
    bf_mcp__term_open_finish(pstC->u64ConnID, pstC->acRpcIDRaw, pstC->i64ProjID, pstC->acProgram,
                             acBotDir, pstC->u16Cols, pstC->u16Rows, pstC->bPty);
    dm_free_tag(pstC);
    return;
  }
  if ((pstC->i64ProjID > 0) &&
      (DM_OK == bf_ws_proj_get(pstC->i64ProjID, NULL, NULL, bf_mcp__on_term_open_proj_got, pstC)))
  {
    return;
  }
  bf_mcp__term_open_finish(pstC->u64ConnID, pstC->acRpcIDRaw, pstC->i64ProjID, pstC->acProgram,
                           NULL, pstC->u16Cols, pstC->u16Rows, pstC->bPty);
  dm_free_tag(pstC);
}

static void bf_mcp__tool_term_open(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                   dm_in const dm_json_val_t *pstRoot)
{
  const char *pcProg = dm_json_str(pstRoot, "/params/arguments/program", "@shell");
  const char *pcCwd = dm_json_str(pstRoot, "/params/arguments/cwd", NULL);
  uint16 u16Cols = (uint16)dm_json_u64(pstRoot, "/params/arguments/cols", 100u);
  uint16 u16Rows = (uint16)dm_json_u64(pstRoot, "/params/arguments/rows", 24u);
  bool_t bPty = dm_json_bool(pstRoot, "/params/arguments/pty", DM_TRUE);

  if ((NULL != pcCwd) && ('\0' != pcCwd[0]))
  {
    bf_mcp__term_open_finish(pstCtx->u64ConnID, pstCtx->acRpcIDRaw, pstCtx->i64ProjID, pcProg,
                             pcCwd, u16Cols, u16Rows, bPty);
    return;
  }
  if (pstCtx->i64BotID > 0)
  {
    bf_mcp_term_open_ctx_st *pstC =
        (bf_mcp_term_open_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_MEM_TAG_HTTP);
    if (NULL != pstC)
    {
      pstC->u64ConnID = pstCtx->u64ConnID;
      pstC->i64ProjID = pstCtx->i64ProjID;
      bf_str_copy(pstC->acRpcIDRaw, sizeof(pstC->acRpcIDRaw), pstCtx->acRpcIDRaw);
      bf_str_copy(pstC->acProgram, sizeof(pstC->acProgram), pcProg);
      pstC->u16Cols = u16Cols;
      pstC->u16Rows = u16Rows;
      pstC->bPty = bPty;
      if (DM_OK == bf_chat_bot_get(pstCtx->i64BotID, bf_mcp__on_term_open_bot_got, pstC))
      {
        return;
      }
      dm_free_tag(pstC);
    }
  }
  bf_mcp__term_open_finish(pstCtx->u64ConnID, pstCtx->acRpcIDRaw, pstCtx->i64ProjID, pcProg, NULL,
                           u16Cols, u16Rows, bPty);
}

static void bf_mcp__tool_term_read(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                   dm_in const dm_json_val_t *pstRoot)
{
  uint32 u32TermID = (uint32)dm_json_u64(pstRoot, "/params/arguments/term_id", 0u);
  uint64 u64Since = dm_json_u64(pstRoot, "/params/arguments/since_offset", 0u);
  int64 i64OwnerProj = 0;
  bf_tool_term_history_st stHist;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  const char *pcRawSlice = "";
  char acHead[160];
  uint32 u32I = 0u;
  int iRc = DM_OK;
  int iB = DM_OK;

  if (0u == u32TermID)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing term_id");
    return;
  }
  iRc = bf_biz_tool_term_owner_proj(u32TermID, &i64OwnerProj);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    return;
  }
  if ((i64OwnerProj > 0) && (pstCtx->i64ProjID > 0) && (i64OwnerProj != pstCtx->i64ProjID))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "cross-project terminal access denied");
    return;
  }
  memset(&stHist, 0, sizeof(stHist));
  iRc = bf_biz_tool_term_history(u32TermID, u64Since, &stHist);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    return;
  }
  bf_tool_out_filter_req_st stFReq;
  bf_tool_out_filter_res_st stFRes;
  memset(&stFReq, 0, sizeof(stFReq));
  memset(&stFRes, 0, sizeof(stFRes));
  stFReq.eKind = BF_TOOL_OUT_TERM_CMD;
  stFReq.i64ProjID = pstCtx->i64ProjID;
  stFReq.i64BotID = pstCtx->i64BotID;
  stFReq.pcToolName = "botflow_tool_term_read";
  stFReq.bHintIsDiff = stHist.bLastCmdIsDiff;
  stFReq.pcRaw = stHist.pcRawRing;
  stFReq.uRawLen = stHist.uRawLen;
  stFReq.bHasExitCode = stHist.bHasExitCode;
  stFReq.i32ExitCode = stHist.i32LastExitCode;
  if ((NULL != stHist.pcRawRing) && (stHist.uRawLen > 0u))
  {
    if ((DM_OK == bf_tool_output_filter_apply(&stFReq, &stFRes)) && (DM_TRUE == stFRes.bFiltered) &&
        (NULL != stFRes.pcFilteredText))
    {
      pcRawSlice = stFRes.pcFilteredText;
    }
    else
    {
      pcRawSlice = stHist.pcRawRing;
    }
  }
  (void)snprintf(acHead, sizeof(acHead),
                 "{\"ok\":true,\"byte_offset\":%llu,\"clean_cmd_count\":%u,\"raw_ring\":",
                 (unsigned long long)stHist.u64ByteOffset, (unsigned)stHist.u32CleanCmdCount);
  iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcRawSlice);
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"clean_cmds\":[");
  for (u32I = 0u;
       (DM_OK == iB) && (u32I < stHist.u32CleanCmdCount) && (u32I < BF_TERM_CLEAN_CMD_SLOTS);
       u32I++)
  {
    if (u32I > 0u)
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, stHist.aacCleanCmds[u32I]);
  }
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]");
  if ((DM_OK == iB) && (DM_TRUE == stFRes.bFiltered))
  {
    char acMeta[256];
    (void)snprintf(acMeta, sizeof(acMeta),
                   ",\"filtered\":true,\"total_lines\":%zu,\"total_bytes\":%zu,"
                   "\"omitted_lines\":%zu,\"first_error_line\":%zu",
                   stFRes.uTotalLines, stFRes.uTotalBytes, stFRes.uOmittedLines,
                   stFRes.uFirstErrorLine);
    iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acMeta);
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"full_output_file\":");
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, stFRes.acSpillPath);
    if ((DM_OK == iB) && (DM_TRUE == stHist.bHasExitCode))
    {
      (void)snprintf(acMeta, sizeof(acMeta), ",\"exit_code\":%d", (int)stHist.i32LastExitCode);
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acMeta);
    }
  }
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
  bf_tool_output_filter_free(&stFRes);
  bf_biz_tool_term_history_free(&stHist);
  if ((DM_OK == iB) && (NULL != pcBuf))
    bf_mcp__reply_tool_ok(pstCtx->u64ConnID, pstCtx->acRpcIDRaw, pcBuf);
  else
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
  dm_free_tag(pcBuf);
}

bool_t bf_mcp__dispatch_b4_term(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                dm_in const char *pcToolName, dm_in const dm_json_val_t *pstRoot)
{
  if (0 == strcmp(pcToolName, "botflow_tool_term_open"))
  {
    bf_mcp__tool_term_open(pstCtx, pstRoot);
    return DM_TRUE;
  }
  if (0 == strcmp(pcToolName, "botflow_tool_term_write"))
  {
    bf_mcp__tool_term_write(pstCtx, pstRoot);
    return DM_TRUE;
  }
  if (0 == strcmp(pcToolName, "botflow_tool_term_write_secret"))
  {
    bf_mcp__tool_term_write_secret(pstCtx, pstRoot);
    return DM_TRUE;
  }
  if (0 == strcmp(pcToolName, "botflow_tool_term_read"))
  {
    bf_mcp__tool_term_read(pstCtx, pstRoot);
    return DM_TRUE;
  }
  return DM_FALSE;
}
