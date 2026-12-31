/**
 ******************************************************************************
 * @file    bf_biz_task_ddl_inc.h
 * @brief   B3 任务看板/批次/决策/定时/暂停 5 表 DDL 与 task_pause v2 幂等迁移。
 ******************************************************************************
 */
#ifndef BF_BIZ_TASK_DDL_INC_H
#define BF_BIZ_TASK_DDL_INC_H

#include "bf_biz_task_priv.h"

#include <stdio.h>
#include <string.h>

/* ======================== 5 张独占表 DDL（04 册 §3.2 + BF-638 Mig #2） ======================== */

static const char *const g_apcTaskMigSqls[] = {
    "CREATE TABLE IF NOT EXISTS task_item ("
    "  id              INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  task_uid        TEXT    NOT NULL UNIQUE,"
    "  proj_id         INTEGER NOT NULL,"
    "  batch_id        INTEGER NOT NULL DEFAULT 0,"
    "  upstream_id     INTEGER NOT NULL DEFAULT 0,"
    "  assignee_bot_id INTEGER NOT NULL,"
    "  stage           TEXT    NOT NULL DEFAULT '制作',"
    "  title           TEXT    NOT NULL,"
    "  description     TEXT    NOT NULL DEFAULT '',"
    "  accept_criteria TEXT    NOT NULL DEFAULT '',"
    "  status          TEXT    NOT NULL DEFAULT 'TODO',"
    "  progress_pct    INTEGER NOT NULL DEFAULT 0,"
    "  submit_note     TEXT    NOT NULL DEFAULT '',"
    "  reject_reason   TEXT    NOT NULL DEFAULT '',"
    "  reject_count    INTEGER NOT NULL DEFAULT 0,"
    "  created_ms      INTEGER NOT NULL,"
    "  updated_ms      INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_task_item_proj_status"
    "  ON task_item (proj_id, status, id DESC);"
    "CREATE INDEX IF NOT EXISTS idx_task_item_upstream"
    "  ON task_item (upstream_id) WHERE upstream_id > 0;"
    "CREATE INDEX IF NOT EXISTS idx_task_item_batch"
    "  ON task_item (batch_id) WHERE batch_id > 0;"
    "CREATE TABLE IF NOT EXISTS task_batch ("
    "  id              INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  batch_uid       TEXT    NOT NULL UNIQUE,"
    "  proj_id         INTEGER NOT NULL,"
    "  title           TEXT    NOT NULL,"
    "  mode            TEXT    NOT NULL DEFAULT 'ALL',"
    "  quorum_cnt      INTEGER NOT NULL DEFAULT 0,"
    "  total_cnt       INTEGER NOT NULL,"
    "  done_cnt        INTEGER NOT NULL DEFAULT 0,"
    "  wakeup_bot_id   INTEGER NOT NULL,"
    "  timeout_ms      INTEGER NOT NULL DEFAULT 0,"
    "  status          TEXT    NOT NULL DEFAULT 'OPEN',"
    "  created_ms      INTEGER NOT NULL,"
    "  updated_ms      INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_task_batch_proj ON task_batch (proj_id, status);"
    "CREATE TABLE IF NOT EXISTS task_decision ("
    "  id              INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  decision_uid    TEXT    NOT NULL UNIQUE,"
    "  proj_id         INTEGER NOT NULL,"
    "  conv_id         INTEGER NOT NULL DEFAULT 0,"
    "  bot_id          INTEGER NOT NULL DEFAULT 0,"
    "  title           TEXT    NOT NULL,"
    "  context_text    TEXT    NOT NULL DEFAULT '',"
    "  options_json    TEXT    NOT NULL DEFAULT '[]',"
    "  required        INTEGER NOT NULL DEFAULT 1,"
    "  status          TEXT    NOT NULL DEFAULT 'OPEN',"
    "  answer_opt      TEXT    NOT NULL DEFAULT '',"
    "  answer_note     TEXT    NOT NULL DEFAULT '',"
    "  m4_todo_id      TEXT    NOT NULL DEFAULT '',"
    "  expire_ms       INTEGER NOT NULL DEFAULT 0,"
    "  created_ms      INTEGER NOT NULL,"
    "  updated_ms      INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_task_decision_proj_status"
    "  ON task_decision (proj_id, status, id DESC);"
    "CREATE TABLE IF NOT EXISTS task_schedule ("
    "  id              INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  sched_uid       TEXT    NOT NULL UNIQUE,"
    "  proj_id         INTEGER NOT NULL,"
    "  bot_id          INTEGER NOT NULL,"
    "  expr            TEXT    NOT NULL,"
    "  prompt          TEXT    NOT NULL,"
    "  enabled         INTEGER NOT NULL DEFAULT 1,"
    "  last_run_ms     INTEGER NOT NULL DEFAULT 0,"
    "  next_run_ms     INTEGER NOT NULL DEFAULT 0,"
    "  created_ms      INTEGER NOT NULL,"
    "  updated_ms      INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_task_schedule_proj ON task_schedule (proj_id, enabled);"
    "CREATE TABLE IF NOT EXISTS task_pause ("
    "  scope_type      TEXT    NOT NULL,"
    "  scope_id        TEXT    NOT NULL,"
    "  proj_id         INTEGER NOT NULL,"
    "  reason          TEXT    NOT NULL DEFAULT '',"
    "  paused_ms       INTEGER NOT NULL,"
    "  PRIMARY KEY (scope_type, scope_id)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_task_pause_proj ON task_pause (proj_id, scope_type);",
    /* Migration #2 anchor: task_pause.scope_uid & 4-scope backfill run idempotently in init */
    "SELECT 1;",
    /* Migration #3 (BF-639): keyset covering index for paginated task_item sync */
    ("CREATE INDEX IF NOT EXISTS idx_task_item_created_uid"
     "  ON task_item (created_ms ASC, task_uid ASC);"),
    /* Migration #4 (BE-AUD-02): covering index for per-project ACCEPTED throughput windows */
    ("CREATE INDEX IF NOT EXISTS idx_task_item_proj_status_upd"
     "  ON task_item (proj_id, status, updated_ms DESC);")};

static bool_t task__ddl_table_exists_init(dm_in dm_db_st *pstDb, dm_in const char *pcTable)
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

static bool_t task__ddl_table_has_col_init(dm_in dm_db_st *pstDb, dm_in const char *pcTable,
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

/* BF-638 Migration #2 (P2-2 / R-3): add scope_uid to task_pause & backfill all 4 real scopes */
static void task__migrate_pause_uid_v2_init(dm_in dm_db_st *pstDb)
{
  if (NULL == pstDb)
  {
    return;
  }
  if (DM_FALSE == task__ddl_table_has_col_init(pstDb, "task_pause", "scope_uid"))
  {
    (void)dm_db_exec(pstDb,
                     "ALTER TABLE task_pause ADD COLUMN scope_uid TEXT NOT NULL DEFAULT '';");
  }
  (void)dm_db_exec(pstDb, "CREATE INDEX IF NOT EXISTS idx_task_pause_scope_uid "
                          "ON task_pause (scope_type, scope_uid) WHERE scope_uid != '';");

  if (DM_TRUE == task__ddl_table_exists_init(pstDb, "chat_bot"))
  {
    (void)dm_db_exec(
        pstDb, "UPDATE task_pause SET scope_uid = COALESCE("
               "(SELECT b.bot_uid FROM chat_bot b WHERE CAST(b.id AS TEXT) = task_pause.scope_id "
               "OR b.bot_uid = task_pause.scope_id LIMIT 1), '') "
               "WHERE scope_type = 'bot' AND scope_uid = '';");
  }
  if (DM_TRUE == task__ddl_table_exists_init(pstDb, "task_item"))
  {
    (void)dm_db_exec(
        pstDb, "UPDATE task_pause SET scope_uid = COALESCE("
               "(SELECT t.task_uid FROM task_item t WHERE CAST(t.id AS TEXT) = task_pause.scope_id "
               "OR t.task_uid = task_pause.scope_id LIMIT 1), '') "
               "WHERE scope_type = 'task' AND scope_uid = '';");
  }
  if (DM_TRUE == task__ddl_table_exists_init(pstDb, "chat_proj"))
  {
    (void)dm_db_exec(pstDb, "UPDATE task_pause SET scope_uid = COALESCE("
                            "(SELECT p.proj_uid FROM chat_proj p WHERE p.id = task_pause.proj_id "
                            "OR p.proj_uid = task_pause.scope_id LIMIT 1), scope_id) "
                            "WHERE scope_type = 'project' AND scope_uid = '';");
    (void)dm_db_exec(
        pstDb,
        "UPDATE task_pause SET scope_uid = "
        "(SELECT p.proj_uid FROM chat_proj p WHERE p.id = task_pause.proj_id LIMIT 1) || ':' || "
        "CASE WHEN instr(scope_id, ':') > 0 "
        "THEN substr(scope_id, instr(scope_id, ':') + 1) ELSE scope_id END "
        "WHERE scope_type = 'stage' AND scope_uid = '' "
        "AND EXISTS (SELECT 1 FROM chat_proj p "
        "WHERE p.id = task_pause.proj_id AND p.proj_uid != '');");
  }
}

#endif /* BF_BIZ_TASK_DDL_INC_H */
