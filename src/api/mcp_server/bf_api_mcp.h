/**
 ******************************************************************************
 * @file    bf_api_mcp.h
 * @brief   L4 本地 MCP 服务（Streamable HTTP POST /mcp + SSE GET /mcp）公开契约。
 *          - 基于 DM dm/link_http.h 仅监听本机回环（bLocalhostOnly=DM_TRUE）；
 *          - 严格校验 M4 签发的一次性 Bot Bearer Token（-204001）、JSON/入参（-204002）、
 *            manager_only 与全局记忆越权（-204003）、单 Bot 速率限制（-204004）；
 *          - 完整内置 43 项 MCP 工具注册表 + botflow_cluster_nodes / botflow_tool_exec 路由，
 *            全部调用 B1~B5 / M4 公开 C API，零直接 SQL 写表。
 ******************************************************************************
 */
#ifndef BF_API_MCP_H
#define BF_API_MCP_H

#include "api/local_rpc/bf_rpc_gen.h"

#include <dm/errno.h>
#include <dm/link.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ========================================================================== */
/* 常量与工具权限级别（对齐 05 册 §3.3）                                       */
/* ========================================================================== */

#define BF_MCP_BUILTIN_TOOL_COUNT 54u
#define BF_MCP_DEFAULT_RATE_LIMIT_PER_SEC 60u
#define BF_MCP_SSE_MAX_CONNS 128u
#define BF_MCP_PATH_DEFAULT "/mcp"
#define BF_MCP_CHAT_SEND_MAX_BYTES 65536u

#define BF_MCP_RM_CORE (1u << 0u)
#define BF_MCP_RM_QA_UI (1u << 1u)
#define BF_MCP_RM_FOREMAN (1u << 2u)
#define BF_MCP_RM_DIRECTOR (1u << 3u)
#define BF_MCP_RM_ADMIN (1u << 4u)
#define BF_MCP_RM_TERM (1u << 5u)
#define BF_MCP_RM_VAULT_TERM (1u << 6u)
#define BF_MCP_RM_VAULT_BROWSER (1u << 7u)
#define BF_MCP_RM_VAULT (BF_MCP_RM_VAULT_TERM | BF_MCP_RM_VAULT_BROWSER)
#define BF_MCP_RM_BROWSER (1u << 8u)    /* Train 2-0A: browser tools */
#define BF_MCP_RM_VAULT_RUN (1u << 9u)  /* Train 2-2B: vault_run/autofill/term_write_secret */
#define BF_MCP_RM_TOOL_EXEC (1u << 10u) /* Train 2-2B: dynamic on 6428/6429 managed_count > 0 */

typedef enum bf_mcp_perm_level
{
  BF_MCP_PERM_READONLY = 0,
  BF_MCP_PERM_COLLAB = 1,
  BF_MCP_PERM_EXT_MUTATE = 2,
  BF_MCP_PERM_HUMAN_INTERVENE = 3
} bf_mcp_perm_level_et;

typedef enum bf_mcp_tier
{
  BF_MCP_TIER_WORKER = 0,
  BF_MCP_TIER_FOREMAN = 1,
  BF_MCP_TIER_DIRECTOR = 2
} bf_mcp_tier_et;

typedef struct bf_mcp_tool_meta
{
  const char *pcName;
  bf_mcp_perm_level_et ePermLevel;
  bool_t bManagerOnly;
  bf_mcp_tier_et eMinTier;
  const char *pcOwnerMod;
  const char *pcDescription;
  const char *pcInputSchemaJson;
  uint32 u32RoleMask;
} bf_mcp_tool_meta_st;

/* ========================================================================== */
/* 服务初始化选项与解耦钩子                                                    */
/* ========================================================================== */

typedef bool_t (*bf_mcp_is_manager_fn)(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                       dm_io void *pvUser);
typedef bool_t (*bf_mcp_is_foreman_fn)(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                       dm_io void *pvUser);
typedef int (*bf_mcp_on_exec_switched_fn)(dm_in int64 i64BotID, dm_in const char *pcNewDeviceID,
                                          dm_in int64 i64NewBindEpoch,
                                          dm_in uint32 u32DispatchedQueued, dm_io void *pvUser);
typedef uint64 (*bf_mcp_mono_ms_fn)(dm_io void *pvUser);
typedef void (*bf_mcp_rpc_done_cb)(dm_in int iRc, dm_in const char *pcRespJson,
                                   dm_in size_t uRespLen, dm_io void *pvUser);
typedef int (*bf_mcp_browser_autofill_fn)(dm_in int64 i64ProjID, dm_in const char *pcExpOrigin,
                                          dm_in const char *pcTargetUrlOpt,
                                          dm_in const char *pcSelectorOpt,
                                          dm_in const char *pcRefID, dm_in uint32 u32TimeoutMs,
                                          dm_in bf_mcp_rpc_done_cb pfDone, dm_io void *pvDoneUser,
                                          dm_io void *pvUser);
typedef int (*bf_mcp_browser_cdp_fn)(dm_in int64 i64ProjID, dm_in const char *pcMethod,
                                     dm_in const char *pcUrlOpt, dm_in const char *pcParamsJsonOpt,
                                     dm_in uint32 u32TimeoutMs, dm_in bf_mcp_rpc_done_cb pfDone,
                                     dm_io void *pvDoneUser, dm_io void *pvUser);
typedef int (*bf_mcp_browser_cdp_ex_fn)(dm_in int64 i64ProjID, dm_in int64 i64BotIdOpt,
                                        dm_in const char *pcMethod, dm_in const char *pcUrlOpt,
                                        dm_in const char *pcPeerIdOpt, dm_in const char *pcTabIdOpt,
                                        dm_in const char *pcParamsJsonOpt,
                                        dm_in uint32 u32TimeoutMs, dm_in bf_mcp_rpc_done_cb pfDone,
                                        dm_io void *pvDoneUser, dm_io void *pvUser);
typedef int (*bf_mcp_browser_act_fn)(dm_in int64 i64ProjID, dm_in int64 i64BotIdOpt,
                                     dm_in const char *pcAction, dm_in const char *pcUrlOpt,
                                     dm_in const char *pcPeerIdOpt, dm_in const char *pcTabIdOpt,
                                     dm_in const char *pcParamsJsonOpt, dm_in uint32 u32TimeoutMs,
                                     dm_in bf_mcp_rpc_done_cb pfDone, dm_io void *pvDoneUser,
                                     dm_io void *pvUser);
typedef int (*bf_mcp_semantic_judge_fn)(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                        dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                        dm_in size_t uReqLen, dm_in bf_mcp_rpc_done_cb pfDone,
                                        dm_io void *pvDoneUser, dm_io void *pvExtUser);

typedef struct bf_api_mcp_opt
{
  uint16 u16Port;             /* 绑定 127.0.0.1:<u16Port>（0 = 自动分配回环端口） */
  uint32 u32RateLimitPerSec;  /* 0 = 默认 60 req/s/bot */
  bool_t bSkipListen;         /* DM_TRUE=仅初始化路由不重复 listen（可选） */
  bool_t bPreserveHttpConfig; /* DM_TRUE=不覆盖已有 dm_http_config_set（与 local_rpc 共存） */
  bf_mcp_is_manager_fn pfIsManagerBot;
  bf_mcp_is_foreman_fn pfIsForemanBot;
  bf_mcp_on_exec_switched_fn pfOnExecSwitched;
  bf_mcp_browser_autofill_fn pfBrowserAutofill;
  bf_mcp_browser_cdp_fn pfBrowserCdp;
  bf_mcp_browser_cdp_ex_fn pfBrowserCdpEx;
  bf_mcp_browser_act_fn pfBrowserAct;
  bf_mcp_semantic_judge_fn pfSemanticJudge;
  bf_mcp_mono_ms_fn pfNowMonoMs; /* 可选测试可控单调时钟 */
  void *pvUser;
} bf_api_mcp_opt_st;

/* ========================================================================== */
/* 公开 API                                                                   */
/* ========================================================================== */

int bf_api_mcp_start(dm_in const bf_api_mcp_opt_st *pstOpt);
void bf_api_mcp_stop(void);
bool_t bf_api_mcp_is_running(void);
uint16 bf_api_mcp_port(void);

/* 列出 48 项内置 MCP 工具元数据（供 mcp.tools.list 5124 与单测核验） */
int bf_mcp_tools_list(dm_out bf_mcp_tool_meta_st *pastOut, dm_in uint32 u32Cap,
                      dm_out uint32 *pu32Count);

/* L4 Local RPC 扩展分发回调（mcp.tools.list 5124） */
int bf_mcp_rpc_dispatch(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                        dm_in const char *pcReqJson, dm_in size_t uReqLen,
                        dm_in bf_mcp_rpc_done_cb pfDone, dm_io void *pvDoneUser,
                        dm_io void *pvExtUser);

/* 向所有活跃 SSE /mcp 订阅端广播事件 */
uint32 bf_api_mcp_sse_broadcast(dm_in const char *pcEvent, dm_in const char *pcData);

/* 回收已断连 SSE 槽位并返回当前活跃 SSE 连接数 */
uint32 bf_api_mcp_sse_active_count(void);

/* 连接关闭通知（供外部连接回调主动回收 SSE 槽位） */
void bf_api_mcp_on_conn_close(dm_in dm_conn_id_t u64ConnID);

/* M4 审批待办结果回执（唤醒挂起的 botflow_tool_term_write 等高危工具调用） */
void bf_api_mcp_on_todo_reply(dm_in const char *pcTodoID, dm_in const char *pcAction,
                              dm_in const char *pcAnswerJson);

/* M4 高危管理工具强人审待办结果回执（BF-562：conv_dissolve / bot_delete / proj_create） */
void bf_api_mcp_on_admin_op_reply(dm_in const char *pcTodoID, dm_in const char *pcAction,
                                  dm_in const char *pcAnswerJson);

#ifdef __cplusplus
}
#endif

#endif /* BF_API_MCP_H */
