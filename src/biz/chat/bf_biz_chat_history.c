/**
 ******************************************************************************
 * @file    bf_biz_chat_history.c
 * @brief   B2 排队列表、历史分页、消息搜索（严格排除 WITHDRAWN）、续跑与轮次收口。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.hist"

#include "bf_biz_chat_priv.h"
#include "bf_biz_chat_stream_msg.h"
#include "svc/push/bf_svc_push.h"

#include <dm.h>
#include <dm/json.h>
#include <dm/log.h>

#include <math.h>
#include <stdio.h>
#include <string.h>

/* ======================== 4. queue_list / history / search（排除 WITHDRAWN）
 * ======================== */

typedef struct msg_list_job
{
  bool_t bWantTelemetry;
  int64 i64ConvID;
  int64 i64BeforeSeq;
  uint32 u32Limit;
  bf_chat_msg_st *pastMsgs;
  uint32 u32Count;
  bool_t bHasMore;
  bf_chat_conv_telemetry_st stTelemetry;
  bf_chat_msg_list_cb pfDone;
  bf_chat_msg_history_ex_cb pfDoneEx;
  void *pvUser;
} msg_list_job_st;

static void bf_chat__fill_msg_from_stmt(dm_in dm_stmt_st *pstStmt, dm_out bf_chat_msg_st *pstM)
{
  pstM->i64ID = dm_db_col_int64(pstStmt, 0);
  bf_chat__copy_str(pstM->acMsgUID, sizeof(pstM->acMsgUID), dm_db_col_text(pstStmt, 1));
  pstM->i64ConvID = dm_db_col_int64(pstStmt, 2);
  pstM->i64ConvSeq = dm_db_col_int64(pstStmt, 3);
  bf_chat__copy_str(pstM->acClientMsgID, sizeof(pstM->acClientMsgID), dm_db_col_text(pstStmt, 4));
  bf_chat__copy_str(pstM->acSenderType, sizeof(pstM->acSenderType), dm_db_col_text(pstStmt, 5));
  pstM->i64SenderBotID = dm_db_col_int64(pstStmt, 6);
  bf_chat__copy_str(pstM->acMsgKind, sizeof(pstM->acMsgKind), dm_db_col_text(pstStmt, 7));
  pstM->pcBodyText = bf_chat__strdup(dm_db_col_text(pstStmt, 8));
  pstM->pcCardJson = bf_chat__strdup(dm_db_col_text(pstStmt, 9));
  pstM->pcAttachmentsJson = bf_chat__strdup(dm_db_col_text(pstStmt, 10));
  pstM->eQueueState = bf_chat__qstate_parse(dm_db_col_text(pstStmt, 11));
  pstM->i64ReplyToMsgID = dm_db_col_int64(pstStmt, 12);
  pstM->i64FedTurnID = dm_db_col_int64(pstStmt, 13);
  pstM->i64TurnID = dm_db_col_int64(pstStmt, 14);
  bf_chat__copy_str(pstM->acStatus, sizeof(pstM->acStatus), dm_db_col_text(pstStmt, 15));
  bf_chat__copy_str(pstM->acOriginDeviceID, sizeof(pstM->acOriginDeviceID),
                    dm_db_col_text(pstStmt, 16));
  pstM->i64CreatedMs = dm_db_col_int64(pstStmt, 17);
  pstM->i64UpdatedMs = dm_db_col_int64(pstStmt, 18);
  pstM->pcThinkingText = bf_chat__strdup(dm_db_col_text(pstStmt, 19));
  pstM->i64ThinkingMs = dm_db_col_int64(pstStmt, 20);
  bf_chat__timeline_fill_msg_cols(pstStmt, 21, 22, pstM);
  bf_chat__copy_str(pstM->acTurnUID, sizeof(pstM->acTurnUID), dm_db_col_text(pstStmt, 23));
  bf_chat__copy_str(pstM->acFedTurnUID, sizeof(pstM->acFedTurnUID), dm_db_col_text(pstStmt, 24));
}

static int bf_chat__msg_list_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  msg_list_job_st *pstJ = (msg_list_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cap = pstJ->u32Limit + 1u;
  int iRc = DM_OK;

  pstJ->pastMsgs =
      (bf_chat_msg_st *)dm_calloc_tag(u32Cap, sizeof(bf_chat_msg_st), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->pastMsgs)
  {
    return DM_ALLOC;
  }

  /* history: 排除 WITHDRAWN，保留 status='streaming' 单源权威行，按 conv_seq ASC 返回 */
  iRc = dm_db_prep(pstDb,
                   "SELECT id, msg_uid, conv_id, conv_seq, client_msg_id, sender_type, "
                   "       sender_bot_id, msg_kind, body_text, card_json, attachments_json, "
                   "       queue_state, reply_to_msg_id, fed_turn_id, turn_id, status, "
                   "       origin_device_id, created_ms, updated_ms, thinking_text, thinking_ms, "
                   "       blocks_json, finished_at_ms, turn_uid, fed_turn_uid "
                   "FROM chat_msg "
                   "WHERE conv_id=?1 AND queue_state != 'WITHDRAWN' "
                   "  AND (?2 <= 0 OR conv_seq < ?2) "
                   "ORDER BY conv_seq DESC LIMIT ?3;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ConvID);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64BeforeSeq);
    (void)dm_db_bind_int(pstStmt, 3, (int)(pstJ->u32Limit + 1u));
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }

  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (pstJ->u32Count < u32Cap))
  {
    bf_chat__fill_msg_from_stmt(pstStmt, &pstJ->pastMsgs[pstJ->u32Count++]);
  }
  dm_db_finalize(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    iRc = DM_OK;
  }

  if (DM_OK == iRc)
  {
    uint32 u32L = 0u;
    uint32 u32R = 0u;
    if (pstJ->u32Count > pstJ->u32Limit)
    {
      pstJ->bHasMore = DM_TRUE;
      bf_chat_msg_free_fields(&pstJ->pastMsgs[pstJ->u32Limit]);
      pstJ->u32Count = pstJ->u32Limit;
    }
    /* 反转为严格 conv_seq ASC */
    if (pstJ->u32Count > 1u)
    {
      u32L = 0u;
      u32R = pstJ->u32Count - 1u;
      while (u32L < u32R)
      {
        bf_chat_msg_st stTmp = pstJ->pastMsgs[u32L];
        pstJ->pastMsgs[u32L] = pstJ->pastMsgs[u32R];
        pstJ->pastMsgs[u32R] = stTmp;
        u32L++;
        u32R--;
      }
    }
    if ((DM_TRUE == pstJ->bWantTelemetry) && (pstJ->i64BeforeSeq <= 0))
    {
      bf_chat__db_load_conv_telemetry(pstDb, pstJ->i64ConvID, &pstJ->stTelemetry);
    }
  }
  return iRc;
}

static void bf_chat__msg_list_done(dm_in int iRc, dm_io void *pvUser)
{
  msg_list_job_st *pstJ = (msg_list_job_st *)pvUser;
  uint32 u32I = 0u;
  if (NULL != pstJ->pfDoneEx)
  {
    pstJ->pfDoneEx(iRc, pstJ->pastMsgs, pstJ->u32Count, pstJ->bHasMore,
                   (DM_TRUE == pstJ->bWantTelemetry) ? &pstJ->stTelemetry : NULL, pstJ->pvUser);
  }
  else if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pastMsgs, pstJ->u32Count, pstJ->bHasMore, pstJ->pvUser);
  }
  if (NULL != pstJ->pastMsgs)
  {
    for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
    {
      bf_chat_msg_free_fields(&pstJ->pastMsgs[u32I]);
    }
    dm_free_tag(pstJ->pastMsgs);
  }
  dm_free_tag(pstJ);
}

int bf_chat_msg_history(dm_in int64 i64ConvID, dm_in int64 i64BeforeSeq, dm_in uint32 u32Limit,
                        dm_in bf_chat_msg_list_cb pfDone, dm_io void *pvUser)
{
  msg_list_job_st *pstJ = NULL;
  uint32 u32Lim = (0u == u32Limit) ? 50u : u32Limit;
  int iRc = DM_OK;

  if (i64ConvID <= 0)
  {
    return DM_INVALID;
  }
  if (u32Lim > BF_CHAT_HISTORY_LIMIT_MAX)
  {
    u32Lim = BF_CHAT_HISTORY_LIMIT_MAX;
  }
  pstJ = (msg_list_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ConvID = i64ConvID;
  pstJ->i64BeforeSeq = i64BeforeSeq;
  pstJ->u32Limit = u32Lim;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__msg_list_db_job, bf_chat__msg_list_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat_msg_history_ex(dm_in int64 i64ConvID, dm_in int64 i64BeforeSeq, dm_in uint32 u32Limit,
                           dm_in bf_chat_msg_history_ex_cb pfDone, dm_io void *pvUser)
{
  msg_list_job_st *pstJ = NULL;
  uint32 u32Lim = (0u == u32Limit) ? 50u : u32Limit;
  int iRc = DM_OK;

  if (i64ConvID <= 0)
  {
    return DM_INVALID;
  }
  if (u32Lim > BF_CHAT_HISTORY_LIMIT_MAX)
  {
    u32Lim = BF_CHAT_HISTORY_LIMIT_MAX;
  }
  pstJ = (msg_list_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->bWantTelemetry = DM_TRUE;
  pstJ->i64ConvID = i64ConvID;
  pstJ->i64BeforeSeq = i64BeforeSeq;
  pstJ->u32Limit = u32Lim;
  pstJ->pfDoneEx = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__msg_list_db_job, bf_chat__msg_list_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct msg_search_job
{
  int64 i64ProjID;
  int64 i64ConvID;
  char acPattern[256];
  uint32 u32Limit;
  uint32 u32Offset;
  bf_chat_search_item_st *pastItems;
  uint32 u32Count;
  int64 i64Total;
  bf_chat_search_cb pfDone;
  void *pvUser;
} msg_search_job_st;

static int bf_chat__msg_search_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  msg_search_job_st *pstJ = (msg_search_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  pstJ->pastItems = (bf_chat_search_item_st *)dm_calloc_tag(
      pstJ->u32Limit, sizeof(bf_chat_search_item_st), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->pastItems)
  {
    return DM_ALLOC;
  }

  /* 严格排除 WITHDRAWN 与运行期 streaming 消息 */
  iRc = dm_db_prep(pstDb,
                   "SELECT COUNT(1) FROM chat_msg m "
                   "JOIN chat_conv c ON c.id = m.conv_id "
                   "WHERE m.queue_state != 'WITHDRAWN' AND m.status != 'streaming' "
                   "  AND (?1 <= 0 OR c.proj_id = ?1) "
                   "  AND (?2 <= 0 OR m.conv_id = ?2) "
                   "  AND m.body_text LIKE ?3 ESCAPE '\\';",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ConvID);
  (void)dm_db_bind_text(pstStmt, 3, pstJ->acPattern, -1);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    pstJ->i64Total = dm_db_col_int64(pstStmt, 0);
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  iRc = dm_db_prep(pstDb,
                   "SELECT m.id, m.conv_id, m.conv_seq, m.body_text, m.created_ms "
                   "FROM chat_msg m "
                   "JOIN chat_conv c ON c.id = m.conv_id "
                   "WHERE m.queue_state != 'WITHDRAWN' AND m.status != 'streaming' "
                   "  AND (?1 <= 0 OR c.proj_id = ?1) "
                   "  AND (?2 <= 0 OR m.conv_id = ?2) "
                   "  AND m.body_text LIKE ?3 ESCAPE '\\' "
                   "ORDER BY m.created_ms DESC, m.conv_seq DESC LIMIT ?4 OFFSET ?5;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ConvID);
  (void)dm_db_bind_text(pstStmt, 3, pstJ->acPattern, -1);
  (void)dm_db_bind_int(pstStmt, 4, (int)pstJ->u32Limit);
  (void)dm_db_bind_int(pstStmt, 5, (int)pstJ->u32Offset);

  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (pstJ->u32Count < pstJ->u32Limit))
  {
    bf_chat_search_item_st *pstIt = &pstJ->pastItems[pstJ->u32Count++];
    pstIt->i64MsgID = dm_db_col_int64(pstStmt, 0);
    pstIt->i64ConvID = dm_db_col_int64(pstStmt, 1);
    pstIt->i64ConvSeq = dm_db_col_int64(pstStmt, 2);
    bf_chat__utf8_prefix(dm_db_col_text(pstStmt, 3), 80u, pstIt->acSnippet,
                         sizeof(pstIt->acSnippet));
    pstIt->i64CreatedMs = dm_db_col_int64(pstStmt, 4);
  }
  dm_db_finalize(pstStmt);
  return (DM_DB_ROW == iRc) ? DM_OK : iRc;
}

static void bf_chat__msg_search_done(dm_in int iRc, dm_io void *pvUser)
{
  msg_search_job_st *pstJ = (msg_search_job_st *)pvUser;
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pastItems, pstJ->u32Count, pstJ->i64Total, pstJ->pvUser);
  }
  if (NULL != pstJ->pastItems)
  {
    dm_free_tag(pstJ->pastItems);
  }
  dm_free_tag(pstJ);
}

int bf_chat_msg_search(dm_in int64 i64ProjID, dm_in int64 i64ConvID, dm_in const char *pcQuery,
                       dm_in uint32 u32Limit, dm_in uint32 u32Offset,
                       dm_in bf_chat_search_cb pfDone, dm_io void *pvUser)
{
  msg_search_job_st *pstJ = NULL;
  size_t uOut = 0u;
  const char *pcP = pcQuery;
  uint32 u32Lim = (0u == u32Limit) ? 20u : u32Limit;
  int iRc = DM_OK;

  if (bf_chat__str_blank(pcQuery))
  {
    return DM_INVALID;
  }
  if (u32Lim > BF_CHAT_SEARCH_LIMIT_MAX)
  {
    u32Lim = BF_CHAT_SEARCH_LIMIT_MAX;
  }

  pstJ = (msg_search_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  pstJ->i64ConvID = i64ConvID;
  pstJ->u32Limit = u32Lim;
  pstJ->u32Offset = u32Offset;
  pstJ->acPattern[uOut++] = '%';
  while (('\0' != *pcP) && (uOut + 3u < sizeof(pstJ->acPattern)))
  {
    if (('%' == *pcP) || ('_' == *pcP) || ('\\' == *pcP))
    {
      pstJ->acPattern[uOut++] = '\\';
    }
    pstJ->acPattern[uOut++] = *pcP++;
  }
  pstJ->acPattern[uOut++] = '%';
  pstJ->acPattern[uOut] = '\0';
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(bf_chat__msg_search_db_job, bf_chat__msg_search_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== 5. chat.msg.continue & turn finish/cancel ======================== */

static bool_t bf_chat__is_hex_char(dm_in char c)
{
  return (((c >= '0') && (c <= '9')) || ((c >= 'a') && (c <= 'f')) || ((c >= 'A') && (c <= 'F')))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf_chat__parse_canonical_turn_uid(dm_in const char *pcUid,
                                                dm_out char *pcOriginDevOut, dm_in size_t uDevCap)
{
  const char *pcC1 = NULL;
  const char *pcC2 = NULL;
  const char *pcC3 = NULL;
  const char *pcP = NULL;
  size_t uDevLen = 0u;
  size_t uUuidLen = 0u;
  size_t uI = 0u;

  if ((NULL == pcUid) || (NULL == pcOriginDevOut) || (uDevCap < 2u))
  {
    return DM_FALSE;
  }
  pcOriginDevOut[0] = '\0';
  pcC1 = strchr(pcUid, ':');
  if ((NULL == pcC1) || (pcC1 == pcUid))
  {
    return DM_FALSE;
  }
  uDevLen = (size_t)(pcC1 - pcUid);
  if (uDevLen >= uDevCap)
  {
    return DM_FALSE;
  }
  pcC2 = strchr(pcC1 + 1, ':');
  if ((NULL == pcC2) || (pcC2 == pcC1 + 1))
  {
    return DM_FALSE;
  }
  for (pcP = pcC1 + 1; pcP < pcC2; pcP++)
  {
    if ((*pcP < '0') || (*pcP > '9'))
    {
      return DM_FALSE;
    }
  }
  pcC3 = strchr(pcC2 + 1, ':');
  if ((NULL == pcC3) || (pcC3 == pcC2 + 1))
  {
    return DM_FALSE;
  }
  for (pcP = pcC2 + 1; pcP < pcC3; pcP++)
  {
    if ((*pcP < '0') || (*pcP > '9'))
    {
      return DM_FALSE;
    }
  }
  pcP = pcC3 + 1;
  uUuidLen = strlen(pcP);
  if (36u != uUuidLen)
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < 36u; uI++)
  {
    if ((8u == uI) || (13u == uI) || (18u == uI) || (23u == uI))
    {
      if ('-' != pcP[uI])
      {
        return DM_FALSE;
      }
    }
    else if (DM_FALSE == bf_chat__is_hex_char(pcP[uI]))
    {
      return DM_FALSE;
    }
  }
  memcpy(pcOriginDevOut, pcUid, uDevLen);
  pcOriginDevOut[uDevLen] = '\0';
  return DM_TRUE;
}

static bool_t bf_chat__db_is_known_cluster_dev(dm_in dm_db_st *pstDb,
                                               dm_in const bf_chat_rt_snap_st *pstSnap,
                                               dm_in const char *pcDev)
{
  dm_stmt_st *pstS = NULL;
  uint32 u32I = 0u;
  bool_t bFound = DM_FALSE;

  if ((NULL == pcDev) || ('\0' == pcDev[0]))
  {
    return DM_FALSE;
  }
  if (NULL != pstSnap)
  {
    for (u32I = 0u; u32I < pstSnap->u32DevCount; u32I++)
    {
      if (0 == strcmp(pstSnap->astDevs[u32I].acDeviceID, pcDev))
      {
        return DM_TRUE;
      }
    }
  }
  if ((NULL != pstDb) &&
      (DM_OK ==
       dm_db_prep(pstDb, "SELECT 1 FROM chat_bot WHERE exec_device_id=?1 LIMIT 1;", &pstS)))
  {
    (void)dm_db_bind_text(pstS, 1, pcDev, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      bFound = DM_TRUE;
    }
    dm_db_finalize(pstS);
  }
  return bFound;
}

static bool_t bf_chat__db_exists_newer_turn_or_msg(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                                   dm_in int64 i64RefMs, dm_in int64 i64RefSeq,
                                                   dm_in const char *pcTargetTurnUid)
{
  dm_stmt_st *pstS = NULL;
  bool_t bSuperseded = DM_FALSE;

  if ((i64RefMs > 0) &&
      (DM_OK == dm_db_prep(pstDb,
                           "SELECT 1 FROM chat_turn WHERE conv_id=?1 AND started_ms > ?2 LIMIT 1;",
                           &pstS)))
  {
    (void)dm_db_bind_int64(pstS, 1, i64ConvID);
    (void)dm_db_bind_int64(pstS, 2, i64RefMs);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      bSuperseded = DM_TRUE;
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_TRUE == bSuperseded)
  {
    return DM_TRUE;
  }
  if (i64RefSeq > 0)
  {
    if (DM_OK == dm_db_prep(pstDb,
                            "SELECT 1 FROM chat_msg WHERE conv_id=?1 AND conv_seq > ?2 "
                            "AND turn_uid != '' AND turn_uid != ?3 LIMIT 1;",
                            &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, i64ConvID);
      (void)dm_db_bind_int64(pstS, 2, i64RefSeq);
      (void)dm_db_bind_text(pstS, 3, pcTargetTurnUid, -1);
      if (DM_DB_ROW == dm_db_step(pstS))
      {
        bSuperseded = DM_TRUE;
      }
      dm_db_finalize(pstS);
    }
  }
  else if (i64RefMs > 0)
  {
    if (DM_OK == dm_db_prep(pstDb,
                            "SELECT 1 FROM chat_msg WHERE conv_id=?1 AND created_ms > ?2 "
                            "AND turn_uid != '' AND turn_uid != ?3 LIMIT 1;",
                            &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, i64ConvID);
      (void)dm_db_bind_int64(pstS, 2, i64RefMs);
      (void)dm_db_bind_text(pstS, 3, pcTargetTurnUid, -1);
      if (DM_DB_ROW == dm_db_step(pstS))
      {
        bSuperseded = DM_TRUE;
      }
      dm_db_finalize(pstS);
    }
  }
  return bSuperseded;
}

bool_t bf_chat__db_target_turn_superseded(dm_in dm_db_st *pstDb,
                                          dm_in const bf_chat_rt_snap_st *pstSnap,
                                          dm_in int64 i64ConvID, dm_in const char *pcTargetTurnUid)
{
  dm_stmt_st *pstS = NULL;
  int64 i64TargetID = 0;
  int64 i64MsgCreatedMs = 0;
  int64 i64MsgSeq = 0;
  char acOriginDev[BF_CHAT_DEV_CAP];
  bool_t bSuperseded = DM_FALSE;

  if ((NULL == pstDb) || (i64ConvID <= 0) || (NULL == pcTargetTurnUid) ||
      ('\0' == pcTargetTurnUid[0]))
  {
    return DM_FALSE;
  }
  /* Tier 1 (fast path): exact match in Primary-local chat_turn */
  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT id FROM chat_turn WHERE conv_id=?1 AND turn_uid=?2;", &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64ConvID);
    (void)dm_db_bind_text(pstS, 2, pcTargetTurnUid, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      i64TargetID = dm_db_col_int64(pstS, 0);
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (i64TargetID > 0)
  {
    if (DM_OK ==
        dm_db_prep(pstDb, "SELECT 1 FROM chat_turn WHERE conv_id=?1 AND id > ?2 LIMIT 1;", &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, i64ConvID);
      (void)dm_db_bind_int64(pstS, 2, i64TargetID);
      if (DM_DB_ROW == dm_db_step(pstS))
      {
        bSuperseded = DM_TRUE;
      }
      dm_db_finalize(pstS);
    }
    return bSuperseded;
  }
  /* Tier 2 (BF-1135): cross-Primary failover synced chat_msg fallback */
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT COALESCE(MAX(created_ms),0), COALESCE(MAX(conv_seq),0) "
                          "FROM chat_msg WHERE conv_id=?1 AND turn_uid=?2;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64ConvID);
    (void)dm_db_bind_text(pstS, 2, pcTargetTurnUid, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      i64MsgCreatedMs = dm_db_col_int64(pstS, 0);
      i64MsgSeq = dm_db_col_int64(pstS, 1);
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if ((i64MsgCreatedMs > 0) || (i64MsgSeq > 0))
  {
    return bf_chat__db_exists_newer_turn_or_msg(pstDb, i64ConvID, i64MsgCreatedMs, i64MsgSeq,
                                                pcTargetTurnUid);
  }
  /* Tier 3 (BF-1135): failover unsynced chat_msg fallback (strict PEER-attested guard) */
  if ((NULL == pstSnap) || ('\0' == pstSnap->acLocalDeviceID[0]) ||
      (pstSnap->i64TargetTurnStartedMs <= 0))
  {
    return DM_TRUE;
  }
  if (DM_FALSE ==
      bf_chat__parse_canonical_turn_uid(pcTargetTurnUid, acOriginDev, sizeof(acOriginDev)))
  {
    return DM_TRUE;
  }
  if (0 == strcmp(acOriginDev, pstSnap->acLocalDeviceID))
  {
    return DM_TRUE;
  }
  if (DM_FALSE == bf_chat__db_is_known_cluster_dev(pstDb, pstSnap, acOriginDev))
  {
    return DM_TRUE;
  }
  return bf_chat__db_exists_newer_turn_or_msg(pstDb, i64ConvID, pstSnap->i64TargetTurnStartedMs, 0,
                                              pcTargetTurnUid);
}

typedef struct turn_started_ms_job
{
  int64 i64ConvID;
  char acTargetTurnUid[128];
  int64 i64StartedMs;
  bf_chat_id_cb pfDone;
  void *pvUser;
} turn_started_ms_job_st;

static void bf_chat__turn_started_ms_done(dm_in int iRc, dm_io void *pvUser)
{
  turn_started_ms_job_st *pstJ = (turn_started_ms_job_st *)pvUser;
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->i64StartedMs, NULL, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

static int bf_chat__turn_started_ms_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  turn_started_ms_job_st *pstJ = (turn_started_ms_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;

  pstJ->i64StartedMs = 0;
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT started_ms FROM chat_turn "
                          "WHERE conv_id=?1 AND turn_uid=?2 ORDER BY id DESC LIMIT 1;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, pstJ->i64ConvID);
    (void)dm_db_bind_text(pstS, 2, pstJ->acTargetTurnUid, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      pstJ->i64StartedMs = dm_db_col_int64(pstS, 0);
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (pstJ->i64StartedMs <= 0)
  {
    if (DM_OK == dm_db_prep(pstDb,
                            "SELECT COALESCE(MAX(created_ms),0) FROM chat_msg "
                            "WHERE conv_id=?1 AND turn_uid=?2;",
                            &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, pstJ->i64ConvID);
      (void)dm_db_bind_text(pstS, 2, pstJ->acTargetTurnUid, -1);
      if (DM_DB_ROW == dm_db_step(pstS))
      {
        pstJ->i64StartedMs = dm_db_col_int64(pstS, 0);
      }
      dm_db_finalize(pstS);
    }
  }
  return DM_OK;
}

int bf_chat_turn_get_started_ms_async(dm_in int64 i64ConvID, dm_in const char *pcTargetTurnUid,
                                      dm_in bf_chat_id_cb pfDone, dm_io void *pvUser)
{
  turn_started_ms_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64ConvID <= 0) || (NULL == pcTargetTurnUid) || ('\0' == pcTargetTurnUid[0]))
  {
    return DM_INVALID;
  }
  pstJ = (turn_started_ms_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ConvID = i64ConvID;
  bf_chat__copy_str(pstJ->acTargetTurnUid, sizeof(pstJ->acTargetTurnUid), pcTargetTurnUid);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__turn_started_ms_db_job, bf_chat__turn_started_ms_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct continue_job
{
  int64 i64ConvID;
  int64 i64BotID;
  char acTargetTurnUid[128];
  bf_chat_rt_snap_st stSnap;
  bf_chat_dispatch_out_st stOut;
  bf_chat_dispatch_cb pfDone;
  void *pvUser;
} continue_job_st;

static void bf_chat__continue_done(dm_in int iRc, dm_io void *pvUser)
{
  continue_job_st *pstJ = (continue_job_st *)pvUser;
  if ((DM_OK == iRc) && (pstJ->stOut.i64TurnID > 0))
  {
    if (NULL != g_stBfChatMgr.stHooks.pfOnDispatch)
    {
      bf_push_presence_set_st stPres = {.i64BotID = pstJ->stOut.i64BotID,
                                        .eState = BF_BOT_ST_STARTING,
                                        .i64ActiveTurnID = pstJ->stOut.i64TurnID,
                                        .i64ActiveConvID = pstJ->stOut.i64ConvID,
                                        .pcBotUID = pstJ->stOut.acBotUID,
                                        .pcActiveTurnUID = pstJ->stOut.acTurnUID,
                                        .pcActiveConvUID = pstJ->stOut.acConvUID,
                                        .pcExecDeviceID = pstJ->stOut.acExecDeviceID};
      bf_chat__cache_set_active_turn(pstJ->stOut.i64BotID, pstJ->stOut.i64TurnID,
                                     pstJ->stOut.i64ConvID);
      bf_chat_mailbox_mark_active(pstJ->stOut.i64BotID, pstJ->stOut.acBotUID, pstJ->stOut.i64TurnID,
                                  pstJ->stOut.acTurnUID, pstJ->stOut.i64ConvID,
                                  pstJ->stOut.acExecDeviceID);
      (void)push_presence_set(&stPres);
      g_stBfChatMgr.stHooks.pfOnDispatch(&pstJ->stOut, g_stBfChatMgr.stHooks.pvUser);
    }
    else
    {
      (void)bf_chat_turn_cancel(pstJ->stOut.i64TurnID, pstJ->stOut.i64BotID, NULL, NULL);
      pstJ->stOut.i64TurnID = 0;
      iRc = DM_UNSUPPORTED;
    }
  }
  if (NULL != pstJ->pfDone)
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  bf_chat_dispatch_out_free(&pstJ->stOut);
  dm_free_tag(pstJ);
}

static int bf_chat__msg_continue_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  continue_job_st *pstJ = (continue_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  bool_t bDissolved = DM_FALSE;
  int64 i64ProjID = 0;
  bf_chat_bot_st stBot;
  bf_chat_mb_admit_out_st stAdmit;
  int64 i64Now = bf_now_utc_ms();
  char acRand[BF_CHAT_UID_CAP];
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
    return iRc;

  iRc = bf_chat__db_is_conv_dissolved(pstDb, pstJ->i64ConvID, &bDissolved, &i64ProjID, NULL, 0u);
  if ((DM_OK == iRc) && bDissolved)
    iRc = BF_CHAT_E_DISSOLVED;
  if (DM_OK == iRc)
    iRc = bf_chat__db_load_bot(pstDb, pstJ->i64BotID, &stBot);
  if ((DM_OK == iRc) && bf_chat__snap_bot_paused(&pstJ->stSnap, pstJ->i64BotID))
    iRc = BF_CHAT_E_PAUSED;
  if ((DM_OK == iRc) && !bf_chat__snap_dev_online(&pstJ->stSnap, stBot.acExecDeviceID))
    iRc = BF_CHAT_E_EXEC_OFFLINE;
  if (DM_OK == iRc)
  {
    (void)bf_chat_mailbox_admit_db(pstDb, &pstJ->stSnap, pstJ->i64BotID, pstJ->i64ConvID,
                                   BF_MB_INTENT_CONTINUE, pstJ->acTargetTurnUid, i64Now, &stAdmit);
    if (BF_MB_ACT_LAUNCH != stAdmit.eAction)
      iRc = DM_BUSY;
  }
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }

  bf_chat__gen_uuid(acRand, sizeof(acRand));
  (void)snprintf(pstJ->stOut.acTurnUID, sizeof(pstJ->stOut.acTurnUID), "%.47s:%lld:%lld:%.36s",
                 stBot.acExecDeviceID, (long long)i64ProjID, (long long)pstJ->i64ConvID, acRand);
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO chat_turn "
                   "(turn_uid, proj_id, conv_id, bot_id, exec_device_id, bind_epoch, "
                   " trigger_by, status, started_ms) "
                   "VALUES (?1, ?2, ?3, ?4, ?5, ?6, 'continue', 'starting', ?7);",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, pstJ->stOut.acTurnUID, -1);
    (void)dm_db_bind_int64(pstStmt, 2, i64ProjID);
    (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64ConvID);
    (void)dm_db_bind_int64(pstStmt, 4, pstJ->i64BotID);
    (void)dm_db_bind_text(pstStmt, 5, stBot.acExecDeviceID, -1);
    (void)dm_db_bind_int64(pstStmt, 6, stBot.i64BindEpoch);
    (void)dm_db_bind_int64(pstStmt, 7, i64Now);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    if (DM_OK == iRc)
    {
      pstJ->stOut.i64TurnID = dm_db_last_rowid(pstDb);
      pstJ->stOut.i64ConvID = pstJ->i64ConvID;
      pstJ->stOut.i64BotID = pstJ->i64BotID;
      bf_chat__copy_str(pstJ->stOut.acBotUID, sizeof(pstJ->stOut.acBotUID), stBot.acBotUID);
      (void)bf_chat_conv_get_uid_db(pstDb, pstJ->i64ConvID, pstJ->stOut.acConvUID,
                                    sizeof(pstJ->stOut.acConvUID));
      bf_chat__copy_str(pstJ->stOut.acExecDeviceID, sizeof(pstJ->stOut.acExecDeviceID),
                        stBot.acExecDeviceID);
      pstJ->stOut.i64BindEpoch = stBot.i64BindEpoch;
    }
  }

  if (DM_OK == iRc)
  {
    const char *pcP = "Continue from where you left off.";
    if (DM_OK == dm_db_prep(pstDb,
                            "SELECT sender_type,body_text FROM chat_msg WHERE conv_id=?1 "
                            "AND queue_state!='WITHDRAWN' ORDER BY conv_seq DESC LIMIT 1;",
                            &pstStmt))
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ConvID);
      if ((DM_DB_ROW == dm_db_step(pstStmt)) &&
          (0 == strcmp(dm_db_col_text(pstStmt, 0), "human")) &&
          ('\0' != dm_db_col_text(pstStmt, 1)[0]))
        pcP = dm_db_col_text(pstStmt, 1);
      pstJ->stOut.pcMergedPrompt = bf_chat__strdup(pcP);
      dm_db_finalize(pstStmt);
    }
    if (NULL == pstJ->stOut.pcMergedPrompt)
      pstJ->stOut.pcMergedPrompt = bf_chat__strdup(pcP);
    pstJ->stOut.pcDedupAttachJson = bf_chat__strdup("[]");
    iRc = dm_db_commit(pstDb);
  }
  else
    dm_db_rollback(pstDb);
  return iRc;
}

int bf_chat_msg_continue_with_ts(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                 dm_in const char *pcTargetTurnUidOpt,
                                 dm_in int64 i64TargetStartedMs, dm_in bf_chat_dispatch_cb pfDone,
                                 dm_io void *pvUser)
{
  continue_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64ConvID <= 0) || (i64BotID <= 0))
  {
    return DM_INVALID;
  }
  pstJ = (continue_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ConvID = i64ConvID;
  pstJ->i64BotID = i64BotID;
  if ((NULL != pcTargetTurnUidOpt) && ('\0' != pcTargetTurnUidOpt[0]))
  {
    bf_chat__copy_str(pstJ->acTargetTurnUid, sizeof(pstJ->acTargetTurnUid), pcTargetTurnUidOpt);
  }
  bf_chat__snap_capture(&pstJ->stSnap, i64BotID);
  if (i64TargetStartedMs > 0)
  {
    pstJ->stSnap.i64TargetTurnStartedMs = i64TargetStartedMs;
  }
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__msg_continue_db_job, bf_chat__continue_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat_msg_continue_ex(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                            dm_in const char *pcTargetTurnUidOpt, dm_in bf_chat_dispatch_cb pfDone,
                            dm_io void *pvUser)
{
  return bf_chat_msg_continue_with_ts(i64ConvID, i64BotID, pcTargetTurnUidOpt, 0, pfDone, pvUser);
}

int bf_chat_msg_continue(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                         dm_in bf_chat_dispatch_cb pfDone, dm_io void *pvUser)
{
  return bf_chat_msg_continue_with_ts(i64ConvID, i64BotID, NULL, 0, pfDone, pvUser);
}
