/**
 ******************************************************************************
 * @file    bf_api_acp_preempt.c
 * @brief   BF-622 F-1a 跨窗抢话让路（原子 interrupt_and_send 栅栏）与人类轮后
 *          自动续跑状态机。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.preempt"

#include "bf_api_acp_priv.h"
#include "common/bf_dfx_log.h"
#include "svc/sched/bf_svc_sched.h"

#include <stdio.h>
#include <string.h>

/* ========================================================================== */
/* 1. 跨窗抢话续跑挂起标记与人类轮后自动续跑                                  */
/* ========================================================================== */

void bf_acp__preempt_mark_pending(dm_io bf_acp_slot_st *pstSlot,
                                  dm_in const bf_acp_turn_runner_st *pstRun)
{
  if ((NULL == pstSlot) || (NULL == pstRun) || (pstRun->i64ConvID <= 0))
  {
    return;
  }
  /* P1-3 铁律：仅允许记录 conv_kind != "dm_human"，且已有 bPending 时严禁覆写 */
  if (DM_TRUE == pstSlot->stPreemptResume.bPending)
  {
    return;
  }
  if (('\0' == pstRun->acConvKind[0]) || (0 == strcmp(pstRun->acConvKind, "dm_human")))
  {
    return;
  }
  memset(&pstSlot->stPreemptResume, 0, sizeof(pstSlot->stPreemptResume));
  pstSlot->stPreemptResume.bPending = DM_TRUE;
  pstSlot->stPreemptResume.i64ConvID = pstRun->i64ConvID;
  pstSlot->stPreemptResume.i64PrevTurnID = pstRun->i64TurnID;
  pstSlot->stPreemptResume.i64PrevMsgID = pstRun->i64StreamingMsgID;
  bf_acp__copy_str(pstSlot->stPreemptResume.acConvKind, sizeof(pstSlot->stPreemptResume.acConvKind),
                   pstRun->acConvKind);
  pstSlot->stPreemptResume.u64PreemptedMonoMs = (uint64)bf_now_mono_ms();
}

void bf_acp_clear_preempt_resume(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (i64BotID <= 0))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE == pstS->bUsed) && (pstS->i64BotID == i64BotID))
    {
      memset(&pstS->stPreemptResume, 0, sizeof(pstS->stPreemptResume));
      pstS->bLastCancelWasPreempt = DM_FALSE;
    }
  }
}

void bf_acp__preempt_maybe_resume_after_human(dm_in int64 i64BotID, dm_in int64 i64FinishedConvID,
                                              dm_in const char *pcFinishedStatus)
{
  uint32 u32I = 0u;
  uint64 u64Now = (uint64)bf_now_mono_ms();

  if ((DM_TRUE != g_stAcpMgr.bInited) || (i64BotID <= 0))
  {
    return;
  }
  if ((NULL == pcFinishedStatus) || (0 != strcmp(pcFinishedStatus, "done")))
  {
    if ((NULL != pcFinishedStatus) && (0 == strcmp(pcFinishedStatus, "error")))
    {
      bf_acp_clear_preempt_resume(i64BotID);
    }
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    int64 i64ResumeConv = 0;
    char acBody[384];
    bf_chat_msg_send_in_st stSend;

    if ((DM_TRUE != pstS->bUsed) || (pstS->i64BotID != i64BotID) ||
        (DM_TRUE != pstS->stPreemptResume.bPending))
    {
      continue;
    }
    if (pstS->stPreemptResume.i64ConvID == i64FinishedConvID)
    {
      continue;
    }
    if ((pstS->stPreemptResume.u64PreemptedMonoMs > 0u) &&
        (u64Now >= pstS->stPreemptResume.u64PreemptedMonoMs) &&
        ((u64Now - pstS->stPreemptResume.u64PreemptedMonoMs) >= BF_ACP_PREEMPT_RESUME_EXPIRE_MS))
    {
      memset(&pstS->stPreemptResume, 0, sizeof(pstS->stPreemptResume));
      continue;
    }
    i64ResumeConv = pstS->stPreemptResume.i64ConvID;
    memset(&pstS->stPreemptResume, 0, sizeof(pstS->stPreemptResume));
    (void)snprintf(
        acBody, sizeof(acBody),
        "[RESUME_AFTER_HUMAN_PREEMPT prev_conv_id=%lld] "
        "\xE5\x88\x9A\xE6\x89\x8D\xE4\xBA\xBA\xE7\xB1\xBB\xE5\x9C\xA8\xE4\xB8\xBB\xE7\xAA\x97"
        "\xE4\xB8\xB4\xE6\x97\xB6\xE6\x8F\x92\xE8\xAF\x9D\xE5\xB7\xB2\xE5\x9B\x9E\xE5\xA4\x8D"
        "\xE5\xAE\x8C\xE6\xAF\x95\xE3\x80\x82\xE5\xA6\x82\xE6\x9E\x9C\xE5\x88\x9A\xE6\x89\x8D"
        "\xE4\xBA\xBA\xE7\xB1\xBB\xE7\x9A\x84\xE6\x96\xB0\xE6\x8C\x87\xE4\xBB\xA4\xE5\xB7\xB2"
        "\xE5\x8F\x96\xE6\xB6\x88\xE6\x88\x96\xE6\x94\xB9\xE5\x8F\x98\xE4\xBA\x86\xE6\x9C\xAC"
        "\xE7\xAA\x97\xE5\x8F\xA3\xE5\x8E\x9F\xE5\xAE\x9A\xE4\xBB\xBB\xE5\x8A\xA1\xEF\xBC\x8C"
        "\xE8\xAF\xB7\xE7\xAE\x80\xE7\x9F\xAD\xE5\x9B\x9E\xE5\xA4\x8D\xE2\x80\x9C\xE5\xB7\xB2"
        "\xE6\x8C\x89\xE6\x96\xB0\xE6\x8C\x87\xE4\xBB\xA4\xE5\x8F\x96\xE6\xB6\x88\xE2\x80\x9D"
        "\xE5\x8D\xB3\xE5\x8F\xAF\xEF\xBC\x9B\xE5\x90\xA6\xE5\x88\x99\xE8\xAF\xB7\xE7\x9B\xB4"
        "\xE6\x8E\xA5\xE6\x8E\xA5\xE7\x9D\x80\xE5\xAE\x8C\xE6\x88\x90\xE5\x88\x9A\xE6\x89\x8D"
        "\xE4\xB8\xAD\xE6\x96\xAD\xE7\x9A\x84\xE5\xB7\xA5\xE4\xBD\x9C\xE3\x80\x82",
        (long long)i64ResumeConv);
    memset(&stSend, 0, sizeof(stSend));
    stSend.i64ConvID = i64ResumeConv;
    stSend.pcSenderType = "system";
    stSend.pcBodyText = acBody;
    (void)bf_chat_msg_send(&stSend, NULL, NULL);
    return;
  }
}

/* ========================================================================== */
/* 2. 原子 interrupt_and_send（cancel -> settle -> 仅派发目标消息）            */
/* ========================================================================== */

typedef struct bf_acp_interrupt_waiter
{
  bool_t bUsed;
  uint32 u32Epoch;
  int64 i64BotID;
  int64 i64ConvID;
  int64 i64MsgID;
  bool_t bExactSingleOnly;
  bool_t bDbCancelDone;
  bool_t bSlotSettleDone;
  bool_t bRemoteCancelPending;
  uint32 u32RemoteCancelTimerID;
} bf_acp_interrupt_waiter_st;

typedef struct bf_acp_int_db_ctx
{
  uint32 u32Epoch;
  uint32 u32Idx;
} bf_acp_int_db_ctx_st;

typedef struct bf_acp_preempt_rcancel_ctx
{
  uint32 u32Epoch;
  uint32 u32Idx;
  int64 i64BotID;
} bf_acp_preempt_rcancel_ctx_st;

static bf_acp_interrupt_waiter_st g_astInterruptWaiters[BF_ACP_SLOT_MAX];

static void bf_acp__waiter_clear(dm_io bf_acp_interrupt_waiter_st *pstW)
{
  if (NULL == pstW)
  {
    return;
  }
  if (0u != pstW->u32RemoteCancelTimerID)
  {
    (void)sched_cancel(pstW->u32RemoteCancelTimerID);
    pstW->u32RemoteCancelTimerID = 0u;
  }
  memset(pstW, 0, sizeof(*pstW));
}

typedef struct bf_acp_preempt_disp_ctx
{
  uint32 u32Epoch;
  int64 i64BotID;
  int64 i64ConvID;
  int64 i64MsgID;
} bf_acp_preempt_disp_ctx_st;

static bf_dfx_rl_bucket_st s_stPreemptDispRl;

bool_t bf_acp__has_pending_human_preempt(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  if ((DM_TRUE != g_stAcpMgr.bInited) || (i64BotID <= 0))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    if ((DM_TRUE == g_astInterruptWaiters[u32I].bUsed) &&
        (g_astInterruptWaiters[u32I].i64BotID == i64BotID))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

void bf_acp__steer_reset_all(void)
{
  uint32 u32I = 0u;

  bf_acp__rstream_cache_reset_all();
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    if (DM_TRUE == g_astInterruptWaiters[u32I].bUsed)
    {
      bf_chat_mailbox_clear_preempt(g_astInterruptWaiters[u32I].i64BotID,
                                    g_astInterruptWaiters[u32I].i64ConvID);
    }
    bf_acp__waiter_clear(&g_astInterruptWaiters[u32I]);
  }
}

static void bf_acp__preempt_dispatch_fail_fallback(dm_in uint32 u32Epoch, dm_in int64 i64BotID,
                                                   dm_in int64 i64ConvID, dm_in int64 i64MsgID,
                                                   dm_in int iRc)
{
  bf_dfx_ctx_st stDfx = {0};
  stDfx.pcOp = "PREEMPT_DISPATCH_FAIL";
  stDfx.i64ConvID = i64ConvID;
  stDfx.i64BotID = i64BotID;
  stDfx.i32Rc = iRc;
  BF_DFX_WARN_RL(&s_stPreemptDispRl, 60000ULL, 5u, &stDfx,
                 "preempt dispatch failed conv=%lld bot=%lld msg=%lld rc=%d", (long long)i64ConvID,
                 (long long)i64BotID, (long long)i64MsgID, iRc);
  bf_chat_mailbox_clear_preempt(i64BotID, i64ConvID);
  if ((DM_TRUE == g_stAcpMgr.bInited) && (u32Epoch == g_stAcpMgr.u32MgrEpoch))
  {
    (void)bf_chat_dispatch_queued(i64ConvID, i64BotID, "turn_cancel", NULL, NULL);
  }
}

static void bf_acp__on_preempt_dispatch_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_acp_preempt_disp_ctx_st *pstC = (bf_acp_preempt_disp_ctx_st *)pvUser;
  uint32 u32Epoch = 0u;
  int64 i64BotID = 0;
  int64 i64ConvID = 0;
  int64 i64MsgID = 0;

  if (NULL == pstC)
  {
    return;
  }
  u32Epoch = pstC->u32Epoch;
  i64BotID = pstC->i64BotID;
  i64ConvID = pstC->i64ConvID;
  i64MsgID = pstC->i64MsgID;
  dm_free_tag(pstC);
  if (DM_OK != iRc)
  {
    bf_acp__preempt_dispatch_fail_fallback(u32Epoch, i64BotID, i64ConvID, i64MsgID, iRc);
  }
}

static bool_t bf_acp__interrupt_try_fire(dm_in uint32 u32Idx)
{
  bf_acp_interrupt_waiter_st *pstW = NULL;
  bf_acp_preempt_disp_ctx_st *pstDispCtx = NULL;
  uint32 u32Epoch = 0u;
  int64 i64ConvID = 0;
  int64 i64BotID = 0;
  int64 i64MsgID = 0;
  bool_t bExactSingleOnly = DM_FALSE;
  int iRc = DM_OK;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (u32Idx >= BF_ACP_SLOT_MAX))
  {
    return DM_FALSE;
  }
  pstW = &g_astInterruptWaiters[u32Idx];
  if ((DM_TRUE != pstW->bUsed) || (DM_TRUE != pstW->bDbCancelDone) ||
      (DM_TRUE != pstW->bSlotSettleDone) || (DM_TRUE == pstW->bRemoteCancelPending))
  {
    return DM_FALSE;
  }
  if (DM_TRUE == bf_acp__has_cancelling_slot(pstW->i64BotID, 0, NULL))
  {
    return DM_FALSE;
  }
  u32Epoch = pstW->u32Epoch;
  i64ConvID = pstW->i64ConvID;
  i64BotID = pstW->i64BotID;
  i64MsgID = pstW->i64MsgID;
  bExactSingleOnly = pstW->bExactSingleOnly;
  bf_acp__waiter_clear(pstW);
  bf_acp__async_fence_bot_other_slots(i64BotID, 0u, "human_preempt");
  pstDispCtx =
      (bf_acp_preempt_disp_ctx_st *)dm_calloc_tag(1u, sizeof(*pstDispCtx), DM_MEM_TAG_SCENARIO);
  if (NULL == pstDispCtx)
  {
    bf_acp__preempt_dispatch_fail_fallback(u32Epoch, i64BotID, i64ConvID, i64MsgID, DM_ALLOC);
    return DM_FALSE;
  }
  pstDispCtx->u32Epoch = u32Epoch;
  pstDispCtx->i64BotID = i64BotID;
  pstDispCtx->i64ConvID = i64ConvID;
  pstDispCtx->i64MsgID = i64MsgID;
  if (DM_TRUE == bExactSingleOnly)
  {
    iRc = bf_chat_dispatch_single_msg_ex(i64ConvID, i64BotID, i64MsgID, DM_TRUE,
                                         bf_acp__on_preempt_dispatch_done, pstDispCtx);
  }
  else
  {
    iRc = bf_chat_dispatch_single_msg(i64ConvID, i64BotID, i64MsgID,
                                      bf_acp__on_preempt_dispatch_done, pstDispCtx);
  }
  if (DM_OK != iRc)
  {
    dm_free_tag(pstDispCtx);
    bf_acp__preempt_dispatch_fail_fallback(u32Epoch, i64BotID, i64ConvID, i64MsgID, iRc);
    return DM_FALSE;
  }
  return DM_TRUE;
}

static void bf_acp__on_interrupt_db_cancel_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_acp_int_db_ctx_st *pstC = (bf_acp_int_db_ctx_st *)pvUser;
  uint32 u32Idx = 0u;
  uint32 u32Epoch = 0u;

  if (NULL == pstC)
  {
    return;
  }
  u32Idx = pstC->u32Idx;
  u32Epoch = pstC->u32Epoch;
  dm_free_tag(pstC);
  if ((DM_TRUE != g_stAcpMgr.bInited) || (u32Epoch != g_stAcpMgr.u32MgrEpoch) ||
      (u32Idx >= BF_ACP_SLOT_MAX) || (DM_TRUE != g_astInterruptWaiters[u32Idx].bUsed))
  {
    return;
  }
  if (DM_OK != iRc)
  {
    int64 i64BotID = g_astInterruptWaiters[u32Idx].i64BotID;
    int64 i64ConvID = g_astInterruptWaiters[u32Idx].i64ConvID;
    bf_acp__waiter_clear(&g_astInterruptWaiters[u32Idx]);
    bf_chat_mailbox_clear_preempt(i64BotID, i64ConvID);
    return;
  }
  g_astInterruptWaiters[u32Idx].bDbCancelDone = DM_TRUE;
  (void)bf_acp__interrupt_try_fire(u32Idx);
}

void bf_acp__preempt_on_remote_cancel_ack(dm_in int64 i64BotID, dm_in int iRc)
{
  uint32 u32I = 0u;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (i64BotID <= 0))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_interrupt_waiter_st *pstW = &g_astInterruptWaiters[u32I];
    if ((DM_TRUE != pstW->bUsed) || (pstW->i64BotID != i64BotID) ||
        (DM_TRUE != pstW->bRemoteCancelPending))
    {
      continue;
    }
    if (0u != pstW->u32RemoteCancelTimerID)
    {
      (void)sched_cancel(pstW->u32RemoteCancelTimerID);
      pstW->u32RemoteCancelTimerID = 0u;
    }
    pstW->bRemoteCancelPending = DM_FALSE;
    if ((DM_OK == iRc) || (DM_NOT_FOUND == iRc))
    {
      pstW->bSlotSettleDone = DM_TRUE;
      (void)bf_acp__interrupt_try_fire(u32I);
    }
    else
    {
      int64 i64WBot = pstW->i64BotID;
      int64 i64WConv = pstW->i64ConvID;
      bf_dfx_ctx_st stDfx = {.pcOp = "ACP_PREEMPT_RCANCEL_FAIL",
                             .i64ConvID = i64WConv,
                             .i64BotID = i64WBot,
                             .i32Rc = iRc};
      BF_DFX_WARN(&stDfx, "remote cancel ack failed; aborting blind dispatch");
      bf_acp__waiter_clear(pstW);
      bf_chat_mailbox_clear_preempt(i64WBot, i64WConv);
    }
  }
}

static void bf_acp__on_preempt_remote_cancel_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_acp_preempt_rcancel_ctx_st *pstC = (bf_acp_preempt_rcancel_ctx_st *)pvUser;
  uint32 u32Epoch = 0u;
  uint32 u32Idx = BF_ACP_SLOT_MAX;
  int64 i64BotID = 0;

  if (NULL == pstC)
  {
    return;
  }
  u32Epoch = pstC->u32Epoch;
  u32Idx = pstC->u32Idx;
  i64BotID = pstC->i64BotID;
  dm_free_tag(pstC);
  if ((DM_TRUE != g_stAcpMgr.bInited) || (u32Epoch != g_stAcpMgr.u32MgrEpoch) ||
      (u32Idx >= BF_ACP_SLOT_MAX) || (DM_TRUE != g_astInterruptWaiters[u32Idx].bUsed) ||
      (g_astInterruptWaiters[u32Idx].i64BotID != i64BotID))
  {
    return;
  }
  bf_acp__preempt_on_remote_cancel_ack(i64BotID, iRc);
}

static void bf_acp__on_preempt_rcancel_timeout(dm_in const bf_sched_fire_ctx_st *pstCtx,
                                               dm_io void *pvUser)
{
  uint32 u32Idx = (uint32)(uintptr_t)pvUser;

  (void)pstCtx;
  if ((DM_TRUE != g_stAcpMgr.bInited) || (u32Idx >= BF_ACP_SLOT_MAX))
  {
    return;
  }
  if ((DM_TRUE == g_astInterruptWaiters[u32Idx].bUsed) &&
      (DM_TRUE == g_astInterruptWaiters[u32Idx].bRemoteCancelPending))
  {
    g_astInterruptWaiters[u32Idx].u32RemoteCancelTimerID = 0u;
    bf_acp__preempt_on_remote_cancel_ack(g_astInterruptWaiters[u32Idx].i64BotID, DM_TIMEOUT);
  }
}

bool_t bf_acp__steer_on_cancel_settled(dm_in int64 i64BotID, dm_in int64 i64ConvID)
{
  uint32 u32I = 0u;
  bool_t bFired = DM_FALSE;

  for (u32I = 0u; (DM_TRUE == g_stAcpMgr.bInited) && (u32I < BF_ACP_SLOT_MAX); u32I++)
  {
    bf_acp_interrupt_waiter_st *pstW = &g_astInterruptWaiters[u32I];
    bool_t bHit = (((i64BotID > 0) && (pstW->i64BotID == i64BotID)) ||
                   ((i64BotID <= 0) && (i64ConvID > 0) && (pstW->i64ConvID == i64ConvID)))
                      ? DM_TRUE
                      : DM_FALSE;
    if ((DM_TRUE != pstW->bUsed) || (DM_TRUE != bHit) || (DM_TRUE == pstW->bRemoteCancelPending))
    {
      continue;
    }
    pstW->bSlotSettleDone = DM_TRUE;
    if (DM_TRUE == bf_acp__interrupt_try_fire(u32I))
    {
      bFired = DM_TRUE;
    }
  }
  return bFired;
}

int bf_acp_arm_preempt_for_human(dm_in int64 i64OldTurnID, dm_in int64 i64BotID,
                                 dm_in int64 i64NewConvID, dm_in int64 i64NewMsgID,
                                 dm_in bool_t bResumeOldConv, dm_io void *pvUser)
{
  uint32 u32I = 0u;
  uint32 u32Idx = BF_ACP_SLOT_MAX;
  int iLocalRc = DM_NOT_FOUND;
  bool_t bSlotCancelling = DM_FALSE;
  bool_t bRemotePending = DM_FALSE;
  bool_t bExactSingleOnly = DM_FALSE;
  bf_acp_int_db_ctx_st *pstCtx = NULL;
  int iRc = DM_OK;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (i64NewConvID <= 0) || (i64BotID <= 0))
  {
    return DM_INVALID;
  }
  /* BF-639 P0-12: reject explicit non-human / task_chain preempt attempts */
  if ((NULL != pvUser) && (0 == strcmp((const char *)pvUser, "non_human")))
  {
    return DM_PERM;
  }
  bExactSingleOnly = bf_chat_promote_consume_exact_single(i64BotID, i64NewConvID, i64NewMsgID);
  /* BF-676 [P1-2]: 每 Bot 至多 1 个活跃 waiter；同 Bot 再次/跨窗抢占原地复用并立即返回 */
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_interrupt_waiter_st *pstW = &g_astInterruptWaiters[u32I];
    if ((DM_TRUE == pstW->bUsed) && (pstW->i64BotID == i64BotID))
    {
      pstW->i64ConvID = i64NewConvID;
      pstW->i64MsgID = i64NewMsgID;
      pstW->bExactSingleOnly = bExactSingleOnly;
      (void)bf_acp__interrupt_try_fire(u32I);
      return DM_OK;
    }
    if ((BF_ACP_SLOT_MAX == u32Idx) && (DM_TRUE != pstW->bUsed))
    {
      u32Idx = u32I;
    }
  }
  if (u32Idx >= BF_ACP_SLOT_MAX)
  {
    bf_chat_mailbox_clear_preempt(i64BotID, i64NewConvID);
    return DM_BUSY;
  }

  /* BF-639 P0-12: log waste telemetry when a live turn is preempted */
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE == pstS->bUsed) && (pstS->i64BotID == i64BotID) && (pstS->u32ActiveTurns > 0u))
    {
      int64 i64Elapsed = (pstS->i64TurnStartMs > 0) ? (bf_now_utc_ms() - pstS->i64TurnStartMs) : 0;
      bf_dfx_ctx_st stDfx = {.pcOp = "ACP_PREEMPT_WASTE",
                             .i64ConvID = pstS->i64ConvID,
                             .i64BotID = i64BotID,
                             .i64Ms = (i64Elapsed > 0) ? i64Elapsed : 0};
      BF_DFX_WARN(&stDfx, "old_turn=%lld used_tokens=%llu new_conv=%lld", (long long)i64OldTurnID,
                  (unsigned long long)pstS->u64LastUsedTokens, (long long)i64NewConvID);
      break;
    }
  }

  iLocalRc = bf_acp__cancel_turn_by_id_ex(i64OldTurnID, i64BotID, DM_TRUE, bResumeOldConv);
  bSlotCancelling = bf_acp__has_cancelling_slot(i64BotID, 0, NULL);

  g_astInterruptWaiters[u32Idx].bUsed = DM_TRUE;
  g_astInterruptWaiters[u32Idx].u32Epoch = g_stAcpMgr.u32MgrEpoch;
  g_astInterruptWaiters[u32Idx].i64BotID = i64BotID;
  g_astInterruptWaiters[u32Idx].i64ConvID = i64NewConvID;
  g_astInterruptWaiters[u32Idx].i64MsgID = i64NewMsgID;
  g_astInterruptWaiters[u32Idx].bExactSingleOnly = bExactSingleOnly;
  g_astInterruptWaiters[u32Idx].bDbCancelDone = DM_FALSE;
  g_astInterruptWaiters[u32Idx].bSlotSettleDone = DM_FALSE;
  g_astInterruptWaiters[u32Idx].bRemoteCancelPending = DM_FALSE;
  g_astInterruptWaiters[u32Idx].u32RemoteCancelTimerID = 0u;

  if ((DM_OK != iLocalRc) && (NULL != g_stAcpMgr.stHooks.pfRemoteCancelAsync))
  {
    bf_acp_preempt_rcancel_ctx_st *pstRCtx =
        (bf_acp_preempt_rcancel_ctx_st *)dm_calloc_tag(1u, sizeof(*pstRCtx), DM_MEM_TAG_SCENARIO);
    bf_sched_job_req_st stTmo;
    int iRC = DM_OK;
    if (NULL == pstRCtx)
    {
      bf_acp__waiter_clear(&g_astInterruptWaiters[u32Idx]);
      bf_chat_mailbox_clear_preempt(i64BotID, i64NewConvID);
      return DM_ALLOC;
    }
    pstRCtx->u32Epoch = g_stAcpMgr.u32MgrEpoch;
    pstRCtx->u32Idx = u32Idx;
    pstRCtx->i64BotID = i64BotID;
    g_astInterruptWaiters[u32Idx].bRemoteCancelPending = DM_TRUE;
    memset(&stTmo, 0, sizeof(stTmo));
    stTmo.pcKey = "acp.preempt.rcancel.tmo";
    stTmo.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
    stTmo.u32DelayMs = BF_ACP_CANCEL_GRACE_MS;
    stTmo.pfCb = bf_acp__on_preempt_rcancel_timeout;
    stTmo.pvUser = (void *)(uintptr_t)u32Idx;
    (void)sched_schedule(&stTmo, &g_astInterruptWaiters[u32Idx].u32RemoteCancelTimerID);
    bRemotePending = DM_TRUE;
    iRC = g_stAcpMgr.stHooks.pfRemoteCancelAsync("", i64OldTurnID, i64BotID, "",
                                                 bf_acp__on_preempt_remote_cancel_done, pstRCtx,
                                                 g_stAcpMgr.stHooks.pvUser);
    if (DM_OK != iRC)
    {
      dm_free_tag(pstRCtx);
      bf_acp__waiter_clear(&g_astInterruptWaiters[u32Idx]);
      bf_chat_mailbox_clear_preempt(i64BotID, i64NewConvID);
      return iRC;
    }
  }
  else
  {
    if ((DM_OK != iLocalRc) && (NULL != g_stAcpMgr.stHooks.pfRemoteCancel))
    {
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "PREEMPT_LEGACY_CANCEL", .i64BotID = i64BotID}), NULL);
      (void)g_stAcpMgr.stHooks.pfRemoteCancel(i64OldTurnID, i64BotID, g_stAcpMgr.stHooks.pvUser);
    }
    g_astInterruptWaiters[u32Idx].bSlotSettleDone =
        (DM_TRUE == bSlotCancelling) ? DM_FALSE : DM_TRUE;
  }

  /* If pfRemoteCancelAsync synchronously failed/aborted the waiter, do not proceed */
  if ((DM_TRUE == bRemotePending) && (DM_TRUE != g_astInterruptWaiters[u32Idx].bUsed))
  {
    bf_chat_mailbox_clear_preempt(i64BotID, i64NewConvID);
    return DM_TIMEOUT;
  }

  pstCtx = (bf_acp_int_db_ctx_st *)dm_calloc_tag(1u, sizeof(*pstCtx), DM_MEM_TAG_SCENARIO);
  if (NULL == pstCtx)
  {
    bf_acp__waiter_clear(&g_astInterruptWaiters[u32Idx]);
    bf_chat_mailbox_clear_preempt(i64BotID, i64NewConvID);
    return DM_ALLOC;
  }
  pstCtx->u32Epoch = g_stAcpMgr.u32MgrEpoch;
  pstCtx->u32Idx = u32Idx;

  iRc = bf_chat_turn_cancel(i64OldTurnID, i64BotID, bf_acp__on_interrupt_db_cancel_done, pstCtx);
  if (DM_OK != iRc)
  {
    bf_acp__waiter_clear(&g_astInterruptWaiters[u32Idx]);
    bf_chat_mailbox_clear_preempt(i64BotID, i64NewConvID);
    dm_free_tag(pstCtx);
  }
  return iRc;
}
