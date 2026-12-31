/**
 ******************************************************************************
 * @file    bf_api_acp.c
 * @brief   L4 5 家 AI CLI 统一 ACP 进程池与逻辑会话槽生命周期管理（BF-277）：
 *          - 5 家命令行构建（BF-268 agy turbo 强加 --dangerously-skip-permissions
 *            与 bSkipPerms=TRUE，绝不降级 auto；Codex service_tier 与自定义模型 ID）；
 *          - 进程级按 (vendor, env_fp, bSkipPerms, launch_fp) 共享单进程多 sessionId 复用，
 *            非多路复用厂商按能力表安全退化为每 session 独立槽位；
 *          - 逻辑会话槽支持 session/load 续聊、并发 prompt、独立取消与空闲回收。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp"

#include "adapters/bf_acp_adapter.h"
#include "bf_api_acp_priv.h"
#include "bf_api_acp_rules_mount.h"
#include "biz/chat/bf_biz_chat_global_rules.h"
#include "common/bf_dfx_log.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm/crypto.h>

#include <stdio.h>
#include <string.h>

bf_acp_mgr_st g_stAcpMgr;

/* ========================================================================== */
/* 槽位级定时器盒与资源释放辅助                                                */
/* ========================================================================== */

static void bf_acp__on_slot_timer_close(dm_io dm_handle_st *pstHandle)
{
  bf_acp_timer_box_st *pstBox = container_of(pstHandle, bf_acp_timer_box_st, stTimer);
  dm_free_tag(pstBox);
}

static void bf_acp__on_slot_timer_fire(dm_io dm_timer_st *pstTimer)
{
  bf_acp_timer_box_st *pstBox = container_of(pstTimer, bf_acp_timer_box_st, stTimer);
  bf_acp_slot_st *pstSlot = pstBox->pstSlot;
  uint8 u8Kind = pstBox->u8Kind;

  if ((DM_TRUE == pstBox->bCancelled) || (NULL == pstSlot) || (DM_TRUE != pstSlot->bUsed))
  {
    return;
  }
  if (pstSlot->pstTimerBox == pstBox)
  {
    pstSlot->pstTimerBox = NULL;
  }
  (void)dm_timer_stop(&pstBox->stTimer);
  dm_close((dm_handle_st *)&pstBox->stTimer, bf_acp__on_slot_timer_close);
  bf_acp__slot_on_timer_timeout(pstSlot, u8Kind);
}

void bf_acp__slot_on_timer_timeout(dm_io bf_acp_slot_st *pstSlot, dm_in uint8 u8Kind)
{
  bf_acp_proc_st *pstProc = bf_acp__slot_proc(pstSlot);
  uint32 u32Sid = pstSlot->u32SlotID;

  if ((1u == u8Kind) || (4u == u8Kind))
  {
    bf_acp_caps_st stCaps = pstSlot->stCaps;
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "SLOT_OPEN_TIMEOUT", .u32SlotID = u32Sid}), "vendor=%s",
                pstSlot->acVendor);
    if ((NULL != pstProc) && (DM_FALSE == pstProc->bSharedMux))
    {
      pstProc->bCleanStopRequested = DM_TRUE;
      if (BF_PROC_H_INVALID != pstProc->hProc)
      {
        (void)proc_kill(pstProc->hProc);
      }
    }
    bf_acp__proc_detach_slot(pstSlot, DM_FALSE);
    bf_acp__slot_release_resources_ex(pstSlot, DM_FALSE);
    if (NULL != g_stAcpMgr.stHooks.pfOnReady)
    {
      g_stAcpMgr.stHooks.pfOnReady(u32Sid, BF_AGENT_E_HANDSHAKE, &stCaps, "",
                                   g_stAcpMgr.stHooks.pvUser);
    }
    bf_acp__runner_on_slot_failed(u32Sid, "ACP handshake timeout");
  }
  else if ((2u == u8Kind) || (3u == u8Kind))
  {
    int64 i64BotID = pstSlot->i64BotID;
    int64 i64ConvID = pstSlot->i64ConvID;
    bool_t bWasCancelling = pstSlot->bCancellingTurn;
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "SLOT_GRACE_TIMEOUT",
                                  .i64ConvID = i64ConvID,
                                  .i64BotID = i64BotID,
                                  .u32SlotID = u32Sid}),
                "kind=%u active=%u cancelling=%d shared=%d", (unsigned)u8Kind,
                (unsigned)pstSlot->u32ActiveTurns, (int)bWasCancelling,
                (NULL != pstProc) ? (int)pstProc->bSharedMux : 0);
    /* BF-502: 共享多路复用进程单槽 cancel 超时仅优雅摘除本槽，绝不误杀健康共享进程 */
    if ((NULL != pstProc) && (BF_PROC_H_INVALID != pstProc->hProc) &&
        ((DM_FALSE == pstProc->bSharedMux) ||
         ((3u == u8Kind) && (pstProc->u32AttachedSlots <= 1u))))
    {
      pstProc->bCleanStopRequested = DM_TRUE;
      (void)proc_kill(pstProc->hProc);
    }
    else
    {
      if ((NULL != pstProc) && (pstProc->u32ActiveTurns >= pstSlot->u32ActiveTurns))
      {
        pstProc->u32ActiveTurns -= pstSlot->u32ActiveTurns;
      }
      bf_acp__proc_detach_slot(pstSlot, DM_TRUE);
      bf_acp__slot_release_resources_ex(pstSlot, DM_FALSE);
      bf_acp__runner_on_slot_failed(u32Sid, "ACP cancel grace timeout");
      if (DM_TRUE == bWasCancelling)
      {
        bf_acp__runner_on_cancel_settled(i64BotID, i64ConvID);
      }
    }
  }
}

void bf_acp__slot_stop_timer(dm_io bf_acp_slot_st *pstSlot)
{
  bf_acp_timer_box_st *pstBox = NULL;

  if ((NULL == pstSlot) || (NULL == pstSlot->pstTimerBox))
  {
    return;
  }
  pstBox = pstSlot->pstTimerBox;
  pstSlot->pstTimerBox = NULL;
  pstBox->bCancelled = DM_TRUE;
  pstBox->pstSlot = NULL;
  (void)dm_timer_stop(&pstBox->stTimer);
  if (!dm_is_closing((dm_handle_st *)&pstBox->stTimer))
  {
    dm_close((dm_handle_st *)&pstBox->stTimer, bf_acp__on_slot_timer_close);
  }
}

void bf_acp__slot_start_timer(dm_io bf_acp_slot_st *pstSlot, dm_in uint8 u8Kind, dm_in uint32 u32Ms)
{
  bf_acp_timer_box_st *pstBox = NULL;

  if ((NULL == pstSlot) || (0u == u32Ms))
  {
    return;
  }
  bf_acp__slot_stop_timer(pstSlot);
  pstBox = (bf_acp_timer_box_st *)dm_calloc_tag(1u, sizeof(*pstBox), DM_MEM_TAG_UV_TIMER);
  if (NULL == pstBox)
  {
    return;
  }
  pstBox->pstSlot = pstSlot;
  pstBox->u8Kind = u8Kind;
  if (DM_OK != dm_timer_init(dm_default_loop(), &pstBox->stTimer))
  {
    dm_free_tag(pstBox);
    return;
  }
  if (DM_OK != dm_timer_start(&pstBox->stTimer, bf_acp__on_slot_timer_fire, (uint64)u32Ms, 0u))
  {
    dm_close((dm_handle_st *)&pstBox->stTimer, bf_acp__on_slot_timer_close);
    return;
  }
  pstSlot->pstTimerBox = pstBox;
}

static void bf_acp__slot_free_rx(dm_io bf_acp_slot_st *pstSlot)
{
  if ((NULL != pstSlot) && (NULL != pstSlot->pcRxBuf))
  {
    dm_free_tag(pstSlot->pcRxBuf);
    pstSlot->pcRxBuf = NULL;
    pstSlot->uRxLen = 0u;
    pstSlot->uRxCap = 0u;
  }
}

void bf_acp__slot_revoke_mcp_token(dm_io bf_acp_slot_st *pstSlot)
{
  uint32 u32I = 0u;
  bool_t bShared = DM_FALSE;

  if ((NULL == pstSlot) || ('\0' == pstSlot->acMcpToken[0]))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_slot_st *pstO = &g_stAcpMgr.astSlots[u32I];
    if ((pstO != pstSlot) && (DM_TRUE == pstO->bUsed) && ('\0' != pstO->acMcpToken[0]) &&
        (0 == strcmp(pstO->acMcpToken, pstSlot->acMcpToken)))
    {
      bShared = DM_TRUE;
      break;
    }
  }
  if (DM_FALSE == bShared)
  {
    (void)gate_token_revoke(pstSlot->acMcpToken);
  }
  dm_crypto_zero(pstSlot->acMcpToken, sizeof(pstSlot->acMcpToken));
}

void bf_acp__slot_release_resources_ex(dm_io bf_acp_slot_st *pstSlot, dm_in bool_t bRevokeSessToken)
{
  if (NULL == pstSlot)
  {
    return;
  }
  bf_acp__slot_stop_timer(pstSlot);
  if (DM_TRUE == bRevokeSessToken)
  {
    if (('\0' != pstSlot->acNativeSessID[0]) &&
        (DM_FALSE == bf_acp__has_other_slot_with_sess(pstSlot)))
    {
      bf_acp__sess_token_revoke_by_sess(pstSlot->i64ProjID, pstSlot->i64BotID,
                                        pstSlot->acNativeSessID);
    }
    bf_acp__slot_revoke_mcp_token(pstSlot);
  }
  else if (DM_TRUE == bf_acp__sess_token_is_tracked(pstSlot->acMcpToken))
  {
    dm_crypto_zero(pstSlot->acMcpToken, sizeof(pstSlot->acMcpToken));
  }
  else
  {
    bf_acp__slot_revoke_mcp_token(pstSlot);
  }
  if (DM_TRUE == g_stAcpMgr.bInited)
  {
    bf_acp__perm_waits_cancel_slot(pstSlot->u32SlotID, "slot_closed");
  }
  else
  {
    bf_acp__perm_waits_clear_slot(pstSlot->u32SlotID);
  }
  bf_acp__slot_free_rx(pstSlot);
  bf_acp__telemetry_free_thought(pstSlot);
  bf_acp_handoff_slot_cleanup(pstSlot);
  bf_acp__async_reset_slot(pstSlot);
  bf_acp__slot_clear_prompt_reqs(pstSlot);
  pstSlot->hProc = BF_PROC_H_INVALID;
  pstSlot->u32ProcID = 0u;
  pstSlot->u32ProcGen = 0u;
  pstSlot->u32ActiveTurns = 0u;
  pstSlot->i64ActiveTurnID = 0;
  pstSlot->acTurnUID[0] = '\0';
  pstSlot->bCancellingTurn = DM_FALSE;
  pstSlot->eState = BF_ACP_ST_GONE;
  pstSlot->u32Gen++;
  pstSlot->bUsed = DM_FALSE;
}

void bf_acp__finish_turn_if_draining(dm_io bf_acp_slot_st *pstSlot)
{
  bf_acp_proc_st *pstProc = NULL;

  if ((NULL == pstSlot) || (DM_TRUE != pstSlot->bUsed))
  {
    return;
  }
  pstProc = bf_acp__slot_proc(pstSlot);
  if ((BF_ACP_ST_DRAINING == pstSlot->eState) && (0u == pstSlot->u32ActiveTurns))
  {
    (void)bf_acp_stop_slot(pstSlot->u32SlotID);
  }
  else if (((DM_TRUE == pstSlot->bPendingMigrate) || (DM_TRUE == pstSlot->bForceReopenAfterTurn)) &&
           (DM_TRUE == bf_acp__shard_slot_can_drain_now(pstSlot)))
  {
    bf_acp__shard_drain_migrating_slot(pstSlot);
    if (NULL != pstProc)
    {
      (void)bf_acp__shard_try_reap_drained_proc(pstProc);
    }
    return;
  }
  if ((NULL != pstProc) && (DM_TRUE == pstProc->bUsed))
  {
    if ((BF_ACP_ST_DRAINING == pstProc->eState) && (0u == pstProc->u32ActiveTurns))
    {
      (void)bf_acp__proc_stop(pstProc);
    }
    else if (DM_TRUE == pstProc->bDraining)
    {
      (void)bf_acp__shard_try_reap_drained_proc(pstProc);
    }
  }
}

/* ========================================================================== */
/* 生命周期与进程池配置                                                        */
/* ========================================================================== */

static void bf_acp__on_bot_work_dir_changed(dm_in int64 i64BotID, dm_in const char *pcBotUID,
                                            dm_in const char *pcDeviceID,
                                            dm_in const char *pcNewWorkDir, dm_io void *pvUser)
{
  (void)pcBotUID;
  (void)pcDeviceID;
  (void)pvUser;
  if ((DM_TRUE == g_stAcpMgr.bInited) && (i64BotID > 0))
  {
    (void)bf_acp_pool_drain_bot_cwd_mismatch(i64BotID, pcNewWorkDir);
  }
}

static void bf_acp__on_idle_sweep_fire(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  (void)pstCtx;
  (void)pvUser;
  if (DM_TRUE == g_stAcpMgr.bInited)
  {
    (void)bf_acp_pool_sweep_idle((uint64)bf_now_mono_ms());
  }
}

void bf_acp__sweep_timer_sync(void)
{
  bool_t bNeed = DM_FALSE;

  if (DM_TRUE != g_stAcpMgr.bInited)
  {
    return;
  }
  bNeed = (((g_stAcpMgr.stCfg.u32IdleCloseSec > 0u) || (g_stAcpMgr.stCfg.u32ScaleDownSec > 0u)) &&
           (DM_TRUE == bf_acp__has_reclaimable_proc()))
              ? DM_TRUE
              : DM_FALSE;
  if ((DM_TRUE == bNeed) && (0u == g_stAcpMgr.u32IdleSweepJobID))
  {
    bf_sched_job_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.pcKey = "acp.pool.idle.sweep";
    stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
    stReq.u32DelayMs = 60000u;
    stReq.u32RepeatMs = 60000u;
    stReq.pfCb = bf_acp__on_idle_sweep_fire;
    (void)sched_schedule(&stReq, &g_stAcpMgr.u32IdleSweepJobID);
  }
  else if ((DM_FALSE == bNeed) && (0u != g_stAcpMgr.u32IdleSweepJobID))
  {
    (void)sched_cancel(g_stAcpMgr.u32IdleSweepJobID);
    g_stAcpMgr.u32IdleSweepJobID = 0u;
  }
}

static bool_t g_bAcpSwitching = DM_FALSE;

void bf_acp_switch_quiesce(void)
{
  if (DM_TRUE != g_stAcpMgr.bInited)
  {
    return;
  }
  g_bAcpSwitching = DM_TRUE;
  g_stAcpMgr.u32MgrEpoch++;
  (void)sched_cancel_key("acp.async.wake.poll");
  g_stAcpMgr.bAsyncPollArmed = DM_FALSE;
}

void bf_acp_switch_resume(void)
{
  if (DM_TRUE == g_stAcpMgr.bInited)
  {
    g_bAcpSwitching = DM_FALSE;
  }
}

uint32 bf_acp_switch_drain_and_cancel(dm_in uint32 u32GraceMs)
{
  int64 ai64Turns[BF_ACP_SLOT_MAX];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  if (DM_TRUE != g_stAcpMgr.bInited)
  {
    return 0u;
  }
  if (u32GraceMs > 0u)
  {
    uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32GraceMs;
    while ((bf_acp_list_active_turns(ai64Turns, BF_ACP_SLOT_MAX, NULL) > 0u) &&
           ((uint64)bf_now_mono_ms() < u64End))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      dm_sleep(2u);
    }
  }
  bf_acp__perm_waits_cancel_slot(0u, "account_switch");
  bf_acp__runners_flush_for_shutdown();
  u32Cnt = bf_acp_list_active_turns(ai64Turns, BF_ACP_SLOT_MAX, NULL);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    (void)bf_acp_cancel_turn_by_id(ai64Turns[u32I], 0);
  }
  return u32Cnt;
}

int bf_api_acp_init(dm_in const bf_api_acp_hooks_st *pstHooks)
{
  uint32 u32NextEpoch = g_stAcpMgr.u32MgrEpoch + 1u;

  g_bAcpSwitching = DM_FALSE;
  memset(&g_stAcpMgr, 0, sizeof(g_stAcpMgr));
  g_stAcpMgr.bInited = DM_TRUE;
  if (DM_OK == bf_svc_sched_ensure_local())
    g_stAcpMgr.bSchedHeld = DM_TRUE;
  g_stAcpMgr.u32MgrEpoch = u32NextEpoch;
  g_stAcpMgr.u64NextRpcID = 1u;
  g_stAcpMgr.stCfg.u32MaxSessions = BF_ACP_DEFAULT_MAX_SESSIONS;
  g_stAcpMgr.stCfg.u32IdleCloseSec = BF_ACP_DEFAULT_IDLE_SEC;
  g_stAcpMgr.stCfg.u32HandshakeTimeoutMs = BF_ACP_HANDSHAKE_TIMEOUT_MS;
  g_stAcpMgr.stCfg.u32StopGraceMs = BF_ACP_STOP_GRACE_MS;
  g_stAcpMgr.stCfg.u32CancelGraceMs = BF_ACP_CANCEL_GRACE_MS;
  g_stAcpMgr.stCfg.u32TurnSilenceTimeoutMs = 600000u;
  g_stAcpMgr.stCfg.u32WatchdogTickMs = BF_ACP_PRESENCE_KEEPALIVE_MS;
  g_stAcpMgr.stCfg.u32SoftMuxCap = BF_ACP_DEFAULT_SOFT_MUX_CAP;
  g_stAcpMgr.stCfg.u32SharedProcStallMs = BF_ACP_DEFAULT_SHARED_STALL_MS;
  g_stAcpMgr.stCfg.u32ScaleDownSec = BF_ACP_DEFAULT_SCALE_DOWN_SEC;
  g_stAcpMgr.stCfg.u32MaxLiveProcs = BF_ACP_DEFAULT_MAX_LIVE_PROCS;
  if (NULL != pstHooks)
  {
    g_stAcpMgr.stHooks = *pstHooks;
    if ((NULL != pstHooks->pcDataDir) && ('\0' != pstHooks->pcDataDir[0]))
    {
      bf_acp__copy_str(g_stAcpMgr.acDataDir, sizeof(g_stAcpMgr.acDataDir), pstHooks->pcDataDir);
    }
  }
  else
  {
    g_stAcpMgr.stHooks.bDispatchToBiz = DM_TRUE;
  }
  bf_acp__shard_reset();
  bf_acp__mcp_profile_reset_cache();
  bf_acp_agy_probe_cache_reset();
  bf_acp_extradirs_reset_cache();
  bf_acp__sess_tokens_init();
  bf_acp__runners_init();
  bf_acp__updater_set_on_settled(bf_acp__runner_on_updater_settled);
  bf_acp__updater_init();
  bf_ws_bot_dir_set_observer(bf_acp__on_bot_work_dir_changed, NULL);
  bf_chat_set_preamble_invalidate_hook(bf_acp_handoff_invalidate_cached_pre, NULL);
  bf_chat_set_bot_retiring_hook(bf_acp_bot_is_retiring);
  bf_chat_set_bot_retiring_list_hook(bf_acp_list_retiring_bots);
  bf_chat_global_rules_set_hooks(bf_acp_rules_mount_apply, bf_acp_rules_mount_get_status, NULL);
  return DM_OK;
}

void bf_api_acp_fini(void)
{
  uint32 u32I = 0u;

  if (DM_TRUE != g_stAcpMgr.bInited)
  {
    return;
  }
  bf_acp_switch_quiesce();
  (void)bf_acp_switch_drain_and_cancel(0u);
  bf_acp__updater_set_test_hooks(NULL);
  bf_acp__updater_fini();
  if (0u != g_stAcpMgr.u32IdleSweepJobID)
  {
    (void)sched_cancel(g_stAcpMgr.u32IdleSweepJobID);
    g_stAcpMgr.u32IdleSweepJobID = 0u;
  }
  (void)sched_cancel_key("acp.async.wake.poll");
  g_stAcpMgr.bAsyncPollArmed = DM_FALSE;
  bf_chat_set_bot_retiring_list_hook(NULL);
  bf_chat_set_bot_retiring_hook(NULL);
  bf_chat_set_preamble_invalidate_hook(NULL, NULL);
  bf_chat_global_rules_set_hooks(NULL, NULL, NULL);
  bf_acp_rules_mount_reset();
  bf_ws_bot_dir_set_observer(NULL, NULL);
  g_stAcpMgr.u32MgrEpoch++;
  g_stAcpMgr.bInited = DM_FALSE;
  g_bAcpSwitching = DM_FALSE;
  bf_acp__model_probes_fini();
  bf_acp__runners_fini();
  bf_acp__perm_waits_clear_slot(0u);
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstSlot = &g_stAcpMgr.astSlots[u32I];
    bf_acp__slot_release_resources_ex(pstSlot, DM_TRUE);
    pstSlot->eState = BF_ACP_ST_FREE;
  }
  bf_acp__sess_tokens_fini();
  bf_acp__procs_fini();
  bf_acp__shard_reset();
  bf_acp__mcp_profile_reset_cache();
  bf_acp_agy_probe_cache_reset();
  bf_acp_extradirs_reset_cache();
  if (DM_TRUE == g_stAcpMgr.bSchedHeld)
  {
    g_stAcpMgr.bSchedHeld = DM_FALSE;
    bf_svc_sched_release_local();
  }
}

int bf_acp_pool_config_set(dm_in const bf_acp_pool_cfg_st *pstCfg)
{
  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pstCfg))
  {
    return DM_INVALID;
  }
  if ((pstCfg->u32MaxSessions > BF_ACP_MAX_SESSIONS_LIMIT) ||
      (pstCfg->u32IdleCloseSec > BF_ACP_MAX_IDLE_SEC) ||
      (pstCfg->u32ScaleDownSec > BF_ACP_MAX_IDLE_SEC) ||
      (pstCfg->u32MaxLiveProcs > BF_ACP_PROC_MAX))
  {
    return DM_RANGE;
  }
  g_stAcpMgr.stCfg.u32MaxSessions = pstCfg->u32MaxSessions;
  g_stAcpMgr.stCfg.u32IdleCloseSec = pstCfg->u32IdleCloseSec;
  g_stAcpMgr.stCfg.u32HandshakeTimeoutMs = (pstCfg->u32HandshakeTimeoutMs > 0u)
                                               ? pstCfg->u32HandshakeTimeoutMs
                                               : BF_ACP_HANDSHAKE_TIMEOUT_MS;
  g_stAcpMgr.stCfg.u32StopGraceMs =
      (pstCfg->u32StopGraceMs > 0u) ? pstCfg->u32StopGraceMs : BF_ACP_STOP_GRACE_MS;
  g_stAcpMgr.stCfg.u32CancelGraceMs =
      (pstCfg->u32CancelGraceMs > 0u) ? pstCfg->u32CancelGraceMs : BF_ACP_CANCEL_GRACE_MS;
  g_stAcpMgr.stCfg.u32TurnSilenceTimeoutMs =
      (pstCfg->u32TurnSilenceTimeoutMs > 0u) ? pstCfg->u32TurnSilenceTimeoutMs : 600000u;
  g_stAcpMgr.stCfg.u32WatchdogTickMs =
      (pstCfg->u32WatchdogTickMs > 0u) ? pstCfg->u32WatchdogTickMs : BF_ACP_PRESENCE_KEEPALIVE_MS;
  g_stAcpMgr.stCfg.u32SoftMuxCap =
      (pstCfg->u32SoftMuxCap > 0u) ? pstCfg->u32SoftMuxCap : BF_ACP_DEFAULT_SOFT_MUX_CAP;
  g_stAcpMgr.stCfg.u32SharedProcStallMs = (pstCfg->u32SharedProcStallMs > 0u)
                                              ? pstCfg->u32SharedProcStallMs
                                              : BF_ACP_DEFAULT_SHARED_STALL_MS;
  g_stAcpMgr.stCfg.u32ScaleDownSec =
      (pstCfg->u32ScaleDownSec > 0u) ? pstCfg->u32ScaleDownSec : BF_ACP_DEFAULT_SCALE_DOWN_SEC;
  g_stAcpMgr.stCfg.u32MaxLiveProcs =
      (pstCfg->u32MaxLiveProcs > 0u) ? pstCfg->u32MaxLiveProcs : BF_ACP_DEFAULT_MAX_LIVE_PROCS;
  if (DM_TRUE == g_stAcpMgr.bPresenceArmed)
  {
    bf_acp__presence_timer_stop();
    bf_acp__presence_timer_sync();
  }
  bf_acp__sweep_timer_sync();
  return DM_OK;
}

int bf_acp_pool_config_get(dm_out bf_acp_pool_cfg_st *pstOut)
{
  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  *pstOut = g_stAcpMgr.stCfg;
  return DM_OK;
}

/* ========================================================================== */
/* 五厂商命令构建（BF-268 agy turbo / Codex service_tier & 自定义模型）        */
/* ========================================================================== */

int bf_acp_build_cmd(dm_in const bf_acp_cmd_req_st *pstReq, dm_out bf_acp_cmd_spec_st *pstOut)
{
  const bf_cat_vendor_st *pstVendor = NULL;
  const bf_cat_perm_mode_st *pstPerm = NULL;
  const bf_vendor_harness_caps_st *pstHC = NULL;
  const bf_acp_adapter_vtbl_st *pstAdp = NULL;
  const char *pcMode = NULL;
  const char *pcTier = NULL;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((NULL == pstReq) || (NULL == pstOut) || (NULL == pstReq->pcVendor) ||
      ('\0' == pstReq->pcVendor[0]))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));

  pstVendor = bf_cat_vendor_by_id(pstReq->pcVendor);
  pstHC = bf_vendor_harness_caps_by_id(pstReq->pcVendor);
  pstAdp = bf_acp_adapter_get(pstReq->pcVendor);
  if ((NULL == pstVendor) || (NULL == pstHC) || (NULL == pstAdp))
  {
    return BF_CAT_E_VENDOR_UNKNOWN;
  }
  pcMode = ((NULL != pstReq->pcPermMode) && ('\0' != pstReq->pcPermMode[0]))
               ? pstReq->pcPermMode
               : pstVendor->pcDefaultPermMode;
  pstPerm = bf_cat_perm_mode_find(pstVendor->pcID, pcMode);
  if (NULL == pstPerm)
  {
    return DM_INVALID;
  }
  pcTier = (NULL != pstReq->pcServiceTier) ? pstReq->pcServiceTier : "";

  bf_acp__copy_str(pstOut->acVendor, sizeof(pstOut->acVendor), pstVendor->pcID);
  bf_acp__copy_str(pstOut->acPermMode, sizeof(pstOut->acPermMode), pstPerm->pcModeID);
  bf_acp__copy_str(pstOut->acModel, sizeof(pstOut->acModel),
                   ((NULL != pstReq->pcModel) && ('\0' != pstReq->pcModel[0]))
                       ? pstReq->pcModel
                       : pstVendor->pcDefaultModel);
  pstOut->bSkipPerms = pstPerm->bSkipPerms;
  bf_acp__copy_str(pstOut->acExe, sizeof(pstOut->acExe), pstVendor->pcExeName);

  for (u32I = 0u; (u32I < pstVendor->u32ArgCount) && (pstOut->u32ArgCount < BF_ACP_CMD_ARGS_MAX);
       u32I++)
  {
    if (NULL != pstVendor->apcArgs[u32I])
    {
      bf_acp__copy_str(pstOut->aacArgs[pstOut->u32ArgCount], sizeof(pstOut->aacArgs[0]),
                       pstVendor->apcArgs[u32I]);
      pstOut->u32ArgCount++;
    }
  }

  if (NULL != pstAdp->pfFillExtraCmdArgs)
  {
    iRc = pstAdp->pfFillExtraCmdArgs(pstHC, pstPerm, pcTier, pstOut);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  return DM_OK;
}

/* ========================================================================== */
/* 逻辑会话槽申请与共享进程多路复用挂接                                        */
/* ========================================================================== */

static bool_t bf_acp__resolve_vendor_exe(dm_in const char *pcVendor, dm_in const char *pcPrimaryExe,
                                         dm_out char *pcOut, dm_in size_t uCap)
{
  char acCustom[512];
  const bf_cat_vendor_st *pstV = NULL;
  uint32 u32I = 0u;
  bool_t bOverrideOnly = catalog_cli_override_only_mode();

  memset(acCustom, 0, sizeof(acCustom));
  if ((NULL != pcVendor) &&
      (DM_TRUE == catalog_cli_override_get(pcVendor, acCustom, sizeof(acCustom))))
  {
    bool_t bHasSep =
        ((NULL != strchr(acCustom, '/')) || (NULL != strchr(acCustom, '\\'))) ? DM_TRUE : DM_FALSE;
    if (((DM_FALSE == bOverrideOnly) || (DM_TRUE == bHasSep)) &&
        (DM_TRUE == catalog_find_bin_in_path(acCustom, pcOut, uCap)))
    {
      return DM_TRUE;
    }
  }
  if (DM_TRUE == bOverrideOnly)
  {
    return DM_FALSE;
  }
  if ((NULL != pcPrimaryExe) && (DM_TRUE == catalog_find_bin_in_path(pcPrimaryExe, pcOut, uCap)))
  {
    return DM_TRUE;
  }
  pstV = (NULL != pcVendor) ? bf_cat_vendor_by_id(pcVendor) : NULL;
  if (NULL == pstV)
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < pstV->u32ProbeBinCount; u32I++)
  {
    const char *pcCand = pstV->apcProbeBins[u32I];
    if ((NULL != pcCand) && ('\0' != pcCand[0]) &&
        (DM_TRUE == catalog_find_bin_in_path(pcCand, pcOut, uCap)))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bool_t bf_acp__has_matching_bot_slot(dm_in const bf_acp_spawn_req_st *pstReq)
{
  bf_acp_cmd_req_st stCmdReq;
  bf_acp_cmd_spec_st stCmd;
  char acResolvedExe[512];
  char acLaunchFp[65];
  uint32 u32I = 0u;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pstReq))
  {
    return DM_FALSE;
  }
  memset(&stCmdReq, 0, sizeof(stCmdReq));
  stCmdReq.pcVendor = pstReq->pcVendor;
  stCmdReq.pcPermMode = pstReq->pcPermMode;
  stCmdReq.pcModel = pstReq->pcModel;
  stCmdReq.pcServiceTier = pstReq->pcServiceTier;
  if (DM_OK != bf_acp_build_cmd(&stCmdReq, &stCmd))
  {
    return DM_FALSE;
  }
  memset(acResolvedExe, 0, sizeof(acResolvedExe));
  if (DM_FALSE ==
      bf_acp__resolve_vendor_exe(stCmd.acVendor, stCmd.acExe, acResolvedExe, sizeof(acResolvedExe)))
  {
    return DM_FALSE;
  }
  {
    char acMcpProf[24];
    bf_acp__mcp_profile_resolve(pstReq->i64ProjID, pstReq->pcRolePrompt, pstReq->pcMcpProfileOpt,
                                acMcpProf, sizeof(acMcpProf));
    bf_acp__compute_launch_fp_ex(&stCmd, acResolvedExe, pstReq->pcExtraFlags,
                                 pstReq->bRestrictSubagents, acMcpProf, acLaunchFp);
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_slot_st *pstCand = &g_stAcpMgr.astSlots[u32I];
    if (DM_TRUE == bf_acp__slot_matches_key(pstCand, &stCmd, pstReq, acLaunchFp))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void bf_acp__notify_if_boundary_split(dm_in const bf_acp_cmd_spec_st *pstCmd,
                                             dm_in const bf_acp_spawn_req_st *pstReq,
                                             dm_in const char *pcLaunchFp)
{
  uint32 u32I = 0u;

  if ((NULL == pstCmd) || (NULL == pstReq) || (pstReq->i64BotID <= 0))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE != pstS->bUsed) || (pstS->i64BotID != pstReq->i64BotID) ||
        (0 != strcmp(pstS->acVendor, pstCmd->acVendor)))
    {
      continue;
    }
    if (0 != strcmp(pstS->acLaunchFp, pcLaunchFp))
    {
      char acMsg[192];
      (void)snprintf(acMsg, sizeof(acMsg),
                     "权限/启动硬边界已切换为 %s (%s)，已隔离启动独立共享进程，会话将自动续接。",
                     pstCmd->acVendor, pstCmd->acPermMode);
      bf_acp__emit_acp_notice(pstReq->i64ConvID, pstReq->i64BotID, "info",
                              "ACP_PROC_RESTART_BOUNDARY", acMsg);
      return;
    }
  }
}

static void bf_acp__populate_slot_fields(dm_io bf_acp_slot_st *pstSlot,
                                         dm_in const bf_acp_proc_st *pstProc,
                                         dm_in const bf_acp_cmd_spec_st *pstCmd,
                                         dm_in const bf_acp_spawn_req_st *pstReq,
                                         dm_in const char *pcLaunchFp)
{
  const char *pcUseEffort = (NULL != pstReq->pcEffort) ? pstReq->pcEffort : "";

  pstSlot->u32ProcID = pstProc->u32ProcID;
  pstSlot->u32ProcGen = pstProc->u32Gen;
  pstSlot->hProc = pstProc->hProc;
  pstSlot->bSharedMux = pstProc->bSharedMux;
  pstSlot->bViaApiRelay = pstProc->bViaApiRelay;
  pstSlot->stCaps = pstProc->stCaps;
  bf_acp__copy_str(pstSlot->acVendor, sizeof(pstSlot->acVendor), pstCmd->acVendor);
  bf_acp__copy_str(pstSlot->acEnvFp, sizeof(pstSlot->acEnvFp),
                   (NULL != pstReq->pcEnvFp) ? pstReq->pcEnvFp : "");
  bf_acp__copy_str(pstSlot->acLaunchFp, sizeof(pstSlot->acLaunchFp), pcLaunchFp);
  bf_acp__copy_str(pstSlot->acPermMode, sizeof(pstSlot->acPermMode), pstCmd->acPermMode);
  bf_acp__copy_str(pstSlot->acModel, sizeof(pstSlot->acModel), pstCmd->acModel);
  bf_acp__copy_str(pstSlot->acEffort, sizeof(pstSlot->acEffort), pcUseEffort);
  bf_acp__copy_str(pstSlot->acServiceTier, sizeof(pstSlot->acServiceTier), pstCmd->acServiceTier);
  bf_acp__copy_str(pstSlot->acReqPermMode, sizeof(pstSlot->acReqPermMode), pstCmd->acPermMode);
  bf_acp__copy_str(pstSlot->acReqModel, sizeof(pstSlot->acReqModel), pstCmd->acModel);
  bf_acp__copy_str(pstSlot->acReqEffort, sizeof(pstSlot->acReqEffort), pcUseEffort);
  bf_acp__copy_str(pstSlot->acReqServiceTier, sizeof(pstSlot->acReqServiceTier),
                   pstCmd->acServiceTier);
  bf_acp__copy_str(pstSlot->acCwd, sizeof(pstSlot->acCwd),
                   (NULL != pstReq->pcCwd) ? pstReq->pcCwd : "");
  bf_acp__copy_str(pstSlot->acDeviceID, sizeof(pstSlot->acDeviceID),
                   (NULL != pstReq->pcDeviceID) ? pstReq->pcDeviceID : "");
  bf_acp__copy_str(pstSlot->acWantedResumeSessID, sizeof(pstSlot->acWantedResumeSessID),
                   (NULL != pstReq->pcResumeSessID) ? pstReq->pcResumeSessID : "");
  pstSlot->bSkipPerms = pstCmd->bSkipPerms;
  pstSlot->bRestrictSubagents = pstReq->bRestrictSubagents;
  pstSlot->bIsManager = pstReq->bIsManager;
  bf_acp__copy_str(pstSlot->acRoleName, sizeof(pstSlot->acRoleName),
                   (NULL != pstReq->pcRoleName) ? pstReq->pcRoleName : "");
  bf_acp__mcp_profile_resolve(pstReq->i64ProjID, pstReq->pcRolePrompt, pstReq->pcMcpProfileOpt,
                              pstSlot->acMcpProfile, sizeof(pstSlot->acMcpProfile));
  bf_acp__mcp_bind_init_slot(pstSlot, pstReq);
  bf_acp__copy_str(pstSlot->acRolePrompt, sizeof(pstSlot->acRolePrompt),
                   (NULL != pstReq->pcRolePrompt) ? pstReq->pcRolePrompt : "");
  pstSlot->i64CurRoleMs = pstReq->i64RoleUpdatedMs;
  pstSlot->i64CurGlobalMs = pstReq->i64GlobalMemUpdatedMs;
  pstSlot->i64CurBotMs = pstReq->i64BotMemUpdatedMs;
  pstSlot->i64ProjID = pstReq->i64ProjID;
  pstSlot->i64BotID = pstReq->i64BotID;
  pstSlot->i64ConvID = pstReq->i64ConvID;
  pstSlot->u64LastActiveMonoMs = (uint64)bf_now_mono_ms();
  bf_acp__slot_append_req_extra_dirs(pstSlot, pstReq);
}

static int bf_acp__reopen_slot_for_conv(dm_io bf_acp_slot_st *pstSlot,
                                        dm_in const bf_acp_spawn_req_st *pstReq)
{
  bf_acp_proc_st *pstProc = bf_acp__slot_proc(pstSlot);
  int iRc = DM_OK;

  if ((NULL != pstProc) && ('\0' != pstSlot->acNativeSessID[0]) &&
      (DM_FALSE == bf_acp__proc_has_other_slot_with_sess(pstSlot)))
  {
    bf_acp__send_slot_close(pstProc, pstSlot->acNativeSessID);
  }
  if (('\0' != pstSlot->acNativeSessID[0]) &&
      (DM_FALSE == bf_acp__has_other_slot_with_sess(pstSlot)))
  {
    bf_acp__sess_token_revoke_by_sess(pstSlot->i64ProjID, pstSlot->i64BotID,
                                      pstSlot->acNativeSessID);
  }
  bf_acp__slot_revoke_mcp_token(pstSlot);
  pstSlot->i64ConvID = pstReq->i64ConvID;
  pstSlot->acNativeSessID[0] = '\0';
  bf_acp__copy_str(pstSlot->acWantedResumeSessID, sizeof(pstSlot->acWantedResumeSessID),
                   (NULL != pstReq->pcResumeSessID) ? pstReq->pcResumeSessID : "");
  pstSlot->bHandshakeDone = DM_FALSE;
  pstSlot->bTriedSessionLoad = DM_FALSE;
  pstSlot->bSessionLoaded = DM_FALSE;
  pstSlot->bNeedsHistoryFallback = DM_FALSE;
  pstSlot->bL1MemInjected = DM_FALSE;
  pstSlot->bFallbackL1Pending = DM_FALSE;
  pstSlot->i64InjectedRoleMs = 0;
  pstSlot->i64InjectedGlobalMs = 0;
  pstSlot->i64InjectedBotMs = 0;
  pstSlot->bRestrictSubagents = pstReq->bRestrictSubagents;
  pstSlot->bIsManager = pstReq->bIsManager;
  bf_acp__copy_str(pstSlot->acRoleName, sizeof(pstSlot->acRoleName),
                   (NULL != pstReq->pcRoleName) ? pstReq->pcRoleName : "");
  bf_acp__mcp_profile_resolve(pstReq->i64ProjID, pstReq->pcRolePrompt, pstReq->pcMcpProfileOpt,
                              pstSlot->acMcpProfile, sizeof(pstSlot->acMcpProfile));
  bf_acp__mcp_bind_init_slot(pstSlot, pstReq);
  bf_acp__copy_str(pstSlot->acRolePrompt, sizeof(pstSlot->acRolePrompt),
                   (NULL != pstReq->pcRolePrompt) ? pstReq->pcRolePrompt : "");
  pstSlot->i64CurRoleMs = pstReq->i64RoleUpdatedMs;
  pstSlot->i64CurGlobalMs = pstReq->i64GlobalMemUpdatedMs;
  pstSlot->i64CurBotMs = pstReq->i64BotMemUpdatedMs;
  bf_acp__watermark_reset_slot(pstSlot);
  pstSlot->u64LastActiveMonoMs = (uint64)bf_now_mono_ms();

  iRc = bf_acp__slot_open_session(pstSlot);
  if (DM_OK != iRc)
  {
    pstProc = bf_acp__slot_proc(pstSlot);
    if ((NULL != pstProc) && (pstProc->u32ActiveTurns >= pstSlot->u32ActiveTurns))
    {
      pstProc->u32ActiveTurns -= pstSlot->u32ActiveTurns;
    }
    bf_acp__proc_detach_slot(pstSlot, DM_FALSE);
    bf_acp__slot_release_resources_ex(pstSlot, DM_FALSE);
  }
  return iRc;
}

static void bf_acp__drain_stale_codex_profile_slot(dm_in const bf_acp_cmd_spec_st *pstCmd,
                                                   dm_in const bf_acp_spawn_req_st *pstReq,
                                                   dm_in const char *pcLaunchFp,
                                                   dm_io bf_acp_spawn_req_st *pstEffReq,
                                                   dm_out char acMigResumeSess[128])
{
  const char *pcUseEnv = (NULL != pstReq->pcEnvFp) ? pstReq->pcEnvFp : "";
  char acReqProf[24];
  uint32 u32I = 0u;

  if (DM_FALSE == bf_vendor_harness_uses_global_pool(pstCmd->acVendor))
  {
    return;
  }
  bf_acp__mcp_profile_resolve(pstReq->i64ProjID, pstReq->pcRolePrompt, pstReq->pcMcpProfileOpt,
                              acReqProf, sizeof(acReqProf));
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstCand = &g_stAcpMgr.astSlots[u32I];
    const char *pcSlotProf = ('\0' != pstCand->acMcpProfile[0]) ? pstCand->acMcpProfile : "code";
    if ((DM_TRUE != pstCand->bUsed) ||
        (DM_FALSE == bf_vendor_harness_uses_global_pool(pstCand->acVendor)) ||
        (pstCand->i64ProjID != pstReq->i64ProjID) || (pstCand->i64BotID != pstReq->i64BotID) ||
        (0 != strcmp(pstCand->acEnvFp, pcUseEnv)) ||
        (0 != strcmp(pstCand->acLaunchFp, pcLaunchFp)) || (0 == strcmp(pcSlotProf, acReqProf)))
    {
      continue;
    }
    if (DM_TRUE != bf_acp__shard_slot_can_drain_now(pstCand))
    {
      continue;
    }
    if ((pstReq->i64ConvID > 0) && (pstCand->i64ConvID == pstReq->i64ConvID) &&
        ('\0' != pstCand->acNativeSessID[0]) &&
        ((NULL == pstEffReq->pcResumeSessID) || ('\0' == pstEffReq->pcResumeSessID[0])))
    {
      bf_acp__copy_str(acMigResumeSess, 128u, pstCand->acNativeSessID);
      pstEffReq->pcResumeSessID = acMigResumeSess;
    }
    bf_acp__shard_drain_migrating_slot(pstCand);
  }
}

static bool_t
bf_acp__acquire_try_hot_hit(dm_in const bf_acp_cmd_spec_st *pstCmd,
                            dm_in const bf_acp_spawn_req_st *pstReq, dm_in const char *pcLaunchFp,
                            dm_io bf_acp_spawn_req_st *pstEffReq, dm_out char acMigResumeSess[128],
                            dm_out bf_acp_slot_st **ppstReopenOut, dm_out uint32 *pu32SlotIDOut)
{
  bf_acp_slot_st *pstHit = NULL;
  const bf_acp_proc_st *pstHitProc = NULL;
  int64 i64TargetOwner = 0;
  bool_t bNeedMig = DM_FALSE;
  uint32 u32I = 0u;

  *ppstReopenOut = NULL;
  acMigResumeSess[0] = '\0';
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstCand = &g_stAcpMgr.astSlots[u32I];
    if (DM_TRUE != bf_acp__slot_matches_key(pstCand, pstCmd, pstReq, pcLaunchFp))
    {
      continue;
    }
    if ((NULL != pstReq->pcResumeSessID) && ('\0' != pstReq->pcResumeSessID[0]) &&
        (0 != strcmp(pstCand->acNativeSessID, pstReq->pcResumeSessID)))
    {
      if (NULL == *ppstReopenOut)
      {
        *ppstReopenOut = pstCand;
      }
      continue;
    }
    pstHit = pstCand;
    break;
  }
  if (NULL != pstHit)
  {
    bf_acp__copy_str(acMigResumeSess, 128u, pstHit->acNativeSessID);
  }
  i64TargetOwner =
      bf_acp__shard_resolve_owner_proj(pstReq->i64ProjID, pstReq->u32ProjActiveBotCount, NULL);
  if (NULL == pstHit)
  {
    bf_acp__drain_stale_codex_profile_slot(pstCmd, pstReq, pcLaunchFp, pstEffReq, acMigResumeSess);
    return DM_FALSE;
  }
  if (DM_FALSE == pstHit->bUsed)
  {
    if (((NULL == pstEffReq->pcResumeSessID) || ('\0' == pstEffReq->pcResumeSessID[0])) &&
        ('\0' != acMigResumeSess[0]))
    {
      pstEffReq->pcResumeSessID = acMigResumeSess;
    }
    *ppstReopenOut = NULL;
    return DM_FALSE;
  }
  pstHitProc = bf_acp__slot_proc(pstHit);
  bNeedMig = ((DM_TRUE == pstHit->bPendingMigrate) || (DM_TRUE == pstHit->bForceReopenAfterTurn) ||
              (DM_TRUE == bf_acp__mcp_bind_slot_stale(pstHit, pstReq)) ||
              ((i64TargetOwner > 0) && (NULL != pstHitProc) &&
               (DM_FALSE == bf_vendor_harness_uses_global_pool(pstHitProc->acVendor)) &&
               (DM_TRUE == pstHitProc->bSharedMux) && (0 == pstHitProc->i64OwnerProjID)))
                 ? DM_TRUE
                 : DM_FALSE;
  if ((DM_TRUE == bNeedMig) && (DM_TRUE == bf_acp__shard_slot_can_drain_now(pstHit)))
  {
    if (((NULL == pstEffReq->pcResumeSessID) || ('\0' == pstEffReq->pcResumeSessID[0])) &&
        ('\0' != acMigResumeSess[0]))
    {
      pstEffReq->pcResumeSessID = acMigResumeSess;
    }
    bf_acp__shard_drain_migrating_slot(pstHit);
    *ppstReopenOut = NULL;
    return DM_FALSE;
  }
  if (DM_TRUE == bNeedMig)
  {
    pstHit->bPendingMigrate = DM_TRUE;
  }
  if (pstReq->i64ConvID > 0)
  {
    pstHit->i64ConvID = pstReq->i64ConvID;
  }
  pstHit->bAsyncFenced = DM_FALSE;
  bf_acp__async_fence_bot_other_slots(pstHit->i64BotID, pstHit->u32SlotID, "slot_switch");
  pstHit->u64LastActiveMonoMs = (uint64)bf_now_mono_ms();
  *pu32SlotIDOut = pstHit->u32SlotID;
  return DM_TRUE;
}

static bool_t bf_acp__has_busy_slot_conflict(dm_in const bf_acp_spawn_req_st *pstReq,
                                             dm_in const bf_acp_cmd_spec_st *pstCmd,
                                             dm_in const char *pcLaunchFp)
{
  uint32 u32I = 0u;
  bool_t bHasSess =
      ((NULL != pstReq) && (NULL != pstReq->pcResumeSessID) && ('\0' != pstReq->pcResumeSessID[0]))
          ? DM_TRUE
          : DM_FALSE;

  if ((NULL == pstReq) || (NULL == pstCmd))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    bool_t bHardBusy = DM_FALSE;
    bool_t bOpening = DM_FALSE;
    bool_t bSameBot = DM_FALSE;
    bool_t bSameLaunch = DM_FALSE;
    bool_t bSameSess = DM_FALSE;
    if (DM_TRUE != pstS->bUsed)
    {
      continue;
    }
    bHardBusy =
        ((pstS->u32ActiveTurns > 0u) || (DM_TRUE == pstS->bSessionLoading)) ? DM_TRUE : DM_FALSE;
    bOpening = ((BF_ACP_ST_HANDSHAKING == pstS->eState) || (BF_ACP_ST_STARTING == pstS->eState))
                   ? DM_TRUE
                   : DM_FALSE;
    if ((DM_FALSE == bHardBusy) && (DM_FALSE == bOpening) && (DM_FALSE == pstS->bCancellingTurn))
    {
      continue;
    }
    bSameBot =
        ((pstReq->i64BotID > 0) && (pstS->i64BotID == pstReq->i64BotID)) ? DM_TRUE : DM_FALSE;
    bSameLaunch = ((0 == strcmp(pstS->acVendor, pstCmd->acVendor)) && (NULL != pcLaunchFp) &&
                   (0 == strcmp(pstS->acLaunchFp, pcLaunchFp)))
                      ? DM_TRUE
                      : DM_FALSE;
    if (DM_TRUE == bHasSess)
    {
      bSameSess = ((0 == strcmp(pstS->acNativeSessID, pstReq->pcResumeSessID)) ||
                   (0 == strcmp(pstS->acWantedResumeSessID, pstReq->pcResumeSessID)))
                      ? DM_TRUE
                      : DM_FALSE;
    }
    if ((DM_TRUE == bSameSess) || ((DM_TRUE == bSameBot) && (DM_TRUE == bHardBusy)) ||
        ((DM_TRUE == bSameBot) && (DM_TRUE == bOpening) && (DM_TRUE == bSameLaunch)))
    {
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "ACQUIRE_SLOT_BUSY",
                                    .i64BotID = pstS->i64BotID,
                                    .u32SlotID = pstS->u32SlotID}),
                  "state=%d active=%u cancelling=%d loading=%d req_bot=%lld sess=%s",
                  (int)pstS->eState, (unsigned)pstS->u32ActiveTurns, (int)pstS->bCancellingTurn,
                  (int)pstS->bSessionLoading, (long long)pstReq->i64BotID,
                  (DM_TRUE == bHasSess) ? pstReq->pcResumeSessID : "");
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

int bf_acp_acquire_slot(dm_in const bf_acp_spawn_req_st *pstReq, dm_out uint32 *pu32SlotIDOut)
{
  bf_acp_cmd_req_st stCmdReq;
  bf_acp_cmd_spec_st stCmd;
  bf_acp_spawn_req_st stEffReq;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_slot_st *pstSameConvReopen = NULL;
  bf_acp_proc_st *pstProc = NULL;
  char acResolvedExe[512];
  char acLaunchFp[65];
  char acMigResumeSess[128];
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pstReq) || (NULL == pu32SlotIDOut))
  {
    return DM_INVALID;
  }
  if (DM_TRUE == g_bAcpSwitching)
  {
    return DM_BUSY;
  }
  *pu32SlotIDOut = 0u;
  stEffReq = *pstReq;

  memset(&stCmdReq, 0, sizeof(stCmdReq));
  stCmdReq.pcVendor = pstReq->pcVendor;
  stCmdReq.pcPermMode = pstReq->pcPermMode;
  stCmdReq.pcModel = pstReq->pcModel;
  stCmdReq.pcServiceTier = pstReq->pcServiceTier;
  iRc = bf_acp_build_cmd(&stCmdReq, &stCmd);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_TRUE == bf_acp__updater_is_vendor_busy(stCmd.acVendor))
  {
    return DM_BUSY;
  }
  memset(acResolvedExe, 0, sizeof(acResolvedExe));
  if (DM_FALSE ==
      bf_acp__resolve_vendor_exe(stCmd.acVendor, stCmd.acExe, acResolvedExe, sizeof(acResolvedExe)))
  {
    return BF_PROC_E_BIN_MISSING;
  }
  if ((DM_TRUE == bf_vendor_harness_exclude_gemini_api(stCmd.acVendor)) &&
      (DM_TRUE == bf_acp__is_excluded_gemini_api(acResolvedExe)))
  {
    return BF_PROC_E_BIN_MISSING;
  }
  {
    char acMcpProf[24];
    bf_acp__mcp_profile_resolve(pstReq->i64ProjID, pstReq->pcRolePrompt, pstReq->pcMcpProfileOpt,
                                acMcpProf, sizeof(acMcpProf));
    bf_acp__compute_launch_fp_ex(&stCmd, acResolvedExe, pstReq->pcExtraFlags,
                                 pstReq->bRestrictSubagents, acMcpProf, acLaunchFp);
  }

  /* BF-639 E-2 + BF-371: 同 Bot 或同 sessionId 存在在途/取消/握手/加载槽位时硬拒 DM_BUSY */
  if (DM_TRUE == bf_acp__has_busy_slot_conflict(pstReq, &stCmd, acLaunchFp))
  {
    return DM_BUSY;
  }

  /* 1. BF-622 F-1a + BF-644-B：按单脑唯一键热命中该 Bot 唯一热槽，并在空闲边界无损迁移 */
  if (DM_TRUE == bf_acp__acquire_try_hot_hit(&stCmd, pstReq, acLaunchFp, &stEffReq, acMigResumeSess,
                                             &pstSameConvReopen, pu32SlotIDOut))
  {
    return DM_OK;
  }

  /* 1b. 同会话显式切不同 session_id：重开该槽并吊销旧会话令牌 */
  if ((NULL != pstSameConvReopen) && (DM_TRUE == pstSameConvReopen->bUsed) &&
      (DM_OK == bf_acp__reopen_slot_for_conv(pstSameConvReopen, &stEffReq)))
  {
    pstSameConvReopen->bAsyncFenced = DM_FALSE;
    bf_acp__async_fence_bot_other_slots(pstSameConvReopen->i64BotID, pstSameConvReopen->u32SlotID,
                                        "slot_reopen");
    *pu32SlotIDOut = pstSameConvReopen->u32SlotID;
    return DM_OK;
  }

  /* 2. 分配空闲逻辑槽（256 槽满池时触发全池 LRU 淘汰最老空闲槽，不吊销其会话令牌） */
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    if (DM_TRUE != g_stAcpMgr.astSlots[u32I].bUsed)
    {
      pstSlot = &g_stAcpMgr.astSlots[u32I];
      break;
    }
  }
  if (NULL == pstSlot)
  {
    pstSlot = bf_acp__pool_evict_lru_idle_slot();
  }
  if (NULL == pstSlot)
  {
    return BF_PROC_E_FULL;
  }
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = (uint32)(pstSlot - g_stAcpMgr.astSlots) + 1u;
  pstSlot->u32Gen = ++g_stAcpMgr.u32NextSlotGen;
  pstSlot->eState = BF_ACP_ST_STARTING;
  pstSlot->hProc = BF_PROC_H_INVALID;

  bf_acp__notify_if_boundary_split(&stCmd, &stEffReq, acLaunchFp);
  iRc = bf_acp__proc_acquire(&stCmd, &stEffReq, acResolvedExe, acLaunchFp, &pstProc);
  if (DM_OK != iRc)
  {
    pstSlot->eState = BF_ACP_ST_GONE;
    pstSlot->bUsed = DM_FALSE;
    return iRc;
  }
  bf_acp__populate_slot_fields(pstSlot, pstProc, &stCmd, &stEffReq, acLaunchFp);
  bf_acp__async_fence_bot_other_slots(pstSlot->i64BotID, pstSlot->u32SlotID, "slot_switch");
  pstSlot->eState = BF_ACP_ST_HANDSHAKING;

  /* 3. 若底层共享进程已 READY，立即发 session/load 或 session/new；否则待 initialize 完成后自动唤醒
   */
  if (BF_ACP_ST_READY == pstProc->eState)
  {
    iRc = bf_acp__slot_open_session(pstSlot);
    if (DM_OK != iRc)
    {
      bf_acp__proc_detach_slot(pstSlot, DM_FALSE);
      bf_acp__slot_release_resources_ex(pstSlot, DM_FALSE);
      return iRc;
    }
  }
  *pu32SlotIDOut = pstSlot->u32SlotID;
  return DM_OK;
}

/* ========================================================================== */
/* 槽位视图查询、环境排空与空闲回收                                            */
/* ========================================================================== */

static void bf_acp__fill_slot_view(dm_in const bf_acp_slot_st *pstSlot,
                                   dm_out bf_acp_slot_view_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->u32SlotID = pstSlot->u32SlotID;
  pstOut->eState = pstSlot->eState;
  pstOut->hProc = pstSlot->hProc;
  bf_acp__copy_str(pstOut->acVendor, sizeof(pstOut->acVendor), pstSlot->acVendor);
  bf_acp__copy_str(pstOut->acEnvFp, sizeof(pstOut->acEnvFp), pstSlot->acEnvFp);
  bf_acp__copy_str(pstOut->acPermMode, sizeof(pstOut->acPermMode), pstSlot->acPermMode);
  bf_acp__copy_str(pstOut->acModel, sizeof(pstOut->acModel), pstSlot->acModel);
  bf_acp__copy_str(pstOut->acEffort, sizeof(pstOut->acEffort), pstSlot->acEffort);
  bf_acp__copy_str(pstOut->acServiceTier, sizeof(pstOut->acServiceTier), pstSlot->acServiceTier);
  bf_acp__copy_str(pstOut->acNativeSessID, sizeof(pstOut->acNativeSessID), pstSlot->acNativeSessID);
  bf_acp__copy_str(pstOut->acCwd, sizeof(pstOut->acCwd), pstSlot->acCwd);
  pstOut->bSkipPerms = pstSlot->bSkipPerms;
  pstOut->stCaps = pstSlot->stCaps;
  pstOut->u32ActiveTurns = pstSlot->u32ActiveTurns;
  pstOut->u64LastActiveMonoMs = pstSlot->u64LastActiveMonoMs;
  pstOut->u32ProcID = pstSlot->u32ProcID;
  pstOut->bSharedMux = pstSlot->bSharedMux;
  pstOut->u32TurnCount = pstSlot->u32TurnCount;
  pstOut->u32WatermarkPct = pstSlot->u32WatermarkPct;
  pstOut->u32WatermarkLevel = pstSlot->u32WatermarkLevel;
  pstOut->u32CompactCount = pstSlot->u32CompactCount;
  pstOut->u8WatermarkZone = pstSlot->u8WatermarkZone;
  {
    const bf_acp_proc_st *pstProc = bf_acp__slot_proc(pstSlot);
    pstOut->i64OwnerProjID = (NULL != pstProc) ? pstProc->i64OwnerProjID : 0;
  }
  pstOut->bPendingMigrate = pstSlot->bPendingMigrate;
}

int bf_acp_slot_get(dm_in uint32 u32SlotID, dm_out bf_acp_slot_view_st *pstOut)
{
  bf_acp_slot_st *pstSlot = bf_acp__slot_by_id(u32SlotID);
  if ((NULL == pstSlot) || (NULL == pstOut))
  {
    return (NULL == pstOut) ? DM_INVALID : DM_NOT_FOUND;
  }
  bf_acp__fill_slot_view(pstSlot, pstOut);
  return DM_OK;
}

int bf_acp_pool_list(dm_out bf_acp_slot_view_st *pastOut, dm_in uint32 u32Cap,
                     dm_out uint32 *pu32Count)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pu32Count))
  {
    return DM_INVALID;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    if (DM_TRUE != g_stAcpMgr.astSlots[u32I].bUsed)
    {
      continue;
    }
    if ((NULL != pastOut) && (u32Cnt < u32Cap))
    {
      bf_acp__fill_slot_view(&g_stAcpMgr.astSlots[u32I], &pastOut[u32Cnt]);
    }
    u32Cnt++;
  }
  *pu32Count = u32Cnt;
  return DM_OK;
}

int bf_acp_pool_on_env_changed(dm_in const char *pcVendorOpt, dm_in const char *pcNewEnvFp)
{
  if (DM_TRUE != g_stAcpMgr.bInited)
  {
    return DM_INVALID;
  }
  return bf_acp__procs_on_env_changed(pcVendorOpt, pcNewEnvFp);
}

uint32 bf_acp_pool_sweep_idle(dm_in uint64 u64NowMonoMs)
{
  if (DM_TRUE != g_stAcpMgr.bInited)
  {
    return 0u;
  }
  return bf_acp__procs_sweep_idle(u64NowMonoMs);
}

/* ========================================================================== */
/* 发送 Prompt、取消轮次、停槽与原生 /compact 探测                             */
/* ========================================================================== */

int bf_acp__build_prompt_text_block(dm_io bf_acp_slot_st *pstSlotOpt,
                                    dm_in const bf_acp_prompt_req_st *pstReq, dm_in int64 i64BotID,
                                    dm_in int64 i64ConvID, dm_io char **ppcBuf, dm_io size_t *puLen,
                                    dm_io size_t *puCap, dm_out bool_t *pbHasText)
{
  char *pcFullText = NULL;
  size_t uFullLen = 0u;
  size_t uFullCap = 0u;
  const char *pcUseText = (NULL != pstReq->pcText) ? pstReq->pcText : "";
  bool_t bHasAtts =
      ((NULL != pstReq->pastAttachments) && (pstReq->u32AttachmentCount > 0u)) ? DM_TRUE : DM_FALSE;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  *pbHasText = DM_FALSE;
  if ((NULL != pstSlotOpt) || (i64BotID > 0) || (i64ConvID > 0))
  {
    iRc = bf_acp__guard_build_prompt_zones(pstSlotOpt, pstReq, i64BotID, i64ConvID, &pcFullText,
                                           &uFullLen, &uFullCap);
    if ((DM_OK == iRc) && (uFullLen > 0u) && ('\0' != pcUseText[0]))
    {
      iRc = bf_acp__sb_append_cstr(&pcFullText, &uFullLen, &uFullCap, "\n\n");
    }
  }
  if ((DM_OK == iRc) && ('\0' != pcUseText[0]))
  {
    iRc = bf_acp__sb_append_cstr(&pcFullText, &uFullLen, &uFullCap, pcUseText);
  }
  for (u32I = 0u; (DM_OK == iRc) && (DM_TRUE == bHasAtts) && (u32I < pstReq->u32AttachmentCount);
       u32I++)
  {
    const bf_acp_attach_item_st *pstA = &pstReq->pastAttachments[u32I];
    const char *pcName = ('\0' != pstA->acName[0]) ? pstA->acName : "attachment";
    const char *pcMime =
        ('\0' != pstA->acMimeType[0]) ? pstA->acMimeType : "application/octet-stream";
    char acLine[2048];
    if (('\0' != pstA->acPath[0]) && (NULL != strstr(pcUseText, pstA->acPath)))
    {
      continue;
    }
    if (uFullLen > 0u)
    {
      iRc = bf_acp__sb_append_cstr(&pcFullText, &uFullLen, &uFullCap, "\n");
    }
    if (DM_OK != iRc)
    {
      break;
    }
    if ('\0' != pstA->acPath[0])
    {
      (void)snprintf(acLine, sizeof(acLine),
                     "[\xE9\x99\x84\xE4\xBB\xB6: %s | %s | %llu | path: %s]", pcName, pcMime,
                     (unsigned long long)pstA->u64SizeBytes, pstA->acPath);
    }
    else
    {
      (void)snprintf(acLine, sizeof(acLine), "[\xE9\x99\x84\xE4\xBB\xB6: %s | %s | %llu]", pcName,
                     pcMime, (unsigned long long)pstA->u64SizeBytes);
    }
    iRc = bf_acp__sb_append_cstr(&pcFullText, &uFullLen, &uFullCap, acLine);
  }
  if ((DM_OK == iRc) && (uFullLen > 0u))
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "{\"type\":\"text\",\"text\":");
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pcFullText);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "}");
      *pbHasText = DM_TRUE;
    }
  }
  if (NULL != pcFullText)
  {
    dm_free_tag(pcFullText);
  }
  return iRc;
}

int bf_acp__append_prompt_audios(dm_in const bf_acp_slot_st *pstSlot,
                                 dm_in const bf_acp_prompt_req_st *pstReq,
                                 dm_in bool_t bHasTextBlock, dm_io char **ppcBuf,
                                 dm_io size_t *puLen, dm_io size_t *puCap,
                                 dm_out bf_acp_prompt_res_st *pstRes)
{
  uint32 u32I = 0u;
  int iRc = DM_OK;

  for (u32I = 0u; (DM_OK == iRc) && (u32I < pstReq->u32AudioCount); u32I++)
  {
    bf_acp_audio_req_st stAudioReq = pstReq->pastAudios[u32I];
    bf_acp_audio_block_st stBlock;
    bool_t bNeedComma = ((u32I > 0u) || (DM_TRUE == bHasTextBlock)) ? DM_TRUE : DM_FALSE;

    if (DM_TRUE != pstSlot->stCaps.bCapAudio)
    {
      stAudioReq.bCapAudio = DM_FALSE;
    }
    memset(&stBlock, 0, sizeof(stBlock));
    iRc = bf_acp_build_audio_block(&stAudioReq, &stBlock);
    if (DM_OK != iRc)
    {
      break;
    }
    if (DM_TRUE == bNeedComma)
    {
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, stBlock.pcJsonBlock);
    }
    if (DM_TRUE == stBlock.bDowngraded)
    {
      pstRes->u32AudioDowngradedCount++;
      bf_acp__copy_str(pstRes->acLastDowngradeReason, sizeof(pstRes->acLastDowngradeReason),
                       stBlock.acReason);
    }
    else
    {
      pstRes->u32AudioSentCount++;
    }
    bf_acp_audio_block_free(&stBlock);
  }
  return iRc;
}

static int bf_acp__build_codex_turn_start_json(dm_io bf_acp_slot_st *pstSlot,
                                               dm_in const bf_acp_prompt_req_st *pstReq,
                                               dm_in uint64 u64ReqID, dm_in int64 i64UseBot,
                                               dm_in int64 i64UseConv, dm_io char **ppcBuf,
                                               dm_io size_t *puLen, dm_io size_t *puCap,
                                               dm_io bf_acp_prompt_res_st *pstRes)
{
  char acHead[256];
  bool_t bHasTextBlock = DM_FALSE;
  int iRc = DM_OK;

  (void)snprintf(acHead, sizeof(acHead),
                 "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"turn/start\",\"params\":{"
                 "\"threadId\":",
                 (unsigned long long)u64ReqID);
  iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, acHead);
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstSlot->acNativeSessID);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"input\":[");
  }
  if (DM_OK == iRc)
  {
    bf_acp_slot_st *pstGuardSlot = (DM_FALSE == pstSlot->bSilentRetireTurn) ? pstSlot : NULL;
    iRc = bf_acp__build_prompt_text_block(pstGuardSlot, pstReq, i64UseBot, i64UseConv, ppcBuf,
                                          puLen, puCap, &bHasTextBlock);
  }
  if ((DM_OK == iRc) && (NULL != pstReq->pastAttachments) && (pstReq->u32AttachmentCount > 0u))
  {
    iRc = bf_acp__codex_append_input_images(pstReq->pastAttachments, pstReq->u32AttachmentCount,
                                            bHasTextBlock, ppcBuf, puLen, puCap,
                                            &pstRes->u32ImageSentCount);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__codex_append_turn_tail(pstSlot, ppcBuf, puLen, puCap);
  }
  return iRc;
}

static int bf_acp__build_acp_prompt_json(dm_io bf_acp_slot_st *pstSlot,
                                         dm_in const bf_acp_prompt_req_st *pstReq,
                                         dm_in uint64 u64ReqID, dm_in int64 i64UseBot,
                                         dm_in int64 i64UseConv, dm_io char **ppcBuf,
                                         dm_io size_t *puLen, dm_io size_t *puCap,
                                         dm_io bf_acp_prompt_res_st *pstRes)
{
  char acHead[256];
  bool_t bHasTextBlock = DM_FALSE;
  int iRc = DM_OK;

  (void)snprintf(acHead, sizeof(acHead),
                 "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"session/prompt\",\"params\":{"
                 "\"sessionId\":",
                 (unsigned long long)u64ReqID);
  iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, acHead);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstSlot->acNativeSessID);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"prompt\":[");
  if (DM_OK == iRc)
  {
    bf_acp_slot_st *pstGuardSlot = (DM_FALSE == pstSlot->bSilentRetireTurn) ? pstSlot : NULL;
    iRc = bf_acp__build_prompt_text_block(pstGuardSlot, pstReq, i64UseBot, i64UseConv, ppcBuf,
                                          puLen, puCap, &bHasTextBlock);
  }
  if (DM_OK == iRc)
    iRc =
        bf_acp__append_prompt_audios(pstSlot, pstReq, bHasTextBlock, ppcBuf, puLen, puCap, pstRes);
  if ((DM_OK == iRc) && (NULL != pstReq->pastAttachments) && (pstReq->u32AttachmentCount > 0u))
  {
    bool_t bNeedComma =
        ((DM_TRUE == bHasTextBlock) || (pstReq->u32AudioCount > 0u)) ? DM_TRUE : DM_FALSE;
    iRc = bf_acp__append_attachment_blocks(
        pstSlot, pstReq->pastAttachments, pstReq->u32AttachmentCount, bNeedComma, ppcBuf, puLen,
        puCap, &pstRes->u32ImageSentCount, &pstRes->u32ResourceLinkCount);
  }
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "]}}");
  return iRc;
}

int bf_acp_send_prompt(dm_in const bf_acp_prompt_req_st *pstReq,
                       dm_out bf_acp_prompt_res_st *pstResOpt)
{
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_proc_st *pstProc = NULL;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint64 u64ReqID = 0u;
  bf_acp_prompt_res_st stRes;
  int64 i64UseBot = 0;
  int64 i64UseConv = 0;
  int iRc = DM_OK;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pstReq))
    return DM_INVALID;
  if (DM_TRUE == g_bAcpSwitching)
    return DM_BUSY;
  pstSlot = bf_acp__slot_by_id(pstReq->u32SlotID);
  if (NULL == pstSlot)
    return DM_NOT_FOUND;
  if (DM_TRUE == pstSlot->bAsyncStreamActive)
    bf_acp__async_seal_active(pstSlot, DM_FALSE, "new_prompt");
  if ((BF_ACP_ST_READY != pstSlot->eState) || (pstSlot->u32ActiveTurns > 0u) ||
      (DM_TRUE == pstSlot->bCancellingTurn))
    return DM_BUSY;
  pstProc = bf_acp__slot_proc(pstSlot);
  if (NULL == pstProc)
    return BF_PROC_E_GONE;

  memset(&stRes, 0, sizeof(stRes));
  if (DM_FALSE == pstSlot->bSilentRetireTurn)
  {
    i64UseBot = (pstReq->i64BotID > 0) ? pstReq->i64BotID : pstSlot->i64BotID;
    i64UseConv = (pstReq->i64ConvID > 0) ? pstReq->i64ConvID : pstSlot->i64ConvID;
  }
  u64ReqID = g_stAcpMgr.u64NextRpcID++;
  if (DM_TRUE == bf_acp__is_codex_vendor(pstSlot->acVendor))
  {
    iRc = bf_acp__build_codex_turn_start_json(pstSlot, pstReq, u64ReqID, i64UseBot, i64UseConv,
                                              &pcBuf, &uLen, &uCap, &stRes);
  }
  else
  {
    iRc = bf_acp__build_acp_prompt_json(pstSlot, pstReq, u64ReqID, i64UseBot, i64UseConv, &pcBuf,
                                        &uLen, &uCap, &stRes);
  }
  if (DM_OK != iRc)
  {
    if (NULL != pcBuf)
      dm_free_tag(pcBuf);
    return iRc;
  }

  if (pstReq->i64ProjID > 0)
  {
    pstSlot->i64ProjID = pstReq->i64ProjID;
  }
  if (pstReq->i64ConvID > 0)
  {
    pstSlot->i64ConvID = pstReq->i64ConvID;
    if ((NULL != pstReq->pcConvKindOpt) && ('\0' != pstReq->pcConvKindOpt[0]))
      bf_acp__copy_str(pstSlot->acLastChannelKind, sizeof(pstSlot->acLastChannelKind),
                       pstReq->pcConvKindOpt);
    if ((NULL != pstReq->pcConvKindOpt) && (0 == strcmp(pstReq->pcConvKindOpt, "dm_human")))
    {
      int64 i64PrevOrigin = pstSlot->i64LastAsyncOriginConvID;
      pstSlot->i64LastAsyncOriginConvID = pstReq->i64ConvID;
      if ((DM_TRUE == pstSlot->bAsyncSubagentArmed) && (i64PrevOrigin > 0) &&
          (i64PrevOrigin != pstReq->i64ConvID))
      {
        pstSlot->bAsyncSubagentArmed = DM_FALSE;
        pstSlot->u64HeldAsyncPromptReqID = 0u;
      }
    }
  }
  if (pstReq->i64BotID > 0)
  {
    pstSlot->i64BotID = pstReq->i64BotID;
  }
  pstSlot->bAsyncFenced = DM_FALSE;
  pstSlot->acActiveCodexTurnID[0] = '\0';
  pstSlot->i64ActiveTurnID = pstReq->i64TurnID;
  bf_acp__telemetry_on_prompt_start(pstSlot);
  pstSlot->i64CompactionMsgID = 0;
  pstSlot->bCancellingTurn = DM_FALSE;
  pstSlot->u32SteerChainCount = 0u;
  bf_acp__slot_clear_prompt_reqs(pstSlot);
  (void)bf_acp__slot_push_prompt_route(pstSlot, u64ReqID, pstSlot->i64ConvID,
                                       pstSlot->i64ActiveTurnID, pstReq->i64MsgID, 0);
  pstSlot->u32ActiveTurns++;
  pstSlot->u64LastActiveMonoMs = (uint64)bf_now_mono_ms();
  pstProc->u32ActiveTurns++;
  pstProc->u64LastActiveMonoMs = pstSlot->u64LastActiveMonoMs;

  iRc = bf_acp__send_line(pstSlot, pcBuf, uLen);
  dm_free_tag(pcBuf);
  bf_acp_handoff_on_prompt_result(i64UseBot, i64UseConv, iRc);
  if (DM_OK != iRc)
  {
    (void)bf_acp__slot_remove_prompt_req(pstSlot, u64ReqID);
    if (pstSlot->u32ActiveTurns > 0u)
    {
      pstSlot->u32ActiveTurns--;
    }
    if (pstProc->u32ActiveTurns > 0u)
    {
      pstProc->u32ActiveTurns--;
    }
    return iRc;
  }
  if (NULL != pstResOpt)
  {
    stRes.u64RpcReqID = u64ReqID;
    *pstResOpt = stRes;
  }
  return DM_OK;
}

int bf_acp_cancel_turn(dm_in uint32 u32SlotID, dm_in int64 i64TurnID)
{
  bf_acp_slot_st *pstSlot = bf_acp__slot_by_id(u32SlotID);
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  int64 i64EffTurn = 0;
  int iRc = DM_OK;

  if (NULL == pstSlot)
  {
    return DM_NOT_FOUND;
  }
  i64EffTurn = (i64TurnID > 0) ? i64TurnID : pstSlot->i64ActiveTurnID;
  /* BF-371: 先立即释放挂起的权限审批与 sec_gate_pending（防僵尸审批卡并让子进程立即解阻塞） */
  bf_acp__perm_waits_cancel_slot(u32SlotID, "turn_cancelled");
  if ((i64EffTurn > 0) || (pstSlot->i64BotID > 0))
  {
    (void)gate_todo_cancel_by_turn(i64EffTurn, pstSlot->i64BotID, "turn_cancelled");
  }
  if (DM_TRUE == bf_acp__is_codex_vendor(pstSlot->acVendor))
  {
    pstSlot->bCancellingTurn = DM_TRUE;
    iRc = bf_acp__codex_send_turn_interrupt(pstSlot);
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "CANCEL_TURN",
                                  .i64ConvID = pstSlot->i64ConvID,
                                  .i64BotID = pstSlot->i64BotID,
                                  .i64TurnID = i64EffTurn,
                                  .u32SlotID = u32SlotID,
                                  .i32Rc = iRc}),
                "state=%d active=%u cancelling=1", (int)pstSlot->eState,
                (unsigned)pstSlot->u32ActiveTurns);
    bf_acp__slot_start_timer(pstSlot, 2u, g_stAcpMgr.stCfg.u32CancelGraceMs);
    return iRc;
  }
  iRc = bf_acp__sb_append_cstr(
      &pcBuf, &uLen, &uCap,
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/cancel\",\"params\":{\"sessionId\":");
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstSlot->acNativeSessID);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}}");
  }
  if (DM_OK != iRc)
  {
    if (NULL != pcBuf)
    {
      dm_free_tag(pcBuf);
    }
    return iRc;
  }
  iRc = bf_acp__send_line(pstSlot, pcBuf, uLen);
  dm_free_tag(pcBuf);
  pstSlot->bCancellingTurn = DM_TRUE;
  BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "CANCEL_TURN",
                                .i64ConvID = pstSlot->i64ConvID,
                                .i64BotID = pstSlot->i64BotID,
                                .i64TurnID = i64EffTurn,
                                .u32SlotID = u32SlotID,
                                .i32Rc = iRc}),
              "state=%d active=%u cancelling=1", (int)pstSlot->eState,
              (unsigned)pstSlot->u32ActiveTurns);
  bf_acp__slot_start_timer(pstSlot, 2u, g_stAcpMgr.stCfg.u32CancelGraceMs);
  return iRc;
}

int bf_acp_stop_slot(dm_in uint32 u32SlotID)
{
  bf_acp_slot_st *pstSlot = bf_acp__slot_by_id(u32SlotID);
  bf_acp_proc_st *pstProc = NULL;
  bool_t bProcDraining = DM_FALSE;
  bool_t bRevokeTok = DM_TRUE;
  bool_t bStopProc = DM_FALSE;

  if (NULL == pstSlot)
  {
    return DM_NOT_FOUND;
  }
  pstProc = bf_acp__slot_proc(pstSlot);
  if (NULL != pstProc)
  {
    bProcDraining = (BF_ACP_ST_DRAINING == pstProc->eState) ? DM_TRUE : DM_FALSE;
    bRevokeTok = ((DM_FALSE == bProcDraining) || (DM_TRUE == pstSlot->bForceRevokeTokenOnStop))
                     ? DM_TRUE
                     : DM_FALSE;
    if ((DM_FALSE == pstProc->bSharedMux) ||
        ((pstProc->u32AttachedSlots <= 1u) &&
         ((DM_TRUE == bProcDraining) || (DM_FALSE == bf_acp__proc_is_primary(pstProc)))))
    {
      bStopProc = DM_TRUE;
    }
  }
  if (DM_TRUE == bStopProc)
  {
    pstSlot->eState = BF_ACP_ST_STOPPING;
    if (DM_TRUE == bRevokeTok)
    {
      if (('\0' != pstSlot->acNativeSessID[0]) &&
          (DM_FALSE == bf_acp__has_other_slot_with_sess(pstSlot)))
      {
        bf_acp__sess_token_revoke_by_sess(pstSlot->i64ProjID, pstSlot->i64BotID,
                                          pstSlot->acNativeSessID);
      }
      bf_acp__slot_revoke_mcp_token(pstSlot);
    }
    bf_acp__perm_waits_cancel_slot(u32SlotID, "slot_stopped");
    return bf_acp__proc_stop(pstProc);
  }
  if ((NULL != pstProc) && (pstProc->u32ActiveTurns >= pstSlot->u32ActiveTurns))
  {
    pstProc->u32ActiveTurns -= pstSlot->u32ActiveTurns;
  }
  bf_acp__proc_detach_slot(pstSlot, DM_TRUE);
  bf_acp__slot_release_resources_ex(pstSlot, bRevokeTok);
  return DM_OK;
}
