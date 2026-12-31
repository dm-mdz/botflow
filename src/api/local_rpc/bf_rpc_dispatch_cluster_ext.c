/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_cluster_ext.c
 * @brief   L4 Local RPC 探针与集群诊断扩展分发器：
 *          - tool.diag.harness (5712)：真实 CLI 探针（缓存为空自动触发异步探测）；
 *          - dev.probe.vendor (6408)：异步调 catalog_probe_local_clis 按厂商过滤；
 *          - dev.diag.topology (6416)：真实 B5 节点拓扑（含直连地址与角色）；
 *          - dev.turn.cancel (6423)：真调 B2 bf_chat_turn_cancel + 同步通知 ACP 槽位取消。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.cext"

#include "bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/cua/bf_svc_cua_mgr.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_gate.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <stdio.h>
#include <string.h>

#define BF_RPC_PROBE_CAP 16u

static const char *bf__cext_crole_name(dm_in bf_cluster_role_et eRole)
{
  switch (eRole)
  {
  case BF_CROLE_STANDALONE:
    return "STANDALONE";
  case BF_CROLE_PRIMARY:
    return "PRIMARY";
  case BF_CROLE_LEASE_SUSPECT:
    return "LEASE_SUSPECT";
  case BF_CROLE_HANDOVER_FREEZING:
    return "HANDOVER_FREEZING";
  case BF_CROLE_FOLLOWER_SYNCED:
    return "FOLLOWER_SYNCED";
  case BF_CROLE_PREVOTE:
    return "PREVOTE";
  case BF_CROLE_CANDIDATE:
    return "CANDIDATE";
  default:
    return "UNKNOWN";
  }
}

static const char *bf__cext_bot_cap_name(dm_in bf_bot_dev_cap_et eCap)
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

static void bf__cext_append_probe_item(dm_io bf_jbuf_st *pstB, dm_in bool_t bComma,
                                       dm_in const bf_cat_probe_item_st *pstIt)
{
  const char *pcStatus = (DM_TRUE == pstIt->bAvailable)
                             ? "ok"
                             : ((DM_TRUE == pstIt->bAuthRequired) ? "unauthenticated" : "missing");
  bool_t bLoggedIn =
      ((DM_TRUE == pstIt->bAvailable) && (DM_FALSE == pstIt->bAuthRequired)) ? DM_TRUE : DM_FALSE;

  if (DM_TRUE == bComma)
  {
    bf__jbuf_append_n(pstB, ",", 1u);
  }
  bf__jbuf_append(pstB, "{");
  bf__jbuf_kv_str(pstB, DM_FALSE, "vendor", pstIt->acVendorID);
  bf__jbuf_kv_str(pstB, DM_TRUE, "cli", pstIt->acBinName);
  bf__jbuf_kv_str(pstB, DM_TRUE, "path", pstIt->acResolvedPath);
  bf__jbuf_kv_str(pstB, DM_TRUE, "custom_path", pstIt->acCustomPath);
  bf__jbuf_kv_str(pstB, DM_TRUE, "status", pcStatus);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "logged_in", bLoggedIn);
  bf__jbuf_kv_str(pstB, DM_TRUE, "version", pstIt->acVersion);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "timed_out", pstIt->bTimedOut);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "exit_code", (int64)pstIt->iExitCode);
  bf__jbuf_append(pstB, "}");
}

static void bf__cext_emit_probe_array_ex(dm_in const char *pcArrayKey,
                                         dm_in const char *pcVendorOpt,
                                         dm_in bool_t bWithRefreshMeta, dm_in bool_t bTriggered,
                                         dm_in bool_t bProbing, dm_in bool_t bThrottled,
                                         dm_in uint32 u32RetryAfterMs,
                                         dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_cat_probe_item_st astItems[BF_RPC_PROBE_CAP];
  uint32 u32Cnt = catalog_probe_results_get(astItems, BF_RPC_PROBE_CAP);
  uint32 u32I = 0u;
  uint32 u32Out = 0u;
  bf_jbuf_st stB;

  bf__jbuf_init(&stB, 768u);
  bf__jbuf_append(&stB, "{\"");
  bf__jbuf_append(&stB, pcArrayKey);
  bf__jbuf_append(&stB, "\":[");
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if ((NULL != pcVendorOpt) && ('\0' != pcVendorOpt[0]) &&
        (0 != strcmp(astItems[u32I].acVendorID, pcVendorOpt)))
    {
      continue;
    }
    bf__cext_append_probe_item(&stB, (u32Out > 0u) ? DM_TRUE : DM_FALSE, &astItems[u32I]);
    u32Out++;
  }
  bf__jbuf_append(&stB, "]");
  if (DM_TRUE == bWithRefreshMeta)
  {
    bf_cua_status_res_st stCua;
    bf__jbuf_kv_bool(&stB, DM_TRUE, "models_refresh_triggered", bTriggered);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "models_probing", bProbing);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "models_throttled", bThrottled);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "models_retry_after_ms", (uint64)u32RetryAfterMs);
    memset(&stCua, 0, sizeof(stCua));
    (void)bf_svc_cua_summary_get(&stCua);
    bf__jbuf_append(&stB, ",\"cua_driver\":{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "installed", stCua.bInstalled);
    bf__jbuf_kv_str(&stB, DM_TRUE, "source", stCua.acSource);
    bf__jbuf_kv_str(&stB, DM_TRUE, "path", stCua.acPath);
    bf__jbuf_kv_str(&stB, DM_TRUE, "version", stCua.acVersion);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "compat_ok", stCua.bCompatOk);
    bf__jbuf_kv_str(&stB, DM_TRUE, "upgrade_mode", stCua.acUpgradeMode);
    bf__jbuf_kv_str(&stB, DM_TRUE, "display_backend", stCua.acDisplayBackend);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append_n(&stB, "}", 1u);
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
}

static void bf__cext_emit_probe_array(dm_in const char *pcArrayKey, dm_in const char *pcVendorOpt,
                                      dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf__cext_emit_probe_array_ex(pcArrayKey, pcVendorOpt, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, 0u,
                               pfDone, pvUser);
}

static void bf__on_diag_harness_probe_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  const char *pcVendorOpt = NULL;
  uint64 u64SnapGen = 0u;
  bool_t bForce = DM_FALSE;

  if (NULL == pstW)
  {
    return;
  }
  pcVendorOpt = ('\0' != pstW->acAux[0]) ? pstW->acAux : NULL;
  bForce = (0 != pstW->i64Aux1) ? DM_TRUE : DM_FALSE;
  u64SnapGen = (uint64)pstW->i64Aux2;
  if (DM_OK != iRc)
  {
    if (DM_TRUE == bForce)
    {
      catalog_refresh_mark_done(pcVendorOpt, u64SnapGen);
    }
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, iRc, "catalog probe failed");
    dm_free_tag(pstW);
    return;
  }
  bf_cluster_sync_local_harnesses();
  if ((DM_TRUE == bForce) && (0u != u64SnapGen) &&
      (u64SnapGen != catalog_refresh_current_gen(pcVendorOpt)))
  {
    bf__cext_emit_probe_array_ex("harnesses", NULL, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE, 0u,
                                 pstW->pfDone, pstW->pvUser);
    dm_free_tag(pstW);
    return;
  }
  if (NULL != g_stLocalRpc.stOpt.pfOnModelReprobe)
  {
    g_stLocalRpc.stOpt.pfOnModelReprobe(bForce, pcVendorOpt, g_stLocalRpc.stOpt.pvModelReprobeUser);
  }
  else if (DM_TRUE == bForce)
  {
    catalog_refresh_mark_done(pcVendorOpt, u64SnapGen);
  }
  bf__cext_emit_probe_array_ex("harnesses", NULL, DM_TRUE, bForce, bForce, DM_FALSE, 0u,
                               pstW->pfDone, pstW->pvUser);
  dm_free_tag(pstW);
}

static void bf__on_dev_probe_vendor_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  const char *pcVendorOpt = NULL;
  if (NULL == pstW)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, iRc, "catalog probe failed");
    dm_free_tag(pstW);
    return;
  }
  bf_cluster_sync_local_harnesses();
  pcVendorOpt = ('\0' != pstW->acAux[0]) ? pstW->acAux : NULL;
  {
    bf_cluster_status_st stCl;
    memset(&stCl, 0, sizeof(stCl));
    if ((DM_OK == bf_cluster_status_get(&stCl)) && ('\0' != stCl.acLocalDeviceID[0]))
    {
      (void)bf_cluster_cooldown_clear(stCl.acLocalDeviceID, pcVendorOpt);
    }
  }
  if (NULL != g_stLocalRpc.stOpt.pfOnModelReprobe)
  {
    g_stLocalRpc.stOpt.pfOnModelReprobe(DM_TRUE, pcVendorOpt,
                                        g_stLocalRpc.stOpt.pvModelReprobeUser);
  }
  bf__cext_emit_probe_array("results", pcVendorOpt, pstW->pfDone, pstW->pvUser);
  dm_free_tag(pstW);
}

static void bf__on_diag_harness_override_saved(dm_in int iRc, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  const char *pcVendorOpt = NULL;
  bf_cat_admit_res_st stAdmit;
  int iProbeRc = DM_OK;
  if (NULL == pstW)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, iRc, "failed to persist harness override");
    dm_free_tag(pstW);
    return;
  }
  pcVendorOpt = ('\0' != pstW->acAux[0]) ? pstW->acAux : NULL;
  memset(&stAdmit, 0, sizeof(stAdmit));
  (void)catalog_refresh_try_admit(pcVendorOpt, DM_TRUE, DM_TRUE, &stAdmit);
  pstW->i64Aux2 = (int64)stAdmit.u64SnapGen;
  iProbeRc = catalog_probe_local_clis_ex(DM_TRUE, bf__on_diag_harness_probe_done, pstW);
  if (DM_OK != iProbeRc)
  {
    catalog_refresh_mark_done(pcVendorOpt, stAdmit.u64SnapGen);
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, iProbeRc, "failed to launch harness probe");
    dm_free_tag(pstW);
  }
}

static void bf__cext_upsert_override_ent(dm_io bf_cat_cli_override_ent_st *pastOverrides,
                                         dm_io uint32 *pu32Cnt, dm_in const char *pcVendor,
                                         dm_in const char *pcPath)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < *pu32Cnt; u32I++)
  {
    if (0 == strcmp(pastOverrides[u32I].acVendor, pcVendor))
    {
      bf_str_copy(pastOverrides[u32I].acPath, sizeof(pastOverrides[u32I].acPath), pcPath);
      return;
    }
  }
  if (*pu32Cnt < (uint32)BF_VENDOR_COUNT)
  {
    bf_str_copy(pastOverrides[*pu32Cnt].acVendor, sizeof(pastOverrides[*pu32Cnt].acVendor),
                pcVendor);
    bf_str_copy(pastOverrides[*pu32Cnt].acPath, sizeof(pastOverrides[*pu32Cnt].acPath), pcPath);
    (*pu32Cnt)++;
  }
}

static int bf__cext_collect_harness_overrides(dm_in const dm_json_val_t *pstRoot,
                                              dm_in const char *pcVendor,
                                              dm_out bf_cat_cli_override_ent_st *pastOverrides,
                                              dm_out uint32 *pu32Cnt,
                                              dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  uint32 u32V = 0u;
  *pu32Cnt = 0u;
  if (NULL == pstRoot)
  {
    return DM_OK;
  }
  for (u32V = 0u; u32V < (uint32)BF_VENDOR_COUNT; u32V++)
  {
    char acPtr[64];
    const char *pcVid = g_astBfVendors[u32V].pcID;
    (void)snprintf(acPtr, sizeof(acPtr), "/custom_paths/%s", pcVid);
    if (DM_TRUE == bf__json_has_key(pstRoot, acPtr))
    {
      if (DM_FALSE == bf__json_has_str(pstRoot, acPtr))
      {
        bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "custom_paths value must be string");
        return DM_INVALID;
      }
      bf__cext_upsert_override_ent(pastOverrides, pu32Cnt, pcVid, dm_json_str(pstRoot, acPtr, ""));
    }
  }
  if (DM_TRUE == bf__json_has_key(pstRoot, "/custom_path"))
  {
    if (DM_FALSE == bf__json_has_str(pstRoot, "/custom_path"))
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "custom_path must be string");
      return DM_INVALID;
    }
    if (('\0' == pcVendor[0]) || (NULL == bf_cat_vendor_by_id(pcVendor)))
    {
      bf__rpc_emit_err(pfDone, pvUser, BF_CAT_E_VENDOR_UNKNOWN, "invalid vendor for custom_path");
      return BF_CAT_E_VENDOR_UNKNOWN;
    }
    bf__cext_upsert_override_ent(pastOverrides, pu32Cnt, pcVendor,
                                 dm_json_str(pstRoot, "/custom_path", ""));
  }
  return DM_OK;
}

int bf__rpc_handle_tool_diag_harness(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                                     dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_cat_probe_item_st astItems[BF_RPC_PROBE_CAP];
  bf_cat_cli_override_ent_st astOverrides[BF_VENDOR_COUNT];
  uint32 u32Cnt = catalog_probe_results_get(astItems, BF_RPC_PROBE_CAP);
  uint32 u32OverrideCnt = 0u;
  bool_t bForce = (NULL != pstRoot) ? dm_json_bool(pstRoot, "/force", DM_FALSE) : DM_FALSE;
  bool_t bCustomPathChanged = DM_FALSE;
  const char *pcVendor = (NULL != pstRoot) ? dm_json_str(pstRoot, "/vendor", "") : "";
  const char *pcVendorOpt = ('\0' != pcVendor[0]) ? pcVendor : NULL;
  bf_cat_admit_res_st stAdmit;
  bf__rpc_async_wrap_st *pstW = NULL;
  int iRc = DM_OK;

  memset(&stAdmit, 0, sizeof(stAdmit));

  if ((0u != (u32Role & DM_ROLE_MOBILE)) && (NULL != pstRoot))
  {
    bool_t bHasCustom = bf__json_has_key(pstRoot, "/custom_path");
    uint32 u32V = 0u;
    for (u32V = 0u; (DM_FALSE == bHasCustom) && (u32V < (uint32)BF_VENDOR_COUNT); u32V++)
    {
      char acPtr[64];
      (void)snprintf(acPtr, sizeof(acPtr), "/custom_paths/%s", g_astBfVendors[u32V].pcID);
      if (DM_TRUE == bf__json_has_key(pstRoot, acPtr))
      {
        bHasCustom = DM_TRUE;
      }
    }
    if (DM_TRUE == bHasCustom)
    {
      bf__rpc_sec_deny_log("MOBILE_POLICY_DENY", DM_PERM, "rpc", u32Role, BF_RPC_TOOL_DIAG_HARNESS,
                           DM_CONN_ID_INVALID, "diag_harness_custom_path_forbidden");
      bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "mobile role cannot modify harness custom_path");
      return DM_PERM;
    }
  }

  memset(astOverrides, 0, sizeof(astOverrides));
  iRc = bf__cext_collect_harness_overrides(pstRoot, pcVendor, astOverrides, &u32OverrideCnt, pfDone,
                                           pvUser);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  if (u32OverrideCnt > 0u)
  {
    pstW = (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
    if (NULL == pstW)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
    pstW->pfDone = pfDone;
    pstW->pvUser = pvUser;
    pstW->i64Aux1 = 1;
    bf_str_copy(pstW->acAux, sizeof(pstW->acAux), pcVendor);
    if (1u == u32OverrideCnt)
    {
      iRc = catalog_cli_override_set(astOverrides[0].acVendor, astOverrides[0].acPath,
                                     bf__on_diag_harness_override_saved, pstW);
    }
    else
    {
      iRc = catalog_cli_overrides_set_batch(astOverrides, u32OverrideCnt,
                                            bf__on_diag_harness_override_saved, pstW);
    }
    if (DM_OK != iRc)
    {
      dm_free_tag(pstW);
      bf__rpc_emit_err(pfDone, pvUser, iRc, "failed to persist harness override");
      return iRc;
    }
    return DM_OK;
  }

  if ((DM_FALSE == bForce) && (u32Cnt > 0u))
  {
    bf_cluster_sync_local_harnesses();
    bf__cext_emit_probe_array_ex("harnesses", NULL, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE, 0u,
                                 pfDone, pvUser);
    return DM_OK;
  }

  /* BF-686 QA P1-5: 共享准入栅栏必须位于 catalog_probe_local_clis_ex 之前，节流态 0 扫描 */
  if (DM_TRUE == bForce)
  {
    (void)catalog_refresh_try_admit(pcVendorOpt, DM_TRUE, bCustomPathChanged, &stAdmit);
    if ((DM_FALSE == bCustomPathChanged) && (BF_CAT_ADMIT_RUN != stAdmit.eState))
    {
      bool_t bProbing = (BF_CAT_ADMIT_PROBING == stAdmit.eState) ? DM_TRUE : DM_FALSE;
      bool_t bThrottled = (BF_CAT_ADMIT_COOLDOWN == stAdmit.eState) ? DM_TRUE : DM_FALSE;
      bf__cext_emit_probe_array_ex("harnesses", NULL, DM_TRUE, DM_FALSE, bProbing, bThrottled,
                                   stAdmit.u32RetryAfterMs, pfDone, pvUser);
      return DM_OK;
    }
  }

  pstW = (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if (NULL == pstW)
  {
    if (DM_TRUE == bForce)
    {
      catalog_refresh_mark_done(pcVendorOpt, stAdmit.u64SnapGen);
    }
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;
  pstW->i64Aux1 = (DM_TRUE == bForce) ? 1 : 0;
  pstW->i64Aux2 = (int64)stAdmit.u64SnapGen;
  bf_str_copy(pstW->acAux, sizeof(pstW->acAux), pcVendor);
  iRc = catalog_probe_local_clis_ex(bForce, bf__on_diag_harness_probe_done, pstW);
  if (DM_OK != iRc)
  {
    if (DM_TRUE == bForce)
    {
      catalog_refresh_mark_done(pcVendorOpt, stAdmit.u64SnapGen);
    }
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, "failed to launch harness probe");
    return iRc;
  }
  return DM_OK;
}

int bf__rpc_handle_dev_probe_vendor(dm_in const dm_json_val_t *pstRoot,
                                    dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  const char *pcVendor = dm_json_str(pstRoot, "/vendor", "");
  bf__rpc_async_wrap_st *pstW =
      (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  int iRc = DM_OK;

  if (NULL == pstW)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;
  bf_str_copy(pstW->acAux, sizeof(pstW->acAux), pcVendor);
  iRc = catalog_probe_local_clis_ex(DM_TRUE, bf__on_dev_probe_vendor_done, pstW);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, "failed to launch vendor probe");
    return iRc;
  }
  return DM_OK;
}

int bf__rpc_handle_dev_diag_topology(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_bot_managed_dev_view_st astNodes[BF_CLUSTER_NODE_MAX];
  bf_cluster_status_st stStatus;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;
  bf_jbuf_st stB;

  memset(&stStatus, 0, sizeof(stStatus));
  (void)bf_cluster_status_get(&stStatus);
  iRc = bf_cluster_node_list(0, astNodes, BF_CLUSTER_NODE_MAX, &u32Cnt);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }

  bf__jbuf_init(&stB, 768u);
  bf__jbuf_append(&stB, "{\"peers\":[");
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    bf_cluster_node_st stFull;
    bool_t bIsLocal = (('\0' != stStatus.acLocalDeviceID[0]) &&
                       (0 == strcmp(astNodes[u32I].acDeviceID, stStatus.acLocalDeviceID)))
                          ? DM_TRUE
                          : DM_FALSE;
    const char *pcRole = "FOLLOWER";

    memset(&stFull, 0, sizeof(stFull));
    (void)bf_cluster_node_get(astNodes[u32I].acDeviceID, &stFull);
    if (DM_TRUE == bIsLocal)
    {
      pcRole = bf__cext_crole_name(stStatus.eRole);
    }
    else if (('\0' != stStatus.acPrimaryDeviceID[0]) &&
             (0 == strcmp(astNodes[u32I].acDeviceID, stStatus.acPrimaryDeviceID)))
    {
      pcRole = "PRIMARY";
    }
    else if (BF_ROLE_TIER_CONTROL_ONLY == astNodes[u32I].u32RoleTier)
    {
      pcRole = "CONTROL_ONLY";
    }

    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_str(&stB, DM_FALSE, "device_id", astNodes[u32I].acDeviceID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "name", astNodes[u32I].acName);
    bf__jbuf_kv_str(&stB, DM_TRUE, "os", astNodes[u32I].acOs);
    bf__jbuf_kv_str(&stB, DM_TRUE, "role", pcRole);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "online", astNodes[u32I].bOnline);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "rtt_ms", (uint64)astNodes[u32I].u32RttMs);
    bf__jbuf_kv_str(&stB, DM_TRUE, "addr_lan", stFull.acAddrLan);
    bf__jbuf_kv_str(&stB, DM_TRUE, "bot_cap", bf__cext_bot_cap_name(astNodes[u32I].eBotCap));
    bf__jbuf_kv_bool(&stB, DM_TRUE, "is_local", bIsLocal);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "]}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

int bf__rpc_handle_dev_turn_cancel(dm_in const dm_json_val_t *pstRoot,
                                   dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  const char *pcOriginDev = dm_json_str(pstRoot, "/origin_device_id", "");
  int64 i64OriginTurnID = dm_json_int(pstRoot, "/origin_turn_id", 0);
  const char *pcBotUid = dm_json_str(pstRoot, "/bot_uid", "");
  int64 i64TurnID = dm_json_int(pstRoot, "/turn_id", 0);
  int64 i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  int iHookRc = DM_OK;
  bf__rpc_async_wrap_st *pstW = NULL;
  int iRc = DM_OK;

  if ('\0' != pcOriginDev[0])
  {
    int64 i64UseOriginTurn = (i64OriginTurnID > 0) ? i64OriginTurnID : i64TurnID;
    if ((i64UseOriginTurn <= 0) && ('\0' == pcBotUid[0]))
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "origin_turn_id or bot_uid required");
      return DM_INVALID;
    }
    if (i64UseOriginTurn > 0)
    {
      bf_cluster_rturn_in_release(pcOriginDev, i64UseOriginTurn);
    }
    if (NULL != g_stLocalRpc.stOpt.pfOnRemoteTurnCancel)
    {
      (void)g_stLocalRpc.stOpt.pfOnRemoteTurnCancel(pcOriginDev, i64UseOriginTurn, pcBotUid,
                                                    g_stLocalRpc.stOpt.pvRemoteTurnCancelUser);
    }
    bf__rpc_emit_ok(pfDone, pvUser);
    return DM_OK;
  }

  if ((i64TurnID <= 0) && (i64BotID <= 0))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "turn_id or bot_id required");
    return DM_INVALID;
  }

  /* 同步通知已挂载的 L4 ACP 槽位取消回调 */
  if (NULL != g_stLocalRpc.stOpt.pfOnTurnCancel)
  {
    iHookRc =
        g_stLocalRpc.stOpt.pfOnTurnCancel(i64TurnID, i64BotID, g_stLocalRpc.stOpt.pvTurnCancelUser);
  }

  if (i64TurnID <= 0)
  {
    if (NULL == g_stLocalRpc.stOpt.pfOnTurnCancel)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "turn_id required");
      return DM_INVALID;
    }
    if (DM_OK != iHookRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iHookRc, NULL);
      return iHookRc;
    }
    bf__rpc_emit_ok(pfDone, pvUser);
    return DM_OK;
  }

  pstW = (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if (NULL == pstW)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;
  iRc = bf_chat_turn_cancel(i64TurnID, i64BotID, bf__rpc_on_simple_rc, pstW);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  return DM_OK;
}

int bf__rpc_handle_dev_turn_steer(dm_in const dm_json_val_t *pstRoot,
                                  dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  const char *pcOriginDev = dm_json_str(pstRoot, "/origin_device_id", "");
  int64 i64OriginTurnID = dm_json_int(pstRoot, "/origin_turn_id", 0);
  int64 i64TurnID = dm_json_int(pstRoot, "/turn_id", 0);
  int64 i64UseTurn = (i64OriginTurnID > 0) ? i64OriginTurnID : i64TurnID;
  const char *pcBotUid = dm_json_str(pstRoot, "/bot_uid", "");
  const char *pcPrompt = dm_json_str(
      pstRoot, "/prompt", dm_json_str(pstRoot, "/text", dm_json_str(pstRoot, "/body_text", "")));
  const char *pcAttach = dm_json_str(pstRoot, "/attachments_json", "[]");
  int iRc = DM_OK;

  if (('\0' == pcOriginDev[0]) || ((i64UseTurn <= 0) && ('\0' == pcBotUid[0])))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "origin_device_id and origin_turn_id required");
    return DM_INVALID;
  }
  if (NULL == g_stLocalRpc.stOpt.pfOnRemoteTurnSteer)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_UNSUPPORTED, "remote turn steer unsupported");
    return DM_UNSUPPORTED;
  }
  iRc = g_stLocalRpc.stOpt.pfOnRemoteTurnSteer(pcOriginDev, dm_json_str(pstRoot, "/turn_uid", ""),
                                               i64UseTurn, pcBotUid, pcPrompt, pcAttach,
                                               g_stLocalRpc.stOpt.pvRemoteTurnSteerUser);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  bf__rpc_emit_ok(pfDone, pvUser);
  return DM_OK;
}

/* ======================== dev.sync.oplog_pull (6411) 真实 DB 查询 ======================== */

typedef struct bf__oplog_pull_ctx
{
  uint64 u64Epoch;
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__oplog_pull_ctx_st;

static void bf__oplog_pull_done(dm_in int iRc, dm_in const char *pcRawResp, dm_io void *pvUser)
{
  bf__oplog_pull_ctx_st *pstC = (bf__oplog_pull_ctx_st *)pvUser;
  bf_jbuf_st stB;
  const char *pcItems = "[]";
  size_t uItemsLen = 2u;

  if (NULL == pstC)
    return;
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc,
                     (BF_SYNC_E_SNAPSHOT_REQUIRED == iRc) ? "peer offline >30d tombstone window"
                                                          : NULL);
    dm_free_tag(pstC);
    return;
  }

  if (NULL != pcRawResp)
  {
    const char *pcArr = strstr(pcRawResp, "\"tombstones\":");
    if (NULL != pcArr)
    {
      const char *pcStart = strchr(pcArr, '[');
      const char *pcEnd = (NULL != pcStart) ? strrchr(pcStart, ']') : NULL;
      if ((NULL != pcStart) && (NULL != pcEnd) && (pcEnd >= pcStart))
      {
        pcItems = pcStart;
        uItemsLen = (size_t)(pcEnd - pcStart + 1);
      }
    }
  }

  bf__jbuf_init(&stB, uItemsLen + 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "epoch", pstC->u64Epoch);
  bf__jbuf_append(&stB, ",\"items\":");
  bf__jbuf_append_n(&stB, pcItems, uItemsLen);
  bf__jbuf_append(&stB, ",\"tombstones\":");
  bf__jbuf_append_n(&stB, pcItems, uItemsLen);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "has_more", DM_FALSE);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
  dm_free_tag(pstC);
}

int bf__rpc_handle_dev_sync_oplog_pull(dm_in const dm_json_val_t *pstRoot,
                                       dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int64 i64SinceMs = dm_json_int(pstRoot, "/since_ms", 0);
  int64 i64Now = bf_now_utc_ms();
  const char *pcPeer = dm_json_str(pstRoot, "/peer_id", "");
  bf_cluster_status_st stS;
  bf__oplog_pull_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  memset(&stS, 0, sizeof(stS));
  (void)bf_cluster_status_get(&stS);
  if ((i64SinceMs > 0) && ((i64Now - i64SinceMs) > BF_SYNC_TOMBSTONE_KEEP_MS))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_SYNC_E_SNAPSHOT_REQUIRED,
                     "peer offline >30d tombstone window");
    return BF_SYNC_E_SNAPSHOT_REQUIRED;
  }

  pstC = (bf__oplog_pull_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstC->u64Epoch = stS.u64ClusterEpoch;
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;

  iRc = sync_oplog_pull_async(pcPeer, i64SinceMs, i64Now, bf__oplog_pull_done, pstC);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstC);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  return DM_OK;
}

/* ======================== dev.sec.todo_proxy_{open,answer} & turn.reconcile
 * ======================== */

int bf__rpc_handle_dev_sec_todo_proxy_open(dm_in const dm_json_val_t *pstRoot,
                                           dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_sec_todo_req_st stReq;
  char acTodoID[64];
  const char *pcKind = dm_json_str(pstRoot, "/kind", "mcp_tool");
  const char *pcProjUid = dm_json_str(pstRoot, "/proj_uid", "");
  const char *pcConvUid = dm_json_str(pstRoot, "/conv_uid", "");
  const char *pcBotUid = dm_json_str(pstRoot, "/bot_uid", "");
  const char *pcTurnUid = dm_json_str(pstRoot, "/turn_uid", "");
  bf_jbuf_st stB;
  int iRc = DM_OK;

  memset(&stReq, 0, sizeof(stReq));
  memset(acTodoID, 0, sizeof(acTodoID));
  stReq.eKind =
      (0 == strcmp(pcKind, "takeover"))
          ? BF_SEC_TODO_TAKEOVER
          : ((0 == strcmp(pcKind, "acp_perm")) ? BF_SEC_TODO_ACP_PERM : BF_SEC_TODO_MCP_TOOL);
  /* BF-638 P2-3: 优先按全局 UID 映射到本机外键，未命中即失败关闭避免串写外国数值 ID */
  if ('\0' != pcProjUid[0])
  {
    stReq.i64ProjID = bf_ws_proj_find_id_by_uid_cached(pcProjUid);
    if (stReq.i64ProjID <= 0)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_NOT_FOUND, "proj_uid not found");
      return DM_NOT_FOUND;
    }
  }
  else
  {
    stReq.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  }
  if ('\0' != pcConvUid[0])
  {
    stReq.i64ConvID = bf_chat_conv_find_id_by_uid_cached(pcConvUid);
    if (stReq.i64ConvID <= 0)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_NOT_FOUND, "conv_uid not found");
      return DM_NOT_FOUND;
    }
  }
  else
  {
    stReq.i64ConvID = dm_json_int(pstRoot, "/conv_id", 0);
  }
  if ('\0' != pcBotUid[0])
  {
    stReq.i64BotID = bf_chat_bot_find_id_by_uid_cached(pcBotUid);
    if (stReq.i64BotID <= 0)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_NOT_FOUND, "bot_uid not found");
      return DM_NOT_FOUND;
    }
  }
  else
  {
    stReq.i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  }
  stReq.i64TurnID = dm_json_int(pstRoot, "/turn_id", 0);
  stReq.pcTurnUID = ('\0' != pcTurnUid[0]) ? pcTurnUid : NULL;
  stReq.pcTitle = dm_json_str(pstRoot, "/title", "Remote approval required");
  stReq.pcScopePattern = dm_json_str(pstRoot, "/scope_pattern", "");
  stReq.pcOptionsJson = dm_json_str(pstRoot, "/options_json", "[\"approve\",\"deny\"]");
  stReq.pcOriginDeviceID = dm_json_str(pstRoot, "/origin_device_id", g_stLocalRpc.acLocalDeviceID);

  iRc = gate_todo_open(&stReq, acTodoID, sizeof(acTodoID));
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "todo_id", acTodoID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "status", "open");
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

typedef struct bf__proxy_cas_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
  int64 i64BotID;
  int64 i64ActorBotID;
  bool_t bIsHuman;
  char acTodoID[64];
  char acAction[32];
  char acOriginDev[64];
  char acRefID[65];
  char acNote[256];
  char *pcAnswerJson;
} bf__proxy_cas_ctx_st;

static void bf__proxy_cas_free(dm_io bf__proxy_cas_ctx_st *pstC)
{
  if (NULL != pstC)
  {
    if (NULL != pstC->pcAnswerJson)
    {
      dm_free_tag(pstC->pcAnswerJson);
    }
    dm_free_tag(pstC);
  }
}

static void bf__on_proxy_cas_done(dm_in int iRc, dm_in const char *pcTodoID, dm_io void *pvUser)
{
  bf__proxy_cas_ctx_st *pstC = (bf__proxy_cas_ctx_st *)pvUser;
  const char *pcTid = NULL;
  bf_jbuf_st stB;
  if (NULL == pstC)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, NULL);
    bf__proxy_cas_free(pstC);
    return;
  }
  pcTid = (NULL != pcTodoID) ? pcTodoID : pstC->acTodoID;
  bf__rpc_presence_leave_wait(pstC->i64BotID, pcTid, "");
  bf__rpc_wake_todo_origin(pstC->acOriginDev, pcTid, pstC->acAction, pstC->pcAnswerJson,
                           pstC->acRefID, pstC->acNote, pstC->bIsHuman, pstC->i64ActorBotID);
  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "todo_id", pcTid);
  bf__jbuf_kv_str(&stB, DM_TRUE, "action", pstC->acAction);
  bf__jbuf_kv_str(&stB, DM_TRUE, "decided_on", g_stLocalRpc.acLocalDeviceID);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
  bf__proxy_cas_free(pstC);
}

int bf__rpc_handle_dev_sec_todo_proxy_answer(dm_in const dm_json_val_t *pstRoot,
                                             dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_sec_todo_cas_ans_st stAns;
  bf__proxy_cas_ctx_st *pstC = NULL;
  const char *pcActorUid = dm_json_str(pstRoot, "/actor_bot_uid", "");
  int iRc = DM_OK;

  memset(&stAns, 0, sizeof(stAns));
  stAns.pcTodoID = dm_json_str(pstRoot, "/todo_id", "");
  stAns.pcAction = dm_json_str(pstRoot, "/action", NULL);
  if ((NULL == stAns.pcAction) || ('\0' == stAns.pcAction[0]))
  {
    stAns.pcAction = dm_json_str(pstRoot, "/decision", "approve");
  }
  stAns.pcAnswerJson = dm_json_str(pstRoot, "/answer_json", "{}");
  stAns.pcRefID = dm_json_str(pstRoot, "/ref_id", "");
  stAns.pcNote = dm_json_str(pstRoot, "/note", "");
  stAns.bIsHuman = dm_json_bool(pstRoot, "/is_human", DM_TRUE);
  stAns.i64ActorBotID = dm_json_int(pstRoot, "/actor_bot_id", 0);
  if ('\0' != pcActorUid[0])
  {
    int64 i64MappedActor = bf_chat_bot_find_id_by_uid_cached(pcActorUid);
    stAns.i64ActorBotID = (i64MappedActor > 0) ? i64MappedActor : 0;
  }

  if ('\0' == stAns.pcTodoID[0])
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "todo_id required");
    return DM_INVALID;
  }
  pstC = (bf__proxy_cas_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;
  pstC->bIsHuman = stAns.bIsHuman;
  pstC->i64ActorBotID = stAns.i64ActorBotID;
  bf_str_copy(pstC->acTodoID, sizeof(pstC->acTodoID), stAns.pcTodoID);
  bf_str_copy(pstC->acAction, sizeof(pstC->acAction), stAns.pcAction);
  bf_str_copy(pstC->acRefID, sizeof(pstC->acRefID), stAns.pcRefID);
  bf_str_copy(pstC->acNote, sizeof(pstC->acNote), stAns.pcNote);
  (void)gate_todo_origin_get(stAns.pcTodoID, pstC->acOriginDev, sizeof(pstC->acOriginDev));
  if ((NULL != stAns.pcAnswerJson) && ('\0' != stAns.pcAnswerJson[0]))
  {
    size_t uALen = strlen(stAns.pcAnswerJson);
    pstC->pcAnswerJson = (char *)dm_malloc_tag(uALen + 1u, BF_RPC_MEM_TAG);
    if (NULL != pstC->pcAnswerJson)
    {
      memcpy(pstC->pcAnswerJson, stAns.pcAnswerJson, uALen + 1u);
    }
  }
  {
    bf_sec_todo_item_st *pastTodos =
        (bf_sec_todo_item_st *)dm_calloc_tag(64u, sizeof(*pastTodos), BF_RPC_MEM_TAG);
    uint32 u32Cnt = 0u;
    uint32 u32I = 0u;
    if ((NULL != pastTodos) && (DM_OK == gate_todo_list(0, "pending", pastTodos, 64u, &u32Cnt)))
    {
      for (u32I = 0u; u32I < u32Cnt; u32I++)
      {
        if (0 == strcmp(pastTodos[u32I].acTodoID, stAns.pcTodoID))
        {
          pstC->i64BotID = pastTodos[u32I].i64BotID;
          break;
        }
      }
    }
    if (NULL != pastTodos)
    {
      dm_free_tag(pastTodos);
    }
  }
  iRc = gate_todo_answer_cas_async(&stAns, bf__on_proxy_cas_done, pstC);
  if (DM_OK != iRc)
  {
    bf__proxy_cas_free(pstC);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  return DM_OK;
}

static void bf__cext_refresh_stream_presence(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                             dm_in int64 i64TurnID, dm_in const char *pcTag,
                                             dm_in const char *pcPayload, dm_in size_t uPLen)
{
  bf_push_presence_st stCur;
  bf_push_presence_set_st stSet;
  bool_t bIsChunk = ((NULL != pcTag) && (0 == strcmp(pcTag, "turn_delta"))) ? DM_TRUE : DM_FALSE;

  if ((i64BotID <= 0) && (NULL != pcPayload) && (uPLen > 0u))
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstPDoc = dm_json_read(pcPayload, uPLen, 65536u, &iErr);
    if (NULL != pstPDoc)
    {
      const dm_json_val_t *pstPR = dm_json_doc_root(pstPDoc);
      i64BotID = dm_json_int(pstPR, "/bot_id", 0);
      if (i64ConvID <= 0)
      {
        i64ConvID = dm_json_int(pstPR, "/conv_id", 0);
      }
      if (i64TurnID <= 0)
      {
        i64TurnID = dm_json_int(pstPR, "/turn_id", 0);
      }
      dm_json_doc_free(pstPDoc);
    }
  }
  if (i64BotID <= 0)
  {
    return;
  }
  memset(&stCur, 0, sizeof(stCur));
  if ((DM_OK == push_presence_get(i64BotID, &stCur)) && (BF_BOT_ST_IDLE != stCur.eState) &&
      (BF_BOT_ST_ERROR != stCur.eState) && (BF_BOT_ST_OFFLINE != stCur.eState))
  {
    if ((BF_BOT_ST_STARTING == stCur.eState) && (DM_TRUE == bIsChunk))
    {
      const char *pcExecPeer = ('\0' != stCur.acExecDeviceID[0]) ? stCur.acExecDeviceID : "remote";
      memset(&stSet, 0, sizeof(stSet));
      stSet.i64BotID = i64BotID;
      stSet.eState = BF_BOT_ST_STREAMING;
      stSet.i64ActiveTurnID = (i64TurnID > 0) ? i64TurnID : stCur.i64ActiveTurnID;
      stSet.i64ActiveConvID = (i64ConvID > 0) ? i64ConvID : stCur.i64ActiveConvID;
      stSet.pcExecDeviceID = stCur.acExecDeviceID;
      (void)push_presence_set_remote(pcExecPeer, 0u, 0u, &stSet);
      return;
    }
    (void)push_presence_heartbeat(i64BotID, (i64TurnID > 0) ? i64TurnID : stCur.i64ActiveTurnID);
    return;
  }
  if ((i64TurnID <= 0) && (i64ConvID <= 0))
  {
    return;
  }
  {
    const char *pcExecPeer = ('\0' != stCur.acExecDeviceID[0]) ? stCur.acExecDeviceID : "remote";
    memset(&stSet, 0, sizeof(stSet));
    stSet.i64BotID = i64BotID;
    stSet.eState = (DM_TRUE == bIsChunk) ? BF_BOT_ST_STREAMING : BF_BOT_ST_STARTING;
    stSet.i64ActiveTurnID = i64TurnID;
    stSet.i64ActiveConvID = i64ConvID;
    stSet.pcExecDeviceID = ('\0' != stCur.acExecDeviceID[0]) ? stCur.acExecDeviceID : "";
    (void)push_presence_set_remote(pcExecPeer, 0u, 0u, &stSet);
  }
}

typedef struct bf__cext_reconcile_rpc_ctx
{
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__cext_reconcile_rpc_ctx_st;

static void bf__cext_on_reconcile_done(dm_in int iRc, dm_in bool_t bAlreadyTerminal,
                                       dm_io void *pvUser)
{
  bf__cext_reconcile_rpc_ctx_st *pstC = (bf__cext_reconcile_rpc_ctx_st *)pvUser;
  bf_cluster_status_st stS;
  bf_jbuf_st stB;

  if (NULL == pstC)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, "turn reconcile failed");
    dm_free_tag(pstC);
    return;
  }
  if (DM_TRUE == bAlreadyTerminal)
  {
    static const char s_acAf[] = "{\"ok\":true,\"reconciled\":false,\"already_faulted\":true}";
    bf__rpc_emit_done(pstC->pfDone, pstC->pvUser, DM_OK, s_acAf, sizeof(s_acAf) - 1u);
    dm_free_tag(pstC);
    return;
  }
  if (NULL != g_stLocalRpc.stOpt.pfOnRemoteStreamEv)
  {
    g_stLocalRpc.stOpt.pfOnRemoteStreamEv(pstC->i64TurnID, pstC->i64ConvID, pstC->i64BotID, NULL,
                                          NULL, 0u, g_stLocalRpc.stOpt.pvRemoteStreamEvUser);
  }
  memset(&stS, 0, sizeof(stS));
  (void)bf_cluster_status_get(&stS);
  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "reconciled", DM_TRUE);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "epoch", stS.u64ClusterEpoch);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
  dm_free_tag(pstC);
}

int bf__rpc_handle_dev_turn_reconcile(dm_in const dm_json_val_t *pstRoot,
                                      dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int64 i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  int64 i64BindEpoch = dm_json_int(pstRoot, "/bind_epoch", 0);
  int64 i64TurnID = dm_json_int(pstRoot, "/turn_id", 0);
  int64 i64ConvID = dm_json_int(pstRoot, "/conv_id", 0);
  const char *pcStatus = dm_json_str(pstRoot, "/status", "");
  const char *pcReply = dm_json_str(pstRoot, "/reply_text", "");
  const char *pcThinking = dm_json_str(pstRoot, "/thinking", NULL);
  int64 i64ThinkingMs = dm_json_int(pstRoot, "/thinking_ms", 0);
  const char *pcUsage = dm_json_str(pstRoot, "/usage_json", "{}");
  bf_cluster_status_st stS;
  bf_jbuf_st stB;
  int iRc = DM_OK;

  if (DM_TRUE == dm_json_bool(pstRoot, "/stream_event", DM_FALSE))
  {
    const char *pcTag = dm_json_str(pstRoot, "/event_tag", "turn_delta");
    const char *pcPayload = dm_json_str(pstRoot, "/payload_json", "");
    size_t uPLen = strlen(pcPayload);
    bf_cluster_rturn_note_stream_activity(i64TurnID, pcTag, pcPayload);
    if (uPLen > 0u)
    {
      if (0 == strcmp(pcTag, "acp.usage"))
      {
        (void)push_emit_remote((uint16)BF_TOPIC_TURN_METRIC, "turn.metric", pcPayload,
                               (uint32)uPLen);
      }
      else
      {
        (void)push_emit_remote((uint16)BF_TOPIC_TURN_STREAM,
                               ('\0' != pcTag[0]) ? pcTag : "turn_delta", pcPayload, (uint32)uPLen);
        if (NULL != g_stLocalRpc.stOpt.pfOnRemoteStreamEv)
        {
          g_stLocalRpc.stOpt.pfOnRemoteStreamEv(
              i64TurnID, i64ConvID, i64BotID, ('\0' != pcTag[0]) ? pcTag : "turn_delta", pcPayload,
              uPLen, g_stLocalRpc.stOpt.pvRemoteStreamEvUser);
        }
      }
    }
    bf__cext_refresh_stream_presence(i64BotID, i64ConvID, i64TurnID, pcTag, pcPayload, uPLen);
    bf__rpc_emit_ok(pfDone, pvUser);
    return DM_OK;
  }

  if (NULL == pcThinking)
  {
    pcThinking = dm_json_str(pstRoot, "/thinking_text", "");
  }
  if ((i64BotID > 0) && (i64BindEpoch > 0))
  {
    iRc = bf_cluster_verify_bot_bind_epoch(i64BotID, i64BindEpoch);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, "stale bot bind_epoch");
      return iRc;
    }
  }
  (void)sync_trigger_reconcile("dev.turn.reconcile");

  if ((i64TurnID > 0) && (i64ConvID > 0) && (i64BotID > 0) && ('\0' != pcStatus[0]))
  {
    bf__cext_reconcile_rpc_ctx_st *pstC = NULL;
    bf_cluster_rturn_reconcile_in_st stIn;
    if (DM_TRUE == bf_cluster_rturn_is_faulted(i64TurnID))
    {
      static const char s_acAf[] = "{\"ok\":true,\"reconciled\":false,\"already_faulted\":true}";
      bf__rpc_emit_done(pfDone, pvUser, DM_OK, s_acAf, sizeof(s_acAf) - 1u);
      return DM_OK;
    }
    pstC = (bf__cext_reconcile_rpc_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
    if (NULL == pstC)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
    pstC->i64TurnID = i64TurnID;
    pstC->i64ConvID = i64ConvID;
    pstC->i64BotID = i64BotID;
    pstC->pfDone = pfDone;
    pstC->pvUser = pvUser;
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64TurnID = i64TurnID;
    stIn.i64ConvID = i64ConvID;
    stIn.i64BotID = i64BotID;
    stIn.pcStatus = pcStatus;
    stIn.pcReplyText = pcReply;
    stIn.pcThinkingText = pcThinking;
    stIn.i64ThinkingMs = i64ThinkingMs;
    stIn.pcUsageJson = pcUsage;
    stIn.pcExecDev = dm_json_str(pstRoot, "/exec_device_id", "");
    stIn.pcVendor = dm_json_str(pstRoot, "/vendor", "");
    stIn.pcErrCode = dm_json_str(pstRoot, "/error_code", "");
    stIn.u32CooldownSec = (uint32)dm_json_u64(pstRoot, "/cooldown_sec", 0u);
    stIn.i64CooldownResetAtMs = dm_json_int(pstRoot, "/cooldown_reset_at_ms", 0);
    stIn.pcTtlSource = dm_json_str(pstRoot, "/ttl_source", "default_ttl");
    iRc = bf_cluster_rturn_reconcile_finish_async(&stIn, bf__cext_on_reconcile_done, pstC);
    if (DM_OK != iRc)
    {
      dm_free_tag(pstC);
      bf__rpc_emit_err(pfDone, pvUser, iRc, "turn reconcile submit failed");
    }
    return iRc;
  }

  memset(&stS, 0, sizeof(stS));
  (void)bf_cluster_status_get(&stS);
  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "reconciled", DM_TRUE);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "epoch", stS.u64ClusterEpoch);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

int bf__rpc_handle_dev_node_update(dm_in const dm_json_val_t *pstRoot,
                                   dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  const char *pcAction = dm_json_str(pstRoot, "/action", "");
  const char *pcDevID = dm_json_str(pstRoot, "/device_id", "");
  bool_t bRemove = dm_json_bool(pstRoot, "/remove", DM_FALSE);
  bf_jbuf_st stB;
  int iRc = DM_OK;

  if ((0 == strcmp(pcAction, "remove")) || (DM_TRUE == bRemove))
  {
    iRc = bf_cluster_node_remove(pcDevID);
    if (DM_OK != iRc)
    {
      const char *pcMsg = (DM_BUSY == iRc)
                              ? "cannot remove online device"
                              : ((DM_PERM == iRc) ? "cannot remove local device" : NULL);
      bf__rpc_emit_err(pfDone, pvUser, iRc, pcMsg);
      return iRc;
    }
    bf__jbuf_init(&stB, 128u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "removed", DM_TRUE);
    bf__jbuf_kv_str(&stB, DM_TRUE, "device_id", pcDevID);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  if (0 == strcmp(pcAction, "prune_offline"))
  {
    uint32 u32Pruned = 0u;
    int64 i64MaxAgeMs = dm_json_int(pstRoot, "/max_age_ms", (int64)BF_CLUSTER_GHOST_PRUNE_MS);
    iRc = bf_cluster_node_prune_offline(bf_now_utc_ms(), i64MaxAgeMs, &u32Pruned);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bf__jbuf_init(&stB, 128u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "pruned", (uint64)u32Pruned);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  if (0 == strcmp(pcAction, "clear_cooldown"))
  {
    const char *pcVendorOpt = dm_json_str(pstRoot, "/vendor", NULL);
    uint32 u32Cleared = bf_cluster_cooldown_clear(pcDevID, pcVendorOpt);
    bf__jbuf_init(&stB, 160u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "cleared", (uint64)u32Cleared);
    bf__jbuf_kv_str(&stB, DM_TRUE, "device_id", pcDevID);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  if (('\0' != pcAction[0]) && (0 != strcmp(pcAction, "update")))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "unsupported dev.node.update action");
    return DM_INVALID;
  }
  {
    int iMetered = -1;
    if (DM_TRUE == bf__json_has_bool(pstRoot, "/is_metered"))
    {
      iMetered = (DM_TRUE == dm_json_bool(pstRoot, "/is_metered", DM_FALSE)) ? 1 : 0;
    }
    iRc = bf_cluster_node_update(pcDevID, dm_json_str(pstRoot, "/name", NULL),
                                 (uint32)dm_json_u64(pstRoot, "/role_tier", 0u), iMetered);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bf__rpc_emit_ok(pfDone, pvUser);
    return DM_OK;
  }
}

void bf__rpc_append_conv_telemetry(dm_io bf_jbuf_st *pstB, dm_in const void *pvTelemetry)
{
  const bf_chat_conv_telemetry_st *pstT = (const bf_chat_conv_telemetry_st *)pvTelemetry;

  if ((NULL == pstB) || (NULL == pstT) ||
      ((DM_TRUE != pstT->bPresent) && ('\0' == pstT->acLastTurnStatus[0])))
  {
    return;
  }
  bf__jbuf_append(pstB, ",\"telemetry\":{");
  bf__jbuf_kv_i64(pstB, DM_FALSE, "turn_id", pstT->i64TurnID);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "bot_id", pstT->i64BotID);
  bf__jbuf_kv_u64(pstB, DM_TRUE, "used_tokens", pstT->u64UsedTokens);
  bf__jbuf_kv_u64(pstB, DM_TRUE, "context_window", pstT->u64ContextWindow);
  bf__jbuf_kv_str(pstB, DM_TRUE, "context_source",
                  ('\0' != pstT->acContextSource[0]) ? pstT->acContextSource : "none");
  bf__jbuf_kv_bool(pstB, DM_TRUE, "context_known", pstT->bContextKnown);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "ttft_ms", pstT->i64TtftMs);
  bf__jbuf_append(pstB, ",\"output_tps\":");
  bf__jbuf_append_f64(pstB, pstT->dOutputTps);
  bf__jbuf_append(pstB, ",\"cache_hit_rate\":");
  bf__jbuf_append_f64(pstB, pstT->dCacheHitRate);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "elapsed_ms", pstT->i64ElapsedMs);
  bf__jbuf_kv_u64(pstB, DM_TRUE, "input_tokens", pstT->u64InputTokens);
  bf__jbuf_kv_u64(pstB, DM_TRUE, "output_tokens", pstT->u64OutputTokens);
  bf__jbuf_kv_u64(pstB, DM_TRUE, "cached_input_tokens", pstT->u64CachedInputTokens);
  bf__jbuf_kv_str(pstB, DM_TRUE, "last_turn_status", pstT->acLastTurnStatus);
  bf__jbuf_append(pstB, "}");
}

void bf__rpc_chat_on_msg_history_ex(dm_in int iRc, dm_in const void *pvMsgs, dm_in uint32 u32Count,
                                    dm_in bool_t bHasMore, dm_in const void *pvTelemetry,
                                    dm_io void *pvUser)
{
  const bf_chat_msg_st *pastMsgs = (const bf_chat_msg_st *)pvMsgs;
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  uint32 u32I = 0u;
  if (NULL == pstW)
    return;
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, iRc, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "has_more", bHasMore);
  bf__jbuf_append(&stB, ",\"items\":[");
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    if (u32I > 0u)
      bf__jbuf_append_n(&stB, ",", 1u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_i64(&stB, DM_FALSE, "id", pastMsgs[u32I].i64ID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "msg_uid", pastMsgs[u32I].acMsgUID);
    if ('\0' != pastMsgs[u32I].acClientMsgID[0])
    {
      bf__jbuf_kv_str(&stB, DM_TRUE, "client_msg_id", pastMsgs[u32I].acClientMsgID);
    }
    bf__jbuf_kv_i64(&stB, DM_TRUE, "conv_id", pastMsgs[u32I].i64ConvID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "conv_seq", pastMsgs[u32I].i64ConvSeq);
    bf__jbuf_kv_str(&stB, DM_TRUE, "sender_type", pastMsgs[u32I].acSenderType);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "sender_bot_id", pastMsgs[u32I].i64SenderBotID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "msg_kind", pastMsgs[u32I].acMsgKind);
    bf__jbuf_kv_str(&stB, DM_TRUE, "body_text",
                    (NULL != pastMsgs[u32I].pcBodyText) ? pastMsgs[u32I].pcBodyText : "");
    bf__jbuf_kv_str(&stB, DM_TRUE, "thinking",
                    (NULL != pastMsgs[u32I].pcThinkingText) ? pastMsgs[u32I].pcThinkingText : "");
    bf__jbuf_kv_i64(&stB, DM_TRUE, "thinking_ms", pastMsgs[u32I].i64ThinkingMs);
    bf__jbuf_kv_str(&stB, DM_TRUE, "card_json",
                    (NULL != pastMsgs[u32I].pcCardJson) ? pastMsgs[u32I].pcCardJson : "{}");
    bf__jbuf_kv_str(&stB, DM_TRUE, "attachments_json",
                    (NULL != pastMsgs[u32I].pcAttachmentsJson) ? pastMsgs[u32I].pcAttachmentsJson
                                                               : "[]");
    bf__jbuf_kv_i64(&stB, DM_TRUE, "queue_state", (int64)pastMsgs[u32I].eQueueState);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "reply_to_msg_id", pastMsgs[u32I].i64ReplyToMsgID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "fed_turn_id", pastMsgs[u32I].i64FedTurnID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "turn_id", pastMsgs[u32I].i64TurnID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "status", pastMsgs[u32I].acStatus);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "created_ms", pastMsgs[u32I].i64CreatedMs);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "updated_ms", pastMsgs[u32I].i64UpdatedMs);
    bf__jbuf_kv_str(&stB, DM_TRUE, "blocks_json",
                    (NULL != pastMsgs[u32I].pcBlocksJson) ? pastMsgs[u32I].pcBlocksJson : "[]");
    bf__jbuf_kv_i64(&stB, DM_TRUE, "finished_at_ms", pastMsgs[u32I].i64FinishedAtMs);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "]");
  if (NULL != pvTelemetry)
  {
    const bf_chat_conv_telemetry_st *pstT = (const bf_chat_conv_telemetry_st *)pvTelemetry;
    bf__jbuf_kv_str(&stB, DM_TRUE, "last_turn_status", pstT->acLastTurnStatus);
  }
  bf__rpc_append_conv_telemetry(&stB, pvTelemetry);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}
