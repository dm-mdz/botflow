/**
 ******************************************************************************
 * @file    bf_biz_task_uid.c
 * @brief   ANOM-9: 跨库 task_uid 寻址、跨项目 proj_uid 归属校验、异步 UID 反查
 *          与 64 项轻量环形 task_uid 缓存（主循环线程专用）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.task.uid"

#include "bf_biz_task_priv.h"

#include <string.h>

#define BF_TASK__UID_CACHE_CAP 64u

typedef struct task_uid_cache_ent
{
  bool_t bUsed;
  int64 i64TaskID;
  char acTaskUID[BF_TASK_UID_CAP];
} task_uid_cache_ent_st;

static task_uid_cache_ent_st g_astTaskUidCache[BF_TASK__UID_CACHE_CAP];
static uint32 g_u32TaskUidCacheNext = 0u;

void task__uid_cache_put(dm_in int64 i64TaskID, dm_in const char *pcTaskUID)
{
  uint32 u32I = 0u;
  uint32 u32Slot = 0u;

  if ((i64TaskID <= 0) || (NULL == pcTaskUID) || ('\0' == pcTaskUID[0]))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_TASK__UID_CACHE_CAP; u32I++)
  {
    if ((DM_TRUE == g_astTaskUidCache[u32I].bUsed) &&
        (g_astTaskUidCache[u32I].i64TaskID == i64TaskID))
    {
      task__copy_str(g_astTaskUidCache[u32I].acTaskUID, sizeof(g_astTaskUidCache[u32I].acTaskUID),
                     pcTaskUID);
      return;
    }
  }
  u32Slot = g_u32TaskUidCacheNext % BF_TASK__UID_CACHE_CAP;
  g_u32TaskUidCacheNext = (u32Slot + 1u) % BF_TASK__UID_CACHE_CAP;
  g_astTaskUidCache[u32Slot].bUsed = DM_TRUE;
  g_astTaskUidCache[u32Slot].i64TaskID = i64TaskID;
  task__copy_str(g_astTaskUidCache[u32Slot].acTaskUID, sizeof(g_astTaskUidCache[u32Slot].acTaskUID),
                 pcTaskUID);
}

bool_t task__uid_cache_get(dm_in int64 i64TaskID, dm_out char *pcOut, dm_in size_t uCap)
{
  uint32 u32I = 0u;

  if ((i64TaskID <= 0) || (NULL == pcOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcOut[0] = '\0';
  for (u32I = 0u; u32I < BF_TASK__UID_CACHE_CAP; u32I++)
  {
    if ((DM_TRUE == g_astTaskUidCache[u32I].bUsed) &&
        (g_astTaskUidCache[u32I].i64TaskID == i64TaskID) &&
        ('\0' != g_astTaskUidCache[u32I].acTaskUID[0]))
    {
      task__copy_str(pcOut, uCap, g_astTaskUidCache[u32I].acTaskUID);
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

void task__uid_cache_reset(void)
{
  memset(g_astTaskUidCache, 0, sizeof(g_astTaskUidCache));
  g_u32TaskUidCacheNext = 0u;
}

static int task__find_proj_id_by_uid_db(dm_in dm_db_st *pstDb, dm_in const char *pcProjUID,
                                        dm_out int64 *pi64ProjIDOut)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  *pi64ProjIDOut = 0;
  iRc = dm_db_prep(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;", &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pcProjUID, -1);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    *pi64ProjIDOut = dm_db_col_int64(pstStmt, 0);
  }
  dm_db_finalize(pstStmt);
  return (*pi64ProjIDOut > 0) ? DM_OK : DM_PERM;
}

int task__resolve_ref_db(dm_in dm_db_st *pstDb, dm_in int64 i64ID, dm_in const char *pcTaskUID,
                         dm_in const char *pcProjUID, dm_in int64 i64ProjIDOpt,
                         dm_out int64 *pi64ResolvedIDOut)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64FoundID = 0;
  int64 i64RowProjID = 0;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pi64ResolvedIDOut))
  {
    return DM_INVALID;
  }
  *pi64ResolvedIDOut = 0;

  if ((NULL != pcTaskUID) && ('\0' != pcTaskUID[0]))
  {
    iRc = dm_db_prep(pstDb, "SELECT id, proj_id FROM task_item WHERE task_uid=?1;", &pstStmt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_text(pstStmt, 1, pcTaskUID, -1);
  }
  else if (i64ID > 0)
  {
    iRc = dm_db_prep(pstDb, "SELECT id, proj_id FROM task_item WHERE id=?1;", &pstStmt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_int64(pstStmt, 1, i64ID);
  }
  else
  {
    return DM_INVALID;
  }

  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    i64FoundID = dm_db_col_int64(pstStmt, 0);
    i64RowProjID = dm_db_col_int64(pstStmt, 1);
  }
  dm_db_finalize(pstStmt);

  if (i64FoundID <= 0)
  {
    return BF_TASK_E_NOT_FOUND;
  }

  if ((NULL != pcProjUID) && ('\0' != pcProjUID[0]))
  {
    int64 i64ExpectedProj = 0;
    iRc = task__find_proj_id_by_uid_db(pstDb, pcProjUID, &i64ExpectedProj);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    if (i64ExpectedProj != i64RowProjID)
    {
      return DM_PERM;
    }
  }
  if ((i64ProjIDOpt > 0) && (i64RowProjID != i64ProjIDOpt))
  {
    return DM_PERM;
  }

  *pi64ResolvedIDOut = i64FoundID;
  return DM_OK;
}

typedef struct task_uid_lookup_job
{
  int64 i64TaskID;
  int64 i64ProjID;
  char acTaskUID[BF_TASK_UID_CAP];
  char acProjUID[64];
  bf_task_uid_lookup_cb pfDone;
  void *pvUser;
} task_uid_lookup_job_st;

static int task__lookup_uid_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  task_uid_lookup_job_st *pstJ = (task_uid_lookup_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if (pstJ->i64ProjID > 0)
  {
    iRc = dm_db_prep(pstDb, "SELECT proj_uid FROM chat_proj WHERE id=?1;", &pstStmt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      task__copy_str(pstJ->acProjUID, sizeof(pstJ->acProjUID), dm_db_col_text(pstStmt, 0));
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  if (pstJ->i64TaskID > 0)
  {
    if (pstJ->i64ProjID > 0)
    {
      /* 强约束 AND proj_id=?2，杜绝主从行号巧合命中其它项目本地任务 */
      iRc =
          dm_db_prep(pstDb, "SELECT task_uid FROM task_item WHERE id=?1 AND proj_id=?2;", &pstStmt);
      if (DM_OK != iRc)
      {
        return iRc;
      }
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64TaskID);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ProjID);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        task__copy_str(pstJ->acTaskUID, sizeof(pstJ->acTaskUID), dm_db_col_text(pstStmt, 0));
      }
      dm_db_finalize(pstStmt);
    }
    else
    {
      iRc = dm_db_prep(pstDb,
                       "SELECT t.task_uid, COALESCE(p.proj_uid, '') "
                       "FROM task_item t LEFT JOIN chat_proj p ON p.id=t.proj_id "
                       "WHERE t.id=?1;",
                       &pstStmt);
      if (DM_OK != iRc)
      {
        return iRc;
      }
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64TaskID);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        task__copy_str(pstJ->acTaskUID, sizeof(pstJ->acTaskUID), dm_db_col_text(pstStmt, 0));
        if ('\0' == pstJ->acProjUID[0])
        {
          task__copy_str(pstJ->acProjUID, sizeof(pstJ->acProjUID), dm_db_col_text(pstStmt, 1));
        }
      }
      dm_db_finalize(pstStmt);
    }
  }
  return DM_OK;
}

static void task__lookup_uid_done(dm_in int iRc, dm_io void *pvUser)
{
  task_uid_lookup_job_st *pstJ = (task_uid_lookup_job_st *)pvUser;

  if (NULL == pstJ)
  {
    return;
  }
  if ((DM_OK == iRc) && (pstJ->i64TaskID > 0) && ('\0' != pstJ->acTaskUID[0]))
  {
    task__uid_cache_put(pstJ->i64TaskID, pstJ->acTaskUID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->acTaskUID, pstJ->acProjUID, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_task_lookup_uid_async(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                             dm_in bf_task_uid_lookup_cb pfDone, dm_io void *pvUser)
{
  task_uid_lookup_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pfDone) || ((i64TaskID <= 0) && (i64ProjID <= 0)))
  {
    return DM_INVALID;
  }
  pstJ = (task_uid_lookup_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64TaskID = i64TaskID;
  pstJ->i64ProjID = i64ProjID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(task__lookup_uid_db_job, task__lookup_uid_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}
