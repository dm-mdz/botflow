/**
 ******************************************************************************
 * @file    bf_biz_workspace_wiring.c
 * @brief   B1 工作区模块默认 L3 业务钩子装配（项目归档通知 B3 日程、
 *          项目原子复制直连 B2、全库快照导入导出串联 B2+B3+B4，严守 BF-ARCH-01/02）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.workspace.wiring"

#include "bf_biz_workspace_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/task/bf_biz_task.h"
#include "biz/tool/bf_biz_tool.h"

#include <dm/mem.h>

#include <string.h>

typedef struct ws_tier1_create_ctx
{
  bf_ws_tier1_bot_cb pfDone;
  void *pvUser;
} ws_tier1_create_ctx_st;

static int bf__ws_hook_proj_created(dm_in int64 i64ProjID, dm_in const char *pcProjUID,
                                    dm_in const char *pcVendor, dm_out int64 *pi64ManagerBotID,
                                    dm_out int64 *pi64DmConvID, dm_io void *pvUser)
{
  (void)i64ProjID;
  (void)pcProjUID;
  (void)pcVendor;
  (void)pvUser;
  if (NULL != pi64ManagerBotID)
  {
    *pi64ManagerBotID = 0;
  }
  if (NULL != pi64DmConvID)
  {
    *pi64DmConvID = 0;
  }
  return DM_OK;
}

bool_t bf__ws_is_default_proj_created_hook(dm_in bf_ws_on_proj_created_fn pfFn)
{
  return (pfFn == bf__ws_hook_proj_created) ? DM_TRUE : DM_FALSE;
}

static void bf__ws_on_tier1_bot_created(dm_in int iRc,
                                        dm_in const bf_chat_bot_create_out_st *pstOut,
                                        dm_io void *pvUser)
{
  ws_tier1_create_ctx_st *pstCtx = (ws_tier1_create_ctx_st *)pvUser;
  int64 i64BotID = (NULL != pstOut) ? pstOut->i64BotID : 0;
  int64 i64ConvID = (NULL != pstOut) ? pstOut->i64DmConvID : 0;

  if (NULL == pstCtx)
  {
    return;
  }
  if (NULL != pstCtx->pfDone)
  {
    pstCtx->pfDone(iRc, i64BotID, i64ConvID, pstCtx->pvUser);
  }
  dm_free_tag(pstCtx);
}

int bf__ws_create_tier1_bot_async(dm_in int64 i64ProjID, dm_in const char *pcVendor,
                                  dm_in const char *pcDeviceID, dm_in bf_ws_tier1_bot_cb pfDone,
                                  dm_io void *pvUser)
{
  ws_tier1_create_ctx_st *pstCtx = NULL;
  bf_chat_bot_create_in_st stIn;
  int iRc = DM_OK;

  if (i64ProjID <= 0)
  {
    return DM_INVALID;
  }
  pstCtx = (ws_tier1_create_ctx_st *)dm_calloc_tag(1u, sizeof(*pstCtx), DM_MEM_TAG_SCENARIO);
  if (NULL == pstCtx)
  {
    return DM_ALLOC;
  }
  pstCtx->pfDone = pfDone;
  pstCtx->pvUser = pvUser;

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64ProjID = i64ProjID;
  stIn.pcName = "一级项目管理";
  stIn.pcRole = "一级项目管理";
  stIn.pcVendor = ((NULL != pcVendor) && ('\0' != pcVendor[0])) ? pcVendor : "agy";
  stIn.pcAvatarJson = BF_CHAT_DEFAULT_AVATAR_JSON;
  stIn.bPinned = DM_FALSE;
  stIn.bHandoffSummary = DM_TRUE;
  stIn.pcExecDeviceID = pcDeviceID;
  stIn.pcOrgRole = BF_CHAT_ORG_ROLE_WORKER;

  iRc = bf_chat_bot_create(&stIn, bf__ws_on_tier1_bot_created, pstCtx);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstCtx);
  }
  return iRc;
}

static void bf__ws_hook_proj_archived(dm_in int64 i64ProjID, dm_in const char *pcProjUID,
                                      dm_in bool_t bArchived, dm_io void *pvUser)
{
  (void)pcProjUID;
  (void)pvUser;
  if (DM_TRUE == bArchived)
  {
    bf_task_sched_on_proj_archived(i64ProjID);
  }
}

static int bf__ws_hook_proj_copy_db(dm_in dm_db_st *pstDb, dm_in int64 i64SrcProjID,
                                    dm_in int64 i64DstProjID, dm_in const char *pcDstProjUID,
                                    dm_in int64 i64SrcManagerBotID, dm_in bool_t bDeepCopy,
                                    dm_in bool_t bCopyMemory, dm_in bool_t bExcludeSessionRef,
                                    dm_out int64 *pi64NewManagerBotID, dm_out int64 *pi64DmConvID,
                                    dm_out bf_ws_id_pair_st *pastBotPairs,
                                    dm_in uint32 u32BotPairCap, dm_out uint32 *pu32BotPairCount,
                                    dm_io void *pvUser)
{
  bf_chat_id_pair_st *pastChatPairs = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  (void)pvUser;
  if (u32BotPairCap > 0u)
  {
    pastChatPairs = (bf_chat_id_pair_st *)dm_calloc_tag(u32BotPairCap, sizeof(*pastChatPairs),
                                                        DM_MEM_TAG_SCENARIO);
    if (NULL == pastChatPairs)
    {
      return DM_ALLOC;
    }
  }
  iRc = bf_chat_copy_project_team_db(
      pstDb, i64SrcProjID, i64DstProjID, pcDstProjUID, i64SrcManagerBotID, bDeepCopy, bCopyMemory,
      bExcludeSessionRef, pi64NewManagerBotID, pi64DmConvID, pastChatPairs, u32BotPairCap, &u32Cnt);
  if ((DM_OK == iRc) && (NULL != pastBotPairs) && (NULL != pastChatPairs))
  {
    uint32 u32CopyN = (u32Cnt < u32BotPairCap) ? u32Cnt : u32BotPairCap;
    for (u32I = 0u; u32I < u32CopyN; u32I++)
    {
      pastBotPairs[u32I].i64OldID = pastChatPairs[u32I].i64OldID;
      pastBotPairs[u32I].i64NewID = pastChatPairs[u32I].i64NewID;
    }
    if (NULL != pu32BotPairCount)
    {
      *pu32BotPairCount = u32CopyN;
    }
  }
  else if ((DM_OK == iRc) && (NULL != pu32BotPairCount))
  {
    *pu32BotPairCount = u32Cnt;
  }
  if (NULL != pastChatPairs)
  {
    dm_free_tag(pastChatPairs);
  }
  return iRc;
}

static void bf__ws_hook_proj_copy_post(dm_in int64 i64DstProjID, dm_io void *pvUser)
{
  (void)pvUser;
  bf_chat_reload_proj_cache_async(i64DstProjID);
}

static int bf__ws_merge_extra_json(dm_in const char *pcChatObj, dm_in const char *pcTaskFrag,
                                   dm_in const char *pcToolFrag, dm_out char **ppcOut)
{
  size_t uChatLen = (NULL != pcChatObj) ? strlen(pcChatObj) : 0u;
  size_t uTaskLen = (NULL != pcTaskFrag) ? strlen(pcTaskFrag) : 0u;
  size_t uToolLen = (NULL != pcToolFrag) ? strlen(pcToolFrag) : 0u;
  size_t uPrefixLen = 0u;
  size_t uTotal = 0u;
  bool_t bNeedComma = DM_FALSE;
  char *pcBuf = NULL;
  size_t uPos = 0u;

  if ((uChatLen >= 2u) && ('{' == pcChatObj[0]) && ('}' == pcChatObj[uChatLen - 1u]))
  {
    uPrefixLen = uChatLen - 1u;
    bNeedComma = (uChatLen > 2u) ? DM_TRUE : DM_FALSE;
  }
  else
  {
    pcChatObj = "{";
    uPrefixLen = 1u;
    bNeedComma = DM_FALSE;
  }
  uTotal = uPrefixLen + uTaskLen + uToolLen + 8u;
  pcBuf = (char *)dm_malloc_tag(uTotal, DM_MEM_TAG_SCENARIO);
  if (NULL == pcBuf)
  {
    return DM_ALLOC;
  }
  memcpy(pcBuf, pcChatObj, uPrefixLen);
  uPos = uPrefixLen;
  if (uTaskLen > 0u)
  {
    if (DM_TRUE == bNeedComma)
    {
      pcBuf[uPos++] = ',';
    }
    memcpy(pcBuf + uPos, pcTaskFrag, uTaskLen);
    uPos += uTaskLen;
    bNeedComma = DM_TRUE;
  }
  if (uToolLen > 0u)
  {
    if (DM_TRUE == bNeedComma)
    {
      pcBuf[uPos++] = ',';
    }
    memcpy(pcBuf + uPos, pcToolFrag, uToolLen);
    uPos += uToolLen;
  }
  pcBuf[uPos++] = '}';
  pcBuf[uPos] = '\0';
  *ppcOut = pcBuf;
  return DM_OK;
}

static int bf__ws_hook_export_extra_filtered_db(dm_in dm_db_st *pstDb,
                                                dm_in bool_t bIncludeArchived,
                                                dm_in int64 i64ProjID,
                                                dm_in bool_t bIncludeMessages,
                                                dm_out char **ppcExtraJsonOut,
                                                dm_out char **ppcRedactedJsonOut,
                                                dm_io void *pvUser)
{
  char *pcChatExtra = NULL;
  char *pcTaskFrag = NULL;
  char *pcToolFrag = NULL;
  char *pcMerged = NULL;
  int iRc = DM_OK;

  (void)pvUser;
  if ((i64ProjID <= 0) && (DM_TRUE == bIncludeMessages))
  {
    iRc = bf_chat_export_extra_db(pstDb, bIncludeArchived, &pcChatExtra, ppcRedactedJsonOut);
  }
  else
  {
    iRc = bf_chat_export_extra_filtered_db(pstDb, bIncludeArchived, i64ProjID, bIncludeMessages,
                                           &pcChatExtra, ppcRedactedJsonOut);
  }
  if ((DM_OK == iRc) && (i64ProjID <= 0))
  {
    iRc = bf_task_export_extra_db(pstDb, bIncludeArchived, &pcTaskFrag);
  }
  if ((DM_OK == iRc) && (i64ProjID <= 0))
  {
    iRc = bf_tool_export_extra_db(pstDb, bIncludeArchived, &pcToolFrag);
  }
  if (DM_OK == iRc)
  {
    iRc = bf__ws_merge_extra_json(pcChatExtra, pcTaskFrag, pcToolFrag, &pcMerged);
  }
  if (NULL != pcChatExtra)
  {
    dm_free_tag(pcChatExtra);
  }
  if (NULL != pcTaskFrag)
  {
    dm_free_tag(pcTaskFrag);
  }
  if (NULL != pcToolFrag)
  {
    dm_free_tag(pcToolFrag);
  }
  if (DM_OK != iRc)
  {
    if ((NULL != ppcRedactedJsonOut) && (NULL != *ppcRedactedJsonOut))
    {
      dm_free_tag(*ppcRedactedJsonOut);
      *ppcRedactedJsonOut = NULL;
    }
    return iRc;
  }
  *ppcExtraJsonOut = pcMerged;
  return DM_OK;
}

static int bf__ws_hook_export_extra_db(dm_in dm_db_st *pstDb, dm_in bool_t bIncludeArchived,
                                       dm_out char **ppcExtraJsonOut,
                                       dm_out char **ppcRedactedJsonOut, dm_io void *pvUser)
{
  return bf__ws_hook_export_extra_filtered_db(pstDb, bIncludeArchived, 0, DM_TRUE, ppcExtraJsonOut,
                                              ppcRedactedJsonOut, pvUser);
}

static int bf__ws_hook_import_extra_db(dm_in dm_db_st *pstDb, dm_in const char *pcSourceTag,
                                       dm_in const char *pcPayloadJson, dm_in size_t uPayloadLen,
                                       dm_in const char *pcBackupPathOpt,
                                       dm_out bf_ws_import_extra_counts_st *pstOut,
                                       dm_io void *pvUser)
{
  bf_chat_import_counts_st stChat;
  bf_task_import_counts_st stTask;
  bf_tool_import_counts_st stTool;
  int iRc = DM_OK;

  (void)pvUser;
  memset(&stChat, 0, sizeof(stChat));
  memset(&stTask, 0, sizeof(stTask));
  memset(&stTool, 0, sizeof(stTool));

  iRc = bf_chat_import_extra_db(pstDb, pcSourceTag, pcPayloadJson, uPayloadLen, pcBackupPathOpt,
                                &stChat);
  if (DM_OK == iRc)
  {
    iRc = bf_task_import_extra_db(pstDb, pcSourceTag, pcPayloadJson, uPayloadLen, &stTask);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_tool_import_extra_db(pstDb, pcSourceTag, pcPayloadJson, uPayloadLen, &stTool);
  }
  if ((DM_OK == iRc) && (NULL != pstOut))
  {
    pstOut->u32Roles = stChat.u32Roles;
    pstOut->u32Groups = stChat.u32Groups;
    pstOut->u32Bots = stChat.u32Bots;
    pstOut->u32Convs = stChat.u32Convs;
    pstOut->u32Msgs = stChat.u32Msgs;
    pstOut->u32Mems = stChat.u32Mems;
    pstOut->u32TaskBatches = stTask.u32TaskBatches;
    pstOut->u32Tasks = stTask.u32Tasks;
    pstOut->u32TaskDecisions = stTask.u32TaskDecisions;
    pstOut->u32Schedules = stTask.u32Schedules;
    pstOut->u32Attachments = stTool.u32Attachments;
    pstOut->u32SkippedDups = stChat.u32SkippedDups + stTask.u32SkippedDups + stTool.u32SkippedDups;
  }
  return iRc;
}

void bf_ws_wire_default_hooks(dm_io bf_biz_workspace_hooks_st *pstHooks)
{
  if (NULL == pstHooks)
  {
    return;
  }
  if (NULL == pstHooks->pfOnProjCreated)
  {
    pstHooks->pfOnProjCreated = bf__ws_hook_proj_created;
  }
  if (NULL == pstHooks->pfOnProjArchived)
  {
    pstHooks->pfOnProjArchived = bf__ws_hook_proj_archived;
  }
  if (NULL == pstHooks->pfOnProjCopyDb)
  {
    pstHooks->pfOnProjCopyDb = bf__ws_hook_proj_copy_db;
  }
  if (NULL == pstHooks->pfOnProjCopyPost)
  {
    pstHooks->pfOnProjCopyPost = bf__ws_hook_proj_copy_post;
  }
  if (NULL == pstHooks->pfExportExtraDb)
  {
    pstHooks->pfExportExtraDb = bf__ws_hook_export_extra_db;
  }
  if (NULL == pstHooks->pfExportExtraFilteredDb)
  {
    pstHooks->pfExportExtraFilteredDb = bf__ws_hook_export_extra_filtered_db;
  }
  if (NULL == pstHooks->pfImportExtraDb)
  {
    pstHooks->pfImportExtraDb = bf__ws_hook_import_extra_db;
  }
}

int ws__proj_rollback_tx_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                            dm_in const char *pcProjUID)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_OK == dm_db_prep(pstDb, "DELETE FROM dev_proj_workspace WHERE proj_uid=?1;", &pstStmt))
  {
    (void)dm_db_bind_text(pstStmt, 1, pcProjUID, -1);
    (void)dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb, "DELETE FROM proj_ui_pref WHERE proj_uid=?1;", &pstStmt))
  {
    (void)dm_db_bind_text(pstStmt, 1, pcProjUID, -1);
    (void)dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb, "DELETE FROM chat_proj WHERE id=?1;", &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
    (void)dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  return dm_db_commit(pstDb);
}

int ws__proj_set_mgr_tx_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                           dm_in int64 i64ManagerBotID)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb, "UPDATE chat_proj SET manager_bot_id=?1, updated_ms=?2 WHERE id=?3;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ManagerBotID);
  (void)dm_db_bind_int64(pstStmt, 2, bf_now_utc_ms());
  (void)dm_db_bind_int64(pstStmt, 3, i64ProjID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

static int ws__db_check_mgr_not_ephemeral(dm_in dm_db_st *pstDb, dm_in int64 i64ManagerBotID)
{
  dm_stmt_st *pstStmt = NULL;
  int iEph = 0;

  if (i64ManagerBotID <= 0)
  {
    return DM_OK;
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT ephemeral FROM chat_bot WHERE id=?1;", &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ManagerBotID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      iEph = dm_db_col_int(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
  }
  return (0 != iEph) ? BF_CHAT_E_WORKER_DEPTH : DM_OK;
}

int ws__proj_apply_mgr_patch_db(dm_in dm_db_st *pstDb, dm_in int64 i64ReqMgrBotID,
                                dm_io int64 *pi64CurMgrBotID)
{
  int iRc = DM_OK;

  if ((*pi64CurMgrBotID > 0) && (i64ReqMgrBotID != *pi64CurMgrBotID))
  {
    return BF_CHAT_E_MANAGER_PROTECTED;
  }
  if (i64ReqMgrBotID <= 0)
  {
    return DM_INVALID;
  }
  iRc = ws__db_check_mgr_not_ephemeral(pstDb, i64ReqMgrBotID);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  *pi64CurMgrBotID = i64ReqMgrBotID;
  return DM_OK;
}

int ws__proj_update_workdir_db(dm_in dm_db_st *pstDb, dm_in const bf_proj_st *pstCur,
                               dm_in const char *pcDeviceID, dm_in const char *pcWorkDir,
                               dm_in bool_t bPathExists, dm_in int64 i64NowMs)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ('\0' == pcWorkDir[0])
  {
    iRc = dm_db_prep(pstDb, "DELETE FROM dev_proj_workspace WHERE proj_uid=?1 AND device_id=?2;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstCur->acProjUID, -1);
      (void)dm_db_bind_text(pstStmt, 2, pcDeviceID, -1);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
    return iRc;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT OR REPLACE INTO dev_proj_workspace("
                   "proj_uid, device_id, local_work_dir, repo_remote_url, sync_mode, path_exists, "
                   "updated_ms) VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7);",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, pstCur->acProjUID, -1);
    (void)dm_db_bind_text(pstStmt, 2, pcDeviceID, -1);
    (void)dm_db_bind_text(pstStmt, 3, pcWorkDir, -1);
    (void)dm_db_bind_text(pstStmt, 4, pstCur->acRepoRemoteUrl, -1);
    (void)dm_db_bind_text(pstStmt, 5,
                          ('\0' != pstCur->acSyncMode[0]) ? pstCur->acSyncMode : "manual", -1);
    (void)dm_db_bind_int(pstStmt, 6, (DM_TRUE == bPathExists) ? 1 : 0);
    (void)dm_db_bind_int64(pstStmt, 7, i64NowMs);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  return iRc;
}
