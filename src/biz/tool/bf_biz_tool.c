/**
 ******************************************************************************
 * @file    bf_biz_tool.c
 * @brief   B4 工作区工具核心实现：6 表幂等迁移、PTY 终端双缓冲（BF-260）、
 *          内置浏览器 URL ACL、BF-242 独立双锁、DOM 密码框脱敏与 DoS 预算防护
 *          及诊断快照。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.tool"

#include "bf_biz_tool_output_filter.h"
#include "bf_biz_tool_priv.h"
#include "svc/cua/bf_svc_cua_mgr.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"

#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include "common/bf_dfx_log.h"
#include <dm/mem.h>
#include <dm/pty.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bf__tool_mgr_st g_stBizTool;

/* ============================ 跨文件基础工具 ============================ */

char bf__tool_ascii_lower(dm_in char cCh)
{
  if ((cCh >= 'A') && (cCh <= 'Z'))
  {
    return (char)(cCh + ('a' - 'A'));
  }
  return cCh;
}

bool_t bf__tool_file_is_regular(dm_in const char *pcPath)
{
  dm_fs_st stFs;
  bool_t bOk = DM_FALSE;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_FALSE;
  }
  memset(&stFs, 0, sizeof(stFs));
  if (0 == dm_fs_stat(NULL, &stFs, pcPath, NULL))
  {
    uint64 u64Mode = (uint64)dm_fs_get_statbuf(&stFs)->st_mode;
    if (0100000u == (u64Mode & 0170000u))
    {
      bOk = DM_TRUE;
    }
  }
  dm_fs_req_cleanup(&stFs);
  return bOk;
}

bool_t bf__tool_path_is_dir(dm_in const char *pcPath)
{
  dm_fs_st stFs;
  bool_t bOk = DM_FALSE;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_FALSE;
  }
  memset(&stFs, 0, sizeof(stFs));
  if (0 == dm_fs_stat(NULL, &stFs, pcPath, NULL))
  {
    uint64 u64Mode = (uint64)dm_fs_get_statbuf(&stFs)->st_mode;
    if (0040000u == (u64Mode & 0170000u))
    {
      bOk = DM_TRUE;
    }
  }
  dm_fs_req_cleanup(&stFs);
  return bOk;
}

static bool_t bf__tool_try_pathext(dm_in const char *pcBase, dm_in const char *pcPathext,
                                   dm_in bool_t bWinStyle, dm_out char *pcOut, dm_in size_t uCap)
{
  const char *pcExts = NULL;
  const char *pcCur = NULL;
  size_t uBaseLen = strlen(pcBase);

  if (DM_TRUE == bf__tool_file_is_regular(pcBase))
  {
    bf_str_copy(pcOut, uCap, pcBase);
    return DM_TRUE;
  }
  if (DM_FALSE == bWinStyle)
  {
    return DM_FALSE;
  }
  pcExts = ((NULL != pcPathext) && ('\0' != pcPathext[0])) ? pcPathext : ".EXE;.CMD;.BAT;.COM";
  pcCur = pcExts;
  while (NULL != pcCur)
  {
    const char *pcNext = strchr(pcCur, ';');
    size_t uExtLen = (NULL != pcNext) ? (size_t)(pcNext - pcCur) : strlen(pcCur);
    const char *pcExt = pcCur;
    int iN = 0;
    size_t uK = 0u;
    bool_t bChanged = DM_FALSE;

    pcCur = (NULL != pcNext) ? (pcNext + 1) : NULL;
    if ((0u == uExtLen) || ((uBaseLen + uExtLen + 1u) > uCap))
    {
      continue;
    }
    iN = snprintf(pcOut, uCap, "%s%.*s", pcBase, (int)uExtLen, pcExt);
    if ((iN <= 0) || ((size_t)iN >= uCap))
    {
      continue;
    }
    if (DM_TRUE == bf__tool_file_is_regular(pcOut))
    {
      return DM_TRUE;
    }
    for (uK = uBaseLen; uK < (size_t)iN; uK++)
    {
      if ((pcOut[uK] >= 'A') && (pcOut[uK] <= 'Z'))
      {
        pcOut[uK] = (char)(pcOut[uK] + ('a' - 'A'));
        bChanged = DM_TRUE;
      }
    }
    if ((DM_TRUE == bChanged) && (DM_TRUE == bf__tool_file_is_regular(pcOut)))
    {
      return DM_TRUE;
    }
  }
  pcOut[0] = '\0';
  return DM_FALSE;
}

bool_t bf__tool_find_bin_in_path(dm_in const char *pcBin, dm_out char *pcOut, dm_in size_t uCap)
{
  char *pcPathEnv = NULL;
  char acPathext[256];
  size_t uPathextLen = sizeof(acPathext);
  size_t uEnvLen = 32768u;
  bool_t bWinStyle = DM_FALSE;
  char cSep = ':';
  const char *pcCur = NULL;
  bool_t bFound = DM_FALSE;

  if ((NULL == pcBin) || ('\0' == pcBin[0]) || (NULL == pcOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcOut[0] = '\0';
  acPathext[0] = '\0';
  if ((0 == dm_os_getenv("PATHEXT", acPathext, &uPathextLen)) && ('\0' != acPathext[0]))
  {
    bWinStyle = DM_TRUE;
  }
  if ((NULL != strchr(pcBin, '/')) || (NULL != strchr(pcBin, '\\')))
  {
    return bf__tool_try_pathext(pcBin, acPathext, bWinStyle, pcOut, uCap);
  }
  pcPathEnv = (char *)dm_calloc_tag(1u, uEnvLen, DM_MEM_TAG_SCENARIO);
  if (NULL == pcPathEnv)
  {
    return DM_FALSE;
  }
  if (0 != dm_os_getenv("PATH", pcPathEnv, &uEnvLen))
  {
    dm_free_tag(pcPathEnv);
    return DM_FALSE;
  }
  if ((DM_TRUE == bWinStyle) || (NULL != strchr(pcPathEnv, ';')) ||
      (NULL != strchr(pcPathEnv, '\\')))
  {
    bWinStyle = DM_TRUE;
    cSep = ';';
  }

  pcCur = pcPathEnv;
  while (NULL != pcCur)
  {
    const char *pcNext = strchr(pcCur, cSep);
    size_t uSegLen = (NULL != pcNext) ? (size_t)(pcNext - pcCur) : strlen(pcCur);
    char acCand[512];

    while ((uSegLen > 1u) && (('/' == pcCur[uSegLen - 1u]) || ('\\' == pcCur[uSegLen - 1u])))
    {
      uSegLen--;
    }
    if ((uSegLen > 0u) && ((uSegLen + strlen(pcBin) + 2u) < sizeof(acCand)))
    {
      int iN = snprintf(acCand, sizeof(acCand), "%.*s/%s", (int)uSegLen, pcCur, pcBin);
      if ((iN > 0) && ((size_t)iN < sizeof(acCand)) &&
          (DM_TRUE == bf__tool_try_pathext(acCand, acPathext, bWinStyle, pcOut, uCap)))
      {
        bFound = DM_TRUE;
        break;
      }
    }
    pcCur = (NULL != pcNext) ? (pcNext + 1) : NULL;
  }
  dm_free_tag(pcPathEnv);
  return bFound;
}

void bf_biz_tool_free_buf(dm_io void *pvBuf)
{
  if (NULL != pvBuf)
  {
    dm_free_tag(pvBuf);
  }
}

/* ============================ 6 表幂等迁移 ============================ */

static const char *const g_apcToolMigSqls[] = {
    "CREATE TABLE IF NOT EXISTS tool_browser_acl ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  proj_id INTEGER NOT NULL,"
    "  mode TEXT NOT NULL,"
    "  pattern TEXT NOT NULL,"
    "  enabled INTEGER NOT NULL DEFAULT 1,"
    "  created_ms INTEGER NOT NULL,"
    "  updated_ms INTEGER NOT NULL,"
    "  UNIQUE (proj_id, mode, pattern)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_tool_browser_acl_proj ON tool_browser_acl (proj_id, enabled);"
    "CREATE TABLE IF NOT EXISTS tool_cu_audit ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  proj_id INTEGER NOT NULL DEFAULT 0,"
    "  bot_id INTEGER NOT NULL DEFAULT 0,"
    "  turn_id INTEGER NOT NULL DEFAULT 0,"
    "  action TEXT NOT NULL,"
    "  target_desc TEXT NOT NULL DEFAULT '',"
    "  status TEXT NOT NULL,"
    "  screenshot_path TEXT NOT NULL DEFAULT '',"
    "  remote_device_id TEXT NOT NULL DEFAULT '',"
    "  channel_kind TEXT NOT NULL DEFAULT 'local',"
    "  created_ms INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_tool_cu_audit_time ON tool_cu_audit (created_ms DESC);"
    "CREATE INDEX IF NOT EXISTS idx_tool_cu_audit_proj ON tool_cu_audit (proj_id, created_ms DESC);"
    "CREATE TABLE IF NOT EXISTS tool_review_comment ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  proj_id INTEGER NOT NULL,"
    "  file_path TEXT NOT NULL,"
    "  line_no INTEGER NOT NULL,"
    "  body TEXT NOT NULL,"
    "  status TEXT NOT NULL DEFAULT 'open',"
    "  reply_note TEXT NOT NULL DEFAULT '',"
    "  created_ms INTEGER NOT NULL,"
    "  updated_ms INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_tool_review_proj_status"
    "  ON tool_review_comment (proj_id, status, id DESC);"
    "CREATE TABLE IF NOT EXISTS tool_attach_idx ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  proj_id INTEGER NOT NULL,"
    "  bot_id INTEGER NOT NULL DEFAULT 0,"
    "  conv_id INTEGER NOT NULL DEFAULT 0,"
    "  file_path TEXT NOT NULL,"
    "  sha256 TEXT NOT NULL DEFAULT '',"
    "  mime_type TEXT NOT NULL DEFAULT 'application/octet-stream',"
    "  size_bytes INTEGER NOT NULL DEFAULT 0,"
    "  storage_mode TEXT NOT NULL DEFAULT 'ref',"
    "  created_ms INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_tool_attach_proj_bot"
    "  ON tool_attach_idx (proj_id, bot_id, created_ms DESC);"
    "CREATE TABLE IF NOT EXISTS tool_attach_policy ("
    "  id INTEGER PRIMARY KEY CHECK (id = 1),"
    "  retention_days INTEGER NOT NULL DEFAULT 30,"
    "  updated_ms INTEGER NOT NULL"
    ");"
    "INSERT OR IGNORE INTO tool_attach_policy (id, retention_days, updated_ms)"
    "  VALUES (1, 30, 0);"
    "CREATE TABLE IF NOT EXISTS tool_attach_dir ("
    "  dir_path TEXT PRIMARY KEY,"
    "  proj_id INTEGER NOT NULL,"
    "  updated_ms INTEGER NOT NULL"
    ");"};

int bf_biz_tool_migrate_db(dm_in dm_db_st *pstDb)
{
  if (NULL == pstDb)
  {
    return DM_INVALID;
  }
  return dm_db_migrate(pstDb, "biz_tool", g_apcToolMigSqls, (uint32)ARRAY_SIZE(g_apcToolMigSqls));
}

void bf__tool_acl_cache_upsert(dm_in int64 i64ID, dm_in int64 i64ProjID, dm_in bool_t bIsWhitelist,
                               dm_in const char *pcPattern, dm_in bool_t bEnabled)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;

  dm_mutex_lock(&g_stBizTool.stLock);
  for (u32I = 0u; u32I < BF_TOOL_ACL_CACHE_MAX; u32I++)
  {
    bf__tool_acl_entry_st *pstE = &g_stBizTool.astAclCache[u32I];
    if (DM_FALSE == pstE->bUsed)
    {
      if (i32Free < 0)
      {
        i32Free = (int32)u32I;
      }
      continue;
    }
    if (((i64ID > 0) && (pstE->i64ID == i64ID)) ||
        ((pstE->i64ProjID == i64ProjID) && (pstE->bIsWhitelist == bIsWhitelist) &&
         (0 == strcmp(pstE->acPattern, pcPattern))))
    {
      pstE->i64ID = i64ID;
      pstE->i64ProjID = i64ProjID;
      pstE->bIsWhitelist = bIsWhitelist;
      pstE->bEnabled = bEnabled;
      bf_str_copy(pstE->acPattern, sizeof(pstE->acPattern), pcPattern);
      dm_mutex_unlock(&g_stBizTool.stLock);
      return;
    }
  }
  if (i32Free >= 0)
  {
    bf__tool_acl_entry_st *pstSlot = &g_stBizTool.astAclCache[i32Free];
    memset(pstSlot, 0, sizeof(*pstSlot));
    pstSlot->bUsed = DM_TRUE;
    pstSlot->i64ID = i64ID;
    pstSlot->i64ProjID = i64ProjID;
    pstSlot->bIsWhitelist = bIsWhitelist;
    pstSlot->bEnabled = bEnabled;
    bf_str_copy(pstSlot->acPattern, sizeof(pstSlot->acPattern), pcPattern);
  }
  dm_mutex_unlock(&g_stBizTool.stLock);
}

void bf__tool_acl_cache_remove(dm_in int64 i64ID)
{
  uint32 u32I = 0u;

  if ((DM_FALSE == g_stBizTool.bInited) || (i64ID <= 0))
  {
    return;
  }
  dm_mutex_lock(&g_stBizTool.stLock);
  for (u32I = 0u; u32I < BF_TOOL_ACL_CACHE_MAX; u32I++)
  {
    if ((DM_TRUE == g_stBizTool.astAclCache[u32I].bUsed) &&
        (g_stBizTool.astAclCache[u32I].i64ID == i64ID))
    {
      memset(&g_stBizTool.astAclCache[u32I], 0, sizeof(g_stBizTool.astAclCache[u32I]));
      break;
    }
  }
  dm_mutex_unlock(&g_stBizTool.stLock);
}

static int bf__tool_load_caches_db(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  iRc = dm_db_prep(pstDb,
                   "SELECT id, proj_id, mode, pattern, enabled FROM tool_browser_acl "
                   "ORDER BY id ASC;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    while (DM_DB_ROW == dm_db_step(pstStmt))
    {
      int64 i64ID = dm_db_col_int64(pstStmt, 0);
      int64 i64ProjID = dm_db_col_int64(pstStmt, 1);
      const char *pcMode = dm_db_col_text(pstStmt, 2);
      const char *pcPat = dm_db_col_text(pstStmt, 3);
      bool_t bEn = (0 != dm_db_col_int(pstStmt, 4)) ? DM_TRUE : DM_FALSE;
      if ((NULL != pcMode) && (NULL != pcPat))
      {
        bool_t bWl = (0 == strcmp(pcMode, "whitelist")) ? DM_TRUE : DM_FALSE;
        bf__tool_acl_cache_upsert(i64ID, i64ProjID, bWl, pcPat, bEn);
      }
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  iRc = dm_db_prep(pstDb, "SELECT retention_days, updated_ms FROM tool_attach_policy WHERE id=1;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      dm_mutex_lock(&g_stBizTool.stLock);
      g_stBizTool.i32RetentionDays = dm_db_col_int(pstStmt, 0);
      g_stBizTool.i64PolicyUpdatedMs = dm_db_col_int64(pstStmt, 1);
      dm_mutex_unlock(&g_stBizTool.stLock);
    }
    dm_db_finalize(pstStmt);
  }
  return DM_OK;
}

int bf_biz_tool_init(dm_in const bf_biz_tool_opt_st *pstOpt)
{
  dm_db_st *pstDb = NULL;
  int iRc = DM_OK;

  if (DM_TRUE == g_stBizTool.bInited)
  {
    return DM_OK;
  }
  memset(&g_stBizTool, 0, sizeof(g_stBizTool));
  if (0 != dm_mutex_init(&g_stBizTool.stLock))
  {
    return DM_FAILD;
  }
  g_stBizTool.i32RetentionDays = BF_ATTACH_RETENTION_DEFAULT;

  if (NULL != pstOpt)
  {
    if (NULL != pstOpt->pcDataDir)
    {
      bf_str_copy(g_stBizTool.acDataDir, sizeof(g_stBizTool.acDataDir), pstOpt->pcDataDir);
    }
    g_stBizTool.pfGetHumanIdleMs = pstOpt->pfGetHumanIdleMs;
    g_stBizTool.pfExecCua = pstOpt->pfExecCua;
    g_stBizTool.pvUser = pstOpt->pvUser;
  }

  pstDb = dm_db_init_handle();
  if (NULL != pstDb)
  {
    iRc = bf_biz_tool_migrate_db(pstDb);
    if (DM_OK != iRc)
    {
      BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "TOOL_DB_MIGRATE_FAIL", .i32Rc = iRc}), NULL);
      dm_mutex_destroy(&g_stBizTool.stLock);
      memset(&g_stBizTool, 0, sizeof(g_stBizTool));
      return iRc;
    }
    (void)bf__tool_load_caches_db(pstDb);
  }

  g_stBizTool.bInited = DM_TRUE;
  (void)bf_svc_cua_mgr_init(g_stBizTool.acDataDir);
  (void)bf_tool_output_spill_cleanup(NULL, 0, 0);
  return DM_OK;
}

void bf_biz_tool_reset_account_state(void)
{
  if (DM_FALSE == g_stBizTool.bInited)
  {
    return;
  }
  bf__tool_term_fini_all();
  bf__tool_cua_reset();
  dm_mutex_lock(&g_stBizTool.stLock);
  memset(g_stBizTool.astBrowserLocks, 0, sizeof(g_stBizTool.astBrowserLocks));
  memset(g_stBizTool.abBrowserLockUsed, 0, sizeof(g_stBizTool.abBrowserLockUsed));
  memset(g_stBizTool.astAclCache, 0, sizeof(g_stBizTool.astAclCache));
  dm_crypto_zero(g_stBizTool.astTokens, sizeof(g_stBizTool.astTokens));
  dm_mutex_unlock(&g_stBizTool.stLock);
}

void bf_biz_tool_fini(void)
{
  if (DM_FALSE == g_stBizTool.bInited)
  {
    return;
  }
  bf_svc_cua_mgr_fini();
  (void)bf_tool_output_spill_cleanup(NULL, 0, 0);
  bf__tool_term_fini_all();
  bf__tool_cua_reset();
  dm_crypto_zero(g_stBizTool.astTokens, sizeof(g_stBizTool.astTokens));
  dm_mutex_destroy(&g_stBizTool.stLock);
  memset(&g_stBizTool, 0, sizeof(g_stBizTool));
}

/* ============================ 诊断快照 ============================ */

int bf_biz_tool_diag_snapshot(dm_in int64 i64NowMs, dm_out bf_tool_diag_snapshot_st *pstOut)
{
  uint32 u32I = 0u;
  int64 i64Now = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();

  if (NULL == pstOut)
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  if (DM_FALSE == g_stBizTool.bInited)
  {
    return DM_OK;
  }

  dm_mutex_lock(&g_stBizTool.stLock);
  pstOut->u32ActiveTerms = bf__tool_term_active_count();
  for (u32I = 0u; u32I < BF_PREVIEW_TOKEN_MAX; u32I++)
  {
    if ((DM_TRUE == g_stBizTool.astTokens[u32I].bUsed) &&
        (g_stBizTool.astTokens[u32I].u32UsesLeft > 0u) &&
        (i64Now <= g_stBizTool.astTokens[u32I].i64ExpireMs))
    {
      pstOut->u32ActivePreviewTokens++;
    }
  }
  for (u32I = 0u; u32I < BF_TOOL_ACL_CACHE_MAX; u32I++)
  {
    if (DM_TRUE == g_stBizTool.astAclCache[u32I].bUsed)
    {
      pstOut->u32AclRuleCount++;
    }
  }
  if ((DM_TRUE == g_stBizTool.stCuaLease.bHeld) && (i64Now < g_stBizTool.stCuaLease.i64ExpireMs))
  {
    pstOut->bCuaHeld = DM_TRUE;
    pstOut->i64CuaBotID = g_stBizTool.stCuaLease.i64BotID;
  }
  pstOut->i32RetentionDays = g_stBizTool.i32RetentionDays;
  dm_mutex_unlock(&g_stBizTool.stLock);
  return DM_OK;
}

int bf_biz_tool_attach_upsert_meta_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                      dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                      dm_in const char *pcFilePath, dm_in const char *pcSha256,
                                      dm_in const char *pcMimeType, dm_in int64 i64SizeBytes,
                                      dm_in const char *pcStorageMode, dm_out int64 *pi64IdOut)
{
  dm_stmt_st *pstStmt = NULL;
  const char *pcSha = (NULL != pcSha256) ? pcSha256 : "";
  const char *pcMime =
      ((NULL != pcMimeType) && ('\0' != pcMimeType[0])) ? pcMimeType : "application/octet-stream";
  const char *pcMode =
      ((NULL != pcStorageMode) && ('\0' != pcStorageMode[0])) ? pcStorageMode : "managed";
  int64 i64ExistID = 0;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (i64ProjID <= 0) || (NULL == pcFilePath) || ('\0' == pcFilePath[0]))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT id FROM tool_attach_idx WHERE proj_id=?1 AND "
                   "((?2 != '' AND sha256=?2) OR file_path=?3) LIMIT 1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
  (void)dm_db_bind_text(pstStmt, 2, pcSha, -1);
  (void)dm_db_bind_text(pstStmt, 3, pcFilePath, -1);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    i64ExistID = dm_db_col_int64(pstStmt, 0);
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  if (i64ExistID > 0)
  {
    if ((i64BotID > 0) || (i64ConvID > 0))
    {
      if (DM_OK == dm_db_prep(pstDb,
                              "UPDATE tool_attach_idx SET "
                              "bot_id=CASE WHEN bot_id=0 THEN ?2 ELSE bot_id END, "
                              "conv_id=CASE WHEN conv_id=0 THEN ?3 ELSE conv_id END WHERE id=?1;",
                              &pstStmt))
      {
        (void)dm_db_bind_int64(pstStmt, 1, i64ExistID);
        (void)dm_db_bind_int64(pstStmt, 2, i64BotID);
        (void)dm_db_bind_int64(pstStmt, 3, i64ConvID);
        (void)dm_db_step(pstStmt);
        dm_db_finalize(pstStmt);
      }
    }
    if (NULL != pi64IdOut)
    {
      *pi64IdOut = i64ExistID;
    }
    return DM_OK;
  }

  iRc = dm_db_prep(pstDb,
                   "INSERT INTO tool_attach_idx(proj_id, bot_id, conv_id, file_path, sha256, "
                   "mime_type, size_bytes, storage_mode, created_ms) "
                   "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9);",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
  (void)dm_db_bind_int64(pstStmt, 2, i64BotID);
  (void)dm_db_bind_int64(pstStmt, 3, i64ConvID);
  (void)dm_db_bind_text(pstStmt, 4, pcFilePath, -1);
  (void)dm_db_bind_text(pstStmt, 5, pcSha, -1);
  (void)dm_db_bind_text(pstStmt, 6, pcMime, -1);
  (void)dm_db_bind_int64(pstStmt, 7, (i64SizeBytes > 0) ? i64SizeBytes : 0);
  (void)dm_db_bind_text(pstStmt, 8, pcMode, -1);
  (void)dm_db_bind_int64(pstStmt, 9, bf_now_utc_ms());
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if ((DM_OK == iRc) && (NULL != pi64IdOut))
  {
    *pi64IdOut = dm_db_last_rowid(pstDb);
  }
  return iRc;
}
