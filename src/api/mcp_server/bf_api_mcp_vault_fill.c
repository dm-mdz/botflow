/**
 ******************************************************************************
 * @file    bf_api_mcp_vault_fill.c
 * @brief   BF-750 密码箱运行期授权卡等待桥（browser_autofill / term_write_secret
 *          异步卡片挂起恢复、Bot 名称补齐及 MCP 停服清理）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.mcp.vault_fill"

#include "bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "common/bf_jbuf.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <stdio.h>
#include <string.h>

void bf_mcp__fill_bot_name(dm_in const bf_mcp_call_ctx_st *pstCtx, dm_out char *pcOut,
                           dm_in size_t uCap)
{
  if ((NULL == pcOut) || (0u == uCap))
    return;
  pcOut[0] = '\0';
  if (NULL == pstCtx)
    return;
  if ('\0' != pstCtx->acBotName[0])
    bf_str_copy(pcOut, uCap, pstCtx->acBotName);
  else if (pstCtx->i64BotID > 0)
    (void)snprintf(pcOut, uCap, "bot#%lld", (long long)pstCtx->i64BotID);
  else
    bf_str_copy(pcOut, uCap, "bot");
}

typedef struct bf_mcp_vault_fill_wait
{
  bool_t bIsTerm;
  bf_mcp_call_ctx_st stCtx;
  uint32 u32TermID;
  bool_t bAppendNl;
  char acRefID[65];
  char acOrigin[256];
  char acUrl[512];
  char acSel[256];
  uint32 u32TmoMs;
} bf_mcp_vault_fill_wait_st;

static void bf_mcp__on_vault_fill_card_resumed(dm_in int iRc,
                                               dm_in bf_vault_card_decision_et eDecision,
                                               dm_in const char *pcGrantIDOpt, dm_io void *pvUser)
{
  bf_mcp_vault_fill_wait_st *pstW = (bf_mcp_vault_fill_wait_st *)pvUser;
  (void)pcGrantIDOpt;
  if (NULL == pstW)
    return;
  if ((DM_OK == iRc) && (BF_VAULT_DEC_DENY != eDecision))
  {
    if (DM_TRUE == pstW->bIsTerm)
      bf_mcp__vault_term_secret_exec_now(&pstW->stCtx, pstW->u32TermID, pstW->acRefID,
                                         pstW->bAppendNl);
    else
      bf_mcp__vault_autofill_exec_now(&pstW->stCtx, pstW->acRefID, pstW->acOrigin, pstW->acUrl,
                                      pstW->acSel, pstW->u32TmoMs);
  }
  else if (DM_CANCELLED != iRc)
  {
    bf_mcp__audit_vault_fill(pstW->stCtx.i64ProjID, pstW->stCtx.i64BotID, "vault_fill_denied",
                             (DM_TRUE == pstW->bIsTerm) ? "botflow_tool_term_write_secret"
                                                        : "botflow_browser_autofill",
                             (DM_TIMEOUT == iRc) ? "card_timeout" : "human_denied");
    bf_mcp__reply_rpc_err(
        pstW->stCtx.u64ConnID, (DM_TIMEOUT == iRc) ? 408 : 403, pstW->stCtx.acRpcIDRaw,
        (DM_TIMEOUT == iRc) ? DM_TIMEOUT : BF_MCP_E_FORBIDDEN,
        (DM_TIMEOUT == iRc) ? "vault grant approval timed out" : "vault grant denied by human");
  }
  dm_free_tag(pstW);
}

static void bf_mcp__vault_fill_submit_card(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                           dm_io bf_mcp_vault_fill_wait_st *pstW,
                                           dm_in const char *pcUsage, dm_in const char *pcScope)
{
  bf_vault_card_req_st stCard;
  char acBotName[128];
  int iRc = DM_OK;

  pstW->stCtx = *pstCtx;
  pstW->stCtx.pcMethod = NULL;
  pstW->stCtx.pcToolName = NULL;
  pstW->stCtx.pcRawBody = NULL;
  pstW->stCtx.uRawBodyLen = 0u;
  bf_mcp__fill_bot_name(pstCtx, acBotName, sizeof(acBotName));

  memset(&stCard, 0, sizeof(stCard));
  stCard.i64ProjID = pstCtx->i64ProjID;
  stCard.i64BotID = pstCtx->i64BotID;
  stCard.pcBotName = acBotName;
  stCard.pcRefID = pstW->acRefID;
  stCard.pcUsageKind = pcUsage;
  stCard.pcScopePattern = pcScope;
  stCard.u64McpConnID = (uint64)pstCtx->u64ConnID;
  iRc = gate_vault_card_request(&stCard, bf_mcp__on_vault_fill_card_resumed, pstW, NULL, 0u);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    return;
  }
  (void)bf_mcp__sse_wait_upgrade(pstCtx->u64ConnID, pstCtx->bAcceptSse);
}

void bf_mcp__vault_autofill_request_card(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                         dm_in const char *pcRefID, dm_in const char *pcOrigin,
                                         dm_in const char *pcUrl, dm_in const char *pcSel,
                                         dm_in uint32 u32TmoMs)
{
  bf_mcp_vault_fill_wait_st *pstW =
      (bf_mcp_vault_fill_wait_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_MEM_TAG_HTTP);
  if (NULL == pstW)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstW->bIsTerm = DM_FALSE;
  bf_str_copy(pstW->acRefID, sizeof(pstW->acRefID), pcRefID);
  bf_str_copy(pstW->acOrigin, sizeof(pstW->acOrigin), pcOrigin);
  bf_str_copy(pstW->acUrl, sizeof(pstW->acUrl), (NULL != pcUrl) ? pcUrl : "");
  bf_str_copy(pstW->acSel, sizeof(pstW->acSel), (NULL != pcSel) ? pcSel : "");
  pstW->u32TmoMs = u32TmoMs;
  bf_mcp__vault_fill_submit_card(pstCtx, pstW, "browser_autofill", pstW->acOrigin);
}

void bf_mcp__vault_term_secret_request_card(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                            dm_in uint32 u32TermID, dm_in const char *pcRefID,
                                            dm_in bool_t bAppendNl)
{
  bf_mcp_vault_fill_wait_st *pstW =
      (bf_mcp_vault_fill_wait_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_MEM_TAG_HTTP);
  if (NULL == pstW)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstW->bIsTerm = DM_TRUE;
  pstW->u32TermID = u32TermID;
  pstW->bAppendNl = bAppendNl;
  bf_str_copy(pstW->acRefID, sizeof(pstW->acRefID), pcRefID);
  bf_mcp__vault_fill_submit_card(pstCtx, pstW, "term_secret", "*");
}

void bf_mcp__exec_vault_drop_conn(dm_in dm_conn_id_t u64ConnID)
{
  gate_vault_card_cancel_conn((uint64)u64ConnID);
}

void bf_mcp__exec_vault_clear(void)
{
  gate_vault_card_cancel_all();
}

typedef struct bf_mcp_vault_prereq_wait
{
  bf_mcp_call_ctx_st stCtx;
  char acRefID[65];
  char acUsageKind[32];
  char acScope[256];
} bf_mcp_vault_prereq_wait_st;

static bool_t bf_mcp__vault_find_grant_by_id(dm_in const char *pcRefID, dm_in int64 i64BotID,
                                             dm_in const char *pcGrantID,
                                             dm_out bf_sec_vault_grant_st *pstOut)
{
  bf_sec_vault_grant_st astList[32];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  if ((NULL == pcGrantID) || ('\0' == pcGrantID[0]) || (NULL == pstOut))
    return DM_FALSE;
  memset(astList, 0, sizeof(astList));
  if (DM_OK != gate_vault_grant_list(pcRefID, i64BotID, DM_FALSE, astList, 32u, &u32Cnt))
    return DM_FALSE;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(astList[u32I].acGrantID, pcGrantID))
    {
      *pstOut = astList[u32I];
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static int64 bf_mcp__vault_eff_ttl_sec(dm_in const bf_sec_vault_grant_st *pstG)
{
  int64 i64SpanMs = 0;
  int64 i64Sec = 0;

  if ((NULL == pstG) || (pstG->i64ExpiresMs <= 0) || (pstG->i64CreatedMs <= 0) ||
      (pstG->i64ExpiresMs <= pstG->i64CreatedMs))
    return (int64)BF_VAULT_LEASE_TTL_SEC;
  i64SpanMs = pstG->i64ExpiresMs - pstG->i64CreatedMs;
  i64Sec = (i64SpanMs + 999LL) / 1000LL;
  if (i64Sec > (int64)BF_VAULT_LEASE_TTL_SEC)
    i64Sec = (int64)BF_VAULT_LEASE_TTL_SEC;
  return i64Sec;
}

static void bf_mcp__reply_vault_prereq_ok(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                          dm_in bool_t bReused, dm_in const char *pcRefID,
                                          dm_in const char *pcGrantID, dm_in const char *pcMode,
                                          dm_in const char *pcUsage, dm_in const char *pcScope,
                                          dm_in int64 i64ExpMs, dm_in int64 i64RemMs,
                                          dm_in int64 i64TtlSec)
{
  bf_jbuf_st stB;

  if (DM_OK != bf_jbuf_init(&stB, 384u, BF_MEM_TAG_HTTP))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  (void)bf_jbuf_append_s(&stB, "{\"ok\":true,\"granted\":true,\"reused\":");
  (void)bf_jbuf_append_s(&stB, (DM_TRUE == bReused) ? "true" : "false");
  (void)bf_jbuf_append_s(&stB, ",\"ref_id\":");
  (void)bf_jbuf_append_json_str(&stB, pcRefID);
  (void)bf_jbuf_append_s(&stB, ",\"grant_id\":");
  (void)bf_jbuf_append_json_str(&stB, (NULL != pcGrantID) ? pcGrantID : "");
  (void)bf_jbuf_append_s(&stB, ",\"mode\":");
  (void)bf_jbuf_append_json_str(&stB, (NULL != pcMode) ? pcMode : "lease");
  (void)bf_jbuf_append_s(&stB, ",\"usage_kind\":");
  (void)bf_jbuf_append_json_str(&stB, (NULL != pcUsage) ? pcUsage : "*");
  (void)bf_jbuf_append_s(&stB, ",\"scope_pattern\":");
  (void)bf_jbuf_append_json_str(&stB, (NULL != pcScope) ? pcScope : "*");
  (void)bf_jbuf_append_s(&stB, ",\"expires_ms\":");
  (void)bf_jbuf_append_i64(&stB, i64ExpMs);
  if (DM_TRUE == bReused)
  {
    (void)bf_jbuf_append_s(&stB, ",\"remaining_ms\":");
    (void)bf_jbuf_append_i64(&stB, i64RemMs);
  }
  (void)bf_jbuf_append_s(&stB, ",\"lease_ttl_sec\":");
  (void)bf_jbuf_append_i64(&stB, i64TtlSec);
  (void)bf_jbuf_append_c(&stB, '}');
  bf_mcp__reply_tool_ok(pstCtx->u64ConnID, pstCtx->acRpcIDRaw,
                        (NULL != stB.pcBuf) ? stB.pcBuf : "{\"ok\":true,\"granted\":true}");
  bf_jbuf_fini(&stB);
}

static void bf_mcp__on_vault_prereq_resumed(dm_in int iRc,
                                            dm_in bf_vault_card_decision_et eDecision,
                                            dm_in const char *pcGrantIDOpt, dm_io void *pvUser)
{
  bf_mcp_vault_prereq_wait_st *pstW = (bf_mcp_vault_prereq_wait_st *)pvUser;
  bf_sec_vault_grant_st stG;
  int64 i64Exp = 0;

  if (NULL == pstW)
    return;
  if ((DM_OK == iRc) && (BF_VAULT_DEC_DENY != eDecision))
  {
    memset(&stG, 0, sizeof(stG));
    if (DM_TRUE ==
        bf_mcp__vault_find_grant_by_id(pstW->acRefID, pstW->stCtx.i64BotID, pcGrantIDOpt, &stG))
      i64Exp = stG.i64ExpiresMs;
    else if (DM_TRUE == gate_vault_grant_peek_lease(pstW->acRefID, pstW->stCtx.i64BotID, NULL, NULL,
                                                    pstW->acUsageKind, pstW->acScope,
                                                    bf_now_utc_ms(), &stG))
      i64Exp = stG.i64ExpiresMs;
    bf_mcp__reply_vault_prereq_ok(
        &pstW->stCtx, DM_FALSE, pstW->acRefID, pcGrantIDOpt,
        (BF_VAULT_DEC_ALLOW_ONCE == eDecision) ? "once" : "lease",
        ('\0' != stG.acUsageKind[0]) ? stG.acUsageKind : pstW->acUsageKind,
        ('\0' != stG.acScopePattern[0]) ? stG.acScopePattern : pstW->acScope, i64Exp, 0,
        bf_mcp__vault_eff_ttl_sec(&stG));
  }
  else if (DM_CANCELLED != iRc)
  {
    bf_mcp__reply_rpc_err(
        pstW->stCtx.u64ConnID, (DM_TIMEOUT == iRc) ? 408 : 403, pstW->stCtx.acRpcIDRaw,
        (DM_TIMEOUT == iRc) ? DM_TIMEOUT : BF_MCP_E_FORBIDDEN,
        (DM_TIMEOUT == iRc) ? "vault grant approval timed out" : "vault grant denied by human");
  }
  dm_free_tag(pstW);
}

void bf_mcp__tool_sec_vault_request_access(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                           dm_in const dm_json_val_t *pstRoot)
{
  const char *pcRefID = dm_json_str(pstRoot, "/params/arguments/ref_id", "");
  const char *pcUsage = dm_json_str(pstRoot, "/params/arguments/usage_kind", "*");
  const char *pcScope = dm_json_str(pstRoot, "/params/arguments/scope_pattern", "*");
  const char *pcReason = dm_json_str(pstRoot, "/params/arguments/reason", "");
  int64 i64ConvID = dm_json_int(pstRoot, "/params/arguments/conv_id", 0);
  int64 i64Now = bf_now_utc_ms();
  bf_sec_vault_meta_st stMeta;
  bf_sec_vault_grant_st stActive;
  bf_mcp_vault_prereq_wait_st *pstW = NULL;
  bf_vault_card_req_st stCard;
  char acBotName[128];
  int iRc = DM_OK;

  if ('\0' == pcRefID[0])
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing ref_id");
    return;
  }
  if ('\0' == pcUsage[0])
    pcUsage = "*";
  if ((0 != strcmp(pcUsage, "*")) && (0 != strcmp(pcUsage, "vault_run")) &&
      (0 != strcmp(pcUsage, "term_secret")) && (0 != strcmp(pcUsage, "browser_autofill")))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "invalid usage_kind");
    return;
  }
  if ('\0' == pcScope[0])
    pcScope = "*";
  memset(&stMeta, 0, sizeof(stMeta));
  iRc = gate_vault_fetch_meta(pcRefID, &stMeta);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    return;
  }

  /* 30 分钟内已有活跃租约则 0 弹窗直接复用返回 */
  memset(&stActive, 0, sizeof(stActive));
  if (DM_TRUE == gate_vault_grant_peek_lease(pcRefID, pstCtx->i64BotID, NULL, NULL, pcUsage,
                                             pcScope, i64Now, &stActive))
  {
    int64 i64Rem = (stActive.i64ExpiresMs > i64Now) ? (stActive.i64ExpiresMs - i64Now) : 0;
    bf_mcp__reply_vault_prereq_ok(pstCtx, DM_TRUE, pcRefID, stActive.acGrantID, stActive.acMode,
                                  stActive.acUsageKind, stActive.acScopePattern,
                                  stActive.i64ExpiresMs, i64Rem,
                                  bf_mcp__vault_eff_ttl_sec(&stActive));
    return;
  }

  pstW = (bf_mcp_vault_prereq_wait_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_MEM_TAG_HTTP);
  if (NULL == pstW)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstW->stCtx = *pstCtx;
  pstW->stCtx.pcMethod = NULL;
  pstW->stCtx.pcToolName = NULL;
  pstW->stCtx.pcRawBody = NULL;
  pstW->stCtx.uRawBodyLen = 0u;
  bf_str_copy(pstW->acRefID, sizeof(pstW->acRefID), pcRefID);
  bf_str_copy(pstW->acUsageKind, sizeof(pstW->acUsageKind), pcUsage);
  bf_str_copy(pstW->acScope, sizeof(pstW->acScope), pcScope);
  bf_mcp__fill_bot_name(pstCtx, acBotName, sizeof(acBotName));

  memset(&stCard, 0, sizeof(stCard));
  stCard.i64ProjID = pstCtx->i64ProjID;
  stCard.i64ConvID = i64ConvID;
  stCard.i64BotID = pstCtx->i64BotID;
  stCard.pcBotName = acBotName;
  stCard.pcRefID = pstW->acRefID;
  stCard.pcUsageKind = pstW->acUsageKind;
  stCard.pcScopePattern = pstW->acScope;
  stCard.u64McpConnID = (uint64)pstCtx->u64ConnID;
  stCard.bPreRequest = DM_TRUE;
  stCard.pcReason = pcReason;
  iRc = gate_vault_card_request(&stCard, bf_mcp__on_vault_prereq_resumed, pstW, NULL, 0u);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    return;
  }
  (void)bf_mcp__sse_wait_upgrade(pstCtx->u64ConnID, pstCtx->bAcceptSse);
}
