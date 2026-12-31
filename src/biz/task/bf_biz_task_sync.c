/**
 ******************************************************************************
 * @file    bf_biz_task_sync.c
 * @brief   B3 任务看板/批次/决策/定时/暂停（task_batch/task/task_decision/
 *          task_schedule/task_pause）M3 跨设备同步注册与 UID 映射实现。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.task.sync"

#include "bf_biz_task_priv.h"
#include "common/bf_jbuf.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm/sha256.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_SYNC_DIGEST_UID_CAP 500u

static bool_t task_sync__table_exists_db(dm_in dm_db_st *pstDb, dm_in const char *pcTable)
{
  dm_stmt_st *pstS = NULL;
  bool_t bExists = DM_FALSE;

  if ((NULL == pstDb) || (NULL == pcTable) || ('\0' == pcTable[0]))
  {
    return DM_FALSE;
  }
  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1;", &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcTable, -1);
    bExists = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
  }
  return bExists;
}

static int64 task_sync__id_by_uid_db(dm_in dm_db_st *pstDb, dm_in const char *pcSql,
                                     dm_in const char *pcUid)
{
  dm_stmt_st *pstS = NULL;
  int64 i64ID = 0;
  if ((NULL == pcUid) || ('\0' == pcUid[0]))
  {
    return 0;
  }
  if (DM_OK == dm_db_prep(pstDb, pcSql, &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      i64ID = dm_db_col_int64(pstS, 0);
    }
    dm_db_finalize(pstS);
  }
  return i64ID;
}

static void task_sync__uid_by_id_db(dm_in dm_db_st *pstDb, dm_in const char *pcSql,
                                    dm_in int64 i64ID, dm_out char *pcOut, dm_in size_t uCap)
{
  dm_stmt_st *pstS = NULL;
  pcOut[0] = '\0';
  if (i64ID <= 0)
  {
    return;
  }
  if (DM_OK == dm_db_prep(pstDb, pcSql, &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64ID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      task__copy_str(pcOut, uCap, dm_db_col_text(pstS, 0));
    }
    dm_db_finalize(pstS);
  }
}

static int task_sync__write_mut(dm_io dm_json_mut_doc_t *pstDoc, dm_out char **ppcOut)
{
  size_t uLen = 0u;
  char *pcRaw = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcRaw)
  {
    return DM_ALLOC;
  }
  *ppcOut = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == *ppcOut)
  {
    dm_json_free(pcRaw);
    return DM_ALLOC;
  }
  memcpy(*ppcOut, pcRaw, uLen);
  (*ppcOut)[uLen] = '\0';
  dm_json_free(pcRaw);
  return DM_OK;
}

static int task_sync__digest_sql_db(dm_in dm_db_st *pstDb, dm_in const char *pcType,
                                    dm_in const char *pcSql, dm_in uint32 u32UidCap,
                                    dm_out bf_sync_digest_st *pstOut)
{
  dm_stmt_st *pstS = NULL;
  bf_jbuf_st stJb;
  dm_sha256_ctx_t stSha;
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  bool_t bCapExceeded = DM_FALSE;
  int iRc = DM_OK;

  memset(pstOut, 0, sizeof(*pstOut));
  task__copy_str(pstOut->acEntityType, sizeof(pstOut->acEntityType), pcType);
  if ((DM_OK != bf_jbuf_init(&stJb, 256u, DM_MEM_TAG_SCENARIO)) ||
      (DM_OK != bf_jbuf_append_c(&stJb, '[')))
  {
    bf_jbuf_fini(&stJb);
    return DM_ALLOC;
  }
  dm_sha256_init(&stSha);
  iRc = dm_db_prep(pstDb, pcSql, &pstS);
  if (DM_OK != iRc)
  {
    bf_jbuf_fini(&stJb);
    return iRc;
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    const char *pcU = dm_db_col_text(pstS, 0);
    if ((NULL == pcU) || ('\0' == pcU[0]))
      continue;
    (void)dm_sha256_update(&stSha, pcU, strlen(pcU));
    (void)dm_sha256_update(&stSha, "\n", 1u);
    pstOut->u32LiveCount++;
    if (DM_TRUE == bCapExceeded)
      continue;
    if ((u32UidCap > 0u) && (pstOut->u32LiveCount > u32UidCap))
    {
      bf_jbuf_fini(&stJb);
      if ((DM_OK != bf_jbuf_init(&stJb, 4u, DM_MEM_TAG_SCENARIO)) ||
          (DM_OK != bf_jbuf_append_c(&stJb, '[')))
      {
        dm_db_finalize(pstS);
        bf_jbuf_fini(&stJb);
        return DM_ALLOC;
      }
      pstOut->bTruncated = DM_TRUE;
      bCapExceeded = DM_TRUE;
      continue;
    }
    if (((pstOut->u32LiveCount > 1u) && (DM_OK != bf_jbuf_append_c(&stJb, ','))) ||
        (DM_OK != bf_jbuf_append_json_str(&stJb, pcU)))
    {
      dm_db_finalize(pstS);
      bf_jbuf_fini(&stJb);
      return DM_ALLOC;
    }
  }
  dm_db_finalize(pstS);
  if ((DM_OK != iRc) || (DM_OK != bf_jbuf_append_c(&stJb, ']')))
  {
    bf_jbuf_fini(&stJb);
    return (DM_OK != iRc) ? iRc : DM_ALLOC;
  }
  dm_sha256_final(&stSha, au8Dig);
  (void)dm_sha256_to_hex(au8Dig, pstOut->acSha256Hex, sizeof(pstOut->acSha256Hex));
  pstOut->pcLiveUidsJson = stJb.pcBuf;
  return DM_OK;
}

/* ======================== 1. task_batch ======================== */

static int task_sync__batch_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                   dm_out char **ppcOut, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  char acProjUid[64];
  char acBotUid[64];
  int iRc = DM_OK;
  (void)pvCtx;
  iRc = dm_db_prep(pstDb,
                   "SELECT proj_id, title, mode, quorum_cnt, total_cnt, done_cnt, wakeup_bot_id, "
                   "timeout_ms, status, created_ms, updated_ms, parent_task_id, verbatim_intent, "
                   "ref_files_json FROM task_batch WHERE batch_uid=?1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  task_sync__uid_by_id_db(pstDb, "SELECT proj_uid FROM chat_proj WHERE id=?1;",
                          dm_db_col_int64(pstS, 0), acProjUid, sizeof(acProjUid));
  task_sync__uid_by_id_db(pstDb, "SELECT bot_uid FROM chat_bot WHERE id=?1;",
                          dm_db_col_int64(pstS, 6), acBotUid, sizeof(acBotUid));
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    dm_db_finalize(pstS);
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "batch_uid", pcUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "proj_uid", acProjUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "title", dm_db_col_text(pstS, 1));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "mode", dm_db_col_text(pstS, 2));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "quorum_cnt", dm_db_col_int(pstS, 3));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "total_cnt", dm_db_col_int(pstS, 4));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "done_cnt", dm_db_col_int(pstS, 5));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "wakeup_bot_uid", acBotUid);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "timeout_ms", dm_db_col_int64(pstS, 7));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "status", dm_db_col_text(pstS, 8));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "created_ms", dm_db_col_int64(pstS, 9));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", dm_db_col_int64(pstS, 10));
  task__sync_add_handoff_fields_db(pstDb, pstDoc, pstO, dm_db_col_int64(pstS, 11),
                                   dm_db_col_text(pstS, 12), dm_db_col_text(pstS, 13), NULL, NULL);
  dm_db_finalize(pstS);
  return task_sync__write_mut(pstDoc, ppcOut);
}

static int task_sync__batch_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                     dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 65536u, &iErr);
  const dm_json_val_t *pstR = NULL;
  dm_stmt_st *pstS = NULL;
  int64 i64ProjID = 0;
  int64 i64BotID = 0;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;
  (void)pvCtx;
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  i64ProjID = task_sync__id_by_uid_db(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;",
                                      dm_json_str(pstR, "/proj_uid", ""));
  if (i64ProjID <= 0)
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  i64BotID = task_sync__id_by_uid_db(pstDb, "SELECT id FROM chat_bot WHERE bot_uid=?1;",
                                     dm_json_str(pstR, "/wakeup_bot_uid", ""));
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO task_batch(batch_uid, proj_id, title, mode, quorum_cnt, total_cnt, done_cnt, "
      "wakeup_bot_id, timeout_ms, status, created_ms, updated_ms) "
      "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12) "
      "ON CONFLICT(batch_uid) DO UPDATE SET title=excluded.title, done_cnt=excluded.done_cnt, "
      "status=excluded.status, updated_ms=excluded.updated_ms "
      "WHERE excluded.updated_ms>=task_batch.updated_ms "
      "AND NOT (task_batch.status IN ('DONE','TIMED_OUT') AND excluded.status='OPEN');",
      &pstS);
  if (DM_OK == iRc)
  {
    const char *pcStatus = dm_json_str(pstR, "/status", "OPEN");
    int64 i64TimeoutMs = dm_json_int(pstR, "/timeout_ms", 0);
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    (void)dm_db_bind_int64(pstS, 2, i64ProjID);
    (void)dm_db_bind_text(pstS, 3, dm_json_str(pstR, "/title", ""), -1);
    (void)dm_db_bind_text(pstS, 4, dm_json_str(pstR, "/mode", "ALL"), -1);
    (void)dm_db_bind_int(pstS, 5, (int)dm_json_int(pstR, "/quorum_cnt", 0));
    (void)dm_db_bind_int(pstS, 6, (int)dm_json_int(pstR, "/total_cnt", 0));
    (void)dm_db_bind_int(pstS, 7, (int)dm_json_int(pstR, "/done_cnt", 0));
    (void)dm_db_bind_int64(pstS, 8, i64BotID);
    (void)dm_db_bind_int64(pstS, 9, i64TimeoutMs);
    (void)dm_db_bind_text(pstS, 10, pcStatus, -1);
    (void)dm_db_bind_int64(pstS, 11, dm_json_int(pstR, "/created_ms", i64Now));
    (void)dm_db_bind_int64(pstS, 12, dm_json_int(pstR, "/updated_ms", i64Now));
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
    if ((DM_OK == iRc) && (dm_db_changes(pstDb) > 0))
    {
      int64 i64BatchID =
          task_sync__id_by_uid_db(pstDb, "SELECT id FROM task_batch WHERE batch_uid=?1;", pcUid);
      iRc = task__sync_apply_handoff_db(pstDb, "task_batch", "batch_uid", pcUid, pstR, DM_FALSE);
      if (i64BatchID > 0)
        task__batch_sync_timer_op(
            ((0 == strcmp(pcStatus, "OPEN")) && (i64TimeoutMs > 0)) ? 2u : 1u, i64BatchID,
            ((0 == strcmp(pcStatus, "OPEN")) && (i64TimeoutMs > 0)) ? i64TimeoutMs : 0);
    }
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

static int task_sync__batch_del_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                   dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  int64 i64BatchID =
      task_sync__id_by_uid_db(pstDb, "SELECT id FROM task_batch WHERE batch_uid=?1;", pcUid);
  int iRc = dm_db_prep(pstDb, "DELETE FROM task_batch WHERE batch_uid=?1;", &pstS);
  (void)pvCtx;
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if ((DM_OK == iRc) && (i64BatchID > 0))
  {
    task__batch_sync_timer_op(1u, i64BatchID, 0);
  }
  return iRc;
}

static int task_sync__batch_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                   dm_io void *pvCtx)
{
  (void)pvCtx;
  return task_sync__digest_sql_db(
      pstDb, "task_batch", "SELECT batch_uid FROM task_batch ORDER BY batch_uid;", 0u, pstOut);
}

/* ======================== 2. task (task_item) ======================== */

static int task_sync__item_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                  dm_out char **ppcOut, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  char acProjUid[64];
  char acBatchUid[64];
  char acUpUid[64];
  char acBotUid[64];
  int iRc = DM_OK;
  (void)pvCtx;
  iRc = dm_db_prep(pstDb,
                   "SELECT proj_id, batch_id, upstream_id, assignee_bot_id, stage, title, "
                   "description, accept_criteria, status, progress_pct, submit_note, "
                   "reject_reason, reject_count, created_ms, updated_ms, parent_task_id, "
                   "verbatim_intent, ref_files_json, raw_metrics_json, blindspots_json "
                   "FROM task_item WHERE task_uid=?1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  task_sync__uid_by_id_db(pstDb, "SELECT proj_uid FROM chat_proj WHERE id=?1;",
                          dm_db_col_int64(pstS, 0), acProjUid, sizeof(acProjUid));
  task_sync__uid_by_id_db(pstDb, "SELECT batch_uid FROM task_batch WHERE id=?1;",
                          dm_db_col_int64(pstS, 1), acBatchUid, sizeof(acBatchUid));
  task_sync__uid_by_id_db(pstDb, "SELECT task_uid FROM task_item WHERE id=?1;",
                          dm_db_col_int64(pstS, 2), acUpUid, sizeof(acUpUid));
  task_sync__uid_by_id_db(pstDb, "SELECT bot_uid FROM chat_bot WHERE id=?1;",
                          dm_db_col_int64(pstS, 3), acBotUid, sizeof(acBotUid));
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    dm_db_finalize(pstS);
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "task_uid", pcUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "proj_uid", acProjUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "batch_uid", acBatchUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "upstream_uid", acUpUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "assignee_bot_uid", acBotUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "stage", dm_db_col_text(pstS, 4));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "title", dm_db_col_text(pstS, 5));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "description", dm_db_col_text(pstS, 6));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "accept_criteria", dm_db_col_text(pstS, 7));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "status", dm_db_col_text(pstS, 8));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "progress_pct", dm_db_col_int(pstS, 9));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "submit_note", dm_db_col_text(pstS, 10));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "reject_reason", dm_db_col_text(pstS, 11));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "reject_count", dm_db_col_int(pstS, 12));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "created_ms", dm_db_col_int64(pstS, 13));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", dm_db_col_int64(pstS, 14));
  task__sync_add_handoff_fields_db(pstDb, pstDoc, pstO, dm_db_col_int64(pstS, 15),
                                   dm_db_col_text(pstS, 16), dm_db_col_text(pstS, 17),
                                   dm_db_col_text(pstS, 18), dm_db_col_text(pstS, 19));
  dm_db_finalize(pstS);
  return task_sync__write_mut(pstDoc, ppcOut);
}

static int task_sync__item_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                    dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 65536u, &iErr);
  const dm_json_val_t *pstR = NULL;
  dm_stmt_st *pstS = NULL;
  int64 i64ProjID = 0;
  int64 i64BatchID = 0;
  int64 i64UpID = 0;
  int64 i64BotID = 0;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;
  (void)pvCtx;
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  i64ProjID = task_sync__id_by_uid_db(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;",
                                      dm_json_str(pstR, "/proj_uid", ""));
  if (i64ProjID <= 0)
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  i64BatchID = task_sync__id_by_uid_db(pstDb, "SELECT id FROM task_batch WHERE batch_uid=?1;",
                                       dm_json_str(pstR, "/batch_uid", ""));
  i64UpID = task_sync__id_by_uid_db(pstDb, "SELECT id FROM task_item WHERE task_uid=?1;",
                                    dm_json_str(pstR, "/upstream_uid", ""));
  i64BotID = task_sync__id_by_uid_db(pstDb, "SELECT id FROM chat_bot WHERE bot_uid=?1;",
                                     dm_json_str(pstR, "/assignee_bot_uid", ""));
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO task_item(task_uid, proj_id, batch_id, upstream_id, assignee_bot_id, stage, "
      "title, description, accept_criteria, status, progress_pct, submit_note, reject_reason, "
      "reject_count, created_ms, updated_ms) "
      "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16) "
      "ON CONFLICT(task_uid) DO UPDATE SET assignee_bot_id=excluded.assignee_bot_id, "
      "stage=excluded.stage, title=excluded.title, description=excluded.description, "
      "accept_criteria=excluded.accept_criteria, status=excluded.status, "
      "progress_pct=excluded.progress_pct, submit_note=excluded.submit_note, "
      "reject_reason=excluded.reject_reason, reject_count=excluded.reject_count, "
      "updated_ms=excluded.updated_ms "
      "WHERE excluded.updated_ms>=task_item.updated_ms "
      "AND NOT (task_item.status IN ('ACCEPTED','DONE','CANCELED','CANCELLED') "
      "AND excluded.status IN ('TODO','OPEN','DOING','IN_PROGRESS','REVIEW'));",
      &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    (void)dm_db_bind_int64(pstS, 2, i64ProjID);
    (void)dm_db_bind_int64(pstS, 3, i64BatchID);
    (void)dm_db_bind_int64(pstS, 4, i64UpID);
    (void)dm_db_bind_int64(pstS, 5, i64BotID);
    (void)dm_db_bind_text(pstS, 6, dm_json_str(pstR, "/stage", "制作"), -1);
    (void)dm_db_bind_text(pstS, 7, dm_json_str(pstR, "/title", ""), -1);
    (void)dm_db_bind_text(pstS, 8, dm_json_str(pstR, "/description", ""), -1);
    (void)dm_db_bind_text(pstS, 9, dm_json_str(pstR, "/accept_criteria", ""), -1);
    (void)dm_db_bind_text(pstS, 10, dm_json_str(pstR, "/status", "TODO"), -1);
    (void)dm_db_bind_int(pstS, 11, (int)dm_json_int(pstR, "/progress_pct", 0));
    (void)dm_db_bind_text(pstS, 12, dm_json_str(pstR, "/submit_note", ""), -1);
    (void)dm_db_bind_text(pstS, 13, dm_json_str(pstR, "/reject_reason", ""), -1);
    (void)dm_db_bind_int(pstS, 14, (int)dm_json_int(pstR, "/reject_count", 0));
    (void)dm_db_bind_int64(pstS, 15, dm_json_int(pstR, "/created_ms", i64Now));
    (void)dm_db_bind_int64(pstS, 16, dm_json_int(pstR, "/updated_ms", i64Now));
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
    if ((DM_OK == iRc) && (dm_db_changes(pstDb) > 0))
      iRc = task__sync_apply_handoff_db(pstDb, "task_item", "task_uid", pcUid, pstR, DM_TRUE);
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

static int task_sync__item_del_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, "DELETE FROM task_item WHERE task_uid=?1;", &pstS);
  (void)pvCtx;
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  return iRc;
}

static int task_sync__item_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                  dm_io void *pvCtx)
{
  (void)pvCtx;
  return task_sync__digest_sql_db(pstDb, "task",
                                  "SELECT task_uid FROM task_item ORDER BY task_uid;",
                                  BF_SYNC_DIGEST_UID_CAP, pstOut);
}

/* ======================== 3. task_decision ======================== */

static int task_sync__dec_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                 dm_out char **ppcOut, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  char acProjUid[64];
  char acConvUid[64];
  char acBotUid[64];
  int iRc = DM_OK;
  (void)pvCtx;
  iRc = dm_db_prep(pstDb,
                   "SELECT proj_id, conv_id, bot_id, title, context_text, options_json, required, "
                   "status, answer_opt, answer_note, m4_todo_id, expire_ms, created_ms, "
                   "updated_ms FROM task_decision WHERE decision_uid=?1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  task_sync__uid_by_id_db(pstDb, "SELECT proj_uid FROM chat_proj WHERE id=?1;",
                          dm_db_col_int64(pstS, 0), acProjUid, sizeof(acProjUid));
  task_sync__uid_by_id_db(pstDb, "SELECT conv_uid FROM chat_conv WHERE id=?1;",
                          dm_db_col_int64(pstS, 1), acConvUid, sizeof(acConvUid));
  task_sync__uid_by_id_db(pstDb, "SELECT bot_uid FROM chat_bot WHERE id=?1;",
                          dm_db_col_int64(pstS, 2), acBotUid, sizeof(acBotUid));
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    dm_db_finalize(pstS);
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "decision_uid", pcUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "proj_uid", acProjUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "conv_uid", acConvUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "bot_uid", acBotUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "title", dm_db_col_text(pstS, 3));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "context_text", dm_db_col_text(pstS, 4));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "options_json", dm_db_col_text(pstS, 5));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "required", dm_db_col_int(pstS, 6));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "status", dm_db_col_text(pstS, 7));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "answer_opt", dm_db_col_text(pstS, 8));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "answer_note", dm_db_col_text(pstS, 9));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "m4_todo_id", dm_db_col_text(pstS, 10));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "expire_ms", dm_db_col_int64(pstS, 11));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "created_ms", dm_db_col_int64(pstS, 12));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", dm_db_col_int64(pstS, 13));
  dm_db_finalize(pstS);
  return task_sync__write_mut(pstDoc, ppcOut);
}

static int task_sync__dec_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                   dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 65536u, &iErr);
  const dm_json_val_t *pstR = NULL;
  dm_stmt_st *pstS = NULL;
  int64 i64ProjID = 0;
  int64 i64ConvID = 0;
  int64 i64BotID = 0;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;
  (void)pvCtx;
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  i64ProjID = task_sync__id_by_uid_db(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;",
                                      dm_json_str(pstR, "/proj_uid", ""));
  if (i64ProjID <= 0)
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  i64ConvID = task_sync__id_by_uid_db(pstDb, "SELECT id FROM chat_conv WHERE conv_uid=?1;",
                                      dm_json_str(pstR, "/conv_uid", ""));
  i64BotID = task_sync__id_by_uid_db(pstDb, "SELECT id FROM chat_bot WHERE bot_uid=?1;",
                                     dm_json_str(pstR, "/bot_uid", ""));
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO task_decision(decision_uid, proj_id, conv_id, bot_id, title, context_text, "
      "options_json, required, status, answer_opt, answer_note, m4_todo_id, expire_ms, "
      "created_ms, updated_ms) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15) "
      "ON CONFLICT(decision_uid) DO UPDATE SET status=excluded.status, "
      "answer_opt=excluded.answer_opt, answer_note=excluded.answer_note, "
      "updated_ms=excluded.updated_ms "
      "WHERE task_decision.status != excluded.status "
      "OR task_decision.answer_opt != excluded.answer_opt "
      "OR task_decision.answer_note != excluded.answer_note "
      "OR task_decision.updated_ms < excluded.updated_ms;",
      &pstS);
  if (DM_OK == iRc)
  {
    const char *pcTitle = dm_json_str(pstR, "/title", "");
    const char *pcStatus = dm_json_str(pstR, "/status", "OPEN");
    const char *pcAnswerOpt = dm_json_str(pstR, "/answer_opt", "");
    const char *pcTodoID = dm_json_str(pstR, "/m4_todo_id", "");
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    (void)dm_db_bind_int64(pstS, 2, i64ProjID);
    (void)dm_db_bind_int64(pstS, 3, i64ConvID);
    (void)dm_db_bind_int64(pstS, 4, i64BotID);
    (void)dm_db_bind_text(pstS, 5, pcTitle, -1);
    (void)dm_db_bind_text(pstS, 6, dm_json_str(pstR, "/context_text", ""), -1);
    (void)dm_db_bind_text(pstS, 7, dm_json_str(pstR, "/options_json", "[]"), -1);
    (void)dm_db_bind_int(pstS, 8, (int)dm_json_int(pstR, "/required", 1));
    (void)dm_db_bind_text(pstS, 9, pcStatus, -1);
    (void)dm_db_bind_text(pstS, 10, pcAnswerOpt, -1);
    (void)dm_db_bind_text(pstS, 11, dm_json_str(pstR, "/answer_note", ""), -1);
    (void)dm_db_bind_text(pstS, 12, pcTodoID, -1);
    (void)dm_db_bind_int64(pstS, 13, dm_json_int(pstR, "/expire_ms", 0));
    (void)dm_db_bind_int64(pstS, 14, dm_json_int(pstR, "/created_ms", i64Now));
    (void)dm_db_bind_int64(pstS, 15, dm_json_int(pstR, "/updated_ms", i64Now));
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
    if ((DM_OK == iRc) && (dm_db_changes(pstDb) > 0))
    {
      task__dec_sync_q_push(pcUid, i64ProjID, i64ConvID, i64BotID, pcTitle, pcStatus, pcTodoID,
                            pcAnswerOpt);
    }
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

static int task_sync__dec_del_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, "DELETE FROM task_decision WHERE decision_uid=?1;", &pstS);
  (void)pvCtx;
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  return iRc;
}

static int task_sync__dec_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                 dm_io void *pvCtx)
{
  (void)pvCtx;
  return task_sync__digest_sql_db(pstDb, "task_decision",
                                  "SELECT decision_uid FROM task_decision ORDER BY decision_uid;",
                                  0u, pstOut);
}

/* ======================== 4. task_schedule & 5. task_pause ======================== */

static int task_sync__sched_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                   dm_out char **ppcOut, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  char acProjUid[64];
  char acBotUid[64];
  int iRc = DM_OK;
  (void)pvCtx;
  iRc = dm_db_prep(pstDb,
                   "SELECT proj_id, bot_id, expr, prompt, enabled, last_run_ms, next_run_ms, "
                   "created_ms, updated_ms, timezone, last_status, last_error, run_count, "
                   "skip_count FROM task_schedule WHERE sched_uid=?1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  task_sync__uid_by_id_db(pstDb, "SELECT proj_uid FROM chat_proj WHERE id=?1;",
                          dm_db_col_int64(pstS, 0), acProjUid, sizeof(acProjUid));
  task_sync__uid_by_id_db(pstDb, "SELECT bot_uid FROM chat_bot WHERE id=?1;",
                          dm_db_col_int64(pstS, 1), acBotUid, sizeof(acBotUid));
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    dm_db_finalize(pstS);
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "sched_uid", pcUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "proj_uid", acProjUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "bot_uid", acBotUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "expr", dm_db_col_text(pstS, 2));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "prompt", dm_db_col_text(pstS, 3));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "enabled", dm_db_col_int(pstS, 4));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "last_run_ms", dm_db_col_int64(pstS, 5));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "next_run_ms", dm_db_col_int64(pstS, 6));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "created_ms", dm_db_col_int64(pstS, 7));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", dm_db_col_int64(pstS, 8));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "timezone", dm_db_col_text(pstS, 9));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "last_status", dm_db_col_text(pstS, 10));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "last_error", dm_db_col_text(pstS, 11));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "run_count", dm_db_col_int(pstS, 12));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "skip_count", dm_db_col_int(pstS, 13));
  dm_db_finalize(pstS);
  return task_sync__write_mut(pstDoc, ppcOut);
}

static void task_sync__sched_push_row_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid)
{
  dm_stmt_st *pstQ = NULL;
  bf_task_schedule_st *pstS = NULL;

  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT id, sched_uid, proj_id, bot_id, expr, prompt, enabled, "
                          "last_run_ms, next_run_ms, created_ms, updated_ms, timezone, "
                          "last_status, last_error, run_count, skip_count "
                          "FROM task_schedule WHERE sched_uid=?1;",
                          &pstQ))
  {
    return;
  }
  (void)dm_db_bind_text(pstQ, 1, pcUid, -1);
  if (DM_DB_ROW == dm_db_step(pstQ))
  {
    pstS = (bf_task_schedule_st *)dm_calloc_tag(1u, sizeof(*pstS), DM_MEM_TAG_SCENARIO);
    if (NULL != pstS)
    {
      pstS->i64ID = dm_db_col_int64(pstQ, 0);
      task__copy_str(pstS->acSchedUID, sizeof(pstS->acSchedUID), dm_db_col_text(pstQ, 1));
      pstS->i64ProjID = dm_db_col_int64(pstQ, 2);
      pstS->i64BotID = dm_db_col_int64(pstQ, 3);
      task__copy_str(pstS->acExpr, sizeof(pstS->acExpr), dm_db_col_text(pstQ, 4));
      task__copy_str(pstS->acPrompt, sizeof(pstS->acPrompt), dm_db_col_text(pstQ, 5));
      pstS->bEnabled = (0 != dm_db_col_int(pstQ, 6)) ? DM_TRUE : DM_FALSE;
      pstS->i64LastRunMs = dm_db_col_int64(pstQ, 7);
      pstS->i64NextRunMs = dm_db_col_int64(pstQ, 8);
      pstS->i64CreatedMs = dm_db_col_int64(pstQ, 9);
      pstS->i64UpdatedMs = dm_db_col_int64(pstQ, 10);
      task__copy_str(pstS->acTimezone, sizeof(pstS->acTimezone), dm_db_col_text(pstQ, 11));
      task__copy_str(pstS->acLastStatus, sizeof(pstS->acLastStatus), dm_db_col_text(pstQ, 12));
      task__copy_str(pstS->acLastError, sizeof(pstS->acLastError), dm_db_col_text(pstQ, 13));
      pstS->u32RunCount = (uint32)dm_db_col_int(pstQ, 14);
      pstS->u32SkipCount = (uint32)dm_db_col_int(pstQ, 15);
      task__sched_sync_push_upsert(pstS);
      dm_free_tag(pstS);
    }
  }
  dm_db_finalize(pstQ);
}

static int task_sync__sched_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                     dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 65536u, &iErr);
  const dm_json_val_t *pstR = NULL;
  dm_stmt_st *pstS = NULL;
  int64 i64ProjID = 0;
  int64 i64BotID = 0;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;
  (void)pvCtx;
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  i64ProjID = task_sync__id_by_uid_db(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;",
                                      dm_json_str(pstR, "/proj_uid", ""));
  if (i64ProjID <= 0)
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  i64BotID = task_sync__id_by_uid_db(pstDb, "SELECT id FROM chat_bot WHERE bot_uid=?1;",
                                     dm_json_str(pstR, "/bot_uid", ""));
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO task_schedule(sched_uid, proj_id, bot_id, expr, prompt, enabled, last_run_ms, "
      "next_run_ms, created_ms, updated_ms, timezone, last_status, last_error, run_count, "
      "skip_count) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15) "
      "ON CONFLICT(sched_uid) DO UPDATE SET expr=excluded.expr, prompt=excluded.prompt, "
      "enabled=excluded.enabled, last_run_ms=excluded.last_run_ms, "
      "next_run_ms=excluded.next_run_ms, updated_ms=excluded.updated_ms, "
      "timezone=excluded.timezone, last_status=excluded.last_status, "
      "last_error=excluded.last_error, run_count=excluded.run_count, "
      "skip_count=excluded.skip_count;",
      &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    (void)dm_db_bind_int64(pstS, 2, i64ProjID);
    (void)dm_db_bind_int64(pstS, 3, i64BotID);
    (void)dm_db_bind_text(pstS, 4, dm_json_str(pstR, "/expr", ""), -1);
    (void)dm_db_bind_text(pstS, 5, dm_json_str(pstR, "/prompt", ""), -1);
    (void)dm_db_bind_int(pstS, 6, (int)dm_json_int(pstR, "/enabled", 1));
    (void)dm_db_bind_int64(pstS, 7, dm_json_int(pstR, "/last_run_ms", 0));
    (void)dm_db_bind_int64(pstS, 8, dm_json_int(pstR, "/next_run_ms", 0));
    (void)dm_db_bind_int64(pstS, 9, dm_json_int(pstR, "/created_ms", i64Now));
    (void)dm_db_bind_int64(pstS, 10, dm_json_int(pstR, "/updated_ms", i64Now));
    (void)dm_db_bind_text(pstS, 11, dm_json_str(pstR, "/timezone", ""), -1);
    (void)dm_db_bind_text(pstS, 12, dm_json_str(pstR, "/last_status", ""), -1);
    (void)dm_db_bind_text(pstS, 13, dm_json_str(pstR, "/last_error", ""), -1);
    (void)dm_db_bind_int(pstS, 14, (int)dm_json_int(pstR, "/run_count", 0));
    (void)dm_db_bind_int(pstS, 15, (int)dm_json_int(pstR, "/skip_count", 0));
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
    if (DM_OK == iRc)
    {
      task_sync__sched_push_row_db(pstDb, pcUid);
    }
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

static int task_sync__sched_del_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                   dm_io void *pvCtx)
{
  int64 i64SchedID =
      task_sync__id_by_uid_db(pstDb, "SELECT id FROM task_schedule WHERE sched_uid=?1;", pcUid);
  int iRc = DM_OK;
  (void)pvCtx;
  if (i64SchedID > 0)
  {
    dm_stmt_st *pstS = NULL;
    iRc = dm_db_prep(pstDb, "DELETE FROM task_schedule WHERE sched_uid=?1;", &pstS);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstS, 1, pcUid, -1);
      iRc = dm_db_step(pstS);
      dm_db_finalize(pstS);
    }
  }
  if (DM_OK == iRc)
  {
    if ((0 == i64SchedID) && (NULL != pcUid) && ('\0' != pcUid[0]))
    {
      DM_LOG_INFO("SCHED_SYNC_ORPHAN_TOMBSTONE_DISARM uid=%s", pcUid);
    }
    task__sched_sync_push_del(i64SchedID, pcUid);
  }
  return iRc;
}

static int task_sync__sched_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                   dm_io void *pvCtx)
{
  (void)pvCtx;
  return task_sync__digest_sql_db(pstDb, "task_schedule",
                                  "SELECT sched_uid FROM task_schedule ORDER BY sched_uid;", 0u,
                                  pstOut);
}

static int task_sync__pause_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                   dm_out char **ppcOut, dm_io void *pvCtx)
{
  const char *pcColon = strchr(pcUid, ':');
  char acType[16];
  char acScopeId[128];
  char acScopeUid[196];
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  char acProjUid[64];
  size_t uTL = 0u;
  int iRc = DM_OK;
  (void)pvCtx;
  if (NULL == pcColon)
  {
    return DM_NOT_FOUND;
  }
  uTL = (size_t)(pcColon - pcUid);
  if ((0u == uTL) || (uTL >= sizeof(acType)))
  {
    return DM_NOT_FOUND;
  }
  memcpy(acType, pcUid, uTL);
  acType[uTL] = '\0';
  iRc = dm_db_prep(pstDb,
                   "SELECT scope_id, scope_uid, proj_id, reason, paused_ms FROM task_pause "
                   "WHERE scope_type=?1 AND (scope_uid=?2 OR scope_id=?2) LIMIT 1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, acType, -1);
  (void)dm_db_bind_text(pstS, 2, pcColon + 1, -1);
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  task__copy_str(acScopeId, sizeof(acScopeId), dm_db_col_text(pstS, 0));
  task__copy_str(acScopeUid, sizeof(acScopeUid), dm_db_col_text(pstS, 1));
  task_sync__uid_by_id_db(pstDb, "SELECT proj_uid FROM chat_proj WHERE id=?1;",
                          dm_db_col_int64(pstS, 2), acProjUid, sizeof(acProjUid));
  if ('\0' == acScopeUid[0])
  {
    if (0 == strcmp(acType, "project"))
    {
      task__copy_str(acScopeUid, sizeof(acScopeUid),
                     ('\0' != acProjUid[0]) ? acProjUid : acScopeId);
    }
    else if (0 == strcmp(acType, "bot"))
    {
      task_sync__uid_by_id_db(pstDb, "SELECT bot_uid FROM chat_bot WHERE id=?1;",
                              strtoll(acScopeId, NULL, 10), acScopeUid, sizeof(acScopeUid));
    }
    else if (0 == strcmp(acType, "task"))
    {
      task_sync__uid_by_id_db(pstDb, "SELECT task_uid FROM task_item WHERE id=?1;",
                              strtoll(acScopeId, NULL, 10), acScopeUid, sizeof(acScopeUid));
    }
    else if ((0 == strcmp(acType, "stage")) && ('\0' != acProjUid[0]))
    {
      const char *pcSt = strchr(acScopeId, ':');
      (void)snprintf(acScopeUid, sizeof(acScopeUid), "%.63s:%.127s", acProjUid,
                     (NULL != pcSt) ? (pcSt + 1) : acScopeId);
    }
  }
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    dm_db_finalize(pstS);
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "scope_type", acType);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "scope_uid",
                                ('\0' != acScopeUid[0]) ? acScopeUid : acScopeId);
  (void)dm_json_mut_obj_add_str(
      pstDoc, pstO, "scope_id",
      ((0 == strcmp(acType, "project")) && ('\0' != acProjUid[0])) ? acProjUid : acScopeId);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "proj_uid", acProjUid);
  if ((0 == strcmp(acType, "bot")) && ('\0' != acScopeUid[0]))
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "scope_bot_uid", acScopeUid);
  }
  else if ((0 == strcmp(acType, "task")) && ('\0' != acScopeUid[0]))
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "scope_task_uid", acScopeUid);
  }
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "reason", dm_db_col_text(pstS, 3));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "paused_ms", dm_db_col_int64(pstS, 4));
  dm_db_finalize(pstS);
  return task_sync__write_mut(pstDoc, ppcOut);
}

static bool_t task_sync__pause_remap_scope_db(
    dm_in dm_db_st *pstDb, dm_in const dm_json_val_t *pstR, dm_in const char *pcType,
    dm_in const char *pcRawScope, dm_in const char *pcScopeUid, dm_in const char *pcProjUid,
    dm_in int64 i64ProjID, dm_out char *pcOut, dm_in size_t uCap, dm_out char *pcCanonUidOut,
    dm_in size_t uUidCap, dm_out int64 *pi64LocalOut)
{
  task__copy_str(pcOut, uCap, pcRawScope);
  task__copy_str(pcCanonUidOut, uUidCap, pcScopeUid);
  if (NULL != pi64LocalOut)
  {
    *pi64LocalOut = 0;
  }
  if (0 == strcmp(pcType, "project"))
  {
    const char *pcU = (NULL != pcProjUid && '\0' != pcProjUid[0])
                          ? pcProjUid
                          : (('\0' != pcScopeUid[0]) ? pcScopeUid : pcRawScope);
    task__copy_str(pcOut, uCap, pcU);
    task__copy_str(pcCanonUidOut, uUidCap, pcU);
    if (NULL != pi64LocalOut)
    {
      *pi64LocalOut = i64ProjID;
    }
    return DM_TRUE;
  }
  if (0 == strcmp(pcType, "bot"))
  {
    const char *pcUid =
        ('\0' != pcScopeUid[0]) ? pcScopeUid : dm_json_str(pstR, "/scope_bot_uid", "");
    if ('\0' != pcUid[0])
    {
      int64 i64Local =
          task_sync__id_by_uid_db(pstDb, "SELECT id FROM chat_bot WHERE bot_uid=?1;", pcUid);
      if (i64Local <= 0)
      {
        return DM_FALSE;
      }
      (void)snprintf(pcOut, uCap, "%lld", (long long)i64Local);
      task__copy_str(pcCanonUidOut, uUidCap, pcUid);
      if (NULL != pi64LocalOut)
      {
        *pi64LocalOut = i64Local;
      }
      return DM_TRUE;
    }
    if ((strtoll(pcRawScope, NULL, 10) > 0) &&
        (DM_TRUE == task_sync__table_exists_db(pstDb, "chat_bot")))
    {
      return DM_FALSE;
    }
  }
  else if (0 == strcmp(pcType, "task"))
  {
    const char *pcUid =
        ('\0' != pcScopeUid[0]) ? pcScopeUid : dm_json_str(pstR, "/scope_task_uid", "");
    if ('\0' != pcUid[0])
    {
      int64 i64Local =
          task_sync__id_by_uid_db(pstDb, "SELECT id FROM task_item WHERE task_uid=?1;", pcUid);
      if (i64Local <= 0)
      {
        return DM_FALSE;
      }
      (void)snprintf(pcOut, uCap, "%lld", (long long)i64Local);
      task__copy_str(pcCanonUidOut, uUidCap, pcUid);
      if (NULL != pi64LocalOut)
      {
        *pi64LocalOut = i64Local;
      }
      return DM_TRUE;
    }
    if ((strtoll(pcRawScope, NULL, 10) > 0) &&
        (DM_TRUE == task_sync__table_exists_db(pstDb, "task_item")))
    {
      return DM_FALSE;
    }
  }
  else if ((0 == strcmp(pcType, "stage")) && (i64ProjID > 0))
  {
    const char *pcSrc = ('\0' != pcScopeUid[0]) ? pcScopeUid : pcRawScope;
    const char *pcCol = strchr(pcSrc, ':');
    const char *pcStage = (NULL != pcCol) ? (pcCol + 1) : pcSrc;
    (void)snprintf(pcOut, uCap, "%lld:%s", (long long)i64ProjID, pcStage);
    if ((NULL != pcProjUid) && ('\0' != pcProjUid[0]))
    {
      (void)snprintf(pcCanonUidOut, uUidCap, "%s:%s", pcProjUid, pcStage);
    }
  }
  return DM_TRUE;
}

static int task_sync__pause_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                     dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 16384u, &iErr);
  const dm_json_val_t *pstR = NULL;
  const char *pcType = NULL;
  const char *pcScopeID = NULL;
  const char *pcScopeUid = NULL;
  const char *pcProjUid = NULL;
  const char *pcReason = NULL;
  int64 i64PausedMs = 0;
  char acMappedScope[128];
  char acCanonUid[128];
  int64 i64LocalTarget = 0;
  dm_stmt_st *pstS = NULL;
  int64 i64ProjID = 0;
  int iRc = DM_OK;
  (void)pcUid;
  (void)pvCtx;
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  pcType = dm_json_str(pstR, "/scope_type", "");
  pcScopeID = dm_json_str(pstR, "/scope_id", "");
  pcScopeUid = dm_json_str(pstR, "/scope_uid", "");
  pcProjUid = dm_json_str(pstR, "/proj_uid", "");
  pcReason = dm_json_str(pstR, "/reason", "");
  i64PausedMs = dm_json_int(pstR, "/paused_ms", bf_now_utc_ms());
  if ((0 == strcmp(pcType, "project")) && ('\0' != pcProjUid[0]))
  {
    pcScopeID = pcProjUid;
  }
  i64ProjID = task_sync__id_by_uid_db(
      pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;",
      ('\0' != pcProjUid[0]) ? pcProjUid : ((0 == strcmp(pcType, "project")) ? pcScopeID : ""));
  if ((('\0' != pcProjUid[0]) || (0 == strcmp(pcType, "project"))) && (i64ProjID <= 0))
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  if (DM_FALSE == task_sync__pause_remap_scope_db(pstDb, pstR, pcType, pcScopeID, pcScopeUid,
                                                  pcProjUid, i64ProjID, acMappedScope,
                                                  sizeof(acMappedScope), acCanonUid,
                                                  sizeof(acCanonUid), &i64LocalTarget))
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT OR REPLACE INTO task_pause("
                   "scope_type, scope_id, scope_uid, proj_id, reason, paused_ms) "
                   "VALUES(?1,?2,?3,?4,?5,?6);",
                   &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcType, -1);
    (void)dm_db_bind_text(pstS, 2, acMappedScope, -1);
    (void)dm_db_bind_text(pstS, 3, acCanonUid, -1);
    (void)dm_db_bind_int64(pstS, 4, i64ProjID);
    (void)dm_db_bind_text(pstS, 5, pcReason, -1);
    (void)dm_db_bind_int64(pstS, 6, i64PausedMs);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if (DM_OK == iRc)
  {
    task__pause_cache_upsert_uid(pcType, acMappedScope, acCanonUid, pcProjUid, i64ProjID,
                                 i64LocalTarget, pcReason, i64PausedMs);
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

static int task_sync__pause_del_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                   dm_io void *pvCtx)
{
  const char *pcColon = strchr(pcUid, ':');
  char acType[16];
  dm_stmt_st *pstS = NULL;
  size_t uTL = 0u;
  int iRc = DM_OK;
  (void)pvCtx;
  if (NULL == pcColon)
  {
    return DM_OK;
  }
  uTL = (size_t)(pcColon - pcUid);
  if ((0u == uTL) || (uTL >= sizeof(acType)))
  {
    return DM_OK;
  }
  memcpy(acType, pcUid, uTL);
  acType[uTL] = '\0';
  iRc = dm_db_prep(pstDb,
                   "DELETE FROM task_pause WHERE scope_type=?1 AND (scope_uid=?2 OR scope_id=?2);",
                   &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, acType, -1);
    (void)dm_db_bind_text(pstS, 2, pcColon + 1, -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if (DM_OK == iRc)
  {
    task__pause_cache_remove_uid(acType, pcColon + 1, pcColon + 1);
  }
  return iRc;
}

static int task_sync__pause_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                   dm_io void *pvCtx)
{
  (void)pvCtx;
  return task_sync__digest_sql_db(
      pstDb, "task_pause",
      "SELECT scope_type || ':' || CASE WHEN scope_uid != '' THEN scope_uid ELSE scope_id END "
      "FROM task_pause "
      "ORDER BY scope_type, CASE WHEN scope_uid != '' THEN scope_uid ELSE scope_id END;",
      0u, pstOut);
}

static bool_t task_sync__resolve_json_proj_uid(dm_in const char *pcJsonOpt,
                                               dm_out char *pcProjUidOut, dm_in size_t uCap)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const char *pcP = NULL;
  if ((NULL == pcJsonOpt) || ('\0' == pcJsonOpt[0]))
  {
    return DM_FALSE;
  }
  pstDoc = dm_json_read(pcJsonOpt, strlen(pcJsonOpt), 65536u, &iErr);
  if (NULL == pstDoc)
  {
    return DM_FALSE;
  }
  pcP = dm_json_str(dm_json_doc_root(pstDoc), "/proj_uid", "");
  if ('\0' != pcP[0])
  {
    task__copy_str(pcProjUidOut, uCap, pcP);
    dm_json_doc_free(pstDoc);
    return DM_TRUE;
  }
  dm_json_doc_free(pstDoc);
  return DM_FALSE;
}

static bool_t task_sync__resolve_sql_proj_uid_db(dm_in dm_db_st *pstDb, dm_in const char *pcSql,
                                                 dm_in const char *pcUid, dm_out char *pcProjUidOut,
                                                 dm_in size_t uCap)
{
  dm_stmt_st *pstS = NULL;
  bool_t bFound = DM_FALSE;
  if ((NULL == pstDb) || (NULL == pcUid) || ('\0' == pcUid[0]))
  {
    return DM_FALSE;
  }
  if (DM_OK == dm_db_prep(pstDb, pcSql, &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcP = dm_db_col_text(pstS, 0);
      if ((NULL != pcP) && ('\0' != pcP[0]))
      {
        task__copy_str(pcProjUidOut, uCap, pcP);
        bFound = DM_TRUE;
      }
    }
    dm_db_finalize(pstS);
  }
  return bFound;
}

static bool_t task_sync__batch_resolve_proj_uid(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                                dm_in const char *pcJsonOpt,
                                                dm_out char *pcProjUidOut, dm_in size_t uCap,
                                                dm_io void *pvCtx)
{
  (void)pvCtx;
  pcProjUidOut[0] = '\0';
  if (DM_TRUE == task_sync__resolve_json_proj_uid(pcJsonOpt, pcProjUidOut, uCap))
  {
    return DM_TRUE;
  }
  return task_sync__resolve_sql_proj_uid_db(
      pstDb,
      "SELECT p.proj_uid FROM task_batch b JOIN chat_proj p ON p.id=b.proj_id "
      "WHERE b.batch_uid=?1;",
      pcUid, pcProjUidOut, uCap);
}

static bool_t task_sync__item_resolve_proj_uid(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                               dm_in const char *pcJsonOpt,
                                               dm_out char *pcProjUidOut, dm_in size_t uCap,
                                               dm_io void *pvCtx)
{
  (void)pvCtx;
  pcProjUidOut[0] = '\0';
  if (DM_TRUE == task_sync__resolve_json_proj_uid(pcJsonOpt, pcProjUidOut, uCap))
  {
    return DM_TRUE;
  }
  return task_sync__resolve_sql_proj_uid_db(
      pstDb,
      "SELECT p.proj_uid FROM task_item t JOIN chat_proj p ON p.id=t.proj_id "
      "WHERE t.task_uid=?1;",
      pcUid, pcProjUidOut, uCap);
}

static bool_t task_sync__dec_resolve_proj_uid(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                              dm_in const char *pcJsonOpt,
                                              dm_out char *pcProjUidOut, dm_in size_t uCap,
                                              dm_io void *pvCtx)
{
  (void)pvCtx;
  pcProjUidOut[0] = '\0';
  if (DM_TRUE == task_sync__resolve_json_proj_uid(pcJsonOpt, pcProjUidOut, uCap))
  {
    return DM_TRUE;
  }
  return task_sync__resolve_sql_proj_uid_db(
      pstDb,
      "SELECT p.proj_uid FROM task_decision d JOIN chat_proj p ON p.id=d.proj_id "
      "WHERE d.decision_uid=?1;",
      pcUid, pcProjUidOut, uCap);
}

static bool_t task_sync__sched_resolve_proj_uid(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                                dm_in const char *pcJsonOpt,
                                                dm_out char *pcProjUidOut, dm_in size_t uCap,
                                                dm_io void *pvCtx)
{
  (void)pvCtx;
  pcProjUidOut[0] = '\0';
  if (DM_TRUE == task_sync__resolve_json_proj_uid(pcJsonOpt, pcProjUidOut, uCap))
  {
    return DM_TRUE;
  }
  return task_sync__resolve_sql_proj_uid_db(
      pstDb,
      "SELECT p.proj_uid FROM task_schedule s JOIN chat_proj p ON p.id=s.proj_id "
      "WHERE s.sched_uid=?1;",
      pcUid, pcProjUidOut, uCap);
}

static bool_t task_sync__pause_resolve_proj_uid_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                                   dm_in const char *pcJsonOpt,
                                                   dm_out char *pcProjUidOut, dm_in size_t uCap,
                                                   dm_io void *pvCtx)
{
  const char *pcColon = NULL;
  char acType[16];
  size_t uTL = 0u;
  dm_stmt_st *pstS = NULL;
  bool_t bFound = DM_FALSE;

  (void)pvCtx;
  pcProjUidOut[0] = '\0';
  if (DM_TRUE == task_sync__resolve_json_proj_uid(pcJsonOpt, pcProjUidOut, uCap))
  {
    return DM_TRUE;
  }
  if ((NULL == pcUid) || ('\0' == pcUid[0]))
  {
    return DM_FALSE;
  }
  pcColon = strchr(pcUid, ':');
  if (NULL == pcColon)
  {
    return DM_FALSE;
  }
  uTL = (size_t)(pcColon - pcUid);
  if ((0u == uTL) || (uTL >= sizeof(acType)))
  {
    return DM_FALSE;
  }
  memcpy(acType, pcUid, uTL);
  acType[uTL] = '\0';
  if ((NULL != pstDb) &&
      (DM_OK == dm_db_prep(pstDb,
                           "SELECT p.proj_uid FROM task_pause t JOIN chat_proj p ON p.id=t.proj_id "
                           "WHERE t.scope_type=?1 AND (t.scope_uid=?2 OR t.scope_id=?2) LIMIT 1;",
                           &pstS)))
  {
    (void)dm_db_bind_text(pstS, 1, acType, -1);
    (void)dm_db_bind_text(pstS, 2, pcColon + 1, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcP = dm_db_col_text(pstS, 0);
      if ((NULL != pcP) && ('\0' != pcP[0]))
      {
        task__copy_str(pcProjUidOut, uCap, pcP);
        bFound = DM_TRUE;
      }
    }
    dm_db_finalize(pstS);
  }
  if ((DM_FALSE == bFound) && (0 == strcmp(acType, "project")) && ('\0' != pcColon[1]))
  {
    task__copy_str(pcProjUidOut, uCap, pcColon + 1);
    bFound = DM_TRUE;
  }
  if ((DM_FALSE == bFound) && (0 == strcmp(acType, "stage")) && ('\0' != pcColon[1]))
  {
    const char *pcSubCol = strchr(pcColon + 1, ':');
    if ((NULL != pcSubCol) && (pcSubCol > (pcColon + 1)))
    {
      size_t uPL = (size_t)(pcSubCol - (pcColon + 1));
      if (uPL >= uCap)
      {
        uPL = uCap - 1u;
      }
      memcpy(pcProjUidOut, pcColon + 1, uPL);
      pcProjUidOut[uPL] = '\0';
      bFound = DM_TRUE;
    }
  }
  return bFound;
}

static void task_sync__after_commit(dm_in uint32 u32Cnt, dm_io void *pvCtx)
{
  uint16 u16Topic = (uint16)(uintptr_t)pvCtx;
  if ((u32Cnt > 0u) && (u16Topic > 0u))
  {
    task__emit_event(u16Topic, "sync", 0, 0);
  }
}

/* Keyset pagination query for task_item sync (BF-639). */
int bf_task__sync_item_list_page_db(dm_in dm_db_st *pstDb, dm_in int64 i64AfterMs,
                                    dm_in const char *pcAfterUid, dm_in uint32 u32Limit,
                                    dm_out char **ppcUidsJsonOut, dm_out uint32 *pu32CountOut,
                                    dm_out int64 *pi64NextMsOut, dm_out char *pcNextUidOut,
                                    dm_in size_t uNextUidCap, dm_out bool_t *pbHasMoreOut,
                                    dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  bf_jbuf_st stJb;
  const char *pcCur = (NULL != pcAfterUid) ? pcAfterUid : "";
  uint32 u32Lim = (0u == u32Limit) ? 250u : ((u32Limit > 500u) ? 500u : u32Limit);
  uint32 u32Cnt = 0u;
  bool_t bFirst = ((i64AfterMs <= 0) && ('\0' == pcCur[0])) ? DM_TRUE : DM_FALSE;
  bool_t bHasMore = DM_FALSE;
  const char *pcSql = (DM_TRUE == bFirst) ? "SELECT task_uid, created_ms FROM task_item "
                                            "ORDER BY created_ms ASC, task_uid ASC LIMIT ?1;"
                                          : "SELECT task_uid, created_ms FROM task_item "
                                            "WHERE (created_ms, task_uid) > (?1, ?2) "
                                            "ORDER BY created_ms ASC, task_uid ASC LIMIT ?3;";
  int iRc = DM_OK;

  (void)pvCtx;
  if ((NULL == pstDb) || (NULL == ppcUidsJsonOut) || (NULL == pu32CountOut) ||
      (NULL == pi64NextMsOut) || (NULL == pcNextUidOut) || (0u == uNextUidCap) ||
      (NULL == pbHasMoreOut))
    return DM_INVALID;
  *ppcUidsJsonOut = NULL;
  *pu32CountOut = 0u;
  *pi64NextMsOut = 0;
  pcNextUidOut[0] = '\0';
  *pbHasMoreOut = DM_FALSE;
  if ((DM_OK != bf_jbuf_init(&stJb, 256u, DM_MEM_TAG_SCENARIO)) ||
      (DM_OK != bf_jbuf_append_c(&stJb, '[')))
  {
    bf_jbuf_fini(&stJb);
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb, pcSql, &pstS);
  if (DM_OK != iRc)
  {
    bf_jbuf_fini(&stJb);
    return iRc;
  }
  if (DM_TRUE == bFirst)
    (void)dm_db_bind_int64(pstS, 1, (int64)(u32Lim + 1u));
  else
  {
    (void)dm_db_bind_int64(pstS, 1, i64AfterMs);
    (void)dm_db_bind_text(pstS, 2, pcCur, -1);
    (void)dm_db_bind_int64(pstS, 3, (int64)(u32Lim + 1u));
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    const char *pcU = dm_db_col_text(pstS, 0);
    int64 i64Ms = dm_db_col_int64(pstS, 1);
    if (u32Cnt >= u32Lim)
    {
      bHasMore = DM_TRUE;
      iRc = DM_OK;
      break;
    }
    if ((NULL == pcU) || ('\0' == pcU[0]))
      continue;
    if (((u32Cnt > 0u) && (DM_OK != bf_jbuf_append_c(&stJb, ','))) ||
        (DM_OK != bf_jbuf_append_json_str(&stJb, pcU)))
    {
      dm_db_finalize(pstS);
      bf_jbuf_fini(&stJb);
      return DM_ALLOC;
    }
    *pi64NextMsOut = i64Ms;
    task__copy_str(pcNextUidOut, uNextUidCap, pcU);
    u32Cnt++;
  }
  dm_db_finalize(pstS);
  if ((DM_OK != iRc) || (DM_OK != bf_jbuf_append_c(&stJb, ']')))
  {
    bf_jbuf_fini(&stJb);
    return (DM_OK != iRc) ? iRc : DM_ALLOC;
  }
  *ppcUidsJsonOut = stJb.pcBuf;
  *pu32CountOut = u32Cnt;
  *pbHasMoreOut = bHasMore;
  return DM_OK;
}

void task__sync_register(void)
{
  bf_sync_entity_reg_st astRegs[5];
  uint32 u32I = 0u;

  memset(astRegs, 0, sizeof(astRegs));
  astRegs[0].pcEntityType = "task_batch";
  astRegs[0].u32SchemaVer = 1u;
  astRegs[0].pfSerialize = task_sync__batch_ser_db;
  astRegs[0].pfApply = task_sync__batch_apply_db;
  astRegs[0].pfDelete = task_sync__batch_del_db;
  astRegs[0].pfDigest = task_sync__batch_dig_db;
  astRegs[0].pfAfterCommit = task_sync__after_commit;
  astRegs[0].pvCtx = (void *)(uintptr_t)BF_TASK__TOPIC_TASK;
  astRegs[0].bProjectScoped = DM_TRUE;
  astRegs[0].pfResolveProjUid = task_sync__batch_resolve_proj_uid;

  astRegs[1].pcEntityType = "task";
  astRegs[1].u32SchemaVer = 1u;
  astRegs[1].pfSerialize = task_sync__item_ser_db;
  astRegs[1].pfApply = task_sync__item_apply_db;
  astRegs[1].pfDelete = task_sync__item_del_db;
  astRegs[1].pfDigest = task_sync__item_dig_db;
  astRegs[1].pfAfterCommit = task_sync__after_commit;
  astRegs[1].pvCtx = (void *)(uintptr_t)BF_TASK__TOPIC_TASK;
  astRegs[1].bProjectScoped = DM_TRUE;
  astRegs[1].pfResolveProjUid = task_sync__item_resolve_proj_uid;
  astRegs[1].pfListPage = bf_task__sync_item_list_page_db;

  astRegs[2].pcEntityType = "task_decision";
  astRegs[2].u32SchemaVer = 1u;
  astRegs[2].pfSerialize = task_sync__dec_ser_db;
  astRegs[2].pfApply = task_sync__dec_apply_db;
  astRegs[2].pfDelete = task_sync__dec_del_db;
  astRegs[2].pfDigest = task_sync__dec_dig_db;
  astRegs[2].pfAfterCommit = task__dec_sync_after_commit;
  astRegs[2].pvCtx = (void *)(uintptr_t)BF_TASK__TOPIC_TODO;
  astRegs[2].bProjectScoped = DM_TRUE;
  astRegs[2].pfResolveProjUid = task_sync__dec_resolve_proj_uid;

  astRegs[3].pcEntityType = "task_schedule";
  astRegs[3].u32SchemaVer = 1u;
  astRegs[3].pfSerialize = task_sync__sched_ser_db;
  astRegs[3].pfApply = task_sync__sched_apply_db;
  astRegs[3].pfDelete = task_sync__sched_del_db;
  astRegs[3].pfDigest = task_sync__sched_dig_db;
  astRegs[3].pfAfterCommit = task__sched_sync_after_commit;
  astRegs[3].pvCtx = (void *)(uintptr_t)BF_TASK__TOPIC_TASK;
  astRegs[3].bProjectScoped = DM_TRUE;
  astRegs[3].pfResolveProjUid = task_sync__sched_resolve_proj_uid;

  astRegs[4].pcEntityType = "task_pause";
  astRegs[4].u32SchemaVer = 1u;
  astRegs[4].pfSerialize = task_sync__pause_ser_db;
  astRegs[4].pfApply = task_sync__pause_apply_db;
  astRegs[4].pfDelete = task_sync__pause_del_db;
  astRegs[4].pfDigest = task_sync__pause_dig_db;
  astRegs[4].bProjectScoped = DM_TRUE;
  astRegs[4].pfResolveProjUid = task_sync__pause_resolve_proj_uid_db;

  for (u32I = 0u; u32I < 5u; u32I++)
  {
    (void)sync_register_entity(&astRegs[u32I]);
  }
}

bool_t bf_task_sync_ref_db(dm_in dm_db_st *pstDb, dm_in int iOp, dm_in int64 i64LocalID,
                           dm_in const char *pcUid, dm_out char *pcUidOut, dm_in size_t uCap,
                           dm_out int64 *pi64LocalIdOut)
{
  dm_stmt_st *pstS = NULL;
  bool_t bOk = DM_FALSE;
  if (NULL == pstDb)
    return DM_FALSE;
  if (0 == iOp)
    return task_sync__table_exists_db(pstDb, "task_item");
  if (1 == iOp)
  {
    if ((i64LocalID <= 0) || (NULL == pcUidOut) || (0u == uCap))
      return DM_FALSE;
    task_sync__uid_by_id_db(pstDb, "SELECT task_uid FROM task_item WHERE id=?1;", i64LocalID,
                            pcUidOut, uCap);
    return ('\0' != pcUidOut[0]) ? DM_TRUE : DM_FALSE;
  }
  if (2 == iOp)
  {
    int64 i64Id = 0;
    if ((NULL == pcUid) || ('\0' == pcUid[0]) || (NULL == pi64LocalIdOut))
      return DM_FALSE;
    i64Id = task_sync__id_by_uid_db(pstDb, "SELECT id FROM task_item WHERE task_uid=?1;", pcUid);
    *pi64LocalIdOut = (i64Id > 0) ? i64Id : 0;
    return (i64Id > 0) ? DM_TRUE : DM_FALSE;
  }
  if ((3 == iOp) && (i64LocalID > 0) &&
      (DM_OK == dm_db_prep(pstDb, "SELECT 1 FROM task_item WHERE id=?1 AND task_uid!='';", &pstS)))
  {
    (void)dm_db_bind_int64(pstS, 1, i64LocalID);
    bOk = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
  }
  return bOk;
}
