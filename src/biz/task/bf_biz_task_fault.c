/**
 ******************************************************************************
 * @file    bf_biz_task_fault.c
 * @brief   BF-620 轮次故障任务状态联动（DOING -> BLOCKED）与 [TURN_FAULT ] 白名单
 *          主控唤醒（含防自唤与 WORKER_FORCE_RETIRED 静音）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.task.fault"

#include "bf_biz_task_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_dfx_log.h"

#include "../../svc/sched/bf_svc_sched.h"
#include "../../svc/sync/bf_svc_sync.h"

#include <stdio.h>
#include <string.h>

#define BF_TASK_FAULT_MAX_ITEMS 32u

typedef struct bf__task_fault_ent
{
  int64 i64ID;
  int64 i64ProjID;
  char acTaskUID[BF_TASK_UID_CAP];
  int64 i64WakeupBotID;
} bf__task_fault_ent_st;

typedef struct bf__task_fault_job
{
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64TurnID;
  int64 i64NowMs;
  char acErrCode[32];
  char acReason[256];
  uint32 u32Count;
  int64 i64WakeupBotID;
  bf__task_fault_ent_st astItems[BF_TASK_FAULT_MAX_ITEMS];
} bf__task_fault_job_st;

static int bf__task_fault_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__task_fault_job_st *pstJ = (bf__task_fault_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  char acReject[320];
  int iRc = DM_OK;
  uint32 u32I = 0u;

  if ((NULL == pstDb) || (NULL == pstJ))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(
      pstDb,
      "SELECT t.id, t.proj_id, t.task_uid, "
      "CASE WHEN t.creator_bot_id > 0 THEN t.creator_bot_id ELSE COALESCE(b.wakeup_bot_id, 0) END "
      "FROM task_item t "
      "LEFT JOIN task_batch b ON b.id = t.batch_id "
      "WHERE t.assignee_bot_id = ?1 AND t.status = 'DOING' "
      "ORDER BY t.id ASC LIMIT 32;",
      &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
  while (DM_DB_ROW == dm_db_step(pstStmt))
  {
    if (pstJ->u32Count < BF_TASK_FAULT_MAX_ITEMS)
    {
      bf__task_fault_ent_st *pstE = &pstJ->astItems[pstJ->u32Count];
      pstE->i64ID = dm_db_col_int64(pstStmt, 0);
      pstE->i64ProjID = dm_db_col_int64(pstStmt, 1);
      task__copy_str(pstE->acTaskUID, sizeof(pstE->acTaskUID), dm_db_col_text(pstStmt, 2));
      pstE->i64WakeupBotID = dm_db_col_int64(pstStmt, 3);
      if ((pstJ->i64ProjID <= 0) && (pstE->i64ProjID > 0))
      {
        pstJ->i64ProjID = pstE->i64ProjID;
      }
      if ((pstJ->i64WakeupBotID <= 0) && (pstE->i64WakeupBotID > 0))
      {
        pstJ->i64WakeupBotID = pstE->i64WakeupBotID;
      }
      pstJ->u32Count++;
    }
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  if (0u == pstJ->u32Count)
  {
    return DM_OK;
  }

  (void)snprintf(acReject, sizeof(acReject), "[%s] %s",
                 ('\0' != pstJ->acErrCode[0]) ? pstJ->acErrCode : "TURN_FAULT", pstJ->acReason);
  iRc = dm_db_exec(pstDb, "BEGIN IMMEDIATE;");
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb,
                   "UPDATE task_item "
                   "SET status='BLOCKED', reject_reason=?1, updated_ms=?2 "
                   "WHERE id=?3 AND status='DOING';",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    (void)dm_db_exec(pstDb, "ROLLBACK;");
    return iRc;
  }
  for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
  {
    (void)dm_db_reset(pstStmt);
    (void)dm_db_bind_text(pstStmt, 1, acReject, -1);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64NowMs);
    (void)dm_db_bind_int64(pstStmt, 3, pstJ->astItems[u32I].i64ID);
    iRc = dm_db_step(pstStmt);
    if (DM_OK != iRc)
    {
      dm_db_finalize(pstStmt);
      (void)dm_db_exec(pstDb, "ROLLBACK;");
      return iRc;
    }
  }
  dm_db_finalize(pstStmt);
  return dm_db_exec(pstDb, "COMMIT;");
}

static void bf__task_fault_build_list(dm_in const bf__task_fault_job_st *pstJ, dm_out char *pcOut,
                                      dm_in size_t uCap)
{
  size_t uPos = 0u;
  uint32 u32I = 0u;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  pcOut[0] = '\0';
  for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
  {
    int iN = snprintf(pcOut + uPos, uCap - uPos, "%s#%lld", (u32I > 0u) ? "," : "",
                      (long long)pstJ->astItems[u32I].i64ID);
    if ((iN <= 0) || ((size_t)iN >= (uCap - uPos)))
    {
      break;
    }
    uPos += (size_t)iN;
  }
}

static void bf__task_fault_db_done(dm_in int iDbRc, dm_io void *pvUser)
{
  bf__task_fault_job_st *pstJ = (bf__task_fault_job_st *)pvUser;
  uint32 u32I = 0u;
  int64 i64WakeBot = 0;
  char acBlocked[192];
  char acAlert[512];

  if (NULL == pstJ)
  {
    return;
  }
  if (DM_OK != iDbRc)
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){
                    .pcOp = "TASK_FAULT_DB_FAIL", .i64BotID = pstJ->i64BotID, .i32Rc = iDbRc}),
                "err=%s", pstJ->acErrCode);
    dm_free_tag(pstJ);
    return;
  }
  for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
  {
    if ('\0' != pstJ->astItems[u32I].acTaskUID[0])
    {
      (void)sync_notify_change("task", pstJ->astItems[u32I].acTaskUID, NULL);
    }
    task__emit_event(BF_TASK__TOPIC_TASK, "task_updated", pstJ->astItems[u32I].i64ID,
                     pstJ->astItems[u32I].i64ProjID);
  }

  /* BF-620 R3-3: WORKER_FORCE_RETIRED 静音（主控本人主动强退，不产生回声唤醒） */
  if (0 == strcmp(pstJ->acErrCode, "WORKER_FORCE_RETIRED"))
  {
    dm_free_tag(pstJ);
    return;
  }

  i64WakeBot = (pstJ->i64ProjID > 0)
                   ? bf__task_resolve_wakeup_bot(pstJ->i64ProjID, pstJ->i64WakeupBotID)
                   : pstJ->i64WakeupBotID;
  /* 严格防自唤 */
  if ((i64WakeBot <= 0) || (i64WakeBot == pstJ->i64BotID) || (pstJ->i64ProjID <= 0))
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "TASK_FAULT_WAKE_SKIP", .i64BotID = pstJ->i64BotID}),
                "proj=%lld wake=%lld err=%s", (long long)pstJ->i64ProjID, (long long)i64WakeBot,
                pstJ->acErrCode);
    dm_free_tag(pstJ);
    return;
  }

  bf__task_fault_build_list(pstJ, acBlocked, sizeof(acBlocked));
  (void)snprintf(acAlert, sizeof(acAlert),
                 "[TURN_FAULT err=%s bot_id=%lld turn_id=%lld blocked_tasks=[%s]] %s",
                 pstJ->acErrCode, (long long)pstJ->i64BotID, (long long)pstJ->i64TurnID, acBlocked,
                 pstJ->acReason);
  bf__task_wake_bot_pair_or_dm(pstJ->i64ProjID, pstJ->i64BotID, i64WakeBot, acAlert);
  dm_free_tag(pstJ);
}

int bf_task_on_bot_turn_failed(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in int64 i64TurnID,
                               dm_in const char *pcErrCode, dm_in const char *pcReason)
{
  bf__task_fault_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64BotID <= 0) || (DM_FALSE == g_stTaskMgr.bInited))
  {
    return (i64BotID <= 0) ? DM_INVALID : DM_OK;
  }
  pstJ = (bf__task_fault_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  pstJ->i64BotID = i64BotID;
  pstJ->i64TurnID = i64TurnID;
  pstJ->i64NowMs = bf_now_utc_ms();
  task__copy_str(pstJ->acErrCode, sizeof(pstJ->acErrCode),
                 ((NULL != pcErrCode) && ('\0' != pcErrCode[0])) ? pcErrCode : "TURN_FAULT");
  task__copy_str(pstJ->acReason, sizeof(pstJ->acReason), (NULL != pcReason) ? pcReason : "");
  iRc = dm_db_submit(bf__task_fault_db_job, bf__task_fault_db_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== BF-646 Layer 2: 重启后孤儿 DOING 任务扫描与合并唤醒
 * ======================== */

#define BF_TASK_BOOT_ORPHAN_MAX 64u
#define BF_TASK_BOOT_RESUMED_MAX 128u
#define BF_TASK_BOOT_ORPHAN_WIN_MS 86400000LL

typedef struct bf__task_orphan_ent
{
  int64 i64ID;
  int64 i64ProjID;
  int64 i64AssigneeBotID;
  int64 i64PreferredWakeBotID;
} bf__task_orphan_ent_st;

typedef struct bf__task_orphan_job
{
  int64 i64CutoffMs;
  uint32 u32ResumedCount;
  int64 ai64ResumedBots[BF_TASK_BOOT_RESUMED_MAX];
  uint32 u32Count;
  bf__task_orphan_ent_st astItems[BF_TASK_BOOT_ORPHAN_MAX];
} bf__task_orphan_job_st;

typedef struct bf__task_orphan_group
{
  int64 i64ProjID;
  int64 i64WakeBotID;
  int64 i64FirstPeerBotID;
  uint32 u32TaskCount;
  char acTaskList[320];
} bf__task_orphan_group_st;

static bool_t bf__task_orphan_bot_in_list(dm_in const int64 *pi64List, dm_in uint32 u32Cnt,
                                          dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (pi64List[u32I] == i64BotID)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static int bf__task_orphan_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__task_orphan_job_st *pstJ = (bf__task_orphan_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstJ))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(
      pstDb,
      "SELECT t.id, t.proj_id, t.assignee_bot_id, "
      "CASE WHEN t.creator_bot_id > 0 THEN t.creator_bot_id ELSE COALESCE(b.wakeup_bot_id, 0) END "
      "FROM task_item t "
      "LEFT JOIN task_batch b ON b.id = t.batch_id "
      "WHERE t.status = 'DOING' AND t.assignee_bot_id > 0 AND t.updated_ms >= ?1 "
      "ORDER BY t.proj_id ASC, t.id ASC LIMIT 64;",
      &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64CutoffMs);
  while ((DM_DB_ROW == dm_db_step(pstStmt)) && (pstJ->u32Count < BF_TASK_BOOT_ORPHAN_MAX))
  {
    bf__task_orphan_ent_st *pstE = &pstJ->astItems[pstJ->u32Count++];
    pstE->i64ID = dm_db_col_int64(pstStmt, 0);
    pstE->i64ProjID = dm_db_col_int64(pstStmt, 1);
    pstE->i64AssigneeBotID = dm_db_col_int64(pstStmt, 2);
    pstE->i64PreferredWakeBotID = dm_db_col_int64(pstStmt, 3);
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static void bf__task_orphan_group_append(dm_io bf__task_orphan_group_st *pstG,
                                         dm_in const bf__task_orphan_ent_st *pstE)
{
  size_t uPos = strlen(pstG->acTaskList);
  if ((pstG->i64FirstPeerBotID <= 0) && (pstE->i64AssigneeBotID != pstG->i64WakeBotID))
  {
    pstG->i64FirstPeerBotID = pstE->i64AssigneeBotID;
  }
  if (uPos + 1u < sizeof(pstG->acTaskList))
  {
    (void)snprintf(pstG->acTaskList + uPos, sizeof(pstG->acTaskList) - uPos, "%s#%lld(bot=%lld)",
                   (pstG->u32TaskCount > 0u) ? "," : "", (long long)pstE->i64ID,
                   (long long)pstE->i64AssigneeBotID);
  }
  pstG->u32TaskCount++;
}

static void bf__task_orphan_db_done(dm_in int iDbRc, dm_io void *pvUser)
{
  bf__task_orphan_job_st *pstJ = (bf__task_orphan_job_st *)pvUser;
  bf__task_orphan_group_st *pastGroups = NULL;
  uint32 u32GrpCnt = 0u;
  uint32 u32I = 0u;

  if (NULL == pstJ)
  {
    return;
  }
  if ((DM_OK != iDbRc) || (0u == pstJ->u32Count) || (DM_FALSE == g_stTaskMgr.bInited))
  {
    dm_free_tag(pstJ);
    return;
  }
  pastGroups = (bf__task_orphan_group_st *)dm_calloc_tag(pstJ->u32Count, sizeof(*pastGroups),
                                                         DM_MEM_TAG_SCENARIO);
  if (NULL == pastGroups)
  {
    dm_free_tag(pstJ);
    return;
  }
  for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
  {
    const bf__task_orphan_ent_st *pstE = &pstJ->astItems[u32I];
    int64 i64Wake = 0;
    uint32 u32G = 0u;
    if ((pstE->i64ProjID <= 0) || (pstE->i64AssigneeBotID <= 0))
    {
      continue;
    }
    if (DM_TRUE == bf__task_orphan_bot_in_list(pstJ->ai64ResumedBots, pstJ->u32ResumedCount,
                                               pstE->i64AssigneeBotID))
    {
      continue;
    }
    if ((DM_TRUE == bf_task_is_bot_paused(pstE->i64AssigneeBotID, NULL, 0u)) ||
        (DM_TRUE == bf_task_is_task_paused(pstE->i64ID, NULL, 0u)) ||
        (DM_TRUE == bf_task_is_proj_paused(pstE->i64ProjID, NULL, 0u)))
    {
      continue;
    }
    if ((NULL != g_stTaskMgr.stHooks.pfIsBotBusy) &&
        (DM_TRUE ==
         g_stTaskMgr.stHooks.pfIsBotBusy(pstE->i64AssigneeBotID, g_stTaskMgr.stHooks.pvUser)))
    {
      continue;
    }
    i64Wake = bf__task_resolve_wakeup_bot(pstE->i64ProjID, pstE->i64PreferredWakeBotID);
    if (i64Wake <= 0)
    {
      continue;
    }
    for (u32G = 0u; u32G < u32GrpCnt; u32G++)
    {
      if ((pastGroups[u32G].i64ProjID == pstE->i64ProjID) &&
          (pastGroups[u32G].i64WakeBotID == i64Wake))
      {
        break;
      }
    }
    if (u32G == u32GrpCnt)
    {
      pastGroups[u32GrpCnt].i64ProjID = pstE->i64ProjID;
      pastGroups[u32GrpCnt].i64WakeBotID = i64Wake;
      u32GrpCnt++;
    }
    bf__task_orphan_group_append(&pastGroups[u32G], pstE);
  }
  for (u32I = 0u; u32I < u32GrpCnt; u32I++)
  {
    char acAlert[512];
    (void)snprintf(
        acAlert, sizeof(acAlert),
        "[BOOT_ORPHAN_TASKS proj=%lld count=%u tasks=[%s]] botflow-core restarted; "
        "these DOING tasks have IDLE assignees not auto-resumed. Please inspect and resume or "
        "reassign.",
        (long long)pastGroups[u32I].i64ProjID, (unsigned)pastGroups[u32I].u32TaskCount,
        pastGroups[u32I].acTaskList);
    bf__task_wake_bot_pair_or_dm(pastGroups[u32I].i64ProjID, pastGroups[u32I].i64FirstPeerBotID,
                                 pastGroups[u32I].i64WakeBotID, acAlert);
  }
  dm_free_tag(pastGroups);
  dm_free_tag(pstJ);
}

int bf_task_recover_boot_orphans(dm_in const int64 *pi64ResumedBots, dm_in uint32 u32ResumedCount)
{
  bf__task_orphan_job_st *pstJ = NULL;
  uint32 u32Copy = 0u;
  int iRc = DM_OK;

  if (DM_FALSE == g_stTaskMgr.bInited)
  {
    return DM_OK;
  }
  pstJ = (bf__task_orphan_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64CutoffMs = bf_now_utc_ms() - BF_TASK_BOOT_ORPHAN_WIN_MS;
  if ((NULL != pi64ResumedBots) && (u32ResumedCount > 0u))
  {
    u32Copy =
        (u32ResumedCount > BF_TASK_BOOT_RESUMED_MAX) ? BF_TASK_BOOT_RESUMED_MAX : u32ResumedCount;
    memcpy(pstJ->ai64ResumedBots, pi64ResumedBots, u32Copy * sizeof(int64));
    pstJ->u32ResumedCount = u32Copy;
  }
  iRc = dm_db_submit(bf__task_orphan_db_job, bf__task_orphan_db_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== BF-695 Part 1A: Sub-Agent ERROR 二级主管升级 ======================== */

#define BF_TASK_ERR_ESC_MAX_ITEMS 16u
#define BF_TASK_ERR_ESC_DEDUP_CAP 128u
#define BF_TASK_ERR_ESCALATE_DEDUP_MS 600000ULL

typedef struct bf__task_err_esc_dedup_ent
{
  bool_t bUsed;
  int64 i64TaskID;
  uint64 u64LastSentMonoMs;
} bf__task_err_esc_dedup_ent_st;

typedef struct bf__task_err_esc_item
{
  int64 i64ID;
  int64 i64ProjID;
  char acStage[128];
  int64 i64CreatorBotID;
  int64 i64BatchWakeBotID;
  int64 i64ProjMgrBotID;
} bf__task_err_esc_item_st;

typedef struct bf__task_err_esc_job
{
  int64 i64BotID;
  char acErrorSummary[256];
  uint32 u32Count;
  bf__task_err_esc_item_st astItems[BF_TASK_ERR_ESC_MAX_ITEMS];
} bf__task_err_esc_job_st;

typedef struct bf__task_err_esc_group
{
  int64 i64ProjID;
  int64 i64SupervisorBotID;
  int64 i64FirstTaskID;
  uint32 u32TaskCount;
  char acTaskList[256];
} bf__task_err_esc_group_st;

static bf__task_err_esc_dedup_ent_st s_astErrEscDedup[BF_TASK_ERR_ESC_DEDUP_CAP];

void bf__task_err_esc_reset(void)
{
  memset(s_astErrEscDedup, 0, sizeof(s_astErrEscDedup));
}

static bool_t bf__task_err_esc_dedup_hit(dm_in int64 i64TaskID, dm_in uint64 u64NowMonoMs)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_TASK_ERR_ESC_DEDUP_CAP; u32I++)
  {
    const bf__task_err_esc_dedup_ent_st *pstE = &s_astErrEscDedup[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64TaskID == i64TaskID))
    {
      return ((u64NowMonoMs - pstE->u64LastSentMonoMs) < BF_TASK_ERR_ESCALATE_DEDUP_MS) ? DM_TRUE
                                                                                        : DM_FALSE;
    }
  }
  return DM_FALSE;
}

static void bf__task_err_esc_dedup_mark(dm_in int64 i64TaskID, dm_in uint64 u64NowMonoMs)
{
  uint32 u32I = 0u;
  uint32 u32Slot = 0u;
  uint64 u64Oldest = 0u;

  for (u32I = 0u; u32I < BF_TASK_ERR_ESC_DEDUP_CAP; u32I++)
  {
    if ((DM_TRUE == s_astErrEscDedup[u32I].bUsed) &&
        (s_astErrEscDedup[u32I].i64TaskID == i64TaskID))
    {
      s_astErrEscDedup[u32I].u64LastSentMonoMs = u64NowMonoMs;
      return;
    }
    if (DM_FALSE == s_astErrEscDedup[u32I].bUsed)
    {
      u32Slot = u32I;
      break;
    }
    if ((0u == u32I) || (s_astErrEscDedup[u32I].u64LastSentMonoMs < u64Oldest))
    {
      u64Oldest = s_astErrEscDedup[u32I].u64LastSentMonoMs;
      u32Slot = u32I;
    }
  }
  s_astErrEscDedup[u32Slot].bUsed = DM_TRUE;
  s_astErrEscDedup[u32Slot].i64TaskID = i64TaskID;
  s_astErrEscDedup[u32Slot].u64LastSentMonoMs = u64NowMonoMs;
}

static int64 bf__task_err_esc_pick_supervisor(dm_in const bf__task_err_esc_item_st *pstIt,
                                              dm_in int64 i64AssigneeBotID)
{
  if ((pstIt->i64CreatorBotID > 0) && (pstIt->i64CreatorBotID != i64AssigneeBotID))
  {
    return pstIt->i64CreatorBotID;
  }
  if ((pstIt->i64BatchWakeBotID > 0) && (pstIt->i64BatchWakeBotID != i64AssigneeBotID))
  {
    return pstIt->i64BatchWakeBotID;
  }
  if ((pstIt->i64ProjMgrBotID > 0) && (pstIt->i64ProjMgrBotID != i64AssigneeBotID))
  {
    return pstIt->i64ProjMgrBotID;
  }
  return 0;
}

static int bf__task_err_esc_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__task_err_esc_job_st *pstJ = (bf__task_err_esc_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstJ))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT t.id, t.proj_id, t.stage, t.creator_bot_id, "
                   "COALESCE(tb.wakeup_bot_id, 0), COALESCE(p.manager_bot_id, 0) "
                   "FROM task_item t "
                   "JOIN chat_bot b ON b.id = t.assignee_bot_id "
                   "LEFT JOIN task_batch tb ON tb.id = t.batch_id "
                   "LEFT JOIN chat_proj p ON p.id = t.proj_id "
                   "WHERE t.assignee_bot_id = ?1 "
                   "  AND b.retired_ms = 0 "
                   "  AND t.status IN ('TODO', 'DOING') "
                   "  AND (t.upstream_id <= 0 OR EXISTS ("
                   "       SELECT 1 FROM task_item u WHERE u.id = t.upstream_id "
                   "       AND u.status IN ('ACCEPTED', 'DONE'))) "
                   "  AND NOT EXISTS ("
                   "       SELECT 1 FROM task_decision d WHERE d.bot_id = t.assignee_bot_id "
                   "       AND d.status = 'OPEN') "
                   "ORDER BY t.id ASC LIMIT 16;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
  while ((DM_DB_ROW == dm_db_step(pstStmt)) && (pstJ->u32Count < BF_TASK_ERR_ESC_MAX_ITEMS))
  {
    bf__task_err_esc_item_st *pstE = &pstJ->astItems[pstJ->u32Count++];
    pstE->i64ID = dm_db_col_int64(pstStmt, 0);
    pstE->i64ProjID = dm_db_col_int64(pstStmt, 1);
    task__copy_str(pstE->acStage, sizeof(pstE->acStage), dm_db_col_text(pstStmt, 2));
    pstE->i64CreatorBotID = dm_db_col_int64(pstStmt, 3);
    pstE->i64BatchWakeBotID = dm_db_col_int64(pstStmt, 4);
    pstE->i64ProjMgrBotID = dm_db_col_int64(pstStmt, 5);
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static void bf__task_err_esc_group_append(dm_io bf__task_err_esc_group_st *pstG,
                                          dm_in int64 i64TaskID)
{
  size_t uPos = strlen(pstG->acTaskList);
  if (0 == pstG->i64FirstTaskID)
  {
    pstG->i64FirstTaskID = i64TaskID;
  }
  if ((uPos + 1u) < sizeof(pstG->acTaskList))
  {
    (void)snprintf(pstG->acTaskList + uPos, sizeof(pstG->acTaskList) - uPos, "%s#%lld",
                   (pstG->u32TaskCount > 0u) ? "," : "", (long long)i64TaskID);
  }
  pstG->u32TaskCount++;
}

static void bf__task_err_esc_db_done(dm_in int iDbRc, dm_io void *pvUser)
{
  bf__task_err_esc_job_st *pstJ = (bf__task_err_esc_job_st *)pvUser;
  bf__task_err_esc_group_st astGroups[BF_TASK_ERR_ESC_MAX_ITEMS];
  uint32 u32GrpCnt = 0u;
  uint32 u32I = 0u;
  uint64 u64NowMono = (uint64)bf_now_mono_ms();
  int64 i64Bucket10m = bf_now_utc_ms() / (int64)BF_TASK_ERR_ESCALATE_DEDUP_MS;

  if (NULL == pstJ)
  {
    return;
  }
  if ((DM_OK != iDbRc) || (0u == pstJ->u32Count) || (DM_FALSE == g_stTaskMgr.bInited) ||
      (DM_TRUE == bf_task_is_bot_paused(pstJ->i64BotID, NULL, 0u)))
  {
    dm_free_tag(pstJ);
    return;
  }
  memset(astGroups, 0, sizeof(astGroups));
  for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
  {
    const bf__task_err_esc_item_st *pstIt = &pstJ->astItems[u32I];
    int64 i64Sup = 0;
    uint32 u32G = 0u;
    if ((pstIt->i64ProjID <= 0) ||
        (DM_TRUE == bf_task_is_proj_paused(pstIt->i64ProjID, NULL, 0u)) ||
        (DM_TRUE == bf_task_is_task_paused(pstIt->i64ID, NULL, 0u)) ||
        (('\0' != pstIt->acStage[0]) &&
         (DM_TRUE == bf_task_is_stage_paused(pstIt->i64ProjID, pstIt->acStage, NULL, 0u))) ||
        (DM_TRUE == bf__task_err_esc_dedup_hit(pstIt->i64ID, u64NowMono)))
    {
      continue;
    }
    i64Sup = bf__task_err_esc_pick_supervisor(pstIt, pstJ->i64BotID);
    if ((i64Sup <= 0) || (i64Sup == pstJ->i64BotID))
    {
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "TASK_ERR_ESCALATE_SKIP", .i64BotID = pstJ->i64BotID}),
                  "task=%lld proj=%lld sup=%lld", (long long)pstIt->i64ID,
                  (long long)pstIt->i64ProjID, (long long)i64Sup);
      continue;
    }
    bf__task_err_esc_dedup_mark(pstIt->i64ID, u64NowMono);
    for (u32G = 0u; u32G < u32GrpCnt; u32G++)
    {
      if ((astGroups[u32G].i64ProjID == pstIt->i64ProjID) &&
          (astGroups[u32G].i64SupervisorBotID == i64Sup))
      {
        break;
      }
    }
    if (u32G == u32GrpCnt)
    {
      astGroups[u32GrpCnt].i64ProjID = pstIt->i64ProjID;
      astGroups[u32GrpCnt].i64SupervisorBotID = i64Sup;
      u32GrpCnt++;
    }
    bf__task_err_esc_group_append(&astGroups[u32G], pstIt->i64ID);
  }
  for (u32I = 0u; u32I < u32GrpCnt; u32I++)
  {
    char acClientMsgID[96];
    char acAlert[640];
    (void)snprintf(acClientMsgID, sizeof(acClientMsgID), "err_esc:%lld:%lld",
                   (long long)astGroups[u32I].i64FirstTaskID, (long long)i64Bucket10m);
    (void)snprintf(acAlert, sizeof(acAlert), "[SUBAGENT_ERROR bot_id=%lld tasks=[%s]] %s",
                   (long long)pstJ->i64BotID, astGroups[u32I].acTaskList,
                   ('\0' != pstJ->acErrorSummary[0]) ? pstJ->acErrorSummary : "bot entered ERROR");
    bf__task_wake_bot_pair_or_dm_ex(astGroups[u32I].i64ProjID, pstJ->i64BotID,
                                    astGroups[u32I].i64SupervisorBotID, acAlert, acClientMsgID);
  }
  dm_free_tag(pstJ);
}

int bf_task_on_bot_error_state(dm_in int64 i64BotID, dm_in const char *pcErrorSummary)
{
  bf__task_err_esc_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64BotID <= 0)
  {
    return DM_INVALID;
  }
  if (DM_FALSE == g_stTaskMgr.bInited)
  {
    return DM_OK;
  }
  {
    bf_cluster_status_st stCl;
    memset(&stCl, 0, sizeof(stCl));
    if ((DM_OK == bf_cluster_status_get(&stCl)) && (BF_CROLE_PRIMARY != stCl.eRole) &&
        (BF_CROLE_STANDALONE != stCl.eRole))
    {
      return DM_OK;
    }
  }
  pstJ = (bf__task_err_esc_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64BotID = i64BotID;
  task__copy_str(pstJ->acErrorSummary, sizeof(pstJ->acErrorSummary),
                 (NULL != pcErrorSummary) ? pcErrorSummary : "");
  iRc = dm_db_submit(bf__task_err_esc_db_job, bf__task_err_esc_db_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

static bool_t bf__task_pres_is_busy(dm_in bf_bot_presence_state_et eSt)
{
  return ((BF_BOT_ST_QUEUED == eSt) || (BF_BOT_ST_STARTING == eSt) ||
          (BF_BOT_ST_STREAMING == eSt) || (BF_BOT_ST_CANCELLING == eSt) ||
          (BF_BOT_ST_THINKING == eSt) || (BF_BOT_ST_TOOL_CALLING == eSt) ||
          (BF_BOT_ST_WAITING_USER == eSt))
             ? DM_TRUE
             : DM_FALSE;
}

void bf_task_on_push_state_change(dm_in int64 i64BotID, dm_in bf_bot_presence_state_et eOldState,
                                  dm_in bf_bot_presence_state_et eNewState,
                                  dm_in const char *pcErrorSummary, dm_io void *pvUser)
{
  (void)pvUser;
  if ((BF_BOT_ST_ERROR == eNewState) && (BF_BOT_ST_ERROR != eOldState))
  {
    (void)bf_task_on_bot_error_state(i64BotID, pcErrorSummary);
  }
  if (bf__task_pres_is_busy(eOldState) != bf__task_pres_is_busy(eNewState))
  {
    bf_chat_proj_utilization_on_bot_state_edge(i64BotID);
  }
}
