/**
 ******************************************************************************
 * @file    bf_api_acp_recovery.c
 * @brief   BF-277 切会话 session/load 续聊与优雅降级、chat_session_ref 持久化、
 *          session/close 释放，以及上下文黄金水位监测与平滑交接（handoff_summary）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.rec"

#include "bf_api_acp_handoff_ctx.h"
#include "bf_api_acp_priv.h"
#include "common/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"

#include <dm/crypto.h>
#include <dm/fs_util.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <string.h>

static bf_dfx_rl_bucket_st g_stAcpRecOkRlBkt;
static bf_dfx_rl_bucket_st g_stAcpRecFailRlBkt;
static bf_dfx_rl_bucket_st g_stMuxRxOverflowRlBkt;

/* ========================================================================== */
/* 1. 会话打开（优先 session/load，失败不杀共享进程自动降级 session/new）       */
/* ========================================================================== */

bool_t bf_acp__proc_rx_prepare_chunk(dm_io bf_acp_proc_st *pstProc, dm_io const uint8 **ppu8Data,
                                     dm_io uint32 *pu32Len)
{
  const uint8 *pu8Data = NULL;
  uint32 u32Len = 0u;

  if ((NULL == pstProc) || (NULL == ppu8Data) || (NULL == *ppu8Data) || (NULL == pu32Len) ||
      (0u == *pu32Len))
  {
    return DM_FALSE;
  }
  pu8Data = *ppu8Data;
  u32Len = *pu32Len;
  if (DM_TRUE == pstProc->bRxDiscardUntilNl)
  {
    const uint8 *pu8Nl = (const uint8 *)memchr(pu8Data, '\n', (size_t)u32Len);
    if (NULL == pu8Nl)
    {
      return DM_FALSE;
    }
    u32Len -= (uint32)((size_t)(pu8Nl - pu8Data) + 1u);
    pu8Data = pu8Nl + 1u;
    pstProc->bRxDiscardUntilNl = DM_FALSE;
    if (0u == u32Len)
    {
      return DM_FALSE;
    }
  }
  if (((pstProc->uRxLen - pstProc->uRxOff) + (size_t)u32Len) > BF_ACP_RX_LINE_MAX)
  {
    const uint8 *pu8Nl = (const uint8 *)memchr(pu8Data, '\n', (size_t)u32Len);
    BF_DFX_WARN_RL(&g_stMuxRxOverflowRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "MUX_RX_OVERFLOW"}),
                   "proc=%u vendor=%s len=%llu add=%u cap=%u", (unsigned)pstProc->u32ProcID,
                   pstProc->acVendor, (unsigned long long)(pstProc->uRxLen - pstProc->uRxOff),
                   (unsigned)u32Len, (unsigned)BF_ACP_RX_LINE_MAX);
    pstProc->uRxOff = 0u;
    pstProc->uRxLen = 0u;
    if (NULL != pstProc->pcRxBuf)
    {
      pstProc->pcRxBuf[0] = '\0';
    }
    if (NULL == pu8Nl)
    {
      pstProc->bRxDiscardUntilNl = DM_TRUE;
      return DM_FALSE;
    }
    u32Len -= (uint32)((size_t)(pu8Nl - pu8Data) + 1u);
    pu8Data = pu8Nl + 1u;
    if (0u == u32Len)
    {
      return DM_FALSE;
    }
  }
  *ppu8Data = pu8Data;
  *pu32Len = u32Len;
  return DM_TRUE;
}

static void bf_acp__reap_dup_idle_slots_same_sess(dm_in const bf_acp_slot_st *pstKeepSlot)
{
  uint32 u32I = 0u;

  if ((NULL == pstKeepSlot) || ('\0' == pstKeepSlot->acNativeSessID[0]))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstO = &g_stAcpMgr.astSlots[u32I];
    if ((pstO == pstKeepSlot) || (DM_TRUE != pstO->bUsed))
    {
      continue;
    }
    if ((pstO->u32ProcID != pstKeepSlot->u32ProcID) ||
        (pstO->u32ProcGen != pstKeepSlot->u32ProcGen) ||
        (0 != strcmp(pstO->acNativeSessID, pstKeepSlot->acNativeSessID)))
    {
      continue;
    }
    if ((pstO->u32ActiveTurns > 0u) || (DM_TRUE == pstO->bCancellingTurn) ||
        (DM_TRUE == bf_acp__slot_has_active_runner(pstO->u32SlotID)))
    {
      continue;
    }
    BF_DFX_ERROR(
        (&(bf_dfx_ctx_st){.pcOp = "DUP_IDLE_SLOT_REAP", .u32SlotID = pstKeepSlot->u32SlotID}),
        "dup_slot=%u sess=%s", (unsigned)pstO->u32SlotID, pstKeepSlot->acNativeSessID);
    bf_acp__proc_detach_slot(pstO, DM_FALSE);
    bf_acp__slot_release_resources_ex(pstO, DM_FALSE);
  }
}

int bf_acp__slot_open_session(dm_io bf_acp_slot_st *pstSlot)
{
  int iRc = DM_OK;

  if ((NULL == pstSlot) || (DM_TRUE != pstSlot->bUsed))
  {
    return DM_INVALID;
  }
  pstSlot->eState = BF_ACP_ST_HANDSHAKING;
  pstSlot->bSessionLoading = DM_FALSE;
  bf_acp__slot_start_timer(pstSlot, 4u, g_stAcpMgr.stCfg.u32HandshakeTimeoutMs);

  if (('\0' != pstSlot->acWantedResumeSessID[0]) && (DM_TRUE == pstSlot->stCaps.bCapLoadSession) &&
      (DM_FALSE == pstSlot->bTriedSessionLoad))
  {
    pstSlot->bTriedSessionLoad = DM_TRUE;
    pstSlot->bSessionLoading = DM_TRUE;
    iRc = bf_acp__send_session_load(pstSlot, pstSlot->acWantedResumeSessID);
  }
  else
  {
    iRc = bf_acp__send_session_new(pstSlot);
  }
  if (DM_OK != iRc)
  {
    pstSlot->bSessionLoading = DM_FALSE;
    bf_acp__slot_stop_timer(pstSlot);
  }
  return iRc;
}

void bf_acp__persist_session_ref(dm_in const bf_acp_slot_st *pstSlot)
{
  bf_chat_session_ref_st stRef;

  if ((NULL == pstSlot) || (pstSlot->i64BotID <= 0) || ('\0' == pstSlot->acVendor[0]) ||
      ('\0' == pstSlot->acNativeSessID[0]))
  {
    return;
  }
  memset(&stRef, 0, sizeof(stRef));
  stRef.i64BotID = pstSlot->i64BotID;
  stRef.i64ConvID = pstSlot->i64ConvID;
  bf_acp__copy_str(stRef.acDeviceID, sizeof(stRef.acDeviceID),
                   ('\0' != pstSlot->acDeviceID[0]) ? pstSlot->acDeviceID : "dev_local");
  bf_acp__copy_str(stRef.acVendor, sizeof(stRef.acVendor), pstSlot->acVendor);
  bf_acp__copy_str(stRef.acNativeSessID, sizeof(stRef.acNativeSessID), pstSlot->acNativeSessID);
  bf_acp__copy_str(stRef.acCwdNorm, sizeof(stRef.acCwdNorm), pstSlot->acCwd);
  stRef.bSkipPerms = pstSlot->bSkipPerms;
  (void)bf_chat_session_upsert(&stRef, NULL, NULL);
  if (pstSlot->i64ActiveTurnID > 0)
  {
    int64 i64CommitSeq = pstSlot->i64LastCommittedConvSeq;
    uint32 u32Ri = 0u;
    for (u32Ri = 0u; (i64CommitSeq <= 0) && (u32Ri < pstSlot->u32PromptRouteCount); u32Ri++)
    {
      if ((pstSlot->astPromptRoutes[u32Ri].i64TurnID == pstSlot->i64ActiveTurnID) &&
          (pstSlot->astPromptRoutes[u32Ri].i64ConvSeq > 0))
      {
        i64CommitSeq = pstSlot->astPromptRoutes[u32Ri].i64ConvSeq;
      }
    }
    if (i64CommitSeq > 0)
    {
      (void)bf_acp_handoff_ctx_on_turn_committed(pstSlot->i64BotID, stRef.acDeviceID,
                                                 pstSlot->acVendor, i64CommitSeq);
    }
  }
}

static void bf_acp__fail_single_slot_open(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcErrMsg)
{
  uint32 u32Sid = pstSlot->u32SlotID;
  bf_acp_caps_st stCaps = pstSlot->stCaps;
  bf_acp_proc_st *pstProc = bf_acp__slot_proc(pstSlot);

  bf_acp__slot_stop_timer(pstSlot);
  pstSlot->bSessionLoading = DM_FALSE;
  if ((NULL != pstProc) && (DM_FALSE == pstProc->bSharedMux))
  {
    /* 非共享进程独占失败时关闭其独占进程 */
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
  bf_acp__runner_on_slot_failed(u32Sid, pcErrMsg);
}

void bf_acp__handle_sess_open_resp(dm_io bf_acp_slot_st *pstSlot,
                                   dm_in const dm_json_val_t *pstRoot, dm_in bool_t bHasErr,
                                   dm_in const char *pcErrMsg)
{
  const char *pcSid = NULL;
  bf_acp_vendor_caps_st stVCaps;

  if (NULL == pstSlot)
  {
    return;
  }
  pstSlot->u64SessNewReqID = 0u;

  /* session/load 失败时不杀死共享进程，立即在同一进程安全降级为 session/new + 历史摘要续聊 */
  if ((DM_TRUE == bHasErr) && (DM_TRUE == pstSlot->bTriedSessionLoad) &&
      (DM_FALSE == pstSlot->bSessionLoaded))
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "SESS_LOAD_FALLBACK", .u32SlotID = pstSlot->u32SlotID}),
                "vendor=%s err=%s", pstSlot->acVendor, (NULL != pcErrMsg) ? pcErrMsg : "");
    pstSlot->bSessionLoading = DM_FALSE;
    pstSlot->acWantedResumeSessID[0] = '\0';
    pstSlot->bNeedsHistoryFallback = DM_TRUE;
    pstSlot->bFallbackL1Pending = DM_TRUE;
    if (DM_OK == bf_acp__slot_open_session(pstSlot))
    {
      return;
    }
    bf_acp__fail_single_slot_open(pstSlot, "ACP session/load fallback session/new send failed");
    return;
  }

  if (DM_TRUE == bHasErr)
  {
    bf_acp__fail_single_slot_open(pstSlot, pcErrMsg);
    return;
  }

  memset(&stVCaps, 0, sizeof(stVCaps));
  (void)bf_acp_vendor_mux_caps_get(pstSlot->acVendor, &stVCaps);
  if (DM_TRUE == bf_acp__is_codex_vendor(pstSlot->acVendor))
  {
    pcSid = dm_json_str(pstRoot, "/result/thread/id", NULL);
  }
  if ((NULL == pcSid) || ('\0' == pcSid[0]))
  {
    pcSid = dm_json_str(pstRoot, "/result/sessionId", NULL);
  }
  if (((NULL == pcSid) || ('\0' == pcSid[0])) && (DM_TRUE == pstSlot->bTriedSessionLoad) &&
      ('\0' != pstSlot->acWantedResumeSessID[0]))
  {
    /* 兼容 ACP 规范允许 session/load 成功响应不回显 sessionId 的行为 */
    pcSid = pstSlot->acWantedResumeSessID;
  }
  if ((NULL == pcSid) || ('\0' == pcSid[0]))
  {
    bf_acp__fail_single_slot_open(pstSlot, "ACP session open returned empty sessionId");
    return;
  }

  bf_acp__copy_str(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), pcSid);
  if ('\0' != pstSlot->acMcpToken[0])
  {
    bf_acp__sess_token_upsert(pstSlot->i64ProjID, pstSlot->i64BotID, pstSlot->i64ConvID,
                              pstSlot->acNativeSessID, pstSlot->acMcpToken);
  }
  if ((DM_TRUE == pstSlot->bTriedSessionLoad) && ('\0' != pstSlot->acWantedResumeSessID[0]))
  {
    pstSlot->bSessionLoaded = DM_TRUE;
    bf_acp__guard_on_session_loaded(pstSlot);
    bf_acp_probe_slot_compacts(pstSlot);
  }
  pstSlot->acWantedResumeSessID[0] = '\0';

  (void)bf_acp__ingest_session_models(pstSlot->acVendor, pstRoot);
  bf_acp__runner_on_slot_phase(pstSlot->u32SlotID, "configuring");
  bf_acp__apply_slot_config(pstSlot, pstRoot);
  bf_acp__slot_stop_timer(pstSlot);
  pstSlot->bSessionLoading = DM_FALSE;
  pstSlot->bHandshakeDone = DM_TRUE;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->u64LastActiveMonoMs = (uint64)bf_now_mono_ms();
  /* BF-565 防线2：新槽位绑定 session_id 就绪后无损清理同进程旧空闲冗余槽位（绝不发 close） */
  bf_acp__reap_dup_idle_slots_same_sess(pstSlot);

  bf_acp__persist_session_ref(pstSlot);

  if (NULL != g_stAcpMgr.stHooks.pfOnReady)
  {
    g_stAcpMgr.stHooks.pfOnReady(pstSlot->u32SlotID, DM_OK, &pstSlot->stCaps,
                                 pstSlot->acNativeSessID, g_stAcpMgr.stHooks.pvUser);
  }
  bf_acp__runner_on_slot_ready(pstSlot->u32SlotID);
}

void bf_acp__send_session_close(dm_io bf_acp_proc_st *pstProc, dm_in const char *pcSessID)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[128];
  uint64 u64ReqID = 0u;
  int iRc = DM_OK;

  if ((NULL == pstProc) || (NULL == pcSessID) || ('\0' == pcSessID[0]))
  {
    return;
  }
  u64ReqID = g_stAcpMgr.u64NextRpcID++;
  (void)snprintf(
      acHead, sizeof(acHead),
      "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"session/close\",\"params\":{\"sessionId\":",
      (unsigned long long)u64ReqID);
  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcSessID);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}}");
  }
  if ((DM_OK == iRc) && (NULL != pcBuf))
  {
    (void)bf_acp__proc_send_line(pstProc, 0, pcBuf, uLen);
  }
  if (NULL != pcBuf)
  {
    dm_free_tag(pcBuf);
  }
}

void bf_acp__send_slot_close(dm_io bf_acp_proc_st *pstProc, dm_in const char *pcSessID)
{
  bf_acp_vendor_caps_st stVCaps;

  if ((NULL == pstProc) || (NULL == pcSessID) || ('\0' == pcSessID[0]) ||
      (BF_ACP_ST_READY != pstProc->eState))
  {
    return;
  }
  if (DM_TRUE == bf_acp__is_codex_vendor(pstProc->acVendor))
  {
    (void)bf_acp__codex_send_thread_unsubscribe(pstProc, pcSessID);
    return;
  }
  memset(&stVCaps, 0, sizeof(stVCaps));
  if ((DM_OK == bf_acp_vendor_mux_caps_get(pstProc->acVendor, &stVCaps)) &&
      (DM_TRUE == stVCaps.bSupportsSessionClose))
  {
    bf_acp__send_session_close(pstProc, pcSessID);
  }
}

bool_t bf_acp__proc_requires_skip_isolation(dm_in const bf_acp_cmd_spec_st *pstCmd)
{
  /* BF-492: 仅 agy turbo 带进程级启动参数 --dangerously-skip-permissions 须隔离 OS 进程；
   * claude / codex / opencode 权限模式均为会话级参数，可安全共享同进程池 */
  return ((NULL != pstCmd) && (DM_TRUE == pstCmd->bHasDangerSkipFlag)) ? DM_TRUE : DM_FALSE;
}

bool_t bf_acp__slot_has_active_runner(dm_in uint32 u32SlotID)
{
  uint32 u32I = 0u;

  if (0u == u32SlotID)
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    if ((DM_TRUE == pstR->bUsed) && (DM_FALSE == pstR->bFinished) && (pstR->u32SlotID == u32SlotID))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

uint32 bf_acp_pool_drain_bot_cwd_mismatch(dm_in int64 i64BotID, dm_in const char *pcNewCwdNorm)
{
  uint32 u32I = 0u;
  uint32 u32Drained = 0u;
  bool_t bHasNewCwd = ((NULL != pcNewCwdNorm) && ('\0' != pcNewCwdNorm[0])) ? DM_TRUE : DM_FALSE;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (i64BotID <= 0))
  {
    return 0u;
  }
  bf_acp_clear_preempt_resume(i64BotID);
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    bf_acp_proc_st *pstProc = NULL;
    uint64 u64SavedProcActive = 0u;

    if ((DM_TRUE != pstS->bUsed) || (pstS->i64BotID != i64BotID))
    {
      continue;
    }
    if ((DM_TRUE == bHasNewCwd) && (DM_TRUE == bf_acp__cwd_matches(pstS->acCwd, pcNewCwdNorm)))
    {
      continue;
    }
    if ((BF_ACP_ST_READY != pstS->eState) || (pstS->u32ActiveTurns > 0u) ||
        (DM_TRUE == pstS->bCancellingTurn) ||
        (DM_TRUE == bf_acp__slot_has_active_runner(pstS->u32SlotID)))
    {
      if (BF_ACP_ST_READY == pstS->eState)
      {
        pstS->eState = BF_ACP_ST_DRAINING;
      }
      pstS->bForceRevokeTokenOnStop = DM_TRUE;
      continue;
    }
    pstProc = bf_acp__slot_proc(pstS);
    u64SavedProcActive = (NULL != pstProc) ? pstProc->u64LastActiveMonoMs : 0u;
    BF_DFX_DEBUG((&(bf_dfx_ctx_st){.pcOp = "SLOT_WORKDIR_DRAIN",
                                   .i64BotID = i64BotID,
                                   .u32SlotID = pstS->u32SlotID}),
                 NULL);
    bf_acp__proc_detach_slot(pstS, DM_TRUE);
    if ((NULL != pstProc) && (DM_TRUE == pstProc->bUsed))
    {
      pstProc->u64LastActiveMonoMs = u64SavedProcActive;
    }
    bf_acp__slot_release_resources_ex(pstS, DM_TRUE);
    u32Drained++;
  }
  bf_acp__sess_token_revoke_unattached_by_bot(i64BotID);
  return u32Drained;
}

/* ========================================================================== */
/* 2. 轮末正常收尾（黄金水位逻辑已独立拆入 bf_api_acp_watermark.c）             */
/* ========================================================================== */

void bf_acp__complete_turn_done_ok(dm_io bf_acp_slot_st *pstSlot, dm_io bf_acp_update_ev_st *pstEv,
                                   dm_in const char *pcStopReason)
{
  bool_t bWasSilentRetire = (NULL != pstSlot) ? pstSlot->bSilentRetireTurn : DM_FALSE;

  if ((NULL == pstSlot) || (NULL == pstEv))
    return;
  if (DM_TRUE == bWasSilentRetire)
  {
    bf_acp__runner_on_turn_done(pstSlot, pstEv, DM_FALSE, NULL);
    pstSlot->acTurnUID[0] = '\0';
    bf_acp__finish_turn_if_draining(pstSlot);
    return;
  }
  pstEv->eKind = BF_ACP_U_TURN_DONE;
  bf_acp__copy_str(pstEv->acStopReason, sizeof(pstEv->acStopReason),
                   ((NULL != pcStopReason) && ('\0' != pcStopReason[0])) ? pcStopReason
                                                                         : "end_turn");
  bf_acp__telemetry_on_turn_done(pstSlot, pstEv);
  if (NULL != g_stAcpMgr.stHooks.pfOnUpdate)
    g_stAcpMgr.stHooks.pfOnUpdate(pstEv, g_stAcpMgr.stHooks.pvUser);
  /* 先结案正常回合（status=done + 完整 usage_json 落盘 + 清空 pstRun），再触发轮末水位热切 */
  bf_acp__runner_on_turn_done(pstSlot, pstEv, DM_FALSE, NULL);
  pstSlot->acTurnUID[0] = '\0';
  bf_acp__watermark_on_turn_done(pstSlot, pstEv->u64InputTokens, pstEv->u64OutputTokens);
  bf_acp__finish_turn_if_draining(pstSlot);
}

static void bf_acp__drain_conv_slots(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                     dm_in uint64 u64AfterTokens)
{
  uint32 u32I = 0u;

  if (0u == u64AfterTokens)
  {
    if (i64ConvID <= 0)
      bf_acp__sess_token_revoke_by_bot(i64BotID);
    else
      bf_acp__sess_token_revoke_by_conv(i64BotID, i64ConvID);
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    uint64 u64Win = 0u;
    if ((DM_TRUE != pstS->bUsed) || (pstS->i64BotID != i64BotID))
      continue;
    u64Win = pstS->u64LastContextWindow;
    bf_acp__watermark_reset_slot(pstS);
    pstS->u64LastUsedTokens = u64AfterTokens;
    pstS->u64LastContextWindow = u64Win;
    bf_acp__copy_str(pstS->acLastContextSource, sizeof(pstS->acLastContextSource), "compacted");
    if (0u == u64AfterTokens)
    {
      bf_acp__async_reset_slot(pstS);
      pstS->eState = BF_ACP_ST_DRAINING;
      if ((pstS->u32ProcID > 0u) && (0u == pstS->u32ActiveTurns))
        bf_acp__finish_turn_if_draining(pstS);
    }
  }
}

void bf_acp_reset_conv_context(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                               dm_in uint64 u64AfterTokens, dm_io void *pvUser)
{
  (void)pvUser;
  if ((DM_TRUE != g_stAcpMgr.bInited) || (i64BotID <= 0))
    return;
  if (0u == u64AfterTokens)
    bf_acp__runner_cancel_by_conv(i64BotID, i64ConvID);
  bf_acp__drain_conv_slots(i64BotID, i64ConvID, u64AfterTokens);
}

void bf_acp_drain_conv_for_handoff(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_io void *pvUser)
{
  (void)pvUser;
  if ((DM_TRUE != g_stAcpMgr.bInited) || (i64BotID <= 0))
    return;
  bf_acp__drain_conv_slots(i64BotID, i64ConvID, 0ULL);
}

static const bf_acp_turn_runner_st *bf_acp__rec_find_runner(dm_in int64 i64BotID,
                                                            dm_in int64 i64TurnID)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    if ((DM_TRUE != pstR->bUsed) || (DM_TRUE == pstR->bFinished))
    {
      continue;
    }
    if (i64TurnID > 0)
    {
      if (pstR->i64TurnID == i64TurnID)
      {
        return pstR;
      }
      continue;
    }
    if ((i64BotID > 0) && (pstR->i64BotID == i64BotID))
    {
      return pstR;
    }
  }
  return NULL;
}

void bf_acp__presence_set(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in int64 i64TurnID,
                          dm_in const char *pcDevID, dm_in uint32 u32TargetState)
{
  bf_bot_presence_state_et eTarget = (bf_bot_presence_state_et)u32TargetState;
  bf_push_presence_set_st stSet;
  bf_push_presence_st stCur;
  const bf_acp_turn_runner_st *pstRun = NULL;
  char acBotUidBuf[64];
  const char *pcBotUid = NULL;
  const char *pcTurnUid = NULL;
  const char *pcConvUid = NULL;
  bool_t bTerminal =
      ((BF_BOT_ST_IDLE == eTarget) || (BF_BOT_ST_ERROR == eTarget)) ? DM_TRUE : DM_FALSE;

  if (i64BotID <= 0)
  {
    return;
  }
  acBotUidBuf[0] = '\0';
  pstRun = bf_acp__rec_find_runner(i64BotID, i64TurnID);
  if (NULL != pstRun)
  {
    if ('\0' != pstRun->acBotUID[0])
      pcBotUid = pstRun->acBotUID;
    if ((DM_FALSE == bTerminal) && ('\0' != pstRun->acTurnUID[0]))
      pcTurnUid = pstRun->acTurnUID;
    if ((DM_FALSE == bTerminal) && ('\0' != pstRun->acConvUID[0]))
      pcConvUid = pstRun->acConvUID;
  }
  if ((NULL == pcBotUid) &&
      (DM_OK == bf_chat_bot_get_uid_cached(i64BotID, acBotUidBuf, sizeof(acBotUidBuf))) &&
      ('\0' != acBotUidBuf[0]))
  {
    pcBotUid = acBotUidBuf;
  }
  memset(&stCur, 0, sizeof(stCur));
  if (((BF_BOT_ST_STREAMING == eTarget) || (BF_BOT_ST_THINKING == eTarget) ||
       (BF_BOT_ST_TOOL_CALLING == eTarget)) &&
      (DM_OK == push_presence_get(i64BotID, &stCur)) &&
      ((BF_BOT_ST_IDLE == stCur.eState) || (BF_BOT_ST_ERROR == stCur.eState)))
  {
    memset(&stSet, 0, sizeof(stSet));
    stSet.i64BotID = i64BotID;
    stSet.eState = BF_BOT_ST_STARTING;
    stSet.i64ActiveTurnID = i64TurnID;
    stSet.i64ActiveConvID = i64ConvID;
    stSet.pcExecDeviceID = (NULL != pcDevID) ? pcDevID : "";
    stSet.pcBotUID = pcBotUid;
    stSet.pcActiveTurnUID = pcTurnUid;
    stSet.pcActiveConvUID = pcConvUid;
    stSet.i64TurnStartedMs = (NULL != pstRun) ? pstRun->i64StartedAtMs : 0;
    (void)push_presence_set(&stSet);
  }
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = i64BotID;
  stSet.eState = eTarget;
  stSet.i64ActiveTurnID = (DM_TRUE == bTerminal) ? 0 : i64TurnID;
  stSet.i64ActiveConvID = (DM_TRUE == bTerminal) ? 0 : i64ConvID;
  stSet.pcExecDeviceID = (DM_TRUE == bTerminal) ? "" : ((NULL != pcDevID) ? pcDevID : "");
  stSet.pcBotUID = pcBotUid;
  stSet.pcActiveTurnUID = (DM_TRUE == bTerminal) ? "" : pcTurnUid;
  stSet.pcActiveConvUID = (DM_TRUE == bTerminal) ? "" : pcConvUid;
  stSet.i64TurnStartedMs =
      ((DM_FALSE == bTerminal) && (NULL != pstRun)) ? pstRun->i64StartedAtMs : 0;
  (void)push_presence_set(&stSet);
}

void bf_acp__presence_set_error(dm_in int64 i64BotID, dm_in const char *pcErrMsg)
{
  bf_push_presence_set_st stSet;
  char acBotUidBuf[64];

  if (i64BotID <= 0)
  {
    return;
  }
  acBotUidBuf[0] = '\0';
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = i64BotID;
  stSet.eState = BF_BOT_ST_ERROR;
  stSet.pcErrorSummary = (NULL != pcErrMsg) ? pcErrMsg : "";
  if ((DM_OK == bf_chat_bot_get_uid_cached(i64BotID, acBotUidBuf, sizeof(acBotUidBuf))) &&
      ('\0' != acBotUidBuf[0]))
  {
    stSet.pcBotUID = acBotUidBuf;
  }
  (void)push_presence_set(&stSet);
}

static const char *bf_acp__rec_abort_reason(dm_in const char *pcKind, dm_in const char *pcErrCode)
{
  if (NULL == pcKind)
  {
    return "";
  }
  if ((0 == strcmp(pcKind, "cancelled")) || (0 == strcmp(pcKind, "aborted")))
  {
    if ((NULL != pcErrCode) && (0 == strcmp(pcErrCode, "preempt_human")))
    {
      return "preempt_human";
    }
    return "user_stop";
  }
  if (0 == strcmp(pcKind, "error"))
  {
    if ((NULL != pcErrCode) && (0 == strcmp(pcErrCode, "TURN_SILENCE_TIMEOUT")))
    {
      return "silence_timeout";
    }
    if ((NULL != pcErrCode) && (0 == strcmp(pcErrCode, "BF_ACCT_E_BUDGET_BLOCKED")))
    {
      return "budget_blocked";
    }
    if ((NULL != pcErrCode) &&
        ((0 == strcmp(pcErrCode, "DISCONNECTED")) || (0 == strcmp(pcErrCode, "PEER_OFFLINE"))))
    {
      return "network_error";
    }
    return "exec_crash";
  }
  return "";
}

void bf_acp__emit_terminal_ev_uids(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                   dm_in int64 i64TurnID, dm_in int64 i64MsgID,
                                   dm_in int64 i64ConvSeq, dm_in const char *pcKind,
                                   dm_in int64 i64ElapsedMs, dm_in const char *pcErrCode,
                                   dm_in const char *pcErrMsg, dm_in const char *pcTurnUID,
                                   dm_in const char *pcBotUID, dm_in const char *pcConvUID)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[512];
  char acBotUidBuf[64];
  const bf_acp_turn_runner_st *pstRun = NULL;
  const char *pcAbortReason = NULL;
  const char *pcOutTurnUid = ((NULL != pcTurnUID) && ('\0' != pcTurnUID[0])) ? pcTurnUID : NULL;
  const char *pcOutBotUid = ((NULL != pcBotUID) && ('\0' != pcBotUID[0])) ? pcBotUID : NULL;
  const char *pcOutConvUid = ((NULL != pcConvUID) && ('\0' != pcConvUID[0])) ? pcConvUID : NULL;

  if ((i64ConvID <= 0) || (NULL == pcKind))
  {
    return;
  }
  acBotUidBuf[0] = '\0';
  if ((NULL == pcOutTurnUid) || (NULL == pcOutBotUid) || (NULL == pcOutConvUid))
  {
    pstRun = bf_acp__rec_find_runner(i64BotID, i64TurnID);
    if (NULL != pstRun)
    {
      if ((NULL == pcOutTurnUid) && ('\0' != pstRun->acTurnUID[0]))
        pcOutTurnUid = pstRun->acTurnUID;
      if ((NULL == pcOutBotUid) && ('\0' != pstRun->acBotUID[0]))
        pcOutBotUid = pstRun->acBotUID;
      if ((NULL == pcOutConvUid) && ('\0' != pstRun->acConvUID[0]))
        pcOutConvUid = pstRun->acConvUID;
    }
  }
  if ((NULL == pcOutBotUid) && (i64BotID > 0) &&
      (DM_OK == bf_chat_bot_get_uid_cached(i64BotID, acBotUidBuf, sizeof(acBotUidBuf))) &&
      ('\0' != acBotUidBuf[0]))
  {
    pcOutBotUid = acBotUidBuf;
  }
  pcAbortReason = bf_acp__rec_abort_reason(pcKind, pcErrCode);
  {
    const char *pcPhase = "done";
    bool_t bCanContinue = DM_FALSE;
    int64 i64NowMs = bf_now_utc_ms();
    if ((NULL != pcKind) &&
        ((0 == strcmp(pcKind, "cancelled")) || (0 == strcmp(pcKind, "aborted"))))
    {
      pcPhase = "cancelled";
    }
    else if ((NULL != pcKind) && (0 == strcmp(pcKind, "error")))
    {
      pcPhase = "error";
      bCanContinue = ((NULL != pcAbortReason) && (0 != strcmp(pcAbortReason, "user_stop")) &&
                      (0 != strcmp(pcAbortReason, "preempt_human")) &&
                      (0 != strcmp(pcAbortReason, "superseded")))
                         ? DM_TRUE
                         : DM_FALSE;
    }
    (void)snprintf(acHead, sizeof(acHead),
                   "{\"event\":\"turn_snapshot\",\"reason\":\"terminal\",\"phase\":\"%s\","
                   "\"conv_id\":%lld,\"bot_id\":%lld,\"turn_id\":%lld,\"msg_id\":%lld,"
                   "\"terminal_msg_id\":%lld,\"conv_seq\":%lld,\"elapsed_ms\":%lld,"
                   "\"finished_at_ms\":%lld,\"server_now_ms\":%lld,\"can_continue\":%s,"
                   "\"error_code\":",
                   pcPhase, (long long)i64ConvID, (long long)i64BotID, (long long)i64TurnID,
                   (long long)i64MsgID, (long long)i64MsgID, (long long)i64ConvSeq,
                   (long long)((i64ElapsedMs >= 0) ? i64ElapsedMs : 0), (long long)i64NowMs,
                   (long long)i64NowMs, (DM_TRUE == bCanContinue) ? "true" : "false");
  }
  if ((DM_OK == bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead)) &&
      (DM_OK ==
       bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, (NULL != pcErrCode) ? pcErrCode : "")) &&
      (DM_OK == bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"err_code\":")) &&
      (DM_OK ==
       bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, (NULL != pcErrCode) ? pcErrCode : "")) &&
      (DM_OK == bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"error_msg\":")) &&
      (DM_OK ==
       bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, (NULL != pcErrMsg) ? pcErrMsg : "")) &&
      (DM_OK == bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"err_msg\":")) &&
      (DM_OK ==
       bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, (NULL != pcErrMsg) ? pcErrMsg : "")) &&
      (DM_OK == bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"abort_reason\":")) &&
      (DM_OK == bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap,
                                           (NULL != pcAbortReason) ? pcAbortReason : "")))
  {
    int iOk = DM_OK;
    if ((DM_OK == iOk) && (NULL != pcOutTurnUid))
    {
      iOk = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"turn_uid\":");
      if (DM_OK == iOk)
        iOk = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcOutTurnUid);
    }
    if ((DM_OK == iOk) && (NULL != pcOutBotUid))
    {
      iOk = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"bot_uid\":");
      if (DM_OK == iOk)
        iOk = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcOutBotUid);
    }
    if ((DM_OK == iOk) && (NULL != pcOutConvUid))
    {
      iOk = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"conv_uid\":");
      if (DM_OK == iOk)
        iOk = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcOutConvUid);
    }
    if (DM_OK == iOk)
      iOk = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
    if (DM_OK == iOk)
      (void)push_emit((uint16)BF_TOPIC_TURN_STREAM, "turn_snapshot", pcBuf, (uint32)uLen);
  }
  if (NULL != pcBuf)
  {
    dm_free_tag(pcBuf);
  }
}

void bf_acp__emit_terminal_ev(dm_in int64 i64ConvID, dm_in int64 i64BotID, dm_in int64 i64TurnID,
                              dm_in int64 i64MsgID, dm_in int64 i64ConvSeq,
                              dm_in const char *pcKind, dm_in int64 i64ElapsedMs,
                              dm_in const char *pcErrCode, dm_in const char *pcErrMsg)
{
  bf_acp__emit_terminal_ev_uids(i64ConvID, i64BotID, i64TurnID, i64MsgID, i64ConvSeq, pcKind,
                                i64ElapsedMs, pcErrCode, pcErrMsg, NULL, NULL, NULL);
}

/* ========================================================================== */
/* 3. Runner 辅助（extraDirs 去重已拆至 bf_api_acp_extradirs.c）               */
/* ========================================================================== */

void bf_acp__runner_fill_spawn_req(dm_in const bf_acp_turn_runner_st *pstRun,
                                   dm_out char aacExtra[BF_ACP_EXTRA_DIRS_MAX][BF_WS_PATH_CAP],
                                   dm_out const char *apcExtraPtrs[BF_ACP_EXTRA_DIRS_MAX],
                                   dm_out char acEnvFp[64], dm_out bf_acp_spawn_req_st *pstOut)
{
  uint32 u32ExtraCnt = bf_acp__collect_runner_extra_dirs(pstRun, aacExtra, apcExtraPtrs);

  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->pcVendor = ('\0' != pstRun->acVendor[0]) ? pstRun->acVendor : "agy";
  pstOut->pcPermMode = pstRun->acPermMode;
  pstOut->pcModel = pstRun->acModel;
  pstOut->pcEffort = pstRun->acEffort;
  pstOut->pcServiceTier = pstRun->acServiceTier;
  pstOut->pcCwd = pstRun->acCwd;
  pstOut->ppcExtraDirs = (u32ExtraCnt > 0u) ? apcExtraPtrs : NULL;
  pstOut->u32ExtraDirCount = u32ExtraCnt;
  pstOut->i64ProjID = pstRun->i64ProjID;
  pstOut->i64BotID = pstRun->i64BotID;
  pstOut->i64ConvID = pstRun->i64ConvID;
  pstOut->pcDeviceID = pstRun->acDeviceID;
  pstOut->pcResumeSessID = ('\0' != pstRun->acResumeSessID[0]) ? pstRun->acResumeSessID : NULL;
  pstOut->bRestrictSubagents = pstRun->bRestrictSubagents;
  pstOut->bIsManager = pstRun->bIsManager;
  pstOut->pcRoleName = ('\0' != pstRun->acRoleName[0]) ? pstRun->acRoleName : NULL;
  pstOut->pcRolePrompt = ('\0' != pstRun->acRolePrompt[0]) ? pstRun->acRolePrompt : NULL;
  pstOut->i64RoleUpdatedMs = pstRun->i64RoleUpdatedMs;
  pstOut->i64GlobalMemUpdatedMs = pstRun->i64GlobalMemUpdatedMs;
  pstOut->i64BotMemUpdatedMs = pstRun->i64BotMemUpdatedMs;
  pstOut->u32ProjActiveBotCount = pstRun->u32ProjActiveBotCount;
  acEnvFp[0] = '\0';
  if (NULL != g_stAcpMgr.stHooks.pfGetEnvFp)
  {
    g_stAcpMgr.stHooks.pfGetEnvFp(pstOut->pcVendor, acEnvFp, 64u, g_stAcpMgr.stHooks.pvUser);
    pstOut->pcEnvFp = acEnvFp;
  }
}

bool_t bf_acp__has_live_bot_slot(dm_in const bf_acp_turn_runner_st *pstRun)
{
  char aacExtraDirs[BF_ACP_EXTRA_DIRS_MAX][BF_WS_PATH_CAP];
  const char *apcExtraPtrs[BF_ACP_EXTRA_DIRS_MAX];
  char acEnvFp[64];
  bf_acp_spawn_req_st stSpawn;

  if (NULL == pstRun)
  {
    return DM_FALSE;
  }
  bf_acp__runner_fill_spawn_req(pstRun, aacExtraDirs, apcExtraPtrs, acEnvFp, &stSpawn);
  return bf_acp__has_matching_bot_slot(&stSpawn);
}

bool_t bf_acp__has_live_skip_mismatch_slot(dm_in const bf_acp_turn_runner_st *pstRun)
{
  uint32 u32I = 0u;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pstRun) || (pstRun->i64BotID <= 0))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_slot_st *pstSlot = &g_stAcpMgr.astSlots[u32I];
    const bf_acp_proc_st *pstProc = bf_acp__slot_proc(pstSlot);
    if ((DM_TRUE != pstSlot->bUsed) || (BF_ACP_ST_READY != pstSlot->eState) || (NULL == pstProc) ||
        (BF_ACP_ST_READY != pstProc->eState))
    {
      continue;
    }
    if ((pstSlot->i64ProjID == pstRun->i64ProjID) && (pstSlot->i64BotID == pstRun->i64BotID) &&
        (0 == strcmp(pstSlot->acVendor, pstRun->acVendor)) &&
        (pstSlot->bSkipPerms != pstRun->bSkipPerms))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bool_t bf_acp__cwd_matches(dm_in const char *pcA, dm_in const char *pcB)
{
  size_t uLA = bf_acp__path_norm_len(pcA);
  size_t uLB = bf_acp__path_norm_len(pcB);

  if (uLA != uLB)
  {
    return DM_FALSE;
  }
  if (0u == uLA)
  {
    return DM_TRUE;
  }
  return bf_acp__path_prefix_eq(pcA, pcB, uLA);
}

uint32 bf_acp_stop_bot_slots(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  uint32 u32Stopped = 0u;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (i64BotID <= 0))
  {
    return 0u;
  }
  bf_acp_clear_preempt_resume(i64BotID);
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstSlot = &g_stAcpMgr.astSlots[u32I];
    uint32 u32SlotID = 0u;
    if ((DM_TRUE != pstSlot->bUsed) || (pstSlot->i64BotID != i64BotID) ||
        (0u == pstSlot->u32SlotID))
    {
      continue;
    }
    pstSlot->bForceRevokeTokenOnStop = DM_TRUE;
    u32SlotID = pstSlot->u32SlotID;
    if (DM_OK == bf_acp_stop_slot(u32SlotID))
    {
      u32Stopped++;
    }
  }
  bf_acp__sess_token_revoke_by_bot(i64BotID);
  return u32Stopped;
}

void bf_acp__runner_bind_slot(dm_io bf_acp_turn_runner_st *pstRun, dm_in uint32 u32SlotID)
{
  bf_acp_slot_st *pstSlot = NULL;

  if (NULL == pstRun)
  {
    return;
  }
  pstRun->u32SlotID = u32SlotID;
  pstRun->u32SlotGen = 0u;
  if (0u == u32SlotID)
  {
    return;
  }
  pstSlot = bf_acp__slot_by_id(u32SlotID);
  if (NULL != pstSlot)
  {
    pstRun->u32SlotGen = pstSlot->u32Gen;
    bf_acp__copy_str(pstSlot->acTurnUID, sizeof(pstSlot->acTurnUID), pstRun->acTurnUID);
  }
}

bf_acp_turn_runner_st *bf_acp__runner_find_by_slot_checked(dm_in uint32 u32SlotID,
                                                           dm_in uint32 u32SlotGen,
                                                           dm_in int64 i64BotID,
                                                           dm_in int64 i64ActiveTurnID)
{
  uint32 u32I = 0u;

  if ((0u == u32SlotID) || (0u == u32SlotGen))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    if ((DM_TRUE != pstR->bUsed) || (DM_TRUE == pstR->bFinished))
    {
      continue;
    }
    if ((pstR->u32SlotID != u32SlotID) || (pstR->u32SlotGen != u32SlotGen))
    {
      continue;
    }
    if ((i64BotID > 0) && (pstR->i64BotID != i64BotID))
    {
      continue;
    }
    if ((i64ActiveTurnID > 0) && (pstR->i64TurnID != i64ActiveTurnID))
    {
      continue;
    }
    return pstR;
  }
  return NULL;
}

void bf_acp__runner_on_slot_failed(dm_in uint32 u32SlotID, dm_in const char *pcReason)
{
  bf_acp_turn_runner_st *pstRun = bf_acp__runner_find_by_slot(u32SlotID);
  if (NULL == pstRun)
  {
    return;
  }
  bf_acp__runner_on_slot_failed_checked(pstRun->u32SlotID, pstRun->u32SlotGen, pstRun->i64BotID, 0,
                                        pcReason);
}

void bf_acp__runner_on_proc_crashed(dm_in uint32 u32SlotID, dm_in const char *pcSavedSessID,
                                    dm_in const char *pcReason)
{
  bf_acp_turn_runner_st *pstRun = bf_acp__runner_find_by_slot(u32SlotID);
  if (NULL == pstRun)
  {
    return;
  }
  bf_acp__runner_on_proc_crashed_checked(pstRun->u32SlotID, pstRun->u32SlotGen, pstRun->i64BotID, 0,
                                         pcSavedSessID, pcReason);
}

void bf_acp__recovery_log_slot_recover(dm_in const bf_acp_turn_runner_st *pstRun,
                                       dm_in uint32 u32SlotID, dm_in bool_t bFailed,
                                       dm_in const char *pcReason)
{
  bf_dfx_ctx_st stDfx;

  if (NULL == pstRun)
  {
    return;
  }
  memset(&stDfx, 0, sizeof(stDfx));
  stDfx.pcOp = (DM_TRUE == bFailed) ? "SLOT_RECOVER_FAIL" : "SLOT_RECOVER";
  stDfx.i64ConvID = pstRun->i64ConvID;
  stDfx.i64BotID = pstRun->i64BotID;
  stDfx.i64TurnID = pstRun->i64TurnID;
  stDfx.u32SlotID = u32SlotID;
  bf_dfx_log_emit_rl(
      (DM_TRUE == bFailed) ? DM_LOG_LEVEL_ERROR : DM_LOG_LEVEL_INFO, DM_LOG_MOD, __FILE__, __LINE__,
      (DM_TRUE == bFailed) ? &g_stAcpRecFailRlBkt : &g_stAcpRecOkRlBkt, BF_DFX_RL_DEFAULT_WIN_MS,
      5u, &stDfx, "attempt=%u vendor=%s reason=%s", (unsigned)pstRun->u8RecoveryAttempts,
      pstRun->acVendor, (NULL != pcReason) ? pcReason : "");
}
