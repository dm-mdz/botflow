/**
 ******************************************************************************
 * @file    bf_biz_workspace_cfg.c
 * @brief   B1 dev_proj_workspace 按设备隔离映射、bot_extra_dir 白名单与
 *          proj_ui_pref 持久化实现。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.workspace"

#include "bf_biz_workspace_priv.h"

#include "../../svc/sync/bf_svc_sync.h"

#include <string.h>

/* ======================== dev_proj_workspace 按设备隔离映射 ======================== */

typedef struct ws_dev_map_job
{
  bool_t bIsSet;
  bf_ws_dev_map_st stData;
  bf_ws_dev_map_cb pfDone;
  void *pvUser;
} ws_dev_map_job_st;

static int ws__dev_map_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_dev_map_job_st *pstJ = (ws_dev_map_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if (DM_FALSE == pstJ->bIsSet)
  {
    /* 先校验项目存在 */
    iRc = dm_db_prep(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;", &pstStmt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_text(pstStmt, 1, pstJ->stData.acProjUID, -1);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
    if (DM_DB_ROW != iRc)
    {
      return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
    }

    iRc = dm_db_prep(pstDb,
                     "SELECT local_work_dir, repo_remote_url, sync_mode, path_exists, updated_ms "
                     "FROM dev_proj_workspace WHERE proj_uid=?1 AND device_id=?2;",
                     &pstStmt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_text(pstStmt, 1, pstJ->stData.acProjUID, -1);
    (void)dm_db_bind_text(pstStmt, 2, pstJ->stData.acDeviceID, -1);
    iRc = dm_db_step(pstStmt);
    if (DM_DB_ROW == iRc)
    {
      bf_str_copy(pstJ->stData.acLocalWorkDir, sizeof(pstJ->stData.acLocalWorkDir),
                  dm_db_col_text(pstStmt, 0));
      bf_str_copy(pstJ->stData.acRepoRemoteUrl, sizeof(pstJ->stData.acRepoRemoteUrl),
                  dm_db_col_text(pstStmt, 1));
      bf_str_copy(pstJ->stData.acSyncMode, sizeof(pstJ->stData.acSyncMode),
                  dm_db_col_text(pstStmt, 2));
      pstJ->stData.bPathExists = (0 != dm_db_col_int(pstStmt, 3)) ? DM_TRUE : DM_FALSE;
      pstJ->stData.i64UpdatedMs = dm_db_col_int64(pstStmt, 4);
      dm_db_finalize(pstStmt);
      return DM_OK;
    }
    dm_db_finalize(pstStmt);
    bf_str_copy(pstJ->stData.acSyncMode, sizeof(pstJ->stData.acSyncMode), "manual");
    return (DM_OK == iRc) ? DM_OK : iRc;
  }

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;", &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pstJ->stData.acProjUID, -1);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_DB_ROW != iRc)
  {
    dm_db_rollback(pstDb);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }

  if (DM_TRUE == pstJ->stData.bCleared)
  {
    iRc = dm_db_prep(pstDb, "DELETE FROM dev_proj_workspace WHERE proj_uid=?1 AND device_id=?2;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->stData.acProjUID, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->stData.acDeviceID, -1);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }
  else
  {
    iRc = dm_db_prep(
        pstDb,
        "INSERT OR REPLACE INTO dev_proj_workspace("
        "proj_uid, device_id, local_work_dir, repo_remote_url, sync_mode, path_exists, updated_ms) "
        "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7);",
        &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->stData.acProjUID, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->stData.acDeviceID, -1);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->stData.acLocalWorkDir, -1);
      (void)dm_db_bind_text(pstStmt, 4, pstJ->stData.acRepoRemoteUrl, -1);
      (void)dm_db_bind_text(pstStmt, 5, pstJ->stData.acSyncMode, -1);
      (void)dm_db_bind_int(pstStmt, 6, (DM_TRUE == pstJ->stData.bPathExists) ? 1 : 0);
      (void)dm_db_bind_int64(pstStmt, 7, pstJ->stData.i64UpdatedMs);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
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

static void ws__dev_map_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_dev_map_job_st *pstJ = (ws_dev_map_job_st *)pvUser;

  if ((DM_OK == iRc) && (DM_TRUE == pstJ->bIsSet))
  {
    ws__cache_ws_upsert(pstJ->stData.acProjUID, pstJ->stData.acDeviceID,
                        pstJ->stData.acLocalWorkDir, pstJ->stData.bPathExists);
    /* 注意：dev_proj_workspace 绝不走 chat_proj M3 跨机同步，只发本地 UI 刷新事件 */
    ws__emit_proj_event("workspace_updated", 0, pstJ->stData.acProjUID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stData, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_ws_dev_workspace_get(dm_in const char *pcProjUID, dm_in const char *pcDeviceID,
                            dm_in bf_ws_dev_map_cb pfDone, dm_io void *pvUser)
{
  ws_dev_map_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pcProjUID) || ('\0' == pcProjUID[0]))
  {
    return DM_INVALID;
  }
  pstJ = (ws_dev_map_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->bIsSet = DM_FALSE;
  bf_str_copy(pstJ->stData.acProjUID, sizeof(pstJ->stData.acProjUID), pcProjUID);
  bf_str_copy(pstJ->stData.acDeviceID, sizeof(pstJ->stData.acDeviceID),
              ws__effective_dev(pcDeviceID));
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(ws__dev_map_db_job, ws__dev_map_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_ws_dev_workspace_set(dm_in const char *pcProjUID, dm_in const char *pcDeviceID,
                            dm_in const char *pcTargetOs, dm_in const char *pcLocalWorkDir,
                            dm_in const char *pcRepoRemoteUrl, dm_in const char *pcSyncMode,
                            dm_in bf_ws_dev_map_cb pfDone, dm_io void *pvUser)
{
  ws_dev_map_job_st *pstJ = NULL;
  bf_ws_check_res_st stChk;
  const char *pcMode = "manual";
  int iRc = DM_OK;

  if ((NULL == pcProjUID) || ('\0' == pcProjUID[0]))
  {
    return DM_INVALID;
  }
  if (DM_TRUE == ws__is_mobile_os(pcTargetOs))
  {
    return DM_PERM;
  }
  if ((NULL != pcSyncMode) && ('\0' != pcSyncMode[0]))
  {
    if ((0 != strcmp(pcSyncMode, "manual")) && (0 != strcmp(pcSyncMode, "git")))
    {
      return DM_INVALID;
    }
    pcMode = pcSyncMode;
  }

  memset(&stChk, 0, sizeof(stChk));
  if ((NULL != pcLocalWorkDir) && ('\0' != pcLocalWorkDir[0]))
  {
    iRc = bf_ws_validate_and_norm_dir(pcLocalWorkDir, pcTargetOs, &stChk);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }

  pstJ = (ws_dev_map_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->bIsSet = DM_TRUE;
  bf_str_copy(pstJ->stData.acProjUID, sizeof(pstJ->stData.acProjUID), pcProjUID);
  bf_str_copy(pstJ->stData.acDeviceID, sizeof(pstJ->stData.acDeviceID),
              ws__effective_dev(pcDeviceID));
  bf_str_copy(pstJ->stData.acRepoRemoteUrl, sizeof(pstJ->stData.acRepoRemoteUrl), pcRepoRemoteUrl);
  bf_str_copy(pstJ->stData.acSyncMode, sizeof(pstJ->stData.acSyncMode), pcMode);
  pstJ->stData.i64UpdatedMs = bf_now_utc_ms();
  if ((NULL == pcLocalWorkDir) || ('\0' == pcLocalWorkDir[0]))
  {
    pstJ->stData.bCleared = DM_TRUE;
  }
  else
  {
    bf_str_copy(pstJ->stData.acLocalWorkDir, sizeof(pstJ->stData.acLocalWorkDir), stChk.acNormPath);
    pstJ->stData.bPathExists = stChk.bExists;
  }
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(ws__dev_map_db_job, ws__dev_map_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== bot_extra_dir 单 Bot 附加目录白名单 ======================== */

typedef struct ws_extra_dirs_job
{
  bf_ws_extra_dir_res_st stRes;
  int64 i64NowMs;
  bool_t bDeleteAllForBot;
  bf_ws_extra_dirs_cb pfDone;
  bf_ws_op_cb pfOpDone;
  void *pvUser;
} ws_extra_dirs_job_st;

static int ws__extra_dirs_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_extra_dirs_job_st *pstJ = (ws_extra_dirs_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32I = 0u;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_TRUE == pstJ->bDeleteAllForBot)
  {
    iRc = dm_db_prep(pstDb, "DELETE FROM bot_extra_dir WHERE bot_id=?1;", &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->stRes.i64BotID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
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

  iRc = dm_db_prep(pstDb, "DELETE FROM bot_extra_dir WHERE bot_id=?1 AND device_id=?2;", &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->stRes.i64BotID);
  (void)dm_db_bind_text(pstStmt, 2, pstJ->stRes.acDeviceID, -1);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  for (u32I = 0u; (DM_OK == iRc) && (u32I < pstJ->stRes.u32Count); u32I++)
  {
    iRc =
        dm_db_prep(pstDb,
                   "INSERT INTO bot_extra_dir(bot_id, device_id, dir_path, sort_order, created_ms) "
                   "VALUES(?1, ?2, ?3, ?4, ?5);",
                   &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->stRes.i64BotID);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->stRes.acDeviceID, -1);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->stRes.astDirs[u32I].acDirPath, -1);
      (void)dm_db_bind_int(pstStmt, 4, (int)u32I);
      (void)dm_db_bind_int64(pstStmt, 5, pstJ->i64NowMs);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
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

static void ws__extra_dirs_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_extra_dirs_job_st *pstJ = (ws_extra_dirs_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    if (DM_TRUE == pstJ->bDeleteAllForBot)
    {
      ws__cache_extra_remove_bot(pstJ->stRes.i64BotID);
    }
    else
    {
      ws__cache_extra_replace(pstJ->stRes.i64BotID, pstJ->stRes.acDeviceID, pstJ->stRes.astDirs,
                              pstJ->stRes.u32Count);
    }
  }
  if ((DM_TRUE == pstJ->bDeleteAllForBot) && (NULL != pstJ->pfOpDone))
  {
    pstJ->pfOpDone(iRc, pstJ->pvUser);
  }
  else if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_ws_extra_dirs_set(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                         dm_in const char *pcTargetOs, dm_in bool_t bIsMobileCaller,
                         dm_in const char *const *ppcDirs, dm_in const size_t *puDirLens,
                         dm_in uint32 u32Count, dm_in bf_ws_extra_dirs_cb pfDone,
                         dm_io void *pvUser)
{
  ws_extra_dirs_job_st *pstJ = NULL;
  uint32 u32I = 0u;
  uint32 u32K = 0u;
  int iRc = DM_OK;

  if ((DM_TRUE == bIsMobileCaller) || (DM_TRUE == ws__is_mobile_os(pcTargetOs)))
  {
    return DM_PERM;
  }
  if (i64BotID <= 0)
  {
    return DM_INVALID;
  }
  if (u32Count > BF_WS_EXTRA_DIR_MAX)
  {
    return DM_RANGE;
  }
  if ((u32Count > 0u) && (NULL == ppcDirs))
  {
    return DM_INVALID;
  }

  pstJ = (ws_extra_dirs_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->stRes.i64BotID = i64BotID;
  bf_str_copy(pstJ->stRes.acDeviceID, sizeof(pstJ->stRes.acDeviceID),
              ws__effective_dev(pcDeviceID));
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    bf_ws_check_res_st stChk;
    size_t uLen = 0u;
    bool_t bDup = DM_FALSE;

    if (NULL == ppcDirs[u32I])
    {
      dm_free_tag(pstJ);
      return BF_WS_E_PATH_INVALID;
    }
    uLen = (NULL != puDirLens) ? puDirLens[u32I] : strlen(ppcDirs[u32I]);
    iRc = bf_ws_validate_and_norm_dir_n(ppcDirs[u32I], uLen, pcTargetOs, &stChk);
    if (DM_OK != iRc)
    {
      dm_free_tag(pstJ);
      return iRc;
    }
    for (u32K = 0u; u32K < pstJ->stRes.u32Count; u32K++)
    {
      if (0 == strcmp(pstJ->stRes.astDirs[u32K].acDirPath, stChk.acNormPath))
      {
        bDup = DM_TRUE;
        break;
      }
    }
    if (DM_FALSE == bDup)
    {
      bf_ws_extra_dir_item_st *pstDst = &pstJ->stRes.astDirs[pstJ->stRes.u32Count++];
      bf_str_copy(pstDst->acDirPath, sizeof(pstDst->acDirPath), stChk.acNormPath);
      pstDst->bExists = stChk.bExists;
    }
  }

  iRc = dm_db_submit(ws__extra_dirs_db_job, ws__extra_dirs_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== proj_ui_pref 后端持久化 ======================== */

typedef struct ws_ui_pref_job
{
  bool_t bIsSet;
  bf_ws_ui_pref_st stPref;
  bf_ws_ui_pref_cb pfDone;
  void *pvUser;
} ws_ui_pref_job_st;

static int ws__ui_pref_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_ui_pref_job_st *pstJ = (ws_ui_pref_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if (DM_FALSE == pstJ->bIsSet)
  {
    iRc = dm_db_prep(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;", &pstStmt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_text(pstStmt, 1, pstJ->stPref.acProjUID, -1);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
    if (DM_DB_ROW != iRc)
    {
      return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
    }

    iRc = dm_db_prep(pstDb,
                     "SELECT home_modules_json, updated_ms FROM proj_ui_pref WHERE proj_uid=?1;",
                     &pstStmt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_text(pstStmt, 1, pstJ->stPref.acProjUID, -1);
    iRc = dm_db_step(pstStmt);
    if (DM_DB_ROW == iRc)
    {
      bf_str_copy(pstJ->stPref.acHomeModulesJson, sizeof(pstJ->stPref.acHomeModulesJson),
                  dm_db_col_text(pstStmt, 0));
      pstJ->stPref.i64UpdatedMs = dm_db_col_int64(pstStmt, 1);
      dm_db_finalize(pstStmt);
      return DM_OK;
    }
    dm_db_finalize(pstStmt);
    bf_str_copy(pstJ->stPref.acHomeModulesJson, sizeof(pstJ->stPref.acHomeModulesJson),
                BF_WS_DEFAULT_HOME_MODULES);
    return (DM_OK == iRc) ? DM_OK : iRc;
  }

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;", &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pstJ->stPref.acProjUID, -1);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_DB_ROW != iRc)
  {
    dm_db_rollback(pstDb);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }

  iRc = dm_db_prep(pstDb,
                   "INSERT OR REPLACE INTO proj_ui_pref(proj_uid, home_modules_json, updated_ms) "
                   "VALUES(?1, ?2, ?3);",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, pstJ->stPref.acProjUID, -1);
    (void)dm_db_bind_text(pstStmt, 2, pstJ->stPref.acHomeModulesJson, -1);
    (void)dm_db_bind_int64(pstStmt, 3, pstJ->stPref.i64UpdatedMs);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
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

static void ws__ui_pref_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_ui_pref_job_st *pstJ = (ws_ui_pref_job_st *)pvUser;

  if ((DM_OK == iRc) && (DM_TRUE == pstJ->bIsSet))
  {
    (void)sync_notify_change("proj", pstJ->stPref.acProjUID, NULL);
    ws__emit_proj_event("ui_pref_updated", 0, pstJ->stPref.acProjUID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stPref, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_ws_ui_pref_get(dm_in const char *pcProjUID, dm_in bf_ws_ui_pref_cb pfDone,
                      dm_io void *pvUser)
{
  ws_ui_pref_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pcProjUID) || ('\0' == pcProjUID[0]))
  {
    return DM_INVALID;
  }
  pstJ = (ws_ui_pref_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->bIsSet = DM_FALSE;
  bf_str_copy(pstJ->stPref.acProjUID, sizeof(pstJ->stPref.acProjUID), pcProjUID);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(ws__ui_pref_db_job, ws__ui_pref_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_ws_ui_pref_set(dm_in const char *pcProjUID, dm_in const char *pcHomeModulesJson,
                      dm_in bf_ws_ui_pref_cb pfDone, dm_io void *pvUser)
{
  ws_ui_pref_job_st *pstJ = NULL;
  char acClean[BF_WS_HOME_MOD_JSON_CAP];
  int iRc = DM_OK;

  if ((NULL == pcProjUID) || ('\0' == pcProjUID[0]))
  {
    return DM_INVALID;
  }
  iRc = bf_ws_validate_home_modules_json(pcHomeModulesJson, acClean, sizeof(acClean));
  if (DM_OK != iRc)
  {
    return iRc;
  }
  pstJ = (ws_ui_pref_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->bIsSet = DM_TRUE;
  bf_str_copy(pstJ->stPref.acProjUID, sizeof(pstJ->stPref.acProjUID), pcProjUID);
  bf_str_copy(pstJ->stPref.acHomeModulesJson, sizeof(pstJ->stPref.acHomeModulesJson), acClean);
  pstJ->stPref.i64UpdatedMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(ws__ui_pref_db_job, ws__ui_pref_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}
