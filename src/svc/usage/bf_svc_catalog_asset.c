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
#include <dm/json.h>
#include <dm/mem.h>

#include <ctype.h>
#include <stdio.h>
#include <string.h>

/* ======================== T4-ISS-07: MCP 明文密钥静态拦截 ======================== */

static bool_t cat__ascii_icontains(dm_in const char *pcHay, dm_in const char *pcNeedle)
{
  size_t uNLen = 0u;
  const char *pcP = NULL;

  if ((NULL == pcHay) || (NULL == pcNeedle) || ('\0' == pcNeedle[0]))
  {
    return DM_FALSE;
  }
  uNLen = strlen(pcNeedle);
  for (pcP = pcHay; '\0' != *pcP; pcP++)
  {
    size_t uI = 0u;
    while ((uI < uNLen) && ('\0' != pcP[uI]) &&
           (tolower((unsigned char)pcP[uI]) == tolower((unsigned char)pcNeedle[uI])))
    {
      uI++;
    }
    if (uI == uNLen)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t cat__key_is_secret_like(dm_in const char *pcKey)
{
  static const char *const s_apcSecretKeys[] = {"token", "secret", "key",    "password",  "passwd",
                                                "auth",  "cookie", "bearer", "credential"};
  size_t uI = 0u;

  if ((NULL == pcKey) || ('\0' == pcKey[0]))
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < (sizeof(s_apcSecretKeys) / sizeof(s_apcSecretKeys[0])); uI++)
  {
    if (DM_TRUE == cat__ascii_icontains(pcKey, s_apcSecretKeys[uI]))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t cat__str_is_vault_placeholder(dm_in const char *pcVal)
{
  if (NULL == pcVal)
  {
    return DM_TRUE;
  }
  while ((' ' == *pcVal) || ('\t' == *pcVal) || ('\r' == *pcVal) || ('\n' == *pcVal))
  {
    pcVal++;
  }
  if ('\0' == *pcVal)
  {
    return DM_TRUE;
  }
  if ((0 == strncmp(pcVal, "$vault:", 7u)) || (0 == strncmp(pcVal, "${vault:", 8u)) ||
      (0 == strncmp(pcVal, "vault_ref_id:", 13u)))
  {
    return DM_TRUE;
  }
  if ((DM_TRUE == cat__ascii_icontains(pcVal, "$vault:")) ||
      (DM_TRUE == cat__ascii_icontains(pcVal, "${vault:")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t cat__obj_has_plaintext_secret(dm_in const dm_json_val_t *pstObj)
{
  dm_json_obj_iter_st stIt;
  const char *pcKey = NULL;
  size_t uKeyLen = 0u;
  const dm_json_val_t *pstVal = NULL;

  if ((NULL == pstObj) || (DM_JSON_OBJ != dm_json_val_type(pstObj)))
  {
    return DM_FALSE;
  }
  dm_json_obj_iter_init(pstObj, &stIt);
  while (DM_TRUE == dm_json_obj_iter_next(&stIt, &pcKey, &uKeyLen, &pstVal))
  {
    dm_json_type_et eType = dm_json_val_type(pstVal);
    bool_t bSecretKey = cat__key_is_secret_like(pcKey);
    (void)uKeyLen;
    if (DM_JSON_STR == eType)
    {
      const char *pcVal = dm_json_val_str(pstVal, NULL);
      if ((DM_TRUE == bSecretKey) && (DM_FALSE == cat__str_is_vault_placeholder(pcVal)))
      {
        return DM_TRUE;
      }
      if ((NULL != pcVal) &&
          ((0 == strncmp(pcVal, "Bearer ", 7u)) || (0 == strncmp(pcVal, "bearer ", 7u)) ||
           (0 == strncmp(pcVal, "Basic ", 6u))) &&
          (DM_FALSE == cat__str_is_vault_placeholder(pcVal)))
      {
        return DM_TRUE;
      }
    }
    else if (DM_JSON_OBJ == eType)
    {
      if (DM_TRUE == bSecretKey)
      {
        const char *pcRef = dm_json_str(pstVal, "/vault_ref_id", "");
        if (('\0' == pcRef[0]) || (NULL != dm_json_obj_get(pstVal, "value")))
        {
          return DM_TRUE;
        }
      }
    }
    else if ((DM_TRUE == bSecretKey) && (DM_JSON_NULL != eType))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bool_t bf_mcp_spec_has_plaintext_secret(dm_in const char *pcSpecJson)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  bool_t bHas = DM_FALSE;
  int iErr = DM_OK;

  if ((NULL == pcSpecJson) || ('\0' == pcSpecJson[0]))
  {
    return DM_FALSE;
  }
  pstDoc = dm_json_read(pcSpecJson, strlen(pcSpecJson), 16384u, &iErr);
  if (NULL == pstDoc)
  {
    return DM_FALSE;
  }
  pstR = dm_json_doc_root(pstDoc);
  if ((DM_TRUE == cat__obj_has_plaintext_secret(dm_json_obj_get(pstR, "env"))) ||
      (DM_TRUE == cat__obj_has_plaintext_secret(dm_json_obj_get(pstR, "headers"))))
  {
    bHas = DM_TRUE;
  }
  dm_json_doc_free(pstDoc);
  return bHas;
}

/* ======================== 资产管理（acct_asset + acct_asset_assign） ======================== */

typedef struct cat_asset_upsert_job
{
  uint32 u32Epoch;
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

static bool_t cat__is_generic_runner(dm_in const char *pcCmd)
{
  static const char *const s_apcRunners[] = {"uvx", "npx", "node", "python", "python3",    "deno",
                                             "bun", "sh",  "bash", "cmd",    "powershell", "pwsh"};
  size_t uI = 0u;
  if ((NULL == pcCmd) || ('\0' == pcCmd[0]))
    return DM_TRUE;
  for (uI = 0u; uI < (sizeof(s_apcRunners) / sizeof(s_apcRunners[0])); uI++)
  {
    if (0 == strcmp(pcCmd, s_apcRunners[uI]))
      return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t cat__mcp_spec_key(dm_in const char *pcSpecJson, dm_out char *pcOut, dm_in size_t uCap)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  const char *pcUrl = NULL, *pcCmd = NULL;
  size_t uPos = 0u;
  uint32 uI = 0u, uArgCnt = 0u;
  int iErr = DM_OK;

  if ((NULL == pcOut) || (0u == uCap))
    return DM_FALSE;
  pcOut[0] = '\0';
  if ((NULL == pcSpecJson) || ('\0' == pcSpecJson[0]))
    return DM_FALSE;
  pstDoc = dm_json_read(pcSpecJson, strlen(pcSpecJson), 16384u, &iErr);
  if (NULL == pstDoc)
    return DM_FALSE;
  pstR = dm_json_doc_root(pstDoc);
  pcUrl = dm_json_str(pstR, "/url", dm_json_str(pstR, "/serverUrl", ""));
  pcCmd = dm_json_str(pstR, "/command", "");
  if ('\0' != pcUrl[0])
  {
    (void)snprintf(pcOut, uCap, "url|%s", pcUrl);
  }
  else if ('\0' != pcCmd[0])
  {
    int iN = snprintf(pcOut, uCap, "cmd|%s", pcCmd);
    uPos = ((iN > 0) && ((size_t)iN < uCap)) ? (size_t)iN : (uCap - 1u);
    for (uI = 0u; (uI < 12u) && (uPos + 2u < uCap); uI++)
    {
      char acPtr[24];
      const char *pcA = NULL;
      (void)snprintf(acPtr, sizeof(acPtr), "/args/%u", (unsigned)uI);
      if (NULL == (pcA = dm_json_str(pstR, acPtr, NULL)))
        break;
      uArgCnt++;
      iN = snprintf(pcOut + uPos, uCap - uPos, "\x1f%s", pcA);
      if (iN <= 0)
        break;
      uPos += ((size_t)iN < (uCap - uPos)) ? (size_t)iN : (uCap - uPos - 1u);
    }
    if ((0u == uArgCnt) && (DM_TRUE == cat__is_generic_runner(pcCmd)))
      pcOut[0] = '\0';
  }
  dm_json_doc_free(pstDoc);
  return ('\0' != pcOut[0]) ? DM_TRUE : DM_FALSE;
}

static int64 cat__asset_find_dup_db_job(dm_in dm_db_st *pstDb, dm_in const char *pcKind,
                                        dm_in const char *pcName, dm_in const char *pcSpecJson,
                                        dm_out char *pcCanonName, dm_in size_t uNameCap)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64Found = 0;

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT id, name FROM acct_asset "
                          "WHERE kind=?1 AND LOWER(name)=LOWER(?2) ORDER BY id ASC LIMIT 1;",
                          &pstStmt))
  {
    (void)dm_db_bind_text(pstStmt, 1, pcKind, -1);
    (void)dm_db_bind_text(pstStmt, 2, pcName, -1);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      i64Found = dm_db_col_int64(pstStmt, 0);
      if ((NULL != pcCanonName) && (uNameCap > 0u))
        bf_str_copy(pcCanonName, uNameCap, dm_db_col_text(pstStmt, 1));
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if ((i64Found > 0) || (0 != strcmp(pcKind, "mcp")))
    return i64Found;

  {
    char acWantKey[512], acRowKey[512];
    if (DM_FALSE == cat__mcp_spec_key(pcSpecJson, acWantKey, sizeof(acWantKey)))
      return 0;
    if (DM_OK == dm_db_prep(pstDb,
                            "SELECT id, name, spec_json FROM acct_asset "
                            "WHERE kind='mcp' ORDER BY id ASC;",
                            &pstStmt))
    {
      while (DM_DB_ROW == dm_db_step(pstStmt))
      {
        const char *pcRowSpec = dm_db_col_text(pstStmt, 2);
        if ((DM_TRUE == cat__mcp_spec_key(pcRowSpec, acRowKey, sizeof(acRowKey))) &&
            (0 == strcmp(acWantKey, acRowKey)))
        {
          i64Found = dm_db_col_int64(pstStmt, 0);
          if ((NULL != pcCanonName) && (uNameCap > 0u))
            bf_str_copy(pcCanonName, uNameCap, dm_db_col_text(pstStmt, 1));
          break;
        }
      }
      dm_db_finalize(pstStmt);
    }
  }
  return i64Found;
}

static int cat__asset_upsert_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  cat_asset_upsert_job_st *pstJ = (cat_asset_upsert_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  bool_t bUpdatedById = DM_FALSE;
  int64 i64TargetID = pstJ->i64ReqID;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (i64TargetID <= 0)
  {
    char acCanon[sizeof(pstJ->acName)];
    int64 i64DupID = 0;
    acCanon[0] = '\0';
    i64DupID = cat__asset_find_dup_db_job(pstDb, pstJ->acKind, pstJ->acName, pstJ->acSpecJson,
                                          acCanon, sizeof(acCanon));
    if (i64DupID > 0)
    {
      i64TargetID = i64DupID;
      if ('\0' != acCanon[0])
        bf_str_copy(pstJ->acName, sizeof(pstJ->acName), acCanon);
    }
  }
  if (i64TargetID > 0)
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
      (void)dm_db_bind_int64(pstStmt, 6, i64TargetID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
      if ((DM_OK == iRc) && (dm_db_changes(pstDb) > 0))
      {
        pstJ->i64AssetID = i64TargetID;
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
  bool_t bCurrent = ((pstJ->u32Epoch == usage__epoch_get()) && (DM_TRUE == usage__is_inited()))
                        ? DM_TRUE
                        : DM_FALSE;

  if ((DM_TRUE == bCurrent) && (DM_OK == iRc))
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
    pstJ->pfDone((DM_TRUE == bCurrent) ? iRc : BF_ACCT_E_SWITCHING,
                 (DM_TRUE == bCurrent) ? pstJ->i64AssetID : 0, pstJ->pvUser);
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
  if ((0 == strcmp(pstIn->pcKind, "mcp")) &&
      (DM_TRUE == bf_mcp_spec_has_plaintext_secret(pstIn->pcSpecJson)))
  {
    return DM_INVALID;
  }
  pstJ = (cat_asset_upsert_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->u32Epoch = usage__epoch_get();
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
  uint32 u32Epoch;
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
  bool_t bCurrent = ((pstJ->u32Epoch == usage__epoch_get()) && (DM_TRUE == usage__is_inited()))
                        ? DM_TRUE
                        : DM_FALSE;

  if ((DM_TRUE == bCurrent) && (DM_OK == iRc))
  {
    cat__mcp_cache_assign(pstJ->i64ProjID, pstJ->i64BotID, pstJ->i64AssetID, pstJ->bUnassign,
                          pstJ->bEnabled);
    cat__notify_mcp_assign_changed(pstJ->i64ProjID, pstJ->i64BotID, pstJ->i64AssetID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone((DM_TRUE == bCurrent) ? iRc : BF_ACCT_E_SWITCHING, pstJ->pvUser);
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
  pstJ->u32Epoch = usage__epoch_get();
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
  pstJ->u32Epoch = usage__epoch_get();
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
  uint32 u32Epoch;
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
  bool_t bCurrent = ((pstJ->u32Epoch == usage__epoch_get()) && (DM_TRUE == usage__is_inited()))
                        ? DM_TRUE
                        : DM_FALSE;

  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone((DM_TRUE == bCurrent) ? iRc : BF_ACCT_E_SWITCHING,
                 (DM_TRUE == bCurrent) ? pstJ->pastItems : NULL,
                 (DM_TRUE == bCurrent) ? pstJ->u32Count : 0u, pstJ->pvUser);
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
  pstJ->u32Epoch = usage__epoch_get();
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
  uint32 u32Epoch;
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
  bool_t bCurrent = ((pstJ->u32Epoch == usage__epoch_get()) && (DM_TRUE == usage__is_inited()))
                        ? DM_TRUE
                        : DM_FALSE;

  if ((DM_TRUE == bCurrent) && (DM_OK == iRc) && (NULL != pstHooks->pfSyncNotify))
  {
    char acFb[64];
    const char *pcU = ('\0' != pstJ->acUid[0]) ? pstJ->acUid : acFb;
    if ('\0' == pstJ->acUid[0])
    {
      (void)snprintf(acFb, sizeof(acFb), "asset:%lld", (long long)pstJ->i64AssetID);
    }
    (void)pstHooks->pfSyncNotify("acct_asset", pcU, "{\"deleted\":true}", pstHooks->pvUser);
  }
  if ((DM_TRUE == bCurrent) && (DM_OK == iRc))
  {
    cat__skills_cache_delete(pstJ->i64AssetID);
    cat__mcp_cache_delete(pstJ->i64AssetID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone((DM_TRUE == bCurrent) ? iRc : BF_ACCT_E_SWITCHING, pstJ->pvUser);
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
  pstJ->u32Epoch = usage__epoch_get();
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
