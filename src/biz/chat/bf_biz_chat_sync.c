/**
 ******************************************************************************
 * @file    bf_biz_chat_sync.c
 * @brief   B2 对话编排实体（role/group/bot/conv/msg/mem_global/mem_bot）
 *          M3 跨设备同步注册与 UID 跨机映射实现（严守 BF-ARCH-02 表独占边界）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.sync"

#include "bf_biz_chat_priv.h"
#include "common/bf_jbuf.h"
#include "common/bf_sync_ref_resolver.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm/json.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef BF_SYNC_DIGEST_UID_CAP
#define BF_SYNC_DIGEST_UID_CAP 500u
#endif
#define BF_CHAT_SYNC_QUEUED_MAX_AGE_MS 300000LL

static bf_dfx_rl_bucket_st g_stConvUidEvictRlBkt;
static bf_dfx_rl_bucket_st g_stBotUidEvictRlBkt;
static bf_dfx_rl_bucket_st g_stStaleQueuedRlBkt;

/* ======================== 通用 UID <-> 本地 ID 查询 ======================== */

int64 bf_chat__sync_id_by_uid_db(dm_in dm_db_st *pstDb, dm_in const char *pcSql,
                                 dm_in const char *pcUid)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64ID = 0;

  if ((NULL == pcUid) || ('\0' == pcUid[0]))
  {
    return 0;
  }
  if (DM_OK == dm_db_prep(pstDb, pcSql, &pstStmt))
  {
    (void)dm_db_bind_text(pstStmt, 1, pcUid, -1);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      i64ID = dm_db_col_int64(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
  }
  return i64ID;
}

void bf_chat__sync_uid_by_id_db(dm_in dm_db_st *pstDb, dm_in const char *pcSql, dm_in int64 i64ID,
                                dm_out char *pcOut, dm_in size_t uCap)
{
  dm_stmt_st *pstStmt = NULL;
  pcOut[0] = '\0';
  if (i64ID <= 0)
  {
    return;
  }
  if (DM_OK == dm_db_prep(pstDb, pcSql, &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      bf_chat__copy_str(pcOut, uCap, dm_db_col_text(pstStmt, 0));
    }
    dm_db_finalize(pstStmt);
  }
}

int bf_chat__sync_write_mut_doc(dm_io dm_json_mut_doc_t *pstDoc, dm_out char **ppcOut)
{
  size_t uLen = 0u;
  char *pcRaw = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcRaw)
  {
    return DM_ALLOC;
  }
  *ppcOut = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == *ppcOut)
  {
    dm_json_free(pcRaw);
    return DM_ALLOC;
  }
  memcpy(*ppcOut, pcRaw, uLen);
  (*ppcOut)[uLen] = '\0';
  dm_json_free(pcRaw);
  return DM_OK;
}

static int chat_sync__digest_sql_capped_db(dm_in dm_db_st *pstDb, dm_in const char *pcType,
                                           dm_in const char *pcSql, dm_in uint32 u32UidCap,
                                           dm_out bf_sync_digest_st *pstOut)
{
  dm_stmt_st *pstS = NULL;
  bf_chat_strbuf_st stSb;
  dm_sha256_ctx_t stSha;
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  bool_t bCapExceeded = DM_FALSE;
  int iRc = DM_OK;

  memset(pstOut, 0, sizeof(*pstOut));
  bf_chat__copy_str(pstOut->acEntityType, sizeof(pstOut->acEntityType), pcType);
  bf_chat__sb_init(&stSb);
  if (DM_OK != bf_chat__sb_append_cstr(&stSb, "["))
  {
    return DM_ALLOC;
  }
  dm_sha256_init(&stSha);
  iRc = dm_db_prep(pstDb, pcSql, &pstS);
  if (DM_OK != iRc)
  {
    bf_chat__sb_free(&stSb);
    return iRc;
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    const char *pcU = dm_db_col_text(pstS, 0);
    if ((NULL == pcU) || ('\0' == pcU[0]))
    {
      continue;
    }
    (void)dm_sha256_update(&stSha, pcU, strlen(pcU));
    (void)dm_sha256_update(&stSha, "\n", 1u);
    pstOut->u32LiveCount++;
    if (DM_TRUE == bCapExceeded)
    {
      continue;
    }
    if ((u32UidCap > 0u) && (pstOut->u32LiveCount > u32UidCap))
    {
      bf_chat__sb_free(&stSb);
      bCapExceeded = DM_TRUE;
      continue;
    }
    if (((pstOut->u32LiveCount > 1u) && (DM_OK != bf_chat__sb_append_cstr(&stSb, ","))) ||
        (DM_OK != bf_jbuf_append_json_str(&stSb, pcU)))
    {
      dm_db_finalize(pstS);
      bf_chat__sb_free(&stSb);
      return DM_ALLOC;
    }
  }
  dm_db_finalize(pstS);
  if (DM_OK != iRc)
  {
    bf_chat__sb_free(&stSb);
    return iRc;
  }
  dm_sha256_final(&stSha, au8Dig);
  (void)dm_sha256_to_hex(au8Dig, pstOut->acSha256Hex, sizeof(pstOut->acSha256Hex));
  if (DM_TRUE == bCapExceeded)
  {
    pstOut->bTruncated = DM_TRUE;
    pstOut->pcLiveUidsJson = (char *)dm_malloc_tag(3u, DM_MEM_TAG_SCENARIO);
    if (NULL == pstOut->pcLiveUidsJson)
    {
      return DM_ALLOC;
    }
    memcpy(pstOut->pcLiveUidsJson, "[]", 3u);
    return DM_OK;
  }
  if (DM_OK != bf_chat__sb_append_cstr(&stSb, "]"))
  {
    bf_chat__sb_free(&stSb);
    return DM_ALLOC;
  }
  pstOut->bTruncated = DM_FALSE;
  pstOut->pcLiveUidsJson = stSb.pcBuf;
  return DM_OK;
}

int bf_chat__sync_digest_sql_db(dm_in dm_db_st *pstDb, dm_in const char *pcType,
                                dm_in const char *pcSql, dm_out bf_sync_digest_st *pstOut)
{
  return chat_sync__digest_sql_capped_db(pstDb, pcType, pcSql, 0u, pstOut);
}

/* ======================== 4. conv (chat_conv + members) ======================== */

static int chat_sync__conv_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                  dm_out char **ppcOut, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  dm_stmt_st *pstM = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  char acProjUid[64];
  char acGroupUid[64];
  int64 i64ConvID = 0;
  int iRc = DM_OK;
  (void)pvCtx;

  iRc = dm_db_prep(pstDb,
                   "SELECT id, proj_id, kind, title, group_id, pinned, dissolved, last_seq, "
                   "last_read_seq, last_msg_ms, created_ms, updated_ms "
                   "FROM chat_conv WHERE conv_uid=?1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  i64ConvID = dm_db_col_int64(pstS, 0);
  bf_chat__sync_uid_by_id_db(pstDb, "SELECT proj_uid FROM chat_proj WHERE id=?1;",
                             dm_db_col_int64(pstS, 1), acProjUid, sizeof(acProjUid));
  bf_chat__sync_uid_by_id_db(pstDb, "SELECT group_uid FROM chat_group WHERE id=?1;",
                             dm_db_col_int64(pstS, 4), acGroupUid, sizeof(acGroupUid));
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    dm_db_finalize(pstS);
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "conv_uid", pcUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "proj_uid", acProjUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "kind", dm_db_col_text(pstS, 2));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "title", dm_db_col_text(pstS, 3));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "group_uid", acGroupUid);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "pinned", dm_db_col_int(pstS, 5));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "dissolved", dm_db_col_int(pstS, 6));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "last_seq", dm_db_col_int64(pstS, 7));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "last_read_seq", dm_db_col_int64(pstS, 8));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "last_msg_ms", dm_db_col_int64(pstS, 9));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "created_ms", dm_db_col_int64(pstS, 10));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", dm_db_col_int64(pstS, 11));
  dm_db_finalize(pstS);

  {
    bf_chat_strbuf_st stMems;
    uint32 u32MCnt = 0u;
    bf_chat__sb_init(&stMems);
    (void)bf_chat__sb_append_cstr(&stMems, "[");
    if (DM_OK == dm_db_prep(pstDb,
                            "SELECT b.bot_uid FROM chat_conv_member m "
                            "JOIN chat_bot b ON b.id = m.bot_id "
                            "WHERE m.conv_id=?1 ORDER BY b.bot_uid;",
                            &pstM))
    {
      (void)dm_db_bind_int64(pstM, 1, i64ConvID);
      while (DM_DB_ROW == dm_db_step(pstM))
      {
        if (u32MCnt++ > 0u)
        {
          (void)bf_chat__sb_append_cstr(&stMems, ",");
        }
        (void)bf_jbuf_append_json_str(&stMems, dm_db_col_text(pstM, 0));
      }
      dm_db_finalize(pstM);
    }
    (void)bf_chat__sb_append_cstr(&stMems, "]");
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "member_bot_uids_json",
                                  (NULL != stMems.pcBuf) ? stMems.pcBuf : "[]");
    bf_chat__sb_free(&stMems);
  }
  return bf_chat__sync_write_mut_doc(pstDoc, ppcOut);
}

static int chat_sync__conv_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                    dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 65536u, &iErr);
  const dm_json_val_t *pstR = NULL;
  dm_stmt_st *pstS = NULL;
  int64 i64ProjID = 0;
  int64 i64GroupID = 0;
  int64 i64ConvID = 0;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;
  (void)pvCtx;
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  i64ProjID = bf_chat__sync_id_by_uid_db(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;",
                                         dm_json_str(pstR, "/proj_uid", ""));
  if (i64ProjID <= 0)
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  i64GroupID = bf_chat__sync_id_by_uid_db(pstDb, "SELECT id FROM chat_group WHERE group_uid=?1;",
                                          dm_json_str(pstR, "/group_uid", ""));
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO chat_conv(conv_uid, proj_id, kind, title, group_id, pinned, dissolved, "
      "last_seq, last_read_seq, last_msg_ms, created_ms, updated_ms) "
      "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12) "
      "ON CONFLICT(conv_uid) DO UPDATE SET title=excluded.title, group_id=excluded.group_id, "
      "pinned=excluded.pinned, dissolved=excluded.dissolved, "
      "last_seq=MAX(chat_conv.last_seq, excluded.last_seq), "
      "last_read_seq=MAX(chat_conv.last_read_seq, excluded.last_read_seq), "
      "last_msg_ms=MAX(chat_conv.last_msg_ms, excluded.last_msg_ms), "
      "updated_ms=excluded.updated_ms;",
      &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    (void)dm_db_bind_int64(pstS, 2, i64ProjID);
    (void)dm_db_bind_text(pstS, 3, dm_json_str(pstR, "/kind", "group"), -1);
    (void)dm_db_bind_text(pstS, 4, dm_json_str(pstR, "/title", ""), -1);
    (void)dm_db_bind_int64(pstS, 5, i64GroupID);
    (void)dm_db_bind_int(pstS, 6, (int)dm_json_int(pstR, "/pinned", 0));
    (void)dm_db_bind_int(pstS, 7, (int)dm_json_int(pstR, "/dissolved", 0));
    (void)dm_db_bind_int64(pstS, 8, dm_json_int(pstR, "/last_seq", 0));
    (void)dm_db_bind_int64(pstS, 9, dm_json_int(pstR, "/last_read_seq", 0));
    (void)dm_db_bind_int64(pstS, 10, dm_json_int(pstR, "/last_msg_ms", 0));
    (void)dm_db_bind_int64(pstS, 11, dm_json_int(pstR, "/created_ms", i64Now));
    (void)dm_db_bind_int64(pstS, 12, dm_json_int(pstR, "/updated_ms", i64Now));
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  i64ConvID =
      bf_chat__sync_id_by_uid_db(pstDb, "SELECT id FROM chat_conv WHERE conv_uid=?1;", pcUid);
  if (i64ConvID > 0)
  {
    bf_chat__conv_cache_upsert(i64ConvID, pcUid);
  }
  {
    const char *pcMJson = dm_json_str(pstR, "/member_bot_uids_json", "[]");
    dm_json_doc_t *pstMDoc = dm_json_read(pcMJson, strlen(pcMJson), 32768u, &iErr);
    if ((NULL != pstMDoc) && (DM_OK == iRc) && (i64ConvID > 0))
    {
      const dm_json_val_t *pstMR = dm_json_doc_root(pstMDoc);
      uint32 u32MI = 0u;
      for (u32MI = 0u; u32MI < 256u; u32MI++)
      {
        char acP[32];
        const char *pcBUid = NULL;
        int64 i64BotID = 0;
        (void)snprintf(acP, sizeof(acP), "/%u", (unsigned)u32MI);
        pcBUid = dm_json_str(pstMR, acP, NULL);
        if (NULL == pcBUid)
        {
          break;
        }
        i64BotID =
            bf_chat__sync_id_by_uid_db(pstDb, "SELECT id FROM chat_bot WHERE bot_uid=?1;", pcBUid);
        if ((i64BotID > 0) &&
            (DM_OK == dm_db_prep(pstDb,
                                 "INSERT OR IGNORE INTO chat_conv_member(conv_id, bot_id, "
                                 "joined_ms) VALUES(?1,?2,?3);",
                                 &pstS)))
        {
          (void)dm_db_bind_int64(pstS, 1, i64ConvID);
          (void)dm_db_bind_int64(pstS, 2, i64BotID);
          (void)dm_db_bind_int64(pstS, 3, i64Now);
          (void)dm_db_step(pstS);
          dm_db_finalize(pstS);
        }
      }
      dm_json_doc_free(pstMDoc);
    }
    else if (NULL != pstMDoc)
    {
      dm_json_doc_free(pstMDoc);
    }
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

static int chat_sync__conv_del_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, "DELETE FROM chat_conv WHERE conv_uid=?1;", &pstS);
  (void)pvCtx;
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if (DM_OK == iRc)
  {
    bf_chat__conv_cache_remove_uid(pcUid);
  }
  return iRc;
}

static int chat_sync__conv_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                  dm_io void *pvCtx)
{
  (void)pvCtx;
  return bf_chat__sync_digest_sql_db(pstDb, "conv",
                                     "SELECT conv_uid FROM chat_conv ORDER BY conv_uid;", pstOut);
}

/* ======================== 5. msg (chat_msg) ======================== */

static int chat_sync__splice_fed_uids_db(dm_in dm_db_st *pstDb, dm_in const char *pcCardJson,
                                         dm_io char **ppcOut)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  bf_chat_strbuf_st stAdd;
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;
  size_t uOrigLen = 0u;
  char *pcMerged = NULL;

  if ((NULL == pcCardJson) || ('{' != pcCardJson[0]) || (NULL == ppcOut) || (NULL == *ppcOut))
    return DM_OK;
  pstDoc = dm_json_read(pcCardJson, strlen(pcCardJson), 0u, NULL);
  if (NULL == pstDoc)
    return DM_OK;
  pstR = dm_json_doc_root(pstDoc);
  bf_chat__sb_init(&stAdd);
  for (u32I = 0u; u32I < BF_CHAT_BATCH_MSG_MAX; u32I++)
  {
    char acPtr[32];
    char acUid[BF_CHAT_UID_CAP] = "";
    int64 i64ID = 0;
    (void)snprintf(acPtr, sizeof(acPtr), "/fed_msg_ids/%u", u32I);
    i64ID = dm_json_int(pstR, acPtr, -1);
    if (i64ID <= 0)
      break;
    bf_chat__sync_uid_by_id_db(pstDb, "SELECT msg_uid FROM chat_msg WHERE id=?1;", i64ID, acUid,
                               sizeof(acUid));
    if ('\0' == acUid[0])
      continue;
    (void)bf_chat__sb_append_cstr(&stAdd, (0u == u32Cnt) ? ",\"fed_msg_uids\":[\"" : ",\"");
    (void)bf_chat__sb_append_json_escaped(&stAdd, acUid);
    (void)bf_chat__sb_append_cstr(&stAdd, "\"");
    u32Cnt++;
  }
  dm_json_doc_free(pstDoc);
  if (u32Cnt > 0u)
  {
    (void)bf_chat__sb_append_cstr(&stAdd, "]");
    uOrigLen = strlen(*ppcOut);
    if ((uOrigLen >= 2u) && ('}' == (*ppcOut)[uOrigLen - 1u]))
    {
      pcMerged = (char *)dm_malloc_tag(uOrigLen + stAdd.uLen + 1u, DM_MEM_TAG_SCENARIO);
      if (NULL != pcMerged)
      {
        memcpy(pcMerged, *ppcOut, uOrigLen - 1u);
        memcpy(pcMerged + uOrigLen - 1u, stAdd.pcBuf, stAdd.uLen);
        pcMerged[uOrigLen - 1u + stAdd.uLen] = '}';
        pcMerged[uOrigLen + stAdd.uLen] = '\0';
        dm_free_tag(*ppcOut);
        *ppcOut = pcMerged;
      }
    }
  }
  bf_chat__sb_free(&stAdd);
  return DM_OK;
}

static int chat_sync__msg_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                 dm_out char **ppcOut, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  char acConvUid[64] = "";
  char acBotUid[64] = "";
  char acReplyUid[BF_CHAT_UID_CAP] = "";
  const char *pcCard = NULL;
  char *pcCardFed = NULL;
  int64 i64ReplyTo = 0;
  int iRc = DM_OK;
  (void)pvCtx;

  iRc = dm_db_prep(pstDb,
                   "SELECT conv_id, conv_seq, client_msg_id, sender_type, sender_bot_id, msg_kind, "
                   "body_text, card_json, attachments_json, queue_state, fed_turn_id, status, "
                   "origin_device_id, created_ms, updated_ms, thinking_text, thinking_ms, "
                   "blocks_json, finished_at_ms, reply_to_msg_id, turn_uid, fed_turn_uid "
                   "FROM chat_msg WHERE msg_uid=?1;",
                   &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  {
    const char *pcSt = dm_db_col_text(pstS, 11);
    if ((NULL != pcSt) && (0 == strcmp(pcSt, "streaming")))
    {
      dm_db_finalize(pstS);
      return DM_NOT_FOUND;
    }
  }
  char acProjUid[64] = "";
  bf_chat__sync_uid_by_id_db(pstDb, "SELECT conv_uid FROM chat_conv WHERE id=?1;",
                             dm_db_col_int64(pstS, 0), acConvUid, sizeof(acConvUid));
  bf_chat__sync_uid_by_id_db(
      pstDb,
      "SELECT p.proj_uid FROM chat_conv c JOIN chat_proj p ON p.id=c.proj_id "
      "WHERE c.id=?1;",
      dm_db_col_int64(pstS, 0), acProjUid, sizeof(acProjUid));
  bf_chat__sync_uid_by_id_db(pstDb, "SELECT bot_uid FROM chat_bot WHERE id=?1;",
                             dm_db_col_int64(pstS, 4), acBotUid, sizeof(acBotUid));
  i64ReplyTo = dm_db_col_int64(pstS, 19);
  if (i64ReplyTo > 0)
    bf_chat__sync_uid_by_id_db(pstDb, "SELECT msg_uid FROM chat_msg WHERE id=?1;", i64ReplyTo,
                               acReplyUid, sizeof(acReplyUid));
  pcCard = dm_db_col_text(pstS, 7);
  if ((NULL == pcCard) || ('\0' == pcCard[0]))
  {
    pcCard = "{}";
  }
  if (NULL != strstr(pcCard, "fed_msg_ids"))
  {
    pcCardFed = bf_chat__strdup(pcCard);
  }
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    if (NULL != pcCardFed)
      dm_free_tag(pcCardFed);
    dm_db_finalize(pstS);
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "msg_uid", pcUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "proj_uid", acProjUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "conv_uid", acConvUid);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "conv_seq", dm_db_col_int64(pstS, 1));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "client_msg_id", dm_db_col_text(pstS, 2));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "sender_type", dm_db_col_text(pstS, 3));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "sender_bot_uid", acBotUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "msg_kind", dm_db_col_text(pstS, 5));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "body_text", dm_db_col_text(pstS, 6));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "card_json", pcCard);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "attachments_json", dm_db_col_text(pstS, 8));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "queue_state", dm_db_col_text(pstS, 9));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "fed_turn_id", dm_db_col_int64(pstS, 10));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "turn_uid", dm_db_col_text(pstS, 20));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "fed_turn_uid", dm_db_col_text(pstS, 21));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "status", dm_db_col_text(pstS, 11));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "origin_device_id", dm_db_col_text(pstS, 12));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "created_ms", dm_db_col_int64(pstS, 13));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", dm_db_col_int64(pstS, 14));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "thinking_text", dm_db_col_text(pstS, 15));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "thinking_ms", dm_db_col_int64(pstS, 16));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "blocks_json", dm_db_col_text(pstS, 17));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "finished_at_ms", dm_db_col_int64(pstS, 18));
  if ('\0' != acReplyUid[0])
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "reply_to_msg_uid", acReplyUid);
  dm_db_finalize(pstS);
  iRc = bf_chat__sync_write_mut_doc(pstDoc, ppcOut);
  if ((DM_OK == iRc) && (NULL != pcCardFed))
    (void)chat_sync__splice_fed_uids_db(pstDb, pcCardFed, ppcOut);
  if (NULL != pcCardFed)
    dm_free_tag(pcCardFed);
  return iRc;
}

static bool_t chat_sync__is_valid_json_obj(dm_in const char *pcText)
{
  const char *pcS = pcText;
  const char *pcE = NULL;
  size_t uLen = 0u;
  int iErr = DM_OK;
  dm_json_doc_t *pstD = NULL;

  if (NULL == pcS)
    return DM_FALSE;
  while ((' ' == *pcS) || ('\t' == *pcS) || ('\r' == *pcS) || ('\n' == *pcS))
    pcS++;
  uLen = strlen(pcS);
  while ((uLen > 0u) && ((' ' == pcS[uLen - 1u]) || ('\t' == pcS[uLen - 1u]) ||
                         ('\r' == pcS[uLen - 1u]) || ('\n' == pcS[uLen - 1u])))
    uLen--;
  if ((uLen < 2u) || ('{' != pcS[0]) || ('}' != pcS[uLen - 1u]))
    return DM_FALSE;
  pcE = pcS + uLen;
  pstD = dm_json_read(pcS, (size_t)(pcE - pcS), 0u, &iErr);
  if (NULL == pstD)
    return DM_FALSE;
  dm_json_doc_free(pstD);
  return DM_TRUE;
}

static const char *chat_sync__msg_resolve_card_db(dm_in dm_db_st *pstDb,
                                                  dm_in const dm_json_val_t *pstR,
                                                  dm_out char *pcMappedCard, dm_in size_t uCardCap,
                                                  dm_io int64 *pi64ReplyToLocal,
                                                  dm_out bool_t *pbCardValidOut)
{
  int64 ai64LocalFed[BF_CHAT_BATCH_MSG_MAX];
  uint32 u32LocalFedCnt = 0u;
  uint32 u32Fi = 0u;
  const char *pcCardUse = dm_json_str(pstR, "/card_json", NULL);

  for (u32Fi = 0u; u32Fi < BF_CHAT_BATCH_MSG_MAX; u32Fi++)
  {
    char acPtr[32];
    const char *pcFUid = NULL;
    int64 i64LocID = 0;
    (void)snprintf(acPtr, sizeof(acPtr), "/fed_msg_uids/%u", u32Fi);
    pcFUid = dm_json_str(pstR, acPtr, NULL);
    if (NULL == pcFUid)
      break;
    i64LocID =
        bf_chat__sync_id_by_uid_db(pstDb, "SELECT id FROM chat_msg WHERE msg_uid=?1;", pcFUid);
    if (i64LocID > 0)
      ai64LocalFed[u32LocalFedCnt++] = i64LocID;
  }
  if (u32LocalFedCnt > 0u)
  {
    bool_t bSeg = ((NULL != pcCardUse) && (NULL != strstr(pcCardUse, "\"segment\":true")))
                      ? DM_TRUE
                      : DM_FALSE;
    bf_chat__format_fed_card_json(bSeg, ai64LocalFed, u32LocalFedCnt, pcMappedCard, uCardCap);
    pcCardUse = pcMappedCard;
    if (*pi64ReplyToLocal <= 0)
      *pi64ReplyToLocal = ai64LocalFed[0];
  }
  *pbCardValidOut = chat_sync__is_valid_json_obj(pcCardUse);
  return (DM_TRUE == *pbCardValidOut) ? pcCardUse : "{}";
}

static const char *chat_sync__msg_clamp_queued_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                                  dm_in int64 i64Seq, dm_in int64 i64Created,
                                                  dm_in int64 i64Now, dm_in const char *pcOriginDev,
                                                  dm_in const char *pcQueueState,
                                                  dm_in const char *pcUid)
{
  bool_t bHasHigher = DM_FALSE;
  bool_t bTooOld = DM_FALSE;
  dm_stmt_st *pstQ = NULL;

  if ((NULL == pcQueueState) || (0 != strcmp(pcQueueState, "QUEUED")) || (NULL == pcOriginDev) ||
      ('\0' == pcOriginDev[0]) || (0 == strcmp(pcOriginDev, g_stBfChatMgr.acLocalDeviceID)))
  {
    return (NULL != pcQueueState) ? pcQueueState : "SENT";
  }
  bTooOld = ((i64Now - i64Created) > BF_CHAT_SYNC_QUEUED_MAX_AGE_MS) ? DM_TRUE : DM_FALSE;
  if ((DM_FALSE == bTooOld) &&
      (DM_OK == dm_db_prep(pstDb,
                           "SELECT 1 FROM chat_msg WHERE conv_id=?1 AND conv_seq>?2 "
                           "AND queue_state IN ('DISPATCHED','SENT') LIMIT 1;",
                           &pstQ)))
  {
    (void)dm_db_bind_int64(pstQ, 1, i64ConvID);
    (void)dm_db_bind_int64(pstQ, 2, i64Seq);
    if (DM_DB_ROW == dm_db_step(pstQ))
      bHasHigher = DM_TRUE;
    dm_db_finalize(pstQ);
  }
  if ((DM_TRUE == bTooOld) || (DM_TRUE == bHasHigher))
  {
    bf_dfx_ctx_st stDfx;
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "SYNC_STALE_QUEUED_CLAMPED";
    stDfx.i64ConvID = i64ConvID;
    bf_dfx_log_emit_rl(DM_LOG_LEVEL_WARN, DM_LOG_MOD, __FILE__, __LINE__, &g_stStaleQueuedRlBkt,
                       BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                       "uid=%s origin=%s age_ms=%lld higher_seq=%d", (NULL != pcUid) ? pcUid : "",
                       pcOriginDev, (long long)(i64Now - i64Created),
                       (DM_TRUE == bHasHigher) ? 1 : 0);
    return "SENT";
  }
  return pcQueueState;
}

static void chat_sync__msg_post_upsert_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                          dm_in int64 i64ProjID, dm_in int64 i64Seq,
                                          dm_in int64 i64Created, dm_in int64 i64Now,
                                          dm_in const char *pcSenderType, dm_in int iMsgChanged,
                                          dm_in bool_t bShifted)
{
  dm_stmt_st *pstS = NULL;

  if (((iMsgChanged > 0) || (DM_TRUE == bShifted)) &&
      (DM_OK == dm_db_prep(pstDb,
                           "UPDATE chat_conv SET last_seq=MAX(last_seq, ?1), "
                           "last_msg_ms=MAX(last_msg_ms, ?2) "
                           "WHERE id=?3 AND (last_seq < ?1 OR last_msg_ms < ?2);",
                           &pstS)))
  {
    (void)dm_db_bind_int64(pstS, 1, i64Seq);
    (void)dm_db_bind_int64(pstS, 2, i64Created);
    (void)dm_db_bind_int64(pstS, 3, i64ConvID);
    (void)dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if ((iMsgChanged > 0) && (i64ProjID > 0) && (NULL != pcSenderType) &&
      (0 == strcmp(pcSenderType, "human")) &&
      ((i64Now - i64Created) < BF_CHAT_PAIR_PINGPONG_TTL_MS))
  {
    bf_chat__collab_on_human_activity(i64ProjID);
  }
}

static int chat_sync__msg_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                   dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), BF_SYNC_FRAME_MAX, &iErr);
  const dm_json_val_t *pstR = NULL;
  dm_stmt_st *pstS = NULL;
  int64 i64ConvID = 0;
  int64 i64ProjID = 0;
  int64 i64BotID = 0;
  int64 i64Seq = 0;
  int64 i64ReplyToLocal = 0;
  char acMappedCard[512] = "";
  const char *pcCardUse = NULL;
  const char *pcSenderType = NULL;
  bool_t bCardValid = DM_FALSE;
  bool_t bShifted = DM_FALSE;
  int64 i64Now = bf_now_utc_ms();
  int64 i64Created = 0;
  int iMsgChanged = 0;
  int iRc = DM_OK;
  (void)pvCtx;
  if (NULL == pstDoc)
    return DM_INVALID;
  pstR = dm_json_doc_root(pstDoc);
  if (DM_OK == dm_db_prep(pstDb, "SELECT id, proj_id FROM chat_conv WHERE conv_uid=?1;", &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, dm_json_str(pstR, "/conv_uid", ""), -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      i64ConvID = dm_db_col_int64(pstS, 0);
      i64ProjID = dm_db_col_int64(pstS, 1);
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (i64ConvID <= 0)
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  i64BotID = bf_chat__sync_id_by_uid_db(pstDb, "SELECT id FROM chat_bot WHERE bot_uid=?1;",
                                        dm_json_str(pstR, "/sender_bot_uid", ""));
  {
    const char *pcRUid = dm_json_str(pstR, "/reply_to_msg_uid", "");
    if ('\0' != pcRUid[0])
      i64ReplyToLocal =
          bf_chat__sync_id_by_uid_db(pstDb, "SELECT id FROM chat_msg WHERE msg_uid=?1;", pcRUid);
  }
  pcCardUse = chat_sync__msg_resolve_card_db(pstDb, pstR, acMappedCard, sizeof(acMappedCard),
                                             &i64ReplyToLocal, &bCardValid);
  pcSenderType = dm_json_str(pstR, "/sender_type", "human");
  i64Created = dm_json_int(pstR, "/created_ms", i64Now);
  iRc = bf_chat__sync_resolve_msg_seq_db(pstDb, i64ConvID, pcUid, dm_json_int(pstR, "/conv_seq", 0),
                                         i64Created, &i64Seq, &bShifted);
  if (DM_OK != iRc)
  {
    dm_json_doc_free(pstDoc);
    return iRc;
  }
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO chat_msg(msg_uid, conv_id, conv_seq, client_msg_id, sender_type, "
      "sender_bot_id, msg_kind, body_text, card_json, attachments_json, queue_state, fed_turn_id, "
      "status, origin_device_id, created_ms, updated_ms, thinking_text, thinking_ms, "
      "blocks_json, finished_at_ms, reply_to_msg_id, turn_uid, fed_turn_uid) "
      "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19,?20,?21,?22,?23) "
      "ON CONFLICT(msg_uid) DO UPDATE SET conv_seq=excluded.conv_seq, "
      "body_text=excluded.body_text, "
      "card_json=CASE WHEN ?24!=0 THEN excluded.card_json ELSE chat_msg.card_json END, "
      "attachments_json=excluded.attachments_json, "
      "queue_state=CASE WHEN chat_msg.queue_state IN ('DISPATCHED','SENT','WITHDRAWN') "
      "AND excluded.queue_state='QUEUED' THEN chat_msg.queue_state ELSE excluded.queue_state END, "
      "fed_turn_id=excluded.fed_turn_id, status=excluded.status, "
      "thinking_text=excluded.thinking_text, thinking_ms=excluded.thinking_ms, "
      "blocks_json=excluded.blocks_json, finished_at_ms=excluded.finished_at_ms, "
      "reply_to_msg_id=excluded.reply_to_msg_id, turn_uid=excluded.turn_uid, "
      "fed_turn_uid=excluded.fed_turn_uid, "
      "updated_ms=excluded.updated_ms WHERE ("
      "chat_msg.conv_seq!=excluded.conv_seq OR chat_msg.body_text!=excluded.body_text OR "
      "(?24!=0 AND chat_msg.card_json!=excluded.card_json) OR "
      "chat_msg.attachments_json!=excluded.attachments_json OR "
      "chat_msg.queue_state!=excluded.queue_state OR chat_msg.fed_turn_id!=excluded.fed_turn_id OR "
      "chat_msg.status!=excluded.status OR chat_msg.thinking_text!=excluded.thinking_text OR "
      "chat_msg.thinking_ms!=excluded.thinking_ms OR chat_msg.blocks_json!=excluded.blocks_json "
      "OR chat_msg.finished_at_ms!=excluded.finished_at_ms "
      "OR chat_msg.reply_to_msg_id!=excluded.reply_to_msg_id "
      "OR chat_msg.turn_uid!=excluded.turn_uid "
      "OR chat_msg.fed_turn_uid!=excluded.fed_turn_uid "
      "OR excluded.updated_ms>chat_msg.updated_ms) "
      "AND NOT (chat_msg.status IN ('done','aborted','interrupted','error') "
      "AND excluded.status='streaming') "
      "AND NOT (chat_msg.queue_state IN ('DISPATCHED','SENT','WITHDRAWN') "
      "AND excluded.queue_state='QUEUED');",
      &pstS);
  if (DM_OK == iRc)
  {
    const char *pcThink = dm_json_str(pstR, "/thinking_text", NULL);
    const char *pcOriginDev = dm_json_str(pstR, "/origin_device_id", "");
    const char *pcQState =
        chat_sync__msg_clamp_queued_db(pstDb, i64ConvID, i64Seq, i64Created, i64Now, pcOriginDev,
                                       dm_json_str(pstR, "/queue_state", "SENT"), pcUid);
    int64 i64ThinkMs = dm_json_int(pstR, "/thinking_ms", 0);
    if (NULL == pcThink)
      pcThink = dm_json_str(pstR, "/thinking", "");
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    (void)dm_db_bind_int64(pstS, 2, i64ConvID);
    (void)dm_db_bind_int64(pstS, 3, i64Seq);
    (void)dm_db_bind_text(pstS, 4, dm_json_str(pstR, "/client_msg_id", ""), -1);
    (void)dm_db_bind_text(pstS, 5, pcSenderType, -1);
    (void)dm_db_bind_int64(pstS, 6, i64BotID);
    (void)dm_db_bind_text(pstS, 7, dm_json_str(pstR, "/msg_kind", "text"), -1);
    (void)dm_db_bind_text(pstS, 8, dm_json_str(pstR, "/body_text", ""), -1);
    (void)dm_db_bind_text(pstS, 9, pcCardUse, -1);
    (void)dm_db_bind_text(pstS, 10, dm_json_str(pstR, "/attachments_json", "[]"), -1);
    (void)dm_db_bind_text(pstS, 11, pcQState, -1);
    (void)dm_db_bind_int64(pstS, 12, dm_json_int(pstR, "/fed_turn_id", 0));
    (void)dm_db_bind_text(pstS, 13, dm_json_str(pstR, "/status", "done"), -1);
    (void)dm_db_bind_text(pstS, 14, pcOriginDev, -1);
    (void)dm_db_bind_int64(pstS, 15, i64Created);
    (void)dm_db_bind_int64(pstS, 16, dm_json_int(pstR, "/updated_ms", i64Created));
    (void)dm_db_bind_text(pstS, 17, (NULL != pcThink) ? pcThink : "", -1);
    (void)dm_db_bind_int64(pstS, 18, (i64ThinkMs > 0) ? i64ThinkMs : 0);
    (void)dm_db_bind_text(pstS, 19, dm_json_str(pstR, "/blocks_json", "[]"), -1);
    (void)dm_db_bind_int64(pstS, 20, dm_json_int(pstR, "/finished_at_ms", 0));
    (void)dm_db_bind_int64(pstS, 21, i64ReplyToLocal);
    (void)dm_db_bind_text(pstS, 22, dm_json_str(pstR, "/turn_uid", ""), -1);
    (void)dm_db_bind_text(pstS, 23, dm_json_str(pstR, "/fed_turn_uid", ""), -1);
    (void)dm_db_bind_int(pstS, 24, (DM_TRUE == bCardValid) ? 1 : 0);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
    iMsgChanged = (DM_OK == iRc) ? dm_db_changes(pstDb) : 0;
  }
  if (DM_OK == iRc)
  {
    chat_sync__msg_post_upsert_db(pstDb, i64ConvID, i64ProjID, i64Seq, i64Created, i64Now,
                                  pcSenderType, iMsgChanged, bShifted);
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

static int chat_sync__msg_del_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, "DELETE FROM chat_msg WHERE msg_uid=?1;", &pstS);
  (void)pvCtx;
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  return iRc;
}

static int chat_sync__msg_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                 dm_io void *pvCtx)
{
  (void)pvCtx;
  return chat_sync__digest_sql_capped_db(pstDb, "msg",
                                         "SELECT msg_uid FROM chat_msg ORDER BY msg_uid;",
                                         BF_SYNC_DIGEST_UID_CAP, pstOut);
}

static int chat_sync__msg_list_page_db(dm_in dm_db_st *pstDb, dm_in int64 i64AfterMs,
                                       dm_in const char *pcAfterUid, dm_in uint32 u32Limit,
                                       dm_out char **ppcUidsJsonOut, dm_out uint32 *pu32CountOut,
                                       dm_out int64 *pi64NextMsOut, dm_out char *pcNextUidOut,
                                       dm_in size_t uNextUidCap, dm_out bool_t *pbHasMoreOut,
                                       dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  bf_chat_strbuf_st stSb;
  const char *pcCursorUid = (NULL != pcAfterUid) ? pcAfterUid : "";
  uint32 u32Lim = (0u == u32Limit) ? 100u : u32Limit;
  uint32 u32Cnt = 0u;
  bool_t bFirstPage = ((i64AfterMs <= 0) && ('\0' == pcCursorUid[0])) ? DM_TRUE : DM_FALSE;
  bool_t bHasMore = DM_FALSE;
  int iRc = DM_OK;

  (void)pvCtx;
  if ((NULL == pstDb) || (NULL == ppcUidsJsonOut) || (NULL == pu32CountOut) ||
      (NULL == pi64NextMsOut) || (NULL == pcNextUidOut) || (0u == uNextUidCap) ||
      (NULL == pbHasMoreOut))
  {
    return DM_INVALID;
  }
  if (u32Lim > 500u)
  {
    u32Lim = 500u;
  }
  *ppcUidsJsonOut = NULL;
  *pu32CountOut = 0u;
  *pi64NextMsOut = 0;
  pcNextUidOut[0] = '\0';
  *pbHasMoreOut = DM_FALSE;

  bf_chat__sb_init(&stSb);
  if (DM_OK != bf_chat__sb_append_cstr(&stSb, "["))
  {
    return DM_ALLOC;
  }
  if (DM_TRUE == bFirstPage)
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT msg_uid, created_ms FROM chat_msg "
                     "ORDER BY created_ms ASC, msg_uid ASC LIMIT ?1;",
                     &pstS);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstS, 1, (int64)(u32Lim + 1u));
    }
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT msg_uid, created_ms FROM chat_msg "
                     "WHERE (created_ms, msg_uid) > (?1, ?2) "
                     "ORDER BY created_ms ASC, msg_uid ASC LIMIT ?3;",
                     &pstS);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstS, 1, i64AfterMs);
      (void)dm_db_bind_text(pstS, 2, pcCursorUid, -1);
      (void)dm_db_bind_int64(pstS, 3, (int64)(u32Lim + 1u));
    }
  }
  if (DM_OK != iRc)
  {
    bf_chat__sb_free(&stSb);
    return iRc;
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    const char *pcU = dm_db_col_text(pstS, 0);
    int64 i64Ms = dm_db_col_int64(pstS, 1);
    if (u32Cnt >= u32Lim)
    {
      bHasMore = DM_TRUE;
      iRc = DM_OK;
      break;
    }
    if ((NULL == pcU) || ('\0' == pcU[0]))
    {
      continue;
    }
    if (((u32Cnt > 0u) && (DM_OK != bf_chat__sb_append_cstr(&stSb, ","))) ||
        (DM_OK != bf_jbuf_append_json_str(&stSb, pcU)))
    {
      dm_db_finalize(pstS);
      bf_chat__sb_free(&stSb);
      return DM_ALLOC;
    }
    *pi64NextMsOut = i64Ms;
    bf_chat__copy_str(pcNextUidOut, uNextUidCap, pcU);
    u32Cnt++;
  }
  dm_db_finalize(pstS);
  if ((DM_OK != iRc) || (DM_OK != bf_chat__sb_append_cstr(&stSb, "]")))
  {
    bf_chat__sb_free(&stSb);
    return (DM_OK != iRc) ? iRc : DM_ALLOC;
  }
  *ppcUidsJsonOut = stSb.pcBuf;
  *pu32CountOut = u32Cnt;
  *pbHasMoreOut = bHasMore;
  return DM_OK;
}

void bf_chat__sync_after_commit(dm_in uint32 u32Cnt, dm_io void *pvCtx)
{
  uint16 u16Topic = (uint16)(uintptr_t)pvCtx;
  if ((u32Cnt > 0u) && (u16Topic > 0u))
  {
    bf_chat__emit_push(u16Topic, "sync", "{\"event\":\"sync\"}");
  }
}

void bf_chat__sync_register(void)
{
  bf_sync_entity_reg_st astRegs[2];
  uint32 u32I = 0u;

  bf_chat__sync_register_org_head();

  memset(astRegs, 0, sizeof(astRegs));
  astRegs[0].pcEntityType = "conv";
  astRegs[0].u32SchemaVer = 1u;
  astRegs[0].pfSerialize = chat_sync__conv_ser_db;
  astRegs[0].pfApply = chat_sync__conv_apply_db;
  astRegs[0].pfDelete = chat_sync__conv_del_db;
  astRegs[0].pfDigest = chat_sync__conv_dig_db;
  astRegs[0].pfAfterCommit = bf_chat__sync_after_commit;
  astRegs[0].pvCtx = (void *)(uintptr_t)3u; /* TOPIC_CONV */
  astRegs[0].bProjectScoped = DM_TRUE;
  astRegs[0].pfResolveProjUid = bf_chat__sync_resolve_conv_proj;

  astRegs[1].pcEntityType = "msg";
  astRegs[1].u32SchemaVer = 1u;
  astRegs[1].pfSerialize = chat_sync__msg_ser_db;
  astRegs[1].pfApply = chat_sync__msg_apply_db;
  astRegs[1].pfDelete = chat_sync__msg_del_db;
  astRegs[1].pfDigest = chat_sync__msg_dig_db;
  astRegs[1].pfAfterCommit = bf_chat__sync_after_commit;
  astRegs[1].pvCtx = (void *)(uintptr_t)4u; /* TOPIC_MSG */
  astRegs[1].bProjectScoped = DM_TRUE;
  astRegs[1].pfResolveProjUid = bf_chat__sync_resolve_msg_proj;
  astRegs[1].pfListPage = chat_sync__msg_list_page_db;

  for (u32I = 0u; u32I < 2u; u32I++)
  {
    (void)sync_register_entity(&astRegs[u32I]);
  }

  bf_chat__sync_register_org_mem();
}

bool_t bf_chat_sync_ref_db(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind, dm_in int iOp,
                           dm_in int64 i64LocalID, dm_in const char *pcUid, dm_out char *pcUidOut,
                           dm_in size_t uCap, dm_out int64 *pi64LocalIdOut)
{
  const char *pcTbl = NULL;
  const char *pcSqlUid = NULL;
  const char *pcSqlId = NULL;
  const char *pcSqlEx = NULL;
  dm_stmt_st *pstS = NULL;
  bool_t bOk = DM_FALSE;

  if (NULL == pstDb)
  {
    return DM_FALSE;
  }
  if (BF_SYNC_REF_CONV == eKind)
  {
    pcTbl = "chat_conv";
    pcSqlUid = "SELECT conv_uid FROM chat_conv WHERE id=?1;";
    pcSqlId = "SELECT id FROM chat_conv WHERE conv_uid=?1;";
    pcSqlEx = "SELECT 1 FROM chat_conv WHERE id=?1 AND conv_uid!='';";
  }
  else if (BF_SYNC_REF_BOT == eKind)
  {
    pcTbl = "chat_bot";
    pcSqlUid = "SELECT bot_uid FROM chat_bot WHERE id=?1;";
    pcSqlId = "SELECT id FROM chat_bot WHERE bot_uid=?1;";
    pcSqlEx = "SELECT 1 FROM chat_bot WHERE id=?1 AND bot_uid!='';";
  }
  else
  {
    return DM_FALSE;
  }
  if (0 == iOp)
  {
    if (DM_OK ==
        dm_db_prep(pstDb, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1;", &pstS))
    {
      (void)dm_db_bind_text(pstS, 1, pcTbl, -1);
      bOk = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
      dm_db_finalize(pstS);
    }
    return bOk;
  }
  if (1 == iOp)
  {
    if ((i64LocalID <= 0) || (NULL == pcUidOut) || (0u == uCap))
    {
      return DM_FALSE;
    }
    pcUidOut[0] = '\0';
    if (DM_OK == dm_db_prep(pstDb, pcSqlUid, &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, i64LocalID);
      if (DM_DB_ROW == dm_db_step(pstS))
      {
        const char *pcU = dm_db_col_text(pstS, 0);
        if ((NULL != pcU) && ('\0' != pcU[0]))
        {
          bf_str_copy(pcUidOut, uCap, pcU);
          bOk = DM_TRUE;
        }
      }
      dm_db_finalize(pstS);
    }
    return bOk;
  }
  if (2 == iOp)
  {
    if ((NULL == pcUid) || ('\0' == pcUid[0]) || (NULL == pi64LocalIdOut))
    {
      return DM_FALSE;
    }
    *pi64LocalIdOut = 0;
    if (DM_OK == dm_db_prep(pstDb, pcSqlId, &pstS))
    {
      (void)dm_db_bind_text(pstS, 1, pcUid, -1);
      if (DM_DB_ROW == dm_db_step(pstS))
      {
        int64 i64Id = dm_db_col_int64(pstS, 0);
        if (i64Id > 0)
        {
          *pi64LocalIdOut = i64Id;
          bOk = DM_TRUE;
        }
      }
      dm_db_finalize(pstS);
    }
    return bOk;
  }
  if ((3 == iOp) && (i64LocalID > 0) && (DM_OK == dm_db_prep(pstDb, pcSqlEx, &pstS)))
  {
    (void)dm_db_bind_int64(pstS, 1, i64LocalID);
    bOk = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
  }
  return bOk;
}

void bf_chat__sync_fallback_notify(dm_in const char *pcEntityType, dm_in const char *pcUid,
                                   dm_in const char *pcJsonOpt, dm_in bool_t bDelete)
{
  if (DM_TRUE == bDelete)
  {
    (void)sync_notify_delete(pcEntityType, pcUid);
  }
  else
  {
    (void)sync_notify_change(pcEntityType, pcUid, pcJsonOpt);
  }
}

void bf_chat__conv_cache_upsert(dm_in int64 i64ConvID, dm_in const char *pcConvUid)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;
  bool_t bEvicted = DM_FALSE;
  int64 i64EvictedID = 0;

  if ((i64ConvID <= 0) || (NULL == pcConvUid) || ('\0' == pcConvUid[0]))
  {
    return;
  }
  if (DM_TRUE == g_stBfChatMgr.bConvCacheMuInited)
  {
    dm_mutex_lock(&g_stBfChatMgr.stConvCacheMu);
  }
  for (u32I = 0u; u32I < BF_CHAT_CONV_CACHE_MAX; u32I++)
  {
    bf_chat_conv_uid_cache_st *pstC = &g_stBfChatMgr.astConvUidCache[u32I];
    if ((DM_TRUE == pstC->bUsed) &&
        ((pstC->i64ConvID == i64ConvID) || (0 == strcmp(pstC->acConvUID, pcConvUid))))
    {
      pstC->i64ConvID = i64ConvID;
      bf_chat__copy_str(pstC->acConvUID, sizeof(pstC->acConvUID), pcConvUid);
      if (DM_TRUE == g_stBfChatMgr.bConvCacheMuInited)
      {
        dm_mutex_unlock(&g_stBfChatMgr.stConvCacheMu);
      }
      return;
    }
    if ((DM_FALSE == pstC->bUsed) && (i32Free < 0))
    {
      i32Free = (int32)u32I;
    }
  }
  if (i32Free < 0)
  {
    uint32 u32Slot = g_stBfChatMgr.u32ConvCacheEvictCursor % BF_CHAT_CONV_CACHE_MAX;
    g_stBfChatMgr.u32ConvCacheEvictCursor = (u32Slot + 1u) % BF_CHAT_CONV_CACHE_MAX;
    i64EvictedID = g_stBfChatMgr.astConvUidCache[u32Slot].i64ConvID;
    i32Free = (int32)u32Slot;
    bEvicted = DM_TRUE;
  }
  {
    bf_chat_conv_uid_cache_st *pstC = &g_stBfChatMgr.astConvUidCache[i32Free];
    memset(pstC, 0, sizeof(*pstC));
    pstC->bUsed = DM_TRUE;
    pstC->i64ConvID = i64ConvID;
    bf_chat__copy_str(pstC->acConvUID, sizeof(pstC->acConvUID), pcConvUid);
  }
  if (DM_TRUE == g_stBfChatMgr.bConvCacheMuInited)
  {
    dm_mutex_unlock(&g_stBfChatMgr.stConvCacheMu);
  }
  if (DM_TRUE == bEvicted)
  {
    bf_dfx_ctx_st stDfx;
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "CONV_UID_CACHE_EVICT";
    stDfx.i64ConvID = i64ConvID;
    bf_dfx_log_emit_rl(DM_LOG_LEVEL_WARN, DM_LOG_MOD, __FILE__, __LINE__, &g_stConvUidEvictRlBkt,
                       BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx, "evicted_conv=%lld cap=%u",
                       (long long)i64EvictedID, (unsigned)BF_CHAT_CONV_CACHE_MAX);
  }
}

void bf_chat__bot_uid_cache_upsert(dm_in int64 i64BotID, dm_in const char *pcBotUid)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;
  bool_t bEvicted = DM_FALSE;
  int64 i64EvictedID = 0;

  if ((i64BotID <= 0) || (NULL == pcBotUid) || ('\0' == pcBotUid[0]))
  {
    return;
  }
  if (DM_TRUE == g_stBfChatMgr.bConvCacheMuInited)
  {
    dm_mutex_lock(&g_stBfChatMgr.stConvCacheMu);
  }
  for (u32I = 0u; u32I < BF_CHAT_BOT_UID_CACHE_MAX; u32I++)
  {
    bf_chat_bot_uid_cache_st *pstB = &g_stBfChatMgr.astBotUidCache[u32I];
    if ((DM_TRUE == pstB->bUsed) &&
        ((pstB->i64BotID == i64BotID) || (0 == strcmp(pstB->acBotUID, pcBotUid))))
    {
      pstB->i64BotID = i64BotID;
      bf_chat__copy_str(pstB->acBotUID, sizeof(pstB->acBotUID), pcBotUid);
      if (DM_TRUE == g_stBfChatMgr.bConvCacheMuInited)
      {
        dm_mutex_unlock(&g_stBfChatMgr.stConvCacheMu);
      }
      return;
    }
    if ((DM_FALSE == pstB->bUsed) && (i32Free < 0))
    {
      i32Free = (int32)u32I;
    }
  }
  if (i32Free < 0)
  {
    uint32 u32Slot = g_stBfChatMgr.u32BotUidEvictCursor % BF_CHAT_BOT_UID_CACHE_MAX;
    g_stBfChatMgr.u32BotUidEvictCursor = (u32Slot + 1u) % BF_CHAT_BOT_UID_CACHE_MAX;
    i64EvictedID = g_stBfChatMgr.astBotUidCache[u32Slot].i64BotID;
    i32Free = (int32)u32Slot;
    bEvicted = DM_TRUE;
  }
  {
    bf_chat_bot_uid_cache_st *pstB = &g_stBfChatMgr.astBotUidCache[i32Free];
    memset(pstB, 0, sizeof(*pstB));
    pstB->bUsed = DM_TRUE;
    pstB->i64BotID = i64BotID;
    bf_chat__copy_str(pstB->acBotUID, sizeof(pstB->acBotUID), pcBotUid);
  }
  if (DM_TRUE == g_stBfChatMgr.bConvCacheMuInited)
  {
    dm_mutex_unlock(&g_stBfChatMgr.stConvCacheMu);
  }
  if (DM_TRUE == bEvicted)
  {
    bf_dfx_ctx_st stDfx;
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "BOT_UID_CACHE_EVICT";
    stDfx.i64BotID = i64BotID;
    bf_dfx_log_emit_rl(DM_LOG_LEVEL_WARN, DM_LOG_MOD, __FILE__, __LINE__, &g_stBotUidEvictRlBkt,
                       BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx, "evicted_bot=%lld cap=%u",
                       (long long)i64EvictedID, (unsigned)BF_CHAT_BOT_UID_CACHE_MAX);
  }
}

void bf_chat__conv_cache_remove_uid(dm_in const char *pcConvUid)
{
  uint32 u32I = 0u;

  if ((NULL == pcConvUid) || ('\0' == pcConvUid[0]))
  {
    return;
  }
  if (DM_TRUE == g_stBfChatMgr.bConvCacheMuInited)
  {
    dm_mutex_lock(&g_stBfChatMgr.stConvCacheMu);
  }
  for (u32I = 0u; u32I < BF_CHAT_CONV_CACHE_MAX; u32I++)
  {
    bf_chat_conv_uid_cache_st *pstC = &g_stBfChatMgr.astConvUidCache[u32I];
    if ((DM_TRUE == pstC->bUsed) && (0 == strcmp(pstC->acConvUID, pcConvUid)))
    {
      memset(pstC, 0, sizeof(*pstC));
      break;
    }
  }
  if (DM_TRUE == g_stBfChatMgr.bConvCacheMuInited)
  {
    dm_mutex_unlock(&g_stBfChatMgr.stConvCacheMu);
  }
}

int bf_chat_conv_get_uid_cached(dm_in int64 i64ConvID, dm_out char *pcUidOut, dm_in size_t uCap)
{
  uint32 u32I = 0u;
  int iRc = DM_NOT_FOUND;

  if ((NULL == pcUidOut) || (0u == uCap) || (i64ConvID <= 0))
  {
    return DM_INVALID;
  }
  pcUidOut[0] = '\0';
  if (DM_TRUE == g_stBfChatMgr.bConvCacheMuInited)
  {
    dm_mutex_lock(&g_stBfChatMgr.stConvCacheMu);
  }
  for (u32I = 0u; u32I < BF_CHAT_CONV_CACHE_MAX; u32I++)
  {
    const bf_chat_conv_uid_cache_st *pstC = &g_stBfChatMgr.astConvUidCache[u32I];
    if ((DM_TRUE == pstC->bUsed) && (pstC->i64ConvID == i64ConvID) && ('\0' != pstC->acConvUID[0]))
    {
      bf_chat__copy_str(pcUidOut, uCap, pstC->acConvUID);
      iRc = DM_OK;
      break;
    }
  }
  if (DM_TRUE == g_stBfChatMgr.bConvCacheMuInited)
  {
    dm_mutex_unlock(&g_stBfChatMgr.stConvCacheMu);
  }
  return iRc;
}

int64 bf_chat_conv_find_id_by_uid_cached(dm_in const char *pcConvUid)
{
  uint32 u32I = 0u;
  int64 i64ID = 0;

  if ((NULL == pcConvUid) || ('\0' == pcConvUid[0]))
  {
    return 0;
  }
  if (DM_TRUE == g_stBfChatMgr.bConvCacheMuInited)
  {
    dm_mutex_lock(&g_stBfChatMgr.stConvCacheMu);
  }
  for (u32I = 0u; u32I < BF_CHAT_CONV_CACHE_MAX; u32I++)
  {
    const bf_chat_conv_uid_cache_st *pstC = &g_stBfChatMgr.astConvUidCache[u32I];
    if ((DM_TRUE == pstC->bUsed) && (0 == strcmp(pstC->acConvUID, pcConvUid)))
    {
      i64ID = pstC->i64ConvID;
      break;
    }
  }
  if (DM_TRUE == g_stBfChatMgr.bConvCacheMuInited)
  {
    dm_mutex_unlock(&g_stBfChatMgr.stConvCacheMu);
  }
  return i64ID;
}
