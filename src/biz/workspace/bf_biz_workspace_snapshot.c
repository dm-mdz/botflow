/**
 ******************************************************************************
 * @file    bf_biz_workspace_snapshot.c
 * @brief   B1 全库安全导出（chat.export 5924）与幂等快照导入（chat.import 5920）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.workspace"

#include "bf_biz_workspace_priv.h"
#include "biz/task/bf_biz_task.h"
#include "common/bf_jbuf.h"

#include "../../svc/sync/bf_svc_sync.h"

#include <stdio.h>
#include <string.h>

/* ======================== 全库安全导出（chat.export 5924） ======================== */

typedef struct ws_export_job
{
  bool_t bIncludeArchived;
  int64 i64ProjID;
  bool_t bIncludeMessages;
  char acDstPath[BF_WS_PATH_CAP];
  char *pcExtraJson;
  char *pcRedactedJson;
  bf_ws_export_res_st stRes;
  bf_ws_export_cb pfDone;
  void *pvUser;
} ws_export_job_st;

static const char *ws__export_proj_sql(dm_in bool_t bIncludeArchived, dm_in int64 i64ProjID)
{
  if (i64ProjID > 0)
  {
    return (DM_TRUE == bIncludeArchived)
               ? "SELECT p.proj_uid, p.name, p.stage, p.description, p.stages_json, "
                 "p.manager_bot_id, p.ext_director, p.archived, p.sort_order, p.created_ms, "
                 "p.updated_ms, COALESCE(u.home_modules_json, '') "
                 "FROM chat_proj p LEFT JOIN proj_ui_pref u ON u.proj_uid = p.proj_uid "
                 "WHERE p.id = ?1 ORDER BY p.id ASC;"
               : "SELECT p.proj_uid, p.name, p.stage, p.description, p.stages_json, "
                 "p.manager_bot_id, p.ext_director, p.archived, p.sort_order, p.created_ms, "
                 "p.updated_ms, COALESCE(u.home_modules_json, '') "
                 "FROM chat_proj p LEFT JOIN proj_ui_pref u ON u.proj_uid = p.proj_uid "
                 "WHERE p.id = ?1 AND p.archived = 0 ORDER BY p.id ASC;";
  }
  return (DM_TRUE == bIncludeArchived)
             ? "SELECT p.proj_uid, p.name, p.stage, p.description, p.stages_json, "
               "p.manager_bot_id, p.ext_director, p.archived, p.sort_order, p.created_ms, "
               "p.updated_ms, COALESCE(u.home_modules_json, '') "
               "FROM chat_proj p LEFT JOIN proj_ui_pref u ON u.proj_uid = p.proj_uid "
               "ORDER BY p.id ASC;"
             : "SELECT p.proj_uid, p.name, p.stage, p.description, p.stages_json, "
               "p.manager_bot_id, p.ext_director, p.archived, p.sort_order, p.created_ms, "
               "p.updated_ms, COALESCE(u.home_modules_json, '') "
               "FROM chat_proj p LEFT JOIN proj_ui_pref u ON u.proj_uid = p.proj_uid "
               "WHERE p.archived = 0 ORDER BY p.id ASC;";
}

static int ws__export_append_proj_row(dm_in dm_db_st *pstDb, dm_in dm_stmt_st *pstStmt,
                                      dm_in uint32 u32Cnt, dm_io bf_jbuf_st *pstSb)
{
  char acNum[192];
  char acMgrUid[BF_WS_UID_CAP];
  int64 i64MgrBotID = dm_db_col_int64(pstStmt, 5);
  const char *pcStages = dm_db_col_text(pstStmt, 4);
  const char *pcHome = dm_db_col_text(pstStmt, 11);
  int iRc = DM_OK;

  if ((NULL == pcStages) || ('\0' == pcStages[0]))
    pcStages = "[]";
  if ((NULL == pcHome) || ('\0' == pcHome[0]))
    pcHome = BF_WS_DEFAULT_HOME_MODULES;
  ws__sync_lookup_bot_uid_db(pstDb, i64MgrBotID, acMgrUid, sizeof(acMgrUid));
  if (u32Cnt > 0u)
    iRc = bf_jbuf_append_s(pstSb, ",");
  (void)snprintf(acNum, sizeof(acNum),
                 ",\"manager_bot_id\":%lld,\"ext_director\":%d,\"archived\":%d,\"sort_order\":%d,"
                 "\"created_ms\":%lld,\"updated_ms\":%lld,\"home_modules_json\":",
                 (long long)i64MgrBotID, dm_db_col_int(pstStmt, 6), dm_db_col_int(pstStmt, 7),
                 dm_db_col_int(pstStmt, 8), (long long)dm_db_col_int64(pstStmt, 9),
                 (long long)dm_db_col_int64(pstStmt, 10));
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstSb, "{\"proj_uid\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_json_str(pstSb, dm_db_col_text(pstStmt, 0));
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstSb, ",\"name\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_json_str(pstSb, dm_db_col_text(pstStmt, 1));
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstSb, ",\"stage\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_json_str(pstSb, dm_db_col_text(pstStmt, 2));
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstSb, ",\"description\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_json_str(pstSb, dm_db_col_text(pstStmt, 3));
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstSb, ",\"stages_json\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_json_str(pstSb, pcStages);
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstSb, acNum);
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_json_str(pstSb, pcHome);
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstSb, ",\"manager_bot_uid\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_json_str(pstSb, acMgrUid);
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstSb, "}");
  return iRc;
}

static int ws__export_write_or_spill(dm_io ws_export_job_st *pstJ, dm_io bf_jbuf_st *pstSb)
{
  int iRc = DM_OK;

  pstJ->stRes.u64PayloadBytes = (uint64)pstSb->uLen;
  pstJ->stRes.bSpilledToFile = DM_FALSE;
  if ('\0' != pstJ->acDstPath[0])
  {
    iRc = dm_fs_write_atomic(pstJ->acDstPath, pstSb->pcBuf, pstSb->uLen, 0600);
    if (DM_OK != iRc)
      return iRc;
    bf_str_copy(pstJ->stRes.acDstPath, sizeof(pstJ->stRes.acDstPath), pstJ->acDstPath);
    if (pstSb->uLen > BF_WS_EXPORT_INLINE_MAX_BYTES)
    {
      pstJ->stRes.bSpilledToFile = DM_TRUE;
      bf_jbuf_fini(pstSb);
    }
    return DM_OK;
  }
  if (pstSb->uLen > BF_WS_EXPORT_INLINE_MAX_BYTES)
  {
    char acExpDir[BF_WS_PATH_CAP];
    char acExpPath[BF_WS_PATH_CAP];
    int iDirN = 0;
    int iPathN = 0;

    if ('\0' == g_stWsMgr.acBackupDir[0])
      return DM_OVERFLOW;
    iDirN = snprintf(acExpDir, sizeof(acExpDir), "%s/exports", g_stWsMgr.acBackupDir);
    if ((iDirN < 0) || ((size_t)iDirN >= sizeof(acExpDir)))
      return DM_OVERFLOW;
    iRc = dm_fs_mkdir_p(acExpDir, 0700);
    if (DM_OK != iRc)
      return iRc;
    iPathN = snprintf(acExpPath, sizeof(acExpPath), "%s/chat_export_%lld.json", acExpDir,
                      (long long)pstJ->stRes.i64ExportedMs);
    if ((iPathN < 0) || ((size_t)iPathN >= sizeof(acExpPath)))
      return DM_OVERFLOW;
    iRc = dm_fs_write_atomic(acExpPath, pstSb->pcBuf, pstSb->uLen, 0600);
    if (DM_OK != iRc)
      return iRc;
    bf_str_copy(pstJ->stRes.acDstPath, sizeof(pstJ->stRes.acDstPath), acExpPath);
    pstJ->stRes.bSpilledToFile = DM_TRUE;
    bf_jbuf_fini(pstSb);
  }
  return DM_OK;
}

static int ws__export_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_export_job_st *pstJ = (ws_export_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  bf_jbuf_st stSb;
  char acHead[128];
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;
  const char *pcSql = ws__export_proj_sql(pstJ->bIncludeArchived, pstJ->i64ProjID);

  memset(&stSb, 0, sizeof(stSb));
  stSb.uMaxCap = BF_WS_EXPORT_MAX_BYTES;
  pstJ->stRes.u32Version = 3u;
  pstJ->stRes.i64ExportedMs = bf_now_utc_ms();

  (void)snprintf(acHead, sizeof(acHead), "{\"version\":3,\"exported_ms\":%lld,\"projects\":[",
                 (long long)pstJ->stRes.i64ExportedMs);
  iRc = bf_jbuf_append_s(&stSb, acHead);
  if (DM_OK != iRc)
  {
    bf_jbuf_fini(&stSb);
    return iRc;
  }

  iRc = dm_db_prep(pstDb, pcSql, &pstStmt);
  if (DM_OK != iRc)
  {
    bf_jbuf_fini(&stSb);
    return iRc;
  }
  if (pstJ->i64ProjID > 0)
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
  while (DM_DB_ROW == (iRc = dm_db_step(pstStmt)))
  {
    iRc = ws__export_append_proj_row(pstDb, pstStmt, u32Cnt, &stSb);
    if (DM_OK != iRc)
    {
      dm_db_finalize(pstStmt);
      bf_jbuf_fini(&stSb);
      return iRc;
    }
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  if (DM_OK != iRc)
  {
    bf_jbuf_fini(&stSb);
    return iRc;
  }

  if (NULL == pstJ->pcExtraJson)
  {
    if (NULL != g_stWsMgr.stHooks.pfExportExtraFilteredDb)
    {
      iRc = g_stWsMgr.stHooks.pfExportExtraFilteredDb(
          pstDb, pstJ->bIncludeArchived, pstJ->i64ProjID, pstJ->bIncludeMessages,
          &pstJ->pcExtraJson, &pstJ->pcRedactedJson, g_stWsMgr.stHooks.pvUser);
    }
    else if (NULL != g_stWsMgr.stHooks.pfExportExtraDb)
    {
      iRc = g_stWsMgr.stHooks.pfExportExtraDb(pstDb, pstJ->bIncludeArchived, &pstJ->pcExtraJson,
                                              &pstJ->pcRedactedJson, g_stWsMgr.stHooks.pvUser);
    }
    if (DM_OK != iRc)
    {
      bf_jbuf_fini(&stSb);
      return iRc;
    }
  }

  iRc = bf_jbuf_append_s(&stSb, "],\"extra\":");
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stSb, ((NULL != pstJ->pcExtraJson) && ('\0' != pstJ->pcExtraJson[0]))
                                      ? pstJ->pcExtraJson
                                      : "{}");
  }
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(&stSb, ",\"redacted_secrets\":");
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(
        &stSb, ((NULL != pstJ->pcRedactedJson) && ('\0' != pstJ->pcRedactedJson[0]))
                   ? pstJ->pcRedactedJson
                   : "[]");
  }
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(&stSb, "}");
  if (DM_OK != iRc)
  {
    bf_jbuf_fini(&stSb);
    return iRc;
  }

  iRc = ws__export_write_or_spill(pstJ, &stSb);
  if (DM_OK != iRc)
  {
    bf_jbuf_fini(&stSb);
    return iRc;
  }
  pstJ->stRes.pcPayloadJson = stSb.pcBuf;
  pstJ->stRes.pcRedactedSecretsJson =
      ((NULL != pstJ->pcRedactedJson) && ('\0' != pstJ->pcRedactedJson[0])) ? pstJ->pcRedactedJson
                                                                            : "[]";
  return DM_OK;
}

static void ws__export_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_export_job_st *pstJ = (ws_export_job_st *)pvUser;

  if (NULL != pstJ->pfDone)
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  if (NULL != pstJ->stRes.pcPayloadJson)
    dm_free_tag(pstJ->stRes.pcPayloadJson);
  if (NULL != pstJ->pcExtraJson)
    dm_free_tag(pstJ->pcExtraJson);
  if (NULL != pstJ->pcRedactedJson)
    dm_free_tag(pstJ->pcRedactedJson);
  dm_free_tag(pstJ);
}

int bf_ws_export_snapshot_ex(dm_in const bf_ws_export_opt_st *pstOpt, dm_in bf_ws_export_cb pfDone,
                             dm_io void *pvUser)
{
  ws_export_job_st *pstJ = NULL;
  bf_ws_check_res_st stPathChk;
  bool_t bIncludeArchived = (NULL != pstOpt) ? pstOpt->bIncludeArchived : DM_TRUE;
  int64 i64ProjID = (NULL != pstOpt) ? pstOpt->i64ProjID : 0;
  bool_t bIncludeMessages = (NULL != pstOpt) ? pstOpt->bIncludeMessages : DM_TRUE;
  const char *pcDstPath = (NULL != pstOpt) ? pstOpt->pcDstPath : NULL;
  int iRc = DM_OK;

  memset(&stPathChk, 0, sizeof(stPathChk));
  if ((NULL != pcDstPath) && ('\0' != pcDstPath[0]))
  {
    /* 路径安全校验：拒控制字符、%2e、..、UNC 与保留设备名（P2-6） */
    iRc = bf_ws_validate_and_norm_dir_n(pcDstPath, strlen(pcDstPath), "non_local_skip", &stPathChk);
    if (DM_OK != iRc)
      return iRc;
  }

  pstJ = (ws_export_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->bIncludeArchived = bIncludeArchived;
  pstJ->i64ProjID = i64ProjID;
  pstJ->bIncludeMessages = bIncludeMessages;
  if ((NULL != pcDstPath) && ('\0' != pcDstPath[0]))
    bf_str_copy(pstJ->acDstPath, sizeof(pstJ->acDstPath), stPathChk.acNormPath);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  if (NULL != g_stWsMgr.stHooks.pfExportExtra)
  {
    iRc = g_stWsMgr.stHooks.pfExportExtra(bIncludeArchived, &pstJ->pcExtraJson,
                                          &pstJ->pcRedactedJson, g_stWsMgr.stHooks.pvUser);
    if (DM_OK != iRc)
    {
      if (NULL != pstJ->pcExtraJson)
        dm_free_tag(pstJ->pcExtraJson);
      if (NULL != pstJ->pcRedactedJson)
        dm_free_tag(pstJ->pcRedactedJson);
      dm_free_tag(pstJ);
      return iRc;
    }
  }

  iRc = dm_db_submit(ws__export_db_job, ws__export_done, pstJ);
  if (DM_OK != iRc)
  {
    if (NULL != pstJ->pcExtraJson)
      dm_free_tag(pstJ->pcExtraJson);
    if (NULL != pstJ->pcRedactedJson)
      dm_free_tag(pstJ->pcRedactedJson);
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_ws_export_snapshot(dm_in bool_t bIncludeArchived, dm_in const char *pcDstPath,
                          dm_in bf_ws_export_cb pfDone, dm_io void *pvUser)
{
  bf_ws_export_opt_st stOpt;
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.bIncludeArchived = bIncludeArchived;
  stOpt.i64ProjID = 0;
  stOpt.bIncludeMessages = DM_TRUE;
  stOpt.pcDstPath = pcDstPath;
  return bf_ws_export_snapshot_ex(&stOpt, pfDone, pvUser);
}

/* ======================== 幂等导入（chat.import 5920） ======================== */

typedef struct ws_import_mgr_ref
{
  char acProjUid[BF_WS_UID_CAP];
  char acMgrRef[128];
  int64 i64ResolvedProjID;
  int64 i64ResolvedBotID;
} ws_import_mgr_ref_st;

typedef struct ws_import_job
{
  char acSourceTag[128];
  char acSrcPath[BF_WS_PATH_CAP];
  char *pcPayload;
  size_t uPayloadLen;
  bool_t bPayloadFromFs;
  char acBackupPath[BF_WS_PATH_CAP + 48u];
  int64 i64NowMs;
  bf_ws_import_res_st stRes;
  bf_ws_import_cb pfDone;
  void *pvUser;
} ws_import_job_st;

static int ws__import_apply_extra_db(dm_in dm_db_st *pstDb, dm_io ws_import_job_st *pstJ)
{
  bf_ws_import_extra_counts_st stExtra;
  int iRc = DM_OK;

  if (NULL == g_stWsMgr.stHooks.pfImportExtraDb)
    return DM_OK;
  memset(&stExtra, 0, sizeof(stExtra));
  iRc = g_stWsMgr.stHooks.pfImportExtraDb(pstDb, pstJ->acSourceTag, pstJ->pcPayload,
                                          pstJ->uPayloadLen, pstJ->stRes.acBackupPath, &stExtra,
                                          g_stWsMgr.stHooks.pvUser);
  if (DM_OK != iRc)
    return iRc;
  pstJ->stRes.u32ImportedRoles = stExtra.u32Roles;
  pstJ->stRes.u32ImportedGroups = stExtra.u32Groups;
  pstJ->stRes.u32ImportedBots = stExtra.u32Bots;
  pstJ->stRes.u32ImportedConvs = stExtra.u32Convs;
  pstJ->stRes.u32ImportedMsgs = stExtra.u32Msgs;
  pstJ->stRes.u32ImportedMems = stExtra.u32Mems;
  pstJ->stRes.u32ImportedTaskBatches = stExtra.u32TaskBatches;
  pstJ->stRes.u32ImportedTasks = stExtra.u32Tasks;
  pstJ->stRes.u32ImportedTaskDecisions = stExtra.u32TaskDecisions;
  pstJ->stRes.u32ImportedSchedules = stExtra.u32Schedules;
  pstJ->stRes.u32ImportedAttachments = stExtra.u32Attachments;
  pstJ->stRes.u32ImportedExtra =
      stExtra.u32Roles + stExtra.u32Groups + stExtra.u32Bots + stExtra.u32Convs + stExtra.u32Msgs +
      stExtra.u32Mems + stExtra.u32TaskBatches + stExtra.u32Tasks + stExtra.u32TaskDecisions +
      stExtra.u32Schedules + stExtra.u32Attachments;
  pstJ->stRes.u32SkippedExtra = stExtra.u32SkippedDups;
  pstJ->stRes.u32SkippedDups += stExtra.u32SkippedDups;
  return DM_OK;
}

static void ws__import_free_payload(dm_io ws_import_job_st *pstJ)
{
  if (NULL == pstJ->pcPayload)
    return;
  if (DM_TRUE == pstJ->bPayloadFromFs)
    dm_free(pstJ->pcPayload);
  else
    dm_free_tag(pstJ->pcPayload);
  pstJ->pcPayload = NULL;
  pstJ->uPayloadLen = 0u;
  pstJ->bPayloadFromFs = DM_FALSE;
}

static const char *ws__proj_str(dm_in const dm_json_val_t *pstRoot, dm_in uint32 u32Idx,
                                dm_in const char *pcKey, dm_in const char *pcDef)
{
  char acPtr[64];
  (void)snprintf(acPtr, sizeof(acPtr), "/projects/%u/%s", (unsigned)u32Idx, pcKey);
  return dm_json_str(pstRoot, acPtr, pcDef);
}

static int64 ws__proj_int(dm_in const dm_json_val_t *pstRoot, dm_in uint32 u32Idx,
                          dm_in const char *pcKey, dm_in int64 i64Def)
{
  char acPtr[64];
  (void)snprintf(acPtr, sizeof(acPtr), "/projects/%u/%s", (unsigned)u32Idx, pcKey);
  return dm_json_int(pstRoot, acPtr, i64Def);
}

static int ws__import_load_src_file(dm_io ws_import_job_st *pstJ)
{
  char *pcClean = NULL;
  size_t uCleanLen = 0u;
  int iRc = DM_OK;

  if ('\0' != pstJ->acSrcPath[0])
  {
    dm_fs_st stLk;
    char *pcFileBuf = NULL;
    size_t uFileLen = 0u;
    int iLkRc = 0;

    memset(&stLk, 0, sizeof(stLk));
    iLkRc = dm_fs_readlink(NULL, &stLk, pstJ->acSrcPath, NULL);
    dm_fs_req_cleanup(&stLk);
    if (0 == iLkRc)
      return BF_WS_E_PATH_FORBIDDEN;
    iRc = dm_fs_read_file(pstJ->acSrcPath, BF_WS_IMPORT_FILE_MAX_BYTES, &pcFileBuf, &uFileLen);
    if ((DM_OK != iRc) || (0u == uFileLen))
    {
      if (NULL != pcFileBuf)
        dm_free(pcFileBuf);
      if (DM_OK != iRc)
        return (DM_RANGE == iRc) ? DM_OVERFLOW : iRc;
      return BF_CHAT_E_IMPORT_CORRUPT;
    }
    pstJ->pcPayload = pcFileBuf;
    pstJ->uPayloadLen = uFileLen;
    pstJ->bPayloadFromFs = DM_TRUE;
  }

  iRc = bf_utf8_sanitize_copy_if_needed(pstJ->pcPayload, pstJ->uPayloadLen, &pcClean, &uCleanLen);
  if (DM_OK != iRc)
    return iRc;
  if (NULL != pcClean)
  {
    ws__import_free_payload(pstJ);
    pstJ->pcPayload = pcClean;
    pstJ->uPayloadLen = uCleanLen;
  }
  return DM_OK;
}

static bool_t ws__import_has_valid_root(dm_in const dm_json_val_t *pstRoot)
{
  if ((dm_json_int(pstRoot, "/version", 0) > 0) ||
      ('\0' != dm_json_str(pstRoot, "/version", "")[0]))
    return DM_TRUE;
  return ((NULL != dm_json_str(pstRoot, "/projects/0/name", NULL)) ||
          (NULL != dm_json_str(pstRoot, "/bots/0/name", NULL)) ||
          (NULL != dm_json_str(pstRoot, "/convs/0/kind", NULL)) ||
          (NULL != dm_json_str(pstRoot, "/msgs/0/body_text", NULL)) ||
          (NULL != dm_json_str(pstRoot, "/msgs/0/body", NULL)) ||
          (NULL != dm_json_str(pstRoot, "/msgs/0/content", NULL)) ||
          (NULL != dm_json_str(pstRoot, "/msgs/0/text", NULL)) ||
          (NULL != dm_json_str(pstRoot, "/extra/msgs/0/body_text", NULL)) ||
          (NULL != dm_json_str(pstRoot, "/extra/msgs/0/content", NULL)) ||
          (NULL != dm_json_str(pstRoot, "/extra/msgs/0/text", NULL)) ||
          (NULL != dm_json_str(pstRoot, "/roles/0/name", NULL)) ||
          (NULL != dm_json_str(pstRoot, "/groups/0/name", NULL)) ||
          (NULL != dm_json_str(pstRoot, "/bot_memories/0/content", NULL)) ||
          (NULL != dm_json_str(pstRoot, "/extra/bot_memories/0/content", NULL)) ||
          ('\0' != dm_json_str(pstRoot, "/global_memory", "")[0]))
             ? DM_TRUE
             : DM_FALSE;
}

static void ws__import_collect_mgr_ref(dm_in const dm_json_val_t *pstRoot, dm_in uint32 u32Idx,
                                       dm_in const char *pcProjUid,
                                       dm_io ws_import_mgr_ref_st *pastRefs, dm_io uint32 *pu32Cnt)
{
  char acRef[128];
  const char *pcVal = ws__proj_str(pstRoot, u32Idx, "manager_bot_uid", NULL);

  if ((NULL == pastRefs) || (NULL == pu32Cnt) || (*pu32Cnt >= BF_WS_PROJ_MAX))
    return;
  acRef[0] = '\0';
  if ((NULL == pcVal) || ('\0' == pcVal[0]))
    pcVal = ws__proj_str(pstRoot, u32Idx, "manager_bot_legacy_id", NULL);
  if ((NULL == pcVal) || ('\0' == pcVal[0]))
    pcVal = ws__proj_str(pstRoot, u32Idx, "manager_bot_id", NULL);
  if ((NULL != pcVal) && ('\0' != pcVal[0]))
    bf_str_copy(acRef, sizeof(acRef), pcVal);
  else
  {
    int64 i64Mid = ws__proj_int(pstRoot, u32Idx, "manager_bot_id", 0);
    if (i64Mid > 0)
      (void)snprintf(acRef, sizeof(acRef), "%lld", (long long)i64Mid);
  }
  if ('\0' != acRef[0])
  {
    bf_str_copy(pastRefs[*pu32Cnt].acProjUid, sizeof(pastRefs[*pu32Cnt].acProjUid), pcProjUid);
    bf_str_copy(pastRefs[*pu32Cnt].acMgrRef, sizeof(pastRefs[*pu32Cnt].acMgrRef), acRef);
    (*pu32Cnt)++;
  }
}

static int ws__import_projects_db(dm_in dm_db_st *pstDb, dm_io ws_import_job_st *pstJ,
                                  dm_in const dm_json_val_t *pstRoot,
                                  dm_io ws_import_mgr_ref_st *pastMgrRefs, dm_io uint32 *pu32MgrCnt)
{
  uint32 u32Idx = 0u;
  int iRc = DM_OK;

  for (u32Idx = 0u; u32Idx < BF_WS_PROJ_MAX; u32Idx++)
  {
    char acPtr[64];
    char acSynthUid[192];
    const char *pcUid = ws__proj_str(pstRoot, u32Idx, "proj_uid", NULL);
    const char *pcLeg = ws__proj_str(pstRoot, u32Idx, "legacy_id", NULL);
    const char *pcName = ws__proj_str(pstRoot, u32Idx, "name", NULL);
    dm_stmt_st *pstStmt = NULL;
    bool_t bExists = DM_FALSE;
    int64 i64Cre = 0;
    int64 i64Upd = 0;
    int iArchived = 0;

    if ((NULL == pcUid) && (NULL == pcLeg) && (NULL == pcName))
      break;
    if ((NULL == pcUid) || ('\0' == pcUid[0]))
    {
      const char *pcIdStr = ws__proj_str(pstRoot, u32Idx, "id", NULL);
      int64 i64Pid = ws__proj_int(pstRoot, u32Idx, "id", 0);
      if ((NULL != pcLeg) && ('\0' != pcLeg[0]))
      {
        (void)snprintf(acSynthUid, sizeof(acSynthUid), "leg_%s_%s", pstJ->acSourceTag, pcLeg);
        pcUid = acSynthUid;
      }
      else if ((NULL != pcIdStr) && ('\0' != pcIdStr[0]))
      {
        (void)snprintf(acSynthUid, sizeof(acSynthUid), "leg_%s_%s", pstJ->acSourceTag, pcIdStr);
        pcUid = acSynthUid;
      }
      else if (i64Pid > 0)
      {
        (void)snprintf(acSynthUid, sizeof(acSynthUid), "leg_%s_%lld", pstJ->acSourceTag,
                       (long long)i64Pid);
        pcUid = acSynthUid;
      }
    }
    if ((NULL == pcUid) || ('\0' == pcUid[0]) || (NULL == pcName) || ('\0' == pcName[0]))
      return BF_CHAT_E_IMPORT_CORRUPT;
    ws__import_collect_mgr_ref(pstRoot, u32Idx, pcUid, pastMgrRefs, pu32MgrCnt);

    iRc = dm_db_prep(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;", &pstStmt);
    if (DM_OK != iRc)
      return iRc;
    (void)dm_db_bind_text(pstStmt, 1, pcUid, -1);
    bExists = (DM_DB_ROW == dm_db_step(pstStmt)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
    if (DM_TRUE == bExists)
    {
      pstJ->stRes.u32SkippedProjs++;
      continue;
    }

    i64Cre = ws__proj_int(pstRoot, u32Idx, "created_ms", 0);
    if (i64Cre <= 0)
      i64Cre = pstJ->i64NowMs;
    i64Upd = ws__proj_int(pstRoot, u32Idx, "updated_ms", 0);
    if (i64Upd <= 0)
      i64Upd = i64Cre;
    iRc = dm_db_prep(
        pstDb,
        "INSERT INTO chat_proj("
        "proj_uid, name, stage, description, stages_json, manager_bot_id, ext_director, archived, "
        "sort_order, created_ms, updated_ms) "
        "VALUES(?1, ?2, ?3, ?4, ?5, 0, ?6, ?7, ?8, ?9, ?10);",
        &pstStmt);
    if (DM_OK != iRc)
      return iRc;
    (void)dm_db_bind_text(pstStmt, 1, pcUid, -1);
    (void)dm_db_bind_text(pstStmt, 2, pcName, -1);
    (void)dm_db_bind_text(pstStmt, 3, ws__proj_str(pstRoot, u32Idx, "stage", ""), -1);
    (void)dm_db_bind_text(pstStmt, 4, ws__proj_str(pstRoot, u32Idx, "description", ""), -1);
    (void)dm_db_bind_text(pstStmt, 5, ws__proj_str(pstRoot, u32Idx, "stages_json", "[]"), -1);
    (void)dm_db_bind_int(pstStmt, 6,
                         (0 != ws__proj_int(pstRoot, u32Idx, "ext_director", 0)) ? 1 : 0);
    (void)snprintf(acPtr, sizeof(acPtr), "/projects/%u/archived", (unsigned)u32Idx);
    iArchived = (0 != dm_json_int(pstRoot, acPtr, 0)) ||
                (DM_TRUE == dm_json_bool(pstRoot, acPtr, DM_FALSE));
    (void)dm_db_bind_int(pstStmt, 7, iArchived ? 1 : 0);
    (void)dm_db_bind_int(pstStmt, 8,
                         (int)ws__proj_int(pstRoot, u32Idx, "sort_order", (int64)u32Idx));
    (void)dm_db_bind_int64(pstStmt, 9, i64Cre);
    (void)dm_db_bind_int64(pstStmt, 10, i64Upd);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
    if (DM_OK != iRc)
      return iRc;
    ws__cache_proj_uid_upsert(dm_db_last_rowid(pstDb), pcUid);

    iRc = dm_db_prep(
        pstDb,
        "INSERT INTO proj_ui_pref(proj_uid, home_modules_json, updated_ms) VALUES(?1, ?2, ?3) "
        "ON CONFLICT(proj_uid) DO UPDATE SET home_modules_json=excluded.home_modules_json, "
        "updated_ms=excluded.updated_ms;",
        &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pcUid, -1);
      (void)dm_db_bind_text(
          pstStmt, 2,
          ws__proj_str(pstRoot, u32Idx, "home_modules_json", BF_WS_DEFAULT_HOME_MODULES), -1);
      (void)dm_db_bind_int64(pstStmt, 3, i64Upd);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
    if (DM_OK != iRc)
      return iRc;
    pstJ->stRes.u32ImportedProjs++;
  }
  return DM_OK;
}

static int ws__import_reconcile_mgr_bots_db(dm_in dm_db_st *pstDb,
                                            dm_in const ws_import_job_st *pstJ,
                                            dm_io ws_import_mgr_ref_st *pastRefs,
                                            dm_in uint32 u32Cnt)
{
  uint32 u32K = 0u;

  for (u32K = 0u; u32K < u32Cnt; u32K++)
  {
    dm_stmt_st *pstS = NULL;
    int64 i64ProjID = 0;
    int64 i64CurMgr = 0;
    int64 i64BotID = 0;
    int iRc = DM_OK;

    if (DM_OK ==
        dm_db_prep(pstDb, "SELECT id, manager_bot_id FROM chat_proj WHERE proj_uid=?1;", &pstS))
    {
      (void)dm_db_bind_text(pstS, 1, pastRefs[u32K].acProjUid, -1);
      if (DM_DB_ROW == dm_db_step(pstS))
      {
        i64ProjID = dm_db_col_int64(pstS, 0);
        i64CurMgr = dm_db_col_int64(pstS, 1);
      }
      dm_db_finalize(pstS);
      pstS = NULL;
    }
    if ((i64ProjID <= 0) || (i64CurMgr > 0))
      continue;
    if (DM_OK ==
        dm_db_prep(pstDb, "SELECT id FROM chat_bot WHERE bot_uid=?1 AND proj_id=?2;", &pstS))
    {
      (void)dm_db_bind_text(pstS, 1, pastRefs[u32K].acMgrRef, -1);
      (void)dm_db_bind_int64(pstS, 2, i64ProjID);
      if (DM_DB_ROW == dm_db_step(pstS))
        i64BotID = dm_db_col_int64(pstS, 0);
      dm_db_finalize(pstS);
      pstS = NULL;
    }
    if ((i64BotID <= 0) && (DM_OK == dm_db_prep(pstDb,
                                                "SELECT m.new_id FROM chat_legacy_map m "
                                                "JOIN chat_bot b ON b.id=m.new_id "
                                                "WHERE m.source_tag=?1 AND m.entity_type='bot' "
                                                "AND m.legacy_key=?2 AND b.proj_id=?3;",
                                                &pstS)))
    {
      (void)dm_db_bind_text(pstS, 1, pstJ->acSourceTag, -1);
      (void)dm_db_bind_text(pstS, 2, pastRefs[u32K].acMgrRef, -1);
      (void)dm_db_bind_int64(pstS, 3, i64ProjID);
      if (DM_DB_ROW == dm_db_step(pstS))
        i64BotID = dm_db_col_int64(pstS, 0);
      dm_db_finalize(pstS);
      pstS = NULL;
    }
    if (i64BotID <= 0)
      continue;
    iRc = dm_db_prep(
        pstDb, "UPDATE chat_proj SET manager_bot_id=?1 WHERE id=?2 AND manager_bot_id=0;", &pstS);
    if (DM_OK != iRc)
      return iRc;
    (void)dm_db_bind_int64(pstS, 1, i64BotID);
    (void)dm_db_bind_int64(pstS, 2, i64ProjID);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
    if (DM_OK != iRc)
      return iRc;
    pastRefs[u32K].i64ResolvedProjID = i64ProjID;
    pastRefs[u32K].i64ResolvedBotID = i64BotID;
  }
  return DM_OK;
}

static int ws__import_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_import_job_st *pstJ = (ws_import_job_st *)pvUser;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  ws_import_mgr_ref_st *pastMgrRefs = NULL;
  uint32 u32MgrCnt = 0u;
  uint32 u32K = 0u;
  int iJsonErr = DM_OK;
  int iRc = ws__import_load_src_file(pstJ);

  if (DM_OK != iRc)
    return iRc;
  pstDoc = dm_json_read(pstJ->pcPayload, pstJ->uPayloadLen, BF_WS_IMPORT_FILE_MAX_BYTES, &iJsonErr);
  if (NULL == pstDoc)
    return (DM_OVERFLOW == iJsonErr) ? DM_OVERFLOW : BF_CHAT_E_IMPORT_CORRUPT;
  pstRoot = dm_json_doc_root(pstDoc);
  if (DM_FALSE == ws__import_has_valid_root(pstRoot))
  {
    dm_json_doc_free(pstDoc);
    return BF_CHAT_E_IMPORT_CORRUPT;
  }
  if ('\0' != pstJ->acBackupPath[0])
  {
    iRc = dm_db_backup(pstDb, pstJ->acBackupPath);
    if (DM_OK != iRc)
    {
      dm_json_doc_free(pstDoc);
      return iRc;
    }
    bf_str_copy(pstJ->stRes.acBackupPath, sizeof(pstJ->stRes.acBackupPath), pstJ->acBackupPath);
  }
  pastMgrRefs = (ws_import_mgr_ref_st *)dm_calloc_tag(BF_WS_PROJ_MAX, sizeof(*pastMgrRefs),
                                                      DM_MEM_TAG_SCENARIO);
  if (NULL == pastMgrRefs)
  {
    dm_json_doc_free(pstDoc);
    return DM_ALLOC;
  }
  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    dm_free_tag(pastMgrRefs);
    dm_json_doc_free(pstDoc);
    return iRc;
  }
  iRc = ws__import_projects_db(pstDb, pstJ, pstRoot, pastMgrRefs, &u32MgrCnt);
  dm_json_doc_free(pstDoc);
  pstJ->stRes.u32SkippedDups = pstJ->stRes.u32SkippedProjs;
  if (DM_OK == iRc)
    iRc = ws__import_apply_extra_db(pstDb, pstJ);
  if (DM_OK == iRc)
    iRc = ws__import_reconcile_mgr_bots_db(pstDb, pstJ, pastMgrRefs, u32MgrCnt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    dm_free_tag(pastMgrRefs);
    return iRc;
  }
  iRc = dm_db_commit(pstDb);
  if (DM_OK == iRc)
  {
    for (u32K = 0u; u32K < u32MgrCnt; u32K++)
    {
      if ((pastMgrRefs[u32K].i64ResolvedProjID > 0) && (pastMgrRefs[u32K].i64ResolvedBotID > 0))
        ws__cache_mgr_upsert(pastMgrRefs[u32K].i64ResolvedProjID,
                             pastMgrRefs[u32K].i64ResolvedBotID);
    }
  }
  dm_free_tag(pastMgrRefs);
  return iRc;
}

static void ws__import_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_import_job_st *pstJ = (ws_import_job_st *)pvUser;

  if ((DM_OK == iRc) && (NULL != g_stWsMgr.stHooks.pfImportExtra))
    iRc = g_stWsMgr.stHooks.pfImportExtra(pstJ->acSourceTag, pstJ->pcPayload, pstJ->uPayloadLen,
                                          &pstJ->stRes.u32ImportedExtra,
                                          &pstJ->stRes.u32SkippedExtra, g_stWsMgr.stHooks.pvUser);
  if (DM_OK == iRc)
    bf_task_sched_rearm_async();
  if (NULL != pstJ->pfDone)
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  ws__import_free_payload(pstJ);
  dm_free_tag(pstJ);
}

static int ws__import_init_and_submit(dm_io ws_import_job_st *pstJ, dm_in const char *pcSourceTag,
                                      dm_in bf_ws_import_cb pfDone, dm_io void *pvUser)
{
  int64 i64Now = bf_now_utc_ms();

  bf_str_copy(pstJ->acSourceTag, sizeof(pstJ->acSourceTag), pcSourceTag);
  pstJ->i64NowMs = i64Now;
  if ('\0' != g_stWsMgr.acBackupDir[0])
  {
    int iN = snprintf(pstJ->acBackupPath, sizeof(pstJ->acBackupPath), "%s/bf_import_%lld.db",
                      g_stWsMgr.acBackupDir, (long long)i64Now);
    if ((iN < 0) || ((size_t)iN >= sizeof(pstJ->acBackupPath)))
      return DM_OVERFLOW;
  }
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  return dm_db_submit(ws__import_db_job, ws__import_done, pstJ);
}

int bf_ws_import_snapshot(dm_in const char *pcSourceTag, dm_in const char *pcPayloadJson,
                          dm_in size_t uPayloadLen, dm_in bf_ws_import_cb pfDone,
                          dm_io void *pvUser)
{
  ws_import_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pcSourceTag) || ('\0' == pcSourceTag[0]) || (NULL == pcPayloadJson) ||
      (0u == uPayloadLen))
    return DM_INVALID;
  if (uPayloadLen > BF_WS_IMPORT_MAX_BYTES)
    return DM_OVERFLOW;
  pstJ = (ws_import_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->pcPayload = (char *)dm_malloc_tag(uPayloadLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->pcPayload)
  {
    dm_free_tag(pstJ);
    return DM_ALLOC;
  }
  memcpy(pstJ->pcPayload, pcPayloadJson, uPayloadLen);
  pstJ->pcPayload[uPayloadLen] = '\0';
  pstJ->uPayloadLen = uPayloadLen;
  iRc = ws__import_init_and_submit(pstJ, pcSourceTag, pfDone, pvUser);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ->pcPayload);
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_ws_import_snapshot_file(dm_in const char *pcSourceTag, dm_in const char *pcSrcPath,
                               dm_in bf_ws_import_cb pfDone, dm_io void *pvUser)
{
  ws_import_job_st *pstJ = NULL;
  bf_ws_check_res_st stPathChk;
  int iRc = DM_OK;

  if ((NULL == pcSourceTag) || ('\0' == pcSourceTag[0]) || (NULL == pcSrcPath) ||
      ('\0' == pcSrcPath[0]))
    return DM_INVALID;
  memset(&stPathChk, 0, sizeof(stPathChk));
  iRc = bf_ws_validate_and_norm_dir_n(pcSrcPath, strlen(pcSrcPath), "non_local_skip", &stPathChk);
  if (DM_OK != iRc)
    return iRc;
  pstJ = (ws_import_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  bf_str_copy(pstJ->acSrcPath, sizeof(pstJ->acSrcPath), stPathChk.acNormPath);
  iRc = ws__import_init_and_submit(pstJ, pcSourceTag, pfDone, pvUser);
  if (DM_OK != iRc)
    dm_free_tag(pstJ);
  return iRc;
}
