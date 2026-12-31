/**
 ******************************************************************************
 * @file    bf_svc_sched.c
 * @brief   M5 定时与后台调度服务实现（共享单定时器、256 槽位、PRIMARY_ONLY/LOCAL_ONLY
 *          切主清零隔离，以及独占 sched_cooldown SQLite 持久化冷却表）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.sched"

#include "bf_svc_sched.h"
#include "common/bf_common_util.h"

#include <dm.h>
#include <dm/db.h>
#include "common/bf_dfx_log.h"
#include <dm/mem.h>

#include <stdatomic.h>
#include <string.h>

/* ============================ 模块错误码与常量 ============================ */

#define BF_SCHED_E_FULL (-214001)
#define BF_SCHED_E_NOT_PRIMARY (-214002)
#define BF_SCHED_E_COOLDOWN (-214003)

#define BF__SCHED_NS_PER_MS 1000000ull

#define BF__TIMER_ST_CLOSED 0u
#define BF__TIMER_ST_OPEN 1u
#define BF__TIMER_ST_CLOSING 2u

static const char *const s_apcSchedMigrations[] = {
    "CREATE TABLE IF NOT EXISTS sched_cooldown ("
    "  key        TEXT    PRIMARY KEY,"
    "  expire_ms  INTEGER NOT NULL,"
    "  updated_ms INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_sched_cooldown_expire"
    "  ON sched_cooldown (expire_ms ASC);"};

/* ============================ 内部数据结构 ============================ */

typedef struct bf__sched_slot
{
  bool_t bUsed;
  bool_t bPendingFire;
  uint32 u32JobID;
  char acKey[BF_SCHED_KEY_CAP];
  bf_sched_scope_et eScope;
  uint32 u32RepeatMs;
  uint32 u32CooldownMs;
  uint64 u64Tag;
  bool_t bUnrefAllowed;
  uint64 u64NextFireMonoMs;
  bf_sched_cb_fn pfCb;
  void *pvUser;
} bf__sched_slot_st;

typedef struct bf__sched_due
{
  uint32 u32SlotIdx;
  bool_t bOneShot;
  bf_sched_fire_ctx_st stCtx;
  bf_sched_scope_et eScope;
  uint32 u32CooldownMs;
  bf_sched_cb_fn pfCb;
  void *pvUser;
} bf__sched_due_st;

typedef struct bf__sched_cd_ent
{
  bool_t bUsed;
  char acKey[BF_SCHED_KEY_CAP];
  int64 i64ExpireMs;
  int64 i64UpdatedMs;
} bf__sched_cd_ent_st;

typedef struct bf__sched_cd_job
{
  uint32 u32Epoch;
  char acKey[BF_SCHED_KEY_CAP];
  int64 i64ExpireMs;
  int64 i64UpdatedMs;
} bf__sched_cd_job_st;

typedef struct bf__sched_mgr
{
  bool_t bInited;
  bool_t bAutoBootstrap;
  uint32 u32LocalUsers;
  bool_t bIsPrimary;
  uint64 u64ClusterEpoch;
  uint32 u32NextJobID;
  dm_timer_st stTimer;
  uint8 u8TimerState;
  bf__sched_slot_st astJobs[BF_SCHED_JOB_MAX];
  bf__sched_cd_ent_st astCooldowns[BF_SCHED_COOLDOWN_MAX];
} bf__sched_mgr_st;

static bf__sched_mgr_st g_stSched;
static _Atomic uint32 g_u32SchedEpoch = 1u;

/* ============================ 时间与共享单定时器 ============================ */

static void bf__sched_on_timer(dm_in dm_timer_st *pstTimer);
static void bf__sched_timer_rearm(void);

static void bf__sched_on_timer_close(dm_in dm_handle_st *pstHandle)
{
  (void)pstHandle;
  g_stSched.u8TimerState = BF__TIMER_ST_CLOSED;
  if (DM_TRUE == g_stSched.bInited)
  {
    bf__sched_timer_rearm();
  }
  return;
}

static void bf__sched_timer_rearm(void)
{
  bool_t bHasActive = DM_FALSE;
  bool_t bAnyRefJob = DM_FALSE;
  uint64 u64MinNext = 0u;
  uint32 u32Idx = 0u;

  if (DM_TRUE == g_stSched.bInited)
  {
    for (u32Idx = 0u; u32Idx < BF_SCHED_JOB_MAX; u32Idx++)
    {
      const bf__sched_slot_st *pstS = &g_stSched.astJobs[u32Idx];
      if ((DM_FALSE == pstS->bUsed) || (DM_TRUE == pstS->bPendingFire))
      {
        continue;
      }
      if (DM_FALSE == pstS->bUnrefAllowed)
      {
        bAnyRefJob = DM_TRUE;
      }
      if ((DM_FALSE == bHasActive) || ((int64)(pstS->u64NextFireMonoMs - u64MinNext) < 0))
      {
        u64MinNext = pstS->u64NextFireMonoMs;
        bHasActive = DM_TRUE;
      }
    }
  }

  if (DM_FALSE == bHasActive)
  {
    if (BF__TIMER_ST_OPEN == g_stSched.u8TimerState)
    {
      (void)dm_timer_stop(&g_stSched.stTimer);
    }
    return;
  }

  if (BF__TIMER_ST_CLOSED == g_stSched.u8TimerState)
  {
    if (DM_SUCCESS != dm_timer_init(dm_default_loop(), &g_stSched.stTimer))
    {
      BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "SCHED_TIMER_INIT_FAIL"}), NULL);
      return;
    }
    g_stSched.u8TimerState = BF__TIMER_ST_OPEN;
  }

  if (BF__TIMER_ST_OPEN == g_stSched.u8TimerState)
  {
    uint64 u64Now = (uint64)bf_now_mono_ms();
    uint64 u64Delay = 1ull;
    if (DM_TRUE == bAnyRefJob)
    {
      dm_ref((dm_handle_st *)&g_stSched.stTimer);
    }
    else
    {
      dm_unref((dm_handle_st *)&g_stSched.stTimer);
    }
    if ((int64)(u64MinNext - u64Now) > 0)
    {
      u64Delay = u64MinNext - u64Now;
    }
    (void)dm_timer_start(&g_stSched.stTimer, bf__sched_on_timer, u64Delay, 0u);
  }
  return;
}

static void bf__sched_on_timer(dm_in dm_timer_st *pstTimer)
{
  bf__sched_due_st astDue[BF_SCHED_JOB_MAX];
  uint32 u32DueCount = 0u;
  uint64 u64NowMono = (uint64)bf_now_mono_ms();
  int64 i64NowUtc = bf_now_utc_ms();
  uint32 u32Idx = 0u;

  (void)pstTimer;

  if (DM_FALSE == g_stSched.bInited)
  {
    return;
  }

  for (u32Idx = 0u; u32Idx < BF_SCHED_JOB_MAX; u32Idx++)
  {
    bf__sched_slot_st *pstS = &g_stSched.astJobs[u32Idx];
    bf__sched_due_st *pstD = NULL;

    if ((DM_FALSE == pstS->bUsed) || (DM_TRUE == pstS->bPendingFire))
    {
      continue;
    }
    if ((int64)(u64NowMono - pstS->u64NextFireMonoMs) < 0)
    {
      continue;
    }
    if ((BF_SCHED_SCOPE_PRIMARY_ONLY == pstS->eScope) && (DM_FALSE == g_stSched.bIsPrimary))
    {
      memset(pstS, 0, sizeof(*pstS));
      continue;
    }

    pstD = &astDue[u32DueCount++];
    memset(pstD, 0, sizeof(*pstD));
    pstD->u32SlotIdx = u32Idx;
    pstD->bOneShot = (0u == pstS->u32RepeatMs) ? DM_TRUE : DM_FALSE;
    pstD->stCtx.u32JobID = pstS->u32JobID;
    pstD->stCtx.u64ClusterEpoch = g_stSched.u64ClusterEpoch;
    pstD->stCtx.u64Tag = pstS->u64Tag;
    pstD->stCtx.bIsPrimary = g_stSched.bIsPrimary;
    memcpy(pstD->stCtx.acKey, pstS->acKey, sizeof(pstD->stCtx.acKey));
    pstD->eScope = pstS->eScope;
    pstD->u32CooldownMs = pstS->u32CooldownMs;
    pstD->pfCb = pstS->pfCb;
    pstD->pvUser = pstS->pvUser;

    if (pstS->u32RepeatMs > 0u)
    {
      pstS->u64NextFireMonoMs = u64NowMono + (uint64)pstS->u32RepeatMs;
    }
    else
    {
      /* 保留槽位直至即将回调前再清零，确保同批前置回调中可取消后续待触发一次性任务 */
      pstS->bPendingFire = DM_TRUE;
    }
  }

  for (u32Idx = 0u; u32Idx < u32DueCount; u32Idx++)
  {
    bf__sched_due_st *pstD = &astDue[u32Idx];
    bf__sched_slot_st *pstS = &g_stSched.astJobs[pstD->u32SlotIdx];

    if (DM_FALSE == g_stSched.bInited)
    {
      break;
    }
    /* 复核槽位未被前置回调取消或同 key 覆盖 */
    if ((DM_FALSE == pstS->bUsed) || (pstS->u32JobID != pstD->stCtx.u32JobID))
    {
      continue;
    }
    if ((BF_SCHED_SCOPE_PRIMARY_ONLY == pstD->eScope) && (DM_FALSE == g_stSched.bIsPrimary))
    {
      if (DM_TRUE == pstD->bOneShot)
      {
        memset(pstS, 0, sizeof(*pstS));
      }
      continue;
    }
    if (DM_TRUE == pstD->bOneShot)
    {
      memset(pstS, 0, sizeof(*pstS));
    }
    if ((pstD->u32CooldownMs > 0u) && ('\0' != pstD->stCtx.acKey[0]) &&
        (DM_TRUE == sched_cooldown_active(pstD->stCtx.acKey, i64NowUtc)))
    {
      continue;
    }
    pstD->stCtx.u64ClusterEpoch = g_stSched.u64ClusterEpoch;
    pstD->stCtx.bIsPrimary = g_stSched.bIsPrimary;
    pstD->pfCb(&pstD->stCtx, pstD->pvUser);
  }

  if (DM_TRUE == g_stSched.bInited)
  {
    bf__sched_timer_rearm();
  }
  return;
}

/* ============================ 冷却表内存快表 + DB 持久化 ============================ */

static int bf__sched_cd_mem_upsert(dm_in const char *pcKey, dm_in int64 i64ExpireMs,
                                   dm_in int64 i64UpdatedMs, dm_in int64 i64NowMs)
{
  uint32 u32Idx = 0u;
  uint32 u32Free = BF_SCHED_COOLDOWN_MAX;
  uint32 u32Expired = BF_SCHED_COOLDOWN_MAX;
  size_t uKeyLen = strlen(pcKey);

  if ((0u == uKeyLen) || (uKeyLen >= BF_SCHED_KEY_CAP))
  {
    return DM_INVALID;
  }

  for (u32Idx = 0u; u32Idx < BF_SCHED_COOLDOWN_MAX; u32Idx++)
  {
    bf__sched_cd_ent_st *pstE = &g_stSched.astCooldowns[u32Idx];
    if (DM_FALSE == pstE->bUsed)
    {
      if (BF_SCHED_COOLDOWN_MAX == u32Free)
      {
        u32Free = u32Idx;
      }
      continue;
    }
    if (0 == strcmp(pstE->acKey, pcKey))
    {
      pstE->i64ExpireMs = i64ExpireMs;
      pstE->i64UpdatedMs = i64UpdatedMs;
      return DM_OK;
    }
    if ((BF_SCHED_COOLDOWN_MAX == u32Expired) && (i64NowMs >= pstE->i64ExpireMs))
    {
      u32Expired = u32Idx;
    }
  }

  if (BF_SCHED_COOLDOWN_MAX == u32Free)
  {
    u32Free = u32Expired;
  }
  if (BF_SCHED_COOLDOWN_MAX == u32Free)
  {
    return BF_SCHED_E_FULL;
  }

  {
    bf__sched_cd_ent_st *pstSlot = &g_stSched.astCooldowns[u32Free];
    memset(pstSlot, 0, sizeof(*pstSlot));
    pstSlot->bUsed = DM_TRUE;
    memcpy(pstSlot->acKey, pcKey, uKeyLen + 1u);
    pstSlot->i64ExpireMs = i64ExpireMs;
    pstSlot->i64UpdatedMs = i64UpdatedMs;
  }
  return DM_OK;
}

static int bf__sched_cd_load_db(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;
  int64 i64Now = bf_now_utc_ms();

  iRc = dm_db_prep(pstDb, "SELECT key, expire_ms, updated_ms FROM sched_cooldown;", &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstStmt)))
  {
    const char *pcKey = dm_db_col_text(pstStmt, 0);
    int64 i64Exp = dm_db_col_int64(pstStmt, 1);
    int64 i64Upd = dm_db_col_int64(pstStmt, 2);
    if ((NULL != pcKey) && ('\0' != pcKey[0]))
    {
      (void)bf__sched_cd_mem_upsert(pcKey, i64Exp, i64Upd, i64Now);
    }
  }
  dm_db_finalize(pstStmt);
  return (DM_DB_DONE == iRc) ? DM_OK : iRc;
}

static int bf__sched_cd_upsert_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  const bf__sched_cd_job_st *pstJob = (const bf__sched_cd_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstJob))
  {
    return DM_INVALID;
  }
  if (pstJob->u32Epoch != atomic_load_explicit(&g_u32SchedEpoch, memory_order_acquire))
  {
    return DM_OK;
  }
  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO sched_cooldown (key, expire_ms, updated_ms) "
                   "VALUES (?1, ?2, ?3) "
                   "ON CONFLICT(key) DO UPDATE SET "
                   "  expire_ms = excluded.expire_ms, "
                   "  updated_ms = excluded.updated_ms;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  iRc = dm_db_bind_text(pstStmt, 1, pstJob->acKey, -1);
  if (DM_OK == iRc)
  {
    iRc = dm_db_bind_int64(pstStmt, 2, pstJob->i64ExpireMs);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_bind_int64(pstStmt, 3, pstJob->i64UpdatedMs);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_step(pstStmt);
  }
  dm_db_finalize(pstStmt);
  if ((DM_OK == iRc) || (DM_DB_DONE == iRc))
  {
    return dm_db_commit(pstDb);
  }
  dm_db_rollback(pstDb);
  return iRc;
}

static int bf__sched_cd_delete_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  const bf__sched_cd_job_st *pstJob = (const bf__sched_cd_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstJob))
  {
    return DM_INVALID;
  }
  if (pstJob->u32Epoch != atomic_load_explicit(&g_u32SchedEpoch, memory_order_acquire))
  {
    return DM_OK;
  }
  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb, "DELETE FROM sched_cooldown WHERE key = ?1;", &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  iRc = dm_db_bind_text(pstStmt, 1, pstJob->acKey, -1);
  if (DM_OK == iRc)
  {
    iRc = dm_db_step(pstStmt);
  }
  dm_db_finalize(pstStmt);
  if ((DM_OK == iRc) || (DM_DB_DONE == iRc))
  {
    return dm_db_commit(pstDb);
  }
  dm_db_rollback(pstDb);
  return iRc;
}

static void bf__sched_cd_done(dm_in int iRc, dm_io void *pvUser)
{
  const bf__sched_cd_job_st *pstJob = (const bf__sched_cd_job_st *)pvUser;
  uint32 u32Cur = atomic_load_explicit(&g_u32SchedEpoch, memory_order_acquire);

  if ((DM_OK != iRc) && (NULL != pstJob) && (pstJob->u32Epoch == u32Cur))
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "SCHED_COOLDOWN_PERSIST_FAIL", .i32Rc = iRc}), NULL);
  }
  if (NULL != pvUser)
  {
    dm_free_tag(pvUser);
  }
  return;
}

/* ============================ 公开 API 实现 ============================ */

int bf_svc_sched_init(dm_in bool_t bIsPrimary, dm_in uint64 u64ClusterEpoch)
{
  dm_db_st *pstInitDb = NULL;
  bool_t bUpgrade = DM_FALSE;
  int iRc = DM_OK;

  if (DM_TRUE == g_stSched.bInited)
  {
    if (DM_TRUE == g_stSched.bAutoBootstrap)
    {
      bUpgrade = DM_TRUE;
    }
    else
    {
      bf_svc_sched_fini();
    }
  }

  if (DM_FALSE == bUpgrade)
  {
    (void)atomic_fetch_add_explicit(&g_u32SchedEpoch, 1u, memory_order_acq_rel);
    memset(g_stSched.astJobs, 0, sizeof(g_stSched.astJobs));
    g_stSched.u32NextJobID = 0u;
  }
  memset(g_stSched.astCooldowns, 0, sizeof(g_stSched.astCooldowns));
  g_stSched.bIsPrimary = bIsPrimary;
  g_stSched.u64ClusterEpoch = u64ClusterEpoch;
  g_stSched.bAutoBootstrap = DM_FALSE;
  g_stSched.u32LocalUsers = 0u;
  g_stSched.bInited = DM_TRUE;

  pstInitDb = dm_db_init_handle();
  if (NULL != pstInitDb)
  {
    iRc = dm_db_migrate(pstInitDb, "svc_sched", s_apcSchedMigrations,
                        (uint32)ARRAY_SIZE(s_apcSchedMigrations));
    if (DM_OK != iRc)
    {
      bf_svc_sched_fini();
      return iRc;
    }
    iRc = bf__sched_cd_load_db(pstInitDb);
    if (DM_OK != iRc)
    {
      bf_svc_sched_fini();
      return iRc;
    }
  }

  if (DM_TRUE == bUpgrade)
  {
    bf__sched_timer_rearm();
  }
  return DM_OK;
}

void bf_svc_sched_fini(void)
{
  uint32 u32Idx = 0u;

  if (DM_FALSE == g_stSched.bInited)
  {
    return;
  }
  /*
   * BF-909: 不在 fini 中提前递增 g_u32SchedEpoch，确保关机前已入队的
   * sched_cooldown 写入/删除在随后的 dm_db_close() 排空期间正常落盘；
   * 新一轮生命周期隔离由 bf_svc_sched_init() 递增 epoch 保障。
   */
  g_stSched.bInited = DM_FALSE;
  g_stSched.bAutoBootstrap = DM_FALSE;
  g_stSched.u32LocalUsers = 0u;
  memset(g_stSched.astJobs, 0, sizeof(g_stSched.astJobs));
  memset(g_stSched.astCooldowns, 0, sizeof(g_stSched.astCooldowns));

  if (BF__TIMER_ST_OPEN == g_stSched.u8TimerState)
  {
    (void)dm_timer_stop(&g_stSched.stTimer);
    if (0 == dm_is_closing((const dm_handle_st *)&g_stSched.stTimer))
    {
      g_stSched.u8TimerState = BF__TIMER_ST_CLOSING;
      dm_close((dm_handle_st *)&g_stSched.stTimer, bf__sched_on_timer_close);
    }
  }
  for (u32Idx = 0u; (u32Idx < 16u) && (BF__TIMER_ST_CLOSING == g_stSched.u8TimerState); u32Idx++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
  return;
}

int bf_svc_sched_ensure_local(void)
{
  if (DM_TRUE == g_stSched.bInited)
  {
    if (DM_TRUE == g_stSched.bAutoBootstrap)
    {
      g_stSched.u32LocalUsers++;
    }
    return DM_OK;
  }
  memset(g_stSched.astJobs, 0, sizeof(g_stSched.astJobs));
  memset(g_stSched.astCooldowns, 0, sizeof(g_stSched.astCooldowns));
  g_stSched.bIsPrimary = DM_FALSE;
  g_stSched.u64ClusterEpoch = 0u;
  g_stSched.u32NextJobID = 0u;
  g_stSched.bAutoBootstrap = DM_TRUE;
  g_stSched.u32LocalUsers = 1u;
  g_stSched.bInited = DM_TRUE;
  return DM_OK;
}

void bf_svc_sched_release_local(void)
{
  if ((DM_FALSE == g_stSched.bInited) || (DM_FALSE == g_stSched.bAutoBootstrap))
  {
    return;
  }
  if (g_stSched.u32LocalUsers > 0u)
  {
    g_stSched.u32LocalUsers--;
  }
  if (0u == g_stSched.u32LocalUsers)
  {
    bf_svc_sched_fini();
  }
}

void sched_set_primary(dm_in bool_t bIsPrimary, dm_in uint64 u64ClusterEpoch)
{
  bool_t bWasPrimary = g_stSched.bIsPrimary;

  g_stSched.bIsPrimary = bIsPrimary;
  g_stSched.u64ClusterEpoch = u64ClusterEpoch;
  if ((DM_TRUE == bWasPrimary) && (DM_FALSE == bIsPrimary))
  {
    (void)sched_cancel_primary_all();
  }
  return;
}

bool_t sched_is_primary(void)
{
  return ((DM_TRUE == g_stSched.bInited) && (DM_TRUE == g_stSched.bIsPrimary)) ? DM_TRUE : DM_FALSE;
}

uint32 sched_active_count(dm_in bf_sched_scope_et eScope)
{
  uint32 u32Idx = 0u;
  uint32 u32Count = 0u;

  for (u32Idx = 0u; u32Idx < BF_SCHED_JOB_MAX; u32Idx++)
  {
    const bf__sched_slot_st *pstS = &g_stSched.astJobs[u32Idx];
    if (DM_FALSE == pstS->bUsed)
    {
      continue;
    }
    if ((BF_SCHED_SCOPE_ALL == eScope) || (pstS->eScope == eScope))
    {
      u32Count++;
    }
  }
  return u32Count;
}

int sched_schedule(dm_in const bf_sched_job_req_st *pstReq, dm_out uint32 *pu32JobID)
{
  uint32 u32Idx = 0u;
  uint32 u32Slot = BF_SCHED_JOB_MAX;
  size_t uKeyLen = 0u;
  uint32 u32Id = 0u;
  bf__sched_slot_st *pstS = NULL;

  if ((NULL == pstReq) || (NULL == pstReq->pfCb))
  {
    return DM_INVALID;
  }
  if ((BF_SCHED_SCOPE_PRIMARY_ONLY != pstReq->eScope) &&
      (BF_SCHED_SCOPE_LOCAL_ONLY != pstReq->eScope))
  {
    return DM_INVALID;
  }
  if (NULL != pstReq->pcKey)
  {
    uKeyLen = strlen(pstReq->pcKey);
    if (uKeyLen >= BF_SCHED_KEY_CAP)
    {
      return DM_OVERFLOW;
    }
  }
  if ((BF_SCHED_SCOPE_PRIMARY_ONLY == pstReq->eScope) && (DM_FALSE == g_stSched.bIsPrimary))
  {
    return BF_SCHED_E_NOT_PRIMARY;
  }

  if (DM_FALSE == g_stSched.bInited)
  {
    static bf_dfx_rl_bucket_st s_stSchedUninitRl;
    bf_dfx_ctx_st stDfx = {.pcOp = "SCHED_NOT_INITED", .i32Rc = DM_INVALID};
    BF_DFX_WARN_RL(&s_stSchedUninitRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx, "key=%s",
                   (NULL != pstReq->pcKey) ? pstReq->pcKey : "-");
    return DM_INVALID;
  }

  if (uKeyLen > 0u)
  {
    for (u32Idx = 0u; u32Idx < BF_SCHED_JOB_MAX; u32Idx++)
    {
      if ((DM_TRUE == g_stSched.astJobs[u32Idx].bUsed) &&
          (0 == strcmp(g_stSched.astJobs[u32Idx].acKey, pstReq->pcKey)))
      {
        u32Slot = u32Idx;
        break;
      }
    }
  }
  if (BF_SCHED_JOB_MAX == u32Slot)
  {
    for (u32Idx = 0u; u32Idx < BF_SCHED_JOB_MAX; u32Idx++)
    {
      if (DM_FALSE == g_stSched.astJobs[u32Idx].bUsed)
      {
        u32Slot = u32Idx;
        break;
      }
    }
  }
  if (BF_SCHED_JOB_MAX == u32Slot)
  {
    return BF_SCHED_E_FULL;
  }

  u32Id = ++g_stSched.u32NextJobID;
  if (0u == u32Id)
  {
    u32Id = ++g_stSched.u32NextJobID;
  }

  pstS = &g_stSched.astJobs[u32Slot];
  memset(pstS, 0, sizeof(*pstS));
  pstS->bUsed = DM_TRUE;
  pstS->u32JobID = u32Id;
  if (uKeyLen > 0u)
  {
    memcpy(pstS->acKey, pstReq->pcKey, uKeyLen + 1u);
  }
  pstS->eScope = pstReq->eScope;
  pstS->u32RepeatMs = pstReq->u32RepeatMs;
  pstS->u32CooldownMs = pstReq->u32CooldownMs;
  pstS->u64Tag = pstReq->u64Tag;
  pstS->bUnrefAllowed = pstReq->bUnrefAllowed;
  pstS->u64NextFireMonoMs = (uint64)bf_now_mono_ms() + (uint64)pstReq->u32DelayMs;
  pstS->pfCb = pstReq->pfCb;
  pstS->pvUser = pstReq->pvUser;

  if (NULL != pu32JobID)
  {
    *pu32JobID = u32Id;
  }
  bf__sched_timer_rearm();
  return DM_OK;
}

int sched_cancel(dm_in uint32 u32JobID)
{
  uint32 u32Idx = 0u;

  if (0u == u32JobID)
  {
    return DM_INVALID;
  }
  for (u32Idx = 0u; u32Idx < BF_SCHED_JOB_MAX; u32Idx++)
  {
    if ((DM_TRUE == g_stSched.astJobs[u32Idx].bUsed) &&
        (g_stSched.astJobs[u32Idx].u32JobID == u32JobID))
    {
      memset(&g_stSched.astJobs[u32Idx], 0, sizeof(g_stSched.astJobs[u32Idx]));
      bf__sched_timer_rearm();
      return DM_OK;
    }
  }
  return DM_NOT_FOUND;
}

int sched_cancel_key(dm_in const char *pcKey)
{
  uint32 u32Idx = 0u;

  if ((NULL == pcKey) || ('\0' == pcKey[0]))
  {
    return DM_INVALID;
  }
  for (u32Idx = 0u; u32Idx < BF_SCHED_JOB_MAX; u32Idx++)
  {
    if ((DM_TRUE == g_stSched.astJobs[u32Idx].bUsed) &&
        (0 == strcmp(g_stSched.astJobs[u32Idx].acKey, pcKey)))
    {
      memset(&g_stSched.astJobs[u32Idx], 0, sizeof(g_stSched.astJobs[u32Idx]));
      bf__sched_timer_rearm();
      return DM_OK;
    }
  }
  return DM_NOT_FOUND;
}

uint32 sched_cancel_primary_all(void)
{
  uint32 u32Idx = 0u;
  uint32 u32Removed = 0u;

  for (u32Idx = 0u; u32Idx < BF_SCHED_JOB_MAX; u32Idx++)
  {
    if ((DM_TRUE == g_stSched.astJobs[u32Idx].bUsed) &&
        (BF_SCHED_SCOPE_PRIMARY_ONLY == g_stSched.astJobs[u32Idx].eScope))
    {
      memset(&g_stSched.astJobs[u32Idx], 0, sizeof(g_stSched.astJobs[u32Idx]));
      u32Removed++;
    }
  }
  if (u32Removed > 0u)
  {
    bf__sched_timer_rearm();
  }
  return u32Removed;
}

bool_t sched_cooldown_active(dm_in const char *pcKey, dm_in int64 i64NowMs)
{
  uint32 u32Idx = 0u;

  if ((NULL == pcKey) || ('\0' == pcKey[0]))
  {
    return DM_FALSE;
  }
  for (u32Idx = 0u; u32Idx < BF_SCHED_COOLDOWN_MAX; u32Idx++)
  {
    const bf__sched_cd_ent_st *pstE = &g_stSched.astCooldowns[u32Idx];
    if ((DM_TRUE == pstE->bUsed) && (0 == strcmp(pstE->acKey, pcKey)))
    {
      return (i64NowMs < pstE->i64ExpireMs) ? DM_TRUE : DM_FALSE;
    }
  }
  return DM_FALSE;
}

int sched_cooldown_mark(dm_in const char *pcKey, dm_in int64 i64NowMs, dm_in int64 i64DurationMs)
{
  int64 i64ExpireMs = 0;
  int iRc = DM_OK;
  bf__sched_cd_job_st *pstJob = NULL;
  size_t uKeyLen = 0u;

  if ((NULL == pcKey) || ('\0' == pcKey[0]) || (i64DurationMs <= 0))
  {
    return DM_INVALID;
  }
  uKeyLen = strlen(pcKey);
  if (uKeyLen >= BF_SCHED_KEY_CAP)
  {
    return DM_OVERFLOW;
  }

  i64ExpireMs = i64NowMs + i64DurationMs;
  iRc = bf__sched_cd_mem_upsert(pcKey, i64ExpireMs, i64NowMs, i64NowMs);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  pstJob =
      (bf__sched_cd_job_st *)dm_calloc_tag(1u, sizeof(bf__sched_cd_job_st), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJob)
  {
    return DM_ALLOC;
  }
  pstJob->u32Epoch = atomic_load_explicit(&g_u32SchedEpoch, memory_order_acquire);
  memcpy(pstJob->acKey, pcKey, uKeyLen + 1u);
  pstJob->i64ExpireMs = i64ExpireMs;
  pstJob->i64UpdatedMs = i64NowMs;

  if (DM_OK != dm_db_submit(bf__sched_cd_upsert_job, bf__sched_cd_done, pstJob))
  {
    dm_free_tag(pstJob);
  }
  return DM_OK;
}

void sched_cooldown_clear(dm_in const char *pcKey)
{
  uint32 u32Idx = 0u;
  size_t uKeyLen = 0u;
  bf__sched_cd_job_st *pstJob = NULL;

  if ((DM_FALSE == g_stSched.bInited) || (NULL == pcKey) || ('\0' == pcKey[0]))
  {
    return;
  }
  uKeyLen = strlen(pcKey);
  if (uKeyLen >= BF_SCHED_KEY_CAP)
  {
    return;
  }

  for (u32Idx = 0u; u32Idx < BF_SCHED_COOLDOWN_MAX; u32Idx++)
  {
    if ((DM_TRUE == g_stSched.astCooldowns[u32Idx].bUsed) &&
        (0 == strcmp(g_stSched.astCooldowns[u32Idx].acKey, pcKey)))
    {
      memset(&g_stSched.astCooldowns[u32Idx], 0, sizeof(g_stSched.astCooldowns[u32Idx]));
      break;
    }
  }

  pstJob =
      (bf__sched_cd_job_st *)dm_calloc_tag(1u, sizeof(bf__sched_cd_job_st), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJob)
  {
    return;
  }
  pstJob->u32Epoch = atomic_load_explicit(&g_u32SchedEpoch, memory_order_acquire);
  memcpy(pstJob->acKey, pcKey, uKeyLen + 1u);
  if (DM_OK != dm_db_submit(bf__sched_cd_delete_job, bf__sched_cd_done, pstJob))
  {
    dm_free_tag(pstJob);
  }
  return;
}
