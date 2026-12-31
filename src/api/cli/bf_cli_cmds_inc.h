/**
 ******************************************************************************
 * @file    bf_cli_cmds_inc.h
 * @brief   botflow-cli 15 组命令表驱动解析与请求构造器（BF-498 精准瘦身，底层 RPC/MCP 零动）。
 ******************************************************************************
 */
#ifndef BF_CLI_CMDS_INC_H
#define BF_CLI_CMDS_INC_H

#include "bf_cli_browser_inc.h"
#include "bf_cli_core.h"
#include "common/bf_common_util.h"

typedef struct bf_cli_cmd_spec
{
  const char *pcGrp;
  const char *pcSub1;
  const char *pcSub2;
  uint32 u32LinkID;
  const char *pcRpc;
  const char *pcCmd;
  const char *pcPosKey;
  bool_t bPosInt;
  bool_t bSens;
  const char *pcSecretKey;
  const char *pcFixedKv;
  bool_t bHidden;
} bf_cli_cmd_spec_st;

static const bf_cli_cmd_spec_st g_astCliCmds[] = {
    /* 1. proj */
    {"proj", "list", NULL, BF_RPC_CHAT_PROJ_LIST, "chat.proj.list", "proj list", NULL, DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"proj", "create", NULL, BF_RPC_CHAT_PROJ_CREATE, "chat.proj.create", "proj create", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"proj", "update", NULL, BF_RPC_CHAT_PROJ_UPDATE, "chat.proj.update", "proj update", "id",
     DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"proj", "archive", NULL, BF_RPC_CHAT_PROJ_ARCHIVE, "chat.proj.archive", "proj archive", "id",
     DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"proj", "delete", NULL, BF_RPC_CHAT_PROJ_DELETE, "chat.proj.delete", "proj delete", "id",
     DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"proj", "copy-team", NULL, BF_RPC_CHAT_PROJ_COPY_TEAM, "chat.proj.copy_team", "proj copy-team",
     "src_id", DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"proj", "workspace", "get", BF_RPC_DEV_WORKSPACE_GET, "dev.workspace.get",
     "proj workspace get", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"proj", "workspace", "set", BF_RPC_DEV_WORKSPACE_SET, "dev.workspace.set",
     "proj workspace set", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"proj", "export", NULL, BF_RPC_CHAT_EXPORT, "chat.export", "proj export", NULL, DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"proj", "import", NULL, BF_RPC_CHAT_IMPORT, "chat.import", "proj import", NULL, DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    /* 2. bot */
    {"bot", "list", NULL, BF_RPC_CHAT_BOT_LIST, "chat.bot.list", "bot list", NULL, DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"bot", "create", NULL, BF_RPC_CHAT_BOT_CREATE, "chat.bot.create", "bot create", NULL, DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"bot", "update", NULL, BF_RPC_CHAT_BOT_UPDATE, "chat.bot.update", "bot update", "id", DM_TRUE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"bot", "delete", NULL, BF_RPC_CHAT_BOT_DELETE, "chat.bot.delete", "bot delete", "id", DM_TRUE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"bot", "extra-dirs", "set", BF_RPC_CHAT_BOT_EXTRA_DIRS_SET, "chat.bot.extra_dirs.set",
     "bot extra-dirs set", "bot_id", DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"bot", "switch-exec-device", NULL, BF_RPC_BOT_EXEC_DEVICE_SWITCH, "bot.exec_device.switch",
     "bot switch-exec-device", "bot_id", DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"bot", "managed-devices", "list", BF_RPC_BOT_MANAGED_DEVICES_LIST, "bot.managed_devices.list",
     "bot managed-devices list", "bot_id", DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"bot", "managed-devices", "set", BF_RPC_BOT_MANAGED_DEVICES_SET, "bot.managed_devices.set",
     "bot managed-devices set", "bot_id", DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"bot", "mem", "get", BF_RPC_CHAT_MEM_GET, "chat.mem.get", "bot mem get", NULL, DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"bot", "mem", "set", BF_RPC_CHAT_MEM_SET, "chat.mem.set", "bot mem set", NULL, DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"bot", "session", "list", BF_RPC_CHAT_SESSION_LIST, "chat.session.list", "bot session list",
     "bot_id", DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"bot", "session", "rebind", BF_RPC_CHAT_SESSION_REBIND, "chat.session.rebind",
     "bot session rebind", "bot_id", DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"bot", "session", "new", BF_RPC_CHAT_SESSION_NEW, "chat.session.new", "bot session new",
     "bot_id", DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    /* 3. conv */
    {"conv", "list", NULL, BF_RPC_CHAT_CONV_LIST, "chat.conv.list", "conv list", NULL, DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"conv", "create", NULL, BF_RPC_CHAT_CONV_CREATE, "chat.conv.create", "conv create", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"conv", "update", NULL, BF_RPC_CHAT_CONV_UPDATE, "chat.conv.update", "conv update", "id",
     DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"conv", "dissolve", NULL, BF_RPC_CHAT_CONV_DISSOLVE, "chat.conv.dissolve", "conv dissolve",
     "id", DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    /* 4. msg */
    {"msg", "send", NULL, BF_RPC_CHAT_MSG_SEND, "chat.msg.send", "msg send", NULL, DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"msg", "history", NULL, BF_RPC_CHAT_MSG_HISTORY, "chat.msg.history", "msg history", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"msg", "search", NULL, BF_RPC_CHAT_MSG_SEARCH, "chat.msg.search", "msg search", NULL, DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"msg", "withdraw", NULL, BF_RPC_CHAT_MSG_WITHDRAW, "chat.msg.withdraw", "msg withdraw", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"msg", "continue", NULL, BF_RPC_CHAT_MSG_CONTINUE, "chat.msg.continue", "msg continue", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"msg", "cancel", NULL, BF_RPC_AGENT_TURN_CANCEL, "agent.turn.cancel", "msg cancel", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"msg", "slash", "list", BF_RPC_CHAT_SLASH_LIST, "chat.slash.list", "msg slash list", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"msg", "slash", "exec", BF_RPC_CHAT_SLASH_EXEC, "chat.slash.exec", "msg slash exec", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    /* 5. task */
    {"task", "list", NULL, BF_RPC_TASK_LIST, "task.list", "task list", NULL, DM_FALSE, DM_FALSE,
     NULL, NULL, DM_FALSE},
    {"task", "create", NULL, BF_RPC_TASK_CREATE, "task.create", "task create", NULL, DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"task", "update", NULL, BF_RPC_TASK_UPDATE, "task.update", "task update", "id", DM_TRUE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"task", "submit", NULL, BF_RPC_TASK_SUBMIT, "task.submit", "task submit", "id", DM_TRUE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"task", "accept", NULL, BF_RPC_TASK_ACCEPT, "task.accept", "task accept", "id", DM_TRUE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"task", "reject", NULL, BF_RPC_TASK_REJECT, "task.reject", "task reject", "id", DM_TRUE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"task", "pause", NULL, BF_RPC_TASK_PAUSE, "task.pause", "task pause", NULL, DM_FALSE, DM_FALSE,
     NULL, NULL, DM_FALSE},
    {"task", "resume", NULL, BF_RPC_TASK_RESUME, "task.resume", "task resume", NULL, DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"task", "batch", "create", BF_RPC_TASK_BATCH_CREATE, "task.batch.create", "task batch create",
     NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    /* 6. decision */
    {"decision", "list", NULL, BF_RPC_TASK_DECISION_LIST, "task.decision.list", "decision list",
     NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"decision", "create", NULL, BF_RPC_TASK_DECISION_CREATE, "task.decision.create",
     "decision create", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"decision", "answer", NULL, BF_RPC_TASK_DECISION_ANSWER, "task.decision.answer",
     "decision answer", "id", DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    /* 7. schedule */
    {"schedule", "list", NULL, BF_RPC_TASK_SCHEDULE_LIST, "task.schedule.list", "schedule list",
     NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"schedule", "upsert", NULL, BF_RPC_TASK_SCHEDULE_UPSERT, "task.schedule.upsert",
     "schedule upsert", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"schedule", "delete", NULL, BF_RPC_TASK_SCHEDULE_DELETE, "task.schedule.delete",
     "schedule delete", "id", DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    /* 8. cluster */
    {"cluster", "status", NULL, BF_RPC_DEV_CLUSTER_STATUS, "dev.cluster.status", "cluster status",
     NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"cluster", "nodes", NULL, BF_RPC_DEV_NODE_LIST, "dev.node.list", "cluster nodes", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"cluster", "node", "update", BF_RPC_DEV_NODE_UPDATE, "dev.node.update", "cluster node update",
     "device_id", DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"cluster", "policy", "set", BF_RPC_DEV_CLUSTER_POLICY_SET, "dev.cluster.policy_set",
     "cluster policy set", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"cluster", "promote", NULL, BF_RPC_DEV_PRIMARY_PROMOTE, "dev.primary.promote",
     "cluster promote", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"cluster", "handover", NULL, BF_RPC_DEV_PRIMARY_HANDOVER, "dev.primary.handover",
     "cluster handover", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"cluster", "enroll", "login", BF_RPC_DEV_CLUSTER_ENROLL, "dev.cluster.enroll",
     "cluster enroll login", NULL, DM_FALSE, DM_TRUE, "passphrase", "\"action\":\"login\"",
     DM_FALSE},
    {"cluster", "enroll", "issue-qr", BF_RPC_DEV_CLUSTER_ENROLL, "dev.cluster.enroll",
     "cluster enroll issue-qr", NULL, DM_FALSE, DM_TRUE, NULL, "\"action\":\"issue_qr\"", DM_FALSE},
    {"cluster", "enroll", "list", BF_RPC_DEV_CLUSTER_ENROLL, "dev.cluster.enroll",
     "cluster enroll list", NULL, DM_FALSE, DM_TRUE, NULL, "\"action\":\"list\"", DM_FALSE},
    {"cluster", "enroll", "revoke", BF_RPC_DEV_CLUSTER_ENROLL, "dev.cluster.enroll",
     "cluster enroll revoke", "device_id", DM_FALSE, DM_TRUE, NULL, "\"action\":\"revoke\"",
     DM_FALSE},
    {"cluster", "enroll", "logout", BF_RPC_DEV_CLUSTER_ENROLL, "dev.cluster.enroll",
     "cluster enroll logout", NULL, DM_FALSE, DM_TRUE, NULL, "\"action\":\"logout\"", DM_FALSE},
    {"cluster", "remote-control", "get", BF_RPC_DEV_REMOTE_CONTROL_POLICY,
     "dev.remote_control.policy", "cluster remote-control get", NULL, DM_FALSE, DM_FALSE, NULL,
     "\"action\":\"get\"", DM_FALSE},
    {"cluster", "remote-control", "set", BF_RPC_DEV_REMOTE_CONTROL_POLICY,
     "dev.remote_control.policy", "cluster remote-control set", NULL, DM_FALSE, DM_FALSE, NULL,
     "\"action\":\"set\"", DM_FALSE},
    {"cluster", "remote-control", "disconnect-all", BF_RPC_DEV_REMOTE_CONTROL_POLICY,
     "dev.remote_control.policy", "cluster remote-control disconnect-all", NULL, DM_FALSE, DM_FALSE,
     NULL, "\"action\":\"disconnect_all\"", DM_FALSE},
    {"cluster", "sync-policy", "get", BF_RPC_DEV_SYNC_POLICY_GET, "dev.sync.policy_get",
     "cluster sync-policy get", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"cluster", "sync-policy", "set", BF_RPC_DEV_SYNC_POLICY_SET, "dev.sync.policy_set",
     "cluster sync-policy set", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    /* 9. account */
    {"account", "catalog", "list", BF_RPC_CATALOG_LIST, "catalog.list", "account catalog list",
     NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"account", "vendor", "list", BF_RPC_AGENT_VENDOR_LIST, "agent.vendor.list",
     "account vendor list", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"account", "provider", "list", BF_RPC_ACCT_PROVIDER_LIST, "acct.provider.list",
     "account provider list", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"account", "provider", "upsert", BF_RPC_ACCT_PROVIDER_UPSERT, "acct.provider.upsert",
     "account provider upsert", NULL, DM_FALSE, DM_TRUE, "api_key", NULL, DM_FALSE},
    {"account", "provider", "delete", BF_RPC_ACCT_PROVIDER_DELETE, "acct.provider.delete",
     "account provider delete", "id", DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"account", "provider", "switch", BF_RPC_ACCT_PROVIDER_ACTIVATE, "acct.provider.activate",
     "account provider switch", "id", DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"account", "quota", "get", BF_RPC_ACCT_QUOTA_GET, "acct.quota.get", "account quota get", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"account", "quota", "probe", BF_RPC_ACCT_QUOTA_PROBE, "acct.quota.probe",
     "account quota probe", "id", DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"account", "env", "check", BF_RPC_ACCT_ENV_CHECK, "acct.env.check", "account env check", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"account", "outbound-proxy", "get", BF_RPC_ACCT_PROXY_GET, "acct.proxy.get",
     "account outbound-proxy get", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"account", "outbound-proxy", "set", BF_RPC_ACCT_PROXY_SET, "acct.proxy.set",
     "account outbound-proxy set", NULL, DM_FALSE, DM_TRUE, "password", NULL, DM_FALSE},
    /* 10. proxy */
    {"proxy", "status", NULL, BF_RPC_PROXY_STATUS, "proxy.status", "proxy status", NULL, DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"proxy", "config", "set", BF_RPC_PROXY_CONFIG_SET, "proxy.config.set", "proxy config set",
     NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"proxy", "upstream", "list", BF_RPC_PROXY_UPSTREAM_LIST, "proxy.upstream.list",
     "proxy upstream list", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"proxy", "upstream", "upsert", BF_RPC_PROXY_UPSTREAM_UPSERT, "proxy.upstream.upsert",
     "proxy upstream upsert", NULL, DM_FALSE, DM_TRUE, "api_key", NULL, DM_FALSE},
    {"proxy", "upstream", "delete", BF_RPC_PROXY_UPSTREAM_DELETE, "proxy.upstream.delete",
     "proxy upstream delete", "id", DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"proxy", "health", "reset", BF_RPC_PROXY_HEALTH_RESET, "proxy.health.reset",
     "proxy health reset", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    /* 11. usage */
    {"usage", "query", NULL, BF_RPC_ACCT_USAGE_QUERY, "acct.usage.query", "usage query", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"usage", "budget", "get", BF_RPC_ACCT_BUDGET_GET, "acct.budget.get", "usage budget get", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"usage", "budget", "set", BF_RPC_ACCT_BUDGET_SET, "acct.budget.set", "usage budget set", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    /* 12. sec */
    {"sec", "todo", "list", BF_RPC_SEC_TODO_LIST, "sec.todo.list", "sec todo list", NULL, DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"sec", "todo", "answer", BF_RPC_SEC_TODO_ANSWER, "sec.todo.answer", "sec todo answer",
     "todo_id", DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"sec", "grant", "list", BF_RPC_SEC_GRANT_LIST, "sec.grant.list", "sec grant list", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"sec", "grant", "revoke", BF_RPC_SEC_GRANT_REVOKE, "sec.grant.revoke", "sec grant revoke",
     "id", DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"sec", "delegate", "set", BF_RPC_SEC_DELEGATE_SET, "sec.delegate.set", "sec delegate set",
     NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"sec", "vault", "list", BF_RPC_SEC_VAULT_LIST, "sec.vault.list", "sec vault list", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"sec", "vault", "upsert", BF_RPC_SEC_VAULT_UPSERT, "sec.vault.upsert", "sec vault upsert",
     NULL, DM_FALSE, DM_TRUE, "secret", NULL, DM_FALSE},
    {"sec", "vault", "delete", BF_RPC_SEC_VAULT_DELETE, "sec.vault.delete", "sec vault delete",
     "ref_id", DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"sec", "vault", "submit", BF_RPC_SEC_VAULT_SUBMIT, "sec.vault.submit", "sec vault submit",
     NULL, DM_FALSE, DM_TRUE, "secret", NULL, DM_FALSE},
    {"sec", "vault", "request-ticket", BF_RPC_SEC_VAULT_REQUEST_TICKET, "sec.vault.request_ticket",
     "sec vault request-ticket", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    /* 13. tool (6 internal orchestration commands marked bHidden=DM_TRUE) */
    {"tool", "harness", "probe", BF_RPC_TOOL_DIAG_HARNESS, "tool.diag.harness",
     "tool harness probe", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"tool", "term", "open", BF_RPC_TOOL_TERM_OPEN, "tool.term.open", "tool term open", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"tool", "term", "write", BF_RPC_TOOL_TERM_WRITE, "tool.term.write", "tool term write",
     "term_id", DM_TRUE, DM_FALSE, NULL, NULL, DM_TRUE},
    {"tool", "term", "resize", BF_RPC_TOOL_TERM_RESIZE, "tool.term.resize", "tool term resize",
     "term_id", DM_TRUE, DM_FALSE, NULL, NULL, DM_TRUE},
    {"tool", "term", "history", BF_RPC_TOOL_TERM_HISTORY, "tool.term.history", "tool term history",
     "term_id", DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"tool", "term", "close", BF_RPC_TOOL_TERM_CLOSE, "tool.term.close", "tool term close",
     "term_id", DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"tool", "browser", "acl", BF_RPC_TOOL_BROWSER_ACL_LIST, "tool.browser.acl.list",
     "tool browser acl", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"tool", "browser", "lock", BF_RPC_TOOL_BROWSER_LOCK, "tool.browser.lock", "tool browser lock",
     NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_TRUE},
    {"tool", "browser", "cdp", BF_RPC_TOOL_BROWSER_CDP, "tool.browser.cdp", "tool browser cdp",
     NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"tool", "browser", "act", BF_RPC_TOOL_BROWSER_ACT, "tool.browser.act", "tool browser act",
     NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"tool", "browser", "takeover-resolve", BF_RPC_TOOL_BROWSER_TAKEOVER_RESOLVE,
     "tool.browser.takeover.resolve", "tool browser takeover-resolve", NULL, DM_FALSE, DM_FALSE,
     NULL, NULL, DM_FALSE},
    {"tool", "browser", "extract", BF_RPC_TOOL_BROWSER_EXTRACT, "tool.browser.extract",
     "tool browser extract", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"tool", "browser", "autofill", BF_RPC_TOOL_BROWSER_AUTOFILL, "tool.browser.autofill",
     "tool browser autofill", NULL, DM_FALSE, DM_TRUE, NULL, NULL, DM_TRUE},
    {"tool", "takeover", "request", BF_RPC_TOOL_TAKEOVER_REQUEST, "tool.takeover.request",
     "tool takeover request", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"tool", "file", "attach", BF_RPC_TOOL_FILE_ATTACH_LIST, "tool.file.attach.list",
     "tool file attach", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"tool", "file", "preview-token", BF_RPC_TOOL_FILE_PREVIEW_TOKEN, "tool.file.preview_token",
     "tool file preview-token", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_TRUE},
    {"tool", "file", "policy", BF_RPC_TOOL_ATTACHMENT_POLICY_GET, "tool.attachment.policy_get",
     "tool file policy", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"tool", "file", "cleanup", BF_RPC_TOOL_ATTACHMENT_CLEANUP, "tool.attachment.cleanup",
     "tool file cleanup", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"tool", "cua", "action", BF_RPC_TOOL_CU_ACTION, "tool.cu.action", "tool cua action", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_TRUE},
    {"tool", "cua", "lease", BF_RPC_TOOL_CU_LEASE_STATUS, "tool.cu.lease.status", "tool cua lease",
     NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"tool", "cua", "audit", BF_RPC_TOOL_CU_AUDIT_LIST, "tool.cu.audit.list", "tool cua audit",
     NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    /* 14. asset */
    {"asset", "mcp-tools", "list", BF_RPC_MCP_TOOLS_LIST, "mcp.tools.list", "asset mcp-tools list",
     NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"asset", "list", NULL, BF_RPC_ACCT_ASSET_LIST, "acct.asset.list", "asset list", NULL, DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"asset", "upsert", NULL, BF_RPC_ACCT_ASSET_UPSERT, "acct.asset.upsert", "asset upsert", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"asset", "delete", NULL, BF_RPC_ACCT_ASSET_DELETE, "acct.asset.delete", "asset delete", "id",
     DM_TRUE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"asset", "assign", NULL, BF_RPC_ACCT_ASSET_ASSIGN, "acct.asset.assign", "asset assign", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"asset", "unassign", NULL, BF_RPC_ACCT_ASSET_UNASSIGN, "acct.asset.unassign", "asset unassign",
     NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    /* 15. diag */
    {"diag", "ping", NULL, BF_RPC_DM_PING, "dm.ping", "diag ping", NULL, DM_FALSE, DM_FALSE, NULL,
     NULL, DM_FALSE},
    {"diag", "stat", NULL, BF_RPC_DM_STAT, "dm.stat", "diag stat", NULL, DM_FALSE, DM_FALSE, NULL,
     NULL, DM_FALSE},
    {"diag", "iface", "list", BF_RPC_DM_IFACE_LIST, "dm.iface.list", "diag iface list", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"diag", "log", "recent", BF_RPC_DM_LOG_RECENT, "dm.log.recent", "diag log recent", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"diag", "log", "level", BF_RPC_DM_LOG_LEVEL, "dm.log.level", "diag log level", "level",
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"diag", "shutdown", NULL, BF_RPC_DM_SHUTDOWN, "dm.shutdown", "diag shutdown", NULL, DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"diag", "snapshot", NULL, BF_RPC_TOOL_DIAG_SNAPSHOT, "tool.diag.snapshot", "diag snapshot",
     NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"diag", "proc", "list", BF_RPC_PROC_LIST, "proc.list", "diag proc list", NULL, DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"diag", "proc", "stop", BF_RPC_PROC_STOP, "proc.stop", "diag proc stop", "handle", DM_TRUE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"diag", "proc", "reap", BF_RPC_PROC_REAP, "proc.reap", "diag proc reap", NULL, DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"diag", "proc", "find", BF_RPC_PROC_FIND, "proc.find", "diag proc find", "bin", DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"diag", "pool", "list", BF_RPC_AGENT_POOL_LIST, "agent.pool.list", "diag pool list", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"diag", "pool", "config", BF_RPC_AGENT_POOL_CONFIG, "agent.pool.config", "diag pool config",
     NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"diag", "acp", "trace", BF_RPC_AGENT_ACP_TRACE, "agent.acp.trace", "diag acp trace", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"diag", "topology", NULL, BF_RPC_DEV_DIAG_TOPOLOGY, "dev.diag.topology", "diag topology", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    /* 顶层快捷别名（保留 status；dm ping/shutdown 已合并归口 diag） */
    {"status", NULL, NULL, BF_RPC_DEV_CLUSTER_STATUS, "dev.cluster.status", "status", NULL,
     DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE}};

static inline void bf_cli_print_help(dm_in FILE *pfOut, dm_in bool_t bJson)
{
  FILE *pf = (NULL != pfOut) ? pfOut : stdout;
  size_t uTotal = sizeof(g_astCliCmds) / sizeof(g_astCliCmds[0]);
  size_t uVis = 0u;
  size_t uI = 0u;

  for (uI = 0u; uI < uTotal; uI++)
  {
    if (DM_FALSE == g_astCliCmds[uI].bHidden)
    {
      uVis++;
    }
  }

  if (DM_TRUE == bJson)
  {
    bool_t bFirst = DM_TRUE;
    (void)fputs("{\"ok\":true,\"cmd\":\"help\",\"data\":{\"groups\":["
                "\"proj\",\"bot\",\"conv\",\"msg\",\"task\","
                "\"decision\",\"schedule\",\"cluster\",\"account\",\"proxy\","
                "\"usage\",\"sec\",\"tool\",\"asset\",\"diag\"],\"commands\":[",
                pf);
    for (uI = 0u; uI < uTotal; uI++)
    {
      if (DM_TRUE == g_astCliCmds[uI].bHidden)
      {
        continue;
      }
      if (DM_FALSE == bFirst)
      {
        (void)fputc(',', pf);
      }
      bFirst = DM_FALSE;
      (void)fprintf(pf, "\"%s\"", g_astCliCmds[uI].pcCmd);
    }
    (void)fputs("]}}\n", pf);
    return;
  }

  (void)fputs("Usage: botflow-cli [global options] <group> <subcommand> [args...]\n"
              "Global options (must precede <group>):\n"
              "  --json                 Output strict JSON envelope to stdout\n"
              "  --ipc <path>           Connect via local DM IPC socket/pipe\n"
              "  --addr <host:port>     Connect to botflow-core host:port\n"
              "  --host <ip>            Target host (default: 127.0.0.1)\n"
              "  --port <port>          Target port\n"
              "  --token <path_or_env>  Auth token file or env\n"
              "  --timeout-ms <ms>      Request timeout in ms (default: 15000)\n"
              "  --quiet / --verbose    Control stderr diagnostics\n"
              "  --version / -h, --help Show version or help\n"
              "Command groups (15) + top-level shortcut (status):\n"
              "  proj, bot, conv, msg, task, decision, schedule,\n"
              "  cluster, account, proxy, usage, sec, tool, asset, diag\n",
              pf);
  (void)fprintf(pf, "Commands (%u):\n", (unsigned)uVis);
  for (uI = 0u; uI < uTotal; uI++)
  {
    if (DM_TRUE == g_astCliCmds[uI].bHidden)
    {
      continue;
    }
    (void)fprintf(pf, "  %s\n", g_astCliCmds[uI].pcCmd);
  }
}

/* 构造逗号分隔整数数组（如 --bots 1,2 / --ids 1,2） */
static inline int bf_cli_append_i64_csv(dm_io bf_cli_jb_st *pstJ, dm_in const char *pcKey,
                                        dm_in const char *pcCsv)
{
  const char *pcP = pcCsv;
  bool_t bFirst = DM_TRUE;
  bf_cli_jb_comma(pstJ);
  bf_cli_jb_jstr(pstJ, pcKey);
  bf_cli_jb_put(pstJ, ":[");
  while ((NULL != pcP) && ('\0' != *pcP))
  {
    char acTok[32];
    size_t uLen = 0u;
    int64 i64V = 0;
    while (('\0' != *pcP) && (',' != *pcP) && (uLen < (sizeof(acTok) - 1u)))
    {
      acTok[uLen++] = *pcP++;
    }
    acTok[uLen] = '\0';
    if (',' == *pcP)
    {
      pcP++;
    }
    if (!bf_cli_parse_i64(acTok, &i64V))
    {
      return DM__INVALID;
    }
    if (DM_FALSE == bFirst)
    {
      bf_cli_jb_put_n(pstJ, ",", 1u);
    }
    bFirst = DM_FALSE;
    {
      char acN[32];
      int iN = snprintf(acN, sizeof(acN), "%lld", (long long)i64V);
      if (iN > 0)
      {
        bf_cli_jb_put_n(pstJ, acN, (size_t)iN);
      }
    }
  }
  bf_cli_jb_put_n(pstJ, "]", 1u);
  return DM_OK;
}

/* 构造逗号分隔字符串数组（如 --dirs d1,d2） */
static inline void bf_cli_append_str_csv(dm_io bf_cli_jb_st *pstJ, dm_in const char *pcKey,
                                         dm_in const char *pcCsv)
{
  const char *pcP = pcCsv;
  bool_t bFirst = DM_TRUE;
  bf_cli_jb_comma(pstJ);
  bf_cli_jb_jstr(pstJ, pcKey);
  bf_cli_jb_put(pstJ, ":[");
  while ((NULL != pcP) && ('\0' != *pcP))
  {
    char acTok[512];
    size_t uLen = 0u;
    while (('\0' != *pcP) && (',' != *pcP) && (uLen < (sizeof(acTok) - 1u)))
    {
      acTok[uLen++] = *pcP++;
    }
    acTok[uLen] = '\0';
    if (',' == *pcP)
    {
      pcP++;
    }
    if (DM_FALSE == bFirst)
    {
      bf_cli_jb_put_n(pstJ, ",", 1u);
    }
    bFirst = DM_FALSE;
    bf_cli_jb_jstr(pstJ, acTok);
  }
  bf_cli_jb_put_n(pstJ, "]", 1u);
}

#include "bf_cli_handoff_inc.h"
#include "bf_cli_judge_inc.h"
#include "bf_cli_vault_run_inc.h"

/* 匹配命令并消费 4 级嵌套子命令（如 tool browser acl set / tool cua lease release） */
static inline const bf_cli_cmd_spec_st *bf_cli_match_cmd(dm_in int argc, dm_in char *const *argv,
                                                         dm_io int *piIdx,
                                                         dm_out bf_cli_rpc_req_st *pstReq)
{
  int iPos = *piIdx;
  size_t uI = 0u;
  const bf_cli_cmd_spec_st *pstMatch = NULL;

  if (iPos >= argc)
  {
    return NULL;
  }
  /* 优先 3 段匹配，再 2 段匹配，最后 1 段顶层命令匹配（如 status） */
  for (uI = 0u; uI < (sizeof(g_astCliCmds) / sizeof(g_astCliCmds[0])); uI++)
  {
    const bf_cli_cmd_spec_st *pstC = &g_astCliCmds[uI];
    if ((NULL != pstC->pcSub1) && (NULL != pstC->pcSub2) && ((iPos + 2) < argc) &&
        (0 == strcmp(argv[iPos], pstC->pcGrp)) && (0 == strcmp(argv[iPos + 1], pstC->pcSub1)) &&
        (0 == strcmp(argv[iPos + 2], pstC->pcSub2)))
    {
      pstMatch = pstC;
      *piIdx = iPos + 3;
      break;
    }
  }
  if ((NULL == pstMatch) && ((iPos + 1) < argc))
  {
    for (uI = 0u; uI < (sizeof(g_astCliCmds) / sizeof(g_astCliCmds[0])); uI++)
    {
      const bf_cli_cmd_spec_st *pstC = &g_astCliCmds[uI];
      if ((NULL != pstC->pcSub1) && (NULL == pstC->pcSub2) &&
          (0 == strcmp(argv[iPos], pstC->pcGrp)) && (0 == strcmp(argv[iPos + 1], pstC->pcSub1)))
      {
        pstMatch = pstC;
        *piIdx = iPos + 2;
        break;
      }
    }
  }
  if (NULL == pstMatch)
  {
    for (uI = 0u; uI < (sizeof(g_astCliCmds) / sizeof(g_astCliCmds[0])); uI++)
    {
      const bf_cli_cmd_spec_st *pstC = &g_astCliCmds[uI];
      if ((NULL == pstC->pcSub1) && (NULL == pstC->pcSub2) &&
          (0 == strcmp(argv[iPos], pstC->pcGrp)))
      {
        pstMatch = pstC;
        *piIdx = iPos + 1;
        break;
      }
    }
  }
  if (NULL == pstMatch)
  {
    pstMatch = bf_cli_match_handoff_cmd(argc, argv, piIdx);
  }
  if (NULL == pstMatch)
  {
    pstMatch = bf_cli_match_judge_cmd(argc, argv, piIdx);
  }
  if (NULL == pstMatch)
  {
    pstMatch = bf_cli_match_vault_ext_cmd(argc, argv, piIdx);
  }
  if (NULL == pstMatch)
  {
    return NULL;
  }

  pstReq->u32LinkID = pstMatch->u32LinkID;
  bf_cli_str_copy(pstReq->acRpcName, sizeof(pstReq->acRpcName), pstMatch->pcRpc);
  bf_cli_str_copy(pstReq->acCmdName, sizeof(pstReq->acCmdName), pstMatch->pcCmd);

  /* 处理 4 段子命令（tool browser acl set|list|delete / file attach|policy / cua lease|audit） */
  if ((*piIdx < argc) && ('-' != argv[*piIdx][0]))
  {
    const char *pcSub3 = argv[*piIdx];
    if (BF_RPC_TOOL_BROWSER_ACL_LIST == pstReq->u32LinkID)
    {
      if (0 == strcmp(pcSub3, "set"))
      {
        pstReq->u32LinkID = BF_RPC_TOOL_BROWSER_ACL_SET;
        bf_cli_str_copy(pstReq->acRpcName, sizeof(pstReq->acRpcName), "tool.browser.acl.set");
        bf_cli_str_copy(pstReq->acCmdName, sizeof(pstReq->acCmdName), "tool browser acl set");
        (*piIdx)++;
      }
      else if (0 == strcmp(pcSub3, "list"))
      {
        bf_cli_str_copy(pstReq->acCmdName, sizeof(pstReq->acCmdName), "tool browser acl list");
        (*piIdx)++;
      }
      else if (0 == strcmp(pcSub3, "delete"))
      {
        pstReq->u32LinkID = BF_RPC_TOOL_BROWSER_ACL_DELETE;
        bf_cli_str_copy(pstReq->acRpcName, sizeof(pstReq->acRpcName), "tool.browser.acl.delete");
        bf_cli_str_copy(pstReq->acCmdName, sizeof(pstReq->acCmdName), "tool browser acl delete");
        (*piIdx)++;
      }
    }
    else if (BF_RPC_TOOL_FILE_ATTACH_LIST == pstReq->u32LinkID)
    {
      if (0 == strcmp(pcSub3, "add"))
      {
        pstReq->u32LinkID = BF_RPC_TOOL_FILE_ATTACH_ADD;
        bf_cli_str_copy(pstReq->acRpcName, sizeof(pstReq->acRpcName), "tool.file.attach.add");
        bf_cli_str_copy(pstReq->acCmdName, sizeof(pstReq->acCmdName), "tool file attach add");
        (*piIdx)++;
      }
      else if (0 == strcmp(pcSub3, "list"))
      {
        bf_cli_str_copy(pstReq->acCmdName, sizeof(pstReq->acCmdName), "tool file attach list");
        (*piIdx)++;
      }
    }
    else if (BF_RPC_TOOL_ATTACHMENT_POLICY_GET == pstReq->u32LinkID)
    {
      if (0 == strcmp(pcSub3, "set"))
      {
        pstReq->u32LinkID = BF_RPC_TOOL_ATTACHMENT_POLICY_SET;
        bf_cli_str_copy(pstReq->acRpcName, sizeof(pstReq->acRpcName), "tool.attachment.policy_set");
        bf_cli_str_copy(pstReq->acCmdName, sizeof(pstReq->acCmdName), "tool file policy set");
        (*piIdx)++;
      }
      else if (0 == strcmp(pcSub3, "get"))
      {
        bf_cli_str_copy(pstReq->acCmdName, sizeof(pstReq->acCmdName), "tool file policy get");
        (*piIdx)++;
      }
    }
    else if (BF_RPC_TOOL_CU_LEASE_STATUS == pstReq->u32LinkID)
    {
      if (0 == strcmp(pcSub3, "release"))
      {
        pstReq->u32LinkID = BF_RPC_TOOL_CU_LEASE_RELEASE;
        bf_cli_str_copy(pstReq->acRpcName, sizeof(pstReq->acRpcName), "tool.cu.lease.release");
        bf_cli_str_copy(pstReq->acCmdName, sizeof(pstReq->acCmdName), "tool cua lease release");
        (*piIdx)++;
      }
      else if (0 == strcmp(pcSub3, "status"))
      {
        bf_cli_str_copy(pstReq->acCmdName, sizeof(pstReq->acCmdName), "tool cua lease status");
        (*piIdx)++;
      }
    }
    else if ((BF_RPC_TOOL_CU_AUDIT_LIST == pstReq->u32LinkID) && (0 == strcmp(pcSub3, "list")))
    {
      bf_cli_str_copy(pstReq->acCmdName, sizeof(pstReq->acCmdName), "tool cua audit list");
      (*piIdx)++;
    }
  }

  pstReq->bIsSensitive = bf_rpc_is_sensitive(pstReq->u32LinkID);
  if (DM_TRUE == pstReq->bIsSensitive)
  {
    pstReq->u8FrameFlags |= (uint8)DM_FRAME_F_SENSITIVE;
  }
  return pstMatch;
}

/* 解析全量命令行参数（全局参数支持出现在命令前后任意位置） */
static inline int bf_cli_parse_args(dm_in int argc, dm_in char *const *argv, dm_in FILE *pfIn,
                                    dm_out bf_cli_global_opt_st *pstOpt,
                                    dm_out bf_cli_rpc_req_st *pstReq, dm_out char *pcErrMsg,
                                    dm_in size_t uErrCap)
{
  const char *apcCmdArgv[128];
  int iCmdArgc = 0;
  int i = 1;
  int iIdx = 0;
  const bf_cli_cmd_spec_st *pstSpec = NULL;
  bf_cli_jb_st stJ;
  bool_t bSeenCmd = DM_FALSE;
  bool_t bSeenDashDash = DM_FALSE;
  bool_t bPosConsumed = DM_FALSE;
  bool_t bHandoffDeferSet = DM_FALSE;
  bf_cli_vault_run_state_st stVaultRun;
  char acSecret[BF_CLI_SECRET_CAP];

  memset(pstOpt, 0, sizeof(*pstOpt));
  memset(pstReq, 0, sizeof(*pstReq));
  memset(&stVaultRun, 0, sizeof(stVaultRun));
  memset(acSecret, 0, sizeof(acSecret));
  pstOpt->pcHost = "127.0.0.1";
  pstOpt->u32TimeoutMs = 15000u;

  /* 1. 分离全局连接选项（仅在首个子命令 token 之前解析，避免抢占子命令 --port 等参数）与子命令参数
   */
  while (i < argc)
  {
    const char *pcA = argv[i];
    if (DM_TRUE == bSeenDashDash)
    {
      if (iCmdArgc < 127)
        apcCmdArgv[iCmdArgc++] = pcA;
      i++;
      continue;
    }
    if (0 == strcmp(pcA, "--"))
    {
      bSeenDashDash = DM_TRUE;
      if (iCmdArgc < 127)
        apcCmdArgv[iCmdArgc++] = pcA;
      i++;
      continue;
    }
    if (0 == strcmp(pcA, "--json"))
    {
      pstOpt->bJson = DM_TRUE;
    }
    else if (0 == strcmp(pcA, "--quiet"))
    {
      pstOpt->bQuiet = DM_TRUE;
    }
    else if (0 == strcmp(pcA, "--verbose"))
    {
      pstOpt->bVerbose = DM_TRUE;
    }
    else if (0 == strcmp(pcA, "--version"))
    {
      pstOpt->bVersion = DM_TRUE;
    }
    else if ((0 == strcmp(pcA, "--help")) || (0 == strcmp(pcA, "-h")))
    {
      pstOpt->bHelp = DM_TRUE;
    }
    else if ((DM_FALSE == bSeenCmd) && (0 == strcmp(pcA, "--ipc")) && ((i + 1) < argc))
    {
      pstOpt->pcIpcPath = argv[++i];
    }
    else if ((DM_FALSE == bSeenCmd) && (0 == strcmp(pcA, "--addr")) && ((i + 1) < argc))
    {
      pstOpt->pcAddr = argv[++i];
      pstOpt->bHasHostOrPort = DM_TRUE;
    }
    else if ((DM_FALSE == bSeenCmd) && (0 == strcmp(pcA, "--host")) && ((i + 1) < argc))
    {
      pstOpt->pcHost = argv[++i];
      pstOpt->bHasHostOrPort = DM_TRUE;
    }
    else if ((DM_FALSE == bSeenCmd) && (0 == strcmp(pcA, "--port")) && ((i + 1) < argc))
    {
      int64 i64P = 0;
      if (!bf_cli_parse_i64(argv[++i], &i64P) || (i64P < 1) || (i64P > 65535))
      {
        bf_cli_str_copy(pcErrMsg, uErrCap, "invalid --port");
        return DM__INVALID;
      }
      pstOpt->u16Port = (uint16)i64P;
      pstOpt->bHasHostOrPort = DM_TRUE;
    }
    else if ((DM_FALSE == bSeenCmd) && (0 == strcmp(pcA, "--token")) && ((i + 1) < argc))
    {
      pstOpt->pcTokenPath = argv[++i];
    }
    else if ((DM_FALSE == bSeenCmd) && (0 == strcmp(pcA, "--timeout-ms")) && ((i + 1) < argc))
    {
      int64 i64T = 0;
      if (!bf_cli_parse_i64(argv[++i], &i64T) || (i64T < 1) || (i64T > 600000))
      {
        bf_cli_str_copy(pcErrMsg, uErrCap, "invalid --timeout-ms");
        return DM__INVALID;
      }
      pstOpt->u32TimeoutMs = (uint32)i64T;
    }
    else if (iCmdArgc < 127)
    {
      if ('-' != pcA[0])
      {
        bSeenCmd = DM_TRUE;
      }
      apcCmdArgv[iCmdArgc++] = pcA;
    }
    i++;
  }

  if ((DM_TRUE == pstOpt->bVersion) || (DM_TRUE == pstOpt->bHelp) || (0 == iCmdArgc))
  {
    return DM_OK;
  }

  /* 2. 匹配命令树 */
  pstSpec = bf_cli_match_cmd(iCmdArgc, (char *const *)apcCmdArgv, &iIdx, pstReq);
  if (NULL == pstSpec)
  {
    bf_cli_str_copy(pcErrMsg, uErrCap, "unknown command or subcommand");
    return DM__INVALID;
  }

  /* 3. 构造动态受限 JSON 载荷并严格校验敏感输入红线 */
  bf_cli_dynbuf_init(&pstReq->stReqBuf, 0u, BF_CLI_REQ_JSON_MAX, pstReq->bIsSensitive);
  bf_cli_jb_init_dyn(&stJ, &pstReq->stReqBuf);
  bf_cli_jb_put_n(&stJ, "{", 1u);
  if (NULL != pstSpec->pcFixedKv)
  {
    bf_cli_jb_comma(&stJ);
    bf_cli_jb_put(&stJ, pstSpec->pcFixedKv);
  }

  while (iIdx < iCmdArgc)
  {
    const char *pcA = apcCmdArgv[iIdx];

    /* 严禁明文密钥命令行标志 */
    if (DM_TRUE == bf_cli_is_forbidden_secret_flag(pcA))
    {
      bf_cli_zero_mem(acSecret, sizeof(acSecret));
      bf_cli_rpc_req_fini(pstReq);
      bf_cli_str_copy(pcErrMsg, uErrCap,
                      "secrets forbidden in argv; use --secret-stdin or --secret-env");
      return DM__INVALID;
    }

    /* 位置参数处理（敏感命令严禁多余位置参数防密钥落入历史） */
    if ('-' != pcA[0])
    {
      if ((NULL != pstSpec->pcPosKey) && (DM_FALSE == bPosConsumed))
      {
        if (DM_TRUE == pstSpec->bPosInt)
        {
          int64 i64V = 0;
          if (!bf_cli_parse_i64(pcA, &i64V))
          {
            bf_cli_zero_mem(acSecret, sizeof(acSecret));
            bf_cli_rpc_req_fini(pstReq);
            bf_cli_str_copy(pcErrMsg, uErrCap, "expected integer positional argument");
            return DM__INVALID;
          }
          bf_cli_jb_kv_i64(&stJ, pstSpec->pcPosKey, i64V);
        }
        else
        {
          bf_cli_jb_kv_str(&stJ, pstSpec->pcPosKey, pcA);
        }
        bPosConsumed = DM_TRUE;
        iIdx++;
        continue;
      }
      bf_cli_zero_mem(acSecret, sizeof(acSecret));
      bf_cli_rpc_req_fini(pstReq);
      if (DM_TRUE == pstReq->bIsSensitive)
      {
        bf_cli_str_copy(pcErrMsg, uErrCap,
                        "positional secret argument forbidden; use --secret-stdin or --secret-env");
      }
      else
      {
        bf_cli_str_copy(pcErrMsg, uErrCap, "unexpected positional argument");
      }
      return DM__INVALID;
    }

    /* 敏感输入 --secret-stdin / --secret-env / --content-stdin */
    if (0 == strcmp(pcA, "--secret-stdin"))
    {
      const char *pcKey = (NULL != pstSpec->pcSecretKey) ? pstSpec->pcSecretKey : "secret";
      pstReq->bHasSecretInput = DM_TRUE;
      pstReq->stReqBuf.bSensitive = DM_TRUE;
      if (BF_RPC_SEC_VAULT_UPSERT == pstReq->u32LinkID)
      {
        bf_cli_dynbuf_st stSecDyn;
        int iReadRc = bf_cli_read_stdin_dyn(pfIn, &stSecDyn, 49152u, DM_FALSE, DM_TRUE);
        if (DM_OK != iReadRc)
        {
          bf_cli_rpc_req_fini(pstReq);
          bf_cli_str_copy(pcErrMsg, uErrCap,
                          (DM__OVERFLOW == iReadRc) ? "secret from stdin exceeds 49152B limit"
                                                    : "empty secret from stdin");
          return iReadRc;
        }
        bf_cli_jb_kv_str(&stJ, pcKey, (NULL != stSecDyn.pcBuf) ? stSecDyn.pcBuf : "");
        bf_cli_dynbuf_fini(&stSecDyn, DM_TRUE);
      }
      else
      {
        int iReadRc = bf_cli_read_stdin(pfIn, acSecret, sizeof(acSecret), DM_TRUE);
        if (DM_OK != iReadRc)
        {
          bf_cli_zero_mem(acSecret, sizeof(acSecret));
          bf_cli_rpc_req_fini(pstReq);
          bf_cli_str_copy(pcErrMsg, uErrCap,
                          (DM__OVERFLOW == iReadRc) ? "secret from stdin exceeds 4095B limit"
                                                    : "empty secret from stdin");
          return iReadRc;
        }
        bf_cli_jb_kv_str(&stJ, pcKey, acSecret);
        bf_cli_zero_mem(acSecret, sizeof(acSecret));
      }
      pstReq->u8FrameFlags |= (uint8)DM_FRAME_F_SENSITIVE;
      iIdx++;
      continue;
    }
    if ((0 == strcmp(pcA, "--secret-env")) && ((iIdx + 1) < iCmdArgc))
    {
      const char *pcEnv = apcCmdArgv[++iIdx];
      char acVal[BF_CLI_SECRET_CAP];
      const char *pcKey = (NULL != pstSpec->pcSecretKey) ? pstSpec->pcSecretKey : "secret";
      pstReq->bHasSecretInput = DM_TRUE;
      pstReq->stReqBuf.bSensitive = DM_TRUE;
      if (DM_TRUE != bf_env_get(pcEnv, acVal, sizeof(acVal)))
      {
        bf_cli_zero_mem(acVal, sizeof(acVal));
        bf_cli_rpc_req_fini(pstReq);
        bf_cli_str_copy(pcErrMsg, uErrCap, "secret env variable empty or unset");
        return DM__INVALID;
      }
      bf_cli_jb_kv_str(&stJ, pcKey, acVal);
      bf_cli_zero_mem(acVal, sizeof(acVal));
      pstReq->u8FrameFlags |= (uint8)DM_FRAME_F_SENSITIVE;
      iIdx++;
      continue;
    }
    if (0 == strcmp(pcA, "--content-stdin"))
    {
      bf_cli_dynbuf_st stBody;
      int iReadRc = bf_cli_read_stdin_dyn(pfIn, &stBody, BF_CLI_CONTENT_STDIN_MAX, DM_FALSE,
                                          pstReq->bIsSensitive);
      if (DM_OK != iReadRc)
      {
        bf_cli_rpc_req_fini(pstReq);
        bf_cli_str_copy(pcErrMsg, uErrCap,
                        (DM__OVERFLOW == iReadRc)
                            ? "content from stdin exceeds 256KiB limit; refusing to truncate"
                            : "empty content from stdin");
        return iReadRc;
      }
      bf_cli_jb_kv_str(&stJ, "content", (NULL != stBody.pcBuf) ? stBody.pcBuf : "");
      bf_cli_dynbuf_fini(&stBody, DM_TRUE);
      iIdx++;
      continue;
    }

    /* 布尔开关标志 */
    if (DM_TRUE ==
        bf_cli_handle_handoff_opt(pcA, &iIdx, iCmdArgc, apcCmdArgv, &stJ, &bHandoffDeferSet))
    {
      iIdx++;
      continue;
    }
    {
      bool_t bJHandled = DM_FALSE;
      int iJRc = bf_cli_handle_judge_opt(pstReq->u32LinkID, pcA, &iIdx, iCmdArgc, apcCmdArgv, pfIn,
                                         &stJ, &bJHandled, pcErrMsg, uErrCap);
      if (DM_OK != iJRc)
      {
        bf_cli_zero_mem(acSecret, sizeof(acSecret));
        bf_cli_rpc_req_fini(pstReq);
        return iJRc;
      }
      if (DM_TRUE == bJHandled)
      {
        iIdx++;
        continue;
      }
    }
    {
      bool_t bVExt = DM_FALSE;
      int iVExtRc = bf_cli_handle_vault_ext_opt(pstReq->u32LinkID, pcA, &iIdx, iCmdArgc, apcCmdArgv,
                                                &stJ, &stVaultRun, &bVExt);
      if (DM_OK != iVExtRc)
      {
        bf_cli_zero_mem(acSecret, sizeof(acSecret));
        bf_cli_rpc_req_fini(pstReq);
        bf_cli_str_copy(pcErrMsg, uErrCap, "invalid vault run/grant/audit option");
        return iVExtRc;
      }
      if (DM_TRUE == bVExt)
      {
        iIdx++;
        continue;
      }
    }
    if (0 == strcmp(pcA, "--include-archived"))
    {
      bf_cli_jb_kv_bool(&stJ, "include_archived", DM_TRUE);
    }
    else if (0 == strcmp(pcA, "--undo"))
    {
      bf_cli_jb_kv_bool(&stJ, "archived", DM_FALSE);
    }
    else if ((0 == strcmp(pcA, "--yes")) || (0 == strcmp(pcA, "--force")))
    {
      bf_cli_jb_kv_bool(&stJ, "force", DM_TRUE);
    }
    else if (0 == strcmp(pcA, "--copy-memory"))
    {
      bf_cli_jb_kv_bool(&stJ, "copy_memory", DM_TRUE);
    }
    else if ((0 == strcmp(pcA, "--deep")) && ((BF_RPC_CHAT_PROJ_COPY_TEAM == pstReq->u32LinkID) ||
                                              (BF_RPC_CHAT_PROJ_DEEP_COPY == pstReq->u32LinkID)))
    {
      pstReq->u32LinkID = BF_RPC_CHAT_PROJ_DEEP_COPY;
      bf_cli_str_copy(pstReq->acRpcName, sizeof(pstReq->acRpcName), "chat.proj.deep_copy");
    }
    else if (0 == strcmp(pcA, "--wait-idle"))
    {
      bf_cli_jb_kv_bool(&stJ, "wait_idle", DM_TRUE);
    }
    else if (0 == strcmp(pcA, "--no-cancel"))
    {
      bf_cli_jb_kv_bool(&stJ, "cancel_active_turn", DM_FALSE);
    }
    else if (0 == strcmp(pcA, "--run-now"))
    {
      bf_cli_jb_kv_bool(&stJ, "run_now", DM_TRUE);
    }
    else if (0 == strcmp(pcA, "--dry-run"))
    {
      bf_cli_jb_kv_bool(&stJ, "dry_run", DM_TRUE);
    }
    else if (0 == strcmp(pcA, "--clear-all"))
    {
      bf_cli_jb_kv_bool(&stJ, "clear_all", DM_TRUE);
    }
    else if ((0 == strcmp(pcA, "--enabled")) &&
             (((iIdx + 1) >= iCmdArgc) || ('-' == apcCmdArgv[iIdx + 1][0])))
    {
      bf_cli_jb_kv_bool(
          &stJ, (BF_RPC_DEV_SYNC_POLICY_SET == pstReq->u32LinkID) ? "sync_enabled" : "enabled",
          DM_TRUE);
    }
    else if ((0 == strcmp(pcA, "--metered")) &&
             (((iIdx + 1) >= iCmdArgc) || ('-' == apcCmdArgv[iIdx + 1][0])))
    {
      bf_cli_jb_kv_bool(&stJ, "is_metered", DM_TRUE);
    }
    else if ((iIdx + 1) < iCmdArgc)
    {
      const char *pcVal = apcCmdArgv[++iIdx];
      int64 i64N = 0;
      double dN = 0.0;
      bool_t bV = DM_FALSE;

      /* 严格整型参数（含 --expected-bind-epoch） */
      if (0 == strcmp(pcA, "--expected-bind-epoch"))
      {
        if (!bf_cli_parse_i64(pcVal, &i64N) || (i64N < 0))
        {
          bf_cli_rpc_req_fini(pstReq);
          bf_cli_str_copy(pcErrMsg, uErrCap, "invalid --expected-bind-epoch");
          return DM__INVALID;
        }
        bf_cli_jb_kv_i64(&stJ, "expected_bind_epoch", i64N);
      }
      else if ((0 == strcmp(pcA, "--proj")) || (0 == strcmp(pcA, "--proj-id")))
      {
        if (!bf_cli_parse_i64(pcVal, &i64N))
        {
          bf_cli_rpc_req_fini(pstReq);
          bf_cli_str_copy(pcErrMsg, uErrCap, "invalid --proj");
          return DM__INVALID;
        }
        bf_cli_jb_kv_i64(&stJ, "proj_id", i64N);
      }
      else if ((0 == strcmp(pcA, "--bot")) || (0 == strcmp(pcA, "--bot-id")) ||
               (0 == strcmp(pcA, "--wakeup-bot")))
      {
        if (!bf_cli_parse_i64(pcVal, &i64N))
        {
          bf_cli_rpc_req_fini(pstReq);
          bf_cli_str_copy(pcErrMsg, uErrCap, "invalid --bot");
          return DM__INVALID;
        }
        bf_cli_jb_kv_i64(&stJ, (0 == strcmp(pcA, "--wakeup-bot")) ? "wakeup_bot_id" : "bot_id",
                         i64N);
      }
      else if ((0 == strcmp(pcA, "--conv")) || (0 == strcmp(pcA, "--conv-id")))
      {
        if (!bf_cli_parse_i64(pcVal, &i64N))
        {
          bf_cli_rpc_req_fini(pstReq);
          bf_cli_str_copy(pcErrMsg, uErrCap, "invalid --conv");
          return DM__INVALID;
        }
        bf_cli_jb_kv_i64(&stJ, "conv_id", i64N);
      }
      else if (0 == strcmp(pcA, "--port"))
      {
        if (!bf_cli_parse_i64(pcVal, &i64N) || (i64N < 1) || (i64N > 65535))
        {
          bf_cli_rpc_req_fini(pstReq);
          bf_cli_str_copy(pcErrMsg, uErrCap, "invalid --port");
          return DM__INVALID;
        }
        bf_cli_jb_kv_i64(
            &stJ, (BF_RPC_PROXY_CONFIG_SET == pstReq->u32LinkID) ? "listen_port" : "port", i64N);
      }
      else if ((0 == strcmp(pcA, "--id")) || (0 == strcmp(pcA, "--msg")) ||
               (0 == strcmp(pcA, "--turn")) || (0 == strcmp(pcA, "--group")) ||
               (0 == strcmp(pcA, "--asset")) || (0 == strcmp(pcA, "--upstream")) ||
               (0 == strcmp(pcA, "--manager-bot")) || (0 == strcmp(pcA, "--reply-to")) ||
               (0 == strcmp(pcA, "--before-seq")) || (0 == strcmp(pcA, "--mark-read-seq")) ||
               (0 == strcmp(pcA, "--limit")) || (0 == strcmp(pcA, "--since-ms")) ||
               (0 == strcmp(pcA, "--quorum")) || (0 == strcmp(pcA, "--tier")) ||
               (0 == strcmp(pcA, "--outage-sec")) || (0 == strcmp(pcA, "--mask")) ||
               (0 == strcmp(pcA, "--days")) || (0 == strcmp(pcA, "--cols")) ||
               (0 == strcmp(pcA, "--rows")) || (0 == strcmp(pcA, "--line")) ||
               (0 == strcmp(pcA, "--max-sessions")) || (0 == strcmp(pcA, "--idle-close-sec")) ||
               (0 == strcmp(pcA, "--cb-fails")) || (0 == strcmp(pcA, "--scope-id")))
      {
        const char *pcJKey = "id";
        if ((0 == strcmp(pcA, "--id")) &&
            ((BF_RPC_TASK_PAUSE == pstReq->u32LinkID) || (BF_RPC_TASK_RESUME == pstReq->u32LinkID)))
        {
          bf_cli_jb_kv_str(&stJ, "scope_id", pcVal);
          iIdx++;
          continue;
        }
        if (!bf_cli_parse_i64(pcVal, &i64N))
        {
          bf_cli_rpc_req_fini(pstReq);
          bf_cli_str_copy(pcErrMsg, uErrCap, "invalid numeric option value");
          return DM__INVALID;
        }
        if (0 == strcmp(pcA, "--msg"))
          pcJKey = "msg_id";
        else if (0 == strcmp(pcA, "--turn"))
          pcJKey = "turn_id";
        else if (0 == strcmp(pcA, "--group"))
          pcJKey = "group_id";
        else if (0 == strcmp(pcA, "--asset"))
          pcJKey = "asset_id";
        else if (0 == strcmp(pcA, "--upstream"))
          pcJKey = "upstream_id";
        else if (0 == strcmp(pcA, "--manager-bot"))
          pcJKey = "manager_bot_id";
        else if (0 == strcmp(pcA, "--reply-to"))
          pcJKey = "reply_to";
        else if (0 == strcmp(pcA, "--before-seq"))
          pcJKey = "before_seq";
        else if (0 == strcmp(pcA, "--mark-read-seq"))
          pcJKey = "mark_read_seq";
        else if (0 == strcmp(pcA, "--limit"))
          pcJKey = "limit";
        else if (0 == strcmp(pcA, "--since-ms"))
          pcJKey = "since_ms";
        else if (0 == strcmp(pcA, "--quorum"))
          pcJKey = "quorum_cnt";
        else if (0 == strcmp(pcA, "--tier"))
          pcJKey = "role_tier";
        else if (0 == strcmp(pcA, "--outage-sec"))
          pcJKey = "outage_timeout_sec";
        else if (0 == strcmp(pcA, "--mask"))
          pcJKey = "scope_mask";
        else if (0 == strcmp(pcA, "--days"))
          pcJKey =
              (BF_RPC_TOOL_ATTACHMENT_POLICY_SET == pstReq->u32LinkID) ? "retention_days" : "days";
        else if (0 == strcmp(pcA, "--cols"))
          pcJKey = "cols";
        else if (0 == strcmp(pcA, "--rows"))
          pcJKey = "rows";
        else if (0 == strcmp(pcA, "--line"))
          pcJKey = "line_no";
        else if (0 == strcmp(pcA, "--max-sessions"))
          pcJKey = "max_sessions";
        else if (0 == strcmp(pcA, "--idle-close-sec"))
          pcJKey = "idle_close_sec";
        else if (0 == strcmp(pcA, "--cb-fails"))
          pcJKey = "default_cb_fails";
        else if (0 == strcmp(pcA, "--scope-id"))
          pcJKey = "scope_id";
        bf_cli_jb_kv_i64(&stJ, pcJKey, i64N);
      }
      else if ((0 == strcmp(pcA, "--warn-usd")) || (0 == strcmp(pcA, "--block-usd")))
      {
        if (!bf_cli_parse_f64(pcVal, &dN))
        {
          bf_cli_rpc_req_fini(pstReq);
          bf_cli_str_copy(pcErrMsg, uErrCap, "invalid float usd option");
          return DM__INVALID;
        }
        bf_cli_jb_kv_f64(&stJ, (0 == strcmp(pcA, "--warn-usd")) ? "warn_usd" : "block_usd", dN);
      }
      else if ((0 == strcmp(pcA, "--enabled")) || (0 == strcmp(pcA, "--pinned")) ||
               (0 == strcmp(pcA, "--hidden")) || (0 == strcmp(pcA, "--handoff-summary")) ||
               (0 == strcmp(pcA, "--ext-director")) || (0 == strcmp(pcA, "--allow")) ||
               (0 == strcmp(pcA, "--bridge-on")) || (0 == strcmp(pcA, "--metered")) ||
               (0 == strcmp(pcA, "--active")))
      {
        const char *pcJKey = "enabled";
        if (!bf_cli_parse_bool(pcVal, &bV))
        {
          bf_cli_rpc_req_fini(pstReq);
          bf_cli_str_copy(pcErrMsg, uErrCap, "invalid boolean option");
          return DM__INVALID;
        }
        if (0 == strcmp(pcA, "--enabled"))
          pcJKey = (BF_RPC_DEV_SYNC_POLICY_SET == pstReq->u32LinkID) ? "sync_enabled" : "enabled";
        else if (0 == strcmp(pcA, "--pinned"))
          pcJKey = "pinned";
        else if (0 == strcmp(pcA, "--hidden"))
          pcJKey = "hidden";
        else if (0 == strcmp(pcA, "--handoff-summary"))
          pcJKey = "handoff_summary";
        else if (0 == strcmp(pcA, "--ext-director"))
          pcJKey = "ext_director";
        else if (0 == strcmp(pcA, "--allow"))
          pcJKey = "allow_desktop_takeover";
        else if (0 == strcmp(pcA, "--bridge-on"))
          pcJKey = "protocol_bridge_on";
        else if (0 == strcmp(pcA, "--metered"))
          pcJKey = "is_metered";
        else if (0 == strcmp(pcA, "--active"))
          pcJKey = "active";
        bf_cli_jb_kv_bool(&stJ, pcJKey, bV);
      }
      else if (0 == strcmp(pcA, "--bots"))
      {
        if (DM_OK != bf_cli_append_i64_csv(&stJ, "bots", pcVal))
        {
          bf_cli_rpc_req_fini(pstReq);
          bf_cli_str_copy(pcErrMsg, uErrCap, "invalid --bots csv");
          return DM__INVALID;
        }
      }
      else if (0 == strcmp(pcA, "--ids"))
      {
        if (DM_OK != bf_cli_append_i64_csv(&stJ, "ids", pcVal))
        {
          bf_cli_rpc_req_fini(pstReq);
          bf_cli_str_copy(pcErrMsg, uErrCap, "invalid --ids csv");
          return DM__INVALID;
        }
      }
      else if (0 == strcmp(pcA, "--dirs"))
      {
        bf_cli_append_str_csv(&stJ, "dirs", pcVal);
      }
      else if (0 == strcmp(pcA, "--devices"))
      {
        if (DM_OK != bf_cli_append_managed_csv(&stJ, pcVal))
        {
          bf_cli_rpc_req_fini(pstReq);
          bf_cli_str_copy(pcErrMsg, uErrCap, "invalid --devices format (expected dev:mask,...)");
          return DM__INVALID;
        }
      }
      else if ((0 == strcmp(pcA, "--spec-file")) || (0 == strcmp(pcA, "--file")))
      {
        int iSpecRc = bf_cli_browser_append_spec_file(pcA, pcVal, pstReq, &stJ, pcErrMsg, uErrCap);
        if (DM_OK != iSpecRc)
        {
          bf_cli_rpc_req_fini(pstReq);
          return iSpecRc;
        }
      }
      else if ((0 == strcmp(pcA, "--device")) || (0 == strcmp(pcA, "--target")) ||
               (0 == strcmp(pcA, "--node")) || (0 == strcmp(pcA, "--exec-device")))
      {
        const char *pcJKey = "device_id";
        if ((BF_RPC_BOT_EXEC_DEVICE_SWITCH == pstReq->u32LinkID) ||
            (BF_RPC_DEV_PRIMARY_PROMOTE == pstReq->u32LinkID) ||
            (BF_RPC_DEV_PRIMARY_HANDOVER == pstReq->u32LinkID))
        {
          pcJKey = "target_device_id";
        }
        else if (0 == strcmp(pcA, "--exec-device"))
        {
          pcJKey = "exec_device_id";
        }
        bf_cli_jb_kv_str(&stJ, pcJKey, pcVal);
      }
      else if ((0 == strcmp(pcA, "--name")) || (0 == strcmp(pcA, "--work-dir")) ||
               (0 == strcmp(pcA, "--dir")) || (0 == strcmp(pcA, "--stage")) ||
               (0 == strcmp(pcA, "--stages-json")) || (0 == strcmp(pcA, "--vendor")) ||
               (0 == strcmp(pcA, "--model")) || (0 == strcmp(pcA, "--effort")) ||
               (0 == strcmp(pcA, "--perm-mode")) || (0 == strcmp(pcA, "--service-tier")) ||
               (0 == strcmp(pcA, "--proj-uid")) || (0 == strcmp(pcA, "--dst")) ||
               (0 == strcmp(pcA, "--source-tag")) || (0 == strcmp(pcA, "--mode")) ||
               (0 == strcmp(pcA, "--scope")) || (0 == strcmp(pcA, "--kind")) ||
               (0 == strcmp(pcA, "--title")) || (0 == strcmp(pcA, "--text")) ||
               (0 == strcmp(pcA, "--client-msg-id")) || (0 == strcmp(pcA, "--query")) ||
               (0 == strcmp(pcA, "--cmd")) || (0 == strcmp(pcA, "--status")) ||
               (0 == strcmp(pcA, "--note")) || (0 == strcmp(pcA, "--reason")) ||
               (0 == strcmp(pcA, "--options-json")) || (0 == strcmp(pcA, "--opt")) ||
               (0 == strcmp(pcA, "--expr")) || (0 == strcmp(pcA, "--prompt")) ||
               (0 == strcmp(pcA, "--preferred")) || (0 == strcmp(pcA, "--account")) ||
               (0 == strcmp(pcA, "--base-url")) || (0 == strcmp(pcA, "--url")) ||
               (0 == strcmp(pcA, "--user")) || (0 == strcmp(pcA, "--action")) ||
               (0 == strcmp(pcA, "--program")) || (0 == strcmp(pcA, "--pattern")) ||
               (0 == strcmp(pcA, "--source")) || (0 == strcmp(pcA, "--mod")) ||
               (0 == strcmp(pcA, "--level")) || (0 == strcmp(pcA, "--grep")) ||
               (0 == strcmp(pcA, "--rel-path")) || (0 == strcmp(pcA, "--file-path")) ||
               (0 == strcmp(pcA, "--body")) || (0 == strcmp(pcA, "--lock-kind")) ||
               (0 == strcmp(pcA, "--origin")) || (0 == strcmp(pcA, "--ref-id")) ||
               (0 == strcmp(pcA, "--ticket-id")) || (0 == strcmp(pcA, "--native-sess-id")))
      {
        const char *pcJKey = pcA + 2;
        if ((0 == strcmp(pcA, "--work-dir")) || (0 == strcmp(pcA, "--dir")))
          pcJKey = (BF_RPC_DEV_WORKSPACE_SET == pstReq->u32LinkID) ? "local_work_dir" : "work_dir";
        else if (0 == strcmp(pcA, "--stages-json"))
          pcJKey = "stages_json";
        else if (0 == strcmp(pcA, "--perm-mode"))
          pcJKey = "perm_mode";
        else if (0 == strcmp(pcA, "--service-tier"))
          pcJKey = "service_tier";
        else if (0 == strcmp(pcA, "--proj-uid"))
          pcJKey = "proj_uid";
        else if (0 == strcmp(pcA, "--dst"))
          pcJKey = "dst_path";
        else if (0 == strcmp(pcA, "--source-tag"))
          pcJKey = "source_tag";
        else if (0 == strcmp(pcA, "--mode"))
          pcJKey = (BF_RPC_DEV_CLUSTER_POLICY_SET == pstReq->u32LinkID) ? "policy_mode" : "mode";
        else if (0 == strcmp(pcA, "--scope"))
          pcJKey = (BF_RPC_ACCT_BUDGET_SET == pstReq->u32LinkID) ? "scope_type" : "scope";
        else if (0 == strcmp(pcA, "--client-msg-id"))
          pcJKey = "client_msg_id";
        else if (0 == strcmp(pcA, "--options-json"))
          pcJKey = "options_json";
        else if (0 == strcmp(pcA, "--preferred"))
          pcJKey = "preferred_primary_id";
        else if (0 == strcmp(pcA, "--account"))
          pcJKey = "account_name";
        else if (0 == strcmp(pcA, "--base-url"))
          pcJKey = "base_url";
        else if (0 == strcmp(pcA, "--user"))
          pcJKey = "username";
        else if (0 == strcmp(pcA, "--rel-path"))
          pcJKey = "rel_path";
        else if (0 == strcmp(pcA, "--file-path"))
          pcJKey = "file_path";
        else if (0 == strcmp(pcA, "--lock-kind"))
          pcJKey = "lock_kind";
        else if (0 == strcmp(pcA, "--origin"))
          pcJKey = ((BF_RPC_TOOL_BROWSER_TAKEOVER_RESOLVE == pstReq->u32LinkID) ||
                    (BF_RPC_TOOL_BROWSER_LOCK == pstReq->u32LinkID))
                       ? "origin"
                       : "expected_origin";
        else if (0 == strcmp(pcA, "--ref-id"))
          pcJKey = "ref_id";
        else if (0 == strcmp(pcA, "--ticket-id"))
          pcJKey = "ticket_id";
        else if (0 == strcmp(pcA, "--native-sess-id"))
          pcJKey = "native_sess_id";
        bf_cli_jb_kv_str(&stJ, pcJKey, pcVal);
      }
      else
      {
        bool_t bBrHandled = DM_FALSE;
        int iBrRc =
            bf_cli_browser_try_opt(pcA, pcVal, pstOpt, &stJ, pcErrMsg, uErrCap, &bBrHandled);
        if (DM_OK != iBrRc)
        {
          bf_cli_rpc_req_fini(pstReq);
          return iBrRc;
        }
        if (DM_FALSE == bBrHandled)
        {
          bf_cli_rpc_req_fini(pstReq);
          bf_cli_str_copy(pcErrMsg, uErrCap, "unknown option");
          return DM__INVALID;
        }
      }
    }
    else
    {
      bf_cli_rpc_req_fini(pstReq);
      bf_cli_str_copy(pcErrMsg, uErrCap, "incomplete or unknown option");
      return DM__INVALID;
    }
    iIdx++;
  }

  bf_cli_handoff_finalize(pstReq, &stJ, bHandoffDeferSet);
  bf_cli_judge_finalize(pstReq, &stJ);
  bf_cli_vault_ext_finalize(pstReq, &stVaultRun, &stJ);
  bf_cli_jb_put_n(&stJ, "}", 1u);
  bf_cli_zero_mem(acSecret, sizeof(acSecret));
  if (DM_TRUE == stJ.bOverflow)
  {
    bf_cli_rpc_req_fini(pstReq);
    bf_cli_str_copy(pcErrMsg, uErrCap, "request json exceeds buffer limit");
    return DM__OVERFLOW;
  }
  pstReq->pcReqJson = (NULL != pstReq->stReqBuf.pcBuf) ? pstReq->stReqBuf.pcBuf : "{}";
  pstReq->uReqLen = stJ.uLen;
  return DM_OK;
}

/* 完整 CLI 执行入口（返回 0..9 语义退出码） */
static inline int bf_cli_exec(dm_in int argc, dm_in char *const *argv,
                              dm_in const bf_cli_io_st *pstIo)
{
  static bf_cli_rpc_req_st s_stReq;
  static char s_acResp[BF_CLI_RESP_CAP];
  bf_cli_dynbuf_st stRespBuf;
  bf_cli_global_opt_st stOpt;
  char acErr[256];
  int iRc = DM_OK;
  size_t uRespLen = 0u;
  const char *pcRespOut = s_acResp;
  FILE *pfIn = (NULL != pstIo && NULL != pstIo->pfIn) ? pstIo->pfIn : stdin;
  FILE *pfOut = (NULL != pstIo && NULL != pstIo->pfOut) ? pstIo->pfOut : stdout;
  FILE *pfErr = (NULL != pstIo && NULL != pstIo->pfErr) ? pstIo->pfErr : stderr;

  memset(&stOpt, 0, sizeof(stOpt));
  memset(&s_stReq, 0, sizeof(s_stReq));
  memset(&stRespBuf, 0, sizeof(stRespBuf));
  memset(acErr, 0, sizeof(acErr));

  iRc = bf_cli_parse_args(argc, argv, pfIn, &stOpt, &s_stReq, acErr, sizeof(acErr));
  if (DM_OK != iRc)
  {
    bf_cli_print_err(pfOut, pfErr, stOpt.bJson, s_stReq.acCmdName, s_stReq.acRpcName,
                     s_stReq.u32LinkID, iRc, acErr);
    bf_cli_rpc_req_fini(&s_stReq);
    return bf_cli_exit_code(iRc);
  }

  if (DM_TRUE == stOpt.bVersion)
  {
    bf_cli_rpc_req_fini(&s_stReq);
    bf_cli_print_version(pfOut, stOpt.bJson);
    return BF_CLI_EXIT_OK;
  }
  if ((DM_TRUE == stOpt.bHelp) || (0u == s_stReq.u32LinkID))
  {
    bf_cli_rpc_req_fini(&s_stReq);
    bf_cli_print_help(pfOut, stOpt.bJson);
    return BF_CLI_EXIT_OK;
  }

  if (DM_TRUE == stOpt.bVerbose)
  {
    (void)fprintf(pfErr, "[botflow-cli] cmd='%s' rpc='%s' link_id=%u flags=0x%02x bytes=%u\n",
                  s_stReq.acCmdName, s_stReq.acRpcName, (unsigned)s_stReq.u32LinkID,
                  (unsigned)s_stReq.u8FrameFlags, (unsigned)s_stReq.uReqLen);
  }

  /* 构造并自检 16B DM 线协议帧头（敏感命令必带 DM_FRAME_F_SENSITIVE 0x04） */
  {
    dm_frame_head_st stHead;
    uint8 au8Wire[DM_FRAME_HEAD];
    memset(&stHead, 0, sizeof(stHead));
    stHead.u16Magic = DM_FRAME_MAGIC;
    stHead.u8Ver = DM_FRAME_VER;
    stHead.u8Hlen = DM_FRAME_HLEN_MIN;
    stHead.u8Type = DM_FRAME_T_REQ;
    stHead.u8Flag = s_stReq.u8FrameFlags;
    stHead.u.stReq.u16OpID = (uint16)s_stReq.u32LinkID;
    stHead.u.stReq.u16SubOp = (uint16)DM_ROLE_CLI;
    stHead.u.stReq.u32ReqID = 1u;
    stHead.u32Len = (uint32)s_stReq.uReqLen;
    if (0 != dm_frame_put(au8Wire, &stHead))
    {
      bf_cli_rpc_req_fini(&s_stReq);
      bf_cli_print_err(pfOut, pfErr, stOpt.bJson, s_stReq.acCmdName, s_stReq.acRpcName,
                       s_stReq.u32LinkID, DM__LINK_ERR_WIRE, "failed to encode dm frame");
      return bf_cli_exit_code(DM__LINK_ERR_WIRE);
    }
  }

  if ((NULL != pstIo) && (NULL != pstIo->pfTransportDyn))
  {
    bf_cli_dynbuf_init(&stRespBuf, 2u, BF_CLI_RESP_MAX, s_stReq.bIsSensitive);
    iRc = pstIo->pfTransportDyn(&stOpt, &s_stReq, &stRespBuf, pstIo->pvTransportUser);
    pcRespOut = (NULL != stRespBuf.pcBuf) ? stRespBuf.pcBuf : "";
  }
  else if ((NULL != pstIo) && (NULL != pstIo->pfTransport))
  {
    memset(s_acResp, 0, sizeof(s_acResp));
    iRc = pstIo->pfTransport(&stOpt, &s_stReq, s_acResp, sizeof(s_acResp), &uRespLen,
                             pstIo->pvTransportUser);
  }
  else
  {
    iRc = DM__TIMEOUT;
    bf_cli_str_copy(acErr, sizeof(acErr), "botflow-core unreachable (offline or no transport)");
  }

  if ((DM__OVERFLOW == iRc) && ('\0' == acErr[0]))
  {
    bf_cli_str_copy(acErr, sizeof(acErr), "response exceeds buffer limit; refusing to truncate");
  }
  /* 无论是否敏感命令，退出前一律擦零请求载荷并释放动态缓冲 */
  bf_cli_rpc_req_fini(&s_stReq);

  if (DM_OK != iRc)
  {
    bf_cli_dynbuf_fini(&stRespBuf, s_stReq.bIsSensitive);
    bf_cli_print_err(pfOut, pfErr, stOpt.bJson, s_stReq.acCmdName, s_stReq.acRpcName,
                     s_stReq.u32LinkID, iRc, ('\0' != acErr[0]) ? acErr : "rpc failed");
    return bf_cli_exit_code(iRc);
  }

  bf_cli_print_ok(pfOut, stOpt.bJson, &s_stReq, pcRespOut);
  bf_cli_dynbuf_fini(&stRespBuf, s_stReq.bIsSensitive);
  return BF_CLI_EXIT_OK;
}

#endif /* BF_CLI_CMDS_INC_H */
