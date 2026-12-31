/**
 ******************************************************************************
 * @file    bf_api_mcp_registry.c
 * @brief   L4 本地 MCP 服务 41 项内置工具静态元数据注册表（从 bf_api_mcp.c 迁出）。
 ******************************************************************************
 */

#include "bf_api_mcp_priv.h"
#include "bf_api_mcp_schemas_browser.inc"
#include "bf_api_mcp_schemas_sec.inc"

#define BF_MCP_SCHEMA_WORKER_SPAWN                                                                 \
  "{\"type\":\"object\",\"properties\":{"                                                          \
  "\"parent_bot_id\":{\"type\":\"integer\",\"description\":"                                       \
  "\"Anchor (non-ephemeral) parent bot ID in current project\"},"                                  \
  "\"parent_bot_uid\":{\"type\":\"string\",\"description\":"                                       \
  "\"Alternative stable parent bot UID\"},"                                                        \
  "\"label\":{\"type\":\"string\",\"description\":"                                                \
  "\"Optional worker name or suffix (auto-numbered <parent>-2/-3 if omitted)\"},"                  \
  "\"work_dir\":{\"type\":\"string\",\"description\":"                                             \
  "\"Optional isolated local worktree directory on target exec_device_id\"},"                      \
  "\"exec_device_id\":{\"type\":\"string\",\"description\":"                                       \
  "\"Optional execution device ID (defaults to parent exec_device_id; control_only forbidden)\"}," \
  "\"perm_mode\":{\"type\":\"string\",\"description\":"                                            \
  "\"Optional permission mode (must not exceed parent perm_mode)\"},"                              \
  "\"allow_cooled_down\":{\"type\":\"boolean\",\"description\":"                                   \
  "\"Manager-only: allow spawning onto a cooled-down (device, vendor) with cooldown_warning "      \
  "(default false)\"}"                                                                             \
  "},\"anyOf\":[{\"required\":[\"parent_bot_id\"]},{\"required\":[\"parent_bot_uid\"]}]}"

#define BF_MCP_SCHEMA_WORKER_RETIRE                                                                \
  "{\"type\":\"object\",\"properties\":{"                                                          \
  "\"bot_id\":{\"type\":\"integer\",\"description\":\"Target ephemeral worker bot ID\"},"          \
  "\"bot_uid\":{\"type\":\"string\",\"description\":"                                              \
  "\"Alternative target ephemeral worker bot UID\"},"                                              \
  "\"reason\":{\"type\":\"string\",\"description\":"                                               \
  "\"Optional archive reason (e.g. wave_done / redzone_handoff)\"},"                               \
  "\"force_offline_retire\":{\"type\":\"boolean\",\"description\":"                                \
  "\"Allow primary-side archive when remote exec_device_id is offline (default false)\"},"         \
  "\"force_stop_busy\":{\"type\":\"boolean\",\"description\":"                                     \
  "\"Manager-only: force-cancel active local/remote turn and withdraw worker-scoped queued "       \
  "messages before archiving a stuck busy worker (default false)\"}"                               \
  "},\"anyOf\":[{\"required\":[\"bot_id\"]},{\"required\":[\"bot_uid\"]}]}"

#define BF_MCP_SCHEMA_TASK_CREATE                                                                  \
  "{\"type\":\"object\",\"properties\":{"                                                          \
  "\"title\":{\"type\":\"string\",\"description\":\"Concise task title (required)\"},"             \
  "\"description\":{\"type\":\"string\",\"description\":"                                          \
  "\"Detailed task specification, scope, and deliverables\"},"                                     \
  "\"desc\":{\"type\":\"string\",\"description\":\"Alias for description\"},"                      \
  "\"accept_criteria\":{\"type\":\"string\",\"description\":\"Acceptance criteria\"},"             \
  "\"assignee_bot_id\":{\"type\":\"integer\",\"description\":"                                     \
  "\"Target assignee bot ID in current project (defaults to caller)\"},"                           \
  "\"upstream_id\":{\"type\":\"integer\",\"description\":"                                         \
  "\"Optional upstream dependency task ID\"},"                                                     \
  "\"batch_id\":{\"type\":\"integer\",\"description\":\"Optional parent batch ID\"},"              \
  "\"parent_task_id\":{\"type\":\"integer\",\"description\":"                                      \
  "\"Optional parent task ID in current project for intent inheritance\"},"                        \
  "\"parent_task_uid\":{\"type\":\"string\",\"description\":"                                      \
  "\"Optional stable parent task UID for intent inheritance\"},"                                   \
  "\"verbatim_intent\":{\"type\":\"string\",\"maxLength\":8192,\"description\":"                   \
  "\"Optional immutable verbatim intent (UTF-8 <=8192B; auto-inherited by child tasks)\"},"        \
  "\"ref_files\":{\"type\":\"array\",\"maxItems\":8,\"items\":{\"type\":\"string\","               \
  "\"maxLength\":256},\"description\":"                                                            \
  "\"Optional referenced workspace file paths (<=8 items, relative paths without ..)\"},"          \
  "\"stage\":{\"type\":\"string\",\"description\":\"Optional stage name (e.g. S2/S4)\"},"          \
  "\"stage_name\":{\"type\":\"string\",\"description\":\"Alias for stage\"}"                       \
  "},\"required\":[\"title\"]}"

#define BF_MCP_SCHEMA_TASK_BATCH_CREATE                                                            \
  "{\"type\":\"object\",\"properties\":{"                                                          \
  "\"title\":{\"type\":\"string\",\"description\":\"Batch title (required)\"},"                    \
  "\"mode\":{\"type\":\"string\",\"enum\":[\"ALL\",\"QUORUM\"],\"description\":"                   \
  "\"Barrier mode: ALL or QUORUM (default ALL)\"},"                                                \
  "\"quorum\":{\"type\":\"integer\",\"description\":\"Required count when mode=QUORUM\"},"         \
  "\"timeout_sec\":{\"type\":\"integer\",\"description\":\"Optional batch timeout seconds\"},"     \
  "\"parent_task_id\":{\"type\":\"integer\",\"description\":"                                      \
  "\"Optional parent task ID in current project for batch intent inheritance\"},"                  \
  "\"parent_task_uid\":{\"type\":\"string\",\"description\":"                                      \
  "\"Optional stable parent task UID for batch intent inheritance\"},"                             \
  "\"verbatim_intent\":{\"type\":\"string\",\"maxLength\":8192,\"description\":"                   \
  "\"Optional immutable verbatim intent (UTF-8 <=8192B; propagated to all batch subtasks)\"},"     \
  "\"ref_files\":{\"type\":\"array\",\"maxItems\":8,\"items\":{\"type\":\"string\","               \
  "\"maxLength\":256},\"description\":"                                                            \
  "\"Optional referenced workspace file paths (<=8 items, relative paths without ..)\"},"          \
  "\"tasks\":{\"type\":\"array\",\"description\":\"Subtasks to dispatch in parallel\","            \
  "\"items\":{\"type\":\"object\",\"properties\":{"                                                \
  "\"title\":{\"type\":\"string\",\"description\":\"Subtask title (required)\"},"                  \
  "\"assignee_bot_id\":{\"type\":\"integer\",\"description\":\"Assignee bot ID\"},"                \
  "\"bot_id\":{\"type\":\"integer\",\"description\":\"Alias for assignee_bot_id\"},"               \
  "\"description\":{\"type\":\"string\",\"description\":\"Subtask description\"},"                 \
  "\"desc\":{\"type\":\"string\",\"description\":\"Alias for description\"},"                      \
  "\"accept_criteria\":{\"type\":\"string\",\"description\":\"Acceptance criteria\"},"             \
  "\"stage\":{\"type\":\"string\",\"description\":\"Optional stage\"},"                            \
  "\"stage_name\":{\"type\":\"string\",\"description\":\"Alias for stage\"}"                       \
  "},\"required\":[\"title\"]}}"                                                                   \
  "},\"required\":[\"title\",\"tasks\"]}"

#define BF_MCP_SCHEMA_TASK_SUBMIT                                                                  \
  "{\"type\":\"object\",\"properties\":{"                                                          \
  "\"task_id\":{\"type\":\"integer\",\"description\":\"Task numeric ID (local or primary)\"},"     \
  "\"task_uid\":{\"type\":\"string\",\"description\":"                                             \
  "\"Stable cross-device global task UID (preferred on secondary nodes)\"},"                       \
  "\"note\":{\"type\":\"string\",\"maxLength\":16384,\"description\":"                             \
  "\"Optional submission note (max 16384 bytes; for large reports write to a workspace file "      \
  "and pass path + <=2KB pointer summary)\"},"                                                     \
  "\"submit_note\":{\"type\":\"string\",\"maxLength\":16384,\"description\":\"Alias for note\"},"  \
  "\"raw_metrics\":{\"type\":\"object\",\"description\":"                                          \
  "\"Optional structured verification metrics JSON object (<=4096 bytes, returned verbatim)\"},"   \
  "\"blindspots\":{\"type\":\"array\",\"description\":"                                            \
  "\"Optional open risks or unverified blindspots JSON array of strings or flat objects "          \
  "(<=4096 bytes, returned verbatim)\"}"                                                           \
  "},\"anyOf\":[{\"required\":[\"task_id\"]},{\"required\":[\"task_uid\"]}]}"

#define BF_MCP_SCHEMA_TASK_ACCEPT                                                                  \
  "{\"type\":\"object\",\"properties\":{"                                                          \
  "\"task_id\":{\"type\":\"integer\",\"description\":\"Task numeric ID (local or primary)\"},"     \
  "\"task_uid\":{\"type\":\"string\",\"description\":"                                             \
  "\"Stable cross-device global task UID (preferred on secondary nodes)\"}"                        \
  "},\"anyOf\":[{\"required\":[\"task_id\"]},{\"required\":[\"task_uid\"]}]}"

#define BF_MCP_SCHEMA_TASK_REJECT                                                                  \
  "{\"type\":\"object\",\"properties\":{"                                                          \
  "\"task_id\":{\"type\":\"integer\",\"description\":\"Task numeric ID (local or primary)\"},"     \
  "\"task_uid\":{\"type\":\"string\",\"description\":"                                             \
  "\"Stable cross-device global task UID (preferred on secondary nodes)\"},"                       \
  "\"reason\":{\"type\":\"string\",\"maxLength\":4096,\"description\":"                            \
  "\"Rejection reason (max 4096 bytes; pass file path + concise summary for long diffs)\"}"        \
  "},\"anyOf\":[{\"required\":[\"task_id\"]},{\"required\":[\"task_uid\"]}]}"

#define BF_MCP_SCHEMA_TASK_CANCEL                                                                  \
  "{\"type\":\"object\",\"required\":[\"reason\"],\"properties\":{"                                \
  "\"task_id\":{\"type\":\"integer\",\"description\":\"Task numeric ID (local or primary)\"},"     \
  "\"task_uid\":{\"type\":\"string\",\"description\":"                                             \
  "\"Stable cross-device global task UID (preferred on secondary nodes)\"},"                       \
  "\"reason\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":1024,\"description\":"            \
  "\"Mandatory cancellation reason (1..1024 bytes)\"}"                                             \
  "},\"anyOf\":[{\"required\":[\"task_id\"]},{\"required\":[\"task_uid\"]}]}"

#define BF_MCP_SCHEMA_TASK_SCHED_DELETE                                                            \
  "{\"type\":\"object\",\"properties\":{"                                                          \
  "\"id\":{\"type\":\"integer\",\"description\":\"Schedule numeric ID (local or primary)\"},"      \
  "\"schedule_id\":{\"type\":\"integer\",\"description\":\"Alias for id\"},"                       \
  "\"sched_uid\":{\"type\":\"string\",\"description\":"                                            \
  "\"Stable cross-device schedule UID (preferred on secondary nodes)\"}"                           \
  "},\"anyOf\":[{\"required\":[\"id\"]},{\"required\":[\"schedule_id\"]},"                         \
  "{\"required\":[\"sched_uid\"]}]}"

#define BF_MCP_SCHEMA_HANDOFF_TRIGGER                                                              \
  "{\"type\":\"object\",\"properties\":{"                                                          \
  "\"conv_id\":{\"type\":\"integer\",\"description\":"                                             \
  "\"Optional target conversation ID (defaults to active or target bot dm conversation)\"},"       \
  "\"target_bot_id\":{\"type\":\"integer\",\"description\":"                                       \
  "\"Optional target bot ID in current project (defaults to self; foreman may handoff "            \
  "same-project subordinate workers; director may handoff/clean any same-project bot)\"},"         \
  "\"mode\":{\"type\":\"string\",\"enum\":[\"handoff\",\"clean\"],\"description\":"                \
  "\"Session reset mode: handoff (default, carries summary) or clean (Tier-1 director only, "      \
  "fresh empty session)\"},"                                                                       \
  "\"clear_redlines\":{\"type\":\"boolean\",\"description\":"                                      \
  "\"Tier-1 director only: clear pinned handoff redlines (default true when mode=clean, "          \
  "false otherwise)\"},"                                                                           \
  "\"force_cancel\":{\"type\":\"boolean\",\"description\":"                                        \
  "\"Cancel active busy turn immediately before reset instead of deferring (default false)\"},"    \
  "\"defer_after_turn\":{\"type\":\"boolean\",\"description\":"                                    \
  "\"Defer handoff until active turn completes (default true unless force_cancel=true)\"},"        \
  "\"summary\":{\"type\":\"string\",\"description\":\"Optional handoff summary text\"},"           \
  "\"reason\":{\"type\":\"string\",\"description\":\"Optional trigger reason\"},"                  \
  "\"blocker_fp\":{\"type\":\"string\",\"description\":\"Optional blocker fingerprint\"},"         \
  "\"handoff_file\":{\"type\":\"string\",\"description\":\"Optional handoff summary file path\"}," \
  "\"state_file\":{\"type\":\"string\",\"description\":\"Optional STATE.md pointer path\"},"       \
  "\"must_read\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":"             \
  "\"Optional list of files the successor session must read\"},"                                   \
  "\"force_fallback\":{\"type\":\"boolean\",\"description\":"                                      \
  "\"Force kernel fallback summary generation (default false)\"}"                                  \
  "}}"

static const char BF_MCP_SCHEMA_BOT_UPDATE[] =
    "{\"type\":\"object\",\"required\":[\"bot_id\"],\"properties\":{"
    "\"bot_id\":{\"type\":\"integer\",\"description\":\"Target bot ID in current project\"},"
    "\"name\":{\"type\":\"string\"},\"role_name\":{\"type\":\"string\"},"
    "\"role_prompt\":{\"type\":\"string\"},\"vendor\":{\"type\":\"string\"},"
    "\"model\":{\"type\":\"string\"},\"effort\":{\"type\":\"string\"},"
    "\"perm_mode\":{\"type\":\"string\"},\"work_dir\":{\"type\":\"string\"},"
    "\"org_role\":{\"type\":\"string\",\"enum\":[\"worker\",\"foreman\"],"
    "\"description\":\"Organization tier (worker or foreman)\"},"
    "\"parent_bot_uid\":{\"type\":\"string\","
    "\"description\":\"Same-project foreman bot_uid to attach under; empty string detaches\"}}}";

static const char BF_MCP_SCHEMA_PROJ_LIST_DIRECTORS[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"include_archived\":{\"type\":\"boolean\","
    "\"description\":\"Include archived projects (default false)\"}}}";

static const char BF_MCP_SCHEMA_PROJ_CREATE[] =
    "{\"type\":\"object\",\"required\":[\"name\"],\"properties\":{"
    "\"name\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":120,"
    "\"description\":\"New project name (1..120 bytes, required)\"},"
    "\"description\":{\"type\":\"string\",\"description\":\"Optional project description\"},"
    "\"stage\":{\"type\":\"string\",\"description\":\"Optional initial stage\"},"
    "\"local_work_dir\":{\"type\":\"string\",\"description\":\"Optional local workspace path\"},"
    "\"work_dir\":{\"type\":\"string\",\"description\":\"Alias for local_work_dir\"},"
    "\"vendor\":{\"type\":\"string\",\"description\":\"Optional manager bot vendor (default "
    "agy)\"},"
    "\"reason\":{\"type\":\"string\",\"description\":\"Reason shown in M4 human approval\"}}}";

static const char BF_MCP_SCHEMA_PROJ_UPDATE[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"proj_id\":{\"type\":\"integer\","
    "\"description\":\"Optional current project ID (must equal current project if supplied)\"},"
    "\"name\":{\"type\":\"string\",\"description\":\"Project name (trimmed 1..120 bytes)\"},"
    "\"description\":{\"type\":\"string\",\"description\":\"Project description (<=4000 bytes)\"},"
    "\"desc\":{\"type\":\"string\",\"description\":\"Alias for description\"},"
    "\"stage\":{\"type\":\"string\",\"description\":\"Current stage label (<=120 bytes)\"},"
    "\"stages_json\":{\"type\":\"string\",\"description\":\"Stages JSON array string\"},"
    "\"stages\":{\"type\":\"array\",\"description\":\"Stages JSON array\"},"
    "\"sort_order\":{\"type\":\"integer\",\"description\":\"Project sort order (int32)\"},"
    "\"ext_director\":{\"type\":\"boolean\",\"description\":\"External director flag\"},"
    "\"external_director\":{\"type\":\"boolean\",\"description\":\"Alias for ext_director\"}}}";

static const char BF_MCP_SCHEMA_CHAT_SEND[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"conv_id\":{\"type\":\"integer\",\"description\":\"Target conversation ID\"},"
    "\"target_bot_id\":{\"type\":\"integer\","
    "\"description\":\"Target peer bot ID (auto find-or-create dm_bot)\"},"
    "\"peer_bot_id\":{\"type\":\"integer\",\"description\":\"Alias of target_bot_id\"},"
    "\"text\":{\"type\":\"string\",\"maxLength\":32768,\"description\":\"Message body text\"},"
    "\"body_text\":{\"type\":\"string\",\"maxLength\":32768,\"description\":\"Alias of text\"},"
    "\"attachments\":{\"type\":\"array\",\"maxItems\":8,"
    "\"description\":\"Optional local files to securely ingest into CAS and attach to the message "
    "(string path or {path, name?, mime_type?}; must be within project/bot workspace, extra_dirs, "
    "active session artifact dir, or managed attachments dir; max 50MB each, 100MB total)\","
    "\"items\":{\"oneOf\":[{\"type\":\"string\",\"maxLength\":1024},"
    "{\"type\":\"object\",\"required\":[\"path\"],\"properties\":{"
    "\"path\":{\"type\":\"string\",\"maxLength\":1024},"
    "\"name\":{\"type\":\"string\",\"maxLength\":160},"
    "\"mime_type\":{\"type\":\"string\",\"maxLength\":96}}}]}},"
    "\"wake\":{\"type\":\"boolean\","
    "\"description\":\"Wake target IDLE bot (director/foreman defaults true; worker dm_bot "
    "defaults false)\"},"
    "\"trigger_wake\":{\"type\":\"boolean\",\"description\":\"Alias of wake\"},"
    "\"chain_depth\":{\"type\":\"integer\"},"
    "\"chain_count\":{\"type\":\"integer\"}},"
    "\"anyOf\":[{\"required\":[\"conv_id\"]},{\"required\":[\"target_bot_id\"]},"
    "{\"required\":[\"peer_bot_id\"]}]}";

static const char BF_MCP_SCHEMA_CHAT_HISTORY_DISCOVER[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"project_id\":{\"type\":\"integer\",\"description\":\"Optional project_id filter "
    "(0/omit=all)\"},"
    "\"bot_id\":{\"type\":\"integer\",\"description\":\"Optional bot_id filter across any "
    "project\"},"
    "\"conv_id\":{\"type\":\"integer\",\"description\":\"Optional exact conv_id lookup across any "
    "project\"},"
    "\"session_id\":{\"type\":\"string\",\"maxLength\":160,\"description\":\"Optional exact or "
    "prefix match on host-local chat_session_ref.native_sess_id\"},"
    "\"kind\":{\"type\":\"string\",\"enum\":[\"dm_human\",\"dm_bot\",\"named_group\"]},"
    "\"include_dissolved\":{\"type\":\"boolean\",\"description\":\"Include dissolved convs "
    "(default false)\"},"
    "\"include_retired\":{\"type\":\"boolean\",\"description\":\"Include retired ephemeral bots "
    "(default true)\"},"
    "\"query\":{\"type\":\"string\",\"maxLength\":128,\"description\":\"Case-insensitive substring "
    "filter on conv title, project name, or member bot name\"},"
    "\"limit\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":50},"
    "\"offset\":{\"type\":\"integer\",\"minimum\":0}}}";

static const char BF_MCP_SCHEMA_CHAT_HISTORY_READ[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"conv_id\":{\"type\":\"integer\",\"description\":\"Target conversation ID (any project)\"},"
    "\"session_id\":{\"type\":\"string\",\"maxLength\":160,\"description\":\"Host-local "
    "chat_session_ref.native_sess_id; 409 ambiguous_session_id if >1 conv matches\"},"
    "\"bot_id\":{\"type\":\"integer\",\"description\":\"Target bot_id across any project (defaults "
    "to dm_human unless kind set)\"},"
    "\"kind\":{\"type\":\"string\",\"enum\":[\"dm_human\",\"dm_bot\",\"named_group\"]},"
    "\"before_seq\":{\"type\":\"integer\",\"minimum\":0},"
    "\"after_seq\":{\"type\":\"integer\",\"minimum\":0},"
    "\"cursor\":{\"type\":\"string\",\"maxLength\":48,\"description\":\"Opaque cursor ('b:<seq>' "
    "or 'a:<seq>')\"},"
    "\"tail\":{\"type\":\"boolean\",\"description\":\"Read latest messages when no seq/cursor "
    "given (default true)\"},"
    "\"limit\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":50},"
    "\"max_body_chars\":{\"type\":\"integer\",\"minimum\":128,\"maximum\":8000},"
    "\"max_total_chars\":{\"type\":\"integer\",\"minimum\":2048,\"maximum\":65536},"
    "\"include_thinking\":{\"type\":\"boolean\"},"
    "\"include_attachments\":{\"type\":\"boolean\"}}}";

static const char BF_MCP_SCHEMA_SEMANTIC_JUDGE[] =
    "{\"type\":\"object\",\"required\":[\"rubric_prompt\",\"evidence\"],\"properties\":{"
    "\"rubric_prompt\":{\"type\":\"string\",\"maxLength\":16384,"
    "\"description\":\"Caller-injected judgment rubric (system rules)\"},"
    "\"evidence\":{\"type\":\"string\",\"maxLength\":98304,"
    "\"description\":\"Raw untrusted data to evaluate (nonce-isolated)\"},"
    "\"vendor\":{\"type\":\"string\",\"maxLength\":32},"
    "\"model\":{\"type\":\"string\",\"maxLength\":128},"
    "\"timeout_ms\":{\"type\":\"integer\",\"minimum\":2000,\"maximum\":30000},"
    "\"caller\":{\"type\":\"string\",\"maxLength\":64}}}";

static const char BF_MCP_SCHEMA_ROLE_MCP_LIST[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"role_id\":{\"type\":\"integer\",\"minimum\":1,"
    "\"description\":\"Optional role ID filter in current project\"}}}";

static const char BF_MCP_SCHEMA_PROJ_SET_UTIL_WHITELIST[] =
    "{\"type\":\"object\",\"additionalProperties\":false,\"properties\":{"
    "\"excluded_bot_ids\":{\"type\":\"array\",\"maxItems\":64,"
    "\"items\":{\"type\":\"integer\",\"minimum\":1},"
    "\"description\":\"Same-project bot IDs excluded from utilization denominator/numerator\"},"
    "\"excluded_roles\":{\"type\":\"array\",\"maxItems\":32,"
    "\"items\":{\"type\":\"string\",\"maxLength\":63},"
    "\"description\":\"Optional role names excluded from utilization (default [])\"},"
    "\"expected_updated_at_ms\":{\"type\":\"integer\",\"minimum\":0,"
    "\"description\":\"Optional optimistic lock timestamp (0/omit to skip CAS check)\"},"
    "\"proj_id\":{\"type\":\"integer\",\"minimum\":1,"
    "\"description\":\"Optional project ID (must match caller project; cross-project forbidden)\"},"
    "\"dry_run\":{\"type\":\"boolean\","
    "\"description\":\"When true, skip write and return current authoritative project "
    "utilization\"}}}";

static const char BF_MCP_SCHEMA_ROLE_MCP_SET[] =
    "{\"type\":\"object\",\"required\":[\"role_id\",\"mcp_bindings\"],\"properties\":{"
    "\"role_id\":{\"type\":\"integer\",\"minimum\":1},"
    "\"mcp_bindings\":{\"type\":\"array\",\"maxItems\":16,\"items\":{\"type\":\"object\","
    "\"required\":[\"asset_name\"],\"additionalProperties\":false,\"properties\":{"
    "\"asset_name\":{\"type\":\"string\",\"pattern\":\"^[a-z0-9][a-z0-9_-]{0,63}$\"},"
    "\"required\":{\"type\":\"boolean\"},"
    "\"secret_refs\":{\"type\":\"array\",\"maxItems\":16,\"items\":{\"type\":\"object\","
    "\"required\":[\"key\",\"vault_ref_id\",\"target\"],\"additionalProperties\":false,"
    "\"properties\":{\"key\":{\"type\":\"string\"},\"vault_ref_id\":{\"type\":\"string\"},"
    "\"target\":{\"type\":\"string\",\"enum\":[\"env\",\"header\"]}}}}}}}}}";

const bf_mcp_tool_meta_st g_astMcpBuiltinTools[BF_MCP_BUILTIN_TOOL_COUNT] = {
    {"botflow_proj_get_stages", BF_MCP_PERM_READONLY, DM_FALSE, BF_MCP_TIER_WORKER, "B1",
     "Read current project stages and progress", NULL, BF_MCP_RM_FOREMAN},
    {"botflow_proj_set_stages", BF_MCP_PERM_COLLAB, DM_TRUE, BF_MCP_TIER_DIRECTOR, "B1",
     "Update project stages progress array (director only)", NULL, BF_MCP_RM_DIRECTOR},
    {"botflow_chat_list_convs", BF_MCP_PERM_READONLY, DM_FALSE, BF_MCP_TIER_WORKER, "B2",
     "List conversations accessible to the current bot with members", NULL, BF_MCP_RM_CORE},
    {"botflow_chat_mem_get", BF_MCP_PERM_READONLY, DM_FALSE, BF_MCP_TIER_WORKER, "B2",
     "Read global or bot-private memory", NULL, BF_MCP_RM_CORE},
    {"botflow_chat_mem_set", BF_MCP_PERM_COLLAB, DM_FALSE, BF_MCP_TIER_WORKER, "B2",
     "Write memory (max 4000 runes; global or cross-bot write requires director bot)", NULL,
     BF_MCP_RM_CORE},
    {"botflow_chat_send", BF_MCP_PERM_COLLAB, DM_FALSE, BF_MCP_TIER_WORKER, "B2",
     "Send message to a conversation (by conv_id) or directly to a peer bot's dm_bot "
     "conversation (by target_bot_id); director/foreman defaults wake=true, worker dm_bot "
     "defaults wake=false unless wake=true is passed",
     BF_MCP_SCHEMA_CHAT_SEND, BF_MCP_RM_CORE},
    {"botflow_chat_handoff_trigger", BF_MCP_PERM_COLLAB, DM_FALSE, BF_MCP_TIER_WORKER, "B2",
     "Trigger session handoff (default) or clean reset (Tier-1 director only; foreman may handoff "
     "same-project subordinate workers via target_bot_id; default defer_after_turn=true)",
     BF_MCP_SCHEMA_HANDOFF_TRIGGER, BF_MCP_RM_CORE},
    {"botflow_semantic_judge", BF_MCP_PERM_READONLY, DM_FALSE, BF_MCP_TIER_WORKER, "L4",
     "Stateless prompt-injected read-only AI semantic judge (0 prior context, tool-less, "
     "fail-closed uncertain)",
     BF_MCP_SCHEMA_SEMANTIC_JUDGE, BF_MCP_RM_CORE},
    {"botflow_task_list", BF_MCP_PERM_READONLY, DM_FALSE, BF_MCP_TIER_WORKER, "B3",
     "List active tasks in current project (default limit=30, max 100; optional include_done, "
     "status, offset, returns total_count & has_more)",
     NULL, BF_MCP_RM_CORE},
    {"botflow_task_create", BF_MCP_PERM_COLLAB, DM_TRUE, BF_MCP_TIER_FOREMAN, "B3",
     "Create and dispatch a task (foreman or director)", BF_MCP_SCHEMA_TASK_CREATE,
     BF_MCP_RM_FOREMAN},
    {"botflow_task_submit", BF_MCP_PERM_COLLAB, DM_FALSE, BF_MCP_TIER_WORKER, "B3",
     "Submit task deliverable for review", BF_MCP_SCHEMA_TASK_SUBMIT, BF_MCP_RM_CORE},
    {"botflow_task_accept", BF_MCP_PERM_COLLAB, DM_TRUE, BF_MCP_TIER_FOREMAN, "B3",
     "Accept task and unlock downstream/batch barrier (foreman or director)",
     BF_MCP_SCHEMA_TASK_ACCEPT, BF_MCP_RM_FOREMAN},
    {"botflow_task_reject", BF_MCP_PERM_COLLAB, DM_TRUE, BF_MCP_TIER_FOREMAN, "B3",
     "Reject task with custom reason (foreman or director)", BF_MCP_SCHEMA_TASK_REJECT,
     BF_MCP_RM_FOREMAN},
    {"botflow_task_decision_create", BF_MCP_PERM_HUMAN_INTERVENE, DM_FALSE, BF_MCP_TIER_WORKER,
     "B3", "Create decision card for human resolution", NULL, BF_MCP_RM_CORE},
    {"botflow_sec_vault_list", BF_MCP_PERM_READONLY, DM_FALSE, BF_MCP_TIER_WORKER, "M4",
     "List vault item metadata without secrets", BF_MCP_SCHEMA_SEC_VAULT_LIST, BF_MCP_RM_CORE},
    {"botflow_sec_vault_request_access", BF_MCP_PERM_HUMAN_INTERVENE, DM_FALSE, BF_MCP_TIER_WORKER,
     "M4",
     "Pre-request 30-minute reusable access lease for an existing vault ref_id (role-agnostic, 0 "
     "plaintext)",
     BF_MCP_SCHEMA_SEC_VAULT_REQUEST_ACCESS, BF_MCP_RM_CORE},
    {"botflow_sec_request_credential", BF_MCP_PERM_HUMAN_INTERVENE, DM_FALSE, BF_MCP_TIER_WORKER,
     "M4", "Issue one-time ticket for out-of-band human credential entry",
     BF_MCP_SCHEMA_SEC_REQUEST_CREDENTIAL,
     BF_MCP_RM_VAULT_RUN | BF_MCP_RM_VAULT_TERM | BF_MCP_RM_VAULT_BROWSER},
    {"botflow_sec_vault_run", BF_MCP_PERM_EXT_MUTATE, DM_FALSE, BF_MCP_TIER_WORKER, "M4",
     "Run allowlisted command with @file(:0600)/@env vault injection and streaming secret "
     "redaction (runtime vault_grant_card gated, 0 plaintext)",
     BF_MCP_SCHEMA_SEC_VAULT_RUN, BF_MCP_RM_VAULT_RUN},
    {"botflow_request_user_interaction", BF_MCP_PERM_HUMAN_INTERVENE, DM_FALSE, BF_MCP_TIER_WORKER,
     "M4",
     "Request unified human interaction (takeover/secure_input/custom kind) via M4 "
     "sec_gate_pending and await resolution",
     NULL, BF_MCP_RM_CORE},
    {"botflow_tool_term_open", BF_MCP_PERM_EXT_MUTATE, DM_FALSE, BF_MCP_TIER_WORKER, "B4",
     "Open PTY terminal in bot or project workspace", BF_MCP_SCHEMA_TOOL_TERM_OPEN, BF_MCP_RM_TERM},
    {"botflow_tool_term_write", BF_MCP_PERM_EXT_MUTATE, DM_FALSE, BF_MCP_TIER_WORKER, "B4",
     "Write command to controlled PTY terminal", BF_MCP_SCHEMA_TOOL_TERM_WRITE, BF_MCP_RM_TERM},
    {"botflow_tool_term_write_secret", BF_MCP_PERM_EXT_MUTATE, DM_FALSE, BF_MCP_TIER_WORKER, "B4",
     "Write vault secret by ref_id directly to PTY terminal without exposing plaintext",
     BF_MCP_SCHEMA_TOOL_TERM_WRITE_SECRET, BF_MCP_RM_VAULT_RUN | BF_MCP_RM_VAULT_TERM},
    {"botflow_tool_term_read", BF_MCP_PERM_READONLY, DM_FALSE, BF_MCP_TIER_WORKER, "B4",
     "Read raw ring buffer and clean command output from terminal", BF_MCP_SCHEMA_TOOL_TERM_READ,
     BF_MCP_RM_TERM},
    {"botflow_browser_cdp", BF_MCP_PERM_EXT_MUTATE, DM_FALSE, BF_MCP_TIER_WORKER, "B4",
     "Operate isolated browser under URL ACL and password redaction (supports peer_id/tab_id)",
     BF_MCP_SCHEMA_BROWSER_CDP, BF_MCP_RM_BROWSER | BF_MCP_RM_QA_UI},
    {"botflow_browser_act", BF_MCP_PERM_EXT_MUTATE, DM_FALSE, BF_MCP_TIER_WORKER, "B4",
     "High-level browser actions "
     "(navigate/snapshot/click/fill/select/wait/screenshot/tabs/eval_ro)",
     BF_MCP_SCHEMA_BROWSER_ACT, BF_MCP_RM_BROWSER | BF_MCP_RM_QA_UI},
    {"botflow_browser_autofill", BF_MCP_PERM_EXT_MUTATE, DM_FALSE, BF_MCP_TIER_WORKER, "B4",
     "Origin-bound atomic browser password autofill by vault ref_id (zero plaintext)",
     BF_MCP_SCHEMA_BROWSER_AUTOFILL, BF_MCP_RM_VAULT_RUN | BF_MCP_RM_VAULT_BROWSER},
    {"botflow_browser_takeover", BF_MCP_PERM_HUMAN_INTERVENE, DM_FALSE, BF_MCP_TIER_WORKER, "B4",
     "Request human takeover of isolated browser and activate takeover lock",
     BF_MCP_SCHEMA_BROWSER_TAKEOVER, BF_MCP_RM_BROWSER | BF_MCP_RM_QA_UI},
    {"botflow_cu_action", BF_MCP_PERM_EXT_MUTATE, DM_FALSE, BF_MCP_TIER_WORKER, "B4",
     "Controlled desktop CUA action under 2s yield and 15s lease", NULL, BF_MCP_RM_QA_UI},
    {"botflow_tool_exec", BF_MCP_PERM_EXT_MUTATE, DM_FALSE, BF_MCP_TIER_WORKER, "B5",
     "Execute controlled cross-device tool action on a 6428/6429 managed computer with 4-gate "
     "security and persistent 6435 audit",
     BF_MCP_SCHEMA_TOOL_EXEC, BF_MCP_RM_TOOL_EXEC},
    {"botflow_bot_list_devices", BF_MCP_PERM_READONLY, DM_FALSE, BF_MCP_TIER_WORKER, "B5",
     "List target bot execution device and managed computers", NULL, BF_MCP_RM_FOREMAN},
    {"botflow_bot_switch_exec_device", BF_MCP_PERM_COLLAB, DM_TRUE, BF_MCP_TIER_DIRECTOR, "B5",
     "Switch a bot unique execution computer (director only)", NULL, BF_MCP_RM_DIRECTOR},
    {"botflow_bot_set_managed_devices", BF_MCP_PERM_COLLAB, DM_TRUE, BF_MCP_TIER_DIRECTOR, "B5",
     "Configure managed computers allowlist for a same-project bot (director only; supports "
     "device_ids, grant_all, revoke, or items)",
     BF_MCP_SCHEMA_BOT_SET_MANAGED_DEVICES, BF_MCP_RM_DIRECTOR},
    {"botflow_task_schedule_list", BF_MCP_PERM_READONLY, DM_FALSE, BF_MCP_TIER_WORKER, "B3",
     "List scheduled tasks in current project with timezone and execution stats", NULL,
     BF_MCP_RM_DIRECTOR},
    {"botflow_task_schedule_upsert", BF_MCP_PERM_COLLAB, DM_TRUE, BF_MCP_TIER_FOREMAN, "B3",
     "Create or update a scheduled task with 5-field cron/every expr and optional timezone "
     "(foreman or director)",
     NULL, BF_MCP_RM_DIRECTOR},
    {"botflow_task_schedule_delete", BF_MCP_PERM_COLLAB, DM_TRUE, BF_MCP_TIER_FOREMAN, "B3",
     "Delete a scheduled task by id/schedule_id/sched_uid and disarm its timer (foreman or "
     "director; same project only)",
     BF_MCP_SCHEMA_TASK_SCHED_DELETE, BF_MCP_RM_DIRECTOR},
    {"botflow_task_batch_create", BF_MCP_PERM_COLLAB, DM_TRUE, BF_MCP_TIER_FOREMAN, "B3",
     "Create an ALL/QUORUM parallel task batch with two-stage review/accept barriers "
     "(foreman or director)",
     BF_MCP_SCHEMA_TASK_BATCH_CREATE, BF_MCP_RM_FOREMAN},
    {"botflow_bot_list", BF_MCP_PERM_READONLY, DM_FALSE, BF_MCP_TIER_WORKER, "B2",
     "List bots in current project with org_role, parent_bot_id and parent_bot_uid "
     "(default compact=true omits role_prompt/avatar_json; pass compact=false for full details)",
     NULL, BF_MCP_RM_FOREMAN},
    {"botflow_bot_create", BF_MCP_PERM_COLLAB, DM_TRUE, BF_MCP_TIER_DIRECTOR, "B2",
     "Create a project bot with role_prompt, plush avatar preset and optional work_dir "
     "(director only)",
     NULL, BF_MCP_RM_DIRECTOR},
    {"botflow_bot_update", BF_MCP_PERM_COLLAB, DM_TRUE, BF_MCP_TIER_DIRECTOR, "B2",
     "Update a project bot config, role_prompt, org_role (worker|foreman), parent_bot_uid "
     "(empty string detaches), plush avatar preset or work_dir (director only)",
     BF_MCP_SCHEMA_BOT_UPDATE, BF_MCP_RM_DIRECTOR},
    {"botflow_chat_redline_set", BF_MCP_PERM_COLLAB, DM_FALSE, BF_MCP_TIER_WORKER, "B2",
     "Update persistent session handoff redlines (CAS via expected_rev, max 16 items)", NULL,
     BF_MCP_RM_DIRECTOR},
    {"botflow_chat_redline_get", BF_MCP_PERM_READONLY, DM_FALSE, BF_MCP_TIER_WORKER, "B2",
     "Read current persistent session handoff redlines and revision", NULL, BF_MCP_RM_CORE},
    {"botflow_chat_conv_dissolve", BF_MCP_PERM_HUMAN_INTERVENE, DM_TRUE, BF_MCP_TIER_DIRECTOR, "B2",
     "Dissolve a same-project named_group conversation after mandatory human M4 approval "
     "(director only; dm_human protected)",
     NULL, BF_MCP_RM_ADMIN},
    {"botflow_bot_delete", BF_MCP_PERM_HUMAN_INTERVENE, DM_TRUE, BF_MCP_TIER_DIRECTOR, "B2",
     "Delete a same-project non-manager temporary bot after mandatory human M4 approval "
     "(director only; cannot delete manager or self)",
     NULL, BF_MCP_RM_ADMIN},
    {"botflow_proj_create", BF_MCP_PERM_HUMAN_INTERVENE, DM_TRUE, BF_MCP_TIER_DIRECTOR, "B1",
     "Create a new project after mandatory human M4 approval (director only)",
     BF_MCP_SCHEMA_PROJ_CREATE, BF_MCP_RM_DIRECTOR},
    {"botflow_proj_update", BF_MCP_PERM_COLLAB, DM_TRUE, BF_MCP_TIER_DIRECTOR, "B1",
     "Update current project metadata (name, description, stage, stages_json/stages, sort_order, "
     "ext_director; director only)",
     BF_MCP_SCHEMA_PROJ_UPDATE, BF_MCP_RM_DIRECTOR},
    {"botflow_worker_spawn", BF_MCP_PERM_COLLAB, DM_TRUE, BF_MCP_TIER_FOREMAN, "B2",
     "Spawn an ephemeral worker clone inheriting parent bot role/model/device "
     "(foreman or director; depth=1; max 7 active per project; foreman cannot override model or "
     "clone director)",
     BF_MCP_SCHEMA_WORKER_SPAWN, BF_MCP_RM_FOREMAN},
    {"botflow_worker_retire", BF_MCP_PERM_COLLAB, DM_TRUE, BF_MCP_TIER_FOREMAN, "B2",
     "Archive and retire an idle ephemeral worker, releasing ACP slot/tokens/pending approvals "
     "while preserving history (foreman or director; same-project ephemeral only)",
     BF_MCP_SCHEMA_WORKER_RETIRE, BF_MCP_RM_FOREMAN},
    {"botflow_proj_list_directors", BF_MCP_PERM_READONLY, DM_TRUE, BF_MCP_TIER_DIRECTOR, "B1",
     "List read-only directory of all projects and their director bots with exec_device_id and "
     "presence_state (director only)",
     BF_MCP_SCHEMA_PROJ_LIST_DIRECTORS, BF_MCP_RM_DIRECTOR},
    {"botflow_chat_history_discover", BF_MCP_PERM_READONLY, DM_FALSE, BF_MCP_TIER_WORKER, "B2",
     "Read-only cross-project discovery of conversations, bots, and sessions (any role; 0 "
     "writes/wakes; paginated)",
     BF_MCP_SCHEMA_CHAT_HISTORY_DISCOVER, BF_MCP_RM_CORE},
    {"botflow_chat_history_read", BF_MCP_PERM_READONLY, DM_FALSE, BF_MCP_TIER_WORKER, "B2",
     "Read-only paginated cross-project message history by conv_id, session_id, or bot_id (any "
     "role; 0 writes/wakes; bounded & secret-redacted)",
     BF_MCP_SCHEMA_CHAT_HISTORY_READ, BF_MCP_RM_CORE},
    {"botflow_role_mcp_list", BF_MCP_PERM_READONLY, DM_FALSE, BF_MCP_TIER_WORKER, "B2",
     "List declarative role->MCP bindings, registered MCP catalog names, and active mounted MCP "
     "names in current project (0 secret values)",
     BF_MCP_SCHEMA_ROLE_MCP_LIST, BF_MCP_RM_CORE},
    {"botflow_role_mcp_set", BF_MCP_PERM_COLLAB, DM_TRUE, BF_MCP_TIER_DIRECTOR, "B2",
     "Bind/unbind registered acct_asset(kind='mcp') names and vault_ref_id mappings onto a "
     "same-project role (director only; fail-closed allowlist; 0 plaintext secrets)",
     BF_MCP_SCHEMA_ROLE_MCP_SET, BF_MCP_RM_DIRECTOR},
    {"botflow_task_cancel", BF_MCP_PERM_COLLAB, DM_TRUE, BF_MCP_TIER_FOREMAN, "B3",
     "Legally cancel a TODO/DOING/REVIEW/BLOCKED task to CANCELLED with mandatory reason, "
     "closing OPEN parent batches cleanly (foreman or director; same project only)",
     BF_MCP_SCHEMA_TASK_CANCEL, BF_MCP_RM_FOREMAN},
    {"botflow_proj_set_utilization_whitelist", BF_MCP_PERM_COLLAB, DM_TRUE, BF_MCP_TIER_DIRECTOR,
     "B1",
     "Configure current project utilization excluded_bot_ids/excluded_roles whitelist or inspect "
     "authoritative utilization with dry_run=true (director only; same project only)",
     BF_MCP_SCHEMA_PROJ_SET_UTIL_WHITELIST, BF_MCP_RM_DIRECTOR},
};

/* BF-639 P0-11B: role-sliced MCP tools/list emitting ONLY spec keys (name/description/inputSchema)
 */
void bf_mcp__registry_reply_tools_list(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                       dm_in uint32 u32AllowMask)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint32 u32I = 0u;
  uint32 u32Emitted = 0u;
  uint32 u32EffMask = (0u != u32AllowMask) ? u32AllowMask : BF_MCP_RM_CORE;
  int iRc = DM_OK;

  if (NULL == pstCtx)
  {
    return;
  }
  iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"tools\":[");
  for (u32I = 0u; (DM_OK == iRc) && (u32I < BF_MCP_BUILTIN_TOOL_COUNT); u32I++)
  {
    const bf_mcp_tool_meta_st *pstT = &g_astMcpBuiltinTools[u32I];
    if (0u == (pstT->u32RoleMask & u32EffMask))
    {
      continue;
    }
    if (u32Emitted > 0u)
    {
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"name\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstT->pcName);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"description\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstT->pcDescription);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"inputSchema\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap,
                                   (NULL != pstT->pcInputSchemaJson) ? pstT->pcInputSchemaJson
                                                                     : "{\"type\":\"object\"}");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
      u32Emitted++;
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]}");
  }
  if ((DM_OK == iRc) && (NULL != pcBuf))
  {
    bf_mcp__reply_rpc_ok(pstCtx->u64ConnID, pstCtx->acRpcIDRaw, pcBuf);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
  }
  dm_free_tag(pcBuf);
}

typedef struct bf_mcp_judge_ctx
{
  dm_conn_id_t u64ConnID;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
} bf_mcp_judge_ctx_st;

static void bf_mcp__on_semantic_judge_done(dm_in int iRc, dm_in const char *pcRespJson,
                                           dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf_mcp_judge_ctx_st *pstJ = (bf_mcp_judge_ctx_st *)pvUser;

  if (NULL == pstJ)
  {
    return;
  }
  if ((DM_OK == iRc) && (NULL != pcRespJson) && (uRespLen > 0u))
  {
    bf_mcp__reply_tool_ok(pstJ->u64ConnID, pstJ->acRpcIDRaw, pcRespJson);
  }
  else
  {
    bf_mcp__reply_tool_ok(
        pstJ->u64ConnID, pstJ->acRpcIDRaw,
        "{\"ok\":true,\"decision\":\"uncertain\",\"reason\":\"semantic judge call failed\","
        "\"fail_closed\":true,\"error_code\":\"SPAWN_FAIL\"}");
  }
  dm_free_tag(pstJ);
}

void bf_mcp__tool_semantic_judge(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                 dm_in const dm_json_val_t *pstRoot)
{
  const char *pcRubric = dm_json_str(pstRoot, "/params/arguments/rubric_prompt", NULL);
  const char *pcEvidence = dm_json_str(pstRoot, "/params/arguments/evidence", NULL);
  const char *pcVendor = dm_json_str(pstRoot, "/params/arguments/vendor", NULL);
  const char *pcModel = dm_json_str(pstRoot, "/params/arguments/model", NULL);
  const char *pcCaller = dm_json_str(pstRoot, "/params/arguments/caller", NULL);
  int64 i64Tmo = dm_json_int(pstRoot, "/params/arguments/timeout_ms", 15000);
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  bf_mcp_judge_ctx_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pcRubric) || ('\0' == pcRubric[0]) || (NULL == pcEvidence) ||
      ('\0' == pcEvidence[0]))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "rubric_prompt and evidence required");
    return;
  }
  if (NULL == g_stMcpSrv.stOpt.pfSemanticJudge)
  {
    bf_mcp__reply_tool_ok(
        pstCtx->u64ConnID, pstCtx->acRpcIDRaw,
        "{\"ok\":true,\"decision\":\"uncertain\",\"reason\":\"semantic judge hook not mounted\","
        "\"fail_closed\":true,\"error_code\":\"NO_HARNESS\"}");
    return;
  }
  iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"rubric_prompt\":");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcRubric);
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"evidence\":");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcEvidence);
  if ((DM_OK == iRc) && (NULL != pcVendor) && ('\0' != pcVendor[0]))
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"vendor\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcVendor);
  }
  if ((DM_OK == iRc) && (NULL != pcModel) && ('\0' != pcModel[0]))
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"model\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcModel);
  }
  if ((DM_OK == iRc) && (NULL != pcCaller) && ('\0' != pcCaller[0]))
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"caller\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcCaller);
  }
  if (DM_OK == iRc)
  {
    char acTail[96];
    (void)snprintf(acTail, sizeof(acTail), ",\"timeout_ms\":%lld,\"channel\":\"mcp\"}",
                   (long long)((i64Tmo > 0) ? i64Tmo : 15000));
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acTail);
  }
  if ((DM_OK != iRc) || (NULL == pcBuf))
  {
    if (NULL != pcBuf)
      dm_free_tag(pcBuf);
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstJ = (bf_mcp_judge_ctx_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    dm_free_tag(pcBuf);
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstJ->u64ConnID = pstCtx->u64ConnID;
  bf_str_copy(pstJ->acRpcIDRaw, sizeof(pstJ->acRpcIDRaw), pstCtx->acRpcIDRaw);

  iRc = g_stMcpSrv.stOpt.pfSemanticJudge(DM_ROLE_CLI, 0u, BF_RPC_AGENT_SEMANTIC_JUDGE, pcBuf, uLen,
                                         bf_mcp__on_semantic_judge_done, pstJ,
                                         g_stMcpSrv.stOpt.pvUser);
  dm_free_tag(pcBuf);
  if (DM_OK != iRc)
  {
    bf_mcp__on_semantic_judge_done(iRc, NULL, 0u, pstJ);
  }
}
