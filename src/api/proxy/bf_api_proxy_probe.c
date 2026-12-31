/**
 ******************************************************************************
 * @file    bf_api_proxy_probe.c
 * @brief   BF-526 proxy.upstream.test (6919) 真实异步上游测活与 bf_proxy_rpc_dispatch_async。
 *          对 6913..6918 委托调用既有 bf_proxy_rpc_dispatch（BF-ARCH-16 0 孤儿）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.proxy.probe"

#include "bf_api_proxy_priv.h"
#include "bf_mem_tags.h"
#include "svc/sched/bf_svc_sched.h"

#include <stdio.h>
#include <string.h>

#define BF_PROXY_PROBE_TIMEOUT_MS 8000u
#define BF_PROXY_PROBE_MAX 16u

typedef struct proxy_probe_ctx
{
  bf_proxy_url_parts_st stUrl;
  char acVendor[32];
  char acProtocol[32];
  char acTemplateID[64];
  char acProbePath[128];
  bf_proxy_auth_mode_et eAuthMode;
  char acSecret[BF_PROXY_SECRET_MAX];
  int64 i64StartMonoMs;
  uint64 u64DeadlineMonoMs;
  bf_proxy_tls_conn_st *pstConn;
  bool_t bDone;
  bf_jbuf_st stRx;
  bf_proxy_test_res_st stRes;
  bf_proxy_probe_done_cb pfDone;
  void *pvUser;
} proxy_probe_ctx_st;

static proxy_probe_ctx_st *g_apstProbes[BF_PROXY_PROBE_MAX];
static bf_sched_deadline_st g_stProbeDl;

static void probe__dl_rearm(void)
{
  uint32 u32I = 0u;
  bool_t bHasWork = DM_FALSE;
  uint64 u64MinDl = 0u;

  for (u32I = 0u; u32I < BF_PROXY_PROBE_MAX; u32I++)
  {
    const proxy_probe_ctx_st *pstP = g_apstProbes[u32I];
    if ((NULL == pstP) || (DM_TRUE == pstP->bDone) || (0u == pstP->u64DeadlineMonoMs))
    {
      continue;
    }
    if ((DM_FALSE == bHasWork) || ((int64)(pstP->u64DeadlineMonoMs - u64MinDl) < 0))
    {
      u64MinDl = pstP->u64DeadlineMonoMs;
      bHasWork = DM_TRUE;
    }
  }
  bf_sched_deadline_rearm(&g_stProbeDl, bHasWork, u64MinDl);
}

static void probe__detach(dm_in const proxy_probe_ctx_st *pstP)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_PROXY_PROBE_MAX; u32I++)
  {
    if (g_apstProbes[u32I] == pstP)
    {
      g_apstProbes[u32I] = NULL;
      break;
    }
  }
  probe__dl_rearm();
}

static void probe__finish(dm_io proxy_probe_ctx_st *pstP)
{
  bf_proxy_probe_done_cb pfDone = pstP->pfDone;
  void *pvUser = pstP->pvUser;
  bf_proxy_test_res_st stRes;
  int64 i64Elapsed = bf_now_mono_ms() - pstP->i64StartMonoMs;

  if (DM_TRUE == pstP->bDone)
  {
    return;
  }
  pstP->bDone = DM_TRUE;
  pstP->u64DeadlineMonoMs = 0u;
  pstP->pfDone = NULL;
  pstP->stRes.u32LatencyMs = (i64Elapsed > 0) ? (uint32)i64Elapsed : 0u;
  stRes = pstP->stRes;
  probe__detach(pstP);

  if (NULL != pstP->pstConn)
  {
    bf_proxy_tls_conn_st *pstC = pstP->pstConn;
    pstP->pstConn = NULL;
    bf_proxy_tls_close(pstC);
  }
  if (NULL != pfDone)
  {
    pfDone(DM_OK, &stRes, pvUser);
  }
  dm_crypto_zero(pstP->acSecret, sizeof(pstP->acSecret));
  bf_jbuf_fini(&pstP->stRx);
  dm_free_tag(pstP);
}

static void probe__on_dl_due(dm_io void *pvUser)
{
  proxy_probe_ctx_st *apstDue[BF_PROXY_PROBE_MAX];
  uint32 u32Due = 0u;
  uint32 u32I = 0u;
  uint64 u64Now = (uint64)bf_now_mono_ms();

  (void)pvUser;
  for (u32I = 0u; u32I < BF_PROXY_PROBE_MAX; u32I++)
  {
    proxy_probe_ctx_st *pstP = g_apstProbes[u32I];
    if ((NULL == pstP) || (DM_TRUE == pstP->bDone) || (0u == pstP->u64DeadlineMonoMs))
    {
      continue;
    }
    if ((int64)(u64Now - pstP->u64DeadlineMonoMs) >= 0)
    {
      pstP->u64DeadlineMonoMs = 0u;
      apstDue[u32Due++] = pstP;
    }
  }
  for (u32I = 0u; u32I < u32Due; u32I++)
  {
    proxy_probe_ctx_st *pstP = apstDue[u32I];
    if (DM_FALSE == pstP->bDone)
    {
      pstP->stRes.bReachable = DM_FALSE;
      bf_str_copy(pstP->stRes.acError, sizeof(pstP->stRes.acError), "upstream test timeout");
      probe__finish(pstP);
    }
  }
  probe__dl_rearm();
}

void bf__proxy_probe_fini(void)
{
  uint32 u32I = 0u;

  bf_sched_deadline_fini(&g_stProbeDl);
  for (u32I = 0u; u32I < BF_PROXY_PROBE_MAX; u32I++)
  {
    proxy_probe_ctx_st *pstP = g_apstProbes[u32I];
    if (NULL != pstP)
    {
      pstP->stRes.bReachable = DM_FALSE;
      bf_str_copy(pstP->stRes.acError, sizeof(pstP->stRes.acError), "proxy shutting down");
      probe__finish(pstP);
    }
  }
}

static void probe__on_ready(dm_io bf_proxy_tls_conn_st *pstConn, dm_in int iRc,
                            dm_in const char *pcResolvedIp, dm_in const char *pcTlsVer,
                            dm_in const char *pcErrMsg, dm_io void *pvUser)
{
  proxy_probe_ctx_st *pstP = (proxy_probe_ctx_st *)pvUser;
  char acPath[BF_PROXY_PATH_MAX + 32u];
  bf_jbuf_st stWire;

  if ((NULL == pstP) || (DM_TRUE == pstP->bDone) || (pstConn != pstP->pstConn))
  {
    return;
  }
  bf_str_copy(pstP->stRes.acResolvedIp, sizeof(pstP->stRes.acResolvedIp), pcResolvedIp);
  bf_str_copy(pstP->stRes.acTlsVersion, sizeof(pstP->stRes.acTlsVersion), pcTlsVer);
  if (DM_OK != iRc)
  {
    pstP->pstConn = NULL;
    pstP->stRes.bReachable = DM_FALSE;
    bf_str_copy(pstP->stRes.acError, sizeof(pstP->stRes.acError),
                (NULL != pcErrMsg) ? pcErrMsg : "connect failed");
    probe__finish(pstP);
    return;
  }

  {
    const char *pcProbe = bf__proxy_default_probe_path(pstP->acProtocol, pstP->acVendor,
                                                       pstP->acTemplateID, pstP->acProbePath);
    bf_proxy_upstream_st stFakeUp;
    bf_proxy_fwd_hdrs_st stFwd;
    bf_proxy_wire_extra_st stEx;

    memset(&stFakeUp, 0, sizeof(stFakeUp));
    memset(&stFwd, 0, sizeof(stFwd));
    bf_str_copy(stFakeUp.acVendor, sizeof(stFakeUp.acVendor), pstP->acVendor);
    bf_str_copy(stFakeUp.acProtocol, sizeof(stFakeUp.acProtocol), pstP->acProtocol);
    bf_str_copy(stFakeUp.acTemplateID, sizeof(stFakeUp.acTemplateID), pstP->acTemplateID);
    bf_str_copy(stFakeUp.acBaseUrl, sizeof(stFakeUp.acBaseUrl), pstP->stUrl.acBasePath);
    if (DM_TRUE == bf__proxy_vendor_alias_matches("openrouter", pstP->acVendor, pstP->acTemplateID))
    {
      bf_str_copy(stFwd.acXTitle, sizeof(stFwd.acXTitle), "BotFlow");
    }
    stEx.pstFwd = &stFwd;
    stEx.bIsAnthropicCompat = bf__proxy_is_anthropic_compat(&stFakeUp);

    if (DM_OK !=
        bf__proxy_join_upstream_path(pstP->stUrl.acBasePath, pcProbe, NULL, acPath, sizeof(acPath)))
    {
      pstP->stRes.bReachable = DM_FALSE;
      pstP->stRes.bAuthOk = DM_FALSE;
      bf_str_copy(pstP->stRes.acError, sizeof(pstP->stRes.acError), "build path failed");
      probe__finish(pstP);
      return;
    }
    (void)bf_jbuf_init(&stWire, 0u, DM_MEM_TAG_SCENARIO);
    if (DM_OK != bf__proxy_build_up_wire_req_ex("GET", acPath, &pstP->stUrl, DM_FALSE,
                                                "application/json", pstP->eAuthMode, pstP->acSecret,
                                                "", 0u, &stEx, &stWire))
    {
      bf_jbuf_fini(&stWire);
      pstP->stRes.bReachable = DM_FALSE;
      pstP->stRes.bAuthOk = DM_FALSE;
      bf_str_copy(pstP->stRes.acError, sizeof(pstP->stRes.acError), "build request failed");
      probe__finish(pstP);
      return;
    }
  }
  iRc = bf_proxy_tls_write(pstConn, stWire.pcBuf, stWire.uLen, DM_TRUE);
  dm_crypto_zero(stWire.pcBuf, stWire.uLen);
  bf_jbuf_fini(&stWire);
  dm_crypto_zero(pstP->acSecret, sizeof(pstP->acSecret));
  if ((DM_OK != iRc) && (DM_FALSE == pstP->bDone))
  {
    pstP->stRes.bReachable = DM_FALSE;
    bf_str_copy(pstP->stRes.acError, sizeof(pstP->stRes.acError), "write probe failed");
    probe__finish(pstP);
  }
}

static void probe__on_data(dm_io bf_proxy_tls_conn_st *pstConn, dm_in const char *pcData,
                           dm_in size_t uLen, dm_io void *pvUser)
{
  proxy_probe_ctx_st *pstP = (proxy_probe_ctx_st *)pvUser;
  const char *pcEol = NULL;
  bf_proxy_http_resp_hdr_st stHdr;

  if ((NULL == pstP) || (DM_TRUE == pstP->bDone) || (pstConn != pstP->pstConn))
  {
    return;
  }
  if (pstP->stRx.uLen < 4096u)
  {
    (void)bf_jbuf_append_n(&pstP->stRx, pcData, uLen);
  }
  pcEol = (NULL != pstP->stRx.pcBuf) ? strstr(pstP->stRx.pcBuf, "\r\n") : NULL;
  if (NULL == pcEol)
  {
    return;
  }
  if (DM_TRUE == bf__proxy_parse_up_headers(pstP->stRx.pcBuf, pstP->stRx.uLen, &stHdr))
  {
    bf__proxy_classify_probe_status(stHdr.iStatus, &pstP->stRes);
    probe__finish(pstP);
  }
}

static void probe__on_close(dm_io bf_proxy_tls_conn_st *pstConn, dm_in int iRc, dm_io void *pvUser)
{
  proxy_probe_ctx_st *pstP = (proxy_probe_ctx_st *)pvUser;
  (void)iRc;
  if ((NULL == pstP) || (DM_TRUE == pstP->bDone) || (pstConn != pstP->pstConn))
  {
    return;
  }
  pstP->pstConn = NULL;
  pstP->stRes.bReachable = DM_FALSE;
  bf_str_copy(pstP->stRes.acError, sizeof(pstP->stRes.acError), "upstream closed early");
  probe__finish(pstP);
}

int bf__proxy_probe_upstream_async_ex(dm_in const bf_proxy_url_parts_st *pstUrl,
                                      dm_in const char *pcVendor, dm_in const char *pcProtocol,
                                      dm_in const char *pcTemplateID, dm_in const char *pcProbePath,
                                      dm_in bf_proxy_auth_mode_et eAuthMode,
                                      dm_in const char *pcSecret, dm_in bool_t bAllowSelfSigned,
                                      dm_in bf_proxy_probe_done_cb pfDone, dm_io void *pvUser)
{
  proxy_probe_ctx_st *pstP = NULL;
  uint32 u32Slot = BF_PROXY_PROBE_MAX;
  uint32 u32I = 0u;

  if ((NULL == pstUrl) || (NULL == pfDone))
  {
    return DM_INVALID;
  }
  for (u32I = 0u; u32I < BF_PROXY_PROBE_MAX; u32I++)
  {
    if (NULL == g_apstProbes[u32I])
    {
      u32Slot = u32I;
      break;
    }
  }
  if (BF_PROXY_PROBE_MAX == u32Slot)
  {
    return DM_BUSY;
  }
  pstP = (proxy_probe_ctx_st *)dm_calloc_tag(1u, sizeof(*pstP), DM_MEM_TAG_SCENARIO);
  if (NULL == pstP)
  {
    return DM_ALLOC;
  }
  pstP->stUrl = *pstUrl;
  bf_str_copy(pstP->acVendor, sizeof(pstP->acVendor), pcVendor);
  bf_str_copy(pstP->acProtocol, sizeof(pstP->acProtocol), (NULL != pcProtocol) ? pcProtocol : "");
  bf_str_copy(pstP->acTemplateID, sizeof(pstP->acTemplateID),
              (NULL != pcTemplateID) ? pcTemplateID : "");
  bf_str_copy(pstP->acProbePath, sizeof(pstP->acProbePath),
              (NULL != pcProbePath) ? pcProbePath : "");
  pstP->eAuthMode = eAuthMode;
  bf_str_copy(pstP->acSecret, sizeof(pstP->acSecret), pcSecret);
  pstP->i64StartMonoMs = bf_now_mono_ms();
  pstP->pfDone = pfDone;
  pstP->pvUser = pvUser;
  (void)bf_jbuf_init(&pstP->stRx, 0u, DM_MEM_TAG_SCENARIO);

  if ((NULL == g_stProbeDl.pfOnDue) || (DM_TRUE == g_stProbeDl.bStopping))
  {
    bf_sched_deadline_init(&g_stProbeDl, probe__on_dl_due, NULL);
  }
  g_apstProbes[u32Slot] = pstP;
  pstP->u64DeadlineMonoMs = (uint64)bf_now_mono_ms() + (uint64)BF_PROXY_PROBE_TIMEOUT_MS;
  probe__dl_rearm();

  pstP->pstConn = bf_proxy_tls_dial(pstUrl, bAllowSelfSigned, probe__on_ready, probe__on_data,
                                    probe__on_close, pstP);
  if (NULL == pstP->pstConn)
  {
    pstP->stRes.bReachable = DM_FALSE;
    pstP->stRes.bAuthOk = DM_FALSE;
    bf_str_copy(pstP->stRes.acError, sizeof(pstP->stRes.acError), "dial start failed");
    probe__finish(pstP);
  }
  return DM_OK;
}

int bf__proxy_probe_upstream_async(dm_in const bf_proxy_url_parts_st *pstUrl,
                                   dm_in const char *pcVendor,
                                   dm_in bf_proxy_auth_mode_et eAuthMode,
                                   dm_in const char *pcSecret, dm_in bool_t bAllowSelfSigned,
                                   dm_in bf_proxy_probe_done_cb pfDone, dm_io void *pvUser)
{
  return bf__proxy_probe_upstream_async_ex(pstUrl, pcVendor, NULL, NULL, NULL, eAuthMode, pcSecret,
                                           bAllowSelfSigned, pfDone, pvUser);
}

/* ==================== Async RPC Dispatcher (6913..6919) ==================== */

typedef struct proxy_rpc_test_wrap
{
  bf_proxy_rpc_done_cb pfDone;
  void *pvDoneUser;
} proxy_rpc_test_wrap_st;

static void proxy__on_rpc_probe_done(dm_in int iRc, dm_in const bf_proxy_test_res_st *pstRes,
                                     dm_io void *pvUser)
{
  proxy_rpc_test_wrap_st *pstW = (proxy_rpc_test_wrap_st *)pvUser;
  bf_jbuf_st stB;

  if (NULL == pstW)
  {
    return;
  }
  (void)bf_jbuf_init(&stB, 0u, DM_MEM_TAG_SCENARIO);
  if (NULL != pstRes)
  {
    bool_t bOk =
        ((DM_TRUE == pstRes->bReachable) && (DM_TRUE == pstRes->bAuthOk)) ? DM_TRUE : DM_FALSE;
    if ((DM_OK == bf_jbuf_append_s(&stB, (DM_TRUE == bOk) ? "{\"ok\":true,\"reachable\":"
                                                          : "{\"ok\":false,\"reachable\":")) &&
        (DM_OK == bf_jbuf_append_s(&stB, (DM_TRUE == pstRes->bReachable) ? "true" : "false")) &&
        (DM_OK == bf_jbuf_append_s(&stB, ",\"auth_ok\":")) &&
        (DM_OK == bf_jbuf_append_s(&stB, (DM_TRUE == pstRes->bAuthOk) ? "true" : "false")) &&
        (DM_OK == bf_jbuf_append_s(&stB, ",\"http_status\":")) &&
        (DM_OK == bf_jbuf_append_i64(&stB, (int64)pstRes->i32HttpStatus)) &&
        (DM_OK == bf_jbuf_append_s(&stB, ",\"latency_ms\":")) &&
        (DM_OK == bf_jbuf_append_i64(&stB, (int64)pstRes->u32LatencyMs)) &&
        (DM_OK == bf_jbuf_append_s(&stB, ",\"resolved_ip\":")) &&
        (DM_OK ==
         bf__jbuf_append_json_n(&stB, pstRes->acResolvedIp, strlen(pstRes->acResolvedIp))) &&
        (DM_OK == bf_jbuf_append_s(&stB, ",\"tls_version\":")) &&
        (DM_OK ==
         bf__jbuf_append_json_n(&stB, pstRes->acTlsVersion, strlen(pstRes->acTlsVersion))) &&
        (DM_OK == bf_jbuf_append_s(&stB, ",\"error\":")) &&
        (DM_OK == bf__jbuf_append_json_n(&stB, pstRes->acError, strlen(pstRes->acError))) &&
        (DM_OK == bf_jbuf_append_c(&stB, '}')))
    {
      if (NULL != pstW->pfDone)
      {
        pstW->pfDone(iRc, stB.pcBuf, stB.uLen, pstW->pvDoneUser);
      }
    }
    else if (NULL != pstW->pfDone)
    {
      pstW->pfDone(DM_ALLOC, "{}", 2u, pstW->pvDoneUser);
    }
  }
  else if (NULL != pstW->pfDone)
  {
    pstW->pfDone(DM_ALLOC, "{}", 2u, pstW->pvDoneUser);
  }
  bf_jbuf_fini(&stB);
  dm_free_tag(pstW);
}

static int proxy__dispatch_upstream_test(dm_in uint8 u8Flags, dm_in const char *pcReqJson,
                                         dm_in size_t uReqLen, dm_in bf_proxy_rpc_done_cb pfDone,
                                         dm_io void *pvDoneUser)
{
  bf_proxy_state_st *pstSt = bf__proxy_state();
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  bf_proxy_url_parts_st stUrl;
  char acBaseUrl[512];
  char acVendor[32];
  char acProtocol[32];
  char acTemplateID[64];
  char acProbePath[128];
  char acSecret[BF_PROXY_SECRET_MAX];
  bf_proxy_auth_mode_et eAuth = BF_PROXY_AUTH_BEARER;
  bool_t bAllowSelfSigned = DM_FALSE;
  int64 i64ID = 0;
  uint32 u32I = 0u;
  proxy_rpc_test_wrap_st *pstW = NULL;
  int iRc = DM_OK;

  if ((NULL == pcReqJson) || (0u == uReqLen) || (NULL == pfDone))
  {
    return DM_INVALID;
  }
  pstDoc = dm_json_read_sensitive(pcReqJson, uReqLen, 8192u, NULL);
  if (NULL == pstDoc)
  {
    return DM_JSON_SYNTAX;
  }
  pstR = dm_json_doc_root(pstDoc);
  memset(acBaseUrl, 0, sizeof(acBaseUrl));
  memset(acVendor, 0, sizeof(acVendor));
  memset(acProtocol, 0, sizeof(acProtocol));
  memset(acTemplateID, 0, sizeof(acTemplateID));
  memset(acProbePath, 0, sizeof(acProbePath));
  memset(acSecret, 0, sizeof(acSecret));

  /* GAP-B7: inline unsaved /api_key MUST carry DM_FRAME_F_SENSITIVE (0x04); ID-only compat */
  {
    const char *pcInlineKey = dm_json_str(pstR, "/api_key", "");
    if (('\0' != pcInlineKey[0]) && (0u == (u8Flags & DM_FRAME_F_SENSITIVE)))
    {
      dm_json_doc_free(pstDoc);
      dm_crypto_zero(acSecret, sizeof(acSecret));
      return BF_PROXY_E_SENSITIVE_REQUIRED;
    }
  }

  i64ID = dm_json_int(pstR, "/id", 0);
  if (i64ID > 0)
  {
    for (u32I = 0u; u32I < BF_PROXY_UPSTREAM_MAX; u32I++)
    {
      if ((DM_TRUE == pstSt->astUpstreams[u32I].bUsed) &&
          (pstSt->astUpstreams[u32I].stPub.i64ID == i64ID))
      {
        bf_str_copy(acBaseUrl, sizeof(acBaseUrl), pstSt->astUpstreams[u32I].stPub.acBaseUrl);
        bf_str_copy(acVendor, sizeof(acVendor), pstSt->astUpstreams[u32I].stPub.acVendor);
        bf_str_copy(acProtocol, sizeof(acProtocol), pstSt->astUpstreams[u32I].stPub.acProtocol);
        bf_str_copy(acTemplateID, sizeof(acTemplateID),
                    pstSt->astUpstreams[u32I].stPub.acTemplateID);
        bf_str_copy(acSecret, sizeof(acSecret), pstSt->astUpstreams[u32I].acSecretPlain);
        eAuth = pstSt->astUpstreams[u32I].stPub.eAuthMode;
        bAllowSelfSigned = pstSt->astUpstreams[u32I].stPub.bAllowSelfSigned;
        break;
      }
    }
  }
  {
    const char *pcUrl = dm_json_str(pstR, "/base_url", "");
    const char *pcV = dm_json_str(pstR, "/vendor", "");
    const char *pcKey = dm_json_str(pstR, "/api_key", "");
    const char *pcAuth = dm_json_str(pstR, "/auth_mode", "");
    const char *pcProto = dm_json_str(pstR, "/protocol", "");
    const char *pcTpl = dm_json_str(pstR, "/template_id", "");
    const char *pcProbe = dm_json_str(pstR, "/probe_path", "");
    if ('\0' != pcUrl[0])
      bf_str_copy(acBaseUrl, sizeof(acBaseUrl), pcUrl);
    if ('\0' != pcV[0])
      bf_str_copy(acVendor, sizeof(acVendor), pcV);
    if ('\0' != pcKey[0])
      bf_str_copy(acSecret, sizeof(acSecret), pcKey);
    if ('\0' != pcAuth[0])
    {
      if (DM_FALSE == bf__proxy_parse_auth_mode_strict(pcAuth, &eAuth))
      {
        dm_json_doc_free(pstDoc);
        dm_crypto_zero(acSecret, sizeof(acSecret));
        return DM_INVALID;
      }
    }
    if ('\0' != pcProto[0])
    {
      if (DM_FALSE == bf__proxy_normalize_protocol_strict(pcProto, acProtocol, sizeof(acProtocol)))
      {
        dm_json_doc_free(pstDoc);
        dm_crypto_zero(acSecret, sizeof(acSecret));
        return DM_INVALID;
      }
    }
    if ('\0' != pcTpl[0])
      bf_str_copy(acTemplateID, sizeof(acTemplateID), pcTpl);
    if ('\0' != pcProbe[0])
      bf_str_copy(acProbePath, sizeof(acProbePath), pcProbe);
    bAllowSelfSigned = dm_json_bool(pstR, "/allow_self_signed", bAllowSelfSigned);
  }
  dm_json_doc_free(pstDoc);

  if (('\0' == acBaseUrl[0]) || (DM_OK != bf__proxy_parse_url(acBaseUrl, &stUrl)))
  {
    dm_crypto_zero(acSecret, sizeof(acSecret));
    return DM_INVALID;
  }
  if ((DM_TRUE == bAllowSelfSigned) &&
      ((DM_FALSE == stUrl.bIsHttps) ||
       (DM_FALSE == bf_proxy_host_is_lan_private(stUrl.acHost, NULL))))
  {
    bAllowSelfSigned = DM_FALSE;
  }

  pstW = (proxy_rpc_test_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), DM_MEM_TAG_SCENARIO);
  if (NULL == pstW)
  {
    dm_crypto_zero(acSecret, sizeof(acSecret));
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvDoneUser = pvDoneUser;
  if (('\0' == acProtocol[0]) && ('\0' == acTemplateID[0]) && ('\0' == acProbePath[0]))
  {
    iRc = bf__proxy_probe_upstream_async(&stUrl, acVendor, eAuth, acSecret, bAllowSelfSigned,
                                         proxy__on_rpc_probe_done, pstW);
  }
  else
  {
    iRc = bf__proxy_probe_upstream_async_ex(&stUrl, acVendor, acProtocol, acTemplateID, acProbePath,
                                            eAuth, acSecret, bAllowSelfSigned,
                                            proxy__on_rpc_probe_done, pstW);
  }
  dm_crypto_zero(acSecret, sizeof(acSecret));
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
  }
  return iRc;
}

int bf__proxy_append_upstream_json(dm_io bf_jbuf_st *pstOut,
                                   dm_in const bf_proxy_upstream_st *pstUp)
{
  const char *pcCb = bf__proxy_cb_state_str(pstUp->eCbState);
  const char *pcBm = bf__proxy_bridge_mode_str(pstUp->eBridgeMode);
  const char *pcAm = bf__proxy_auth_mode_str(pstUp->eAuthMode);
  const char *pcMm = ('\0' != pstUp->acModelMapJson[0]) ? pstUp->acModelMapJson : "{}";
  int iRc = bf_jbuf_append_s(pstOut, "{\"id\":");

  if (DM_OK == iRc)
    iRc = bf_jbuf_append_i64(pstOut, pstUp->i64ID);
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstOut, ",\"vendor\":");
  if (DM_OK == iRc)
    iRc = bf__jbuf_append_json_n(pstOut, pstUp->acVendor, strlen(pstUp->acVendor));
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstOut, ",\"name\":");
  if (DM_OK == iRc)
    iRc = bf__jbuf_append_json_n(pstOut, pstUp->acName, strlen(pstUp->acName));
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstOut, ",\"base_url\":");
  if (DM_OK == iRc)
    iRc = bf__jbuf_append_json_n(pstOut, pstUp->acBaseUrl, strlen(pstUp->acBaseUrl));
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstOut, ",\"auth_mode\":");
  if (DM_OK == iRc)
    iRc = bf__jbuf_append_json_n(pstOut, pcAm, strlen(pcAm));
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstOut, ",\"priority\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_i64(pstOut, (int64)pstUp->i32Priority);
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstOut, ",\"weight\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_i64(pstOut, (int64)pstUp->i32Weight);
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstOut, ",\"cb_fails\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_i64(pstOut, (int64)pstUp->u32CbFails);
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstOut, ",\"cb_cooldown_ms\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_i64(pstOut, (int64)pstUp->u32CbCooldownMs);
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstOut, ",\"model_map_json\":");
  if (DM_OK == iRc)
    iRc = bf__jbuf_append_json_n(pstOut, pcMm, strlen(pcMm));
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstOut, ",\"protocol\":");
  if (DM_OK == iRc)
    iRc = bf__jbuf_append_json_n(pstOut, pstUp->acProtocol, strlen(pstUp->acProtocol));
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstOut, ",\"template_id\":");
  if (DM_OK == iRc)
    iRc = bf__jbuf_append_json_n(pstOut, pstUp->acTemplateID, strlen(pstUp->acTemplateID));
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstOut, ",\"cb_state\":");
  if (DM_OK == iRc)
    iRc = bf__jbuf_append_json_n(pstOut, pcCb, strlen(pcCb));
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstOut, ",\"bridge_mode\":");
  if (DM_OK == iRc)
    iRc = bf__jbuf_append_json_n(pstOut, pcBm, strlen(pcBm));
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstOut, (DM_TRUE == pstUp->bEnabled) ? ",\"enabled\":true"
                                                                : ",\"enabled\":false");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstOut, (DM_TRUE == pstUp->bAllowSelfSigned)
                                       ? ",\"allow_self_signed\":true"
                                       : ",\"allow_self_signed\":false");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstOut, (DM_TRUE == pstUp->bHasSecret) ? ",\"has_secret\":true}"
                                                                  : ",\"has_secret\":false}");
  return iRc;
}

int bf_proxy_rpc_dispatch_async(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                                dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                dm_in bf_proxy_rpc_done_cb pfDone, dm_io void *pvDoneUser,
                                dm_io void *pvExtUser)
{
  uint8 *pu8Copy = NULL;
  char *pcResp = NULL;
  size_t uRespLen = 0u;
  int iRc = DM_OK;

  (void)u32Role;
  (void)pvExtUser;
  if (BF_RPC_PROXY_UPSTREAM_TEST == u32LinkID)
  {
    iRc = proxy__dispatch_upstream_test(u8Flags, pcReqJson, uReqLen, pfDone, pvDoneUser);
    if ((DM_OK != iRc) && (NULL != pfDone))
    {
      const char *pcErrJson =
          (BF_PROXY_E_SENSITIVE_REQUIRED == iRc)
              ? "{\"ok\":false,\"error\":\"DM_FRAME_F_SENSITIVE (0x04) required\"}"
              : "{\"ok\":false,\"error\":\"invalid_request\"}";
      pfDone(iRc, pcErrJson, strlen(pcErrJson), pvDoneUser);
    }
    return iRc;
  }
  if ((NULL != pcReqJson) && (uReqLen > 0u))
  {
    pu8Copy = (uint8 *)dm_malloc_tag(uReqLen + 1u, BF_MEM_TAG_JSON_SENS);
    if (NULL == pu8Copy)
    {
      return DM_ALLOC;
    }
    memcpy(pu8Copy, pcReqJson, uReqLen);
    pu8Copy[uReqLen] = '\0';
  }
  /* BF-ARCH-16: delegate 6913..6918 directly to bf_proxy_rpc_dispatch */
  iRc = bf_proxy_rpc_dispatch(u32LinkID, u8Flags, pu8Copy, uReqLen, &pcResp, &uRespLen);
  if (NULL != pu8Copy)
  {
    dm_crypto_zero(pu8Copy, uReqLen + 1u);
    dm_free_tag(pu8Copy);
  }
  if (NULL != pfDone)
  {
    pfDone(iRc, (NULL != pcResp) ? pcResp : "{}", (NULL != pcResp) ? uRespLen : 2u, pvDoneUser);
  }
  if (NULL != pcResp)
  {
    dm_free_tag(pcResp);
  }
  return iRc;
}
