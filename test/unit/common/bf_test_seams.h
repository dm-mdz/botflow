/**
 ******************************************************************************
 * @file    bf_test_seams.h
 * @brief   单元测试白盒入口声明集合（仅限 test/unit/ 包含，降低 BF-ARCH-16 公开头 test_only
 * 孤儿数）。
 ******************************************************************************
 */
#ifndef BF_TEST_SEAMS_H
#define BF_TEST_SEAMS_H

#include "api/agent_acp/bf_api_acp.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/task/bf_biz_task.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/usage/bf_svc_usage_ext.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* api/agent_acp */
int bf_acp_exec_compact(dm_in uint32 u32SlotID, dm_in int64 i64TurnID, dm_out char *pcModeOut,
                        dm_in size_t uModeCap);

/* api/local_rpc */
int bf_api_local_rpc_register_ext(dm_in uint32 u32ModID, dm_in bf_api_rpc_ext_fn pfHandler,
                                  dm_io void *pvUser);
int bf_api_local_rpc_dispatch_mutable(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                      dm_in uint32 u32LinkID, dm_io uint8 *pu8ReqJson,
                                      dm_in size_t uReqLen, dm_in bf_api_rpc_done_cb pfDone,
                                      dm_io void *pvUser);
int bf_api_local_rpc_dispatch(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                              dm_in const char *pcReqJson, dm_in size_t uReqLen,
                              dm_out bf_api_rpc_resp_st *pstRespOut);
void bf_api_local_rpc_resp_free(dm_io bf_api_rpc_resp_st *pstResp);

/* biz/chat */
void bf_biz_chat_set_queue_limit(dm_in uint32 u32MaxPerConv);
int bf_chat_compact_hook_set(dm_in const bf_chat_compact_hook_cfg_st *pstCfg);
int bf_chat_compact_hook_get(dm_out bf_chat_compact_hook_cfg_st *pstOut);
int bf_chat_unread_list(dm_in int64 i64BotID, dm_in bool_t bOnlyPending,
                        dm_in bf_chat_unread_cb pfDone, dm_io void *pvUser);

/* biz/task */
int bf_task_batch_get(dm_in int64 i64BatchID, dm_in bf_task_batch_get_cb pfDone,
                      dm_io void *pvUser);

/* biz/tool */
int bf_biz_tool_git_diff(dm_in const char *pcWorkDir, dm_in const char *pcRelPathOpt,
                         dm_out char **ppcDiffOut, dm_out size_t *puLenOut);
int bf_biz_tool_attach_dir_register_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                       dm_in const char *pcAttachDir);

/* biz/workspace */
int bf_ws_ui_pref_set(dm_in const char *pcProjUID, dm_in const char *pcHomeModulesJson,
                      dm_in bf_ws_ui_pref_cb pfDone, dm_io void *pvUser);

/* svc/sched */
uint32 sched_active_count(dm_in bf_sched_scope_et eScope);

/* svc/sec */
int gate_vault_seal_envelope(dm_in const char *pcTicketID, dm_in const char *pcTargetPubHex,
                             dm_in const char *pcSecretJson, dm_in size_t uSecretLen,
                             dm_out char *pcEnvJsonOut, dm_in size_t uEnvCap);
bf_sec_vault_backend_et gate_vault_backend_mode(void);
int gate_vault_isolated_path(dm_out char *pcOut, dm_in size_t uCap);

/* svc/sync */
void sync_set_clock_offset_ms(dm_in int64 i64OffsetMs);
void sync_get_stats(dm_out bf_sync_stats_st *pstOut);

/* svc/usage & catalog */
int catalog_perm_mode_check(dm_in const char *pcVendor, dm_in const char *pcModeID,
                            dm_out bool_t *pbSkipPerms);

#ifdef __cplusplus
}
#endif

#endif /* BF_TEST_SEAMS_H */
