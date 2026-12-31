/**
 ******************************************************************************
 * @file    bf_biz_task_stall.c
 * @brief   BF-695 C11 零 Token 假闲死巡检守卫（M5 task.stall.guard 60s PRIMARY_ONLY）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.task.stall"

#include "bf_biz_task_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_dfx_log.h"

#include "../../svc/push/bf_svc_push.h"
#include "../../svc/sched/bf_svc_sched.h"

#include <stdio.h>
#include <string.h>

#define BF_TASK_STALL_PERIOD_MS 60000u
#define BF_TASK_STALL_IDLE_MIN_DEFAULT_MS 300000ULL
#define BF_TASK_STALL_ACTIVE_WINDOW_MS (12LL * 3600LL * 1000LL)
#define BF_TASK_STALL_DEDUP_DEFAULT_MS 900000ULL
#define BF_TASK_STALL_SCAN_CAP 32u
#define BF_TASK_STALL_DEDUP_CAP 128u

typedef struct bf__task_stall_dedup_ent
{
  bool_t bUsed;
  int64 i64TaskID;
  int64 i64UpdatedMs;
  uint64 u64LastAlertMonoMs;
} bf__task_stall_dedup_ent_st;

typedef struct bf__task_stall_row
{
  int64 i64TaskID;
  char acTaskUID[BF_TASK_UID_CAP];
  int64 i64ProjID;
  int64 i64AssigneeBotID;
  int64 i64CreatorBotID;
  int64 i64BatchWakeBotID;
  int64 i64ProjMgrBotID;
  int64 i64UpdatedMs;
  char acStage[128];
  char acTitle[160];
} bf__task_stall_row_st;

typedef struct bf__task_stall_job
{
  int64 i64CutoffWallMs;
  int64 i64MinActiveWallMs;
  uint32 u32Count;
  bf__task_stall_row_st astRows[BF_TASK_STALL_SCAN_CAP];
} bf__task_stall_job_st;

static uint32 g_u32StallJobID = 0u;
static bool_t g_bStallInited = DM_FALSE;
static uint64 g_u64TaskBootMonoMs = 0u;
static uint64 g_u64StallIdleMinMs = BF_TASK_STALL_IDLE_MIN_DEFAULT_MS;
static uint64 g_u64StallDedupMs = BF_TASK_STALL_DEDUP_DEFAULT_MS;
static bool_t g_bStallScanInFlight = DM_FALSE;
static bf__task_stall_dedup_ent_st s_astStallDedup[BF_TASK_STALL_DEDUP_CAP];

static bool_t bf__task_stall_is_primary(void)
{
  bf_cluster_status_st stCl;
  memset(&stCl, 0, sizeof(stCl));
  if (DM_OK != bf_cluster_status_get(&stCl))
  {
    return DM_TRUE;
  }
  return ((BF_CROLE_PRIMARY == stCl.eRole) || (BF_CROLE_STANDALONE == stCl.eRole)) ? DM_TRUE
                                                                                   : DM_FALSE;
}

void bf_task_stall_configure(dm_in uint64 u64IdleMinMs, dm_in uint64 u64DedupMs)
{
  g_u64StallIdleMinMs = (u64IdleMinMs > 0u) ? u64IdleMinMs : BF_TASK_STALL_IDLE_MIN_DEFAULT_MS;
  g_u64StallDedupMs = (u64DedupMs > 0u) ? u64DedupMs : BF_TASK_STALL_DEDUP_DEFAULT_MS;
}

static bool_t bf__task_stall_dedup_hit(dm_in int64 i64TaskID, dm_in int64 i64UpdatedMs,
                                       dm_in uint64 u64NowMonoMs)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_TASK_STALL_DEDUP_CAP; u32I++)
  {
    bf__task_stall_dedup_ent_st *pstE = &s_astStallDedup[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64TaskID == i64TaskID))
    {
      if (pstE->i64UpdatedMs != i64UpdatedMs)
      {
        memset(pstE, 0, sizeof(*pstE));
        return DM_FALSE;
      }
      return ((u64NowMonoMs - pstE->u64LastAlertMonoMs) < g_u64StallDedupMs) ? DM_TRUE : DM_FALSE;
    }
  }
  return DM_FALSE;
}

static void bf__task_stall_dedup_mark(dm_in int64 i64TaskID, dm_in int64 i64UpdatedMs,
                                      dm_in uint64 u64NowMonoMs)
{
  uint32 u32I = 0u;
  uint32 u32Slot = 0u;
  uint64 u64Oldest = 0u;

  for (u32I = 0u; u32I < BF_TASK_STALL_DEDUP_CAP; u32I++)
  {
    if ((DM_TRUE == s_astStallDedup[u32I].bUsed) && (s_astStallDedup[u32I].i64TaskID == i64TaskID))
    {
      s_astStallDedup[u32I].i64UpdatedMs = i64UpdatedMs;
      s_astStallDedup[u32I].u64LastAlertMonoMs = u64NowMonoMs;
      return;
    }
    if (DM_FALSE == s_astStallDedup[u32I].bUsed)
    {
      u32Slot = u32I;
      break;
    }
    if ((0u == u32I) || (s_astStallDedup[u32I].u64LastAlertMonoMs < u64Oldest))
    {
      u64Oldest = s_astStallDedup[u32I].u64LastAlertMonoMs;
      u32Slot = u32I;
    }
  }
  s_astStallDedup[u32Slot].bUsed = DM_TRUE;
  s_astStallDedup[u32Slot].i64TaskID = i64TaskID;
  s_astStallDedup[u32Slot].i64UpdatedMs = i64UpdatedMs;
  s_astStallDedup[u32Slot].u64LastAlertMonoMs = u64NowMonoMs;
}

static int64 bf__task_stall_pick_supervisor(dm_in const bf__task_stall_row_st *pstR)
{
  if ((pstR->i64CreatorBotID > 0) && (pstR->i64CreatorBotID != pstR->i64AssigneeBotID))
  {
    return pstR->i64CreatorBotID;
  }
  if ((pstR->i64BatchWakeBotID > 0) && (pstR->i64BatchWakeBotID != pstR->i64AssigneeBotID))
  {
    return pstR->i64BatchWakeBotID;
  }
  if ((pstR->i64ProjMgrBotID > 0) && (pstR->i64ProjMgrBotID != pstR->i64AssigneeBotID))
  {
    return pstR->i64ProjMgrBotID;
  }
  return 0;
}

static bool_t bf__task_stall_bot_idle_long_enough(dm_in int64 i64BotID, dm_in uint64 u64NowMonoMs)
{
  bf_push_presence_st stPres;
  uint64 u64Since = g_u64TaskBootMonoMs;

  if ((NULL != g_stTaskMgr.stHooks.pfIsBotBusy) &&
      (DM_TRUE == g_stTaskMgr.stHooks.pfIsBotBusy(i64BotID, g_stTaskMgr.stHooks.pvUser)))
  {
    return DM_FALSE;
  }
  if (DM_TRUE == bf_chat_is_bot_handoff_busy(i64BotID))
  {
    return DM_FALSE;
  }
  if (DM_OK == push_presence_get(i64BotID, &stPres))
  {
    if (BF_BOT_ST_IDLE != stPres.eState)
    {
      return DM_FALSE;
    }
    if (stPres.u64StateChangedMonoMs > 0u)
    {
      u64Since = stPres.u64StateChangedMonoMs;
    }
  }
  if (u64NowMonoMs < u64Since)
  {
    return DM_FALSE;
  }
  return ((u64NowMonoMs - u64Since) >= g_u64StallIdleMinMs) ? DM_TRUE : DM_FALSE;
}

static int bf__task_stall_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__task_stall_job_st *pstJ = (bf__task_stall_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstJ))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT t.id, t.task_uid, t.proj_id, t.assignee_bot_id, t.creator_bot_id, "
                   "COALESCE(tb.wakeup_bot_id, 0), COALESCE(p.manager_bot_id, 0), "
                   "t.updated_ms, t.stage, t.title "
                   "FROM task_item t "
                   "JOIN chat_bot b ON b.id = t.assignee_bot_id "
                   "LEFT JOIN task_batch tb ON tb.id = t.batch_id "
                   "LEFT JOIN chat_proj p ON p.id = t.proj_id "
                   "WHERE t.status = 'TODO' "
                   "  AND t.assignee_bot_id > 0 "
                   "  AND b.retired_ms = 0 "
                   "  AND t.updated_ms <= ?1 "
                   "  AND t.updated_ms >= ?2 "
                   "  AND (t.upstream_id <= 0 OR EXISTS ("
                   "       SELECT 1 FROM task_item u WHERE u.id = t.upstream_id "
                   "       AND u.status IN ('ACCEPTED', 'DONE'))) "
                   "  AND NOT EXISTS ("
                   "       SELECT 1 FROM task_decision d WHERE d.bot_id = t.assignee_bot_id "
                   "       AND d.status = 'OPEN') "
                   "  AND NOT EXISTS ("
                   "       SELECT 1 FROM task_item c "
                   "       LEFT JOIN task_batch cb ON cb.id = c.batch_id "
                   "       WHERE c.proj_id = t.proj_id "
                   "         AND c.assignee_bot_id != t.assignee_bot_id "
                   "         AND c.status IN ('TODO', 'DOING', 'REVIEW') "
                   "         AND (c.creator_bot_id = t.assignee_bot_id "
                   "              OR cb.wakeup_bot_id = t.assignee_bot_id)) "
                   "ORDER BY t.updated_ms DESC LIMIT 32;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64CutoffWallMs);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64MinActiveWallMs);
  while ((DM_DB_ROW == dm_db_step(pstStmt)) && (pstJ->u32Count < BF_TASK_STALL_SCAN_CAP))
  {
    bf__task_stall_row_st *pstR = &pstJ->astRows[pstJ->u32Count++];
    pstR->i64TaskID = dm_db_col_int64(pstStmt, 0);
    task__copy_str(pstR->acTaskUID, sizeof(pstR->acTaskUID), dm_db_col_text(pstStmt, 1));
    pstR->i64ProjID = dm_db_col_int64(pstStmt, 2);
    pstR->i64AssigneeBotID = dm_db_col_int64(pstStmt, 3);
    pstR->i64CreatorBotID = dm_db_col_int64(pstStmt, 4);
    pstR->i64BatchWakeBotID = dm_db_col_int64(pstStmt, 5);
    pstR->i64ProjMgrBotID = dm_db_col_int64(pstStmt, 6);
    pstR->i64UpdatedMs = dm_db_col_int64(pstStmt, 7);
    task__copy_str(pstR->acStage, sizeof(pstR->acStage), dm_db_col_text(pstStmt, 8));
    task__copy_str(pstR->acTitle, sizeof(pstR->acTitle), dm_db_col_text(pstStmt, 9));
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static void bf__task_stall_db_done(dm_in int iDbRc, dm_io void *pvUser)
{
  bf__task_stall_job_st *pstJ = (bf__task_stall_job_st *)pvUser;
  uint64 u64NowMono = (uint64)bf_now_mono_ms();
  int64 i64Bucket15m = (g_u64StallDedupMs > 0u) ? (bf_now_utc_ms() / (int64)g_u64StallDedupMs) : 0;
  uint32 u32I = 0u;

  g_bStallScanInFlight = DM_FALSE;
  if (NULL == pstJ)
  {
    return;
  }
  if ((DM_OK != iDbRc) || (0u == pstJ->u32Count) || (DM_FALSE == g_stTaskMgr.bInited) ||
      (DM_FALSE == bf__task_stall_is_primary()))
  {
    dm_free_tag(pstJ);
    return;
  }
  for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
  {
    const bf__task_stall_row_st *pstR = &pstJ->astRows[u32I];
    int64 i64Sup = 0;
    char acClientMsgID[96];
    char acMsg[512];

    if ((pstR->i64ProjID <= 0) || (pstR->i64AssigneeBotID <= 0) ||
        (DM_TRUE == bf_task_is_proj_paused(pstR->i64ProjID, NULL, 0u)) ||
        (DM_TRUE == bf_task_is_task_paused(pstR->i64TaskID, NULL, 0u)) ||
        (DM_TRUE == bf_task_is_bot_paused(pstR->i64AssigneeBotID, NULL, 0u)) ||
        (('\0' != pstR->acStage[0]) &&
         (DM_TRUE == bf_task_is_stage_paused(pstR->i64ProjID, pstR->acStage, NULL, 0u))))
    {
      continue;
    }
    if (DM_FALSE == bf__task_stall_bot_idle_long_enough(pstR->i64AssigneeBotID, u64NowMono))
    {
      continue;
    }
    if (DM_TRUE == bf__task_stall_dedup_hit(pstR->i64TaskID, pstR->i64UpdatedMs, u64NowMono))
    {
      continue;
    }
    i64Sup = bf__task_stall_pick_supervisor(pstR);
    if ((i64Sup <= 0) || (i64Sup == pstR->i64AssigneeBotID))
    {
      continue;
    }
    bf__task_stall_dedup_mark(pstR->i64TaskID, pstR->i64UpdatedMs, u64NowMono);
    (void)snprintf(acClientMsgID, sizeof(acClientMsgID), "stall:%lld:%lld",
                   (long long)pstR->i64TaskID, (long long)i64Bucket15m);
    (void)snprintf(acMsg, sizeof(acMsg),
                   "[STALL_GUARD #%lld uid=%s] Assignee=#%lld IDLE>=%us with unblocked TODO "
                   "(0 active children): %s",
                   (long long)pstR->i64TaskID, pstR->acTaskUID, (long long)pstR->i64AssigneeBotID,
                   (unsigned)(g_u64StallIdleMinMs / 1000u), pstR->acTitle);
    bf__task_wake_bot_pair_or_dm_ex(pstR->i64ProjID, pstR->i64AssigneeBotID, i64Sup, acMsg,
                                    acClientMsgID);
  }
  dm_free_tag(pstJ);
}

int bf_task_stall_sweep_now(void)
{
  bf__task_stall_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((DM_FALSE == g_stTaskMgr.bInited) || (DM_FALSE == bf__task_stall_is_primary()) ||
      (DM_TRUE == g_bStallScanInFlight))
  {
    return DM_OK;
  }
  pstJ = (bf__task_stall_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  {
    int64 i64NowWall = bf_now_utc_ms();
    pstJ->i64CutoffWallMs = i64NowWall - (int64)g_u64StallIdleMinMs;
    pstJ->i64MinActiveWallMs = (i64NowWall > BF_TASK_STALL_ACTIVE_WINDOW_MS)
                                   ? (i64NowWall - BF_TASK_STALL_ACTIVE_WINDOW_MS)
                                   : 0;
  }
  g_bStallScanInFlight = DM_TRUE;
  iRc = dm_db_submit(bf__task_stall_db_job, bf__task_stall_db_done, pstJ);
  if (DM_OK != iRc)
  {
    g_bStallScanInFlight = DM_FALSE;
    dm_free_tag(pstJ);
  }
  return iRc;
}

static void bf_task_stall_on_tick(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  (void)pstCtx;
  (void)pvUser;
  (void)bf_task_stall_sweep_now();
}

int bf_task_stall_ensure_armed(void)
{
  bf_sched_job_req_st stReq;
  uint32 u32JobID = 0u;
  int iRc = DM_OK;

  if (0u != g_u32StallJobID)
  {
    (void)sched_cancel(g_u32StallJobID);
    g_u32StallJobID = 0u;
  }
  (void)sched_cancel_key("task.stall.guard");
  if ((DM_FALSE == g_stTaskMgr.bInited) || (DM_FALSE == g_bStallInited) ||
      (DM_FALSE == bf__task_stall_is_primary()))
  {
    return DM_OK;
  }
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = "task.stall.guard";
  stReq.eScope = BF_SCHED_SCOPE_PRIMARY_ONLY;
  stReq.u32DelayMs = BF_TASK_STALL_PERIOD_MS;
  stReq.u32RepeatMs = BF_TASK_STALL_PERIOD_MS;
  stReq.pfCb = bf_task_stall_on_tick;
  iRc = sched_schedule(&stReq, &u32JobID);
  if (DM_OK == iRc)
  {
    g_u32StallJobID = u32JobID;
  }
  return iRc;
}

void bf_task_stall_init(void)
{
  g_bStallInited = DM_TRUE;
  g_u64TaskBootMonoMs = (uint64)bf_now_mono_ms();
  g_bStallScanInFlight = DM_FALSE;
  memset(s_astStallDedup, 0, sizeof(s_astStallDedup));
}

void bf_task_stall_fini(void)
{
  if (0u != g_u32StallJobID)
  {
    (void)sched_cancel(g_u32StallJobID);
    g_u32StallJobID = 0u;
  }
  (void)sched_cancel_key("task.stall.guard");
  g_bStallInited = DM_FALSE;
  g_bStallScanInFlight = DM_FALSE;
  memset(s_astStallDedup, 0, sizeof(s_astStallDedup));
}
