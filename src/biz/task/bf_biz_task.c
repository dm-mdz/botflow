/**
 ******************************************************************************
 * @file    bf_biz_task.c
 * @brief   B3 任务看板与并行批次核心实现（5 表幂等迁移、完整状态机、DAG 防环、
 *          上游未验收硬拦、验收原子解锁下游、ALL/QUORUM 栅栏原子累加与超时收口）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.task"

#include "bf_biz_task_ddl_inc.h"
#include "bf_biz_task_priv.h"
#include "biz/chat/bf_biz_chat.h"

#include "../../svc/push/bf_svc_push.h"
#include "../../svc/sync/bf_svc_sync.h"

#include <stdio.h>
#include <string.h>

bf__task_mgr_st g_stTaskMgr;

/* ======================== 通用基础工具 ======================== */

size_t task__utf8_trunc_len(dm_in const char *pcStr, dm_in size_t uMaxBytes)
{
  size_t uLen = 0u;

  if (NULL == pcStr)
  {
    return 0u;
  }
  uLen = strlen(pcStr);
  if (uLen <= uMaxBytes)
  {
    return uLen;
  }
  uLen = uMaxBytes;
  while ((uLen > 0u) && (0x80u == (((unsigned char)pcStr[uLen]) & 0xC0u)))
  {
    uLen--;
  }
  return uLen;
}

void task__copy_str(dm_out char *pcDst, dm_in size_t uCap, dm_in const char *pcSrc)
{
  size_t uLen = 0u;

  if ((NULL == pcDst) || (0u == uCap))
  {
    return;
  }
  if (NULL == pcSrc)
  {
    pcDst[0] = '\0';
    return;
  }
  uLen = task__utf8_trunc_len(pcSrc, uCap - 1u);
  if (uLen > 0u)
  {
    memcpy(pcDst, pcSrc, uLen);
  }
  pcDst[uLen] = '\0';
}

size_t task__trim_copy(dm_out char *pcDst, dm_in size_t uCap, dm_in const char *pcSrc)
{
  size_t uStart = 0u;
  size_t uEnd = 0u;
  size_t uLen = 0u;

  if ((NULL == pcDst) || (0u == uCap))
  {
    return 0u;
  }
  pcDst[0] = '\0';
  if (NULL == pcSrc)
  {
    return 0u;
  }
  uEnd = strlen(pcSrc);
  while ((uStart < uEnd) && ((' ' == pcSrc[uStart]) || ('\t' == pcSrc[uStart]) ||
                             ('\r' == pcSrc[uStart]) || ('\n' == pcSrc[uStart])))
  {
    uStart++;
  }
  while ((uEnd > uStart) && ((' ' == pcSrc[uEnd - 1u]) || ('\t' == pcSrc[uEnd - 1u]) ||
                             ('\r' == pcSrc[uEnd - 1u]) || ('\n' == pcSrc[uEnd - 1u])))
  {
    uEnd--;
  }
  uLen = uEnd - uStart;
  if (uLen >= uCap)
  {
    uLen = task__utf8_trunc_len(pcSrc + uStart, uCap - 1u);
  }
  if (uLen > 0u)
  {
    memcpy(pcDst, pcSrc + uStart, uLen);
  }
  pcDst[uLen] = '\0';
  return uLen;
}

bool_t task__utf8_valid(dm_in const char *pcStr, dm_in size_t uLen)
{
  size_t uI = 0u;

  if (NULL == pcStr)
  {
    return DM_FALSE;
  }
  while (uI < uLen)
  {
    unsigned char c0 = (unsigned char)pcStr[uI];
    if (c0 < 0x80u)
    {
      uI += 1u;
    }
    else if ((c0 >= 0xC2u) && (c0 <= 0xDFu))
    {
      if (((uI + 1u) >= uLen) || (((unsigned char)pcStr[uI + 1u] & 0xC0u) != 0x80u))
      {
        return DM_FALSE;
      }
      uI += 2u;
    }
    else if ((c0 >= 0xE0u) && (c0 <= 0xEFu))
    {
      unsigned char c1 = 0u;
      unsigned char c2 = 0u;
      if ((uI + 2u) >= uLen)
      {
        return DM_FALSE;
      }
      c1 = (unsigned char)pcStr[uI + 1u];
      c2 = (unsigned char)pcStr[uI + 2u];
      if (((c1 & 0xC0u) != 0x80u) || ((c2 & 0xC0u) != 0x80u))
      {
        return DM_FALSE;
      }
      if (((0xE0u == c0) && (c1 < 0xA0u)) || ((0xEDu == c0) && (c1 >= 0xA0u)))
      {
        return DM_FALSE;
      }
      uI += 3u;
    }
    else if ((c0 >= 0xF0u) && (c0 <= 0xF4u))
    {
      unsigned char c1 = 0u;
      unsigned char c2 = 0u;
      unsigned char c3 = 0u;
      if ((uI + 3u) >= uLen)
      {
        return DM_FALSE;
      }
      c1 = (unsigned char)pcStr[uI + 1u];
      c2 = (unsigned char)pcStr[uI + 2u];
      c3 = (unsigned char)pcStr[uI + 3u];
      if (((c1 & 0xC0u) != 0x80u) || ((c2 & 0xC0u) != 0x80u) || ((c3 & 0xC0u) != 0x80u))
      {
        return DM_FALSE;
      }
      if (((0xF0u == c0) && (c1 < 0x90u)) || ((0xF4u == c0) && (c1 >= 0x90u)))
      {
        return DM_FALSE;
      }
      uI += 4u;
    }
    else
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

void task__gen_uid(dm_in const char *pcPrefix, dm_out char *pcOut, dm_in size_t uCap)
{
  uint8 au8R[12];

  memset(au8R, 0, sizeof(au8R));
  (void)dm_crypto_random(au8R, sizeof(au8R));
  (void)snprintf(pcOut, uCap, "%s_%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x",
                 (NULL != pcPrefix) ? pcPrefix : "tk", (unsigned)au8R[0], (unsigned)au8R[1],
                 (unsigned)au8R[2], (unsigned)au8R[3], (unsigned)au8R[4], (unsigned)au8R[5],
                 (unsigned)au8R[6], (unsigned)au8R[7], (unsigned)au8R[8], (unsigned)au8R[9],
                 (unsigned)au8R[10], (unsigned)au8R[11]);
}

void task__emit_event(dm_in uint16 u16TopicID, dm_in const char *pcEvent, dm_in int64 i64ID,
                      dm_in int64 i64ProjID)
{
  char acJson[320];
  const char *pcEv = (NULL != pcEvent) ? pcEvent : "updated";
  int iLen = 0;

  iLen = snprintf(acJson, sizeof(acJson),
                  "{\"event\":\"%s\",\"kind\":\"%s\",\"id\":%lld,\"proj_id\":%lld}", pcEv, pcEv,
                  (long long)i64ID, (long long)i64ProjID);
  if ((iLen > 0) && ((size_t)iLen < sizeof(acJson)))
  {
    (void)push_emit(u16TopicID, pcEv, acJson, (uint32)iLen);
  }
}

void task__dispatch_notify_hook(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                                dm_in int64 i64AssigneeBotID, dm_in int64 i64CreatorBotID,
                                dm_in const char *pcStage, dm_in const char *pcTitle,
                                dm_in const char *pcDesc, dm_in const char *pcAcceptCriteria)
{
  if ((i64TaskID <= 0) || (i64AssigneeBotID <= 0))
  {
    return;
  }
  if ((DM_TRUE == bf_task_is_proj_paused(i64ProjID, NULL, 0u)) ||
      (DM_TRUE == bf_task_is_bot_paused(i64AssigneeBotID, NULL, 0u)) ||
      (DM_TRUE == bf_task_is_task_paused(i64TaskID, NULL, 0u)) ||
      ((NULL != pcStage) && ('\0' != pcStage[0]) &&
       (DM_TRUE == bf_task_is_stage_paused(i64ProjID, pcStage, NULL, 0u))))
  {
    return;
  }
  g_stTaskMgr.i64CurTaskCreatorBotID = i64CreatorBotID;
  if (NULL != g_stTaskMgr.stHooks.pfOnTaskDispatchedDetail)
  {
    g_stTaskMgr.stHooks.pfOnTaskDispatchedDetail(i64TaskID, i64ProjID, i64AssigneeBotID, pcTitle,
                                                 pcDesc, pcAcceptCriteria,
                                                 g_stTaskMgr.stHooks.pvUser);
  }
  else if (NULL != g_stTaskMgr.stHooks.pfOnTaskDispatched)
  {
    g_stTaskMgr.stHooks.pfOnTaskDispatched(i64TaskID, i64ProjID, i64AssigneeBotID, pcTitle,
                                           g_stTaskMgr.stHooks.pvUser);
  }
  g_stTaskMgr.i64CurTaskCreatorBotID = 0;
}

const char *task__norm_status(dm_in const char *pcRaw)
{
  if (NULL == pcRaw)
  {
    return NULL;
  }
  if (0 == strcmp(pcRaw, "OPEN"))
  {
    return "TODO";
  }
  if (0 == strcmp(pcRaw, "IN_PROGRESS"))
  {
    return "DOING";
  }
  if (0 == strcmp(pcRaw, "DONE"))
  {
    return "ACCEPTED";
  }
  return pcRaw;
}

bool_t task__status_valid(dm_in const char *pcStatus)
{
  const char *pcNorm = task__norm_status(pcStatus);
  if (NULL == pcNorm)
  {
    return DM_FALSE;
  }
  return ((0 == strcmp(pcNorm, "TODO")) || (0 == strcmp(pcNorm, "DOING")) ||
          (0 == strcmp(pcNorm, "REVIEW")) || (0 == strcmp(pcNorm, "ACCEPTED")) ||
          (0 == strcmp(pcNorm, "BLOCKED")))
             ? DM_TRUE
             : DM_FALSE;
}

/* ======================== 生命周期管理 ======================== */

static bool_t task__table_has_col_init(dm_in dm_db_st *pstDb, dm_in const char *pcTable,
                                       dm_in const char *pcCol)
{
  char acSql[128];
  dm_stmt_st *pstS = NULL;
  bool_t bHas = DM_FALSE;

  (void)snprintf(acSql, sizeof(acSql), "PRAGMA table_info(%s);", pcTable);
  if (DM_OK == dm_db_prep(pstDb, acSql, &pstS))
  {
    while (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcName = dm_db_col_text(pstS, 1);
      if ((NULL != pcName) && (0 == strcmp(pcName, pcCol)))
      {
        bHas = DM_TRUE;
        break;
      }
    }
    dm_db_finalize(pstS);
  }
  return bHas;
}

static void task__ensure_w2_columns_init(dm_in dm_db_st *pstDb)
{
  typedef struct col_mig
  {
    const char *pcTable;
    const char *pcCol;
    const char *pcAlter;
  } col_mig_st;
  static const col_mig_st s_astMigs[] = {
      {"task_schedule", "timezone",
       "ALTER TABLE task_schedule ADD COLUMN timezone TEXT NOT NULL DEFAULT '';"},
      {"task_schedule", "last_status",
       "ALTER TABLE task_schedule ADD COLUMN last_status TEXT NOT NULL DEFAULT '';"},
      {"task_schedule", "last_error",
       "ALTER TABLE task_schedule ADD COLUMN last_error TEXT NOT NULL DEFAULT '';"},
      {"task_schedule", "run_count",
       "ALTER TABLE task_schedule ADD COLUMN run_count INTEGER NOT NULL DEFAULT 0;"},
      {"task_schedule", "skip_count",
       "ALTER TABLE task_schedule ADD COLUMN skip_count INTEGER NOT NULL DEFAULT 0;"},
      {"task_batch", "review_woken",
       "ALTER TABLE task_batch ADD COLUMN review_woken INTEGER NOT NULL DEFAULT 0;"},
      {"task_item", "creator_bot_id",
       "ALTER TABLE task_item ADD COLUMN creator_bot_id INTEGER NOT NULL DEFAULT 0;"}};
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < ARRAY_SIZE(s_astMigs); u32I++)
  {
    if (DM_FALSE == task__table_has_col_init(pstDb, s_astMigs[u32I].pcTable, s_astMigs[u32I].pcCol))
    {
      (void)dm_db_exec(pstDb, s_astMigs[u32I].pcAlter);
    }
  }
}

int bf_biz_task_init(dm_in const bf_biz_task_hooks_st *pstHooks)
{
  dm_db_st *pstInitDb = NULL;
  int iRc = DM_OK;

  memset(&g_stTaskMgr, 0, sizeof(g_stTaskMgr));
  task_tz__init();
  task__batch_sync_wake_init();
  task__dec_sync_init();
  if (NULL != pstHooks)
  {
    g_stTaskMgr.stHooks = *pstHooks;
    g_stTaskMgr.pvProgressUser = pstHooks->pvUser;
  }

  pstInitDb = dm_db_init_handle();
  if (NULL != pstInitDb)
  {
    iRc = dm_db_migrate(pstInitDb, "biz_task", g_apcTaskMigSqls,
                        (uint32)ARRAY_SIZE(g_apcTaskMigSqls));
    if (DM_OK != iRc)
    {
      task__batch_sync_wake_fini();
      task_tz__fini();
      return iRc;
    }
    task__ensure_w2_columns_init(pstInitDb);
    task__migrate_pause_uid_v2_init(pstInitDb);
    (void)task__preload_sched_and_pause_init(pstInitDb);
    task__pause_preload_uid_init(pstInitDb);
  }
  task__sync_register();
  g_stTaskMgr.bInited = DM_TRUE;
  return DM_OK;
}

void bf_biz_task_fini(void)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_TASK__SCHED_CACHE_MAX; u32I++)
  {
    if (DM_TRUE == g_stTaskMgr.astScheds[u32I].bUsed)
    {
      task__sched_disarm_one(g_stTaskMgr.astScheds[u32I].i64ID);
    }
  }
  for (u32I = 0u; u32I < BF_TASK__TIMEOUT_CACHE_MAX; u32I++)
  {
    if (DM_TRUE == g_stTaskMgr.astDecTimeouts[u32I].bUsed)
    {
      task__dec_timeout_disarm(g_stTaskMgr.astDecTimeouts[u32I].i64ID);
    }
    if (DM_TRUE == g_stTaskMgr.astBatchTimeouts[u32I].bUsed)
    {
      task__batch_timeout_disarm(g_stTaskMgr.astBatchTimeouts[u32I].i64ID);
    }
  }
  bf__task_idle_guard_fini();
  task__dec_sync_fini();
  task__batch_sync_wake_fini();
  task_tz__fini();
  memset(&g_stTaskMgr, 0, sizeof(g_stTaskMgr));
}

void bf_task_set_bot_progress_hook(dm_in bf_task_is_bot_making_progress_fn pfFn, dm_io void *pvUser)
{
  g_stTaskMgr.stHooks.pfIsBotMakingProgress = pfFn;
  g_stTaskMgr.pvProgressUser = pvUser;
}

/* ======================== DB 侧 DAG 防环与上游状态核验 ======================== */

static int task__check_dag_acyclic_db(dm_in dm_db_st *pstDb, dm_in int64 i64SelfID,
                                      dm_in int64 i64ProjID, dm_in int64 i64UpstreamID)
{
  int64 i64Cur = i64UpstreamID;
  uint32 u32Hops = 0u;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if (i64UpstreamID <= 0)
  {
    return DM_OK;
  }
  if ((i64SelfID > 0) && (i64UpstreamID == i64SelfID))
  {
    return BF_TASK_E_CYCLE;
  }

  for (u32Hops = 0u; u32Hops < BF_TASK_DAG_MAX_HOPS; u32Hops++)
  {
    int64 i64UpProj = 0;
    int64 i64Next = 0;

    if (0 == i64Cur)
    {
      return DM_OK;
    }
    if ((i64SelfID > 0) && (i64Cur == i64SelfID))
    {
      return BF_TASK_E_CYCLE;
    }
    iRc = dm_db_prep(pstDb, "SELECT proj_id, upstream_id FROM task_item WHERE id=?1;", &pstStmt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_int64(pstStmt, 1, i64Cur);
    iRc = dm_db_step(pstStmt);
    if (DM_DB_ROW != iRc)
    {
      dm_db_finalize(pstStmt);
      if (0u == u32Hops)
      {
        return (DM_OK == iRc) ? BF_TASK_E_NOT_FOUND : iRc;
      }
      return (DM_OK == iRc) ? DM_OK : iRc;
    }
    i64UpProj = dm_db_col_int64(pstStmt, 0);
    i64Next = dm_db_col_int64(pstStmt, 1);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;

    if ((0u == u32Hops) && (i64UpProj != i64ProjID))
    {
      return DM_INVALID;
    }
    i64Cur = i64Next;
  }

  return BF_TASK_E_CYCLE;
}

int task__check_upstream_accepted_db(dm_in dm_db_st *pstDb, dm_in int64 i64UpstreamID)
{
  dm_stmt_st *pstStmt = NULL;
  char acSt[16];
  int iRc = DM_OK;

  if (i64UpstreamID <= 0)
  {
    return DM_OK;
  }
  memset(acSt, 0, sizeof(acSt));
  iRc = dm_db_prep(pstDb, "SELECT status FROM task_item WHERE id=?1;", &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64UpstreamID);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    task__copy_str(acSt, sizeof(acSt), dm_db_col_text(pstStmt, 0));
  }
  dm_db_finalize(pstStmt);
  if (DM_DB_ROW != iRc)
  {
    return (DM_OK == iRc) ? BF_TASK_E_UPSTREAM_OPEN : iRc;
  }
  return (0 == strcmp(acSt, "ACCEPTED")) ? DM_OK : BF_TASK_E_UPSTREAM_OPEN;
}

void task__fill_item_from_stmt_db(dm_in dm_stmt_st *pstStmt, dm_out bf_task_item_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->i64ID = dm_db_col_int64(pstStmt, 0);
  task__copy_str(pstOut->acTaskUID, sizeof(pstOut->acTaskUID), dm_db_col_text(pstStmt, 1));
  pstOut->i64ProjID = dm_db_col_int64(pstStmt, 2);
  pstOut->i64BatchID = dm_db_col_int64(pstStmt, 3);
  pstOut->i64UpstreamID = dm_db_col_int64(pstStmt, 4);
  pstOut->i64AssigneeBotID = dm_db_col_int64(pstStmt, 5);
  task__copy_str(pstOut->acStage, sizeof(pstOut->acStage), dm_db_col_text(pstStmt, 6));
  task__copy_str(pstOut->acTitle, sizeof(pstOut->acTitle), dm_db_col_text(pstStmt, 7));
  task__copy_str(pstOut->acDesc, sizeof(pstOut->acDesc), dm_db_col_text(pstStmt, 8));
  task__copy_str(pstOut->acAcceptCriteria, sizeof(pstOut->acAcceptCriteria),
                 dm_db_col_text(pstStmt, 9));
  task__copy_str(pstOut->acStatus, sizeof(pstOut->acStatus), dm_db_col_text(pstStmt, 10));
  pstOut->i32ProgressPct = dm_db_col_int(pstStmt, 11);
  task__copy_str(pstOut->acSubmitNote, sizeof(pstOut->acSubmitNote), dm_db_col_text(pstStmt, 12));
  task__copy_str(pstOut->acRejectReason, sizeof(pstOut->acRejectReason),
                 dm_db_col_text(pstStmt, 13));
  pstOut->i32RejectCount = dm_db_col_int(pstStmt, 14);
  pstOut->i64CreatedMs = dm_db_col_int64(pstStmt, 15);
  pstOut->i64UpdatedMs = dm_db_col_int64(pstStmt, 16);
  pstOut->i64CreatorBotID = dm_db_col_int64(pstStmt, 17);
}

void task__attach_pause_info_db(dm_in dm_db_st *pstDb, dm_io bf_task_item_st *pstItem)
{
  dm_stmt_st *pstStmt = NULL;
  char acTaskKey[32];
  char acBotKey[32];
  char acStageKey[160];

  (void)snprintf(acTaskKey, sizeof(acTaskKey), "%lld", (long long)pstItem->i64ID);
  (void)snprintf(acBotKey, sizeof(acBotKey), "%lld", (long long)pstItem->i64AssigneeBotID);
  (void)snprintf(acStageKey, sizeof(acStageKey), "%lld:%s", (long long)pstItem->i64ProjID,
                 pstItem->acStage);

  if (DM_OK !=
      dm_db_prep(
          pstDb,
          "SELECT reason FROM task_pause WHERE "
          "(scope_type='task' AND scope_id=?1) OR "
          "(scope_type='bot' AND scope_id=?2) OR "
          "(scope_type='stage' AND scope_id=?3) OR "
          "(scope_type='project' AND proj_id=?4) "
          "ORDER BY CASE scope_type WHEN 'task' THEN 1 WHEN 'bot' THEN 2 WHEN 'stage' THEN 3 "
          "ELSE 4 END LIMIT 1;",
          &pstStmt))
  {
    return;
  }
  (void)dm_db_bind_text(pstStmt, 1, acTaskKey, -1);
  (void)dm_db_bind_text(pstStmt, 2, acBotKey, -1);
  (void)dm_db_bind_text(pstStmt, 3, acStageKey, -1);
  (void)dm_db_bind_int64(pstStmt, 4, pstItem->i64ProjID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    pstItem->bPaused = DM_TRUE;
    task__copy_str(pstItem->acPauseReason, sizeof(pstItem->acPauseReason),
                   dm_db_col_text(pstStmt, 0));
  }
  dm_db_finalize(pstStmt);
}

int task__read_one_db(dm_in dm_db_st *pstDb, dm_in int64 i64TaskID, dm_out bf_task_item_st *pstOut)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(
      pstDb,
      "SELECT id, task_uid, proj_id, batch_id, upstream_id, assignee_bot_id, stage, title, "
      "description, accept_criteria, status, progress_pct, submit_note, reject_reason, "
      "reject_count, created_ms, updated_ms, creator_bot_id FROM task_item WHERE id=?1;",
      &pstStmt);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64TaskID);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    task__fill_item_from_stmt_db(pstStmt, pstOut);
    dm_db_finalize(pstStmt);
    task__attach_pause_info_db(pstDb, pstOut);
    return DM_OK;
  }
  dm_db_finalize(pstStmt);
  return (DM_OK == iRc) ? BF_TASK_E_NOT_FOUND : iRc;
}

/* ======================== 任务创建 ======================== */

typedef struct task_create_job
{
  int64 i64ProjID;
  int64 i64BatchID;
  int64 i64UpstreamID;
  int64 i64AssigneeBotID;
  int64 i64CreatorBotID;
  char acTaskUID[BF_TASK_UID_CAP];
  char acStage[128];
  char acTitle[256];
  char *pcDesc;
  char *pcCriteria;
  int64 i64NowMs;
  bool_t bCanDispatchNow;
  bf_task_create_res_st stRes;
  bf_task_create_cb pfDone;
  void *pvUser;
} task_create_job_st;

static int task__create_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_create_job_st *pstJ = (task_create_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }

  /* 1. 若追加到已有并行批次，强检批次状态仍为 OPEN（已关闭返 BF_TASK_E_BATCH_CLOSED） */
  if (pstJ->i64BatchID > 0)
  {
    char acBSt[16];
    int64 i64BProj = 0;

    memset(acBSt, 0, sizeof(acBSt));
    iRc = dm_db_prep(pstDb, "SELECT proj_id, status FROM task_batch WHERE id=?1;", &pstStmt);
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BatchID);
    iRc = dm_db_step(pstStmt);
    if (DM_DB_ROW == iRc)
    {
      i64BProj = dm_db_col_int64(pstStmt, 0);
      task__copy_str(acBSt, sizeof(acBSt), dm_db_col_text(pstStmt, 1));
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
    if (DM_DB_ROW != iRc)
    {
      dm_db_rollback(pstDb);
      return (DM_OK == iRc) ? BF_TASK_E_NOT_FOUND : iRc;
    }
    if (i64BProj != pstJ->i64ProjID)
    {
      dm_db_rollback(pstDb);
      return DM_INVALID;
    }
    if (0 != strcmp(acBSt, "OPEN"))
    {
      dm_db_rollback(pstDb);
      return BF_TASK_E_BATCH_CLOSED;
    }
  }

  /* 2. DAG 上游校验 */
  if (pstJ->i64UpstreamID > 0)
  {
    iRc = task__check_dag_acyclic_db(pstDb, 0, pstJ->i64ProjID, pstJ->i64UpstreamID);
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
    pstJ->bCanDispatchNow = (DM_OK == task__check_upstream_accepted_db(pstDb, pstJ->i64UpstreamID))
                                ? DM_TRUE
                                : DM_FALSE;
  }
  else
  {
    pstJ->bCanDispatchNow = DM_TRUE;
  }

  /* 3. 写入 task_item */
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO task_item("
      "task_uid, proj_id, batch_id, upstream_id, assignee_bot_id, stage, title, description, "
      "accept_criteria, status, progress_pct, created_ms, updated_ms, creator_bot_id) "
      "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, 'TODO', 0, ?10, ?10, ?11);",
      &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pstJ->acTaskUID, -1);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ProjID);
  (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64BatchID);
  (void)dm_db_bind_int64(pstStmt, 4, pstJ->i64UpstreamID);
  (void)dm_db_bind_int64(pstStmt, 5, pstJ->i64AssigneeBotID);
  (void)dm_db_bind_text(pstStmt, 6, pstJ->acStage, -1);
  (void)dm_db_bind_text(pstStmt, 7, pstJ->acTitle, -1);
  (void)dm_db_bind_text(pstStmt, 8, (NULL != pstJ->pcDesc) ? pstJ->pcDesc : "", -1);
  (void)dm_db_bind_text(pstStmt, 9, (NULL != pstJ->pcCriteria) ? pstJ->pcCriteria : "", -1);
  (void)dm_db_bind_int64(pstStmt, 10, pstJ->i64NowMs);
  (void)dm_db_bind_int64(pstStmt, 11, pstJ->i64CreatorBotID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  pstJ->stRes.i64ID = dm_db_last_rowid(pstDb);
  task__copy_str(pstJ->stRes.acTaskUID, sizeof(pstJ->stRes.acTaskUID), pstJ->acTaskUID);
  task__copy_str(pstJ->stRes.acStatus, sizeof(pstJ->stRes.acStatus), "TODO");

  if (pstJ->i64BatchID > 0)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE task_batch SET total_cnt=total_cnt+1, updated_ms=?1 "
                     "WHERE id=?2 AND status='OPEN';",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64NowMs);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64BatchID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      if ((DM_OK == iRc) && (1 != dm_db_changes(pstDb)))
      {
        iRc = BF_TASK_E_BATCH_CLOSED;
      }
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

static void task__create_done(dm_in int iRc, dm_io void *pvUser)
{
  task_create_job_st *pstJ = (task_create_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    if (DM_TRUE == pstJ->bCanDispatchNow)
    {
      bf_chat_reset_proj_pingpong(pstJ->i64ProjID, DM_TRUE);
      task__dispatch_notify_hook(pstJ->stRes.i64ID, pstJ->i64ProjID, pstJ->i64AssigneeBotID,
                                 pstJ->i64CreatorBotID, pstJ->acStage, pstJ->acTitle,
                                 (NULL != pstJ->pcDesc) ? pstJ->pcDesc : "",
                                 (NULL != pstJ->pcCriteria) ? pstJ->pcCriteria : "");
    }
    (void)sync_notify_change("task", pstJ->stRes.acTaskUID, NULL);
    task__emit_event(BF_TASK__TOPIC_TASK, "task_created", pstJ->stRes.i64ID, pstJ->i64ProjID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  if (NULL != pstJ->pcDesc)
  {
    dm_free_tag(pstJ->pcDesc);
  }
  if (NULL != pstJ->pcCriteria)
  {
    dm_free_tag(pstJ->pcCriteria);
  }
  dm_free_tag(pstJ);
}

int bf_task_create(dm_in const bf_task_create_req_st *pstReq, dm_in bf_task_create_cb pfDone,
                   dm_io void *pvUser)
{
  task_create_job_st *pstJ = NULL;
  char acTitle[256];
  size_t uTitleLen = 0u;
  int iRc = DM_OK;

  if ((NULL == pstReq) || (pstReq->i64ProjID <= 0) || (pstReq->i64AssigneeBotID <= 0) ||
      (NULL == pstReq->pcTitle))
  {
    return DM_INVALID;
  }
  uTitleLen = task__trim_copy(acTitle, sizeof(acTitle), pstReq->pcTitle);
  if ((0u == uTitleLen) || (uTitleLen > BF_TASK_TITLE_MAX))
  {
    return DM_INVALID;
  }

  pstJ = (task_create_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = pstReq->i64ProjID;
  pstJ->i64BatchID = pstReq->i64BatchID;
  pstJ->i64UpstreamID = pstReq->i64UpstreamID;
  pstJ->i64AssigneeBotID = pstReq->i64AssigneeBotID;
  pstJ->i64CreatorBotID = (pstReq->i64CreatorBotID > 0) ? pstReq->i64CreatorBotID : 0;
  task__gen_uid("tsk", pstJ->acTaskUID, sizeof(pstJ->acTaskUID));
  task__copy_str(pstJ->acStage, sizeof(pstJ->acStage),
                 ((NULL != pstReq->pcStage) && ('\0' != pstReq->pcStage[0])) ? pstReq->pcStage
                                                                             : "制作");
  task__copy_str(pstJ->acTitle, sizeof(pstJ->acTitle), acTitle);
  if ((NULL != pstReq->pcDesc) && ('\0' != pstReq->pcDesc[0]))
  {
    size_t uDescLen = task__utf8_trunc_len(pstReq->pcDesc, BF_TASK_DESC_MAX);
    pstJ->pcDesc = (char *)dm_malloc_tag(uDescLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL == pstJ->pcDesc)
    {
      dm_free_tag(pstJ);
      return DM_ALLOC;
    }
    memcpy(pstJ->pcDesc, pstReq->pcDesc, uDescLen);
    pstJ->pcDesc[uDescLen] = '\0';
  }
  if ((NULL != pstReq->pcAcceptCriteria) && ('\0' != pstReq->pcAcceptCriteria[0]))
  {
    size_t uCritLen = task__utf8_trunc_len(pstReq->pcAcceptCriteria, BF_TASK_CRITERIA_MAX);
    pstJ->pcCriteria = (char *)dm_malloc_tag(uCritLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL == pstJ->pcCriteria)
    {
      if (NULL != pstJ->pcDesc)
      {
        dm_free_tag(pstJ->pcDesc);
      }
      dm_free_tag(pstJ);
      return DM_ALLOC;
    }
    memcpy(pstJ->pcCriteria, pstReq->pcAcceptCriteria, uCritLen);
    pstJ->pcCriteria[uCritLen] = '\0';
  }
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(task__create_db_job, task__create_done, pstJ);
  if (DM_OK != iRc)
  {
    if (NULL != pstJ->pcDesc)
    {
      dm_free_tag(pstJ->pcDesc);
    }
    if (NULL != pstJ->pcCriteria)
    {
      dm_free_tag(pstJ->pcCriteria);
    }
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== 任务更新（状态机约束 + DAG 防环） ======================== */

typedef struct task_update_job
{
  uint32 u32Mask;
  int64 i64ID;
  char acTitle[256];
  char acStage[128];
  int64 i64AssigneeBotID;
  int64 i64UpstreamID;
  char acStatus[16];
  int32 i32ProgressPct;
  char *pcDesc;
  char *pcCriteria;
  int64 i64NowMs;
  bf_task_item_st stOut;
  bf_task_item_cb pfDone;
  void *pvUser;
} task_update_job_st;

static void task__update_job_free(dm_io task_update_job_st *pstJ)
{
  if (NULL == pstJ)
  {
    return;
  }
  if (NULL != pstJ->pcDesc)
  {
    dm_free_tag(pstJ->pcDesc);
    pstJ->pcDesc = NULL;
  }
  if (NULL != pstJ->pcCriteria)
  {
    dm_free_tag(pstJ->pcCriteria);
    pstJ->pcCriteria = NULL;
  }
  dm_free_tag(pstJ);
}

static int task__check_update_transition(dm_in const char *pcCur, dm_in const char *pcNext)
{
  if (0 == strcmp(pcCur, pcNext))
  {
    return DM_OK;
  }
  /* 显式禁止 task.update 直跳 ACCEPTED 或篡改已 ACCEPTED / REVIEW 态（须经 submit/accept/reject）
   */
  if ((0 == strcmp(pcNext, "ACCEPTED")) || (0 == strcmp(pcNext, "REVIEW")) ||
      (0 == strcmp(pcCur, "ACCEPTED")) || (0 == strcmp(pcCur, "REVIEW")))
  {
    return BF_TASK_E_BAD_STATE;
  }
  if ((0 == strcmp(pcCur, "TODO")) &&
      ((0 == strcmp(pcNext, "DOING")) || (0 == strcmp(pcNext, "BLOCKED"))))
  {
    return DM_OK;
  }
  if ((0 == strcmp(pcCur, "DOING")) &&
      ((0 == strcmp(pcNext, "BLOCKED")) || (0 == strcmp(pcNext, "TODO"))))
  {
    return DM_OK;
  }
  if ((0 == strcmp(pcCur, "BLOCKED")) &&
      ((0 == strcmp(pcNext, "TODO")) || (0 == strcmp(pcNext, "DOING"))))
  {
    return DM_OK;
  }
  return BF_TASK_E_BAD_STATE;
}

static int task__update_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_update_job_st *pstJ = (task_update_job_st *)pvUser;
  bf_task_item_st stCur;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = task__read_one_db(pstDb, pstJ->i64ID, &stCur);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }

  /* 1. 先检查上游 DAG 防环 */
  if (0u != (pstJ->u32Mask & BF_TASK_PATCH_UPSTREAM))
  {
    iRc = task__check_dag_acyclic_db(pstDb, pstJ->i64ID, stCur.i64ProjID, pstJ->i64UpstreamID);
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
    stCur.i64UpstreamID = pstJ->i64UpstreamID;
  }

  /* 2. 再检查状态转移与上游验收前置 */
  if (0u != (pstJ->u32Mask & BF_TASK_PATCH_STATUS))
  {
    iRc = task__check_update_transition(stCur.acStatus, pstJ->acStatus);
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
    if ((0 == strcmp(pstJ->acStatus, "DOING")) && (0 != strcmp(stCur.acStatus, "DOING")))
    {
      iRc = task__check_upstream_accepted_db(pstDb, stCur.i64UpstreamID);
      if (DM_OK != iRc)
      {
        dm_db_rollback(pstDb);
        return iRc;
      }
    }
    task__copy_str(stCur.acStatus, sizeof(stCur.acStatus), pstJ->acStatus);
  }

  if (0u != (pstJ->u32Mask & BF_TASK_PATCH_TITLE))
  {
    task__copy_str(stCur.acTitle, sizeof(stCur.acTitle), pstJ->acTitle);
  }
  if (0u != (pstJ->u32Mask & BF_TASK_PATCH_STAGE))
  {
    task__copy_str(stCur.acStage, sizeof(stCur.acStage), pstJ->acStage);
  }
  if (0u != (pstJ->u32Mask & BF_TASK_PATCH_ASSIGNEE))
  {
    stCur.i64AssigneeBotID = pstJ->i64AssigneeBotID;
  }
  if (0u != (pstJ->u32Mask & BF_TASK_PATCH_PROGRESS))
  {
    stCur.i32ProgressPct = pstJ->i32ProgressPct;
  }

  /* BF-639 P0-14: NEVER round-trip description / accept_criteria through bounded preview stCur */
  iRc = dm_db_prep(
      pstDb,
      "UPDATE task_item SET title=?1, stage=?2, assignee_bot_id=?3, upstream_id=?4, status=?5, "
      "progress_pct=?6, "
      "description = CASE WHEN ?7 != 0 THEN ?8 ELSE description END, "
      "accept_criteria = CASE WHEN ?9 != 0 THEN ?10 ELSE accept_criteria END, "
      "updated_ms=?11 WHERE id=?12;",
      &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, stCur.acTitle, -1);
  (void)dm_db_bind_text(pstStmt, 2, stCur.acStage, -1);
  (void)dm_db_bind_int64(pstStmt, 3, stCur.i64AssigneeBotID);
  (void)dm_db_bind_int64(pstStmt, 4, stCur.i64UpstreamID);
  (void)dm_db_bind_text(pstStmt, 5, stCur.acStatus, -1);
  (void)dm_db_bind_int(pstStmt, 6, stCur.i32ProgressPct);
  (void)dm_db_bind_int(pstStmt, 7, (0u != (pstJ->u32Mask & BF_TASK_PATCH_DESC)) ? 1 : 0);
  (void)dm_db_bind_text(pstStmt, 8, (NULL != pstJ->pcDesc) ? pstJ->pcDesc : "", -1);
  (void)dm_db_bind_int(pstStmt, 9, (0u != (pstJ->u32Mask & BF_TASK_PATCH_CRITERIA)) ? 1 : 0);
  (void)dm_db_bind_text(pstStmt, 10, (NULL != pstJ->pcCriteria) ? pstJ->pcCriteria : "", -1);
  (void)dm_db_bind_int64(pstStmt, 11, pstJ->i64NowMs);
  (void)dm_db_bind_int64(pstStmt, 12, pstJ->i64ID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if (DM_OK == iRc)
  {
    iRc = task__read_one_db(pstDb, pstJ->i64ID, &pstJ->stOut);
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

static void task__update_done(dm_in int iRc, dm_io void *pvUser)
{
  task_update_job_st *pstJ = (task_update_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    (void)sync_notify_change("task", pstJ->stOut.acTaskUID, NULL);
    task__emit_event(BF_TASK__TOPIC_TASK, "task_updated", pstJ->stOut.i64ID, pstJ->stOut.i64ProjID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  }
  task__update_job_free(pstJ);
}

int bf_task_update(dm_in const bf_task_update_req_st *pstReq, dm_in bf_task_item_cb pfDone,
                   dm_io void *pvUser)
{
  task_update_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pstReq) || (pstReq->i64ID <= 0) || (0u == pstReq->u32Mask))
  {
    return DM_INVALID;
  }

  pstJ = (task_update_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->u32Mask = pstReq->u32Mask;
  pstJ->i64ID = pstReq->i64ID;
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  if (0u != (pstReq->u32Mask & BF_TASK_PATCH_TITLE))
  {
    size_t uLen = task__trim_copy(pstJ->acTitle, sizeof(pstJ->acTitle), pstReq->pcTitle);
    if ((0u == uLen) || (uLen > BF_TASK_TITLE_MAX))
    {
      dm_free_tag(pstJ);
      return DM_INVALID;
    }
  }
  if (0u != (pstReq->u32Mask & BF_TASK_PATCH_STAGE))
  {
    if ((NULL == pstReq->pcStage) || ('\0' == pstReq->pcStage[0]))
    {
      dm_free_tag(pstJ);
      return DM_INVALID;
    }
    task__copy_str(pstJ->acStage, sizeof(pstJ->acStage), pstReq->pcStage);
  }
  if (0u != (pstReq->u32Mask & BF_TASK_PATCH_ASSIGNEE))
  {
    if (pstReq->i64AssigneeBotID <= 0)
    {
      dm_free_tag(pstJ);
      return DM_INVALID;
    }
    pstJ->i64AssigneeBotID = pstReq->i64AssigneeBotID;
  }
  if (0u != (pstReq->u32Mask & BF_TASK_PATCH_UPSTREAM))
  {
    if (pstReq->i64UpstreamID < 0)
    {
      dm_free_tag(pstJ);
      return DM_INVALID;
    }
    pstJ->i64UpstreamID = pstReq->i64UpstreamID;
  }
  if (0u != (pstReq->u32Mask & BF_TASK_PATCH_STATUS))
  {
    if (DM_FALSE == task__status_valid(pstReq->pcStatus))
    {
      dm_free_tag(pstJ);
      return DM_INVALID;
    }
    task__copy_str(pstJ->acStatus, sizeof(pstJ->acStatus), task__norm_status(pstReq->pcStatus));
  }
  if (0u != (pstReq->u32Mask & BF_TASK_PATCH_PROGRESS))
  {
    if ((pstReq->i32ProgressPct < 0) || (pstReq->i32ProgressPct > 100))
    {
      dm_free_tag(pstJ);
      return DM_RANGE;
    }
    pstJ->i32ProgressPct = pstReq->i32ProgressPct;
  }
  if ((0u != (pstReq->u32Mask & BF_TASK_PATCH_DESC)) && (NULL != pstReq->pcDesc) &&
      ('\0' != pstReq->pcDesc[0]))
  {
    size_t uDescLen = task__utf8_trunc_len(pstReq->pcDesc, BF_TASK_DESC_MAX);
    pstJ->pcDesc = (char *)dm_malloc_tag(uDescLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL == pstJ->pcDesc)
    {
      task__update_job_free(pstJ);
      return DM_ALLOC;
    }
    memcpy(pstJ->pcDesc, pstReq->pcDesc, uDescLen);
    pstJ->pcDesc[uDescLen] = '\0';
  }
  if ((0u != (pstReq->u32Mask & BF_TASK_PATCH_CRITERIA)) && (NULL != pstReq->pcAcceptCriteria) &&
      ('\0' != pstReq->pcAcceptCriteria[0]))
  {
    size_t uCritLen = task__utf8_trunc_len(pstReq->pcAcceptCriteria, BF_TASK_CRITERIA_MAX);
    pstJ->pcCriteria = (char *)dm_malloc_tag(uCritLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL == pstJ->pcCriteria)
    {
      task__update_job_free(pstJ);
      return DM_ALLOC;
    }
    memcpy(pstJ->pcCriteria, pstReq->pcAcceptCriteria, uCritLen);
    pstJ->pcCriteria[uCritLen] = '\0';
  }

  iRc = dm_db_submit(task__update_db_job, task__update_done, pstJ);
  if (DM_OK != iRc)
  {
    task__update_job_free(pstJ);
  }
  return iRc;
}
