/**
 ******************************************************************************
 * @file    bf_biz_task_list.c
 * @brief   B3 任务看板列表查询、状态聚合计数与紧凑分页引擎（覆盖索引快路径、
 *          跨项目暂停态按需联查、Board/Flat/Single-Task 三模式统一调度）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.task.list"

#include "bf_biz_task_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "common/bf_jbuf.h"

#include <dm/utf8.h>

#include <stdio.h>
#include <string.h>

#define BF_TASK_COLS_FULL                                                                          \
  "id, task_uid, proj_id, batch_id, upstream_id, assignee_bot_id, stage, title, "                  \
  "description, accept_criteria, status, progress_pct, submit_note, reject_reason, "               \
  "reject_count, created_ms, updated_ms, creator_bot_id, parent_task_id, "                         \
  "verbatim_intent, ref_files_json, raw_metrics_json, blindspots_json"

#define BF_TASK_COLS_COMPACT                                                                       \
  "id, task_uid, proj_id, batch_id, upstream_id, assignee_bot_id, stage, title, "                  \
  "'', '', status, progress_pct, '', reject_reason, "                                              \
  "reject_count, created_ms, updated_ms, creator_bot_id, parent_task_id, "                         \
  "'', '[]', '', '[]'"

typedef struct task_list_job
{
  int64 i64ProjID;
  char acStatus[16];
  char acStatusGroup[16]; /* BF-663: "" | "active" | "archived" | "all" */
  int64 i64AssigneeBotID;
  int64 i64BatchID;
  int64 i64TaskID;
  int64 i64UpdatedAfterMs;
  bool_t bCursorMode;
  bool_t bIncludeDone;
  bool_t bPaginated;
  bool_t bBoardMode;
  bool_t bCompact;
  uint32 u32Limit;
  uint32 u32Offset;
  uint32 u32DoneLimit;
  uint32 u32DoneOffset;
  bf_task_list_res_st stRes;
  bf_task_list_cb pfDone;
  void *pvUser;
} task_list_job_st;

static bool_t task__status_group_valid(dm_in const char *pcGroup)
{
  if ((NULL == pcGroup) || ('\0' == pcGroup[0]))
    return DM_TRUE;
  return ((0 == strcmp(pcGroup, "active")) || (0 == strcmp(pcGroup, "archived")) ||
          (0 == strcmp(pcGroup, "all")))
             ? DM_TRUE
             : DM_FALSE;
}

static uint32 task__list_derive_total(dm_in const task_list_job_st *pstJ)
{
  const bf_task_list_res_st *pstR = &pstJ->stRes;
  if ((pstJ->i64TaskID > 0) || (DM_TRUE == pstJ->bBoardMode))
  {
    return pstR->u32ActiveCount + pstR->u32DoneTotalCount;
  }
  if ('\0' != pstJ->acStatus[0])
  {
    if (0 == strcmp(pstJ->acStatus, "TODO"))
      return pstR->u32TodoCount;
    if (0 == strcmp(pstJ->acStatus, "DOING"))
      return pstR->u32DoingCount;
    if (0 == strcmp(pstJ->acStatus, "REVIEW"))
      return pstR->u32ReviewCount;
    if (0 == strcmp(pstJ->acStatus, "BLOCKED"))
      return pstR->u32BlockedCount;
    if (0 == strcmp(pstJ->acStatus, "ACCEPTED"))
      return pstR->u32DoneTotalCount;
    if ((0 == strcmp(pstJ->acStatus, "CANCELLED")) || (0 == strcmp(pstJ->acStatus, "CANCELED")))
      return pstR->u32CancelledCount;
    return 0u;
  }
  if ('\0' != pstJ->acStatusGroup[0])
  {
    if (0 == strcmp(pstJ->acStatusGroup, "active"))
      return pstR->u32ActiveCount;
    if (0 == strcmp(pstJ->acStatusGroup, "archived"))
      return pstR->u32DoneTotalCount;
    return pstR->u32ActiveCount + pstR->u32DoneTotalCount;
  }
  if (DM_FALSE == pstJ->bIncludeDone)
  {
    return pstR->u32ActiveCount;
  }
  return pstR->u32ActiveCount + pstR->u32DoneTotalCount;
}

static int task__list_count_by_status_db(dm_in dm_db_st *pstDb, dm_io task_list_job_st *pstJ,
                                         dm_in bool_t bProjFast, dm_out bool_t *pbHasLegacyDone)
{
  dm_stmt_st *pstStmt = NULL;
  const char *pcSql =
      (DM_TRUE == bProjFast)
          ? "SELECT status, COUNT(*) FROM task_item WHERE proj_id = ?1 GROUP BY status;"
          : "SELECT status, COUNT(*) FROM task_item "
            "WHERE (?1 = 0 OR proj_id = ?1) "
            "  AND (?2 = 0 OR assignee_bot_id = ?2) "
            "  AND (?3 = 0 OR batch_id = ?3) "
            "GROUP BY status;";
  int iRc = dm_db_prep(pstDb, pcSql, &pstStmt);

  *pbHasLegacyDone = DM_FALSE;
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
  if (DM_FALSE == bProjFast)
  {
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64AssigneeBotID);
    (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64BatchID);
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstStmt)))
  {
    const char *pcSt = dm_db_col_text(pstStmt, 0);
    int64 i64N = dm_db_col_int64(pstStmt, 1);
    uint32 u32N = (i64N > 0) ? (uint32)i64N : 0u;
    if (NULL == pcSt)
      continue;
    if ((0 == strcmp(pcSt, "TODO")) || (0 == strcmp(pcSt, "OPEN")))
      pstJ->stRes.u32TodoCount += u32N;
    else if ((0 == strcmp(pcSt, "DOING")) || (0 == strcmp(pcSt, "IN_PROGRESS")))
      pstJ->stRes.u32DoingCount += u32N;
    else if (0 == strcmp(pcSt, "REVIEW"))
      pstJ->stRes.u32ReviewCount += u32N;
    else if (0 == strcmp(pcSt, "BLOCKED"))
      pstJ->stRes.u32BlockedCount += u32N;
    else if (0 == strcmp(pcSt, "ACCEPTED"))
      pstJ->stRes.u32DoneTotalCount += u32N;
    else if (0 == strcmp(pcSt, "DONE"))
    {
      pstJ->stRes.u32DoneTotalCount += u32N;
      *pbHasLegacyDone = DM_TRUE;
    }
    else if ((0 == strcmp(pcSt, "CANCELLED")) || (0 == strcmp(pcSt, "CANCELED")))
    {
      pstJ->stRes.u32CancelledCount += u32N;
    }
  }
  dm_db_finalize(pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  pstJ->stRes.u32ActiveCount = pstJ->stRes.u32TodoCount + pstJ->stRes.u32DoingCount +
                               pstJ->stRes.u32ReviewCount + pstJ->stRes.u32BlockedCount;
  pstJ->stRes.u32TotalCount = task__list_derive_total(pstJ);
  return DM_OK;
}

static bool_t task__list_has_applicable_pause_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID)
{
  dm_stmt_st *pstStmt = NULL;
  bool_t bHas = DM_FALSE;

  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT 1 FROM task_pause "
                          "WHERE (?1 <= 0 OR proj_id = ?1 OR proj_id = 0 "
                          "       OR scope_type IN ('bot', 'task')) LIMIT 1;",
                          &pstStmt))
  {
    return DM_TRUE;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    bHas = DM_TRUE;
  }
  dm_db_finalize(pstStmt);
  return bHas;
}

static int task__list_append_stmt_db(dm_io dm_stmt_st *pstStmt, dm_io task_list_job_st *pstJ,
                                     dm_io uint32 *pu32Cap, dm_out uint32 *pu32Added)
{
  int iRc = DM_OK;
  uint32 u32Added = 0u;

  while (DM_DB_ROW == (iRc = dm_db_step(pstStmt)))
  {
    bf_task_item_st *pstItem = NULL;
    if (pstJ->stRes.u32Count >= *pu32Cap)
    {
      uint32 u32NewCap = (*pu32Cap > 0u) ? (*pu32Cap * 2u) : 8u;
      bf_task_item_st *pstNew = (bf_task_item_st *)dm_realloc_tag(
          pstJ->stRes.pstItems, (size_t)u32NewCap * sizeof(bf_task_item_st));
      if (NULL == pstNew)
      {
        return DM_ALLOC;
      }
      pstJ->stRes.pstItems = pstNew;
      *pu32Cap = u32NewCap;
    }
    pstItem = &pstJ->stRes.pstItems[pstJ->stRes.u32Count];
    task__fill_item_from_stmt_db(pstStmt, pstItem);
    if (DM_FALSE == pstJ->bCompact)
    {
      task__fill_item_ext_cols_db(pstStmt, pstItem);
    }
    if ((DM_TRUE == pstJ->bCompact) && ('\0' != pstItem->acRejectReason[0]))
    {
      size_t uSafe = task__utf8_trunc_len(pstItem->acRejectReason, BF_TASK_COMPACT_REASON_MAX);
      pstItem->acRejectReason[uSafe] = '\0';
    }
    pstJ->stRes.u32Count++;
    u32Added++;
  }
  if (NULL != pu32Added)
  {
    *pu32Added = u32Added;
  }
  return iRc;
}

static int task__list_query_single_db(dm_in dm_db_st *pstDb, dm_io task_list_job_st *pstJ,
                                      dm_io uint32 *pu32Cap)
{
  dm_stmt_st *pstStmt = NULL;
  const char *pcSql = (DM_TRUE == pstJ->bCompact)
                          ? "SELECT " BF_TASK_COLS_COMPACT
                            " FROM task_item WHERE id = ?1 AND (?2 = 0 OR proj_id = ?2) LIMIT 1;"
                          : "SELECT " BF_TASK_COLS_FULL
                            " FROM task_item WHERE id = ?1 AND (?2 = 0 OR proj_id = ?2) LIMIT 1;";
  int iRc = dm_db_prep(pstDb, pcSql, &pstStmt);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64TaskID);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ProjID);
  iRc = task__list_append_stmt_db(pstStmt, pstJ, pu32Cap, NULL);
  dm_db_finalize(pstStmt);
  pstJ->stRes.bHasMoreDone = (pstJ->stRes.u32DoneTotalCount > 0u) ? DM_TRUE : DM_FALSE;
  return iRc;
}

static int task__list_query_board_db(dm_in dm_db_st *pstDb, dm_io task_list_job_st *pstJ,
                                     dm_in bool_t bProjFast, dm_in bool_t bHasLegacyDone,
                                     dm_io uint32 *pu32Cap)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32ActRet = 0u;
  uint32 u32DoneRet = 0u;
  int iRc = DM_OK;

  if (pstJ->stRes.u32ActiveCount > 0u)
  {
    const char *pcActSql = NULL;
    if (DM_TRUE == bProjFast)
    {
      pcActSql = (DM_TRUE == pstJ->bCompact)
                     ? "SELECT " BF_TASK_COLS_COMPACT " FROM task_item WHERE proj_id = ?1 "
                       "AND status IN ('TODO','OPEN','DOING','IN_PROGRESS','REVIEW','BLOCKED') "
                       "ORDER BY id DESC LIMIT ?2;"
                     : "SELECT " BF_TASK_COLS_FULL " FROM task_item WHERE proj_id = ?1 "
                       "AND status IN ('TODO','OPEN','DOING','IN_PROGRESS','REVIEW','BLOCKED') "
                       "ORDER BY id DESC LIMIT ?2;";
    }
    else
    {
      pcActSql = (DM_TRUE == pstJ->bCompact)
                     ? "SELECT " BF_TASK_COLS_COMPACT
                       " FROM task_item WHERE (?1 = 0 OR proj_id = ?1) "
                       "AND status IN ('TODO','OPEN','DOING','IN_PROGRESS','REVIEW','BLOCKED') "
                       "AND (?2 = 0 OR assignee_bot_id = ?2) AND (?3 = 0 OR batch_id = ?3) "
                       "ORDER BY id DESC LIMIT ?4;"
                     : "SELECT " BF_TASK_COLS_FULL " FROM task_item WHERE (?1 = 0 OR proj_id = ?1) "
                       "AND status IN ('TODO','OPEN','DOING','IN_PROGRESS','REVIEW','BLOCKED') "
                       "AND (?2 = 0 OR assignee_bot_id = ?2) AND (?3 = 0 OR batch_id = ?3) "
                       "ORDER BY id DESC LIMIT ?4;";
    }
    iRc = dm_db_prep(pstDb, pcActSql, &pstStmt);
    if (DM_OK != iRc)
      return iRc;
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
    if (DM_TRUE == bProjFast)
    {
      (void)dm_db_bind_int64(pstStmt, 2, (int64)BF_TASK_LIST_ACTIVE_MAX);
    }
    else
    {
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64AssigneeBotID);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64BatchID);
      (void)dm_db_bind_int64(pstStmt, 4, (int64)BF_TASK_LIST_ACTIVE_MAX);
    }
    iRc = task__list_append_stmt_db(pstStmt, pstJ, pu32Cap, &u32ActRet);
    dm_db_finalize(pstStmt);
    if (DM_OK != iRc)
      return iRc;
  }

  if ((DM_TRUE == pstJ->bIncludeDone) && (pstJ->u32DoneLimit > 0u) &&
      (pstJ->stRes.u32DoneTotalCount > pstJ->u32DoneOffset))
  {
    const char *pcDoneSql = NULL;
    if ((DM_TRUE == bProjFast) && (DM_FALSE == bHasLegacyDone))
    {
      pcDoneSql = (DM_TRUE == pstJ->bCompact)
                      ? "SELECT " BF_TASK_COLS_COMPACT
                        " FROM task_item WHERE proj_id = ?1 AND status = 'ACCEPTED' "
                        "ORDER BY id DESC LIMIT ?2 OFFSET ?3;"
                      : "SELECT " BF_TASK_COLS_FULL
                        " FROM task_item WHERE proj_id = ?1 AND status = 'ACCEPTED' "
                        "ORDER BY id DESC LIMIT ?2 OFFSET ?3;";
    }
    else if (DM_TRUE == bProjFast)
    {
      pcDoneSql = (DM_TRUE == pstJ->bCompact)
                      ? "SELECT " BF_TASK_COLS_COMPACT
                        " FROM task_item WHERE proj_id = ?1 AND status IN ('ACCEPTED','DONE') "
                        "ORDER BY id DESC LIMIT ?2 OFFSET ?3;"
                      : "SELECT " BF_TASK_COLS_FULL
                        " FROM task_item WHERE proj_id = ?1 AND status IN ('ACCEPTED','DONE') "
                        "ORDER BY id DESC LIMIT ?2 OFFSET ?3;";
    }
    else
    {
      pcDoneSql =
          (DM_TRUE == pstJ->bCompact)
              ? "SELECT " BF_TASK_COLS_COMPACT " FROM task_item WHERE (?1 = 0 OR proj_id = ?1) "
                "AND status IN ('ACCEPTED','DONE') "
                "AND (?2 = 0 OR assignee_bot_id = ?2) AND (?3 = 0 OR batch_id = ?3) "
                "ORDER BY id DESC LIMIT ?4 OFFSET ?5;"
              : "SELECT " BF_TASK_COLS_FULL " FROM task_item WHERE (?1 = 0 OR proj_id = ?1) "
                "AND status IN ('ACCEPTED','DONE') "
                "AND (?2 = 0 OR assignee_bot_id = ?2) AND (?3 = 0 OR batch_id = ?3) "
                "ORDER BY id DESC LIMIT ?4 OFFSET ?5;";
    }
    iRc = dm_db_prep(pstDb, pcDoneSql, &pstStmt);
    if (DM_OK != iRc)
      return iRc;
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
    if (DM_TRUE == bProjFast)
    {
      (void)dm_db_bind_int64(pstStmt, 2, (int64)pstJ->u32DoneLimit);
      (void)dm_db_bind_int64(pstStmt, 3, (int64)pstJ->u32DoneOffset);
    }
    else
    {
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64AssigneeBotID);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64BatchID);
      (void)dm_db_bind_int64(pstStmt, 4, (int64)pstJ->u32DoneLimit);
      (void)dm_db_bind_int64(pstStmt, 5, (int64)pstJ->u32DoneOffset);
    }
    iRc = task__list_append_stmt_db(pstStmt, pstJ, pu32Cap, &u32DoneRet);
    dm_db_finalize(pstStmt);
    if (DM_OK != iRc)
      return iRc;
  }

  pstJ->stRes.u32DoneReturned = u32DoneRet;
  pstJ->stRes.u32DoneLimit = (DM_TRUE == pstJ->bIncludeDone) ? pstJ->u32DoneLimit : 0u;
  pstJ->stRes.u32DoneOffset = (DM_TRUE == pstJ->bIncludeDone) ? pstJ->u32DoneOffset : 0u;
  pstJ->stRes.bHasMoreDone = (((uint64)pstJ->stRes.u32DoneOffset + (uint64)u32DoneRet) <
                              (uint64)pstJ->stRes.u32DoneTotalCount)
                                 ? DM_TRUE
                                 : DM_FALSE;
  pstJ->stRes.bHasMore =
      ((DM_TRUE == pstJ->stRes.bHasMoreDone) || (u32ActRet < pstJ->stRes.u32ActiveCount))
          ? DM_TRUE
          : DM_FALSE;
  return DM_OK;
}

static const char *task__list_flat_status_clause(dm_in const task_list_job_st *pstJ,
                                                 dm_out bool_t *pbBindStatus)
{
  *pbBindStatus = DM_FALSE;
  if ('\0' != pstJ->acStatus[0])
  {
    if (0 == strcmp(pstJ->acStatus, "ACCEPTED"))
      return "AND status IN ('ACCEPTED','DONE') ";
    if (0 == strcmp(pstJ->acStatus, "DOING"))
      return "AND status IN ('DOING','IN_PROGRESS') ";
    if (0 == strcmp(pstJ->acStatus, "TODO"))
      return "AND status IN ('TODO','OPEN') ";
    *pbBindStatus = DM_TRUE;
    return "AND status = ?4 ";
  }
  if ('\0' != pstJ->acStatusGroup[0])
  {
    if (0 == strcmp(pstJ->acStatusGroup, "active"))
      return "AND status IN ('TODO','OPEN','DOING','IN_PROGRESS','REVIEW','BLOCKED') ";
    if (0 == strcmp(pstJ->acStatusGroup, "archived"))
      return "AND status IN ('ACCEPTED','DONE') ";
    return "";
  }
  if (DM_FALSE == pstJ->bIncludeDone)
  {
    return "AND status IN ('TODO','OPEN','DOING','IN_PROGRESS','REVIEW','BLOCKED') ";
  }
  return "";
}

static int task__list_query_cursor_db(dm_in dm_db_st *pstDb, dm_io task_list_job_st *pstJ,
                                      dm_io uint32 *pu32Cap)
{
  dm_stmt_st *pstStmt = NULL;
  char acSql[1024];
  bool_t bBindStatus = DM_FALSE;
  const char *pcCols = (DM_TRUE == pstJ->bCompact) ? BF_TASK_COLS_COMPACT : BF_TASK_COLS_FULL;
  const char *pcStClause = task__list_flat_status_clause(pstJ, &bBindStatus);
  const char *pcCurClause = (pstJ->i64UpdatedAfterMs > 0) ? "AND updated_ms > ?7 " : "";
  uint32 u32FetchLim = (pstJ->u32Limit > 0u) ? (pstJ->u32Limit + 1u) : 0u;
  int iRc = DM_OK;

  (void)snprintf(acSql, sizeof(acSql),
                 "SELECT %s FROM task_item "
                 "WHERE (?1 = 0 OR proj_id = ?1) "
                 "AND (?2 = 0 OR assignee_bot_id = ?2) "
                 "AND (?3 = 0 OR batch_id = ?3) %s%s"
                 "ORDER BY updated_ms ASC, id ASC LIMIT ?5 OFFSET ?6;",
                 pcCols, pcStClause, pcCurClause);
  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64AssigneeBotID);
  (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64BatchID);
  if (DM_TRUE == bBindStatus)
    (void)dm_db_bind_text(pstStmt, 4, pstJ->acStatus, -1);
  (void)dm_db_bind_int64(pstStmt, 5, (int64)u32FetchLim);
  (void)dm_db_bind_int64(pstStmt, 6, (int64)pstJ->u32Offset);
  if (pstJ->i64UpdatedAfterMs > 0)
    (void)dm_db_bind_int64(pstStmt, 7, pstJ->i64UpdatedAfterMs);

  iRc = task__list_append_stmt_db(pstStmt, pstJ, pu32Cap, NULL);
  dm_db_finalize(pstStmt);
  if (DM_OK != iRc)
    return iRc;

  pstJ->stRes.u32Limit = pstJ->u32Limit;
  pstJ->stRes.u32Offset = pstJ->u32Offset;
  if ((pstJ->u32Limit > 0u) && (pstJ->stRes.u32Count > pstJ->u32Limit))
  {
    pstJ->stRes.u32Count = pstJ->u32Limit;
    pstJ->stRes.bHasMore = DM_TRUE;
    pstJ->stRes.i64NextCursorMs = pstJ->stRes.pstItems[pstJ->stRes.u32Count - 1u].i64UpdatedMs;
  }
  else
  {
    pstJ->stRes.bHasMore = DM_FALSE;
    pstJ->stRes.i64NextCursorMs = 0;
  }
  if ((0 == strcmp(pstJ->acStatusGroup, "archived")) || (0 == strcmp(pstJ->acStatus, "ACCEPTED")))
  {
    pstJ->stRes.u32DoneReturned = pstJ->stRes.u32Count;
    pstJ->stRes.u32DoneLimit = pstJ->u32Limit;
    pstJ->stRes.u32DoneOffset = pstJ->u32Offset;
    pstJ->stRes.bHasMoreDone = pstJ->stRes.bHasMore;
  }
  return DM_OK;
}

static int task__list_query_flat_db(dm_in dm_db_st *pstDb, dm_io task_list_job_st *pstJ,
                                    dm_in bool_t bProjFast, dm_in bool_t bHasLegacyDone,
                                    dm_io uint32 *pu32Cap)
{
  dm_stmt_st *pstStmt = NULL;
  char acSql[1024];
  bool_t bBindStatus = DM_FALSE;
  int iRc = DM_OK;

  if (DM_TRUE == pstJ->bCursorMode)
  {
    return task__list_query_cursor_db(pstDb, pstJ, pu32Cap);
  }

  if ((DM_TRUE == bProjFast) && (DM_TRUE == pstJ->bPaginated) &&
      (0 == strcmp(pstJ->acStatus, "ACCEPTED")) && (DM_FALSE == bHasLegacyDone))
  {
    const char *pcFastSql = (DM_TRUE == pstJ->bCompact)
                                ? "SELECT " BF_TASK_COLS_COMPACT
                                  " FROM task_item WHERE proj_id = ?1 AND status = 'ACCEPTED' "
                                  "ORDER BY id DESC LIMIT ?2 OFFSET ?3;"
                                : "SELECT " BF_TASK_COLS_FULL
                                  " FROM task_item WHERE proj_id = ?1 AND status = 'ACCEPTED' "
                                  "ORDER BY id DESC LIMIT ?2 OFFSET ?3;";
    iRc = dm_db_prep(pstDb, pcFastSql, &pstStmt);
    if (DM_OK != iRc)
      return iRc;
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
    (void)dm_db_bind_int64(pstStmt, 2, (int64)pstJ->u32Limit);
    (void)dm_db_bind_int64(pstStmt, 3, (int64)pstJ->u32Offset);
  }
  else
  {
    const char *pcCols = (DM_TRUE == pstJ->bCompact) ? BF_TASK_COLS_COMPACT : BF_TASK_COLS_FULL;
    const char *pcStClause = task__list_flat_status_clause(pstJ, &bBindStatus);
    const char *pcTail = (DM_TRUE == pstJ->bPaginated) ? "ORDER BY id DESC LIMIT ?5 OFFSET ?6;"
                                                       : "ORDER BY id DESC;";
    (void)snprintf(acSql, sizeof(acSql),
                   "SELECT %s FROM task_item "
                   "WHERE (?1 = 0 OR proj_id = ?1) "
                   "AND (?2 = 0 OR assignee_bot_id = ?2) "
                   "AND (?3 = 0 OR batch_id = ?3) %s%s",
                   pcCols, pcStClause, pcTail);
    iRc = dm_db_prep(pstDb, acSql, &pstStmt);
    if (DM_OK != iRc)
      return iRc;
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64AssigneeBotID);
    (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64BatchID);
    if (DM_TRUE == bBindStatus)
    {
      (void)dm_db_bind_text(pstStmt, 4, pstJ->acStatus, -1);
    }
    if (DM_TRUE == pstJ->bPaginated)
    {
      (void)dm_db_bind_int64(pstStmt, 5, (int64)pstJ->u32Limit);
      (void)dm_db_bind_int64(pstStmt, 6, (int64)pstJ->u32Offset);
    }
  }

  iRc = task__list_append_stmt_db(pstStmt, pstJ, pu32Cap, NULL);
  dm_db_finalize(pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  pstJ->stRes.u32Limit = pstJ->u32Limit;
  pstJ->stRes.u32Offset = pstJ->u32Offset;
  pstJ->stRes.bHasMore =
      ((DM_TRUE == pstJ->bPaginated) && (((uint64)pstJ->u32Offset + (uint64)pstJ->stRes.u32Count) <
                                         (uint64)pstJ->stRes.u32TotalCount))
          ? DM_TRUE
          : DM_FALSE;
  if (0 == strcmp(pstJ->acStatus, "ACCEPTED"))
  {
    pstJ->stRes.u32DoneReturned = pstJ->stRes.u32Count;
    pstJ->stRes.u32DoneLimit = pstJ->u32Limit;
    pstJ->stRes.u32DoneOffset = pstJ->u32Offset;
    pstJ->stRes.bHasMoreDone = pstJ->stRes.bHasMore;
  }
  return DM_OK;
}

static int task__list_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_list_job_st *pstJ = (task_list_job_st *)pvUser;
  bool_t bProjFast =
      ((pstJ->i64ProjID > 0) && (0 == pstJ->i64AssigneeBotID) && (0 == pstJ->i64BatchID))
          ? DM_TRUE
          : DM_FALSE;
  bool_t bHasLegacyDone = DM_FALSE;
  uint32 u32InitCap = 8u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  iRc = task__list_count_by_status_db(pstDb, pstJ, bProjFast, &bHasLegacyDone);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (pstJ->stRes.u32TotalCount > 8u)
  {
    u32InitCap = (pstJ->stRes.u32TotalCount < 32u) ? pstJ->stRes.u32TotalCount : 32u;
  }
  pstJ->stRes.pstItems =
      (bf_task_item_st *)dm_calloc_tag(u32InitCap, sizeof(bf_task_item_st), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->stRes.pstItems)
  {
    return DM_ALLOC;
  }

  if (pstJ->i64TaskID > 0)
  {
    iRc = task__list_query_single_db(pstDb, pstJ, &u32InitCap);
  }
  else if (DM_TRUE == pstJ->bBoardMode)
  {
    iRc = task__list_query_board_db(pstDb, pstJ, bProjFast, bHasLegacyDone, &u32InitCap);
  }
  else
  {
    iRc = task__list_query_flat_db(pstDb, pstJ, bProjFast, bHasLegacyDone, &u32InitCap);
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }

  task__list_load_paused_scopes_db(pstDb, pstJ->i64ProjID, &pstJ->stRes);
  if ((pstJ->stRes.u32Count > 0u) &&
      (DM_TRUE == task__list_has_applicable_pause_db(pstDb, pstJ->i64ProjID)))
  {
    for (u32I = 0u; u32I < pstJ->stRes.u32Count; u32I++)
    {
      task__attach_pause_info_db(pstDb, &pstJ->stRes.pstItems[u32I]);
    }
  }
  if (pstJ->i64ProjID > 0)
  {
    bf_proj_utilization_st stUtil;
    bf_jbuf_st stUjb;
    if ((DM_OK == bf_chat_proj_utilization_compute_db(pstDb, pstJ->i64ProjID, &stUtil)) &&
        (DM_OK == bf_jbuf_init(&stUjb, 256u, DM_MEM_TAG_SCENARIO)))
    {
      if ((DM_OK == bf_chat_append_utilization_json(&stUtil, &stUjb)) && (NULL != stUjb.pcBuf))
      {
        if (stUjb.uLen < sizeof(pstJ->stRes.acUtilizationJson))
        {
          memcpy(pstJ->stRes.acUtilizationJson, stUjb.pcBuf, stUjb.uLen + 1u);
          pstJ->stRes.bHasUtilization = DM_TRUE;
        }
        else
        {
          DM_LOG_WARN("task.list utilization json truncated/dropped: proj=%lld len=%llu cap=%llu",
                      (long long)pstJ->i64ProjID, (unsigned long long)stUjb.uLen,
                      (unsigned long long)sizeof(pstJ->stRes.acUtilizationJson));
        }
      }
      bf_jbuf_fini(&stUjb);
    }
  }
  return DM_OK;
}

static void task__list_done(dm_in int iRc, dm_io void *pvUser)
{
  task_list_job_st *pstJ = (task_list_job_st *)pvUser;
  uint32 u32I = 0u;

  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  if (NULL != pstJ->stRes.pstItems)
  {
    for (u32I = 0u; u32I < pstJ->stRes.u32Count; u32I++)
    {
      bf_task_item_fini_ext(&pstJ->stRes.pstItems[u32I]);
    }
    dm_free_tag(pstJ->stRes.pstItems);
  }
  if (NULL != pstJ->stRes.pstPausedScopes)
  {
    dm_free_tag(pstJ->stRes.pstPausedScopes);
  }
  dm_free_tag(pstJ);
}

int bf_task_list_ex(dm_in const bf_task_list_opts_st *pstOpts, dm_in bf_task_list_cb pfDone,
                    dm_io void *pvUser)
{
  task_list_job_st *pstJ = NULL;
  uint32 u32Lim = 30u;
  int iRc = DM_OK;

  if ((NULL != pstOpts) && (NULL != pstOpts->pcStatusOpt) && ('\0' != pstOpts->pcStatusOpt[0]) &&
      (DM_FALSE == task__status_valid(pstOpts->pcStatusOpt)))
  {
    return DM_INVALID;
  }
  if ((NULL != pstOpts) && (DM_FALSE == task__status_group_valid(pstOpts->pcStatusGroupOpt)))
  {
    return DM_INVALID;
  }
  if ((NULL != pstOpts) && (pstOpts->i64UpdatedAfterMs < 0))
  {
    return DM_INVALID;
  }
  pstJ = (task_list_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->bPaginated = DM_TRUE;
  if (NULL != pstOpts)
  {
    pstJ->i64ProjID = pstOpts->i64ProjID;
    task__copy_str(pstJ->acStatus, sizeof(pstJ->acStatus), task__norm_status(pstOpts->pcStatusOpt));
    task__copy_str(pstJ->acStatusGroup, sizeof(pstJ->acStatusGroup),
                   (NULL != pstOpts->pcStatusGroupOpt) ? pstOpts->pcStatusGroupOpt : "");
    pstJ->i64AssigneeBotID = pstOpts->i64AssigneeBotID;
    pstJ->i64BatchID = pstOpts->i64BatchID;
    pstJ->i64TaskID = pstOpts->i64TaskID;
    pstJ->i64UpdatedAfterMs = pstOpts->i64UpdatedAfterMs;
    pstJ->bCursorMode =
        (('\0' != pstJ->acStatusGroup[0]) || (DM_TRUE == pstOpts->bHasUpdatedAfterMs) ||
         (pstOpts->i64UpdatedAfterMs > 0))
            ? DM_TRUE
            : DM_FALSE;
    pstJ->bIncludeDone = pstOpts->bIncludeDone;
    pstJ->bBoardMode = (DM_TRUE == pstJ->bCursorMode) ? DM_FALSE : pstOpts->bBoardMode;
    pstJ->bCompact = pstOpts->bCompact;
    pstJ->u32DoneLimit = (pstOpts->u32DoneLimit > BF_TASK_LIST_DONE_MAX) ? BF_TASK_LIST_DONE_MAX
                                                                         : pstOpts->u32DoneLimit;
    pstJ->u32DoneOffset = pstOpts->u32DoneOffset;
    if ((pstJ->i64TaskID > 0) || (DM_TRUE == pstJ->bBoardMode) ||
        (DM_TRUE == pstOpts->bUnpaginated))
    {
      pstJ->bPaginated = DM_FALSE;
      u32Lim = 0u;
      pstJ->u32Offset = 0u;
    }
    else
    {
      if (pstOpts->u32Limit > 0u)
      {
        u32Lim =
            (pstOpts->u32Limit > BF_TASK_LIST_PAGE_MAX) ? BF_TASK_LIST_PAGE_MAX : pstOpts->u32Limit;
      }
      pstJ->u32Offset = pstOpts->u32Offset;
    }
  }
  pstJ->u32Limit = u32Lim;
  pstJ->stRes.bCompact = pstJ->bCompact;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(task__list_db_job, task__list_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== BF-921 派发/提审拼装与同步字段辅助 ======================== */

static char *task__list_build_intent_prefix(dm_in const char *pcIntent, dm_in const char *pcRefJson)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  bool_t bHasIntent = ((NULL != pcIntent) && ('\0' != pcIntent[0])) ? DM_TRUE : DM_FALSE;
  size_t uRefCnt = 0u, uI = 0u, uCap = 128u, uPos = 0u;
  char *pcBuf = NULL;
  int iN = 0;

  if ((NULL != pcRefJson) && ('\0' != pcRefJson[0]) && (0 != strcmp(pcRefJson, "[]")))
  {
    pstDoc = dm_json_read(pcRefJson, strlen(pcRefJson), BF_TASK_REF_FILES_JSON_MAX, NULL);
    if (NULL != pstDoc)
    {
      pstRoot = dm_json_doc_root(pstDoc);
      if (DM_JSON_ARR == dm_json_val_type(pstRoot))
      {
        uRefCnt = dm_json_arr_size(pstRoot);
      }
    }
  }
  if ((DM_FALSE == bHasIntent) && (0u == uRefCnt))
  {
    if (NULL != pstDoc)
      dm_json_doc_free(pstDoc);
    return NULL;
  }
  if (DM_TRUE == bHasIntent)
    uCap += strlen(pcIntent) + 8u;
  uCap += (uRefCnt * (BF_TASK_REF_FILE_MAX_BYTES + 8u)) + 32u;
  pcBuf = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pcBuf)
  {
    if (NULL != pstDoc)
      dm_json_doc_free(pstDoc);
    return NULL;
  }
  iN = snprintf(pcBuf, uCap, "[UPSTREAM_VERBATIM_INTENT (READ-ONLY)]\n");
  uPos = (iN > 0) ? (size_t)iN : 0u;
  if (DM_TRUE == bHasIntent)
  {
    size_t uILen = strlen(pcIntent);
    memcpy(pcBuf + uPos, pcIntent, uILen);
    uPos += uILen;
    if ('\n' != pcIntent[uILen - 1u])
      pcBuf[uPos++] = '\n';
  }
  if (uRefCnt > 0u)
  {
    iN = snprintf(pcBuf + uPos, uCap - uPos, "[REF_FILES]\n");
    if (iN > 0)
      uPos += (size_t)iN;
    for (uI = 0u; uI < uRefCnt; uI++)
    {
      const char *pcP = dm_json_val_str(dm_json_arr_get(pstRoot, uI), NULL);
      if ((NULL != pcP) && ('\0' != pcP[0]))
      {
        iN = snprintf(pcBuf + uPos, uCap - uPos, "- %s\n", pcP);
        if (iN > 0)
          uPos += (size_t)iN;
      }
    }
  }
  iN = snprintf(pcBuf + uPos, uCap - uPos, "[/UPSTREAM_VERBATIM_INTENT]\n\n");
  if (iN > 0)
    uPos += (size_t)iN;
  pcBuf[uPos] = '\0';
  if (NULL != pstDoc)
    dm_json_doc_free(pstDoc);
  return pcBuf;
}

char *task__handoff_build_dispatch_body(dm_in int64 i64TaskID, dm_in const char *pcUID,
                                        dm_in const char *pcTitle, dm_in const char *pcDesc,
                                        dm_in const char *pcAcceptCriteria,
                                        dm_in const char *pcVerbatimIntent,
                                        dm_in const char *pcRefFilesJson)
{
  char *pcPrefix = task__list_build_intent_prefix(pcVerbatimIntent, pcRefFilesJson);
  char *pcLeanDesc = bf_task__lean_dedupe_dispatch_desc(pcDesc, pcVerbatimIntent, pcRefFilesJson);
  char acHead[384], acSuffix[128];
  const char *pcSafeTitle = (NULL != pcTitle) ? pcTitle : "";
  const char *pcSafeDesc = (NULL != pcLeanDesc) ? pcLeanDesc : ((NULL != pcDesc) ? pcDesc : "");
  const char *pcSafeCrit = (NULL != pcAcceptCriteria) ? pcAcceptCriteria : "";
  size_t uPreLen = (NULL != pcPrefix) ? strlen(pcPrefix) : 0u;
  size_t uDescLen = strlen(pcSafeDesc), uCritLen = strlen(pcSafeCrit);
  size_t uBudget = (uPreLen > 0u) ? BF_TASK_WAKEUP_BODY_CAP : 4096u;
  size_t uCap = uBudget + 1u, uPos = 0u;
  size_t uCritBlock = (uCritLen > 0u) ? (uCritLen + 18u) : 0u;
  size_t uDescBlock = (uDescLen > 0u) ? (uDescLen + 12u) : 0u;
  size_t uHeadLen = 0u, uSufLen = 0u;
  bool_t bTrunc = DM_FALSE;
  char *pcOut = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);

  if (NULL == pcOut)
  {
    dm_free_tag(pcPrefix);
    dm_free_tag(pcLeanDesc);
    return NULL;
  }
  if ((NULL != pcUID) && ('\0' != pcUID[0]))
    (void)snprintf(acHead, sizeof(acHead), "[任务派发 #%lld uid=%s] %s", (long long)i64TaskID,
                   pcUID, pcSafeTitle);
  else
    (void)snprintf(acHead, sizeof(acHead), "[任务派发 #%lld] %s", (long long)i64TaskID,
                   pcSafeTitle);
  uHeadLen = strlen(acHead);
  (void)snprintf(acSuffix, sizeof(acSuffix),
                 "\n...(已截断，请用 botflow_task_list 查询任务 #%lld 全文)", (long long)i64TaskID);
  uSufLen = strlen(acSuffix);

  if (uPreLen > 0u)
  {
    size_t uCopy = (uPreLen < uBudget) ? uPreLen : uBudget;
    memcpy(pcOut + uPos, pcPrefix, uCopy);
    uPos += uCopy;
  }
  dm_free_tag(pcPrefix);
  if ((uPos + uHeadLen) <= uBudget)
  {
    memcpy(pcOut + uPos, acHead, uHeadLen);
    uPos += uHeadLen;
  }
  if ((uPos + uDescBlock + uCritBlock) > uBudget)
  {
    size_t uRem = (uBudget > (uPos + uCritBlock + uSufLen + 12u))
                      ? (uBudget - uPos - uCritBlock - uSufLen - 12u)
                      : 0u;
    if (uDescLen > uRem)
    {
      uDescLen = dm_utf8_safe_len(pcSafeDesc, uDescLen, uRem);
      bTrunc = DM_TRUE;
    }
    uDescBlock = (uDescLen > 0u) ? (uDescLen + 12u) : 0u;
    if ((uPos + uDescBlock + (bTrunc ? uSufLen : 0u) + uCritBlock) > uBudget)
    {
      size_t uCritRem = (uBudget > (uPos + uDescBlock + uSufLen + 18u))
                            ? (uBudget - uPos - uDescBlock - uSufLen - 18u)
                            : 0u;
      uCritLen = dm_utf8_safe_len(pcSafeCrit, uCritLen, uCritRem);
      bTrunc = DM_TRUE;
    }
  }
  if (uDescLen > 0u)
  {
    int iN = snprintf(pcOut + uPos, uCap - uPos, "\n\n描述：\n%.*s", (int)uDescLen, pcSafeDesc);
    if (iN > 0)
      uPos += ((size_t)iN < (uCap - uPos)) ? (size_t)iN : (uCap - uPos - 1u);
  }
  if (uCritLen > 0u)
  {
    int iN = snprintf(pcOut + uPos, uCap - uPos, "\n\n验收标准：\n%.*s", (int)uCritLen, pcSafeCrit);
    if (iN > 0)
      uPos += ((size_t)iN < (uCap - uPos)) ? (size_t)iN : (uCap - uPos - 1u);
  }
  if ((DM_TRUE == bTrunc) && ((uPos + uSufLen) < uCap))
  {
    memcpy(pcOut + uPos, acSuffix, uSufLen);
    uPos += uSufLen;
  }
  pcOut[uPos] = '\0';
  dm_free_tag(pcLeanDesc);
  return pcOut;
}

char *task__handoff_build_submit_body(dm_in int64 i64TaskID, dm_in const char *pcUID,
                                      dm_in const char *pcSubmitNote,
                                      dm_in const char *pcRawMetricsJson,
                                      dm_in const char *pcBlindspotsJson)
{
  const char *pcNote = (NULL != pcSubmitNote) ? pcSubmitNote : "";
  bool_t bHasMetrics =
      ((NULL != pcRawMetricsJson) && ('\0' != pcRawMetricsJson[0])) ? DM_TRUE : DM_FALSE;
  bool_t bHasBlind = ((NULL != pcBlindspotsJson) && ('\0' != pcBlindspotsJson[0]) &&
                      (0 != strcmp(pcBlindspotsJson, "[]")))
                         ? DM_TRUE
                         : DM_FALSE;
  char acHead[128];
  size_t uCap = BF_TASK_BATCH_ROLLUP_CAP + 1u;
  char *pcOut = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
  size_t uHeadLen = 0u, uStructLen = 0u, uNoteAvail = 0u, uSafeNote = 0u, uPos = 0u;

  if (NULL == pcOut)
    return NULL;
  if ((NULL != pcUID) && ('\0' != pcUID[0]))
    (void)snprintf(acHead, sizeof(acHead), "[任务提审 #%lld uid=%s] ", (long long)i64TaskID, pcUID);
  else
    (void)snprintf(acHead, sizeof(acHead), "[任务提审 #%lld] ", (long long)i64TaskID);
  uHeadLen = strlen(acHead);
  if (DM_TRUE == bHasMetrics)
    uStructLen += strlen(pcRawMetricsJson) + 16u;
  if (DM_TRUE == bHasBlind)
    uStructLen += strlen(pcBlindspotsJson) + 16u;
  uNoteAvail = (BF_TASK_BATCH_ROLLUP_CAP > (uHeadLen + uStructLen))
                   ? (BF_TASK_BATCH_ROLLUP_CAP - uHeadLen - uStructLen)
                   : 0u;
  uSafeNote = dm_utf8_safe_len(pcNote, strlen(pcNote), uNoteAvail);
  memcpy(pcOut, acHead, uHeadLen);
  uPos = uHeadLen;
  if (uSafeNote > 0u)
  {
    memcpy(pcOut + uPos, pcNote, uSafeNote);
    uPos += uSafeNote;
  }
  if (DM_TRUE == bHasMetrics)
  {
    int iN = snprintf(pcOut + uPos, uCap - uPos, "\nraw_metrics: %s", pcRawMetricsJson);
    if (iN > 0)
      uPos += ((size_t)iN < (uCap - uPos)) ? (size_t)iN : (uCap - uPos - 1u);
  }
  if (DM_TRUE == bHasBlind)
  {
    int iN = snprintf(pcOut + uPos, uCap - uPos, "\nblindspots: %s", pcBlindspotsJson);
    if (iN > 0)
      uPos += ((size_t)iN < (uCap - uPos)) ? (size_t)iN : (uCap - uPos - 1u);
  }
  pcOut[uPos] = '\0';
  return pcOut;
}

void task__sync_add_handoff_fields_db(dm_in dm_db_st *pstDb, dm_io dm_json_mut_doc_t *pstDoc,
                                      dm_io dm_json_mut_val_t *pstObj, dm_in int64 i64ParentID,
                                      dm_in const char *pcIntent, dm_in const char *pcRefJson,
                                      dm_in const char *pcMetricsJson,
                                      dm_in const char *pcBlindJson)
{
  char acParUid[BF_TASK_UID_CAP] = "";
  if ((i64ParentID > 0) && (NULL != pstDb))
  {
    dm_stmt_st *pstS = NULL;
    if (DM_OK == dm_db_prep(pstDb, "SELECT task_uid FROM task_item WHERE id=?1;", &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, i64ParentID);
      if (DM_DB_ROW == dm_db_step(pstS))
        task__copy_str(acParUid, sizeof(acParUid), dm_db_col_text(pstS, 0));
      dm_db_finalize(pstS);
    }
  }
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "parent_task_uid", acParUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "verbatim_intent",
                                (NULL != pcIntent) ? pcIntent : "");
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "ref_files_json",
                                ((NULL != pcRefJson) && ('\0' != pcRefJson[0])) ? pcRefJson : "[]");
  if (NULL != pcMetricsJson)
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "raw_metrics_json", pcMetricsJson);
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "blindspots_json",
                                  ((NULL != pcBlindJson) && ('\0' != pcBlindJson[0])) ? pcBlindJson
                                                                                      : "[]");
  }
}

int task__sync_apply_handoff_db(dm_in dm_db_st *pstDb, dm_in const char *pcTable,
                                dm_in const char *pcUidCol, dm_in const char *pcUid,
                                dm_in const dm_json_val_t *pstRoot, dm_in bool_t bWithUpward)
{
  const char *pcParUid = dm_json_str(pstRoot, "/parent_task_uid", "");
  int64 i64ParID = 0;
  dm_stmt_st *pstS = NULL;
  char acSql[1024];
  int iRc = DM_OK;

  if ('\0' != pcParUid[0])
  {
    if (DM_OK == dm_db_prep(pstDb, "SELECT id FROM task_item WHERE task_uid=?1;", &pstS))
    {
      (void)dm_db_bind_text(pstS, 1, pcParUid, -1);
      if (DM_DB_ROW == dm_db_step(pstS))
        i64ParID = dm_db_col_int64(pstS, 0);
      dm_db_finalize(pstS);
      pstS = NULL;
    }
  }
  if (DM_TRUE == bWithUpward)
  {
    (void)snprintf(acSql, sizeof(acSql),
                   "UPDATE %s SET parent_task_id=?1, verbatim_intent=?2, ref_files_json=?3, "
                   "raw_metrics_json=?4, blindspots_json=?5 WHERE %s=?6;",
                   pcTable, pcUidCol);
  }
  else
  {
    (void)snprintf(acSql, sizeof(acSql),
                   "UPDATE %s SET parent_task_id=?1, verbatim_intent=?2, ref_files_json=?3 "
                   "WHERE %s=?4;",
                   pcTable, pcUidCol);
  }
  iRc = dm_db_prep(pstDb, acSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, i64ParID);
  (void)dm_db_bind_text(pstS, 2, dm_json_str(pstRoot, "/verbatim_intent", ""), -1);
  (void)dm_db_bind_text(pstS, 3, dm_json_str(pstRoot, "/ref_files_json", "[]"), -1);
  if (DM_TRUE == bWithUpward)
  {
    (void)dm_db_bind_text(pstS, 4, dm_json_str(pstRoot, "/raw_metrics_json", ""), -1);
    (void)dm_db_bind_text(pstS, 5, dm_json_str(pstRoot, "/blindspots_json", "[]"), -1);
    (void)dm_db_bind_text(pstS, 6, pcUid, -1);
  }
  else
  {
    (void)dm_db_bind_text(pstS, 4, pcUid, -1);
  }
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  return iRc;
}

/* ======================== BF-921 扩展列与表列幂等迁移 ======================== */

void bf_task_item_fini_ext(dm_io bf_task_item_st *pstItem)
{
  if (NULL == pstItem)
  {
    return;
  }
  dm_free_tag(pstItem->pcVerbatimIntent);
  dm_free_tag(pstItem->pcRefFilesJson);
  dm_free_tag(pstItem->pcRawMetricsJson);
  dm_free_tag(pstItem->pcBlindspotsJson);
  pstItem->pcVerbatimIntent = NULL;
  pstItem->pcRefFilesJson = NULL;
  pstItem->pcRawMetricsJson = NULL;
  pstItem->pcBlindspotsJson = NULL;
}

char *task__dup_nonempty(dm_in const char *pcSrc, dm_in bool_t bSkipEmptyArr)
{
  size_t uLen = 0u;
  char *pcOut = NULL;
  if ((NULL == pcSrc) || ('\0' == pcSrc[0]) ||
      ((DM_TRUE == bSkipEmptyArr) && (0 == strcmp(pcSrc, "[]"))))
    return NULL;
  uLen = strlen(pcSrc);
  pcOut = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL != pcOut)
    memcpy(pcOut, pcSrc, uLen + 1u);
  return pcOut;
}

void task__fill_item_ext_cols_db(dm_in dm_stmt_st *pstStmt, dm_io bf_task_item_st *pstOut)
{
  pstOut->pcVerbatimIntent = task__dup_nonempty(dm_db_col_text(pstStmt, 19), DM_FALSE);
  pstOut->pcRefFilesJson = task__dup_nonempty(dm_db_col_text(pstStmt, 20), DM_TRUE);
  pstOut->pcRawMetricsJson = task__dup_nonempty(dm_db_col_text(pstStmt, 21), DM_FALSE);
  pstOut->pcBlindspotsJson = task__dup_nonempty(dm_db_col_text(pstStmt, 22), DM_TRUE);
}

int task__read_one_ext_db(dm_in dm_db_st *pstDb, dm_in int64 i64TaskID,
                          dm_out bf_task_item_st *pstOut)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(
      pstDb,
      "SELECT id, task_uid, proj_id, batch_id, upstream_id, assignee_bot_id, stage, title, "
      "description, accept_criteria, status, progress_pct, submit_note, reject_reason, "
      "reject_count, created_ms, updated_ms, creator_bot_id, parent_task_id, "
      "verbatim_intent, ref_files_json, raw_metrics_json, blindspots_json "
      "FROM task_item WHERE id=?1;",
      &pstStmt);

  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstStmt, 1, i64TaskID);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    task__fill_item_from_stmt_db(pstStmt, pstOut);
    task__fill_item_ext_cols_db(pstStmt, pstOut);
    dm_db_finalize(pstStmt);
    task__attach_pause_info_db(pstDb, pstOut);
    return DM_OK;
  }
  dm_db_finalize(pstStmt);
  return (DM_OK == iRc) ? BF_TASK_E_NOT_FOUND : iRc;
}

static bool_t task__table_has_col_init(dm_in dm_db_st *pstDb, dm_in const char *pcTable,
                                       dm_in const char *pcCol)
{
  char acSql[128];
  dm_stmt_st *pstS = NULL;
  bool_t bHas = DM_FALSE;

  (void)snprintf(acSql, sizeof(acSql), "PRAGMA table_info(%s);", pcTable);
  if (DM_OK == dm_db_prep(pstDb, acSql, &pstS))
  {
    while (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcName = dm_db_col_text(pstS, 1);
      if ((NULL != pcName) && (0 == strcmp(pcName, pcCol)))
      {
        bHas = DM_TRUE;
        break;
      }
    }
    dm_db_finalize(pstS);
  }
  return bHas;
}

void task__ensure_w2_columns_init(dm_in dm_db_st *pstDb)
{
  typedef struct col_mig
  {
    const char *pcTable;
    const char *pcCol;
    const char *pcAlter;
  } col_mig_st;
  static const col_mig_st s_astMigs[] = {
      {"task_schedule", "timezone",
       "ALTER TABLE task_schedule ADD COLUMN timezone TEXT NOT NULL DEFAULT '';"},
      {"task_schedule", "last_status",
       "ALTER TABLE task_schedule ADD COLUMN last_status TEXT NOT NULL DEFAULT '';"},
      {"task_schedule", "last_error",
       "ALTER TABLE task_schedule ADD COLUMN last_error TEXT NOT NULL DEFAULT '';"},
      {"task_schedule", "run_count",
       "ALTER TABLE task_schedule ADD COLUMN run_count INTEGER NOT NULL DEFAULT 0;"},
      {"task_schedule", "skip_count",
       "ALTER TABLE task_schedule ADD COLUMN skip_count INTEGER NOT NULL DEFAULT 0;"},
      {"task_batch", "review_woken",
       "ALTER TABLE task_batch ADD COLUMN review_woken INTEGER NOT NULL DEFAULT 0;"},
      {"task_item", "creator_bot_id",
       "ALTER TABLE task_item ADD COLUMN creator_bot_id INTEGER NOT NULL DEFAULT 0;"},
      {"task_item", "parent_task_id",
       "ALTER TABLE task_item ADD COLUMN parent_task_id INTEGER NOT NULL DEFAULT 0;"},
      {"task_item", "verbatim_intent",
       "ALTER TABLE task_item ADD COLUMN verbatim_intent TEXT NOT NULL DEFAULT '';"},
      {"task_item", "ref_files_json",
       "ALTER TABLE task_item ADD COLUMN ref_files_json TEXT NOT NULL DEFAULT '[]';"},
      {"task_item", "raw_metrics_json",
       "ALTER TABLE task_item ADD COLUMN raw_metrics_json TEXT NOT NULL DEFAULT '';"},
      {"task_item", "blindspots_json",
       "ALTER TABLE task_item ADD COLUMN blindspots_json TEXT NOT NULL DEFAULT '[]';"},
      {"task_batch", "parent_task_id",
       "ALTER TABLE task_batch ADD COLUMN parent_task_id INTEGER NOT NULL DEFAULT 0;"},
      {"task_batch", "verbatim_intent",
       "ALTER TABLE task_batch ADD COLUMN verbatim_intent TEXT NOT NULL DEFAULT '';"},
      {"task_batch", "ref_files_json",
       "ALTER TABLE task_batch ADD COLUMN ref_files_json TEXT NOT NULL DEFAULT '[]';"}};
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < ARRAY_SIZE(s_astMigs); u32I++)
  {
    if (DM_FALSE == task__table_has_col_init(pstDb, s_astMigs[u32I].pcTable, s_astMigs[u32I].pcCol))
    {
      (void)dm_db_exec(pstDb, s_astMigs[u32I].pcAlter);
    }
  }
  (void)dm_db_exec(pstDb,
                   "CREATE INDEX IF NOT EXISTS idx_task_item_parent ON task_item(parent_task_id) "
                   "WHERE parent_task_id > 0;");
}
