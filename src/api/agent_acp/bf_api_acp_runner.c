/**
 ******************************************************************************
 * @file    bf_api_acp_runner.c
 * @brief   L4 ACP 对话派发实时流式执行器（BF-277 含 session/load 切会话续聊、
 *          共享进程崩溃自愈与 SQLite 历史摘要回退）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.run"

#include "bf_api_acp_priv.h"
#include "common/bf_dfx_log.h"
#include "biz/chat/bf_biz_chat_stream_msg.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <stdio.h>
#include <string.h>

/* ========================================================================== */
/* 对话轮次执行器表（挂接 B2 pfOnDispatch -> ACP 真实流式推理 -> 落库回写）    */
/* ========================================================================== */

typedef struct bf_acp_lookup_ctx
{
  uint32 u32MgrEpoch;
  uint32 u32RunnerIdx;
  uint64 u64RunSeq;
  bool_t bSendImmediately;
} bf_acp_lookup_ctx_st;

typedef struct bf_acp_finish_ctx
{
  uint32 u32MgrEpoch;
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64StartedAtMs;
  int64 i64MsgID;
  int64 i64ConvSeq;
  bool_t bIsError;
  bool_t bIsCancelled;
  char acErrCode[64], acErrMsg[256], acDeviceID[64];
  char acTurnUID[128], acBotUID[64], acConvUID[64];
} bf_acp_finish_ctx_st;

extern void bf_acp__emit_terminal_ev_uids(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                          dm_in int64 i64TurnID, dm_in int64 i64MsgID,
                                          dm_in int64 i64ConvSeq, dm_in const char *pcKind,
                                          dm_in int64 i64ElapsedMs, dm_in const char *pcErrCode,
                                          dm_in const char *pcErrMsg, dm_in const char *pcTurnUID,
                                          dm_in const char *pcBotUID, dm_in const char *pcConvUID);

bf_acp_turn_runner_st g_astAcpRunners[BF_ACP_SLOT_MAX];
static uint64 g_u64AcpRunSeq = 1u;

static void bf_acp__runner_launch(dm_io bf_acp_turn_runner_st *pstRun);
static void bf_acp__runner_send_prompt(dm_io bf_acp_turn_runner_st *pstRun);
static uint32 bf_acp__runner_index(dm_in const bf_acp_turn_runner_st *pstRun);

static bool_t bf_acp__dir_exists(dm_in const char *pcDir)
{
  dm_fs_st stFs;
  bool_t bOk = DM_FALSE;

  if ((NULL == pcDir) || ('\0' == pcDir[0]))
  {
    return DM_FALSE;
  }
  memset(&stFs, 0, sizeof(stFs));
  if (0 == dm_fs_stat(NULL, &stFs, pcDir, NULL))
  {
    uint64 u64Mode = (uint64)dm_fs_get_statbuf(&stFs)->st_mode;
    if (0040000u == (u64Mode & 0170000u))
    {
      bOk = DM_TRUE;
    }
  }
  dm_fs_req_cleanup(&stFs);
  return bOk;
}

static void bf_acp__resolve_fallback_cwd(dm_out char *pcOut, dm_in size_t uCap)
{
  char acTmp[512];
  size_t uLen = sizeof(acTmp);

  memset(acTmp, 0, sizeof(acTmp));
  if ((0 == dm_os_tmpdir(acTmp, &uLen)) && ('\0' != acTmp[0]) &&
      (DM_TRUE == bf_acp__dir_exists(acTmp)))
  {
    bf_acp__copy_str(pcOut, uCap, acTmp);
    return;
  }
  if (DM_TRUE == bf_acp__dir_exists("/tmp"))
  {
    bf_acp__copy_str(pcOut, uCap, "/tmp");
    return;
  }
  bf_acp__copy_str(pcOut, uCap, ".");
}

void bf_acp__runner_clear(dm_io bf_acp_turn_runner_st *pstRun)
{
  if (NULL == pstRun)
    return;
  bf_acp__steer_flush_and_clear_tail(pstRun);
  bf_acp__stream_persist_reset_runner(pstRun);
  bf_acp__rstream_stop_timer(pstRun);
  if (NULL != pstRun->pcRecoveryCtx)
    dm_free_tag(pstRun->pcRecoveryCtx);
  if (NULL != pstRun->pcPrompt)
    dm_free_tag(pstRun->pcPrompt);
  if (NULL != pstRun->pcDedupAttachJson)
    dm_free_tag(pstRun->pcDedupAttachJson);
  if (NULL != pstRun->pcReplyBuf)
    dm_free_tag(pstRun->pcReplyBuf);
  if (NULL != pstRun->pcStreamBuf)
    dm_free_tag(pstRun->pcStreamBuf);
  if (NULL != pstRun->pcGlobalMem)
    dm_free_tag(pstRun->pcGlobalMem);
  if (NULL != pstRun->pcBotMem)
    dm_free_tag(pstRun->pcBotMem);
  bf_acp__stream_state_on_runner_clear(pstRun);
  memset(pstRun, 0, sizeof(*pstRun));
}

static uint32 bf_acp__runner_index(dm_in const bf_acp_turn_runner_st *pstRun)
{
  if ((NULL == pstRun) || (pstRun < g_astAcpRunners) ||
      (pstRun >= (g_astAcpRunners + BF_ACP_SLOT_MAX)))
    return BF_ACP_SLOT_MAX;
  return (uint32)(pstRun - g_astAcpRunners);
}

static bf_acp_turn_runner_st *bf_acp__runner_from_ctx(dm_io bf_acp_lookup_ctx_st *pstCtx,
                                                      dm_out bool_t *pbSendImmediateOut)
{
  bf_acp_turn_runner_st *pstRun = NULL;

  if (NULL != pbSendImmediateOut)
    *pbSendImmediateOut = (NULL != pstCtx) ? pstCtx->bSendImmediately : DM_FALSE;
  if (NULL == pstCtx)
    return NULL;
  if ((DM_TRUE == g_stAcpMgr.bInited) && (pstCtx->u32MgrEpoch == g_stAcpMgr.u32MgrEpoch) &&
      (pstCtx->u32RunnerIdx < BF_ACP_SLOT_MAX))
  {
    bf_acp_turn_runner_st *pstCand = &g_astAcpRunners[pstCtx->u32RunnerIdx];
    if ((DM_TRUE == pstCand->bUsed) && (DM_FALSE == pstCand->bFinished) &&
        (pstCand->u64RunSeq == pstCtx->u64RunSeq))
      pstRun = pstCand;
  }
  dm_free_tag(pstCtx);
  return pstRun;
}

static bf_acp_lookup_ctx_st *bf_acp__runner_alloc_ctx(dm_in const bf_acp_turn_runner_st *pstRun,
                                                      dm_in bool_t bSendImmediately)
{
  bf_acp_lookup_ctx_st *pstCtx = NULL;
  uint32 u32Idx = bf_acp__runner_index(pstRun);

  if (u32Idx >= BF_ACP_SLOT_MAX)
    return NULL;
  pstCtx = (bf_acp_lookup_ctx_st *)dm_calloc_tag(1u, sizeof(*pstCtx), DM_MEM_TAG_SCENARIO);
  if (NULL == pstCtx)
    return NULL;
  pstCtx->u32MgrEpoch = g_stAcpMgr.u32MgrEpoch;
  pstCtx->u32RunnerIdx = u32Idx;
  pstCtx->u64RunSeq = pstRun->u64RunSeq;
  pstCtx->bSendImmediately = bSendImmediately;
  return pstCtx;
}

static void bf_acp__runners_reset_all(void)
{
  uint32 u32I = 0u;
  bf_acp__steer_reset_all();
  bf_acp_handoff_reset_all();
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
    bf_acp__runner_clear(&g_astAcpRunners[u32I]);
}

void bf_acp__runners_init(void)
{
  bf_acp__runners_reset_all();
}

void bf_acp__runners_fini(void)
{
  bf_acp__runners_reset_all();
  bf_acp__presence_timer_stop();
}

bf_acp_turn_runner_st *bf_acp__runner_find_by_slot(dm_in uint32 u32SlotID)
{
  uint32 u32I = 0u;
  if (0u == u32SlotID)
    return NULL;
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    if ((DM_TRUE == pstR->bUsed) && (DM_FALSE == pstR->bFinished) && (pstR->u32SlotID == u32SlotID))
      return pstR;
  }
  return NULL;
}

bf_acp_turn_runner_st *bf_acp__runner_alloc_implicit_async(dm_io bf_acp_slot_st *pstSlot)
{
  uint32 u32I = 0u;
  bf_acp_turn_runner_st *pstRun = NULL;

  if (NULL == pstSlot)
    return NULL;
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    if (DM_TRUE != g_astAcpRunners[u32I].bUsed)
    {
      pstRun = &g_astAcpRunners[u32I];
      break;
    }
  }
  if (NULL == pstRun)
    return NULL;
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->bIsImplicitAsync = DM_TRUE;
  pstRun->bPromptSent = DM_TRUE;
  pstRun->u64RunSeq = g_u64AcpRunSeq++;
  bf_acp__runner_bind_slot(pstRun, pstSlot->u32SlotID);
  pstRun->i64ProjID = pstSlot->i64ProjID;
  pstRun->i64BotID = pstSlot->i64BotID;
  pstRun->i64ConvID = (pstSlot->i64LastAsyncOriginConvID > 0) ? pstSlot->i64LastAsyncOriginConvID
                                                              : pstSlot->i64ConvID;
  pstRun->i64StartedAtMs = bf_now_utc_ms();
  pstRun->u64LastProgressMonoMs = (uint64)bf_now_mono_ms();
  bf_acp__copy_str(pstRun->acDeviceID, sizeof(pstRun->acDeviceID), pstSlot->acDeviceID);
  bf_acp__copy_str(pstRun->acVendor, sizeof(pstRun->acVendor), pstSlot->acVendor);
  bf_acp__stream_state_on_runner_start(pstRun);
  return pstRun;
}

static bf_dfx_ctx_st bf_acp__dfx_run(dm_in const char *pcOp,
                                     dm_in const bf_acp_turn_runner_st *pstR, dm_in int32 i32Rc)
{
  bf_dfx_ctx_st st = {
      pcOp, pstR->i64ConvID, pstR->i64BotID, pstR->i64TurnID, pstR->u32SlotID, i32Rc, 0};
  return st;
}

static void bf_acp__on_turn_finish_done(dm_in int iRc, dm_in int64 i64MsgID,
                                        dm_in const char *pcUid, dm_io void *pvUser)
{
  bf_acp_finish_ctx_st *pstC = (bf_acp_finish_ctx_st *)pvUser;
  int64 i64Now = bf_now_utc_ms();
  int64 i64Elapsed = 0;

  (void)pcUid;
  if (NULL == pstC)
    return;
  if (DM_OK != iRc)
  {
    bf_dfx_ctx_st stDfx = {
        "TURN_FINISH_PERSIST_FAIL", pstC->i64ConvID, pstC->i64BotID, pstC->i64TurnID, 0u, iRc, 0};
    BF_DFX_ERROR(&stDfx, "err=%s", bf_errno_name(iRc));
  }
  i64Elapsed = ((pstC->i64StartedAtMs > 0) && (i64Now >= pstC->i64StartedAtMs))
                   ? (i64Now - pstC->i64StartedAtMs)
                   : 0;
  if ((DM_TRUE == g_stAcpMgr.bInited) && (pstC->u32MgrEpoch == g_stAcpMgr.u32MgrEpoch))
  {
    const char *pcKind = (DM_TRUE == pstC->bIsCancelled)
                             ? "cancelled"
                             : ((DM_TRUE == pstC->bIsError) ? "error" : "done");
    const char *pcErrCode = pstC->acErrCode;
    const char *pcErrMsg = pstC->acErrMsg;
    char acPersistErr[128];

    if ((DM_FALSE == pstC->bIsError) && (DM_OK != iRc))
    {
      pcKind = "error";
      pcErrCode = "persist_error";
      (void)snprintf(acPersistErr, sizeof(acPersistErr), "failed to persist turn reply (%s, rc=%d)",
                     bf_errno_name(iRc), iRc);
      pcErrMsg = acPersistErr;
    }
    if ((DM_TRUE == pstC->bIsError) || (DM_OK != iRc))
    {
      /* QA-W1-01: DM_OK 时 B2 bf_chat__turn_finish_done 已发出常规 turn.finish；
       * 落库失败或 BF-620 结构化致命码（timeline 无法识别）时补发携带真实 error_code 的
       * acp.terminal。 */
      if ((DM_OK != iRc) ||
          ((NULL != pcErrCode) && ((0 == strcmp(pcErrCode, "TURN_SILENCE_TIMEOUT")) ||
                                   (0 == strcmp(pcErrCode, "QUOTA_EXHAUSTED")) ||
                                   (0 == strcmp(pcErrCode, "RATE_LIMIT_HARD")))))
      {
        bf_acp__emit_terminal_ev_uids(pstC->i64ConvID, pstC->i64BotID, pstC->i64TurnID,
                                      (i64MsgID > 0) ? i64MsgID : pstC->i64MsgID, pstC->i64ConvSeq,
                                      pcKind, i64Elapsed, pcErrCode, pcErrMsg, pstC->acTurnUID,
                                      pstC->acBotUID, pstC->acConvUID);
      }
      bf_acp__presence_set_error(pstC->i64BotID, pcErrMsg);
    }
    else
    {
      bf_push_presence_st stCurPres;
      memset(&stCurPres, 0, sizeof(stCurPres));
      if (!((DM_OK == push_presence_get(pstC->i64BotID, &stCurPres)) &&
            (BF_BOT_ST_WAITING_USER == stCurPres.eState) &&
            (stCurPres.i64ActiveTurnID != pstC->i64TurnID)))
      {
        bf_acp__presence_set(pstC->i64BotID, 0, 0, "", BF_BOT_ST_IDLE);
      }
    }
    (void)bf_chat_handoff_on_turn_idle(pstC->i64BotID, pstC->i64ConvID);
    if (NULL != g_stAcpMgr.stHooks.pfOnBotTurnIdle)
      g_stAcpMgr.stHooks.pfOnBotTurnIdle(pstC->i64BotID, g_stAcpMgr.stHooks.pvUser);
    bf_acp__preempt_maybe_resume_after_human(pstC->i64BotID, pstC->i64ConvID, pcKind);
  }
  dm_free_tag(pstC);
}

static const char *bf_acp__runner_abort_reason(dm_in const bf_acp_slot_st *pstSlot,
                                               dm_in bool_t bIsError, dm_in bool_t bIsCancelled,
                                               dm_in const char *pcErrCode)
{
  if (DM_TRUE == bIsCancelled)
  {
    return ((NULL != pstSlot) && (DM_TRUE == pstSlot->bLastCancelWasPreempt)) ? "preempt_human"
                                                                              : "user_stop";
  }
  if (DM_TRUE == bIsError)
  {
    if ((NULL != pcErrCode) && (0 == strcmp(pcErrCode, "TURN_SILENCE_TIMEOUT")))
      return "silence_timeout";
    if ((NULL != pcErrCode) &&
        ((0 == strcmp(pcErrCode, "DISCONNECTED")) || (0 == strcmp(pcErrCode, "PEER_OFFLINE"))))
      return "network_error";
    return "exec_crash";
  }
  return "";
}

static void bf_acp__runner_inject_abort_reason(dm_in const char *pcUsageIn,
                                               dm_in const char *pcAbortReason, dm_out char *pcOut,
                                               dm_in size_t uCap)
{
  const char *pcSrc = ((NULL != pcUsageIn) && ('\0' != pcUsageIn[0])) ? pcUsageIn : "{}";
  size_t uLen = strlen(pcSrc);
  if ((NULL == pcAbortReason) || ('\0' == pcAbortReason[0]) ||
      (NULL != strstr(pcSrc, "abort_reason")))
  {
    bf_acp__copy_str(pcOut, uCap, pcSrc);
    return;
  }
  if ((uLen >= 2u) && ('{' == pcSrc[0]) && ('}' == pcSrc[uLen - 1u]))
  {
    if (2u == uLen)
      (void)snprintf(pcOut, uCap, "{\"abort_reason\":\"%s\"}", pcAbortReason);
    else
      (void)snprintf(pcOut, uCap, "%.*s,\"abort_reason\":\"%s\"}", (int)(uLen - 1u), pcSrc,
                     pcAbortReason);
    return;
  }
  (void)snprintf(pcOut, uCap, "{\"abort_reason\":\"%s\"}", pcAbortReason);
}

void bf_acp__runner_finish_ex(dm_io bf_acp_turn_runner_st *pstRun, dm_in bool_t bIsError,
                              dm_in bool_t bIsCancelled, dm_in const char *pcErrMsg,
                              dm_in const char *pcUsageJson)
{
  int64 i64TurnID, i64ConvID, i64BotID, i64ProjID, i64OriginTurnID, i64OriginConvID, i64OriginBotID;
  int64 i64StartedAtMs, i64ThinkingMs = 0, i64StreamMsgID = 0, i64StreamSeq = 0;
  uint32 u32SlotID;
  char acOriginDev[64], acDevID[64], acVendor[32], acErrCode[64], acUsageBuf[896];
  char acTurnUID[128], acBotUID[64], acConvUID[64];
  char *pcReply = NULL, *pcThinking = NULL, *pcBlocksJson = NULL;
  size_t uBlocksLen = 0u;
  bf_acp_slot_st *pstSlot = NULL;
  const char *pcAbortReason = NULL;
  const char *pcStatus =
      (DM_TRUE == bIsCancelled) ? "aborted" : ((DM_TRUE == bIsError) ? "error" : "done");

  if ((NULL == pstRun) || (DM_TRUE != pstRun->bUsed) || (DM_TRUE == pstRun->bFinished))
    return;
  pstRun->bFinished = DM_TRUE;
  bf_acp__steer_flush_and_clear_tail(pstRun);
  u32SlotID = pstRun->u32SlotID;
  pstSlot = (u32SlotID > 0u) ? bf_acp__slot_by_id(u32SlotID) : NULL;
  if ((NULL != pstSlot) && (NULL != pstSlot->pcThinkingBuf) && (pstSlot->uThinkingLen > 0u))
  {
    size_t uTLen = 0u, uTCap = 0u;
    (void)bf_acp__sb_append(&pcThinking, &uTLen, &uTCap, pstSlot->pcThinkingBuf,
                            pstSlot->uThinkingLen);
    i64ThinkingMs = pstSlot->i64ThinkingMs;
  }
  i64TurnID = pstRun->i64TurnID;
  i64ConvID = pstRun->i64ConvID;
  i64BotID = pstRun->i64BotID;
  i64ProjID = pstRun->i64ProjID;
  i64OriginTurnID = pstRun->i64OriginTurnID;
  i64OriginConvID = pstRun->i64OriginConvID;
  i64OriginBotID = pstRun->i64OriginBotID;
  i64StartedAtMs = pstRun->i64StartedAtMs;
  i64StreamMsgID = pstRun->i64StreamingMsgID;
  i64StreamSeq = pstRun->i64StreamingConvSeq;
  bf_acp__copy_str(acOriginDev, sizeof(acOriginDev), pstRun->acOriginDeviceID);
  bf_acp__copy_str(acDevID, sizeof(acDevID), pstRun->acDeviceID);
  bf_acp__copy_str(acVendor, sizeof(acVendor), pstRun->acVendor);
  bf_acp__copy_str(acTurnUID, sizeof(acTurnUID), pstRun->acTurnUID);
  bf_acp__copy_str(acBotUID, sizeof(acBotUID), pstRun->acBotUID);
  bf_acp__copy_str(acConvUID, sizeof(acConvUID), pstRun->acConvUID);
  bf_acp__rstream_flush(pstRun);
  (void)bf_acp__stream_state_format_blocks_json(pstRun, &pcBlocksJson, &uBlocksLen);
  (void)uBlocksLen;
  pcReply = bf_acp__runner_build_reply_text(pstRun, bIsError, bIsCancelled, pcErrMsg, acOriginDev,
                                            acErrCode);
  pcAbortReason = bf_acp__runner_abort_reason(pstSlot, bIsError, bIsCancelled, acErrCode);
  bf_acp__runner_inject_abort_reason(pcUsageJson, pcAbortReason, acUsageBuf, sizeof(acUsageBuf));
  if (DM_TRUE == bIsError)
  {
    bf_dfx_ctx_st stDfx = {"RUNNER_FINISH", i64ConvID, i64BotID, i64TurnID, u32SlotID, 0, 0};
    BF_DFX_ERROR(&stDfx, "status=%s err=%s", pcStatus, acErrCode);
  }
  else if (DM_TRUE == bIsCancelled)
  {
    bf_dfx_ctx_st stDfx = {"RUNNER_FINISH", i64ConvID, i64BotID, i64TurnID, u32SlotID, 0, 0};
    BF_DFX_WARN(&stDfx, "status=%s reason=%s", pcStatus, pcAbortReason);
  }
  bf_acp__runner_clear(pstRun);
  if ((DM_TRUE == bIsError) || (DM_TRUE == bIsCancelled))
  {
    const char *pcReason = (DM_TRUE == bIsCancelled) ? "turn_cancelled" : "turn_failed";
    if (u32SlotID > 0u)
      bf_acp__perm_waits_cancel_slot(u32SlotID, pcReason);
    if ((i64TurnID > 0) || (i64BotID > 0))
      (void)gate_todo_cancel_by_turn(i64TurnID, i64BotID, pcReason);
  }
  if ('\0' != acOriginDev[0])
  {
    bf_acp__watchdog_emit_remote_finish(acOriginDev, i64OriginTurnID, i64OriginConvID,
                                        i64OriginBotID, acDevID, acVendor, pcStatus, pcReply,
                                        pcThinking, i64ThinkingMs, acUsageBuf, pcErrMsg);
    if (DM_TRUE == bIsError)
      bf_acp__presence_set_error(i64BotID, pcErrMsg);
    else
      bf_acp__presence_set(i64BotID, 0, 0, "", BF_BOT_ST_IDLE);
    (void)bf_chat_handoff_on_turn_idle(i64BotID, i64ConvID);
    if (NULL != g_stAcpMgr.stHooks.pfOnBotTurnIdle)
      g_stAcpMgr.stHooks.pfOnBotTurnIdle(i64BotID, g_stAcpMgr.stHooks.pvUser);
  }
  else if (DM_TRUE == g_stAcpMgr.bInited)
  {
    bool_t bSubmitted = DM_FALSE;
    bf_acp__watchdog_on_turn_finished(i64ProjID, i64BotID, i64TurnID, acDevID, acVendor, bIsError,
                                      bIsCancelled, pcErrMsg);
    bf_acp_finish_ctx_st *pstFin =
        (bf_acp_finish_ctx_st *)dm_calloc_tag(1u, sizeof(*pstFin), DM_MEM_TAG_SCENARIO);
    if (NULL != pstFin)
    {
      pstFin->u32MgrEpoch = g_stAcpMgr.u32MgrEpoch;
      pstFin->i64TurnID = i64TurnID;
      pstFin->i64ConvID = i64ConvID;
      pstFin->i64BotID = i64BotID;
      pstFin->i64StartedAtMs = i64StartedAtMs;
      pstFin->i64MsgID = i64StreamMsgID;
      pstFin->i64ConvSeq = i64StreamSeq;
      pstFin->bIsError = bIsError;
      pstFin->bIsCancelled = bIsCancelled;
      bf_acp__copy_str(pstFin->acErrCode, sizeof(pstFin->acErrCode), acErrCode);
      bf_acp__copy_str(pstFin->acErrMsg, sizeof(pstFin->acErrMsg),
                       (NULL != pcErrMsg) ? pcErrMsg : "");
      bf_acp__copy_str(pstFin->acDeviceID, sizeof(pstFin->acDeviceID), acDevID);
      bf_acp__copy_str(pstFin->acTurnUID, sizeof(pstFin->acTurnUID), acTurnUID);
      bf_acp__copy_str(pstFin->acBotUID, sizeof(pstFin->acBotUID), acBotUID);
      bf_acp__copy_str(pstFin->acConvUID, sizeof(pstFin->acConvUID), acConvUID);
      bf_acp_turn_finish_req_st stFReq = {.i64TurnID = i64TurnID,
                                          .i64ConvID = i64ConvID,
                                          .i64BotID = i64BotID,
                                          .pcReplyText = (NULL != pcReply) ? pcReply : "",
                                          .pcThinkingText = (NULL != pcThinking) ? pcThinking : "",
                                          .i64ThinkingMs = i64ThinkingMs,
                                          .pcBlocksJson =
                                              (NULL != pcBlocksJson) ? pcBlocksJson : "[]",
                                          .pcUsageJson = acUsageBuf,
                                          .pcStatus = pcStatus,
                                          .pcErrorCode = acErrCode,
                                          .pcErrorMessage = (NULL != pcErrMsg) ? pcErrMsg : ""};
      if (DM_OK == bf_acp__stream_state_submit_finish(&stFReq, bf_acp__on_turn_finish_done, pstFin))
        bSubmitted = DM_TRUE;
      else
        dm_free_tag(pstFin);
    }
    if (DM_FALSE == bSubmitted)
    {
      int64 i64Now = bf_now_utc_ms();
      bf_acp__emit_terminal_ev_uids(i64ConvID, i64BotID, i64TurnID, i64StreamMsgID, i64StreamSeq,
                                    (DM_TRUE == bIsCancelled) ? "cancelled" : "error",
                                    (i64Now >= i64StartedAtMs) ? (i64Now - i64StartedAtMs) : 0,
                                    (DM_TRUE == bIsCancelled) ? pcAbortReason : acErrCode, pcErrMsg,
                                    acTurnUID, acBotUID, acConvUID);
      if (DM_TRUE == bIsError)
        bf_acp__presence_set_error(i64BotID, pcErrMsg);
      else
        bf_acp__presence_set(i64BotID, 0, 0, "", BF_BOT_ST_IDLE);
    }
  }
  if (NULL != pcReply)
    dm_free_tag(pcReply);
  if (NULL != pcThinking)
    dm_free_tag(pcThinking);
  if (NULL != pcBlocksJson)
    dm_free_tag(pcBlocksJson);
}

void bf_acp__runner_finish(dm_io bf_acp_turn_runner_st *pstRun, dm_in bool_t bIsError,
                           dm_in const char *pcErrMsg, dm_in const char *pcUsageJson)
{
  bf_acp__runner_finish_ex(pstRun, bIsError, DM_FALSE, pcErrMsg, pcUsageJson);
}

/* ========================================================================== */
/* 切会话 session/load 恢复 + SQLite 历史摘要重建上下文 + 崩溃灾难自愈         */
/* ========================================================================== */

static void bf_acp__runner_continue_after_ctx(dm_io bf_acp_turn_runner_st *pstRun,
                                              dm_in bool_t bSendNow)
{
  if (DM_TRUE == bSendNow)
    bf_acp__runner_send_prompt(pstRun);
  else
    bf_acp__runner_launch(pstRun);
}

static void bf_acp__on_recovery_ctx_got(dm_in int iRc, dm_in const char *pcContext,
                                        dm_in size_t uLen, dm_io void *pvUser)
{
  bool_t bSendNow = DM_FALSE;
  bf_acp_turn_runner_st *pstRun =
      bf_acp__runner_from_ctx((bf_acp_lookup_ctx_st *)pvUser, &bSendNow);

  if (NULL == pstRun)
    return;
  pstRun->bRecoveryCtxFetched = DM_TRUE;
  if ((DM_OK == iRc) && (NULL != pcContext) && (uLen > 0u))
  {
    if (NULL != pstRun->pcRecoveryCtx)
    {
      dm_free_tag(pstRun->pcRecoveryCtx);
      pstRun->pcRecoveryCtx = NULL;
      pstRun->uRecoveryCtxLen = 0u;
    }
    pstRun->pcRecoveryCtx = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL != pstRun->pcRecoveryCtx)
    {
      memcpy(pstRun->pcRecoveryCtx, pcContext, uLen);
      pstRun->pcRecoveryCtx[uLen] = '\0';
      pstRun->uRecoveryCtxLen = uLen;
    }
  }
  bf_acp__runner_continue_after_ctx(pstRun, bSendNow);
}

static void bf_acp__runner_fetch_recovery_ctx(dm_io bf_acp_turn_runner_st *pstRun,
                                              dm_in bool_t bSendNow)
{
  bf_acp_lookup_ctx_st *pstCtx = NULL;

  if ((NULL == pstRun) || (pstRun->i64ConvID <= 0) || (DM_TRUE == pstRun->bRecoveryCtxFetched))
  {
    bf_acp__runner_continue_after_ctx(pstRun, bSendNow);
    return;
  }
  pstCtx = bf_acp__runner_alloc_ctx(pstRun, bSendNow);
  if (NULL != pstCtx)
  {
    if (DM_OK == bf_chat_build_recovery_context(pstRun->i64ConvID, pstRun->i64BotID, 12u, 2560u,
                                                bf_acp__on_recovery_ctx_got, pstCtx))
      return;
    dm_free_tag(pstCtx);
  }
  pstRun->bRecoveryCtxFetched = DM_TRUE;
  bf_acp__runner_continue_after_ctx(pstRun, bSendNow);
}

static void bf_acp__on_handoff_prefetch_done(dm_in int iRc, dm_io void *pvUser)
{
  bool_t bNeedRec = DM_FALSE;
  bf_acp_turn_runner_st *pstRun =
      bf_acp__runner_from_ctx((bf_acp_lookup_ctx_st *)pvUser, &bNeedRec);
  if (NULL == pstRun)
    return;
  pstRun->bPersistedHandoffChecked = DM_TRUE;
  if (DM_OK == iRc)
  {
    pstRun->bRecoveryCtxFetched = DM_TRUE;
    bf_acp__runner_launch(pstRun);
    return;
  }
  if (DM_TRUE == bNeedRec)
    bf_acp__runner_fetch_recovery_ctx(pstRun, DM_FALSE);
  else
    bf_acp__runner_launch(pstRun);
}

static void bf_acp__on_sess_ref_got(dm_in int iRc, dm_in bool_t bFound,
                                    dm_in const bf_chat_session_ref_st *pstSess, dm_io void *pvUser)
{
  bf_acp_turn_runner_st *pstRun = bf_acp__runner_from_ctx((bf_acp_lookup_ctx_st *)pvUser, NULL);
  bf_acp_vendor_caps_st stVCaps;
  bool_t bNeedRec = DM_FALSE;

  if (NULL == pstRun)
    return;
  memset(&stVCaps, 0, sizeof(stVCaps));
  (void)bf_acp_vendor_mux_caps_get(pstRun->acVendor, &stVCaps);

  if ((DM_OK == iRc) && (DM_TRUE == bFound) && (NULL != pstSess) &&
      ('\0' != pstSess->acNativeSessID[0]))
  {
    /* BF-539: cwd_norm 变更强制失效旧 native_sess_id 并开 0 历史新会话（落盘新 cwd_norm） */
    if (('\0' != pstSess->acCwdNorm[0]) && ('\0' != pstRun->acCwd[0]) &&
        (DM_FALSE == bf_acp__cwd_matches(pstSess->acCwdNorm, pstRun->acCwd)))
    {
      pstRun->acResumeSessID[0] = '\0';
      pstRun->bRecoveryCtxFetched = DM_TRUE;
      pstRun->bPersistedHandoffChecked = DM_TRUE;
      bf_acp__runner_launch(pstRun);
      return;
    }
    if ((DM_TRUE == stVCaps.bSupportsSessionLoad) && (pstSess->bSkipPerms == pstRun->bSkipPerms))
    {
      bf_acp__copy_str(pstRun->acResumeSessID, sizeof(pstRun->acResumeSessID),
                       pstSess->acNativeSessID);
      bf_acp__runner_launch(pstRun);
      return;
    }
    pstRun->acResumeSessID[0] = '\0';
    bNeedRec = DM_TRUE;
  }
  else if (DM_FALSE == stVCaps.bSupportsSessionLoad)
    bNeedRec = DM_TRUE;

  if ((DM_FALSE == pstRun->bPersistedHandoffChecked) && (pstRun->i64BotID > 0) &&
      (pstRun->i64ConvID > 0))
  {
    bf_acp_lookup_ctx_st *pstPre = bf_acp__runner_alloc_ctx(pstRun, bNeedRec);
    if (NULL != pstPre)
    {
      if (DM_OK == bf_acp_handoff_prefetch_for_runner(pstRun->i64BotID, pstRun->i64ConvID,
                                                      bf_acp__on_handoff_prefetch_done, pstPre))
        return;
      dm_free_tag(pstPre);
    }
  }
  if (DM_TRUE == bNeedRec)
    bf_acp__runner_fetch_recovery_ctx(pstRun, DM_FALSE);
  else
    bf_acp__runner_launch(pstRun);
}

static void bf_acp__on_mem_snap_got(dm_in int iRc, dm_in const bf_chat_memory_snapshot_st *pstSnap,
                                    dm_io void *pvUser)
{
  bf_acp_turn_runner_st *pstRun = bf_acp__runner_from_ctx((bf_acp_lookup_ctx_st *)pvUser, NULL);

  if (NULL == pstRun)
    return;
  pstRun->bMemSnapFetched = DM_TRUE;
  if ((DM_OK == iRc) && (NULL != pstSnap))
  {
    pstRun->i64GlobalMemUpdatedMs = pstSnap->i64GlobalUpdatedMs;
    pstRun->i64BotMemUpdatedMs = pstSnap->i64BotUpdatedMs;
    if ((NULL != pstSnap->pcGlobalContent) && ('\0' != pstSnap->pcGlobalContent[0]))
    {
      size_t uL = strlen(pstSnap->pcGlobalContent);
      pstRun->pcGlobalMem = (char *)dm_malloc_tag(uL + 1u, DM_MEM_TAG_SCENARIO);
      if (NULL != pstRun->pcGlobalMem)
        memcpy(pstRun->pcGlobalMem, pstSnap->pcGlobalContent, uL + 1u);
    }
    if ((NULL != pstSnap->pcBotContent) && ('\0' != pstSnap->pcBotContent[0]))
    {
      size_t uL = strlen(pstSnap->pcBotContent);
      pstRun->pcBotMem = (char *)dm_malloc_tag(uL + 1u, DM_MEM_TAG_SCENARIO);
      if (NULL != pstRun->pcBotMem)
        memcpy(pstRun->pcBotMem, pstSnap->pcBotContent, uL + 1u);
    }
  }
  bf_acp__runner_prepare_session(pstRun);
}

void bf_acp__runner_prepare_session(dm_io bf_acp_turn_runner_st *pstRun)
{
  bf_acp_lookup_ctx_st *pstCtx = NULL;

  if (NULL == pstRun)
    return;
  if ((DM_FALSE == pstRun->bMemSnapFetched) && (pstRun->i64ProjID > 0) && (pstRun->i64BotID > 0))
  {
    bf_acp_lookup_ctx_st *pstMemCtx = bf_acp__runner_alloc_ctx(pstRun, DM_FALSE);
    if (NULL != pstMemCtx)
    {
      if (DM_OK == bf_chat_memory_snapshot_get(pstRun->i64ProjID, pstRun->i64BotID,
                                               bf_acp__on_mem_snap_got, pstMemCtx))
        return;
      dm_free_tag(pstMemCtx);
    }
    pstRun->bMemSnapFetched = DM_TRUE;
  }
  /* BF-371: 同 Bot 若有正在 cancel 落停中的旧槽位，严禁抢发 session/load + prompt 撞 being
   * cancelled */
  if (DM_TRUE == bf_acp__has_cancelling_slot(pstRun->i64BotID, 0, NULL))
  {
    pstRun->bWaitCancelSettle = DM_TRUE;
    bf_acp__runner_emit_phase(pstRun, "connecting");
    return;
  }
  pstRun->bWaitCancelSettle = DM_FALSE;
  if (DM_TRUE == bf_acp__has_live_bot_slot(pstRun))
  {
    bf_acp__runner_launch(pstRun);
    return;
  }
  if ((pstRun->i64BotID > 0) && (pstRun->i64ConvID > 0) && ('\0' != pstRun->acVendor[0]))
  {
    pstCtx = bf_acp__runner_alloc_ctx(pstRun, DM_FALSE);
    if (NULL != pstCtx)
    {
      if (DM_OK == bf_chat_session_find(pstRun->i64BotID, pstRun->i64ConvID, pstRun->acDeviceID,
                                        pstRun->acVendor, bf_acp__on_sess_ref_got, pstCtx))
        return;
      dm_free_tag(pstCtx);
    }
  }
  bf_acp__runner_launch(pstRun);
}

bool_t bf_acp__is_dead_pipe_rc(dm_in int iRc)
{
  switch (iRc)
  {
  case BF_PROC_E_GONE:
  case BF_PROC_E_STOPPING:
  case DM_IO:
  case DM_EOF:
  case DM_EPIPE:
  case DM_ECONNRESET:
  case DM_LINK_ERR_STATE:
    return DM_TRUE;
  default:
    return DM_FALSE;
  }
}

static void bf_acp__runner_handle_prompt_busy(dm_io bf_acp_turn_runner_st *pstRun, dm_in int iRc)
{
  const bf_acp_slot_st *pstS = bf_acp__slot_by_id(pstRun->u32SlotID);
  char acErr[160];

  if ((NULL != pstS) && ((BF_ACP_ST_READY != pstS->eState) || (pstS->u32ActiveTurns > 0u) ||
                         (DM_TRUE == pstS->bCancellingTurn)))
  {
    pstRun->bPromptSent = DM_FALSE;
    if (0 == pstRun->i64BusyDeferSinceMonoMs)
      pstRun->i64BusyDeferSinceMonoMs = (int64)(uint64)bf_now_mono_ms();
    if (pstRun->u8BusyDeferRetries < 255u)
      pstRun->u8BusyDeferRetries++;
    {
      static bf_dfx_rl_bucket_st s_stBusyDeferRlBkt;
      bf_dfx_ctx_st stDfx = bf_acp__dfx_run("SEND_PROMPT_BUSY_DEFER", pstRun, iRc);
      BF_DFX_WARN_RL(&s_stBusyDeferRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                     "state=%d active=%u cancelling=%d retries=%u", (int)pstS->eState,
                     (unsigned)pstS->u32ActiveTurns, (int)pstS->bCancellingTurn,
                     (unsigned)pstRun->u8BusyDeferRetries);
    }
    if (DM_TRUE == pstS->bCancellingTurn)
      pstRun->bWaitCancelSettle = DM_TRUE;
    bf_acp__presence_timer_sync();
    bf_acp__runner_emit_phase(pstRun, "connecting");
    return;
  }
  (void)snprintf(acErr, sizeof(acErr), "failed to send ACP prompt (%s, rc=%d)", bf_errno_name(iRc),
                 iRc);
  {
    bf_dfx_ctx_st stDfx = bf_acp__dfx_run("SEND_PROMPT_BUSY_IDLE", pstRun, iRc);
    BF_DFX_ERROR(&stDfx, "err=%s state=%d active=%u cancelling=%d", bf_errno_name(iRc),
                 (NULL != pstS) ? (int)pstS->eState : -1,
                 (NULL != pstS) ? (unsigned)pstS->u32ActiveTurns : 0u,
                 (NULL != pstS) ? (int)pstS->bCancellingTurn : 0);
  }
  bf_acp__runner_finish(pstRun, DM_TRUE, acErr, NULL);
}

static void bf_acp__runner_send_prompt(dm_io bf_acp_turn_runner_st *pstRun)
{
  bf_acp_prompt_req_st stReq;
  bf_acp_attach_item_st *pastAtts = NULL;
  char *pcMerged = NULL;
  size_t uMLen = 0u;
  size_t uMCap = 0u;
  const char *pcUsePrompt = NULL;
  uint32 u32AttCnt = 0u;
  int iRc = DM_OK;

  if ((NULL == pstRun) || (DM_TRUE != pstRun->bUsed) || (DM_TRUE == pstRun->bFinished) ||
      (DM_TRUE == pstRun->bPromptSent))
    return;
  if ((NULL != pstRun->pcDedupAttachJson) && (pstRun->uDedupAttachLen > 2u))
  {
    pastAtts = (bf_acp_attach_item_st *)dm_calloc_tag(BF_ACP_ATTACH_MAX, sizeof(*pastAtts),
                                                      DM_MEM_TAG_SCENARIO);
    if (NULL != pastAtts)
      u32AttCnt =
          bf_acp__parse_dedup_attachments(pstRun->pcDedupAttachJson, pastAtts, BF_ACP_ATTACH_MAX);
  }

  pcUsePrompt = (NULL != pstRun->pcPrompt) ? pstRun->pcPrompt : "";
  if ((NULL != pstRun->pcRecoveryCtx) && (pstRun->uRecoveryCtxLen > 0u))
  {
    if ((DM_OK == bf_acp__sb_append(&pcMerged, &uMLen, &uMCap, pstRun->pcRecoveryCtx,
                                    pstRun->uRecoveryCtxLen)) &&
        (DM_OK == bf_acp__sb_append_cstr(&pcMerged, &uMLen, &uMCap, "\n")) &&
        (DM_OK == bf_acp__sb_append_cstr(&pcMerged, &uMLen, &uMCap, pcUsePrompt)))
      pcUsePrompt = pcMerged;
  }

  memset(&stReq, 0, sizeof(stReq));
  stReq.u32SlotID = pstRun->u32SlotID;
  stReq.i64ProjID = pstRun->i64ProjID;
  stReq.i64ConvID = pstRun->i64ConvID;
  stReq.i64BotID = pstRun->i64BotID;
  stReq.i64TurnID = pstRun->i64TurnID;
  stReq.pcText = pcUsePrompt;
  stReq.pastAttachments = (u32AttCnt > 0u) ? pastAtts : NULL;
  stReq.u32AttachmentCount = u32AttCnt;
  stReq.pcGlobalMemOpt = pstRun->pcGlobalMem;
  stReq.i64GlobalMemUpdatedMs = pstRun->i64GlobalMemUpdatedMs;
  stReq.pcBotMemOpt = pstRun->pcBotMem;
  stReq.i64BotMemUpdatedMs = pstRun->i64BotMemUpdatedMs;
  stReq.pcRolePromptOpt = ('\0' != pstRun->acRolePrompt[0]) ? pstRun->acRolePrompt : NULL;
  stReq.i64RoleUpdatedMs = pstRun->i64RoleUpdatedMs;
  stReq.i64MsgID = pstRun->i64StreamingMsgID;
  stReq.pcConvKindOpt = ('\0' != pstRun->acConvKind[0]) ? pstRun->acConvKind : NULL;
  stReq.i64PeerBotID = pstRun->i64PeerBotID;
  pstRun->uReplyLen = 0u;
  if (NULL != pstRun->pcReplyBuf)
    pstRun->pcReplyBuf[0] = '\0';
  bf_acp__stream_state_reset_blocks(pstRun);
  pstRun->bEmittedStreaming = DM_FALSE;
  pstRun->bPromptSent = DM_TRUE;
  {
    uint64 u64NowMono = (uint64)bf_now_mono_ms();
    bf_acp_slot_st *pstSlot = bf_acp__slot_by_id(pstRun->u32SlotID);
    pstRun->u64LastProgressMonoMs = u64NowMono;
    if (NULL != pstSlot)
    {
      pstSlot->bCompactionDoneInTurn = DM_FALSE;
      pstSlot->u64LastRxMonoMs = u64NowMono;
    }
  }

  uint32 u32OrigSlot = pstRun->u32SlotID;
  uint8 u8OrigRec = pstRun->u8RecoveryAttempts;
  iRc = bf_acp_send_prompt(&stReq, NULL);
  if (NULL != pcMerged)
    dm_free_tag(pcMerged);
  if (NULL != pastAtts)
    dm_free_tag(pastAtts);
  if ((DM_TRUE != pstRun->bUsed) || (DM_TRUE == pstRun->bFinished) ||
      (pstRun->u8RecoveryAttempts != u8OrigRec) ||
      ((0u != u32OrigSlot) && (pstRun->u32SlotID != u32OrigSlot)))
  {
    return;
  }
  if (DM_BUSY == iRc)
  {
    bf_acp__runner_handle_prompt_busy(pstRun, iRc);
    return;
  }
  if (DM_OK != iRc)
  {
    char acErr[160];
    const bf_acp_slot_st *pstS = bf_acp__slot_by_id(pstRun->u32SlotID);
    (void)snprintf(acErr, sizeof(acErr), "failed to send ACP prompt (%s, rc=%d)",
                   bf_errno_name(iRc), iRc);
    {
      bf_dfx_ctx_st stDfx = bf_acp__dfx_run("SEND_PROMPT_FAIL", pstRun, iRc);
      BF_DFX_ERROR(&stDfx, "err=%s state=%d active=%u cancelling=%d rec=%u", bf_errno_name(iRc),
                   (NULL != pstS) ? (int)pstS->eState : -1,
                   (NULL != pstS) ? (unsigned)pstS->u32ActiveTurns : 0u,
                   (NULL != pstS) ? (int)pstS->bCancellingTurn : 0,
                   (unsigned)pstRun->u8RecoveryAttempts);
    }
    if ((DM_TRUE == bf_acp__is_dead_pipe_rc(iRc)) &&
        (pstRun->u8RecoveryAttempts < BF_ACP_MAX_CRASH_RECOVERIES))
    {
      uint32 u32DeadSlot = pstRun->u32SlotID;
      char acSavedSid[128];
      if (DM_TRUE ==
          bf_acp__proc_handle_dead_pipe_slot(u32DeadSlot, acSavedSid, sizeof(acSavedSid)))
      {
        bf_acp__runner_on_proc_crashed(u32DeadSlot, acSavedSid, acErr);
        return;
      }
    }
    bf_acp__runner_finish(pstRun, DM_TRUE, acErr, NULL);
    return;
  }
  pstRun->i64BusyDeferSinceMonoMs = 0;
  pstRun->u8BusyDeferRetries = 0u;
  pstRun->u64LastProgressMonoMs = (uint64)bf_now_mono_ms();
  bf_acp__runner_emit_phase(pstRun, "thinking");
  bf_acp__presence_set(pstRun->i64BotID, pstRun->i64ConvID, pstRun->i64TurnID, pstRun->acDeviceID,
                       BF_BOT_ST_THINKING);
}

void bf_acp__runner_on_slot_phase(dm_in uint32 u32SlotID, dm_in const char *pcPhase)
{
  bf_acp_turn_runner_st *pstRun = bf_acp__runner_find_by_slot(u32SlotID);
  if ((NULL != pstRun) && (NULL != pcPhase) && ('\0' != pcPhase[0]))
  {
    pstRun->u64LastProgressMonoMs = (uint64)bf_now_mono_ms();
    bf_acp__runner_emit_phase(pstRun, pcPhase);
    (void)push_presence_heartbeat(pstRun->i64BotID, pstRun->i64TurnID);
  }
}

void bf_acp__runner_on_slot_ready(dm_in uint32 u32SlotID)
{
  bf_acp_turn_runner_st *pstRun = bf_acp__runner_find_by_slot(u32SlotID);
  bf_acp_slot_st *pstSlot = bf_acp__slot_by_id(u32SlotID);

  if ((NULL == pstRun) || (DM_TRUE == pstRun->bPromptSent))
    return;
  if (pstRun->u8RecoveryAttempts > 0u)
  {
    char acMsg[192];
    (void)snprintf(acMsg, sizeof(acMsg), "共享进程 %s 已自动拉起并恢复会话续聊。",
                   pstRun->acVendor);
    bf_acp__emit_acp_notice(pstRun->i64ConvID, pstRun->i64BotID, "info", "ACP_PROC_RECOVERED",
                            acMsg);
  }
  if ((NULL != pstSlot) && (DM_TRUE == pstSlot->bNeedsHistoryFallback) &&
      (DM_FALSE == pstRun->bRecoveryCtxFetched))
  {
    bf_acp__runner_fetch_recovery_ctx(pstRun, DM_TRUE);
    return;
  }
  bf_acp__runner_send_prompt(pstRun);
}

void bf_acp__runner_on_slot_failed_checked(dm_in uint32 u32SlotID, dm_in uint32 u32SlotGen,
                                           dm_in int64 i64BotID, dm_in int64 i64ActiveTurnID,
                                           dm_in const char *pcReason)
{
  bf_acp_turn_runner_st *pstRun =
      bf_acp__runner_find_by_slot_checked(u32SlotID, u32SlotGen, i64BotID, i64ActiveTurnID);
  if (NULL == pstRun)
    return;
  if ((DM_TRUE == pstRun->bWaitCancelSettle) && (DM_FALSE == pstRun->bPromptSent))
  {
    bf_acp__runner_bind_slot(pstRun, 0u);
    return;
  }
  bf_acp__runner_finish(pstRun, DM_TRUE, pcReason, NULL);
}

void bf_acp__runner_on_proc_crashed_checked(dm_in uint32 u32SlotID, dm_in uint32 u32SlotGen,
                                            dm_in int64 i64BotID, dm_in int64 i64ActiveTurnID,
                                            dm_in const char *pcSavedSessID,
                                            dm_in const char *pcReason)
{
  bf_acp_turn_runner_st *pstRun =
      bf_acp__runner_find_by_slot_checked(u32SlotID, u32SlotGen, i64BotID, i64ActiveTurnID);
  bf_acp_vendor_caps_st stVCaps;
  char acMsg[192];

  if (NULL == pstRun)
    return;
  if (pstRun->u8RecoveryAttempts >= BF_ACP_MAX_CRASH_RECOVERIES)
  {
    bf_acp__recovery_log_slot_recover(pstRun, u32SlotID, DM_TRUE, pcReason);
    bf_acp__runner_finish(pstRun, DM_TRUE, pcReason, NULL);
    return;
  }
  bf_acp__recovery_log_slot_recover(pstRun, u32SlotID, DM_FALSE, pcReason);
  pstRun->u8RecoveryAttempts++;
  bf_acp__runner_bind_slot(pstRun, 0u);
  pstRun->bPromptSent = DM_FALSE;
  pstRun->bEmittedStreaming = DM_FALSE;
  if (NULL != pstRun->pcReplyBuf)
  {
    pstRun->uReplyLen = 0u;
    pstRun->pcReplyBuf[0] = '\0';
  }
  bf_acp__stream_state_reset_blocks(pstRun);
  if ((NULL != pcSavedSessID) && ('\0' != pcSavedSessID[0]))
    bf_acp__copy_str(pstRun->acResumeSessID, sizeof(pstRun->acResumeSessID), pcSavedSessID);

  (void)snprintf(acMsg, sizeof(acMsg), "共享进程 %s 意外退出，正在自动拉起并无缝恢复会话上下文…",
                 pstRun->acVendor);
  bf_acp__emit_acp_notice(pstRun->i64ConvID, pstRun->i64BotID, "info", "ACP_PROC_RECOVERING",
                          acMsg);
  bf_acp__runner_emit_phase(pstRun, "recovering");

  memset(&stVCaps, 0, sizeof(stVCaps));
  (void)bf_acp_vendor_mux_caps_get(pstRun->acVendor, &stVCaps);
  if ((DM_TRUE == stVCaps.bSupportsSessionLoad) && ('\0' != pstRun->acResumeSessID[0]))
  {
    bf_acp__runner_launch(pstRun);
  }
  else
  {
    pstRun->acResumeSessID[0] = '\0';
    pstRun->bRecoveryCtxFetched = DM_FALSE;
    bf_acp__runner_fetch_recovery_ctx(pstRun, DM_FALSE);
  }
}

void bf_acp__runner_on_text_chunk(dm_in const bf_acp_slot_st *pstSlot, dm_in const char *pcText)
{
  bf_acp_turn_runner_st *pstRun = NULL;

  if ((NULL == pstSlot) || (NULL == pcText) || ('\0' == pcText[0]))
    return;
  if (DM_TRUE == pstSlot->bSessionLoading)
    return;
  if (DM_TRUE == pstSlot->bSilentRetireTurn)
  {
    bf_acp_handoff_on_retire_chunk(bf_acp__slot_by_id(pstSlot->u32SlotID), pcText);
    return;
  }
  pstRun = bf_acp__runner_find_by_slot(pstSlot->u32SlotID);
  if ((NULL != pstRun) && (DM_TRUE == pstRun->bPromptSent) &&
      ((pstSlot->u32ActiveTurns > 0u) || (pstSlot->i64ActiveTurnID > 0) ||
       (DM_TRUE == pstRun->bIsImplicitAsync)))
  {
    pstRun->u64LastProgressMonoMs = (uint64)bf_now_mono_ms();
    bf_acp__steer_ensure_lazy_seg_precreate(pstRun);
    if (DM_FALSE == pstRun->bEmittedStreaming)
    {
      pstRun->bEmittedStreaming = DM_TRUE;
      bf_acp__runner_emit_phase(pstRun, "streaming");
    }
    bf_acp__presence_set(pstRun->i64BotID, pstRun->i64ConvID, pstRun->i64TurnID, pstRun->acDeviceID,
                         BF_BOT_ST_STREAMING);
    (void)bf_acp__sb_append_cstr(&pstRun->pcReplyBuf, &pstRun->uReplyLen, &pstRun->uReplyCap,
                                 pcText);
    bf_acp__rstream_append(pstRun, 1u, pcText);
    bf_acp__stream_persist_mark_dirty(pstRun, pstSlot);
  }
}

void bf_acp__runner_on_thought_chunk(dm_in const bf_acp_slot_st *pstSlot, dm_in const char *pcText)
{
  bf_acp_turn_runner_st *pstRun = NULL;
  if ((NULL == pstSlot) || (DM_TRUE == pstSlot->bSessionLoading) ||
      (DM_TRUE == pstSlot->bSilentRetireTurn))
    return;
  pstRun = bf_acp__runner_find_by_slot(pstSlot->u32SlotID);
  if ((NULL != pstRun) && (DM_TRUE == pstRun->bPromptSent) &&
      ((pstSlot->u32ActiveTurns > 0u) || (pstSlot->i64ActiveTurnID > 0) ||
       (DM_TRUE == pstRun->bIsImplicitAsync)))
  {
    pstRun->u64LastProgressMonoMs = (uint64)bf_now_mono_ms();
    bf_acp__steer_ensure_lazy_seg_precreate(pstRun);
    bf_acp__presence_set(pstRun->i64BotID, pstRun->i64ConvID, pstRun->i64TurnID, pstRun->acDeviceID,
                         BF_BOT_ST_THINKING);
    bf_acp__rstream_append(pstRun, 2u, pcText);
    bf_acp__stream_persist_mark_dirty(pstRun, pstSlot);
  }
}

void bf_acp__runner_on_tool_call(dm_in const bf_acp_slot_st *pstSlot,
                                 dm_in const bf_acp_update_ev_st *pstEv)
{
  bf_acp_turn_runner_st *pstRun = NULL;
  if ((NULL == pstSlot) || (DM_TRUE == pstSlot->bSessionLoading) ||
      (DM_TRUE == pstSlot->bSilentRetireTurn))
    return;
  pstRun = bf_acp__runner_find_by_slot(pstSlot->u32SlotID);
  if ((NULL != pstRun) && (DM_TRUE == pstRun->bPromptSent) &&
      ((pstSlot->u32ActiveTurns > 0u) || (pstSlot->i64ActiveTurnID > 0) ||
       (DM_TRUE == pstRun->bIsImplicitAsync)))
  {
    pstRun->u64LastProgressMonoMs = (uint64)bf_now_mono_ms();
    if (DM_TRUE == pstRun->bIsImplicitAsync)
    {
      bf_acp_slot_st *pstMut = bf_acp__slot_by_id(pstSlot->u32SlotID);
      if (NULL != pstMut)
      {
        pstMut->u64AsyncLastEventMonoMs = pstRun->u64LastProgressMonoMs;
      }
    }
    bf_acp__presence_set(pstRun->i64BotID, pstRun->i64ConvID, pstRun->i64TurnID, pstRun->acDeviceID,
                         BF_BOT_ST_TOOL_CALLING);
    bf_acp__steer_ensure_lazy_seg_precreate(pstRun);
    bf_acp__stream_state_emit_remote_tool(pstRun, pstEv);
    bf_acp__stream_persist_mark_dirty(pstRun, pstSlot);
  }
}

void bf_acp__runner_on_turn_done(dm_in const bf_acp_slot_st *pstSlot,
                                 dm_in const bf_acp_update_ev_st *pstEv, dm_in bool_t bIsError,
                                 dm_in const char *pcErrMsg)
{
  bf_acp_turn_runner_st *pstRun = NULL;
  char acUsage[768];
  bool_t bCancelled = DM_FALSE;

  if (NULL == pstSlot)
    return;
  if (DM_TRUE == pstSlot->bSilentRetireTurn)
  {
    bf_acp_handoff_on_retire_done(bf_acp__slot_by_id(pstSlot->u32SlotID), bIsError);
    return;
  }
  pstRun = bf_acp__runner_find_by_slot(pstSlot->u32SlotID);
  if ((NULL == pstRun) || (DM_TRUE != pstRun->bPromptSent))
    return;
  if ((NULL != pstEv) && ((0 == strcmp(pstEv->acStopReason, "cancelled")) ||
                          (0 == strcmp(pstEv->acStopReason, "aborted"))))
    bCancelled = DM_TRUE;
  if ((DM_TRUE == pstSlot->bHasUsageThisTurn) || (DM_TRUE == pstSlot->bHasContextThisTurn) ||
      (pstSlot->u64LastUsedTokens > 0u) || (pstSlot->u64StreamOutBytes > 0u) ||
      (pstSlot->i64LastTtftMs > 0) || (pstSlot->i64LastElapsedMs > 0) ||
      (pstSlot->dLastOutputTps > 0.0) ||
      ((NULL != pstEv) && ((pstEv->u64InputTokens > 0u) || (pstEv->u64OutputTokens > 0u) ||
                           (pstEv->i64TtftMs > 0) || (pstEv->dOutputTps > 0.0))))
    bf_acp__telemetry_format_usage_json(pstSlot, pstEv, acUsage, sizeof(acUsage));
  else
    bf_acp__copy_str(acUsage, sizeof(acUsage), "{}");
  bf_acp__runner_finish_ex(pstRun, bIsError, bCancelled, pcErrMsg, acUsage);
}

bool_t bf_acp__runner_get_remote_origin(dm_in uint32 u32SlotID, dm_out char *pcOriginDev,
                                        dm_in size_t uDevCap, dm_out int64 *pi64TurnID,
                                        dm_out int64 *pi64ConvID, dm_out int64 *pi64BotID)
{
  bf_acp_turn_runner_st *pstRun = bf_acp__runner_find_by_slot(u32SlotID);
  if ((NULL == pstRun) || ('\0' == pstRun->acOriginDeviceID[0]))
    return DM_FALSE;
  bf_acp__copy_str(pcOriginDev, uDevCap, pstRun->acOriginDeviceID);
  *pi64TurnID = pstRun->i64OriginTurnID;
  *pi64ConvID = pstRun->i64OriginConvID;
  *pi64BotID = pstRun->i64OriginBotID;
  return DM_TRUE;
}

static void bf_acp__runner_launch(dm_io bf_acp_turn_runner_st *pstRun)
{
  char aacExtraDirs[BF_ACP_EXTRA_DIRS_MAX][BF_WS_PATH_CAP];
  const char *apcExtraPtrs[BF_ACP_EXTRA_DIRS_MAX];
  bf_acp_spawn_req_st stSpawn;
  bf_acp_slot_view_st stView;
  char acEnvFp[64];
  uint32 u32SlotID = 0u;
  int iRc = DM_OK;

  if ((NULL == pstRun) || (DM_TRUE != pstRun->bUsed) || (DM_TRUE == pstRun->bFinished))
    return;
  if (DM_TRUE == bf_acp__has_cancelling_slot(pstRun->i64BotID, 0, pstRun->acResumeSessID))
  {
    pstRun->bWaitCancelSettle = DM_TRUE;
    return;
  }
  bf_acp__runner_fill_spawn_req(pstRun, aacExtraDirs, apcExtraPtrs, acEnvFp, &stSpawn);
  iRc = bf_acp_acquire_slot(&stSpawn, &u32SlotID);
  if (DM_OK != iRc)
  {
    char acErr[192];
    if ((DM_BUSY == iRc) &&
        (DM_TRUE == bf_acp__has_cancelling_slot(pstRun->i64BotID, 0, pstRun->acResumeSessID)))
    {
      pstRun->bWaitCancelSettle = DM_TRUE;
      return;
    }
    if ((DM_BUSY == iRc) && (DM_TRUE == bf_acp__updater_is_vendor_busy(stSpawn.pcVendor)))
    {
      pstRun->bWaitUpdaterSettle = DM_TRUE;
      return;
    }
    if (BF_PROC_E_BIN_MISSING == iRc)
      (void)snprintf(acErr, sizeof(acErr), "CLI executable not found for vendor '%s'",
                     stSpawn.pcVendor);
    else
      (void)snprintf(acErr, sizeof(acErr), "failed to acquire ACP slot for '%s' (%s, rc=%d)",
                     stSpawn.pcVendor, bf_errno_name(iRc), iRc);
    bf_acp__runner_finish(pstRun, DM_TRUE, acErr, NULL);
    return;
  }

  bf_acp__runner_bind_slot(pstRun, u32SlotID);
  memset(&stView, 0, sizeof(stView));
  if ((DM_OK == bf_acp_slot_get(u32SlotID, &stView)) && (BF_ACP_ST_READY == stView.eState))
    bf_acp__runner_send_prompt(pstRun);
}

static void bf_acp__on_proj_got(dm_in int iRc, dm_in const bf_proj_st *pstProj, dm_io void *pvUser)
{
  bf_acp_turn_runner_st *pstRun = bf_acp__runner_from_ctx((bf_acp_lookup_ctx_st *)pvUser, NULL);

  if (NULL == pstRun)
    return;
  if ((DM_OK == iRc) && (NULL != pstProj) && ('\0' != pstProj->acProjUID[0]))
  {
    bf_acp__mcp_profile_prefetch_proj(pstRun->i64ProjID, pstProj->acProjUID);
  }
  if ((DM_OK == iRc) && (NULL != pstProj) && ('\0' != pstProj->acLocalWorkDir[0]) &&
      (DM_TRUE == bf_acp__dir_exists(pstProj->acLocalWorkDir)))
  {
    bf_acp__copy_str(pstRun->acCwd, sizeof(pstRun->acCwd), pstProj->acLocalWorkDir);
  }
  else
    bf_acp__resolve_fallback_cwd(pstRun->acCwd, sizeof(pstRun->acCwd));
  bf_acp__runner_prepare_session(pstRun);
}

static void bf_acp__on_bot_got(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot,
                               dm_io void *pvUser)
{
  bf_acp_turn_runner_st *pstRun = bf_acp__runner_from_ctx((bf_acp_lookup_ctx_st *)pvUser, NULL);
  bf_acp_lookup_ctx_st *pstNext = NULL;

  if (NULL == pstRun)
    return;
  if ((DM_OK != iRc) || (NULL == pstBot))
  {
    bf_acp__runner_finish(pstRun, DM_TRUE, "bot configuration not found", NULL);
    return;
  }

  pstRun->i64ProjID = pstBot->i64ProjID;
  if (('\0' == pstRun->acBotUID[0]) && ('\0' != pstBot->acBotUID[0]))
  {
    bf_acp__copy_str(pstRun->acBotUID, sizeof(pstRun->acBotUID), pstBot->acBotUID);
  }
  pstRun->bIsManager = bf_ws_is_manager_bot(pstBot->i64ProjID, pstBot->i64ID);
  pstRun->u32ProjActiveBotCount = pstBot->u32ProjActiveBotCount;
  pstRun->bRestrictSubagents =
      ((DM_TRUE == pstRun->bIsManager) && (pstBot->u32ProjActiveBotCount > 1u)) ? DM_TRUE
                                                                                : DM_FALSE;
  bf_acp__copy_str(pstRun->acRoleName, sizeof(pstRun->acRoleName), pstBot->acRole);
  bf_acp__copy_str(pstRun->acRolePrompt, sizeof(pstRun->acRolePrompt), pstBot->acRolePrompt);
  pstRun->i64RoleUpdatedMs = pstBot->i64RoleUpdatedMs;
  bf_acp__copy_str(pstRun->acVendor, sizeof(pstRun->acVendor),
                   ('\0' != pstBot->acVendor[0]) ? pstBot->acVendor : "agy");
  bf_acp__copy_str(pstRun->acModel, sizeof(pstRun->acModel), pstBot->acModel);
  bf_acp__copy_str(pstRun->acPermMode, sizeof(pstRun->acPermMode), pstBot->acPermMode);
  bf_acp__copy_str(pstRun->acEffort, sizeof(pstRun->acEffort), pstBot->acEffort);
  bf_acp__copy_str(pstRun->acServiceTier, sizeof(pstRun->acServiceTier), pstBot->acServiceTier);
  pstRun->bSkipPerms = pstBot->bSkipPerms;
  if (DM_FALSE == pstRun->bSkipPerms)
  {
    bf_acp_cmd_req_st stCReq;
    bf_acp_cmd_spec_st stCSpec;
    memset(&stCReq, 0, sizeof(stCReq));
    stCReq.pcVendor = pstRun->acVendor;
    stCReq.pcPermMode = pstRun->acPermMode;
    stCReq.pcModel = pstRun->acModel;
    stCReq.pcServiceTier = pstRun->acServiceTier;
    if (DM_OK == bf_acp_build_cmd(&stCReq, &stCSpec))
      pstRun->bSkipPerms = stCSpec.bSkipPerms;
  }
  if ('\0' == pstRun->acDeviceID[0])
    bf_acp__copy_str(pstRun->acDeviceID, sizeof(pstRun->acDeviceID),
                     ('\0' != pstBot->acExecDeviceID[0]) ? pstBot->acExecDeviceID : "dev_local");
  {
    char acBotDir[BF_WS_PATH_CAP];
    bool_t bBotExists = DM_FALSE;
    acBotDir[0] = '\0';
    if (('\0' != pstBot->acBotUID[0]) &&
        (DM_OK == bf_ws_resolve_bot_dir(pstBot->acBotUID, pstRun->acDeviceID, acBotDir,
                                        sizeof(acBotDir), &bBotExists)) &&
        ('\0' != acBotDir[0]) && (DM_TRUE == bf_acp__dir_exists(acBotDir)))
    {
      bf_acp__copy_str(pstRun->acCwd, sizeof(pstRun->acCwd), acBotDir);
      bf_acp__runner_prepare_session(pstRun);
      return;
    }
  }

  if (pstRun->i64ProjID > 0)
  {
    pstNext = bf_acp__runner_alloc_ctx(pstRun, DM_FALSE);
    if (NULL != pstNext)
    {
      if (DM_OK ==
          bf_ws_proj_get(pstRun->i64ProjID, NULL, pstRun->acDeviceID, bf_acp__on_proj_got, pstNext))
        return;
      dm_free_tag(pstNext);
    }
  }
  bf_acp__resolve_fallback_cwd(pstRun->acCwd, sizeof(pstRun->acCwd));
  bf_acp__runner_prepare_session(pstRun);
}

static void bf_acp__runner_evict_speculative_async(dm_in int64 i64BotID, dm_in const char *pcBotUID,
                                                   dm_in int64 i64NewTurnID)
{
  bool_t bHasUid = ((NULL != pcBotUID) && ('\0' != pcBotUID[0])) ? DM_TRUE : DM_FALSE;
  for (uint32 u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    bf_acp_slot_st *pstS = NULL;
    if ((DM_TRUE != pstR->bUsed) || (DM_TRUE == pstR->bFinished) ||
        (DM_TRUE != pstR->bIsImplicitAsync) || (pstR->i64TurnID > 0))
      continue;
    if (((i64BotID <= 0) || (pstR->i64BotID != i64BotID)) &&
        ((DM_FALSE == bHasUid) || (0 != strcmp(pstR->acBotUID, pcBotUID))))
      continue;
    pstS = (pstR->u32SlotID > 0u) ? bf_acp__slot_by_id(pstR->u32SlotID) : NULL;
    if (NULL != pstS)
    {
      pstS->bAsyncStreamActive = DM_FALSE;
      pstS->i64AsyncTurnID = 0;
      pstS->i64AsyncMsgID = 0;
      pstS->bAsyncFenced = DM_TRUE;
    }
    bf_dfx_ctx_st stDfx = bf_acp__dfx_run("ACP_EVICT_SPEC_ASYNC", pstR, 0);
    BF_DFX_WARN(&stDfx, "precreate=%d new_turn=%lld", (int)pstR->bPrecreateInFlight,
                (long long)i64NewTurnID);
    bf_acp__runner_clear(pstR);
  }
}

static const bf_acp_turn_runner_st *bf_acp__runner_find_active_by_bot(dm_in int64 i64BotID,
                                                                      dm_in const char *pcBotUID)
{
  uint32 u32I = 0u;
  bool_t bHasUid = ((NULL != pcBotUID) && ('\0' != pcBotUID[0])) ? DM_TRUE : DM_FALSE;

  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    if ((DM_TRUE != pstR->bUsed) || (DM_TRUE == pstR->bFinished) ||
        ((DM_TRUE == pstR->bIsImplicitAsync) && (pstR->i64TurnID <= 0)))
    {
      continue;
    }
    if (((i64BotID > 0) && (pstR->i64BotID == i64BotID)) ||
        ((DM_TRUE == bHasUid) && (0 == strcmp(pstR->acBotUID, pcBotUID))))
    {
      return pstR;
    }
  }
  return NULL;
}

static void bf_acp__dispatch_reject(dm_in const bf_chat_dispatch_out_st *pstDisp,
                                    dm_in const bf_acp_turn_runner_st *pstBusy,
                                    dm_in const char *pcOriginDev, dm_in int64 i64OriginTurnID,
                                    dm_in int64 i64OriginConvID, dm_in int64 i64OriginBotID,
                                    dm_in const char *pcErrCode, dm_in const char *pcReplyText)
{
  if ((NULL != pcOriginDev) && ('\0' != pcOriginDev[0]))
  {
    if (NULL != g_stAcpMgr.stHooks.pfRemoteFinish)
    {
      bf_cluster_rturn_finish_in_st stRf = {.pcOriginDeviceID = pcOriginDev,
                                            .i64OriginTurnID = i64OriginTurnID,
                                            .i64OriginConvID = i64OriginConvID,
                                            .i64OriginBotID = i64OriginBotID,
                                            .pcStatus = "error",
                                            .pcReplyText = pcReplyText,
                                            .pcThinkingText = "",
                                            .pcUsageJson = "{}",
                                            .pcErrCode = pcErrCode};
      g_stAcpMgr.stHooks.pfRemoteFinish(&stRf, g_stAcpMgr.stHooks.pvUser);
    }
    return;
  }
  if ((NULL == pstDisp) || (pstDisp->i64TurnID <= 0))
    return;
  if (NULL != pstBusy)
  {
    if (pstDisp->i64TurnID != pstBusy->i64TurnID)
    {
      char acBusyMeta[512];
      (void)snprintf(
          acBusyMeta, sizeof(acBusyMeta),
          "{\"reject_busy\":true,\"active_turn_id\":%lld,\"active_conv_id\":%lld,"
          "\"active_turn_uid\":\"%s\",\"active_bot_uid\":\"%s\",\"active_exec_dev\":\"%s\"}",
          (long long)pstBusy->i64TurnID, (long long)pstBusy->i64ConvID, pstBusy->acTurnUID,
          pstBusy->acBotUID, pstBusy->acDeviceID);
      (void)bf_chat_turn_finish(pstDisp->i64TurnID, pstDisp->i64ConvID, pstDisp->i64BotID,
                                pcReplyText, acBusyMeta, "error", NULL, NULL);
    }
    return;
  }
  (void)bf_chat_turn_finish(pstDisp->i64TurnID, pstDisp->i64ConvID, pstDisp->i64BotID, pcReplyText,
                            "{}", "error", NULL, NULL);
}

static int bf_acp__runner_claim_presence_starting(dm_in const bf_chat_dispatch_out_st *pstDisp,
                                                  dm_in int64 i64StartedAtMs)
{
  bf_push_presence_st stCur;
  char acBotUid[64] = "";
  const char *pcBotUid = NULL;

  if ((NULL == pstDisp) || (pstDisp->i64BotID <= 0))
    return DM_OK;
  memset(&stCur, 0, sizeof(stCur));
  if (DM_OK != push_presence_get(pstDisp->i64BotID, &stCur))
    return DM_OK;
  if ('\0' != pstDisp->acBotUID[0])
    pcBotUid = pstDisp->acBotUID;
  else if ((DM_OK == bf_chat_bot_get_uid_cached(pstDisp->i64BotID, acBotUid, sizeof(acBotUid))) &&
           ('\0' != acBotUid[0]))
    pcBotUid = acBotUid;
  {
    bf_push_presence_set_st stSet = {.i64BotID = pstDisp->i64BotID,
                                     .eState = BF_BOT_ST_STARTING,
                                     .i64ActiveTurnID = pstDisp->i64TurnID,
                                     .i64ActiveConvID = pstDisp->i64ConvID,
                                     .pcExecDeviceID = pstDisp->acExecDeviceID,
                                     .pcBotUID = pcBotUid,
                                     .pcActiveTurnUID = pstDisp->acTurnUID,
                                     .pcActiveConvUID = pstDisp->acConvUID,
                                     .i64TurnStartedMs = i64StartedAtMs};
    return push_presence_set(&stSet);
  }
}

static void bf_acp__dispatch_start_runner(dm_in const bf_chat_dispatch_out_st *pstDisp,
                                          dm_in const char *pcOriginDev,
                                          dm_in int64 i64OriginTurnID, dm_in int64 i64OriginConvID,
                                          dm_in int64 i64OriginBotID)
{
  bf_acp_turn_runner_st *pstRun = NULL;
  const bf_acp_turn_runner_st *pstBusy = NULL;
  bf_acp_lookup_ctx_st *pstCtx = NULL;
  uint32 u32I = 0u;
  uint32 u32Idx = BF_ACP_SLOT_MAX;
  int64 i64StartedAtMs = bf_now_utc_ms();
  int iPresRc = DM_OK;

  /* BF-690: 驱逐抢占/cancel_settled 窗口内的投机 active_turn=0 隐式异步 runner，保 BF-639 单轮锁 */
  bf_acp__runner_evict_speculative_async(pstDisp->i64BotID, pstDisp->acBotUID, pstDisp->i64TurnID);
  pstBusy = bf_acp__runner_find_active_by_bot(pstDisp->i64BotID, pstDisp->acBotUID);
  if (NULL != pstBusy)
  {
    bf_dfx_ctx_st stDfx = {
        "DISPATCH_REJECT_BUSY", 0, pstDisp->i64BotID, pstDisp->i64TurnID, 0, DM_BUSY, 0};
    BF_DFX_ERROR(&stDfx, "bot_uid=%s active_turn=%lld active_turn_uid=%s turn_uid=%s",
                 pstDisp->acBotUID, (long long)pstBusy->i64TurnID, pstBusy->acTurnUID,
                 pstDisp->acTurnUID);
    bf_acp__dispatch_reject(pstDisp, pstBusy, pcOriginDev, i64OriginTurnID, i64OriginConvID,
                            i64OriginBotID, "BOT_BUSY", "[ACP Error] bot busy with active turn");
    return;
  }

  /* BF-639 E-1: 先占 M2 presence STARTING 态，遇非法跃迁(DM_INVALID/DM_BUSY)立即中止派发 */
  iPresRc = bf_acp__runner_claim_presence_starting(pstDisp, i64StartedAtMs);
  if (DM_OK != iPresRc)
  {
    bf_dfx_ctx_st stDfx = {
        "DISPATCH_REJECT_PRESENCE", 0, pstDisp->i64BotID, pstDisp->i64TurnID, 0, iPresRc, 0};
    BF_DFX_ERROR(&stDfx, "bot_uid=%s turn_uid=%s", pstDisp->acBotUID, pstDisp->acTurnUID);
    bf_acp__dispatch_reject(pstDisp, NULL, pcOriginDev, i64OriginTurnID, i64OriginConvID,
                            i64OriginBotID, "BOT_BUSY", "[ACP Error] bot presence busy");
    return;
  }

  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    if (DM_TRUE != g_astAcpRunners[u32I].bUsed)
    {
      u32Idx = u32I;
      break;
    }
  }
  if (u32Idx >= BF_ACP_SLOT_MAX)
  {
    bf_acp__presence_set(pstDisp->i64BotID, 0, 0, "", BF_BOT_ST_IDLE);
    bf_acp__dispatch_reject(pstDisp, NULL, pcOriginDev, i64OriginTurnID, i64OriginConvID,
                            i64OriginBotID, "ACP_POOL_FULL", "[ACP Error] ACP runner pool full");
    return;
  }

  pstRun = &g_astAcpRunners[u32Idx];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u64RunSeq = g_u64AcpRunSeq++;
  pstRun->i64TurnID = pstDisp->i64TurnID;
  pstRun->i64ConvID = pstDisp->i64ConvID;
  pstRun->i64BotID = pstDisp->i64BotID;
  bf_acp__copy_str(pstRun->acTurnUID, sizeof(pstRun->acTurnUID), pstDisp->acTurnUID);
  bf_acp__copy_str(pstRun->acBotUID, sizeof(pstRun->acBotUID), pstDisp->acBotUID);
  bf_acp__copy_str(pstRun->acConvUID, sizeof(pstRun->acConvUID), pstDisp->acConvUID);
  if ('\0' == pstRun->acBotUID[0])
  {
    (void)bf_chat_bot_get_uid_cached(pstRun->i64BotID, pstRun->acBotUID, sizeof(pstRun->acBotUID));
  }
  bf_acp__copy_str(pstRun->acConvKind, sizeof(pstRun->acConvKind), pstDisp->acConvKind);
  pstRun->i64PeerBotID = pstDisp->i64PeerBotID;
  bf_acp_handoff_on_runner_start(pstRun->i64BotID, pstRun->i64ConvID, pstRun->acConvKind);
  if ((NULL != pcOriginDev) && ('\0' != pcOriginDev[0]))
  {
    bf_acp__copy_str(pstRun->acOriginDeviceID, sizeof(pstRun->acOriginDeviceID), pcOriginDev);
    pstRun->i64OriginTurnID = i64OriginTurnID;
    pstRun->i64OriginConvID = i64OriginConvID;
    pstRun->i64OriginBotID = i64OriginBotID;
  }
  pstRun->i64StartedAtMs = i64StartedAtMs;
  pstRun->u64LastProgressMonoMs = (uint64)bf_now_mono_ms();
  bf_acp__copy_str(pstRun->acDeviceID, sizeof(pstRun->acDeviceID), pstDisp->acExecDeviceID);
  bf_acp__stream_state_on_runner_start(pstRun);
  bf_acp__steer_start_initial_precreate(pstRun, pstDisp->i64LastMsgID);
  bf_acp__runner_emit_phase(pstRun, "connecting");
  if ((NULL != pstDisp->pcMergedPrompt) && ('\0' != pstDisp->pcMergedPrompt[0]))
  {
    if (DM_OK != bf_acp__sb_append_cstr(&pstRun->pcPrompt, &pstRun->uPromptLen, &pstRun->uPromptCap,
                                        pstDisp->pcMergedPrompt))
    {
      bf_acp__runner_finish(pstRun, DM_TRUE, "out of memory copying prompt", NULL);
      return;
    }
  }
  if ((NULL != pstDisp->pcDedupAttachJson) && ('\0' != pstDisp->pcDedupAttachJson[0]))
    (void)bf_acp__sb_append_cstr(&pstRun->pcDedupAttachJson, &pstRun->uDedupAttachLen,
                                 &pstRun->uDedupAttachCap, pstDisp->pcDedupAttachJson);

  pstCtx = bf_acp__runner_alloc_ctx(pstRun, DM_FALSE);
  if (NULL == pstCtx)
  {
    bf_acp__runner_finish(pstRun, DM_TRUE, "out of memory scheduling bot lookup", NULL);
    return;
  }
  if (DM_OK != bf_chat_bot_get(pstDisp->i64BotID, bf_acp__on_bot_got, pstCtx))
  {
    dm_free_tag(pstCtx);
    bf_acp__runner_finish(pstRun, DM_TRUE, "failed to load bot config", NULL);
  }
}

void bf_acp_on_chat_dispatch(dm_in const bf_chat_dispatch_out_st *pstDisp, dm_io void *pvUser)
{
  (void)pvUser;
  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pstDisp) || (pstDisp->i64TurnID <= 0) ||
      (pstDisp->i64BotID <= 0) ||
      ((NULL != g_stAcpMgr.stHooks.pfRemoteDispatch) && ('\0' != pstDisp->acExecDeviceID[0]) &&
       (DM_TRUE == g_stAcpMgr.stHooks.pfRemoteDispatch(pstDisp, g_stAcpMgr.stHooks.pvUser))))
    return;
  bf_acp__dispatch_start_runner(pstDisp, NULL, 0, 0, 0);
}

void bf_acp_on_remote_turn_exec(dm_in const bf_acp_remote_turn_req_st *pstReq)
{
  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pstReq) || (pstReq->stDisp.i64TurnID <= 0) ||
      (pstReq->stDisp.i64BotID <= 0))
    return;
  bf_acp__dispatch_start_runner(&pstReq->stDisp, pstReq->acOriginDeviceID, pstReq->i64OriginTurnID,
                                pstReq->i64OriginConvID, pstReq->i64OriginBotID);
}

uint32 bf_acp_list_active_turns(dm_out int64 *pi64TurnIDs, dm_in uint32 u32Cap, dm_io void *pvUser)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;

  (void)pvUser;
  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pi64TurnIDs) || (0u == u32Cap))
    return 0u;
  for (u32I = 0u; (u32I < BF_ACP_SLOT_MAX) && (u32Cnt < u32Cap); u32I++)
  {
    const bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    if ((DM_TRUE == pstR->bUsed) && (DM_TRUE != pstR->bFinished) && (pstR->i64TurnID > 0))
      pi64TurnIDs[u32Cnt++] = pstR->i64TurnID;
  }
  return u32Cnt;
}

int64 bf_acp__runner_active_turn_for_bot(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;

  for (u32I = 0u; (i64BotID > 0) && (u32I < BF_ACP_SLOT_MAX); u32I++)
  {
    if ((DM_TRUE == g_astAcpRunners[u32I].bUsed) && (DM_FALSE == g_astAcpRunners[u32I].bFinished) &&
        (g_astAcpRunners[u32I].i64BotID == i64BotID) && (g_astAcpRunners[u32I].i64TurnID > 0))
      return g_astAcpRunners[u32I].i64TurnID;
  }
  return 0;
}

bool_t bf_acp__runner_has_active_for_conv(dm_in int64 i64BotID, dm_in int64 i64ConvID)
{
  uint32 u32I = 0u;

  for (u32I = 0u; (i64BotID > 0) && (u32I < BF_ACP_SLOT_MAX); u32I++)
  {
    const bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    if ((DM_TRUE == pstR->bUsed) && (DM_FALSE == pstR->bFinished) && (pstR->i64BotID == i64BotID) &&
        ((i64ConvID <= 0) || (pstR->i64ConvID == i64ConvID)))
      return DM_TRUE;
  }
  return DM_FALSE;
}

void bf_acp__runner_finish_silent_compact(dm_io bf_acp_turn_runner_st *pstRun)
{
  bf_acp_slot_st *pstSlot = NULL;

  if ((NULL == pstRun) || (DM_TRUE != pstRun->bUsed) || (DM_TRUE == pstRun->bFinished))
    return;
  pstSlot = (pstRun->u32SlotID > 0u) ? bf_acp__slot_by_id(pstRun->u32SlotID) : NULL;
  if (NULL != pstSlot)
  {
    pstSlot->bCompactionDoneInTurn = DM_FALSE;
    if ((pstSlot->u32ActiveTurns > 0u) && (pstSlot->i64ActiveTurnID == pstRun->i64TurnID))
    {
      pstSlot->u32ActiveTurns--;
      pstSlot->i64ActiveTurnID = 0;
      pstSlot->acTurnUID[0] = '\0';
      bf_acp__slot_clear_prompt_reqs(pstSlot);
    }
  }
  bf_acp__runner_finish_ex(pstRun, DM_FALSE, DM_FALSE, NULL, "{}");
}

void bf_acp__runner_on_updater_settled(dm_in const char *pcVendor)
{
  uint32 u32I = 0u;
  uint64 u64Now = (uint64)bf_now_mono_ms();

  if ((NULL == pcVendor) || ('\0' == pcVendor[0]))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    if ((DM_TRUE == pstR->bUsed) && (DM_FALSE == pstR->bFinished) &&
        (DM_TRUE == pstR->bWaitUpdaterSettle) && (0 == strcmp(pstR->acVendor, pcVendor)))
    {
      pstR->bWaitUpdaterSettle = DM_FALSE;
      pstR->u64LastProgressMonoMs = u64Now;
      bf_acp__runner_launch(pstR);
    }
  }
}
