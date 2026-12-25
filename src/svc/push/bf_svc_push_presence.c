/**
 ******************************************************************************
 * @file    bf_svc_push_presence.c
 * @brief   M2 Bot 权威在席状态机实现（(boot_epoch, seq) 单调防乱序、
 *          UID 字段透传、60s 租约续期与 3s 扫盘、peer_lost 全槽清零）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.push"

#include "bf_svc_push_priv.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"

#include <dm.h>
#include <dm/json.h>
#include <dm/log.h>

#include <stdio.h>
#include <string.h>

static bf_dfx_rl_bucket_st g_stPushPresenceRejRlBkt;
static bf_dfx_rl_bucket_st g_stPresenceExpireRlBkt;

static bool_t bf__push_state_valid(dm_in bf_bot_presence_state_et eState)
{
  return ((eState >= BF_BOT_ST_IDLE) && (eState <= BF_BOT_ST_OFFLINE)) ? DM_TRUE : DM_FALSE;
}

static bool_t bf__push_is_steady_state(dm_in bf_bot_presence_state_et eState)
{
  return ((BF_BOT_ST_IDLE == eState) || (BF_BOT_ST_WAITING_USER == eState) ||
          (BF_BOT_ST_PAUSED == eState) || (BF_BOT_ST_ERROR == eState) ||
          (BF_BOT_ST_OFFLINE == eState))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf__push_is_turn_active_state(dm_in bf_bot_presence_state_et eState)
{
  return ((BF_BOT_ST_STARTING == eState) || (BF_BOT_ST_THINKING == eState) ||
          (BF_BOT_ST_TOOL_CALLING == eState) || (BF_BOT_ST_WAITING_USER == eState) ||
          (BF_BOT_ST_STREAMING == eState) || (BF_BOT_ST_CANCELLING == eState))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf__push_can_stop(dm_in bf_bot_presence_state_et eState)
{
  return ((BF_BOT_ST_STARTING == eState) || (BF_BOT_ST_THINKING == eState) ||
          (BF_BOT_ST_TOOL_CALLING == eState) || (BF_BOT_ST_WAITING_USER == eState) ||
          (BF_BOT_ST_STREAMING == eState))
             ? DM_TRUE
             : DM_FALSE;
}

const char *push_presence_state_name(dm_in bf_bot_presence_state_et eState)
{
  switch (eState)
  {
  case BF_BOT_ST_IDLE:
    return "IDLE";
  case BF_BOT_ST_QUEUED:
    return "QUEUED";
  case BF_BOT_ST_STARTING:
    return "STARTING";
  case BF_BOT_ST_STREAMING:
    return "STREAMING";
  case BF_BOT_ST_CANCELLING:
    return "CANCELLING";
  case BF_BOT_ST_THINKING:
    return "THINKING";
  case BF_BOT_ST_TOOL_CALLING:
    return "TOOL_CALLING";
  case BF_BOT_ST_WAITING_USER:
    return "WAITING_USER";
  case BF_BOT_ST_PAUSED:
    return "PAUSED";
  case BF_BOT_ST_ERROR:
    return "ERROR";
  case BF_BOT_ST_OFFLINE:
    return "OFFLINE";
  default:
    return "IDLE";
  }
}

static bool_t bf__push_transition_allowed(dm_in bf_bot_presence_state_et eCur,
                                          dm_in bf_bot_presence_state_et eNext)
{
  if (eCur == eNext)
  {
    return DM_TRUE;
  }
  switch (eCur)
  {
  case BF_BOT_ST_IDLE:
    return ((BF_BOT_ST_QUEUED == eNext) || (BF_BOT_ST_STARTING == eNext) ||
            (BF_BOT_ST_WAITING_USER == eNext) || (BF_BOT_ST_PAUSED == eNext) ||
            (BF_BOT_ST_ERROR == eNext) || (BF_BOT_ST_OFFLINE == eNext))
               ? DM_TRUE
               : DM_FALSE;
  case BF_BOT_ST_QUEUED:
    return ((BF_BOT_ST_STARTING == eNext) || (BF_BOT_ST_THINKING == eNext) ||
            (BF_BOT_ST_PAUSED == eNext) || (BF_BOT_ST_ERROR == eNext) ||
            (BF_BOT_ST_OFFLINE == eNext) || (BF_BOT_ST_IDLE == eNext))
               ? DM_TRUE
               : DM_FALSE;
  case BF_BOT_ST_STARTING:
    return ((BF_BOT_ST_THINKING == eNext) || (BF_BOT_ST_TOOL_CALLING == eNext) ||
            (BF_BOT_ST_WAITING_USER == eNext) || (BF_BOT_ST_STREAMING == eNext) ||
            (BF_BOT_ST_CANCELLING == eNext) || (BF_BOT_ST_ERROR == eNext) ||
            (BF_BOT_ST_OFFLINE == eNext) || (BF_BOT_ST_IDLE == eNext))
               ? DM_TRUE
               : DM_FALSE;
  case BF_BOT_ST_THINKING:
    return ((BF_BOT_ST_TOOL_CALLING == eNext) || (BF_BOT_ST_WAITING_USER == eNext) ||
            (BF_BOT_ST_STREAMING == eNext) || (BF_BOT_ST_CANCELLING == eNext) ||
            (BF_BOT_ST_ERROR == eNext) || (BF_BOT_ST_OFFLINE == eNext) || (BF_BOT_ST_IDLE == eNext))
               ? DM_TRUE
               : DM_FALSE;
  case BF_BOT_ST_TOOL_CALLING:
    return ((BF_BOT_ST_THINKING == eNext) || (BF_BOT_ST_WAITING_USER == eNext) ||
            (BF_BOT_ST_STREAMING == eNext) || (BF_BOT_ST_CANCELLING == eNext) ||
            (BF_BOT_ST_ERROR == eNext) || (BF_BOT_ST_OFFLINE == eNext) || (BF_BOT_ST_IDLE == eNext))
               ? DM_TRUE
               : DM_FALSE;
  case BF_BOT_ST_WAITING_USER:
    return ((BF_BOT_ST_THINKING == eNext) || (BF_BOT_ST_TOOL_CALLING == eNext) ||
            (BF_BOT_ST_STREAMING == eNext) || (BF_BOT_ST_CANCELLING == eNext) ||
            (BF_BOT_ST_ERROR == eNext) || (BF_BOT_ST_OFFLINE == eNext) || (BF_BOT_ST_IDLE == eNext))
               ? DM_TRUE
               : DM_FALSE;
  case BF_BOT_ST_STREAMING:
    return ((BF_BOT_ST_THINKING == eNext) || (BF_BOT_ST_TOOL_CALLING == eNext) ||
            (BF_BOT_ST_WAITING_USER == eNext) || (BF_BOT_ST_CANCELLING == eNext) ||
            (BF_BOT_ST_ERROR == eNext) || (BF_BOT_ST_OFFLINE == eNext) || (BF_BOT_ST_IDLE == eNext))
               ? DM_TRUE
               : DM_FALSE;
  case BF_BOT_ST_CANCELLING:
    return ((BF_BOT_ST_IDLE == eNext) || (BF_BOT_ST_ERROR == eNext)) ? DM_TRUE : DM_FALSE;
  case BF_BOT_ST_PAUSED:
    return ((BF_BOT_ST_IDLE == eNext) || (BF_BOT_ST_OFFLINE == eNext)) ? DM_TRUE : DM_FALSE;
  case BF_BOT_ST_ERROR:
    return ((BF_BOT_ST_IDLE == eNext) || (BF_BOT_ST_QUEUED == eNext) ||
            (BF_BOT_ST_STARTING == eNext) || (BF_BOT_ST_PAUSED == eNext) ||
            (BF_BOT_ST_OFFLINE == eNext))
               ? DM_TRUE
               : DM_FALSE;
  case BF_BOT_ST_OFFLINE:
    return ((BF_BOT_ST_IDLE == eNext) || (BF_BOT_ST_PAUSED == eNext) ||
            (BF_BOT_ST_STARTING == eNext))
               ? DM_TRUE
               : DM_FALSE;
  default:
    return DM_FALSE;
  }
}

static bf__push_bot_slot_st *bf__push_find_bot(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_PUSH_BOT_MAX; u32I++)
  {
    if ((DM_TRUE == g_stPush.astBots[u32I].bUsed) &&
        (g_stPush.astBots[u32I].stData.i64BotID == i64BotID))
    {
      return &g_stPush.astBots[u32I];
    }
  }
  return NULL;
}

static bf__push_bot_slot_st *bf__push_alloc_bot_slot(dm_in int64 i64BotID,
                                                     dm_in uint64 u64NowMonoMs)
{
  bf__push_bot_slot_st *pstFree = NULL;
  bf__push_bot_slot_st *pstOldestIdle = NULL;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_PUSH_BOT_MAX; u32I++)
  {
    bf__push_bot_slot_st *pstS = &g_stPush.astBots[u32I];
    if (DM_FALSE == pstS->bUsed)
    {
      pstFree = pstS;
      break;
    }
    if (BF_BOT_ST_IDLE == pstS->stData.eState)
    {
      if ((NULL == pstOldestIdle) || (pstS->u64LastTouchMonoMs < pstOldestIdle->u64LastTouchMonoMs))
      {
        pstOldestIdle = pstS;
      }
    }
  }

  if (NULL == pstFree)
  {
    /* 所有 512 槽均为非 IDLE 活跃 Bot 时返 NULL -> DM_BUSY；若有 IDLE 槽则安全淘汰最久空闲槽 */
    pstFree = pstOldestIdle;
  }
  if (NULL == pstFree)
  {
    return NULL;
  }

  memset(pstFree, 0, sizeof(*pstFree));
  pstFree->bUsed = DM_TRUE;
  pstFree->stData.i64BotID = i64BotID;
  pstFree->stData.eState = BF_BOT_ST_IDLE;
  pstFree->stData.u64BootEpoch = g_stPush.u64BootEpoch;
  pstFree->stData.u64StateChangedMonoMs = u64NowMonoMs;
  pstFree->u64LastTouchMonoMs = u64NowMonoMs;
  return pstFree;
}

static int bf__push_emit_presence(dm_in const bf_push_presence_st *pstP, dm_in bool_t bRemoteOrigin)
{
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstRoot = NULL;
  char *pcJson = NULL;
  size_t uJsonLen = 0u;
  char acKey[32];
  uint64 u64Epoch = 0u;
  int iRc = DM_OK;

  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    return DM_ALLOC;
  }
  pstRoot = dm_json_mut_obj(pstDoc);
  if (NULL == pstRoot)
  {
    dm_json_mut_free(pstDoc);
    return DM_ALLOC;
  }
  dm_json_mut_set_root(pstDoc, pstRoot);
  u64Epoch = (0u != pstP->u64BootEpoch) ? pstP->u64BootEpoch : push_get_boot_epoch();
  if ((DM_FALSE == dm_json_mut_obj_add_int(pstDoc, pstRoot, "bot_id", pstP->i64BotID)) ||
      (DM_FALSE == dm_json_mut_obj_add_str(pstDoc, pstRoot, "bot_uid", pstP->acBotUID)) ||
      (DM_FALSE == dm_json_mut_obj_add_int(pstDoc, pstRoot, "state", (int64)pstP->eState)) ||
      (DM_FALSE == dm_json_mut_obj_add_str(pstDoc, pstRoot, "state_name",
                                           push_presence_state_name(pstP->eState))) ||
      (DM_FALSE == dm_json_mut_obj_add_u64(pstDoc, pstRoot, "boot_epoch", u64Epoch)) ||
      (DM_FALSE ==
       dm_json_mut_obj_add_u64(pstDoc, pstRoot, "presence_seq", pstP->u64PresenceSeq)) ||
      (DM_FALSE == dm_json_mut_obj_add_int(pstDoc, pstRoot, "turn_id", pstP->i64ActiveTurnID)) ||
      (DM_FALSE == dm_json_mut_obj_add_str(pstDoc, pstRoot, "turn_uid", pstP->acActiveTurnUID)) ||
      (DM_FALSE == dm_json_mut_obj_add_int(pstDoc, pstRoot, "conv_id", pstP->i64ActiveConvID)) ||
      (DM_FALSE == dm_json_mut_obj_add_str(pstDoc, pstRoot, "conv_uid", pstP->acActiveConvUID)) ||
      (DM_FALSE ==
       dm_json_mut_obj_add_str(pstDoc, pstRoot, "exec_device_id", pstP->acExecDeviceID)) ||
      (DM_FALSE == dm_json_mut_obj_add_bool(pstDoc, pstRoot, "can_stop", pstP->bCanStop)) ||
      (DM_FALSE == dm_json_mut_obj_add_str(pstDoc, pstRoot, "wait_kind", pstP->acWaitKind)) ||
      (DM_FALSE == dm_json_mut_obj_add_str(pstDoc, pstRoot, "wait_ref_id", pstP->acWaitRefID)) ||
      (DM_FALSE ==
       dm_json_mut_obj_add_str(pstDoc, pstRoot, "error_summary", pstP->acErrorSummary)) ||
      (DM_FALSE == dm_json_mut_obj_add_int(pstDoc, pstRoot, "server_now_ms", bf_now_utc_ms())) ||
      ((pstP->i64TurnStartedMs > 0) &&
       (DM_FALSE ==
        dm_json_mut_obj_add_int(pstDoc, pstRoot, "turn_started_ms", pstP->i64TurnStartedMs))) ||
      ((pstP->i64LastCompletedAtMs > 0) &&
       (DM_FALSE == dm_json_mut_obj_add_int(pstDoc, pstRoot, "last_completed_at_ms",
                                            pstP->i64LastCompletedAtMs))))
  {
    dm_json_mut_free(pstDoc);
    return DM_ALLOC;
  }
  pcJson = dm_json_write(pstDoc, &uJsonLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcJson)
  {
    return DM_ALLOC;
  }
  if (uJsonLen > BF_PUSH_ITEM_MAX_BYTES)
  {
    dm_json_free(pcJson);
    return DM_OVERFLOW;
  }
  (void)snprintf(acKey, sizeof(acKey), "bot:%lld", (long long)pstP->i64BotID);
  g_stPush.stStats.u64PresenceEmitCount++;
  iRc = bf__push_emit_internal(BF_PUSH__TOPIC_BOT, acKey, pcJson, (uint32)uJsonLen, bRemoteOrigin);
  dm_json_free(pcJson);
  return iRc;
}

static void bf__push_apply_non_idle(dm_io bf__push_bot_slot_st *pstSlot,
                                    dm_in bf_bot_presence_state_et eCur,
                                    dm_in const bf_push_presence_set_st *pstSet,
                                    dm_in uint64 u64Now)
{
  if (pstSlot->stData.eState != pstSet->eState)
  {
    pstSlot->stData.u64StateChangedMonoMs = u64Now;
  }
  pstSlot->stData.eState = pstSet->eState;
  if ((NULL != pstSet->pcBotUID) && ('\0' != pstSet->pcBotUID[0]))
  {
    bf_str_copy(pstSlot->stData.acBotUID, sizeof(pstSlot->stData.acBotUID), pstSet->pcBotUID);
  }
  if ((BF_BOT_ST_ERROR == pstSet->eState) || (BF_BOT_ST_PAUSED == pstSet->eState) ||
      (BF_BOT_ST_OFFLINE == pstSet->eState))
  {
    if (0 != pstSlot->stData.i64ActiveTurnID)
    {
      pstSlot->i64LastDoneTurnID = pstSlot->stData.i64ActiveTurnID;
    }
    else if (0 != pstSet->i64ActiveTurnID)
    {
      pstSlot->i64LastDoneTurnID = pstSet->i64ActiveTurnID;
    }
    pstSlot->stData.i64ActiveTurnID = 0;
    pstSlot->stData.acActiveTurnUID[0] = '\0';
    pstSlot->stData.i64TurnStartedMs = 0;
  }
  else
  {
    if (0 != pstSet->i64ActiveTurnID)
    {
      pstSlot->stData.i64ActiveTurnID = pstSet->i64ActiveTurnID;
    }
    if ((NULL != pstSet->pcActiveTurnUID) && ('\0' != pstSet->pcActiveTurnUID[0]))
    {
      bf_str_copy(pstSlot->stData.acActiveTurnUID, sizeof(pstSlot->stData.acActiveTurnUID),
                  pstSet->pcActiveTurnUID);
    }
    if (pstSet->i64TurnStartedMs > 0)
    {
      pstSlot->stData.i64TurnStartedMs = pstSet->i64TurnStartedMs;
    }
  }
  if (0 != pstSet->i64ActiveConvID)
  {
    pstSlot->stData.i64ActiveConvID = pstSet->i64ActiveConvID;
  }
  if ((NULL != pstSet->pcActiveConvUID) && ('\0' != pstSet->pcActiveConvUID[0]))
  {
    bf_str_copy(pstSlot->stData.acActiveConvUID, sizeof(pstSlot->stData.acActiveConvUID),
                pstSet->pcActiveConvUID);
  }
  if (NULL != pstSet->pcExecDeviceID)
  {
    bf_str_copy(pstSlot->stData.acExecDeviceID, sizeof(pstSlot->stData.acExecDeviceID),
                pstSet->pcExecDeviceID);
  }
  if (BF_BOT_ST_WAITING_USER == pstSet->eState)
  {
    if (NULL != pstSet->pcWaitKind)
    {
      bf_str_copy(pstSlot->stData.acWaitKind, sizeof(pstSlot->stData.acWaitKind),
                  pstSet->pcWaitKind);
    }
    if (NULL != pstSet->pcWaitRefID)
    {
      bf_str_copy(pstSlot->stData.acWaitRefID, sizeof(pstSlot->stData.acWaitRefID),
                  pstSet->pcWaitRefID);
    }
  }
  else
  {
    pstSlot->stData.acWaitKind[0] = '\0';
    pstSlot->stData.acWaitRefID[0] = '\0';
  }
  if (BF_BOT_ST_ERROR == pstSet->eState)
  {
    if ((NULL != pstSet->pcErrorSummary) && ('\0' != pstSet->pcErrorSummary[0]))
    {
      bf_str_copy(pstSlot->stData.acErrorSummary, sizeof(pstSlot->stData.acErrorSummary),
                  pstSet->pcErrorSummary);
    }
    else if (BF_BOT_ST_ERROR != eCur)
    {
      pstSlot->stData.acErrorSummary[0] = '\0';
    }
  }
  else if ((BF_BOT_ST_QUEUED == pstSet->eState) || (BF_BOT_ST_STARTING == pstSet->eState) ||
           (BF_BOT_ST_THINKING == pstSet->eState) || (BF_BOT_ST_STREAMING == pstSet->eState))
  {
    pstSlot->stData.acErrorSummary[0] = '\0';
  }
  pstSlot->stData.bCanStop = bf__push_can_stop(pstSet->eState);
  pstSlot->stData.u64LastHbMonoMs = u64Now;
  pstSlot->stData.u64LeaseExpireMs = (DM_TRUE == bf__push_is_steady_state(pstSet->eState))
                                         ? 0u
                                         : (u64Now + (uint64)BF_PUSH_LEASE_MS);
}

static void bf__push_reset_slot_idle(dm_io bf__push_bot_slot_st *pstSlot, dm_in uint64 u64Now)
{
  if (BF_BOT_ST_IDLE != pstSlot->stData.eState)
  {
    pstSlot->stData.u64StateChangedMonoMs = u64Now;
  }
  pstSlot->stData.eState = BF_BOT_ST_IDLE;
  pstSlot->stData.i64ActiveTurnID = 0;
  pstSlot->stData.i64ActiveConvID = 0;
  pstSlot->stData.acActiveTurnUID[0] = '\0';
  pstSlot->stData.acActiveConvUID[0] = '\0';
  pstSlot->stData.acExecDeviceID[0] = '\0';
  pstSlot->stData.bCanStop = DM_FALSE;
  pstSlot->stData.u64LeaseExpireMs = 0u;
  pstSlot->stData.u64LastHbMonoMs = u64Now;
  pstSlot->stData.acWaitKind[0] = '\0';
  pstSlot->stData.acWaitRefID[0] = '\0';
  pstSlot->stData.acErrorSummary[0] = '\0';
  pstSlot->stData.i64TurnStartedMs = 0;
}

int push_presence_set(dm_in const bf_push_presence_set_st *pstSet)
{
  bf__push_bot_slot_st *pstSlot = NULL;
  uint64 u64Now = 0u;
  bf_bot_presence_state_et eCur = BF_BOT_ST_IDLE;

  if ((DM_FALSE == g_stPush.bInit) || (NULL == pstSet) || (pstSet->i64BotID <= 0) ||
      (DM_FALSE == bf__push_state_valid(pstSet->eState)))
  {
    return DM_INVALID;
  }

  u64Now = bf__push_now_mono_ms();
  pstSlot = bf__push_find_bot(pstSet->i64BotID);
  if (NULL == pstSlot)
  {
    /* 未登记 Bot 默认为 IDLE；非法直接跃迁到 STREAMING/CANCELLING 须拦截 */
    if (DM_FALSE == bf__push_transition_allowed(BF_BOT_ST_IDLE, pstSet->eState))
    {
      bf_dfx_ctx_st stDfx = {.pcOp = "PUSH_PRESENCE_REJECT",
                             .i64BotID = pstSet->i64BotID,
                             .i64TurnID = pstSet->i64ActiveTurnID,
                             .i32Rc = DM_INVALID};
      g_stPush.stStats.u64StaleTurnRejected++;
      BF_DFX_WARN_RL(&g_stPushPresenceRejRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                     "reason=illegal_from_idle to=%d", (int)pstSet->eState);
      return DM_INVALID;
    }
    pstSlot = bf__push_alloc_bot_slot(pstSet->i64BotID, u64Now);
    if (NULL == pstSlot)
    {
      return DM_BUSY;
    }
  }

  eCur = (DM_TRUE == pstSlot->bRemoteOrigin) ? BF_BOT_ST_IDLE : pstSlot->stData.eState;
  {
    bf_bot_presence_state_et ePrevActual = pstSlot->stData.eState;
    int iEmitRc = DM_OK;
    if (DM_FALSE == bf__push_transition_allowed(eCur, pstSet->eState))
    {
      bf_dfx_ctx_st stDfx = {.pcOp = "PUSH_PRESENCE_REJECT",
                             .i64BotID = pstSet->i64BotID,
                             .i64TurnID = pstSet->i64ActiveTurnID,
                             .i32Rc = DM_INVALID};
      g_stPush.stStats.u64StaleTurnRejected++;
      BF_DFX_WARN_RL(&g_stPushPresenceRejRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                     "reason=illegal_transition from=%d to=%d", (int)eCur, (int)pstSet->eState);
      return DM_INVALID;
    }

    /* 旧 turn_id 反向回写保护（TC-SVC-007） */
    if ((BF_BOT_ST_IDLE == eCur) && (BF_BOT_ST_IDLE != pstSet->eState) &&
        (0 != pstSlot->i64LastDoneTurnID) &&
        (pstSet->i64ActiveTurnID == pstSlot->i64LastDoneTurnID))
    {
      bf_dfx_ctx_st stDfx = {.pcOp = "PUSH_PRESENCE_REJECT",
                             .i64BotID = pstSet->i64BotID,
                             .i64TurnID = pstSet->i64ActiveTurnID,
                             .i32Rc = DM_INVALID};
      g_stPush.stStats.u64StaleTurnRejected++;
      BF_DFX_WARN_RL(&g_stPushPresenceRejRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                     "reason=stale_turn_replay");
      return DM_INVALID;
    }
    if ((DM_FALSE == pstSlot->bRemoteOrigin) && (DM_TRUE == bf__push_is_turn_active_state(eCur)) &&
        (0 != pstSlot->stData.i64ActiveTurnID) && (0 != pstSet->i64ActiveTurnID) &&
        (pstSet->i64ActiveTurnID != pstSlot->stData.i64ActiveTurnID))
    {
      bf_dfx_ctx_st stDfx = {.pcOp = "PUSH_PRESENCE_REJECT",
                             .i64BotID = pstSet->i64BotID,
                             .i64TurnID = pstSet->i64ActiveTurnID,
                             .i32Rc = DM_INVALID};
      g_stPush.stStats.u64StaleTurnRejected++;
      BF_DFX_WARN_RL(&g_stPushPresenceRejRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                     "reason=mismatched_turn cur_turn=%lld",
                     (long long)pstSlot->stData.i64ActiveTurnID);
      return DM_INVALID;
    }

    if (BF_BOT_ST_IDLE == pstSet->eState)
    {
      if ((DM_FALSE == pstSlot->bRemoteOrigin) && (0 != pstSlot->stData.i64ActiveTurnID))
      {
        pstSlot->i64LastDoneTurnID = pstSlot->stData.i64ActiveTurnID;
      }
      if ((NULL != pstSet->pcBotUID) && ('\0' != pstSet->pcBotUID[0]))
      {
        bf_str_copy(pstSlot->stData.acBotUID, sizeof(pstSlot->stData.acBotUID), pstSet->pcBotUID);
      }
      bf__push_reset_slot_idle(pstSlot, u64Now);
    }
    else
    {
      bf__push_apply_non_idle(pstSlot, eCur, pstSet, u64Now);
    }
    pstSlot->bRemoteOrigin = DM_FALSE;
    pstSlot->acSourcePeerID[0] = '\0';
    pstSlot->u64RemoteBootEpoch = 0u;
    pstSlot->u64RemotePresenceSeq = 0u;
    pstSlot->stData.u64BootEpoch = g_stPush.u64BootEpoch;
    if (pstSet->i64LastCompletedAtMs > pstSlot->stData.i64LastCompletedAtMs)
    {
      pstSlot->stData.i64LastCompletedAtMs = pstSet->i64LastCompletedAtMs;
    }

    pstSlot->u64LastTouchMonoMs = u64Now;
    g_stPush.u64GlobalPresenceSeq++;
    pstSlot->stData.u64PresenceSeq = g_stPush.u64GlobalPresenceSeq;
    iEmitRc = bf__push_emit_presence(&pstSlot->stData, DM_FALSE);
    if ((NULL != g_stPush.pfStateCb) && (ePrevActual != pstSlot->stData.eState))
    {
      g_stPush.pfStateCb(pstSlot->stData.i64BotID, ePrevActual, pstSlot->stData.eState,
                         pstSlot->stData.acErrorSummary, g_stPush.pvStateUser);
    }
    return iEmitRc;
  }
}

static bool_t bf__push_remote_is_stale(dm_in const bf__push_bot_slot_st *pstSlot,
                                       dm_in const char *pcSrcPeerID,
                                       dm_in uint64 u64RemoteBootEpoch, dm_in uint64 u64RemoteSeq)
{
  if ((DM_FALSE == pstSlot->bRemoteOrigin) || (0 != strcmp(pstSlot->acSourcePeerID, pcSrcPeerID)))
  {
    return DM_FALSE;
  }
  if (0u == u64RemoteBootEpoch)
  {
    /* R-5: u64RemoteBootEpoch==0 表示内部本地状态转移（leave_wait/reconcile），
     * 当槽已有有效 remote_boot_epoch 时绝不丢弃；仅在无 epoch 的兼容路径按 seq 防倒退。 */
    if ((0u == pstSlot->u64RemoteBootEpoch) && (0u != u64RemoteSeq) &&
        (u64RemoteSeq <= pstSlot->u64RemotePresenceSeq))
    {
      return DM_TRUE;
    }
    return DM_FALSE;
  }
  if (0u != pstSlot->u64RemoteBootEpoch)
  {
    if (u64RemoteBootEpoch < pstSlot->u64RemoteBootEpoch)
    {
      return DM_TRUE;
    }
    if ((u64RemoteBootEpoch == pstSlot->u64RemoteBootEpoch) && (0u != u64RemoteSeq) &&
        (u64RemoteSeq <= pstSlot->u64RemotePresenceSeq))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void bf__push_remote_update_watermark(dm_io bf__push_bot_slot_st *pstSlot,
                                             dm_in const char *pcSrcPeerID,
                                             dm_in uint64 u64RemoteBootEpoch,
                                             dm_in uint64 u64RemoteSeq)
{
  bool_t bPeerChanged = (0 != strcmp(pstSlot->acSourcePeerID, pcSrcPeerID)) ? DM_TRUE : DM_FALSE;

  if (DM_TRUE == bPeerChanged)
  {
    bf_str_copy(pstSlot->acSourcePeerID, sizeof(pstSlot->acSourcePeerID), pcSrcPeerID);
  }
  if (0u != u64RemoteBootEpoch)
  {
    if ((DM_TRUE == bPeerChanged) || (0u == pstSlot->u64RemoteBootEpoch) ||
        (u64RemoteBootEpoch > pstSlot->u64RemoteBootEpoch))
    {
      pstSlot->u64RemoteBootEpoch = u64RemoteBootEpoch;
      pstSlot->u64RemotePresenceSeq = u64RemoteSeq;
    }
    else if ((u64RemoteBootEpoch == pstSlot->u64RemoteBootEpoch) &&
             (u64RemoteSeq > pstSlot->u64RemotePresenceSeq))
    {
      pstSlot->u64RemotePresenceSeq = u64RemoteSeq;
    }
    pstSlot->stData.u64BootEpoch = u64RemoteBootEpoch;
  }
  else if (0u == pstSlot->u64RemoteBootEpoch)
  {
    if (DM_TRUE == bPeerChanged)
    {
      pstSlot->u64RemotePresenceSeq = u64RemoteSeq;
    }
    else if (u64RemoteSeq > pstSlot->u64RemotePresenceSeq)
    {
      pstSlot->u64RemotePresenceSeq = u64RemoteSeq;
    }
  }
}

int push_presence_set_remote(dm_in const char *pcSrcPeerID, dm_in uint64 u64RemoteBootEpoch,
                             dm_in uint64 u64RemoteSeq, dm_in const bf_push_presence_set_st *pstSet)
{
  bf__push_bot_slot_st *pstSlot = NULL;
  uint64 u64Now = 0u;
  bf_bot_presence_state_et eCur = BF_BOT_ST_IDLE;
  int64 i64SavedLastDone = 0;

  if ((DM_FALSE == g_stPush.bInit) || (NULL == pcSrcPeerID) || ('\0' == pcSrcPeerID[0]) ||
      (NULL == pstSet) || (pstSet->i64BotID <= 0) ||
      (DM_FALSE == bf__push_state_valid(pstSet->eState)))
  {
    return DM_INVALID;
  }

  u64Now = bf__push_now_mono_ms();
  pstSlot = bf__push_find_bot(pstSet->i64BotID);
  if (NULL == pstSlot)
  {
    if (BF_BOT_ST_IDLE == pstSet->eState)
    {
      return DM_OK;
    }
    pstSlot = bf__push_alloc_bot_slot(pstSet->i64BotID, u64Now);
    if (NULL == pstSlot)
    {
      return DM_BUSY;
    }
  }
  else
  {
    if ((DM_FALSE == pstSlot->bRemoteOrigin) && (BF_BOT_ST_IDLE != pstSlot->stData.eState) &&
        (0 != strcmp(pstSlot->stData.acExecDeviceID, pcSrcPeerID)))
    {
      return DM_OK;
    }
    if (DM_TRUE == bf__push_remote_is_stale(pstSlot, pcSrcPeerID, u64RemoteBootEpoch, u64RemoteSeq))
    {
      return DM_OK;
    }
  }

  eCur = pstSlot->stData.eState;
  i64SavedLastDone = pstSlot->i64LastDoneTurnID;
  if (BF_BOT_ST_IDLE == pstSet->eState)
  {
    if ((NULL != pstSet->pcBotUID) && ('\0' != pstSet->pcBotUID[0]))
    {
      bf_str_copy(pstSlot->stData.acBotUID, sizeof(pstSlot->stData.acBotUID), pstSet->pcBotUID);
    }
    bf__push_reset_slot_idle(pstSlot, u64Now);
  }
  else
  {
    bf__push_apply_non_idle(pstSlot, eCur, pstSet, u64Now);
    if ('\0' == pstSlot->stData.acExecDeviceID[0])
    {
      bf_str_copy(pstSlot->stData.acExecDeviceID, sizeof(pstSlot->stData.acExecDeviceID),
                  pcSrcPeerID);
    }
  }
  pstSlot->i64LastDoneTurnID = i64SavedLastDone;
  bf__push_remote_update_watermark(pstSlot, pcSrcPeerID, u64RemoteBootEpoch, u64RemoteSeq);
  pstSlot->bRemoteOrigin = DM_TRUE;
  if (pstSet->i64LastCompletedAtMs > pstSlot->stData.i64LastCompletedAtMs)
  {
    pstSlot->stData.i64LastCompletedAtMs = pstSet->i64LastCompletedAtMs;
  }
  pstSlot->u64LastTouchMonoMs = u64Now;
  if ((0u != u64RemoteBootEpoch) && (0u != u64RemoteSeq))
  {
    pstSlot->stData.u64BootEpoch = u64RemoteBootEpoch;
    pstSlot->stData.u64PresenceSeq = u64RemoteSeq;
  }
  else
  {
    pstSlot->stData.u64BootEpoch = g_stPush.u64BootEpoch;
    g_stPush.u64GlobalPresenceSeq++;
    pstSlot->stData.u64PresenceSeq = g_stPush.u64GlobalPresenceSeq;
  }
  {
    int iEmitRc = bf__push_emit_presence(&pstSlot->stData, DM_TRUE);
    if ((NULL != g_stPush.pfStateCb) && (eCur != pstSlot->stData.eState))
    {
      g_stPush.pfStateCb(pstSlot->stData.i64BotID, eCur, pstSlot->stData.eState,
                         pstSlot->stData.acErrorSummary, g_stPush.pvStateUser);
    }
    return iEmitRc;
  }
}

int push_presence_get(dm_in int64 i64BotID, dm_out bf_push_presence_st *pstOut)
{
  bf__push_bot_slot_st *pstSlot = NULL;

  if ((DM_FALSE == g_stPush.bInit) || (i64BotID <= 0) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  pstSlot = bf__push_find_bot(i64BotID);
  if (NULL == pstSlot)
  {
    pstOut->i64BotID = i64BotID;
    pstOut->eState = BF_BOT_ST_IDLE;
    pstOut->u64PresenceSeq = 0u;
    pstOut->bCanStop = DM_FALSE;
    return DM_OK;
  }
  *pstOut = pstSlot->stData;
  return DM_OK;
}

uint32 push_presence_list_all(dm_out bf_push_presence_st *pastOut, dm_in uint32 u32Cap)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;

  if ((DM_FALSE == g_stPush.bInit) || (NULL == pastOut) || (0u == u32Cap))
  {
    return 0u;
  }
  for (u32I = 0u; (u32I < BF_PUSH_BOT_MAX) && (u32Cnt < u32Cap); u32I++)
  {
    if (DM_TRUE == g_stPush.astBots[u32I].bUsed)
    {
      pastOut[u32Cnt++] = g_stPush.astBots[u32I].stData;
    }
  }
  return u32Cnt;
}

uint32 push_presence_list_local_active(dm_out bf_push_presence_st *pastOut, dm_in uint32 u32Cap)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;

  if ((DM_FALSE == g_stPush.bInit) || (NULL == pastOut) || (0u == u32Cap))
  {
    return 0u;
  }
  for (u32I = 0u; (u32I < BF_PUSH_BOT_MAX) && (u32Cnt < u32Cap); u32I++)
  {
    const bf__push_bot_slot_st *pstS = &g_stPush.astBots[u32I];
    if ((DM_TRUE == pstS->bUsed) && (DM_FALSE == pstS->bRemoteOrigin) &&
        (BF_BOT_ST_IDLE != pstS->stData.eState))
    {
      pastOut[u32Cnt++] = pstS->stData;
    }
  }
  return u32Cnt;
}

int push_presence_heartbeat(dm_in int64 i64BotID, dm_in int64 i64TurnID)
{
  bf__push_bot_slot_st *pstSlot = NULL;
  uint64 u64Now = 0u;

  if ((DM_FALSE == g_stPush.bInit) || (i64BotID <= 0))
  {
    return DM_INVALID;
  }
  pstSlot = bf__push_find_bot(i64BotID);
  if ((NULL == pstSlot) || (BF_BOT_ST_IDLE == pstSlot->stData.eState))
  {
    return DM_NOT_FOUND;
  }
  if ((0 != pstSlot->stData.i64ActiveTurnID) && (pstSlot->stData.i64ActiveTurnID != i64TurnID))
  {
    return DM_INVALID;
  }
  /* 纯内存 O(1) 续租 60s，绝不发任何冗余推送帧；稳态/等待人类态保持免扫 */
  u64Now = bf__push_now_mono_ms();
  pstSlot->stData.u64LastHbMonoMs = u64Now;
  if (DM_FALSE == bf__push_is_steady_state(pstSlot->stData.eState))
  {
    pstSlot->stData.u64LeaseExpireMs = u64Now + (uint64)BF_PUSH_LEASE_MS;
  }
  pstSlot->u64LastTouchMonoMs = u64Now;
  return DM_OK;
}

int push_presence_heartbeat_remote(dm_in const char *pcSrcPeerID, dm_in int64 i64BotID)
{
  bf__push_bot_slot_st *pstSlot = NULL;
  uint64 u64Now = 0u;

  if ((DM_FALSE == g_stPush.bInit) || (NULL == pcSrcPeerID) || ('\0' == pcSrcPeerID[0]) ||
      (i64BotID <= 0))
  {
    return DM_INVALID;
  }
  pstSlot = bf__push_find_bot(i64BotID);
  if ((NULL == pstSlot) || (BF_BOT_ST_IDLE == pstSlot->stData.eState))
  {
    return DM_NOT_FOUND;
  }
  if ((0 != strcmp(pstSlot->acSourcePeerID, pcSrcPeerID)) &&
      (0 != strcmp(pstSlot->stData.acExecDeviceID, pcSrcPeerID)))
  {
    return DM_INVALID;
  }
  u64Now = bf__push_now_mono_ms();
  pstSlot->stData.u64LastHbMonoMs = u64Now;
  if (DM_FALSE == bf__push_is_steady_state(pstSlot->stData.eState))
  {
    pstSlot->stData.u64LeaseExpireMs = u64Now + (uint64)BF_PUSH_LEASE_MS;
  }
  pstSlot->u64LastTouchMonoMs = u64Now;
  return DM_OK;
}

uint32 push_presence_clear_peer(dm_in const char *pcPeerID)
{
  uint32 u32I = 0u;
  uint32 u32Cleared = 0u;
  uint64 u64Now = 0u;

  if ((DM_FALSE == g_stPush.bInit) || (NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return 0u;
  }
  u64Now = bf__push_now_mono_ms();
  for (u32I = 0u; u32I < BF_PUSH_BOT_MAX; u32I++)
  {
    bf__push_bot_slot_st *pstSlot = &g_stPush.astBots[u32I];
    bool_t bMatch = DM_FALSE;
    bool_t bWasIdle = DM_FALSE;

    if (DM_FALSE == pstSlot->bUsed)
    {
      continue;
    }
    if (((DM_TRUE == pstSlot->bRemoteOrigin) && (0 == strcmp(pstSlot->acSourcePeerID, pcPeerID))) ||
        (0 == strcmp(pstSlot->stData.acExecDeviceID, pcPeerID)))
    {
      bMatch = DM_TRUE;
    }
    if (DM_FALSE == bMatch)
    {
      continue;
    }
    /* P0-10 + BF-674 R1: 连同 IDLE 槽清空远端水位；非 IDLE 切 IDLE 时用栈拷贝发单调版本 +
     * acPrevExec */
    bWasIdle = (BF_BOT_ST_IDLE == pstSlot->stData.eState) ? DM_TRUE : DM_FALSE;
    {
      bf_bot_presence_state_et ePrevState = pstSlot->stData.eState;
      uint64 u64PrevEpoch = pstSlot->stData.u64BootEpoch;
      uint64 u64PrevSeq = pstSlot->stData.u64PresenceSeq;
      char acPrevExec[64];
      bf_str_copy(acPrevExec, sizeof(acPrevExec),
                  ('\0' != pstSlot->stData.acExecDeviceID[0]) ? pstSlot->stData.acExecDeviceID
                                                              : pstSlot->acSourcePeerID);
      bf__push_reset_slot_idle(pstSlot, u64Now);
      pstSlot->bRemoteOrigin = DM_FALSE;
      pstSlot->acSourcePeerID[0] = '\0';
      pstSlot->u64RemoteBootEpoch = 0u;
      pstSlot->u64RemotePresenceSeq = 0u;
      pstSlot->u64LastTouchMonoMs = u64Now;
      if (DM_FALSE == bWasIdle)
      {
        uint64 u64EmitEpoch =
            (g_stPush.u64BootEpoch > u64PrevEpoch) ? g_stPush.u64BootEpoch : u64PrevEpoch;
        uint64 u64EmitSeq =
            (u64EmitEpoch == u64PrevEpoch) ? (u64PrevSeq + 1u) : (++g_stPush.u64GlobalPresenceSeq);
        bf_push_presence_st stEmit;
        pstSlot->stData.u64BootEpoch = u64EmitEpoch;
        pstSlot->stData.u64PresenceSeq = u64EmitSeq;
        stEmit = pstSlot->stData;
        bf_str_copy(stEmit.acExecDeviceID, sizeof(stEmit.acExecDeviceID), acPrevExec);
        (void)bf__push_emit_presence(&stEmit, DM_TRUE);
        if (NULL != g_stPush.pfStateCb)
        {
          g_stPush.pfStateCb(pstSlot->stData.i64BotID, ePrevState, BF_BOT_ST_IDLE, "",
                             g_stPush.pvStateUser);
        }
        u32Cleared++;
      }
      else
      {
        pstSlot->stData.u64BootEpoch = g_stPush.u64BootEpoch;
      }
    }
  }
  return u32Cleared;
}

uint32 push_presence_sweep(dm_in uint64 u64NowMonoMs)
{
  uint32 u32I = 0u;
  uint32 u32Swept = 0u;

  if (DM_FALSE == g_stPush.bInit)
  {
    return 0u;
  }
  for (u32I = 0u; u32I < BF_PUSH_BOT_MAX; u32I++)
  {
    bf__push_bot_slot_st *pstSlot = &g_stPush.astBots[u32I];
    if ((DM_FALSE == pstSlot->bUsed) ||
        (DM_TRUE == bf__push_is_steady_state(pstSlot->stData.eState)) ||
        (0u == pstSlot->stData.u64LeaseExpireMs))
    {
      continue;
    }
    /* 无符号单调时钟差值比较，天然抗 NTP 挂钟跳变 */
    if ((int64)(u64NowMonoMs - pstSlot->stData.u64LeaseExpireMs) >= 0)
    {
      bf_bot_presence_state_et ePrevState = pstSlot->stData.eState;
      bool_t bWasRemote = pstSlot->bRemoteOrigin;
      uint64 u64PrevEpoch = pstSlot->stData.u64BootEpoch;
      uint64 u64PrevSeq = pstSlot->stData.u64PresenceSeq;
      char acPrevExec[64];
      uint64 u64EmitEpoch = 0u;
      uint64 u64EmitSeq = 0u;
      bf_push_presence_st stEmit;
      bf_dfx_ctx_st stDfx = {.pcOp = "PRESENCE_EXPIRE",
                             .i64ConvID = pstSlot->stData.i64ActiveConvID,
                             .i64BotID = pstSlot->stData.i64BotID,
                             .i64TurnID = pstSlot->stData.i64ActiveTurnID,
                             .i32Rc = DM_TIMEOUT};
      bf_str_copy(acPrevExec, sizeof(acPrevExec),
                  ('\0' != pstSlot->stData.acExecDeviceID[0]) ? pstSlot->stData.acExecDeviceID
                                                              : pstSlot->acSourcePeerID);
      BF_DFX_WARN_RL(&g_stPresenceExpireRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                     "exec=%s state=%d", pstSlot->stData.acExecDeviceID,
                     (int)pstSlot->stData.eState);
      if ((DM_FALSE == bWasRemote) && (0 != pstSlot->stData.i64ActiveTurnID))
      {
        pstSlot->i64LastDoneTurnID = pstSlot->stData.i64ActiveTurnID;
      }
      bf__push_reset_slot_idle(pstSlot, u64NowMonoMs);
      pstSlot->bRemoteOrigin = DM_FALSE;
      pstSlot->acSourcePeerID[0] = '\0';
      pstSlot->u64RemoteBootEpoch = 0u;
      pstSlot->u64RemotePresenceSeq = 0u;
      u64EmitEpoch = (g_stPush.u64BootEpoch > u64PrevEpoch) ? g_stPush.u64BootEpoch : u64PrevEpoch;
      u64EmitSeq =
          (u64EmitEpoch == u64PrevEpoch) ? (u64PrevSeq + 1u) : (++g_stPush.u64GlobalPresenceSeq);
      pstSlot->stData.u64BootEpoch = u64EmitEpoch;
      pstSlot->stData.u64PresenceSeq = u64EmitSeq;
      pstSlot->u64LastTouchMonoMs = u64NowMonoMs;
      stEmit = pstSlot->stData;
      bf_str_copy(stEmit.acExecDeviceID, sizeof(stEmit.acExecDeviceID), acPrevExec);
      (void)bf__push_emit_presence(&stEmit, bWasRemote);
      if ((NULL != g_stPush.pfStateCb) && (ePrevState != BF_BOT_ST_IDLE))
      {
        g_stPush.pfStateCb(pstSlot->stData.i64BotID, ePrevState, BF_BOT_ST_IDLE, "",
                           g_stPush.pvStateUser);
      }
      g_stPush.stStats.u64LeaseSweptCount++;
      u32Swept++;
    }
  }
  return u32Swept;
}
