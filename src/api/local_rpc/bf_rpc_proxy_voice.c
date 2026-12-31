/**
 ******************************************************************************
 * @file    bf_rpc_proxy_voice.c
 * @brief   BF-628 跨机语音 ASR 代理路由器（5720..5723）：
 *          - 确定性候选主机排序与 auto_failover（最多 2 跳）/ pinned 快败；
 *          - HTTP 4xx 语义错误（DM_PERM/DM_INVALID/DM_BUSY）严禁切换主机；
 *          - 5721 M4 Vault 密文 0x04 单向复制到在线已认证 peer（零明文落库/日志）；
 *          - 5723 跨机单帧 <=960 KiB 护栏与 BF-658 VOICE DFX 限频锚点。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.voice.proxy"

#include "bf_rpc_proxy_voice.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm/crypto.h>
#include <dm/frame.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_VPX_CAP_TTL_MS 30000LL
#define BF_VPX_PROBE_TMO_MS 3000u
#define BF_VPX_PLAN_MAX 8u
#define BF_VPX_MAX_FAILOVER_HOPS 2u
#define BF_VPX_TOTAL_BUDGET_CAP_MS 60000u
#define BF_VPX_REPLICA_TMO_MS 5000u

typedef struct bf__vpx_peer_cap
{
  bool_t bUsed;
  bool_t bProbed;
  bool_t bProbeInflight;
  bool_t bHasApiKey;
  bool_t bLocalAsrReady;
  int64 i64LocalAsrCheckedMs;
  int64 i64CachedAtMonoMs;
  char acDeviceID[BF_CLUSTER_DEV_ID_CAP];
} bf__vpx_peer_cap_st;

typedef struct bf__vpx_cand
{
  char acDeviceID[BF_CLUSTER_DEV_ID_CAP];
  char acName[128];
  bool_t bOnline;
  bool_t bIsPrimary;
  bool_t bIsLocal;
  bool_t bProbed;
  bool_t bHasApiKey;
  bool_t bLocalAsrReady;
} bf__vpx_cand_st;

typedef struct bf__vpx_plan
{
  char aacDevs[BF_VPX_PLAN_MAX][BF_CLUSTER_DEV_ID_CAP];
  bool_t abIsLocal[BF_VPX_PLAN_MAX];
  uint32 u32Count;
  char acInitialFailoverFrom[BF_CLUSTER_DEV_ID_CAP];
  char acFailedDev[BF_CLUSTER_DEV_ID_CAP];
} bf__vpx_plan_st;

typedef struct bf__vpx_probe_ctx
{
  char acPeerID[BF_CLUSTER_DEV_ID_CAP];
} bf__vpx_probe_ctx_st;

typedef struct bf__vpx_exec_ctx
{
  uint32 u32LinkID;
  uint32 u32AttemptIdx;
  uint32 u32MaxAttempts;
  uint32 u32TotalBudgetMs;
  int64 i64StartMonoMs;
  bf__vpx_plan_st stPlan;
  char acFailoverFrom[BF_CLUSTER_DEV_ID_CAP];
  bool_t bFailoverUsed;
  char *pcReqCopy;
  size_t uReqLen;
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__vpx_exec_ctx_st;

typedef struct bf__vpx_cfg_fwd_ctx
{
  bool_t bInvalidateOnDone;
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__vpx_cfg_fwd_ctx_st;

static bf__vpx_peer_cap_st g_astVpxCaps[BF_CLUSTER_NODE_MAX];
static bf_dfx_rl_bucket_st g_stVoiceFailoverRlBkt;
static bf_dfx_rl_bucket_st g_stVoiceFailRlBkt;

/* ======================== BF-658 DFX 语音锚点 ======================== */

static void vpx__dfx_failover(dm_in int iRc, dm_in const char *pcFrom, dm_in const char *pcTo,
                              dm_in uint32 u32Hop)
{
  bf_dfx_ctx_st stC;

  memset(&stC, 0, sizeof(stC));
  stC.pcOp = "ASR_FAILOVER";
  stC.i32Rc = (int32)iRc;
  bf_dfx_log_emit_rl(DM_LOG_LEVEL_WARN, DM_LOG_MOD, __FILE__, __LINE__, &g_stVoiceFailoverRlBkt,
                     BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stC, "from=%s to=%s hop=%u",
                     (NULL != pcFrom) ? pcFrom : "", (NULL != pcTo) ? pcTo : "", (unsigned)u32Hop);
}

void bf__rpc_voice_dfx_note_fail(dm_in int iRc, dm_in int32 i32HttpStatus, dm_in int64 i64Ms,
                                 dm_in const char *pcDevID, dm_in bool_t bFailoverUsed)
{
  bf_dfx_ctx_st stC;

  memset(&stC, 0, sizeof(stC));
  stC.pcOp = "ASR_FAIL";
  stC.i32Rc = (int32)iRc;
  stC.i64Ms = i64Ms;
  bf_dfx_log_emit_rl(DM_LOG_LEVEL_ERROR, DM_LOG_MOD, __FILE__, __LINE__, &g_stVoiceFailRlBkt,
                     BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stC, "dev=%s http=%d failover=%u",
                     (NULL != pcDevID) ? pcDevID : "", (int)i32HttpStatus,
                     (unsigned)(DM_TRUE == bFailoverUsed ? 1u : 0u));
}

void bf__rpc_voice_dfx_note_done(dm_in int64 i64Ms, dm_in const char *pcDevID,
                                 dm_in bool_t bFailoverUsed, dm_in const char *pcFromDev)
{
  bf_dfx_ctx_st stC;

  if ((i64Ms <= 2000) && (DM_FALSE == bFailoverUsed))
  {
    return;
  }
  memset(&stC, 0, sizeof(stC));
  stC.pcOp = "ASR_DONE";
  stC.i32Rc = 0;
  stC.i64Ms = i64Ms;
  bf_dfx_log_emit(DM_LOG_LEVEL_INFO, DM_LOG_MOD, __FILE__, __LINE__, &stC,
                  "dev=%s failover=%u from=%s", (NULL != pcDevID) ? pcDevID : "",
                  (unsigned)(DM_TRUE == bFailoverUsed ? 1u : 0u),
                  (NULL != pcFromDev) ? pcFromDev : "");
}

/* ======================== Peer 能力缓存与异步探活 ======================== */

static bool_t vpx__is_local_dev(dm_in const char *pcDev)
{
  if ((NULL == pcDev) || ('\0' == pcDev[0]))
  {
    return DM_FALSE;
  }
  return ((0 == strcmp(pcDev, "local")) || (0 == strcmp(pcDev, g_stLocalRpc.acLocalDeviceID)))
             ? DM_TRUE
             : DM_FALSE;
}

static bf__vpx_peer_cap_st *vpx__cap_find(dm_in const char *pcDevID, dm_in bool_t bCreate)
{
  uint32 u32I = 0u;
  bf__vpx_peer_cap_st *pstFree = NULL;

  if ((NULL == pcDevID) || ('\0' == pcDevID[0]))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_CLUSTER_NODE_MAX; u32I++)
  {
    if ((DM_TRUE == g_astVpxCaps[u32I].bUsed) &&
        (0 == strcmp(g_astVpxCaps[u32I].acDeviceID, pcDevID)))
    {
      return &g_astVpxCaps[u32I];
    }
    if ((DM_FALSE == g_astVpxCaps[u32I].bUsed) && (NULL == pstFree))
    {
      pstFree = &g_astVpxCaps[u32I];
    }
  }
  if ((DM_TRUE == bCreate) && (NULL != pstFree))
  {
    memset(pstFree, 0, sizeof(*pstFree));
    pstFree->bUsed = DM_TRUE;
    bf_str_copy(pstFree->acDeviceID, sizeof(pstFree->acDeviceID), pcDevID);
    return pstFree;
  }
  return NULL;
}

static void vpx__on_probe_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                               dm_io void *pvUser)
{
  bf__vpx_probe_ctx_st *pstCtx = (bf__vpx_probe_ctx_st *)pvUser;
  bf__vpx_peer_cap_st *pstCap = NULL;

  if (NULL == pstCtx)
  {
    return;
  }
  pstCap = vpx__cap_find(pstCtx->acPeerID, DM_TRUE);
  if (NULL != pstCap)
  {
    pstCap->bProbeInflight = DM_FALSE;
    pstCap->i64CachedAtMonoMs = bf_now_mono_ms();
    if ((DM_OK == iRc) && (NULL != pcRespJson) && (uRespLen > 0u))
    {
      dm_json_doc_t *pstDoc = dm_json_read(pcRespJson, uRespLen, 16384u, NULL);
      if (NULL != pstDoc)
      {
        const dm_json_val_t *pstR = dm_json_doc_root(pstDoc);
        pstCap->bProbed = DM_TRUE;
        pstCap->bHasApiKey = dm_json_bool(pstR, "/has_api_key", DM_FALSE);
        pstCap->bLocalAsrReady = dm_json_bool(pstR, "/local_asr_ready", DM_FALSE);
        pstCap->i64LocalAsrCheckedMs = dm_json_int(pstR, "/local_asr_checked_ms", 0);
        dm_json_doc_free(pstDoc);
      }
    }
  }
  dm_free_tag(pstCtx);
}

static void vpx__maybe_probe_peer_async(dm_in const char *pcPeerID, dm_in bool_t bVoiceEnabled)
{
  bf__vpx_peer_cap_st *pstCap = NULL;
  int64 i64Now = 0;
  bf__vpx_probe_ctx_st *pstCtx = NULL;

  if ((DM_FALSE == bVoiceEnabled) || (NULL == pcPeerID) || ('\0' == pcPeerID[0]) ||
      (DM_FALSE == bf_svc_sync_has_authed_peer(pcPeerID)))
  {
    return;
  }
  pstCap = vpx__cap_find(pcPeerID, DM_TRUE);
  if ((NULL == pstCap) || (DM_TRUE == pstCap->bProbeInflight))
  {
    return;
  }
  i64Now = bf_now_mono_ms();
  if ((pstCap->i64CachedAtMonoMs > 0) && ((i64Now - pstCap->i64CachedAtMonoMs) < BF_VPX_CAP_TTL_MS))
  {
    return;
  }
  pstCtx = (bf__vpx_probe_ctx_st *)dm_calloc_tag(1u, sizeof(*pstCtx), BF_RPC_MEM_TAG);
  if (NULL == pstCtx)
  {
    return;
  }
  bf_str_copy(pstCtx->acPeerID, sizeof(pstCtx->acPeerID), pcPeerID);
  pstCap->bProbeInflight = DM_TRUE;
  if (DM_OK != bf_svc_sync_rpc_call_peer_checked(pcPeerID, BF_RPC_VOICE_ASR_CONFIG_GET, 0u, "{}",
                                                 2u, BF_VPX_PROBE_TMO_MS, vpx__on_probe_done,
                                                 pstCtx))
  {
    pstCap->bProbeInflight = DM_FALSE;
    dm_free_tag(pstCtx);
  }
}

void bf__rpc_proxy_voice_invalidate_cache(void)
{
  memset(g_astVpxCaps, 0, sizeof(g_astVpxCaps));
}

void bf__rpc_proxy_voice_on_peer_lost(dm_in const char *pcPeerID)
{
  bf__vpx_peer_cap_st *pstCap = vpx__cap_find(pcPeerID, DM_FALSE);
  if (NULL != pstCap)
  {
    memset(pstCap, 0, sizeof(*pstCap));
  }
}

void bf__rpc_proxy_voice_fini(void)
{
  memset(g_astVpxCaps, 0, sizeof(g_astVpxCaps));
  memset(&g_stVoiceFailoverRlBkt, 0, sizeof(g_stVoiceFailoverRlBkt));
  memset(&g_stVoiceFailRlBkt, 0, sizeof(g_stVoiceFailRlBkt));
}

/* ======================== 候选主机收集与确定性排序 ======================== */

static bool_t vpx__cand_exists(dm_in const bf__vpx_cand_st *pastCands, dm_in uint32 u32Cnt,
                               dm_in const char *pcDevID)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(pastCands[u32I].acDeviceID, pcDevID))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static uint32 vpx__collect_candidates(dm_in const bf_voice_asr_cfg_st *pstCfg,
                                      dm_in const bf_cluster_status_st *pstSt,
                                      dm_in bool_t bTriggerProbe, dm_out bf__vpx_cand_st *pastOut,
                                      dm_in uint32 u32Cap)
{
  uint32 u32Out = 0u;
  uint32 u32NodeCnt = 0u;
  uint32 u32PeerCnt = 0u;
  uint32 u32I = 0u;
  bool_t bLocalReady = DM_FALSE;
  bf_bot_managed_dev_view_st *pastNodes = NULL;
  char (*paacPeers)[64] = NULL;

  bf_voice_asr_local_ready_get(&bLocalReady, NULL);
  pastNodes = (bf_bot_managed_dev_view_st *)dm_calloc_tag(
      BF_CLUSTER_NODE_MAX, sizeof(bf_bot_managed_dev_view_st), BF_RPC_MEM_TAG);
  if ((NULL != pastNodes) &&
      (DM_OK == bf_cluster_node_list(0, pastNodes, BF_CLUSTER_NODE_MAX, &u32NodeCnt)))
  {
    for (u32I = 0u; (u32I < u32NodeCnt) && (u32Out < u32Cap); u32I++)
    {
      const bf_bot_managed_dev_view_st *pstN = &pastNodes[u32I];
      bf__vpx_cand_st *pstC = NULL;
      bool_t bLoc = vpx__is_local_dev(pstN->acDeviceID);

      if ((pstN->u32RoleTier <= BF_ROLE_TIER_CONTROL_ONLY) || ('\0' == pstN->acDeviceID[0]))
      {
        continue;
      }
      pstC = &pastOut[u32Out++];
      memset(pstC, 0, sizeof(*pstC));
      bf_str_copy(pstC->acDeviceID, sizeof(pstC->acDeviceID), pstN->acDeviceID);
      bf_str_copy(pstC->acName, sizeof(pstC->acName),
                  ('\0' != pstN->acName[0]) ? pstN->acName : pstN->acDeviceID);
      pstC->bIsLocal = bLoc;
      pstC->bIsPrimary = ((0 == strcmp(pstN->acDeviceID, pstSt->acPrimaryDeviceID)) ||
                          ((DM_TRUE == bLoc) && ((BF_CROLE_PRIMARY == pstSt->eRole) ||
                                                 (BF_CROLE_STANDALONE == pstSt->eRole))))
                             ? DM_TRUE
                             : DM_FALSE;
      if (DM_TRUE == bLoc)
      {
        pstC->bOnline = DM_TRUE;
        pstC->bProbed = DM_TRUE;
        pstC->bHasApiKey = pstCfg->bHasApiKey;
        pstC->bLocalAsrReady = bLocalReady;
      }
      else
      {
        bf__vpx_peer_cap_st *pstCap = vpx__cap_find(pstN->acDeviceID, DM_FALSE);
        pstC->bOnline = bf_svc_sync_has_authed_peer(pstN->acDeviceID);
        if (NULL != pstCap)
        {
          pstC->bProbed = pstCap->bProbed;
          pstC->bHasApiKey = pstCap->bHasApiKey;
          pstC->bLocalAsrReady = pstCap->bLocalAsrReady;
        }
        if ((DM_TRUE == bTriggerProbe) && (DM_TRUE == pstC->bOnline))
        {
          vpx__maybe_probe_peer_async(pstN->acDeviceID, pstCfg->bEnabled);
        }
      }
    }
  }
  if (NULL != pastNodes)
  {
    dm_free_tag(pastNodes);
  }

  /* 补齐本机（如尚未写入 dev_node 的单机/单测态） */
  if (('\0' != g_stLocalRpc.acLocalDeviceID[0]) && (u32Out < u32Cap) &&
      (DM_FALSE == vpx__cand_exists(pastOut, u32Out, g_stLocalRpc.acLocalDeviceID)))
  {
    bf__vpx_cand_st *pstC = &pastOut[u32Out++];
    memset(pstC, 0, sizeof(*pstC));
    bf_str_copy(pstC->acDeviceID, sizeof(pstC->acDeviceID), g_stLocalRpc.acLocalDeviceID);
    bf_str_copy(pstC->acName, sizeof(pstC->acName), g_stLocalRpc.acLocalDeviceID);
    pstC->bIsLocal = DM_TRUE;
    pstC->bOnline = DM_TRUE;
    pstC->bProbed = DM_TRUE;
    pstC->bIsPrimary =
        ((BF_CROLE_PRIMARY == pstSt->eRole) || (BF_CROLE_STANDALONE == pstSt->eRole) ||
         (0 == strcmp(g_stLocalRpc.acLocalDeviceID, pstSt->acPrimaryDeviceID)))
            ? DM_TRUE
            : DM_FALSE;
    pstC->bHasApiKey = pstCfg->bHasApiKey;
    pstC->bLocalAsrReady = bLocalReady;
  }

  /* 补齐已认证在线 peer（防 dev_node 尚未刷新时的冷启空窗） */
  paacPeers = (char (*)[64])dm_calloc_tag(BF_CLUSTER_NODE_MAX, 64u, BF_RPC_MEM_TAG);
  if (NULL != paacPeers)
  {
    u32PeerCnt = bf_svc_sync_list_authed_peers(paacPeers, BF_CLUSTER_NODE_MAX);
    for (u32I = 0u; (u32I < u32PeerCnt) && (u32Out < u32Cap); u32I++)
    {
      bf__vpx_cand_st *pstC = NULL;
      bf__vpx_peer_cap_st *pstCap = NULL;
      if (('\0' == paacPeers[u32I][0]) || (DM_TRUE == vpx__is_local_dev(paacPeers[u32I])) ||
          (DM_TRUE == vpx__cand_exists(pastOut, u32Out, paacPeers[u32I])))
      {
        continue;
      }
      pstC = &pastOut[u32Out++];
      memset(pstC, 0, sizeof(*pstC));
      bf_str_copy(pstC->acDeviceID, sizeof(pstC->acDeviceID), paacPeers[u32I]);
      bf_str_copy(pstC->acName, sizeof(pstC->acName), paacPeers[u32I]);
      pstC->bOnline = DM_TRUE;
      pstC->bIsPrimary =
          (0 == strcmp(paacPeers[u32I], pstSt->acPrimaryDeviceID)) ? DM_TRUE : DM_FALSE;
      pstCap = vpx__cap_find(paacPeers[u32I], DM_FALSE);
      if (NULL != pstCap)
      {
        pstC->bProbed = pstCap->bProbed;
        pstC->bHasApiKey = pstCap->bHasApiKey;
        pstC->bLocalAsrReady = pstCap->bLocalAsrReady;
      }
      if (DM_TRUE == bTriggerProbe)
      {
        vpx__maybe_probe_peer_async(paacPeers[u32I], pstCfg->bEnabled);
      }
    }
    dm_free_tag(paacPeers);
  }
  return u32Out;
}

static const bf__vpx_cand_st *vpx__find_cand(dm_in const bf__vpx_cand_st *pastCands,
                                             dm_in uint32 u32Cnt, dm_in const char *pcDevID)
{
  uint32 u32I = 0u;
  if ((NULL == pcDevID) || ('\0' == pcDevID[0]))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(pastCands[u32I].acDeviceID, pcDevID))
    {
      return &pastCands[u32I];
    }
  }
  return NULL;
}

static bool_t vpx__cand_eligible(dm_in const bf_voice_asr_cfg_st *pstCfg,
                                 dm_in const bf__vpx_cand_st *pstC, dm_in bool_t bExplicitPref,
                                 dm_in bool_t bCloudKeyReq)
{
  bool_t bCloud = (0 == strcmp(pstCfg->acMode, "cloud")) ? DM_TRUE : DM_FALSE;

  if ((NULL == pstC) || (DM_FALSE == pstC->bOnline))
  {
    return DM_FALSE;
  }
  if (DM_TRUE == bCloud)
  {
    if ((DM_TRUE == bCloudKeyReq) && (DM_TRUE == pstC->bProbed) && (DM_FALSE == pstC->bHasApiKey))
    {
      return DM_FALSE;
    }
    return DM_TRUE;
  }
  /* mode == "local" */
  if (DM_TRUE == bExplicitPref)
  {
    return DM_TRUE;
  }
  if (DM_TRUE == pstC->bIsLocal)
  {
    return pstC->bLocalAsrReady;
  }
  if (DM_TRUE == pstC->bLocalAsrReady)
  {
    return DM_TRUE;
  }
  return ((DM_TRUE == pstC->bIsPrimary) && (DM_FALSE == pstC->bProbed)) ? DM_TRUE : DM_FALSE;
}

static void vpx__plan_add(dm_io bf__vpx_plan_st *pstPlan, dm_in const char *pcDevID,
                          dm_in bool_t bIsLocal)
{
  uint32 u32I = 0u;

  if ((NULL == pcDevID) || ('\0' == pcDevID[0]) || (pstPlan->u32Count >= BF_VPX_PLAN_MAX))
  {
    return;
  }
  for (u32I = 0u; u32I < pstPlan->u32Count; u32I++)
  {
    if (0 == strcmp(pstPlan->aacDevs[u32I], pcDevID))
    {
      return;
    }
  }
  bf_str_copy(pstPlan->aacDevs[pstPlan->u32Count], sizeof(pstPlan->aacDevs[0]), pcDevID);
  pstPlan->abIsLocal[pstPlan->u32Count] = bIsLocal;
  pstPlan->u32Count++;
}

static bool_t vpx__cloud_key_required(dm_in const bf_voice_asr_cfg_st *pstCfg,
                                      dm_in const bf__vpx_cand_st *pastCands, dm_in uint32 u32Cnt)
{
  uint32 u32I = 0u;

  if (0 != strcmp(pstCfg->acMode, "cloud"))
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == pstCfg->bHasApiKey) || (0 == strncmp(pstCfg->acEndpointUrl, "https://", 8u)))
  {
    return DM_TRUE;
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if ((DM_TRUE == pastCands[u32I].bOnline) && (DM_TRUE == pastCands[u32I].bHasApiKey))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void vpx__plan_add_sorted_peers(dm_io bf__vpx_plan_st *pstPlan,
                                       dm_in const bf_voice_asr_cfg_st *pstCfg,
                                       dm_in const bf__vpx_cand_st *pastCands, dm_in uint32 u32Cnt,
                                       dm_in bool_t bCloudKeyReq)
{
  uint32 au32Idx[BF_CLUSTER_NODE_MAX];
  uint32 u32N = 0u;
  uint32 u32I = 0u;
  uint32 u32J = 0u;

  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if ((DM_FALSE == pastCands[u32I].bIsLocal) &&
        (DM_TRUE == vpx__cand_eligible(pstCfg, &pastCands[u32I], DM_FALSE, bCloudKeyReq)))
    {
      au32Idx[u32N++] = u32I;
    }
  }
  for (u32I = 0u; u32I < u32N; u32I++)
  {
    for (u32J = u32I + 1u; u32J < u32N; u32J++)
    {
      if (strcmp(pastCands[au32Idx[u32J]].acDeviceID, pastCands[au32Idx[u32I]].acDeviceID) < 0)
      {
        uint32 u32Tmp = au32Idx[u32I];
        au32Idx[u32I] = au32Idx[u32J];
        au32Idx[u32J] = u32Tmp;
      }
    }
  }
  for (u32I = 0u; u32I < u32N; u32I++)
  {
    vpx__plan_add(pstPlan, pastCands[au32Idx[u32I]].acDeviceID, DM_FALSE);
  }
}

static void vpx__build_exec_plan(dm_in const bf_voice_asr_cfg_st *pstCfg,
                                 dm_in const bf_cluster_status_st *pstSt,
                                 dm_in const char *pcReqOverrideOpt,
                                 dm_in const bf__vpx_cand_st *pastCands, dm_in uint32 u32CandCnt,
                                 dm_out bf__vpx_plan_st *pstPlan)
{
  const char *pcPref = ((NULL != pcReqOverrideOpt) && ('\0' != pcReqOverrideOpt[0]))
                           ? pcReqOverrideOpt
                           : pstCfg->acProxyDeviceID;
  bool_t bPinned =
      (0 == strcmp(pstCfg->acProxyPolicy, BF_VOICE_POLICY_PINNED)) ? DM_TRUE : DM_FALSE;
  bool_t bCloudKeyReq = vpx__cloud_key_required(pstCfg, pastCands, u32CandCnt);
  const bf__vpx_cand_st *pstC = NULL;
  uint32 u32I = 0u;

  memset(pstPlan, 0, sizeof(*pstPlan));
  if ((DM_TRUE == bPinned) && ('\0' != pcPref[0]))
  {
    if (DM_TRUE == vpx__is_local_dev(pcPref))
    {
      vpx__plan_add(pstPlan, g_stLocalRpc.acLocalDeviceID, DM_TRUE);
      return;
    }
    pstC = vpx__find_cand(pastCands, u32CandCnt, pcPref);
    if ((NULL != pstC) && (DM_TRUE == pstC->bOnline))
    {
      vpx__plan_add(pstPlan, pstC->acDeviceID, pstC->bIsLocal);
    }
    else
    {
      bf_str_copy(pstPlan->acFailedDev, sizeof(pstPlan->acFailedDev), pcPref);
    }
    return;
  }

  /* 1. Preferred host (request override > cfg.proxy_device_id) */
  if ('\0' != pcPref[0])
  {
    const char *pcNorm =
        (DM_TRUE == vpx__is_local_dev(pcPref)) ? g_stLocalRpc.acLocalDeviceID : pcPref;
    pstC = vpx__find_cand(pastCands, u32CandCnt, pcNorm);
    if (DM_TRUE == vpx__cand_eligible(pstCfg, pstC, DM_TRUE, bCloudKeyReq))
    {
      vpx__plan_add(pstPlan, pstC->acDeviceID, pstC->bIsLocal);
    }
    else
    {
      bf_str_copy(pstPlan->acInitialFailoverFrom, sizeof(pstPlan->acInitialFailoverFrom), pcPref);
    }
  }

  /* 2. User-ordered fallback_device_ids */
  for (u32I = 0u; (u32I < pstCfg->u32FallbackCount) && (u32I < BF_VOICE_FALLBACK_MAX); u32I++)
  {
    const char *pcFb = pstCfg->aacFallbackDeviceIDs[u32I];
    const char *pcNorm = (DM_TRUE == vpx__is_local_dev(pcFb)) ? g_stLocalRpc.acLocalDeviceID : pcFb;
    pstC = vpx__find_cand(pastCands, u32CandCnt, pcNorm);
    if (DM_TRUE == vpx__cand_eligible(pstCfg, pstC, DM_TRUE, bCloudKeyReq))
    {
      vpx__plan_add(pstPlan, pstC->acDeviceID, pstC->bIsLocal);
    }
  }

  /* 3. Local host (if local ready or cloud with key) */
  pstC = vpx__find_cand(pastCands, u32CandCnt, g_stLocalRpc.acLocalDeviceID);
  if (DM_TRUE == vpx__cand_eligible(pstCfg, pstC, DM_FALSE, bCloudKeyReq))
  {
    vpx__plan_add(pstPlan, pstC->acDeviceID, DM_TRUE);
  }

  /* 4. Primary host */
  if (('\0' != pstSt->acPrimaryDeviceID[0]) &&
      (DM_FALSE == vpx__is_local_dev(pstSt->acPrimaryDeviceID)))
  {
    pstC = vpx__find_cand(pastCands, u32CandCnt, pstSt->acPrimaryDeviceID);
    if (DM_TRUE == vpx__cand_eligible(pstCfg, pstC, DM_FALSE, bCloudKeyReq))
    {
      vpx__plan_add(pstPlan, pstC->acDeviceID, DM_FALSE);
    }
    else if ('\0' == pstPlan->acInitialFailoverFrom[0])
    {
      bf_str_copy(pstPlan->acInitialFailoverFrom, sizeof(pstPlan->acInitialFailoverFrom),
                  pstSt->acPrimaryDeviceID);
    }
  }

  /* 5. Other online authenticated eligible peers (lexicographic) */
  vpx__plan_add_sorted_peers(pstPlan, pstCfg, pastCands, u32CandCnt, bCloudKeyReq);

  /* Standalone / Primary always falls back to local execution when no peer matched */
  if ((0u == pstPlan->u32Count) &&
      ((BF_CROLE_STANDALONE == pstSt->eRole) || (BF_CROLE_PRIMARY == pstSt->eRole)))
  {
    vpx__plan_add(
        pstPlan, ('\0' != g_stLocalRpc.acLocalDeviceID[0]) ? g_stLocalRpc.acLocalDeviceID : "local",
        DM_TRUE);
  }
  if (0u == pstPlan->u32Count)
  {
    bf_str_copy(pstPlan->acFailedDev, sizeof(pstPlan->acFailedDev),
                ('\0' != pcPref[0]) ? pcPref : pstSt->acPrimaryDeviceID);
  }
}

/* ======================== JSON 响应补齐（5720/5721/5722/5723） ======================== */

static void vpx__append_candidates_arr(dm_io bf_jbuf_st *pstB,
                                       dm_in const bf__vpx_cand_st *pastCands, dm_in uint32 u32Cnt)
{
  uint32 u32I = 0u;

  bf__jbuf_append(pstB, ",\"proxy_candidates\":[");
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (u32I > 0u)
    {
      bf__jbuf_append_n(pstB, ",", 1u);
    }
    bf__jbuf_append(pstB, "{");
    bf__jbuf_kv_str(pstB, DM_FALSE, "device_id", pastCands[u32I].acDeviceID);
    bf__jbuf_kv_str(pstB, DM_TRUE, "name", pastCands[u32I].acName);
    bf__jbuf_kv_bool(pstB, DM_TRUE, "online", pastCands[u32I].bOnline);
    bf__jbuf_kv_bool(pstB, DM_TRUE, "is_primary", pastCands[u32I].bIsPrimary);
    bf__jbuf_kv_bool(pstB, DM_TRUE, "is_local", pastCands[u32I].bIsLocal);
    bf__jbuf_kv_bool(pstB, DM_TRUE, "has_api_key", pastCands[u32I].bHasApiKey);
    bf__jbuf_kv_bool(pstB, DM_TRUE, "local_asr_ready", pastCands[u32I].bLocalAsrReady);
    bf__jbuf_append(pstB, "}");
  }
  bf__jbuf_append(pstB, "]");
}

void bf__rpc_proxy_voice_append_cfg_meta(dm_io bf_jbuf_st *pstB,
                                         dm_in const bf_voice_asr_cfg_st *pstCfg,
                                         dm_in bool_t bIsPeerReq)
{
  bf_cluster_status_st stSt;
  bf__vpx_cand_st *pastCands = NULL;
  bf__vpx_plan_st stPlan;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  bf__jbuf_kv_str(pstB, DM_TRUE, "proxy_device_id", pstCfg->acProxyDeviceID);
  bf__jbuf_kv_str(pstB, DM_TRUE, "proxy_policy",
                  ('\0' != pstCfg->acProxyPolicy[0]) ? pstCfg->acProxyPolicy
                                                     : BF_VOICE_POLICY_AUTO_FAILOVER);
  bf__jbuf_append(pstB, ",\"fallback_device_ids\":[");
  for (u32I = 0u; (u32I < pstCfg->u32FallbackCount) && (u32I < BF_VOICE_FALLBACK_MAX); u32I++)
  {
    if (u32I > 0u)
    {
      bf__jbuf_append_n(pstB, ",", 1u);
    }
    bf__jbuf_append_jstr(pstB, pstCfg->aacFallbackDeviceIDs[u32I]);
  }
  bf__jbuf_append(pstB, "]");

  if (DM_TRUE == bIsPeerReq)
  {
    bool_t bReady = DM_FALSE;
    int64 i64Chk = 0;
    bf_voice_asr_local_ready_get(&bReady, &i64Chk);
    bf__jbuf_kv_bool(pstB, DM_TRUE, "local_asr_ready", bReady);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "local_asr_checked_ms", i64Chk);
    return;
  }

  memset(&stSt, 0, sizeof(stSt));
  (void)bf_cluster_status_get(&stSt);
  pastCands = (bf__vpx_cand_st *)dm_calloc_tag(BF_CLUSTER_NODE_MAX, sizeof(bf__vpx_cand_st),
                                               BF_RPC_MEM_TAG);
  if (NULL != pastCands)
  {
    u32Cnt = vpx__collect_candidates(pstCfg, &stSt, DM_TRUE, pastCands, BF_CLUSTER_NODE_MAX);
    vpx__build_exec_plan(pstCfg, &stSt, NULL, pastCands, u32Cnt, &stPlan);
    bf__jbuf_kv_str(pstB, DM_TRUE, "active_proxy_device_id",
                    (stPlan.u32Count > 0u) ? stPlan.aacDevs[0] : "");
    vpx__append_candidates_arr(pstB, pastCands, u32Cnt);
    dm_free_tag(pastCands);
  }
  else
  {
    bf__jbuf_kv_str(pstB, DM_TRUE, "active_proxy_device_id", "");
    bf__jbuf_append(pstB, ",\"proxy_candidates\":[]");
  }
}

static void vpx__emit_offline_err(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                  dm_in const char *pcFailedDev,
                                  dm_in const bf__vpx_cand_st *pastCands, dm_in uint32 u32CandCnt,
                                  dm_in const char *pcMsg)
{
  bf_jbuf_st stB;

  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{\"ok\":false");
  bf__jbuf_kv_str(&stB, DM_TRUE, "failed_device_id", (NULL != pcFailedDev) ? pcFailedDev : "");
  vpx__append_candidates_arr(&stB, pastCands, u32CandCnt);
  bf__jbuf_append(&stB, ",\"error\":{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "code", (int64)BF_CLUSTER_E_DEVICE_OFFLINE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "name", "BF_CLUSTER_E_DEVICE_OFFLINE");
  bf__jbuf_kv_str(&stB, DM_TRUE, "message", (NULL != pcMsg) ? pcMsg : "voice proxy host offline");
  bf__jbuf_append(&stB, "}}");
  bf__rpc_emit_jbuf(pfDone, pvUser, BF_CLUSTER_E_DEVICE_OFFLINE, &stB);
}

static void vpx__emit_with_exec_meta(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                     dm_in int iRc, dm_in const char *pcRespJson,
                                     dm_in size_t uRespLen, dm_in const char *pcExecDev,
                                     dm_in bool_t bFailoverUsed, dm_in const char *pcFromDev)
{
  size_t uTrim = uRespLen;
  bf_jbuf_st stB;

  if ((NULL == pcRespJson) || (0u == uRespLen) || ('{' != pcRespJson[0]))
  {
    bf__rpc_emit_err(pfDone, pvUser, (DM_OK != iRc) ? iRc : DM_IO, "remote voice proxy failed");
    return;
  }
  while ((uTrim > 0u) && ((' ' == pcRespJson[uTrim - 1u]) || ('\n' == pcRespJson[uTrim - 1u]) ||
                          ('\r' == pcRespJson[uTrim - 1u]) || ('\t' == pcRespJson[uTrim - 1u])))
  {
    uTrim--;
  }
  if ((uTrim < 2u) || ('}' != pcRespJson[uTrim - 1u]))
  {
    bf__rpc_emit_done(pfDone, pvUser, iRc, pcRespJson, uRespLen);
    return;
  }
  bf__jbuf_init(&stB, uTrim + 192u);
  bf__jbuf_append_n(&stB, pcRespJson, uTrim - 1u);
  bf__jbuf_kv_str(&stB, (uTrim > 2u) ? DM_TRUE : DM_FALSE, "executed_on_device_id",
                  (NULL != pcExecDev) ? pcExecDev : "");
  bf__jbuf_kv_bool(&stB, DM_TRUE, "failover_used", bFailoverUsed);
  bf__jbuf_kv_str(&stB, DM_TRUE, "failover_from_device_id",
                  (DM_TRUE == bFailoverUsed && NULL != pcFromDev) ? pcFromDev : "");
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, iRc, &stB);
}

/* ======================== Vault 0x04 密文单向复制 ======================== */

static void vpx__on_replica_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                                 dm_io void *pvUser)
{
  (void)iRc;
  (void)pcRespJson;
  (void)uRespLen;
  (void)pvUser;
}

void bf__rpc_proxy_voice_replicate_vault(dm_in uint32 u32LinkID, dm_in uint8 u8Flags,
                                         dm_in const char *pcApiKeyOpt, dm_in bool_t bClearApiKey)
{
  char (*paacPeers)[64] = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstObj = NULL;
  char *pcSensJson = NULL;
  size_t uSensLen = 0u;

  if (0u == (u8Flags & (uint8)DM_FRAME_F_SENSITIVE))
  {
    return;
  }
  if ((DM_FALSE == bClearApiKey) && ((NULL == pcApiKeyOpt) || ('\0' == pcApiKeyOpt[0])))
  {
    return;
  }
  paacPeers = (char (*)[64])dm_calloc_tag(BF_CLUSTER_NODE_MAX, 64u, BF_RPC_MEM_TAG);
  if (NULL == paacPeers)
  {
    return;
  }
  u32Cnt = bf_svc_sync_list_authed_peers(paacPeers, BF_CLUSTER_NODE_MAX);
  if (0u == u32Cnt)
  {
    dm_free_tag(paacPeers);
    return;
  }
  pstDoc = dm_json_mut_new(DM_TRUE);
  pstObj = (NULL != pstDoc) ? dm_json_mut_obj(pstDoc) : NULL;
  if ((NULL == pstDoc) || (NULL == pstObj))
  {
    if (NULL != pstDoc)
    {
      dm_json_mut_free(pstDoc);
    }
    dm_free_tag(paacPeers);
    return;
  }
  dm_json_mut_set_root(pstDoc, pstObj);
  (void)dm_json_mut_obj_add_bool(pstDoc, pstObj, "_bf_vault_replica", DM_TRUE);
  if (DM_TRUE == bClearApiKey)
  {
    (void)dm_json_mut_obj_add_bool(pstDoc, pstObj, "clear_api_key", DM_TRUE);
  }
  else
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "api_key", pcApiKeyOpt);
  }
  pcSensJson = dm_json_write_sensitive(pstDoc, &uSensLen);
  dm_json_mut_free(pstDoc);
  if (NULL != pcSensJson)
  {
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      if (('\0' == paacPeers[u32I][0]) || (DM_TRUE == vpx__is_local_dev(paacPeers[u32I])))
      {
        continue;
      }
      (void)bf_svc_sync_rpc_call_peer_checked(paacPeers[u32I], u32LinkID,
                                              (uint8)DM_FRAME_F_SENSITIVE, pcSensJson, uSensLen,
                                              BF_VPX_REPLICA_TMO_MS, vpx__on_replica_done, NULL);
    }
    dm_json_free_sensitive(pcSensJson);
  }
  dm_free_tag(paacPeers);
}

/* ======================== 5722/5723 跨机代理与自动故障转移 ======================== */

static bool_t vpx__rc_should_failover(dm_in int iRc)
{
  return ((BF_CLUSTER_E_DEVICE_OFFLINE == iRc) || (DM_TIMEOUT == iRc) || (DM_NOT_FOUND == iRc) ||
          (DM_IO == iRc))
             ? DM_TRUE
             : DM_FALSE;
}

static void vpx__exec_ctx_free(dm_io bf__vpx_exec_ctx_st *pstC)
{
  if (NULL != pstC)
  {
    if (NULL != pstC->pcReqCopy)
    {
      dm_free_tag(pstC->pcReqCopy);
    }
    dm_free_tag(pstC);
  }
}

static void vpx__exec_try_next(dm_io bf__vpx_exec_ctx_st *pstC);

static void vpx__exec_on_attempt_done(dm_in int iRc, dm_in const char *pcRespJson,
                                      dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__vpx_exec_ctx_st *pstC = (bf__vpx_exec_ctx_st *)pvUser;
  const char *pcCurDev = NULL;
  int64 i64Elapsed = 0;
  int32 i32HttpStatus = 0;

  if (NULL == pstC)
  {
    return;
  }
  pcCurDev = pstC->stPlan.aacDevs[pstC->u32AttemptIdx];
  i64Elapsed = bf_now_mono_ms() - pstC->i64StartMonoMs;

  if (DM_OK == iRc)
  {
    bf__rpc_voice_dfx_note_done(i64Elapsed, pcCurDev, pstC->bFailoverUsed, pstC->acFailoverFrom);
    vpx__emit_with_exec_meta(pstC->pfDone, pstC->pvUser, DM_OK, pcRespJson, uRespLen, pcCurDev,
                             pstC->bFailoverUsed, pstC->acFailoverFrom);
    vpx__exec_ctx_free(pstC);
    return;
  }

  if ((DM_TRUE == vpx__rc_should_failover(iRc)) &&
      ((pstC->u32AttemptIdx + 1u) < pstC->u32MaxAttempts) &&
      (i64Elapsed < (int64)pstC->u32TotalBudgetMs))
  {
    const char *pcNextDev = pstC->stPlan.aacDevs[pstC->u32AttemptIdx + 1u];
    if ('\0' == pstC->acFailoverFrom[0])
    {
      bf_str_copy(pstC->acFailoverFrom, sizeof(pstC->acFailoverFrom), pcCurDev);
    }
    pstC->bFailoverUsed = DM_TRUE;
    pstC->u32AttemptIdx++;
    vpx__dfx_failover(iRc, pstC->acFailoverFrom, pcNextDev, pstC->u32AttemptIdx);
    vpx__exec_try_next(pstC);
    return;
  }

  if ((NULL != pcRespJson) && (uRespLen > 0u) && ('{' == pcRespJson[0]))
  {
    dm_json_doc_t *pstD = dm_json_read(pcRespJson, uRespLen, 16384u, NULL);
    if (NULL != pstD)
    {
      i32HttpStatus = (int32)dm_json_int(dm_json_doc_root(pstD), "/http_status", 0);
      dm_json_doc_free(pstD);
    }
  }
  bf__rpc_voice_dfx_note_fail(iRc, i32HttpStatus, i64Elapsed, pcCurDev, pstC->bFailoverUsed);
  vpx__emit_with_exec_meta(pstC->pfDone, pstC->pvUser, iRc, pcRespJson, uRespLen, pcCurDev,
                           pstC->bFailoverUsed, pstC->acFailoverFrom);
  vpx__exec_ctx_free(pstC);
}

static void vpx__exec_try_next(dm_io bf__vpx_exec_ctx_st *pstC)
{
  const char *pcDev = pstC->stPlan.aacDevs[pstC->u32AttemptIdx];
  bool_t bIsLocal = pstC->stPlan.abIsLocal[pstC->u32AttemptIdx];
  int64 i64Elapsed = bf_now_mono_ms() - pstC->i64StartMonoMs;
  uint32 u32RemMs = (i64Elapsed < (int64)pstC->u32TotalBudgetMs)
                        ? (pstC->u32TotalBudgetMs - (uint32)i64Elapsed)
                        : 1000u;
  int iRc = DM_OK;

  if (u32RemMs > 30000u)
  {
    u32RemMs = 30000u;
  }
  if (u32RemMs < 1000u)
  {
    u32RemMs = 1000u;
  }

  if (DM_TRUE == bIsLocal)
  {
    /* bf__rpc_voice_exec_local_raw 无论同步失败或异步完成均保证触发一次回调 */
    (void)bf__rpc_voice_exec_local_raw(pstC->u32LinkID, pstC->pcReqCopy, pstC->uReqLen,
                                       vpx__exec_on_attempt_done, pstC);
    return;
  }

  if ((BF_RPC_VOICE_ASR_TRANSCRIBE == pstC->u32LinkID) &&
      (pstC->uReqLen > BF_VOICE_PROXY_MAX_FRAME_REQ))
  {
    bf__rpc_voice_dfx_note_fail(DM_OVERFLOW, 0, i64Elapsed, pcDev, pstC->bFailoverUsed);
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, DM_OVERFLOW,
                     "remote voice proxy single-frame limit 960 KiB "
                     "(use <=16s segment or local host)");
    vpx__exec_ctx_free(pstC);
    return;
  }

  iRc = bf_svc_sync_rpc_call_peer_checked(pcDev, pstC->u32LinkID, 0u, pstC->pcReqCopy,
                                          pstC->uReqLen, u32RemMs, vpx__exec_on_attempt_done, pstC);
  if (DM_OK != iRc)
  {
    int iOutRc = ((DM_NOT_FOUND == iRc) ||
                  ((DM_INVALID == iRc) && (DM_FALSE == bf_svc_sync_has_authed_peer(pcDev))))
                     ? BF_CLUSTER_E_DEVICE_OFFLINE
                     : iRc;
    vpx__exec_on_attempt_done(iOutRc, NULL, 0u, pstC);
  }
}

static bool_t vpx__slice_contains(dm_in const char *pcHay, dm_in size_t uHayLen,
                                  dm_in const char *pcNeedle)
{
  size_t uNeedleLen = 0u;
  size_t uI = 0u;

  if ((NULL == pcHay) || (NULL == pcNeedle) || ('\0' == pcNeedle[0]))
  {
    return DM_FALSE;
  }
  uNeedleLen = strlen(pcNeedle);
  if ((0u == uNeedleLen) || (uHayLen < uNeedleLen))
  {
    return DM_FALSE;
  }
  while (uI <= (uHayLen - uNeedleLen))
  {
    const char *pcHit = (const char *)memchr(pcHay + uI, (int)(unsigned char)pcNeedle[0],
                                             (uHayLen - uNeedleLen - uI) + 1u);
    if (NULL == pcHit)
    {
      return DM_FALSE;
    }
    uI = (size_t)(pcHit - pcHay);
    if (0 == memcmp(pcHit, pcNeedle, uNeedleLen))
    {
      return DM_TRUE;
    }
    uI++;
  }
  return DM_FALSE;
}

static void vpx__enrich_cfg_resp_and_emit(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                          dm_in const char *pcRespJson, dm_in size_t uRespLen)
{
  size_t uTrim = uRespLen;
  bf_voice_asr_cfg_st stCfg;
  bf_cluster_status_st stSt;
  bf__vpx_cand_st *pastCands = NULL;
  bf__vpx_plan_st stPlan;
  uint32 u32Cnt = 0u;
  bf_jbuf_st stB;

  if ((NULL == pcRespJson) || (uRespLen < 2u) || ('{' != pcRespJson[0]))
  {
    bf__rpc_emit_done(pfDone, pvUser, DM_OK, (NULL != pcRespJson) ? pcRespJson : "{\"ok\":true}",
                      (NULL != pcRespJson) ? uRespLen : 11u);
    return;
  }
  while ((uTrim > 0u) && ((' ' == pcRespJson[uTrim - 1u]) || ('\n' == pcRespJson[uTrim - 1u]) ||
                          ('\r' == pcRespJson[uTrim - 1u]) || ('\t' == pcRespJson[uTrim - 1u])))
  {
    uTrim--;
  }
  if ((uTrim < 2u) || ('}' != pcRespJson[uTrim - 1u]) ||
      (DM_TRUE == vpx__slice_contains(pcRespJson, uTrim, "\"proxy_candidates\"")))
  {
    bf__rpc_emit_done(pfDone, pvUser, DM_OK, pcRespJson, uRespLen);
    return;
  }
  memset(&stCfg, 0, sizeof(stCfg));
  (void)bf_voice_asr_cfg_get(&stCfg);
  {
    dm_json_doc_t *pstD = dm_json_read(pcRespJson, uRespLen, 16384u, NULL);
    if (NULL != pstD)
    {
      const dm_json_val_t *pstR = dm_json_doc_root(pstD);
      stCfg.bEnabled = dm_json_bool(pstR, "/enabled", stCfg.bEnabled);
      bf_str_copy(stCfg.acMode, sizeof(stCfg.acMode), dm_json_str(pstR, "/mode", stCfg.acMode));
      bf_str_copy(stCfg.acProxyDeviceID, sizeof(stCfg.acProxyDeviceID),
                  dm_json_str(pstR, "/proxy_device_id", stCfg.acProxyDeviceID));
      bf_str_copy(stCfg.acProxyPolicy, sizeof(stCfg.acProxyPolicy),
                  dm_json_str(pstR, "/proxy_policy", stCfg.acProxyPolicy));
      dm_json_doc_free(pstD);
    }
  }
  memset(&stSt, 0, sizeof(stSt));
  (void)bf_cluster_status_get(&stSt);
  pastCands = (bf__vpx_cand_st *)dm_calloc_tag(BF_CLUSTER_NODE_MAX, sizeof(bf__vpx_cand_st),
                                               BF_RPC_MEM_TAG);
  bf__jbuf_init(&stB, uTrim + 512u);
  bf__jbuf_append_n(&stB, pcRespJson, uTrim - 1u);
  if (NULL != pastCands)
  {
    u32Cnt = vpx__collect_candidates(&stCfg, &stSt, DM_FALSE, pastCands, BF_CLUSTER_NODE_MAX);
    vpx__build_exec_plan(&stCfg, &stSt, NULL, pastCands, u32Cnt, &stPlan);
    bf__jbuf_kv_str(&stB, (uTrim > 2u) ? DM_TRUE : DM_FALSE, "active_proxy_device_id",
                    (stPlan.u32Count > 0u) ? stPlan.aacDevs[0] : "");
    vpx__append_candidates_arr(&stB, pastCands, u32Cnt);
    dm_free_tag(pastCands);
  }
  else
  {
    bf__jbuf_kv_str(&stB, (uTrim > 2u) ? DM_TRUE : DM_FALSE, "active_proxy_device_id", "");
    bf__jbuf_append(&stB, ",\"proxy_candidates\":[]");
  }
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
}

static void vpx__on_cfg_fwd_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                                 dm_io void *pvUser)
{
  bf__vpx_cfg_fwd_ctx_st *pstC = (bf__vpx_cfg_fwd_ctx_st *)pvUser;
  if (NULL == pstC)
  {
    return;
  }
  if (DM_TRUE == pstC->bInvalidateOnDone)
  {
    bf__rpc_proxy_voice_invalidate_cache();
  }
  if (DM_OK != iRc)
  {
    if ((NULL != pcRespJson) && (uRespLen > 0u) && ('{' == pcRespJson[0]))
    {
      bf__rpc_emit_done(pstC->pfDone, pstC->pvUser, iRc, pcRespJson, uRespLen);
    }
    else
    {
      bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, "remote voice config rpc failed");
    }
    dm_free_tag(pstC);
    return;
  }
  vpx__enrich_cfg_resp_and_emit(pstC->pfDone, pstC->pvUser, pcRespJson, uRespLen);
  dm_free_tag(pstC);
}

static bool_t vpx__handle_cfg_get_set(dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                                      dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                      dm_in const bf_voice_asr_cfg_st *pstCfg,
                                      dm_in const bf_cluster_status_st *pstSt,
                                      dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                      dm_out int *piRcOut)
{
  bool_t bPrimaryOnline = ((BF_CROLE_FOLLOWER_SYNCED == pstSt->eRole) &&
                           (DM_FALSE == vpx__is_local_dev(pstSt->acPrimaryDeviceID)) &&
                           (DM_TRUE == bf_svc_sync_has_authed_peer(pstSt->acPrimaryDeviceID)))
                              ? DM_TRUE
                              : DM_FALSE;

  if ((BF_RPC_VOICE_ASR_CONFIG_GET != u32LinkID) && (BF_RPC_VOICE_ASR_CONFIG_SET != u32LinkID))
  {
    return DM_FALSE;
  }
  if (BF_RPC_VOICE_ASR_CONFIG_GET == u32LinkID)
  {
    /* 已通过 M3 同步落盘的从机直接本地返回（含 active_proxy_device_id + proxy_candidates[]） */
    if ((pstCfg->i64UpdatedMs > 0) || (DM_FALSE == bPrimaryOnline))
    {
      return DM_FALSE;
    }
  }
  else
  {
    int iSensErr = DM_OK;
    const char *pcUse = ((NULL != pcReqJson) && (uReqLen > 0u)) ? pcReqJson : "{}";
    size_t uUseLen = ((NULL != pcReqJson) && (uReqLen > 0u)) ? uReqLen : 2u;
    dm_json_doc_t *pstSensDoc = NULL;

    if (0u == (u8Flags & (uint8)DM_FRAME_F_SENSITIVE))
    {
      bf__rpc_emit_err(pfDone, pvUser, BF_SEC_E_SENSITIVE_REQUIRED, "sensitive flag required");
      *piRcOut = BF_SEC_E_SENSITIVE_REQUIRED;
      return DM_TRUE;
    }
    if (DM_FALSE == bPrimaryOnline)
    {
      /* Primary 离线时允许本机落盘（S6 离线降级），由本地 dispatcher 接管 */
      return DM_FALSE;
    }
    pstSensDoc = dm_json_read_sensitive(pcUse, uUseLen, 16384u, &iSensErr);
    if (NULL == pstSensDoc)
    {
      int iCode = (DM_OK != iSensErr) ? iSensErr : DM_JSON_SYNTAX;
      bf__rpc_emit_err(pfDone, pvUser, iCode, "invalid json");
      *piRcOut = iCode;
      return DM_TRUE;
    }
    dm_json_doc_free(pstSensDoc);
  }

  {
    bf__vpx_cfg_fwd_ctx_st *pstC =
        (bf__vpx_cfg_fwd_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
    uint8 u8FwdFlags =
        (BF_RPC_VOICE_ASR_CONFIG_SET == u32LinkID) ? (uint8)DM_FRAME_F_SENSITIVE : 0u;
    int iRc = DM_OK;
    if (NULL == pstC)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      *piRcOut = DM_ALLOC;
      return DM_TRUE;
    }
    pstC->bInvalidateOnDone = (BF_RPC_VOICE_ASR_CONFIG_SET == u32LinkID) ? DM_TRUE : DM_FALSE;
    pstC->pfDone = pfDone;
    pstC->pvUser = pvUser;
    iRc = bf_svc_sync_rpc_call_peer_checked(
        pstSt->acPrimaryDeviceID, u32LinkID, u8FwdFlags, (NULL != pcReqJson) ? pcReqJson : "{}",
        (NULL != pcReqJson) ? uReqLen : 2u, 10000u, vpx__on_cfg_fwd_done, pstC);
    if (DM_OK != iRc)
    {
      dm_free_tag(pstC);
      bf__rpc_emit_err(pfDone, pvUser, iRc, "primary voice config unreachable");
    }
    *piRcOut = iRc;
    return DM_TRUE;
  }
}

static void vpx__extract_req_proxy_override(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                            dm_out char acOut[BF_CLUSTER_DEV_ID_CAP])
{
  dm_json_doc_t *pstDoc = NULL;
  const char *pcVal = NULL;

  acOut[0] = '\0';
  if ((NULL == pcReqJson) || (0u == uReqLen) ||
      (DM_FALSE == vpx__slice_contains(pcReqJson, uReqLen, "\"proxy_device_id\"")))
  {
    return;
  }
  pstDoc = dm_json_read(pcReqJson, uReqLen, 8u * 1024u * 1024u, NULL);
  if (NULL == pstDoc)
  {
    return;
  }
  pcVal = dm_json_str(dm_json_doc_root(pstDoc), "/proxy_device_id", NULL);
  if ((NULL != pcVal) && ('\0' != pcVal[0]))
  {
    bf_str_copy(acOut, BF_CLUSTER_DEV_ID_CAP, pcVal);
  }
  dm_json_doc_free(pstDoc);
}

bool_t bf__rpc_proxy_voice_try(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                               dm_in const char *pcReqJson, dm_in size_t uReqLen,
                               dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                               dm_out int *piRcOut)
{
  bf_cluster_status_st stSt;
  bf_voice_asr_cfg_st stCfg;
  bf__vpx_cand_st *pastCands = NULL;
  uint32 u32CandCnt = 0u;
  bf__vpx_plan_st stPlan;
  char acReqOverride[BF_CLUSTER_DEV_ID_CAP];
  bf__vpx_exec_ctx_st *pstExec = NULL;
  uint32 u32BudgetMs = 0u;

  *piRcOut = DM_OK;
  /* BF-867: 5724..5728 本地采集/管线 RPC 绝不代理转发 */
  if ((u32LinkID < BF_RPC_VOICE_ASR_CONFIG_GET) || (u32LinkID > BF_RPC_VOICE_ASR_TRANSCRIBE))
  {
    return DM_FALSE;
  }
  /* 防环铁律：DM_ROLE_PEER 始终本机执行，绝不二次转发 */
  if ((0u != (u32Role & DM_ROLE_PEER)) || (DM_OK != bf_cluster_status_get(&stSt)))
  {
    return DM_FALSE;
  }
  (void)bf_biz_voice_init(('\0' != g_stLocalRpc.acDataDir[0]) ? g_stLocalRpc.acDataDir : NULL);
  memset(&stCfg, 0, sizeof(stCfg));
  (void)bf_voice_asr_cfg_get(&stCfg);

  if ((BF_RPC_VOICE_ASR_TEST != u32LinkID) && (BF_RPC_VOICE_ASR_TRANSCRIBE != u32LinkID))
  {
    return vpx__handle_cfg_get_set(u8Flags, u32LinkID, pcReqJson, uReqLen, &stCfg, &stSt, pfDone,
                                   pvUser, piRcOut);
  }

  vpx__extract_req_proxy_override(pcReqJson, uReqLen, acReqOverride);
  pastCands = (bf__vpx_cand_st *)dm_calloc_tag(BF_CLUSTER_NODE_MAX, sizeof(bf__vpx_cand_st),
                                               BF_RPC_MEM_TAG);
  if (NULL == pastCands)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    *piRcOut = DM_ALLOC;
    return DM_TRUE;
  }
  u32CandCnt = vpx__collect_candidates(&stCfg, &stSt, DM_FALSE, pastCands, BF_CLUSTER_NODE_MAX);
  vpx__build_exec_plan(&stCfg, &stSt, acReqOverride, pastCands, u32CandCnt, &stPlan);

  if (0u == stPlan.u32Count)
  {
    bf__rpc_voice_dfx_note_fail(BF_CLUSTER_E_DEVICE_OFFLINE, 0, 0, stPlan.acFailedDev, DM_FALSE);
    vpx__emit_offline_err(pfDone, pvUser, stPlan.acFailedDev, pastCands, u32CandCnt,
                          "preferred or eligible voice proxy host offline");
    dm_free_tag(pastCands);
    *piRcOut = BF_CLUSTER_E_DEVICE_OFFLINE;
    return DM_TRUE;
  }
  dm_free_tag(pastCands);

  /* S1 零开销直通：仅本机单一候选且无初始 failover 时直接交回本机 dispatcher */
  if ((1u == stPlan.u32Count) && (DM_TRUE == stPlan.abIsLocal[0]) &&
      ('\0' == stPlan.acInitialFailoverFrom[0]))
  {
    return DM_FALSE;
  }

  pstExec = (bf__vpx_exec_ctx_st *)dm_calloc_tag(1u, sizeof(*pstExec), BF_RPC_MEM_TAG);
  if (NULL == pstExec)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    *piRcOut = DM_ALLOC;
    return DM_TRUE;
  }
  pstExec->u32LinkID = u32LinkID;
  pstExec->stPlan = stPlan;
  pstExec->u32MaxAttempts = (stPlan.u32Count > (BF_VPX_MAX_FAILOVER_HOPS + 1u))
                                ? (BF_VPX_MAX_FAILOVER_HOPS + 1u)
                                : stPlan.u32Count;
  u32BudgetMs = stCfg.u32TimeoutMs * 2u;
  if ((0u == u32BudgetMs) || (u32BudgetMs > BF_VPX_TOTAL_BUDGET_CAP_MS))
  {
    u32BudgetMs = BF_VPX_TOTAL_BUDGET_CAP_MS;
  }
  pstExec->u32TotalBudgetMs = u32BudgetMs;
  pstExec->i64StartMonoMs = bf_now_mono_ms();
  pstExec->pfDone = pfDone;
  pstExec->pvUser = pvUser;
  if ('\0' != stPlan.acInitialFailoverFrom[0])
  {
    bf_str_copy(pstExec->acFailoverFrom, sizeof(pstExec->acFailoverFrom),
                stPlan.acInitialFailoverFrom);
    pstExec->bFailoverUsed = DM_TRUE;
    vpx__dfx_failover(BF_CLUSTER_E_DEVICE_OFFLINE, pstExec->acFailoverFrom, stPlan.aacDevs[0], 1u);
  }
  {
    const char *pcSrc = ((NULL != pcReqJson) && (uReqLen > 0u)) ? pcReqJson : "{}";
    size_t uSrcLen = ((NULL != pcReqJson) && (uReqLen > 0u)) ? uReqLen : 2u;
    pstExec->pcReqCopy = (char *)dm_malloc_tag(uSrcLen + 1u, BF_RPC_MEM_TAG);
    if (NULL == pstExec->pcReqCopy)
    {
      vpx__exec_ctx_free(pstExec);
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      *piRcOut = DM_ALLOC;
      return DM_TRUE;
    }
    memcpy(pstExec->pcReqCopy, pcSrc, uSrcLen);
    pstExec->pcReqCopy[uSrcLen] = '\0';
    pstExec->uReqLen = uSrcLen;
  }

  vpx__exec_try_next(pstExec);
  *piRcOut = DM_OK;
  return DM_TRUE;
}
