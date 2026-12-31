/**
 ******************************************************************************
 * @file    bf_svc_catalog_assets.c
 * @brief   M6 账号资产内存缓存（mcp / skill / prompt）与按项目/Bot 分配过滤。
 *          从 bf_svc_catalog_models.c 拆分迁出，统一消费 acct_asset_assign 关系表。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.catalog.assets"

#include "bf_svc_usage_priv.h"

#include <dm.h>
#include <dm/db.h>
#include <string.h>

#define BF_CAT_ASSET_CACHE_MAX 128u

extern bool_t cat__mcp_spec_is_enabled(dm_in const char *pcSpecJson);

static bf_acct_asset_item_st g_astAssetCache[BF_CAT_ASSET_CACHE_MAX];
static uint32 g_u32AssetCacheCnt = 0u;

static bool_t cat_assets__kind_tracked(dm_in const char *pcKind)
{
  if (NULL == pcKind)
  {
    return DM_FALSE;
  }
  return ((0 == strcmp(pcKind, "mcp")) || (0 == strcmp(pcKind, "skill")) ||
          (0 == strcmp(pcKind, "prompt")))
             ? DM_TRUE
             : DM_FALSE;
}

static void cat_assets__reset_kind(dm_in const char *pcKindA, dm_in const char *pcKindB)
{
  uint32 u32I = 0u;
  uint32 u32Write = 0u;

  for (u32I = 0u; u32I < g_u32AssetCacheCnt; u32I++)
  {
    bool_t bDrop = DM_FALSE;
    if ((NULL != pcKindA) && (0 == strcmp(g_astAssetCache[u32I].acKind, pcKindA)))
    {
      bDrop = DM_TRUE;
    }
    if ((NULL != pcKindB) && (0 == strcmp(g_astAssetCache[u32I].acKind, pcKindB)))
    {
      bDrop = DM_TRUE;
    }
    if (DM_FALSE == bDrop)
    {
      if (u32Write != u32I)
      {
        g_astAssetCache[u32Write] = g_astAssetCache[u32I];
      }
      u32Write++;
    }
  }
  if (u32Write < g_u32AssetCacheCnt)
  {
    memset(&g_astAssetCache[u32Write], 0,
           (g_u32AssetCacheCnt - u32Write) * sizeof(bf_acct_asset_item_st));
  }
  g_u32AssetCacheCnt = u32Write;
}

static void cat_assets__delete_by_id(dm_in int64 i64ID)
{
  uint32 u32I = 0u;

  if (i64ID <= 0)
  {
    return;
  }
  for (u32I = 0u; u32I < g_u32AssetCacheCnt; u32I++)
  {
    if (g_astAssetCache[u32I].i64AssetID != i64ID)
    {
      continue;
    }
    if ((u32I + 1u) < g_u32AssetCacheCnt)
    {
      memmove(&g_astAssetCache[u32I], &g_astAssetCache[u32I + 1u],
              (g_u32AssetCacheCnt - u32I - 1u) * sizeof(bf_acct_asset_item_st));
    }
    g_u32AssetCacheCnt--;
    memset(&g_astAssetCache[g_u32AssetCacheCnt], 0, sizeof(bf_acct_asset_item_st));
    return;
  }
}

static void cat_assets__load_assigns_db(dm_in dm_db_st *pstDb, dm_in int64 i64AssetID)
{
  dm_stmt_st *pstAs = NULL;

  if ((NULL == pstDb) || (i64AssetID <= 0))
  {
    return;
  }
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT proj_id, bot_id, enabled FROM acct_asset_assign "
                          "WHERE asset_id=?1 ORDER BY proj_id ASC, bot_id ASC;",
                          &pstAs))
  {
    return;
  }
  (void)dm_db_bind_int64(pstAs, 1, i64AssetID);
  while (DM_DB_ROW == dm_db_step(pstAs))
  {
    cat__mcp_cache_assign(dm_db_col_int64(pstAs, 0), dm_db_col_int64(pstAs, 1), i64AssetID,
                          DM_FALSE, (0 != dm_db_col_int(pstAs, 2)) ? DM_TRUE : DM_FALSE);
  }
  dm_db_finalize(pstAs);
}

static int cat_assets__load_sql_db(dm_in void *pvDb, dm_in const char *pcSql)
{
  dm_db_st *pstDb = (dm_db_st *)pvDb;
  dm_stmt_st *pstStmt = NULL;
  int64 ai64Loaded[BF_CAT_ASSET_CACHE_MAX];
  uint32 u32LoadedCnt = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if (NULL == pstDb)
  {
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb, pcSql, &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while (DM_DB_ROW == dm_db_step(pstStmt))
  {
    int64 i64ID = dm_db_col_int64(pstStmt, 0);
    cat__asset_cache_upsert(i64ID, dm_db_col_text(pstStmt, 1), dm_db_col_text(pstStmt, 2),
                            dm_db_col_text(pstStmt, 3), dm_db_col_text(pstStmt, 4));
    if (u32LoadedCnt < BF_CAT_ASSET_CACHE_MAX)
    {
      ai64Loaded[u32LoadedCnt++] = i64ID;
    }
  }
  dm_db_finalize(pstStmt);

  for (u32I = 0u; u32I < u32LoadedCnt; u32I++)
  {
    cat_assets__load_assigns_db(pstDb, ai64Loaded[u32I]);
  }
  return DM_OK;
}

void cat__asset_cache_upsert(dm_in int64 i64ID, dm_in const char *pcKind, dm_in const char *pcName,
                             dm_in const char *pcSource, dm_in const char *pcSpecJson)
{
  uint32 u32I = 0u;
  bf_acct_asset_item_st *pstDst = NULL;

  if ((DM_FALSE == cat_assets__kind_tracked(pcKind)) || (NULL == pcName) || ('\0' == pcName[0]))
  {
    return;
  }
  for (u32I = 0u; u32I < g_u32AssetCacheCnt; u32I++)
  {
    bool_t bSameId =
        ((i64ID > 0) && (g_astAssetCache[u32I].i64AssetID == i64ID)) ? DM_TRUE : DM_FALSE;
    bool_t bSameKey = ((0 == strcmp(g_astAssetCache[u32I].acKind, pcKind)) &&
                       (0 == strcmp(g_astAssetCache[u32I].acName, pcName)))
                          ? DM_TRUE
                          : DM_FALSE;
    if ((DM_TRUE == bSameId) || (DM_TRUE == bSameKey))
    {
      pstDst = &g_astAssetCache[u32I];
      break;
    }
  }
  if (NULL == pstDst)
  {
    if (g_u32AssetCacheCnt >= BF_CAT_ASSET_CACHE_MAX)
    {
      return;
    }
    pstDst = &g_astAssetCache[g_u32AssetCacheCnt++];
    memset(pstDst, 0, sizeof(*pstDst));
  }
  pstDst->i64AssetID = i64ID;
  bf_str_copy(pstDst->acKind, sizeof(pstDst->acKind), pcKind);
  bf_str_copy(pstDst->acName, sizeof(pstDst->acName), pcName);
  bf_str_copy(pstDst->acSource, sizeof(pstDst->acSource), (NULL != pcSource) ? pcSource : "custom");
  bf_str_copy(pstDst->acSpecJson, sizeof(pstDst->acSpecJson),
              (NULL != pcSpecJson) ? pcSpecJson : "{}");
}

void cat__skills_cache_reset(void)
{
  cat_assets__reset_kind("skill", "prompt");
}

void cat__skills_cache_delete(dm_in int64 i64ID)
{
  cat_assets__delete_by_id(i64ID);
}

int cat__skills_cache_load_db(dm_in void *pvDb)
{
  return cat_assets__load_sql_db(pvDb, "SELECT id, kind, name, source, spec_json FROM acct_asset "
                                       "WHERE kind IN ('skill','prompt') ORDER BY id ASC;");
}

uint32 catalog_skills_cache_list(dm_out bf_acct_asset_item_st *pastOut, dm_in uint32 u32Cap)
{
  uint32 u32I = 0u;
  uint32 u32Out = 0u;

  if ((NULL == pastOut) || (0u == u32Cap))
  {
    return 0u;
  }
  for (u32I = 0u; (u32I < g_u32AssetCacheCnt) && (u32Out < u32Cap); u32I++)
  {
    if (0 == strcmp(g_astAssetCache[u32I].acKind, "skill"))
    {
      pastOut[u32Out++] = g_astAssetCache[u32I];
    }
  }
  return u32Out;
}

void cat__mcp_cache_reset(void)
{
  cat_assets__reset_kind("mcp", NULL);
}

void cat__mcp_cache_delete(dm_in int64 i64ID)
{
  cat_assets__delete_by_id(i64ID);
}

void cat__mcp_cache_assign(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in int64 i64AssetID,
                           dm_in bool_t bUnassign, dm_in bool_t bEnabled)
{
  uint32 u32I = 0u;
  uint32 u32J = 0u;
  bf_acct_asset_item_st *pstIt = NULL;

  for (u32I = 0u; u32I < g_u32AssetCacheCnt; u32I++)
  {
    if (g_astAssetCache[u32I].i64AssetID == i64AssetID)
    {
      pstIt = &g_astAssetCache[u32I];
      break;
    }
  }
  if (NULL == pstIt)
  {
    return;
  }
  for (u32J = 0u; u32J < pstIt->u32AssignCount; u32J++)
  {
    if ((pstIt->astAssigns[u32J].i64ProjID != i64ProjID) ||
        (pstIt->astAssigns[u32J].i64BotID != i64BotID))
    {
      continue;
    }
    if (DM_TRUE == bUnassign)
    {
      if ((u32J + 1u) < pstIt->u32AssignCount)
      {
        memmove(&pstIt->astAssigns[u32J], &pstIt->astAssigns[u32J + 1u],
                (pstIt->u32AssignCount - u32J - 1u) * sizeof(bf_acct_asset_assign_item_st));
      }
      pstIt->u32AssignCount--;
    }
    else
    {
      pstIt->astAssigns[u32J].bEnabled = bEnabled;
    }
    return;
  }
  if ((DM_FALSE == bUnassign) && (pstIt->u32AssignCount < BF_ACCT_ASSET_ASSIGN_MAX))
  {
    bf_acct_asset_assign_item_st *pstA = &pstIt->astAssigns[pstIt->u32AssignCount++];
    pstA->i64ProjID = i64ProjID;
    pstA->i64BotID = i64BotID;
    pstA->bEnabled = bEnabled;
  }
}

int cat__mcp_cache_load_db(dm_in void *pvDb)
{
  return cat_assets__load_sql_db(pvDb, "SELECT id, kind, name, source, spec_json FROM acct_asset "
                                       "WHERE kind='mcp' ORDER BY id ASC;");
}

static bool_t cat_assets__matches_bot(dm_in const bf_acct_asset_item_st *pstIt,
                                      dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                      dm_in const char *pcKind)
{
  uint32 u32J = 0u;
  int iBestScore = 0;
  bool_t bBestEnabled = DM_FALSE;

  if ((NULL != pcKind) && ('\0' != pcKind[0]) && (0 != strcmp(pstIt->acKind, pcKind)))
  {
    return DM_FALSE;
  }
  if (DM_FALSE == cat__mcp_spec_is_enabled(pstIt->acSpecJson))
  {
    return DM_FALSE;
  }
  if (0u == pstIt->u32AssignCount)
  {
    return DM_TRUE;
  }
  for (u32J = 0u; u32J < pstIt->u32AssignCount; u32J++)
  {
    const bf_acct_asset_assign_item_st *pstA = &pstIt->astAssigns[u32J];
    int iScore = 0;
    if ((pstA->i64ProjID > 0) && (pstA->i64ProjID != i64ProjID))
    {
      continue;
    }
    if ((pstA->i64BotID > 0) && (pstA->i64BotID != i64BotID))
    {
      continue;
    }
    iScore = 1 + ((pstA->i64ProjID > 0) ? 2 : 0) + ((pstA->i64BotID > 0) ? 4 : 0);
    if (iScore >= iBestScore)
    {
      iBestScore = iScore;
      bBestEnabled = pstA->bEnabled;
    }
  }
  return (iBestScore > 0) ? bBestEnabled : DM_FALSE;
}

uint32 catalog_assets_for_bot(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in const char *pcKind,
                              dm_out bf_acct_asset_item_st *pastOut, dm_in uint32 u32Cap)
{
  uint32 u32I = 0u;
  uint32 u32Out = 0u;

  if ((NULL == pastOut) || (0u == u32Cap) || (i64ProjID < 0) || (i64BotID < 0))
  {
    return 0u;
  }
  for (u32I = 0u; (u32I < g_u32AssetCacheCnt) && (u32Out < u32Cap); u32I++)
  {
    if (DM_TRUE == cat_assets__matches_bot(&g_astAssetCache[u32I], i64ProjID, i64BotID, pcKind))
    {
      pastOut[u32Out++] = g_astAssetCache[u32I];
    }
  }
  return u32Out;
}

uint32 catalog_mcp_assets_for_bot(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                  dm_out bf_acct_asset_item_st *pastOut, dm_in uint32 u32Cap)
{
  return catalog_assets_for_bot(i64ProjID, i64BotID, "mcp", pastOut, u32Cap);
}

bool_t catalog_mcp_asset_find_by_name(dm_in const char *pcName,
                                      dm_out bf_acct_asset_item_st *pstOut)
{
  uint32 u32I = 0u;

  if ((NULL == pcName) || ('\0' == pcName[0]))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < g_u32AssetCacheCnt; u32I++)
  {
    if ((0 == strcmp(g_astAssetCache[u32I].acKind, "mcp")) &&
        (0 == strcmp(g_astAssetCache[u32I].acName, pcName)))
    {
      if (DM_FALSE == cat__mcp_spec_is_enabled(g_astAssetCache[u32I].acSpecJson))
      {
        return DM_FALSE;
      }
      if (NULL != pstOut)
      {
        *pstOut = g_astAssetCache[u32I];
      }
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

int catalog_legacy_providers_snapshot_db(dm_in dm_db_st *pstDb,
                                         dm_out bf_acct_provider_item_st *pastOut,
                                         dm_in uint32 u32Cap, dm_out uint32 *pu32Cnt)
{
  dm_stmt_st *pstChk = NULL;
  dm_stmt_st *pstStmt = NULL;
  bool_t bHasTable = DM_FALSE;
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;

  if (NULL != pu32Cnt)
  {
    *pu32Cnt = 0u;
  }
  if ((NULL == pstDb) || (NULL == pastOut) || (0u == u32Cap) || (NULL == pu32Cnt))
  {
    return DM_INVALID;
  }

  iRc = dm_db_prep(
      pstDb, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='acct_provider';", &pstChk);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  bHasTable = (DM_DB_ROW == dm_db_step(pstChk)) ? DM_TRUE : DM_FALSE;
  dm_db_finalize(pstChk);
  if (DM_FALSE == bHasTable)
  {
    return DM_OK;
  }

  iRc = dm_db_prep(pstDb,
                   "SELECT id, vendor, name, auth_kind, base_url, default_model, secret_ref, "
                   "extra_json, is_active, updated_ms FROM acct_provider "
                   "WHERE TRIM(base_url) != '' AND TRIM(secret_ref) != '' ORDER BY id ASC;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while ((DM_DB_ROW == dm_db_step(pstStmt)) && (u32Cnt < u32Cap))
  {
    bf_acct_provider_item_st *pstIt = &pastOut[u32Cnt++];
    memset(pstIt, 0, sizeof(*pstIt));
    pstIt->i64ProviderID = dm_db_col_int64(pstStmt, 0);
    bf_str_copy(pstIt->acVendor, sizeof(pstIt->acVendor), dm_db_col_text(pstStmt, 1));
    bf_str_copy(pstIt->acName, sizeof(pstIt->acName), dm_db_col_text(pstStmt, 2));
    bf_str_copy(pstIt->acAuthKind, sizeof(pstIt->acAuthKind), dm_db_col_text(pstStmt, 3));
    bf_str_copy(pstIt->acBaseUrl, sizeof(pstIt->acBaseUrl), dm_db_col_text(pstStmt, 4));
    bf_str_copy(pstIt->acDefaultModel, sizeof(pstIt->acDefaultModel), dm_db_col_text(pstStmt, 5));
    bf_str_copy(pstIt->acSecretRef, sizeof(pstIt->acSecretRef), dm_db_col_text(pstStmt, 6));
    bf_str_copy(pstIt->acExtraJson, sizeof(pstIt->acExtraJson), dm_db_col_text(pstStmt, 7));
    pstIt->bIsActive = (0 != dm_db_col_int(pstStmt, 8)) ? DM_TRUE : DM_FALSE;
    pstIt->i64UpdatedMs = dm_db_col_int64(pstStmt, 9);
  }
  dm_db_finalize(pstStmt);
  *pu32Cnt = u32Cnt;
  return DM_OK;
}
