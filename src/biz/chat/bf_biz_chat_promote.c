/**
 ******************************************************************************
 * @file    bf_biz_chat_promote.c
 * @brief   BF-675 原子插队单条 QUEUED 消息引擎（5937 chat.msg.promote）：
 *          - 单事务 BEGIN IMMEDIATE 原子 CAS，绝不整批合并早先排队消息；
 *          - Branch 1 IDLE 直跑 / Branch 2 同窗原生 Steer（失败链式落库回退后再打断）；
 *          - Branch 3 主线程 bDbInFlight + mailbox_preempt_conv 四窗口防重与精准单条派发标记。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.promote"

#include "bf_biz_chat_priv.h"

#include <dm.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

#define BF_PROMOTE_GUARD_TTL_MS 30000ULL

typedef struct bf_promote_guard_ent
{
  bool_t bUsed;
  int64 i64ConvID;
  int64 i64MsgID;
  char acConvUID[BF_CHAT_UID_CAP];
  char acMsgUID[BF_CHAT_UID_CAP];
  bool_t bDbInFlight;
  uint64 u64InFlightMonoMs;
} bf_promote_guard_ent_st;

typedef struct bf_promote_exact_ent
{
  bool_t bUsed;
  int64 i64BotID;
  int64 i64ConvID;
  int64 i64MsgID;
  uint64 u64ArmedMonoMs;
} bf_promote_exact_ent_st;

typedef enum bf_promote_branch
{
  BF_PROMOTE_BR_NONE = 0,
  BF_PROMOTE_BR_DISPATCH = 1,
  BF_PROMOTE_BR_STEER = 2,
  BF_PROMOTE_BR_INTERRUPT = 3
} bf_promote_branch_en;

typedef struct bf_promote_job
{
  uint32 u32GuardIdx;
  int64 i64ConvID;
  int64 i64MsgID;
  char acConvUID[BF_CHAT_UID_CAP];
  char acMsgUID[BF_CHAT_UID_CAP];
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ActiveTurnID;
  bool_t bSameConvActive;
  bool_t bIsFirstSessionTurn;
  bf_promote_branch_en eBranch;
  bf_chat_rt_snap_st stSnap;
  bf_chat_dispatch_out_st stDisp;
  bf_chat_promote_out_st stOut;
  bf_chat_promote_cb pfDone;
  void *pvUser;
} bf_promote_job_st;

typedef struct bf_promote_requeue_job
{
  uint32 u32GuardIdx;
  int64 i64ConvID;
  int64 i64MsgID;
  char acMsgUID[BF_CHAT_UID_CAP];
  int64 i64BotID;
  int64 i64ActiveTurnID;
  bf_chat_promote_out_st stOut;
  bf_chat_promote_cb pfDone;
  void *pvUser;
} bf_promote_requeue_job_st;

static bf_promote_guard_ent_st s_astPromoteGuards[BF_CHAT_BOT_CACHE_MAX];
static bf_promote_exact_ent_st s_astPromoteExact[BF_CHAT_BOT_CACHE_MAX];

/* ======================== 1. 主线程四窗口防重与精准单条标记 ======================== */

static bool_t bf_promote__guard_matches(dm_in const bf_promote_guard_ent_st *pstE,
                                        dm_in int64 i64ConvID, dm_in int64 i64MsgID,
                                        dm_in const char *pcConvUid, dm_in const char *pcMsgUid)
{
  if ((i64ConvID > 0) && (pstE->i64ConvID == i64ConvID))
  {
    return DM_TRUE;
  }
  if ((i64MsgID > 0) && (pstE->i64MsgID == i64MsgID))
  {
    return DM_TRUE;
  }
  if ((NULL != pcConvUid) && ('\0' != pcConvUid[0]) && (0 == strcmp(pstE->acConvUID, pcConvUid)))
  {
    return DM_TRUE;
  }
  if ((NULL != pcMsgUid) && ('\0' != pcMsgUid[0]) && (0 == strcmp(pstE->acMsgUID, pcMsgUid)))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static int bf_promote__guard_acquire(dm_in int64 i64ConvID, dm_in int64 i64MsgID,
                                     dm_in const char *pcConvUid, dm_in const char *pcMsgUid,
                                     dm_out uint32 *pu32IdxOut)
{
  uint64 u64Now = (uint64)bf_now_mono_ms();
  uint32 u32Free = BF_CHAT_BOT_CACHE_MAX;
  uint32 u32I = 0u;

  *pu32IdxOut = BF_CHAT_BOT_CACHE_MAX;
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    bf_promote_guard_ent_st *pstE = &s_astPromoteGuards[u32I];
    if ((DM_TRUE == pstE->bUsed) && (u64Now >= pstE->u64InFlightMonoMs) &&
        ((u64Now - pstE->u64InFlightMonoMs) >= BF_PROMOTE_GUARD_TTL_MS))
    {
      memset(pstE, 0, sizeof(*pstE));
    }
    if ((DM_TRUE == pstE->bUsed) && (DM_TRUE == pstE->bDbInFlight) &&
        (DM_TRUE == bf_promote__guard_matches(pstE, i64ConvID, i64MsgID, pcConvUid, pcMsgUid)))
    {
      return DM_BUSY;
    }
    if ((BF_CHAT_BOT_CACHE_MAX == u32Free) && (DM_TRUE != pstE->bUsed))
    {
      u32Free = u32I;
    }
  }
  if (BF_CHAT_BOT_CACHE_MAX == u32Free)
  {
    return DM_BUSY;
  }
  s_astPromoteGuards[u32Free].bUsed = DM_TRUE;
  s_astPromoteGuards[u32Free].i64ConvID = i64ConvID;
  s_astPromoteGuards[u32Free].i64MsgID = i64MsgID;
  bf_chat__copy_str(s_astPromoteGuards[u32Free].acConvUID,
                    sizeof(s_astPromoteGuards[u32Free].acConvUID), pcConvUid);
  bf_chat__copy_str(s_astPromoteGuards[u32Free].acMsgUID,
                    sizeof(s_astPromoteGuards[u32Free].acMsgUID), pcMsgUid);
  s_astPromoteGuards[u32Free].bDbInFlight = DM_TRUE;
  s_astPromoteGuards[u32Free].u64InFlightMonoMs = u64Now;
  *pu32IdxOut = u32Free;
  return DM_OK;
}

static void bf_promote__guard_release(dm_in uint32 u32Idx)
{
  if (u32Idx < BF_CHAT_BOT_CACHE_MAX)
  {
    memset(&s_astPromoteGuards[u32Idx], 0, sizeof(s_astPromoteGuards[u32Idx]));
  }
}

static void bf_promote__arm_exact_single(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                         dm_in int64 i64MsgID)
{
  uint64 u64Now = (uint64)bf_now_mono_ms();
  uint32 u32Slot = BF_CHAT_BOT_CACHE_MAX;
  uint32 u32I = 0u;

  if ((i64BotID <= 0) || (i64ConvID <= 0) || (i64MsgID <= 0))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    bf_promote_exact_ent_st *pstE = &s_astPromoteExact[u32I];
    if ((DM_TRUE == pstE->bUsed) && (u64Now >= pstE->u64ArmedMonoMs) &&
        ((u64Now - pstE->u64ArmedMonoMs) >= BF_PROMOTE_GUARD_TTL_MS))
    {
      memset(pstE, 0, sizeof(*pstE));
    }
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64BotID == i64BotID))
    {
      u32Slot = u32I;
      break;
    }
    if ((BF_CHAT_BOT_CACHE_MAX == u32Slot) && (DM_TRUE != pstE->bUsed))
    {
      u32Slot = u32I;
    }
  }
  if (u32Slot < BF_CHAT_BOT_CACHE_MAX)
  {
    s_astPromoteExact[u32Slot].bUsed = DM_TRUE;
    s_astPromoteExact[u32Slot].i64BotID = i64BotID;
    s_astPromoteExact[u32Slot].i64ConvID = i64ConvID;
    s_astPromoteExact[u32Slot].i64MsgID = i64MsgID;
    s_astPromoteExact[u32Slot].u64ArmedMonoMs = u64Now;
  }
}

static void bf_promote__clear_exact_single(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                           dm_in int64 i64MsgID)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    bf_promote_exact_ent_st *pstE = &s_astPromoteExact[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64BotID == i64BotID) &&
        (pstE->i64ConvID == i64ConvID) && (pstE->i64MsgID == i64MsgID))
    {
      memset(pstE, 0, sizeof(*pstE));
    }
  }
}

bool_t bf_chat_promote_consume_exact_single(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                            dm_in int64 i64MsgID)
{
  uint64 u64Now = (uint64)bf_now_mono_ms();
  uint32 u32I = 0u;

  if ((i64BotID <= 0) || (i64ConvID <= 0) || (i64MsgID <= 0))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    bf_promote_exact_ent_st *pstE = &s_astPromoteExact[u32I];
    if (DM_TRUE != pstE->bUsed)
    {
      continue;
    }
    if ((u64Now >= pstE->u64ArmedMonoMs) &&
        ((u64Now - pstE->u64ArmedMonoMs) >= BF_PROMOTE_GUARD_TTL_MS))
    {
      memset(pstE, 0, sizeof(*pstE));
      continue;
    }
    if ((pstE->i64BotID == i64BotID) && (pstE->i64ConvID == i64ConvID) &&
        (pstE->i64MsgID == i64MsgID))
    {
      memset(pstE, 0, sizeof(*pstE));
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

/* ======================== 2. Branch 2 Steer 失败链式落库回退 ======================== */

static int bf_chat__promote_requeue_steer_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_promote_requeue_job_st *pstRq = (bf_promote_requeue_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int64 i64Now = bf_now_utc_ms();
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_msg SET queue_state='QUEUED', fed_turn_id=0, fed_turn_uid='', "
                   "card_json='{}', updated_ms=?1 "
                   "WHERE id=?2 AND conv_id=?3 AND queue_state='DISPATCHED' AND fed_turn_id=?4;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64Now);
    (void)dm_db_bind_int64(pstStmt, 2, pstRq->i64MsgID);
    (void)dm_db_bind_int64(pstStmt, 3, pstRq->i64ConvID);
    (void)dm_db_bind_int64(pstStmt, 4, pstRq->i64ActiveTurnID);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  if (DM_OK == iRc)
  {
    return dm_db_commit(pstDb);
  }
  dm_db_rollback(pstDb);
  return iRc;
}

static void bf_chat__promote_requeue_steer_done(dm_in int iRqRc, dm_io void *pvUser)
{
  bf_promote_requeue_job_st *pstRq = (bf_promote_requeue_job_st *)pvUser;
  int iFinalRc = DM_BUSY;

  if (NULL == pstRq)
  {
    return;
  }
  if ('\0' != pstRq->acMsgUID[0])
  {
    bf_chat__notify_sync_change("msg", pstRq->acMsgUID, NULL);
  }
  bf_chat__emit_msg_requeued_push(pstRq->i64ConvID, pstRq->i64BotID, &pstRq->i64MsgID, 1u);
  pstRq->stOut.i64TurnID = 0;
  pstRq->stOut.acTurnUID[0] = '\0';
  pstRq->stOut.eQueueState = BF_QSTATE_QUEUED;

  if ((DM_OK == iRqRc) && (pstRq->i64ActiveTurnID > 0) &&
      (NULL != g_stBfChatMgr.stHooks.pfOnInterruptAndSend) &&
      (bf_chat_mailbox_preempt_conv(pstRq->i64BotID) <= 0))
  {
    int iIntRc = DM_OK;
    bf_promote__arm_exact_single(pstRq->i64BotID, pstRq->i64ConvID, pstRq->i64MsgID);
    bf_chat_mailbox_mark_cancelling_preempt(pstRq->i64BotID, pstRq->i64ActiveTurnID,
                                            pstRq->i64ConvID);
    iIntRc = g_stBfChatMgr.stHooks.pfOnInterruptAndSend(pstRq->i64ActiveTurnID, pstRq->i64BotID,
                                                        pstRq->i64ConvID, pstRq->i64MsgID, DM_FALSE,
                                                        g_stBfChatMgr.stHooks.pvUser);
    bf_promote__clear_exact_single(pstRq->i64BotID, pstRq->i64ConvID, pstRq->i64MsgID);
    if (DM_OK == iIntRc)
    {
      bf_chat__copy_str(pstRq->stOut.acAction, sizeof(pstRq->stOut.acAction), "interrupted");
      iFinalRc = DM_OK;
    }
    else
    {
      bf_chat_mailbox_clear_preempt(pstRq->i64BotID, pstRq->i64ConvID);
      iFinalRc = DM_BUSY;
    }
  }
  bf_promote__guard_release(pstRq->u32GuardIdx);
  if (NULL != pstRq->pfDone)
  {
    pstRq->pfDone(iFinalRc, &pstRq->stOut, pstRq->pvUser);
  }
  dm_free_tag(pstRq);
}

/* ======================== 3. DB 原子 CAS 三分支决策与提交 ======================== */

static int bf_promote__db_resolve_ids(dm_in dm_db_st *pstDb, dm_io bf_promote_job_st *pstJ)
{
  if ((pstJ->i64ConvID <= 0) && ('\0' != pstJ->acConvUID[0]))
  {
    pstJ->i64ConvID = bf_chat_conv_find_id_by_uid_db(pstDb, pstJ->acConvUID);
  }
  if ((pstJ->i64MsgID <= 0) && ('\0' != pstJ->acMsgUID[0]))
  {
    dm_stmt_st *pstS = NULL;
    if (DM_OK ==
        dm_db_prep(pstDb, "SELECT id, conv_id FROM chat_msg WHERE msg_uid=?1 LIMIT 1;", &pstS))
    {
      (void)dm_db_bind_text(pstS, 1, pstJ->acMsgUID, -1);
      if (DM_DB_ROW == dm_db_step(pstS))
      {
        pstJ->i64MsgID = dm_db_col_int64(pstS, 0);
        if (pstJ->i64ConvID <= 0)
        {
          pstJ->i64ConvID = dm_db_col_int64(pstS, 1);
        }
      }
      dm_db_finalize(pstS);
    }
  }
  return ((pstJ->i64ConvID > 0) && (pstJ->i64MsgID > 0)) ? DM_OK : DM_NOT_FOUND;
}

static int bf_promote__db_load_target_msg(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                          dm_in int64 i64MsgID, dm_out bf_fed_msg_row_st *pstRow,
                                          dm_out int64 *pi64SenderBotOut)
{
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  memset(pstRow, 0, sizeof(*pstRow));
  *pi64SenderBotOut = 0;
  iRc = dm_db_prep(pstDb,
                   "SELECT id, conv_seq, body_text, reply_to_msg_id, attachments_json, "
                   "msg_uid, queue_state, COALESCE(sender_bot_id, 0) "
                   "FROM chat_msg WHERE id=?1 AND conv_id=?2 LIMIT 1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, i64MsgID);
  (void)dm_db_bind_int64(pstS, 2, i64ConvID);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    bf_queue_state_en eCur = bf_chat__qstate_parse(dm_db_col_text(pstS, 6));
    if ((BF_QSTATE_DISPATCHED == eCur) || (BF_QSTATE_SENT == eCur))
    {
      iRc = BF_CHAT_E_ALREADY_DISPATCHED;
    }
    else if (BF_QSTATE_QUEUED != eCur)
    {
      iRc = DM_NOT_FOUND;
    }
    else
    {
      pstRow->i64ID = dm_db_col_int64(pstS, 0);
      pstRow->i64ConvSeq = dm_db_col_int64(pstS, 1);
      pstRow->pcBodyText = bf_chat__strdup(dm_db_col_text(pstS, 2));
      pstRow->i64ReplyToMsgID = dm_db_col_int64(pstS, 3);
      pstRow->pcAttachmentsJson = bf_chat__strdup(dm_db_col_text(pstS, 4));
      bf_chat__copy_str(pstRow->acMsgUID, sizeof(pstRow->acMsgUID), dm_db_col_text(pstS, 5));
      *pi64SenderBotOut = dm_db_col_int64(pstS, 7);
      if ((NULL == pstRow->pcBodyText) || (NULL == pstRow->pcAttachmentsJson))
      {
        iRc = DM_ALLOC;
      }
    }
  }
  else
  {
    iRc = DM_NOT_FOUND;
  }
  dm_db_finalize(pstS);
  return iRc;
}

static int bf_promote__db_fill_disp_single(dm_in dm_db_st *pstDb, dm_io bf_promote_job_st *pstJ,
                                           dm_in const bf_chat_bot_st *pstBot,
                                           dm_in const char *pcKind, dm_in int64 i64TurnID,
                                           dm_io bf_fed_msg_row_st *pstRow)
{
  if (pstRow->i64ReplyToMsgID > 0)
  {
    (void)bf_chat__db_load_reply_ref(
        pstDb, pstJ->i64ConvID, pstRow->i64ReplyToMsgID, &pstRow->i64RefSeq, pstRow->acRefSender,
        sizeof(pstRow->acRefSender), pstRow->acRefPreview, sizeof(pstRow->acRefPreview));
  }
  pstJ->stDisp.ai64FedMsgIDs[0] = pstRow->i64ID;
  pstJ->stDisp.i64TurnID = i64TurnID;
  pstJ->stDisp.i64ConvID = pstJ->i64ConvID;
  pstJ->stDisp.i64BotID = pstBot->i64ID;
  bf_chat__copy_str(pstJ->stDisp.acBotUID, sizeof(pstJ->stDisp.acBotUID), pstBot->acBotUID);
  (void)bf_chat_conv_get_uid_db(pstDb, pstJ->i64ConvID, pstJ->stDisp.acConvUID,
                                sizeof(pstJ->stDisp.acConvUID));
  bf_chat__copy_str(pstJ->stDisp.acExecDeviceID, sizeof(pstJ->stDisp.acExecDeviceID),
                    pstBot->acExecDeviceID);
  pstJ->stDisp.i64BindEpoch = pstBot->i64BindEpoch;
  pstJ->stDisp.u32FedCount = 1u;
  pstJ->stDisp.i64FirstMsgID = pstRow->i64ID;
  pstJ->stDisp.i64LastMsgID = pstRow->i64ID;
  bf_chat__db_fill_dispatch_channel(pstDb, pstJ->i64ConvID, pstBot->i64ID, pcKind, &pstJ->stDisp);
  return bf_chat__build_merged_prompt(pstRow, 1u, &pstJ->stDisp);
}

static int bf_promote__db_branch_dispatch(dm_in dm_db_st *pstDb, dm_io bf_promote_job_st *pstJ,
                                          dm_in const bf_chat_bot_st *pstBot,
                                          dm_in const char *pcKind, dm_in int64 i64Now,
                                          dm_io bf_fed_msg_row_st *pstRow)
{
  dm_stmt_st *pstS = NULL;
  int64 i64TurnID = 0;
  int iRc = bf_chat__db_insert_turn_row(pstDb, pstJ->i64ProjID, pstJ->i64ConvID, pstBot, "human",
                                        0u, 0u, i64Now, pstJ->stDisp.acTurnUID,
                                        sizeof(pstJ->stDisp.acTurnUID), &i64TurnID);

  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_msg SET queue_state='DISPATCHED', fed_turn_id=?1, "
                     "fed_turn_uid=?2, updated_ms=?3 "
                     "WHERE id=?4 AND conv_id=?5 AND queue_state='QUEUED';",
                     &pstS);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstS, 1, i64TurnID);
      (void)dm_db_bind_text(pstS, 2, pstJ->stDisp.acTurnUID, -1);
      (void)dm_db_bind_int64(pstS, 3, i64Now);
      (void)dm_db_bind_int64(pstS, 4, pstJ->i64MsgID);
      (void)dm_db_bind_int64(pstS, 5, pstJ->i64ConvID);
      iRc = dm_db_step(pstS);
      dm_db_finalize(pstS);
      if ((DM_OK == iRc) && (1 != dm_db_changes(pstDb)))
      {
        iRc = BF_CHAT_E_ALREADY_DISPATCHED;
      }
    }
  }
  if (DM_OK == iRc)
  {
    pstJ->bIsFirstSessionTurn =
        bf_chat__db_is_first_session_turn(pstDb, pstBot->i64ID, pstJ->i64ConvID, i64TurnID);
    iRc = bf_promote__db_fill_disp_single(pstDb, pstJ, pstBot, pcKind, i64TurnID, pstRow);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__db_set_turn_fed_ids(pstDb, i64TurnID, pstJ->stDisp.pcFedMsgIdsJson);
  }
  if (DM_OK == iRc)
  {
    pstJ->eBranch = BF_PROMOTE_BR_DISPATCH;
    bf_chat__copy_str(pstJ->stOut.acAction, sizeof(pstJ->stOut.acAction), "dispatched");
    pstJ->stOut.i64TurnID = i64TurnID;
    bf_chat__copy_str(pstJ->stOut.acTurnUID, sizeof(pstJ->stOut.acTurnUID), pstJ->stDisp.acTurnUID);
    pstJ->stOut.eQueueState = BF_QSTATE_DISPATCHED;
  }
  return iRc;
}

static int bf_promote__db_branch_steer(dm_in dm_db_st *pstDb, dm_io bf_promote_job_st *pstJ,
                                       dm_in const bf_chat_bot_st *pstBot, dm_in const char *pcKind,
                                       dm_in int64 i64Now, dm_io bf_fed_msg_row_st *pstRow)
{
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  if (DM_OK == dm_db_prep(pstDb, "SELECT turn_uid FROM chat_turn WHERE id=?1;", &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, pstJ->i64ActiveTurnID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      bf_chat__copy_str(pstJ->stDisp.acTurnUID, sizeof(pstJ->stDisp.acTurnUID),
                        dm_db_col_text(pstS, 0));
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_msg SET queue_state='DISPATCHED', fed_turn_id=?1, "
                   "fed_turn_uid=?2, card_json='{\"steered\":true}', updated_ms=?3 "
                   "WHERE id=?4 AND conv_id=?5 AND queue_state='QUEUED';",
                   &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstS, 1, pstJ->i64ActiveTurnID);
    (void)dm_db_bind_text(pstS, 2, pstJ->stDisp.acTurnUID, -1);
    (void)dm_db_bind_int64(pstS, 3, i64Now);
    (void)dm_db_bind_int64(pstS, 4, pstJ->i64MsgID);
    (void)dm_db_bind_int64(pstS, 5, pstJ->i64ConvID);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
    if ((DM_OK == iRc) && (1 != dm_db_changes(pstDb)))
    {
      iRc = BF_CHAT_E_ALREADY_DISPATCHED;
    }
  }
  if (DM_OK == iRc)
  {
    iRc =
        bf_promote__db_fill_disp_single(pstDb, pstJ, pstBot, pcKind, pstJ->i64ActiveTurnID, pstRow);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__db_append_fed_msg_ids(pstDb, pstJ->i64ActiveTurnID, &pstJ->i64MsgID, 1u);
  }
  if (DM_OK == iRc)
  {
    pstJ->eBranch = BF_PROMOTE_BR_STEER;
    bf_chat__copy_str(pstJ->stOut.acAction, sizeof(pstJ->stOut.acAction), "steered");
    pstJ->stOut.i64TurnID = pstJ->i64ActiveTurnID;
    bf_chat__copy_str(pstJ->stOut.acTurnUID, sizeof(pstJ->stOut.acTurnUID), pstJ->stDisp.acTurnUID);
    pstJ->stOut.eQueueState = BF_QSTATE_DISPATCHED;
  }
  return iRc;
}

static int bf_promote__db_exec_branch(dm_in dm_db_st *pstDb, dm_io bf_promote_job_st *pstJ,
                                      dm_in const bf_chat_bot_st *pstBot, dm_in const char *pcKind,
                                      dm_in const bf_chat_mb_admit_out_st *pstAdmit,
                                      dm_in int64 i64Now, dm_io bf_fed_msg_row_st *pstRow)
{
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  if (BF_MB_ACT_LAUNCH == pstAdmit->eAction)
  {
    return bf_promote__db_branch_dispatch(pstDb, pstJ, pstBot, pcKind, i64Now, pstRow);
  }
  if ((BF_MB_ACT_BUSY_ACTIVE != pstAdmit->eAction) || (pstAdmit->i64ActiveTurnID <= 0))
  {
    return DM_BUSY;
  }
  pstJ->i64ActiveTurnID = pstAdmit->i64ActiveTurnID;
  pstJ->bSameConvActive = (pstAdmit->i64ActiveConvID == pstJ->i64ConvID) ? DM_TRUE : DM_FALSE;

  if ((DM_TRUE == pstJ->bSameConvActive) &&
      (DM_TRUE == bf_chat__snap_bot_can_steer(&pstJ->stSnap, pstBot->i64ID, pstBot->acVendor)) &&
      (DM_TRUE == pstJ->stSnap.bHasSteerHook) &&
      (DM_TRUE ==
       bf_chat__db_turn_is_steerable(pstDb, pstJ->i64ActiveTurnID, pstBot->i64BindEpoch)))
  {
    return bf_promote__db_branch_steer(pstDb, pstJ, pstBot, pcKind, i64Now, pstRow);
  }

  /* Branch 3: 同窗非 Steer 或跨窗忙 -> CAS 验仍在 QUEUED，主线程再安全取消+精准单条派发 */
  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_msg SET updated_ms=?1 "
                   "WHERE id=?2 AND conv_id=?3 AND queue_state='QUEUED';",
                   &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstS, 1, i64Now);
    (void)dm_db_bind_int64(pstS, 2, pstJ->i64MsgID);
    (void)dm_db_bind_int64(pstS, 3, pstJ->i64ConvID);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
    if ((DM_OK == iRc) && (1 != dm_db_changes(pstDb)))
    {
      iRc = BF_CHAT_E_ALREADY_DISPATCHED;
    }
  }
  if (DM_OK == iRc)
  {
    pstJ->eBranch = BF_PROMOTE_BR_INTERRUPT;
    bf_chat__copy_str(pstJ->stOut.acAction, sizeof(pstJ->stOut.acAction), "interrupted");
    pstJ->stOut.i64TurnID = 0;
    pstJ->stOut.acTurnUID[0] = '\0';
    pstJ->stOut.eQueueState = BF_QSTATE_QUEUED;
  }
  return iRc;
}

static int bf_chat__promote_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_promote_job_st *pstJ = (bf_promote_job_st *)pvUser;
  bf_fed_msg_row_st stRow;
  bf_chat_bot_st stBot;
  bf_chat_mb_admit_out_st stAdmit;
  bool_t bDissolved = DM_FALSE;
  char acKind[BF_CHAT_SHORT_CAP] = "";
  int64 i64SenderBot = 0;
  int64 i64BotID = 0;
  int64 i64Now = bf_now_utc_ms();
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  memset(&stRow, 0, sizeof(stRow));
  memset(&stBot, 0, sizeof(stBot));
  memset(&stAdmit, 0, sizeof(stAdmit));

  iRc = bf_promote__db_resolve_ids(pstDb, pstJ);
  if (DM_OK == iRc)
  {
    iRc = bf_chat__db_is_conv_dissolved(pstDb, pstJ->i64ConvID, &bDissolved, &pstJ->i64ProjID,
                                        acKind, sizeof(acKind));
    if ((DM_OK == iRc) && (DM_TRUE == bDissolved))
    {
      iRc = BF_CHAT_E_DISSOLVED;
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_promote__db_load_target_msg(pstDb, pstJ->i64ConvID, pstJ->i64MsgID, &stRow,
                                         &i64SenderBot);
  }
  if (DM_OK == iRc)
  {
    pstJ->stOut.i64ConvID = pstJ->i64ConvID;
    pstJ->stOut.i64MsgID = pstJ->i64MsgID;
    bf_chat__copy_str(pstJ->stOut.acMsgUID, sizeof(pstJ->stOut.acMsgUID), stRow.acMsgUID);
    if (0 == strcmp(acKind, "dm_human"))
    {
      (void)bf_chat__db_find_dm_member(pstDb, pstJ->i64ConvID, &i64BotID);
    }
    else
    {
      (void)bf_chat__db_resolve_group_targets(pstDb, acKind, pstJ->i64ConvID, i64SenderBot,
                                              (NULL != stRow.pcBodyText) ? stRow.pcBodyText : "",
                                              &pstJ->stSnap, &i64BotID, NULL, 0u, NULL);
    }
    if (i64BotID <= 0)
    {
      iRc = DM_INVALID;
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__db_load_active_bot(pstDb, i64BotID, &stBot);
  }
  if ((DM_OK == iRc) &&
      ((DM_TRUE == stBot.bPaused) || bf_chat__snap_bot_paused(&pstJ->stSnap, stBot.i64ID)))
  {
    iRc = BF_CHAT_E_PAUSED;
  }
  if ((DM_OK == iRc) && (!bf_chat__snap_dev_online(&pstJ->stSnap, stBot.acExecDeviceID)))
  {
    iRc = BF_CHAT_E_EXEC_OFFLINE;
  }
  if ((DM_OK == iRc) && (bf_chat__snap_mailbox_preempt_conv(&pstJ->stSnap, stBot.i64ID) > 0))
  {
    iRc = DM_BUSY;
  }
  if (DM_OK == iRc)
  {
    pstJ->i64BotID = stBot.i64ID;
    (void)bf_chat_mailbox_admit_db(pstDb, &pstJ->stSnap, stBot.i64ID, pstJ->i64ConvID,
                                   BF_MB_INTENT_HUMAN_SEND, NULL, i64Now, &stAdmit);
    iRc = bf_promote__db_exec_branch(pstDb, pstJ, &stBot, acKind, &stAdmit, i64Now, &stRow);
  }
  if (NULL != stRow.pcBodyText)
  {
    dm_free_tag(stRow.pcBodyText);
  }
  if (NULL != stRow.pcAttachmentsJson)
  {
    dm_free_tag(stRow.pcAttachmentsJson);
  }
  if (DM_OK == iRc)
  {
    return dm_db_commit(pstDb);
  }
  dm_db_rollback(pstDb);
  return iRc;
}

static void bf_promote__done_branch_steer_fail(dm_io bf_promote_job_st *pstJ)
{
  bf_promote_requeue_job_st *pstRq =
      (bf_promote_requeue_job_st *)dm_calloc_tag(1u, sizeof(*pstRq), DM_MEM_TAG_SCENARIO);

  if (NULL == pstRq)
  {
    bf_promote__guard_release(pstJ->u32GuardIdx);
    if (NULL != pstJ->pfDone)
    {
      pstJ->pfDone(DM_ALLOC, &pstJ->stOut, pstJ->pvUser);
    }
    return;
  }
  pstRq->u32GuardIdx = pstJ->u32GuardIdx;
  pstRq->i64ConvID = pstJ->i64ConvID;
  pstRq->i64MsgID = pstJ->i64MsgID;
  bf_chat__copy_str(pstRq->acMsgUID, sizeof(pstRq->acMsgUID), pstJ->stOut.acMsgUID);
  pstRq->i64BotID = pstJ->i64BotID;
  pstRq->i64ActiveTurnID = pstJ->i64ActiveTurnID;
  pstRq->stOut = pstJ->stOut;
  pstRq->pfDone = pstJ->pfDone;
  pstRq->pvUser = pstJ->pvUser;
  if (DM_OK !=
      dm_db_submit(bf_chat__promote_requeue_steer_db, bf_chat__promote_requeue_steer_done, pstRq))
  {
    dm_free_tag(pstRq);
    bf_promote__guard_release(pstJ->u32GuardIdx);
    if (NULL != pstJ->pfDone)
    {
      pstJ->pfDone(DM_BUSY, &pstJ->stOut, pstJ->pvUser);
    }
  }
}

static void bf_chat__promote_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_promote_job_st *pstJ = (bf_promote_job_st *)pvUser;
  bool_t bChained = DM_FALSE;

  if (NULL == pstJ)
  {
    return;
  }
  if (DM_OK == iRc)
  {
    if (BF_PROMOTE_BR_DISPATCH == pstJ->eBranch)
    {
      bf_promote__guard_release(pstJ->u32GuardIdx);
      bf_chat__notify_sync_change("msg", pstJ->stOut.acMsgUID, NULL);
      if (DM_TRUE == pstJ->bIsFirstSessionTurn)
      {
        bf_chat__prepend_bot_assets_preamble(pstJ->i64ProjID, pstJ->stDisp.i64BotID,
                                             &pstJ->stDisp.pcMergedPrompt);
      }
      bf_chat__clear_bot_task_submitted(pstJ->stDisp.i64BotID);
      bf_chat__clear_bot_conv_sent(pstJ->stDisp.i64BotID);
      bf_chat__emit_msg_dispatched_push(&pstJ->stDisp);
      bf_chat__cache_set_active_turn(pstJ->stDisp.i64BotID, pstJ->stDisp.i64TurnID,
                                     pstJ->stDisp.i64ConvID);
      bf_chat_mailbox_mark_active(pstJ->stDisp.i64BotID, pstJ->stDisp.acBotUID,
                                  pstJ->stDisp.i64TurnID, pstJ->stDisp.acTurnUID,
                                  pstJ->stDisp.i64ConvID, pstJ->stDisp.acExecDeviceID);
      if (NULL != g_stBfChatMgr.stHooks.pfOnDispatch)
      {
        g_stBfChatMgr.stHooks.pfOnDispatch(&pstJ->stDisp, g_stBfChatMgr.stHooks.pvUser);
      }
    }
    else if (BF_PROMOTE_BR_STEER == pstJ->eBranch)
    {
      int iSteerRc =
          (NULL != g_stBfChatMgr.stHooks.pfOnSteer)
              ? g_stBfChatMgr.stHooks.pfOnSteer(&pstJ->stDisp, g_stBfChatMgr.stHooks.pvUser)
              : DM_UNSUPPORTED;
      if (DM_OK == iSteerRc)
      {
        bf_promote__guard_release(pstJ->u32GuardIdx);
        bf_chat__notify_sync_change("msg", pstJ->stOut.acMsgUID, NULL);
        bf_chat__emit_msg_dispatched_push(&pstJ->stDisp);
      }
      else
      {
        bf_promote__done_branch_steer_fail(pstJ);
        bChained = DM_TRUE;
      }
    }
    else if (BF_PROMOTE_BR_INTERRUPT == pstJ->eBranch)
    {
      if ((bf_chat_mailbox_preempt_conv(pstJ->i64BotID) > 0) ||
          (NULL == g_stBfChatMgr.stHooks.pfOnInterruptAndSend))
      {
        bf_promote__guard_release(pstJ->u32GuardIdx);
        iRc = DM_BUSY;
      }
      else
      {
        int iIntRc = DM_OK;
        bf_promote__arm_exact_single(pstJ->i64BotID, pstJ->i64ConvID, pstJ->i64MsgID);
        bf_chat_mailbox_mark_cancelling_preempt(pstJ->i64BotID, pstJ->i64ActiveTurnID,
                                                pstJ->i64ConvID);
        iIntRc = g_stBfChatMgr.stHooks.pfOnInterruptAndSend(
            pstJ->i64ActiveTurnID, pstJ->i64BotID, pstJ->i64ConvID, pstJ->i64MsgID,
            (DM_FALSE == pstJ->bSameConvActive) ? DM_TRUE : DM_FALSE, g_stBfChatMgr.stHooks.pvUser);
        bf_promote__clear_exact_single(pstJ->i64BotID, pstJ->i64ConvID, pstJ->i64MsgID);
        bf_promote__guard_release(pstJ->u32GuardIdx);
        if (DM_OK != iIntRc)
        {
          bf_chat_mailbox_clear_preempt(pstJ->i64BotID, pstJ->i64ConvID);
          iRc = iIntRc;
        }
      }
    }
  }
  else
  {
    bf_promote__guard_release(pstJ->u32GuardIdx);
  }

  if ((DM_FALSE == bChained) && (NULL != pstJ->pfDone))
  {
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  }
  bf_chat_dispatch_out_free(&pstJ->stDisp);
  dm_free_tag(pstJ);
}

int bf_chat_msg_promote(dm_in int64 i64ConvID, dm_in int64 i64MsgID, dm_in const char *pcConvUidOpt,
                        dm_in const char *pcMsgUidOpt, dm_in bf_chat_promote_cb pfDone,
                        dm_io void *pvUser)
{
  bf_promote_job_st *pstJ = NULL;
  int64 i64EffConvID = i64ConvID;
  uint32 u32GuardIdx = BF_CHAT_BOT_CACHE_MAX;
  int iRc = DM_OK;

  if (((i64ConvID <= 0) && ((NULL == pcConvUidOpt) || ('\0' == pcConvUidOpt[0]))) ||
      ((i64MsgID <= 0) && ((NULL == pcMsgUidOpt) || ('\0' == pcMsgUidOpt[0]))))
  {
    return DM_INVALID;
  }
  if ((i64EffConvID <= 0) && (NULL != pcConvUidOpt) && ('\0' != pcConvUidOpt[0]))
  {
    i64EffConvID = bf_chat_conv_find_id_by_uid_cached(pcConvUidOpt);
  }
  iRc = bf_promote__guard_acquire(i64EffConvID, i64MsgID, pcConvUidOpt, pcMsgUidOpt, &u32GuardIdx);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  pstJ = (bf_promote_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    bf_promote__guard_release(u32GuardIdx);
    return DM_ALLOC;
  }
  pstJ->u32GuardIdx = u32GuardIdx;
  pstJ->i64ConvID = i64EffConvID;
  pstJ->i64MsgID = i64MsgID;
  bf_chat__copy_str(pstJ->acConvUID, sizeof(pstJ->acConvUID), pcConvUidOpt);
  bf_chat__copy_str(pstJ->acMsgUID, sizeof(pstJ->acMsgUID), pcMsgUidOpt);
  bf_chat__snap_capture(&pstJ->stSnap, 0);
  bf_chat__snap_capture_steer(&pstJ->stSnap, i64EffConvID);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(bf_chat__promote_db_job, bf_chat__promote_done, pstJ);
  if (DM_OK != iRc)
  {
    bf_promote__guard_release(u32GuardIdx);
    dm_free_tag(pstJ);
  }
  return iRc;
}
