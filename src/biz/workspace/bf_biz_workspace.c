/**
 ******************************************************************************
 * @file    bf_biz_workspace.c
 * @brief   B1 项目与工作区管理核心实现（4 表幂等迁移、热读缓存、项目全生命周期、
 *          dev_proj_workspace 按设备隔离映射、bot_extra_dir 目录白名单与 proj_ui_pref）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.workspace"

#include "bf_biz_workspace_priv.h"
#include "common/bf_jbuf.h"

#ifndef BF_CHAT_E_MANAGER_PROTECTED
#define BF_CHAT_E_MANAGER_PROTECTED (-207006)
#endif

#include "../../svc/push/bf_svc_push.h"
#include "../../svc/sync/bf_svc_sync.h"
#include "../../svc/usage/bf_svc_usage_ext.h"

#include <dm/uuid.h>

#include <stdio.h>
#include <string.h>

bf__ws_mgr_st g_stWsMgr;

/* ======================== 4 张独占表 DDL（04 册 §1.2） ======================== */

static const char *const g_apcWsMigSqls[] = {
    "CREATE TABLE IF NOT EXISTS chat_proj ("
    "  id              INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  proj_uid        TEXT    NOT NULL UNIQUE,"
    "  name            TEXT    NOT NULL,"
    "  stage           TEXT    NOT NULL DEFAULT '',"
    "  description     TEXT    NOT NULL DEFAULT '',"
    "  stages_json     TEXT    NOT NULL DEFAULT '[]',"
    "  manager_bot_id  INTEGER NOT NULL DEFAULT 0,"
    "  ext_director    INTEGER NOT NULL DEFAULT 0,"
    "  archived        INTEGER NOT NULL DEFAULT 0,"
    "  sort_order      INTEGER NOT NULL DEFAULT 0,"
    "  created_ms      INTEGER NOT NULL,"
    "  updated_ms      INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_chat_proj_archived_sort"
    "  ON chat_proj (archived, sort_order ASC, id ASC);"
    "CREATE TABLE IF NOT EXISTS dev_proj_workspace ("
    "  proj_uid        TEXT    NOT NULL,"
    "  device_id       TEXT    NOT NULL,"
    "  local_work_dir  TEXT    NOT NULL DEFAULT '',"
    "  repo_remote_url TEXT    NOT NULL DEFAULT '',"
    "  sync_mode       TEXT    NOT NULL DEFAULT 'manual',"
    "  path_exists     INTEGER NOT NULL DEFAULT 0,"
    "  updated_ms      INTEGER NOT NULL,"
    "  PRIMARY KEY (proj_uid, device_id)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_dev_proj_ws_device"
    "  ON dev_proj_workspace (device_id, proj_uid);"
    "CREATE TABLE IF NOT EXISTS bot_extra_dir ("
    "  id              INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  bot_id          INTEGER NOT NULL,"
    "  device_id       TEXT    NOT NULL,"
    "  dir_path        TEXT    NOT NULL,"
    "  sort_order      INTEGER NOT NULL DEFAULT 0,"
    "  created_ms      INTEGER NOT NULL,"
    "  UNIQUE (bot_id, device_id, dir_path)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_bot_extra_dir_bot_dev"
    "  ON bot_extra_dir (bot_id, device_id, sort_order ASC);"
    "CREATE TABLE IF NOT EXISTS proj_ui_pref ("
    "  proj_uid          TEXT    NOT NULL PRIMARY KEY,"
    "  home_modules_json TEXT    NOT NULL DEFAULT "
    "'[\"stages\",\"active-bots\",\"bot-strip\",\"task-board\"]',"
    "  updated_ms        INTEGER NOT NULL"
    ");"};

/* ======================== 通用基础工具 ======================== */

size_t ws__trim_copy(dm_out char *pcDst, dm_in size_t uCap, dm_in const char *pcSrc)
{
  size_t uStart = 0u;
  size_t uEnd = 0u;
  size_t uLen = 0u;

  if ((NULL == pcDst) || (0u == uCap))
  {
    return 0u;
  }
  pcDst[0] = '\0';
  if (NULL == pcSrc)
  {
    return 0u;
  }
  uEnd = strlen(pcSrc);
  while ((uStart < uEnd) && ((' ' == pcSrc[uStart]) || ('\t' == pcSrc[uStart]) ||
                             ('\r' == pcSrc[uStart]) || ('\n' == pcSrc[uStart])))
  {
    uStart++;
  }
  while ((uEnd > uStart) && ((' ' == pcSrc[uEnd - 1u]) || ('\t' == pcSrc[uEnd - 1u]) ||
                             ('\r' == pcSrc[uEnd - 1u]) || ('\n' == pcSrc[uEnd - 1u])))
  {
    uEnd--;
  }
  uLen = uEnd - uStart;
  if (uLen >= uCap)
  {
    uLen = uCap - 1u;
  }
  if (uLen > 0u)
  {
    memcpy(pcDst, pcSrc + uStart, uLen);
  }
  pcDst[uLen] = '\0';
  return uLen;
}

void ws__gen_uuid_v4(dm_out char *pcOut, dm_in size_t uCap)
{
  (void)dm_uuid_v4(pcOut, uCap);
}

static bool_t ws__vendor_valid(dm_in const char *pcVendor)
{
  const bf_cat_vendor_st *pstV = NULL;

  if ((NULL == pcVendor) || ('\0' == pcVendor[0]))
  {
    return DM_TRUE;
  }
  if (DM_OK == catalog_vendor_find(pcVendor, &pstV))
  {
    return DM_TRUE;
  }
  return ((0 == strcmp(pcVendor, "agy")) || (0 == strcmp(pcVendor, "claude")) ||
          (0 == strcmp(pcVendor, "codex")) || (0 == strcmp(pcVendor, "deepseek")))
             ? DM_TRUE
             : DM_FALSE;
}

const char *ws__effective_dev(dm_in const char *pcDeviceID)
{
  if ((NULL != pcDeviceID) && ('\0' != pcDeviceID[0]))
  {
    return pcDeviceID;
  }
  return ('\0' != g_stWsMgr.acLocalDeviceID[0]) ? g_stWsMgr.acLocalDeviceID : "local";
}

/* ======================== 内存热读缓存（主线程同步查询 O(1)） ======================== */

void ws__cache_ws_upsert(dm_in const char *pcProjUID, dm_in const char *pcDeviceID,
                         dm_in const char *pcDir, dm_in bool_t bExists)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;

  if ((NULL == pcProjUID) || ('\0' == pcProjUID[0]) || (NULL == pcDeviceID) ||
      ('\0' == pcDeviceID[0]))
  {
    return;
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < BF_WS__CACHE_WS_MAX; u32I++)
  {
    bf__ws_dir_cache_ent_st *pstE = &g_stWsMgr.astWsCache[u32I];
    if (DM_TRUE == pstE->bUsed)
    {
      if ((0 == strcmp(pstE->acProjUID, pcProjUID)) && (0 == strcmp(pstE->acDeviceID, pcDeviceID)))
      {
        if ((NULL == pcDir) || ('\0' == pcDir[0]))
        {
          memset(pstE, 0, sizeof(*pstE));
        }
        else
        {
          bf_str_copy(pstE->acLocalWorkDir, sizeof(pstE->acLocalWorkDir), pcDir);
          pstE->bPathExists = bExists;
        }
        if (DM_TRUE == g_stWsMgr.bCacheMuInited)
        {
          dm_mutex_unlock(&g_stWsMgr.stCacheMu);
        }
        return;
      }
    }
    else if (i32Free < 0)
    {
      i32Free = (int32)u32I;
    }
  }
  if ((i32Free >= 0) && (NULL != pcDir) && ('\0' != pcDir[0]))
  {
    bf__ws_dir_cache_ent_st *pstE = &g_stWsMgr.astWsCache[i32Free];
    memset(pstE, 0, sizeof(*pstE));
    pstE->bUsed = DM_TRUE;
    bf_str_copy(pstE->acProjUID, sizeof(pstE->acProjUID), pcProjUID);
    bf_str_copy(pstE->acDeviceID, sizeof(pstE->acDeviceID), pcDeviceID);
    bf_str_copy(pstE->acLocalWorkDir, sizeof(pstE->acLocalWorkDir), pcDir);
    pstE->bPathExists = bExists;
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
}

void ws__cache_ws_remove_proj(dm_in const char *pcProjUID)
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
    if ((DM_TRUE == g_stWsMgr.astWsCache[u32I].bUsed) &&
        (0 == strcmp(g_stWsMgr.astWsCache[u32I].acProjUID, pcProjUID)))
    {
      memset(&g_stWsMgr.astWsCache[u32I], 0, sizeof(g_stWsMgr.astWsCache[u32I]));
    }
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
}

void ws__cache_extra_replace(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                             dm_in const bf_ws_extra_dir_item_st *pstDirs, dm_in uint32 u32Count)
{
  uint32 u32I = 0u;
  uint32 u32Add = 0u;

  if ((i64BotID <= 0) || (NULL == pcDeviceID) || ('\0' == pcDeviceID[0]))
  {
    return;
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < BF_WS__CACHE_EXTRA_MAX; u32I++)
  {
    if ((DM_TRUE == g_stWsMgr.astExtraCache[u32I].bUsed) &&
        (g_stWsMgr.astExtraCache[u32I].i64BotID == i64BotID) &&
        (0 == strcmp(g_stWsMgr.astExtraCache[u32I].acDeviceID, pcDeviceID)))
    {
      memset(&g_stWsMgr.astExtraCache[u32I], 0, sizeof(g_stWsMgr.astExtraCache[u32I]));
    }
  }
  if ((NULL != pstDirs) && (u32Count > 0u))
  {
    for (u32Add = 0u; (u32Add < u32Count) && (u32Add < BF_WS_EXTRA_DIR_MAX); u32Add++)
    {
      for (u32I = 0u; u32I < BF_WS__CACHE_EXTRA_MAX; u32I++)
      {
        if (DM_FALSE == g_stWsMgr.astExtraCache[u32I].bUsed)
        {
          bf__ws_extra_cache_ent_st *pstE = &g_stWsMgr.astExtraCache[u32I];
          memset(pstE, 0, sizeof(*pstE));
          pstE->bUsed = DM_TRUE;
          pstE->i64BotID = i64BotID;
          bf_str_copy(pstE->acDeviceID, sizeof(pstE->acDeviceID), pcDeviceID);
          bf_str_copy(pstE->acDirPath, sizeof(pstE->acDirPath), pstDirs[u32Add].acDirPath);
          pstE->i32SortOrder = (int32)u32Add;
          break;
        }
      }
    }
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
}

void ws__cache_extra_remove_bot(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;

  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < BF_WS__CACHE_EXTRA_MAX; u32I++)
  {
    if ((DM_TRUE == g_stWsMgr.astExtraCache[u32I].bUsed) &&
        (g_stWsMgr.astExtraCache[u32I].i64BotID == i64BotID))
    {
      memset(&g_stWsMgr.astExtraCache[u32I], 0, sizeof(g_stWsMgr.astExtraCache[u32I]));
    }
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
}

/* ======================== 初始化、建表迁移与缓存预载 ======================== */

static int ws__apply_hooks(dm_in const bf_biz_workspace_hooks_st *pstHooks)
{
  if (NULL == pstHooks)
  {
    return DM_OK;
  }
  g_stWsMgr.stHooks = *pstHooks;
  if ((NULL != pstHooks->pcLocalDeviceID) && ('\0' != pstHooks->pcLocalDeviceID[0]))
  {
    bf_str_copy(g_stWsMgr.acLocalDeviceID, sizeof(g_stWsMgr.acLocalDeviceID),
                pstHooks->pcLocalDeviceID);
  }
  if ((NULL != pstHooks->pcLocalOs) && ('\0' != pstHooks->pcLocalOs[0]))
  {
    bf_str_copy(g_stWsMgr.acLocalOs, sizeof(g_stWsMgr.acLocalOs), pstHooks->pcLocalOs);
  }
  if ((NULL != pstHooks->pcBackupDir) && ('\0' != pstHooks->pcBackupDir[0]))
  {
    bf_str_copy(g_stWsMgr.acBackupDir, sizeof(g_stWsMgr.acBackupDir), pstHooks->pcBackupDir);
  }
  return DM_OK;
}

static bool_t ws__table_has_col_init(dm_in dm_db_st *pstDb, dm_in const char *pcTable,
                                     dm_in const char *pcCol)
{
  char acSql[128];
  dm_stmt_st *pstS = NULL;
  bool_t bHas = DM_FALSE;

  (void)snprintf(acSql, sizeof(acSql), "PRAGMA table_info(%s);", pcTable);
  if (DM_OK == dm_db_prep(pstDb, acSql, &pstS))
  {
    while (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcName = dm_db_col_text(pstS, 1);
      if ((NULL != pcName) && (0 == strcmp(pcName, pcCol)))
      {
        bHas = DM_TRUE;
        break;
      }
    }
    dm_db_finalize(pstS);
  }
  return bHas;
}

int bf_biz_workspace_init(dm_in const bf_biz_workspace_hooks_st *pstHooks)
{
  dm_db_st *pstInitDb = NULL;
  int iRc = DM_OK;

  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_destroy(&g_stWsMgr.stCacheMu);
    g_stWsMgr.bCacheMuInited = DM_FALSE;
  }
  memset(&g_stWsMgr, 0, sizeof(g_stWsMgr));
  if (0 == dm_mutex_init(&g_stWsMgr.stCacheMu))
  {
    g_stWsMgr.bCacheMuInited = DM_TRUE;
  }
  bf_str_copy(g_stWsMgr.acLocalDeviceID, sizeof(g_stWsMgr.acLocalDeviceID), "local");
  (void)ws__apply_hooks(pstHooks);
  if ('\0' != g_stWsMgr.acBackupDir[0])
  {
    char acDemoDir[BF_WS_PATH_CAP];
    (void)ws__ensure_demo_dir(acDemoDir, sizeof(acDemoDir));
  }

  pstInitDb = dm_db_init_handle();
  if (NULL != pstInitDb)
  {
    iRc = dm_db_migrate(pstInitDb, "biz_workspace", g_apcWsMigSqls,
                        (uint32)ARRAY_SIZE(g_apcWsMigSqls));
    if (DM_OK != iRc)
    {
      if (DM_TRUE == g_stWsMgr.bCacheMuInited)
      {
        dm_mutex_destroy(&g_stWsMgr.stCacheMu);
        g_stWsMgr.bCacheMuInited = DM_FALSE;
      }
      return iRc;
    }
    /* BF-620 ANOM-11 / BE-AUD-03: PRAGMA table_info 幂等迁移，杜绝重复列报错日志 */
    if (DM_FALSE == ws__table_has_col_init(pstInitDb, "chat_proj", "allowed_exec_devices_json"))
    {
      (void)dm_db_exec(pstInitDb,
                       "ALTER TABLE chat_proj ADD COLUMN allowed_exec_devices_json TEXT NOT NULL "
                       "DEFAULT '';");
    }
    /* T4-ISS-06 / BE-AUD-03: PRAGMA table_info 幂等迁移 proj_ui_pref 负载率白名单列 */
    if (DM_FALSE == ws__table_has_col_init(pstInitDb, "proj_ui_pref", "util_whitelist_json"))
    {
      (void)dm_db_exec(pstInitDb,
                       "ALTER TABLE proj_ui_pref ADD COLUMN util_whitelist_json TEXT NOT NULL "
                       "DEFAULT '{\"excluded_roles\":[],\"excluded_bot_ids\":[]}';");
    }
    if (DM_FALSE == ws__table_has_col_init(pstInitDb, "proj_ui_pref", "util_whitelist_updated_ms"))
    {
      (void)dm_db_exec(pstInitDb,
                       "ALTER TABLE proj_ui_pref ADD COLUMN util_whitelist_updated_ms INTEGER "
                       "NOT NULL DEFAULT 0;");
    }
    iRc = ws__init_migrate_and_preload(pstInitDb);
    if (DM_OK == iRc)
      iRc = ws__groups_init_ddl_db(pstInitDb);
    if (DM_OK != iRc)
    {
      if (DM_TRUE == g_stWsMgr.bCacheMuInited)
      {
        dm_mutex_destroy(&g_stWsMgr.stCacheMu);
        g_stWsMgr.bCacheMuInited = DM_FALSE;
      }
      return iRc;
    }
  }

  g_stWsMgr.bInited = DM_TRUE;
  ws__sync_register();
  return DM_OK;
}

void bf_biz_workspace_fini(void)
{
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_destroy(&g_stWsMgr.stCacheMu);
    g_stWsMgr.bCacheMuInited = DM_FALSE;
  }
  memset(&g_stWsMgr, 0, sizeof(g_stWsMgr));
}

/* ======================== 同步公开 C 接口 ======================== */

int bf_ws_resolve_local_dir(dm_in const char *pcProjUID, dm_in const char *pcDeviceID,
                            dm_out char *pcPath, dm_in size_t uCap, dm_out bool_t *pbExists)
{
  const char *pcDev = ws__effective_dev(pcDeviceID);
  uint32 u32I = 0u;
  int iRc = DM_NOT_FOUND;

  if ((NULL == pcProjUID) || ('\0' == pcProjUID[0]) || (NULL == pcPath) || (0u == uCap))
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
  for (u32I = 0u; u32I < BF_WS__CACHE_WS_MAX; u32I++)
  {
    const bf__ws_dir_cache_ent_st *pstE = &g_stWsMgr.astWsCache[u32I];
    if ((DM_TRUE == pstE->bUsed) && (0 == strcmp(pstE->acProjUID, pcProjUID)) &&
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

int bf_ws_list_extra_dirs(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                          dm_out char aacDirs[BF_WS_EXTRA_DIR_MAX][BF_WS_PATH_CAP],
                          dm_out uint32 *pu32Count)
{
  const char *pcDev = ws__effective_dev(pcDeviceID);
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;

  if ((i64BotID <= 0) || (NULL == aacDirs) || (NULL == pu32Count))
    return DM_INVALID;
  *pu32Count = 0u;
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  for (u32I = 0u; (u32I < BF_WS__CACHE_EXTRA_MAX) && (u32Cnt < BF_WS_EXTRA_DIR_MAX); u32I++)
  {
    const bf__ws_extra_cache_ent_st *pstE = &g_stWsMgr.astExtraCache[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64BotID == i64BotID) &&
        (0 == strcmp(pstE->acDeviceID, pcDev)))
    {
      bf_str_copy(aacDirs[u32Cnt], BF_WS_PATH_CAP, pstE->acDirPath);
      u32Cnt++;
    }
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  *pu32Count = u32Cnt;
  return DM_OK;
}

/* ======================== DB 侧共享读取辅助 ======================== */

static void ws__fill_proj_from_stmt_db(dm_in dm_stmt_st *pstStmt, dm_out bf_proj_st *pstOut)
{
  const char *pcHome = NULL;

  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->i64ID = dm_db_col_int64(pstStmt, 0);
  bf_str_copy(pstOut->acProjUID, sizeof(pstOut->acProjUID), dm_db_col_text(pstStmt, 1));
  bf_str_copy(pstOut->acName, sizeof(pstOut->acName), dm_db_col_text(pstStmt, 2));
  bf_str_copy(pstOut->acStage, sizeof(pstOut->acStage), dm_db_col_text(pstStmt, 3));
  bf_str_copy(pstOut->acDesc, sizeof(pstOut->acDesc), dm_db_col_text(pstStmt, 4));
  bf_str_copy(pstOut->acStagesJson, sizeof(pstOut->acStagesJson), dm_db_col_text(pstStmt, 5));
  pstOut->i64ManagerBotID = dm_db_col_int64(pstStmt, 6);
  pstOut->bExtDirector = (0 != dm_db_col_int(pstStmt, 7)) ? DM_TRUE : DM_FALSE;
  pstOut->bArchived = (0 != dm_db_col_int(pstStmt, 8)) ? DM_TRUE : DM_FALSE;
  pstOut->i32SortOrder = dm_db_col_int(pstStmt, 9);
  pstOut->i64CreatedMs = dm_db_col_int64(pstStmt, 10);
  pstOut->i64UpdatedMs = dm_db_col_int64(pstStmt, 11);
  bf_str_copy(pstOut->acLocalWorkDir, sizeof(pstOut->acLocalWorkDir), dm_db_col_text(pstStmt, 12));
  bf_str_copy(pstOut->acRepoRemoteUrl, sizeof(pstOut->acRepoRemoteUrl),
              dm_db_col_text(pstStmt, 13));
  bf_str_copy(pstOut->acSyncMode, sizeof(pstOut->acSyncMode), dm_db_col_text(pstStmt, 14));
  pstOut->bPathExists = (0 != dm_db_col_int(pstStmt, 15)) ? DM_TRUE : DM_FALSE;
  pcHome = dm_db_col_text(pstStmt, 16);
  bf_str_copy(pstOut->acHomeModulesJson, sizeof(pstOut->acHomeModulesJson),
              ((NULL != pcHome) && ('\0' != pcHome[0])) ? pcHome : BF_WS_DEFAULT_HOME_MODULES);
  bf_str_copy(pstOut->acAllowedExecDevicesJson, sizeof(pstOut->acAllowedExecDevicesJson),
              dm_db_col_text(pstStmt, 17));
}

int ws__read_proj_one_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID, dm_in const char *pcProjUID,
                         dm_in const char *pcDeviceID, dm_out bf_proj_st *pstOut)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;
  const char *pcSql =
      (i64ProjID > 0)
          ? "SELECT p.id, p.proj_uid, p.name, p.stage, p.description, p.stages_json, "
            "p.manager_bot_id, p.ext_director, p.archived, p.sort_order, p.created_ms, "
            "p.updated_ms, COALESCE(w.local_work_dir,''), COALESCE(w.repo_remote_url,''), "
            "COALESCE(w.sync_mode,'manual'), COALESCE(w.path_exists,0), "
            "COALESCE(u.home_modules_json,''), COALESCE(p.allowed_exec_devices_json,'') "
            "FROM chat_proj p "
            "LEFT JOIN dev_proj_workspace w ON w.proj_uid = p.proj_uid AND w.device_id = ?2 "
            "LEFT JOIN proj_ui_pref u ON u.proj_uid = p.proj_uid "
            "WHERE p.id = ?1;"
          : "SELECT p.id, p.proj_uid, p.name, p.stage, p.description, p.stages_json, "
            "p.manager_bot_id, p.ext_director, p.archived, p.sort_order, p.created_ms, "
            "p.updated_ms, COALESCE(w.local_work_dir,''), COALESCE(w.repo_remote_url,''), "
            "COALESCE(w.sync_mode,'manual'), COALESCE(w.path_exists,0), "
            "COALESCE(u.home_modules_json,''), COALESCE(p.allowed_exec_devices_json,'') "
            "FROM chat_proj p "
            "LEFT JOIN dev_proj_workspace w ON w.proj_uid = p.proj_uid AND w.device_id = ?2 "
            "LEFT JOIN proj_ui_pref u ON u.proj_uid = p.proj_uid "
            "WHERE p.proj_uid = ?1;";

  iRc = dm_db_prep(pstDb, pcSql, &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (i64ProjID > 0)
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
  }
  else
  {
    (void)dm_db_bind_text(pstStmt, 1, pcProjUID, -1);
  }
  (void)dm_db_bind_text(pstStmt, 2, pcDeviceID, -1);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    ws__fill_proj_from_stmt_db(pstStmt, pstOut);
    dm_db_finalize(pstStmt);
    return DM_OK;
  }
  dm_db_finalize(pstStmt);
  return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
}

/* ======================== 项目创建 & 回写 manager_bot_id ======================== */

typedef struct ws_proj_create_job
{
  char acProjUID[BF_WS_UID_CAP];
  char acName[128];
  char acStage[128];
  char acDesc[4096];
  char acVendor[32];
  char acDeviceID[BF_WS_DEV_ID_CAP];
  char acWorkDir[BF_WS_PATH_CAP];
  bool_t bHasWorkDir;
  bool_t bPathExists;
  int64 i64NowMs;
  int iFailRc;
  /* 输出与回调 */
  bf_ws_proj_create_res_st stRes;
  bf_ws_proj_create_cb pfDone;
  void *pvUser;
} ws_proj_create_job_st;

static int ws__proj_rollback_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_proj_create_job_st *pstJ = (ws_proj_create_job_st *)pvUser;
  return ws__proj_rollback_tx_db(pstDb, pstJ->stRes.i64ID, pstJ->acProjUID);
}

static void ws__proj_rollback_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_proj_create_job_st *pstJ = (ws_proj_create_job_st *)pvUser;
  int iErr = (DM_OK != pstJ->iFailRc) ? pstJ->iFailRc : ((DM_OK != iRc) ? iRc : DM_FAILD);

  (void)iRc;
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iErr, &pstJ->stRes, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

static int ws__proj_set_mgr_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_proj_create_job_st *pstJ = (ws_proj_create_job_st *)pvUser;
  return ws__proj_set_mgr_tx_db(pstDb, pstJ->stRes.i64ID, pstJ->stRes.i64ManagerBotID);
}

static void ws__proj_set_mgr_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_proj_create_job_st *pstJ = (ws_proj_create_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    ws__cache_mgr_upsert(pstJ->stRes.i64ID, pstJ->stRes.i64ManagerBotID);
    ws__cache_exec_devs_upsert(pstJ->stRes.i64ID, "");
    (void)sync_notify_change("proj", pstJ->stRes.acProjUID, NULL);
    ws__emit_proj_event("created", pstJ->stRes.i64ID, pstJ->stRes.acProjUID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

static int ws__proj_create_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_proj_create_job_st *pstJ = (ws_proj_create_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int64 i64Total = 0;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb, "SELECT COUNT(*) FROM chat_proj;", &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    i64Total = dm_db_col_int64(pstStmt, 0);
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (i64Total >= (int64)BF_WS_PROJ_MAX)
  {
    dm_db_rollback(pstDb);
    return DM_RANGE;
  }

  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO chat_proj("
      "proj_uid, name, stage, description, stages_json, manager_bot_id, ext_director, archived, "
      "sort_order, created_ms, updated_ms) "
      "VALUES(?1, ?2, ?3, ?4, '[]', 0, 0, 0, ?5, ?6, ?6);",
      &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pstJ->acProjUID, -1);
  (void)dm_db_bind_text(pstStmt, 2, pstJ->acName, -1);
  (void)dm_db_bind_text(pstStmt, 3, pstJ->acStage, -1);
  (void)dm_db_bind_text(pstStmt, 4, pstJ->acDesc, -1);
  (void)dm_db_bind_int(pstStmt, 5, (int)i64Total);
  (void)dm_db_bind_int64(pstStmt, 6, pstJ->i64NowMs);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  pstJ->stRes.i64ID = dm_db_last_rowid(pstDb);
  bf_str_copy(pstJ->stRes.acProjUID, sizeof(pstJ->stRes.acProjUID), pstJ->acProjUID);
  pstJ->stRes.bPathExists = pstJ->bPathExists;

  iRc = dm_db_prep(pstDb,
                   "INSERT INTO proj_ui_pref(proj_uid, home_modules_json, updated_ms) "
                   "VALUES(?1, ?2, ?3) ON CONFLICT(proj_uid) DO UPDATE SET "
                   "home_modules_json=excluded.home_modules_json, updated_ms=excluded.updated_ms;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, pstJ->acProjUID, -1);
    (void)dm_db_bind_text(pstStmt, 2, BF_WS_DEFAULT_HOME_MODULES, -1);
    (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64NowMs);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  if ((DM_OK == iRc) && (DM_TRUE == pstJ->bHasWorkDir))
  {
    iRc = dm_db_prep(
        pstDb,
        "INSERT OR REPLACE INTO dev_proj_workspace("
        "proj_uid, device_id, local_work_dir, repo_remote_url, sync_mode, path_exists, updated_ms) "
        "VALUES(?1, ?2, ?3, '', 'manual', ?4, ?5);",
        &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acProjUID, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->acDeviceID, -1);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->acWorkDir, -1);
      (void)dm_db_bind_int(pstStmt, 4, (DM_TRUE == pstJ->bPathExists) ? 1 : 0);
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

static void ws__proj_create_tier1_done(dm_in int iRc, dm_in int64 i64ManagerBotID,
                                       dm_in int64 i64DmConvID, dm_io void *pvUser)
{
  ws_proj_create_job_st *pstJ = (ws_proj_create_job_st *)pvUser;

  if (NULL == pstJ)
  {
    return;
  }
  if ((DM_OK == iRc) && (i64ManagerBotID > 0))
  {
    int iSubRc = DM_OK;
    pstJ->stRes.i64ManagerBotID = i64ManagerBotID;
    pstJ->stRes.i64DmConvID = i64DmConvID;
    iSubRc = dm_db_submit(ws__proj_set_mgr_db_job, ws__proj_set_mgr_done, pstJ);
    if (DM_OK == iSubRc)
    {
      return;
    }
    iRc = iSubRc;
  }
  pstJ->iFailRc = (DM_OK != iRc) ? iRc : DM_FAILD;
  ws__cache_proj_uid_remove(pstJ->stRes.i64ID);
  ws__cache_ws_remove_proj(pstJ->acProjUID);
  if (DM_OK == dm_db_submit(ws__proj_rollback_db_job, ws__proj_rollback_done, pstJ))
  {
    return;
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(pstJ->iFailRc, &pstJ->stRes, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

static void ws__proj_create_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_proj_create_job_st *pstJ = (ws_proj_create_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    ws__cache_proj_uid_upsert(pstJ->stRes.i64ID, pstJ->stRes.acProjUID);
    if (DM_TRUE == pstJ->bHasWorkDir)
    {
      ws__cache_ws_upsert(pstJ->acProjUID, pstJ->acDeviceID, pstJ->acWorkDir, pstJ->bPathExists);
    }
    if (NULL != g_stWsMgr.stHooks.pfOnProjCreated)
    {
      if (DM_TRUE == bf__ws_is_default_proj_created_hook(g_stWsMgr.stHooks.pfOnProjCreated))
      {
        int iSubRc = bf__ws_create_tier1_bot_async(
            pstJ->stRes.i64ID, pstJ->acVendor, pstJ->acDeviceID, ws__proj_create_tier1_done, pstJ);
        if (DM_OK == iSubRc)
        {
          return;
        }
        ws__proj_create_tier1_done(iSubRc, 0, 0, pstJ);
        return;
      }
      int iHookRc = g_stWsMgr.stHooks.pfOnProjCreated(
          pstJ->stRes.i64ID, pstJ->stRes.acProjUID, pstJ->acVendor, &pstJ->stRes.i64ManagerBotID,
          &pstJ->stRes.i64DmConvID, g_stWsMgr.stHooks.pvUser);
      if ((DM_OK == iHookRc) && (pstJ->stRes.i64ManagerBotID > 0))
      {
        int iSubRc = dm_db_submit(ws__proj_set_mgr_db_job, ws__proj_set_mgr_done, pstJ);
        if (DM_OK == iSubRc)
        {
          return;
        }
        iRc = iSubRc;
      }
      else if (DM_OK != iHookRc)
      {
        iRc = iHookRc;
      }
    }
    if (DM_OK == iRc)
    {
      (void)sync_notify_change("proj", pstJ->stRes.acProjUID, NULL);
      ws__emit_proj_event("created", pstJ->stRes.i64ID, pstJ->stRes.acProjUID);
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_ws_proj_create(dm_in const bf_ws_proj_create_req_st *pstReq,
                      dm_in bf_ws_proj_create_cb pfDone, dm_io void *pvUser)
{
  ws_proj_create_job_st *pstJ = NULL;
  char acName[128];
  size_t uNameLen = 0u;
  const char *pcVendor = NULL;
  bf_ws_check_res_st stChk;
  int iRc = DM_OK;

  if ((NULL == pstReq) || (NULL == pstReq->pcName))
  {
    return DM_INVALID;
  }
  uNameLen = ws__trim_copy(acName, sizeof(acName), pstReq->pcName);
  if ((0u == uNameLen) || (uNameLen > BF_WS_NAME_MAX))
  {
    return DM_INVALID;
  }
  if ((NULL != pstReq->pcStage) && (strlen(pstReq->pcStage) > BF_WS_STAGE_MAX))
  {
    return DM_INVALID;
  }
  if ((NULL != pstReq->pcDesc) && (strlen(pstReq->pcDesc) > BF_WS_DESC_MAX))
  {
    return DM_INVALID;
  }
  pcVendor =
      ((NULL != pstReq->pcVendor) && ('\0' != pstReq->pcVendor[0])) ? pstReq->pcVendor : "agy";
  if (DM_FALSE == ws__vendor_valid(pcVendor))
  {
    return DM_INVALID;
  }

  memset(&stChk, 0, sizeof(stChk));
  {
    char acDefaultDir[BF_WS_PATH_CAP];
    const char *pcEffWorkDir = pstReq->pcWorkDir;
    acDefaultDir[0] = '\0';
    if (((NULL == pcEffWorkDir) || ('\0' == pcEffWorkDir[0]) ||
         (DM_TRUE == ws__is_legacy_tmp_demo_dir(pcEffWorkDir))) &&
        (DM_TRUE == ws__ensure_demo_dir(acDefaultDir, sizeof(acDefaultDir))))
    {
      pcEffWorkDir = acDefaultDir;
    }
    if ((NULL != pcEffWorkDir) && ('\0' != pcEffWorkDir[0]))
    {
      iRc = bf_ws_validate_and_norm_dir(pcEffWorkDir, g_stWsMgr.acLocalOs, &stChk);
      if (DM_OK != iRc)
      {
        return iRc;
      }
      if ((DM_FALSE == stChk.bExists) &&
          (DM_TRUE == ws__is_managed_workspaces_path(stChk.acNormPath)) &&
          (DM_OK == dm_fs_mkdir_p(stChk.acNormPath, 0755)))
      {
        stChk.bExists = DM_TRUE;
      }
    }
  }

  pstJ = (ws_proj_create_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  ws__gen_uuid_v4(pstJ->acProjUID, sizeof(pstJ->acProjUID));
  bf_str_copy(pstJ->acName, sizeof(pstJ->acName), acName);
  bf_str_copy(pstJ->acStage, sizeof(pstJ->acStage), pstReq->pcStage);
  bf_str_copy(pstJ->acDesc, sizeof(pstJ->acDesc), pstReq->pcDesc);
  bf_str_copy(pstJ->acVendor, sizeof(pstJ->acVendor), pcVendor);
  bf_str_copy(pstJ->acDeviceID, sizeof(pstJ->acDeviceID), ws__effective_dev(pstReq->pcDeviceID));
  if ('\0' != stChk.acNormPath[0])
  {
    pstJ->bHasWorkDir = DM_TRUE;
    bf_str_copy(pstJ->acWorkDir, sizeof(pstJ->acWorkDir), stChk.acNormPath);
    pstJ->bPathExists = stChk.bExists;
  }
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(ws__proj_create_db_job, ws__proj_create_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== 项目查询与列表 ======================== */

typedef struct ws_proj_list_job
{
  bool_t bIncludeArchived;
  char acDeviceID[BF_WS_DEV_ID_CAP];
  bf_ws_proj_list_res_st stRes;
  bf_ws_proj_list_cb pfDone;
  void *pvUser;
} ws_proj_list_job_st;

static int ws__proj_list_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_proj_list_job_st *pstJ = (ws_proj_list_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cap = 16u;
  int iRc = DM_OK;
  const char *pcSql =
      (DM_TRUE == pstJ->bIncludeArchived)
          ? "SELECT p.id, p.proj_uid, p.name, p.stage, p.description, p.stages_json, "
            "p.manager_bot_id, p.ext_director, p.archived, p.sort_order, p.created_ms, "
            "p.updated_ms, COALESCE(w.local_work_dir,''), COALESCE(w.repo_remote_url,''), "
            "COALESCE(w.sync_mode,'manual'), COALESCE(w.path_exists,0), "
            "COALESCE(u.home_modules_json,''), COALESCE(p.allowed_exec_devices_json,'') "
            "FROM chat_proj p "
            "LEFT JOIN dev_proj_workspace w ON w.proj_uid = p.proj_uid AND w.device_id = ?1 "
            "LEFT JOIN proj_ui_pref u ON u.proj_uid = p.proj_uid "
            "ORDER BY p.archived ASC, p.sort_order ASC, p.id ASC;"
          : "SELECT p.id, p.proj_uid, p.name, p.stage, p.description, p.stages_json, "
            "p.manager_bot_id, p.ext_director, p.archived, p.sort_order, p.created_ms, "
            "p.updated_ms, COALESCE(w.local_work_dir,''), COALESCE(w.repo_remote_url,''), "
            "COALESCE(w.sync_mode,'manual'), COALESCE(w.path_exists,0), "
            "COALESCE(u.home_modules_json,''), COALESCE(p.allowed_exec_devices_json,'') "
            "FROM chat_proj p "
            "LEFT JOIN dev_proj_workspace w ON w.proj_uid = p.proj_uid AND w.device_id = ?1 "
            "LEFT JOIN proj_ui_pref u ON u.proj_uid = p.proj_uid "
            "WHERE p.archived = 0 "
            "ORDER BY p.sort_order ASC, p.id ASC;";

  iRc = dm_db_prep(pstDb, pcSql, &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pstJ->acDeviceID, -1);
  pstJ->stRes.pstItems =
      (bf_proj_st *)dm_calloc_tag(u32Cap, sizeof(bf_proj_st), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->stRes.pstItems)
  {
    dm_db_finalize(pstStmt);
    return DM_ALLOC;
  }

  while (DM_DB_ROW == (iRc = dm_db_step(pstStmt)))
  {
    if (pstJ->stRes.u32Count >= u32Cap)
    {
      uint32 u32NewCap = u32Cap * 2u;
      bf_proj_st *pstNew = (bf_proj_st *)dm_realloc_tag(pstJ->stRes.pstItems,
                                                        (size_t)u32NewCap * sizeof(bf_proj_st));
      if (NULL == pstNew)
      {
        dm_db_finalize(pstStmt);
        return DM_ALLOC;
      }
      pstJ->stRes.pstItems = pstNew;
      u32Cap = u32NewCap;
    }
    ws__fill_proj_from_stmt_db(pstStmt, &pstJ->stRes.pstItems[pstJ->stRes.u32Count]);
    pstJ->stRes.u32Count++;
  }
  dm_db_finalize(pstStmt);
  return (DM_OK == iRc) ? DM_OK : iRc;
}

static void ws__proj_list_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_proj_list_job_st *pstJ = (ws_proj_list_job_st *)pvUser;

  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  if (NULL != pstJ->stRes.pstItems)
  {
    dm_free_tag(pstJ->stRes.pstItems);
  }
  dm_free_tag(pstJ);
}

int bf_ws_proj_list(dm_in bool_t bIncludeArchived, dm_in const char *pcDeviceID,
                    dm_in bf_ws_proj_list_cb pfDone, dm_io void *pvUser)
{
  ws_proj_list_job_st *pstJ = NULL;
  int iRc = DM_OK;

  pstJ = (ws_proj_list_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->bIncludeArchived = bIncludeArchived;
  bf_str_copy(pstJ->acDeviceID, sizeof(pstJ->acDeviceID), ws__effective_dev(pcDeviceID));
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(ws__proj_list_db_job, ws__proj_list_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct ws_proj_get_job
{
  int64 i64ProjID;
  char acProjUID[BF_WS_UID_CAP];
  char acDeviceID[BF_WS_DEV_ID_CAP];
  bf_proj_st stProj;
  bf_ws_proj_get_cb pfDone;
  void *pvUser;
} ws_proj_get_job_st;

static int ws__proj_get_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_proj_get_job_st *pstJ = (ws_proj_get_job_st *)pvUser;
  return ws__read_proj_one_db(pstDb, pstJ->i64ProjID, pstJ->acProjUID, pstJ->acDeviceID,
                              &pstJ->stProj);
}

static void ws__proj_get_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_proj_get_job_st *pstJ = (ws_proj_get_job_st *)pvUser;

  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stProj, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_ws_proj_get(dm_in int64 i64ProjID, dm_in const char *pcProjUID, dm_in const char *pcDeviceID,
                   dm_in bf_ws_proj_get_cb pfDone, dm_io void *pvUser)
{
  ws_proj_get_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64ProjID <= 0) && ((NULL == pcProjUID) || ('\0' == pcProjUID[0])))
  {
    return DM_INVALID;
  }
  pstJ = (ws_proj_get_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  bf_str_copy(pstJ->acProjUID, sizeof(pstJ->acProjUID), pcProjUID);
  bf_str_copy(pstJ->acDeviceID, sizeof(pstJ->acDeviceID), ws__effective_dev(pcDeviceID));
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(ws__proj_get_db_job, ws__proj_get_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== 项目更新 ======================== */

typedef struct ws_proj_update_job
{
  uint32 u32Mask;
  int64 i64ID;
  char acName[128];
  char acStage[128];
  char acDesc[4096];
  char acStagesJson[BF_WS_STAGES_JSON_CAP];
  int64 i64ManagerBotID;
  bool_t bExtDirector;
  int32 i32SortOrder;
  char acWorkDir[BF_WS_PATH_CAP];
  bool_t bPathExists;
  char acDeviceID[BF_WS_DEV_ID_CAP];
  char acHomeModulesJson[BF_WS_HOME_MOD_JSON_CAP];
  char acAllowedExecDevicesJson[512];
  int64 i64NowMs;
  bf_proj_st stOut;
  bf_ws_proj_get_cb pfDone;
  void *pvUser;
} ws_proj_update_job_st;

static int ws__proj_update_home_modules_db(dm_in dm_db_st *pstDb, dm_in const char *pcProjUID,
                                           dm_in const char *pcHomeModulesJson,
                                           dm_in int64 i64NowMs)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(
      pstDb,
      "INSERT INTO proj_ui_pref(proj_uid, home_modules_json, updated_ms) VALUES(?1, ?2, ?3) "
      "ON CONFLICT(proj_uid) DO UPDATE SET home_modules_json=excluded.home_modules_json, "
      "updated_ms=excluded.updated_ms;",
      &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_text(pstStmt, 1, pcProjUID, -1);
  (void)dm_db_bind_text(pstStmt, 2, pcHomeModulesJson, -1);
  (void)dm_db_bind_int64(pstStmt, 3, i64NowMs);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return iRc;
}

static int ws__proj_update_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_proj_update_job_st *pstJ = (ws_proj_update_job_st *)pvUser;
  bf_proj_st stCur;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = ws__read_proj_one_db(pstDb, pstJ->i64ID, NULL, pstJ->acDeviceID, &stCur);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }

  if (0u != (pstJ->u32Mask & BF_PROJ_PATCH_NAME))
  {
    bf_str_copy(stCur.acName, sizeof(stCur.acName), pstJ->acName);
  }
  if (0u != (pstJ->u32Mask & BF_PROJ_PATCH_STAGE))
  {
    bf_str_copy(stCur.acStage, sizeof(stCur.acStage), pstJ->acStage);
  }
  if (0u != (pstJ->u32Mask & BF_PROJ_PATCH_DESC))
  {
    bf_str_copy(stCur.acDesc, sizeof(stCur.acDesc), pstJ->acDesc);
  }
  if (0u != (pstJ->u32Mask & BF_PROJ_PATCH_STAGES_JSON))
  {
    bf_str_copy(stCur.acStagesJson, sizeof(stCur.acStagesJson), pstJ->acStagesJson);
  }
  if (0u != (pstJ->u32Mask & BF_PROJ_PATCH_MANAGER_BOT))
  {
    iRc = ws__proj_apply_mgr_patch_db(pstDb, pstJ->i64ManagerBotID, &stCur.i64ManagerBotID);
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
  }
  if (0u != (pstJ->u32Mask & BF_PROJ_PATCH_EXT_DIRECTOR))
  {
    stCur.bExtDirector = pstJ->bExtDirector;
  }
  if (0u != (pstJ->u32Mask & BF_PROJ_PATCH_SORT_ORDER))
  {
    stCur.i32SortOrder = pstJ->i32SortOrder;
  }
  if (0u != (pstJ->u32Mask & BF_PROJ_PATCH_ALLOWED_EXEC_DEVICES))
  {
    bf_str_copy(stCur.acAllowedExecDevicesJson, sizeof(stCur.acAllowedExecDevicesJson),
                pstJ->acAllowedExecDevicesJson);
  }

  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_proj SET name=?1, stage=?2, description=?3, stages_json=?4, "
                   "manager_bot_id=?5, ext_director=?6, sort_order=?7, updated_ms=?8, "
                   "allowed_exec_devices_json=?9 WHERE id=?10;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, stCur.acName, -1);
  (void)dm_db_bind_text(pstStmt, 2, stCur.acStage, -1);
  (void)dm_db_bind_text(pstStmt, 3, stCur.acDesc, -1);
  (void)dm_db_bind_text(pstStmt, 4, stCur.acStagesJson, -1);
  (void)dm_db_bind_int64(pstStmt, 5, stCur.i64ManagerBotID);
  (void)dm_db_bind_int(pstStmt, 6, (DM_TRUE == stCur.bExtDirector) ? 1 : 0);
  (void)dm_db_bind_int(pstStmt, 7, stCur.i32SortOrder);
  (void)dm_db_bind_int64(pstStmt, 8, pstJ->i64NowMs);
  (void)dm_db_bind_text(pstStmt, 9, stCur.acAllowedExecDevicesJson, -1);
  (void)dm_db_bind_int64(pstStmt, 10, pstJ->i64ID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  if ((DM_OK == iRc) && (0u != (pstJ->u32Mask & BF_PROJ_PATCH_WORK_DIR)))
  {
    iRc = ws__proj_update_workdir_db(pstDb, &stCur, pstJ->acDeviceID, pstJ->acWorkDir,
                                     pstJ->bPathExists, pstJ->i64NowMs);
  }

  if ((DM_OK == iRc) && (0u != (pstJ->u32Mask & BF_PROJ_PATCH_HOME_MODULES)))
  {
    iRc = ws__proj_update_home_modules_db(pstDb, stCur.acProjUID, pstJ->acHomeModulesJson,
                                          pstJ->i64NowMs);
  }

  if (DM_OK == iRc)
  {
    iRc = ws__read_proj_one_db(pstDb, pstJ->i64ID, NULL, pstJ->acDeviceID, &pstJ->stOut);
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

static void ws__proj_update_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_proj_update_job_st *pstJ = (ws_proj_update_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    if (0u != (pstJ->u32Mask & BF_PROJ_PATCH_WORK_DIR))
    {
      ws__cache_ws_upsert(pstJ->stOut.acProjUID, pstJ->acDeviceID, pstJ->acWorkDir,
                          pstJ->bPathExists);
    }
    if (0u != (pstJ->u32Mask & BF_PROJ_PATCH_MANAGER_BOT))
    {
      ws__cache_mgr_upsert(pstJ->stOut.i64ID, pstJ->stOut.i64ManagerBotID);
    }
    if (0u != (pstJ->u32Mask & BF_PROJ_PATCH_ALLOWED_EXEC_DEVICES))
    {
      ws__cache_exec_devs_upsert(pstJ->stOut.i64ID, pstJ->stOut.acAllowedExecDevicesJson);
    }
    /* 若改动了 chat_proj 公共字段或 proj_ui_pref，触发 M3 同步（绝不带 work_dir） */
    if (0u != (pstJ->u32Mask & (~BF_PROJ_PATCH_WORK_DIR)))
    {
      (void)sync_notify_change("proj", pstJ->stOut.acProjUID, NULL);
    }
    ws__emit_proj_event("updated", pstJ->stOut.i64ID, pstJ->stOut.acProjUID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_ws_proj_update(dm_in const bf_ws_proj_update_req_st *pstReq, dm_in bf_ws_proj_get_cb pfDone,
                      dm_io void *pvUser)
{
  ws_proj_update_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pstReq) || (pstReq->i64ID <= 0) || (0u == pstReq->u32Mask))
  {
    return DM_INVALID;
  }

  pstJ = (ws_proj_update_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->u32Mask = pstReq->u32Mask;
  pstJ->i64ID = pstReq->i64ID;
  bf_str_copy(pstJ->acDeviceID, sizeof(pstJ->acDeviceID), ws__effective_dev(pstReq->pcDeviceID));
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  if (0u != (pstReq->u32Mask & BF_PROJ_PATCH_NAME))
  {
    size_t uLen = ws__trim_copy(pstJ->acName, sizeof(pstJ->acName), pstReq->pcName);
    if ((0u == uLen) || (uLen > BF_WS_NAME_MAX))
    {
      dm_free_tag(pstJ);
      return DM_INVALID;
    }
  }
  if (0u != (pstReq->u32Mask & BF_PROJ_PATCH_STAGE))
  {
    if ((NULL != pstReq->pcStage) && (strlen(pstReq->pcStage) > BF_WS_STAGE_MAX))
    {
      dm_free_tag(pstJ);
      return DM_INVALID;
    }
    bf_str_copy(pstJ->acStage, sizeof(pstJ->acStage), pstReq->pcStage);
  }
  if (0u != (pstReq->u32Mask & BF_PROJ_PATCH_DESC))
  {
    if ((NULL != pstReq->pcDesc) && (strlen(pstReq->pcDesc) > BF_WS_DESC_MAX))
    {
      dm_free_tag(pstJ);
      return DM_INVALID;
    }
    bf_str_copy(pstJ->acDesc, sizeof(pstJ->acDesc), pstReq->pcDesc);
  }
  if (0u != (pstReq->u32Mask & BF_PROJ_PATCH_STAGES_JSON))
  {
    iRc = bf_ws_sanitize_stages_json(pstReq->pcStagesJson, pstJ->acStagesJson,
                                     sizeof(pstJ->acStagesJson), NULL);
    if (DM_OK != iRc)
    {
      dm_free_tag(pstJ);
      return iRc;
    }
  }
  if (0u != (pstReq->u32Mask & BF_PROJ_PATCH_MANAGER_BOT))
  {
    if (pstReq->i64ManagerBotID < 0)
    {
      dm_free_tag(pstJ);
      return DM_INVALID;
    }
    if (0 == pstReq->i64ManagerBotID)
    {
      if (bf_ws_manager_bot_id(pstReq->i64ID) > 0)
      {
        dm_free_tag(pstJ);
        return BF_CHAT_E_MANAGER_PROTECTED;
      }
    }
    else if ((NULL != g_stWsMgr.stHooks.pfCheckBotInProj) &&
             (DM_FALSE == g_stWsMgr.stHooks.pfCheckBotInProj(pstReq->i64ID, pstReq->i64ManagerBotID,
                                                             g_stWsMgr.stHooks.pvUser)))
    {
      dm_free_tag(pstJ);
      return DM_INVALID;
    }
    pstJ->i64ManagerBotID = pstReq->i64ManagerBotID;
  }
  if (0u != (pstReq->u32Mask & BF_PROJ_PATCH_EXT_DIRECTOR))
    pstJ->bExtDirector = pstReq->bExtDirector;
  if (0u != (pstReq->u32Mask & BF_PROJ_PATCH_SORT_ORDER))
    pstJ->i32SortOrder = pstReq->i32SortOrder;
  if ((0u != (pstReq->u32Mask & BF_PROJ_PATCH_WORK_DIR)) && (NULL != pstReq->pcWorkDir) &&
      ('\0' != pstReq->pcWorkDir[0]))
  {
    bf_ws_check_res_st stChk;
    iRc = bf_ws_validate_and_norm_dir(pstReq->pcWorkDir, g_stWsMgr.acLocalOs, &stChk);
    if (DM_OK != iRc)
    {
      dm_free_tag(pstJ);
      return iRc;
    }
    bf_str_copy(pstJ->acWorkDir, sizeof(pstJ->acWorkDir), stChk.acNormPath);
    pstJ->bPathExists = stChk.bExists;
  }
  if (0u != (pstReq->u32Mask & BF_PROJ_PATCH_HOME_MODULES))
  {
    iRc = bf_ws_validate_home_modules_json(pstReq->pcHomeModulesJson, pstJ->acHomeModulesJson,
                                           sizeof(pstJ->acHomeModulesJson));
    if (DM_OK != iRc)
    {
      dm_free_tag(pstJ);
      return iRc;
    }
  }
  if (0u != (pstReq->u32Mask & BF_PROJ_PATCH_ALLOWED_EXEC_DEVICES))
    bf_str_copy(pstJ->acAllowedExecDevicesJson, sizeof(pstJ->acAllowedExecDevicesJson),
                (NULL != pstReq->pcAllowedExecDevicesJson) ? pstReq->pcAllowedExecDevicesJson : "");

  iRc = dm_db_submit(ws__proj_update_db_job, ws__proj_update_done, pstJ);
  if (DM_OK != iRc)
    dm_free_tag(pstJ);
  return iRc;
}

int bf_ws_append_projects_json_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjIDOpt,
                                  dm_in bool_t bIncludeArchived, dm_io bf_jbuf_st *pstOut)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;
  const char *pcDev = ('\0' != g_stWsMgr.acLocalDeviceID[0]) ? g_stWsMgr.acLocalDeviceID : "local";

  if ((NULL == pstDb) || (NULL == pstOut))
    return DM_INVALID;
  iRc = dm_db_prep(
      pstDb,
      "SELECT p.id,p.proj_uid,p.name,p.stage,p.description,p.stages_json,p.manager_bot_id,"
      "p.ext_director,p.archived,p.sort_order,p.created_ms,p.updated_ms,"
      "COALESCE(w.local_work_dir,''),COALESCE(w.repo_remote_url,''),COALESCE(w.sync_mode,'manual'),"
      "COALESCE(w.path_exists,0),COALESCE(u.home_modules_json,''),"
      "COALESCE(p.allowed_exec_devices_json,'') FROM chat_proj p "
      "LEFT JOIN dev_proj_workspace w ON w.proj_uid=p.proj_uid AND w.device_id=?1 "
      "LEFT JOIN proj_ui_pref u ON u.proj_uid=p.proj_uid "
      "WHERE (?2<=0 OR p.id=?2) AND (?3!=0 OR p.archived=0) ORDER BY p.sort_order ASC,p.id ASC;",
      &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_text(pstStmt, 1, pcDev, -1);
  (void)dm_db_bind_int64(pstStmt, 2, i64ProjIDOpt);
  (void)dm_db_bind_int(pstStmt, 3, (DM_TRUE == bIncludeArchived) ? 1 : 0);
  (void)bf_jbuf_append_c(pstOut, '[');
  while (DM_DB_ROW == (iRc = dm_db_step(pstStmt)))
  {
    bf_proj_st stP;
    char acMeta[256];
    ws__fill_proj_from_stmt_db(pstStmt, &stP);
    if (u32Cnt++ > 0u)
      (void)bf_jbuf_append_c(pstOut, ',');
    (void)snprintf(acMeta, sizeof(acMeta),
                   "{\"id\":%lld,\"manager_bot_id\":%lld,\"ext_director\":%s,\"archived\":%s,"
                   "\"sort_order\":%d,\"path_exists\":%s,\"created_ms\":%lld,\"updated_ms\":%lld,"
                   "\"proj_uid\":",
                   (long long)stP.i64ID, (long long)stP.i64ManagerBotID,
                   stP.bExtDirector ? "true" : "false", stP.bArchived ? "true" : "false",
                   (int)stP.i32SortOrder, stP.bPathExists ? "true" : "false",
                   (long long)stP.i64CreatedMs, (long long)stP.i64UpdatedMs);
    (void)bf_jbuf_append_s(pstOut, acMeta);
    (void)bf_jbuf_append_json_str(pstOut, stP.acProjUID);
    (void)bf_jbuf_append_s(pstOut, ",\"name\":");
    (void)bf_jbuf_append_json_str(pstOut, stP.acName);
    (void)bf_jbuf_append_s(pstOut, ",\"stage\":");
    (void)bf_jbuf_append_json_str(pstOut, stP.acStage);
    (void)bf_jbuf_append_s(pstOut, ",\"description\":");
    (void)bf_jbuf_append_json_str(pstOut, stP.acDesc);
    (void)bf_jbuf_append_s(pstOut, ",\"stages\":");
    (void)bf_jbuf_append_s(pstOut, ('[' == stP.acStagesJson[0]) ? stP.acStagesJson : "[]");
    (void)bf_jbuf_append_s(pstOut, ",\"work_dir\":");
    (void)bf_jbuf_append_json_str(pstOut, stP.acLocalWorkDir);
    (void)bf_jbuf_append_s(pstOut, ",\"sync_mode\":");
    (void)bf_jbuf_append_json_str(pstOut, stP.acSyncMode);
    (void)bf_jbuf_append_c(pstOut, '}');
  }
  dm_db_finalize(pstStmt);
  (void)bf_jbuf_append_c(pstOut, ']');
  return ((DM_OK == iRc) || (DM_DB_DONE == iRc)) ? ((DM_TRUE == pstOut->bOom) ? DM_ALLOC : DM_OK)
                                                 : iRc;
}
