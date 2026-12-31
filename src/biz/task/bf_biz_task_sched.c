/**
 ******************************************************************************
 * @file    bf_biz_task_sched.c
 * @brief   B3 待定决策卡（联动 M4 sec_gate_pending + 超时自动按推荐项收口）、
 *          5 段 Cron / every:<N>s 解析计算引擎、定时日程（M5 PRIMARY_ONLY）与
 *          暂停态持久化实现（0 OS 宏、0 裸分配）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.task"

#include "bf_biz_task_priv.h"

#include "../../svc/push/bf_svc_push.h"
#include "../../svc/sched/bf_svc_sched.h"
#include "../../svc/sync/bf_svc_sync.h"

#include <stdio.h>
#include <string.h>

/* ======================== 5 段 Cron 宿主机真实本地时区入口 ======================== */

int bf_task_sched_validate_expr(dm_in const char *pcExpr, dm_in int64 i64NowMs,
                                dm_out int64 *pi64NextRunMs, dm_out uint32 *pu32IntervalSec)
{
  bf__task_cron_spec_st stSpec;
  int64 i64BaseMs = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();
  int32 i32InitOff = 0;
  int64 i64LocalMin = 0;
  int64 i64StartDay = 0;
  int iStartMinOfDay = 0;
  int iDayOff = 0;
  int iRc = task_tz__cron_parse(pcExpr, &stSpec);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (NULL != pu32IntervalSec)
  {
    *pu32IntervalSec = (DM_TRUE == stSpec.bIsEvery) ? stSpec.u32EverySec : 0u;
  }
  if (DM_TRUE == stSpec.bIsEvery)
  {
    if (NULL != pi64NextRunMs)
    {
      *pi64NextRunMs = i64BaseMs + ((int64)stSpec.u32EverySec * 1000LL);
    }
    return DM_OK;
  }

  i32InitOff = task_tz__host_offset_min_at_utc(task_tz__floor_div(i64BaseMs, 1000LL));
  i64LocalMin = task_tz__floor_div(i64BaseMs + ((int64)i32InitOff * 60000LL), 60000LL) + 1LL;
  i64StartDay = task_tz__floor_div(i64LocalMin, 1440LL);
  iStartMinOfDay = (int)(i64LocalMin - (i64StartDay * 1440LL));

  for (iDayOff = 0; iDayOff < 1466; iDayOff++)
  {
    int iYear = 0;
    int iMonth = 0;
    int iDay = 0;
    int iDow = 0;
    int iH = 0;
    int iStartH = (0 == iDayOff) ? (iStartMinOfDay / 60) : 0;

    task_tz__civil_from_days(i64StartDay + (int64)iDayOff, &iYear, &iMonth, &iDay, &iDow);
    (void)iYear;
    if (DM_FALSE == task_tz__cron_day_match(&stSpec, iMonth, iDay, iDow))
    {
      continue;
    }
    for (iH = iStartH; iH < 24; iH++)
    {
      int iM = 0;
      int iStartM = ((0 == iDayOff) && (iH == iStartH)) ? (iStartMinOfDay % 60) : 0;
      if (0u == (stSpec.u32HourMask & (1u << (uint32)iH)))
      {
        continue;
      }
      for (iM = iStartM; iM < 60; iM++)
      {
        int64 i64CandMs = 0;
        if (0u == (stSpec.u64MinMask & (1ull << (uint32)iM)))
        {
          continue;
        }
        i64CandMs = task_tz__host_wall_to_utc_ms(i64StartDay + (int64)iDayOff, iH, iM, i32InitOff);
        if (i64CandMs <= i64BaseMs)
        {
          continue;
        }
        if (NULL != pi64NextRunMs)
        {
          *pi64NextRunMs = i64CandMs;
        }
        return DM_OK;
      }
    }
  }
  return DM_INVALID;
}

/* ======================== M5 PRIMARY_ONLY 定时挂接与防重入回调 ======================== */

typedef struct task_sched_mark_job
{
  int64 i64SchedID;
  int64 i64ProjID;
  char acSchedUID[BF_TASK_UID_CAP];
  int64 i64NowMs;
  int64 i64NextRunMs;
  char acLastStatus[32];
  char acLastError[256];
  bool_t bWasRun;
  bool_t bWasSkip;
  int32 i32Changes;
} task_sched_mark_job_st;

static int task__sched_mark_run_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_sched_mark_job_st *pstJ = (task_sched_mark_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_TRUE == pstJ->bWasRun)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE task_schedule SET last_run_ms=?1, next_run_ms=?2, last_status=?3, "
                     "last_error=?4, run_count=run_count+1, updated_ms=?1 WHERE id=?5;",
                     &pstStmt);
  }
  else if (DM_TRUE == pstJ->bWasSkip)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE task_schedule SET next_run_ms=?2, last_status=?3, last_error=?4, "
                     "skip_count=skip_count+1, updated_ms=?1 WHERE id=?5;",
                     &pstStmt);
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE task_schedule SET next_run_ms=?2, last_status=?3, last_error=?4, "
                     "updated_ms=?1 WHERE id=?5;",
                     &pstStmt);
  }
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64NowMs);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64NextRunMs);
    (void)dm_db_bind_text(pstStmt, 3, pstJ->acLastStatus, -1);
    (void)dm_db_bind_text(pstStmt, 4, pstJ->acLastError, -1);
    (void)dm_db_bind_int64(pstStmt, 5, pstJ->i64SchedID);
    iRc = dm_db_step(pstStmt);
    if (DM_OK == iRc)
    {
      pstJ->i32Changes = dm_db_changes(pstDb);
    }
    dm_db_finalize(pstStmt);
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

static void task__sched_mark_run_done(dm_in int iRc, dm_io void *pvUser)
{
  task_sched_mark_job_st *pstJ = (task_sched_mark_job_st *)pvUser;
  if ((DM_OK == iRc) && (NULL != pstJ) && (pstJ->i32Changes > 0))
  {
    if ('\0' != pstJ->acSchedUID[0])
    {
      (void)sync_notify_change("task_schedule", pstJ->acSchedUID, NULL);
    }
    task__emit_event(BF_TASK__TOPIC_TASK, "schedule_fired", pstJ->i64SchedID, pstJ->i64ProjID);
  }
  dm_free_tag(pvUser);
}

static int task__sched_validate_opt_tz(dm_in const char *pcExpr, dm_in const char *pcTimezone,
                                       dm_in int64 i64NowMs, dm_out int64 *pi64NextRunMs)
{
  if ((NULL != pcTimezone) && ('\0' != pcTimezone[0]))
  {
    return bf_task_sched_validate_expr_tz(pcExpr, pcTimezone, i64NowMs, pi64NextRunMs, NULL);
  }
  return bf_task_sched_validate_expr(pcExpr, i64NowMs, pi64NextRunMs, NULL);
}

static void task__sched_advance_after_slot(dm_io bf__task_sched_ent_st *pstE, dm_in int64 i64Now,
                                           dm_in int64 i64SlotMs)
{
  int64 i64BaseMs = (i64Now > i64SlotMs) ? i64Now : i64SlotMs;
  int64 i64Next = 0;

  if (DM_OK != task__sched_validate_opt_tz(pstE->acExpr, pstE->acTimezone, i64BaseMs, &i64Next))
  {
    return;
  }
  if ((i64SlotMs > 0) && (i64Next <= i64SlotMs))
  {
    int64 i64Bump = (0 == strncmp(pstE->acExpr, "every:", 6u)) ? 1000LL : 60000LL;
    if (DM_OK !=
        task__sched_validate_opt_tz(pstE->acExpr, pstE->acTimezone, i64SlotMs + i64Bump, &i64Next))
    {
      return;
    }
  }
  pstE->i64NextRunMs = i64Next;
  task__sched_arm_one(pstE);
}

static void task__on_sched_timer_fire(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  int64 i64SchedID = (NULL != pstCtx) ? (int64)pstCtx->u64Tag : 0;
  uint32 u32I = 0u;
  int64 i64Now = bf_now_utc_ms();

  (void)pvUser;
  if ((NULL == pstCtx) || (DM_TRUE != pstCtx->bIsPrimary) || (DM_TRUE != sched_is_primary()))
  {
    DM_LOG_WARN("SCHED_NON_PRIMARY_SKIP id=%lld ctx_primary=%d sched_primary=%d",
                (long long)i64SchedID, (NULL != pstCtx) ? (int)pstCtx->bIsPrimary : 0,
                (int)sched_is_primary());
    return;
  }
  for (u32I = 0u; u32I < BF_TASK__SCHED_CACHE_MAX; u32I++)
  {
    bf__task_sched_ent_st *pstE = &g_stTaskMgr.astScheds[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64ID == i64SchedID) && (DM_TRUE == pstE->bEnabled))
    {
      int64 i64SlotMs = pstE->i64NextRunMs;
      task_sched_mark_job_st *pstM = NULL;
      bool_t bPaused = DM_FALSE;
      bool_t bBusy = DM_FALSE;
      bool_t bHasHook = ((NULL != g_stTaskMgr.stHooks.pfOnScheduleFireSlot) ||
                         (NULL != g_stTaskMgr.stHooks.pfOnScheduleFire))
                            ? DM_TRUE
                            : DM_FALSE;

      if ((i64SlotMs > 0) && (pstE->i64LastFiredSlotMs == i64SlotMs))
      {
        DM_LOG_WARN("SCHED_DUP_SLOT_SKIP id=%lld slot=%lld now=%lld", (long long)i64SchedID,
                    (long long)i64SlotMs, (long long)i64Now);
        task__sched_advance_after_slot(pstE, i64Now, i64SlotMs);
        break;
      }
      pstE->i64LastFiredSlotMs = i64SlotMs;
      task__sched_advance_after_slot(pstE, i64Now, i64SlotMs);

      bPaused = (bf_task_is_proj_paused(pstE->i64ProjID, NULL, 0u) ||
                 bf_task_is_bot_paused(pstE->i64BotID, NULL, 0u))
                    ? DM_TRUE
                    : DM_FALSE;
      if ((DM_FALSE == bPaused) && (NULL != g_stTaskMgr.stHooks.pfIsBotBusy))
      {
        bBusy = g_stTaskMgr.stHooks.pfIsBotBusy(pstE->i64BotID, g_stTaskMgr.stHooks.pvUser);
      }

      pstM = (task_sched_mark_job_st *)dm_calloc_tag(1u, sizeof(*pstM), DM_MEM_TAG_SCENARIO);
      if (NULL != pstM)
      {
        pstM->i64SchedID = i64SchedID;
        pstM->i64ProjID = pstE->i64ProjID;
        task__copy_str(pstM->acSchedUID, sizeof(pstM->acSchedUID), pstE->acSchedUID);
        pstM->i64NowMs = i64Now;
        pstM->i64NextRunMs = pstE->i64NextRunMs;
        if (DM_TRUE == bPaused)
        {
          task__copy_str(pstM->acLastStatus, sizeof(pstM->acLastStatus), "skipped_paused");
          pstM->bWasSkip = DM_TRUE;
        }
        else if (DM_TRUE == bBusy)
        {
          task__copy_str(pstM->acLastStatus, sizeof(pstM->acLastStatus), "skipped_busy");
          pstM->bWasSkip = DM_TRUE;
        }
        else if (DM_TRUE == bHasHook)
        {
          task__copy_str(pstM->acLastStatus, sizeof(pstM->acLastStatus), "ok");
          pstM->bWasRun = DM_TRUE;
        }
        else
        {
          task__copy_str(pstM->acLastStatus, sizeof(pstM->acLastStatus), "error");
          task__copy_str(pstM->acLastError, sizeof(pstM->acLastError), "no schedule fire hook");
        }
        if (DM_OK != dm_db_submit(task__sched_mark_run_db_job, task__sched_mark_run_done, pstM))
        {
          dm_free_tag(pstM);
        }
      }
      if ((DM_FALSE == bPaused) && (DM_FALSE == bBusy))
      {
        if (NULL != g_stTaskMgr.stHooks.pfOnScheduleFireSlot)
        {
          g_stTaskMgr.stHooks.pfOnScheduleFireSlot(pstE->i64ID, pstE->i64ProjID, pstE->i64BotID,
                                                   pstE->acPrompt, DM_FALSE, i64SlotMs,
                                                   g_stTaskMgr.stHooks.pvUser);
        }
        else if (NULL != g_stTaskMgr.stHooks.pfOnScheduleFire)
        {
          g_stTaskMgr.stHooks.pfOnScheduleFire(pstE->i64ID, pstE->i64ProjID, pstE->i64BotID,
                                               pstE->acPrompt, DM_FALSE,
                                               g_stTaskMgr.stHooks.pvUser);
        }
      }
      break;
    }
  }
}

void task__sched_cache_upsert(dm_in const bf_task_schedule_st *pstS)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;

  if (NULL == pstS)
  {
    return;
  }
  for (u32I = 0u; u32I < BF_TASK__SCHED_CACHE_MAX; u32I++)
  {
    bf__task_sched_ent_st *pstE = &g_stTaskMgr.astScheds[u32I];
    if (DM_TRUE == pstE->bUsed)
    {
      if ((pstE->i64ID == pstS->i64ID) ||
          (('\0' != pstS->acSchedUID[0]) && (0 == strcmp(pstE->acSchedUID, pstS->acSchedUID))))
      {
        if ((pstE->i64ID > 0) && (pstE->i64ID != pstS->i64ID))
        {
          task__sched_disarm_one(pstE->i64ID);
        }
        i32Free = (int32)u32I;
        break;
      }
    }
    else if (i32Free < 0)
    {
      i32Free = (int32)u32I;
    }
  }
  if (i32Free >= 0)
  {
    bf__task_sched_ent_st *pstE = &g_stTaskMgr.astScheds[i32Free];
    memset(pstE, 0, sizeof(*pstE));
    pstE->bUsed = DM_TRUE;
    pstE->i64ID = pstS->i64ID;
    task__copy_str(pstE->acSchedUID, sizeof(pstE->acSchedUID), pstS->acSchedUID);
    pstE->i64ProjID = pstS->i64ProjID;
    pstE->i64BotID = pstS->i64BotID;
    task__copy_str(pstE->acExpr, sizeof(pstE->acExpr), pstS->acExpr);
    task__copy_str(pstE->acTimezone, sizeof(pstE->acTimezone), pstS->acTimezone);
    task__copy_str(pstE->acPrompt, sizeof(pstE->acPrompt), pstS->acPrompt);
    pstE->bEnabled = pstS->bEnabled;
    pstE->i64NextRunMs = pstS->i64NextRunMs;
  }
}

void task__sched_cache_remove(dm_in int64 i64SchedID)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_TASK__SCHED_CACHE_MAX; u32I++)
  {
    if ((DM_TRUE == g_stTaskMgr.astScheds[u32I].bUsed) &&
        (g_stTaskMgr.astScheds[u32I].i64ID == i64SchedID))
    {
      memset(&g_stTaskMgr.astScheds[u32I], 0, sizeof(g_stTaskMgr.astScheds[u32I]));
      return;
    }
  }
}

void task__sched_cache_remove_by_uid(dm_in const char *pcSchedUID)
{
  uint32 u32I = 0u;

  if ((NULL == pcSchedUID) || ('\0' == pcSchedUID[0]))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_TASK__SCHED_CACHE_MAX; u32I++)
  {
    if ((DM_TRUE == g_stTaskMgr.astScheds[u32I].bUsed) &&
        (0 == strcmp(g_stTaskMgr.astScheds[u32I].acSchedUID, pcSchedUID)))
    {
      task__sched_disarm_one(g_stTaskMgr.astScheds[u32I].i64ID);
      memset(&g_stTaskMgr.astScheds[u32I], 0, sizeof(g_stTaskMgr.astScheds[u32I]));
    }
  }
}

void task__sched_arm_one(dm_in const bf__task_sched_ent_st *pstS)
{
  bf_sched_job_req_st stReq;
  char acKey[BF_SCHED_KEY_CAP];
  int64 i64Now = bf_now_utc_ms();
  int64 i64Diff = 0;

  if ((NULL == pstS) || (DM_FALSE == pstS->bEnabled))
  {
    return;
  }
  (void)snprintf(acKey, sizeof(acKey), "biz_task.sched.%lld", (long long)pstS->i64ID);
  i64Diff = (pstS->i64NextRunMs > i64Now) ? (pstS->i64NextRunMs - i64Now) : 1000LL;
  if (i64Diff > 0x7FFFFFFFLL)
  {
    i64Diff = 0x7FFFFFFFLL;
  }
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = acKey;
  stReq.eScope = BF_SCHED_SCOPE_PRIMARY_ONLY;
  stReq.u32DelayMs = (uint32)i64Diff;
  stReq.u32RepeatMs = 0u;
  stReq.u64Tag = (uint64)pstS->i64ID;
  stReq.pfCb = task__on_sched_timer_fire;
  (void)sched_schedule(&stReq, NULL);
}

void task__sched_disarm_one(dm_in int64 i64SchedID)
{
  char acKey[BF_SCHED_KEY_CAP];

  (void)snprintf(acKey, sizeof(acKey), "biz_task.sched.%lld", (long long)i64SchedID);
  (void)sched_cancel_key(acKey);
}

void task__sched_disarm_by_uid(dm_in const char *pcSchedUID)
{
  task__sched_cache_remove_by_uid(pcSchedUID);
}

static void task__on_dec_timeout_fire(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  (void)pstCtx;
  (void)pvUser;
  (void)bf_task_decision_sweep_expired(bf_now_utc_ms(), NULL, NULL);
}

static void task__on_batch_timeout_fire(dm_in const bf_sched_fire_ctx_st *pstCtx,
                                        dm_io void *pvUser)
{
  (void)pstCtx;
  (void)pvUser;
  (void)bf_task_batch_sweep_timeouts(bf_now_utc_ms(), NULL, NULL);
}

static void task__timeout_arm_common(dm_io bf__task_timeout_ent_st *pstArr, dm_in const char *pcPfx,
                                     dm_in int64 i64ID, dm_in int64 i64ExpireMs,
                                     dm_in bf_sched_cb_fn pfCb)
{
  uint32 u32I = 0u;
  int32 i32Slot = -1;
  bf_sched_job_req_st stReq;
  char acKey[BF_SCHED_KEY_CAP];
  int64 i64Now = bf_now_utc_ms();
  int64 i64Diff = 0;

  if ((i64ID <= 0) || (i64ExpireMs <= 0))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_TASK__TIMEOUT_CACHE_MAX; u32I++)
  {
    if (DM_TRUE == pstArr[u32I].bUsed)
    {
      if (pstArr[u32I].i64ID == i64ID)
      {
        i32Slot = (int32)u32I;
        break;
      }
    }
    else if (i32Slot < 0)
    {
      i32Slot = (int32)u32I;
    }
  }
  if (i32Slot >= 0)
  {
    pstArr[i32Slot].bUsed = DM_TRUE;
    pstArr[i32Slot].i64ID = i64ID;
    pstArr[i32Slot].i64ExpireMs = i64ExpireMs;
  }

  (void)snprintf(acKey, sizeof(acKey), "biz_task.%s.%lld", pcPfx, (long long)i64ID);
  i64Diff = (i64ExpireMs > i64Now) ? (i64ExpireMs - i64Now) : 10LL;
  if (i64Diff > 0x7FFFFFFFLL)
  {
    i64Diff = 0x7FFFFFFFLL;
  }
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = acKey;
  stReq.eScope = BF_SCHED_SCOPE_PRIMARY_ONLY;
  stReq.u32DelayMs = (uint32)i64Diff;
  stReq.u64Tag = (uint64)i64ID;
  stReq.pfCb = pfCb;
  (void)sched_schedule(&stReq, NULL);
}

static void task__timeout_disarm_common(dm_io bf__task_timeout_ent_st *pstArr,
                                        dm_in const char *pcPfx, dm_in int64 i64ID)
{
  uint32 u32I = 0u;
  char acKey[BF_SCHED_KEY_CAP];

  for (u32I = 0u; u32I < BF_TASK__TIMEOUT_CACHE_MAX; u32I++)
  {
    if ((DM_TRUE == pstArr[u32I].bUsed) && (pstArr[u32I].i64ID == i64ID))
    {
      memset(&pstArr[u32I], 0, sizeof(pstArr[u32I]));
      break;
    }
  }
  (void)snprintf(acKey, sizeof(acKey), "biz_task.%s.%lld", pcPfx, (long long)i64ID);
  (void)sched_cancel_key(acKey);
}

void task__dec_timeout_arm(dm_in int64 i64DecisionID, dm_in int64 i64ExpireMs)
{
  task__timeout_arm_common(g_stTaskMgr.astDecTimeouts, "dec", i64DecisionID, i64ExpireMs,
                           task__on_dec_timeout_fire);
}

void task__dec_timeout_disarm(dm_in int64 i64DecisionID)
{
  task__timeout_disarm_common(g_stTaskMgr.astDecTimeouts, "dec", i64DecisionID);
}

void task__batch_timeout_arm(dm_in int64 i64BatchID, dm_in int64 i64TimeoutMs)
{
  task__timeout_arm_common(g_stTaskMgr.astBatchTimeouts, "batch", i64BatchID, i64TimeoutMs,
                           task__on_batch_timeout_fire);
}

void task__batch_timeout_disarm(dm_in int64 i64BatchID)
{
  task__timeout_disarm_common(g_stTaskMgr.astBatchTimeouts, "batch", i64BatchID);
}

int bf_task_sched_reload_primary(void)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_TASK__SCHED_CACHE_MAX; u32I++)
  {
    if ((DM_TRUE == g_stTaskMgr.astScheds[u32I].bUsed) &&
        (DM_TRUE == g_stTaskMgr.astScheds[u32I].bEnabled))
    {
      task__sched_arm_one(&g_stTaskMgr.astScheds[u32I]);
    }
  }
  for (u32I = 0u; u32I < BF_TASK__TIMEOUT_CACHE_MAX; u32I++)
  {
    if (DM_TRUE == g_stTaskMgr.astDecTimeouts[u32I].bUsed)
    {
      task__dec_timeout_arm(g_stTaskMgr.astDecTimeouts[u32I].i64ID,
                            g_stTaskMgr.astDecTimeouts[u32I].i64ExpireMs);
    }
    if (DM_TRUE == g_stTaskMgr.astBatchTimeouts[u32I].bUsed)
    {
      task__batch_timeout_arm(g_stTaskMgr.astBatchTimeouts[u32I].i64ID,
                              g_stTaskMgr.astBatchTimeouts[u32I].i64ExpireMs);
    }
  }
  (void)bf_task_stall_ensure_armed();
  return DM_OK;
}

typedef struct task_sched_archive_job
{
  int64 i64ProjID;
  int64 i64NowMs;
} task_sched_archive_job_st;

static int task__sched_disable_proj_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_sched_archive_job_st *pstJ = (task_sched_archive_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(
      pstDb, "UPDATE task_schedule SET enabled=0, updated_ms=?1 WHERE proj_id=?2 AND enabled=1;",
      &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64NowMs);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ProjID);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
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

static void task__sched_disable_proj_done(dm_in int iRc, dm_io void *pvUser)
{
  (void)iRc;
  dm_free_tag(pvUser);
}

void bf_task_sched_on_proj_archived(dm_in int64 i64ProjID)
{
  uint32 u32I = 0u;
  task_sched_archive_job_st *pstJob = NULL;

  if (i64ProjID <= 0)
  {
    return;
  }
  for (u32I = 0u; u32I < BF_TASK__SCHED_CACHE_MAX; u32I++)
  {
    if ((DM_TRUE == g_stTaskMgr.astScheds[u32I].bUsed) &&
        (g_stTaskMgr.astScheds[u32I].i64ProjID == i64ProjID))
    {
      g_stTaskMgr.astScheds[u32I].bEnabled = DM_FALSE;
      task__sched_disarm_one(g_stTaskMgr.astScheds[u32I].i64ID);
    }
  }
  /* 同步提交 DB 持久化停用，重启不复活（P2-2） */
  pstJob = (task_sched_archive_job_st *)dm_calloc_tag(1u, sizeof(*pstJob), DM_MEM_TAG_SCENARIO);
  if (NULL != pstJob)
  {
    pstJob->i64ProjID = i64ProjID;
    pstJob->i64NowMs = bf_now_utc_ms();
    if (DM_OK !=
        dm_db_submit(task__sched_disable_proj_db_job, task__sched_disable_proj_done, pstJob))
    {
      dm_free_tag(pstJob);
    }
  }
}

int task__preload_sched_and_pause_init(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstStmt = NULL;

  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT scope_type, scope_id, proj_id, reason, paused_ms FROM task_pause;",
                 &pstStmt))
  {
    while (DM_DB_ROW == dm_db_step(pstStmt))
    {
      task__pause_cache_upsert(dm_db_col_text(pstStmt, 0), dm_db_col_text(pstStmt, 1),
                               dm_db_col_int64(pstStmt, 2), dm_db_col_text(pstStmt, 3),
                               dm_db_col_int64(pstStmt, 4));
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  if (DM_OK ==
      dm_db_prep(pstDb,
                 "SELECT id, sched_uid, proj_id, bot_id, expr, prompt, enabled, last_run_ms, "
                 "next_run_ms, created_ms, updated_ms, timezone, last_status, last_error, "
                 "run_count, skip_count FROM task_schedule;",
                 &pstStmt))
  {
    while (DM_DB_ROW == dm_db_step(pstStmt))
    {
      bf_task_schedule_st stS;
      memset(&stS, 0, sizeof(stS));
      stS.i64ID = dm_db_col_int64(pstStmt, 0);
      task__copy_str(stS.acSchedUID, sizeof(stS.acSchedUID), dm_db_col_text(pstStmt, 1));
      stS.i64ProjID = dm_db_col_int64(pstStmt, 2);
      stS.i64BotID = dm_db_col_int64(pstStmt, 3);
      task__copy_str(stS.acExpr, sizeof(stS.acExpr), dm_db_col_text(pstStmt, 4));
      task__copy_str(stS.acPrompt, sizeof(stS.acPrompt), dm_db_col_text(pstStmt, 5));
      stS.bEnabled = (0 != dm_db_col_int(pstStmt, 6)) ? DM_TRUE : DM_FALSE;
      stS.i64LastRunMs = dm_db_col_int64(pstStmt, 7);
      stS.i64NextRunMs = dm_db_col_int64(pstStmt, 8);
      task__copy_str(stS.acTimezone, sizeof(stS.acTimezone), dm_db_col_text(pstStmt, 11));
      task__copy_str(stS.acLastStatus, sizeof(stS.acLastStatus), dm_db_col_text(pstStmt, 12));
      task__copy_str(stS.acLastError, sizeof(stS.acLastError), dm_db_col_text(pstStmt, 13));
      stS.u32RunCount = (uint32)dm_db_col_int(pstStmt, 14);
      stS.u32SkipCount = (uint32)dm_db_col_int(pstStmt, 15);
      task__sched_cache_upsert(&stS);
      if (DM_FALSE == stS.bEnabled)
      {
        continue;
      }
      for (uint32 u32I = 0u; u32I < BF_TASK__SCHED_CACHE_MAX; u32I++)
      {
        if ((DM_TRUE == g_stTaskMgr.astScheds[u32I].bUsed) &&
            (g_stTaskMgr.astScheds[u32I].i64ID == stS.i64ID))
        {
          task__sched_arm_one(&g_stTaskMgr.astScheds[u32I]);
          break;
        }
      }
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT id, expire_ms FROM task_decision "
                          "WHERE status='OPEN' AND expire_ms > 0;",
                          &pstStmt))
  {
    while (DM_DB_ROW == dm_db_step(pstStmt))
    {
      task__dec_timeout_arm(dm_db_col_int64(pstStmt, 0), dm_db_col_int64(pstStmt, 1));
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT id, timeout_ms FROM task_batch "
                          "WHERE status='OPEN' AND timeout_ms > 0;",
                          &pstStmt))
  {
    while (DM_DB_ROW == dm_db_step(pstStmt))
    {
      task__batch_timeout_arm(dm_db_col_int64(pstStmt, 0), dm_db_col_int64(pstStmt, 1));
    }
    dm_db_finalize(pstStmt);
  }
  return DM_OK;
}

/* ======================== 定时日程 task_schedule ======================== */

typedef struct task_sched_upsert_job
{
  bf_task_schedule_st stSched;
  bool_t bRunNow;
  int64 i64NowMs;
  bf_task_schedule_upsert_res_st stRes;
  bf_task_schedule_upsert_cb pfDone;
  void *pvUser;
} task_sched_upsert_job_st;

static int task__sched_upsert_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_sched_upsert_job_st *pstJ = (task_sched_upsert_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (pstJ->stSched.i64ID > 0)
  {
    iRc = dm_db_prep(pstDb, "SELECT sched_uid FROM task_schedule WHERE id=?1;", &pstStmt);
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->stSched.i64ID);
    iRc = dm_db_step(pstStmt);
    if (DM_DB_ROW == iRc)
    {
      task__copy_str(pstJ->stSched.acSchedUID, sizeof(pstJ->stSched.acSchedUID),
                     dm_db_col_text(pstStmt, 0));
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
    if (DM_DB_ROW != iRc)
    {
      dm_db_rollback(pstDb);
      return (DM_OK == iRc) ? BF_TASK_E_NOT_FOUND : iRc;
    }

    iRc = dm_db_prep(
        pstDb,
        "UPDATE task_schedule SET bot_id=?1, expr=?2, prompt=?3, enabled=?4, next_run_ms=?5, "
        "timezone=?8, updated_ms=?6 WHERE id=?7;",
        &pstStmt);
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->stSched.i64BotID);
    (void)dm_db_bind_text(pstStmt, 2, pstJ->stSched.acExpr, -1);
    (void)dm_db_bind_text(pstStmt, 3, pstJ->stSched.acPrompt, -1);
    (void)dm_db_bind_int(pstStmt, 4, (DM_TRUE == pstJ->stSched.bEnabled) ? 1 : 0);
    (void)dm_db_bind_int64(pstStmt, 5, pstJ->stSched.i64NextRunMs);
    (void)dm_db_bind_int64(pstStmt, 6, pstJ->i64NowMs);
    (void)dm_db_bind_int64(pstStmt, 7, pstJ->stSched.i64ID);
    (void)dm_db_bind_text(pstStmt, 8, pstJ->stSched.acTimezone, -1);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "INSERT INTO task_schedule("
                     "sched_uid, proj_id, bot_id, expr, prompt, enabled, last_run_ms, next_run_ms, "
                     "timezone, last_status, run_count, created_ms, updated_ms) "
                     "VALUES(?1, ?2, ?3, ?4, ?5, ?6, 0, ?7, ?9, '', 0, ?8, ?8);",
                     &pstStmt);
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
    (void)dm_db_bind_text(pstStmt, 1, pstJ->stSched.acSchedUID, -1);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->stSched.i64ProjID);
    (void)dm_db_bind_int64(pstStmt, 3, pstJ->stSched.i64BotID);
    (void)dm_db_bind_text(pstStmt, 4, pstJ->stSched.acExpr, -1);
    (void)dm_db_bind_text(pstStmt, 5, pstJ->stSched.acPrompt, -1);
    (void)dm_db_bind_int(pstStmt, 6, (DM_TRUE == pstJ->stSched.bEnabled) ? 1 : 0);
    (void)dm_db_bind_int64(pstStmt, 7, pstJ->stSched.i64NextRunMs);
    (void)dm_db_bind_int64(pstStmt, 8, pstJ->i64NowMs);
    (void)dm_db_bind_text(pstStmt, 9, pstJ->stSched.acTimezone, -1);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    if (DM_OK == iRc)
    {
      pstJ->stSched.i64ID = dm_db_last_rowid(pstDb);
    }
  }

  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  pstJ->stRes.i64ID = pstJ->stSched.i64ID;
  task__copy_str(pstJ->stRes.acSchedUID, sizeof(pstJ->stRes.acSchedUID), pstJ->stSched.acSchedUID);
  pstJ->stRes.i64NextRunMs = pstJ->stSched.i64NextRunMs;
  pstJ->stRes.bTriggeredNow = pstJ->bRunNow;
  return dm_db_commit(pstDb);
}

static void task__sched_upsert_done(dm_in int iRc, dm_io void *pvUser)
{
  task_sched_upsert_job_st *pstJ = (task_sched_upsert_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    task__sched_cache_upsert(&pstJ->stSched);
    if (DM_TRUE == pstJ->stSched.bEnabled)
    {
      uint32 u32I = 0u;
      for (u32I = 0u; u32I < BF_TASK__SCHED_CACHE_MAX; u32I++)
      {
        if ((DM_TRUE == g_stTaskMgr.astScheds[u32I].bUsed) &&
            (g_stTaskMgr.astScheds[u32I].i64ID == pstJ->stSched.i64ID))
        {
          task__sched_arm_one(&g_stTaskMgr.astScheds[u32I]);
          break;
        }
      }
    }
    else
    {
      task__sched_disarm_one(pstJ->stSched.i64ID);
    }

    if (DM_TRUE == pstJ->bRunNow)
    {
      bool_t bPaused = (bf_task_is_proj_paused(pstJ->stSched.i64ProjID, NULL, 0u) ||
                        bf_task_is_bot_paused(pstJ->stSched.i64BotID, NULL, 0u))
                           ? DM_TRUE
                           : DM_FALSE;
      bool_t bBusy =
          ((DM_FALSE == bPaused) && (NULL != g_stTaskMgr.stHooks.pfIsBotBusy))
              ? g_stTaskMgr.stHooks.pfIsBotBusy(pstJ->stSched.i64BotID, g_stTaskMgr.stHooks.pvUser)
              : DM_FALSE;
      task_sched_mark_job_st *pstM =
          (task_sched_mark_job_st *)dm_calloc_tag(1u, sizeof(*pstM), DM_MEM_TAG_SCENARIO);
      if (NULL != pstM)
      {
        pstM->i64SchedID = pstJ->stSched.i64ID;
        pstM->i64ProjID = pstJ->stSched.i64ProjID;
        task__copy_str(pstM->acSchedUID, sizeof(pstM->acSchedUID), pstJ->stSched.acSchedUID);
        pstM->i64NowMs = bf_now_utc_ms();
        pstM->i64NextRunMs = pstJ->stSched.i64NextRunMs;
        if (DM_TRUE == bPaused)
        {
          task__copy_str(pstM->acLastStatus, sizeof(pstM->acLastStatus), "skipped_paused");
          pstM->bWasSkip = DM_TRUE;
        }
        else if (DM_TRUE == bBusy)
        {
          task__copy_str(pstM->acLastStatus, sizeof(pstM->acLastStatus), "skipped_busy");
          pstM->bWasSkip = DM_TRUE;
        }
        else if ((NULL != g_stTaskMgr.stHooks.pfOnScheduleFireSlot) ||
                 (NULL != g_stTaskMgr.stHooks.pfOnScheduleFire))
        {
          task__copy_str(pstM->acLastStatus, sizeof(pstM->acLastStatus), "ok");
          pstM->bWasRun = DM_TRUE;
        }
        else
        {
          task__copy_str(pstM->acLastStatus, sizeof(pstM->acLastStatus), "error");
          task__copy_str(pstM->acLastError, sizeof(pstM->acLastError), "no schedule fire hook");
        }
        if (DM_OK != dm_db_submit(task__sched_mark_run_db_job, task__sched_mark_run_done, pstM))
        {
          dm_free_tag(pstM);
        }
      }
      if ((DM_FALSE == bPaused) && (DM_FALSE == bBusy))
      {
        if (NULL != g_stTaskMgr.stHooks.pfOnScheduleFireSlot)
        {
          g_stTaskMgr.stHooks.pfOnScheduleFireSlot(
              pstJ->stSched.i64ID, pstJ->stSched.i64ProjID, pstJ->stSched.i64BotID,
              pstJ->stSched.acPrompt, DM_TRUE, bf_now_utc_ms(), g_stTaskMgr.stHooks.pvUser);
        }
        else if (NULL != g_stTaskMgr.stHooks.pfOnScheduleFire)
        {
          g_stTaskMgr.stHooks.pfOnScheduleFire(pstJ->stSched.i64ID, pstJ->stSched.i64ProjID,
                                               pstJ->stSched.i64BotID, pstJ->stSched.acPrompt,
                                               DM_TRUE, g_stTaskMgr.stHooks.pvUser);
        }
      }
    }
    (void)sync_notify_change("task_schedule", pstJ->stSched.acSchedUID, NULL);
    task__emit_event(BF_TASK__TOPIC_TASK, "schedule_upserted", pstJ->stSched.i64ID,
                     pstJ->stSched.i64ProjID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_task_schedule_upsert(dm_in const bf_task_schedule_upsert_req_st *pstReq,
                            dm_in bf_task_schedule_upsert_cb pfDone, dm_io void *pvUser)
{
  task_sched_upsert_job_st *pstJ = NULL;
  char acPrompt[BF_TASK_PROMPT_CAP];
  int64 i64Now = bf_now_utc_ms();
  int64 i64Next = 0;
  int iRc = DM_OK;

  if ((NULL == pstReq) || (pstReq->i64ProjID <= 0) || (pstReq->i64BotID <= 0) ||
      (NULL == pstReq->pcExpr) || (NULL == pstReq->pcPrompt) ||
      (0u == task__trim_copy(acPrompt, sizeof(acPrompt), pstReq->pcPrompt)))
  {
    return DM_INVALID;
  }
  iRc = task__sched_validate_opt_tz(pstReq->pcExpr, pstReq->pcTimezone, i64Now, &i64Next);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  pstJ = (task_sched_upsert_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->stSched.i64ID = pstReq->i64ID;
  task__gen_uid("sch", pstJ->stSched.acSchedUID, sizeof(pstJ->stSched.acSchedUID));
  pstJ->stSched.i64ProjID = pstReq->i64ProjID;
  pstJ->stSched.i64BotID = pstReq->i64BotID;
  task__copy_str(pstJ->stSched.acExpr, sizeof(pstJ->stSched.acExpr), pstReq->pcExpr);
  task__copy_str(pstJ->stSched.acTimezone, sizeof(pstJ->stSched.acTimezone), pstReq->pcTimezone);
  task__copy_str(pstJ->stSched.acPrompt, sizeof(pstJ->stSched.acPrompt), acPrompt);
  pstJ->stSched.bEnabled = pstReq->bEnabled;
  pstJ->stSched.i64NextRunMs = i64Next;
  pstJ->bRunNow = pstReq->bRunNow;
  pstJ->i64NowMs = i64Now;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(task__sched_upsert_db_job, task__sched_upsert_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct task_sched_del_job
{
  int64 i64SchedID;
  int64 i64ExpectedProjID;
  int64 i64ProjID;
  char acSchedUID[BF_TASK_UID_CAP];
  char acExpectedProjUID[BF_TASK_UID_CAP];
  bf_task_op_cb pfDone;
  void *pvUser;
} task_sched_del_job_st;

static int task__sched_del_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_sched_del_job_st *pstJ = (task_sched_del_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int64 i64EffExpectedProj = pstJ->i64ExpectedProjID;
  bool_t bByUID = ('\0' != pstJ->acSchedUID[0]) ? DM_TRUE : DM_FALSE;
  const char *pcSelSql =
      (DM_TRUE == bByUID) ? "SELECT id, sched_uid, proj_id FROM task_schedule WHERE sched_uid=?1;"
                          : "SELECT id, sched_uid, proj_id FROM task_schedule WHERE id=?1;";
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  if ('\0' != pstJ->acExpectedProjUID[0])
  {
    int64 i64ProjByUID = 0;
    iRc = dm_db_prep(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;", &pstStmt);
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
    (void)dm_db_bind_text(pstStmt, 1, pstJ->acExpectedProjUID, -1);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      i64ProjByUID = dm_db_col_int64(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
    if ((i64ProjByUID <= 0) || ((i64EffExpectedProj > 0) && (i64EffExpectedProj != i64ProjByUID)))
    {
      dm_db_rollback(pstDb);
      return DM_PERM;
    }
    i64EffExpectedProj = i64ProjByUID;
  }
  iRc = dm_db_prep(pstDb, pcSelSql, &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  if (DM_TRUE == bByUID)
  {
    (void)dm_db_bind_text(pstStmt, 1, pstJ->acSchedUID, -1);
  }
  else
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64SchedID);
  }
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    pstJ->i64SchedID = dm_db_col_int64(pstStmt, 0);
    task__copy_str(pstJ->acSchedUID, sizeof(pstJ->acSchedUID), dm_db_col_text(pstStmt, 1));
    pstJ->i64ProjID = dm_db_col_int64(pstStmt, 2);
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_DB_ROW != iRc)
  {
    if ((DM_OK == iRc) && (DM_TRUE == bByUID) && (pstJ->i64SchedID <= 0))
    {
      pstJ->i64ProjID = i64EffExpectedProj;
      iRc = sync_record_delete_tombstone_db(pstDb, "task_schedule", pstJ->acSchedUID);
      if (DM_OK == iRc)
      {
        return dm_db_commit(pstDb);
      }
      dm_db_rollback(pstDb);
      return iRc;
    }
    dm_db_rollback(pstDb);
    return (DM_OK == iRc) ? BF_TASK_E_NOT_FOUND : iRc;
  }
  if ((i64EffExpectedProj > 0) && (pstJ->i64ProjID != i64EffExpectedProj))
  {
    dm_db_rollback(pstDb);
    return DM_PERM;
  }

  iRc = dm_db_prep(pstDb, "DELETE FROM task_schedule WHERE id=?1;", &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64SchedID);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  if ((DM_OK == iRc) && ('\0' != pstJ->acSchedUID[0]))
  {
    iRc = sync_record_delete_tombstone_db(pstDb, "task_schedule", pstJ->acSchedUID);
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

static void task__sched_del_done(dm_in int iRc, dm_io void *pvUser)
{
  task_sched_del_job_st *pstJ = (task_sched_del_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    if (pstJ->i64SchedID > 0)
    {
      task__sched_disarm_one(pstJ->i64SchedID);
      task__sched_cache_remove(pstJ->i64SchedID);
    }
    if ('\0' != pstJ->acSchedUID[0])
    {
      task__sched_disarm_by_uid(pstJ->acSchedUID);
      (void)sync_notify_delete("task_schedule", pstJ->acSchedUID);
    }
    task__emit_event(BF_TASK__TOPIC_TASK, "schedule_deleted", pstJ->i64SchedID, pstJ->i64ProjID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_task_schedule_delete_ex(dm_in int64 i64SchedID, dm_in const char *pcSchedUID,
                               dm_in int64 i64ExpectedProjID, dm_in const char *pcExpectedProjUID,
                               dm_in bf_task_op_cb pfDone, dm_io void *pvUser)
{
  task_sched_del_job_st *pstJ = NULL;
  bool_t bHasUID = ((NULL != pcSchedUID) && ('\0' != pcSchedUID[0])) ? DM_TRUE : DM_FALSE;
  int iRc = DM_OK;

  if ((i64SchedID <= 0) && (DM_FALSE == bHasUID))
  {
    return DM_INVALID;
  }
  pstJ = (task_sched_del_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64SchedID = (i64SchedID > 0) ? i64SchedID : 0;
  pstJ->i64ExpectedProjID = (i64ExpectedProjID > 0) ? i64ExpectedProjID : 0;
  if (DM_TRUE == bHasUID)
  {
    task__copy_str(pstJ->acSchedUID, sizeof(pstJ->acSchedUID), pcSchedUID);
  }
  if ((NULL != pcExpectedProjUID) && ('\0' != pcExpectedProjUID[0]))
  {
    task__copy_str(pstJ->acExpectedProjUID, sizeof(pstJ->acExpectedProjUID), pcExpectedProjUID);
  }
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(task__sched_del_db_job, task__sched_del_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct task_sched_list_job
{
  int64 i64ProjID;
  int64 i64BotID;
  bf_task_schedule_list_res_st stRes;
  bf_task_schedule_list_cb pfDone;
  void *pvUser;
} task_sched_list_job_st;

static int task__sched_list_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_sched_list_job_st *pstJ = (task_sched_list_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cap = 16u;
  int iRc = dm_db_prep(
      pstDb,
      "SELECT id, sched_uid, proj_id, bot_id, expr, prompt, enabled, last_run_ms, next_run_ms, "
      "created_ms, updated_ms, timezone, last_status, last_error, run_count, skip_count "
      "FROM task_schedule "
      "WHERE (?1 = 0 OR proj_id = ?1) AND (?2 = 0 OR bot_id = ?2) ORDER BY id ASC;",
      &pstStmt);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64BotID);

  pstJ->stRes.pstItems = (bf_task_schedule_st *)dm_calloc_tag(u32Cap, sizeof(bf_task_schedule_st),
                                                              DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->stRes.pstItems)
  {
    dm_db_finalize(pstStmt);
    return DM_ALLOC;
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstStmt)))
  {
    bf_task_schedule_st *pstS = NULL;
    if (pstJ->stRes.u32Count >= u32Cap)
    {
      uint32 u32NewCap = u32Cap * 2u;
      bf_task_schedule_st *pstNew = (bf_task_schedule_st *)dm_realloc_tag(
          pstJ->stRes.pstItems, (size_t)u32NewCap * sizeof(bf_task_schedule_st));
      if (NULL == pstNew)
      {
        dm_db_finalize(pstStmt);
        return DM_ALLOC;
      }
      pstJ->stRes.pstItems = pstNew;
      u32Cap = u32NewCap;
    }
    pstS = &pstJ->stRes.pstItems[pstJ->stRes.u32Count++];
    memset(pstS, 0, sizeof(*pstS));
    pstS->i64ID = dm_db_col_int64(pstStmt, 0);
    task__copy_str(pstS->acSchedUID, sizeof(pstS->acSchedUID), dm_db_col_text(pstStmt, 1));
    pstS->i64ProjID = dm_db_col_int64(pstStmt, 2);
    pstS->i64BotID = dm_db_col_int64(pstStmt, 3);
    task__copy_str(pstS->acExpr, sizeof(pstS->acExpr), dm_db_col_text(pstStmt, 4));
    task__copy_str(pstS->acPrompt, sizeof(pstS->acPrompt), dm_db_col_text(pstStmt, 5));
    pstS->bEnabled = (0 != dm_db_col_int(pstStmt, 6)) ? DM_TRUE : DM_FALSE;
    pstS->i64LastRunMs = dm_db_col_int64(pstStmt, 7);
    pstS->i64NextRunMs = dm_db_col_int64(pstStmt, 8);
    pstS->i64CreatedMs = dm_db_col_int64(pstStmt, 9);
    pstS->i64UpdatedMs = dm_db_col_int64(pstStmt, 10);
    task__copy_str(pstS->acTimezone, sizeof(pstS->acTimezone), dm_db_col_text(pstStmt, 11));
    task__copy_str(pstS->acLastStatus, sizeof(pstS->acLastStatus), dm_db_col_text(pstStmt, 12));
    task__copy_str(pstS->acLastError, sizeof(pstS->acLastError), dm_db_col_text(pstStmt, 13));
    pstS->u32RunCount = (uint32)dm_db_col_int(pstStmt, 14);
    pstS->u32SkipCount = (uint32)dm_db_col_int(pstStmt, 15);
  }
  dm_db_finalize(pstStmt);
  return (DM_OK == iRc) ? DM_OK : iRc;
}

static void task__sched_list_done(dm_in int iRc, dm_io void *pvUser)
{
  task_sched_list_job_st *pstJ = (task_sched_list_job_st *)pvUser;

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

int bf_task_schedule_list(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                          dm_in bf_task_schedule_list_cb pfDone, dm_io void *pvUser)
{
  task_sched_list_job_st *pstJ = NULL;
  int iRc = DM_OK;

  pstJ = (task_sched_list_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  pstJ->i64BotID = i64BotID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(task__sched_list_db_job, task__sched_list_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct task_sched_rearm_job
{
  bf_task_schedule_st *pastScheds;
  uint32 u32SchedCnt;
  bf__task_pause_ent_st *pastPauses;
  uint32 u32PauseCnt;
} task_sched_rearm_job_st;

static int task__sched_rearm_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_sched_rearm_job_st *pstJ = (task_sched_rearm_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  pstJ->pastScheds = (bf_task_schedule_st *)dm_calloc_tag(
      BF_TASK__SCHED_CACHE_MAX, sizeof(bf_task_schedule_st), DM_MEM_TAG_SCENARIO);
  pstJ->pastPauses = (bf__task_pause_ent_st *)dm_calloc_tag(
      BF_TASK__PAUSE_CACHE_MAX, sizeof(bf__task_pause_ent_st), DM_MEM_TAG_SCENARIO);
  if ((NULL == pstJ->pastScheds) || (NULL == pstJ->pastPauses))
  {
    return DM_ALLOC;
  }

  iRc = dm_db_prep(pstDb,
                   "SELECT id, sched_uid, proj_id, bot_id, expr, prompt, enabled, last_run_ms, "
                   "next_run_ms, created_ms, updated_ms, timezone, last_status, last_error, "
                   "run_count, skip_count FROM task_schedule WHERE enabled=1 "
                   "ORDER BY id ASC;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) &&
           (pstJ->u32SchedCnt < BF_TASK__SCHED_CACHE_MAX))
    {
      bf_task_schedule_st *pstS = &pstJ->pastScheds[pstJ->u32SchedCnt++];
      pstS->i64ID = dm_db_col_int64(pstStmt, 0);
      task__copy_str(pstS->acSchedUID, sizeof(pstS->acSchedUID), dm_db_col_text(pstStmt, 1));
      pstS->i64ProjID = dm_db_col_int64(pstStmt, 2);
      pstS->i64BotID = dm_db_col_int64(pstStmt, 3);
      task__copy_str(pstS->acExpr, sizeof(pstS->acExpr), dm_db_col_text(pstStmt, 4));
      task__copy_str(pstS->acPrompt, sizeof(pstS->acPrompt), dm_db_col_text(pstStmt, 5));
      pstS->bEnabled = (0 != dm_db_col_int(pstStmt, 6)) ? DM_TRUE : DM_FALSE;
      pstS->i64LastRunMs = dm_db_col_int64(pstStmt, 7);
      pstS->i64NextRunMs = dm_db_col_int64(pstStmt, 8);
      pstS->i64CreatedMs = dm_db_col_int64(pstStmt, 9);
      pstS->i64UpdatedMs = dm_db_col_int64(pstStmt, 10);
      task__copy_str(pstS->acTimezone, sizeof(pstS->acTimezone), dm_db_col_text(pstStmt, 11));
      task__copy_str(pstS->acLastStatus, sizeof(pstS->acLastStatus), dm_db_col_text(pstStmt, 12));
      task__copy_str(pstS->acLastError, sizeof(pstS->acLastError), dm_db_col_text(pstStmt, 13));
      pstS->u32RunCount = (uint32)dm_db_col_int(pstStmt, 14);
      pstS->u32SkipCount = (uint32)dm_db_col_int(pstStmt, 15);
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
    if (DM_DB_ROW == iRc)
    {
      iRc = DM_OK;
    }
  }

  if ((DM_OK == iRc) &&
      (DM_OK == dm_db_prep(pstDb,
                           "SELECT scope_type, scope_id, proj_id, reason, paused_ms "
                           "FROM task_pause;",
                           &pstStmt)))
  {
    while ((DM_DB_ROW == dm_db_step(pstStmt)) && (pstJ->u32PauseCnt < BF_TASK__PAUSE_CACHE_MAX))
    {
      bf__task_pause_ent_st *pstP = &pstJ->pastPauses[pstJ->u32PauseCnt++];
      task__copy_str(pstP->acScopeType, sizeof(pstP->acScopeType), dm_db_col_text(pstStmt, 0));
      task__copy_str(pstP->acScopeID, sizeof(pstP->acScopeID), dm_db_col_text(pstStmt, 1));
      pstP->i64ProjID = dm_db_col_int64(pstStmt, 2);
      task__copy_str(pstP->acReason, sizeof(pstP->acReason), dm_db_col_text(pstStmt, 3));
      pstP->i64PausedMs = dm_db_col_int64(pstStmt, 4);
    }
    dm_db_finalize(pstStmt);
  }
  return iRc;
}

static void task__sched_rearm_done(dm_in int iRc, dm_io void *pvUser)
{
  task_sched_rearm_job_st *pstJ = (task_sched_rearm_job_st *)pvUser;
  uint32 u32I = 0u;

  if ((DM_OK == iRc) && (DM_TRUE == g_stTaskMgr.bInited))
  {
    for (u32I = 0u; u32I < BF_TASK__SCHED_CACHE_MAX; u32I++)
    {
      if (DM_TRUE == g_stTaskMgr.astScheds[u32I].bUsed)
      {
        task__sched_disarm_one(g_stTaskMgr.astScheds[u32I].i64ID);
        memset(&g_stTaskMgr.astScheds[u32I], 0, sizeof(g_stTaskMgr.astScheds[u32I]));
      }
    }
    for (u32I = 0u; u32I < pstJ->u32SchedCnt; u32I++)
    {
      task__sched_cache_upsert(&pstJ->pastScheds[u32I]);
    }
    for (u32I = 0u; u32I < pstJ->u32PauseCnt; u32I++)
    {
      const bf__task_pause_ent_st *pstP = &pstJ->pastPauses[u32I];
      task__pause_cache_upsert(pstP->acScopeType, pstP->acScopeID, pstP->i64ProjID, pstP->acReason,
                               pstP->i64PausedMs);
    }
    (void)bf_task_sched_reload_primary();
  }
  if (NULL != pstJ->pastScheds)
  {
    dm_free_tag(pstJ->pastScheds);
  }
  if (NULL != pstJ->pastPauses)
  {
    dm_free_tag(pstJ->pastPauses);
  }
  dm_free_tag(pstJ);
}

void bf_task_sched_rearm_async(void)
{
  task_sched_rearm_job_st *pstJ = NULL;

  if (DM_FALSE == g_stTaskMgr.bInited)
  {
    return;
  }
  pstJ = (task_sched_rearm_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return;
  }
  if (DM_OK != dm_db_submit(task__sched_rearm_db_job, task__sched_rearm_done, pstJ))
  {
    dm_free_tag(pstJ);
  }
}

/* ======================== BF-576 批次保险丝单次延展与跨线程同步撤表 ======================== */

typedef struct task_batch_sync_op
{
  uint8 u8Op; /* 1=disarm, 2=arm */
  int64 i64BatchID;
  int64 i64TimeoutMs;
} task_batch_sync_op_st;

#define BF_TASK__BATCH_SYNC_Q_CAP 64u

static dm_mutex_t g_stTaskBatchSyncMu;
static bool_t g_bTaskBatchSyncMuOk = DM_FALSE;
static dm_async_st g_stTaskBatchSyncWake;
static bool_t g_bTaskBatchSyncWakeOk = DM_FALSE;
static bool_t g_bTaskBatchSyncWakeClosed = DM_FALSE;
static task_batch_sync_op_st g_astTaskBatchSyncQ[BF_TASK__BATCH_SYNC_Q_CAP];
static uint32 g_u32TaskBatchSyncHead = 0u;
static uint32 g_u32TaskBatchSyncTail = 0u;

static void task__on_batch_sync_wake_closed(dm_io dm_handle_st *pstH)
{
  (void)pstH;
  g_bTaskBatchSyncWakeClosed = DM_TRUE;
}

static void task__on_batch_sync_wake(dm_io dm_async_st *pstA)
{
  task_batch_sync_op_st astLocal[BF_TASK__BATCH_SYNC_Q_CAP];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  (void)pstA;
  if (DM_TRUE != g_bTaskBatchSyncMuOk)
  {
    return;
  }
  dm_mutex_lock(&g_stTaskBatchSyncMu);
  while ((g_u32TaskBatchSyncHead != g_u32TaskBatchSyncTail) && (u32Cnt < BF_TASK__BATCH_SYNC_Q_CAP))
  {
    astLocal[u32Cnt++] = g_astTaskBatchSyncQ[g_u32TaskBatchSyncHead];
    g_u32TaskBatchSyncHead = (g_u32TaskBatchSyncHead + 1u) % BF_TASK__BATCH_SYNC_Q_CAP;
  }
  dm_mutex_unlock(&g_stTaskBatchSyncMu);

  if (DM_TRUE != g_stTaskMgr.bInited)
  {
    return;
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (1u == astLocal[u32I].u8Op)
    {
      task__batch_timeout_disarm(astLocal[u32I].i64BatchID);
    }
    else if (2u == astLocal[u32I].u8Op)
    {
      task__batch_timeout_arm(astLocal[u32I].i64BatchID, astLocal[u32I].i64TimeoutMs);
    }
  }
}

void task__batch_sync_wake_init(void)
{
  task__batch_sync_wake_fini();
  g_u32TaskBatchSyncHead = 0u;
  g_u32TaskBatchSyncTail = 0u;
  g_bTaskBatchSyncWakeClosed = DM_FALSE;
  if (0 == dm_mutex_init(&g_stTaskBatchSyncMu))
  {
    g_bTaskBatchSyncMuOk = DM_TRUE;
  }
  if ((DM_TRUE == g_bTaskBatchSyncMuOk) &&
      (DM_OK == dm_async_init(dm_default_loop(), &g_stTaskBatchSyncWake, task__on_batch_sync_wake)))
  {
    dm_unref((dm_handle_st *)&g_stTaskBatchSyncWake);
    g_bTaskBatchSyncWakeOk = DM_TRUE;
  }
}

void task__batch_sync_wake_fini(void)
{
  if (DM_TRUE == g_bTaskBatchSyncWakeOk)
  {
    g_bTaskBatchSyncWakeClosed = DM_FALSE;
    if (!dm_is_closing((dm_handle_st *)&g_stTaskBatchSyncWake))
    {
      dm_close((dm_handle_st *)&g_stTaskBatchSyncWake, task__on_batch_sync_wake_closed);
    }
    while (DM_FALSE == g_bTaskBatchSyncWakeClosed)
    {
      if (0 == dm_run(dm_default_loop(), DM_RUN_NOWAIT))
      {
        break;
      }
    }
    g_bTaskBatchSyncWakeOk = DM_FALSE;
  }
  if (DM_TRUE == g_bTaskBatchSyncMuOk)
  {
    dm_mutex_lock(&g_stTaskBatchSyncMu);
    g_u32TaskBatchSyncHead = 0u;
    g_u32TaskBatchSyncTail = 0u;
    dm_mutex_unlock(&g_stTaskBatchSyncMu);
    dm_mutex_destroy(&g_stTaskBatchSyncMu);
    g_bTaskBatchSyncMuOk = DM_FALSE;
  }
}

void task__batch_sync_timer_op(dm_in uint8 u8Op, dm_in int64 i64BatchID, dm_in int64 i64TimeoutMs)
{
  uint32 u32Next = 0u;

  if ((0u == u8Op) || (i64BatchID <= 0) || (DM_TRUE != g_bTaskBatchSyncMuOk) ||
      (DM_TRUE != g_bTaskBatchSyncWakeOk))
  {
    return;
  }
  dm_mutex_lock(&g_stTaskBatchSyncMu);
  u32Next = (g_u32TaskBatchSyncTail + 1u) % BF_TASK__BATCH_SYNC_Q_CAP;
  if (u32Next != g_u32TaskBatchSyncHead)
  {
    g_astTaskBatchSyncQ[g_u32TaskBatchSyncTail].u8Op = u8Op;
    g_astTaskBatchSyncQ[g_u32TaskBatchSyncTail].i64BatchID = i64BatchID;
    g_astTaskBatchSyncQ[g_u32TaskBatchSyncTail].i64TimeoutMs = i64TimeoutMs;
    g_u32TaskBatchSyncTail = u32Next;
  }
  dm_mutex_unlock(&g_stTaskBatchSyncMu);
  (void)dm_async_send(&g_stTaskBatchSyncWake);
}

bool_t task__batch_timeout_mark_extended(dm_in int64 i64BatchID, dm_in int64 i64NewExpireMs)
{
  uint32 u32I = 0u;

  if (i64BatchID <= 0)
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_TASK__TIMEOUT_CACHE_MAX; u32I++)
  {
    if ((DM_TRUE == g_stTaskMgr.astBatchTimeouts[u32I].bUsed) &&
        (g_stTaskMgr.astBatchTimeouts[u32I].i64ID == i64BatchID))
    {
      if (DM_TRUE == g_stTaskMgr.astBatchTimeouts[u32I].bExtendedOnce)
      {
        return DM_FALSE;
      }
      g_stTaskMgr.astBatchTimeouts[u32I].bExtendedOnce = DM_TRUE;
      task__batch_timeout_arm(i64BatchID, i64NewExpireMs);
      return DM_TRUE;
    }
  }
  task__batch_timeout_arm(i64BatchID, i64NewExpireMs);
  for (u32I = 0u; u32I < BF_TASK__TIMEOUT_CACHE_MAX; u32I++)
  {
    if ((DM_TRUE == g_stTaskMgr.astBatchTimeouts[u32I].bUsed) &&
        (g_stTaskMgr.astBatchTimeouts[u32I].i64ID == i64BatchID))
    {
      g_stTaskMgr.astBatchTimeouts[u32I].bExtendedOnce = DM_TRUE;
      break;
    }
  }
  return DM_TRUE;
}
