/**
 ******************************************************************************
 * @file    bf_rpc_peer_browser.c
 * @brief   BF-756 / BF-666: Cross-node browser peer_id relay, pre-proxy
 *          ACL/lock/anti-loop checks, and mobile Track B frame-cap guard.
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.peer.browser"

#include "bf_rpc_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/tool/bf_biz_tool.h"
#include "svc/sync/bf_svc_sync.h"

#include <ctype.h>
#include <string.h>

#define BF_BR_MOBILE_MIN_INTERVAL_MS 200u /* <= 5fps */
#define BF_BR_MOBILE_FRAME_MAX_BYTES 65536u
#define BF_BR_MOBILE_FRAME_MAX_B64 87384u /* ceil(65536 / 3) * 4 */
#define BF_BR_MOBILE_RATE_SLOTS 16u
#define BF_BR_PEER_DEFAULT_TMO_MS 12000u

typedef struct bf__br_mob_rate_slot
{
  bool_t bUsed;
  int64 i64ProjID;
  uint64 u64LastFrameMonoMs;
} bf__br_mob_rate_slot_st;

static bf__br_mob_rate_slot_st g_astMobRates[BF_BR_MOBILE_RATE_SLOTS];

void bf__rpc_browser_mobile_reset(void)
{
  memset(g_astMobRates, 0, sizeof(g_astMobRates));
}

void bf__rpc_peer_browser_abort_all(void)
{
  bf__rpc_browser_mobile_reset();
}

static bool_t bf__br_is_screencast_op(dm_in const char *pcOp)
{
  if ((NULL == pcOp) || ('\0' == pcOp[0]))
    return DM_FALSE;
  return ((0 == strcmp(pcOp, "Page.startScreencast")) ||
          (0 == strcmp(pcOp, "Page.captureScreenshot")) || (0 == strcmp(pcOp, "screenshot")))
             ? DM_TRUE
             : DM_FALSE;
}

int bf__rpc_browser_mobile_guard(dm_in int64 i64ProjID, dm_in const char *pcOp,
                                 dm_in const char *pcUrlOpt, dm_in const dm_json_val_t *pstRoot,
                                 dm_in size_t uReqLen)
{
  bf_browser_lock_state_st stLock;
  int iRc = DM_OK;

  if (i64ProjID <= 0)
    return DM_INVALID;
  memset(&stLock, 0, sizeof(stLock));
  iRc = bf_biz_tool_browser_lock_get(i64ProjID, &stLock);
  if (DM_OK != iRc)
    return iRc;
  if (DM_TRUE == stLock.bAutofillLocked)
    return BF_TOOL_E_BROWSER_LOCKED;
  if (0u == stLock.u32TakeoverCount)
    return DM_PERM;
  if ((NULL != pcUrlOpt) && ('\0' != pcUrlOpt[0]))
  {
    iRc = bf_biz_tool_browser_acl_check(i64ProjID, pcUrlOpt);
    if (DM_OK != iRc)
      return iRc;
  }
  if (DM_TRUE == bf__br_is_screencast_op(pcOp))
  {
    uint64 u64Fps = dm_json_u64(pstRoot, "/params/max_fps", dm_json_u64(pstRoot, "/max_fps", 0u));
    uint64 u64Bytes =
        dm_json_u64(pstRoot, "/params/max_bytes", dm_json_u64(pstRoot, "/max_bytes", 0u));
    uint64 u64Now = (uint64)bf_now_mono_ms();
    uint32 u32I = 0u;
    bf__br_mob_rate_slot_st *pstSlot = NULL;

    if ((u64Fps > 5u) || (u64Bytes > BF_BR_MOBILE_FRAME_MAX_BYTES) ||
        (uReqLen > BF_BR_MOBILE_FRAME_MAX_BYTES))
      return DM_OVERFLOW;
    for (u32I = 0u; u32I < BF_BR_MOBILE_RATE_SLOTS; u32I++)
    {
      if ((DM_TRUE == g_astMobRates[u32I].bUsed) && (g_astMobRates[u32I].i64ProjID == i64ProjID))
      {
        pstSlot = &g_astMobRates[u32I];
        break;
      }
      if ((NULL == pstSlot) && (DM_FALSE == g_astMobRates[u32I].bUsed))
        pstSlot = &g_astMobRates[u32I];
    }
    if (NULL != pstSlot)
    {
      if ((DM_TRUE == pstSlot->bUsed) && (pstSlot->u64LastFrameMonoMs > 0u) &&
          (u64Now >= pstSlot->u64LastFrameMonoMs) &&
          ((u64Now - pstSlot->u64LastFrameMonoMs) < BF_BR_MOBILE_MIN_INTERVAL_MS))
        return DM_BUSY;
      pstSlot->bUsed = DM_TRUE;
      pstSlot->i64ProjID = i64ProjID;
      pstSlot->u64LastFrameMonoMs = u64Now;
    }
  }
  return DM_OK;
}

int bf__rpc_browser_mobile_reply_guard(dm_in bool_t bIsMobile, dm_in const dm_json_val_t *pstRoot,
                                       dm_in const char *pcResRaw, dm_in size_t uResLen)
{
  const char *pcData = NULL;

  if ((DM_FALSE == bIsMobile) || (NULL == pcResRaw))
    return DM_OK;
  if (uResLen > (BF_BR_MOBILE_FRAME_MAX_B64 + 1024u))
    return DM_OVERFLOW;
  if (NULL != pstRoot)
  {
    pcData = dm_json_str(pstRoot, "/result/data", dm_json_str(pstRoot, "/result/frame", NULL));
    if ((NULL != pcData) && (strlen(pcData) > BF_BR_MOBILE_FRAME_MAX_B64))
      return DM_OVERFLOW;
  }
  return DM_OK;
}

static int bf__br_check_peer_auth(dm_in int64 i64BotID, dm_in const char *pcPeerID)
{
  bf_bot_managed_dev_view_st astDevs[32];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  char acExecDev[BF_CLUSTER_DEV_ID_CAP];

  memset(astDevs, 0, sizeof(astDevs));
  memset(acExecDev, 0, sizeof(acExecDev));
  if (i64BotID > 0)
  {
    if (DM_OK != bf_cluster_bot_managed_devices_list(i64BotID, acExecDev, sizeof(acExecDev),
                                                     astDevs, ARRAY_SIZE(astDevs), &u32Cnt))
      return BF_CLUSTER_E_NOT_MANAGED;
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      if (0 != strcmp(astDevs[u32I].acDeviceID, pcPeerID))
        continue;
      if (astDevs[u32I].u32RoleTier < BF_ROLE_TIER_LAPTOP)
        return BF_CLUSTER_E_CAP_UNSUPPORTED;
      return ((DM_TRUE == astDevs[u32I].bIsExecDevice) ||
              (DM_TRUE == astDevs[u32I].bManagedEnabled))
                 ? DM_OK
                 : BF_CLUSTER_E_NOT_MANAGED;
    }
    return BF_CLUSTER_E_NOT_MANAGED;
  }
  if (DM_OK == bf_cluster_node_list(0, astDevs, ARRAY_SIZE(astDevs), &u32Cnt))
    for (u32I = 0u; u32I < u32Cnt; u32I++)
      if (0 == strcmp(astDevs[u32I].acDeviceID, pcPeerID))
        return (astDevs[u32I].u32RoleTier >= BF_ROLE_TIER_LAPTOP) ? DM_OK
                                                                  : BF_CLUSTER_E_CAP_UNSUPPORTED;
  return (DM_TRUE == bf_svc_sync_has_authed_peer(pcPeerID)) ? DM_OK : BF_CLUSTER_E_DEVICE_OFFLINE;
}

typedef struct bf__br_mob_fwd_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__br_mob_fwd_ctx_st;

static void bf__br_on_mob_fwd_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                                   dm_io void *pvUser)
{
  bf__br_mob_fwd_ctx_st *pstW = (bf__br_mob_fwd_ctx_st *)pvUser;
  bf_api_rpc_done_cb pfOrig = NULL;
  void *pvOrig = NULL;

  if (NULL == pstW)
    return;
  pfOrig = pstW->pfDone;
  pvOrig = pstW->pvUser;
  dm_free_tag(pstW);
  if ((DM_OK == iRc) && (NULL != pcJson))
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstDoc = dm_json_read(pcJson, uLen, 0u, &iErr);
    const dm_json_val_t *pstR = (NULL != pstDoc) ? dm_json_doc_root(pstDoc) : NULL;
    int iGuardRc = bf__rpc_browser_mobile_reply_guard(DM_TRUE, pstR, pcJson, uLen);
    if (NULL != pstDoc)
      dm_json_doc_free(pstDoc);
    if (DM_OK != iGuardRc)
    {
      bf__rpc_emit_err(pfOrig, pvOrig, DM_OVERFLOW, "mobile screencast frame exceeds 64KB cap");
      return;
    }
  }
  if (NULL != pfOrig)
    pfOrig(iRc, pcJson, uLen, pvOrig);
}

static size_t bf__br_skip_json_str(dm_in const char *pcS, dm_in size_t uEnd, dm_in size_t uPos)
{
  size_t uI = uPos + 1u;
  while (uI < uEnd)
  {
    if ('\\' == pcS[uI])
      uI += 2u;
    else if ('"' == pcS[uI])
      return uI + 1u;
    else
      uI++;
  }
  return uEnd;
}

static size_t bf__br_skip_json_val(dm_in const char *pcS, dm_in size_t uEnd, dm_in size_t uPos)
{
  size_t uI = uPos;
  int iDepth = 0;

  while ((uI < uEnd) && (0 != isspace((unsigned char)pcS[uI])))
    uI++;
  if (uI >= uEnd)
    return uEnd;
  if ('"' == pcS[uI])
    return bf__br_skip_json_str(pcS, uEnd, uI);
  if (('{' == pcS[uI]) || ('[' == pcS[uI]))
  {
    while (uI < uEnd)
    {
      if ('"' == pcS[uI])
      {
        uI = bf__br_skip_json_str(pcS, uEnd, uI);
        continue;
      }
      if (('{' == pcS[uI]) || ('[' == pcS[uI]))
        iDepth++;
      else if (('}' == pcS[uI]) || (']' == pcS[uI]))
      {
        iDepth--;
        if (0 == iDepth)
          return uI + 1u;
      }
      uI++;
    }
    return uEnd;
  }
  while ((uI < uEnd) && (',' != pcS[uI]) && ('}' != pcS[uI]) && (']' != pcS[uI]) &&
         (0 == isspace((unsigned char)pcS[uI])))
    uI++;
  return uI;
}

static bool_t bf__br_inject_hop1_json(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                      dm_in bool_t bMobileTakeover, dm_out bf_jbuf_st *pstOut)
{
  size_t uS = 0u;
  size_t uE = uReqLen;
  size_t uI = 0u;
  bool_t bHas = DM_FALSE;

  memset(pstOut, 0, sizeof(*pstOut));
  if (NULL == pcReqJson)
    return DM_FALSE;
  while ((uS < uE) && (0 != isspace((unsigned char)pcReqJson[uS])))
    uS++;
  while ((uE > uS) && (0 != isspace((unsigned char)pcReqJson[uE - 1u])))
    uE--;
  if (((uE - uS) < 2u) || ('{' != pcReqJson[uS]) || ('}' != pcReqJson[uE - 1u]))
    return DM_FALSE;
  bf__jbuf_init(pstOut, (uE - uS) + 64u);
  bf__jbuf_append(pstOut, "{");
  uI = uS + 1u;
  while (uI < (uE - 1u))
  {
    size_t uKeyS = 0u;
    size_t uKeyE = 0u;
    size_t uValS = 0u;
    size_t uValE = 0u;
    while ((uI < (uE - 1u)) &&
           ((0 != isspace((unsigned char)pcReqJson[uI])) || (',' == pcReqJson[uI])))
      uI++;
    if ((uI >= (uE - 1u)) || ('"' != pcReqJson[uI]))
      break;
    uKeyS = uI;
    uKeyE = bf__br_skip_json_str(pcReqJson, uE - 1u, uKeyS);
    uI = uKeyE;
    while ((uI < (uE - 1u)) && (0 != isspace((unsigned char)pcReqJson[uI])))
      uI++;
    if ((uI >= (uE - 1u)) || (':' != pcReqJson[uI]))
      return DM_FALSE;
    uValS = uI + 1u;
    uValE = bf__br_skip_json_val(pcReqJson, uE - 1u, uValS);
    uI = uValE;
    if (!(((11u == (uKeyE - uKeyS)) && (0 == memcmp(pcReqJson + uKeyS, "\"hop_count\"", 11u))) ||
          ((17u == (uKeyE - uKeyS)) &&
           (0 == memcmp(pcReqJson + uKeyS, "\"mobile_takeover\"", 17u)))))
    {
      if (DM_TRUE == bHas)
        bf__jbuf_append(pstOut, ",");
      bf__jbuf_append_n(pstOut, pcReqJson + uKeyS, uValE - uKeyS);
      bHas = DM_TRUE;
    }
  }
  bf__jbuf_append(pstOut, (DM_TRUE == bHas) ? ",\"hop_count\":1" : "\"hop_count\":1");
  if (DM_TRUE == bMobileTakeover)
    bf__jbuf_append(pstOut, ",\"mobile_takeover\":true");
  bf__jbuf_append(pstOut, "}");
  return (DM_FALSE == pstOut->bOom) ? DM_TRUE : DM_FALSE;
}

bool_t bf__rpc_try_proxy_browser(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                                 dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                 dm_in const dm_json_val_t *pstRoot,
                                 dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                 dm_out int *piRcOut)
{
  const char *pcPeer = dm_json_str(pstRoot, "/peer_id", "");
  uint32 u32Hop = (uint32)dm_json_u64(pstRoot, "/hop_count", 0u);
  int64 i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  int64 i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  const char *pcOp = (BF_RPC_TOOL_BROWSER_ACT == u32LinkID) ? dm_json_str(pstRoot, "/action", "")
                                                            : dm_json_str(pstRoot, "/method", "");
  const char *pcUrl = dm_json_str(pstRoot, "/url", dm_json_str(pstRoot, "/params/url", NULL));
  bool_t bRemote = ((NULL != pcPeer) && ('\0' != pcPeer[0]) && (0 != strcmp(pcPeer, "local")) &&
                    (0 != strcmp(pcPeer, g_stLocalRpc.acLocalDeviceID)))
                       ? DM_TRUE
                       : DM_FALSE;
  bool_t bIsMobile = (0u != (u32Role & DM_ROLE_MOBILE)) ? DM_TRUE : DM_FALSE;
  bf_jbuf_st stFwdJson;
  bf_rpc_fwd_opt_st stFwd;
  int iRc = DM_OK;

  memset(&stFwdJson, 0, sizeof(stFwdJson));
  *piRcOut = DM_OK;
  if (u32Hop > 1u)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "browser peer relay hop_count > 1 rejected");
    *piRcOut = DM_PERM;
    return DM_TRUE;
  }
  if (DM_FALSE == bRemote)
    return DM_FALSE;
  if ((u32Hop > 0u) || (0u != (u32Role & DM_ROLE_PEER)))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "browser peer relay anti-loop (hop_count > 0)");
    *piRcOut = DM_PERM;
    return DM_TRUE;
  }
  if (BF_RPC_TOOL_BROWSER_ACT == u32LinkID)
    iRc = bf__rpc_browser_act_validate(pcOp, pcUrl, pstRoot);
  else if (DM_FALSE == bf__rpc_browser_cdp_method_allowed(pcOp))
    iRc = DM_PERM;
  if (DM_OK == iRc)
  {
    if (DM_TRUE == bIsMobile)
      iRc = bf__rpc_browser_mobile_guard(i64ProjID, pcOp, pcUrl, pstRoot, uReqLen);
    else
    {
      iRc = bf_biz_tool_browser_check_ai_access(i64ProjID, BF_TOOL_BOP_CDP);
      if ((DM_OK == iRc) && (NULL != pcUrl) && ('\0' != pcUrl[0]))
        iRc = bf_biz_tool_browser_acl_check(i64ProjID, pcUrl);
    }
  }
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    *piRcOut = iRc;
    return DM_TRUE;
  }
  iRc = bf__br_check_peer_auth(i64BotID, pcPeer);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, "remote browser peer not authorized");
    *piRcOut = iRc;
    return DM_TRUE;
  }
  if (DM_FALSE == bf_svc_sync_has_authed_peer(pcPeer))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_CLUSTER_E_DEVICE_OFFLINE, "target browser peer offline");
    *piRcOut = BF_CLUSTER_E_DEVICE_OFFLINE;
    return DM_TRUE;
  }
  if (DM_FALSE == bf__br_inject_hop1_json(pcReqJson, uReqLen, bIsMobile, &stFwdJson))
  {
    bf__jbuf_fini(&stFwdJson);
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    *piRcOut = DM_ALLOC;
    return DM_TRUE;
  }
  memset(&stFwd, 0, sizeof(stFwd));
  stFwd.pcTargetDevOpt = pcPeer;
  stFwd.u32LinkID = u32LinkID;
  stFwd.pcReqJson = stFwdJson.pcBuf;
  stFwd.uReqLen = stFwdJson.uLen;
  stFwd.u32TimeoutMs =
      (uint32)dm_json_u64(pstRoot, "/timeout_ms", (uint64)BF_BR_PEER_DEFAULT_TMO_MS);
  stFwd.iOfflineErrOpt = BF_CLUSTER_E_DEVICE_OFFLINE;
  stFwd.pcOfflineMsgOpt = "target browser peer offline";
  if (DM_TRUE == bIsMobile)
  {
    bf__br_mob_fwd_ctx_st *pstWrap =
        (bf__br_mob_fwd_ctx_st *)dm_calloc_tag(1u, sizeof(*pstWrap), BF_RPC_MEM_TAG);
    if (NULL == pstWrap)
    {
      bf__jbuf_fini(&stFwdJson);
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      *piRcOut = DM_ALLOC;
      return DM_TRUE;
    }
    pstWrap->pfDone = pfDone;
    pstWrap->pvUser = pvUser;
    *piRcOut = bf__rpc_proxy_forward(&stFwd, bf__br_on_mob_fwd_done, pstWrap);
  }
  else
  {
    *piRcOut = bf__rpc_proxy_forward(&stFwd, pfDone, pvUser);
  }
  bf__jbuf_fini(&stFwdJson);
  return DM_TRUE;
}
