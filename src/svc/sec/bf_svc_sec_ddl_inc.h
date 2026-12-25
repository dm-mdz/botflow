/**
 ******************************************************************************
 * @file    bf_svc_sec_ddl_inc.h
 * @brief   M4 安全与审批服务 5 张独占表 DDL（供 bf_svc_sec.c 唯一包含，复用
 *          bf_biz_chat_ddl_inc.h 范式）。
 ******************************************************************************
 */
#ifndef BF_SVC_SEC_DDL_INC_H
#define BF_SVC_SEC_DDL_INC_H

/* ======================== 5 张独占表 DDL（03 册 §1.1） ======================== */

static const char *const g_apcSecMigSqls[] = {
    "CREATE TABLE IF NOT EXISTS sec_gate_pending ("
    "  todo_id          TEXT    PRIMARY KEY,"
    "  kind             TEXT    NOT NULL,"
    "  status           TEXT    NOT NULL DEFAULT 'pending',"
    "  proj_id          INTEGER NOT NULL DEFAULT 0,"
    "  conv_id          INTEGER NOT NULL DEFAULT 0,"
    "  bot_id           INTEGER NOT NULL DEFAULT 0,"
    "  turn_id          INTEGER NOT NULL DEFAULT 0,"
    "  title            TEXT    NOT NULL DEFAULT '',"
    "  scope            TEXT    NOT NULL DEFAULT '',"
    "  scope_pattern    TEXT    NOT NULL DEFAULT '',"
    "  options_json     TEXT    NOT NULL DEFAULT '{}',"
    "  origin_device_id TEXT    NOT NULL DEFAULT 'local',"
    "  action           TEXT    NOT NULL DEFAULT '',"
    "  answer_json      TEXT    NOT NULL DEFAULT '',"
    "  ref_id           TEXT    NOT NULL DEFAULT '',"
    "  note             TEXT    NOT NULL DEFAULT '',"
    "  actor_bot_id     INTEGER NOT NULL DEFAULT 0,"
    "  version          INTEGER NOT NULL DEFAULT 1,"
    "  created_ms       INTEGER NOT NULL,"
    "  updated_ms       INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_sec_gate_pending_status"
    "  ON sec_gate_pending (status, created_ms ASC);"
    "CREATE INDEX IF NOT EXISTS idx_sec_gate_pending_proj_turn"
    "  ON sec_gate_pending (proj_id, turn_id);"
    "CREATE TABLE IF NOT EXISTS sec_grant ("
    "  id           INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  proj_id      INTEGER NOT NULL,"
    "  bot_id       INTEGER NOT NULL DEFAULT 0,"
    "  tool_or_cmd  TEXT    NOT NULL,"
    "  pattern      TEXT    NOT NULL,"
    "  created_ms   INTEGER NOT NULL,"
    "  UNIQUE (proj_id, bot_id, tool_or_cmd, pattern)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_sec_grant_proj_bot"
    "  ON sec_grant (proj_id, bot_id);"
    "CREATE TABLE IF NOT EXISTS sec_delegate_rule ("
    "  proj_id      INTEGER NOT NULL,"
    "  bot_id       INTEGER NOT NULL,"
    "  scope_mask   INTEGER NOT NULL DEFAULT 0,"
    "  enabled      INTEGER NOT NULL DEFAULT 1,"
    "  updated_ms   INTEGER NOT NULL,"
    "  PRIMARY KEY (proj_id, bot_id)"
    ");"
    "CREATE TABLE IF NOT EXISTS sec_vault_item ("
    "  id           INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  ref_id       TEXT    NOT NULL UNIQUE,"
    "  scope        TEXT    NOT NULL DEFAULT '',"
    "  username     TEXT    NOT NULL DEFAULT '',"
    "  note         TEXT    NOT NULL DEFAULT '',"
    "  updated_ms   INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_sec_vault_scope"
    "  ON sec_vault_item (scope);"
    "CREATE TABLE IF NOT EXISTS sec_audit_log ("
    "  id           INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  proj_id      INTEGER NOT NULL DEFAULT 0,"
    "  bot_id       INTEGER NOT NULL DEFAULT 0,"
    "  turn_id      INTEGER NOT NULL DEFAULT 0,"
    "  kind         TEXT    NOT NULL,"
    "  action       TEXT    NOT NULL,"
    "  actor_type   TEXT    NOT NULL,"
    "  actor_id     TEXT    NOT NULL DEFAULT '',"
    "  summary      TEXT    NOT NULL DEFAULT '',"
    "  note         TEXT    NOT NULL DEFAULT '',"
    "  created_ms   INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_sec_audit_proj_time"
    "  ON sec_audit_log (proj_id, created_ms DESC);",
    /* Migration #2 (BF-638 P2-3): sec_gate_pending 持久化全局 turn_uid */
    "ALTER TABLE sec_gate_pending ADD COLUMN turn_uid TEXT NOT NULL DEFAULT '';"};

#endif /* BF_SVC_SEC_DDL_INC_H */
