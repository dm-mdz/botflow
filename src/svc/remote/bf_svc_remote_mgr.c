/**
 * @file    bf_svc_remote_mgr.c
 * @brief   BF-652 Afar_C 远程桌面控制面生命周期、6412 门禁、60s 票据 TTL 与异步 IPC 调度。
 */

#define DM_LOG_MOD "svc.remote.mgr"

#include "bf_svc_remote_priv.h"

#include <string.h>

bf_remote_mgr_st g_stRemoteMgr;
static bf_sched_deadline_st s_stIpcTmo;
static bf_sched_deadline_st s_stForceKillDl;
static bool_t s_bPendingViewProfile = DM_FALSE;
static bf_remote_view_profile_et s_ePendingViewProfile = BF_REMOTE_PROFILE_FULL;

void bf_svc_remote_set_pending_view_profile(dm_in bool_t bHas,
                                            dm_in bf_remote_view_profile_et eProfile)
{
  s_bPendingViewProfile = bHas;
  s_ePendingViewProfile = eProfile;
}

bool_t bf_svc_remote_take_pending_view_profile(dm_out bf_remote_view_profile_et *peOut)
{
  bool_t bHas = s_bPendingViewProfile;
  if ((DM_TRUE == bHas) && (NULL != peOut))
    *peOut = s_ePendingViewProfile;
  s_bPendingViewProfile = DM_FALSE;
  return bHas;
}

void bf_remote__reset_pend(void)
{
  bf_sched_deadline_rearm(&s_stIpcTmo, DM_FALSE, 0u);
  s_bPendingViewProfile = DM_FALSE;
  dm_crypto_zero(g_stRemoteMgr.stPend.stOpenRes.acMasterKeyB64, BF_REMOTE_MASTER_B64_CAP);
  memset(&g_stRemoteMgr.stPend, 0, sizeof(g_stRemoteMgr.stPend));
}

void bf_remote__clear_session(dm_in const char *pcPushState, dm_in const char *pcReason)
{
  if (DM_TRUE == bf_svc_remote_relay_is_active())
  {
    bf_remote_relay_stats_st stRStats;
    bf_svc_remote_relay_get_stats(&stRStats);
    DM_LOG_INFO("REMOTE_RELAY_CLOSED tx=%llu rx=%llu drop_non_idr=%llu drop_bad=%llu",
                (unsigned long long)stRStats.u64TxFrames, (unsigned long long)stRStats.u64RxFrames,
                (unsigned long long)stRStats.u64DroppedNonIdr,
                (unsigned long long)stRStats.u64DroppedMalformed);
    bf_svc_remote_relay_stop();
  }
  if ('\0' != g_stRemoteMgr.stSess.acSessionHex[0])
    bf_remote__replay_add(g_stRemoteMgr.stSess.acSessionHex);
  bf_remote__release_cua_lock_if_owned();
  if (NULL != pcPushState)
    bf_remote__emit_state_event(pcPushState, pcReason);
  memset(&g_stRemoteMgr.stSess, 0, sizeof(g_stRemoteMgr.stSess));
  g_stRemoteMgr.stSess.eState = BF_REMOTE_ST_IDLE;
  g_stRemoteMgr.i64TicketExpiresAtMs = 0;
  g_stRemoteMgr.i64LastStreamActivityMs = 0;
  g_stRemoteMgr.i64SidecarIdleSinceMs = bf_remote__now_ms();
}

static void bf_remote__close_and_clear(dm_in const char *pcPushState, dm_in const char *pcReason)
{
  (void)bf_remote__ipc_send_close(0u, g_stRemoteMgr.stSess.acSessionHex, DM_TRUE, DM_TRUE,
                                  pcReason);
  bf_remote__clear_session(pcPushState, pcReason);
}

static void bf_remote__set_sc_state(dm_in const char *pcState)
{
  bf_str_copy(g_stRemoteMgr.acSidecarState, sizeof(g_stRemoteMgr.acSidecarState), pcState);
}

void bf_remote__complete_pend_err(dm_in int iRc)
{
  bf_remote_ipc_pend_st stP = g_stRemoteMgr.stPend;
  bf_remote__reset_pend();
  if (BF_REMOTE_IPC_PEND_OPEN == stP.u8Kind)
  {
    bf_remote__clear_session("closed", "open_failed");
    dm_crypto_zero(stP.stOpenRes.acMasterKeyB64, BF_REMOTE_MASTER_B64_CAP);
    if (NULL != stP.pfOpen)
      stP.pfOpen(iRc, NULL, stP.pvUser);
  }
  else if (BF_REMOTE_IPC_PEND_CLOSE == stP.u8Kind)
  {
    bf_remote__clear_session("closed", "close_tmo");
    if (NULL != stP.pfClose)
      stP.pfClose(iRc, stP.acCloseSid, stP.i64CloseDurationMs, stP.pvUser);
  }
  else if (((BF_REMOTE_IPC_PEND_DISPLAY == stP.u8Kind) ||
            (BF_REMOTE_IPC_PEND_POLICY == stP.u8Kind)) &&
           (NULL != stP.pfView))
    stP.pfView(iRc, NULL, stP.pvUser);
  else if ((BF_REMOTE_IPC_PEND_STATUS == stP.u8Kind) && (NULL != stP.pfStatus))
  {
    bf_remote_status_st stSt;
    bf_remote__fill_status(DM_TRUE, &stSt);
    stP.pfStatus(DM_OK, &stSt, stP.pvUser);
  }
  else if ((BF_REMOTE_IPC_PEND_REQ_PERMS == stP.u8Kind) && (NULL != stP.pfStatus))
    stP.pfStatus(iRc, NULL, stP.pvUser);
}

static void bf_remote__on_ipc_timeout(dm_io void *pvUser)
{
  (void)pvUser;
  if (BF_REMOTE_IPC_PEND_NONE != g_stRemoteMgr.stPend.u8Kind)
    bf_remote__complete_pend_err(DM_TIMEOUT);
}

static void bf_remote__on_force_kill_due(dm_io void *pvUser)
{
  (void)pvUser;
  if (DM_TRUE == bf_remote__sidecar_is_running())
  {
    bf_remote__sidecar_stop(DM_TRUE);
    bf_remote__set_sc_state("stopped");
  }
}

static void bf_remote__on_sched_watchdog(dm_in const bf_sched_fire_ctx_st *pstCtx,
                                         dm_io void *pvUser)
{
  (void)pstCtx;
  (void)pvUser;
  bf_svc_remote_on_tick(bf_remote__now_ms());
}

static void bf_remote__watchdog_ensure_armed(void)
{
  bf_sched_job_req_st stReq = {.pcKey = "remote.watchdog",
                               .eScope = BF_SCHED_SCOPE_LOCAL_ONLY,
                               .u32DelayMs = 1000u,
                               .u32RepeatMs = 1000u,
                               .bUnrefAllowed = DM_TRUE,
                               .pfCb = bf_remote__on_sched_watchdog};
  if (0u == g_stRemoteMgr.u32WatchdogJobID)
    (void)sched_schedule(&stReq, &g_stRemoteMgr.u32WatchdogJobID);
}

static uint64 bf_remote__begin_pend(dm_in uint8 u8Kind, dm_io void *pvUser)
{
  uint64 u64ReqID = g_stRemoteMgr.u64NextIpcReqID++;
  memset(&g_stRemoteMgr.stPend, 0, sizeof(g_stRemoteMgr.stPend));
  g_stRemoteMgr.stPend.u8Kind = u8Kind;
  g_stRemoteMgr.stPend.u64ReqID = u64ReqID;
  g_stRemoteMgr.stPend.pvUser = pvUser;
  bf_sched_deadline_rearm(&s_stIpcTmo, DM_TRUE, bf_now_mono_ms() + (uint64)BF_REMOTE_IPC_TMO_MS);
  return u64ReqID;
}

static int bf_remote__guard_sid_req(dm_in const char *pcSidHex, dm_in bool_t bNeedTakeover)
{
  if ((DM_TRUE != g_stRemoteMgr.bInited) || (NULL == pcSidHex))
    return DM_INVALID;
  if ((DM_TRUE == bNeedTakeover) && (DM_TRUE != bf_remote__is_takeover_allowed()))
    return DM_PERM;
  if ((DM_TRUE != g_stRemoteMgr.stSess.bActive) ||
      (0 != strcmp(pcSidHex, g_stRemoteMgr.stSess.acSessionHex)))
    return DM_NOT_FOUND;
  return (BF_REMOTE_IPC_PEND_NONE != g_stRemoteMgr.stPend.u8Kind) ? DM_BUSY : DM_OK;
}

int bf_svc_remote_init(void)
{
  bf_sched_job_req_st stReq = {.pcKey = "remote.watchdog",
                               .eScope = BF_SCHED_SCOPE_LOCAL_ONLY,
                               .u32DelayMs = 1000u,
                               .u32RepeatMs = 1000u,
                               .bUnrefAllowed = DM_TRUE,
                               .pfCb = bf_remote__on_sched_watchdog};
  if (DM_TRUE == g_stRemoteMgr.bInited)
    return DM_OK;
  memset(&g_stRemoteMgr, 0, sizeof(g_stRemoteMgr));
  g_stRemoteMgr.bInited = DM_TRUE;
  g_stRemoteMgr.u64NextIpcReqID = 1u;
  bf_remote__set_sc_state("stopped");
  bf_str_copy(g_stRemoteMgr.acSidecarVer, sizeof(g_stRemoteMgr.acSidecarVer),
              BF_REMOTE_SIDECAR_DEFAULT_VER);
  bf_remote__sidecar_register_default();
  bf_sched_deadline_init(&s_stIpcTmo, bf_remote__on_ipc_timeout, NULL);
  bf_sched_deadline_init(&s_stForceKillDl, bf_remote__on_force_kill_due, NULL);
  (void)sched_schedule(&stReq, &g_stRemoteMgr.u32WatchdogJobID);
  return DM_OK;
}

void bf_svc_remote_shutdown(void)
{
  if (DM_TRUE != g_stRemoteMgr.bInited)
    return;
  (void)bf_remote__verify_gen_bump();
  if (BF_REMOTE_IPC_PEND_NONE != g_stRemoteMgr.stPend.u8Kind)
    bf_remote__complete_pend_err(DM_CANCELLED);
  if (0u != g_stRemoteMgr.u32WatchdogJobID)
    (void)sched_cancel(g_stRemoteMgr.u32WatchdogJobID);
  bf_svc_remote_relay_stop();
  bf_sched_deadline_fini(&s_stIpcTmo);
  bf_sched_deadline_fini(&s_stForceKillDl);
  bf_remote__release_cua_lock_if_owned();
  bf_remote__sidecar_stop(DM_TRUE);
  bf_remote__sidecar_drain_shutdown(500u);
  bf_remote__sidecar_reset_default_state();
  bf_remote__diag_rl_reset();
  dm_crypto_zero(&g_stRemoteMgr.stPend, sizeof(g_stRemoteMgr.stPend));
  memset(&g_stRemoteMgr, 0, sizeof(g_stRemoteMgr));
}

static bool_t bf_remote__valid_bounds(dm_in uint16 u16W, dm_in uint16 u16H, dm_in uint16 u16Fps)
{
  return ((u16W >= 320u) && (u16W <= 7680u) && (u16H >= 240u) && (u16H <= 4320u) &&
          (u16Fps >= 15u) && (u16Fps <= 120u))
             ? DM_TRUE
             : DM_FALSE;
}

uint64 bf_remote__init_open_sess(dm_in const bf_remote_open_req_st *pstN,
                                 dm_in const char *pcSidHex, dm_in const char *pcMasterB64,
                                 dm_in bf_remote_open_cb pfDone, dm_io void *pvUser)
{
  bf_remote_session_view_st *pstS = &g_stRemoteMgr.stSess;
  bf_remote_open_res_st *pstR = &g_stRemoteMgr.stPend.stOpenRes;
  int64 i64Now = bf_remote__now_ms();
  uint64 u64ReqID = bf_remote__begin_pend(BF_REMOTE_IPC_PEND_OPEN, pvUser);
  memset(pstS, 0, sizeof(*pstS));
  pstS->bActive = DM_TRUE;
  pstS->eState = BF_REMOTE_ST_STARTING;
  bf_str_copy(pstS->acSessionHex, BF_REMOTE_SID_HEX_CAP, pcSidHex);
  bf_str_copy(pstS->acViewerDevID, sizeof(pstS->acViewerDevID), pstN->acViewerDevID);
  bf_str_copy(pstS->acViewerName, sizeof(pstS->acViewerName), pstN->acViewerName);
  bf_str_copy(pstS->acViewerForm, sizeof(pstS->acViewerForm),
              ('\0' != pstN->acViewerForm[0]) ? pstN->acViewerForm : "desktop");
  pstS->eInputMode = pstN->eInputMode;
  pstS->eViewProfile = pstN->eViewProfile;
  pstS->bClipboardSync = pstN->bClipboardSync;
  pstS->u32DisplayID = pstN->u32DisplayID;
  pstS->u16Width = pstN->u16MaxWidth;
  pstS->u16Height = pstN->u16MaxHeight;
  pstS->u16Fps = pstN->u16Fps;
  pstS->bChroma444 = pstN->bChroma444;
  pstS->bNoCursor = pstN->bNoCursor;
  pstS->bAudioDown = pstN->bAudioDown;
  pstS->bAudioUp = pstN->bAudioUp;
  pstS->i64StartedAtMs = i64Now;
  g_stRemoteMgr.i64TicketExpiresAtMs = i64Now + BF_REMOTE_TICKET_TTL_MS;
  g_stRemoteMgr.i64SidecarIdleSinceMs = 0;
  bf_remote__watchdog_ensure_armed();
  g_stRemoteMgr.stPend.pfOpen = pfDone;
  bf_str_copy(pstR->acSessionHex, BF_REMOTE_SID_HEX_CAP, pcSidHex);
  bf_str_copy(pstR->acMasterKeyB64, BF_REMOTE_MASTER_B64_CAP, pcMasterB64);
  pstR->i64TicketExpiresAtMs = g_stRemoteMgr.i64TicketExpiresAtMs;
  pstR->bChroma444 = pstN->bChroma444;
  pstR->bNoCursor = pstN->bNoCursor;
  pstR->eInputMode = pstN->eInputMode;
  pstR->eViewProfile = pstN->eViewProfile;
  pstR->bClipboardSync = pstN->bClipboardSync;
  if (NULL != g_stRemoteMgr.stHooks.pfGetHostMeta)
    g_stRemoteMgr.stHooks.pfGetHostMeta(pstR->acHostDevID, sizeof(pstR->acHostDevID),
                                        pstR->acHostOs, sizeof(pstR->acHostOs), pstR->aacHostAddrs,
                                        &pstR->u32HostAddrCount);
  return u64ReqID;
}

int bf_svc_remote_open_async(dm_in const bf_remote_open_req_st *pstReq,
                             dm_in bf_remote_open_cb pfDone, dm_io void *pvUser)
{
  uint8 au8Sid[BF_REMOTE_SID_BYTES], au8Master[BF_REMOTE_MASTER_KEY_BYTES];
  char acSidHex[BF_REMOTE_SID_HEX_CAP], acMasterB64[BF_REMOTE_MASTER_B64_CAP];
  bf_remote_open_req_st stNorm;
  int iRc = DM_OK;
  if ((DM_TRUE != g_stRemoteMgr.bInited) || (NULL == pstReq) || ('\0' == pstReq->acViewerDevID[0]))
    return DM_INVALID;
  if (DM_TRUE != bf_remote__is_takeover_allowed())
    return DM_PERM;
  if (BF_REMOTE_IPC_PEND_NONE != g_stRemoteMgr.stPend.u8Kind)
    return DM_BUSY;
  stNorm = *pstReq;
  if (BF_REMOTE_PROFILE_MINI == stNorm.eViewProfile)
  {
    stNorm.u16MaxWidth = (0u == stNorm.u16MaxWidth) ? 1280u : stNorm.u16MaxWidth;
    stNorm.u16MaxHeight = (0u == stNorm.u16MaxHeight) ? 720u : stNorm.u16MaxHeight;
    stNorm.u16Fps = (0u == stNorm.u16Fps) ? 30u : stNorm.u16Fps;
  }
  else
  {
    stNorm.u16MaxWidth = (0u == stNorm.u16MaxWidth) ? 1920u : stNorm.u16MaxWidth;
    stNorm.u16MaxHeight = (0u == stNorm.u16MaxHeight) ? 1080u : stNorm.u16MaxHeight;
    stNorm.u16Fps = (0u == stNorm.u16Fps) ? 60u : stNorm.u16Fps;
  }
  if (DM_TRUE != bf_remote__valid_bounds(stNorm.u16MaxWidth, stNorm.u16MaxHeight, stNorm.u16Fps))
    return DM_INVALID;
  if (DM_TRUE == g_stRemoteMgr.stSess.bActive)
  {
    if (DM_TRUE != pstReq->bForceTakeover)
      return DM_BUSY;
    bf_remote__close_and_clear("closed", "preempted_by_new_viewer");
  }
  if ((DM_OK != dm_crypto_random(au8Sid, sizeof(au8Sid))) ||
      (DM_OK != dm_crypto_random(au8Master, sizeof(au8Master))))
  {
    dm_crypto_zero(au8Master, sizeof(au8Master));
    return DM_IO;
  }
  bf_remote__encode_hex(au8Sid, sizeof(au8Sid), acSidHex);
  bf_remote__encode_b64(au8Master, sizeof(au8Master), acMasterB64);
  dm_crypto_zero(au8Master, sizeof(au8Master));
  if (DM_TRUE == bf_svc_remote_sid_is_replayed(acSidHex))
    iRc = DM_BUSY;
  else if ((DM_TRUE == bf_remote__sidecar_is_default_ops()) &&
           (DM_FALSE == bf_remote__sidecar_is_running()))
  {
    iRc = bf_remote__verify_and_open_async(&stNorm, acSidHex, acMasterB64, pfDone, pvUser);
    dm_crypto_zero(acMasterB64, sizeof(acMasterB64));
    return iRc;
  }
  else
  {
    bf_remote__set_sc_state("starting");
    iRc = bf_remote__sidecar_start(bf_remote__ipc_on_line, NULL);
    bf_remote__set_sc_state((DM_OK == iRc) ? "running" : "stopped");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_remote__ipc_send_open(
        bf_remote__init_open_sess(&stNorm, acSidHex, acMasterB64, pfDone, pvUser), acSidHex,
        acMasterB64, &stNorm);
    if (DM_OK != iRc)
    {
      bf_remote__reset_pend();
      bf_remote__clear_session("closed", "ipc_send_failed");
    }
  }
  dm_crypto_zero(acMasterB64, sizeof(acMasterB64));
  return iRc;
}

int bf_svc_remote_close_async(dm_in uint32 u32CallerRole, dm_in const char *pcSessionHexOpt,
                              dm_in const char *pcViewerDevOpt, dm_in const char *pcReason,
                              dm_in bf_remote_close_cb pfDone, dm_io void *pvUser)
{
  const char *pcR = (NULL != pcReason) ? pcReason : "user_close";
  const char *pcSid = g_stRemoteMgr.stSess.acSessionHex;
  int64 i64Dur = 0;
  if (DM_TRUE != g_stRemoteMgr.bInited)
    return DM_INVALID;
  if ((DM_TRUE != g_stRemoteMgr.stSess.bActive) ||
      ((NULL != pcSessionHexOpt) && ('\0' != pcSessionHexOpt[0]) &&
       (0 != strcmp(pcSessionHexOpt, pcSid))))
    return DM_NOT_FOUND;
  if ((NULL != pcViewerDevOpt) && ('\0' != pcViewerDevOpt[0]) &&
      (0 != strcmp(pcViewerDevOpt, g_stRemoteMgr.stSess.acViewerDevID)))
    return DM_PERM;
  if ((0u != (u32CallerRole & BF_REMOTE_ROLE_MOBILE_BIT)) &&
      ((NULL == pcSessionHexOpt) || (0 != strcmp(pcSessionHexOpt, pcSid))) &&
      ((NULL == pcViewerDevOpt) ||
       (0 != strcmp(pcViewerDevOpt, g_stRemoteMgr.stSess.acViewerDevID))))
    return DM_PERM;
  if (BF_REMOTE_IPC_PEND_NONE != g_stRemoteMgr.stPend.u8Kind)
    return DM_BUSY;
  i64Dur = bf_remote__now_ms() - g_stRemoteMgr.stSess.i64StartedAtMs;
  i64Dur = (i64Dur < 0) ? 0 : i64Dur;
  g_stRemoteMgr.stSess.eState = BF_REMOTE_ST_CLOSING;
  {
    char acSidSnap[BF_REMOTE_SID_HEX_CAP];
    uint64 u64ReqID = bf_remote__begin_pend(BF_REMOTE_IPC_PEND_CLOSE, pvUser);
    bf_str_copy(acSidSnap, sizeof(acSidSnap), pcSid);
    bf_str_copy(g_stRemoteMgr.stPend.acCloseSid, sizeof(g_stRemoteMgr.stPend.acCloseSid), pcSid);
    g_stRemoteMgr.stPend.pfClose = pfDone;
    g_stRemoteMgr.stPend.i64CloseDurationMs = i64Dur;
    if (DM_OK != bf_remote__ipc_send_close(u64ReqID, pcSid, DM_TRUE, DM_TRUE, pcR))
    {
      bf_remote__reset_pend();
      bf_remote__clear_session("closed", pcR);
      if (NULL != pfDone)
        pfDone(DM_OK, acSidSnap, i64Dur, pvUser);
    }
  }
  return DM_OK;
}

int bf_svc_remote_display_set_async(dm_in const bf_remote_display_req_st *pstReq,
                                    dm_in bf_remote_view_cb pfDone, dm_io void *pvUser)
{
  bf_remote_display_req_st stEff;
  int iRc = (NULL == pstReq) ? DM_INVALID : bf_remote__guard_sid_req(pstReq->acSessionHex, DM_TRUE);
  uint64 u64ReqID = 0u;
  if (DM_OK != iRc)
    return iRc;
  if (DM_TRUE != bf_remote__valid_bounds(pstReq->u16MaxWidth, pstReq->u16MaxHeight, pstReq->u16Fps))
    return DM_INVALID;
  stEff = *pstReq;
  if (DM_TRUE != stEff.bHasNoCursor)
    stEff.bNoCursor =
        (DM_TRUE == g_stRemoteMgr.stSess.bActive) ? g_stRemoteMgr.stSess.bNoCursor : DM_TRUE;
  u64ReqID = bf_remote__begin_pend(BF_REMOTE_IPC_PEND_DISPLAY, pvUser);
  g_stRemoteMgr.stPend.pfView = pfDone;
  g_stRemoteMgr.stPend.stPendingDisplay = stEff;
  bf_svc_remote_set_pending_view_profile(stEff.bHasViewProfile, stEff.eViewProfile);
  iRc = bf_remote__ipc_send_display_set(u64ReqID, &stEff);
  if (DM_OK != iRc)
    bf_remote__reset_pend();
  return iRc;
}

int bf_svc_remote_input_policy_set_async(dm_in const bf_remote_input_policy_req_st *pstReq,
                                         dm_in bf_remote_view_cb pfDone, dm_io void *pvUser)
{
  bf_remote_input_policy_req_st stEff;
  int iRc = (NULL == pstReq)
                ? DM_INVALID
                : bf_remote__guard_sid_req(
                      pstReq->acSessionHex,
                      (BF_REMOTE_IN_VIEW_ONLY != pstReq->eInputMode) ? DM_TRUE : DM_FALSE);
  uint64 u64ReqID = 0u;
  if (DM_OK != iRc)
    return iRc;
  stEff = *pstReq;
  if (BF_REMOTE_IN_VIEW_ONLY == stEff.eInputMode)
    stEff.bReleaseModifiers = DM_TRUE;
  u64ReqID = bf_remote__begin_pend(BF_REMOTE_IPC_PEND_POLICY, pvUser);
  g_stRemoteMgr.stPend.pfView = pfDone;
  g_stRemoteMgr.stPend.bPendingTakeoverLock =
      (BF_REMOTE_IN_HUMAN_EXCLUSIVE == stEff.eInputMode) ? DM_TRUE : DM_FALSE;
  g_stRemoteMgr.stPend.stPendingPolicy = stEff;
  iRc = bf_remote__ipc_send_input_policy(u64ReqID, &stEff);
  if (DM_OK != iRc)
    bf_remote__reset_pend();
  return iRc;
}

int bf_svc_remote_status_get_async(dm_in bool_t bIncludeDisplays, dm_in bf_remote_status_cb pfDone,
                                   dm_io void *pvUser)
{
  bf_remote_status_st stSt;
  if (DM_TRUE != g_stRemoteMgr.bInited)
    return DM_INVALID;
  if ((DM_TRUE == bIncludeDisplays) && (DM_TRUE == bf_remote__sidecar_is_running()) &&
      ((0u == g_stRemoteMgr.u32DisplayCount) || (DM_FALSE == g_stRemoteMgr.stCaps.bHasCaps)) &&
      (BF_REMOTE_IPC_PEND_NONE == g_stRemoteMgr.stPend.u8Kind))
  {
    uint64 u64ReqID = bf_remote__begin_pend(BF_REMOTE_IPC_PEND_STATUS, pvUser);
    g_stRemoteMgr.stPend.pfStatus = pfDone;
    if (DM_OK == bf_remote__ipc_send_enum_displays(u64ReqID))
      return DM_OK;
    bf_remote__reset_pend();
  }
  bf_remote__fill_status(bIncludeDisplays, &stSt);
  if (NULL != pfDone)
    pfDone(DM_OK, &stSt, pvUser);
  return DM_OK;
}

uint64 bf_remote__init_req_perms_pend(dm_in bf_remote_status_cb pfDone, dm_io void *pvUser)
{
  uint64 u64ReqID = bf_remote__begin_pend(BF_REMOTE_IPC_PEND_REQ_PERMS, pvUser);
  g_stRemoteMgr.stPend.pfStatus = pfDone;
  bf_remote__watchdog_ensure_armed();
  return u64ReqID;
}

int bf_svc_remote_request_permissions_async(dm_in const char *pcPerm,
                                            dm_in bf_remote_status_cb pfDone, dm_io void *pvUser)
{
  const char *pcEff = ((NULL != pcPerm) && ('\0' != pcPerm[0])) ? pcPerm : "accessibility";
  uint64 u64ReqID = 0u;
  int iRc = DM_OK;

  if (DM_TRUE != g_stRemoteMgr.bInited)
    return DM_INVALID;
  if ((0 != strcmp(pcEff, "accessibility")) && (0 != strcmp(pcEff, "screen_capture")) &&
      (0 != strcmp(pcEff, "both")))
    return DM_INVALID;
  if (BF_REMOTE_IPC_PEND_NONE != g_stRemoteMgr.stPend.u8Kind)
    return DM_BUSY;
  if (DM_TRUE != bf_remote__sidecar_is_running())
  {
    if (DM_TRUE == bf_remote__sidecar_is_default_ops())
      return bf_remote__verify_and_req_perms_async(pcEff, pfDone, pvUser);
    bf_remote__set_sc_state("starting");
    iRc = bf_remote__sidecar_start(bf_remote__ipc_on_line, NULL);
    bf_remote__set_sc_state((DM_OK == iRc) ? "running" : "stopped");
    if (DM_OK != iRc)
      return iRc;
    if (DM_FALSE == g_stRemoteMgr.stSess.bActive)
      g_stRemoteMgr.i64SidecarIdleSinceMs = bf_remote__now_ms();
  }
  u64ReqID = bf_remote__init_req_perms_pend(pfDone, pvUser);
  iRc = bf_remote__ipc_send_request_permissions(u64ReqID, pcEff);
  if (DM_OK != iRc)
    bf_remote__reset_pend();
  return iRc;
}

bool_t bf_svc_remote_last_stderr(dm_out char *pcOut, dm_in size_t uCap)
{
  uint32 u32Last = 0u;

  if ((NULL == pcOut) || (0u == uCap))
    return DM_FALSE;
  pcOut[0] = '\0';
  if ((DM_TRUE != g_stRemoteMgr.bInited) || (0u == g_stRemoteMgr.u32StderrCount))
    return DM_FALSE;
  u32Last =
      (g_stRemoteMgr.u32StderrHead + BF_REMOTE_STDERR_RING_CAP - 1u) % BF_REMOTE_STDERR_RING_CAP;
  bf_str_copy(pcOut, uCap, g_stRemoteMgr.aacStderrRing[u32Last]);
  return ('\0' != pcOut[0]) ? DM_TRUE : DM_FALSE;
}

int bf_svc_remote_disconnect_all(dm_in const char *pcReason)
{
  const char *pcR = (NULL != pcReason) ? pcReason : "policy_disconnect_all";
  int iDisc = 0;
  if (DM_TRUE != g_stRemoteMgr.bInited)
    return 0;
  bf_svc_remote_relay_stop();
  if (BF_REMOTE_IPC_PEND_NONE != g_stRemoteMgr.stPend.u8Kind)
    bf_remote__complete_pend_err(DM_PERM);
  if (DM_TRUE == g_stRemoteMgr.stSess.bActive)
  {
    iDisc = 1;
    bf_remote__close_and_clear("disconnected_by_policy", pcR);
  }
  if (DM_TRUE == bf_remote__sidecar_is_running())
    bf_sched_deadline_rearm(&s_stForceKillDl, DM_TRUE,
                            bf_now_mono_ms() + (uint64)BF_REMOTE_FORCE_KILL_MS);
  return iDisc;
}

void bf_svc_remote_on_tick(dm_in int64 i64NowMs)
{
  const bf_remote_session_view_st *pstS = &g_stRemoteMgr.stSess;
  if (DM_TRUE != g_stRemoteMgr.bInited)
    return;
  if ((DM_TRUE == pstS->bActive) && (BF_REMOTE_ST_WAIT_HANDSHAKE == pstS->eState) &&
      (g_stRemoteMgr.i64TicketExpiresAtMs > 0) && (i64NowMs >= g_stRemoteMgr.i64TicketExpiresAtMs))
    bf_remote__close_and_clear("closed", "ticket_expired");
  else if ((DM_TRUE == pstS->bActive) && (BF_REMOTE_ST_STREAMING == pstS->eState) &&
           (g_stRemoteMgr.i64LastStreamActivityMs > 0) &&
           ((i64NowMs - g_stRemoteMgr.i64LastStreamActivityMs) >= BF_REMOTE_IDLE_REAP_MS))
    bf_remote__close_and_clear("closed", "idle_timeout");
  else if ((DM_FALSE == pstS->bActive) && (DM_TRUE == bf_remote__sidecar_is_running()) &&
           (g_stRemoteMgr.i64SidecarIdleSinceMs > 0) &&
           ((i64NowMs - g_stRemoteMgr.i64SidecarIdleSinceMs) >= BF_REMOTE_SIDECAR_KEEPALIVE_MS))
  {
    bf_remote__sidecar_stop(DM_FALSE);
    bf_remote__set_sc_state("stopped");
    g_stRemoteMgr.i64SidecarIdleSinceMs = 0;
  }
  /* S1227-040440: disarm periodic watchdog once completely idle (<0.5% idle CPU) */
  if ((DM_FALSE == pstS->bActive) && (DM_FALSE == bf_remote__sidecar_is_running()) &&
      (DM_FALSE == bf_svc_remote_relay_is_active()) &&
      (BF_REMOTE_IPC_PEND_NONE == g_stRemoteMgr.stPend.u8Kind) &&
      (0u != g_stRemoteMgr.u32WatchdogJobID))
  {
    (void)sched_cancel(g_stRemoteMgr.u32WatchdogJobID);
    g_stRemoteMgr.u32WatchdogJobID = 0u;
  }
}

void bf_remote__mgr_on_sidecar_exit(dm_in int iExitCode, dm_in int iSig)
{
  (void)iExitCode;
  (void)iSig;
  bf_remote__set_sc_state("crashed");
  if (BF_REMOTE_IPC_PEND_NONE != g_stRemoteMgr.stPend.u8Kind)
    bf_remote__complete_pend_err(DM_IO);
  if (DM_TRUE == g_stRemoteMgr.stSess.bActive)
    bf_remote__clear_session("crashed", "sidecar_exit");
  g_stRemoteMgr.i64SidecarIdleSinceMs = 0;
}
