/**
 ******************************************************************************
 * @file    bf_biz_chat_ddl_inc.h
 * @brief   B2 对话编排模块 14 张独占表 DDL 与幂等迁移数组（仅由 bf_biz_chat.c 包含）。
 ******************************************************************************
 */
#ifndef BF_BIZ_CHAT_DDL_INC_H
#define BF_BIZ_CHAT_DDL_INC_H

static const char *const g_apcChatMigSqls[] = {
    /* 1. chat_role */
    "CREATE TABLE IF NOT EXISTS chat_role ("
    "  id          INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  role_uid    TEXT    NOT NULL UNIQUE,"
    "  proj_id     INTEGER NOT NULL,"
    "  name        TEXT    NOT NULL,"
    "  role_prompt TEXT    NOT NULL DEFAULT '',"
    "  created_ms  INTEGER NOT NULL,"
    "  updated_ms  INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_chat_role_proj ON chat_role (proj_id);"
    /* 2. chat_group */
    "CREATE TABLE IF NOT EXISTS chat_group ("
    "  id          INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  group_uid   TEXT    NOT NULL UNIQUE,"
    "  proj_id     INTEGER NOT NULL,"
    "  name        TEXT    NOT NULL,"
    "  collapsed   INTEGER NOT NULL DEFAULT 0,"
    "  sort_order  INTEGER NOT NULL DEFAULT 0,"
    "  created_ms  INTEGER NOT NULL,"
    "  updated_ms  INTEGER NOT NULL,"
    "  UNIQUE (proj_id, name)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_chat_group_proj ON chat_group (proj_id, sort_order ASC);"
    /* 3. chat_bot */
    "CREATE TABLE IF NOT EXISTS chat_bot ("
    "  id              INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  bot_uid         TEXT    NOT NULL UNIQUE,"
    "  proj_id         INTEGER NOT NULL,"
    "  role_id         INTEGER NOT NULL DEFAULT 0,"
    "  group_id        INTEGER NOT NULL DEFAULT 0,"
    "  name            TEXT    NOT NULL,"
    "  avatar_json     TEXT    NOT NULL DEFAULT '{}',"
    "  pinned          INTEGER NOT NULL DEFAULT 0,"
    "  hidden          INTEGER NOT NULL DEFAULT 0,"
    "  sort_order      INTEGER NOT NULL DEFAULT 0,"
    "  handoff_summary INTEGER NOT NULL DEFAULT 1,"
    "  exec_device_id  TEXT    NOT NULL DEFAULT '',"
    "  bind_epoch      INTEGER NOT NULL DEFAULT 1,"
    "  created_ms      INTEGER NOT NULL,"
    "  updated_ms      INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_chat_bot_proj_sort"
    "  ON chat_bot (proj_id, hidden, pinned DESC, sort_order ASC, id ASC);"
    "CREATE INDEX IF NOT EXISTS idx_chat_bot_exec_dev ON chat_bot (exec_device_id);"
    /* 4. chat_bot_device_binding */
    "CREATE TABLE IF NOT EXISTS chat_bot_device_binding ("
    "  bot_id       INTEGER NOT NULL,"
    "  device_id    TEXT    NOT NULL,"
    "  vendor       TEXT    NOT NULL DEFAULT 'agy',"
    "  model        TEXT    NOT NULL DEFAULT '',"
    "  effort       TEXT    NOT NULL DEFAULT 'medium',"
    "  perm_mode    TEXT    NOT NULL DEFAULT 'default',"
    "  service_tier TEXT    NOT NULL DEFAULT '',"
    "  enabled      INTEGER NOT NULL DEFAULT 1,"
    "  extra_json   TEXT    NOT NULL DEFAULT '{}',"
    "  updated_ms   INTEGER NOT NULL,"
    "  PRIMARY KEY (bot_id, device_id)"
    ");"
    /* 5. chat_conv */
    "CREATE TABLE IF NOT EXISTS chat_conv ("
    "  id            INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  conv_uid      TEXT    NOT NULL UNIQUE,"
    "  proj_id       INTEGER NOT NULL,"
    "  kind          TEXT    NOT NULL,"
    "  title         TEXT    NOT NULL DEFAULT '',"
    "  group_id      INTEGER NOT NULL DEFAULT 0,"
    "  pinned        INTEGER NOT NULL DEFAULT 0,"
    "  dissolved     INTEGER NOT NULL DEFAULT 0,"
    "  last_seq      INTEGER NOT NULL DEFAULT 0,"
    "  last_read_seq INTEGER NOT NULL DEFAULT 0,"
    "  last_msg_ms   INTEGER NOT NULL DEFAULT 0,"
    "  created_ms    INTEGER NOT NULL,"
    "  updated_ms    INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_chat_conv_proj_time"
    "  ON chat_conv (proj_id, dissolved, pinned DESC, last_msg_ms DESC);"
    /* 6. chat_conv_member */
    "CREATE TABLE IF NOT EXISTS chat_conv_member ("
    "  conv_id   INTEGER NOT NULL,"
    "  bot_id    INTEGER NOT NULL,"
    "  joined_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (conv_id, bot_id)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_chat_conv_member_bot ON chat_conv_member (bot_id, conv_id);"
    /* 7. chat_msg */
    "CREATE TABLE IF NOT EXISTS chat_msg ("
    "  id               INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  msg_uid          TEXT    NOT NULL UNIQUE,"
    "  conv_id          INTEGER NOT NULL,"
    "  conv_seq         INTEGER NOT NULL,"
    "  client_msg_id    TEXT    NOT NULL DEFAULT '',"
    "  sender_type      TEXT    NOT NULL,"
    "  sender_bot_id    INTEGER NOT NULL DEFAULT 0,"
    "  msg_kind         TEXT    NOT NULL DEFAULT 'text',"
    "  body_text        TEXT    NOT NULL DEFAULT '',"
    "  card_json        TEXT    NOT NULL DEFAULT '{}',"
    "  attachments_json TEXT    NOT NULL DEFAULT '[]',"
    "  queue_state      TEXT    NOT NULL DEFAULT 'SENT',"
    "  reply_to_msg_id  INTEGER NOT NULL DEFAULT 0,"
    "  fed_turn_id      INTEGER NOT NULL DEFAULT 0,"
    "  turn_id          INTEGER NOT NULL DEFAULT 0,"
    "  status           TEXT    NOT NULL DEFAULT 'done',"
    "  origin_device_id TEXT    NOT NULL DEFAULT '',"
    "  created_ms       INTEGER NOT NULL,"
    "  updated_ms       INTEGER NOT NULL,"
    "  UNIQUE (conv_id, conv_seq)"
    ");"
    "CREATE UNIQUE INDEX IF NOT EXISTS idx_chat_msg_client_dedup"
    "  ON chat_msg (conv_id, client_msg_id) WHERE client_msg_id != '';"
    "CREATE INDEX IF NOT EXISTS idx_chat_msg_queue"
    "  ON chat_msg (conv_id, queue_state, conv_seq ASC) WHERE queue_state = 'QUEUED';"
    "CREATE INDEX IF NOT EXISTS idx_chat_msg_fed_turn"
    "  ON chat_msg (conv_id, fed_turn_id) WHERE fed_turn_id > 0;"
    /* 8. chat_turn */
    "CREATE TABLE IF NOT EXISTS chat_turn ("
    "  id               INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  turn_uid         TEXT    NOT NULL UNIQUE,"
    "  proj_id          INTEGER NOT NULL,"
    "  conv_id          INTEGER NOT NULL,"
    "  bot_id           INTEGER NOT NULL,"
    "  exec_device_id   TEXT    NOT NULL DEFAULT '',"
    "  bind_epoch       INTEGER NOT NULL DEFAULT 1,"
    "  trigger_by       TEXT    NOT NULL DEFAULT 'human',"
    "  fed_msg_ids_json TEXT    NOT NULL DEFAULT '[]',"
    "  reply_msg_id     INTEGER NOT NULL DEFAULT 0,"
    "  chain_depth      INTEGER NOT NULL DEFAULT 0,"
    "  chain_count      INTEGER NOT NULL DEFAULT 0,"
    "  status           TEXT    NOT NULL DEFAULT 'queued',"
    "  error_code       INTEGER NOT NULL DEFAULT 0,"
    "  error_msg        TEXT    NOT NULL DEFAULT '',"
    "  steps_json       TEXT    NOT NULL DEFAULT '[]',"
    "  usage_json       TEXT    NOT NULL DEFAULT '{}',"
    "  started_ms       INTEGER NOT NULL,"
    "  finished_ms      INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_chat_turn_conv_status ON chat_turn (conv_id, status);"
    "CREATE INDEX IF NOT EXISTS idx_chat_turn_bot_active ON chat_turn (bot_id, status);"
    /* 9. chat_unread_pending */
    "CREATE TABLE IF NOT EXISTS chat_unread_pending ("
    "  id               INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  conv_id          INTEGER NOT NULL,"
    "  bot_id           INTEGER NOT NULL,"
    "  msg_id           INTEGER NOT NULL,"
    "  conv_seq         INTEGER NOT NULL,"
    "  want_wake        INTEGER NOT NULL DEFAULT 0,"
    "  chain_depth      INTEGER NOT NULL DEFAULT 0,"
    "  chain_count      INTEGER NOT NULL DEFAULT 0,"
    "  consumed_turn_id INTEGER NOT NULL DEFAULT 0,"
    "  created_ms       INTEGER NOT NULL,"
    "  UNIQUE (conv_id, bot_id, msg_id)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_chat_unread_pending_wake"
    "  ON chat_unread_pending (bot_id, consumed_turn_id, want_wake, conv_seq ASC);"
    /* 10. chat_session_ref */
    "CREATE TABLE IF NOT EXISTS chat_session_ref ("
    "  id             INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  bot_id         INTEGER NOT NULL,"
    "  conv_id        INTEGER NOT NULL,"
    "  device_id      TEXT    NOT NULL,"
    "  vendor         TEXT    NOT NULL,"
    "  native_sess_id TEXT    NOT NULL,"
    "  cwd_norm       TEXT    NOT NULL DEFAULT '',"
    "  skip_perms     INTEGER NOT NULL DEFAULT 0,"
    "  created_ms     INTEGER NOT NULL,"
    "  updated_ms     INTEGER NOT NULL,"
    "  UNIQUE (bot_id, conv_id, device_id, vendor)"
    ");"
    /* 11. chat_mem_global */
    "CREATE TABLE IF NOT EXISTS chat_mem_global ("
    "  id         INTEGER PRIMARY KEY CHECK (id = 1),"
    "  content    TEXT    NOT NULL DEFAULT '',"
    "  updated_ms INTEGER NOT NULL"
    ");"
    /* 12. chat_mem_bot */
    "CREATE TABLE IF NOT EXISTS chat_mem_bot ("
    "  bot_id     INTEGER PRIMARY KEY,"
    "  content    TEXT    NOT NULL DEFAULT '',"
    "  updated_ms INTEGER NOT NULL"
    ");"
    /* 13. chat_legacy_map */
    "CREATE TABLE IF NOT EXISTS chat_legacy_map ("
    "  source_tag  TEXT    NOT NULL,"
    "  entity_type TEXT    NOT NULL,"
    "  legacy_key  TEXT    NOT NULL,"
    "  new_id      INTEGER NOT NULL,"
    "  imported_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (source_tag, entity_type, legacy_key)"
    ");"
    /* 14. chat_import_log */
    "CREATE TABLE IF NOT EXISTS chat_import_log ("
    "  id           INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  source_tag   TEXT    NOT NULL,"
    "  backup_path  TEXT    NOT NULL,"
    "  summary_json TEXT    NOT NULL,"
    "  created_ms   INTEGER NOT NULL"
    ");",
    /* BF-385: chat_msg 持久化思考过程正文与耗时（毫秒） */
    ("ALTER TABLE chat_msg ADD COLUMN thinking_text TEXT NOT NULL DEFAULT '';"
     "ALTER TABLE chat_msg ADD COLUMN thinking_ms INTEGER NOT NULL DEFAULT 0;"),
    /* P1-#4: chat_bot 持久化岗位名称 role_name */
    "ALTER TABLE chat_bot ADD COLUMN role_name TEXT NOT NULL DEFAULT '';",
    /* Migration #4 (BF-490): 双表水位与换班交接单持久化 */
    ("ALTER TABLE chat_session_ref ADD COLUMN compact_count INTEGER NOT NULL DEFAULT 0;"
     "ALTER TABLE chat_session_ref ADD COLUMN watermark_zone TEXT NOT NULL DEFAULT 'GREEN';"
     "ALTER TABLE chat_session_ref ADD COLUMN last_handoff_ms INTEGER NOT NULL DEFAULT 0;"
     "ALTER TABLE chat_session_ref ADD COLUMN last_compact_ms INTEGER NOT NULL DEFAULT 0;"
     "ALTER TABLE chat_session_ref ADD COLUMN handoff_count INTEGER NOT NULL DEFAULT 0;"
     "ALTER TABLE chat_bot ADD COLUMN handoff_summary_text TEXT NOT NULL DEFAULT '';"
     "ALTER TABLE chat_bot ADD COLUMN handoff_updated_ms INTEGER NOT NULL DEFAULT 0;"),
    /* Migration #5 (BF-497): 消息穿插时间线 blocks_json 与完成时间戳 finished_at_ms */
    ("ALTER TABLE chat_msg ADD COLUMN blocks_json TEXT NOT NULL DEFAULT '[]';"
     "ALTER TABLE chat_msg ADD COLUMN finished_at_ms INTEGER NOT NULL DEFAULT 0;"),
    /* Migration #6 (BF-533/BF-532): 按 (bot_id, conv_id) 软重置持久化交接单 */
    ("ALTER TABLE chat_session_ref ADD COLUMN handoff_pending_inject INTEGER NOT NULL DEFAULT 0;"
     "ALTER TABLE chat_session_ref ADD COLUMN handoff_summary_text TEXT NOT NULL DEFAULT '';"
     "ALTER TABLE chat_session_ref ADD COLUMN handoff_meta_json TEXT NOT NULL DEFAULT '{}';"),
    /* Migration #7 (BF-598): Bot 跨全会话最近 done 回合覆盖索引 */
    "CREATE INDEX IF NOT EXISTS idx_chat_turn_bot_done"
    "  ON chat_turn (bot_id, status, finished_ms DESC);",
    /* Migration #8 (BF-613): 动态扩缩容临时分身持久化列与覆盖索引 */
    ("ALTER TABLE chat_bot ADD COLUMN parent_bot_uid TEXT NOT NULL DEFAULT '';"
     "ALTER TABLE chat_bot ADD COLUMN ephemeral INTEGER NOT NULL DEFAULT 0;"
     "ALTER TABLE chat_bot ADD COLUMN retired_ms INTEGER NOT NULL DEFAULT 0;"
     "CREATE INDEX IF NOT EXISTS idx_chat_bot_parent_retired"
     "  ON chat_bot (proj_id, parent_bot_uid, ephemeral, retired_ms DESC);"
     "CREATE INDEX IF NOT EXISTS idx_chat_bot_active_ephemeral"
     "  ON chat_bot (proj_id, ephemeral, retired_ms)"
     "  WHERE ephemeral = 1 AND retired_ms = 0;"),
    /* Migration #9 (BF-622 F-1a): 单 Session 升级版本号锚点（无损表重建与索引由
     * bf_chat__migrate_session_ref_v9_init 事务内原地重建 chat_session_ref 完成，
     * 避免部分旧库仅含子集表时迁移中断） */
    "SELECT 1;",
    /* Migration #10: 三级组织层级（一级项目管理/工头/岗位分身）持久化 org_role 列 */
    "ALTER TABLE chat_bot ADD COLUMN org_role TEXT NOT NULL DEFAULT 'worker';",
    /* Migration #11 (BF-638 P0-1/P1-4): chat_msg 全局 turn_uid/fed_turn_uid 版本号锚点
     * （实际列添加、局部索引与历史回填由 bf_chat__migrate_msg_turn_uid_v11_init 幂等执行，
     * 避免部分旧库仅含子集表时迁移中断） */
    "SELECT 1;",
    /* Migration #12 (BF-650): chat_mem_global 全局 AGENTS.md 列版本号锚点
     * （实际 4 列由 bf_chat_global_rules_migrate_v12_init 通过 PRAGMA table_info 幂等添加） */
    "SELECT 1;",
    /* Migration #13 (BF-715): chat_bot.vault_fill_mask 显式代填权限版本号锚点
     * （实际原子列迁移与精确标签回填由 bf_chat__migrate_vault_fill_v13_init 幂等执行） */
    "SELECT 1;",
    /* Migration #14 (BF-869): Bot 跨会话权威时间线覆盖索引版本号锚点
     * （实际索引由 bf_chat__migrate_msg_timeline_idx_v14_init 在确认 chat_msg 表存在后幂等创建，
     * 避免极简旧库缺少 chat_msg 表时迁移中断） */
    "SELECT 1;",
    /* Migration #15 (T4-ISS-07): chat_role.mcp_bindings_json 声明式角色->MCP 绑定列版本号锚点
     * （实际列由 bf_chat__migrate_role_mcp_v15_init 通过 PRAGMA table_info(chat_role) 幂等添加） */
    "SELECT 1;"};

#endif /* BF_BIZ_CHAT_DDL_INC_H */
