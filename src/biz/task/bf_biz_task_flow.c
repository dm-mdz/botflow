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

#include <dm/utf8.h>

#include <stdio.h>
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
  char *pcRawMetricsJson;
  char *pcBlindspotsJson;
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

  iRc = dm_db_prep(pstDb,
                   "UPDATE task_item SET status='REVIEW', submit_note=?1, raw_metrics_json=?2, "
                   "blindspots_json=?3, progress_pct=100, updated_ms=?4 "
                   "WHERE id=?5 AND status IN ('TODO','DOING');",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, (NULL != pstJ->pcSubmitNote) ? pstJ->pcSubmitNote : "", -1);
  (void)dm_db_bind_text(pstStmt, 2, (NULL != pstJ->pcRawMetricsJson) ? pstJ->pcRawMetricsJson : "",
                        -1);
  (void)dm_db_bind_text(pstStmt, 3,
                        (NULL != pstJ->pcBlindspotsJson) ? pstJ->pcBlindspotsJson : "[]", -1);
  (void)dm_db_bind_int64(pstStmt, 4, pstJ->i64NowMs);
  (void)dm_db_bind_int64(pstStmt, 5, pstJ->i64ID);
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
      g_stTaskMgr.pcCurRawMetricsJson = pstJ->pcRawMetricsJson;
      g_stTaskMgr.pcCurBlindspotsJson = pstJ->pcBlindspotsJson;
      g_stTaskMgr.stHooks.pfOnTaskSubmitted(pstJ->i64ID, pstJ->i64ProjID, pstJ->i64AssigneeBotID,
                                            (NULL != pstJ->pcSubmitNote) ? pstJ->pcSubmitNote : "",
                                            g_stTaskMgr.stHooks.pvUser);
      g_stTaskMgr.i64CurTaskCreatorBotID = 0;
      g_stTaskMgr.pcCurRawMetricsJson = NULL;
      g_stTaskMgr.pcCurBlindspotsJson = NULL;
    }
    (void)sync_notify_change("task", pstJ->acTaskUID, NULL);
    task__emit_event(BF_TASK__TOPIC_TASK, "task_submitted", pstJ->i64ID, pstJ->i64ProjID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ->pcSubmitNote);
  dm_free_tag(pstJ->pcRawMetricsJson);
  dm_free_tag(pstJ->pcBlindspotsJson);
  dm_free_tag(pstJ);
}

int bf_task_submit_structured(dm_in const bf_task_ref_st *pstRef, dm_in const char *pcSubmitNote,
                              dm_in const char *pcRawMetricsJson,
                              dm_in const char *pcBlindspotsJson, dm_in bf_task_op_cb pfDone,
                              dm_io void *pvUser)
{
  task_submit_job_st *pstJ = NULL;
  char *pcCanonMetrics = NULL;
  char *pcCanonBlind = NULL;
  int iRc = DM_OK;

  if (DM_FALSE == task__ref_valid(pstRef))
  {
    return DM_INVALID;
  }
  if ((NULL != pcSubmitNote) && (strlen(pcSubmitNote) > BF_TASK_NOTE_MAX_BYTES))
  {
    return DM_OVERFLOW;
  }
  iRc = task__handoff_validate_metrics(pcRawMetricsJson, &pcCanonMetrics);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = task__handoff_validate_blindspots(pcBlindspotsJson, &pcCanonBlind);
  if (DM_OK != iRc)
  {
    dm_free_tag(pcCanonMetrics);
    return iRc;
  }
  pstJ = (task_submit_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    dm_free_tag(pcCanonMetrics);
    dm_free_tag(pcCanonBlind);
    return DM_ALLOC;
  }
  pstJ->i64ID = pstRef->i64TaskID;
  pstJ->i64ExpectedProjID = pstRef->i64ProjIDOpt;
  task__copy_str(pstJ->acLookupTaskUID, sizeof(pstJ->acLookupTaskUID), pstRef->pcTaskUID);
  task__copy_str(pstJ->acExpectedProjUID, sizeof(pstJ->acExpectedProjUID), pstRef->pcProjUIDOpt);
  pstJ->pcRawMetricsJson = pcCanonMetrics;
  pstJ->pcBlindspotsJson = pcCanonBlind;
  if ((NULL != pcSubmitNote) && ('\0' != pcSubmitNote[0]))
  {
    pstJ->pcSubmitNote = task__flow_dup_str(pcSubmitNote);
    if (NULL == pstJ->pcSubmitNote)
    {
      dm_free_tag(pstJ->pcRawMetricsJson);
      dm_free_tag(pstJ->pcBlindspotsJson);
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
    dm_free_tag(pstJ->pcSubmitNote);
    dm_free_tag(pstJ->pcRawMetricsJson);
    dm_free_tag(pstJ->pcBlindspotsJson);
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_task_submit_ex(dm_in const bf_task_ref_st *pstRef, dm_in const char *pcSubmitNote,
                      dm_in bf_task_op_cb pfDone, dm_io void *pvUser)
{
  return bf_task_submit_structured(pstRef, pcSubmitNote, NULL, NULL, pfDone, pvUser);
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
  char *pcVerbatimIntent;
  char *pcRefFilesJson;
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
                   "task_uid, creator_bot_id, verbatim_intent, ref_files_json "
                   "FROM task_item WHERE upstream_id=?1 AND status='TODO' ORDER BY id ASC;",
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
    pstU->pcVerbatimIntent = task__flow_dup_str(dm_db_col_text(pstStmt, 8));
    pstU->pcRefFilesJson = task__flow_dup_str(dm_db_col_text(pstStmt, 9));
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
      task__dispatch_notify_handoff(pstU->i64TaskID, pstJ->i64ProjID, pstU->i64AssigneeBotID,
                                    pstU->i64CreatorBotID, pstU->acStage, pstU->acTitle,
                                    (NULL != pstU->pcDesc) ? pstU->pcDesc : "",
                                    (NULL != pstU->pcCriteria) ? pstU->pcCriteria : "",
                                    pstU->pcVerbatimIntent, pstU->pcRefFilesJson);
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
    (void)bf_chat_proj_utilization_emit_async(pstJ->i64ProjID, DM_TRUE, NULL, NULL);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  if (NULL != pstJ->pstUnblocked)
  {
    for (u32I = 0u; u32I < pstJ->stRes.u32UnblockedCount; u32I++)
    {
      dm_free_tag(pstJ->pstUnblocked[u32I].pcDesc);
      dm_free_tag(pstJ->pstUnblocked[u32I].pcCriteria);
      dm_free_tag(pstJ->pstUnblocked[u32I].pcVerbatimIntent);
      dm_free_tag(pstJ->pstUnblocked[u32I].pcRefFilesJson);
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

/* ======================== BF-921 双向零失真任务交接原语 ======================== */

static bool_t task__handoff_path_safe(dm_in const char *pcPath, dm_in size_t uLen)
{
  size_t uI = 0u;
  size_t uSegStart = 0u;

  if ((NULL == pcPath) || (0u == uLen) || (uLen > BF_TASK_REF_FILE_MAX_BYTES) ||
      (DM_FALSE == task__utf8_valid(pcPath, uLen)))
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI <= uLen; uI++)
  {
    if (uI < uLen)
    {
      unsigned char uc = (unsigned char)pcPath[uI];
      if ((uc < 0x20u) || (0x7Fu == uc))
      {
        return DM_FALSE;
      }
    }
    if ((uI == uLen) || ('/' == pcPath[uI]) || ('\\' == pcPath[uI]))
    {
      size_t uSegLen = uI - uSegStart;
      if ((2u == uSegLen) && ('.' == pcPath[uSegStart]) && ('.' == pcPath[uSegStart + 1u]))
      {
        return DM_FALSE;
      }
      uSegStart = uI + 1u;
    }
  }
  return DM_TRUE;
}

static bool_t task__handoff_str_in_arr(dm_in char *const *ppcItems, dm_in uint32 u32Cnt,
                                       dm_in const char *pcVal)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if ((NULL != ppcItems[u32I]) && (0 == strcmp(ppcItems[u32I], pcVal)))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static int task__handoff_parse_refs_into(dm_in const char *pcJson, dm_io char **ppcItems,
                                         dm_io uint32 *pu32Cnt)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  size_t uN = 0u;
  size_t uI = 0u;
  int iErr = DM_OK;

  if ((NULL == pcJson) || ('\0' == pcJson[0]))
  {
    return DM_OK;
  }
  if (strlen(pcJson) > BF_TASK_REF_FILES_JSON_MAX)
  {
    return DM_RANGE;
  }
  pstDoc = dm_json_read(pcJson, strlen(pcJson), BF_TASK_REF_FILES_JSON_MAX, &iErr);
  if (NULL == pstDoc)
  {
    return (DM_OVERFLOW == iErr) ? DM_RANGE : DM_INVALID;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  if (DM_JSON_ARR != dm_json_val_type(pstRoot))
  {
    dm_json_doc_free(pstDoc);
    return DM_INVALID;
  }
  uN = dm_json_arr_size(pstRoot);
  if (uN > BF_TASK_REF_FILES_MAX_ITEMS)
  {
    dm_json_doc_free(pstDoc);
    return DM_RANGE;
  }
  for (uI = 0u; uI < uN; uI++)
  {
    const dm_json_val_t *pstEl = dm_json_arr_get(pstRoot, uI);
    size_t uSLen = 0u;
    const char *pcS = dm_json_val_str(pstEl, &uSLen);
    if ((NULL == pcS) || (DM_FALSE == task__handoff_path_safe(pcS, uSLen)))
    {
      dm_json_doc_free(pstDoc);
      return DM_INVALID;
    }
    if (DM_TRUE == task__handoff_str_in_arr(ppcItems, *pu32Cnt, pcS))
    {
      continue;
    }
    if (*pu32Cnt >= BF_TASK_REF_FILES_MAX_ITEMS)
    {
      dm_json_doc_free(pstDoc);
      return DM_RANGE;
    }
    ppcItems[*pu32Cnt] = task__flow_dup_str(pcS);
    if (NULL == ppcItems[*pu32Cnt])
    {
      dm_json_doc_free(pstDoc);
      return DM_ALLOC;
    }
    (*pu32Cnt)++;
  }
  dm_json_doc_free(pstDoc);
  return DM_OK;
}

static int task__handoff_ser_refs(dm_in char *const *ppcItems, dm_in uint32 u32Cnt,
                                  dm_out char **ppcOut)
{
  dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
  dm_json_mut_val_t *pstArr = NULL;
  char *pcRaw = NULL;
  size_t uLen = 0u;
  uint32 u32I = 0u;

  *ppcOut = NULL;
  if (NULL == pstDoc)
  {
    return DM_ALLOC;
  }
  pstArr = dm_json_mut_arr(pstDoc);
  dm_json_mut_set_root(pstDoc, pstArr);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    dm_json_mut_val_t *pstS = dm_json_mut_strn(pstDoc, ppcItems[u32I], strlen(ppcItems[u32I]));
    if ((NULL == pstS) || (DM_FALSE == dm_json_mut_arr_add(pstArr, pstS)))
    {
      dm_json_mut_free(pstDoc);
      return DM_ALLOC;
    }
  }
  pcRaw = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcRaw)
  {
    return DM_ALLOC;
  }
  if (uLen > BF_TASK_REF_FILES_JSON_MAX)
  {
    dm_json_free(pcRaw);
    return DM_RANGE;
  }
  *ppcOut = task__flow_dup_str(pcRaw);
  dm_json_free(pcRaw);
  return (NULL != *ppcOut) ? DM_OK : DM_ALLOC;
}

static void task__handoff_free_arr(dm_io char **ppcItems, dm_in uint32 u32Cnt)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    dm_free_tag(ppcItems[u32I]);
    ppcItems[u32I] = NULL;
  }
}

int task__handoff_validate_intent(dm_in const char *pcIntent)
{
  size_t uLen = 0u;
  if ((NULL == pcIntent) || ('\0' == pcIntent[0]))
  {
    return DM_OK;
  }
  uLen = strlen(pcIntent);
  if (uLen > BF_TASK_VERBATIM_INTENT_MAX)
  {
    return DM_RANGE;
  }
  return (DM_TRUE == task__utf8_valid(pcIntent, uLen)) ? DM_OK : DM_INVALID;
}

int task__handoff_validate_ref_files(dm_in const char *pcJson, dm_out char **ppcCanonOut)
{
  char *apcItems[BF_TASK_REF_FILES_MAX_ITEMS];
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;

  *ppcCanonOut = NULL;
  memset(apcItems, 0, sizeof(apcItems));
  iRc = task__handoff_parse_refs_into(pcJson, apcItems, &u32Cnt);
  if (DM_OK == iRc)
  {
    iRc = task__handoff_ser_refs(apcItems, u32Cnt, ppcCanonOut);
  }
  task__handoff_free_arr(apcItems, u32Cnt);
  return iRc;
}

static int task__handoff_validate_json_typed(dm_in const char *pcJson, dm_in size_t uMaxBytes,
                                             dm_in dm_json_type_et eExpect,
                                             dm_in const char *pcEmptyDef,
                                             dm_out char **ppcCanonOut)
{
  dm_json_doc_t *pstDoc = NULL;
  dm_json_mut_doc_t *pstMut = NULL;
  dm_json_mut_val_t *pstCopy = NULL;
  char *pcRaw = NULL;
  size_t uLen = 0u;
  int iErr = DM_OK;

  *ppcCanonOut = NULL;
  if ((NULL == pcJson) || ('\0' == pcJson[0]))
  {
    if (NULL != pcEmptyDef)
    {
      *ppcCanonOut = task__flow_dup_str(pcEmptyDef);
      return (NULL != *ppcCanonOut) ? DM_OK : DM_ALLOC;
    }
    return DM_OK;
  }
  uLen = strlen(pcJson);
  if (uLen > uMaxBytes)
  {
    return DM_RANGE;
  }
  pstDoc = dm_json_read(pcJson, uLen, uMaxBytes, &iErr);
  if (NULL == pstDoc)
  {
    return (DM_OVERFLOW == iErr) ? DM_RANGE : DM_INVALID;
  }
  if (eExpect != dm_json_val_type(dm_json_doc_root(pstDoc)))
  {
    dm_json_doc_free(pstDoc);
    return DM_INVALID;
  }
  pstMut = dm_json_mut_new(DM_FALSE);
  if (NULL == pstMut)
  {
    dm_json_doc_free(pstDoc);
    return DM_ALLOC;
  }
  pstCopy = dm_json_mut_copy(pstMut, dm_json_doc_root(pstDoc));
  dm_json_doc_free(pstDoc);
  if (NULL == pstCopy)
  {
    dm_json_mut_free(pstMut);
    return DM_ALLOC;
  }
  dm_json_mut_set_root(pstMut, pstCopy);
  pcRaw = dm_json_write(pstMut, &uLen);
  dm_json_mut_free(pstMut);
  if (NULL == pcRaw)
  {
    return DM_ALLOC;
  }
  if (uLen > uMaxBytes)
  {
    dm_json_free(pcRaw);
    return DM_RANGE;
  }
  *ppcCanonOut = task__flow_dup_str(pcRaw);
  dm_json_free(pcRaw);
  return (NULL != *ppcCanonOut) ? DM_OK : DM_ALLOC;
}

int task__handoff_validate_metrics(dm_in const char *pcJson, dm_out char **ppcCanonOut)
{
  return task__handoff_validate_json_typed(pcJson, BF_TASK_RAW_METRICS_MAX, DM_JSON_OBJ, NULL,
                                           ppcCanonOut);
}

int task__handoff_validate_blindspots(dm_in const char *pcJson, dm_out char **ppcCanonOut)
{
  return task__handoff_validate_json_typed(pcJson, BF_TASK_BLINDSPOTS_MAX, DM_JSON_ARR, "[]",
                                           ppcCanonOut);
}

static int task__handoff_resolve_parent_id_db(dm_in dm_db_st *pstDb, dm_in int64 i64ParentID,
                                              dm_in const char *pcParentUID, dm_out int64 *pi64Out)
{
  dm_stmt_st *pstS = NULL;
  int64 i64UidID = 0;
  int iRc = DM_OK;

  *pi64Out = i64ParentID;
  if ((NULL == pcParentUID) || ('\0' == pcParentUID[0]))
  {
    return (i64ParentID < 0) ? BF_TASK_E_NOT_FOUND : DM_OK;
  }
  iRc = dm_db_prep(pstDb, "SELECT id FROM task_item WHERE task_uid=?1;", &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcParentUID, -1);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    i64UidID = dm_db_col_int64(pstS, 0);
  }
  dm_db_finalize(pstS);
  if (i64UidID <= 0)
  {
    return BF_TASK_E_NOT_FOUND;
  }
  if ((i64ParentID > 0) && (i64ParentID != i64UidID))
  {
    return BF_TASK_E_NOT_FOUND;
  }
  *pi64Out = i64UidID;
  return DM_OK;
}

static int task__handoff_check_parent_cycle_db(dm_in dm_db_st *pstDb, dm_in int64 i64SelfID,
                                               dm_in int64 i64FirstParentID)
{
  int64 i64Cur = i64FirstParentID;
  uint32 u32Hops = 0u;

  for (u32Hops = 0u; u32Hops < BF_TASK_DAG_MAX_HOPS; u32Hops++)
  {
    dm_stmt_st *pstS = NULL;
    int64 i64Next = 0;
    int iRc = DM_OK;
    if (i64Cur <= 0)
    {
      return DM_OK;
    }
    if ((i64SelfID > 0) && (i64Cur == i64SelfID))
    {
      return BF_TASK_E_CYCLE;
    }
    iRc = dm_db_prep(pstDb, "SELECT parent_task_id FROM task_item WHERE id=?1;", &pstS);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_int64(pstS, 1, i64Cur);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      i64Next = dm_db_col_int64(pstS, 0);
    }
    dm_db_finalize(pstS);
    if (i64Next == i64Cur)
    {
      return BF_TASK_E_CYCLE;
    }
    i64Cur = i64Next;
  }
  return BF_TASK_E_CYCLE;
}

int task__handoff_resolve_parent_db(dm_in dm_db_st *pstDb, dm_in int64 i64SelfID,
                                    dm_in int64 i64ProjID, dm_in int64 i64ParentID,
                                    dm_in const char *pcParentUID, dm_in const char *pcChildIntent,
                                    dm_in const char *pcChildRefJson,
                                    dm_out int64 *pi64ResolvedParentIDOut,
                                    dm_out char **ppcEffIntentOut, dm_out char **ppcEffRefJsonOut)
{
  dm_stmt_st *pstS = NULL;
  char *apcRefs[BF_TASK_REF_FILES_MAX_ITEMS];
  uint32 u32RefCnt = 0u;
  int64 i64ResID = 0;
  int64 i64ParProj = 0;
  char acParStatus[16] = "";
  char *pcParIntent = NULL;
  char *pcParRef = NULL;
  int iRc = DM_OK;

  *pi64ResolvedParentIDOut = 0;
  *ppcEffIntentOut = NULL;
  *ppcEffRefJsonOut = NULL;
  memset(apcRefs, 0, sizeof(apcRefs));

  iRc = task__handoff_resolve_parent_id_db(pstDb, i64ParentID, pcParentUID, &i64ResID);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (0 == i64ResID)
  {
    if ((NULL != pcChildIntent) && ('\0' != pcChildIntent[0]))
    {
      *ppcEffIntentOut = task__flow_dup_str(pcChildIntent);
      if (NULL == *ppcEffIntentOut)
        return DM_ALLOC;
    }
    return task__handoff_validate_ref_files(pcChildRefJson, ppcEffRefJsonOut);
  }
  if ((i64SelfID > 0) && (i64ResID == i64SelfID))
  {
    return BF_TASK_E_CYCLE;
  }

  iRc = dm_db_prep(pstDb,
                   "SELECT proj_id, status, verbatim_intent, ref_files_json "
                   "FROM task_item WHERE id=?1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, i64ResID);
  iRc = dm_db_step(pstS);
  if (DM_DB_ROW == iRc)
  {
    i64ParProj = dm_db_col_int64(pstS, 0);
    task__copy_str(acParStatus, sizeof(acParStatus), dm_db_col_text(pstS, 1));
    pcParIntent = task__flow_dup_str(dm_db_col_text(pstS, 2));
    pcParRef = task__flow_dup_str(dm_db_col_text(pstS, 3));
  }
  dm_db_finalize(pstS);
  if (DM_DB_ROW != iRc)
  {
    dm_free_tag(pcParIntent);
    dm_free_tag(pcParRef);
    return (DM_OK == iRc) ? BF_TASK_E_NOT_FOUND : iRc;
  }
  if (i64ParProj != i64ProjID)
  {
    dm_free_tag(pcParIntent);
    dm_free_tag(pcParRef);
    return BF_TASK_E_NOT_FOUND;
  }
  if ((0 == strcmp(acParStatus, "ACCEPTED")) || (0 == strcmp(acParStatus, "DONE")) ||
      (0 == strcmp(acParStatus, "CANCELLED")))
  {
    dm_free_tag(pcParIntent);
    dm_free_tag(pcParRef);
    return BF_TASK_E_BAD_STATE;
  }
  iRc = task__handoff_check_parent_cycle_db(pstDb, i64SelfID, i64ResID);
  if (DM_OK != iRc)
  {
    dm_free_tag(pcParIntent);
    dm_free_tag(pcParRef);
    return iRc;
  }

  if ((NULL != pcParIntent) && ('\0' != pcParIntent[0]))
  {
    if ((NULL != pcChildIntent) && ('\0' != pcChildIntent[0]) &&
        (0 != strcmp(pcChildIntent, pcParIntent)))
    {
      dm_free_tag(pcParIntent);
      dm_free_tag(pcParRef);
      return BF_TASK_E_INTENT_IMMUTABLE;
    }
    *ppcEffIntentOut = pcParIntent;
    pcParIntent = NULL;
  }
  else
  {
    dm_free_tag(pcParIntent);
    if ((NULL != pcChildIntent) && ('\0' != pcChildIntent[0]))
    {
      *ppcEffIntentOut = task__flow_dup_str(pcChildIntent);
      if (NULL == *ppcEffIntentOut)
      {
        dm_free_tag(pcParRef);
        return DM_ALLOC;
      }
    }
  }

  iRc = task__handoff_parse_refs_into(pcParRef, apcRefs, &u32RefCnt);
  dm_free_tag(pcParRef);
  if (DM_OK == iRc)
  {
    iRc = task__handoff_parse_refs_into(pcChildRefJson, apcRefs, &u32RefCnt);
  }
  if (DM_OK == iRc)
  {
    iRc = task__handoff_ser_refs(apcRefs, u32RefCnt, ppcEffRefJsonOut);
  }
  task__handoff_free_arr(apcRefs, u32RefCnt);
  if (DM_OK != iRc)
  {
    dm_free_tag(*ppcEffIntentOut);
    *ppcEffIntentOut = NULL;
    return iRc;
  }
  *pi64ResolvedParentIDOut = i64ResID;
  return DM_OK;
}

int task__handoff_check_update_db(dm_in dm_db_st *pstDb, dm_in int64 i64TaskID,
                                  dm_in uint32 u32Mask, dm_in int64 i64NewParentID,
                                  dm_in const char *pcNewParentUID, dm_in const char *pcNewIntent,
                                  dm_in const char *pcNewRefJson, dm_out char **ppcFinalRefJsonOut)
{
  dm_stmt_st *pstS = NULL;
  int64 i64CurParent = 0;
  char *pcCurIntent = NULL;
  char *pcCurRef = NULL;
  int iRc = DM_OK;

  *ppcFinalRefJsonOut = NULL;
  if (0u ==
      (u32Mask & (BF_TASK_PATCH_PARENT | BF_TASK_PATCH_VERBATIM_INTENT | BF_TASK_PATCH_REF_FILES)))
  {
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT parent_task_id, verbatim_intent, ref_files_json "
                   "FROM task_item WHERE id=?1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, i64TaskID);
  iRc = dm_db_step(pstS);
  if (DM_DB_ROW == iRc)
  {
    i64CurParent = dm_db_col_int64(pstS, 0);
    pcCurIntent = task__flow_dup_str(dm_db_col_text(pstS, 1));
    pcCurRef = task__flow_dup_str(dm_db_col_text(pstS, 2));
  }
  dm_db_finalize(pstS);
  if (DM_DB_ROW != iRc)
  {
    dm_free_tag(pcCurIntent);
    dm_free_tag(pcCurRef);
    return (DM_OK == iRc) ? BF_TASK_E_NOT_FOUND : iRc;
  }
  iRc = DM_OK;

  if (0u != (u32Mask & BF_TASK_PATCH_PARENT))
  {
    int64 i64TargetParent = i64NewParentID;
    if ((NULL != pcNewParentUID) && ('\0' != pcNewParentUID[0]))
    {
      if (DM_OK != task__handoff_resolve_parent_id_db(pstDb, i64NewParentID, pcNewParentUID,
                                                      &i64TargetParent))
      {
        dm_free_tag(pcCurIntent);
        dm_free_tag(pcCurRef);
        return BF_TASK_E_INTENT_IMMUTABLE;
      }
    }
    if (i64TargetParent != i64CurParent)
    {
      dm_free_tag(pcCurIntent);
      dm_free_tag(pcCurRef);
      return BF_TASK_E_INTENT_IMMUTABLE;
    }
  }

  if (0u != (u32Mask & BF_TASK_PATCH_VERBATIM_INTENT))
  {
    const char *pcStored = (NULL != pcCurIntent) ? pcCurIntent : "";
    const char *pcWant = (NULL != pcNewIntent) ? pcNewIntent : "";
    if (0 != strcmp(pcStored, pcWant))
    {
      dm_free_tag(pcCurIntent);
      dm_free_tag(pcCurRef);
      return BF_TASK_E_INTENT_IMMUTABLE;
    }
  }

  if (0u != (u32Mask & BF_TASK_PATCH_REF_FILES))
  {
    char *apcCur[BF_TASK_REF_FILES_MAX_ITEMS];
    char *apcNew[BF_TASK_REF_FILES_MAX_ITEMS];
    char *apcMerged[BF_TASK_REF_FILES_MAX_ITEMS];
    uint32 u32CurCnt = 0u, u32NewCnt = 0u, u32MergedCnt = 0u, u32I = 0u;

    memset(apcCur, 0, sizeof(apcCur));
    memset(apcNew, 0, sizeof(apcNew));
    memset(apcMerged, 0, sizeof(apcMerged));
    iRc = task__handoff_parse_refs_into(pcCurRef, apcCur, &u32CurCnt);
    if (DM_OK == iRc)
    {
      iRc = task__handoff_parse_refs_into(pcNewRefJson, apcNew, &u32NewCnt);
    }
    for (u32I = 0u; (DM_OK == iRc) && (u32I < u32CurCnt); u32I++)
    {
      if (DM_FALSE == task__handoff_str_in_arr(apcNew, u32NewCnt, apcCur[u32I]))
      {
        iRc = BF_TASK_E_INTENT_IMMUTABLE;
      }
    }
    if (DM_OK == iRc)
    {
      iRc = task__handoff_parse_refs_into(pcCurRef, apcMerged, &u32MergedCnt);
    }
    if (DM_OK == iRc)
    {
      iRc = task__handoff_parse_refs_into(pcNewRefJson, apcMerged, &u32MergedCnt);
    }
    if (DM_OK == iRc)
    {
      iRc = task__handoff_ser_refs(apcMerged, u32MergedCnt, ppcFinalRefJsonOut);
    }
    task__handoff_free_arr(apcCur, u32CurCnt);
    task__handoff_free_arr(apcNew, u32NewCnt);
    task__handoff_free_arr(apcMerged, u32MergedCnt);
  }
  dm_free_tag(pcCurIntent);
  dm_free_tag(pcCurRef);
  return iRc;
}

/* ======================== T4-ISS-09: 6161 task.cancel ======================== */
typedef struct task_cancel_job
{
  int64 i64ID, i64ProjID, i64BatchID, i64ExpectedProjID, i64NowMs;
  char acLookupTaskUID[BF_TASK_UID_CAP], acExpectedProjUID[64];
  char *pcReason;
  bf__task_batch_accept_out_st stBatchAcc;
  bf_task_cancel_res_st stRes;
  bf_task_cancel_cb pfDone;
  void *pvUser;
} task_cancel_job_st;

static int task__cancel_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_cancel_job_st *pstJ = (task_cancel_job_st *)pvUser;
  bf_task_item_st stCur = {0};
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
    return iRc;
  iRc = task__resolve_ref_db(pstDb, pstJ->i64ID, pstJ->acLookupTaskUID, pstJ->acExpectedProjUID,
                             pstJ->i64ExpectedProjID, &pstJ->i64ID);
  if (DM_OK == iRc)
    iRc = task__read_one_db(pstDb, pstJ->i64ID, &stCur);
  if (DM_OK != iRc)
    return dm_db_rollback(pstDb), iRc;
  pstJ->i64ProjID = stCur.i64ProjID;
  pstJ->i64BatchID = stCur.i64BatchID;
  pstJ->stRes.i64ID = pstJ->i64ID;
  task__copy_str(pstJ->stRes.acTaskUID, sizeof(pstJ->stRes.acTaskUID), stCur.acTaskUID);
  if ((0 == strcmp(stCur.acStatus, "CANCELLED")) || (0 == strcmp(stCur.acStatus, "CANCELED")))
    return pstJ->stRes.bAlreadyCancelled = DM_TRUE, dm_db_commit(pstDb);
  if ((0 == strcmp(stCur.acStatus, "ACCEPTED")) || (0 == strcmp(stCur.acStatus, "DONE")))
    return dm_db_rollback(pstDb), BF_TASK_E_BAD_STATE;
  if (DM_OK != (iRc = dm_db_prep(pstDb,
                                 "UPDATE task_item SET status='CANCELLED', reject_reason=?1, "
                                 "updated_ms=?2 WHERE id=?3 AND status IN "
                                 "('TODO','DOING','REVIEW','BLOCKED');",
                                 &pstS)))
    return dm_db_rollback(pstDb), iRc;
  (void)dm_db_bind_text(pstS, 1, (NULL != pstJ->pcReason) ? pstJ->pcReason : "", -1);
  (void)dm_db_bind_int64(pstS, 2, pstJ->i64NowMs);
  (void)dm_db_bind_int64(pstS, 3, pstJ->i64ID);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  if ((DM_OK != iRc) || (1 != dm_db_changes(pstDb)))
    return dm_db_rollback(pstDb), (DM_OK != iRc) ? iRc : BF_TASK_E_BAD_STATE;
  if (DM_OK != (iRc = task__batch_advance_accept_db(pstDb, stCur.i64BatchID, pstJ->i64NowMs,
                                                    &pstJ->stBatchAcc)))
    return dm_db_rollback(pstDb), iRc;
  return pstJ->stRes.bBatchDone = pstJ->stBatchAcc.bDone, dm_db_commit(pstDb);
}

static void task__cancel_done(dm_in int iRc, dm_io void *pvUser)
{
  task_cancel_job_st *pstJ = (task_cancel_job_st *)pvUser;
  if ((DM_OK == iRc) && (DM_FALSE == pstJ->stRes.bAlreadyCancelled))
  {
    task__uid_cache_put(pstJ->i64ID, pstJ->stRes.acTaskUID);
    if ((DM_TRUE == pstJ->stRes.bBatchDone) && (pstJ->i64BatchID > 0))
    {
      int64 i64Wake = bf__task_resolve_wakeup_bot(pstJ->i64ProjID, pstJ->stBatchAcc.i64WakeupBotID);
      char acMsg[320], acCid[64];
      task__batch_timeout_disarm(pstJ->i64BatchID);
      if (i64Wake > 0)
      {
        (void)snprintf(acMsg, sizeof(acMsg),
                       "[并行批次 #%lld 完成][CANCELLED] 进度 %d/%d（含已取消子任务 #%lld）",
                       (long long)pstJ->i64BatchID, (int)pstJ->stBatchAcc.i32DoneCnt,
                       (int)pstJ->stBatchAcc.i32TotalCnt, (long long)pstJ->i64ID);
        (void)snprintf(acCid, sizeof(acCid), "batch_cancel_%lld_%lld", (long long)pstJ->i64BatchID,
                       (long long)pstJ->i64ID);
        bf__task_wake_bot_dm_ex(pstJ->i64ProjID, i64Wake, acMsg, acCid);
      }
      if (NULL != g_stTaskMgr.stHooks.pfOnBatchDone)
      {
        g_stTaskMgr.i64CurAcceptorBotID = i64Wake;
        g_stTaskMgr.stHooks.pfOnBatchDone(pstJ->i64BatchID, pstJ->i64ProjID, i64Wake, DM_FALSE,
                                          pstJ->stBatchAcc.i32DoneCnt, pstJ->stBatchAcc.i32TotalCnt,
                                          g_stTaskMgr.stHooks.pvUser);
        g_stTaskMgr.i64CurAcceptorBotID = 0;
      }
      if ('\0' != pstJ->stBatchAcc.acBatchUID[0])
        (void)sync_notify_change("task_batch", pstJ->stBatchAcc.acBatchUID, NULL);
      task__emit_event(BF_TASK__TOPIC_TASK, "task_batch_done", pstJ->i64BatchID, pstJ->i64ProjID);
    }
    (void)sync_notify_change("task", pstJ->stRes.acTaskUID, NULL);
    task__emit_event(BF_TASK__TOPIC_TASK, "task_cancelled", pstJ->i64ID, pstJ->i64ProjID);
  }
  if (NULL != pstJ->pfDone)
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  dm_free_tag(pstJ->pcReason);
  dm_free_tag(pstJ);
}

int bf_task_cancel_ex(dm_in const bf_task_ref_st *pstRef, dm_in const char *pcReason,
                      dm_in bf_task_cancel_cb pfDone, dm_io void *pvUser)
{
  task_cancel_job_st *pstJ = NULL;
  char *pcTrim = NULL;
  size_t uLen = 0u;
  int iRc = DM_OK;
  if ((DM_FALSE == task__ref_valid(pstRef)) || (NULL == pcReason))
    return DM_INVALID;
  if ((uLen = strlen(pcReason)) > BF_TASK_PAUSE_REASON_MAX)
    return DM_OVERFLOW;
  if (DM_FALSE == task__utf8_valid(pcReason, uLen))
    return DM_INVALID;
  if (NULL == (pcTrim = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO)))
    return DM_ALLOC;
  if (0u == task__trim_copy(pcTrim, uLen + 1u, pcReason))
    return dm_free_tag(pcTrim), DM_INVALID;
  if (NULL == (pstJ = (task_cancel_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO)))
    return dm_free_tag(pcTrim), DM_ALLOC;
  pstJ->i64ID = pstRef->i64TaskID, pstJ->i64ExpectedProjID = pstRef->i64ProjIDOpt;
  task__copy_str(pstJ->acLookupTaskUID, sizeof(pstJ->acLookupTaskUID), pstRef->pcTaskUID);
  task__copy_str(pstJ->acExpectedProjUID, sizeof(pstJ->acExpectedProjUID), pstRef->pcProjUIDOpt);
  pstJ->pcReason = pcTrim, pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone, pstJ->pvUser = pvUser;
  if (DM_OK != (iRc = dm_db_submit(task__cancel_db_job, task__cancel_done, pstJ)))
    dm_free_tag(pstJ->pcReason), dm_free_tag(pstJ);
  return iRc;
}
