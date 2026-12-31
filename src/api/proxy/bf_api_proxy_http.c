/**
 ******************************************************************************
 * @file    bf_api_proxy_http.c
 * @brief   本地 127.0.0.1 HTTP/SSE 聚合代理数据面（零 OS 头、全异步 dm_tcp_*）：
 *          - 启动监听 127.0.0.1（port=0 自动分配），校验 bfprx_ 令牌（常时间比对，缺/错返 401）；
 *          - 预算熔断闸门（-211003）、优先级选路与 429/5xx/建连失败自动换路；
 *          - 首字节发出后上游断流绝不重试换路，精确报 BF_PROXY_E_UPSTREAM_DOWN(-211001)；
 *          - protocol_bridge_on=true 时调用 BF-259 双向转译并触发 EV_PROXY_USAGE；
 *          - protocol_bridge_on=false 时零介入透明直通。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.proxy.http"

#include "bf_api_proxy_priv.h"
#include "svc/sched/bf_svc_sched.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct proxy_write_req
{
  dm_write_st stReq;
  struct proxy_sess *pstSess;
  bool_t bCloseClientAfter;
  bool_t bSensitive;
  size_t uLen;
  uint8 au8Data[];
} proxy_write_req_st;

typedef struct proxy_sess
{
  struct proxy_sess *pstNext;
  struct proxy_sess *pstPrev;

  dm_tcp_st stClient;
  bool_t bClientInit;
  bool_t bClientClosing;

  bf_proxy_tls_conn_st *pstUpConn;
  bool_t bRetryAfterUpClose;
  uint64 u64DeadlineMonoMs;

  int iOpenHandles;
  int iPendingWrites;
  bool_t bClosing;
  bool_t bCloseClientWhenIdle;
  bool_t bFinished;

  /* Parsed client request */
  bf_jbuf_st stClientRx;
  bool_t bReqHeadDone;
  size_t uReqHeadEnd;
  uint64 u64ReqContentLen;
  bool_t bReqChunked;
  bool_t bReqUnsupportedTe;
  char acMethod[16];
  char acReqPath[BF_PROXY_PATH_MAX];
  char acReqQuery[512];
  char acReqContentType[128];
  char acVendorHint[32];
  int64 i64ProjID;
  char acInToken[128];
  bf_proxy_fwd_hdrs_st stFwdHdrs;
  bf_proxy_route_info_st stRoute;
  bf_jbuf_st stReqBody;
  bool_t bReqDispatched;

  /* Upstream routing & failover state */
  int64 ai64TriedIds[BF_PROXY_UPSTREAM_MAX];
  uint32 u32TriedCount;
  uint32 u32FailoverHops;
  int64 i64CurUpstreamID;
  char acCurVendor[32];
  char acCurModel[128];
  bf_proxy_bridge_mode_et eActiveBridge;
  bool_t bBridgeActive;
  int64 i64ReqStartMonoMs;
  int64 i64FirstByteMonoMs;
  int64 i64ReqStartWallMs;
  int64 i64FirstByteWallMs;

  /* Active upstream response state */
  bf_jbuf_st stUpRx;
  bool_t bUpHeadDone;
  int iUpStatus;
  char acUpContentType[128];
  bool_t bUpHasContentLen;
  uint64 u64UpContentLen;
  uint64 u64UpBodyRecv;
  bool_t bUpIsChunked;
  bool_t bUpIsSse;
  bool_t bFirstByteSent;
  bool_t bOwnsHalfOpen;
  bf_proxy_chunk_dec_st stChunkDec;
  bf_proxy_bridge_sse_st *pstSseBridge;
  char acPassTail[4096];
  size_t uPassTailLen;
} proxy_sess_st;

static bf_sched_deadline_st g_stProxyHttpDl;

static void sess__close_all(dm_io proxy_sess_st *pstS);
static void sess__start_next_upstream(dm_io proxy_sess_st *pstS);
static bf_proxy_upstream_slot_st *sess__find_slot_by_id(dm_in int64 i64ID);

static void http__dl_rearm(void)
{
  proxy_sess_st *pstCur = (proxy_sess_st *)bf__proxy_state()->pvActiveSessions;
  bool_t bHasWork = DM_FALSE;
  uint64 u64MinDl = 0u;

  while (NULL != pstCur)
  {
    if ((DM_FALSE == pstCur->bClosing) && (pstCur->u64DeadlineMonoMs > 0u))
    {
      if ((DM_FALSE == bHasWork) || ((int64)(pstCur->u64DeadlineMonoMs - u64MinDl) < 0))
      {
        u64MinDl = pstCur->u64DeadlineMonoMs;
        bHasWork = DM_TRUE;
      }
    }
    pstCur = pstCur->pstNext;
  }
  bf_sched_deadline_rearm(&g_stProxyHttpDl, bHasWork, u64MinDl);
}

static void sess__release_half_open(dm_io proxy_sess_st *pstS)
{
  if ((NULL != pstS) && (DM_TRUE == pstS->bOwnsHalfOpen))
  {
    bf_proxy_upstream_slot_st *pstSlot = sess__find_slot_by_id(pstS->i64CurUpstreamID);
    if (NULL != pstSlot)
    {
      pstSlot->bHalfOpenInFlight = DM_FALSE;
    }
    pstS->bOwnsHalfOpen = DM_FALSE;
  }
}

/* ==================== Session List & Handle Lifecycle ==================== */

static void sess__unlink(dm_io proxy_sess_st *pstS)
{
  bf_proxy_state_st *pstSt = bf__proxy_state();
  proxy_sess_st *pstHead = (proxy_sess_st *)pstSt->pvActiveSessions;

  if (NULL != pstS->pstPrev)
  {
    pstS->pstPrev->pstNext = pstS->pstNext;
  }
  else if (pstHead == pstS)
  {
    pstSt->pvActiveSessions = pstS->pstNext;
  }
  if (NULL != pstS->pstNext)
  {
    pstS->pstNext->pstPrev = pstS->pstPrev;
  }
  pstS->pstPrev = NULL;
  pstS->pstNext = NULL;
  if (pstSt->u32ActiveSessions > 0u)
  {
    pstSt->u32ActiveSessions--;
  }
}

static void sess__try_free(dm_io proxy_sess_st *pstS)
{
  if ((0 != pstS->iOpenHandles) || (0 != pstS->iPendingWrites))
  {
    return;
  }
  sess__unlink(pstS);
  dm_crypto_zero(pstS->acInToken, sizeof(pstS->acInToken));
  if ((NULL != pstS->stClientRx.pcBuf) && (pstS->stClientRx.uCap > 0u))
  {
    dm_crypto_zero(pstS->stClientRx.pcBuf, pstS->stClientRx.uCap);
  }
  bf_jbuf_fini(&pstS->stClientRx);
  bf_jbuf_fini(&pstS->stReqBody);
  bf_jbuf_fini(&pstS->stUpRx);
  bf_jbuf_fini(&pstS->stChunkDec.stLine);
  if (NULL != pstS->pstSseBridge)
  {
    bf_proxy_bridge_sse_destroy(pstS->pstSseBridge);
    pstS->pstSseBridge = NULL;
  }
  dm_free_tag(pstS);
}

static void sess__on_handle_close(dm_io dm_handle_st *pstH)
{
  proxy_sess_st *pstS = (proxy_sess_st *)dm_handle_get_data(pstH);

  if (NULL == pstS)
  {
    return;
  }
  if (pstH == (dm_handle_st *)&pstS->stClient)
  {
    pstS->bClientInit = DM_FALSE;
    pstS->bClientClosing = DM_FALSE;
  }
  pstS->iOpenHandles--;
  sess__try_free(pstS);
}

static void sess__close_up(dm_io proxy_sess_st *pstS, dm_in bool_t bRetryAfter)
{
  if (NULL != pstS->pstUpConn)
  {
    bf_proxy_tls_conn_st *pstC = pstS->pstUpConn;
    pstS->pstUpConn = NULL;
    bf_proxy_tls_close(pstC);
  }
  if ((DM_TRUE == bRetryAfter) && (DM_FALSE == pstS->bClosing))
  {
    sess__start_next_upstream(pstS);
  }
}

static void sess__close_all(dm_io proxy_sess_st *pstS)
{
  pstS->bClosing = DM_TRUE;
  pstS->bRetryAfterUpClose = DM_FALSE;
  if (pstS->u64DeadlineMonoMs > 0u)
  {
    pstS->u64DeadlineMonoMs = 0u;
    http__dl_rearm();
  }
  sess__release_half_open(pstS);
  if (NULL != pstS->pstUpConn)
  {
    bf_proxy_tls_conn_st *pstC = pstS->pstUpConn;
    pstS->pstUpConn = NULL;
    bf_proxy_tls_close(pstC);
  }
  if ((DM_TRUE == pstS->bClientInit) && (DM_FALSE == pstS->bClientClosing))
  {
    pstS->bClientClosing = DM_TRUE;
    (void)dm_read_stop((dm_stream_st *)&pstS->stClient);
    dm_close((dm_handle_st *)&pstS->stClient, sess__on_handle_close);
  }
  sess__try_free(pstS);
}

/* ==================== Async Write Helpers ==================== */

static void sess__on_write_done(dm_io dm_write_st *pstReq, dm_in int iStatus)
{
  proxy_write_req_st *pstW = (proxy_write_req_st *)dm_req_get_data((dm_req_st *)pstReq);
  proxy_sess_st *pstS = NULL;
  bool_t bCloseAfter = DM_FALSE;

  (void)iStatus;
  if (NULL == pstW)
  {
    return;
  }
  pstS = pstW->pstSess;
  bCloseAfter = pstW->bCloseClientAfter;
  if (DM_TRUE == pstW->bSensitive)
  {
    dm_crypto_zero(pstW->au8Data, pstW->uLen);
  }
  dm_free_tag(pstW);

  if (NULL != pstS)
  {
    pstS->iPendingWrites--;
    if ((DM_TRUE == bCloseAfter) ||
        ((DM_TRUE == pstS->bCloseClientWhenIdle) && (0 == pstS->iPendingWrites)))
    {
      pstS->bCloseClientWhenIdle = DM_FALSE;
      sess__close_all(pstS);
      return;
    }
    sess__try_free(pstS);
  }
}

static int sess__write_stream(dm_io proxy_sess_st *pstS, dm_io dm_stream_st *pstStream,
                              dm_in const void *pvData, dm_in size_t uLen, dm_in bool_t bCloseAfter,
                              dm_in bool_t bSensitive)
{
  proxy_write_req_st *pstW = NULL;
  dm_buf_st stBuf;
  int iRc = 0;

  if ((NULL == pstS) || (NULL == pstStream) || (0u == uLen))
  {
    if (DM_TRUE == bCloseAfter)
    {
      sess__close_all(pstS);
    }
    return DM_OK;
  }
  pstW = (proxy_write_req_st *)dm_malloc_tag(sizeof(*pstW) + uLen, DM_MEM_TAG_SCENARIO);
  if (NULL == pstW)
  {
    return DM_ALLOC;
  }
  memset(pstW, 0, sizeof(*pstW));
  pstW->pstSess = pstS;
  pstW->bCloseClientAfter = bCloseAfter;
  pstW->bSensitive = bSensitive;
  pstW->uLen = uLen;
  memcpy(pstW->au8Data, pvData, uLen);
  dm_req_set_data((dm_req_st *)&pstW->stReq, pstW);

  stBuf = dm_buf_init((char *)pstW->au8Data, (unsigned int)uLen);
  pstS->iPendingWrites++;
  iRc = dm_write(&pstW->stReq, pstStream, &stBuf, 1u, sess__on_write_done);
  if (0 != iRc)
  {
    pstS->iPendingWrites--;
    if (DM_TRUE == bSensitive)
    {
      dm_crypto_zero(pstW->au8Data, pstW->uLen);
    }
    dm_free_tag(pstW);
    return DM_IO;
  }
  return DM_OK;
}

static void sess__reply_json_and_close(dm_io proxy_sess_st *pstS, dm_in int iHttpStatus,
                                       dm_in const char *pcReason, dm_in const char *pcBody)
{
  bf_jbuf_st stResp;
  char acHdr[256];
  size_t uBodyLen = (NULL != pcBody) ? strlen(pcBody) : 0u;
  int iN = 0;

  if ((DM_FALSE == pstS->bClientInit) || (DM_TRUE == pstS->bClientClosing))
  {
    sess__close_all(pstS);
    return;
  }
  (void)bf_jbuf_init(&stResp, 0u, DM_MEM_TAG_SCENARIO);
  iN = snprintf(acHdr, sizeof(acHdr),
                "HTTP/1.1 %d %s\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: %zu\r\n"
                "Connection: close\r\n\r\n",
                iHttpStatus, (NULL != pcReason) ? pcReason : "Error", uBodyLen);
  if ((iN > 0) && ((size_t)iN < sizeof(acHdr)))
  {
    (void)bf_jbuf_append_n(&stResp, acHdr, (size_t)iN);
  }
  if (uBodyLen > 0u)
  {
    (void)bf_jbuf_append_n(&stResp, pcBody, uBodyLen);
  }
  if (stResp.uLen > 0u)
  {
    if (DM_OK != sess__write_stream(pstS, (dm_stream_st *)&pstS->stClient, stResp.pcBuf,
                                    stResp.uLen, DM_TRUE, DM_FALSE))
    {
      sess__close_all(pstS);
    }
  }
  else
  {
    sess__close_all(pstS);
  }
  bf_jbuf_fini(&stResp);
}

/* ==================== Upstream Slot Lookup & Chunk Decoder ==================== */

static bf_proxy_upstream_slot_st *sess__find_slot_by_id(dm_in int64 i64ID)
{
  bf_proxy_state_st *pstSt = bf__proxy_state();
  uint32 i = 0u;

  for (i = 0u; i < BF_PROXY_UPSTREAM_MAX; i++)
  {
    if ((DM_TRUE == pstSt->astUpstreams[i].bUsed) && (pstSt->astUpstreams[i].stPub.i64ID == i64ID))
    {
      return &pstSt->astUpstreams[i];
    }
  }
  return NULL;
}

/* ==================== Upstream Data Forwarding & Mid-Stream Abort ==================== */

static int sess__bridge_emit_cb(dm_in const char *pcSseBytes, dm_in size_t uLen, dm_io void *pvUser)
{
  proxy_sess_st *pstS = (proxy_sess_st *)pvUser;

  if ((NULL == pstS) || (DM_FALSE == pstS->bClientInit) || (DM_TRUE == pstS->bClientClosing))
  {
    return DM_IO;
  }
  return sess__write_stream(pstS, (dm_stream_st *)&pstS->stClient, pcSseBytes, uLen, DM_FALSE,
                            DM_FALSE);
}

static int sess__forward_payload(dm_io proxy_sess_st *pstS, dm_in const char *pcData,
                                 dm_in size_t uLen)
{
  if (0u == uLen)
  {
    return DM_OK;
  }
  pstS->u64UpBodyRecv += (uint64)uLen;
  if ((DM_TRUE == pstS->bBridgeActive) && (NULL != pstS->pstSseBridge))
  {
    return bf_proxy_bridge_sse_feed(pstS->pstSseBridge, pcData, uLen);
  }
  /* Zero-intervention transparent pass-through (+ D8 passive usage tail capture) */
  bf__proxy_tail_capture(pstS->acPassTail, sizeof(pstS->acPassTail), &pstS->uPassTailLen, pcData,
                         uLen);
  return sess__write_stream(pstS, (dm_stream_st *)&pstS->stClient, pcData, uLen, DM_FALSE,
                            DM_FALSE);
}

static int sess__forward_payload_cb(dm_io void *pvUser, dm_in const char *pcData, dm_in size_t uLen)
{
  return sess__forward_payload((proxy_sess_st *)pvUser, pcData, uLen);
}

static int sess__feed_up_body_raw(dm_io proxy_sess_st *pstS, dm_in const char *pcData,
                                  dm_in size_t uLen)
{
  if (DM_FALSE == pstS->bUpIsChunked)
  {
    return sess__forward_payload(pstS, pcData, uLen);
  }
  return bf__proxy_chunk_dec_feed(&pstS->stChunkDec, pcData, uLen, sess__forward_payload_cb, pstS);
}

static void sess__handle_mid_stream_abort(dm_io proxy_sess_st *pstS)
{
  bf_proxy_state_st *pstSt = bf__proxy_state();
  bf_proxy_upstream_slot_st *pstSlot = sess__find_slot_by_id(pstS->i64CurUpstreamID);
  int64 i64Now = bf_now_mono_ms();

  if (DM_TRUE == pstS->bFinished)
  {
    return;
  }
  pstS->bFinished = DM_TRUE;

  /* Hard rule: NEVER retry or failover after first byte sent to client! */
  pstSt->u64TotalMidStreamAborts++;
  pstSt->iLastErrCode = BF_PROXY_E_UPSTREAM_DOWN;
  pstS->bOwnsHalfOpen = DM_FALSE;
  bf__proxy_record_upstream_failure(pstSlot, BF_PROXY_E_UPSTREAM_DOWN, i64Now);
  bf__proxy_store_log_req_async(pstS->acCurVendor, pstS->i64CurUpstreamID, pstS->iUpStatus,
                                pstS->i64FirstByteMonoMs - pstS->i64ReqStartMonoMs,
                                i64Now - pstS->i64ReqStartMonoMs, BF_PROXY_E_UPSTREAM_DOWN);

  if ((DM_TRUE == pstS->bUpIsSse) || (DM_TRUE == pstS->bBridgeActive))
  {
    static const char acErrEv[] =
        "event: error\n"
        "data: {\"error\":{\"code\":-211001,\"name\":\"BF_PROXY_E_UPSTREAM_DOWN\","
        "\"mid_stream_abort\":true}}\n\n";
    if ((DM_TRUE == pstS->bClientInit) && (DM_FALSE == pstS->bClientClosing))
    {
      (void)sess__write_stream(pstS, (dm_stream_st *)&pstS->stClient, acErrEv, sizeof(acErrEv) - 1u,
                               DM_TRUE, DM_FALSE);
      sess__close_up(pstS, DM_FALSE);
      return;
    }
  }
  sess__close_all(pstS);
}

static void sess__handle_clean_complete(dm_io proxy_sess_st *pstS)
{
  int64 i64NowMono = bf_now_mono_ms();
  int64 i64NowWall = bf_now_utc_ms();

  if (DM_TRUE == pstS->bFinished)
  {
    return;
  }
  pstS->bFinished = DM_TRUE;

  if ((DM_TRUE == pstS->bBridgeActive) && (NULL != pstS->pstSseBridge))
  {
    bf_proxy_usage_ev_st stUsage;
    (void)bf_proxy_bridge_sse_finish(pstS->pstSseBridge);
    memset(&stUsage, 0, sizeof(stUsage));
    bf_proxy_bridge_sse_usage_get(pstS->pstSseBridge, &stUsage);
    stUsage.i64ProjID = pstS->i64ProjID;
    stUsage.i64UpstreamID = pstS->i64CurUpstreamID;
    bf_str_copy(stUsage.acVendor, sizeof(stUsage.acVendor), pstS->acCurVendor);
    if ('\0' == stUsage.acModel[0])
    {
      bf_str_copy(stUsage.acModel, sizeof(stUsage.acModel), pstS->acCurModel);
    }
    stUsage.i64StartMs = pstS->i64ReqStartWallMs;
    stUsage.i64FirstChunkMs = pstS->i64FirstByteWallMs;
    stUsage.i64EndMs = i64NowWall;
    if ((stUsage.i64InputTokens > 0) || (stUsage.i64OutputTokens > 0) ||
        (stUsage.i64CacheReadTokens > 0))
    {
      bf__proxy_emit_usage(&stUsage);
    }
  }
  else if (pstS->uPassTailLen > 0u)
  {
    bf_proxy_usage_ev_st stUsage;
    memset(&stUsage, 0, sizeof(stUsage));
    if (DM_TRUE ==
        bf__proxy_extract_passthrough_usage(pstS->acPassTail, pstS->uPassTailLen, &stUsage))
    {
      stUsage.i64ProjID = pstS->i64ProjID;
      stUsage.i64UpstreamID = pstS->i64CurUpstreamID;
      bf_str_copy(stUsage.acVendor, sizeof(stUsage.acVendor), pstS->acCurVendor);
      if ('\0' == stUsage.acModel[0])
      {
        bf_str_copy(stUsage.acModel, sizeof(stUsage.acModel), pstS->acCurModel);
      }
      stUsage.i64StartMs = pstS->i64ReqStartWallMs;
      stUsage.i64FirstChunkMs = pstS->i64FirstByteWallMs;
      stUsage.i64EndMs = i64NowWall;
      bf__proxy_emit_usage(&stUsage);
    }
  }

  bf__proxy_store_log_req_async(pstS->acCurVendor, pstS->i64CurUpstreamID, pstS->iUpStatus,
                                pstS->i64FirstByteMonoMs - pstS->i64ReqStartMonoMs,
                                i64NowMono - pstS->i64ReqStartMonoMs, DM_OK);
  sess__close_up(pstS, DM_FALSE);
  if (pstS->iPendingWrites > 0)
  {
    pstS->bCloseClientWhenIdle = DM_TRUE;
    return;
  }
  sess__close_all(pstS);
}

static void sess__fail_before_first_byte(dm_io proxy_sess_st *pstS, dm_in int iHttpStatus,
                                         dm_in int iErrCode)
{
  bf_proxy_state_st *pstSt = bf__proxy_state();
  bf_proxy_upstream_slot_st *pstSlot = sess__find_slot_by_id(pstS->i64CurUpstreamID);
  int64 i64Now = bf_now_mono_ms();

  pstS->bOwnsHalfOpen = DM_FALSE;
  bf__proxy_record_upstream_failure(pstSlot, iErrCode, i64Now);
  bf__proxy_store_log_req_async(pstS->acCurVendor, pstS->i64CurUpstreamID, iHttpStatus, 0,
                                i64Now - pstS->i64ReqStartMonoMs, iErrCode);

  if (pstS->u32FailoverHops < pstSt->stCfg.u32MaxFailoverHops)
  {
    pstS->u32FailoverHops++;
    pstSt->u64TotalFailovers++;
    sess__close_up(pstS, DM_TRUE);
    return;
  }

  pstSt->iLastErrCode = BF_PROXY_E_UPSTREAM_DOWN;
  sess__reply_json_and_close(pstS, 502, "Bad Gateway",
                             "{\"error\":{\"code\":-211001,\"name\":\"BF_PROXY_E_UPSTREAM_DOWN\","
                             "\"mid_stream_abort\":false}}");
}

static bool_t sess__parse_up_headers(dm_io proxy_sess_st *pstS, dm_in const char *pcHdr,
                                     dm_in size_t uHdrLen)
{
  bf_proxy_http_resp_hdr_st stR;

  if (DM_FALSE == bf__proxy_parse_up_headers(pcHdr, uHdrLen, &stR))
  {
    return DM_FALSE;
  }
  pstS->iUpStatus = stR.iStatus;
  bf_str_copy(pstS->acUpContentType, sizeof(pstS->acUpContentType), stR.acContentType);
  pstS->bUpHasContentLen = stR.bHasContentLen;
  pstS->u64UpContentLen = stR.u64ContentLen;
  pstS->bUpIsChunked = stR.bIsChunked;
  pstS->bUpIsSse = stR.bIsSse;
  return DM_TRUE;
}

static void sess__handle_up_status_and_headers(dm_io proxy_sess_st *pstS,
                                               dm_in const bf_proxy_state_st *pstSt,
                                               dm_in const char *pcData, dm_in size_t uLen)
{
  const char *pcSep = NULL;
  const char *pcRem = NULL;
  const char *pcCt = NULL;
  char acOutHdr[512];
  size_t uHdrBytes = 0u;
  size_t uRemBytes = 0u;
  int iN = 0;

  if (DM_OK != bf_jbuf_append_n(&pstS->stUpRx, pcData, uLen))
  {
    sess__fail_before_first_byte(pstS, 502, BF_PROXY_E_UPSTREAM_DOWN);
    return;
  }
  pcSep = strstr(pstS->stUpRx.pcBuf, "\r\n\r\n");
  if (NULL == pcSep)
  {
    if (pstS->stUpRx.uLen > BF_PROXY_HEADER_MAX)
    {
      sess__fail_before_first_byte(pstS, 502, BF_PROXY_E_UPSTREAM_DOWN);
    }
    return;
  }

  uHdrBytes = (size_t)(pcSep - pstS->stUpRx.pcBuf);
  if (DM_FALSE == sess__parse_up_headers(pstS, pstS->stUpRx.pcBuf, uHdrBytes))
  {
    sess__fail_before_first_byte(pstS, 502, BF_PROXY_E_UPSTREAM_DOWN);
    return;
  }
  pstS->bUpHeadDone = DM_TRUE;

  if (((429 == pstS->iUpStatus) && (DM_TRUE == pstSt->stCfg.bFailoverOn429)) ||
      ((pstS->iUpStatus >= 500) && (pstS->iUpStatus <= 599) &&
       (DM_TRUE == pstSt->stCfg.bFailoverOn5xx)))
  {
    sess__fail_before_first_byte(pstS, pstS->iUpStatus, BF_PROXY_E_UPSTREAM_DOWN);
    return;
  }

  pstS->bOwnsHalfOpen = DM_FALSE;
  bf__proxy_record_upstream_success(sess__find_slot_by_id(pstS->i64CurUpstreamID));
  pstS->i64FirstByteMonoMs = bf_now_mono_ms();
  pstS->i64FirstByteWallMs = bf_now_utc_ms();
  pstS->bFirstByteSent = DM_TRUE;

  pcCt = ('\0' != pstS->acUpContentType[0]) ? pstS->acUpContentType : "application/json";
  if (DM_TRUE == pstS->bBridgeActive)
  {
    pstS->bUpIsSse = DM_TRUE;
    pstS->pstSseBridge = bf_proxy_bridge_sse_create(pstS->eActiveBridge, pstS->acCurModel,
                                                    sess__bridge_emit_cb, pstS);
    iN = snprintf(acOutHdr, sizeof(acOutHdr),
                  "HTTP/1.1 200 OK\r\n"
                  "Content-Type: text/event-stream\r\n"
                  "Cache-Control: no-cache\r\n"
                  "Connection: close\r\n\r\n");
  }
  else if (DM_TRUE == pstS->bUpHasContentLen)
  {
    iN = snprintf(acOutHdr, sizeof(acOutHdr),
                  "HTTP/1.1 %d OK\r\n"
                  "Content-Type: %s\r\n"
                  "Content-Length: %llu\r\n"
                  "Connection: close\r\n\r\n",
                  pstS->iUpStatus, pcCt, (unsigned long long)pstS->u64UpContentLen);
  }
  else
  {
    iN = snprintf(acOutHdr, sizeof(acOutHdr),
                  "HTTP/1.1 %d OK\r\n"
                  "Content-Type: %s\r\n"
                  "Cache-Control: no-cache\r\n"
                  "Connection: close\r\n\r\n",
                  pstS->iUpStatus, pcCt);
  }
  if ((iN > 0) && ((size_t)iN < sizeof(acOutHdr)) &&
      (DM_OK != sess__write_stream(pstS, (dm_stream_st *)&pstS->stClient, acOutHdr, (size_t)iN,
                                   DM_FALSE, DM_FALSE)))
  {
    sess__close_all(pstS);
    return;
  }

  pcRem = pcSep + 4u;
  uRemBytes = pstS->stUpRx.uLen - (uHdrBytes + 4u);
  if ((uRemBytes > 0u) && (DM_OK != sess__feed_up_body_raw(pstS, pcRem, uRemBytes)))
  {
    sess__handle_mid_stream_abort(pstS);
    return;
  }
  pstS->stUpRx.uLen = 0u;
  if (((DM_TRUE == pstS->bUpHasContentLen) && (pstS->u64UpBodyRecv >= pstS->u64UpContentLen)) ||
      ((DM_TRUE == pstS->bUpIsChunked) && (3u == pstS->stChunkDec.u8State)))
  {
    sess__handle_clean_complete(pstS);
  }
}

static void sess__on_up_read(dm_io bf_proxy_tls_conn_st *pstConn, dm_in ssize_t nRead,
                             dm_in const char *pcData, dm_io void *pvUser)
{
  proxy_sess_st *pstS = (proxy_sess_st *)pvUser;
  bf_proxy_state_st *pstSt = bf__proxy_state();

  if ((NULL == pstS) || (DM_TRUE == pstS->bClosing) || (pstConn != pstS->pstUpConn))
  {
    return;
  }
  if (nRead < 0)
  {
    pstS->pstUpConn = NULL;
    if (DM_FALSE == pstS->bFirstByteSent)
    {
      sess__fail_before_first_byte(pstS, 502, BF_PROXY_E_UPSTREAM_DOWN);
      return;
    }
    if ((DM_EOF == nRead) &&
        ((DM_FALSE == pstS->bUpHasContentLen) || (pstS->u64UpBodyRecv >= pstS->u64UpContentLen)) &&
        ((DM_FALSE == pstS->bUpIsChunked) || (3u == pstS->stChunkDec.u8State)))
    {
      sess__handle_clean_complete(pstS);
    }
    else
    {
      sess__handle_mid_stream_abort(pstS);
    }
    return;
  }
  if ((0 == nRead) || (NULL == pcData))
  {
    return;
  }
  if (DM_FALSE == pstS->bUpHeadDone)
  {
    sess__handle_up_status_and_headers(pstS, pstSt, pcData, (size_t)nRead);
    return;
  }

  /* Streaming body bytes after response headers */
  if (DM_OK != sess__feed_up_body_raw(pstS, pcData, (size_t)nRead))
  {
    sess__handle_mid_stream_abort(pstS);
    return;
  }
  if (((DM_TRUE == pstS->bUpHasContentLen) && (pstS->u64UpBodyRecv >= pstS->u64UpContentLen)) ||
      ((DM_TRUE == pstS->bUpIsChunked) && (3u == pstS->stChunkDec.u8State)))
  {
    sess__handle_clean_complete(pstS);
  }
}

static void sess__on_up_data(dm_io bf_proxy_tls_conn_st *pstConn, dm_in const char *pcData,
                             dm_in size_t uLen, dm_io void *pvUser)
{
  sess__on_up_read(pstConn, (ssize_t)uLen, pcData, pvUser);
}

static void sess__on_up_close(dm_io bf_proxy_tls_conn_st *pstConn, dm_in int iRc,
                              dm_io void *pvUser)
{
  sess__on_up_read(pstConn, (ssize_t)((iRc < 0) ? iRc : DM_IO), NULL, pvUser);
}

/* ==================== Upstream Connect & Request Serialization ==================== */

static void sess__on_up_ready(dm_io bf_proxy_tls_conn_st *pstConn, dm_in int iStatus,
                              dm_in const char *pcResolvedIp, dm_in const char *pcTlsVer,
                              dm_in const char *pcErrMsg, dm_io void *pvUser)
{
  proxy_sess_st *pstS = (proxy_sess_st *)pvUser;
  bf_proxy_state_st *pstSt = bf__proxy_state();
  bf_proxy_upstream_slot_st *pstSlot = NULL;
  bf_proxy_url_parts_st stUrl;
  char acOutPath[(BF_PROXY_PATH_MAX * 3u) + 4u];
  char acMappedModel[128];
  char *pcBodyToSend = NULL;
  size_t uBodyLen = 0u;
  bool_t bBodyOwned = DM_FALSE;
  bf_jbuf_st stWire;
  int iRc = DM_OK;

  (void)pcResolvedIp;
  (void)pcTlsVer;
  (void)pcErrMsg;
  if ((NULL == pstS) || (DM_TRUE == pstS->bClosing) || (pstConn != pstS->pstUpConn))
  {
    return;
  }
  if (DM_OK != iStatus)
  {
    pstS->pstUpConn = NULL;
    sess__fail_before_first_byte(pstS, 502, BF_PROXY_E_UPSTREAM_DOWN);
    return;
  }

  pstSlot = sess__find_slot_by_id(pstS->i64CurUpstreamID);
  if ((NULL == pstSlot) || (DM_OK != bf__proxy_parse_url(pstSlot->stPub.acBaseUrl, &stUrl)))
  {
    sess__fail_before_first_byte(pstS, 502, BF_PROXY_E_UPSTREAM_DOWN);
    return;
  }

  pstS->bBridgeActive = (DM_TRUE == pstSt->stCfg.bProtocolBridgeOn) &&
                        (BF_PROXY_BRIDGE_NONE != pstSlot->stPub.eBridgeMode);
  pstS->eActiveBridge = pstSlot->stPub.eBridgeMode;
  acOutPath[0] = '\0';
  acMappedModel[0] = '\0';

  if (DM_TRUE == pstS->bBridgeActive)
  {
    iRc = bf_proxy_bridge_req_translate(
        pstSlot->stPub.eBridgeMode, pstS->acReqPath,
        (NULL != pstS->stReqBody.pcBuf) ? pstS->stReqBody.pcBuf : "{}", pstS->stReqBody.uLen,
        pstSlot->stPub.acModelMapJson, acOutPath, sizeof(acOutPath), &pcBodyToSend, &uBodyLen,
        acMappedModel, sizeof(acMappedModel));
    if (DM_OK != iRc)
    {
      char acErr[96];
      (void)snprintf(acErr, sizeof(acErr),
                     "{\"error\":{\"code\":%d,\"message\":\"bridge translate failed\"}}",
                     DM_JSON_SYNTAX);
      sess__reply_json_and_close(pstS, 400, "Bad Request", acErr);
      return;
    }
    bBodyOwned = DM_TRUE;
    bf_str_copy(pstS->acCurModel, sizeof(pstS->acCurModel), acMappedModel);
  }
  else
  {
    char *pcRewritten = NULL;
    size_t uRewrittenLen = 0u;
    if (DM_OK != bf__proxy_join_upstream_path(stUrl.acBasePath, pstS->acReqPath, pstS->acReqQuery,
                                              acOutPath, sizeof(acOutPath)))
    {
      sess__reply_json_and_close(pstS, 400, "Bad Request",
                                 "{\"error\":{\"code\":-100001,\"message\":\"path join failed\"}}");
      return;
    }
    if ((0 == bf__proxy_strcasecmp(pstS->acMethod, "POST")) && (NULL != pstS->stReqBody.pcBuf) &&
        (pstS->stReqBody.uLen > 0u))
    {
      iRc = bf__proxy_rewrite_passthrough_model(
          pstS->stReqBody.pcBuf, pstS->stReqBody.uLen, pstSlot->stPub.acModelMapJson, &pcRewritten,
          &uRewrittenLen, acMappedModel, sizeof(acMappedModel));
      if (DM_OK != iRc)
      {
        sess__reply_json_and_close(
            pstS, 400, "Bad Request",
            "{\"error\":{\"code\":-100001,\"message\":\"invalid model id\"}}");
        return;
      }
      if ('\0' != acMappedModel[0])
        bf_str_copy(pstS->acCurModel, sizeof(pstS->acCurModel), acMappedModel);
    }
    pcBodyToSend = (NULL != pcRewritten) ? pcRewritten : pstS->stReqBody.pcBuf;
    uBodyLen = (NULL != pcRewritten) ? uRewrittenLen : pstS->stReqBody.uLen;
    bBodyOwned = (NULL != pcRewritten) ? DM_TRUE : DM_FALSE;
  }

  if ((DM_FALSE == bf__proxy_is_safe_http_target(('\0' != acOutPath[0]) ? acOutPath : "/")) ||
      ((DM_TRUE == pstS->bBridgeActive) && ('\0' != stUrl.acBasePath[0]) &&
       (DM_FALSE == bf__proxy_is_safe_http_target(stUrl.acBasePath))))
  {
    if (DM_TRUE == bBodyOwned)
      dm_free_tag(pcBodyToSend);
    sess__reply_json_and_close(
        pstS, 400, "Bad Request",
        "{\"error\":{\"code\":-100001,\"message\":\"unsafe request target\"}}");
    return;
  }

  (void)bf_jbuf_init(&stWire, 0u, DM_MEM_TAG_SCENARIO);
  {
    bf_proxy_wire_extra_st stEx;
    stEx.pstFwd = &pstS->stFwdHdrs;
    stEx.bIsAnthropicCompat = bf__proxy_is_anthropic_compat(&pstSlot->stPub);
    iRc = bf__proxy_build_up_wire_req_ex(
        pstS->acMethod, acOutPath, &stUrl, pstS->bBridgeActive, pstS->acReqContentType,
        pstSlot->stPub.eAuthMode, pstSlot->acSecretPlain, pcBodyToSend, uBodyLen, &stEx, &stWire);
  }
  if (DM_TRUE == bBodyOwned)
    dm_free_tag(pcBodyToSend);

  if (DM_OK != iRc)
  {
    if (NULL != stWire.pcBuf)
    {
      dm_crypto_zero(stWire.pcBuf, stWire.uLen);
    }
    bf_jbuf_fini(&stWire);
    sess__fail_before_first_byte(pstS, 502, BF_PROXY_E_UPSTREAM_DOWN);
    return;
  }

  iRc = bf_proxy_tls_write(pstConn, stWire.pcBuf, stWire.uLen, DM_TRUE);
  dm_crypto_zero(stWire.pcBuf, stWire.uLen);
  bf_jbuf_fini(&stWire);
  if ((DM_OK != iRc) && (DM_FALSE == pstS->bClosing) && (pstConn == pstS->pstUpConn))
  {
    sess__fail_before_first_byte(pstS, 502, BF_PROXY_E_UPSTREAM_DOWN);
  }
}

static void sess__start_next_upstream(dm_io proxy_sess_st *pstS)
{
  bf_proxy_state_st *pstSt = bf__proxy_state();
  bf_proxy_upstream_slot_st *pstSlot = NULL;
  bf_proxy_url_parts_st stUrl;
  int64 i64Now = bf_now_mono_ms();

  int iFailHttp = 502;
  if (DM_TRUE == pstS->bClosing)
    return;

  pstSlot = bf__proxy_pick_upstream_routed(&pstS->stRoute, pstS->acVendorHint, pstS->ai64TriedIds,
                                           pstS->u32TriedCount, i64Now, &iFailHttp);
  if (NULL == pstSlot)
  {
    const char *pcReason =
        (400 == iFailHttp)
            ? "Bad Request"
            : ((404 == iFailHttp) ? "Not Found"
                                  : ((503 == iFailHttp) ? "Service Unavailable" : "Bad Gateway"));
    pstSt->iLastErrCode = BF_PROXY_E_UPSTREAM_DOWN;
    sess__reply_json_and_close(pstS, iFailHttp, pcReason,
                               "{\"error\":{\"code\":-211001,\"name\":\"BF_PROXY_E_UPSTREAM_DOWN\","
                               "\"mid_stream_abort\":false}}");
    return;
  }

  if (pstS->u32TriedCount < BF_PROXY_UPSTREAM_MAX)
  {
    pstS->ai64TriedIds[pstS->u32TriedCount++] = pstSlot->stPub.i64ID;
  }
  pstS->i64CurUpstreamID = pstSlot->stPub.i64ID;
  pstS->bOwnsHalfOpen = (BF_PROXY_CB_HALF_OPEN == pstSlot->stPub.eCbState) ? DM_TRUE : DM_FALSE;
  bf_str_copy(pstS->acCurVendor, sizeof(pstS->acCurVendor), pstSlot->stPub.acVendor);

  pstS->bUpHeadDone = DM_FALSE;
  pstS->stUpRx.uLen = 0u;
  pstS->u64UpBodyRecv = 0u;
  bf__proxy_chunk_dec_reset(&pstS->stChunkDec);
  if (NULL != pstS->pstSseBridge)
  {
    bf_proxy_bridge_sse_destroy(pstS->pstSseBridge);
    pstS->pstSseBridge = NULL;
  }

  if (DM_OK != bf__proxy_parse_url(pstSlot->stPub.acBaseUrl, &stUrl))
  {
    sess__fail_before_first_byte(pstS, 502, BF_PROXY_E_UPSTREAM_DOWN);
    return;
  }

  pstS->pstUpConn = bf_proxy_tls_dial(&stUrl, pstSlot->stPub.bAllowSelfSigned, sess__on_up_ready,
                                      sess__on_up_data, sess__on_up_close, pstS);
  if (NULL == pstS->pstUpConn)
  {
    sess__fail_before_first_byte(pstS, 502, BF_PROXY_E_UPSTREAM_DOWN);
  }
}

/* ==================== Client HTTP Request Parser ==================== */

static bool_t sess__parse_client_headers(dm_io proxy_sess_st *pstS, dm_in const char *pcHdr,
                                         dm_in size_t uHdrLen)
{
  bf_proxy_http_req_hdr_st stH;

  if (DM_FALSE == bf__proxy_parse_client_headers(pcHdr, uHdrLen, &stH))
  {
    dm_crypto_zero(&stH, sizeof(stH));
    return DM_FALSE;
  }
  bf_str_copy(pstS->acMethod, sizeof(pstS->acMethod), stH.acMethod);
  bf_str_copy(pstS->acReqPath, sizeof(pstS->acReqPath), stH.acPath);
  bf_str_copy(pstS->acReqQuery, sizeof(pstS->acReqQuery), stH.acQuery);
  bf_str_copy(pstS->acReqContentType, sizeof(pstS->acReqContentType), stH.acContentType);
  bf_str_copy(pstS->acVendorHint, sizeof(pstS->acVendorHint), stH.acVendorHint);
  pstS->i64ProjID = stH.i64ProjID;
  bf_str_copy(pstS->acInToken, sizeof(pstS->acInToken), stH.acInToken);
  pstS->u64ReqContentLen = stH.u64ContentLen;
  pstS->bReqChunked = stH.bChunked;
  pstS->bReqUnsupportedTe = stH.bUnsupportedTe;
  pstS->stFwdHdrs = stH.stFwd;
  dm_crypto_zero(&stH, sizeof(stH));
  return DM_TRUE;
}

static void sess__dispatch_request(dm_io proxy_sess_st *pstS)
{
  bf_proxy_state_st *pstSt = bf__proxy_state();
  bool_t bTokenOk = DM_FALSE;

  if (DM_TRUE == pstS->bReqDispatched)
  {
    return;
  }
  pstS->bReqDispatched = DM_TRUE;
  pstSt->u64TotalRequests++;

  /* 1. Constant-time bfprx_ token verification (401 on missing/mismatch) */
  if (BF_PROXY_TOKEN_LEN == strlen(pstS->acInToken))
  {
    bTokenOk = dm_crypto_const_eq(pstS->acInToken, pstSt->acToken, BF_PROXY_TOKEN_LEN);
  }
  dm_crypto_zero(pstS->acInToken, sizeof(pstS->acInToken));
  if ((NULL != pstS->stClientRx.pcBuf) && (pstS->stClientRx.uLen > 0u))
  {
    dm_crypto_zero(pstS->stClientRx.pcBuf, pstS->stClientRx.uLen);
    pstS->stClientRx.uLen = 0u;
  }
  if (DM_FALSE == bTokenOk)
  {
    pstSt->u64TotalAuthRejects++;
    sess__reply_json_and_close(
        pstS, 401, "Unauthorized",
        "{\"error\":{\"code\":401,\"message\":\"invalid or missing bfprx_ proxy token\"}}");
    return;
  }

  /* 2. Budget guardrail check (-211003) */
  if (DM_TRUE == bf__proxy_check_budget_blocked(pstS->i64ProjID))
  {
    pstSt->u64TotalBudgetRejects++;
    pstSt->iLastErrCode = BF_PROXY_E_BUDGET_EXCEEDED;
    sess__reply_json_and_close(
        pstS, 429, "Too Many Requests",
        "{\"error\":{\"code\":-211003,\"name\":\"BF_PROXY_E_BUDGET_EXCEEDED\","
        "\"message\":\"budget limit exceeded\"}}");
    return;
  }

  /* 3. GAP-B3 prefix routing & traversal guard */
  if (DM_OK != bf__proxy_parse_route_prefix(pstS->acReqPath, &pstS->stRoute))
  {
    sess__reply_json_and_close(
        pstS, 400, "Bad Request",
        "{\"error\":{\"code\":-100001,\"message\":\"invalid proxy route prefix\"}}");
    return;
  }
  bf_str_copy(pstS->acReqPath, sizeof(pstS->acReqPath), pstS->stRoute.acInnerPath);
  pstS->i64ReqStartMonoMs = bf_now_mono_ms();
  pstS->i64ReqStartWallMs = bf_now_utc_ms();
  sess__start_next_upstream(pstS);
}

static void sess__on_client_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSuggested,
                                  dm_out dm_buf_st *pstBuf)
{
  size_t uSz = (uSuggested > 16384u) ? 16384u : ((uSuggested < 4096u) ? 4096u : uSuggested);
  (void)pstH;
  pstBuf->base = (char *)dm_malloc_tag(uSz, DM_MEM_TAG_SCENARIO);
  pstBuf->len = (NULL != pstBuf->base) ? (uint32)uSz : 0u;
}

static void sess__on_client_read(dm_io dm_stream_st *pstStream, dm_in ssize_t nRead,
                                 dm_in const dm_buf_st *pstBuf)
{
  proxy_sess_st *pstS = (proxy_sess_st *)dm_handle_get_data((dm_handle_st *)pstStream);

  if ((NULL == pstS) || (DM_TRUE == pstS->bClosing))
  {
    if (NULL != pstBuf->base)
    {
      dm_free_tag(pstBuf->base);
    }
    return;
  }
  if (nRead < 0)
  {
    if (NULL != pstBuf->base)
    {
      dm_free_tag(pstBuf->base);
    }
    sess__close_all(pstS);
    return;
  }
  if (0 == nRead)
  {
    if (NULL != pstBuf->base)
    {
      dm_free_tag(pstBuf->base);
    }
    return;
  }
  /* Keep read active after dispatch solely to detect client disconnect (EOF/RST) */
  if (DM_TRUE == pstS->bReqDispatched)
  {
    if (NULL != pstBuf->base)
    {
      dm_free_tag(pstBuf->base);
    }
    return;
  }

  if (DM_OK != bf_jbuf_append_n(&pstS->stClientRx, pstBuf->base, (size_t)nRead))
  {
    dm_free_tag(pstBuf->base);
    sess__reply_json_and_close(pstS, 500, "Internal Server Error",
                               "{\"error\":{\"message\":\"alloc failed\"}}");
    return;
  }
  dm_free_tag(pstBuf->base);

  if (DM_FALSE == pstS->bReqHeadDone)
  {
    const char *pcSep = strstr(pstS->stClientRx.pcBuf, "\r\n\r\n");
    if (NULL == pcSep)
    {
      if (pstS->stClientRx.uLen > BF_PROXY_HEADER_MAX)
      {
        sess__reply_json_and_close(pstS, 431, "Header Too Large",
                                   "{\"error\":{\"message\":\"header too large\"}}");
      }
      return;
    }
    pstS->uReqHeadEnd = (size_t)(pcSep - pstS->stClientRx.pcBuf) + 4u;
    if (DM_FALSE ==
        sess__parse_client_headers(pstS, pstS->stClientRx.pcBuf, pstS->uReqHeadEnd - 4u))
    {
      sess__reply_json_and_close(pstS, 400, "Bad Request",
                                 "{\"error\":{\"message\":\"malformed http request\"}}");
      return;
    }
    if (DM_TRUE == pstS->bReqUnsupportedTe)
    {
      sess__reply_json_and_close(pstS, 501, "Not Implemented",
                                 "{\"error\":{\"message\":\"unsupported transfer-encoding\"}}");
      return;
    }
    if (pstS->u64ReqContentLen > BF_PROXY_MAX_REQ_BODY_BYTES)
    {
      sess__reply_json_and_close(pstS, 413, "Payload Too Large",
                                 "{\"error\":{\"message\":\"request body exceeds 16MiB\"}}");
      return;
    }
    pstS->bReqHeadDone = DM_TRUE;
  }

  if (DM_FALSE == pstS->bReqDispatched)
  {
    size_t uHaveBody = pstS->stClientRx.uLen - pstS->uReqHeadEnd;
    if (DM_TRUE == pstS->bReqChunked)
    {
      int iDec = bf__proxy_chunk_decode_buf(pstS->stClientRx.pcBuf + pstS->uReqHeadEnd, uHaveBody,
                                            BF_PROXY_MAX_REQ_BODY_BYTES, &pstS->stReqBody);
      if (DM_OVERFLOW == iDec)
      {
        sess__reply_json_and_close(pstS, 413, "Payload Too Large",
                                   "{\"error\":{\"message\":\"chunked body exceeds 16MiB\"}}");
        return;
      }
      if (iDec < 0)
      {
        sess__reply_json_and_close(pstS, 400, "Bad Request",
                                   "{\"error\":{\"message\":\"malformed chunked request\"}}");
        return;
      }
      if (1 == iDec)
      {
        sess__dispatch_request(pstS);
      }
    }
    else if (uHaveBody >= (size_t)pstS->u64ReqContentLen)
    {
      if (pstS->u64ReqContentLen > 0u)
      {
        if (DM_OK != bf_jbuf_append_n(&pstS->stReqBody, pstS->stClientRx.pcBuf + pstS->uReqHeadEnd,
                                      (size_t)pstS->u64ReqContentLen))
        {
          sess__reply_json_and_close(pstS, 500, "Internal Server Error",
                                     "{\"error\":{\"message\":\"alloc failed\"}}");
          return;
        }
      }
      sess__dispatch_request(pstS);
    }
  }
}

static void http__on_dl_due(dm_io void *pvUser)
{
  proxy_sess_st *apstDue[64];
  uint32 u32Due = 0u;
  uint32 u32I = 0u;
  uint64 u64Now = (uint64)bf_now_mono_ms();
  proxy_sess_st *pstCur = (proxy_sess_st *)bf__proxy_state()->pvActiveSessions;

  (void)pvUser;
  while ((NULL != pstCur) && (u32Due < 64u))
  {
    if ((DM_FALSE == pstCur->bClosing) && (pstCur->u64DeadlineMonoMs > 0u) &&
        ((int64)(u64Now - pstCur->u64DeadlineMonoMs) >= 0))
    {
      pstCur->u64DeadlineMonoMs = 0u;
      apstDue[u32Due++] = pstCur;
    }
    pstCur = pstCur->pstNext;
  }
  for (u32I = 0u; u32I < u32Due; u32I++)
  {
    proxy_sess_st *pstS = apstDue[u32I];
    if (DM_TRUE == pstS->bClosing)
    {
      continue;
    }
    /* P0-1: unauthenticated/undispatched timeout returns 408, never touches upstreams */
    if (DM_FALSE == pstS->bReqDispatched)
    {
      sess__reply_json_and_close(pstS, 408, "Request Timeout",
                                 "{\"error\":{\"code\":408,\"message\":\"request timeout\"}}");
    }
    else if (DM_TRUE == pstS->bFirstByteSent)
    {
      sess__handle_mid_stream_abort(pstS);
    }
    else
    {
      sess__fail_before_first_byte(pstS, 504, BF_PROXY_E_UPSTREAM_DOWN);
    }
  }
  http__dl_rearm();
}

/* ==================== Listener Accept & Start/Stop ==================== */

static void http__on_accept(dm_io dm_stream_st *pstServer, dm_in int iStatus)
{
  bf_proxy_state_st *pstSt = bf__proxy_state();
  proxy_sess_st *pstS = NULL;

  if ((0 != iStatus) || (DM_TRUE == pstSt->bStopping))
  {
    return;
  }
  pstS = (proxy_sess_st *)dm_calloc_tag(1u, sizeof(*pstS), DM_MEM_TAG_SCENARIO);
  if (NULL == pstS)
  {
    return;
  }
  (void)bf_jbuf_init(&pstS->stClientRx, 0u, DM_MEM_TAG_SCENARIO);
  (void)bf_jbuf_init(&pstS->stReqBody, 0u, DM_MEM_TAG_SCENARIO);
  (void)bf_jbuf_init(&pstS->stUpRx, 0u, DM_MEM_TAG_SCENARIO);
  (void)bf_jbuf_init(&pstS->stChunkDec.stLine, 0u, DM_MEM_TAG_SCENARIO);

  if (0 != dm_tcp_init(dm_default_loop(), &pstS->stClient))
  {
    dm_free_tag(pstS);
    return;
  }
  pstS->bClientInit = DM_TRUE;
  pstS->iOpenHandles = 1;
  dm_handle_set_data((dm_handle_st *)&pstS->stClient, pstS);

  /* Link into active session list */
  {
    proxy_sess_st *pstOldHead = (proxy_sess_st *)pstSt->pvActiveSessions;
    pstS->pstNext = pstOldHead;
    if (NULL != pstOldHead)
    {
      pstOldHead->pstPrev = pstS;
    }
    pstSt->pvActiveSessions = pstS;
    pstSt->u32ActiveSessions++;
  }

  if (0 != dm_accept(pstServer, (dm_stream_st *)&pstS->stClient))
  {
    sess__close_all(pstS);
    return;
  }

  {
    uint32 u32Tmo = (pstSt->stHooks.u32ReqTimeoutMs > 0u) ? pstSt->stHooks.u32ReqTimeoutMs
                                                          : BF_PROXY_UPSTREAM_TIMEOUT_MS;
    pstS->u64DeadlineMonoMs = (uint64)bf_now_mono_ms() + (uint64)u32Tmo;
    http__dl_rearm();
  }

  if (0 !=
      dm_read_start((dm_stream_st *)&pstS->stClient, sess__on_client_alloc, sess__on_client_read))
  {
    sess__close_all(pstS);
  }
}

static void http__on_listen_close(dm_io dm_handle_st *pstH)
{
  bf_proxy_state_st *pstSt = bf__proxy_state();
  if ((dm_tcp_st *)pstH == pstSt->pstListenTcp)
  {
    pstSt->pstListenTcp = NULL;
    pstSt->bListenerClosing = DM_FALSE;
  }
  dm_free_tag(pstH);
}

int bf__proxy_http_start(dm_io bf_proxy_state_st *pstSt, dm_in uint16 u16Port)
{
  dm_tcp_st *pstTcp = NULL;
  struct sockaddr_in stAddr;
  struct sockaddr_storage stBound;
  int iAddrLen = (int)sizeof(stBound);
  int iRc = 0;

  if (NULL == pstSt)
  {
    return DM_INVALID;
  }
  if (DM_TRUE == pstSt->bListening)
  {
    return DM_OK;
  }

  pstTcp = (dm_tcp_st *)dm_calloc_tag(1u, sizeof(*pstTcp), DM_MEM_TAG_UV_TCP);
  if (NULL == pstTcp)
  {
    return DM_ALLOC;
  }
  iRc = dm_tcp_init(dm_default_loop(), pstTcp);
  if (0 != iRc)
  {
    dm_free_tag(pstTcp);
    return DM_IO;
  }

  memset(&stAddr, 0, sizeof(stAddr));
  iRc = dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  if (0 == iRc)
  {
    iRc = dm_tcp_bind(pstTcp, (const struct sockaddr *)&stAddr, 0u);
  }
  if (0 == iRc)
  {
    iRc = dm_listen((dm_stream_st *)pstTcp, 64, http__on_accept);
  }
  if (0 != iRc)
  {
    dm_close((dm_handle_st *)pstTcp, http__on_listen_close);
    return DM_IO;
  }

  memset(&stBound, 0, sizeof(stBound));
  if (0 == dm_tcp_getsockname(pstTcp, (struct sockaddr *)&stBound, &iAddrLen))
  {
    const struct sockaddr_in *pstIn = (const struct sockaddr_in *)&stBound;
    pstSt->u16BoundPort = (uint16)dm_frame_rd16((const uint8 *)&pstIn->sin_port);
  }
  else
  {
    pstSt->u16BoundPort = u16Port;
  }

  pstSt->pstListenTcp = pstTcp;
  pstSt->bListening = DM_TRUE;
  pstSt->bListenerClosing = DM_FALSE;
  bf_sched_deadline_init(&g_stProxyHttpDl, http__on_dl_due, NULL);
  return DM_OK;
}

void bf__proxy_http_stop(dm_io bf_proxy_state_st *pstSt)
{
  proxy_sess_st *pstCur = NULL;
  uint32 u32Spin = 0u;

  if (NULL == pstSt)
  {
    return;
  }

  bf_sched_deadline_fini(&g_stProxyHttpDl);
  pstCur = (proxy_sess_st *)pstSt->pvActiveSessions;
  while (NULL != pstCur)
  {
    proxy_sess_st *pstNext = pstCur->pstNext;
    sess__close_all(pstCur);
    pstCur = pstNext;
  }

  if ((NULL != pstSt->pstListenTcp) && (DM_FALSE == pstSt->bListenerClosing))
  {
    pstSt->bListenerClosing = DM_TRUE;
    pstSt->bListening = DM_FALSE;
    dm_close((dm_handle_st *)pstSt->pstListenTcp, http__on_listen_close);
  }
  pstSt->bListening = DM_FALSE;
  pstSt->u16BoundPort = 0u;

  /* Pump loop briefly so closed handles release memory cleanly before fini returns */
  for (u32Spin = 0u;
       (u32Spin < 64u) && ((pstSt->u32ActiveSessions > 0u) || (DM_TRUE == pstSt->bListenerClosing));
       u32Spin++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}
