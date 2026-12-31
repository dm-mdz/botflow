/**
 ******************************************************************************
 * @file    bf_api_mcp_b4.c
 * @brief   L4 MCP B4（终端/浏览器/受控桌面 CUA）与 M4（保管库元数据/票据）工具路由实现。
 *          - botflow_cu_action / botflow_tool_cu_action 真实调用 B4 bf_biz_tool_cua_execute，
 *            强制绑定鉴权主体 (proj_id, bot_id)，透传 2,000ms 人工礼让 / 15s 独占租约 / 审计结果。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.mcp.b4"

#include "bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/tool/bf_biz_tool.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <dm/db.h>

#include <stdio.h>
#include <string.h>

typedef struct bf_mcp_cua_async_ctx
{
  dm_conn_id_t u64ConnID;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
} bf_mcp_cua_async_ctx_st;

#define BF_MCP_INTERACT_WAIT_MAX 64u

typedef struct bf_mcp_interact_wait
{
  bool_t bUsed;
  char acTodoID[65];
  char acKind[32];
  char acDisplayMode[24];
  int64 i64BotID;
  int64 i64ConvID;
  int64 i64TurnID;
  dm_conn_id_t u64ConnID;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
} bf_mcp_interact_wait_st;

static bf_mcp_interact_wait_st g_astMcpInteractWaits[BF_MCP_INTERACT_WAIT_MAX];

static void bf_mcp__presence_leave_interact(dm_in int64 i64BotID, dm_in const char *pcTodoID,
                                            dm_in bool_t bResolved)
{
  bf_push_presence_st stCur;
  bf_push_presence_set_st stNext;

  if (i64BotID <= 0)
  {
    return;
  }
  memset(&stCur, 0, sizeof(stCur));
  if (DM_OK != push_presence_get(i64BotID, &stCur))
  {
    return;
  }
  if (BF_BOT_ST_WAITING_USER != stCur.eState)
  {
    return;
  }
  if (('\0' != stCur.acWaitRefID[0]) && (NULL != pcTodoID) && ('\0' != pcTodoID[0]) &&
      (0 != strcmp(stCur.acWaitRefID, pcTodoID)))
  {
    return;
  }
  memset(&stNext, 0, sizeof(stNext));
  stNext.i64BotID = i64BotID;
  if ((DM_TRUE == bResolved) || (stCur.i64ActiveTurnID > 0))
  {
    stNext.eState = BF_BOT_ST_THINKING;
    stNext.i64ActiveTurnID = stCur.i64ActiveTurnID;
    stNext.i64ActiveConvID = stCur.i64ActiveConvID;
  }
  else
  {
    stNext.eState = BF_BOT_ST_IDLE;
  }
  (void)push_presence_set(&stNext);
}

void bf_mcp__term_waits_clear(void)
{
  bf_mcp__b4_term_waits_clear();
  memset(g_astMcpInteractWaits, 0, sizeof(g_astMcpInteractWaits));
  bf_mcp__cdp_waits_clear();
}

void bf_mcp__term_waits_drop_conn(dm_in dm_conn_id_t u64ConnID)
{
  uint32 u32I = 0u;

  bf_mcp__b4_term_waits_drop_conn(u64ConnID);
  for (u32I = 0u; u32I < BF_MCP_INTERACT_WAIT_MAX; u32I++)
  {
    if ((DM_TRUE == g_astMcpInteractWaits[u32I].bUsed) &&
        (g_astMcpInteractWaits[u32I].u64ConnID == u64ConnID))
    {
      bf_mcp__presence_leave_interact(g_astMcpInteractWaits[u32I].i64BotID,
                                      g_astMcpInteractWaits[u32I].acTodoID, DM_FALSE);
      memset(&g_astMcpInteractWaits[u32I], 0, sizeof(g_astMcpInteractWaits[u32I]));
    }
  }
  bf_mcp__cdp_waits_drop_conn(u64ConnID);
}

static void bf_mcp__reply_interact_wait(dm_in const bf_mcp_interact_wait_st *pstW,
                                        dm_in const char *pcAction, dm_in const char *pcAnswerJson)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  const char *pcAct = ((NULL != pcAction) && ('\0' != pcAction[0])) ? pcAction : "";
  const char *pcAns = ((NULL != pcAnswerJson) && ('\0' != pcAnswerJson[0])) ? pcAnswerJson : "{}";
  bool_t bResolved =
      ((0 != strcmp(pcAct, "cancel")) && (0 != strcmp(pcAct, "expired")) && ('\0' != pcAct[0]))
          ? DM_TRUE
          : DM_FALSE;
  int iRc = DM_OK;

  iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap,
                               (DM_TRUE == bResolved) ? "{\"ok\":true,\"resolved\":true"
                                                      : "{\"ok\":false,\"resolved\":false");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"todo_id\":");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstW->acTodoID);
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"kind\":");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstW->acKind);
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"display_mode\":");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstW->acDisplayMode);
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"action\":");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcAct);
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"answer_json\":");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcAns);
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");

  if ((DM_OK == iRc) && (NULL != pcBuf))
  {
    bf_mcp__reply_tool_ok(pstW->u64ConnID, pstW->acRpcIDRaw, pcBuf);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstW->u64ConnID, 500, pstW->acRpcIDRaw, DM_ALLOC, "out of memory");
  }
  if (NULL != pcBuf)
  {
    dm_free_tag(pcBuf);
  }
}

void bf_api_mcp_on_todo_reply(dm_in const char *pcTodoID, dm_in const char *pcAction,
                              dm_in const char *pcAnswerJson)
{
  uint32 u32I = 0u;

  if ((NULL == pcTodoID) || ('\0' == pcTodoID[0]))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_MCP_INTERACT_WAIT_MAX; u32I++)
  {
    if ((DM_TRUE == g_astMcpInteractWaits[u32I].bUsed) &&
        (0 == strcmp(g_astMcpInteractWaits[u32I].acTodoID, pcTodoID)))
    {
      bf_mcp_interact_wait_st stCopy = g_astMcpInteractWaits[u32I];
      bool_t bResolved = ((NULL != pcAction) && ('\0' != pcAction[0]) &&
                          (0 != strcmp(pcAction, "cancel")) && (0 != strcmp(pcAction, "expired")))
                             ? DM_TRUE
                             : DM_FALSE;
      memset(&g_astMcpInteractWaits[u32I], 0, sizeof(g_astMcpInteractWaits[u32I]));
      bf_mcp__presence_leave_interact(stCopy.i64BotID, pcTodoID, bResolved);
      bf_mcp__reply_interact_wait(&stCopy, pcAction, pcAnswerJson);
      return;
    }
  }
  bf_mcp__b4_term_on_todo_reply(pcTodoID, pcAction);
}

static void bf_mcp__on_cua_done(dm_in int iRc, dm_in int64 i64AuditID, dm_io void *pvUser)
{
  bf_mcp_cua_async_ctx_st *pstA = (bf_mcp_cua_async_ctx_st *)pvUser;
  char acResp[128];

  if (NULL == pstA)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iRc), pstA->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
  }
  else
  {
    (void)snprintf(acResp, sizeof(acResp), "{\"ok\":true,\"audit_id\":%lld}",
                   (long long)i64AuditID);
    bf_mcp__reply_tool_ok(pstA->u64ConnID, pstA->acRpcIDRaw, acResp);
  }
  dm_free_tag(pstA);
  return;
}

static void bf_mcp__tool_cu_action(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                   dm_in const dm_json_val_t *pstRoot)
{
  bf_tool_cua_action_req_st stReq;
  bf_mcp_cua_async_ctx_st *pstA = NULL;
  const char *pcAction = dm_json_str(pstRoot, "/params/arguments/action", NULL);
  dm_db_stats_st stBefore;
  dm_db_stats_st stAfter;
  int iRc = DM_OK;

  if ((NULL == pcAction) || ('\0' == pcAction[0]))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing action");
    return;
  }

  pstA = (bf_mcp_cua_async_ctx_st *)dm_calloc_tag(1u, sizeof(*pstA), BF_MEM_TAG_HTTP);
  if (NULL == pstA)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstA->u64ConnID = pstCtx->u64ConnID;
  bf_str_copy(pstA->acRpcIDRaw, sizeof(pstA->acRpcIDRaw), pstCtx->acRpcIDRaw);

  memset(&stReq, 0, sizeof(stReq));
  /* 强制以已鉴权上下文主体执行，禁止调用方伪造 bot_id/proj_id */
  stReq.i64ProjID = pstCtx->i64ProjID;
  stReq.i64BotID = pstCtx->i64BotID;
  stReq.i64TurnID = dm_json_int(pstRoot, "/params/arguments/turn_id", 0);
  stReq.pcAction = pcAction;
  stReq.pcTargetDesc = dm_json_str(pstRoot, "/params/arguments/target_desc", "");
  stReq.pcScreenshotPath = dm_json_str(pstRoot, "/params/arguments/screenshot_path", "");
  stReq.pcRemoteDeviceID = dm_json_str(pstRoot, "/params/arguments/remote_device_id", "");
  stReq.pcChannelKind = dm_json_str(pstRoot, "/params/arguments/channel_kind", "local");
  stReq.i32X = (int32)dm_json_int(pstRoot, "/params/arguments/x", 0);
  stReq.i32Y = (int32)dm_json_int(pstRoot, "/params/arguments/y", 0);
  stReq.i64NowMs = dm_json_int(pstRoot, "/params/arguments/now_ms", 0);
  stReq.i64HumanIdleMs = dm_json_int(pstRoot, "/params/arguments/human_idle_ms", -1);

  memset(&stBefore, 0, sizeof(stBefore));
  memset(&stAfter, 0, sizeof(stAfter));
  dm_db_stats_get(&stBefore);
  iRc = bf_biz_tool_cua_execute(&stReq, bf_mcp__on_cua_done, pstA);
  dm_db_stats_get(&stAfter);

  /* 若 DB 审计任务已入队，则必定由 bf_mcp__on_cua_done 统一回包（携带真实 iRc 与 audit_id）并释放
   * pstA */
  if (stAfter.u64JobsSubmitted > stBefore.u64JobsSubmitted)
  {
    return;
  }

  /* 未入队（参数非法/B4 未初始化/DB 未打开）：同步回包并释放 pstA */
  if (DM_INVALID == iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "invalid CUA action parameters");
  }
  else if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
  }
  else
  {
    bf_mcp__reply_tool_ok(pstCtx->u64ConnID, pstCtx->acRpcIDRaw, "{\"ok\":true,\"audit_id\":0}");
  }
  dm_free_tag(pstA);
  return;
}

typedef struct bf_mcp_autofill_async_ctx
{
  dm_conn_id_t u64ConnID;
  int64 i64ProjID;
  int64 i64BotID;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  char acRefID[128];
  char acOrigin[256];
} bf_mcp_autofill_async_ctx_st;

static void bf_mcp__sec_vault_list(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                   dm_in const dm_json_val_t *pstRoot)
{
  const char *pcScope = dm_json_str(pstRoot, "/params/arguments/scope", NULL);
  bf_sec_vault_meta_st *pastMeta = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  int iRc = DM_OK;

  /* BF-750: botflow_sec_vault_list 为零明文元数据只读发现工具（CORE），对所有项目 Bot 可见 */
  pastMeta = (bf_sec_vault_meta_st *)dm_calloc_tag(128u, sizeof(*pastMeta), BF_MEM_TAG_HTTP);

  if (NULL == pastMeta)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  iRc = gate_vault_list_meta(pcScope, pastMeta, 128u, &u32Cnt);
  if (DM_OK != iRc)
  {
    dm_free_tag(pastMeta);
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    return;
  }
  /* 严禁返回明文，只返回受控元数据视图（含 owner_device_id / secret_kind / meta_json） */
  iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"ok\":true,\"items\":[");
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Cnt); u32I++)
  {
    char acTail[96];
    if (u32I > 0u)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"ref_id\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pastMeta[u32I].acRefID);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"scope\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pastMeta[u32I].acScope);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"username\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pastMeta[u32I].acUsername);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"note\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pastMeta[u32I].acNote);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"owner_device_id\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pastMeta[u32I].acOwnerDeviceID);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"secret_kind\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pastMeta[u32I].acSecretKind);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"meta_json\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pastMeta[u32I].acMetaJson);
    if (DM_OK == iRc)
    {
      (void)snprintf(acTail, sizeof(acTail), ",\"has_local_secret\":%s,\"updated_ms\":%lld}",
                     (DM_TRUE == pastMeta[u32I].bHasLocalSecret) ? "true" : "false",
                     (long long)pastMeta[u32I].i64UpdatedMs);
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acTail);
    }
  }
  dm_free_tag(pastMeta);
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]}");
  }
  if ((DM_OK == iRc) && (NULL != pcBuf))
  {
    bf_mcp__reply_tool_ok(pstCtx->u64ConnID, pstCtx->acRpcIDRaw, pcBuf);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
  }
  dm_free_tag(pcBuf);
}

static void bf_mcp__sec_request_credential(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                           dm_in const dm_json_val_t *pstRoot)
{
  bf_sec_ticket_out_st stTicket;
  bf_sec_todo_req_st stTodo;
  char acTodoID[65];
  char acResp[640];
  char *pcOptJson = NULL;
  size_t uOptLen = 0u;
  size_t uOptCap = 0u;
  const char *pcScope = dm_json_str(pstRoot, "/params/arguments/scope", NULL);
  const char *pcUser = dm_json_str(pstRoot, "/params/arguments/username", "");
  const char *pcNote = dm_json_str(pstRoot, "/params/arguments/note", "");
  const char *pcReason = dm_json_str(pstRoot, "/params/arguments/reason", "");
  const char *pcTitle = dm_json_str(pstRoot, "/params/arguments/title", "");
  int iRc = DM_OK;

  if ((NULL == pcScope) || ('\0' == pcScope[0]))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing scope");
    return;
  }
  memset(&stTicket, 0, sizeof(stTicket));
  memset(&stTodo, 0, sizeof(stTodo));
  acTodoID[0] = '\0';
  iRc = gate_ticket_issue(pstCtx->i64ProjID, pstCtx->i64BotID, pcScope, bf_now_utc_ms(), &stTicket);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    return;
  }
  (void)bf_mcp__sb_append_cstr(&pcOptJson, &uOptLen, &uOptCap, "{\"ticket_id\":");
  (void)bf_mcp__sb_append_json_str(&pcOptJson, &uOptLen, &uOptCap, stTicket.acTicketID);
  (void)bf_mcp__sb_append_cstr(&pcOptJson, &uOptLen, &uOptCap, ",\"target_pub_hex\":");
  (void)bf_mcp__sb_append_json_str(&pcOptJson, &uOptLen, &uOptCap, stTicket.acTargetPubHex);
  (void)bf_mcp__sb_append_cstr(&pcOptJson, &uOptLen, &uOptCap, ",\"scope\":");
  (void)bf_mcp__sb_append_json_str(&pcOptJson, &uOptLen, &uOptCap, pcScope);
  (void)bf_mcp__sb_append_cstr(&pcOptJson, &uOptLen, &uOptCap, ",\"username\":");
  (void)bf_mcp__sb_append_json_str(&pcOptJson, &uOptLen, &uOptCap, pcUser);
  (void)bf_mcp__sb_append_cstr(&pcOptJson, &uOptLen, &uOptCap, ",\"note\":");
  (void)bf_mcp__sb_append_json_str(&pcOptJson, &uOptLen, &uOptCap, pcNote);
  (void)bf_mcp__sb_append_cstr(&pcOptJson, &uOptLen, &uOptCap, ",\"reason\":");
  (void)bf_mcp__sb_append_json_str(&pcOptJson, &uOptLen, &uOptCap, pcReason);
  (void)bf_mcp__sb_append_cstr(&pcOptJson, &uOptLen, &uOptCap, "}");

  stTodo.eKind = BF_SEC_TODO_SECURE_INPUT;
  stTodo.i64ProjID = pstCtx->i64ProjID;
  stTodo.i64ConvID = dm_json_int(pstRoot, "/params/arguments/conv_id", 0);
  stTodo.i64BotID = pstCtx->i64BotID;
  stTodo.i64TurnID = dm_json_int(pstRoot, "/params/arguments/turn_id", 0);
  stTodo.pcTitle = ('\0' != pcTitle[0]) ? pcTitle : (('\0' != pcReason[0]) ? pcReason : pcScope);
  stTodo.pcScopePattern = pcScope;
  stTodo.pcOptionsJson = (NULL != pcOptJson) ? pcOptJson : "{}";
  (void)gate_todo_open(&stTodo, acTodoID, sizeof(acTodoID));
  dm_free_tag(pcOptJson);

  (void)snprintf(acResp, sizeof(acResp),
                 "{\"ok\":true,\"ticket_id\":\"%s\",\"target_pub_hex\":\"%s\",\"todo_id\":\"%s\","
                 "\"expire_ms\":%lld}",
                 stTicket.acTicketID, stTicket.acTargetPubHex, acTodoID,
                 (long long)stTicket.i64ExpireMs);
  bf_mcp__reply_tool_ok(pstCtx->u64ConnID, pstCtx->acRpcIDRaw, acResp);
}

static char *bf_mcp__build_interact_opt_json(dm_in const char *pcMode, dm_in const char *pcDeviceID,
                                             dm_in const char *pcTarget, dm_in const char *pcReason,
                                             dm_in const char *pcPayload,
                                             dm_in const bf_sec_ticket_out_st *pstTicketOpt)
{
  char *pcOpt = NULL;
  size_t uOptLen = 0u;
  size_t uOptCap = 0u;

  (void)bf_mcp__sb_append_cstr(&pcOpt, &uOptLen, &uOptCap, "{\"display_mode\":");
  (void)bf_mcp__sb_append_json_str(&pcOpt, &uOptLen, &uOptCap, pcMode);
  if ('\0' != pcDeviceID[0])
  {
    (void)bf_mcp__sb_append_cstr(&pcOpt, &uOptLen, &uOptCap, ",\"device_id\":");
    (void)bf_mcp__sb_append_json_str(&pcOpt, &uOptLen, &uOptCap, pcDeviceID);
  }
  if ('\0' != pcTarget[0])
  {
    (void)bf_mcp__sb_append_cstr(&pcOpt, &uOptLen, &uOptCap, ",\"target\":");
    (void)bf_mcp__sb_append_json_str(&pcOpt, &uOptLen, &uOptCap, pcTarget);
  }
  if ('\0' != pcReason[0])
  {
    (void)bf_mcp__sb_append_cstr(&pcOpt, &uOptLen, &uOptCap, ",\"reason\":");
    (void)bf_mcp__sb_append_json_str(&pcOpt, &uOptLen, &uOptCap, pcReason);
  }
  if ('\0' != pcPayload[0])
  {
    int iJsonErr = DM_OK;
    dm_json_doc_t *pstPayDoc = dm_json_read(pcPayload, strlen(pcPayload), 65536u, &iJsonErr);
    bool_t bWroteObj = DM_FALSE;
    if (NULL != pstPayDoc)
    {
      const char *pcP = pcPayload;
      while ((' ' == *pcP) || ('\t' == *pcP) || ('\n' == *pcP) || ('\r' == *pcP))
      {
        pcP++;
      }
      if ('{' == *pcP)
      {
        (void)bf_mcp__sb_append_cstr(&pcOpt, &uOptLen, &uOptCap, ",\"payload\":");
        (void)bf_mcp__sb_append_cstr(&pcOpt, &uOptLen, &uOptCap, pcPayload);
        bWroteObj = DM_TRUE;
      }
      dm_json_doc_free(pstPayDoc);
    }
    if (DM_FALSE == bWroteObj)
    {
      (void)bf_mcp__sb_append_cstr(&pcOpt, &uOptLen, &uOptCap, ",\"payload_json\":");
      (void)bf_mcp__sb_append_json_str(&pcOpt, &uOptLen, &uOptCap, pcPayload);
    }
  }
  if (NULL != pstTicketOpt)
  {
    (void)bf_mcp__sb_append_cstr(&pcOpt, &uOptLen, &uOptCap, ",\"ticket_id\":");
    (void)bf_mcp__sb_append_json_str(&pcOpt, &uOptLen, &uOptCap, pstTicketOpt->acTicketID);
    (void)bf_mcp__sb_append_cstr(&pcOpt, &uOptLen, &uOptCap, ",\"target_pub_hex\":");
    (void)bf_mcp__sb_append_json_str(&pcOpt, &uOptLen, &uOptCap, pstTicketOpt->acTargetPubHex);
  }
  (void)bf_mcp__sb_append_cstr(&pcOpt, &uOptLen, &uOptCap, "}");
  return pcOpt;
}

static const char *bf_mcp__wait_kind_for_interact(dm_in const char *pcKind)
{
  if (NULL == pcKind)
  {
    return "approval";
  }
  if ((0 == strcmp(pcKind, "review_checklist")) || (0 == strcmp(pcKind, "checklist")) ||
      (0 == strcmp(pcKind, "review_table")))
  {
    return "review";
  }
  if ((0 == strcmp(pcKind, "question")) || (0 == strcmp(pcKind, "elicitation")) ||
      (0 == strcmp(pcKind, "ask_question")) || (0 == strcmp(pcKind, "clarify")))
  {
    return "question";
  }
  if ((0 == strcmp(pcKind, "secure_input")) || (0 == strcmp(pcKind, "secure_store")))
  {
    return "credential";
  }
  if (NULL != strstr(pcKind, "takeover"))
  {
    return "takeover";
  }
  return "approval";
}

static void bf_mcp__sec_request_interaction(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                            dm_in const dm_json_val_t *pstRoot)
{
  const char *pcKind = dm_json_str(pstRoot, "/params/arguments/kind", "");
  const char *pcDeviceID = dm_json_str(pstRoot, "/params/arguments/device_id", "");
  const char *pcTarget = dm_json_str(pstRoot, "/params/arguments/target", "");
  const char *pcMode = dm_json_str(pstRoot, "/params/arguments/display_mode", "");
  const char *pcTitle = dm_json_str(pstRoot, "/params/arguments/title", "");
  const char *pcReason = dm_json_str(pstRoot, "/params/arguments/reason", "");
  const char *pcPayload = dm_json_str(pstRoot, "/params/arguments/payload_json", "");
  const char *pcScope = dm_json_str(pstRoot, "/params/arguments/scope", "");
  bool_t bAwait = dm_json_bool(pstRoot, "/params/arguments/await_reply", DM_TRUE);
  bool_t bNeedTicket = DM_FALSE;
  bf_sec_ticket_out_st stTicket;
  bf_sec_todo_req_st stTodo;
  char acTodoID[65];
  char *pcOpt = NULL;
  uint32 u32FreeIdx = BF_MCP_INTERACT_WAIT_MAX;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ('\0' == pcKind[0])
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing kind");
    return;
  }
  if ('\0' == pcMode[0])
  {
    pcMode = (0 == strcmp(pcKind, "secure_input")) ? "modal" : "inline_card";
  }
  else if ((0 != strcmp(pcMode, "inline_card")) && (0 != strcmp(pcMode, "modal")))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "display_mode must be inline_card or modal");
    return;
  }
  pcTarget = ('\0' != pcTarget[0]) ? pcTarget : pcDeviceID;
  pcScope = ('\0' != pcScope[0]) ? pcScope : (('\0' != pcTarget[0]) ? pcTarget : pcKind);

  if (DM_TRUE == bAwait)
  {
    for (u32I = 0u; u32I < BF_MCP_INTERACT_WAIT_MAX; u32I++)
    {
      if (DM_FALSE == g_astMcpInteractWaits[u32I].bUsed)
      {
        u32FreeIdx = u32I;
        break;
      }
    }
    if (BF_MCP_INTERACT_WAIT_MAX == u32FreeIdx)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 429, pstCtx->acRpcIDRaw, BF_MCP_E_RATE_LIMIT,
                            "too many pending user interactions");
      return;
    }
  }

  memset(&stTicket, 0, sizeof(stTicket));
  if (0 == strcmp(pcKind, "secure_input"))
  {
    iRc =
        gate_ticket_issue(pstCtx->i64ProjID, pstCtx->i64BotID, pcScope, bf_now_utc_ms(), &stTicket);
    if (DM_OK != iRc)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                            iRc, bf_errno_name(iRc));
      return;
    }
    bNeedTicket = DM_TRUE;
  }

  pcOpt = bf_mcp__build_interact_opt_json(pcMode, pcDeviceID, pcTarget, pcReason, pcPayload,
                                          (DM_TRUE == bNeedTicket) ? &stTicket : NULL);
  memset(&stTodo, 0, sizeof(stTodo));
  acTodoID[0] = '\0';
  stTodo.pcKindStr = pcKind;
  stTodo.i64ProjID = pstCtx->i64ProjID;
  stTodo.i64ConvID = dm_json_int(pstRoot, "/params/arguments/conv_id", 0);
  stTodo.i64BotID = pstCtx->i64BotID;
  stTodo.i64TurnID = dm_json_int(pstRoot, "/params/arguments/turn_id", 0);
  stTodo.u32ReplyLinkID = BF_SEC_REPLY_LINK_MCP_INTERACTION;
  stTodo.pcTitle = ('\0' != pcTitle[0]) ? pcTitle : (('\0' != pcReason[0]) ? pcReason : pcKind);
  stTodo.pcScopePattern = pcScope;
  stTodo.pcOptionsJson = (NULL != pcOpt) ? pcOpt : "{}";
  stTodo.pcOriginDeviceID = ('\0' != pcDeviceID[0]) ? pcDeviceID : NULL;
  iRc = gate_todo_open(&stTodo, acTodoID, sizeof(acTodoID));
  dm_free_tag(pcOpt);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    return;
  }

  if (DM_TRUE == bAwait)
  {
    bf_mcp_interact_wait_st *pstW = &g_astMcpInteractWaits[u32FreeIdx];
    pstW->bUsed = DM_TRUE;
    bf_str_copy(pstW->acTodoID, sizeof(pstW->acTodoID), acTodoID);
    bf_str_copy(pstW->acKind, sizeof(pstW->acKind), pcKind);
    bf_str_copy(pstW->acDisplayMode, sizeof(pstW->acDisplayMode), pcMode);
    pstW->i64BotID = pstCtx->i64BotID;
    pstW->i64ConvID = stTodo.i64ConvID;
    pstW->i64TurnID = stTodo.i64TurnID;
    pstW->u64ConnID = pstCtx->u64ConnID;
    bf_str_copy(pstW->acRpcIDRaw, sizeof(pstW->acRpcIDRaw), pstCtx->acRpcIDRaw);
    if (pstCtx->i64BotID > 0)
    {
      bf_push_presence_set_st stPres;
      memset(&stPres, 0, sizeof(stPres));
      stPres.i64BotID = pstCtx->i64BotID;
      stPres.eState = BF_BOT_ST_WAITING_USER;
      stPres.i64ActiveConvID = stTodo.i64ConvID;
      stPres.i64ActiveTurnID = stTodo.i64TurnID;
      stPres.pcWaitKind = bf_mcp__wait_kind_for_interact(pcKind);
      stPres.pcWaitRefID = acTodoID;
      (void)push_presence_set(&stPres);
    }
    (void)bf_mcp__sse_wait_upgrade(pstCtx->u64ConnID, pstCtx->bAcceptSse);
    return;
  }

  {
    char *pcResp = NULL;
    size_t uRLen = 0u;
    size_t uRCap = 0u;
    (void)bf_mcp__sb_append_cstr(&pcResp, &uRLen, &uRCap, "{\"ok\":true,\"todo_id\":");
    (void)bf_mcp__sb_append_json_str(&pcResp, &uRLen, &uRCap, acTodoID);
    (void)bf_mcp__sb_append_cstr(&pcResp, &uRLen, &uRCap, ",\"kind\":");
    (void)bf_mcp__sb_append_json_str(&pcResp, &uRLen, &uRCap, pcKind);
    (void)bf_mcp__sb_append_cstr(&pcResp, &uRLen, &uRCap, ",\"display_mode\":");
    (void)bf_mcp__sb_append_json_str(&pcResp, &uRLen, &uRCap, pcMode);
    (void)bf_mcp__sb_append_cstr(&pcResp, &uRLen, &uRCap, ",\"status\":\"pending\"");
    if (DM_TRUE == bNeedTicket)
    {
      (void)bf_mcp__sb_append_cstr(&pcResp, &uRLen, &uRCap, ",\"ticket_id\":");
      (void)bf_mcp__sb_append_json_str(&pcResp, &uRLen, &uRCap, stTicket.acTicketID);
      (void)bf_mcp__sb_append_cstr(&pcResp, &uRLen, &uRCap, ",\"target_pub_hex\":");
      (void)bf_mcp__sb_append_json_str(&pcResp, &uRLen, &uRCap, stTicket.acTargetPubHex);
    }
    (void)bf_mcp__sb_append_cstr(&pcResp, &uRLen, &uRCap, "}");
    bf_mcp__reply_tool_ok(pstCtx->u64ConnID, pstCtx->acRpcIDRaw,
                          (NULL != pcResp) ? pcResp : "{\"ok\":true}");
    dm_free_tag(pcResp);
  }
}

void bf_mcp__reply_filled_ok(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcRpcIDRaw,
                             dm_in const char *pcRefID)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  int iRc =
      bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"ok\":true,\"filled\":true,\"ref_id\":");
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, (NULL != pcRefID) ? pcRefID : "");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
  }
  if ((DM_OK == iRc) && (NULL != pcBuf))
  {
    bf_mcp__reply_tool_ok(u64ConnID, pcRpcIDRaw, pcBuf);
  }
  else
  {
    bf_mcp__reply_tool_ok(u64ConnID, pcRpcIDRaw, "{\"ok\":true,\"filled\":true}");
  }
  dm_free_tag(pcBuf);
}

static void bf_mcp__on_autofill_done(dm_in int iRc, dm_in const char *pcRespJson,
                                     dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf_mcp_autofill_async_ctx_st *pstA = (bf_mcp_autofill_async_ctx_st *)pvUser;
  (void)pcRespJson;
  (void)uRespLen;
  if (NULL == pstA)
  {
    return;
  }
  if (DM_OK == iRc)
  {
    bf_mcp__audit_vault_fill(pstA->i64ProjID, pstA->i64BotID, "vault_browser_fill", pstA->acRefID,
                             pstA->acOrigin);
    bf_mcp__reply_filled_ok(pstA->u64ConnID, pstA->acRpcIDRaw, pstA->acRefID);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iRc), pstA->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
  }
  dm_free_tag(pstA);
}

void bf_mcp__vault_autofill_exec_now(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                     dm_in const char *pcRefID, dm_in const char *pcOrigin,
                                     dm_in const char *pcUrl, dm_in const char *pcSel,
                                     dm_in uint32 u32TmoMs)
{
  int iRc = DM_OK;

  if (NULL != g_stMcpSrv.stOpt.pfBrowserAutofill)
  {
    bf_mcp_autofill_async_ctx_st *pstA =
        (bf_mcp_autofill_async_ctx_st *)dm_calloc_tag(1u, sizeof(*pstA), BF_MEM_TAG_HTTP);
    if (NULL == pstA)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
      return;
    }
    pstA->u64ConnID = pstCtx->u64ConnID;
    pstA->i64ProjID = pstCtx->i64ProjID;
    pstA->i64BotID = pstCtx->i64BotID;
    bf_str_copy(pstA->acRpcIDRaw, sizeof(pstA->acRpcIDRaw), pstCtx->acRpcIDRaw);
    bf_str_copy(pstA->acRefID, sizeof(pstA->acRefID), pcRefID);
    bf_str_copy(pstA->acOrigin, sizeof(pstA->acOrigin), pcOrigin);
    iRc = g_stMcpSrv.stOpt.pfBrowserAutofill(pstCtx->i64ProjID, pcOrigin, pcUrl, pcSel, pcRefID,
                                             u32TmoMs, bf_mcp__on_autofill_done, pstA,
                                             g_stMcpSrv.stOpt.pvUser);
    (void)iRc;
    return;
  }

  {
    bf_browser_lock_state_st stLock;
    char acSecret[BF_SEC_SECRET_MAX + 1u];
    size_t uSecLen = 0u;
    iRc = bf_biz_tool_browser_acl_check(pstCtx->i64ProjID, ('\0' != pcUrl[0]) ? pcUrl : pcOrigin);
    if (DM_OK != iRc)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                            iRc, bf_errno_name(iRc));
      return;
    }
    memset(&stLock, 0, sizeof(stLock));
    iRc = bf_biz_tool_browser_lock(pstCtx->i64ProjID, BF_TOOL_LOCK_AUTOFILL, DM_TRUE, pcOrigin,
                                   &stLock);
    if (DM_OK != iRc)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                            iRc, bf_errno_name(iRc));
      return;
    }
    memset(acSecret, 0, sizeof(acSecret));
    iRc = gate_vault_fetch_for_fill(pcRefID, acSecret, BF_SEC_SECRET_MAX, &uSecLen);
    dm_crypto_zero(acSecret, sizeof(acSecret));
    (void)bf_biz_tool_browser_lock(pstCtx->i64ProjID, BF_TOOL_LOCK_AUTOFILL, DM_FALSE, pcOrigin,
                                   &stLock);
    if (DM_OK != iRc)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                            iRc, bf_errno_name(iRc));
      return;
    }
    bf_mcp__audit_vault_fill(pstCtx->i64ProjID, pstCtx->i64BotID, "vault_browser_fill", pcRefID,
                             pcOrigin);
    bf_mcp__reply_filled_ok(pstCtx->u64ConnID, pstCtx->acRpcIDRaw, pcRefID);
  }
}

static void bf_mcp__browser_autofill(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                     dm_in const dm_json_val_t *pstRoot)
{
  const char *pcRefID = dm_json_str(pstRoot, "/params/arguments/ref_id", "");
  const char *pcOrigin = dm_json_str(pstRoot, "/params/arguments/expected_origin", "");
  const char *pcUrl = dm_json_str(pstRoot, "/params/arguments/url", "");
  const char *pcSel = dm_json_str(pstRoot, "/params/arguments/selector", "");
  uint32 u32TmoMs = (uint32)dm_json_u64(pstRoot, "/params/arguments/timeout_ms", 5000u);
  bool_t bGranted = DM_FALSE;

  if ('\0' == pcRefID[0])
    pcRefID = dm_json_str(pstRoot, "/params/arguments/vault_ref_id", "");
  if ('\0' == pcUrl[0])
    pcUrl = dm_json_str(pstRoot, "/params/arguments/target_url", "");
  if ('\0' == pcOrigin[0])
    pcOrigin = pcUrl;
  if ('\0' == pcSel[0])
    pcSel = dm_json_str(pstRoot, "/params/arguments/field", "input[type=\"password\"]");
  if (('\0' == pcOrigin[0]) || ('\0' == pcRefID[0]))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing expected_origin or ref_id");
    return;
  }

  /* S1226-200321: 废除按角色/Bot 静态预勾选直通；统一校验 30 分钟活跃租约，过期/未授弹授权卡 */
  bGranted =
      gate_vault_grant_check_consume(pcRefID, pstCtx->i64BotID, NULL, NULL, "browser_autofill",
                                     pcOrigin, bf_now_utc_ms(), NULL, 0u);
  if (DM_TRUE == bGranted)
  {
    bf_mcp__vault_autofill_exec_now(pstCtx, pcRefID, pcOrigin, pcUrl, pcSel, u32TmoMs);
    return;
  }
  bf_mcp__vault_autofill_request_card(pstCtx, pcRefID, pcOrigin, pcUrl, pcSel, u32TmoMs);
}

static void bf_mcp__browser_takeover(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                     dm_in const dm_json_val_t *pstRoot)
{
  bf_sec_todo_req_st stTodo;
  bf_browser_lock_state_st stLock;
  char acTodoID[65];
  char acPush[256];
  char acResp[256];
  const char *pcOrigin = dm_json_str(pstRoot, "/params/arguments/origin", "");
  int iRc = DM_OK;
  int iPushLen = 0;

  memset(&stTodo, 0, sizeof(stTodo));
  memset(&stLock, 0, sizeof(stLock));
  acTodoID[0] = '\0';
  stTodo.eKind = BF_SEC_TODO_TAKEOVER;
  stTodo.i64ProjID = pstCtx->i64ProjID;
  stTodo.i64ConvID = dm_json_int(pstRoot, "/params/arguments/conv_id", 0);
  stTodo.i64BotID = pstCtx->i64BotID;
  stTodo.pcTitle = dm_json_str(pstRoot, "/params/arguments/title", "browser takeover");
  iRc = gate_todo_open(&stTodo, acTodoID, sizeof(acTodoID));
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    return;
  }
  /* BF-522: 接管待办开启后立即置位浏览器接管锁并推送 TOPIC_TOOL_STATE */
  (void)bf_biz_tool_browser_lock(pstCtx->i64ProjID, BF_TOOL_LOCK_TAKEOVER, DM_TRUE, pcOrigin,
                                 &stLock);
  iPushLen = snprintf(acPush, sizeof(acPush),
                      "{\"kind\":\"browser_takeover_state\",\"proj_id\":%lld,\"active\":true,"
                      "\"todo_id\":\"%s\",\"takeover_count\":%u}",
                      (long long)pstCtx->i64ProjID, acTodoID, (unsigned)stLock.u32TakeoverCount);
  if ((iPushLen > 0) && ((size_t)iPushLen < sizeof(acPush)))
  {
    (void)push_emit((uint16)BF_TOPIC_TOOL_STATE, "browser_takeover_state", acPush,
                    (uint32)iPushLen);
  }
  (void)snprintf(acResp, sizeof(acResp),
                 "{\"ok\":true,\"todo_id\":\"%s\",\"takeover_active\":true,\"takeover_count\":%u}",
                 acTodoID, (unsigned)stLock.u32TakeoverCount);
  bf_mcp__reply_tool_ok(pstCtx->u64ConnID, pstCtx->acRpcIDRaw, acResp);
}

bool_t bf_mcp__dispatch_b4_m4(dm_in const bf_mcp_call_ctx_st *pstCtx, dm_in const char *pcToolName,
                              dm_in const dm_json_val_t *pstRoot)
{
  if (0 == strcmp(pcToolName, "botflow_sec_vault_list"))
  {
    bf_mcp__sec_vault_list(pstCtx, pstRoot);
    return DM_TRUE;
  }
  if (0 == strcmp(pcToolName, "botflow_sec_request_credential"))
  {
    bf_mcp__sec_request_credential(pstCtx, pstRoot);
    return DM_TRUE;
  }
  if (0 == strcmp(pcToolName, "botflow_request_user_interaction"))
  {
    bf_mcp__sec_request_interaction(pstCtx, pstRoot);
    return DM_TRUE;
  }
  if (DM_TRUE == bf_mcp__dispatch_b4_term(pstCtx, pcToolName, pstRoot))
  {
    return DM_TRUE;
  }
  if (0 == strcmp(pcToolName, "botflow_browser_cdp"))
  {
    bf_mcp__browser_cdp(pstCtx, pstRoot);
    return DM_TRUE;
  }
  if (0 == strcmp(pcToolName, "botflow_browser_act"))
  {
    bf_mcp__browser_act(pstCtx, pstRoot);
    return DM_TRUE;
  }
  if (0 == strcmp(pcToolName, "botflow_browser_autofill"))
  {
    bf_mcp__browser_autofill(pstCtx, pstRoot);
    return DM_TRUE;
  }
  if (0 == strcmp(pcToolName, "botflow_browser_takeover"))
  {
    bf_mcp__browser_takeover(pstCtx, pstRoot);
    return DM_TRUE;
  }
  if ((0 == strcmp(pcToolName, "botflow_cu_action")) ||
      (0 == strcmp(pcToolName, "botflow_tool_cu_action")))
  {
    bf_mcp__tool_cu_action(pstCtx, pstRoot);
    return DM_TRUE;
  }
  return DM_FALSE;
}
