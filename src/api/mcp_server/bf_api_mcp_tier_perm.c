/**
 ******************************************************************************
 * @file    bf_api_mcp_tier_perm.c
 * @brief   L4 MCP 三档权限矩阵（Worker / Foreman / Director）异步调用方层级解析、
 *          统一层级鉴权守卫与定时日程写操作同项目隔离校验。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.mcp.tier_perm"

#include "bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/task/bf_biz_task.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

/* ========================================================================== */
/* 0. BF-639 P0-14 统一文本超限结构化报错（0 盲目重试）                        */
/* ========================================================================== */

bool_t bf_mcp__check_text_limit(dm_in const bf_mcp_call_ctx_st *pstCtx, dm_in const char *pcField,
                                dm_in const char *pcVal, dm_in size_t uMaxBytes)
{
  size_t uLen = 0u;
  char *pcBuf = NULL;
  size_t uOutLen = 0u;
  size_t uOutCap = 0u;
  char acMsg[320];
  char acData[320];
  const char *pcID = NULL;
  const char *pcF = ((NULL != pcField) && ('\0' != pcField[0])) ? pcField : "text";
  int iRc = DM_OK;

  if ((NULL == pstCtx) || (NULL == pcVal))
  {
    return DM_TRUE;
  }
  uLen = strlen(pcVal);
  if (uLen <= uMaxBytes)
  {
    return DM_TRUE;
  }
  pcID = ('\0' != pstCtx->acRpcIDRaw[0]) ? pstCtx->acRpcIDRaw : "null";
  (void)snprintf(
      acMsg, sizeof(acMsg),
      "field '%s' exceeds max bytes (actual=%llu, max=%llu): write full report to a workspace "
      "file and pass its path + <=2KB pointer summary instead",
      pcF, (unsigned long long)uLen, (unsigned long long)uMaxBytes);
  (void)snprintf(
      acData, sizeof(acData),
      "{\"name\":\"DM_OVERFLOW\",\"field\":\"%s\",\"actual_bytes\":%llu,\"max_bytes\":%llu,"
      "\"hint\":\"write_to_file_and_pass_pointer\"}",
      pcF, (unsigned long long)uLen, (unsigned long long)uMaxBytes);

  iRc = bf_mcp__sb_append_cstr(&pcBuf, &uOutLen, &uOutCap, "{\"jsonrpc\":\"2.0\",\"id\":");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uOutLen, &uOutCap, pcID);
  if (DM_OK == iRc)
  {
    char acCode[48];
    (void)snprintf(acCode, sizeof(acCode), ",\"error\":{\"code\":%d,\"message\":", DM_OVERFLOW);
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uOutLen, &uOutCap, acCode);
  }
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uOutLen, &uOutCap, acMsg);
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uOutLen, &uOutCap, ",\"data\":");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uOutLen, &uOutCap, acData);
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uOutLen, &uOutCap, "}}");

  if ((DM_OK == iRc) && (NULL != pcBuf))
  {
    if (DM_TRUE != bf_mcp__sse_wait_try_finish(pstCtx->u64ConnID, pcBuf))
    {
      (void)dm_http_reply(pstCtx->u64ConnID, 400, "application/json", pcBuf, (uint32)uOutLen);
    }
  }
  else
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pcID, DM_OVERFLOW, acMsg);
  }
  dm_free_tag(pcBuf);
  return DM_FALSE;
}

static bool_t bf_mcp__bot_has_managed_devices(dm_in int64 i64BotID)
{
  bf_bot_managed_dev_view_st astViews[BF_CLUSTER_NODE_MAX];
  char acExecDev[BF_CLUSTER_DEV_ID_CAP];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  if (i64BotID <= 0)
  {
    return DM_FALSE;
  }
  memset(astViews, 0, sizeof(astViews));
  acExecDev[0] = '\0';
  if (DM_OK != bf_cluster_bot_managed_devices_list(i64BotID, acExecDev, sizeof(acExecDev), astViews,
                                                   (uint32)ARRAY_SIZE(astViews), &u32Cnt))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; (u32I < u32Cnt) && (u32I < (uint32)ARRAY_SIZE(astViews)); u32I++)
  {
    if (DM_TRUE == astViews[u32I].bManagedEnabled)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static uint32 bf_mcp__compute_tools_mask(dm_in bf_mcp_tier_et eTier, dm_in const char *pcRolePrompt,
                                         dm_in const char *pcPermMode,
                                         dm_in uint32 u32VaultFillMask, dm_in int64 i64BotID)
{
  uint32 u32Mask = BF_MCP_RM_CORE | BF_MCP_RM_VAULT_RUN;
  const char *pcTag = NULL;

  if (eTier >= BF_MCP_TIER_FOREMAN)
    u32Mask |= BF_MCP_RM_FOREMAN;
  if (eTier >= BF_MCP_TIER_DIRECTOR)
    u32Mask |= BF_MCP_RM_DIRECTOR;
  if (0u != (u32VaultFillMask & BF_VAULT_FILL_TERM))
    u32Mask |= BF_MCP_RM_VAULT_TERM;
  if (0u != (u32VaultFillMask & BF_VAULT_FILL_BROWSER))
    u32Mask |= BF_MCP_RM_VAULT_BROWSER | BF_MCP_RM_BROWSER;
  if ((NULL != pcPermMode) && (0 == strcmp(pcPermMode, "turbo")))
    u32Mask |= BF_MCP_RM_BROWSER;
  if (DM_TRUE == bf_mcp__bot_has_managed_devices(i64BotID))
    u32Mask |= BF_MCP_RM_TOOL_EXEC;
  if ((NULL == pcRolePrompt) || ('\0' == pcRolePrompt[0]))
    return u32Mask;
  if (NULL != strstr(pcRolePrompt, "<mcp_no_vault_run>"))
    u32Mask &= ~BF_MCP_RM_VAULT_RUN;

  pcTag = strstr(pcRolePrompt, "<mcp_profile:");
  if (NULL != pcTag)
  {
    const char *pcVal = pcTag + 13u;
    const char *pcEnd = strchr(pcVal, '>');
    if ((NULL != pcEnd) && ((size_t)(pcEnd - pcVal) < 32u))
    {
      char acBuf[32];
      size_t uLen = (size_t)(pcEnd - pcVal);
      memcpy(acBuf, pcVal, uLen);
      acBuf[uLen] = '\0';
      if (DM_TRUE == bf_contains_ci(acBuf, "all"))
      {
        u32Mask |= BF_MCP_RM_QA_UI | BF_MCP_RM_BROWSER | BF_MCP_RM_TERM;
        if (eTier >= BF_MCP_TIER_DIRECTOR)
          u32Mask |= BF_MCP_RM_ADMIN;
      }
      else if ((DM_TRUE == bf_contains_ci(acBuf, "qa")) ||
               (DM_TRUE == bf_contains_ci(acBuf, "test")) ||
               (DM_TRUE == bf_contains_ci(acBuf, "ui-test")))
      {
        u32Mask |= BF_MCP_RM_QA_UI | BF_MCP_RM_BROWSER;
      }
    }
  }

  pcTag = strstr(pcRolePrompt, "<mcp_tools:");
  if (NULL != pcTag)
  {
    const char *pcVal = pcTag + 11u;
    const char *pcEnd = strchr(pcVal, '>');
    if ((NULL != pcEnd) && ((size_t)(pcEnd - pcVal) < 64u))
    {
      char acBuf[64];
      size_t uLen = (size_t)(pcEnd - pcVal);
      memcpy(acBuf, pcVal, uLen);
      acBuf[uLen] = '\0';
      if ((eTier >= BF_MCP_TIER_DIRECTOR) && (DM_TRUE == bf_contains_ci(acBuf, "admin")))
        u32Mask |= BF_MCP_RM_ADMIN;
      if (DM_TRUE == bf_contains_ci(acBuf, "term"))
        u32Mask |= BF_MCP_RM_TERM;
      if (DM_TRUE == bf_contains_ci(acBuf, "browser"))
        u32Mask |= BF_MCP_RM_BROWSER;
      if ((DM_TRUE == bf_contains_ci(acBuf, "qa")) || (DM_TRUE == bf_contains_ci(acBuf, "ui")))
        u32Mask |= BF_MCP_RM_QA_UI | BF_MCP_RM_BROWSER;
    }
  }
  return u32Mask;
}

/* ========================================================================== */
/* 1. 统一三档权限守卫与非 Director 异步层级解析                               */
/* ========================================================================== */

bool_t bf_mcp__require_tier(dm_in const bf_mcp_call_ctx_st *pstCtx, dm_in bf_mcp_tier_et eMinTier,
                            dm_in const char *pcErrMsg)
{
  if (DM_TRUE == bf_mcp_tier_at_least(pstCtx, eMinTier))
    return DM_TRUE;
  bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                        (NULL != pcErrMsg) ? pcErrMsg : "insufficient bot tier");
  return DM_FALSE;
}

static bool_t bf_mcp__arg_has_key(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr)
{
  if ((NULL == pstRoot) || (NULL == pcPtr))
    return DM_FALSE;
  if (NULL != dm_json_str(pstRoot, pcPtr, NULL))
    return DM_TRUE;
  if (dm_json_bool(pstRoot, pcPtr, DM_FALSE) == dm_json_bool(pstRoot, pcPtr, DM_TRUE))
    return DM_TRUE;
  if (dm_json_int(pstRoot, pcPtr, -1234567) == dm_json_int(pstRoot, pcPtr, 7654321))
    return DM_TRUE;
  if (dm_json_u64(pstRoot, pcPtr, 0u) == dm_json_u64(pstRoot, pcPtr, 1u))
    return DM_TRUE;
  return (dm_json_double(pstRoot, pcPtr, -1.5) == dm_json_double(pstRoot, pcPtr, 2.5)) ? DM_TRUE
                                                                                       : DM_FALSE;
}

void bf_mcp__audit_vault_fill(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                              dm_in const char *pcAction, dm_in const char *pcSummary,
                              dm_in const char *pcNote)
{
  char acActor[32];
  (void)snprintf(acActor, sizeof(acActor), "%lld", (long long)i64BotID);
  (void)gate_audit_record_ex(i64ProjID, i64BotID, 0, "vault_fill", pcAction, "bot", acActor,
                             (NULL != pcSummary) ? pcSummary : "", (NULL != pcNote) ? pcNote : "");
}

bool_t bf_mcp__reject_vault_perm_arg(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                     dm_in const dm_json_val_t *pstRoot,
                                     dm_in const char *pcToolName)
{
  char acActor[32];

  if ((DM_FALSE == bf_mcp__arg_has_key(pstRoot, "/params/arguments/vault_fill_mask")) &&
      (DM_FALSE == bf_mcp__arg_has_key(pstRoot, "/params/arguments/vault_fill_term")) &&
      (DM_FALSE == bf_mcp__arg_has_key(pstRoot, "/params/arguments/vault_fill_browser")))
    return DM_FALSE;
  (void)snprintf(acActor, sizeof(acActor), "%lld", (long long)pstCtx->i64BotID);
  (void)gate_audit_record_ex(
      pstCtx->i64ProjID, pstCtx->i64BotID, 0, "vault_perm", "vault_perm_mcp_denied", "bot", acActor,
      (NULL != pcToolName) ? pcToolName : "", "vault_fill_mask mutation via MCP denied");
  bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                        "vault_fill_mask can only be modified via human UI/CLI RPC");
  return DM_TRUE;
}

typedef struct bf_mcp_tier_pend
{
  bf_mcp_call_ctx_st stCtx;
  char acToolName[96];
  char *pcRawBody;
  size_t uRawBodyLen;
} bf_mcp_tier_pend_st;

static bf_mcp_tier_et bf_mcp__eval_non_director_tier(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                                     dm_in int iBotRc,
                                                     dm_in const bf_chat_bot_st *pstBot)
{
  bool_t bHookForeman = DM_FALSE;

  if ((DM_OK == iBotRc) && (NULL != pstBot))
  {
    if (DM_TRUE == pstBot->bEphemeral)
      return BF_MCP_TIER_WORKER;
    if (0 == strcmp(pstBot->acOrgRole, BF_CHAT_ORG_ROLE_FOREMAN))
      return BF_MCP_TIER_FOREMAN;
  }
  if (NULL != g_stMcpSrv.stOpt.pfIsForemanBot)
    bHookForeman = g_stMcpSrv.stOpt.pfIsForemanBot(i64ProjID, i64BotID, g_stMcpSrv.stOpt.pvUser);
  return (DM_TRUE == bHookForeman) ? BF_MCP_TIER_FOREMAN : BF_MCP_TIER_WORKER;
}

static void bf_mcp__on_caller_tier_loaded(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot,
                                          dm_io void *pvUser)
{
  bf_mcp_tier_pend_st *pstP = (bf_mcp_tier_pend_st *)pvUser;
  dm_json_doc_t *pstDoc = NULL;
  int iErr = DM_OK;

  if (NULL == pstP)
    return;
  if (DM_TRUE != g_stMcpSrv.bRunning)
  {
    dm_free_tag(pstP->pcRawBody);
    dm_free_tag(pstP);
    return;
  }
  pstP->stCtx.bIsManager = DM_FALSE;
  pstP->stCtx.eCallerTier =
      bf_mcp__eval_non_director_tier(pstP->stCtx.i64ProjID, pstP->stCtx.i64BotID, iRc, pstBot);
  pstP->stCtx.u32VaultFillMask = ((DM_OK == iRc) && (NULL != pstBot))
                                     ? (pstBot->u32VaultFillMask & BF_VAULT_FILL_ALL)
                                     : bf_chat_bot_get_vault_mask_cached(pstP->stCtx.i64BotID);
  if ((DM_OK == iRc) && (NULL != pstBot) && ('\0' != pstBot->acName[0]))
    bf_str_copy(pstP->stCtx.acBotName, sizeof(pstP->stCtx.acBotName), pstBot->acName);
  pstP->stCtx.pcMethod = "tools/call";
  pstP->stCtx.pcToolName = pstP->acToolName;
  pstP->stCtx.pcRawBody = pstP->pcRawBody;
  pstP->stCtx.uRawBodyLen = pstP->uRawBodyLen;
  pstDoc = dm_json_read(pstP->pcRawBody, pstP->uRawBodyLen, 0u, &iErr);
  if (NULL == pstDoc)
    bf_mcp__reply_rpc_err(pstP->stCtx.u64ConnID, 400, pstP->stCtx.acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "malformed JSON");
  else
  {
    bf_mcp__set_active_dfx(pstP->stCtx.i64BotID, "tools/call", pstP->acToolName,
                           pstP->stCtx.u64StartMonoMs);
    bf_mcp__dispatch_tool_call(&pstP->stCtx, pstP->acToolName, dm_json_doc_root(pstDoc));
    bf_mcp__clear_active_dfx();
    dm_json_doc_free(pstDoc);
  }
  dm_free_tag(pstP->pcRawBody);
  dm_free_tag(pstP);
}

typedef struct bf_mcp_list_pend
{
  bf_mcp_call_ctx_st stCtx;
} bf_mcp_list_pend_st;

static void bf_mcp__on_list_tier_loaded(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot,
                                        dm_io void *pvUser)
{
  bf_mcp_list_pend_st *pstP = (bf_mcp_list_pend_st *)pvUser;
  bf_mcp_tier_et eTier = BF_MCP_TIER_WORKER;
  const char *pcRolePrompt = NULL;
  uint32 u32AllowMask = BF_MCP_RM_CORE;

  if (NULL == pstP)
    return;
  if (DM_TRUE != g_stMcpSrv.bRunning)
  {
    dm_free_tag(pstP);
    return;
  }
  if (DM_TRUE == bf_mcp_tier_at_least(&pstP->stCtx, BF_MCP_TIER_DIRECTOR))
    eTier = BF_MCP_TIER_DIRECTOR;
  else
    eTier =
        bf_mcp__eval_non_director_tier(pstP->stCtx.i64ProjID, pstP->stCtx.i64BotID, iRc, pstBot);
  uint32 u32VaultMask = bf_chat_bot_get_vault_mask_cached(pstP->stCtx.i64BotID);
  const char *pcPermMode = NULL;
  if ((DM_OK == iRc) && (NULL != pstBot))
  {
    pcRolePrompt = pstBot->acRolePrompt;
    pcPermMode = pstBot->acPermMode;
    u32VaultMask = pstBot->u32VaultFillMask & BF_VAULT_FILL_ALL;
  }
  u32AllowMask = bf_mcp__compute_tools_mask(eTier, pcRolePrompt, pcPermMode, u32VaultMask,
                                            pstP->stCtx.i64BotID);
  bf_mcp__registry_reply_tools_list(&pstP->stCtx, u32AllowMask);
  dm_free_tag(pstP);
}

void bf_mcp__resolve_tier_and_list_tools(dm_in const bf_mcp_call_ctx_st *pstCtx)
{
  bf_mcp_list_pend_st *pstP = NULL;
  int iRc = DM_OK;

  if (NULL == pstCtx)
    return;
  if (pstCtx->i64BotID <= 0)
  {
    bf_mcp_tier_et eTier = bf_mcp_caller_tier(pstCtx);
    bf_mcp__registry_reply_tools_list(pstCtx, bf_mcp__compute_tools_mask(eTier, NULL, NULL, 0u, 0));
    return;
  }
  pstP = (bf_mcp_list_pend_st *)dm_calloc_tag(1u, sizeof(*pstP), BF_MEM_TAG_HTTP);
  if (NULL == pstP)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstP->stCtx = *pstCtx;
  pstP->stCtx.pcMethod = "tools/list";
  pstP->stCtx.pcToolName = NULL;
  pstP->stCtx.pcRawBody = NULL;
  pstP->stCtx.uRawBodyLen = 0u;
  iRc = bf_chat_bot_get(pstCtx->i64BotID, bf_mcp__on_list_tier_loaded, pstP);
  if (DM_OK != iRc)
  {
    bf_mcp_tier_et eTier =
        (DM_TRUE == bf_mcp_tier_at_least(pstCtx, BF_MCP_TIER_DIRECTOR))
            ? BF_MCP_TIER_DIRECTOR
            : bf_mcp__eval_non_director_tier(pstCtx->i64ProjID, pstCtx->i64BotID, iRc, NULL);
    uint32 u32VaultMask = bf_chat_bot_get_vault_mask_cached(pstCtx->i64BotID);
    dm_free_tag(pstP);
    bf_mcp__registry_reply_tools_list(
        pstCtx, bf_mcp__compute_tools_mask(eTier, NULL, NULL, u32VaultMask, pstCtx->i64BotID));
  }
}

void bf_mcp__resolve_tier_and_dispatch_tool(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                            dm_in const char *pcToolName,
                                            dm_in const dm_json_val_t *pstRoot)
{
  bf_mcp_tier_pend_st *pstP = NULL;
  int iRc = DM_OK;

  if ((NULL == pstCtx) || (DM_TRUE == bf_mcp_tier_at_least(pstCtx, BF_MCP_TIER_DIRECTOR)) ||
      (pstCtx->i64BotID <= 0) || (NULL == pstCtx->pcRawBody) || (0u == pstCtx->uRawBodyLen))
  {
    if (NULL != pstCtx)
    {
      bf_mcp_call_ctx_st stDirCtx = *pstCtx;
      stDirCtx.u32VaultFillMask = bf_chat_bot_get_vault_mask_cached(pstCtx->i64BotID);
      bf_mcp__dispatch_tool_call(&stDirCtx, pcToolName, pstRoot);
    }
    else
    {
      bf_mcp__dispatch_tool_call(pstCtx, pcToolName, pstRoot);
    }
    return;
  }
  pstP = (bf_mcp_tier_pend_st *)dm_calloc_tag(1u, sizeof(*pstP), BF_MEM_TAG_HTTP);
  if (NULL != pstP)
    pstP->pcRawBody = (char *)dm_malloc_tag(pstCtx->uRawBodyLen + 1u, BF_MEM_TAG_HTTP);
  if ((NULL == pstP) || (NULL == pstP->pcRawBody))
  {
    dm_free_tag(pstP);
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  memcpy(pstP->pcRawBody, pstCtx->pcRawBody, pstCtx->uRawBodyLen);
  pstP->pcRawBody[pstCtx->uRawBodyLen] = '\0';
  pstP->uRawBodyLen = pstCtx->uRawBodyLen;
  pstP->stCtx = *pstCtx;
  pstP->stCtx.pcMethod = NULL;
  pstP->stCtx.pcToolName = NULL;
  pstP->stCtx.pcRawBody = NULL;
  bf_str_copy(pstP->acToolName, sizeof(pstP->acToolName), pcToolName);
  iRc = bf_chat_bot_get(pstCtx->i64BotID, bf_mcp__on_caller_tier_loaded, pstP);
  if (DM_OK != iRc)
  {
    bf_mcp_call_ctx_st stFallback = *pstCtx;
    dm_free_tag(pstP->pcRawBody);
    dm_free_tag(pstP);
    stFallback.bIsManager = DM_FALSE;
    stFallback.eCallerTier =
        bf_mcp__eval_non_director_tier(pstCtx->i64ProjID, pstCtx->i64BotID, iRc, NULL);
    stFallback.u32VaultFillMask = bf_chat_bot_get_vault_mask_cached(pstCtx->i64BotID);
    bf_mcp__dispatch_tool_call(&stFallback, pcToolName, pstRoot);
  }
}

/* ========================================================================== */
/* 2. 定时日程写操作三档鉴权与跨项目同域隔离校验                               */
/* ========================================================================== */

typedef struct bf_mcp_sched_reply_ctx
{
  dm_conn_id_t u64ConnID;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
} bf_mcp_sched_reply_ctx_st;

static bf_mcp_sched_reply_ctx_st *bf_mcp__sched_reply_new(dm_in dm_conn_id_t u64ConnID,
                                                          dm_in const char *pcRpcIDRaw)
{
  bf_mcp_sched_reply_ctx_st *pstA =
      (bf_mcp_sched_reply_ctx_st *)dm_calloc_tag(1u, sizeof(*pstA), BF_MEM_TAG_HTTP);
  if (NULL == pstA)
  {
    bf_mcp__reply_rpc_err(u64ConnID, 500, pcRpcIDRaw, DM_ALLOC, "out of memory");
    return NULL;
  }
  pstA->u64ConnID = u64ConnID;
  bf_str_copy(pstA->acRpcIDRaw, sizeof(pstA->acRpcIDRaw), pcRpcIDRaw);
  return pstA;
}

typedef struct bf_mcp_sched_op_chk
{
  dm_conn_id_t u64ConnID;
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64SchedID;
  bf_mcp_tier_et eCallerTier;
  bool_t bIsDelete;
  bool_t bEnabled;
  bool_t bRunNow;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  char acExpr[128];
  char acTimezone[64];
  char *pcPrompt;
} bf_mcp_sched_op_chk_st;

static void bf_mcp__sched_chk_free(dm_io bf_mcp_sched_op_chk_st *pstC)
{
  if (NULL == pstC)
    return;
  if (NULL != pstC->pcPrompt)
  {
    dm_free_tag(pstC->pcPrompt);
    pstC->pcPrompt = NULL;
  }
  dm_free_tag(pstC);
}

static void bf_mcp__on_sched_upsert_done(dm_in int iRc,
                                         dm_in const bf_task_schedule_upsert_res_st *pstRes,
                                         dm_io void *pvUser)
{
  bf_mcp_sched_reply_ctx_st *pstA = (bf_mcp_sched_reply_ctx_st *)pvUser;
  char acResp[320];

  if (NULL == pstA)
    return;
  if ((DM_OK != iRc) || (NULL == pstRes))
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iRc), pstA->acRpcIDRaw,
                          (DM_OK != iRc) ? iRc : DM_FAILD, bf_errno_name(iRc));
    dm_free_tag(pstA);
    return;
  }
  (void)snprintf(acResp, sizeof(acResp),
                 "{\"ok\":true,\"id\":%lld,\"schedule_id\":%lld,\"sched_uid\":\"%s\","
                 "\"next_run_ms\":%lld,\"triggered_now\":%s,\"last_status\":\"%s\"}",
                 (long long)pstRes->i64ID, (long long)pstRes->i64ID, pstRes->acSchedUID,
                 (long long)pstRes->i64NextRunMs,
                 (DM_TRUE == pstRes->bTriggeredNow) ? "true" : "false",
                 (DM_TRUE == pstRes->bTriggeredNow) ? "ok" : "");
  bf_mcp__reply_tool_ok(pstA->u64ConnID, pstA->acRpcIDRaw, acResp);
  dm_free_tag(pstA);
}

static void bf_mcp__on_sched_del_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_mcp_sched_reply_ctx_st *pstA = (bf_mcp_sched_reply_ctx_st *)pvUser;

  if (NULL == pstA)
    return;
  if (DM_OK != iRc)
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iRc), pstA->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
  else
    bf_mcp__reply_tool_ok(pstA->u64ConnID, pstA->acRpcIDRaw, "{\"ok\":true}");
  dm_free_tag(pstA);
}

static void bf_mcp__sched_chk_fail(dm_io bf_mcp_sched_op_chk_st *pstC, dm_in int iHttp,
                                   dm_in int iCode, dm_in const char *pcMsg)
{
  bf_mcp__reply_rpc_err(pstC->u64ConnID, iHttp, pstC->acRpcIDRaw, iCode, pcMsg);
  bf_mcp__sched_chk_free(pstC);
}

static void bf_mcp__on_sched_proj_checked(dm_in int iRc,
                                          dm_in const bf_task_schedule_list_res_st *pstRes,
                                          dm_io void *pvUser)
{
  bf_mcp_sched_op_chk_st *pstC = (bf_mcp_sched_op_chk_st *)pvUser;
  const bf_task_schedule_st *pstHit = NULL;
  bf_mcp_sched_reply_ctx_st *pstA = NULL;
  uint32 u32I = 0u;
  int iOpRc = DM_OK;

  if (NULL == pstC)
    return;
  if ((DM_OK != iRc) || (NULL == pstRes))
  {
    int iErr = (DM_OK != iRc) ? iRc : DM_FAILD;
    bf_mcp__sched_chk_fail(pstC, bf_mcp__http_status_for_err(iErr), iErr, bf_errno_name(iErr));
    return;
  }
  for (u32I = 0u; u32I < pstRes->u32Count; u32I++)
  {
    if (pstRes->pstItems[u32I].i64ID == pstC->i64SchedID)
    {
      pstHit = &pstRes->pstItems[u32I];
      break;
    }
  }
  if (NULL == pstHit)
  {
    bf_mcp__sched_chk_fail(pstC, 404, BF_TASK_E_NOT_FOUND, bf_errno_name(BF_TASK_E_NOT_FOUND));
    return;
  }
  if (pstHit->i64ProjID != pstC->i64ProjID)
  {
    bf_mcp__sched_chk_fail(pstC, 403, BF_MCP_E_FORBIDDEN,
                           (DM_TRUE == pstC->bIsDelete)
                               ? "cannot delete schedule from another project"
                               : "cannot update schedule from another project");
    return;
  }
  pstA = bf_mcp__sched_reply_new(pstC->u64ConnID, pstC->acRpcIDRaw);
  if (NULL == pstA)
  {
    bf_mcp__sched_chk_free(pstC);
    return;
  }
  if (DM_TRUE == pstC->bIsDelete)
  {
    int64 i64ScopedProjID = (BF_MCP_TIER_DIRECTOR == pstC->eCallerTier) ? 0 : pstC->i64ProjID;
    iOpRc = bf_task_schedule_delete_scoped(pstC->i64SchedID, i64ScopedProjID,
                                           bf_mcp__on_sched_del_done, pstA);
  }
  else
  {
    bf_task_schedule_upsert_req_st stReq = {
        .i64ID = pstC->i64SchedID,
        .i64ProjID = pstC->i64ProjID,
        .i64BotID = pstC->i64BotID,
        .pcExpr = pstC->acExpr,
        .pcTimezone = ('\0' != pstC->acTimezone[0]) ? pstC->acTimezone : NULL,
        .pcPrompt = (NULL != pstC->pcPrompt) ? pstC->pcPrompt : "",
        .bEnabled = pstC->bEnabled,
        .bRunNow = pstC->bRunNow};
    iOpRc = bf_task_schedule_upsert(&stReq, bf_mcp__on_sched_upsert_done, pstA);
  }
  if (DM_OK != iOpRc)
  {
    dm_free_tag(pstA);
    bf_mcp__sched_chk_fail(pstC, bf_mcp__http_status_for_err(iOpRc), iOpRc, bf_errno_name(iOpRc));
    return;
  }
  bf_mcp__sched_chk_free(pstC);
}

static bf_mcp_sched_op_chk_st *bf_mcp__sched_chk_new(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                                     dm_in int64 i64SchedID, dm_in bool_t bIsDelete)
{
  bf_mcp_sched_op_chk_st *pstC =
      (bf_mcp_sched_op_chk_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_MEM_TAG_HTTP);
  if (NULL == pstC)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return NULL;
  }
  pstC->u64ConnID = pstCtx->u64ConnID;
  pstC->i64ProjID = pstCtx->i64ProjID;
  pstC->i64BotID = pstCtx->i64BotID;
  pstC->i64SchedID = i64SchedID;
  pstC->eCallerTier = bf_mcp_caller_tier(pstCtx);
  pstC->bIsDelete = bIsDelete;
  bf_str_copy(pstC->acRpcIDRaw, sizeof(pstC->acRpcIDRaw), pstCtx->acRpcIDRaw);
  return pstC;
}

static void bf_mcp__sched_submit_proj_chk(dm_io bf_mcp_sched_op_chk_st *pstC)
{
  int iRc = bf_task_schedule_list(0, 0, bf_mcp__on_sched_proj_checked, pstC);
  if (DM_OK != iRc)
    bf_mcp__sched_chk_fail(pstC, bf_mcp__http_status_for_err(iRc), iRc, bf_errno_name(iRc));
}

void bf_mcp__tool_sched_upsert(dm_in const bf_mcp_call_ctx_st *pstCtx,
                               dm_in const dm_json_val_t *pstRoot)
{
  const char *pcExpr = dm_json_str(pstRoot, "/params/arguments/expr", "");
  const char *pcPrompt = dm_json_str(pstRoot, "/params/arguments/prompt", "");
  int64 i64SchedID = dm_json_int(pstRoot, "/params/arguments/id",
                                 dm_json_int(pstRoot, "/params/arguments/schedule_id", 0));
  int64 i64BotID = dm_json_int(pstRoot, "/params/arguments/bot_id", pstCtx->i64BotID);
  bool_t bEnabled = dm_json_bool(pstRoot, "/params/arguments/enabled", DM_TRUE);
  bool_t bRunNow = dm_json_bool(pstRoot, "/params/arguments/run_now", DM_FALSE);
  const char *pcTz = dm_json_str(pstRoot, "/params/arguments/timezone", NULL);

  if (DM_TRUE !=
      bf_mcp__require_tier(pstCtx, BF_MCP_TIER_FOREMAN,
                           "botflow_task_schedule_upsert requires foreman or director bot"))
    return;
  if (('\0' == pcExpr[0]) || ('\0' == pcPrompt[0]))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing expr or prompt");
    return;
  }
  if (DM_TRUE != bf_mcp__check_text_limit(pstCtx, "prompt", pcPrompt, BF_TASK_PROMPT_CAP))
    return;
  if (i64SchedID > 0)
  {
    bf_mcp_sched_op_chk_st *pstC = bf_mcp__sched_chk_new(pstCtx, i64SchedID, DM_FALSE);
    size_t uPLen = strlen(pcPrompt);
    if (NULL == pstC)
      return;
    pstC->pcPrompt = (char *)dm_malloc_tag(uPLen + 1u, BF_MEM_TAG_HTTP);
    if (NULL == pstC->pcPrompt)
    {
      bf_mcp__sched_chk_fail(pstC, 500, DM_ALLOC, "out of memory");
      return;
    }
    memcpy(pstC->pcPrompt, pcPrompt, uPLen + 1u);
    pstC->i64BotID = i64BotID;
    pstC->bEnabled = bEnabled;
    pstC->bRunNow = bRunNow;
    bf_str_copy(pstC->acExpr, sizeof(pstC->acExpr), pcExpr);
    bf_str_copy(pstC->acTimezone, sizeof(pstC->acTimezone), (NULL != pcTz) ? pcTz : "");
    bf_mcp__sched_submit_proj_chk(pstC);
    return;
  }
  {
    bf_mcp_sched_reply_ctx_st *pstA =
        bf_mcp__sched_reply_new(pstCtx->u64ConnID, pstCtx->acRpcIDRaw);
    bf_task_schedule_upsert_req_st stReq = {.i64ProjID = pstCtx->i64ProjID,
                                            .i64BotID = i64BotID,
                                            .pcExpr = pcExpr,
                                            .pcTimezone = pcTz,
                                            .pcPrompt = pcPrompt,
                                            .bEnabled = bEnabled,
                                            .bRunNow = bRunNow};
    int iRc = DM_OK;
    if (NULL == pstA)
      return;
    iRc = bf_task_schedule_upsert(&stReq, bf_mcp__on_sched_upsert_done, pstA);
    if (DM_OK != iRc)
    {
      dm_free_tag(pstA);
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                            iRc, bf_errno_name(iRc));
    }
  }
}

#define BF_MCP_SCHED_FWD_TMO_MS 12000u

typedef struct bf_mcp_sched_del_ctx
{
  dm_conn_id_t u64ConnID;
  int64 i64ProjID;
  int64 i64ReqID;
  int64 i64LocalID;
  bf_mcp_tier_et eCallerTier;
  bool_t bFoundLocal;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  char acSchedUID[BF_TASK_UID_CAP];
  char acProjUID[BF_TASK_UID_CAP];
} bf_mcp_sched_del_ctx_st;

static void bf_mcp__on_sched_del_local_clean(dm_in int iRc, dm_io void *pvUser)
{
  bf_mcp_sched_del_ctx_st *pstD = (bf_mcp_sched_del_ctx_st *)pvUser;

  if (NULL == pstD)
    return;
  if ((DM_OK == iRc) || (BF_TASK_E_NOT_FOUND == iRc))
    bf_mcp__reply_tool_ok(pstD->u64ConnID, pstD->acRpcIDRaw, "{\"ok\":true}");
  else
    bf_mcp__reply_rpc_err(pstD->u64ConnID, bf_mcp__http_status_for_err(iRc), pstD->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
  dm_free_tag(pstD);
}

static void bf_mcp__sched_del_local_run(dm_io bf_mcp_sched_del_ctx_st *pstD)
{
  bf_mcp_sched_reply_ctx_st *pstA = NULL;
  int64 i64ScopedProjID = (BF_MCP_TIER_DIRECTOR == pstD->eCallerTier) ? 0 : pstD->i64ProjID;
  int64 i64ID = (pstD->i64LocalID > 0) ? pstD->i64LocalID : pstD->i64ReqID;
  const char *pcUID = ('\0' != pstD->acSchedUID[0]) ? pstD->acSchedUID : NULL;
  int iRc = DM_OK;

  if (DM_FALSE == pstD->bFoundLocal)
  {
    bf_mcp__reply_rpc_err(pstD->u64ConnID, 404, pstD->acRpcIDRaw, BF_TASK_E_NOT_FOUND,
                          bf_errno_name(BF_TASK_E_NOT_FOUND));
    dm_free_tag(pstD);
    return;
  }
  pstA = bf_mcp__sched_reply_new(pstD->u64ConnID, pstD->acRpcIDRaw);
  if (NULL == pstA)
  {
    dm_free_tag(pstD);
    return;
  }
  iRc = bf_task_schedule_delete_ex(i64ID, pcUID, i64ScopedProjID, NULL, bf_mcp__on_sched_del_done,
                                   pstA);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstA);
    bf_mcp__reply_rpc_err(pstD->u64ConnID, bf_mcp__http_status_for_err(iRc), pstD->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
  }
  dm_free_tag(pstD);
}

static void bf_mcp__on_sched_del_fwd_resp(dm_in int iRc, dm_in const char *pcResp,
                                          dm_in size_t uLen, dm_io void *pvUser)
{
  bf_mcp_sched_del_ctx_st *pstD = (bf_mcp_sched_del_ctx_st *)pvUser;

  (void)pcResp;
  (void)uLen;
  if (NULL == pstD)
    return;
  if (DM_OK == iRc)
  {
    const char *pcUID = ('\0' != pstD->acSchedUID[0]) ? pstD->acSchedUID : NULL;
    if ((pstD->i64LocalID > 0) || (NULL != pcUID))
    {
      if (DM_OK == bf_task_schedule_delete_ex(pstD->i64LocalID, pcUID, 0, NULL,
                                              bf_mcp__on_sched_del_local_clean, pstD))
        return;
    }
    bf_mcp__reply_tool_ok(pstD->u64ConnID, pstD->acRpcIDRaw, "{\"ok\":true}");
    dm_free_tag(pstD);
    return;
  }
  if ((DM_TIMEOUT == iRc) || (BF_CLUSTER_E_DEVICE_OFFLINE == iRc))
  {
    bf_mcp__sched_del_local_run(pstD);
    return;
  }
  bf_mcp__reply_rpc_err(pstD->u64ConnID, bf_mcp__http_status_for_err(iRc), pstD->acRpcIDRaw, iRc,
                        bf_errno_name(iRc));
  dm_free_tag(pstD);
}

static void bf_mcp__sched_del_fwd_primary(dm_io bf_mcp_sched_del_ctx_st *pstD)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  int iRc = DM_OK;

  if ('\0' != pstD->acSchedUID[0])
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"sched_uid\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstD->acSchedUID);
  }
  else
  {
    char acHead[64];
    (void)snprintf(acHead, sizeof(acHead), "{\"id\":%lld", (long long)pstD->i64ReqID);
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  }
  if ((DM_OK == iRc) && ('\0' != pstD->acProjUID[0]))
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"proj_uid\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstD->acProjUID);
  }
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
  if ((DM_OK != iRc) || (NULL == pcBuf))
  {
    dm_free_tag(pcBuf);
    bf_mcp__reply_rpc_err(pstD->u64ConnID, 500, pstD->acRpcIDRaw, DM_ALLOC, "out of memory");
    dm_free_tag(pstD);
    return;
  }
  iRc = bf_svc_sync_rpc_call_primary(BF_RPC_TASK_SCHEDULE_DELETE, 0u, pcBuf, uLen,
                                     BF_MCP_SCHED_FWD_TMO_MS, bf_mcp__on_sched_del_fwd_resp, pstD);
  dm_free_tag(pcBuf);
  if (DM_OK != iRc)
    bf_mcp__sched_del_local_run(pstD);
}

static void bf_mcp__on_sched_del_lookup(dm_in int iRc, dm_in int64 i64FoundID,
                                        dm_in const char *pcFoundUID, dm_in int64 i64FoundProjID,
                                        dm_in const char *pcFoundProjUID, dm_io void *pvUser)
{
  bf_mcp_sched_del_ctx_st *pstD = (bf_mcp_sched_del_ctx_st *)pvUser;
  char acPrimaryDev[BF_CLUSTER_DEV_ID_CAP];

  if (NULL == pstD)
    return;
  if ((DM_OK != iRc) && (BF_TASK_E_NOT_FOUND != iRc))
  {
    bf_mcp__reply_rpc_err(pstD->u64ConnID, bf_mcp__http_status_for_err(iRc), pstD->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    dm_free_tag(pstD);
    return;
  }
  if (DM_OK == iRc)
  {
    if (i64FoundProjID != pstD->i64ProjID)
    {
      bf_mcp__reply_rpc_err(pstD->u64ConnID, 403, pstD->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                            "cannot delete schedule from another project");
      dm_free_tag(pstD);
      return;
    }
    pstD->bFoundLocal = DM_TRUE;
    pstD->i64LocalID = i64FoundID;
    if (('\0' == pstD->acSchedUID[0]) && (NULL != pcFoundUID) && ('\0' != pcFoundUID[0]))
      bf_str_copy(pstD->acSchedUID, sizeof(pstD->acSchedUID), pcFoundUID);
  }
  if ((NULL != pcFoundProjUID) && ('\0' != pcFoundProjUID[0]))
    bf_str_copy(pstD->acProjUID, sizeof(pstD->acProjUID), pcFoundProjUID);
  if ((DM_TRUE == bf_svc_sync_rpc_resolve_primary(acPrimaryDev, sizeof(acPrimaryDev))) &&
      (DM_TRUE == bf_svc_sync_has_authed_peer(acPrimaryDev)))
  {
    bf_mcp__sched_del_fwd_primary(pstD);
    return;
  }
  bf_mcp__sched_del_local_run(pstD);
}

void bf_mcp__tool_sched_delete(dm_in const bf_mcp_call_ctx_st *pstCtx,
                               dm_in const dm_json_val_t *pstRoot)
{
  int64 i64ID = dm_json_int(pstRoot, "/params/arguments/id",
                            dm_json_int(pstRoot, "/params/arguments/schedule_id", 0));
  const char *pcSchedUID = dm_json_str(pstRoot, "/params/arguments/sched_uid", NULL);
  bool_t bHasUID = ((NULL != pcSchedUID) && ('\0' != pcSchedUID[0])) ? DM_TRUE : DM_FALSE;
  bf_mcp_sched_del_ctx_st *pstD = NULL;
  int iRc = DM_OK;

  if (DM_TRUE !=
      bf_mcp__require_tier(pstCtx, BF_MCP_TIER_FOREMAN,
                           "botflow_task_schedule_delete requires foreman or director bot"))
    return;
  if ((i64ID <= 0) && (DM_FALSE == bHasUID))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing schedule id or sched_uid");
    return;
  }
  pstD = (bf_mcp_sched_del_ctx_st *)dm_calloc_tag(1u, sizeof(*pstD), BF_MEM_TAG_HTTP);
  if (NULL == pstD)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstD->u64ConnID = pstCtx->u64ConnID;
  pstD->i64ProjID = pstCtx->i64ProjID;
  pstD->i64ReqID = i64ID;
  pstD->eCallerTier = bf_mcp_caller_tier(pstCtx);
  bf_str_copy(pstD->acRpcIDRaw, sizeof(pstD->acRpcIDRaw), pstCtx->acRpcIDRaw);
  if (DM_TRUE == bHasUID)
    bf_str_copy(pstD->acSchedUID, sizeof(pstD->acSchedUID), pcSchedUID);
  iRc = bf_task_sched_lookup_uid_async(i64ID, (DM_TRUE == bHasUID) ? pcSchedUID : NULL,
                                       pstCtx->i64ProjID, bf_mcp__on_sched_del_lookup, pstD);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstD->u64ConnID, bf_mcp__http_status_for_err(iRc), pstD->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    dm_free_tag(pstD);
  }
}
