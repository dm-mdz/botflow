/**
 ******************************************************************************
 * @file    bf_biz_cluster_update.c
 * @brief   Train-3 BF-870: 6401 dev.node.list authoritative deterministic sort,
 *          capabilities & vendor_states enrichment + 6445 app.update.check (6h cache,
 *          offline/LAN skip, 0 writes to /, 0 auto-download).
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.cluster.update"

#include "bf_biz_cluster_priv.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"
#include "common/bf_jbuf.h"

#include <dm/json.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_APP_CURRENT_VERSION "3.1.0"
#define BF_APP_UPDATE_CACHE_TTL_MS (6LL * 3600LL * 1000LL)

typedef struct bf__app_update_cache
{
  int64 i64CheckedAtMs;
  bool_t bUpdateAvailable;
  bool_t bOfflineSkipped;
  char acLatestVersion[32];
  char acReleaseUrl[256];
  char acReleaseNotes[512];
} bf__app_update_cache_st;

static bf__app_update_cache_st s_stUpdateCache;
static bf_dfx_rl_bucket_st s_stUpdateOfflineRlBkt;

static const char *bf_cl_upd__bot_cap_name(dm_in bf_bot_dev_cap_et eCap)
{
  switch (eCap)
  {
  case BF_BOT_DEV_HARNESS_READY:
    return "harness_ready";
  case BF_BOT_DEV_MANAGED_ONLY:
    return "managed_only";
  case BF_BOT_DEV_CONTROL_ONLY:
  default:
    return "control_only";
  }
}

static int64 bf_cl_upd__find_vendor_cd_ms(dm_in const bf_cluster_cooldown_info_st *pastCds,
                                          dm_in uint32 u32CdCnt, dm_in const char *pcDevID,
                                          dm_in const char *pcVendor)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32CdCnt; u32I++)
  {
    if ((0 == strcmp(pastCds[u32I].acDeviceID, pcDevID)) &&
        (0 == strcmp(pastCds[u32I].acVendor, pcVendor)))
    {
      return (int64)pastCds[u32I].u32RemainingSec * 1000LL;
    }
  }
  return 0;
}

static bool_t bf_cl_upd__node_has_any_cd(dm_in const bf_cluster_cooldown_info_st *pastCds,
                                         dm_in uint32 u32CdCnt, dm_in const char *pcDevID)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32CdCnt; u32I++)
  {
    if ((0 == strcmp(pastCds[u32I].acDeviceID, pcDevID)) && (pastCds[u32I].u32RemainingSec > 0u))
      return DM_TRUE;
  }
  return DM_FALSE;
}

static void bf_cl_upd__append_one_vendor_state(dm_io bf_jbuf_st *pstOut, dm_in bool_t bComma,
                                               dm_in const char *pcVendor, dm_in bool_t bEnabled,
                                               dm_in bool_t bOnline, dm_in int64 i64CdMs)
{
  const char *pcStatus = "disabled";
  if (DM_TRUE == bEnabled)
  {
    if (DM_FALSE == bOnline)
      pcStatus = "offline";
    else if (i64CdMs > 0)
      pcStatus = "cooldown";
    else
      pcStatus = "ready";
  }
  if (DM_TRUE == bComma)
    (void)bf_jbuf_append_c(pstOut, ',');
  (void)bf_jbuf_append_s(pstOut, "{\"vendor\":");
  (void)bf_jbuf_append_json_str(pstOut, pcVendor);
  (void)bf_jbuf_append_s(pstOut, bEnabled ? ",\"enabled\":true,\"status\":"
                                          : ",\"enabled\":false,\"status\":");
  (void)bf_jbuf_append_json_str(pstOut, pcStatus);
  (void)bf_jbuf_append_s(pstOut, ",\"cooldown_remaining_ms\":");
  (void)bf_jbuf_append_i64(pstOut, (i64CdMs > 0) ? i64CdMs : 0);
  (void)bf_jbuf_append_c(pstOut, '}');
}

static void bf_cl_upd__append_vendor_states(dm_io bf_jbuf_st *pstOut,
                                            dm_in const bf_bot_managed_dev_view_st *pstN,
                                            dm_in const bf_cluster_node_st *pstFull,
                                            dm_in const bf_cluster_cooldown_info_st *pastCds,
                                            dm_in uint32 u32CdCnt)
{
  static const char *const kDefaultVendors[3] = {"agy", "codex", "claude"};
  bool_t abSeen[3] = {DM_FALSE, DM_FALSE, DM_FALSE};
  uint32 u32Emitted = 0u;
  uint32 u32I = 0u;
  dm_json_doc_t *pstDoc = NULL;

  (void)bf_jbuf_append_s(pstOut, ",\"vendor_states\":[");
  if ('[' == pstFull->acHarnessesJson[0])
  {
    int iErr = DM_OK;
    pstDoc = dm_json_read(pstFull->acHarnessesJson, strlen(pstFull->acHarnessesJson), 0u, &iErr);
  }
  if (NULL != pstDoc)
  {
    const dm_json_val_t *pstArr = dm_json_doc_root(pstDoc);
    uint32 u32ArrLen = (uint32)dm_json_arr_size(pstArr);
    for (u32I = 0u; u32I < u32ArrLen; u32I++)
    {
      const dm_json_val_t *pstIt = dm_json_arr_get(pstArr, u32I);
      const char *pcV = NULL;
      bool_t bEn = DM_TRUE;
      int64 i64Cd = 0;
      uint32 u32D = 0u;
      if (NULL == pstIt)
        continue;
      if (DM_JSON_STR == dm_json_val_type(pstIt))
      {
        pcV = dm_json_str(pstIt, "", "");
      }
      else
      {
        pcV = dm_json_str(pstIt, "/vendor", dm_json_str(pstIt, "/id", ""));
        bEn = dm_json_bool(pstIt, "/enabled", DM_TRUE);
      }
      if ((NULL == pcV) || ('\0' == pcV[0]))
        continue;
      for (u32D = 0u; u32D < 3u; u32D++)
      {
        if (0 == strcmp(pcV, kDefaultVendors[u32D]))
          abSeen[u32D] = DM_TRUE;
      }
      i64Cd = bf_cl_upd__find_vendor_cd_ms(pastCds, u32CdCnt, pstN->acDeviceID, pcV);
      bf_cl_upd__append_one_vendor_state(pstOut, (u32Emitted > 0u), pcV, bEn, pstN->bOnline, i64Cd);
      u32Emitted++;
    }
    dm_json_doc_free(pstDoc);
  }
  for (u32I = 0u; u32I < 3u; u32I++)
  {
    int64 i64Cd = 0;
    if (DM_TRUE == abSeen[u32I])
      continue;
    i64Cd =
        bf_cl_upd__find_vendor_cd_ms(pastCds, u32CdCnt, pstN->acDeviceID, kDefaultVendors[u32I]);
    if (i64Cd > 0)
    {
      bf_cl_upd__append_one_vendor_state(pstOut, (u32Emitted > 0u), kDefaultVendors[u32I], DM_TRUE,
                                         pstN->bOnline, i64Cd);
      u32Emitted++;
    }
  }
  (void)bf_jbuf_append_c(pstOut, ']');
}

static void bf_cl_upd__append_node_obj(dm_io bf_jbuf_st *pstOut,
                                       dm_in const bf_bot_managed_dev_view_st *pstN,
                                       dm_in const bf_cluster_cooldown_info_st *pastCds,
                                       dm_in uint32 u32CdCnt)
{
  bf_cluster_node_st stFull;
  const char *pcConnState = "online";
  bool_t bDesktopCap =
      ((pstN->u32RoleTier > BF_ROLE_TIER_CONTROL_ONLY) && (DM_TRUE == pstN->bOnline)) ? DM_TRUE
                                                                                      : DM_FALSE;
  bool_t bCanExec =
      ((DM_TRUE == pstN->bCanRunBot) && (DM_TRUE == pstN->bOnline)) ? DM_TRUE : DM_FALSE;

  memset(&stFull, 0, sizeof(stFull));
  (void)bf_cluster_node_get(pstN->acDeviceID, &stFull);
  if (DM_FALSE == pstN->bOnline)
    pcConnState = "offline";
  else if (DM_TRUE == bf_cl_upd__node_has_any_cd(pastCds, u32CdCnt, pstN->acDeviceID))
    pcConnState = "cooldown";
  else if (pstN->u32RttMs >= 500u)
    pcConnState = "degraded";

  (void)bf_jbuf_append_s(pstOut, "{\"device_id\":");
  (void)bf_jbuf_append_json_str(pstOut, pstN->acDeviceID);
  (void)bf_jbuf_append_s(pstOut, ",\"name\":");
  (void)bf_jbuf_append_json_str(pstOut, pstN->acName);
  (void)bf_jbuf_append_s(pstOut, ",\"os\":");
  (void)bf_jbuf_append_json_str(pstOut, pstN->acOs);
  (void)bf_jbuf_append_s(pstOut, ",\"device_form_factor\":");
  (void)bf_jbuf_append_json_str(pstOut, pstN->acFormFactor);
  (void)bf_jbuf_append_s(pstOut, ",\"role_tier\":");
  (void)bf_jbuf_append_u64(pstOut, (uint64)pstN->u32RoleTier);
  (void)bf_jbuf_append_s(pstOut,
                         pstN->bCanRunBot ? ",\"can_run_bot\":true" : ",\"can_run_bot\":false");
  (void)bf_jbuf_append_s(pstOut, pstN->bOnline ? ",\"online\":true" : ",\"online\":false");
  (void)bf_jbuf_append_s(pstOut, pstN->bIsLocal ? ",\"is_local\":true" : ",\"is_local\":false");
  (void)bf_jbuf_append_s(pstOut,
                         pstN->bIsPrimary ? ",\"is_primary\":true" : ",\"is_primary\":false");
  (void)bf_jbuf_append_s(pstOut, ",\"connection_state\":");
  (void)bf_jbuf_append_json_str(pstOut, pcConnState);
  (void)bf_jbuf_append_s(pstOut,
                         pstN->bVendorReady ? ",\"vendor_ready\":true" : ",\"vendor_ready\":false");
  (void)bf_jbuf_append_s(pstOut,
                         pstN->bIsMetered ? ",\"is_metered\":true" : ",\"is_metered\":false");
  (void)bf_jbuf_append_s(pstOut, ",\"rtt_ms\":");
  (void)bf_jbuf_append_u64(pstOut, (uint64)pstN->u32RttMs);
  (void)bf_jbuf_append_s(pstOut, ",\"bot_cap\":");
  (void)bf_jbuf_append_json_str(pstOut, bf_cl_upd__bot_cap_name(pstN->eBotCap));
  (void)bf_jbuf_append_s(pstOut, pstN->bIsExecDevice ? ",\"is_exec_device\":true"
                                                     : ",\"is_exec_device\":false");
  (void)bf_jbuf_append_s(pstOut,
                         pstN->bManagedEnabled ? ",\"is_managed\":true" : ",\"is_managed\":false");
  (void)bf_jbuf_append_s(pstOut, ",\"scope_mask\":");
  (void)bf_jbuf_append_u64(pstOut, (uint64)pstN->u32ScopeMask);
  (void)bf_jbuf_append_s(pstOut, ",\"harnesses_json\":");
  (void)bf_jbuf_append_json_str(pstOut, ('\0' != stFull.acHarnessesJson[0]) ? stFull.acHarnessesJson
                                                                            : "[]");
  (void)bf_jbuf_append_s(pstOut, ",\"addr_lan\":");
  (void)bf_jbuf_append_json_str(pstOut, stFull.acAddrLan);
  (void)bf_jbuf_append_s(pstOut, ",\"last_seen_ms\":");
  (void)bf_jbuf_append_i64(pstOut, stFull.i64LastSeenMs);
  (void)bf_jbuf_append_s(pstOut, ",\"capabilities\":{\"can_exec\":");
  (void)bf_jbuf_append_s(pstOut, bCanExec ? "true" : "false");
  (void)bf_jbuf_append_s(pstOut, ",\"can_remote_desk\":");
  (void)bf_jbuf_append_s(pstOut, bDesktopCap ? "true" : "false");
  (void)bf_jbuf_append_s(pstOut, ",\"can_voice_proxy\":");
  (void)bf_jbuf_append_s(pstOut, bDesktopCap ? "true" : "false");
  (void)bf_jbuf_append_s(pstOut, ",\"can_cua\":");
  (void)bf_jbuf_append_s(pstOut, bDesktopCap ? "true" : "false");
  (void)bf_jbuf_append_c(pstOut, '}');
  bf_cl_upd__append_vendor_states(pstOut, pstN, &stFull, pastCds, u32CdCnt);
  (void)bf_jbuf_append_c(pstOut, '}');
}

int bf_cluster_node_list_json_append(dm_in int64 i64BotIDOpt, dm_in bool_t bWithEnvelope,
                                     dm_io bf_jbuf_st *pstOut)
{
  bf_bot_managed_dev_view_st astNodes[BF_CLUSTER_NODE_MAX];
  bf_cluster_cooldown_info_st astCds[64];
  bf_cluster_status_st stCl;
  char acExecDev[BF_CLUSTER_DEV_ID_CAP];
  uint32 u32Cnt = 0u;
  uint32 u32CdCnt = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if (NULL == pstOut)
    return DM_INVALID;
  memset(&stCl, 0, sizeof(stCl));
  memset(acExecDev, 0, sizeof(acExecDev));
  if (i64BotIDOpt > 0)
  {
    iRc = bf_cluster_bot_managed_devices_list(i64BotIDOpt, acExecDev, sizeof(acExecDev), astNodes,
                                              BF_CLUSTER_NODE_MAX, &u32Cnt);
  }
  else
  {
    iRc = bf_cluster_node_list(0, astNodes, BF_CLUSTER_NODE_MAX, &u32Cnt);
  }
  if (DM_OK != iRc)
    return iRc;
  /* Preserve BF-692 deterministic anti-flap sort from bf_cluster_node_list(). */
  (void)bf_cluster_status_get(&stCl);
  u32CdCnt = bf_cluster_cooldown_list(astCds, 64u);

  if (DM_TRUE == bWithEnvelope)
    (void)bf_jbuf_append_s(pstOut, "{\"nodes\":[");
  else
    (void)bf_jbuf_append_c(pstOut, '[');
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (u32I > 0u)
      (void)bf_jbuf_append_c(pstOut, ',');
    bf_cl_upd__append_node_obj(pstOut, &astNodes[u32I], astCds, u32CdCnt);
  }
  (void)bf_jbuf_append_c(pstOut, ']');
  if (DM_TRUE == bWithEnvelope)
  {
    (void)bf_jbuf_append_s(pstOut, ",\"server_now_ms\":");
    (void)bf_jbuf_append_i64(pstOut, bf_now_utc_ms());
    (void)bf_jbuf_append_s(pstOut, ",\"primary_device_id\":");
    (void)bf_jbuf_append_json_str(pstOut, stCl.acPrimaryDeviceID);
    (void)bf_jbuf_append_s(pstOut, ",\"local_device_id\":");
    (void)bf_jbuf_append_json_str(pstOut, stCl.acLocalDeviceID);
    (void)bf_jbuf_append_s(pstOut, ",\"cluster_epoch\":");
    (void)bf_jbuf_append_u64(pstOut, stCl.u64ClusterEpoch);
    (void)bf_jbuf_append_s(pstOut, ",\"bot_id\":");
    (void)bf_jbuf_append_i64(pstOut, i64BotIDOpt);
    (void)bf_jbuf_append_s(pstOut, ",\"exec_device_id\":");
    (void)bf_jbuf_append_json_str(pstOut, acExecDev);
    (void)bf_jbuf_append_c(pstOut, '}');
  }
  return (DM_TRUE == pstOut->bOom) ? DM_ALLOC : DM_OK;
}

int bf_cluster_app_update_check_json(dm_in bool_t bForce, dm_io bf_jbuf_st *pstOut)
{
  int64 i64Now = bf_now_utc_ms();
  int64 i64Age = 0;
  int64 i64CooldownRem = 0;
  bool_t bUseCache = DM_FALSE;

  if (NULL == pstOut)
    return DM_INVALID;
  if ((DM_FALSE == bForce) && (s_stUpdateCache.i64CheckedAtMs > 0) &&
      (i64Now >= s_stUpdateCache.i64CheckedAtMs))
  {
    i64Age = i64Now - s_stUpdateCache.i64CheckedAtMs;
    if (i64Age < BF_APP_UPDATE_CACHE_TTL_MS)
    {
      bUseCache = DM_TRUE;
      i64CooldownRem = BF_APP_UPDATE_CACHE_TTL_MS - i64Age;
    }
  }
  if (DM_FALSE == bUseCache)
  {
    bf_dfx_ctx_st stDfx;
    memset(&s_stUpdateCache, 0, sizeof(s_stUpdateCache));
    s_stUpdateCache.i64CheckedAtMs = i64Now;
    s_stUpdateCache.bUpdateAvailable = DM_FALSE;
    s_stUpdateCache.bOfflineSkipped = DM_TRUE;
    bf_str_copy(s_stUpdateCache.acLatestVersion, sizeof(s_stUpdateCache.acLatestVersion),
                BF_APP_CURRENT_VERSION);
    i64CooldownRem = BF_APP_UPDATE_CACHE_TTL_MS;
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "APP_UPDATE_OFFLINE_SKIP";
    bf_dfx_log_emit_rl(DM_LOG_LEVEL_WARN, DM_LOG_MOD, __FILE__, __LINE__, &s_stUpdateOfflineRlBkt,
                       BF_DFX_RL_DEFAULT_WIN_MS, 2u, &stDfx, "ver=%s force=%d",
                       BF_APP_CURRENT_VERSION, (DM_TRUE == bForce) ? 1 : 0);
  }
  (void)bf_jbuf_append_s(pstOut, "{\"current_version\":");
  (void)bf_jbuf_append_json_str(pstOut, BF_APP_CURRENT_VERSION);
  (void)bf_jbuf_append_s(pstOut, ",\"latest_version\":");
  (void)bf_jbuf_append_json_str(pstOut, s_stUpdateCache.acLatestVersion);
  (void)bf_jbuf_append_s(pstOut, s_stUpdateCache.bUpdateAvailable ? ",\"update_available\":true"
                                                                  : ",\"update_available\":false");
  (void)bf_jbuf_append_s(pstOut, ",\"release_url\":");
  (void)bf_jbuf_append_json_str(pstOut, s_stUpdateCache.acReleaseUrl);
  (void)bf_jbuf_append_s(pstOut, ",\"release_notes\":");
  (void)bf_jbuf_append_json_str(pstOut, s_stUpdateCache.acReleaseNotes);
  (void)bf_jbuf_append_s(pstOut, ",\"checked_at_ms\":");
  (void)bf_jbuf_append_i64(pstOut, s_stUpdateCache.i64CheckedAtMs);
  (void)bf_jbuf_append_s(pstOut, ",\"cooldown_remaining_ms\":");
  (void)bf_jbuf_append_i64(pstOut, i64CooldownRem);
  (void)bf_jbuf_append_s(pstOut, s_stUpdateCache.bOfflineSkipped ? ",\"offline_skipped\":true}"
                                                                 : ",\"offline_skipped\":false}");
  return (DM_TRUE == pstOut->bOom) ? DM_ALLOC : DM_OK;
}
