/* main_hooks.c - botflow-core 全模块有序装配、卸载与最小跨层胶水 */
#define DM_LOG_MOD "bf.hooks"
#include "main_hooks.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define BF_MH_TRY(e)                                                                               \
  if (DM_OK != (iRc = (e)))                                                                        \
  return iRc
static uint32 g_u32SecExpireJobID = 0u;
extern bool_t bf_ws_sync_ref_proj_db(dm_db_st *, int, int64, const char *, char *, size_t, int64 *);
extern bool_t bf_chat_sync_ref_db(dm_db_st *, bf_sync_ref_kind_et, int, int64, const char *, char *,
                                  size_t, int64 *);
extern bool_t bf_task_sync_ref_db(dm_db_st *, int, int64, const char *, char *, size_t, int64 *);
extern void bf_chat__handoff_sync_metrics(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                          dm_in uint32 u32Pct, dm_in uint32 u32CompactCnt,
                                          dm_in uint32 u32RedStreak);
extern void bf_chat__handoff_trigger_idle_eval(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                               dm_in uint64 u64UsedTok, dm_in uint64 u64CtxWin,
                                               dm_in const char *pcReasonOpt);
static bool_t bf__mh_ref(dm_db_st *d, bf_sync_ref_kind_et k, int o, int64 id, const char *u,
                         char *out, size_t cap, int64 *id_out)
{
  return (BF_SYNC_REF_PROJ == k)   ? bf_ws_sync_ref_proj_db(d, o, id, u, out, cap, id_out)
         : (BF_SYNC_REF_TASK == k) ? bf_task_sync_ref_db(d, o, id, u, out, cap, id_out)
                                   : bf_chat_sync_ref_db(d, k, o, id, u, out, cap, id_out);
}
static bool_t bf__mh_ref_rdy(dm_db_st *d, bf_sync_ref_kind_et k)
{
  return bf__mh_ref(d, k, 0, 0, NULL, NULL, 0u, NULL);
}
static bool_t bf__mh_ref_uid(dm_db_st *d, bf_sync_ref_kind_et k, int64 id, char *o, size_t c)
{
  return bf__mh_ref(d, k, 1, id, NULL, o, c, NULL);
}
static bool_t bf__mh_ref_id(dm_db_st *d, bf_sync_ref_kind_et k, const char *u, int64 *o)
{
  return bf__mh_ref(d, k, 2, 0, u, NULL, 0u, o);
}
static bool_t bf__mh_ref_ex(dm_db_st *d, bf_sync_ref_kind_et k, int64 id)
{
  return bf__mh_ref(d, k, 3, id, NULL, NULL, 0u, NULL);
}
static const bf_sync_ref_resolver_vtbl_st g_stRefRes = {bf__mh_ref_rdy, bf__mh_ref_uid,
                                                        bf__mh_ref_id, bf__mh_ref_ex};
static void bf__mh_notify_acp_env_all(void)
{
  char acFp[64];
  for (uint32 u32V = 0u; u32V < BF_VENDOR_COUNT; u32V++)
    (bf_proxy_compute_env_fp(g_astBfVendors[u32V].pcID, acFp, sizeof(acFp), NULL),
     (void)bf_acp_pool_on_env_changed(g_astBfVendors[u32V].pcID, acFp));
}
static bool_t bf__mh_is_mgr_bot(int64 p, int64 b, void *u)
{
  return ((void)u, bf_ws_is_manager_bot(p, b));
}
static int bf__mh_turn_cancel(int64 t, int64 b, void *u)
{
  return ((void)u, bf_acp_cancel_turn_by_id(t, b));
}
static int64 bf__mh_task_cancel_turn(int64 b, void *u)
{
  return ((void)u, ((b > 0) && (DM_OK == bf_acp_cancel_turn_by_id(0, b))) ? b : 0);
}
static bool_t bf__mh_task_bot_progress(int64 b, void *u)
{
  return ((void)u, bf_acp_is_bot_making_progress(b));
}
static uint32 bf__mh_worker_retire_stop(int64 b, void *u)
{
  return ((void)u, bf_acp_stop_bot_slots(b));
}
static void bf__mh_worker_retire_stop_slot(int64 b, const char *o, int64 e, void *u)
{
  bf_cluster_status_st stS;
  if (((void)e, (void)u, DM_OK == bf_cluster_status_get(&stS)) && o &&
      (0 == strcmp(o, stS.acLocalDeviceID)))
    (void)bf_acp_stop_bot_slots(b);
}
static bool_t bf__mh_is_exec_dev_allowed(dm_in const char *pcD, dm_io void *pvU)
{
  bf_cluster_node_st stN;
  return ((void)pvU,
          ((NULL == pcD) || ('\0' == pcD[0]) || (DM_OK != bf_cluster_node_get(pcD, &stN)))
              ? DM_TRUE
              : ((stN.u32RoleTier >= BF_ROLE_TIER_LAPTOP) ? DM_TRUE : DM_FALSE));
}
static int bf__mh_sync_rpc(dm_in uint32 u32R, dm_in uint8 u8F, dm_in uint32 u32L,
                           dm_in const char *pcQ, dm_in size_t uL, dm_in bf_api_rpc_done_cb pfD,
                           dm_io void *pvD, dm_io void *pvE)
{
  int iRc = bf_proxy_rpc_dispatch_async(u32R, u8F, u32L, pcQ, uL, pfD, pvD, pvE);
  if ((DM_OK == iRc) && (BF_RPC_PROXY_UPSTREAM_TEST != u32L))
    bf__mh_notify_acp_env_all();
  return iRc;
}
static int bf__mh_rpc_proxy_set(dm_in const char *pcU, dm_in const char *pcUsr,
                                dm_in const char *pcRef, dm_in bool_t bHP, dm_in const char *pcNP,
                                dm_io void *pvU)
{
  int iRc = ((void)pvU, bf_proxy_outbound_set_fields(pcU, pcUsr, pcRef, bHP, pcNP));
  if (DM_OK == iRc)
    bf__mh_notify_acp_env_all();
  return iRc;
}
static uint16 bf__mh_acp_mcp_port(dm_io void *pvU)
{
  return ((void)pvU, bf_api_mcp_port());
}
static bool_t bf__mh_has_any_active_turn(dm_io void *pvU)
{
  int64 i64T = 0;
  return ((void)pvU,
          (bf_acp_list_active_turns(&i64T, 1u, NULL) > 0u) || bf_cluster_rturn_has_active());
}
static void bf__mh_acp_on_turn_idle(dm_in int64 i64B, dm_io void *pvU)
{
  ((void)pvU, (void)bf_cluster_on_bot_turn_idle_async(i64B, DM_TRUE, NULL, NULL));
  (void)bf_chat_handoff_on_turn_idle(i64B, 0);
  if (DM_FALSE == bf__mh_has_any_active_turn(NULL))
    (void)bf_cluster_on_all_turns_idle();
}
static int bf__mh_on_remote_turn_cancel(const char *d, int64 t, const char *b, void *u)
{
  return ((void)u, bf_acp_cancel_remote_turn(d, t, b));
}
static void bf__mh_acp_on_handoff(dm_in const bf_acp_handoff_ev_st *e, dm_io void *pvU)
{
  (void)pvU;
  if (NULL == e)
    return;
  bf_chat__handoff_sync_metrics(e->i64BotID, e->i64ConvID, e->u32ContextPct, e->u32CompactCount,
                                e->u32RedPctStreak);
  if (DM_TRUE != e->bTriggerHandoff)
    return;
  bf_chat__handoff_trigger_idle_eval(e->i64BotID, e->i64ConvID, e->u64UsedTokens,
                                     e->u64ContextWindow, e->acReason);
}
static int bf__mh_acp_turn_finish(dm_in const bf_acp_turn_finish_req_st *pstR,
                                  dm_in bf_chat_id_cb pfD, dm_io void *pvD, dm_io void *pvU)
{
  bf_chat_turn_finish_in_st stIn = {pstR->i64TurnID,    pstR->i64ConvID,      pstR->i64BotID,
                                    pstR->pcReplyText,  pstR->pcThinkingText, pstR->i64ThinkingMs,
                                    pstR->pcBlocksJson, pstR->pcUsageJson,    pstR->pcStatus};
  return ((void)pvU, bf_chat_turn_finish_v2(&stIn, pfD, pvD));
}
static void bf__mh_exec_remote_turn(dm_in const bf_cluster_rturn_exec_st *i, dm_io void *pvU)
{
  bf_acp_remote_turn_req_st r = {0};
  (r.stDisp.i64TurnID = i->i64TurnID, r.stDisp.i64ConvID = i->i64ConvID,
   r.stDisp.i64BotID = i->i64BotID, r.stDisp.pcMergedPrompt = i->pcPrompt,
   r.stDisp.pcDedupAttachJson = i->pcAttachJson, r.i64OriginTurnID = i->i64OriginTurnID,
   r.i64OriginConvID = i->i64OriginConvID, r.i64OriginBotID = i->i64OriginBotID, (void)pvU);
  (bf_str_copy(r.stDisp.acExecDeviceID, sizeof(r.stDisp.acExecDeviceID), i->acExecDeviceID),
   bf_str_copy(r.acOriginDeviceID, sizeof(r.acOriginDeviceID), i->acOriginDeviceID),
   bf_acp_on_remote_turn_exec(&r));
}
static int bf__mh_on_remote_turn(dm_in const char *pcO, dm_in int64 i64T, dm_in int64 i64C,
                                 dm_in int64 i64B, dm_in int64 i64E, dm_in const char *pcBU,
                                 dm_in const char *pcCU, dm_in const char *pcP,
                                 dm_in const char *pcA, dm_io void *pvU)
{
  return ((void)pvU, bf_cluster_rturn_on_incoming_epoch(pcO, i64T, i64C, i64B, i64E, pcBU, pcCU,
                                                        pcP, pcA, bf__mh_exec_remote_turn, NULL));
}
static void bf__mh_todo_reply(dm_in uint32 u32L, dm_in const char *pcID, dm_in const char *pcAct,
                              dm_in const char *pcAns, dm_io void *pvU)
{
  if (((void)pvU, BF_SEC_REPLY_LINK_ACP_PERM == u32L))
    bf_acp_on_todo_reply(pcID, pcAct, pcAns);
  else if (BF_SEC_REPLY_LINK_MCP_ADMIN_OP == u32L)
    bf_api_mcp_on_admin_op_reply(pcID, pcAct, pcAns);
  else if ((BF_SEC_REPLY_LINK_MCP_TERM_WRITE == u32L) ||
           (BF_SEC_REPLY_LINK_MCP_INTERACTION == u32L))
    bf_api_mcp_on_todo_reply(pcID, pcAct, pcAns);
}
static int bf__mh_sec_sync_notify(const char *t, const char *u, const char *j, void *v)
{
  return ((void)v, sync_notify_change(t, u, j));
}
static void bf__mh_on_sec_expire_fire(dm_in const bf_sched_fire_ctx_st *pstC, dm_io void *pvU)
{
  ((void)pstC, (void)pvU, (void)gate_todo_expire_sweep(bf_now_utc_ms()));
}
int bf_main_vault_kek_boot_init(dm_in const bf_main_cfg_st *pstC)
{
  const char *pcR =
      (pstC->pcRootDataDir && pstC->pcRootDataDir[0]) ? pstC->pcRootDataDir : pstC->pcDataDir;
  int iRc = gate_acct_vault_init(pcR);
  uint8 au8Kek[32];
  if (DM_OK != iRc)
    return iRc;
  if ((NULL != pstC->pcVaultKekEnv) && ('\0' != pstC->pcVaultKekEnv[0]))
  {
    char acRaw[128];
    size_t uLen = sizeof(acRaw);
    int iE = dm_os_getenv(pstC->pcVaultKekEnv, acRaw, &uLen);
    ((void)dm_os_setenv(pstC->pcVaultKekEnv, ""),
     iRc = (0 == iE) ? gate_acct_vault_unlock_kek_encoded(acRaw, 1u) : DM_INVALID,
     dm_crypto_zero(acRaw, sizeof(acRaw)));
  }
  else if (DM_TRUE == pstC->bTestEphemeralKek)
    iRc = (DM_OK == dm_crypto_random(au8Kek, 32u)) ? gate_acct_vault_unlock_kek(au8Kek, 3u) : DM_IO;
  dm_crypto_zero(au8Kek, sizeof(au8Kek));
  if ((DM_OK == iRc) && (DM_TRUE == gate_acct_vault_is_unlocked()))
    iRc = gate_acct_vault_reconcile_deleting_ex(bf_acct_reg_vault_keep_cb, (void *)pcR, NULL);
  return (DM_OK != iRc) ? (gate_acct_vault_fini(), iRc) : iRc;
}
static int bf_main_sec_init(dm_in const bf_main_cfg_st *pstC)
{
  int iRc = DM_OK;
  bf_svc_sec_hooks_st stH = {pstC->pcDataDir, DM_FALSE, bf__mh_sec_sync_notify, bf__mh_todo_reply,
                             NULL};
  bf_sched_job_req_st stJ = {0};
  (stJ.pcKey = "gate.todo.expire", stJ.eScope = BF_SCHED_SCOPE_LOCAL_ONLY, stJ.u32DelayMs = 1000u,
   stJ.u32RepeatMs = BF_SEC_EXPIRE_SWEEP_MS, stJ.pfCb = bf__mh_on_sec_expire_fire);
  BF_MH_TRY(bf_svc_sec_init(&stH));
  if ((DM_TRUE == gate_acct_vault_is_unlocked()) && pstC->pcAccountID && pstC->pcAccountID[0] &&
      (DM_OK != (iRc = gate_acct_vault_activate_or_provision(pstC->pcAccountID, pstC->pcDataDir))))
    return (bf_svc_sec_fini(), iRc);
  return (bf_svc_sec_set_local_device_id(pstC->pcDevID),
          (void)sched_schedule(&stJ, &g_u32SecExpireJobID), DM_OK);
}
int bf_main_modules_init(dm_in const bf_main_cfg_st *pstC)
{
  int iRc = DM_OK;
  const char *pcR =
      (pstC->pcRootDataDir && pstC->pcRootDataDir[0]) ? pstC->pcRootDataDir : pstC->pcDataDir;
  bf_biz_workspace_hooks_st stWs = {0};
  bf_biz_chat_hooks_st stChat = {0};
  bf_biz_cluster_opt_st stCl = {0};
  bf_api_acp_hooks_st stAcp = {0};
  bf_api_mcp_opt_st stMcp = {0};
  bf_api_local_rpc_opt_st stRpc = {0};
  char acAuthTok[256] = {0};
  (stWs.pcLocalDeviceID = pstC->pcDevID, stWs.pcLocalOs = dm_os_platform_tag(),
   stWs.pcBackupDir = pstC->pcDataDir);
  (stChat.pcLocalDeviceID = pstC->pcDevID, stChat.pfOnDispatch = bf_acp_on_chat_dispatch,
   stChat.pfListLiveTurns = bf_acp_list_active_turns,
   stChat.pfListRemoteLiveTurns = bf_cluster_rturn_list_out_turns,
   stChat.pfOnSessionReset = bf_acp_reset_conv_context,
   stChat.pfOnHandoffReset = bf_acp_drain_conv_for_handoff,
   stChat.pfCanSteer = bf_acp_can_steer_bot, stChat.pfFlushPartial = bf_acp_flush_partial_for_steer,
   stChat.pfOnSteer = bf_acp_on_chat_steer,
   stChat.pfOnInterruptAndSend = bf_acp_arm_preempt_for_human,
   stChat.pfOnWorkerRetireStop = bf__mh_worker_retire_stop,
   stChat.pfOnWorkerForceCancelTurn = bf__mh_task_cancel_turn,
   stChat.pfIsExecDeviceAllowed = bf__mh_is_exec_dev_allowed);
  (stCl.pcLocalDeviceID = pstC->pcDevID, stCl.pcLocalName = pstC->pcDevName,
   stCl.pcLocalOs = dm_os_platform_tag(), stCl.pcLocalFormFactor = "desktop",
   stCl.u32LocalRoleTier = pstC->u32RoleTier, stCl.pcLocalHarnessesJson = "[]",
   stCl.eInitialRole = BF_CROLE_PRIMARY, stCl.pfBotGetInfo = bf_acp_cluster_bot_get,
   stCl.pfTurnCancel = bf_acp_cluster_turn_cancel,
   stCl.pfDiscardSlot = bf__mh_worker_retire_stop_slot,
   stCl.pfHasAnyActiveTurn = bf__mh_has_any_active_turn);
  (stAcp.pfGetOutboundProxy = bf_proxy_resolve_acp_env,
   stAcp.pfGetApiRelay = bf_proxy_resolve_api_relay,
   stAcp.pfBuildOpenCodeConfig = bf_proxy_build_opencode_config,
   stAcp.pfGetEnvFp = bf_proxy_compute_env_fp, stAcp.pfGetMcpPort = bf__mh_acp_mcp_port,
   stAcp.pfOnBotTurnIdle = bf__mh_acp_on_turn_idle,
   stAcp.pfRemoteDispatch = bf_cluster_rturn_dispatch,
   stAcp.pfRemoteFinish = bf_cluster_rturn_finish, stAcp.pfRemoteStream = bf_cluster_rturn_stream,
   stAcp.pfRemoteCancel = bf_cluster_rturn_cancel,
   stAcp.pfRemoteCancelAsync = bf_cluster_rturn_cancel_async,
   stAcp.pfRemoteSteer = bf_cluster_rturn_steer, stAcp.pfOnHandoffBoundary = bf__mh_acp_on_handoff,
   stAcp.pfTurnFinish = bf__mh_acp_turn_finish, stAcp.bDispatchToBiz = DM_TRUE,
   stAcp.bRecordUsageToM6 = DM_TRUE, stAcp.pcDataDir = pstC->pcDataDir);
  (stMcp.bPreserveHttpConfig = DM_TRUE, stMcp.pfIsManagerBot = bf__mh_is_mgr_bot,
   stMcp.pfBrowserAutofill = bf_api_local_rpc_browser_autofill,
   stMcp.pfBrowserCdp = bf_api_local_rpc_browser_cdp,
   stMcp.pfBrowserCdpEx = bf_api_local_rpc_browser_cdp_ex,
   stMcp.pfBrowserAct = bf_api_local_rpc_browser_act, stMcp.pfSemanticJudge = bf_acp_rpc_dispatch);
  (stRpc.pcLocalHost = pstC->pcBindHost, stRpc.pcTcpHost = pstC->pcBindHost,
   stRpc.pcIpcPath = pstC->pcIpcPath, stRpc.u16TcpPort = pstC->u16TcpPort,
   stRpc.u16HttpPort = pstC->u16HttpPort, stRpc.pcLocalDeviceID = pstC->pcDevID,
   stRpc.pcAuthToken = bf_env_get(pstC->pcAuthEnv, acAuthTok, sizeof(acAuthTok)) ? acAuthTok : NULL,
   stRpc.pcLogFilePath = pstC->pcLogFilePath, stRpc.pcDataDir = pstC->pcDataDir,
   stRpc.pcRootDataDir = pcR, stRpc.pfProxyDispatch = bf__mh_sync_rpc,
   stRpc.pfAcpDispatch = bf_acp_rpc_dispatch, stRpc.pfMcpDispatch = bf_mcp_rpc_dispatch,
   stRpc.pfOnShutdown = pstC->pfOnShutdown, stRpc.pfOnTurnCancel = bf__mh_turn_cancel,
   stRpc.pfOnRemoteTurnCancel = bf__mh_on_remote_turn_cancel,
   stRpc.pfOnRemoteTurnSteer = bf_acp_steer_remote_turn,
   stRpc.pfOnRemoteTurnDispatchEpoch = bf__mh_on_remote_turn,
   stRpc.pfOutboundProxyGet = bf_proxy_outbound_get_fields,
   stRpc.pfOutboundProxySet = bf__mh_rpc_proxy_set,
   stRpc.pfGetActiveStream = bf_acp_active_stream_snapshot,
   stRpc.pfOnRemoteStreamEv = bf_acp_on_remote_stream_ev,
   stRpc.pfOnModelReprobe = bf_acp_probe_vendor_models_force,
   stRpc.pfOnConnClose = bf_api_mcp_on_conn_close);
  (bf_ws_wire_default_hooks(&stWs), bf_chat_wire_default_hooks(&stChat),
   bf_cluster_wire_default_opt(&stCl));
  BF_MH_TRY(bf_svc_proc_init(&(bf_svc_proc_opt_st){.pcDataDir = pcR}));
  BF_MH_TRY(bf_svc_sched_init(DM_TRUE, 1u));
  BF_MH_TRY(bf_svc_push_init(NULL));
  BF_MH_TRY(bf_svc_sync_init(&(bf_svc_sync_opt_st){.pcLocalDeviceID = pstC->pcDevID,
                                                   .u32DebounceMs = BF_SYNC_DEBOUNCE_DEFAULT_MS,
                                                   .pfOnApplied = bf_cluster_on_sync_applied}));
  (bf_svc_sec_set_ref_resolver(&g_stRefRes), bf_svc_usage_set_ref_resolver(&g_stRefRes));
  BF_MH_TRY(bf_main_sec_init(pstC));
  BF_MH_TRY(bf_svc_usage_init(NULL));
  (bf_cluster_wire_usage_sync(), usage_quota_set_proxy_provider(bf_proxy_usage_cfg_get, NULL),
   usage_quota_patrol_start(pstC->pcDataDir, pstC->pcDevID));
  BF_MH_TRY(bf_svc_blob_init(&(bf_svc_blob_opt_st){.pcDataDir = pstC->pcDataDir}));
  BF_MH_TRY(bf_biz_workspace_init(&stWs));
  stChat.pfOnRoleMcpChanged = bf_acp_invalidate_role_mcp;
  BF_MH_TRY(bf_biz_chat_init(&stChat));
  BF_MH_TRY(bf_biz_task_init_with_defaults(bf__mh_task_cancel_turn, NULL));
  BF_MH_TRY(
      bf_biz_tool_init(&(bf_biz_tool_opt_st){.pcDataDir = pstC->pcDataDir,
                                             .pfGetHumanIdleMs = bf_biz_tool_cua_default_idle_ms,
                                             .pfExecCua = bf_biz_tool_cua_default_exec}));
  BF_MH_TRY(bf_biz_tool_migrate_db(dm_db_init_handle()));
  (bf_task_set_bot_progress_hook(bf__mh_task_bot_progress, NULL),
   bf_cluster_lan_set_http_port(pstC->u16HttpPort));
  BF_MH_TRY(bf_biz_cluster_init(&stCl));
  BF_MH_TRY(bf_cluster_sync_transport_start(pstC->u16HttpPort, bf_api_local_rpc_on_peer_req, NULL));
  BF_MH_TRY(bf_api_acp_init(&stAcp));
  BF_MH_TRY(bf_api_proxy_init(&(bf_proxy_hooks_st){.bForwardUsageToM6 = DM_TRUE}));
  iRc = bf_api_local_rpc_init(&stRpc);
  if ((dm_crypto_zero(acAuthTok, sizeof(acAuthTok)), DM_OK != iRc))
    return iRc;
  if (DM_OK == (iRc = bf_api_mcp_start(&stMcp)))
    bf_chat_boot_resume_schedule();
  return iRc;
}
int bf_main_boot_open_account(dm_io bf_main_cfg_st *pstC, dm_in const char *pcRoot,
                              dm_out bf_acct_boot_res_st *pstB, dm_out bool_t *pbRb)
{
  int iRc = DM_OK;
  if (NULL != pbRb)
    *pbRb = DM_FALSE;
  if ((NULL == pstC) || (NULL == pcRoot) || (NULL == pstB))
    return DM_INVALID;
  BF_MH_TRY(bf_acct_reg_boot_resolve(pcRoot, pstB));
  for (int iTry = 0; iTry < 2; iTry++)
  {
    char acDb[576], acOld[BF_ACCT_ID_CAP];
    const char *pcStg = "open_db";
    (pstC->pcRootDataDir = pcRoot, pstC->pcAccountID = pstB->acActiveAccountID,
     pstC->pcDataDir = pstB->acAccountDataDir,
     (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", pstB->acAccountDataDir));
    if (DM_OK == (iRc = dm_db_open(acDb)))
    {
      bf_cluster_resolve_device_identity(pcRoot, pstC->pcDeviceID, pstC->acDevID,
                                         sizeof(pstC->acDevID), pstC->acDevName,
                                         sizeof(pstC->acDevName));
      (pstC->pcDevID = pstC->acDevID, pstC->pcDevName = pstC->acDevName, pcStg = "modules_init");
      iRc = bf_main_modules_init(pstC);
    }
    if (DM_OK == iRc)
    {
      if ((iTry > 0) && (NULL != pbRb))
        *pbRb = DM_TRUE;
      if ((DM_TRUE == pstB->bSwitchPendingCommit) &&
          (DM_OK != (iRc = bf_acct_reg_commit_switch(pcRoot))))
        return iRc;
      return ((void)bf_chat_global_rules_boot_reconcile(),
              bf_rpc_session_set_switch_state(DM_FALSE), DM_OK);
    }
    if ((0 != iTry) || (DM_TRUE != pstB->bSwitchPendingCommit))
      break;
    (bf_main_modules_fini(), dm_db_close(), dm_link_fini());
    for (uint32 u32D = 0u; (u32D < 64u) && (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT)); u32D++)
      continue;
    if ((DM_OK != dm_link_init()) ||
        (DM_OK != bf_acct_reg_rollback_switch(pcRoot, iRc, pcStg, "boot switch rollback", acOld,
                                              sizeof(acOld))) ||
        (DM_OK != bf_acct_reg_resolve_account_dir(pcRoot, acOld, pstB->acAccountDataDir,
                                                  sizeof(pstB->acAccountDataDir))))
      break;
    (bf_str_copy(pstB->acActiveAccountID, sizeof(pstB->acActiveAccountID), acOld),
     pstB->bSwitchPendingCommit = DM_FALSE);
  }
  return iRc;
}
int bf_main_exit_code_get(dm_in const char *pcRoot, dm_in int iRc)
{
  bf_acct_reg_snapshot_st stS;
  if (DM_OK != iRc)
    return bf_cli_exit_code(iRc);
  return ((DM_TRUE == bf_rpc_session_take_sup_exit42()) ||
          ((NULL != pcRoot) && ('\0' != pcRoot[0]) && (DM_OK == bf_acct_reg_load(pcRoot, &stS)) &&
           (BF_ACCT_TXN_SWITCHING == stS.eSwitchTxnState)))
             ? BF_CLI_EXIT_ACCOUNT_SWITCH
             : BF_CLI_EXIT_OK;
}
void bf_main_modules_fini(void)
{
  (bf_chat_boot_resume_cancel(), bf_api_mcp_stop(), bf_api_local_rpc_fini(), bf_api_proxy_fini());
  (bf_api_acp_fini(), bf_cluster_sync_transport_stop(), bf_biz_cluster_fini(), bf_biz_tool_fini());
  (bf_biz_task_fini(), bf_biz_chat_fini(), bf_biz_workspace_fini(), bf_svc_blob_fini(),
   bf_svc_usage_fini());
  if (0u != g_u32SecExpireJobID)
    ((void)sched_cancel(g_u32SecExpireJobID), g_u32SecExpireJobID = 0u);
  (gate_acct_vault_revoke_all_on_switch("module_fini"), bf_svc_sec_fini(), bf_svc_sync_fini(),
   bf_svc_sec_set_ref_resolver(NULL), bf_svc_usage_set_ref_resolver(NULL));
  (bf_svc_push_fini(), bf_svc_sched_fini(), bf_svc_proc_fini());
}
