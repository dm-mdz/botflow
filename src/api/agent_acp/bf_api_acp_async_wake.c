/**
 ******************************************************************************
 * @file    bf_api_acp_async_wake.c
 * @brief   ANOM-15 异步子体唤醒单轨捕获状态机（ACP 实时主轨 + 15s 挂子体开场段
 *          封口 + 预建缓冲 + 12s 静默封口 + 30m 自动解武装 + 厂商切换/多槽围栏）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.async"

#include "bf_api_acp_priv.h"
#include "common/bf_dfx_log.h"
#include "biz/chat/bf_biz_chat_stream_msg.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"

#include <string.h>

typedef struct bf_acp_async_open_ctx
{
  uint32 u32MgrEpoch;
  uint32 u32SlotID;
  uint32 u32SlotGen;
  uint32 u32RunnerIdx;
  uint64 u64RunSeq;
  int64 i64BotID;
} bf_acp_async_open_ctx_st;

/* ========================================================================== */
/* 1. 工具名匹配、运行期工具检查与按需 5s 定时器                               */
/* ========================================================================== */

static bool_t bf_acp__async_is_subagent_tool(dm_in const char *pcToolName)
{
  if ((NULL == pcToolName) || ('\0' == pcToolName[0]))
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == bf_contains_ci(pcToolName, "invoke_subagent")) ||
      (DM_TRUE == bf_contains_ci(pcToolName, "schedule")) ||
      (DM_TRUE == bf_contains_ci(pcToolName, "swarm")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf_acp__has_running_tool_or_wait(dm_in const bf_acp_turn_runner_st *pstRun)
{
  uint32 u32I = 0u;
  bf_push_presence_st stPres;

  if (NULL == pstRun)
  {
    return DM_TRUE;
  }
  for (u32I = 0u; u32I < pstRun->u32BlockCount; u32I++)
  {
    if ((BF_ACP_SBLK_TOOL == pstRun->pastBlocks[u32I].eKind) &&
        (0 == strcmp(pstRun->pastBlocks[u32I].acToolStatus, "running")))
    {
      return DM_TRUE;
    }
  }
  memset(&stPres, 0, sizeof(stPres));
  if ((pstRun->i64BotID > 0) && (DM_OK == push_presence_get(pstRun->i64BotID, &stPres)) &&
      (BF_BOT_ST_WAITING_USER == stPres.eState))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf_acp__async_has_any_armed(void)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE == pstS->bUsed) && (DM_TRUE == pstS->bAsyncTimerArmed))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void bf_acp__async_stop_timer(dm_io bf_acp_slot_st *pstSlot)
{
  if ((NULL == pstSlot) || (DM_FALSE == pstSlot->bAsyncTimerArmed))
  {
    return;
  }
  pstSlot->bAsyncTimerArmed = DM_FALSE;
  if ((DM_TRUE == g_stAcpMgr.bAsyncPollArmed) && (DM_FALSE == bf_acp__async_has_any_armed()))
  {
    g_stAcpMgr.bAsyncPollArmed = DM_FALSE;
    (void)sched_cancel_key("acp.async.wake.poll");
  }
}

static void bf_acp__async_on_sched_tick(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvU)
{
  uint32 u32I = 0u;
  uint64 u64Now = 0u;

  (void)pvU;
  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pstCtx) ||
      (pstCtx->u64Tag != (uint64)g_stAcpMgr.u32MgrEpoch))
  {
    g_stAcpMgr.bAsyncPollArmed = DM_FALSE;
    (void)sched_cancel_key("acp.async.wake.poll");
    return;
  }
  u64Now = (uint64)bf_now_mono_ms();
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstSlot = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE == pstSlot->bUsed) && (DM_TRUE == pstSlot->bAsyncTimerArmed))
    {
      (void)bf_acp__async_tick_slot(pstSlot, u64Now);
    }
  }
  if ((DM_TRUE == g_stAcpMgr.bAsyncPollArmed) && (DM_FALSE == bf_acp__async_has_any_armed()))
  {
    g_stAcpMgr.bAsyncPollArmed = DM_FALSE;
    (void)sched_cancel_key("acp.async.wake.poll");
  }
}

static void bf_acp__async_ensure_timer(dm_io bf_acp_slot_st *pstSlot)
{
  if ((NULL == pstSlot) || (DM_TRUE == pstSlot->bAsyncTimerArmed) ||
      (DM_TRUE != g_stAcpMgr.bInited))
  {
    return;
  }
  pstSlot->bAsyncTimerArmed = DM_TRUE;
  if (DM_FALSE == g_stAcpMgr.bAsyncPollArmed)
  {
    bf_sched_job_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.pcKey = "acp.async.wake.poll";
    stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
    stReq.u32DelayMs = (uint32)BF_ACP_ASYNC_POLL_INTERVAL_MS;
    stReq.u32RepeatMs = (uint32)BF_ACP_ASYNC_POLL_INTERVAL_MS;
    stReq.u64Tag = (uint64)g_stAcpMgr.u32MgrEpoch;
    stReq.pfCb = bf_acp__async_on_sched_tick;
    if (DM_OK == sched_schedule(&stReq, NULL))
    {
      g_stAcpMgr.bAsyncPollArmed = DM_TRUE;
    }
  }
}

void bf_acp__async_reset_slot(dm_io bf_acp_slot_st *pstSlot)
{
  if (NULL == pstSlot)
  {
    return;
  }
  bf_acp__async_stop_timer(pstSlot);
  pstSlot->u64HeldAsyncPromptReqID = 0u;
  pstSlot->i64LastAsyncOriginConvID = 0;
  pstSlot->bAsyncSubagentArmed = DM_FALSE;
  pstSlot->bAsyncStreamActive = DM_FALSE;
  pstSlot->bAsyncFenced = DM_FALSE;
  pstSlot->u64AsyncArmedMonoMs = 0u;
  pstSlot->u64AsyncLastEventMonoMs = 0u;
  pstSlot->i64AsyncTurnID = 0;
  pstSlot->i64AsyncMsgID = 0;
}

/* ========================================================================== */
/* 2. ANOM-15 工具武装、15s 挂子体开场段封口（6 守卫）与 Held ReqID 闭环       */
/* ========================================================================== */

void bf_acp__async_on_tool_observe(dm_io bf_acp_slot_st *pstSlot, dm_in int64 i64OriginConvID,
                                   dm_in const char *pcToolName)
{
  uint64 u64Now = 0u;
  int64 i64EffConv = 0;

  if ((NULL == pstSlot) || (DM_FALSE == bf_acp__async_is_subagent_tool(pcToolName)))
  {
    return;
  }
  u64Now = (uint64)bf_now_mono_ms();
  i64EffConv = (i64OriginConvID > 0)
                   ? i64OriginConvID
                   : ((pstSlot->u32PromptRouteCount > 0u) ? pstSlot->astPromptRoutes[0].i64ConvID
                                                          : pstSlot->i64ConvID);
  if (0 == strcmp(pstSlot->acLastChannelKind, "dm_bot"))
  {
    if ((i64EffConv > 0) && (pstSlot->i64LastAsyncOriginConvID == i64EffConv))
    {
      pstSlot->i64LastAsyncOriginConvID = 0;
    }
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "ASYNC_ORIGIN_GUARD",
                                  .i64ConvID = i64EffConv,
                                  .i64BotID = pstSlot->i64BotID,
                                  .u32SlotID = pstSlot->u32SlotID}),
                "kind=%s tool=%s prev_origin=%lld", pstSlot->acLastChannelKind,
                (NULL != pcToolName) ? pcToolName : "",
                (long long)pstSlot->i64LastAsyncOriginConvID);
    return;
  }
  pstSlot->bAsyncSubagentArmed = DM_TRUE;
  pstSlot->u64AsyncArmedMonoMs = u64Now;
  if (i64EffConv > 0)
  {
    pstSlot->i64LastAsyncOriginConvID = i64EffConv;
  }
  bf_acp__async_ensure_timer(pstSlot);
}

bool_t bf_acp__async_try_seal_opening_segment(dm_io bf_acp_turn_runner_st *pstRun,
                                              dm_io bf_acp_slot_st *pstSlot,
                                              dm_in uint64 u64NowMonoMs)
{
  uint64 u64LastAct = 0u;
  uint64 u64HeldReq = 0u;
  bf_acp_proc_st *pstProc = NULL;
  bf_acp_update_ev_st stEv;

  /* 6 项开场封口守卫 + 仅武装态（bAsyncSubagentArmed==TRUE）才允许 15s 封口 */
  if ((NULL == pstRun) || (NULL == pstSlot) || (DM_TRUE != pstSlot->bAsyncSubagentArmed) ||
      (DM_TRUE != pstRun->bPromptSent) || ('\0' != pstRun->acOriginDeviceID[0]) ||
      (0u == pstRun->uReplyLen))
  {
    return DM_FALSE;
  }
  if ((pstRun->u32BlockCount > 0u) &&
      (BF_ACP_SBLK_TEXT != pstRun->pastBlocks[pstRun->u32BlockCount - 1u].eKind))
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == bf_acp__has_running_tool_or_wait(pstRun)) || (0u != pstSlot->u64SteerReqID) ||
      (DM_TRUE == pstSlot->bSilentRetireTurn))
  {
    return DM_FALSE;
  }
  u64LastAct = pstRun->u64LastProgressMonoMs;
  if (pstSlot->u64LastRxMonoMs > u64LastAct)
  {
    u64LastAct = pstSlot->u64LastRxMonoMs;
  }
  if ((0u == u64LastAct) || (u64NowMonoMs < u64LastAct) ||
      ((u64NowMonoMs - u64LastAct) < BF_ACP_ASYNC_SEG_SEAL_MS))
  {
    return DM_FALSE;
  }
  if (DM_TRUE == bf_acp__probe_transcript_progress(pstSlot, &pstRun->u64LastTranscriptSize,
                                                   &pstRun->i64LastTranscriptMtimeMs))
  {
    return DM_FALSE;
  }

  u64HeldReq = (pstSlot->u32PromptRouteCount > 0u) ? pstSlot->astPromptRoutes[0].u64ReqID
                                                   : pstSlot->u64PromptReqID;
  BF_DFX_DEBUG((&(bf_dfx_ctx_st){.pcOp = "ASYNC_SEG_SEAL",
                                 .i64ConvID = pstRun->i64ConvID,
                                 .i64BotID = pstRun->i64BotID,
                                 .i64TurnID = pstRun->i64TurnID}),
               "held_req=%llu", (unsigned long long)u64HeldReq);

  pstProc = bf_acp__slot_proc(pstSlot);
  if ((NULL != pstProc) && (pstSlot->u32ActiveTurns > 0u))
  {
    pstProc->u32ActiveTurns = (pstProc->u32ActiveTurns >= pstSlot->u32ActiveTurns)
                                  ? (pstProc->u32ActiveTurns - pstSlot->u32ActiveTurns)
                                  : 0u;
  }
  pstSlot->u32ActiveTurns = 0u;
  pstSlot->acActiveCodexTurnID[0] = '\0';
  bf_acp__slot_clear_prompt_reqs(pstSlot);
  if (u64HeldReq > 0u)
  {
    pstSlot->u64HeldAsyncPromptReqID = u64HeldReq;
  }
  pstSlot->u64AsyncArmedMonoMs = u64NowMonoMs;
  bf_acp__slot_stop_timer(pstSlot);
  pstSlot->bCancellingTurn = DM_FALSE;

  memset(&stEv, 0, sizeof(stEv));
  bf_acp__fill_ev_slot_ctx(pstSlot, &stEv);
  bf_acp__complete_turn_done_ok(pstSlot, &stEv, "end_turn");
  bf_acp__async_ensure_timer(pstSlot);
  return DM_TRUE;
}

bool_t bf_acp__async_try_consume_held_resp(dm_io bf_acp_slot_st *pstSlot, dm_in uint64 u64RespID,
                                           dm_in bool_t bHasErr, dm_in const char *pcStopReason)
{
  (void)bHasErr;
  (void)pcStopReason;
  if ((NULL == pstSlot) || (0u == u64RespID) || (u64RespID != pstSlot->u64HeldAsyncPromptReqID))
  {
    return DM_FALSE;
  }
  BF_DFX_DEBUG((&(bf_dfx_ctx_st){.pcOp = "ASYNC_HELD_SETTLED",
                                 .i64BotID = pstSlot->i64BotID,
                                 .u32SlotID = pstSlot->u32SlotID}),
               "req=%llu", (unsigned long long)u64RespID);
  if (DM_TRUE == pstSlot->bAsyncStreamActive)
  {
    bf_acp__async_seal_active(pstSlot, DM_TRUE, "held_prompt_done");
  }
  else
  {
    bf_acp__async_reset_slot(pstSlot);
  }
  return DM_TRUE;
}

/* ========================================================================== */
/* 3. Track 1（ACP 主轨）未归属帧捕获、厂商切换/多槽围栏、预建缓冲与封口       */
/* ========================================================================== */

static void bf_acp__async_buffer_ev(dm_io bf_acp_slot_st *pstSlot,
                                    dm_io bf_acp_turn_runner_st *pstRun,
                                    dm_in const bf_acp_update_ev_st *pstEv)
{
  pstRun->u64LastProgressMonoMs = (uint64)bf_now_mono_ms();
  pstSlot->u64AsyncLastEventMonoMs = pstRun->u64LastProgressMonoMs;
  pstSlot->u64AsyncArmedMonoMs = pstRun->u64LastProgressMonoMs;
  bf_acp__stream_state_ingest_ev(pstSlot, pstEv);
  if (BF_ACP_U_TEXT_CHUNK == pstEv->eKind)
  {
    (void)bf_acp__sb_append_cstr(&pstRun->pcReplyBuf, &pstRun->uReplyLen, &pstRun->uReplyCap,
                                 pstEv->acText);
  }
}

static void bf_acp__async_emit_chunked_block(dm_in const bf_acp_slot_st *pstSlot,
                                             dm_io bf_acp_update_ev_st *pstEv,
                                             dm_in const char *pcText, dm_in bool_t bIsThought)
{
  const char *pcCur = pcText;
  size_t uRem = (NULL != pcText) ? strlen(pcText) : 0u;
  size_t uMax = sizeof(pstEv->acText) - 1u;

  pstEv->eKind = (DM_TRUE == bIsThought) ? BF_ACP_U_THOUGHT_CHUNK : BF_ACP_U_TEXT_CHUNK;
  while (uRem > 0u)
  {
    size_t uTake = bf_utf8_slice_len(pcCur, uRem, uMax);
    memcpy(pstEv->acText, pcCur, uTake);
    pstEv->acText[uTake] = '\0';
    bf_acp__telemetry_emit_chunk_push(pstSlot, pstEv, bIsThought);
    pcCur += uTake;
    uRem -= uTake;
  }
}

static void bf_acp__async_flush_buffered_to_m2(dm_in const bf_acp_slot_st *pstSlot,
                                               dm_in const bf_acp_turn_runner_st *pstRun)
{
  uint32 u32I = 0u;
  bf_acp_update_ev_st stEv;

  if ((NULL == pstSlot) || (NULL == pstRun) || (DM_TRUE != g_stAcpMgr.stHooks.bDispatchToBiz))
  {
    return;
  }
  for (u32I = 0u; u32I < pstRun->u32BlockCount; u32I++)
  {
    const bf_acp_stream_block_st *pstB = &pstRun->pastBlocks[u32I];
    memset(&stEv, 0, sizeof(stEv));
    stEv.u32SlotID = pstSlot->u32SlotID;
    stEv.i64ProjID = pstSlot->i64ProjID;
    stEv.i64ConvID = pstRun->i64ConvID;
    stEv.i64BotID = pstRun->i64BotID;
    stEv.i64TurnID = pstRun->i64TurnID;
    stEv.i64MsgID = pstRun->i64StreamingMsgID;
    stEv.i64ConvSeq = pstRun->i64StreamingConvSeq;
    if ((BF_ACP_SBLK_TEXT == pstB->eKind) && (NULL != pstB->pcText))
    {
      bf_acp__async_emit_chunked_block(pstSlot, &stEv, pstB->pcText, DM_FALSE);
    }
    else if ((BF_ACP_SBLK_THINKING == pstB->eKind) && (NULL != pstB->pcText))
    {
      bf_acp__async_emit_chunked_block(pstSlot, &stEv, pstB->pcText, DM_TRUE);
    }
    else if (BF_ACP_SBLK_TOOL == pstB->eKind)
    {
      stEv.eKind = BF_ACP_U_TOOL_CALL;
      bf_acp__copy_str(stEv.acToolID, sizeof(stEv.acToolID), pstB->acToolID);
      bf_acp__copy_str(stEv.acToolName, sizeof(stEv.acToolName), pstB->acToolName);
      bf_acp__copy_str(stEv.acToolStatus, sizeof(stEv.acToolStatus), pstB->acToolStatus);
      bf_acp__copy_str(stEv.acToolDetail, sizeof(stEv.acToolDetail), pstB->acToolDetail);
      bf_acp__stream_state_emit_tool_push(pstSlot, &stEv);
    }
  }
}

static bool_t bf_acp__async_bot_vendor_changed(dm_in const bf_acp_slot_st *pstSlot)
{
  char acCurVendor[32];

  if ((NULL == pstSlot) || (pstSlot->i64BotID <= 0) || ('\0' == pstSlot->acVendor[0]))
  {
    return DM_FALSE;
  }
  acCurVendor[0] = '\0';
  if ((DM_TRUE ==
       bf_chat_bot_get_vendor_cached(pstSlot->i64BotID, acCurVendor, sizeof(acCurVendor))) &&
      ('\0' != acCurVendor[0]) && (0 != strcmp(acCurVendor, pstSlot->acVendor)))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf_acp__async_bot_has_other_active(dm_in int64 i64BotID, dm_in uint32 u32SelfSlotID)
{
  uint32 u32I = 0u;

  if (i64BotID <= 0)
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    const bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE == pstR->bUsed) && (DM_FALSE == pstR->bFinished) && (pstR->i64BotID == i64BotID) &&
        (pstR->u32SlotID != u32SelfSlotID))
    {
      return DM_TRUE;
    }
    if ((DM_TRUE == pstS->bUsed) && (pstS->i64BotID == i64BotID) &&
        (pstS->u32SlotID != u32SelfSlotID) &&
        ((pstS->u32ActiveTurns > 0u) || (BF_ACP_ST_HANDSHAKING == pstS->eState) ||
         (BF_ACP_ST_STARTING == pstS->eState)))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf_acp__async_proc_has_handshaking_sess(dm_in const bf_acp_slot_st *pstSlot)
{
  uint32 u32I = 0u;

  if ((NULL == pstSlot) || ('\0' == pstSlot->acNativeSessID[0]))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_slot_st *pstO = &g_stAcpMgr.astSlots[u32I];
    if ((pstO == pstSlot) || (DM_TRUE != pstO->bUsed) || (pstO->u32ProcID != pstSlot->u32ProcID) ||
        (pstO->u32ProcGen != pstSlot->u32ProcGen))
    {
      continue;
    }
    if (((BF_ACP_ST_HANDSHAKING == pstO->eState) || (BF_ACP_ST_STARTING == pstO->eState)) &&
        (0 == strcmp(pstO->acWantedResumeSessID, pstSlot->acNativeSessID)))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

void bf_acp__async_fence_bot_other_slots(dm_in int64 i64BotID, dm_in uint32 u32KeepSlotID,
                                         dm_in const char *pcReason)
{
  uint32 u32I = 0u;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (i64BotID <= 0))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstO = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE != pstO->bUsed) || (pstO->i64BotID != i64BotID) ||
        (pstO->u32SlotID == u32KeepSlotID))
    {
      continue;
    }
    if (DM_TRUE == pstO->bAsyncStreamActive)
    {
      bf_acp__async_seal_active(pstO, DM_TRUE, (NULL != pcReason) ? pcReason : "slot_switch");
    }
    else if ((DM_TRUE == pstO->bAsyncSubagentArmed) || (0u != pstO->u64HeldAsyncPromptReqID) ||
             (DM_TRUE == pstO->bAsyncTimerArmed))
    {
      bf_acp__async_reset_slot(pstO);
    }
    pstO->bAsyncFenced = DM_TRUE;
  }
}

void bf_acp__async_on_turn_opened(dm_in int iRc, dm_in const bf_chat_async_turn_open_out_st *pstOut,
                                  dm_io void *pvUser)
{
  bf_acp_async_open_ctx_st *pstC = (bf_acp_async_open_ctx_st *)pvUser;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_turn_runner_st *pstRun = NULL;

  int64 i64OpenBotID = 0;

  if (NULL == pstC)
  {
    return;
  }
  i64OpenBotID = pstC->i64BotID;
  if ((DM_TRUE == g_stAcpMgr.bInited) && (pstC->u32MgrEpoch == g_stAcpMgr.u32MgrEpoch))
  {
    pstSlot = bf_acp__slot_by_id(pstC->u32SlotID);
    if ((NULL != pstSlot) && (pstSlot->u32Gen != pstC->u32SlotGen))
    {
      pstSlot = NULL;
    }
  }
  if ((NULL != pstSlot) && (pstC->u32RunnerIdx < BF_ACP_SLOT_MAX))
  {
    bf_acp_turn_runner_st *pstCand = &g_astAcpRunners[pstC->u32RunnerIdx];
    if ((DM_TRUE == pstCand->bUsed) && (DM_FALSE == pstCand->bFinished) &&
        (pstCand->u64RunSeq == pstC->u64RunSeq))
    {
      pstRun = pstCand;
    }
  }
  dm_free_tag(pstC);
  if ((NULL == pstSlot) || (NULL == pstRun))
  {
    if ((DM_OK == iRc) && (NULL != pstOut) && (pstOut->i64TurnID > 0))
    {
      (void)bf_chat_turn_finish(pstOut->i64TurnID, pstOut->i64ConvID, i64OpenBotID, "", "{}",
                                "aborted", NULL, NULL);
    }
    return;
  }
  pstRun->bPrecreateInFlight = DM_FALSE;
  if ((DM_OK != iRc) || (NULL == pstOut) || (pstOut->i64TurnID <= 0) || (pstOut->i64MsgID <= 0))
  {
    BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "ASYNC_TURN_OPEN_FAIL",
                                   .u32SlotID = pstSlot->u32SlotID,
                                   .i32Rc = iRc}),
                 NULL);
    pstSlot->bAsyncStreamActive = DM_FALSE;
    bf_acp__runner_clear(pstRun);
    return;
  }
  if ((DM_TRUE == pstSlot->bAsyncFenced) ||
      (DM_TRUE == bf_acp__async_bot_vendor_changed(pstSlot)) ||
      (DM_TRUE == bf_acp__async_bot_has_other_active(pstSlot->i64BotID, pstSlot->u32SlotID)))
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "ASYNC_WAKE_FENCE",
                                  .i64BotID = pstSlot->i64BotID,
                                  .i64TurnID = pstOut->i64TurnID,
                                  .u32SlotID = pstSlot->u32SlotID}),
                NULL);
    pstRun->i64ConvID = pstOut->i64ConvID;
    pstRun->i64TurnID = pstOut->i64TurnID;
    pstRun->i64StreamingMsgID = pstOut->i64MsgID;
    pstRun->i64StreamingConvSeq = pstOut->i64ConvSeq;
    pstSlot->bAsyncStreamActive = DM_FALSE;
    bf_acp__runner_finish_ex(pstRun, DM_FALSE, DM_TRUE, NULL, "{}");
    return;
  }
  pstRun->i64ConvID = pstOut->i64ConvID;
  pstRun->i64TurnID = pstOut->i64TurnID;
  pstRun->i64StreamingMsgID = pstOut->i64MsgID;
  pstRun->i64StreamingConvSeq = pstOut->i64ConvSeq;
  pstSlot->i64ConvID = pstOut->i64ConvID;
  pstSlot->i64ActiveTurnID = pstOut->i64TurnID;
  pstSlot->i64AsyncTurnID = pstOut->i64TurnID;
  pstSlot->i64AsyncMsgID = pstOut->i64MsgID;

  bf_acp__async_flush_buffered_to_m2(pstSlot, pstRun);
  bf_acp__stream_persist_mark_dirty(pstRun, pstSlot);
  if (DM_TRUE == pstRun->bSealPendingAfterOpen)
  {
    bool_t bDisarm = pstRun->bDisarmAfterOpenSeal;
    char acReason[32];
    bf_acp__copy_str(acReason, sizeof(acReason), pstRun->acPendingSealReason);
    pstRun->bSealPendingAfterOpen = DM_FALSE;
    bf_acp__async_seal_active(pstSlot, bDisarm, acReason);
  }
}

bool_t bf_acp__async_on_unsolicited_ev(dm_io bf_acp_slot_st *pstSlot,
                                       dm_in const bf_acp_update_ev_st *pstEv)
{
  bf_acp_turn_runner_st *pstRun = NULL;
  bf_acp_async_open_ctx_st *pstCtx = NULL;
  uint64 u64Now = 0u;
  int iRc = DM_OK;

  if ((NULL == pstSlot) || (NULL == pstEv) || (BF_ACP_ST_READY != pstSlot->eState) ||
      (pstSlot->u32ActiveTurns > 0u) || (pstSlot->u32PromptRouteCount > 0u) ||
      (DM_TRUE != g_stAcpMgr.stHooks.bDispatchToBiz) || (DM_TRUE == pstSlot->bAsyncFenced) ||
      (DM_TRUE == pstSlot->bCancellingTurn) || (DM_TRUE == pstSlot->bSilentRetireTurn) ||
      (pstSlot->i64BotID <= 0))
  {
    return DM_FALSE;
  }
  if (DM_TRUE == bf_acp__async_bot_vendor_changed(pstSlot))
  {
    bf_acp__async_seal_active(pstSlot, DM_TRUE, "vendor_switch");
    pstSlot->bAsyncFenced = DM_TRUE;
    return DM_FALSE;
  }
  if ((DM_TRUE == bf_acp__async_bot_has_other_active(pstSlot->i64BotID, pstSlot->u32SlotID)) ||
      (DM_TRUE == bf_acp__async_proc_has_handshaking_sess(pstSlot)) ||
      (DM_TRUE == bf_acp__has_pending_human_preempt(pstSlot->i64BotID)))
  {
    return DM_FALSE;
  }
  if ((BF_ACP_U_TEXT_CHUNK != pstEv->eKind) && (BF_ACP_U_THOUGHT_CHUNK != pstEv->eKind) &&
      (BF_ACP_U_TOOL_CALL != pstEv->eKind))
  {
    return DM_FALSE;
  }

  u64Now = (uint64)bf_now_mono_ms();
  pstSlot->u64AsyncLastEventMonoMs = u64Now;
  pstSlot->u64AsyncArmedMonoMs = u64Now;

  pstRun = bf_acp__runner_find_by_slot(pstSlot->u32SlotID);
  if (NULL != pstRun)
  {
    if (DM_TRUE == pstRun->bPrecreateInFlight)
    {
      bf_acp__async_buffer_ev(pstSlot, pstRun, pstEv);
      return DM_TRUE;
    }
    return DM_FALSE;
  }

  pstRun = bf_acp__runner_alloc_implicit_async(pstSlot);
  if (NULL == pstRun)
  {
    return DM_FALSE;
  }
  pstRun->bPrecreateInFlight = DM_TRUE;
  pstSlot->bAsyncStreamActive = DM_TRUE;
  bf_acp__async_buffer_ev(pstSlot, pstRun, pstEv);

  pstCtx = (bf_acp_async_open_ctx_st *)dm_calloc_tag(1u, sizeof(*pstCtx), DM_MEM_TAG_SCENARIO);
  if (NULL == pstCtx)
  {
    pstRun->bPrecreateInFlight = DM_FALSE;
    pstSlot->bAsyncStreamActive = DM_FALSE;
    bf_acp__runner_clear(pstRun);
    return DM_FALSE;
  }
  pstCtx->u32MgrEpoch = g_stAcpMgr.u32MgrEpoch;
  pstCtx->u32SlotID = pstSlot->u32SlotID;
  pstCtx->u32SlotGen = pstSlot->u32Gen;
  pstCtx->u32RunnerIdx = (uint32)(pstRun - g_astAcpRunners);
  pstCtx->u64RunSeq = pstRun->u64RunSeq;
  pstCtx->i64BotID = pstSlot->i64BotID;
  iRc =
      bf_chat_async_turn_open(pstSlot->i64BotID, pstSlot->i64LastAsyncOriginConvID,
                              ('\0' != pstSlot->acDeviceID[0]) ? pstSlot->acDeviceID : "dev_local",
                              bf_acp__async_on_turn_opened, pstCtx);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstCtx);
    pstRun->bPrecreateInFlight = DM_FALSE;
    pstSlot->bAsyncStreamActive = DM_FALSE;
    bf_acp__runner_clear(pstRun);
    return DM_FALSE;
  }
  bf_acp__async_ensure_timer(pstSlot);
  return DM_TRUE;
}

void bf_acp__async_seal_active(dm_io bf_acp_slot_st *pstSlot, dm_in bool_t bDisarmSlot,
                               dm_in const char *pcReason)
{
  bf_acp_turn_runner_st *pstRun = NULL;

  if (NULL == pstSlot)
  {
    return;
  }
  pstRun = bf_acp__runner_find_by_slot(pstSlot->u32SlotID);
  if ((NULL != pstRun) && (DM_TRUE == pstRun->bIsImplicitAsync))
  {
    if (DM_TRUE == pstRun->bPrecreateInFlight)
    {
      pstRun->bSealPendingAfterOpen = DM_TRUE;
      pstRun->bDisarmAfterOpenSeal = bDisarmSlot;
      bf_acp__copy_str(pstRun->acPendingSealReason, sizeof(pstRun->acPendingSealReason),
                       (NULL != pcReason) ? pcReason : "seal");
      return;
    }
    BF_DFX_DEBUG((&(bf_dfx_ctx_st){.pcOp = "ASYNC_IMPLICIT_SEAL", .i64TurnID = pstRun->i64TurnID}),
                 "msg=%lld reason=%s", (long long)pstRun->i64StreamingMsgID,
                 (NULL != pcReason) ? pcReason : "");
    bf_acp__runner_finish_ex(pstRun, DM_FALSE, DM_FALSE, NULL, "{}");
  }
  pstSlot->bAsyncStreamActive = DM_FALSE;
  pstSlot->i64AsyncTurnID = 0;
  pstSlot->i64AsyncMsgID = 0;
  if (DM_TRUE == bDisarmSlot)
  {
    bf_acp__async_reset_slot(pstSlot);
    bf_acp__finish_turn_if_draining(pstSlot);
  }
}

bool_t bf_acp__async_tick_slot(dm_io bf_acp_slot_st *pstSlot, dm_in uint64 u64NowMonoMs)
{
  if ((NULL == pstSlot) || (DM_TRUE != pstSlot->bUsed))
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == pstSlot->bAsyncFenced) || (DM_TRUE == bf_acp__async_bot_vendor_changed(pstSlot)))
  {
    bool_t bWasActive = pstSlot->bAsyncStreamActive;
    bf_acp__async_seal_active(pstSlot, DM_TRUE, "vendor_switch");
    pstSlot->bAsyncFenced = DM_TRUE;
    return bWasActive;
  }
  if (DM_TRUE == bf_acp__async_bot_has_other_active(pstSlot->i64BotID, pstSlot->u32SlotID))
  {
    return DM_FALSE;
  }
  /* 检查在途隐式异步轮 12s 静默封口（以 pstRun 真实工具块状态为唯一真源） */
  if (DM_TRUE == pstSlot->bAsyncStreamActive)
  {
    bf_acp_turn_runner_st *pstRun = bf_acp__runner_find_by_slot(pstSlot->u32SlotID);
    uint64 u64Last = pstSlot->u64AsyncLastEventMonoMs;
    if ((NULL != pstRun) && (pstRun->u64LastProgressMonoMs > u64Last))
    {
      u64Last = pstRun->u64LastProgressMonoMs;
    }
    if ((NULL != pstRun) && (DM_FALSE == bf_acp__has_running_tool_or_wait(pstRun)) &&
        (u64Last > 0u) && (u64NowMonoMs >= u64Last) &&
        ((u64NowMonoMs - u64Last) >= BF_ACP_ASYNC_QUIET_SEAL_MS))
    {
      bf_acp__async_seal_active(pstSlot, DM_FALSE, "quiet_12s");
      return DM_TRUE;
    }
    return DM_FALSE;
  }
  /* 武装态连续 30m 静默自动解武装，释放 F-6 空闲回收资格 */
  if ((DM_TRUE == pstSlot->bAsyncSubagentArmed) && (pstSlot->u64AsyncArmedMonoMs > 0u) &&
      (u64NowMonoMs >= pstSlot->u64AsyncArmedMonoMs) &&
      ((u64NowMonoMs - pstSlot->u64AsyncArmedMonoMs) >= BF_ACP_ASYNC_ARMED_MAX_IDLE_MS))
  {
    BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "ASYNC_AUTO_DISARM",
                                  .i64BotID = pstSlot->i64BotID,
                                  .u32SlotID = pstSlot->u32SlotID}),
                "idle_min=30");
    bf_acp__async_reset_slot(pstSlot);
  }
  return DM_FALSE;
}
