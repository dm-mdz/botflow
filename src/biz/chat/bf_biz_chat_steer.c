/**
 ******************************************************************************
 * @file    bf_biz_chat_steer.c
 * @brief   BF-475 轮中插队（Mid-turn Steering）与前半段回复分段落盘实现。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.steer"

#include "bf_biz_chat_stream_msg.h"
#include "bf_biz_chat_priv.h"

#include <dm.h>
#include <dm/json.h>
#include <dm/log.h>

#include <stdio.h>
#include <string.h>

/* ======================== 1. 能力快照、活跃轮查询与 fed_msg_ids 追加 ======================== */

static bool_t bf_chat__vendor_native_steer_default(dm_in const char *pcVendor)
{
  if ((NULL == pcVendor) || ('\0' == pcVendor[0]))
  {
    return DM_FALSE;
  }
  if ((0 == strcmp(pcVendor, "agy")) || (0 == strcmp(pcVendor, "claude")) ||
      (0 == strcmp(pcVendor, "codex")) || (0 == strcmp(pcVendor, "opencode")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

void bf_chat__snap_capture_steer(dm_io bf_chat_rt_snap_st *pstSnap, dm_in int64 i64ConvID)
{
  uint32 u32I = 0u;

  if (NULL == pstSnap)
  {
    return;
  }
  pstSnap->bHasSteerHook = (NULL != g_stBfChatMgr.stHooks.pfOnSteer) ? DM_TRUE : DM_FALSE;
  pstSnap->bHasInterruptHook =
      (NULL != g_stBfChatMgr.stHooks.pfOnInterruptAndSend) ? DM_TRUE : DM_FALSE;
  if (NULL == g_stBfChatMgr.stHooks.pfCanSteer)
  {
    return;
  }
  for (u32I = 0u; u32I < pstSnap->u32BotCount; u32I++)
  {
    bf_chat_bot_snap_ent_st *pstE = &pstSnap->astBots[u32I];
    const char *pcVendor = NULL;
    uint32 u32C = 0u;
    for (u32C = 0u; u32C < BF_CHAT_BOT_CACHE_MAX; u32C++)
    {
      if ((DM_TRUE == g_stBfChatMgr.astExecCache[u32C].bUsed) &&
          (g_stBfChatMgr.astExecCache[u32C].i64BotID == pstE->i64BotID))
      {
        pcVendor = g_stBfChatMgr.astExecCache[u32C].acVendor;
        break;
      }
    }
    pstE->bSteerCapChecked = DM_TRUE;
    pstE->bSupportsSteer = g_stBfChatMgr.stHooks.pfCanSteer(pstE->i64BotID, i64ConvID, pcVendor,
                                                            g_stBfChatMgr.stHooks.pvUser);
  }
}

bool_t bf_chat__snap_bot_can_steer(dm_in const bf_chat_rt_snap_st *pstSnap, dm_in int64 i64BotID,
                                   dm_in const char *pcVendor)
{
  uint32 u32I = 0u;

  if ((NULL != pstSnap) && (i64BotID > 0))
  {
    for (u32I = 0u; u32I < pstSnap->u32BotCount; u32I++)
    {
      if ((pstSnap->astBots[u32I].i64BotID == i64BotID) &&
          (DM_TRUE == pstSnap->astBots[u32I].bSteerCapChecked))
      {
        return pstSnap->astBots[u32I].bSupportsSteer;
      }
    }
  }
  return bf_chat__vendor_native_steer_default(pcVendor);
}

bool_t bf_chat__can_pre_flush_steer(dm_in const bf_chat_rt_snap_st *pstSnap, dm_in int64 i64ConvID,
                                    dm_in int64 i64BotID, dm_out int64 *pi64ResolvedBotOut)
{
  uint32 u32I = 0u;
  const bf_chat_bot_exec_cache_st *pstHit = NULL;

  if (NULL != pi64ResolvedBotOut)
    *pi64ResolvedBotOut = i64BotID;
  if ((NULL == pstSnap) || (i64ConvID <= 0) || (DM_TRUE != pstSnap->bHasSteerHook))
    return DM_FALSE;
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    const bf_chat_bot_exec_cache_st *pstC = &g_stBfChatMgr.astExecCache[u32I];
    if ((DM_TRUE != pstC->bUsed) || (pstC->i64ActiveTurnID <= 0) ||
        (pstC->i64ActiveConvID != i64ConvID))
      continue;
    if ((i64BotID <= 0) || (pstC->i64BotID == i64BotID))
    {
      pstHit = pstC;
      break;
    }
  }
  if (NULL == pstHit)
    return DM_FALSE;
  if (DM_TRUE != bf_chat__vendor_native_steer_default(pstHit->acVendor))
    return DM_FALSE;
  if (DM_TRUE != bf_chat__snap_bot_can_steer(pstSnap, pstHit->i64BotID, pstHit->acVendor))
    return DM_FALSE;
  if (NULL != pi64ResolvedBotOut)
    *pi64ResolvedBotOut = pstHit->i64BotID;
  return DM_TRUE;
}

int bf_chat__db_active_turn_info(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                 dm_in const bf_chat_rt_snap_st *pstSnap, dm_in int64 i64NowMs,
                                 dm_out int64 *pi64TurnIDOut, dm_out int64 *pi64ConvIDOut)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64TurnID = 0;
  int iRc = DM_OK;

  if (NULL != pi64TurnIDOut)
  {
    *pi64TurnIDOut = 0;
  }
  if (NULL != pi64ConvIDOut)
  {
    *pi64ConvIDOut = 0;
  }
  iRc = bf_chat__db_has_active_turn_reap(pstDb, i64BotID, pstSnap, i64NowMs, &i64TurnID);
  if ((DM_OK != iRc) || (i64TurnID <= 0))
  {
    return iRc;
  }
  if (NULL != pi64TurnIDOut)
  {
    *pi64TurnIDOut = i64TurnID;
  }
  if (NULL != pi64ConvIDOut)
  {
    iRc = dm_db_prep(pstDb, "SELECT conv_id FROM chat_turn WHERE id=?1;", &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64TurnID);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        *pi64ConvIDOut = dm_db_col_int64(pstStmt, 0);
      }
      dm_db_finalize(pstStmt);
    }
  }
  return iRc;
}

bool_t bf_chat__db_turn_is_steerable(dm_in dm_db_st *pstDb, dm_in int64 i64TurnID,
                                     dm_in int64 i64BotBindEpoch)
{
  dm_stmt_st *pstStmt = NULL;
  bool_t bSteerable = DM_FALSE;

  if ((NULL == pstDb) || (i64TurnID <= 0))
  {
    return DM_FALSE;
  }
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT status, COALESCE(trigger_by,''), bind_epoch "
                          "FROM chat_turn WHERE id=?1;",
                          &pstStmt))
  {
    return DM_FALSE;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64TurnID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    const char *pcSt = dm_db_col_text(pstStmt, 0);
    const char *pcTrig = dm_db_col_text(pstStmt, 1);
    int64 i64TurnEpoch = dm_db_col_int64(pstStmt, 2);
    bool_t bActiveSt = ((0 == strcmp(pcSt, "queued")) || (0 == strcmp(pcSt, "starting")) ||
                        (0 == strcmp(pcSt, "running")) || (0 == strcmp(pcSt, "streaming")))
                           ? DM_TRUE
                           : DM_FALSE;
    bool_t bNotAsync = (0 != strcmp(pcTrig, "async_wake")) ? DM_TRUE : DM_FALSE;
    bool_t bEpochOk =
        ((i64BotBindEpoch <= 0) || (i64TurnEpoch <= 0) || (i64TurnEpoch == i64BotBindEpoch))
            ? DM_TRUE
            : DM_FALSE;
    if ((DM_TRUE == bActiveSt) && (DM_TRUE == bNotAsync) && (DM_TRUE == bEpochOk))
    {
      bSteerable = DM_TRUE;
    }
  }
  dm_db_finalize(pstStmt);
  return bSteerable;
}

int bf_chat__db_append_fed_msg_ids(dm_in dm_db_st *pstDb, dm_in int64 i64TurnID,
                                   dm_in const int64 *pi64AddIDs, dm_in uint32 u32AddCount)
{
  dm_stmt_st *pstStmt = NULL;
  char acOld[1024];
  bf_chat_strbuf_st stSb;
  uint32 u32I = 0u;
  bool_t bHasExisting = DM_FALSE;
  bool_t bFoundRow = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (i64TurnID <= 0) || (NULL == pi64AddIDs) || (0u == u32AddCount))
  {
    return DM_OK;
  }
  acOld[0] = '\0';
  iRc = dm_db_prep(pstDb,
                   "SELECT fed_msg_ids_json FROM chat_turn WHERE id=?1 "
                   "AND status IN ('queued','starting','running','streaming') "
                   "AND COALESCE(trigger_by,'') != 'async_wake';",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64TurnID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    bf_chat__copy_str(acOld, sizeof(acOld), dm_db_col_text(pstStmt, 0));
    bFoundRow = DM_TRUE;
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_FALSE == bFoundRow)
  {
    return DM_BUSY;
  }

  bf_chat__sb_init(&stSb);
  iRc = bf_chat__sb_append_cstr(&stSb, "[");
  if ((DM_OK == iRc) && ('[' == acOld[0]))
  {
    size_t uOldLen = strlen(acOld);
    if ((uOldLen > 2u) && (']' == acOld[uOldLen - 1u]))
    {
      iRc = bf_chat__sb_append(&stSb, acOld + 1u, uOldLen - 2u);
      bHasExisting = DM_TRUE;
    }
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32AddCount); u32I++)
  {
    char acNum[32];
    (void)snprintf(acNum, sizeof(acNum), "%s%lld",
                   ((u32I > 0u) || (DM_TRUE == bHasExisting)) ? "," : "",
                   (long long)pi64AddIDs[u32I]);
    iRc = bf_chat__sb_append_cstr(&stSb, acNum);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__sb_append_cstr(&stSb, "]");
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_turn SET fed_msg_ids_json=?1 WHERE id=?2 "
                     "AND status IN ('queued','starting','running','streaming') "
                     "AND COALESCE(trigger_by,'') != 'async_wake';",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, stSb.pcBuf, -1);
      (void)dm_db_bind_int64(pstStmt, 2, i64TurnID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      if ((DM_OK == iRc) && (dm_db_changes(pstDb) <= 0))
      {
        iRc = DM_BUSY;
      }
    }
  }
  bf_chat__sb_free(&stSb);
  return iRc;
}

/* ======================== 2. Steer 同步失败回退入队 ======================== */

typedef struct requeue_steer_job
{
  int64 i64ConvID;
  int64 i64BotID;
  int64 ai64MsgIDs[BF_CHAT_BATCH_MSG_MAX];
  uint32 u32Count;
} requeue_steer_job_st;

static int bf_chat__requeue_steer_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  requeue_steer_job_st *pstJ = (requeue_steer_job_st *)pvUser;
  int64 i64Now = bf_now_utc_ms();
  uint32 u32I = 0u;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < pstJ->u32Count); u32I++)
  {
    dm_stmt_st *pstStmt = NULL;
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_msg SET queue_state='QUEUED', fed_turn_id=0, card_json='{}', "
                     "updated_ms=?1 WHERE id=?2 AND conv_id=?3;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64Now);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->ai64MsgIDs[u32I]);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64ConvID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  if (DM_OK == iRc)
  {
    return dm_db_commit(pstDb);
  }
  dm_db_rollback(pstDb);
  return iRc;
}

static void bf_chat__requeue_steer_done(dm_in int iRc, dm_io void *pvUser)
{
  requeue_steer_job_st *pstJ = (requeue_steer_job_st *)pvUser;
  if ((DM_OK == iRc) && (pstJ->i64ConvID > 0) && (pstJ->i64BotID > 0))
  {
    (void)bf_chat_wake_dispatch_queued(pstJ->i64ConvID, pstJ->i64BotID, NULL, NULL);
  }
  dm_free_tag(pstJ);
}

void bf_chat__requeue_failed_steer(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                   dm_in const int64 *pi64MsgIDs, dm_in uint32 u32Count)
{
  requeue_steer_job_st *pstJ = NULL;
  uint32 u32Use = (u32Count > BF_CHAT_BATCH_MSG_MAX) ? BF_CHAT_BATCH_MSG_MAX : u32Count;

  if ((i64ConvID <= 0) || (NULL == pi64MsgIDs) || (0u == u32Use))
  {
    return;
  }
  pstJ = (requeue_steer_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return;
  }
  pstJ->i64ConvID = i64ConvID;
  pstJ->i64BotID = i64BotID;
  pstJ->u32Count = u32Use;
  memcpy(pstJ->ai64MsgIDs, pi64MsgIDs, sizeof(int64) * u32Use);
  if (DM_OK != dm_db_submit(bf_chat__requeue_steer_db, bf_chat__requeue_steer_done, pstJ))
  {
    dm_free_tag(pstJ);
  }
}

/* ======================== 3. 前半段回复分段落盘（决策 3 = A） ======================== */

typedef struct flush_seg_job
{
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  char acLocalDeviceID[BF_CHAT_DEV_CAP];
  char acMsgKind[16];
  char acCardJson[512];
  uint32 u32StepCount;
  char *pcReplyText;
  char *pcThinkingText;
  char *pcBlocksJson;
  int64 i64ThinkingMs;
  int64 i64MsgID;
  int64 i64MsgSeq;
  int64 i64ReplacedStreamMsgID;
  int64 i64ReplyToMsgID;
  int64 i64CreatedMs;
  bool_t bSuppressResetPush;
  char acMsgUid[BF_CHAT_UID_CAP];
  char acTurnUid[128];
  bf_chat_id_cb pfDone;
  void *pvUser;
} flush_seg_job_st;

static uint32 bf_chat__count_blocks_steps(dm_in const char *pcBlocksJson, dm_in bool_t bHasThink)
{
  uint32 u32Cnt = 0u;
  const char *pcCur = pcBlocksJson;
  while ((NULL != pcCur) && (NULL != (pcCur = strstr(pcCur, "\"kind\""))))
  {
    u32Cnt++;
    pcCur += 6;
  }
  if ((0u == u32Cnt) && (DM_TRUE == bHasThink))
    u32Cnt = 1u;
  return u32Cnt;
}

static int bf_chat__flush_seg_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  flush_seg_job_st *pstJ = (flush_seg_job_st *)pvUser;
  bool_t bIsTrace = (0 == strcmp(pstJ->acMsgKind, "turn_trace")) ? DM_TRUE : DM_FALSE;
  int64 i64Now = bf_now_utc_ms();
  bf_chat_msg_promote_in_st stP;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
    return iRc;
  pstJ->i64CreatedMs = i64Now;
  {
    dm_stmt_st *pstTS = NULL;
    if (DM_OK == dm_db_prep(pstDb, "SELECT turn_uid FROM chat_turn WHERE id=?1;", &pstTS))
    {
      (void)dm_db_bind_int64(pstTS, 1, pstJ->i64TurnID);
      if (DM_DB_ROW == dm_db_step(pstTS))
        bf_chat__copy_str(pstJ->acTurnUid, sizeof(pstJ->acTurnUid), dm_db_col_text(pstTS, 0));
      dm_db_finalize(pstTS);
    }
  }

  if (DM_TRUE == bIsTrace)
  {
    uint32 u32Steps =
        (pstJ->u32StepCount > 0u)
            ? pstJ->u32StepCount
            : bf_chat__count_blocks_steps(pstJ->pcBlocksJson, ((NULL != pstJ->pcThinkingText) &&
                                                               ('\0' != pstJ->pcThinkingText[0]))
                                                                  ? DM_TRUE
                                                                  : DM_FALSE);
    pstJ->i64ReplyToMsgID = 0;
    (void)snprintf(pstJ->acCardJson, sizeof(pstJ->acCardJson),
                   "{\"segment\":true,\"trace\":true,\"step_count\":%u,\"thinking_ms\":%lld}",
                   (unsigned)u32Steps, (long long)pstJ->i64ThinkingMs);
  }
  else
  {
    int64 ai64Slice[BF_CHAT_BATCH_MSG_MAX];
    uint32 u32SliceCnt = 0u;
    (void)bf_chat__db_slice_turn_fed_msgs(pstDb, pstJ->i64TurnID, pstJ->i64ConvID, ai64Slice,
                                          BF_CHAT_BATCH_MSG_MAX, &u32SliceCnt);
    pstJ->i64ReplyToMsgID = (u32SliceCnt > 0u) ? ai64Slice[0] : 0;
    bf_chat__format_fed_card_json(DM_TRUE, ai64Slice, u32SliceCnt, pstJ->acCardJson,
                                  sizeof(pstJ->acCardJson));
  }

  memset(&stP, 0, sizeof(stP));
  stP.i64TurnID = pstJ->i64TurnID;
  stP.i64ConvID = pstJ->i64ConvID;
  stP.i64BotID = pstJ->i64BotID;
  stP.i64ReplyToMsgID = pstJ->i64ReplyToMsgID;
  stP.i64ThinkingMs = pstJ->i64ThinkingMs;
  stP.i64NowMs = i64Now;
  stP.pcMsgKind = pstJ->acMsgKind;
  stP.pcReplyText = (DM_TRUE == bIsTrace) ? "" : pstJ->pcReplyText;
  stP.pcThinkingText = pstJ->pcThinkingText;
  stP.pcBlocksJson = pstJ->pcBlocksJson;
  stP.pcCardJson = pstJ->acCardJson;
  stP.pcStatus = "done";
  stP.pcLocalDeviceID = pstJ->acLocalDeviceID;
  iRc = bf_chat__db_promote_or_insert_msg(pstDb, &stP, &pstJ->i64MsgID, &pstJ->i64MsgSeq,
                                          pstJ->acMsgUid, sizeof(pstJ->acMsgUid),
                                          &pstJ->i64ReplacedStreamMsgID);
  if (DM_OK == iRc)
    return dm_db_commit(pstDb);
  dm_db_rollback(pstDb);
  return iRc;
}

static void bf_chat__flush_seg_done(dm_in int iRc, dm_io void *pvUser)
{
  flush_seg_job_st *pstJ = (flush_seg_job_st *)pvUser;
  if ((DM_OK == iRc) && (pstJ->i64MsgID > 0))
  {
    bf_chat_strbuf_st stSb;
    char acHead[384];
    char acReset[512];
    bool_t bIsTrace = (0 == strcmp(pstJ->acMsgKind, "turn_trace")) ? DM_TRUE : DM_FALSE;

    if (pstJ->i64ReplacedStreamMsgID > 0)
    {
      char acDel[192];
      (void)snprintf(acDel, sizeof(acDel),
                     "{\"event\":\"msg_deleted\",\"kind\":\"msg_deleted\",\"id\":%lld,"
                     "\"msg_id\":%lld,\"conv_id\":%lld,\"turn_id\":%lld}",
                     (long long)pstJ->i64ReplacedStreamMsgID,
                     (long long)pstJ->i64ReplacedStreamMsgID, (long long)pstJ->i64ConvID,
                     (long long)pstJ->i64TurnID);
      bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "msg.deleted", acDel);
    }
    bf_chat__sb_init(&stSb);
    (void)snprintf(
        acHead, sizeof(acHead),
        "{\"event\":\"msg_created\",\"kind\":\"msg_created\",\"id\":%lld,\"msg_id\":%lld,"
        "\"conv_id\":%lld,\"conv_seq\":%lld,\"sender_type\":\"bot\",\"sender_bot_id\":%lld,"
        "\"msg_kind\":\"%s\",\"queue_state\":\"SENT\",\"reply_to_msg_id\":%lld,"
        "\"turn_id\":%lld,\"created_ms\":%lld,\"finished_at_ms\":%lld,\"thinking_ms\":%lld,"
        "\"status\":\"done\",\"msg_uid\":\"",
        (long long)pstJ->i64MsgID, (long long)pstJ->i64MsgID, (long long)pstJ->i64ConvID,
        (long long)pstJ->i64MsgSeq, (long long)pstJ->i64BotID, pstJ->acMsgKind,
        (long long)pstJ->i64ReplyToMsgID, (long long)pstJ->i64TurnID, (long long)pstJ->i64CreatedMs,
        (long long)pstJ->i64CreatedMs, (long long)pstJ->i64ThinkingMs);
    if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acHead)) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acMsgUid)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"turn_uid\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acTurnUid)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"body_text\":\"")) &&
        (DM_OK ==
         bf_chat__sb_append_json_escaped(&stSb, (DM_TRUE == bIsTrace) ? "" : pstJ->pcReplyText)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"thinking\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->pcThinkingText)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"blocks_json\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(
                      &stSb, (NULL != pstJ->pcBlocksJson) ? pstJ->pcBlocksJson : "[]")) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"card_json\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acCardJson)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"attachments_json\":\"[]\"}")))
    {
      bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "turn.segment", stSb.pcBuf);
    }
    bf_chat__sb_free(&stSb);
    bf_chat__notify_sync_change("msg", pstJ->acMsgUid, NULL);

    /* BF-643-N2/N6 + BF-653: 同步切段已推 reset 时抑制异步重发；明示 next_msg_id=0,next_conv_seq=0
     */
    if (DM_FALSE == pstJ->bSuppressResetPush)
    {
      (void)snprintf(acReset, sizeof(acReset),
                     "{\"kind\":\"turn_segment_reset\",\"conv_id\":%lld,\"bot_id\":%lld,"
                     "\"turn_id\":%lld,\"turn_uid\":\"%s\",\"flushed_msg_id\":%lld,"
                     "\"flushed_kind\":\"%s\",\"next_msg_id\":0,\"next_conv_seq\":0}",
                     (long long)pstJ->i64ConvID, (long long)pstJ->i64BotID,
                     (long long)pstJ->i64TurnID, pstJ->acTurnUid, (long long)pstJ->i64MsgID,
                     (DM_TRUE == bIsTrace) ? "turn_trace" : "segment");
      bf_chat__emit_push(BF_CHAT_TOPIC_TURN_STREAM, "turn.segment_reset", acReset);
    }
  }
  if (NULL != pstJ->pfDone)
    pstJ->pfDone(iRc, pstJ->i64MsgID, pstJ->acMsgUid, pstJ->pvUser);
  if (NULL != pstJ->pcReplyText)
    dm_free_tag(pstJ->pcReplyText);
  if (NULL != pstJ->pcThinkingText)
    dm_free_tag(pstJ->pcThinkingText);
  if (NULL != pstJ->pcBlocksJson)
    dm_free_tag(pstJ->pcBlocksJson);
  dm_free_tag(pstJ);
}

int bf_chat_turn_flush_segment_v2(dm_in int64 i64TurnID, dm_in int64 i64ConvID,
                                  dm_in int64 i64BotID, dm_in const char *pcMsgKindOpt,
                                  dm_in const char *pcReplyText, dm_in const char *pcThinkingText,
                                  dm_in int64 i64ThinkingMs, dm_in const char *pcBlocksJsonOpt,
                                  dm_in uint32 u32StepCount, dm_in bool_t bSuppressResetPush,
                                  dm_in bf_chat_id_cb pfDone, dm_io void *pvUser)
{
  flush_seg_job_st *pstJ = NULL;
  char *pcNormBlocks = NULL;
  bool_t bIsTrace =
      ((NULL != pcMsgKindOpt) && (0 == strcmp(pcMsgKindOpt, "turn_trace"))) ? DM_TRUE : DM_FALSE;
  bool_t bHasReply = ((NULL != pcReplyText) && ('\0' != pcReplyText[0])) ? DM_TRUE : DM_FALSE;
  bool_t bHasThink = ((NULL != pcThinkingText) && ('\0' != pcThinkingText[0])) ? DM_TRUE : DM_FALSE;
  bool_t bHasBlocks = DM_FALSE;
  int iRc = DM_OK;

  if ((i64TurnID <= 0) || (i64ConvID <= 0) || (i64BotID <= 0))
    return DM_INVALID;
  iRc = bf_chat_timeline_normalize_blocks(pcBlocksJsonOpt, &pcNormBlocks);
  if (DM_OK != iRc)
    return iRc;
  bHasBlocks = ((NULL != pcNormBlocks) && (strlen(pcNormBlocks) > 2u)) ? DM_TRUE : DM_FALSE;
  if ((DM_FALSE == bHasReply) && (DM_FALSE == bHasThink) && (DM_FALSE == bHasBlocks))
  {
    if (NULL != pcNormBlocks)
      dm_free_tag(pcNormBlocks);
    return DM_INVALID;
  }
  pstJ = (flush_seg_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    if (NULL != pcNormBlocks)
      dm_free_tag(pcNormBlocks);
    return DM_ALLOC;
  }
  pstJ->i64TurnID = i64TurnID;
  pstJ->i64ConvID = i64ConvID;
  pstJ->i64BotID = i64BotID;
  bf_chat__copy_str(pstJ->acLocalDeviceID, sizeof(pstJ->acLocalDeviceID),
                    g_stBfChatMgr.acLocalDeviceID);
  bf_chat__copy_str(pstJ->acMsgKind, sizeof(pstJ->acMsgKind),
                    (DM_TRUE == bIsTrace) ? "turn_trace" : "text");
  pstJ->u32StepCount = u32StepCount;
  pstJ->bSuppressResetPush = bSuppressResetPush;
  pstJ->pcReplyText = bf_chat__strdup((DM_TRUE == bHasReply) ? pcReplyText : "");
  pstJ->pcThinkingText = bf_chat__strdup((DM_TRUE == bHasThink) ? pcThinkingText : "");
  pstJ->pcBlocksJson = pcNormBlocks;
  pstJ->i64ThinkingMs = (i64ThinkingMs > 0) ? i64ThinkingMs : 0;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  if ((NULL == pstJ->pcReplyText) || (NULL == pstJ->pcThinkingText))
  {
    if (NULL != pstJ->pcReplyText)
      dm_free_tag(pstJ->pcReplyText);
    if (NULL != pstJ->pcThinkingText)
      dm_free_tag(pstJ->pcThinkingText);
    if (NULL != pstJ->pcBlocksJson)
      dm_free_tag(pstJ->pcBlocksJson);
    dm_free_tag(pstJ);
    return DM_ALLOC;
  }
  iRc = dm_db_submit(bf_chat__flush_seg_db_job, bf_chat__flush_seg_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ->pcReplyText);
    dm_free_tag(pstJ->pcThinkingText);
    if (NULL != pstJ->pcBlocksJson)
      dm_free_tag(pstJ->pcBlocksJson);
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat_turn_flush_segment_ex(dm_in int64 i64TurnID, dm_in int64 i64ConvID,
                                  dm_in int64 i64BotID, dm_in const char *pcMsgKindOpt,
                                  dm_in const char *pcReplyText, dm_in const char *pcThinkingText,
                                  dm_in int64 i64ThinkingMs, dm_in const char *pcBlocksJsonOpt,
                                  dm_in uint32 u32StepCount, dm_in bf_chat_id_cb pfDone,
                                  dm_io void *pvUser)
{
  return bf_chat_turn_flush_segment_v2(i64TurnID, i64ConvID, i64BotID, pcMsgKindOpt, pcReplyText,
                                       pcThinkingText, i64ThinkingMs, pcBlocksJsonOpt, u32StepCount,
                                       DM_FALSE, pfDone, pvUser);
}

int bf_chat_turn_flush_segment(dm_in int64 i64TurnID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                               dm_in const char *pcReplyText, dm_in const char *pcThinkingText,
                               dm_in int64 i64ThinkingMs, dm_in const char *pcBlocksJsonOpt,
                               dm_in bf_chat_id_cb pfDone, dm_io void *pvUser)
{
  return bf_chat_turn_flush_segment_ex(i64TurnID, i64ConvID, i64BotID, "text", pcReplyText,
                                       pcThinkingText, i64ThinkingMs, pcBlocksJsonOpt, 0u, pfDone,
                                       pvUser);
}
