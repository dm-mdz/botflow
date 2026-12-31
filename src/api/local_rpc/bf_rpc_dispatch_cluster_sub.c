/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_cluster_sub.c
 * @brief   L4 Local RPC 跨设备集群与切机（B5）子分发器。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.cluster"

#include "bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/tool/bf_biz_tool.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/sync/bf_svc_sync.h"

#include <stdio.h>
#include <string.h>

#define BF_RPC_CLUSTER_PEER_TMO_MS 12000u

static int bf__tc_hex_nib(dm_in char c)
{
  if ((c >= '0') && (c <= '9'))
  {
    return (int)(c - '0');
  }
  if ((c >= 'a') && (c <= 'f'))
  {
    return (int)(c - 'a') + 10;
  }
  if ((c >= 'A') && (c <= 'F'))
  {
    return (int)(c - 'A') + 10;
  }
  return -1;
}

static bool_t bf__tc_hex_decode(dm_in const char *pcHex, dm_out uint8 *pu8Out, dm_in size_t uOutLen)
{
  size_t uI = 0u;
  if ((NULL == pcHex) || (NULL == pu8Out) || (strlen(pcHex) != (uOutLen * 2u)))
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < uOutLen; uI++)
  {
    int iHi = bf__tc_hex_nib(pcHex[uI * 2u]);
    int iLo = bf__tc_hex_nib(pcHex[uI * 2u + 1u]);
    if ((iHi < 0) || (iLo < 0))
    {
      return DM_FALSE;
    }
    pu8Out[uI] = (uint8)(((uint32)iHi << 4u) | (uint32)iLo);
  }
  return DM_TRUE;
}

static const char *bf__tc_crole_name(dm_in bf_cluster_role_et eRole)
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

static const char *bf__tc_bot_cap_name(dm_in bf_bot_dev_cap_et eCap)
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

static void bf__rpc_append_vendor_cooldowns(dm_io bf_jbuf_st *pstB)
{
  bf_cluster_cooldown_info_st astCds[64];
  uint32 u32CdCnt = bf_cluster_cooldown_list(astCds, 64u);
  uint32 u32I = 0u;

  bf__jbuf_append(pstB, ",\"vendor_cooldowns\":[");
  for (u32I = 0u; u32I < u32CdCnt; u32I++)
  {
    if (u32I > 0u)
    {
      bf__jbuf_append_n(pstB, ",", 1u);
    }
    bf__jbuf_append(pstB, "{");
    bf__jbuf_kv_str(pstB, DM_FALSE, "device_id", astCds[u32I].acDeviceID);
    bf__jbuf_kv_str(pstB, DM_TRUE, "vendor", astCds[u32I].acVendor);
    bf__jbuf_kv_str(pstB, DM_TRUE, "error_code", astCds[u32I].acErrCode);
    bf__jbuf_kv_u64(pstB, DM_TRUE, "remaining_sec", (uint64)astCds[u32I].u32RemainingSec);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "reset_at_ms", astCds[u32I].i64ResetAtUtcMs);
    bf__jbuf_kv_str(pstB, DM_TRUE, "ttl_source", astCds[u32I].acTtlSource);
    bf__jbuf_kv_str(pstB, DM_TRUE, "detail", astCds[u32I].acDetail);
    bf__jbuf_append(pstB, "}");
  }
  bf__jbuf_append(pstB, "]");
}

static int bf__rpc_cluster_nodes_status(dm_in uint32 u32LinkID, dm_in const dm_json_val_t *pstRoot,
                                        dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_jbuf_st stB;
  int iRc = DM_OK;

  if (BF_RPC_DEV_NODE_LIST == u32LinkID)
  {
    int64 i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
    bf__jbuf_init(&stB, 512u);
    iRc = bf_cluster_node_list_json_append(i64BotID, DM_TRUE, &stB);
    if (DM_OK != iRc)
    {
      bf__jbuf_fini(&stB);
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  if (BF_RPC_DEV_CLUSTER_STATUS == u32LinkID)
  {
    bf_cluster_status_st stS;
    bf_cluster_account_st stAcct;
    const char *pcAvatar = NULL;
    memset(&stS, 0, sizeof(stS));
    memset(&stAcct, 0, sizeof(stAcct));
    iRc = bf_cluster_status_get(&stS);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    (void)bf_cluster_account_get(&stAcct);
    pcAvatar = bf_cluster_avatar_get();
    bf__jbuf_init(&stB, 512u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_str(&stB, DM_FALSE, "role", bf__tc_crole_name(stS.eRole));
    bf__jbuf_kv_u64(&stB, DM_TRUE, "cluster_epoch", stS.u64ClusterEpoch);
    bf__jbuf_kv_str(&stB, DM_TRUE, "primary_device_id", stS.acPrimaryDeviceID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "local_device_id", stS.acLocalDeviceID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "policy_mode", stS.acPolicyMode);
    bf__jbuf_kv_str(&stB, DM_TRUE, "preferred_primary_id", stS.acPreferredPrimaryID);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "outage_timeout_sec", (uint64)stS.u32OutageTimeoutSec);
    bf__jbuf_kv_str(&stB, DM_TRUE, "handover_state", stS.acHandoverState);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "allow_desktop_takeover", stS.bAllowDesktopTakeover);
    bf__jbuf_kv_str(&stB, DM_TRUE, "account_name", stAcct.acAccountName);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "enrolled", stAcct.bEnrolled);
    bf__jbuf_kv_str(&stB, DM_TRUE, "avatar_json", (NULL != pcAvatar) ? pcAvatar : "");
    bf__rpc_append_vendor_cooldowns(&stB);
    bf__rpc_append_acct_fields(&stB, DM_TRUE);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  if (BF_RPC_DEV_CLUSTER_POLICY_SET == u32LinkID)
  {
    bf_cluster_policy_st stP;
    memset(&stP, 0, sizeof(stP));
    bf_str_copy(stP.acPolicyMode, sizeof(stP.acPolicyMode),
                dm_json_str(pstRoot, "/policy_mode", "auto_priority"));
    bf_str_copy(stP.acPreferredPrimaryID, sizeof(stP.acPreferredPrimaryID),
                dm_json_str(pstRoot, "/preferred_primary_id", ""));
    stP.u32OutageTimeoutSec =
        (uint32)dm_json_u64(pstRoot, "/outage_timeout_sec", BF_CLUSTER_DEFAULT_OUTAGE_S);
    stP.u32RelayBwLimitKbps = (uint32)dm_json_u64(pstRoot, "/relay_bw_limit_kbps", 0u);
    iRc = bf_cluster_policy_set(&stP);
    if (DM_OK == iRc)
    {
      uint32 u32RTurnSil = (uint32)dm_json_u64(pstRoot, "/rturn_silence_timeout_ms", 0u);
      uint32 u32RTurnTick = (uint32)dm_json_u64(pstRoot, "/rturn_watchdog_tick_ms", 0u);
      bf_cluster_cooldown_cfg_st stCdCfg;
      memset(&stCdCfg, 0, sizeof(stCdCfg));
      if ((u32RTurnSil > 0u) || (u32RTurnTick > 0u))
      {
        bf_cluster_rturn_set_watchdog_cfg(u32RTurnSil, u32RTurnTick);
      }
      stCdCfg.u32QuotaTtlSec = (uint32)dm_json_u64(pstRoot, "/cooldown_quota_ttl_sec", 0u);
      stCdCfg.u32RateLimitTtlSec = (uint32)dm_json_u64(pstRoot, "/cooldown_rate_limit_ttl_sec", 0u);
      stCdCfg.u32AuthTtlSec = (uint32)dm_json_u64(pstRoot, "/cooldown_auth_ttl_sec", 0u);
      stCdCfg.u32MaxTtlSec = (uint32)dm_json_u64(pstRoot, "/cooldown_max_ttl_sec", 0u);
      if ((stCdCfg.u32QuotaTtlSec > 0u) || (stCdCfg.u32RateLimitTtlSec > 0u) ||
          (stCdCfg.u32AuthTtlSec > 0u) || (stCdCfg.u32MaxTtlSec > 0u))
      {
        bf_cluster_cooldown_set_cfg(&stCdCfg);
      }
    }
  }
  else
  {
    const char *pcAv = dm_json_str(pstRoot, "/avatar_json", "");
    iRc = bf_cluster_avatar_set(pcAv, strlen(pcAv));
  }
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  bf__rpc_emit_ok(pfDone, pvUser);
  return DM_OK;
}

static bf_dfx_rl_bucket_st s_stRpcClHandoverFailRl;

typedef struct bf__tc_force_promote_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
  char acTargetDev[BF_CLUSTER_DEV_ID_CAP];
} bf__tc_force_promote_ctx_st;

static bool_t bf__tc_should_fwd_primary(dm_in uint32 u32Role, dm_out char *pcPrimaryOut,
                                        dm_in size_t uCap);

static void bf__rpc_cluster_dfx_fail(dm_in int iRc, dm_in const char *pcMode,
                                     dm_in const char *pcTargetDev, dm_in uint64 u64Epoch,
                                     dm_in const char *pcReason)
{
  bf_dfx_ctx_st stCtx;
  bf_cluster_status_st stCl;
  const char *pcFrom = "unknown";

  memset(&stCl, 0, sizeof(stCl));
  if ((DM_OK == bf_cluster_status_get(&stCl)) && ('\0' != stCl.acLocalDeviceID[0]))
  {
    pcFrom = stCl.acLocalDeviceID;
  }
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.pcOp = "PRIMARY_HANDOVER_FAIL";
  stCtx.i32Rc = (int32)iRc;
  bf_dfx_log_emit_rl(DM_LOG_LEVEL_ERROR, "CLUSTER", __FILE__, __LINE__, &s_stRpcClHandoverFailRl,
                     BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stCtx,
                     "mode=%s from=%s target=%s epoch=%llu reason=%s",
                     (NULL != pcMode) ? pcMode : "handover", pcFrom,
                     ((NULL != pcTargetDev) && ('\0' != pcTargetDev[0])) ? pcTargetDev : "none",
                     (unsigned long long)u64Epoch, (NULL != pcReason) ? pcReason : "error");
}

static int bf__rpc_cluster_validate_target(dm_in const char *pcTarget, dm_in const char *pcMode,
                                           dm_in uint64 u64Epoch, dm_in bf_api_rpc_done_cb pfDone,
                                           dm_io void *pvUser)
{
  bf_cluster_node_st stNode;

  if ((NULL == pcTarget) || ('\0' == pcTarget[0]))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "target_device_id required");
    return DM_INVALID;
  }
  memset(&stNode, 0, sizeof(stNode));
  if (DM_OK != bf_cluster_node_get(pcTarget, &stNode))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_NOT_FOUND, "target device not found");
    return DM_NOT_FOUND;
  }
  if (DM_FALSE == bf_cluster_node_is_compute(&stNode))
  {
    bf__rpc_cluster_dfx_fail(BF_CLUSTER_E_CAP_UNSUPPORTED, pcMode, pcTarget, u64Epoch,
                             "control_only");
    bf__rpc_emit_err(pfDone, pvUser, BF_CLUSTER_E_CAP_UNSUPPORTED,
                     "control-only device cannot be primary");
    return BF_CLUSTER_E_CAP_UNSUPPORTED;
  }
  if (DM_TRUE != stNode.bOnline)
  {
    bf__rpc_cluster_dfx_fail(BF_CLUSTER_E_DEVICE_OFFLINE, pcMode, pcTarget, u64Epoch,
                             "target_offline");
    bf__rpc_emit_err(pfDone, pvUser, BF_CLUSTER_E_DEVICE_OFFLINE, "target device offline");
    return BF_CLUSTER_E_DEVICE_OFFLINE;
  }
  return DM_OK;
}

static void bf__tc_on_force_promote_done(dm_in int iRc, dm_in const char *pcRespJson,
                                         dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__tc_force_promote_ctx_st *pstC = (bf__tc_force_promote_ctx_st *)pvUser;
  dm_json_doc_t *pstDoc = NULL;
  uint64 u64NewEpoch = 0u;
  bool_t bOk = DM_FALSE;

  if (NULL == pstC)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf__rpc_cluster_dfx_fail(iRc, "force_promote", pstC->acTargetDev, 0u, "remote_failed");
    if ((NULL != pcRespJson) && (uRespLen > 0u) && ('{' == pcRespJson[0]))
    {
      bf__rpc_emit_done(pstC->pfDone, pstC->pvUser, iRc, pcRespJson, uRespLen);
    }
    else
    {
      bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, "remote force_promote failed");
    }
    dm_free_tag(pstC);
    return;
  }
  if ((NULL != pcRespJson) && (uRespLen > 0u))
  {
    pstDoc = dm_json_read(pcRespJson, uRespLen, 16384u, NULL);
    if (NULL != pstDoc)
    {
      const dm_json_val_t *pstR = dm_json_doc_root(pstDoc);
      bOk = dm_json_bool(pstR, "/ok", DM_FALSE);
      u64NewEpoch = dm_json_u64(pstR, "/cluster_epoch", 0u);
      dm_json_doc_free(pstDoc);
    }
  }
  if ((DM_TRUE == bOk) && (u64NewEpoch > 0u))
  {
    bf_jbuf_st stB;
    (void)bf_cluster_sync_remote_epoch(u64NewEpoch, pstC->acTargetDev);
    bf__jbuf_init(&stB, 128u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "cluster_epoch", u64NewEpoch);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
  }
  else
  {
    bf__rpc_cluster_dfx_fail(DM_IO, "force_promote", pstC->acTargetDev, 0u, "invalid_remote_resp");
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, DM_IO, "remote force_promote invalid response");
  }
  dm_free_tag(pstC);
}

static bool_t bf__rpc_cluster_orig_primary_online(dm_in const bf_cluster_status_st *pstCl,
                                                  dm_in const char *pcTarget)
{
  bf_cluster_node_st stOrig;

  if (((BF_CROLE_PRIMARY == pstCl->eRole) || (BF_CROLE_STANDALONE == pstCl->eRole)) &&
      (0 != strcmp(pcTarget, pstCl->acLocalDeviceID)))
  {
    return DM_TRUE;
  }
  if ('\0' == pstCl->acPrimaryDeviceID[0])
  {
    return DM_FALSE;
  }
  memset(&stOrig, 0, sizeof(stOrig));
  if ((DM_OK == bf_cluster_node_get(pstCl->acPrimaryDeviceID, &stOrig)) &&
      (DM_TRUE == stOrig.bOnline) &&
      ((0u == bf_svc_sync_transport_port()) ||
       (DM_TRUE == bf_svc_sync_has_authed_peer(pstCl->acPrimaryDeviceID))))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static int bf__rpc_cluster_handle_promote(dm_in const dm_json_val_t *pstRoot,
                                          dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  const char *pcTarget = dm_json_str(pstRoot, "/target_device_id", "");
  bool_t bForce = dm_json_bool(pstRoot, "/force", DM_FALSE);
  bf_cluster_status_st stCl;
  bf_jbuf_st stB;
  int iRc = DM_OK;

  memset(&stCl, 0, sizeof(stCl));
  (void)bf_cluster_status_get(&stCl);
  iRc = bf__rpc_cluster_validate_target(pcTarget, "promote", stCl.u64ClusterEpoch, pfDone, pvUser);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if ((DM_FALSE == bForce) && (0 != strcmp(pcTarget, stCl.acPrimaryDeviceID)) &&
      (DM_TRUE == bf__rpc_cluster_orig_primary_online(&stCl, pcTarget)))
  {
    bf__rpc_cluster_dfx_fail(BF_CLUSTER_E_STALE_EPOCH, "promote", pcTarget, stCl.u64ClusterEpoch,
                             "primary_still_online");
    bf__rpc_emit_err(pfDone, pvUser, BF_CLUSTER_E_STALE_EPOCH,
                     "current primary is online; use dev.primary.handover or force=true");
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  if (0 == strcmp(pcTarget, stCl.acLocalDeviceID))
  {
    uint64 u64NewEpoch = 0u;
    iRc = bf_cluster_primary_promote(pcTarget, bForce, &u64NewEpoch);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bf__jbuf_init(&stB, 128u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "cluster_epoch", u64NewEpoch);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  if (DM_FALSE == bf_svc_sync_has_authed_peer(pcTarget))
  {
    bf__rpc_cluster_dfx_fail(BF_CLUSTER_E_DEVICE_OFFLINE, "force_promote", pcTarget,
                             stCl.u64ClusterEpoch, "target_peer_offline");
    bf__rpc_emit_err(pfDone, pvUser, BF_CLUSTER_E_DEVICE_OFFLINE, "target peer offline");
    return BF_CLUSTER_E_DEVICE_OFFLINE;
  }
  {
    bf__tc_force_promote_ctx_st *pstC =
        (bf__tc_force_promote_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
    if (NULL == pstC)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
    pstC->pfDone = pfDone;
    pstC->pvUser = pvUser;
    bf_str_copy(pstC->acTargetDev, sizeof(pstC->acTargetDev), pcTarget);
    bf__jbuf_init(&stB, 192u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_str(&stB, DM_FALSE, "action", "force_promote");
    bf__jbuf_kv_str(&stB, DM_TRUE, "target_device_id", pcTarget);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "min_epoch", stCl.u64ClusterEpoch + 1u);
    bf__jbuf_append(&stB, "}");
    iRc = bf_svc_sync_rpc_call_peer_checked(pcTarget, BF_RPC_DEV_PRIMARY_HANDOVER, 0u, stB.pcBuf,
                                            stB.uLen, BF_CLUSTER_HANDOVER_TMO_MS,
                                            bf__tc_on_force_promote_done, pstC);
    bf__jbuf_fini(&stB);
    if (DM_OK != iRc)
    {
      dm_free_tag(pstC);
      if ((DM_NOT_FOUND == iRc) ||
          ((DM_INVALID == iRc) && (DM_FALSE == bf_svc_sync_has_authed_peer(pcTarget))))
      {
        bf__rpc_cluster_dfx_fail(BF_CLUSTER_E_DEVICE_OFFLINE, "force_promote", pcTarget,
                                 stCl.u64ClusterEpoch, "target_peer_offline");
        bf__rpc_emit_err(pfDone, pvUser, BF_CLUSTER_E_DEVICE_OFFLINE, "target peer offline");
        return BF_CLUSTER_E_DEVICE_OFFLINE;
      }
      bf__rpc_cluster_dfx_fail(iRc, "force_promote", pcTarget, stCl.u64ClusterEpoch, "rpc_send");
      bf__rpc_emit_err(pfDone, pvUser, iRc, "remote force_promote call failed");
    }
    return iRc;
  }
}

static void bf__rpc_cluster_emit_handover_resp(dm_in const bf_cluster_handover_resp_st *pstR,
                                               dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_jbuf_st stB;

  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", pstR->bOk);
  bf__jbuf_kv_str(&stB, DM_TRUE, "state", pstR->acState);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "cluster_epoch", pstR->u64ClusterEpoch);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
}

static int bf__rpc_cluster_handover_peer_action(dm_in uint32 u32Role, dm_in const char *pcAction,
                                                dm_in const char *pcTarget,
                                                dm_in const dm_json_val_t *pstRoot,
                                                dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_cluster_handover_resp_st stR;
  int iRc = DM_OK;

  if (0u == (u32Role & DM_ROLE_PEER))
  {
    bf__rpc_cluster_dfx_fail(DM_PERM, pcAction, pcTarget, 0u, "peer_role_required");
    bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "peer role required");
    return DM_PERM;
  }
  memset(&stR, 0, sizeof(stR));
  if (0 == strcmp(pcAction, "accept_promote"))
  {
    iRc = bf_cluster_primary_handover_accept(pcTarget, dm_json_u64(pstRoot, "/expected_epoch", 0u),
                                             &stR);
  }
  else
  {
    iRc = bf_cluster_primary_force_promote_accept(pcTarget, dm_json_u64(pstRoot, "/min_epoch", 0u),
                                                  &stR);
  }
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  bf__rpc_cluster_emit_handover_resp(&stR, pfDone, pvUser);
  return DM_OK;
}

static int bf__rpc_cluster_fwd_handover_primary(dm_in const char *pcPrimary,
                                                dm_in const char *pcTarget, dm_in bool_t bWaitIdle,
                                                dm_in uint64 u64Epoch,
                                                dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_rpc_fwd_opt_st stOpt;
  bf_jbuf_st stB;
  int iRc = DM_OK;

  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_str(&stB, DM_FALSE, "target_device_id", pcTarget);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "wait_idle", bWaitIdle);
  bf__jbuf_append(&stB, "}");
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcTargetDevOpt = pcPrimary;
  stOpt.u32LinkID = BF_RPC_DEV_PRIMARY_HANDOVER;
  stOpt.pcReqJson = (NULL != stB.pcBuf) ? stB.pcBuf : "{}";
  stOpt.uReqLen = stB.uLen;
  stOpt.u32TimeoutMs = BF_CLUSTER_HANDOVER_TMO_MS;
  stOpt.iOfflineErrOpt = BF_CLUSTER_E_DEVICE_OFFLINE;
  stOpt.pcOfflineMsgOpt = "primary device offline";
  stOpt.pcErrMsgOpt = "primary handover forward failed";
  iRc = bf__rpc_proxy_forward(&stOpt, pfDone, pvUser);
  bf__jbuf_fini(&stB);
  if (DM_OK != iRc)
  {
    bf__rpc_cluster_dfx_fail(iRc, "handover_fwd", pcPrimary, u64Epoch,
                             (BF_CLUSTER_E_DEVICE_OFFLINE == iRc) ? "primary_peer_offline"
                                                                  : "rpc_send");
  }
  return iRc;
}

static int bf__rpc_cluster_handle_handover(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                                           dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  const char *pcAction = dm_json_str(pstRoot, "/action", "");
  const char *pcTarget = dm_json_str(pstRoot, "/target_device_id", "");
  bool_t bWaitIdle = dm_json_bool(pstRoot, "/wait_idle", DM_FALSE);
  char acPrimary[BF_CLUSTER_DEV_ID_CAP];
  bf_cluster_status_st stCl;
  bf_cluster_handover_resp_st stR;
  int iRc = DM_OK;

  if ((0 == strcmp(pcAction, "accept_promote")) || (0 == strcmp(pcAction, "force_promote")))
  {
    return bf__rpc_cluster_handover_peer_action(u32Role, pcAction, pcTarget, pstRoot, pfDone,
                                                pvUser);
  }
  if (('\0' != pcAction[0]) && (0 != strcmp(pcAction, "handover")))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "unknown handover action");
    return DM_INVALID;
  }
  memset(&stCl, 0, sizeof(stCl));
  (void)bf_cluster_status_get(&stCl);
  iRc = bf__rpc_cluster_validate_target(pcTarget, "handover", stCl.u64ClusterEpoch, pfDone, pvUser);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if ((0u != (u32Role & DM_ROLE_PEER)) && (BF_CROLE_PRIMARY != stCl.eRole) &&
      (BF_CROLE_STANDALONE != stCl.eRole))
  {
    bf__rpc_cluster_dfx_fail(BF_CLUSTER_E_STALE_EPOCH, "handover", pcTarget, stCl.u64ClusterEpoch,
                             "peer_not_primary");
    bf__rpc_emit_err(pfDone, pvUser, BF_CLUSTER_E_STALE_EPOCH, "node is not primary");
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  if (DM_TRUE == bf__tc_should_fwd_primary(u32Role, acPrimary, sizeof(acPrimary)))
  {
    return bf__rpc_cluster_fwd_handover_primary(acPrimary, pcTarget, bWaitIdle,
                                                stCl.u64ClusterEpoch, pfDone, pvUser);
  }
  memset(&stR, 0, sizeof(stR));
  iRc = bf_cluster_primary_handover(pcTarget, bWaitIdle, &stR);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  bf__rpc_cluster_emit_handover_resp(&stR, pfDone, pvUser);
  return DM_OK;
}

static int bf__rpc_cluster_handover_policy(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                                           dm_in const dm_json_val_t *pstRoot,
                                           dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_jbuf_st stB;
  int iRc = DM_OK;

  if (BF_RPC_DEV_PRIMARY_PROMOTE == u32LinkID)
  {
    return bf__rpc_cluster_handle_promote(pstRoot, pfDone, pvUser);
  }
  if (BF_RPC_DEV_PRIMARY_HANDOVER == u32LinkID)
  {
    return bf__rpc_cluster_handle_handover(u32Role, pstRoot, pfDone, pvUser);
  }
  if (BF_RPC_DEV_REMOTE_CONTROL_POLICY == u32LinkID)
  {
    const char *pcAction = dm_json_str(pstRoot, "/action", "get");
    bf_cluster_remote_ctrl_resp_st stR;
    memset(&stR, 0, sizeof(stR));
    iRc = bf_cluster_remote_control_policy(
        u32Role, pcAction, dm_json_bool(pstRoot, "/allow_desktop_takeover", DM_FALSE), &stR);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    /* BF-523: 仅写操作停流/急停才置位 bTakeoverPaused；只读 policy(get) 绝不得置位！ */
    if (0 != strcmp(pcAction, "get"))
    {
      if ((0 == strcmp(pcAction, "disconnect_all")) || (DM_FALSE == stR.bAllowDesktopTakeover))
      {
        bf_biz_tool_cua_set_takeover_paused(DM_TRUE);
        bf__rpc_cua_stream_stop_internal(DM_TRUE);
      }
      else if ((0 == strcmp(pcAction, "set")) && (DM_TRUE == stR.bAllowDesktopTakeover))
      {
        bf_biz_tool_cua_set_takeover_paused(DM_FALSE);
      }
    }
    bf__jbuf_init(&stB, 160u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "allow_desktop_takeover", stR.bAllowDesktopTakeover);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "active_sessions", (uint64)stR.u32ActiveSessions);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "disconnected", (uint64)stR.u32Disconnected);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  if (BF_RPC_DEV_SYNC_POLICY_GET == u32LinkID)
  {
    bf_proj_sync_policy_st astP[BF_CLUSTER_SYNC_POLICY_MAX];
    uint32 u32Cnt = 0u;
    uint32 u32I = 0u;
    iRc = bf_cluster_sync_policy_list(astP, BF_CLUSTER_SYNC_POLICY_MAX, &u32Cnt);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bf__jbuf_init(&stB, 256u);
    bf__jbuf_append(&stB, "{\"policies\":[");
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      if (u32I > 0u)
      {
        bf__jbuf_append_n(&stB, ",", 1u);
      }
      bf__jbuf_append(&stB, "{");
      bf__jbuf_kv_str(&stB, DM_FALSE, "proj_uid", astP[u32I].acProjUID);
      bf__jbuf_kv_bool(&stB, DM_TRUE, "sync_enabled", astP[u32I].bSyncEnabled);
      bf__jbuf_append(&stB, "}");
    }
    bf__jbuf_append(&stB, "]}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  iRc = bf_cluster_sync_policy_set(dm_json_str(pstRoot, "/proj_uid", ""),
                                   dm_json_bool(pstRoot, "/sync_enabled", DM_TRUE));
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  bf__rpc_emit_ok(pfDone, pvUser);
  return DM_OK;
}

static int bf__rpc_cluster_tool_exec(dm_in const dm_json_val_t *pstRoot,
                                     dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_tool_exec_req_st stReq;
  bf_tool_exec_resp_st stResp;
  const char *pcSigHex = dm_json_str(pstRoot, "/sig_hex", "");
  bf_jbuf_st stB;
  int iRc = DM_OK;

  memset(&stReq, 0, sizeof(stReq));
  memset(&stResp, 0, sizeof(stResp));
  stReq.i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  stReq.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  stReq.u64ClusterEpoch = dm_json_u64(pstRoot, "/cluster_epoch", 0u);
  stReq.i64BindEpoch = dm_json_int(pstRoot, "/bind_epoch", 0);
  bf_str_copy(stReq.acProjUID, sizeof(stReq.acProjUID), dm_json_str(pstRoot, "/proj_uid", ""));
  bf_str_copy(stReq.acOriginDeviceID, sizeof(stReq.acOriginDeviceID),
              dm_json_str(pstRoot, "/origin_device_id", ""));
  bf_str_copy(stReq.acTargetDeviceID, sizeof(stReq.acTargetDeviceID),
              dm_json_str(pstRoot, "/target_device_id", g_stLocalRpc.acLocalDeviceID));
  bf_str_copy(stReq.acOp, sizeof(stReq.acOp), dm_json_str(pstRoot, "/op", ""));
  bf_str_copy(stReq.acTargetPath, sizeof(stReq.acTargetPath),
              dm_json_str(pstRoot, "/target_path", ""));
  bf_str_copy(stReq.acPayloadSha256, sizeof(stReq.acPayloadSha256),
              dm_json_str(pstRoot, "/payload_sha256", ""));
  bf_str_copy(stReq.acNonce, sizeof(stReq.acNonce), dm_json_str(pstRoot, "/nonce", ""));
  if ('\0' != pcSigHex[0])
  {
    stReq.bHasSig = bf__tc_hex_decode(pcSigHex, stReq.au8Sig, sizeof(stReq.au8Sig));
  }
  iRc = bf_cluster_dev_tool_exec(&stReq, &stResp);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "allowed", stResp.bAllowed);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "pending_approval", stResp.bPendingApproval);
  bf__jbuf_kv_str(&stB, DM_TRUE, "todo_id", stResp.acTodoID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "executed_on", g_stLocalRpc.acLocalDeviceID);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

static bool_t bf__tc_is_remote_dev(dm_in const char *pcDev)
{
  return ((NULL != pcDev) && ('\0' != pcDev[0]) && (0 != strcmp(pcDev, "local")) &&
          (0 != strcmp(pcDev, g_stLocalRpc.acLocalDeviceID)))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf__tc_should_fwd_primary(dm_in uint32 u32Role, dm_out char *pcPrimaryOut,
                                        dm_in size_t uCap)
{
  bf_cluster_status_st stCl;

  if ((DM_ROLE_PEER == u32Role) || (NULL == pcPrimaryOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcPrimaryOut[0] = '\0';
  memset(&stCl, 0, sizeof(stCl));
  if (DM_OK != bf_cluster_status_get(&stCl))
  {
    return DM_FALSE;
  }
  if ((BF_CROLE_PRIMARY == stCl.eRole) || (BF_CROLE_STANDALONE == stCl.eRole))
  {
    return DM_FALSE;
  }
  if ((DM_FALSE == bf__tc_is_remote_dev(stCl.acPrimaryDeviceID)) ||
      (0 == strcmp(stCl.acPrimaryDeviceID, stCl.acLocalDeviceID)))
  {
    return DM_FALSE;
  }
  bf_str_copy(pcPrimaryOut, uCap, stCl.acPrimaryDeviceID);
  return DM_TRUE;
}

static void bf__tc_build_bot_dev_fwd_json(dm_in uint32 u32LinkID, dm_in const char *pcBotUid,
                                          dm_in const dm_json_val_t *pstRoot,
                                          dm_out bf_jbuf_st *pstB)
{
  bf__jbuf_init(pstB, 256u);
  bf__jbuf_append(pstB, "{");
  bf__jbuf_kv_str(pstB, DM_FALSE, "bot_uid", pcBotUid);
  if (BF_RPC_BOT_EXEC_DEVICE_SWITCH == u32LinkID)
  {
    bf__jbuf_kv_str(pstB, DM_TRUE, "target_device_id",
                    dm_json_str(pstRoot, "/target_device_id", ""));
    if (DM_TRUE == bf__json_has_int(pstRoot, "/expected_bind_epoch"))
      bf__jbuf_kv_i64(pstB, DM_TRUE, "expected_bind_epoch",
                      dm_json_int(pstRoot, "/expected_bind_epoch", 0));
    bf__jbuf_kv_str(pstB, DM_TRUE, "mode", dm_json_str(pstRoot, "/mode", "reject"));
    bf__jbuf_append(pstB, "}");
    return;
  }
  bf__jbuf_append(pstB, ",\"items\":[");
  {
    uint32 u32I = 0u;
    char acPtr[64];
    for (u32I = 0u; u32I < BF_CLUSTER_NODE_MAX; u32I++)
    {
      const char *pcDev = NULL;
      bool_t bEn = DM_TRUE;
      uint32 u32Mask = BF_MANAGED_SCOPE_ALL;
      (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/target_device_id", (unsigned)u32I);
      pcDev = dm_json_str(pstRoot, acPtr, NULL);
      if (NULL == pcDev)
        break;
      (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/enabled", (unsigned)u32I);
      bEn = dm_json_bool(pstRoot, acPtr, DM_TRUE);
      (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/scope_mask", (unsigned)u32I);
      u32Mask = (uint32)dm_json_u64(pstRoot, acPtr, BF_MANAGED_SCOPE_ALL);
      if (u32I > 0u)
        bf__jbuf_append_n(pstB, ",", 1u);
      bf__jbuf_append(pstB, "{");
      bf__jbuf_kv_str(pstB, DM_FALSE, "target_device_id", pcDev);
      bf__jbuf_kv_bool(pstB, DM_TRUE, "enabled", bEn);
      bf__jbuf_kv_u64(pstB, DM_TRUE, "scope_mask", (uint64)u32Mask);
      bf__jbuf_append(pstB, "}");
    }
  }
  bf__jbuf_append(pstB, "]}");
}

typedef struct bf__tc_uid_fwd_ctx
{
  char acPrimaryDev[BF_CLUSTER_DEV_ID_CAP];
  uint32 u32LinkID;
  char *pcReqCopy;
  size_t uReqLen;
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__tc_uid_fwd_ctx_st;

static int bf__tc_emit_bot_dev_fwd(dm_in const char *pcPrimaryDev, dm_in uint32 u32LinkID,
                                   dm_in const bf_jbuf_st *pstReq, dm_in bf_api_rpc_done_cb pfDone,
                                   dm_io void *pvUser)
{
  bf_rpc_fwd_opt_st stOpt = {.pcTargetDevOpt = pcPrimaryDev,
                             .u32LinkID = u32LinkID,
                             .pcReqJson = (NULL != pstReq->pcBuf) ? pstReq->pcBuf : "{}",
                             .uReqLen = pstReq->uLen,
                             .u32TimeoutMs = BF_RPC_CLUSTER_PEER_TMO_MS,
                             .iOfflineErrOpt = BF_CLUSTER_E_DEVICE_OFFLINE,
                             .pcOfflineMsgOpt = "primary device offline",
                             .pcErrMsgOpt = "forward bot device rpc to primary failed"};
  return bf__rpc_proxy_forward(&stOpt, pfDone, pvUser);
}

static void bf__tc_on_uid_db_for_fwd(dm_in int iRc, dm_in const char *pcBotUID, dm_io void *pvUser)
{
  bf__tc_uid_fwd_ctx_st *pstC = (bf__tc_uid_fwd_ctx_st *)pvUser;
  dm_json_doc_t *pstD = NULL;
  bf_jbuf_st stReq;
  int iErr = DM_OK;

  if (NULL == pstC)
    return;
  if ((DM_OK != iRc) || (NULL == pcBotUID) || ('\0' == pcBotUID[0]))
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, DM_NOT_FOUND, "bot uid not found");
    dm_free_tag(pstC->pcReqCopy);
    dm_free_tag(pstC);
    return;
  }
  if (DM_FALSE == bf_svc_sync_has_authed_peer(pstC->acPrimaryDev))
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, BF_CLUSTER_E_DEVICE_OFFLINE,
                     "primary device offline");
    dm_free_tag(pstC->pcReqCopy);
    dm_free_tag(pstC);
    return;
  }
  pstD = dm_json_read(pstC->pcReqCopy, pstC->uReqLen, 32768u, &iErr);
  dm_free_tag(pstC->pcReqCopy);
  if (NULL == pstD)
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, DM_INVALID, "invalid request json");
    dm_free_tag(pstC);
    return;
  }
  bf__tc_build_bot_dev_fwd_json(pstC->u32LinkID, pcBotUID, dm_json_doc_root(pstD), &stReq);
  dm_json_doc_free(pstD);
  (void)bf__tc_emit_bot_dev_fwd(pstC->acPrimaryDev, pstC->u32LinkID, &stReq, pstC->pfDone,
                                pstC->pvUser);
  bf__jbuf_fini(&stReq);
  dm_free_tag(pstC);
}

static int bf__tc_fwd_bot_dev_to_primary(dm_in const char *pcPrimaryDev, dm_in uint32 u32LinkID,
                                         dm_in const dm_json_val_t *pstRoot,
                                         dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  char acBotUid[BF_CHAT_UID_CAP];
  const char *pcUid = dm_json_str(pstRoot, "/bot_uid", "");
  bf_jbuf_st stReq;
  int iRc = DM_OK;

  memset(acBotUid, 0, sizeof(acBotUid));
  if ('\0' != pcUid[0])
  {
    bf_str_copy(acBotUid, sizeof(acBotUid), pcUid);
  }
  else
  {
    int64 i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
    if (i64BotID <= 0)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_NOT_FOUND, "bot uid not found in cache");
      return DM_NOT_FOUND;
    }
    if (DM_OK != bf_chat_bot_get_uid_cached(i64BotID, acBotUid, sizeof(acBotUid)))
    {
      bf__tc_uid_fwd_ctx_st *pstC = NULL;
      bf_jbuf_st stTmp;
      bf__tc_build_bot_dev_fwd_json(u32LinkID, "", pstRoot, &stTmp);
      pstC = (bf__tc_uid_fwd_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
      if ((NULL == pstC) || (NULL == stTmp.pcBuf))
      {
        bf__jbuf_fini(&stTmp);
        dm_free_tag(pstC);
        bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "out of memory");
        return DM_ALLOC;
      }
      bf_str_copy(pstC->acPrimaryDev, sizeof(pstC->acPrimaryDev), pcPrimaryDev);
      pstC->u32LinkID = u32LinkID;
      pstC->pcReqCopy = (char *)dm_malloc_tag(stTmp.uLen + 1u, BF_RPC_MEM_TAG);
      if (NULL == pstC->pcReqCopy)
      {
        bf__jbuf_fini(&stTmp);
        dm_free_tag(pstC);
        bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "out of memory");
        return DM_ALLOC;
      }
      memcpy(pstC->pcReqCopy, stTmp.pcBuf, stTmp.uLen + 1u);
      pstC->uReqLen = stTmp.uLen;
      pstC->pfDone = pfDone;
      pstC->pvUser = pvUser;
      bf__jbuf_fini(&stTmp);
      iRc = bf_chat_bot_get_uid_async(i64BotID, bf__tc_on_uid_db_for_fwd, pstC);
      if (DM_OK != iRc)
      {
        dm_free_tag(pstC->pcReqCopy);
        dm_free_tag(pstC);
        bf__rpc_emit_err(pfDone, pvUser, iRc, "bot uid db fallback failed");
      }
      return iRc;
    }
  }
  bf__tc_build_bot_dev_fwd_json(u32LinkID, acBotUid, pstRoot, &stReq);
  iRc = bf__tc_emit_bot_dev_fwd(pcPrimaryDev, u32LinkID, &stReq, pfDone, pvUser);
  bf__jbuf_fini(&stReq);
  return iRc;
}

static int bf__tc_resolve_local_bot_id(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                                       dm_out int64 *pi64BotIDOut)
{
  int64 i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  const char *pcBotUid = dm_json_str(pstRoot, "/bot_uid", "");
  if (NULL == pi64BotIDOut)
    return DM_INVALID;
  if (('\0' != pcBotUid[0]) && ((i64BotID <= 0) || (0u != (u32Role & DM_ROLE_PEER))))
  {
    i64BotID = bf_chat_bot_find_id_by_uid_cached(pcBotUid);
    if (i64BotID <= 0)
      return DM_NOT_FOUND;
  }
  else if (0u != (u32Role & DM_ROLE_PEER))
    return DM_NOT_FOUND;
  *pi64BotIDOut = i64BotID;
  return DM_OK;
}

typedef struct bf__tc_exec_sw_fwd_ctx
{
  int64 i64LocalBotID;
  char acBotUid[BF_CHAT_UID_CAP];
  char *pcRespJson;
  size_t uRespLen;
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__tc_exec_sw_fwd_ctx_st;

static void bf__tc_on_exec_sw_mirror_done(dm_in int iRc, dm_in int64 i64NewEpoch,
                                          dm_io void *pvUser)
{
  bf__tc_exec_sw_fwd_ctx_st *pstF = (bf__tc_exec_sw_fwd_ctx_st *)pvUser;
  (void)i64NewEpoch;
  if (NULL == pstF)
    return;
  if (DM_OK == iRc)
    bf__rpc_emit_done(pstF->pfDone, pstF->pvUser, DM_OK, pstF->pcRespJson, pstF->uRespLen);
  else
    bf__rpc_emit_err(pstF->pfDone, pstF->pvUser, iRc, "follower mirror persist failed");
  dm_free_tag(pstF->pcRespJson);
  dm_free_tag(pstF);
}

static void bf__tc_on_exec_sw_fwd_done(dm_in int iRc, dm_in const char *pcRespJson,
                                       dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__tc_exec_sw_fwd_ctx_st *pstF = (bf__tc_exec_sw_fwd_ctx_st *)pvUser;
  dm_json_doc_t *pstD = NULL;
  const dm_json_val_t *pstR = NULL;
  const char *pcExec = NULL;
  int64 i64Ep = 0;
  int64 i64Bid = 0;
  int iErr = DM_OK;
  int iMirRc = DM_OK;

  if (NULL == pstF)
    return;
  if ((DM_OK == iRc) && (NULL != pcRespJson) && (uRespLen > 0u))
    pstD = dm_json_read(pcRespJson, uRespLen, 8192u, &iErr);
  if (NULL == pstD)
  {
    bf__rpc_emit_done(pstF->pfDone, pstF->pvUser, iRc, pcRespJson, uRespLen);
    dm_free_tag(pstF);
    return;
  }
  pstR = dm_json_doc_root(pstD);
  pcExec = dm_json_str(pstR, "/exec_device_id", "");
  i64Ep = dm_json_int(pstR, "/bind_epoch", 0);
  if ((0 != strcmp(dm_json_str(pstR, "/state", ""), "committed")) || ('\0' == pcExec[0]) ||
      (i64Ep <= 0))
  {
    dm_json_doc_free(pstD);
    bf__rpc_emit_done(pstF->pfDone, pstF->pvUser, iRc, pcRespJson, uRespLen);
    dm_free_tag(pstF);
    return;
  }
  i64Bid = (pstF->i64LocalBotID > 0) ? pstF->i64LocalBotID
                                     : bf_chat_bot_find_id_by_uid_cached(pstF->acBotUid);
  pstF->pcRespJson = (i64Bid > 0) ? (char *)dm_malloc_tag(uRespLen + 1u, BF_RPC_MEM_TAG) : NULL;
  if (i64Bid <= 0)
    iMirRc = DM_NOT_FOUND;
  else if (NULL == pstF->pcRespJson)
    iMirRc = DM_ALLOC;
  else
  {
    memcpy(pstF->pcRespJson, pcRespJson, uRespLen);
    pstF->pcRespJson[uRespLen] = '\0';
    pstF->uRespLen = uRespLen;
    iMirRc = bf_cluster_bot_apply_remote_commit(i64Bid, pcExec, i64Ep,
                                                bf__tc_on_exec_sw_mirror_done, pstF);
  }
  dm_json_doc_free(pstD);
  if (DM_OK != iMirRc)
    bf__tc_on_exec_sw_mirror_done(iMirRc, 0, pstF);
}

static void bf__tc_on_exec_sw_async_done(dm_in int iRc,
                                         dm_in const bf_bot_exec_switch_resp_st *pstResp,
                                         dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstA = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstA)
    return;
  if ((DM_OK != iRc) || (NULL == pstResp))
  {
    bf__rpc_emit_err(pstA->pfDone, pstA->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstA);
    return;
  }
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", pstResp->bOk);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "bot_id", pstResp->i64BotID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "exec_device_id", pstResp->acExecDeviceID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "bind_epoch", pstResp->i64BindEpoch);
  bf__jbuf_kv_str(&stB, DM_TRUE, "state", pstResp->acState);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "dispatched_queued", (uint64)pstResp->u32DispatchedQueued);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstA->pfDone, pstA->pvUser, DM_OK, &stB);
  dm_free_tag(pstA);
}

static int bf__rpc_cluster_bot_exec_switch(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                                           dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  char acPrimary[BF_CLUSTER_DEV_ID_CAP];
  bf_bot_exec_switch_req_st stReq;
  bf__rpc_async_wrap_st *pstA = NULL;
  const char *pcMode = dm_json_str(pstRoot, "/mode", "reject");
  int iRc = DM_OK;

  if (DM_TRUE == bf__tc_should_fwd_primary(u32Role, acPrimary, sizeof(acPrimary)))
  {
    bf__tc_exec_sw_fwd_ctx_st *pstF =
        (bf__tc_exec_sw_fwd_ctx_st *)dm_calloc_tag(1u, sizeof(*pstF), BF_RPC_MEM_TAG);
    if (NULL == pstF)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "out of memory");
      return DM_ALLOC;
    }
    pstF->i64LocalBotID = dm_json_int(pstRoot, "/bot_id", 0);
    bf_str_copy(pstF->acBotUid, sizeof(pstF->acBotUid), dm_json_str(pstRoot, "/bot_uid", ""));
    pstF->pfDone = pfDone;
    pstF->pvUser = pvUser;
    return bf__tc_fwd_bot_dev_to_primary(acPrimary, BF_RPC_BOT_EXEC_DEVICE_SWITCH, pstRoot,
                                         bf__tc_on_exec_sw_fwd_done, pstF);
  }
  memset(&stReq, 0, sizeof(stReq));
  iRc = bf__tc_resolve_local_bot_id(u32Role, pstRoot, &stReq.i64BotID);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  bf_str_copy(stReq.acTargetDeviceID, sizeof(stReq.acTargetDeviceID),
              dm_json_str(pstRoot, "/target_device_id", ""));
  if (DM_TRUE == bf__json_has_int(pstRoot, "/expected_bind_epoch"))
  {
    stReq.bHasExpectedBindEpoch = DM_TRUE;
    stReq.i64ExpectedBindEpoch = dm_json_int(pstRoot, "/expected_bind_epoch", 0);
  }
  if (0 == strcmp(pcMode, "wait_idle"))
    stReq.eMode = BF_SWITCH_MODE_WAIT_IDLE;
  else if (0 == strcmp(pcMode, "stop_now"))
    stReq.eMode = BF_SWITCH_MODE_STOP_NOW;
  else if (0 == strcmp(pcMode, "reject"))
    stReq.eMode = BF_SWITCH_MODE_REJECT;
  else
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "invalid switch mode");
    return DM_INVALID;
  }
  pstA = (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstA), BF_RPC_MEM_TAG);
  if (NULL == pstA)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "out of memory");
    return DM_ALLOC;
  }
  pstA->pfDone = pfDone;
  pstA->pvUser = pvUser;
  iRc = bf_cluster_bot_exec_device_switch_async(&stReq, bf__tc_on_exec_sw_async_done, pstA);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstA);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
  }
  return iRc;
}

static int bf__rpc_cluster_bot_managed_set(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                                           dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  char acPrimary[BF_CLUSTER_DEV_ID_CAP];
  bf_bot_managed_item_st astItems[BF_CLUSTER_NODE_MAX];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  uint32 u32Managed = 0u;
  int64 i64BotID = 0;
  char acPtr[64];
  bf_jbuf_st stB;
  int iRc = DM_OK;

  if (DM_TRUE == bf__tc_should_fwd_primary(u32Role, acPrimary, sizeof(acPrimary)))
    return bf__tc_fwd_bot_dev_to_primary(acPrimary, BF_RPC_BOT_MANAGED_DEVICES_SET, pstRoot, pfDone,
                                         pvUser);
  iRc = bf__tc_resolve_local_bot_id(u32Role, pstRoot, &i64BotID);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  memset(astItems, 0, sizeof(astItems));
  for (u32I = 0u; u32I < BF_CLUSTER_NODE_MAX; u32I++)
  {
    const char *pcDev = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/target_device_id", (unsigned)u32I);
    pcDev = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcDev)
      break;
    bf_str_copy(astItems[u32Cnt].acTargetDeviceID, sizeof(astItems[u32Cnt].acTargetDeviceID),
                pcDev);
    (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/enabled", (unsigned)u32I);
    astItems[u32Cnt].bEnabled = dm_json_bool(pstRoot, acPtr, DM_TRUE);
    (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/scope_mask", (unsigned)u32I);
    astItems[u32Cnt].u32ScopeMask = (uint32)dm_json_u64(pstRoot, acPtr, BF_MANAGED_SCOPE_ALL);
    u32Cnt++;
  }
  iRc = bf_cluster_bot_managed_devices_set(i64BotID, astItems, u32Cnt, &u32Managed);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  bf__jbuf_init(&stB, 128u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "managed_count", (uint64)u32Managed);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

static int bf__rpc_cluster_bot_devices(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                                       dm_in const dm_json_val_t *pstRoot,
                                       dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_jbuf_st stB;
  int iRc = DM_OK;

  if (BF_RPC_BOT_EXEC_DEVICE_SWITCH == u32LinkID)
    return bf__rpc_cluster_bot_exec_switch(u32Role, pstRoot, pfDone, pvUser);
  if (BF_RPC_BOT_MANAGED_DEVICES_LIST == u32LinkID)
  {
    char acExecDev[BF_CLUSTER_DEV_ID_CAP];
    bf_bot_managed_dev_view_st astDevs[BF_CLUSTER_NODE_MAX];
    uint32 u32Cnt = 0u;
    uint32 u32I = 0u;
    memset(acExecDev, 0, sizeof(acExecDev));
    iRc = bf_cluster_bot_managed_devices_list(dm_json_int(pstRoot, "/bot_id", 0), acExecDev,
                                              sizeof(acExecDev), astDevs, BF_CLUSTER_NODE_MAX,
                                              &u32Cnt);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bf__jbuf_init(&stB, 512u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_str(&stB, DM_FALSE, "exec_device_id", acExecDev);
    bf__jbuf_append(&stB, ",\"devices\":[");
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      bf_cluster_node_st stFull;
      if (u32I > 0u)
        bf__jbuf_append_n(&stB, ",", 1u);
      bf__jbuf_append(&stB, "{");
      bf__jbuf_kv_str(&stB, DM_FALSE, "device_id", astDevs[u32I].acDeviceID);
      bf__jbuf_kv_str(&stB, DM_TRUE, "name", astDevs[u32I].acName);
      bf__jbuf_kv_str(&stB, DM_TRUE, "os", astDevs[u32I].acOs);
      bf__jbuf_kv_str(&stB, DM_TRUE, "device_form_factor", astDevs[u32I].acFormFactor);
      bf__jbuf_kv_u64(&stB, DM_TRUE, "role_tier", (uint64)astDevs[u32I].u32RoleTier);
      bf__jbuf_kv_bool(&stB, DM_TRUE, "can_run_bot", astDevs[u32I].bCanRunBot);
      bf__jbuf_kv_bool(&stB, DM_TRUE, "online", astDevs[u32I].bOnline);
      bf__jbuf_kv_bool(&stB, DM_TRUE, "is_local", astDevs[u32I].bIsLocal);
      bf__jbuf_kv_bool(&stB, DM_TRUE, "is_primary", astDevs[u32I].bIsPrimary);
      bf__jbuf_kv_bool(&stB, DM_TRUE, "vendor_ready", astDevs[u32I].bVendorReady);
      bf__jbuf_kv_bool(&stB, DM_TRUE, "is_exec_device", astDevs[u32I].bIsExecDevice);
      bf__jbuf_kv_str(&stB, DM_TRUE, "bot_cap", bf__tc_bot_cap_name(astDevs[u32I].eBotCap));
      memset(&stFull, 0, sizeof(stFull));
      (void)bf_cluster_node_get(astDevs[u32I].acDeviceID, &stFull);
      bf__jbuf_kv_bool(&stB, DM_TRUE, "enabled", astDevs[u32I].bManagedEnabled);
      bf__jbuf_kv_u64(&stB, DM_TRUE, "scope_mask", (uint64)astDevs[u32I].u32ScopeMask);
      bf__jbuf_kv_str(&stB, DM_TRUE, "harnesses_json",
                      ('\0' != stFull.acHarnessesJson[0]) ? stFull.acHarnessesJson : "[]");
      bf__jbuf_append(&stB, "}");
    }
    bf__jbuf_append(&stB, "]}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  return bf__rpc_cluster_bot_managed_set(u32Role, pstRoot, pfDone, pvUser);
}

static void bf__rpc_on_exec_audit_list(dm_in int iRc, dm_in const bf_exec_audit_list_res_st *pstRes,
                                       dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  uint32 u32I = 0u;

  if (NULL == pstW)
    return;
  if ((DM_OK != iRc) || (NULL == pstRes))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{\"ok\":true,\"items\":[");
  for (u32I = 0u; u32I < pstRes->u32Count; u32I++)
  {
    const bf_exec_audit_item_st *pstIt = &pstRes->pstItems[u32I];
    if (u32I > 0u)
      bf__jbuf_append_n(&stB, ",", 1u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_i64(&stB, DM_FALSE, "audit_id", pstIt->i64AuditID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "ts_ms", pstIt->i64TsMs);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "bot_id", pstIt->i64BotID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "proj_id", pstIt->i64ProjID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "caller_device_id", pstIt->acCallerDeviceID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "target_device_id", pstIt->acTargetDeviceID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "op", pstIt->acOp);
    bf__jbuf_kv_str(&stB, DM_TRUE, "cmd_summary", pstIt->acCmdSummary);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "exit_code", (int64)pstIt->i32ExitCode);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "duration_ms", pstIt->i64DurationMs);
    bf__jbuf_kv_str(&stB, DM_TRUE, "status", pstIt->acStatus);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "error_code", (int64)pstIt->i32ErrorCode);
    bf__jbuf_kv_str(&stB, DM_TRUE, "todo_id", pstIt->acTodoID);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "]");
  bf__jbuf_kv_i64(&stB, DM_TRUE, "next_before_audit_id", pstRes->i64NextBeforeAuditID);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "has_more", pstRes->bHasMore);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static int bf__rpc_handle_dev_tool_exec_audit_list(dm_in const dm_json_val_t *pstRoot,
                                                   dm_in bf_api_rpc_done_cb pfDone,
                                                   dm_io void *pvUser)
{
  bf_exec_audit_filter_st stF;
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
  memset(&stF, 0, sizeof(stF));
  stF.i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  bf_str_copy(stF.acTargetDeviceID, sizeof(stF.acTargetDeviceID),
              dm_json_str(pstRoot, "/target_device_id", ""));
  bf_str_copy(stF.acStatus, sizeof(stF.acStatus), dm_json_str(pstRoot, "/status", ""));
  stF.i64SinceMs = dm_json_int(pstRoot, "/since_ms", 0);
  stF.i64BeforeAuditID = dm_json_int(pstRoot, "/before_audit_id", 0);
  stF.u32Limit = (uint32)dm_json_u64(pstRoot, "/limit", 50u);
  iRc = bf_cluster_exec_audit_list(&stF, bf__rpc_on_exec_audit_list, pstW);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
  }
  return iRc;
}

int bf__rpc_handle_cluster(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                           dm_in const char *pcReqJson, dm_in size_t uReqLen,
                           dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                           dm_io void *pvUser)
{
  (void)u8Flags;
  switch (u32LinkID)
  {
  case BF_RPC_DEV_NODE_LIST:
  case BF_RPC_DEV_CLUSTER_STATUS:
  case BF_RPC_DEV_CLUSTER_POLICY_SET:
  case BF_RPC_DEV_ACCOUNT_AVATAR_SET:
    return bf__rpc_cluster_nodes_status(u32LinkID, pstRoot, pfDone, pvUser);
  case BF_RPC_DEV_NODE_UPDATE:
    return bf__rpc_handle_dev_node_update(pstRoot, pfDone, pvUser);
  case BF_RPC_DEV_PRIMARY_PROMOTE:
  case BF_RPC_DEV_PRIMARY_HANDOVER:
  case BF_RPC_DEV_REMOTE_CONTROL_POLICY:
  case BF_RPC_DEV_SYNC_POLICY_GET:
  case BF_RPC_DEV_SYNC_POLICY_SET:
    return bf__rpc_cluster_handover_policy(u32Role, u32LinkID, pstRoot, pfDone, pvUser);
  case BF_RPC_DEV_SYNC_OPLOG_PULL:
    return bf__rpc_handle_dev_sync_oplog_pull(pstRoot, pfDone, pvUser);
  case BF_RPC_DEV_TOOL_EXEC:
    return bf__rpc_cluster_tool_exec(pstRoot, pfDone, pvUser);
  case BF_RPC_DEV_TOOL_EXEC_AUDIT_LIST:
    return bf__rpc_handle_dev_tool_exec_audit_list(pstRoot, pfDone, pvUser);
  case BF_RPC_BOT_EXEC_DEVICE_SWITCH:
  case BF_RPC_BOT_MANAGED_DEVICES_LIST:
  case BF_RPC_BOT_MANAGED_DEVICES_SET:
    return bf__rpc_cluster_bot_devices(u32Role, u32LinkID, pstRoot, pfDone, pvUser);
  case BF_RPC_DEV_PROBE_VENDOR:
    return bf__rpc_handle_dev_probe_vendor(pstRoot, pfDone, pvUser);
  case BF_RPC_DEV_DIAG_TOPOLOGY:
    return bf__rpc_handle_dev_diag_topology(pfDone, pvUser);
  case BF_RPC_DEV_TURN_DISPATCH:
    return bf__rpc_handle_dev_turn_dispatch(pcReqJson, uReqLen, pstRoot, pfDone, pvUser);
  case BF_RPC_DEV_TURN_CANCEL:
    return bf__rpc_handle_dev_turn_cancel(pstRoot, pfDone, pvUser);
  case BF_RPC_DEV_TURN_STEER:
    return bf__rpc_handle_dev_turn_steer(pstRoot, pfDone, pvUser);
  case BF_RPC_DEV_TURN_RECONCILE:
    return bf__rpc_handle_dev_turn_reconcile(pstRoot, pfDone, pvUser);
  case BF_RPC_DEV_SEC_TODO_PROXY_OPEN:
    return bf__rpc_handle_dev_sec_todo_proxy_open(pstRoot, pfDone, pvUser);
  case BF_RPC_DEV_SEC_TODO_PROXY_ANSWER:
    return bf__rpc_handle_dev_sec_todo_proxy_answer(pstRoot, pfDone, pvUser);
  case BF_RPC_DEV_ACCOUNT_LIST:
    return bf__rpc_iso_account_list(u32Role, pfDone, pvUser);
  case BF_RPC_DEV_CLUSTER_CONSENSUS:
    /* Reserved PEER-only compat ACK; real election uses bf_cluster_elect_winner()+accept_promote */
    bf__rpc_emit_ok(pfDone, pvUser);
    return DM_OK;
  default:
    bf__rpc_emit_err(pfDone, pvUser, DM_LINK_ERR_NOT_FOUND, NULL);
    return DM_LINK_ERR_NOT_FOUND;
  }
}
