/**
 ******************************************************************************
 * @file    bf_biz_workspace_sync.c
 * @brief   B1 项目 M2 推送、M3 跨设备同步（严禁携带 work_dir）、以及全库安全导出
 *          与幂等导入实现（自动热备、体积限流、损坏 JSON 拦截）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.workspace"

#include "bf_biz_workspace_priv.h"

#include "../../svc/push/bf_svc_push.h"
#include "../../svc/sync/bf_svc_sync.h"

#include <dm/sha256.h>

#include <stdio.h>
#include <string.h>

#include "common/bf_jbuf.h"

/* ======================== 动态字符串缓冲（复用 common/bf_jbuf.h） ======================== */

static bool_t ws__sb_append(dm_io bf_jbuf_st *pstSb, dm_in const char *pcText)
{
  if (0u == pstSb->uMaxCap)
  {
    pstSb->uMaxCap = BF_WS_EXPORT_MAX_BYTES;
  }
  return (DM_OK == bf_jbuf_append_s(pstSb, pcText)) ? DM_TRUE : DM_FALSE;
}

/* ======================== M2 TOPIC_PROJ 推送 ======================== */

void ws__emit_proj_event(dm_in const char *pcAction, dm_in int64 i64ProjID,
                         dm_in const char *pcProjUID)
{
  char acBuf[256];
  size_t uPos = 0u;
  char acIdBuf[64];

  if ((NULL != pcAction) && (0 == strcmp(pcAction, "deleted")))
  {
    ws__cache_proj_uid_remove(i64ProjID);
  }
  else if ((i64ProjID > 0) && (NULL != pcProjUID) && ('\0' != pcProjUID[0]))
  {
    ws__cache_proj_uid_upsert(i64ProjID, pcProjUID);
  }
  acBuf[0] = '\0';
  if (DM_FALSE == ws__append_str(acBuf, sizeof(acBuf), &uPos, "{\"event\":"))
  {
    return;
  }
  if (DM_FALSE == ws__append_json_escaped(acBuf, sizeof(acBuf), &uPos, pcAction))
  {
    return;
  }
  (void)snprintf(acIdBuf, sizeof(acIdBuf), ",\"proj_id\":%lld,\"proj_uid\":", (long long)i64ProjID);
  if ((DM_FALSE == ws__append_str(acBuf, sizeof(acBuf), &uPos, acIdBuf)) ||
      (DM_FALSE == ws__append_json_escaped(acBuf, sizeof(acBuf), &uPos,
                                           (NULL != pcProjUID) ? pcProjUID : "")) ||
      (DM_FALSE == ws__append_str(acBuf, sizeof(acBuf), &uPos, "}")))
  {
    return;
  }
  (void)push_emit(BF_WS__TOPIC_PROJ, (NULL != pcProjUID) ? pcProjUID : "proj", acBuf, (uint32)uPos);
}

/* ======================== M3 同步实体 'proj'（严格不带 work_dir） ======================== */

void ws__sync_lookup_bot_uid_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID, dm_out char *pcOut,
                                dm_in size_t uCap)
{
  dm_stmt_st *pstS = NULL;
  pcOut[0] = '\0';
  if (i64BotID <= 0)
  {
    return;
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT bot_uid FROM chat_bot WHERE id=?1;", &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64BotID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      bf_str_copy(pcOut, uCap, dm_db_col_text(pstS, 0));
    }
    dm_db_finalize(pstS);
  }
}

static int64 ws__sync_lookup_bot_id_db(dm_in dm_db_st *pstDb, dm_in const char *pcBotUID)
{
  dm_stmt_st *pstS = NULL;
  int64 i64BotID = 0;
  if ((NULL == pcBotUID) || ('\0' == pcBotUID[0]))
  {
    return 0;
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT id FROM chat_bot WHERE bot_uid=?1;", &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcBotUID, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      i64BotID = dm_db_col_int64(pstS, 0);
    }
    dm_db_finalize(pstS);
  }
  return i64BotID;
}

static void ws__pending_mgr_set(dm_in const char *pcProjUID, dm_in const char *pcBotUID)
{
  uint32 u32I = 0u;
  int iFree = -1;

  if ((NULL == pcProjUID) || ('\0' == pcProjUID[0]))
  {
    return;
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < BF_WS__PENDING_MGR_MAX; u32I++)
  {
    bf__ws_pending_mgr_ent_st *pstE = &g_stWsMgr.astPendingMgrs[u32I];
    if ((DM_TRUE == pstE->bUsed) && (0 == strcmp(pstE->acProjUID, pcProjUID)))
    {
      if ((NULL == pcBotUID) || ('\0' == pcBotUID[0]))
      {
        memset(pstE, 0, sizeof(*pstE));
      }
      else
      {
        bf_str_copy(pstE->acBotUID, sizeof(pstE->acBotUID), pcBotUID);
      }
      if (DM_TRUE == g_stWsMgr.bCacheMuInited)
      {
        dm_mutex_unlock(&g_stWsMgr.stCacheMu);
      }
      return;
    }
    if ((DM_FALSE == pstE->bUsed) && (iFree < 0))
    {
      iFree = (int)u32I;
    }
  }
  if ((NULL != pcBotUID) && ('\0' != pcBotUID[0]) && (iFree >= 0))
  {
    bf__ws_pending_mgr_ent_st *pstE = &g_stWsMgr.astPendingMgrs[iFree];
    memset(pstE, 0, sizeof(*pstE));
    pstE->bUsed = DM_TRUE;
    bf_str_copy(pstE->acProjUID, sizeof(pstE->acProjUID), pcProjUID);
    bf_str_copy(pstE->acBotUID, sizeof(pstE->acBotUID), pcBotUID);
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
}

static bool_t ws__pending_mgr_has_any(void)
{
  uint32 u32I = 0u;
  bool_t bAny = DM_FALSE;

  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < BF_WS__PENDING_MGR_MAX; u32I++)
  {
    if (DM_TRUE == g_stWsMgr.astPendingMgrs[u32I].bUsed)
    {
      bAny = DM_TRUE;
      break;
    }
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
  return bAny;
}

typedef struct ws_mgr_reconcile_job
{
  uint32 u32Resolved;
} ws_mgr_reconcile_job_st;

static int ws__reconcile_pending_mgrs_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_mgr_reconcile_job_st *pstJ = (ws_mgr_reconcile_job_st *)pvUser;
  bf__ws_pending_mgr_ent_st astSnap[BF_WS__PENDING_MGR_MAX];
  uint32 u32I = 0u;

  memset(astSnap, 0, sizeof(astSnap));
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  memcpy(astSnap, g_stWsMgr.astPendingMgrs, sizeof(astSnap));
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }

  for (u32I = 0u; u32I < BF_WS__PENDING_MGR_MAX; u32I++)
  {
    int64 i64BotID = 0;
    int64 i64ProjID = 0;
    dm_stmt_st *pstS = NULL;

    if (DM_TRUE != astSnap[u32I].bUsed)
    {
      continue;
    }
    i64BotID = ws__sync_lookup_bot_id_db(pstDb, astSnap[u32I].acBotUID);
    if (i64BotID <= 0)
    {
      continue;
    }
    if (DM_OK == dm_db_prep(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;", &pstS))
    {
      (void)dm_db_bind_text(pstS, 1, astSnap[u32I].acProjUID, -1);
      if (DM_DB_ROW == dm_db_step(pstS))
      {
        i64ProjID = dm_db_col_int64(pstS, 0);
      }
      dm_db_finalize(pstS);
    }
    if (i64ProjID <= 0)
    {
      continue;
    }
    if (DM_OK == dm_db_prep(pstDb, "UPDATE chat_proj SET manager_bot_id=?1 WHERE id=?2;", &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, i64BotID);
      (void)dm_db_bind_int64(pstS, 2, i64ProjID);
      if (DM_OK == dm_db_step(pstS))
      {
        ws__cache_mgr_upsert(i64ProjID, i64BotID);
        ws__pending_mgr_set(astSnap[u32I].acProjUID, NULL);
        pstJ->u32Resolved++;
      }
      dm_db_finalize(pstS);
    }
  }
  return DM_OK;
}

static void ws__reconcile_pending_mgrs_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_mgr_reconcile_job_st *pstJ = (ws_mgr_reconcile_job_st *)pvUser;
  uint32 u32Resolved = (NULL != pstJ) ? pstJ->u32Resolved : 0u;
  if (NULL != pstJ)
  {
    dm_free_tag(pstJ);
  }
  g_stWsMgr.bMgrReconcileInFlight = DM_FALSE;
  if ((DM_OK == iRc) && (u32Resolved > 0u) && (DM_TRUE == g_stWsMgr.bInited))
  {
    ws__emit_proj_event("sync", 0, "");
  }
}

void bf_ws_reconcile_pending_managers_async(void)
{
  ws_mgr_reconcile_job_st *pstJ = NULL;
  if ((DM_TRUE != g_stWsMgr.bInited) || (DM_TRUE == g_stWsMgr.bMgrReconcileInFlight) ||
      (DM_FALSE == ws__pending_mgr_has_any()))
  {
    return;
  }
  pstJ = (ws_mgr_reconcile_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return;
  }
  g_stWsMgr.bMgrReconcileInFlight = DM_TRUE;
  if (DM_OK !=
      dm_db_submit(ws__reconcile_pending_mgrs_db_job, ws__reconcile_pending_mgrs_done, pstJ))
  {
    g_stWsMgr.bMgrReconcileInFlight = DM_FALSE;
    dm_free_tag(pstJ);
  }
}

static int ws__sync_serialize_db_job(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                     dm_out char **ppcJsonOut, dm_io void *pvCtx)
{
  dm_stmt_st *pstStmt = NULL;
  bf_jbuf_st stSb;
  char acNum[192];
  char acMgrUid[BF_WS_UID_CAP];
  int64 i64MgrBotID = 0;
  int iRc = DM_OK;
  const char *pcStages = NULL;
  const char *pcHome = NULL;

  (void)pvCtx;
  if ((NULL == pstDb) || (NULL == pcUid) || (NULL == ppcJsonOut))
  {
    return DM_INVALID;
  }
  *ppcJsonOut = NULL;
  memset(&stSb, 0, sizeof(stSb));
  stSb.uMaxCap = BF_WS_EXPORT_MAX_BYTES;
  acMgrUid[0] = '\0';

  /* 仅序列化 chat_proj 公共字段与 proj_ui_pref，绝不联查 dev_proj_workspace */
  iRc = dm_db_prep(
      pstDb,
      "SELECT p.proj_uid, p.name, p.stage, p.description, p.stages_json, p.manager_bot_id, "
      "p.ext_director, p.archived, p.sort_order, p.created_ms, p.updated_ms, "
      "COALESCE(u.home_modules_json, ''), COALESCE(u.util_whitelist_json, ''), "
      "COALESCE(u.util_whitelist_updated_ms, 0) "
      "FROM chat_proj p LEFT JOIN proj_ui_pref u ON u.proj_uid = p.proj_uid "
      "WHERE p.proj_uid = ?1;",
      &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pcUid, -1);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW != iRc)
  {
    dm_db_finalize(pstStmt);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }

  pcStages = dm_db_col_text(pstStmt, 4);
  if ((NULL == pcStages) || ('\0' == pcStages[0]))
  {
    pcStages = "[]";
  }
  pcHome = dm_db_col_text(pstStmt, 11);
  if ((NULL == pcHome) || ('\0' == pcHome[0]))
  {
    pcHome = BF_WS_DEFAULT_HOME_MODULES;
  }
  i64MgrBotID = dm_db_col_int64(pstStmt, 5);
  ws__sync_lookup_bot_uid_db(pstDb, i64MgrBotID, acMgrUid, sizeof(acMgrUid));
  {
    bf_jbuf_st stWlJson;
    const char *pcWlOut =
        "{\"excluded_roles\":[],\"excluded_bot_ids\":[],\"excluded_bot_uids\":[]}";
    memset(&stWlJson, 0, sizeof(stWlJson));
    if ((DM_OK == bf_jbuf_init(&stWlJson, 256u, DM_MEM_TAG_SCENARIO)) &&
        (DM_OK ==
         bf_ws_util_wl_export_json_db(pstDb, pcUid, dm_db_col_text(pstStmt, 12), &stWlJson)) &&
        (NULL != stWlJson.pcBuf))
    {
      pcWlOut = stWlJson.pcBuf;
    }

    (void)snprintf(acNum, sizeof(acNum),
                   ",\"manager_bot_id\":%lld,\"ext_director\":%d,\"archived\":%d,\"sort_order\":%d,"
                   "\"created_ms\":%lld,\"updated_ms\":%lld,\"home_modules_json\":",
                   (long long)i64MgrBotID, dm_db_col_int(pstStmt, 6), dm_db_col_int(pstStmt, 7),
                   dm_db_col_int(pstStmt, 8), (long long)dm_db_col_int64(pstStmt, 9),
                   (long long)dm_db_col_int64(pstStmt, 10));

    if ((DM_FALSE == ws__sb_append(&stSb, "{\"proj_uid\":")) ||
        (DM_OK != bf_jbuf_append_json_str(&stSb, dm_db_col_text(pstStmt, 0))) ||
        (DM_FALSE == ws__sb_append(&stSb, ",\"name\":")) ||
        (DM_OK != bf_jbuf_append_json_str(&stSb, dm_db_col_text(pstStmt, 1))) ||
        (DM_FALSE == ws__sb_append(&stSb, ",\"stage\":")) ||
        (DM_OK != bf_jbuf_append_json_str(&stSb, dm_db_col_text(pstStmt, 2))) ||
        (DM_FALSE == ws__sb_append(&stSb, ",\"description\":")) ||
        (DM_OK != bf_jbuf_append_json_str(&stSb, dm_db_col_text(pstStmt, 3))) ||
        (DM_FALSE == ws__sb_append(&stSb, ",\"stages_json\":")) ||
        (DM_OK != bf_jbuf_append_json_str(&stSb, pcStages)) ||
        (DM_FALSE == ws__sb_append(&stSb, acNum)) ||
        (DM_OK != bf_jbuf_append_json_str(&stSb, pcHome)) ||
        (DM_FALSE == ws__sb_append(&stSb, ",\"manager_bot_uid\":")) ||
        (DM_OK != bf_jbuf_append_json_str(&stSb, acMgrUid)) ||
        (DM_FALSE == ws__sb_append(&stSb, ",\"util_whitelist_json\":")) ||
        (DM_OK != bf_jbuf_append_json_str(&stSb, pcWlOut)) ||
        (DM_FALSE == ws__sb_append(&stSb, ",\"util_whitelist_updated_ms\":")) ||
        (DM_OK != bf_jbuf_append_i64(&stSb, dm_db_col_int64(pstStmt, 13))) ||
        (DM_FALSE == ws__sb_append(&stSb, "}")))
    {
      bf_jbuf_fini(&stWlJson);
      dm_db_finalize(pstStmt);
      bf_jbuf_fini(&stSb);
      return DM_ALLOC;
    }
    bf_jbuf_fini(&stWlJson);
  }

  dm_db_finalize(pstStmt);
  *ppcJsonOut = stSb.pcBuf;
  return DM_OK;
}

static int ws__sync_apply_ui_pref_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                     dm_in const char *pcHome, dm_in int64 i64Updated,
                                     dm_in const dm_json_val_t *pstRoot)
{
  dm_stmt_st *pstStmt = NULL;
  bf_jbuf_st stNormWl;
  const char *pcUtilWl = dm_json_str(pstRoot, "/util_whitelist_json",
                                     "{\"excluded_roles\":[],\"excluded_bot_ids\":[]}");
  const char *pcBindWl = pcUtilWl;
  int64 i64UtilWlUpd = dm_json_int(pstRoot, "/util_whitelist_updated_ms", 0);
  int iRc = DM_OK;

  memset(&stNormWl, 0, sizeof(stNormWl));
  if ((DM_OK == bf_jbuf_init(&stNormWl, 256u, DM_MEM_TAG_SCENARIO)) &&
      (DM_OK == bf_ws_util_wl_sync_apply_json_db(pstDb, pcUid, pcUtilWl, &stNormWl)) &&
      (NULL != stNormWl.pcBuf))
  {
    pcBindWl = stNormWl.pcBuf;
  }
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO proj_ui_pref(proj_uid, home_modules_json, updated_ms, util_whitelist_json, "
      "util_whitelist_updated_ms) VALUES(?1, ?2, ?3, ?4, ?5) "
      "ON CONFLICT(proj_uid) DO UPDATE SET "
      "home_modules_json=CASE WHEN excluded.updated_ms >= proj_ui_pref.updated_ms "
      "THEN excluded.home_modules_json ELSE proj_ui_pref.home_modules_json END, "
      "updated_ms=MAX(proj_ui_pref.updated_ms, excluded.updated_ms), "
      "util_whitelist_json=CASE WHEN excluded.util_whitelist_updated_ms > 0 AND "
      "excluded.util_whitelist_updated_ms >= proj_ui_pref.util_whitelist_updated_ms "
      "THEN excluded.util_whitelist_json ELSE proj_ui_pref.util_whitelist_json END, "
      "util_whitelist_updated_ms=MAX(proj_ui_pref.util_whitelist_updated_ms, "
      "excluded.util_whitelist_updated_ms);",
      &pstStmt);
  if (DM_OK != iRc)
  {
    bf_jbuf_fini(&stNormWl);
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pcUid, -1);
  (void)dm_db_bind_text(pstStmt, 2, pcHome, -1);
  (void)dm_db_bind_int64(pstStmt, 3, i64Updated);
  (void)dm_db_bind_text(pstStmt, 4, pcBindWl, -1);
  (void)dm_db_bind_int64(pstStmt, 5, i64UtilWlUpd);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  bf_jbuf_fini(&stNormWl);
  return iRc;
}

static int ws__sync_apply_db_job(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                 dm_in const char *pcJson, dm_io void *pvCtx)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  dm_stmt_st *pstStmt = NULL;
  const char *pcName = NULL;
  const char *pcStage = NULL;
  const char *pcDesc = NULL;
  const char *pcStages = NULL;
  const char *pcHome = NULL;
  int64 i64Mgr = 0;
  int64 i64Ext = 0;
  int64 i64Arch = 0;
  int64 i64Sort = 0;
  int64 i64Created = 0;
  int64 i64Updated = 0;
  int iErr = DM_OK;
  int iRc = DM_OK;

  (void)pvCtx;
  if ((NULL == pstDb) || (NULL == pcUid) || (NULL == pcJson))
  {
    return DM_INVALID;
  }
  pstDoc = dm_json_read(pcJson, strlen(pcJson), 65536u, &iErr);
  if (NULL == pstDoc)
  {
    return (DM_OK != iErr) ? iErr : DM_INVALID;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcName = dm_json_str(pstRoot, "/name", "");
  if ('\0' == pcName[0])
  {
    dm_json_doc_free(pstDoc);
    return DM_INVALID;
  }
  pcStage = dm_json_str(pstRoot, "/stage", "");
  pcDesc = dm_json_str(pstRoot, "/description", "");
  pcStages = dm_json_str(pstRoot, "/stages_json", "[]");
  pcHome = dm_json_str(pstRoot, "/home_modules_json", BF_WS_DEFAULT_HOME_MODULES);
  {
    const char *pcMgrUid = dm_json_str(pstRoot, "/manager_bot_uid", NULL);
    if (NULL != pcMgrUid)
    {
      if ('\0' != pcMgrUid[0])
      {
        i64Mgr = ws__sync_lookup_bot_id_db(pstDb, pcMgrUid);
        ws__pending_mgr_set(pcUid, (i64Mgr > 0) ? NULL : pcMgrUid);
      }
      else
      {
        i64Mgr = 0;
        ws__pending_mgr_set(pcUid, NULL);
      }
    }
    else
    {
      i64Mgr = dm_json_int(pstRoot, "/manager_bot_id", 0);
      ws__pending_mgr_set(pcUid, NULL);
    }
  }
  i64Ext = dm_json_int(pstRoot, "/ext_director", 0);
  i64Arch = dm_json_int(pstRoot, "/archived", 0);
  i64Sort = dm_json_int(pstRoot, "/sort_order", 0);
  i64Created = dm_json_int(pstRoot, "/created_ms", bf_now_utc_ms());
  i64Updated = dm_json_int(pstRoot, "/updated_ms", i64Created);

  /* 仅更新 chat_proj 与 proj_ui_pref，绝不覆写本机 dev_proj_workspace（BF-243） */
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO chat_proj("
      "proj_uid, name, stage, description, stages_json, manager_bot_id, ext_director, archived, "
      "sort_order, created_ms, updated_ms) "
      "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11) "
      "ON CONFLICT(proj_uid) DO UPDATE SET "
      "name=excluded.name, stage=excluded.stage, description=excluded.description, "
      "stages_json=excluded.stages_json, manager_bot_id=excluded.manager_bot_id, "
      "ext_director=excluded.ext_director, archived=excluded.archived, "
      "sort_order=excluded.sort_order, updated_ms=excluded.updated_ms "
      "WHERE excluded.updated_ms >= chat_proj.updated_ms;",
      &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, pcUid, -1);
    (void)dm_db_bind_text(pstStmt, 2, pcName, -1);
    (void)dm_db_bind_text(pstStmt, 3, pcStage, -1);
    (void)dm_db_bind_text(pstStmt, 4, pcDesc, -1);
    (void)dm_db_bind_text(pstStmt, 5, pcStages, -1);
    (void)dm_db_bind_int64(pstStmt, 6, i64Mgr);
    (void)dm_db_bind_int(pstStmt, 7, (0 != i64Ext) ? 1 : 0);
    (void)dm_db_bind_int(pstStmt, 8, (0 != i64Arch) ? 1 : 0);
    (void)dm_db_bind_int(pstStmt, 9, (int)i64Sort);
    (void)dm_db_bind_int64(pstStmt, 10, i64Created);
    (void)dm_db_bind_int64(pstStmt, 11, i64Updated);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  if (DM_OK == iRc)
  {
    if (DM_OK == dm_db_prep(pstDb,
                            "SELECT id, manager_bot_id, COALESCE(allowed_exec_devices_json,'') "
                            "FROM chat_proj WHERE proj_uid=?1;",
                            &pstStmt))
    {
      (void)dm_db_bind_text(pstStmt, 1, pcUid, -1);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        int64 i64Pid = dm_db_col_int64(pstStmt, 0);
        ws__cache_mgr_upsert(i64Pid, dm_db_col_int64(pstStmt, 1));
        ws__cache_proj_uid_upsert(i64Pid, pcUid);
        ws__cache_exec_devs_upsert(i64Pid, dm_db_col_text(pstStmt, 2));
      }
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
    iRc = ws__sync_apply_ui_pref_db(pstDb, pcUid, pcHome, i64Updated, pstRoot);
  }

  dm_json_doc_free(pstDoc);
  return iRc;
}

static int ws__sync_delete_db_job(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_io void *pvCtx)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  (void)pvCtx;
  if ((NULL == pstDb) || (NULL == pcUid))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(pstDb, "DELETE FROM proj_ui_pref WHERE proj_uid=?1;", &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, pcUid, -1);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb, "DELETE FROM dev_proj_workspace WHERE proj_uid=?1;", &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pcUid, -1);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb, "DELETE FROM chat_proj WHERE proj_uid=?1;", &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pcUid, -1);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  if (DM_OK == iRc)
  {
    /* 持 stCacheMu 立即驱逐热读工作区缓存，绝不放行已删项目路径（P1-7） */
    ws__cache_ws_remove_proj(pcUid);
    ws__cache_proj_uid_remove_uid(pcUid);
  }
  return iRc;
}

static int ws__sync_digest_db_job(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                  dm_io void *pvCtx)
{
  dm_stmt_st *pstStmt = NULL;
  bf_jbuf_st stArr;
  uint8 au8Dig[32];
  int iRc = DM_OK;

  (void)pvCtx;
  if ((NULL == pstDb) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acEntityType, sizeof(pstOut->acEntityType), "proj");
  memset(&stArr, 0, sizeof(stArr));
  stArr.uMaxCap = BF_WS_EXPORT_MAX_BYTES;

  if (DM_FALSE == ws__sb_append(&stArr, "["))
  {
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb, "SELECT proj_uid FROM chat_proj ORDER BY proj_uid ASC;", &pstStmt);
  if (DM_OK != iRc)
  {
    bf_jbuf_fini(&stArr);
    return iRc;
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstStmt)))
  {
    const char *pcUid = dm_db_col_text(pstStmt, 0);
    if ((pstOut->u32LiveCount > 0u) && (DM_FALSE == ws__sb_append(&stArr, ",")))
    {
      dm_db_finalize(pstStmt);
      bf_jbuf_fini(&stArr);
      return DM_ALLOC;
    }
    if (DM_OK != bf_jbuf_append_json_str(&stArr, pcUid))
    {
      dm_db_finalize(pstStmt);
      bf_jbuf_fini(&stArr);
      return DM_ALLOC;
    }
    pstOut->u32LiveCount++;
  }
  dm_db_finalize(pstStmt);
  if (DM_OK != iRc)
  {
    bf_jbuf_fini(&stArr);
    return iRc;
  }
  if (DM_FALSE == ws__sb_append(&stArr, "]"))
  {
    bf_jbuf_fini(&stArr);
    return DM_ALLOC;
  }

  memset(au8Dig, 0, sizeof(au8Dig));
  (void)dm_sha256_buf(stArr.pcBuf, stArr.uLen, au8Dig);
  (void)dm_sha256_to_hex(au8Dig, pstOut->acSha256Hex, sizeof(pstOut->acSha256Hex));
  pstOut->pcLiveUidsJson = stArr.pcBuf;
  return DM_OK;
}

static void ws__sync_after_commit(dm_in uint32 u32AppliedCount, dm_io void *pvCtx)
{
  (void)pvCtx;
  if (u32AppliedCount > 0u)
  {
    bf_ws_reconcile_pending_managers_async();
    ws__emit_proj_event("sync", 0, "");
  }
}

static bool_t ws__sync_resolve_proj_uid(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                        dm_in const char *pcJsonOpt, dm_out char *pcProjUidOut,
                                        dm_in size_t uCap, dm_io void *pvCtx)
{
  (void)pstDb;
  (void)pcJsonOpt;
  (void)pvCtx;
  if ((NULL == pcUid) || ('\0' == pcUid[0]) || (NULL == pcProjUidOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  bf_str_copy(pcProjUidOut, uCap, pcUid);
  return DM_TRUE;
}

void ws__sync_register(void)
{
  bf_sync_entity_reg_st stReg;

  memset(&stReg, 0, sizeof(stReg));
  stReg.pcEntityType = "proj";
  stReg.u32SchemaVer = 1u;
  stReg.bPrimaryAuthoritative = DM_TRUE;
  stReg.pfSerialize = ws__sync_serialize_db_job;
  stReg.pfApply = ws__sync_apply_db_job;
  stReg.pfDelete = ws__sync_delete_db_job;
  stReg.pfDigest = ws__sync_digest_db_job;
  stReg.pfAfterCommit = ws__sync_after_commit;
  stReg.bProjectScoped = DM_TRUE;
  stReg.pfResolveProjUid = ws__sync_resolve_proj_uid;
  (void)sync_register_entity(&stReg);

  memset(&stReg, 0, sizeof(stReg));
  stReg.pcEntityType = "proj_groups";
  stReg.u32SchemaVer = 1u;
  stReg.bPrimaryAuthoritative = DM_TRUE;
  stReg.pfSerialize = ws__sync_serialize_proj_groups_db;
  stReg.pfApply = ws__sync_apply_proj_groups_db;
  stReg.pfDelete = bf_ws__sync_delete_proj_groups_db;
  stReg.pfDigest = ws__sync_digest_proj_groups_db;
  stReg.pfAfterCommit = ws__sync_after_commit_proj_groups;
  stReg.bProjectScoped = DM_FALSE;
  (void)sync_register_entity(&stReg);
}

bool_t bf_ws_sync_ref_proj_db(dm_in dm_db_st *pstDb, dm_in int iOp, dm_in int64 i64LocalID,
                              dm_in const char *pcUid, dm_out char *pcUidOut, dm_in size_t uCap,
                              dm_out int64 *pi64LocalIdOut)
{
  dm_stmt_st *pstS = NULL;
  bool_t bOk = DM_FALSE;

  if (NULL == pstDb)
  {
    return DM_FALSE;
  }
  if (0 == iOp)
  {
    if (DM_OK == dm_db_prep(pstDb,
                            "SELECT 1 FROM sqlite_master WHERE type='table' AND name='chat_proj';",
                            &pstS))
    {
      bOk = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
      dm_db_finalize(pstS);
    }
    return bOk;
  }
  if (1 == iOp)
  {
    if ((i64LocalID <= 0) || (NULL == pcUidOut) || (0u == uCap))
    {
      return DM_FALSE;
    }
    pcUidOut[0] = '\0';
    if (DM_OK == dm_db_prep(pstDb, "SELECT proj_uid FROM chat_proj WHERE id=?1;", &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, i64LocalID);
      if (DM_DB_ROW == dm_db_step(pstS))
      {
        const char *pcU = dm_db_col_text(pstS, 0);
        if ((NULL != pcU) && ('\0' != pcU[0]))
        {
          bf_str_copy(pcUidOut, uCap, pcU);
          bOk = DM_TRUE;
        }
      }
      dm_db_finalize(pstS);
    }
    return bOk;
  }
  if (2 == iOp)
  {
    if ((NULL == pcUid) || ('\0' == pcUid[0]) || (NULL == pi64LocalIdOut))
    {
      return DM_FALSE;
    }
    *pi64LocalIdOut = 0;
    if (DM_OK == dm_db_prep(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;", &pstS))
    {
      (void)dm_db_bind_text(pstS, 1, pcUid, -1);
      if (DM_DB_ROW == dm_db_step(pstS))
      {
        int64 i64Id = dm_db_col_int64(pstS, 0);
        if (i64Id > 0)
        {
          *pi64LocalIdOut = i64Id;
          bOk = DM_TRUE;
        }
      }
      dm_db_finalize(pstS);
    }
    return bOk;
  }
  if ((3 == iOp) && (i64LocalID > 0) &&
      (DM_OK == dm_db_prep(pstDb, "SELECT 1 FROM chat_proj WHERE id=?1 AND proj_uid!='';", &pstS)))
  {
    (void)dm_db_bind_int64(pstS, 1, i64LocalID);
    bOk = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
  }
  return bOk;
}
