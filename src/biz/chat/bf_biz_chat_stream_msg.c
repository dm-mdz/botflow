/**
 ******************************************************************************
 * @file    bf_biz_chat_stream_msg.c
 * @brief   BF-623 S-1 & ANOM-15 预建永久 msg_id(status='streaming')、原子异步开轮、
 *          周期 Checkpoint、优雅停机冲刷、原地转正与开机崩溃恢复实现。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.stream_msg"

#include "bf_biz_chat_priv.h"
#include "bf_biz_chat_stream_msg.h"
#include "svc/push/bf_dfx_log.h"

#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

static bf_dfx_rl_bucket_st g_stSmsgRelocRlBkt;
static bf_dfx_rl_bucket_st g_stSmsgAsyncClampRlBkt;

typedef struct stream_discard_job
{
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64MsgIDOpt;
  bool_t bEmitSegmentReset;
  bool_t bDeleted;
  int64 i64DeletedID;
  char acTurnUid[128];
} stream_discard_job_st;

typedef struct stream_precreate_job
{
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64ReplyToMsgID;
  bool_t bIsSegment;
  char acLocalDeviceID[64];
  char acTurnUid[128];
  int64 i64CreatedMs;
  int64 ai64ReplacedEmptyIDs[8];
  uint32 u32ReplacedEmptyCnt;
  bf_chat_stream_msg_precreate_out_st stOut;
  bf_chat_precreate_cb pfDone;
  void *pvUser;
} stream_precreate_job_st;

typedef struct stream_append_tail_job
{
  int64 i64MsgID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TurnID;
  char *pcTailText;
  int64 i64DbConvID;
  int64 i64ConvSeq;
  int64 i64SenderBotID;
  int64 i64ReplyToMsgID;
  int64 i64CreatedMs;
  int64 i64FinishedAtMs;
  int64 i64ThinkingMs;
  char acMsgUid[BF_CHAT_UID_CAP];
  char acTurnUid[128];
  char *pcNewBody;
  char *pcThinkingText;
  char *pcNewBlocksJson;
  char *pcCardJson;
} stream_append_tail_job_st;

typedef struct async_turn_open_job
{
  int64 i64BotID;
  int64 i64OriginConvIDOpt;
  char acLocalDeviceID[64];
  char acTurnUid[128];
  int64 i64CreatedMs;
  bf_chat_rt_snap_st stSnap;
  bf_chat_async_turn_open_out_st stOut;
  bf_chat_async_turn_open_cb pfDone;
  void *pvUser;
} async_turn_open_job_st;

typedef struct stream_ckpt_job
{
  int64 i64MsgID;
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64ThinkingMs;
  char *pcReplyText;
  char *pcThinkingText;
  char *pcBlocksJson;
  char acLocalDeviceID[64];
  bool_t bShutdownFlush;
  bf_chat_rc_cb pfDone;
  void *pvUser;
} stream_ckpt_job_st;

typedef struct boot_stream_item
{
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64MsgID;
  int64 i64Seq;
} boot_stream_item_st;

/* ======================== 公共底层 DB / 字段助手 ======================== */

static const char *bf_smsg__str_or(dm_in const char *pcVal, dm_in const char *pcDef)
{
  return ((NULL != pcVal) && ('\0' != pcVal[0])) ? pcVal : pcDef;
}

static const char *bf_smsg__resolve_dev(dm_in const char *pcDevOpt)
{
  if ((NULL != pcDevOpt) && ('\0' != pcDevOpt[0]))
    return pcDevOpt;
  return bf_smsg__str_or(g_stBfChatMgr.acLocalDeviceID, "local");
}

bool_t bf_chat__stream_has_payload(dm_in const char *pcReply, dm_in const char *pcThink,
                                   dm_in const char *pcBlocks)
{
  if (((NULL != pcReply) && ('\0' != pcReply[0])) || ((NULL != pcThink) && ('\0' != pcThink[0])))
    return DM_TRUE;
  return ((NULL != pcBlocks) && ('\0' != pcBlocks[0]) && (0 != strcmp(pcBlocks, "[]"))) ? DM_TRUE
                                                                                        : DM_FALSE;
}

static void bf_smsg__assign_out(dm_in int64 i64MsgID, dm_in int64 i64Seq, dm_in const char *pcUid,
                                dm_out int64 *pi64MsgIDOut, dm_out int64 *pi64SeqOut,
                                dm_out char *pcUidOut, dm_in size_t uUidCap)
{
  if (NULL != pi64MsgIDOut)
    *pi64MsgIDOut = i64MsgID;
  if (NULL != pi64SeqOut)
    *pi64SeqOut = i64Seq;
  if ((NULL != pcUidOut) && (uUidCap > 0u))
    bf_chat__copy_str(pcUidOut, uUidCap, (NULL != pcUid) ? pcUid : "");
}

static bool_t bf_smsg__db_find_active(dm_in dm_db_st *pstDb, dm_in int64 i64MsgIDOpt,
                                      dm_in int64 i64TurnID, dm_out int64 *pi64MsgID,
                                      dm_out int64 *pi64Seq, dm_out char *pcUid,
                                      dm_in size_t uUidCap)
{
  dm_stmt_st *pstStmt = NULL;
  const char *pcSql = (i64MsgIDOpt > 0)
                          ? "SELECT id, conv_seq, msg_uid FROM chat_msg "
                            "WHERE id=?1 AND status='streaming' LIMIT 1;"
                          : "SELECT id, conv_seq, msg_uid FROM chat_msg "
                            "WHERE turn_id=?1 AND status='streaming' ORDER BY id DESC LIMIT 1;";
  bool_t bFound = DM_FALSE;

  bf_smsg__assign_out(0, 0, "", pi64MsgID, pi64Seq, pcUid, uUidCap);
  if (((i64MsgIDOpt <= 0) && (i64TurnID <= 0)) || (DM_OK != dm_db_prep(pstDb, pcSql, &pstStmt)))
    return DM_FALSE;
  (void)dm_db_bind_int64(pstStmt, 1, (i64MsgIDOpt > 0) ? i64MsgIDOpt : i64TurnID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    bf_smsg__assign_out(dm_db_col_int64(pstStmt, 0), dm_db_col_int64(pstStmt, 1),
                        dm_db_col_text(pstStmt, 2), pi64MsgID, pi64Seq, pcUid, uUidCap);
    bFound = DM_TRUE;
  }
  dm_db_finalize(pstStmt);
  return bFound;
}

static bool_t bf_smsg__db_seq_needs_relocate(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                             dm_in int64 i64TurnID, dm_in int64 i64ReplyToMsgID,
                                             dm_in int64 i64Seq)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64MinSeq = 0;

  if (DM_OK ==
      dm_db_prep(pstDb,
                 "SELECT COALESCE(MAX(conv_seq), 0) FROM chat_msg "
                 "WHERE conv_id=?1 AND ((?2 > 0 AND id=?2) OR (?3 > 0 AND fed_turn_id=?3));",
                 &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
    (void)dm_db_bind_int64(pstStmt, 2, i64ReplyToMsgID);
    (void)dm_db_bind_int64(pstStmt, 3, i64TurnID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
      i64MinSeq = dm_db_col_int64(pstStmt, 0);
    dm_db_finalize(pstStmt);
  }
  return (i64Seq <= i64MinSeq) ? DM_TRUE : DM_FALSE;
}

static int64 bf_smsg__db_query_i64_2(dm_in dm_db_st *pstDb, dm_in const char *pcSql,
                                     dm_in int64 i64A, dm_in int64 i64B)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64Val = 0;

  if ((i64A <= 0) || (DM_OK != dm_db_prep(pstDb, pcSql, &pstStmt)))
    return 0;
  (void)dm_db_bind_int64(pstStmt, 1, i64A);
  if (i64B >= 0)
    (void)dm_db_bind_int64(pstStmt, 2, i64B);
  if (DM_DB_ROW == dm_db_step(pstStmt))
    i64Val = dm_db_col_int64(pstStmt, 0);
  dm_db_finalize(pstStmt);
  return i64Val;
}

static int64 bf_smsg__db_query_i64(dm_in dm_db_st *pstDb, dm_in const char *pcSql,
                                   dm_in int64 i64Arg)
{
  return bf_smsg__db_query_i64_2(pstDb, pcSql, i64Arg, -1);
}

static int bf_smsg__db_commit_or_rb(dm_in dm_db_st *pstDb, dm_in int iRc)
{
  if (DM_OK == iRc)
    return dm_db_commit(pstDb);
  dm_db_rollback(pstDb);
  return iRc;
}

static int bf_smsg__db_exec_i64s(dm_in dm_db_st *pstDb, dm_in const char *pcSql, dm_in uint32 u32N,
                                 dm_in int64 i64A, dm_in int64 i64B, dm_in int64 i64C)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(pstDb, pcSql, &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  if (u32N >= 1u)
    (void)dm_db_bind_int64(pstStmt, 1, i64A);
  if (u32N >= 2u)
    (void)dm_db_bind_int64(pstStmt, 2, i64B);
  if (u32N >= 3u)
    (void)dm_db_bind_int64(pstStmt, 3, i64C);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return iRc;
}

static int bf_smsg__db_bump_conv(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID, dm_in int64 i64Seq,
                                 dm_in int64 i64NowMs)
{
  return bf_smsg__db_exec_i64s(pstDb,
                               "UPDATE chat_conv SET last_seq=MAX(last_seq, ?1), "
                               "last_msg_ms=?2, updated_ms=?2 WHERE id=?3;",
                               3u, i64Seq, i64NowMs, i64ConvID);
}

static void bf_smsg__db_lookup_turn_uid(dm_in dm_db_st *pstDb, dm_in int64 i64TurnID,
                                        dm_out char *pcOut, dm_in size_t uCap)
{
  dm_stmt_st *pstStmt = NULL;

  if ((NULL == pcOut) || (0u == uCap))
    return;
  pcOut[0] = '\0';
  if ((NULL == pstDb) || (i64TurnID <= 0))
    return;
  if (DM_OK == dm_db_prep(pstDb, "SELECT turn_uid FROM chat_turn WHERE id=?1;", &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64TurnID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
      bf_chat__copy_str(pcOut, uCap, dm_db_col_text(pstStmt, 0));
    dm_db_finalize(pstStmt);
  }
}

static int bf_smsg__db_insert_bot_msg(dm_in dm_db_st *pstDb,
                                      dm_in const bf_chat_msg_promote_in_st *pstIn,
                                      dm_in int64 i64FinishedAtMs, dm_out int64 *pi64MsgIDOut,
                                      dm_out int64 *pi64SeqOut, dm_out char *pcUidOut,
                                      dm_in size_t uUidCap)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64Seq = 0;
  char acUid[BF_CHAT_UID_CAP];
  char acTurnUid[128] = "";
  int iRc = bf_chat__db_alloc_conv_seq(pstDb, pstIn->i64ConvID, &i64Seq);

  if (DM_OK != iRc)
    return iRc;
  bf_chat__gen_uuid(acUid, sizeof(acUid));
  bf_smsg__db_lookup_turn_uid(pstDb, pstIn->i64TurnID, acTurnUid, sizeof(acTurnUid));
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO chat_msg "
                   "(msg_uid, conv_id, conv_seq, client_msg_id, sender_type, sender_bot_id, "
                   " msg_kind, body_text, card_json, attachments_json, queue_state, "
                   " reply_to_msg_id, fed_turn_id, turn_id, status, origin_device_id, "
                   " created_ms, updated_ms, thinking_text, thinking_ms, blocks_json, "
                   " finished_at_ms, turn_uid) "
                   "VALUES (?1, ?2, ?3, '', 'bot', ?4, ?5, ?6, ?7, '[]', 'SENT', ?8, 0, ?9, "
                   "?10, ?11, ?12, ?12, ?13, ?14, ?15, ?16, ?17);",
                   &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_text(pstStmt, 1, acUid, -1);
  (void)dm_db_bind_int64(pstStmt, 2, pstIn->i64ConvID);
  (void)dm_db_bind_int64(pstStmt, 3, i64Seq);
  (void)dm_db_bind_int64(pstStmt, 4, pstIn->i64BotID);
  (void)dm_db_bind_text(pstStmt, 5, bf_smsg__str_or(pstIn->pcMsgKind, "text"), -1);
  (void)dm_db_bind_text(pstStmt, 6, (NULL != pstIn->pcReplyText) ? pstIn->pcReplyText : "", -1);
  (void)dm_db_bind_text(pstStmt, 7, bf_smsg__str_or(pstIn->pcCardJson, "{}"), -1);
  (void)dm_db_bind_int64(pstStmt, 8, pstIn->i64ReplyToMsgID);
  (void)dm_db_bind_int64(pstStmt, 9, pstIn->i64TurnID);
  (void)dm_db_bind_text(pstStmt, 10, bf_smsg__str_or(pstIn->pcStatus, "done"), -1);
  (void)dm_db_bind_text(pstStmt, 11, bf_smsg__str_or(pstIn->pcLocalDeviceID, "local"), -1);
  (void)dm_db_bind_int64(pstStmt, 12, pstIn->i64NowMs);
  (void)dm_db_bind_text(pstStmt, 13, (NULL != pstIn->pcThinkingText) ? pstIn->pcThinkingText : "",
                        -1);
  (void)dm_db_bind_int64(pstStmt, 14, (pstIn->i64ThinkingMs > 0) ? pstIn->i64ThinkingMs : 0);
  (void)dm_db_bind_text(pstStmt, 15, bf_smsg__str_or(pstIn->pcBlocksJson, "[]"), -1);
  (void)dm_db_bind_int64(pstStmt, 16, i64FinishedAtMs);
  (void)dm_db_bind_text(pstStmt, 17, acTurnUid, -1);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if (DM_OK == iRc)
  {
    int64 i64MsgID = dm_db_last_rowid(pstDb);
    iRc = bf_smsg__db_bump_conv(pstDb, pstIn->i64ConvID, i64Seq, pstIn->i64NowMs);
    if (DM_OK == iRc)
      bf_smsg__assign_out(i64MsgID, i64Seq, acUid, pi64MsgIDOut, pi64SeqOut, pcUidOut, uUidCap);
  }
  return iRc;
}

static int bf_smsg__db_insert_streaming_row(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                            dm_in int64 i64BotID, dm_in int64 i64TurnID,
                                            dm_in int64 i64ReplyToMsgID, dm_in bool_t bIsSegment,
                                            dm_in const char *pcDev, dm_in int64 i64NowMs,
                                            dm_out int64 *pi64MsgIDOut, dm_out int64 *pi64SeqOut,
                                            dm_out char *pcUidOut, dm_in size_t uUidCap)
{
  bf_chat_msg_promote_in_st stRow = {
      .i64TurnID = i64TurnID,
      .i64ConvID = i64ConvID,
      .i64BotID = i64BotID,
      .i64ReplyToMsgID = i64ReplyToMsgID,
      .i64NowMs = i64NowMs,
      .pcCardJson = (DM_TRUE == bIsSegment) ? "{\"segment\":true}" : "{}",
      .pcStatus = "streaming",
      .pcLocalDeviceID = pcDev,
  };
  return bf_smsg__db_insert_bot_msg(pstDb, &stRow, 0, pi64MsgIDOut, pi64SeqOut, pcUidOut, uUidCap);
}

static void bf_smsg__emit_streaming_created_push(dm_in int64 i64MsgID, dm_in int64 i64ConvID,
                                                 dm_in int64 i64ConvSeq, dm_in int64 i64BotID,
                                                 dm_in int64 i64TurnID, dm_in const char *pcTurnUid,
                                                 dm_in int64 i64ReplyTo, dm_in bool_t bIsSegment,
                                                 dm_in int64 i64CreatedMs,
                                                 dm_in const char *pcMsgUid,
                                                 dm_in int64 i64ReplacedMsgID)
{
  bf_chat_strbuf_st stSb;
  char acHead[448];
  const char *pcCard = (DM_TRUE == bIsSegment) ? "{\"segment\":true}" : "{}";

  bf_chat__sb_init(&stSb);
  (void)snprintf(
      acHead, sizeof(acHead),
      "{\"event\":\"msg_created\",\"kind\":\"msg_created\",\"id\":%lld,\"msg_id\":%lld,"
      "\"conv_id\":%lld,\"conv_seq\":%lld,\"sender_type\":\"bot\",\"sender_bot_id\":%lld,"
      "\"msg_kind\":\"text\",\"queue_state\":\"SENT\",\"reply_to_msg_id\":%lld,"
      "\"turn_id\":%lld,\"created_ms\":%lld,\"finished_at_ms\":0,\"thinking_ms\":0,"
      "\"status\":\"streaming\",\"msg_uid\":\"",
      (long long)i64MsgID, (long long)i64MsgID, (long long)i64ConvID, (long long)i64ConvSeq,
      (long long)i64BotID, (long long)i64ReplyTo, (long long)i64TurnID, (long long)i64CreatedMs);
  if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acHead)) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, (NULL != pcMsgUid) ? pcMsgUid : "")) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"turn_uid\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, (NULL != pcTurnUid) ? pcTurnUid : "")) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"body_text\":\"\",\"thinking\":\"\","
                                               "\"blocks_json\":\"[]\",\"card_json\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pcCard)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"attachments_json\":\"[]\"")))
  {
    if (i64ReplacedMsgID > 0)
    {
      char acRep[48];
      (void)snprintf(acRep, sizeof(acRep), ",\"replaced_msg_id\":%lld",
                     (long long)i64ReplacedMsgID);
      (void)bf_chat__sb_append_cstr(&stSb, acRep);
    }
    /* I-4 硬守卫：仅推 M2 实时帧，绝不调用 bf_chat__notify_sync_change */
    if (DM_OK == bf_chat__sb_append_cstr(&stSb, "}"))
      bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "msg.streaming_created", stSb.pcBuf);
  }
  bf_chat__sb_free(&stSb);
}

/* ======================== 1. bf_chat_turn_precreate_msg ======================== */

static int bf_smsg__db_prune_empty_streaming(dm_in dm_db_st *pstDb, dm_in int64 i64TurnID,
                                             dm_out int64 ai64Out[8], dm_out uint32 *pu32CntOut)
{
  dm_stmt_st *pstStmt = NULL;
  int64 ai64Cands[8];
  uint32 u32CandCnt = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  *pu32CntOut = 0u;
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT id FROM chat_msg WHERE turn_id=?1 AND status='streaming' "
                          "AND body_text='' AND thinking_text='' "
                          "AND (blocks_json='' OR blocks_json='[]') "
                          "ORDER BY id ASC LIMIT 8;",
                          &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64TurnID);
    while ((DM_DB_ROW == dm_db_step(pstStmt)) && (u32CandCnt < 8u))
      ai64Cands[u32CandCnt++] = dm_db_col_int64(pstStmt, 0);
    dm_db_finalize(pstStmt);
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32CandCnt); u32I++)
  {
    iRc = bf_smsg__db_exec_i64s(pstDb,
                                "DELETE FROM chat_msg WHERE id=?1 AND status='streaming' "
                                "AND body_text='' AND thinking_text='' "
                                "AND (blocks_json='' OR blocks_json='[]');",
                                1u, ai64Cands[u32I], 0, 0);
    if ((DM_OK == iRc) && (dm_db_changes(pstDb) > 0) && (*pu32CntOut < 8u))
    {
      ai64Out[*pu32CntOut] = ai64Cands[u32I];
      (*pu32CntOut)++;
    }
  }
  return iRc;
}

static int bf_smsg__precreate_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  stream_precreate_job_st *pstJ = (stream_precreate_job_st *)pvUser;
  int64 i64Now = bf_now_utc_ms();
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
    return iRc;
  pstJ->i64CreatedMs = i64Now;
  bf_smsg__db_lookup_turn_uid(pstDb, pstJ->i64TurnID, pstJ->acTurnUid, sizeof(pstJ->acTurnUid));
  iRc = bf_smsg__db_prune_empty_streaming(pstDb, pstJ->i64TurnID, pstJ->ai64ReplacedEmptyIDs,
                                          &pstJ->u32ReplacedEmptyCnt);
  if (DM_OK == iRc)
  {
    iRc = bf_smsg__db_insert_streaming_row(
        pstDb, pstJ->i64ConvID, pstJ->i64BotID, pstJ->i64TurnID, pstJ->i64ReplyToMsgID,
        pstJ->bIsSegment, pstJ->acLocalDeviceID, i64Now, &pstJ->stOut.i64MsgID,
        &pstJ->stOut.i64ConvSeq, pstJ->stOut.acMsgUID, sizeof(pstJ->stOut.acMsgUID));
  }
  if ((DM_OK == iRc) && (pstJ->stOut.i64MsgID > 0))
  {
    dm_stmt_st *pstUpd = NULL;
    int iURc = dm_db_prep(pstDb,
                          "UPDATE chat_turn SET status='streaming', "
                          "reply_msg_id=CASE WHEN reply_msg_id=0 THEN ?1 ELSE reply_msg_id END "
                          "WHERE id=?2 AND status IN ('queued','starting','running','streaming');",
                          &pstUpd);
    if (DM_OK == iURc)
    {
      (void)dm_db_bind_int64(pstUpd, 1, pstJ->stOut.i64MsgID);
      (void)dm_db_bind_int64(pstUpd, 2, pstJ->i64TurnID);
      (void)dm_db_step(pstUpd);
      dm_db_finalize(pstUpd);
    }
  }
  return bf_smsg__db_commit_or_rb(pstDb, iRc);
}

static void bf_smsg__precreate_done(dm_in int iRc, dm_io void *pvUser)
{
  stream_precreate_job_st *pstJ = (stream_precreate_job_st *)pvUser;
  if ((DM_OK == iRc) && (pstJ->stOut.i64MsgID > 0))
  {
    uint32 u32I = 0u;
    int64 i64RepID = (pstJ->u32ReplacedEmptyCnt > 0u) ? pstJ->ai64ReplacedEmptyIDs[0] : 0;
    for (u32I = 0u; u32I < pstJ->u32ReplacedEmptyCnt; u32I++)
    {
      char acDel[224];
      char acReset[512];
      if (pstJ->ai64ReplacedEmptyIDs[u32I] <= 0)
        continue;
      (void)snprintf(acDel, sizeof(acDel),
                     "{\"event\":\"msg_deleted\",\"kind\":\"msg_deleted\",\"id\":%lld,"
                     "\"msg_id\":%lld,\"conv_id\":%lld,\"turn_id\":%lld}",
                     (long long)pstJ->ai64ReplacedEmptyIDs[u32I],
                     (long long)pstJ->ai64ReplacedEmptyIDs[u32I], (long long)pstJ->i64ConvID,
                     (long long)pstJ->i64TurnID);
      bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "msg.deleted", acDel);
      (void)snprintf(
          acReset, sizeof(acReset),
          "{\"event\":\"turn_snapshot\",\"reason\":\"segment_reset\",\"phase\":\"thinking\","
          "\"conv_id\":%lld,\"bot_id\":%lld,\"turn_id\":%lld,\"turn_uid\":\"%s\","
          "\"flushed_msg_id\":%lld,\"flushed_kind\":\"empty_discarded\","
          "\"next_msg_id\":%lld,\"next_conv_seq\":%lld,\"server_now_ms\":%lld}",
          (long long)pstJ->i64ConvID, (long long)pstJ->i64BotID, (long long)pstJ->i64TurnID,
          pstJ->acTurnUid, (long long)pstJ->ai64ReplacedEmptyIDs[u32I],
          (long long)pstJ->stOut.i64MsgID, (long long)pstJ->stOut.i64ConvSeq,
          (long long)bf_now_utc_ms());
      bf_chat__emit_push(BF_CHAT_TOPIC_TURN_STREAM, "turn_snapshot", acReset);
    }
    bf_smsg__emit_streaming_created_push(pstJ->stOut.i64MsgID, pstJ->i64ConvID,
                                         pstJ->stOut.i64ConvSeq, pstJ->i64BotID, pstJ->i64TurnID,
                                         pstJ->acTurnUid, pstJ->i64ReplyToMsgID, pstJ->bIsSegment,
                                         pstJ->i64CreatedMs, pstJ->stOut.acMsgUID, i64RepID);
  }
  if (NULL != pstJ->pfDone)
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  dm_free_tag(pstJ);
}

int bf_chat_turn_precreate_msg(dm_in const bf_chat_stream_msg_precreate_in_st *pstIn,
                               dm_in bf_chat_precreate_cb pfDone, dm_io void *pvUser)
{
  stream_precreate_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pstIn) || (pstIn->i64TurnID <= 0) || (pstIn->i64ConvID <= 0) ||
      (pstIn->i64BotID <= 0))
    return DM_INVALID;
  pstJ = (stream_precreate_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->i64TurnID = pstIn->i64TurnID;
  pstJ->i64ConvID = pstIn->i64ConvID;
  pstJ->i64BotID = pstIn->i64BotID;
  pstJ->i64ReplyToMsgID = pstIn->i64ReplyToMsgID;
  pstJ->bIsSegment = pstIn->bIsSegment;
  bf_chat__copy_str(pstJ->acLocalDeviceID, sizeof(pstJ->acLocalDeviceID),
                    bf_smsg__resolve_dev(pstIn->pcLocalDeviceID));
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_smsg__precreate_db_job, bf_smsg__precreate_done, pstJ);
  if (DM_OK != iRc)
    dm_free_tag(pstJ);
  return iRc;
}

/* ======================== 2. ANOM-15 bf_chat_async_turn_open ======================== */

static int bf_smsg__async_open_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  async_turn_open_job_st *pstJ = (async_turn_open_job_st *)pvUser;
  bf_chat_bot_st stBot;
  bool_t bDissolved = DM_FALSE;
  int64 i64ConvID = pstJ->i64OriginConvIDOpt;
  int64 i64ProjID = 0;
  int64 i64Now = bf_now_utc_ms();
  char acKind[BF_CHAT_SHORT_CAP] = "";
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
    return iRc;
  memset(&stBot, 0, sizeof(stBot));
  iRc = bf_chat__db_load_bot(pstDb, pstJ->i64BotID, &stBot);
  /* DEFECT-V1-ASYNC-WAKE-SWALLOW + BF-639 Mailbox: 严禁在 Bot 活跃时并发开 async_wake */
  if (DM_OK == iRc)
  {
    bf_chat_mb_admit_out_st stAdmit;
    (void)bf_chat_mailbox_admit_db(pstDb, &pstJ->stSnap, pstJ->i64BotID, i64ConvID,
                                   BF_MB_INTENT_DISPATCH_QUEUED, NULL, i64Now, &stAdmit);
    if (BF_MB_ACT_LAUNCH != stAdmit.eAction)
      iRc = DM_BUSY;
  }
  if (DM_OK == iRc)
  {
    if ((i64ConvID > 0) &&
        ((DM_OK != bf_chat__db_is_conv_dissolved(pstDb, i64ConvID, &bDissolved, &i64ProjID, acKind,
                                                 sizeof(acKind))) ||
         (DM_TRUE == bDissolved) || (0 == strcmp(acKind, "dm_bot")) ||
         (i64ProjID != stBot.i64ProjID) ||
         (1 != bf_smsg__db_query_i64_2(
                   pstDb, "SELECT 1 FROM chat_conv_member WHERE conv_id=?1 AND bot_id=?2 LIMIT 1;",
                   i64ConvID, pstJ->i64BotID))))
    {
      BF_DFX_WARN_RL(&g_stSmsgAsyncClampRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 1u,
                     (&(bf_dfx_ctx_st){.pcOp = "ASYNC_WAKE_CONV_CLAMPED",
                                       .i64ConvID = i64ConvID,
                                       .i64BotID = pstJ->i64BotID}),
                     "orig_conv_id=%lld orig_proj_id=%lld bot_proj_id=%lld orig_kind=%s",
                     (long long)i64ConvID, (long long)i64ProjID, (long long)stBot.i64ProjID,
                     acKind);
      i64ConvID = 0;
      i64ProjID = 0;
    }
    if (i64ConvID <= 0)
      i64ConvID = bf_smsg__db_query_i64_2(
          pstDb,
          "SELECT c.id FROM chat_conv c JOIN chat_conv_member m ON m.conv_id=c.id "
          "WHERE c.kind='dm_human' AND c.dissolved=0 AND c.proj_id=?2 AND m.bot_id=?1 "
          "ORDER BY c.updated_ms DESC LIMIT 1;",
          pstJ->i64BotID, stBot.i64ProjID);
    if (i64ConvID <= 0)
      iRc = DM_NOT_FOUND;
  }
  if (DM_OK == iRc)
  {
    if (i64ProjID <= 0)
      i64ProjID = stBot.i64ProjID;
    if ('\0' == stBot.acExecDeviceID[0])
      bf_chat__copy_str(stBot.acExecDeviceID, sizeof(stBot.acExecDeviceID), pstJ->acLocalDeviceID);
    iRc = bf_chat__db_insert_turn_row(pstDb, i64ProjID, i64ConvID, &stBot, "async_wake", 0u, 0u,
                                      i64Now, pstJ->acTurnUid, sizeof(pstJ->acTurnUid),
                                      &pstJ->stOut.i64TurnID);
  }
  if (DM_OK == iRc)
  {
    pstJ->stOut.i64ConvID = i64ConvID;
    pstJ->i64CreatedMs = i64Now;
    iRc = bf_smsg__db_insert_streaming_row(pstDb, i64ConvID, pstJ->i64BotID, pstJ->stOut.i64TurnID,
                                           0, DM_FALSE, pstJ->acLocalDeviceID, i64Now,
                                           &pstJ->stOut.i64MsgID, &pstJ->stOut.i64ConvSeq,
                                           pstJ->stOut.acMsgUID, sizeof(pstJ->stOut.acMsgUID));
  }
  return bf_smsg__db_commit_or_rb(pstDb, iRc);
}

static void bf_smsg__async_open_done(dm_in int iRc, dm_io void *pvUser)
{
  async_turn_open_job_st *pstJ = (async_turn_open_job_st *)pvUser;
  if ((DM_OK == iRc) && (pstJ->stOut.i64MsgID > 0))
  {
    bf_chat__cache_set_active_turn(pstJ->i64BotID, pstJ->stOut.i64TurnID, pstJ->stOut.i64ConvID);
    bf_chat_mailbox_mark_active(pstJ->i64BotID, NULL, pstJ->stOut.i64TurnID, pstJ->acTurnUid,
                                pstJ->stOut.i64ConvID, pstJ->acLocalDeviceID);
    bf_smsg__emit_streaming_created_push(pstJ->stOut.i64MsgID, pstJ->stOut.i64ConvID,
                                         pstJ->stOut.i64ConvSeq, pstJ->i64BotID,
                                         pstJ->stOut.i64TurnID, pstJ->acTurnUid, 0, DM_FALSE,
                                         pstJ->i64CreatedMs, pstJ->stOut.acMsgUID, 0);
  }
  if (NULL != pstJ->pfDone)
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  dm_free_tag(pstJ);
}

int bf_chat_async_turn_open(dm_in int64 i64BotID, dm_in int64 i64OriginConvIDOpt,
                            dm_in const char *pcLocalDeviceID,
                            dm_in bf_chat_async_turn_open_cb pfDone, dm_io void *pvUser)
{
  async_turn_open_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64BotID <= 0)
    return DM_INVALID;
  pstJ = (async_turn_open_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->i64BotID = i64BotID;
  pstJ->i64OriginConvIDOpt = i64OriginConvIDOpt;
  bf_chat__copy_str(pstJ->acLocalDeviceID, sizeof(pstJ->acLocalDeviceID),
                    bf_smsg__resolve_dev(pcLocalDeviceID));
  bf_chat__snap_capture(&pstJ->stSnap, i64BotID);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_smsg__async_open_db_job, bf_smsg__async_open_done, pstJ);
  if (DM_OK != iRc)
    dm_free_tag(pstJ);
  return iRc;
}

/* ======================== 3. 原位转正 / 删除 / 崩溃恢复 ======================== */

static int bf_smsg__db_relocate_boot_row(dm_in dm_db_st *pstDb,
                                         dm_in const boot_stream_item_st *pstIt,
                                         dm_in const char *pcDev, dm_in int64 i64NowMs,
                                         dm_out int64 *pi64NewIDOut)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64BotID = 0;
  int64 i64ThinkMs = 0;
  int64 i64ReplyTo = 0;
  int64 i64NewID = 0;
  int64 i64NewSeq = 0;
  char acKind[32];
  char *pcBody = NULL;
  char *pcThink = NULL;
  char *pcBlocks = NULL;
  int iRc = DM_OK;

  *pi64NewIDOut = pstIt->i64MsgID;
  bf_chat__copy_str(acKind, sizeof(acKind), "text");
  iRc = dm_db_prep(pstDb,
                   "SELECT sender_bot_id, msg_kind, body_text, thinking_text, thinking_ms, "
                   "blocks_json, reply_to_msg_id FROM chat_msg WHERE id=?1 AND status='streaming';",
                   &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstStmt, 1, pstIt->i64MsgID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    i64BotID = dm_db_col_int64(pstStmt, 0);
    bf_chat__copy_str(acKind, sizeof(acKind), dm_db_col_text(pstStmt, 1));
    pcBody = bf_chat__strdup(dm_db_col_text(pstStmt, 2));
    pcThink = bf_chat__strdup(dm_db_col_text(pstStmt, 3));
    i64ThinkMs = dm_db_col_int64(pstStmt, 4);
    pcBlocks = bf_chat__strdup(dm_db_col_text(pstStmt, 5));
    i64ReplyTo = dm_db_col_int64(pstStmt, 6);
  }
  else
  {
    dm_db_finalize(pstStmt);
    return DM_NOT_FOUND;
  }
  dm_db_finalize(pstStmt);

  iRc = bf_smsg__db_exec_i64s(pstDb, "DELETE FROM chat_msg WHERE id=?1 AND status='streaming';", 1u,
                              pstIt->i64MsgID, 0, 0);
  if (DM_OK == iRc)
  {
    bf_chat_msg_promote_in_st stRow = {
        .i64TurnID = pstIt->i64TurnID,
        .i64ConvID = pstIt->i64ConvID,
        .i64BotID = i64BotID,
        .i64ReplyToMsgID = i64ReplyTo,
        .i64ThinkingMs = i64ThinkMs,
        .i64NowMs = i64NowMs,
        .pcMsgKind = acKind,
        .pcReplyText = (NULL != pcBody) ? pcBody : "",
        .pcThinkingText = (NULL != pcThink) ? pcThink : "",
        .pcBlocksJson = (NULL != pcBlocks) ? pcBlocks : "[]",
        .pcCardJson = "{\"recovered_stream\":true}",
        .pcStatus = "interrupted",
        .pcLocalDeviceID = pcDev,
    };
    iRc = bf_smsg__db_insert_bot_msg(pstDb, &stRow, i64NowMs, &i64NewID, &i64NewSeq, NULL, 0u);
    if (DM_OK == iRc)
      *pi64NewIDOut = i64NewID;
  }
  if (NULL != pcBody)
    dm_free_tag(pcBody);
  if (NULL != pcThink)
    dm_free_tag(pcThink);
  if (NULL != pcBlocks)
    dm_free_tag(pcBlocks);
  return iRc;
}

int bf_chat__db_promote_or_insert_msg(dm_in dm_db_st *pstDb,
                                      dm_in const bf_chat_msg_promote_in_st *pstIn,
                                      dm_out int64 *pi64MsgIDOut, dm_out int64 *pi64SeqOut,
                                      dm_out char *pcUidOut, dm_in size_t uUidCap,
                                      dm_out int64 *pi64ReplacedMsgIDOut)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64MsgID = 0;
  int64 i64Seq = 0;
  char acUid[BF_CHAT_UID_CAP];
  int iRc = DM_OK;

  if (NULL != pi64ReplacedMsgIDOut)
    *pi64ReplacedMsgIDOut = 0;
  if ((NULL == pstDb) || (NULL == pstIn))
    return DM_INVALID;
  memset(acUid, 0, sizeof(acUid));

  if (DM_FALSE == bf_smsg__db_find_active(pstDb, pstIn->i64MsgID, pstIn->i64TurnID, &i64MsgID,
                                          &i64Seq, acUid, sizeof(acUid)))
    return bf_smsg__db_insert_bot_msg(pstDb, pstIn, pstIn->i64NowMs, pi64MsgIDOut, pi64SeqOut,
                                      pcUidOut, uUidCap);
  /* BF-845: status=error 且尾部空流式行已是会话末序号时直接原位转正，防 seq 空洞与重复气泡 */
  {
    bool_t bErrTail =
        ((0 == strcmp(bf_smsg__str_or(pstIn->pcStatus, ""), "error")) &&
         (i64Seq >= bf_smsg__db_query_i64(
                        pstDb, "SELECT COALESCE(MAX(conv_seq), 0) FROM chat_msg WHERE conv_id=?1;",
                        pstIn->i64ConvID)))
            ? DM_TRUE
            : DM_FALSE;
    /* BF-653 防线 2：绝不原位改写 conv_seq；若已有更新消息在其后则删旧插新保证单调递增 */
    if ((DM_FALSE == bErrTail) &&
        (DM_TRUE == bf_smsg__db_seq_needs_relocate(pstDb, pstIn->i64ConvID, pstIn->i64TurnID,
                                                   pstIn->i64ReplyToMsgID, i64Seq)))
    {
      int64 i64NewID = 0;
      int64 i64NewSeq = 0;
      char acNewUid[BF_CHAT_UID_CAP];
      memset(acNewUid, 0, sizeof(acNewUid));
      iRc = bf_smsg__db_exec_i64s(pstDb, "DELETE FROM chat_msg WHERE id=?1 AND status='streaming';",
                                  1u, i64MsgID, 0, 0);
      if (DM_OK != iRc)
        return iRc;
      iRc = bf_smsg__db_insert_bot_msg(pstDb, pstIn, pstIn->i64NowMs, &i64NewID, &i64NewSeq,
                                       acNewUid, sizeof(acNewUid));
      if (DM_OK == iRc)
      {
        bf_dfx_ctx_st stDfx;
        memset(&stDfx, 0, sizeof(stDfx));
        stDfx.pcOp = "STREAM_RELOCATE";
        stDfx.i64ConvID = pstIn->i64ConvID;
        stDfx.i64BotID = pstIn->i64BotID;
        stDfx.i64TurnID = pstIn->i64TurnID;
        BF_DFX_WARN_RL(&g_stSmsgRelocRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                       "old_msg=%lld new_msg=%lld", (long long)i64MsgID, (long long)i64NewID);
        if (NULL != pi64ReplacedMsgIDOut)
          *pi64ReplacedMsgIDOut = i64MsgID;
        bf_smsg__assign_out(i64NewID, i64NewSeq, acNewUid, pi64MsgIDOut, pi64SeqOut, pcUidOut,
                            uUidCap);
      }
      return iRc;
    }
  }
  {
    char acTurnUid[128] = "";
    bf_smsg__db_lookup_turn_uid(pstDb, pstIn->i64TurnID, acTurnUid, sizeof(acTurnUid));
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_msg SET msg_kind=?1, body_text=?2, card_json=?3, "
                     "reply_to_msg_id=?4, status=?5, updated_ms=?6, thinking_text=?7, "
                     "thinking_ms=?8, blocks_json=?9, finished_at_ms=?6, "
                     "turn_uid=CASE WHEN turn_uid='' THEN ?11 ELSE turn_uid END WHERE id=?10;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, bf_smsg__str_or(pstIn->pcMsgKind, "text"), -1);
      (void)dm_db_bind_text(pstStmt, 2, (NULL != pstIn->pcReplyText) ? pstIn->pcReplyText : "", -1);
      (void)dm_db_bind_text(pstStmt, 3, bf_smsg__str_or(pstIn->pcCardJson, "{}"), -1);
      (void)dm_db_bind_int64(pstStmt, 4, pstIn->i64ReplyToMsgID);
      (void)dm_db_bind_text(pstStmt, 5, bf_smsg__str_or(pstIn->pcStatus, "done"), -1);
      (void)dm_db_bind_int64(pstStmt, 6, pstIn->i64NowMs);
      (void)dm_db_bind_text(pstStmt, 7,
                            (NULL != pstIn->pcThinkingText) ? pstIn->pcThinkingText : "", -1);
      (void)dm_db_bind_int64(pstStmt, 8, (pstIn->i64ThinkingMs > 0) ? pstIn->i64ThinkingMs : 0);
      (void)dm_db_bind_text(pstStmt, 9, bf_smsg__str_or(pstIn->pcBlocksJson, "[]"), -1);
      (void)dm_db_bind_int64(pstStmt, 10, i64MsgID);
      (void)dm_db_bind_text(pstStmt, 11, acTurnUid, -1);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  if (DM_OK == iRc)
    iRc = bf_smsg__db_bump_conv(pstDb, pstIn->i64ConvID, i64Seq, pstIn->i64NowMs);
  if (DM_OK == iRc)
    bf_smsg__assign_out(i64MsgID, i64Seq, acUid, pi64MsgIDOut, pi64SeqOut, pcUidOut, uUidCap);
  return iRc;
}

void bf_chat__db_delete_turn_streaming_msg(dm_in dm_db_st *pstDb, dm_in int64 i64TurnID,
                                           dm_out int64 *pi64DeletedMsgIDOut)
{
  int64 i64DelID = 0, i64DelSeq = 0;

  if (NULL != pi64DeletedMsgIDOut)
    *pi64DeletedMsgIDOut = 0;
  if ((NULL == pstDb) || (i64TurnID <= 0))
    return;
  (void)bf_smsg__db_find_active(pstDb, 0, i64TurnID, &i64DelID, &i64DelSeq, NULL, 0u);
  (void)bf_smsg__db_exec_i64s(
      pstDb, "DELETE FROM chat_msg WHERE turn_id=?1 AND status='streaming';", 1u, i64TurnID, 0, 0);
  if (i64DelID > 0)
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "STREAM_MSG_DELETE_SEQ", .i64TurnID = i64TurnID}),
                "msg_id=%lld seq=%lld", (long long)i64DelID, (long long)i64DelSeq);
  if (NULL != pi64DeletedMsgIDOut)
    *pi64DeletedMsgIDOut = i64DelID;
}

void bf_chat__db_recover_streaming_on_boot(dm_in dm_db_st *pstDb, dm_in const char *pcDev,
                                           dm_in int64 i64NowMs)
{
  boot_stream_item_st astItems[64];
  uint32 u32Cnt = 0u;
  uint32 u32Deleted = 0u;
  uint32 u32I = 0u;
  dm_stmt_st *pstStmt = NULL;

  if ((NULL == pstDb) || (NULL == pcDev))
    return;
  /* 先单次批量清理空白占位，再逐条顺延回填非空内容（含已迁入本机的跨机残留） */
  if (DM_OK == dm_db_prep(pstDb,
                          "DELETE FROM chat_msg WHERE id IN ("
                          "SELECT m.id FROM chat_msg m LEFT JOIN chat_turn t ON t.id = m.turn_id "
                          "LEFT JOIN chat_bot b ON b.id = COALESCE(NULLIF(t.bot_id, 0), "
                          "  m.sender_bot_id) "
                          "WHERE m.status = 'streaming' AND m.body_text = '' "
                          "  AND m.thinking_text = '' AND (m.blocks_json = '' OR "
                          "  m.blocks_json = '[]') AND (t.exec_device_id=?1 OR "
                          "  t.exec_device_id='' OR t.exec_device_id='local' OR "
                          "  b.exec_device_id=?1 OR b.exec_device_id='' OR "
                          "  b.exec_device_id='local' OR t.id IS NULL));",
                          &pstStmt))
  {
    (void)dm_db_bind_text(pstStmt, 1, pcDev, -1);
    if (DM_OK == dm_db_step(pstStmt))
      u32Deleted = (dm_db_changes(pstDb) > 0) ? (uint32)dm_db_changes(pstDb) : 0u;
    dm_db_finalize(pstStmt);
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT m.turn_id, m.conv_id, m.id, m.conv_seq FROM chat_msg m "
                          "LEFT JOIN chat_turn t ON t.id = m.turn_id "
                          "LEFT JOIN chat_bot b ON b.id = COALESCE(NULLIF(t.bot_id, 0), "
                          "  m.sender_bot_id) "
                          "WHERE m.status = 'streaming' "
                          "  AND (t.exec_device_id=?1 OR t.exec_device_id='' OR "
                          "       t.exec_device_id='local' OR b.exec_device_id=?1 OR "
                          "       b.exec_device_id='' OR b.exec_device_id='local' OR "
                          "       t.id IS NULL) "
                          "ORDER BY m.id ASC LIMIT 64;",
                          &pstStmt))
  {
    (void)dm_db_bind_text(pstStmt, 1, pcDev, -1);
    while ((DM_DB_ROW == dm_db_step(pstStmt)) && (u32Cnt < 64u))
    {
      astItems[u32Cnt].i64TurnID = dm_db_col_int64(pstStmt, 0);
      astItems[u32Cnt].i64ConvID = dm_db_col_int64(pstStmt, 1);
      astItems[u32Cnt].i64MsgID = dm_db_col_int64(pstStmt, 2);
      astItems[u32Cnt].i64Seq = dm_db_col_int64(pstStmt, 3);
      u32Cnt++;
    }
    dm_db_finalize(pstStmt);
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    int64 i64FinalMsgID = astItems[u32I].i64MsgID;
    if (DM_TRUE == bf_smsg__db_seq_needs_relocate(pstDb, astItems[u32I].i64ConvID,
                                                  astItems[u32I].i64TurnID, 0,
                                                  astItems[u32I].i64Seq))
    {
      (void)bf_smsg__db_relocate_boot_row(pstDb, &astItems[u32I], pcDev, i64NowMs, &i64FinalMsgID);
    }
    else
    {
      (void)bf_smsg__db_exec_i64s(pstDb,
                                  "UPDATE chat_msg SET status='interrupted', "
                                  "card_json='{\"recovered_stream\":true}', "
                                  "finished_at_ms=?1, updated_ms=?1 WHERE id=?2;",
                                  2u, i64NowMs, astItems[u32I].i64MsgID, 0);
      (void)bf_smsg__db_bump_conv(pstDb, astItems[u32I].i64ConvID, astItems[u32I].i64Seq, i64NowMs);
    }
    if (astItems[u32I].i64TurnID > 0)
      (void)bf_smsg__db_exec_i64s(
          pstDb,
          "UPDATE chat_turn SET reply_msg_id=?1 WHERE id=?2 AND (reply_msg_id=0 OR "
          "reply_msg_id=?3);",
          3u, i64FinalMsgID, astItems[u32I].i64TurnID, astItems[u32I].i64MsgID);
  }
  if ((u32Cnt + u32Deleted) > 0u)
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "STREAM_MSG_RECOVER"}), "count=%u device=%s",
                (unsigned)(u32Cnt + u32Deleted), pcDev);
}

/* ======================== 4. 周期 Checkpoint 与停机冲刷 ======================== */

static void bf_smsg__free_ckpt_job(dm_io stream_ckpt_job_st *pstJ)
{
  if (NULL == pstJ)
    return;
  if (NULL != pstJ->pcReplyText)
    dm_free_tag(pstJ->pcReplyText);
  if (NULL != pstJ->pcThinkingText)
    dm_free_tag(pstJ->pcThinkingText);
  if (NULL != pstJ->pcBlocksJson)
    dm_free_tag(pstJ->pcBlocksJson);
  dm_free_tag(pstJ);
}

static int bf_smsg__ckpt_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  stream_ckpt_job_st *pstJ = (stream_ckpt_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int64 i64TargetID = 0;
  int64 i64Now = bf_now_utc_ms();
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
    return iRc;
  if (bf_smsg__db_query_i64(pstDb,
                            "SELECT 1 FROM chat_turn WHERE id=?1 "
                            "AND status IN ('queued','starting','running','streaming') LIMIT 1;",
                            pstJ->i64TurnID) <= 0)
  {
    dm_db_rollback(pstDb);
    return DM_OK;
  }
  /* 仅原位 UPDATE WHERE id=? AND status='streaming'，绝不 INSERT 第二行，绝不触发 M3 sync */
  if (DM_TRUE ==
      bf_smsg__db_find_active(pstDb, pstJ->i64MsgID, pstJ->i64TurnID, &i64TargetID, NULL, NULL, 0u))
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_msg SET body_text=?1, thinking_text=?2, thinking_ms=?3, "
                     "blocks_json=?4, updated_ms=?5 WHERE id=?6 AND status='streaming';",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->pcReplyText, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->pcThinkingText, -1);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64ThinkingMs);
      (void)dm_db_bind_text(pstStmt, 4, pstJ->pcBlocksJson, -1);
      (void)dm_db_bind_int64(pstStmt, 5, i64Now);
      (void)dm_db_bind_int64(pstStmt, 6, i64TargetID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  return bf_smsg__db_commit_or_rb(pstDb, iRc);
}

static int bf_smsg__shutdown_flush_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  stream_ckpt_job_st *pstJ = (stream_ckpt_job_st *)pvUser;
  int64 i64MsgID = 0;
  int64 i64Now = bf_now_utc_ms();
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
    return iRc;
  if (DM_TRUE ==
      bf_chat__stream_has_payload(pstJ->pcReplyText, pstJ->pcThinkingText, pstJ->pcBlocksJson))
  {
    bf_chat_msg_promote_in_st stP = {
        .i64MsgID = pstJ->i64MsgID,
        .i64TurnID = pstJ->i64TurnID,
        .i64ConvID = pstJ->i64ConvID,
        .i64BotID = pstJ->i64BotID,
        .i64ThinkingMs = pstJ->i64ThinkingMs,
        .i64NowMs = i64Now,
        .pcMsgKind = "text",
        .pcReplyText = pstJ->pcReplyText,
        .pcThinkingText = pstJ->pcThinkingText,
        .pcBlocksJson = pstJ->pcBlocksJson,
        .pcCardJson = "{\"shutdown_flushed\":true}",
        .pcStatus = "interrupted",
        .pcLocalDeviceID = pstJ->acLocalDeviceID,
    };
    iRc = bf_chat__db_promote_or_insert_msg(pstDb, &stP, &i64MsgID, NULL, NULL, 0u, NULL);
  }
  else
  {
    bf_chat__db_delete_turn_streaming_msg(pstDb, pstJ->i64TurnID, NULL);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_smsg__db_exec_i64s(
        pstDb,
        "UPDATE chat_turn SET status='interrupted', "
        "reply_msg_id=CASE WHEN ?1 > 0 THEN ?1 ELSE reply_msg_id END, "
        "finished_ms=?2, error_msg='core shutdown before turn finished' "
        "WHERE id=?3 AND status IN ('queued','starting','running','streaming');",
        3u, i64MsgID, i64Now, pstJ->i64TurnID);
  }
  return bf_smsg__db_commit_or_rb(pstDb, iRc);
}

static void bf_smsg__ckpt_done(dm_in int iRc, dm_io void *pvUser)
{
  stream_ckpt_job_st *pstJ = (stream_ckpt_job_st *)pvUser;
  if (NULL == pstJ)
    return;
  if ((DM_FALSE == pstJ->bShutdownFlush) && (NULL != pstJ->pfDone))
    pstJ->pfDone(iRc, pstJ->pvUser);
  bf_smsg__free_ckpt_job(pstJ);
}

static int bf_smsg__submit_ckpt(dm_in int64 i64MsgID, dm_in const bf_chat_turn_draft_in_st *pstIn,
                                dm_in bool_t bShutdown, dm_in bf_chat_rc_cb pfDone,
                                dm_io void *pvUser)
{
  stream_ckpt_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pstIn) || (pstIn->i64TurnID <= 0) || (pstIn->i64ConvID <= 0) ||
      (pstIn->i64BotID <= 0))
    return DM_INVALID;
  pstJ = (stream_ckpt_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->i64MsgID = i64MsgID;
  pstJ->i64TurnID = pstIn->i64TurnID;
  pstJ->i64ConvID = pstIn->i64ConvID;
  pstJ->i64BotID = pstIn->i64BotID;
  pstJ->i64ThinkingMs = (pstIn->i64ThinkingMs > 0) ? pstIn->i64ThinkingMs : 0;
  pstJ->bShutdownFlush = bShutdown;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  bf_chat__copy_str(pstJ->acLocalDeviceID, sizeof(pstJ->acLocalDeviceID),
                    bf_smsg__resolve_dev(NULL));
  pstJ->pcReplyText = bf_chat__strdup((NULL != pstIn->pcReplyText) ? pstIn->pcReplyText : "");
  pstJ->pcThinkingText =
      bf_chat__strdup((NULL != pstIn->pcThinkingText) ? pstIn->pcThinkingText : "");
  pstJ->pcBlocksJson = bf_chat__strdup((NULL != pstIn->pcBlocksJson) ? pstIn->pcBlocksJson : "[]");
  if ((NULL == pstJ->pcReplyText) || (NULL == pstJ->pcThinkingText) || (NULL == pstJ->pcBlocksJson))
  {
    bf_smsg__free_ckpt_job(pstJ);
    return DM_ALLOC;
  }
  iRc = dm_db_submit(bShutdown ? bf_smsg__shutdown_flush_db_job : bf_smsg__ckpt_db_job,
                     bf_smsg__ckpt_done, pstJ);
  if (DM_OK != iRc)
    bf_smsg__free_ckpt_job(pstJ);
  return iRc;
}

int bf_chat_turn_stream_checkpoint(dm_in int64 i64MsgID,
                                   dm_in const bf_chat_turn_draft_in_st *pstIn,
                                   dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser)
{
  if ((NULL == pstIn) ||
      (DM_FALSE ==
       bf_chat__stream_has_payload(pstIn->pcReplyText, pstIn->pcThinkingText, pstIn->pcBlocksJson)))
    return DM_INVALID;
  return bf_smsg__submit_ckpt(i64MsgID, pstIn, DM_FALSE, pfDone, pvUser);
}

int bf_chat_turn_shutdown_flush(dm_in int64 i64MsgID, dm_in const bf_chat_turn_draft_in_st *pstIn)
{
  return bf_smsg__submit_ckpt(i64MsgID, pstIn, DM_TRUE, NULL, NULL);
}

static int bf_smsg__discard_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  stream_discard_job_st *pstJ = (stream_discard_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int64 i64TargetID = 0;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
    return iRc;
  bf_smsg__db_lookup_turn_uid(pstDb, pstJ->i64TurnID, pstJ->acTurnUid, sizeof(pstJ->acTurnUid));
  if (pstJ->i64MsgIDOpt > 0)
  {
    if (DM_OK == dm_db_prep(pstDb,
                            "SELECT id FROM chat_msg WHERE id=?1 AND turn_id=?2 "
                            "AND status='streaming' AND body_text='' AND thinking_text='' "
                            "AND (blocks_json='' OR blocks_json='[]') LIMIT 1;",
                            &pstStmt))
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64MsgIDOpt);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64TurnID);
      if (DM_DB_ROW == dm_db_step(pstStmt))
        i64TargetID = dm_db_col_int64(pstStmt, 0);
      dm_db_finalize(pstStmt);
    }
  }
  else if (pstJ->i64TurnID > 0)
  {
    if (DM_OK == dm_db_prep(pstDb,
                            "SELECT id FROM chat_msg WHERE turn_id=?1 "
                            "AND status='streaming' AND body_text='' AND thinking_text='' "
                            "AND (blocks_json='' OR blocks_json='[]') ORDER BY id DESC LIMIT 1;",
                            &pstStmt))
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64TurnID);
      if (DM_DB_ROW == dm_db_step(pstStmt))
        i64TargetID = dm_db_col_int64(pstStmt, 0);
      dm_db_finalize(pstStmt);
    }
  }
  if (i64TargetID > 0)
  {
    iRc = bf_smsg__db_exec_i64s(pstDb,
                                "DELETE FROM chat_msg WHERE id=?1 AND status='streaming' "
                                "AND body_text='' AND thinking_text='' "
                                "AND (blocks_json='' OR blocks_json='[]');",
                                1u, i64TargetID, 0, 0);
    if ((DM_OK == iRc) && (dm_db_changes(pstDb) > 0))
    {
      pstJ->bDeleted = DM_TRUE;
      pstJ->i64DeletedID = i64TargetID;
    }
  }
  return bf_smsg__db_commit_or_rb(pstDb, iRc);
}

static void bf_smsg__discard_done(dm_in int iRc, dm_io void *pvUser)
{
  stream_discard_job_st *pstJ = (stream_discard_job_st *)pvUser;
  if (NULL == pstJ)
    return;
  if ((DM_OK == iRc) && (DM_TRUE == pstJ->bDeleted) && (pstJ->i64DeletedID > 0))
  {
    char acDel[224];
    (void)snprintf(acDel, sizeof(acDel),
                   "{\"event\":\"msg_deleted\",\"kind\":\"msg_deleted\",\"id\":%lld,"
                   "\"msg_id\":%lld,\"conv_id\":%lld,\"turn_id\":%lld}",
                   (long long)pstJ->i64DeletedID, (long long)pstJ->i64DeletedID,
                   (long long)pstJ->i64ConvID, (long long)pstJ->i64TurnID);
    bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "msg.deleted", acDel);
    if (DM_TRUE == pstJ->bEmitSegmentReset)
    {
      char acReset[512];
      (void)snprintf(
          acReset, sizeof(acReset),
          "{\"event\":\"turn_snapshot\",\"reason\":\"segment_reset\",\"phase\":\"thinking\","
          "\"conv_id\":%lld,\"bot_id\":%lld,\"turn_id\":%lld,\"turn_uid\":\"%s\","
          "\"flushed_msg_id\":%lld,\"flushed_kind\":\"empty_discarded\",\"next_msg_id\":0,"
          "\"next_conv_seq\":0,\"server_now_ms\":%lld}",
          (long long)pstJ->i64ConvID, (long long)pstJ->i64BotID, (long long)pstJ->i64TurnID,
          pstJ->acTurnUid, (long long)pstJ->i64DeletedID, (long long)bf_now_utc_ms());
      bf_chat__emit_push(BF_CHAT_TOPIC_TURN_STREAM, "turn_snapshot", acReset);
    }
  }
  dm_free_tag(pstJ);
}

int bf_chat_turn_discard_streaming_msg(dm_in int64 i64TurnID, dm_in int64 i64ConvID,
                                       dm_in int64 i64BotID, dm_in int64 i64MsgIDOpt,
                                       dm_in bool_t bEmitSegmentReset)
{
  stream_discard_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64TurnID <= 0) && (i64MsgIDOpt <= 0))
    return DM_INVALID;
  pstJ = (stream_discard_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->i64TurnID = i64TurnID;
  pstJ->i64ConvID = i64ConvID;
  pstJ->i64BotID = i64BotID;
  pstJ->i64MsgIDOpt = i64MsgIDOpt;
  pstJ->bEmitSegmentReset = bEmitSegmentReset;
  iRc = dm_db_submit(bf_smsg__discard_db_job, bf_smsg__discard_done, pstJ);
  if (DM_OK != iRc)
    dm_free_tag(pstJ);
  return iRc;
}

/* ======================== 5. BF-681 上轮尾字吸收回写前段气泡 ======================== */

static bool_t bf_smsg__is_ascii_ws(dm_in char cCh)
{
  return ((' ' == cCh) || ('\t' == cCh) || ('\r' == cCh) || ('\n' == cCh)) ? DM_TRUE : DM_FALSE;
}

static void bf_smsg__free_append_tail_job(dm_io stream_append_tail_job_st *pstJ)
{
  if (NULL == pstJ)
    return;
  if (NULL != pstJ->pcTailText)
    dm_free_tag(pstJ->pcTailText);
  if (NULL != pstJ->pcNewBody)
    dm_free_tag(pstJ->pcNewBody);
  if (NULL != pstJ->pcThinkingText)
    dm_free_tag(pstJ->pcThinkingText);
  if (NULL != pstJ->pcNewBlocksJson)
    dm_free_tag(pstJ->pcNewBlocksJson);
  if (NULL != pstJ->pcCardJson)
    dm_free_tag(pstJ->pcCardJson);
  dm_free_tag(pstJ);
}

static int bf_smsg__build_appended_blocks_json(dm_in const char *pcOldBlocks,
                                               dm_in const char *pcTailText,
                                               dm_out char **ppcNormOut)
{
  bf_chat_strbuf_st stSb;
  const char *pcS = (NULL != pcOldBlocks) ? pcOldBlocks : "";
  const char *pcE = pcS + strlen(pcS);
  bool_t bHasInnerElem = DM_FALSE;
  int iRc = DM_OK;

  *ppcNormOut = NULL;
  while ((pcS < pcE) && (DM_TRUE == bf_smsg__is_ascii_ws(*pcS)))
    pcS++;
  while ((pcE > pcS) && (DM_TRUE == bf_smsg__is_ascii_ws(*(pcE - 1))))
    pcE--;
  if (((pcE - pcS) >= 2) && ('[' == *pcS) && (']' == *(pcE - 1)))
  {
    const char *pcP = pcS + 1;
    while (pcP < (pcE - 1))
    {
      if (DM_FALSE == bf_smsg__is_ascii_ws(*pcP))
      {
        bHasInnerElem = DM_TRUE;
        break;
      }
      pcP++;
    }
  }
  bf_chat__sb_init(&stSb);
  if (DM_TRUE == bHasInnerElem)
  {
    iRc = bf_chat__sb_append(&stSb, pcS, (size_t)((pcE - 1) - pcS));
    if (DM_OK == iRc)
      iRc = bf_chat__sb_append_cstr(&stSb, ",{\"seq\":0,\"kind\":\"text\",\"text\":\"");
  }
  else
  {
    iRc = bf_chat__sb_append_cstr(&stSb, "[{\"seq\":0,\"kind\":\"text\",\"text\":\"");
  }
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_json_escaped(&stSb, (NULL != pcTailText) ? pcTailText : "");
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_cstr(&stSb, "\"}]");
  if (DM_OK == iRc)
    iRc = bf_chat_timeline_normalize_blocks(stSb.pcBuf, ppcNormOut);
  bf_chat__sb_free(&stSb);
  return iRc;
}

static int bf_smsg__append_tail_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  stream_append_tail_job_st *pstJ = (stream_append_tail_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  char *pcOldBody = NULL;
  char *pcOldBlocks = NULL;
  bf_chat_strbuf_st stBodySb;
  int64 i64Now = bf_now_utc_ms();
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
    return iRc;
  iRc = dm_db_prep(pstDb,
                   "SELECT conv_id, conv_seq, sender_bot_id, reply_to_msg_id, created_ms, "
                   "finished_at_ms, thinking_ms, msg_uid, turn_uid, body_text, thinking_text, "
                   "blocks_json, card_json FROM chat_msg "
                   "WHERE id=?1 AND turn_id=?2 AND sender_type='bot' AND msg_kind='text' "
                   "AND status='done' LIMIT 1;",
                   &pstStmt);
  if (DM_OK != iRc)
    return bf_smsg__db_commit_or_rb(pstDb, iRc);
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64MsgID);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64TurnID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    pstJ->i64DbConvID = dm_db_col_int64(pstStmt, 0);
    pstJ->i64ConvSeq = dm_db_col_int64(pstStmt, 1);
    pstJ->i64SenderBotID = dm_db_col_int64(pstStmt, 2);
    pstJ->i64ReplyToMsgID = dm_db_col_int64(pstStmt, 3);
    pstJ->i64CreatedMs = dm_db_col_int64(pstStmt, 4);
    pstJ->i64FinishedAtMs = dm_db_col_int64(pstStmt, 5);
    pstJ->i64ThinkingMs = dm_db_col_int64(pstStmt, 6);
    bf_chat__copy_str(pstJ->acMsgUid, sizeof(pstJ->acMsgUid), dm_db_col_text(pstStmt, 7));
    bf_chat__copy_str(pstJ->acTurnUid, sizeof(pstJ->acTurnUid), dm_db_col_text(pstStmt, 8));
    pcOldBody = bf_chat__strdup(dm_db_col_text(pstStmt, 9));
    pstJ->pcThinkingText = bf_chat__strdup(dm_db_col_text(pstStmt, 10));
    pcOldBlocks = bf_chat__strdup(dm_db_col_text(pstStmt, 11));
    pstJ->pcCardJson = bf_chat__strdup(bf_smsg__str_or(dm_db_col_text(pstStmt, 12), "{}"));
  }
  else
  {
    iRc = DM_NOT_FOUND;
  }
  dm_db_finalize(pstStmt);
  if (DM_OK != iRc)
    return bf_smsg__db_commit_or_rb(pstDb, iRc);
  if ((NULL == pcOldBody) || (NULL == pstJ->pcThinkingText) || (NULL == pcOldBlocks) ||
      (NULL == pstJ->pcCardJson))
  {
    if (NULL != pcOldBody)
      dm_free_tag(pcOldBody);
    if (NULL != pcOldBlocks)
      dm_free_tag(pcOldBlocks);
    return bf_smsg__db_commit_or_rb(pstDb, DM_ALLOC);
  }
  if ('\0' == pstJ->acTurnUid[0])
    bf_smsg__db_lookup_turn_uid(pstDb, pstJ->i64TurnID, pstJ->acTurnUid, sizeof(pstJ->acTurnUid));

  bf_chat__sb_init(&stBodySb);
  iRc = bf_chat__sb_append_cstr(&stBodySb, pcOldBody);
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_cstr(&stBodySb, pstJ->pcTailText);
  if (DM_OK == iRc)
  {
    pstJ->pcNewBody = stBodySb.pcBuf;
    stBodySb.pcBuf = NULL;
  }
  bf_chat__sb_free(&stBodySb);
  if (DM_OK == iRc)
    iRc =
        bf_smsg__build_appended_blocks_json(pcOldBlocks, pstJ->pcTailText, &pstJ->pcNewBlocksJson);
  dm_free_tag(pcOldBody);
  dm_free_tag(pcOldBlocks);

  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_msg SET body_text=?1, blocks_json=?2, updated_ms=?3 "
                     "WHERE id=?4;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->pcNewBody, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->pcNewBlocksJson, -1);
      (void)dm_db_bind_int64(pstStmt, 3, i64Now);
      (void)dm_db_bind_int64(pstStmt, 4, pstJ->i64MsgID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  return bf_smsg__db_commit_or_rb(pstDb, iRc);
}

static void bf_smsg__append_tail_done(dm_in int iRc, dm_io void *pvUser)
{
  stream_append_tail_job_st *pstJ = (stream_append_tail_job_st *)pvUser;
  if (NULL == pstJ)
    return;
  if ((DM_OK == iRc) && ('\0' != pstJ->acMsgUid[0]))
  {
    bf_chat_strbuf_st stSb;
    char acHead[448];
    int64 i64ConvID = (pstJ->i64DbConvID > 0) ? pstJ->i64DbConvID : pstJ->i64ConvID;
    int64 i64BotID = (pstJ->i64SenderBotID > 0) ? pstJ->i64SenderBotID : pstJ->i64BotID;

    bf_chat__notify_sync_change("msg", pstJ->acMsgUid, NULL);
    bf_chat__sb_init(&stSb);
    (void)snprintf(
        acHead, sizeof(acHead),
        "{\"event\":\"msg_updated\",\"kind\":\"msg_updated\",\"id\":%lld,\"msg_id\":%lld,"
        "\"conv_id\":%lld,\"conv_seq\":%lld,\"sender_type\":\"bot\",\"sender_bot_id\":%lld,"
        "\"msg_kind\":\"text\",\"queue_state\":\"SENT\",\"reply_to_msg_id\":%lld,"
        "\"turn_id\":%lld,\"created_ms\":%lld,\"finished_at_ms\":%lld,\"thinking_ms\":%lld,"
        "\"status\":\"done\",\"msg_uid\":\"",
        (long long)pstJ->i64MsgID, (long long)pstJ->i64MsgID, (long long)i64ConvID,
        (long long)pstJ->i64ConvSeq, (long long)i64BotID, (long long)pstJ->i64ReplyToMsgID,
        (long long)pstJ->i64TurnID, (long long)pstJ->i64CreatedMs, (long long)pstJ->i64FinishedAtMs,
        (long long)pstJ->i64ThinkingMs);
    if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acHead)) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acMsgUid)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"turn_uid\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acTurnUid)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"body_text\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, (NULL != pstJ->pcNewBody) ? pstJ->pcNewBody
                                                                                   : "")) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"thinking\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(
                      &stSb, (NULL != pstJ->pcThinkingText) ? pstJ->pcThinkingText : "")) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"blocks_json\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(
                      &stSb, (NULL != pstJ->pcNewBlocksJson) ? pstJ->pcNewBlocksJson : "[]")) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"card_json\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(
                      &stSb, (NULL != pstJ->pcCardJson) ? pstJ->pcCardJson : "{}")) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"attachments_json\":\"[]\"}")))
    {
      bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "msg.updated", stSb.pcBuf);
    }
    bf_chat__sb_free(&stSb);
  }
  bf_smsg__free_append_tail_job(pstJ);
}

int bf_chat_msg_append_tail_text(dm_in int64 i64MsgID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                 dm_in int64 i64TurnID, dm_in const char *pcTailText)
{
  stream_append_tail_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64MsgID <= 0) || (i64ConvID <= 0) || (i64BotID <= 0) || (i64TurnID <= 0) ||
      (NULL == pcTailText) || ('\0' == pcTailText[0]))
    return DM_INVALID;
  pstJ = (stream_append_tail_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->i64MsgID = i64MsgID;
  pstJ->i64ConvID = i64ConvID;
  pstJ->i64BotID = i64BotID;
  pstJ->i64TurnID = i64TurnID;
  pstJ->pcTailText = bf_chat__strdup(pcTailText);
  if (NULL == pstJ->pcTailText)
  {
    bf_smsg__free_append_tail_job(pstJ);
    return DM_ALLOC;
  }
  iRc = dm_db_submit(bf_smsg__append_tail_db_job, bf_smsg__append_tail_done, pstJ);
  if (DM_OK != iRc)
    bf_smsg__free_append_tail_job(pstJ);
  return iRc;
}
