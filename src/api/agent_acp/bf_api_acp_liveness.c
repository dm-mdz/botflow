/**
 ******************************************************************************
 * @file    bf_api_acp_liveness.c
 * @brief   BF-576 0-Token 活性观测、busy-defer 超限对账、死槽确定性熔断与 phase 推送。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.live"

#include "bf_api_acp_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "svc/push/bf_svc_push.h"

#include <dm/adapter.h>
#include "common/bf_dfx_log.h"

#include <stdio.h>
#include <string.h>

#define BF_ACP_SILENT_HINT_MS 120000ULL
#define BF_ACP_SILENT_EMIT_COOLDOWN_MS 60000ULL
#define BF_ACP_BUSY_DEFER_MAX_MS 45000ULL

static bf_dfx_rl_bucket_st g_stBusyDeferDeadRlBkt;
static bf_dfx_rl_bucket_st g_stKeepaliveReapRlBkt;

static int bf_acp__fmt_phase_json(dm_out char *pcBuf, dm_in size_t uCap, dm_in int64 i64ConvID,
                                  dm_in int64 i64BotID, dm_in int64 i64TurnID, dm_in int64 i64MsgID,
                                  dm_in int64 i64ConvSeq, dm_in const char *pcPhase,
                                  dm_in const char *pcLabelOpt, dm_in int64 i64StartedAtMs,
                                  dm_in const bf_acp_turn_runner_st *pstRun)
{
  char acUids[448];
  size_t uPos = 0u;
  acUids[0] = '\0';
  if (NULL != pstRun)
  {
    int iW = 0;
    if ('\0' != pstRun->acTurnUID[0])
    {
      iW =
          snprintf(acUids + uPos, sizeof(acUids) - uPos, ",\"turn_uid\":\"%s\"", pstRun->acTurnUID);
      if ((iW > 0) && ((size_t)iW < (sizeof(acUids) - uPos)))
        uPos += (size_t)iW;
    }
    if (('\0' != pstRun->acBotUID[0]) && (uPos + 20u < sizeof(acUids)))
    {
      iW = snprintf(acUids + uPos, sizeof(acUids) - uPos, ",\"bot_uid\":\"%s\"", pstRun->acBotUID);
      if ((iW > 0) && ((size_t)iW < (sizeof(acUids) - uPos)))
        uPos += (size_t)iW;
    }
    if (('\0' != pstRun->acConvUID[0]) && (uPos + 20u < sizeof(acUids)))
    {
      iW =
          snprintf(acUids + uPos, sizeof(acUids) - uPos, ",\"conv_uid\":\"%s\"", pstRun->acConvUID);
      if ((iW > 0) && ((size_t)iW < (sizeof(acUids) - uPos)))
        uPos += (size_t)iW;
    }
    if (('\0' != pstRun->acMsgUID[0]) && (uPos + 20u < sizeof(acUids)))
      (void)snprintf(acUids + uPos, sizeof(acUids) - uPos, ",\"msg_uid\":\"%s\"", pstRun->acMsgUID);
  }
  {
    int64 i64NowMs = bf_now_utc_ms();
    int64 i64TurnStart = (i64StartedAtMs > 0) ? i64StartedAtMs : 0;
    int64 i64Elapsed =
        ((i64TurnStart > 0) && (i64NowMs >= i64TurnStart)) ? (i64NowMs - i64TurnStart) : 0;
    const char *pcSilent = (0 == strcmp(pcPhase, "working_silent")) ? "true" : "false";
    if ((NULL != pcLabelOpt) && ('\0' != pcLabelOpt[0]))
    {
      return snprintf(pcBuf, uCap,
                      "{\"event\":\"turn_snapshot\",\"reason\":\"phase\",\"conv_id\":%lld,"
                      "\"bot_id\":%lld,\"turn_id\":%lld,\"msg_id\":%lld,\"conv_seq\":%lld,"
                      "\"phase\":\"%s\",\"phase_label\":\"%s\",\"working_silent\":%s,"
                      "\"started_at_ms\":%lld,\"turn_started_ms\":%lld,\"elapsed_ms\":%lld,"
                      "\"server_now_ms\":%lld%s}",
                      (long long)i64ConvID, (long long)i64BotID, (long long)i64TurnID,
                      (long long)i64MsgID, (long long)i64ConvSeq, pcPhase, pcLabelOpt, pcSilent,
                      (long long)i64StartedAtMs, (long long)i64TurnStart, (long long)i64Elapsed,
                      (long long)i64NowMs, acUids);
    }
    return snprintf(pcBuf, uCap,
                    "{\"event\":\"turn_snapshot\",\"reason\":\"phase\",\"conv_id\":%lld,"
                    "\"bot_id\":%lld,\"turn_id\":%lld,\"msg_id\":%lld,\"conv_seq\":%lld,"
                    "\"phase\":\"%s\",\"working_silent\":%s,\"started_at_ms\":%lld,"
                    "\"turn_started_ms\":%lld,\"elapsed_ms\":%lld,\"server_now_ms\":%lld%s}",
                    (long long)i64ConvID, (long long)i64BotID, (long long)i64TurnID,
                    (long long)i64MsgID, (long long)i64ConvSeq, pcPhase, pcSilent,
                    (long long)i64StartedAtMs, (long long)i64TurnStart, (long long)i64Elapsed,
                    (long long)i64NowMs, acUids);
  }
}

void bf_acp__runner_emit_phase_labeled(dm_io bf_acp_turn_runner_st *pstRun,
                                       dm_in const char *pcPhase, dm_in const char *pcLabel)
{
  char acBuf[1024];
  int iN = 0;

  if ((NULL == pstRun) || (NULL == pcPhase) || ('\0' == pcPhase[0]))
  {
    return;
  }
  bf_acp__stream_state_set_phase(pstRun, pcPhase);
  if ((pstRun->i64ConvID > 0) && (pstRun->i64TurnID > 0) &&
      !((DM_TRUE == pstRun->bIsImplicitAsync) && (DM_TRUE == pstRun->bPrecreateInFlight)))
  {
    iN = bf_acp__fmt_phase_json(acBuf, sizeof(acBuf), pstRun->i64ConvID, pstRun->i64BotID,
                                pstRun->i64TurnID, pstRun->i64StreamingMsgID,
                                pstRun->i64StreamingConvSeq, pcPhase, pcLabel,
                                pstRun->i64StartedAtMs, pstRun);
    if ((iN > 0) && ((size_t)iN < sizeof(acBuf)))
    {
      (void)push_emit((uint16)BF_TOPIC_TURN_STREAM, "turn_snapshot", acBuf, (uint32)iN);
    }
  }
  if (('\0' != pstRun->acOriginDeviceID[0]) && (NULL != g_stAcpMgr.stHooks.pfRemoteStream) &&
      (pstRun->i64OriginConvID > 0))
  {
    iN = bf_acp__fmt_phase_json(acBuf, sizeof(acBuf), pstRun->i64OriginConvID,
                                pstRun->i64OriginBotID, pstRun->i64OriginTurnID, 0, 0, pcPhase,
                                pcLabel, pstRun->i64StartedAtMs, pstRun);
    if ((iN > 0) && ((size_t)iN < sizeof(acBuf)))
    {
      g_stAcpMgr.stHooks.pfRemoteStream(
          pstRun->acOriginDeviceID, pstRun->i64OriginTurnID, pstRun->i64OriginConvID,
          pstRun->i64OriginBotID, "turn_snapshot", acBuf, (size_t)iN, g_stAcpMgr.stHooks.pvUser);
    }
  }
}

void bf_acp__runner_emit_phase(dm_io bf_acp_turn_runner_st *pstRun, dm_in const char *pcPhase)
{
  bf_acp__runner_emit_phase_labeled(pstRun, pcPhase, NULL);
}

char *bf_acp__runner_build_reply_text(dm_in const bf_acp_turn_runner_st *pstRun,
                                      dm_in bool_t bIsError, dm_in bool_t bIsCancelled,
                                      dm_in const char *pcErrMsg, dm_in const char *pcOrigin,
                                      dm_out char acErrCode[64])
{
  char *pcReply = NULL;
  size_t uRLen = 0u;
  size_t uRCap = 0u;

  acErrCode[0] = '\0';
  if (DM_TRUE == bIsError)
  {
    const char *pcUseErr =
        ((NULL != pcErrMsg) && ('\0' != pcErrMsg[0])) ? pcErrMsg : "unknown error";
    bf_acp__copy_str(acErrCode, 64u, bf_acp__classify_err_code(pcUseErr));
    if ('\0' == pcOrigin[0])
    {
      bf_acp__emit_acp_notice(pstRun->i64ConvID, pstRun->i64BotID, "error", acErrCode, pcUseErr);
    }
    if ((NULL != pstRun->pcReplyBuf) && (pstRun->uReplyLen > 0u))
    {
      (void)bf_acp__sb_append(&pcReply, &uRLen, &uRCap, pstRun->pcReplyBuf, pstRun->uReplyLen);
      (void)bf_acp__sb_append_cstr(&pcReply, &uRLen, &uRCap, "\n\n[ACP Error] ");
    }
    else
    {
      (void)bf_acp__sb_append_cstr(&pcReply, &uRLen, &uRCap, "[ACP Error] ");
    }
    (void)bf_acp__sb_append_cstr(&pcReply, &uRLen, &uRCap, pcUseErr);
  }
  else if ((NULL != pstRun->pcReplyBuf) && (pstRun->uReplyLen > 0u))
  {
    (void)bf_acp__sb_append(&pcReply, &uRLen, &uRCap, pstRun->pcReplyBuf, pstRun->uReplyLen);
  }
  else if ((DM_FALSE == bIsCancelled) && (DM_FALSE == pstRun->bHasFlushedSegment))
  {
    (void)bf_acp__sb_append_cstr(&pcReply, &uRLen, &uRCap, "(no output)");
  }
  return pcReply;
}

bool_t bf_acp__probe_transcript_progress(dm_in const bf_acp_slot_st *pstSlot,
                                         dm_io uint64 *pu64SizeIo, dm_io int64 *pi64MtimeIo)
{
  char acPath[768];
  dm_fs_st stReq;
  const dm_stat_st *pstStat = NULL;
  uint64 u64Size = 0u;
  int64 i64MtimeMs = 0;
  bool_t bGrew = DM_FALSE;

  if ((NULL == pstSlot) || (NULL == pu64SizeIo) || (NULL == pi64MtimeIo) ||
      ('\0' == pstSlot->acNativeSessID[0]))
  {
    return DM_FALSE;
  }
  if (DM_FALSE == bf_acp__probe_resolve_path(pstSlot->acVendor, pstSlot->acNativeSessID, acPath,
                                             sizeof(acPath)))
  {
    return DM_FALSE;
  }
  memset(&stReq, 0, sizeof(stReq));
  if (0 != dm_fs_stat(NULL, &stReq, acPath, NULL))
  {
    dm_fs_req_cleanup(&stReq);
    return DM_FALSE;
  }
  pstStat = dm_fs_get_statbuf(&stReq);
  if (NULL != pstStat)
  {
    u64Size = (uint64)pstStat->st_size;
    i64MtimeMs =
        ((int64)pstStat->st_mtim.tv_sec * 1000LL) + ((int64)pstStat->st_mtim.tv_nsec / 1000000LL);
  }
  dm_fs_req_cleanup(&stReq);
  if ((u64Size > *pu64SizeIo) || (i64MtimeMs > *pi64MtimeIo))
  {
    bGrew = DM_TRUE;
  }
  *pu64SizeIo = u64Size;
  *pi64MtimeIo = i64MtimeMs;
  return bGrew;
}

bool_t bf_acp__runner_is_making_progress(dm_io bf_acp_turn_runner_st *pstRun,
                                         dm_in uint64 u64NowMonoMs, dm_out char *pcHintOut,
                                         dm_in size_t uHintCap)
{
  const bf_acp_slot_st *pstSlot = NULL;
  const bf_acp_proc_st *pstProc = NULL;
  uint64 u64LastAct = 0u;
  uint64 u64SilentMs = 0u;
  uint32 u32Mins = 0u;
  bool_t bTranscriptGrew = DM_FALSE;

  if ((NULL != pcHintOut) && (uHintCap > 0u))
  {
    pcHintOut[0] = '\0';
  }
  uint32 u32SilenceMs = (g_stAcpMgr.stCfg.u32TurnSilenceTimeoutMs > 0u)
                            ? g_stAcpMgr.stCfg.u32TurnSilenceTimeoutMs
                            : 600000u;
  if ((NULL == pstRun) || (DM_TRUE != pstRun->bUsed) || (DM_TRUE == pstRun->bFinished))
  {
    return DM_FALSE;
  }
  if (0u == pstRun->u32SlotID)
  {
    if ((pstRun->u64LastProgressMonoMs > 0u) && (u64NowMonoMs > pstRun->u64LastProgressMonoMs) &&
        ((u64NowMonoMs - pstRun->u64LastProgressMonoMs) >= (uint64)u32SilenceMs))
    {
      return DM_FALSE;
    }
    return DM_TRUE;
  }
  pstSlot = bf_acp__slot_by_id(pstRun->u32SlotID);
  pstProc = bf_acp__slot_proc(pstSlot);
  if ((NULL == pstSlot) || (NULL == pstProc) || (BF_ACP_ST_GONE == pstProc->eState))
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == pstProc->bRealProc) && (BF_PROC_H_INVALID != pstProc->hProc) &&
      (DM_FALSE == bf_acp__proc_handle_is_alive(pstProc->hProc)))
  {
    return DM_FALSE;
  }

  u64LastAct = pstRun->u64LastProgressMonoMs;
  if (pstSlot->u64LastRxMonoMs > u64LastAct)
  {
    u64LastAct = pstSlot->u64LastRxMonoMs;
  }
  if ((u64LastAct > 0u) && (u64NowMonoMs > u64LastAct))
  {
    u64SilentMs = u64NowMonoMs - u64LastAct;
  }
  if ((u64SilentMs < BF_ACP_SILENT_HINT_MS) && (u64SilentMs < (uint64)u32SilenceMs))
  {
    return DM_TRUE;
  }

  bTranscriptGrew = bf_acp__probe_transcript_progress(pstSlot, &pstRun->u64LastTranscriptSize,
                                                      &pstRun->i64LastTranscriptMtimeMs);
  u32Mins = (uint32)(u64SilentMs / 60000ULL);
  if (u32Mins < 2u)
  {
    u32Mins = 2u;
  }
  if (DM_TRUE == bTranscriptGrew)
  {
    pstRun->u64LastProgressMonoMs = u64NowMonoMs;
    if ((NULL != pcHintOut) && (uHintCap > 0u))
    {
      (void)snprintf(pcHintOut, uHintCap, "工具/子进程仍在执行（已静默 %um，进程存活）",
                     (unsigned)u32Mins);
    }
    return DM_TRUE;
  }
  if (u64SilentMs >= (uint64)u32SilenceMs)
  {
    return DM_FALSE;
  }
  if ((NULL != pcHintOut) && (uHintCap > 0u))
  {
    (void)snprintf(pcHintOut, uHintCap, "已静默 %um（引擎进程存活，暂未检测到新输出）",
                   (unsigned)u32Mins);
  }
  return DM_FALSE;
}

static bool_t bf_acp__tick_busy_defer(dm_io bf_acp_turn_runner_st *pstRun,
                                      dm_in uint64 u64NowMonoMs)
{
  const bf_acp_slot_st *pstSlot =
      (pstRun->u32SlotID > 0u) ? bf_acp__slot_by_id(pstRun->u32SlotID) : NULL;
  const bf_acp_proc_st *pstProc = bf_acp__slot_proc(pstSlot);
  bool_t bDead = DM_FALSE;

  if ((NULL == pstSlot) || (BF_ACP_ST_GONE == pstSlot->eState) || (NULL == pstProc) ||
      (BF_ACP_ST_GONE == pstProc->eState))
  {
    bDead = DM_TRUE;
  }
  else if ((DM_TRUE == pstProc->bRealProc) && (BF_PROC_H_INVALID != pstProc->hProc) &&
           (DM_FALSE == bf_acp__proc_handle_is_alive(pstProc->hProc)))
  {
    bDead = DM_TRUE;
  }
  if (DM_TRUE == bDead)
  {
    BF_DFX_WARN_RL(&g_stBusyDeferDeadRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "BUSY_DEFER_DEAD",
                                     .i64BotID = pstRun->i64BotID,
                                     .i64TurnID = pstRun->i64TurnID,
                                     .u32SlotID = pstRun->u32SlotID}),
                   NULL);
    bf_acp__runner_finish(pstRun, DM_TRUE, "ACP slot or process gone during busy-defer", NULL);
    return DM_FALSE;
  }
  if ((BF_ACP_ST_READY == pstSlot->eState) && (0u == pstSlot->u32ActiveTurns) &&
      (DM_FALSE == pstSlot->bCancellingTurn))
  {
    BF_DFX_DEBUG((&(bf_dfx_ctx_st){.pcOp = "BUSY_DEFER_READY", .u32SlotID = pstRun->u32SlotID}),
                 NULL);
    bf_acp__runner_on_slot_ready(pstRun->u32SlotID);
    return DM_TRUE;
  }
  if ((pstRun->i64BusyDeferSinceMonoMs > 0) &&
      (u64NowMonoMs >= (uint64)pstRun->i64BusyDeferSinceMonoMs) &&
      ((u64NowMonoMs - (uint64)pstRun->i64BusyDeferSinceMonoMs) >= BF_ACP_BUSY_DEFER_MAX_MS) &&
      (pstRun->u8BusyDeferRetries >= 1u))
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "BUSY_DEFER_TIMEOUT",
                                  .i64BotID = pstRun->i64BotID,
                                  .i64TurnID = pstRun->i64TurnID,
                                  .u32SlotID = pstRun->u32SlotID}),
                "retries=%u", (unsigned)pstRun->u8BusyDeferRetries);
    bf_acp__runner_finish(pstRun, DM_TRUE, "ACP send_prompt busy-defer timed out (>45s)", NULL);
    return DM_FALSE;
  }
  return DM_TRUE;
}

uint8 bf_acp__runner_tick_liveness(dm_io bf_acp_turn_runner_st *pstRun, dm_in uint64 u64NowMonoMs)
{
  const bf_acp_slot_st *pstSlot = NULL;
  const bf_acp_proc_st *pstProc = NULL;
  bool_t bPhysDead = DM_FALSE;
  char acHint[192];

  if ((NULL == pstRun) || (DM_TRUE != pstRun->bUsed) || (DM_TRUE == pstRun->bFinished))
  {
    return 0u;
  }
  if ((DM_FALSE == pstRun->bPromptSent) && (pstRun->i64BusyDeferSinceMonoMs > 0))
  {
    return (DM_TRUE == bf_acp__tick_busy_defer(pstRun, u64NowMonoMs)) ? 1u : 0u;
  }
  if (0u == pstRun->u32SlotID)
  {
    if ((DM_FALSE == pstRun->bWaitUpdaterSettle) &&
        (DM_TRUE == bf_acp__watchdog_tick_runner(pstRun, u64NowMonoMs)))
    {
      return 0u;
    }
    return 1u;
  }
  pstSlot = bf_acp__slot_by_id(pstRun->u32SlotID);
  pstProc = bf_acp__slot_proc(pstSlot);
  if ((NULL == pstSlot) || (NULL == pstProc))
  {
    bPhysDead = DM_TRUE;
  }
  else if (BF_ACP_ST_GONE == pstProc->eState)
  {
    if ((BF_PROC_H_INVALID == pstProc->hProc) ||
        (DM_FALSE == bf_acp__proc_handle_is_alive(pstProc->hProc)))
    {
      bPhysDead = DM_TRUE;
    }
    else
    {
      {
        static bf_dfx_rl_bucket_st s_stKeepaliveGoneRlBkt;
        BF_DFX_WARN_RL(&s_stKeepaliveGoneRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u,
                       (&(bf_dfx_ctx_st){.pcOp = "KEEPALIVE_TRANSIENT_GONE",
                                         .i64BotID = pstRun->i64BotID,
                                         .i64TurnID = pstRun->i64TurnID,
                                         .u32SlotID = pstRun->u32SlotID}),
                       NULL);
      }
      return 2u;
    }
  }
  else if ((DM_TRUE == pstProc->bRealProc) && (BF_PROC_H_INVALID != pstProc->hProc) &&
           (DM_FALSE == bf_acp__proc_handle_is_alive(pstProc->hProc)))
  {
    bPhysDead = DM_TRUE;
  }
  if (DM_TRUE == bPhysDead)
  {
    BF_DFX_WARN_RL(&g_stKeepaliveReapRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "KEEPALIVE_REAP_DEAD",
                                     .i64BotID = pstRun->i64BotID,
                                     .i64TurnID = pstRun->i64TurnID,
                                     .u32SlotID = pstRun->u32SlotID}),
                   NULL);
    bf_acp__runner_finish(pstRun, DM_TRUE, "ACP backend process exited (SIGKILL/EOF)", NULL);
    return 0u;
  }
  if (DM_TRUE == bf_acp__stream_persist_tick_runner(pstRun, u64NowMonoMs))
  {
    return 0u;
  }
  if (DM_TRUE == bf_acp__probe_transcript_progress(pstSlot, &pstRun->u64LastTranscriptSize,
                                                   &pstRun->i64LastTranscriptMtimeMs))
  {
    pstRun->u64LastProgressMonoMs = u64NowMonoMs;
  }
  if (DM_TRUE == bf_acp__watchdog_tick_runner(pstRun, u64NowMonoMs))
  {
    return 0u;
  }

  if ((0u != pstRun->u64LastLivenessEmitMonoMs) &&
      (u64NowMonoMs >= pstRun->u64LastLivenessEmitMonoMs) &&
      ((u64NowMonoMs - pstRun->u64LastLivenessEmitMonoMs) < BF_ACP_SILENT_EMIT_COOLDOWN_MS))
  {
    return 1u;
  }
  acHint[0] = '\0';
  (void)bf_acp__runner_is_making_progress(pstRun, u64NowMonoMs, acHint, sizeof(acHint));
  if ('\0' != acHint[0])
  {
    pstRun->u64LastLivenessEmitMonoMs = u64NowMonoMs;
    bf_acp__runner_emit_phase_labeled(pstRun, "working_silent", acHint);
  }
  return 1u;
}

bool_t bf_acp_is_bot_making_progress(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  uint64 u64Now = 0u;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (i64BotID <= 0))
  {
    return DM_FALSE;
  }
  u64Now = (uint64)bf_now_mono_ms();
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_turn_runner_st *pstRun = &g_astAcpRunners[u32I];
    if ((DM_TRUE != pstRun->bUsed) || (DM_TRUE == pstRun->bFinished) ||
        (pstRun->i64BotID != i64BotID))
    {
      continue;
    }
    if (DM_TRUE == bf_acp__runner_is_making_progress(pstRun, u64Now, NULL, 0u))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bool_t bf_acp_has_active_turn_for_bot(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (i64BotID <= 0))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_turn_runner_st *pstRun = &g_astAcpRunners[u32I];
    const bf_acp_slot_st *pstSlot = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE == pstRun->bUsed) && (DM_FALSE == pstRun->bFinished) &&
        (pstRun->i64BotID == i64BotID))
    {
      return DM_TRUE;
    }
    if ((DM_TRUE == pstSlot->bUsed) && (pstSlot->u32ActiveTurns > 0u) &&
        (pstSlot->i64BotID == i64BotID))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

int bf_acp_cluster_bot_get(dm_in int64 i64BotID, dm_out struct bf_cluster_bot_info *pstOut,
                           dm_io void *pvUser)
{
  int iRc = DM_OK;
  (void)pvUser;
  if (NULL == pstOut)
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->i64BotID = i64BotID;
  iRc =
      bf_chat_bot_get_exec_info(i64BotID, pstOut->acExecDeviceID, sizeof(pstOut->acExecDeviceID),
                                &pstOut->i64BindEpoch, pstOut->acVendor, sizeof(pstOut->acVendor));
  if (DM_OK == iRc)
  {
    pstOut->bTurnRunning = ((DM_TRUE == bf_chat_bot_has_active_turn(i64BotID)) ||
                            (DM_TRUE == bf_acp_has_active_turn_for_bot(i64BotID)) ||
                            (bf_cluster_rturn_out_turn_for_bot(i64BotID, NULL) > 0))
                               ? DM_TRUE
                               : DM_FALSE;
  }
  return iRc;
}

int bf_acp_cluster_turn_cancel(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                               dm_io void *pvUser)
{
  bf_cluster_status_st stCl;
  bool_t bTargetRemote = DM_FALSE;
  bool_t bLocalActive = DM_FALSE;
  bool_t bChatActive = DM_FALSE;
  int64 i64RTurn = 0;
  int iRc = DM_OK;

  (void)pvUser;
  if (i64BotID <= 0)
  {
    return DM_INVALID;
  }
  memset(&stCl, 0, sizeof(stCl));
  (void)bf_cluster_status_get(&stCl);
  bTargetRemote =
      ((NULL != pcDeviceID) && ('\0' != pcDeviceID[0]) && (0 != strcmp(pcDeviceID, "local")) &&
       (('\0' == stCl.acLocalDeviceID[0]) || (0 != strcmp(pcDeviceID, stCl.acLocalDeviceID))))
          ? DM_TRUE
          : DM_FALSE;
  bLocalActive = bf_acp_has_active_turn_for_bot(i64BotID);
  i64RTurn = bf_cluster_rturn_out_turn_for_bot(i64BotID, pcDeviceID);
  if (i64RTurn <= 0)
  {
    i64RTurn = bf_cluster_rturn_out_turn_for_bot(i64BotID, NULL);
  }
  bChatActive = bf_chat_bot_has_active_turn(i64BotID);

  if ((i64RTurn > 0) || (DM_TRUE == bTargetRemote))
  {
    iRc = bf_cluster_rturn_cancel(i64RTurn, i64BotID, NULL);
    if ((DM_OK != iRc) && ((i64RTurn > 0) || (DM_NOT_FOUND != iRc)))
    {
      return iRc;
    }
  }
  if (DM_TRUE == bLocalActive)
  {
    iRc = bf_acp_cancel_turn_by_id(0, i64BotID);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  if (DM_TRUE == bChatActive)
  {
    iRc = bf_chat_turn_cancel(0, i64BotID, NULL, NULL);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  return DM_OK;
}

bool_t bf_acp__proc_handle_is_alive(dm_in bf_proc_h hProc)
{
  bf_proc_info_st astList[BF_PROC_MAX];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  if ((BF_PROC_H_INVALID == hProc) || (DM_OK != proc_list(astList, BF_PROC_MAX, &u32Cnt)))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (astList[u32I].hProc == hProc)
    {
      return ((BF_PROC_ST_RUN == astList[u32I].u8State) && (astList[u32I].iPid > 0))
                 ? dm_proc_is_alive(astList[u32I].iPid)
                 : DM_FALSE;
    }
  }
  return DM_FALSE;
}

static bf_dfx_rl_bucket_st g_stLiveWriteBusyRlBkt;
static bf_dfx_rl_bucket_st g_stLiveDeadlockRlBkt;
static bf_dfx_rl_bucket_st g_stLiveCongestRlBkt;

void bf_acp__proc_on_write_result(dm_io bf_acp_proc_st *pstProc, dm_in int iRc)
{
  uint64 u64Now = 0u;
  uint64 u64Ref = 0u;
  bool_t bAlive = DM_FALSE;

  if ((NULL == pstProc) || (DM_TRUE != pstProc->bUsed) || (BF_ACP_ST_GONE == pstProc->eState) ||
      (BF_PROC_H_INVALID == pstProc->hProc))
  {
    return;
  }
  if (DM_OK == iRc)
  {
    pstProc->u32WriteBusyStreak = 0u;
    pstProc->bWriteCongested = DM_FALSE;
    return;
  }
  if (DM_TRUE != pstProc->bRealProc)
  {
    return;
  }
  if ((DM_TRUE == bf_acp__is_dead_pipe_rc(iRc)) &&
      (DM_FALSE == bf_acp__proc_handle_is_alive(pstProc->hProc)))
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "PROC_DEAD_PIPE", .i32Rc = iRc}), "proc=%u err=%s",
                (unsigned)pstProc->u32ProcID, bf_errno_name(iRc));
    bf_acp__proc_teardown_and_notify(pstProc, -1, 0, DM_TRUE, 0u, "ACP stdin dead pipe (EOF/GONE)");
    return;
  }
  if (DM_BUSY != iRc)
  {
    return;
  }
  u64Now = (uint64)bf_now_mono_ms();
  u64Ref =
      (pstProc->u64LastRxMonoMs > 0u) ? pstProc->u64LastRxMonoMs : pstProc->u64LastActiveMonoMs;
  pstProc->u32WriteBusyStreak++;
  if ((pstProc->u32WriteBusyStreak < 3u) || (u64Now < u64Ref) || ((u64Now - u64Ref) <= 10000ULL))
  {
    return;
  }
  bAlive = bf_acp__proc_handle_is_alive(pstProc->hProc);
  if ((DM_FALSE == pstProc->bSharedMux) || (DM_FALSE == bAlive))
  {
    BF_DFX_WARN_RL(&g_stLiveWriteBusyRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u,
                   (&(bf_dfx_ctx_st){.pcOp = "PROC_WRITE_BUSY_KILL"}), "proc=%u streak=%u",
                   (unsigned)pstProc->u32ProcID, (unsigned)pstProc->u32WriteBusyStreak);
    if (DM_TRUE == bAlive)
    {
      (void)proc_kill(pstProc->hProc);
    }
    bf_acp__proc_teardown_and_notify(pstProc, -1, 0, DM_TRUE, 0u,
                                     "ACP stdin write queue blocked (>10s)");
    return;
  }
  pstProc->bWriteCongested = DM_TRUE;
  if ((pstProc->u32WriteBusyStreak >= 6u) && ((u64Now - u64Ref) > 30000ULL))
  {
    BF_DFX_WARN_RL(&g_stLiveDeadlockRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u,
                   (&(bf_dfx_ctx_st){.pcOp = "SHARED_PROC_DEADLOCK"}), "proc=%u streak=%u",
                   (unsigned)pstProc->u32ProcID, (unsigned)pstProc->u32WriteBusyStreak);
    (void)proc_kill(pstProc->hProc);
    bf_acp__proc_teardown_and_notify(pstProc, -1, 0, DM_TRUE, 0u,
                                     "ACP shared proc write deadlock (>30s)");
  }
  else
  {
    BF_DFX_WARN_RL(&g_stLiveCongestRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u,
                   (&(bf_dfx_ctx_st){.pcOp = "SHARED_PROC_CONGESTED"}), "proc=%u streak=%u",
                   (unsigned)pstProc->u32ProcID, (unsigned)pstProc->u32WriteBusyStreak);
  }
}

int bf_acp_trace_list(dm_in int64 i64TurnID, dm_out bf_acp_trace_item_st *pastOut,
                      dm_in uint32 u32Cap, dm_out uint32 *pu32Count)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;
  uint32 u32Start = 0u;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pu32Count))
  {
    return DM_INVALID;
  }
  u32Start = (g_stAcpMgr.u32TraceCount < BF_ACP_TRACE_RING_MAX)
                 ? 0u
                 : (g_stAcpMgr.u32TraceHead % BF_ACP_TRACE_RING_MAX);
  for (u32I = 0u; u32I < g_stAcpMgr.u32TraceCount; u32I++)
  {
    uint32 u32Idx = (u32Start + u32I) % BF_ACP_TRACE_RING_MAX;
    const bf_acp_trace_item_st *pstT = &g_stAcpMgr.astTrace[u32Idx];
    if ((i64TurnID > 0) && (pstT->i64TurnID != i64TurnID))
    {
      continue;
    }
    if ((NULL != pastOut) && (u32Cnt < u32Cap))
    {
      pastOut[u32Cnt] = *pstT;
    }
    u32Cnt++;
  }
  *pu32Count = u32Cnt;
  return DM_OK;
}
