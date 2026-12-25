/**
 ******************************************************************************
 * @file    bf_biz_task_pause.c
 * @brief   B3 暂停态内存镜像与 task_pause SQLite 持久化实现（bot/task/stage/project 四维）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.task"

#include "bf_biz_task_priv.h"

#include "../../svc/push/bf_svc_push.h"
#include "../../svc/sync/bf_svc_sync.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ======================== 暂停态内存镜像与同步查询 ======================== */

static bool_t task__pause_table_exists_db(dm_in dm_db_st *pstDb, dm_in const char *pcTable)
{
  dm_stmt_st *pstS = NULL;
  bool_t bExists = DM_FALSE;

  if ((NULL == pstDb) || (NULL == pcTable) || ('\0' == pcTable[0]))
  {
    return DM_FALSE;
  }
  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1;", &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcTable, -1);
    bExists = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
  }
  return bExists;
}

static int64 task__pause_parse_i64(dm_in const char *pcStr)
{
  char *pcEnd = NULL;
  long long llV = 0;

  if ((NULL == pcStr) || ('\0' == pcStr[0]))
  {
    return 0;
  }
  llV = strtoll(pcStr, &pcEnd, 10);
  if ((pcEnd == pcStr) || ('\0' != *pcEnd) || (llV <= 0))
  {
    return 0;
  }
  return (int64)llV;
}

void task__pause_cache_upsert_uid(dm_in const char *pcScopeType, dm_in const char *pcScopeID,
                                  dm_in const char *pcScopeUID, dm_in const char *pcProjUID,
                                  dm_in int64 i64ProjID, dm_in int64 i64LocalTargetID,
                                  dm_in const char *pcReason, dm_in int64 i64PausedMs)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;
  const char *pcUid = (NULL != pcScopeUID) ? pcScopeUID : "";
  const char *pcPUid = (NULL != pcProjUID) ? pcProjUID : "";

  if ((NULL == pcScopeType) || (NULL == pcScopeID))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_TASK__PAUSE_CACHE_MAX; u32I++)
  {
    bf__task_pause_ent_st *pstE = &g_stTaskMgr.astPauses[u32I];
    if (DM_TRUE == pstE->bUsed)
    {
      bool_t bMatch = ((0 == strcmp(pstE->acScopeType, pcScopeType)) &&
                       ((0 == strcmp(pstE->acScopeID, pcScopeID)) ||
                        (('\0' != pcUid[0]) && ('\0' != pstE->acScopeUID[0]) &&
                         (0 == strcmp(pstE->acScopeUID, pcUid)))))
                          ? DM_TRUE
                          : DM_FALSE;
      if (DM_TRUE == bMatch)
      {
        if ('\0' != pcScopeID[0])
        {
          task__copy_str(pstE->acScopeID, sizeof(pstE->acScopeID), pcScopeID);
        }
        if ('\0' != pcUid[0])
        {
          task__copy_str(pstE->acScopeUID, sizeof(pstE->acScopeUID), pcUid);
        }
        if ('\0' != pcPUid[0])
        {
          task__copy_str(pstE->acProjUID, sizeof(pstE->acProjUID), pcPUid);
        }
        pstE->i64ProjID = i64ProjID;
        if (i64LocalTargetID > 0)
        {
          pstE->i64LocalTargetID = i64LocalTargetID;
        }
        task__copy_str(pstE->acReason, sizeof(pstE->acReason), pcReason);
        pstE->i64PausedMs = i64PausedMs;
        return;
      }
    }
    else if (i32Free < 0)
    {
      i32Free = (int32)u32I;
    }
  }
  if (i32Free >= 0)
  {
    bf__task_pause_ent_st *pstE = &g_stTaskMgr.astPauses[i32Free];
    memset(pstE, 0, sizeof(*pstE));
    pstE->bUsed = DM_TRUE;
    task__copy_str(pstE->acScopeType, sizeof(pstE->acScopeType), pcScopeType);
    task__copy_str(pstE->acScopeID, sizeof(pstE->acScopeID), pcScopeID);
    task__copy_str(pstE->acScopeUID, sizeof(pstE->acScopeUID), pcUid);
    task__copy_str(pstE->acProjUID, sizeof(pstE->acProjUID), pcPUid);
    pstE->i64ProjID = i64ProjID;
    pstE->i64LocalTargetID = i64LocalTargetID;
    task__copy_str(pstE->acReason, sizeof(pstE->acReason), pcReason);
    pstE->i64PausedMs = i64PausedMs;
  }
}

void task__pause_cache_upsert(dm_in const char *pcScopeType, dm_in const char *pcScopeID,
                              dm_in int64 i64ProjID, dm_in const char *pcReason,
                              dm_in int64 i64PausedMs)
{
  int64 i64Local = task__pause_parse_i64(pcScopeID);
  task__pause_cache_upsert_uid(pcScopeType, pcScopeID, "", "", i64ProjID, i64Local, pcReason,
                               i64PausedMs);
}

void task__pause_cache_remove_uid(dm_in const char *pcScopeType, dm_in const char *pcScopeID,
                                  dm_in const char *pcScopeUID)
{
  uint32 u32I = 0u;
  const char *pcId = (NULL != pcScopeID) ? pcScopeID : "";
  const char *pcUid = (NULL != pcScopeUID) ? pcScopeUID : "";

  if ((NULL == pcScopeType) || (('\0' == pcId[0]) && ('\0' == pcUid[0])))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_TASK__PAUSE_CACHE_MAX; u32I++)
  {
    bf__task_pause_ent_st *pstE = &g_stTaskMgr.astPauses[u32I];
    if ((DM_TRUE == pstE->bUsed) && (0 == strcmp(pstE->acScopeType, pcScopeType)) &&
        ((('\0' != pcId[0]) && (0 == strcmp(pstE->acScopeID, pcId))) ||
         (('\0' != pcUid[0]) && ('\0' != pstE->acScopeUID[0]) &&
          (0 == strcmp(pstE->acScopeUID, pcUid)))))
    {
      memset(pstE, 0, sizeof(*pstE));
    }
  }
}

void task__pause_preload_uid_init(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstStmt = NULL;
  bool_t bHasProj = task__pause_table_exists_db(pstDb, "chat_proj");
  const char *pcSql =
      (DM_TRUE == bHasProj)
          ? "SELECT t.scope_type, t.scope_id, t.scope_uid, t.proj_id, t.reason, t.paused_ms, "
            "COALESCE(p.proj_uid, '') FROM task_pause t LEFT JOIN chat_proj p ON p.id=t.proj_id;"
          : "SELECT scope_type, scope_id, scope_uid, proj_id, reason, paused_ms, '' "
            "FROM task_pause;";

  if ((NULL == pstDb) || (DM_OK != dm_db_prep(pstDb, pcSql, &pstStmt)))
  {
    return;
  }
  while (DM_DB_ROW == dm_db_step(pstStmt))
  {
    const char *pcType = dm_db_col_text(pstStmt, 0);
    const char *pcSid = dm_db_col_text(pstStmt, 1);
    const char *pcSuid = dm_db_col_text(pstStmt, 2);
    int64 i64Proj = dm_db_col_int64(pstStmt, 3);
    const char *pcReason = dm_db_col_text(pstStmt, 4);
    int64 i64Paused = dm_db_col_int64(pstStmt, 5);
    const char *pcProjUid = dm_db_col_text(pstStmt, 6);
    int64 i64Local = (0 == strcmp((NULL != pcType) ? pcType : "", "project"))
                         ? i64Proj
                         : task__pause_parse_i64(pcSid);
    task__pause_cache_upsert_uid(pcType, pcSid, pcSuid, pcProjUid, i64Proj, i64Local, pcReason,
                                 i64Paused);
  }
  dm_db_finalize(pstStmt);
}

static bool_t task__pause_cache_find(dm_in const char *pcScopeType, dm_in const char *pcScopeID,
                                     dm_out char *pcReason, dm_in size_t uCap)
{
  uint32 u32I = 0u;

  if ((NULL != pcReason) && (uCap > 0u))
  {
    pcReason[0] = '\0';
  }
  if ((NULL == pcScopeType) || (NULL == pcScopeID))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_TASK__PAUSE_CACHE_MAX; u32I++)
  {
    const bf__task_pause_ent_st *pstE = &g_stTaskMgr.astPauses[u32I];
    if ((DM_TRUE == pstE->bUsed) && (0 == strcmp(pstE->acScopeType, pcScopeType)) &&
        (0 == strcmp(pstE->acScopeID, pcScopeID)))
    {
      if ((NULL != pcReason) && (uCap > 0u))
      {
        task__copy_str(pcReason, uCap, pstE->acReason);
      }
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bool_t bf_task_is_bot_paused(dm_in int64 i64BotID, dm_out char *pcReason, dm_in size_t uCap)
{
  char acKey[32];

  if (i64BotID <= 0)
  {
    return DM_FALSE;
  }
  (void)snprintf(acKey, sizeof(acKey), "%lld", (long long)i64BotID);
  return task__pause_cache_find("bot", acKey, pcReason, uCap);
}

bool_t bf_task_is_task_paused(dm_in int64 i64TaskID, dm_out char *pcReason, dm_in size_t uCap)
{
  char acKey[32];

  if (i64TaskID <= 0)
  {
    return DM_FALSE;
  }
  (void)snprintf(acKey, sizeof(acKey), "%lld", (long long)i64TaskID);
  return task__pause_cache_find("task", acKey, pcReason, uCap);
}

bool_t bf_task_is_stage_paused(dm_in int64 i64ProjID, dm_in const char *pcStage,
                               dm_out char *pcReason, dm_in size_t uCap)
{
  char acKey[160];

  if ((i64ProjID <= 0) || (NULL == pcStage) || ('\0' == pcStage[0]))
  {
    return DM_FALSE;
  }
  (void)snprintf(acKey, sizeof(acKey), "%lld:%s", (long long)i64ProjID, pcStage);
  return task__pause_cache_find("stage", acKey, pcReason, uCap);
}

bool_t bf_task_is_proj_paused(dm_in int64 i64ProjID, dm_out char *pcReason, dm_in size_t uCap)
{
  uint32 u32I = 0u;

  if ((NULL != pcReason) && (uCap > 0u))
  {
    pcReason[0] = '\0';
  }
  if (i64ProjID <= 0)
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_TASK__PAUSE_CACHE_MAX; u32I++)
  {
    const bf__task_pause_ent_st *pstE = &g_stTaskMgr.astPauses[u32I];
    if ((DM_TRUE == pstE->bUsed) && (0 == strcmp(pstE->acScopeType, "project")) &&
        (pstE->i64ProjID == i64ProjID))
    {
      if ((NULL != pcReason) && (uCap > 0u))
      {
        task__copy_str(pcReason, uCap, pstE->acReason);
      }
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void task__pause_cache_remove_proj(dm_in int64 i64ProjID)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_TASK__PAUSE_CACHE_MAX; u32I++)
  {
    bf__task_pause_ent_st *pstE = &g_stTaskMgr.astPauses[u32I];
    if ((DM_TRUE == pstE->bUsed) && (0 == strcmp(pstE->acScopeType, "project")) &&
        (pstE->i64ProjID == i64ProjID))
    {
      memset(pstE, 0, sizeof(*pstE));
    }
  }
}

static void task__emit_pause_event(dm_in int64 i64ProjID, dm_in const char *pcProjUID,
                                   dm_in const char *pcScopeType, dm_in const char *pcScopeID,
                                   dm_in const char *pcScopeUID, dm_in bool_t bPaused)
{
  dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
  char *pcJson = NULL;
  size_t uLen = 0u;

  if (NULL != pstDoc)
  {
    dm_json_mut_val_t *pstRoot = dm_json_mut_obj(pstDoc);
    if (NULL != pstRoot)
    {
      dm_json_mut_set_root(pstDoc, pstRoot);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "event", "pause_changed");
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "kind", "pause_changed");
      (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "id", 0);
      (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "proj_id", i64ProjID);
      if ((NULL != pcProjUID) && ('\0' != pcProjUID[0]))
      {
        (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "proj_uid", pcProjUID);
      }
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "scope_type",
                                    (NULL != pcScopeType) ? pcScopeType : "");
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "scope_id",
                                    (NULL != pcScopeID) ? pcScopeID : "");
      if ((NULL != pcScopeUID) && ('\0' != pcScopeUID[0]))
      {
        (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "scope_uid", pcScopeUID);
      }
      (void)dm_json_mut_obj_add_bool(pstDoc, pstRoot, "paused", bPaused);
      pcJson = dm_json_write(pstDoc, &uLen);
    }
    dm_json_mut_free(pstDoc);
  }
  if ((NULL != pcJson) && (uLen > 0u))
  {
    (void)push_emit(BF_TASK__TOPIC_TASK, "pause_changed", pcJson, (uint32)uLen);
    dm_json_free(pcJson);
  }
  else if (NULL != pcJson)
  {
    dm_json_free(pcJson);
  }
}

/* ======================== 暂停态持久化 task_pause ======================== */

static bool_t task__pause_scope_valid(dm_in const char *pcScopeType)
{
  if (NULL == pcScopeType)
  {
    return DM_FALSE;
  }
  return ((0 == strcmp(pcScopeType, "bot")) || (0 == strcmp(pcScopeType, "task")) ||
          (0 == strcmp(pcScopeType, "stage")) || (0 == strcmp(pcScopeType, "project")))
             ? DM_TRUE
             : DM_FALSE;
}

typedef struct task_pause_job
{
  bool_t bIsPause;
  char acScopeType[16];
  char acScopeID[128];
  char acScopeUID[128];
  char acProjUID[64];
  int64 i64ProjID;
  int64 i64LocalTargetID;
  char *pcReason;
  int64 i64NowMs;
  bool_t bCancelActiveTurn;
  bf_task_pause_res_st stRes;
  bf_task_pause_cb pfPauseDone;
  bf_task_op_cb pfResumeDone;
  void *pvUser;
} task_pause_job_st;

static void task__pause_job_free(dm_io task_pause_job_st *pstJ)
{
  if (NULL == pstJ)
  {
    return;
  }
  if (NULL != pstJ->pcReason)
  {
    dm_free_tag(pstJ->pcReason);
    pstJ->pcReason = NULL;
  }
  dm_free_tag(pstJ);
}

static void task__pause_resolve_uids_db(dm_in dm_db_st *pstDb, dm_io task_pause_job_st *pstJ)
{
  dm_stmt_st *pstS = NULL;

  if ((pstJ->i64ProjID > 0) && (DM_TRUE == task__pause_table_exists_db(pstDb, "chat_proj")) &&
      (DM_OK == dm_db_prep(pstDb, "SELECT proj_uid FROM chat_proj WHERE id=?1;", &pstS)))
  {
    (void)dm_db_bind_int64(pstS, 1, pstJ->i64ProjID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      task__copy_str(pstJ->acProjUID, sizeof(pstJ->acProjUID), dm_db_col_text(pstS, 0));
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }

  if (0 == strcmp(pstJ->acScopeType, "project"))
  {
    pstJ->i64LocalTargetID = pstJ->i64ProjID;
    if ('\0' != pstJ->acProjUID[0])
    {
      task__copy_str(pstJ->acScopeID, sizeof(pstJ->acScopeID), pstJ->acProjUID);
      task__copy_str(pstJ->acScopeUID, sizeof(pstJ->acScopeUID), pstJ->acProjUID);
    }
    else
    {
      task__copy_str(pstJ->acScopeUID, sizeof(pstJ->acScopeUID), pstJ->acScopeID);
    }
    return;
  }

  if (0 == strcmp(pstJ->acScopeType, "bot"))
  {
    int64 i64Bot = task__pause_parse_i64(pstJ->acScopeID);
    if (DM_TRUE == task__pause_table_exists_db(pstDb, "chat_bot"))
    {
      if ((i64Bot > 0) &&
          (DM_OK == dm_db_prep(pstDb, "SELECT bot_uid FROM chat_bot WHERE id=?1;", &pstS)))
      {
        (void)dm_db_bind_int64(pstS, 1, i64Bot);
        if (DM_DB_ROW == dm_db_step(pstS))
        {
          task__copy_str(pstJ->acScopeUID, sizeof(pstJ->acScopeUID), dm_db_col_text(pstS, 0));
        }
        dm_db_finalize(pstS);
        pstS = NULL;
        pstJ->i64LocalTargetID = i64Bot;
      }
      else if ((i64Bot <= 0) &&
               (DM_OK == dm_db_prep(pstDb, "SELECT id FROM chat_bot WHERE bot_uid=?1;", &pstS)))
      {
        (void)dm_db_bind_text(pstS, 1, pstJ->acScopeID, -1);
        if (DM_DB_ROW == dm_db_step(pstS))
        {
          pstJ->i64LocalTargetID = dm_db_col_int64(pstS, 0);
          task__copy_str(pstJ->acScopeUID, sizeof(pstJ->acScopeUID), pstJ->acScopeID);
          (void)snprintf(pstJ->acScopeID, sizeof(pstJ->acScopeID), "%lld",
                         (long long)pstJ->i64LocalTargetID);
        }
        dm_db_finalize(pstS);
        pstS = NULL;
      }
    }
    else
    {
      pstJ->i64LocalTargetID = i64Bot;
    }
    return;
  }

  if (0 == strcmp(pstJ->acScopeType, "task"))
  {
    int64 i64Task = task__pause_parse_i64(pstJ->acScopeID);
    if (DM_TRUE == task__pause_table_exists_db(pstDb, "task_item"))
    {
      if ((i64Task > 0) &&
          (DM_OK == dm_db_prep(pstDb, "SELECT task_uid FROM task_item WHERE id=?1;", &pstS)))
      {
        (void)dm_db_bind_int64(pstS, 1, i64Task);
        if (DM_DB_ROW == dm_db_step(pstS))
        {
          task__copy_str(pstJ->acScopeUID, sizeof(pstJ->acScopeUID), dm_db_col_text(pstS, 0));
        }
        dm_db_finalize(pstS);
        pstS = NULL;
        pstJ->i64LocalTargetID = i64Task;
      }
      else if ((i64Task <= 0) &&
               (DM_OK == dm_db_prep(pstDb, "SELECT id FROM task_item WHERE task_uid=?1;", &pstS)))
      {
        (void)dm_db_bind_text(pstS, 1, pstJ->acScopeID, -1);
        if (DM_DB_ROW == dm_db_step(pstS))
        {
          pstJ->i64LocalTargetID = dm_db_col_int64(pstS, 0);
          task__copy_str(pstJ->acScopeUID, sizeof(pstJ->acScopeUID), pstJ->acScopeID);
          (void)snprintf(pstJ->acScopeID, sizeof(pstJ->acScopeID), "%lld",
                         (long long)pstJ->i64LocalTargetID);
        }
        dm_db_finalize(pstS);
        pstS = NULL;
      }
    }
    else
    {
      pstJ->i64LocalTargetID = i64Task;
    }
    return;
  }

  if (0 == strcmp(pstJ->acScopeType, "stage"))
  {
    const char *pcColon = strchr(pstJ->acScopeID, ':');
    const char *pcStageName = (NULL != pcColon) ? (pcColon + 1) : pstJ->acScopeID;
    char acStageCopy[96];
    task__copy_str(acStageCopy, sizeof(acStageCopy), pcStageName);
    if (pstJ->i64ProjID > 0)
    {
      (void)snprintf(pstJ->acScopeID, sizeof(pstJ->acScopeID), "%lld:%s",
                     (long long)pstJ->i64ProjID, acStageCopy);
    }
    if ('\0' != pstJ->acProjUID[0])
    {
      (void)snprintf(pstJ->acScopeUID, sizeof(pstJ->acScopeUID), "%.63s:%.63s", pstJ->acProjUID,
                     acStageCopy);
    }
  }
}

static int task__pause_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_pause_job_st *pstJ = (task_pause_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  task__pause_resolve_uids_db(pstDb, pstJ);

  if (DM_TRUE == pstJ->bIsPause)
  {
    iRc = dm_db_prep(pstDb,
                     "INSERT OR REPLACE INTO task_pause("
                     "scope_type, scope_id, scope_uid, proj_id, reason, paused_ms) "
                     "VALUES(?1, ?2, ?3, ?4, ?5, ?6);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acScopeType, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->acScopeID, -1);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->acScopeUID, -1);
      (void)dm_db_bind_int64(pstStmt, 4, pstJ->i64ProjID);
      (void)dm_db_bind_text(pstStmt, 5, (NULL != pstJ->pcReason) ? pstJ->pcReason : "", -1);
      (void)dm_db_bind_int64(pstStmt, 6, pstJ->i64NowMs);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  else if ((0 == strcmp(pstJ->acScopeType, "project")) && (pstJ->i64ProjID > 0))
  {
    iRc = dm_db_prep(pstDb,
                     "DELETE FROM task_pause WHERE scope_type='project' "
                     "AND (scope_id=?1 OR (?2 != '' AND scope_uid=?2) OR proj_id=?3);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acScopeID, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->acScopeUID, -1);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64ProjID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "DELETE FROM task_pause WHERE scope_type=?1 "
                     "AND (scope_id=?2 OR (?3 != '' AND scope_uid=?3));",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acScopeType, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->acScopeID, -1);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->acScopeUID, -1);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }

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

static void task__pause_maybe_cancel_bot(dm_io task_pause_job_st *pstJ)
{
  int64 i64Bot = 0;

  if ((DM_FALSE == pstJ->bCancelActiveTurn) || (0 != strcmp(pstJ->acScopeType, "bot")) ||
      (NULL == g_stTaskMgr.stHooks.pfCancelActiveTurn))
  {
    return;
  }
  i64Bot = pstJ->i64LocalTargetID;
  if (i64Bot <= 0)
  {
    uint32 u32Bot = 0u;
    if (DM_TRUE == task__parse_uint(pstJ->acScopeID, strlen(pstJ->acScopeID), &u32Bot))
    {
      i64Bot = (int64)u32Bot;
    }
  }
  if (i64Bot > 0)
  {
    pstJ->stRes.i64CancelledTurnID =
        g_stTaskMgr.stHooks.pfCancelActiveTurn(i64Bot, g_stTaskMgr.stHooks.pvUser);
  }
}

static void task__pause_done(dm_in int iRc, dm_io void *pvUser)
{
  task_pause_job_st *pstJ = (task_pause_job_st *)pvUser;
  const char *pcReason = (NULL != pstJ->pcReason) ? pstJ->pcReason : "";

  if (DM_OK == iRc)
  {
    char acUid[160];
    const char *pcCanon = ('\0' != pstJ->acScopeUID[0]) ? pstJ->acScopeUID : pstJ->acScopeID;
    (void)snprintf(acUid, sizeof(acUid), "%s:%s", pstJ->acScopeType, pcCanon);
    if (DM_TRUE == pstJ->bIsPause)
    {
      task__pause_cache_upsert_uid(pstJ->acScopeType, pstJ->acScopeID, pstJ->acScopeUID,
                                   pstJ->acProjUID, pstJ->i64ProjID, pstJ->i64LocalTargetID,
                                   pcReason, pstJ->i64NowMs);
      task__pause_maybe_cancel_bot(pstJ);
      (void)sync_notify_change("task_pause", acUid, NULL);
      task__emit_pause_event(pstJ->i64ProjID, pstJ->acProjUID, pstJ->acScopeType, pstJ->acScopeID,
                             pstJ->acScopeUID, DM_TRUE);
      if (0 == strcmp(pstJ->acScopeType, "bot"))
      {
        task__emit_event(BF_TASK__TOPIC_BOT, "bot_paused", 0, pstJ->i64ProjID);
      }
    }
    else
    {
      task__pause_cache_remove_uid(pstJ->acScopeType, pstJ->acScopeID, pstJ->acScopeUID);
      if ((0 == strcmp(pstJ->acScopeType, "project")) && (pstJ->i64ProjID > 0))
      {
        task__pause_cache_remove_proj(pstJ->i64ProjID);
      }
      if (NULL != g_stTaskMgr.stHooks.pfOnResumed)
      {
        g_stTaskMgr.stHooks.pfOnResumed(pstJ->acScopeType, pstJ->acScopeID, pstJ->i64ProjID,
                                        g_stTaskMgr.stHooks.pvUser);
      }
      (void)sync_notify_delete("task_pause", acUid);
      task__emit_pause_event(pstJ->i64ProjID, pstJ->acProjUID, pstJ->acScopeType, pstJ->acScopeID,
                             pstJ->acScopeUID, DM_FALSE);
      if (0 == strcmp(pstJ->acScopeType, "bot"))
      {
        task__emit_event(BF_TASK__TOPIC_BOT, "bot_resumed", 0, pstJ->i64ProjID);
      }
    }
  }

  if ((DM_TRUE == pstJ->bIsPause) && (NULL != pstJ->pfPauseDone))
  {
    pstJ->pfPauseDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  else if ((DM_FALSE == pstJ->bIsPause) && (NULL != pstJ->pfResumeDone))
  {
    pstJ->pfResumeDone(iRc, pstJ->pvUser);
  }
  task__pause_job_free(pstJ);
}

int bf_task_pause(dm_in const char *pcScopeType, dm_in const char *pcScopeID, dm_in int64 i64ProjID,
                  dm_in const char *pcReason, dm_in bool_t bCancelActiveTurn,
                  dm_in bf_task_pause_cb pfDone, dm_io void *pvUser)
{
  task_pause_job_st *pstJ = NULL;
  char acScopeID[128];
  size_t uReasonLen = 0u;
  int iRc = DM_OK;

  if ((DM_FALSE == task__pause_scope_valid(pcScopeType)) || (NULL == pcScopeID) ||
      (0u == task__trim_copy(acScopeID, sizeof(acScopeID), pcScopeID)) || (i64ProjID <= 0))
  {
    return DM_INVALID;
  }
  if (NULL != pcReason)
  {
    uReasonLen = strlen(pcReason);
    if (uReasonLen > BF_TASK_PAUSE_REASON_MAX)
    {
      return DM_OVERFLOW;
    }
  }

  pstJ = (task_pause_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->bIsPause = DM_TRUE;
  task__copy_str(pstJ->acScopeType, sizeof(pstJ->acScopeType), pcScopeType);
  task__copy_str(pstJ->acScopeID, sizeof(pstJ->acScopeID), acScopeID);
  pstJ->i64ProjID = i64ProjID;
  if (uReasonLen > 0u)
  {
    pstJ->pcReason = (char *)dm_malloc_tag(uReasonLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL == pstJ->pcReason)
    {
      task__pause_job_free(pstJ);
      return DM_ALLOC;
    }
    memcpy(pstJ->pcReason, pcReason, uReasonLen);
    pstJ->pcReason[uReasonLen] = '\0';
  }
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->bCancelActiveTurn = bCancelActiveTurn;
  pstJ->pfPauseDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(task__pause_db_job, task__pause_done, pstJ);
  if (DM_OK != iRc)
  {
    task__pause_job_free(pstJ);
  }
  return iRc;
}

int bf_task_resume(dm_in const char *pcScopeType, dm_in const char *pcScopeID,
                   dm_in int64 i64ProjID, dm_in bf_task_op_cb pfDone, dm_io void *pvUser)
{
  task_pause_job_st *pstJ = NULL;
  char acScopeID[128];
  int iRc = DM_OK;

  if ((DM_FALSE == task__pause_scope_valid(pcScopeType)) || (NULL == pcScopeID) ||
      (0u == task__trim_copy(acScopeID, sizeof(acScopeID), pcScopeID)))
  {
    return DM_INVALID;
  }
  pstJ = (task_pause_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->bIsPause = DM_FALSE;
  task__copy_str(pstJ->acScopeType, sizeof(pstJ->acScopeType), pcScopeType);
  task__copy_str(pstJ->acScopeID, sizeof(pstJ->acScopeID), acScopeID);
  pstJ->i64ProjID = i64ProjID;
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfResumeDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(task__pause_db_job, task__pause_done, pstJ);
  if (DM_OK != iRc)
  {
    task__pause_job_free(pstJ);
  }
  return iRc;
}

void task__list_load_paused_scopes_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                      dm_io bf_task_list_res_st *pstRes)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32PCap = 16u;
  bool_t bHasProj = task__pause_table_exists_db(pstDb, "chat_proj");
  const char *pcSql =
      (DM_TRUE == bHasProj)
          ? "SELECT t.scope_type, t.scope_id, t.scope_uid, t.proj_id, t.reason, t.paused_ms, "
            "COALESCE(p.proj_uid, '') FROM task_pause t LEFT JOIN chat_proj p ON p.id=t.proj_id "
            "WHERE (?1 <= 0 OR t.proj_id = ?1 OR t.proj_id = 0) ORDER BY t.paused_ms DESC;"
          : "SELECT scope_type, scope_id, scope_uid, proj_id, reason, paused_ms, '' "
            "FROM task_pause WHERE (?1 <= 0 OR proj_id = ?1 OR proj_id = 0) "
            "ORDER BY paused_ms DESC;";

  if ((NULL == pstDb) || (NULL == pstRes))
  {
    return;
  }
  if (DM_OK != dm_db_prep(pstDb, pcSql, &pstStmt))
  {
    return;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
  pstRes->pstPausedScopes = (bf_task_pause_scope_st *)dm_calloc_tag(
      u32PCap, sizeof(bf_task_pause_scope_st), DM_MEM_TAG_SCENARIO);
  while ((NULL != pstRes->pstPausedScopes) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    bf_task_pause_scope_st *pstP = NULL;
    if (pstRes->u32PausedScopeCount >= u32PCap)
    {
      uint32 u32NewP = u32PCap * 2u;
      bf_task_pause_scope_st *pstRe = (bf_task_pause_scope_st *)dm_realloc_tag(
          pstRes->pstPausedScopes, (size_t)u32NewP * sizeof(bf_task_pause_scope_st));
      if (NULL == pstRe)
      {
        break;
      }
      pstRes->pstPausedScopes = pstRe;
      u32PCap = u32NewP;
    }
    pstP = &pstRes->pstPausedScopes[pstRes->u32PausedScopeCount++];
    task__copy_str(pstP->acScopeType, sizeof(pstP->acScopeType), dm_db_col_text(pstStmt, 0));
    task__copy_str(pstP->acScopeID, sizeof(pstP->acScopeID), dm_db_col_text(pstStmt, 1));
    task__copy_str(pstP->acScopeUID, sizeof(pstP->acScopeUID), dm_db_col_text(pstStmt, 2));
    pstP->i64ProjID = dm_db_col_int64(pstStmt, 3);
    task__copy_str(pstP->acReason, sizeof(pstP->acReason), dm_db_col_text(pstStmt, 4));
    pstP->i64PausedMs = dm_db_col_int64(pstStmt, 5);
    task__copy_str(pstP->acProjUID, sizeof(pstP->acProjUID), dm_db_col_text(pstStmt, 6));
  }
  dm_db_finalize(pstStmt);
}
