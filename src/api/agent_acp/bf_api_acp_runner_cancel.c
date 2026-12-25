/**
 ******************************************************************************
 * @file    bf_api_acp_runner_cancel.c
 * @brief   L4 ACP 轮次取消、跨窗抢话协议栅栏落停（aborted 原位落盘 / 空占位物理删除）
 *          与按会话/远端取消控制模块（自 bf_api_acp_runner.c 拆出压行）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.run.cancel"

#include "bf_api_acp_priv.h"
#include "common/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <string.h>

static void bf_acp__cancel_runner_slot(dm_in uint32 u32Sid, dm_in int64 i64RTurn)
{
  bf_acp_slot_view_st stV;

  if (0u == u32Sid)
  {
    return;
  }
  if ((DM_OK == bf_acp_slot_get(u32Sid, &stV)) && (BF_ACP_ST_READY == stV.eState))
  {
    if (stV.u32ActiveTurns > 0u)
    {
      (void)bf_acp_cancel_turn(u32Sid, i64RTurn);
    }
    else
    {
      bf_acp__perm_waits_cancel_slot(u32Sid, "turn_cancelled");
    }
    return;
  }
  (void)bf_acp_stop_slot(u32Sid);
}

static void bf_acp__cancel_matched_runner(dm_io bf_acp_turn_runner_st *pstR,
                                          dm_in bool_t bEmitLocalTerminal, dm_in bool_t bIsPreempt,
                                          dm_in bool_t bResumeOldConv)
{
  uint32 u32Sid = pstR->u32SlotID;
  bf_acp_slot_st *pstSlot = (u32Sid > 0u) ? bf_acp__slot_by_id(u32Sid) : NULL;
  int64 i64RTurn = pstR->i64TurnID;
  int64 i64RConv = pstR->i64ConvID;
  int64 i64RBot = pstR->i64BotID;
  int64 i64RStart = pstR->i64StartedAtMs;
  int64 i64RMsg = pstR->i64StreamingMsgID;
  int64 i64RSeq = pstR->i64StreamingConvSeq;
  bool_t bHasPartial = (((NULL != pstR->pcReplyBuf) && (pstR->uReplyLen > 0u)) ||
                        (pstR->u32BlockCount > 0u) || (i64RMsg > 0))
                           ? DM_TRUE
                           : DM_FALSE;

  BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "RUNNER_CANCEL",
                                .i64ConvID = i64RConv,
                                .i64BotID = i64RBot,
                                .i64TurnID = i64RTurn,
                                .u32SlotID = u32Sid}),
              "preempt=%d", (int)bIsPreempt);
  if (NULL != pstSlot)
  {
    pstSlot->bLastCancelWasPreempt = bIsPreempt;
    if (DM_TRUE == pstR->bIsImplicitAsync)
    {
      pstSlot->bAsyncStreamActive = DM_FALSE;
      pstSlot->i64AsyncTurnID = 0;
      pstSlot->i64AsyncMsgID = 0;
    }
    else if ((DM_TRUE == bIsPreempt) && (DM_TRUE == bResumeOldConv))
    {
      bf_acp__preempt_mark_pending(pstSlot, pstR);
    }
  }
  if (i64RTurn > 0)
  {
    (void)gate_todo_cancel_by_turn(i64RTurn, i64RBot, "turn_cancelled");
  }
  if (DM_TRUE == bHasPartial)
  {
    /* 非空原位 UPDATE status='aborted'；空预建占位由 history.c 物理 DELETE 并推 msg_deleted */
    bf_acp__runner_finish_ex(pstR, DM_FALSE, DM_TRUE, NULL, "{}");
  }
  else
  {
    if (DM_TRUE == bEmitLocalTerminal)
    {
      int64 i64Now = bf_now_utc_ms();
      bf_acp__emit_terminal_ev(i64RConv, i64RBot, i64RTurn, i64RMsg, i64RSeq, "cancelled",
                               (i64Now >= i64RStart) ? (i64Now - i64RStart) : 0, "", "");
    }
    bf_acp__runner_clear(pstR);
    bf_acp__presence_set(i64RBot, 0, 0, "", BF_BOT_ST_IDLE);
    if ((DM_FALSE == bEmitLocalTerminal) && (NULL != g_stAcpMgr.stHooks.pfOnBotTurnIdle))
    {
      g_stAcpMgr.stHooks.pfOnBotTurnIdle(i64RBot, g_stAcpMgr.stHooks.pvUser);
    }
  }
  bf_acp__cancel_runner_slot(u32Sid, i64RTurn);
}

int bf_acp__cancel_turn_by_id_ex(dm_in int64 i64TurnID, dm_in int64 i64BotID,
                                 dm_in bool_t bIsPreempt, dm_in bool_t bResumeOldConv)
{
  uint32 u32I = 0u;
  bool_t bMatched = DM_FALSE;

  if (DM_TRUE != g_stAcpMgr.bInited)
  {
    return DM_INVALID;
  }
  if ((DM_FALSE == bIsPreempt) && (i64BotID > 0))
  {
    bf_acp_clear_preempt_resume(i64BotID);
  }
  if ((i64TurnID > 0) || (i64BotID > 0))
  {
    (void)gate_todo_cancel_by_turn(i64TurnID, i64BotID, "turn_cancelled");
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    if ((DM_TRUE != pstR->bUsed) || (DM_TRUE == pstR->bFinished))
    {
      continue;
    }
    if (!(((i64TurnID > 0) && (pstR->i64TurnID == i64TurnID)) ||
          ((i64TurnID <= 0) && (i64BotID > 0) && (pstR->i64BotID == i64BotID))))
    {
      continue;
    }
    if (DM_FALSE == bIsPreempt)
    {
      bf_acp_clear_preempt_resume(pstR->i64BotID);
    }
    bMatched = DM_TRUE;
    bf_acp__cancel_matched_runner(pstR, DM_TRUE, bIsPreempt, bResumeOldConv);
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE != pstS->bUsed) || (0u == pstS->u32ActiveTurns) ||
        (DM_TRUE == pstS->bCancellingTurn))
    {
      continue;
    }
    if (((i64TurnID > 0) && (pstS->i64ActiveTurnID == i64TurnID)) ||
        ((i64TurnID <= 0) && (i64BotID > 0) && (pstS->i64BotID == i64BotID)))
    {
      bMatched = DM_TRUE;
      pstS->bLastCancelWasPreempt = bIsPreempt;
      (void)bf_acp_cancel_turn(pstS->u32SlotID,
                               (i64TurnID > 0) ? i64TurnID : pstS->i64ActiveTurnID);
    }
  }
  return (DM_TRUE == bMatched) ? DM_OK : DM_NOT_FOUND;
}

int bf_acp_cancel_turn_by_id(dm_in int64 i64TurnID, dm_in int64 i64BotID)
{
  return bf_acp__cancel_turn_by_id_ex(i64TurnID, i64BotID, DM_FALSE, DM_FALSE);
}

int bf_acp_cancel_remote_turn(dm_in const char *pcOriginDeviceID, dm_in int64 i64OriginTurnID,
                              dm_in const char *pcBotUid)
{
  uint32 u32I = 0u;
  int64 i64TargetBotID = 0;
  bool_t bHasBotUid = ((NULL != pcBotUid) && ('\0' != pcBotUid[0])) ? DM_TRUE : DM_FALSE;
  bool_t bMatched = DM_FALSE;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pcOriginDeviceID) ||
      ('\0' == pcOriginDeviceID[0]) || ((i64OriginTurnID <= 0) && (DM_FALSE == bHasBotUid)))
  {
    return DM_INVALID;
  }
  if (DM_TRUE == bHasBotUid)
  {
    i64TargetBotID = bf_chat_bot_find_id_by_uid_cached(pcBotUid);
  }
  if (i64OriginTurnID > 0)
  {
    for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
    {
      bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
      if ((DM_TRUE != pstR->bUsed) || (DM_TRUE == pstR->bFinished) ||
          (0 != strcmp(pstR->acOriginDeviceID, pcOriginDeviceID)) ||
          (pstR->i64OriginTurnID != i64OriginTurnID))
      {
        continue;
      }
      if ((DM_TRUE == bHasBotUid) && (i64TargetBotID > 0) && (pstR->i64BotID != i64TargetBotID))
      {
        continue;
      }
      bMatched = DM_TRUE;
      bf_acp__cancel_matched_runner(pstR, DM_FALSE, DM_FALSE, DM_FALSE);
    }
  }
  if ((DM_FALSE == bMatched) && (DM_TRUE == bHasBotUid) && (i64TargetBotID > 0))
  {
    for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
    {
      bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
      if ((DM_TRUE == pstR->bUsed) && (DM_FALSE == pstR->bFinished) &&
          (pstR->i64BotID == i64TargetBotID))
      {
        bMatched = DM_TRUE;
        bf_acp__cancel_matched_runner(pstR, DM_FALSE, DM_FALSE, DM_FALSE);
      }
    }
  }
  return (DM_TRUE == bMatched) ? DM_OK : DM_NOT_FOUND;
}

void bf_acp__runner_on_cancel_settled(dm_in int64 i64BotID, dm_in int64 i64ConvID)
{
  uint32 u32I = 0u;
  bool_t bHumanPreempt = DM_FALSE;

  /* 1. 兜底收尾尚未结案的被中断 runner（非空 M1 UPDATE aborted，空占位 DELETE） */
  for (u32I = 0u; (DM_TRUE == g_stAcpMgr.bInited) && (u32I < BF_ACP_SLOT_MAX); u32I++)
  {
    bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    bool_t bHit = (((i64BotID > 0) && (pstR->i64BotID == i64BotID)) ||
                   ((i64BotID <= 0) && (i64ConvID > 0) && (pstR->i64ConvID == i64ConvID)))
                      ? DM_TRUE
                      : DM_FALSE;
    if ((DM_TRUE != pstR->bUsed) || (DM_TRUE == pstR->bFinished) ||
        (DM_TRUE == pstR->bWaitCancelSettle) || (DM_TRUE != bHit) || (DM_TRUE != pstR->bPromptSent))
    {
      continue;
    }
    bf_acp__runner_finish_ex(pstR, DM_FALSE, DM_TRUE, NULL, "{}");
  }

  /* 2. BF-676 [P1-1]: 若有人类抢占 waiter，先显式中止竞态闯入的非 dm_human bWaitCancelSettle
   * runner（防 chat_turn+runner 双死锁），再唤醒合法新 runner，最后触发人类抢占 */
  bHumanPreempt = bf_acp__has_pending_human_preempt(i64BotID);
  for (u32I = 0u; (DM_TRUE == g_stAcpMgr.bInited) && (u32I < BF_ACP_SLOT_MAX); u32I++)
  {
    bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    bool_t bHit = (((i64BotID > 0) && (pstR->i64BotID == i64BotID)) ||
                   ((i64BotID <= 0) && (i64ConvID > 0) && (pstR->i64ConvID == i64ConvID)))
                      ? DM_TRUE
                      : DM_FALSE;
    if ((DM_TRUE != pstR->bUsed) || (DM_TRUE == pstR->bFinished) ||
        (DM_TRUE != pstR->bWaitCancelSettle) || (DM_TRUE != bHit))
    {
      continue;
    }
    if ((DM_TRUE == bHumanPreempt) && (0 != strcmp(pstR->acConvKind, "dm_human")))
    {
      pstR->bWaitCancelSettle = DM_FALSE;
      bf_acp__runner_finish_ex(pstR, DM_FALSE, DM_TRUE, NULL, "{}");
      continue;
    }
    if (DM_FALSE == bf_acp__has_cancelling_slot(pstR->i64BotID, 0, NULL))
    {
      pstR->bWaitCancelSettle = DM_FALSE;
      if (pstR->u32SlotID > 0u)
      {
        const bf_acp_slot_st *pstS = bf_acp__slot_by_id(pstR->u32SlotID);
        if ((NULL != pstS) && (BF_ACP_ST_READY == pstS->eState) && (0u == pstS->u32ActiveTurns) &&
            (DM_FALSE == pstS->bCancellingTurn))
        {
          bf_acp__runner_on_slot_ready(pstR->u32SlotID);
          continue;
        }
        bf_acp__runner_bind_slot(pstR, 0u);
      }
      bf_acp__runner_prepare_session(pstR);
    }
  }
  (void)bf_acp__steer_on_cancel_settled(i64BotID, i64ConvID);
}

void bf_acp__runner_cancel_by_conv(dm_in int64 i64BotID, dm_in int64 i64ConvID)
{
  uint32 u32I = 0u;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (i64BotID <= 0))
  {
    return;
  }
  bf_acp_clear_preempt_resume(i64BotID);
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    uint32 u32Sid = 0u;
    int64 i64RTurn = 0;
    if ((DM_TRUE != pstR->bUsed) || (DM_TRUE == pstR->bFinished) || (pstR->i64BotID != i64BotID))
    {
      continue;
    }
    if ((i64ConvID > 0) && (pstR->i64ConvID != i64ConvID))
    {
      continue;
    }
    u32Sid = pstR->u32SlotID;
    i64RTurn = pstR->i64TurnID;
    bf_acp__runner_finish_ex(pstR, DM_FALSE, DM_TRUE, NULL, "{}");
    bf_acp__presence_set(i64BotID, 0, 0, "", BF_BOT_ST_IDLE);
    bf_acp__cancel_runner_slot(u32Sid, i64RTurn);
  }
}
