/**
 ******************************************************************************
 * @file    test_svc_sched.c
 * @brief   M5 定时与后台调度服务全量边界单元测试（TC-SVC-019 ~ TC-SVC-020 + 0 泄漏）。
 ******************************************************************************
 */

#include <dm.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/mem.h>

#include "api/local_rpc/bf_rpc_gen.h"
#include "svc/sched/bf_svc_sched.h"

extern uint32 sched_active_count(dm_in bf_sched_scope_et eScope);

#include <stdio.h>
#include <string.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);          \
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

static void on_stop_timer(dm_in dm_timer_st *pstTimer)
{
  (void)pstTimer;
  dm_stop(dm_default_loop());
  return;
}

static void run_loop_ms(dm_in uint32 u32Ms)
{
  dm_timer_st stT;
  memset(&stT, 0, sizeof(stT));
  (void)dm_timer_init(dm_default_loop(), &stT);
  (void)dm_timer_start(&stT, on_stop_timer, u32Ms, 0u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_timer_stop(&stT);
  dm_close((dm_handle_st *)&stT, NULL);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  return;
}

static void drain_loop(void)
{
  int i = 0;
  for (i = 0; i < 8; i++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
  return;
}

typedef struct fire_counter
{
  uint32 u32PrimaryFires;
  uint32 u32LocalFires;
  uint64 u64LastEpoch;
  bool_t bLastPrimary;
} fire_counter_st;

static void on_primary_job(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  fire_counter_st *pstC = (fire_counter_st *)pvUser;
  pstC->u32PrimaryFires++;
  pstC->u64LastEpoch = pstCtx->u64ClusterEpoch;
  pstC->bLastPrimary = pstCtx->bIsPrimary;
  return;
}

static void on_local_job(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  fire_counter_st *pstC = (fire_counter_st *)pvUser;
  pstC->u32LocalFires++;
  pstC->u64LastEpoch = pstCtx->u64ClusterEpoch;
  pstC->bLastPrimary = pstCtx->bIsPrimary;
  return;
}

/* ============================ TC-SVC-019 ============================ */

static int test_tc_svc_019_primary_only_clear_on_demote(void)
{
  fire_counter_st stCnt;
  bf_sched_job_req_st stReq;
  uint32 u32JobId = 0u;
  uint32 u32Cleared = 0u;

  memset(&stCnt, 0, sizeof(stCnt));

  /* 1. 从机态注册 PRIMARY_ONLY -> BF_SCHED_E_NOT_PRIMARY(-214002) */
  ASSERT_EQ(bf_svc_sched_init(DM_FALSE, 1u), DM_OK);
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = "primary.job.1";
  stReq.eScope = BF_SCHED_SCOPE_PRIMARY_ONLY;
  stReq.u32DelayMs = 40u;
  stReq.u32RepeatMs = 40u;
  stReq.pfCb = on_primary_job;
  stReq.pvUser = &stCnt;
  ASSERT_EQ(sched_schedule(&stReq, &u32JobId), BF_SCHED_E_NOT_PRIMARY);

  /* 2. 升主后注册 3 个 PRIMARY_ONLY + 2 个 LOCAL_ONLY */
  sched_set_primary(DM_TRUE, 2u);
  stReq.pcKey = "p.1";
  ASSERT_EQ(sched_schedule(&stReq, &u32JobId), DM_OK);
  stReq.pcKey = "p.2";
  ASSERT_EQ(sched_schedule(&stReq, &u32JobId), DM_OK);
  stReq.pcKey = "p.3";
  ASSERT_EQ(sched_schedule(&stReq, &u32JobId), DM_OK);

  stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stReq.pfCb = on_local_job;
  stReq.pcKey = "m2.presence.sweep";
  ASSERT_EQ(sched_schedule(&stReq, &u32JobId), DM_OK);
  stReq.pcKey = "m3.reconnect.backoff";
  ASSERT_EQ(sched_schedule(&stReq, &u32JobId), DM_OK);

  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_PRIMARY_ONLY), 3u);
  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_LOCAL_ONLY), 2u);
  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_ALL), 5u);

  run_loop_ms(160u);
  ASSERT_TRUE(stCnt.u32PrimaryFires >= 3u);
  ASSERT_TRUE(stCnt.u32LocalFires >= 2u);
  ASSERT_EQ(stCnt.u64LastEpoch, 2u);

  /* 3. 主->备瞬间 sched_cancel_primary_all() 返 3，PRIMARY_ONLY 触发归零，LOCAL_ONLY 毫发无损 */
  u32Cleared = sched_cancel_primary_all();
  ASSERT_EQ(u32Cleared, 3u);
  sched_set_primary(DM_FALSE, 3u);
  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_PRIMARY_ONLY), 0u);
  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_LOCAL_ONLY), 2u);

  stCnt.u32PrimaryFires = 0u;
  stCnt.u32LocalFires = 0u;
  run_loop_ms(200u);
  ASSERT_EQ(stCnt.u32PrimaryFires, 0u);
  ASSERT_TRUE(stCnt.u32LocalFires >= 4u);
  ASSERT_EQ(stCnt.u64LastEpoch, 3u);
  ASSERT_EQ(stCnt.bLastPrimary, DM_FALSE);

  /* 再次测试 sched_set_primary(PRIMARY->FOLLOWER) 自动清零 */
  sched_set_primary(DM_TRUE, 4u);
  stReq.eScope = BF_SCHED_SCOPE_PRIMARY_ONLY;
  stReq.pfCb = on_primary_job;
  stReq.pcKey = "p.auto";
  ASSERT_EQ(sched_schedule(&stReq, &u32JobId), DM_OK);
  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_PRIMARY_ONLY), 1u);
  sched_set_primary(DM_FALSE, 5u);
  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_PRIMARY_ONLY), 0u);
  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_LOCAL_ONLY), 2u);

  bf_svc_sched_fini();
  drain_loop();
  printf("[PASS] TC-SVC-019 primary_only_clear_on_demote\n");
  return 0;
}

/* ============================ TC-SVC-020 ============================ */

static void on_dummy_job(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  uint32 *pu32Cnt = (uint32 *)pvUser;
  (void)pstCtx;
  if (NULL != pu32Cnt)
  {
    (*pu32Cnt)++;
  }
  return;
}

static int test_tc_svc_020_slot_256_and_cooldown_persist(void)
{
  char acDir[256];
  char acDbPath[300];
  uint32 au32Ids[BF_SCHED_JOB_MAX];
  bf_sched_job_req_st stReq;
  uint32 u32Idx = 0u;
  uint32 u32ExtraId = 0u;
  uint32 u32CooldownFires = 0u;
  int64 i64BaseMs = 0;

  ASSERT_EQ(bf_test_db_fixture_make_dir("p2a_m5_sched", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/sched.db", acDir);

  /* 1. 连续注册 256 个槽位，第 257 个返 BF_SCHED_E_FULL(-214001)，全部取消后底层单定时器停表 */
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 9u), DM_OK);
  for (u32Idx = 0u; u32Idx < BF_SCHED_JOB_MAX; u32Idx++)
  {
    char acKey[48];
    (void)snprintf(acKey, sizeof(acKey), "slot.%03u", u32Idx);
    memset(&stReq, 0, sizeof(stReq));
    stReq.pcKey = acKey;
    stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
    stReq.u32DelayMs = 60000u;
    stReq.pfCb = on_dummy_job;
    ASSERT_EQ(sched_schedule(&stReq, &au32Ids[u32Idx]), DM_OK);
  }
  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_ALL), BF_SCHED_JOB_MAX);

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = "slot.overflow";
  stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stReq.u32DelayMs = 60000u;
  stReq.pfCb = on_dummy_job;
  ASSERT_EQ(sched_schedule(&stReq, &u32ExtraId), BF_SCHED_E_FULL);

  /* 同 key 覆盖旧槽不报错 */
  stReq.pcKey = "slot.000";
  ASSERT_EQ(sched_schedule(&stReq, &au32Ids[0]), DM_OK);
  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_ALL), BF_SCHED_JOB_MAX);

  /* 取消全部 256 槽：底层共享单定时器自动停表（无 DB async 占用时 DM_RUN_DEFAULT 立刻返回 0） */
  for (u32Idx = 0u; u32Idx < BF_SCHED_JOB_MAX; u32Idx++)
  {
    ASSERT_EQ(sched_cancel(au32Ids[u32Idx]), DM_OK);
  }
  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_ALL), 0u);
  ASSERT_EQ(dm_run(dm_default_loop(), DM_RUN_DEFAULT), 0);
  bf_svc_sched_fini();
  drain_loop();

  /* 2. 打开 DB + init 建表迁移，测试冷却表持久化 */
  ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 10u), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 3. 冷却表持久化：标 60s -> 关闭重启 DB 重载 -> 第 30s 为 TRUE，第 61s 为 FALSE */
  {
    dm_timeval64_st stTv;
    memset(&stTv, 0, sizeof(stTv));
    (void)dm_gettimeofday(&stTv);
    i64BaseMs = (stTv.tv_sec * 1000LL) + (stTv.tv_usec / 1000LL);
  }
  ASSERT_EQ(sched_cooldown_mark("budget.warn.proj1", i64BaseMs, 60000LL), DM_OK);
  ASSERT_EQ(sched_cooldown_active("budget.warn.proj1", i64BaseMs + 30000LL), DM_TRUE);
  ASSERT_EQ(sched_cooldown_active("budget.warn.proj1", i64BaseMs + 61000LL), DM_FALSE);

  bf_svc_sched_fini();
  dm_db_close();
  drain_loop();

  /* 重启 DB + 重载 M5 */
  ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 11u), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ(sched_cooldown_active("budget.warn.proj1", i64BaseMs + 30000LL), DM_TRUE);
  ASSERT_EQ(sched_cooldown_active("budget.warn.proj1", i64BaseMs + 61000LL), DM_FALSE);

  /* 5. 到期任务命中冷却键时自动跳过不触发 */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = "budget.warn.proj1";
  stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stReq.u32DelayMs = 20u;
  stReq.u32CooldownMs = 60000u;
  stReq.pfCb = on_dummy_job;
  stReq.pvUser = &u32CooldownFires;
  ASSERT_EQ(sched_schedule(&stReq, &u32ExtraId), DM_OK);
  run_loop_ms(80u);
  ASSERT_EQ(u32CooldownFires, 0u);

  /* 6. 清除冷却后重启验证已删除 */
  sched_cooldown_clear("budget.warn.proj1");
  ASSERT_EQ(sched_cooldown_active("budget.warn.proj1", i64BaseMs + 1000LL), DM_FALSE);
  bf_svc_sched_fini();
  dm_db_close();
  drain_loop();

  ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 12u), DM_OK);
  dm_set_init_phase(DM_FALSE);
  ASSERT_EQ(sched_cooldown_active("budget.warn.proj1", i64BaseMs + 1000LL), DM_FALSE);

  bf_svc_sched_fini();
  dm_db_close();
  drain_loop();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] TC-SVC-020 slot_256_and_cooldown_persist\n");
  return 0;
}

/* ============================ P1-1 回归：同 tick 回调内取消后续任务防 UAF
 * ============================ */

typedef struct reent_cancel_ctx
{
  uint32 u32Job2Id;
  uint32 *pu32Job2Heap;
  uint32 u32Job1Fires;
  uint32 u32Job2Fires;
  uint32 u32Job3Fires;
  int iCancel2Rc;
  int iCancel3Rc;
} reent_cancel_ctx_st;

static void on_reent_job1(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  reent_cancel_ctx_st *pstC = (reent_cancel_ctx_st *)pvUser;
  (void)pstCtx;
  pstC->u32Job1Fires++;
  /* 取消同 tick 排队的任务 2（一次性）与任务 3（周期性）并立即释放任务 2 堆上下文 */
  pstC->iCancel2Rc = sched_cancel(pstC->u32Job2Id);
  if (NULL != pstC->pu32Job2Heap)
  {
    dm_free_tag(pstC->pu32Job2Heap);
    pstC->pu32Job2Heap = NULL;
  }
  pstC->iCancel3Rc = sched_cancel_key("reent.job3");
  return;
}

static void on_reent_job2_uaf_guard(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  /* 若被误触发将触碰已释放堆内存或递增计数 */
  uint32 *pu32Heap = (uint32 *)pvUser;
  (void)pstCtx;
  if (NULL != pu32Heap)
  {
    (*pu32Heap)++;
  }
  return;
}

static void on_reent_job3(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  reent_cancel_ctx_st *pstC = (reent_cancel_ctx_st *)pvUser;
  (void)pstCtx;
  pstC->u32Job3Fires++;
  return;
}

static void on_reent_fini_job(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  uint32 *pu32Cnt = (uint32 *)pvUser;
  (void)pstCtx;
  (*pu32Cnt)++;
  bf_svc_sched_fini();
  return;
}

static int test_tc_svc_sched_same_tick_cancel_no_uaf(void)
{
  reent_cancel_ctx_st stCtx;
  bf_sched_job_req_st stReq;
  uint32 u32Id1 = 0u;
  uint32 u32Id3 = 0u;
  uint32 u32FiniFires = 0u;
  uint32 u32AfterFiniFires = 0u;

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.pu32Job2Heap = (uint32 *)dm_calloc_tag(1u, sizeof(uint32), DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != stCtx.pu32Job2Heap);

  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 20u), DM_OK);

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = "reent.job1";
  stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stReq.u32DelayMs = 25u;
  stReq.u32RepeatMs = 0u;
  stReq.pfCb = on_reent_job1;
  stReq.pvUser = &stCtx;
  ASSERT_EQ(sched_schedule(&stReq, &u32Id1), DM_OK);

  stReq.pcKey = "reent.job2";
  stReq.pfCb = on_reent_job2_uaf_guard;
  stReq.pvUser = stCtx.pu32Job2Heap;
  ASSERT_EQ(sched_schedule(&stReq, &stCtx.u32Job2Id), DM_OK);

  stReq.pcKey = "reent.job3";
  stReq.u32RepeatMs = 25u;
  stReq.pfCb = on_reent_job3;
  stReq.pvUser = &stCtx;
  ASSERT_EQ(sched_schedule(&stReq, &u32Id3), DM_OK);

  run_loop_ms(100u);
  ASSERT_EQ(stCtx.u32Job1Fires, 1u);
  ASSERT_EQ(stCtx.iCancel2Rc, DM_OK);
  ASSERT_EQ(stCtx.iCancel3Rc, DM_OK);
  ASSERT_TRUE(NULL == stCtx.pu32Job2Heap);
  ASSERT_EQ(stCtx.u32Job3Fires, 0u);
  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_ALL), 0u);

  /* 同 tick 内回调调用 bf_svc_sched_fini() 立即中止后续待触发任务 */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = "reent.fini1";
  stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stReq.u32DelayMs = 20u;
  stReq.pfCb = on_reent_fini_job;
  stReq.pvUser = &u32FiniFires;
  ASSERT_EQ(sched_schedule(&stReq, &u32Id1), DM_OK);

  stReq.pcKey = "reent.fini2";
  stReq.pfCb = on_dummy_job;
  stReq.pvUser = &u32AfterFiniFires;
  ASSERT_EQ(sched_schedule(&stReq, &u32Id3), DM_OK);

  run_loop_ms(80u);
  ASSERT_EQ(u32FiniFires, 1u);
  ASSERT_EQ(u32AfterFiniFires, 0u);

  bf_svc_sched_fini();
  drain_loop();
  printf("[PASS] P1-1 same_tick_cancel_no_uaf\n");
  return 0;
}

/* ============================ BF-909 回归：快速 mark/clear->fini->close->reopen 持久化
 * ============================ */

static int test_bf909_rapid_cooldown_flush_on_fini_close(void)
{
  char acDir[256];
  char acDbPath[300];
  int64 i64BaseMs = 0;
  uint32 u32Iter = 0u;

  ASSERT_EQ(bf_test_db_fixture_make_dir("bf909_sched", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/sched_bf909.db", acDir);

  {
    dm_timeval64_st stTv;
    memset(&stTv, 0, sizeof(stTv));
    (void)dm_gettimeofday(&stTv);
    i64BaseMs = (stTv.tv_sec * 1000LL) + (stTv.tv_usec / 1000LL);
  }

  for (u32Iter = 0u; u32Iter < 5u; u32Iter++)
  {
    char acKeyA[48];
    char acKeyB[48];
    (void)snprintf(acKeyA, sizeof(acKeyA), "bf909.rapid.a.%u", u32Iter);
    (void)snprintf(acKeyB, sizeof(acKeyB), "bf909.rapid.b.%u", u32Iter);

    /* 1. 快速 mark 后 0 等待立即 fini -> dm_db_close，验证排空落盘不因 epoch 递增被跳过 */
    ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 40u + (uint64)u32Iter), DM_OK);
    dm_set_init_phase(DM_FALSE);

    ASSERT_EQ(sched_cooldown_mark(acKeyA, i64BaseMs, 60000LL), DM_OK);
    ASSERT_EQ(sched_cooldown_mark(acKeyB, i64BaseMs, 60000LL), DM_OK);
    bf_svc_sched_fini();
    dm_db_close();
    drain_loop();

    /* 2. 重开验证双键均持久化，随即快速 clear keyA 后 0 等待 fini -> dm_db_close */
    ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 50u + (uint64)u32Iter), DM_OK);
    dm_set_init_phase(DM_FALSE);

    ASSERT_EQ(sched_cooldown_active(acKeyA, i64BaseMs + 30000LL), DM_TRUE);
    ASSERT_EQ(sched_cooldown_active(acKeyA, i64BaseMs + 61000LL), DM_FALSE);
    ASSERT_EQ(sched_cooldown_active(acKeyB, i64BaseMs + 30000LL), DM_TRUE);

    sched_cooldown_clear(acKeyA);
    bf_svc_sched_fini();
    dm_db_close();
    drain_loop();

    /* 3. 再次重开验证 keyA 删除落盘且 keyB 保留 */
    ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 60u + (uint64)u32Iter), DM_OK);
    dm_set_init_phase(DM_FALSE);

    ASSERT_EQ(sched_cooldown_active(acKeyA, i64BaseMs + 1000LL), DM_FALSE);
    ASSERT_EQ(sched_cooldown_active(acKeyB, i64BaseMs + 30000LL), DM_TRUE);

    bf_svc_sched_fini();
    dm_db_close();
    drain_loop();
  }

  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] BF-909 rapid_cooldown_flush_on_fini_close\n");
  return 0;
}

/* ============================ BF-906 回归：sched_is_primary 与 PRIMARY_ONLY 拒绝/降从 0 触发
 * ============================ */

static int test_bf906_sched_is_primary_and_demote_zero_fire(void)
{
  fire_counter_st stCnt;
  bf_sched_job_req_st stReq;
  uint32 u32JobId = 0u;

  memset(&stCnt, 0, sizeof(stCnt));

  /* 1. 未初始化时 sched_is_primary() 必为 DM_FALSE */
  ASSERT_EQ(sched_is_primary(), DM_FALSE);

  /* 2. 非主初始化：sched_is_primary() == DM_FALSE 且 PRIMARY_ONLY 注册被拒 */
  ASSERT_EQ(bf_svc_sched_init(DM_FALSE, 70u), DM_OK);
  ASSERT_EQ(sched_is_primary(), DM_FALSE);

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = "bf906.reject.follower";
  stReq.eScope = BF_SCHED_SCOPE_PRIMARY_ONLY;
  stReq.u32DelayMs = 20u;
  stReq.u32RepeatMs = 20u;
  stReq.pfCb = on_primary_job;
  stReq.pvUser = &stCnt;
  ASSERT_EQ(sched_schedule(&stReq, &u32JobId), BF_SCHED_E_NOT_PRIMARY);
  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_PRIMARY_ONLY), 0u);

  /* 3. 升主后 sched_is_primary() == DM_TRUE，挂起一次性与周期性 PRIMARY_ONLY + 1 个 LOCAL_ONLY */
  sched_set_primary(DM_TRUE, 71u);
  ASSERT_EQ(sched_is_primary(), DM_TRUE);

  stReq.pcKey = "bf906.primary.oneshot";
  stReq.u32DelayMs = 30u;
  stReq.u32RepeatMs = 0u;
  ASSERT_EQ(sched_schedule(&stReq, &u32JobId), DM_OK);

  stReq.pcKey = "bf906.primary.repeat";
  stReq.u32DelayMs = 25u;
  stReq.u32RepeatMs = 25u;
  ASSERT_EQ(sched_schedule(&stReq, &u32JobId), DM_OK);

  stReq.pcKey = "bf906.local.keep";
  stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stReq.u32DelayMs = 25u;
  stReq.u32RepeatMs = 25u;
  stReq.pfCb = on_local_job;
  ASSERT_EQ(sched_schedule(&stReq, &u32JobId), DM_OK);

  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_PRIMARY_ONLY), 2u);
  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_LOCAL_ONLY), 1u);

  /* 4. 触发前降从：sched_is_primary() 立即转 DM_FALSE，PRIMARY_ONLY 清零且 0 触发 */
  sched_set_primary(DM_FALSE, 72u);
  ASSERT_EQ(sched_is_primary(), DM_FALSE);
  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_PRIMARY_ONLY), 0u);
  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_LOCAL_ONLY), 1u);

  run_loop_ms(120u);
  ASSERT_EQ(stCnt.u32PrimaryFires, 0u);
  ASSERT_TRUE(stCnt.u32LocalFires >= 2u);

  /* 5. 降从后再注册 PRIMARY_ONLY 仍返回 BF_SCHED_E_NOT_PRIMARY */
  stReq.pcKey = "bf906.reject.after.demote";
  stReq.eScope = BF_SCHED_SCOPE_PRIMARY_ONLY;
  stReq.pfCb = on_primary_job;
  ASSERT_EQ(sched_schedule(&stReq, &u32JobId), BF_SCHED_E_NOT_PRIMARY);

  /* 6. 主态直接 fini 后 sched_is_primary() 必回落 DM_FALSE */
  sched_set_primary(DM_TRUE, 73u);
  ASSERT_EQ(sched_is_primary(), DM_TRUE);
  bf_svc_sched_fini();
  ASSERT_EQ(sched_is_primary(), DM_FALSE);
  drain_loop();

  printf("[PASS] BF-906 sched_is_primary_and_demote_zero_fire\n");
  return 0;
}

int main(void)
{
  size_t uLeaked = 0u;

  dm_set_loop_thread();
  dm_mem_tag_init();

  if (0 != test_tc_svc_019_primary_only_clear_on_demote())
  {
    return 1;
  }
  if (0 != test_tc_svc_020_slot_256_and_cooldown_persist())
  {
    return 1;
  }
  if (0 != test_tc_svc_sched_same_tick_cancel_no_uaf())
  {
    return 1;
  }
  if (0 != test_bf909_rapid_cooldown_flush_on_fini_close())
  {
    return 1;
  }
  if (0 != test_bf906_sched_is_primary_and_demote_zero_fire())
  {
    return 1;
  }

  drain_loop();
  (void)dm_loop_close(dm_default_loop());
  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] test_svc_sched leaked %zu bytes\n", uLeaked);
    return 1;
  }
  printf("[PASS] test_svc_sched ALL OK (leaked=0 bytes)\n");
  return 0;
}
