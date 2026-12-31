/**
 ******************************************************************************
 * @file    bf_api_acp_stream_persist.c
 * @brief   BF-623 S-1 & BF-594 优雅退出冲刷（Shutdown Flush）、预建 msg_id 周期
 *          Checkpoint 增量落库、主控端远端流缓存与轮次持久化驱动。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.persist"

#include "bf_api_acp_priv.h"
#include "common/bf_dfx_log.h"
#include "biz/chat/bf_biz_chat_stream_msg.h"

#include <string.h>

static bf_dfx_rl_bucket_st g_stSteerRespTmoRlBkt;

/* ========================================================================== */
/* 1. 主控端远端流缓存                                                        */
/* ========================================================================== */

typedef struct bf_acp_remote_stream_cache
{
  bool_t bUsed;
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  char *pcReply;
  size_t uReplyLen;
  size_t uReplyCap;
  char *pcThink;
  size_t uThinkLen;
  size_t uThinkCap;
  int64 i64ThinkStartMs;
  int64 i64ThinkMs;
  uint32 u32ToolSteps;
} bf_acp_remote_stream_cache_st;

static bf_acp_remote_stream_cache_st g_astRemoteStreamCache[BF_ACP_SLOT_MAX];

static void bf_acp__rstream_cache_clear_entry(dm_io bf_acp_remote_stream_cache_st *pstC)
{
  if (NULL == pstC)
    return;
  if (NULL != pstC->pcReply)
    dm_free_tag(pstC->pcReply);
  if (NULL != pstC->pcThink)
    dm_free_tag(pstC->pcThink);
  memset(pstC, 0, sizeof(*pstC));
}

static bf_acp_remote_stream_cache_st *bf_acp__rstream_cache_find(dm_in int64 i64TurnID,
                                                                 dm_in int64 i64ConvID,
                                                                 dm_in int64 i64BotID,
                                                                 dm_in bool_t bAlloc)
{
  uint32 u32I = 0u;
  int iFree = -1;

  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_remote_stream_cache_st *pstC = &g_astRemoteStreamCache[u32I];
    if (DM_TRUE == pstC->bUsed)
    {
      if ((i64TurnID > 0 && pstC->i64TurnID == i64TurnID) ||
          (i64TurnID <= 0 && pstC->i64ConvID == i64ConvID &&
           (i64BotID <= 0 || pstC->i64BotID == i64BotID)))
        return pstC;
    }
    else if (iFree < 0)
    {
      iFree = (int)u32I;
    }
  }
  if (DM_TRUE != bAlloc)
    return NULL;
  if (iFree < 0)
  {
    iFree = 0;
    bf_acp__rstream_cache_clear_entry(&g_astRemoteStreamCache[0]);
  }
  memset(&g_astRemoteStreamCache[iFree], 0, sizeof(g_astRemoteStreamCache[iFree]));
  g_astRemoteStreamCache[iFree].bUsed = DM_TRUE;
  g_astRemoteStreamCache[iFree].i64TurnID = i64TurnID;
  g_astRemoteStreamCache[iFree].i64ConvID = i64ConvID;
  g_astRemoteStreamCache[iFree].i64BotID = i64BotID;
  return &g_astRemoteStreamCache[iFree];
}

void bf_acp__rstream_cache_reset_all(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
    bf_acp__rstream_cache_clear_entry(&g_astRemoteStreamCache[u32I]);
}

void bf_acp__rstream_cache_flush_for_steer(dm_in int64 i64ConvID, dm_in int64 i64BotID)
{
  bf_acp_remote_stream_cache_st *pstC =
      bf_acp__rstream_cache_find(0, i64ConvID, i64BotID, DM_FALSE);
  bool_t bHasR = DM_FALSE;
  bool_t bHasT = DM_FALSE;
  const char *pcKind = "turn_trace";
  int iRc = DM_OK;

  if (NULL == pstC)
    return;
  bHasR = ((NULL != pstC->pcReply) && (pstC->uReplyLen > 0u)) ? DM_TRUE : DM_FALSE;
  bHasT = ((NULL != pstC->pcThink) && (pstC->uThinkLen > 0u)) ? DM_TRUE : DM_FALSE;
  if ((DM_FALSE == bHasR) && (DM_FALSE == bHasT) && (0u == pstC->u32ToolSteps))
  {
    if (pstC->i64TurnID > 0)
      (void)bf_chat_turn_discard_streaming_msg(pstC->i64TurnID, pstC->i64ConvID, pstC->i64BotID, 0,
                                               DM_TRUE);
    return;
  }
  pcKind = (DM_TRUE == bHasR) ? "text" : "turn_trace";
  iRc = bf_chat_turn_flush_segment_ex(pstC->i64TurnID, pstC->i64ConvID, pstC->i64BotID, pcKind,
                                      (DM_TRUE == bHasR) ? pstC->pcReply : "",
                                      (DM_TRUE == bHasT) ? pstC->pcThink : "", pstC->i64ThinkMs,
                                      "[]", pstC->u32ToolSteps, NULL, NULL);
  if (DM_OK == iRc)
  {
    if (NULL != pstC->pcReply)
      pstC->pcReply[0] = '\0';
    pstC->uReplyLen = 0u;
    if (NULL != pstC->pcThink)
      pstC->pcThink[0] = '\0';
    pstC->uThinkLen = 0u;
    pstC->i64ThinkStartMs = 0;
    pstC->i64ThinkMs = 0;
    pstC->u32ToolSteps = 0u;
  }
}

void bf_acp_on_remote_stream_ev(dm_in int64 i64TurnID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                dm_in const char *pcTagOpt, dm_in const char *pcPayloadOpt,
                                dm_in size_t uPayloadLen, dm_io void *pvUser)
{
  bf_acp_remote_stream_cache_st *pstC = NULL;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;

  (void)pvUser;
  if (NULL == pcTagOpt)
  {
    bf_acp__rstream_cache_clear_entry(
        bf_acp__rstream_cache_find(i64TurnID, i64ConvID, i64BotID, DM_FALSE));
    return;
  }
  if ((i64TurnID <= 0) || (i64ConvID <= 0) || (i64BotID <= 0) || (NULL == pcPayloadOpt) ||
      (0u == uPayloadLen))
    return;
  pstDoc = dm_json_read(pcPayloadOpt, uPayloadLen, 0u, NULL);
  if (NULL == pstDoc)
    return;
  pstR = dm_json_doc_root(pstDoc);
  pstC = bf_acp__rstream_cache_find(i64TurnID, i64ConvID, i64BotID, DM_TRUE);
  if (NULL != pstC)
  {
    if (0 == strcmp(pcTagOpt, "turn_delta"))
    {
      const char *pcDk = dm_json_str(pstR, "/delta_kind", "");
      if (0 == strcmp(pcDk, "text"))
      {
        const char *pcTxt = dm_json_str(pstR, "/text", "");
        if ('\0' != pcTxt[0])
          (void)bf_acp__sb_append_cstr(&pstC->pcReply, &pstC->uReplyLen, &pstC->uReplyCap, pcTxt);
      }
      else if (0 == strcmp(pcDk, "thinking"))
      {
        const char *pcTxt = dm_json_str(pstR, "/text", "");
        if ('\0' != pcTxt[0])
        {
          if (0 == pstC->i64ThinkStartMs)
            pstC->i64ThinkStartMs = (int64)(uint64)bf_now_mono_ms();
          (void)bf_acp__sb_append_cstr(&pstC->pcThink, &pstC->uThinkLen, &pstC->uThinkCap, pcTxt);
          pstC->i64ThinkMs = (int64)(uint64)bf_now_mono_ms() - pstC->i64ThinkStartMs;
        }
      }
      else if ((0 == strcmp(pcDk, "tool_start")) || (0 == strcmp(pcDk, "tool_update")) ||
               (0 == strcmp(pcDk, "tool_end")))
      {
        pstC->u32ToolSteps++;
      }
    }
    else if (0 == strcmp(pcTagOpt, "turn_snapshot"))
    {
      const char *pcRep = dm_json_str(pstR, "/reply_text", NULL);
      const char *pcTh = dm_json_str(pstR, "/thinking_text", NULL);
      if ((NULL != pcRep) && (strlen(pcRep) > pstC->uReplyLen))
      {
        pstC->uReplyLen = 0u;
        if (NULL != pstC->pcReply)
          pstC->pcReply[0] = '\0';
        (void)bf_acp__sb_append_cstr(&pstC->pcReply, &pstC->uReplyLen, &pstC->uReplyCap, pcRep);
      }
      if ((NULL != pcTh) && (strlen(pcTh) > pstC->uThinkLen))
      {
        pstC->uThinkLen = 0u;
        if (NULL != pstC->pcThink)
          pstC->pcThink[0] = '\0';
        (void)bf_acp__sb_append_cstr(&pstC->pcThink, &pstC->uThinkLen, &pstC->uThinkCap, pcTh);
      }
    }
  }
  dm_json_doc_free(pstDoc);
}

/* ========================================================================== */
/* 2. 统一快照拼装与优雅退出冲刷（Shutdown Flush）                            */
/* ========================================================================== */

static bool_t bf_acp__runner_persistable(dm_in const bf_acp_turn_runner_st *pstRun)
{
  return ((NULL != pstRun) && (DM_TRUE == pstRun->bUsed) && (DM_FALSE == pstRun->bFinished) &&
          (DM_TRUE == pstRun->bPromptSent) && ('\0' == pstRun->acOriginDeviceID[0]) &&
          (pstRun->i64TurnID > 0) && (pstRun->i64ConvID > 0) && (pstRun->i64BotID > 0))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf_acp__build_draft_in(dm_in const bf_acp_turn_runner_st *pstRun,
                                     dm_in const bf_acp_slot_st *pstSlotOpt,
                                     dm_out bf_chat_turn_draft_in_st *pstIn,
                                     dm_out char **ppcBlocksJsonOut, dm_out size_t *puThinkLenOut)
{
  size_t uThinkLen = 0u;
  char *pcBlocksJson = NULL;
  size_t uBlocksLen = 0u;

  *ppcBlocksJsonOut = NULL;
  if (NULL != puThinkLenOut)
    *puThinkLenOut = 0u;
  if ((NULL != pstSlotOpt) && (NULL != pstSlotOpt->pcThinkingBuf))
    uThinkLen = pstSlotOpt->uThinkingLen;
  if ((0u == pstRun->uReplyLen) && (0u == uThinkLen) && (0u == pstRun->u32BlockCount))
    return DM_FALSE;
  if (pstRun->u32BlockCount > 0u)
  {
    (void)bf_acp__stream_state_format_blocks_json(pstRun, &pcBlocksJson, &uBlocksLen);
    (void)uBlocksLen;
  }
  memset(pstIn, 0, sizeof(*pstIn));
  pstIn->i64TurnID = pstRun->i64TurnID;
  pstIn->i64ConvID = pstRun->i64ConvID;
  pstIn->i64BotID = pstRun->i64BotID;
  pstIn->pcReplyText = (NULL != pstRun->pcReplyBuf) ? pstRun->pcReplyBuf : "";
  pstIn->pcThinkingText = (uThinkLen > 0u) ? pstSlotOpt->pcThinkingBuf : "";
  pstIn->i64ThinkingMs = (uThinkLen > 0u) ? pstSlotOpt->i64ThinkingMs : 0;
  pstIn->pcBlocksJson = (NULL != pcBlocksJson) ? pcBlocksJson : "[]";
  *ppcBlocksJsonOut = pcBlocksJson;
  if (NULL != puThinkLenOut)
    *puThinkLenOut = uThinkLen;
  return DM_TRUE;
}

static void bf_acp__flush_one_runner_for_shutdown(dm_io bf_acp_turn_runner_st *pstRun)
{
  const bf_acp_slot_st *pstSlot = NULL;
  bf_chat_turn_draft_in_st stIn;
  char *pcBlocksJson = NULL;
  int iRc = DM_OK;

  if (DM_FALSE == bf_acp__runner_persistable(pstRun))
    return;
  pstSlot = (pstRun->u32SlotID > 0u) ? bf_acp__slot_by_id(pstRun->u32SlotID) : NULL;
  if (DM_FALSE == bf_acp__build_draft_in(pstRun, pstSlot, &stIn, &pcBlocksJson, NULL))
    return;
  iRc = bf_chat_turn_shutdown_flush(pstRun->i64StreamingMsgID, &stIn);
  BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "SHUTDOWN_FLUSH",
                                .i64ConvID = pstRun->i64ConvID,
                                .i64BotID = pstRun->i64BotID,
                                .i64TurnID = pstRun->i64TurnID,
                                .i32Rc = iRc}),
              "msg=%lld reply_len=%llu", (long long)pstRun->i64StreamingMsgID,
              (unsigned long long)pstRun->uReplyLen);
  if (NULL != pcBlocksJson)
    dm_free_tag(pcBlocksJson);
}

void bf_acp__runners_flush_for_shutdown(void)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
    bf_acp__flush_one_runner_for_shutdown(&g_astAcpRunners[u32I]);
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_remote_stream_cache_st *pstC = &g_astRemoteStreamCache[u32I];
    bf_chat_turn_draft_in_st stIn;
    if ((DM_TRUE != pstC->bUsed) || (pstC->i64TurnID <= 0) || (pstC->i64ConvID <= 0) ||
        (pstC->i64BotID <= 0) || ((0u == pstC->uReplyLen) && (0u == pstC->uThinkLen)))
      continue;
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64TurnID = pstC->i64TurnID;
    stIn.i64ConvID = pstC->i64ConvID;
    stIn.i64BotID = pstC->i64BotID;
    stIn.pcReplyText = (NULL != pstC->pcReply) ? pstC->pcReply : "";
    stIn.pcThinkingText = (NULL != pstC->pcThink) ? pstC->pcThink : "";
    stIn.i64ThinkingMs = pstC->i64ThinkMs;
    stIn.pcBlocksJson = "[]";
    (void)bf_chat_turn_shutdown_flush(0, &stIn);
  }
}

/* ========================================================================== */
/* 3. BF-623 S-1 预建 msg_id 节流 Checkpoint 落盘与按需 3s 定时器              */
/* ========================================================================== */

typedef struct bf_acp_persist_cb_ctx
{
  uint32 u32MgrEpoch;
  uint32 u32RunnerIdx;
  uint64 u64RunSeq;
  uint32 u32PersistSegSeq;
  size_t uReplyLen;
  size_t uThinkLen;
  uint32 u32BlockCount;
} bf_acp_persist_cb_ctx_st;

static void bf_acp__persist_submit(dm_io bf_acp_turn_runner_st *pstRun,
                                   dm_in const bf_acp_slot_st *pstSlotOpt,
                                   dm_in uint64 u64NowMonoMs);

static uint32 bf_acp__persist_runner_idx(dm_in const bf_acp_turn_runner_st *pstRun)
{
  if ((NULL == pstRun) || (pstRun < g_astAcpRunners) ||
      (pstRun >= (g_astAcpRunners + BF_ACP_SLOT_MAX)))
    return BF_ACP_SLOT_MAX;
  return (uint32)(pstRun - g_astAcpRunners);
}

static void bf_acp__persist_timer_closed(dm_io dm_handle_st *pstH)
{
  bf_acp_persist_timer_st *pstBox = container_of(pstH, bf_acp_persist_timer_st, stTimer);
  dm_free_tag(pstBox);
}

static void bf_acp__persist_stop_timer(dm_io bf_acp_turn_runner_st *pstRun)
{
  bf_acp_persist_timer_st *pstBox = (NULL != pstRun) ? pstRun->pstPersistTimer : NULL;

  if (NULL == pstBox)
    return;
  pstRun->pstPersistTimer = NULL;
  pstBox->bCancelled = DM_TRUE;
  (void)dm_timer_stop(&pstBox->stTimer);
  if (!dm_is_closing((dm_handle_st *)&pstBox->stTimer))
    dm_close((dm_handle_st *)&pstBox->stTimer, bf_acp__persist_timer_closed);
}

static void bf_acp__persist_on_timer(dm_io dm_timer_st *pstT)
{
  bf_acp_persist_timer_st *pstBox = container_of(pstT, bf_acp_persist_timer_st, stTimer);
  bool_t bCancelled = pstBox->bCancelled;
  uint32 u32Epoch = pstBox->u32MgrEpoch;
  uint32 u32Idx = pstBox->u32RunnerIdx;
  uint64 u64Seq = pstBox->u64RunSeq;
  bf_acp_turn_runner_st *pstRun = NULL;

  (void)dm_timer_stop(&pstBox->stTimer);
  if (!dm_is_closing((dm_handle_st *)&pstBox->stTimer))
    dm_close((dm_handle_st *)&pstBox->stTimer, bf_acp__persist_timer_closed);
  if ((DM_TRUE == bCancelled) || (DM_TRUE != g_stAcpMgr.bInited) ||
      (u32Epoch != g_stAcpMgr.u32MgrEpoch) || (u32Idx >= BF_ACP_SLOT_MAX))
    return;
  pstRun = &g_astAcpRunners[u32Idx];
  if (pstRun->pstPersistTimer == pstBox)
    pstRun->pstPersistTimer = NULL;
  if ((DM_TRUE == pstRun->bUsed) && (DM_FALSE == pstRun->bFinished) &&
      (pstRun->u64RunSeq == u64Seq) && (DM_TRUE == pstRun->bPersistDirty) &&
      (DM_FALSE == pstRun->bPersistInFlight) && (DM_FALSE == pstRun->bPrecreateInFlight) &&
      (DM_FALSE == pstRun->bSegPrecreateInFlight))
  {
    const bf_acp_slot_st *pstSlot =
        (pstRun->u32SlotID > 0u) ? bf_acp__slot_by_id(pstRun->u32SlotID) : NULL;
    bf_acp__persist_submit(pstRun, pstSlot, (uint64)bf_now_mono_ms());
  }
}

static void bf_acp__persist_arm_timer(dm_io bf_acp_turn_runner_st *pstRun)
{
  bf_acp_persist_timer_st *pstBox = NULL;
  uint32 u32Idx = bf_acp__persist_runner_idx(pstRun);

  if ((u32Idx >= BF_ACP_SLOT_MAX) || (NULL != pstRun->pstPersistTimer) ||
      (DM_TRUE != g_stAcpMgr.bInited) || (DM_TRUE != g_stAcpMgr.stHooks.bDispatchToBiz) ||
      (NULL == dm_default_loop()))
    return;
  pstBox = (bf_acp_persist_timer_st *)dm_calloc_tag(1u, sizeof(*pstBox), DM_MEM_TAG_UV_TIMER);
  if (NULL == pstBox)
    return;
  pstBox->u32MgrEpoch = g_stAcpMgr.u32MgrEpoch;
  pstBox->u32RunnerIdx = u32Idx;
  pstBox->u64RunSeq = pstRun->u64RunSeq;
  if (DM_OK != dm_timer_init(dm_default_loop(), &pstBox->stTimer))
  {
    dm_free_tag(pstBox);
    return;
  }
  if (DM_OK != dm_timer_start(&pstBox->stTimer, bf_acp__persist_on_timer,
                              BF_ACP_PERSIST_FLUSH_INTERVAL_MS, 0u))
  {
    dm_close((dm_handle_st *)&pstBox->stTimer, bf_acp__persist_timer_closed);
    return;
  }
  pstRun->pstPersistTimer = pstBox;
}

void bf_acp__stream_persist_reset_runner(dm_io bf_acp_turn_runner_st *pstRun)
{
  if (NULL == pstRun)
    return;
  bf_acp__persist_stop_timer(pstRun);
  pstRun->u32PersistSegSeq++;
  pstRun->uPersistFlushedReplyLen = 0u;
  pstRun->uPersistFlushedThinkLen = 0u;
  pstRun->u32PersistFlushedBlocks = 0u;
  pstRun->u64LastPersistMonoMs = 0u;
  pstRun->bPersistDirty = DM_FALSE;
  pstRun->bPersistInFlight = DM_FALSE;
}

static void bf_acp__on_checkpoint_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_acp_persist_cb_ctx_st *pstCtx = (bf_acp_persist_cb_ctx_st *)pvUser;
  bf_acp_turn_runner_st *pstRun = NULL;
  const bf_acp_slot_st *pstSlot = NULL;
  size_t uCurThinkLen = 0u;

  if (NULL == pstCtx)
    return;
  if ((DM_TRUE == g_stAcpMgr.bInited) && (pstCtx->u32MgrEpoch == g_stAcpMgr.u32MgrEpoch) &&
      (pstCtx->u32RunnerIdx < BF_ACP_SLOT_MAX))
  {
    bf_acp_turn_runner_st *pstCand = &g_astAcpRunners[pstCtx->u32RunnerIdx];
    if ((DM_TRUE == pstCand->bUsed) && (DM_FALSE == pstCand->bFinished) &&
        (pstCand->u64RunSeq == pstCtx->u64RunSeq) &&
        (pstCand->u32PersistSegSeq == pstCtx->u32PersistSegSeq))
      pstRun = pstCand;
  }
  if (NULL == pstRun)
  {
    dm_free_tag(pstCtx);
    return;
  }
  pstRun->bPersistInFlight = DM_FALSE;
  if (DM_OK == iRc)
  {
    pstRun->uPersistFlushedReplyLen = pstCtx->uReplyLen;
    pstRun->uPersistFlushedThinkLen = pstCtx->uThinkLen;
    pstRun->u32PersistFlushedBlocks = pstCtx->u32BlockCount;
  }
  pstSlot = (pstRun->u32SlotID > 0u) ? bf_acp__slot_by_id(pstRun->u32SlotID) : NULL;
  if ((NULL != pstSlot) && (NULL != pstSlot->pcThinkingBuf))
    uCurThinkLen = pstSlot->uThinkingLen;
  if ((pstRun->uReplyLen == pstRun->uPersistFlushedReplyLen) &&
      (uCurThinkLen == pstRun->uPersistFlushedThinkLen) &&
      (pstRun->u32BlockCount == pstRun->u32PersistFlushedBlocks))
  {
    pstRun->bPersistDirty = DM_FALSE;
  }
  else
  {
    pstRun->bPersistDirty = DM_TRUE;
    bf_acp__persist_arm_timer(pstRun);
  }
  dm_free_tag(pstCtx);
}

static void bf_acp__persist_submit(dm_io bf_acp_turn_runner_st *pstRun,
                                   dm_in const bf_acp_slot_st *pstSlotOpt,
                                   dm_in uint64 u64NowMonoMs)
{
  bf_chat_turn_draft_in_st stIn;
  bf_acp_persist_cb_ctx_st *pstCtx = NULL;
  char *pcBlocksJson = NULL;
  size_t uThinkLen = 0u;
  uint32 u32Idx = bf_acp__persist_runner_idx(pstRun);
  int iRc = DM_OK;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (DM_FALSE == bf_acp__runner_persistable(pstRun)) ||
      (DM_TRUE == pstRun->bPrecreateInFlight) || (DM_TRUE == pstRun->bSegPrecreateInFlight) ||
      (DM_TRUE == pstRun->bPersistInFlight) || (u32Idx >= BF_ACP_SLOT_MAX))
    return;
  if (DM_FALSE == bf_acp__build_draft_in(pstRun, pstSlotOpt, &stIn, &pcBlocksJson, &uThinkLen))
  {
    pstRun->bPersistDirty = DM_FALSE;
    return;
  }
  pstCtx = (bf_acp_persist_cb_ctx_st *)dm_calloc_tag(1u, sizeof(*pstCtx), DM_MEM_TAG_SCENARIO);
  if (NULL == pstCtx)
  {
    if (NULL != pcBlocksJson)
      dm_free_tag(pcBlocksJson);
    return;
  }
  pstCtx->u32MgrEpoch = g_stAcpMgr.u32MgrEpoch;
  pstCtx->u32RunnerIdx = u32Idx;
  pstCtx->u64RunSeq = pstRun->u64RunSeq;
  pstCtx->u32PersistSegSeq = pstRun->u32PersistSegSeq;
  pstCtx->uReplyLen = pstRun->uReplyLen;
  pstCtx->uThinkLen = uThinkLen;
  pstCtx->u32BlockCount = pstRun->u32BlockCount;

  bf_acp__persist_stop_timer(pstRun);
  pstRun->bPersistInFlight = DM_TRUE;
  pstRun->u64LastPersistMonoMs = u64NowMonoMs;
  iRc = bf_chat_turn_stream_checkpoint(pstRun->i64StreamingMsgID, &stIn, bf_acp__on_checkpoint_done,
                                       pstCtx);
  if (NULL != pcBlocksJson)
    dm_free_tag(pcBlocksJson);
  if (DM_OK != iRc)
  {
    pstRun->bPersistInFlight = DM_FALSE;
    dm_free_tag(pstCtx);
  }
}

static uint32 bf_acp__persist_active_stream_count(void)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    if (DM_TRUE == bf_acp__runner_persistable(&g_astAcpRunners[u32I]))
      u32Cnt++;
  }
  return u32Cnt;
}

static void bf_acp__persist_thresholds(dm_out uint64 *pu64IntervalMs, dm_out uint64 *pu64MinMs,
                                       dm_out size_t *puDeltaBytes)
{
  if (bf_acp__persist_active_stream_count() >= 16u)
  {
    *pu64IntervalMs = 5000u;
    *pu64MinMs = 2500u;
    *puDeltaBytes = 4096u;
    return;
  }
  *pu64IntervalMs = BF_ACP_PERSIST_FLUSH_INTERVAL_MS;
  *pu64MinMs = BF_ACP_PERSIST_FLUSH_MIN_MS;
  *puDeltaBytes = BF_ACP_PERSIST_FLUSH_DELTA_BYTES;
}

void bf_acp__stream_persist_mark_dirty(dm_io bf_acp_turn_runner_st *pstRun,
                                       dm_in const bf_acp_slot_st *pstSlotOpt)
{
  uint64 u64Now = 0u;
  uint64 u64Elapsed = 0u;
  uint64 u64IntervalMs = BF_ACP_PERSIST_FLUSH_INTERVAL_MS;
  uint64 u64MinMs = BF_ACP_PERSIST_FLUSH_MIN_MS;
  size_t uDeltaCap = BF_ACP_PERSIST_FLUSH_DELTA_BYTES;
  size_t uReplyDelta = 0u;

  if ((DM_FALSE == bf_acp__runner_persistable(pstRun)) || (DM_TRUE == pstRun->bPrecreateInFlight) ||
      (DM_TRUE == pstRun->bSegPrecreateInFlight))
    return;
  pstRun->bPersistDirty = DM_TRUE;
  if (DM_TRUE == pstRun->bPersistInFlight)
    return;
  bf_acp__persist_thresholds(&u64IntervalMs, &u64MinMs, &uDeltaCap);
  u64Now = (uint64)bf_now_mono_ms();
  if (pstRun->uReplyLen > pstRun->uPersistFlushedReplyLen)
    uReplyDelta = pstRun->uReplyLen - pstRun->uPersistFlushedReplyLen;
  if (0u == pstRun->u64LastPersistMonoMs)
  {
    if (uReplyDelta >= uDeltaCap)
      bf_acp__persist_submit(pstRun, pstSlotOpt, u64Now);
    else
    {
      pstRun->u64LastPersistMonoMs = u64Now;
      bf_acp__persist_arm_timer(pstRun);
    }
    return;
  }
  u64Elapsed =
      (u64Now >= pstRun->u64LastPersistMonoMs) ? (u64Now - pstRun->u64LastPersistMonoMs) : 0u;
  if (((uReplyDelta >= uDeltaCap) && (u64Elapsed >= u64MinMs)) || (u64Elapsed >= u64IntervalMs))
  {
    bf_acp__persist_submit(pstRun, pstSlotOpt, u64Now);
    return;
  }
  bf_acp__persist_arm_timer(pstRun);
}

/* ========================================================================== */
/* 4. Steer 30s 超时 + 周期 Checkpoint + ANOM-15 异步段封口驱动                */
/* ========================================================================== */

bool_t bf_acp__stream_persist_tick_runner(dm_io bf_acp_turn_runner_st *pstRun,
                                          dm_in uint64 u64NowMonoMs)
{
  bf_acp_slot_st *pstSlot = NULL;

  if ((NULL == pstRun) || (DM_TRUE != pstRun->bUsed) || (DM_TRUE == pstRun->bFinished))
    return DM_FALSE;
  pstSlot = (pstRun->u32SlotID > 0u) ? bf_acp__slot_by_id(pstRun->u32SlotID) : NULL;
  if (NULL == pstSlot)
    return DM_FALSE;
  if ((0u != pstSlot->u64SteerReqID) && (pstSlot->u64SteerReqSentMonoMs > 0u) &&
      (u64NowMonoMs >= pstSlot->u64SteerReqSentMonoMs) &&
      ((u64NowMonoMs - pstSlot->u64SteerReqSentMonoMs) >= BF_ACP_STEER_RESP_TIMEOUT_MS))
  {
    BF_DFX_WARN_RL(&g_stSteerRespTmoRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "STEER_RESP_TIMEOUT",
                                     .i64TurnID = pstRun->i64TurnID,
                                     .u32SlotID = pstSlot->u32SlotID}),
                   "req=%llu", (unsigned long long)pstSlot->u64SteerReqID);
    bf_acp__handle_steer_resp(pstSlot, NULL, DM_TRUE, "steer response timed out", NULL);
    if ((DM_TRUE != pstRun->bUsed) || (DM_TRUE == pstRun->bFinished))
      return DM_TRUE;
  }
  if ((DM_TRUE == pstRun->bPersistDirty) && (DM_FALSE == pstRun->bPersistInFlight) &&
      (DM_FALSE == pstRun->bPrecreateInFlight) && (DM_FALSE == pstRun->bSegPrecreateInFlight))
  {
    uint64 u64El = (u64NowMonoMs >= pstRun->u64LastPersistMonoMs)
                       ? (u64NowMonoMs - pstRun->u64LastPersistMonoMs)
                       : 0u;
    if ((0u == pstRun->u64LastPersistMonoMs) || (u64El >= BF_ACP_PERSIST_FLUSH_INTERVAL_MS))
      bf_acp__persist_submit(pstRun, pstSlot, u64NowMonoMs);
  }
  if (DM_TRUE == pstRun->bIsImplicitAsync)
    return bf_acp__async_tick_slot(pstSlot, u64NowMonoMs);
  return bf_acp__async_try_seal_opening_segment(pstRun, pstSlot, u64NowMonoMs);
}

/* ========================================================================== */
/* 5. BF-653: 初始与分段预建共享 ctx + 代际围栏回调                            */
/* ========================================================================== */

typedef struct bf_acp_precreate_ctx
{
  uint32 u32MgrEpoch;
  uint64 u64RunSeq;
  uint32 u32SegGen;
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  bool_t bInitial;
} bf_acp_precreate_ctx_st;

static void bf_acp__on_precreate_done(dm_in int iRc,
                                      dm_in const bf_chat_stream_msg_precreate_out_st *pstOut,
                                      dm_io void *pvUser)
{
  bf_acp_precreate_ctx_st stCtx;
  bf_acp_turn_runner_st *pstR = NULL;
  uint32 u32I = 0u;

  if (NULL == pvUser)
    return;
  /* BF-653 P0-1(c)：先按值拷贝到栈再查 runner / 释放 ctx，确保过期/终态零泄漏可安全清理 */
  stCtx = *(const bf_acp_precreate_ctx_st *)pvUser;
  dm_free_tag(pvUser);

  if ((DM_TRUE == g_stAcpMgr.bInited) && (stCtx.u32MgrEpoch == g_stAcpMgr.u32MgrEpoch))
  {
    for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
    {
      bf_acp_turn_runner_st *pstCand = &g_astAcpRunners[u32I];
      if ((DM_TRUE == pstCand->bUsed) && (DM_FALSE == pstCand->bFinished) &&
          (pstCand->u64RunSeq == stCtx.u64RunSeq))
      {
        pstR = pstCand;
        break;
      }
    }
  }
  if (NULL != pstR)
  {
    if (DM_TRUE == stCtx.bInitial)
      pstR->bPrecreateInFlight = DM_FALSE;
    else
      pstR->bSegPrecreateInFlight = DM_FALSE;
  }
  if ((DM_OK != iRc) || (NULL == pstOut) || (pstOut->i64MsgID <= 0))
  {
    if ((NULL != pstR) && (DM_TRUE == stCtx.bInitial))
      bf_acp__runner_emit_phase(pstR,
                                ('\0' != pstR->acCurPhase[0]) ? pstR->acCurPhase : "connecting");
    return;
  }
  if ((NULL == pstR) || (pstR->u32StreamSegGen != stCtx.u32SegGen))
  {
    (void)bf_chat_turn_discard_streaming_msg(stCtx.i64TurnID, stCtx.i64ConvID, stCtx.i64BotID,
                                             pstOut->i64MsgID, (NULL != pstR) ? DM_TRUE : DM_FALSE);
    return;
  }
  pstR->i64StreamingMsgID = pstOut->i64MsgID;
  pstR->i64StreamingConvSeq = pstOut->i64ConvSeq;
  if ('\0' != pstOut->acMsgUID[0])
    bf_acp__copy_str(pstR->acMsgUID, sizeof(pstR->acMsgUID), pstOut->acMsgUID);
  if (pstR->u32SlotID > 0u)
    bf_acp__slot_bind_route_msg(bf_acp__slot_by_id(pstR->u32SlotID), pstR->i64TurnID,
                                pstOut->i64MsgID, pstOut->i64ConvSeq);
  {
    const bf_acp_slot_st *pstSlot =
        (pstR->u32SlotID > 0u) ? bf_acp__slot_by_id(pstR->u32SlotID) : NULL;
    bf_acp__runner_emit_phase(pstR,
                              ('\0' != pstR->acCurPhase[0]) ? pstR->acCurPhase : "connecting");
    if ((DM_TRUE == pstR->bPromptSent) && ((pstR->uReplyLen > 0u) || (pstR->u32BlockCount > 0u) ||
                                           ((NULL != pstSlot) && (pstSlot->uThinkingLen > 0u))))
      bf_acp__stream_persist_mark_dirty(pstR, pstSlot);
  }
}

static void bf_acp__submit_precreate(dm_io bf_acp_turn_runner_st *pstRun,
                                     dm_in int64 i64ReplyToMsgID, dm_in bool_t bInitial)
{
  bf_acp_precreate_ctx_st *pstCtx = NULL;
  bf_chat_stream_msg_precreate_in_st stPre;

  if ((NULL == pstRun) || ('\0' != pstRun->acOriginDeviceID[0]) || (pstRun->i64TurnID <= 0) ||
      (pstRun->i64ConvID <= 0) || (pstRun->i64BotID <= 0) || (pstRun->i64StreamingMsgID > 0))
    return;
  if ((DM_FALSE == bInitial) &&
      ((DM_TRUE == pstRun->bPrecreateInFlight) || (DM_TRUE == pstRun->bSegPrecreateInFlight)))
    return;
  pstCtx = (bf_acp_precreate_ctx_st *)dm_calloc_tag(1u, sizeof(*pstCtx), DM_MEM_TAG_SCENARIO);
  if (NULL == pstCtx)
    return;
  pstCtx->u32MgrEpoch = g_stAcpMgr.u32MgrEpoch;
  pstCtx->u64RunSeq = pstRun->u64RunSeq;
  pstCtx->u32SegGen = pstRun->u32StreamSegGen;
  pstCtx->i64TurnID = pstRun->i64TurnID;
  pstCtx->i64ConvID = pstRun->i64ConvID;
  pstCtx->i64BotID = pstRun->i64BotID;
  pstCtx->bInitial = bInitial;
  memset(&stPre, 0, sizeof(stPre));
  stPre.i64TurnID = pstRun->i64TurnID;
  stPre.i64ConvID = pstRun->i64ConvID;
  stPre.i64BotID = pstRun->i64BotID;
  stPre.i64ReplyToMsgID = i64ReplyToMsgID;
  stPre.bIsSegment = (DM_FALSE == bInitial) ? DM_TRUE : DM_FALSE;
  stPre.pcLocalDeviceID = pstRun->acDeviceID;
  if (DM_OK == bf_chat_turn_precreate_msg(&stPre, bf_acp__on_precreate_done, pstCtx))
  {
    if (DM_TRUE == bInitial)
      pstRun->bPrecreateInFlight = DM_TRUE;
    else
      pstRun->bSegPrecreateInFlight = DM_TRUE;
  }
  else
  {
    dm_free_tag(pstCtx);
  }
}

void bf_acp__steer_start_initial_precreate(dm_io bf_acp_turn_runner_st *pstRun,
                                           dm_in int64 i64ReplyToMsgID)
{
  bf_acp__submit_precreate(pstRun, i64ReplyToMsgID, DM_TRUE);
}

void bf_acp__steer_precreate_next_seg(dm_io bf_acp_turn_runner_st *pstRun)
{
  bf_acp__submit_precreate(pstRun, 0, DM_FALSE);
}

/* ========================================================================== */
/* 6. BF-681: 惰性分段建泡、上轮尾字吸收与 pcDetachedTail 所有权移交状态机     */
/* ========================================================================== */

#define BF_ACP_TAIL_ABSORB_MULTI_CAP 16384u
#define BF_ACP_TAIL_ABSORB_SINGLE_CAP 512u
#define BF_ACP_TAIL_ABSORB_SINGLE_MS 1500ULL

struct bf_acp_pre_steer_flush_ctx
{
  uint32 u32MgrEpoch;
  uint64 u64RunSeq;
  uint32 u32TailGen;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TurnID;
  char *pcDetachedTail;
};

static void bf_acp__steer_free_pending_tail(dm_io bf_acp_turn_runner_st *pstRun)
{
  if (NULL != pstRun->pcPendingTailBuf)
  {
    dm_free_tag(pstRun->pcPendingTailBuf);
    pstRun->pcPendingTailBuf = NULL;
  }
  pstRun->uPendingTailLen = 0u;
  pstRun->uPendingTailCap = 0u;
}

void bf_acp__steer_ensure_lazy_seg_precreate(dm_io bf_acp_turn_runner_st *pstRun)
{
  if ((NULL == pstRun) || (DM_TRUE != pstRun->bUsed) || (DM_TRUE == pstRun->bFinished))
    return;
  if (('\0' == pstRun->acOriginDeviceID[0]) &&
      ((DM_TRUE == pstRun->bHasFlushedSegment) || (pstRun->u32StreamSegGen > 0u)) &&
      (0 == pstRun->i64StreamingMsgID) && (DM_FALSE == pstRun->bPrecreateInFlight) &&
      (DM_FALSE == pstRun->bSegPrecreateInFlight))
  {
    bf_acp__steer_precreate_next_seg(pstRun);
  }
}

void bf_acp__steer_flush_and_clear_tail(dm_io bf_acp_turn_runner_st *pstRun)
{
  if (NULL == pstRun)
    return;
  pstRun->bTailAbsorbArmed = DM_FALSE;
  pstRun->u64TailAbsorbArmedMonoMs = 0u;
  if ((DM_TRUE == pstRun->bPreSteerFlushInFlight) && (NULL != pstRun->pstPreSteerFlushCtx))
  {
    if ((NULL != pstRun->pcPendingTailBuf) && (pstRun->uPendingTailLen > 0u))
    {
      if (NULL != pstRun->pstPreSteerFlushCtx->pcDetachedTail)
        dm_free_tag(pstRun->pstPreSteerFlushCtx->pcDetachedTail);
      pstRun->pstPreSteerFlushCtx->pcDetachedTail = pstRun->pcPendingTailBuf;
      pstRun->pcPendingTailBuf = NULL;
      pstRun->uPendingTailLen = 0u;
      pstRun->uPendingTailCap = 0u;
    }
    pstRun->pstPreSteerFlushCtx = NULL;
    pstRun->bPreSteerFlushInFlight = DM_FALSE;
    pstRun->i64LastPreSteerTextMsgID = 0;
    bf_acp__steer_free_pending_tail(pstRun);
    return;
  }
  if ((NULL != pstRun->pcPendingTailBuf) && (pstRun->uPendingTailLen > 0u) &&
      (pstRun->i64LastPreSteerTextMsgID > 0) && (DM_TRUE == g_stAcpMgr.bInited))
  {
    (void)bf_chat_msg_append_tail_text(pstRun->i64LastPreSteerTextMsgID, pstRun->i64ConvID,
                                       pstRun->i64BotID, pstRun->i64TurnID,
                                       pstRun->pcPendingTailBuf);
  }
  pstRun->bPreSteerFlushInFlight = DM_FALSE;
  pstRun->pstPreSteerFlushCtx = NULL;
  pstRun->i64LastPreSteerTextMsgID = 0;
  bf_acp__steer_free_pending_tail(pstRun);
}

void *bf_acp__steer_begin_pre_steer_text_flush(dm_io bf_acp_turn_runner_st *pstRun,
                                               dm_in int64 i64InitialMsgID)
{
  bf_acp_pre_steer_flush_ctx_st *pstCtx = NULL;

  if (NULL == pstRun)
    return NULL;
  bf_acp__steer_flush_and_clear_tail(pstRun);
  pstRun->u32PreSteerTailGen++;
  pstRun->i64LastPreSteerTextMsgID = i64InitialMsgID;
  pstRun->bTailAbsorbArmed = DM_TRUE;
  pstRun->u64TailAbsorbArmedMonoMs = (uint64)bf_now_mono_ms();
  pstCtx = (bf_acp_pre_steer_flush_ctx_st *)dm_calloc_tag(1u, sizeof(*pstCtx), DM_MEM_TAG_SCENARIO);
  if (NULL == pstCtx)
  {
    pstRun->bPreSteerFlushInFlight = DM_FALSE;
    pstRun->pstPreSteerFlushCtx = NULL;
    if (i64InitialMsgID <= 0)
      pstRun->bTailAbsorbArmed = DM_FALSE;
    return NULL;
  }
  pstCtx->u32MgrEpoch = g_stAcpMgr.u32MgrEpoch;
  pstCtx->u64RunSeq = pstRun->u64RunSeq;
  pstCtx->u32TailGen = pstRun->u32PreSteerTailGen;
  pstCtx->i64ConvID = pstRun->i64ConvID;
  pstCtx->i64BotID = pstRun->i64BotID;
  pstCtx->i64TurnID = pstRun->i64TurnID;
  pstRun->pstPreSteerFlushCtx = pstCtx;
  pstRun->bPreSteerFlushInFlight = DM_TRUE;
  return pstCtx;
}

void bf_acp__steer_abort_pre_steer_text_flush(dm_io bf_acp_turn_runner_st *pstRun,
                                              dm_io void *pvCtx)
{
  bf_acp_pre_steer_flush_ctx_st *pstCtx = (bf_acp_pre_steer_flush_ctx_st *)pvCtx;

  if ((NULL != pstRun) && (pstRun->pstPreSteerFlushCtx == pstCtx))
  {
    pstRun->pstPreSteerFlushCtx = NULL;
    pstRun->bPreSteerFlushInFlight = DM_FALSE;
    pstRun->bTailAbsorbArmed = DM_FALSE;
    pstRun->u64TailAbsorbArmedMonoMs = 0u;
    pstRun->i64LastPreSteerTextMsgID = 0;
    bf_acp__steer_free_pending_tail(pstRun);
  }
  if (NULL != pstCtx)
  {
    if (NULL != pstCtx->pcDetachedTail)
      dm_free_tag(pstCtx->pcDetachedTail);
    dm_free_tag(pstCtx);
  }
}

void bf_acp__on_pre_steer_text_flush_done(dm_in int iRc, dm_in int64 i64MsgID,
                                          dm_in const char *pcUid, dm_io void *pvUser)
{
  bf_acp_pre_steer_flush_ctx_st stCtx;
  bf_acp_turn_runner_st *pstR = NULL;
  uint32 u32I = 0u;

  (void)pcUid;
  if (NULL == pvUser)
    return;
  stCtx = *(const bf_acp_pre_steer_flush_ctx_st *)pvUser;
  dm_free_tag(pvUser);

  if (NULL != stCtx.pcDetachedTail)
  {
    if ((DM_OK == iRc) && (i64MsgID > 0) && (DM_TRUE == g_stAcpMgr.bInited) &&
        (stCtx.u32MgrEpoch == g_stAcpMgr.u32MgrEpoch))
    {
      (void)bf_chat_msg_append_tail_text(i64MsgID, stCtx.i64ConvID, stCtx.i64BotID, stCtx.i64TurnID,
                                         stCtx.pcDetachedTail);
    }
    dm_free_tag(stCtx.pcDetachedTail);
    return;
  }
  if ((DM_TRUE != g_stAcpMgr.bInited) || (stCtx.u32MgrEpoch != g_stAcpMgr.u32MgrEpoch))
    return;
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_turn_runner_st *pstCand = &g_astAcpRunners[u32I];
    if ((DM_TRUE == pstCand->bUsed) && (DM_FALSE == pstCand->bFinished) &&
        (pstCand->u64RunSeq == stCtx.u64RunSeq) &&
        (pstCand->u32PreSteerTailGen == stCtx.u32TailGen))
    {
      pstR = pstCand;
      break;
    }
  }
  if (NULL == pstR)
    return;

  pstR->pstPreSteerFlushCtx = NULL;
  pstR->bPreSteerFlushInFlight = DM_FALSE;
  if ((DM_OK != iRc) || (i64MsgID <= 0))
  {
    pstR->bTailAbsorbArmed = DM_FALSE;
    pstR->u64TailAbsorbArmedMonoMs = 0u;
    pstR->i64LastPreSteerTextMsgID = 0;
    bf_acp__steer_free_pending_tail(pstR);
    return;
  }
  pstR->i64LastPreSteerTextMsgID = i64MsgID;
  if ((DM_FALSE == pstR->bTailAbsorbArmed) && (NULL != pstR->pcPendingTailBuf) &&
      (pstR->uPendingTailLen > 0u))
  {
    (void)bf_chat_msg_append_tail_text(i64MsgID, pstR->i64ConvID, pstR->i64BotID, pstR->i64TurnID,
                                       pstR->pcPendingTailBuf);
    bf_acp__steer_free_pending_tail(pstR);
  }
}

bool_t bf_acp__steer_disarm_tail_absorb(dm_io bf_acp_slot_st *pstSlot)
{
  bf_acp_turn_runner_st *pstRun = NULL;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pstSlot))
    return DM_FALSE;
  pstRun = bf_acp__runner_find_by_slot(pstSlot->u32SlotID);
  if ((NULL == pstRun) || (DM_TRUE != pstRun->bTailAbsorbArmed))
    return DM_FALSE;
  pstRun->bTailAbsorbArmed = DM_FALSE;
  pstRun->u64TailAbsorbArmedMonoMs = 0u;
  if ((DM_FALSE == pstRun->bPreSteerFlushInFlight) && (pstRun->i64LastPreSteerTextMsgID > 0) &&
      (NULL != pstRun->pcPendingTailBuf) && (pstRun->uPendingTailLen > 0u))
  {
    (void)bf_chat_msg_append_tail_text(pstRun->i64LastPreSteerTextMsgID, pstRun->i64ConvID,
                                       pstRun->i64BotID, pstRun->i64TurnID,
                                       pstRun->pcPendingTailBuf);
    bf_acp__steer_free_pending_tail(pstRun);
  }
  return DM_TRUE;
}

bool_t bf_acp__steer_try_absorb_tail_chunk(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcText)
{
  bf_acp_turn_runner_st *pstRun = NULL;
  size_t uLen = 0u;
  uint64 u64Now = 0u;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pstSlot) || (NULL == pcText) ||
      ('\0' == pcText[0]) || (DM_TRUE == pstSlot->bSessionLoading) ||
      (DM_TRUE == pstSlot->bSilentRetireTurn))
    return DM_FALSE;
  pstRun = bf_acp__runner_find_by_slot(pstSlot->u32SlotID);
  if ((NULL == pstRun) || ('\0' != pstRun->acOriginDeviceID[0]) ||
      (DM_TRUE != pstRun->bPromptSent) || (DM_TRUE != pstRun->bTailAbsorbArmed) ||
      ((pstRun->i64LastPreSteerTextMsgID <= 0) && (DM_TRUE != pstRun->bPreSteerFlushInFlight)))
    return DM_FALSE;

  uLen = strlen(pcText);
  u64Now = (uint64)bf_now_mono_ms();
  if (pstSlot->u32PromptRouteCount > 1u)
  {
    if ((pstRun->uPendingTailLen + uLen) > BF_ACP_TAIL_ABSORB_MULTI_CAP)
    {
      (void)bf_acp__steer_disarm_tail_absorb(pstSlot);
      return DM_FALSE;
    }
  }
  else
  {
    bool_t bInGrace =
        ((0u == pstRun->u32BlockCount) && (u64Now >= pstRun->u64TailAbsorbArmedMonoMs) &&
         ((u64Now - pstRun->u64TailAbsorbArmedMonoMs) <= BF_ACP_TAIL_ABSORB_SINGLE_MS) &&
         ((pstRun->uPendingTailLen + uLen) <= BF_ACP_TAIL_ABSORB_SINGLE_CAP))
            ? DM_TRUE
            : DM_FALSE;
    if (DM_FALSE == bInGrace)
    {
      (void)bf_acp__steer_disarm_tail_absorb(pstSlot);
      return DM_FALSE;
    }
  }
  if (DM_OK != bf_acp__sb_append(&pstRun->pcPendingTailBuf, &pstRun->uPendingTailLen,
                                 &pstRun->uPendingTailCap, pcText, uLen))
  {
    (void)bf_acp__steer_disarm_tail_absorb(pstSlot);
    return DM_FALSE;
  }
  pstRun->u64LastProgressMonoMs = u64Now;
  return DM_TRUE;
}
