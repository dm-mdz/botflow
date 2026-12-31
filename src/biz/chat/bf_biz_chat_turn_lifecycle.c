/* @file bf_biz_chat_turn_lifecycle.c — B2 轮次收口、僵死恢复与取消生命周期实现 */
#define DM_LOG_MOD "biz.chat.turn"
#include "bf_biz_chat_priv.h"
#include "bf_biz_chat_stream_msg.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "svc/push/bf_svc_push.h"
#include <dm/json.h>
#include "common/bf_dfx_log.h"
#include <stdio.h>
#include <string.h>

typedef struct turn_finish_job
{
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  char acLocalDeviceID[BF_CHAT_DEV_CAP];
  char *pcReplyText;
  char *pcThinkingText;
  int64 i64ThinkingMs;
  char *pcBlocksJson;
  char *pcUsageJson;
  char acStatus[16];
  int64 i64ReplyMsgID;
  int64 i64ReplySeq;
  int64 i64ReplyToMsgID;
  int64 i64ReplyCreatedMs;
  int64 i64FinishedAtMs;
  int64 i64StartedMs;
  uint32 u32CurChainDepth;
  uint32 u32CurChainCount;
  bf_chat_rt_snap_st stSnap;
  bf_chat_wake_target_st astWakes[BF_CHAT_TURN_WAKE_MAX];
  uint32 u32WakeCnt;
  int64 i64SysNoticeMsgID;
  int64 i64PostQueuedConvID;
  int64 i64PostUnreadConvID;
  bool_t bHasErrRetry;
  bf_chat_wake_err_retry_req_st stErrRetry;
  int64 i64DeletedStreamMsgID;
  char acCardJson[512];
  char acReplyUid[BF_CHAT_UID_CAP];
  char acTurnUid[128];
  bool_t bPreserveActive;
  bool_t bAlreadyTerminal;
  bf_chat_id_cb pfDone;
  void *pvUser;
} turn_finish_job_st;

static void bf_chat__parse_fed_range(dm_in const char *pcFedJson, dm_out int64 *pi64First,
                                     dm_out int64 *pi64Last, dm_out uint32 *pu32Cnt)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iErr = DM_OK;
  uint32 u32I = 0u;

  *pi64First = 0;
  *pi64Last = 0;
  *pu32Cnt = 0u;
  if ((NULL == pcFedJson) || ('\0' == pcFedJson[0]))
  {
    return;
  }
  pstDoc = dm_json_read(pcFedJson, strlen(pcFedJson), 0u, &iErr);
  if (NULL == pstDoc)
  {
    return;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  for (u32I = 0u; u32I < BF_CHAT_BATCH_MSG_MAX; u32I++)
  {
    char acPtr[24];
    int64 i64Val = 0;
    (void)snprintf(acPtr, sizeof(acPtr), "/%u", u32I);
    i64Val = dm_json_int(pstRoot, acPtr, -1);
    if (i64Val <= 0)
    {
      break;
    }
    if (0u == u32I)
    {
      *pi64First = i64Val;
    }
    *pi64Last = i64Val;
    (*pu32Cnt)++;
  }
  dm_json_doc_free(pstDoc);
}

static int bf_chat__turn_finish_insert_reply_db(dm_in dm_db_st *pstDb,
                                                dm_io turn_finish_job_st *pstJ,
                                                dm_in int64 i64FirstID, dm_in int64 i64LastID,
                                                dm_in uint32 u32FedCnt, dm_in int64 i64Now)
{
  int64 ai64Slice[BF_CHAT_BATCH_MSG_MAX];
  uint32 u32SliceCnt = 0u;
  char acCard[512];
  bf_chat_msg_promote_in_st stP;

  (void)i64FirstID;
  (void)i64LastID;
  (void)u32FedCnt;
  (void)bf_chat__db_slice_turn_fed_msgs(pstDb, pstJ->i64TurnID, pstJ->i64ConvID, ai64Slice,
                                        BF_CHAT_BATCH_MSG_MAX, &u32SliceCnt);
  pstJ->i64ReplyToMsgID = (u32SliceCnt > 0u) ? ai64Slice[0] : 0;
  bf_chat__format_fed_card_json(DM_FALSE, ai64Slice, u32SliceCnt, acCard, sizeof(acCard));
  bf_chat__inject_card_abort_reason(pstJ->acStatus, pstJ->pcUsageJson, pstJ->pcReplyText, acCard,
                                    sizeof(acCard));
  bf_chat__copy_str(pstJ->acCardJson, sizeof(pstJ->acCardJson), acCard);
  pstJ->i64ReplyCreatedMs = i64Now;
  pstJ->i64FinishedAtMs = i64Now;
  if ((pstJ->i64ThinkingMs <= 0) && (NULL != pstJ->pcThinkingText) &&
      ('\0' != pstJ->pcThinkingText[0]) && (pstJ->i64StartedMs > 0) &&
      (i64Now > pstJ->i64StartedMs))
    pstJ->i64ThinkingMs = i64Now - pstJ->i64StartedMs;

  memset(&stP, 0, sizeof(stP));
  stP.i64TurnID = pstJ->i64TurnID;
  stP.i64ConvID = pstJ->i64ConvID;
  stP.i64BotID = pstJ->i64BotID;
  stP.i64ReplyToMsgID = pstJ->i64ReplyToMsgID;
  stP.i64ThinkingMs = pstJ->i64ThinkingMs;
  stP.i64NowMs = i64Now;
  stP.pcMsgKind = "text";
  stP.pcReplyText = pstJ->pcReplyText;
  stP.pcThinkingText = pstJ->pcThinkingText;
  stP.pcBlocksJson = pstJ->pcBlocksJson;
  stP.pcCardJson = acCard;
  stP.pcStatus = pstJ->acStatus;
  stP.pcLocalDeviceID = pstJ->acLocalDeviceID;
  return bf_chat__db_promote_or_insert_msg(pstDb, &stP, &pstJ->i64ReplyMsgID, &pstJ->i64ReplySeq,
                                           pstJ->acReplyUid, sizeof(pstJ->acReplyUid),
                                           &pstJ->i64DeletedStreamMsgID);
}

static int bf_chat__turn_finish_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  turn_finish_job_st *pstJ = (turn_finish_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  char acFedJson[1024] = "[]";
  int64 i64FirstID = 0;
  int64 i64LastID = 0;
  uint32 u32FedCnt = 0u;
  int64 i64PriorFinMs = 0;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  iRc = dm_db_prep(
      pstDb,
      "SELECT fed_msg_ids_json, started_ms, chain_depth, chain_count, finished_ms, turn_uid "
      "FROM chat_turn WHERE id=?1;",
      &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64TurnID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      bf_chat__copy_str(acFedJson, sizeof(acFedJson), dm_db_col_text(pstStmt, 0));
      pstJ->i64StartedMs = dm_db_col_int64(pstStmt, 1);
      pstJ->u32CurChainDepth = (uint32)dm_db_col_int(pstStmt, 2);
      pstJ->u32CurChainCount = (uint32)dm_db_col_int(pstStmt, 3);
      i64PriorFinMs = dm_db_col_int64(pstStmt, 4);
      bf_chat__copy_str(pstJ->acTurnUid, sizeof(pstJ->acTurnUid), dm_db_col_text(pstStmt, 5));
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  bf_chat__parse_fed_range(acFedJson, &i64FirstID, &i64LastID, &u32FedCnt);

  /* BF-845 Matrix:152: 持久化 SQLite 终态守卫（先原子条件更新，已终态直接短路防重复收口/续派） */
  pstJ->i64FinishedAtMs = i64Now;
  if (DM_OK == iRc)
  {
    char acErrMsg[512];
    size_t uErrLen = 0u;
    memset(acErrMsg, 0, sizeof(acErrMsg));
    if ((0 == strcmp(pstJ->acStatus, "error")) && (NULL != pstJ->pcReplyText) &&
        ('\0' != pstJ->pcReplyText[0]))
    {
      uErrLen = bf_chat__utf8_safe_len(pstJ->pcReplyText, strlen(pstJ->pcReplyText),
                                       sizeof(acErrMsg) - 1u);
      memcpy(acErrMsg, pstJ->pcReplyText, uErrLen);
      acErrMsg[uErrLen] = '\0';
    }
    iRc = dm_db_prep(
        pstDb,
        "UPDATE chat_turn SET status=?1, usage_json=?2, finished_ms=?3, "
        "error_msg=CASE WHEN ?1='error' THEN ?4 ELSE error_msg END "
        "WHERE id=?5 AND status NOT IN ('done','error','aborted','cancelled','interrupted');",
        &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acStatus, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->pcUsageJson, -1);
      (void)dm_db_bind_int64(pstStmt, 3, i64Now);
      (void)dm_db_bind_text(pstStmt, 4, acErrMsg, -1);
      (void)dm_db_bind_int64(pstStmt, 5, pstJ->i64TurnID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
    if ((DM_OK == iRc) && (0 == dm_db_changes(pstDb)))
    {
      pstJ->bAlreadyTerminal = DM_TRUE;
      iRc = dm_db_commit(pstDb);
      return iRc;
    }
  }

  if ((DM_OK == iRc) &&
      (DM_TRUE ==
       bf_chat__stream_has_payload(pstJ->pcReplyText, pstJ->pcThinkingText, pstJ->pcBlocksJson)))
  {
    iRc =
        bf_chat__turn_finish_insert_reply_db(pstDb, pstJ, i64FirstID, i64LastID, u32FedCnt, i64Now);
  }
  else if (DM_OK == iRc)
  {
    bf_chat__db_delete_turn_streaming_msg(pstDb, pstJ->i64TurnID, &pstJ->i64DeletedStreamMsgID);
  }

  if ((DM_OK == iRc) && (pstJ->i64ReplyMsgID > 0))
  {
    iRc = dm_db_prep(pstDb, "UPDATE chat_turn SET reply_msg_id=?1 WHERE id=?2;", &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ReplyMsgID);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64TurnID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }

  if ((DM_OK == iRc) && (0 == strcmp(pstJ->acStatus, "done")) && (pstJ->i64ReplyMsgID > 0))
  {
    iRc = bf_chat__db_plan_turn_finish_wake(
        pstDb, pstJ->i64TurnID, pstJ->i64ConvID, pstJ->i64BotID, pstJ->i64ReplyMsgID,
        pstJ->i64ReplySeq, pstJ->u32CurChainDepth, pstJ->u32CurChainCount, pstJ->pcReplyText,
        pstJ->acLocalDeviceID, i64Now, &pstJ->stSnap, pstJ->astWakes, BF_CHAT_TURN_WAKE_MAX,
        &pstJ->u32WakeCnt, &pstJ->i64SysNoticeMsgID);
  }
  else if ((DM_OK == iRc) && (DM_FALSE == pstJ->bPreserveActive) &&
           (0 == strcmp(pstJ->acStatus, "error")) && (pstJ->i64BotID > 0))
  {
    int64 i64HConv = 0;
    if ((DM_TRUE ==
         bf_chat__db_find_dm_human_queued_conv(pstDb, pstJ->i64BotID, &i64HConv, NULL)) &&
        (i64HConv != pstJ->i64ConvID))
    {
      pstJ->i64PostQueuedConvID = i64HConv;
    }
    else if (DM_TRUE == bf_chat__is_transient_turn_error(pstJ->pcReplyText))
    {
      pstJ->bHasErrRetry = bf_chat__wake_err_find_pending_db(pstDb, pstJ->i64BotID, pstJ->i64ConvID,
                                                             i64Now, &pstJ->stErrRetry);
    }
  }
  else if ((DM_OK == iRc) && (DM_FALSE == pstJ->bPreserveActive) &&
           (0 != strcmp(pstJ->acStatus, "done")) && (0 != strcmp(pstJ->acStatus, "error")) &&
           (pstJ->i64BotID > 0))
  {
    (void)bf_chat__db_find_bot_queued_conv_for_bot(pstDb, pstJ->i64BotID, &pstJ->stSnap,
                                                   pstJ->i64ConvID, DM_FALSE,
                                                   &pstJ->i64PostQueuedConvID, NULL);
    pstJ->i64PostUnreadConvID = bf_chat__db_find_post_cancel_unread_conv(
        pstDb, pstJ->i64BotID, i64PriorFinMs, pstJ->i64StartedMs);
  }

  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

static void bf_chat__turn_finish_emit_msg_push(dm_in const turn_finish_job_st *pstJ,
                                               dm_in int64 i64Elapsed)
{
  bf_chat_finish_push_meta_st stMeta;

  memset(&stMeta, 0, sizeof(stMeta));
  stMeta.i64ReplyMsgID = pstJ->i64ReplyMsgID;
  stMeta.i64ConvID = pstJ->i64ConvID;
  stMeta.i64ReplySeq = pstJ->i64ReplySeq;
  stMeta.i64BotID = pstJ->i64BotID;
  stMeta.i64ReplyToMsgID = pstJ->i64ReplyToMsgID;
  stMeta.i64ReplacedMsgID = pstJ->i64DeletedStreamMsgID;
  stMeta.i64TurnID = pstJ->i64TurnID;
  stMeta.pcTurnUid = pstJ->acTurnUid;
  stMeta.i64CreatedMs = pstJ->i64ReplyCreatedMs;
  stMeta.i64FinishedAtMs = pstJ->i64FinishedAtMs;
  stMeta.i64ThinkingMs = pstJ->i64ThinkingMs;
  stMeta.i64ElapsedMs = i64Elapsed;
  stMeta.pcReplyUid = pstJ->acReplyUid;
  stMeta.pcStatus = pstJ->acStatus;
  stMeta.pcReplyText = pstJ->pcReplyText;
  stMeta.pcThinkingText = pstJ->pcThinkingText;
  stMeta.pcBlocksJson = pstJ->pcBlocksJson;
  stMeta.pcCardJson = pstJ->acCardJson;
  bf_chat__timeline_emit_finish_msg_push(&stMeta);
}

static void bf_chat__turn_finish_emit_metric(dm_in const turn_finish_job_st *pstJ,
                                             dm_in int64 i64UsedTok, dm_in uint64 u64CtxWin,
                                             dm_in bool_t bCtxKnown, dm_in const char *pcCtxSrc,
                                             dm_in int64 i64InTok, dm_in int64 i64OutTok,
                                             dm_in int64 i64CachedInTok, dm_in double dOutTps,
                                             dm_in double dCacheHit, dm_in int64 i64Ttft,
                                             dm_in int64 i64OutElapsed)
{
  bf_chat_usage_ev_st stFinEv;

  if ((i64UsedTok <= 0) && (0u == u64CtxWin))
  {
    return;
  }
  memset(&stFinEv, 0, sizeof(stFinEv));
  stFinEv.i64ConvID = pstJ->i64ConvID;
  stFinEv.i64TurnID = pstJ->i64TurnID;
  stFinEv.i64BotID = pstJ->i64BotID;
  stFinEv.u64UsedTokens = (i64UsedTok > 0) ? (uint64)i64UsedTok : 0u;
  stFinEv.u64ContextWindow = u64CtxWin;
  stFinEv.bContextKnown = bCtxKnown;
  stFinEv.pcContextSource = pcCtxSrc;
  stFinEv.u64InTokens = (uint64)i64InTok;
  stFinEv.u64OutTokens = (uint64)i64OutTok;
  stFinEv.u64CachedInputTokens = (uint64)i64CachedInTok;
  stFinEv.dOutputTps = dOutTps;
  stFinEv.dCacheHitRate = dCacheHit;
  stFinEv.i64TtftMs = i64Ttft;
  stFinEv.i64ElapsedMs = i64OutElapsed;
  (void)bf_chat_on_usage(&stFinEv, NULL);
}

typedef struct turn_finish_idle_cont
{
  int64 i64ConvID;
  int64 i64BotID;
  char acStatus[16];
  int64 i64PostQueuedConvID;
  int64 i64PostUnreadConvID;
  bool_t bHasErrRetry;
  bf_chat_wake_err_retry_req_st stErrRetry;
  bf_chat_wake_target_st astWakes[BF_CHAT_TURN_WAKE_MAX];
  uint32 u32WakeCnt;
} turn_finish_idle_cont_st;

static void bf_chat__turn_finish_post_idle_dispatch(dm_in const turn_finish_idle_cont_st *pstC,
                                                    dm_in bool_t bSwitchedAndWoke)
{
  uint32 u32W = 0u;
  bool_t bIsError = (0 == strcmp(pstC->acStatus, "error")) ? DM_TRUE : DM_FALSE;

  if ((DM_FALSE == bSwitchedAndWoke) && (pstC->i64BotID > 0) &&
      (0 == bf_chat_mailbox_preempt_conv(pstC->i64BotID)))
  {
    if (DM_TRUE == bIsError)
    {
      if (pstC->i64PostQueuedConvID > 0)
      {
        (void)bf_chat_dispatch_queued(pstC->i64PostQueuedConvID, pstC->i64BotID,
                                      "error_dm_human_drain", NULL, NULL);
      }
      else if (DM_TRUE == pstC->bHasErrRetry)
      {
        bf_chat__wake_err_retry_arm(&pstC->stErrRetry);
      }
    }
    else if (0 == strcmp(pstC->acStatus, "done"))
    {
      bf_chat__wake_err_retry_reset_bot(pstC->i64BotID);
      (void)bf_chat_dispatch_queued(pstC->i64ConvID, pstC->i64BotID, "turn_finish", NULL, NULL);
    }
    else if (pstC->i64PostQueuedConvID > 0)
    {
      (void)bf_chat_dispatch_queued(pstC->i64PostQueuedConvID, pstC->i64BotID,
                                    "turn_non_done_drain", NULL, NULL);
    }
    else if (pstC->i64PostUnreadConvID > 0)
    {
      (void)bf_chat_wake_dispatch_queued(pstC->i64PostUnreadConvID, pstC->i64BotID, NULL, NULL);
    }
  }
  for (u32W = 0u; u32W < pstC->u32WakeCnt; u32W++)
  {
    (void)bf_chat_wake_dispatch_queued(pstC->astWakes[u32W].i64ConvID,
                                       pstC->astWakes[u32W].i64BotID, NULL, NULL);
  }
}

static void bf_chat__turn_finish_after_idle_cb(dm_in int iRc, dm_in bool_t bSwitchedAndWoke,
                                               dm_io void *pvUser)
{
  turn_finish_idle_cont_st *pstC = (turn_finish_idle_cont_st *)pvUser;

  (void)iRc;
  if (NULL == pstC)
  {
    return;
  }
  if (DM_TRUE == g_stBfChatMgr.bInited)
  {
    bf_chat__turn_finish_post_idle_dispatch(pstC, bSwitchedAndWoke);
  }
  dm_free_tag(pstC);
}

static void bf_chat__turn_finish_post_idle(dm_in const turn_finish_job_st *pstJ, dm_in int64 i64Now)
{
  bf_push_presence_set_st stIdle;
  turn_finish_idle_cont_st *pstCont = NULL;

  memset(&stIdle, 0, sizeof(stIdle));
  stIdle.i64BotID = pstJ->i64BotID;
  stIdle.eState = BF_BOT_ST_IDLE;
  if (0 == strcmp(pstJ->acStatus, "done"))
    stIdle.i64LastCompletedAtMs = (pstJ->i64FinishedAtMs > 0) ? pstJ->i64FinishedAtMs : i64Now;
  if (0 != strcmp(pstJ->acStatus, "error"))
  {
    bf_push_presence_st stCurPres;
    memset(&stCurPres, 0, sizeof(stCurPres));
    if (!((DM_OK == push_presence_get(pstJ->i64BotID, &stCurPres)) &&
          (BF_BOT_ST_WAITING_USER == stCurPres.eState) &&
          (stCurPres.i64ActiveTurnID != pstJ->i64TurnID)))
      (void)push_presence_set(&stIdle);
  }
  else
  {
    bf_push_presence_st stCurPres;
    const char *pcErrSummary = NULL;
    memset(&stCurPres, 0, sizeof(stCurPres));
    bf_chat__timeline_extract_err(pstJ->acStatus, pstJ->pcReplyText, NULL, &pcErrSummary);
    if ((DM_OK != push_presence_get(pstJ->i64BotID, &stCurPres)) ||
        (BF_BOT_ST_IDLE != stCurPres.eState))
    {
      stIdle.eState = BF_BOT_ST_ERROR;
      stIdle.i64ActiveTurnID = pstJ->i64TurnID;
      stIdle.i64ActiveConvID = pstJ->i64ConvID;
      stIdle.pcErrorSummary =
          ((NULL != pcErrSummary) && ('\0' != pcErrSummary[0])) ? pcErrSummary : NULL;
      (void)push_presence_set(&stIdle);
    }
  }
  pstCont = (turn_finish_idle_cont_st *)dm_calloc_tag(1u, sizeof(*pstCont), DM_MEM_TAG_SCENARIO);
  if (NULL == pstCont)
  {
    turn_finish_idle_cont_st stFall;
    memset(&stFall, 0, sizeof(stFall));
    stFall.i64ConvID = pstJ->i64ConvID;
    stFall.i64BotID = pstJ->i64BotID;
    bf_chat__copy_str(stFall.acStatus, sizeof(stFall.acStatus), pstJ->acStatus);
    stFall.i64PostQueuedConvID = pstJ->i64PostQueuedConvID;
    stFall.i64PostUnreadConvID = pstJ->i64PostUnreadConvID;
    stFall.bHasErrRetry = pstJ->bHasErrRetry;
    stFall.stErrRetry = pstJ->stErrRetry;
    stFall.u32WakeCnt = pstJ->u32WakeCnt;
    if (pstJ->u32WakeCnt > 0u)
      memcpy(stFall.astWakes, pstJ->astWakes, sizeof(stFall.astWakes[0]) * pstJ->u32WakeCnt);
    bf_chat__turn_finish_post_idle_dispatch(&stFall, DM_FALSE);
    return;
  }
  pstCont->i64ConvID = pstJ->i64ConvID;
  pstCont->i64BotID = pstJ->i64BotID;
  bf_chat__copy_str(pstCont->acStatus, sizeof(pstCont->acStatus), pstJ->acStatus);
  pstCont->i64PostQueuedConvID = pstJ->i64PostQueuedConvID;
  pstCont->i64PostUnreadConvID = pstJ->i64PostUnreadConvID;
  pstCont->bHasErrRetry = pstJ->bHasErrRetry;
  pstCont->stErrRetry = pstJ->stErrRetry;
  pstCont->u32WakeCnt = pstJ->u32WakeCnt;
  if (pstJ->u32WakeCnt > 0u)
  {
    memcpy(pstCont->astWakes, pstJ->astWakes, sizeof(pstCont->astWakes[0]) * pstJ->u32WakeCnt);
  }
  if (pstJ->i64BotID > 0)
  {
    bool_t bAllowAutoDispatch = (0 != strcmp(pstJ->acStatus, "error")) ? DM_TRUE : DM_FALSE;
    if (DM_OK != bf_cluster_on_bot_turn_idle_async(pstJ->i64BotID, bAllowAutoDispatch,
                                                   bf_chat__turn_finish_after_idle_cb, pstCont))
    {
      bf_chat__turn_finish_post_idle_dispatch(pstCont, DM_FALSE);
      dm_free_tag(pstCont);
    }
    return;
  }
  bf_chat__turn_finish_post_idle_dispatch(pstCont, DM_FALSE);
  dm_free_tag(pstCont);
}

static void bf_chat__turn_finish_done(dm_in int iRc, dm_io void *pvUser)
{
  turn_finish_job_st *pstJ = (turn_finish_job_st *)pvUser;
  if ((DM_OK == iRc) && (DM_TRUE == pstJ->bAlreadyTerminal))
  {
    BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "TURN_FINISH_ALREADY_TERMINAL",
                                  .i64ConvID = pstJ->i64ConvID,
                                  .i64BotID = pstJ->i64BotID,
                                  .i64TurnID = pstJ->i64TurnID}),
                "ignored_status=%s", pstJ->acStatus);
  }
  else if (DM_OK == iRc)
  {
    int64 i64Now = bf_now_utc_ms();
    int64 i64Elapsed = ((pstJ->i64StartedMs > 0) && (i64Now >= pstJ->i64StartedMs))
                           ? (i64Now - pstJ->i64StartedMs)
                           : 0;

    if (DM_FALSE == pstJ->bPreserveActive)
    {
      bf_chat__cache_set_active_turn(pstJ->i64BotID, 0, 0);
    }

    if (pstJ->i64DeletedStreamMsgID > 0)
    {
      char acDel[192];
      (void)snprintf(acDel, sizeof(acDel),
                     "{\"event\":\"msg_deleted\",\"kind\":\"msg_deleted\",\"id\":%lld,"
                     "\"msg_id\":%lld,\"conv_id\":%lld,\"turn_id\":%lld}",
                     (long long)pstJ->i64DeletedStreamMsgID, (long long)pstJ->i64DeletedStreamMsgID,
                     (long long)pstJ->i64ConvID, (long long)pstJ->i64TurnID);
      bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "msg.deleted", acDel);
    }
    if (pstJ->i64ReplyMsgID > 0)
    {
      bf_chat__turn_finish_emit_msg_push(pstJ, i64Elapsed);
    }

    {
      bf_chat_finish_usage_parsed_st stU;

      bf_chat__timeline_parse_finish_usage(pstJ->pcUsageJson, i64Elapsed, &stU);
      bf_chat__turn_finish_emit_metric(pstJ, stU.i64UsedTok, stU.u64CtxWin, stU.bCtxKnown,
                                       stU.acCtxSrc, stU.i64InTok, stU.i64OutTok,
                                       stU.i64CachedInTok, stU.dOutTps, stU.dCacheHit, stU.i64Ttft,
                                       stU.i64OutElapsed);
      bf_chat__timeline_emit_turn_finish_stream(
          pstJ->i64ConvID, pstJ->i64BotID, pstJ->i64TurnID, pstJ->acTurnUid, pstJ->i64ReplyMsgID,
          pstJ->i64ReplySeq, pstJ->i64DeletedStreamMsgID,
          (pstJ->i64FinishedAtMs > 0) ? pstJ->i64FinishedAtMs : i64Now, pstJ->i64ThinkingMs,
          pstJ->acStatus, pstJ->pcReplyText, &stU);
      if (0 == strcmp(pstJ->acStatus, "done"))
      {
        bf_chat__handoff_on_turn_finished(pstJ->i64BotID, pstJ->i64ConvID,
                                          (stU.i64UsedTok > 0) ? (uint64)stU.i64UsedTok : 0ULL,
                                          stU.u64CtxWin);
      }
    }
    if (DM_FALSE == pstJ->bPreserveActive)
    {
      bf_chat__turn_finish_post_idle(pstJ, i64Now);
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->i64ReplyMsgID, pstJ->acReplyUid, pstJ->pvUser);
  }
  if (NULL != pstJ->pcReplyText)
  {
    dm_free_tag(pstJ->pcReplyText);
  }
  if (NULL != pstJ->pcThinkingText)
  {
    dm_free_tag(pstJ->pcThinkingText);
  }
  if (NULL != pstJ->pcBlocksJson)
  {
    dm_free_tag(pstJ->pcBlocksJson);
  }
  if (NULL != pstJ->pcUsageJson)
  {
    dm_free_tag(pstJ->pcUsageJson);
  }
  dm_free_tag(pstJ);
}

static bool_t bf_chat__turn_in_live_snap(dm_in const bf_chat_rt_snap_st *pstSnap,
                                         dm_in int64 i64TurnID)
{
  uint32 u32I = 0u;
  if ((NULL == pstSnap) || (i64TurnID <= 0))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < pstSnap->u32LiveTurnCount; u32I++)
  {
    if (pstSnap->ai64LiveTurnIDs[u32I] == i64TurnID)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf_chat__is_local_turn_dev(dm_in const char *pcExecDev, dm_in const char *pcLocalDev)
{
  if ((NULL == pcExecDev) || ('\0' == pcExecDev[0]) || (0 == strcmp(pcExecDev, "local")))
  {
    return DM_TRUE;
  }
  return ((NULL != pcLocalDev) && ('\0' != pcLocalDev[0]) && (0 == strcmp(pcExecDev, pcLocalDev)))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf_chat__is_cross_dev_turn_stale(dm_in const char *pcTurnExec,
                                               dm_in const char *pcBotExec,
                                               dm_in const char *pcLocalDev)
{
  bool_t bTurnLocal = DM_FALSE;
  bool_t bBotLocal = DM_FALSE;

  if ((NULL == pcTurnExec) || ('\0' == pcTurnExec[0]))
  {
    return DM_FALSE;
  }
  if ((NULL == pcBotExec) || ('\0' == pcBotExec[0]))
  {
    return ((NULL != pcLocalDev) && ('\0' != pcLocalDev[0]) &&
            (DM_FALSE == bf_chat__is_local_turn_dev(pcTurnExec, pcLocalDev)))
               ? DM_TRUE
               : DM_FALSE;
  }
  if ((NULL == pcLocalDev) || ('\0' == pcLocalDev[0]))
  {
    return ((0 != strcmp(pcTurnExec, "local")) && (0 != strcmp(pcBotExec, "local")) &&
            (0 != strcmp(pcTurnExec, pcBotExec)))
               ? DM_TRUE
               : DM_FALSE;
  }
  bTurnLocal = bf_chat__is_local_turn_dev(pcTurnExec, pcLocalDev);
  bBotLocal = bf_chat__is_local_turn_dev(pcBotExec, pcLocalDev);
  if (bTurnLocal != bBotLocal)
  {
    return DM_TRUE;
  }
  return ((DM_FALSE == bTurnLocal) && (0 != strcmp(pcTurnExec, pcBotExec))) ? DM_TRUE : DM_FALSE;
}

void bf_chat__db_settle_reaped_turn_stream(dm_in dm_db_st *pstDb, dm_in int64 i64TurnID,
                                           dm_in const char *pcStatus, dm_in int64 i64NowMs)
{
  dm_stmt_st *pstS = NULL;

  if ((NULL == pstDb) || (i64TurnID <= 0) || (NULL == pcStatus) || ('\0' == pcStatus[0]))
  {
    return;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "DELETE FROM chat_msg WHERE turn_id=?1 AND status='streaming' "
                          "AND body_text='' AND thinking_text='' "
                          "AND (blocks_json='' OR blocks_json='[]');",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64TurnID);
    (void)dm_db_step(pstS);
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "UPDATE chat_msg SET status=?1, finished_at_ms=?2, updated_ms=?2 "
                          "WHERE turn_id=?3 AND status='streaming';",
                          &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcStatus, -1);
    (void)dm_db_bind_int64(pstS, 2, i64NowMs);
    (void)dm_db_bind_int64(pstS, 3, i64TurnID);
    (void)dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
}

static void bf_chat__exec_legacy_dev_init(dm_in dm_db_st *pstDb, dm_in const char *pcSql,
                                          dm_in const char *pcDev)
{
  dm_stmt_st *pstStmt = NULL;
  if (DM_OK == dm_db_prep(pstDb, pcSql, &pstStmt))
  {
    if (NULL != pcDev)
    {
      (void)dm_db_bind_text(pstStmt, 1, pcDev, -1);
    }
    (void)dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
}

void bf_chat__recover_zombies_init(dm_in dm_db_st *pstDb, dm_in const char *pcLocalDeviceID)
{
  dm_stmt_st *pstStmt = NULL;
  const char *pcDev =
      ((NULL != pcLocalDeviceID) && ('\0' != pcLocalDeviceID[0])) ? pcLocalDeviceID : "local";
  int64 i64Now = bf_now_utc_ms();
  int iChg = 0;

  if (NULL == pstDb)
  {
    return;
  }
  if ((0 != strcmp(pcDev, "dev_local")) && (0 != strcmp(pcDev, "local")))
  {
    bf_chat__exec_legacy_dev_init(
        pstDb,
        "UPDATE chat_bot SET exec_device_id=?1 WHERE exec_device_id IN ('dev_local','local','');",
        pcDev);
    bf_chat__exec_legacy_dev_init(pstDb,
                                  "UPDATE OR IGNORE chat_bot_device_binding SET device_id=?1 "
                                  "WHERE device_id IN ('dev_local','local');",
                                  pcDev);
    bf_chat__exec_legacy_dev_init(
        pstDb, "DELETE FROM chat_bot_device_binding WHERE device_id IN ('dev_local','local');",
        NULL);
    bf_chat__exec_legacy_dev_init(
        pstDb,
        "UPDATE chat_turn SET exec_device_id=?1 WHERE exec_device_id IN ('dev_local','local');",
        pcDev);
  }
  /* BF-570 Step 1: cancelling 人工停止绝不复活，直接落盘 aborted（含已迁入本机的跨机残留） */
  if (DM_OK == dm_db_prep(pstDb,
                          "UPDATE chat_turn SET status='aborted', finished_ms=?1, "
                          "error_msg='cancelled before core restart' WHERE status='cancelling' "
                          "AND (exec_device_id=?2 OR exec_device_id='' OR exec_device_id='local' "
                          "     OR bot_id IN (SELECT id FROM chat_bot "
                          "                   WHERE exec_device_id=?2 OR exec_device_id='' "
                          "                      OR exec_device_id='local'));",
                          &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64Now);
    (void)dm_db_bind_text(pstStmt, 2, pcDev, -1);
    (void)dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  /* BF-570 Step 2: 采集 30 分钟内非解散会话的意外中断候选 */
  bf_chat__resume_collect_candidates_db(pstDb, pcDev, i64Now);
  /* BF-623 S-1 Step 2.5: 抢救未终结的 status='streaming' 消息收敛为 interrupted 或删除空壳 */
  bf_chat__db_recover_streaming_on_boot(pstDb, pcDev, i64Now);
  /* BF-570 / BF-41502 Step 3: 剩余活跃本机及已迁入本机的跨机僵死轮次落盘 interrupted */
  if (DM_OK != dm_db_prep(pstDb,
                          "UPDATE chat_turn SET status='interrupted', finished_ms=?1, "
                          "error_msg=CASE "
                          "  WHEN exec_device_id IN (?2,'','local') "
                          "    THEN 'core restarted before turn finished' "
                          "  ELSE 'stale cross-device turn recovered' END "
                          "WHERE status IN ('queued','starting','running','streaming') "
                          "AND (exec_device_id=?2 OR exec_device_id='' OR exec_device_id='local' "
                          "     OR bot_id IN (SELECT id FROM chat_bot "
                          "                   WHERE exec_device_id=?2 OR exec_device_id='' "
                          "                      OR exec_device_id='local'));",
                          &pstStmt))
    return;
  (void)dm_db_bind_int64(pstStmt, 1, i64Now);
  (void)dm_db_bind_text(pstStmt, 2, pcDev, -1);
  if (DM_OK == dm_db_step(pstStmt))
    iChg = dm_db_changes(pstDb);
  dm_db_finalize(pstStmt);
  if (iChg > 0)
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "ZOMBIE_TURN_RECOVER"}), "count=%d device=%s", iChg,
                pcDev);
}

static bool_t bf_chat__turn_in_remote_live_snap(dm_in const bf_chat_rt_snap_st *pstSnap,
                                                dm_in int64 i64TurnID)
{
  uint32 u32I = 0u;

  if ((NULL == pstSnap) || (i64TurnID <= 0) || (DM_FALSE == pstSnap->bHasRemoteLiveSnap))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < pstSnap->u32RemoteLiveTurnCount; u32I++)
  {
    if (pstSnap->ai64RemoteLiveTurnIDs[u32I] == i64TurnID)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

int bf_chat__db_has_active_turn_reap(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                     dm_in const bf_chat_rt_snap_st *pstSnap, dm_in int64 i64NowMs,
                                     dm_out int64 *pi64ActiveTurnID)
{
  dm_stmt_st *pstStmt = NULL;
  int64 ai64Reap[16];
  uint8 au8ReapKind[16]; /* 0=local_orphan, 1=cross_device_stale, 2=remote_orphan */
  uint32 u32ReapCnt = 0u;
  uint32 u32I = 0u;
  int64 i64LiveID = 0;
  int64 i64EffNow = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();
  const char *pcLocalDev = (NULL != pstSnap) ? pstSnap->acLocalDeviceID : NULL;
  int iRc = DM_OK;

  if (NULL != pi64ActiveTurnID)
  {
    *pi64ActiveTurnID = 0;
  }
  if (i64BotID <= 0)
  {
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT t.id, COALESCE(t.exec_device_id,''), t.started_ms, "
                   "       COALESCE(b.exec_device_id,'') "
                   "FROM chat_turn t LEFT JOIN chat_bot b ON b.id = t.bot_id "
                   "WHERE t.bot_id=?1 "
                   "  AND t.status IN ('queued','starting','running','streaming','cancelling') "
                   "ORDER BY t.id DESC;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64BotID);
  while (DM_DB_ROW == dm_db_step(pstStmt))
  {
    int64 i64Tid = dm_db_col_int64(pstStmt, 0);
    const char *pcExec = dm_db_col_text(pstStmt, 1);
    int64 i64Started = dm_db_col_int64(pstStmt, 2);
    const char *pcBotExec = dm_db_col_text(pstStmt, 3);
    bool_t bInLive = bf_chat__turn_in_live_snap(pstSnap, i64Tid);
    bool_t bInRemoteLive = bf_chat__turn_in_remote_live_snap(pstSnap, i64Tid);
    bool_t bLocal = bf_chat__is_local_turn_dev(pcExec, pcLocalDev);
    bool_t bCrossDevStale = bf_chat__is_cross_dev_turn_stale(pcExec, pcBotExec, pcLocalDev);
    bool_t bOldEnough = ((i64NowMs <= 0) || (i64Started <= 0) || ((i64NowMs - i64Started) >= 3000))
                            ? DM_TRUE
                            : DM_FALSE;
    bool_t bRemoteOldEnough =
        ((i64Started <= 0) || ((i64EffNow >= i64Started) && ((i64EffNow - i64Started) >= 5000)))
            ? DM_TRUE
            : DM_FALSE;
    bool_t bShouldReap = DM_FALSE;
    uint8 u8Kind = 0u;

    if ((DM_TRUE == bCrossDevStale) && (DM_FALSE == bInLive))
    {
      bShouldReap = DM_TRUE;
      u8Kind = 1u;
    }
    else if ((DM_TRUE == bLocal) && (NULL != pstSnap) && (DM_TRUE == pstSnap->bHasLiveTurnSnap) &&
             (DM_TRUE == bOldEnough) && (DM_FALSE == bInLive))
    {
      bShouldReap = DM_TRUE;
      u8Kind = 0u;
    }
    else if ((DM_FALSE == bLocal) && (DM_FALSE == bCrossDevStale) && (NULL != pstSnap) &&
             (DM_TRUE == pstSnap->bHasRemoteLiveSnap) &&
             (DM_FALSE == pstSnap->bRemoteLiveSnapTruncated) && (DM_FALSE == bInRemoteLive) &&
             (DM_TRUE == bRemoteOldEnough))
    {
      bShouldReap = DM_TRUE;
      u8Kind = 2u;
    }
    if (DM_TRUE == bShouldReap)
    {
      if (u32ReapCnt < (uint32)ARRAY_SIZE(ai64Reap))
      {
        ai64Reap[u32ReapCnt] = i64Tid;
        au8ReapKind[u32ReapCnt] = u8Kind;
        u32ReapCnt++;
      }
    }
    else if (0 == i64LiveID)
    {
      i64LiveID = i64Tid;
    }
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  for (u32I = 0u; u32I < u32ReapCnt; u32I++)
  {
    const char *pcErrMsg = (1u == au8ReapKind[u32I])
                               ? "stale cross-device turn recovered"
                               : ((2u == au8ReapKind[u32I]) ? "orphan remote turn recovered"
                                                            : "orphan local turn recovered");
    const char *pcReason = (1u == au8ReapKind[u32I])
                               ? "cross_device_stale"
                               : ((2u == au8ReapKind[u32I]) ? "remote_orphan" : "local_orphan");
    if (DM_OK == dm_db_prep(pstDb,
                            "UPDATE chat_turn "
                            "SET status='interrupted', finished_ms=?1, error_msg=?2 "
                            "WHERE id=?3;",
                            &pstStmt))
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64EffNow);
      (void)dm_db_bind_text(pstStmt, 2, pcErrMsg, -1);
      (void)dm_db_bind_int64(pstStmt, 3, ai64Reap[u32I]);
      (void)dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
      bf_chat__db_settle_reaped_turn_stream(pstDb, ai64Reap[u32I], "interrupted", i64EffNow);
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "ORPHAN_TURN_REAP",
                                    .i64BotID = i64BotID,
                                    .i64TurnID = ai64Reap[u32I]}),
                  "reason=%s", pcReason);
    }
  }
  if (NULL != pi64ActiveTurnID)
  {
    *pi64ActiveTurnID = i64LiveID;
  }
  return DM_OK;
}

static bool_t bf_chat__turn_finish_parse_reject_busy(dm_in const bf_chat_turn_finish_in_st *pstIn,
                                                     dm_io turn_finish_job_st *pstJ)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iErr = DM_OK;
  int64 i64ActTurn = 0, i64ActConv = 0;

  if ((NULL == pstIn->pcUsageJson) || (NULL == strstr(pstIn->pcUsageJson, "\"reject_busy\":true")))
    return DM_FALSE;
  pstDoc = dm_json_read(pstIn->pcUsageJson, strlen(pstIn->pcUsageJson), 1024u, &iErr);
  if (NULL == pstDoc)
    return DM_FALSE;
  pstRoot = dm_json_doc_root(pstDoc);
  if (DM_TRUE != dm_json_bool(pstRoot, "/reject_busy", DM_FALSE))
  {
    dm_json_doc_free(pstDoc);
    return DM_FALSE;
  }
  pstJ->bPreserveActive = DM_TRUE;
  i64ActTurn = dm_json_int(pstRoot, "/active_turn_id", 0);
  i64ActConv = dm_json_int(pstRoot, "/active_conv_id", 0);
  if (i64ActTurn > 0)
  {
    bf_chat__cache_set_active_turn(pstIn->i64BotID, i64ActTurn, i64ActConv);
    bf_chat_mailbox_mark_active(pstIn->i64BotID, dm_json_str(pstRoot, "/active_bot_uid", ""),
                                i64ActTurn, dm_json_str(pstRoot, "/active_turn_uid", ""),
                                i64ActConv, dm_json_str(pstRoot, "/active_exec_dev", ""));
  }
  dm_json_doc_free(pstDoc);
  return DM_TRUE;
}

int bf_chat_turn_finish_v2(dm_in const bf_chat_turn_finish_in_st *pstIn, dm_in bf_chat_id_cb pfDone,
                           dm_io void *pvUser)
{
  turn_finish_job_st *pstJ = NULL;
  int iRc = DM_OK;
  bool_t bRejectBusy = DM_FALSE;

  if ((NULL == pstIn) || (pstIn->i64TurnID <= 0) || (pstIn->i64ConvID <= 0) ||
      (pstIn->i64BotID <= 0))
  {
    return DM_INVALID;
  }
  pstJ = (turn_finish_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64TurnID = pstIn->i64TurnID;
  pstJ->i64ConvID = pstIn->i64ConvID;
  pstJ->i64BotID = pstIn->i64BotID;
  bRejectBusy = bf_chat__turn_finish_parse_reject_busy(pstIn, pstJ);
  bf_chat__copy_str(pstJ->acLocalDeviceID, sizeof(pstJ->acLocalDeviceID),
                    g_stBfChatMgr.acLocalDeviceID);
  pstJ->pcReplyText = bf_chat__strdup((NULL != pstIn->pcReplyText) ? pstIn->pcReplyText : "");
  pstJ->pcThinkingText =
      bf_chat__strdup((NULL != pstIn->pcThinkingText) ? pstIn->pcThinkingText : "");
  pstJ->i64ThinkingMs = (pstIn->i64ThinkingMs > 0) ? pstIn->i64ThinkingMs : 0;
  (void)bf_chat_timeline_normalize_blocks(pstIn->pcBlocksJson, &pstJ->pcBlocksJson);
  pstJ->pcUsageJson = bf_chat__strdup(
      ((DM_FALSE == bRejectBusy) && (NULL != pstIn->pcUsageJson) && ('\0' != pstIn->pcUsageJson[0]))
          ? pstIn->pcUsageJson
          : "{}");
  bf_chat__copy_str(pstJ->acStatus, sizeof(pstJ->acStatus),
                    ((NULL != pstIn->pcStatus) && ('\0' != pstIn->pcStatus[0])) ? pstIn->pcStatus
                                                                                : "done");
  bf_chat__snap_capture(&pstJ->stSnap, pstIn->i64BotID);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  if ((NULL == pstJ->pcReplyText) || (NULL == pstJ->pcThinkingText) ||
      (NULL == pstJ->pcBlocksJson) || (NULL == pstJ->pcUsageJson))
  {
    dm_free_tag(pstJ->pcReplyText);
    dm_free_tag(pstJ->pcThinkingText);
    dm_free_tag(pstJ->pcBlocksJson);
    dm_free_tag(pstJ->pcUsageJson);
    dm_free_tag(pstJ);
    return DM_ALLOC;
  }

  iRc = dm_db_submit(bf_chat__turn_finish_db_job, bf_chat__turn_finish_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ->pcReplyText);
    dm_free_tag(pstJ->pcThinkingText);
    dm_free_tag(pstJ->pcBlocksJson);
    dm_free_tag(pstJ->pcUsageJson);
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat_turn_finish_ex(dm_in int64 i64TurnID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                           dm_in const char *pcReplyText, dm_in const char *pcThinkingText,
                           dm_in int64 i64ThinkingMs, dm_in const char *pcUsageJson,
                           dm_in const char *pcStatus, dm_in bf_chat_id_cb pfDone,
                           dm_io void *pvUser)
{
  bf_chat_turn_finish_in_st stIn;
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64TurnID = i64TurnID;
  stIn.i64ConvID = i64ConvID;
  stIn.i64BotID = i64BotID;
  stIn.pcReplyText = pcReplyText;
  stIn.pcThinkingText = pcThinkingText;
  stIn.i64ThinkingMs = i64ThinkingMs;
  stIn.pcBlocksJson = "[]";
  stIn.pcUsageJson = pcUsageJson;
  stIn.pcStatus = pcStatus;
  return bf_chat_turn_finish_v2(&stIn, pfDone, pvUser);
}

int bf_chat_turn_finish(dm_in int64 i64TurnID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                        dm_in const char *pcReplyText, dm_in const char *pcUsageJson,
                        dm_in const char *pcStatus, dm_in bf_chat_id_cb pfDone, dm_io void *pvUser)
{
  return bf_chat_turn_finish_ex(i64TurnID, i64ConvID, i64BotID, pcReplyText, NULL, 0, pcUsageJson,
                                pcStatus, pfDone, pvUser);
}

typedef struct turn_cancel_job
{
  int64 i64TurnID;
  int64 i64BotID;
  int64 i64ConvID;
  int64 i64StartedMs;
  int64 i64ReplyMsgID;
  int64 i64PostQueuedConvID;
  char acTurnUid[128];
  bf_chat_rt_snap_st stSnap;
  bf_chat_rc_cb pfDone;
  void *pvUser;
} turn_cancel_job_st;

static int bf_chat__turn_cancel_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  turn_cancel_job_st *pstJ = (turn_cancel_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (pstJ->i64TurnID > 0)
  {
    if (DM_OK == dm_db_prep(pstDb,
                            "SELECT conv_id, bot_id, started_ms, reply_msg_id, "
                            "COALESCE(turn_uid,'') FROM chat_turn WHERE id=?1;",
                            &pstStmt))
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64TurnID);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        pstJ->i64ConvID = dm_db_col_int64(pstStmt, 0);
        if (pstJ->i64BotID <= 0)
        {
          pstJ->i64BotID = dm_db_col_int64(pstStmt, 1);
        }
        pstJ->i64StartedMs = dm_db_col_int64(pstStmt, 2);
        pstJ->i64ReplyMsgID = dm_db_col_int64(pstStmt, 3);
        bf_chat__copy_str(pstJ->acTurnUid, sizeof(pstJ->acTurnUid), dm_db_col_text(pstStmt, 4));
      }
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_turn SET status='aborted', finished_ms=?1 "
                     "WHERE id=?2 AND status IN "
                     "('queued','starting','running','streaming','cancelling');",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64Now);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64TurnID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  else
  {
    if (DM_OK == dm_db_prep(pstDb,
                            "SELECT id, conv_id, started_ms, reply_msg_id, "
                            "COALESCE(turn_uid,'') FROM chat_turn "
                            "WHERE bot_id=?1 AND status IN "
                            "('queued','starting','running','streaming','cancelling') "
                            "ORDER BY id DESC LIMIT 1;",
                            &pstStmt))
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        pstJ->i64TurnID = dm_db_col_int64(pstStmt, 0);
        pstJ->i64ConvID = dm_db_col_int64(pstStmt, 1);
        pstJ->i64StartedMs = dm_db_col_int64(pstStmt, 2);
        pstJ->i64ReplyMsgID = dm_db_col_int64(pstStmt, 3);
        bf_chat__copy_str(pstJ->acTurnUid, sizeof(pstJ->acTurnUid), dm_db_col_text(pstStmt, 4));
      }
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_turn SET status='aborted', finished_ms=?1 "
                     "WHERE bot_id=?2 AND status IN "
                     "('queued','starting','running','streaming','cancelling');",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64Now);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64BotID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  if ((DM_OK == iRc) && (pstJ->i64TurnID > 0))
  {
    bf_chat__db_settle_reaped_turn_stream(pstDb, pstJ->i64TurnID, "aborted", i64Now);
  }
  if ((DM_OK == iRc) && (pstJ->i64BotID > 0))
  {
    (void)bf_chat__db_find_bot_queued_conv_for_bot(pstDb, pstJ->i64BotID, &pstJ->stSnap,
                                                   pstJ->i64ConvID, DM_FALSE,
                                                   &pstJ->i64PostQueuedConvID, NULL);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

static void bf_chat__turn_cancel_done(dm_in int iRc, dm_io void *pvUser)
{
  turn_cancel_job_st *pstJ = (turn_cancel_job_st *)pvUser;
  if (DM_OK == iRc)
  {
    int64 i64Now = bf_now_utc_ms();
    int64 i64Elapsed = ((pstJ->i64StartedMs > 0) && (i64Now >= pstJ->i64StartedMs))
                           ? (i64Now - pstJ->i64StartedMs)
                           : 0;

    if (pstJ->i64BotID > 0)
    {
      bf_chat__cache_set_active_turn(pstJ->i64BotID, 0, 0);
      bf_chat_mailbox_mark_idle(pstJ->i64BotID, pstJ->i64TurnID);
    }
    bf_chat__timeline_emit_turn_cancel_stream(pstJ->i64ConvID, pstJ->i64BotID, pstJ->i64TurnID,
                                              pstJ->acTurnUid, pstJ->i64ReplyMsgID, i64Elapsed);
    if (pstJ->i64BotID > 0)
    {
      bf_push_presence_set_st stIdle = {.i64BotID = pstJ->i64BotID, .eState = BF_BOT_ST_IDLE};
      (void)push_presence_set(&stIdle);
      (void)bf_cluster_on_bot_turn_idle(pstJ->i64BotID, NULL);
      if ((0 == bf_chat_mailbox_preempt_conv(pstJ->i64BotID)) && (pstJ->i64PostQueuedConvID > 0))
      {
        (void)bf_chat_dispatch_queued(pstJ->i64PostQueuedConvID, pstJ->i64BotID,
                                      "turn_cancel_drain", NULL, NULL);
      }
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_turn_cancel(dm_in int64 i64TurnID, dm_in int64 i64BotID, dm_in bf_chat_rc_cb pfDone,
                        dm_io void *pvUser)
{
  turn_cancel_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64TurnID <= 0) && (i64BotID <= 0))
  {
    return DM_INVALID;
  }
  pstJ = (turn_cancel_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64TurnID = i64TurnID;
  pstJ->i64BotID = i64BotID;
  bf_chat__snap_capture(&pstJ->stSnap, i64BotID);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__turn_cancel_db_job, bf_chat__turn_cancel_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}
