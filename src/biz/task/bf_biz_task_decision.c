/**
 ******************************************************************************
 * @file    bf_biz_task_decision.c
 * @brief   B3 待定决策卡实现（联动 M4 sec_gate_pending、拍板与超时自动推荐收口）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.task"

#include "bf_biz_task_priv.h"

#include "../../svc/push/bf_svc_push.h"
#include "../../svc/sec/bf_svc_sec_ext.h"
#include "../../svc/sync/bf_svc_sync.h"

#include <stdio.h>
#include <string.h>

/* ======================== 待定决策卡 task_decision（联动 M4） ======================== */

static void task__pick_recommended_opt(dm_in const char *pcOptionsJson, dm_out char *pcOptOut,
                                       dm_in size_t uCap)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iErr = DM_OK;
  uint32 u32Idx = 0u;
  char acFirstKey[128];

  memset(acFirstKey, 0, sizeof(acFirstKey));
  task__copy_str(pcOptOut, uCap, "approve");
  if ((NULL == pcOptionsJson) || ('\0' == pcOptionsJson[0]))
  {
    return;
  }
  pstDoc = dm_json_read(pcOptionsJson, strlen(pcOptionsJson), BF_TASK_OPTS_JSON_CAP, &iErr);
  if (NULL == pstDoc)
  {
    return;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  for (u32Idx = 0u; u32Idx < 32u; u32Idx++)
  {
    char acPtrKey[48];
    char acPtrRec[48];
    const char *pcKey = NULL;

    (void)snprintf(acPtrKey, sizeof(acPtrKey), "/%u/key", (unsigned)u32Idx);
    (void)snprintf(acPtrRec, sizeof(acPtrRec), "/%u/recommended", (unsigned)u32Idx);
    pcKey = dm_json_str(pstRoot, acPtrKey, NULL);
    if (NULL == pcKey)
    {
      break;
    }
    if ((0u == u32Idx) && ('\0' != pcKey[0]))
    {
      task__copy_str(acFirstKey, sizeof(acFirstKey), pcKey);
    }
    if ((DM_TRUE == dm_json_bool(pstRoot, acPtrRec, DM_FALSE)) && ('\0' != pcKey[0]))
    {
      task__copy_str(pcOptOut, uCap, pcKey);
      dm_json_doc_free(pstDoc);
      return;
    }
  }
  dm_json_doc_free(pstDoc);
  if ('\0' != acFirstKey[0])
  {
    task__copy_str(pcOptOut, uCap, acFirstKey);
  }
}

typedef struct task_dec_create_job
{
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  char acDecisionUID[BF_TASK_UID_CAP];
  char acTitle[256];
  char acContext[2048];
  char acOptionsJson[BF_TASK_OPTS_JSON_CAP];
  bool_t bRequired;
  char acM4TodoID[65];
  int64 i64ExpireMs;
  int64 i64NowMs;
  bf_task_decision_create_res_st stRes;
  bf_task_decision_create_cb pfDone;
  void *pvUser;
} task_dec_create_job_st;

static int task__dec_create_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_dec_create_job_st *pstJ = (task_dec_create_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO task_decision("
      "decision_uid, proj_id, conv_id, bot_id, title, context_text, options_json, required, "
      "status, answer_opt, answer_note, m4_todo_id, expire_ms, created_ms, updated_ms) "
      "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, 'OPEN', '', '', ?9, ?10, ?11, ?11);",
      &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pstJ->acDecisionUID, -1);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ProjID);
  (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64ConvID);
  (void)dm_db_bind_int64(pstStmt, 4, pstJ->i64BotID);
  (void)dm_db_bind_text(pstStmt, 5, pstJ->acTitle, -1);
  (void)dm_db_bind_text(pstStmt, 6, pstJ->acContext, -1);
  (void)dm_db_bind_text(pstStmt, 7, pstJ->acOptionsJson, -1);
  (void)dm_db_bind_int(pstStmt, 8, (DM_TRUE == pstJ->bRequired) ? 1 : 0);
  (void)dm_db_bind_text(pstStmt, 9, pstJ->acM4TodoID, -1);
  (void)dm_db_bind_int64(pstStmt, 10, pstJ->i64ExpireMs);
  (void)dm_db_bind_int64(pstStmt, 11, pstJ->i64NowMs);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  pstJ->stRes.i64ID = dm_db_last_rowid(pstDb);
  task__copy_str(pstJ->stRes.acDecisionUID, sizeof(pstJ->stRes.acDecisionUID), pstJ->acDecisionUID);
  task__copy_str(pstJ->stRes.acM4TodoID, sizeof(pstJ->stRes.acM4TodoID), pstJ->acM4TodoID);
  pstJ->stRes.i64ExpireMs = pstJ->i64ExpireMs;
  return dm_db_commit(pstDb);
}

static char *task__dec_build_m4_opts_json(dm_in const char *pcDecisionUID,
                                          dm_in const char *pcContext,
                                          dm_in const char *pcOptionsJson)
{
  dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
  dm_json_mut_val_t *pstRoot = NULL;
  char *pcHead = NULL;
  size_t uHeadLen = 0u;
  const char *pcOpts =
      ((NULL != pcOptionsJson) && ('\0' != pcOptionsJson[0])) ? pcOptionsJson : "[]";
  size_t uOptsLen = strlen(pcOpts);
  char *pcOut = NULL;

  if (NULL == pstDoc)
  {
    return NULL;
  }
  pstRoot = dm_json_mut_obj(pstDoc);
  if (NULL != pstRoot)
  {
    dm_json_mut_set_root(pstDoc, pstRoot);
    (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "decision_uid",
                                  (NULL != pcDecisionUID) ? pcDecisionUID : "");
    (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "context", (NULL != pcContext) ? pcContext : "");
    pcHead = dm_json_write(pstDoc, &uHeadLen);
  }
  dm_json_mut_free(pstDoc);
  if ((NULL == pcHead) || (uHeadLen < 2u) || ('}' != pcHead[uHeadLen - 1u]))
  {
    if (NULL != pcHead)
    {
      dm_json_free(pcHead);
    }
    return NULL;
  }
  pcOut = (char *)dm_malloc_tag(uHeadLen + uOptsLen + 16u, DM_MEM_TAG_SCENARIO);
  if (NULL != pcOut)
  {
    size_t uPos = uHeadLen - 1u;
    memcpy(pcOut, pcHead, uPos);
    memcpy(pcOut + uPos, ",\"options\":", 11u);
    uPos += 11u;
    memcpy(pcOut + uPos, pcOpts, uOptsLen);
    uPos += uOptsLen;
    pcOut[uPos++] = '}';
    pcOut[uPos] = '\0';
  }
  dm_json_free(pcHead);
  return pcOut;
}

static void task__dec_presence_enter_waiting(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                             dm_in const char *pcDecisionUID)
{
  bf_push_presence_set_st stPres;

  if (i64BotID <= 0)
  {
    return;
  }
  memset(&stPres, 0, sizeof(stPres));
  stPres.i64BotID = i64BotID;
  stPres.eState = BF_BOT_ST_WAITING_USER;
  stPres.i64ActiveConvID = i64ConvID;
  stPres.pcWaitKind = "decision";
  stPres.pcWaitRefID = pcDecisionUID;
  (void)push_presence_set(&stPres);
}

static void task__dec_presence_leave_waiting(dm_in int64 i64BotID, dm_in const char *pcDecisionUID)
{
  bf_push_presence_st stCur;
  bf_push_presence_set_st stNext;

  if (i64BotID <= 0)
  {
    return;
  }
  memset(&stCur, 0, sizeof(stCur));
  if (DM_OK != push_presence_get(i64BotID, &stCur))
  {
    return;
  }
  if (BF_BOT_ST_WAITING_USER != stCur.eState)
  {
    return;
  }
  if (('\0' != stCur.acWaitRefID[0]) && (NULL != pcDecisionUID) && ('\0' != pcDecisionUID[0]) &&
      (0 != strcmp(stCur.acWaitRefID, pcDecisionUID)))
  {
    return;
  }
  memset(&stNext, 0, sizeof(stNext));
  stNext.i64BotID = i64BotID;
  if (stCur.i64ActiveTurnID > 0)
  {
    stNext.eState = BF_BOT_ST_THINKING;
    stNext.i64ActiveTurnID = stCur.i64ActiveTurnID;
    stNext.i64ActiveConvID = stCur.i64ActiveConvID;
  }
  else
  {
    stNext.eState = BF_BOT_ST_IDLE;
  }
  (void)push_presence_set(&stNext);
}

static void task__dec_emit_created_event(dm_in const task_dec_create_job_st *pstJ)
{
  dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
  dm_json_mut_val_t *pstRoot = NULL;
  char *pcJson = NULL;
  size_t uLen = 0u;

  if (NULL == pstDoc)
  {
    task__emit_event(BF_TASK__TOPIC_TASK, "decision_created", pstJ->stRes.i64ID, pstJ->i64ProjID);
    return;
  }
  pstRoot = dm_json_mut_obj(pstDoc);
  if (NULL != pstRoot)
  {
    dm_json_mut_set_root(pstDoc, pstRoot);
    (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "event", "decision_created");
    (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "id", pstJ->stRes.i64ID);
    (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "decision_uid", pstJ->stRes.acDecisionUID);
    (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "proj_id", pstJ->i64ProjID);
    (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "conv_id", pstJ->i64ConvID);
    (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "bot_id", pstJ->i64BotID);
    (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "m4_todo_id", pstJ->stRes.acM4TodoID);
    (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "title", pstJ->acTitle);
    (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "context_text", pstJ->acContext);
    (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "options_json", pstJ->acOptionsJson);
    (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "status", "OPEN");
    pcJson = dm_json_write(pstDoc, &uLen);
  }
  dm_json_mut_free(pstDoc);
  if ((NULL != pcJson) && (uLen > 0u))
  {
    (void)push_emit(BF_TASK__TOPIC_TASK, "decision_created", pcJson, (uint32)uLen);
    dm_json_free(pcJson);
  }
  else
  {
    if (NULL != pcJson)
    {
      dm_json_free(pcJson);
    }
    task__emit_event(BF_TASK__TOPIC_TASK, "decision_created", pstJ->stRes.i64ID, pstJ->i64ProjID);
  }
}

static void task__dec_lookup_one_uid_db(dm_in dm_db_st *pstDb, dm_in const char *pcTable,
                                        dm_in const char *pcSql, dm_in int64 i64ID,
                                        dm_out char *pcOut, dm_in size_t uCap)
{
  dm_stmt_st *pstS = NULL;
  bool_t bExists = DM_FALSE;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  pcOut[0] = '\0';
  if ((NULL == pstDb) || (i64ID <= 0))
  {
    return;
  }
  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1;", &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcTable, -1);
    bExists = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if ((DM_TRUE == bExists) && (DM_OK == dm_db_prep(pstDb, pcSql, &pstS)))
  {
    (void)dm_db_bind_int64(pstS, 1, i64ID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      task__copy_str(pcOut, uCap, dm_db_col_text(pstS, 0));
    }
    dm_db_finalize(pstS);
  }
}

static void task__dec_emit_todo_event(dm_in const char *pcEvent, dm_in const char *pcTodoID,
                                      dm_in const char *pcDecisionUID, dm_in int64 i64ProjID,
                                      dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                      dm_in const char *pcTitle, dm_in const char *pcStatus)
{
  dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
  char *pcJson = NULL;
  size_t uLen = 0u;

  if (NULL != pstDoc)
  {
    dm_json_mut_val_t *pstRoot = dm_json_mut_obj(pstDoc);
    if (NULL != pstRoot)
    {
      dm_json_mut_set_root(pstDoc, pstRoot);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "event",
                                    (NULL != pcEvent) ? pcEvent : "decision_todo_open");
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "decision_uid",
                                    (NULL != pcDecisionUID) ? pcDecisionUID : "");
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "todo_id", (NULL != pcTodoID) ? pcTodoID : "");
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "kind", "decision");
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "status",
                                    (NULL != pcStatus) ? pcStatus : "pending");
      (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "proj_id", i64ProjID);
      (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "conv_id", i64ConvID);
      (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "bot_id", i64BotID);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "title", (NULL != pcTitle) ? pcTitle : "");
      pcJson = dm_json_write(pstDoc, &uLen);
    }
    dm_json_mut_free(pstDoc);
  }
  if ((NULL != pcJson) && (uLen > 0u))
  {
    (void)push_emit(BF_TASK__TOPIC_TODO, (NULL != pcEvent) ? pcEvent : "decision_todo_open", pcJson,
                    (uint32)uLen);
    dm_json_free(pcJson);
    return;
  }
  if (NULL != pcJson)
  {
    dm_json_free(pcJson);
  }
}

static void task__dec_create_done(dm_in int iRc, dm_io void *pvUser)
{
  task_dec_create_job_st *pstJ = (task_dec_create_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    if (pstJ->i64ExpireMs > 0)
    {
      task__dec_timeout_arm(pstJ->stRes.i64ID, pstJ->i64ExpireMs);
    }
    task__dec_presence_enter_waiting(pstJ->i64BotID, pstJ->i64ConvID, pstJ->stRes.acDecisionUID);
    (void)sync_notify_change("task_decision", pstJ->stRes.acDecisionUID, NULL);
    task__dec_emit_created_event(pstJ);
    task__dec_emit_todo_event("decision_todo_open", pstJ->stRes.acM4TodoID,
                              pstJ->stRes.acDecisionUID, pstJ->i64ProjID, pstJ->i64ConvID,
                              pstJ->i64BotID, pstJ->acTitle, "pending");
  }
  else if ('\0' != pstJ->acM4TodoID[0])
  {
    (void)gate_todo_cancel(pstJ->acM4TodoID, "decision_create_failed");
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_task_decision_create(dm_in const bf_task_decision_create_req_st *pstReq,
                            dm_in bf_task_decision_create_cb pfDone, dm_io void *pvUser)
{
  task_dec_create_job_st *pstJ = NULL;
  char acTitle[256];
  size_t uLen = 0u;
  const char *pcOpts = BF_TASK_DEFAULT_DECISION_OPTS;
  bf_sec_todo_req_st stTodoReq;
  int iRc = DM_OK;

  if ((NULL == pstReq) || (pstReq->i64ProjID <= 0) || (NULL == pstReq->pcTitle))
  {
    return DM_INVALID;
  }
  uLen = task__trim_copy(acTitle, sizeof(acTitle), pstReq->pcTitle);
  if ((0u == uLen) || (uLen > BF_TASK_TITLE_MAX))
  {
    return DM_INVALID;
  }
  if ((NULL != pstReq->pcOptionsJson) && ('\0' != pstReq->pcOptionsJson[0]) &&
      (0 != strcmp(pstReq->pcOptionsJson, "[]")))
  {
    int iJsonErr = DM_OK;
    dm_json_doc_t *pstDoc = dm_json_read(pstReq->pcOptionsJson, strlen(pstReq->pcOptionsJson),
                                         BF_TASK_OPTS_JSON_CAP, &iJsonErr);
    if (NULL == pstDoc)
    {
      return (DM_OVERFLOW == iJsonErr) ? DM_OVERFLOW : DM_INVALID;
    }
    dm_json_doc_free(pstDoc);
    pcOpts = pstReq->pcOptionsJson;
  }

  pstJ = (task_dec_create_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = pstReq->i64ProjID;
  pstJ->i64ConvID = pstReq->i64ConvID;
  pstJ->i64BotID = pstReq->i64BotID;
  task__gen_uid("dec", pstJ->acDecisionUID, sizeof(pstJ->acDecisionUID));
  task__copy_str(pstJ->acTitle, sizeof(pstJ->acTitle), acTitle);
  task__copy_str(pstJ->acContext, sizeof(pstJ->acContext), pstReq->pcContextText);
  task__copy_str(pstJ->acOptionsJson, sizeof(pstJ->acOptionsJson), pcOpts);
  pstJ->bRequired = pstReq->bRequired;
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->i64ExpireMs =
      (pstReq->u32ExpireSec > 0u) ? (pstJ->i64NowMs + ((int64)pstReq->u32ExpireSec * 1000LL)) : 0;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  /* 同步登记 M4 sec_gate_pending（kind = BF_SEC_TODO_TASK_DECISION = 6） */
  {
    char *pcM4Opts =
        task__dec_build_m4_opts_json(pstJ->acDecisionUID, pstJ->acContext, pstJ->acOptionsJson);
    memset(&stTodoReq, 0, sizeof(stTodoReq));
    stTodoReq.eKind = BF_SEC_TODO_TASK_DECISION;
    stTodoReq.i64ProjID = pstReq->i64ProjID;
    stTodoReq.i64ConvID = pstReq->i64ConvID;
    stTodoReq.i64BotID = pstReq->i64BotID;
    stTodoReq.pcTitle = pstJ->acTitle;
    stTodoReq.pcScopePattern = pstJ->acDecisionUID;
    stTodoReq.pcOptionsJson = (NULL != pcM4Opts) ? pcM4Opts : pstJ->acOptionsJson;
    stTodoReq.pcOriginDeviceID = "local";
    (void)gate_todo_open(&stTodoReq, pstJ->acM4TodoID, sizeof(pstJ->acM4TodoID));
    if (NULL != pcM4Opts)
    {
      dm_free_tag(pcM4Opts);
    }
  }

  iRc = dm_db_submit(task__dec_create_db_job, task__dec_create_done, pstJ);
  if (DM_OK != iRc)
  {
    if ('\0' != pstJ->acM4TodoID[0])
    {
      (void)gate_todo_cancel(pstJ->acM4TodoID, "submit_failed");
    }
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct task_dec_answer_job
{
  int64 i64DecisionID;
  bool_t bFromM4;
  char acLookupTodoID[65];
  char acLookupDecUID[BF_TASK_UID_CAP];
  char acAnswerOpt[128];
  char *pcAnswerNote;
  int64 i64NowMs;
  /* DB 读出供后置关闭 M4 与通知 */
  char acDecisionUID[BF_TASK_UID_CAP];
  char acM4TodoID[65];
  char acTitle[256];
  char acProjUID[64];
  char acConvUID[64];
  char acBotUID[64];
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  bf_task_op_cb pfDone;
  void *pvUser;
} task_dec_answer_job_st;

static void task__dec_answer_job_free(dm_io task_dec_answer_job_st *pstJ)
{
  if (NULL == pstJ)
  {
    return;
  }
  if (NULL != pstJ->pcAnswerNote)
  {
    dm_free_tag(pstJ->pcAnswerNote);
    pstJ->pcAnswerNote = NULL;
  }
  dm_free_tag(pstJ);
}

static int task__dec_answer_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_dec_answer_job_st *pstJ = (task_dec_answer_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  char acSt[16];
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  memset(acSt, 0, sizeof(acSt));
  if (pstJ->i64DecisionID > 0)
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT id, decision_uid, proj_id, conv_id, bot_id, status, m4_todo_id, title "
                     "FROM task_decision WHERE id=?1;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64DecisionID);
    }
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT id, decision_uid, proj_id, conv_id, bot_id, status, m4_todo_id, title "
                     "FROM task_decision "
                     "WHERE (?1 != '' AND m4_todo_id=?1) OR (?2 != '' AND decision_uid=?2) "
                     "ORDER BY id DESC LIMIT 1;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acLookupTodoID, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->acLookupDecUID, -1);
    }
  }
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    pstJ->i64DecisionID = dm_db_col_int64(pstStmt, 0);
    task__copy_str(pstJ->acDecisionUID, sizeof(pstJ->acDecisionUID), dm_db_col_text(pstStmt, 1));
    pstJ->i64ProjID = dm_db_col_int64(pstStmt, 2);
    pstJ->i64ConvID = dm_db_col_int64(pstStmt, 3);
    pstJ->i64BotID = dm_db_col_int64(pstStmt, 4);
    task__copy_str(acSt, sizeof(acSt), dm_db_col_text(pstStmt, 5));
    task__copy_str(pstJ->acM4TodoID, sizeof(pstJ->acM4TodoID), dm_db_col_text(pstStmt, 6));
    task__copy_str(pstJ->acTitle, sizeof(pstJ->acTitle), dm_db_col_text(pstStmt, 7));
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_DB_ROW != iRc)
  {
    dm_db_rollback(pstDb);
    return (DM_OK == iRc) ? BF_TASK_E_NOT_FOUND : iRc;
  }
  if (0 != strcmp(acSt, "OPEN"))
  {
    dm_db_rollback(pstDb);
    return BF_TASK_E_DECISION_CLOSED;
  }

  iRc = dm_db_prep(
      pstDb,
      "UPDATE task_decision SET status='ANSWERED', answer_opt=?1, answer_note=?2, updated_ms=?3 "
      "WHERE decision_uid=?4 AND status='OPEN';",
      &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pstJ->acAnswerOpt, -1);
  (void)dm_db_bind_text(pstStmt, 2, (NULL != pstJ->pcAnswerNote) ? pstJ->pcAnswerNote : "", -1);
  (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64NowMs);
  (void)dm_db_bind_text(pstStmt, 4, pstJ->acDecisionUID, -1);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if ((DM_OK != iRc) || (1 != dm_db_changes(pstDb)))
  {
    dm_db_rollback(pstDb);
    return (DM_OK != iRc) ? iRc : BF_TASK_E_DECISION_CLOSED;
  }
  task__dec_lookup_one_uid_db(pstDb, "chat_proj", "SELECT proj_uid FROM chat_proj WHERE id=?1;",
                              pstJ->i64ProjID, pstJ->acProjUID, sizeof(pstJ->acProjUID));
  task__dec_lookup_one_uid_db(pstDb, "chat_conv", "SELECT conv_uid FROM chat_conv WHERE id=?1;",
                              pstJ->i64ConvID, pstJ->acConvUID, sizeof(pstJ->acConvUID));
  task__dec_lookup_one_uid_db(pstDb, "chat_bot", "SELECT bot_uid FROM chat_bot WHERE id=?1;",
                              pstJ->i64BotID, pstJ->acBotUID, sizeof(pstJ->acBotUID));
  return dm_db_commit(pstDb);
}

static void task__dec_emit_answered_event(dm_in const task_dec_answer_job_st *pstJ)
{
  dm_json_mut_doc_t *pstEvDoc = dm_json_mut_new(DM_FALSE);
  char *pcEvJson = NULL;
  size_t uEvLen = 0u;
  const char *pcNote = (NULL != pstJ->pcAnswerNote) ? pstJ->pcAnswerNote : "";

  if (NULL != pstEvDoc)
  {
    dm_json_mut_val_t *pstEvRoot = dm_json_mut_obj(pstEvDoc);
    if (NULL != pstEvRoot)
    {
      dm_json_mut_set_root(pstEvDoc, pstEvRoot);
      (void)dm_json_mut_obj_add_str(pstEvDoc, pstEvRoot, "event", "decision_answered");
      (void)dm_json_mut_obj_add_int(pstEvDoc, pstEvRoot, "id", pstJ->i64DecisionID);
      (void)dm_json_mut_obj_add_str(pstEvDoc, pstEvRoot, "decision_uid", pstJ->acDecisionUID);
      (void)dm_json_mut_obj_add_int(pstEvDoc, pstEvRoot, "proj_id", pstJ->i64ProjID);
      (void)dm_json_mut_obj_add_int(pstEvDoc, pstEvRoot, "conv_id", pstJ->i64ConvID);
      (void)dm_json_mut_obj_add_int(pstEvDoc, pstEvRoot, "bot_id", pstJ->i64BotID);
      if ('\0' != pstJ->acProjUID[0])
      {
        (void)dm_json_mut_obj_add_str(pstEvDoc, pstEvRoot, "proj_uid", pstJ->acProjUID);
      }
      if ('\0' != pstJ->acConvUID[0])
      {
        (void)dm_json_mut_obj_add_str(pstEvDoc, pstEvRoot, "conv_uid", pstJ->acConvUID);
      }
      if ('\0' != pstJ->acBotUID[0])
      {
        (void)dm_json_mut_obj_add_str(pstEvDoc, pstEvRoot, "bot_uid", pstJ->acBotUID);
      }
      (void)dm_json_mut_obj_add_str(pstEvDoc, pstEvRoot, "m4_todo_id", pstJ->acM4TodoID);
      (void)dm_json_mut_obj_add_str(pstEvDoc, pstEvRoot, "answer_opt", pstJ->acAnswerOpt);
      (void)dm_json_mut_obj_add_str(pstEvDoc, pstEvRoot, "answer_note", pcNote);
      (void)dm_json_mut_obj_add_str(pstEvDoc, pstEvRoot, "status", "ANSWERED");
      pcEvJson = dm_json_write(pstEvDoc, &uEvLen);
    }
    dm_json_mut_free(pstEvDoc);
  }
  if ((NULL != pcEvJson) && (uEvLen > 0u))
  {
    (void)push_emit(BF_TASK__TOPIC_TASK, "decision_answered", pcEvJson, (uint32)uEvLen);
    dm_json_free(pcEvJson);
    return;
  }
  if (NULL != pcEvJson)
  {
    dm_json_free(pcEvJson);
  }
  task__emit_event(BF_TASK__TOPIC_TASK, "decision_answered", pstJ->i64DecisionID, pstJ->i64ProjID);
}

static void task__dec_answer_done(dm_in int iRc, dm_io void *pvUser)
{
  task_dec_answer_job_st *pstJ = (task_dec_answer_job_st *)pvUser;
  const char *pcNote = (NULL != pstJ->pcAnswerNote) ? pstJ->pcAnswerNote : "";

  if (DM_OK == iRc)
  {
    task__dec_timeout_disarm(pstJ->i64DecisionID);
    if ((DM_FALSE == pstJ->bFromM4) && ('\0' != pstJ->acM4TodoID[0]))
    {
      bf_sec_todo_cas_ans_st stAns;
      dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
      char *pcAnsJson = NULL;
      int iCasRc = DM_OK;

      memset(&stAns, 0, sizeof(stAns));
      if (NULL != pstDoc)
      {
        dm_json_mut_val_t *pstRoot = dm_json_mut_obj(pstDoc);
        if (NULL != pstRoot)
        {
          dm_json_mut_set_root(pstDoc, pstRoot);
          (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "answer_opt", pstJ->acAnswerOpt);
          pcAnsJson = dm_json_write(pstDoc, NULL);
        }
        dm_json_mut_free(pstDoc);
      }
      stAns.pcTodoID = pstJ->acM4TodoID;
      stAns.pcAction = "allow_once";
      stAns.pcAnswerJson = (NULL != pcAnsJson) ? pcAnsJson : "{}";
      stAns.pcNote = pcNote;
      stAns.bIsHuman = DM_TRUE;
      iCasRc = gate_todo_answer_cas(&stAns);
      if (BF_SEC_E_TODO_GONE == iCasRc)
      {
        (void)gate_todo_answer_cas_async(&stAns, NULL, NULL);
      }
      if (NULL != pcAnsJson)
      {
        dm_json_free(pcAnsJson);
      }
    }
    if (NULL != g_stTaskMgr.stHooks.pfOnDecisionResolved)
    {
      g_stTaskMgr.stHooks.pfOnDecisionResolved(pstJ->i64DecisionID, pstJ->i64ProjID,
                                               pstJ->i64ConvID, pstJ->i64BotID, pstJ->acAnswerOpt,
                                               pcNote, DM_FALSE, g_stTaskMgr.stHooks.pvUser);
    }
    task__dec_presence_leave_waiting(pstJ->i64BotID, pstJ->acDecisionUID);
    (void)sync_notify_change("task_decision", pstJ->acDecisionUID, NULL);
    task__dec_emit_answered_event(pstJ);
    task__dec_emit_todo_event("decision_todo_closed", pstJ->acM4TodoID, pstJ->acDecisionUID,
                              pstJ->i64ProjID, pstJ->i64ConvID, pstJ->i64BotID, pstJ->acTitle,
                              "answered");
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  task__dec_answer_job_free(pstJ);
}

int bf_task_decision_answer(dm_in const char *pcDecisionUID, dm_in const char *pcAnswerOpt,
                            dm_in const char *pcAnswerNote, dm_in bf_task_op_cb pfDone,
                            dm_io void *pvUser)
{
  task_dec_answer_job_st *pstJ = NULL;
  char acUid[BF_TASK_UID_CAP];
  char acOpt[128];
  size_t uNoteLen = 0u;
  int iRc = DM_OK;

  if ((NULL == pcDecisionUID) || (0u == task__trim_copy(acUid, sizeof(acUid), pcDecisionUID)) ||
      (NULL == pcAnswerOpt) || (0u == task__trim_copy(acOpt, sizeof(acOpt), pcAnswerOpt)))
  {
    return DM_INVALID;
  }
  if (NULL != pcAnswerNote)
  {
    uNoteLen = strlen(pcAnswerNote);
    if (uNoteLen > BF_TASK_SHORT_NOTE_MAX_BYTES)
    {
      return DM_OVERFLOW;
    }
    if (DM_FALSE == task__utf8_valid(pcAnswerNote, uNoteLen))
    {
      return DM_INVALID;
    }
  }

  pstJ = (task_dec_answer_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64DecisionID = 0;
  task__copy_str(pstJ->acLookupDecUID, sizeof(pstJ->acLookupDecUID), acUid);
  task__copy_str(pstJ->acAnswerOpt, sizeof(pstJ->acAnswerOpt), acOpt);
  if (uNoteLen > 0u)
  {
    pstJ->pcAnswerNote = (char *)dm_malloc_tag(uNoteLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL == pstJ->pcAnswerNote)
    {
      task__dec_answer_job_free(pstJ);
      return DM_ALLOC;
    }
    memcpy(pstJ->pcAnswerNote, pcAnswerNote, uNoteLen);
    pstJ->pcAnswerNote[uNoteLen] = '\0';
  }
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(task__dec_answer_db_job, task__dec_answer_done, pstJ);
  if (DM_OK != iRc)
  {
    task__dec_answer_job_free(pstJ);
  }
  return iRc;
}

int bf_task_decision_answer_from_m4(dm_in int64 i64DecisionIDOpt, dm_in const char *pcTodoIDOpt,
                                    dm_in const char *pcDecisionUIDOpt,
                                    dm_in const char *pcAnswerOpt, dm_in const char *pcAnswerNote,
                                    dm_in bf_task_op_cb pfDone, dm_io void *pvUser)
{
  task_dec_answer_job_st *pstJ = NULL;
  char acOpt[128];
  const char *pcSafeNote = (NULL != pcAnswerNote) ? pcAnswerNote : "";
  size_t uNoteLen = strlen(pcSafeNote);
  int iRc = DM_OK;

  if ((i64DecisionIDOpt <= 0) && ((NULL == pcTodoIDOpt) || ('\0' == pcTodoIDOpt[0])) &&
      ((NULL == pcDecisionUIDOpt) || ('\0' == pcDecisionUIDOpt[0])))
  {
    return DM_INVALID;
  }
  if ((NULL == pcAnswerOpt) || (0u == task__trim_copy(acOpt, sizeof(acOpt), pcAnswerOpt)))
  {
    task__copy_str(acOpt, sizeof(acOpt), "approve");
  }
  if ((uNoteLen > BF_TASK_SHORT_NOTE_MAX_BYTES) ||
      (DM_FALSE == task__utf8_valid(pcSafeNote, uNoteLen)))
  {
    pcSafeNote = "";
    uNoteLen = 0u;
  }
  pstJ = (task_dec_answer_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64DecisionID = i64DecisionIDOpt;
  pstJ->bFromM4 = DM_TRUE;
  task__copy_str(pstJ->acLookupTodoID, sizeof(pstJ->acLookupTodoID), pcTodoIDOpt);
  task__copy_str(pstJ->acLookupDecUID, sizeof(pstJ->acLookupDecUID), pcDecisionUIDOpt);
  task__copy_str(pstJ->acAnswerOpt, sizeof(pstJ->acAnswerOpt), acOpt);
  if (uNoteLen > 0u)
  {
    pstJ->pcAnswerNote = (char *)dm_malloc_tag(uNoteLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL == pstJ->pcAnswerNote)
    {
      task__dec_answer_job_free(pstJ);
      return DM_ALLOC;
    }
    memcpy(pstJ->pcAnswerNote, pcSafeNote, uNoteLen);
    pstJ->pcAnswerNote[uNoteLen] = '\0';
  }
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(task__dec_answer_db_job, task__dec_answer_done, pstJ);
  if (DM_OK != iRc)
  {
    task__dec_answer_job_free(pstJ);
  }
  return iRc;
}

typedef struct task_dec_list_job
{
  int64 i64ProjID;
  char acStatus[16];
  bf_task_decision_list_res_st stRes;
  bf_task_decision_list_cb pfDone;
  void *pvUser;
} task_dec_list_job_st;

static int task__dec_list_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_dec_list_job_st *pstJ = (task_dec_list_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cap = 16u;
  int iRc = dm_db_prep(
      pstDb,
      "SELECT id, decision_uid, proj_id, conv_id, bot_id, title, context_text, options_json, "
      "required, status, answer_opt, answer_note, m4_todo_id, expire_ms, created_ms, updated_ms "
      "FROM task_decision WHERE (?1 = 0 OR proj_id = ?1) AND (?2 = '' OR status = ?2) "
      "ORDER BY id DESC;",
      &pstStmt);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
  (void)dm_db_bind_text(pstStmt, 2, pstJ->acStatus, -1);

  pstJ->stRes.pstItems = (bf_task_decision_st *)dm_calloc_tag(u32Cap, sizeof(bf_task_decision_st),
                                                              DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->stRes.pstItems)
  {
    dm_db_finalize(pstStmt);
    return DM_ALLOC;
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstStmt)))
  {
    bf_task_decision_st *pstD = NULL;
    if (pstJ->stRes.u32Count >= u32Cap)
    {
      uint32 u32NewCap = u32Cap * 2u;
      bf_task_decision_st *pstNew = (bf_task_decision_st *)dm_realloc_tag(
          pstJ->stRes.pstItems, (size_t)u32NewCap * sizeof(bf_task_decision_st));
      if (NULL == pstNew)
      {
        dm_db_finalize(pstStmt);
        return DM_ALLOC;
      }
      pstJ->stRes.pstItems = pstNew;
      u32Cap = u32NewCap;
    }
    pstD = &pstJ->stRes.pstItems[pstJ->stRes.u32Count++];
    memset(pstD, 0, sizeof(*pstD));
    pstD->i64ID = dm_db_col_int64(pstStmt, 0);
    task__copy_str(pstD->acDecisionUID, sizeof(pstD->acDecisionUID), dm_db_col_text(pstStmt, 1));
    pstD->i64ProjID = dm_db_col_int64(pstStmt, 2);
    pstD->i64ConvID = dm_db_col_int64(pstStmt, 3);
    pstD->i64BotID = dm_db_col_int64(pstStmt, 4);
    task__copy_str(pstD->acTitle, sizeof(pstD->acTitle), dm_db_col_text(pstStmt, 5));
    task__copy_str(pstD->acContextText, sizeof(pstD->acContextText), dm_db_col_text(pstStmt, 6));
    task__copy_str(pstD->acOptionsJson, sizeof(pstD->acOptionsJson), dm_db_col_text(pstStmt, 7));
    pstD->bRequired = (0 != dm_db_col_int(pstStmt, 8)) ? DM_TRUE : DM_FALSE;
    task__copy_str(pstD->acStatus, sizeof(pstD->acStatus), dm_db_col_text(pstStmt, 9));
    task__copy_str(pstD->acAnswerOpt, sizeof(pstD->acAnswerOpt), dm_db_col_text(pstStmt, 10));
    task__copy_str(pstD->acAnswerNote, sizeof(pstD->acAnswerNote), dm_db_col_text(pstStmt, 11));
    task__copy_str(pstD->acM4TodoID, sizeof(pstD->acM4TodoID), dm_db_col_text(pstStmt, 12));
    pstD->i64ExpireMs = dm_db_col_int64(pstStmt, 13);
    pstD->i64CreatedMs = dm_db_col_int64(pstStmt, 14);
    pstD->i64UpdatedMs = dm_db_col_int64(pstStmt, 15);
  }
  dm_db_finalize(pstStmt);
  return (DM_OK == iRc) ? DM_OK : iRc;
}

static void task__dec_list_done(dm_in int iRc, dm_io void *pvUser)
{
  task_dec_list_job_st *pstJ = (task_dec_list_job_st *)pvUser;

  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  if (NULL != pstJ->stRes.pstItems)
  {
    dm_free_tag(pstJ->stRes.pstItems);
  }
  dm_free_tag(pstJ);
}

int bf_task_decision_list(dm_in int64 i64ProjID, dm_in const char *pcStatus,
                          dm_in bf_task_decision_list_cb pfDone, dm_io void *pvUser)
{
  task_dec_list_job_st *pstJ = NULL;
  int iRc = DM_OK;

  pstJ = (task_dec_list_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  task__copy_str(pstJ->acStatus, sizeof(pstJ->acStatus), pcStatus);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(task__dec_list_db_job, task__dec_list_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct task_dec_exp_item
{
  int64 i64ID;
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  char acDecisionUID[BF_TASK_UID_CAP];
  char acM4TodoID[65];
  char acProjUID[64];
  char acConvUID[64];
  char acBotUID[64];
  char acTitle[256];
  char acPickedOpt[128];
} task_dec_exp_item_st;

static void task__dec_emit_resolved_event(dm_in const char *pcEvent, dm_in const char *pcStatus,
                                          dm_in const task_dec_exp_item_st *pstIt)
{
  dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
  char *pcJson = NULL;
  size_t uLen = 0u;
  const char *pcEv = (NULL != pcEvent) ? pcEvent : "decision_expired";

  if (NULL != pstDoc)
  {
    dm_json_mut_val_t *pstRoot = dm_json_mut_obj(pstDoc);
    if (NULL != pstRoot)
    {
      dm_json_mut_set_root(pstDoc, pstRoot);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "event", pcEv);
      (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "id", pstIt->i64ID);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "decision_uid", pstIt->acDecisionUID);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "m4_todo_id", pstIt->acM4TodoID);
      (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "proj_id", pstIt->i64ProjID);
      (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "conv_id", pstIt->i64ConvID);
      (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "bot_id", pstIt->i64BotID);
      if ('\0' != pstIt->acProjUID[0])
      {
        (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "proj_uid", pstIt->acProjUID);
      }
      if ('\0' != pstIt->acConvUID[0])
      {
        (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "conv_uid", pstIt->acConvUID);
      }
      if ('\0' != pstIt->acBotUID[0])
      {
        (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "bot_uid", pstIt->acBotUID);
      }
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "answer_opt", pstIt->acPickedOpt);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "status",
                                    (NULL != pcStatus) ? pcStatus : "EXPIRED");
      pcJson = dm_json_write(pstDoc, &uLen);
    }
    dm_json_mut_free(pstDoc);
  }
  if ((NULL != pcJson) && (uLen > 0u))
  {
    (void)push_emit(BF_TASK__TOPIC_TASK, pcEv, pcJson, (uint32)uLen);
    dm_json_free(pcJson);
    return;
  }
  if (NULL != pcJson)
  {
    dm_json_free(pcJson);
  }
  task__emit_event(BF_TASK__TOPIC_TASK, pcEv, pstIt->i64ID, pstIt->i64ProjID);
}

typedef struct task_dec_sweep_job
{
  int64 i64NowMs;
  uint32 u32Count;
  task_dec_exp_item_st astItems[32];
  bf_task_op_cb pfDone;
  void *pvUser;
} task_dec_sweep_job_st;

static int task__dec_sweep_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_dec_sweep_job_st *pstJ = (task_dec_sweep_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32I = 0u;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(
      pstDb,
      "SELECT id, decision_uid, proj_id, conv_id, bot_id, options_json, m4_todo_id, title "
      "FROM task_decision WHERE status='OPEN' AND expire_ms > 0 AND expire_ms <= ?1 "
      "ORDER BY id ASC LIMIT 32;",
      &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64NowMs);
  while ((pstJ->u32Count < 32u) && (DM_DB_ROW == (iRc = dm_db_step(pstStmt))))
  {
    task_dec_exp_item_st *pstIt = &pstJ->astItems[pstJ->u32Count++];
    pstIt->i64ID = dm_db_col_int64(pstStmt, 0);
    task__copy_str(pstIt->acDecisionUID, sizeof(pstIt->acDecisionUID), dm_db_col_text(pstStmt, 1));
    pstIt->i64ProjID = dm_db_col_int64(pstStmt, 2);
    pstIt->i64ConvID = dm_db_col_int64(pstStmt, 3);
    pstIt->i64BotID = dm_db_col_int64(pstStmt, 4);
    task__pick_recommended_opt(dm_db_col_text(pstStmt, 5), pstIt->acPickedOpt,
                               sizeof(pstIt->acPickedOpt));
    task__copy_str(pstIt->acM4TodoID, sizeof(pstIt->acM4TodoID), dm_db_col_text(pstStmt, 6));
    task__copy_str(pstIt->acTitle, sizeof(pstIt->acTitle), dm_db_col_text(pstStmt, 7));
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_DB_ROW == iRc)
  {
    iRc = DM_OK;
  }
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }

  for (u32I = 0u; (DM_OK == iRc) && (u32I < pstJ->u32Count); u32I++)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE task_decision SET status='EXPIRED', answer_opt=?1, updated_ms=?2 "
                     "WHERE id=?3 AND status='OPEN';",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->astItems[u32I].acPickedOpt, -1);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64NowMs);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->astItems[u32I].i64ID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
    if (DM_OK == iRc)
    {
      task__dec_lookup_one_uid_db(pstDb, "chat_proj", "SELECT proj_uid FROM chat_proj WHERE id=?1;",
                                  pstJ->astItems[u32I].i64ProjID, pstJ->astItems[u32I].acProjUID,
                                  sizeof(pstJ->astItems[u32I].acProjUID));
      task__dec_lookup_one_uid_db(pstDb, "chat_conv", "SELECT conv_uid FROM chat_conv WHERE id=?1;",
                                  pstJ->astItems[u32I].i64ConvID, pstJ->astItems[u32I].acConvUID,
                                  sizeof(pstJ->astItems[u32I].acConvUID));
      task__dec_lookup_one_uid_db(pstDb, "chat_bot", "SELECT bot_uid FROM chat_bot WHERE id=?1;",
                                  pstJ->astItems[u32I].i64BotID, pstJ->astItems[u32I].acBotUID,
                                  sizeof(pstJ->astItems[u32I].acBotUID));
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

static void task__dec_sweep_done(dm_in int iRc, dm_io void *pvUser)
{
  task_dec_sweep_job_st *pstJ = (task_dec_sweep_job_st *)pvUser;
  uint32 u32I = 0u;

  if (DM_OK == iRc)
  {
    for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
    {
      const task_dec_exp_item_st *pstIt = &pstJ->astItems[u32I];
      task__dec_timeout_disarm(pstIt->i64ID);
      if ('\0' != pstIt->acM4TodoID[0])
      {
        (void)gate_todo_cancel(pstIt->acM4TodoID, "decision_expired_auto_recommended");
      }
      if (NULL != g_stTaskMgr.stHooks.pfOnDecisionResolved)
      {
        g_stTaskMgr.stHooks.pfOnDecisionResolved(pstIt->i64ID, pstIt->i64ProjID, pstIt->i64ConvID,
                                                 pstIt->i64BotID, pstIt->acPickedOpt, "", DM_TRUE,
                                                 g_stTaskMgr.stHooks.pvUser);
      }
      task__dec_presence_leave_waiting(pstIt->i64BotID, pstIt->acDecisionUID);
      (void)sync_notify_change("task_decision", pstIt->acDecisionUID, NULL);
      task__dec_emit_resolved_event("decision_expired", "EXPIRED", pstIt);
      task__dec_emit_todo_event("decision_todo_expired", pstIt->acM4TodoID, pstIt->acDecisionUID,
                                pstIt->i64ProjID, pstIt->i64ConvID, pstIt->i64BotID, pstIt->acTitle,
                                "expired");
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_task_decision_sweep_expired(dm_in int64 i64NowMs, dm_in bf_task_op_cb pfDone,
                                   dm_io void *pvUser)
{
  task_dec_sweep_job_st *pstJ = NULL;
  int iRc = DM_OK;

  pstJ = (task_dec_sweep_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64NowMs = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(task__dec_sweep_db_job, task__dec_sweep_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ========================================================================== */
/* BF-652: M3 task_decision 落盘主线程增量补推环形队列（push_emit_remote）    */
/* ========================================================================== */

#define BF_TASK_DEC_SYNC_Q_CAP 32u

typedef struct task_dec_sync_ev
{
  char acDecisionUID[BF_TASK_UID_CAP];
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  char acTitle[256];
  char acStatus[24];
  char acTodoID[BF_TASK_UID_CAP];
  char acAnswerOpt[64];
} task_dec_sync_ev_st;

typedef struct task_dec_sync_q
{
  bool_t bMuInited;
  dm_mutex_t stMu;
  uint32 u32Head;
  uint32 u32Count;
  task_dec_sync_ev_st astItems[BF_TASK_DEC_SYNC_Q_CAP];
} task_dec_sync_q_st;

static task_dec_sync_q_st g_stTaskDecSyncQ;

void task__dec_sync_init(void)
{
  if (DM_FALSE == g_stTaskDecSyncQ.bMuInited)
  {
    memset(&g_stTaskDecSyncQ, 0, sizeof(g_stTaskDecSyncQ));
    if (0 == dm_mutex_init(&g_stTaskDecSyncQ.stMu))
    {
      g_stTaskDecSyncQ.bMuInited = DM_TRUE;
    }
  }
  else
  {
    dm_mutex_lock(&g_stTaskDecSyncQ.stMu);
    g_stTaskDecSyncQ.u32Head = 0u;
    g_stTaskDecSyncQ.u32Count = 0u;
    dm_mutex_unlock(&g_stTaskDecSyncQ.stMu);
  }
}

void task__dec_sync_fini(void)
{
  if (DM_TRUE == g_stTaskDecSyncQ.bMuInited)
  {
    dm_mutex_lock(&g_stTaskDecSyncQ.stMu);
    g_stTaskDecSyncQ.u32Head = 0u;
    g_stTaskDecSyncQ.u32Count = 0u;
    dm_mutex_unlock(&g_stTaskDecSyncQ.stMu);
    dm_mutex_destroy(&g_stTaskDecSyncQ.stMu);
    g_stTaskDecSyncQ.bMuInited = DM_FALSE;
  }
  memset(&g_stTaskDecSyncQ, 0, sizeof(g_stTaskDecSyncQ));
}

void task__dec_sync_q_push(dm_in const char *pcDecisionUID, dm_in int64 i64ProjID,
                           dm_in int64 i64ConvID, dm_in int64 i64BotID, dm_in const char *pcTitle,
                           dm_in const char *pcStatus, dm_in const char *pcTodoID,
                           dm_in const char *pcAnswerOpt)
{
  uint32 u32Slot = 0u;
  task_dec_sync_ev_st *pstE = NULL;

  if ((DM_FALSE == g_stTaskDecSyncQ.bMuInited) || (NULL == pcDecisionUID) ||
      ('\0' == pcDecisionUID[0]))
  {
    return;
  }
  dm_mutex_lock(&g_stTaskDecSyncQ.stMu);
  if (g_stTaskDecSyncQ.u32Count >= BF_TASK_DEC_SYNC_Q_CAP)
  {
    g_stTaskDecSyncQ.u32Head = (g_stTaskDecSyncQ.u32Head + 1u) % BF_TASK_DEC_SYNC_Q_CAP;
    g_stTaskDecSyncQ.u32Count--;
  }
  u32Slot = (g_stTaskDecSyncQ.u32Head + g_stTaskDecSyncQ.u32Count) % BF_TASK_DEC_SYNC_Q_CAP;
  pstE = &g_stTaskDecSyncQ.astItems[u32Slot];
  memset(pstE, 0, sizeof(*pstE));
  task__copy_str(pstE->acDecisionUID, sizeof(pstE->acDecisionUID), pcDecisionUID);
  pstE->i64ProjID = i64ProjID;
  pstE->i64ConvID = i64ConvID;
  pstE->i64BotID = i64BotID;
  task__copy_str(pstE->acTitle, sizeof(pstE->acTitle), pcTitle);
  task__copy_str(pstE->acStatus, sizeof(pstE->acStatus), pcStatus);
  task__copy_str(pstE->acTodoID, sizeof(pstE->acTodoID), pcTodoID);
  task__copy_str(pstE->acAnswerOpt, sizeof(pstE->acAnswerOpt), pcAnswerOpt);
  g_stTaskDecSyncQ.u32Count++;
  dm_mutex_unlock(&g_stTaskDecSyncQ.stMu);
}

static bool_t task__dec_sync_q_pop(dm_out task_dec_sync_ev_st *pstOut)
{
  bool_t bGot = DM_FALSE;
  if ((NULL == pstOut) || (DM_FALSE == g_stTaskDecSyncQ.bMuInited))
  {
    return DM_FALSE;
  }
  dm_mutex_lock(&g_stTaskDecSyncQ.stMu);
  if (g_stTaskDecSyncQ.u32Count > 0u)
  {
    *pstOut = g_stTaskDecSyncQ.astItems[g_stTaskDecSyncQ.u32Head];
    g_stTaskDecSyncQ.u32Head = (g_stTaskDecSyncQ.u32Head + 1u) % BF_TASK_DEC_SYNC_Q_CAP;
    g_stTaskDecSyncQ.u32Count--;
    bGot = DM_TRUE;
  }
  dm_mutex_unlock(&g_stTaskDecSyncQ.stMu);
  return bGot;
}

static void task__dec_sync_emit_one_remote(dm_in uint16 u16Topic, dm_in const char *pcEv,
                                           dm_in const task_dec_sync_ev_st *pstE,
                                           dm_in const char *pcTodoStatus)
{
  dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
  char *pcJson = NULL;
  size_t uLen = 0u;

  if (NULL == pstDoc)
  {
    return;
  }
  {
    dm_json_mut_val_t *pstRoot = dm_json_mut_obj(pstDoc);
    if (NULL != pstRoot)
    {
      dm_json_mut_set_root(pstDoc, pstRoot);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "event", pcEv);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "decision_uid", pstE->acDecisionUID);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "todo_id", pstE->acTodoID);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "kind", "decision");
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "status",
                                    (NULL != pcTodoStatus) ? pcTodoStatus : pstE->acStatus);
      (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "proj_id", pstE->i64ProjID);
      (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "conv_id", pstE->i64ConvID);
      (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "bot_id", pstE->i64BotID);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "title", pstE->acTitle);
      if ('\0' != pstE->acAnswerOpt[0])
      {
        (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "answer_opt", pstE->acAnswerOpt);
      }
      pcJson = dm_json_write(pstDoc, &uLen);
    }
  }
  dm_json_mut_free(pstDoc);
  if ((NULL != pcJson) && (uLen > 0u))
  {
    (void)push_emit_remote(u16Topic, pcEv, pcJson, (uint32)uLen);
  }
  if (NULL != pcJson)
  {
    dm_json_free(pcJson);
  }
}

void task__dec_sync_after_commit(dm_in uint32 u32Cnt, dm_io void *pvCtx)
{
  task_dec_sync_ev_st stE;

  (void)u32Cnt;
  (void)pvCtx;
  while (DM_TRUE == task__dec_sync_q_pop(&stE))
  {
    if (0 == strcmp(stE.acStatus, "OPEN"))
    {
      task__dec_sync_emit_one_remote(BF_TASK__TOPIC_TASK, "decision_created", &stE, NULL);
      task__dec_sync_emit_one_remote(BF_TASK__TOPIC_TODO, "decision_todo_open", &stE, "pending");
    }
    else if ((0 == strcmp(stE.acStatus, "ANSWERED")) || (0 == strcmp(stE.acStatus, "EXPIRED")))
    {
      const char *pcTodoSt = (0 == strcmp(stE.acStatus, "EXPIRED")) ? "expired" : "answered";
      task__dec_sync_emit_one_remote(BF_TASK__TOPIC_TASK, "decision_answered", &stE, NULL);
      task__dec_sync_emit_one_remote(BF_TASK__TOPIC_TODO, "decision_todo_answered", &stE, pcTodoSt);
    }
  }
}
