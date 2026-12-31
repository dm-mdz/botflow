/**
 ******************************************************************************
 * @file    bf_biz_cluster_transport.c
 * @brief   B5 集群 M3 同步传输层与 M7 BLOB 分片帧桥接生命周期装配
 *          （归位 biz/cluster，严守 BF-ARCH-01/02）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.cluster.transport"

#include "bf_biz_account_reg.h"
#include "bf_biz_cluster_priv.h"
#include <dm.h>
#include "biz/chat/bf_biz_chat.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/blob/bf_svc_blob.h"

#include <stdio.h>
#include <string.h>

#define BF_CLT_BLOB_SWEEP_MS 10000u
#define BF__CLUSTER_LOCAL_NODE_PUSH_COOLDOWN_MS 2000u

static uint32 g_u32CltBlobSweepJobID = 0u;
static char s_aacPendingRmPeers[BF_CLUSTER_NODE_MAX][BF_CLUSTER_DEV_ID_CAP];
static uint32 s_u32PendingRmPeerCnt = 0u;

void bf__cluster_queue_transport_remove_peer(dm_in const char *pcDevID)
{
  uint32 u32I = 0u;
  if ((NULL == pcDevID) || ('\0' == pcDevID[0]) || (DM_TRUE != g_stCluster.bAllowLockInit))
  {
    return;
  }
  dm_mutex_lock(&g_stCluster.stAllowLock);
  for (u32I = 0u; u32I < s_u32PendingRmPeerCnt; u32I++)
  {
    if (0 == strcmp(s_aacPendingRmPeers[u32I], pcDevID))
    {
      dm_mutex_unlock(&g_stCluster.stAllowLock);
      return;
    }
  }
  if (s_u32PendingRmPeerCnt < BF_CLUSTER_NODE_MAX)
  {
    bf_str_copy(s_aacPendingRmPeers[s_u32PendingRmPeerCnt],
                sizeof(s_aacPendingRmPeers[s_u32PendingRmPeerCnt]), pcDevID);
    s_u32PendingRmPeerCnt++;
  }
  dm_mutex_unlock(&g_stCluster.stAllowLock);
}

void bf__cluster_drain_transport_remove_peers(void)
{
  char aacLocal[BF_CLUSTER_NODE_MAX][BF_CLUSTER_DEV_ID_CAP];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  if (DM_TRUE != g_stCluster.bAllowLockInit)
  {
    return;
  }
  dm_mutex_lock(&g_stCluster.stAllowLock);
  u32Cnt = s_u32PendingRmPeerCnt;
  if (u32Cnt > 0u)
  {
    memcpy(aacLocal, s_aacPendingRmPeers, (size_t)u32Cnt * sizeof(aacLocal[0]));
    s_u32PendingRmPeerCnt = 0u;
  }
  dm_mutex_unlock(&g_stCluster.stAllowLock);

  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    bf_svc_sync_transport_remove_peer(aacLocal[u32I]);
  }
}

static bf__cluster_node_mem_op_st s_astPendingNodeOps[BF_CLUSTER_NODE_MAX * 2u];
static uint32 s_u32PendingNodeOpCnt = 0u;

static bool_t bf__clt_harness_is_nonempty(dm_in const char *pcH)
{
  return ((NULL != pcH) && ('\0' != pcH[0]) && (0 != strcmp(pcH, "[]"))) ? DM_TRUE : DM_FALSE;
}

void bf__cluster_queue_node_mem_op(dm_in bool_t bDelete, dm_in const bf_cluster_node_st *pstNode)
{
  uint32 u32I = 0u;

  if ((NULL == pstNode) || ('\0' == pstNode->acDeviceID[0]) ||
      (DM_TRUE != g_stCluster.bAllowLockInit))
  {
    return;
  }
  dm_mutex_lock(&g_stCluster.stAllowLock);
  for (u32I = 0u; u32I < s_u32PendingNodeOpCnt; u32I++)
  {
    if (0 == strcmp(s_astPendingNodeOps[u32I].stNode.acDeviceID, pstNode->acDeviceID))
    {
      s_astPendingNodeOps[u32I].bDelete = bDelete;
      s_astPendingNodeOps[u32I].stNode = *pstNode;
      dm_mutex_unlock(&g_stCluster.stAllowLock);
      return;
    }
  }
  if (s_u32PendingNodeOpCnt < (uint32)ARRAY_SIZE(s_astPendingNodeOps))
  {
    s_astPendingNodeOps[s_u32PendingNodeOpCnt].bDelete = bDelete;
    s_astPendingNodeOps[s_u32PendingNodeOpCnt].stNode = *pstNode;
    s_u32PendingNodeOpCnt++;
  }
  dm_mutex_unlock(&g_stCluster.stAllowLock);
}

static void bf__clt_apply_node_mem_upsert(dm_in const bf_cluster_node_st *pstIn)
{
  bf__cluster_node_slot_st *pstSlot = NULL;
  bool_t bDirect = bf_svc_sync_is_direct_peer(pstIn->acDeviceID);
  int64 i64Now = bf__cluster_now_wall_ms();

  if (0 == strcmp(pstIn->acDeviceID, g_stCluster.stStatus.acLocalDeviceID))
  {
    return;
  }
  pstSlot = bf__cluster_find_node(pstIn->acDeviceID);
  if (NULL == pstSlot)
  {
    pstSlot = bf__cluster_alloc_or_find_node(pstIn->acDeviceID);
    if (NULL == pstSlot)
    {
      return;
    }
    pstSlot->stNode = *pstIn;
    if (DM_TRUE == bDirect)
    {
      pstSlot->stNode.bOnline = DM_TRUE;
      pstSlot->stNode.i64LastSeenMs = i64Now;
    }
    return;
  }
  if ((pstIn->i64UpdatedMs >= pstSlot->stNode.i64UpdatedMs) ||
      ((DM_FALSE == bf__clt_harness_is_nonempty(pstSlot->stNode.acHarnessesJson)) &&
       (DM_TRUE == bf__clt_harness_is_nonempty(pstIn->acHarnessesJson))))
  {
    char acOldLan[128];
    char acOldH[BF_CLUSTER_HARNESS_CAP];
    bool_t bWasOnline = pstSlot->stNode.bOnline;
    int64 i64OldSeen = pstSlot->stNode.i64LastSeenMs;
    int64 i64OldUpd = pstSlot->stNode.i64UpdatedMs;
    bool_t bFresherOnline =
        ((DM_TRUE == pstIn->bOnline) && (pstIn->i64UpdatedMs > i64OldUpd)) ? DM_TRUE : DM_FALSE;

    bf_str_copy(acOldLan, sizeof(acOldLan), pstSlot->stNode.acAddrLan);
    bf_str_copy(acOldH, sizeof(acOldH), pstSlot->stNode.acHarnessesJson);
    pstSlot->stNode = *pstIn;
    bf_str_copy(pstSlot->stNode.acAddrLan, sizeof(pstSlot->stNode.acAddrLan), acOldLan);
    if ((DM_FALSE == bf__clt_harness_is_nonempty(pstIn->acHarnessesJson)) &&
        (DM_TRUE == bf__clt_harness_is_nonempty(acOldH)))
    {
      bf_str_copy(pstSlot->stNode.acHarnessesJson, sizeof(pstSlot->stNode.acHarnessesJson), acOldH);
    }
    if (DM_TRUE == bDirect)
    {
      pstSlot->stNode.bOnline = DM_TRUE;
      pstSlot->stNode.i64LastSeenMs = i64Now;
    }
    else if (DM_TRUE == bWasOnline)
    {
      pstSlot->stNode.bOnline = DM_TRUE;
      pstSlot->stNode.i64LastSeenMs =
          ((DM_TRUE == bFresherOnline) && (pstIn->i64LastSeenMs > i64OldSeen))
              ? pstIn->i64LastSeenMs
              : i64OldSeen;
    }
    else if (DM_TRUE == bFresherOnline)
    {
      pstSlot->stNode.bOnline = DM_TRUE;
      pstSlot->stNode.i64LastSeenMs =
          (pstIn->i64LastSeenMs > i64OldSeen) ? pstIn->i64LastSeenMs : i64OldSeen;
    }
    else
    {
      pstSlot->stNode.bOnline = DM_FALSE;
      pstSlot->stNode.i64LastSeenMs = i64OldSeen;
    }
    if (i64OldUpd > pstSlot->stNode.i64UpdatedMs)
    {
      pstSlot->stNode.i64UpdatedMs = i64OldUpd;
    }
  }
  else if (DM_TRUE == bDirect)
  {
    pstSlot->stNode.bOnline = DM_TRUE;
    pstSlot->stNode.i64LastSeenMs = i64Now;
  }
}

void bf__cluster_drain_node_mem_ops(void)
{
  bf__cluster_node_mem_op_st *pastLocal = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  if ((DM_TRUE != g_stCluster.bInited) || (DM_TRUE != g_stCluster.bAllowLockInit))
  {
    return;
  }
  dm_mutex_lock(&g_stCluster.stAllowLock);
  u32Cnt = s_u32PendingNodeOpCnt;
  if (u32Cnt > 0u)
  {
    pastLocal = (bf__cluster_node_mem_op_st *)dm_malloc_tag((size_t)u32Cnt * sizeof(*pastLocal),
                                                            DM_MEM_TAG_SCENARIO);
    if (NULL != pastLocal)
    {
      memcpy(pastLocal, s_astPendingNodeOps, (size_t)u32Cnt * sizeof(*pastLocal));
      s_u32PendingNodeOpCnt = 0u;
    }
  }
  dm_mutex_unlock(&g_stCluster.stAllowLock);
  if (NULL == pastLocal)
  {
    return;
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (DM_TRUE == pastLocal[u32I].bDelete)
    {
      bf__cluster_node_slot_st *pstOld = bf__cluster_find_node(pastLocal[u32I].stNode.acDeviceID);
      if (NULL != pstOld)
      {
        memset(pstOld, 0, sizeof(*pstOld));
      }
    }
    else
    {
      bf__clt_apply_node_mem_upsert(&pastLocal[u32I].stNode);
    }
  }
  dm_free_tag(pastLocal);
}

void bf_cluster_on_sync_applied(dm_in const char *pcEntityType, dm_in uint32 u32Count,
                                dm_io void *pvUser)
{
  char acJson[160];
  int iLen = 0;

  (void)pvUser;
  bf__cluster_drain_node_mem_ops();
  bf__cluster_drain_transport_remove_peers();
  iLen = snprintf(acJson, sizeof(acJson),
                  "{\"event\":\"sync_applied\",\"entity_type\":\"%s\",\"count\":%u}",
                  (NULL != pcEntityType) ? pcEntityType : "delta", (unsigned)u32Count);
  if ((iLen > 0) && ((size_t)iLen < sizeof(acJson)))
  {
    (void)push_emit(BF_CLUSTER_TOPIC_DEV, "sync", acJson, (uint32)iLen);
  }
  bf_ws_reconcile_pending_managers_async();
  bf_svc_sec_flush_synced_events();
  bf_chat_trigger_missing_blob_pull();
}

static int bf__clt_blob_send_frame(dm_in const char *pcPeerID, dm_in uint16 u16SubOp,
                                   dm_in const void *pvData, dm_in uint32 u32Len,
                                   dm_io void *pvUser)
{
  (void)pvUser;
  return bf_svc_sync_send_blob(pcPeerID, u16SubOp, pvData, u32Len);
}

static void bf__clt_on_blob_frame(dm_in const char *pcPeerID, dm_in uint16 u16SubOp,
                                  dm_in const uint8 *pu8Data, dm_in uint32 u32Len,
                                  dm_io void *pvUser)
{
  (void)pvUser;
  if ((BF_BLOB_SUB_STREAM_PUSH_CUA == u16SubOp) || (BF_BLOB_SUB_AFAR_RELAY == u16SubOp))
  {
    bf_svc_sync_stream_on_media_frame(pcPeerID, u16SubOp, pu8Data, u32Len);
    return;
  }
  blob_peer_on_frame(pcPeerID, u16SubOp, pu8Data, u32Len, bf__clt_blob_send_frame, NULL);
}

static void bf__clt_blob_sweep_fire(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  (void)pstCtx;
  (void)pvUser;
  blob_peer_sweep_idle();
}

static int bf__clt_sync_build_hello(dm_in const char *pcNonce, dm_out bf_sync_hello_info_st *pstOut,
                                    dm_io void *pvUser)
{
  bf_cluster_status_st stSt;
  bf_cluster_node_st stLocal;
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
  char acMsg[192];
  int iMsgLen = 0;

  (void)pvUser;
  memset(&stSt, 0, sizeof(stSt));
  memset(&stLocal, 0, sizeof(stLocal));
  if (DM_OK != bf_cluster_status_get(&stSt))
  {
    return DM_LINK_ERR_STATE;
  }
  (void)bf_cluster_node_get(stSt.acLocalDeviceID, &stLocal);
  bf_str_copy(pstOut->acDeviceID, sizeof(pstOut->acDeviceID), stSt.acLocalDeviceID);
  bf_str_copy(pstOut->acName, sizeof(pstOut->acName),
              ('\0' != stLocal.acName[0]) ? stLocal.acName : stSt.acLocalDeviceID);
  bf_str_copy(pstOut->acOs, sizeof(pstOut->acOs),
              ('\0' != stLocal.acOs[0]) ? stLocal.acOs : dm_os_platform_tag());
  bf_str_copy(pstOut->acFormFactor, sizeof(pstOut->acFormFactor),
              ('\0' != stLocal.acFormFactor[0]) ? stLocal.acFormFactor : "desktop");
  bf_str_copy(pstOut->acRole, sizeof(pstOut->acRole),
              (BF_CROLE_PRIMARY == stSt.eRole) ? "primary" : "follower");
  pstOut->u32RoleTier = (0u != stLocal.u32RoleTier) ? stLocal.u32RoleTier : BF_ROLE_TIER_DESKTOP;
  pstOut->u64ClusterEpoch = stSt.u64ClusterEpoch;
  bf_str_copy(pstOut->acPrimaryDeviceID, sizeof(pstOut->acPrimaryDeviceID), stSt.acPrimaryDeviceID);
  (void)bf_cluster_lan_group_tag_get(pstOut->acGroupTag, sizeof(pstOut->acGroupTag));
  (void)bf_cluster_get_local_ed25519_pub_hex(pstOut->acEd25519PubHex,
                                             sizeof(pstOut->acEd25519PubHex));
  bf_str_copy(pstOut->acNonce, sizeof(pstOut->acNonce), pcNonce);
  iMsgLen = snprintf(acMsg, sizeof(acMsg), "%s:%s", pstOut->acDeviceID, pstOut->acNonce);
  if ((iMsgLen > 0) && ((size_t)iMsgLen < sizeof(acMsg)) &&
      (DM_OK == bf_cluster_sign_ed25519((const uint8 *)acMsg, (size_t)iMsgLen, au8Sig)))
  {
    bf__cluster_hex_encode(au8Sig, sizeof(au8Sig), pstOut->acSigHex);
  }
  return DM_OK;
}

static int bf__clt_sync_verify_peer(dm_in const bf_sync_hello_info_st *pstPeer,
                                    dm_in const char *pcRemoteIp, dm_in uint16 u16SyncPort,
                                    dm_io void *pvUser)
{
  char acLocalTag[40];
  bf_cluster_node_st stNode;
  bf_cluster_allow_ent_st stAllow;

  (void)pvUser;
  memset(acLocalTag, 0, sizeof(acLocalTag));
  if (DM_OK == bf_cluster_lan_group_tag_get(acLocalTag, sizeof(acLocalTag)))
  {
    if ((32u != strlen(pstPeer->acGroupTag)) ||
        (DM_TRUE != dm_crypto_const_eq(pstPeer->acGroupTag, acLocalTag, 32u)))
    {
      return DM_PERM;
    }
  }
  else
  {
    /* BF-871: Unenrolled local node MUST fail-closed (DM_PERM) unconditionally. */
    return DM_PERM;
  }

  memset(&stNode, 0, sizeof(stNode));
  (void)bf_cluster_node_get(pstPeer->acDeviceID, &stNode);
  bf_str_copy(stNode.acDeviceID, sizeof(stNode.acDeviceID), pstPeer->acDeviceID);
  if ('\0' != pstPeer->acName[0])
  {
    bf_str_copy(stNode.acName, sizeof(stNode.acName), pstPeer->acName);
  }
  else if ('\0' == stNode.acName[0])
  {
    bf_str_copy(stNode.acName, sizeof(stNode.acName), pstPeer->acDeviceID);
  }
  if (('\0' != pstPeer->acOs[0]) && (0 != strcmp(pstPeer->acOs, "unknown")))
  {
    bf_str_copy(stNode.acOs, sizeof(stNode.acOs), pstPeer->acOs);
  }
  else if ('\0' == stNode.acOs[0])
  {
    bf_str_copy(stNode.acOs, sizeof(stNode.acOs), "unknown");
  }
  if (('\0' != pstPeer->acFormFactor[0]) && (0 != strcmp(pstPeer->acFormFactor, "unknown")))
  {
    bf_str_copy(stNode.acFormFactor, sizeof(stNode.acFormFactor), pstPeer->acFormFactor);
  }
  else if ('\0' == stNode.acFormFactor[0])
  {
    bf_str_copy(stNode.acFormFactor, sizeof(stNode.acFormFactor), "desktop");
  }
  if (0u != pstPeer->u32RoleTier)
  {
    stNode.u32RoleTier = pstPeer->u32RoleTier;
  }
  else if (0u == stNode.u32RoleTier)
  {
    stNode.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  }
  if (('\0' == stNode.acAddrLan[0]) && (NULL != pcRemoteIp) && ('\0' != pcRemoteIp[0]) &&
      (bf__cluster_lan_ip_rank(pcRemoteIp) > 0u))
  {
    if (u16SyncPort > 0u)
    {
      (void)snprintf(stNode.acAddrLan, sizeof(stNode.acAddrLan), "%s:%u", pcRemoteIp,
                     (unsigned)u16SyncPort);
    }
    else
    {
      bf_str_copy(stNode.acAddrLan, sizeof(stNode.acAddrLan), pcRemoteIp);
    }
  }
  stNode.bOnline = DM_TRUE;
  (void)bf_cluster_node_upsert(&stNode);
  if (64u == strlen(pstPeer->acEd25519PubHex))
  {
    memset(&stAllow, 0, sizeof(stAllow));
    bf_str_copy(stAllow.acDeviceID, sizeof(stAllow.acDeviceID), pstPeer->acDeviceID);
    bf_str_copy(stAllow.acDeviceName, sizeof(stAllow.acDeviceName), stNode.acName);
    stAllow.u32RoleTier = stNode.u32RoleTier;
    bf_str_copy(stAllow.acEd25519PubHex, sizeof(stAllow.acEd25519PubHex), pstPeer->acEd25519PubHex);
    bf_str_copy(stAllow.acX25519PubHex, sizeof(stAllow.acX25519PubHex), pstPeer->acEd25519PubHex);
    (void)bf_cluster_allowlist_add(&stAllow);
  }
  /* S1223-152205 / BF-712: NEVER mutate epoch/role/freeze inside pfVerifyPeer before Ed25519
   * signature verification (sync_peer_preverify_hello / sync_peer_verify_hello); defer strictly
   * to verified bf__clt_sync_on_hb. */
  return DM_OK;
}

static void bf__clt_sync_on_hb(dm_in const char *pcPeerID, dm_in uint32 u32RttMs,
                               dm_in uint64 u64RemoteEpoch, dm_in const char *pcRemotePrimary,
                               dm_io void *pvUser)
{
  (void)pvUser;
  (void)bf_cluster_node_heartbeat(pcPeerID, u32RttMs, 0u);
  if (u64RemoteEpoch > 0u)
  {
    (void)bf_cluster_sync_remote_epoch_from(pcPeerID, u64RemoteEpoch, pcRemotePrimary);
  }
  (void)bf_cluster_reconcile_role();
}

void bf_cluster_force_push_local_node(dm_in const char *pcReason, dm_in bool_t bBypassCooldown)
{
  bf__cluster_node_slot_st *pstSlot = NULL;
  uint64 u64NowMono = 0u;
  int64 i64Now = 0;

  if (DM_TRUE != g_stCluster.bInited)
  {
    return;
  }
  u64NowMono = bf__cluster_now_mono_ms();
  if ((DM_FALSE == bBypassCooldown) && (g_stCluster.u64LastLocalNodePushMonoMs > 0u) &&
      (u64NowMono >= g_stCluster.u64LastLocalNodePushMonoMs) &&
      ((u64NowMono - g_stCluster.u64LastLocalNodePushMonoMs) <
       (uint64)BF__CLUSTER_LOCAL_NODE_PUSH_COOLDOWN_MS))
  {
    return;
  }
  pstSlot = bf__cluster_find_node(g_stCluster.stStatus.acLocalDeviceID);
  if (NULL == pstSlot)
  {
    return;
  }
  if (DM_FALSE == bf__clt_harness_is_nonempty(pstSlot->stNode.acHarnessesJson))
  {
    bf_cluster_sync_local_harnesses();
    pstSlot = bf__cluster_find_node(g_stCluster.stStatus.acLocalDeviceID);
    if (NULL == pstSlot)
    {
      return;
    }
  }
  i64Now = bf__cluster_now_wall_ms();
  if (i64Now <= pstSlot->stNode.i64UpdatedMs)
  {
    i64Now = pstSlot->stNode.i64UpdatedMs + 1;
  }
  pstSlot->stNode.bOnline = DM_TRUE;
  pstSlot->stNode.i64UpdatedMs = i64Now;
  if (i64Now > pstSlot->stNode.i64LastSeenMs)
  {
    pstSlot->stNode.i64LastSeenMs = i64Now;
  }
  pstSlot->i64LastSavedMs = i64Now;
  g_stCluster.u64LastLocalNodePushMonoMs = (u64NowMono > 0u) ? u64NowMono : 1u;
  (void)bf__cluster_submit_save_node(&pstSlot->stNode);
  (void)sync_notify_change("dev_node", pstSlot->stNode.acDeviceID, NULL);
  BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "CLUSTER_LOCAL_NODE_FORCE_PUSH"}),
              "reason=%s dev=%s harnesses_len=%u updated_ms=%lld",
              (NULL != pcReason) ? pcReason : "unknown", pstSlot->stNode.acDeviceID,
              (unsigned)strlen(pstSlot->stNode.acHarnessesJson), (long long)i64Now);
}

static void bf__clt_sync_on_peer_authed(dm_in const char *pcPeerID, dm_io void *pvUser)
{
  (void)pvUser;
  bf_cluster_force_push_local_node("peer_authed", DM_FALSE);
  if ((DM_TRUE == g_stCluster.bInited) && (BF_CROLE_PRIMARY == g_stCluster.stStatus.eRole) &&
      (NULL != pcPeerID) && ('\0' != pcPeerID[0]) &&
      (0 != strcmp(pcPeerID, g_stCluster.stStatus.acLocalDeviceID)))
  {
    bf__cluster_node_slot_st *pstPeer = bf__cluster_find_node(pcPeerID);
    if (NULL != pstPeer)
    {
      int64 i64Now = bf__cluster_now_wall_ms();
      if (i64Now <= pstPeer->stNode.i64UpdatedMs)
      {
        i64Now = pstPeer->stNode.i64UpdatedMs + 1;
      }
      pstPeer->stNode.bOnline = DM_TRUE;
      pstPeer->stNode.i64LastSeenMs = i64Now;
      pstPeer->stNode.i64UpdatedMs = i64Now;
      pstPeer->i64LastSavedMs = i64Now;
      (void)bf__cluster_submit_save_node(&pstPeer->stNode);
      (void)sync_notify_change("dev_node", pstPeer->stNode.acDeviceID, NULL);
    }
  }
}

static void bf__clt_sync_on_peer_lost(dm_in const char *pcPeerID, dm_in const char *pcReason,
                                      dm_io void *pvUser)
{
  (void)pcReason;
  (void)pvUser;
  (void)bf_cluster_node_mark_offline(pcPeerID);
  bf_cluster_rturn_on_peer_lost(pcPeerID);
  bf_svc_sync_stream_on_peer_lost(pcPeerID);
}

static bool_t bf__clt_sync_proj_enabled(dm_in const char *pcProjUID, dm_io void *pvUser)
{
  bool_t bEn = DM_TRUE;
  (void)pvUser;
  if (DM_OK == bf_cluster_sync_policy_get(pcProjUID, &bEn))
  {
    return bEn;
  }
  return DM_TRUE;
}

static void bf__clt_on_peer_discovered(dm_in const char *pcPeerID, dm_in const char *pcHost,
                                       dm_in uint16 u16SyncPort, dm_in uint16 u16HttpPort,
                                       dm_io void *pvUser)
{
  (void)pvUser;
  (void)bf_svc_sync_transport_ensure_peer(pcPeerID, pcHost, u16SyncPort, u16HttpPort);
}

int bf_cluster_sync_transport_start(dm_in uint16 u16HttpPort,
                                    dm_in bf_cluster_sync_rpc_req_fn pfOnRpcReq,
                                    dm_io void *pvRpcUser)
{
  bf_svc_sync_transport_hooks_st stTr;
  bf_sched_job_req_st stBlobReq;
  bf_cluster_status_st stCl;
  uint16 u16SyncPort = 0u;
  int iRc = DM_OK;

  g_stCluster.u64LastLocalNodePushMonoMs = 0u;
  memset(&stTr, 0, sizeof(stTr));
  stTr.pfBuildHello = bf__clt_sync_build_hello;
  stTr.pfVerifyPeer = bf__clt_sync_verify_peer;
  stTr.pfOnHeartbeat = bf__clt_sync_on_hb;
  stTr.pfOnPeerLost = bf__clt_sync_on_peer_lost;
  stTr.pfOnPeerAuthed = bf__clt_sync_on_peer_authed;
  stTr.pfIsProjSyncEnabled = bf__clt_sync_proj_enabled;
  stTr.pfOnBlobFrame = bf__clt_on_blob_frame;
  stTr.pfOnRpcReq = pfOnRpcReq;
  stTr.pvUser = pvRpcUser;
  if ((0u != u16HttpPort) && ((uint16)BF_CHAN_PORT_SYNC == u16HttpPort))
  {
    u16SyncPort = (uint16)(BF_CHAN_PORT_SYNC + 1u);
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "SYNC_PORT_SHIFT"}), "http_port=%u sync_port=%u",
                (unsigned)u16HttpPort, (unsigned)u16SyncPort);
  }
  iRc = bf_svc_sync_transport_start(u16SyncPort, &stTr);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  memset(&stBlobReq, 0, sizeof(stBlobReq));
  stBlobReq.pcKey = "blob.upload.sweep";
  stBlobReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stBlobReq.u32DelayMs = BF_CLT_BLOB_SWEEP_MS;
  stBlobReq.u32RepeatMs = BF_CLT_BLOB_SWEEP_MS;
  stBlobReq.pfCb = bf__clt_blob_sweep_fire;
  (void)sched_schedule(&stBlobReq, &g_u32CltBlobSweepJobID);

  bf_cluster_lan_set_sync_port(bf_svc_sync_transport_port());
  bf_cluster_set_peer_discovered_cb(bf__clt_on_peer_discovered, NULL);
  memset(&stCl, 0, sizeof(stCl));
  if (DM_OK == bf_cluster_status_get(&stCl))
  {
    bf_svc_sync_set_epoch((stCl.u64ClusterEpoch > 0u) ? stCl.u64ClusterEpoch : 1u,
                          (BF_CROLE_PRIMARY == stCl.eRole) ? DM_TRUE : DM_FALSE);
    bf_svc_sync_set_primary(stCl.acPrimaryDeviceID);
  }
  else
  {
    bf_svc_sync_set_epoch(1u, DM_TRUE);
  }
  bf_cluster_lan_beacon_poke();
  bf_cluster_scan_known_peers();
  return DM_OK;
}

void bf_cluster_sync_transport_stop(void)
{
  if (0u != g_u32CltBlobSweepJobID)
  {
    (void)sched_cancel(g_u32CltBlobSweepJobID);
    g_u32CltBlobSweepJobID = 0u;
  }
  bf_cluster_set_peer_discovered_cb(NULL, NULL);
  bf_svc_sync_transport_stop();
  g_stCluster.u64LastLocalNodePushMonoMs = 0u;
  if (DM_TRUE == g_stCluster.bAllowLockInit)
  {
    dm_mutex_lock(&g_stCluster.stAllowLock);
    s_u32PendingRmPeerCnt = 0u;
    s_u32PendingNodeOpCnt = 0u;
    dm_mutex_unlock(&g_stCluster.stAllowLock);
  }
}

void bf_cluster_sync_quiesce_for_switch(void)
{
  bf_cluster_lan_beacon_stop();
  bf_cluster_sync_transport_stop();
  sync_quiesce_drop_pending();
  blob_peer_reset_all();
  if (DM_TRUE == g_stCluster.bAllowLockInit)
  {
    dm_mutex_lock(&g_stCluster.stAllowLock);
    s_u32PendingRmPeerCnt = 0u;
    s_u32PendingNodeOpCnt = 0u;
    dm_mutex_unlock(&g_stCluster.stAllowLock);
  }
}
