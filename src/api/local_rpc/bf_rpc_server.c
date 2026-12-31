/**
 ******************************************************************************
 * @file    bf_rpc_server.c
 * @brief   L4 Local RPC 总线核心：166 项 RPC 契约表、角色/敏感帧集中守卫、
 *          DM IPC/TCP/HTTP/WS 帧适配、同步/异步调度与零裸分配 JSON 构造器。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.local_rpc"

#include "bf_rpc_priv.h"
#include "common/bf_dfx_log.h"
#include "svc/blob/bf_svc_blob.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

bf__rpc_ctx_st g_stLocalRpc;
static bf_dfx_rl_bucket_st s_stRpcRoleDenyRl;

static const char *bf__rpc_role_label(dm_in uint32 u32Role)
{
  switch (u32Role)
  {
  case DM_ROLE_UI:
    return "ui";
  case DM_ROLE_SHELL:
    return "shell";
  case DM_ROLE_CLI:
    return "cli";
  case DM_ROLE_DIAG:
    return "diag";
  case DM_ROLE_PEER:
    return "peer";
  case DM_ROLE_MOBILE:
    return "mobile";
  default:
    return "unknown";
  }
}

#define R_UI DM_ROLE_UI
#define R_SH DM_ROLE_SHELL
#define R_CL DM_ROLE_CLI
#define R_DG DM_ROLE_DIAG
#define R_PR DM_ROLE_PEER
#define R_MB DM_ROLE_MOBILE
#define R_ALL (R_UI | R_SH | R_CL | R_DG | R_PR | R_MB)

#define F_NONE 0u
#define F_MUT DM_IFACE_MUTATE
#define F_ADV DM_IFACE_ADVANCED
#define F_DIAG DM_IFACE_DIAG
#define F_STLS DM_IFACE_STATELESS
#define F_SENS DM_IFACE_SENSITIVE

/* 182 项 RPC 契约元数据表（100% 对齐 schema/rpc_api.json） */
static const bf_rpc_meta_st g_astRpcMeta[] = {
    /* 0: dm */
    {BF_RPC_DM_HELLO, "dm.hello", BF_MOD_ID_DM, R_ALL, F_SENS, DM_FALSE, 16384u},
    {BF_RPC_DM_PING, "dm.ping", BF_MOD_ID_DM, R_ALL, F_STLS, DM_FALSE, 4096u},
    {BF_RPC_DM_STAT, "dm.stat", BF_MOD_ID_DM, R_UI | R_SH | R_CL | R_DG, F_DIAG, DM_FALSE, 4096u},
    {BF_RPC_DM_IFACE_LIST, "dm.iface.list", BF_MOD_ID_DM, R_UI | R_SH | R_CL | R_DG, F_DIAG,
     DM_FALSE, 4096u},
    {BF_RPC_DM_LOG_RECENT, "dm.log.recent", BF_MOD_ID_DM, R_UI | R_CL | R_DG, F_DIAG, DM_FALSE,
     4096u},
    {BF_RPC_DM_LOG_LEVEL, "dm.log.level", BF_MOD_ID_DM, R_UI | R_CL | R_DG, F_MUT | F_DIAG,
     DM_FALSE, 4096u},
    {BF_RPC_DM_SHUTDOWN, "dm.shutdown", BF_MOD_ID_DM, R_SH | R_CL | R_DG, F_MUT, DM_FALSE, 4096u},
    /* 17: svc_proc */
    {BF_RPC_PROC_LIST, "proc.list", BF_MOD_ID_SVC_PROC, R_UI | R_CL | R_DG, F_DIAG, DM_FALSE,
     4096u},
    {BF_RPC_PROC_STOP, "proc.stop", BF_MOD_ID_SVC_PROC, R_CL | R_DG, F_MUT, DM_FALSE, 4096u},
    {BF_RPC_PROC_REAP, "proc.reap", BF_MOD_ID_SVC_PROC, R_CL | R_DG, F_MUT, DM_FALSE, 4096u},
    {BF_RPC_PROC_FIND, "proc.find", BF_MOD_ID_SVC_PROC, R_CL | R_DG, F_DIAG, DM_FALSE, 4096u},
    /* 18: svc_gate */
    {BF_RPC_SEC_TODO_LIST, "sec.todo.list", BF_MOD_ID_SVC_GATE, R_UI | R_SH | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_SEC_TODO_ANSWER, "sec.todo.answer", BF_MOD_ID_SVC_GATE, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_TRUE, 16384u},
    {BF_RPC_SEC_VAULT_LIST, "sec.vault.list", BF_MOD_ID_SVC_GATE, R_UI | R_CL | R_DG | R_MB, F_NONE,
     DM_FALSE, 4096u},
    {BF_RPC_SEC_VAULT_SUBMIT, "sec.vault.submit", BF_MOD_ID_SVC_GATE, R_UI | R_CL | R_MB,
     F_MUT | F_SENS, DM_FALSE, 16384u},
    {BF_RPC_SEC_VAULT_UPSERT, "sec.vault.upsert", BF_MOD_ID_SVC_GATE, R_UI | R_CL | R_MB,
     F_MUT | F_SENS, DM_FALSE, 65536u},
    {BF_RPC_SEC_VAULT_DELETE, "sec.vault.delete", BF_MOD_ID_SVC_GATE, R_UI | R_CL | R_MB, F_MUT,
     DM_FALSE, 4096u},
    {BF_RPC_SEC_DELEGATE_SET, "sec.delegate.set", BF_MOD_ID_SVC_GATE, R_UI | R_CL, F_MUT, DM_TRUE,
     4096u},
    {BF_RPC_SEC_GRANT_LIST, "sec.grant.list", BF_MOD_ID_SVC_GATE, R_UI | R_CL | R_DG | R_MB, F_NONE,
     DM_FALSE, 4096u},
    {BF_RPC_SEC_GRANT_REVOKE, "sec.grant.revoke", BF_MOD_ID_SVC_GATE, R_UI | R_CL | R_MB, F_MUT,
     DM_TRUE, 4096u},
    {BF_RPC_SEC_VAULT_REQUEST_TICKET, "sec.vault.request_ticket", BF_MOD_ID_SVC_GATE, R_CL | R_PR,
     F_MUT, DM_FALSE, 8192u},
    {BF_RPC_SEC_INTERACTION_REQUEST, "sec.interaction.request", BF_MOD_ID_SVC_GATE,
     R_UI | R_SH | R_CL | R_PR | R_MB, F_MUT, DM_FALSE, 16384u},
    {BF_RPC_SEC_VAULT_GRANT_LIST, "sec.vault.grant.list", BF_MOD_ID_SVC_GATE,
     R_UI | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_SEC_VAULT_GRANT_SET, "sec.vault.grant.set", BF_MOD_ID_SVC_GATE, R_UI | R_CL | R_MB,
     F_MUT, DM_TRUE, 4096u},
    {BF_RPC_SEC_VAULT_GRANT_REVOKE, "sec.vault.grant.revoke", BF_MOD_ID_SVC_GATE,
     R_UI | R_CL | R_MB, F_MUT, DM_TRUE, 4096u},
    {BF_RPC_SEC_VAULT_RUN, "sec.vault.run", BF_MOD_ID_SVC_GATE, R_UI | R_CL | R_PR, F_MUT, DM_FALSE,
     65536u},
    {BF_RPC_SEC_VAULT_UNLOCK, "sec.vault.unlock", BF_MOD_ID_SVC_GATE, R_UI | R_SH | R_CL,
     F_MUT | F_SENS, DM_FALSE, 4096u},
    /* 19: svc_catalog */
    {BF_RPC_ACCT_PROVIDER_LIST, "acct.provider.list", BF_MOD_ID_SVC_CATALOG,
     R_UI | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_ACCT_PROVIDER_UPSERT, "acct.provider.upsert", BF_MOD_ID_SVC_CATALOG, R_UI | R_CL,
     F_MUT | F_SENS, DM_TRUE, 16384u},
    {BF_RPC_ACCT_PROVIDER_DELETE, "acct.provider.delete", BF_MOD_ID_SVC_CATALOG, R_UI | R_CL, F_MUT,
     DM_TRUE, 4096u},
    {BF_RPC_ACCT_PROVIDER_ACTIVATE, "acct.provider.activate", BF_MOD_ID_SVC_CATALOG, R_UI | R_CL,
     F_MUT, DM_TRUE, 4096u},
    {BF_RPC_ACCT_QUOTA_GET, "acct.quota.get", BF_MOD_ID_SVC_CATALOG,
     R_UI | R_CL | R_DG | R_PR | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_ACCT_ENV_CHECK, "acct.env.check", BF_MOD_ID_SVC_CATALOG, R_UI | R_CL | R_DG, F_DIAG,
     DM_FALSE, 4096u},
    {BF_RPC_ACCT_ASSET_LIST, "acct.asset.list", BF_MOD_ID_SVC_CATALOG, R_UI | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_ACCT_ASSET_UPSERT, "acct.asset.upsert", BF_MOD_ID_SVC_CATALOG, R_UI | R_CL | R_MB,
     F_MUT, DM_TRUE, 65536u},
    {BF_RPC_ACCT_ASSET_ASSIGN, "acct.asset.assign", BF_MOD_ID_SVC_CATALOG, R_UI | R_CL | R_MB,
     F_MUT, DM_TRUE, 4096u},
    {BF_RPC_ACCT_ASSET_UNASSIGN, "acct.asset.unassign", BF_MOD_ID_SVC_CATALOG, R_UI | R_CL | R_MB,
     F_MUT, DM_TRUE, 4096u},
    {BF_RPC_ACCT_USAGE_QUERY, "acct.usage.query", BF_MOD_ID_SVC_CATALOG, R_UI | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_ACCT_BUDGET_GET, "acct.budget.get", BF_MOD_ID_SVC_CATALOG, R_UI | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_ACCT_BUDGET_SET, "acct.budget.set", BF_MOD_ID_SVC_CATALOG, R_UI | R_CL | R_MB, F_MUT,
     DM_TRUE, 4096u},
    {BF_RPC_ACCT_PROXY_GET, "acct.proxy.get", BF_MOD_ID_SVC_CATALOG, R_UI | R_CL | R_DG, F_NONE,
     DM_FALSE, 4096u},
    {BF_RPC_ACCT_PROXY_SET, "acct.proxy.set", BF_MOD_ID_SVC_CATALOG, R_UI | R_CL, F_MUT | F_SENS,
     DM_FALSE, 8192u},
    {BF_RPC_ACCT_QUOTA_PROBE, "acct.quota.probe", BF_MOD_ID_SVC_CATALOG,
     R_UI | R_CL | R_DG | R_PR | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_ACCT_ASSET_DELETE, "acct.asset.delete", BF_MOD_ID_SVC_CATALOG, R_UI | R_CL | R_MB,
     F_MUT, DM_TRUE, 4096u},
    /* 20: api_mcp */
    {BF_RPC_MCP_TOOLS_LIST, "mcp.tools.list", BF_MOD_ID_API_MCP, R_UI | R_CL | R_DG | R_MB, F_NONE,
     DM_FALSE, 4096u},
    /* 21: api_agent */
    {BF_RPC_AGENT_VENDOR_LIST, "agent.vendor.list", BF_MOD_ID_API_AGENT, R_UI | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_AGENT_POOL_LIST, "agent.pool.list", BF_MOD_ID_API_AGENT, R_UI | R_CL | R_DG, F_DIAG,
     DM_FALSE, 4096u},
    {BF_RPC_AGENT_POOL_CONFIG, "agent.pool.config", BF_MOD_ID_API_AGENT, R_UI | R_CL, F_MUT,
     DM_FALSE, 4096u},
    {BF_RPC_AGENT_TURN_CANCEL, "agent.turn.cancel", BF_MOD_ID_API_AGENT,
     R_UI | R_SH | R_CL | R_PR | R_MB, F_MUT, DM_FALSE, 4096u},
    {BF_RPC_AGENT_ACP_TRACE, "agent.acp.trace", BF_MOD_ID_API_AGENT, R_CL | R_DG, F_DIAG, DM_FALSE,
     4096u},
    {BF_RPC_AGENT_RULES_GET, "agent.rules.get", BF_MOD_ID_API_AGENT, R_UI | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_AGENT_RULES_SET, "agent.rules.set", BF_MOD_ID_API_AGENT, R_UI | R_CL, F_MUT, DM_TRUE,
     409600u},
    {BF_RPC_AGENT_SEMANTIC_JUDGE, "agent.semantic.judge", BF_MOD_ID_API_AGENT, R_UI | R_CL | R_DG,
     F_NONE, DM_FALSE, 131072u},
    /* 22: biz_tool */
    {BF_RPC_TOOL_TERM_OPEN, "tool.term.open", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL | R_MB, F_MUT,
     DM_FALSE, 8192u},
    {BF_RPC_TOOL_TERM_WRITE, "tool.term.write", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL | R_MB, F_MUT,
     DM_FALSE, 65536u},
    {BF_RPC_TOOL_TERM_RESIZE, "tool.term.resize", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL | R_MB, F_MUT,
     DM_FALSE, 4096u},
    {BF_RPC_TOOL_TERM_CLOSE, "tool.term.close", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL | R_MB, F_MUT,
     DM_FALSE, 4096u},
    {BF_RPC_TOOL_TERM_HISTORY, "tool.term.history", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_TOOL_BROWSER_ACL_SET, "tool.browser.acl.set", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL, F_MUT,
     DM_TRUE, 4096u},
    {BF_RPC_TOOL_BROWSER_ACL_LIST, "tool.browser.acl.list", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_TOOL_BROWSER_ACL_DELETE, "tool.browser.acl.delete", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL,
     F_MUT, DM_TRUE, 4096u},
    {BF_RPC_TOOL_BROWSER_CDP, "tool.browser.cdp", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_SH | R_CL | R_PR | R_MB, F_MUT, DM_FALSE, 524288u},
    {BF_RPC_TOOL_BROWSER_EXTRACT, "tool.browser.extract", BF_MOD_ID_BIZ_TOOL, R_CL, F_NONE,
     DM_FALSE, 4096u},
    {BF_RPC_TOOL_BROWSER_AUTOFILL, "tool.browser.autofill", BF_MOD_ID_BIZ_TOOL, R_UI | R_SH | R_CL,
     F_MUT | F_SENS, DM_FALSE, 8192u},
    {BF_RPC_TOOL_BROWSER_LOCK, "tool.browser.lock", BF_MOD_ID_BIZ_TOOL, R_UI | R_SH | R_CL, F_MUT,
     DM_FALSE, 4096u},
    {BF_RPC_TOOL_TAKEOVER_REQUEST, "tool.takeover.request", BF_MOD_ID_BIZ_TOOL, R_CL, F_MUT,
     DM_FALSE, 8192u},
    {BF_RPC_TOOL_BROWSER_ACT, "tool.browser.act", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_SH | R_CL | R_PR | R_MB, F_MUT, DM_FALSE, 524288u},
    {BF_RPC_TOOL_BROWSER_TAKEOVER_RESOLVE, "tool.browser.takeover.resolve", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_SH | R_CL | R_MB, F_MUT, DM_FALSE, 8192u},
    {BF_RPC_TOOL_CU_ACTION, "tool.cu.action", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL | R_MB, F_MUT,
     DM_FALSE, 16384u},
    {BF_RPC_TOOL_CU_LEASE_RELEASE, "tool.cu.lease.release", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL, F_MUT,
     DM_FALSE, 4096u},
    {BF_RPC_TOOL_CU_LEASE_STATUS, "tool.cu.lease.status", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_TOOL_CU_AUDIT_LIST, "tool.cu.audit.list", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_TOOL_GIT_STATUS, "tool.git.status", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_TOOL_GIT_DIFF, "tool.git.diff", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL | R_DG | R_MB, F_NONE,
     DM_FALSE, 4096u},
    {BF_RPC_TOOL_GIT_LOG, "tool.git.log", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL | R_DG, F_NONE, DM_FALSE,
     4096u},
    {BF_RPC_TOOL_GIT_STAGE_HUNK, "tool.git.stage_hunk", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL | R_MB,
     F_MUT, DM_FALSE, 262144u},
    {BF_RPC_TOOL_GIT_REVIEW_ADD, "tool.git.review.add", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL | R_MB,
     F_MUT, DM_FALSE, 8192u},
    {BF_RPC_TOOL_GIT_REVIEW_LIST, "tool.git.review.list", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_TOOL_GIT_REVIEW_RESOLVE, "tool.git.review.resolve", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_CL | R_MB, F_MUT, DM_FALSE, 8192u},
    {BF_RPC_TOOL_FILE_PREVIEW_TOKEN, "tool.file.preview_token", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_CL | R_PR | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_TOOL_FILE_ATTACH_ADD, "tool.file.attach.add", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL | R_MB,
     F_MUT, DM_FALSE, 8192u},
    {BF_RPC_TOOL_FILE_ATTACH_LIST, "tool.file.attach.list", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_TOOL_ATTACHMENT_SAVE, "tool.attachment.save", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_CL | R_PR | R_MB, F_MUT, DM_FALSE, 25165824u},
    {BF_RPC_TOOL_ATTACHMENT_POLICY_SET, "tool.attachment.policy_set", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_CL, F_MUT, DM_FALSE, 4096u},
    {BF_RPC_TOOL_ATTACHMENT_POLICY_GET, "tool.attachment.policy_get", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_TOOL_ATTACHMENT_CLEANUP, "tool.attachment.cleanup", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL,
     F_MUT, DM_FALSE, 16384u},
    {BF_RPC_TOOL_DIAG_HARNESS, "tool.diag.harness", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL | R_DG | R_MB,
     F_DIAG, DM_FALSE, 4096u},
    {BF_RPC_TOOL_DIAG_SNAPSHOT, "tool.diag.snapshot", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL | R_DG,
     F_DIAG, DM_FALSE, 4096u},
    {BF_RPC_TOOL_CUA_STATUS, "tool.cua.status", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_SH | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_TOOL_CUA_UPGRADE, "tool.cua.upgrade", BF_MOD_ID_BIZ_TOOL, R_UI | R_CL, F_MUT, DM_FALSE,
     8192u},
    {BF_RPC_VOICE_ASR_CONFIG_GET, "voice.asr.config.get", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_SH | R_CL | R_PR | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_VOICE_ASR_CONFIG_SET, "voice.asr.config.set", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_SH | R_CL | R_PR | R_MB, F_MUT | F_SENS, DM_FALSE, 16384u},
    {BF_RPC_VOICE_ASR_TEST, "voice.asr.test", BF_MOD_ID_BIZ_TOOL, R_UI | R_SH | R_CL | R_PR | R_MB,
     F_NONE, DM_FALSE, 8192u},
    {BF_RPC_VOICE_ASR_TRANSCRIBE, "voice.asr.transcribe", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_SH | R_CL | R_PR | R_MB, F_NONE, DM_FALSE, 8388608u},
    {BF_RPC_VOICE_SESSION_START, "voice.session.start", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_SH | R_CL | R_MB, F_MUT, DM_FALSE, 4096u},
    {BF_RPC_VOICE_SESSION_STOP, "voice.session.stop", BF_MOD_ID_BIZ_TOOL, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_FALSE, 2048u},
    {BF_RPC_VOICE_SESSION_CANCEL, "voice.session.cancel", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_SH | R_CL | R_MB, F_MUT, DM_FALSE, 2048u},
    {BF_RPC_VOICE_DEVICES_LIST, "voice.devices.list", BF_MOD_ID_BIZ_TOOL, R_UI | R_SH | R_CL,
     F_NONE, DM_FALSE, 2048u},
    {BF_RPC_VOICE_SESSION_PCM, "voice.session.pcm", BF_MOD_ID_BIZ_TOOL, R_MB | R_UI | R_CL, F_MUT,
     DM_FALSE, 65536u},
    {BF_RPC_TOOL_PLUGIN_LIST, "tool.plugin.list", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_SH | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_TOOL_PLUGIN_ENABLE, "tool.plugin.enable", BF_MOD_ID_BIZ_TOOL, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_FALSE, 4096u},
    {BF_RPC_TOOL_PLUGIN_LAUNCH, "tool.plugin.launch", BF_MOD_ID_BIZ_TOOL, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_FALSE, 4096u},
    {BF_RPC_TOOL_HOST_ASSETS_SCAN, "tool.host.assets.scan", BF_MOD_ID_BIZ_TOOL,
     R_UI | R_SH | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    /* 23: biz_chat & biz_workspace */
    {BF_RPC_CHAT_PROJ_LIST, "chat.proj.list", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_CHAT_PROJ_CREATE, "chat.proj.create", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_TRUE, 16384u},
    {BF_RPC_CHAT_PROJ_UPDATE, "chat.proj.update", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_TRUE, 32768u},
    {BF_RPC_CHAT_PROJ_ARCHIVE, "chat.proj.archive", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_TRUE, 4096u},
    {BF_RPC_CHAT_PROJ_DELETE, "chat.proj.delete", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_TRUE, 4096u},
    {BF_RPC_CHAT_PROJ_COPY_TEAM, "chat.proj.copy_team", BF_MOD_ID_BIZ_CHAT,
     R_UI | R_SH | R_CL | R_MB, F_MUT, DM_TRUE, 8192u},
    {BF_RPC_CHAT_PROJ_DEEP_COPY, "chat.proj.deep_copy", BF_MOD_ID_BIZ_CHAT,
     R_UI | R_SH | R_CL | R_MB, F_MUT, DM_TRUE, 8192u},
    {BF_RPC_CHAT_ROLE_LIST, "chat.role.list", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_CHAT_ROLE_UPSERT, "chat.role.upsert", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_TRUE, 32768u},
    {BF_RPC_CHAT_BOT_LIST, "chat.bot.list", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_CHAT_BOT_CREATE, "chat.bot.create", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_TRUE, 16384u},
    {BF_RPC_CHAT_BOT_UPDATE, "chat.bot.update", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_TRUE, 16384u},
    {BF_RPC_CHAT_BOT_DELETE, "chat.bot.delete", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_TRUE, 4096u},
    {BF_RPC_CHAT_BOT_BIND_DEVICE, "chat.bot.bind_device", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL,
     F_MUT, DM_TRUE, 8192u},
    {BF_RPC_CHAT_GROUP_LIST, "chat.group.list", BF_MOD_ID_BIZ_CHAT,
     R_UI | R_SH | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_CHAT_GROUP_UPSERT, "chat.group.upsert", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_TRUE, 4096u},
    {BF_RPC_CHAT_GROUP_DELETE, "chat.group.delete", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_TRUE, 4096u},
    {BF_RPC_CHAT_CONV_LIST, "chat.conv.list", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_CHAT_CONV_CREATE, "chat.conv.create", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_TRUE, 8192u},
    {BF_RPC_CHAT_CONV_UPDATE, "chat.conv.update", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_TRUE, 8192u},
    {BF_RPC_CHAT_CONV_DISSOLVE, "chat.conv.dissolve", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_TRUE, 4096u},
    {BF_RPC_CHAT_MSG_SEND, "chat.msg.send", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_PR | R_MB,
     F_MUT, DM_TRUE, 1048576u},
    {BF_RPC_CHAT_MSG_HISTORY, "chat.msg.history", BF_MOD_ID_BIZ_CHAT,
     R_UI | R_SH | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_CHAT_MSG_SEARCH, "chat.msg.search", BF_MOD_ID_BIZ_CHAT,
     R_UI | R_SH | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_CHAT_MSG_CONTINUE, "chat.msg.continue", BF_MOD_ID_BIZ_CHAT,
     R_UI | R_SH | R_CL | R_PR | R_MB, F_MUT, DM_TRUE, 4096u},
    {BF_RPC_CHAT_SNAPSHOT, "chat.snapshot", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_CHAT_MEM_GET, "chat.mem.get", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_CHAT_MEM_SET, "chat.mem.set", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_MB, F_MUT,
     DM_TRUE, 32768u},
    {BF_RPC_CHAT_SESSION_LIST, "chat.session.list", BF_MOD_ID_BIZ_CHAT, R_UI | R_CL | R_DG, F_NONE,
     DM_FALSE, 4096u},
    {BF_RPC_CHAT_SESSION_REBIND, "chat.session.rebind", BF_MOD_ID_BIZ_CHAT, R_CL, F_MUT | F_ADV,
     DM_TRUE, 4096u},
    {BF_RPC_CHAT_SESSION_NEW, "chat.session.new", BF_MOD_ID_BIZ_CHAT, R_UI | R_CL, F_MUT | F_ADV,
     DM_TRUE, 4096u},
    {BF_RPC_CHAT_IMPORT, "chat.import", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL, F_MUT, DM_TRUE,
     16777216u},
    {BF_RPC_CHAT_MSG_WITHDRAW, "chat.msg.withdraw", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_TRUE, 4096u},
    {BF_RPC_CHAT_SLASH_LIST, "chat.slash.list", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_CHAT_EXPORT, "chat.export", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL, F_NONE, DM_FALSE,
     8192u},
    {BF_RPC_CHAT_BOT_EXTRA_DIRS_SET, "chat.bot.extra_dirs.set", BF_MOD_ID_BIZ_CHAT, R_UI | R_CL,
     F_MUT, DM_TRUE, 16384u},
    {BF_RPC_CHAT_SLASH_EXEC, "chat.slash.exec", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_TRUE, 16384u},
    {BF_RPC_CHAT_STREAM_RESUME, "chat.stream.resume", BF_MOD_ID_BIZ_CHAT,
     R_UI | R_SH | R_CL | R_PR | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_CHAT_HANDOFF_STATUS, "chat.handoff.status", BF_MOD_ID_BIZ_CHAT,
     R_UI | R_SH | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_CHAT_HANDOFF_TRIGGER, "chat.handoff.trigger", BF_MOD_ID_BIZ_CHAT,
     R_UI | R_SH | R_CL | R_MB | R_PR, F_MUT, DM_TRUE, 4096u},
    {BF_RPC_CHAT_REDLINE_SET, "chat.redline.set", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_TRUE, 8192u},
    {BF_RPC_CHAT_BOT_RETIRED_LIST, "chat.bot.retired.list", BF_MOD_ID_BIZ_CHAT,
     R_UI | R_SH | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_CHAT_BOT_WORKER_SPAWN, "chat.bot.worker.spawn", BF_MOD_ID_BIZ_CHAT,
     R_UI | R_SH | R_CL | R_MB, F_MUT, DM_TRUE, 16384u},
    {BF_RPC_CHAT_BOT_WORKER_RETIRE, "chat.bot.worker.retire", BF_MOD_ID_BIZ_CHAT,
     R_UI | R_SH | R_CL | R_PR | R_MB, F_MUT, DM_FALSE, 8192u},
    {BF_RPC_CHAT_BOT_WORKER_WAKE, "chat.bot.worker.wake", BF_MOD_ID_BIZ_CHAT,
     R_UI | R_SH | R_CL | R_MB, F_MUT, DM_TRUE, 4096u},
    {BF_RPC_CHAT_MSG_PROMOTE, "chat.msg.promote", BF_MOD_ID_BIZ_CHAT, R_UI | R_SH | R_CL | R_MB,
     F_MUT, DM_TRUE, 4096u},
    {BF_RPC_CHAT_BOT_TIMELINE_LIST, "chat.bot_timeline.list", BF_MOD_ID_BIZ_CHAT,
     R_UI | R_SH | R_CL | R_MB, F_NONE, DM_TRUE, 4096u},
    {BF_RPC_WORKSPACE_BOOTSTRAP_SNAPSHOT, "workspace.bootstrap_snapshot", BF_MOD_ID_BIZ_CHAT,
     R_UI | R_SH | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_BOT_DYNAMIC_LIST, "bot.dynamic.list", BF_MOD_ID_BIZ_CHAT, R_UI | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_BOT_LIBRARY_LIST, "bot.library.list", BF_MOD_ID_BIZ_CHAT, R_UI | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_WORKSPACE_PROJ_GROUPS_GET, "workspace.proj_groups.get", BF_MOD_ID_BIZ_CHAT,
     R_UI | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_WORKSPACE_PROJ_GROUPS_SET, "workspace.proj_groups.set", BF_MOD_ID_BIZ_CHAT,
     R_UI | R_CL | R_MB | R_PR, F_MUT, DM_TRUE, 65536u},
    /* 24: biz_task */
    {BF_RPC_TASK_LIST, "task.list", BF_MOD_ID_BIZ_TASK, R_UI | R_CL | R_DG | R_MB, F_NONE, DM_FALSE,
     4096u},
    {BF_RPC_TASK_CREATE, "task.create", BF_MOD_ID_BIZ_TASK, R_UI | R_CL | R_MB, F_MUT, DM_TRUE,
     32768u},
    {BF_RPC_TASK_SUBMIT, "task.submit", BF_MOD_ID_BIZ_TASK, R_UI | R_CL | R_MB, F_MUT, DM_TRUE,
     32768u},
    {BF_RPC_TASK_ACCEPT, "task.accept", BF_MOD_ID_BIZ_TASK, R_UI | R_CL | R_MB, F_MUT, DM_TRUE,
     4096u},
    {BF_RPC_TASK_REJECT, "task.reject", BF_MOD_ID_BIZ_TASK, R_UI | R_CL | R_MB, F_MUT, DM_TRUE,
     8192u},
    {BF_RPC_TASK_PAUSE, "task.pause", BF_MOD_ID_BIZ_TASK, R_UI | R_CL | R_MB, F_MUT, DM_TRUE,
     4096u},
    {BF_RPC_TASK_RESUME, "task.resume", BF_MOD_ID_BIZ_TASK, R_UI | R_CL | R_MB, F_MUT, DM_TRUE,
     4096u},
    {BF_RPC_TASK_UPDATE, "task.update", BF_MOD_ID_BIZ_TASK, R_UI | R_CL | R_MB, F_MUT, DM_TRUE,
     16384u},
    {BF_RPC_TASK_DECISION_LIST, "task.decision.list", BF_MOD_ID_BIZ_TASK, R_UI | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_TASK_DECISION_CREATE, "task.decision.create", BF_MOD_ID_BIZ_TASK, R_UI | R_CL | R_MB,
     F_MUT, DM_TRUE, 16384u},
    {BF_RPC_TASK_DECISION_ANSWER, "task.decision.answer", BF_MOD_ID_BIZ_TASK,
     R_UI | R_CL | R_PR | R_MB, F_MUT, DM_TRUE, 8192u},
    {BF_RPC_TASK_SCHEDULE_LIST, "task.schedule.list", BF_MOD_ID_BIZ_TASK, R_UI | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_TASK_SCHEDULE_UPSERT, "task.schedule.upsert", BF_MOD_ID_BIZ_TASK, R_UI | R_CL | R_MB,
     F_MUT, DM_TRUE, 8192u},
    {BF_RPC_TASK_SCHEDULE_DELETE, "task.schedule.delete", BF_MOD_ID_BIZ_TASK, R_UI | R_CL | R_MB,
     F_MUT, DM_TRUE, 4096u},
    {BF_RPC_TASK_BATCH_CREATE, "task.batch.create", BF_MOD_ID_BIZ_TASK, R_UI | R_CL | R_MB, F_MUT,
     DM_TRUE, 65536u},
    {BF_RPC_TASK_UTILIZATION_WHITELIST_SET, "task.utilization.whitelist.set", BF_MOD_ID_BIZ_TASK,
     R_UI | R_SH | R_CL | R_MB, F_MUT, DM_FALSE, 8192u},
    {BF_RPC_TASK_CANCEL, "task.cancel", BF_MOD_ID_BIZ_TASK, R_UI | R_CL | R_MB, F_MUT, DM_FALSE,
     8192u},
    /* 25: biz_cluster */
    {BF_RPC_DEV_NODE_LIST, "dev.node.list", BF_MOD_ID_BIZ_CLUSTER, R_ALL, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_DEV_NODE_UPDATE, "dev.node.update", BF_MOD_ID_BIZ_CLUSTER, R_UI | R_CL | R_PR, F_MUT,
     DM_TRUE, 4096u},
    {BF_RPC_DEV_CLUSTER_STATUS, "dev.cluster.status", BF_MOD_ID_BIZ_CLUSTER,
     R_UI | R_CL | R_DG | R_PR | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_DEV_CLUSTER_POLICY_SET, "dev.cluster.policy_set", BF_MOD_ID_BIZ_CLUSTER, R_UI | R_CL,
     F_MUT, DM_TRUE, 4096u},
    {BF_RPC_DEV_PRIMARY_PROMOTE, "dev.primary.promote", BF_MOD_ID_BIZ_CLUSTER, R_UI | R_CL | R_MB,
     F_MUT, DM_FALSE, 4096u},
    {BF_RPC_DEV_PRIMARY_HANDOVER, "dev.primary.handover", BF_MOD_ID_BIZ_CLUSTER,
     R_UI | R_CL | R_MB | R_PR, F_MUT, DM_FALSE, 4096u},
    {BF_RPC_DEV_PROBE_VENDOR, "dev.probe.vendor", BF_MOD_ID_BIZ_CLUSTER, R_CL | R_DG | R_PR, F_DIAG,
     DM_FALSE, 4096u},
    {BF_RPC_DEV_TURN_DISPATCH, "dev.turn.dispatch", BF_MOD_ID_BIZ_CLUSTER, R_PR, F_MUT, DM_FALSE,
     262144u},
    {BF_RPC_DEV_TURN_RECONCILE, "dev.turn.reconcile", BF_MOD_ID_BIZ_CLUSTER, R_PR, F_MUT, DM_TRUE,
     262144u},
    {BF_RPC_DEV_SYNC_OPLOG_PULL, "dev.sync.oplog_pull", BF_MOD_ID_BIZ_CLUSTER, R_PR, F_NONE,
     DM_TRUE, 4096u},
    {BF_RPC_DEV_REMOTE_CONTROL_POLICY, "dev.remote_control.policy", BF_MOD_ID_BIZ_CLUSTER,
     R_UI | R_SH | R_CL | R_MB, F_MUT, DM_FALSE, 4096u},
    {BF_RPC_DEV_DIAG_TOPOLOGY, "dev.diag.topology", BF_MOD_ID_BIZ_CLUSTER, R_CL | R_DG | R_PR,
     F_DIAG, DM_FALSE, 4096u},
    {BF_RPC_DEV_TOOL_EXEC, "dev.tool.exec", BF_MOD_ID_BIZ_CLUSTER, R_PR, F_MUT, DM_FALSE, 262144u},
    {BF_RPC_DEV_SEC_TODO_PROXY_OPEN, "dev.sec.todo_proxy_open", BF_MOD_ID_BIZ_CLUSTER, R_PR, F_MUT,
     DM_TRUE, 16384u},
    {BF_RPC_DEV_SEC_TODO_PROXY_ANSWER, "dev.sec.todo_proxy_answer", BF_MOD_ID_BIZ_CLUSTER, R_PR,
     F_MUT, DM_FALSE, 16384u},
    {BF_RPC_DEV_SEC_TICKET_FORWARD, "dev.sec.ticket_forward", BF_MOD_ID_BIZ_CLUSTER,
     R_CL | R_PR | R_MB, F_MUT | F_SENS, DM_FALSE, 16384u},
    {BF_RPC_DEV_CLUSTER_ENROLL, "dev.cluster.enroll", BF_MOD_ID_BIZ_CLUSTER, R_UI | R_CL,
     F_MUT | F_SENS, DM_FALSE, 16384u},
    {BF_RPC_DEV_CLUSTER_CONSENSUS, "dev.cluster.consensus", BF_MOD_ID_BIZ_CLUSTER, R_PR, F_MUT,
     DM_FALSE, 16384u},
    {BF_RPC_DEV_TURN_CANCEL, "dev.turn.cancel", BF_MOD_ID_BIZ_CLUSTER, R_PR, F_MUT, DM_FALSE,
     4096u},
    {BF_RPC_DEV_ACCOUNT_AVATAR_SET, "dev.account.avatar_set", BF_MOD_ID_BIZ_CLUSTER,
     R_UI | R_CL | R_MB, F_MUT, DM_TRUE, 163840u},
    {BF_RPC_DEV_WORKSPACE_GET, "dev.workspace.get", BF_MOD_ID_BIZ_CLUSTER,
     R_UI | R_CL | R_PR | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_DEV_WORKSPACE_SET, "dev.workspace.set", BF_MOD_ID_BIZ_CLUSTER, R_UI | R_CL | R_PR,
     F_MUT, DM_FALSE, 8192u},
    {BF_RPC_BOT_EXEC_DEVICE_SWITCH, "bot.exec_device.switch", BF_MOD_ID_BIZ_CLUSTER,
     R_UI | R_CL | R_MB | R_PR, F_MUT, DM_TRUE, 4096u},
    {BF_RPC_BOT_MANAGED_DEVICES_LIST, "bot.managed_devices.list", BF_MOD_ID_BIZ_CLUSTER,
     R_UI | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_BOT_MANAGED_DEVICES_SET, "bot.managed_devices.set", BF_MOD_ID_BIZ_CLUSTER,
     R_UI | R_CL | R_MB | R_PR, F_MUT, DM_TRUE, 16384u},
    {BF_RPC_DEV_SYNC_POLICY_GET, "dev.sync.policy_get", BF_MOD_ID_BIZ_CLUSTER, R_UI | R_CL | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_DEV_SYNC_POLICY_SET, "dev.sync.policy_set", BF_MOD_ID_BIZ_CLUSTER, R_UI | R_CL | R_MB,
     F_MUT, DM_TRUE, 4096u},
    {BF_RPC_DEV_TURN_STEER, "dev.turn.steer", BF_MOD_ID_BIZ_CLUSTER, R_PR, F_MUT, DM_FALSE, 65536u},
    {BF_RPC_DEV_BOT_WORK_DIR_GET, "dev.bot_work_dir.get", BF_MOD_ID_BIZ_CLUSTER,
     R_UI | R_CL | R_PR | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_DEV_BOT_WORK_DIR_SET, "dev.bot_work_dir.set", BF_MOD_ID_BIZ_CLUSTER, R_UI | R_CL | R_PR,
     F_MUT, DM_FALSE, 8192u},
    {BF_RPC_DEV_TOOL_EXEC_AUDIT_LIST, "dev.tool.exec.audit.list", BF_MOD_ID_BIZ_CLUSTER,
     R_UI | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_DEV_REMOTE_SESSION_OPEN, "dev.remote.session.open", BF_MOD_ID_BIZ_CLUSTER,
     R_UI | R_CL | R_PR | R_MB, F_MUT | F_SENS, DM_FALSE, 4096u},
    {BF_RPC_DEV_REMOTE_SESSION_CLOSE, "dev.remote.session.close", BF_MOD_ID_BIZ_CLUSTER,
     R_UI | R_CL | R_PR | R_MB, F_MUT, DM_FALSE, 4096u},
    {BF_RPC_DEV_REMOTE_DISPLAY_SET, "dev.remote.display.set", BF_MOD_ID_BIZ_CLUSTER,
     R_UI | R_CL | R_PR | R_MB, F_MUT, DM_FALSE, 4096u},
    {BF_RPC_DEV_REMOTE_INPUT_POLICY, "dev.remote.input.policy", BF_MOD_ID_BIZ_CLUSTER,
     R_UI | R_CL | R_PR | R_MB, F_MUT, DM_FALSE, 4096u},
    {BF_RPC_DEV_REMOTE_STATUS, "dev.remote.status", BF_MOD_ID_BIZ_CLUSTER,
     R_UI | R_SH | R_CL | R_DG | R_PR | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_DEV_ACCOUNT_LIST, "dev.account.list", BF_MOD_ID_BIZ_CLUSTER,
     R_UI | R_SH | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    {BF_RPC_DEV_ACCOUNT_ADD, "dev.account.add", BF_MOD_ID_BIZ_CLUSTER, R_UI | R_SH | R_CL,
     F_MUT | F_SENS, DM_FALSE, 8192u},
    {BF_RPC_DEV_ACCOUNT_SWITCH, "dev.account.switch", BF_MOD_ID_BIZ_CLUSTER, R_UI | R_SH | R_CL,
     F_MUT | F_SENS, DM_FALSE, 4096u},
    {BF_RPC_DEV_ACCOUNT_REMOVE, "dev.account.remove", BF_MOD_ID_BIZ_CLUSTER, R_UI | R_SH | R_CL,
     F_MUT | F_SENS, DM_FALSE, 4096u},
    {BF_RPC_APP_UPDATE_CHECK, "app.update.check", BF_MOD_ID_BIZ_CLUSTER,
     R_UI | R_SH | R_CL | R_DG | R_MB, F_NONE, DM_FALSE, 4096u},
    /* 27: api_proxy */
    {BF_RPC_PROXY_STATUS, "proxy.status", BF_MOD_ID_API_PROXY, R_UI | R_CL | R_DG, F_NONE, DM_FALSE,
     4096u},
    {BF_RPC_PROXY_CONFIG_SET, "proxy.config.set", BF_MOD_ID_API_PROXY, R_UI | R_CL, F_MUT, DM_FALSE,
     8192u},
    {BF_RPC_PROXY_UPSTREAM_LIST, "proxy.upstream.list", BF_MOD_ID_API_PROXY, R_UI | R_CL | R_DG,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_PROXY_UPSTREAM_UPSERT, "proxy.upstream.upsert", BF_MOD_ID_API_PROXY, R_UI | R_CL,
     F_MUT | F_SENS, DM_FALSE, 16384u},
    {BF_RPC_PROXY_UPSTREAM_DELETE, "proxy.upstream.delete", BF_MOD_ID_API_PROXY, R_UI | R_CL, F_MUT,
     DM_FALSE, 4096u},
    {BF_RPC_PROXY_HEALTH_RESET, "proxy.health.reset", BF_MOD_ID_API_PROXY, R_UI | R_CL, F_MUT,
     DM_FALSE, 4096u},
    {BF_RPC_PROXY_UPSTREAM_TEST, "proxy.upstream.test", BF_MOD_ID_API_PROXY, R_UI | R_CL, F_NONE,
     DM_FALSE, 8192u},
    /* 31: svc_cat_ext */
    {BF_RPC_CATALOG_LIST, "catalog.list", BF_MOD_ID_SVC_CAT_EXT, R_UI | R_SH | R_CL | R_DG | R_MB,
     F_NONE, DM_FALSE, 4096u},
    {BF_RPC_CATALOG_HIDDEN_MODELS_SET, "catalog.hidden_models.set", BF_MOD_ID_SVC_CAT_EXT,
     R_UI | R_SH | R_CL | R_MB, F_MUT, DM_TRUE, 16384u}};

_Static_assert(ARRAY_SIZE(g_astRpcMeta) == BF_RPC_COUNT,
               "g_astRpcMeta count must match BF_RPC_COUNT");

/* ======================== 基础与动态 JSON 缓冲工具 ======================== */

void bf__jbuf_init(dm_out bf_jbuf_st *pstB, dm_in size_t uInitCap)
{
  size_t uCap = (uInitCap < 128u) ? 128u : uInitCap;
  if (NULL == pstB)
  {
    return;
  }
  (void)bf_jbuf_init(pstB, 0u, BF_RPC_MEM_TAG);
  pstB->uMaxCap = 32u * 1024u * 1024u;
  (void)bf_jbuf_reserve(pstB, uCap - 1u);
}

void bf__jbuf_fini(dm_io bf_jbuf_st *pstB)
{
  bf_jbuf_fini(pstB);
}

void bf__jbuf_append_n(dm_io bf_jbuf_st *pstB, dm_in const char *pcData, dm_in size_t uLen)
{
  (void)bf_jbuf_append_n(pstB, pcData, uLen);
}

void bf__jbuf_append(dm_io bf_jbuf_st *pstB, dm_in const char *pcStr)
{
  (void)bf_jbuf_append_s(pstB, pcStr);
}

void bf__jbuf_append_i64(dm_io bf_jbuf_st *pstB, dm_in int64 i64Val)
{
  (void)bf_jbuf_append_i64(pstB, i64Val);
}

void bf__jbuf_append_u64(dm_io bf_jbuf_st *pstB, dm_in uint64 u64Val)
{
  (void)bf_jbuf_append_u64(pstB, u64Val);
}

void bf__jbuf_append_f64(dm_io bf_jbuf_st *pstB, dm_in double dVal)
{
  char acTmp[64];
  int iN = 0;
  if (!isfinite(dVal))
  {
    dVal = 0.0;
  }
  iN = snprintf(acTmp, sizeof(acTmp), "%.6f", dVal);
  if (iN > 0)
  {
    (void)bf_jbuf_append_n(pstB, acTmp, (size_t)iN);
  }
}

void bf__jbuf_append_bool(dm_io bf_jbuf_st *pstB, dm_in bool_t bVal)
{
  (void)bf_jbuf_append_s(pstB, (DM_TRUE == bVal) ? "true" : "false");
}

void bf__jbuf_append_jstr(dm_io bf_jbuf_st *pstB, dm_in const char *pcStr)
{
  (void)bf_jbuf_append_json_str(pstB, pcStr);
}

void bf__jbuf_kv_str(dm_io bf_jbuf_st *pstB, dm_in bool_t bComma, dm_in const char *pcKey,
                     dm_in const char *pcVal)
{
  if (DM_TRUE == bComma)
  {
    bf__jbuf_append_n(pstB, ",", 1u);
  }
  bf__jbuf_append_jstr(pstB, pcKey);
  bf__jbuf_append_n(pstB, ":", 1u);
  bf__jbuf_append_jstr(pstB, pcVal);
}

void bf__jbuf_kv_i64(dm_io bf_jbuf_st *pstB, dm_in bool_t bComma, dm_in const char *pcKey,
                     dm_in int64 i64Val)
{
  if (DM_TRUE == bComma)
  {
    bf__jbuf_append_n(pstB, ",", 1u);
  }
  bf__jbuf_append_jstr(pstB, pcKey);
  bf__jbuf_append_n(pstB, ":", 1u);
  bf__jbuf_append_i64(pstB, i64Val);
}

void bf__jbuf_kv_u64(dm_io bf_jbuf_st *pstB, dm_in bool_t bComma, dm_in const char *pcKey,
                     dm_in uint64 u64Val)
{
  if (DM_TRUE == bComma)
  {
    bf__jbuf_append_n(pstB, ",", 1u);
  }
  bf__jbuf_append_jstr(pstB, pcKey);
  bf__jbuf_append_n(pstB, ":", 1u);
  bf__jbuf_append_u64(pstB, u64Val);
}

void bf__jbuf_kv_bool(dm_io bf_jbuf_st *pstB, dm_in bool_t bComma, dm_in const char *pcKey,
                      dm_in bool_t bVal)
{
  if (DM_TRUE == bComma)
  {
    bf__jbuf_append_n(pstB, ",", 1u);
  }
  bf__jbuf_append_jstr(pstB, pcKey);
  bf__jbuf_append_n(pstB, ":", 1u);
  bf__jbuf_append_bool(pstB, bVal);
}

void bf__jbuf_kv_raw(dm_io bf_jbuf_st *pstB, dm_in bool_t bComma, dm_in const char *pcKey,
                     dm_in const char *pcRawJson)
{
  if (DM_TRUE == bComma)
  {
    bf__jbuf_append_n(pstB, ",", 1u);
  }
  bf__jbuf_append_jstr(pstB, pcKey);
  bf__jbuf_append_n(pstB, ":", 1u);
  bf__jbuf_append(pstB, ((NULL != pcRawJson) && ('\0' != pcRawJson[0])) ? pcRawJson : "null");
}

void bf__rpc_emit_done(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser, dm_in int iRc,
                       dm_in const char *pcJson, dm_in size_t uLen)
{
  if (NULL != pfDone)
  {
    pfDone(iRc, (NULL != pcJson) ? pcJson : "{}", (NULL != pcJson) ? uLen : 2u, pvUser);
  }
}

void bf__rpc_emit_jbuf(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser, dm_in int iRc,
                       dm_io bf_jbuf_st *pstB)
{
  if (DM_TRUE == pstB->bOom)
  {
    bf__jbuf_fini(pstB);
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "out of memory");
    return;
  }
  bf__rpc_emit_done(pfDone, pvUser, iRc, pstB->pcBuf, pstB->uLen);
  bf__jbuf_fini(pstB);
}

void bf__rpc_emit_ok(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  static const char s_acOk[] = "{\"ok\":true}";
  bf__rpc_emit_done(pfDone, pvUser, DM_OK, s_acOk, sizeof(s_acOk) - 1u);
}

void bf__rpc_emit_err(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser, dm_in int iErr,
                      dm_in const char *pcMsgOpt)
{
  bf_jbuf_st stB;
  const char *pcName = bf_errno_name(iErr);
  const char *pcMsg = pcMsgOpt;
  bool_t bKnownBf = ((NULL != pcName) && (0 != strcmp(pcName, "UNKNOWN"))) ? DM_TRUE : DM_FALSE;
  if (DM_FALSE == bKnownBf)
  {
    pcName = ((iErr <= DM_ERRNO_BASE) && (iErr >= (DM_ERRNO_BASE - 64))) ? dm_errno_str(iErr)
                                                                         : "DM_ERROR";
  }
  if (NULL == pcMsg)
  {
    pcMsg = pcName;
  }
  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{\"ok\":false,\"error\":{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "code", (int64)iErr);
  bf__jbuf_kv_str(&stB, DM_TRUE, "name", (NULL != pcName) ? pcName : "ERROR");
  bf__jbuf_kv_str(&stB, DM_TRUE, "message", (NULL != pcMsg) ? pcMsg : "error");
  bf__jbuf_append(&stB, "}}");
  bf__rpc_emit_jbuf(pfDone, pvUser, iErr, &stB);
}

void bf__rpc_log_append(dm_in const char *pcLevel, dm_in const char *pcMod, dm_in const char *pcMsg)
{
  bf__rpc_log_ent_st *pstE = &g_stLocalRpc.astLogRing[g_stLocalRpc.u32LogHead];
  pstE->i64TsMs = bf_now_utc_ms();
  bf_str_copy(pstE->acLevel, sizeof(pstE->acLevel), (NULL != pcLevel) ? pcLevel : "info");
  bf_str_copy(pstE->acMod, sizeof(pstE->acMod), (NULL != pcMod) ? pcMod : "api.local_rpc");
  bf_str_copy(pstE->acMsg, sizeof(pstE->acMsg), (NULL != pcMsg) ? pcMsg : "");
  g_stLocalRpc.u32LogHead = (g_stLocalRpc.u32LogHead + 1u) % BF_RPC_LOG_RING_CAP;
  if (g_stLocalRpc.u32LogCount < BF_RPC_LOG_RING_CAP)
  {
    g_stLocalRpc.u32LogCount++;
  }
}

dm_json_doc_t *bf__rpc_parse_json(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                  dm_out int *piErr)
{
  size_t uMaxBytes = DM_JSON_DEFAULT_MAX_BYTES;
  if ((NULL == pcReqJson) || (0u == uReqLen))
  {
    return dm_json_read("{}", 2u, 0u, piErr);
  }
  if (uReqLen > uMaxBytes)
  {
    uMaxBytes = (uReqLen <= (26u * 1024u * 1024u)) ? uReqLen : (26u * 1024u * 1024u);
  }
  return dm_json_read(pcReqJson, uReqLen, uMaxBytes, piErr);
}

/* ======================== 元数据查表 ======================== */

const bf_rpc_meta_st *bf_api_local_rpc_find(dm_in uint32 u32LinkID)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(g_astRpcMeta); u32I++)
  {
    if (g_astRpcMeta[u32I].u32LinkID == u32LinkID)
    {
      return &g_astRpcMeta[u32I];
    }
  }
  return NULL;
}

const bf_rpc_meta_st *bf_api_local_rpc_find_by_name(dm_in const char *pcName)
{
  uint32 u32I = 0u;
  if (NULL == pcName)
  {
    return NULL;
  }
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(g_astRpcMeta); u32I++)
  {
    if (0 == strcmp(g_astRpcMeta[u32I].pcName, pcName))
    {
      return &g_astRpcMeta[u32I];
    }
  }
  return NULL;
}

uint32 bf_api_local_rpc_count(void)
{
  return (uint32)ARRAY_SIZE(g_astRpcMeta);
}

const bf_rpc_meta_st *bf_api_local_rpc_at(dm_in uint32 u32Idx)
{
  if (u32Idx >= (uint32)ARRAY_SIZE(g_astRpcMeta))
  {
    return NULL;
  }
  return &g_astRpcMeta[u32Idx];
}

const char *bf_api_local_rpc_boot_id(void)
{
  return g_stLocalRpc.acBootID;
}

static int bf__rpc_push_send_dispatch(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                                      dm_in const void *pvJson, dm_in uint32 u32Len,
                                      dm_io void *pvUser)
{
  if (BF_RPC_PEER_TERM_SUB_CONN_ID == u64ConnID)
  {
    return bf__rpc_peer_stream_on_local_term_push(u16TopicID, (const char *)pvJson, u32Len);
  }
  if (BF_RPC_PEER_PUSH_SUB_CONN_ID == u64ConnID)
  {
    return bf__rpc_peer_push_on_local_emit(u16TopicID, (const char *)pvJson, u32Len);
  }
  return bf__rpc_push_send_ws(u64ConnID, u16TopicID, pvJson, u32Len, pvUser);
}

/* ======================== 生命周期与扩展注册 ======================== */

static bool_t bf__rpc_env_is_loopback_forced(void)
{
  char acVal[16];
  size_t uSz = sizeof(acVal);
  return ((0 == dm_os_getenv("BOTFLOW_BIND_LOOPBACK", acVal, &uSz)) && (0 == strcmp(acVal, "1")))
             ? DM_TRUE
             : DM_FALSE;
}

static int bf__rpc_init_http_listener(dm_in const bf_api_local_rpc_opt_st *pstOpt)
{
  const char *pcHost = ((NULL != pstOpt->pcLocalHost) && ('\0' != pstOpt->pcLocalHost[0]))
                           ? pstOpt->pcLocalHost
                           : "127.0.0.1";
  dm_http_opt_st stHOpt;
  dm_http_stream_opt_st stStreamOpt;
  int iRc = DM_OK;

  if ((DM_FALSE == bf__rpc_host_is_loopback(pcHost)) && (DM_FALSE == g_stLocalRpc.bHasAuthToken))
  {
    BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "HTTP_BIND_NO_AUTH", .i32Rc = DM_PERM}),
                 "host=%s port=%u", pcHost, (unsigned)pstOpt->u16HttpPort);
    return DM_PERM;
  }
  memset(&stHOpt, 0, sizeof(stHOpt));
  /* Origin/CORS 安全策略由 bf__rpc_handle_http_req 统一强校验（支持 Electron file:///app:///null
   * 与受控 LAN） */
  stHOpt.u32MaxBodyBytes = 26u * 1024u * 1024u;
  stHOpt.u32MaxWsFrameBytes = 26u * 1024u * 1024u;
  stHOpt.bLocalhostOnly = DM_FALSE;
  (void)dm_http_config_set(&stHOpt);
  (void)dm_ext_http_register();
  (void)dm_http_route("/rpc", bf__on_http_rpc, NULL);
  (void)dm_http_route("/rpc/sensitive", bf__on_http_rpc_sensitive, NULL);
  (void)dm_http_route("/cluster/peer-info", bf__on_http_cluster_peer_info, NULL);
  memset(&stStreamOpt, 0, sizeof(stStreamOpt));
  stStreamOpt.u64MaxBodyBytes = 512ULL * 1024ULL * 1024ULL;
  stStreamOpt.pfOnHead = bf__on_http_upload_head;
  stStreamOpt.pfOnChunk = bf__on_http_upload_chunk;
  stStreamOpt.pfOnEnd = bf__on_http_upload_end;
  (void)dm_http_stream_route("/file/upload", &stStreamOpt);
  (void)dm_http_route("/file/", bf__on_http_file_preview, NULL);
  (void)dm_http_route("/plugin/", bf__on_http_plugin_proxy, NULL);
  (void)dm_http_route("/preview/", bf__on_http_preview_proxy, NULL);
  (void)dm_http_route("/api/v1/ai/eval", bf__on_http_ai_eval, NULL);
  (void)dm_ws_route("/ws", bf__on_ws_msg, bf__on_ws_close, NULL);
  if ((DM_TRUE == bf__rpc_env_is_loopback_forced()) &&
      (DM_FALSE == bf__rpc_host_is_loopback(pcHost)))
  {
    pcHost = "127.0.0.1";
  }
  iRc = dm_link_listen(DM_LINK_PROTO_HTTP, pcHost, pstOpt->u16HttpPort);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  g_stLocalRpc.bHttpRegistered = DM_TRUE;
  return DM_OK;
}

int bf_api_local_rpc_init(dm_in const bf_api_local_rpc_opt_st *pstOpt)
{
  uint8 au8Rand[16];
  static const char s_acHex[] = "0123456789abcdef";
  uint32 u32I = 0u;

  memset(&g_stLocalRpc, 0, sizeof(g_stLocalRpc));
  bf__rpc_session_iso_init();
  if (NULL != pstOpt)
  {
    g_stLocalRpc.stOpt = *pstOpt;
    if ((NULL != pstOpt->pcLogFilePath) && ('\0' != pstOpt->pcLogFilePath[0]))
    {
      bf_str_copy(g_stLocalRpc.acLogFilePath, sizeof(g_stLocalRpc.acLogFilePath),
                  pstOpt->pcLogFilePath);
    }
    if ((NULL != pstOpt->pcDataDir) && ('\0' != pstOpt->pcDataDir[0]))
    {
      bf_str_copy(g_stLocalRpc.acDataDir, sizeof(g_stLocalRpc.acDataDir), pstOpt->pcDataDir);
    }
    if ((NULL != pstOpt->pcRootDataDir) && ('\0' != pstOpt->pcRootDataDir[0]))
    {
      bf_rpc_session_set_root_dir(pstOpt->pcRootDataDir);
    }
  }
  bf_str_copy(g_stLocalRpc.acLocalDeviceID, sizeof(g_stLocalRpc.acLocalDeviceID),
              ((NULL != pstOpt) && (NULL != pstOpt->pcLocalDeviceID) &&
               ('\0' != pstOpt->pcLocalDeviceID[0]))
                  ? pstOpt->pcLocalDeviceID
                  : "dev_local");
  if ((NULL != pstOpt) && (NULL != pstOpt->pcAuthToken) && ('\0' != pstOpt->pcAuthToken[0]))
  {
    bf_str_copy(g_stLocalRpc.acAuthToken, sizeof(g_stLocalRpc.acAuthToken), pstOpt->pcAuthToken);
    g_stLocalRpc.bHasAuthToken = DM_TRUE;
  }

  memset(au8Rand, 0, sizeof(au8Rand));
  (void)dm_crypto_random(au8Rand, sizeof(au8Rand));
  for (u32I = 0u; u32I < 16u; u32I++)
  {
    g_stLocalRpc.acBootID[u32I * 2u] = s_acHex[(au8Rand[u32I] >> 4u) & 0x0Fu];
    g_stLocalRpc.acBootID[u32I * 2u + 1u] = s_acHex[au8Rand[u32I] & 0x0Fu];
  }
  g_stLocalRpc.acBootID[32] = '\0';

  if ((NULL != pstOpt) && ((NULL != pstOpt->pcIpcPath) || (pstOpt->u16TcpPort > 0u) ||
                           (pstOpt->u16HttpPort > 0u) || (NULL != pstOpt->pfOnConnClose)))
  {
    dm_link_conn_cb_set(bf__on_dm_link_conn_ev, NULL);
  }
  if ((NULL != pstOpt) && ((NULL != pstOpt->pcIpcPath) || (pstOpt->u16TcpPort > 0u)))
  {
    for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(g_astRpcMeta); u32I++)
    {
      (void)dm_link_request_register((uint)g_astRpcMeta[u32I].u32LinkID, bf__on_dm_link_req, NULL,
                                     NULL);
    }
    if ((NULL != pstOpt->pcIpcPath) && ('\0' != pstOpt->pcIpcPath[0]))
    {
      int iRc = bf__rpc_ipc_listen_and_publish(pstOpt->pcIpcPath);
      if (DM_OK != iRc)
      {
        return iRc;
      }
    }
    if (pstOpt->u16TcpPort > 0u)
    {
      const char *pcHost = ((NULL != pstOpt->pcTcpHost) && ('\0' != pstOpt->pcTcpHost[0]))
                               ? pstOpt->pcTcpHost
                               : "127.0.0.1";
      int iRc = DM_OK;
      if ((DM_FALSE == bf__rpc_host_is_loopback(pcHost)) &&
          (DM_FALSE == g_stLocalRpc.bHasAuthToken))
      {
        BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "TCP_BIND_NO_AUTH", .i32Rc = DM_PERM}),
                     "host=%s port=%u", pcHost, (unsigned)pstOpt->u16TcpPort);
        return DM_PERM;
      }
      if ((DM_TRUE == bf__rpc_env_is_loopback_forced()) &&
          (DM_FALSE == bf__rpc_host_is_loopback(pcHost)))
      {
        pcHost = "127.0.0.1";
      }
      iRc = dm_link_listen(DM_LINK_PROTO_TCP, pcHost, pstOpt->u16TcpPort);
      if (DM_OK != iRc)
      {
        return iRc;
      }
    }
  }

  if ((NULL != pstOpt) && (pstOpt->u16HttpPort > 0u))
  {
    int iRc = bf__rpc_init_http_listener(pstOpt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }

  {
    bf_svc_push_hooks_st stPushHooks;
    memset(&stPushHooks, 0, sizeof(stPushHooks));
    stPushHooks.pfSend = bf__rpc_push_send_dispatch;
    (void)bf_svc_push_register_hooks(&stPushHooks);
  }
  if ((DM_FALSE == g_stLocalRpc.bSchedHeld) && (DM_OK == bf_svc_sched_ensure_local()))
  {
    g_stLocalRpc.bSchedHeld = DM_TRUE;
  }
  bf__rpc_peer_push_init();
  bf__rpc_plugin_init();
  bf_svc_sync_stream_set_rx_cb(bf__rpc_peer_stream_on_sync_rx, NULL);
  bf_svc_sync_stream_set_peer_lost_cb(bf__rpc_peer_stream_on_peer_lost, NULL);
  bf_svc_sync_stream_set_peer_authed_cb(bf__rpc_peer_push_on_peer_authed, NULL);
  bf_svc_blob_set_committed_cb(bf__rpc_on_blob_committed, NULL);

  g_stLocalRpc.bInited = DM_TRUE;
  bf__rpc_log_append("info", "api.local_rpc", "local_rpc initialized");
  return DM_OK;
}

/* ======================== BE-2c: 懒启停 WS 心跳保活（0 真连接=0 定时器） ========================
 */

#define BF_RPC_WS_KA_INTERVAL_MS 20000u

static bf_dfx_rl_bucket_st s_stWsKaDropRlBkt;

static uint32 bf__ws_live_real_count(void)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;

  for (u32I = 0u; u32I < BF_RPC_WS_CONN_CAP; u32I++)
  {
    const bf__rpc_ws_conn_st *pstW = &g_stLocalRpc.astWsConns[u32I];
    if ((DM_TRUE == pstW->bUsed) && (DM_TRUE == pstW->bAuthed) && (NULL == pstW->pfSend))
    {
      u32Cnt++;
    }
  }
  return u32Cnt;
}

static void bf__ws_ka_on_tick(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  char acPing[96];
  int iLen = 0;
  uint32 u32I = 0u;

  (void)pvUser;
  if ((DM_TRUE != g_stLocalRpc.bInited) || (DM_FALSE == g_stLocalRpc.bWsKaArmed) ||
      (NULL == pstCtx) || (pstCtx->u64Tag != (uint64)g_stLocalRpc.u32WsKaEpoch) ||
      (0u == bf__ws_live_real_count()))
  {
    g_stLocalRpc.bWsKaArmed = DM_FALSE;
    (void)sched_cancel_key("rpc.ws.keepalive");
    return;
  }
  iLen = snprintf(acPing, sizeof(acPing), "{\"kind\":\"ws_ping\",\"server_now_ms\":%lld}",
                  (long long)bf_now_utc_ms());
  if ((iLen <= 0) || ((size_t)iLen >= sizeof(acPing)))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_RPC_WS_CONN_CAP; u32I++)
  {
    const bf__rpc_ws_conn_st *pstW = &g_stLocalRpc.astWsConns[u32I];
    dm_conn_id_t u64ConnID = 0u;
    int iRc = DM_OK;
    if ((DM_TRUE != pstW->bUsed) || (DM_TRUE != pstW->bAuthed) || (NULL != pstW->pfSend))
    {
      continue;
    }
    u64ConnID = pstW->u64ConnID;
    iRc = bf__ws_send_checked("ws_ping", u64ConnID, acPing, (size_t)iLen);
    if (DM_OK != iRc)
    {
      bf_dfx_ctx_st stDfx = {.pcOp = "WS_KA_DROP", .i32Rc = iRc};
      g_stLocalRpc.u64WsKeepaliveDrops++;
      BF_DFX_WARN_RL(&s_stWsKaDropRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                     "conn=%llu rc=%d total_drops=%llu", (unsigned long long)u64ConnID, iRc,
                     (unsigned long long)g_stLocalRpc.u64WsKeepaliveDrops);
      bf__rpc_ws_mark_closing(u64ConnID);
      (void)dm_link_close(u64ConnID);
      bf__rpc_handle_ws_close(u64ConnID);
    }
  }
}

void bf__rpc_ws_keepalive_sync(void)
{
  uint32 u32Live = bf__ws_live_real_count();

  if (0u == u32Live)
  {
    if (DM_TRUE == g_stLocalRpc.bWsKaArmed)
    {
      g_stLocalRpc.bWsKaArmed = DM_FALSE;
      (void)sched_cancel_key("rpc.ws.keepalive");
    }
    return;
  }
  if ((DM_TRUE != g_stLocalRpc.bInited) || (DM_TRUE == g_stLocalRpc.bWsKaArmed))
  {
    return;
  }
  {
    bf_sched_job_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.pcKey = "rpc.ws.keepalive";
    stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
    stReq.u32DelayMs = BF_RPC_WS_KA_INTERVAL_MS;
    stReq.u32RepeatMs = BF_RPC_WS_KA_INTERVAL_MS;
    stReq.u64Tag = (uint64)g_stLocalRpc.u32WsKaEpoch;
    stReq.pfCb = bf__ws_ka_on_tick;
    if (DM_OK == sched_schedule(&stReq, NULL))
    {
      g_stLocalRpc.bWsKaArmed = DM_TRUE;
    }
  }
}

void bf__rpc_ws_keepalive_fini(void)
{
  g_stLocalRpc.u32WsKaEpoch++;
  if (DM_TRUE == g_stLocalRpc.bWsKaArmed)
  {
    g_stLocalRpc.bWsKaArmed = DM_FALSE;
    (void)sched_cancel_key("rpc.ws.keepalive");
  }
}

void bf_api_local_rpc_fini(void)
{
  uint32 u32I = 0u;
  bf_svc_push_hooks_st stClearPush;
  bf_svc_sync_stream_set_rx_cb(NULL, NULL);
  bf_svc_sync_stream_set_peer_lost_cb(NULL, NULL);
  bf_svc_sync_stream_set_peer_authed_cb(NULL, NULL);
  bf__rpc_peer_push_fini();
  bf__rpc_peer_stream_fini();
  bf__rpc_cua_browser_fini();
  bf_svc_blob_set_committed_cb(NULL, NULL);
  bf__rpc_peer_proxy_fini();
  bf__rpc_plugin_fini();
  bf__rpc_voice_fini();
  memset(&stClearPush, 0, sizeof(stClearPush));
  (void)bf_svc_push_register_hooks(&stClearPush);
  for (u32I = 0u; u32I < BF_RPC_WS_CONN_CAP; u32I++)
  {
    if (DM_TRUE == g_stLocalRpc.astWsConns[u32I].bUsed)
    {
      dm_conn_id_t u64Cid = g_stLocalRpc.astWsConns[u32I].u64ConnID;
      bf__rpc_ws_mark_closing(u64Cid);
      bf__rpc_handle_ws_close(u64Cid);
    }
  }
  bf__rpc_ws_keepalive_fini();
  if (DM_TRUE == g_stLocalRpc.bSchedHeld)
  {
    g_stLocalRpc.bSchedHeld = DM_FALSE;
    bf_svc_sched_release_local();
  }
  bf__rpc_ipc_cleanup_files();
  dm_crypto_zero(g_stLocalRpc.acAuthToken, sizeof(g_stLocalRpc.acAuthToken));
  memset(&g_stLocalRpc, 0, sizeof(g_stLocalRpc));
}

int bf_api_local_rpc_register_ext(dm_in uint32 u32ModID, dm_in bf_api_rpc_ext_fn pfHandler,
                                  dm_io void *pvUser)
{
  if (BF_MOD_ID_API_PROXY == u32ModID)
  {
    g_stLocalRpc.stOpt.pfProxyDispatch = pfHandler;
    g_stLocalRpc.stOpt.pvProxyUser = pvUser;
    return DM_OK;
  }
  if (BF_MOD_ID_API_AGENT == u32ModID)
  {
    g_stLocalRpc.stOpt.pfAcpDispatch = pfHandler;
    g_stLocalRpc.stOpt.pvAcpUser = pvUser;
    return DM_OK;
  }
  if (BF_MOD_ID_API_MCP == u32ModID)
  {
    g_stLocalRpc.stOpt.pfMcpDispatch = pfHandler;
    g_stLocalRpc.stOpt.pvMcpUser = pvUser;
    return DM_OK;
  }
  return DM_INVALID;
}

static int bf__rpc_route_tool_cluster(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                      dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                      dm_in size_t uReqLen, dm_in bf_api_rpc_done_cb pfDone,
                                      dm_io void *pvUser)
{
  if ((BF_RPC_TOOL_PLUGIN_LIST == u32LinkID) || (BF_RPC_TOOL_PLUGIN_ENABLE == u32LinkID) ||
      (BF_RPC_TOOL_PLUGIN_LAUNCH == u32LinkID))
    return bf__rpc_dispatch_plugin(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone, pvUser);
  if ((BF_RPC_TOOL_CUA_STATUS == u32LinkID) || (BF_RPC_TOOL_CUA_UPGRADE == u32LinkID))
    return bf__rpc_dispatch_cua_mgr(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone,
                                    pvUser);
  if (BF_RPC_TOOL_HOST_ASSETS_SCAN == u32LinkID)
    return bf__rpc_dispatch_host_scan(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone,
                                      pvUser);
  if ((BF_RPC_VOICE_ASR_CONFIG_GET == u32LinkID) || (BF_RPC_VOICE_ASR_TEST == u32LinkID) ||
      (BF_RPC_VOICE_ASR_TRANSCRIBE == u32LinkID) ||
      ((u32LinkID >= BF_RPC_VOICE_SESSION_START) && (u32LinkID <= BF_RPC_VOICE_SESSION_PCM)))
    return bf__rpc_dispatch_voice(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone, pvUser);
  if ((BF_RPC_DEV_WORKSPACE_GET == u32LinkID) || (BF_RPC_DEV_WORKSPACE_SET == u32LinkID) ||
      (BF_RPC_DEV_BOT_WORK_DIR_GET == u32LinkID) || (BF_RPC_DEV_BOT_WORK_DIR_SET == u32LinkID))
    return bf__rpc_dispatch_biz(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone, pvUser);
  if (BF_RPC_APP_UPDATE_CHECK == u32LinkID)
    return bf__rpc_dispatch_bootstrap(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone,
                                      pvUser);
  if ((u32LinkID >= BF_RPC_DEV_REMOTE_SESSION_CLOSE) && (u32LinkID <= BF_RPC_DEV_REMOTE_STATUS))
    return bf__rpc_dispatch_remote_desk(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone,
                                        pvUser);
  return bf__rpc_dispatch_tool_cluster(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone,
                                       pvUser);
}

/* ======================== 集中路由分发（权限 + 0x04 敏感帧硬守卫） ======================== */

int bf_api_local_rpc_dispatch_async(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                    dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                    dm_in size_t uReqLen, dm_in bf_api_rpc_done_cb pfDone,
                                    dm_io void *pvUser)
{
  const bf_rpc_meta_st *pstMeta = NULL;
  if (DM_FALSE == g_stLocalRpc.bInited)
  {
    bool_t bSw = bf__rpc_session_is_switching();
    int iStErr = bSw ? BF_SEC_E_ACCOUNT_SWITCHING : DM_LINK_ERR_STATE;
    bf__rpc_emit_err(pfDone, pvUser, iStErr,
                     bSw ? "account switch in progress" : "rpc server not initialized");
    return iStErr;
  }
  pstMeta = bf_api_local_rpc_find(u32LinkID);
  if (NULL == pstMeta)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_LINK_ERR_NOT_FOUND, "rpc not registered");
    return DM_LINK_ERR_NOT_FOUND;
  }
  if ((DM_TRUE == bf__rpc_session_is_switching()) && (BF_RPC_DM_PING != u32LinkID) &&
      (BF_RPC_DEV_ACCOUNT_LIST != u32LinkID) && (BF_RPC_DEV_CLUSTER_STATUS != u32LinkID))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_SEC_E_ACCOUNT_SWITCHING, "account switch in progress");
    return BF_SEC_E_ACCOUNT_SWITCHING;
  }
  {
    size_t uMaxReq = (size_t)pstMeta->u32MaxReqBytes;
    if ((0u != (u32Role & DM_ROLE_PEER)) && (BF_RPC_TOOL_FILE_PREVIEW_TOKEN == u32LinkID))
      uMaxReq = 786432u;
    if ((uReqLen > uMaxReq) || ((0u != (u32Role & DM_ROLE_PEER)) &&
                                (BF_RPC_VOICE_ASR_TRANSCRIBE == u32LinkID) && (uReqLen > 1048576u)))
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_OVERFLOW, "request exceeds max_req_bytes");
      return DM_OVERFLOW;
    }
  }

  /* 角色单比特与位图强校验 + AUD-15 / 附加目录 / 全局规则写入 MOBILE 硬拦截 */
  if ((DM_FALSE == bf__rpc_role_is_valid_single(u32Role)) ||
      (0u == (u32Role & pstMeta->u32RolesMask)) ||
      ((0u != (u32Role & DM_ROLE_MOBILE)) &&
       ((BF_RPC_TOOL_CU_LEASE_RELEASE == u32LinkID) ||
        (BF_RPC_CHAT_BOT_EXTRA_DIRS_SET == u32LinkID) || (BF_RPC_AGENT_RULES_SET == u32LinkID))))
  {
    bf_dfx_ctx_st stDfx;
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "RPC_ROLE_DENY";
    stDfx.i32Rc = DM_PERM;
    BF_DFX_WARN_RL(&s_stRpcRoleDenyRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                   "role=%s(%u) link_id=%u name=%s", bf__rpc_role_label(u32Role), (unsigned)u32Role,
                   (unsigned)u32LinkID, pstMeta->pcName);
    bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "role not permitted for this rpc");
    return DM_PERM;
  }

  /* 11 项敏感 RPC 集中守卫：缺 DM_FRAME_F_SENSITIVE(0x04) 立即拒收 */
  if (DM_TRUE == bf_rpc_is_sensitive(u32LinkID))
  {
    if (0u == (u8Flags & (uint8)DM_FRAME_F_SENSITIVE))
    {
      int iSensErr = (BF_RPC_PROXY_UPSTREAM_UPSERT == u32LinkID) ? BF_PROXY_E_SENSITIVE_REQUIRED
                                                                 : BF_SEC_E_SENSITIVE_REQUIRED;
      bf__rpc_emit_err(pfDone, pvUser, iSensErr, "DM_FRAME_F_SENSITIVE (0x04) required");
      return iSensErr;
    }
    if (BF_RPC_VOICE_ASR_CONFIG_SET == u32LinkID)
    {
      return bf__rpc_dispatch_voice(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone,
                                    pvUser);
    }
    if (BF_RPC_DEV_REMOTE_SESSION_OPEN == u32LinkID)
    {
      return bf__rpc_dispatch_remote_desk(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone,
                                          pvUser);
    }
    if ((u32LinkID >= BF_RPC_DEV_ACCOUNT_ADD) && (u32LinkID <= BF_RPC_DEV_ACCOUNT_REMOVE))
    {
      return bf__rpc_dispatch_account_sens(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone,
                                           pvUser);
    }
    return bf__rpc_dispatch_sensitive(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone,
                                      pvUser);
  }

  switch (pstMeta->u16ModID)
  {
  case BF_MOD_ID_DM:
  case BF_MOD_ID_SVC_PROC:
  case BF_MOD_ID_SVC_GATE:
  case BF_MOD_ID_SVC_CATALOG:
  case BF_MOD_ID_API_MCP:
  case BF_MOD_ID_API_AGENT:
  case BF_MOD_ID_API_PROXY:
  case BF_MOD_ID_SVC_CAT_EXT:
    if (BF_RPC_CATALOG_HIDDEN_MODELS_SET == u32LinkID)
    {
      return bf__rpc_dispatch_voice(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone,
                                    pvUser);
    }
    return bf__rpc_dispatch_core(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone, pvUser);

  case BF_MOD_ID_BIZ_CHAT:
  case BF_MOD_ID_BIZ_TASK:
    if ((BF_RPC_CHAT_BOT_RETIRED_LIST == u32LinkID) ||
        (BF_RPC_CHAT_BOT_WORKER_SPAWN == u32LinkID) ||
        (BF_RPC_CHAT_BOT_WORKER_RETIRE == u32LinkID) || (BF_RPC_CHAT_BOT_WORKER_WAKE == u32LinkID))
    {
      return bf__rpc_dispatch_worker(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone,
                                     pvUser);
    }
    if ((BF_RPC_CHAT_HANDOFF_TRIGGER == u32LinkID) || (BF_RPC_CHAT_SESSION_NEW == u32LinkID))
    {
      return bf__rpc_dispatch_chat_sess(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone,
                                        pvUser);
    }
    if ((BF_RPC_CHAT_STREAM_RESUME == u32LinkID) || (BF_RPC_CHAT_HANDOFF_STATUS == u32LinkID) ||
        (BF_RPC_CHAT_REDLINE_SET == u32LinkID))
    {
      return bf__rpc_dispatch_chat_stream(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone,
                                          pvUser);
    }
    if ((BF_RPC_WORKSPACE_BOOTSTRAP_SNAPSHOT == u32LinkID) ||
        (BF_RPC_BOT_DYNAMIC_LIST == u32LinkID) || (BF_RPC_BOT_LIBRARY_LIST == u32LinkID) ||
        (BF_RPC_WORKSPACE_PROJ_GROUPS_GET == u32LinkID) ||
        (BF_RPC_WORKSPACE_PROJ_GROUPS_SET == u32LinkID))
    {
      return bf__rpc_dispatch_bootstrap(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone,
                                        pvUser);
    }
    return bf__rpc_dispatch_biz(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone, pvUser);

  case BF_MOD_ID_BIZ_TOOL:
  case BF_MOD_ID_BIZ_CLUSTER:
    return bf__rpc_route_tool_cluster(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone,
                                      pvUser);

  default:
    bf__rpc_emit_err(pfDone, pvUser, DM_UNSUPPORTED, "module dispatcher unsupported");
    return DM_UNSUPPORTED;
  }
}

int bf_api_local_rpc_dispatch_mutable(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                      dm_in uint32 u32LinkID, dm_io uint8 *pu8ReqJson,
                                      dm_in size_t uReqLen, dm_in bf_api_rpc_done_cb pfDone,
                                      dm_io void *pvUser)
{
  bool_t bSens = bf_rpc_is_sensitive(u32LinkID);
  int iRc = DM_OK;

  if ((DM_TRUE == bSens) && (0u == (u8Flags & (uint8)DM_FRAME_F_SENSITIVE)))
  {
    int iSensErr = (BF_RPC_PROXY_UPSTREAM_UPSERT == u32LinkID) ? BF_PROXY_E_SENSITIVE_REQUIRED
                                                               : BF_SEC_E_SENSITIVE_REQUIRED;
    if ((NULL != pu8ReqJson) && (uReqLen > 0u))
    {
      dm_crypto_zero(pu8ReqJson, uReqLen);
    }
    bf__rpc_emit_err(pfDone, pvUser, iSensErr, "DM_FRAME_F_SENSITIVE (0x04) required");
    return iSensErr;
  }
  iRc = bf_api_local_rpc_dispatch_async(u32Role, u8Flags, u32LinkID, (const char *)pu8ReqJson,
                                        uReqLen, pfDone, pvUser);
  if (((DM_TRUE == bSens) || (0u != (u8Flags & (uint8)DM_FRAME_F_SENSITIVE))) &&
      (NULL != pu8ReqJson) && (uReqLen > 0u))
  {
    dm_crypto_zero(pu8ReqJson, uReqLen);
  }
  return iRc;
}

/* ======================== 同步直调封装（单测与进程内直连） ======================== */

typedef struct bf__sync_wait
{
  bool_t bDone;
  int iRc;
  char *pcJson;
  size_t uLen;
} bf__sync_wait_st;

static void bf__on_sync_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                             dm_io void *pvUser)
{
  bf__sync_wait_st *pstW = (bf__sync_wait_st *)pvUser;
  pstW->iRc = iRc;
  if ((NULL != pcRespJson) && (uRespLen > 0u))
  {
    pstW->pcJson = (char *)dm_malloc_tag(uRespLen + 1u, BF_RPC_MEM_TAG);
    if (NULL != pstW->pcJson)
    {
      memcpy(pstW->pcJson, pcRespJson, uRespLen);
      pstW->pcJson[uRespLen] = '\0';
      pstW->uLen = uRespLen;
    }
  }
  pstW->bDone = DM_TRUE;
}

int bf_api_local_rpc_dispatch(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                              dm_in const char *pcReqJson, dm_in size_t uReqLen,
                              dm_out bf_api_rpc_resp_st *pstRespOut)
{
  bf__sync_wait_st stWait;
  int iRc = DM_OK;
  uint32 u32Guard = 0u;

  memset(&stWait, 0, sizeof(stWait));
  if (NULL != pstRespOut)
  {
    memset(pstRespOut, 0, sizeof(*pstRespOut));
  }

  iRc = bf_api_local_rpc_dispatch_async(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen,
                                        bf__on_sync_done, &stWait);
  while ((DM_FALSE == stWait.bDone) && (u32Guard < 4096u))
  {
    int iAlive = dm_run(dm_default_loop(), DM_RUN_ONCE);
    u32Guard++;
    if ((0 == iAlive) && (DM_FALSE == stWait.bDone))
    {
      break;
    }
  }

  if (DM_FALSE == stWait.bDone)
  {
    stWait.iRc = (DM_OK != iRc) ? iRc : DM_TIMEOUT;
  }

  if (NULL != pstRespOut)
  {
    pstRespOut->iCode = stWait.iRc;
    pstRespOut->pcJson = stWait.pcJson;
    pstRespOut->uLen = stWait.uLen;
  }
  else if (NULL != stWait.pcJson)
  {
    dm_free_tag(stWait.pcJson);
  }
  return stWait.iRc;
}

void bf_api_local_rpc_resp_free(dm_io bf_api_rpc_resp_st *pstResp)
{
  if (NULL == pstResp)
  {
    return;
  }
  if (NULL != pstResp->pcJson)
  {
    dm_free_tag(pstResp->pcJson);
    pstResp->pcJson = NULL;
  }
  pstResp->uLen = 0u;
  pstResp->iCode = DM_OK;
}
