/**
 ******************************************************************************
 * @file    bf_rpc_preview_lb_client.c
 * @brief   BF-1031 零 SSRF 回环 URL/路径校验器与共享异步 127.0.0.1/::1 TCP HTTP 客户端。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.prev_lb"

#include "api/mcp_server/bf_api_mcp.h"
#include "bf_rpc_preview_proxy_priv.h"
#include "biz/tool/bf_biz_tool_plugin.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm/crypto.h>

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_LB_ACTIVE_MAX 32u
#define BF_LB_PROXY_TIMEOUT_MS 15000u

typedef struct bf__lb_tcp_ctx
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  uint64 u64DeadlineMonoMs;
  size_t uMaxRespBytes;
  bool_t bIsHead;
  bool_t bDone;
  int iHandles;
  char *pcReq;
  size_t uReqLen;
  uint8 *pu8Resp;
  size_t uRespLen;
  size_t uRespCap;
  bf__lb_exec_done_cb pfDone;
  void *pvUser;
} bf__lb_tcp_ctx_st;

static bf__lb_tcp_ctx_st *g_apstLbActive[BF_LB_ACTIVE_MAX];
static bf_sched_deadline_st g_stLbDl;

/* ======================== 安全校验与 URL 解析 ======================== */

bool_t bf__lb_ieq_n(dm_in const char *pcA, dm_in const char *pcB, dm_in size_t uN)
{
  size_t uI = 0u;
  for (uI = 0u; uI < uN; uI++)
  {
    if (bf_ascii_lower(pcA[uI]) != bf_ascii_lower(pcB[uI]))
      return DM_FALSE;
  }
  return DM_TRUE;
}

bool_t bf__lb_hdr_ok(dm_in const char *pcV)
{
  if ((NULL == pcV) || ('\0' == *pcV))
    return DM_FALSE;
  for (; '\0' != *pcV; pcV++)
  {
    if (((unsigned char)*pcV < 0x20u) || (0x7Fu == (unsigned char)*pcV))
      return DM_FALSE;
  }
  return DM_TRUE;
}

bool_t bf__lb_query_ok(dm_in const char *pcQ)
{
  if ((NULL == pcQ) || ('\0' == *pcQ))
    return DM_FALSE;
  for (; '\0' != *pcQ; pcQ++)
  {
    unsigned char uc = (unsigned char)*pcQ;
    if ((uc <= 0x20u) || (uc >= 0x7Fu) || ('#' == *pcQ))
      return DM_FALSE;
  }
  return DM_TRUE;
}

bool_t bf__lb_method_allowed(dm_in const char *pcM)
{
  if ((NULL == pcM) || ('\0' == pcM[0]))
    return DM_FALSE;
  return ((0 == strcmp(pcM, "GET")) || (0 == strcmp(pcM, "HEAD")) || (0 == strcmp(pcM, "POST")) ||
          (0 == strcmp(pcM, "PUT")) || (0 == strcmp(pcM, "DELETE")) || (0 == strcmp(pcM, "PATCH")))
             ? DM_TRUE
             : DM_FALSE;
}

bool_t bf__lb_port_is_blocked(dm_in uint16 u16Port)
{
  uint16 u16BoundHttp = dm_http_last_bound_port();
  uint16 u16SyncPort = bf_svc_sync_transport_port();
  uint16 u16McpPort = bf_api_mcp_port();
  if (0u == u16Port)
    return DM_TRUE;
  if ((0u != g_stLocalRpc.stOpt.u16HttpPort) && (u16Port == g_stLocalRpc.stOpt.u16HttpPort))
    return DM_TRUE;
  if ((0u != u16BoundHttp) && (u16Port == u16BoundHttp))
    return DM_TRUE;
  if ((0u != g_stLocalRpc.stOpt.u16TcpPort) && (u16Port == g_stLocalRpc.stOpt.u16TcpPort))
    return DM_TRUE;
  if ((0u != u16SyncPort) && (u16Port == u16SyncPort))
    return DM_TRUE;
  if ((0u != u16McpPort) && (u16Port == u16McpPort))
    return DM_TRUE;
  if (DM_TRUE == bf_biz_tool_plugin_is_port_in_use(u16Port))
    return DM_TRUE;
  return DM_FALSE;
}

bool_t bf__lb_subpath_is_safe(dm_in const char *pcSub)
{
  size_t uLen = 0u, uI = 0u, uSegStart = 0u;
  if (NULL == pcSub)
    return DM_TRUE;
  uLen = strlen(pcSub);
  for (uI = 0u; uI <= uLen; uI++)
  {
    if (uI < uLen)
    {
      unsigned char uc = (unsigned char)pcSub[uI];
      if ((uc < 0x20u) || (0x7Fu == uc) || ('\\' == pcSub[uI]) || (' ' == pcSub[uI]))
        return DM_FALSE;
      if (('%' == pcSub[uI]) && ((uI + 2u) < uLen))
      {
        char c1 = bf_ascii_lower(pcSub[uI + 1u]);
        char c2 = bf_ascii_lower(pcSub[uI + 2u]);
        if ((('2' == c1) && (('e' == c2) || ('f' == c2))) || (('5' == c1) && ('c' == c2)) ||
            (('0' == c1) && ('0' == c2)))
          return DM_FALSE;
      }
    }
    if ((uI == uLen) || ('/' == pcSub[uI]))
    {
      if ((2u == (uI - uSegStart)) && ('.' == pcSub[uSegStart]) && ('.' == pcSub[uSegStart + 1u]))
        return DM_FALSE;
      uSegStart = uI + 1u;
    }
  }
  return DM_TRUE;
}

static bool_t bf__lb_parse_port_slice(dm_in const char *pcS, dm_in size_t uLen,
                                      dm_out uint16 *pu16Out)
{
  uint32 u32Val = 0u;
  size_t uI = 0u;
  if ((0u == uLen) || (uLen > 5u) || (NULL == pu16Out))
    return DM_FALSE;
  for (uI = 0u; uI < uLen; uI++)
  {
    if ((pcS[uI] < '0') || (pcS[uI] > '9'))
      return DM_FALSE;
    u32Val = (u32Val * 10u) + (uint32)(pcS[uI] - '0');
    if (u32Val > 65535u)
      return DM_FALSE;
  }
  if (0u == u32Val)
    return DM_FALSE;
  *pu16Out = (uint16)u32Val;
  return DM_TRUE;
}

int bf__lb_parse_target_url(dm_in const char *pcUrl, dm_out bf__lb_parsed_url_st *pstOut)
{
  const char *pcAuth = NULL, *pcAuthEnd = NULL, *pcRest = NULL, *pcQ = NULL, *pcHash = NULL;
  size_t uAuthLen = 0u, uI = 0u;
  uint16 u16Port = 0u;

  if ((NULL == pcUrl) || ('\0' == pcUrl[0]) || (NULL == pstOut))
    return DM_INVALID;
  memset(pstOut, 0, sizeof(*pstOut));
  if ((strlen(pcUrl) < 8u) || (DM_FALSE == bf__lb_ieq_n(pcUrl, "http://", 7u)))
    return DM_PERM;

  pcAuth = pcUrl + 7u;
  pcAuthEnd = pcAuth;
  while (('\0' != *pcAuthEnd) && ('/' != *pcAuthEnd) && ('?' != *pcAuthEnd) && ('#' != *pcAuthEnd))
    pcAuthEnd++;
  uAuthLen = (size_t)(pcAuthEnd - pcAuth);
  if (0u == uAuthLen)
    return DM_PERM;
  for (uI = 0u; uI < uAuthLen; uI++)
  {
    unsigned char uc = (unsigned char)pcAuth[uI];
    if ((uc <= 0x20u) || (0x7Fu == uc) || ('@' == pcAuth[uI]) || ('\\' == pcAuth[uI]))
      return DM_PERM;
  }

  if ('[' == pcAuth[0])
  {
    if ((uAuthLen < 7u) || (0 != memcmp(pcAuth, "[::1]:", 6u)) ||
        (DM_FALSE == bf__lb_parse_port_slice(pcAuth + 6u, uAuthLen - 6u, &u16Port)))
      return DM_PERM;
    pstOut->bIpv6 = DM_TRUE;
  }
  else
  {
    const char *pcCol = (const char *)memchr(pcAuth, ':', uAuthLen);
    size_t uHostLen = (NULL != pcCol) ? (size_t)(pcCol - pcAuth) : 0u;
    if ((NULL == pcCol) ||
        !(((9u == uHostLen) && (0 == memcmp(pcAuth, "127.0.0.1", 9u))) ||
          ((9u == uHostLen) && (DM_TRUE == bf__lb_ieq_n(pcAuth, "localhost", 9u)))) ||
        (DM_FALSE == bf__lb_parse_port_slice(pcCol + 1u, uAuthLen - uHostLen - 1u, &u16Port)))
      return DM_PERM;
    pstOut->bIpv6 = DM_FALSE;
  }
  pstOut->u16Port = u16Port;

  pcRest = pcAuthEnd;
  pcHash = strchr(pcRest, '#');
  {
    size_t uRestLen = (NULL != pcHash) ? (size_t)(pcHash - pcRest) : strlen(pcRest);
    pcQ = (const char *)memchr(pcRest, '?', uRestLen);
    if ('/' == pcRest[0])
    {
      size_t uPathLen = (NULL != pcQ) ? (size_t)(pcQ - (pcRest + 1u)) : (uRestLen - 1u);
      if (uPathLen >= sizeof(pstOut->acPath))
        return DM_OVERFLOW;
      memcpy(pstOut->acPath, pcRest + 1u, uPathLen);
      pstOut->acPath[uPathLen] = '\0';
    }
    if (NULL != pcQ)
    {
      size_t uQLen = uRestLen - (size_t)((pcQ + 1u) - pcRest);
      if (uQLen >= sizeof(pstOut->acQuery))
        return DM_OVERFLOW;
      memcpy(pstOut->acQuery, pcQ + 1u, uQLen);
      pstOut->acQuery[uQLen] = '\0';
      if (('\0' != pstOut->acQuery[0]) && (DM_FALSE == bf__lb_query_ok(pstOut->acQuery)))
        return DM_INVALID;
    }
  }
  return (DM_TRUE == bf__lb_subpath_is_safe(pstOut->acPath)) ? DM_OK : BF_TOOL_E_PATH_ESCAPE;
}

/* ======================== HTTP 响应解析与 Chunked 解码 ======================== */

static const uint8 *bf__lb_find_crlfcrlf(dm_in const uint8 *pu8Buf, dm_in size_t uLen)
{
  size_t uI = 0u;
  if ((NULL == pu8Buf) || (uLen < 4u))
    return NULL;
  for (uI = 0u; (uI + 3u) < uLen; uI++)
  {
    if (('\r' == pu8Buf[uI]) && ('\n' == pu8Buf[uI + 1u]) && ('\r' == pu8Buf[uI + 2u]) &&
        ('\n' == pu8Buf[uI + 3u]))
      return pu8Buf + uI;
  }
  return NULL;
}

static bool_t bf__lb_parse_chunk_size(dm_in const uint8 *pu8Line, dm_in size_t uLineLen,
                                      dm_in size_t uMaxAllowed, dm_out size_t *puOut)
{
  char acHex[16];
  size_t uI = 0u, uHexLen = 0u;
  char *pcEnd = NULL;
  unsigned long long ullVal = 0u;

  if ((NULL == pu8Line) || (NULL == puOut) || (0u == uLineLen))
    return DM_FALSE;
  while ((uLineLen > 0u) && ('\r' == pu8Line[uLineLen - 1u]))
    uLineLen--;
  for (uI = 0u; uI < uLineLen; uI++)
  {
    if ((';' == pu8Line[uI]) || (' ' == pu8Line[uI]) || ('\t' == pu8Line[uI]))
      break;
    if (!isxdigit((unsigned char)pu8Line[uI]) || (uHexLen >= 12u))
      return DM_FALSE;
    acHex[uHexLen++] = (char)pu8Line[uI];
  }
  if (0u == uHexLen)
    return DM_FALSE;
  acHex[uHexLen] = '\0';
  errno = 0;
  ullVal = strtoull(acHex, &pcEnd, 16);
  if ((0 != errno) || (pcEnd != (acHex + uHexLen)) || (ullVal > (unsigned long long)uMaxAllowed))
    return DM_FALSE;
  *puOut = (size_t)ullVal;
  return DM_TRUE;
}

static bool_t bf__lb_chunked_tail_done(dm_in const uint8 *pu8In, dm_in size_t uIn, dm_in size_t uP)
{
  if (((uIn - uP) >= 2u) && ('\r' == pu8In[uP]) && ('\n' == pu8In[uP + 1u]))
    return DM_TRUE;
  return (NULL != bf__lb_find_crlfcrlf(pu8In + uP, uIn - uP)) ? DM_TRUE : DM_FALSE;
}

static bool_t bf__lb_chunked_is_complete(dm_in const uint8 *pu8In, dm_in size_t uIn)
{
  size_t uP = 0u;
  while (uP < uIn)
  {
    const uint8 *pu8Nl = (const uint8 *)memchr(pu8In + uP, '\n', uIn - uP);
    size_t uLE = 0u, uCh = 0u;
    if (NULL == pu8Nl)
      return DM_FALSE;
    uLE = (size_t)(pu8Nl - pu8In);
    if (DM_FALSE == bf__lb_parse_chunk_size(pu8In + uP, uLE - uP, uIn, &uCh))
      return DM_TRUE; /* malformed: trigger immediate finish -> 502 */
    uP = uLE + 1u;
    if (0u == uCh)
      return bf__lb_chunked_tail_done(pu8In, uIn, uP);
    if ((uCh > (uIn - uP)) || ((uIn - uP - uCh) < 2u))
      return DM_FALSE;
    uP += uCh;
    if (('\r' != pu8In[uP]) || ('\n' != pu8In[uP + 1u]))
      return DM_TRUE; /* malformed: trigger immediate finish -> 502 */
    uP += 2u;
  }
  return DM_FALSE;
}

static bool_t bf__lb_decode_chunked(dm_in const uint8 *pu8In, dm_in size_t uIn,
                                    dm_out uint8 **ppu8Out, dm_out size_t *puOut)
{
  uint8 *pu8D = NULL;
  size_t uP = 0u, uO = 0u;
  bool_t bSawZero = DM_FALSE;
  if ((NULL == pu8In) || (0u == uIn) || (NULL == ppu8Out) || (NULL == puOut))
    return DM_FALSE;
  pu8D = (uint8 *)dm_malloc_tag(uIn + 1u, BF_RPC_MEM_TAG);
  if (NULL == pu8D)
    return DM_FALSE;
  while (uP < uIn)
  {
    const uint8 *pu8Nl = (const uint8 *)memchr(pu8In + uP, '\n', uIn - uP);
    size_t uLE = 0u, uCh = 0u;
    if (NULL == pu8Nl)
    {
      dm_free_tag(pu8D);
      return DM_FALSE;
    }
    uLE = (size_t)(pu8Nl - pu8In);
    if (DM_FALSE == bf__lb_parse_chunk_size(pu8In + uP, uLE - uP, uIn, &uCh))
    {
      dm_free_tag(pu8D);
      return DM_FALSE;
    }
    uP = uLE + 1u;
    if (0u == uCh)
    {
      bSawZero = bf__lb_chunked_tail_done(pu8In, uIn, uP);
      break;
    }
    if ((uCh > uIn) || (uCh > (uIn - uP)) || (uCh > (uIn - uO)) || ((uIn - uP - uCh) < 2u))
    {
      dm_free_tag(pu8D);
      return DM_FALSE;
    }
    memcpy(pu8D + uO, pu8In + uP, uCh);
    uO += uCh;
    uP += uCh;
    if (('\r' != pu8In[uP]) || ('\n' != pu8In[uP + 1u]))
    {
      dm_free_tag(pu8D);
      return DM_FALSE;
    }
    uP += 2u;
  }
  if (DM_FALSE == bSawZero)
  {
    dm_free_tag(pu8D);
    return DM_FALSE;
  }
  pu8D[uO] = '\0';
  *ppu8Out = pu8D;
  *puOut = uO;
  return DM_TRUE;
}

static bool_t bf__lb_parse_resp_hdr(dm_in const char *pcH, dm_in size_t uHL, dm_out int *piSt,
                                    dm_out char *pcCt, dm_in size_t uCtCap, dm_out char *pcLoc,
                                    dm_in size_t uLocCap, dm_out bool_t *pbCh, dm_out int64 *pi64Cl)
{
  const char *pcC = pcH, *pcE = pcH + uHL, *pcNl = (const char *)memchr(pcC, '\n', uHL);
  *piSt = 502;
  bf_str_copy(pcCt, uCtCap, "application/octet-stream");
  if ((NULL != pcLoc) && (uLocCap > 0u))
    pcLoc[0] = '\0';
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
      if ((12u == uNL) && bf__lb_ieq_n(pcC, "content-type", 12u))
      {
        size_t uCp = (uVL < (uCtCap - 1u)) ? uVL : (uCtCap - 1u);
        memcpy(pcCt, pcV, uCp);
        pcCt[uCp] = '\0';
      }
      else if ((NULL != pcLoc) && (8u == uNL) && bf__lb_ieq_n(pcC, "location", 8u))
      {
        size_t uCp = (uVL < (uLocCap - 1u)) ? uVL : (uLocCap - 1u);
        memcpy(pcLoc, pcV, uCp);
        pcLoc[uCp] = '\0';
      }
      else if ((17u == uNL) && bf__lb_ieq_n(pcC, "transfer-encoding", 17u) &&
               bf_mem_contains_ci(pcV, uVL, "chunked"))
        *pbCh = DM_TRUE;
      else if ((NULL != pi64Cl) && (14u == uNL) && bf__lb_ieq_n(pcC, "content-length", 14u))
        *pi64Cl = (int64)strtoll(pcV, NULL, 10);
    }
    pcC = (NULL != pcLe) ? (pcLe + 1) : pcE;
  }
  return DM_TRUE;
}

/* ======================== 异步 127.0.0.1 / ::1 TCP HTTP 客户端 ======================== */

static void bf__lb_dl_rearm(void)
{
  uint32 uI = 0u;
  bool_t bHas = DM_FALSE;
  uint64 u64Min = 0u;
  for (uI = 0u; uI < BF_LB_ACTIVE_MAX; uI++)
  {
    const bf__lb_tcp_ctx_st *pstC = g_apstLbActive[uI];
    if ((NULL == pstC) || (DM_TRUE == pstC->bDone) || (0u == pstC->u64DeadlineMonoMs))
      continue;
    if ((DM_FALSE == bHas) || ((int64)(pstC->u64DeadlineMonoMs - u64Min) < 0))
    {
      u64Min = pstC->u64DeadlineMonoMs;
      bHas = DM_TRUE;
    }
  }
  bf_sched_deadline_rearm(&g_stLbDl, bHas, u64Min);
}

static void bf__lb_untrack(dm_io bf__lb_tcp_ctx_st *pstC)
{
  uint32 uI = 0u;
  bool_t bFound = DM_FALSE;
  if (NULL == pstC)
    return;
  pstC->u64DeadlineMonoMs = 0u;
  for (uI = 0u; uI < BF_LB_ACTIVE_MAX; uI++)
  {
    if (g_apstLbActive[uI] == pstC)
    {
      g_apstLbActive[uI] = NULL;
      bFound = DM_TRUE;
    }
  }
  if (DM_TRUE == bFound)
    bf__lb_dl_rearm();
}

static void bf__lb_tcp_on_close(dm_io dm_handle_st *pstH)
{
  bf__lb_tcp_ctx_st *pstC = (bf__lb_tcp_ctx_st *)pstH->data;
  if ((NULL == pstC) || (--pstC->iHandles > 0))
    return;
  if (NULL != pstC->pcReq)
  {
    dm_crypto_zero(pstC->pcReq, pstC->uReqLen);
    dm_free_tag(pstC->pcReq);
  }
  if (NULL != pstC->pu8Resp)
    dm_free_tag(pstC->pu8Resp);
  dm_free_tag(pstC);
}

static void bf__lb_tcp_close(dm_io bf__lb_tcp_ctx_st *pstC)
{
  bf__lb_untrack(pstC);
  if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
  {
    (void)dm_read_stop((dm_stream_st *)&pstC->stTcp);
    dm_close((dm_handle_st *)&pstC->stTcp, bf__lb_tcp_on_close);
  }
}

static void bf__lb_tcp_finish(dm_io bf__lb_tcp_ctx_st *pstC, dm_in int iHttpErr,
                              dm_in const char *pcErr)
{
  const uint8 *pu8Sep = NULL, *pu8Body = NULL;
  bf__lb_http_res_st stRes;
  bool_t bCh = DM_FALSE;
  size_t uBL = 0u;
  uint8 *pu8Dec = NULL;
  bf__lb_exec_done_cb pfDone = NULL;
  void *pvUser = NULL;

  if ((NULL == pstC) || (DM_TRUE == pstC->bDone))
    return;
  pstC->bDone = DM_TRUE;
  pfDone = pstC->pfDone;
  pvUser = pstC->pvUser;
  pstC->pfDone = NULL;
  pstC->pvUser = NULL;

  if (iHttpErr > 0)
  {
    if (NULL != pfDone)
      pfDone(iHttpErr, pcErr, NULL, pvUser);
    bf__lb_tcp_close(pstC);
    return;
  }

  pu8Sep = bf__lb_find_crlfcrlf(pstC->pu8Resp, pstC->uRespLen);
  memset(&stRes, 0, sizeof(stRes));
  stRes.i64ContentLen = -1;
  if ((NULL == pu8Sep) ||
      !bf__lb_parse_resp_hdr((const char *)pstC->pu8Resp, (size_t)(pu8Sep - pstC->pu8Resp),
                             &stRes.iStatus, stRes.acContentType, sizeof(stRes.acContentType),
                             stRes.acLocation, sizeof(stRes.acLocation), &bCh,
                             &stRes.i64ContentLen))
  {
    if (NULL != pfDone)
      pfDone(502, "bad gateway", NULL, pvUser);
    bf__lb_tcp_close(pstC);
    return;
  }

  if (DM_FALSE == pstC->bIsHead)
  {
    pu8Body = pu8Sep + 4;
    uBL = pstC->uRespLen - (size_t)(pu8Body - pstC->pu8Resp);
    if (DM_TRUE == bCh)
    {
      if (DM_FALSE == bf__lb_decode_chunked(pu8Body, uBL, &pu8Dec, &uBL))
      {
        if (NULL != pfDone)
          pfDone(502, "bad chunked body", NULL, pvUser);
        bf__lb_tcp_close(pstC);
        return;
      }
      pu8Body = pu8Dec;
    }
    else if ((stRes.i64ContentLen >= 0) && (uBL < (size_t)stRes.i64ContentLen))
    {
      if (NULL != pfDone)
        pfDone(502, "truncated upstream response", NULL, pvUser);
      bf__lb_tcp_close(pstC);
      return;
    }
    if (uBL > pstC->uMaxRespBytes)
    {
      if (NULL != pu8Dec)
        dm_free_tag(pu8Dec);
      if (NULL != pfDone)
        pfDone(502, "upstream response too large", NULL, pvUser);
      bf__lb_tcp_close(pstC);
      return;
    }
    stRes.pu8Body = pu8Body;
    stRes.uBodyLen = uBL;
  }
  if (NULL != pfDone)
    pfDone(0, NULL, &stRes, pvUser);
  if (NULL != pu8Dec)
    dm_free_tag(pu8Dec);
  bf__lb_tcp_close(pstC);
}

static void bf__lb_on_dl_due(dm_io void *pvUser)
{
  bf__lb_tcp_ctx_st *apstExp[BF_LB_ACTIVE_MAX];
  uint32 uCnt = 0u, uI = 0u;
  uint64 u64Now = (uint64)bf_now_mono_ms();
  (void)pvUser;
  for (uI = 0u; uI < BF_LB_ACTIVE_MAX; uI++)
  {
    bf__lb_tcp_ctx_st *pstC = g_apstLbActive[uI];
    if ((NULL == pstC) || (DM_TRUE == pstC->bDone) || (0u == pstC->u64DeadlineMonoMs))
      continue;
    if ((int64)(u64Now - pstC->u64DeadlineMonoMs) >= 0)
    {
      g_apstLbActive[uI] = NULL;
      pstC->u64DeadlineMonoMs = 0u;
      apstExp[uCnt++] = pstC;
    }
  }
  for (uI = 0u; uI < uCnt; uI++)
    bf__lb_tcp_finish(apstExp[uI], 504, "gateway timeout");
  bf__lb_dl_rearm();
}

static void bf__lb_on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uSug;
  pstB->base = (char *)dm_malloc_tag(8192u, BF_RPC_MEM_TAG);
  pstB->len = (NULL != pstB->base) ? 8192u : 0u;
}

static void bf__lb_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nR, dm_in const dm_buf_st *pstB)
{
  bf__lb_tcp_ctx_st *pstC = (bf__lb_tcp_ctx_st *)pstS->data;
  size_t uHardCap = 0u;

  if (nR <= 0)
  {
    if (NULL != pstB->base)
      dm_free_tag(pstB->base);
    if (nR < 0)
      bf__lb_tcp_finish(pstC, 0, NULL);
    return;
  }
  uHardCap = pstC->uMaxRespBytes + 65536u;
  if ((pstC->uRespLen + (size_t)nR) > uHardCap)
  {
    if (NULL != pstB->base)
      dm_free_tag(pstB->base);
    bf__lb_tcp_finish(pstC, 502, "upstream response too large");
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
      bf__lb_tcp_finish(pstC, 502, "oom");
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

  {
    const uint8 *pu8Sep = bf__lb_find_crlfcrlf(pstC->pu8Resp, pstC->uRespLen);
    if (NULL != pu8Sep)
    {
      int iSt = 0;
      char acCt[64];
      bool_t bCh = DM_FALSE;
      int64 i64Cl = -1;
      const uint8 *pu8Body = pu8Sep + 4;
      size_t uGot = pstC->uRespLen - (size_t)(pu8Body - pstC->pu8Resp);
      if (DM_TRUE == pstC->bIsHead)
        bf__lb_tcp_finish(pstC, 0, NULL);
      else if (bf__lb_parse_resp_hdr((const char *)pstC->pu8Resp, (size_t)(pu8Sep - pstC->pu8Resp),
                                     &iSt, acCt, sizeof(acCt), NULL, 0u, &bCh, &i64Cl))
      {
        if ((!bCh && (i64Cl >= 0) && (uGot >= (size_t)i64Cl)) ||
            (bCh && bf__lb_chunked_is_complete(pu8Body, uGot)))
          bf__lb_tcp_finish(pstC, 0, NULL);
      }
    }
  }
}

static void bf__lb_on_wr(dm_io dm_write_st *pstReq, dm_in int iSt)
{
  if (0 != iSt)
    bf__lb_tcp_finish(container_of(pstReq, bf__lb_tcp_ctx_st, stWrite), 502,
                      "upstream write failed");
}

static void bf__lb_on_conn(dm_io dm_connect_st *pstConn, dm_in int iSt)
{
  bf__lb_tcp_ctx_st *pstC = container_of(pstConn, bf__lb_tcp_ctx_st, stConn);
  dm_buf_st stB;
  if (0 != iSt)
  {
    bf__lb_tcp_finish(pstC, 502, "upstream connect failed");
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, bf__lb_on_alloc, bf__lb_on_read);
  stB = dm_buf_init(pstC->pcReq, (unsigned int)pstC->uReqLen);
  if (0 != dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stB, 1u, bf__lb_on_wr))
    bf__lb_tcp_finish(pstC, 502, "upstream write failed");
}

int bf__lb_exec_local(dm_in const bf__lb_exec_req_st *pstReq, dm_in bf__lb_exec_done_cb pfDone,
                      dm_io void *pvUser)
{
  bf__lb_tcp_ctx_st *pstC = NULL;
  bf_jbuf_st stReq;
  struct sockaddr_storage stAddr;
  char acL[128];
  const char *pcHostHdr = (DM_TRUE == pstReq->bIpv6) ? "[::1]" : "127.0.0.1";
  uint32 uSlot = BF_LB_ACTIVE_MAX, uI = 0u;
  int iAddrRc = 0;

  if (DM_TRUE == bf__lb_port_is_blocked(pstReq->u16Port))
  {
    pfDone(403, "loopback port blocked", NULL, pvUser);
    return DM_PERM;
  }
  for (uI = 0u; uI < BF_LB_ACTIVE_MAX; uI++)
  {
    if (NULL == g_apstLbActive[uI])
    {
      uSlot = uI;
      break;
    }
  }
  if (BF_LB_ACTIVE_MAX == uSlot)
  {
    pfDone(503, "preview proxy busy", NULL, pvUser);
    return DM_BUSY;
  }

  pstC = (bf__lb_tcp_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    pfDone(500, "oom", NULL, pvUser);
    return DM_ALLOC;
  }
  pstC->uMaxRespBytes = (pstReq->uMaxRespBytes > 0u) ? pstReq->uMaxRespBytes : BF_LB_LOCAL_RESP_MAX;
  pstC->bIsHead = (0 == strcmp(pstReq->pcMethod, "HEAD")) ? DM_TRUE : DM_FALSE;
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;

  if ((NULL != pstReq->pcQuery) && ('\0' != pstReq->pcQuery[0]) &&
      (DM_FALSE == bf__lb_query_ok(pstReq->pcQuery)))
  {
    pfDone(400, "invalid query", NULL, pvUser);
    return DM_INVALID;
  }
  bf__jbuf_init(&stReq, 512u + pstReq->uBodyLen);
  bf__jbuf_append(&stReq, pstReq->pcMethod);
  bf__jbuf_append(&stReq, " /");
  bf__jbuf_append(&stReq, (NULL != pstReq->pcSubPath) ? pstReq->pcSubPath : "");
  if ((NULL != pstReq->pcQuery) && ('\0' != pstReq->pcQuery[0]))
  {
    bf__jbuf_append(&stReq, "?");
    bf__jbuf_append(&stReq, pstReq->pcQuery);
  }
  (void)snprintf(acL, sizeof(acL), " HTTP/1.1\r\nHost: %s:%u\r\nConnection: close\r\n", pcHostHdr,
                 (unsigned)pstReq->u16Port);
  bf__jbuf_append(&stReq, acL);
  if ((NULL != pstReq->pcContentType) && bf__lb_hdr_ok(pstReq->pcContentType))
  {
    bf__jbuf_append(&stReq, "Content-Type: ");
    bf__jbuf_append(&stReq, pstReq->pcContentType);
    bf__jbuf_append(&stReq, "\r\n");
  }
  if ((NULL != pstReq->pcAccept) && bf__lb_hdr_ok(pstReq->pcAccept))
  {
    bf__jbuf_append(&stReq, "Accept: ");
    bf__jbuf_append(&stReq, pstReq->pcAccept);
    bf__jbuf_append(&stReq, "\r\n");
  }
  if ((NULL != pstReq->pu8Body) && (pstReq->uBodyLen > 0u))
  {
    (void)snprintf(acL, sizeof(acL), "Content-Length: %u\r\n\r\n", (unsigned)pstReq->uBodyLen);
    bf__jbuf_append(&stReq, acL);
    bf__jbuf_append_n(&stReq, (const char *)pstReq->pu8Body, pstReq->uBodyLen);
  }
  else
  {
    bf__jbuf_append(&stReq, "\r\n");
  }
  if ((DM_TRUE == stReq.bOom) || (NULL == stReq.pcBuf))
  {
    bf__jbuf_fini(&stReq);
    dm_free_tag(pstC);
    pfDone(500, "oom", NULL, pvUser);
    return DM_ALLOC;
  }
  pstC->pcReq = stReq.pcBuf;
  pstC->uReqLen = stReq.uLen;

  if ((NULL == g_stLbDl.pfOnDue) || (DM_TRUE == g_stLbDl.bStopping))
    bf_sched_deadline_init(&g_stLbDl, bf__lb_on_dl_due, NULL);
  (void)dm_tcp_init(dm_default_loop(), &pstC->stTcp);
  pstC->stTcp.data = pstC;
  pstC->iHandles = 1;
  pstC->u64DeadlineMonoMs = (uint64)bf_now_mono_ms() + (uint64)BF_LB_PROXY_TIMEOUT_MS;
  g_apstLbActive[uSlot] = pstC;
  bf__lb_dl_rearm();

  memset(&stAddr, 0, sizeof(stAddr));
  if (DM_TRUE == pstReq->bIpv6)
    iAddrRc = dm_ip6_addr("::1", (int)pstReq->u16Port, (struct sockaddr_in6 *)&stAddr);
  else
    iAddrRc = dm_ip4_addr("127.0.0.1", (int)pstReq->u16Port, (struct sockaddr_in *)&stAddr);
  if ((0 != iAddrRc) || (0 != dm_tcp_connect(&pstC->stConn, &pstC->stTcp,
                                             (const struct sockaddr *)&stAddr, bf__lb_on_conn)))
  {
    bf__lb_tcp_finish(pstC, 502, "upstream connect failed");
  }
  return DM_OK;
}

void bf__lb_tcp_reset_all(void)
{
  bf__lb_tcp_ctx_st *apstAct[BF_LB_ACTIVE_MAX];
  uint32 uCnt = 0u, uI = 0u;
  for (uI = 0u; uI < BF_LB_ACTIVE_MAX; uI++)
  {
    if (NULL != g_apstLbActive[uI])
    {
      apstAct[uCnt++] = g_apstLbActive[uI];
      g_apstLbActive[uI]->u64DeadlineMonoMs = 0u;
      g_apstLbActive[uI] = NULL;
    }
  }
  for (uI = 0u; uI < uCnt; uI++)
    bf__lb_tcp_finish(apstAct[uI], 503, "session reset");
  bf__lb_dl_rearm();
}

void bf__lb_tcp_fini(void)
{
  bf__lb_tcp_reset_all();
  bf_sched_deadline_fini(&g_stLbDl);
}
