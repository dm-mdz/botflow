/**
 ******************************************************************************
 * @file    bf_biz_workspace_botdir.c
 * @brief   B1 Bot 级按设备独立工作目录表（ws_bot_work_dir，严格本地隔离不入同步）、
 *          热读内存镜像、及启动迁移/缓存预载辅助（BF-539）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.workspace"

#include "bf_biz_workspace_priv.h"

#include <stdio.h>
#include <string.h>

static const char g_acWsBotDirDdl[] = "CREATE TABLE IF NOT EXISTS ws_bot_work_dir ("
                                      "  bot_uid        TEXT    NOT NULL,"
                                      "  device_id      TEXT    NOT NULL,"
                                      "  local_work_dir TEXT    NOT NULL DEFAULT '',"
                                      "  path_exists    INTEGER NOT NULL DEFAULT 0,"
                                      "  updated_ms     INTEGER NOT NULL DEFAULT 0,"
                                      "  PRIMARY KEY (bot_uid, device_id)"
                                      ");"
                                      "CREATE INDEX IF NOT EXISTS idx_ws_bot_work_dir_dev"
                                      "  ON ws_bot_work_dir (device_id, bot_uid);";

/* ======================== 启动迁移与缓存预载（自 workspace.c 迁出） ======================== */

static void ws__migrate_legacy_dev_local_init(dm_in dm_db_st *pstDb)
{
  const char *pcDev = g_stWsMgr.acLocalDeviceID;
  dm_stmt_st *pstS = NULL;

  if ((NULL == pstDb) || ('\0' == pcDev[0]) || (0 == strcmp(pcDev, "dev_local")) ||
      (0 == strcmp(pcDev, "local")))
  {
    return;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "UPDATE OR IGNORE dev_proj_workspace SET device_id=?1 "
                          "WHERE device_id='dev_local';",
                          &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcDev, -1);
    (void)dm_db_step(pstS);
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK ==
      dm_db_prep(pstDb, "DELETE FROM dev_proj_workspace WHERE device_id='dev_local';", &pstS))
  {
    (void)dm_db_step(pstS);
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "UPDATE OR IGNORE bot_extra_dir SET device_id=?1 "
                          "WHERE device_id='dev_local';",
                          &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcDev, -1);
    (void)dm_db_step(pstS);
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb, "DELETE FROM bot_extra_dir WHERE device_id='dev_local';", &pstS))
  {
    (void)dm_db_step(pstS);
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "UPDATE OR IGNORE ws_bot_work_dir SET device_id=?1 "
                          "WHERE device_id='dev_local';",
                          &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcDev, -1);
    (void)dm_db_step(pstS);
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb, "DELETE FROM ws_bot_work_dir WHERE device_id='dev_local';", &pstS))
  {
    (void)dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
}

void ws__cache_botdir_upsert(dm_in const char *pcBotUID, dm_in int64 i64BotID,
                             dm_in const char *pcDeviceID, dm_in const char *pcDir,
                             dm_in bool_t bExists)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;

  if ((NULL == pcBotUID) || ('\0' == pcBotUID[0]) || (NULL == pcDeviceID) ||
      ('\0' == pcDeviceID[0]))
  {
    return;
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < BF_WS__CACHE_BOT_DIR_MAX; u32I++)
  {
    bf__ws_bot_dir_cache_ent_st *pstE = &g_stWsMgr.astBotDirCache[u32I];
    if ((DM_TRUE == pstE->bUsed) && (0 == strcmp(pstE->acBotUID, pcBotUID)) &&
        (0 == strcmp(pstE->acDeviceID, pcDeviceID)))
    {
      if ((NULL == pcDir) || ('\0' == pcDir[0]))
      {
        memset(pstE, 0, sizeof(*pstE));
      }
      else
      {
        if (i64BotID > 0)
        {
          pstE->i64BotID = i64BotID;
        }
        bf_str_copy(pstE->acLocalWorkDir, sizeof(pstE->acLocalWorkDir), pcDir);
        pstE->bPathExists = bExists;
      }
      if (DM_TRUE == g_stWsMgr.bCacheMuInited)
      {
        dm_mutex_unlock(&g_stWsMgr.stCacheMu);
      }
      return;
    }
    if ((DM_FALSE == pstE->bUsed) && (i32Free < 0))
    {
      i32Free = (int32)u32I;
    }
  }
  if ((i32Free >= 0) && (NULL != pcDir) && ('\0' != pcDir[0]))
  {
    bf__ws_bot_dir_cache_ent_st *pstE = &g_stWsMgr.astBotDirCache[i32Free];
    memset(pstE, 0, sizeof(*pstE));
    pstE->bUsed = DM_TRUE;
    pstE->i64BotID = i64BotID;
    bf_str_copy(pstE->acBotUID, sizeof(pstE->acBotUID), pcBotUID);
    bf_str_copy(pstE->acDeviceID, sizeof(pstE->acDeviceID), pcDeviceID);
    bf_str_copy(pstE->acLocalWorkDir, sizeof(pstE->acLocalWorkDir), pcDir);
    pstE->bPathExists = bExists;
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
}

static void ws__preload_botdirs_init(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(pstDb,
                       "SELECT w.bot_uid, w.device_id, w.local_work_dir, w.path_exists, "
                       "COALESCE(b.id, 0) FROM ws_bot_work_dir w "
                       "LEFT JOIN chat_bot b ON b.bot_uid = w.bot_uid "
                       "WHERE NOT (COALESCE(b.ephemeral, 0) = 1 "
                       "  AND COALESCE(b.retired_ms, 0) > 0);",
                       &pstStmt);
  if (DM_OK != iRc)
  {
    /* Level 2: v7 首次升级尚未执行 Migration #8（尚无 ephemeral/retired_ms 列），保留 b.id */
    iRc = dm_db_prep(pstDb,
                     "SELECT w.bot_uid, w.device_id, w.local_work_dir, w.path_exists, "
                     "COALESCE(b.id, 0) FROM ws_bot_work_dir w "
                     "LEFT JOIN chat_bot b ON b.bot_uid = w.bot_uid;",
                     &pstStmt);
  }
  if (DM_OK != iRc)
  {
    /* Level 3: 全新空库 chat_bot 尚未建表 */
    iRc = dm_db_prep(
        pstDb, "SELECT bot_uid, device_id, local_work_dir, path_exists, 0 FROM ws_bot_work_dir;",
        &pstStmt);
  }
  if (DM_OK == iRc)
  {
    while (DM_DB_ROW == dm_db_step(pstStmt))
    {
      const char *pcUid = dm_db_col_text(pstStmt, 0);
      const char *pcDev = dm_db_col_text(pstStmt, 1);
      const char *pcDir = dm_db_col_text(pstStmt, 2);
      bool_t bEx = (0 != dm_db_col_int(pstStmt, 3)) ? DM_TRUE : DM_FALSE;
      int64 i64BotID = dm_db_col_int64(pstStmt, 4);
      ws__cache_botdir_upsert(pcUid, i64BotID, pcDev, pcDir, bEx);
    }
    dm_db_finalize(pstStmt);
  }
}

void bf_ws_bot_work_dir_evict_cache(dm_in const char *pcBotUID, dm_in const char *pcDeviceIDOpt)
{
  uint32 u32I = 0u;
  bool_t bMatchAll = ((NULL == pcDeviceIDOpt) || ('\0' == pcDeviceIDOpt[0])) ? DM_TRUE : DM_FALSE;

  if ((NULL == pcBotUID) || ('\0' == pcBotUID[0]))
  {
    return;
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < BF_WS__CACHE_BOT_DIR_MAX; u32I++)
  {
    bf__ws_bot_dir_cache_ent_st *pstE = &g_stWsMgr.astBotDirCache[u32I];
    if ((DM_TRUE == pstE->bUsed) && (0 == strcmp(pstE->acBotUID, pcBotUID)) &&
        ((DM_TRUE == bMatchAll) || (0 == strcmp(pstE->acDeviceID, pcDeviceIDOpt))))
    {
      memset(pstE, 0, sizeof(*pstE));
    }
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
}

int ws__init_migrate_and_preload(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if (NULL == pstDb)
  {
    return DM_OK;
  }
  iRc = dm_db_exec(pstDb, g_acWsBotDirDdl);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  ws__migrate_legacy_dev_local_init(pstDb);

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT proj_uid, device_id, local_work_dir, path_exists "
                          "FROM dev_proj_workspace;",
                          &pstStmt))
  {
    while (DM_DB_ROW == dm_db_step(pstStmt))
    {
      ws__cache_ws_upsert(dm_db_col_text(pstStmt, 0), dm_db_col_text(pstStmt, 1),
                          dm_db_col_text(pstStmt, 2),
                          (0 != dm_db_col_int(pstStmt, 3)) ? DM_TRUE : DM_FALSE);
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT bot_id, device_id, dir_path, sort_order FROM bot_extra_dir "
                          "ORDER BY bot_id ASC, device_id ASC, sort_order ASC, id ASC;",
                          &pstStmt))
  {
    uint32 u32Idx = 0u;
    while ((DM_DB_ROW == dm_db_step(pstStmt)) && (u32Idx < BF_WS__CACHE_EXTRA_MAX))
    {
      bf__ws_extra_cache_ent_st *pstE = &g_stWsMgr.astExtraCache[u32Idx++];
      memset(pstE, 0, sizeof(*pstE));
      pstE->bUsed = DM_TRUE;
      pstE->i64BotID = dm_db_col_int64(pstStmt, 0);
      bf_str_copy(pstE->acDeviceID, sizeof(pstE->acDeviceID), dm_db_col_text(pstStmt, 1));
      bf_str_copy(pstE->acDirPath, sizeof(pstE->acDirPath), dm_db_col_text(pstStmt, 2));
      pstE->i32SortOrder = dm_db_col_int(pstStmt, 3);
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT id, manager_bot_id, proj_uid, "
                          "COALESCE(allowed_exec_devices_json, '') FROM chat_proj;",
                          &pstStmt))
  {
    while (DM_DB_ROW == dm_db_step(pstStmt))
    {
      int64 i64Pid = dm_db_col_int64(pstStmt, 0);
      int64 i64Mgr = dm_db_col_int64(pstStmt, 1);
      const char *pcPuid = dm_db_col_text(pstStmt, 2);
      const char *pcAllow = dm_db_col_text(pstStmt, 3);
      if (i64Mgr > 0)
      {
        ws__cache_mgr_upsert(i64Pid, i64Mgr);
      }
      ws__cache_proj_uid_upsert(i64Pid, pcPuid);
      ws__cache_exec_devs_upsert(i64Pid, pcAllow);
    }
    dm_db_finalize(pstStmt);
  }
  ws__preload_botdirs_init(pstDb);
  return DM_OK;
}

void ws__cache_proj_uid_upsert(dm_in int64 i64ProjID, dm_in const char *pcProjUID)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;

  if ((i64ProjID <= 0) || (NULL == pcProjUID) || ('\0' == pcProjUID[0]))
  {
    return;
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < BF_WS__CACHE_WS_MAX; u32I++)
  {
    bf__ws_proj_uid_ent_st *pstE = &g_stWsMgr.astProjUidCache[u32I];
    if ((DM_TRUE == pstE->bUsed) &&
        ((pstE->i64ProjID == i64ProjID) || (0 == strcmp(pstE->acProjUID, pcProjUID))))
    {
      pstE->i64ProjID = i64ProjID;
      bf_str_copy(pstE->acProjUID, sizeof(pstE->acProjUID), pcProjUID);
      if (DM_TRUE == g_stWsMgr.bCacheMuInited)
      {
        dm_mutex_unlock(&g_stWsMgr.stCacheMu);
      }
      return;
    }
    if ((DM_FALSE == pstE->bUsed) && (i32Free < 0))
    {
      i32Free = (int32)u32I;
    }
  }
  if (i32Free >= 0)
  {
    bf__ws_proj_uid_ent_st *pstE = &g_stWsMgr.astProjUidCache[i32Free];
    memset(pstE, 0, sizeof(*pstE));
    pstE->bUsed = DM_TRUE;
    pstE->i64ProjID = i64ProjID;
    bf_str_copy(pstE->acProjUID, sizeof(pstE->acProjUID), pcProjUID);
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
}

void ws__cache_proj_uid_remove(dm_in int64 i64ProjID)
{
  uint32 u32I = 0u;

  if (i64ProjID <= 0)
  {
    return;
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < BF_WS__CACHE_WS_MAX; u32I++)
  {
    bf__ws_proj_uid_ent_st *pstE = &g_stWsMgr.astProjUidCache[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64ProjID == i64ProjID))
    {
      memset(pstE, 0, sizeof(*pstE));
      break;
    }
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
}

void ws__cache_proj_uid_remove_uid(dm_in const char *pcProjUID)
{
  uint32 u32I = 0u;

  if ((NULL == pcProjUID) || ('\0' == pcProjUID[0]))
  {
    return;
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < BF_WS__CACHE_WS_MAX; u32I++)
  {
    bf__ws_proj_uid_ent_st *pstE = &g_stWsMgr.astProjUidCache[u32I];
    if ((DM_TRUE == pstE->bUsed) && (0 == strcmp(pstE->acProjUID, pcProjUID)))
    {
      memset(pstE, 0, sizeof(*pstE));
      break;
    }
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
}

bool_t bf_ws_proj_get_uid_cached(dm_in int64 i64ProjID, dm_out char *pcUidOut, dm_in size_t uCap)
{
  uint32 u32I = 0u;
  bool_t bHit = DM_FALSE;

  if ((i64ProjID <= 0) || (NULL == pcUidOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcUidOut[0] = '\0';
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < BF_WS__CACHE_WS_MAX; u32I++)
  {
    const bf__ws_proj_uid_ent_st *pstE = &g_stWsMgr.astProjUidCache[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64ProjID == i64ProjID) && ('\0' != pstE->acProjUID[0]))
    {
      bf_str_copy(pcUidOut, uCap, pstE->acProjUID);
      bHit = DM_TRUE;
      break;
    }
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
  return bHit;
}

int64 bf_ws_proj_find_id_by_uid_cached(dm_in const char *pcProjUID)
{
  uint32 u32I = 0u;
  int64 i64ID = 0;

  if ((NULL == pcProjUID) || ('\0' == pcProjUID[0]))
  {
    return 0;
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < BF_WS__CACHE_WS_MAX; u32I++)
  {
    const bf__ws_proj_uid_ent_st *pstE = &g_stWsMgr.astProjUidCache[u32I];
    if ((DM_TRUE == pstE->bUsed) && (0 == strcmp(pstE->acProjUID, pcProjUID)))
    {
      i64ID = pstE->i64ProjID;
      break;
    }
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
  return i64ID;
}

/* ======================== 主线程同步查询（0 DB 阻塞） ======================== */

int bf_ws_resolve_bot_dir(dm_in const char *pcBotUID, dm_in const char *pcDeviceID,
                          dm_out char *pcPath, dm_in size_t uCap, dm_out bool_t *pbExists)
{
  const char *pcDev = ws__effective_dev(pcDeviceID);
  uint32 u32I = 0u;
  int iRc = DM_NOT_FOUND;

  if ((NULL == pcBotUID) || ('\0' == pcBotUID[0]) || (NULL == pcPath) || (0u == uCap))
  {
    return DM_INVALID;
  }
  pcPath[0] = '\0';
  if (NULL != pbExists)
  {
    *pbExists = DM_FALSE;
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < BF_WS__CACHE_BOT_DIR_MAX; u32I++)
  {
    const bf__ws_bot_dir_cache_ent_st *pstE = &g_stWsMgr.astBotDirCache[u32I];
    if ((DM_TRUE == pstE->bUsed) && (0 == strcmp(pstE->acBotUID, pcBotUID)) &&
        (0 == strcmp(pstE->acDeviceID, pcDev)))
    {
      bf_str_copy(pcPath, uCap, pstE->acLocalWorkDir);
      if (NULL != pbExists)
      {
        *pbExists = pstE->bPathExists;
      }
      iRc = DM_OK;
      break;
    }
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
  return iRc;
}

int ws__botdir_resolve_by_id(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                             dm_out char *pcPath, dm_in size_t uCap, dm_out bool_t *pbExists)
{
  const char *pcDev = ws__effective_dev(pcDeviceID);
  char acBotUID[BF_WS_UID_CAP];
  uint32 u32I = 0u;

  if ((i64BotID <= 0) || (NULL == pcPath) || (0u == uCap))
  {
    return DM_INVALID;
  }
  acBotUID[0] = '\0';
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < BF_WS__CACHE_BOT_DIR_MAX; u32I++)
  {
    const bf__ws_bot_dir_cache_ent_st *pstE = &g_stWsMgr.astBotDirCache[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64BotID == i64BotID) &&
        (0 == strcmp(pstE->acDeviceID, pcDev)))
    {
      bf_str_copy(acBotUID, sizeof(acBotUID), pstE->acBotUID);
      break;
    }
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
  if ('\0' == acBotUID[0])
  {
    return DM_NOT_FOUND;
  }
  return bf_ws_resolve_bot_dir(acBotUID, pcDev, pcPath, uCap, pbExists);
}

/* ======================== 异步 CRUD（绝不入 M3 跨机同步） ======================== */

static bf_ws_bot_dir_changed_fn g_pfBotDirObserver = NULL;
static void *g_pvBotDirObserverUser = NULL;

void bf_ws_bot_dir_set_observer(dm_in bf_ws_bot_dir_changed_fn pfCb, dm_io void *pvUser)
{
  g_pfBotDirObserver = pfCb;
  g_pvBotDirObserverUser = pvUser;
}

typedef struct ws_bot_dir_job
{
  bool_t bIsSet;
  int64 i64BotID;
  bf_ws_bot_dir_st stData;
  bf_ws_bot_dir_cb pfDone;
  void *pvUser;
} ws_bot_dir_job_st;

static int64 ws__botdir_lookup_id_db(dm_in dm_db_st *pstDb, dm_in const char *pcBotUID)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64BotID = 0;

  if ((NULL == pstDb) || (NULL == pcBotUID) || ('\0' == pcBotUID[0]))
  {
    return 0;
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT id FROM chat_bot WHERE bot_uid=?1;", &pstStmt))
  {
    (void)dm_db_bind_text(pstStmt, 1, pcBotUID, -1);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      i64BotID = dm_db_col_int64(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
  }
  return i64BotID;
}

static int ws__botdir_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_bot_dir_job_st *pstJ = (ws_bot_dir_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  pstJ->i64BotID = ws__botdir_lookup_id_db(pstDb, pstJ->stData.acBotUID);
  if (DM_FALSE == pstJ->bIsSet)
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT local_work_dir, path_exists, updated_ms "
                     "FROM ws_bot_work_dir WHERE bot_uid=?1 AND device_id=?2;",
                     &pstStmt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_text(pstStmt, 1, pstJ->stData.acBotUID, -1);
    (void)dm_db_bind_text(pstStmt, 2, pstJ->stData.acDeviceID, -1);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      bf_str_copy(pstJ->stData.acLocalWorkDir, sizeof(pstJ->stData.acLocalWorkDir),
                  dm_db_col_text(pstStmt, 0));
      pstJ->stData.bPathExists = (0 != dm_db_col_int(pstStmt, 1)) ? DM_TRUE : DM_FALSE;
      pstJ->stData.i64UpdatedMs = dm_db_col_int64(pstStmt, 2);
    }
    dm_db_finalize(pstStmt);
    return DM_OK;
  }

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_TRUE == pstJ->stData.bCleared)
  {
    iRc = dm_db_prep(pstDb, "DELETE FROM ws_bot_work_dir WHERE bot_uid=?1 AND device_id=?2;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->stData.acBotUID, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->stData.acDeviceID, -1);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "INSERT OR REPLACE INTO ws_bot_work_dir("
                     "bot_uid, device_id, local_work_dir, path_exists, updated_ms) "
                     "VALUES(?1, ?2, ?3, ?4, ?5);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->stData.acBotUID, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->stData.acDeviceID, -1);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->stData.acLocalWorkDir, -1);
      (void)dm_db_bind_int(pstStmt, 4, (DM_TRUE == pstJ->stData.bPathExists) ? 1 : 0);
      (void)dm_db_bind_int64(pstStmt, 5, pstJ->stData.i64UpdatedMs);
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

static void ws__botdir_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_bot_dir_job_st *pstJ = (ws_bot_dir_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    if (DM_TRUE == pstJ->bIsSet)
    {
      const char *pcEffDir = (DM_TRUE == pstJ->stData.bCleared) ? "" : pstJ->stData.acLocalWorkDir;
      ws__cache_botdir_upsert(pstJ->stData.acBotUID, pstJ->i64BotID, pstJ->stData.acDeviceID,
                              pcEffDir, pstJ->stData.bPathExists);
      if ((NULL != g_pfBotDirObserver) && (pstJ->i64BotID > 0))
      {
        g_pfBotDirObserver(pstJ->i64BotID, pstJ->stData.acBotUID, pstJ->stData.acDeviceID, pcEffDir,
                           g_pvBotDirObserverUser);
      }
    }
    else if ('\0' != pstJ->stData.acLocalWorkDir[0])
    {
      ws__cache_botdir_upsert(pstJ->stData.acBotUID, pstJ->i64BotID, pstJ->stData.acDeviceID,
                              pstJ->stData.acLocalWorkDir, pstJ->stData.bPathExists);
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stData, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_ws_bot_work_dir_get(dm_in const char *pcBotUID, dm_in const char *pcDeviceID,
                           dm_in bf_ws_bot_dir_cb pfDone, dm_io void *pvUser)
{
  ws_bot_dir_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pcBotUID) || ('\0' == pcBotUID[0]))
  {
    return DM_INVALID;
  }
  pstJ = (ws_bot_dir_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->bIsSet = DM_FALSE;
  bf_str_copy(pstJ->stData.acBotUID, sizeof(pstJ->stData.acBotUID), pcBotUID);
  bf_str_copy(pstJ->stData.acDeviceID, sizeof(pstJ->stData.acDeviceID),
              ws__effective_dev(pcDeviceID));
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(ws__botdir_db_job, ws__botdir_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_ws_bot_work_dir_set(dm_in const char *pcBotUID, dm_in const char *pcDeviceID,
                           dm_in const char *pcTargetOs, dm_in const char *pcLocalWorkDir,
                           dm_in bf_ws_bot_dir_cb pfDone, dm_io void *pvUser)
{
  ws_bot_dir_job_st *pstJ = NULL;
  bf_ws_check_res_st stChk;
  int iRc = DM_OK;

  if ((NULL == pcBotUID) || ('\0' == pcBotUID[0]))
  {
    return DM_INVALID;
  }
  if (DM_TRUE == ws__is_mobile_os(pcTargetOs))
  {
    return DM_PERM;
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

  pstJ = (ws_bot_dir_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->bIsSet = DM_TRUE;
  bf_str_copy(pstJ->stData.acBotUID, sizeof(pstJ->stData.acBotUID), pcBotUID);
  bf_str_copy(pstJ->stData.acDeviceID, sizeof(pstJ->stData.acDeviceID),
              ws__effective_dev(pcDeviceID));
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

  iRc = dm_db_submit(ws__botdir_db_job, ws__botdir_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== BF-620 ANOM-11 项目 allowed_exec_devices 缓存与硬锁
 * ======================== */

static bool_t ws__eval_exec_dev_allowlist(dm_in const char *pcAllowedJson,
                                          dm_in const char *pcDeviceID)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  size_t uLen = 0u;
  uint32 u32I = 0u;
  int iErr = DM_OK;
  bool_t bHasAny = DM_FALSE;
  bool_t bMatch = DM_FALSE;

  if ((NULL == pcAllowedJson) || ('\0' == pcAllowedJson[0]))
  {
    return DM_TRUE;
  }
  uLen = strlen(pcAllowedJson);
  pstDoc = dm_json_read(pcAllowedJson, uLen, 4096u, &iErr);
  if (NULL == pstDoc)
  {
    return DM_TRUE;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  if (NULL == pstRoot)
  {
    dm_json_doc_free(pstDoc);
    return DM_TRUE;
  }
  for (u32I = 0u; u32I < 64u; u32I++)
  {
    char acPtr[16];
    const char *pcVal = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/%u", (unsigned)u32I);
    pcVal = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcVal)
    {
      break;
    }
    if ('\0' != pcVal[0])
    {
      bHasAny = DM_TRUE;
      if (0 == strcmp(pcVal, pcDeviceID))
      {
        bMatch = DM_TRUE;
        break;
      }
    }
  }
  dm_json_doc_free(pstDoc);
  return (DM_TRUE == bHasAny) ? bMatch : DM_TRUE;
}

void ws__cache_exec_devs_upsert(dm_in int64 i64ProjID, dm_in const char *pcAllowedJson)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;

  if (i64ProjID <= 0)
  {
    return;
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(g_stWsMgr.astExecDevCache); u32I++)
  {
    bf__ws_exec_dev_cache_ent_st *pstE = &g_stWsMgr.astExecDevCache[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64ProjID == i64ProjID))
    {
      bf_str_copy(pstE->acAllowedJson, sizeof(pstE->acAllowedJson),
                  (NULL != pcAllowedJson) ? pcAllowedJson : "");
      if (DM_TRUE == g_stWsMgr.bCacheMuInited)
      {
        dm_mutex_unlock(&g_stWsMgr.stCacheMu);
      }
      return;
    }
    if ((DM_FALSE == pstE->bUsed) && (i32Free < 0))
    {
      i32Free = (int32)u32I;
    }
  }
  if (i32Free >= 0)
  {
    bf__ws_exec_dev_cache_ent_st *pstE = &g_stWsMgr.astExecDevCache[i32Free];
    memset(pstE, 0, sizeof(*pstE));
    pstE->bUsed = DM_TRUE;
    pstE->i64ProjID = i64ProjID;
    bf_str_copy(pstE->acAllowedJson, sizeof(pstE->acAllowedJson),
                (NULL != pcAllowedJson) ? pcAllowedJson : "");
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
}

void ws__cache_exec_devs_remove(dm_in int64 i64ProjID)
{
  uint32 u32I = 0u;
  if (i64ProjID <= 0)
  {
    return;
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(g_stWsMgr.astExecDevCache); u32I++)
  {
    if ((DM_TRUE == g_stWsMgr.astExecDevCache[u32I].bUsed) &&
        (g_stWsMgr.astExecDevCache[u32I].i64ProjID == i64ProjID))
    {
      memset(&g_stWsMgr.astExecDevCache[u32I], 0, sizeof(g_stWsMgr.astExecDevCache[u32I]));
      break;
    }
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
}

bool_t bf_ws_is_proj_exec_dev_allowed_db(dm_in dm_db_st *pstDbOpt, dm_in int64 i64ProjID,
                                         dm_in const char *pcDeviceID)
{
  char acAllowed[512];
  bool_t bFound = DM_FALSE;
  uint32 u32I = 0u;

  if ((i64ProjID <= 0) || (NULL == pcDeviceID) || ('\0' == pcDeviceID[0]))
  {
    return DM_TRUE;
  }
  acAllowed[0] = '\0';
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(g_stWsMgr.astExecDevCache); u32I++)
  {
    const bf__ws_exec_dev_cache_ent_st *pstE = &g_stWsMgr.astExecDevCache[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64ProjID == i64ProjID))
    {
      bf_str_copy(acAllowed, sizeof(acAllowed), pstE->acAllowedJson);
      bFound = DM_TRUE;
      break;
    }
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }

  if ((DM_FALSE == bFound) && (NULL != pstDbOpt))
  {
    dm_stmt_st *pstStmt = NULL;
    if (DM_OK == dm_db_prep(pstDbOpt,
                            "SELECT COALESCE(allowed_exec_devices_json, '') FROM chat_proj "
                            "WHERE id=?1;",
                            &pstStmt))
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        bf_str_copy(acAllowed, sizeof(acAllowed), dm_db_col_text(pstStmt, 0));
        bFound = DM_TRUE;
      }
      dm_db_finalize(pstStmt);
    }
    if (DM_TRUE == bFound)
    {
      ws__cache_exec_devs_upsert(i64ProjID, acAllowed);
    }
  }
  if (DM_FALSE == bFound)
  {
    return DM_TRUE;
  }
  return ws__eval_exec_dev_allowlist(acAllowed, pcDeviceID);
}

int bf_ws_bot_work_dir_get_db(dm_in dm_db_st *pstDb, dm_in const char *pcBotUID,
                              dm_in const char *pcDeviceID, dm_out char *pcDirOut,
                              dm_in size_t uDirCap)
{
  const char *pcDev = NULL;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_NOT_FOUND;

  if ((NULL == pstDb) || (NULL == pcBotUID) || ('\0' == pcBotUID[0]) || (NULL == pcDirOut) ||
      (0u == uDirCap))
  {
    return DM_INVALID;
  }
  pcDirOut[0] = '\0';
  if ((NULL != pcDeviceID) && (0 == strcmp(pcDeviceID, "local")) &&
      ('\0' != g_stWsMgr.acLocalDeviceID[0]))
  {
    pcDev = g_stWsMgr.acLocalDeviceID;
  }
  else
  {
    pcDev = ws__effective_dev(pcDeviceID);
  }
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT local_work_dir FROM ws_bot_work_dir "
                          "WHERE bot_uid=?1 AND device_id=?2 LIMIT 1;",
                          &pstS))
  {
    return DM_NOT_FOUND;
  }
  (void)dm_db_bind_text(pstS, 1, pcBotUID, -1);
  (void)dm_db_bind_text(pstS, 2, pcDev, -1);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcDir = dm_db_col_text(pstS, 0);
    if ((NULL != pcDir) && ('\0' != pcDir[0]))
    {
      bf_str_copy(pcDirOut, uDirCap, pcDir);
      iRc = DM_OK;
    }
  }
  dm_db_finalize(pstS);
  return iRc;
}

static void ws__norm_prefix_slashes(dm_in const char *pcIn, dm_out char *pcOut, dm_in size_t uCap)
{
  size_t uLen = 0u;
  size_t uI = 0u;
  if ((NULL == pcOut) || (0u == uCap))
    return;
  pcOut[0] = '\0';
  if (NULL == pcIn)
    return;
  bf_str_copy(pcOut, uCap, pcIn);
  for (uI = 0u; '\0' != pcOut[uI]; uI++)
    if ('\\' == pcOut[uI])
      pcOut[uI] = '/';
  uLen = strlen(pcOut);
  while ((uLen > 1u) && ('/' == pcOut[uLen - 1u]))
  {
    if ((3u == uLen) && (':' == pcOut[1]))
      break;
    pcOut[--uLen] = '\0';
  }
}

static bool_t ws__mig_table_exists_db(dm_in dm_db_st *pstDb, dm_in const char *pcTable)
{
  dm_stmt_st *pstS = NULL;
  bool_t bExists = DM_FALSE;
  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1;", &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcTable, -1);
    bExists = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
  }
  return bExists;
}

static int ws__rewrite_table_prefix_db(dm_in dm_db_st *pstDb, dm_in const char *pcTable,
                                       dm_in const char *pcCol, dm_in const char *pcOldNorm,
                                       dm_in const char *pcNewNorm)
{
  static const char *const s_apcSubs[] = {"workspaces", "files", "attachments"};
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if (DM_FALSE == ws__mig_table_exists_db(pstDb, pcTable))
    return DM_OK;

  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcSubs); u32I++)
  {
    char acOldSub[BF_WS_PATH_CAP];
    char acNewSub[BF_WS_PATH_CAP];
    char acLike[BF_WS_PATH_CAP];
    char acNewLike[BF_WS_PATH_CAP];
    char acSql[512];
    dm_stmt_st *pstS = NULL;
    int iN1 = snprintf(acOldSub, sizeof(acOldSub), "%s/%s", pcOldNorm, s_apcSubs[u32I]);
    int iN2 = snprintf(acNewSub, sizeof(acNewSub), "%s/%s", pcNewNorm, s_apcSubs[u32I]);
    int iN3 = snprintf(acLike, sizeof(acLike), "%s/%%", acOldSub);
    int iN4 = snprintf(acNewLike, sizeof(acNewLike), "%s/%%", acNewSub);
    if ((iN1 <= 0) || ((size_t)iN1 >= sizeof(acOldSub)) || (iN2 <= 0) ||
        ((size_t)iN2 >= sizeof(acNewSub)) || (iN3 <= 0) || ((size_t)iN3 >= sizeof(acLike)) ||
        (iN4 <= 0) || ((size_t)iN4 >= sizeof(acNewLike)))
      return DM_OVERFLOW;

    (void)snprintf(acSql, sizeof(acSql),
                   "UPDATE %s SET %s = ?1 || substr(replace(%s, '\\', '/'), length(?2) + 1) "
                   "WHERE (replace(%s, '\\', '/') = ?2 OR replace(%s, '\\', '/') LIKE ?3) "
                   "AND replace(%s, '\\', '/') != ?1 AND replace(%s, '\\', '/') NOT LIKE ?4;",
                   pcTable, pcCol, pcCol, pcCol, pcCol, pcCol, pcCol);
    if (DM_OK != (iRc = dm_db_prep(pstDb, acSql, &pstS)))
      return iRc;
    (void)dm_db_bind_text(pstS, 1, acNewSub, -1);
    (void)dm_db_bind_text(pstS, 2, acOldSub, -1);
    (void)dm_db_bind_text(pstS, 3, acLike, -1);
    (void)dm_db_bind_text(pstS, 4, acNewLike, -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
    if ((DM_OK != iRc) && (DM_DB_DONE != iRc))
      return iRc;
    iRc = DM_OK;
  }
  return DM_OK;
}

int bf_ws_rewrite_migrated_paths_db(dm_in dm_db_st *pstDb, dm_in const char *pcOldRoot,
                                    dm_in const char *pcNewAcctDir)
{
  char acOldNorm[BF_WS_PATH_CAP];
  char acNewNorm[BF_WS_PATH_CAP];
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pcOldRoot) || ('\0' == pcOldRoot[0]) || (NULL == pcNewAcctDir) ||
      ('\0' == pcNewAcctDir[0]))
    return DM_INVALID;
  ws__norm_prefix_slashes(pcOldRoot, acOldNorm, sizeof(acOldNorm));
  ws__norm_prefix_slashes(pcNewAcctDir, acNewNorm, sizeof(acNewNorm));
  if (0 == strcmp(acOldNorm, acNewNorm))
    return DM_OK;

  if (DM_OK != (iRc = dm_db_begin(pstDb)))
    return iRc;
  iRc = ws__rewrite_table_prefix_db(pstDb, "dev_proj_workspace", "local_work_dir", acOldNorm,
                                    acNewNorm);
  if (DM_OK == iRc)
    iRc = ws__rewrite_table_prefix_db(pstDb, "ws_bot_work_dir", "local_work_dir", acOldNorm,
                                      acNewNorm);
  if (DM_OK == iRc)
    iRc = ws__rewrite_table_prefix_db(pstDb, "bot_extra_dir", "dir_path", acOldNorm, acNewNorm);
  if (DM_OK == iRc)
    return dm_db_commit(pstDb);
  dm_db_rollback(pstDb);
  return iRc;
}
