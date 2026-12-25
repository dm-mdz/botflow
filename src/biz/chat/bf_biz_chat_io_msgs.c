/**
 ******************************************************************************
 * @file    bf_biz_chat_io_msgs.c
 * @brief   B2 对话数据导入流式消息扫描、消息落库与记忆导入子模块。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.io"

#include "bf_biz_chat_io_priv.h"

#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

static size_t bf_cio__scan_skip_ws(dm_in const char *pc, dm_in size_t uLen, dm_in size_t uPos)
{
  while ((uPos < uLen) &&
         ((' ' == pc[uPos]) || ('\t' == pc[uPos]) || ('\r' == pc[uPos]) || ('\n' == pc[uPos])))
    uPos++;
  return uPos;
}

static size_t bf_cio__scan_skip_str(dm_in const char *pc, dm_in size_t uLen, dm_in size_t uPos)
{
  if ((uPos >= uLen) || ('"' != pc[uPos]))
    return uPos;
  uPos++;
  while (uPos < uLen)
  {
    if ('\\' == pc[uPos])
    {
      uPos += ((uPos + 1u) < uLen) ? 2u : 1u;
      continue;
    }
    if ('"' == pc[uPos])
      return uPos + 1u;
    uPos++;
  }
  return uLen;
}

static size_t bf_cio__scan_skip_val(dm_in const char *pc, dm_in size_t uLen, dm_in size_t uPos)
{
  uPos = bf_cio__scan_skip_ws(pc, uLen, uPos);
  if (uPos >= uLen)
    return uLen;
  if ('"' == pc[uPos])
    return bf_cio__scan_skip_str(pc, uLen, uPos);
  if (('{' == pc[uPos]) || ('[' == pc[uPos]))
  {
    size_t uDepth = 1u;
    uPos++;
    while ((uPos < uLen) && (uDepth > 0u))
    {
      if ('"' == pc[uPos])
      {
        uPos = bf_cio__scan_skip_str(pc, uLen, uPos);
        continue;
      }
      if (('{' == pc[uPos]) || ('[' == pc[uPos]))
        uDepth++;
      else if (('}' == pc[uPos]) || (']' == pc[uPos]))
        uDepth--;
      uPos++;
    }
    return uPos;
  }
  while ((uPos < uLen) && (',' != pc[uPos]) && ('}' != pc[uPos]) && (']' != pc[uPos]) &&
         (' ' != pc[uPos]) && ('\t' != pc[uPos]) && ('\r' != pc[uPos]) && ('\n' != pc[uPos]))
    uPos++;
  return uPos;
}

static bool_t bf_cio__scan_find_key(dm_in const char *pc, dm_in size_t uLen, dm_in size_t uObjPos,
                                    dm_in const char *pcKey, dm_out size_t *puValPos)
{
  size_t uPos = bf_cio__scan_skip_ws(pc, uLen, uObjPos);
  size_t uKeyLen = strlen(pcKey);

  if ((uPos >= uLen) || ('{' != pc[uPos]))
    return DM_FALSE;
  uPos++;
  while (uPos < uLen)
  {
    size_t uKeyStart = 0u;
    size_t uKeyEnd = 0u;
    bool_t bMatch = DM_FALSE;

    uPos = bf_cio__scan_skip_ws(pc, uLen, uPos);
    if ((uPos >= uLen) || ('}' == pc[uPos]))
      break;
    if (',' == pc[uPos])
    {
      uPos++;
      continue;
    }
    if ('"' != pc[uPos])
      break;
    uKeyStart = uPos + 1u;
    uKeyEnd = bf_cio__scan_skip_str(pc, uLen, uPos);
    if ((uKeyEnd > uKeyStart) && ((uKeyEnd - 1u - uKeyStart) == uKeyLen) &&
        (0 == memcmp(pc + uKeyStart, pcKey, uKeyLen)))
      bMatch = DM_TRUE;
    uPos = bf_cio__scan_skip_ws(pc, uLen, uKeyEnd);
    if ((uPos >= uLen) || (':' != pc[uPos]))
      break;
    uPos = bf_cio__scan_skip_ws(pc, uLen, uPos + 1u);
    if (DM_TRUE == bMatch)
    {
      *puValPos = uPos;
      return DM_TRUE;
    }
    uPos = bf_cio__scan_skip_val(pc, uLen, uPos);
  }
  return DM_FALSE;
}

static bool_t bf_cio__scan_msgs_array_span(dm_in const char *pc, dm_in size_t uLen,
                                           dm_in const char *pcBase, dm_out size_t *puStart,
                                           dm_out size_t *puEnd)
{
  size_t uObjPos = 0u;
  size_t uArrPos = 0u;
  size_t uArrEnd = 0u;

  if ((NULL != pcBase) && (0 == strcmp(pcBase, "/extra")))
  {
    if (DM_FALSE == bf_cio__scan_find_key(pc, uLen, 0u, "extra", &uObjPos))
      return DM_FALSE;
  }
  if (DM_FALSE == bf_cio__scan_find_key(pc, uLen, uObjPos, "msgs", &uArrPos))
    return DM_FALSE;
  uArrPos = bf_cio__scan_skip_ws(pc, uLen, uArrPos);
  if ((uArrPos >= uLen) || ('[' != pc[uArrPos]))
    return DM_FALSE;
  uArrEnd = bf_cio__scan_skip_val(pc, uLen, uArrPos);
  if ((uArrEnd <= (uArrPos + 1u)) || (']' != pc[uArrEnd - 1u]))
    return DM_FALSE;
  *puStart = uArrPos + 1u;
  *puEnd = uArrEnd - 1u;
  return DM_TRUE;
}

static int64 bf_cio__db_alloc_msg_seq(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                      dm_in int64 i64WantSeq)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64Seq = 0;

  if ((i64WantSeq > 0) &&
      (DM_OK ==
       dm_db_prep(pstDb, "SELECT 1 FROM chat_msg WHERE conv_id=?1 AND conv_seq=?2;", &pstStmt)))
  {
    bool_t bTaken = DM_FALSE;
    (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
    (void)dm_db_bind_int64(pstStmt, 2, i64WantSeq);
    bTaken = (DM_DB_ROW == dm_db_step(pstStmt)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
    if (DM_FALSE == bTaken)
      return i64WantSeq;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT COALESCE(MAX(conv_seq), 0) FROM chat_msg WHERE conv_id=?1;",
                          &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
      i64Seq = dm_db_col_int64(pstStmt, 0) + 1;
    dm_db_finalize(pstStmt);
  }
  return (i64Seq > 0) ? i64Seq : 1;
}

static int bf_cio__db_import_msg_one(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                     dm_in const dm_json_val_t *pstMsg, dm_in uint32 u32Idx,
                                     dm_in int64 i64NowMs, dm_in const char *pcLocalDev,
                                     dm_io bf_chat_import_counts_st *pstCnt)
{
  char acKey[128];
  char acConv[128];
  char acBot[128];
  char acUid[128];
  const char *pcSrcUid = dm_json_str(pstMsg, "/msg_uid", NULL);
  const char *pcBody = bf_cio__pick_obj_str4(pstMsg, "/body_text", "/body", "/content", "/text");
  const char *pcSender = NULL;
  const char *pcKind = NULL;
  const char *pcAtt = NULL;
  int64 i64ConvID = 0;
  int64 i64SenderBotID = 0;
  int64 i64Created = 0;
  int64 i64Finished = 0;
  int64 i64ThinkMs = 0;
  int64 i64Seq = 0;
  int64 i64MsgID = 0;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  (void)bf_cio__pick_obj_key3(pstMsg, "/legacy_id", "/msg_uid", "/id", acKey, sizeof(acKey));
  if ((NULL == pcBody) && ('\0' == acKey[0]))
    return DM_OK;
  if ('\0' == acKey[0])
    (void)snprintf(acKey, sizeof(acKey), "msg_%u", (unsigned)u32Idx);
  {
    int iDedup = bf_cio__db_dedup_or_alloc_uid(pstDb, pcTag, "msg", "msg", acKey, pcSrcUid,
                                               "SELECT id FROM chat_msg WHERE msg_uid=?1;",
                                               i64NowMs, pstCnt, acUid, sizeof(acUid));
    if (iDedup < 0)
      return iDedup;
    if (iDedup > 0)
      return DM_OK;
  }

  (void)bf_cio__pick_obj_key3(pstMsg, "/conv_legacy_id", "/conv_uid", "/conv_id", acConv,
                              sizeof(acConv));
  i64ConvID = bf_cio__db_resolve_entity(pstDb, pcTag, "conv", acConv,
                                        "SELECT id FROM chat_conv WHERE conv_uid=?1;");
  if (i64ConvID <= 0)
    return DM_OK;

  (void)bf_cio__pick_obj_key3(pstMsg, "/sender_bot_legacy_id", "/sender_bot_uid", "/sender_bot_id",
                              acBot, sizeof(acBot));
  i64SenderBotID = bf_cio__db_resolve_entity(pstDb, pcTag, "bot", acBot,
                                             "SELECT id FROM chat_bot WHERE bot_uid=?1;");
  pcSender = bf_cio__normalize_msg_sender(pstMsg, i64SenderBotID);
  pcKind = dm_json_str(pstMsg, "/msg_kind", "text");
  pcAtt = dm_json_str(pstMsg, "/attachments_json", "[]");
  i64Created = dm_json_int(pstMsg, "/created_ms", i64NowMs);
  if (i64Created <= 0)
    i64Created = i64NowMs;
  i64Finished = dm_json_int(pstMsg, "/finished_at_ms", 0);
  if (i64Finished < 0)
    i64Finished = 0;
  i64ThinkMs = dm_json_int(pstMsg, "/thinking_ms", 0);
  i64Seq = bf_cio__db_alloc_msg_seq(pstDb, i64ConvID, dm_json_int(pstMsg, "/conv_seq", 0));

  iRc =
      dm_db_prep(pstDb,
                 "INSERT INTO chat_msg(msg_uid, conv_id, conv_seq, client_msg_id, sender_type, "
                 "sender_bot_id, msg_kind, body_text, card_json, attachments_json, queue_state, "
                 "reply_to_msg_id, fed_turn_id, turn_id, status, origin_device_id, "
                 "created_ms, updated_ms, thinking_text, thinking_ms, blocks_json, finished_at_ms) "
                 "VALUES(?1, ?2, ?3, '', ?4, ?5, ?6, ?7, ?11, ?8, 'SENT', 0, 0, 0, 'done', "
                 "?9, ?10, ?10, ?12, ?13, ?14, ?15);",
                 &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, acUid, -1);
    (void)dm_db_bind_int64(pstStmt, 2, i64ConvID);
    (void)dm_db_bind_int64(pstStmt, 3, i64Seq);
    (void)dm_db_bind_text(pstStmt, 4, pcSender, -1);
    (void)dm_db_bind_int64(pstStmt, 5, i64SenderBotID);
    (void)dm_db_bind_text(pstStmt, 6, pcKind, -1);
    (void)dm_db_bind_text(pstStmt, 7, (NULL != pcBody) ? pcBody : "", -1);
    (void)dm_db_bind_text(pstStmt, 8, (NULL != pcAtt) ? pcAtt : "[]", -1);
    (void)dm_db_bind_text(pstStmt, 9, pcLocalDev, -1);
    (void)dm_db_bind_int64(pstStmt, 10, i64Created);
    (void)dm_db_bind_text(pstStmt, 11, dm_json_str(pstMsg, "/card_json", "{}"), -1);
    (void)dm_db_bind_text(pstStmt, 12, dm_json_str(pstMsg, "/thinking_text", ""), -1);
    (void)dm_db_bind_int64(pstStmt, 13, (i64ThinkMs > 0) ? i64ThinkMs : 0);
    (void)dm_db_bind_text(pstStmt, 14, dm_json_str(pstMsg, "/blocks_json", "[]"), -1);
    (void)dm_db_bind_int64(pstStmt, 15, i64Finished);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (DM_OK == iRc)
  {
    i64MsgID = dm_db_last_rowid(pstDb);
    if (DM_OK == dm_db_prep(pstDb,
                            "UPDATE chat_conv SET last_seq=MAX(last_seq, ?1), "
                            "last_msg_ms=MAX(last_msg_ms, ?2), "
                            "updated_ms=MAX(updated_ms, ?3) WHERE id=?4;",
                            &pstStmt))
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64Seq);
      (void)dm_db_bind_int64(pstStmt, 2, i64Created);
      (void)dm_db_bind_int64(pstStmt, 3, i64Created);
      (void)dm_db_bind_int64(pstStmt, 4, i64ConvID);
      (void)dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
    iRc = bf_cio__db_map_put_alias(pstDb, pcTag, "msg", acKey, pcSrcUid, i64MsgID, i64NowMs);
    pstCnt->u32Msgs++;
  }
  return iRc;
}

int bf_cio__db_import_msgs_stream(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                  dm_in const char *pcPayloadJson, dm_in size_t uPayloadLen,
                                  dm_in const char *pcBase, dm_in int64 i64NowMs,
                                  dm_io bf_chat_import_counts_st *pstCnt)
{
  const char *pcLocalDev =
      ('\0' != g_stBfChatMgr.acLocalDeviceID[0]) ? g_stBfChatMgr.acLocalDeviceID : "dev_local";
  size_t uStart = 0u;
  size_t uEnd = 0u;
  size_t uPos = 0u;
  uint32 u32Idx = 0u;
  int iRc = DM_OK;

  if (DM_FALSE == bf_cio__scan_msgs_array_span(pcPayloadJson, uPayloadLen, pcBase, &uStart, &uEnd))
    return DM_OK;
  uPos = uStart;
  while ((DM_OK == iRc) && (uPos < uEnd) && (u32Idx < BF_CHAT_IO_MAX_MSGS))
  {
    size_t uElemEnd = 0u;
    uPos = bf_cio__scan_skip_ws(pcPayloadJson, uEnd, uPos);
    if (uPos >= uEnd)
      break;
    if (',' == pcPayloadJson[uPos])
    {
      uPos++;
      continue;
    }
    uElemEnd = bf_cio__scan_skip_val(pcPayloadJson, uEnd, uPos);
    if (uElemEnd <= uPos)
      break;
    if ('{' == pcPayloadJson[uPos])
    {
      int iErr = DM_OK;
      dm_json_doc_t *pstElemDoc =
          dm_json_read(pcPayloadJson + uPos, uElemEnd - uPos, 16u * 1024u * 1024u, &iErr);
      if (NULL != pstElemDoc)
      {
        iRc = bf_cio__db_import_msg_one(pstDb, pcTag, dm_json_doc_root(pstElemDoc), u32Idx,
                                        i64NowMs, pcLocalDev, pstCnt);
        dm_json_doc_free(pstElemDoc);
      }
    }
    uPos = uElemEnd;
    u32Idx++;
  }
  return iRc;
}

int bf_cio__db_import_mems(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                           dm_in const dm_json_val_t *pstRoot, dm_in const char *pcBase,
                           dm_in int64 i64NowMs, dm_io bf_chat_import_counts_st *pstCnt)
{
  char acPtr[96];
  const char *pcGlobal = NULL;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  (void)snprintf(acPtr, sizeof(acPtr), "%s/global_memory", pcBase);
  pcGlobal = dm_json_str(pstRoot, acPtr, "");
  if ('\0' != pcGlobal[0])
  {
    dm_stmt_st *pstStmt = NULL;
    size_t uLen = strlen(pcGlobal);
    if (uLen > BF_CHAT_IO_MAX_MEM_BYTES)
      uLen = BF_CHAT_IO_MAX_MEM_BYTES;
    iRc = dm_db_prep(pstDb,
                     "INSERT INTO chat_mem_global(id, content, updated_ms) "
                     "VALUES(1, ?1, ?2) "
                     "ON CONFLICT(id) DO UPDATE SET content=excluded.content, "
                     "updated_ms=excluded.updated_ms;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pcGlobal, (int)uLen);
      (void)dm_db_bind_int64(pstStmt, 2, i64NowMs);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      if (DM_OK == iRc)
        pstCnt->u32Mems++;
    }
  }

  for (u32I = 0u; (DM_OK == iRc) && (u32I < BF_CHAT_IO_MAX_ITEMS); u32I++)
  {
    char acBot[128];
    const char *pcContent = NULL;
    int64 i64BotID = 0;

    if (DM_FALSE == bf_cio__pick_key3(pstRoot, pcBase, "bot_memories", u32I, "bot_legacy_id",
                                      "bot_uid", "bot_id", acBot, sizeof(acBot)))
      break;
    (void)snprintf(acPtr, sizeof(acPtr), "%s/bot_memories/%u/content", pcBase, (unsigned)u32I);
    pcContent = dm_json_str(pstRoot, acPtr, "");
    i64BotID = bf_cio__db_resolve_entity(pstDb, pcTag, "bot", acBot,
                                         "SELECT id FROM chat_bot WHERE bot_uid=?1;");
    if (i64BotID > 0)
      iRc = bf_cio__db_upsert_bot_mem(pstDb, i64BotID, pcContent, i64NowMs, pstCnt);
  }
  return iRc;
}
