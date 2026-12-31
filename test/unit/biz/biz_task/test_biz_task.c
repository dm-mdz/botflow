/**
 ******************************************************************************
 * @file    test_biz_task.c
 * @brief   B3 任务看板、并行批次、待定决策、定时日程与暂停态单元测试
 *          （覆盖 TC-CLI-038 ~ 041, 069 ~ 072 后端核心逻辑、M4/M5 联调与 0 内存泄漏）。
 ******************************************************************************
 */

#include <dm.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/task/bf_biz_task.h"
#include "biz/task/bf_biz_task_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_svc_push.h"
extern int bf_svc_push_sub_add(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32TopicMask);
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

extern int bf_task_batch_get(dm_in int64 i64BatchID, dm_in bf_task_batch_get_cb pfDone,
                             dm_io void *pvUser);
extern uint32 sched_active_count(dm_in bf_sched_scope_et eScope);

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);          \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ_INT(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    int64 _va = (int64)(a);                                                                        \
    int64 _vb = (int64)(b);                                                                        \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a,            \
              (long long)_va, #b, (long long)_vb);                                                 \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

static void wait_until_done(const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void drain_loop(void)
{
  int i = 0;
  for (i = 0; i < 8; i++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static void make_temp_dir(const char *pcTag, char *pcOut, size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8Rand[4];

  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ_INT(dm_os_tmpdir(acTmp, &uLen), 0);
  memset(au8Rand, 0, sizeof(au8Rand));
  ASSERT_EQ_INT(dm_crypto_random(au8Rand, sizeof(au8Rand)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf_p3a_tk_%s_%u_%02x%02x%02x%02x", acTmp, pcTag,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  ASSERT_EQ_INT(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

/* ======================== 异步状态收集与 Mock 钩子 ======================== */

typedef struct test_tk_ctx
{
  int iPending;
  int iRc;
  bf_task_create_res_st stCreate;
  bf_task_item_st stItem;
  bf_task_accept_res_st stAccept;
  bf_task_reject_res_st stReject;
  bf_task_batch_create_res_st stBatchCreate;
  bf_task_batch_st stBatch;
  bf_task_decision_create_res_st stDecCreate;
  bf_task_schedule_upsert_res_st stSchedUpsert;
  bf_task_pause_res_st stPause;
  uint32 u32ListCount;
  bf_task_item_st astList[16];
  uint32 u32PausedScopeCount;
  bf_task_pause_scope_st astPausedScopes[16];
  uint32 u32DecCount;
  bf_task_decision_st astDecList[16];
  uint32 u32SchedCount;
  bf_task_schedule_st astSchedList[16];
} test_tk_ctx_st;

static void on_op_done(dm_in int iRc, dm_io void *pvUser)
{
  test_tk_ctx_st *pstC = (test_tk_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending--;
}

static void on_create_done(dm_in int iRc, dm_in const bf_task_create_res_st *pstRes,
                           dm_io void *pvUser)
{
  test_tk_ctx_st *pstC = (test_tk_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
  {
    pstC->stCreate = *pstRes;
  }
  pstC->iPending--;
}

static void on_item_done(dm_in int iRc, dm_in const bf_task_item_st *pstTask, dm_io void *pvUser)
{
  test_tk_ctx_st *pstC = (test_tk_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstTask)
  {
    pstC->stItem = *pstTask;
  }
  pstC->iPending--;
}

static void on_list_done(dm_in int iRc, dm_in const bf_task_list_res_st *pstRes, dm_io void *pvUser)
{
  test_tk_ctx_st *pstC = (test_tk_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->u32ListCount = 0u;
  pstC->u32PausedScopeCount = 0u;
  if (NULL != pstRes)
  {
    uint32 u32N = (pstRes->u32Count < 16u) ? pstRes->u32Count : 16u;
    uint32 u32P = (pstRes->u32PausedScopeCount < 16u) ? pstRes->u32PausedScopeCount : 16u;
    pstC->u32ListCount = pstRes->u32Count;
    pstC->u32PausedScopeCount = pstRes->u32PausedScopeCount;
    if ((u32N > 0u) && (NULL != pstRes->pstItems))
    {
      memcpy(pstC->astList, pstRes->pstItems, (size_t)u32N * sizeof(bf_task_item_st));
    }
    if ((u32P > 0u) && (NULL != pstRes->pstPausedScopes))
    {
      memcpy(pstC->astPausedScopes, pstRes->pstPausedScopes,
             (size_t)u32P * sizeof(bf_task_pause_scope_st));
    }
  }
  pstC->iPending--;
}

static void on_accept_done(dm_in int iRc, dm_in const bf_task_accept_res_st *pstRes,
                           dm_io void *pvUser)
{
  test_tk_ctx_st *pstC = (test_tk_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
  {
    pstC->stAccept = *pstRes;
  }
  pstC->iPending--;
}

static void on_reject_done(dm_in int iRc, dm_in const bf_task_reject_res_st *pstRes,
                           dm_io void *pvUser)
{
  test_tk_ctx_st *pstC = (test_tk_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
  {
    pstC->stReject = *pstRes;
  }
  pstC->iPending--;
}

static void on_batch_create_done(dm_in int iRc, dm_in const bf_task_batch_create_res_st *pstRes,
                                 dm_io void *pvUser)
{
  test_tk_ctx_st *pstC = (test_tk_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
  {
    pstC->stBatchCreate = *pstRes;
  }
  pstC->iPending--;
}

static void on_batch_get_done(dm_in int iRc, dm_in const bf_task_batch_st *pstBatch,
                              dm_io void *pvUser)
{
  test_tk_ctx_st *pstC = (test_tk_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstBatch)
  {
    pstC->stBatch = *pstBatch;
  }
  pstC->iPending--;
}

static void on_dec_create_done(dm_in int iRc, dm_in const bf_task_decision_create_res_st *pstRes,
                               dm_io void *pvUser)
{
  test_tk_ctx_st *pstC = (test_tk_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
  {
    pstC->stDecCreate = *pstRes;
  }
  pstC->iPending--;
}

static void on_dec_list_done(dm_in int iRc, dm_in const bf_task_decision_list_res_st *pstRes,
                             dm_io void *pvUser)
{
  test_tk_ctx_st *pstC = (test_tk_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->u32DecCount = 0u;
  if (NULL != pstRes)
  {
    uint32 u32N = (pstRes->u32Count < 16u) ? pstRes->u32Count : 16u;
    pstC->u32DecCount = pstRes->u32Count;
    if ((u32N > 0u) && (NULL != pstRes->pstItems))
    {
      memcpy(pstC->astDecList, pstRes->pstItems, (size_t)u32N * sizeof(bf_task_decision_st));
    }
  }
  pstC->iPending--;
}

static void on_sched_upsert_done(dm_in int iRc, dm_in const bf_task_schedule_upsert_res_st *pstRes,
                                 dm_io void *pvUser)
{
  test_tk_ctx_st *pstC = (test_tk_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
  {
    pstC->stSchedUpsert = *pstRes;
  }
  pstC->iPending--;
}

static void on_sched_list_done(dm_in int iRc, dm_in const bf_task_schedule_list_res_st *pstRes,
                               dm_io void *pvUser)
{
  test_tk_ctx_st *pstC = (test_tk_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->u32SchedCount = 0u;
  if (NULL != pstRes)
  {
    uint32 u32N = (pstRes->u32Count < 16u) ? pstRes->u32Count : 16u;
    pstC->u32SchedCount = pstRes->u32Count;
    if ((u32N > 0u) && (NULL != pstRes->pstItems))
    {
      memcpy(pstC->astSchedList, pstRes->pstItems, (size_t)u32N * sizeof(bf_task_schedule_st));
    }
  }
  pstC->iPending--;
}

static void on_pause_done(dm_in int iRc, dm_in const bf_task_pause_res_st *pstRes,
                          dm_io void *pvUser)
{
  test_tk_ctx_st *pstC = (test_tk_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
  {
    pstC->stPause = *pstRes;
  }
  pstC->iPending--;
}

typedef struct mock_tk_hooks
{
  int iDispatchedCnt;
  int64 i64LastDispatchedTask;
  int iSubmittedCnt;
  int iRejectedCnt;
  char acLastRejectReason[256];
  int iBatchDoneCnt;
  int64 i64LastBatchWakeupBot;
  bool_t bLastBatchTimedOut;
  int iDecResolvedCnt;
  char acLastDecOpt[64];
  bool_t bLastDecExpired;
  int iSchedFireCnt;
  bool_t bLastSchedRunNow;
  int iResumedCnt;
} mock_tk_hooks_st;

static void mock_on_dispatched(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                               dm_in int64 i64AssigneeBotID, dm_in const char *pcTitle,
                               dm_io void *pvUser)
{
  mock_tk_hooks_st *pstM = (mock_tk_hooks_st *)pvUser;
  (void)i64ProjID;
  (void)i64AssigneeBotID;
  (void)pcTitle;
  pstM->iDispatchedCnt++;
  pstM->i64LastDispatchedTask = i64TaskID;
}

static void mock_on_submitted(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                              dm_in int64 i64AssigneeBotID, dm_in const char *pcSubmitNote,
                              dm_io void *pvUser)
{
  mock_tk_hooks_st *pstM = (mock_tk_hooks_st *)pvUser;
  (void)i64TaskID;
  (void)i64ProjID;
  (void)i64AssigneeBotID;
  (void)pcSubmitNote;
  pstM->iSubmittedCnt++;
}

static void mock_on_rejected(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                             dm_in int64 i64AssigneeBotID, dm_in const char *pcReason,
                             dm_in int32 i32RejectCount, dm_io void *pvUser)
{
  mock_tk_hooks_st *pstM = (mock_tk_hooks_st *)pvUser;
  (void)i64TaskID;
  (void)i64ProjID;
  (void)i64AssigneeBotID;
  (void)i32RejectCount;
  pstM->iRejectedCnt++;
  (void)snprintf(pstM->acLastRejectReason, sizeof(pstM->acLastRejectReason), "%s", pcReason);
}

static void mock_on_batch_done(dm_in int64 i64BatchID, dm_in int64 i64ProjID,
                               dm_in int64 i64WakeupBotID, dm_in bool_t bTimedOut,
                               dm_in int32 i32DoneCnt, dm_in int32 i32TotalCnt, dm_io void *pvUser)
{
  mock_tk_hooks_st *pstM = (mock_tk_hooks_st *)pvUser;
  (void)i64BatchID;
  (void)i64ProjID;
  (void)i32DoneCnt;
  (void)i32TotalCnt;
  pstM->iBatchDoneCnt++;
  pstM->i64LastBatchWakeupBot = i64WakeupBotID;
  pstM->bLastBatchTimedOut = bTimedOut;
}

static void mock_on_dec_resolved(dm_in int64 i64DecisionID, dm_in int64 i64ProjID,
                                 dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                 dm_in const char *pcAnswerOpt, dm_in const char *pcAnswerNote,
                                 dm_in bool_t bExpired, dm_io void *pvUser)
{
  mock_tk_hooks_st *pstM = (mock_tk_hooks_st *)pvUser;
  (void)i64DecisionID;
  (void)i64ProjID;
  (void)i64ConvID;
  (void)i64BotID;
  (void)pcAnswerNote;
  pstM->iDecResolvedCnt++;
  (void)snprintf(pstM->acLastDecOpt, sizeof(pstM->acLastDecOpt), "%s", pcAnswerOpt);
  pstM->bLastDecExpired = bExpired;
}

static void mock_on_sched_fire(dm_in int64 i64SchedID, dm_in int64 i64ProjID, dm_in int64 i64BotID,
                               dm_in const char *pcPrompt, dm_in bool_t bRunNow, dm_io void *pvUser)
{
  mock_tk_hooks_st *pstM = (mock_tk_hooks_st *)pvUser;
  (void)i64SchedID;
  (void)i64ProjID;
  (void)i64BotID;
  (void)pcPrompt;
  pstM->iSchedFireCnt++;
  pstM->bLastSchedRunNow = bRunNow;
}

static int64 mock_cancel_turn(dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)pvUser;
  return 700 + i64BotID;
}

static void mock_on_resumed(dm_in const char *pcScopeType, dm_in const char *pcScopeID,
                            dm_in int64 i64ProjID, dm_io void *pvUser)
{
  mock_tk_hooks_st *pstM = (mock_tk_hooks_st *)pvUser;
  (void)pcScopeType;
  (void)pcScopeID;
  (void)i64ProjID;
  pstM->iResumedCnt++;
}

/* 辅助 DB 探针：核验 M4 sec_gate_pending 联动状态 */
typedef struct m4_probe_ctx
{
  int iPending;
  char acTodoID[65];
  char acKind[32];
  char acStatus[32];
  char acAnswerJson[512];
} m4_probe_ctx_st;

static int probe_m4_todo_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  m4_probe_ctx_st *pstP = (m4_probe_ctx_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;

  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT kind, status, answer_json FROM sec_gate_pending WHERE todo_id=?1;",
                 &pstStmt))
  {
    (void)dm_db_bind_text(pstStmt, 1, pstP->acTodoID, -1);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      const char *pcK = dm_db_col_text(pstStmt, 0);
      const char *pcS = dm_db_col_text(pstStmt, 1);
      const char *pcA = dm_db_col_text(pstStmt, 2);
      if (NULL != pcK)
      {
        (void)snprintf(pstP->acKind, sizeof(pstP->acKind), "%s", pcK);
      }
      if (NULL != pcS)
      {
        (void)snprintf(pstP->acStatus, sizeof(pstP->acStatus), "%s", pcS);
      }
      if (NULL != pcA)
      {
        (void)snprintf(pstP->acAnswerJson, sizeof(pstP->acAnswerJson), "%s", pcA);
      }
    }
    dm_db_finalize(pstStmt);
  }
  return DM_OK;
}

static void probe_m4_todo_done(dm_in int iRc, dm_io void *pvUser)
{
  m4_probe_ctx_st *pstP = (m4_probe_ctx_st *)pvUser;
  (void)iRc;
  pstP->iPending--;
}

/* ======================== 测试用例 1：Cron 与 every:<N>s 表达式校验 ======================== */

static void test_cron_and_every_validator(void)
{
  int64 i64Next = 0;
  uint32 u32Interval = 0u;
  int64 i64Base = 1764820800000LL; /* 2025-12-04 04:00:00 UTC */

  /* 非法间隔与非法 Cron 返 DM_INVALID(-100001) */
  ASSERT_EQ_INT(bf_task_sched_validate_expr("every:30s", i64Base, &i64Next, &u32Interval),
                DM_INVALID);
  ASSERT_EQ_INT(bf_task_sched_validate_expr("every:59s", i64Base, &i64Next, &u32Interval),
                DM_INVALID);
  ASSERT_EQ_INT(bf_task_sched_validate_expr("every:abcs", i64Base, &i64Next, &u32Interval),
                DM_INVALID);
  ASSERT_EQ_INT(bf_task_sched_validate_expr("99 * * * *", i64Base, &i64Next, &u32Interval),
                DM_INVALID);
  ASSERT_EQ_INT(bf_task_sched_validate_expr("0 25 * * *", i64Base, &i64Next, &u32Interval),
                DM_INVALID);
  ASSERT_EQ_INT(bf_task_sched_validate_expr("0 9 * *", i64Base, &i64Next, &u32Interval),
                DM_INVALID);
  ASSERT_EQ_INT(bf_task_sched_validate_expr("*/0 * * * *", i64Base, &i64Next, &u32Interval),
                DM_INVALID);

  /* 合法 every:60s 与标准 5 段 Cron */
  ASSERT_EQ_INT(bf_task_sched_validate_expr("every:60s", i64Base, &i64Next, &u32Interval), DM_OK);
  ASSERT_EQ_INT(u32Interval, 60);
  ASSERT_EQ_INT(i64Next, i64Base + 60000LL);

  ASSERT_EQ_INT(bf_task_sched_validate_expr("0 9 * * *", i64Base, &i64Next, &u32Interval), DM_OK);
  ASSERT_TRUE(i64Next > i64Base);
  {
    time_t tNext = (time_t)(i64Next / 1000LL);
    struct tm *pstLoc = localtime(&tNext);
    ASSERT_TRUE(NULL != pstLoc);
    ASSERT_EQ_INT(pstLoc->tm_hour, 9);
    ASSERT_EQ_INT(pstLoc->tm_min, 0);
  }

  /* TC-L1-33: 显式时区覆盖（基准 2025-12-04 04:00:00 UTC = 1764820800000） */
  {
    int64 i64Ref = 1764820800000LL;
    ASSERT_EQ_INT(bf_task_sched_validate_expr_tz("0 9 * * *", "UTC", i64Ref, &i64Next, NULL),
                  DM_OK);
    ASSERT_EQ_INT(i64Next, 1764838800000LL); /* 2025-12-04 09:00:00 UTC */

    ASSERT_EQ_INT(
        bf_task_sched_validate_expr_tz("0 9 * * *", "America/Los_Angeles", i64Ref, &i64Next, NULL),
        DM_OK);
    ASSERT_EQ_INT(i64Next, 1764867600000LL); /* 2025-12-04 17:00:00 UTC (PST 09:00) */

    ASSERT_EQ_INT(bf_task_sched_validate_expr_tz("0 9 * * *", "-08:00", i64Ref, &i64Next, NULL),
                  DM_OK);
    ASSERT_EQ_INT(i64Next, 1764867600000LL);

    ASSERT_EQ_INT(
        bf_task_sched_validate_expr_tz("0 9 * * *", "Asia/Shanghai", i64Ref, &i64Next, NULL),
        DM_OK);
    ASSERT_EQ_INT(i64Next, 1764896400000LL); /* 2025-12-05 01:00:00 UTC (CST 次日 09:00) */

    ASSERT_EQ_INT(bf_task_sched_validate_expr_tz("0 9 * * *", "+08:00", i64Ref, &i64Next, NULL),
                  DM_OK);
    ASSERT_EQ_INT(i64Next, 1764896400000LL);

    ASSERT_EQ_INT(bf_task_sched_validate_expr_tz("30 23 * * 1-5", "UTC", i64Ref, &i64Next, NULL),
                  DM_OK);
    ASSERT_EQ_INT(i64Next, 1764891000000LL); /* 2025-12-04 23:30:00 UTC (Thu) */

    ASSERT_EQ_INT(
        bf_task_sched_validate_expr_tz("0 9 * * *", "Invalid/Zone_XYZ", i64Ref, &i64Next, NULL),
        DM_INVALID);
  }

  ASSERT_EQ_INT(bf_task_sched_validate_expr("*/15 8-18 * * 1-5", i64Base, &i64Next, &u32Interval),
                DM_OK);
  ASSERT_TRUE(i64Next > i64Base);

  printf("[PASS] B3 Cron & every:<N>s validator + TC-L1-33 TZ matrix\n");
}

/* ======================== 测试用例 2：B3 全链路状态机/DAG/批次/决策/定时/暂停
 * ======================== */

typedef struct task_push_cap
{
  uint32 u32TaskEvents;
  char acLastTaskJson[2048];
  uint32 u32TodoEvents;
  char acLastTodoJson[2048];
} task_push_cap_st;

static int on_task_push_capture(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                                dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  task_push_cap_st *pstCap = (task_push_cap_st *)pvUser;
  (void)u64ConnID;
  if ((7u == u16TopicID) && (NULL != pstCap) && (NULL != pvJson) && (u32Len > 0u))
  {
    size_t uCp = (u32Len < (sizeof(pstCap->acLastTaskJson) - 1u))
                     ? (size_t)u32Len
                     : (sizeof(pstCap->acLastTaskJson) - 1u);
    memcpy(pstCap->acLastTaskJson, pvJson, uCp);
    pstCap->acLastTaskJson[uCp] = '\0';
    pstCap->u32TaskEvents++;
  }
  else if ((8u == u16TopicID) && (NULL != pstCap) && (NULL != pvJson) && (u32Len > 0u))
  {
    size_t uCp = (u32Len < (sizeof(pstCap->acLastTodoJson) - 1u))
                     ? (size_t)u32Len
                     : (sizeof(pstCap->acLastTodoJson) - 1u);
    memcpy(pstCap->acLastTodoJson, pvJson, uCp);
    pstCap->acLastTodoJson[uCp] = '\0';
    pstCap->u32TodoEvents++;
  }
  return DM_OK;
}

static void test_task_full_lifecycle(void)
{
  char acBase[384];
  char acDbPath[512];
  mock_tk_hooks_st stMock;
  bf_biz_task_hooks_st stHooks;
  bf_svc_sec_hooks_st stSecHooks;
  bf_svc_sync_opt_st stSyncOpt;
  test_tk_ctx_st stCtx;
  int64 i64T1 = 0;
  int64 i64T2 = 0;
  int64 i64T3 = 0;
  int64 i64BatchQuorum = 0;
  int64 i64BatchAll = 0;
  int64 ai64QTasks[3] = {0, 0, 0};
  int64 ai64ATasks[2] = {0, 0};
  int64 i64Dec1 = 0;
  int64 i64DecExp = 0;
  char acTodo1[65];
  char acTodoExp[65];
  int64 i64Sched1 = 0;
  int64 i64OrigNextRun = 0;
  char acReasonBuf[256];

  make_temp_dir("full", acBase, sizeof(acBase));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/botflow.db", acBase);

  test_cron_and_every_validator();

  memset(&stMock, 0, sizeof(stMock));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnTaskDispatched = mock_on_dispatched;
  stHooks.pfOnTaskSubmitted = mock_on_submitted;
  stHooks.pfOnTaskRejected = mock_on_rejected;
  stHooks.pfOnBatchDone = mock_on_batch_done;
  stHooks.pfOnDecisionResolved = mock_on_dec_resolved;
  stHooks.pfOnScheduleFire = mock_on_sched_fire;
  stHooks.pfCancelActiveTurn = mock_cancel_turn;
  stHooks.pfOnResumed = mock_on_resumed;
  stHooks.pvUser = &stMock;

  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acBase;
  stSecHooks.bIsolatedSecrets = DM_TRUE;

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_primary";
  stSyncOpt.u32DebounceMs = 50u;

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(&stSyncOpt), DM_OK);
  ASSERT_EQ_INT(bf_svc_sec_init(&stSecHooks), DM_OK);
  ASSERT_EQ_INT(bf_biz_task_init(&stHooks), DM_OK);
  /* 幂等二次迁移必须返 DM_OK */
  ASSERT_EQ_INT(bf_biz_task_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 1. 任务创建与 DAG 链：T1 <- T2 <- T3 */
  {
    bf_task_create_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.i64ProjID = 2;
    stReq.i64AssigneeBotID = 2;
    stReq.pcTitle = "Task 1";
    stReq.pcStage = "架构";

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_create(&stReq, on_create_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    i64T1 = stCtx.stCreate.i64ID;
    ASSERT_EQ_INT(stMock.iDispatchedCnt, 1);

    stReq.i64AssigneeBotID = 3;
    stReq.i64UpstreamID = i64T1;
    stReq.pcTitle = "Task 2";
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_create(&stReq, on_create_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    i64T2 = stCtx.stCreate.i64ID;
    /* 有未验收上游，暂不派发 */
    ASSERT_EQ_INT(stMock.iDispatchedCnt, 1);

    stReq.i64UpstreamID = i64T2;
    stReq.pcTitle = "Task 3";
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_create(&stReq, on_create_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    i64T3 = stCtx.stCreate.i64ID;
  }

  /* 2. DAG 防环：自环与多跳环均精确返 BF_TASK_E_CYCLE(-208003) */
  {
    bf_task_update_req_st stUpd;
    memset(&stUpd, 0, sizeof(stUpd));
    stUpd.i64ID = i64T1;
    stUpd.u32Mask = BF_TASK_PATCH_UPSTREAM;
    stUpd.i64UpstreamID = i64T1;
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_update(&stUpd, on_item_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, BF_TASK_E_CYCLE);

    stUpd.i64UpstreamID = i64T3; /* T1 -> T3 -> T2 -> T1 成环 */
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_update(&stUpd, on_item_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, BF_TASK_E_CYCLE);
  }

  /* 3. 上游未验收硬拦（-208004）与 BLOCKED 状态流转 */
  {
    bf_task_update_req_st stUpd;
    memset(&stUpd, 0, sizeof(stUpd));
    stUpd.i64ID = i64T2;
    stUpd.u32Mask = BF_TASK_PATCH_STATUS;
    stUpd.pcStatus = "DOING";
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_update(&stUpd, on_item_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, BF_TASK_E_UPSTREAM_OPEN);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_submit(i64T2, "early", on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, BF_TASK_E_UPSTREAM_OPEN);

    /* BLOCKED 切入与按 status 筛选 */
    stUpd.i64ID = i64T1;
    stUpd.pcStatus = "BLOCKED";
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_update(&stUpd, on_item_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_TRUE(0 == strcmp(stCtx.stItem.acStatus, "BLOCKED"));

    stUpd.pcStatus = "DOING";
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_update(&stUpd, on_item_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  }

  /* 4. 提交 -> 禁止 task.update 直跳 ACCEPTED -> 驳回回 DOING -> 再提交 -> 验收解锁 T2 */
  {
    bf_task_update_req_st stUpd;
    char acLongReason[BF_TASK_SHORT_NOTE_MAX_BYTES + 2u];

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_submit(i64T1, "v1 done", on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stMock.iSubmittedCnt, 1);

    /* 禁止 task.update 直跳 REVIEW -> ACCEPTED */
    memset(&stUpd, 0, sizeof(stUpd));
    stUpd.i64ID = i64T1;
    stUpd.u32Mask = BF_TASK_PATCH_STATUS;
    stUpd.pcStatus = "ACCEPTED";
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_update(&stUpd, on_item_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, BF_TASK_E_BAD_STATE);

    /* BF-639 P0-14: 超 BF_TASK_SHORT_NOTE_MAX_BYTES (4096B) 驳回原因返 DM_OVERFLOW */
    memset(acLongReason, 'R', BF_TASK_SHORT_NOTE_MAX_BYTES + 1u);
    acLongReason[BF_TASK_SHORT_NOTE_MAX_BYTES + 1u] = '\0';
    ASSERT_EQ_INT(bf_task_reject(i64T1, acLongReason, on_reject_done, &stCtx), DM_OVERFLOW);

    /* 合法驳回回 DOING 并记自定义原因 */
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_reject(i64T1, "补充边界断言", on_reject_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stCtx.stReject.i32RejectCount, 1);
    ASSERT_TRUE(0 == strcmp(stCtx.stReject.acStatus, "DOING"));
    ASSERT_TRUE(0 == strcmp(stMock.acLastRejectReason, "补充边界断言"));

    /* DOING 态再次驳回返 BF_TASK_E_BAD_STATE */
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_reject(i64T1, "again", on_reject_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, BF_TASK_E_BAD_STATE);

    /* 再提交并验收 T1 -> 原子解锁 T2 */
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_submit(i64T1, "v2 done", on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_accept(i64T1, on_accept_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stCtx.stAccept.u32UnblockedCount, 1);
    ASSERT_EQ_INT(stCtx.stAccept.ai64UnblockedIDs[0], i64T2);
    ASSERT_EQ_INT(stMock.i64LastDispatchedTask, i64T2);

    /* ACCEPTED 终态禁止再 submit */
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_submit(i64T1, "late", on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, BF_TASK_E_BAD_STATE);

    /* 解锁后 T2 可以正常提交 */
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_submit(i64T2, "t2 ok", on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  }

  /* 5. 并行任务批次：QUORUM(2/3) 栅栏 + 关闭后追加拦截(-208005) + ALL 超时收口 */
  {
    bf_task_batch_sub_req_st astSubs[3];
    bf_task_batch_create_req_st stBReq;
    bf_task_create_req_st stExtra;

    memset(astSubs, 0, sizeof(astSubs));
    astSubs[0].pcTitle = "Sub 1";
    astSubs[0].i64AssigneeBotID = 3;
    astSubs[1].pcTitle = "Sub 2";
    astSubs[1].i64AssigneeBotID = 4;
    astSubs[2].pcTitle = "Sub 3";
    astSubs[2].i64AssigneeBotID = 5;

    memset(&stBReq, 0, sizeof(stBReq));
    stBReq.i64ProjID = 2;
    stBReq.pcTitle = "Parallel Quorum";
    stBReq.pcMode = "QUORUM";
    stBReq.i32QuorumCnt = 2;
    stBReq.i64WakeupBotID = 2;
    stBReq.pstTasks = astSubs;
    stBReq.u32TaskCount = 3u;

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_batch_create(&stBReq, on_batch_create_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    i64BatchQuorum = stCtx.stBatchCreate.i64BatchID;
    ai64QTasks[0] = stCtx.stBatchCreate.ai64TaskIDs[0];
    ai64QTasks[1] = stCtx.stBatchCreate.ai64TaskIDs[1];
    ai64QTasks[2] = stCtx.stBatchCreate.ai64TaskIDs[2];

    /* 验收第 1 个 -> batch_done=false */
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_submit(ai64QTasks[0], "s1", on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_accept(ai64QTasks[0], on_accept_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stCtx.stAccept.bBatchDone, DM_FALSE);

    /* 验收第 2 个 -> 达标 QUORUM=2 -> DONE 且唤醒 wakeup_bot_id=2 */
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_submit(ai64QTasks[1], "s2", on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_accept(ai64QTasks[1], on_accept_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stCtx.stAccept.bBatchDone, DM_TRUE);
    ASSERT_EQ_INT(stMock.iBatchDoneCnt, 1);
    ASSERT_EQ_INT(stMock.i64LastBatchWakeupBot, 2);
    ASSERT_EQ_INT(stMock.bLastBatchTimedOut, DM_FALSE);

    /* 向已关闭批次追加任务返 BF_TASK_E_BATCH_CLOSED(-208005) */
    memset(&stExtra, 0, sizeof(stExtra));
    stExtra.i64ProjID = 2;
    stExtra.i64BatchID = i64BatchQuorum;
    stExtra.i64AssigneeBotID = 5;
    stExtra.pcTitle = "Too Late";
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_create(&stExtra, on_create_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, BF_TASK_E_BATCH_CLOSED);

    /* ALL 批次超时收口 */
    stBReq.pcTitle = "All Timeout";
    stBReq.pcMode = "ALL";
    stBReq.i32QuorumCnt = 0;
    stBReq.u32TimeoutSec = 5u;
    stBReq.u32TaskCount = 2u;
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_batch_create(&stBReq, on_batch_create_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    i64BatchAll = stCtx.stBatchCreate.i64BatchID;
    ai64ATasks[0] = stCtx.stBatchCreate.ai64TaskIDs[0];
    ai64ATasks[1] = stCtx.stBatchCreate.ai64TaskIDs[1];
    (void)ai64ATasks;

    /* 推进时间超过 timeout_ms 触发超时收口 */
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_batch_sweep_timeouts(9999999999999LL, on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stMock.iBatchDoneCnt, 2);
    ASSERT_EQ_INT(stMock.bLastBatchTimedOut, DM_TRUE);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_batch_get(i64BatchAll, on_batch_get_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_TRUE(0 == strcmp(stCtx.stBatch.acStatus, "TIMED_OUT"));
  }

  /* 6. 待定决策卡：同步登记 M4 sec_gate_pending、拍板关 M4、重复答复(-208006)、超时自动推荐 */
  {
    bf_task_decision_create_req_st stDReq;
    m4_probe_ctx_st stProbe;
    char acLongNote[BF_TASK_SHORT_NOTE_MAX_BYTES + 2u];
    char acDec1UID[BF_TASK_UID_CAP];

    memset(acDec1UID, 0, sizeof(acDec1UID));

    memset(&stDReq, 0, sizeof(stDReq));
    stDReq.i64ProjID = 2;
    stDReq.i64ConvID = 10;
    stDReq.i64BotID = 2;
    stDReq.pcTitle = "技术选型";
    stDReq.pcContextText = "方案对比";
    stDReq.pcOptionsJson = "[{\"key\":\"A\",\"label\":\"方案A\",\"recommended\":true},"
                           "{\"key\":\"B\",\"label\":\"方案B\",\"recommended\":false}]";
    stDReq.bRequired = DM_TRUE;

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_decision_create(&stDReq, on_dec_create_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    i64Dec1 = stCtx.stDecCreate.i64ID;
    ASSERT_TRUE(i64Dec1 > 0);
    (void)snprintf(acDec1UID, sizeof(acDec1UID), "%s", stCtx.stDecCreate.acDecisionUID);
    (void)snprintf(acTodo1, sizeof(acTodo1), "%s", stCtx.stDecCreate.acM4TodoID);
    ASSERT_TRUE('\0' != acTodo1[0]);

    /* 查 M4 sec_gate_pending 确认已登记且 pending */
    memset(&stProbe, 0, sizeof(stProbe));
    stProbe.iPending = 1;
    (void)snprintf(stProbe.acTodoID, sizeof(stProbe.acTodoID), "%s", acTodo1);
    ASSERT_EQ_INT(dm_db_submit(probe_m4_todo_db_job, probe_m4_todo_done, &stProbe), DM_OK);
    wait_until_done(&stProbe.iPending);
    ASSERT_TRUE(0 == strcmp(stProbe.acKind, "task_decision"));
    ASSERT_TRUE(0 == strcmp(stProbe.acStatus, "pending"));

    /* BF-639 P0-14: 超 BF_TASK_SHORT_NOTE_MAX_BYTES (4096B) 备注返 DM_OVERFLOW */
    memset(acLongNote, 'N', BF_TASK_SHORT_NOTE_MAX_BYTES + 1u);
    acLongNote[BF_TASK_SHORT_NOTE_MAX_BYTES + 1u] = '\0';
    ASSERT_EQ_INT(bf_task_decision_answer(acDec1UID, "A", acLongNote, on_op_done, &stCtx),
                  DM_OVERFLOW);

    /* 拍板答复并关闭 M4 待办 */
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_decision_answer(acDec1UID, "A", "按推荐执行", on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stMock.iDecResolvedCnt, 1);
    ASSERT_TRUE(0 == strcmp(stMock.acLastDecOpt, "A"));
    ASSERT_EQ_INT(stMock.bLastDecExpired, DM_FALSE);

    /* 排空 M4 CAS DB 写任务并核验 sec_gate_pending 已关闭 */
    memset(&stProbe, 0, sizeof(stProbe));
    stProbe.iPending = 1;
    (void)snprintf(stProbe.acTodoID, sizeof(stProbe.acTodoID), "%s", acTodo1);
    ASSERT_EQ_INT(dm_db_submit(probe_m4_todo_db_job, probe_m4_todo_done, &stProbe), DM_OK);
    wait_until_done(&stProbe.iPending);
    ASSERT_TRUE(0 == strcmp(stProbe.acStatus, "answered"));

    /* 重复答复返 BF_TASK_E_DECISION_CLOSED(-208006) */
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_decision_answer(acDec1UID, "B", "change", on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, BF_TASK_E_DECISION_CLOSED);

    /* 超时决策卡按 recommended:true 自动收口（选 "opt_rec"） */
    stDReq.pcTitle = "超时自动选推荐";
    stDReq.pcOptionsJson = "[{\"key\":\"opt_first\",\"label\":\"普通\",\"recommended\":false},"
                           "{\"key\":\"opt_rec\",\"label\":\"推荐\",\"recommended\":true}]";
    stDReq.u32ExpireSec = 10u;
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_decision_create(&stDReq, on_dec_create_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    i64DecExp = stCtx.stDecCreate.i64ID;
    (void)snprintf(acTodoExp, sizeof(acTodoExp), "%s", stCtx.stDecCreate.acM4TodoID);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_decision_sweep_expired(9999999999999LL, on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stMock.iDecResolvedCnt, 2);
    ASSERT_TRUE(0 == strcmp(stMock.acLastDecOpt, "opt_rec"));
    ASSERT_EQ_INT(stMock.bLastDecExpired, DM_TRUE);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_decision_list(2, "EXPIRED", on_dec_list_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.u32DecCount, 1);
    ASSERT_EQ_INT(stCtx.astDecList[0].i64ID, i64DecExp);
    ASSERT_TRUE(0 == strcmp(stCtx.astDecList[0].acAnswerOpt, "opt_rec"));
    (void)acTodoExp;
  }

  /* 7. 定时日程：非法表达拦截、run_now 不改周期、M5 PRIMARY_ONLY 切主清零与恢复 */
  {
    bf_task_schedule_upsert_req_st stSReq;

    memset(&stSReq, 0, sizeof(stSReq));
    stSReq.i64ProjID = 2;
    stSReq.i64BotID = 2;
    stSReq.pcExpr = "every:30s";
    stSReq.pcPrompt = "巡检";
    stSReq.bEnabled = DM_TRUE;
    ASSERT_EQ_INT(bf_task_schedule_upsert(&stSReq, on_sched_upsert_done, &stCtx), DM_INVALID);

    stSReq.pcExpr = "99 * * * *";
    ASSERT_EQ_INT(bf_task_schedule_upsert(&stSReq, on_sched_upsert_done, &stCtx), DM_INVALID);

    /* 合法日程 + run_now=true 立即执行 1 次且挂入 M5 PRIMARY_ONLY */
    stSReq.pcExpr = "every:60s";
    stSReq.bRunNow = DM_TRUE;
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_schedule_upsert(&stSReq, on_sched_upsert_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stCtx.stSchedUpsert.bTriggeredNow, DM_TRUE);
    ASSERT_EQ_INT(stMock.iSchedFireCnt, 1);
    ASSERT_EQ_INT(stMock.bLastSchedRunNow, DM_TRUE);
    i64Sched1 = stCtx.stSchedUpsert.i64ID;
    i64OrigNextRun = stCtx.stSchedUpsert.i64NextRunMs;
    ASSERT_TRUE(i64OrigNextRun > 0);
    ASSERT_TRUE(sched_active_count(BF_SCHED_SCOPE_PRIMARY_ONLY) >= 1u);

    /* 模拟降备：M5 PRIMARY_ONLY 清零，重新升主后 bf_task_sched_reload_primary 恢复 */
    sched_set_primary(DM_FALSE, 2u);
    (void)sched_cancel_primary_all();
    ASSERT_EQ_INT(sched_active_count(BF_SCHED_SCOPE_PRIMARY_ONLY), 0);

    sched_set_primary(DM_TRUE, 3u);
    ASSERT_EQ_INT(bf_task_sched_reload_primary(), DM_OK);
    ASSERT_TRUE(sched_active_count(BF_SCHED_SCOPE_PRIMARY_ONLY) >= 1u);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_schedule_list(2, 0, on_sched_list_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.u32SchedCount, 1);
    ASSERT_EQ_INT(stCtx.astSchedList[0].i64NextRunMs, i64OrigNextRun);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_schedule_delete(i64Sched1, on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(sched_active_count(BF_SCHED_SCOPE_PRIMARY_ONLY), 0);
  }

  /* 8. 暂停态 task_pause（bot/task/stage 三维持久化 + 重启不丢 + resume 幂等） */
  {
    bf_task_list_filter_st stF;

    ASSERT_EQ_INT(bf_task_pause("invalid", "3", 2, "x", DM_FALSE, on_pause_done, &stCtx),
                  DM_INVALID);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_pause("bot", "3", 2, "等待审查", DM_TRUE, on_pause_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stCtx.stPause.i64CancelledTurnID, 703);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_pause("stage", "2:架构", 2, "阶段冻结", DM_FALSE, on_pause_done, &stCtx),
                  DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);

    ASSERT_EQ_INT(bf_task_is_bot_paused(3, acReasonBuf, sizeof(acReasonBuf)), DM_TRUE);
    ASSERT_TRUE(0 == strcmp(acReasonBuf, "等待审查"));
    ASSERT_EQ_INT(bf_task_is_stage_paused(2, "架构", acReasonBuf, sizeof(acReasonBuf)), DM_TRUE);
    ASSERT_TRUE(0 == strcmp(acReasonBuf, "阶段冻结"));

    /* 模拟进程重启：全部 fini + 关库 -> 重开库 + init -> 验证 task_pause 持久化不丢 */
    bf_biz_task_fini();
    bf_svc_sec_fini();
    bf_svc_sync_fini();
    bf_svc_sched_fini();
    bf_svc_push_fini();
    dm_db_close();
    drain_loop();

    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
    ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
    ASSERT_EQ_INT(bf_svc_sched_init(DM_TRUE, 4u), DM_OK);
    ASSERT_EQ_INT(bf_svc_sync_init(&stSyncOpt), DM_OK);
    ASSERT_EQ_INT(bf_svc_sec_init(&stSecHooks), DM_OK);
    ASSERT_EQ_INT(bf_biz_task_init(&stHooks), DM_OK);
    dm_set_init_phase(DM_FALSE);

    ASSERT_EQ_INT(bf_task_is_bot_paused(3, acReasonBuf, sizeof(acReasonBuf)), DM_TRUE);
    ASSERT_TRUE(0 == strcmp(acReasonBuf, "等待审查"));
    ASSERT_EQ_INT(bf_task_is_stage_paused(2, "架构", acReasonBuf, sizeof(acReasonBuf)), DM_TRUE);

    /* task.list 联查 task_pause 返回真实 paused=true & pause_reason */
    memset(&stF, 0, sizeof(stF));
    stF.i64ProjID = 2;
    stF.i64AssigneeBotID = 3;
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_list(&stF, on_list_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_TRUE(stCtx.u32ListCount >= 1u);
    ASSERT_EQ_INT(stCtx.astList[0].bPaused, DM_TRUE);
    ASSERT_TRUE(0 == strcmp(stCtx.astList[0].acPauseReason, "等待审查"));

    /* 恢复（含二次幂等恢复） */
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_resume("bot", "3", 2, on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(bf_task_is_bot_paused(3, NULL, 0u), DM_FALSE);
    ASSERT_EQ_INT(stMock.iResumedCnt, 1);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_resume("bot", "3", 2, on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  }

  /* 9. P2-1 回归：验收解锁下游达 BF_TASK_UNBLOCKED_MAX(128) 时归零 DM_OK 不回滚 */
  {
    bf_task_create_req_st stReq;
    int64 i64Root = 0;
    uint32 u32I = 0u;
    char acTitle[64];

    memset(&stReq, 0, sizeof(stReq));
    stReq.i64ProjID = 88;
    stReq.i64AssigneeBotID = 2;
    stReq.pcTitle = "Fanout Root";
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_create(&stReq, on_create_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    i64Root = stCtx.stCreate.i64ID;

    for (u32I = 0u; u32I < (BF_TASK_UNBLOCKED_MAX + 2u); u32I++)
    {
      (void)snprintf(acTitle, sizeof(acTitle), "Child %u", (unsigned)u32I);
      stReq.i64UpstreamID = i64Root;
      stReq.pcTitle = acTitle;
      memset(&stCtx, 0, sizeof(stCtx));
      stCtx.iPending = 1;
      ASSERT_EQ_INT(bf_task_create(&stReq, on_create_done, &stCtx), DM_OK);
      wait_until_done(&stCtx.iPending);
      ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    }

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_submit(i64Root, "ready", on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_accept(i64Root, on_accept_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stCtx.stAccept.u32UnblockedCount, BF_TASK_UNBLOCKED_MAX);
  }

  /* 10. P2-3 回归：决策答复含引号/反斜杠时 M4 answer_json 严格转义可解析 */
  {
    bf_task_decision_create_req_st stDReq;
    m4_probe_ctx_st stProbe;
    dm_json_doc_t *pstDoc = NULL;
    int iJsonErr = DM_OK;
    const char *pcSpecialOpt = "opt\"A\\1";
    char acDecEscUID[BF_TASK_UID_CAP];
    char acTodoEsc[65];

    memset(acDecEscUID, 0, sizeof(acDecEscUID));
    memset(&stDReq, 0, sizeof(stDReq));
    stDReq.i64ProjID = 88;
    stDReq.i64BotID = 2;
    stDReq.pcTitle = "JSON 转义回归";
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_decision_create(&stDReq, on_dec_create_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    (void)snprintf(acDecEscUID, sizeof(acDecEscUID), "%s", stCtx.stDecCreate.acDecisionUID);
    (void)snprintf(acTodoEsc, sizeof(acTodoEsc), "%s", stCtx.stDecCreate.acM4TodoID);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_decision_answer(acDecEscUID, pcSpecialOpt, "ok", on_op_done, &stCtx),
                  DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);

    memset(&stProbe, 0, sizeof(stProbe));
    stProbe.iPending = 1;
    (void)snprintf(stProbe.acTodoID, sizeof(stProbe.acTodoID), "%s", acTodoEsc);
    ASSERT_EQ_INT(dm_db_submit(probe_m4_todo_db_job, probe_m4_todo_done, &stProbe), DM_OK);
    wait_until_done(&stProbe.iPending);
    pstDoc = dm_json_read(stProbe.acAnswerJson, strlen(stProbe.acAnswerJson), 1024u, &iJsonErr);
    ASSERT_TRUE(NULL != pstDoc);
    ASSERT_TRUE(0 ==
                strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/answer_opt", ""), pcSpecialOpt));
    dm_json_doc_free(pstDoc);
  }

  /* 11. P2-2 回归：归档项目停定时同步落库 enabled=0，重启后绝不复活 */
  {
    bf_task_schedule_upsert_req_st stSReq;

    memset(&stSReq, 0, sizeof(stSReq));
    stSReq.i64ProjID = 99;
    stSReq.i64BotID = 2;
    stSReq.pcExpr = "every:120s";
    stSReq.pcPrompt = "archived proj job";
    stSReq.bEnabled = DM_TRUE;
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_schedule_upsert(&stSReq, on_sched_upsert_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_TRUE(sched_active_count(BF_SCHED_SCOPE_PRIMARY_ONLY) >= 1u);

    bf_task_sched_on_proj_archived(99);
    ASSERT_EQ_INT(sched_active_count(BF_SCHED_SCOPE_PRIMARY_ONLY), 0);

    /* 模拟进程重启验证 DB enabled=0 已持久化，不重新挂起定时 */
    bf_biz_task_fini();
    bf_svc_sec_fini();
    bf_svc_sync_fini();
    bf_svc_sched_fini();
    bf_svc_push_fini();
    dm_db_close();
    drain_loop();

    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
    ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
    ASSERT_EQ_INT(bf_svc_sched_init(DM_TRUE, 5u), DM_OK);
    ASSERT_EQ_INT(bf_svc_sync_init(&stSyncOpt), DM_OK);
    ASSERT_EQ_INT(bf_svc_sec_init(&stSecHooks), DM_OK);
    ASSERT_EQ_INT(bf_biz_task_init(&stHooks), DM_OK);
    dm_set_init_phase(DM_FALSE);

    ASSERT_EQ_INT(sched_active_count(BF_SCHED_SCOPE_PRIMARY_ONLY), 0);
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_schedule_list(99, 0, on_sched_list_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.u32SchedCount, 1);
    ASSERT_EQ_INT(stCtx.astSchedList[0].bEnabled, DM_FALSE);
  }

  /* 12. BF-528 (TC-L1-18 / S-06): 决策卡联动 WAITING_USER、完整 TOPIC_TASK 推送与 M4 包装选项 */
  {
    task_push_cap_st stPushCap;
    bf_svc_push_hooks_st stPushHooks;
    bf_task_decision_create_req_st stDReq;
    bf_push_presence_set_st stPSet;
    bf_push_presence_st stPres;
    m4_probe_ctx_st stProbe;
    int64 i64DecID = 0;
    char acDecUID[64];
    char acTodoID[65];

    memset(&stPushCap, 0, sizeof(stPushCap));
    memset(&stPushHooks, 0, sizeof(stPushHooks));
    stPushHooks.pfSend = on_task_push_capture;
    stPushHooks.pvUser = &stPushCap;
    ASSERT_EQ_INT(bf_svc_push_register_hooks(&stPushHooks), DM_OK);
    ASSERT_EQ_INT(bf_svc_push_sub_add(99u, 0u), DM_OK);

    /* Bot 77 正在活跃轮次 7701 中发起决策 -> 自动进 WAITING_USER，答复后回 THINKING */
    memset(&stPSet, 0, sizeof(stPSet));
    stPSet.i64BotID = 77;
    stPSet.eState = BF_BOT_ST_STARTING;
    stPSet.i64ActiveTurnID = 7701;
    stPSet.i64ActiveConvID = 8801;
    ASSERT_EQ_INT(push_presence_set(&stPSet), DM_OK);

    memset(&stDReq, 0, sizeof(stDReq));
    stDReq.i64ProjID = 88;
    stDReq.i64ConvID = 8801;
    stDReq.i64BotID = 77;
    stDReq.pcTitle = "选择发布方案";
    stDReq.pcContextText = "需要确认是否直发";
    stDReq.pcOptionsJson =
        "[{\"id\":\"A\",\"label\":\"方案A\",\"desc\":\"稳妥\",\"recommended\":true},"
        "{\"id\":\"B\",\"label\":\"方案B\"}]";
    stDReq.bRequired = DM_TRUE;
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_decision_create(&stDReq, on_dec_create_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    i64DecID = stCtx.stDecCreate.i64ID;
    ASSERT_TRUE(i64DecID > 0);
    (void)snprintf(acDecUID, sizeof(acDecUID), "%s", stCtx.stDecCreate.acDecisionUID);
    (void)snprintf(acTodoID, sizeof(acTodoID), "%s", stCtx.stDecCreate.acM4TodoID);

    /* 验证 presence 进入 WAITING_USER(decision) */
    memset(&stPres, 0, sizeof(stPres));
    ASSERT_EQ_INT(push_presence_get(77, &stPres), DM_OK);
    ASSERT_EQ_INT(stPres.eState, BF_BOT_ST_WAITING_USER);
    ASSERT_TRUE(0 == strcmp(stPres.acWaitKind, "decision"));
    ASSERT_TRUE(0 == strcmp(stPres.acWaitRefID, acDecUID));

    /* 验证 TOPIC_TASK 推送含完整结构化元数据 */
    ASSERT_TRUE(stPushCap.u32TaskEvents >= 1u);
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTaskJson, "\"decision_created\""));
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTaskJson, acDecUID));
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTaskJson, acTodoID));
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTaskJson, "\"conv_id\":8801"));
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTaskJson, "\"bot_id\":77"));
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTaskJson, "recommended"));

    /* QA-W1-05(1): TOPIC_TODO decision_todo_open 必带 todo_id/title/decision_uid/kind="decision" */
    ASSERT_TRUE(stPushCap.u32TodoEvents >= 1u);
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTodoJson, "\"decision_todo_open\""));
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTodoJson, acTodoID));
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTodoJson, acDecUID));
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTodoJson, "\"kind\":\"decision\""));
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTodoJson, "选择发布方案"));

    /* 验证 M4 待办 options_json 已包装 decision_uid + options */
    memset(&stProbe, 0, sizeof(stProbe));
    stProbe.iPending = 1;
    (void)snprintf(stProbe.acTodoID, sizeof(stProbe.acTodoID), "%s", acTodoID);
    ASSERT_EQ_INT(dm_db_submit(probe_m4_todo_db_job, probe_m4_todo_done, &stProbe), DM_OK);
    wait_until_done(&stProbe.iPending);
    ASSERT_TRUE(NULL != strstr(stProbe.acStatus, "pending"));

    /* 答复决策 -> Bot 从 WAITING_USER 恢复 THINKING（因仍有活跃 turn 7701） */
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_decision_answer(acDecUID, "A", "同意方案A", on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);

    memset(&stPres, 0, sizeof(stPres));
    ASSERT_EQ_INT(push_presence_get(77, &stPres), DM_OK);
    ASSERT_EQ_INT(stPres.eState, BF_BOT_ST_THINKING);
    ASSERT_TRUE('\0' == stPres.acWaitKind[0]);
    ASSERT_TRUE('\0' == stPres.acWaitRefID[0]);
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTaskJson, "\"decision_answered\""));
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTaskJson, acDecUID));

    /* QA-W1-05(2): 经 M4 反向同步裁决 task_decision（bf_task_decision_answer_from_m4） */
    stDReq.pcTitle = "M4反向联动决策";
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_decision_create(&stDReq, on_dec_create_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    (void)snprintf(acDecUID, sizeof(acDecUID), "%s", stCtx.stDecCreate.acDecisionUID);
    (void)snprintf(acTodoID, sizeof(acTodoID), "%s", stCtx.stDecCreate.acM4TodoID);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(
        bf_task_decision_answer_from_m4(0, acTodoID, NULL, "B", "m4 sync", on_op_done, &stCtx),
        DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTaskJson, "\"decision_answered\""));
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTaskJson, acDecUID));
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTodoJson, "\"decision_todo_closed\""));
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTodoJson, acTodoID));

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_decision_list(88, "OPEN", on_dec_list_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.u32DecCount, 0);
  }

  bf_biz_task_fini();
  bf_svc_sec_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  dm_db_close();
  drain_loop();
  (void)dm_fs_rm_rf(acBase);
  printf("[PASS] B3 task full lifecycle, DAG, batch, decision+M4, schedule+M5 & P2-1/P2-2/P2-3\n");
}

typedef struct w2b_task_hook_cap
{
  bool_t bBotBusy;
  int iSchedFireCnt;
  int iSubmittedCnt;
  int iBatchReviewReadyCnt;
  int64 i64LastReviewBatchID;
  int64 i64LastReviewWakeupBot;
  int32 i32LastReviewCnt;
  int32 i32LastReviewTotal;
  char acLastReviewSummary[4096];
  int iBatchDoneCnt;
} w2b_task_hook_cap_st;

static bool_t w2b_on_is_bot_busy(dm_in int64 i64BotID, dm_io void *pvUser)
{
  w2b_task_hook_cap_st *pstC = (w2b_task_hook_cap_st *)pvUser;
  (void)i64BotID;
  return pstC->bBotBusy;
}

static void w2b_on_sched_fire(dm_in int64 i64SchedID, dm_in int64 i64ProjID, dm_in int64 i64BotID,
                              dm_in const char *pcPrompt, dm_in bool_t bRunNow, dm_io void *pvUser)
{
  w2b_task_hook_cap_st *pstC = (w2b_task_hook_cap_st *)pvUser;
  (void)i64SchedID;
  (void)i64ProjID;
  (void)i64BotID;
  (void)pcPrompt;
  (void)bRunNow;
  pstC->iSchedFireCnt++;
}

static void w2b_on_submitted(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                             dm_in int64 i64AssigneeBotID, dm_in const char *pcSubmitNote,
                             dm_io void *pvUser)
{
  w2b_task_hook_cap_st *pstC = (w2b_task_hook_cap_st *)pvUser;
  (void)i64TaskID;
  (void)i64ProjID;
  (void)i64AssigneeBotID;
  (void)pcSubmitNote;
  pstC->iSubmittedCnt++;
}

static void w2b_on_batch_review_ready(dm_in int64 i64BatchID, dm_in int64 i64ProjID,
                                      dm_in int64 i64WakeupBotID, dm_in int32 i32ReviewCnt,
                                      dm_in int32 i32TotalCnt, dm_in const char *pcSummary,
                                      dm_io void *pvUser)
{
  w2b_task_hook_cap_st *pstC = (w2b_task_hook_cap_st *)pvUser;
  (void)i64ProjID;
  pstC->iBatchReviewReadyCnt++;
  pstC->i64LastReviewBatchID = i64BatchID;
  pstC->i64LastReviewWakeupBot = i64WakeupBotID;
  pstC->i32LastReviewCnt = i32ReviewCnt;
  pstC->i32LastReviewTotal = i32TotalCnt;
  (void)snprintf(pstC->acLastReviewSummary, sizeof(pstC->acLastReviewSummary), "%s",
                 (NULL != pcSummary) ? pcSummary : "");
}

static void w2b_on_batch_done(dm_in int64 i64BatchID, dm_in int64 i64ProjID,
                              dm_in int64 i64WakeupBotID, dm_in bool_t bTimedOut,
                              dm_in int32 i32DoneCnt, dm_in int32 i32TotalCnt, dm_io void *pvUser)
{
  w2b_task_hook_cap_st *pstC = (w2b_task_hook_cap_st *)pvUser;
  (void)i64BatchID;
  (void)i64ProjID;
  (void)i64WakeupBotID;
  (void)bTimedOut;
  (void)i32DoneCnt;
  (void)i32TotalCnt;
  pstC->iBatchDoneCnt++;
}

typedef struct w2b_chat_dispatch_cap
{
  int iCount;
  int64 i64LastBotID;
  int64 i64LastConvID;
  char acLastPrompt[4608];
} w2b_chat_dispatch_cap_st;

static void w2b_on_chat_dispatch(dm_in const bf_chat_dispatch_out_st *pstDisp, dm_io void *pvUser)
{
  w2b_chat_dispatch_cap_st *pstC = (w2b_chat_dispatch_cap_st *)pvUser;
  if ((NULL == pstC) || (NULL == pstDisp))
  {
    return;
  }
  pstC->iCount++;
  pstC->i64LastBotID = pstDisp->i64BotID;
  pstC->i64LastConvID = pstDisp->i64ConvID;
  (void)snprintf(pstC->acLastPrompt, sizeof(pstC->acLastPrompt), "%s",
                 (NULL != pstDisp->pcMergedPrompt) ? pstDisp->pcMergedPrompt : "");
}

typedef struct w2b_ws_wait
{
  int iPending;
  int iRc;
  bf_ws_proj_create_res_st stProj;
  bf_chat_bot_create_out_st stBotOut;
} w2b_ws_wait_st;

static void w2b_on_proj_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstProj,
                                dm_io void *pvUser)
{
  w2b_ws_wait_st *pstW = (w2b_ws_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstProj)
  {
    pstW->stProj = *pstProj;
  }
  pstW->iPending--;
}

static void w2b_on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                               dm_io void *pvUser)
{
  w2b_ws_wait_st *pstW = (w2b_ws_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stBotOut = *pstOut;
  }
  pstW->iPending--;
}

typedef struct w2b_sql_job
{
  int iPending;
  int iRc;
  const char *pcSql;
  int64 i64Arg;
} w2b_sql_job_st;

static int w2b_exec_sql_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  w2b_sql_job_st *pstJ = (w2b_sql_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->pcSql, &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstS, 1, pstJ->i64Arg);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  return iRc;
}

static void w2b_exec_sql_done(dm_in int iRc, dm_io void *pvUser)
{
  w2b_sql_job_st *pstJ = (w2b_sql_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending--;
}

static void test_w2b_task_features(void)
{
  char acBase[256];
  char acDbPath[320];
  bf_svc_sync_opt_st stSyncOpt;
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_task_hooks_st stHooks;
  w2b_task_hook_cap_st stCap;
  task_push_cap_st stPushCap;
  bf_svc_push_hooks_st stPushHooks;
  test_tk_ctx_st stCtx;
  w2b_ws_wait_st stWsW;
  int64 i64ProjID = 0;
  char acProjUID[64];
  int64 i64MgrBotID = 0;
  int64 i64Sub1ID = 0;
  int64 i64Sub2ID = 0;
  int64 i64Sub3ID = 0;

  make_temp_dir("w2b", acBase, sizeof(acBase));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/w2b_task.db", acBase);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_w2b_task";
  ASSERT_EQ_INT(bf_svc_sync_init(&stSyncOpt), DM_OK);
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  ASSERT_EQ_INT(bf_svc_sec_init(&stSecHooks), DM_OK);
  ASSERT_EQ_INT(bf_biz_workspace_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_biz_chat_init(NULL), DM_OK);

  memset(&stCap, 0, sizeof(stCap));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfIsBotBusy = w2b_on_is_bot_busy;
  stHooks.pfOnScheduleFire = w2b_on_sched_fire;
  stHooks.pfOnTaskSubmitted = w2b_on_submitted;
  stHooks.pfOnBatchReviewReady = w2b_on_batch_review_ready;
  stHooks.pfOnBatchDone = w2b_on_batch_done;
  stHooks.pvUser = &stCap;
  ASSERT_EQ_INT(bf_biz_task_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 注册 TOPIC_TASK 推送捕获 */
  memset(&stPushCap, 0, sizeof(stPushCap));
  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = on_task_push_capture;
  stPushHooks.pvUser = &stPushCap;
  ASSERT_EQ_INT(bf_svc_push_register_hooks(&stPushHooks), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_sub_add(101u, 0u), DM_OK);

  /* 创建项目 + 管理 Bot + 3 个子 Bot */
  {
    bf_ws_proj_create_req_st stPReq;
    bf_chat_bot_create_in_st stBIn;

    memset(&stPReq, 0, sizeof(stPReq));
    stPReq.pcName = "W2BProj";
    stPReq.pcVendor = "claude";
    memset(&stWsW, 0, sizeof(stWsW));
    stWsW.iPending = 1;
    ASSERT_EQ_INT(bf_ws_proj_create(&stPReq, w2b_on_proj_created, &stWsW), DM_OK);
    wait_until_done(&stWsW.iPending);
    ASSERT_EQ_INT(stWsW.iRc, DM_OK);
    i64ProjID = stWsW.stProj.i64ID;
    (void)snprintf(acProjUID, sizeof(acProjUID), "%s", stWsW.stProj.acProjUID);

    memset(&stBIn, 0, sizeof(stBIn));
    stBIn.i64ProjID = i64ProjID;
    stBIn.pcName = "MgrBot";
    stBIn.pcVendor = "claude";
    memset(&stWsW, 0, sizeof(stWsW));
    stWsW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, w2b_on_bot_created, &stWsW), DM_OK);
    wait_until_done(&stWsW.iPending);
    ASSERT_EQ_INT(stWsW.iRc, DM_OK);
    i64MgrBotID = stWsW.stBotOut.i64BotID;

    /* 写入 chat_proj.manager_bot_id 并重载 workspace 镜像，使 bf_ws_manager_bot_id 生效 */
    {
      w2b_sql_job_st stSql;
      memset(&stSql, 0, sizeof(stSql));
      stSql.iPending = 1;
      stSql.pcSql = "UPDATE chat_proj SET manager_bot_id=?1;";
      stSql.i64Arg = i64MgrBotID;
      ASSERT_EQ_INT(dm_db_submit(w2b_exec_sql_db, w2b_exec_sql_done, &stSql), DM_OK);
      wait_until_done(&stSql.iPending);
      ASSERT_EQ_INT(stSql.iRc, DM_OK);
      bf_biz_workspace_fini();
      dm_set_init_phase(DM_TRUE);
      ASSERT_EQ_INT(bf_biz_workspace_init(NULL), DM_OK);
      dm_set_init_phase(DM_FALSE);
      ASSERT_EQ_INT(bf_ws_manager_bot_id(i64ProjID), i64MgrBotID);
    }

    stBIn.pcName = "Sub1";
    memset(&stWsW, 0, sizeof(stWsW));
    stWsW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, w2b_on_bot_created, &stWsW), DM_OK);
    wait_until_done(&stWsW.iPending);
    i64Sub1ID = stWsW.stBotOut.i64BotID;

    stBIn.pcName = "Sub2";
    memset(&stWsW, 0, sizeof(stWsW));
    stWsW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, w2b_on_bot_created, &stWsW), DM_OK);
    wait_until_done(&stWsW.iPending);
    i64Sub2ID = stWsW.stBotOut.i64BotID;

    stBIn.pcName = "Sub3";
    memset(&stWsW, 0, sizeof(stWsW));
    stWsW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, w2b_on_bot_created, &stWsW), DM_OK);
    wait_until_done(&stWsW.iPending);
    i64Sub3ID = stWsW.stBotOut.i64BotID;
  }

  /* 1. TC-L1-08 & TC-L1-09 & TC-L1-35: project/bot/task 暂停域 + paused_scopes + pause_changed 推送
   */
  {
    bf_task_list_filter_st stF;
    char acBotIDStr[32];
    (void)snprintf(acBotIDStr, sizeof(acBotIDStr), "%lld", (long long)i64Sub1ID);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(
        bf_task_pause("bot", acBotIDStr, i64ProjID, "bot暂停", DM_FALSE, on_pause_done, &stCtx),
        DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTaskJson, "\"kind\":\"pause_changed\""));
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTaskJson, "\"scope_type\":\"bot\""));
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTaskJson, "\"paused\":true"));

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(
        bf_task_pause("project", acProjUID, i64ProjID, "封版暂停", DM_FALSE, on_pause_done, &stCtx),
        DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(bf_task_is_proj_paused(i64ProjID, NULL, 0u), DM_TRUE);
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTaskJson, "\"scope_type\":\"project\""));
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTaskJson, acProjUID));

    memset(&stF, 0, sizeof(stF));
    stF.i64ProjID = i64ProjID;
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_list(&stF, on_list_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stCtx.u32PausedScopeCount, 2);

    /* TC-L1-35: 项目暂停期间触发定时日程 -> skipped_paused，不派发消息 */
    {
      bf_task_schedule_upsert_req_st stSReq;
      memset(&stSReq, 0, sizeof(stSReq));
      stSReq.i64ProjID = i64ProjID;
      stSReq.i64BotID = i64Sub2ID;
      stSReq.pcExpr = "every:60s";
      stSReq.pcPrompt = "项目巡检";
      stSReq.pcTimezone = "Asia/Shanghai";
      stSReq.bEnabled = DM_TRUE;
      stSReq.bRunNow = DM_TRUE;
      memset(&stCtx, 0, sizeof(stCtx));
      stCtx.iPending = 1;
      ASSERT_EQ_INT(bf_task_schedule_upsert(&stSReq, on_sched_upsert_done, &stCtx), DM_OK);
      wait_until_done(&stCtx.iPending);
      ASSERT_EQ_INT(stCtx.iRc, DM_OK);
      drain_loop();
      ASSERT_EQ_INT(stCap.iSchedFireCnt, 0);

      memset(&stCtx, 0, sizeof(stCtx));
      stCtx.iPending = 1;
      ASSERT_EQ_INT(bf_task_schedule_list(i64ProjID, i64Sub2ID, on_sched_list_done, &stCtx), DM_OK);
      wait_until_done(&stCtx.iPending);
      ASSERT_EQ_INT(stCtx.u32SchedCount, 1);
      ASSERT_TRUE(0 == strcmp(stCtx.astSchedList[0].acLastStatus, "skipped_paused"));
      ASSERT_TRUE(0 == strcmp(stCtx.astSchedList[0].acTimezone, "Asia/Shanghai"));
      ASSERT_EQ_INT(stCtx.astSchedList[0].u32SkipCount, 1);
      ASSERT_EQ_INT(stCtx.astSchedList[0].u32RunCount, 0);
    }

    /* 恢复 bot & project 暂停态 -> paused_scopes 清零 */
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_resume("bot", acBotIDStr, i64ProjID, on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastTaskJson, "\"paused\":false"));

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_resume("project", acProjUID, i64ProjID, on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(bf_task_is_proj_paused(i64ProjID, NULL, 0u), DM_FALSE);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_list(&stF, on_list_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.u32PausedScopeCount, 0);
  }

  /* 2. TC-L1-34: 定时防重入（忙态跳过 2 次 skipped_busy -> 空闲成功 1 次 ok） */
  {
    bf_task_schedule_upsert_req_st stSReq;
    int64 i64SchedID = 0;

    stCap.iSchedFireCnt = 0;
    stCap.bBotBusy = DM_TRUE;
    memset(&stSReq, 0, sizeof(stSReq));
    stSReq.i64ProjID = i64ProjID;
    stSReq.i64BotID = i64Sub1ID;
    stSReq.pcExpr = "every:60s";
    stSReq.pcPrompt = "防重入检查";
    stSReq.bEnabled = DM_TRUE;
    stSReq.bRunNow = DM_TRUE;
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_schedule_upsert(&stSReq, on_sched_upsert_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    i64SchedID = stCtx.stSchedUpsert.i64ID;
    drain_loop();

    /* 第 2 次忙态触发 */
    stSReq.i64ID = i64SchedID;
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_schedule_upsert(&stSReq, on_sched_upsert_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    drain_loop();

    ASSERT_EQ_INT(stCap.iSchedFireCnt, 0);
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_schedule_list(i64ProjID, i64Sub1ID, on_sched_list_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.u32SchedCount, 1);
    ASSERT_TRUE(0 == strcmp(stCtx.astSchedList[0].acLastStatus, "skipped_busy"));
    ASSERT_EQ_INT(stCtx.astSchedList[0].u32SkipCount, 2);
    ASSERT_EQ_INT(stCtx.astSchedList[0].u32RunCount, 0);

    /* Bot 回到空闲 -> 成功触发 1 次 ok */
    stCap.bBotBusy = DM_FALSE;
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_schedule_upsert(&stSReq, on_sched_upsert_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    drain_loop();
    ASSERT_EQ_INT(stCap.iSchedFireCnt, 1);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_schedule_list(i64ProjID, i64Sub1ID, on_sched_list_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_TRUE(0 == strcmp(stCtx.astSchedList[0].acLastStatus, "ok"));
    ASSERT_EQ_INT(stCtx.astSchedList[0].u32RunCount, 1);
    ASSERT_EQ_INT(stCtx.astSchedList[0].u32SkipCount, 2);
    ASSERT_TRUE(stCtx.astSchedList[0].i64LastRunMs > 0);
  }

  /* 3. TC-L1-42: 双阶段批次栅栏（ALL 提审汇总 + reject 重置再提审 + accept 关 DONE 免自唤醒 +
   * QUORUM） */
  {
    bf_task_batch_sub_req_st astSubs[3];
    bf_task_batch_create_req_st stBReq;
    int64 i64BatchAll = 0;
    int64 i64T1 = 0;
    int64 i64T2 = 0;
    int64 i64BatchQ = 0;
    int64 ai64QT[3];

    memset(astSubs, 0, sizeof(astSubs));
    astSubs[0].pcTitle = "子任务1";
    astSubs[0].i64AssigneeBotID = i64Sub1ID;
    astSubs[1].pcTitle = "子任务2";
    astSubs[1].i64AssigneeBotID = i64Sub2ID;
    memset(&stBReq, 0, sizeof(stBReq));
    stBReq.i64ProjID = i64ProjID;
    stBReq.pcTitle = "ALL 双阶段批次";
    stBReq.pcMode = "ALL";
    stBReq.i64WakeupBotID = i64MgrBotID;
    stBReq.pstTasks = astSubs;
    stBReq.u32TaskCount = 2u;
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_batch_create(&stBReq, on_batch_create_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    i64BatchAll = stCtx.stBatchCreate.i64BatchID;
    i64T1 = stCtx.stBatchCreate.ai64TaskIDs[0];
    i64T2 = stCtx.stBatchCreate.ai64TaskIDs[1];

    /* Sub1 提审：批次未齐活，不唤醒总监（0 次）且抑制单任务 submit 唤醒 */
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_submit(i64T1, "Sub1 交付报告", on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stCap.iSubmittedCnt, 0);
    ASSERT_EQ_INT(stCap.iBatchReviewReadyCnt, 0);

    /* Sub2 提审：齐活达标，一次性汇总 Sub1+Sub2 唤醒总监 1 次 */
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_submit(i64T2, "Sub2 交付报告", on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stCap.iSubmittedCnt, 0);
    ASSERT_EQ_INT(stCap.iBatchReviewReadyCnt, 1);
    ASSERT_EQ_INT(stCap.i64LastReviewBatchID, i64BatchAll);
    ASSERT_EQ_INT(stCap.i64LastReviewWakeupBot, i64MgrBotID);
    ASSERT_EQ_INT(stCap.i32LastReviewCnt, 2);
    ASSERT_TRUE(NULL != strstr(stCap.acLastReviewSummary, "Sub1 交付报告"));
    ASSERT_TRUE(NULL != strstr(stCap.acLastReviewSummary, "Sub2 交付报告"));

    /* 总监驳回 Sub2 -> 重置 review_woken=0；Sub2 重改再提审 -> 正常二次唤醒总监 */
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_reject(i64T2, "补齐边界用例", on_reject_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_submit(i64T2, "Sub2 二次修绿", on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stCap.iBatchReviewReadyCnt, 2);
    ASSERT_TRUE(NULL != strstr(stCap.acLastReviewSummary, "Sub2 二次修绿"));

    /* 总监依次 accept Sub1 + Sub2 -> 批次关 DONE 且因 wakeup_bot == 验收总监免自唤醒 */
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_accept(i64T1, on_accept_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.stAccept.bBatchDone, DM_FALSE);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_accept(i64T2, on_accept_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.stAccept.bBatchDone, DM_TRUE);
    ASSERT_EQ_INT(stCap.iBatchDoneCnt, 0); /* wakeup_bot_id == manager_bot_id 免二次自唤醒 */

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_batch_get(i64BatchAll, on_batch_get_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_TRUE(0 == strcmp(stCtx.stBatch.acStatus, "DONE"));
    ASSERT_EQ_INT(stCtx.stBatch.i32DoneCnt, 2);

    /* QUORUM(2/3) 提审齐活栅栏 + 幂等防重复唤醒 */
    astSubs[2].pcTitle = "子任务3";
    astSubs[2].i64AssigneeBotID = i64Sub3ID;
    stBReq.pcTitle = "QUORUM 批次";
    stBReq.pcMode = "QUORUM";
    stBReq.i32QuorumCnt = 2;
    stBReq.u32TaskCount = 3u;
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_batch_create(&stBReq, on_batch_create_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    i64BatchQ = stCtx.stBatchCreate.i64BatchID;
    ai64QT[0] = stCtx.stBatchCreate.ai64TaskIDs[0];
    ai64QT[1] = stCtx.stBatchCreate.ai64TaskIDs[1];
    ai64QT[2] = stCtx.stBatchCreate.ai64TaskIDs[2];
    (void)i64BatchQ;

    stCap.iBatchReviewReadyCnt = 0;
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_submit(ai64QT[0], "q1", on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCap.iBatchReviewReadyCnt, 0);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_submit(ai64QT[1], "q2", on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCap.iBatchReviewReadyCnt, 1);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_submit(ai64QT[2], "q3", on_op_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCap.iBatchReviewReadyCnt, 1); /* review_woken=1 幂等不重唤 */
  }

  /* 4. TC-L1-36 & TC-L1-40: 默认 wiring（缺失 dm_human 自愈 + 全文派发 + 超 4KB UTF-8 安全截断） */
  {
    w2b_chat_dispatch_cap_st stDispCap;
    bf_biz_chat_hooks_st stChatHooks;
    bf_task_create_req_st stTReq;
    char acLongDesc[6200];
    size_t uPos = 0u;

    bf_biz_task_fini();
    bf_biz_chat_fini();
    dm_set_init_phase(DM_TRUE);
    memset(&stDispCap, 0, sizeof(stDispCap));
    memset(&stChatHooks, 0, sizeof(stChatHooks));
    stChatHooks.pfOnDispatch = w2b_on_chat_dispatch;
    stChatHooks.pvUser = &stDispCap;
    ASSERT_EQ_INT(bf_biz_chat_init(&stChatHooks), DM_OK);
    ASSERT_EQ_INT(bf_biz_task_init_with_defaults(NULL, NULL), DM_OK);
    dm_set_init_phase(DM_FALSE);

    /* TC-L1-40(1): 派发唤醒含 title + 多行 desc + accept_criteria 全文 */
    memset(&stTReq, 0, sizeof(stTReq));
    stTReq.i64ProjID = i64ProjID;
    stTReq.i64AssigneeBotID = i64Sub1ID;
    stTReq.pcTitle = "核心重构任务";
    stTReq.pcDesc = "第一行需求细节\n第二行关键边界";
    stTReq.pcAcceptCriteria = "ctest 全绿且 leaked_bytes==0";
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_create(&stTReq, on_create_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    for (int iSpin = 0; (iSpin < 50) && (stDispCap.iCount < 1); iSpin++)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    ASSERT_EQ_INT(stDispCap.iCount, 1);
    ASSERT_TRUE(NULL != strstr(stDispCap.acLastPrompt, "[任务派发 #"));
    ASSERT_TRUE(NULL != strstr(stDispCap.acLastPrompt, "核心重构任务"));
    ASSERT_TRUE(NULL != strstr(stDispCap.acLastPrompt, "第一行需求细节\n第二行关键边界"));
    ASSERT_TRUE(NULL != strstr(stDispCap.acLastPrompt, "ctest 全绿且 leaked_bytes==0"));

    /* TC-L1-40(2): 超 6KB 中文 UTF-8 desc 截断至 <= 4096B 且 UTF-8 合法 + 带 botflow_task_list 提示
     */
    while ((uPos + 18u) < sizeof(acLongDesc))
    {
      memcpy(acLongDesc + uPos, "中文需求测试", 18u);
      uPos += 18u;
      if (uPos >= 6000u)
      {
        break;
      }
    }
    acLongDesc[uPos] = '\0';
    stDispCap.iCount = 0;
    stTReq.i64AssigneeBotID = i64Sub2ID;
    stTReq.pcTitle = "超长任务";
    stTReq.pcDesc = acLongDesc;
    stTReq.pcAcceptCriteria = "验收标准";
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_task_create(&stTReq, on_create_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    for (int iSpin = 0; (iSpin < 50) && (stDispCap.iCount < 1); iSpin++)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    ASSERT_EQ_INT(stDispCap.iCount, 1);
    ASSERT_TRUE(strlen(stDispCap.acLastPrompt) <= BF_TASK_PROMPT_CAP);
    ASSERT_TRUE(NULL != strstr(stDispCap.acLastPrompt, "botflow_task_list"));
    {
      uint32 u32Runes = 0u;
      ASSERT_EQ_INT(bf_chat_utf8_count_runes(stDispCap.acLastPrompt, strlen(stDispCap.acLastPrompt),
                                             &u32Runes),
                    DM_OK);
      ASSERT_TRUE(u32Runes > 100u);
    }

    /* QA-W2-01 (BF-538): 3142B 中文 desc via batch_create 全文无截断保真落库与派发 + 5000B UTF-8
     * 边界安全截断 */
    {
      char acDesc3k[4096];
      char acDesc5k[6000];
      const char *pcUnit = "模块A约束与接口契约说明。"; /* 37 bytes UTF-8 */
      size_t uUnitLen = strlen(pcUnit);
      size_t uP3 = 0u;
      size_t uP5 = 0u;
      bf_task_batch_sub_req_st astSubs3k[1];
      bf_task_batch_sub_req_st astSubs5k[1];
      bf_task_batch_create_req_st stBReq;
      bf_task_list_filter_st stF;
      bf_task_update_req_st stUReq;
      int64 i64Tid3k = 0;
      int64 i64Tid5k = 0;
      bool_t bFound3k = DM_FALSE;
      bool_t bFound5k = DM_FALSE;
      uint32 u32Idx = 0u;
      uint32 u32Runes = 0u;

      /* 构造精确 3142 字节中文 desc（19 + 84*37 + 12 + 3 = 3142） */
      memcpy(acDesc3k, "AUTO_SUBMIT_MARKER ", 19u);
      uP3 = 19u;
      for (u32Idx = 0u; u32Idx < 84u; u32Idx++)
      {
        memcpy(acDesc3k + uP3, pcUnit, uUnitLen);
        uP3 += uUnitLen;
      }
      memcpy(acDesc3k + uP3, "契约闭环", 12u);
      uP3 += 12u;
      memcpy(acDesc3k + uP3, "END", 3u);
      uP3 += 3u;
      acDesc3k[uP3] = '\0';
      ASSERT_EQ_INT((int64)strlen(acDesc3k), 3142);

      /* 构造 > 5000 字节中文 desc，确保 4096 字节位置恰好落在 3 字节汉字中间 */
      acDesc5k[0] = 'X';
      uP5 = 1u;
      while ((uP5 + uUnitLen) < sizeof(acDesc5k))
      {
        memcpy(acDesc5k + uP5, pcUnit, uUnitLen);
        uP5 += uUnitLen;
        if (uP5 >= 5000u)
        {
          break;
        }
      }
      acDesc5k[uP5] = '\0';
      ASSERT_TRUE(strlen(acDesc5k) >= 5000u);

      /* 清理前序 TC-L1-40 留下的未结轮次，使 Sub1/Sub2 空闲可即时接收派发 */
      {
        w2b_sql_job_st stDoneTurn;
        memset(&stDoneTurn, 0, sizeof(stDoneTurn));
        stDoneTurn.iPending = 1;
        stDoneTurn.pcSql =
            "UPDATE chat_turn SET status='done' WHERE proj_id=?1 AND status!='done';";
        stDoneTurn.i64Arg = i64ProjID;
        ASSERT_EQ_INT(dm_db_submit(w2b_exec_sql_db, w2b_exec_sql_done, &stDoneTurn), DM_OK);
        wait_until_done(&stDoneTurn.iPending);
        ASSERT_EQ_INT(stDoneTurn.iRc, DM_OK);
      }

      /* 1) 3142B 中文 batch_create: 完整无截断落库 + 完整派发 */
      memset(astSubs3k, 0, sizeof(astSubs3k));
      astSubs3k[0].pcTitle = "QA-W2-01 3KB中文任务";
      astSubs3k[0].i64AssigneeBotID = i64Sub1ID;
      astSubs3k[0].pcStage = "实现";
      astSubs3k[0].pcDesc = acDesc3k;
      astSubs3k[0].pcAcceptCriteria = "验收标准完整";
      memset(&stBReq, 0, sizeof(stBReq));
      stBReq.i64ProjID = i64ProjID;
      stBReq.pcTitle = "QA-W2-01 3KB批次";
      stBReq.pcMode = "ALL";
      stBReq.i64WakeupBotID = i64MgrBotID;
      stBReq.pstTasks = astSubs3k;
      stBReq.u32TaskCount = 1u;
      stDispCap.iCount = 0;
      memset(&stCtx, 0, sizeof(stCtx));
      stCtx.iPending = 1;
      ASSERT_EQ_INT(bf_task_batch_create(&stBReq, on_batch_create_done, &stCtx), DM_OK);
      wait_until_done(&stCtx.iPending);
      ASSERT_EQ_INT(stCtx.iRc, DM_OK);
      i64Tid3k = stCtx.stBatchCreate.ai64TaskIDs[0];
      ASSERT_TRUE(i64Tid3k > 0);
      for (int iSpin = 0; (iSpin < 60) && (stDispCap.iCount < 1); iSpin++)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      }
      ASSERT_EQ_INT(stDispCap.iCount, 1);
      ASSERT_TRUE(NULL != strstr(stDispCap.acLastPrompt, "AUTO_SUBMIT_MARKER "));
      ASSERT_TRUE(NULL != strstr(stDispCap.acLastPrompt, "契约闭环END"));
      ASSERT_TRUE(NULL != strstr(stDispCap.acLastPrompt, "验收标准完整"));
      ASSERT_EQ_INT(bf_chat_utf8_count_runes(stDispCap.acLastPrompt, strlen(stDispCap.acLastPrompt),
                                             &u32Runes),
                    DM_OK);

      /* 2) 5000B 中文 batch_create: UTF-8 字符边界安全截断 <= BF_TASK_DESC_MAX，派发合法 UTF-8 */
      memset(astSubs5k, 0, sizeof(astSubs5k));
      astSubs5k[0].pcTitle = "QA-W2-01 5KB中文任务";
      astSubs5k[0].i64AssigneeBotID = i64Sub2ID;
      astSubs5k[0].pcStage = "实现";
      astSubs5k[0].pcDesc = acDesc5k;
      astSubs5k[0].pcAcceptCriteria = "UTF8合法";
      memset(&stBReq, 0, sizeof(stBReq));
      stBReq.i64ProjID = i64ProjID;
      stBReq.pcTitle = "QA-W2-01 5KB批次";
      stBReq.pcMode = "ALL";
      stBReq.i64WakeupBotID = i64MgrBotID;
      stBReq.pstTasks = astSubs5k;
      stBReq.u32TaskCount = 1u;
      stDispCap.iCount = 0;
      memset(&stCtx, 0, sizeof(stCtx));
      stCtx.iPending = 1;
      ASSERT_EQ_INT(bf_task_batch_create(&stBReq, on_batch_create_done, &stCtx), DM_OK);
      wait_until_done(&stCtx.iPending);
      ASSERT_EQ_INT(stCtx.iRc, DM_OK);
      i64Tid5k = stCtx.stBatchCreate.ai64TaskIDs[0];
      ASSERT_TRUE(i64Tid5k > 0);
      for (int iSpin = 0; (iSpin < 60) && (stDispCap.iCount < 1); iSpin++)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      }
      ASSERT_EQ_INT(stDispCap.iCount, 1);
      ASSERT_TRUE(strlen(stDispCap.acLastPrompt) <= BF_TASK_PROMPT_CAP);
      ASSERT_EQ_INT(bf_chat_utf8_count_runes(stDispCap.acLastPrompt, strlen(stDispCap.acLastPrompt),
                                             &u32Runes),
                    DM_OK);

      /* 3) 校验 task.list 回读：3KB 100% 原样无截断；5KB <= 4096B 且逐字节合法 UTF-8 */
      memset(&stF, 0, sizeof(stF));
      stF.i64ProjID = i64ProjID;
      memset(&stCtx, 0, sizeof(stCtx));
      stCtx.iPending = 1;
      ASSERT_EQ_INT(bf_task_list(&stF, on_list_done, &stCtx), DM_OK);
      wait_until_done(&stCtx.iPending);
      ASSERT_EQ_INT(stCtx.iRc, DM_OK);
      for (u32Idx = 0u; u32Idx < stCtx.u32ListCount; u32Idx++)
      {
        if (stCtx.astList[u32Idx].i64ID == i64Tid3k)
        {
          bFound3k = DM_TRUE;
          ASSERT_EQ_INT((int64)strlen(stCtx.astList[u32Idx].acDesc), 3142);
          ASSERT_TRUE(0 == strcmp(stCtx.astList[u32Idx].acDesc, acDesc3k));
        }
        else if (stCtx.astList[u32Idx].i64ID == i64Tid5k)
        {
          size_t uStoredLen = strlen(stCtx.astList[u32Idx].acDesc);
          bFound5k = DM_TRUE;
          ASSERT_TRUE((uStoredLen > 4000u) && (uStoredLen <= BF_TASK_DESC_MAX));
          ASSERT_EQ_INT(
              bf_chat_utf8_count_runes(stCtx.astList[u32Idx].acDesc, uStoredLen, &u32Runes), DM_OK);
        }
      }
      ASSERT_TRUE(bFound3k);
      ASSERT_TRUE(bFound5k);

      /* 4) bf_task_update 写 5KB 中文 desc 亦严格 UTF-8 边界安全截断 */
      memset(&stUReq, 0, sizeof(stUReq));
      stUReq.i64ID = i64Tid5k;
      stUReq.u32Mask = BF_TASK_PATCH_DESC;
      stUReq.pcDesc = acDesc5k;
      memset(&stCtx, 0, sizeof(stCtx));
      stCtx.iPending = 1;
      ASSERT_EQ_INT(bf_task_update(&stUReq, on_item_done, &stCtx), DM_OK);
      wait_until_done(&stCtx.iPending);
      ASSERT_EQ_INT(stCtx.iRc, DM_OK);
      ASSERT_TRUE((strlen(stCtx.stItem.acDesc) > 4000u) &&
                  (strlen(stCtx.stItem.acDesc) <= BF_TASK_DESC_MAX));
      ASSERT_EQ_INT(
          bf_chat_utf8_count_runes(stCtx.stItem.acDesc, strlen(stCtx.stItem.acDesc), &u32Runes),
          DM_OK);
    }

    /* TC-L1-36: 删除 Sub3 的 dm_human 会话后触发定时日程 -> 自动重建 dm_human 并成功投递 */
    {
      w2b_sql_job_st stSql;
      bf_task_schedule_upsert_req_st stSReq;

      memset(&stSql, 0, sizeof(stSql));
      stSql.iPending = 1;
      stSql.pcSql = "DELETE FROM chat_conv WHERE kind='dm_human' AND id IN "
                    "(SELECT conv_id FROM chat_conv_member WHERE bot_id=?1);";
      stSql.i64Arg = i64Sub3ID;
      ASSERT_EQ_INT(dm_db_submit(w2b_exec_sql_db, w2b_exec_sql_done, &stSql), DM_OK);
      wait_until_done(&stSql.iPending);
      ASSERT_EQ_INT(stSql.iRc, DM_OK);

      stDispCap.iCount = 0;
      memset(&stSReq, 0, sizeof(stSReq));
      stSReq.i64ProjID = i64ProjID;
      stSReq.i64BotID = i64Sub3ID;
      stSReq.pcExpr = "every:60s";
      stSReq.pcPrompt = "缺失私聊自愈巡检";
      stSReq.bEnabled = DM_TRUE;
      stSReq.bRunNow = DM_TRUE;
      memset(&stCtx, 0, sizeof(stCtx));
      stCtx.iPending = 1;
      ASSERT_EQ_INT(bf_task_schedule_upsert(&stSReq, on_sched_upsert_done, &stCtx), DM_OK);
      wait_until_done(&stCtx.iPending);
      ASSERT_EQ_INT(stCtx.iRc, DM_OK);
      for (int iSpin = 0; (iSpin < 80) && (stDispCap.iCount < 1); iSpin++)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      }
      ASSERT_EQ_INT(stDispCap.iCount, 1);
      ASSERT_EQ_INT(stDispCap.i64LastBotID, i64Sub3ID);
      ASSERT_TRUE(NULL != strstr(stDispCap.acLastPrompt, "[定时日程 #"));
      ASSERT_TRUE(NULL != strstr(stDispCap.acLastPrompt, "缺失私聊自愈巡检"));
    }
  }

  drain_loop();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  dm_db_close();
  drain_loop();
  (void)dm_fs_rm_rf(acBase);
  printf("[PASS] W2-B task features (TC-L1-08/09/34/35/36/40/42)\n");
}

static bool_t g_bW75MockBotProgress = DM_TRUE;
static bool_t test_w75_bot_progress_hook(dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)i64BotID;
  (void)pvUser;
  return g_bW75MockBotProgress;
}

static void test_w75_bf576_batch_single_ext_and_cas(void)
{
  char acBase[256];
  char acDb[320];
  bf_task_batch_create_req_st stBReq;
  bf_task_batch_sub_req_st astSubs[1];
  test_tk_ctx_st stCtx;
  int64 i64BatchID = 0;

  make_temp_dir("w75_bf576", acBase, sizeof(acBase));
  (void)snprintf(acDb, sizeof(acDb), "%s/task_w75.db", acBase);
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(&(bf_svc_sync_opt_st){.pcLocalDeviceID = "dev_w75"}), DM_OK);
  ASSERT_EQ_INT(
      bf_svc_sec_init(&(bf_svc_sec_hooks_st){.pcDataDir = acBase, .bIsolatedSecrets = DM_TRUE}),
      DM_OK);
  ASSERT_EQ_INT(bf_biz_workspace_init(&(bf_biz_workspace_hooks_st){.pcLocalDeviceID = "dev_w75"}),
                DM_OK);
  ASSERT_EQ_INT(bf_biz_chat_init(&(bf_biz_chat_hooks_st){.pcLocalDeviceID = "dev_w75"}), DM_OK);
  ASSERT_EQ_INT(bf_biz_task_init_with_defaults(NULL, NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 挂载 Bot 活性探针：首轮超时若子 Bot 有进展则 0-Token 自动单次续期 +600s */
  g_bW75MockBotProgress = DM_TRUE;
  bf_task_set_bot_progress_hook(test_w75_bot_progress_hook, NULL);

  memset(astSubs, 0, sizeof(astSubs));
  astSubs[0].i64AssigneeBotID = 501;
  astSubs[0].pcTitle = "BF-576 slow work";
  memset(&stBReq, 0, sizeof(stBReq));
  stBReq.i64ProjID = 1;
  stBReq.pcTitle = "W7.5 BF-576 batch";
  stBReq.pcMode = "ALL";
  stBReq.i32QuorumCnt = 0;
  stBReq.i64WakeupBotID = 100;
  stBReq.u32TimeoutSec = 5u;
  stBReq.pstTasks = astSubs;
  stBReq.u32TaskCount = 1u;
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_task_batch_create(&stBReq, on_batch_create_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  i64BatchID = stCtx.stBatchCreate.i64BatchID;

  /* 第 1 次 sweep：命中 0-Token 单次续期，批次仍保持 OPEN */
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_task_batch_sweep_timeouts(9999999999999LL, on_op_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_task_batch_get(i64BatchID, on_batch_get_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_TRUE(0 == strcmp(stCtx.stBatch.acStatus, "OPEN"));

  /* 第 2 次 sweep（推进超过 +600s 单次续期窗口后不再无限续期）：CAS 唯一触发 TIMED_OUT */
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_task_batch_sweep_timeouts(9999999999999LL + 600001LL, on_op_done, &stCtx),
                DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_task_batch_get(i64BatchID, on_batch_get_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_TRUE(0 == strcmp(stCtx.stBatch.acStatus, "TIMED_OUT"));

  bf_task_set_bot_progress_hook(NULL, NULL);
  drain_loop();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  dm_db_close();
  drain_loop();
  (void)dm_fs_rm_rf(acBase);
  printf("[PASS] W7.5 BF-576 Layer3 task_batch 0-Token single extension & CAS single wakeup\n");
}

/* ======================== DE-S3A P2-W9-03 专项用例（自 test_biz_task_de_s3a 迁入）
 * ======================== */

typedef struct s3a_batch_wait
{
  int iPending;
  int iRc;
  bf_task_batch_create_res_st stRes;
} s3a_batch_wait_st;

static void s3a_on_batch_created(dm_in int iRc, dm_in const bf_task_batch_create_res_st *pstRes,
                                 dm_io void *pvUser)
{
  s3a_batch_wait_st *pstW = (s3a_batch_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstRes)
  {
    pstW->stRes = *pstRes;
  }
  pstW->iPending = 0;
}

typedef struct s3a_hook_cap
{
  uint32 u32Count;
  uint32 u32OkCount;
  uint32 u32FailCount;
  uint32 u32MaxDepth;
} s3a_hook_cap_st;

static void s3a_on_sync_dispatch_hook(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                                      dm_in int64 i64AssigneeBotID, dm_in const char *pcTitle,
                                      dm_in const char *pcDesc, dm_in const char *pcAcceptCriteria,
                                      dm_io void *pvUser)
{
  s3a_hook_cap_st *pstCap = (s3a_hook_cap_st *)pvUser;
  uint32 u32D = 0u;
  uint32 u32C = 0u;
  int iRc = DM_OK;
  (void)i64TaskID;
  (void)i64AssigneeBotID;
  (void)pcTitle;
  (void)pcDesc;
  (void)pcAcceptCriteria;

  pstCap->u32Count++;
  iRc = bf_chat__collab_step_task_chain(i64ProjID, 0, &u32D, &u32C);
  if (DM_OK == iRc)
  {
    pstCap->u32OkCount++;
    if (u32D > pstCap->u32MaxDepth)
    {
      pstCap->u32MaxDepth = u32D;
    }
  }
  else
  {
    pstCap->u32FailCount++;
  }
}

typedef struct s3a_bot_wait
{
  int iPending;
  int iRc;
  int64 i64BotID;
} s3a_bot_wait_st;

static void s3a_on_bot_done(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                            dm_io void *pvUser)
{
  s3a_bot_wait_st *pstW = (s3a_bot_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->i64BotID = (NULL != pstOut) ? pstOut->i64BotID : 0;
  pstW->iPending = 0;
}

typedef struct s3a_count_ctx
{
  int iPending;
  int iRc;
  int64 i64Count;
} s3a_count_ctx_st;

static int s3a_count_dispatch_turns_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  s3a_count_ctx_st *pstC = (s3a_count_ctx_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(
      pstDb, "SELECT COUNT(*) FROM chat_turn WHERE proj_id=9032 AND trigger_by='task_chain';",
      &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    pstC->i64Count = dm_db_col_int64(pstStmt, 0);
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static void s3a_count_dispatch_turns_done(dm_in int iRc, dm_io void *pvUser)
{
  s3a_count_ctx_st *pstC = (s3a_count_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending = 0;
}

static int s3a_query_dispatch_turn_count(dm_out int64 *pi64CountOut)
{
  s3a_count_ctx_st stC;
  memset(&stC, 0, sizeof(stC));
  stC.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(s3a_count_dispatch_turns_job, s3a_count_dispatch_turns_done, &stC),
                DM_OK);
  wait_until_done(&stC.iPending);
  ASSERT_EQ_INT(stC.iRc, DM_OK);
  *pi64CountOut = stC.i64Count;
  return 0;
}

static void test_p2_w9_03_batch_15_sync_hook_and_chain_guard(void)
{
  bf_test_db_fixture_st stFix;
  bf_biz_chat_hooks_st stChatH;
  bf_biz_task_hooks_st stTaskH;
  s3a_hook_cap_st stCap;
  bf_task_batch_sub_req_st astSubs[15];
  char aacTitles[15][48];
  bf_task_batch_create_req_st stReq;
  s3a_batch_wait_st stW;
  uint32 u32I = 0u;
  uint32 u32D = 0u;
  uint32 u32C = 0u;
  int64 i64Proj = 9031;

  ASSERT_EQ_INT(bf_test_db_fixture_open_ex(&stFix, "de3a_w9_03a", "w903a.db", DM_TRUE), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  memset(&stChatH, 0, sizeof(stChatH));
  stChatH.pcLocalDeviceID = "dev_s3a";
  ASSERT_EQ_INT(bf_biz_chat_init(&stChatH), DM_OK);
  memset(&stCap, 0, sizeof(stCap));
  memset(&stTaskH, 0, sizeof(stTaskH));
  stTaskH.pfOnTaskDispatchedDetail = s3a_on_sync_dispatch_hook;
  stTaskH.pvUser = &stCap;
  ASSERT_EQ_INT(bf_biz_task_init(&stTaskH), DM_OK);
  dm_set_init_phase(DM_FALSE);

  bf_chat__collab_on_human_activity(i64Proj);
  memset(astSubs, 0, sizeof(astSubs));
  for (u32I = 0u; u32I < 15u; u32I++)
  {
    (void)snprintf(aacTitles[u32I], sizeof(aacTitles[u32I]), "BatchSub-%02u",
                   (unsigned)(u32I + 1u));
    astSubs[u32I].i64AssigneeBotID = 100 + (int64)u32I;
    astSubs[u32I].pcTitle = aacTitles[u32I];
    astSubs[u32I].pcStage = "制作";
  }
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64ProjID = i64Proj;
  stReq.pcTitle = "Batch 15 subtasks";
  stReq.pcMode = "ALL";
  stReq.i64WakeupBotID = 99;
  stReq.pstTasks = astSubs;
  stReq.u32TaskCount = 15u;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(bf_task_batch_create(&stReq, s3a_on_batch_created, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stW.iRc, DM_OK);
  ASSERT_EQ_INT(stW.stRes.u32TaskCount, 15u);
  ASSERT_EQ_INT(stCap.u32Count, 15u);
  ASSERT_EQ_INT(stCap.u32OkCount, 15u);
  ASSERT_EQ_INT(stCap.u32FailCount, 0u);
  ASSERT_EQ_INT(stCap.u32MaxDepth, 1u);

  /* 验证真实单链深度 12 防护绝未弱化：连续 12 跳放行，第 13 跳精准熔断 */
  bf_chat__collab_on_human_activity(i64Proj);
  for (u32I = 0u; u32I < BF_CHAT_TASK_CHAIN_DEPTH_MAX; u32I++)
  {
    ASSERT_EQ_INT(bf_chat__collab_step_task_chain(i64Proj, 0, &u32D, &u32C), DM_OK);
    ASSERT_EQ_INT(u32D, u32I + 1u);
  }
  ASSERT_EQ_INT(bf_chat__collab_step_task_chain(i64Proj, 0, &u32D, &u32C),
                BF_CHAT_E_PINGPONG_LIMIT);

  drain_loop();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  bf_test_db_fixture_close(&stFix);
  printf("  [PASS] TC-DE-S3A-W9-03a: 15-subtask batch loop resets depth per item; real depth-12 "
         "intact\n");
}

static void test_p2_w9_03_batch_15_default_async_wiring(void)
{
  bf_test_db_fixture_st stFix;
  bf_biz_workspace_hooks_st stWsH;
  bf_biz_chat_hooks_st stChatH;
  bf_chat_bot_create_in_st stBIn;
  s3a_bot_wait_st stBotW;
  bf_task_batch_sub_req_st astSubs[15];
  char aacBotNames[15][32];
  char aacTitles[15][48];
  int64 ai64Bots[15];
  bf_task_batch_create_req_st stReq;
  s3a_batch_wait_st stW;
  int64 i64Proj = 9032;
  int64 i64TurnCnt = 0;
  uint32 u32I = 0u;
  int iSpin = 0;
  char acSavedDir[BF_TEST_DB_PATH_CAP];

  ASSERT_EQ_INT(bf_test_db_fixture_open_ex(&stFix, "de3a_w9_03b", "w903b.db", DM_TRUE), DM_OK);
  snprintf(acSavedDir, sizeof(acSavedDir), "%s", stFix.acDir);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sec_init(NULL), DM_OK);
  memset(&stWsH, 0, sizeof(stWsH));
  stWsH.pcLocalDeviceID = "dev_s3a";
  stWsH.pcLocalOs = "darwin";
  stWsH.pcBackupDir = stFix.acDir;
  ASSERT_EQ_INT(bf_biz_workspace_init(&stWsH), DM_OK);
  memset(&stChatH, 0, sizeof(stChatH));
  stChatH.pcLocalDeviceID = "dev_s3a";
  ASSERT_EQ_INT(bf_biz_chat_init(&stChatH), DM_OK);
  ASSERT_EQ_INT(bf_biz_task_init_with_defaults(NULL, NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(ai64Bots, 0, sizeof(ai64Bots));
  for (u32I = 0u; u32I < 15u; u32I++)
  {
    (void)snprintf(aacBotNames[u32I], sizeof(aacBotNames[u32I]), "BatchWorker%02u",
                   (unsigned)(u32I + 1u));
    memset(&stBIn, 0, sizeof(stBIn));
    stBIn.i64ProjID = i64Proj;
    stBIn.pcName = aacBotNames[u32I];
    stBIn.pcExecDeviceID = "dev_s3a";
    stBIn.pcVendor = "claude";
    stBIn.pcModel = "sonnet";
    memset(&stBotW, 0, sizeof(stBotW));
    stBotW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, s3a_on_bot_done, &stBotW), DM_OK);
    wait_until_done(&stBotW.iPending);
    ASSERT_EQ_INT(stBotW.iRc, DM_OK);
    ai64Bots[u32I] = stBotW.i64BotID;
  }

  bf_chat__collab_on_human_activity(i64Proj);
  memset(astSubs, 0, sizeof(astSubs));
  for (u32I = 0u; u32I < 15u; u32I++)
  {
    (void)snprintf(aacTitles[u32I], sizeof(aacTitles[u32I]), "AsyncSub-%02u",
                   (unsigned)(u32I + 1u));
    astSubs[u32I].i64AssigneeBotID = ai64Bots[u32I];
    astSubs[u32I].pcTitle = aacTitles[u32I];
    astSubs[u32I].pcStage = "制作";
  }
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64ProjID = i64Proj;
  stReq.pcTitle = "Async 15-subtask batch";
  stReq.pcMode = "ALL";
  stReq.i64WakeupBotID = ai64Bots[0];
  stReq.pstTasks = astSubs;
  stReq.u32TaskCount = 15u;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(bf_task_batch_create(&stReq, s3a_on_batch_created, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stW.iRc, DM_OK);

  /* 等待所有 15 个独立 Bot 的异步 [任务派发 #...] 落库并起轮（绝不在第 13 张误触深度 12） */
  for (iSpin = 0; iSpin < 160; iSpin++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    ASSERT_EQ_INT(s3a_query_dispatch_turn_count(&i64TurnCnt), 0);
    if (i64TurnCnt >= 15)
    {
      break;
    }
    dm_sleep(5u);
  }
  ASSERT_EQ_INT(i64TurnCnt, 15);

  drain_loop();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  bf_test_db_fixture_close(&stFix);
  drain_loop();
  ASSERT_EQ_INT(bf_test_db_fixture_path_exists(acSavedDir), DM_FALSE);
  printf(
      "  [PASS] TC-DE-S3A-W9-03b: default async wiring starts all 15/15 batch task_chain turns\n");
}

typedef struct bf904_sync_job
{
  test_tk_ctx_st *pstCtx;
  bf_sync_apply_fn pfApply;
  bf_sync_delete_fn pfDelete;
  void *pvCtx;
  char acUid[BF_TASK_UID_CAP];
  char acJson[1024];
  int iRowCnt;
  int iTombCnt;
  bool_t bCheckOnly;
} bf904_sync_job_st;

static int bf904_sync_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf904_sync_job_st *pstJ = (bf904_sync_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  if (DM_FALSE == pstJ->bCheckOnly)
  {
    if (NULL != pstJ->pfDelete)
    {
      iRc = pstJ->pfDelete(pstDb, pstJ->acUid, pstJ->pvCtx);
    }
    else if (NULL != pstJ->pfApply)
    {
      iRc = pstJ->pfApply(pstDb, pstJ->acUid, pstJ->acJson, pstJ->pvCtx);
    }
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT COUNT(*) FROM task_schedule WHERE sched_uid=?1;", &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pstJ->acUid, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      pstJ->iRowCnt = dm_db_col_int(pstS, 0);
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT COUNT(*) FROM sync_tombstone "
                          "WHERE entity_type='task_schedule' AND entity_uid=?1;",
                          &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pstJ->acUid, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      pstJ->iTombCnt = dm_db_col_int(pstS, 0);
    }
    dm_db_finalize(pstS);
  }
  return DM_OK;
}

static void bf904_sync_job_done(dm_in int iRc, dm_io void *pvUser)
{
  bf904_sync_job_st *pstJ = (bf904_sync_job_st *)pvUser;
  pstJ->pstCtx->iRc = iRc;
  pstJ->pstCtx->iPending--;
}

typedef struct bf904_fire_cap
{
  uint32 u32Fires;
} bf904_fire_cap_st;

static void bf904_on_sched_fire(dm_in int64 i64SchedID, dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                dm_in const char *pcPrompt, dm_in bool_t bRunNow,
                                dm_io void *pvUser)
{
  bf904_fire_cap_st *pstCap = (bf904_fire_cap_st *)pvUser;
  (void)i64SchedID;
  (void)i64ProjID;
  (void)i64BotID;
  (void)pcPrompt;
  (void)bRunNow;
  if (NULL != pstCap)
  {
    pstCap->u32Fires++;
  }
}

typedef struct bf904_proj_wait
{
  int iPending;
  int iRc;
  int64 i64ProjID;
  char acProjUID[64];
  int64 i64BotID;
  char acBotUID[64];
} bf904_proj_wait_st;

static void bf904_on_proj_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstProj,
                                  dm_io void *pvUser)
{
  bf904_proj_wait_st *pstW = (bf904_proj_wait_st *)pvUser;
  pstW->iRc = iRc;
  if ((DM_OK == iRc) && (NULL != pstProj))
  {
    pstW->i64ProjID = pstProj->i64ID;
    snprintf(pstW->acProjUID, sizeof(pstW->acProjUID), "%s", pstProj->acProjUID);
    pstW->i64BotID = pstProj->i64ManagerBotID;
  }
  pstW->iPending--;
}

static void bf904_on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstBot,
                                 dm_io void *pvUser)
{
  bf904_proj_wait_st *pstW = (bf904_proj_wait_st *)pvUser;
  pstW->iRc = iRc;
  if ((DM_OK == iRc) && (NULL != pstBot))
  {
    pstW->i64BotID = pstBot->i64BotID;
    snprintf(pstW->acBotUID, sizeof(pstW->acBotUID), "%s", pstBot->acBotUID);
  }
  pstW->iPending--;
}

static bool_t bf904_ram_has_sched_uid(dm_in const char *pcUid, dm_out int64 *pi64IDOut,
                                      dm_out bool_t *pbEnabledOut)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_TASK__SCHED_CACHE_MAX; u32I++)
  {
    if ((DM_TRUE == g_stTaskMgr.astScheds[u32I].bUsed) &&
        (0 == strcmp(g_stTaskMgr.astScheds[u32I].acSchedUID, pcUid)))
    {
      if (NULL != pi64IDOut)
      {
        *pi64IDOut = g_stTaskMgr.astScheds[u32I].i64ID;
      }
      if (NULL != pbEnabledOut)
      {
        *pbEnabledOut = g_stTaskMgr.astScheds[u32I].bEnabled;
      }
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void test_bf904_bf906_sched_sync_del_and_primary_guard(void)
{
  bf_test_db_fixture_st stFix;
  bf_biz_workspace_hooks_st stWsH;
  bf_biz_chat_hooks_st stChatH;
  bf_biz_task_hooks_st stTaskH;
  bf904_fire_cap_st stFire;
  bf904_proj_wait_st stPW;
  bf_ws_proj_create_req_st stProjReq;
  bf_chat_bot_create_in_st stBotIn;
  bf_task_schedule_upsert_req_st stUp;
  test_tk_ctx_st stCtx;
  bf__sync_entity_st *pstEnt = NULL;
  bf904_sync_job_st stSJ;
  uint32 u32I = 0u;
  int64 i64S1ID = 0;
  char acS1UID[BF_TASK_UID_CAP];
  char acS2UID[BF_TASK_UID_CAP];
  int64 i64S3ID = 0;
  int64 i64RemoteID = 0;
  bool_t bRemoteEn = DM_FALSE;
  char acKey[BF_SCHED_KEY_CAP];

  ASSERT_EQ_INT(bf_test_db_fixture_open_ex(&stFix, "bf904_sched", "bf904.db", DM_TRUE), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sec_init(NULL), DM_OK);
  memset(&stWsH, 0, sizeof(stWsH));
  stWsH.pcLocalDeviceID = "dev_bf904";
  stWsH.pcLocalOs = (':' == stFix.acDir[1]) ? "windows" : "macos";
  stWsH.pcBackupDir = stFix.acDir;
  ASSERT_EQ_INT(bf_biz_workspace_init(&stWsH), DM_OK);
  memset(&stChatH, 0, sizeof(stChatH));
  stChatH.pcLocalDeviceID = "dev_bf904";
  ASSERT_EQ_INT(bf_biz_chat_init(&stChatH), DM_OK);
  memset(&stFire, 0, sizeof(stFire));
  memset(&stTaskH, 0, sizeof(stTaskH));
  stTaskH.pfOnScheduleFire = bf904_on_sched_fire;
  stTaskH.pvUser = &stFire;
  ASSERT_EQ_INT(bf_biz_task_init(&stTaskH), DM_OK);
  dm_set_init_phase(DM_FALSE);

  for (u32I = 0u; u32I < BF_SYNC_ENTITY_MAX; u32I++)
  {
    if ((DM_TRUE == g_stSync.astEntities[u32I].bUsed) &&
        (0 == strcmp(g_stSync.astEntities[u32I].acType, "task_schedule")))
    {
      pstEnt = &g_stSync.astEntities[u32I];
      break;
    }
  }
  ASSERT_TRUE(NULL != pstEnt);
  ASSERT_TRUE(NULL != pstEnt->stReg.pfAfterCommit);

  memset(&stPW, 0, sizeof(stPW));
  memset(&stProjReq, 0, sizeof(stProjReq));
  stProjReq.pcName = "BF904 Proj";
  stProjReq.pcWorkDir = stFix.acDir;
  stPW.iPending = 1;
  ASSERT_EQ_INT(bf_ws_proj_create(&stProjReq, bf904_on_proj_created, &stPW), DM_OK);
  wait_until_done(&stPW.iPending);
  ASSERT_EQ_INT(stPW.iRc, DM_OK);

  memset(&stBotIn, 0, sizeof(stBotIn));
  stBotIn.i64ProjID = stPW.i64ProjID;
  stBotIn.pcName = "BF904Bot";
  stBotIn.pcExecDeviceID = "dev_bf904";
  stBotIn.pcVendor = "claude";
  stBotIn.pcModel = "sonnet";
  stPW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBotIn, bf904_on_bot_created, &stPW), DM_OK);
  wait_until_done(&stPW.iPending);
  ASSERT_EQ_INT(stPW.iRc, DM_OK);

  /* 1) Remote sync delete immediately disarms M5 timer & clears RAM cache (0 fires) */
  memset(&stUp, 0, sizeof(stUp));
  stUp.i64ProjID = stPW.i64ProjID;
  stUp.i64BotID = stPW.i64BotID;
  stUp.pcExpr = "every:60s";
  stUp.pcPrompt = "ghost timer test 1";
  stUp.bEnabled = DM_TRUE;
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_task_schedule_upsert(&stUp, on_sched_upsert_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  i64S1ID = stCtx.stSchedUpsert.i64ID;
  snprintf(acS1UID, sizeof(acS1UID), "%s", stCtx.stSchedUpsert.acSchedUID);
  ASSERT_TRUE(DM_TRUE == bf904_ram_has_sched_uid(acS1UID, NULL, NULL));

  memset(&stSJ, 0, sizeof(stSJ));
  stSJ.pstCtx = &stCtx;
  stSJ.pfDelete = pstEnt->stReg.pfDelete;
  stSJ.pvCtx = pstEnt->stReg.pvCtx;
  snprintf(stSJ.acUid, sizeof(stSJ.acUid), "%s", acS1UID);
  stCtx.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(bf904_sync_db_job, bf904_sync_job_done, &stSJ), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_EQ_INT(stSJ.iRowCnt, 0);
  pstEnt->stReg.pfAfterCommit(1u, pstEnt->stReg.pvCtx);
  drain_loop();
  ASSERT_TRUE(DM_FALSE == bf904_ram_has_sched_uid(acS1UID, NULL, NULL));
  (void)snprintf(acKey, sizeof(acKey), "biz_task.sched.%lld", (long long)i64S1ID);
  ASSERT_EQ_INT(sched_cancel_key(acKey), DM_NOT_FOUND);
  ASSERT_EQ_INT(stFire.u32Fires, 0u);

  /* 2) Remote sync apply refreshes RAM cache and arms/disarms cleanly */
  memset(&stSJ, 0, sizeof(stSJ));
  stSJ.pstCtx = &stCtx;
  stSJ.pfApply = pstEnt->stReg.pfApply;
  stSJ.pvCtx = pstEnt->stReg.pvCtx;
  snprintf(stSJ.acUid, sizeof(stSJ.acUid), "sch_bf904_remote_01");
  (void)snprintf(stSJ.acJson, sizeof(stSJ.acJson),
                 "{\"sched_uid\":\"sch_bf904_remote_01\",\"proj_uid\":\"%s\","
                 "\"bot_uid\":\"%s\",\"expr\":\"every:60s\",\"prompt\":\"remote put\","
                 "\"enabled\":1,\"next_run_ms\":%lld}",
                 stPW.acProjUID, stPW.acBotUID, (long long)(bf_now_utc_ms() + 60000LL));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(bf904_sync_db_job, bf904_sync_job_done, &stSJ), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  pstEnt->stReg.pfAfterCommit(1u, pstEnt->stReg.pvCtx);
  drain_loop();
  ASSERT_TRUE(DM_TRUE == bf904_ram_has_sched_uid("sch_bf904_remote_01", &i64RemoteID, &bRemoteEn));
  ASSERT_TRUE((i64RemoteID > 0) && (DM_TRUE == bRemoteEn));

  (void)snprintf(stSJ.acJson, sizeof(stSJ.acJson),
                 "{\"sched_uid\":\"sch_bf904_remote_01\",\"proj_uid\":\"%s\","
                 "\"bot_uid\":\"%s\",\"expr\":\"every:60s\",\"prompt\":\"remote off\","
                 "\"enabled\":0,\"next_run_ms\":%lld}",
                 stPW.acProjUID, stPW.acBotUID, (long long)(bf_now_utc_ms() + 60000LL));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(bf904_sync_db_job, bf904_sync_job_done, &stSJ), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  pstEnt->stReg.pfAfterCommit(1u, pstEnt->stReg.pvCtx);
  drain_loop();
  ASSERT_TRUE(DM_TRUE == bf904_ram_has_sched_uid("sch_bf904_remote_01", &i64RemoteID, &bRemoteEn));
  ASSERT_TRUE(DM_FALSE == bRemoteEn);
  (void)snprintf(acKey, sizeof(acKey), "biz_task.sched.%lld", (long long)i64RemoteID);
  ASSERT_EQ_INT(sched_cancel_key(acKey), DM_NOT_FOUND);

  /* 3) Delete by sched_uid + project isolation + atomic durable tombstone in DELETE tx */
  stUp.pcPrompt = "delete by sched_uid test 2";
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_task_schedule_upsert(&stUp, on_sched_upsert_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  snprintf(acS2UID, sizeof(acS2UID), "%s", stCtx.stSchedUpsert.acSchedUID);

  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_task_schedule_delete_ex(0, acS2UID, 0, "proj_wrong_bf904", on_op_done, &stCtx),
                DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_PERM);

  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_task_schedule_delete_ex(0, acS2UID, 0, stPW.acProjUID, on_op_done, &stCtx),
                DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_TRUE(DM_FALSE == bf904_ram_has_sched_uid(acS2UID, NULL, NULL));

  memset(&stSJ, 0, sizeof(stSJ));
  stSJ.pstCtx = &stCtx;
  stSJ.bCheckOnly = DM_TRUE;
  snprintf(stSJ.acUid, sizeof(stSJ.acUid), "%s", acS2UID);
  stCtx.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(bf904_sync_db_job, bf904_sync_job_done, &stSJ), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stSJ.iRowCnt, 0);
  ASSERT_EQ_INT(stSJ.iTombCnt, 1);

  /* 4) BF-906: Non-primary never fires */
  ASSERT_TRUE(DM_TRUE == sched_is_primary());
  stUp.pcPrompt = "primary guard test 3";
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_task_schedule_upsert(&stUp, on_sched_upsert_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  i64S3ID = stCtx.stSchedUpsert.i64ID;
  sched_set_primary(DM_FALSE, 2u);
  ASSERT_TRUE(DM_FALSE == sched_is_primary());
  (void)snprintf(acKey, sizeof(acKey), "biz_task.sched.%lld", (long long)i64S3ID);
  ASSERT_EQ_INT(sched_cancel_key(acKey), DM_NOT_FOUND);
  ASSERT_EQ_INT(stFire.u32Fires, 0u);

  drain_loop();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  bf_test_db_fixture_close(&stFix);
  drain_loop();
  printf("  [PASS] BF-904/BF-906: sync del disarms M5, sched_uid atomic tombstone, non-primary 0 "
         "fires\n");
}

typedef struct bf907_disp_cap
{
  uint32 u32Count;
  int64 i64ConvID;
  int64 i64BotID;
  char acPrompt[2048];
} bf907_disp_cap_st;

static void bf907_on_chat_dispatch(dm_in const bf_chat_dispatch_out_st *pstDisp, dm_io void *pvUser)
{
  bf907_disp_cap_st *pstC = (bf907_disp_cap_st *)pvUser;
  if ((NULL == pstC) || (NULL == pstDisp))
    return;
  pstC->u32Count++;
  pstC->i64ConvID = pstDisp->i64ConvID;
  pstC->i64BotID = pstDisp->i64BotID;
  snprintf(pstC->acPrompt, sizeof(pstC->acPrompt), "%s",
           (NULL != pstDisp->pcMergedPrompt) ? pstDisp->pcMergedPrompt : "");
}

static void test_bf883_bf907_task_submit_channel_and_retry_clean(void)
{
  bf_test_db_fixture_st stFix;
  bf_biz_workspace_hooks_st stWsH;
  bf_biz_chat_hooks_st stChatH;
  bf907_disp_cap_st stDisp;
  bf904_proj_wait_st stPW;
  bf904_proj_wait_st stDirW;
  bf904_proj_wait_st stBW;
  bf_ws_proj_create_req_st stProjReq;
  bf_chat_bot_create_in_st stBotIn;
  bf_task_create_req_st stTReq;
  test_tk_ctx_st stCtx;
  int iSpin = 0;

  ASSERT_EQ_INT(bf_test_db_fixture_open_ex(&stFix, "bf907_submit", "bf907.db", DM_TRUE), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sec_init(NULL), DM_OK);
  memset(&stWsH, 0, sizeof(stWsH));
  stWsH.pcLocalDeviceID = "dev_bf907";
  stWsH.pcLocalOs = (':' == stFix.acDir[1]) ? "windows" : "macos";
  stWsH.pcBackupDir = stFix.acDir;
  ASSERT_EQ_INT(bf_biz_workspace_init(&stWsH), DM_OK);
  memset(&stDisp, 0, sizeof(stDisp));
  memset(&stChatH, 0, sizeof(stChatH));
  stChatH.pcLocalDeviceID = "dev_bf907";
  stChatH.pfOnDispatch = bf907_on_chat_dispatch;
  stChatH.pvUser = &stDisp;
  ASSERT_EQ_INT(bf_biz_chat_init(&stChatH), DM_OK);
  ASSERT_EQ_INT(bf_biz_task_init_with_defaults(NULL, NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stPW, 0, sizeof(stPW));
  memset(&stProjReq, 0, sizeof(stProjReq));
  stProjReq.pcName = "BF907 Proj";
  stProjReq.pcWorkDir = stFix.acDir;
  stPW.iPending = 1;
  ASSERT_EQ_INT(bf_ws_proj_create(&stProjReq, bf904_on_proj_created, &stPW), DM_OK);
  wait_until_done(&stPW.iPending);
  ASSERT_EQ_INT(stPW.iRc, DM_OK);

  memset(&stDirW, 0, sizeof(stDirW));
  memset(&stBotIn, 0, sizeof(stBotIn));
  stBotIn.i64ProjID = stPW.i64ProjID;
  stBotIn.pcName = "BF907Director";
  stBotIn.pcExecDeviceID = "dev_bf907";
  stBotIn.pcVendor = "claude";
  stBotIn.pcModel = "sonnet";
  stDirW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBotIn, bf904_on_bot_created, &stDirW), DM_OK);
  wait_until_done(&stDirW.iPending);
  ASSERT_EQ_INT(stDirW.iRc, DM_OK);

  memset(&stBW, 0, sizeof(stBW));
  memset(&stBotIn, 0, sizeof(stBotIn));
  stBotIn.i64ProjID = stPW.i64ProjID;
  stBotIn.pcName = "BF907Worker";
  stBotIn.pcExecDeviceID = "dev_bf907";
  stBotIn.pcVendor = "claude";
  stBotIn.pcModel = "sonnet";
  stBW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBotIn, bf904_on_bot_created, &stBW), DM_OK);
  wait_until_done(&stBW.iPending);
  ASSERT_EQ_INT(stBW.iRc, DM_OK);

  bf_chat__collab_on_human_activity(stPW.i64ProjID);
  memset(&stTReq, 0, sizeof(stTReq));
  stTReq.i64ProjID = stPW.i64ProjID;
  stTReq.i64CreatorBotID = stDirW.i64BotID;
  stTReq.i64AssigneeBotID = stBW.i64BotID;
  stTReq.pcTitle = "BF907 Task";
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_task_create(&stTReq, on_create_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  for (iSpin = 0; (iSpin < 40) && (stDisp.u32Count < 1u); iSpin++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(5u);
  }

  /* Worker submits task -> Director wakes in dm_bot with [CHANNEL ...] + [ROUTE_HINT] */
  stDisp.acPrompt[0] = '\0';
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_task_submit(stCtx.stCreate.i64ID, "bf907 qa deliverable", on_op_done, &stCtx),
                DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  for (iSpin = 0; (iSpin < 60) && ('\0' == stDisp.acPrompt[0]); iSpin++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(5u);
  }
  ASSERT_EQ_INT(stDisp.i64BotID, stDirW.i64BotID);
  ASSERT_TRUE(0 == strncmp(stDisp.acPrompt, "[CHANNEL conv_id=", 17u));
  ASSERT_TRUE(NULL != strstr(stDisp.acPrompt, "kind=dm_bot"));
  ASSERT_TRUE(NULL != strstr(stDisp.acPrompt, "reply_mode=bot_telegraphic"));
  ASSERT_TRUE(NULL != strstr(stDisp.acPrompt, "[ROUTE_HINT:"));
  ASSERT_TRUE(NULL != strstr(stDisp.acPrompt, "botflow_chat_send(conv_id="));
  ASSERT_TRUE(NULL != strstr(stDisp.acPrompt, "bf907 qa deliverable"));

  drain_loop();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  bf_test_db_fixture_close(&stFix);
  drain_loop();
  printf("  [PASS] BF-907/BF-883: [任务提审] injects [CHANNEL] + [ROUTE_HINT] in dm_bot\n");
}

int main(void)
{
  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  test_task_full_lifecycle();
  test_w2b_task_features();
  test_w75_bf576_batch_single_ext_and_cas();
  test_p2_w9_03_batch_15_sync_hook_and_chain_guard();
  test_p2_w9_03_batch_15_default_async_wiring();
  test_bf904_bf906_sched_sync_del_and_primary_guard();
  test_bf883_bf907_task_submit_channel_and_retry_clean();

  (void)dm_loop_close(dm_default_loop());
  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] test_biz_task leaked: %zu bytes\n", dm_mem_leaked_bytes());
    return 1;
  }
  printf("[OK] test_biz_task all passed (leaked_bytes=0)\n");
  return 0;
}
