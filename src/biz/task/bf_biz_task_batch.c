/**
 ******************************************************************************
 * @file    bf_biz_task_batch.c
 * @brief   B3 并行任务批次（task_batch）生命周期、ALL/QUORUM 双阶段栅栏编排
 *          及批次超时扫描与自动顺延实现。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.task.batch"

#include "bf_biz_task_priv.h"
#include "biz/chat/bf_biz_chat.h"

#include "../../svc/sync/bf_svc_sync.h"

#include <stdio.h>
#include <string.h>

#define BF_TASK__BATCH_EXTEND_MS 600000LL

/* ======================== 批次双阶段栅栏 DB 编排 ======================== */

typedef struct task_rollup_row
{
  int64 i64ID;
  int64 i64BotID;
  char acTitle[256];
  char acStatus[16];
  char *pcNote;
  char *pcMetrics;
  char *pcBlind;
} task_rollup_row_st;

static char *task__batch_dup_str(dm_in const char *pcSrc);

static void task__build_batch_review_summary_db(dm_in dm_db_st *pstDb, dm_in int64 i64BatchID,
                                                dm_in int32 i32ReviewCnt, dm_in int32 i32TotalCnt,
                                                dm_out char *pcOut, dm_in size_t uCap)
{
  dm_stmt_st *pstStmt = NULL;
  task_rollup_row_st *pastRows = NULL;
  uint32 u32Cnt = 0u, u32I = 0u, u32BlindNonEmpty = 0u;
  size_t uPos = 0u, uReserved = 0u, uPerNoteCap = 1400u;
  int iN = 0;

  if ((NULL == pcOut) || (uCap < 64u))
  {
    return;
  }
  pcOut[0] = '\0';
  pastRows = (task_rollup_row_st *)dm_calloc_tag(BF_TASK_BATCH_ITEMS_MAX, sizeof(*pastRows),
                                                 DM_MEM_TAG_SCENARIO);
  if (NULL == pastRows)
  {
    return;
  }
  if (DM_OK ==
      dm_db_prep(pstDb,
                 "SELECT id, title, assignee_bot_id, status, submit_note, raw_metrics_json, "
                 "blindspots_json FROM task_item WHERE batch_id=?1 ORDER BY id ASC;",
                 &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64BatchID);
    while ((u32Cnt < BF_TASK_BATCH_ITEMS_MAX) && (DM_DB_ROW == dm_db_step(pstStmt)))
    {
      task_rollup_row_st *pstR = &pastRows[u32Cnt++];
      const char *pcM = dm_db_col_text(pstStmt, 5);
      const char *pcB = dm_db_col_text(pstStmt, 6);
      pstR->i64ID = dm_db_col_int64(pstStmt, 0);
      task__copy_str(pstR->acTitle, sizeof(pstR->acTitle), dm_db_col_text(pstStmt, 1));
      pstR->i64BotID = dm_db_col_int64(pstStmt, 2);
      task__copy_str(pstR->acStatus, sizeof(pstR->acStatus), dm_db_col_text(pstStmt, 3));
      pstR->pcNote = task__batch_dup_str(dm_db_col_text(pstStmt, 4));
      pstR->pcMetrics = task__batch_dup_str(pcM);
      if ((NULL != pcB) && ('\0' != pcB[0]) && (0 != strcmp(pcB, "[]")))
      {
        pstR->pcBlind = task__batch_dup_str(pcB);
        u32BlindNonEmpty++;
      }
    }
    dm_db_finalize(pstStmt);
  }
  iN = snprintf(pcOut, uCap,
                "[批次提审汇总 #%lld] 进度 %d/%d（已达标，请统一验收或驳回） | "
                "blindspots_nonempty_tasks=%u/%d",
                (long long)i64BatchID, (int)i32ReviewCnt, (int)i32TotalCnt,
                (unsigned)u32BlindNonEmpty, (int)i32TotalCnt);
  uPos = (iN > 0) ? (((size_t)iN < uCap) ? (size_t)iN : (uCap - 1u)) : 0u;
  /* 优先保留每条子任务标题及完整 raw_metrics / blindspots，空间紧张先压缩自由文本 submit_note */
  uReserved = uPos + 32u;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    const task_rollup_row_st *pstR = &pastRows[u32I];
    uReserved += strlen(pstR->acTitle) + 48u;
    if ((NULL != pstR->pcMetrics) || (NULL != pstR->pcBlind))
    {
      uReserved += ((NULL != pstR->pcMetrics) ? strlen(pstR->pcMetrics) : 4u) +
                   ((NULL != pstR->pcBlind) ? strlen(pstR->pcBlind) : 2u) + 28u;
    }
  }
  if (u32Cnt > 0u)
  {
    size_t uNoteBudget = (uCap > uReserved) ? (uCap - uReserved) : 0u;
    uPerNoteCap = uNoteBudget / (size_t)u32Cnt;
    if (uPerNoteCap > 1400u)
    {
      uPerNoteCap = 1400u;
    }
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    const task_rollup_row_st *pstR = &pastRows[u32I];
    const char *pcN = (NULL != pstR->pcNote) ? pstR->pcNote : "";
    size_t uNLen = task__utf8_trunc_len(pcN, uPerNoteCap);
    iN = snprintf(pcOut + uPos, uCap - uPos, "\n- #%lld [bot=%lld] %s (%s): %.*s",
                  (long long)pstR->i64ID, (long long)pstR->i64BotID, pstR->acTitle, pstR->acStatus,
                  (int)uNLen, pcN);
    if (iN > 0)
    {
      uPos += ((size_t)iN < (uCap - uPos)) ? (size_t)iN : (uCap - uPos - 1u);
    }
    if ((NULL != pstR->pcMetrics) || (NULL != pstR->pcBlind))
    {
      iN = snprintf(pcOut + uPos, uCap - uPos, "\n  metrics=%s blindspots=%s",
                    (NULL != pstR->pcMetrics) ? pstR->pcMetrics : "null",
                    (NULL != pstR->pcBlind) ? pstR->pcBlind : "[]");
      if (iN > 0)
      {
        uPos += ((size_t)iN < (uCap - uPos)) ? (size_t)iN : (uCap - uPos - 1u);
      }
    }
  }
  pcOut[uPos] = '\0';
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    dm_free_tag(pastRows[u32I].pcNote);
    dm_free_tag(pastRows[u32I].pcMetrics);
    dm_free_tag(pastRows[u32I].pcBlind);
  }
  dm_free_tag(pastRows);
}

int task__batch_check_review_db(dm_in dm_db_st *pstDb, dm_in int64 i64BatchID, dm_in int64 i64NowMs,
                                dm_out bf__task_batch_review_out_st *pstOut)
{
  dm_stmt_st *pstStmt = NULL;
  char acMode[16];
  char acBSt[16];
  int32 i32Quorum = 0;
  int32 i32Total = 0;
  int32 i32ReviewWoken = 0;
  int32 i32ReviewCnt = 0;
  int64 i64WakeupBotID = 0;
  bool_t bReached = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstOut) || (i64BatchID <= 0))
  {
    return DM_OK;
  }
  memset(acMode, 0, sizeof(acMode));
  memset(acBSt, 0, sizeof(acBSt));
  iRc = dm_db_prep(pstDb,
                   "SELECT mode, quorum_cnt, total_cnt, wakeup_bot_id, status, review_woken "
                   "FROM task_batch WHERE id=?1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64BatchID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    task__copy_str(acMode, sizeof(acMode), dm_db_col_text(pstStmt, 0));
    i32Quorum = dm_db_col_int(pstStmt, 1);
    i32Total = dm_db_col_int(pstStmt, 2);
    i64WakeupBotID = dm_db_col_int64(pstStmt, 3);
    task__copy_str(acBSt, sizeof(acBSt), dm_db_col_text(pstStmt, 4));
    i32ReviewWoken = dm_db_col_int(pstStmt, 5);
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  if ((0 != strcmp(acBSt, "OPEN")) || (0 != i32ReviewWoken))
  {
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT COUNT(*) FROM task_item "
                   "WHERE batch_id=?1 AND status IN ('REVIEW','ACCEPTED');",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64BatchID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    i32ReviewCnt = dm_db_col_int(pstStmt, 0);
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  if ((0 == strcmp(acMode, "QUORUM")) && (i32Quorum > 0))
  {
    bReached = (i32ReviewCnt >= i32Quorum) ? DM_TRUE : DM_FALSE;
  }
  else
  {
    bReached = ((i32Total > 0) && (i32ReviewCnt >= i32Total)) ? DM_TRUE : DM_FALSE;
  }
  if (DM_FALSE == bReached)
  {
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb,
                   "UPDATE task_batch SET review_woken=1, updated_ms=?1 "
                   "WHERE id=?2 AND status='OPEN' AND review_woken=0;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64NowMs);
  (void)dm_db_bind_int64(pstStmt, 2, i64BatchID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if ((DM_OK == iRc) && (1 == dm_db_changes(pstDb)))
  {
    pstOut->bReady = DM_TRUE;
    pstOut->i64WakeupBotID = i64WakeupBotID;
    pstOut->i32ReviewCnt = i32ReviewCnt;
    pstOut->i32TotalCnt = i32Total;
    task__build_batch_review_summary_db(pstDb, i64BatchID, i32ReviewCnt, i32Total,
                                        pstOut->acSummary, sizeof(pstOut->acSummary));
  }
  return iRc;
}

int task__batch_reset_review_woken_db(dm_in dm_db_st *pstDb, dm_in int64 i64BatchID,
                                      dm_in int64 i64NowMs)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (i64BatchID <= 0))
  {
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb,
                   "UPDATE task_batch SET review_woken=0, updated_ms=?1 "
                   "WHERE id=?2 AND status='OPEN';",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64NowMs);
  (void)dm_db_bind_int64(pstStmt, 2, i64BatchID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return iRc;
}

int task__batch_advance_accept_db(dm_in dm_db_st *pstDb, dm_in int64 i64BatchID,
                                  dm_in int64 i64NowMs, dm_out bf__task_batch_accept_out_st *pstOut)
{
  dm_stmt_st *pstStmt = NULL;
  char acMode[16];
  char acBSt[16];
  int32 i32Quorum = 0;
  int32 i32Total = 0;
  int32 i32Done = 0;
  bool_t bReached = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstOut) || (i64BatchID <= 0))
  {
    return DM_OK;
  }
  memset(acMode, 0, sizeof(acMode));
  memset(acBSt, 0, sizeof(acBSt));
  iRc = dm_db_prep(pstDb,
                   "SELECT batch_uid, mode, quorum_cnt, total_cnt, done_cnt, wakeup_bot_id, status "
                   "FROM task_batch WHERE id=?1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64BatchID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    task__copy_str(pstOut->acBatchUID, sizeof(pstOut->acBatchUID), dm_db_col_text(pstStmt, 0));
    task__copy_str(acMode, sizeof(acMode), dm_db_col_text(pstStmt, 1));
    i32Quorum = dm_db_col_int(pstStmt, 2);
    i32Total = dm_db_col_int(pstStmt, 3);
    i32Done = dm_db_col_int(pstStmt, 4);
    pstOut->i64WakeupBotID = dm_db_col_int64(pstStmt, 5);
    task__copy_str(acBSt, sizeof(acBSt), dm_db_col_text(pstStmt, 6));
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  if (0 != strcmp(acBSt, "OPEN"))
  {
    return DM_OK;
  }
  i32Done++;
  bReached = ((0 == strcmp(acMode, "QUORUM")) && (i32Quorum > 0))
                 ? ((i32Done >= i32Quorum) ? DM_TRUE : DM_FALSE)
                 : ((i32Done >= i32Total) ? DM_TRUE : DM_FALSE);
  iRc = dm_db_prep(pstDb,
                   "UPDATE task_batch SET done_cnt=?1, status=?2, updated_ms=?3 "
                   "WHERE id=?4 AND status='OPEN';",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int(pstStmt, 1, i32Done);
  (void)dm_db_bind_text(pstStmt, 2, (DM_TRUE == bReached) ? "DONE" : "OPEN", -1);
  (void)dm_db_bind_int64(pstStmt, 3, i64NowMs);
  (void)dm_db_bind_int64(pstStmt, 4, i64BatchID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  pstOut->i32DoneCnt = i32Done;
  pstOut->i32TotalCnt = i32Total;
  pstOut->bDone = bReached;
  return DM_OK;
}

/* ======================== 并行任务批次创建与查询 ======================== */

typedef struct task_batch_sub_copy
{
  char acTaskUID[BF_TASK_UID_CAP];
  char acTitle[256];
  int64 i64AssigneeBotID;
  char acAssigneeBotUID[BF_TASK_UID_CAP];
  char acStage[128];
  char *pcDesc;
  char *pcCriteria;
} task_batch_sub_copy_st;

typedef struct task_batch_create_job
{
  int64 i64ProjID;
  char acProjUID[BF_TASK_UID_CAP];
  char acBatchUID[BF_TASK_UID_CAP];
  char acTitle[256];
  char acMode[16];
  int32 i32QuorumCnt;
  int64 i64WakeupBotID;
  char acWakeupBotUID[BF_TASK_UID_CAP];
  int64 i64CreatorBotID;
  char acCreatorBotUID[BF_TASK_UID_CAP];
  int64 i64ParentTaskID;
  char acParentTaskUID[BF_TASK_UID_CAP];
  char *pcVerbatimIntent;
  char *pcRefFilesJson;
  int64 i64TimeoutMs;
  int64 i64NowMs;
  uint32 u32TaskCount;
  task_batch_sub_copy_st *pstTasks;
  bf_task_batch_create_res_st stRes;
  bf_task_batch_create_cb pfDone;
  void *pvUser;
} task_batch_create_job_st;

static void task__batch_free_job(dm_io task_batch_create_job_st *pstJ)
{
  uint32 u32I = 0u;
  if (NULL == pstJ)
    return;
  if (NULL != pstJ->pstTasks)
  {
    for (u32I = 0u; u32I < pstJ->u32TaskCount; u32I++)
    {
      dm_free_tag(pstJ->pstTasks[u32I].pcDesc);
      dm_free_tag(pstJ->pstTasks[u32I].pcCriteria);
    }
    dm_free_tag(pstJ->pstTasks);
  }
  dm_free_tag(pstJ->pcVerbatimIntent);
  dm_free_tag(pstJ->pcRefFilesJson);
  dm_free_tag(pstJ);
}

static char *task__batch_dup_str(dm_in const char *pcSrc)
{
  size_t uLen = 0u;
  char *pcOut = NULL;
  if ((NULL == pcSrc) || ('\0' == pcSrc[0]))
    return NULL;
  uLen = strlen(pcSrc);
  pcOut = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL != pcOut)
    memcpy(pcOut, pcSrc, uLen + 1u);
  return pcOut;
}

static int task__batch_resolve_bot_uid_db(dm_in dm_db_st *pstDb, dm_in const char *pcBotUID,
                                          dm_in int64 i64ProjID, dm_io int64 *pi64BotID)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64ID = 0, i64RowProj = 0;
  int iRc = dm_db_prep(pstDb, "SELECT id, proj_id FROM chat_bot WHERE bot_uid=?1;", &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_text(pstStmt, 1, pcBotUID, -1);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    i64ID = dm_db_col_int64(pstStmt, 0);
    i64RowProj = dm_db_col_int64(pstStmt, 1);
  }
  dm_db_finalize(pstStmt);
  if (i64ID <= 0)
    return DM_NOT_FOUND;
  if ((i64RowProj != i64ProjID) || ((*pi64BotID > 0) && (*pi64BotID != i64ID)))
    return DM_PERM;
  *pi64BotID = i64ID;
  return DM_OK;
}

static int task__batch_resolve_uids_db(dm_in dm_db_st *pstDb, dm_io task_batch_create_job_st *pstJ)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64Res = 0;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ('\0' != pstJ->acProjUID[0])
  {
    iRc = dm_db_prep(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;", &pstStmt);
    if (DM_OK != iRc)
      return iRc;
    (void)dm_db_bind_text(pstStmt, 1, pstJ->acProjUID, -1);
    if (DM_DB_ROW == dm_db_step(pstStmt))
      i64Res = dm_db_col_int64(pstStmt, 0);
    dm_db_finalize(pstStmt);
    if (i64Res <= 0)
      return DM_NOT_FOUND;
    if ((pstJ->i64ProjID > 0) && (pstJ->i64ProjID != i64Res))
      return DM_PERM;
    pstJ->i64ProjID = i64Res;
  }
  if (('\0' != pstJ->acWakeupBotUID[0]) &&
      (DM_OK != (iRc = task__batch_resolve_bot_uid_db(pstDb, pstJ->acWakeupBotUID, pstJ->i64ProjID,
                                                      &pstJ->i64WakeupBotID))))
    return iRc;
  if ('\0' != pstJ->acCreatorBotUID[0])
  {
    iRc = task__batch_resolve_bot_uid_db(pstDb, pstJ->acCreatorBotUID, pstJ->i64ProjID,
                                         &pstJ->i64CreatorBotID);
    if (DM_OK != iRc)
      return iRc;
  }
  else if (pstJ->i64CreatorBotID <= 0)
    pstJ->i64CreatorBotID = pstJ->i64WakeupBotID;
  for (u32I = 0u; u32I < pstJ->u32TaskCount; u32I++)
  {
    if (('\0' != pstJ->pstTasks[u32I].acAssigneeBotUID[0]) &&
        (DM_OK != (iRc = task__batch_resolve_bot_uid_db(
                       pstDb, pstJ->pstTasks[u32I].acAssigneeBotUID, pstJ->i64ProjID,
                       &pstJ->pstTasks[u32I].i64AssigneeBotID))))
      return iRc;
    if (pstJ->pstTasks[u32I].i64AssigneeBotID <= 0)
      return DM_INVALID;
  }
  return ((pstJ->i64ProjID > 0) && (pstJ->i64WakeupBotID > 0)) ? DM_OK : DM_INVALID;
}

static int task__batch_create_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_batch_create_job_st *pstJ = (task_batch_create_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32I = 0u;
  int iRc = DM_OK;
  if (DM_OK != (iRc = dm_db_begin(pstDb)))
    return iRc;
  if (DM_OK != (iRc = task__batch_resolve_uids_db(pstDb, pstJ)))
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  {
    int64 i64ResParent = 0;
    char *pcEffIntent = NULL;
    char *pcEffRef = NULL;
    iRc = task__handoff_resolve_parent_db(
        pstDb, 0, pstJ->i64ProjID, pstJ->i64ParentTaskID, pstJ->acParentTaskUID,
        pstJ->pcVerbatimIntent, pstJ->pcRefFilesJson, &i64ResParent, &pcEffIntent, &pcEffRef);
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
    pstJ->i64ParentTaskID = i64ResParent;
    dm_free_tag(pstJ->pcVerbatimIntent);
    dm_free_tag(pstJ->pcRefFilesJson);
    pstJ->pcVerbatimIntent = pcEffIntent;
    pstJ->pcRefFilesJson = pcEffRef;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO task_batch(batch_uid, proj_id, title, mode, quorum_cnt, "
                   "total_cnt, done_cnt, wakeup_bot_id, timeout_ms, status, created_ms, "
                   "updated_ms, parent_task_id, verbatim_intent, ref_files_json) "
                   "VALUES(?1, ?2, ?3, ?4, ?5, ?6, 0, ?7, ?8, 'OPEN', ?9, ?9, ?10, ?11, ?12);",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pstJ->acBatchUID, -1);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ProjID);
  (void)dm_db_bind_text(pstStmt, 3, pstJ->acTitle, -1);
  (void)dm_db_bind_text(pstStmt, 4, pstJ->acMode, -1);
  (void)dm_db_bind_int(pstStmt, 5, pstJ->i32QuorumCnt);
  (void)dm_db_bind_int(pstStmt, 6, (int)pstJ->u32TaskCount);
  (void)dm_db_bind_int64(pstStmt, 7, pstJ->i64WakeupBotID);
  (void)dm_db_bind_int64(pstStmt, 8, pstJ->i64TimeoutMs);
  (void)dm_db_bind_int64(pstStmt, 9, pstJ->i64NowMs);
  (void)dm_db_bind_int64(pstStmt, 10, pstJ->i64ParentTaskID);
  (void)dm_db_bind_text(pstStmt, 11, (NULL != pstJ->pcVerbatimIntent) ? pstJ->pcVerbatimIntent : "",
                        -1);
  (void)dm_db_bind_text(pstStmt, 12, (NULL != pstJ->pcRefFilesJson) ? pstJ->pcRefFilesJson : "[]",
                        -1);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }

  pstJ->stRes.i64BatchID = dm_db_last_rowid(pstDb);
  task__copy_str(pstJ->stRes.acBatchUID, sizeof(pstJ->stRes.acBatchUID), pstJ->acBatchUID);
  pstJ->stRes.u32TaskCount = pstJ->u32TaskCount;

  for (u32I = 0u; (DM_OK == iRc) && (u32I < pstJ->u32TaskCount); u32I++)
  {
    const task_batch_sub_copy_st *pstSub = &pstJ->pstTasks[u32I];
    iRc = dm_db_prep(
        pstDb,
        "INSERT INTO task_item("
        "task_uid, proj_id, batch_id, upstream_id, assignee_bot_id, stage, title, description, "
        "accept_criteria, status, progress_pct, created_ms, updated_ms, creator_bot_id, "
        "parent_task_id, verbatim_intent, ref_files_json) "
        "VALUES(?1, ?2, ?3, 0, ?4, ?5, ?6, ?7, ?8, 'TODO', 0, ?9, ?9, ?10, ?11, ?12, ?13);",
        &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstSub->acTaskUID, -1);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ProjID);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->stRes.i64BatchID);
      (void)dm_db_bind_int64(pstStmt, 4, pstSub->i64AssigneeBotID);
      (void)dm_db_bind_text(pstStmt, 5, pstSub->acStage, -1);
      (void)dm_db_bind_text(pstStmt, 6, pstSub->acTitle, -1);
      (void)dm_db_bind_text(pstStmt, 7, (NULL != pstSub->pcDesc) ? pstSub->pcDesc : "", -1);
      (void)dm_db_bind_text(pstStmt, 8, (NULL != pstSub->pcCriteria) ? pstSub->pcCriteria : "", -1);
      (void)dm_db_bind_int64(pstStmt, 9, pstJ->i64NowMs);
      (void)dm_db_bind_int64(pstStmt, 10, pstJ->i64CreatorBotID);
      (void)dm_db_bind_int64(pstStmt, 11, pstJ->i64ParentTaskID);
      (void)dm_db_bind_text(pstStmt, 12,
                            (NULL != pstJ->pcVerbatimIntent) ? pstJ->pcVerbatimIntent : "", -1);
      (void)dm_db_bind_text(pstStmt, 13,
                            (NULL != pstJ->pcRefFilesJson) ? pstJ->pcRefFilesJson : "[]", -1);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
      if (DM_OK == iRc)
      {
        pstJ->stRes.ai64TaskIDs[u32I] = dm_db_last_rowid(pstDb);
        task__copy_str(pstJ->stRes.aacTaskUIDs[u32I], sizeof(pstJ->stRes.aacTaskUIDs[u32I]),
                       pstSub->acTaskUID);
      }
    }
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

static void task__batch_create_done(dm_in int iRc, dm_io void *pvUser)
{
  task_batch_create_job_st *pstJ = (task_batch_create_job_st *)pvUser;
  uint32 u32I = 0u;

  if (DM_OK == iRc)
  {
    if (pstJ->i64TimeoutMs > 0)
    {
      task__batch_timeout_arm(pstJ->stRes.i64BatchID, pstJ->i64TimeoutMs);
    }
    for (u32I = 0u; u32I < pstJ->u32TaskCount; u32I++)
    {
      const task_batch_sub_copy_st *pstSub = &pstJ->pstTasks[u32I];
      task__uid_cache_put(pstJ->stRes.ai64TaskIDs[u32I], pstSub->acTaskUID);
      /* P2-W9-03: 每张批次子任务派发前单独清零单链深度，防 >12 张并行派发误触深度 12 */
      bf_chat_reset_proj_pingpong(pstJ->i64ProjID, DM_TRUE);
      task__dispatch_notify_handoff(pstJ->stRes.ai64TaskIDs[u32I], pstJ->i64ProjID,
                                    pstSub->i64AssigneeBotID, pstJ->i64CreatorBotID,
                                    pstSub->acStage, pstSub->acTitle,
                                    (NULL != pstSub->pcDesc) ? pstSub->pcDesc : "",
                                    (NULL != pstSub->pcCriteria) ? pstSub->pcCriteria : "",
                                    pstJ->pcVerbatimIntent, pstJ->pcRefFilesJson);
    }
    (void)sync_notify_change("task_batch", pstJ->stRes.acBatchUID, NULL);
    for (u32I = 0u; u32I < pstJ->u32TaskCount; u32I++)
      (void)sync_notify_change("task", pstJ->pstTasks[u32I].acTaskUID, NULL);
    task__emit_event(BF_TASK__TOPIC_TASK, "task_batch_created", pstJ->stRes.i64BatchID,
                     pstJ->i64ProjID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  task__batch_free_job(pstJ);
}

int bf_task_batch_create(dm_in const bf_task_batch_create_req_st *pstReq,
                         dm_in bf_task_batch_create_cb pfDone, dm_io void *pvUser)
{
  task_batch_create_job_st *pstJ = NULL;
  const char *pcMode = "ALL";
  char acTitle[256];
  size_t uLen = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((NULL == pstReq) ||
      ((pstReq->i64ProjID <= 0) &&
       ((NULL == pstReq->pcProjUIDOpt) || ('\0' == pstReq->pcProjUIDOpt[0]))) ||
      ((pstReq->i64WakeupBotID <= 0) &&
       ((NULL == pstReq->pcWakeupBotUIDOpt) || ('\0' == pstReq->pcWakeupBotUIDOpt[0]))) ||
      (NULL == pstReq->pcTitle) || (NULL == pstReq->pstTasks) || (0u == pstReq->u32TaskCount) ||
      (pstReq->u32TaskCount > BF_TASK_BATCH_ITEMS_MAX))
    return DM_INVALID;
  uLen = task__trim_copy(acTitle, sizeof(acTitle), pstReq->pcTitle);
  if ((0u == uLen) || (uLen > BF_TASK_TITLE_MAX))
    return DM_INVALID;
  if ((NULL != pstReq->pcMode) && ('\0' != pstReq->pcMode[0]))
  {
    if ((0 != strcmp(pstReq->pcMode, "ALL")) && (0 != strcmp(pstReq->pcMode, "QUORUM")))
      return DM_INVALID;
    pcMode = pstReq->pcMode;
  }
  if ((0 == strcmp(pcMode, "QUORUM")) &&
      ((pstReq->i32QuorumCnt < 1) || (pstReq->i32QuorumCnt > (int32)pstReq->u32TaskCount)))
    return DM_INVALID;
  iRc = task__handoff_validate_intent(pstReq->pcVerbatimIntent);
  if (DM_OK != iRc)
    return iRc;

  pstJ = (task_batch_create_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  iRc = task__handoff_validate_ref_files(pstReq->pcRefFilesJson, &pstJ->pcRefFilesJson);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    return iRc;
  }
  pstJ->i64ParentTaskID = pstReq->i64ParentTaskID;
  task__copy_str(pstJ->acParentTaskUID, sizeof(pstJ->acParentTaskUID), pstReq->pcParentTaskUIDOpt);
  if ((NULL != pstReq->pcVerbatimIntent) && ('\0' != pstReq->pcVerbatimIntent[0]))
  {
    pstJ->pcVerbatimIntent = task__batch_dup_str(pstReq->pcVerbatimIntent);
    if (NULL == pstJ->pcVerbatimIntent)
    {
      task__batch_free_job(pstJ);
      return DM_ALLOC;
    }
  }
  pstJ->pstTasks = (task_batch_sub_copy_st *)dm_calloc_tag(
      pstReq->u32TaskCount, sizeof(*pstJ->pstTasks), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->pstTasks)
  {
    task__batch_free_job(pstJ);
    return DM_ALLOC;
  }
  pstJ->i64ProjID = pstReq->i64ProjID;
  task__copy_str(pstJ->acProjUID, sizeof(pstJ->acProjUID),
                 (NULL != pstReq->pcProjUIDOpt) ? pstReq->pcProjUIDOpt : "");
  task__gen_uid("bat", pstJ->acBatchUID, sizeof(pstJ->acBatchUID));
  task__copy_str(pstJ->acTitle, sizeof(pstJ->acTitle), acTitle);
  task__copy_str(pstJ->acMode, sizeof(pstJ->acMode), pcMode);
  pstJ->i32QuorumCnt =
      (0 == strcmp(pcMode, "QUORUM")) ? pstReq->i32QuorumCnt : (int32)pstReq->u32TaskCount;
  pstJ->i64WakeupBotID = pstReq->i64WakeupBotID;
  task__copy_str(pstJ->acWakeupBotUID, sizeof(pstJ->acWakeupBotUID),
                 (NULL != pstReq->pcWakeupBotUIDOpt) ? pstReq->pcWakeupBotUIDOpt : "");
  pstJ->i64CreatorBotID =
      (pstReq->i64CreatorBotID > 0) ? pstReq->i64CreatorBotID : pstReq->i64WakeupBotID;
  task__copy_str(pstJ->acCreatorBotUID, sizeof(pstJ->acCreatorBotUID),
                 (NULL != pstReq->pcCreatorBotUIDOpt) ? pstReq->pcCreatorBotUIDOpt : "");
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->i64TimeoutMs =
      (pstReq->u32TimeoutSec > 0u) ? (pstJ->i64NowMs + ((int64)pstReq->u32TimeoutSec * 1000LL)) : 0;
  pstJ->u32TaskCount = pstReq->u32TaskCount;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  for (u32I = 0u; u32I < pstReq->u32TaskCount; u32I++)
  {
    const bf_task_batch_sub_req_st *pstIn = &pstReq->pstTasks[u32I];
    task_batch_sub_copy_st *pstOut = &pstJ->pstTasks[u32I];
    size_t uSubLen = task__trim_copy(pstOut->acTitle, sizeof(pstOut->acTitle), pstIn->pcTitle);
    if ((0u == uSubLen) || (uSubLen > BF_TASK_TITLE_MAX) ||
        ((pstIn->i64AssigneeBotID <= 0) &&
         ((NULL == pstIn->pcAssigneeBotUIDOpt) || ('\0' == pstIn->pcAssigneeBotUIDOpt[0]))))
    {
      task__batch_free_job(pstJ);
      return DM_INVALID;
    }
    if (((NULL != pstIn->pcDesc) && (strlen(pstIn->pcDesc) > BF_TASK_DESC_MAX)) ||
        ((NULL != pstIn->pcAcceptCriteria) &&
         (strlen(pstIn->pcAcceptCriteria) > BF_TASK_CRITERIA_MAX)))
    {
      task__batch_free_job(pstJ);
      return DM_OVERFLOW;
    }
    task__gen_uid("tsk", pstOut->acTaskUID, sizeof(pstOut->acTaskUID));
    pstOut->i64AssigneeBotID = pstIn->i64AssigneeBotID;
    task__copy_str(pstOut->acAssigneeBotUID, sizeof(pstOut->acAssigneeBotUID),
                   (NULL != pstIn->pcAssigneeBotUIDOpt) ? pstIn->pcAssigneeBotUIDOpt : "");
    task__copy_str(pstOut->acStage, sizeof(pstOut->acStage),
                   ((NULL != pstIn->pcStage) && ('\0' != pstIn->pcStage[0])) ? pstIn->pcStage
                                                                             : "制作");
    if ((NULL != pstIn->pcDesc) && ('\0' != pstIn->pcDesc[0]) &&
        (NULL == (pstOut->pcDesc = task__batch_dup_str(pstIn->pcDesc))))
    {
      task__batch_free_job(pstJ);
      return DM_ALLOC;
    }
    if ((NULL != pstIn->pcAcceptCriteria) && ('\0' != pstIn->pcAcceptCriteria[0]) &&
        (NULL == (pstOut->pcCriteria = task__batch_dup_str(pstIn->pcAcceptCriteria))))
    {
      task__batch_free_job(pstJ);
      return DM_ALLOC;
    }
  }

  iRc = dm_db_submit(task__batch_create_db_job, task__batch_create_done, pstJ);
  if (DM_OK != iRc)
  {
    task__batch_free_job(pstJ);
  }
  return iRc;
}

typedef struct task_batch_get_job
{
  int64 i64BatchID;
  bf_task_batch_st stBatch;
  bf_task_batch_get_cb pfDone;
  void *pvUser;
} task_batch_get_job_st;

static int task__batch_get_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_batch_get_job_st *pstJ = (task_batch_get_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(
      pstDb,
      "SELECT id, batch_uid, proj_id, title, mode, quorum_cnt, total_cnt, done_cnt, "
      "wakeup_bot_id, timeout_ms, status, created_ms, updated_ms FROM task_batch WHERE id=?1;",
      &pstStmt);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BatchID);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    pstJ->stBatch.i64ID = dm_db_col_int64(pstStmt, 0);
    task__copy_str(pstJ->stBatch.acBatchUID, sizeof(pstJ->stBatch.acBatchUID),
                   dm_db_col_text(pstStmt, 1));
    pstJ->stBatch.i64ProjID = dm_db_col_int64(pstStmt, 2);
    task__copy_str(pstJ->stBatch.acTitle, sizeof(pstJ->stBatch.acTitle),
                   dm_db_col_text(pstStmt, 3));
    task__copy_str(pstJ->stBatch.acMode, sizeof(pstJ->stBatch.acMode), dm_db_col_text(pstStmt, 4));
    pstJ->stBatch.i32QuorumCnt = dm_db_col_int(pstStmt, 5);
    pstJ->stBatch.i32TotalCnt = dm_db_col_int(pstStmt, 6);
    pstJ->stBatch.i32DoneCnt = dm_db_col_int(pstStmt, 7);
    pstJ->stBatch.i64WakeupBotID = dm_db_col_int64(pstStmt, 8);
    pstJ->stBatch.i64TimeoutMs = dm_db_col_int64(pstStmt, 9);
    task__copy_str(pstJ->stBatch.acStatus, sizeof(pstJ->stBatch.acStatus),
                   dm_db_col_text(pstStmt, 10));
    pstJ->stBatch.i64CreatedMs = dm_db_col_int64(pstStmt, 11);
    pstJ->stBatch.i64UpdatedMs = dm_db_col_int64(pstStmt, 12);
    dm_db_finalize(pstStmt);
    return DM_OK;
  }
  dm_db_finalize(pstStmt);
  return (DM_OK == iRc) ? BF_TASK_E_NOT_FOUND : iRc;
}

static void task__batch_get_done(dm_in int iRc, dm_io void *pvUser)
{
  task_batch_get_job_st *pstJ = (task_batch_get_job_st *)pvUser;

  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stBatch, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_task_batch_get(dm_in int64 i64BatchID, dm_in bf_task_batch_get_cb pfDone, dm_io void *pvUser)
{
  task_batch_get_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64BatchID <= 0)
  {
    return DM_INVALID;
  }
  pstJ = (task_batch_get_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64BatchID = i64BatchID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(task__batch_get_db_job, task__batch_get_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== 批次超时扫描与自动顺延 ======================== */

typedef struct task_batch_tmo_item
{
  int64 i64BatchID;
  int64 i64ProjID;
  int64 i64WakeupBotID;
  int32 i32DoneCnt;
  int32 i32TotalCnt;
  char acBatchUID[BF_TASK_UID_CAP];
  int64 ai64PendingBots[BF_TASK_BATCH_ITEMS_MAX];
  uint32 u32PendingBotCnt;
  uint8 u8Action; /* 0=none, 1=extend, 2=timeout */
  int64 i64NewTimeoutMs;
  bool_t bCasWon;
} task_batch_tmo_item_st;

typedef struct task_batch_sweep_job
{
  int64 i64NowMs;
  uint32 u32Count;
  task_batch_tmo_item_st astItems[32];
  bf_task_op_cb pfDone;
  void *pvUser;
} task_batch_sweep_job_st;

static void task__batch_load_pending_bots_db(dm_in dm_db_st *pstDb,
                                             dm_io task_batch_tmo_item_st *pstIt)
{
  dm_stmt_st *pstStmt = NULL;
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT DISTINCT assignee_bot_id FROM task_item "
                          "WHERE batch_id=?1 AND status != 'ACCEPTED' AND assignee_bot_id > 0;",
                          &pstStmt))
  {
    return;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstIt->i64BatchID);
  while ((pstIt->u32PendingBotCnt < BF_TASK_BATCH_ITEMS_MAX) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    pstIt->ai64PendingBots[pstIt->u32PendingBotCnt++] = dm_db_col_int64(pstStmt, 0);
  }
  dm_db_finalize(pstStmt);
}

static int task__batch_sweep_scan_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_batch_sweep_job_st *pstJ = (task_batch_sweep_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32I = 0u;
  int iRc =
      dm_db_prep(pstDb,
                 "SELECT id, batch_uid, proj_id, wakeup_bot_id, done_cnt, total_cnt "
                 "FROM task_batch WHERE status='OPEN' AND timeout_ms > 0 AND timeout_ms <= ?1 "
                 "ORDER BY id ASC LIMIT 32;",
                 &pstStmt);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64NowMs);
  while ((pstJ->u32Count < 32u) && (DM_DB_ROW == (iRc = dm_db_step(pstStmt))))
  {
    task_batch_tmo_item_st *pstIt = &pstJ->astItems[pstJ->u32Count++];
    pstIt->i64BatchID = dm_db_col_int64(pstStmt, 0);
    task__copy_str(pstIt->acBatchUID, sizeof(pstIt->acBatchUID), dm_db_col_text(pstStmt, 1));
    pstIt->i64ProjID = dm_db_col_int64(pstStmt, 2);
    pstIt->i64WakeupBotID = dm_db_col_int64(pstStmt, 3);
    pstIt->i32DoneCnt = dm_db_col_int(pstStmt, 4);
    pstIt->i32TotalCnt = dm_db_col_int(pstStmt, 5);
  }
  dm_db_finalize(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    iRc = DM_OK;
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }
  for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
  {
    task__batch_load_pending_bots_db(pstDb, &pstJ->astItems[u32I]);
  }
  return DM_OK;
}

static int task__batch_sweep_apply_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_batch_sweep_job_st *pstJ = (task_batch_sweep_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32I = 0u;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < pstJ->u32Count); u32I++)
  {
    task_batch_tmo_item_st *pstIt = &pstJ->astItems[u32I];
    if (1u == pstIt->u8Action)
    {
      iRc = dm_db_prep(pstDb,
                       "UPDATE task_batch SET timeout_ms=?1, updated_ms=?2 "
                       "WHERE id=?3 AND status='OPEN';",
                       &pstStmt);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_int64(pstStmt, 1, pstIt->i64NewTimeoutMs);
        (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64NowMs);
        (void)dm_db_bind_int64(pstStmt, 3, pstIt->i64BatchID);
        iRc = dm_db_step(pstStmt);
        dm_db_finalize(pstStmt);
        pstStmt = NULL;
        if ((DM_OK == iRc) && (1 == dm_db_changes(pstDb)))
        {
          pstIt->bCasWon = DM_TRUE;
        }
      }
    }
    else if (2u == pstIt->u8Action)
    {
      iRc = dm_db_prep(pstDb,
                       "UPDATE task_batch SET status='TIMED_OUT', updated_ms=?1 "
                       "WHERE id=?2 AND status='OPEN';",
                       &pstStmt);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64NowMs);
        (void)dm_db_bind_int64(pstStmt, 2, pstIt->i64BatchID);
        iRc = dm_db_step(pstStmt);
        dm_db_finalize(pstStmt);
        pstStmt = NULL;
        if ((DM_OK == iRc) && (1 == dm_db_changes(pstDb)))
        {
          pstIt->bCasWon = DM_TRUE;
        }
      }
    }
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

static void task__batch_sweep_apply_done(dm_in int iRc, dm_io void *pvUser)
{
  task_batch_sweep_job_st *pstJ = (task_batch_sweep_job_st *)pvUser;
  uint32 u32I = 0u;

  if (DM_OK == iRc)
  {
    for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
    {
      const task_batch_tmo_item_st *pstIt = &pstJ->astItems[u32I];
      if (DM_TRUE != pstIt->bCasWon)
      {
        continue;
      }
      if (1u == pstIt->u8Action)
      {
        (void)sync_notify_change("task_batch", pstIt->acBatchUID, NULL);
        task__emit_event(BF_TASK__TOPIC_TASK, "task_batch_timeout_extended", pstIt->i64BatchID,
                         pstIt->i64ProjID);
      }
      else if (2u == pstIt->u8Action)
      {
        task__batch_timeout_disarm(pstIt->i64BatchID);
        if (NULL != g_stTaskMgr.stHooks.pfOnBatchDone)
        {
          g_stTaskMgr.stHooks.pfOnBatchDone(pstIt->i64BatchID, pstIt->i64ProjID,
                                            pstIt->i64WakeupBotID, DM_TRUE, pstIt->i32DoneCnt,
                                            pstIt->i32TotalCnt, g_stTaskMgr.stHooks.pvUser);
        }
        (void)sync_notify_change("task_batch", pstIt->acBatchUID, NULL);
        task__emit_event(BF_TASK__TOPIC_TASK, "task_batch_timed_out", pstIt->i64BatchID,
                         pstIt->i64ProjID);
      }
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

static void task__batch_sweep_scan_done(dm_in int iRc, dm_io void *pvUser)
{
  task_batch_sweep_job_st *pstJ = (task_batch_sweep_job_st *)pvUser;
  uint32 u32I = 0u;

  if ((DM_OK != iRc) || (0u == pstJ->u32Count))
  {
    if (NULL != pstJ->pfDone)
    {
      pstJ->pfDone(iRc, pstJ->pvUser);
    }
    dm_free_tag(pstJ);
    return;
  }
  for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
  {
    task_batch_tmo_item_st *pstIt = &pstJ->astItems[u32I];
    bool_t bAnyProgress = DM_FALSE;
    if (NULL != g_stTaskMgr.stHooks.pfIsBotMakingProgress)
    {
      uint32 u32B = 0u;
      for (u32B = 0u; u32B < pstIt->u32PendingBotCnt; u32B++)
      {
        if (DM_TRUE == g_stTaskMgr.stHooks.pfIsBotMakingProgress(pstIt->ai64PendingBots[u32B],
                                                                 g_stTaskMgr.pvProgressUser))
        {
          bAnyProgress = DM_TRUE;
          break;
        }
      }
    }
    if (DM_TRUE == bAnyProgress)
    {
      int64 i64NewExpire = pstJ->i64NowMs + BF_TASK__BATCH_EXTEND_MS;
      if (DM_TRUE == task__batch_timeout_mark_extended(pstIt->i64BatchID, i64NewExpire))
      {
        pstIt->u8Action = 1u;
        pstIt->i64NewTimeoutMs = i64NewExpire;
        continue;
      }
    }
    pstIt->u8Action = 2u;
  }
  iRc = dm_db_submit(task__batch_sweep_apply_db_job, task__batch_sweep_apply_done, pstJ);
  if (DM_OK != iRc)
  {
    if (NULL != pstJ->pfDone)
    {
      pstJ->pfDone(iRc, pstJ->pvUser);
    }
    dm_free_tag(pstJ);
  }
}

int bf_task_batch_sweep_timeouts(dm_in int64 i64NowMs, dm_in bf_task_op_cb pfDone,
                                 dm_io void *pvUser)
{
  task_batch_sweep_job_st *pstJ = NULL;
  int iRc = DM_OK;

  pstJ = (task_batch_sweep_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64NowMs = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(task__batch_sweep_scan_db_job, task__batch_sweep_scan_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}
