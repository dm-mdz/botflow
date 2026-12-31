/**
 ******************************************************************************
 * @file    bf_biz_cluster_store.c
 * @brief   B5 独占 6 表 SQLite DDL 迁移、启动加载与异步持久化实现。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.cluster.store"

#include "bf_biz_cluster_priv.h"

#include <string.h>

/* ========================================================================== */
/* B5 独占 6 张表 SQLite DDL（BF-ARCH-02 白名单精确对齐 05 册 §2.1）           */
/* ========================================================================== */

static const char *const s_apcClusterMigrations[] = {
    "CREATE TABLE IF NOT EXISTS dev_node ("
    "  device_id          TEXT    PRIMARY KEY,"
    "  name               TEXT    NOT NULL,"
    "  os                 TEXT    NOT NULL,"
    "  device_form_factor TEXT    NOT NULL,"
    "  role_tier          INTEGER NOT NULL,"
    "  is_metered         INTEGER NOT NULL DEFAULT 0,"
    "  online             INTEGER NOT NULL DEFAULT 0,"
    "  rtt_ms             INTEGER NOT NULL DEFAULT 0,"
    "  addr_lan           TEXT    NOT NULL DEFAULT '',"
    "  addr_tsnet         TEXT    NOT NULL DEFAULT '',"
    "  harnesses_json     TEXT    NOT NULL DEFAULT '[]',"
    "  last_sync_seq      INTEGER NOT NULL DEFAULT 0,"
    "  last_seen_ms       INTEGER NOT NULL DEFAULT 0,"
    "  updated_ms         INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_dev_node_online_tier"
    "  ON dev_node (online, role_tier DESC, is_metered ASC, last_sync_seq DESC, device_id ASC);"
    "CREATE TABLE IF NOT EXISTS dev_cluster_state ("
    "  id                     INTEGER PRIMARY KEY CHECK (id = 1),"
    "  cluster_epoch          INTEGER NOT NULL DEFAULT 1,"
    "  voted_epoch            INTEGER NOT NULL DEFAULT 0,"
    "  voted_for              TEXT    NOT NULL DEFAULT '',"
    "  primary_device_id      TEXT    NOT NULL DEFAULT '',"
    "  policy_mode            TEXT    NOT NULL DEFAULT 'auto_priority',"
    "  preferred_primary_id   TEXT    NOT NULL DEFAULT '',"
    "  outage_timeout_sec     INTEGER NOT NULL DEFAULT 300,"
    "  relay_bw_limit_kbps    INTEGER NOT NULL DEFAULT 0,"
    "  allow_desktop_takeover INTEGER NOT NULL DEFAULT 1,"
    "  updated_ms             INTEGER NOT NULL"
    ");"
    "CREATE TABLE IF NOT EXISTS dev_account_state ("
    "  id            INTEGER PRIMARY KEY CHECK (id = 1),"
    "  account_name  TEXT    NOT NULL DEFAULT '',"
    "  group_key_ref TEXT    NOT NULL DEFAULT '',"
    "  avatar_json   TEXT    NOT NULL DEFAULT '{}',"
    "  enrolled      INTEGER NOT NULL DEFAULT 0,"
    "  enrolled_ms   INTEGER NOT NULL DEFAULT 0,"
    "  updated_ms    INTEGER NOT NULL"
    ");"
    "CREATE TABLE IF NOT EXISTS dev_cluster_allowlist ("
    "  device_id       TEXT    PRIMARY KEY,"
    "  device_name     TEXT    NOT NULL DEFAULT '',"
    "  role_tier       INTEGER NOT NULL DEFAULT 1,"
    "  ed25519_pub_hex TEXT    NOT NULL,"
    "  x25519_pub_hex  TEXT    NOT NULL,"
    "  revoked         INTEGER NOT NULL DEFAULT 0,"
    "  enrolled_ms     INTEGER NOT NULL,"
    "  updated_ms      INTEGER NOT NULL"
    ");"
    "CREATE TABLE IF NOT EXISTS bot_managed_device ("
    "  bot_id           INTEGER NOT NULL,"
    "  target_device_id TEXT    NOT NULL,"
    "  scope_mask       INTEGER NOT NULL DEFAULT 7,"
    "  enabled          INTEGER NOT NULL DEFAULT 1,"
    "  updated_ms       INTEGER NOT NULL,"
    "  PRIMARY KEY (bot_id, target_device_id)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_bot_managed_dev_target"
    "  ON bot_managed_device (target_device_id, enabled);"
    "CREATE TABLE IF NOT EXISTS dev_proj_sync_policy ("
    "  proj_uid     TEXT    PRIMARY KEY,"
    "  sync_enabled INTEGER NOT NULL DEFAULT 1,"
    "  updated_ms   INTEGER NOT NULL"
    ");",
    "ALTER TABLE dev_cluster_allowlist ADD COLUMN session_token_hash TEXT NOT NULL DEFAULT '';",
    "ALTER TABLE dev_cluster_state ADD COLUMN allow_desktop_takeover_explicit INTEGER NOT NULL "
    "DEFAULT 0;"
    "UPDATE dev_cluster_state SET allow_desktop_takeover = 1 "
    "WHERE id = 1 AND allow_desktop_takeover = 0 AND allow_desktop_takeover_explicit = 0;"};

/* ========================================================================== */
/* 后台唯一 DB 线程持久化作业（命名符合 BF-ARCH-05 *_db_job / *_init 规约）    */
/* ========================================================================== */

typedef struct bf__cluster_state_job
{
  uint64 u64ClusterEpoch;
  uint64 u64VotedEpoch;
  char acVotedFor[BF_CLUSTER_DEV_ID_CAP];
  char acPrimaryDevID[BF_CLUSTER_DEV_ID_CAP];
  char acPolicyMode[32];
  char acPreferredPrimaryID[BF_CLUSTER_DEV_ID_CAP];
  uint32 u32OutageTimeoutSec;
  uint32 u32RelayBwLimitKbps;
  bool_t bAllowDesktopTakeover;
  bool_t bAllowDesktopTakeoverExplicit;
  int64 i64UpdatedMs;
} bf__cluster_state_job_st;

typedef struct bf__cluster_account_job
{
  char acAccountName[128];
  char acGroupKeyRef[128];
  char *pcAvatarJson;
  bool_t bEnrolled;
  int64 i64EnrolledMs;
  int64 i64UpdatedMs;
} bf__cluster_account_job_st;

typedef struct bf__cluster_managed_job
{
  int64 i64BotID;
  char acTargetDevID[BF_CLUSTER_DEV_ID_CAP];
  uint32 u32ScopeMask;
  bool_t bEnabled;
  int64 i64UpdatedMs;
} bf__cluster_managed_job_st;

static void bf__cluster_free_job_done(dm_in int iRc, dm_io void *pvUser)
{
  (void)iRc;
  if (NULL != pvUser)
  {
    dm_free_tag(pvUser);
  }
}

static void bf__cluster_account_job_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__cluster_account_job_st *pstJob = (bf__cluster_account_job_st *)pvUser;
  (void)iRc;

  if (NULL != pstJob)
  {
    if (NULL != pstJob->pcAvatarJson)
    {
      dm_free_tag(pstJob->pcAvatarJson);
    }
    dm_free_tag(pstJob);
  }
}

static int bf__cluster_save_state_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  const bf__cluster_state_job_st *pstJob = (const bf__cluster_state_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstJob))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO dev_cluster_state ("
                   " id, cluster_epoch, voted_epoch, voted_for, primary_device_id,"
                   " policy_mode, preferred_primary_id, outage_timeout_sec,"
                   " relay_bw_limit_kbps, allow_desktop_takeover,"
                   " allow_desktop_takeover_explicit, updated_ms"
                   ") VALUES (1,?,?,?,?,?,?,?,?,?,?,?) "
                   "ON CONFLICT(id) DO UPDATE SET "
                   " cluster_epoch=excluded.cluster_epoch,"
                   " voted_epoch=excluded.voted_epoch,"
                   " voted_for=excluded.voted_for,"
                   " primary_device_id=excluded.primary_device_id,"
                   " policy_mode=excluded.policy_mode,"
                   " preferred_primary_id=excluded.preferred_primary_id,"
                   " outage_timeout_sec=excluded.outage_timeout_sec,"
                   " relay_bw_limit_kbps=excluded.relay_bw_limit_kbps,"
                   " allow_desktop_takeover=excluded.allow_desktop_takeover,"
                   " allow_desktop_takeover_explicit=excluded.allow_desktop_takeover_explicit,"
                   " updated_ms=excluded.updated_ms;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, (int64)pstJob->u64ClusterEpoch);
  (void)dm_db_bind_int64(pstStmt, 2, (int64)pstJob->u64VotedEpoch);
  (void)dm_db_bind_text(pstStmt, 3, pstJob->acVotedFor, -1);
  (void)dm_db_bind_text(pstStmt, 4, pstJob->acPrimaryDevID, -1);
  (void)dm_db_bind_text(pstStmt, 5, pstJob->acPolicyMode, -1);
  (void)dm_db_bind_text(pstStmt, 6, pstJob->acPreferredPrimaryID, -1);
  (void)dm_db_bind_int(pstStmt, 7, (int)pstJob->u32OutageTimeoutSec);
  (void)dm_db_bind_int(pstStmt, 8, (int)pstJob->u32RelayBwLimitKbps);
  (void)dm_db_bind_int(pstStmt, 9, (DM_TRUE == pstJob->bAllowDesktopTakeover) ? 1 : 0);
  (void)dm_db_bind_int(pstStmt, 10, (DM_TRUE == pstJob->bAllowDesktopTakeoverExplicit) ? 1 : 0);
  (void)dm_db_bind_int64(pstStmt, 11, pstJob->i64UpdatedMs);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return (DM_DB_DONE == iRc) ? DM_OK : iRc;
}

static int bf__cluster_save_node_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  const bf_cluster_node_st *pstNode = (const bf_cluster_node_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstNode))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO dev_node ("
                   " device_id, name, os, device_form_factor, role_tier, is_metered,"
                   " online, rtt_ms, addr_lan, addr_tsnet, harnesses_json,"
                   " last_sync_seq, last_seen_ms, updated_ms"
                   ") VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?) "
                   "ON CONFLICT(device_id) DO UPDATE SET "
                   " name=excluded.name, os=excluded.os,"
                   " device_form_factor=excluded.device_form_factor,"
                   " role_tier=excluded.role_tier, is_metered=excluded.is_metered,"
                   " online=excluded.online, rtt_ms=excluded.rtt_ms,"
                   " addr_lan=excluded.addr_lan, addr_tsnet=excluded.addr_tsnet,"
                   " harnesses_json=excluded.harnesses_json,"
                   " last_sync_seq=excluded.last_sync_seq,"
                   " last_seen_ms=excluded.last_seen_ms, updated_ms=excluded.updated_ms;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pstNode->acDeviceID, -1);
  (void)dm_db_bind_text(pstStmt, 2, pstNode->acName, -1);
  (void)dm_db_bind_text(pstStmt, 3, pstNode->acOs, -1);
  (void)dm_db_bind_text(pstStmt, 4, pstNode->acFormFactor, -1);
  (void)dm_db_bind_int(pstStmt, 5, (int)pstNode->u32RoleTier);
  (void)dm_db_bind_int(pstStmt, 6, (DM_TRUE == pstNode->bIsMetered) ? 1 : 0);
  (void)dm_db_bind_int(pstStmt, 7, (DM_TRUE == pstNode->bOnline) ? 1 : 0);
  (void)dm_db_bind_int(pstStmt, 8, (int)pstNode->u32RttMs);
  (void)dm_db_bind_text(pstStmt, 9, pstNode->acAddrLan, -1);
  (void)dm_db_bind_text(pstStmt, 10, "", -1);
  (void)dm_db_bind_text(pstStmt, 11, pstNode->acHarnessesJson, -1);
  (void)dm_db_bind_int64(pstStmt, 12, (int64)pstNode->u64LastSyncSeq);
  (void)dm_db_bind_int64(pstStmt, 13, pstNode->i64LastSeenMs);
  (void)dm_db_bind_int64(pstStmt, 14, pstNode->i64UpdatedMs);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return (DM_DB_DONE == iRc) ? DM_OK : iRc;
}

static int bf__cluster_save_account_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  const bf__cluster_account_job_st *pstJob = (const bf__cluster_account_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstJob))
  {
    return DM_INVALID;
  }
  iRc =
      dm_db_prep(pstDb,
                 "INSERT INTO dev_account_state ("
                 " id, account_name, group_key_ref, avatar_json, enrolled, enrolled_ms, updated_ms"
                 ") VALUES (1,?,?,?,?,?,?) "
                 "ON CONFLICT(id) DO UPDATE SET "
                 " account_name=excluded.account_name, group_key_ref=excluded.group_key_ref,"
                 " avatar_json=excluded.avatar_json, enrolled=excluded.enrolled,"
                 " enrolled_ms=excluded.enrolled_ms, updated_ms=excluded.updated_ms;",
                 &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pstJob->acAccountName, -1);
  (void)dm_db_bind_text(pstStmt, 2, pstJob->acGroupKeyRef, -1);
  (void)dm_db_bind_text(pstStmt, 3, (NULL != pstJob->pcAvatarJson) ? pstJob->pcAvatarJson : "{}",
                        -1);
  (void)dm_db_bind_int(pstStmt, 4, (DM_TRUE == pstJob->bEnrolled) ? 1 : 0);
  (void)dm_db_bind_int64(pstStmt, 5, pstJob->i64EnrolledMs);
  (void)dm_db_bind_int64(pstStmt, 6, pstJob->i64UpdatedMs);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return (DM_DB_DONE == iRc) ? DM_OK : iRc;
}

static int bf__cluster_save_allow_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  const bf_cluster_allow_ent_st *pstEnt = (const bf_cluster_allow_ent_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstEnt))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO dev_cluster_allowlist ("
      " device_id, device_name, role_tier, ed25519_pub_hex, x25519_pub_hex,"
      " revoked, session_token_hash, enrolled_ms, updated_ms"
      ") VALUES (?,?,?,?,?,?,?,?,?) "
      "ON CONFLICT(device_id) DO UPDATE SET "
      " device_name=excluded.device_name, role_tier=excluded.role_tier,"
      " ed25519_pub_hex=excluded.ed25519_pub_hex, x25519_pub_hex=excluded.x25519_pub_hex,"
      " revoked=excluded.revoked, session_token_hash=excluded.session_token_hash,"
      " updated_ms=excluded.updated_ms;",
      &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pstEnt->acDeviceID, -1);
  (void)dm_db_bind_text(pstStmt, 2, pstEnt->acDeviceName, -1);
  (void)dm_db_bind_int(pstStmt, 3, (int)pstEnt->u32RoleTier);
  (void)dm_db_bind_text(pstStmt, 4, pstEnt->acEd25519PubHex, -1);
  (void)dm_db_bind_text(pstStmt, 5, pstEnt->acX25519PubHex, -1);
  (void)dm_db_bind_int(pstStmt, 6, pstEnt->iRevoked);
  (void)dm_db_bind_text(pstStmt, 7, pstEnt->acSessionTokenHash, -1);
  (void)dm_db_bind_int64(pstStmt, 8, pstEnt->i64EnrolledMs);
  (void)dm_db_bind_int64(pstStmt, 9, pstEnt->i64UpdatedMs);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return (DM_DB_DONE == iRc) ? DM_OK : iRc;
}

static int bf__cluster_save_managed_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  const bf__cluster_managed_job_st *pstJob = (const bf__cluster_managed_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstJob))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO bot_managed_device ("
                   " bot_id, target_device_id, scope_mask, enabled, updated_ms"
                   ") VALUES (?,?,?,?,?) "
                   "ON CONFLICT(bot_id, target_device_id) DO UPDATE SET "
                   " scope_mask=excluded.scope_mask, enabled=excluded.enabled,"
                   " updated_ms=excluded.updated_ms;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJob->i64BotID);
  (void)dm_db_bind_text(pstStmt, 2, pstJob->acTargetDevID, -1);
  (void)dm_db_bind_int(pstStmt, 3, (int)pstJob->u32ScopeMask);
  (void)dm_db_bind_int(pstStmt, 4, (DM_TRUE == pstJob->bEnabled) ? 1 : 0);
  (void)dm_db_bind_int64(pstStmt, 5, pstJob->i64UpdatedMs);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return (DM_DB_DONE == iRc) ? DM_OK : iRc;
}

static int bf__cluster_save_sync_pol_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  const bf_proj_sync_policy_st *pstPol = (const bf_proj_sync_policy_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstPol))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO dev_proj_sync_policy (proj_uid, sync_enabled, updated_ms) "
                   "VALUES (?,?,?) ON CONFLICT(proj_uid) DO UPDATE SET "
                   " sync_enabled=excluded.sync_enabled, updated_ms=excluded.updated_ms;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pstPol->acProjUID, -1);
  (void)dm_db_bind_int(pstStmt, 2, (DM_TRUE == pstPol->bSyncEnabled) ? 1 : 0);
  (void)dm_db_bind_int64(pstStmt, 3, pstPol->i64UpdatedMs);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return (DM_DB_DONE == iRc) ? DM_OK : iRc;
}

int bf__cluster_submit_save_state(void)
{
  dm_db_st *pstInitDb = dm_db_init_handle();
  bf__cluster_state_job_st *pstJob =
      (bf__cluster_state_job_st *)dm_calloc_tag(1u, sizeof(*pstJob), DM_MEM_TAG_SCENARIO);
  int iRc = DM_OK;

  if (NULL == pstJob)
  {
    return DM_ALLOC;
  }
  pstJob->u64ClusterEpoch = g_stCluster.stStatus.u64ClusterEpoch;
  pstJob->u64VotedEpoch = g_stCluster.stStatus.u64VotedEpoch;
  bf_str_copy(pstJob->acVotedFor, sizeof(pstJob->acVotedFor), g_stCluster.stStatus.acVotedFor);
  bf_str_copy(pstJob->acPrimaryDevID, sizeof(pstJob->acPrimaryDevID),
              g_stCluster.stStatus.acPrimaryDeviceID);
  bf_str_copy(pstJob->acPolicyMode, sizeof(pstJob->acPolicyMode),
              g_stCluster.stStatus.acPolicyMode);
  bf_str_copy(pstJob->acPreferredPrimaryID, sizeof(pstJob->acPreferredPrimaryID),
              g_stCluster.stStatus.acPreferredPrimaryID);
  pstJob->u32OutageTimeoutSec = g_stCluster.stStatus.u32OutageTimeoutSec;
  pstJob->u32RelayBwLimitKbps = g_stCluster.stStatus.u32RelayBwLimitKbps;
  pstJob->bAllowDesktopTakeover = g_stCluster.stStatus.bAllowDesktopTakeover;
  pstJob->bAllowDesktopTakeoverExplicit = g_stCluster.bAllowDesktopTakeoverExplicit;
  pstJob->i64UpdatedMs = bf__cluster_now_wall_ms();

  if (NULL != pstInitDb)
  {
    iRc = bf__cluster_save_state_db_job(pstInitDb, pstJob);
    dm_free_tag(pstJob);
    return iRc;
  }
  iRc = dm_db_submit(bf__cluster_save_state_db_job, bf__cluster_free_job_done, pstJob);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJob);
  }
  return iRc;
}

int bf__cluster_submit_save_node(dm_in const bf_cluster_node_st *pstNode)
{
  dm_db_st *pstInitDb = dm_db_init_handle();
  bf_cluster_node_st *pstJob = NULL;
  int iRc = DM_OK;

  if (NULL == pstNode)
  {
    return DM_INVALID;
  }
  pstJob = (bf_cluster_node_st *)dm_calloc_tag(1u, sizeof(*pstJob), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJob)
  {
    return DM_ALLOC;
  }
  *pstJob = *pstNode;

  if (NULL != pstInitDb)
  {
    iRc = bf__cluster_save_node_db_job(pstInitDb, pstJob);
    dm_free_tag(pstJob);
    return iRc;
  }
  iRc = dm_db_submit(bf__cluster_save_node_db_job, bf__cluster_free_job_done, pstJob);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJob);
  }
  return iRc;
}

int bf__cluster_submit_save_account(void)
{
  dm_db_st *pstInitDb = dm_db_init_handle();
  bf__cluster_account_job_st *pstJob =
      (bf__cluster_account_job_st *)dm_calloc_tag(1u, sizeof(*pstJob), DM_MEM_TAG_SCENARIO);
  const char *pcSrcAvatar = (NULL != g_stCluster.pcAvatarJson) ? g_stCluster.pcAvatarJson : "{}";
  size_t uAvatarLen = strlen(pcSrcAvatar);
  int iRc = DM_OK;

  if (NULL == pstJob)
  {
    return DM_ALLOC;
  }
  bf_str_copy(pstJob->acAccountName, sizeof(pstJob->acAccountName),
              g_stCluster.stAccount.acAccountName);
  bf_str_copy(pstJob->acGroupKeyRef, sizeof(pstJob->acGroupKeyRef),
              g_stCluster.stAccount.acGroupKeyRef);
  pstJob->bEnrolled = g_stCluster.stAccount.bEnrolled;
  pstJob->i64EnrolledMs = g_stCluster.stAccount.i64EnrolledMs;
  pstJob->i64UpdatedMs = g_stCluster.stAccount.i64UpdatedMs;
  pstJob->pcAvatarJson = (char *)dm_malloc_tag(uAvatarLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pstJob->pcAvatarJson)
  {
    dm_free_tag(pstJob);
    return DM_ALLOC;
  }
  memcpy(pstJob->pcAvatarJson, pcSrcAvatar, uAvatarLen + 1u);

  if (NULL != pstInitDb)
  {
    iRc = bf__cluster_save_account_db_job(pstInitDb, pstJob);
    bf__cluster_account_job_done(iRc, pstJob);
    return iRc;
  }
  iRc = dm_db_submit(bf__cluster_save_account_db_job, bf__cluster_account_job_done, pstJob);
  if (DM_OK != iRc)
  {
    bf__cluster_account_job_done(iRc, pstJob);
  }
  return iRc;
}

int bf__cluster_submit_save_allow(dm_in const bf_cluster_allow_ent_st *pstEnt)
{
  dm_db_st *pstInitDb = dm_db_init_handle();
  bf_cluster_allow_ent_st *pstJob = NULL;
  int iRc = DM_OK;

  if (NULL == pstEnt)
  {
    return DM_INVALID;
  }
  pstJob = (bf_cluster_allow_ent_st *)dm_calloc_tag(1u, sizeof(*pstJob), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJob)
  {
    return DM_ALLOC;
  }
  *pstJob = *pstEnt;

  if (NULL != pstInitDb)
  {
    iRc = bf__cluster_save_allow_db_job(pstInitDb, pstJob);
    dm_free_tag(pstJob);
    return iRc;
  }
  iRc = dm_db_submit(bf__cluster_save_allow_db_job, bf__cluster_free_job_done, pstJob);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJob);
  }
  return iRc;
}

int bf__cluster_submit_save_managed(dm_in int64 i64BotID, dm_in const char *pcTargetDevID,
                                    dm_in uint32 u32ScopeMask, dm_in bool_t bEnabled,
                                    dm_in int64 i64UpdatedMs)
{
  dm_db_st *pstInitDb = dm_db_init_handle();
  bf__cluster_managed_job_st *pstJob =
      (bf__cluster_managed_job_st *)dm_calloc_tag(1u, sizeof(*pstJob), DM_MEM_TAG_SCENARIO);
  int iRc = DM_OK;

  if (NULL == pstJob)
  {
    return DM_ALLOC;
  }
  pstJob->i64BotID = i64BotID;
  bf_str_copy(pstJob->acTargetDevID, sizeof(pstJob->acTargetDevID), pcTargetDevID);
  pstJob->u32ScopeMask = u32ScopeMask;
  pstJob->bEnabled = bEnabled;
  pstJob->i64UpdatedMs = i64UpdatedMs;

  if (NULL != pstInitDb)
  {
    iRc = bf__cluster_save_managed_db_job(pstInitDb, pstJob);
    dm_free_tag(pstJob);
    return iRc;
  }
  iRc = dm_db_submit(bf__cluster_save_managed_db_job, bf__cluster_free_job_done, pstJob);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJob);
  }
  return iRc;
}

int bf__cluster_submit_save_sync_pol(dm_in const bf_proj_sync_policy_st *pstPol)
{
  dm_db_st *pstInitDb = dm_db_init_handle();
  bf_proj_sync_policy_st *pstJob = NULL;
  int iRc = DM_OK;

  if (NULL == pstPol)
  {
    return DM_INVALID;
  }
  pstJob = (bf_proj_sync_policy_st *)dm_calloc_tag(1u, sizeof(*pstJob), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJob)
  {
    return DM_ALLOC;
  }
  *pstJob = *pstPol;

  if (NULL != pstInitDb)
  {
    iRc = bf__cluster_save_sync_pol_db_job(pstInitDb, pstJob);
    dm_free_tag(pstJob);
    return iRc;
  }
  iRc = dm_db_submit(bf__cluster_save_sync_pol_db_job, bf__cluster_free_job_done, pstJob);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJob);
  }
  return iRc;
}

/* ========================================================================== */
/* 初始化期 6 表幂等迁移与冷启动状态装载                                       */
/* ========================================================================== */

static void bf__cluster_migrate_legacy_dev_local(dm_in dm_db_st *pstDb)
{
  static const char *const s_apcSql[] = {
      "UPDATE dev_cluster_state SET primary_device_id=?1 WHERE primary_device_id='dev_local';",
      "UPDATE dev_cluster_state SET preferred_primary_id=?1 WHERE "
      "preferred_primary_id='dev_local';",
      "UPDATE dev_cluster_state SET voted_for=?1 WHERE voted_for='dev_local';",
      ("UPDATE OR IGNORE bot_managed_device SET target_device_id=?1 "
       "WHERE target_device_id='dev_local';"),
      "DELETE FROM dev_node WHERE device_id='dev_local';",
  };
  const char *pcLocal = g_stCluster.stStatus.acLocalDeviceID;
  uint32 u32I = 0u;
  if ((NULL == pstDb) || ('\0' == pcLocal[0]) || (0 == strcmp(pcLocal, "dev_local")))
  {
    return;
  }
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcSql); u32I++)
  {
    dm_stmt_st *pstS = NULL;
    if (DM_OK == dm_db_prep(pstDb, s_apcSql[u32I], &pstS))
    {
      if (u32I < 4u)
      {
        (void)dm_db_bind_text(pstS, 1, pcLocal, -1);
      }
      (void)dm_db_step(pstS);
      dm_db_finalize(pstS);
    }
  }
}

static void bf__cluster_set_account_avatar_init(dm_in const char *pcAv)
{
  size_t uLen = 0u;
  char *pcBuf = NULL;

  if (NULL == pcAv)
  {
    return;
  }
  uLen = strlen(pcAv);
  pcBuf = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcBuf)
  {
    return;
  }
  memcpy(pcBuf, pcAv, uLen + 1u);
  if (NULL != g_stCluster.pcAvatarJson)
  {
    dm_free_tag(g_stCluster.pcAvatarJson);
  }
  g_stCluster.pcAvatarJson = pcBuf;
  g_stCluster.stAccount.u32AvatarJsonLen = (uint32)uLen;
}

static void bf__cluster_load_state_and_account_init(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstStmt = NULL;

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT cluster_epoch, voted_epoch, voted_for, primary_device_id,"
                          " policy_mode, preferred_primary_id, outage_timeout_sec,"
                          " relay_bw_limit_kbps, allow_desktop_takeover,"
                          " allow_desktop_takeover_explicit "
                          "FROM dev_cluster_state WHERE id=1;",
                          &pstStmt))
  {
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      g_stCluster.stStatus.u64ClusterEpoch = (uint64)dm_db_col_int64(pstStmt, 0);
      g_stCluster.stStatus.u64VotedEpoch = (uint64)dm_db_col_int64(pstStmt, 1);
      bf_str_copy(g_stCluster.stStatus.acVotedFor, sizeof(g_stCluster.stStatus.acVotedFor),
                  dm_db_col_text(pstStmt, 2));
      bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
                  sizeof(g_stCluster.stStatus.acPrimaryDeviceID), dm_db_col_text(pstStmt, 3));
      bf_str_copy(g_stCluster.stStatus.acPolicyMode, sizeof(g_stCluster.stStatus.acPolicyMode),
                  dm_db_col_text(pstStmt, 4));
      bf_str_copy(g_stCluster.stStatus.acPreferredPrimaryID,
                  sizeof(g_stCluster.stStatus.acPreferredPrimaryID), dm_db_col_text(pstStmt, 5));
      g_stCluster.stStatus.u32OutageTimeoutSec = (uint32)dm_db_col_int(pstStmt, 6);
      g_stCluster.stStatus.u32RelayBwLimitKbps = (uint32)dm_db_col_int(pstStmt, 7);
      g_stCluster.stStatus.bAllowDesktopTakeover =
          (0 != dm_db_col_int(pstStmt, 8)) ? DM_TRUE : DM_FALSE;
      g_stCluster.bAllowDesktopTakeoverExplicit =
          (0 != dm_db_col_int(pstStmt, 9)) ? DM_TRUE : DM_FALSE;
    }
    dm_db_finalize(pstStmt);
  }

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT account_name, group_key_ref, avatar_json, enrolled,"
                          " enrolled_ms, updated_ms FROM dev_account_state WHERE id=1;",
                          &pstStmt))
  {
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      bf_str_copy(g_stCluster.stAccount.acAccountName, sizeof(g_stCluster.stAccount.acAccountName),
                  dm_db_col_text(pstStmt, 0));
      bf_str_copy(g_stCluster.stAccount.acGroupKeyRef, sizeof(g_stCluster.stAccount.acGroupKeyRef),
                  dm_db_col_text(pstStmt, 1));
      g_stCluster.stAccount.bEnrolled = (0 != dm_db_col_int(pstStmt, 3)) ? DM_TRUE : DM_FALSE;
      g_stCluster.stAccount.i64EnrolledMs = dm_db_col_int64(pstStmt, 4);
      g_stCluster.stAccount.i64UpdatedMs = dm_db_col_int64(pstStmt, 5);
      bf__cluster_set_account_avatar_init(dm_db_col_text(pstStmt, 2));
    }
    dm_db_finalize(pstStmt);
  }
}

static void bf__cluster_load_nodes_and_policies_init(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Idx = 0u;

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT device_id, name, os, device_form_factor, role_tier,"
                          " is_metered, online, rtt_ms, addr_lan,"
                          " harnesses_json, last_sync_seq, last_seen_ms, updated_ms "
                          "FROM dev_node;",
                          &pstStmt))
  {
    u32Idx = 0u;
    while ((u32Idx < BF_CLUSTER_NODE_MAX) && (DM_DB_ROW == dm_db_step(pstStmt)))
    {
      bf_cluster_node_st *pstN = &g_stCluster.astNodes[u32Idx].stNode;
      g_stCluster.astNodes[u32Idx].bUsed = DM_TRUE;
      bf_str_copy(pstN->acDeviceID, sizeof(pstN->acDeviceID), dm_db_col_text(pstStmt, 0));
      bf_str_copy(pstN->acName, sizeof(pstN->acName), dm_db_col_text(pstStmt, 1));
      bf_str_copy(pstN->acOs, sizeof(pstN->acOs), dm_db_col_text(pstStmt, 2));
      bf_str_copy(pstN->acFormFactor, sizeof(pstN->acFormFactor), dm_db_col_text(pstStmt, 3));
      pstN->u32RoleTier = (uint32)dm_db_col_int(pstStmt, 4);
      pstN->bIsMetered = (0 != dm_db_col_int(pstStmt, 5)) ? DM_TRUE : DM_FALSE;
      pstN->bOnline = (0 != dm_db_col_int(pstStmt, 6)) ? DM_TRUE : DM_FALSE;
      pstN->u32RttMs = (uint32)dm_db_col_int(pstStmt, 7);
      bf_str_copy(pstN->acAddrLan, sizeof(pstN->acAddrLan), dm_db_col_text(pstStmt, 8));
      bf_str_copy(pstN->acHarnessesJson, sizeof(pstN->acHarnessesJson), dm_db_col_text(pstStmt, 9));
      pstN->u64LastSyncSeq = (uint64)dm_db_col_int64(pstStmt, 10);
      pstN->i64LastSeenMs = dm_db_col_int64(pstStmt, 11);
      pstN->i64UpdatedMs = dm_db_col_int64(pstStmt, 12);
      u32Idx++;
    }
    dm_db_finalize(pstStmt);
  }

  bf__cluster_load_allowlist_init(pstDb);

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT bot_id, target_device_id, scope_mask, enabled, updated_ms "
                          "FROM bot_managed_device;",
                          &pstStmt))
  {
    u32Idx = 0u;
    while ((u32Idx < BF_CLUSTER_MANAGED_MAX) && (DM_DB_ROW == dm_db_step(pstStmt)))
    {
      bf__cluster_managed_slot_st *pstM = &g_stCluster.astManaged[u32Idx];
      pstM->bUsed = DM_TRUE;
      pstM->i64BotID = dm_db_col_int64(pstStmt, 0);
      bf_str_copy(pstM->acTargetDeviceID, sizeof(pstM->acTargetDeviceID),
                  dm_db_col_text(pstStmt, 1));
      pstM->u32ScopeMask = (uint32)dm_db_col_int(pstStmt, 2);
      pstM->bEnabled = (0 != dm_db_col_int(pstStmt, 3)) ? DM_TRUE : DM_FALSE;
      pstM->i64UpdatedMs = dm_db_col_int64(pstStmt, 4);
      u32Idx++;
    }
    dm_db_finalize(pstStmt);
  }

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT proj_uid, sync_enabled, updated_ms FROM dev_proj_sync_policy;",
                          &pstStmt))
  {
    u32Idx = 0u;
    while ((u32Idx < BF_CLUSTER_SYNC_POLICY_MAX) && (DM_DB_ROW == dm_db_step(pstStmt)))
    {
      bf_proj_sync_policy_st *pstP = &g_stCluster.astSyncPols[u32Idx].stPol;
      g_stCluster.astSyncPols[u32Idx].bUsed = DM_TRUE;
      bf_str_copy(pstP->acProjUID, sizeof(pstP->acProjUID), dm_db_col_text(pstStmt, 0));
      pstP->bSyncEnabled = (0 != dm_db_col_int(pstStmt, 1)) ? DM_TRUE : DM_FALSE;
      pstP->i64UpdatedMs = dm_db_col_int64(pstStmt, 2);
      u32Idx++;
    }
    dm_db_finalize(pstStmt);
  }
}

int bf__cluster_migrate_and_load_init(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if (NULL == pstDb)
  {
    return DM_OK;
  }
  iRc = dm_db_migrate(pstDb, "biz_cluster", s_apcClusterMigrations,
                      (uint32)ARRAY_SIZE(s_apcClusterMigrations));
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = bf__cluster_exec_audit_migrate_init(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  bf__cluster_migrate_legacy_dev_local(pstDb);
  /* BF-550: 保留 dev_node.addr_tsnet 兼容列不 DROP COLUMN，启动时一次性清零旧虚 IP */
  if (DM_OK ==
      dm_db_prep(pstDb, "UPDATE dev_node SET addr_tsnet='' WHERE addr_tsnet!='';", &pstStmt))
  {
    (void)dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  bf__cluster_load_state_and_account_init(pstDb);
  bf__cluster_load_nodes_and_policies_init(pstDb);
  return DM_OK;
}
