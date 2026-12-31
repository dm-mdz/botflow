/**
 ******************************************************************************
 * @file    bf_biz_chat_mailbox.c
 * @brief   BF-639 P0-12 Primary Per-Bot Actor Mailbox：
 *          - 维护单 Bot 权威在途租约表并融合 M2 push_presence_get 跨节点忙碌态；
 *          - 为 msg_send / dispatch_queued / dispatch_single / msg_continue 提供唯一
 *            原子入站裁决门 bf_chat_mailbox_admit_db；
 *          - 严格保证 SYSTEM_WAKEUP（task_chain/批次/日程/决策/bot-to-bot）永不中断
 *            活跃轮次，自动合并至 chat_unread_pending 并在活跃轮次归位 IDLE 后排空。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.mailbox"

#include "bf_biz_chat_priv.h"
#include "bf_biz_chat_uid.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"

#include <dm/log.h>

#include <stdio.h>
#include <string.h>

#define BF_CHAT_MAILBOX_MAX 256u
#define BF_CHAT_MB_PREEMPT_TTL_MS 15000ULL
#define BF_CHAT_MB_RETIRING_CAP 256u
#define BF_CHAT_DRAIN_RETRY_MAX 32u
#define BF_CHAT_DRAIN_RETRY_ATTEMPTS 3u

typedef enum bf_chat_mb_state
{
  BF_MB_IDLE = 0,
  BF_MB_ACTIVE = 1,
  BF_MB_CANCELLING = 2
} bf_chat_mb_state_en;

typedef struct bf_chat_mb_lease
{
  bool_t bUsed;
  bool_t bLaunchReserved;
  int64 i64BotID;
  char acBotUID[BF_CHAT_UID_CAP];
  int64 i64ActiveTurnID;
  char acActiveTurnUID[128];
  int64 i64ActiveConvID;
  char acExecDeviceID[BF_CHAT_DEV_CAP];
  bf_chat_mb_state_en eState;
  uint64 u64UpdatedMonoMs;
  int64 i64PreemptConvID;
  int64 i64PreemptMsgID;
  uint64 u64PreemptSetMonoMs;
} bf_chat_mb_lease_st;

typedef struct bf_chat_drain_retry_ent
{
  bool_t bUsed;
  int64 i64BotID;
  int64 i64ConvID;
  uint32 u32JobID;
  uint8 u8Attempt;
  char acTrigger[32];
} bf_chat_drain_retry_ent_st;

typedef struct bf_chat_drain_cb_ctx
{
  int64 i64ConvID;
  int64 i64BotID;
  char acTrigger[32];
} bf_chat_drain_cb_ctx_st;

static bf_chat_mb_lease_st g_astMailbox[BF_CHAT_MAILBOX_MAX];
static uint32 g_u32MailboxGen = 1u;
static bf_chat_drain_retry_ent_st g_astDrainRetries[BF_CHAT_DRAIN_RETRY_MAX];
static bf_push_presence_st s_astPresScratch[BF_PUSH_BOT_MAX];
static bf_chat_bot_retiring_fn g_pfBotRetiring = NULL;
static bf_chat_bot_retiring_list_fn g_pfBotRetiringList = NULL;

void bf_chat_set_bot_retiring_hook(dm_in bf_chat_bot_retiring_fn pfFn)
{
  g_pfBotRetiring = pfFn;
}

void bf_chat_set_bot_retiring_list_hook(dm_in bf_chat_bot_retiring_list_fn pfFn)
{
  g_pfBotRetiringList = pfFn;
}

bool_t bf_chat__is_bot_retiring(dm_in int64 i64BotID)
{
  return ((i64BotID > 0) && (NULL != g_pfBotRetiring)) ? g_pfBotRetiring(i64BotID) : DM_FALSE;
}

bool_t bf_chat__is_bot_retiring_or_handoff(dm_in int64 i64BotID)
{
  return (bf_chat__is_bot_retiring(i64BotID) || bf_chat_is_bot_handoff_busy(i64BotID)) ? DM_TRUE
                                                                                       : DM_FALSE;
}

bool_t bf_chat__snap_bot_retiring(dm_in const bf_chat_rt_snap_st *pstSnap, dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  if ((NULL == pstSnap) || (i64BotID <= 0))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < pstSnap->u32BotCount; u32I++)
  {
    if (pstSnap->astBots[u32I].i64BotID == i64BotID)
    {
      return pstSnap->astBots[u32I].bBotRetiring;
    }
  }
  return DM_FALSE;
}

static bool_t bf_mb__pres_is_busy(dm_in bf_bot_presence_state_et eState)
{
  switch (eState)
  {
  case BF_BOT_ST_QUEUED:
  case BF_BOT_ST_STARTING:
  case BF_BOT_ST_STREAMING:
  case BF_BOT_ST_CANCELLING:
  case BF_BOT_ST_THINKING:
  case BF_BOT_ST_TOOL_CALLING:
  case BF_BOT_ST_WAITING_USER:
    return DM_TRUE;
  default:
    return DM_FALSE;
  }
}

static bf_chat_mb_lease_st *bf_mb__find(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  if (i64BotID <= 0)
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_CHAT_MAILBOX_MAX; u32I++)
  {
    if ((DM_TRUE == g_astMailbox[u32I].bUsed) && (g_astMailbox[u32I].i64BotID == i64BotID))
    {
      return &g_astMailbox[u32I];
    }
  }
  return NULL;
}

static int64 bf_mb__slot_preempt_conv(dm_io bf_chat_mb_lease_st *pstL, dm_in uint64 u64Now)
{
  if ((NULL == pstL) || (pstL->i64PreemptConvID <= 0))
  {
    return 0;
  }
  if ((u64Now >= pstL->u64PreemptSetMonoMs) &&
      ((u64Now - pstL->u64PreemptSetMonoMs) >= BF_CHAT_MB_PREEMPT_TTL_MS))
  {
    pstL->i64PreemptConvID = 0;
    pstL->i64PreemptMsgID = 0;
    pstL->u64PreemptSetMonoMs = 0u;
    return 0;
  }
  return pstL->i64PreemptConvID;
}

static bf_chat_mb_lease_st *bf_mb__alloc(dm_in int64 i64BotID)
{
  bf_chat_mb_lease_st *pstSlot = bf_mb__find(i64BotID);
  uint64 u64Now = (uint64)bf_now_mono_ms();
  uint32 u32I = 0u;

  if (NULL != pstSlot)
  {
    return pstSlot;
  }
  for (u32I = 0u; u32I < BF_CHAT_MAILBOX_MAX; u32I++)
  {
    if (DM_FALSE == g_astMailbox[u32I].bUsed)
    {
      pstSlot = &g_astMailbox[u32I];
      break;
    }
    if ((NULL == pstSlot) && (BF_MB_IDLE == g_astMailbox[u32I].eState) &&
        (0 == bf_mb__slot_preempt_conv(&g_astMailbox[u32I], u64Now)))
    {
      pstSlot = &g_astMailbox[u32I];
    }
  }
  if (NULL == pstSlot)
  {
    return NULL;
  }
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->i64BotID = i64BotID;
  pstSlot->eState = BF_MB_IDLE;
  return pstSlot;
}

void bf_chat_mailbox_reset(void)
{
  uint32 u32I = 0u;
  g_u32MailboxGen++;
  for (u32I = 0u; u32I < BF_CHAT_DRAIN_RETRY_MAX; u32I++)
  {
    if ((DM_TRUE == g_astDrainRetries[u32I].bUsed) && (g_astDrainRetries[u32I].u32JobID > 0u))
    {
      (void)sched_cancel(g_astDrainRetries[u32I].u32JobID);
    }
  }
  memset(g_astDrainRetries, 0, sizeof(g_astDrainRetries));
  memset(g_astMailbox, 0, sizeof(g_astMailbox));
}

uint32 bf_chat_mailbox_gen(void)
{
  return g_u32MailboxGen;
}

static void bf_mb__snap_add_dev(dm_io bf_chat_rt_snap_st *pstSnap, dm_in const char *pcDev)
{
  uint32 u32I = 0u;
  if ((NULL == pstSnap) || (NULL == pcDev) || ('\0' == pcDev[0]) || (0 == strcmp(pcDev, "local")) ||
      (0 == strcmp(pcDev, pstSnap->acLocalDeviceID)))
  {
    return;
  }
  for (u32I = 0u; u32I < pstSnap->u32DevCount; u32I++)
  {
    if (0 == strcmp(pstSnap->astDevs[u32I].acDeviceID, pcDev))
    {
      return;
    }
  }
  if (pstSnap->u32DevCount >= BF_CHAT_DEV_SNAP_MAX)
  {
    pstSnap->bDevSnapTruncated = DM_TRUE;
    return;
  }
  bf_chat__copy_str(pstSnap->astDevs[pstSnap->u32DevCount].acDeviceID,
                    sizeof(pstSnap->astDevs[0].acDeviceID), pcDev);
  pstSnap->astDevs[pstSnap->u32DevCount].bOnline = bf_chat__is_device_online(pcDev);
  pstSnap->u32DevCount++;
}

void bf_chat_mailbox_snap_force_dev(dm_io bf_chat_rt_snap_st *pstSnap, dm_in const char *pcDev,
                                    dm_in bool_t bOnline)
{
  uint32 u32I = 0u;
  if ((NULL == pstSnap) || (NULL == pcDev) || ('\0' == pcDev[0]) || (0 == strcmp(pcDev, "local")) ||
      (0 == strcmp(pcDev, pstSnap->acLocalDeviceID)))
  {
    return;
  }
  for (u32I = 0u; u32I < pstSnap->u32DevCount; u32I++)
  {
    if (0 == strcmp(pstSnap->astDevs[u32I].acDeviceID, pcDev))
    {
      pstSnap->astDevs[u32I].bOnline = bOnline;
      return;
    }
  }
  u32I = (pstSnap->u32DevCount < BF_CHAT_DEV_SNAP_MAX) ? (pstSnap->u32DevCount++)
                                                       : (BF_CHAT_DEV_SNAP_MAX - 1u);
  bf_chat__copy_str(pstSnap->astDevs[u32I].acDeviceID, sizeof(pstSnap->astDevs[0].acDeviceID),
                    pcDev);
  pstSnap->astDevs[u32I].bOnline = bOnline;
}

static void bf_mb__snap_add_bot(dm_io bf_chat_rt_snap_st *pstSnap, dm_in int64 i64BotID,
                                dm_in const char *pcExecDevOpt)
{
  uint32 u32I = 0u;
  int64 i64ProjID = 0;
  const char *pcExecDev = pcExecDevOpt;
  bf_chat_bot_snap_ent_st *pstE = NULL;

  if ((NULL == pstSnap) || (i64BotID <= 0))
  {
    return;
  }
  for (u32I = 0u; u32I < pstSnap->u32BotCount; u32I++)
  {
    if (pstSnap->astBots[u32I].i64BotID == i64BotID)
    {
      return;
    }
  }
  if (pstSnap->u32BotCount >= BF_CHAT_BOT_CACHE_MAX)
  {
    pstSnap->bActiveSnapTruncated = DM_TRUE;
    return;
  }
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    if ((DM_TRUE == g_stBfChatMgr.astExecCache[u32I].bUsed) &&
        (g_stBfChatMgr.astExecCache[u32I].i64BotID == i64BotID))
    {
      i64ProjID = g_stBfChatMgr.astExecCache[u32I].i64ProjID;
      if ((NULL == pcExecDev) || ('\0' == pcExecDev[0]))
      {
        pcExecDev = g_stBfChatMgr.astExecCache[u32I].acExecDeviceID;
      }
      break;
    }
  }
  if ((NULL == pcExecDev) || ('\0' == pcExecDev[0]))
  {
    pcExecDev = pstSnap->acLocalDeviceID;
  }
  pstE = &pstSnap->astBots[pstSnap->u32BotCount++];
  pstE->i64BotID = i64BotID;
  pstE->i64ProjID = i64ProjID;
  pstE->bPaused = bf_chat__is_bot_paused(i64BotID);
  pstE->bIsManager = bf_chat__is_manager_bot(i64ProjID, i64BotID);
  pstE->bMailboxBusy =
      bf_chat_mailbox_is_bot_busy(i64BotID, &pstE->i64MailboxTurnID, &pstE->i64MailboxConvID);
  pstE->i64MailboxPreemptConvID = bf_chat_mailbox_preempt_conv(i64BotID);
  pstE->bBotRetiring = bf_chat__is_bot_retiring_or_handoff(i64BotID);
  bf_mb__snap_add_dev(pstSnap, pcExecDev);
}

void bf_chat_mailbox_fill_snap(dm_io bf_chat_rt_snap_st *pstSnap, dm_in int64 i64ExtraBotID)
{
  uint64 u64Now = (uint64)bf_now_mono_ms();
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;
  int64 ai64Ret[BF_CHAT_MB_RETIRING_CAP];
  int64 ai64Hf[BF_CHAT_HANDOFF_SLOTS];

  if (NULL == pstSnap)
  {
    return;
  }
  /* Layer-1 (R1224-002103): prioritize astExecCache devices BEFORE presence fillers —
   * Pass A adds cached OFFLINE devices first, Pass B adds remaining cached online devices. */
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    const bf_chat_bot_exec_cache_st *pstC = &g_stBfChatMgr.astExecCache[u32I];
    if ((DM_TRUE == pstC->bUsed) && ('\0' != pstC->acExecDeviceID[0]) &&
        (DM_FALSE == bf_chat__is_device_online(pstC->acExecDeviceID)))
    {
      bf_mb__snap_add_dev(pstSnap, pstC->acExecDeviceID);
    }
  }
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    const bf_chat_bot_exec_cache_st *pstC = &g_stBfChatMgr.astExecCache[u32I];
    if ((DM_TRUE == pstC->bUsed) && ('\0' != pstC->acExecDeviceID[0]))
    {
      bf_mb__snap_add_dev(pstSnap, pstC->acExecDeviceID);
    }
  }
  if (i64ExtraBotID > 0)
  {
    bf_mb__snap_add_bot(pstSnap, i64ExtraBotID, NULL);
  }
  for (u32I = 0u; u32I < BF_CHAT_MAILBOX_MAX; u32I++)
  {
    bf_chat_mb_lease_st *pstL = &g_astMailbox[u32I];
    if ((DM_TRUE == pstL->bUsed) &&
        ((BF_MB_IDLE != pstL->eState) || (bf_mb__slot_preempt_conv(pstL, u64Now) > 0)))
    {
      bf_mb__snap_add_bot(pstSnap, pstL->i64BotID, pstL->acExecDeviceID);
    }
  }
  u32Cnt = push_presence_list_all(s_astPresScratch, BF_PUSH_BOT_MAX);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    const bf_push_presence_st *pstP = &s_astPresScratch[u32I];
    bf_mb__snap_add_dev(pstSnap, pstP->acExecDeviceID);
    if ((pstP->i64BotID > 0) && (DM_TRUE == bf_mb__pres_is_busy(pstP->eState)))
    {
      bool_t bRemote = ('\0' != pstP->acExecDeviceID[0]) &&
                       (0 != strcmp(pstP->acExecDeviceID, "local")) &&
                       (0 != strcmp(pstP->acExecDeviceID, g_stBfChatMgr.acLocalDeviceID));
      bool_t bTurn =
          ((pstP->i64ActiveTurnID > 0) || ('\0' != pstP->acActiveTurnUID[0])) ? DM_TRUE : DM_FALSE;
      if ((DM_TRUE == bRemote) || (DM_TRUE == bTurn))
      {
        bf_mb__snap_add_bot(pstSnap, pstP->i64BotID, pstP->acExecDeviceID);
      }
    }
  }
  if (NULL != g_pfBotRetiringList)
  {
    u32Cnt = g_pfBotRetiringList(ai64Ret, BF_CHAT_MB_RETIRING_CAP);
    for (u32I = 0u; (u32I < u32Cnt) && (u32I < BF_CHAT_MB_RETIRING_CAP); u32I++)
    {
      bf_mb__snap_add_bot(pstSnap, ai64Ret[u32I], NULL);
    }
  }
  u32Cnt = bf_chat__handoff_list_busy_bots(ai64Hf, BF_CHAT_HANDOFF_SLOTS);
  for (u32I = 0u; (u32I < u32Cnt) && (u32I < BF_CHAT_HANDOFF_SLOTS); u32I++)
  {
    bf_mb__snap_add_bot(pstSnap, ai64Hf[u32I], NULL);
  }
}

bool_t bf_chat_mailbox_reserve_launch(dm_in int64 i64BotID, dm_in int64 i64ConvID)
{
  bf_chat_mb_lease_st *pstL = NULL;
  if (i64BotID <= 0)
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == bf_chat_mailbox_is_bot_busy(i64BotID, NULL, NULL)) ||
      (bf_chat_mailbox_preempt_conv(i64BotID) > 0) ||
      (DM_TRUE == bf_chat__is_bot_retiring_or_handoff(i64BotID)))
  {
    return DM_FALSE;
  }
  pstL = bf_mb__alloc(i64BotID);
  if (NULL == pstL)
  {
    return DM_FALSE;
  }
  pstL->eState = BF_MB_ACTIVE;
  pstL->bLaunchReserved = DM_TRUE;
  pstL->i64ActiveTurnID = 0;
  pstL->acActiveTurnUID[0] = '\0';
  pstL->i64ActiveConvID = i64ConvID;
  pstL->u64UpdatedMonoMs = (uint64)bf_now_mono_ms();
  return DM_TRUE;
}

void bf_chat_mailbox_release_launch(dm_in int64 i64BotID, dm_in int64 i64ConvID)
{
  bf_chat_mb_lease_st *pstL = bf_mb__find(i64BotID);
  if ((NULL == pstL) || (DM_TRUE != pstL->bLaunchReserved))
  {
    return;
  }
  if ((0 != i64ConvID) && (pstL->i64ActiveConvID != i64ConvID))
  {
    return;
  }
  pstL->bLaunchReserved = DM_FALSE;
  pstL->eState = BF_MB_IDLE;
  pstL->i64ActiveTurnID = 0;
  pstL->acActiveTurnUID[0] = '\0';
  pstL->i64ActiveConvID = 0;
  pstL->u64UpdatedMonoMs = (uint64)bf_now_mono_ms();
}

bool_t bf_chat_mailbox_is_launch_reserved(dm_in int64 i64BotID)
{
  const bf_chat_mb_lease_st *pstL = bf_mb__find(i64BotID);
  return ((NULL != pstL) && (DM_TRUE == pstL->bLaunchReserved) && (BF_MB_IDLE != pstL->eState))
             ? DM_TRUE
             : DM_FALSE;
}

bool_t bf_chat_mailbox_is_bot_busy(dm_in int64 i64BotID, dm_out int64 *pi64TurnIDOut,
                                   dm_out int64 *pi64ConvIDOut)
{
  const bf_chat_mb_lease_st *pstL = NULL;
  bf_push_presence_st stPres;

  if (NULL != pi64TurnIDOut)
  {
    *pi64TurnIDOut = 0;
  }
  if (NULL != pi64ConvIDOut)
  {
    *pi64ConvIDOut = 0;
  }
  if (i64BotID <= 0)
  {
    return DM_FALSE;
  }
  pstL = bf_mb__find(i64BotID);
  if ((NULL != pstL) && (BF_MB_IDLE != pstL->eState))
  {
    if (NULL != pi64TurnIDOut)
    {
      *pi64TurnIDOut = pstL->i64ActiveTurnID;
    }
    if (NULL != pi64ConvIDOut)
    {
      *pi64ConvIDOut = pstL->i64ActiveConvID;
    }
    return DM_TRUE;
  }
  memset(&stPres, 0, sizeof(stPres));
  if ((DM_OK == push_presence_get(i64BotID, &stPres)) &&
      (DM_TRUE == bf_mb__pres_is_busy(stPres.eState)))
  {
    bool_t bRemoteExec = ('\0' != stPres.acExecDeviceID[0]) &&
                         (0 != strcmp(stPres.acExecDeviceID, "local")) &&
                         (0 != strcmp(stPres.acExecDeviceID, g_stBfChatMgr.acLocalDeviceID));
    bool_t bTurnBacked =
        ((stPres.i64ActiveTurnID > 0) || ('\0' != stPres.acActiveTurnUID[0])) ? DM_TRUE : DM_FALSE;
    if ((DM_TRUE == bRemoteExec) || (DM_TRUE == bTurnBacked))
    {
      if (NULL != pi64TurnIDOut)
      {
        *pi64TurnIDOut = stPres.i64ActiveTurnID;
      }
      if (NULL != pi64ConvIDOut)
      {
        *pi64ConvIDOut = stPres.i64ActiveConvID;
      }
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bool_t bf_chat_bot_has_active_turn(dm_in int64 i64BotID)
{
  return bf_chat_mailbox_is_bot_busy(i64BotID, NULL, NULL);
}

void bf_chat_mailbox_mark_active(dm_in int64 i64BotID, dm_in const char *pcBotUID,
                                 dm_in int64 i64TurnID, dm_in const char *pcTurnUID,
                                 dm_in int64 i64ConvID, dm_in const char *pcExecDev)
{
  bf_chat_mb_lease_st *pstL = bf_mb__alloc(i64BotID);
  if (NULL == pstL)
  {
    return;
  }
  pstL->eState = BF_MB_ACTIVE;
  pstL->bLaunchReserved = DM_FALSE;
  pstL->i64ActiveTurnID = i64TurnID;
  pstL->i64ActiveConvID = i64ConvID;
  pstL->i64PreemptConvID = 0;
  pstL->i64PreemptMsgID = 0;
  pstL->u64PreemptSetMonoMs = 0u;
  bf_chat__wake_err_retry_cancel(i64BotID);
  if ((NULL != pcBotUID) && ('\0' != pcBotUID[0]))
  {
    bf_chat__copy_str(pstL->acBotUID, sizeof(pstL->acBotUID), pcBotUID);
  }
  if ((NULL != pcTurnUID) && ('\0' != pcTurnUID[0]))
  {
    bf_chat__copy_str(pstL->acActiveTurnUID, sizeof(pstL->acActiveTurnUID), pcTurnUID);
  }
  if ((NULL != pcExecDev) && ('\0' != pcExecDev[0]))
  {
    bf_chat__copy_str(pstL->acExecDeviceID, sizeof(pstL->acExecDeviceID), pcExecDev);
  }
  pstL->u64UpdatedMonoMs = (uint64)bf_now_mono_ms();
}

void bf_chat_mailbox_mark_cancelling(dm_in int64 i64BotID, dm_in int64 i64TurnID)
{
  bf_chat_mb_lease_st *pstL = bf_mb__find(i64BotID);
  if (NULL == pstL)
  {
    return;
  }
  if ((0 == i64TurnID) || (0 == pstL->i64ActiveTurnID) || (pstL->i64ActiveTurnID == i64TurnID))
  {
    pstL->eState = BF_MB_CANCELLING;
    pstL->u64UpdatedMonoMs = (uint64)bf_now_mono_ms();
  }
}

void bf_chat_mailbox_mark_cancelling_preempt(dm_in int64 i64BotID, dm_in int64 i64TurnID,
                                             dm_in int64 i64PreemptConvID)
{
  bf_chat_mailbox_arm_preempt_msg(i64BotID, i64TurnID, i64PreemptConvID, 0);
}

void bf_chat_mailbox_arm_preempt_msg(dm_in int64 i64BotID, dm_in int64 i64TurnID,
                                     dm_in int64 i64ConvID, dm_in int64 i64MsgID)
{
  bf_chat_mb_lease_st *pstL = bf_mb__alloc(i64BotID);
  uint64 u64Now = (uint64)bf_now_mono_ms();

  if (NULL == pstL)
  {
    return;
  }
  bf_chat_mailbox_mark_cancelling(i64BotID, i64TurnID);
  if (i64ConvID > 0)
  {
    pstL->i64PreemptConvID = i64ConvID;
    pstL->i64PreemptMsgID = (i64MsgID > 0) ? i64MsgID : 0;
    pstL->u64PreemptSetMonoMs = u64Now;
  }
}

bool_t bf_chat_mailbox_is_preempt_armed_msg(dm_in int64 i64ConvID, dm_in int64 i64MsgID)
{
  uint64 u64Now = (uint64)bf_now_mono_ms();
  uint32 u32I = 0u;

  if ((i64ConvID <= 0) || (i64MsgID <= 0))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_CHAT_MAILBOX_MAX; u32I++)
  {
    bf_chat_mb_lease_st *pstL = &g_astMailbox[u32I];
    if ((DM_TRUE == pstL->bUsed) && (bf_mb__slot_preempt_conv(pstL, u64Now) == i64ConvID) &&
        (pstL->i64PreemptMsgID == i64MsgID))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

const char *bf_chat_project_effective_qstate(dm_in bf_queue_state_en eDbState,
                                             dm_in int64 i64ConvID, dm_in int64 i64MsgID,
                                             dm_in const char *pcMsgStatusOpt,
                                             dm_in bool_t bExecOffline,
                                             dm_out bool_t *pbCanWithdrawOut,
                                             dm_out bool_t *pbCanPromoteOut)
{
  const char *pcEff = "SENT";
  bool_t bQueued = DM_FALSE;

  if ((NULL != pcMsgStatusOpt) &&
      ((0 == strcmp(pcMsgStatusOpt, "error")) || (0 == strcmp(pcMsgStatusOpt, "failed"))))
  {
    pcEff = "FAILED";
  }
  else if (BF_QSTATE_QUEUED == eDbState)
  {
    pcEff = ((i64ConvID > 0) && (i64MsgID > 0) &&
             (DM_TRUE == bf_chat_mailbox_is_preempt_armed_msg(i64ConvID, i64MsgID)))
                ? "DISPATCHED"
                : "QUEUED";
  }
  else if (BF_QSTATE_DISPATCHED == eDbState)
  {
    pcEff = "DISPATCHED";
  }
  else if (BF_QSTATE_WITHDRAWN == eDbState)
  {
    pcEff = "WITHDRAWN";
  }
  bQueued = (0 == strcmp(pcEff, "QUEUED")) ? DM_TRUE : DM_FALSE;
  if (NULL != pbCanWithdrawOut)
    *pbCanWithdrawOut = bQueued;
  if (NULL != pbCanPromoteOut)
    *pbCanPromoteOut = ((DM_TRUE == bQueued) && (DM_FALSE == bExecOffline)) ? DM_TRUE : DM_FALSE;
  return pcEff;
}

int64 bf_chat_mailbox_preempt_conv(dm_in int64 i64BotID)
{
  bf_chat_mb_lease_st *pstL = bf_mb__find(i64BotID);
  return bf_mb__slot_preempt_conv(pstL, (uint64)bf_now_mono_ms());
}

void bf_chat_mailbox_clear_preempt(dm_in int64 i64BotID, dm_in int64 i64ExpectedConvID)
{
  bf_chat_mb_lease_st *pstL = bf_mb__find(i64BotID);
  if (NULL == pstL)
  {
    return;
  }
  if ((0 != i64ExpectedConvID) && (pstL->i64PreemptConvID != i64ExpectedConvID))
  {
    return;
  }
  pstL->i64PreemptConvID = 0;
  pstL->i64PreemptMsgID = 0;
  pstL->u64PreemptSetMonoMs = 0u;
  if (BF_MB_CANCELLING == pstL->eState)
  {
    pstL->eState = BF_MB_IDLE;
    pstL->i64ActiveTurnID = 0;
    pstL->acActiveTurnUID[0] = '\0';
    pstL->i64ActiveConvID = 0;
    pstL->u64UpdatedMonoMs = (uint64)bf_now_mono_ms();
  }
}

int64 bf_chat__snap_mailbox_preempt_conv(dm_in const bf_chat_rt_snap_st *pstSnap,
                                         dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  if ((NULL == pstSnap) || (i64BotID <= 0))
  {
    return 0;
  }
  for (u32I = 0u; u32I < pstSnap->u32BotCount; u32I++)
  {
    if (pstSnap->astBots[u32I].i64BotID == i64BotID)
    {
      return pstSnap->astBots[u32I].i64MailboxPreemptConvID;
    }
  }
  return 0;
}

void bf_chat_mailbox_mark_idle(dm_in int64 i64BotID, dm_in int64 i64TurnID)
{
  bf_chat_mb_lease_st *pstL = bf_mb__find(i64BotID);
  if (NULL == pstL)
  {
    return;
  }
  if ((0 == i64TurnID) || (0 == pstL->i64ActiveTurnID) || (pstL->i64ActiveTurnID == i64TurnID))
  {
    pstL->eState = BF_MB_IDLE;
    pstL->bLaunchReserved = DM_FALSE;
    pstL->i64ActiveTurnID = 0;
    pstL->acActiveTurnUID[0] = '\0';
    pstL->i64ActiveConvID = 0;
    pstL->u64UpdatedMonoMs = (uint64)bf_now_mono_ms();
  }
}

bool_t bf_chat__snap_mailbox_busy(dm_in const bf_chat_rt_snap_st *pstSnap, dm_in int64 i64BotID,
                                  dm_out int64 *pi64TurnIDOut, dm_out int64 *pi64ConvIDOut)
{
  uint32 u32I = 0u;

  if (NULL != pi64TurnIDOut)
  {
    *pi64TurnIDOut = 0;
  }
  if (NULL != pi64ConvIDOut)
  {
    *pi64ConvIDOut = 0;
  }
  if ((NULL == pstSnap) || (i64BotID <= 0))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < pstSnap->u32BotCount; u32I++)
  {
    const bf_chat_bot_snap_ent_st *pstE = &pstSnap->astBots[u32I];
    if (pstE->i64BotID == i64BotID)
    {
      if (DM_TRUE == pstE->bMailboxBusy)
      {
        if (NULL != pi64TurnIDOut)
        {
          *pi64TurnIDOut = pstE->i64MailboxTurnID;
        }
        if (NULL != pi64ConvIDOut)
        {
          *pi64ConvIDOut = pstE->i64MailboxConvID;
        }
        return DM_TRUE;
      }
      return DM_FALSE;
    }
  }
  return DM_FALSE;
}

static bool_t bf_mb__db_target_turn_superseded(dm_in dm_db_st *pstDb,
                                               dm_in const bf_chat_rt_snap_st *pstSnap,
                                               dm_in int64 i64ConvID,
                                               dm_in const char *pcTargetTurnUid)
{
  return bf_chat__db_target_turn_superseded(pstDb, pstSnap, i64ConvID, pcTargetTurnUid);
}

static bool_t bf_mb__db_turn_is_terminal(dm_in dm_db_st *pstDb, dm_in int64 i64TurnID)
{
  dm_stmt_st *pstS = NULL;
  bool_t bTerminal = DM_FALSE;

  if ((NULL == pstDb) || (i64TurnID <= 0))
  {
    return DM_FALSE;
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT status FROM chat_turn WHERE id=?1;", &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64TurnID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcSt = dm_db_col_text(pstS, 0);
      if ((NULL != pcSt) && ((0 == strcmp(pcSt, "done")) || (0 == strcmp(pcSt, "aborted")) ||
                             (0 == strcmp(pcSt, "error")) || (0 == strcmp(pcSt, "interrupted"))))
      {
        bTerminal = DM_TRUE;
      }
    }
    dm_db_finalize(pstS);
  }
  return bTerminal;
}

int bf_chat_mailbox_admit_db(dm_in dm_db_st *pstDb, dm_in const bf_chat_rt_snap_st *pstSnap,
                             dm_in int64 i64BotID, dm_in int64 i64ConvID,
                             dm_in bf_chat_mb_intent_en eIntent,
                             dm_in const char *pcTargetTurnUidOpt, dm_in int64 i64NowMs,
                             dm_out bf_chat_mb_admit_out_st *pstOut)
{
  int64 i64DbTurnID = 0;
  int64 i64DbConvID = 0;
  int64 i64MbTurnID = 0;
  int64 i64MbConvID = 0;
  int64 i64PreemptConv = 0;
  bool_t bMbBusy = DM_FALSE;
  bool_t bBusy = DM_FALSE;
  bool_t bRetiring = DM_FALSE;

  if (NULL == pstOut)
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  if (i64BotID <= 0)
  {
    pstOut->eAction = BF_MB_ACT_LAUNCH;
    return DM_OK;
  }
  (void)bf_chat__db_active_turn_info(pstDb, i64BotID, pstSnap, i64NowMs, &i64DbTurnID,
                                     &i64DbConvID);
  i64PreemptConv = bf_chat__snap_mailbox_preempt_conv(pstSnap, i64BotID);
  if (i64PreemptConv > 0)
  {
    pstOut->i64ActiveTurnID = i64DbTurnID;
    pstOut->i64ActiveConvID = i64DbConvID;
    if ((BF_MB_INTENT_DISPATCH_SINGLE == eIntent) && (i64ConvID == i64PreemptConv))
    {
      pstOut->eAction = (i64DbTurnID <= 0) ? BF_MB_ACT_LAUNCH : BF_MB_ACT_REJECT_BUSY;
    }
    else if (BF_MB_INTENT_SYSTEM_WAKEUP == eIntent)
    {
      pstOut->eAction = BF_MB_ACT_COALESCE_UNREAD;
    }
    else if (BF_MB_INTENT_HUMAN_SEND == eIntent)
    {
      pstOut->eAction = BF_MB_ACT_BUSY_ACTIVE;
      pstOut->i64ActiveTurnID = (i64DbTurnID > 0) ? i64DbTurnID : 0;
      pstOut->i64ActiveConvID = (i64DbTurnID > 0) ? i64DbConvID : i64PreemptConv;
    }
    else
    {
      pstOut->eAction = BF_MB_ACT_REJECT_BUSY;
    }
    return DM_OK;
  }
  bMbBusy = bf_chat__snap_mailbox_busy(pstSnap, i64BotID, &i64MbTurnID, &i64MbConvID);
  if ((i64DbTurnID <= 0) && (DM_TRUE == bMbBusy) && (i64MbTurnID > 0) &&
      (DM_TRUE == bf_mb__db_turn_is_terminal(pstDb, i64MbTurnID)))
  {
    bMbBusy = DM_FALSE;
    i64MbTurnID = 0;
    i64MbConvID = 0;
  }
  bBusy = ((i64DbTurnID > 0) || (DM_TRUE == bMbBusy)) ? DM_TRUE : DM_FALSE;
  bRetiring = bf_chat__snap_bot_retiring(pstSnap, i64BotID);
  pstOut->i64ActiveTurnID = (i64DbTurnID > 0) ? i64DbTurnID : i64MbTurnID;
  pstOut->i64ActiveConvID = (i64DbConvID > 0) ? i64DbConvID : i64MbConvID;

  if (DM_TRUE == bBusy)
  {
    if (BF_MB_INTENT_SYSTEM_WAKEUP == eIntent)
    {
      /* P0-12 硬规则：系统/任务/批次/Bot间唤醒永不中断活跃轮次，静默合并进 unread_pending */
      pstOut->eAction = BF_MB_ACT_COALESCE_UNREAD;
    }
    else if (BF_MB_INTENT_HUMAN_SEND == eIntent)
    {
      pstOut->eAction = BF_MB_ACT_BUSY_ACTIVE;
    }
    else
    {
      pstOut->eAction = BF_MB_ACT_REJECT_BUSY;
    }
    bf_chat__wake_intent_on_admit_db(pstDb, i64ConvID, i64BotID, eIntent, pstOut->eAction);
    return DM_OK;
  }
  if ((DM_TRUE == bRetiring) && (BF_MB_INTENT_HUMAN_SEND != eIntent))
  {
    /* BF-660: 静默交接摘要期间非人类唤醒一律暂缓/合并，仅放行真实人类发话抢占 */
    pstOut->eAction =
        (BF_MB_INTENT_SYSTEM_WAKEUP == eIntent) ? BF_MB_ACT_COALESCE_UNREAD : BF_MB_ACT_REJECT_BUSY;
    bf_chat__wake_intent_on_admit_db(pstDb, i64ConvID, i64BotID, eIntent, pstOut->eAction);
    return DM_OK;
  }

  if ((BF_MB_INTENT_CONTINUE == eIntent) &&
      (DM_TRUE == bf_mb__db_target_turn_superseded(pstDb, pstSnap, i64ConvID, pcTargetTurnUidOpt)))
  {
    pstOut->eAction = BF_MB_ACT_REJECT_BUSY;
    return DM_OK;
  }
  pstOut->eAction = BF_MB_ACT_LAUNCH;
  bf_chat__wake_intent_on_admit_db(pstDb, i64ConvID, i64BotID, eIntent, pstOut->eAction);
  return DM_OK;
}

int bf_chat__migrate_msg_turn_uid_v11_init(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstS = NULL;
  bool_t bHasMsgTable = DM_FALSE;
  bool_t bHasTurnUid = DM_FALSE;
  bool_t bHasFedTurnUid = DM_FALSE;
  bool_t bHasTurnTable = DM_FALSE;
  int iRc = DM_OK;

  if (DM_OK != dm_db_prep(pstDb, "PRAGMA table_info(chat_msg);", &pstS))
  {
    return DM_OK;
  }
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcCol = dm_db_col_text(pstS, 1);
    bHasMsgTable = DM_TRUE;
    if ((NULL != pcCol) && (0 == strcmp(pcCol, "turn_uid")))
    {
      bHasTurnUid = DM_TRUE;
    }
    else if ((NULL != pcCol) && (0 == strcmp(pcCol, "fed_turn_uid")))
    {
      bHasFedTurnUid = DM_TRUE;
    }
  }
  dm_db_finalize(pstS);
  pstS = NULL;
  if (DM_FALSE == bHasMsgTable)
  {
    return DM_OK;
  }
  if (DM_FALSE == bHasTurnUid)
  {
    iRc = dm_db_exec(pstDb, "ALTER TABLE chat_msg ADD COLUMN turn_uid TEXT NOT NULL DEFAULT '';");
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  if (DM_FALSE == bHasFedTurnUid)
  {
    iRc =
        dm_db_exec(pstDb, "ALTER TABLE chat_msg ADD COLUMN fed_turn_uid TEXT NOT NULL DEFAULT '';");
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  iRc = dm_db_exec(pstDb, "CREATE INDEX IF NOT EXISTS idx_chat_msg_turn_uid"
                          "  ON chat_msg (turn_uid) WHERE turn_uid != '';"
                          "CREATE INDEX IF NOT EXISTS idx_chat_msg_fed_turn_uid"
                          "  ON chat_msg (fed_turn_uid) WHERE fed_turn_uid != '';"
                          "CREATE INDEX IF NOT EXISTS idx_chat_msg_created_uid"
                          "  ON chat_msg (created_ms ASC, msg_uid ASC);");
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_OK == dm_db_prep(pstDb, "PRAGMA table_info(chat_turn);", &pstS))
  {
    bHasTurnTable = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
  }
  if (DM_TRUE == bHasTurnTable)
  {
    iRc = dm_db_exec(pstDb,
                     "UPDATE chat_msg SET turn_uid = COALESCE("
                     "  (SELECT t.turn_uid FROM chat_turn t WHERE t.id = chat_msg.turn_id), '')"
                     "  WHERE turn_id > 0 AND turn_uid = '';"
                     "UPDATE chat_msg SET fed_turn_uid = COALESCE("
                     "  (SELECT t.turn_uid FROM chat_turn t WHERE t.id = chat_msg.fed_turn_id), '')"
                     "  WHERE fed_turn_id > 0 AND fed_turn_uid = '';");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__wake_intent_ensure_table_db(pstDb);
  }
  return iRc;
}

typedef struct bf_chat_msg_uid_job
{
  int64 i64MsgID;
  char acMsgUID[BF_CHAT_UID_CAP];
  bf_chat_id_cb pfDone;
  void *pvUser;
} bf_chat_msg_uid_job_st;

static int bf_chat__msg_get_uid_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_chat_msg_uid_job_st *pstJ = (bf_chat_msg_uid_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  iRc = dm_db_prep(pstDb, "SELECT msg_uid FROM chat_msg WHERE id=?1;", &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, pstJ->i64MsgID);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    bf_chat__copy_str(pstJ->acMsgUID, sizeof(pstJ->acMsgUID), dm_db_col_text(pstS, 0));
    iRc = ('\0' != pstJ->acMsgUID[0]) ? DM_OK : DM_NOT_FOUND;
  }
  else
  {
    iRc = DM_NOT_FOUND;
  }
  dm_db_finalize(pstS);
  return iRc;
}

static void bf_chat__msg_get_uid_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_chat_msg_uid_job_st *pstJ = (bf_chat_msg_uid_job_st *)pvUser;
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->i64MsgID, (DM_OK == iRc) ? pstJ->acMsgUID : NULL, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_msg_get_uid_async(dm_in int64 i64MsgID, dm_in bf_chat_id_cb pfDone, dm_io void *pvUser)
{
  bf_chat_msg_uid_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64MsgID <= 0) || (NULL == pfDone))
  {
    return DM_INVALID;
  }
  pstJ = (bf_chat_msg_uid_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64MsgID = i64MsgID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__msg_get_uid_db, bf_chat__msg_get_uid_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== BF-725: Retiring-Exit Drain & Bounded Retry ======================== */

static void bf_mb__drain_retry_clear(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_CHAT_DRAIN_RETRY_MAX; u32I++)
  {
    if ((DM_TRUE == g_astDrainRetries[u32I].bUsed) &&
        (g_astDrainRetries[u32I].i64BotID == i64BotID))
    {
      if (g_astDrainRetries[u32I].u32JobID > 0u)
      {
        (void)sched_cancel(g_astDrainRetries[u32I].u32JobID);
      }
      memset(&g_astDrainRetries[u32I], 0, sizeof(g_astDrainRetries[u32I]));
      return;
    }
  }
}

static bf_chat_drain_retry_ent_st *bf_mb__drain_retry_slot(dm_in int64 i64BotID,
                                                           dm_in bool_t bAlloc)
{
  bf_chat_drain_retry_ent_st *pstFree = NULL;
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_CHAT_DRAIN_RETRY_MAX; u32I++)
  {
    if ((DM_TRUE == g_astDrainRetries[u32I].bUsed) &&
        (g_astDrainRetries[u32I].i64BotID == i64BotID))
    {
      return &g_astDrainRetries[u32I];
    }
    if ((NULL == pstFree) && (DM_FALSE == g_astDrainRetries[u32I].bUsed))
    {
      pstFree = &g_astDrainRetries[u32I];
    }
  }
  if ((DM_TRUE == bAlloc) && (NULL != pstFree))
  {
    memset(pstFree, 0, sizeof(*pstFree));
    pstFree->bUsed = DM_TRUE;
    pstFree->i64BotID = i64BotID;
    return pstFree;
  }
  return NULL;
}

static void bf_mb__drain_attempt(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                 dm_in const char *pcTrig);

static void bf_mb__drain_retry_cb(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  int64 i64BotID = 0;
  bf_chat_drain_retry_ent_st *pstR = NULL;
  int64 i64ConvID = 0;
  char acTrig[32];

  (void)pvUser;
  if ((NULL == pstCtx) || (0ULL == pstCtx->u64Tag))
  {
    return;
  }
  i64BotID = (int64)pstCtx->u64Tag;
  pstR = bf_mb__drain_retry_slot(i64BotID, DM_FALSE);
  if (NULL == pstR)
  {
    return;
  }
  pstR->u32JobID = 0u;
  i64ConvID = pstR->i64ConvID;
  bf_chat__copy_str(acTrig, sizeof(acTrig), pstR->acTrigger);
  bf_mb__drain_attempt(i64ConvID, i64BotID, acTrig);
}

static void bf_mb__drain_retry_schedule(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                        dm_in const char *pcTrig)
{
  static const uint32 s_au32Delays[BF_CHAT_DRAIN_RETRY_ATTEMPTS] = {50u, 150u, 300u};
  bf_chat_drain_retry_ent_st *pstR = NULL;
  bf_sched_job_req_st stJob;
  char acKey[64];
  uint32 u32JobID = 0u;

  if (i64BotID <= 0)
  {
    return;
  }
  pstR = bf_mb__drain_retry_slot(i64BotID, DM_TRUE);
  if (NULL == pstR)
  {
    return;
  }
  if (pstR->u8Attempt >= BF_CHAT_DRAIN_RETRY_ATTEMPTS)
  {
    bf_mb__drain_retry_clear(i64BotID);
    return;
  }
  if (pstR->u32JobID > 0u)
  {
    (void)sched_cancel(pstR->u32JobID);
    pstR->u32JobID = 0u;
  }
  pstR->i64ConvID = i64ConvID;
  bf_chat__copy_str(pstR->acTrigger, sizeof(pstR->acTrigger),
                    ((NULL != pcTrig) && ('\0' != pcTrig[0])) ? pcTrig : "handoff_done");
  (void)snprintf(acKey, sizeof(acKey), "chat.retire_drain.%lld", (long long)i64BotID);
  memset(&stJob, 0, sizeof(stJob));
  stJob.pcKey = acKey;
  stJob.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stJob.u32DelayMs = s_au32Delays[pstR->u8Attempt];
  stJob.u32RepeatMs = 0u;
  stJob.u64Tag = (uint64)i64BotID;
  stJob.pfCb = bf_mb__drain_retry_cb;
  pstR->u8Attempt++;
  if (DM_OK == sched_schedule(&stJob, &u32JobID))
  {
    pstR->u32JobID = u32JobID;
  }
  else
  {
    bf_mb__drain_retry_clear(i64BotID);
  }
}

static void bf_mb__on_retire_drain_done(dm_in int iRc, dm_in const bf_chat_dispatch_out_st *pstOut,
                                        dm_io void *pvUser)
{
  bf_chat_drain_cb_ctx_st *pstCtx = (bf_chat_drain_cb_ctx_st *)pvUser;
  (void)pstOut;
  if (NULL == pstCtx)
  {
    return;
  }
  if ((DM_OK != iRc) && (BF_CHAT_E_PAUSED != iRc) && (BF_CHAT_E_EXEC_OFFLINE != iRc) &&
      (BF_CHAT_E_DISSOLVED != iRc) && (DM_INVALID != iRc) && (DM_NOT_FOUND != iRc))
  {
    bf_mb__drain_retry_schedule(pstCtx->i64ConvID, pstCtx->i64BotID, pstCtx->acTrigger);
  }
  else
  {
    bf_mb__drain_retry_clear(pstCtx->i64BotID);
  }
  dm_free_tag(pstCtx);
}

static bool_t bf_mb__can_alloc_slot(dm_in int64 i64BotID)
{
  uint64 u64Now = (uint64)bf_now_mono_ms();
  uint32 u32I = 0u;

  if (NULL != bf_mb__find(i64BotID))
  {
    return DM_TRUE;
  }
  for (u32I = 0u; u32I < BF_CHAT_MAILBOX_MAX; u32I++)
  {
    if ((DM_FALSE == g_astMailbox[u32I].bUsed) ||
        ((BF_MB_IDLE == g_astMailbox[u32I].eState) &&
         (0 == bf_mb__slot_preempt_conv(&g_astMailbox[u32I], u64Now))))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void bf_mb__drain_attempt(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                 dm_in const char *pcTrig)
{
  bf_chat_drain_cb_ctx_st *pstCtx = NULL;
  const char *pcEff = ((NULL != pcTrig) && ('\0' != pcTrig[0])) ? pcTrig : "handoff_done";
  int iRc = DM_OK;

  if (i64BotID <= 0)
  {
    return;
  }
  if ((DM_TRUE == bf_chat__is_bot_retiring_or_handoff(i64BotID)) ||
      (bf_chat_mailbox_preempt_conv(i64BotID) > 0) ||
      (DM_TRUE == bf_chat_mailbox_is_bot_busy(i64BotID, NULL, NULL)) ||
      (DM_FALSE == bf_mb__can_alloc_slot(i64BotID)))
  {
    bf_mb__drain_retry_schedule(i64ConvID, i64BotID, pcEff);
    return;
  }
  pstCtx = (bf_chat_drain_cb_ctx_st *)dm_calloc_tag(1u, sizeof(*pstCtx), DM_MEM_TAG_SCENARIO);
  if (NULL == pstCtx)
  {
    bf_mb__drain_retry_schedule(i64ConvID, i64BotID, pcEff);
    return;
  }
  pstCtx->i64ConvID = i64ConvID;
  pstCtx->i64BotID = i64BotID;
  bf_chat__copy_str(pstCtx->acTrigger, sizeof(pstCtx->acTrigger), pcEff);
  iRc = bf_chat_dispatch_queued((0 == strcmp(pcEff, "queue_promote_retry")) ? i64ConvID : 0,
                                i64BotID, pcEff, bf_mb__on_retire_drain_done, pstCtx);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstCtx);
    if ((BF_CHAT_E_PAUSED == iRc) || (BF_CHAT_E_EXEC_OFFLINE == iRc) ||
        (BF_CHAT_E_DISSOLVED == iRc) || (DM_INVALID == iRc))
    {
      bf_mb__drain_retry_clear(i64BotID);
    }
    else
    {
      bf_mb__drain_retry_schedule(i64ConvID, i64BotID, pcEff);
    }
  }
}

void bf_chat__retire_exit_drain(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                dm_in const char *pcTriggerBy)
{
  bf_chat_drain_retry_ent_st *pstR = NULL;
  if (i64BotID <= 0)
  {
    return;
  }
  pstR = bf_mb__drain_retry_slot(i64BotID, DM_FALSE);
  if (NULL != pstR)
  {
    if (pstR->u32JobID > 0u)
    {
      (void)sched_cancel(pstR->u32JobID);
      pstR->u32JobID = 0u;
    }
    pstR->u8Attempt = 0u;
  }
  bf_mb__drain_attempt(i64ConvID, i64BotID, pcTriggerBy);
}

void bf_chat_notify_retire_aborted(dm_in int64 i64ConvID, dm_in int64 i64BotID)
{
  bf_chat__retire_exit_drain(i64ConvID, i64BotID, "handoff_done");
}

uint32 bf_chat__handoff_list_busy_bots(dm_out int64 *pai64Out, dm_in uint32 u32Cap)
{
  uint32 u32I = 0u;
  uint32 u32J = 0u;
  uint32 u32Cnt = 0u;

  if ((NULL == pai64Out) || (0u == u32Cap))
  {
    return 0u;
  }
  for (u32I = 0u; (u32I < BF_CHAT_HANDOFF_SLOTS) && (u32Cnt < u32Cap); u32I++)
  {
    const bf_handoff_slot_st *pstS = &g_astHandoffSlots[u32I];
    bool_t bDup = DM_FALSE;
    if ((!pstS->bUsed) || (pstS->i64BotID <= 0) ||
        ((!pstS->bHandoffInFlight) && (!pstS->bPendingAfterTurn) && (NULL == pstS->pstDeferred)))
    {
      continue;
    }
    for (u32J = 0u; u32J < u32Cnt; u32J++)
    {
      if (pai64Out[u32J] == pstS->i64BotID)
      {
        bDup = DM_TRUE;
        break;
      }
    }
    if (!bDup)
    {
      pai64Out[u32Cnt++] = pstS->i64BotID;
    }
  }
  return u32Cnt;
}

bool_t bf_chat__db_queue_promote_ready(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                       dm_in int64 i64MsgID, dm_in int64 i64ConvSeq,
                                       dm_in int64 i64BotID,
                                       dm_in const bf_chat_rt_snap_st *pstSnap, dm_in int64 i64Now,
                                       dm_io bf_queue_state_en *peStateIO,
                                       dm_out bool_t *pbAheadOut)
{
  dm_stmt_st *pstS = NULL;
  int64 i64ActT = 0;
  int64 i64Ahead = 0;
  bool_t bQueued = DM_FALSE;

  if (NULL != pbAheadOut)
  {
    *pbAheadOut = DM_FALSE;
  }
  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT queue_state FROM chat_msg WHERE id=?1 AND conv_id=?2;", &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64MsgID);
    (void)dm_db_bind_int64(pstS, 2, i64ConvID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      bf_queue_state_en eCur = bf_chat__qstate_parse(dm_db_col_text(pstS, 0));
      if (NULL != peStateIO)
      {
        *peStateIO = eCur;
      }
      bQueued = (BF_QSTATE_QUEUED == eCur) ? DM_TRUE : DM_FALSE;
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if ((!bQueued) || bf_chat__snap_bot_paused(pstSnap, i64BotID) ||
      bf_chat__snap_bot_retiring(pstSnap, i64BotID))
  {
    return DM_FALSE;
  }
  (void)bf_chat__db_active_turn_info(pstDb, i64BotID, pstSnap, i64Now, &i64ActT, NULL);
  if (i64ActT > 0)
  {
    return DM_FALSE;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT COUNT(1) FROM chat_msg WHERE conv_id=?1 "
                          "AND queue_state='QUEUED' AND conv_seq < ?2;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64ConvID);
    (void)dm_db_bind_int64(pstS, 2, i64ConvSeq);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      i64Ahead = dm_db_col_int64(pstS, 0);
    }
    dm_db_finalize(pstS);
  }
  if (i64Ahead > 0)
  {
    if (NULL != pbAheadOut)
    {
      *pbAheadOut = DM_TRUE;
    }
    return DM_FALSE;
  }
  return DM_TRUE;
}

int bf_chat__db_queue_mark_dispatched(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                      dm_in int64 i64MsgID, dm_in int64 i64TurnID,
                                      dm_in const char *pcTurnUid, dm_in int64 i64Now)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb,
                       "UPDATE chat_msg SET queue_state='DISPATCHED', fed_turn_id=?1, "
                       "fed_turn_uid=?2, updated_ms=?3 "
                       "WHERE id=?4 AND conv_id=?5 AND queue_state='QUEUED';",
                       &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, i64TurnID);
  (void)dm_db_bind_text(pstS, 2, (NULL != pcTurnUid) ? pcTurnUid : "", -1);
  (void)dm_db_bind_int64(pstS, 3, i64Now);
  (void)dm_db_bind_int64(pstS, 4, i64MsgID);
  (void)dm_db_bind_int64(pstS, 5, i64ConvID);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  if ((DM_OK == iRc) && (1 != dm_db_changes(pstDb)))
  {
    return DM_BUSY;
  }
  return iRc;
}
