/**
 * @file    bf_api_mcp_admin_gate.c
 * @brief   BF-562: 主控专属且强制走 M4 人工审批卡的 3 个高危管理 MCP 工具
 *          （botflow_chat_conv_dissolve / botflow_bot_delete / botflow_proj_create）。
 */
#define DM_LOG_MOD "api.mcp.admin"

#include "bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <stdio.h>
#include <string.h>

#define BF_MCP_ADMIN_WAIT_MAX 64u

typedef enum bf_mcp_admin_op
{
  BF_MCP_ADMIN_OP_CONV_DISSOLVE = 1,
  BF_MCP_ADMIN_OP_BOT_DELETE = 2,
  BF_MCP_ADMIN_OP_PROJ_CREATE = 3
} bf_mcp_admin_op_et;

typedef struct bf_mcp_admin_req
{
  bf_mcp_admin_op_et eOp;
  dm_conn_id_t u64ConnID;
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  int64 i64TurnID;
  int64 i64TargetID;
  bool_t bAcceptSse;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  char acTodoID[65];
  char acTargetName[192];
  char acReason[256];
  char acStage[BF_WS_STAGE_MAX + 1u];
  char acDesc[512];
  char acWorkDir[BF_WS_PATH_CAP];
  char acVendor[32];
} bf_mcp_admin_req_st;

typedef struct bf_mcp_admin_slot
{
  bool_t bUsed;
  bf_mcp_admin_req_st *pstReq;
} bf_mcp_admin_slot_st;

static bf_mcp_admin_slot_st g_astMcpAdminWaits[BF_MCP_ADMIN_WAIT_MAX];

static const char *bf_mcp__admin_op_name(dm_in bf_mcp_admin_op_et eOp)
{
  if (BF_MCP_ADMIN_OP_CONV_DISSOLVE == eOp)
    return "botflow_chat_conv_dissolve";
  return (BF_MCP_ADMIN_OP_BOT_DELETE == eOp) ? "botflow_bot_delete" : "botflow_proj_create";
}

static bool_t bf_mcp__admin_is_manager(dm_in int64 i64ProjID, dm_in int64 i64BotID)
{
  return bf_mcp__is_director_bot(i64ProjID, i64BotID);
}

static void bf_mcp__admin_fail(dm_io bf_mcp_admin_req_st *pstReq, dm_in int iHttp, dm_in int iCode,
                               dm_in const char *pcMsg)
{
  bf_mcp__reply_rpc_err(pstReq->u64ConnID, iHttp, pstReq->acRpcIDRaw, iCode, pcMsg);
  dm_free_tag(pstReq);
}

static void bf_mcp__admin_presence_leave(dm_in int64 i64BotID, dm_in const char *pcTodoID,
                                         dm_in bool_t bResolved)
{
  bf_push_presence_st stCur;
  bf_push_presence_set_st stNext;

  if (i64BotID <= 0)
    return;
  memset(&stCur, 0, sizeof(stCur));
  if ((DM_OK != push_presence_get(i64BotID, &stCur)) || (BF_BOT_ST_WAITING_USER != stCur.eState))
    return;
  if (('\0' != stCur.acWaitRefID[0]) && (NULL != pcTodoID) && ('\0' != pcTodoID[0]) &&
      (0 != strcmp(stCur.acWaitRefID, pcTodoID)))
    return;
  memset(&stNext, 0, sizeof(stNext));
  stNext.i64BotID = i64BotID;
  stNext.eState =
      ((DM_TRUE == bResolved) || (stCur.i64ActiveTurnID > 0)) ? BF_BOT_ST_THINKING : BF_BOT_ST_IDLE;
  stNext.i64ActiveTurnID = stCur.i64ActiveTurnID;
  stNext.i64ActiveConvID = stCur.i64ActiveConvID;
  (void)push_presence_set(&stNext);
}

static char *bf_mcp__admin_build_opt_json(dm_in const bf_mcp_admin_req_st *pstReq,
                                          dm_in const char *pcSummary)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  const char *pcTool = bf_mcp__admin_op_name(pstReq->eOp);

  (void)bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"tool\":");
  (void)bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcTool);
  (void)bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"op_kind\":");
  (void)bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcTool);
  (void)bf_mcp__sb_append_cstr(
      &pcBuf, &uLen, &uCap,
      ",\"dangerous\":true,\"allow_always_disabled\":true,\"danger_level\":\"high\","
      "\"target_name\":");
  (void)bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstReq->acTargetName);
  (void)bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"summary\":");
  (void)bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcSummary);
  (void)bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"reason\":");
  (void)bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstReq->acReason);
  (void)bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
  return pcBuf;
}

static void bf_mcp__admin_open_gate(dm_io bf_mcp_admin_req_st *pstReq)
{
  uint32 u32Free = BF_MCP_ADMIN_WAIT_MAX;
  uint32 u32I = 0u;
  bf_sec_todo_req_st stTodo;
  char acTitle[256];
  char acScope[96];
  char acTodoID[65];
  char *pcOptJson = NULL;
  int iRc = DM_OK;

  for (u32I = 0u; u32I < BF_MCP_ADMIN_WAIT_MAX; u32I++)
  {
    if (DM_FALSE == g_astMcpAdminWaits[u32I].bUsed)
    {
      u32Free = u32I;
      break;
    }
  }
  if (BF_MCP_ADMIN_WAIT_MAX == u32Free)
  {
    bf_mcp__admin_fail(pstReq, 429, BF_MCP_E_RATE_LIMIT, "too many pending admin approvals");
    return;
  }
  if (BF_MCP_ADMIN_OP_CONV_DISSOLVE == pstReq->eOp)
    (void)snprintf(acTitle, sizeof(acTitle), "高危管理审批：解散群聊「%s」", pstReq->acTargetName);
  else if (BF_MCP_ADMIN_OP_BOT_DELETE == pstReq->eOp)
    (void)snprintf(acTitle, sizeof(acTitle), "高危管理审批：删除临时 Bot「%s」",
                   pstReq->acTargetName);
  else
    (void)snprintf(acTitle, sizeof(acTitle), "高危管理审批：新建项目「%s」", pstReq->acTargetName);

  if ((pstReq->i64BotID > 0) && ((pstReq->i64ConvID <= 0) || (pstReq->i64TurnID <= 0)))
  {
    bf_push_presence_st stCur;
    memset(&stCur, 0, sizeof(stCur));
    if (DM_OK == push_presence_get(pstReq->i64BotID, &stCur))
    {
      if (pstReq->i64ConvID <= 0)
      {
        pstReq->i64ConvID = stCur.i64ActiveConvID;
      }
      if (pstReq->i64TurnID <= 0)
      {
        pstReq->i64TurnID = stCur.i64ActiveTurnID;
      }
    }
  }
  (void)snprintf(acScope, sizeof(acScope), "admin_op:%s", bf_mcp__admin_op_name(pstReq->eOp));
  pcOptJson = bf_mcp__admin_build_opt_json(pstReq, acTitle);
  memset(&stTodo, 0, sizeof(stTodo));
  acTodoID[0] = '\0';
  stTodo.eKind = BF_SEC_TODO_MCP_TOOL;
  stTodo.pcKindStr = "mcp_tool";
  stTodo.i64ProjID = pstReq->i64ProjID;
  stTodo.i64ConvID = pstReq->i64ConvID;
  stTodo.i64BotID = pstReq->i64BotID;
  stTodo.i64TurnID = pstReq->i64TurnID;
  stTodo.u32ReplyLinkID = BF_SEC_REPLY_LINK_MCP_ADMIN_OP;
  stTodo.pcTitle = acTitle;
  stTodo.pcScopePattern = acScope;
  stTodo.pcOptionsJson = (NULL != pcOptJson) ? pcOptJson : "{}";
  iRc = gate_todo_open(&stTodo, acTodoID, sizeof(acTodoID));
  dm_free_tag(pcOptJson);
  if (DM_OK != iRc)
  {
    bf_mcp__admin_fail(pstReq, bf_mcp__http_status_for_err(iRc), iRc, bf_errno_name(iRc));
    return;
  }
  bf_str_copy(pstReq->acTodoID, sizeof(pstReq->acTodoID), acTodoID);
  g_astMcpAdminWaits[u32Free].bUsed = DM_TRUE;
  g_astMcpAdminWaits[u32Free].pstReq = pstReq;
  if (pstReq->i64BotID > 0)
  {
    bf_push_presence_set_st stPres;
    memset(&stPres, 0, sizeof(stPres));
    stPres.i64BotID = pstReq->i64BotID;
    stPres.eState = BF_BOT_ST_WAITING_USER;
    stPres.i64ActiveConvID = pstReq->i64ConvID;
    stPres.i64ActiveTurnID = pstReq->i64TurnID;
    stPres.pcWaitKind = "approval";
    stPres.pcWaitRefID = acTodoID;
    (void)push_presence_set(&stPres);
  }
  (void)bf_mcp__sse_wait_upgrade(pstReq->u64ConnID, pstReq->bAcceptSse);
}

static void bf_mcp__admin_on_conv_list(dm_in int iRc, dm_in const bf_chat_conv_st *pastConvs,
                                       dm_in uint32 u32Count, dm_io void *pvUser)
{
  bf_mcp_admin_req_st *pstReq = (bf_mcp_admin_req_st *)pvUser;
  const bf_chat_conv_st *pstFound = NULL;
  uint32 u32I = 0u;

  if (NULL == pstReq)
    return;
  if (DM_OK != iRc)
  {
    bf_mcp__admin_fail(pstReq, bf_mcp__http_status_for_err(iRc), iRc, bf_errno_name(iRc));
    return;
  }
  for (u32I = 0u; (NULL != pastConvs) && (u32I < u32Count); u32I++)
  {
    if (pastConvs[u32I].i64ID == pstReq->i64TargetID)
    {
      pstFound = &pastConvs[u32I];
      break;
    }
  }
  if ((NULL == pstFound) || (pstFound->i64ProjID != pstReq->i64ProjID))
    bf_mcp__admin_fail(pstReq, 403, BF_MCP_E_FORBIDDEN, "conversation not found in project");
  else if (0 != strcmp(pstFound->acKind, "named_group"))
    bf_mcp__admin_fail(pstReq, 403, BF_MCP_E_FORBIDDEN, "only named_group can be dissolved");
  else if (DM_TRUE == pstFound->bDissolved)
    bf_mcp__admin_fail(pstReq, 400, BF_CHAT_E_DISSOLVED, "conversation already dissolved");
  else
  {
    bf_str_copy(pstReq->acTargetName, sizeof(pstReq->acTargetName),
                ('\0' != pstFound->acTitle[0]) ? pstFound->acTitle : "unnamed_group");
    bf_mcp__admin_open_gate(pstReq);
  }
}

static void bf_mcp__admin_on_bot_got(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot,
                                     dm_io void *pvUser)
{
  bf_mcp_admin_req_st *pstReq = (bf_mcp_admin_req_st *)pvUser;

  if (NULL == pstReq)
    return;
  if ((DM_OK != iRc) || (NULL == pstBot))
    bf_mcp__admin_fail(pstReq, 404, DM_NOT_FOUND, "target bot not found");
  else if (pstBot->i64ProjID != pstReq->i64ProjID)
    bf_mcp__admin_fail(pstReq, 403, BF_MCP_E_FORBIDDEN, "cross-project bot delete denied");
  else if ((pstBot->i64ID == pstReq->i64BotID) ||
           (DM_TRUE == bf_mcp__admin_is_manager(pstBot->i64ProjID, pstBot->i64ID)))
    bf_mcp__admin_fail(pstReq, 403, BF_MCP_E_FORBIDDEN, "cannot delete manager bot or self");
  else
  {
    bf_str_copy(pstReq->acTargetName, sizeof(pstReq->acTargetName),
                ('\0' != pstBot->acName[0]) ? pstBot->acName : "temp_bot");
    bf_mcp__admin_open_gate(pstReq);
  }
}

static void bf_mcp__admin_on_rc_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_mcp_admin_req_st *pstReq = (bf_mcp_admin_req_st *)pvUser;
  char acResp[320];

  if (NULL == pstReq)
    return;
  if (DM_OK != iRc)
  {
    bf_mcp__admin_fail(pstReq, bf_mcp__http_status_for_err(iRc), iRc, bf_errno_name(iRc));
    return;
  }
  (void)snprintf(acResp, sizeof(acResp),
                 (BF_MCP_ADMIN_OP_CONV_DISSOLVE == pstReq->eOp)
                     ? "{\"ok\":true,\"approved\":true,\"todo_id\":\"%s\","
                       "\"op\":\"botflow_chat_conv_dissolve\","
                       "\"result\":{\"conv_id\":%lld,\"dissolved\":true}}"
                     : "{\"ok\":true,\"approved\":true,\"todo_id\":\"%s\","
                       "\"op\":\"botflow_bot_delete\","
                       "\"result\":{\"bot_id\":%lld,\"deleted\":true}}",
                 pstReq->acTodoID, (long long)pstReq->i64TargetID);
  bf_mcp__reply_tool_ok(pstReq->u64ConnID, pstReq->acRpcIDRaw, acResp);
  dm_free_tag(pstReq);
}

static void bf_mcp__admin_on_proj_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstR,
                                          dm_io void *pvUser)
{
  bf_mcp_admin_req_st *pstReq = (bf_mcp_admin_req_st *)pvUser;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acTail[192];

  if (NULL == pstReq)
    return;
  if ((DM_OK != iRc) || (NULL == pstR))
  {
    bf_mcp__admin_fail(pstReq, bf_mcp__http_status_for_err(iRc), iRc, bf_errno_name(iRc));
    return;
  }
  (void)bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"ok\":true,\"approved\":true,\"todo_id\":");
  (void)bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstReq->acTodoID);
  (void)bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap,
                               ",\"op\":\"botflow_proj_create\",\"result\":{\"proj_uid\":");
  (void)bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstR->acProjUID);
  (void)snprintf(
      acTail, sizeof(acTail), ",\"proj_id\":%lld,\"manager_bot_id\":%lld,\"dm_conv_id\":%lld}}",
      (long long)pstR->i64ID, (long long)pstR->i64ManagerBotID, (long long)pstR->i64DmConvID);
  (void)bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acTail);
  if (NULL != pcBuf)
    bf_mcp__reply_tool_ok(pstReq->u64ConnID, pstReq->acRpcIDRaw, pcBuf);
  else
    bf_mcp__reply_rpc_err(pstReq->u64ConnID, 500, pstReq->acRpcIDRaw, DM_ALLOC, "out of memory");
  dm_free_tag(pcBuf);
  dm_free_tag(pstReq);
}

void bf_api_mcp_on_admin_op_reply(dm_in const char *pcTodoID, dm_in const char *pcAction,
                                  dm_in const char *pcAnswerJson)
{
  uint32 u32I = 0u;
  bf_mcp_admin_req_st *pstReq = NULL;
  int iRc = DM_OK;

  (void)pcAnswerJson;
  if ((NULL == pcTodoID) || ('\0' == pcTodoID[0]))
    return;
  for (u32I = 0u; u32I < BF_MCP_ADMIN_WAIT_MAX; u32I++)
  {
    if ((DM_TRUE == g_astMcpAdminWaits[u32I].bUsed) && (NULL != g_astMcpAdminWaits[u32I].pstReq) &&
        (0 == strcmp(g_astMcpAdminWaits[u32I].pstReq->acTodoID, pcTodoID)))
    {
      pstReq = g_astMcpAdminWaits[u32I].pstReq;
      g_astMcpAdminWaits[u32I].bUsed = DM_FALSE;
      g_astMcpAdminWaits[u32I].pstReq = NULL;
      break;
    }
  }
  if (NULL == pstReq)
    return;
  bf_mcp__admin_presence_leave(
      pstReq->i64BotID, pcTodoID,
      ((NULL != pcAction) && (0 == strcmp(pcAction, "allow_once"))) ? DM_TRUE : DM_FALSE);
  if ((NULL == pcAction) || (0 != strcmp(pcAction, "allow_once")))
  {
    const char *pcSt = ((NULL != pcAction) && (0 == strcmp(pcAction, "expired"))) ? "expired"
                       : ((NULL != pcAction) && ((0 == strcmp(pcAction, "cancel")) ||
                                                 (0 == strcmp(pcAction, "cancelled"))))
                           ? "cancelled"
                           : "denied";
    char acResp[256];
    (void)snprintf(acResp, sizeof(acResp),
                   "{\"ok\":false,\"approved\":false,\"todo_id\":\"%s\",\"op\":\"%s\","
                   "\"status\":\"%s\"}",
                   pstReq->acTodoID, bf_mcp__admin_op_name(pstReq->eOp), pcSt);
    bf_mcp__reply_tool_ok(pstReq->u64ConnID, pstReq->acRpcIDRaw, acResp);
    dm_free_tag(pstReq);
    return;
  }
  if (BF_MCP_ADMIN_OP_CONV_DISSOLVE == pstReq->eOp)
    iRc = bf_chat_conv_dissolve(pstReq->i64TargetID, bf_mcp__admin_on_rc_done, pstReq);
  else if (BF_MCP_ADMIN_OP_BOT_DELETE == pstReq->eOp)
    iRc = bf_chat_bot_delete(pstReq->i64TargetID, bf_mcp__admin_on_rc_done, pstReq);
  else
  {
    bf_ws_proj_create_req_st stCreate = {
        .pcName = pstReq->acTargetName,
        .pcWorkDir = ('\0' != pstReq->acWorkDir[0]) ? pstReq->acWorkDir : NULL,
        .pcStage = ('\0' != pstReq->acStage[0]) ? pstReq->acStage : NULL,
        .pcDesc = ('\0' != pstReq->acDesc[0]) ? pstReq->acDesc : NULL,
        .pcVendor = ('\0' != pstReq->acVendor[0]) ? pstReq->acVendor : NULL};
    iRc = bf_ws_proj_create(&stCreate, bf_mcp__admin_on_proj_created, pstReq);
  }
  if (DM_OK != iRc)
    bf_mcp__admin_fail(pstReq, bf_mcp__http_status_for_err(iRc), iRc, bf_errno_name(iRc));
}

static void bf_mcp__admin_gate_sweep(dm_in bool_t bAll, dm_in dm_conn_id_t u64ConnID,
                                     dm_in const char *pcNote)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_MCP_ADMIN_WAIT_MAX; u32I++)
  {
    bf_mcp_admin_req_st *pstReq = g_astMcpAdminWaits[u32I].pstReq;
    if ((DM_TRUE != g_astMcpAdminWaits[u32I].bUsed) || (NULL == pstReq))
      continue;
    if ((DM_FALSE == bAll) && (pstReq->u64ConnID != u64ConnID))
      continue;
    g_astMcpAdminWaits[u32I].bUsed = DM_FALSE;
    g_astMcpAdminWaits[u32I].pstReq = NULL;
    bf_mcp__admin_presence_leave(pstReq->i64BotID, pstReq->acTodoID, DM_FALSE);
    (void)gate_todo_cancel(pstReq->acTodoID, pcNote);
    dm_free_tag(pstReq);
  }
}

void bf_mcp__admin_gate_cleanup_all(void)
{
  bf_mcp__admin_gate_sweep(DM_TRUE, DM_CONN_ID_INVALID, "mcp_server_stopped");
}

void bf_mcp__admin_gate_drop_conn(dm_in dm_conn_id_t u64ConnID)
{
  bf_mcp__admin_gate_sweep(DM_FALSE, u64ConnID, "mcp_conn_closed");
}

bool_t bf_mcp__dispatch_admin_gate(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                   dm_in const char *pcToolName, dm_in const dm_json_val_t *pstRoot)
{
  bf_mcp_admin_op_et eOp;
  bf_mcp_admin_req_st *pstReq = NULL;

  if (0 == strcmp(pcToolName, "botflow_chat_conv_dissolve"))
    eOp = BF_MCP_ADMIN_OP_CONV_DISSOLVE;
  else if (0 == strcmp(pcToolName, "botflow_bot_delete"))
    eOp = BF_MCP_ADMIN_OP_BOT_DELETE;
  else if (0 == strcmp(pcToolName, "botflow_proj_create"))
    eOp = BF_MCP_ADMIN_OP_PROJ_CREATE;
  else
    return DM_FALSE;

  if (DM_TRUE != bf_mcp_tier_at_least(pstCtx, BF_MCP_TIER_DIRECTOR))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "director bot required");
    return DM_TRUE;
  }
  pstReq = (bf_mcp_admin_req_st *)dm_calloc_tag(1u, sizeof(*pstReq), BF_MEM_TAG_HTTP);
  if (NULL == pstReq)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return DM_TRUE;
  }
  pstReq->eOp = eOp;
  pstReq->u64ConnID = pstCtx->u64ConnID;
  pstReq->i64ProjID = pstCtx->i64ProjID;
  pstReq->i64BotID = pstCtx->i64BotID;
  pstReq->i64ConvID = dm_json_int(pstRoot, "/params/arguments/conv_id", 0);
  pstReq->i64TurnID = dm_json_int(pstRoot, "/params/arguments/turn_id", 0);
  pstReq->bAcceptSse = pstCtx->bAcceptSse;
  bf_str_copy(pstReq->acRpcIDRaw, sizeof(pstReq->acRpcIDRaw), pstCtx->acRpcIDRaw);
  bf_str_copy(pstReq->acReason, sizeof(pstReq->acReason),
              dm_json_str(pstRoot, "/params/arguments/reason", ""));

  if (BF_MCP_ADMIN_OP_CONV_DISSOLVE == eOp)
  {
    pstReq->i64TargetID = pstReq->i64ConvID;
    if (pstReq->i64TargetID <= 0)
      bf_mcp__admin_fail(pstReq, 400, BF_MCP_E_BAD_REQ, "missing conv_id");
    else if (DM_OK !=
             bf_chat_conv_list(pstCtx->i64ProjID, DM_TRUE, bf_mcp__admin_on_conv_list, pstReq))
      bf_mcp__admin_fail(pstReq, 500, DM_FAILD, "conv lookup failed");
    return DM_TRUE;
  }
  if (BF_MCP_ADMIN_OP_BOT_DELETE == eOp)
  {
    pstReq->i64TargetID = dm_json_int(pstRoot, "/params/arguments/bot_id", 0);
    if (pstReq->i64TargetID <= 0)
      bf_mcp__admin_fail(pstReq, 400, BF_MCP_E_BAD_REQ, "missing bot_id");
    else if ((pstReq->i64TargetID == pstCtx->i64BotID) ||
             (DM_TRUE == bf_mcp__admin_is_manager(pstCtx->i64ProjID, pstReq->i64TargetID)))
      bf_mcp__admin_fail(pstReq, 403, BF_MCP_E_FORBIDDEN, "cannot delete manager bot or self");
    else if (DM_OK != bf_chat_bot_get(pstReq->i64TargetID, bf_mcp__admin_on_bot_got, pstReq))
      bf_mcp__admin_fail(pstReq, 500, DM_FAILD, "bot lookup failed");
    return DM_TRUE;
  }
  {
    const char *pcName = dm_json_str(pstRoot, "/params/arguments/name", "");
    const char *pcWork = dm_json_str(pstRoot, "/params/arguments/local_work_dir", "");
    if ('\0' == pcWork[0])
      pcWork = dm_json_str(pstRoot, "/params/arguments/work_dir", "");
    while ((' ' == *pcName) || ('\t' == *pcName))
      pcName++;
    if (('\0' == pcName[0]) || (strlen(pcName) > BF_WS_NAME_MAX))
    {
      bf_mcp__admin_fail(pstReq, 400, BF_MCP_E_BAD_REQ, "invalid project name");
      return DM_TRUE;
    }
    if ('\0' != pcWork[0])
    {
      bf_ws_check_res_st stChk;
      memset(&stChk, 0, sizeof(stChk));
      if ((DM_OK != bf_ws_validate_and_norm_dir(pcWork, NULL, &stChk)) || (DM_OK != stChk.iErr))
      {
        bf_mcp__admin_fail(pstReq, 400, BF_MCP_E_BAD_REQ, "invalid local_work_dir");
        return DM_TRUE;
      }
      bf_str_copy(pstReq->acWorkDir, sizeof(pstReq->acWorkDir), stChk.acNormPath);
    }
    bf_str_copy(pstReq->acTargetName, sizeof(pstReq->acTargetName), pcName);
    bf_str_copy(pstReq->acStage, sizeof(pstReq->acStage),
                dm_json_str(pstRoot, "/params/arguments/stage", ""));
    bf_str_copy(pstReq->acDesc, sizeof(pstReq->acDesc),
                dm_json_str(pstRoot, "/params/arguments/description", ""));
    bf_str_copy(pstReq->acVendor, sizeof(pstReq->acVendor),
                dm_json_str(pstRoot, "/params/arguments/vendor", ""));
    bf_mcp__admin_open_gate(pstReq);
  }
  return DM_TRUE;
}
