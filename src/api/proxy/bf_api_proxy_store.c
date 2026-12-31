/**
 ******************************************************************************
 * @file    bf_api_proxy_store.c
 * @brief   api/proxy 3 张独占表幂等迁移、后台 DB 串行持久化与上游 URL 安全校验。
 *          - 独占表：proxy_config / proxy_upstream / proxy_req_log（BF-ARCH-02）；
 *          - 运行期写库一律经 dm_db_submit 投递后台 DB 线程，0 主线程阻塞（BF-ARCH-05）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.proxy.store"

#include "bf_api_proxy_priv.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <stdio.h>
#include <string.h>

static const char *const g_apcProxyMigrations[] = {
    "CREATE TABLE IF NOT EXISTS proxy_config ("
    "  id                     INTEGER PRIMARY KEY CHECK (id = 1),"
    "  enabled                INTEGER NOT NULL DEFAULT 0,"
    "  listen_port            INTEGER NOT NULL DEFAULT 0,"
    "  default_cb_fails       INTEGER NOT NULL DEFAULT 3,"
    "  default_cb_cooldown_ms INTEGER NOT NULL DEFAULT 30000,"
    "  failover_on_429        INTEGER NOT NULL DEFAULT 1,"
    "  failover_on_5xx        INTEGER NOT NULL DEFAULT 1,"
    "  max_failover_hops      INTEGER NOT NULL DEFAULT 3,"
    "  protocol_bridge_on     INTEGER NOT NULL DEFAULT 0,"
    "  config_epoch           INTEGER NOT NULL DEFAULT 1,"
    "  updated_ms             INTEGER NOT NULL"
    ");"
    "CREATE TABLE IF NOT EXISTS proxy_upstream ("
    "  id              INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  vendor          TEXT    NOT NULL,"
    "  name            TEXT    NOT NULL,"
    "  base_url        TEXT    NOT NULL,"
    "  auth_mode       TEXT    NOT NULL DEFAULT 'bearer',"
    "  secret_ref      TEXT    NOT NULL DEFAULT '',"
    "  priority        INTEGER NOT NULL DEFAULT 100,"
    "  weight          INTEGER NOT NULL DEFAULT 100,"
    "  cb_fails        INTEGER NOT NULL DEFAULT 3,"
    "  cb_cooldown_ms  INTEGER NOT NULL DEFAULT 30000,"
    "  model_map_json  TEXT    NOT NULL DEFAULT '{}',"
    "  bridge_mode     TEXT    NOT NULL DEFAULT 'none',"
    "  enabled         INTEGER NOT NULL DEFAULT 1,"
    "  updated_ms      INTEGER NOT NULL,"
    "  UNIQUE (vendor, name)"
    ");"
    "CREATE TABLE IF NOT EXISTS proxy_req_log ("
    "  id              INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  vendor          TEXT    NOT NULL,"
    "  upstream_id     INTEGER NOT NULL,"
    "  http_status     INTEGER NOT NULL,"
    "  ttft_ms         INTEGER NOT NULL DEFAULT 0,"
    "  total_ms        INTEGER NOT NULL DEFAULT 0,"
    "  err_code        INTEGER NOT NULL DEFAULT 0,"
    "  created_ms      INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_proxy_req_log_time ON proxy_req_log (created_ms DESC);",
    "ALTER TABLE proxy_config ADD COLUMN outbound_url TEXT NOT NULL DEFAULT '';"
    "ALTER TABLE proxy_config ADD COLUMN outbound_user TEXT NOT NULL DEFAULT '';"
    "ALTER TABLE proxy_config ADD COLUMN outbound_secret_ref TEXT NOT NULL DEFAULT '';"
    "ALTER TABLE proxy_config ADD COLUMN outbound_no_proxy TEXT NOT NULL DEFAULT '';",
    "ALTER TABLE proxy_config ADD COLUMN legacy_provider_migrated INTEGER NOT NULL DEFAULT 0;",
    "ALTER TABLE proxy_upstream ADD COLUMN allow_self_signed INTEGER NOT NULL DEFAULT 0;",
    "ALTER TABLE proxy_upstream ADD COLUMN protocol TEXT NOT NULL DEFAULT '';",
    "ALTER TABLE proxy_upstream ADD COLUMN template_id TEXT NOT NULL DEFAULT '';",
};

int bf__proxy_store_migrate_init(dm_in dm_db_st *pstDb)
{
  if (NULL == pstDb)
  {
    return DM_OK;
  }
  return dm_db_migrate(pstDb, "api_proxy", g_apcProxyMigrations,
                       (uint32)ARRAY_SIZE(g_apcProxyMigrations));
}

static bool_t proxy__has_upstream_url(dm_in const bf_proxy_state_st *pstSt,
                                      dm_in const char *pcBaseUrl)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_PROXY_UPSTREAM_MAX; u32I++)
  {
    if ((DM_TRUE == pstSt->astUpstreams[u32I].bUsed) &&
        (0 == bf__proxy_strcasecmp(pstSt->astUpstreams[u32I].stPub.acBaseUrl, pcBaseUrl)))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t proxy__has_upstream_name(dm_in const bf_proxy_state_st *pstSt,
                                       dm_in const char *pcVendor, dm_in const char *pcName)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_PROXY_UPSTREAM_MAX; u32I++)
  {
    if ((DM_TRUE == pstSt->astUpstreams[u32I].bUsed) &&
        (0 == strcmp(pstSt->astUpstreams[u32I].stPub.acVendor, pcVendor)) &&
        (0 == strcmp(pstSt->astUpstreams[u32I].stPub.acName, pcName)))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void proxy__migrate_legacy_providers_init(dm_in dm_db_st *pstDb,
                                                 dm_io bf_proxy_state_st *pstSt,
                                                 dm_io int64 *pi64MaxID)
{
  bf_acct_provider_item_st *pastLeg = NULL;
  uint32 u32LegCnt = 0u;
  uint32 u32I = 0u;
  int64 i64Now = bf_now_utc_ms();
  dm_stmt_st *pstMark = NULL;

  pastLeg = (bf_acct_provider_item_st *)dm_calloc_tag(BF_PROXY_UPSTREAM_MAX, sizeof(*pastLeg),
                                                      DM_MEM_TAG_SCENARIO);
  if (NULL == pastLeg)
  {
    return;
  }
  if (DM_OK ==
      catalog_legacy_providers_snapshot_db(pstDb, pastLeg, BF_PROXY_UPSTREAM_MAX, &u32LegCnt))
  {
    for (u32I = 0u; u32I < u32LegCnt; u32I++)
    {
      const bf_acct_provider_item_st *pstL = &pastLeg[u32I];
      bf_proxy_upstream_slot_st *pstSlot = NULL;
      uint32 u32S = 0u;
      char acName[128];
      dm_stmt_st *pstIns = NULL;

      if (('\0' == pstL->acBaseUrl[0]) || ('\0' == pstL->acSecretRef[0]) ||
          (DM_TRUE == proxy__has_upstream_url(pstSt, pstL->acBaseUrl)) ||
          (DM_OK != bf_proxy_validate_upstream_url(pstL->acBaseUrl, 0u)))
      {
        continue;
      }
      for (u32S = 0u; u32S < BF_PROXY_UPSTREAM_MAX; u32S++)
      {
        if (DM_FALSE == pstSt->astUpstreams[u32S].bUsed)
        {
          pstSlot = &pstSt->astUpstreams[u32S];
          break;
        }
      }
      if (NULL == pstSlot)
      {
        break;
      }
      (void)snprintf(acName, sizeof(acName), "[迁移] %s",
                     ('\0' != pstL->acName[0]) ? pstL->acName : pstL->acVendor);
      if (DM_TRUE == proxy__has_upstream_name(pstSt, pstL->acVendor, acName))
      {
        (void)snprintf(acName, sizeof(acName), "[迁移] %s #%lld",
                       ('\0' != pstL->acName[0]) ? pstL->acName : pstL->acVendor,
                       (long long)pstL->i64ProviderID);
      }

      memset(pstSlot, 0, sizeof(*pstSlot));
      pstSlot->bUsed = DM_TRUE;
      pstSlot->stPub.i64ID = (*pi64MaxID) + 1;
      (*pi64MaxID)++;
      bf_str_copy(pstSlot->stPub.acVendor, sizeof(pstSlot->stPub.acVendor), pstL->acVendor);
      bf_str_copy(pstSlot->stPub.acName, sizeof(pstSlot->stPub.acName), acName);
      bf_str_copy(pstSlot->stPub.acBaseUrl, sizeof(pstSlot->stPub.acBaseUrl), pstL->acBaseUrl);
      pstSlot->stPub.eAuthMode = (0 == bf__proxy_strcasecmp(pstL->acVendor, "claude"))
                                     ? BF_PROXY_AUTH_X_API_KEY
                                     : BF_PROXY_AUTH_BEARER;
      bf_str_copy(pstSlot->stPub.acSecretRef, sizeof(pstSlot->stPub.acSecretRef),
                  pstL->acSecretRef);
      pstSlot->stPub.bHasSecret = DM_TRUE;
      {
        size_t uSecLen = 0u;
        (void)gate_vault_fetch_for_fill(pstL->acSecretRef, pstSlot->acSecretPlain,
                                        sizeof(pstSlot->acSecretPlain), &uSecLen);
      }
      pstSlot->stPub.i32Priority = 100;
      pstSlot->stPub.i32Weight = 100;
      pstSlot->stPub.u32CbFails = 3u;
      pstSlot->stPub.u32CbCooldownMs = 30000u;
      bf_str_copy(pstSlot->stPub.acModelMapJson, sizeof(pstSlot->stPub.acModelMapJson), "{}");
      pstSlot->stPub.eBridgeMode = BF_PROXY_BRIDGE_NONE;
      pstSlot->stPub.bEnabled = DM_FALSE;
      pstSlot->stPub.i64UpdatedMs = i64Now;
      pstSlot->stPub.eCbState = BF_PROXY_CB_CLOSED;

      if (DM_OK ==
          dm_db_prep(pstDb,
                     "INSERT OR IGNORE INTO proxy_upstream (id, vendor, name, base_url, "
                     "auth_mode, secret_ref, priority, weight, cb_fails, cb_cooldown_ms, "
                     "model_map_json, bridge_mode, enabled, allow_self_signed, updated_ms) "
                     "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 0, 0, ?);",
                     &pstIns))
      {
        (void)dm_db_bind_int64(pstIns, 1, pstSlot->stPub.i64ID);
        (void)dm_db_bind_text(pstIns, 2, pstSlot->stPub.acVendor, -1);
        (void)dm_db_bind_text(pstIns, 3, pstSlot->stPub.acName, -1);
        (void)dm_db_bind_text(pstIns, 4, pstSlot->stPub.acBaseUrl, -1);
        (void)dm_db_bind_text(pstIns, 5, bf__proxy_auth_mode_str(pstSlot->stPub.eAuthMode), -1);
        (void)dm_db_bind_text(pstIns, 6, pstSlot->stPub.acSecretRef, -1);
        (void)dm_db_bind_int(pstIns, 7, (int)pstSlot->stPub.i32Priority);
        (void)dm_db_bind_int(pstIns, 8, (int)pstSlot->stPub.i32Weight);
        (void)dm_db_bind_int(pstIns, 9, (int)pstSlot->stPub.u32CbFails);
        (void)dm_db_bind_int(pstIns, 10, (int)pstSlot->stPub.u32CbCooldownMs);
        (void)dm_db_bind_text(pstIns, 11, pstSlot->stPub.acModelMapJson, -1);
        (void)dm_db_bind_text(pstIns, 12, bf__proxy_bridge_mode_str(pstSlot->stPub.eBridgeMode),
                              -1);
        (void)dm_db_bind_int64(pstIns, 13, pstSlot->stPub.i64UpdatedMs);
        (void)dm_db_step(pstIns);
        dm_db_finalize(pstIns);
      }
    }
  }
  dm_free_tag(pastLeg);

  if (DM_OK == dm_db_prep(pstDb,
                          "INSERT INTO proxy_config (id, updated_ms, legacy_provider_migrated) "
                          "VALUES (1, ?, 1) ON CONFLICT(id) DO UPDATE SET "
                          "legacy_provider_migrated=1;",
                          &pstMark))
  {
    (void)dm_db_bind_int64(pstMark, 1, i64Now);
    (void)dm_db_step(pstMark);
    dm_db_finalize(pstMark);
  }
}

int bf__proxy_store_load_init(dm_in dm_db_st *pstDb, dm_io bf_proxy_state_st *pstSt)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;
  int64 i64MaxID = 0;
  int iLegacyMigrated = 0;

  if ((NULL == pstDb) || (NULL == pstSt))
  {
    return DM_OK;
  }

  /* 1. Load singleton proxy_config (id = 1) */
  iRc = dm_db_prep(pstDb,
                   "SELECT enabled, listen_port, default_cb_fails, default_cb_cooldown_ms, "
                   "failover_on_429, failover_on_5xx, max_failover_hops, protocol_bridge_on, "
                   "config_epoch, updated_ms, outbound_url, outbound_user, outbound_secret_ref, "
                   "outbound_no_proxy, legacy_provider_migrated FROM proxy_config WHERE id = 1",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    const char *pcOutUrl = NULL;
    const char *pcOutRef = NULL;
    pstSt->stCfg.bEnabled = (0 != dm_db_col_int(pstStmt, 0)) ? DM_TRUE : DM_FALSE;
    pstSt->stCfg.u16ListenPort = (uint16)dm_db_col_int(pstStmt, 1);
    pstSt->stCfg.u32DefaultCbFails = (uint32)dm_db_col_int(pstStmt, 2);
    pstSt->stCfg.u32DefaultCbCooldownMs = (uint32)dm_db_col_int(pstStmt, 3);
    pstSt->stCfg.bFailoverOn429 = (0 != dm_db_col_int(pstStmt, 4)) ? DM_TRUE : DM_FALSE;
    pstSt->stCfg.bFailoverOn5xx = (0 != dm_db_col_int(pstStmt, 5)) ? DM_TRUE : DM_FALSE;
    pstSt->stCfg.u32MaxFailoverHops = (uint32)dm_db_col_int(pstStmt, 6);
    pstSt->stCfg.bProtocolBridgeOn = (0 != dm_db_col_int(pstStmt, 7)) ? DM_TRUE : DM_FALSE;
    pstSt->stCfg.i64ConfigEpoch = dm_db_col_int64(pstStmt, 8);
    pstSt->stCfg.i64UpdatedMs = dm_db_col_int64(pstStmt, 9);
    pcOutUrl = dm_db_col_text(pstStmt, 10);
    bf_str_copy(pstSt->stOutbound.acUrl, sizeof(pstSt->stOutbound.acUrl), pcOutUrl);
    bf_str_copy(pstSt->stOutbound.acUser, sizeof(pstSt->stOutbound.acUser),
                dm_db_col_text(pstStmt, 11));
    pcOutRef = dm_db_col_text(pstStmt, 12);
    bf_str_copy(pstSt->stOutbound.acSecretRefID, sizeof(pstSt->stOutbound.acSecretRefID), pcOutRef);
    bf_str_copy(pstSt->stOutbound.acNoProxy, sizeof(pstSt->stOutbound.acNoProxy),
                dm_db_col_text(pstStmt, 13));
    pstSt->stOutbound.bConfigured =
        ((NULL != pcOutUrl) && ('\0' != pcOutUrl[0])) ? DM_TRUE : DM_FALSE;
    pstSt->stOutbound.bHasPassword =
        ((NULL != pcOutRef) && ('\0' != pcOutRef[0])) ? DM_TRUE : DM_FALSE;
    pstSt->stOutbound.i64UpdatedMs = pstSt->stCfg.i64UpdatedMs;
    iLegacyMigrated = dm_db_col_int(pstStmt, 14);
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  /* 2. Load proxy_upstream rows (max 64) */
  iRc = dm_db_prep(pstDb,
                   "SELECT id, vendor, name, base_url, auth_mode, secret_ref, priority, weight, "
                   "cb_fails, cb_cooldown_ms, model_map_json, bridge_mode, enabled, updated_ms, "
                   "allow_self_signed, protocol, template_id FROM proxy_upstream "
                   "ORDER BY priority ASC, id ASC LIMIT 64",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  {
    uint32 u32Idx = 0u;
    while ((DM_DB_ROW == dm_db_step(pstStmt)) && (u32Idx < BF_PROXY_UPSTREAM_MAX))
    {
      bf_proxy_upstream_slot_st *pstSlot = &pstSt->astUpstreams[u32Idx];
      const char *pcRef = NULL;

      memset(pstSlot, 0, sizeof(*pstSlot));
      pstSlot->bUsed = DM_TRUE;
      pstSlot->stPub.i64ID = dm_db_col_int64(pstStmt, 0);
      bf_str_copy(pstSlot->stPub.acVendor, sizeof(pstSlot->stPub.acVendor),
                  dm_db_col_text(pstStmt, 1));
      bf_str_copy(pstSlot->stPub.acName, sizeof(pstSlot->stPub.acName), dm_db_col_text(pstStmt, 2));
      bf_str_copy(pstSlot->stPub.acBaseUrl, sizeof(pstSlot->stPub.acBaseUrl),
                  dm_db_col_text(pstStmt, 3));
      pstSlot->stPub.eAuthMode = bf__proxy_auth_mode_parse(dm_db_col_text(pstStmt, 4));
      pcRef = dm_db_col_text(pstStmt, 5);
      bf_str_copy(pstSlot->stPub.acSecretRef, sizeof(pstSlot->stPub.acSecretRef), pcRef);
      pstSlot->stPub.bHasSecret = ((NULL != pcRef) && ('\0' != pcRef[0])) ? DM_TRUE : DM_FALSE;
      if ((NULL != pcRef) && ('\0' != pcRef[0]))
      {
        size_t uSecLen = 0u;
        if (DM_OK == gate_vault_fetch_for_fill(pcRef, pstSlot->acSecretPlain,
                                               sizeof(pstSlot->acSecretPlain), &uSecLen))
        {
          pstSlot->stPub.bHasSecret = (uSecLen > 0u) ? DM_TRUE : DM_FALSE;
        }
      }
      pstSlot->stPub.i32Priority = (int32)dm_db_col_int(pstStmt, 6);
      pstSlot->stPub.i32Weight = (int32)dm_db_col_int(pstStmt, 7);
      pstSlot->stPub.u32CbFails = (uint32)dm_db_col_int(pstStmt, 8);
      pstSlot->stPub.u32CbCooldownMs = (uint32)dm_db_col_int(pstStmt, 9);
      bf_str_copy(pstSlot->stPub.acModelMapJson, sizeof(pstSlot->stPub.acModelMapJson),
                  dm_db_col_text(pstStmt, 10));
      pstSlot->stPub.eBridgeMode = bf__proxy_bridge_mode_parse(dm_db_col_text(pstStmt, 11));
      pstSlot->stPub.bEnabled = (0 != dm_db_col_int(pstStmt, 12)) ? DM_TRUE : DM_FALSE;
      pstSlot->stPub.i64UpdatedMs = dm_db_col_int64(pstStmt, 13);
      pstSlot->stPub.bAllowSelfSigned = (0 != dm_db_col_int(pstStmt, 14)) ? DM_TRUE : DM_FALSE;
      bf_str_copy(pstSlot->stPub.acProtocol, sizeof(pstSlot->stPub.acProtocol),
                  dm_db_col_text(pstStmt, 15));
      bf_str_copy(pstSlot->stPub.acTemplateID, sizeof(pstSlot->stPub.acTemplateID),
                  dm_db_col_text(pstStmt, 16));
      pstSlot->stPub.eCbState = BF_PROXY_CB_CLOSED;
      if (pstSlot->stPub.i64ID > i64MaxID)
      {
        i64MaxID = pstSlot->stPub.i64ID;
      }
      u32Idx++;
    }
  }
  dm_db_finalize(pstStmt);
  if (0 == iLegacyMigrated)
  {
    proxy__migrate_legacy_providers_init(pstDb, pstSt, &i64MaxID);
  }
  pstSt->i64NextUpstreamID = i64MaxID + 1;
  return DM_OK;
}

/* ==================== Async DB Persistence Jobs ==================== */

typedef struct proxy_outbound_job
{
  uint32 u32Epoch;
  bf_proxy_outbound_cfg_st stOut;
  bf_proxy_done_cb pfDone;
  void *pvUser;
} proxy_outbound_job_st;

static int proxy__outbound_save_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  proxy_outbound_job_st *pstJ = (proxy_outbound_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  iRc = dm_db_prep(pstDb,
                   "INSERT INTO proxy_config (id, updated_ms, outbound_url, outbound_user, "
                   "outbound_secret_ref, outbound_no_proxy) "
                   "VALUES (1, ?, ?, ?, ?, ?) "
                   "ON CONFLICT(id) DO UPDATE SET "
                   "outbound_url=excluded.outbound_url, outbound_user=excluded.outbound_user, "
                   "outbound_secret_ref=excluded.outbound_secret_ref, "
                   "outbound_no_proxy=excluded.outbound_no_proxy, updated_ms=excluded.updated_ms",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->stOut.i64UpdatedMs);
  (void)dm_db_bind_text(pstStmt, 2, pstJ->stOut.acUrl, -1);
  (void)dm_db_bind_text(pstStmt, 3, pstJ->stOut.acUser, -1);
  (void)dm_db_bind_text(pstStmt, 4, pstJ->stOut.acSecretRefID, -1);
  (void)dm_db_bind_text(pstStmt, 5, pstJ->stOut.acNoProxy, -1);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return (DM_DB_DONE == iRc) ? DM_OK : iRc;
}

static void proxy__outbound_save_done(dm_in int iRc, dm_io void *pvUser)
{
  proxy_outbound_job_st *pstJ = (proxy_outbound_job_st *)pvUser;
  uint32 u32Epoch = pstJ->u32Epoch;
  bf_proxy_done_cb pfDone = pstJ->pfDone;
  void *pvCbUser = pstJ->pvUser;
  dm_free_tag(pstJ);
  if ((NULL != pfDone) && (u32Epoch == bf__proxy_epoch_get()))
  {
    pfDone(iRc, pvCbUser);
  }
}

int bf__proxy_store_save_outbound_async(dm_in const bf_proxy_outbound_cfg_st *pstCfg,
                                        dm_in bf_proxy_done_cb pfDone, dm_io void *pvUser)
{
  proxy_outbound_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (NULL == pstCfg)
  {
    return DM_INVALID;
  }
  if (DM_TRUE == bf__proxy_state()->bStopping)
  {
    return DM_BUSY;
  }
  pstJ = (proxy_outbound_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->u32Epoch = bf__proxy_epoch_get();
  pstJ->stOut = *pstCfg;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(proxy__outbound_save_db_job, proxy__outbound_save_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    if ((DM_LINK_ERR_STATE == iRc) || (DM_NOT_FOUND == iRc))
    {
      if (NULL != pfDone)
      {
        pfDone(DM_OK, pvUser);
      }
      return DM_OK;
    }
  }
  return iRc;
}

typedef struct proxy_cfg_job
{
  uint32 u32Epoch;
  bf_proxy_config_st stCfg;
  bf_proxy_done_cb pfDone;
  void *pvUser;
} proxy_cfg_job_st;

static int proxy__cfg_save_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  proxy_cfg_job_st *pstJ = (proxy_cfg_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO proxy_config (id, enabled, listen_port, default_cb_fails, "
      "default_cb_cooldown_ms, failover_on_429, failover_on_5xx, max_failover_hops, "
      "protocol_bridge_on, config_epoch, updated_ms) "
      "VALUES (1, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
      "ON CONFLICT(id) DO UPDATE SET "
      "enabled=excluded.enabled, listen_port=excluded.listen_port, "
      "default_cb_fails=excluded.default_cb_fails, "
      "default_cb_cooldown_ms=excluded.default_cb_cooldown_ms, "
      "failover_on_429=excluded.failover_on_429, failover_on_5xx=excluded.failover_on_5xx, "
      "max_failover_hops=excluded.max_failover_hops, "
      "protocol_bridge_on=excluded.protocol_bridge_on, "
      "config_epoch=excluded.config_epoch, updated_ms=excluded.updated_ms",
      &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int(pstStmt, 1, (DM_TRUE == pstJ->stCfg.bEnabled) ? 1 : 0);
  (void)dm_db_bind_int(pstStmt, 2, (int)pstJ->stCfg.u16ListenPort);
  (void)dm_db_bind_int(pstStmt, 3, (int)pstJ->stCfg.u32DefaultCbFails);
  (void)dm_db_bind_int(pstStmt, 4, (int)pstJ->stCfg.u32DefaultCbCooldownMs);
  (void)dm_db_bind_int(pstStmt, 5, (DM_TRUE == pstJ->stCfg.bFailoverOn429) ? 1 : 0);
  (void)dm_db_bind_int(pstStmt, 6, (DM_TRUE == pstJ->stCfg.bFailoverOn5xx) ? 1 : 0);
  (void)dm_db_bind_int(pstStmt, 7, (int)pstJ->stCfg.u32MaxFailoverHops);
  (void)dm_db_bind_int(pstStmt, 8, (DM_TRUE == pstJ->stCfg.bProtocolBridgeOn) ? 1 : 0);
  (void)dm_db_bind_int64(pstStmt, 9, pstJ->stCfg.i64ConfigEpoch);
  (void)dm_db_bind_int64(pstStmt, 10, pstJ->stCfg.i64UpdatedMs);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return (DM_DB_DONE == iRc) ? DM_OK : iRc;
}

static void proxy__cfg_save_done(dm_in int iRc, dm_io void *pvUser)
{
  proxy_cfg_job_st *pstJ = (proxy_cfg_job_st *)pvUser;
  uint32 u32Epoch = pstJ->u32Epoch;
  bf_proxy_done_cb pfDone = pstJ->pfDone;
  void *pvCbUser = pstJ->pvUser;
  dm_free_tag(pstJ);
  if ((NULL != pfDone) && (u32Epoch == bf__proxy_epoch_get()))
  {
    pfDone(iRc, pvCbUser);
  }
}

int bf__proxy_store_save_config_async(dm_in const bf_proxy_config_st *pstCfg,
                                      dm_in bf_proxy_done_cb pfDone, dm_io void *pvUser)
{
  proxy_cfg_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (DM_TRUE == bf__proxy_state()->bStopping)
  {
    return DM_BUSY;
  }
  pstJ = (proxy_cfg_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->u32Epoch = bf__proxy_epoch_get();
  pstJ->stCfg = *pstCfg;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(proxy__cfg_save_db_job, proxy__cfg_save_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    /* Allow in-memory tests without open DB */
    if ((DM_LINK_ERR_STATE == iRc) || (DM_NOT_FOUND == iRc))
    {
      if (NULL != pfDone)
      {
        pfDone(DM_OK, pvUser);
      }
      return DM_OK;
    }
  }
  return iRc;
}

typedef struct proxy_up_job
{
  uint32 u32Epoch;
  bf_proxy_upstream_st stUp;
  bf_proxy_done_cb pfDone;
  void *pvUser;
} proxy_up_job_st;

static int proxy__up_upsert_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  proxy_up_job_st *pstJ = (proxy_up_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO proxy_upstream (id, vendor, name, base_url, auth_mode, secret_ref, "
      "priority, weight, cb_fails, cb_cooldown_ms, model_map_json, bridge_mode, "
      "enabled, allow_self_signed, updated_ms, protocol, template_id) "
      "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
      "ON CONFLICT(id) DO UPDATE SET "
      "vendor=excluded.vendor, name=excluded.name, "
      "base_url=excluded.base_url, auth_mode=excluded.auth_mode, "
      "secret_ref=excluded.secret_ref, priority=excluded.priority, weight=excluded.weight, "
      "cb_fails=excluded.cb_fails, cb_cooldown_ms=excluded.cb_cooldown_ms, "
      "model_map_json=excluded.model_map_json, bridge_mode=excluded.bridge_mode, "
      "enabled=excluded.enabled, allow_self_signed=excluded.allow_self_signed, "
      "updated_ms=excluded.updated_ms, protocol=excluded.protocol, "
      "template_id=excluded.template_id",
      &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->stUp.i64ID);
  (void)dm_db_bind_text(pstStmt, 2, pstJ->stUp.acVendor, -1);
  (void)dm_db_bind_text(pstStmt, 3, pstJ->stUp.acName, -1);
  (void)dm_db_bind_text(pstStmt, 4, pstJ->stUp.acBaseUrl, -1);
  (void)dm_db_bind_text(pstStmt, 5, bf__proxy_auth_mode_str(pstJ->stUp.eAuthMode), -1);
  (void)dm_db_bind_text(pstStmt, 6, pstJ->stUp.acSecretRef, -1);
  (void)dm_db_bind_int(pstStmt, 7, (int)pstJ->stUp.i32Priority);
  (void)dm_db_bind_int(pstStmt, 8, (int)pstJ->stUp.i32Weight);
  (void)dm_db_bind_int(pstStmt, 9, (int)pstJ->stUp.u32CbFails);
  (void)dm_db_bind_int(pstStmt, 10, (int)pstJ->stUp.u32CbCooldownMs);
  (void)dm_db_bind_text(pstStmt, 11, pstJ->stUp.acModelMapJson, -1);
  (void)dm_db_bind_text(pstStmt, 12, bf__proxy_bridge_mode_str(pstJ->stUp.eBridgeMode), -1);
  (void)dm_db_bind_int(pstStmt, 13, (DM_TRUE == pstJ->stUp.bEnabled) ? 1 : 0);
  (void)dm_db_bind_int(pstStmt, 14, (DM_TRUE == pstJ->stUp.bAllowSelfSigned) ? 1 : 0);
  (void)dm_db_bind_int64(pstStmt, 15, pstJ->stUp.i64UpdatedMs);
  (void)dm_db_bind_text(pstStmt, 16, pstJ->stUp.acProtocol, -1);
  (void)dm_db_bind_text(pstStmt, 17, pstJ->stUp.acTemplateID, -1);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return (DM_DB_DONE == iRc) ? DM_OK : iRc;
}

static void proxy__up_upsert_done(dm_in int iRc, dm_io void *pvUser)
{
  proxy_up_job_st *pstJ = (proxy_up_job_st *)pvUser;
  uint32 u32Epoch = pstJ->u32Epoch;
  bf_proxy_done_cb pfDone = pstJ->pfDone;
  void *pvCbUser = pstJ->pvUser;
  dm_free_tag(pstJ);
  if ((NULL != pfDone) && (u32Epoch == bf__proxy_epoch_get()))
  {
    pfDone(iRc, pvCbUser);
  }
}

int bf__proxy_store_upsert_upstream_async(dm_in const bf_proxy_upstream_st *pstUp,
                                          dm_in bf_proxy_done_cb pfDone, dm_io void *pvUser)
{
  proxy_up_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (DM_TRUE == bf__proxy_state()->bStopping)
  {
    return DM_BUSY;
  }
  pstJ = (proxy_up_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->u32Epoch = bf__proxy_epoch_get();
  pstJ->stUp = *pstUp;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(proxy__up_upsert_db_job, proxy__up_upsert_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    if ((DM_LINK_ERR_STATE == iRc) || (DM_NOT_FOUND == iRc))
    {
      if (NULL != pfDone)
      {
        pfDone(DM_OK, pvUser);
      }
      return DM_OK;
    }
  }
  return iRc;
}

typedef struct proxy_del_job
{
  uint32 u32Epoch;
  int64 i64ID;
  bf_proxy_done_cb pfDone;
  void *pvUser;
} proxy_del_job_st;

static int proxy__up_del_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  proxy_del_job_st *pstJ = (proxy_del_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  iRc = dm_db_prep(pstDb, "DELETE FROM proxy_upstream WHERE id = ?", &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return (DM_DB_DONE == iRc) ? DM_OK : iRc;
}

static void proxy__up_del_done(dm_in int iRc, dm_io void *pvUser)
{
  proxy_del_job_st *pstJ = (proxy_del_job_st *)pvUser;
  uint32 u32Epoch = pstJ->u32Epoch;
  bf_proxy_done_cb pfDone = pstJ->pfDone;
  void *pvCbUser = pstJ->pvUser;
  dm_free_tag(pstJ);
  if ((NULL != pfDone) && (u32Epoch == bf__proxy_epoch_get()))
  {
    pfDone(iRc, pvCbUser);
  }
}

int bf__proxy_store_delete_upstream_async(dm_in int64 i64ID, dm_in bf_proxy_done_cb pfDone,
                                          dm_io void *pvUser)
{
  proxy_del_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (DM_TRUE == bf__proxy_state()->bStopping)
  {
    return DM_BUSY;
  }
  pstJ = (proxy_del_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->u32Epoch = bf__proxy_epoch_get();
  pstJ->i64ID = i64ID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(proxy__up_del_db_job, proxy__up_del_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    if ((DM_LINK_ERR_STATE == iRc) || (DM_NOT_FOUND == iRc))
    {
      if (NULL != pfDone)
      {
        pfDone(DM_OK, pvUser);
      }
      return DM_OK;
    }
  }
  return iRc;
}

typedef struct proxy_log_job
{
  uint32 u32Epoch;
  char acVendor[32];
  int64 i64UpstreamID;
  int iHttpStatus;
  int64 i64TtftMs;
  int64 i64TotalMs;
  int iErrCode;
  int64 i64CreatedMs;
} proxy_log_job_st;

static int proxy__req_log_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  proxy_log_job_st *pstJ = (proxy_log_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  iRc =
      dm_db_prep(pstDb,
                 "INSERT INTO proxy_req_log (vendor, upstream_id, http_status, ttft_ms, total_ms, "
                 "err_code, created_ms) VALUES (?, ?, ?, ?, ?, ?, ?)",
                 &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pstJ->acVendor, -1);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64UpstreamID);
  (void)dm_db_bind_int(pstStmt, 3, pstJ->iHttpStatus);
  (void)dm_db_bind_int64(pstStmt, 4, pstJ->i64TtftMs);
  (void)dm_db_bind_int64(pstStmt, 5, pstJ->i64TotalMs);
  (void)dm_db_bind_int(pstStmt, 6, pstJ->iErrCode);
  (void)dm_db_bind_int64(pstStmt, 7, pstJ->i64CreatedMs);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if (DM_DB_DONE != iRc)
  {
    return iRc;
  }
  /* Ring buffer retention: keep latest 5000 rows */
  (void)dm_db_exec(pstDb, "DELETE FROM proxy_req_log WHERE id NOT IN "
                          "(SELECT id FROM proxy_req_log ORDER BY id DESC LIMIT 5000)");
  return DM_OK;
}

static void proxy__req_log_done(dm_in int iRc, dm_io void *pvUser)
{
  proxy_log_job_st *pstJ = (proxy_log_job_st *)pvUser;
  (void)iRc;
  if (NULL != pstJ)
  {
    (void)pstJ->u32Epoch;
    dm_free_tag(pstJ);
  }
}

void bf__proxy_store_log_req_async(dm_in const char *pcVendor, dm_in int64 i64UpstreamID,
                                   dm_in int iHttpStatus, dm_in int64 i64TtftMs,
                                   dm_in int64 i64TotalMs, dm_in int iErrCode)
{
  proxy_log_job_st *pstJ = NULL;

  if (DM_TRUE == bf__proxy_state()->bStopping)
  {
    return;
  }
  pstJ = (proxy_log_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return;
  }
  pstJ->u32Epoch = bf__proxy_epoch_get();
  bf_str_copy(pstJ->acVendor, sizeof(pstJ->acVendor), (NULL != pcVendor) ? pcVendor : "");
  pstJ->i64UpstreamID = i64UpstreamID;
  pstJ->iHttpStatus = iHttpStatus;
  pstJ->i64TtftMs = (i64TtftMs >= 0) ? i64TtftMs : 0;
  pstJ->i64TotalMs = (i64TotalMs >= 0) ? i64TotalMs : 0;
  pstJ->iErrCode = iErrCode;
  pstJ->i64CreatedMs = bf_now_utc_ms();
  if (DM_OK != dm_db_submit(proxy__req_log_db_job, proxy__req_log_done, pstJ))
  {
    dm_free_tag(pstJ);
  }
}

/* ==================== URL Parser & Security Guardrails ==================== */

static bool_t proxy__has_suffix_ci(dm_in const char *pcStr, dm_in const char *pcSuffix)
{
  size_t uStrLen = strlen(pcStr);
  size_t uSufLen = strlen(pcSuffix);

  if (uStrLen < uSufLen)
  {
    return DM_FALSE;
  }
  return (0 == bf__proxy_strcasecmp(pcStr + (uStrLen - uSufLen), pcSuffix)) ? DM_TRUE : DM_FALSE;
}

static int bf__proxy_parse_host_port(dm_in const char *pcCur, dm_in const char *pcAuthEnd,
                                     dm_io bf_proxy_url_parts_st *pstOut)
{
  const char *pcHostStart = NULL;
  const char *pcHostEnd = NULL;
  const char *pcPortStart = NULL;
  size_t uHostLen = 0u;
  uint32 u32Port = 0u;

  if ('[' == *pcCur)
  {
    pcHostStart = pcCur + 1u;
    pcHostEnd = pcHostStart;
    while ((pcHostEnd < pcAuthEnd) && (']' != *pcHostEnd))
    {
      pcHostEnd++;
    }
    if ((pcHostEnd >= pcAuthEnd) || (pcHostEnd == pcHostStart))
    {
      return BF_PROXY_E_FORBIDDEN_HOST;
    }
    if ((pcHostEnd + 1u) < pcAuthEnd)
    {
      if (':' != pcHostEnd[1])
      {
        return BF_PROXY_E_FORBIDDEN_HOST;
      }
      pcPortStart = pcHostEnd + 2u;
    }
  }
  else
  {
    const char *pcColon = NULL;
    const char *pcScan = NULL;

    pcHostStart = pcCur;
    for (pcScan = pcCur; pcScan < pcAuthEnd; pcScan++)
    {
      if (':' == *pcScan)
      {
        if (NULL != pcColon)
        {
          return BF_PROXY_E_FORBIDDEN_HOST;
        }
        pcColon = pcScan;
      }
    }
    pcHostEnd = (NULL != pcColon) ? pcColon : pcAuthEnd;
    pcPortStart = (NULL != pcColon) ? (pcColon + 1u) : NULL;
  }

  uHostLen = (size_t)(pcHostEnd - pcHostStart);
  if ((0u == uHostLen) || (uHostLen >= sizeof(pstOut->acHost)))
  {
    return BF_PROXY_E_FORBIDDEN_HOST;
  }
  memcpy(pstOut->acHost, pcHostStart, uHostLen);
  pstOut->acHost[uHostLen] = '\0';

  if (NULL != pcPortStart)
  {
    const char *pcP = pcPortStart;
    if (pcP >= pcAuthEnd)
    {
      return BF_PROXY_E_FORBIDDEN_HOST;
    }
    while (pcP < pcAuthEnd)
    {
      if ((*pcP < '0') || (*pcP > '9'))
      {
        return BF_PROXY_E_FORBIDDEN_HOST;
      }
      u32Port = (u32Port * 10u) + (uint32)(*pcP - '0');
      if (u32Port > 65535u)
      {
        return BF_PROXY_E_FORBIDDEN_HOST;
      }
      pcP++;
    }
    if (0u == u32Port)
    {
      return BF_PROXY_E_FORBIDDEN_HOST;
    }
    pstOut->u16Port = (uint16)u32Port;
  }
  return DM_OK;
}

int bf__proxy_parse_url(dm_in const char *pcUrl, dm_out bf_proxy_url_parts_st *pstOut)
{
  const char *pcCur = NULL;
  const char *pcAuthEnd = NULL;
  size_t i = 0u;
  int iRc = DM_OK;

  if ((NULL == pcUrl) || (NULL == pstOut) || ('\0' == pcUrl[0]))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));

  if (0 == bf__proxy_strncasecmp(pcUrl, "http://", 7u))
  {
    pstOut->bIsHttps = DM_FALSE;
    pstOut->u16Port = 80u;
    pcCur = pcUrl + 7u;
  }
  else if (0 == bf__proxy_strncasecmp(pcUrl, "https://", 8u))
  {
    pstOut->bIsHttps = DM_TRUE;
    pstOut->u16Port = 443u;
    pcCur = pcUrl + 8u;
  }
  else
  {
    return BF_PROXY_E_FORBIDDEN_HOST;
  }

  /* Reject control characters and whitespace anywhere in URL */
  for (i = 0u; '\0' != pcUrl[i]; i++)
  {
    uint8 u8Ch = (uint8)pcUrl[i];
    if ((u8Ch <= 0x20u) || (u8Ch >= 0x7Fu))
    {
      return BF_PROXY_E_FORBIDDEN_HOST;
    }
  }

  /* Locate end of authority */
  pcAuthEnd = pcCur;
  while (('\0' != *pcAuthEnd) && ('/' != *pcAuthEnd) && ('?' != *pcAuthEnd) && ('#' != *pcAuthEnd))
  {
    if ('@' == *pcAuthEnd)
    {
      /* Userinfo in upstream base_url is forbidden (SSRF confusion vector) */
      return BF_PROXY_E_FORBIDDEN_HOST;
    }
    pcAuthEnd++;
  }
  if (pcAuthEnd == pcCur)
  {
    return BF_PROXY_E_FORBIDDEN_HOST;
  }

  iRc = bf__proxy_parse_host_port(pcCur, pcAuthEnd, pstOut);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  if ('/' == *pcAuthEnd)
  {
    const char *pcPathEnd = pcAuthEnd;
    size_t uPathLen = 0u;
    while (('\0' != *pcPathEnd) && ('?' != *pcPathEnd) && ('#' != *pcPathEnd))
    {
      pcPathEnd++;
    }
    uPathLen = (size_t)(pcPathEnd - pcAuthEnd);
    /* Trim trailing slash so path joining never produces "//" */
    while ((uPathLen > 0u) && ('/' == pcAuthEnd[uPathLen - 1u]))
    {
      uPathLen--;
    }
    if (uPathLen >= sizeof(pstOut->acBasePath))
    {
      return DM_RANGE;
    }
    if (uPathLen > 0u)
    {
      memcpy(pstOut->acBasePath, pcAuthEnd, uPathLen);
    }
    pstOut->acBasePath[uPathLen] = '\0';
  }
  else
  {
    pstOut->acBasePath[0] = '\0';
  }

  return DM_OK;
}

static bool_t proxy__is_ipv4_forbidden(dm_in const uint8 au8Ip[4], dm_out bool_t *pbIsLoopback)
{
  uint8 a = au8Ip[0];
  uint8 b = au8Ip[1];

  *pbIsLoopback = DM_FALSE;
  /* 127.0.0.0/8 loopback: checked against self port separately */
  if (127u == a)
  {
    *pbIsLoopback = DM_TRUE;
    return DM_FALSE;
  }
  /* 0.0.0.0/8 unspecified */
  if (0u == a)
  {
    return DM_TRUE;
  }
  /* 169.254.0.0/16 link-local & cloud metadata (169.254.169.254) */
  if ((169u == a) && (254u == b))
  {
    return DM_TRUE;
  }
  /* 10.0.0.0/8 RFC1918 */
  if (10u == a)
  {
    return DM_TRUE;
  }
  /* 172.16.0.0/12 RFC1918 */
  if ((172u == a) && (b >= 16u) && (b <= 31u))
  {
    return DM_TRUE;
  }
  /* 192.168.0.0/16 RFC1918 */
  if ((192u == a) && (168u == b))
  {
    return DM_TRUE;
  }
  /* 100.64.0.0/10 CGNAT */
  if ((100u == a) && (b >= 64u) && (b <= 127u))
  {
    return DM_TRUE;
  }
  /* 224.0.0.0/4 multicast & 240.0.0.0/4 reserved/broadcast */
  if (a >= 224u)
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t proxy__is_ipv6_forbidden(dm_in const uint8 au8Ip[16], dm_out bool_t *pbIsLoopback)
{
  int i = 0;
  bool_t bAllZero = DM_TRUE;
  bool_t bLoop = DM_TRUE;

  *pbIsLoopback = DM_FALSE;
  for (i = 0; i < 16; i++)
  {
    if (0u != au8Ip[i])
    {
      bAllZero = DM_FALSE;
    }
    if ((i < 15) && (0u != au8Ip[i]))
    {
      bLoop = DM_FALSE;
    }
  }
  if ((DM_TRUE == bLoop) && (1u == au8Ip[15]))
  {
    *pbIsLoopback = DM_TRUE;
    return DM_FALSE;
  }
  /* :: unspecified */
  if (DM_TRUE == bAllZero)
  {
    return DM_TRUE;
  }
  /* ::ffff:a.b.c.d IPv4-mapped IPv6 */
  {
    bool_t bMapped = DM_TRUE;
    for (i = 0; i < 10; i++)
    {
      if (0u != au8Ip[i])
      {
        bMapped = DM_FALSE;
      }
    }
    if ((DM_TRUE == bMapped) && (0xFFu == au8Ip[10]) && (0xFFu == au8Ip[11]))
    {
      return proxy__is_ipv4_forbidden(&au8Ip[12], pbIsLoopback);
    }
  }
  /* fe80::/10 link-local */
  if ((0xFEu == au8Ip[0]) && (0x80u == (au8Ip[1] & 0xC0u)))
  {
    return DM_TRUE;
  }
  /* fc00::/7 ULA */
  if (0xFCu == (au8Ip[0] & 0xFEu))
  {
    return DM_TRUE;
  }
  /* ff00::/8 multicast */
  if (0xFFu == au8Ip[0])
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

int bf_proxy_validate_upstream_url(dm_in const char *pcBaseUrl, dm_in uint16 u16SelfPort)
{
  bf_proxy_url_parts_st stParts;
  struct in_addr stIn4;
  struct in6_addr stIn6;
  bool_t bIsLoopback = DM_FALSE;
  int iRc = DM_OK;

  iRc = bf__proxy_parse_url(pcBaseUrl, &stParts);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  /* Check IPv4 literal */
  memset(&stIn4, 0, sizeof(stIn4));
  if (0 == dm_inet_pton(AF_INET, stParts.acHost, &stIn4))
  {
    const uint8 *pu8Ip4 = (const uint8 *)&stIn4;
    if (DM_TRUE == proxy__is_ipv4_forbidden(pu8Ip4, &bIsLoopback))
    {
      return BF_PROXY_E_FORBIDDEN_HOST;
    }
    if ((DM_TRUE == bIsLoopback) && (0u != u16SelfPort) && (stParts.u16Port == u16SelfPort))
    {
      return BF_PROXY_E_LOOP_DETECTED;
    }
    return DM_OK;
  }

  /* Check IPv6 literal */
  memset(&stIn6, 0, sizeof(stIn6));
  if (0 == dm_inet_pton(AF_INET6, stParts.acHost, &stIn6))
  {
    const uint8 *pu8Ip6 = (const uint8 *)&stIn6;
    if (DM_TRUE == proxy__is_ipv6_forbidden(pu8Ip6, &bIsLoopback))
    {
      return BF_PROXY_E_FORBIDDEN_HOST;
    }
    if ((DM_TRUE == bIsLoopback) && (0u != u16SelfPort) && (stParts.u16Port == u16SelfPort))
    {
      return BF_PROXY_E_LOOP_DETECTED;
    }
    return DM_OK;
  }

  /* Hostname checks */
  if ((0 == bf__proxy_strcasecmp(stParts.acHost, "localhost")) ||
      (DM_TRUE == proxy__has_suffix_ci(stParts.acHost, ".localhost")))
  {
    if ((0u != u16SelfPort) && (stParts.u16Port == u16SelfPort))
    {
      return BF_PROXY_E_LOOP_DETECTED;
    }
    return DM_OK;
  }

  /* Restricted internal / cloud metadata hostnames */
  if ((0 == bf__proxy_strcasecmp(stParts.acHost, "metadata.google.internal")) ||
      (0 == bf__proxy_strcasecmp(stParts.acHost, "metadata.internal")) ||
      (0 == bf__proxy_strcasecmp(stParts.acHost, "metadata")) ||
      (0 == bf__proxy_strcasecmp(stParts.acHost, "instance-data")) ||
      (DM_TRUE == proxy__has_suffix_ci(stParts.acHost, ".internal")) ||
      (DM_TRUE == proxy__has_suffix_ci(stParts.acHost, ".local")))
  {
    return BF_PROXY_E_FORBIDDEN_HOST;
  }

  return DM_OK;
}
