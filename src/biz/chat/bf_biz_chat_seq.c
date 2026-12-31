/**
 ******************************************************************************
 * @file    bf_biz_chat_seq.c
 * @brief   BF-846 会话消息序号（conv_seq）单调分配、时序受约束同步解析、
 *          原子双遍平移与启动幂等自愈（含 F3 半页补传水位保留）。
 *          严守 BF-ARCH-02（仅访问 chat_msg/chat_conv/chat_unread_pending）
 *          与 BF-ARCH-05（全部 DB 助手带 _db/_init 后缀，0 OS 宏）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.seq"

#include "bf_biz_chat_priv.h"
#include "svc/push/bf_dfx_log.h"

#include <dm/mem.h>

#include <string.h>

#define BF_CHAT_SEQ_SKEW_TOL_MS (60LL * 1000LL)

typedef struct bf__chat_repair_row
{
  int64 i64Id;
  int64 i64OldSeq;
} bf__chat_repair_row_st;

int bf_chat__db_alloc_conv_seq(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                               dm_out int64 *pi64NextSeq)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pi64NextSeq) || (i64ConvID <= 0))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT MAX("
                   "  COALESCE((SELECT MAX(conv_seq) FROM chat_msg WHERE conv_id=?1), 0),"
                   "  COALESCE((SELECT last_seq FROM chat_conv WHERE id=?1), 0)"
                   ") + 1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    *pi64NextSeq = dm_db_col_int64(pstStmt, 0);
    dm_db_finalize(pstStmt);
    return DM_OK;
  }
  dm_db_finalize(pstStmt);
  return DM_FAILD;
}

static bool_t bf_chat__seq_slot_taken_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                         dm_in int64 i64Seq, dm_in const char *pcExcludeUid)
{
  dm_stmt_st *pstS = NULL;
  bool_t bTaken = DM_FALSE;

  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT 1 FROM chat_msg WHERE conv_id=?1 AND conv_seq=?2 "
                          "AND msg_uid!=?3 LIMIT 1;",
                          &pstS))
  {
    return DM_TRUE;
  }
  (void)dm_db_bind_int64(pstS, 1, i64ConvID);
  (void)dm_db_bind_int64(pstS, 2, i64Seq);
  (void)dm_db_bind_text(pstS, 3, (NULL != pcExcludeUid) ? pcExcludeUid : "", -1);
  bTaken = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
  dm_db_finalize(pstS);
  return bTaken;
}

static bool_t bf_chat__seq_has_inversion_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                            dm_in int64 i64Seq, dm_in const char *pcExcludeUid,
                                            dm_in int64 i64CreatedMs)
{
  dm_stmt_st *pstS = NULL;
  const char *pcEx = (NULL != pcExcludeUid) ? pcExcludeUid : "";
  bool_t bInv = DM_FALSE;

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT 1 FROM chat_msg "
                          "WHERE conv_id=?1 AND conv_seq < ?2 AND msg_uid != ?3 "
                          "  AND created_ms > (?4 + ?5) LIMIT 1;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64ConvID);
    (void)dm_db_bind_int64(pstS, 2, i64Seq);
    (void)dm_db_bind_text(pstS, 3, pcEx, -1);
    (void)dm_db_bind_int64(pstS, 4, i64CreatedMs);
    (void)dm_db_bind_int64(pstS, 5, BF_CHAT_SEQ_SKEW_TOL_MS);
    bInv = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
  }
  if (DM_TRUE == bInv)
  {
    return DM_TRUE;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT 1 FROM chat_msg "
                          "WHERE conv_id=?1 AND conv_seq > ?2 AND msg_uid != ?3 "
                          "  AND (created_ms + ?5) < ?4 LIMIT 1;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64ConvID);
    (void)dm_db_bind_int64(pstS, 2, i64Seq);
    (void)dm_db_bind_text(pstS, 3, pcEx, -1);
    (void)dm_db_bind_int64(pstS, 4, i64CreatedMs);
    (void)dm_db_bind_int64(pstS, 5, BF_CHAT_SEQ_SKEW_TOL_MS);
    bInv = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
  }
  return bInv;
}

static int bf_chat__seq_exec_i64_2_db(dm_in dm_db_st *pstDb, dm_in const char *pcSql,
                                      dm_in int64 i64A, dm_in int64 i64B)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pcSql, &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, i64A);
  (void)dm_db_bind_int64(pstS, 2, i64B);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  return (DM_DB_ROW == iRc) ? DM_OK : iRc;
}

static int bf_chat__seq_shift_up_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                    dm_in int64 i64InsertSeq)
{
  dm_stmt_st *pstS = NULL;
  int64 i64OldMax = 0;
  int64 i64NewMax = 0;
  int iRc = DM_OK;

  iRc =
      dm_db_prep(pstDb, "SELECT COALESCE(MAX(conv_seq), 0) FROM chat_msg WHERE conv_id=?1;", &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, i64ConvID);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    i64OldMax = dm_db_col_int64(pstS, 0);
  }
  dm_db_finalize(pstS);
  pstS = NULL;

  iRc = bf_chat__seq_exec_i64_2_db(
      pstDb, "UPDATE chat_msg SET conv_seq = -(conv_seq + 1) WHERE conv_id=?1 AND conv_seq >= ?2;",
      i64ConvID, i64InsertSeq);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = bf_chat__seq_exec_i64_2_db(
      pstDb, "UPDATE chat_msg SET conv_seq = -conv_seq WHERE conv_id=?1 AND conv_seq < ?2;",
      i64ConvID, 0);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = bf_chat__seq_exec_i64_2_db(
      pstDb,
      "UPDATE chat_unread_pending SET conv_seq = conv_seq + 1 WHERE conv_id=?1 AND conv_seq >= ?2;",
      i64ConvID, i64InsertSeq);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  i64NewMax = (i64OldMax >= i64InsertSeq) ? (i64OldMax + 1) : i64InsertSeq;
  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_conv SET "
                   "  last_seq = MAX(last_seq, ?2), "
                   "  last_read_seq = CASE "
                   "    WHEN last_read_seq >= ?3 AND last_read_seq <= ?4 THEN last_read_seq + 1 "
                   "    ELSE last_read_seq END "
                   "WHERE id = ?1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, i64ConvID);
  (void)dm_db_bind_int64(pstS, 2, i64NewMax);
  (void)dm_db_bind_int64(pstS, 3, i64InsertSeq);
  (void)dm_db_bind_int64(pstS, 4, i64OldMax);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  return (DM_DB_ROW == iRc) ? DM_OK : iRc;
}

int bf_chat__sync_resolve_msg_seq_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                     dm_in const char *pcUid, dm_in int64 i64WantSeq,
                                     dm_in int64 i64CreatedMs, dm_out int64 *pi64SeqOut,
                                     dm_out bool_t *pbShiftedOut)
{
  dm_stmt_st *pstS = NULL;
  int64 i64CurSeq = 0;
  int64 i64CurCreated = 0;
  int64 i64InsertSeq = 0;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pcUid) || (NULL == pi64SeqOut) || (i64ConvID <= 0))
  {
    return DM_INVALID;
  }
  *pi64SeqOut = 0;
  if (NULL != pbShiftedOut)
  {
    *pbShiftedOut = DM_FALSE;
  }

  /* Step 1: msg_uid immutability (healthy existing row never mutated by peer conv_seq) */
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT conv_seq, created_ms FROM chat_msg "
                          "WHERE msg_uid=?1 AND conv_id=?2 LIMIT 1;",
                          &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    (void)dm_db_bind_int64(pstS, 2, i64ConvID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      i64CurSeq = dm_db_col_int64(pstS, 0);
      i64CurCreated = dm_db_col_int64(pstS, 1);
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (i64CurSeq > 0)
  {
    if ((i64WantSeq > 0) && (i64WantSeq != i64CurSeq) &&
        (DM_TRUE ==
         bf_chat__seq_has_inversion_db(pstDb, i64ConvID, i64CurSeq, pcUid, i64CurCreated)) &&
        (DM_FALSE == bf_chat__seq_slot_taken_db(pstDb, i64ConvID, i64WantSeq, pcUid)) &&
        (DM_FALSE ==
         bf_chat__seq_has_inversion_db(pstDb, i64ConvID, i64WantSeq, pcUid, i64CreatedMs)))
    {
      if (DM_OK == dm_db_prep(pstDb,
                              "UPDATE chat_unread_pending SET conv_seq=?1 "
                              "WHERE conv_id=?2 AND msg_id=("
                              "  SELECT id FROM chat_msg WHERE msg_uid=?3 AND conv_id=?2 LIMIT 1);",
                              &pstS))
      {
        (void)dm_db_bind_int64(pstS, 1, i64WantSeq);
        (void)dm_db_bind_int64(pstS, 2, i64ConvID);
        (void)dm_db_bind_text(pstS, 3, pcUid, -1);
        (void)dm_db_step(pstS);
        dm_db_finalize(pstS);
      }
      *pi64SeqOut = i64WantSeq;
      return DM_OK;
    }
    *pi64SeqOut = i64CurSeq;
    return DM_OK;
  }

  /* Step 2: O(1) fast path when want_seq is positive, free, and chronologically valid */
  if ((i64WantSeq > 0) &&
      (DM_FALSE == bf_chat__seq_slot_taken_db(pstDb, i64ConvID, i64WantSeq, pcUid)) &&
      (DM_FALSE ==
       bf_chat__seq_has_inversion_db(pstDb, i64ConvID, i64WantSeq, pcUid, i64CreatedMs)))
  {
    *pi64SeqOut = i64WantSeq;
    return DM_OK;
  }

  /* Step 3: chronological slot lookup by (created_ms, msg_uid) */
  iRc = dm_db_prep(pstDb,
                   "SELECT COALESCE(MIN(conv_seq), 0) FROM chat_msg "
                   "WHERE conv_id=?1 AND msg_uid!=?4 "
                   "  AND (created_ms > ?2 OR (created_ms = ?2 AND msg_uid > ?3));",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, i64ConvID);
  (void)dm_db_bind_int64(pstS, 2, i64CreatedMs);
  (void)dm_db_bind_text(pstS, 3, pcUid, -1);
  (void)dm_db_bind_text(pstS, 4, pcUid, -1);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    i64InsertSeq = dm_db_col_int64(pstS, 0);
  }
  dm_db_finalize(pstS);

  if (i64InsertSeq <= 0)
  {
    return bf_chat__db_alloc_conv_seq(pstDb, i64ConvID, pi64SeqOut);
  }
  if ((i64InsertSeq > 1) &&
      (DM_FALSE == bf_chat__seq_slot_taken_db(pstDb, i64ConvID, i64InsertSeq - 1, pcUid)) &&
      (DM_FALSE ==
       bf_chat__seq_has_inversion_db(pstDb, i64ConvID, i64InsertSeq - 1, pcUid, i64CreatedMs)))
  {
    *pi64SeqOut = i64InsertSeq - 1;
    return DM_OK;
  }
  iRc = bf_chat__seq_shift_up_db(pstDb, i64ConvID, i64InsertSeq);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  *pi64SeqOut = i64InsertSeq;
  if (NULL != pbShiftedOut)
  {
    *pbShiftedOut = DM_TRUE;
  }
  return DM_OK;
}

static int bf_chat__repair_load_conv_data_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                             dm_in uint32 u32RowCnt, dm_out int64 *pi64Slots,
                                             dm_out bf__chat_repair_row_st *pastRows)
{
  dm_stmt_st *pstS = NULL;
  uint32 u32Idx = 0u;
  int iRc = DM_OK;

  iRc = dm_db_prep(pstDb, "SELECT conv_seq FROM chat_msg WHERE conv_id=?1 ORDER BY conv_seq ASC;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, i64ConvID);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstS))) && (u32Idx < u32RowCnt))
  {
    pi64Slots[u32Idx++] = dm_db_col_int64(pstS, 0);
  }
  dm_db_finalize(pstS);
  if ((DM_DB_ROW != iRc) && (DM_OK != iRc))
  {
    return iRc;
  }

  u32Idx = 0u;
  iRc = dm_db_prep(pstDb,
                   "SELECT id, conv_seq FROM chat_msg WHERE conv_id=?1 "
                   "ORDER BY created_ms ASC, conv_seq ASC, msg_uid ASC;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, i64ConvID);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstS))) && (u32Idx < u32RowCnt))
  {
    pastRows[u32Idx].i64Id = dm_db_col_int64(pstS, 0);
    pastRows[u32Idx].i64OldSeq = dm_db_col_int64(pstS, 1);
    u32Idx++;
  }
  dm_db_finalize(pstS);
  return ((DM_DB_ROW == iRc) || (DM_OK == iRc)) ? DM_OK : iRc;
}

static int bf_chat__repair_apply_two_pass_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                             dm_in uint32 u32RowCnt, dm_in bool_t bPartial,
                                             dm_in int64 i64ConvLastRead,
                                             dm_in const int64 *pi64Slots,
                                             dm_in const bf__chat_repair_row_st *pastRows,
                                             dm_out int64 *pi64RemappedROut)
{
  uint32 u32K = 0u;
  int64 i64RemappedR = 0;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  for (u32K = 0u; (DM_OK == iRc) && (u32K < u32RowCnt); u32K++)
  {
    iRc = bf_chat__seq_exec_i64_2_db(pstDb, "UPDATE chat_msg SET conv_seq = ?1 WHERE id = ?2;",
                                     -(int64)(u32K + 1u), pastRows[u32K].i64Id);
  }
  for (u32K = 0u; (DM_OK == iRc) && (u32K < u32RowCnt); u32K++)
  {
    int64 i64NewSeq = (DM_TRUE == bPartial) ? pi64Slots[u32K] : (int64)(u32K + 1u);
    iRc = bf_chat__seq_exec_i64_2_db(pstDb, "UPDATE chat_msg SET conv_seq = ?1 WHERE id = ?2;",
                                     i64NewSeq, pastRows[u32K].i64Id);
    if ((DM_OK == iRc) && (DM_FALSE == bPartial) && (pastRows[u32K].i64OldSeq <= i64ConvLastRead) &&
        (i64NewSeq > i64RemappedR))
    {
      i64RemappedR = i64NewSeq;
    }
  }
  if (DM_OK == iRc)
  {
    iRc =
        dm_db_prep(pstDb,
                   "UPDATE chat_unread_pending SET conv_seq = COALESCE("
                   "  (SELECT m.conv_seq FROM chat_msg m WHERE m.id = chat_unread_pending.msg_id),"
                   "  conv_seq) WHERE conv_id = ?1;",
                   &pstS);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstS, 1, i64ConvID);
      iRc = dm_db_step(pstS);
      dm_db_finalize(pstS);
      if (DM_DB_ROW == iRc)
      {
        iRc = DM_OK;
      }
    }
  }
  if (NULL != pi64RemappedROut)
  {
    *pi64RemappedROut = i64RemappedR;
  }
  return iRc;
}

static int bf_chat__repair_one_conv_seq_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID)
{
  dm_stmt_st *pstS = NULL;
  int64 i64ConvLastSeq = 0;
  int64 i64ConvLastRead = 0;
  int64 i64RowCount = 0;
  int64 i64MaxMsgSeq = 0;
  int64 i64NewLastSeq = 0;
  int64 i64NewLastRead = 0;
  int64 i64RemappedR = 0;
  bool_t bPartial = DM_FALSE;
  int64 *pi64Slots = NULL;
  bf__chat_repair_row_st *pastRows = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb, "SELECT last_seq, last_read_seq FROM chat_conv WHERE id=?1;", &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstS, 1, i64ConvID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      i64ConvLastSeq = dm_db_col_int64(pstS, 0);
      i64ConvLastRead = dm_db_col_int64(pstS, 1);
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT COUNT(1), COALESCE(MAX(conv_seq), 0) FROM chat_msg WHERE conv_id=?1;",
                     &pstS);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstS, 1, i64ConvID);
      if (DM_DB_ROW == dm_db_step(pstS))
      {
        i64RowCount = dm_db_col_int64(pstS, 0);
        i64MaxMsgSeq = dm_db_col_int64(pstS, 1);
      }
      dm_db_finalize(pstS);
      pstS = NULL;
    }
  }
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  if (i64RowCount <= 1)
  {
    return dm_db_commit(pstDb);
  }

  pi64Slots = (int64 *)dm_calloc_tag((size_t)i64RowCount, sizeof(int64), DM_MEM_TAG_SCENARIO);
  pastRows = (bf__chat_repair_row_st *)dm_calloc_tag(
      (size_t)i64RowCount, sizeof(bf__chat_repair_row_st), DM_MEM_TAG_SCENARIO);
  if ((NULL == pi64Slots) || (NULL == pastRows))
  {
    iRc = DM_ALLOC;
    goto rollback;
  }
  iRc =
      bf_chat__repair_load_conv_data_db(pstDb, i64ConvID, (uint32)i64RowCount, pi64Slots, pastRows);
  if (DM_OK != iRc)
  {
    goto rollback;
  }

  /* F3: N < L (incomplete backfill) -> in-place slot reorder preserving L & R! */
  bPartial = (i64RowCount < i64ConvLastSeq) ? DM_TRUE : DM_FALSE;
  iRc = bf_chat__repair_apply_two_pass_db(pstDb, i64ConvID, (uint32)i64RowCount, bPartial,
                                          i64ConvLastRead, pi64Slots, pastRows, &i64RemappedR);
  if (DM_OK != iRc)
  {
    goto rollback;
  }

  if (DM_TRUE == bPartial)
  {
    i64NewLastSeq = (i64ConvLastSeq >= i64MaxMsgSeq) ? i64ConvLastSeq : i64MaxMsgSeq;
    i64NewLastRead = i64ConvLastRead;
  }
  else
  {
    i64NewLastSeq = (i64ConvLastSeq >= i64RowCount) ? i64ConvLastSeq : i64RowCount;
    if ((i64ConvLastSeq > 0) && (i64ConvLastRead >= i64ConvLastSeq))
    {
      i64NewLastRead = i64NewLastSeq;
    }
    else if (i64ConvLastRead <= 0)
    {
      i64NewLastRead = 0;
    }
    else
    {
      int64 i64Best = (i64ConvLastRead >= i64RemappedR) ? i64ConvLastRead : i64RemappedR;
      i64NewLastRead = (i64Best <= i64NewLastSeq) ? i64Best : i64NewLastSeq;
    }
  }

  iRc = dm_db_prep(pstDb, "UPDATE chat_conv SET last_seq=?1, last_read_seq=?2 WHERE id=?3;", &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstS, 1, i64NewLastSeq);
    (void)dm_db_bind_int64(pstS, 2, i64NewLastRead);
    (void)dm_db_bind_int64(pstS, 3, i64ConvID);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
    if (DM_DB_ROW == iRc)
    {
      iRc = DM_OK;
    }
  }
  if (DM_OK != iRc)
  {
    goto rollback;
  }

  iRc = dm_db_commit(pstDb);
  dm_free_tag(pi64Slots);
  dm_free_tag(pastRows);
  if (DM_OK == iRc)
  {
    BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "CHAT_CONV_SEQ_REPAIRED", .i64ConvID = i64ConvID}),
                "mode=%s rows=%lld last_seq=%lld last_read_seq=%lld",
                (DM_TRUE == bPartial) ? "partial_in_place" : "dense_complete",
                (long long)i64RowCount, (long long)i64NewLastSeq, (long long)i64NewLastRead);
  }
  return iRc;

rollback:
  dm_db_rollback(pstDb);
  if (NULL != pi64Slots)
  {
    dm_free_tag(pi64Slots);
  }
  if (NULL != pastRows)
  {
    dm_free_tag(pastRows);
  }
  return iRc;
}

static int bf_chat__repair_push_bad_conv(dm_io int64 **ppi64Bad, dm_io uint32 *pu32Cnt,
                                         dm_io uint32 *pu32Cap, dm_in int64 i64ConvID)
{
  if (*pu32Cnt >= *pu32Cap)
  {
    uint32 u32NewCap = (0u == *pu32Cap) ? 8u : (*pu32Cap * 2u);
    int64 *pi64New =
        (NULL == *ppi64Bad)
            ? (int64 *)dm_malloc_tag((size_t)u32NewCap * sizeof(int64), DM_MEM_TAG_SCENARIO)
            : (int64 *)dm_realloc_tag(*ppi64Bad, (size_t)u32NewCap * sizeof(int64));
    if (NULL == pi64New)
    {
      return DM_ALLOC;
    }
    *ppi64Bad = pi64New;
    *pu32Cap = u32NewCap;
  }
  (*ppi64Bad)[(*pu32Cnt)++] = i64ConvID;
  return DM_OK;
}

int bf_chat__repair_inverted_conv_seq_init(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstS = NULL;
  int64 *pi64Bad = NULL;
  uint32 u32BadCnt = 0u;
  uint32 u32BadCap = 0u;
  int64 i64CurConv = -1;
  int64 i64RunMaxMs = 0;
  bool_t bMarked = DM_FALSE;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if (NULL == pstDb)
  {
    return DM_OK;
  }
  iRc = dm_db_prep(
      pstDb, "SELECT conv_id, created_ms FROM chat_msg ORDER BY conv_id ASC, conv_seq ASC;", &pstS);
  if (DM_OK != iRc)
  {
    return DM_OK;
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    int64 i64Cid = dm_db_col_int64(pstS, 0);
    int64 i64Ms = dm_db_col_int64(pstS, 1);
    if (i64Cid != i64CurConv)
    {
      i64CurConv = i64Cid;
      i64RunMaxMs = i64Ms;
      bMarked = DM_FALSE;
      continue;
    }
    if ((DM_FALSE == bMarked) && ((i64Ms + BF_CHAT_SEQ_SKEW_TOL_MS) < i64RunMaxMs))
    {
      iRc = bf_chat__repair_push_bad_conv(&pi64Bad, &u32BadCnt, &u32BadCap, i64Cid);
      if (DM_OK != iRc)
      {
        dm_db_finalize(pstS);
        if (NULL != pi64Bad)
        {
          dm_free_tag(pi64Bad);
        }
        return iRc;
      }
      bMarked = DM_TRUE;
    }
    if (i64Ms > i64RunMaxMs)
    {
      i64RunMaxMs = i64Ms;
    }
  }
  dm_db_finalize(pstS);

  iRc = DM_OK;
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32BadCnt); u32I++)
  {
    iRc = bf_chat__repair_one_conv_seq_db(pstDb, pi64Bad[u32I]);
  }
  if (NULL != pi64Bad)
  {
    dm_free_tag(pi64Bad);
  }
  return iRc;
}
