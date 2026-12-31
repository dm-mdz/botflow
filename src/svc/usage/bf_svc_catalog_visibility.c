/**
 ******************************************************************************
 * @file    bf_svc_catalog_visibility.c
 * @brief   BF-483 模型可见性（hidden_model_keys）跨端持久化与 BF-495 全局 MCP 辅助。
 *          - 0 新增 SQLite 表：复用既有 acct_asset 表（kind='model_visibility',
 *            name='hidden_models'），自动走 M3 跨端同步并经 M2 推送目录刷新；
 *          - 提供 spec_json.enabled 解析与 MCP 分配变更推送辅助。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.catalog.vis"

#include "bf_svc_catalog.h"
#include "../push/bf_svc_push.h"
#include "bf_svc_usage_priv.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

#define BF_CAT_VIS_KIND "model_visibility"
#define BF_CAT_VIS_NAME "hidden_models"
#define BF_CAT_VIS_SYNC_UID "model_visibility:hidden_models"
#define BF_CAT_TOPIC_ACCT 9u
#define BF_CAT_VIS_JSON_CAP (64u * 1024u)

static char g_aacHiddenModels[BF_CAT_HIDDEN_MODELS_MAX][BF_CAT_MODEL_KEY_CAP];
static uint32 g_u32HiddenModelsCnt = 0u;
static dm_once_t g_stHiddenLockOnce = DM_ONCE_INIT;
static dm_mutex_t g_stHiddenLock;

static void cat_vis__lock_init(void)
{
  (void)dm_mutex_init(&g_stHiddenLock);
}

static void cat_vis__lock(void)
{
  dm_once(&g_stHiddenLockOnce, cat_vis__lock_init);
  dm_mutex_lock(&g_stHiddenLock);
}

static void cat_vis__unlock(void)
{
  dm_mutex_unlock(&g_stHiddenLock);
}

static bool_t cat_vis__buf_append(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                  dm_in const char *pcData, dm_in size_t uAdd)
{
  if ((*puLen + uAdd + 1u) > *puCap)
  {
    size_t uNewCap = (*puCap > 0u) ? (*puCap * 2u) : 512u;
    char *pcNew = NULL;
    while (uNewCap < (*puLen + uAdd + 1u))
    {
      uNewCap *= 2u;
    }
    if (uNewCap > BF_CAT_VIS_JSON_CAP)
    {
      return DM_FALSE;
    }
    pcNew = (NULL != *ppcBuf) ? (char *)dm_realloc_tag(*ppcBuf, uNewCap)
                              : (char *)dm_malloc_tag(uNewCap, DM_MEM_TAG_SCENARIO);
    if (NULL == pcNew)
    {
      return DM_FALSE;
    }
    *ppcBuf = pcNew;
    *puCap = uNewCap;
  }
  if (uAdd > 0u)
  {
    memcpy(*ppcBuf + *puLen, pcData, uAdd);
    *puLen += uAdd;
  }
  (*ppcBuf)[*puLen] = '\0';
  return DM_TRUE;
}

static bool_t cat_vis__append_jstr(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                   dm_in const char *pcStr)
{
  size_t uI = 0u;

  if (DM_FALSE == cat_vis__buf_append(ppcBuf, puLen, puCap, "\"", 1u))
  {
    return DM_FALSE;
  }
  for (uI = 0u; '\0' != pcStr[uI]; uI++)
  {
    unsigned char uc = (unsigned char)pcStr[uI];
    char acEsc[8];
    if ('\"' == uc)
    {
      if (DM_FALSE == cat_vis__buf_append(ppcBuf, puLen, puCap, "\\\"", 2u))
      {
        return DM_FALSE;
      }
    }
    else if ('\\' == uc)
    {
      if (DM_FALSE == cat_vis__buf_append(ppcBuf, puLen, puCap, "\\\\", 2u))
      {
        return DM_FALSE;
      }
    }
    else if (uc < 0x20u)
    {
      (void)snprintf(acEsc, sizeof(acEsc), "\\u%04x", (unsigned)uc);
      if (DM_FALSE == cat_vis__buf_append(ppcBuf, puLen, puCap, acEsc, 6u))
      {
        return DM_FALSE;
      }
    }
    else
    {
      char cCh = (char)uc;
      if (DM_FALSE == cat_vis__buf_append(ppcBuf, puLen, puCap, &cCh, 1u))
      {
        return DM_FALSE;
      }
    }
  }
  return cat_vis__buf_append(ppcBuf, puLen, puCap, "\"", 1u);
}

static char *cat_vis__build_keys_json(dm_in const char aacKeys[][BF_CAT_MODEL_KEY_CAP],
                                      dm_in uint32 u32Cnt, dm_out size_t *puLenOut)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint32 u32I = 0u;

  if (DM_FALSE == cat_vis__buf_append(&pcBuf, &uLen, &uCap, "{\"keys\":[", 9u))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if ((u32I > 0u) && (DM_FALSE == cat_vis__buf_append(&pcBuf, &uLen, &uCap, ",", 1u)))
    {
      dm_free_tag(pcBuf);
      return NULL;
    }
    if (DM_FALSE == cat_vis__append_jstr(&pcBuf, &uLen, &uCap, aacKeys[u32I]))
    {
      dm_free_tag(pcBuf);
      return NULL;
    }
  }
  if (DM_FALSE == cat_vis__buf_append(&pcBuf, &uLen, &uCap, "]}", 2u))
  {
    dm_free_tag(pcBuf);
    return NULL;
  }
  if (NULL != puLenOut)
  {
    *puLenOut = uLen;
  }
  return pcBuf;
}

static void cat_vis__mem_replace(dm_in const char aacKeys[][BF_CAT_MODEL_KEY_CAP],
                                 dm_in uint32 u32Cnt)
{
  uint32 u32N = (u32Cnt > BF_CAT_HIDDEN_MODELS_MAX) ? BF_CAT_HIDDEN_MODELS_MAX : u32Cnt;

  cat_vis__lock();
  memset(g_aacHiddenModels, 0, sizeof(g_aacHiddenModels));
  if (u32N > 0u)
  {
    memcpy(g_aacHiddenModels, aacKeys, (size_t)u32N * BF_CAT_MODEL_KEY_CAP);
  }
  g_u32HiddenModelsCnt = u32N;
  cat_vis__unlock();
}

void cat__hidden_models_reset(void)
{
  cat_vis__lock();
  memset(g_aacHiddenModels, 0, sizeof(g_aacHiddenModels));
  g_u32HiddenModelsCnt = 0u;
  cat_vis__unlock();
}

static void cat_vis__parse_and_load_spec(dm_in const char *pcSpec)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  char (*pacTmp)[BF_CAT_MODEL_KEY_CAP] = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  if ((NULL == pcSpec) || ('{' != pcSpec[0]))
  {
    return;
  }
  pstDoc = dm_json_read(pcSpec, strlen(pcSpec), BF_CAT_VIS_JSON_CAP, NULL);
  if (NULL == pstDoc)
  {
    return;
  }
  pacTmp = (char (*)[BF_CAT_MODEL_KEY_CAP])dm_calloc_tag(BF_CAT_HIDDEN_MODELS_MAX,
                                                         BF_CAT_MODEL_KEY_CAP, DM_MEM_TAG_SCENARIO);
  if (NULL == pacTmp)
  {
    dm_json_doc_free(pstDoc);
    return;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  for (u32I = 0u; u32I < BF_CAT_HIDDEN_MODELS_MAX; u32I++)
  {
    char acPtr[32];
    const char *pcKey = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/keys/%u", (unsigned)u32I);
    pcKey = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcKey)
    {
      break;
    }
    if ('\0' != pcKey[0])
    {
      bf_str_copy(pacTmp[u32Cnt++], BF_CAT_MODEL_KEY_CAP, pcKey);
    }
  }
  cat_vis__mem_replace((const char (*)[BF_CAT_MODEL_KEY_CAP])pacTmp, u32Cnt);
  dm_free_tag(pacTmp);
  dm_json_doc_free(pstDoc);
}

int cat__hidden_models_load_db(dm_in void *pvDb)
{
  dm_db_st *pstDb = (dm_db_st *)pvDb;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if (NULL == pstDb)
  {
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT spec_json FROM acct_asset "
                   "WHERE kind='model_visibility' AND name='hidden_models' LIMIT 1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    cat_vis__parse_and_load_spec(dm_db_col_text(pstStmt, 0));
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

uint32 catalog_hidden_models_get(dm_out char aacOut[][BF_CAT_MODEL_KEY_CAP], dm_in uint32 u32Cap)
{
  uint32 u32N = 0u;

  cat_vis__lock();
  u32N = g_u32HiddenModelsCnt;
  if ((NULL != aacOut) && (u32Cap > 0u))
  {
    uint32 u32Copy = (u32N > u32Cap) ? u32Cap : u32N;
    if (u32Copy > 0u)
    {
      memcpy(aacOut, g_aacHiddenModels, (size_t)u32Copy * BF_CAT_MODEL_KEY_CAP);
    }
    u32N = u32Copy;
  }
  cat_vis__unlock();
  return u32N;
}

typedef struct cat_hidden_models_job
{
  uint32 u32Epoch;
  char *pcSpecJson;
  size_t uSpecLen;
  int64 i64NowMs;
  bf_usage_op_done_cb pfDone;
  void *pvUser;
} cat_hidden_models_job_st;

static int cat__hidden_models_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  cat_hidden_models_job_st *pstJ = (cat_hidden_models_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO acct_asset(kind, name, source, spec_json, updated_ms) "
                   "VALUES(?1, ?2, 'custom', ?3, ?4) "
                   "ON CONFLICT(kind, name) DO UPDATE SET spec_json=excluded.spec_json, "
                   "updated_ms=excluded.updated_ms;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, BF_CAT_VIS_KIND, -1);
    (void)dm_db_bind_text(pstStmt, 2, BF_CAT_VIS_NAME, -1);
    (void)dm_db_bind_text(pstStmt, 3, pstJ->pcSpecJson, (int)pstJ->uSpecLen);
    (void)dm_db_bind_int64(pstStmt, 4, pstJ->i64NowMs);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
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

static void cat__hidden_models_db_done(dm_in int iRc, dm_io void *pvUser)
{
  cat_hidden_models_job_st *pstJ = (cat_hidden_models_job_st *)pvUser;
  const bf_svc_usage_hooks_st *pstHooks = usage__hooks_get();
  bool_t bCurrent = ((pstJ->u32Epoch == usage__epoch_get()) && (DM_TRUE == usage__is_inited()))
                        ? DM_TRUE
                        : DM_FALSE;

  if ((DM_TRUE == bCurrent) && (DM_OK == iRc))
  {
    if (NULL != pstHooks->pfSyncNotify)
    {
      (void)pstHooks->pfSyncNotify("acct_asset", BF_CAT_VIS_SYNC_UID, NULL, pstHooks->pvUser);
    }
    (void)push_emit(BF_CAT_TOPIC_ACCT, "catalog.hidden_models", pstJ->pcSpecJson,
                    (uint32)pstJ->uSpecLen);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone((DM_TRUE == bCurrent) ? iRc : BF_ACCT_E_SWITCHING, pstJ->pvUser);
  }
  if (NULL != pstJ->pcSpecJson)
  {
    dm_free_tag(pstJ->pcSpecJson);
  }
  dm_free_tag(pstJ);
}

int catalog_hidden_models_set(dm_in const char *const *ppcKeys, dm_in uint32 u32Cnt,
                              dm_in bf_usage_op_done_cb pfDone, dm_io void *pvUser)
{
  char (*pacNorm)[BF_CAT_MODEL_KEY_CAP] = NULL;
  uint32 u32NormCnt = 0u;
  uint32 u32I = 0u;
  char *pcJson = NULL;
  size_t uJsonLen = 0u;
  cat_hidden_models_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((u32Cnt > 0u) && (NULL == ppcKeys))
  {
    return DM_INVALID;
  }
  if (u32Cnt > BF_CAT_HIDDEN_MODELS_MAX)
  {
    return DM_RANGE;
  }
  pacNorm = (char (*)[BF_CAT_MODEL_KEY_CAP])dm_calloc_tag(
      BF_CAT_HIDDEN_MODELS_MAX, BF_CAT_MODEL_KEY_CAP, DM_MEM_TAG_SCENARIO);
  if (NULL == pacNorm)
  {
    return DM_ALLOC;
  }

  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    const char *pcK = ppcKeys[u32I];
    uint32 u32Dup = 0u;
    bool_t bSeen = DM_FALSE;

    if ((NULL == pcK) || ('\0' == pcK[0]))
    {
      continue;
    }
    for (u32Dup = 0u; u32Dup < u32NormCnt; u32Dup++)
    {
      if (0 == strcmp(pacNorm[u32Dup], pcK))
      {
        bSeen = DM_TRUE;
        break;
      }
    }
    if (DM_FALSE == bSeen)
    {
      bf_str_copy(pacNorm[u32NormCnt++], BF_CAT_MODEL_KEY_CAP, pcK);
    }
  }

  pcJson = cat_vis__build_keys_json((const char (*)[BF_CAT_MODEL_KEY_CAP])pacNorm, u32NormCnt,
                                    &uJsonLen);
  if (NULL == pcJson)
  {
    dm_free_tag(pacNorm);
    return DM_ALLOC;
  }
  cat_vis__mem_replace((const char (*)[BF_CAT_MODEL_KEY_CAP])pacNorm, u32NormCnt);
  dm_free_tag(pacNorm);

  pstJ = (cat_hidden_models_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    dm_free_tag(pcJson);
    return DM_ALLOC;
  }
  pstJ->u32Epoch = usage__epoch_get();
  pstJ->pcSpecJson = pcJson;
  pstJ->uSpecLen = uJsonLen;
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(cat__hidden_models_db_job, cat__hidden_models_db_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ->pcSpecJson);
    dm_free_tag(pstJ);
    return iRc;
  }
  return DM_OK;
}

/* ======================== BF-495 全局 MCP 辅助 ======================== */

bool_t cat__mcp_spec_is_enabled(dm_in const char *pcSpecJson)
{
  dm_json_doc_t *pstDoc = NULL;
  bool_t bEnabled = DM_TRUE;

  if ((NULL == pcSpecJson) || ('{' != pcSpecJson[0]))
  {
    return DM_TRUE;
  }
  pstDoc = dm_json_read(pcSpecJson, strlen(pcSpecJson), 8192u, NULL);
  if (NULL != pstDoc)
  {
    bEnabled = dm_json_bool(dm_json_doc_root(pstDoc), "/enabled", DM_TRUE);
    dm_json_doc_free(pstDoc);
  }
  return bEnabled;
}

void cat__notify_mcp_assign_changed(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                    dm_in int64 i64AssetID)
{
  const bf_svc_usage_hooks_st *pstHooks = usage__hooks_get();
  char acEv[160];
  int iLen = 0;

  if (NULL != pstHooks->pfSyncNotify)
  {
    char acUid[64];
    (void)snprintf(acUid, sizeof(acUid), "asset:%lld", (long long)i64AssetID);
    (void)pstHooks->pfSyncNotify("acct_asset", acUid, NULL, pstHooks->pvUser);
  }
  iLen = snprintf(acEv, sizeof(acEv),
                  "{\"event\":\"mcp_assign_changed\",\"proj_id\":%lld,\"bot_id\":%lld,"
                  "\"asset_id\":%lld}",
                  (long long)i64ProjID, (long long)i64BotID, (long long)i64AssetID);
  if (iLen > 0)
  {
    (void)push_emit(BF_CAT_TOPIC_ACCT, "mcp_assign_changed", acEv, (uint32)iLen);
  }
}
