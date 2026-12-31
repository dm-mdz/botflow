/**
 ******************************************************************************
 * @file    test_bf921_handoff.c
 * @brief   BF-921 (#1207) Bidirectional Zero-Distortion Task Handoff unit tests
 *          (V-921-01 downward inheritance/immutability/wakeup + V-921-02 upward
 *          structured metrics/blindspots, 6-worker batch rollup, LAN sync
 *          out-of-order round-trip, C-4 struct cap & 0B memory leak).
 ******************************************************************************
 */

#include <dm.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/mcp_server/bf_api_mcp.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/task/bf_biz_task.h"
#include "biz/task/bf_biz_task_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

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

typedef struct rpc_call_res
{
  int iPending;
  int iRc;
  char *pcBody;
  size_t uLen;
} rpc_call_res_st;

typedef struct hook_cap
{
  uint32 u32DispatchCnt;
  char acLastDispatchBody[20480];
  uint32 u32SubmitCnt;
  char acLastSubmitBody[20480];
  uint32 u32BatchReviewCnt;
  char acLastBatchSummary[BF_TASK_BATCH_ROLLUP_CAP + 16u];
} hook_cap_st;

static hook_cap_st g_stCap;

static void wait_pending(dm_in const int *piPend)
{
  while (*piPend > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void drain_loop(void)
{
  int i = 0;
  for (i = 0; i < 12; i++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static void on_rpc_done(dm_in int iRc, dm_in const char *pcResp, dm_in size_t uLen,
                        dm_io void *pvUser)
{
  rpc_call_res_st *pstR = (rpc_call_res_st *)pvUser;
  pstR->iRc = iRc;
  pstR->uLen = uLen;
  if ((NULL != pcResp) && (uLen > 0u))
  {
    pstR->pcBody = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL != pstR->pcBody)
    {
      memcpy(pstR->pcBody, pcResp, uLen);
      pstR->pcBody[uLen] = '\0';
    }
  }
  pstR->iPending--;
}

static int rpc_call(dm_in uint32 u32LinkID, dm_in const char *pcJson, dm_out rpc_call_res_st *pstR)
{
  int iRc = DM_OK;
  memset(pstR, 0, sizeof(*pstR));
  pstR->iPending = 1;
  iRc = bf_api_local_rpc_dispatch_async(DM_ROLE_CLI, 0u, u32LinkID, pcJson, strlen(pcJson),
                                        on_rpc_done, pstR);
  if ((DM_OK == iRc) || (pstR->iPending > 0))
  {
    wait_pending(&pstR->iPending);
  }
  drain_loop();
  return pstR->iRc;
}

static void rpc_res_free(dm_io rpc_call_res_st *pstR)
{
  dm_free_tag(pstR->pcBody);
  pstR->pcBody = NULL;
  pstR->uLen = 0u;
}

static void on_hook_dispatch_detail(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                                    dm_in int64 i64AssigneeBotID, dm_in const char *pcTitle,
                                    dm_in const char *pcDesc, dm_in const char *pcCriteria,
                                    dm_io void *pvUser)
{
  char *pcBuilt = NULL;
  (void)i64ProjID;
  (void)i64AssigneeBotID;
  (void)pvUser;
  pcBuilt = task__handoff_build_dispatch_body(i64TaskID, NULL, pcTitle, pcDesc, pcCriteria,
                                              g_stTaskMgr.pcCurVerbatimIntent,
                                              g_stTaskMgr.pcCurRefFilesJson);
  g_stCap.u32DispatchCnt++;
  if (NULL != pcBuilt)
  {
    bf_str_copy(g_stCap.acLastDispatchBody, sizeof(g_stCap.acLastDispatchBody), pcBuilt);
    dm_free_tag(pcBuilt);
  }
}

static void on_hook_submitted(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                              dm_in int64 i64AssigneeBotID, dm_in const char *pcSubmitNote,
                              dm_io void *pvUser)
{
  char *pcBuilt = NULL;
  (void)i64ProjID;
  (void)i64AssigneeBotID;
  (void)pvUser;
  pcBuilt = task__handoff_build_submit_body(i64TaskID, NULL, pcSubmitNote,
                                            g_stTaskMgr.pcCurRawMetricsJson,
                                            g_stTaskMgr.pcCurBlindspotsJson);
  g_stCap.u32SubmitCnt++;
  if (NULL != pcBuilt)
  {
    bf_str_copy(g_stCap.acLastSubmitBody, sizeof(g_stCap.acLastSubmitBody), pcBuilt);
    dm_free_tag(pcBuilt);
  }
}

static void on_hook_batch_review(dm_in int64 i64BatchID, dm_in int64 i64ProjID,
                                 dm_in int64 i64WakeupBotID, dm_in int32 i32ReviewCnt,
                                 dm_in int32 i32TotalCnt, dm_in const char *pcSummary,
                                 dm_io void *pvUser)
{
  (void)i64BatchID;
  (void)i64ProjID;
  (void)i64WakeupBotID;
  (void)i32ReviewCnt;
  (void)i32TotalCnt;
  (void)pvUser;
  g_stCap.u32BatchReviewCnt++;
  bf_str_copy(g_stCap.acLastBatchSummary, sizeof(g_stCap.acLastBatchSummary),
              (NULL != pcSummary) ? pcSummary : "");
}

typedef struct sql_job
{
  const char *pcSql;
  int64 i64Val;
  int iRc;
  int iPend;
} sql_job_st;

static int sql_exec_cb(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  return dm_db_exec(pstDb, pstJ->pcSql);
}

static int sql_count_cb(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
    pstJ->i64Val = dm_db_col_int64(pstS, 0);
  dm_db_finalize(pstS);
  return DM_OK;
}

static void sql_done_cb(dm_in int iRc, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPend--;
}

static int exec_sql(dm_in const char *pcSql)
{
  sql_job_st stJ = {pcSql, 0, DM_OK, 1};
  int iRc = dm_db_submit(sql_exec_cb, sql_done_cb, &stJ);
  if (DM_OK != iRc)
    return iRc;
  wait_pending(&stJ.iPend);
  return stJ.iRc;
}

static int64 query_i64(dm_in const char *pcSql)
{
  sql_job_st stJ = {pcSql, -1, DM_OK, 1};
  if (DM_OK != dm_db_submit(sql_count_cb, sql_done_cb, &stJ))
    return -1;
  wait_pending(&stJ.iPend);
  return stJ.i64Val;
}

typedef struct sync_rt_job
{
  const char *pcParentUid;
  const char *pcChildUid;
  const char *pcBatchUid;
  int iRc;
  int iPend;
} sync_rt_job_st;

static int sync_roundtrip_db(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sync_rt_job_st *pstJ = (sync_rt_job_st *)pvU;
  const bf_sync_entity_reg_st *pstTaskReg = NULL;
  const bf_sync_entity_reg_st *pstBatchReg = NULL;
  char *pcParentJson = NULL;
  char *pcChildJson = NULL;
  char *pcBatchJson = NULL;
  dm_stmt_st *pstS = NULL;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  for (u32I = 0u; u32I < BF_SYNC_ENTITY_MAX; u32I++)
  {
    if (DM_FALSE == g_stSync.astEntities[u32I].bUsed)
      continue;
    if (0 == strcmp(g_stSync.astEntities[u32I].acType, "task"))
      pstTaskReg = &g_stSync.astEntities[u32I].stReg;
    else if (0 == strcmp(g_stSync.astEntities[u32I].acType, "task_batch"))
      pstBatchReg = &g_stSync.astEntities[u32I].stReg;
  }
  if ((NULL == pstTaskReg) || (NULL == pstBatchReg))
    return DM_NOT_FOUND;

  iRc = pstTaskReg->pfSerialize(pstDb, pstJ->pcParentUid, &pcParentJson, pstTaskReg->pvCtx);
  if (DM_OK == iRc)
    iRc = pstTaskReg->pfSerialize(pstDb, pstJ->pcChildUid, &pcChildJson, pstTaskReg->pvCtx);
  if (DM_OK == iRc)
    iRc = pstBatchReg->pfSerialize(pstDb, pstJ->pcBatchUid, &pcBatchJson, pstBatchReg->pvCtx);
  if (DM_OK != iRc)
    goto cleanup;

  /* Delete child, parent, and batch, then replay CHILD BEFORE PARENT (out-of-order!) */
  (void)dm_db_exec(pstDb, "DELETE FROM task_item; DELETE FROM task_batch;");
  iRc = pstTaskReg->pfApply(pstDb, pstJ->pcChildUid, pcChildJson, pstTaskReg->pvCtx);
  if (DM_OK != iRc)
    goto cleanup;
  /* Verify child already preserved verbatim_intent, ref_files, raw_metrics, blindspots even
     before parent arrived! */
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT parent_task_id, verbatim_intent, ref_files_json, "
                          "raw_metrics_json, blindspots_json FROM task_item WHERE task_uid=?1;",
                          &pstS))
  {
    iRc = DM_FAILD;
    goto cleanup;
  }
  (void)dm_db_bind_text(pstS, 1, pstJ->pcChildUid, -1);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcVi = dm_db_col_text(pstS, 1);
    const char *pcRf = dm_db_col_text(pstS, 2);
    const char *pcRm = dm_db_col_text(pstS, 3);
    const char *pcBl = dm_db_col_text(pstS, 4);
    if ((0 != dm_db_col_int64(pstS, 0)) || (NULL == strstr(pcVi, "EXACT-BOSS-INTENT")) ||
        (NULL == strstr(pcRf, "docs/spec.md")) || (NULL == strstr(pcRm, "\"passed\":142")) ||
        (NULL == strstr(pcBl, "win11_audio_pending")))
    {
      iRc = DM_FAILD;
    }
  }
  else
  {
    iRc = DM_NOT_FOUND;
  }
  dm_db_finalize(pstS);
  if (DM_OK != iRc)
    goto cleanup;

  /* Now replay parent, batch, and re-apply child -> parent_task_id resolves! */
  iRc = pstTaskReg->pfApply(pstDb, pstJ->pcParentUid, pcParentJson, pstTaskReg->pvCtx);
  if (DM_OK == iRc)
    iRc = pstBatchReg->pfApply(pstDb, pstJ->pcBatchUid, pcBatchJson, pstBatchReg->pvCtx);
  if (DM_OK == iRc)
    iRc = pstTaskReg->pfApply(pstDb, pstJ->pcChildUid, pcChildJson, pstTaskReg->pvCtx);
  if (DM_OK != iRc)
    goto cleanup;

  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT parent_task_id, verbatim_intent, ref_files_json "
                          "FROM task_batch WHERE batch_uid=?1;",
                          &pstS))
  {
    iRc = DM_FAILD;
    goto cleanup;
  }
  (void)dm_db_bind_text(pstS, 1, pstJ->pcBatchUid, -1);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    if ((dm_db_col_int64(pstS, 0) <= 0) ||
        (NULL == strstr(dm_db_col_text(pstS, 1), "EXACT-BOSS-INTENT")) ||
        (NULL == strstr(dm_db_col_text(pstS, 2), "docs/spec.md")))
    {
      iRc = DM_FAILD;
    }
  }
  else
  {
    iRc = DM_NOT_FOUND;
  }
  dm_db_finalize(pstS);

cleanup:
  dm_free_tag(pcParentJson);
  dm_free_tag(pcChildJson);
  dm_free_tag(pcBatchJson);
  return iRc;
}

static void sync_rt_done(dm_in int iRc, dm_io void *pvU)
{
  sync_rt_job_st *pstJ = (sync_rt_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPend--;
}

static int case_v921_01_downward_and_v921_02_upward(void)
{
  rpc_call_res_st stR;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int64 i64RootID = 0;
  int64 i64ChildID = 0;
  int64 i64Child2ID = 0;
  int64 i64BatchID = 0;
  int64 i64BatchTaskIDs[6];
  char acRootUid[64] = "";
  char acChildUid[64] = "";
  char acBatchUid[64] = "";
  char acReq[24576];
  char acIntent8192[BF_TASK_VERBATIM_INTENT_MAX + 1u];
  char acIntent8193[BF_TASK_VERBATIM_INTENT_MAX + 2u];
  char acBigDesc[13000];
  char acBigNote[3000];
  char acBigMetrics[4200];
  int iErr = DM_OK;
  int iRc = DM_OK;
  int i = 0;

  /* C-4 stack safety invariant */
  ASSERT_TRUE(sizeof(bf_task_item_st) <= 12800u);

  /* 0) Omitted subtask produces 0B verbatim prefix */
  memset(&g_stCap, 0, sizeof(g_stCap));
  iRc = rpc_call(BF_RPC_TASK_CREATE,
                 "{\"proj_id\":1,\"bot_id\":101,\"title\":\"Plain task\",\"desc\":\"just work\"}",
                 &stR);
  ASSERT_EQ(iRc, DM_OK);
  ASSERT_TRUE(g_stCap.u32DispatchCnt == 1u);
  ASSERT_TRUE(NULL == strstr(g_stCap.acLastDispatchBody, "[UPSTREAM_VERBATIM_INTENT"));
  rpc_res_free(&stR);

  /* 1) Boundary: 8193B verbatim_intent -> DM_RANGE (0 truncation) */
  memset(acIntent8193, 'A', BF_TASK_VERBATIM_INTENT_MAX + 1u);
  acIntent8193[BF_TASK_VERBATIM_INTENT_MAX + 1u] = '\0';
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":1,\"bot_id\":101,\"title\":\"TooLong\",\"verbatim_intent\":\"%s\"}",
                 acIntent8193);
  iRc = rpc_call(BF_RPC_TASK_CREATE, acReq, &stR);
  ASSERT_EQ(iRc, DM_RANGE);
  rpc_res_free(&stR);

  /* 2) ref_files path traversal ".." rejected DM_INVALID; >8 items rejected DM_RANGE */
  iRc = rpc_call(BF_RPC_TASK_CREATE,
                 "{\"proj_id\":1,\"bot_id\":101,\"title\":\"BadRef\","
                 "\"ref_files\":[\"../secret.txt\"]}",
                 &stR);
  ASSERT_EQ(iRc, DM_INVALID);
  rpc_res_free(&stR);
  iRc = rpc_call(BF_RPC_TASK_CREATE,
                 "{\"proj_id\":1,\"bot_id\":101,\"title\":\"TooManyRefs\","
                 "\"ref_files\":[\"a1\",\"a2\",\"a3\",\"a4\",\"a5\",\"a6\",\"a7\",\"a8\",\"a9\"]}",
                 &stR);
  ASSERT_EQ(iRc, DM_RANGE);
  rpc_res_free(&stR);

  /* 3) Root task with exact 8192B verbatim_intent + ref_files + huge desc -> pinned at byte 0 */
  memset(acIntent8192, 'X', BF_TASK_VERBATIM_INTENT_MAX);
  memcpy(acIntent8192, "EXACT-BOSS-INTENT:", 18u);
  memcpy(acIntent8192 + BF_TASK_VERBATIM_INTENT_MAX - 10u, ":TAIL-8192", 10u);
  acIntent8192[BF_TASK_VERBATIM_INTENT_MAX] = '\0';
  memset(acBigDesc, 'D', sizeof(acBigDesc) - 1u);
  acBigDesc[sizeof(acBigDesc) - 1u] = '\0';
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":1,\"bot_id\":101,\"title\":\"Root8192\","
                 "\"desc\":\"%s\",\"verbatim_intent\":\"%s\","
                 "\"ref_files\":[\"docs/spec.md\",\"src/a.c\"]}",
                 acBigDesc, acIntent8192);
  iRc = rpc_call(BF_RPC_TASK_CREATE, acReq, &stR);
  ASSERT_EQ(iRc, DM_OK);
  pstDoc = dm_json_read(stR.pcBody, stR.uLen, 8192u, &iErr);
  ASSERT_TRUE(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  i64RootID = dm_json_int(pstRoot, "/id", 0);
  bf_str_copy(acRootUid, sizeof(acRootUid), dm_json_str(pstRoot, "/task_uid", ""));
  dm_json_doc_free(pstDoc);
  rpc_res_free(&stR);
  ASSERT_TRUE(i64RootID > 0);
  ASSERT_TRUE(0 ==
              strncmp(g_stCap.acLastDispatchBody, "[UPSTREAM_VERBATIM_INTENT (READ-ONLY)]\n", 39u));
  ASSERT_TRUE(NULL != strstr(g_stCap.acLastDispatchBody, "EXACT-BOSS-INTENT:"));
  ASSERT_TRUE(NULL != strstr(g_stCap.acLastDispatchBody, ":TAIL-8192"));
  ASSERT_TRUE(NULL != strstr(g_stCap.acLastDispatchBody, "docs/spec.md"));
  ASSERT_TRUE(strlen(g_stCap.acLastDispatchBody) <= BF_TASK_WAKEUP_BODY_CAP);

  /* 4) Child via parent_task_id auto-inherits verbatim_intent byte-for-byte + union ref_files */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":1,\"bot_id\":102,\"parent_task_id\":%lld,\"title\":\"Child1\","
                 "\"ref_files\":[\"src/a.c\",\"src/b.c\"]}",
                 (long long)i64RootID);
  iRc = rpc_call(BF_RPC_TASK_CREATE, acReq, &stR);
  ASSERT_EQ(iRc, DM_OK);
  pstDoc = dm_json_read(stR.pcBody, stR.uLen, 8192u, &iErr);
  ASSERT_TRUE(NULL != pstDoc);
  i64ChildID = dm_json_int(dm_json_doc_root(pstDoc), "/id", 0);
  bf_str_copy(acChildUid, sizeof(acChildUid),
              dm_json_str(dm_json_doc_root(pstDoc), "/task_uid", ""));
  dm_json_doc_free(pstDoc);
  rpc_res_free(&stR);
  ASSERT_TRUE(i64ChildID > 0);
  ASSERT_TRUE(0 ==
              strncmp(g_stCap.acLastDispatchBody, "[UPSTREAM_VERBATIM_INTENT (READ-ONLY)]\n", 39u));
  ASSERT_TRUE(NULL != strstr(g_stCap.acLastDispatchBody, ":TAIL-8192"));
  ASSERT_TRUE(NULL != strstr(g_stCap.acLastDispatchBody, "src/b.c"));

  /* 5) Child via parent_task_uid inherits; mutating verbatim_intent rejected -208007 */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":1,\"bot_id\":102,\"parent_task_uid\":\"%s\",\"title\":\"ChildMut\","
                 "\"verbatim_intent\":\"TAMPERED\"}",
                 acRootUid);
  iRc = rpc_call(BF_RPC_TASK_CREATE, acReq, &stR);
  ASSERT_EQ(iRc, BF_TASK_E_INTENT_IMMUTABLE);
  rpc_res_free(&stR);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":1,\"bot_id\":102,\"parent_task_uid\":\"%s\",\"title\":\"ChildUid\"}",
                 acRootUid);
  iRc = rpc_call(BF_RPC_TASK_CREATE, acReq, &stR);
  ASSERT_EQ(iRc, DM_OK);
  pstDoc = dm_json_read(stR.pcBody, stR.uLen, 8192u, &iErr);
  i64Child2ID = dm_json_int(dm_json_doc_root(pstDoc), "/id", 0);
  dm_json_doc_free(pstDoc);
  rpc_res_free(&stR);
  ASSERT_TRUE(i64Child2ID > 0);

  /* 6) Missing / cross-project parent -> -208001 */
  iRc = rpc_call(BF_RPC_TASK_CREATE,
                 "{\"proj_id\":1,\"bot_id\":102,\"parent_task_id\":999999,\"title\":\"NoPar\"}",
                 &stR);
  ASSERT_EQ(iRc, BF_TASK_E_NOT_FOUND);
  rpc_res_free(&stR);
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":2,\"bot_id\":201,\"parent_task_id\":%lld,\"title\":\"CrossProj\"}",
                 (long long)i64RootID);
  iRc = rpc_call(BF_RPC_TASK_CREATE, acReq, &stR);
  ASSERT_EQ(iRc, BF_TASK_E_NOT_FOUND);
  rpc_res_free(&stR);

  /* 7) 6152 task.update immutability matrix */
  (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"title\":\"Child1Renamed\"}",
                 (long long)i64ChildID);
  ASSERT_EQ(rpc_call(BF_RPC_TASK_UPDATE, acReq, &stR), DM_OK);
  rpc_res_free(&stR);

  (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"verbatim_intent\":\"%s\"}",
                 (long long)i64ChildID, acIntent8192);
  ASSERT_EQ(rpc_call(BF_RPC_TASK_UPDATE, acReq, &stR), DM_OK);
  rpc_res_free(&stR);

  (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"verbatim_intent\":\"\"}",
                 (long long)i64ChildID);
  ASSERT_EQ(rpc_call(BF_RPC_TASK_UPDATE, acReq, &stR), BF_TASK_E_INTENT_IMMUTABLE);
  rpc_res_free(&stR);

  (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"verbatim_intent\":\"CHANGED\"}",
                 (long long)i64ChildID);
  ASSERT_EQ(rpc_call(BF_RPC_TASK_UPDATE, acReq, &stR), BF_TASK_E_INTENT_IMMUTABLE);
  rpc_res_free(&stR);

  (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"parent_task_id\":0}", (long long)i64ChildID);
  ASSERT_EQ(rpc_call(BF_RPC_TASK_UPDATE, acReq, &stR), BF_TASK_E_INTENT_IMMUTABLE);
  rpc_res_free(&stR);

  /* ref_files drop -> -208007; append-only -> DM_OK */
  (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"ref_files\":[\"docs/spec.md\"]}",
                 (long long)i64ChildID);
  ASSERT_EQ(rpc_call(BF_RPC_TASK_UPDATE, acReq, &stR), BF_TASK_E_INTENT_IMMUTABLE);
  rpc_res_free(&stR);

  (void)snprintf(
      acReq, sizeof(acReq),
      "{\"id\":%lld,\"ref_files\":[\"docs/spec.md\",\"src/a.c\",\"src/b.c\",\"src/c.c\"]}",
      (long long)i64ChildID);
  ASSERT_EQ(rpc_call(BF_RPC_TASK_UPDATE, acReq, &stR), DM_OK);
  rpc_res_free(&stR);

  /* 8) V-921-02: 6147 task.submit validation + verbatim persistence & wakeup + 6145 task.list */
  (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"raw_metrics\":[1,2]}",
                 (long long)i64ChildID);
  ASSERT_EQ(rpc_call(BF_RPC_TASK_SUBMIT, acReq, &stR), DM_INVALID);
  rpc_res_free(&stR);

  (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"blindspots\":{\"a\":1}}",
                 (long long)i64ChildID);
  ASSERT_EQ(rpc_call(BF_RPC_TASK_SUBMIT, acReq, &stR), DM_INVALID);
  rpc_res_free(&stR);

  memset(acBigMetrics, 'm', 4100u);
  acBigMetrics[4100u] = '\0';
  (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"raw_metrics\":{\"k\":\"%s\"}}",
                 (long long)i64ChildID, acBigMetrics);
  ASSERT_EQ(rpc_call(BF_RPC_TASK_SUBMIT, acReq, &stR), DM_RANGE);
  rpc_res_free(&stR);

  (void)snprintf(
      acReq, sizeof(acReq),
      "{\"id\":%lld,\"note\":\"done clean\","
      "\"raw_metrics\":{\"passed\":142,\"failed\":0,\"leak_bytes\":0},"
      "\"blindspots\":[\"win11_audio_pending\",{\"scope\":\"mobile\",\"note\":\"pending\"}]}",
      (long long)i64ChildID);
  ASSERT_EQ(rpc_call(BF_RPC_TASK_SUBMIT, acReq, &stR), DM_OK);
  rpc_res_free(&stR);
  ASSERT_TRUE(NULL != strstr(g_stCap.acLastSubmitBody, "raw_metrics: {\"passed\":142"));
  ASSERT_TRUE(NULL != strstr(g_stCap.acLastSubmitBody, "win11_audio_pending"));

  /* Verify 6145 task.list returns all 5 fields verbatim */
  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":1,\"task_id\":%lld}", (long long)i64ChildID);
  ASSERT_EQ(rpc_call(BF_RPC_TASK_LIST, acReq, &stR), DM_OK);
  ASSERT_TRUE(NULL != strstr(stR.pcBody, "\"parent_task_id\":"));
  ASSERT_TRUE(NULL != strstr(stR.pcBody, "EXACT-BOSS-INTENT:"));
  ASSERT_TRUE(NULL != strstr(stR.pcBody, "src/c.c"));
  ASSERT_TRUE(NULL != strstr(stR.pcBody, "\"passed\":142"));
  ASSERT_TRUE(NULL != strstr(stR.pcBody, "win11_audio_pending"));
  rpc_res_free(&stR);

  /* 9) 6-worker batch create inheriting parent intent + 12288B rollup trimming submit_note first */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":1,\"title\":\"Batch6\",\"mode\":\"ALL\",\"wakeup_bot_id\":101,"
                 "\"parent_task_id\":%lld,"
                 "\"tasks\":["
                 "{\"title\":\"W1\",\"bot_id\":102},{\"title\":\"W2\",\"bot_id\":102},"
                 "{\"title\":\"W3\",\"bot_id\":102},{\"title\":\"W4\",\"bot_id\":102},"
                 "{\"title\":\"W5\",\"bot_id\":102},{\"title\":\"W6\",\"bot_id\":102}]}",
                 (long long)i64RootID);
  ASSERT_EQ(rpc_call(BF_RPC_TASK_BATCH_CREATE, acReq, &stR), DM_OK);
  pstDoc = dm_json_read(stR.pcBody, stR.uLen, 16384u, &iErr);
  ASSERT_TRUE(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  i64BatchID = dm_json_int(pstRoot, "/batch_id", 0);
  bf_str_copy(acBatchUid, sizeof(acBatchUid), dm_json_str(pstRoot, "/batch_uid", ""));
  for (i = 0; i < 6; i++)
  {
    char acPtr[32];
    (void)snprintf(acPtr, sizeof(acPtr), "/task_ids/%d", i);
    i64BatchTaskIDs[i] = dm_json_int(pstRoot, acPtr, 0);
    ASSERT_TRUE(i64BatchTaskIDs[i] > 0);
  }
  dm_json_doc_free(pstDoc);
  rpc_res_free(&stR);
  ASSERT_TRUE(i64BatchID > 0);

  memset(acBigNote, 'N', 2400u);
  acBigNote[2400u] = '\0';
  for (i = 0; i < 6; i++)
  {
    if (i < 3)
    {
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"id\":%lld,\"note\":\"%s\","
                     "\"raw_metrics\":{\"worker\":%d,\"passed\":100},"
                     "\"blindspots\":[\"risk_w%d\"]}",
                     (long long)i64BatchTaskIDs[i], acBigNote, i + 1, i + 1);
    }
    else
    {
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"id\":%lld,\"note\":\"%s\","
                     "\"raw_metrics\":{\"worker\":%d,\"passed\":100},\"blindspots\":[]}",
                     (long long)i64BatchTaskIDs[i], acBigNote, i + 1);
    }
    ASSERT_EQ(rpc_call(BF_RPC_TASK_SUBMIT, acReq, &stR), DM_OK);
    rpc_res_free(&stR);
  }
  ASSERT_EQ(g_stCap.u32BatchReviewCnt, 1u);
  ASSERT_TRUE(NULL != strstr(g_stCap.acLastBatchSummary, "blindspots_nonempty_tasks=3/6"));
  ASSERT_TRUE(NULL != strstr(g_stCap.acLastBatchSummary, "\"worker\":1,\"passed\":100"));
  ASSERT_TRUE(NULL != strstr(g_stCap.acLastBatchSummary, "\"worker\":6,\"passed\":100"));
  ASSERT_TRUE(NULL != strstr(g_stCap.acLastBatchSummary, "risk_w1"));
  ASSERT_TRUE(NULL != strstr(g_stCap.acLastBatchSummary, "risk_w3"));
  ASSERT_TRUE(strlen(g_stCap.acLastBatchSummary) <= BF_TASK_BATCH_ROLLUP_CAP);

  /* 10) Closed parent check (-208002) + auto-retirement (0 writes to chat_mem) */
  (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld}", (long long)i64ChildID);
  ASSERT_EQ(rpc_call(BF_RPC_TASK_ACCEPT, acReq, &stR), DM_OK);
  rpc_res_free(&stR);
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":1,\"bot_id\":102,\"parent_task_id\":%lld,\"title\":\"AfterClose\"}",
                 (long long)i64ChildID);
  ASSERT_EQ(rpc_call(BF_RPC_TASK_CREATE, acReq, &stR), BF_TASK_E_BAD_STATE);
  rpc_res_free(&stR);
  ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_mem_global;"), 0);
  ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_mem_bot;"), 0);

  /* 11) LAN sync round-trip (child-before-parent out-of-order!) */
  {
    sync_rt_job_st stSync = {acRootUid, acChildUid, acBatchUid, DM_OK, 1};
    ASSERT_EQ(dm_db_submit(sync_roundtrip_db, sync_rt_done, &stSync), DM_OK);
    wait_pending(&stSync.iPend);
    ASSERT_EQ(stSync.iRc, DM_OK);
  }

  /* 12) MCP registry schema verification (BF-921 fields present, 0 private domain leakage) */
  {
    bf_mcp_tool_meta_st astTools[BF_MCP_BUILTIN_TOOL_COUNT];
    uint32 u32Cnt = 0u;
    uint32 u32I = 0u;
    int iFound = 0;
    ASSERT_EQ(bf_mcp_tools_list(astTools, BF_MCP_BUILTIN_TOOL_COUNT, &u32Cnt), DM_OK);
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      const char *pcN = astTools[u32I].pcName;
      const char *pcS = astTools[u32I].pcInputSchemaJson;
      if ((0 == strcmp(pcN, "botflow_task_create")) ||
          (0 == strcmp(pcN, "botflow_task_batch_create")))
      {
        ASSERT_TRUE(NULL != pcS);
        ASSERT_TRUE(NULL != strstr(pcS, "\"parent_task_id\""));
        ASSERT_TRUE(NULL != strstr(pcS, "\"parent_task_uid\""));
        ASSERT_TRUE(NULL != strstr(pcS, "\"verbatim_intent\""));
        ASSERT_TRUE(NULL != strstr(pcS, "\"ref_files\""));
        iFound++;
      }
      else if (0 == strcmp(pcN, "botflow_task_submit"))
      {
        ASSERT_TRUE(NULL != pcS);
        ASSERT_TRUE(NULL != strstr(pcS, "\"raw_metrics\""));
        ASSERT_TRUE(NULL != strstr(pcS, "\"blindspots\""));
        iFound++;
      }
    }
    ASSERT_EQ(iFound, 3);
  }

  return 0;
}

int main(void)
{
  char acDir[512];
  char acDb[600];
  bf_biz_task_hooks_st stHooks;
  bf_api_local_rpc_opt_st stRpcOpt;
  int iRc = 0;
  int iD = 0;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  ASSERT_EQ(bf_test_db_fixture_make_dir("bf921", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf921.db", acDir);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_sync_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_workspace_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnTaskDispatchedDetail = on_hook_dispatch_detail;
  stHooks.pfOnTaskSubmitted = on_hook_submitted;
  stHooks.pfOnBatchReviewReady = on_hook_batch_review;
  ASSERT_EQ(bf_biz_task_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  ASSERT_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);

  /* Seed 2 projects + bots */
  ASSERT_EQ(exec_sql("INSERT INTO chat_proj(id, proj_uid, name, manager_bot_id, created_ms, "
                     "updated_ms) VALUES "
                     "(1,'prj_1','P1',101,1,1),(2,'prj_2','P2',201,1,1);"
                     "INSERT INTO chat_bot(id, bot_uid, proj_id, name, created_ms, "
                     "updated_ms) VALUES "
                     "(101,'bot_101',1,'Foreman',1,1),"
                     "(102,'bot_102',1,'Worker',1,1),"
                     "(201,'bot_201',2,'Other',1,1);"),
            DM_OK);

  iRc = case_v921_01_downward_and_v921_02_upward();

  bf_api_local_rpc_fini();
  drain_loop();
  bf_biz_task_fini();
  task__uid_cache_reset();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  dm_db_close();
  drain_loop();
  for (iD = 0; iD < 8; iD++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  if (0 == iRc)
  {
    if (0u != dm_mem_leaked_bytes())
    {
      dm_mem_dump();
    }
    ASSERT_EQ(dm_mem_leaked_bytes(), 0);
    printf("ALL BF-921 TESTS PASSED (V-921-01 + V-921-02, leak=0)\n");
  }
  return iRc;
}
