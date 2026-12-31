/**
 ******************************************************************************
 * @file    bf_rpc_plugin_http.c
 * @brief   BF-693 核心 HTTP /plugin/ 静态资源与 127.0.0.1 回环反向代理（<=480B 响应头预算）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.plugin_http"

#include "bf_rpc_priv.h"
#include "common/bf_dfx_log.h"
#include "svc/sched/bf_svc_sched.h"

#include <dm/fs_util.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_PLUG_STATIC_MAX (16u * 1024u * 1024u)
#define BF_PLUG_PROXY_MAX (8u * 1024u * 1024u)
#define BF_PLUG_PROXY_MS 15000u
#define BF_PLUG_HTTP_MAX 32u

typedef struct bf__plug_proxy_ctx
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  dm_conn_id_t u64ConnID;
  uint64 u64DeadlineMonoMs;
  bool_t bDirect, bIsHead, bDone;
  int iHandles;
  char acTik[33], acID[65], acCors[80];
  char *pcReq;
  size_t uReqLen, uRespLen, uRespCap;
  uint8 *pu8Resp;
} bf__plug_proxy_ctx_st;

static bf__plug_proxy_ctx_st *g_apstPlugHttp[BF_PLUG_HTTP_MAX];
static bf_sched_deadline_st g_stPlugHttpDl;

static bool_t bf__plug_ieq_n(dm_in const char *pcA, dm_in const char *pcB, dm_in size_t uN)
{
  size_t uI = 0u;
  for (uI = 0u; uI < uN; uI++)
    if (bf_ascii_lower(pcA[uI]) != bf_ascii_lower(pcB[uI]))
      return DM_FALSE;
  return DM_TRUE;
}

static bf_dfx_rl_bucket_st s_stPlugReplyRl;
static bf_dfx_rl_bucket_st s_stPlugProxyRl;

static void bf__plug_reply_ex(dm_in dm_conn_id_t u64ID, dm_in int iSt, dm_in const char *pcCt,
                              dm_in const dm_http_hdr_kv_st *pastHdrs, dm_in uint32 u32HdrCnt,
                              dm_in const void *pvBody, dm_in uint32 u32Len, dm_in bool_t bHead,
                              dm_in uint64 u64HeadLen)
{
  int iRc = DM_OK;
  if (DM_TRUE == bHead)
  {
    dm_http_head_resp_st stHead = {iSt, pcCt, pastHdrs, u32HdrCnt, u64HeadLen, DM_FALSE};
    iRc = dm_http_reply_head_ex(u64ID, &stHead);
  }
  else
  {
    dm_http_resp_st stResp = {iSt, pcCt, pastHdrs, u32HdrCnt, pvBody, u32Len, DM_FALSE};
    iRc = dm_http_reply_ex(u64ID, &stResp);
  }
  if (DM_OK != iRc)
  {
    bf_dfx_ctx_st stDfx = {.pcOp = "PLUGIN_HTTP_REPLY_FAIL", .i32Rc = iRc};
    BF_DFX_WARN_RL(&s_stPlugReplyRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx, "status=%d len=%u", iSt,
                   (unsigned)u32Len);
  }
}

static void bf__plug_reply(dm_in dm_conn_id_t u64ID, dm_in int iSt, dm_in const char *pcCt,
                           dm_in const void *pvBody, dm_in uint32 u32Len)
{
  bf__plug_reply_ex(u64ID, iSt, pcCt, NULL, 0u, pvBody, u32Len, DM_FALSE, 0u);
}

static void bf__plug_proxy_log_fail(dm_in const char *pcID, dm_in int iSt, dm_in const char *pcMsg)
{
  bf_dfx_ctx_st stDfx = {.pcOp = "PLUGIN_PROXY_FAIL", .i32Rc = (504 == iSt) ? DM_TIMEOUT : DM_IO};
  BF_DFX_WARN_RL(&s_stPlugProxyRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                 "plugin=%s status=%d reason=%s", (NULL != pcID) ? pcID : "", iSt,
                 (NULL != pcMsg) ? pcMsg : "gateway_error");
}

static bool_t bf__plug_hdr_ok(dm_in const char *pcV)
{
  if ((NULL == pcV) || ('\0' == *pcV))
    return DM_FALSE;
  for (; '\0' != *pcV; pcV++)
    if (((unsigned char)*pcV < 0x20u) || (0x7Fu == (unsigned char)*pcV))
      return DM_FALSE;
  return DM_TRUE;
}

static const char *bf__plug_mime(dm_in const char *pcPath)
{
  static const char *const s_apcMap[][2] = {
      {".html", "text/html; charset=utf-8"},
      {".htm", "text/html; charset=utf-8"},
      {".js", "application/javascript; charset=utf-8"},
      {".mjs", "application/javascript; charset=utf-8"},
      {".css", "text/css; charset=utf-8"},
      {".json", "application/json; charset=utf-8"},
      {".svg", "image/svg+xml"},
      {".png", "image/png"},
      {".jpg", "image/jpeg"},
      {".jpeg", "image/jpeg"},
      {".webp", "image/webp"},
      {".ico", "image/x-icon"},
      {".woff2", "font/woff2"},
      {".txt", "text/plain; charset=utf-8"},
  };
  const char *pcDot = (NULL != pcPath) ? strrchr(pcPath, '.') : NULL;
  uint32 uI = 0u;
  for (uI = 0u; (NULL != pcDot) && (uI < 14u); uI++)
    if (0 == strcmp(pcDot, s_apcMap[uI][0]))
      return s_apcMap[uI][1];
  return "application/octet-stream";
}

static void bf__plug_serve_static(dm_in const dm_http_req_st *pstReq,
                                  dm_in const bf__rpc_plugin_proxy_target_st *pstTgt,
                                  dm_in const char *pcSub)
{
  char acCand[1056], acRoot[768], acFile[1056], *pcData = NULL;
  dm_http_hdr_kv_st astHdrs[3];
  dm_fs_st stR;
  const char *pcRel = ((NULL != pcSub) && ('\0' != pcSub[0])) ? pcSub : pstTgt->acEntry;
  size_t uLen = 0u, uRL = 0u;
  bool_t bHead = (0 == strcmp(pstReq->pcMethod, "HEAD"));
  if ((0 != strcmp(pstReq->pcMethod, "GET")) && !bHead)
  {
    bf__plug_reply(pstReq->u64ConnID, 405, "text/plain", "method not allowed", 18u);
    return;
  }
  if ('\0' == pcRel[0])
    pcRel = "index.html";
  memset(&stR, 0, sizeof(stR));
  if ((0 != dm_fs_realpath(NULL, &stR, pstTgt->acRootDir, NULL)) || (NULL == stR.ptr))
  {
    dm_fs_req_cleanup(&stR);
    bf__plug_reply(pstReq->u64ConnID, 403, "text/plain", "forbidden", 9u);
    return;
  }
  bf_str_copy(acRoot, sizeof(acRoot), (const char *)stR.ptr);
  dm_fs_req_cleanup(&stR);
  (void)snprintf(acCand, sizeof(acCand), "%s/%s", acRoot, pcRel);
  memset(&stR, 0, sizeof(stR));
  if ((0 != dm_fs_realpath(NULL, &stR, acCand, NULL)) || (NULL == stR.ptr))
  {
    dm_fs_req_cleanup(&stR);
    bf__plug_reply(pstReq->u64ConnID, 404, "text/plain", "not found", 9u);
    return;
  }
  bf_str_copy(acFile, sizeof(acFile), (const char *)stR.ptr);
  dm_fs_req_cleanup(&stR);
  uRL = strlen(acRoot);
  if ((0 != strncmp(acFile, acRoot, uRL)) ||
      (('\0' != acFile[uRL]) && ('/' != acFile[uRL]) && ('\\' != acFile[uRL])))
  {
    bf__plug_reply(pstReq->u64ConnID, 403, "text/plain", "forbidden", 9u);
    return;
  }
  if ((DM_OK != dm_fs_read_file(acFile, BF_PLUG_STATIC_MAX, &pcData, &uLen)) || (NULL == pcData))
  {
    bf__plug_reply(pstReq->u64ConnID, 404, "text/plain", "not found", 9u);
    return;
  }
  astHdrs[0] = (dm_http_hdr_kv_st){
      "Content-Security-Policy",
      "default-src 'self'; img-src 'self' data: blob:; object-src 'none'; base-uri 'none'; "
      "frame-ancestors 'self' botflow://app file: http://127.0.0.1:* http://localhost:*"};
  astHdrs[1] = (dm_http_hdr_kv_st){"X-Content-Type-Options", "nosniff"};
  astHdrs[2] = (dm_http_hdr_kv_st){"Cache-Control", "no-store"};
  bf__plug_reply_ex(pstReq->u64ConnID, 200, bf__plug_mime(acFile), astHdrs, 3u,
                    bHead ? NULL : pcData, bHead ? 0u : (uint32)uLen, bHead, (uint64)uLen);
  dm_free(pcData);
}

static bool_t bf__plug_decode_chunked(dm_in const uint8 *pu8In, dm_in size_t uIn,
                                      dm_out uint8 **ppu8Out, dm_out size_t *puOut)
{
  uint8 *pu8D = (uint8 *)dm_malloc_tag(uIn + 1u, BF_RPC_MEM_TAG);
  size_t uP = 0u, uO = 0u;
  if (NULL == pu8D)
    return DM_FALSE;
  while (uP < uIn)
  {
    const uint8 *pu8Nl = (const uint8 *)memchr(pu8In + uP, '\n', uIn - uP);
    char acN[32];
    size_t uLE = 0u, uC = 0u, uCh = 0u;
    if (NULL == pu8Nl)
      break;
    uLE = (size_t)(pu8Nl - pu8In);
    uC = ((uLE - uP) < 31u) ? (uLE - uP) : 31u;
    memcpy(acN, pu8In + uP, uC);
    acN[uC] = '\0';
    uCh = (size_t)strtoull(acN, NULL, 16);
    uP = uLE + 1u;
    if (0u == uCh)
      break;
    if ((uP + uCh) > uIn)
    {
      dm_free_tag(pu8D);
      return DM_FALSE;
    }
    memcpy(pu8D + uO, pu8In + uP, uCh);
    uO += uCh;
    uP += uCh;
    if ((uP < uIn) && ('\r' == pu8In[uP]))
      uP++;
    if ((uP < uIn) && ('\n' == pu8In[uP]))
      uP++;
  }
  pu8D[uO] = '\0';
  *ppu8Out = pu8D;
  *puOut = uO;
  return DM_TRUE;
}

static uint8 *bf__plug_inject_shim(dm_in const uint8 *pu8B, dm_in size_t uBL,
                                   dm_in const char *pcTik, dm_in const char *pcID,
                                   dm_out size_t *puNew)
{
  char acSh[768];
  int iSL = snprintf(
      acSh, sizeof(acSh),
      "<script>(function(){try{sessionStorage.setItem('dao-token','botflow-proxy');}catch(e){}"
      "var P='/plugin/%s/%s';function rw(u){return(typeof u==='string'&&u.charAt(0)==='/'&&"
      "u.indexOf('/plugin/')!==0)?(P+u):u;}var f=window.fetch;if(f){window.fetch=function(i,o){"
      "if(typeof i==='string')i=rw(i);else if(i&&typeof i.url==='string'){var nu=rw(i.url);"
      "if(nu!==i.url)i=new Request(nu,i);}return f.call(this,i,o);};}var xo="
      "XMLHttpRequest.prototype.open;XMLHttpRequest.prototype.open=function(m,u){"
      "arguments[1]=rw(u);return xo.apply(this,arguments);};})();</script>",
      pcTik, pcID);
  size_t uI = 0u, uPre = 0u;
  uint8 *pu8O = NULL;
  if ((iSL <= 0) || ((size_t)iSL >= sizeof(acSh)))
    return NULL;
  for (uI = 0u; (uI + 5u) < uBL; uI++)
    if (('<' == pu8B[uI]) && bf__plug_ieq_n((const char *)pu8B + uI + 1u, "head", 4u) &&
        (('>' == pu8B[uI + 5u]) || (' ' == pu8B[uI + 5u])))
    {
      const uint8 *pu8Gt = (const uint8 *)memchr(pu8B + uI + 5u, '>', uBL - (uI + 5u));
      if (NULL != pu8Gt)
        uPre = (size_t)((pu8Gt + 1) - pu8B);
      break;
    }
  pu8O = (uint8 *)dm_malloc_tag(uBL + (size_t)iSL + 1u, BF_RPC_MEM_TAG);
  if (NULL == pu8O)
    return NULL;
  if (uPre > 0u)
    memcpy(pu8O, pu8B, uPre);
  memcpy(pu8O + uPre, acSh, (size_t)iSL);
  if (uBL > uPre)
    memcpy(pu8O + uPre + (size_t)iSL, pu8B + uPre, uBL - uPre);
  *puNew = uBL + (size_t)iSL;
  pu8O[*puNew] = '\0';
  return pu8O;
}

static bool_t bf__plug_parse_hdr(dm_in const char *pcH, dm_in size_t uHL, dm_out int *piSt,
                                 dm_out char *pcCt, dm_in size_t uCtCap, dm_out bool_t *pbCh,
                                 dm_out int64 *pi64Cl)
{
  const char *pcC = pcH, *pcE = pcH + uHL, *pcNl = (const char *)memchr(pcC, '\n', uHL);
  *piSt = 502;
  bf_str_copy(pcCt, uCtCap, "application/octet-stream");
  *pbCh = DM_FALSE;
  if (NULL != pi64Cl)
    *pi64Cl = -1;
  if ((NULL == pcNl) || (1 != sscanf(pcC, "HTTP/1.%*d %d", piSt)))
    return DM_FALSE;
  for (pcC = pcNl + 1; pcC < pcE;)
  {
    const char *pcLe = (const char *)memchr(pcC, '\n', (size_t)(pcE - pcC));
    size_t uLL = (NULL != pcLe) ? (size_t)(pcLe - pcC) : (size_t)(pcE - pcC);
    const char *pcCol = (const char *)memchr(pcC, ':', uLL);
    if (NULL != pcCol)
    {
      size_t uNL = (size_t)(pcCol - pcC), uVL = uLL - uNL - 1u;
      const char *pcV = pcCol + 1;
      while ((uVL > 0u) && ((' ' == *pcV) || ('\t' == *pcV)))
        pcV++, uVL--;
      while ((uVL > 0u) && (('\r' == pcV[uVL - 1u]) || (' ' == pcV[uVL - 1u])))
        uVL--;
      if ((12u == uNL) && bf__plug_ieq_n(pcC, "content-type", 12u))
      {
        size_t uCp = (uVL < (uCtCap - 1u)) ? uVL : (uCtCap - 1u);
        memcpy(pcCt, pcV, uCp);
        pcCt[uCp] = '\0';
      }
      else if ((17u == uNL) && bf__plug_ieq_n(pcC, "transfer-encoding", 17u) &&
               bf_mem_contains_ci(pcV, uVL, "chunked"))
        *pbCh = DM_TRUE;
      else if ((NULL != pi64Cl) && (14u == uNL) && bf__plug_ieq_n(pcC, "content-length", 14u))
        *pi64Cl = (int64)strtoll(pcV, NULL, 10);
    }
    pcC = (NULL != pcLe) ? (pcLe + 1) : pcE;
  }
  return DM_TRUE;
}

static void bf__plug_proxy_on_close(dm_io dm_handle_st *pstH)
{
  bf__plug_proxy_ctx_st *pstC = (bf__plug_proxy_ctx_st *)pstH->data;
  if ((NULL == pstC) || (--pstC->iHandles > 0))
    return;
  if (NULL != pstC->pcReq)
  {
    dm_crypto_zero(pstC->pcReq, pstC->uReqLen);
    dm_free_tag(pstC->pcReq);
  }
  if (NULL != pstC->pu8Resp)
    dm_free_tag(pstC->pu8Resp);
  dm_crypto_zero(pstC->acTik, sizeof(pstC->acTik));
  dm_free_tag(pstC);
}

static void bf__plug_http_rearm(void)
{
  uint32 uI = 0u;
  bool_t bHasWork = DM_FALSE;
  uint64 u64MinDl = 0u;

  for (uI = 0u; uI < BF_PLUG_HTTP_MAX; uI++)
  {
    const bf__plug_proxy_ctx_st *pstC = g_apstPlugHttp[uI];
    if ((NULL == pstC) || (DM_TRUE == pstC->bDone) || (0u == pstC->u64DeadlineMonoMs))
      continue;
    if ((DM_FALSE == bHasWork) || ((int64)(pstC->u64DeadlineMonoMs - u64MinDl) < 0))
    {
      u64MinDl = pstC->u64DeadlineMonoMs;
      bHasWork = DM_TRUE;
    }
  }
  bf_sched_deadline_rearm(&g_stPlugHttpDl, bHasWork, u64MinDl);
}

static void bf__plug_http_untrack(dm_io bf__plug_proxy_ctx_st *pstC)
{
  uint32 uI = 0u;
  bool_t bFound = DM_FALSE;
  if (NULL == pstC)
    return;
  pstC->u64DeadlineMonoMs = 0u;
  for (uI = 0u; uI < BF_PLUG_HTTP_MAX; uI++)
  {
    if (g_apstPlugHttp[uI] == pstC)
    {
      g_apstPlugHttp[uI] = NULL;
      bFound = DM_TRUE;
    }
  }
  if (DM_TRUE == bFound)
    bf__plug_http_rearm();
}

static void bf__plug_proxy_close(dm_io bf__plug_proxy_ctx_st *pstC)
{
  bf__plug_http_untrack(pstC);
  if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
  {
    (void)dm_read_stop((dm_stream_st *)&pstC->stTcp);
    dm_close((dm_handle_st *)&pstC->stTcp, bf__plug_proxy_on_close);
  }
}

static void bf__plug_proxy_finish(dm_io bf__plug_proxy_ctx_st *pstC, dm_in int iErr,
                                  dm_in const char *pcErr)
{
  const uint8 *pu8Sep = NULL, *pu8Body = NULL;
  int iSt = 502;
  int64 i64UpCl = -1;
  char acUpCt[96];
  dm_http_hdr_kv_st astHdrs[4];
  uint32 u32HdrCnt = 0u;
  bool_t bCh = DM_FALSE;
  size_t uBL = 0u, uI = 0u;
  uint8 *pu8Dec = NULL, *pu8Sh = NULL;
  if (pstC->bDone)
    return;
  pstC->bDone = DM_TRUE;
  if (iErr > 0)
  {
    if ((502 == iErr) || (504 == iErr))
      bf__plug_proxy_log_fail(pstC->acID, iErr, pcErr);
    bf__plug_reply(pstC->u64ConnID, iErr, "text/plain", pcErr, (uint32)strlen(pcErr));
    bf__plug_proxy_close(pstC);
    return;
  }
  for (uI = 0u; (NULL != pstC->pu8Resp) && ((uI + 3u) < pstC->uRespLen); uI++)
    if (('\r' == pstC->pu8Resp[uI]) && ('\n' == pstC->pu8Resp[uI + 1u]) &&
        ('\r' == pstC->pu8Resp[uI + 2u]) && ('\n' == pstC->pu8Resp[uI + 3u]))
    {
      pu8Sep = pstC->pu8Resp + uI;
      break;
    }
  if ((NULL == pu8Sep) ||
      !bf__plug_parse_hdr((const char *)pstC->pu8Resp, (size_t)(pu8Sep - pstC->pu8Resp), &iSt,
                          acUpCt, sizeof(acUpCt), &bCh, &i64UpCl))
  {
    bf__plug_proxy_log_fail(pstC->acID, 502, "bad_gateway_hdr");
    bf__plug_reply(pstC->u64ConnID, 502, "text/plain", "bad gateway", 11u);
    bf__plug_proxy_close(pstC);
    return;
  }
  if (!bf__plug_hdr_ok(acUpCt))
    bf_str_copy(acUpCt, sizeof(acUpCt), "application/octet-stream");
  astHdrs[u32HdrCnt++] = (dm_http_hdr_kv_st){"X-Content-Type-Options", "nosniff"};
  astHdrs[u32HdrCnt++] = (dm_http_hdr_kv_st){"Cache-Control", "no-store"};
  if (pstC->bDirect && ('\0' != pstC->acCors[0]))
  {
    astHdrs[u32HdrCnt++] = (dm_http_hdr_kv_st){"Access-Control-Allow-Origin", pstC->acCors};
    astHdrs[u32HdrCnt++] = (dm_http_hdr_kv_st){"Vary", "Origin"};
  }
  if (pstC->bIsHead)
  {
    bf__plug_reply_ex(pstC->u64ConnID, iSt, acUpCt, astHdrs, u32HdrCnt, NULL, 0u, DM_TRUE,
                      (i64UpCl > 0) ? (uint64)i64UpCl : 0u);
    bf__plug_proxy_close(pstC);
    return;
  }
  pu8Body = pu8Sep + 4;
  uBL = pstC->uRespLen - (size_t)(pu8Body - pstC->pu8Resp);
  if (bCh && (uBL > 0u))
  {
    if (!bf__plug_decode_chunked(pu8Body, uBL, &pu8Dec, &uBL))
    {
      bf__plug_proxy_log_fail(pstC->acID, 502, "bad_chunked_body");
      bf__plug_reply(pstC->u64ConnID, 502, "text/plain", "bad chunked body", 16u);
      bf__plug_proxy_close(pstC);
      return;
    }
    pu8Body = pu8Dec;
  }
  if (!pstC->bDirect && (200 == iSt) && bf__plug_ieq_n(acUpCt, "text/html", 9u))
  {
    size_t uSL = 0u;
    pu8Sh = bf__plug_inject_shim(pu8Body, uBL, pstC->acTik, pstC->acID, &uSL);
    if (NULL != pu8Sh)
      pu8Body = pu8Sh, uBL = uSL;
  }
  bf__plug_reply_ex(pstC->u64ConnID, iSt, acUpCt, astHdrs, u32HdrCnt, pu8Body, (uint32)uBL,
                    DM_FALSE, 0u);
  if (NULL != pu8Sh)
    dm_free_tag(pu8Sh);
  if (NULL != pu8Dec)
    dm_free_tag(pu8Dec);
  bf__plug_proxy_close(pstC);
}

static void bf__plug_proxy_on_dl_due(dm_io void *pvUser)
{
  bf__plug_proxy_ctx_st *apstExp[BF_PLUG_HTTP_MAX];
  uint32 uExpCnt = 0u;
  uint32 uI = 0u;
  uint64 u64Now = (uint64)bf_now_mono_ms();

  (void)pvUser;
  for (uI = 0u; uI < BF_PLUG_HTTP_MAX; uI++)
  {
    bf__plug_proxy_ctx_st *pstC = g_apstPlugHttp[uI];
    if ((NULL == pstC) || (DM_TRUE == pstC->bDone) || (0u == pstC->u64DeadlineMonoMs))
      continue;
    if ((int64)(u64Now - pstC->u64DeadlineMonoMs) >= 0)
    {
      g_apstPlugHttp[uI] = NULL;
      pstC->u64DeadlineMonoMs = 0u;
      apstExp[uExpCnt++] = pstC;
    }
  }
  for (uI = 0u; uI < uExpCnt; uI++)
    bf__plug_proxy_finish(apstExp[uI], 504, "gateway timeout");
  bf__plug_http_rearm();
}

void bf__rpc_plugin_http_fini(void)
{
  bf__plug_proxy_ctx_st *apstAct[BF_PLUG_HTTP_MAX];
  uint32 uActCnt = 0u;
  uint32 uI = 0u;

  bf_sched_deadline_fini(&g_stPlugHttpDl);
  for (uI = 0u; uI < BF_PLUG_HTTP_MAX; uI++)
  {
    if (NULL != g_apstPlugHttp[uI])
    {
      apstAct[uActCnt++] = g_apstPlugHttp[uI];
      g_apstPlugHttp[uI]->u64DeadlineMonoMs = 0u;
      g_apstPlugHttp[uI] = NULL;
    }
  }
  for (uI = 0u; uI < uActCnt; uI++)
    bf__plug_proxy_finish(apstAct[uI], 503, "plugin manager shutting down");
}

static void bf__plug_proxy_on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug,
                                    dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uSug;
  pstB->base = (char *)dm_malloc_tag(8192u, BF_RPC_MEM_TAG);
  pstB->len = (NULL != pstB->base) ? 8192u : 0u;
}

static void bf__plug_proxy_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nR,
                                   dm_in const dm_buf_st *pstB)
{
  bf__plug_proxy_ctx_st *pstC = (bf__plug_proxy_ctx_st *)pstS->data;
  const char *pcSep = NULL;
  if (nR <= 0)
  {
    if (NULL != pstB->base)
      dm_free_tag(pstB->base);
    if (nR < 0)
      bf__plug_proxy_finish(pstC, 0, NULL);
    return;
  }
  if ((pstC->uRespLen + (size_t)nR) > BF_PLUG_PROXY_MAX)
  {
    if (NULL != pstB->base)
      dm_free_tag(pstB->base);
    bf__plug_proxy_finish(pstC, 502, "upstream response too large");
    return;
  }
  if ((pstC->uRespLen + (size_t)nR + 1u) > pstC->uRespCap)
  {
    size_t uNew = (0u == pstC->uRespCap) ? 8192u : (pstC->uRespCap * 2u);
    uint8 *pu8N = NULL;
    while (uNew < (pstC->uRespLen + (size_t)nR + 1u))
      uNew *= 2u;
    pu8N = (NULL == pstC->pu8Resp) ? (uint8 *)dm_malloc_tag(uNew, BF_RPC_MEM_TAG)
                                   : (uint8 *)dm_realloc_tag(pstC->pu8Resp, uNew);
    if (NULL == pu8N)
    {
      if (NULL != pstB->base)
        dm_free_tag(pstB->base);
      bf__plug_proxy_finish(pstC, 502, "oom");
      return;
    }
    pstC->pu8Resp = pu8N;
    pstC->uRespCap = uNew;
  }
  memcpy(pstC->pu8Resp + pstC->uRespLen, pstB->base, (size_t)nR);
  pstC->uRespLen += (size_t)nR;
  pstC->pu8Resp[pstC->uRespLen] = '\0';
  if (NULL != pstB->base)
    dm_free_tag(pstB->base);
  pcSep = strstr((const char *)pstC->pu8Resp, "\r\n\r\n");
  if (NULL != pcSep)
  {
    int iSt = 0;
    char acCt[64];
    bool_t bCh = DM_FALSE;
    int64 i64Cl = -1;
    size_t uGot = pstC->uRespLen - (size_t)((pcSep + 4) - (const char *)pstC->pu8Resp);
    if (pstC->bIsHead)
      bf__plug_proxy_finish(pstC, 0, NULL);
    else if (bf__plug_parse_hdr((const char *)pstC->pu8Resp,
                                (size_t)(pcSep - (const char *)pstC->pu8Resp), &iSt, acCt,
                                sizeof(acCt), &bCh, &i64Cl) &&
             !bCh && (i64Cl >= 0) && (uGot >= (size_t)i64Cl))
      bf__plug_proxy_finish(pstC, 0, NULL);
  }
}

static void bf__plug_proxy_on_wr(dm_io dm_write_st *pstReq, dm_in int iSt)
{
  if (0 != iSt)
    bf__plug_proxy_finish(container_of(pstReq, bf__plug_proxy_ctx_st, stWrite), 502,
                          "upstream write failed");
}

static void bf__plug_proxy_on_conn(dm_io dm_connect_st *pstConn, dm_in int iSt)
{
  bf__plug_proxy_ctx_st *pstC = container_of(pstConn, bf__plug_proxy_ctx_st, stConn);
  dm_buf_st stB;
  if (0 != iSt)
  {
    bf__plug_proxy_finish(pstC, 502, "upstream connect failed");
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, bf__plug_proxy_on_alloc,
                      bf__plug_proxy_on_read);
  stB = dm_buf_init(pstC->pcReq, (unsigned int)pstC->uReqLen);
  if (0 != dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stB, 1u, bf__plug_proxy_on_wr))
    bf__plug_proxy_finish(pstC, 502, "upstream write failed");
}

static void bf__plug_proxy_loopback(dm_in const dm_http_req_st *pstReq,
                                    dm_in const bf__rpc_plugin_proxy_target_st *pstTgt,
                                    dm_in const char *pcTik, dm_in bool_t bDirect,
                                    dm_in const char *pcSub)
{
  bool_t bMut = (0 == strcmp(pstReq->pcMethod, "POST")) || (0 == strcmp(pstReq->pcMethod, "PUT")) ||
                (0 == strcmp(pstReq->pcMethod, "DELETE")) ||
                (0 == strcmp(pstReq->pcMethod, "PATCH"));
  bf__plug_proxy_ctx_st *pstC = NULL;
  bf_jbuf_st stReq;
  struct sockaddr_in stAddr;
  char acL[128];
  const char *pcDaoPost = dm_http_req_header_get(pstReq, "X-Dao-Post");
  const char *pcAcc = dm_http_req_header_get(pstReq, "Accept");
  uint32 uSlot = BF_PLUG_HTTP_MAX;
  uint32 uI = 0u;
  if (!bMut && (0 != strcmp(pstReq->pcMethod, "GET")) && (0 != strcmp(pstReq->pcMethod, "HEAD")))
  {
    bf__plug_reply(pstReq->u64ConnID, 405, "text/plain", "method not allowed", 18u);
    return;
  }
  if (0u == pstTgt->u16Port)
  {
    bf__plug_reply(pstReq->u64ConnID, 503, "text/plain", "plugin not running", 18u);
    return;
  }
  for (uI = 0u; uI < BF_PLUG_HTTP_MAX; uI++)
  {
    if (NULL == g_apstPlugHttp[uI])
    {
      uSlot = uI;
      break;
    }
  }
  if (BF_PLUG_HTTP_MAX == uSlot)
  {
    bf__plug_reply(pstReq->u64ConnID, 503, "text/plain", "plugin proxy busy", 17u);
    return;
  }
  pstC = (bf__plug_proxy_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    bf__plug_reply(pstReq->u64ConnID, 500, "text/plain", "oom", 3u);
    return;
  }
  pstC->u64ConnID = pstReq->u64ConnID;
  pstC->bDirect = bDirect;
  pstC->bIsHead = (0 == strcmp(pstReq->pcMethod, "HEAD"));
  bf_str_copy(pstC->acID, sizeof(pstC->acID), pstTgt->acPluginID);
  if (NULL != pcTik)
    bf_str_copy(pstC->acTik, sizeof(pstC->acTik), pcTik);
  if (bDirect && (NULL != pstReq->pcOrigin) && bf__rpc_http_origin_is_allowed(pstReq->pcOrigin) &&
      bf__plug_hdr_ok(pstReq->pcOrigin) && (strlen(pstReq->pcOrigin) < sizeof(pstC->acCors)))
    bf_str_copy(pstC->acCors, sizeof(pstC->acCors), pstReq->pcOrigin);
  bf__jbuf_init(&stReq, 512u + (size_t)pstReq->u32BodyLen);
  bf__jbuf_append(&stReq, pstReq->pcMethod);
  bf__jbuf_append(&stReq, " /");
  bf__jbuf_append(&stReq, (NULL != pcSub) ? pcSub : "");
  if ((NULL != pstReq->pcQuery) && ('\0' != pstReq->pcQuery[0]) && bf__plug_hdr_ok(pstReq->pcQuery))
  {
    bf__jbuf_append(&stReq, "?");
    bf__jbuf_append(&stReq, pstReq->pcQuery);
  }
  (void)snprintf(acL, sizeof(acL), " HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n",
                 (unsigned)pstTgt->u16Port);
  bf__jbuf_append(&stReq, acL);
  if (bMut)
  {
    (void)snprintf(acL, sizeof(acL), "Origin: http://127.0.0.1:%u\r\n", (unsigned)pstTgt->u16Port);
    bf__jbuf_append(&stReq, acL);
  }
  if ((NULL != pstReq->pcContentType) && bf__plug_hdr_ok(pstReq->pcContentType))
  {
    bf__jbuf_append(&stReq, "Content-Type: ");
    bf__jbuf_append(&stReq, pstReq->pcContentType);
    bf__jbuf_append(&stReq, "\r\n");
  }
  if ((NULL != pcAcc) && bf__plug_hdr_ok(pcAcc))
  {
    bf__jbuf_append(&stReq, "Accept: ");
    bf__jbuf_append(&stReq, pcAcc);
    bf__jbuf_append(&stReq, "\r\n");
  }
  if ((NULL != pcDaoPost) && bf__plug_hdr_ok(pcDaoPost))
  {
    bf__jbuf_append(&stReq, "X-Dao-Post: ");
    bf__jbuf_append(&stReq, pcDaoPost);
    bf__jbuf_append(&stReq, "\r\n");
  }
  if ('\0' != pstTgt->acDaoToken[0])
  {
    bf__jbuf_append(&stReq, "X-Dao-Token: ");
    bf__jbuf_append(&stReq, pstTgt->acDaoToken);
    bf__jbuf_append(&stReq, "\r\nAuthorization: Bearer ");
    bf__jbuf_append(&stReq, pstTgt->acDaoToken);
    bf__jbuf_append(&stReq, "\r\n");
  }
  if (pstReq->u32BodyLen > 0u)
  {
    (void)snprintf(acL, sizeof(acL), "Content-Length: %u\r\n\r\n", (unsigned)pstReq->u32BodyLen);
    bf__jbuf_append(&stReq, acL);
    bf__jbuf_append_n(&stReq, (const char *)pstReq->pu8Body, (size_t)pstReq->u32BodyLen);
  }
  else
    bf__jbuf_append(&stReq, "\r\n");
  pstC->pcReq = stReq.pcBuf;
  pstC->uReqLen = stReq.uLen;
  if ((NULL == g_stPlugHttpDl.pfOnDue) || (DM_TRUE == g_stPlugHttpDl.bStopping))
    bf_sched_deadline_init(&g_stPlugHttpDl, bf__plug_proxy_on_dl_due, NULL);
  (void)dm_tcp_init(dm_default_loop(), &pstC->stTcp);
  pstC->stTcp.data = pstC;
  pstC->iHandles = 1;
  pstC->u64DeadlineMonoMs = (uint64)bf_now_mono_ms() + (uint64)BF_PLUG_PROXY_MS;
  g_apstPlugHttp[uSlot] = pstC;
  bf__plug_http_rearm();
  (void)dm_ip4_addr("127.0.0.1", (int)pstTgt->u16Port, &stAddr);
  if (0 != dm_tcp_connect(&pstC->stConn, &pstC->stTcp, (const struct sockaddr *)&stAddr,
                          bf__plug_proxy_on_conn))
    bf__plug_proxy_finish(pstC, 502, "upstream connect failed");
}

void bf__on_http_plugin_proxy(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser)
{
  const char *pcRest = NULL, *pcS1 = NULL, *pcS2 = NULL, *pcSub = "", *pcP = NULL;
  char acSeg[65], acID[65], acLoc[160];
  bool_t bDirect = DM_FALSE;
  bf__rpc_plugin_proxy_target_st stTgt;
  size_t uIL = 0u;
  (void)pvUser;
  if ((NULL == pstReq) || (NULL == pstReq->pcPath) ||
      (0 != strncmp(pstReq->pcPath, "/plugin/", 8u)))
    return;
  if ((DM_FALSE == g_stLocalRpc.bInited) || (DM_TRUE == bf__rpc_session_is_switching()))
  {
    static const char s_acSw[] =
        "{\"ok\":false,\"error\":{\"code\":-202019,\"name\":\"BF_SEC_E_ACCOUNT_SWITCHING\"}}";
    static const char s_acSt[] =
        "{\"ok\":false,\"error\":{\"code\":-100012,\"name\":\"DM_LINK_ERR_STATE\"}}";
    bool_t bSw = bf__rpc_session_is_switching();
    bf__plug_reply(pstReq->u64ConnID, 503, "application/json", bSw ? s_acSw : s_acSt,
                   bSw ? (sizeof(s_acSw) - 1u) : (sizeof(s_acSt) - 1u));
    return;
  }
  if (0 == strcmp(pstReq->pcMethod, "OPTIONS"))
  {
    const char *pcO = pstReq->pcOrigin;
    dm_http_hdr_kv_st astHdrs[4];
    uint32 u32Cnt = 0u;
    if ((NULL != pcO) && ('\0' != pcO[0]) && bf__rpc_http_origin_is_allowed(pcO) &&
        bf__plug_hdr_ok(pcO) && (strlen(pcO) < 80u))
    {
      astHdrs[u32Cnt++] = (dm_http_hdr_kv_st){"Access-Control-Allow-Origin", pcO};
      astHdrs[u32Cnt++] =
          (dm_http_hdr_kv_st){"Access-Control-Allow-Methods", "GET,POST,PUT,DELETE,PATCH,OPTIONS"};
      astHdrs[u32Cnt++] =
          (dm_http_hdr_kv_st){"Access-Control-Allow-Headers",
                              "Content-Type,Authorization,X-BotFlow-Token,X-Dao-Token,X-Dao-Post"};
      astHdrs[u32Cnt++] = (dm_http_hdr_kv_st){"Vary", "Origin"};
    }
    else
    {
      astHdrs[u32Cnt++] = (dm_http_hdr_kv_st){"Cache-Control", "no-store"};
    }
    bf__plug_reply_ex(pstReq->u64ConnID, 204, "text/plain", astHdrs, u32Cnt, NULL, 0u, DM_FALSE,
                      0u);
    return;
  }
  pcRest = pstReq->pcPath + 8u;
  pcS1 = strchr(pcRest, '/');
  if ((NULL == pcS1) || (pcS1 == pcRest) || ((size_t)(pcS1 - pcRest) >= sizeof(acSeg)))
  {
    bf__plug_reply(pstReq->u64ConnID, 400, "text/plain", "bad plugin path", 15u);
    return;
  }
  memcpy(acSeg, pcRest, (size_t)(pcS1 - pcRest));
  acSeg[pcS1 - pcRest] = '\0';
  pcS2 = strchr(pcS1 + 1, '/');
  uIL = (NULL != pcS2) ? (size_t)(pcS2 - (pcS1 + 1)) : strlen(pcS1 + 1);
  if ((0u == uIL) || (uIL >= sizeof(acID)))
  {
    bf__plug_reply(pstReq->u64ConnID, 400, "text/plain", "bad plugin id", 13u);
    return;
  }
  memcpy(acID, pcS1 + 1, uIL);
  acID[uIL] = '\0';
  pcSub = (NULL != pcS2) ? (pcS2 + 1) : "";
  for (pcP = pcSub; '\0' != *pcP; pcP++)
    if (((unsigned char)*pcP < 0x20u) || ('\\' == *pcP) ||
        (('.' == pcP[0]) && ('.' == pcP[1]) && ((pcP == pcSub) || ('/' == pcP[-1])) &&
         (('\0' == pcP[2]) || ('/' == pcP[2]))))
    {
      bf__plug_reply(pstReq->u64ConnID, 403, "text/plain", "forbidden path", 14u);
      return;
    }
  memset(&stTgt, 0, sizeof(stTgt));
  if (0 == strcmp(acSeg, "direct"))
  {
    bDirect = DM_TRUE;
    if (!bf__rpc_http_check_auth_req(pstReq))
    {
      bf__plug_reply(pstReq->u64ConnID, 401, "text/plain", "unauthorized", 12u);
      return;
    }
    if (!bf__rpc_plugin_resolve_direct(acID, &stTgt))
    {
      bf__plug_reply(pstReq->u64ConnID, 403, "text/plain", "plugin forbidden", 16u);
      return;
    }
  }
  else
  {
    if (!bf__rpc_plugin_resolve_ticket(acSeg, acID, &stTgt))
    {
      bf__plug_reply(pstReq->u64ConnID, 403, "text/plain", "invalid plugin ticket", 21u);
      return;
    }
    if (NULL == pcS2)
    {
      dm_http_hdr_kv_st astHdrs[2];
      (void)snprintf(acLoc, sizeof(acLoc), "/plugin/%s/%s/", acSeg, acID);
      astHdrs[0] = (dm_http_hdr_kv_st){"Location", acLoc};
      astHdrs[1] = (dm_http_hdr_kv_st){"Cache-Control", "no-store"};
      bf__plug_reply_ex(pstReq->u64ConnID, 302, "text/plain", astHdrs, 2u, NULL, 0u, DM_FALSE, 0u);
      dm_crypto_zero(&stTgt, sizeof(stTgt));
      return;
    }
  }
  if (0 == strcmp(stTgt.acMode, "static"))
    bf__plug_serve_static(pstReq, &stTgt, pcSub);
  else
    bf__plug_proxy_loopback(pstReq, &stTgt, bDirect ? NULL : acSeg, bDirect, pcSub);
  dm_crypto_zero(&stTgt, sizeof(stTgt));
}
