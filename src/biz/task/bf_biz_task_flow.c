/**
 ******************************************************************************
 * @file    bf_biz_task_flow.c
 * @brief   B3 任务提交/驳回/验收（原子解锁下游 + 触发并行批次栅栏联动）实现。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.task"

#include "bf_biz_task_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/workspace/bf_biz_workspace.h"

#include "../../svc/sync/bf_svc_sync.h"

#include <string.h>

/* ======================== task.submit / task.reject / task.accept ======================== */

static bool_t task__ref_valid(dm_in const bf_task_ref_st *pstRef)
{
  return ((NULL != pstRef) && ((pstRef->i64TaskID > 0) ||
                               ((NULL != pstRef->pcTaskUID) && ('\0' != pstRef->pcTaskUID[0]))))
             ? DM_TRUE
             : DM_FALSE;
}

static char *task__flow_dup_str(dm_in const char *pcSrc)
{
  size_t uLen = 0u;
  char *pcOut = NULL;

  if ((NULL == pcSrc) || ('\0' == pcSrc[0]))
  {
    return NULL;
  }
  uLen = strlen(pcSrc);
  pcOut = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL != pcOut)
  {
    memcpy(pcOut, pcSrc, uLen + 1u);
  }
  return pcOut;
}

typedef struct task_submit_job
{
  int64 i64ID;
  int64 i64ProjID;
  int64 i64BatchID;
  int64 i64AssigneeBotID;
  int64 i64CreatorBotID;
  int32 i32RejectCount;
  char acLookupTaskUID[BF_TASK_UID_CAP];
  char acExpectedProjUID[64];
  int64 i64ExpectedProjID;
  int64 i64AcceptorBotID;
  char acTaskUID[BF_TASK_UID_CAP];
  char *pcSubmitNote;
  int64 i64NowMs;
  bf__task_batch_review_out_st stBatchRev;
  bf_task_op_cb pfDone;
  void *pvUser;
} task_submit_job_st;

static int task__submit_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_submit_job_st *pstJ = (task_submit_job_st *)pvUser;
  bf_task_item_st stCur = {0};
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = task__resolve_ref_db(pstDb, pstJ->i64ID, pstJ->acLookupTaskUID, pstJ->acExpectedProjUID,
                             pstJ->i64ExpectedProjID, &pstJ->i64ID);
  if (DM_OK == iRc)
  {
    iRc = task__read_one_db(pstDb, pstJ->i64ID, &stCur);
  }
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  pstJ->i64ProjID = stCur.i64ProjID;
  pstJ->i64BatchID = stCur.i64BatchID;
  pstJ->i64AssigneeBotID = stCur.i64AssigneeBotID;
  pstJ->i64CreatorBotID = stCur.i64CreatorBotID;
  pstJ->i32RejectCount = stCur.i32RejectCount;
  task__copy_str(pstJ->acTaskUID, sizeof(pstJ->acTaskUID), stCur.acTaskUID);

  if ((0 != strcmp(stCur.acStatus, "TODO")) && (0 != strcmp(stCur.acStatus, "DOING")))
  {
    dm_db_rollback(pstDb);
    return BF_TASK_E_BAD_STATE;
  }
  iRc = task__check_upstream_accepted_db(pstDb, stCur.i64UpstreamID);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }

  iRc = dm_db_prep(
      pstDb,
      "UPDATE task_item SET status='REVIEW', submit_note=?1, progress_pct=100, updated_ms=?2 "
      "WHERE id=?3 AND status IN ('TODO','DOING');",
      &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, (NULL != pstJ->pcSubmitNote) ? pstJ->pcSubmitNote : "", -1);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64NowMs);
  (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64ID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if ((DM_OK != iRc) || (1 != dm_db_changes(pstDb)))
  {
    dm_db_rollback(pstDb);
    return (DM_OK != iRc) ? iRc : BF_TASK_E_BAD_STATE;
  }
  if (stCur.i64BatchID > 0)
  {
    iRc = task__batch_check_review_db(pstDb, stCur.i64BatchID, pstJ->i64NowMs, &pstJ->stBatchRev);
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
  }
  return dm_db_commit(pstDb);
}

static void task__submit_done(dm_in int iRc, dm_io void *pvUser)
{
  task_submit_job_st *pstJ = (task_submit_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    task__uid_cache_put(pstJ->i64ID, pstJ->acTaskUID);
    bf_chat_mark_bot_task_submitted(pstJ->i64AssigneeBotID);
    /* BF-592: 首次无驳回提审重置单链深度；处于驳回返工环中保留单链累计以触发 12 跳熔断 */
    bf_chat_reset_proj_pingpong(pstJ->i64ProjID, (0 == pstJ->i32RejectCount) ? DM_TRUE : DM_FALSE);
    if (pstJ->i64BatchID > 0)
    {
      if (DM_TRUE == pstJ->stBatchRev.bReady)
      {
        if (NULL != g_stTaskMgr.stHooks.pfOnBatchReviewReady)
        {
          g_stTaskMgr.stHooks.pfOnBatchReviewReady(
              pstJ->i64BatchID, pstJ->i64ProjID, pstJ->stBatchRev.i64WakeupBotID,
              pstJ->stBatchRev.i32ReviewCnt, pstJ->stBatchRev.i32TotalCnt,
              pstJ->stBatchRev.acSummary, g_stTaskMgr.stHooks.pvUser);
        }
        task__emit_event(BF_TASK__TOPIC_TASK, "task_batch_review_ready", pstJ->i64BatchID,
                         pstJ->i64ProjID);
      }
    }
    else if (NULL != g_stTaskMgr.stHooks.pfOnTaskSubmitted)
    {
      g_stTaskMgr.i64CurTaskCreatorBotID = pstJ->i64CreatorBotID;
      g_stTaskMgr.stHooks.pfOnTaskSubmitted(pstJ->i64ID, pstJ->i64ProjID, pstJ->i64AssigneeBotID,
                                            (NULL != pstJ->pcSubmitNote) ? pstJ->pcSubmitNote : "",
                                            g_stTaskMgr.stHooks.pvUser);
      g_stTaskMgr.i64CurTaskCreatorBotID = 0;
    }
    (void)sync_notify_change("task", pstJ->acTaskUID, NULL);
    task__emit_event(BF_TASK__TOPIC_TASK, "task_submitted", pstJ->i64ID, pstJ->i64ProjID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  if (NULL != pstJ->pcSubmitNote)
  {
    dm_free_tag(pstJ->pcSubmitNote);
  }
  dm_free_tag(pstJ);
}

int bf_task_submit_ex(dm_in const bf_task_ref_st *pstRef, dm_in const char *pcSubmitNote,
                      dm_in bf_task_op_cb pfDone, dm_io void *pvUser)
{
  task_submit_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (DM_FALSE == task__ref_valid(pstRef))
  {
    return DM_INVALID;
  }
  if ((NULL != pcSubmitNote) && (strlen(pcSubmitNote) > BF_TASK_NOTE_MAX_BYTES))
  {
    return DM_OVERFLOW;
  }
  pstJ = (task_submit_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ID = pstRef->i64TaskID;
  pstJ->i64ExpectedProjID = pstRef->i64ProjIDOpt;
  task__copy_str(pstJ->acLookupTaskUID, sizeof(pstJ->acLookupTaskUID), pstRef->pcTaskUID);
  task__copy_str(pstJ->acExpectedProjUID, sizeof(pstJ->acExpectedProjUID), pstRef->pcProjUIDOpt);
  if ((NULL != pcSubmitNote) && ('\0' != pcSubmitNote[0]))
  {
    pstJ->pcSubmitNote = task__flow_dup_str(pcSubmitNote);
    if (NULL == pstJ->pcSubmitNote)
    {
      dm_free_tag(pstJ);
      return DM_ALLOC;
    }
  }
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(task__submit_db_job, task__submit_done, pstJ);
  if (DM_OK != iRc)
  {
    if (NULL != pstJ->pcSubmitNote)
    {
      dm_free_tag(pstJ->pcSubmitNote);
    }
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_task_submit(dm_in int64 i64TaskID, dm_in const char *pcSubmitNote,
                   dm_in bf_task_op_cb pfDone, dm_io void *pvUser)
{
  bf_task_ref_st stRef = {i64TaskID, NULL, NULL, 0};
  return bf_task_submit_ex(&stRef, pcSubmitNote, pfDone, pvUser);
}

typedef struct task_reject_job
{
  int64 i64ID;
  int64 i64ProjID;
  int64 i64AssigneeBotID;
  int64 i64CreatorBotID;
  char acLookupTaskUID[BF_TASK_UID_CAP];
  char acExpectedProjUID[64];
  int64 i64ExpectedProjID;
  int64 i64AcceptorBotID;
  char acTaskUID[BF_TASK_UID_CAP];
  char *pcReason;
  int64 i64NowMs;
  bf_task_reject_res_st stRes;
  bf_task_reject_cb pfDone;
  void *pvUser;
} task_reject_job_st;

static int task__reject_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_reject_job_st *pstJ = (task_reject_job_st *)pvUser;
  bf_task_item_st stCur = {0};
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = task__resolve_ref_db(pstDb, pstJ->i64ID, pstJ->acLookupTaskUID, pstJ->acExpectedProjUID,
                             pstJ->i64ExpectedProjID, &pstJ->i64ID);
  if (DM_OK == iRc)
  {
    iRc = task__read_one_db(pstDb, pstJ->i64ID, &stCur);
  }
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  pstJ->i64ProjID = stCur.i64ProjID;
  pstJ->i64AssigneeBotID = stCur.i64AssigneeBotID;
  pstJ->i64CreatorBotID = stCur.i64CreatorBotID;
  task__copy_str(pstJ->acTaskUID, sizeof(pstJ->acTaskUID), stCur.acTaskUID);

  iRc = dm_db_prep(
      pstDb,
      "UPDATE task_item SET status='DOING', reject_reason=?1, reject_count=reject_count+1, "
      "updated_ms=?2 WHERE id=?3 AND status='REVIEW';",
      &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, (NULL != pstJ->pcReason) ? pstJ->pcReason : "", -1);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64NowMs);
  (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64ID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if ((DM_OK != iRc) || (1 != dm_db_changes(pstDb)))
  {
    dm_db_rollback(pstDb);
    return (DM_OK != iRc) ? iRc : BF_TASK_E_BAD_STATE;
  }
  if (stCur.i64BatchID > 0)
  {
    iRc = task__batch_reset_review_woken_db(pstDb, stCur.i64BatchID, pstJ->i64NowMs);
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
  }

  pstJ->stRes.i64ID = pstJ->i64ID;
  pstJ->stRes.i32RejectCount = stCur.i32RejectCount + 1;
  task__copy_str(pstJ->stRes.acStatus, sizeof(pstJ->stRes.acStatus), "DOING");
  return dm_db_commit(pstDb);
}

static void task__reject_done(dm_in int iRc, dm_io void *pvUser)
{
  task_reject_job_st *pstJ = (task_reject_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    task__uid_cache_put(pstJ->i64ID, pstJ->acTaskUID);
    /* BF-592: 驳回严禁重置单链深度，保留同任务反复 submit<->reject 12 跳防死循环熔断 */
    bf_chat_reset_proj_pingpong(pstJ->i64ProjID, DM_FALSE);
    if (NULL != g_stTaskMgr.stHooks.pfOnTaskRejected)
    {
      g_stTaskMgr.i64CurTaskCreatorBotID = pstJ->i64CreatorBotID;
      g_stTaskMgr.stHooks.pfOnTaskRejected(pstJ->i64ID, pstJ->i64ProjID, pstJ->i64AssigneeBotID,
                                           (NULL != pstJ->pcReason) ? pstJ->pcReason : "",
                                           pstJ->stRes.i32RejectCount, g_stTaskMgr.stHooks.pvUser);
      g_stTaskMgr.i64CurTaskCreatorBotID = 0;
    }
    (void)sync_notify_change("task", pstJ->acTaskUID, NULL);
    task__emit_event(BF_TASK__TOPIC_TASK, "task_rejected", pstJ->i64ID, pstJ->i64ProjID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  if (NULL != pstJ->pcReason)
  {
    dm_free_tag(pstJ->pcReason);
  }
  dm_free_tag(pstJ);
}

int bf_task_reject_ex(dm_in const bf_task_ref_st *pstRef, dm_in const char *pcReason,
                      dm_in bf_task_reject_cb pfDone, dm_io void *pvUser)
{
  task_reject_job_st *pstJ = NULL;
  char *pcTrim = NULL;
  size_t uLen = 0u;
  int iRc = DM_OK;

  if ((DM_FALSE == task__ref_valid(pstRef)) || (NULL == pcReason))
  {
    return DM_INVALID;
  }
  uLen = strlen(pcReason);
  if (uLen > BF_TASK_SHORT_NOTE_MAX_BYTES)
  {
    return DM_OVERFLOW;
  }
  if (DM_FALSE == task__utf8_valid(pcReason, uLen))
  {
    return DM_INVALID;
  }
  pcTrim = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcTrim)
  {
    return DM_ALLOC;
  }
  if (0u == task__trim_copy(pcTrim, uLen + 1u, pcReason))
  {
    dm_free_tag(pcTrim);
    return DM_INVALID;
  }

  pstJ = (task_reject_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    dm_free_tag(pcTrim);
    return DM_ALLOC;
  }
  pstJ->i64ID = pstRef->i64TaskID;
  pstJ->i64ExpectedProjID = pstRef->i64ProjIDOpt;
  task__copy_str(pstJ->acLookupTaskUID, sizeof(pstJ->acLookupTaskUID), pstRef->pcTaskUID);
  task__copy_str(pstJ->acExpectedProjUID, sizeof(pstJ->acExpectedProjUID), pstRef->pcProjUIDOpt);
  pstJ->pcReason = pcTrim;
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(task__reject_db_job, task__reject_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ->pcReason);
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_task_reject(dm_in int64 i64TaskID, dm_in const char *pcReason,
                   dm_in bf_task_reject_cb pfDone, dm_io void *pvUser)
{
  bf_task_ref_st stRef = {i64TaskID, NULL, NULL, 0};
  return bf_task_reject_ex(&stRef, pcReason, pfDone, pvUser);
}

typedef struct task_unblock_item
{
  int64 i64TaskID;
  int64 i64AssigneeBotID;
  int64 i64CreatorBotID;
  char acTaskUID[BF_TASK_UID_CAP];
  char acStage[128];
  char acTitle[256];
  char *pcDesc;
  char *pcCriteria;
} task_unblock_item_st;

typedef struct task_accept_job
{
  int64 i64ID;
  int64 i64ProjID;
  char acLookupTaskUID[BF_TASK_UID_CAP];
  char acExpectedProjUID[64];
  int64 i64ExpectedProjID;
  int64 i64AcceptorBotID;
  char acTaskUID[BF_TASK_UID_CAP];
  int64 i64NowMs;
  /* 解锁下游列表（按需堆分配，避免常驻 512KB） */
  task_unblock_item_st *pstUnblocked;
  uint32 u32UnblockedCap;
  /* 批次汇总信息 */
  bf__task_batch_accept_out_st stBatchAcc;
  bf_task_accept_res_st stRes;
  bf_task_accept_cb pfDone;
  void *pvUser;
} task_accept_job_st;

static bool_t task__accept_grow_unblocked(dm_io task_accept_job_st *pstJ)
{
  uint32 u32NewCap = (0u == pstJ->u32UnblockedCap) ? 8u : (pstJ->u32UnblockedCap * 2u);
  task_unblock_item_st *pstNew = NULL;
  if (u32NewCap > BF_TASK_UNBLOCKED_MAX)
  {
    u32NewCap = BF_TASK_UNBLOCKED_MAX;
  }
  pstNew =
      (NULL == pstJ->pstUnblocked)
          ? (task_unblock_item_st *)dm_calloc_tag(u32NewCap, sizeof(*pstNew), DM_MEM_TAG_SCENARIO)
          : (task_unblock_item_st *)dm_realloc_tag(pstJ->pstUnblocked,
                                                   (size_t)u32NewCap * sizeof(*pstNew));
  if (NULL == pstNew)
  {
    return DM_FALSE;
  }
  pstJ->pstUnblocked = pstNew;
  pstJ->u32UnblockedCap = u32NewCap;
  return DM_TRUE;
}

static int task__accept_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_accept_job_st *pstJ = (task_accept_job_st *)pvUser;
  bf_task_item_st stCur = {0};
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = task__resolve_ref_db(pstDb, pstJ->i64ID, pstJ->acLookupTaskUID, pstJ->acExpectedProjUID,
                             pstJ->i64ExpectedProjID, &pstJ->i64ID);
  if (DM_OK == iRc)
  {
    iRc = task__read_one_db(pstDb, pstJ->i64ID, &stCur);
  }
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  pstJ->i64ProjID = stCur.i64ProjID;
  task__copy_str(pstJ->acTaskUID, sizeof(pstJ->acTaskUID), stCur.acTaskUID);
  pstJ->stRes.i64ID = pstJ->i64ID;
  pstJ->stRes.i64BatchID = stCur.i64BatchID;

  /* 1. 乐观条件转 ACCEPTED */
  iRc = dm_db_prep(pstDb,
                   "UPDATE task_item SET status='ACCEPTED', updated_ms=?1 "
                   "WHERE id=?2 AND status='REVIEW';",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64NowMs);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if ((DM_OK != iRc) || (1 != dm_db_changes(pstDb)))
  {
    dm_db_rollback(pstDb);
    return (DM_OK != iRc) ? iRc : BF_TASK_E_BAD_STATE;
  }

  /* 2. 原子扫描全部上游为本任务的 TODO 下游任务，回传待解锁派发清单 */
  iRc = dm_db_prep(pstDb,
                   "SELECT id, assignee_bot_id, stage, title, description, accept_criteria, "
                   "task_uid, creator_bot_id FROM task_item WHERE upstream_id=?1 AND status='TODO' "
                   "ORDER BY id ASC;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ID);
  while ((pstJ->stRes.u32UnblockedCount < BF_TASK_UNBLOCKED_MAX) &&
         (DM_DB_ROW == (iRc = dm_db_step(pstStmt))))
  {
    uint32 u32Idx = pstJ->stRes.u32UnblockedCount;
    task_unblock_item_st *pstU = NULL;
    if ((u32Idx >= pstJ->u32UnblockedCap) && (DM_FALSE == task__accept_grow_unblocked(pstJ)))
    {
      dm_db_finalize(pstStmt);
      dm_db_rollback(pstDb);
      return DM_ALLOC;
    }
    pstU = &pstJ->pstUnblocked[u32Idx];
    memset(pstU, 0, sizeof(*pstU));
    pstU->i64TaskID = dm_db_col_int64(pstStmt, 0);
    pstU->i64AssigneeBotID = dm_db_col_int64(pstStmt, 1);
    task__copy_str(pstU->acStage, sizeof(pstU->acStage), dm_db_col_text(pstStmt, 2));
    task__copy_str(pstU->acTitle, sizeof(pstU->acTitle), dm_db_col_text(pstStmt, 3));
    pstU->pcDesc = task__flow_dup_str(dm_db_col_text(pstStmt, 4));
    pstU->pcCriteria = task__flow_dup_str(dm_db_col_text(pstStmt, 5));
    task__copy_str(pstU->acTaskUID, sizeof(pstU->acTaskUID), dm_db_col_text(pstStmt, 6));
    pstU->i64CreatorBotID = dm_db_col_int64(pstStmt, 7);
    pstJ->stRes.ai64UnblockedIDs[u32Idx] = pstU->i64TaskID;
    pstJ->stRes.u32UnblockedCount++;
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  iRc = (DM_DB_ROW == iRc) ? DM_OK : iRc;
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }

  /* 3. 若归属并行批次，原子累加 done_cnt 并按 ALL / QUORUM 栅栏达标收口 */
  iRc = task__batch_advance_accept_db(pstDb, stCur.i64BatchID, pstJ->i64NowMs, &pstJ->stBatchAcc);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  pstJ->stRes.bBatchDone = pstJ->stBatchAcc.bDone;
  return dm_db_commit(pstDb);
}

static void task__accept_done(dm_in int iRc, dm_io void *pvUser)
{
  task_accept_job_st *pstJ = (task_accept_job_st *)pvUser;
  uint32 u32I = 0u;

  if (DM_OK == iRc)
  {
    task__uid_cache_put(pstJ->i64ID, pstJ->acTaskUID);
    /* BF-592: 验收通过标志前向闭环推进，释放单链深度防多波流水线误拦（保留窗口风暴计数） */
    bf_chat_reset_proj_pingpong(pstJ->i64ProjID, DM_TRUE);
    for (u32I = 0u; u32I < pstJ->stRes.u32UnblockedCount; u32I++)
    {
      const task_unblock_item_st *pstU = &pstJ->pstUnblocked[u32I];
      task__uid_cache_put(pstU->i64TaskID, pstU->acTaskUID);
      task__dispatch_notify_hook(pstU->i64TaskID, pstJ->i64ProjID, pstU->i64AssigneeBotID,
                                 pstU->i64CreatorBotID, pstU->acStage, pstU->acTitle,
                                 (NULL != pstU->pcDesc) ? pstU->pcDesc : "",
                                 (NULL != pstU->pcCriteria) ? pstU->pcCriteria : "");
      task__emit_event(BF_TASK__TOPIC_TASK, "task_dispatched", pstU->i64TaskID, pstJ->i64ProjID);
    }

    if ((DM_TRUE == pstJ->stRes.bBatchDone) && (pstJ->stRes.i64BatchID > 0))
    {
      int64 i64EffAcceptor = (pstJ->i64AcceptorBotID > 0) ? pstJ->i64AcceptorBotID
                                                          : bf_ws_manager_bot_id(pstJ->i64ProjID);
      int64 i64EffWakeBot =
          bf__task_resolve_wakeup_bot(pstJ->i64ProjID, pstJ->stBatchAcc.i64WakeupBotID);
      task__batch_timeout_disarm(pstJ->stRes.i64BatchID);
      if ((NULL != g_stTaskMgr.stHooks.pfOnBatchDone) &&
          !((i64EffAcceptor > 0) && (i64EffAcceptor == i64EffWakeBot)))
      {
        g_stTaskMgr.i64CurAcceptorBotID = i64EffAcceptor;
        g_stTaskMgr.stHooks.pfOnBatchDone(pstJ->stRes.i64BatchID, pstJ->i64ProjID, i64EffWakeBot,
                                          DM_FALSE, pstJ->stBatchAcc.i32DoneCnt,
                                          pstJ->stBatchAcc.i32TotalCnt, g_stTaskMgr.stHooks.pvUser);
        g_stTaskMgr.i64CurAcceptorBotID = 0;
      }
      if ('\0' != pstJ->stBatchAcc.acBatchUID[0])
      {
        (void)sync_notify_change("task_batch", pstJ->stBatchAcc.acBatchUID, NULL);
      }
      task__emit_event(BF_TASK__TOPIC_TASK, "task_batch_done", pstJ->stRes.i64BatchID,
                       pstJ->i64ProjID);
    }

    (void)sync_notify_change("task", pstJ->acTaskUID, NULL);
    task__emit_event(BF_TASK__TOPIC_TASK, "task_accepted", pstJ->i64ID, pstJ->i64ProjID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  if (NULL != pstJ->pstUnblocked)
  {
    for (u32I = 0u; u32I < pstJ->stRes.u32UnblockedCount; u32I++)
    {
      if (NULL != pstJ->pstUnblocked[u32I].pcDesc)
      {
        dm_free_tag(pstJ->pstUnblocked[u32I].pcDesc);
      }
      if (NULL != pstJ->pstUnblocked[u32I].pcCriteria)
      {
        dm_free_tag(pstJ->pstUnblocked[u32I].pcCriteria);
      }
    }
    dm_free_tag(pstJ->pstUnblocked);
  }
  dm_free_tag(pstJ);
}

int bf_task_accept_by(dm_in const bf_task_ref_st *pstRef, dm_in int64 i64AcceptorBotID,
                      dm_in bf_task_accept_cb pfDone, dm_io void *pvUser)
{
  task_accept_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (DM_FALSE == task__ref_valid(pstRef))
  {
    return DM_INVALID;
  }
  pstJ = (task_accept_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ID = pstRef->i64TaskID;
  pstJ->i64ExpectedProjID = pstRef->i64ProjIDOpt;
  pstJ->i64AcceptorBotID = (i64AcceptorBotID > 0) ? i64AcceptorBotID : 0;
  task__copy_str(pstJ->acLookupTaskUID, sizeof(pstJ->acLookupTaskUID), pstRef->pcTaskUID);
  task__copy_str(pstJ->acExpectedProjUID, sizeof(pstJ->acExpectedProjUID), pstRef->pcProjUIDOpt);
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(task__accept_db_job, task__accept_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_task_accept_ex(dm_in const bf_task_ref_st *pstRef, dm_in bf_task_accept_cb pfDone,
                      dm_io void *pvUser)
{
  return bf_task_accept_by(pstRef, 0, pfDone, pvUser);
}
