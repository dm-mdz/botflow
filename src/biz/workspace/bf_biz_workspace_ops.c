/**
 ******************************************************************************
 * @file    bf_biz_workspace_ops.c
 * @brief   B1 项目归档/恢复/保护态删除与复制团队/深度分叉实现。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.workspace"

#include "bf_biz_workspace_priv.h"

#include "../../svc/sync/bf_svc_sync.h"

#include <stdio.h>
#include <string.h>

/* ======================== 归档/恢复与删除（含保护态校验） ======================== */

typedef struct ws_proj_state_job
{
  int64 i64ProjID;
  bool_t bFlag; /* archived 或 force */
  char acProjUID[BF_WS_UID_CAP];
  char aacDelBotUids[64][BF_WS_UID_CAP];
  uint32 u32DelBotUidCnt;
  int64 i64NowMs;
  bf_ws_op_cb pfDone;
  void *pvUser;
} ws_proj_state_job_st;

static void ws__proj_del_botdir_get_cb(dm_in int iRc, dm_in const bf_ws_bot_dir_st *pstRes,
                                       dm_io void *pvUser)
{
  (void)pvUser;
  if ((DM_OK == iRc) && (NULL != pstRes) && ('\0' != pstRes->acLocalWorkDir[0]))
  {
    (void)bf_ws_bot_work_dir_set(pstRes->acBotUID, pstRes->acDeviceID, g_stWsMgr.acLocalOs, "",
                                 NULL, NULL);
  }
}

static int ws__proj_archive_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_proj_state_job_st *pstJ = (ws_proj_state_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb, "SELECT proj_uid FROM chat_proj WHERE id=?1;", &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    bf_str_copy(pstJ->acProjUID, sizeof(pstJ->acProjUID), dm_db_col_text(pstStmt, 0));
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_DB_ROW != iRc)
  {
    dm_db_rollback(pstDb);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }

  iRc = dm_db_prep(pstDb, "UPDATE chat_proj SET archived=?1, updated_ms=?2 WHERE id=?3;", &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_int(pstStmt, 1, (DM_TRUE == pstJ->bFlag) ? 1 : 0);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64NowMs);
  (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64ProjID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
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

static void ws__proj_archive_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_proj_state_job_st *pstJ = (ws_proj_state_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    if (NULL != g_stWsMgr.stHooks.pfOnProjArchived)
    {
      g_stWsMgr.stHooks.pfOnProjArchived(pstJ->i64ProjID, pstJ->acProjUID, pstJ->bFlag,
                                         g_stWsMgr.stHooks.pvUser);
    }
    (void)sync_notify_change("proj", pstJ->acProjUID, NULL);
    ws__emit_proj_event((DM_TRUE == pstJ->bFlag) ? "archived" : "restored", pstJ->i64ProjID,
                        pstJ->acProjUID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_ws_proj_archive(dm_in int64 i64ProjID, dm_in bool_t bArchived, dm_in bf_ws_op_cb pfDone,
                       dm_io void *pvUser)
{
  ws_proj_state_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64ProjID <= 0)
  {
    return DM_INVALID;
  }
  pstJ = (ws_proj_state_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  pstJ->bFlag = bArchived;
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(ws__proj_archive_db_job, ws__proj_archive_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

static int ws__proj_delete_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_proj_state_job_st *pstJ = (ws_proj_state_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb, "SELECT proj_uid FROM chat_proj WHERE id=?1;", &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    bf_str_copy(pstJ->acProjUID, sizeof(pstJ->acProjUID), dm_db_col_text(pstStmt, 0));
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_DB_ROW != iRc)
  {
    dm_db_rollback(pstDb);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }

  /* 记录该项目下属 Bot UID，供主线程收尾回调异步清理本机 ws_bot_work_dir（BF-539） */
  if (DM_OK == dm_db_prep(pstDb, "SELECT bot_uid FROM chat_bot WHERE proj_id=?1;", &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
    while ((DM_DB_ROW == dm_db_step(pstStmt)) && (pstJ->u32DelBotUidCnt < 64u))
    {
      const char *pcBUid = dm_db_col_text(pstStmt, 0);
      if ((NULL != pcBUid) && ('\0' != pcBUid[0]))
      {
        bf_str_copy(pstJ->aacDelBotUids[pstJ->u32DelBotUidCnt++], BF_WS_UID_CAP, pcBUid);
      }
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  /* 级联删除 B1 独占表记录（绝不删磁盘源码目录！） */
  iRc = dm_db_prep(pstDb, "DELETE FROM dev_proj_workspace WHERE proj_uid=?1;", &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, pstJ->acProjUID, -1);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb, "DELETE FROM proj_ui_pref WHERE proj_uid=?1;", &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acProjUID, -1);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb, "DELETE FROM chat_proj WHERE id=?1;", &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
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

static void ws__proj_delete_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_proj_state_job_st *pstJ = (ws_proj_state_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    uint32 u32Bi = 0u;
    ws__cache_ws_remove_proj(pstJ->acProjUID);
    ws__cache_mgr_remove(pstJ->i64ProjID);
    ws__cache_exec_devs_remove(pstJ->i64ProjID);
    for (u32Bi = 0u; u32Bi < pstJ->u32DelBotUidCnt; u32Bi++)
    {
      (void)bf_ws_bot_work_dir_get(pstJ->aacDelBotUids[u32Bi], g_stWsMgr.acLocalDeviceID,
                                   ws__proj_del_botdir_get_cb, NULL);
    }
    if (NULL != g_stWsMgr.stHooks.pfOnProjDeleted)
    {
      g_stWsMgr.stHooks.pfOnProjDeleted(pstJ->i64ProjID, pstJ->acProjUID, g_stWsMgr.stHooks.pvUser);
    }
    (void)sync_notify_delete("proj", pstJ->acProjUID);
    ws__emit_proj_event("deleted", pstJ->i64ProjID, pstJ->acProjUID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_ws_proj_delete(dm_in int64 i64ProjID, dm_in bool_t bForce, dm_in bf_ws_op_cb pfDone,
                      dm_io void *pvUser)
{
  ws_proj_state_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64ProjID <= 0)
  {
    return DM_INVALID;
  }
  if (NULL != g_stWsMgr.stHooks.pfCheckProjDelete)
  {
    iRc = g_stWsMgr.stHooks.pfCheckProjDelete(i64ProjID, "", bForce, g_stWsMgr.stHooks.pvUser);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }

  pstJ = (ws_proj_state_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  pstJ->bFlag = bForce;
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(ws__proj_delete_db_job, ws__proj_delete_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== 复制项目团队 / 深度分叉 ======================== */

typedef struct ws_proj_copy_job
{
  int64 i64SrcProjID;
  char acNewProjUID[BF_WS_UID_CAP];
  char acName[128];
  char acWorkDir[BF_WS_PATH_CAP];
  bool_t bHasExplicitDir;
  bool_t bPathExists;
  char acDeviceID[BF_WS_DEV_ID_CAP];
  bool_t bDeepCopy;
  bool_t bCopyMemory;
  int64 i64NowMs;
  char acFinalWorkDir[BF_WS_PATH_CAP];
  bool_t bUsedDbCopyHook;
  bf_ws_extra_dir_res_st *pastExtraCaches;
  uint32 u32ExtraCacheCount;
  bf_ws_proj_create_res_st stRes;
  bf_ws_proj_create_cb pfDone;
  void *pvUser;
} ws_proj_copy_job_st;

static int ws__proj_copy_extra_dirs_db(dm_in dm_db_st *pstDb,
                                       dm_in const bf_ws_id_pair_st *pastPairs,
                                       dm_in uint32 u32PairCnt, dm_in int64 i64NowMs,
                                       dm_out bf_ws_extra_dir_res_st **ppastCachesOut,
                                       dm_out uint32 *pu32CacheCntOut)
{
  bf_ws_extra_dir_res_st *pastCaches = NULL;
  uint32 u32CacheCap = 0u;
  uint32 u32CacheCnt = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  *ppastCachesOut = NULL;
  *pu32CacheCntOut = 0u;
  if ((NULL == pastPairs) || (0u == u32PairCnt))
  {
    return DM_OK;
  }

  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32PairCnt); u32I++)
  {
    dm_stmt_st *pstStmt = NULL;
    iRc = dm_db_prep(pstDb,
                     "INSERT OR IGNORE INTO bot_extra_dir("
                     "bot_id, device_id, dir_path, sort_order, created_ms) "
                     "SELECT ?1, device_id, dir_path, sort_order, ?2 "
                     "FROM bot_extra_dir WHERE bot_id=?3;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pastPairs[u32I].i64NewID);
      (void)dm_db_bind_int64(pstStmt, 2, i64NowMs);
      (void)dm_db_bind_int64(pstStmt, 3, pastPairs[u32I].i64OldID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }

  /* 收集新 Bot 的各设备附加目录快照，供主线程刷新内存缓存 */
  u32CacheCap = u32PairCnt * 2u;
  if (u32CacheCap < 8u)
  {
    u32CacheCap = 8u;
  }
  pastCaches = (bf_ws_extra_dir_res_st *)dm_calloc_tag(u32CacheCap, sizeof(*pastCaches),
                                                       DM_MEM_TAG_SCENARIO);
  if (NULL == pastCaches)
  {
    return DM_ALLOC;
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32PairCnt); u32I++)
  {
    dm_stmt_st *pstStmt = NULL;
    iRc = dm_db_prep(pstDb,
                     "SELECT device_id, dir_path FROM bot_extra_dir "
                     "WHERE bot_id=?1 ORDER BY device_id ASC, sort_order ASC, id ASC;",
                     &pstStmt);
    if (DM_OK != iRc)
    {
      break;
    }
    (void)dm_db_bind_int64(pstStmt, 1, pastPairs[u32I].i64NewID);
    while (DM_DB_ROW == (iRc = dm_db_step(pstStmt)))
    {
      const char *pcDev = dm_db_col_text(pstStmt, 0);
      const char *pcDir = dm_db_col_text(pstStmt, 1);
      bf_ws_extra_dir_res_st *pstSlot = NULL;
      if ((u32CacheCnt > 0u) &&
          (pastCaches[u32CacheCnt - 1u].i64BotID == pastPairs[u32I].i64NewID) &&
          (0 == strcmp(pastCaches[u32CacheCnt - 1u].acDeviceID, (NULL != pcDev) ? pcDev : "")))
      {
        pstSlot = &pastCaches[u32CacheCnt - 1u];
      }
      else if (u32CacheCnt < u32CacheCap)
      {
        pstSlot = &pastCaches[u32CacheCnt++];
        pstSlot->i64BotID = pastPairs[u32I].i64NewID;
        bf_str_copy(pstSlot->acDeviceID, sizeof(pstSlot->acDeviceID), pcDev);
      }
      if ((NULL != pstSlot) && (pstSlot->u32Count < BF_WS_EXTRA_DIR_MAX))
      {
        bf_str_copy(pstSlot->astDirs[pstSlot->u32Count].acDirPath,
                    sizeof(pstSlot->astDirs[pstSlot->u32Count].acDirPath), pcDir);
        pstSlot->u32Count++;
      }
    }
    dm_db_finalize(pstStmt);
    if (DM_DB_ROW == iRc)
    {
      iRc = DM_OK;
    }
  }
  if ((DM_OK != iRc) || (0u == u32CacheCnt))
  {
    dm_free_tag(pastCaches);
    return iRc;
  }
  *ppastCachesOut = pastCaches;
  *pu32CacheCntOut = u32CacheCnt;
  return DM_OK;
}

static int ws__proj_copy_run_db_hook(dm_in dm_db_st *pstDb, dm_io ws_proj_copy_job_st *pstJ,
                                     dm_in int64 i64SrcMgrBotID)
{
  bf_ws_id_pair_st *pastPairs = NULL;
  uint32 u32PairCnt = 0u;
  bool_t bCopyMem = (DM_TRUE == pstJ->bDeepCopy) ? DM_TRUE : pstJ->bCopyMemory;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  pastPairs = (bf_ws_id_pair_st *)dm_calloc_tag(256u, sizeof(*pastPairs), DM_MEM_TAG_SCENARIO);
  if (NULL == pastPairs)
  {
    return DM_ALLOC;
  }
  iRc = g_stWsMgr.stHooks.pfOnProjCopyDb(
      pstDb, pstJ->i64SrcProjID, pstJ->stRes.i64ID, pstJ->stRes.acProjUID, i64SrcMgrBotID,
      pstJ->bDeepCopy, bCopyMem, DM_TRUE, &pstJ->stRes.i64ManagerBotID, &pstJ->stRes.i64DmConvID,
      pastPairs, 256u, &u32PairCnt, g_stWsMgr.stHooks.pvUser);
  if ((DM_OK == iRc) && (u32PairCnt > 0u))
  {
    iRc = ws__proj_copy_extra_dirs_db(pstDb, pastPairs, u32PairCnt, pstJ->i64NowMs,
                                      &pstJ->pastExtraCaches, &pstJ->u32ExtraCacheCount);
  }
  if ((DM_OK == iRc) && (pstJ->stRes.i64ManagerBotID > 0))
  {
    iRc = dm_db_prep(pstDb, "UPDATE chat_proj SET manager_bot_id=?1, updated_ms=?2 WHERE id=?3;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->stRes.i64ManagerBotID);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64NowMs);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->stRes.i64ID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  pstJ->bUsedDbCopyHook = DM_TRUE;
  dm_free_tag(pastPairs);
  return iRc;
}

static int ws__proj_copy_set_mgr_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_proj_copy_job_st *pstJ = (ws_proj_copy_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb, "UPDATE chat_proj SET manager_bot_id=?1, updated_ms=?2 WHERE id=?3;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->stRes.i64ManagerBotID);
  (void)dm_db_bind_int64(pstStmt, 2, bf_now_utc_ms());
  (void)dm_db_bind_int64(pstStmt, 3, pstJ->stRes.i64ID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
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

static void ws__proj_copy_set_mgr_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_proj_copy_job_st *pstJ = (ws_proj_copy_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    if (pstJ->stRes.i64ManagerBotID > 0)
    {
      ws__cache_mgr_upsert(pstJ->stRes.i64ID, pstJ->stRes.i64ManagerBotID);
    }
    ws__cache_exec_devs_upsert(pstJ->stRes.i64ID, "");
    (void)sync_notify_change("proj", pstJ->stRes.acProjUID, NULL);
    ws__emit_proj_event("copied", pstJ->stRes.i64ID, pstJ->stRes.acProjUID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

static int ws__proj_copy_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_proj_copy_job_st *pstJ = (ws_proj_copy_job_st *)pvUser;
  bf_proj_st stSrc;
  dm_stmt_st *pstStmt = NULL;
  int64 i64Total = 0;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = ws__read_proj_one_db(pstDb, pstJ->i64SrcProjID, NULL, pstJ->acDeviceID, &stSrc);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  iRc = dm_db_prep(pstDb, "SELECT COUNT(*) FROM chat_proj;", &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    i64Total = dm_db_col_int64(pstStmt, 0);
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (i64Total >= (int64)BF_WS_PROJ_MAX)
  {
    dm_db_rollback(pstDb);
    return DM_RANGE;
  }

  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO chat_proj("
      "proj_uid, name, stage, description, stages_json, manager_bot_id, ext_director, archived, "
      "sort_order, created_ms, updated_ms) "
      "VALUES(?1, ?2, ?3, ?4, ?5, 0, ?6, 0, ?7, ?8, ?8);",
      &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pstJ->acNewProjUID, -1);
  (void)dm_db_bind_text(pstStmt, 2, pstJ->acName, -1);
  (void)dm_db_bind_text(pstStmt, 3, stSrc.acStage, -1);
  (void)dm_db_bind_text(pstStmt, 4, stSrc.acDesc, -1);
  (void)dm_db_bind_text(pstStmt, 5, stSrc.acStagesJson, -1);
  (void)dm_db_bind_int(pstStmt, 6, (DM_TRUE == stSrc.bExtDirector) ? 1 : 0);
  (void)dm_db_bind_int(pstStmt, 7, (int)i64Total);
  (void)dm_db_bind_int64(pstStmt, 8, pstJ->i64NowMs);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  pstJ->stRes.i64ID = dm_db_last_rowid(pstDb);
  bf_str_copy(pstJ->stRes.acProjUID, sizeof(pstJ->stRes.acProjUID), pstJ->acNewProjUID);

  iRc = dm_db_prep(pstDb,
                   "INSERT INTO proj_ui_pref(proj_uid, home_modules_json, updated_ms) "
                   "VALUES(?1, ?2, ?3) ON CONFLICT(proj_uid) DO UPDATE SET "
                   "home_modules_json=excluded.home_modules_json, updated_ms=excluded.updated_ms;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, pstJ->acNewProjUID, -1);
    (void)dm_db_bind_text(pstStmt, 2, stSrc.acHomeModulesJson, -1);
    (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64NowMs);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  /* work_dir 留空沿用源项目本机目录 */
  if (DM_TRUE == pstJ->bHasExplicitDir)
  {
    bf_str_copy(pstJ->acFinalWorkDir, sizeof(pstJ->acFinalWorkDir), pstJ->acWorkDir);
    pstJ->stRes.bPathExists = pstJ->bPathExists;
  }
  else
  {
    bf_str_copy(pstJ->acFinalWorkDir, sizeof(pstJ->acFinalWorkDir), stSrc.acLocalWorkDir);
    pstJ->stRes.bPathExists = stSrc.bPathExists;
  }
  if ((DM_OK == iRc) && ('\0' != pstJ->acFinalWorkDir[0]))
  {
    iRc =
        dm_db_prep(pstDb,
                   "INSERT OR REPLACE INTO dev_proj_workspace("
                   "proj_uid, device_id, local_work_dir, repo_remote_url, sync_mode, path_exists, "
                   "updated_ms) VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7);",
                   &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acNewProjUID, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->acDeviceID, -1);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->acFinalWorkDir, -1);
      (void)dm_db_bind_text(pstStmt, 4, stSrc.acRepoRemoteUrl, -1);
      (void)dm_db_bind_text(pstStmt, 5, ('\0' != stSrc.acSyncMode[0]) ? stSrc.acSyncMode : "manual",
                            -1);
      (void)dm_db_bind_int(pstStmt, 6, (DM_TRUE == pstJ->stRes.bPathExists) ? 1 : 0);
      (void)dm_db_bind_int64(pstStmt, 7, pstJ->i64NowMs);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }

  if ((DM_OK == iRc) && (NULL != g_stWsMgr.stHooks.pfOnProjCopyDb))
  {
    iRc = ws__proj_copy_run_db_hook(pstDb, pstJ, stSrc.i64ManagerBotID);
  }

  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
    if (NULL != pstJ->pastExtraCaches)
    {
      dm_free_tag(pstJ->pastExtraCaches);
      pstJ->pastExtraCaches = NULL;
      pstJ->u32ExtraCacheCount = 0u;
    }
  }
  return iRc;
}

static void ws__proj_copy_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_proj_copy_job_st *pstJ = (ws_proj_copy_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    if ('\0' != pstJ->acFinalWorkDir[0])
    {
      ws__cache_ws_upsert(pstJ->acNewProjUID, pstJ->acDeviceID, pstJ->acFinalWorkDir,
                          pstJ->stRes.bPathExists);
    }
    if (DM_TRUE == pstJ->bUsedDbCopyHook)
    {
      uint32 u32I = 0u;
      if (pstJ->stRes.i64ManagerBotID > 0)
      {
        ws__cache_mgr_upsert(pstJ->stRes.i64ID, pstJ->stRes.i64ManagerBotID);
      }
      ws__cache_exec_devs_upsert(pstJ->stRes.i64ID, "");
      for (u32I = 0u; u32I < pstJ->u32ExtraCacheCount; u32I++)
      {
        const bf_ws_extra_dir_res_st *pstE = &pstJ->pastExtraCaches[u32I];
        ws__cache_extra_replace(pstE->i64BotID, pstE->acDeviceID, pstE->astDirs, pstE->u32Count);
      }
      if (NULL != g_stWsMgr.stHooks.pfOnProjCopyPost)
      {
        g_stWsMgr.stHooks.pfOnProjCopyPost(pstJ->stRes.i64ID, g_stWsMgr.stHooks.pvUser);
      }
    }
    else if (NULL != g_stWsMgr.stHooks.pfOnProjCopy)
    {
      /* deep_copy 强制复制记忆且显式排除 chat_session_ref */
      bool_t bCopyMem = (DM_TRUE == pstJ->bDeepCopy) ? DM_TRUE : pstJ->bCopyMemory;
      int iHookRc = g_stWsMgr.stHooks.pfOnProjCopy(
          pstJ->i64SrcProjID, pstJ->stRes.i64ID, pstJ->stRes.acProjUID, pstJ->bDeepCopy, bCopyMem,
          DM_TRUE, &pstJ->stRes.i64ManagerBotID, &pstJ->stRes.i64DmConvID,
          g_stWsMgr.stHooks.pvUser);
      if ((DM_OK == iHookRc) && (pstJ->stRes.i64ManagerBotID > 0))
      {
        int iSubRc = dm_db_submit(ws__proj_copy_set_mgr_db_job, ws__proj_copy_set_mgr_done, pstJ);
        if (DM_OK == iSubRc)
        {
          return;
        }
        iRc = iSubRc;
      }
      else if (DM_OK != iHookRc)
      {
        iRc = iHookRc;
      }
    }
    if (DM_OK == iRc)
    {
      (void)sync_notify_change("proj", pstJ->stRes.acProjUID, NULL);
      ws__emit_proj_event("copied", pstJ->stRes.i64ID, pstJ->stRes.acProjUID);
    }
  }
  if (NULL != pstJ->pastExtraCaches)
  {
    dm_free_tag(pstJ->pastExtraCaches);
    pstJ->pastExtraCaches = NULL;
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_ws_proj_copy(dm_in const bf_ws_proj_copy_req_st *pstReq, dm_in bf_ws_proj_create_cb pfDone,
                    dm_io void *pvUser)
{
  ws_proj_copy_job_st *pstJ = NULL;
  char acName[128];
  size_t uLen = 0u;
  bf_ws_check_res_st stChk;
  int iRc = DM_OK;

  if ((NULL == pstReq) || (pstReq->i64SrcProjID <= 0) || (NULL == pstReq->pcName))
  {
    return DM_INVALID;
  }
  uLen = ws__trim_copy(acName, sizeof(acName), pstReq->pcName);
  if ((0u == uLen) || (uLen > BF_WS_NAME_MAX))
  {
    return DM_INVALID;
  }

  memset(&stChk, 0, sizeof(stChk));
  if ((NULL != pstReq->pcWorkDir) && ('\0' != pstReq->pcWorkDir[0]))
  {
    iRc = bf_ws_validate_and_norm_dir(pstReq->pcWorkDir, g_stWsMgr.acLocalOs, &stChk);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }

  pstJ = (ws_proj_copy_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64SrcProjID = pstReq->i64SrcProjID;
  ws__gen_uuid_v4(pstJ->acNewProjUID, sizeof(pstJ->acNewProjUID));
  bf_str_copy(pstJ->acName, sizeof(pstJ->acName), acName);
  bf_str_copy(pstJ->acDeviceID, sizeof(pstJ->acDeviceID), ws__effective_dev(pstReq->pcDeviceID));
  if ((NULL != pstReq->pcWorkDir) && ('\0' != pstReq->pcWorkDir[0]))
  {
    pstJ->bHasExplicitDir = DM_TRUE;
    bf_str_copy(pstJ->acWorkDir, sizeof(pstJ->acWorkDir), stChk.acNormPath);
    pstJ->bPathExists = stChk.bExists;
  }
  pstJ->bDeepCopy = pstReq->bDeepCopy;
  pstJ->bCopyMemory = (DM_TRUE == pstReq->bDeepCopy) ? DM_TRUE : pstReq->bCopyMemory;
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(ws__proj_copy_db_job, ws__proj_copy_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}
