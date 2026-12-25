/**
 ******************************************************************************
 * @file    test_bf684_task_list_pagination.c
 * @brief   P0 BF-684 Slice A 零造桩真实 SQLite + Local RPC 6145 单元测试
 *          （TC-BF684-01..08）：
 *          - TC-BF684-01: 1000 任务（52 active + 948 ACCEPTED）compact+done_limit=20 < 30KB；
 *          - TC-BF684-02: Active-Only compact（include_done=false）< 22KB；
 *          - TC-BF684-03: 懒加载 DONE 分页（status=ACCEPTED, limit=50, offset=0/50/920）
 *            含 done_returned/done_limit/done_offset/has_more_done 校验；
 *          - TC-BF684-04: Board 模式 done_offset 尾部边界；
 *          - TC-BF684-05: Single-Task 全量回补（task_id 精确查询 + 跨项目隔离）；
 *          - TC-BF684-06: 老客户端向后兼容 + MOBILE/CLI 角色校验；
 *          - TC-BF684-07: task_pause 快路径、项目暂停与跨项目 Bot 暂停（P1-2）；
 *          - TC-BF684-08: 负数/超 uint32 参数拒收（含 done_limit=-2, offset=4294967296）、
 *            多字节 CJK reject_reason UTF-8 安全截断、EXPLAIN QUERY PLAN 覆盖索引校验与 0B 泄漏。
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "../../common/bf_test_seams.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "biz/task/bf_biz_task.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define T684_CHECK(cond)                                                                           \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define T684_EQ(a, b)                                                                              \
  do                                                                                               \
  {                                                                                                \
    int64 _va = (int64)(a);                                                                        \
    int64 _vb = (int64)(b);                                                                        \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a,      \
                    (long long)_va, #b, (long long)_vb);                                           \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

static void t684__drain(void)
{
  int iI = 0;
  for (iI = 0; iI < 16; iI++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static int t684__dispatch(uint32 u32Role, uint32 u32LinkID, const char *pcJson,
                          bf_api_rpc_resp_st *pstResp)
{
  return bf_api_local_rpc_dispatch(u32Role, 0u, u32LinkID, pcJson, strlen(pcJson), pstResp);
}

static uint32 t684__count_items(const dm_json_val_t *pstRoot)
{
  uint32 u32Cnt = 0u;
  char acPtr[32];
  for (u32Cnt = 0u; u32Cnt < 1200u; u32Cnt++)
  {
    (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/id", (unsigned)u32Cnt);
    if (0 == dm_json_int(pstRoot, acPtr, 0))
    {
      break;
    }
  }
  return u32Cnt;
}

typedef struct t684_seed_ctx
{
  int64 i64TargetTaskID;
  int64 i64CrossBotTaskID;
  int64 i64CjkTaskID;
  char acTargetDesc[1500];
  char acTargetCrit[600];
  char acTargetNote[1600];
  char acCjkReason[420];
} t684_seed_ctx_st;

static int t684__seed_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  t684_seed_ctx_st *pstC = (t684_seed_ctx_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32I = 0u;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
    return iRc;
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO task_item "
      "(task_uid, proj_id, batch_id, upstream_id, assignee_bot_id, stage, title, description, "
      " accept_criteria, status, progress_pct, submit_note, reject_reason, reject_count, "
      " created_ms, updated_ms, creator_bot_id) "
      "VALUES (?1, ?2, 0, 0, ?3, ?4, ?5, ?6, ?7, ?8, 0, ?9, ?10, ?11, ?12, ?12, 1);",
      &pstStmt);
  if (DM_OK != iRc)
  {
    (void)dm_db_rollback(pstDb);
    return iRc;
  }

  /* Proj 1: 948 ACCEPTED + 47 TODO + 5 REVIEW = 1000 rows */
  for (u32I = 0u; u32I < 1000u; u32I++)
  {
    char acUid[48];
    char acTitle[96];
    const char *pcStatus = (u32I < 948u) ? "ACCEPTED" : ((u32I < 995u) ? "TODO" : "REVIEW");
    int64 i64Bot = (999u == u32I) ? 77 : 10;
    const char *pcRej = (998u == u32I) ? pstC->acCjkReason : "";
    int iRejCnt = (998u == u32I) ? 2 : 0;

    (void)snprintf(acUid, sizeof(acUid), "tsk_p1_%04u", (unsigned)u32I);
    (void)snprintf(acTitle, sizeof(acTitle), "Task P1 #%04u", (unsigned)u32I);
    dm_db_reset(pstStmt);
    (void)dm_db_bind_text(pstStmt, 1, acUid, -1);
    (void)dm_db_bind_int64(pstStmt, 2, 1);
    (void)dm_db_bind_int64(pstStmt, 3, i64Bot);
    (void)dm_db_bind_text(pstStmt, 4, "S4", -1);
    (void)dm_db_bind_text(pstStmt, 5, acTitle, -1);
    (void)dm_db_bind_text(pstStmt, 6, pstC->acTargetDesc, -1);
    (void)dm_db_bind_text(pstStmt, 7, pstC->acTargetCrit, -1);
    (void)dm_db_bind_text(pstStmt, 8, pcStatus, -1);
    (void)dm_db_bind_text(pstStmt, 9, pstC->acTargetNote, -1);
    (void)dm_db_bind_text(pstStmt, 10, pcRej, -1);
    (void)dm_db_bind_int(pstStmt, 11, iRejCnt);
    (void)dm_db_bind_int64(pstStmt, 12, 1700000000000LL + (int64)u32I);
    iRc = dm_db_step(pstStmt);
    if (DM_OK != iRc)
      break;
    if (950u == u32I)
      pstC->i64TargetTaskID = dm_db_last_rowid(pstDb);
    if (998u == u32I)
      pstC->i64CjkTaskID = dm_db_last_rowid(pstDb);
    if (999u == u32I)
      pstC->i64CrossBotTaskID = dm_db_last_rowid(pstDb);
  }

  /* Proj 2: 30 ACCEPTED + 3 TODO = 33 rows (legacy compat test) */
  for (u32I = 0u; (DM_OK == iRc) && (u32I < 33u); u32I++)
  {
    char acUid[48];
    char acTitle[96];
    const char *pcStatus = (u32I < 30u) ? "ACCEPTED" : "TODO";
    (void)snprintf(acUid, sizeof(acUid), "tsk_p2_%04u", (unsigned)u32I);
    (void)snprintf(acTitle, sizeof(acTitle), "Task P2 #%04u", (unsigned)u32I);
    dm_db_reset(pstStmt);
    (void)dm_db_bind_text(pstStmt, 1, acUid, -1);
    (void)dm_db_bind_int64(pstStmt, 2, 2);
    (void)dm_db_bind_int64(pstStmt, 3, 10);
    (void)dm_db_bind_text(pstStmt, 4, "S4", -1);
    (void)dm_db_bind_text(pstStmt, 5, acTitle, -1);
    (void)dm_db_bind_text(pstStmt, 6, "LegacyDescP2", -1);
    (void)dm_db_bind_text(pstStmt, 7, "LegacyCritP2", -1);
    (void)dm_db_bind_text(pstStmt, 8, pcStatus, -1);
    (void)dm_db_bind_text(pstStmt, 9, "LegacyNoteP2", -1);
    (void)dm_db_bind_text(pstStmt, 10, "", -1);
    (void)dm_db_bind_int(pstStmt, 11, 0);
    (void)dm_db_bind_int64(pstStmt, 12, 1700001000000LL + (int64)u32I);
    iRc = dm_db_step(pstStmt);
  }

  dm_db_finalize(pstStmt);
  if (DM_OK == iRc)
  {
    return dm_db_commit(pstDb);
  }
  (void)dm_db_rollback(pstDb);
  return iRc;
}

typedef struct t684_plan_ctx
{
  bool_t bStep1Covering;
  bool_t bStep3bCovering;
  bool_t bSawTempBtree;
} t684_plan_ctx_st;

static int t684__verify_eqp_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  t684_plan_ctx_st *pstP = (t684_plan_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;

  if (DM_OK == dm_db_prep(pstDb,
                          "EXPLAIN QUERY PLAN SELECT status, COUNT(*) FROM task_item "
                          "WHERE proj_id = 1 GROUP BY status;",
                          &pstS))
  {
    while (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcDetail = dm_db_col_text(pstS, 3);
      if ((NULL != pcDetail) && (NULL != strstr(pcDetail, "COVERING INDEX")) &&
          (NULL != strstr(pcDetail, "idx_task_item_proj_status")))
        pstP->bStep1Covering = DM_TRUE;
      if ((NULL != pcDetail) && (NULL != strstr(pcDetail, "TEMP B-TREE")))
        pstP->bSawTempBtree = DM_TRUE;
    }
    dm_db_finalize(pstS);
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "EXPLAIN QUERY PLAN SELECT id, task_uid, proj_id, status FROM task_item "
                          "WHERE proj_id = 1 AND status = 'ACCEPTED' ORDER BY id DESC LIMIT 20;",
                          &pstS))
  {
    while (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcDetail = dm_db_col_text(pstS, 3);
      if ((NULL != pcDetail) && (NULL != strstr(pcDetail, "idx_task_item_proj_status")))
        pstP->bStep3bCovering = DM_TRUE;
      if ((NULL != pcDetail) && (NULL != strstr(pcDetail, "TEMP B-TREE")))
        pstP->bSawTempBtree = DM_TRUE;
    }
    dm_db_finalize(pstS);
  }
  return DM_OK;
}

static bool_t g_bDbDone = DM_FALSE;
static int g_iDbRc = DM_OK;

static void t684__on_db_done(dm_in int iRc, dm_io void *pvUser)
{
  (void)pvUser;
  g_iDbRc = iRc;
  g_bDbDone = DM_TRUE;
}

static void t684__run_db_sync(dm_db_job_fn pfJob, void *pvUser)
{
  g_bDbDone = DM_FALSE;
  g_iDbRc = DM_OK;
  T684_EQ(dm_db_submit(pfJob, t684__on_db_done, pvUser), DM_OK);
  while (DM_FALSE == g_bDbDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  T684_EQ(g_iDbRc, DM_OK);
}

static void t684__tc01_and_02_1000_tasks(void)
{
  bf_api_rpc_resp_st stResp;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  int iErr = DM_OK;

  /* TC-BF684-01: 1000 tasks compact + done_limit=20 < 30KB */
  T684_EQ(t684__dispatch(DM_ROLE_UI, BF_RPC_TASK_LIST,
                         "{\"proj_id\":1,\"compact\":true,\"done_limit\":20}", &stResp),
          DM_OK);
  T684_CHECK(stResp.uLen < 30720u);
  T684_CHECK(NULL == strstr(stResp.pcJson, "\"desc\":"));
  T684_CHECK(NULL == strstr(stResp.pcJson, "\"submit_note\":"));
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
  T684_CHECK((NULL != pstDoc) && (DM_OK == iErr));
  pstR = dm_json_doc_root(pstDoc);
  T684_EQ(t684__count_items(pstR), 72);
  T684_EQ(dm_json_int(pstR, "/total_count", -1), 1000);
  T684_EQ(dm_json_int(pstR, "/active_count", -1), 52);
  T684_EQ(dm_json_int(pstR, "/done_total_count", -1), 948);
  T684_EQ(dm_json_int(pstR, "/done_returned", -1), 20);
  T684_EQ(dm_json_int(pstR, "/done_limit", -1), 20);
  T684_EQ(dm_json_bool(pstR, "/has_more_done", DM_FALSE), DM_TRUE);
  T684_EQ(dm_json_bool(pstR, "/compact", DM_FALSE), DM_TRUE);
  T684_EQ(dm_json_int(pstR, "/counts_by_status/todo", -1), 47);
  T684_EQ(dm_json_int(pstR, "/counts_by_status/doing", -1), 0);
  T684_EQ(dm_json_int(pstR, "/counts_by_status/review", -1), 5);
  T684_EQ(dm_json_int(pstR, "/counts_by_status/blocked", -1), 0);
  T684_EQ(dm_json_int(pstR, "/counts_by_status/done", -1), 948);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  /* TC-BF684-02: Active-Only compact (include_done=false) < 22KB */
  T684_EQ(t684__dispatch(DM_ROLE_UI, BF_RPC_TASK_LIST,
                         "{\"proj_id\":1,\"include_done\":false,\"compact\":true}", &stResp),
          DM_OK);
  T684_CHECK(stResp.uLen < 22000u);
  T684_CHECK(NULL == strstr(stResp.pcJson, "\"ACCEPTED\""));
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
  T684_CHECK((NULL != pstDoc) && (DM_OK == iErr));
  pstR = dm_json_doc_root(pstDoc);
  T684_EQ(t684__count_items(pstR), 52);
  T684_EQ(dm_json_int(pstR, "/done_returned", -1), 0);
  T684_EQ(dm_json_int(pstR, "/done_total_count", -1), 948);
  T684_EQ(dm_json_bool(pstR, "/has_more_done", DM_FALSE), DM_TRUE);
  T684_EQ(dm_json_int(pstR, "/counts_by_status/done", -1), 948);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);
}

static void t684__tc03_and_04_pagination(void)
{
  bf_api_rpc_resp_st stResp;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  int64 i64LastP0 = 0;
  int64 i64FirstP1 = 0;
  int iErr = DM_OK;

  /* TC-BF684-03: Flat DONE pagination (P1-4 done_* metadata parity) */
  T684_EQ(t684__dispatch(DM_ROLE_UI, BF_RPC_TASK_LIST,
                         "{\"proj_id\":1,\"status\":\"ACCEPTED\",\"limit\":50,\"offset\":0,"
                         "\"compact\":true}",
                         &stResp),
          DM_OK);
  T684_CHECK(stResp.uLen < 30720u);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
  T684_CHECK((NULL != pstDoc) && (DM_OK == iErr));
  pstR = dm_json_doc_root(pstDoc);
  T684_EQ(t684__count_items(pstR), 50);
  T684_EQ(dm_json_int(pstR, "/total_count", -1), 948);
  T684_EQ(dm_json_int(pstR, "/done_returned", -1), 50);
  T684_EQ(dm_json_int(pstR, "/done_limit", -1), 50);
  T684_EQ(dm_json_int(pstR, "/done_offset", -1), 0);
  T684_EQ(dm_json_bool(pstR, "/has_more", DM_FALSE), DM_TRUE);
  T684_EQ(dm_json_bool(pstR, "/has_more_done", DM_FALSE), DM_TRUE);
  T684_CHECK(dm_json_int(pstR, "/items/0/id", 0) > dm_json_int(pstR, "/items/49/id", 0));
  i64LastP0 = dm_json_int(pstR, "/items/49/id", 0);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  T684_EQ(t684__dispatch(DM_ROLE_UI, BF_RPC_TASK_LIST,
                         "{\"proj_id\":1,\"status\":\"ACCEPTED\",\"limit\":50,\"offset\":50,"
                         "\"compact\":true}",
                         &stResp),
          DM_OK);
  T684_CHECK(stResp.uLen < 30720u);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
  T684_CHECK((NULL != pstDoc) && (DM_OK == iErr));
  pstR = dm_json_doc_root(pstDoc);
  T684_EQ(t684__count_items(pstR), 50);
  T684_EQ(dm_json_int(pstR, "/done_offset", -1), 50);
  T684_EQ(dm_json_bool(pstR, "/has_more_done", DM_FALSE), DM_TRUE);
  i64FirstP1 = dm_json_int(pstR, "/items/0/id", 0);
  T684_CHECK(i64LastP0 > i64FirstP1);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  T684_EQ(t684__dispatch(DM_ROLE_UI, BF_RPC_TASK_LIST,
                         "{\"proj_id\":1,\"status\":\"ACCEPTED\",\"limit\":50,\"offset\":920,"
                         "\"compact\":true}",
                         &stResp),
          DM_OK);
  T684_CHECK(stResp.uLen < 30720u);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
  T684_CHECK((NULL != pstDoc) && (DM_OK == iErr));
  pstR = dm_json_doc_root(pstDoc);
  T684_EQ(dm_json_int(pstR, "/done_returned", -1), 28);
  T684_EQ(dm_json_bool(pstR, "/has_more", DM_TRUE), DM_FALSE);
  T684_EQ(dm_json_bool(pstR, "/has_more_done", DM_TRUE), DM_FALSE);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  /* TC-BF684-04: Board mode done_offset tail boundary */
  T684_EQ(t684__dispatch(DM_ROLE_UI, BF_RPC_TASK_LIST,
                         "{\"proj_id\":1,\"done_limit\":50,\"done_offset\":920,\"compact\":true}",
                         &stResp),
          DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
  T684_CHECK((NULL != pstDoc) && (DM_OK == iErr));
  pstR = dm_json_doc_root(pstDoc);
  T684_EQ(t684__count_items(pstR), 80);
  T684_EQ(dm_json_int(pstR, "/done_returned", -1), 28);
  T684_EQ(dm_json_bool(pstR, "/has_more_done", DM_TRUE), DM_FALSE);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);
}

static void t684__tc05_and_06_single_and_compat(const t684_seed_ctx_st *pstSeed)
{
  bf_api_rpc_resp_st stResp;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  char acReq[128];
  int iErr = DM_OK;

  /* TC-BF684-05: Single-Task full hydration & cross-proj isolation */
  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":1,\"task_id\":%lld}",
                 (long long)pstSeed->i64TargetTaskID);
  T684_EQ(t684__dispatch(DM_ROLE_UI, BF_RPC_TASK_LIST, acReq, &stResp), DM_OK);
  T684_CHECK(stResp.uLen < 8192u);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
  T684_CHECK((NULL != pstDoc) && (DM_OK == iErr));
  pstR = dm_json_doc_root(pstDoc);
  T684_EQ(t684__count_items(pstR), 1);
  T684_EQ(dm_json_bool(pstR, "/compact", DM_TRUE), DM_FALSE);
  T684_CHECK(0 == strcmp(dm_json_str(pstR, "/items/0/desc", ""), pstSeed->acTargetDesc));
  T684_CHECK(0 == strcmp(dm_json_str(pstR, "/items/0/accept_criteria", ""), pstSeed->acTargetCrit));
  T684_CHECK(0 == strcmp(dm_json_str(pstR, "/items/0/submit_note", ""), pstSeed->acTargetNote));
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":999,\"task_id\":%lld}",
                 (long long)pstSeed->i64TargetTaskID);
  T684_EQ(t684__dispatch(DM_ROLE_UI, BF_RPC_TASK_LIST, acReq, &stResp), DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
  T684_CHECK((NULL != pstDoc) && (DM_OK == iErr));
  T684_EQ(t684__count_items(dm_json_doc_root(pstDoc)), 0);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  /* TC-BF684-06: Legacy backward compat + MOBILE & CLI roles */
  T684_EQ(t684__dispatch(DM_ROLE_UI, BF_RPC_TASK_LIST, "{\"proj_id\":2}", &stResp), DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
  T684_CHECK((NULL != pstDoc) && (DM_OK == iErr));
  pstR = dm_json_doc_root(pstDoc);
  T684_EQ(t684__count_items(pstR), 23);
  T684_EQ(dm_json_bool(pstR, "/compact", DM_TRUE), DM_FALSE);
  T684_EQ(dm_json_bool(pstR, "/has_more_done", DM_FALSE), DM_TRUE);
  T684_CHECK(0 == strcmp(dm_json_str(pstR, "/items/0/desc", ""), "LegacyDescP2"));
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  T684_EQ(t684__dispatch(DM_ROLE_MOBILE, BF_RPC_TASK_LIST, "{\"proj_id\":2,\"compact\":true}",
                         &stResp),
          DM_OK);
  bf_api_local_rpc_resp_free(&stResp);
  T684_EQ(t684__dispatch(DM_ROLE_CLI, BF_RPC_TASK_LIST, "{\"proj_id\":2,\"compact\":true}",
                         &stResp),
          DM_OK);
  bf_api_local_rpc_resp_free(&stResp);
}

static void t684__tc07_pause_and_cross_proj_bot(const t684_seed_ctx_st *pstSeed)
{
  bf_api_rpc_resp_st stResp;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  char acReq[160];
  int iErr = DM_OK;

  /* (a) 0 pause rows fast path -> paused=false */
  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":1,\"task_id\":%lld,\"compact\":true}",
                 (long long)pstSeed->i64CrossBotTaskID);
  T684_EQ(t684__dispatch(DM_ROLE_UI, BF_RPC_TASK_LIST, acReq, &stResp), DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
  T684_CHECK((NULL != pstDoc) && (DM_OK == iErr));
  T684_EQ(dm_json_bool(dm_json_doc_root(pstDoc), "/items/0/paused", DM_TRUE), DM_FALSE);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  /* (b) Project pause on proj 2 -> paused=true & pause_reason in compact + full */
  T684_EQ(t684__dispatch(DM_ROLE_UI, BF_RPC_TASK_PAUSE,
                         "{\"scope\":\"project\",\"scope_id\":\"2\",\"proj_id\":2,"
                         "\"reason\":\"proj2_hold\",\"cancel_active_turn\":false}",
                         &stResp),
          DM_OK);
  bf_api_local_rpc_resp_free(&stResp);
  T684_EQ(t684__dispatch(DM_ROLE_UI, BF_RPC_TASK_LIST, "{\"proj_id\":2,\"compact\":true}", &stResp),
          DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
  T684_CHECK((NULL != pstDoc) && (DM_OK == iErr));
  pstR = dm_json_doc_root(pstDoc);
  T684_EQ(dm_json_bool(pstR, "/items/0/paused", DM_FALSE), DM_TRUE);
  T684_CHECK(0 == strcmp(dm_json_str(pstR, "/items/0/pause_reason", ""), "proj2_hold"));
  T684_CHECK(0 == strcmp(dm_json_str(pstR, "/paused_scopes/0/reason", ""), "proj2_hold"));
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  /* (c) Cross-project bot pause (P1-2): pause Bot 77 under proj_id=2, query proj_id=1 */
  T684_EQ(t684__dispatch(DM_ROLE_UI, BF_RPC_TASK_PAUSE,
                         "{\"scope\":\"bot\",\"scope_id\":\"77\",\"proj_id\":2,"
                         "\"reason\":\"bot77_cross_hold\",\"cancel_active_turn\":false}",
                         &stResp),
          DM_OK);
  bf_api_local_rpc_resp_free(&stResp);
  T684_EQ(t684__dispatch(DM_ROLE_UI, BF_RPC_TASK_LIST,
                         "{\"proj_id\":1,\"include_done\":false,\"compact\":true}", &stResp),
          DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
  T684_CHECK((NULL != pstDoc) && (DM_OK == iErr));
  pstR = dm_json_doc_root(pstDoc);
  /* Task 999 (highest ID in proj 1) is assigned to Bot 77 */
  T684_EQ(dm_json_int(pstR, "/items/0/id", 0), pstSeed->i64CrossBotTaskID);
  T684_EQ(dm_json_bool(pstR, "/items/0/paused", DM_FALSE), DM_TRUE);
  T684_CHECK(0 == strcmp(dm_json_str(pstR, "/items/0/pause_reason", ""), "bot77_cross_hold"));
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);
}

static void t684__tc08_validation_cjk_and_eqp(const t684_seed_ctx_st *pstSeed)
{
  static const char *const s_apcInvalidReqs[] = {
      "{\"proj_id\":1,\"done_limit\":-1}",         "{\"proj_id\":1,\"done_limit\":-2}",
      "{\"proj_id\":1,\"limit\":-5}",              "{\"proj_id\":1,\"offset\":-1}",
      "{\"proj_id\":1,\"offset\":4294967296}",     "{\"proj_id\":1,\"done_offset\":4294967296}",
      "{\"proj_id\":1,\"task_id\":-1}",            "{\"proj_id\":1,\"status\":\"BOGUS\"}",
  };
  bf_api_rpc_resp_st stResp;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  const char *pcRej = NULL;
  t684_plan_ctx_st stPlan;
  char acReq[128];
  uint32 u32I = 0u;
  int iErr = DM_OK;

  for (u32I = 0u; u32I < (uint32)(sizeof(s_apcInvalidReqs) / sizeof(s_apcInvalidReqs[0])); u32I++)
  {
    T684_EQ(t684__dispatch(DM_ROLE_UI, BF_RPC_TASK_LIST, s_apcInvalidReqs[u32I], &stResp),
            DM_INVALID);
    bf_api_local_rpc_resp_free(&stResp);
  }

  /* done_limit=9999 clamps cleanly to 200 */
  T684_EQ(t684__dispatch(DM_ROLE_UI, BF_RPC_TASK_LIST,
                         "{\"proj_id\":1,\"done_limit\":9999,\"compact\":true}", &stResp),
          DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
  T684_CHECK((NULL != pstDoc) && (DM_OK == iErr));
  pstR = dm_json_doc_root(pstDoc);
  T684_EQ(dm_json_int(pstR, "/done_limit", -1), 200);
  T684_EQ(dm_json_int(pstR, "/done_returned", -1), 200);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  /* >256B CJK reject_reason UTF-8 safe in-place truncation verified with dm_json_read() */
  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":1,\"task_id\":%lld,\"compact\":true}",
                 (long long)pstSeed->i64CjkTaskID);
  T684_EQ(t684__dispatch(DM_ROLE_UI, BF_RPC_TASK_LIST, acReq, &stResp), DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
  T684_CHECK((NULL != pstDoc) && (DM_OK == iErr));
  pcRej = dm_json_str(dm_json_doc_root(pstDoc), "/items/0/reject_reason", NULL);
  T684_CHECK(NULL != pcRej);
  T684_CHECK((strlen(pcRej) > 240u) && (strlen(pcRej) <= BF_TASK_COMPACT_REASON_MAX));
  T684_EQ((int64)(strlen(pcRej) % 3u), 0);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  /* Verify EXPLAIN QUERY PLAN covering index & 0 temp B-tree */
  memset(&stPlan, 0, sizeof(stPlan));
  t684__run_db_sync(t684__verify_eqp_db_job, &stPlan);
  T684_EQ(stPlan.bStep1Covering, DM_TRUE);
  T684_EQ(stPlan.bStep3bCovering, DM_TRUE);
  T684_EQ(stPlan.bSawTempBtree, DM_FALSE);
}

int main(void)
{
  bf_test_db_fixture_st stFix;
  bf_svc_push_hooks_st stPushH;
  bf_biz_task_hooks_st stTaskH;
  bf_api_local_rpc_opt_st stRpcOpt;
  t684_seed_ctx_st stSeed;
  size_t u32I = 0u;
  size_t uLeakBefore = 0u;

  (void)dm_log_init(NULL, "test_bf684_task_list", DM_LOG_LEVEL_WARN, 0, 0);
  dm_log_set_console(0);
  uLeakBefore = dm_mem_leaked_bytes();

  T684_EQ(bf_test_db_fixture_open_ex(&stFix, "bf684_tlist", NULL, DM_TRUE), DM_OK);
  memset(&stPushH, 0, sizeof(stPushH));
  T684_EQ(bf_svc_push_init(&stPushH), DM_OK);
  T684_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stTaskH, 0, sizeof(stTaskH));
  T684_EQ(bf_biz_task_init(&stTaskH), DM_OK);
  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_bf684_ut";
  stRpcOpt.pcDataDir = stFix.acDir;
  T684_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stSeed, 0, sizeof(stSeed));
  memset(stSeed.acTargetDesc, 'D', 1400u);
  memset(stSeed.acTargetCrit, 'C', 500u);
  memset(stSeed.acTargetNote, 'N', 1500u);
  for (u32I = 0u; u32I < 120u; u32I++)
  {
    /* UTF-8 3-byte CJK char '测' = 0xE6 0xB5 0x8B -> 360 bytes total */
    stSeed.acCjkReason[u32I * 3u + 0u] = (char)0xE6;
    stSeed.acCjkReason[u32I * 3u + 1u] = (char)0xB5;
    stSeed.acCjkReason[u32I * 3u + 2u] = (char)0x8B;
  }
  t684__run_db_sync(t684__seed_db_job, &stSeed);

  t684__tc01_and_02_1000_tasks();
  t684__tc03_and_04_pagination();
  t684__tc05_and_06_single_and_compat(&stSeed);
  t684__tc07_pause_and_cross_proj_bot(&stSeed);
  t684__tc08_validation_cjk_and_eqp(&stSeed);

  bf_api_local_rpc_fini();
  bf_biz_task_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  t684__drain();
  bf_test_db_fixture_close(&stFix);
  t684__drain();
  dm_log_close();
  T684_EQ((int64)dm_mem_leaked_bytes(), (int64)uLeakBefore);
  printf("test_bf684_task_list_pagination: ALL PASS (8/8)\n");
  return 0;
}
