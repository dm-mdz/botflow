/**
 ******************************************************************************
 * @file    bf_svc_sync_privacy.c
 * @brief   BF-531 全量 22 实体项目同步隐私三闸门（实时增量出口 / 全量补追出口 / 入站兜底）。
 *          - 13 类项目实体强制按 proj_uid 校验 dev_proj_sync_policy，关闭同步时拦截
 *            put 与 delete 墓碑（不外发私有墓碑，保护对端冻结副本不被误删）；
 *          - 9 类全局/账号级实体不受单项目开关影响。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.sync.privacy"

#include "bf_svc_sync_priv.h"

#include <string.h>

#define BF_SYNC_PRIV_CACHE_MAX 512u
#define BF_SYNC_PROJ_UID_CAP 96u

typedef struct sync__priv_cache_ent
{
  bool_t bUsed;
  char acType[BF_SYNC_TYPE_CAP];
  char acUid[BF_SYNC_UID_CAP];
  char acProjUid[BF_SYNC_PROJ_UID_CAP];
} sync__priv_cache_ent_st;

static dm_mutex_t g_stPrivMu;
static bool_t g_bPrivMuInit = DM_FALSE;
static sync__priv_cache_ent_st g_astPrivCache[BF_SYNC_PRIV_CACHE_MAX];
static uint32 g_u32PrivCacheHead = 0u;

static const char *const g_apcProjectScopedTypes[13] = {
    "proj",          "role",       "group",           "bot",  "conv",
    "msg",           "mem_bot",    "task_batch",      "task", "task_decision",
    "task_schedule", "task_pause", "sec_gate_pending"};

static void sync__priv_ensure_mu(void)
{
  if (DM_FALSE == g_bPrivMuInit)
  {
    (void)dm_mutex_init(&g_stPrivMu);
    g_bPrivMuInit = DM_TRUE;
  }
}

void sync__privacy_reset(void)
{
  sync__priv_ensure_mu();
  dm_mutex_lock(&g_stPrivMu);
  memset(g_astPrivCache, 0, sizeof(g_astPrivCache));
  g_u32PrivCacheHead = 0u;
  dm_mutex_unlock(&g_stPrivMu);
}

static void sync__priv_cache_put(dm_in const char *pcType, dm_in const char *pcUid,
                                 dm_in const char *pcProjUid)
{
  uint32 u32I = 0u;

  if ((NULL == pcType) || ('\0' == pcType[0]) || (NULL == pcUid) || ('\0' == pcUid[0]) ||
      (NULL == pcProjUid) || ('\0' == pcProjUid[0]))
  {
    return;
  }
  sync__priv_ensure_mu();
  dm_mutex_lock(&g_stPrivMu);
  for (u32I = 0u; u32I < BF_SYNC_PRIV_CACHE_MAX; u32I++)
  {
    if ((DM_TRUE == g_astPrivCache[u32I].bUsed) &&
        (0 == strcmp(g_astPrivCache[u32I].acType, pcType)) &&
        (0 == strcmp(g_astPrivCache[u32I].acUid, pcUid)))
    {
      bf_str_copy(g_astPrivCache[u32I].acProjUid, sizeof(g_astPrivCache[u32I].acProjUid),
                  pcProjUid);
      dm_mutex_unlock(&g_stPrivMu);
      return;
    }
  }
  {
    sync__priv_cache_ent_st *pstSlot = &g_astPrivCache[g_u32PrivCacheHead % BF_SYNC_PRIV_CACHE_MAX];
    pstSlot->bUsed = DM_TRUE;
    bf_str_copy(pstSlot->acType, sizeof(pstSlot->acType), pcType);
    bf_str_copy(pstSlot->acUid, sizeof(pstSlot->acUid), pcUid);
    bf_str_copy(pstSlot->acProjUid, sizeof(pstSlot->acProjUid), pcProjUid);
    g_u32PrivCacheHead = (g_u32PrivCacheHead + 1u) % BF_SYNC_PRIV_CACHE_MAX;
  }
  dm_mutex_unlock(&g_stPrivMu);
}

static bool_t sync__priv_cache_get(dm_in const char *pcType, dm_in const char *pcUid,
                                   dm_out char *pcProjUidOut, dm_in size_t uCap)
{
  uint32 u32I = 0u;

  if ((NULL == pcType) || (NULL == pcUid) || (NULL == pcProjUidOut) || (0u == uCap) ||
      (DM_FALSE == g_bPrivMuInit))
  {
    return DM_FALSE;
  }
  dm_mutex_lock(&g_stPrivMu);
  for (u32I = 0u; u32I < BF_SYNC_PRIV_CACHE_MAX; u32I++)
  {
    if ((DM_TRUE == g_astPrivCache[u32I].bUsed) &&
        (0 == strcmp(g_astPrivCache[u32I].acType, pcType)) &&
        (0 == strcmp(g_astPrivCache[u32I].acUid, pcUid)))
    {
      bf_str_copy(pcProjUidOut, uCap, g_astPrivCache[u32I].acProjUid);
      dm_mutex_unlock(&g_stPrivMu);
      return ('\0' != pcProjUidOut[0]) ? DM_TRUE : DM_FALSE;
    }
  }
  dm_mutex_unlock(&g_stPrivMu);
  return DM_FALSE;
}

bool_t sync__entity_is_project_scoped(dm_in const bf__sync_entity_st *pstEnt)
{
  uint32 u32I = 0u;

  if (NULL == pstEnt)
  {
    return DM_FALSE;
  }
  if (DM_TRUE == pstEnt->stReg.bProjectScoped)
  {
    return DM_TRUE;
  }
  for (u32I = 0u;
       u32I < (uint32)(sizeof(g_apcProjectScopedTypes) / sizeof(g_apcProjectScopedTypes[0]));
       u32I++)
  {
    if (0 == strcmp(pstEnt->acType, g_apcProjectScopedTypes[u32I]))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t sync__extract_proj_uid_json(dm_in const char *pcJson, dm_out char *pcOut,
                                          dm_in size_t uCap)
{
  size_t uLen = 0u;
  size_t uVS = 0u;
  size_t uVE = 0u;
  size_t uDecLen = 0u;

  if ((NULL == pcJson) || ('\0' == pcJson[0]) || (NULL == pcOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  uLen = strlen(pcJson);
  if (!sync__extract_field_raw(pcJson, uLen, "proj_uid", &uVS, &uVE))
  {
    return DM_FALSE;
  }
  if ((uVE <= (uVS + 2u)) || ('"' != pcJson[uVS]) || ('"' != pcJson[uVE - 1u]))
  {
    return DM_FALSE;
  }
  if (!sync__json_unescape_str(pcJson + uVS + 1u, (uVE - uVS) - 2u, pcOut, uCap, &uDecLen))
  {
    pcOut[0] = '\0';
    return DM_FALSE;
  }
  return (uDecLen > 0u) ? DM_TRUE : DM_FALSE;
}

bool_t sync__resolve_entity_proj_uid_db(dm_in dm_db_st *pstDb,
                                        dm_in const bf__sync_entity_st *pstEnt,
                                        dm_in const char *pcUid, dm_in const char *pcJsonOpt,
                                        dm_out char *pcProjUidOut, dm_in size_t uCap)
{
  if ((NULL == pstEnt) || (NULL == pcUid) || ('\0' == pcUid[0]) || (NULL == pcProjUidOut) ||
      (0u == uCap))
  {
    return DM_FALSE;
  }
  pcProjUidOut[0] = '\0';

  if (0 == strcmp(pstEnt->acType, "proj"))
  {
    bf_str_copy(pcProjUidOut, uCap, pcUid);
    sync__priv_cache_put(pstEnt->acType, pcUid, pcProjUidOut);
    return DM_TRUE;
  }
  if (DM_TRUE == sync__extract_proj_uid_json(pcJsonOpt, pcProjUidOut, uCap))
  {
    sync__priv_cache_put(pstEnt->acType, pcUid, pcProjUidOut);
    return DM_TRUE;
  }
  if ((NULL != pstEnt->stReg.pfResolveProjUid) &&
      (DM_TRUE == pstEnt->stReg.pfResolveProjUid(pstDb, pcUid, pcJsonOpt, pcProjUidOut, uCap,
                                                 pstEnt->stReg.pvCtx)) &&
      ('\0' != pcProjUidOut[0]))
  {
    sync__priv_cache_put(pstEnt->acType, pcUid, pcProjUidOut);
    return DM_TRUE;
  }
  return sync__priv_cache_get(pstEnt->acType, pcUid, pcProjUidOut, uCap);
}

static bool_t sync__db_policy_allows_proj(dm_in dm_db_st *pstDb, dm_in const char *pcProjUid)
{
  dm_stmt_st *pstChk = NULL;
  dm_stmt_st *pstS = NULL;
  bool_t bHasTbl = DM_FALSE;
  bool_t bAllowed = DM_TRUE;

  if ((NULL == pstDb) || (NULL == pcProjUid) || ('\0' == pcProjUid[0]))
  {
    return DM_TRUE;
  }
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT 1 FROM sqlite_master WHERE type='table' AND "
                          "name='dev_proj_sync_policy';",
                          &pstChk))
  {
    return DM_TRUE;
  }
  bHasTbl = (DM_DB_ROW == dm_db_step(pstChk)) ? DM_TRUE : DM_FALSE;
  dm_db_finalize(pstChk);
  if (DM_FALSE == bHasTbl)
  {
    return DM_TRUE;
  }
  if (DM_OK !=
      dm_db_prep(pstDb, "SELECT sync_enabled FROM dev_proj_sync_policy WHERE proj_uid=?1;", &pstS))
  {
    return DM_TRUE;
  }
  (void)dm_db_bind_text(pstS, 1, pcProjUid, -1);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    bAllowed = (0 != dm_db_col_int(pstS, 0)) ? DM_TRUE : DM_FALSE;
  }
  dm_db_finalize(pstS);
  return bAllowed;
}

bool_t sync__proj_gate_allow_db(dm_in dm_db_st *pstDb, dm_in const bf__sync_entity_st *pstEnt,
                                dm_in const char *pcUid, dm_in const char *pcJsonOpt)
{
  char acProjUid[BF_SYNC_PROJ_UID_CAP];

  if ((NULL == pstEnt) || (DM_FALSE == sync__entity_is_project_scoped(pstEnt)))
  {
    return DM_TRUE;
  }
  memset(acProjUid, 0, sizeof(acProjUid));
  if (DM_FALSE == sync__resolve_entity_proj_uid_db(pstDb, pstEnt, pcUid, pcJsonOpt, acProjUid,
                                                   sizeof(acProjUid)))
  {
    return DM_TRUE;
  }
  if (DM_FALSE == sync__tr_is_proj_enabled(acProjUid))
  {
    return DM_FALSE;
  }
  if (DM_FALSE == sync__tr_is_running())
  {
    return sync__db_policy_allows_proj(pstDb, acProjUid);
  }
  return DM_TRUE;
}
