/**
 ******************************************************************************
 * @file    bf_api_mcp_proj_dir.c
 * @brief   BF-616 (narrowed): 只读跨项目总监目录 MCP 工具 botflow_proj_list_directors。
 *          - 严格仅允许一级项目管理（Director）调用，非总监返回 403 (-204003)；
 *          - 纯调 B1 bf_ws_proj_list + B2 bf_chat_bot_get + S-push push_presence_get，
 *            零 SQL 访问、零泄漏。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.mcp.proj_dir"

#include "bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_svc_push.h"

#include <stdio.h>
#include <string.h>

typedef struct bf_mcp_proj_dir_ent
{
  int64 i64ProjID;
  char acProjUID[BF_WS_UID_CAP];
  char acProjName[128];
  bool_t bArchived;
  bool_t bIsSelf;
  int64 i64DirBotID;
  char acDirBotUID[BF_CHAT_UID_CAP];
  char acDirName[BF_CHAT_NAME_CAP];
  char acExecDev[BF_CHAT_DEV_CAP];
  bf_bot_presence_state_et ePresence;
} bf_mcp_proj_dir_ent_st;

typedef struct bf_mcp_proj_dir_ctx
{
  dm_conn_id_t u64ConnID;
  int64 i64CallerProjID;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  bf_mcp_proj_dir_ent_st *pastEnts;
  uint32 u32Count;
  uint32 u32Cursor;
} bf_mcp_proj_dir_ctx_st;

static const char *bf_mcp__pdir_presence_str(dm_in bf_bot_presence_state_et eSt)
{
  switch (eSt)
  {
  case BF_BOT_ST_QUEUED:
    return "QUEUED";
  case BF_BOT_ST_STARTING:
    return "STARTING";
  case BF_BOT_ST_STREAMING:
    return "STREAMING";
  case BF_BOT_ST_CANCELLING:
    return "CANCELLING";
  case BF_BOT_ST_THINKING:
    return "THINKING";
  case BF_BOT_ST_TOOL_CALLING:
    return "TOOL_CALLING";
  case BF_BOT_ST_WAITING_USER:
    return "WAITING_USER";
  case BF_BOT_ST_PAUSED:
    return "PAUSED";
  case BF_BOT_ST_ERROR:
    return "ERROR";
  case BF_BOT_ST_OFFLINE:
    return "OFFLINE";
  case BF_BOT_ST_IDLE:
  default:
    return "IDLE";
  }
}

static void bf_mcp__pdir_ctx_free(dm_io bf_mcp_proj_dir_ctx_st *pstC)
{
  if (NULL == pstC)
  {
    return;
  }
  if (NULL != pstC->pastEnts)
  {
    dm_free_tag(pstC->pastEnts);
  }
  dm_free_tag(pstC);
}

static void bf_mcp__pdir_append_kv(dm_io int *piRc, dm_io char **ppcBuf, dm_io size_t *puLen,
                                   dm_io size_t *puCap, dm_in const char *pcPrefix,
                                   dm_in const char *pcVal)
{
  if (DM_OK == *piRc)
  {
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, pcPrefix);
  }
  if (DM_OK == *piRc)
  {
    *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, (NULL != pcVal) ? pcVal : "");
  }
}

static void bf_mcp__pdir_reply(dm_io bf_mcp_proj_dir_ctx_st *pstC)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint32 u32I = 0u;
  int iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"directors\":[");

  for (u32I = 0u; (DM_OK == iRc) && (u32I < pstC->u32Count); u32I++)
  {
    const bf_mcp_proj_dir_ent_st *pstE = &pstC->pastEnts[u32I];
    char acPart[160];

    if (u32I > 0u)
    {
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    }
    if (DM_OK == iRc)
    {
      (void)snprintf(acPart, sizeof(acPart), "{\"proj_id\":%lld", (long long)pstE->i64ProjID);
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acPart);
    }
    bf_mcp__pdir_append_kv(&iRc, &pcBuf, &uLen, &uCap, ",\"proj_uid\":", pstE->acProjUID);
    bf_mcp__pdir_append_kv(&iRc, &pcBuf, &uLen, &uCap, ",\"proj_name\":", pstE->acProjName);
    if (DM_OK == iRc)
    {
      (void)snprintf(acPart, sizeof(acPart),
                     ",\"archived\":%s,\"is_self_project\":%s,\"director_bot_id\":%lld",
                     (DM_TRUE == pstE->bArchived) ? "true" : "false",
                     (DM_TRUE == pstE->bIsSelf) ? "true" : "false", (long long)pstE->i64DirBotID);
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acPart);
    }
    bf_mcp__pdir_append_kv(&iRc, &pcBuf, &uLen, &uCap, ",\"director_bot_uid\":", pstE->acDirBotUID);
    bf_mcp__pdir_append_kv(&iRc, &pcBuf, &uLen, &uCap, ",\"director_name\":", pstE->acDirName);
    bf_mcp__pdir_append_kv(&iRc, &pcBuf, &uLen, &uCap, ",\"exec_device_id\":", pstE->acExecDev);
    bf_mcp__pdir_append_kv(&iRc, &pcBuf, &uLen, &uCap,
                           ",\"presence_state\":", bf_mcp__pdir_presence_str(pstE->ePresence));
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]}");
  }
  if ((DM_OK == iRc) && (NULL != pcBuf))
  {
    bf_mcp__reply_tool_ok(pstC->u64ConnID, pstC->acRpcIDRaw, pcBuf);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, 500, pstC->acRpcIDRaw, DM_ALLOC, "out of memory");
  }
  dm_free_tag(pcBuf);
  bf_mcp__pdir_ctx_free(pstC);
}

static void bf_mcp__pdir_fetch_next(dm_io bf_mcp_proj_dir_ctx_st *pstC);

static void bf_mcp__on_pdir_bot_got(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot,
                                    dm_io void *pvUser)
{
  bf_mcp_proj_dir_ctx_st *pstC = (bf_mcp_proj_dir_ctx_st *)pvUser;

  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK == iRc) && (NULL != pstBot) && (pstC->u32Cursor < pstC->u32Count))
  {
    bf_mcp_proj_dir_ent_st *pstE = &pstC->pastEnts[pstC->u32Cursor];
    bf_push_presence_st stPres;

    bf_str_copy(pstE->acDirBotUID, sizeof(pstE->acDirBotUID), pstBot->acBotUID);
    bf_str_copy(pstE->acDirName, sizeof(pstE->acDirName), pstBot->acName);
    bf_str_copy(pstE->acExecDev, sizeof(pstE->acExecDev), pstBot->acExecDeviceID);
    memset(&stPres, 0, sizeof(stPres));
    stPres.eState = BF_BOT_ST_IDLE;
    (void)push_presence_get(pstE->i64DirBotID, &stPres);
    pstE->ePresence = stPres.eState;
  }
  pstC->u32Cursor++;
  bf_mcp__pdir_fetch_next(pstC);
}

static void bf_mcp__pdir_fetch_next(dm_io bf_mcp_proj_dir_ctx_st *pstC)
{
  while (pstC->u32Cursor < pstC->u32Count)
  {
    int64 i64DirID = pstC->pastEnts[pstC->u32Cursor].i64DirBotID;
    if ((i64DirID > 0) && (DM_OK == bf_chat_bot_get(i64DirID, bf_mcp__on_pdir_bot_got, pstC)))
    {
      return;
    }
    pstC->u32Cursor++;
  }
  bf_mcp__pdir_reply(pstC);
}

static void bf_mcp__on_pdir_proj_list(dm_in int iRc, dm_in const bf_ws_proj_list_res_st *pstRes,
                                      dm_io void *pvUser)
{
  bf_mcp_proj_dir_ctx_st *pstC = (bf_mcp_proj_dir_ctx_st *)pvUser;
  uint32 u32I = 0u;
  uint32 u32Valid = 0u;

  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstRes))
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iRc), pstC->acRpcIDRaw,
                          (DM_OK != iRc) ? iRc : DM_FAILD, bf_errno_name(iRc));
    bf_mcp__pdir_ctx_free(pstC);
    return;
  }
  for (u32I = 0u; u32I < pstRes->u32Count; u32I++)
  {
    if (pstRes->pstItems[u32I].i64ManagerBotID > 0)
    {
      u32Valid++;
    }
  }
  if (0u == u32Valid)
  {
    bf_mcp__pdir_reply(pstC);
    return;
  }
  pstC->pastEnts =
      (bf_mcp_proj_dir_ent_st *)dm_calloc_tag(u32Valid, sizeof(*pstC->pastEnts), BF_MEM_TAG_HTTP);
  if (NULL == pstC->pastEnts)
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, 500, pstC->acRpcIDRaw, DM_ALLOC, "out of memory");
    bf_mcp__pdir_ctx_free(pstC);
    return;
  }
  for (u32I = 0u; u32I < pstRes->u32Count; u32I++)
  {
    const bf_proj_st *pstP = &pstRes->pstItems[u32I];
    bf_mcp_proj_dir_ent_st *pstE = NULL;
    if (pstP->i64ManagerBotID <= 0)
    {
      continue;
    }
    pstE = &pstC->pastEnts[pstC->u32Count++];
    pstE->i64ProjID = pstP->i64ID;
    bf_str_copy(pstE->acProjUID, sizeof(pstE->acProjUID), pstP->acProjUID);
    bf_str_copy(pstE->acProjName, sizeof(pstE->acProjName), pstP->acName);
    pstE->bArchived = pstP->bArchived;
    pstE->bIsSelf = (pstP->i64ID == pstC->i64CallerProjID) ? DM_TRUE : DM_FALSE;
    pstE->i64DirBotID = pstP->i64ManagerBotID;
    pstE->ePresence = BF_BOT_ST_IDLE;
  }
  bf_mcp__pdir_fetch_next(pstC);
}

bool_t bf_mcp__dispatch_proj_dir(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                 dm_in const char *pcToolName, dm_in const dm_json_val_t *pstRoot)
{
  bf_mcp_proj_dir_ctx_st *pstC = NULL;
  bool_t bIncludeArchived = DM_FALSE;
  int iRc = DM_OK;

  if (0 != strcmp(pcToolName, "botflow_proj_list_directors"))
  {
    return DM_FALSE;
  }
  if (DM_TRUE != bf_mcp__require_tier(pstCtx, BF_MCP_TIER_DIRECTOR,
                                      "botflow_proj_list_directors requires director bot"))
  {
    return DM_TRUE;
  }
  pstC = (bf_mcp_proj_dir_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_MEM_TAG_HTTP);
  if (NULL == pstC)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return DM_TRUE;
  }
  pstC->u64ConnID = pstCtx->u64ConnID;
  pstC->i64CallerProjID = pstCtx->i64ProjID;
  bf_str_copy(pstC->acRpcIDRaw, sizeof(pstC->acRpcIDRaw), pstCtx->acRpcIDRaw);
  bIncludeArchived = dm_json_bool(pstRoot, "/params/arguments/include_archived", DM_FALSE);
  iRc = bf_ws_proj_list(bIncludeArchived, NULL, bf_mcp__on_pdir_proj_list, pstC);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    bf_mcp__pdir_ctx_free(pstC);
  }
  return DM_TRUE;
}
