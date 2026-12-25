/**
 ******************************************************************************
 * @file    bf_svc_catalog_asset.c
 * @brief   M6 资产管理（acct_asset + acct_asset_assign）持久化 CRUD 实现。
 *          从 bf_svc_catalog.c 按聚合边界拆出，严守 BF-ARCH-01/02/05。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.catalog.asset"

#include "bf_svc_catalog_priv.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

/* ======================== 资产管理（acct_asset + acct_asset_assign） ======================== */

typedef struct cat_asset_upsert_job
{
  int64 i64ReqID;
  char acKind[32];
  char acName[128];
  char acSource[32];
  char acSpecJson[512];
  int64 i64NowMs;
  int64 i64AssetID;
  bf_acct_asset_id_cb pfDone;
  void *pvUser;
} cat_asset_upsert_job_st;

static int cat__asset_upsert_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  cat_asset_upsert_job_st *pstJ = (cat_asset_upsert_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  bool_t bUpdatedById = DM_FALSE;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (pstJ->i64ReqID > 0)
  {
    iRc =
        dm_db_prep(pstDb,
                   "UPDATE acct_asset SET kind=?1, name=?2, source=?3, spec_json=?4, updated_ms=?5 "
                   "WHERE id=?6;",
                   &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acKind, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->acName, -1);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->acSource, -1);
      (void)dm_db_bind_text(pstStmt, 4, pstJ->acSpecJson, -1);
      (void)dm_db_bind_int64(pstStmt, 5, pstJ->i64NowMs);
      (void)dm_db_bind_int64(pstStmt, 6, pstJ->i64ReqID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
      if ((DM_OK == iRc) && (dm_db_changes(pstDb) > 0))
      {
        pstJ->i64AssetID = pstJ->i64ReqID;
        bUpdatedById = DM_TRUE;
      }
    }
  }
  if ((DM_OK == iRc) && (DM_FALSE == bUpdatedById))
  {
    iRc = dm_db_prep(
        pstDb,
        "INSERT INTO acct_asset(kind, name, source, spec_json, updated_ms) "
        "VALUES(?1, ?2, ?3, ?4, ?5) "
        "ON CONFLICT(kind, name) DO UPDATE SET "
        "source=excluded.source, spec_json=excluded.spec_json, updated_ms=excluded.updated_ms;",
        &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acKind, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->acName, -1);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->acSource, -1);
      (void)dm_db_bind_text(pstStmt, 4, pstJ->acSpecJson, -1);
      (void)dm_db_bind_int64(pstStmt, 5, pstJ->i64NowMs);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }
  if ((DM_OK == iRc) && (DM_FALSE == bUpdatedById))
  {
    iRc = dm_db_prep(pstDb, "SELECT id FROM acct_asset WHERE kind=?1 AND name=?2;", &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acKind, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->acName, -1);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        pstJ->i64AssetID = dm_db_col_int64(pstStmt, 0);
      }
      dm_db_finalize(pstStmt);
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

static void cat__asset_upsert_db_done(dm_in int iRc, dm_io void *pvUser)
{
  cat_asset_upsert_job_st *pstJ = (cat_asset_upsert_job_st *)pvUser;
  const bf_svc_usage_hooks_st *pstHooks = usage__hooks_get();

  if (DM_OK == iRc)
  {
    cat__asset_cache_upsert(pstJ->i64AssetID, pstJ->acKind, pstJ->acName, pstJ->acSource,
                            pstJ->acSpecJson);
    if (NULL != pstHooks->pfSyncNotify)
    {
      char acUid[168];
      (void)snprintf(acUid, sizeof(acUid), "%s:%s", pstJ->acKind, pstJ->acName);
      (void)pstHooks->pfSyncNotify("acct_asset", acUid, NULL, pstHooks->pvUser);
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->i64AssetID, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int acct_asset_upsert(dm_in const bf_acct_asset_in_st *pstIn, dm_in bf_acct_asset_id_cb pfDone,
                      dm_io void *pvUser)
{
  cat_asset_upsert_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pstIn) || (NULL == pstIn->pcKind) || ('\0' == pstIn->pcKind[0]) ||
      (NULL == pstIn->pcName) || ('\0' == pstIn->pcName[0]))
  {
    return DM_INVALID;
  }
  pstJ = (cat_asset_upsert_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ReqID = pstIn->i64ID;
  bf_str_copy(pstJ->acKind, sizeof(pstJ->acKind), pstIn->pcKind);
  bf_str_copy(pstJ->acName, sizeof(pstJ->acName), pstIn->pcName);
  bf_str_copy(pstJ->acSource, sizeof(pstJ->acSource),
              ((NULL != pstIn->pcSource) && ('\0' != pstIn->pcSource[0])) ? pstIn->pcSource
                                                                          : "custom");
  bf_str_copy(pstJ->acSpecJson, sizeof(pstJ->acSpecJson),
              (NULL != pstIn->pcSpecJson) ? pstIn->pcSpecJson : "{}");
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(cat__asset_upsert_db_job, cat__asset_upsert_db_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    return iRc;
  }
  return DM_OK;
}

typedef struct cat_asset_assign_job
{
  bool_t bUnassign;
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64AssetID;
  bool_t bEnabled;
  int64 i64NowMs;
  bf_usage_op_done_cb pfDone;
  void *pvUser;
} cat_asset_assign_job_st;

static int cat__asset_assign_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  cat_asset_assign_job_st *pstJ = (cat_asset_assign_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_TRUE == pstJ->bUnassign)
  {
    iRc = dm_db_prep(
        pstDb, "DELETE FROM acct_asset_assign WHERE proj_id=?1 AND bot_id=?2 AND asset_id=?3;",
        &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64BotID);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64AssetID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  else
  {
    iRc =
        dm_db_prep(pstDb,
                   "INSERT INTO acct_asset_assign(proj_id, bot_id, asset_id, enabled, updated_ms) "
                   "VALUES(?1, ?2, ?3, ?4, ?5) "
                   "ON CONFLICT(proj_id, bot_id, asset_id) DO UPDATE SET "
                   "enabled=excluded.enabled, updated_ms=excluded.updated_ms;",
                   &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64BotID);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64AssetID);
      (void)dm_db_bind_int(pstStmt, 4, (DM_TRUE == pstJ->bEnabled) ? 1 : 0);
      (void)dm_db_bind_int64(pstStmt, 5, pstJ->i64NowMs);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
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

static void cat__asset_assign_db_done(dm_in int iRc, dm_io void *pvUser)
{
  cat_asset_assign_job_st *pstJ = (cat_asset_assign_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    cat__mcp_cache_assign(pstJ->i64ProjID, pstJ->i64BotID, pstJ->i64AssetID, pstJ->bUnassign,
                          pstJ->bEnabled);
    cat__notify_mcp_assign_changed(pstJ->i64ProjID, pstJ->i64BotID, pstJ->i64AssetID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int acct_asset_assign(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in int64 i64AssetID,
                      dm_in bool_t bEnabled, dm_in bf_usage_op_done_cb pfDone, dm_io void *pvUser)
{
  cat_asset_assign_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64ProjID < 0) || (i64BotID < 0) || ((0 == i64ProjID) && (i64BotID > 0)) ||
      (i64AssetID <= 0))
  {
    return DM_INVALID;
  }
  pstJ = (cat_asset_assign_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->bUnassign = DM_FALSE;
  pstJ->i64ProjID = i64ProjID;
  pstJ->i64BotID = i64BotID;
  pstJ->i64AssetID = i64AssetID;
  pstJ->bEnabled = bEnabled;
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(cat__asset_assign_db_job, cat__asset_assign_db_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    return iRc;
  }
  return DM_OK;
}

int acct_asset_unassign(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in int64 i64AssetID,
                        dm_in bf_usage_op_done_cb pfDone, dm_io void *pvUser)
{
  cat_asset_assign_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64ProjID < 0) || (i64BotID < 0) || ((0 == i64ProjID) && (i64BotID > 0)) ||
      (i64AssetID <= 0))
  {
    return DM_INVALID;
  }
  pstJ = (cat_asset_assign_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->bUnassign = DM_TRUE;
  pstJ->i64ProjID = i64ProjID;
  pstJ->i64BotID = i64BotID;
  pstJ->i64AssetID = i64AssetID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(cat__asset_assign_db_job, cat__asset_assign_db_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    return iRc;
  }
  return DM_OK;
}

typedef struct cat_asset_list_job
{
  int64 i64ProjID;
  int64 i64BotID;
  bf_acct_asset_item_st *pastItems;
  uint32 u32Count;
  bf_acct_asset_list_cb pfDone;
  void *pvUser;
} cat_asset_list_job_st;

static int cat__asset_list_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  cat_asset_list_job_st *pstJ = (cat_asset_list_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  iRc = dm_db_prep(
      pstDb, "SELECT id, kind, name, source, spec_json FROM acct_asset ORDER BY id ASC;", &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while ((pstJ->u32Count < BF_CAT_ASSET_LIST_MAX) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    bf_acct_asset_item_st *pstIt = &pstJ->pastItems[pstJ->u32Count++];
    memset(pstIt, 0, sizeof(*pstIt));
    pstIt->i64AssetID = dm_db_col_int64(pstStmt, 0);
    bf_str_copy(pstIt->acKind, sizeof(pstIt->acKind), dm_db_col_text(pstStmt, 1));
    bf_str_copy(pstIt->acName, sizeof(pstIt->acName), dm_db_col_text(pstStmt, 2));
    bf_str_copy(pstIt->acSource, sizeof(pstIt->acSource), dm_db_col_text(pstStmt, 3));
    bf_str_copy(pstIt->acSpecJson, sizeof(pstIt->acSpecJson), dm_db_col_text(pstStmt, 4));
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
  {
    bf_acct_asset_item_st *pstIt = &pstJ->pastItems[u32I];
    iRc = dm_db_prep(pstDb,
                     "SELECT proj_id, bot_id, enabled FROM acct_asset_assign WHERE asset_id=?1 "
                     "ORDER BY proj_id ASC, bot_id ASC;",
                     &pstStmt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_int64(pstStmt, 1, pstIt->i64AssetID);
    while ((pstIt->u32AssignCount < BF_ACCT_ASSET_ASSIGN_MAX) && (DM_DB_ROW == dm_db_step(pstStmt)))
    {
      int64 i64P = dm_db_col_int64(pstStmt, 0);
      int64 i64B = dm_db_col_int64(pstStmt, 1);
      bool_t bEn = (0 != dm_db_col_int(pstStmt, 2)) ? DM_TRUE : DM_FALSE;
      bf_acct_asset_assign_item_st *pstA = &pstIt->astAssigns[pstIt->u32AssignCount++];
      pstA->i64ProjID = i64P;
      pstA->i64BotID = i64B;
      pstA->bEnabled = bEn;
      if ((DM_TRUE == bEn) && ((pstJ->i64ProjID <= 0) || (pstJ->i64ProjID == i64P)) &&
          ((pstJ->i64BotID <= 0) || (0 == i64B) || (pstJ->i64BotID == i64B)))
      {
        pstIt->bAssigned = DM_TRUE;
      }
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  return DM_OK;
}

static void cat__asset_list_db_done(dm_in int iRc, dm_io void *pvUser)
{
  cat_asset_list_job_st *pstJ = (cat_asset_list_job_st *)pvUser;

  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pastItems, pstJ->u32Count, pstJ->pvUser);
  }
  if (NULL != pstJ->pastItems)
  {
    dm_free_tag(pstJ->pastItems);
  }
  dm_free_tag(pstJ);
}

int acct_asset_list(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in bf_acct_asset_list_cb pfDone,
                    dm_io void *pvUser)
{
  cat_asset_list_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (NULL == pfDone)
  {
    return DM_INVALID;
  }
  pstJ = (cat_asset_list_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->pastItems = (bf_acct_asset_item_st *)dm_calloc_tag(
      BF_CAT_ASSET_LIST_MAX, sizeof(bf_acct_asset_item_st), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->pastItems)
  {
    dm_free_tag(pstJ);
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  pstJ->i64BotID = i64BotID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(cat__asset_list_db_job, cat__asset_list_db_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ->pastItems);
    dm_free_tag(pstJ);
    return iRc;
  }
  return DM_OK;
}

typedef struct cat_asset_del_job
{
  int64 i64AssetID;
  char acUid[168];
  bf_usage_op_done_cb pfDone;
  void *pvUser;
} cat_asset_del_job_st;

static int cat__asset_del_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  cat_asset_del_job_st *pstJ = (cat_asset_del_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  usage_sync__asset_uid_by_id_db(pstDb, pstJ->i64AssetID, pstJ->acUid, sizeof(pstJ->acUid));
  iRc = dm_db_prep(pstDb, "DELETE FROM acct_asset WHERE id=?1;", &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64AssetID);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    if ((DM_OK == iRc) && (0 == dm_db_changes(pstDb)))
    {
      iRc = BF_ACCT_E_ASSET_NOT_FOUND;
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

static void cat__asset_del_db_done(dm_in int iRc, dm_io void *pvUser)
{
  cat_asset_del_job_st *pstJ = (cat_asset_del_job_st *)pvUser;
  const bf_svc_usage_hooks_st *pstHooks = usage__hooks_get();

  if ((DM_OK == iRc) && (NULL != pstHooks->pfSyncNotify))
  {
    char acFb[64];
    const char *pcU = ('\0' != pstJ->acUid[0]) ? pstJ->acUid : acFb;
    if ('\0' == pstJ->acUid[0])
    {
      (void)snprintf(acFb, sizeof(acFb), "asset:%lld", (long long)pstJ->i64AssetID);
    }
    (void)pstHooks->pfSyncNotify("acct_asset", pcU, "{\"deleted\":true}", pstHooks->pvUser);
  }
  if (DM_OK == iRc)
  {
    cat__skills_cache_delete(pstJ->i64AssetID);
    cat__mcp_cache_delete(pstJ->i64AssetID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int acct_asset_delete(dm_in int64 i64AssetID, dm_in bf_usage_op_done_cb pfDone, dm_io void *pvUser)
{
  cat_asset_del_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64AssetID <= 0)
  {
    return DM_INVALID;
  }
  pstJ = (cat_asset_del_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64AssetID = i64AssetID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(cat__asset_del_db_job, cat__asset_del_db_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    return iRc;
  }
  return DM_OK;
}
