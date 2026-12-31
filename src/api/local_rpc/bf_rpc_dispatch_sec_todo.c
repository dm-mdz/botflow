/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_sec_todo.c
 * @brief   L4 Local RPC 安全审批待办（sec.todo）、等待态存在感联动与任务决策分发器。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.sectodo"

#include "bf_rpc_priv.h"
#include "biz/task/bf_biz_task.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <string.h>

typedef struct bf__sec_dec_ans_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
  int64 i64BotID;
  char acDecisionUID[65];
  char acTodoID[65];
  char acOriginDev[64];
  char acOpt[128];
  char acNote[512];
} bf__sec_dec_ans_ctx_st;

static void bf__sec_dec_on_ans_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__sec_dec_ans_ctx_st *pstC = (bf__sec_dec_ans_ctx_st *)pvUser;
  if (NULL == pstC)
  {
    return;
  }
  if (DM_OK == iRc)
  {
    bf__rpc_presence_leave_wait(pstC->i64BotID, pstC->acTodoID, pstC->acDecisionUID);
    if ('\0' != pstC->acTodoID[0])
    {
      bf_jbuf_st stAns;
      bf__jbuf_init(&stAns, 256u);
      bf__jbuf_append(&stAns, "{");
      bf__jbuf_kv_str(&stAns, DM_FALSE, "decision_uid", pstC->acDecisionUID);
      bf__jbuf_kv_str(&stAns, DM_TRUE, "opt", pstC->acOpt);
      bf__jbuf_kv_str(&stAns, DM_TRUE, "note", pstC->acNote);
      bf__jbuf_append(&stAns, "}");
      bf__rpc_wake_todo_origin(pstC->acOriginDev, pstC->acTodoID, "approve",
                               (NULL != stAns.pcBuf) ? stAns.pcBuf : "{}", "", pstC->acNote,
                               DM_TRUE, 0);
      bf__jbuf_fini(&stAns);
    }
    bf__rpc_emit_ok(pstC->pfDone, pstC->pvUser);
  }
  else
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, NULL);
  }
  dm_free_tag(pstC);
}

static void bf__sec_dec_lookup_todo_meta(dm_in const char *pcDecisionUID,
                                         dm_io bf__sec_dec_ans_ctx_st *pstC)
{
  bf_sec_todo_item_st *pastTodos = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  if ((NULL == pcDecisionUID) || ('\0' == pcDecisionUID[0]))
  {
    return;
  }
  pastTodos = (bf_sec_todo_item_st *)dm_calloc_tag(128u, sizeof(*pastTodos), BF_RPC_MEM_TAG);
  if (NULL == pastTodos)
  {
    return;
  }
  if (DM_OK == gate_todo_list(0, "all", pastTodos, 128u, &u32Cnt))
  {
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      if (((0 == strcmp(pastTodos[u32I].acKind, "task_decision")) ||
           (0 == strcmp(pastTodos[u32I].acKind, "decision"))) &&
          (NULL != strstr(pastTodos[u32I].acDetailJson, pcDecisionUID)))
      {
        pstC->i64BotID = pastTodos[u32I].i64BotID;
        bf_str_copy(pstC->acTodoID, sizeof(pstC->acTodoID), pastTodos[u32I].acTodoID);
        (void)gate_todo_origin_get(pstC->acTodoID, pstC->acOriginDev, sizeof(pstC->acOriginDev));
        break;
      }
    }
  }
  dm_free_tag(pastTodos);
}

static void bf__sec_dec_on_list(dm_in int iRc, dm_in const bf_task_decision_list_res_st *pstR,
                                dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  uint32 u32I = 0u;
  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstR))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 384u);
  bf__jbuf_append(&stB, "{\"items\":[");
  for (u32I = 0u; u32I < pstR->u32Count; u32I++)
  {
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_i64(&stB, DM_FALSE, "id", pstR->pstItems[u32I].i64ID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "decision_uid", pstR->pstItems[u32I].acDecisionUID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "proj_id", pstR->pstItems[u32I].i64ProjID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "conv_id", pstR->pstItems[u32I].i64ConvID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "bot_id", pstR->pstItems[u32I].i64BotID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "title", pstR->pstItems[u32I].acTitle);
    bf__jbuf_kv_str(&stB, DM_TRUE, "context_text", pstR->pstItems[u32I].acContextText);
    bf__jbuf_kv_str(&stB, DM_TRUE, "options_json", pstR->pstItems[u32I].acOptionsJson);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "required", pstR->pstItems[u32I].bRequired);
    bf__jbuf_kv_str(&stB, DM_TRUE, "status", pstR->pstItems[u32I].acStatus);
    bf__jbuf_kv_str(&stB, DM_TRUE, "answer_opt", pstR->pstItems[u32I].acAnswerOpt);
    bf__jbuf_kv_str(&stB, DM_TRUE, "answer_note", pstR->pstItems[u32I].acAnswerNote);
    bf__jbuf_kv_str(&stB, DM_TRUE, "m4_todo_id", pstR->pstItems[u32I].acM4TodoID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "expire_ms", pstR->pstItems[u32I].i64ExpireMs);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "created_ms", pstR->pstItems[u32I].i64CreatedMs);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "updated_ms", pstR->pstItems[u32I].i64UpdatedMs);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "]}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__sec_dec_on_create(dm_in int iRc, dm_in const bf_task_decision_create_res_st *pstR,
                                  dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstR))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 192u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "id", pstR->i64ID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "decision_uid", pstR->acDecisionUID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "m4_todo_id", pstR->acM4TodoID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "expire_ms", pstR->i64ExpireMs);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

int bf__rpc_dispatch_task_decision(dm_in uint32 u32LinkID, dm_in const dm_json_val_t *pstRoot,
                                   dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW =
      (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  int iRc = DM_OK;
  if (NULL == pstW)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;

  switch (u32LinkID)
  {
  case BF_RPC_TASK_DECISION_LIST:
    iRc = bf_task_decision_list(dm_json_int(pstRoot, "/proj_id", 0),
                                dm_json_str(pstRoot, "/status", NULL), bf__sec_dec_on_list, pstW);
    break;
  case BF_RPC_TASK_DECISION_CREATE:
  {
    bf_task_decision_create_req_st stReq = {
        .i64ProjID = dm_json_int(pstRoot, "/proj_id", 0),
        .i64ConvID = dm_json_int(pstRoot, "/conv_id", 0),
        .i64BotID = dm_json_int(pstRoot, "/bot_id", 0),
        .pcTitle = dm_json_str(pstRoot, "/title", ""),
        .pcContextText = dm_json_str(pstRoot, "/context_text", NULL),
        .pcOptionsJson = dm_json_str(pstRoot, "/options_json", NULL),
        .bRequired = dm_json_bool(pstRoot, "/required", DM_TRUE),
        .u32ExpireSec = (uint32)dm_json_u64(pstRoot, "/expire_sec", 0u),
    };
    iRc = bf_task_decision_create(&stReq, bf__sec_dec_on_create, pstW);
    break;
  }
  case BF_RPC_TASK_DECISION_ANSWER:
  {
    bf__sec_dec_ans_ctx_st *pstAns = NULL;
    const char *pcDecUid = dm_json_str(pstRoot, "/decision_uid", "");
    const char *pcOpt = dm_json_str(pstRoot, "/opt", "");
    const char *pcNote = dm_json_str(pstRoot, "/note", NULL);
    if (DM_TRUE == bf__rpc_try_proxy_decision_answer(pstRoot, pfDone, pvUser, &iRc))
    {
      dm_free_tag(pstW);
      return iRc;
    }
    dm_free_tag(pstW);
    pstAns = (bf__sec_dec_ans_ctx_st *)dm_calloc_tag(1u, sizeof(*pstAns), BF_RPC_MEM_TAG);
    if (NULL == pstAns)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
    pstAns->pfDone = pfDone;
    pstAns->pvUser = pvUser;
    bf_str_copy(pstAns->acDecisionUID, sizeof(pstAns->acDecisionUID), pcDecUid);
    bf_str_copy(pstAns->acOpt, sizeof(pstAns->acOpt), pcOpt);
    bf_str_copy(pstAns->acNote, sizeof(pstAns->acNote), (NULL != pcNote) ? pcNote : "");
    bf__sec_dec_lookup_todo_meta(pcDecUid, pstAns);
    iRc = bf_task_decision_answer(pcDecUid, pcOpt, pcNote, bf__sec_dec_on_ans_done, pstAns);
    if (DM_OK != iRc)
    {
      dm_free_tag(pstAns);
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    }
    return iRc;
  }
  default:
    iRc = DM_LINK_ERR_NOT_FOUND;
    break;
  }

  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
  }
  return iRc;
}

static const char *bf__rpc_wait_kind_for_interact(dm_in const char *pcKind)
{
  if (NULL == pcKind)
  {
    return "approval";
  }
  if ((0 == strcmp(pcKind, "question")) || (0 == strcmp(pcKind, "elicitation")) ||
      (0 == strcmp(pcKind, "ask_question")) || (0 == strcmp(pcKind, "clarify")))
  {
    return "question";
  }
  if ((0 == strcmp(pcKind, "decision")) || (0 == strcmp(pcKind, "task_decision")))
  {
    return "decision";
  }
  if ((0 == strcmp(pcKind, "secure_input")) || (0 == strcmp(pcKind, "secure_store")))
  {
    return "credential";
  }
  if (NULL != strstr(pcKind, "takeover"))
  {
    return "takeover";
  }
  return "approval";
}

void bf__rpc_presence_enter_wait(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in int64 i64TurnID,
                                 dm_in const char *pcKind, dm_in const char *pcRefID)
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
  stPres.i64ActiveTurnID = i64TurnID;
  stPres.pcWaitKind = bf__rpc_wait_kind_for_interact(pcKind);
  stPres.pcWaitRefID = pcRefID;
  (void)push_presence_set(&stPres);
}

void bf__rpc_presence_leave_wait(dm_in int64 i64BotID, dm_in const char *pcTodoID,
                                 dm_in const char *pcDecisionUID)
{
  bf_push_presence_st stCur;
  bf_push_presence_set_st stNext;
  bool_t bRemoteExec = DM_FALSE;

  if (i64BotID <= 0)
  {
    return;
  }
  memset(&stCur, 0, sizeof(stCur));
  if ((DM_OK != push_presence_get(i64BotID, &stCur)) || (BF_BOT_ST_WAITING_USER != stCur.eState))
  {
    return;
  }
  if ('\0' != stCur.acWaitRefID[0])
  {
    bool_t bMatchTodo =
        ((NULL != pcTodoID) && ('\0' != pcTodoID[0]) && (0 == strcmp(stCur.acWaitRefID, pcTodoID)))
            ? DM_TRUE
            : DM_FALSE;
    bool_t bMatchDec = ((NULL != pcDecisionUID) && ('\0' != pcDecisionUID[0]) &&
                        (0 == strcmp(stCur.acWaitRefID, pcDecisionUID)))
                           ? DM_TRUE
                           : DM_FALSE;
    if ((DM_FALSE == bMatchTodo) && (DM_FALSE == bMatchDec))
    {
      return;
    }
  }
  bRemoteExec =
      (('\0' != stCur.acExecDeviceID[0]) && (0 != strcmp(stCur.acExecDeviceID, "local")) &&
       (0 != strcmp(stCur.acExecDeviceID, g_stLocalRpc.acLocalDeviceID)))
          ? DM_TRUE
          : DM_FALSE;
  memset(&stNext, 0, sizeof(stNext));
  stNext.i64BotID = i64BotID;
  if ((stCur.i64ActiveTurnID > 0) || ((DM_TRUE == bRemoteExec) && (stCur.i64ActiveConvID > 0)))
  {
    stNext.eState = BF_BOT_ST_THINKING;
    stNext.i64ActiveTurnID = stCur.i64ActiveTurnID;
    stNext.i64ActiveConvID = stCur.i64ActiveConvID;
  }
  else
  {
    stNext.eState = BF_BOT_ST_IDLE;
  }
  if (DM_TRUE == bRemoteExec)
  {
    stNext.pcExecDeviceID = stCur.acExecDeviceID;
    (void)push_presence_set_remote(stCur.acExecDeviceID, 0u, 0u, &stNext);
  }
  else
  {
    (void)push_presence_set(&stNext);
  }
}

typedef struct bf__rpc_sec_ans_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
  int64 i64BotID;
  int64 i64DecisionID;
  int64 i64ActorBotID;
  bool_t bIsDecision;
  bool_t bIsHuman;
  char acTodoID[65];
  char acAction[32];
  char acOriginDev[64];
  char acRefID[65];
  char acDecisionUID[65];
  char acAnswerOpt[128];
  char acNote[512];
  char *pcAnswerJson;
} bf__rpc_sec_ans_ctx_st;

static void bf__rpc_sec_ans_free(dm_io bf__rpc_sec_ans_ctx_st *pstC)
{
  if (NULL != pstC)
  {
    if (NULL != pstC->pcAnswerJson)
    {
      dm_free_tag(pstC->pcAnswerJson);
    }
    dm_free_tag(pstC);
  }
}

static void bf__rpc_sec_ans_emit_ok(dm_io bf__rpc_sec_ans_ctx_st *pstC, dm_in const char *pcTodoID)
{
  bf_jbuf_st stB;
  bf__jbuf_init(&stB, 128u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "todo_id", (NULL != pcTodoID) ? pcTodoID : pstC->acTodoID);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
  bf__rpc_sec_ans_free(pstC);
}

static void bf__rpc_on_sec_dec_sync_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__rpc_sec_ans_ctx_st *pstC = (bf__rpc_sec_ans_ctx_st *)pvUser;
  (void)iRc;
  if (NULL == pstC)
  {
    return;
  }
  bf__rpc_sec_ans_emit_ok(pstC, pstC->acTodoID);
}

static void bf__rpc_on_sec_ans_done(dm_in int iRc, dm_in const char *pcTodoID, dm_io void *pvUser)
{
  bf__rpc_sec_ans_ctx_st *pstC = (bf__rpc_sec_ans_ctx_st *)pvUser;
  const char *pcUseTodo = NULL;

  if (NULL == pstC)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, NULL);
    bf__rpc_sec_ans_free(pstC);
    return;
  }
  pcUseTodo = ((NULL != pcTodoID) && ('\0' != pcTodoID[0])) ? pcTodoID : pstC->acTodoID;
  bf_str_copy(pstC->acTodoID, sizeof(pstC->acTodoID), pcUseTodo);
  bf__rpc_presence_leave_wait(pstC->i64BotID, pstC->acTodoID, pstC->acDecisionUID);
  bf__rpc_wake_todo_origin(pstC->acOriginDev, pstC->acTodoID, pstC->acAction, pstC->pcAnswerJson,
                           pstC->acRefID, pstC->acNote, pstC->bIsHuman, pstC->i64ActorBotID);
  if (DM_TRUE == pstC->bIsDecision)
  {
    if (DM_OK == bf_task_decision_answer_from_m4(pstC->i64DecisionID, pstC->acTodoID,
                                                 pstC->acDecisionUID, pstC->acAnswerOpt,
                                                 pstC->acNote, bf__rpc_on_sec_dec_sync_done, pstC))
    {
      return;
    }
  }
  bf__rpc_sec_ans_emit_ok(pstC, pstC->acTodoID);
}

static void bf__rpc_sec_ans_parse_json(dm_in const char *pcJson, dm_in const char *pcAction,
                                       dm_io bf__rpc_sec_ans_ctx_st *pstC)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  int iErr = DM_OK;
  const char *pcOpt = NULL;

  if ((NULL != pcJson) && ('\0' != pcJson[0]))
  {
    pstDoc = dm_json_read(pcJson, strlen(pcJson), 65536u, &iErr);
  }
  if (NULL != pstDoc)
  {
    pstR = dm_json_doc_root(pstDoc);
    if ('\0' == pstC->acDecisionUID[0])
    {
      bf_str_copy(pstC->acDecisionUID, sizeof(pstC->acDecisionUID),
                  dm_json_str(pstR, "/decision_uid", ""));
    }
    if (0 == pstC->i64DecisionID)
    {
      pstC->i64DecisionID = dm_json_int(pstR, "/decision_id", 0);
    }
    pcOpt = dm_json_str(pstR, "/answer_opt", NULL);
    if ((NULL == pcOpt) || ('\0' == pcOpt[0]))
      pcOpt = dm_json_str(pstR, "/option", NULL);
    if ((NULL == pcOpt) || ('\0' == pcOpt[0]))
      pcOpt = dm_json_str(pstR, "/selected_ids/0", NULL);
    if ((NULL == pcOpt) || ('\0' == pcOpt[0]))
      pcOpt = dm_json_str(pstR, "/selected/0", NULL);
    if ((NULL == pcOpt) || ('\0' == pcOpt[0]))
      pcOpt = dm_json_str(pstR, "/value", NULL);
    if ((NULL == pcOpt) || ('\0' == pcOpt[0]))
      pcOpt = dm_json_str(pstR, "/answer", NULL);
    if ((NULL == pcOpt) || ('\0' == pcOpt[0]))
      pcOpt = dm_json_str(pstR, "/text", NULL);
    if ('\0' == pstC->acNote[0])
    {
      const char *pcN = dm_json_str(pstR, "/note", NULL);
      if ((NULL == pcN) || ('\0' == pcN[0]))
        pcN = dm_json_str(pstR, "/answer_note", NULL);
      if ((NULL == pcN) || ('\0' == pcN[0]))
        pcN = dm_json_str(pstR, "/free_text", NULL);
      if (NULL != pcN)
        bf_str_copy(pstC->acNote, sizeof(pstC->acNote), pcN);
    }
    if ((NULL != pcOpt) && ('\0' != pcOpt[0]))
    {
      bf_str_copy(pstC->acAnswerOpt, sizeof(pstC->acAnswerOpt), pcOpt);
    }
    dm_json_doc_free(pstDoc);
  }
  if ('\0' == pstC->acAnswerOpt[0])
  {
    bf_str_copy(pstC->acAnswerOpt, sizeof(pstC->acAnswerOpt),
                ((NULL != pcAction) && ('\0' != pcAction[0])) ? pcAction : "approve");
  }
}

static void bf__rpc_sec_ans_lookup_todo(dm_in const char *pcTodoID,
                                        dm_io bf__rpc_sec_ans_ctx_st *pstC)
{
  bf_sec_todo_item_st *pastTodos = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  pastTodos = (bf_sec_todo_item_st *)dm_calloc_tag(128u, sizeof(*pastTodos), BF_RPC_MEM_TAG);
  if (NULL == pastTodos)
  {
    return;
  }
  if (DM_OK == gate_todo_list(0, "all", pastTodos, 128u, &u32Cnt))
  {
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      if (0 != strcmp(pastTodos[u32I].acTodoID, pcTodoID))
      {
        continue;
      }
      pstC->i64BotID = pastTodos[u32I].i64BotID;
      if ((0 == strcmp(pastTodos[u32I].acKind, "task_decision")) ||
          (0 == strcmp(pastTodos[u32I].acKind, "decision")))
      {
        pstC->bIsDecision = DM_TRUE;
      }
      if (('\0' == pstC->acDecisionUID[0]) && ('\0' != pastTodos[u32I].acDetailJson[0]))
      {
        int iErr = DM_OK;
        dm_json_doc_t *pstD = dm_json_read(pastTodos[u32I].acDetailJson,
                                           strlen(pastTodos[u32I].acDetailJson), 65536u, &iErr);
        if (NULL != pstD)
        {
          bf_str_copy(pstC->acDecisionUID, sizeof(pstC->acDecisionUID),
                      dm_json_str(dm_json_doc_root(pstD), "/decision_uid", ""));
          dm_json_doc_free(pstD);
        }
      }
      break;
    }
  }
  dm_free_tag(pastTodos);
}

int bf__rpc_h_sec_todo_answer(dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                              dm_io void *pvUser)
{
  bf_sec_todo_cas_ans_st stAns;
  bf__rpc_sec_ans_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  memset(&stAns, 0, sizeof(stAns));
  stAns.pcTodoID = dm_json_str(pstRoot, "/todo_id", "");
  stAns.pcAction = dm_json_str(pstRoot, "/action", "");
  stAns.pcAnswerJson = dm_json_str(pstRoot, "/answer_json", "{}");
  stAns.pcRefID = dm_json_str(pstRoot, "/ref_id", "");
  stAns.pcNote = dm_json_str(pstRoot, "/note", "");
  if ('\0' == stAns.pcNote[0])
  {
    stAns.pcNote = dm_json_str(pstRoot, "/reason", "");
  }
  stAns.i64ActorBotID = dm_json_int(pstRoot, "/actor_bot_id", 0);
  stAns.bIsHuman =
      (stAns.i64ActorBotID > 0) ? DM_FALSE : dm_json_bool(pstRoot, "/is_human", DM_TRUE);
  if (('\0' == stAns.pcTodoID[0]) || ('\0' == stAns.pcAction[0]))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "todo_id and action required");
    return DM_INVALID;
  }
  pstC = (bf__rpc_sec_ans_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;
  pstC->i64DecisionID = dm_json_int(pstRoot, "/decision_id", 0);
  pstC->i64ActorBotID = stAns.i64ActorBotID;
  pstC->bIsHuman = stAns.bIsHuman;
  bf_str_copy(pstC->acTodoID, sizeof(pstC->acTodoID), stAns.pcTodoID);
  bf_str_copy(pstC->acAction, sizeof(pstC->acAction), stAns.pcAction);
  bf_str_copy(pstC->acRefID, sizeof(pstC->acRefID), stAns.pcRefID);
  bf_str_copy(pstC->acDecisionUID, sizeof(pstC->acDecisionUID),
              dm_json_str(pstRoot, "/decision_uid", ""));
  bf_str_copy(pstC->acNote, sizeof(pstC->acNote), stAns.pcNote);
  (void)gate_todo_origin_get(stAns.pcTodoID, pstC->acOriginDev, sizeof(pstC->acOriginDev));
  if ((NULL != stAns.pcAnswerJson) && ('\0' != stAns.pcAnswerJson[0]))
  {
    size_t uALen = strlen(stAns.pcAnswerJson);
    pstC->pcAnswerJson = (char *)dm_malloc_tag(uALen + 1u, BF_RPC_MEM_TAG);
    if (NULL != pstC->pcAnswerJson)
    {
      memcpy(pstC->pcAnswerJson, stAns.pcAnswerJson, uALen + 1u);
    }
  }
  bf__rpc_sec_ans_lookup_todo(stAns.pcTodoID, pstC);
  bf__rpc_sec_ans_parse_json(stAns.pcAnswerJson, stAns.pcAction, pstC);
  if ((pstC->i64DecisionID > 0) || ('\0' != pstC->acDecisionUID[0]))
  {
    pstC->bIsDecision = DM_TRUE;
  }
  iRc = gate_todo_answer_cas_async(&stAns, bf__rpc_on_sec_ans_done, pstC);
  if (DM_OK != iRc)
  {
    bf__rpc_sec_ans_free(pstC);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  return DM_OK;
}
