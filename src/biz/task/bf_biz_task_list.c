/**
 ******************************************************************************
 * @file    bf_biz_task_list.c
 * @brief   B3 任务看板列表查询、状态聚合计数与紧凑分页引擎（覆盖索引快路径、
 *          跨项目暂停态按需联查、Board/Flat/Single-Task 三模式统一调度）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.task.list"

#include "bf_biz_task_priv.h"

#include <string.h>

#define BF_TASK_COLS_FULL                                                                          \
  "id, task_uid, proj_id, batch_id, upstream_id, assignee_bot_id, stage, title, "                  \
  "description, accept_criteria, status, progress_pct, submit_note, reject_reason, "               \
  "reject_count, created_ms, updated_ms, creator_bot_id"

#define BF_TASK_COLS_COMPACT                                                                       \
  "id, task_uid, proj_id, batch_id, upstream_id, assignee_bot_id, stage, title, "                  \
  "'', '', status, progress_pct, '', reject_reason, "                                              \
  "reject_count, created_ms, updated_ms, creator_bot_id"

typedef struct task_list_job
{
  int64 i64ProjID;
  char acStatus[16];
  int64 i64AssigneeBotID;
  int64 i64BatchID;
  int64 i64TaskID;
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
    return 0u;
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
  if (DM_FALSE == pstJ->bIncludeDone)
  {
    return "AND status IN ('TODO','OPEN','DOING','IN_PROGRESS','REVIEW','BLOCKED') ";
  }
  return "";
}

static int task__list_query_flat_db(dm_in dm_db_st *pstDb, dm_io task_list_job_st *pstJ,
                                    dm_in bool_t bProjFast, dm_in bool_t bHasLegacyDone,
                                    dm_io uint32 *pu32Cap)
{
  dm_stmt_st *pstStmt = NULL;
  char acSql[512];
  bool_t bBindStatus = DM_FALSE;
  int iRc = DM_OK;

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
  return DM_OK;
}

static void task__list_done(dm_in int iRc, dm_io void *pvUser)
{
  task_list_job_st *pstJ = (task_list_job_st *)pvUser;

  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  if (NULL != pstJ->stRes.pstItems)
  {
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
    pstJ->i64AssigneeBotID = pstOpts->i64AssigneeBotID;
    pstJ->i64BatchID = pstOpts->i64BatchID;
    pstJ->i64TaskID = pstOpts->i64TaskID;
    pstJ->bIncludeDone = pstOpts->bIncludeDone;
    pstJ->bBoardMode = pstOpts->bBoardMode;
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
