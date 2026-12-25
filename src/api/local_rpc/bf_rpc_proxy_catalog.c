/**
 ******************************************************************************
 * @file    bf_rpc_proxy_catalog.c
 * @brief   BF-658 Per-device model catalog Channel-2 proxy (7937 / 5377):
 *          - Supports device_id / exec_device_id routing via bf_svc_sync_rpc_call;
 *          - Anti-loop guard on DM_ROLE_PEER and _no_proxy=true;
 *          - Overlays Primary authoritative hidden_model_keys onto 7937 peer replies;
 *          - Graceful local fallback with target_offline/timed_out + 60s-RL DFX.
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.cat_proxy"

#include "bf_rpc_proxy_catalog.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_dfx_log.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm/mem.h>

#include <string.h>

#define BF_CAT_PROXY_TMO_MIN_MS 1500u
#define BF_CAT_PROXY_TMO_MAX_MS 8000u
#define BF_CAT_PROXY_TMO_DEF_MS 3500u

static bf_dfx_rl_bucket_st g_stCatProxyFbRlBkt;
static bf_dfx_rl_bucket_st g_stCatProxyHitRlBkt;

typedef struct bf__cat_proxy_ctx
{
  uint32 u32Role;
  uint8 u8Flags;
  uint32 u32LinkID;
  uint64 u64StartMonoMs;
  bool_t bFallbackOffline;
  bool_t bFallbackTimedOut;
  bool_t bForce;
  char acVendor[32];
  char acTargetDev[BF_CLUSTER_DEV_ID_CAP];
  char acLocalDev[BF_CLUSTER_DEV_ID_CAP];
  bf__rpc_catalog_local_fn pfFallbackLocal;
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__cat_proxy_ctx_st;

static bool_t s_bCatFbHasOpts = DM_FALSE;
static bool_t s_bCatFbForce = DM_FALSE;
static char s_acCatFbVendor[32];

void bf__rpc_cat_fallback_opts_set(dm_in bool_t bForce, dm_in const char *pcVendorOpt)
{
  s_bCatFbHasOpts = DM_TRUE;
  s_bCatFbForce = bForce;
  s_acCatFbVendor[0] = '\0';
  if ((NULL != pcVendorOpt) && ('\0' != pcVendorOpt[0]))
  {
    bf_str_copy(s_acCatFbVendor, sizeof(s_acCatFbVendor), pcVendorOpt);
  }
}

bool_t bf__rpc_cat_fallback_opts_take(dm_out bool_t *pbForceOut, dm_out char *pcVendorOut,
                                      dm_in size_t uCap)
{
  if (DM_FALSE == s_bCatFbHasOpts)
  {
    return DM_FALSE;
  }
  s_bCatFbHasOpts = DM_FALSE;
  if (NULL != pbForceOut)
  {
    *pbForceOut = s_bCatFbForce;
  }
  if ((NULL != pcVendorOut) && (uCap > 0u))
  {
    bf_str_copy(pcVendorOut, uCap, s_acCatFbVendor);
  }
  s_bCatFbForce = DM_FALSE;
  s_acCatFbVendor[0] = '\0';
  return DM_TRUE;
}

static void bf__cat_build_fwd_payload(dm_in bool_t bForce, dm_in const char *pcVendor,
                                      dm_out bf_jbuf_st *pstOut)
{
  bf__jbuf_init(pstOut, 96u);
  bf__jbuf_append(pstOut, "{\"_no_proxy\":true");
  if (DM_TRUE == bForce)
  {
    bf__jbuf_kv_bool(pstOut, DM_TRUE, "force", DM_TRUE);
  }
  if ((NULL != pcVendor) && ('\0' != pcVendor[0]))
  {
    bf__jbuf_kv_str(pstOut, DM_TRUE, "vendor", pcVendor);
  }
  bf__jbuf_append_n(pstOut, "}", 1u);
}

static void bf__cat_get_local_dev(dm_out char *pcOut, dm_in size_t uCap)
{
  bf_cluster_status_st stCl;

  pcOut[0] = '\0';
  memset(&stCl, 0, sizeof(stCl));
  if ((DM_OK == bf_cluster_status_get(&stCl)) && ('\0' != stCl.acLocalDeviceID[0]))
  {
    bf_str_copy(pcOut, uCap, stCl.acLocalDeviceID);
    return;
  }
  bf_str_copy(pcOut, uCap, g_stLocalRpc.acLocalDeviceID);
}

static size_t bf__cat_skip_ws(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos)
{
  while ((uPos < uLen) &&
         ((' ' == pcS[uPos]) || ('\t' == pcS[uPos]) || ('\r' == pcS[uPos]) || ('\n' == pcS[uPos])))
  {
    uPos++;
  }
  return uPos;
}

static bool_t bf__cat_scan_str(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uStart,
                               dm_out size_t *puEnd)
{
  size_t uP = uStart + 1u;

  if ((uStart >= uLen) || ('"' != pcS[uStart]))
  {
    return DM_FALSE;
  }
  while (uP < uLen)
  {
    if ('\\' == pcS[uP])
    {
      uP += 2u;
      continue;
    }
    if ('"' == pcS[uP])
    {
      *puEnd = uP + 1u;
      return DM_TRUE;
    }
    uP++;
  }
  return DM_FALSE;
}

static bool_t bf__cat_scan_val(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uStart,
                               dm_out size_t *puEnd)
{
  size_t uValStart = bf__cat_skip_ws(pcS, uLen, uStart);
  size_t uP = uValStart;
  uint32 u32Depth = 0u;

  if (uP >= uLen)
  {
    return DM_FALSE;
  }
  if ('"' == pcS[uP])
  {
    return bf__cat_scan_str(pcS, uLen, uP, puEnd);
  }
  if (('{' == pcS[uP]) || ('[' == pcS[uP]))
  {
    while (uP < uLen)
    {
      char c = pcS[uP];
      if ('"' == c)
      {
        if (DM_FALSE == bf__cat_scan_str(pcS, uLen, uP, &uP))
        {
          return DM_FALSE;
        }
        continue;
      }
      if (('{' == c) || ('[' == c))
      {
        u32Depth++;
      }
      else if (('}' == c) || (']' == c))
      {
        if (0u == u32Depth)
        {
          return DM_FALSE;
        }
        u32Depth--;
        if (0u == u32Depth)
        {
          *puEnd = uP + 1u;
          return DM_TRUE;
        }
      }
      uP++;
    }
    return DM_FALSE;
  }
  while ((uP < uLen) && (',' != pcS[uP]) && ('}' != pcS[uP]) && (']' != pcS[uP]) &&
         (' ' != pcS[uP]) && ('\t' != pcS[uP]) && ('\r' != pcS[uP]) && ('\n' != pcS[uP]))
  {
    uP++;
  }
  if (uP == uValStart)
  {
    return DM_FALSE;
  }
  *puEnd = uP;
  return DM_TRUE;
}

static bool_t bf__cat_key_eq(dm_in const char *pcKey, dm_in size_t uKeyLen, dm_in const char *pcLit)
{
  size_t uLitLen = strlen(pcLit);
  return ((uKeyLen == uLitLen) && (0 == memcmp(pcKey, pcLit, uLitLen))) ? DM_TRUE : DM_FALSE;
}

static bool_t bf__cat_has_nonempty_models(dm_in const char *pcJson, dm_in size_t uLen)
{
  static const char s_acPat[] = "\"models\":[{";
  const size_t uPatLen = sizeof(s_acPat) - 1u;
  size_t uI = 0u;

  if ((NULL == pcJson) || (uLen < uPatLen))
  {
    return DM_FALSE;
  }
  for (uI = 0u; (uI + uPatLen) <= uLen; uI++)
  {
    if (0 == memcmp(pcJson + uI, s_acPat, uPatLen))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf__cat_rewrite_envelope(dm_in const char *pcJson, dm_in size_t uLen,
                                       dm_in const char *pcDevID, dm_in const char *pcTargetDev,
                                       dm_in const char *pcSource, dm_in bool_t bTargetOffline,
                                       dm_in bool_t bTimedOut, dm_in bool_t bOverlayHidden,
                                       dm_io bf_jbuf_st *pstOut)
{
  size_t uP = bf__cat_skip_ws(pcJson, uLen, 0u);
  bool_t bNeedComma = DM_FALSE;

  if ((NULL == pcJson) || (uP >= uLen) || ('{' != pcJson[uP]))
  {
    return DM_FALSE;
  }
  uP = bf__cat_skip_ws(pcJson, uLen, uP + 1u);
  bf__jbuf_init(pstOut, uLen + 256u);
  bf__jbuf_append(pstOut, "{");

  while ((uP < uLen) && ('}' != pcJson[uP]))
  {
    size_t uKeyEnd = 0u;
    size_t uValStart = 0u;
    size_t uValEnd = 0u;
    const char *pcKey = NULL;
    size_t uKeyLen = 0u;
    bool_t bStrip = DM_FALSE;

    if (DM_FALSE == bf__cat_scan_str(pcJson, uLen, uP, &uKeyEnd))
    {
      bf__jbuf_fini(pstOut);
      return DM_FALSE;
    }
    pcKey = pcJson + uP + 1u;
    uKeyLen = (uKeyEnd - uP) - 2u;
    uP = bf__cat_skip_ws(pcJson, uLen, uKeyEnd);
    if ((uP >= uLen) || (':' != pcJson[uP]))
    {
      bf__jbuf_fini(pstOut);
      return DM_FALSE;
    }
    uValStart = bf__cat_skip_ws(pcJson, uLen, uP + 1u);
    if (DM_FALSE == bf__cat_scan_val(pcJson, uLen, uValStart, &uValEnd))
    {
      bf__jbuf_fini(pstOut);
      return DM_FALSE;
    }

    bStrip = ((DM_TRUE == bf__cat_key_eq(pcKey, uKeyLen, "device_id")) ||
              (DM_TRUE == bf__cat_key_eq(pcKey, uKeyLen, "target_device_id")) ||
              (DM_TRUE == bf__cat_key_eq(pcKey, uKeyLen, "catalog_source")) ||
              (DM_TRUE == bf__cat_key_eq(pcKey, uKeyLen, "target_offline")) ||
              (DM_TRUE == bf__cat_key_eq(pcKey, uKeyLen, "timed_out")) ||
              ((DM_TRUE == bOverlayHidden) &&
               (DM_TRUE == bf__cat_key_eq(pcKey, uKeyLen, "hidden_model_keys"))))
                 ? DM_TRUE
                 : DM_FALSE;
    if (DM_FALSE == bStrip)
    {
      if (DM_TRUE == bNeedComma)
      {
        bf__jbuf_append_n(pstOut, ",", 1u);
      }
      bf__jbuf_append_n(pstOut, pcJson + (uKeyEnd - uKeyLen - 2u), uKeyLen + 2u);
      bf__jbuf_append_n(pstOut, ":", 1u);
      bf__jbuf_append_n(pstOut, pcJson + uValStart, uValEnd - uValStart);
      bNeedComma = DM_TRUE;
    }
    uP = bf__cat_skip_ws(pcJson, uLen, uValEnd);
    if ((uP < uLen) && (',' == pcJson[uP]))
    {
      uP = bf__cat_skip_ws(pcJson, uLen, uP + 1u);
    }
  }

  if (DM_TRUE == bOverlayHidden)
  {
    bf__rpc_append_hidden_models_kv(pstOut, (DM_TRUE == bNeedComma) ? "," : "", "");
    bNeedComma = DM_TRUE;
  }
  bf__jbuf_kv_str(pstOut, bNeedComma, "device_id", (NULL != pcDevID) ? pcDevID : "");
  bf__jbuf_kv_str(pstOut, DM_TRUE, "target_device_id", (NULL != pcTargetDev) ? pcTargetDev : "");
  bf__jbuf_kv_str(pstOut, DM_TRUE, "catalog_source", (NULL != pcSource) ? pcSource : "local");
  bf__jbuf_kv_bool(pstOut, DM_TRUE, "target_offline", bTargetOffline);
  if (DM_TRUE == bTimedOut)
  {
    bf__jbuf_kv_bool(pstOut, DM_TRUE, "timed_out", DM_TRUE);
  }
  bf__jbuf_append_n(pstOut, "}", 1u);
  if ((DM_TRUE == pstOut->bOom) || (NULL == pstOut->pcBuf) || (0u == pstOut->uLen))
  {
    bf__jbuf_fini(pstOut);
    return DM_FALSE;
  }
  return DM_TRUE;
}

static void bf__cat_fallback_on_local_done(dm_in int iRc, dm_in const char *pcRespJson,
                                           dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__cat_proxy_ctx_st *pstC = (bf__cat_proxy_ctx_st *)pvUser;
  bf_jbuf_st stOut;

  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK == iRc) && (NULL != pcRespJson) && (uRespLen > 0u) &&
      (DM_TRUE == bf__cat_rewrite_envelope(
                      pcRespJson, uRespLen, pstC->acLocalDev, pstC->acTargetDev, "primary_fallback",
                      pstC->bFallbackOffline, pstC->bFallbackTimedOut, DM_FALSE, &stOut)))
  {
    bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stOut);
  }
  else
  {
    bf__rpc_emit_done(pstC->pfDone, pstC->pvUser, iRc, pcRespJson, uRespLen);
  }
  dm_free_tag(pstC);
}

static void bf__cat_run_fallback(dm_io bf__cat_proxy_ctx_st *pstC, dm_in int iErrRc,
                                 dm_in bool_t bOffline, dm_in bool_t bTimedOut)
{
  uint64 u64Now = (uint64)bf_now_mono_ms();
  int64 i64Elapsed = (u64Now >= pstC->u64StartMonoMs) ? (int64)(u64Now - pstC->u64StartMonoMs) : 0;

  pstC->bFallbackOffline = bOffline;
  pstC->bFallbackTimedOut = bTimedOut;
  BF_DFX_WARN_RL(
      &g_stCatProxyFbRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 1u,
      (&(bf_dfx_ctx_st){.pcOp = "CATALOG_PROXY_FALLBACK", .i32Rc = iErrRc, .i64Ms = i64Elapsed}),
      "link_id=%u target_dev=%s served_dev=%s offline=%u timed_out=%u", (unsigned)pstC->u32LinkID,
      pstC->acTargetDev, pstC->acLocalDev, (unsigned)bOffline, (unsigned)bTimedOut);
  if (NULL != pstC->pfFallbackLocal)
  {
    bf__rpc_cat_fallback_opts_set(pstC->bForce, pstC->acVendor);
    (void)pstC->pfFallbackLocal(pstC->u32Role, pstC->u8Flags, pstC->u32LinkID,
                                bf__cat_fallback_on_local_done, pstC);
    return;
  }
  bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, (DM_OK != iErrRc) ? iErrRc : DM_NOT_FOUND, NULL);
  dm_free_tag(pstC);
}

static void bf__cat_proxy_on_resp(dm_in int iRc, dm_in const char *pcRespJson,
                                  dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__cat_proxy_ctx_st *pstC = (bf__cat_proxy_ctx_st *)pvUser;
  bf_jbuf_st stOut;
  bool_t bOverlay = DM_FALSE;

  if (NULL == pstC)
  {
    return;
  }
  bOverlay = (BF_RPC_CATALOG_LIST == pstC->u32LinkID) ? DM_TRUE : DM_FALSE;
  if ((DM_OK == iRc) && (DM_TRUE == bf__cat_has_nonempty_models(pcRespJson, uRespLen)) &&
      (DM_TRUE == bf__cat_rewrite_envelope(pcRespJson, uRespLen, pstC->acTargetDev,
                                           pstC->acTargetDev, "peer_proxy", DM_FALSE, DM_FALSE,
                                           bOverlay, &stOut)))
  {
    uint64 u64Now = (uint64)bf_now_mono_ms();
    int64 i64Elapsed =
        (u64Now >= pstC->u64StartMonoMs) ? (int64)(u64Now - pstC->u64StartMonoMs) : 0;
    BF_DFX_INFO_RL(
        &g_stCatProxyHitRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u,
        (&(bf_dfx_ctx_st){.pcOp = "CATALOG_PROXY_HIT", .i32Rc = DM_OK, .i64Ms = i64Elapsed}),
        "link_id=%u target_dev=%s served_dev=%s offline=0", (unsigned)pstC->u32LinkID,
        pstC->acTargetDev, pstC->acTargetDev);
    bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stOut);
    dm_free_tag(pstC);
    return;
  }
  {
    bool_t bTimedOut = (DM_TIMEOUT == iRc) ? DM_TRUE : DM_FALSE;
    bool_t bOffline = (DM_FALSE == bTimedOut) ? DM_TRUE : DM_FALSE;
    bf__cat_run_fallback(pstC, (DM_OK != iRc) ? iRc : DM_NOT_FOUND, bOffline, bTimedOut);
  }
}

static uint32 bf__cat_proxy_clamp_tmo(dm_in const dm_json_val_t *pstRoot)
{
  uint64 u64Raw = dm_json_u64(pstRoot, "/timeout_ms", 0u);
  if (0u == u64Raw)
  {
    return BF_CAT_PROXY_TMO_DEF_MS;
  }
  if (u64Raw < (uint64)BF_CAT_PROXY_TMO_MIN_MS)
  {
    return BF_CAT_PROXY_TMO_MIN_MS;
  }
  if (u64Raw > (uint64)BF_CAT_PROXY_TMO_MAX_MS)
  {
    return BF_CAT_PROXY_TMO_MAX_MS;
  }
  return (uint32)u64Raw;
}

void bf__rpc_catalog_stamp_local_fields(dm_io bf_jbuf_st *pstB, dm_in bool_t bAnyLive)
{
  char acLocalDev[BF_CLUSTER_DEV_ID_CAP];

  bf__cat_get_local_dev(acLocalDev, sizeof(acLocalDev));
  bf__jbuf_kv_str(pstB, DM_TRUE, "device_id", acLocalDev);
  bf__jbuf_kv_str(pstB, DM_TRUE, "target_device_id", acLocalDev);
  bf__jbuf_kv_str(pstB, DM_TRUE, "catalog_source",
                  (DM_TRUE == bAnyLive) ? "local" : "static_fallback");
  bf__jbuf_kv_bool(pstB, DM_TRUE, "target_offline", DM_FALSE);
}

bool_t bf__rpc_try_proxy_catalog_for_device(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                            dm_in uint32 u32LinkID,
                                            dm_in const dm_json_val_t *pstRoot,
                                            dm_in bf__rpc_catalog_local_fn pfFallbackLocal,
                                            dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  const char *pcTarget = NULL;
  char acLocalDev[BF_CLUSTER_DEV_ID_CAP];
  bf__cat_proxy_ctx_st *pstC = NULL;
  uint32 u32TmoMs = 0u;
  int iRc = DM_OK;

  if ((NULL == pstRoot) || (0u != (u32Role & DM_ROLE_PEER)) ||
      (DM_TRUE == dm_json_bool(pstRoot, "/_no_proxy", DM_FALSE)))
  {
    return DM_FALSE;
  }
  pcTarget = dm_json_str(pstRoot, "/device_id", "");
  if ('\0' == pcTarget[0])
  {
    pcTarget = dm_json_str(pstRoot, "/exec_device_id", "");
  }
  bf__cat_get_local_dev(acLocalDev, sizeof(acLocalDev));
  if (('\0' == pcTarget[0]) || (0 == strcmp(pcTarget, "local")) ||
      (0 == strcmp(pcTarget, acLocalDev)))
  {
    return DM_FALSE;
  }

  pstC = (bf__cat_proxy_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    return DM_FALSE;
  }
  pstC->u32Role = u32Role;
  pstC->u8Flags = u8Flags;
  pstC->u32LinkID = u32LinkID;
  pstC->u64StartMonoMs = (uint64)bf_now_mono_ms();
  pstC->bForce = dm_json_bool(pstRoot, "/force", DM_FALSE);
  bf_str_copy(pstC->acVendor, sizeof(pstC->acVendor), dm_json_str(pstRoot, "/vendor", ""));
  bf_str_copy(pstC->acTargetDev, sizeof(pstC->acTargetDev), pcTarget);
  bf_str_copy(pstC->acLocalDev, sizeof(pstC->acLocalDev), acLocalDev);
  pstC->pfFallbackLocal = pfFallbackLocal;
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;

  if (DM_FALSE == bf_svc_sync_has_authed_peer(pcTarget))
  {
    bf__cat_run_fallback(pstC, DM_NOT_FOUND, DM_TRUE, DM_FALSE);
    return DM_TRUE;
  }
  u32TmoMs = bf__cat_proxy_clamp_tmo(pstRoot);
  {
    bf_jbuf_st stFwd;
    bf__cat_build_fwd_payload(pstC->bForce, pstC->acVendor, &stFwd);
    iRc = bf_svc_sync_rpc_call_peer_checked(
        pcTarget, u32LinkID, 0u, (NULL != stFwd.pcBuf) ? stFwd.pcBuf : "{\"_no_proxy\":true}",
        (NULL != stFwd.pcBuf) ? stFwd.uLen : 18u, u32TmoMs, bf__cat_proxy_on_resp, pstC);
    bf__jbuf_fini(&stFwd);
  }
  if (DM_OK != iRc)
  {
    bf__cat_run_fallback(pstC, iRc, (DM_TIMEOUT == iRc) ? DM_FALSE : DM_TRUE,
                         (DM_TIMEOUT == iRc) ? DM_TRUE : DM_FALSE);
  }
  return DM_TRUE;
}
