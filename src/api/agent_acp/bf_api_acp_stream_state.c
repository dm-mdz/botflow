/**
 ******************************************************************************
 * @file    bf_api_acp_stream_state.c
 * @brief   BF-476 按需 15s presence 保活定时器、BF-497 运行期穿插块 blocks[] 缓存
 *          与 bf_acp_active_stream_snapshot 快照序列化（A1 独占实现文件）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.stream"

#include "bf_api_acp_priv.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"

#include <stdio.h>
#include <string.h>

#define BF_ACP_RSTREAM_FLUSH_MS 80u
#define BF_ACP_RSTREAM_FLUSH_BYTES 1024u

static uint64 s_u64AcpStreamSeq = 0u;

static const char *bf_acp__tool_delta_kind(dm_in const char *pcStatus, dm_in const char *pcDetail)
{
  if ((NULL != pcStatus) &&
      ((0 == strcmp(pcStatus, "done")) || (0 == strcmp(pcStatus, "completed")) ||
       (0 == strcmp(pcStatus, "error")) || (0 == strcmp(pcStatus, "failed"))))
    return "tool_end";
  if ((NULL != pcDetail) && ('\0' != pcDetail[0]) && (NULL != pcStatus) &&
      ((0 == strcmp(pcStatus, "running")) || (0 == strcmp(pcStatus, "in_progress"))))
    return "tool_update";
  return "tool_start";
}

/* ========================================================================== */
/* 0. 远端执行机流式合并缓冲与按需刷新定时器                                  */
/* ========================================================================== */

static void bf_acp__rstream_timer_closed(dm_io dm_handle_st *pstH)
{
  bf_acp_rstream_timer_st *pstBox = container_of(pstH, bf_acp_rstream_timer_st, stTimer);
  dm_free_tag(pstBox);
}

void bf_acp__rstream_stop_timer(dm_io bf_acp_turn_runner_st *pstRun)
{
  bf_acp_rstream_timer_st *pstBox = (NULL != pstRun) ? pstRun->pstStreamTimer : NULL;
  if (NULL == pstBox)
  {
    return;
  }
  pstRun->pstStreamTimer = NULL;
  pstBox->bCancelled = DM_TRUE;
  (void)dm_timer_stop(&pstBox->stTimer);
  if (!dm_is_closing((dm_handle_st *)&pstBox->stTimer))
  {
    dm_close((dm_handle_st *)&pstBox->stTimer, bf_acp__rstream_timer_closed);
  }
}

static int bf_acp__stream_append_runner_uids(dm_in const bf_acp_turn_runner_st *pstRun,
                                             dm_io char **ppcBuf, dm_io size_t *puLen,
                                             dm_io size_t *puCap)
{
  const bf_acp_slot_st *pstSlot = NULL;
  const char *pcTurnUid = "";
  int iRc = DM_OK;
  if (NULL == pstRun)
  {
    return DM_OK;
  }
  pstSlot = (pstRun->u32SlotID > 0u) ? bf_acp__slot_by_id(pstRun->u32SlotID) : NULL;
  pcTurnUid = ('\0' != pstRun->acTurnUID[0]) ? pstRun->acTurnUID
                                             : ((NULL != pstSlot) ? pstSlot->acTurnUID : "");
  if ('\0' != pcTurnUid[0])
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"turn_uid\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pcTurnUid);
  }
  if ((DM_OK == iRc) && ('\0' != pstRun->acBotUID[0]))
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"bot_uid\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstRun->acBotUID);
  }
  if ((DM_OK == iRc) && ('\0' != pstRun->acConvUID[0]))
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"conv_uid\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstRun->acConvUID);
  }
  if ((DM_OK == iRc) && ('\0' != pstRun->acMsgUID[0]))
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"msg_uid\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstRun->acMsgUID);
  }
  if (DM_OK == iRc)
  {
    char acClk[96];
    int64 i64Start = (pstRun->i64StartedAtMs > 0) ? pstRun->i64StartedAtMs : 0;
    int iN = snprintf(acClk, sizeof(acClk), ",\"turn_started_ms\":%lld,\"server_now_ms\":%lld",
                      (long long)i64Start, (long long)bf_now_utc_ms());
    if ((iN > 0) && ((size_t)iN < sizeof(acClk)))
    {
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, acClk);
    }
  }
  return iRc;
}

void bf_acp__rstream_flush(dm_io bf_acp_turn_runner_st *pstRun)
{
  char *pcPush = NULL;
  size_t uPLen = 0u;
  size_t uPCap = 0u;
  char acHead[192];

  if (NULL == pstRun)
  {
    return;
  }
  bf_acp__rstream_stop_timer(pstRun);
  if ((0u == pstRun->uStreamLen) || (NULL == pstRun->pcStreamBuf) || (0u == pstRun->u8StreamKind))
  {
    pstRun->u8StreamKind = 0u;
    return;
  }
  if (('\0' != pstRun->acOriginDeviceID[0]) && (NULL != g_stAcpMgr.stHooks.pfRemoteStream))
  {
    const char *pcDk = (2u == pstRun->u8StreamKind) ? "thinking" : "text";
    uint64 u64Seq = ++s_u64AcpStreamSeq;
    int64 i64NowMs = bf_now_utc_ms();
    int64 i64Elapsed = ((pstRun->i64StartedAtMs > 0) && (i64NowMs >= pstRun->i64StartedAtMs))
                           ? (i64NowMs - pstRun->i64StartedAtMs)
                           : 0;
    (void)snprintf(acHead, sizeof(acHead),
                   "{\"event\":\"turn_delta\",\"delta_kind\":\"%s\",\"step_kind\":\"%s\","
                   "\"seq\":%llu,\"turn_id\":%lld,\"bot_id\":%lld,\"conv_id\":%lld,"
                   "\"block_idx\":%u,\"block_seq\":%u,\"started_at_ms\":%lld,\"ms\":%lld,\"text\":",
                   pcDk, pcDk, (unsigned long long)u64Seq, (long long)pstRun->i64OriginTurnID,
                   (long long)pstRun->i64OriginBotID, (long long)pstRun->i64OriginConvID,
                   (unsigned)pstRun->u32LastBlockSeq, (unsigned)pstRun->u32LastBlockSeq,
                   (long long)pstRun->i64StartedAtMs, (long long)i64Elapsed);
    if ((DM_OK == bf_acp__sb_append_cstr(&pcPush, &uPLen, &uPCap, acHead)) &&
        (DM_OK == bf_acp__sb_append_json_str(&pcPush, &uPLen, &uPCap, pstRun->pcStreamBuf)) &&
        (DM_OK == bf_acp__stream_append_runner_uids(pstRun, &pcPush, &uPLen, &uPCap)) &&
        (DM_OK == bf_acp__sb_append_cstr(&pcPush, &uPLen, &uPCap, "}")))
    {
      g_stAcpMgr.stHooks.pfRemoteStream(pstRun->acOriginDeviceID, pstRun->i64OriginTurnID,
                                        pstRun->i64OriginConvID, pstRun->i64OriginBotID,
                                        "turn_delta", pcPush, uPLen, g_stAcpMgr.stHooks.pvUser);
    }
    if (NULL != pcPush)
    {
      dm_free_tag(pcPush);
    }
  }
  pstRun->uStreamLen = 0u;
  pstRun->u8StreamKind = 0u;
  pstRun->pcStreamBuf[0] = '\0';
}

static void bf_acp__rstream_on_timer(dm_io dm_timer_st *pstT)
{
  bf_acp_rstream_timer_st *pstBox = container_of(pstT, bf_acp_rstream_timer_st, stTimer);
  bool_t bCancelled = pstBox->bCancelled;
  uint32 u32Epoch = pstBox->u32MgrEpoch;
  uint32 u32Idx = pstBox->u32RunnerIdx;
  uint64 u64Seq = pstBox->u64RunSeq;
  bf_acp_turn_runner_st *pstRun = NULL;

  (void)dm_timer_stop(&pstBox->stTimer);
  if (!dm_is_closing((dm_handle_st *)&pstBox->stTimer))
  {
    dm_close((dm_handle_st *)&pstBox->stTimer, bf_acp__rstream_timer_closed);
  }
  if ((DM_TRUE == bCancelled) || (DM_TRUE != g_stAcpMgr.bInited) ||
      (u32Epoch != g_stAcpMgr.u32MgrEpoch) || (u32Idx >= BF_ACP_SLOT_MAX))
  {
    return;
  }
  pstRun = &g_astAcpRunners[u32Idx];
  if (pstRun->pstStreamTimer == pstBox)
  {
    pstRun->pstStreamTimer = NULL;
  }
  if ((DM_TRUE == pstRun->bUsed) && (DM_FALSE == pstRun->bFinished) &&
      (pstRun->u64RunSeq == u64Seq))
  {
    bf_acp__rstream_flush(pstRun);
  }
}

void bf_acp__rstream_append(dm_io bf_acp_turn_runner_st *pstRun, dm_in uint8 u8Kind,
                            dm_in const char *pcText)
{
  bf_acp_rstream_timer_st *pstBox = NULL;
  uint32 u32Idx = BF_ACP_SLOT_MAX;

  if ((NULL == pstRun) || ('\0' == pstRun->acOriginDeviceID[0]) ||
      (NULL == g_stAcpMgr.stHooks.pfRemoteStream) || (NULL == pcText) || ('\0' == pcText[0]))
  {
    return;
  }
  if ((0u != pstRun->u8StreamKind) && (pstRun->u8StreamKind != u8Kind))
  {
    bf_acp__rstream_flush(pstRun);
  }
  pstRun->u8StreamKind = u8Kind;
  (void)bf_acp__sb_append_cstr(&pstRun->pcStreamBuf, &pstRun->uStreamLen, &pstRun->uStreamCap,
                               pcText);
  if (pstRun->uStreamLen >= BF_ACP_RSTREAM_FLUSH_BYTES)
  {
    bf_acp__rstream_flush(pstRun);
    return;
  }
  if (NULL != pstRun->pstStreamTimer)
  {
    return;
  }
  if ((pstRun >= g_astAcpRunners) && (pstRun < (g_astAcpRunners + BF_ACP_SLOT_MAX)))
  {
    u32Idx = (uint32)(pstRun - g_astAcpRunners);
  }
  pstBox = (bf_acp_rstream_timer_st *)dm_calloc_tag(1u, sizeof(*pstBox), DM_MEM_TAG_UV_TIMER);
  if ((NULL == pstBox) || (u32Idx >= BF_ACP_SLOT_MAX) ||
      (0 != dm_timer_init(dm_default_loop(), &pstBox->stTimer)))
  {
    if (NULL != pstBox)
    {
      dm_free_tag(pstBox);
    }
    bf_acp__rstream_flush(pstRun);
    return;
  }
  pstBox->u32MgrEpoch = g_stAcpMgr.u32MgrEpoch;
  pstBox->u32RunnerIdx = u32Idx;
  pstBox->u64RunSeq = pstRun->u64RunSeq;
  if (0 != dm_timer_start(&pstBox->stTimer, bf_acp__rstream_on_timer, BF_ACP_RSTREAM_FLUSH_MS, 0u))
  {
    dm_close((dm_handle_st *)&pstBox->stTimer, bf_acp__rstream_timer_closed);
    bf_acp__rstream_flush(pstRun);
    return;
  }
  pstRun->pstStreamTimer = pstBox;
}

/* ========================================================================== */
/* 1. BF-476 按需 15s dm_timer_st presence 保活（空闲 0 定时器、0 泄漏）       */
/* ========================================================================== */

static uint32 bf_acp__count_active_runners(void)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;

  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    if ((DM_TRUE == pstR->bUsed) && (DM_FALSE == pstR->bFinished))
    {
      u32Cnt++;
    }
  }
  return u32Cnt;
}

void bf_acp__presence_timer_stop(void)
{
  if (DM_FALSE == g_stAcpMgr.bPresenceArmed)
  {
    return;
  }
  g_stAcpMgr.bPresenceArmed = DM_FALSE;
  (void)sched_cancel_key("acp.presence.keepalive");
}

static void bf_acp__emit_stream_heartbeat(dm_in const bf_acp_turn_runner_st *pstRun)
{
  char acBuf[512];
  char *pcDyn = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  const char *pcPhase = NULL;
  int iN = 0;

  if ((NULL == pstRun) || (pstRun->i64ConvID <= 0) || (pstRun->i64TurnID <= 0) ||
      ((DM_TRUE == pstRun->bIsImplicitAsync) && (DM_TRUE == pstRun->bPrecreateInFlight)))
  {
    return;
  }
  pcPhase = ('\0' != pstRun->acCurPhase[0]) ? pstRun->acCurPhase : "connecting";
  {
    uint64 u64SnapSeq = ++s_u64AcpStreamSeq;
    int64 i64NowMs = bf_now_utc_ms();
    int64 i64Elapsed = ((pstRun->i64StartedAtMs > 0) && (i64NowMs >= pstRun->i64StartedAtMs))
                           ? (i64NowMs - pstRun->i64StartedAtMs)
                           : 0;
    const char *pcSilent = (0 == strcmp(pcPhase, "working_silent")) ? "true" : "false";
    iN = snprintf(acBuf, sizeof(acBuf),
                  "{\"event\":\"turn_snapshot\",\"reason\":\"heartbeat\",\"snapshot_seq\":%llu,"
                  "\"conv_id\":%lld,\"bot_id\":%lld,\"turn_id\":%lld,\"msg_id\":%lld,"
                  "\"conv_seq\":%lld,\"phase\":\"%s\",\"working_silent\":%s,"
                  "\"started_at_ms\":%lld,\"elapsed_ms\":%lld",
                  (unsigned long long)u64SnapSeq, (long long)pstRun->i64ConvID,
                  (long long)pstRun->i64BotID, (long long)pstRun->i64TurnID,
                  (long long)pstRun->i64StreamingMsgID, (long long)pstRun->i64StreamingConvSeq,
                  pcPhase, pcSilent, (long long)pstRun->i64StartedAtMs, (long long)i64Elapsed);
    if ((iN > 0) && ((size_t)iN < sizeof(acBuf)) &&
        (DM_OK == bf_acp__sb_append_cstr(&pcDyn, &uLen, &uCap, acBuf)) &&
        (DM_OK == bf_acp__stream_append_runner_uids(pstRun, &pcDyn, &uLen, &uCap)) &&
        (DM_OK == bf_acp__sb_append_cstr(&pcDyn, &uLen, &uCap, "}")))
    {
      (void)push_emit((uint16)BF_TOPIC_TURN_STREAM, "turn_snapshot", pcDyn, (uint32)uLen);
    }
    if (NULL != pcDyn)
    {
      dm_free_tag(pcDyn);
      pcDyn = NULL;
      uLen = 0u;
      uCap = 0u;
    }
    if (('\0' != pstRun->acOriginDeviceID[0]) && (NULL != g_stAcpMgr.stHooks.pfRemoteStream) &&
        (pstRun->i64OriginConvID > 0))
    {
      iN = snprintf(acBuf, sizeof(acBuf),
                    "{\"event\":\"turn_snapshot\",\"reason\":\"heartbeat\",\"snapshot_seq\":%llu,"
                    "\"conv_id\":%lld,\"bot_id\":%lld,\"turn_id\":%lld,"
                    "\"phase\":\"%s\",\"working_silent\":%s,\"started_at_ms\":%lld,"
                    "\"elapsed_ms\":%lld",
                    (unsigned long long)u64SnapSeq, (long long)pstRun->i64OriginConvID,
                    (long long)pstRun->i64OriginBotID, (long long)pstRun->i64OriginTurnID, pcPhase,
                    pcSilent, (long long)pstRun->i64StartedAtMs, (long long)i64Elapsed);
      if ((iN > 0) && ((size_t)iN < sizeof(acBuf)) &&
          (DM_OK == bf_acp__sb_append_cstr(&pcDyn, &uLen, &uCap, acBuf)) &&
          (DM_OK == bf_acp__stream_append_runner_uids(pstRun, &pcDyn, &uLen, &uCap)) &&
          (DM_OK == bf_acp__sb_append_cstr(&pcDyn, &uLen, &uCap, "}")))
      {
        g_stAcpMgr.stHooks.pfRemoteStream(pstRun->acOriginDeviceID, pstRun->i64OriginTurnID,
                                          pstRun->i64OriginConvID, pstRun->i64OriginBotID,
                                          "turn_snapshot", pcDyn, uLen, g_stAcpMgr.stHooks.pvUser);
      }
      if (NULL != pcDyn)
      {
        dm_free_tag(pcDyn);
      }
    }
  }
}

void bf_acp__presence_keepalive_tick(void)
{
  uint32 u32I = 0u;
  uint32 u32Active = 0u;

  if (DM_TRUE != g_stAcpMgr.bInited)
  {
    bf_acp__presence_timer_stop();
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_turn_runner_st *pstRun = &g_astAcpRunners[u32I];
    bool_t bIsCompactPrompt = DM_FALSE;
    if ((DM_TRUE != pstRun->bUsed) || (DM_TRUE == pstRun->bFinished))
    {
      continue;
    }
    if ((NULL != pstRun->pcPrompt) && (0 == strncmp(pstRun->pcPrompt, "/compact", 8u)) &&
        (('\0' == pstRun->pcPrompt[8]) || (' ' == pstRun->pcPrompt[8])))
    {
      bIsCompactPrompt = DM_TRUE;
    }
    if (DM_TRUE == bIsCompactPrompt)
    {
      const bf_acp_slot_st *pstSlot =
          (pstRun->u32SlotID > 0u) ? bf_acp__slot_by_id(pstRun->u32SlotID) : NULL;
      int64 i64AgeMs = bf_now_utc_ms() - pstRun->i64StartedAtMs;
      if (((NULL != pstSlot) && (DM_TRUE == pstSlot->bCompactionDoneInTurn)) ||
          ((0u == pstRun->uReplyLen) && (i64AgeMs >= 45000LL)))
      {
        bf_acp__runner_finish_silent_compact(pstRun);
        continue;
      }
    }
    u32Active++;
    if ((pstRun->i64BotID <= 0) || (pstRun->i64TurnID <= 0))
    {
      continue;
    }
    {
      uint8 u8Live = bf_acp__runner_tick_liveness(pstRun, (uint64)bf_now_mono_ms());
      if (0u == u8Live)
      {
        if (u32Active > 0u)
        {
          u32Active--;
        }
        continue;
      }
      if (2u == u8Live)
      {
        continue;
      }
    }
    (void)push_presence_heartbeat(pstRun->i64BotID, pstRun->i64TurnID);
    bf_acp__emit_stream_heartbeat(pstRun);
  }
  if (u32Active > 0u)
  {
    bf_acp__watchdog_tick_shared_procs((uint64)bf_now_mono_ms());
  }
  if (0u == u32Active)
  {
    bf_acp__presence_timer_stop();
  }
}

static void bf_acp__on_presence_timer_fire(dm_in const bf_sched_fire_ctx_st *pstCtx,
                                           dm_io void *pvUser)
{
  (void)pvUser;
  if ((DM_TRUE != g_stAcpMgr.bInited) || (DM_FALSE == g_stAcpMgr.bPresenceArmed) ||
      (NULL == pstCtx) || (pstCtx->u64Tag != (uint64)g_stAcpMgr.u32MgrEpoch))
  {
    bf_acp__presence_timer_stop();
    return;
  }
  bf_acp__presence_keepalive_tick();
}

void bf_acp__presence_timer_sync(void)
{
  uint32 u32Tick = 0u;
  bf_sched_job_req_st stReq;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (0u == bf_acp__count_active_runners()))
  {
    bf_acp__presence_timer_stop();
    return;
  }
  if (DM_TRUE == g_stAcpMgr.bPresenceArmed)
  {
    return;
  }
  u32Tick = (g_stAcpMgr.stCfg.u32WatchdogTickMs > 0u) ? g_stAcpMgr.stCfg.u32WatchdogTickMs
                                                      : BF_ACP_PRESENCE_KEEPALIVE_MS;
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = "acp.presence.keepalive";
  stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stReq.u32DelayMs = u32Tick;
  stReq.u32RepeatMs = u32Tick;
  stReq.u64Tag = (uint64)g_stAcpMgr.u32MgrEpoch;
  stReq.pfCb = bf_acp__on_presence_timer_fire;
  if (DM_OK == sched_schedule(&stReq, NULL))
  {
    g_stAcpMgr.bPresenceArmed = DM_TRUE;
  }
}

/* ========================================================================== */
/* 2. BF-497 运行期穿插块 blocks[] 管理（UTF-8 安全截断 + 128 块 / 512KiB 护栏） */
/* ========================================================================== */

static size_t bf_acp__utf8_safe_len(dm_in const char *pcStr, dm_in size_t uMaxBytes)
{
  size_t uLen = 0u;
  size_t uEnd = 0u;

  if ((NULL == pcStr) || (0u == uMaxBytes))
  {
    return 0u;
  }
  uLen = strlen(pcStr);
  if (uLen <= uMaxBytes)
  {
    return uLen;
  }
  uEnd = uMaxBytes;
  while ((uEnd > 0u) && (0x80u == ((uint8)pcStr[uEnd] & 0xC0u)))
  {
    uEnd--;
  }
  return uEnd;
}

static void bf_acp__copy_utf8_safe(dm_out char *pcDst, dm_in size_t uCap, dm_in const char *pcSrc)
{
  size_t uCopy = 0u;

  if ((NULL == pcDst) || (0u == uCap))
  {
    return;
  }
  pcDst[0] = '\0';
  if ((NULL == pcSrc) || ('\0' == pcSrc[0]))
  {
    return;
  }
  uCopy = bf_acp__utf8_safe_len(pcSrc, uCap - 1u);
  if (uCopy > 0u)
  {
    memcpy(pcDst, pcSrc, uCopy);
    pcDst[uCopy] = '\0';
  }
}

static bf_acp_turn_runner_st *bf_acp__stream_find_runner(dm_in const bf_acp_slot_st *pstSlot)
{
  uint32 u32I = 0u;

  if ((NULL == pstSlot) || (0u == pstSlot->u32SlotID))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    if ((DM_TRUE == pstR->bUsed) && (DM_FALSE == pstR->bFinished) &&
        (pstR->u32SlotID == pstSlot->u32SlotID))
    {
      return pstR;
    }
  }
  return NULL;
}

void bf_acp__stream_state_reset_blocks(dm_io bf_acp_turn_runner_st *pstRun)
{
  uint32 u32I = 0u;

  if (NULL == pstRun)
  {
    return;
  }
  if (NULL != pstRun->pastBlocks)
  {
    for (u32I = 0u; u32I < pstRun->u32BlockCount; u32I++)
    {
      if (NULL != pstRun->pastBlocks[u32I].pcText)
      {
        dm_free_tag(pstRun->pastBlocks[u32I].pcText);
      }
    }
    dm_free_tag(pstRun->pastBlocks);
    pstRun->pastBlocks = NULL;
  }
  pstRun->u32BlockCount = 0u;
  pstRun->u32BlockCap = 0u;
  pstRun->u32LastBlockSeq = 0u;
}

void bf_acp__stream_state_on_runner_start(dm_io bf_acp_turn_runner_st *pstRun)
{
  if (NULL != pstRun)
  {
    bf_acp__copy_str(pstRun->acCurPhase, sizeof(pstRun->acCurPhase), "connecting");
  }
  bf_acp__presence_timer_sync();
}

void bf_acp__stream_state_on_runner_clear(dm_io bf_acp_turn_runner_st *pstRun)
{
  if (NULL != pstRun)
  {
    bf_acp__stream_state_reset_blocks(pstRun);
    pstRun->acCurPhase[0] = '\0';
    pstRun->bFinished = DM_TRUE;
    pstRun->bUsed = DM_FALSE;
  }
  bf_acp__presence_timer_sync();
}

void bf_acp__stream_state_set_phase(dm_io bf_acp_turn_runner_st *pstRun, dm_in const char *pcPhase)
{
  if ((NULL == pstRun) || (NULL == pcPhase) || ('\0' == pcPhase[0]))
  {
    return;
  }
  bf_acp__copy_str(pstRun->acCurPhase, sizeof(pstRun->acCurPhase), pcPhase);
}

static size_t bf_acp__stream_total_bytes(dm_in const bf_acp_turn_runner_st *pstRun)
{
  uint32 u32I = 0u;
  size_t uTot = 0u;

  for (u32I = 0u; u32I < pstRun->u32BlockCount; u32I++)
  {
    uTot += pstRun->pastBlocks[u32I].uTextLen + 128u;
  }
  return uTot;
}

static void bf_acp__stream_finish_thinking_tail(dm_io bf_acp_turn_runner_st *pstRun)
{
  bf_acp_stream_block_st *pstTail = NULL;
  int64 i64Now = 0;

  if ((NULL == pstRun) || (0u == pstRun->u32BlockCount))
  {
    return;
  }
  pstTail = &pstRun->pastBlocks[pstRun->u32BlockCount - 1u];
  if ((BF_ACP_SBLK_THINKING != pstTail->eKind) || (pstTail->i64StartMonoMs <= 0))
  {
    return;
  }
  i64Now = (int64)(uint64)bf_now_mono_ms();
  if (i64Now > pstTail->i64StartMonoMs)
  {
    pstTail->i64DurationMs = i64Now - pstTail->i64StartMonoMs;
  }
  else if (pstTail->i64DurationMs <= 0)
  {
    pstTail->i64DurationMs = 1;
  }
}

static bf_acp_stream_block_st *bf_acp__stream_alloc_block(dm_io bf_acp_turn_runner_st *pstRun,
                                                          dm_in bf_acp_sblk_kind_et eKind)
{
  bf_acp_stream_block_st *pstBlk = NULL;

  if ((NULL == pstRun) || (pstRun->u32BlockCount >= BF_ACP_STREAM_BLOCKS_MAX))
  {
    return NULL;
  }
  if (pstRun->u32BlockCount >= pstRun->u32BlockCap)
  {
    uint32 u32NewCap = (0u == pstRun->u32BlockCap) ? 8u : (pstRun->u32BlockCap * 2u);
    bf_acp_stream_block_st *pstNew = NULL;
    if (u32NewCap > BF_ACP_STREAM_BLOCKS_MAX)
    {
      u32NewCap = BF_ACP_STREAM_BLOCKS_MAX;
    }
    if (NULL == pstRun->pastBlocks)
    {
      pstNew = (bf_acp_stream_block_st *)dm_malloc_tag((size_t)u32NewCap * sizeof(*pstNew),
                                                       DM_MEM_TAG_SCENARIO);
    }
    else
    {
      pstNew = (bf_acp_stream_block_st *)dm_realloc_tag(pstRun->pastBlocks,
                                                        (size_t)u32NewCap * sizeof(*pstNew));
    }
    if (NULL == pstNew)
    {
      return NULL;
    }
    pstRun->pastBlocks = pstNew;
    pstRun->u32BlockCap = u32NewCap;
  }
  pstBlk = &pstRun->pastBlocks[pstRun->u32BlockCount];
  memset(pstBlk, 0, sizeof(*pstBlk));
  pstBlk->u32Seq = pstRun->u32BlockCount;
  pstBlk->eKind = eKind;
  pstBlk->i64StartMonoMs = (int64)(uint64)bf_now_mono_ms();
  pstRun->u32BlockCount++;
  return pstBlk;
}

static void bf_acp__stream_append_text_block(dm_io bf_acp_turn_runner_st *pstRun,
                                             dm_in bf_acp_sblk_kind_et eKind,
                                             dm_in const char *pcText)
{
  bf_acp_stream_block_st *pstBlk = NULL;
  size_t uUsed = 0u;
  size_t uAddLen = 0u;

  if ((NULL == pstRun) || (NULL == pcText) || ('\0' == pcText[0]))
  {
    return;
  }
  if (BF_ACP_SBLK_TEXT == eKind)
  {
    bf_acp__stream_finish_thinking_tail(pstRun);
  }
  if ((pstRun->u32BlockCount > 0u) &&
      (pstRun->pastBlocks[pstRun->u32BlockCount - 1u].eKind == eKind))
  {
    pstBlk = &pstRun->pastBlocks[pstRun->u32BlockCount - 1u];
  }
  else
  {
    pstBlk = bf_acp__stream_alloc_block(pstRun, eKind);
  }
  if (NULL == pstBlk)
  {
    return;
  }
  uUsed = bf_acp__stream_total_bytes(pstRun);
  if (uUsed < BF_ACP_STREAM_BLOCKS_JSON_MAX)
  {
    size_t uAvail = BF_ACP_STREAM_BLOCKS_JSON_MAX - uUsed;
    uAddLen = bf_acp__utf8_safe_len(pcText, uAvail);
    if (uAddLen > 0u)
    {
      (void)bf_acp__sb_append(&pstBlk->pcText, &pstBlk->uTextLen, &pstBlk->uTextCap, pcText,
                              uAddLen);
    }
  }
  if (BF_ACP_SBLK_THINKING == eKind)
  {
    int64 i64Now = (int64)(uint64)bf_now_mono_ms();
    pstBlk->i64DurationMs =
        (i64Now > pstBlk->i64StartMonoMs) ? (i64Now - pstBlk->i64StartMonoMs) : 1;
  }
  pstRun->u32LastBlockSeq = pstBlk->u32Seq;
}

static void bf_acp__stream_upsert_tool_block(dm_io bf_acp_turn_runner_st *pstRun,
                                             dm_in const bf_acp_update_ev_st *pstEv)
{
  bf_acp_stream_block_st *pstBlk = NULL;
  uint32 u32I = 0u;
  const char *pcStatus = NULL;

  if ((NULL == pstRun) || (NULL == pstEv))
  {
    return;
  }
  bf_acp__stream_finish_thinking_tail(pstRun);
  if ('\0' != pstEv->acToolID[0])
  {
    for (u32I = pstRun->u32BlockCount; u32I > 0u; u32I--)
    {
      bf_acp_stream_block_st *pstCand = &pstRun->pastBlocks[u32I - 1u];
      if ((BF_ACP_SBLK_TOOL == pstCand->eKind) && (0 == strcmp(pstCand->acToolID, pstEv->acToolID)))
      {
        pstBlk = pstCand;
        break;
      }
    }
  }
  if (NULL == pstBlk)
  {
    pstBlk = bf_acp__stream_alloc_block(pstRun, BF_ACP_SBLK_TOOL);
  }
  if (NULL == pstBlk)
  {
    return;
  }
  if ('\0' != pstEv->acToolID[0])
  {
    bf_acp__copy_str(pstBlk->acToolID, sizeof(pstBlk->acToolID), pstEv->acToolID);
  }
  if (('\0' != pstEv->acToolName[0]) &&
      (('\0' == pstBlk->acToolName[0]) || (0 != strcmp(pstEv->acToolName, "tool"))))
  {
    bf_acp__copy_str(pstBlk->acToolName, sizeof(pstBlk->acToolName), pstEv->acToolName);
  }
  pcStatus = ('\0' != pstEv->acToolStatus[0]) ? pstEv->acToolStatus : "running";
  bf_acp__copy_str(pstBlk->acToolStatus, sizeof(pstBlk->acToolStatus), pcStatus);
  if ('\0' != pstEv->acToolDetail[0])
  {
    bf_acp__copy_utf8_safe(pstBlk->acToolDetail, sizeof(pstBlk->acToolDetail), pstEv->acToolDetail);
  }
  if ((pstBlk->i64StartMonoMs > 0) &&
      ((0 == strcmp(pcStatus, "done")) || (0 == strcmp(pcStatus, "error"))))
  {
    int64 i64Now = (int64)(uint64)bf_now_mono_ms();
    pstBlk->i64DurationMs =
        (i64Now > pstBlk->i64StartMonoMs) ? (i64Now - pstBlk->i64StartMonoMs) : 1;
  }
  pstRun->u32LastBlockSeq = pstBlk->u32Seq;
}

void bf_acp__stream_state_ingest_ev(dm_in const bf_acp_slot_st *pstSlot,
                                    dm_in const bf_acp_update_ev_st *pstEv)
{
  bf_acp_turn_runner_st *pstRun = NULL;

  if ((NULL == pstSlot) || (NULL == pstEv) || (DM_TRUE == pstSlot->bSessionLoading))
  {
    return;
  }
  pstRun = bf_acp__stream_find_runner(pstSlot);
  if ((NULL == pstRun) || (DM_TRUE != pstRun->bPromptSent))
  {
    return;
  }
  if (BF_ACP_U_THOUGHT_CHUNK == pstEv->eKind)
  {
    bf_acp__stream_append_text_block(pstRun, BF_ACP_SBLK_THINKING, pstEv->acText);
    bf_acp__stream_state_set_phase(pstRun, "thinking");
  }
  else if (BF_ACP_U_TOOL_CALL == pstEv->eKind)
  {
    bf_acp__stream_upsert_tool_block(pstRun, pstEv);
  }
  else if (BF_ACP_U_TEXT_CHUNK == pstEv->eKind)
  {
    bf_acp__stream_append_text_block(pstRun, BF_ACP_SBLK_TEXT, pstEv->acText);
    bf_acp__stream_state_set_phase(pstRun, "streaming");
  }
}

uint32 bf_acp__stream_state_last_seq(dm_in const bf_acp_slot_st *pstSlot)
{
  bf_acp_turn_runner_st *pstRun = bf_acp__stream_find_runner(pstSlot);
  return (NULL != pstRun) ? pstRun->u32LastBlockSeq : 0u;
}

static int bf_acp__append_tool_delta_json(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                          dm_in int64 i64TurnID, dm_in int64 i64MsgID,
                                          dm_in int64 i64ConvSeq, dm_in uint32 u32BlkSeq,
                                          dm_in const bf_acp_update_ev_st *pstEv,
                                          dm_in const bf_acp_turn_runner_st *pstRunOpt,
                                          dm_io char **ppcBuf, dm_io size_t *puLen,
                                          dm_io size_t *puCap)
{
  bf_chat_step_class_st stCls;
  char acHead[384];
  const char *pcDk = bf_acp__tool_delta_kind(pstEv->acToolStatus, pstEv->acToolDetail);
  const char *pcStep = bf_chat_classify_step_kind("tool", pstEv->acToolName, &stCls);
  uint64 u64Seq = ++s_u64AcpStreamSeq;
  int64 i64NowMs = bf_now_utc_ms();
  int64 i64Ms = ((NULL != pstRunOpt) && (pstRunOpt->i64StartedAtMs > 0) &&
                 (i64NowMs >= pstRunOpt->i64StartedAtMs))
                    ? (i64NowMs - pstRunOpt->i64StartedAtMs)
                    : 0;
  int iRc = DM_OK;

  (void)snprintf(
      acHead, sizeof(acHead),
      "{\"event\":\"turn_delta\",\"delta_kind\":\"%s\",\"seq\":%llu,\"conv_id\":%lld,"
      "\"bot_id\":%lld,\"turn_id\":%lld,\"msg_id\":%lld,\"conv_seq\":%lld,\"block_idx\":%u,"
      "\"block_seq\":%u,\"step_kind\":\"%s\",\"ms\":%lld,\"tool_id\":",
      pcDk, (unsigned long long)u64Seq, (long long)i64ConvID, (long long)i64BotID,
      (long long)i64TurnID, (long long)i64MsgID, (long long)i64ConvSeq, (unsigned)u32BlkSeq,
      (unsigned)u32BlkSeq, pcStep, (long long)i64Ms);
  iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, acHead);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstEv->acToolID);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"tool_name\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstEv->acToolName);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"status\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstEv->acToolStatus);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"summary\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstEv->acToolDetail);
  if ((DM_OK == iRc) && ('\0' != stCls.acMcpServer[0]))
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"mcp_server\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, stCls.acMcpServer);
  }
  if ((DM_OK == iRc) && ('\0' != stCls.acImagePath[0]))
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"image_path\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, stCls.acImagePath);
  }
  if (DM_OK == iRc)
    iRc = bf_acp__stream_append_runner_uids(pstRunOpt, ppcBuf, puLen, puCap);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "}");
  return iRc;
}

void bf_acp__stream_state_emit_tool_push(dm_in const bf_acp_slot_st *pstSlot,
                                         dm_in const bf_acp_update_ev_st *pstEv)
{
  char *pcPush = NULL;
  size_t uPLen = 0u;
  size_t uPCap = 0u;

  if (NULL == pstEv)
    return;
  if (DM_OK == bf_acp__append_tool_delta_json(
                   pstEv->i64ConvID, pstEv->i64BotID, pstEv->i64TurnID, pstEv->i64MsgID,
                   pstEv->i64ConvSeq, bf_acp__stream_state_last_seq(pstSlot), pstEv,
                   bf_acp__stream_find_runner(pstSlot), &pcPush, &uPLen, &uPCap))
  {
    (void)push_emit((uint16)BF_TOPIC_TURN_STREAM, "turn_delta", pcPush, (uint32)uPLen);
  }
  if (NULL != pcPush)
    dm_free_tag(pcPush);
}

void bf_acp__stream_state_emit_remote_tool(dm_io bf_acp_turn_runner_st *pstRun,
                                           dm_in const bf_acp_update_ev_st *pstEv)
{
  char *pcPush = NULL;
  size_t uPLen = 0u;
  size_t uPCap = 0u;

  if ((NULL == pstRun) || (NULL == pstEv) || ('\0' == pstRun->acOriginDeviceID[0]) ||
      (NULL == g_stAcpMgr.stHooks.pfRemoteStream))
    return;
  bf_acp__rstream_flush(pstRun);
  if (DM_OK == bf_acp__append_tool_delta_json(
                   pstRun->i64OriginConvID, pstRun->i64OriginBotID, pstRun->i64OriginTurnID, 0, 0,
                   pstRun->u32LastBlockSeq, pstEv, pstRun, &pcPush, &uPLen, &uPCap))
  {
    g_stAcpMgr.stHooks.pfRemoteStream(pstRun->acOriginDeviceID, pstRun->i64OriginTurnID,
                                      pstRun->i64OriginConvID, pstRun->i64OriginBotID, "turn_delta",
                                      pcPush, uPLen, g_stAcpMgr.stHooks.pvUser);
  }
  if (NULL != pcPush)
    dm_free_tag(pcPush);
}

int bf_acp__stream_state_submit_finish(dm_in const bf_acp_turn_finish_req_st *pstReq,
                                       dm_in bf_chat_id_cb pfDone, dm_io void *pvDoneUser)
{
  if (NULL == pstReq)
  {
    return DM_INVALID;
  }
  if (NULL != g_stAcpMgr.stHooks.pfTurnFinish)
  {
    return g_stAcpMgr.stHooks.pfTurnFinish(pstReq, pfDone, pvDoneUser, g_stAcpMgr.stHooks.pvUser);
  }
  return bf_chat_turn_finish_ex(pstReq->i64TurnID, pstReq->i64ConvID, pstReq->i64BotID,
                                pstReq->pcReplyText, pstReq->pcThinkingText, pstReq->i64ThinkingMs,
                                pstReq->pcUsageJson, pstReq->pcStatus, pfDone, pvDoneUser);
}

/* ========================================================================== */
/* 3. BF-497 blocks[] 序列化与 bf_acp_active_stream_snapshot 真实现           */
/* ========================================================================== */

static int bf_acp__stream_append_one_block(dm_in const bf_acp_stream_block_st *pstBlk,
                                           dm_io char **ppcBuf, dm_io size_t *puLen,
                                           dm_io size_t *puCap)
{
  char acHead[192];
  int iRc = DM_OK;

  if (BF_ACP_SBLK_THINKING == pstBlk->eKind)
  {
    (void)snprintf(acHead, sizeof(acHead),
                   "{\"block_idx\":%u,\"seq\":%u,\"kind\":\"thinking\",\"step_kind\":\"thinking\","
                   "\"ms\":%lld,\"text\":",
                   (unsigned)pstBlk->u32Seq, (unsigned)pstBlk->u32Seq,
                   (long long)((pstBlk->i64DurationMs >= 0) ? pstBlk->i64DurationMs : 0));
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, acHead);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap,
                                       (NULL != pstBlk->pcText) ? pstBlk->pcText : "");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "}");
    return iRc;
  }
  if (BF_ACP_SBLK_TOOL == pstBlk->eKind)
  {
    bf_chat_step_class_st stCls;
    const char *pcStep = bf_chat_classify_step_kind("tool", pstBlk->acToolName, &stCls);
    (void)snprintf(acHead, sizeof(acHead),
                   "{\"block_idx\":%u,\"seq\":%u,\"kind\":\"tool\",\"step_kind\":\"%s\","
                   "\"ms\":%lld,\"tool_id\":",
                   (unsigned)pstBlk->u32Seq, (unsigned)pstBlk->u32Seq, pcStep,
                   (long long)((pstBlk->i64DurationMs >= 0) ? pstBlk->i64DurationMs : 0));
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, acHead);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstBlk->acToolID);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"tool_name\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstBlk->acToolName);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"name\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstBlk->acToolName);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"status\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstBlk->acToolStatus);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"detail\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstBlk->acToolDetail);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"summary\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstBlk->acToolDetail);
    if ((DM_OK == iRc) && ('\0' != stCls.acMcpServer[0]))
    {
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"mcp_server\":");
      if (DM_OK == iRc)
        iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, stCls.acMcpServer);
    }
    if ((DM_OK == iRc) && ('\0' != stCls.acImagePath[0]))
    {
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"image_path\":");
      if (DM_OK == iRc)
        iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, stCls.acImagePath);
    }
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "}");
    return iRc;
  }
  (void)snprintf(acHead, sizeof(acHead),
                 "{\"block_idx\":%u,\"seq\":%u,\"kind\":\"text\",\"step_kind\":\"text\","
                 "\"ms\":0,\"text\":",
                 (unsigned)pstBlk->u32Seq, (unsigned)pstBlk->u32Seq);
  iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, acHead);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap,
                                     (NULL != pstBlk->pcText) ? pstBlk->pcText : "");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "}");
  return iRc;
}

static int bf_acp__stream_append_blocks_array(dm_in const bf_acp_turn_runner_st *pstRun,
                                              dm_io char **ppcBuf, dm_io size_t *puLen,
                                              dm_io size_t *puCap)
{
  uint32 u32I = 0u;
  int iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "[");

  for (u32I = 0u; (DM_OK == iRc) && (NULL != pstRun) && (u32I < pstRun->u32BlockCount); u32I++)
  {
    if (u32I > 0u)
    {
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__stream_append_one_block(&pstRun->pastBlocks[u32I], ppcBuf, puLen, puCap);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "]");
  }
  return iRc;
}

int bf_acp__stream_state_format_blocks_json(dm_in const bf_acp_turn_runner_st *pstRun,
                                            dm_out char **ppcJsonOut, dm_out size_t *puLenOut)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  int iRc = DM_OK;

  if ((NULL == ppcJsonOut) || (NULL == puLenOut))
  {
    return DM_INVALID;
  }
  *ppcJsonOut = NULL;
  *puLenOut = 0u;
  iRc = bf_acp__stream_append_blocks_array(pstRun, &pcBuf, &uLen, &uCap);
  if (DM_OK != iRc)
  {
    if (NULL != pcBuf)
    {
      dm_free_tag(pcBuf);
    }
    return iRc;
  }
  *ppcJsonOut = pcBuf;
  *puLenOut = uLen;
  return DM_OK;
}

static int bf_acp__append_snapshot_telemetry(dm_in const bf_acp_turn_runner_st *pstRun,
                                             dm_in const bf_acp_slot_st *pstSlot,
                                             dm_in int64 i64Elapsed, dm_io char **ppcBuf,
                                             dm_io size_t *puLen, dm_io size_t *puCap)
{
  int64 i64Ttft = ((NULL != pstSlot) && (pstSlot->i64LastTtftMs > 0)) ? pstSlot->i64LastTtftMs : 0;
  double dTps =
      ((NULL != pstSlot) && (pstSlot->dLastOutputTps > 0.0)) ? pstSlot->dLastOutputTps : 0.0;
  double dHit =
      ((NULL != pstSlot) && (pstSlot->dLastCacheHitRate > 0.0)) ? pstSlot->dLastCacheHitRate : 0.0;
  double dCost = ((NULL != pstSlot) && (pstSlot->dLastCostUsd > 0.0)) ? pstSlot->dLastCostUsd : 0.0;
  uint64 u64In = (NULL != pstSlot) ? pstSlot->u64LastRawIn : 0u;
  uint64 u64Out = (NULL != pstSlot) ? pstSlot->u64LastRawOut : 0u;
  uint64 u64Cache = (NULL != pstSlot) ? pstSlot->u64LastRawCacheRead : 0u;
  uint64 u64Used = (NULL != pstSlot) ? pstSlot->u64LastUsedTokens : 0u;
  uint64 u64Win = (NULL != pstSlot) ? pstSlot->u64LastContextWindow : 0u;
  double dPct = (u64Win > 0u) ? ((double)u64Used * 100.0 / (double)u64Win) : 0.0;
  const char *pcSrc = ((NULL != pstSlot) && ('\0' != pstSlot->acLastContextSource[0]))
                          ? pstSlot->acLastContextSource
                          : "none";
  const char *pcModel =
      ((NULL != pstSlot) && ('\0' != pstSlot->acModel[0])) ? pstSlot->acModel : pstRun->acModel;
  bool_t bCtxKnown =
      ((NULL != pstSlot) && (DM_TRUE == pstSlot->bHasContextThisTurn)) ? DM_TRUE : DM_FALSE;
  char acTel[768];
  int iRc = DM_OK;

  if (dPct > 100.0)
    dPct = 100.0;
  (void)snprintf(
      acTel, sizeof(acTel),
      ",\"telemetry\":{\"ttft_ms\":%lld,\"output_tps\":%.2f,\"input_tokens\":%llu,"
      "\"output_tokens\":%llu,\"cached_tokens\":%llu,\"cached_input_tokens\":%llu,"
      "\"prompt_tokens\":%llu,\"completion_tokens\":%llu,\"total_tokens\":%llu,\"elapsed_ms\":%lld,"
      "\"context_used_tokens\":%llu,\"context_window_tokens\":%llu,\"context_window\":%llu,"
      "\"context_pct\":%.2f,\"context_known\":%s,\"cache_hit_rate\":%.4f,\"cost_usd\":%.6f,"
      "\"context_source\":",
      (long long)i64Ttft, dTps, (unsigned long long)u64In, (unsigned long long)u64Out,
      (unsigned long long)u64Cache, (unsigned long long)u64Cache, (unsigned long long)u64In,
      (unsigned long long)u64Out, (unsigned long long)(u64In + u64Out),
      (long long)((i64Elapsed > 0) ? i64Elapsed : 0), (unsigned long long)u64Used,
      (unsigned long long)u64Win, (unsigned long long)u64Win, dPct,
      (DM_TRUE == bCtxKnown) ? "true" : "false", dHit, dCost);
  iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, acTel);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pcSrc);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"model\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, (NULL != pcModel) ? pcModel : "");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "}");
  return iRc;
}

static int bf_acp__stream_append_snapshot_obj(dm_in const bf_acp_turn_runner_st *pstRun,
                                              dm_io char **ppcBuf, dm_io size_t *puLen,
                                              dm_io size_t *puCap)
{
  const bf_acp_slot_st *pstSlot =
      (pstRun->u32SlotID > 0u) ? bf_acp__slot_by_id(pstRun->u32SlotID) : NULL;
  int64 i64Now = bf_now_utc_ms();
  int64 i64Elapsed = ((pstRun->i64StartedAtMs > 0) && (i64Now >= pstRun->i64StartedAtMs))
                         ? (i64Now - pstRun->i64StartedAtMs)
                         : 0;
  int64 i64ThinkingMs = (NULL != pstSlot) ? pstSlot->i64ThinkingMs : 0;
  const char *pcPhase = ('\0' != pstRun->acCurPhase[0]) ? pstRun->acCurPhase : "connecting";
  const char *pcReply = (NULL != pstRun->pcReplyBuf) ? pstRun->pcReplyBuf : "";
  const char *pcThink =
      ((NULL != pstSlot) && (NULL != pstSlot->pcThinkingBuf)) ? pstSlot->pcThinkingBuf : NULL;
  char *pcThinkAgg = NULL;
  size_t uTLen = 0u;
  size_t uTCap = 0u;
  char acHead[384];
  uint64 u64SnapSeq = ++s_u64AcpStreamSeq;
  int iRc = DM_OK;

  if (NULL == pcThink)
  {
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < pstRun->u32BlockCount; u32I++)
    {
      const bf_acp_stream_block_st *pstB = &pstRun->pastBlocks[u32I];
      if ((BF_ACP_SBLK_THINKING == pstB->eKind) && (NULL != pstB->pcText) && (pstB->uTextLen > 0u))
      {
        (void)bf_acp__sb_append(&pcThinkAgg, &uTLen, &uTCap, pstB->pcText, pstB->uTextLen);
        i64ThinkingMs += pstB->i64DurationMs;
      }
    }
    pcThink = (NULL != pcThinkAgg) ? pcThinkAgg : "";
  }

  (void)snprintf(acHead, sizeof(acHead),
                 "{\"event\":\"turn_snapshot\",\"reason\":\"resume\",\"snapshot_seq\":%llu,"
                 "\"active\":true,\"turn_id\":%lld,\"conv_id\":%lld,\"bot_id\":%lld,"
                 "\"msg_id\":%lld,\"conv_seq\":%lld,\"block_seq\":%u,\"phase\":\"%s\","
                 "\"working_silent\":%s,\"started_at_ms\":%lld,\"elapsed_ms\":%lld,"
                 "\"thinking_ms\":%lld,\"abort_reason\":\"\",\"can_continue\":false,"
                 "\"plan\":[],\"thinking_text\":",
                 (unsigned long long)u64SnapSeq, (long long)pstRun->i64TurnID,
                 (long long)pstRun->i64ConvID, (long long)pstRun->i64BotID,
                 (long long)pstRun->i64StreamingMsgID, (long long)pstRun->i64StreamingConvSeq,
                 (unsigned)pstRun->u32LastBlockSeq, pcPhase,
                 (0 == strcmp(pcPhase, "working_silent")) ? "true" : "false",
                 (long long)pstRun->i64StartedAtMs, (long long)i64Elapsed,
                 (long long)((i64ThinkingMs >= 0) ? i64ThinkingMs : 0));
  iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, acHead);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pcThink);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"reply_text\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pcReply);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"blocks\":");
  if (DM_OK == iRc)
    iRc = bf_acp__stream_append_blocks_array(pstRun, ppcBuf, puLen, puCap);
  if (DM_OK == iRc)
    iRc = bf_acp__stream_append_runner_uids(pstRun, ppcBuf, puLen, puCap);
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"exec_device_id\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstRun->acDeviceID);
    if (DM_OK == iRc)
      iRc = bf_acp__append_snapshot_telemetry(pstRun, pstSlot, i64Elapsed, ppcBuf, puLen, puCap);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "}");
  }
  if (NULL != pcThinkAgg)
    dm_free_tag(pcThinkAgg);
  return iRc;
}

int bf_acp_active_stream_snapshot(dm_in int64 i64ConvID, dm_in int64 i64BotIDOpt,
                                  dm_out char **ppcJsonOut, dm_out size_t *puLenOut,
                                  dm_io void *pvUser)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;

  (void)pvUser;
  if ((NULL == ppcJsonOut) || (NULL == puLenOut))
  {
    return DM_INVALID;
  }
  *ppcJsonOut = NULL;
  *puLenOut = 0u;

  if (i64ConvID > 0)
  {
    const bf_acp_turn_runner_st *pstMatch = NULL;
    if (DM_TRUE != g_stAcpMgr.bInited)
    {
      return DM_NOT_FOUND;
    }
    for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
    {
      const bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
      if ((DM_TRUE != pstR->bUsed) || (DM_TRUE == pstR->bFinished) ||
          (pstR->i64ConvID != i64ConvID))
      {
        continue;
      }
      if ((i64BotIDOpt > 0) && (pstR->i64BotID != i64BotIDOpt))
      {
        continue;
      }
      pstMatch = pstR;
      break;
    }
    if (NULL == pstMatch)
    {
      return DM_NOT_FOUND;
    }
    iRc = bf_acp__stream_append_snapshot_obj(pstMatch, &pcBuf, &uLen, &uCap);
    if (DM_OK != iRc)
    {
      if (NULL != pcBuf)
        dm_free_tag(pcBuf);
      return iRc;
    }
    *ppcJsonOut = pcBuf;
    *puLenOut = uLen;
    return DM_OK;
  }

  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "[");
  for (u32I = 0u; (DM_OK == iRc) && (DM_TRUE == g_stAcpMgr.bInited) && (u32I < BF_ACP_SLOT_MAX);
       u32I++)
  {
    const bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    if ((DM_TRUE != pstR->bUsed) || (DM_TRUE == pstR->bFinished))
    {
      continue;
    }
    if ((i64BotIDOpt > 0) && (pstR->i64BotID != i64BotIDOpt))
    {
      continue;
    }
    if (u32Cnt > 0u)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__stream_append_snapshot_obj(pstR, &pcBuf, &uLen, &uCap);
      u32Cnt++;
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]");
  }
  if (DM_OK != iRc)
  {
    if (NULL != pcBuf)
      dm_free_tag(pcBuf);
    return iRc;
  }
  *ppcJsonOut = pcBuf;
  *puLenOut = uLen;
  return DM_OK;
}
