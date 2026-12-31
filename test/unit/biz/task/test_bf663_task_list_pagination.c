/**
 ******************************************************************************
 * @file    test_bf663_task_list_pagination.c
 * @brief   BF-663 L1 单元测试：6145 task.list 服务端归档游标分页
 *          （status_group: active|archived|all, updated_after_ms, next_cursor_ms, has_more）
 *          + BF-759 5713 tool.diag.snapshot Linux 显示会话遥测字段校验。
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "../../common/bf_test_rpc_sync.h"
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

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ(a, b)                                                                            \
  do                                                                                               \
  {                                                                                                \
    long long _va = (long long)(a);                                                                \
    long long _vb = (long long)(b);                                                                \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, #b,   \
              _vb);                                                                                \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

static int t663__seed_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32I = 0u;
  int iRc = dm_db_begin(pstDb);

  (void)pvUser;
  if (DM_OK != iRc)
    return iRc;
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO task_item "
      "(task_uid, proj_id, batch_id, upstream_id, assignee_bot_id, stage, title, description, "
      " accept_criteria, status, progress_pct, submit_note, reject_reason, reject_count, "
      " created_ms, updated_ms, creator_bot_id) "
      "VALUES (?1, 1, 0, 0, 10, 'S4', ?2, 'd', 'c', ?3, 0, '', '', 0, ?4, ?4, 1);",
      &pstStmt);
  if (DM_OK != iRc)
  {
    (void)dm_db_rollback(pstDb);
    return iRc;
  }

  /* 300 total tasks: 250 ACCEPTED + 15 DONE (= 265 archived) + 35 active */
  for (u32I = 0u; u32I < 300u; u32I++)
  {
    char acUid[48], acTitle[64];
    const char *pcSt = (u32I < 250u) ? "ACCEPTED" : ((u32I < 265u) ? "DONE" : "TODO");
    (void)snprintf(acUid, sizeof(acUid), "tsk_663_%04u", (unsigned)u32I);
    (void)snprintf(acTitle, sizeof(acTitle), "BF663 Task #%04u", (unsigned)u32I);
    dm_db_reset(pstStmt);
    (void)dm_db_bind_text(pstStmt, 1, acUid, -1);
    (void)dm_db_bind_text(pstStmt, 2, acTitle, -1);
    (void)dm_db_bind_text(pstStmt, 3, pcSt, -1);
    (void)dm_db_bind_int64(pstStmt, 4, 1700000000000LL + ((int64)(u32I + 1u) * 1000LL));
    iRc = dm_db_step(pstStmt);
    if (DM_OK != iRc)
      break;
  }
  dm_db_finalize(pstStmt);
  if (DM_OK == iRc)
    return dm_db_commit(pstDb);
  (void)dm_db_rollback(pstDb);
  return iRc;
}

static void t663__seed_done(dm_in int iRc, dm_io void *pvUser)
{
  *(int *)pvUser = (DM_OK == iRc) ? 1 : -1;
}

static uint32 t663__count_items(const dm_json_val_t *pstRoot)
{
  uint32 u32Cnt = 0u;
  char acPtr[32];
  for (u32Cnt = 0u; u32Cnt < 500u; u32Cnt++)
  {
    (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/id", (unsigned)u32Cnt);
    if (0 == dm_json_int(pstRoot, acPtr, 0))
      break;
  }
  return u32Cnt;
}

static int t663__dispatch(uint32 u32LinkID, const char *pcJson, bf_api_rpc_resp_st *pstResp)
{
  return bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, u32LinkID, pcJson, strlen(pcJson), pstResp);
}

int main(void)
{
  bf_test_db_fixture_st stFix;
  bf_svc_push_hooks_st stPushH;
  bf_biz_task_hooks_st stTaskH;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_api_rpc_resp_st stResp;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  size_t uLeakBefore = 0u;
  int iSeedDone = 0;

  dm_set_loop_thread();
  dm_mem_tag_init();
  (void)dm_log_init(NULL, "test_bf663", DM_LOG_LEVEL_WARN, 0, 0);
  dm_log_set_console(0);
  uLeakBefore = dm_mem_leaked_bytes();
  printf("[test_bf663_task_list_pagination] running...\n");
  ASSERT_EQ(bf_test_db_fixture_open_ex(&stFix, "bf663", NULL, DM_TRUE), DM_OK);
  memset(&stPushH, 0, sizeof(stPushH));
  ASSERT_EQ(bf_svc_push_init(&stPushH), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stTaskH, 0, sizeof(stTaskH));
  ASSERT_EQ(bf_biz_task_init(&stTaskH), DM_OK);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcDataDir = stFix.acDir;
  stRpcOpt.pcLocalDeviceID = "dev_bf663";
  ASSERT_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ(dm_db_submit(t663__seed_db, t663__seed_done, &iSeedDone), DM_OK);
  while (0 == iSeedDone)
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  ASSERT_EQ(iSeedDone, 1LL);

  /* TC-BF663-01: status_group="active" returns strictly 35 active tasks, 0 archived */
  memset(&stResp, 0, sizeof(stResp));
  ASSERT_EQ(t663__dispatch(BF_RPC_TASK_LIST,
                           "{\"proj_id\":1,\"status_group\":\"active\",\"limit\":50}", &stResp),
            DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  ASSERT_EQ(t663__count_items(pstRoot), 35LL);
  ASSERT_EQ(dm_json_bool(pstRoot, "/has_more", DM_TRUE), DM_FALSE);
  ASSERT_EQ(dm_json_int(pstRoot, "/next_cursor_ms", -1), 0LL);
  ASSERT_EQ(dm_json_int(pstRoot, "/total_count", 0), 35LL);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);
  printf("  [PASS] TC-BF663-01: status_group=active returns 35/35 active, 0 archived\n");

  /* TC-BF663-02: status_group="archived" cursor pagination across all 265 rows (50 per page) */
  {
    int64 i64Cursor = 0;
    int64 i64PrevMaxMs = 0;
    uint32 u32TotalVisited = 0u;
    uint32 u32Pages = 0u;
    bool_t bHasMore = DM_TRUE;

    while (DM_TRUE == bHasMore)
    {
      char acReq[160];
      uint32 u32Cnt = 0u, u32I = 0u;
      (void)snprintf(
          acReq, sizeof(acReq),
          "{\"proj_id\":1,\"status_group\":\"archived\",\"updated_after_ms\":%lld,\"limit\":50}",
          (long long)i64Cursor);
      memset(&stResp, 0, sizeof(stResp));
      ASSERT_EQ(t663__dispatch(BF_RPC_TASK_LIST, acReq, &stResp), DM_OK);
      pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, NULL);
      ASSERT_TRUE(NULL != pstDoc);
      pstRoot = dm_json_doc_root(pstDoc);
      u32Cnt = t663__count_items(pstRoot);
      for (u32I = 0u; u32I < u32Cnt; u32I++)
      {
        char acPtr[48];
        const char *pcSt = NULL;
        int64 i64Upd = 0;
        (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/status", (unsigned)u32I);
        pcSt = dm_json_str(pstRoot, acPtr, "");
        ASSERT_TRUE((0 == strcmp(pcSt, "ACCEPTED")) || (0 == strcmp(pcSt, "DONE")));
        (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/updated_ms", (unsigned)u32I);
        i64Upd = dm_json_int(pstRoot, acPtr, 0);
        ASSERT_TRUE(i64Upd > i64PrevMaxMs);
        i64PrevMaxMs = i64Upd;
      }
      u32TotalVisited += u32Cnt;
      bHasMore = dm_json_bool(pstRoot, "/has_more", DM_FALSE);
      i64Cursor = dm_json_int(pstRoot, "/next_cursor_ms", 0);
      if (DM_TRUE == bHasMore)
        ASSERT_EQ(i64Cursor, i64PrevMaxMs);
      else
        ASSERT_EQ(i64Cursor, 0LL);
      dm_json_doc_free(pstDoc);
      bf_api_local_rpc_resp_free(&stResp);
      u32Pages++;
      ASSERT_TRUE(u32Pages <= 10u);
    }
    ASSERT_EQ(u32TotalVisited, 265LL);
    ASSERT_EQ(u32Pages, 6LL);
    printf(
        "  [PASS] TC-BF663-02: archived cursor walked 265/265 rows across 6 pages (0 dup/gap)\n");
  }

  /* TC-BF663-03: status_group="all" + updated_after_ms filter */
  {
    char acReq[160];
    int64 i64Cut = 1700000000000LL + (290LL * 1000LL);
    (void)snprintf(
        acReq, sizeof(acReq),
        "{\"proj_id\":1,\"status_group\":\"all\",\"updated_after_ms\":%lld,\"limit\":50}",
        (long long)i64Cut);
    memset(&stResp, 0, sizeof(stResp));
    ASSERT_EQ(t663__dispatch(BF_RPC_TASK_LIST, acReq, &stResp), DM_OK);
    pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, NULL);
    ASSERT_TRUE(NULL != pstDoc);
    ASSERT_EQ(t663__count_items(dm_json_doc_root(pstDoc)), 10LL);
    dm_json_doc_free(pstDoc);
    bf_api_local_rpc_resp_free(&stResp);
    printf("  [PASS] TC-BF663-03: status_group=all + updated_after_ms filter exact (10 rows)\n");
  }

  /* TC-BF663-04: invalid status_group and negative updated_after_ms rejected */
  memset(&stResp, 0, sizeof(stResp));
  ASSERT_EQ(t663__dispatch(BF_RPC_TASK_LIST, "{\"proj_id\":1,\"status_group\":\"bogus\"}", &stResp),
            DM_INVALID);
  bf_api_local_rpc_resp_free(&stResp);
  memset(&stResp, 0, sizeof(stResp));
  ASSERT_EQ(t663__dispatch(BF_RPC_TASK_LIST, "{\"proj_id\":1,\"updated_after_ms\":-1}", &stResp),
            DM_INVALID);
  bf_api_local_rpc_resp_free(&stResp);
  printf("  [PASS] TC-BF663-04: invalid status_group & negative cursor rejected (DM_INVALID)\n");

  /* TC-BF759-01: 5713 tool.diag.snapshot emits Linux display session telemetry keys */
  memset(&stResp, 0, sizeof(stResp));
  ASSERT_EQ(t663__dispatch(BF_RPC_TOOL_DIAG_SNAPSHOT, "{}", &stResp), DM_OK);
  ASSERT_TRUE(NULL != strstr(stResp.pcJson, "\"xdg_session_type\":"));
  ASSERT_TRUE(NULL != strstr(stResp.pcJson, "\"wayland_display\":"));
  ASSERT_TRUE(NULL != strstr(stResp.pcJson, "\"xdg_current_desktop\":"));
  bf_api_local_rpc_resp_free(&stResp);
  printf("  [PASS] TC-BF759-01: 5713 tool.diag.snapshot includes xdg/wayland/desktop telemetry\n");

  bf_api_local_rpc_fini();
  bf_biz_task_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  for (uint32 u32D = 0u; u32D < 16u; u32D++)
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  bf_test_db_fixture_close(&stFix);
  for (uint32 u32D = 0u; u32D < 16u; u32D++)
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  (void)dm_loop_close(dm_default_loop());
  dm_log_close();
  ASSERT_EQ(dm_mem_leaked_bytes(), uLeakBefore);
  printf("[test_bf663_task_list_pagination] ALL PASS (0B leaked)\n");
  return 0;
}
