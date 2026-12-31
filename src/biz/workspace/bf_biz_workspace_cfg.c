/**
 ******************************************************************************
 * @file    bf_biz_workspace_cfg.c
 * @brief   B1 dev_proj_workspace 按设备隔离映射、bot_extra_dir 白名单与
 *          proj_ui_pref 持久化实现。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.workspace"

#include "bf_biz_workspace_priv.h"
#include "common/bf_jbuf.h"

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
  bf_ws_ui_pref_st stPref;
  bf_ws_ui_pref_cb pfDone;
  void *pvUser;
} ws_ui_pref_job_st;

static int ws__ui_pref_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_ui_pref_job_st *pstJ = (ws_ui_pref_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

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

  iRc = dm_db_prep(
      pstDb, "SELECT home_modules_json, updated_ms FROM proj_ui_pref WHERE proj_uid=?1;", &pstStmt);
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

static void ws__ui_pref_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_ui_pref_job_st *pstJ = (ws_ui_pref_job_st *)pvUser;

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

/* ======================== T4-ISS-06 / BF-1111 负载率白名单持久化 ======================== */

static void ws__util_wl_normalize(dm_in const bf_ws_util_whitelist_st *pstIn,
                                  dm_out bf_ws_util_whitelist_st *pstOut)
{
  uint32 u32I = 0u;
  uint32 u32K = 0u;

  memset(pstOut, 0, sizeof(*pstOut));
  if (NULL == pstIn)
  {
    return;
  }
  bf_str_copy(pstOut->acProjUID, sizeof(pstOut->acProjUID), pstIn->acProjUID);
  pstOut->bHasExcludedBotUIDs = pstIn->bHasExcludedBotUIDs;
  pstOut->i64UpdatedAtMs = pstIn->i64UpdatedAtMs;
  for (u32I = 0u; (u32I < pstIn->u32ExcludedRoleCount) && (u32I < BF_WS_UTIL_EXCL_ROLES_MAX);
       u32I++)
  {
    char acNorm[BF_WS_UTIL_EXCL_ROLE_CAP];
    bool_t bDup = DM_FALSE;
    if (0u == ws__trim_copy(acNorm, sizeof(acNorm), pstIn->aacExcludedRoles[u32I]))
    {
      continue;
    }
    for (u32K = 0u; u32K < pstOut->u32ExcludedRoleCount; u32K++)
    {
      if (DM_TRUE == ws__str_ieq(pstOut->aacExcludedRoles[u32K], acNorm))
      {
        bDup = DM_TRUE;
        break;
      }
    }
    if ((DM_FALSE == bDup) && (pstOut->u32ExcludedRoleCount < BF_WS_UTIL_EXCL_ROLES_MAX))
    {
      bf_str_copy(pstOut->aacExcludedRoles[pstOut->u32ExcludedRoleCount++],
                  BF_WS_UTIL_EXCL_ROLE_CAP, acNorm);
    }
  }
  for (u32I = 0u; (u32I < pstIn->u32ExcludedBotCount) && (u32I < BF_WS_UTIL_EXCL_BOTS_MAX); u32I++)
  {
    int64 i64Bid = pstIn->ai64ExcludedBotIDs[u32I];
    bool_t bDup = DM_FALSE;
    if (i64Bid <= 0)
    {
      continue;
    }
    for (u32K = 0u; u32K < pstOut->u32ExcludedBotCount; u32K++)
    {
      if (pstOut->ai64ExcludedBotIDs[u32K] == i64Bid)
      {
        bDup = DM_TRUE;
        break;
      }
    }
    if ((DM_FALSE == bDup) && (pstOut->u32ExcludedBotCount < BF_WS_UTIL_EXCL_BOTS_MAX))
    {
      pstOut->ai64ExcludedBotIDs[pstOut->u32ExcludedBotCount++] = i64Bid;
    }
  }
  for (u32I = 0u; (u32I < pstIn->u32ExcludedBotUIDCount) && (u32I < BF_WS_UTIL_EXCL_BOTS_MAX);
       u32I++)
  {
    char acUid[BF_WS_UID_CAP];
    bool_t bDup = DM_FALSE;
    if (0u == ws__trim_copy(acUid, sizeof(acUid), pstIn->aacExcludedBotUIDs[u32I]))
    {
      continue;
    }
    for (u32K = 0u; u32K < pstOut->u32ExcludedBotUIDCount; u32K++)
    {
      if (0 == strcmp(pstOut->aacExcludedBotUIDs[u32K], acUid))
      {
        bDup = DM_TRUE;
        break;
      }
    }
    if ((DM_FALSE == bDup) && (pstOut->u32ExcludedBotUIDCount < BF_WS_UTIL_EXCL_BOTS_MAX))
    {
      bf_str_copy(pstOut->aacExcludedBotUIDs[pstOut->u32ExcludedBotUIDCount++], BF_WS_UID_CAP,
                  acUid);
    }
  }
}

static void ws__util_wl_parse_json(dm_in const char *pcJson, dm_in int64 i64UpdatedAtMs,
                                   dm_out bf_ws_util_whitelist_st *pstOut)
{
  bf_ws_util_whitelist_st stRaw;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const dm_json_val_t *pstArr = NULL;
  size_t uI = 0u;

  memset(&stRaw, 0, sizeof(stRaw));
  stRaw.i64UpdatedAtMs = i64UpdatedAtMs;
  if ((NULL != pcJson) && ('{' == pcJson[0]))
  {
    pstDoc = dm_json_read(pcJson, strlen(pcJson), 16384u, NULL);
  }
  if (NULL == pstDoc)
  {
    ws__util_wl_normalize(&stRaw, pstOut);
    return;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pstArr = dm_json_obj_get(pstRoot, "excluded_roles");
  if ((NULL != pstArr) && (DM_JSON_ARR == dm_json_val_type(pstArr)))
  {
    size_t uCnt = dm_json_arr_size(pstArr);
    for (uI = 0u; (uI < uCnt) && (stRaw.u32ExcludedRoleCount < BF_WS_UTIL_EXCL_ROLES_MAX); uI++)
    {
      const dm_json_val_t *pstIt = dm_json_arr_get(pstArr, uI);
      const char *pcS = (NULL != pstIt) ? dm_json_val_str(pstIt, NULL) : NULL;
      if ((NULL != pcS) && ('\0' != pcS[0]))
      {
        bf_str_copy(stRaw.aacExcludedRoles[stRaw.u32ExcludedRoleCount++], BF_WS_UTIL_EXCL_ROLE_CAP,
                    pcS);
      }
    }
  }
  pstArr = dm_json_obj_get(pstRoot, "excluded_bot_ids");
  if ((NULL != pstArr) && (DM_JSON_ARR == dm_json_val_type(pstArr)))
  {
    size_t uCnt = dm_json_arr_size(pstArr);
    for (uI = 0u; (uI < uCnt) && (stRaw.u32ExcludedBotCount < BF_WS_UTIL_EXCL_BOTS_MAX); uI++)
    {
      const dm_json_val_t *pstIt = dm_json_arr_get(pstArr, uI);
      int64 i64Bid = 0;
      if ((NULL != pstIt) && (DM_TRUE == dm_json_val_int(pstIt, &i64Bid)) && (i64Bid > 0))
      {
        stRaw.ai64ExcludedBotIDs[stRaw.u32ExcludedBotCount++] = i64Bid;
      }
    }
  }
  pstArr = dm_json_obj_get(pstRoot, "excluded_bot_uids");
  if ((NULL != pstArr) && (DM_JSON_ARR == dm_json_val_type(pstArr)))
  {
    size_t uCnt = dm_json_arr_size(pstArr);
    stRaw.bHasExcludedBotUIDs = DM_TRUE;
    for (uI = 0u; (uI < uCnt) && (stRaw.u32ExcludedBotUIDCount < BF_WS_UTIL_EXCL_BOTS_MAX); uI++)
    {
      const dm_json_val_t *pstIt = dm_json_arr_get(pstArr, uI);
      const char *pcS = (NULL != pstIt) ? dm_json_val_str(pstIt, NULL) : NULL;
      if ((NULL != pcS) && ('\0' != pcS[0]))
      {
        bf_str_copy(stRaw.aacExcludedBotUIDs[stRaw.u32ExcludedBotUIDCount++], BF_WS_UID_CAP, pcS);
      }
    }
  }
  dm_json_doc_free(pstDoc);
  ws__util_wl_normalize(&stRaw, pstOut);
}

static int ws__util_wl_to_json(dm_in const bf_ws_util_whitelist_st *pstWl, dm_io bf_jbuf_st *pstOut)
{
  uint32 u32I = 0u;

  (void)bf_jbuf_append_s(pstOut, "{\"excluded_roles\":[");
  for (u32I = 0u; u32I < pstWl->u32ExcludedRoleCount; u32I++)
  {
    if (u32I > 0u)
    {
      (void)bf_jbuf_append_c(pstOut, ',');
    }
    (void)bf_jbuf_append_json_str(pstOut, pstWl->aacExcludedRoles[u32I]);
  }
  (void)bf_jbuf_append_s(pstOut, "],\"excluded_bot_ids\":[");
  for (u32I = 0u; u32I < pstWl->u32ExcludedBotCount; u32I++)
  {
    if (u32I > 0u)
    {
      (void)bf_jbuf_append_c(pstOut, ',');
    }
    (void)bf_jbuf_append_i64(pstOut, pstWl->ai64ExcludedBotIDs[u32I]);
  }
  (void)bf_jbuf_append_s(pstOut, "],\"excluded_bot_uids\":[");
  for (u32I = 0u; u32I < pstWl->u32ExcludedBotUIDCount; u32I++)
  {
    if (u32I > 0u)
    {
      (void)bf_jbuf_append_c(pstOut, ',');
    }
    (void)bf_jbuf_append_json_str(pstOut, pstWl->aacExcludedBotUIDs[u32I]);
  }
  (void)bf_jbuf_append_s(pstOut, "]}");
  return (DM_TRUE == pstOut->bOom) ? DM_ALLOC : DM_OK;
}

static int ws__util_wl_lookup_proj_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                      dm_in const char *pcProjUIDOpt, dm_out int64 *pi64ProjIDOut,
                                      dm_out char *pcProjUIDOut, dm_in size_t uUidCap,
                                      dm_out int64 *pi64CurUpdOpt)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;
  bool_t bByUid = ((NULL != pcProjUIDOpt) && ('\0' != pcProjUIDOpt[0])) ? DM_TRUE : DM_FALSE;

  if (DM_TRUE == bByUid)
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT p.id, p.proj_uid, COALESCE(u.util_whitelist_updated_ms, 0) "
                     "FROM chat_proj p LEFT JOIN proj_ui_pref u ON u.proj_uid = p.proj_uid "
                     "WHERE p.proj_uid = ?1;",
                     &pstStmt);
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT p.id, p.proj_uid, COALESCE(u.util_whitelist_updated_ms, 0) "
                     "FROM chat_proj p LEFT JOIN proj_ui_pref u ON u.proj_uid = p.proj_uid "
                     "WHERE p.id = ?1;",
                     &pstStmt);
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_TRUE == bByUid)
  {
    (void)dm_db_bind_text(pstStmt, 1, pcProjUIDOpt, -1);
  }
  else
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
  }
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW != iRc)
  {
    dm_db_finalize(pstStmt);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  if (NULL != pi64ProjIDOut)
  {
    *pi64ProjIDOut = dm_db_col_int64(pstStmt, 0);
  }
  if ((NULL != pcProjUIDOut) && (uUidCap > 0u))
  {
    bf_str_copy(pcProjUIDOut, uUidCap, dm_db_col_text(pstStmt, 1));
  }
  if (NULL != pi64CurUpdOpt)
  {
    *pi64CurUpdOpt = dm_db_col_int64(pstStmt, 2);
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static void ws__util_wl_resolve_ids_from_uids_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                                 dm_io bf_ws_util_whitelist_st *pstWl)
{
  dm_stmt_st *pstS = NULL;
  uint32 u32I = 0u;
  uint32 u32K = 0u;

  pstWl->u32ExcludedBotCount = 0u;
  memset(pstWl->ai64ExcludedBotIDs, 0, sizeof(pstWl->ai64ExcludedBotIDs));
  if ((i64ProjID <= 0) || (0u == pstWl->u32ExcludedBotUIDCount))
  {
    return;
  }
  if (DM_OK != dm_db_prep(pstDb, "SELECT id FROM chat_bot WHERE bot_uid=?1 AND proj_id=?2;", &pstS))
  {
    return;
  }
  for (u32I = 0u; u32I < pstWl->u32ExcludedBotUIDCount; u32I++)
  {
    dm_db_reset(pstS);
    (void)dm_db_bind_text(pstS, 1, pstWl->aacExcludedBotUIDs[u32I], -1);
    (void)dm_db_bind_int64(pstS, 2, i64ProjID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      int64 i64Bid = dm_db_col_int64(pstS, 0);
      bool_t bDup = DM_FALSE;
      for (u32K = 0u; u32K < pstWl->u32ExcludedBotCount; u32K++)
      {
        if (pstWl->ai64ExcludedBotIDs[u32K] == i64Bid)
        {
          bDup = DM_TRUE;
          break;
        }
      }
      if ((i64Bid > 0) && (DM_FALSE == bDup) &&
          (pstWl->u32ExcludedBotCount < BF_WS_UTIL_EXCL_BOTS_MAX))
      {
        pstWl->ai64ExcludedBotIDs[pstWl->u32ExcludedBotCount++] = i64Bid;
      }
    }
  }
  dm_db_finalize(pstS);
}

static void ws__util_wl_fill_uids_from_ids_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                              dm_io bf_ws_util_whitelist_st *pstWl)
{
  dm_stmt_st *pstS = NULL;
  uint32 u32I = 0u;
  uint32 u32K = 0u;

  if ((i64ProjID <= 0) || (0u == pstWl->u32ExcludedBotCount))
  {
    return;
  }
  if (DM_OK != dm_db_prep(pstDb, "SELECT bot_uid FROM chat_bot WHERE id=?1 AND proj_id=?2;", &pstS))
  {
    return;
  }
  for (u32I = 0u; u32I < pstWl->u32ExcludedBotCount; u32I++)
  {
    dm_db_reset(pstS);
    (void)dm_db_bind_int64(pstS, 1, pstWl->ai64ExcludedBotIDs[u32I]);
    (void)dm_db_bind_int64(pstS, 2, i64ProjID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcUid = dm_db_col_text(pstS, 0);
      bool_t bDup = DM_FALSE;
      if ((NULL == pcUid) || ('\0' == pcUid[0]))
      {
        continue;
      }
      for (u32K = 0u; u32K < pstWl->u32ExcludedBotUIDCount; u32K++)
      {
        if (0 == strcmp(pstWl->aacExcludedBotUIDs[u32K], pcUid))
        {
          bDup = DM_TRUE;
          break;
        }
      }
      if ((DM_FALSE == bDup) && (pstWl->u32ExcludedBotUIDCount < BF_WS_UTIL_EXCL_BOTS_MAX))
      {
        bf_str_copy(pstWl->aacExcludedBotUIDs[pstWl->u32ExcludedBotUIDCount++], BF_WS_UID_CAP,
                    pcUid);
      }
    }
  }
  dm_db_finalize(pstS);
}

static int ws__util_wl_validate_bots_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                        dm_io bf_ws_util_whitelist_st *pstWl)
{
  dm_stmt_st *pstS = NULL;
  int64 ai64Ids[BF_WS_UTIL_EXCL_BOTS_MAX];
  char aacUids[BF_WS_UTIL_EXCL_BOTS_MAX][BF_WS_UID_CAP];
  uint32 u32IdCnt = 0u;
  uint32 u32UidCnt = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  memset(ai64Ids, 0, sizeof(ai64Ids));
  memset(aacUids, 0, sizeof(aacUids));
  if (DM_TRUE == pstWl->bHasExcludedBotUIDs)
  {
    if (pstWl->u32ExcludedBotUIDCount > 0u)
    {
      iRc = dm_db_prep(pstDb, "SELECT id, bot_uid FROM chat_bot WHERE bot_uid=?1 AND proj_id=?2;",
                       &pstS);
      if (DM_OK != iRc)
      {
        return iRc;
      }
      for (u32I = 0u; u32I < pstWl->u32ExcludedBotUIDCount; u32I++)
      {
        dm_db_reset(pstS);
        (void)dm_db_bind_text(pstS, 1, pstWl->aacExcludedBotUIDs[u32I], -1);
        (void)dm_db_bind_int64(pstS, 2, i64ProjID);
        if (DM_DB_ROW != dm_db_step(pstS))
        {
          dm_db_finalize(pstS);
          return DM_PERM;
        }
        ai64Ids[u32IdCnt++] = dm_db_col_int64(pstS, 0);
        bf_str_copy(aacUids[u32UidCnt++], BF_WS_UID_CAP, dm_db_col_text(pstS, 1));
      }
      dm_db_finalize(pstS);
    }
  }
  else if (pstWl->u32ExcludedBotCount > 0u)
  {
    iRc = dm_db_prep(pstDb, "SELECT id, bot_uid FROM chat_bot WHERE id=?1 AND proj_id=?2;", &pstS);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    for (u32I = 0u; u32I < pstWl->u32ExcludedBotCount; u32I++)
    {
      const char *pcUid = NULL;
      dm_db_reset(pstS);
      (void)dm_db_bind_int64(pstS, 1, pstWl->ai64ExcludedBotIDs[u32I]);
      (void)dm_db_bind_int64(pstS, 2, i64ProjID);
      if (DM_DB_ROW != dm_db_step(pstS))
      {
        dm_db_finalize(pstS);
        return DM_PERM;
      }
      ai64Ids[u32IdCnt++] = dm_db_col_int64(pstS, 0);
      pcUid = dm_db_col_text(pstS, 1);
      if ((NULL != pcUid) && ('\0' != pcUid[0]))
      {
        bf_str_copy(aacUids[u32UidCnt++], BF_WS_UID_CAP, pcUid);
      }
    }
    dm_db_finalize(pstS);
  }
  memcpy(pstWl->ai64ExcludedBotIDs, ai64Ids, sizeof(ai64Ids));
  pstWl->u32ExcludedBotCount = u32IdCnt;
  memcpy(pstWl->aacExcludedBotUIDs, aacUids, sizeof(aacUids));
  pstWl->u32ExcludedBotUIDCount = u32UidCnt;
  pstWl->bHasExcludedBotUIDs = DM_TRUE;
  return DM_OK;
}

int bf_ws_util_wl_export_json_db(dm_in dm_db_st *pstDb, dm_in const char *pcProjUID,
                                 dm_in const char *pcStoredJson, dm_io bf_jbuf_st *pstOut)
{
  bf_ws_util_whitelist_st stWl;
  int64 i64ProjID = 0;

  if ((NULL == pstDb) || (NULL == pcProjUID) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  ws__util_wl_parse_json(pcStoredJson, 0, &stWl);
  if ((DM_OK == ws__util_wl_lookup_proj_db(pstDb, 0, pcProjUID, &i64ProjID, NULL, 0u, NULL)) &&
      (i64ProjID > 0))
  {
    if (DM_FALSE == stWl.bHasExcludedBotUIDs)
    {
      ws__util_wl_fill_uids_from_ids_db(pstDb, i64ProjID, &stWl);
    }
    else if ((0u == stWl.u32ExcludedBotUIDCount) && (stWl.u32ExcludedBotCount > 0u))
    {
      ws__util_wl_fill_uids_from_ids_db(pstDb, i64ProjID, &stWl);
    }
  }
  return ws__util_wl_to_json(&stWl, pstOut);
}

int bf_ws_util_wl_sync_apply_json_db(dm_in dm_db_st *pstDb, dm_in const char *pcProjUID,
                                     dm_in const char *pcIncomingJson, dm_io bf_jbuf_st *pstOut)
{
  bf_ws_util_whitelist_st stWl;
  int64 i64ProjID = 0;

  if ((NULL == pstDb) || (NULL == pcProjUID) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  ws__util_wl_parse_json(pcIncomingJson, 0, &stWl);
  if (DM_TRUE == stWl.bHasExcludedBotUIDs)
  {
    if ((DM_OK == ws__util_wl_lookup_proj_db(pstDb, 0, pcProjUID, &i64ProjID, NULL, 0u, NULL)) &&
        (i64ProjID > 0))
    {
      ws__util_wl_resolve_ids_from_uids_db(pstDb, i64ProjID, &stWl);
    }
    else
    {
      stWl.u32ExcludedBotCount = 0u;
      memset(stWl.ai64ExcludedBotIDs, 0, sizeof(stWl.ai64ExcludedBotIDs));
    }
  }
  return ws__util_wl_to_json(&stWl, pstOut);
}

int bf_ws_list_proj_ids_db(dm_in dm_db_st *pstDb, dm_in bool_t bIncludeArchived,
                           dm_out int64 *pi64Out, dm_in uint32 u32Cap, dm_out uint32 *pu32CountOut)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pu32CountOut))
  {
    return DM_INVALID;
  }
  *pu32CountOut = 0u;
  iRc = dm_db_prep(pstDb,
                   "SELECT id FROM chat_proj WHERE (?1 != 0 OR archived = 0) "
                   "ORDER BY sort_order ASC, id ASC;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int(pstStmt, 1, (DM_TRUE == bIncludeArchived) ? 1 : 0);
  while (DM_DB_ROW == (iRc = dm_db_step(pstStmt)))
  {
    if ((NULL != pi64Out) && (u32Cnt < u32Cap))
    {
      pi64Out[u32Cnt++] = dm_db_col_int64(pstStmt, 0);
    }
  }
  dm_db_finalize(pstStmt);
  if ((DM_DB_DONE == iRc) || (DM_DB_ROW == iRc))
  {
    iRc = DM_OK;
  }
  *pu32CountOut = u32Cnt;
  return iRc;
}

int bf_ws_util_whitelist_read_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                 dm_out bf_ws_util_whitelist_st *pstOut)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (i64ProjID <= 0) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  iRc = dm_db_prep(pstDb,
                   "SELECT p.proj_uid, COALESCE(u.util_whitelist_json, ''), "
                   "COALESCE(u.util_whitelist_updated_ms, 0) "
                   "FROM chat_proj p LEFT JOIN proj_ui_pref u ON u.proj_uid = p.proj_uid "
                   "WHERE p.id = ?1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    char acProjUID[BF_WS_UID_CAP];
    bf_str_copy(acProjUID, sizeof(acProjUID), dm_db_col_text(pstStmt, 0));
    ws__util_wl_parse_json(dm_db_col_text(pstStmt, 1), dm_db_col_int64(pstStmt, 2), pstOut);
    bf_str_copy(pstOut->acProjUID, sizeof(pstOut->acProjUID), acProjUID);
    dm_db_finalize(pstStmt);
    if (DM_TRUE == pstOut->bHasExcludedBotUIDs)
    {
      ws__util_wl_resolve_ids_from_uids_db(pstDb, i64ProjID, pstOut);
    }
    else if (pstOut->u32ExcludedBotCount > 0u)
    {
      ws__util_wl_fill_uids_from_ids_db(pstDb, i64ProjID, pstOut);
    }
    return DM_OK;
  }
  dm_db_finalize(pstStmt);
  return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
}

typedef enum ws_util_wl_op
{
  WS_UTIL_WL_OP_SET = 0,
  WS_UTIL_WL_OP_RESOLVE_TO_UIDS = 1,
  WS_UTIL_WL_OP_REMAP_UIDS = 2
} ws_util_wl_op_et;

typedef struct ws_util_wl_set_job
{
  ws_util_wl_op_et eOp;
  int64 i64ProjID;
  int64 i64ExpectedUpdatedAtMs;
  int64 i64NowMs;
  char acProjUID[BF_WS_UID_CAP];
  bf_ws_util_whitelist_st stWl;
  bf_ws_util_whitelist_cb pfDone;
  void *pvUser;
} ws_util_wl_set_job_st;

static int ws__util_wl_set_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_util_wl_set_job_st *pstJ = (ws_util_wl_set_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  bf_jbuf_st stJson;
  int64 i64CurUpd = 0;
  int64 i64NewUpd = 0;
  int iRc = DM_OK;

  iRc = ws__util_wl_lookup_proj_db(pstDb, pstJ->i64ProjID, pstJ->acProjUID, &pstJ->i64ProjID,
                                   pstJ->acProjUID, sizeof(pstJ->acProjUID), &i64CurUpd);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  bf_str_copy(pstJ->stWl.acProjUID, sizeof(pstJ->stWl.acProjUID), pstJ->acProjUID);

  if (WS_UTIL_WL_OP_REMAP_UIDS == pstJ->eOp)
  {
    ws__util_wl_resolve_ids_from_uids_db(pstDb, pstJ->i64ProjID, &pstJ->stWl);
    return DM_OK;
  }
  if (WS_UTIL_WL_OP_RESOLVE_TO_UIDS == pstJ->eOp)
  {
    return ws__util_wl_validate_bots_db(pstDb, pstJ->i64ProjID, &pstJ->stWl);
  }

  if ((pstJ->i64ExpectedUpdatedAtMs > 0) && (i64CurUpd != pstJ->i64ExpectedUpdatedAtMs))
  {
    return DM_BUSY;
  }
  iRc = ws__util_wl_validate_bots_db(pstDb, pstJ->i64ProjID, &pstJ->stWl);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  i64NewUpd = (pstJ->i64NowMs > i64CurUpd) ? pstJ->i64NowMs : (i64CurUpd + 1);
  pstJ->stWl.i64UpdatedAtMs = i64NewUpd;

  iRc = bf_jbuf_init(&stJson, 256u, DM_MEM_TAG_SCENARIO);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = ws__util_wl_to_json(&pstJ->stWl, &stJson);
  if (DM_OK != iRc)
  {
    bf_jbuf_fini(&stJson);
    return iRc;
  }

  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO proj_ui_pref(proj_uid, home_modules_json, updated_ms, util_whitelist_json, "
      "util_whitelist_updated_ms) VALUES(?1, ?2, ?3, ?4, ?5) "
      "ON CONFLICT(proj_uid) DO UPDATE SET "
      "util_whitelist_json=excluded.util_whitelist_json, "
      "util_whitelist_updated_ms=excluded.util_whitelist_updated_ms, "
      "updated_ms=MAX(proj_ui_pref.updated_ms, excluded.updated_ms);",
      &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, pstJ->acProjUID, -1);
    (void)dm_db_bind_text(pstStmt, 2, BF_WS_DEFAULT_HOME_MODULES, -1);
    (void)dm_db_bind_int64(pstStmt, 3, i64NewUpd);
    (void)dm_db_bind_text(pstStmt, 4, (NULL != stJson.pcBuf) ? stJson.pcBuf : "{}", -1);
    (void)dm_db_bind_int64(pstStmt, 5, i64NewUpd);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  bf_jbuf_fini(&stJson);
  return iRc;
}

static void ws__util_wl_set_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_util_wl_set_job_st *pstJ = (ws_util_wl_set_job_st *)pvUser;

  if ((WS_UTIL_WL_OP_SET == pstJ->eOp) && (DM_OK == iRc) && ('\0' != pstJ->acProjUID[0]))
  {
    (void)sync_notify_change("proj", pstJ->acProjUID, NULL);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->i64ProjID, &pstJ->stWl, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

static int ws__util_wl_submit(dm_in ws_util_wl_op_et eOp, dm_in int64 i64ProjID,
                              dm_in const char *pcProjUIDOpt,
                              dm_in const bf_ws_util_whitelist_st *pstIn,
                              dm_in int64 i64ExpectedUpdatedAtMs,
                              dm_in bf_ws_util_whitelist_cb pfDone, dm_io void *pvUser)
{
  ws_util_wl_set_job_st *pstJ = NULL;
  bool_t bHasUid = ((NULL != pcProjUIDOpt) && ('\0' != pcProjUIDOpt[0])) ? DM_TRUE : DM_FALSE;
  int iRc = DM_OK;

  if (((i64ProjID <= 0) && (DM_FALSE == bHasUid)) || (NULL == pstIn) ||
      (i64ExpectedUpdatedAtMs < 0))
  {
    return DM_INVALID;
  }
  pstJ = (ws_util_wl_set_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->eOp = eOp;
  pstJ->i64ProjID = i64ProjID;
  if (DM_TRUE == bHasUid)
  {
    bf_str_copy(pstJ->acProjUID, sizeof(pstJ->acProjUID), pcProjUIDOpt);
  }
  pstJ->i64ExpectedUpdatedAtMs = i64ExpectedUpdatedAtMs;
  pstJ->i64NowMs = bf_now_utc_ms();
  ws__util_wl_normalize(pstIn, &pstJ->stWl);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(ws__util_wl_set_db_job, ws__util_wl_set_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_ws_util_whitelist_set_ex(dm_in int64 i64ProjID, dm_in const char *pcProjUIDOpt,
                                dm_in const bf_ws_util_whitelist_st *pstIn,
                                dm_in int64 i64ExpectedUpdatedAtMs,
                                dm_in bf_ws_util_whitelist_cb pfDone, dm_io void *pvUser)
{
  return ws__util_wl_submit(WS_UTIL_WL_OP_SET, i64ProjID, pcProjUIDOpt, pstIn,
                            i64ExpectedUpdatedAtMs, pfDone, pvUser);
}

int bf_ws_util_whitelist_set(dm_in int64 i64ProjID, dm_in const bf_ws_util_whitelist_st *pstIn,
                             dm_in int64 i64ExpectedUpdatedAtMs,
                             dm_in bf_ws_util_whitelist_cb pfDone, dm_io void *pvUser)
{
  return bf_ws_util_whitelist_set_ex(i64ProjID, NULL, pstIn, i64ExpectedUpdatedAtMs, pfDone,
                                     pvUser);
}

int bf_ws_util_whitelist_resolve_to_uids_async(dm_in int64 i64ProjID,
                                               dm_in const char *pcProjUIDOpt,
                                               dm_in const bf_ws_util_whitelist_st *pstIn,
                                               dm_in bf_ws_util_whitelist_cb pfDone,
                                               dm_io void *pvUser)
{
  return ws__util_wl_submit(WS_UTIL_WL_OP_RESOLVE_TO_UIDS, i64ProjID, pcProjUIDOpt, pstIn, 0,
                            pfDone, pvUser);
}

int bf_ws_util_whitelist_remap_uids_async(dm_in int64 i64LocalProjID,
                                          dm_in const char *pcProjUIDOpt,
                                          dm_in const bf_ws_util_whitelist_st *pstUidsIn,
                                          dm_in bf_ws_util_whitelist_cb pfDone, dm_io void *pvUser)
{
  return ws__util_wl_submit(WS_UTIL_WL_OP_REMAP_UIDS, i64LocalProjID, pcProjUIDOpt, pstUidsIn, 0,
                            pfDone, pvUser);
}
