/**
 ******************************************************************************
 * @file    bf_biz_cluster_exec_audit.c
 * @brief   BF-701 6417 跨机受控工具执行审计表（dev_tool_exec_audit）迁移、
 *          异步落库、容量滚动裁剪与 6435 dev.tool.exec.audit.list 游标分页查询。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.cluster.audit"

#include "bf_biz_cluster_priv.h"
#include "bf_mem_tags.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/mem.h>

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define BF_EXEC_AUDIT_PRUNE_STRIDE 256u
#define BF_EXEC_AUDIT_MAX_ROWS 10000
#define BF_EXEC_AUDIT_RETENTION_MS (30LL * 86400LL * 1000LL)

static uint32 g_u32ExecAuditWriteCnt = 0u;

static const char *const s_apcExecAuditMigrations[] = {
    "CREATE TABLE IF NOT EXISTS dev_tool_exec_audit ("
    "  audit_id         INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  ts_ms            INTEGER NOT NULL,"
    "  bot_id           INTEGER NOT NULL,"
    "  proj_id          INTEGER NOT NULL DEFAULT 0,"
    "  caller_device_id TEXT    NOT NULL,"
    "  target_device_id TEXT    NOT NULL,"
    "  op               TEXT    NOT NULL,"
    "  cmd_summary      TEXT    NOT NULL DEFAULT '',"
    "  exit_code        INTEGER NOT NULL DEFAULT 0,"
    "  duration_ms      INTEGER NOT NULL DEFAULT 0,"
    "  status           TEXT    NOT NULL,"
    "  error_code       INTEGER NOT NULL DEFAULT 0,"
    "  todo_id          TEXT    NOT NULL DEFAULT ''"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_dev_tool_exec_audit_ts"
    "  ON dev_tool_exec_audit (ts_ms DESC, audit_id DESC);"
    "CREATE INDEX IF NOT EXISTS idx_dev_tool_exec_audit_bot_target"
    "  ON dev_tool_exec_audit (bot_id, target_device_id, ts_ms DESC);"};

int bf__cluster_exec_audit_migrate_init(dm_in dm_db_st *pstDb)
{
  if (NULL == pstDb)
  {
    return DM_OK;
  }
  return dm_db_migrate(pstDb, "biz_cluster_exec_audit", s_apcExecAuditMigrations,
                       (uint32)ARRAY_SIZE(s_apcExecAuditMigrations));
}

static bool_t exec_audit__is_tok_char(dm_in char c)
{
  unsigned char uc = (unsigned char)c;
  if ((uc <= 0x20u) || (0x7Fu == uc) || ('"' == c) || ('\'' == c) || (',' == c) || (';' == c) ||
      (')' == c) || (']' == c) || ('}' == c))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t exec_audit__ci_prefix(dm_in const char *pcStr, dm_in const char *pcPref)
{
  size_t uI = 0u;
  for (uI = 0u; '\0' != pcPref[uI]; uI++)
  {
    if (('\0' == pcStr[uI]) ||
        (tolower((unsigned char)pcStr[uI]) != tolower((unsigned char)pcPref[uI])))
      return DM_FALSE;
  }
  return DM_TRUE;
}

static void exec_audit__append_lit(dm_out char *pcOut, dm_in size_t uCap, dm_io size_t *puPos,
                                   dm_in const char *pcLit)
{
  size_t uI = 0u;
  for (uI = 0u; ('\0' != pcLit[uI]) && ((*puPos + 1u) < uCap); uI++)
    pcOut[(*puPos)++] = pcLit[uI];
}

static void exec_audit__sanitize_summary(dm_in const char *pcRaw, dm_out char *pcOut,
                                         dm_in size_t uCap)
{
  static const char *const s_apcPem[] = {"BEGIN PRIVATE KEY",           "BEGIN RSA PRIVATE KEY",
                                         "BEGIN EC PRIVATE KEY",        "BEGIN OPENSSH PRIVATE KEY",
                                         "BEGIN ENCRYPTED PRIVATE KEY", "BEGIN DSA PRIVATE KEY",
                                         "BEGIN PGP PRIVATE KEY"};
  size_t uI = 0u;
  size_t uPos = 0u;

  if ((NULL == pcOut) || (0u == uCap))
    return;
  pcOut[0] = '\0';
  if ((NULL == pcRaw) || ('\0' == pcRaw[0]))
    return;
  for (uI = 0u; uI < ARRAY_SIZE(s_apcPem); uI++)
  {
    if (NULL != strstr(pcRaw, s_apcPem[uI]))
    {
      bf_str_copy(pcOut, uCap, "[REDACTED_KEY_MATERIAL]");
      return;
    }
  }
  uI = 0u;
  while (('\0' != pcRaw[uI]) && ((uPos + 1u) < uCap))
  {
    if (DM_TRUE == exec_audit__ci_prefix(pcRaw + uI, "bearer "))
    {
      exec_audit__append_lit(pcOut, uCap, &uPos, "Bearer [REDACTED_TOKEN]");
      uI += 7u;
      while (' ' == pcRaw[uI])
        uI++;
      while (('\0' != pcRaw[uI]) && (DM_TRUE == exec_audit__is_tok_char(pcRaw[uI])))
        uI++;
      continue;
    }
    if ((0 == strncmp(pcRaw + uI, "ghp_", 4u)) || (0 == strncmp(pcRaw + uI, "gho_", 4u)) ||
        (0 == strncmp(pcRaw + uI, "github_pat_", 11u)) ||
        ((0 == strncmp(pcRaw + uI, "sk-", 3u)) &&
         ((0u == uI) || (0 == isalnum((unsigned char)pcRaw[uI - 1u]))) &&
         (DM_TRUE == exec_audit__is_tok_char(pcRaw[uI + 3u]))))
    {
      exec_audit__append_lit(pcOut, uCap, &uPos, "[REDACTED_TOKEN]");
      while (('\0' != pcRaw[uI]) && (DM_TRUE == exec_audit__is_tok_char(pcRaw[uI])))
        uI++;
      continue;
    }
    {
      unsigned char uc = (unsigned char)pcRaw[uI++];
      pcOut[uPos++] = ((uc < 0x20u) || (0x7Fu == uc)) ? ' ' : (char)uc;
    }
  }
  pcOut[uPos] = '\0';
}

typedef struct bf__exec_audit_rec_job
{
  bf_exec_audit_item_st stItem;
  bool_t bShouldPrune;
} bf__exec_audit_rec_job_st;

static int bf__exec_audit_insert_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__exec_audit_rec_job_st *pstJ = (bf__exec_audit_rec_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstJ))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO dev_tool_exec_audit("
                   "ts_ms, bot_id, proj_id, caller_device_id, target_device_id, op, "
                   "cmd_summary, exit_code, duration_ms, status, error_code, todo_id) "
                   "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12);",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->stItem.i64TsMs);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->stItem.i64BotID);
  (void)dm_db_bind_int64(pstStmt, 3, pstJ->stItem.i64ProjID);
  (void)dm_db_bind_text(pstStmt, 4, pstJ->stItem.acCallerDeviceID, -1);
  (void)dm_db_bind_text(pstStmt, 5, pstJ->stItem.acTargetDeviceID, -1);
  (void)dm_db_bind_text(pstStmt, 6, pstJ->stItem.acOp, -1);
  (void)dm_db_bind_text(pstStmt, 7, pstJ->stItem.acCmdSummary, -1);
  (void)dm_db_bind_int(pstStmt, 8, pstJ->stItem.i32ExitCode);
  (void)dm_db_bind_int64(pstStmt, 9, pstJ->stItem.i64DurationMs);
  (void)dm_db_bind_text(pstStmt, 10, pstJ->stItem.acStatus, -1);
  (void)dm_db_bind_int(pstStmt, 11, pstJ->stItem.i32ErrorCode);
  (void)dm_db_bind_text(pstStmt, 12, pstJ->stItem.acTodoID, -1);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  if ((DM_OK == iRc) && (DM_TRUE == pstJ->bShouldPrune))
  {
    int64 i64CutMs = pstJ->stItem.i64TsMs - BF_EXEC_AUDIT_RETENTION_MS;
    if (DM_OK == dm_db_prep(pstDb,
                            "DELETE FROM dev_tool_exec_audit WHERE ts_ms < ?1 OR audit_id NOT IN "
                            "(SELECT audit_id FROM dev_tool_exec_audit ORDER BY audit_id DESC "
                            "LIMIT ?2);",
                            &pstStmt))
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64CutMs);
      (void)dm_db_bind_int(pstStmt, 2, BF_EXEC_AUDIT_MAX_ROWS);
      (void)dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  return iRc;
}

static void bf__exec_audit_insert_done(dm_in int iRc, dm_io void *pvUser)
{
  (void)iRc;
  dm_free_tag(pvUser);
}

int bf_cluster_exec_audit_record(dm_in const bf_exec_audit_item_st *pstRec)
{
  bf__exec_audit_rec_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pstRec) || ('\0' == pstRec->acOp[0]) || ('\0' == pstRec->acStatus[0]))
  {
    return DM_INVALID;
  }
  pstJ = (bf__exec_audit_rec_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->stItem = *pstRec;
  if (pstJ->stItem.i64TsMs <= 0)
  {
    pstJ->stItem.i64TsMs = bf__cluster_now_wall_ms();
  }
  if ('\0' == pstJ->stItem.acCallerDeviceID[0])
  {
    bf_str_copy(pstJ->stItem.acCallerDeviceID, sizeof(pstJ->stItem.acCallerDeviceID),
                ('\0' != g_stCluster.stStatus.acLocalDeviceID[0])
                    ? g_stCluster.stStatus.acLocalDeviceID
                    : "local");
  }
  exec_audit__sanitize_summary(pstRec->acCmdSummary, pstJ->stItem.acCmdSummary,
                               sizeof(pstJ->stItem.acCmdSummary));
  g_u32ExecAuditWriteCnt++;
  pstJ->bShouldPrune =
      (0u == (g_u32ExecAuditWriteCnt % BF_EXEC_AUDIT_PRUNE_STRIDE)) ? DM_TRUE : DM_FALSE;

  iRc = dm_db_submit(bf__exec_audit_insert_db_job, bf__exec_audit_insert_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    return (DM_LINK_ERR_STATE == iRc) ? DM_OK : iRc;
  }
  return DM_OK;
}

typedef struct bf__exec_audit_list_job
{
  bf_exec_audit_filter_st stFilter;
  bf_exec_audit_list_cb pfDone;
  void *pvUser;
  bf_exec_audit_list_res_st stRes;
} bf__exec_audit_list_job_st;

static int bf__exec_audit_list_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__exec_audit_list_job_st *pstJ = (bf__exec_audit_list_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Limit = 50u;
  uint32 u32Cap = 0u;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstJ))
  {
    return DM_INVALID;
  }
  u32Limit = (pstJ->stFilter.u32Limit > 0u) ? pstJ->stFilter.u32Limit : 50u;
  if (u32Limit > 200u)
  {
    u32Limit = 200u;
  }
  u32Cap = u32Limit + 1u;
  pstJ->stRes.pstItems = (bf_exec_audit_item_st *)dm_calloc_tag(
      u32Cap, sizeof(bf_exec_audit_item_st), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->stRes.pstItems)
  {
    return DM_ALLOC;
  }

  iRc =
      dm_db_prep(pstDb,
                 "SELECT audit_id, ts_ms, bot_id, proj_id, caller_device_id, target_device_id, op, "
                 "cmd_summary, exit_code, duration_ms, status, error_code, todo_id "
                 "FROM dev_tool_exec_audit "
                 "WHERE (?1 <= 0 OR bot_id = ?1) "
                 "AND (?2 = '' OR target_device_id = ?2) "
                 "AND (?3 = '' OR status = ?3) "
                 "AND (?4 <= 0 OR ts_ms >= ?4) "
                 "AND (?5 <= 0 OR audit_id < ?5) "
                 "ORDER BY audit_id DESC LIMIT ?6;",
                 &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->stFilter.i64BotID);
  (void)dm_db_bind_text(pstStmt, 2, pstJ->stFilter.acTargetDeviceID, -1);
  (void)dm_db_bind_text(pstStmt, 3, pstJ->stFilter.acStatus, -1);
  (void)dm_db_bind_int64(pstStmt, 4, pstJ->stFilter.i64SinceMs);
  (void)dm_db_bind_int64(pstStmt, 5, pstJ->stFilter.i64BeforeAuditID);
  (void)dm_db_bind_int(pstStmt, 6, (int)u32Cap);

  while ((pstJ->stRes.u32Count < u32Cap) && (DM_DB_ROW == (iRc = dm_db_step(pstStmt))))
  {
    bf_exec_audit_item_st *pstIt = &pstJ->stRes.pstItems[pstJ->stRes.u32Count++];
    pstIt->i64AuditID = dm_db_col_int64(pstStmt, 0);
    pstIt->i64TsMs = dm_db_col_int64(pstStmt, 1);
    pstIt->i64BotID = dm_db_col_int64(pstStmt, 2);
    pstIt->i64ProjID = dm_db_col_int64(pstStmt, 3);
    bf_str_copy(pstIt->acCallerDeviceID, sizeof(pstIt->acCallerDeviceID),
                dm_db_col_text(pstStmt, 4));
    bf_str_copy(pstIt->acTargetDeviceID, sizeof(pstIt->acTargetDeviceID),
                dm_db_col_text(pstStmt, 5));
    bf_str_copy(pstIt->acOp, sizeof(pstIt->acOp), dm_db_col_text(pstStmt, 6));
    bf_str_copy(pstIt->acCmdSummary, sizeof(pstIt->acCmdSummary), dm_db_col_text(pstStmt, 7));
    pstIt->i32ExitCode = dm_db_col_int(pstStmt, 8);
    pstIt->i64DurationMs = dm_db_col_int64(pstStmt, 9);
    bf_str_copy(pstIt->acStatus, sizeof(pstIt->acStatus), dm_db_col_text(pstStmt, 10));
    pstIt->i32ErrorCode = dm_db_col_int(pstStmt, 11);
    bf_str_copy(pstIt->acTodoID, sizeof(pstIt->acTodoID), dm_db_col_text(pstStmt, 12));
  }
  dm_db_finalize(pstStmt);
  if ((DM_DB_DONE == iRc) || (DM_DB_ROW == iRc) || (DM_OK == iRc))
  {
    iRc = DM_OK;
    if (pstJ->stRes.u32Count > u32Limit)
    {
      pstJ->stRes.u32Count = u32Limit;
      pstJ->stRes.bHasMore = DM_TRUE;
    }
    if (pstJ->stRes.u32Count > 0u)
    {
      pstJ->stRes.i64NextBeforeAuditID = pstJ->stRes.pstItems[pstJ->stRes.u32Count - 1u].i64AuditID;
    }
  }
  return iRc;
}

static void bf__exec_audit_list_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__exec_audit_list_job_st *pstJ = (bf__exec_audit_list_job_st *)pvUser;

  if (NULL == pstJ)
  {
    return;
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, (DM_OK == iRc) ? &pstJ->stRes : NULL, pstJ->pvUser);
  }
  dm_free_tag(pstJ->stRes.pstItems);
  dm_free_tag(pstJ);
}

int bf_cluster_exec_audit_list(dm_in const bf_exec_audit_filter_st *pstFilter,
                               dm_in bf_exec_audit_list_cb pfDone, dm_io void *pvUser)
{
  bf__exec_audit_list_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (NULL == pfDone)
  {
    return DM_INVALID;
  }
  pstJ = (bf__exec_audit_list_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  if (NULL != pstFilter)
  {
    pstJ->stFilter = *pstFilter;
  }
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf__exec_audit_list_db_job, bf__exec_audit_list_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}
