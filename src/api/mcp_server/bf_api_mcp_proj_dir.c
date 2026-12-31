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
#include "svc/sync/bf_svc_sync.h"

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

/* =============== BF-1083: Director-only botflow_proj_set_utilization_whitelist =============== */

#define BF_MCP_UTIL_WL_FWD_TMO_MS 12000u

typedef struct bf_mcp_util_bot_map
{
  int64 i64BotID;
  char acBotUID[BF_CHAT_UID_CAP];
} bf_mcp_util_bot_map_st;

typedef struct bf_mcp_util_wl_ctx
{
  dm_conn_id_t u64ConnID;
  int64 i64ProjID;
  int64 i64ExpectedUpd;
  bool_t bDryRun;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  char acProjUID[BF_WS_UID_CAP];
  bf_ws_util_whitelist_st stWl;
  bf_mcp_util_bot_map_st *pastBots;
  uint32 u32BotCount;
} bf_mcp_util_wl_ctx_st;

static void bf_mcp__util_wl_ctx_free(dm_io bf_mcp_util_wl_ctx_st *pstC)
{
  if (NULL == pstC)
    return;
  dm_free_tag(pstC->pastBots);
  dm_free_tag(pstC);
}

static const char *bf_mcp__util_wl_find_uid(dm_in const bf_mcp_util_wl_ctx_st *pstC,
                                            dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < pstC->u32BotCount; u32I++)
  {
    if ((pstC->pastBots[u32I].i64BotID == i64BotID) && ('\0' != pstC->pastBots[u32I].acBotUID[0]))
      return pstC->pastBots[u32I].acBotUID;
  }
  return NULL;
}

static int64 bf_mcp__util_wl_find_local_id(dm_in const bf_mcp_util_wl_ctx_st *pstC,
                                           dm_in const char *pcBotUID)
{
  uint32 u32I = 0u;
  if ((NULL == pcBotUID) || ('\0' == pcBotUID[0]))
    return 0;
  for (u32I = 0u; u32I < pstC->u32BotCount; u32I++)
  {
    if (0 == strcmp(pstC->pastBots[u32I].acBotUID, pcBotUID))
      return pstC->pastBots[u32I].i64BotID;
  }
  return 0;
}

static void bf_mcp__util_wl_on_util(dm_in int iRc, dm_in const char *pcUtilJson, dm_in size_t uLen,
                                    dm_io void *pvUser)
{
  bf_mcp_util_wl_ctx_st *pstC = (bf_mcp_util_wl_ctx_st *)pvUser;
  char *pcBuf = NULL;
  size_t uOutLen = 0u;
  size_t uOutCap = 0u;
  char acHdr[128];
  int iAppRc = DM_OK;

  if (NULL == pstC)
    return;
  if ((DM_OK != iRc) || (NULL == pcUtilJson) || (0u == uLen))
  {
    int iErr = (DM_OK != iRc) ? iRc : DM_FAILD;
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iErr), pstC->acRpcIDRaw,
                          iErr, bf_errno_name(iErr));
    bf_mcp__util_wl_ctx_free(pstC);
    return;
  }
  if (DM_TRUE == pstC->bDryRun)
    (void)snprintf(acHdr, sizeof(acHdr),
                   "{\"ok\":true,\"proj_id\":%lld,\"dry_run\":true,"
                   "\"utilization\":",
                   (long long)pstC->i64ProjID);
  else
    (void)snprintf(acHdr, sizeof(acHdr),
                   "{\"ok\":true,\"proj_id\":%lld,\"utilization\":", (long long)pstC->i64ProjID);

  iAppRc = bf_mcp__sb_append_cstr(&pcBuf, &uOutLen, &uOutCap, acHdr);
  if (DM_OK == iAppRc)
    iAppRc = bf_mcp__sb_append(&pcBuf, &uOutLen, &uOutCap, pcUtilJson, uLen);
  if (DM_OK == iAppRc)
    iAppRc = bf_mcp__sb_append_cstr(&pcBuf, &uOutLen, &uOutCap, "}");
  if ((DM_OK == iAppRc) && (NULL != pcBuf))
    bf_mcp__reply_tool_ok(pstC->u64ConnID, pstC->acRpcIDRaw, pcBuf);
  else
    bf_mcp__reply_rpc_err(pstC->u64ConnID, 500, pstC->acRpcIDRaw, DM_ALLOC, "out of memory");
  dm_free_tag(pcBuf);
  bf_mcp__util_wl_ctx_free(pstC);
}

static void bf_mcp__util_wl_on_set(dm_in int iRc, dm_in int64 i64ProjID,
                                   dm_in const bf_ws_util_whitelist_st *pstWl, dm_io void *pvUser)
{
  bf_mcp_util_wl_ctx_st *pstC = (bf_mcp_util_wl_ctx_st *)pvUser;
  (void)pstWl;
  if (NULL == pstC)
    return;
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iRc), pstC->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    bf_mcp__util_wl_ctx_free(pstC);
    return;
  }
  iRc = bf_chat_proj_utilization_emit_async(i64ProjID, DM_TRUE, bf_mcp__util_wl_on_util, pstC);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iRc), pstC->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    bf_mcp__util_wl_ctx_free(pstC);
  }
}

static dm_json_mut_val_t *bf_mcp__util_wl_build_local_ids(dm_io dm_json_mut_doc_t *pstMut,
                                                          dm_in const bf_mcp_util_wl_ctx_st *pstC,
                                                          dm_in const dm_json_val_t *pstUidsOpt)
{
  dm_json_mut_val_t *pstArr = dm_json_mut_arr(pstMut);
  int64 ai64Seen[BF_WS_UTIL_EXCL_BOTS_MAX];
  uint32 u32Seen = 0u;
  uint32 u32J = 0u;

  if (NULL == pstArr)
    return NULL;
  if ((NULL != pstUidsOpt) && (DM_JSON_ARR == dm_json_val_type(pstUidsOpt)))
  {
    size_t uCnt = dm_json_arr_size(pstUidsOpt);
    for (size_t uI = 0u; uI < uCnt; uI++)
    {
      const dm_json_val_t *pstIt = dm_json_arr_get(pstUidsOpt, uI);
      size_t uSLen = 0u;
      const char *pcUid = (NULL != pstIt) ? dm_json_val_str(pstIt, &uSLen) : NULL;
      int64 i64Local =
          ((NULL != pcUid) && (uSLen > 0u)) ? bf_mcp__util_wl_find_local_id(pstC, pcUid) : 0;
      bool_t bDup = DM_FALSE;
      if (i64Local <= 0)
        continue;
      for (u32J = 0u; u32J < u32Seen; u32J++)
        if (ai64Seen[u32J] == i64Local)
          bDup = DM_TRUE;
      if ((DM_FALSE == bDup) && (u32Seen < BF_WS_UTIL_EXCL_BOTS_MAX))
      {
        ai64Seen[u32Seen++] = i64Local;
        (void)dm_json_mut_arr_add(pstArr, dm_json_mut_int(pstMut, i64Local));
      }
    }
    return pstArr;
  }
  for (u32J = 0u; u32J < pstC->stWl.u32ExcludedBotCount; u32J++)
    (void)dm_json_mut_arr_add(pstArr, dm_json_mut_int(pstMut, pstC->stWl.ai64ExcludedBotIDs[u32J]));
  return pstArr;
}

static char *bf_mcp__util_wl_remap_resp(dm_in const bf_mcp_util_wl_ctx_st *pstC,
                                        dm_in const char *pcResp, dm_in size_t uLen)
{
  dm_json_doc_t *pstDoc = dm_json_read(pcResp, uLen, 0u, NULL);
  const dm_json_val_t *pstRoot = NULL;
  const dm_json_val_t *pstUtil = NULL;
  const dm_json_val_t *pstUids = NULL;
  dm_json_mut_doc_t *pstMut = NULL;
  dm_json_mut_val_t *pstMRoot = NULL;
  char *pcOut = NULL;
  size_t uOutLen = 0u;

  if (NULL == pstDoc)
    return NULL;
  pstRoot = dm_json_doc_root(pstDoc);
  if ((NULL == pstRoot) || (DM_JSON_OBJ != dm_json_val_type(pstRoot)))
  {
    dm_json_doc_free(pstDoc);
    return NULL;
  }
  pstMut = dm_json_mut_new(DM_FALSE);
  if (NULL != pstMut)
  {
    pstMRoot = dm_json_mut_copy(pstMut, pstRoot);
    if (NULL != pstMRoot)
    {
      dm_json_mut_set_root(pstMut, pstMRoot);
      (void)dm_json_mut_obj_put(pstMut, pstMRoot, "proj_id",
                                dm_json_mut_int(pstMut, pstC->i64ProjID));
      pstUtil = dm_json_obj_get(pstRoot, "utilization");
      pstUids = dm_json_obj_get(pstRoot, "excluded_bot_uids");
      if (((NULL == pstUids) || (DM_JSON_ARR != dm_json_val_type(pstUids))) && (NULL != pstUtil) &&
          (DM_JSON_OBJ == dm_json_val_type(pstUtil)))
      {
        pstUids = dm_json_obj_get(pstUtil, "excluded_bot_uids");
      }
      if ((NULL != pstUtil) && (DM_JSON_OBJ == dm_json_val_type(pstUtil)))
      {
        dm_json_mut_val_t *pstMUtil = dm_json_mut_copy(pstMut, pstUtil);
        dm_json_mut_val_t *pstLocalIds = bf_mcp__util_wl_build_local_ids(pstMut, pstC, pstUids);
        if ((NULL != pstMUtil) && (NULL != pstLocalIds))
        {
          (void)dm_json_mut_obj_put(pstMut, pstMUtil, "excluded_bot_ids", pstLocalIds);
          (void)dm_json_mut_obj_put(pstMut, pstMRoot, "utilization", pstMUtil);
        }
      }
      pcOut = dm_json_write(pstMut, &uOutLen);
    }
    dm_json_mut_free(pstMut);
  }
  dm_json_doc_free(pstDoc);
  return pcOut;
}

static void bf_mcp__util_wl_on_fwd_resp(dm_in int iRc, dm_in const char *pcResp, dm_in size_t uLen,
                                        dm_io void *pvUser)
{
  bf_mcp_util_wl_ctx_st *pstC = (bf_mcp_util_wl_ctx_st *)pvUser;
  if (NULL == pstC)
    return;
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iRc), pstC->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
  }
  else if ((NULL != pcResp) && (uLen > 0u))
  {
    char *pcRemapped = bf_mcp__util_wl_remap_resp(pstC, pcResp, uLen);
    if (NULL != pcRemapped)
    {
      bf_mcp__reply_tool_ok(pstC->u64ConnID, pstC->acRpcIDRaw, pcRemapped);
      dm_json_free(pcRemapped);
    }
    else
    {
      bf_mcp__reply_rpc_err(pstC->u64ConnID, 502, pstC->acRpcIDRaw, DM_FAILD,
                            "invalid primary utilization whitelist response");
    }
  }
  else
  {
    char acOk[96];
    (void)snprintf(acOk, sizeof(acOk), "{\"ok\":true,\"proj_id\":%lld}",
                   (long long)pstC->i64ProjID);
    bf_mcp__reply_tool_ok(pstC->u64ConnID, pstC->acRpcIDRaw, acOk);
  }
  bf_mcp__util_wl_ctx_free(pstC);
}

static int bf_mcp__util_wl_parse_arrays(dm_in const dm_json_val_t *pstArgs,
                                        dm_out bf_ws_util_whitelist_st *pstWl,
                                        dm_out bool_t *pbHasFields, dm_out const char **ppcErrMsg)
{
  const dm_json_val_t *pstBots =
      (NULL != pstArgs) ? dm_json_obj_get(pstArgs, "excluded_bot_ids") : NULL;
  const dm_json_val_t *pstRoles =
      (NULL != pstArgs) ? dm_json_obj_get(pstArgs, "excluded_roles") : NULL;
  size_t uI = 0u;
  uint32 u32J = 0u;

  memset(pstWl, 0, sizeof(*pstWl));
  *pbHasFields = ((NULL != pstBots) || (NULL != pstRoles)) ? DM_TRUE : DM_FALSE;

  if (NULL != pstBots)
  {
    size_t uCnt = 0u;
    if (DM_JSON_ARR != dm_json_val_type(pstBots))
    {
      *ppcErrMsg = "excluded_bot_ids must be an array of positive integers";
      return BF_MCP_E_BAD_REQ;
    }
    uCnt = dm_json_arr_size(pstBots);
    if (uCnt > BF_WS_UTIL_EXCL_BOTS_MAX)
    {
      *ppcErrMsg = "excluded_bot_ids exceeds max 64 items";
      return BF_MCP_E_BAD_REQ;
    }
    for (uI = 0u; uI < uCnt; uI++)
    {
      const dm_json_val_t *pstIt = dm_json_arr_get(pstBots, uI);
      int64 i64Bid = 0;
      bool_t bDup = DM_FALSE;
      if ((NULL == pstIt) || (DM_TRUE != dm_json_val_int(pstIt, &i64Bid)) || (i64Bid <= 0))
      {
        *ppcErrMsg = "excluded_bot_ids elements must be positive integers";
        return BF_MCP_E_BAD_REQ;
      }
      for (u32J = 0u; u32J < pstWl->u32ExcludedBotCount; u32J++)
      {
        if (pstWl->ai64ExcludedBotIDs[u32J] == i64Bid)
          bDup = DM_TRUE;
      }
      if (DM_FALSE == bDup)
        pstWl->ai64ExcludedBotIDs[pstWl->u32ExcludedBotCount++] = i64Bid;
    }
  }
  if (NULL != pstRoles)
  {
    size_t uCnt = 0u;
    if (DM_JSON_ARR != dm_json_val_type(pstRoles))
    {
      *ppcErrMsg = "excluded_roles must be an array of strings";
      return BF_MCP_E_BAD_REQ;
    }
    uCnt = dm_json_arr_size(pstRoles);
    if (uCnt > BF_WS_UTIL_EXCL_ROLES_MAX)
    {
      *ppcErrMsg = "excluded_roles exceeds max 32 items";
      return BF_MCP_E_BAD_REQ;
    }
    for (uI = 0u; uI < uCnt; uI++)
    {
      const dm_json_val_t *pstIt = dm_json_arr_get(pstRoles, uI);
      size_t uLen = 0u;
      const char *pcS = (NULL != pstIt) ? dm_json_val_str(pstIt, &uLen) : NULL;
      bool_t bDup = DM_FALSE;
      if ((NULL == pcS) || (uLen >= BF_WS_UTIL_EXCL_ROLE_CAP))
      {
        *ppcErrMsg = "excluded_roles elements must be strings shorter than 64 bytes";
        return BF_MCP_E_BAD_REQ;
      }
      for (u32J = 0u; u32J < pstWl->u32ExcludedRoleCount; u32J++)
      {
        if (0 == strcmp(pstWl->aacExcludedRoles[u32J], pcS))
          bDup = DM_TRUE;
      }
      if (DM_FALSE == bDup)
        bf_str_copy(pstWl->aacExcludedRoles[pstWl->u32ExcludedRoleCount++],
                    BF_WS_UTIL_EXCL_ROLE_CAP, pcS);
    }
  }
  return DM_OK;
}

static void bf_mcp__util_wl_fwd_send(dm_io bf_mcp_util_wl_ctx_st *pstC)
{
  char acPrimaryDev[BF_CLUSTER_DEV_ID_CAP];
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acNum[64];
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((DM_FALSE == bf_svc_sync_rpc_resolve_primary(acPrimaryDev, sizeof(acPrimaryDev))) ||
      (DM_FALSE == bf_svc_sync_has_authed_peer(acPrimaryDev)))
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(BF_CLUSTER_E_DEVICE_OFFLINE),
                          pstC->acRpcIDRaw, BF_CLUSTER_E_DEVICE_OFFLINE,
                          bf_errno_name(BF_CLUSTER_E_DEVICE_OFFLINE));
    bf_mcp__util_wl_ctx_free(pstC);
    return;
  }
  iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"proj_uid\":");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstC->acProjUID);
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"excluded_roles\":[");
  for (u32I = 0u; (DM_OK == iRc) && (u32I < pstC->stWl.u32ExcludedRoleCount); u32I++)
  {
    if (u32I > 0u)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstC->stWl.aacExcludedRoles[u32I]);
  }
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "],\"excluded_bot_uids\":[");
  for (u32I = 0u; (DM_OK == iRc) && (u32I < pstC->stWl.u32ExcludedBotCount); u32I++)
  {
    const char *pcBotUid = bf_mcp__util_wl_find_uid(pstC, pstC->stWl.ai64ExcludedBotIDs[u32I]);
    if (NULL == pcBotUid)
    {
      char acForeignUid[BF_CHAT_UID_CAP];
      bool_t bForeign = (DM_OK == bf_chat_bot_get_uid_cached(pstC->stWl.ai64ExcludedBotIDs[u32I],
                                                             acForeignUid, sizeof(acForeignUid)))
                            ? DM_TRUE
                            : DM_FALSE;
      dm_free_tag(pcBuf);
      bf_mcp__reply_rpc_err(pstC->u64ConnID, (DM_TRUE == bForeign) ? 403 : 400, pstC->acRpcIDRaw,
                            (DM_TRUE == bForeign) ? BF_MCP_E_FORBIDDEN : BF_MCP_E_BAD_REQ,
                            (DM_TRUE == bForeign) ? "excluded_bot_ids contains cross-project bot"
                                                  : "excluded_bot_ids contains unknown bot_id");
      bf_mcp__util_wl_ctx_free(pstC);
      return;
    }
    if (u32I > 0u)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcBotUid);
  }
  if (DM_OK == iRc)
  {
    (void)snprintf(acNum, sizeof(acNum), "],\"expected_updated_at_ms\":%lld}",
                   (long long)pstC->i64ExpectedUpd);
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acNum);
  }
  if ((DM_OK != iRc) || (NULL == pcBuf))
  {
    dm_free_tag(pcBuf);
    bf_mcp__reply_rpc_err(pstC->u64ConnID, 500, pstC->acRpcIDRaw, DM_ALLOC, "out of memory");
    bf_mcp__util_wl_ctx_free(pstC);
    return;
  }
  iRc = bf_svc_sync_rpc_call_primary(BF_RPC_TASK_UTILIZATION_WHITELIST_SET, 0u, pcBuf, uLen,
                                     BF_MCP_UTIL_WL_FWD_TMO_MS, bf_mcp__util_wl_on_fwd_resp, pstC);
  dm_free_tag(pcBuf);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iRc), pstC->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    bf_mcp__util_wl_ctx_free(pstC);
  }
}

static void bf_mcp__util_wl_on_fwd_bots(dm_in int iRc, dm_in const bf_chat_bot_st *pastBots,
                                        dm_in uint32 u32Count, dm_io void *pvUser)
{
  bf_mcp_util_wl_ctx_st *pstC = (bf_mcp_util_wl_ctx_st *)pvUser;
  uint32 u32I = 0u;

  if (NULL == pstC)
    return;
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iRc), pstC->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    bf_mcp__util_wl_ctx_free(pstC);
    return;
  }
  if ((u32Count > 0u) && (NULL != pastBots))
  {
    pstC->pastBots =
        (bf_mcp_util_bot_map_st *)dm_calloc_tag(u32Count, sizeof(*pstC->pastBots), BF_MEM_TAG_HTTP);
    if (NULL == pstC->pastBots)
    {
      bf_mcp__reply_rpc_err(pstC->u64ConnID, 500, pstC->acRpcIDRaw, DM_ALLOC, "out of memory");
      bf_mcp__util_wl_ctx_free(pstC);
      return;
    }
    pstC->u32BotCount = u32Count;
    for (u32I = 0u; u32I < u32Count; u32I++)
    {
      pstC->pastBots[u32I].i64BotID = pastBots[u32I].i64ID;
      bf_str_copy(pstC->pastBots[u32I].acBotUID, sizeof(pstC->pastBots[u32I].acBotUID),
                  pastBots[u32I].acBotUID);
    }
  }
  bf_mcp__util_wl_fwd_send(pstC);
}

static void bf_mcp__util_wl_on_fwd_proj(dm_in int iRc, dm_in const bf_proj_st *pstProj,
                                        dm_io void *pvUser)
{
  bf_mcp_util_wl_ctx_st *pstC = (bf_mcp_util_wl_ctx_st *)pvUser;
  if (NULL == pstC)
    return;
  if ((DM_OK != iRc) || (NULL == pstProj) || ('\0' == pstProj->acProjUID[0]))
  {
    int iErr = (DM_OK != iRc) ? iRc : DM_NOT_FOUND;
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iErr), pstC->acRpcIDRaw,
                          iErr, bf_errno_name(iErr));
    bf_mcp__util_wl_ctx_free(pstC);
    return;
  }
  bf_str_copy(pstC->acProjUID, sizeof(pstC->acProjUID), pstProj->acProjUID);
  iRc = bf_chat_bot_list(pstC->i64ProjID, DM_TRUE, bf_mcp__util_wl_on_fwd_bots, pstC);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iRc), pstC->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    bf_mcp__util_wl_ctx_free(pstC);
  }
}

static void bf_mcp__util_wl_fwd_primary(dm_io bf_mcp_util_wl_ctx_st *pstC,
                                        dm_in const bf_ws_util_whitelist_st *pstWl,
                                        dm_in int64 i64ExpectedUpd)
{
  char acPrimaryDev[BF_CLUSTER_DEV_ID_CAP];
  int iRc = DM_OK;

  if ((DM_FALSE == bf_svc_sync_rpc_resolve_primary(acPrimaryDev, sizeof(acPrimaryDev))) ||
      (DM_FALSE == bf_svc_sync_has_authed_peer(acPrimaryDev)))
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(BF_CLUSTER_E_DEVICE_OFFLINE),
                          pstC->acRpcIDRaw, BF_CLUSTER_E_DEVICE_OFFLINE,
                          bf_errno_name(BF_CLUSTER_E_DEVICE_OFFLINE));
    bf_mcp__util_wl_ctx_free(pstC);
    return;
  }
  pstC->stWl = *pstWl;
  pstC->i64ExpectedUpd = i64ExpectedUpd;
  iRc = bf_ws_proj_get(pstC->i64ProjID, NULL, NULL, bf_mcp__util_wl_on_fwd_proj, pstC);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iRc), pstC->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    bf_mcp__util_wl_ctx_free(pstC);
  }
}

static bool_t bf_mcp__util_wl_check_keys(dm_in const dm_json_val_t *pstArgs)
{
  dm_json_obj_iter_st stIt;
  const char *pcKey = NULL;
  size_t uKeyLen = 0u;
  const dm_json_val_t *pstVal = NULL;

  if (NULL == pstArgs)
    return DM_TRUE;
  dm_json_obj_iter_init(pstArgs, &stIt);
  while (DM_TRUE == dm_json_obj_iter_next(&stIt, &pcKey, &uKeyLen, &pstVal))
  {
    (void)pstVal;
    if ((NULL == pcKey) ||
        (((uKeyLen != 16u) || (0 != memcmp(pcKey, "excluded_bot_ids", 16u))) &&
         ((uKeyLen != 14u) || (0 != memcmp(pcKey, "excluded_roles", 14u))) &&
         ((uKeyLen != 22u) || (0 != memcmp(pcKey, "expected_updated_at_ms", 22u))) &&
         ((uKeyLen != 7u) || (0 != memcmp(pcKey, "proj_id", 7u))) &&
         ((uKeyLen != 7u) || (0 != memcmp(pcKey, "dry_run", 7u)))))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static void bf_mcp__handle_proj_set_util_wl(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                            dm_in const dm_json_val_t *pstRoot)
{
  const dm_json_val_t *pstParams = dm_json_obj_get(pstRoot, "params");
  const dm_json_val_t *pstArgs =
      (NULL != pstParams) ? dm_json_obj_get(pstParams, "arguments") : NULL;
  const dm_json_val_t *pstProjArg = NULL;
  const dm_json_val_t *pstDryArg = NULL;
  const dm_json_val_t *pstExpArg = NULL;
  bf_ws_util_whitelist_st stWl;
  bf_cluster_status_st stCl;
  bf_mcp_util_wl_ctx_st *pstC = NULL;
  const char *pcErrMsg = "invalid arguments";
  int64 i64ArgProj = 0;
  int64 i64ExpectedUpd = 0;
  bool_t bDryRun = DM_FALSE;
  bool_t bHasFields = DM_FALSE;
  int iRc = DM_OK;

  if (DM_TRUE != bf_mcp__require_tier(pstCtx, BF_MCP_TIER_DIRECTOR,
                                      "botflow_proj_set_utilization_whitelist requires director "
                                      "bot"))
    return;
  if (pstCtx->i64ProjID <= 0)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "invalid caller project context");
    return;
  }
  if ((NULL != pstArgs) && (DM_JSON_OBJ != dm_json_val_type(pstArgs)))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "arguments must be an object");
    return;
  }
  if (DM_TRUE != bf_mcp__util_wl_check_keys(pstArgs))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "unknown argument key not allowed");
    return;
  }
  pstProjArg = (NULL != pstArgs) ? dm_json_obj_get(pstArgs, "proj_id") : NULL;
  if (NULL != pstProjArg)
  {
    if ((DM_TRUE != dm_json_val_int(pstProjArg, &i64ArgProj)) || (i64ArgProj <= 0))
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                            "proj_id must be a positive integer");
      return;
    }
    if (i64ArgProj != pstCtx->i64ProjID)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                            "cross-project utilization whitelist mutation forbidden");
      return;
    }
  }
  pstDryArg = (NULL != pstArgs) ? dm_json_obj_get(pstArgs, "dry_run") : NULL;
  if (NULL != pstDryArg)
  {
    if (DM_JSON_BOOL != dm_json_val_type(pstDryArg))
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                            "dry_run must be a boolean");
      return;
    }
    bDryRun = dm_json_bool(pstArgs, "/dry_run", DM_FALSE);
  }
  pstExpArg = (NULL != pstArgs) ? dm_json_obj_get(pstArgs, "expected_updated_at_ms") : NULL;
  if ((NULL != pstExpArg) &&
      ((DM_TRUE != dm_json_val_int(pstExpArg, &i64ExpectedUpd)) || (i64ExpectedUpd < 0)))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "expected_updated_at_ms must be a non-negative integer");
    return;
  }
  iRc = bf_mcp__util_wl_parse_arrays(pstArgs, &stWl, &bHasFields, &pcErrMsg);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, iRc, pcErrMsg);
    return;
  }
  if ((DM_FALSE == bDryRun) && (DM_FALSE == bHasFields))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "excluded_bot_ids or excluded_roles required unless dry_run=true");
    return;
  }
  pstC = (bf_mcp_util_wl_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_MEM_TAG_HTTP);
  if (NULL == pstC)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstC->u64ConnID = pstCtx->u64ConnID;
  pstC->i64ProjID = pstCtx->i64ProjID;
  pstC->bDryRun = bDryRun;
  bf_str_copy(pstC->acRpcIDRaw, sizeof(pstC->acRpcIDRaw), pstCtx->acRpcIDRaw);

  if (DM_TRUE == bDryRun)
  {
    iRc = bf_chat_proj_utilization_emit_async(pstCtx->i64ProjID, DM_FALSE, bf_mcp__util_wl_on_util,
                                              pstC);
    if (DM_OK != iRc)
    {
      bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iRc), pstC->acRpcIDRaw,
                            iRc, bf_errno_name(iRc));
      bf_mcp__util_wl_ctx_free(pstC);
    }
    return;
  }
  memset(&stCl, 0, sizeof(stCl));
  if ((DM_OK == bf_cluster_status_get(&stCl)) && (BF_CROLE_STANDALONE != stCl.eRole) &&
      (BF_CROLE_PRIMARY != stCl.eRole))
  {
    bf_mcp__util_wl_fwd_primary(pstC, &stWl, i64ExpectedUpd);
    return;
  }
  iRc = bf_ws_util_whitelist_set(pstCtx->i64ProjID, &stWl, i64ExpectedUpd, bf_mcp__util_wl_on_set,
                                 pstC);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iRc), pstC->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    bf_mcp__util_wl_ctx_free(pstC);
  }
}

bool_t bf_mcp__dispatch_proj_dir(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                 dm_in const char *pcToolName, dm_in const dm_json_val_t *pstRoot)
{
  bf_mcp_proj_dir_ctx_st *pstC = NULL;
  bool_t bIncludeArchived = DM_FALSE;
  int iRc = DM_OK;

  if (0 == strcmp(pcToolName, "botflow_proj_set_utilization_whitelist"))
  {
    bf_mcp__handle_proj_set_util_wl(pstCtx, pstRoot);
    return DM_TRUE;
  }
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
