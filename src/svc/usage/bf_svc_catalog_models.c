/**
 ******************************************************************************
 * @file    bf_svc_catalog_models.c
 * @brief   M6 运行时 ACP 动态模型缓存（BF-P3-053；严禁以静态过期列表冒充实时模型）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.catalog.models"

#include "bf_svc_catalog_priv.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_CAT_RT_VENDOR_CAP 16u
_Static_assert(BF_CAT_RT_VENDOR_CAP >= BF_VENDOR_COUNT,
               "BF_CAT_RT_VENDOR_CAP must be >= BF_VENDOR_COUNT");

typedef struct bf_cat_rt_vendor
{
  bool_t bUsed;
  bool_t bLive;
  char acVendor[32];
  char acDefaultModel[128];
  uint32 u32Count;
  bf_cat_runtime_model_st astModels[BF_CAT_RUNTIME_MODELS_MAX];
  bool_t bHasThoughts;
  bf_cat_runtime_thoughts_st stThoughts;
  uint64 u64UpdatedMonoMs;
  int64 i64UpdatedWallMs;
  char acFingerprint[192];
  uint64 u64LastForceMonoMs;
  uint64 u64PathGen;
  bool_t bProbeInFlight;
} bf_cat_rt_vendor_st;

static bf_cat_rt_vendor_st g_astRtVendors[BF_CAT_RT_VENDOR_CAP];
static uint64 g_u64CatModelTtlMs = BF_CAT_MODEL_TTL_MS;
static uint64 g_u64CatForceCooldownMs = BF_CAT_FORCE_COOLDOWN_MS;
static uint64 g_u64CatGlobalPathGen = 1ULL;

extern void cat__hidden_models_reset(void);
extern int cat__hidden_models_load_db(dm_in void *pvDb);

typedef struct bf_cat_cli_override_slot
{
  bool_t bUsed;
  char acVendor[32];
  char acPath[512];
} bf_cat_cli_override_slot_st;

static bf_cat_cli_override_slot_st g_astCliOverrides[BF_VENDOR_COUNT];
static dm_once_t g_stCliOverrideOnce = DM_ONCE_INIT;
static dm_mutex_t g_stCliOverrideLock;

static void cat__cli_override_lock_init(void)
{
  (void)dm_mutex_init(&g_stCliOverrideLock);
}

static void cat__cli_override_lock(void)
{
  dm_once(&g_stCliOverrideOnce, cat__cli_override_lock_init);
  dm_mutex_lock(&g_stCliOverrideLock);
}

static void cat__cli_override_unlock(void)
{
  dm_mutex_unlock(&g_stCliOverrideLock);
}

void cat__cli_overrides_reset(void)
{
  cat__cli_override_lock();
  memset(g_astCliOverrides, 0, sizeof(g_astCliOverrides));
  cat__cli_override_unlock();
  cat__hidden_models_reset();
}

static void cat__cli_override_mem_set(dm_in const char *pcVendor, dm_in const char *pcPath)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;
  if ((NULL == pcVendor) || ('\0' == pcVendor[0]))
    return;
  cat__cli_override_lock();
  for (u32I = 0u; u32I < (uint32)BF_VENDOR_COUNT; u32I++)
  {
    if (DM_TRUE == g_astCliOverrides[u32I].bUsed)
    {
      if (0 == strcmp(g_astCliOverrides[u32I].acVendor, pcVendor))
      {
        if ((NULL == pcPath) || ('\0' == pcPath[0]))
        {
          memset(&g_astCliOverrides[u32I], 0, sizeof(g_astCliOverrides[u32I]));
        }
        else
        {
          bf_str_copy(g_astCliOverrides[u32I].acPath, sizeof(g_astCliOverrides[u32I].acPath),
                      pcPath);
        }
        cat__cli_override_unlock();
        return;
      }
    }
    else if (i32Free < 0)
    {
      i32Free = (int32)u32I;
    }
  }
  if ((i32Free >= 0) && (NULL != pcPath) && ('\0' != pcPath[0]))
  {
    g_astCliOverrides[i32Free].bUsed = DM_TRUE;
    bf_str_copy(g_astCliOverrides[i32Free].acVendor, sizeof(g_astCliOverrides[i32Free].acVendor),
                pcVendor);
    bf_str_copy(g_astCliOverrides[i32Free].acPath, sizeof(g_astCliOverrides[i32Free].acPath),
                pcPath);
  }
  cat__cli_override_unlock();
}

bool_t catalog_cli_override_get(dm_in const char *pcVendor, dm_out char *pcOut, dm_in size_t uCap)
{
  uint32 u32I = 0u;
  bool_t bFound = DM_FALSE;
  if ((NULL != pcOut) && (uCap > 0u))
    pcOut[0] = '\0';
  if ((NULL == pcVendor) || ('\0' == pcVendor[0]))
    return DM_FALSE;
  cat__cli_override_lock();
  for (u32I = 0u; u32I < (uint32)BF_VENDOR_COUNT; u32I++)
  {
    if ((DM_TRUE == g_astCliOverrides[u32I].bUsed) &&
        (0 == strcmp(g_astCliOverrides[u32I].acVendor, pcVendor)) &&
        ('\0' != g_astCliOverrides[u32I].acPath[0]))
    {
      if ((NULL != pcOut) && (uCap > 0u))
      {
        bf_str_copy(pcOut, uCap, g_astCliOverrides[u32I].acPath);
      }
      bFound = DM_TRUE;
      break;
    }
  }
  cat__cli_override_unlock();
  return bFound;
}

int cat__cli_overrides_load_db(dm_in void *pvDb)
{
  dm_db_st *pstDb = (dm_db_st *)pvDb;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if (NULL == pstDb)
    return DM_OK;
  iRc = dm_db_prep(pstDb, "SELECT name, spec_json FROM acct_asset WHERE kind='cli_override';",
                   &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  while (DM_DB_ROW == dm_db_step(pstStmt))
  {
    const char *pcVendor = dm_db_col_text(pstStmt, 0);
    const char *pcSpec = dm_db_col_text(pstStmt, 1);
    if ((NULL == pcVendor) || ('\0' == pcVendor[0]) || (NULL == pcSpec) || ('\0' == pcSpec[0]))
    {
      continue;
    }
    if ('{' == pcSpec[0])
    {
      dm_json_doc_t *pstDoc = dm_json_read(pcSpec, strlen(pcSpec), 4096u, NULL);
      if (NULL != pstDoc)
      {
        const char *pcPath = dm_json_str(dm_json_doc_root(pstDoc), "/path", "");
        if ('\0' != pcPath[0])
        {
          cat__cli_override_mem_set(pcVendor, pcPath);
        }
        dm_json_doc_free(pstDoc);
      }
    }
    else
    {
      cat__cli_override_mem_set(pcVendor, pcSpec);
    }
  }
  dm_db_finalize(pstStmt);
  (void)cat__hidden_models_load_db(pvDb);
  return DM_OK;
}

bool_t cat__has_path_sep(dm_in const char *pcPath)
{
  return ((NULL != pcPath) && ((NULL != strchr(pcPath, '/')) || (NULL != strchr(pcPath, '\\'))))
             ? DM_TRUE
             : DM_FALSE;
}

bool_t catalog_cli_override_only_mode(void)
{
  char acVal[16];
  size_t uLen = sizeof(acVal);

  memset(acVal, 0, sizeof(acVal));
  if (DM_OK != dm_os_getenv("BOTFLOW_E2E_NO_VENDOR_CLI", acVal, &uLen))
  {
    return DM_FALSE;
  }
  if ((0 == strcmp(acVal, "1")) || (0 == strcmp(acVal, "true")) || (0 == strcmp(acVal, "TRUE")) ||
      (0 == strcmp(acVal, "yes")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

typedef struct cat_cli_override_batch_job
{
  uint32 u32Epoch;
  uint32 u32Count;
  bf_cat_cli_override_ent_st astEnt[BF_VENDOR_COUNT];
  int64 i64NowMs;
  bf_usage_op_done_cb pfDone;
  void *pvUser;
} cat_cli_override_batch_job_st;

static int cat__cli_override_apply_one_db(dm_in dm_db_st *pstDb, dm_in const char *pcVendor,
                                          dm_in const char *pcPath, dm_in int64 i64NowMs)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ('\0' == pcPath[0])
  {
    iRc = dm_db_prep(pstDb, "DELETE FROM acct_asset WHERE kind='cli_override' AND name=?1;",
                     &pstStmt);
    if (DM_OK != iRc)
      return iRc;
    iRc = dm_db_bind_text(pstStmt, 1, pcVendor, -1);
    if (DM_OK == iRc)
    {
      int iStep = dm_db_step(pstStmt);
      iRc = (DM_DB_DONE == iStep) ? DM_OK : ((iStep < 0) ? iStep : DM_IO);
    }
    dm_db_finalize(pstStmt);
    return iRc;
  }

  {
    dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
    dm_json_mut_val_t *pstObj = (NULL != pstDoc) ? dm_json_mut_obj(pstDoc) : NULL;
    char *pcSpec = NULL;
    size_t uSpecLen = 0u;
    if ((NULL != pstDoc) && (NULL != pstObj))
    {
      dm_json_mut_set_root(pstDoc, pstObj);
      if (DM_TRUE == dm_json_mut_obj_add_str(pstDoc, pstObj, "path", pcPath))
        pcSpec = dm_json_write(pstDoc, &uSpecLen);
    }
    if (NULL != pstDoc)
      dm_json_mut_free(pstDoc);
    if (NULL == pcSpec)
      return DM_ALLOC;

    iRc = dm_db_prep(pstDb,
                     "INSERT INTO acct_asset(kind, name, source, spec_json, updated_ms) "
                     "VALUES('cli_override', ?1, 'custom', ?2, ?3) "
                     "ON CONFLICT(kind, name) DO UPDATE SET spec_json=excluded.spec_json, "
                     "updated_ms=excluded.updated_ms;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      iRc = dm_db_bind_text(pstStmt, 1, pcVendor, -1);
      if (DM_OK == iRc)
        iRc = dm_db_bind_text(pstStmt, 2, pcSpec, (int)uSpecLen);
      if (DM_OK == iRc)
        iRc = dm_db_bind_int64(pstStmt, 3, i64NowMs);
      if (DM_OK == iRc)
      {
        int iStep = dm_db_step(pstStmt);
        iRc = (DM_DB_DONE == iStep) ? DM_OK : ((iStep < 0) ? iStep : DM_IO);
      }
      dm_db_finalize(pstStmt);
    }
    dm_json_free(pcSpec);
  }
  return iRc;
}

static int cat__cli_override_verify_one_db(dm_in dm_db_st *pstDb, dm_in const char *pcVendor,
                                           dm_in const char *pcExpectedPath)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(
      pstDb, "SELECT spec_json FROM acct_asset WHERE kind='cli_override' AND name=?1;", &pstStmt);
  int iStep = 0;

  if (DM_OK != iRc)
    return iRc;
  iRc = dm_db_bind_text(pstStmt, 1, pcVendor, -1);
  if (DM_OK != iRc)
  {
    dm_db_finalize(pstStmt);
    return iRc;
  }
  iStep = dm_db_step(pstStmt);
  if ('\0' == pcExpectedPath[0])
  {
    dm_db_finalize(pstStmt);
    return (DM_DB_DONE == iStep) ? DM_OK : DM_IO;
  }
  if (DM_DB_ROW != iStep)
  {
    dm_db_finalize(pstStmt);
    return DM_IO;
  }
  {
    const char *pcSpec = dm_db_col_text(pstStmt, 0);
    iRc = DM_IO;
    if ((NULL != pcSpec) && ('{' == pcSpec[0]))
    {
      dm_json_doc_t *pstDoc = dm_json_read(pcSpec, strlen(pcSpec), 4096u, NULL);
      if (NULL != pstDoc)
      {
        if (0 == strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/path", ""), pcExpectedPath))
          iRc = DM_OK;
        dm_json_doc_free(pstDoc);
      }
    }
  }
  dm_db_finalize(pstStmt);
  return iRc;
}

static int cat__cli_overrides_batch_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  cat_cli_override_batch_job_st *pstJ = (cat_cli_override_batch_job_st *)pvUser;
  uint32 u32I = 0u;
  int iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
    return iRc;

  for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
  {
    iRc = cat__cli_override_apply_one_db(pstDb, pstJ->astEnt[u32I].acVendor,
                                         pstJ->astEnt[u32I].acPath, pstJ->i64NowMs);
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
  }
  iRc = dm_db_commit(pstDb);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
  {
    iRc = cat__cli_override_verify_one_db(pstDb, pstJ->astEnt[u32I].acVendor,
                                          pstJ->astEnt[u32I].acPath);
    if (DM_OK != iRc)
      return iRc;
  }
  return DM_OK;
}

static void cat__cli_overrides_batch_db_done(dm_in int iRc, dm_io void *pvUser)
{
  cat_cli_override_batch_job_st *pstJ = (cat_cli_override_batch_job_st *)pvUser;
  bool_t bCurrent = ((pstJ->u32Epoch == usage__epoch_get()) && (DM_TRUE == usage__is_inited()))
                        ? DM_TRUE
                        : DM_FALSE;
  uint32 u32I = 0u;

  if ((DM_TRUE == bCurrent) && (DM_OK == iRc))
  {
    for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
    {
      cat__cli_override_mem_set(pstJ->astEnt[u32I].acVendor, pstJ->astEnt[u32I].acPath);
      catalog_refresh_bump_path_gen(pstJ->astEnt[u32I].acVendor);
      catalog_runtime_models_clear_vendor(pstJ->astEnt[u32I].acVendor);
    }
  }
  else if (DM_TRUE == bCurrent)
  {
    BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "CLI_OVERRIDE_PERSIST_FAIL", .i32Rc = iRc}), NULL);
  }
  if (NULL != pstJ->pfDone)
    pstJ->pfDone((DM_TRUE == bCurrent) ? iRc : BF_ACCT_E_SWITCHING, pstJ->pvUser);
  dm_free_tag(pstJ);
}

int catalog_cli_override_set(dm_in const char *pcVendor, dm_in const char *pcCustomPath,
                             dm_in bf_usage_op_done_cb pfDone, dm_io void *pvUser)
{
  cat_cli_override_batch_job_st *pstJ = NULL;
  const char *pcEffPath = (NULL != pcCustomPath) ? pcCustomPath : "";
  int iRc = DM_OK;

  if ((NULL == pcVendor) || (NULL == bf_cat_vendor_by_id(pcVendor)))
    return BF_CAT_E_VENDOR_UNKNOWN;
  if ((DM_TRUE == catalog_cli_override_only_mode()) && ('\0' != pcEffPath[0]) &&
      (DM_FALSE == cat__has_path_sep(pcEffPath)))
    return DM_INVALID;

  pstJ = (cat_cli_override_batch_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->u32Epoch = usage__epoch_get();
  pstJ->u32Count = 1u;
  bf_str_copy(pstJ->astEnt[0].acVendor, sizeof(pstJ->astEnt[0].acVendor), pcVendor);
  bf_str_copy(pstJ->astEnt[0].acPath, sizeof(pstJ->astEnt[0].acPath), pcEffPath);
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(cat__cli_overrides_batch_db_job, cat__cli_overrides_batch_db_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    if ((DM_LINK_ERR_STATE == iRc) && (NULL == pfDone))
    {
      cat__cli_override_mem_set(pcVendor, pcEffPath);
      catalog_refresh_bump_path_gen(pcVendor);
      catalog_runtime_models_clear_vendor(pcVendor);
      return DM_OK;
    }
    return iRc;
  }
  return DM_OK;
}

int catalog_cli_overrides_set_batch(dm_in const bf_cat_cli_override_ent_st *pastEntries,
                                    dm_in uint32 u32Count, dm_in bf_usage_op_done_cb pfDone,
                                    dm_io void *pvUser)
{
  cat_cli_override_batch_job_st *pstJ = NULL;
  bool_t bOverrideOnly = catalog_cli_override_only_mode();
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((NULL == pastEntries) || (0u == u32Count) || (u32Count > (uint32)BF_VENDOR_COUNT))
    return DM_INVALID;
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    if (NULL == bf_cat_vendor_by_id(pastEntries[u32I].acVendor))
      return BF_CAT_E_VENDOR_UNKNOWN;
    if ((DM_TRUE == bOverrideOnly) && ('\0' != pastEntries[u32I].acPath[0]) &&
        (DM_FALSE == cat__has_path_sep(pastEntries[u32I].acPath)))
      return DM_INVALID;
  }

  pstJ = (cat_cli_override_batch_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->u32Epoch = usage__epoch_get();
  pstJ->u32Count = u32Count;
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    bf_str_copy(pstJ->astEnt[u32I].acVendor, sizeof(pstJ->astEnt[u32I].acVendor),
                pastEntries[u32I].acVendor);
    bf_str_copy(pstJ->astEnt[u32I].acPath, sizeof(pstJ->astEnt[u32I].acPath),
                pastEntries[u32I].acPath);
  }
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(cat__cli_overrides_batch_db_job, cat__cli_overrides_batch_db_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    return iRc;
  }
  return DM_OK;
}

static bf_cat_rt_vendor_st *cat_rt__find_or_alloc(dm_in const char *pcVendor, dm_in bool_t bAlloc)
{
  uint32 u32I = 0u;
  bf_cat_rt_vendor_st *pstFree = NULL;

  if ((NULL == pcVendor) || ('\0' == pcVendor[0]))
    return NULL;
  for (u32I = 0u; u32I < BF_CAT_RT_VENDOR_CAP; u32I++)
  {
    if (DM_TRUE == g_astRtVendors[u32I].bUsed)
    {
      if (0 == strcmp(g_astRtVendors[u32I].acVendor, pcVendor))
        return &g_astRtVendors[u32I];
    }
    else if (NULL == pstFree)
    {
      pstFree = &g_astRtVendors[u32I];
    }
  }
  if ((DM_TRUE == bAlloc) && (NULL != pstFree))
  {
    memset(pstFree, 0, sizeof(*pstFree));
    pstFree->bUsed = DM_TRUE;
    bf_str_copy(pstFree->acVendor, sizeof(pstFree->acVendor), pcVendor);
    return pstFree;
  }
  return NULL;
}

int catalog_runtime_models_set(dm_in const char *pcVendor, dm_in const char *pcCurrentModelID,
                               dm_in const bf_cat_runtime_model_st *pastModels,
                               dm_in uint32 u32Count)
{
  bf_cat_rt_vendor_st *pstV = NULL;
  uint32 u32N = 0u;
  uint32 u32I = 0u;

  if ((NULL == pcVendor) || ('\0' == pcVendor[0]))
    return DM_INVALID;
  pstV = cat_rt__find_or_alloc(pcVendor, DM_TRUE);
  if (NULL == pstV)
    return DM_OVERFLOW;

  pstV->u32Count = 0u;
  pstV->acDefaultModel[0] = '\0';
  if ((NULL != pastModels) && (u32Count > 0u))
  {
    u32N = (u32Count > BF_CAT_RUNTIME_MODELS_MAX) ? BF_CAT_RUNTIME_MODELS_MAX : u32Count;
    for (u32I = 0u; u32I < u32N; u32I++)
    {
      if ('\0' == pastModels[u32I].acModelID[0])
        continue;
      pstV->astModels[pstV->u32Count] = pastModels[u32I];
      if ('\0' == pstV->astModels[pstV->u32Count].acDisplayName[0])
      {
        bf_str_copy(pstV->astModels[pstV->u32Count].acDisplayName,
                    sizeof(pstV->astModels[pstV->u32Count].acDisplayName),
                    pstV->astModels[pstV->u32Count].acModelID);
      }
      pstV->u32Count++;
    }
  }
  if ((NULL != pcCurrentModelID) && ('\0' != pcCurrentModelID[0]))
  {
    bf_str_copy(pstV->acDefaultModel, sizeof(pstV->acDefaultModel), pcCurrentModelID);
  }
  else if (pstV->u32Count > 0u)
  {
    bf_str_copy(pstV->acDefaultModel, sizeof(pstV->acDefaultModel), pstV->astModels[0].acModelID);
  }
  pstV->bLive = (pstV->u32Count > 0u) ? DM_TRUE : DM_FALSE;
  if (DM_TRUE == pstV->bLive)
  {
    bf_cat_probe_item_st astItems[BF_VENDOR_COUNT];
    uint32 u32PCnt = catalog_probe_results_get(astItems, (uint32)BF_VENDOR_COUNT);
    uint32 u32P = 0u;
    pstV->u64UpdatedMonoMs = (uint64)bf_now_mono_ms();
    pstV->i64UpdatedWallMs = bf_now_utc_ms();
    pstV->acFingerprint[0] = '\0';
    for (u32P = 0u; u32P < u32PCnt; u32P++)
    {
      if (0 == strcmp(astItems[u32P].acVendorID, pcVendor))
      {
        (void)catalog_compute_cli_fingerprint(&astItems[u32P], pstV->acFingerprint,
                                              sizeof(pstV->acFingerprint));
        break;
      }
    }
  }
  pstV->bProbeInFlight = DM_FALSE;
  return DM_OK;
}

bool_t catalog_runtime_models_get(dm_in const char *pcVendor, dm_out char *pcDefaultOut,
                                  dm_in size_t uDefCap, dm_out bf_cat_runtime_model_st *pastOut,
                                  dm_in uint32 u32Cap, dm_out uint32 *pu32CountOut)
{
  bf_cat_rt_vendor_st *pstV = cat_rt__find_or_alloc(pcVendor, DM_FALSE);
  uint32 u32Copy = 0u;

  if ((NULL != pcDefaultOut) && (uDefCap > 0u))
    pcDefaultOut[0] = '\0';
  if (NULL != pu32CountOut)
    *pu32CountOut = 0u;
  if ((NULL == pstV) || (DM_TRUE != pstV->bLive) || (0u == pstV->u32Count))
    return DM_FALSE;

  if ((NULL != pcDefaultOut) && (uDefCap > 0u))
  {
    bf_str_copy(pcDefaultOut, uDefCap, pstV->acDefaultModel);
  }
  u32Copy = pstV->u32Count;
  if ((NULL != pastOut) && (u32Cap > 0u))
  {
    if (u32Copy > u32Cap)
      u32Copy = u32Cap;
    memcpy(pastOut, pstV->astModels, u32Copy * sizeof(bf_cat_runtime_model_st));
  }
  if (NULL != pu32CountOut)
    *pu32CountOut = u32Copy;
  return DM_TRUE;
}

int catalog_runtime_thoughts_set(dm_in const char *pcVendor,
                                 dm_in const bf_cat_runtime_thoughts_st *pstThoughts)
{
  bf_cat_rt_vendor_st *pstV = NULL;
  uint32 u32N = 0u;
  uint32 u32I = 0u;

  if ((NULL == pcVendor) || ('\0' == pcVendor[0]) || (NULL == pstThoughts))
    return DM_INVALID;
  pstV = cat_rt__find_or_alloc(pcVendor, DM_TRUE);
  if (NULL == pstV)
    return DM_OVERFLOW;

  memset(&pstV->stThoughts, 0, sizeof(pstV->stThoughts));
  bf_str_copy(pstV->stThoughts.acCurrent, sizeof(pstV->stThoughts.acCurrent),
              pstThoughts->acCurrent);
  u32N = (pstThoughts->u32Count > BF_CAT_RUNTIME_THOUGHTS_MAX) ? BF_CAT_RUNTIME_THOUGHTS_MAX
                                                               : pstThoughts->u32Count;
  for (u32I = 0u; u32I < u32N; u32I++)
  {
    if ('\0' == pstThoughts->aacLevels[u32I][0])
      continue;
    bf_str_copy(pstV->stThoughts.aacLevels[pstV->stThoughts.u32Count],
                sizeof(pstV->stThoughts.aacLevels[0]), pstThoughts->aacLevels[u32I]);
    pstV->stThoughts.u32Count++;
  }
  pstV->bHasThoughts = ((pstV->stThoughts.u32Count > 0u) || ('\0' != pstV->stThoughts.acCurrent[0]))
                           ? DM_TRUE
                           : DM_FALSE;
  return DM_OK;
}

bool_t catalog_runtime_thoughts_get(dm_in const char *pcVendor,
                                    dm_out bf_cat_runtime_thoughts_st *pstOut)
{
  bf_cat_rt_vendor_st *pstV = cat_rt__find_or_alloc(pcVendor, DM_FALSE);
  if (NULL != pstOut)
    memset(pstOut, 0, sizeof(*pstOut));
  if ((NULL == pstV) || (DM_TRUE != pstV->bHasThoughts))
    return DM_FALSE;
  if (NULL != pstOut)
    *pstOut = pstV->stThoughts;
  return DM_TRUE;
}

void catalog_runtime_models_clear(void)
{
  memset(g_astRtVendors, 0, sizeof(g_astRtVendors));
}

void catalog_runtime_models_clear_vendor(dm_in const char *pcVendorOpt)
{
  bf_cat_rt_vendor_st *pstV = NULL;

  if ((NULL == pcVendorOpt) || ('\0' == pcVendorOpt[0]))
  {
    catalog_runtime_models_clear();
    return;
  }
  pstV = cat_rt__find_or_alloc(pcVendorOpt, DM_FALSE);
  if (NULL != pstV)
  {
    uint64 u64KeepGen = pstV->u64PathGen;
    uint64 u64KeepForce = pstV->u64LastForceMonoMs;
    bool_t bKeepFlight = pstV->bProbeInFlight;
    char acKeepVendor[32];
    bf_str_copy(acKeepVendor, sizeof(acKeepVendor), pstV->acVendor);
    memset(pstV, 0, sizeof(*pstV));
    pstV->bUsed = DM_TRUE;
    bf_str_copy(pstV->acVendor, sizeof(pstV->acVendor), acKeepVendor);
    pstV->u64PathGen = u64KeepGen;
    pstV->u64LastForceMonoMs = u64KeepForce;
    pstV->bProbeInFlight = bKeepFlight;
  }
}

void catalog_refresh_policy_set(dm_in uint64 u64ModelTtlMs, dm_in uint64 u64ForceCooldownMs)
{
  g_u64CatModelTtlMs = (u64ModelTtlMs > 0u) ? u64ModelTtlMs : BF_CAT_MODEL_TTL_MS;
  g_u64CatForceCooldownMs =
      (u64ForceCooldownMs > 0u) ? u64ForceCooldownMs : BF_CAT_FORCE_COOLDOWN_MS;
}

void catalog_refresh_bump_path_gen(dm_in const char *pcVendorOpt)
{
  g_u64CatGlobalPathGen++;
  if ((NULL != pcVendorOpt) && ('\0' != pcVendorOpt[0]))
  {
    bf_cat_rt_vendor_st *pstV = cat_rt__find_or_alloc(pcVendorOpt, DM_TRUE);
    if (NULL != pstV)
    {
      pstV->u64PathGen = g_u64CatGlobalPathGen;
      pstV->bProbeInFlight = DM_FALSE;
    }
  }
  else
  {
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < BF_CAT_RT_VENDOR_CAP; u32I++)
    {
      if (DM_TRUE == g_astRtVendors[u32I].bUsed)
      {
        g_astRtVendors[u32I].u64PathGen = g_u64CatGlobalPathGen;
        g_astRtVendors[u32I].bProbeInFlight = DM_FALSE;
      }
    }
  }
}

uint64 catalog_refresh_current_gen(dm_in const char *pcVendorOpt)
{
  if ((NULL != pcVendorOpt) && ('\0' != pcVendorOpt[0]))
  {
    bf_cat_rt_vendor_st *pstV = cat_rt__find_or_alloc(pcVendorOpt, DM_FALSE);
    if ((NULL != pstV) && (pstV->u64PathGen > 0u))
    {
      return pstV->u64PathGen;
    }
  }
  return g_u64CatGlobalPathGen;
}

bool_t catalog_runtime_vendor_is_stale(dm_in const char *pcVendor)
{
  bf_cat_rt_vendor_st *pstV = cat_rt__find_or_alloc(pcVendor, DM_FALSE);
  uint64 u64Now = (uint64)bf_now_mono_ms();
  bf_cat_probe_item_st astItems[BF_VENDOR_COUNT];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  if ((NULL == pstV) || (DM_FALSE == pstV->bLive) || (0u == pstV->u32Count))
  {
    return DM_FALSE;
  }
  if ((pstV->u64UpdatedMonoMs > 0u) && ((u64Now - pstV->u64UpdatedMonoMs) >= g_u64CatModelTtlMs))
  {
    return DM_TRUE;
  }
  if ('\0' != pstV->acFingerprint[0])
  {
    u32Cnt = catalog_probe_results_get(astItems, (uint32)BF_VENDOR_COUNT);
    if (u32Cnt > (uint32)BF_VENDOR_COUNT)
    {
      u32Cnt = (uint32)BF_VENDOR_COUNT;
    }
    for (u32I = 0u; (u32I < u32Cnt) && (u32I < (uint32)BF_VENDOR_COUNT); u32I++)
    {
      if ((0 == strcmp(astItems[u32I].acVendorID, pcVendor)) &&
          ('\0' != astItems[u32I].acResolvedPath[0]))
      {
        char acNowFp[192];
        if ((DM_TRUE ==
             catalog_compute_cli_fingerprint(&astItems[u32I], acNowFp, sizeof(acNowFp))) &&
            (0 != strcmp(acNowFp, pstV->acFingerprint)))
        {
          return DM_TRUE;
        }
        break;
      }
    }
  }
  return DM_FALSE;
}

void catalog_runtime_vendor_meta_get(dm_in const char *pcVendor,
                                     dm_out bf_cat_vendor_meta_st *pstOut)
{
  bf_cat_rt_vendor_st *pstV = cat_rt__find_or_alloc(pcVendor, DM_FALSE);
  uint64 u64Now = (uint64)bf_now_mono_ms();

  if (NULL == pstOut)
  {
    return;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->u64PathGen = g_u64CatGlobalPathGen;
  if (NULL == pstV)
  {
    return;
  }
  pstOut->i64UpdatedWallMs = (DM_TRUE == pstV->bLive) ? pstV->i64UpdatedWallMs : 0;
  pstOut->bStale = catalog_runtime_vendor_is_stale(pcVendor);
  pstOut->bProbing = pstV->bProbeInFlight;
  pstOut->u64PathGen = (pstV->u64PathGen > 0u) ? pstV->u64PathGen : g_u64CatGlobalPathGen;
  if ((DM_FALSE == pstV->bProbeInFlight) && (pstV->u64LastForceMonoMs > 0u) &&
      (u64Now >= pstV->u64LastForceMonoMs) &&
      ((u64Now - pstV->u64LastForceMonoMs) < g_u64CatForceCooldownMs))
  {
    pstOut->bThrottled = DM_TRUE;
    pstOut->u32RetryAfterMs =
        (uint32)(g_u64CatForceCooldownMs - (u64Now - pstV->u64LastForceMonoMs));
  }
}

static uint32 cat_rt__collect_targets(dm_in const char *pcVendorOpt,
                                      dm_out bf_cat_rt_vendor_st **papstOut, dm_in uint32 u32Cap)
{
  uint32 u32N = 0u;
  uint32 u32I = 0u;

  if ((NULL != pcVendorOpt) && ('\0' != pcVendorOpt[0]))
  {
    bf_cat_rt_vendor_st *pstV = cat_rt__find_or_alloc(pcVendorOpt, DM_TRUE);
    if ((NULL != pstV) && (u32Cap > 0u))
    {
      if (0u == pstV->u64PathGen)
      {
        pstV->u64PathGen = g_u64CatGlobalPathGen;
      }
      papstOut[0] = pstV;
      return 1u;
    }
    return 0u;
  }
  for (u32I = 0u; (u32I < (uint32)BF_VENDOR_COUNT) && (u32N < u32Cap); u32I++)
  {
    bf_cat_rt_vendor_st *pstV = cat_rt__find_or_alloc(g_astBfVendors[u32I].pcID, DM_TRUE);
    if (NULL != pstV)
    {
      if (0u == pstV->u64PathGen)
      {
        pstV->u64PathGen = g_u64CatGlobalPathGen;
      }
      papstOut[u32N++] = pstV;
    }
  }
  return u32N;
}

int catalog_refresh_try_admit(dm_in const char *pcVendorOpt, dm_in bool_t bForce,
                              dm_in bool_t bBypassCooldown, dm_out bf_cat_admit_res_st *pstOut)
{
  bf_cat_rt_vendor_st *apstT[BF_CAT_RT_VENDOR_CAP];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  uint64 u64Now = (uint64)bf_now_mono_ms();
  uint32 u32MaxRetry = 0u;
  bool_t bAnyProbing = DM_FALSE;
  bool_t bAnyCooldown = DM_FALSE;

  if (NULL == pstOut)
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  u32Cnt = cat_rt__collect_targets(pcVendorOpt, apstT, BF_CAT_RT_VENDOR_CAP);
  if (0u == u32Cnt)
  {
    pstOut->eState = BF_CAT_ADMIT_RUN;
    pstOut->u64SnapGen = g_u64CatGlobalPathGen;
    return DM_OK;
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (DM_TRUE == apstT[u32I]->bProbeInFlight)
    {
      bAnyProbing = DM_TRUE;
    }
    else if ((DM_TRUE == bForce) && (DM_FALSE == bBypassCooldown) &&
             (apstT[u32I]->u64LastForceMonoMs > 0u) &&
             (u64Now >= apstT[u32I]->u64LastForceMonoMs) &&
             ((u64Now - apstT[u32I]->u64LastForceMonoMs) < g_u64CatForceCooldownMs))
    {
      uint32 u32Rem =
          (uint32)(g_u64CatForceCooldownMs - (u64Now - apstT[u32I]->u64LastForceMonoMs));
      bAnyCooldown = DM_TRUE;
      if (u32Rem > u32MaxRetry)
      {
        u32MaxRetry = u32Rem;
      }
    }
  }
  if ((DM_TRUE == bAnyProbing) && (DM_FALSE == bBypassCooldown))
  {
    pstOut->eState = BF_CAT_ADMIT_PROBING;
    pstOut->u32RetryAfterMs = 0u;
    pstOut->u64SnapGen = catalog_refresh_current_gen(pcVendorOpt);
    return DM_OK;
  }
  if ((DM_TRUE == bAnyCooldown) && (DM_FALSE == bBypassCooldown))
  {
    pstOut->eState = BF_CAT_ADMIT_COOLDOWN;
    pstOut->u32RetryAfterMs = u32MaxRetry;
    pstOut->u64SnapGen = catalog_refresh_current_gen(pcVendorOpt);
    return DM_OK;
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    apstT[u32I]->bProbeInFlight = DM_TRUE;
    if (DM_TRUE == bForce)
    {
      apstT[u32I]->u64LastForceMonoMs = u64Now;
    }
  }
  pstOut->eState = BF_CAT_ADMIT_RUN;
  pstOut->u32RetryAfterMs = 0u;
  pstOut->u64SnapGen = catalog_refresh_current_gen(pcVendorOpt);
  return DM_OK;
}

void catalog_refresh_mark_done(dm_in const char *pcVendorOpt, dm_in uint64 u64SnapGen)
{
  uint32 u32I = 0u;

  if ((NULL != pcVendorOpt) && ('\0' != pcVendorOpt[0]))
  {
    bf_cat_rt_vendor_st *pstV = cat_rt__find_or_alloc(pcVendorOpt, DM_FALSE);
    if ((NULL != pstV) && ((0u == u64SnapGen) || (pstV->u64PathGen == u64SnapGen)))
    {
      pstV->bProbeInFlight = DM_FALSE;
    }
    return;
  }
  for (u32I = 0u; u32I < BF_CAT_RT_VENDOR_CAP; u32I++)
  {
    if ((DM_TRUE == g_astRtVendors[u32I].bUsed) &&
        ((0u == u64SnapGen) || (g_astRtVendors[u32I].u64PathGen == u64SnapGen)))
    {
      g_astRtVendors[u32I].bProbeInFlight = DM_FALSE;
    }
  }
}
