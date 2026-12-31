/**
 ******************************************************************************
 * @file    bf_api_mcp_priv.h
 * @brief   mcp_server 模块内部数据结构与跨文件辅助声明（严禁跨模块引用）。
 ******************************************************************************
 */
#ifndef BF_API_MCP_PRIV_H
#define BF_API_MCP_PRIV_H

#include "bf_api_mcp.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_common_util.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/json.h>
#include <dm/link_http.h>
#include <dm/log.h>
#include <dm/mem.h>

#define BF_MCP_RATE_SLOTS 256u
#define BF_MCP_ID_STR_CAP 64u

typedef struct bf_mcp_rate_slot
{
  bool_t bUsed;
  int64 i64BotID;
  uint64 u64WindowStartMs;
  uint32 u32Count;
} bf_mcp_rate_slot_st;

typedef struct bf_mcp_sse_slot
{
  bool_t bUsed;
  dm_conn_id_t u64ConnID;
  int64 i64ProjID;
  int64 i64BotID;
} bf_mcp_sse_slot_st;

typedef struct bf_mcp_call_ctx
{
  dm_conn_id_t u64ConnID;
  int64 i64ProjID;
  int64 i64BotID;
  bool_t bIsManager;
  bf_mcp_tier_et eCallerTier; /* 0=worker, 1=foreman, 2=director (Tier-1 manager_bot_id) */
  uint32 u32VaultFillMask;    /* BF-715: 0=none, 1=term, 2=browser, 3=all */
  bool_t bAcceptSse;
  char acBotName[128];
  char acRpcIDRaw[BF_MCP_ID_STR_CAP]; /* 已格式化好的 JSON id 字面量（如 "1" / "\"abc\"" / "null"）
                                       */
  const char *pcMethod;
  const char *pcToolName;
  uint64 u64StartMonoMs;
  const char *pcRawBody;
  size_t uRawBodyLen;
} bf_mcp_call_ctx_st;

static inline bf_mcp_tier_et bf_mcp_caller_tier(dm_in const bf_mcp_call_ctx_st *pstCtx)
{
  if (NULL == pstCtx)
  {
    return BF_MCP_TIER_WORKER;
  }
  if ((BF_MCP_TIER_WORKER == pstCtx->eCallerTier) && (DM_TRUE == pstCtx->bIsManager))
  {
    return BF_MCP_TIER_DIRECTOR;
  }
  return pstCtx->eCallerTier;
}

static inline bool_t bf_mcp_tier_at_least(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                          dm_in bf_mcp_tier_et eMinTier)
{
  return (bf_mcp_caller_tier(pstCtx) >= eMinTier) ? DM_TRUE : DM_FALSE;
}

static inline const char *bf_mcp_tier_required_str(dm_in bf_mcp_tier_et eMinTier)
{
  switch (eMinTier)
  {
  case BF_MCP_TIER_DIRECTOR:
    return "director";
  case BF_MCP_TIER_FOREMAN:
    return "foreman";
  case BF_MCP_TIER_WORKER:
  default:
    return "all";
  }
}

typedef struct bf_mcp_srv
{
  bool_t bRunning;
  bool_t bRouteRegistered;
  uint16 u16Port;
  uint32 u32RateLimitPerSec;
  bf_api_mcp_opt_st stOpt;
  bf_mcp_rate_slot_st astRates[BF_MCP_RATE_SLOTS];
  bf_mcp_sse_slot_st astSse[BF_MCP_SSE_MAX_CONNS];
} bf_mcp_srv_st;

extern bf_mcp_srv_st g_stMcpSrv;
extern const bf_mcp_tool_meta_st g_astMcpBuiltinTools[BF_MCP_BUILTIN_TOOL_COUNT];

/* 字符串、动态 JSON 构建与统一 HTTP/JSON-RPC 响应（bf_api_mcp.c） */
uint64 bf_mcp__now_mono_ms(void);
int bf_mcp__sb_append(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                      dm_in const char *pcData, dm_in size_t uDataLen);
int bf_mcp__sb_append_cstr(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                           dm_in const char *pcStr);
int bf_mcp__sb_append_json_str(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                               dm_in const char *pcStr);

void bf_mcp__reply_rpc_ok(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcRpcIDRaw,
                          dm_in const char *pcResultJson);
void bf_mcp__reply_tool_ok(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcRpcIDRaw,
                           dm_in const char *pcDataJson);
void bf_mcp__reply_rpc_err(dm_in dm_conn_id_t u64ConnID, dm_in int iHttpStatus,
                           dm_in const char *pcRpcIDRaw, dm_in int iErrCode,
                           dm_in const char *pcMsg);
void bf_mcp__reply_rpc_err_data(dm_in dm_conn_id_t u64ConnID, dm_in int iHttpStatus,
                                dm_in const char *pcRpcIDRaw, dm_in int iErrCode,
                                dm_in const char *pcMsg, dm_in const char *pcDataJson);
int bf_mcp__http_status_for_err(dm_in int iErrCode);
void bf_mcp__set_active_dfx(dm_in int64 i64BotID, dm_in const char *pcMethod,
                            dm_in const char *pcToolName, dm_in uint64 u64StartMonoMs);
void bf_mcp__clear_active_dfx(void);
void bf_mcp__log_tool_done(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                           dm_in const char *pcToolName, dm_in uint64 u64StartMonoMs,
                           dm_in bool_t bWriteOp);
bool_t bf_mcp__is_director_bot(dm_in int64 i64ProjID, dm_in int64 i64BotID);

/* 工具路由分发（bf_api_mcp_tools.c / bf_api_mcp_tier_perm.c / bf_api_mcp_chat.c / bf_api_mcp_b4.c）
 */
void bf_mcp__resolve_tier_and_dispatch_tool(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                            dm_in const char *pcToolName,
                                            dm_in const dm_json_val_t *pstRoot);
void bf_mcp__resolve_tier_and_list_tools(dm_in const bf_mcp_call_ctx_st *pstCtx);
void bf_mcp__registry_reply_tools_list(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                       dm_in uint32 u32AllowMask);
bool_t bf_mcp__check_text_limit(dm_in const bf_mcp_call_ctx_st *pstCtx, dm_in const char *pcField,
                                dm_in const char *pcVal, dm_in size_t uMaxBytes);
bool_t bf_mcp__require_tier(dm_in const bf_mcp_call_ctx_st *pstCtx, dm_in bf_mcp_tier_et eMinTier,
                            dm_in const char *pcErrMsg);
bool_t bf_mcp__reject_vault_perm_arg(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                     dm_in const dm_json_val_t *pstRoot,
                                     dm_in const char *pcToolName);
void bf_mcp__audit_vault_fill(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                              dm_in const char *pcAction, dm_in const char *pcSummary,
                              dm_in const char *pcNote);
void bf_mcp__tool_sched_upsert(dm_in const bf_mcp_call_ctx_st *pstCtx,
                               dm_in const dm_json_val_t *pstRoot);
void bf_mcp__tool_sched_delete(dm_in const bf_mcp_call_ctx_st *pstCtx,
                               dm_in const dm_json_val_t *pstRoot);
void bf_mcp__dispatch_tool_call(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                dm_in const char *pcToolName, dm_in const dm_json_val_t *pstRoot);
bool_t bf_mcp__args_key_val_char(dm_in const bf_mcp_call_ctx_st *pstCtx, dm_in const char *pcKey,
                                 dm_out char *pcFirstCharOut);
void bf_mcp__tool_set_managed_devices(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                      dm_in const dm_json_val_t *pstRoot);
bool_t bf_mcp__dispatch_chat_collab(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                    dm_in const char *pcToolName,
                                    dm_in const dm_json_val_t *pstRoot);
void bf_mcp__chat_handoff_trigger(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                  dm_in const dm_json_val_t *pstRoot);
void bf_mcp__chat_redline_set(dm_in const bf_mcp_call_ctx_st *pstCtx,
                              dm_in const dm_json_val_t *pstRoot);
void bf_mcp__chat_redline_get(dm_in const bf_mcp_call_ctx_st *pstCtx,
                              dm_in const dm_json_val_t *pstRoot);
bool_t bf_mcp__dispatch_b4_m4(dm_in const bf_mcp_call_ctx_st *pstCtx, dm_in const char *pcToolName,
                              dm_in const dm_json_val_t *pstRoot);
bool_t bf_mcp__dispatch_b4_term(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                dm_in const char *pcToolName, dm_in const dm_json_val_t *pstRoot);
void bf_mcp__reply_filled_ok(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcRpcIDRaw,
                             dm_in const char *pcRefID);
void bf_mcp__b4_term_waits_clear(void);
void bf_mcp__b4_term_waits_drop_conn(dm_in dm_conn_id_t u64ConnID);
void bf_mcp__b4_term_on_todo_reply(dm_in const char *pcTodoID, dm_in const char *pcAction);
bool_t bf_mcp__dispatch_sched_bot(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                  dm_in const char *pcToolName, dm_in const dm_json_val_t *pstRoot);
void bf_mcp__sched_bot_reset(void);
void bf_mcp__term_waits_clear(void);
void bf_mcp__term_waits_drop_conn(dm_in dm_conn_id_t u64ConnID);
void bf_mcp__browser_cdp(dm_in const bf_mcp_call_ctx_st *pstCtx,
                         dm_in const dm_json_val_t *pstRoot);
void bf_mcp__browser_act(dm_in const bf_mcp_call_ctx_st *pstCtx,
                         dm_in const dm_json_val_t *pstRoot);
void bf_mcp__cdp_waits_clear(void);
void bf_mcp__cdp_waits_drop_conn(dm_in dm_conn_id_t u64ConnID);
bool_t bf_mcp__dispatch_admin_gate(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                   dm_in const char *pcToolName,
                                   dm_in const dm_json_val_t *pstRoot);
void bf_mcp__admin_gate_cleanup_all(void);
void bf_mcp__admin_gate_drop_conn(dm_in dm_conn_id_t u64ConnID);

/* 长审批按需 SSE 保活（bf_api_mcp_sse_wait.c） */
bool_t bf_mcp__sse_wait_upgrade(dm_in dm_conn_id_t u64ConnID, dm_in bool_t bAcceptSse);
bool_t bf_mcp__sse_wait_try_finish(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcJsonRpc);
void bf_mcp__sse_wait_drop_conn(dm_in dm_conn_id_t u64ConnID);
void bf_mcp__sse_wait_cleanup_all(void);
void bf_mcp__sse_wait_set_keepalive_ms(dm_in uint32 u32Ms);
uint32 bf_mcp__sse_wait_active_count(void);
bool_t bf_mcp__dispatch_worker(dm_in const bf_mcp_call_ctx_st *pstCtx, dm_in const char *pcToolName,
                               dm_in const dm_json_val_t *pstRoot);
void bf_mcp__reply_switch_resp(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcRpcIDRaw,
                               dm_in const bf_bot_exec_switch_resp_st *pstResp);
bool_t bf_mcp__try_fwd_switch_exec_device(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                          dm_in const bf_bot_exec_switch_req_st *pstReq,
                                          dm_in const char *pcMode, dm_in const char *pcBotUidOpt);
bool_t bf_mcp__try_fwd_set_managed_devices(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                           dm_in int64 i64BotID,
                                           dm_in const bf_bot_managed_item_st *pastItems,
                                           dm_in uint32 u32Count, dm_in const char *pcBotUidOpt);

/* BF-620: 输出活跃厂商冷却数组 JSON（bf_api_mcp_worker.c） */
void bf_mcp__append_vendor_cooldowns_json(dm_io char **ppcBuf, dm_io size_t *puLen,
                                          dm_io size_t *puCap);

/* ANOM-9: 从节点 task submit/accept/reject 经 Channel 2 透明转发主控（bf_api_mcp_task_fwd.c） */
bool_t bf_mcp__dispatch_task_fwd(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                 dm_in const char *pcToolName, dm_in const dm_json_val_t *pstRoot);

/* BF-616: 只读跨项目总监目录 MCP（bf_api_mcp_proj_dir.c） */
bool_t bf_mcp__dispatch_proj_dir(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                 dm_in const char *pcToolName, dm_in const dm_json_val_t *pstRoot);

/* BF-724: 全角色全项目只读聊天与会话历史 MCP（bf_api_mcp_chat_history.c） */
bool_t bf_mcp__dispatch_chat_history(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                     dm_in const char *pcToolName,
                                     dm_in const dm_json_val_t *pstRoot);

/* BF-714: botflow_chat_send 双向附件安全校验与离环 CAS 落盘（bf_api_mcp_chat_attach.c） */
#define BF_MCP_ATTACH_MAX_ITEMS 8u

typedef struct bf_mcp_attach_req_item
{
  char acPath[1024];
  char acNameHint[160];
  char acMimeHint[96];
} bf_mcp_attach_req_item_st;

typedef struct bf_mcp_attach_ingested
{
  char *pcAttachmentsJson;
  char *pcReceiptJson;
  char aacPinnedSha[BF_MCP_ATTACH_MAX_ITEMS][65];
  char aacPinnedCasPath[BF_MCP_ATTACH_MAX_ITEMS][512];
  uint32 u32PinnedCount;
  bool_t bPinsFinalized;
} bf_mcp_attach_ingested_st;

typedef void (*bf_mcp_attach_ingest_done_cb)(dm_in int iRc, dm_in const char *pcErrMsg,
                                             dm_io bf_mcp_attach_ingested_st *pstIngested,
                                             dm_io void *pvUser);

int bf_mcp__chat_attach_parse(dm_in const dm_json_val_t *pstRoot,
                              dm_out bf_mcp_attach_req_item_st astItems[BF_MCP_ATTACH_MAX_ITEMS],
                              dm_out uint32 *pu32CountOut, dm_out const char **ppcErrMsgOut);
int bf_mcp__chat_attach_ingest_async(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                     dm_in int64 i64ConvID, dm_in bool_t bCheckConvMember,
                                     dm_in const bf_mcp_attach_req_item_st *pastItems,
                                     dm_in uint32 u32Count,
                                     dm_in bf_mcp_attach_ingest_done_cb pfDone, dm_io void *pvUser);
void bf_mcp__chat_attach_finalize_pins(dm_io bf_mcp_attach_ingested_st *pstIng, dm_in int iSendRc);
void bf_mcp__chat_attach_ingested_free(dm_io bf_mcp_attach_ingested_st *pstIng);

/* BF-750 / BF-683 / BF-701: 跨机执行、密码箱代执与运行期授权卡等待桥（bf_api_mcp_exec_vault.c） */
void bf_mcp__tool_exec_remote(dm_in const bf_mcp_call_ctx_st *pstCtx,
                              dm_in const dm_json_val_t *pstRoot);
void bf_mcp__tool_sec_vault_run(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                dm_in const dm_json_val_t *pstRoot);
void bf_mcp__tool_sec_vault_request_access(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                           dm_in const dm_json_val_t *pstRoot);
void bf_mcp__vault_autofill_exec_now(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                     dm_in const char *pcRefID, dm_in const char *pcOrigin,
                                     dm_in const char *pcUrl, dm_in const char *pcSel,
                                     dm_in uint32 u32TmoMs);
void bf_mcp__vault_autofill_request_card(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                         dm_in const char *pcRefID, dm_in const char *pcOrigin,
                                         dm_in const char *pcUrl, dm_in const char *pcSel,
                                         dm_in uint32 u32TmoMs);
void bf_mcp__vault_term_secret_exec_now(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                        dm_in uint32 u32TermID, dm_in const char *pcRefID,
                                        dm_in bool_t bAppendNl);
void bf_mcp__vault_term_secret_request_card(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                            dm_in uint32 u32TermID, dm_in const char *pcRefID,
                                            dm_in bool_t bAppendNl);
void bf_mcp__fill_bot_name(dm_in const bf_mcp_call_ctx_st *pstCtx, dm_out char *pcOut,
                           dm_in size_t uCap);
void bf_mcp__exec_vault_drop_conn(dm_in dm_conn_id_t u64ConnID);
void bf_mcp__exec_vault_clear(void);

#endif /* BF_API_MCP_PRIV_H */
