/* main_hooks.c - botflow-core 全模块有序装配、卸载与最小跨层胶水 */
#define DM_LOG_MOD "bf.hooks"
#include "main_hooks.h"
#include <dm.h>
#include <dm/db.h>
#include <dm/screen.h>
#include "bf_mem_tags.h"
#include "api/agent_acp/bf_api_acp.h"
#include "api/mcp_server/bf_api_mcp.h"
#include "api/proxy/bf_api_proxy.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/blob/bf_svc_blob.h"
#include "svc/catalog/bf_catalog_gen.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/usage/bf_svc_usage.h"
#include "svc/usage/bf_svc_usage_ext.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_MH_TRY(expr)                                                                            \
  do                                                                                               \
  {                                                                                                \
    int iTryRc__ = (expr);                                                                         \
    if (DM_OK != iTryRc__)                                                                         \
      return iTryRc__;                                                                             \
  } while (0)
static uint32 g_u32SecExpireJobID = 0u;
static void bf__mh_notify_acp_env_all(void)
{
  for (uint32 u32V = 0u; u32V < BF_VENDOR_COUNT; u32V++)
  {
    char acFp[64];
    bf_proxy_compute_env_fp(g_astBfVendors[u32V].pcID, acFp, sizeof(acFp), NULL);
    (void)bf_acp_pool_on_env_changed(g_astBfVendors[u32V].pcID, acFp);
  }
}
static bool_t bf__mh_is_mgr_bot(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)pvUser;
  return bf_ws_is_manager_bot(i64ProjID, i64BotID);
}
static int bf__mh_turn_cancel(dm_in int64 i64TurnID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)pvUser;
  return bf_acp_cancel_turn_by_id(i64TurnID, i64BotID);
}
static int64 bf__mh_task_cancel_turn(dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)pvUser;
  return ((i64BotID > 0) && (DM_OK == bf_acp_cancel_turn_by_id(0, i64BotID))) ? i64BotID : 0;
}
static bool_t bf__mh_task_bot_progress(dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)pvUser;
  return bf_acp_is_bot_making_progress(i64BotID);
}
static uint32 bf__mh_worker_retire_stop(dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)pvUser;
  return bf_acp_stop_bot_slots(i64BotID);
}
static bool_t bf__mh_is_exec_dev_allowed(dm_in const char *pcDeviceID, dm_io void *pvUser)
{
  bf_cluster_node_st stNode;
  (void)pvUser;
  if ((NULL == pcDeviceID) || ('\0' == pcDeviceID[0]) ||
      (DM_OK != bf_cluster_node_get(pcDeviceID, &stNode)))
    return DM_TRUE;
  return (stNode.u32RoleTier >= BF_ROLE_TIER_LAPTOP) ? DM_TRUE : DM_FALSE;
}
static int bf__mh_sync_rpc(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                           dm_in const char *pcReq, dm_in size_t uLen,
                           dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvDoneUser,
                           dm_io void *pvExtUser)
{
  int iRc = bf_proxy_rpc_dispatch_async(u32Role, u8Flags, u32LinkID, pcReq, uLen, pfDone,
                                        pvDoneUser, pvExtUser);
  if ((DM_OK == iRc) && (BF_RPC_PROXY_UPSTREAM_TEST != u32LinkID))
    bf__mh_notify_acp_env_all();
  return iRc;
}
static int bf__mh_rpc_proxy_set(dm_in const char *pcUrl, dm_in const char *pcUser,
                                dm_in const char *pcSecretRef, dm_in bool_t bHasPass,
                                dm_in const char *pcNoProxy, dm_io void *pvUser)
{
  int iRc = bf_proxy_outbound_set_fields(pcUrl, pcUser, pcSecretRef, bHasPass, pcNoProxy);
  (void)pvUser;
  if (DM_OK == iRc)
    bf__mh_notify_acp_env_all();
  return iRc;
}
static uint16 bf__mh_acp_mcp_port(dm_io void *pvUser)
{
  (void)pvUser;
  return bf_api_mcp_port();
}
static bool_t bf__mh_has_any_active_turn(dm_io void *pvUser)
{
  int64 i64T = 0;
  (void)pvUser;
  return (bf_acp_list_active_turns(&i64T, 1u, NULL) > 0u) || bf_cluster_rturn_has_active();
}
static void bf__mh_acp_on_turn_idle(dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)pvUser;
  (void)bf_cluster_on_bot_turn_idle(i64BotID, NULL);
  if (DM_FALSE == bf__mh_has_any_active_turn(NULL))
    (void)bf_cluster_on_all_turns_idle();
}
static int bf__mh_on_remote_turn_cancel(dm_in const char *pcOriginDeviceID,
                                        dm_in int64 i64OriginTurnID, dm_in const char *pcBotUid,
                                        dm_io void *pvUser)
{
  (void)pvUser;
  return bf_acp_cancel_remote_turn(pcOriginDeviceID, i64OriginTurnID, pcBotUid);
}
static void bf__mh_acp_on_handoff(dm_in const bf_acp_handoff_ev_st *pstE, dm_io void *pvU)
{
  bf_chat_handoff_eval_in_st stEv = {.i64BotID = pstE->i64BotID,
                                     .i64ConvID = pstE->i64ConvID,
                                     .u32ContextPct = pstE->u32ContextPct,
                                     .u32CompactCount = pstE->u32CompactCount,
                                     .u64UsedTokens = pstE->u64UsedTokens,
                                     .u64ContextWindow = pstE->u64ContextWindow,
                                     .bIsIdleBoundary = DM_TRUE};
  bf_chat_handoff_eval_out_st stOut;
  (void)pvU;
  if ((DM_TRUE != pstE->bTriggerHandoff) || (DM_OK != bf_chat_handoff_evaluate(&stEv, &stOut)))
    return;
  if ((pstE->u32RedPctStreak >= 2u) && (BF_HANDOFF_ACT_PRE_COMPACT_SYNC_ADVISED == stOut.eAction))
    (void)bf_chat_handoff_evaluate(&stEv, &stOut);
  if (BF_HANDOFF_ACT_AUTO_HANDOFF == stOut.eAction)
    (void)bf_chat_handoff_trigger(
        &(bf_chat_handoff_trigger_in_st){.i64BotID = pstE->i64BotID,
                                         .i64ConvID = pstE->i64ConvID,
                                         .pcReasonOpt = pstE->acReason,
                                         .pcOldSessOpt = pstE->acOldSessID,
                                         .u64BeforeTokens = pstE->u64UsedTokens,
                                         .u64ContextWindow = pstE->u64ContextWindow},
        NULL, NULL);
}
static int bf__mh_acp_turn_finish(dm_in const bf_acp_turn_finish_req_st *pstR,
                                  dm_in bf_chat_id_cb pfDone, dm_io void *pvDone, dm_io void *pvU)
{
  bf_chat_turn_finish_in_st stIn = {pstR->i64TurnID,    pstR->i64ConvID,      pstR->i64BotID,
                                    pstR->pcReplyText,  pstR->pcThinkingText, pstR->i64ThinkingMs,
                                    pstR->pcBlocksJson, pstR->pcUsageJson,    pstR->pcStatus};
  (void)pvU;
  return bf_chat_turn_finish_v2(&stIn, pfDone, pvDone);
}
static void bf__mh_exec_remote_turn(dm_in const bf_cluster_rturn_exec_st *pstIn, dm_io void *pvUser)
{
  bf_acp_remote_turn_req_st stReq = {.stDisp = {.i64TurnID = pstIn->i64TurnID,
                                                .i64ConvID = pstIn->i64ConvID,
                                                .i64BotID = pstIn->i64BotID,
                                                .pcMergedPrompt = pstIn->pcPrompt,
                                                .pcDedupAttachJson = pstIn->pcAttachJson},
                                     .i64OriginTurnID = pstIn->i64OriginTurnID,
                                     .i64OriginConvID = pstIn->i64OriginConvID,
                                     .i64OriginBotID = pstIn->i64OriginBotID};
  (void)pvUser;
  (void)snprintf(stReq.stDisp.acExecDeviceID, sizeof(stReq.stDisp.acExecDeviceID), "%s",
                 pstIn->acExecDeviceID);
  (void)snprintf(stReq.acOriginDeviceID, sizeof(stReq.acOriginDeviceID), "%s",
                 pstIn->acOriginDeviceID);
  bf_acp_on_remote_turn_exec(&stReq);
}
static void bf__mh_on_remote_turn(dm_in const char *pcOriginDeviceID, dm_in int64 i64TurnID,
                                  dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                  dm_in const char *pcBotUid, dm_in const char *pcConvUid,
                                  dm_in const char *pcPrompt, dm_in const char *pcAttachJson,
                                  dm_io void *pvUser)
{
  (void)pvUser;
  bf_cluster_rturn_on_incoming(pcOriginDeviceID, i64TurnID, i64ConvID, i64BotID, pcBotUid,
                               pcConvUid, pcPrompt, pcAttachJson, bf__mh_exec_remote_turn, NULL);
}
static void bf__mh_todo_reply(dm_in uint32 u32ReplyLinkID, dm_in const char *pcTodoID,
                              dm_in const char *pcAction, dm_in const char *pcAnswerJson,
                              dm_io void *pvUser)
{
  (void)pvUser;
  if (BF_SEC_REPLY_LINK_ACP_PERM == u32ReplyLinkID)
    bf_acp_on_todo_reply(pcTodoID, pcAction, pcAnswerJson);
  else if ((BF_SEC_REPLY_LINK_MCP_TERM_WRITE == u32ReplyLinkID) ||
           (BF_SEC_REPLY_LINK_MCP_INTERACTION == u32ReplyLinkID))
    bf_api_mcp_on_todo_reply(pcTodoID, pcAction, pcAnswerJson);
  else if (BF_SEC_REPLY_LINK_MCP_ADMIN_OP == u32ReplyLinkID)
    bf_api_mcp_on_admin_op_reply(pcTodoID, pcAction, pcAnswerJson);
}
static int bf__mh_sec_sync_notify(dm_in const char *pcEntityType, dm_in const char *pcUid,
                                  dm_in const char *pcJsonOpt, dm_io void *pvUser)
{
  (void)pvUser;
  return sync_notify_change(pcEntityType, pcUid, pcJsonOpt);
}
static void bf__mh_on_sec_expire_fire(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  dm_timeval64_st stTv;
  (void)pstCtx;
  (void)pvUser;
  (void)gate_todo_expire_sweep((0 == dm_gettimeofday(&stTv))
                                   ? ((int64)stTv.tv_sec * 1000LL + (int64)(stTv.tv_usec / 1000))
                                   : 0);
}
static int bf_main_sec_init(dm_in const char *pcDataDir, dm_in const char *pcDevID)
{
  BF_MH_TRY(bf_svc_sec_init(&(bf_svc_sec_hooks_st){.pcDataDir = pcDataDir,
                                                   .bIsolatedSecrets = DM_TRUE,
                                                   .pfSyncNotify = bf__mh_sec_sync_notify,
                                                   .pfTodoReply = bf__mh_todo_reply}));
  bf_svc_sec_set_local_device_id(pcDevID);
  (void)sched_schedule(&(bf_sched_job_req_st){.pcKey = "gate.todo.expire",
                                              .eScope = BF_SCHED_SCOPE_LOCAL_ONLY,
                                              .u32DelayMs = 1000u,
                                              .u32RepeatMs = BF_SEC_EXPIRE_SWEEP_MS,
                                              .pfCb = bf__mh_on_sec_expire_fire},
                       &g_u32SecExpireJobID);
  return DM_OK;
}
int bf_main_modules_init(dm_in const bf_main_cfg_st *pstCfg)
{
  bf_biz_workspace_hooks_st stWs = {.pcLocalDeviceID = pstCfg->pcDevID,
                                    .pcLocalOs = dm_os_platform_tag(),
                                    .pcBackupDir = pstCfg->pcDataDir};
  bf_biz_chat_hooks_st stChat = {.pcLocalDeviceID = pstCfg->pcDevID,
                                 .pfOnDispatch = bf_acp_on_chat_dispatch,
                                 .pfListLiveTurns = bf_acp_list_active_turns,
                                 .pfOnSessionReset = bf_acp_reset_conv_context,
                                 .pfOnHandoffReset = bf_acp_drain_conv_for_handoff,
                                 .pfCanSteer = bf_acp_can_steer_bot,
                                 .pfFlushPartial = bf_acp_flush_partial_for_steer,
                                 .pfOnSteer = bf_acp_on_chat_steer,
                                 .pfOnInterruptAndSend = bf_acp_arm_preempt_for_human,
                                 .pfOnWorkerRetireStop = bf__mh_worker_retire_stop,
                                 .pfOnWorkerForceCancelTurn = bf__mh_task_cancel_turn,
                                 .pfIsExecDeviceAllowed = bf__mh_is_exec_dev_allowed};
  bf_biz_cluster_opt_st stCl = {.pcLocalDeviceID = pstCfg->pcDevID,
                                .pcLocalName = pstCfg->pcDevName,
                                .pcLocalOs = dm_os_platform_tag(),
                                .pcLocalFormFactor = "desktop",
                                .u32LocalRoleTier = pstCfg->u32RoleTier,
                                .pcLocalHarnessesJson = "[]",
                                .eInitialRole = BF_CROLE_PRIMARY,
                                .pfHasAnyActiveTurn = bf__mh_has_any_active_turn};
  bf_api_acp_hooks_st stAcp = {.pfGetOutboundProxy = bf_proxy_resolve_acp_env,
                               .pfGetApiRelay = bf_proxy_resolve_api_relay,
                               .pfGetEnvFp = bf_proxy_compute_env_fp,
                               .pfGetMcpPort = bf__mh_acp_mcp_port,
                               .pfOnBotTurnIdle = bf__mh_acp_on_turn_idle,
                               .pfRemoteDispatch = bf_cluster_rturn_dispatch,
                               .pfRemoteFinish = bf_cluster_rturn_finish,
                               .pfRemoteStream = bf_cluster_rturn_stream,
                               .pfRemoteCancel = bf_cluster_rturn_cancel,
                               .pfRemoteCancelAsync = bf_cluster_rturn_cancel_async,
                               .pfRemoteSteer = bf_cluster_rturn_steer,
                               .pfOnHandoffBoundary = bf__mh_acp_on_handoff,
                               .pfTurnFinish = bf__mh_acp_turn_finish,
                               .bDispatchToBiz = DM_TRUE,
                               .bRecordUsageToM6 = DM_TRUE,
                               .pcDataDir = pstCfg->pcDataDir};
  bf_api_mcp_opt_st stMcp = {.u16Port = 0u,
                             .bPreserveHttpConfig = DM_TRUE,
                             .pfIsManagerBot = bf__mh_is_mgr_bot,
                             .pfBrowserAutofill = bf_api_local_rpc_browser_autofill,
                             .pfBrowserCdp = bf_api_local_rpc_browser_cdp};
  bf_api_local_rpc_opt_st stRpc = {.pcLocalHost = pstCfg->pcBindHost,
                                   .pcTcpHost = pstCfg->pcBindHost,
                                   .pcIpcPath = pstCfg->pcIpcPath,
                                   .u16TcpPort = pstCfg->u16TcpPort,
                                   .u16HttpPort = pstCfg->u16HttpPort,
                                   .pcLocalDeviceID = pstCfg->pcDevID,
                                   .pcAuthToken =
                                       pstCfg->pcAuthEnv ? getenv(pstCfg->pcAuthEnv) : NULL,
                                   .pcLogFilePath = pstCfg->pcLogFilePath,
                                   .pcDataDir = pstCfg->pcDataDir,
                                   .pfProxyDispatch = bf__mh_sync_rpc,
                                   .pfAcpDispatch = bf_acp_rpc_dispatch,
                                   .pfMcpDispatch = bf_mcp_rpc_dispatch,
                                   .pfOnShutdown = pstCfg->pfOnShutdown,
                                   .pfOnTurnCancel = bf__mh_turn_cancel,
                                   .pfOnRemoteTurnCancel = bf__mh_on_remote_turn_cancel,
                                   .pfOnRemoteTurnSteer = bf_acp_steer_remote_turn,
                                   .pfOnRemoteTurnDispatch = bf__mh_on_remote_turn,
                                   .pfOutboundProxyGet = bf_proxy_outbound_get_fields,
                                   .pfOutboundProxySet = bf__mh_rpc_proxy_set,
                                   .pfGetActiveStream = bf_acp_active_stream_snapshot,
                                   .pfOnRemoteStreamEv = bf_acp_on_remote_stream_ev,
                                   .pfOnModelReprobe = bf_acp_probe_vendor_models_force,
                                   .pfOnConnClose = bf_api_mcp_on_conn_close};

  bf_ws_wire_default_hooks(&stWs);
  bf_chat_wire_default_hooks(&stChat);
  bf_cluster_wire_default_opt(&stCl);
  BF_MH_TRY(bf_svc_proc_init(NULL));
  BF_MH_TRY(bf_svc_sched_init(DM_TRUE, 1u));
  BF_MH_TRY(bf_svc_push_init(NULL));
  BF_MH_TRY(bf_svc_sync_init(&(bf_svc_sync_opt_st){.pcLocalDeviceID = pstCfg->pcDevID,
                                                   .u32DebounceMs = BF_SYNC_DEBOUNCE_DEFAULT_MS,
                                                   .pfOnApplied = bf_cluster_on_sync_applied}));
  BF_MH_TRY(bf_main_sec_init(pstCfg->pcDataDir, pstCfg->pcDevID));
  BF_MH_TRY(bf_svc_usage_init(NULL));
  bf_cluster_wire_usage_sync();
  usage_quota_set_proxy_provider(bf_proxy_usage_cfg_get, NULL);
  BF_MH_TRY(bf_svc_blob_init(&(bf_svc_blob_opt_st){.pcDataDir = pstCfg->pcDataDir}));
  BF_MH_TRY(bf_biz_workspace_init(&stWs));
  BF_MH_TRY(bf_biz_chat_init(&stChat));
  BF_MH_TRY(bf_biz_task_init_with_defaults(bf__mh_task_cancel_turn, NULL));
  bf_task_set_bot_progress_hook(bf__mh_task_bot_progress, NULL);
  BF_MH_TRY(
      bf_biz_tool_init(&(bf_biz_tool_opt_st){.pcDataDir = pstCfg->pcDataDir,
                                             .pfGetHumanIdleMs = bf_biz_tool_cua_default_idle_ms,
                                             .pfExecCua = bf_biz_tool_cua_default_exec}));
  BF_MH_TRY(bf_biz_tool_migrate_db(dm_db_init_handle()));
  bf_cluster_lan_set_http_port(pstCfg->u16HttpPort);
  BF_MH_TRY(bf_biz_cluster_init(&stCl));
  BF_MH_TRY(
      bf_cluster_sync_transport_start(pstCfg->u16HttpPort, bf_api_local_rpc_on_peer_req, NULL));
  BF_MH_TRY(bf_api_acp_init(&stAcp));
  BF_MH_TRY(bf_api_proxy_init(&(bf_proxy_hooks_st){.bForwardUsageToM6 = DM_TRUE}));
  BF_MH_TRY(bf_api_local_rpc_init(&stRpc));
  int iMcpRc = bf_api_mcp_start(&stMcp);
  if (DM_OK == iMcpRc)
    bf_chat_boot_resume_schedule();
  return iMcpRc;
}

void bf_main_modules_fini(void)
{
  bf_chat_boot_resume_cancel();
  bf_api_mcp_stop();
  bf_api_local_rpc_fini();
  bf_api_proxy_fini();
  bf_api_acp_fini();
  bf_cluster_sync_transport_stop();
  bf_biz_cluster_fini();
  bf_biz_tool_fini();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_blob_fini();
  bf_svc_usage_fini();
  if (0u != g_u32SecExpireJobID)
    (void)sched_cancel(g_u32SecExpireJobID);
  g_u32SecExpireJobID = 0u;
  bf_svc_sec_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  bf_svc_proc_fini();
}
