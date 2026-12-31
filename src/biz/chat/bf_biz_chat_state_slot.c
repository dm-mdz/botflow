/**
 ******************************************************************************
 * @file    bf_biz_chat_state_slot.c
 * @brief   BF-690 MemKernel Trust-Tiered State Slots & U>T>A Away-Delta Engine:
 *          Migration #14 (chat_state_slot + chat_session_ref.last_seen_conv_seq),
 *          <=4096B overwrite slots, and U(60%)>T(25%)>A(15%) <=6144B delta builder.
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.state_slot"

#include "bf_biz_chat_priv.h"
#include "bf_biz_chat_state_slot.h"

#include <stdio.h>
#include <string.h>

#define BF_STATE_SLOT_SINGLE_MAX 768u
#define BF_STATE_DELTA_QUERY_MAX 64u
#define BF_STATE_RING_A_ITEM_CAP 240u

static bool_t bf_sslot__has_col_init(dm_in dm_db_st *pstDb, dm_in const char *pcTable,
                                     dm_in const char *pcCol, dm_out bool_t *pbTableExists)
{
  char acSql[128];
  dm_stmt_st *pstS = NULL;
  bool_t bFound = DM_FALSE;

  *pbTableExists = DM_FALSE;
  (void)snprintf(acSql, sizeof(acSql), "PRAGMA table_info(%s);", pcTable);
  if (DM_OK != dm_db_prep(pstDb, acSql, &pstS))
    return DM_FALSE;
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcName = dm_db_col_text(pstS, 1);
    *pbTableExists = DM_TRUE;
    if ((NULL != pcName) && (0 == strcmp(pcName, pcCol)))
      bFound = DM_TRUE;
  }
  dm_db_finalize(pstS);
  return bFound;
}

int bf_chat_state_slot_migrate_v14_init(dm_in dm_db_st *pstDb)
{
  bool_t bSessExists = DM_FALSE;
  bool_t bHasSeenSeq = DM_FALSE;
  int iRc = DM_OK;

  if (NULL == pstDb)
    return DM_INVALID;
  iRc = dm_db_exec(pstDb, "CREATE TABLE IF NOT EXISTS chat_state_slot ("
                          "  conv_id INTEGER NOT NULL, slot_key TEXT NOT NULL,"
                          "  trust_ring INTEGER NOT NULL DEFAULT 2,"
                          "  content TEXT NOT NULL DEFAULT '',"
                          "  updated_seq INTEGER NOT NULL DEFAULT 0,"
                          "  updated_ms INTEGER NOT NULL DEFAULT 0,"
                          "  PRIMARY KEY (conv_id, slot_key));"
                          "CREATE INDEX IF NOT EXISTS idx_chat_state_slot_conv "
                          "  ON chat_state_slot (conv_id, trust_ring DESC, updated_seq DESC);");
  if (DM_OK != iRc)
    return iRc;
  bHasSeenSeq =
      bf_sslot__has_col_init(pstDb, "chat_session_ref", "last_seen_conv_seq", &bSessExists);
  if ((DM_TRUE == bSessExists) && (DM_FALSE == bHasSeenSeq))
    iRc = dm_db_exec(
        pstDb,
        "ALTER TABLE chat_session_ref ADD COLUMN last_seen_conv_seq INTEGER NOT NULL DEFAULT 0;");
  return iRc;
}

bool_t bf_chat_state_slot_key_valid(dm_in const char *pcSlotKey)
{
  if ((NULL == pcSlotKey) || ('\0' == pcSlotKey[0]))
    return DM_FALSE;
  return ((0 == strcmp(pcSlotKey, "goal")) || (0 == strcmp(pcSlotKey, "redlines")) ||
          (0 == strcmp(pcSlotKey, "decisions")) || (0 == strcmp(pcSlotKey, "rejected_paths")) ||
          (0 == strcmp(pcSlotKey, "checkpoint")))
             ? DM_TRUE
             : DM_FALSE;
}

uint8 bf_chat_state_slot_classify_ring(dm_in const char *pcSenderType, dm_in const char *pcMsgKind)
{
  if ((NULL != pcMsgKind) &&
      ((0 == strcmp(pcMsgKind, "decision")) || (0 == strcmp(pcMsgKind, "redline"))))
    return BF_STATE_RING_U;
  if ((NULL != pcSenderType) &&
      ((0 == strcmp(pcSenderType, "user")) || (0 == strcmp(pcSenderType, "human"))))
    return BF_STATE_RING_U;
  if ((NULL != pcMsgKind) &&
      ((0 == strcmp(pcMsgKind, "task")) || (0 == strcmp(pcMsgKind, "tool")) ||
       (0 == strcmp(pcMsgKind, "compaction")) || (0 == strcmp(pcMsgKind, "session_handoff"))))
    return BF_STATE_RING_T;
  if ((NULL != pcSenderType) &&
      ((0 == strcmp(pcSenderType, "system")) || (0 == strcmp(pcSenderType, "tool"))))
    return BF_STATE_RING_T;
  return BF_STATE_RING_A;
}

int bf_chat_state_slot_upsert_db(dm_in dm_db_st *pstDb, dm_in const bf_chat_state_slot_st *pstSlot)
{
  dm_stmt_st *pstS = NULL;
  char acClamped[BF_STATE_SLOT_SINGLE_MAX + 1u];
  size_t uSafe = 0u;
  uint8 u8Ring = BF_STATE_RING_T;
  int64 i64Now = 0;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstSlot) || (pstSlot->i64ConvID <= 0) ||
      (DM_FALSE == bf_chat_state_slot_key_valid(pstSlot->acSlotKey)))
    return DM_INVALID;
  if ((pstSlot->u8TrustRing >= BF_STATE_RING_A) && (pstSlot->u8TrustRing <= BF_STATE_RING_U))
    u8Ring = pstSlot->u8TrustRing;
  else if ((0 == strcmp(pstSlot->acSlotKey, "goal")) ||
           (0 == strcmp(pstSlot->acSlotKey, "redlines")) ||
           (0 == strcmp(pstSlot->acSlotKey, "decisions")))
    u8Ring = BF_STATE_RING_U;
  uSafe = bf_chat__utf8_safe_len(pstSlot->acContent, strlen(pstSlot->acContent),
                                 BF_STATE_SLOT_SINGLE_MAX);
  memcpy(acClamped, pstSlot->acContent, uSafe);
  acClamped[uSafe] = '\0';
  i64Now = (pstSlot->i64UpdatedMs > 0) ? pstSlot->i64UpdatedMs : bf_now_utc_ms();

  iRc = dm_db_prep(pstDb,
                   "INSERT INTO chat_state_slot "
                   "(conv_id, slot_key, trust_ring, content, updated_seq, updated_ms) "
                   "VALUES (?1, ?2, ?3, ?4, ?5, ?6) "
                   "ON CONFLICT(conv_id, slot_key) DO UPDATE SET "
                   "  trust_ring=excluded.trust_ring, content=excluded.content, "
                   "  updated_seq=MAX(chat_state_slot.updated_seq, excluded.updated_seq), "
                   "  updated_ms=excluded.updated_ms;",
                   &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, pstSlot->i64ConvID);
  (void)dm_db_bind_text(pstS, 2, pstSlot->acSlotKey, -1);
  (void)dm_db_bind_int(pstS, 3, (int)u8Ring);
  (void)dm_db_bind_text(pstS, 4, acClamped, -1);
  (void)dm_db_bind_int64(pstS, 5, pstSlot->i64UpdatedSeq);
  (void)dm_db_bind_int64(pstS, 6, i64Now);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  return iRc;
}

typedef struct sslot_async_job
{
  bf_chat_state_slot_st stSlot;
  bf_chat_rc_cb pfDone;
  void *pvUser;
} sslot_async_job_st;

static int bf_sslot__async_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  return bf_chat_state_slot_upsert_db(pstDb, &((sslot_async_job_st *)pvUser)->stSlot);
}

static void bf_sslot__async_done(dm_in int iRc, dm_io void *pvUser)
{
  sslot_async_job_st *pstJ = (sslot_async_job_st *)pvUser;
  if (NULL != pstJ->pfDone)
    pstJ->pfDone(iRc, pstJ->pvUser);
  dm_free_tag(pstJ);
}

int bf_chat_state_slot_upsert(dm_in const bf_chat_state_slot_st *pstSlot,
                              dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser)
{
  sslot_async_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pstSlot) || (pstSlot->i64ConvID <= 0) ||
      (DM_FALSE == bf_chat_state_slot_key_valid(pstSlot->acSlotKey)))
    return DM_INVALID;
  pstJ = (sslot_async_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->stSlot = *pstSlot;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_sslot__async_db_job, bf_sslot__async_done, pstJ);
  if (DM_OK != iRc)
    dm_free_tag(pstJ);
  return iRc;
}

static char bf_sslot__ring_char(dm_in uint8 u8Ring)
{
  return (BF_STATE_RING_U == u8Ring) ? 'U' : ((BF_STATE_RING_T == u8Ring) ? 'T' : 'A');
}

int bf_chat_state_slot_load_capsule_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                       dm_out char *pcOut, dm_in size_t uCap,
                                       dm_out size_t *puLenOut)
{
  dm_stmt_st *pstS = NULL;
  size_t uMax = 0u;
  size_t uOff = 0u;
  uint32 u32Rows = 0u;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (i64ConvID <= 0) || (NULL == pcOut) || (0u == uCap))
    return DM_INVALID;
  pcOut[0] = '\0';
  if (NULL != puLenOut)
    *puLenOut = 0u;
  uMax = ((uCap - 1u) < BF_STATE_CAPSULE_MAX_BYTES) ? (uCap - 1u) : BF_STATE_CAPSULE_MAX_BYTES;
  iRc = dm_db_prep(pstDb,
                   "SELECT slot_key, trust_ring, content FROM chat_state_slot "
                   "WHERE conv_id=?1 AND content != '' "
                   "ORDER BY trust_ring DESC, updated_seq DESC, slot_key ASC;",
                   &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, i64ConvID);
  while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    const char *pcKey = dm_db_col_text(pstS, 0);
    uint8 u8Ring = (uint8)dm_db_col_int(pstS, 1);
    const char *pcVal = dm_db_col_text(pstS, 2);
    char acLine[BF_STATE_SLOT_SINGLE_MAX + 64u];
    int iN = 0;

    if ((NULL == pcKey) || (NULL == pcVal) || ('\0' == pcVal[0]))
      continue;
    if (0u == u32Rows)
    {
      static const char s_acHdr[] = "[STATE_CAPSULE]\n";
      if ((sizeof(s_acHdr) - 1u) > uMax)
        break;
      memcpy(pcOut, s_acHdr, sizeof(s_acHdr) - 1u);
      uOff = sizeof(s_acHdr) - 1u;
    }
    iN = snprintf(acLine, sizeof(acLine), "- [%c:%s] %s\n", bf_sslot__ring_char(u8Ring), pcKey,
                  pcVal);
    if ((iN <= 0) || ((size_t)iN >= sizeof(acLine)))
      continue;
    if ((uOff + (size_t)iN) > uMax)
    {
      size_t uRem = (uMax > uOff) ? (uMax - uOff) : 0u;
      if (uRem > 16u)
      {
        size_t uCut = bf_chat__utf8_safe_len(acLine, (size_t)iN, uRem - 1u);
        memcpy(pcOut + uOff, acLine, uCut);
        uOff += uCut;
        pcOut[uOff++] = '\n';
        u32Rows++;
      }
      break;
    }
    memcpy(pcOut + uOff, acLine, (size_t)iN);
    uOff += (size_t)iN;
    u32Rows++;
  }
  dm_db_finalize(pstS);
  pcOut[uOff] = '\0';
  if (NULL != puLenOut)
    *puLenOut = uOff;
  return (DM_DB_ROW == iRc) ? DM_OK : iRc;
}

static size_t bf_sslot__sanitize_line(dm_in const char *pcIn, dm_in bool_t bStripAnsi,
                                      dm_in size_t uMaxBytes, dm_out char *pcOut, dm_in size_t uCap)
{
  size_t uI = 0u;
  size_t uO = 0u;
  size_t uLim = ((uCap > 0u) && ((uCap - 1u) < uMaxBytes)) ? (uCap - 1u) : uMaxBytes;
  bool_t bPrevSp = DM_FALSE;

  if ((NULL == pcIn) || (NULL == pcOut) || (0u == uCap))
    return 0u;
  for (uI = 0u; ('\0' != pcIn[uI]) && (uO < uLim); uI++)
  {
    unsigned char c = (unsigned char)pcIn[uI];
    if ((DM_TRUE == bStripAnsi) && (0x1Bu == c) && ('[' == pcIn[uI + 1u]))
    {
      uI += 2u;
      while (('\0' != pcIn[uI]) && (!((pcIn[uI] >= '@') && (pcIn[uI] <= '~'))))
        uI++;
      if ('\0' == pcIn[uI])
        break;
      continue;
    }
    if (('\r' == c) || ('\n' == c) || ('\t' == c))
      c = ' ';
    if ((' ' == c) && ((0u == uO) || (DM_TRUE == bPrevSp)))
      continue;
    bPrevSp = (' ' == c) ? DM_TRUE : DM_FALSE;
    pcOut[uO++] = (char)c;
  }
  uO = bf_chat__utf8_safe_len(pcOut, uO, uO);
  pcOut[uO] = '\0';
  return uO;
}

static size_t bf_sslot__head_tail_trim(dm_in const char *pcIn, dm_in size_t uMaxBytes,
                                       dm_out char *pcOut, dm_in size_t uCap)
{
  char acClean[1024];
  size_t uLen =
      bf_sslot__sanitize_line(pcIn, DM_TRUE, sizeof(acClean) - 1u, acClean, sizeof(acClean));
  size_t uLim = ((uCap > 0u) && ((uCap - 1u) < uMaxBytes)) ? (uCap - 1u) : uMaxBytes;
  size_t uHead = 0u, uTail = 0u, uTailStart = 0u;

  if (uLen <= uLim)
  {
    memcpy(pcOut, acClean, uLen + 1u);
    return uLen;
  }
  if (uLim <= 16u)
  {
    size_t uCut = bf_chat__utf8_safe_len(acClean, uLen, uLim);
    memcpy(pcOut, acClean, uCut);
    pcOut[uCut] = '\0';
    return uCut;
  }
  uHead = bf_chat__utf8_safe_len(acClean, uLen, (uLim - 5u) / 2u);
  uTail = (uLim - 5u) - uHead;
  uTailStart = (uLen > uTail) ? (uLen - uTail) : uHead;
  while ((uTailStart < uLen) && (0x80u == (((uint8)acClean[uTailStart]) & 0xC0u)))
    uTailStart++;
  uTail = uLen - uTailStart;
  memcpy(pcOut, acClean, uHead);
  memcpy(pcOut + uHead, " ... ", 5u);
  memcpy(pcOut + uHead + 5u, acClean + uTailStart, uTail);
  pcOut[uHead + 5u + uTail] = '\0';
  return uHead + 5u + uTail;
}

static size_t bf_sslot__append_ring_msgs(dm_in const bf_chat_trust_msg_st *pastMsgs,
                                         dm_in uint32 u32Count, dm_in uint8 u8TargetRing,
                                         dm_in size_t uRingBudget, dm_out char *pcOut,
                                         dm_in size_t uOutOff, dm_in size_t uOutMax)
{
  size_t uUsed = 0u;
  uint32 u32I = 0u;
  char cTag = bf_sslot__ring_char(u8TargetRing);

  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    char acExcerpt[1024], acLine[1120];
    const char *pcSender = NULL;
    size_t uBodyLen = 0u;
    int iN = 0;

    if ((pastMsgs[u32I].u8TrustRing != u8TargetRing) || (NULL == pastMsgs[u32I].pcBody) ||
        ('\0' == pastMsgs[u32I].pcBody[0]))
      continue;
    uBodyLen = (BF_STATE_RING_A == u8TargetRing)
                   ? bf_sslot__head_tail_trim(pastMsgs[u32I].pcBody, BF_STATE_RING_A_ITEM_CAP,
                                              acExcerpt, sizeof(acExcerpt))
                   : bf_sslot__sanitize_line(pastMsgs[u32I].pcBody, DM_FALSE,
                                             (BF_STATE_RING_U == u8TargetRing) ? 960u : 512u,
                                             acExcerpt, sizeof(acExcerpt));
    if (0u == uBodyLen)
      continue;
    pcSender = ((NULL != pastMsgs[u32I].pcSenderTag) && ('\0' != pastMsgs[u32I].pcSenderTag[0]))
                   ? pastMsgs[u32I].pcSenderTag
                   : "msg";
    iN = snprintf(acLine, sizeof(acLine), "- [%c#%lld %s]: %s\n", cTag,
                  (long long)pastMsgs[u32I].i64ConvSeq, pcSender, acExcerpt);
    if ((iN <= 0) || ((size_t)iN >= sizeof(acLine)))
      continue;
    if (((uUsed + (size_t)iN) > uRingBudget) || ((uOutOff + uUsed + (size_t)iN) > uOutMax))
    {
      size_t uRemR = (uRingBudget > uUsed) ? (uRingBudget - uUsed) : 0u;
      size_t uRemT = (uOutMax > (uOutOff + uUsed)) ? (uOutMax - (uOutOff + uUsed)) : 0u;
      size_t uRem = (uRemR < uRemT) ? uRemR : uRemT;
      if (uRem > 24u)
      {
        size_t uCut = bf_chat__utf8_safe_len(acLine, (size_t)iN, uRem - 1u);
        memcpy(pcOut + uOutOff + uUsed, acLine, uCut);
        uUsed += uCut;
        pcOut[uOutOff + uUsed++] = '\n';
      }
      break;
    }
    memcpy(pcOut + uOutOff + uUsed, acLine, (size_t)iN);
    uUsed += (size_t)iN;
  }
  return uUsed;
}

int bf_chat_state_slot_build_delta_from_msgs(dm_in const bf_chat_trust_msg_st *pastMsgs,
                                             dm_in uint32 u32Count, dm_in size_t uMaxBytes,
                                             dm_out char *pcOut, dm_in size_t uCap,
                                             dm_out size_t *puLenOut)
{
  size_t uLim = (0u == uMaxBytes) ? BF_STATE_DELTA_MAX_BYTES : uMaxBytes;
  size_t uBudU = 0u, uBudT = 0u, uBudA = 0u, uOff = 0u;

  if ((NULL == pcOut) || (0u == uCap))
    return DM_INVALID;
  pcOut[0] = '\0';
  if (NULL != puLenOut)
    *puLenOut = 0u;
  if ((NULL == pastMsgs) || (0u == u32Count))
    return DM_OK;
  if (uLim > BF_STATE_DELTA_MAX_BYTES)
    uLim = BF_STATE_DELTA_MAX_BYTES;
  if (uLim > (uCap - 1u))
    uLim = uCap - 1u;
  uBudU = (uLim * BF_STATE_DELTA_PCT_U) / 100u;
  uBudT = (uLim * BF_STATE_DELTA_PCT_T) / 100u;
  uBudA = (uLim > (uBudU + uBudT)) ? (uLim - uBudU - uBudT) : 0u;

  uOff += bf_sslot__append_ring_msgs(pastMsgs, u32Count, BF_STATE_RING_U, uBudU, pcOut, uOff, uLim);
  uOff += bf_sslot__append_ring_msgs(pastMsgs, u32Count, BF_STATE_RING_T, uBudT, pcOut, uOff, uLim);
  uOff += bf_sslot__append_ring_msgs(pastMsgs, u32Count, BF_STATE_RING_A, uBudA, pcOut, uOff, uLim);
  pcOut[uOff] = '\0';
  if (NULL != puLenOut)
    *puLenOut = uOff;
  return DM_OK;
}

typedef struct sslot_db_row
{
  int64 i64ConvSeq;
  uint8 u8Ring;
  char acSender[24];
  char *pcBody;
} sslot_db_row_st;

int bf_chat_state_slot_build_away_delta_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                           dm_in int64 i64AfterConvSeq, dm_in size_t uMaxBytes,
                                           dm_out char *pcOut, dm_in size_t uCap,
                                           dm_out size_t *puLenOut)
{
  dm_stmt_st *pstS = NULL;
  sslot_db_row_st *pastRows = NULL;
  bf_chat_trust_msg_st *pastMsgs = NULL;
  uint32 u32Cnt = 0u, u32I = 0u;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (i64ConvID <= 0) || (NULL == pcOut) || (0u == uCap))
    return DM_INVALID;
  pcOut[0] = '\0';
  if (NULL != puLenOut)
    *puLenOut = 0u;
  pastRows = (sslot_db_row_st *)dm_calloc_tag(BF_STATE_DELTA_QUERY_MAX, sizeof(*pastRows),
                                              DM_MEM_TAG_SCENARIO);
  pastMsgs = (bf_chat_trust_msg_st *)dm_calloc_tag(BF_STATE_DELTA_QUERY_MAX, sizeof(*pastMsgs),
                                                   DM_MEM_TAG_SCENARIO);
  if ((NULL == pastRows) || (NULL == pastMsgs))
  {
    if (NULL != pastRows)
      dm_free_tag(pastRows);
    if (NULL != pastMsgs)
      dm_free_tag(pastMsgs);
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT conv_seq, sender_type, msg_kind, body_text FROM chat_msg "
                   "WHERE conv_id=?1 AND conv_seq > ?2 AND queue_state != 'WITHDRAWN' "
                   "  AND msg_kind != 'turn_trace' AND body_text != '' "
                   "ORDER BY conv_seq DESC LIMIT ?3;",
                   &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstS, 1, i64ConvID);
    (void)dm_db_bind_int64(pstS, 2, i64AfterConvSeq);
    (void)dm_db_bind_int(pstS, 3, (int)BF_STATE_DELTA_QUERY_MAX);
    while ((DM_DB_ROW == (iRc = dm_db_step(pstS))) && (u32Cnt < BF_STATE_DELTA_QUERY_MAX))
    {
      const char *pcSender = dm_db_col_text(pstS, 1);
      pastRows[u32Cnt].i64ConvSeq = dm_db_col_int64(pstS, 0);
      pastRows[u32Cnt].u8Ring = bf_chat_state_slot_classify_ring(pcSender, dm_db_col_text(pstS, 2));
      bf_chat__copy_str(pastRows[u32Cnt].acSender, sizeof(pastRows[0].acSender),
                        (NULL != pcSender) ? pcSender : "user");
      pastRows[u32Cnt].pcBody = bf_chat__strdup(dm_db_col_text(pstS, 3));
      if (NULL != pastRows[u32Cnt].pcBody)
        u32Cnt++;
    }
    dm_db_finalize(pstS);
    iRc = (DM_DB_ROW == iRc) ? DM_OK : iRc;
  }
  if ((DM_OK == iRc) && (u32Cnt > 0u))
  {
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      uint32 u32Rev = u32Cnt - 1u - u32I;
      pastMsgs[u32I].i64ConvSeq = pastRows[u32Rev].i64ConvSeq;
      pastMsgs[u32I].u8TrustRing = pastRows[u32Rev].u8Ring;
      pastMsgs[u32I].pcSenderTag = pastRows[u32Rev].acSender;
      pastMsgs[u32I].pcBody = pastRows[u32Rev].pcBody;
    }
    iRc = bf_chat_state_slot_build_delta_from_msgs(pastMsgs, u32Cnt, uMaxBytes, pcOut, uCap,
                                                   puLenOut);
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
    if (NULL != pastRows[u32I].pcBody)
      dm_free_tag(pastRows[u32I].pcBody);
  dm_free_tag(pastRows);
  dm_free_tag(pastMsgs);
  return iRc;
}
