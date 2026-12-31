/**
 ******************************************************************************
 * @file    bf_biz_voice_http.c
 * @brief   BF-500 语音 ASR 非阻塞出站 HTTP/HTTPS POST 客户端。
 *          - http://（回环/RFC1918/.local）：纯 DM 异步 TCP
 *            （dm_getaddrinfo + dm_tcp_connect + dm_write + dm_read_start + dm_timer_st），
 *            0 原始 socket、0 OS 宏、0 libcurl、发完即 dm_mem_zeroize 擦零请求缓冲；
 *          - https://（公网云端端点）：libuv 线程池 + proc_run_isolated("curl") 0600 临时配置
 *            （--proto =https --max-redirs 0，Authorization 绝不入 argv，完后覆零删除）；
 *          - 严格拒收 3xx 重定向防凭据外泄，并发上限 4 槽（超限返 DM_BUSY）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.voice.http"

#include "bf_biz_voice_priv.h"
#include "common/bf_common_util.h"
#include "bf_mem_tags.h"
#include "svc/usage/bf_svc_catalog.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/sched/bf_svc_sched.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/fs_util.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_VOICE_HTTP_RX_INIT 4096u
#define BF_VOICE_HTTP_HDR_MAX 16384u
#define BF_VOICE_HTTP_KEY_CAP 512u

typedef struct voice_http_url
{
  bool_t bHttps;
  char acHost[256];
  char acHostHdr[280];
  uint16 u16Port;
  char acPath[384];
} voice_http_url_st;

typedef struct voice_http_slot
{
  bool_t bUsed;
  bool_t bDone;
  bool_t bClosing;
  bool_t bHttps;
  int iOpenHandles;
  bool_t bTcpInit;
  bool_t bTcpClosing;
  bool_t bReusedConn;
  bool_t bRetriedStale;
  bool_t bReturnToPool;
  bool_t bGaiActive;
  bool_t bWorkActive;
  uint64 u64DeadlineMonoMs;

  dm_tcp_st *pstTcp;
  dm_connect_st stConnReq;
  dm_write_st stWrReq;
  dm_getaddrinfo_st stGaiReq;
  dm_work_st stWork;

  voice_http_url_st stUrl;
  char acFullUrl[BF_VOICE_URL_CAP];
  char acContentType[160];
  char acBearer[BF_VOICE_HTTP_KEY_CAP];
  uint32 u32TimeoutMs;

  uint8 *pu8ReqBuf;
  size_t uReqLen;
  uint8 *pu8BodyCopy;
  size_t uBodyCopyLen;

  char *pcRxBuf;
  size_t uRxLen;
  size_t uRxCap;

  int iResultRc;
  int32 i32HttpStatus;
  char acErrMsg[256];
  char *pcRespBody;
  size_t uRespBodyLen;

  bf_voice_http_done_cb pfDone;
  void *pvUser;
} voice_http_slot_st;

static voice_http_slot_st g_astHttpSlots[BF_VOICE_HTTP_MAX_INFLIGHT];
static bf_sched_deadline_st g_stVoiceHttpDl;

static void voice_http__dl_rearm(void)
{
  uint32 u32I = 0u;
  bool_t bHasWork = DM_FALSE;
  uint64 u64MinDl = 0u;

  for (u32I = 0u; u32I < BF_VOICE_HTTP_MAX_INFLIGHT; u32I++)
  {
    const voice_http_slot_st *pstS = &g_astHttpSlots[u32I];
    if ((DM_FALSE == pstS->bUsed) || (DM_TRUE == pstS->bDone) || (0u == pstS->u64DeadlineMonoMs))
    {
      continue;
    }
    if ((DM_FALSE == bHasWork) || ((int64)(pstS->u64DeadlineMonoMs - u64MinDl) < 0))
    {
      u64MinDl = pstS->u64DeadlineMonoMs;
      bHasWork = DM_TRUE;
    }
  }
  bf_sched_deadline_rearm(&g_stVoiceHttpDl, bHasWork, u64MinDl);
}

static int voice_http__ascii_strncasecmp(dm_in const char *pcA, dm_in const char *pcB,
                                         dm_in size_t uN)
{
  size_t uI = 0u;

  for (uI = 0u; uI < uN; uI++)
  {
    char cA = pcA[uI];
    char cB = pcB[uI];
    if ((cA >= 'A') && (cA <= 'Z'))
    {
      cA = (char)(cA + ('a' - 'A'));
    }
    if ((cB >= 'A') && (cB <= 'Z'))
    {
      cB = (char)(cB + ('a' - 'A'));
    }
    if (cA != cB)
    {
      return (int)(unsigned char)cA - (int)(unsigned char)cB;
    }
    if ('\0' == cA)
    {
      return 0;
    }
  }
  return 0;
}

static bool_t voice_http__check_hdr_val(dm_in const char *pcVal)
{
  const uint8 *pu8P = NULL;

  if ((NULL == pcVal) || ('\0' == pcVal[0]))
  {
    return DM_TRUE;
  }
  for (pu8P = (const uint8 *)pcVal; 0u != *pu8P; pu8P++)
  {
    if ((*pu8P < 0x20u) || (0x7Fu == *pu8P))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static int voice_http__parse_url(dm_in const char *pcUrl, dm_out voice_http_url_st *pstOut)
{
  const char *pcP = NULL;
  const char *pcAuthEnd = NULL;
  const char *pcHostEnd = NULL;
  const char *pcPortStart = NULL;
  size_t uHostLen = 0u;

  memset(pstOut, 0, sizeof(*pstOut));
  if (0 == strncmp(pcUrl, "https://", 8u))
  {
    pstOut->bHttps = DM_TRUE;
    pstOut->u16Port = 443u;
    pcP = pcUrl + 8u;
  }
  else if (0 == strncmp(pcUrl, "http://", 7u))
  {
    pstOut->bHttps = DM_FALSE;
    pstOut->u16Port = 80u;
    pcP = pcUrl + 7u;
  }
  else
  {
    return DM_INVALID;
  }

  pcAuthEnd = pcP;
  while (('\0' != *pcAuthEnd) && ('/' != *pcAuthEnd) && ('?' != *pcAuthEnd) && ('#' != *pcAuthEnd))
  {
    pcAuthEnd++;
  }
  if ('[' == pcP[0])
  {
    const char *pcClose = strchr(pcP + 1, ']');
    if ((NULL == pcClose) || (pcClose >= pcAuthEnd))
    {
      return DM_INVALID;
    }
    uHostLen = (size_t)(pcClose - (pcP + 1));
    if ((0u == uHostLen) || (uHostLen >= sizeof(pstOut->acHost)))
    {
      return DM_INVALID;
    }
    memcpy(pstOut->acHost, pcP + 1, uHostLen);
    pstOut->acHost[uHostLen] = '\0';
    if ((pcClose + 1) < pcAuthEnd)
    {
      if (':' != pcClose[1])
      {
        return DM_INVALID;
      }
      pcPortStart = pcClose + 2;
    }
  }
  else
  {
    const char *pcColon = memchr(pcP, ':', (size_t)(pcAuthEnd - pcP));
    pcHostEnd = (NULL != pcColon) ? pcColon : pcAuthEnd;
    uHostLen = (size_t)(pcHostEnd - pcP);
    if ((0u == uHostLen) || (uHostLen >= sizeof(pstOut->acHost)))
    {
      return DM_INVALID;
    }
    memcpy(pstOut->acHost, pcP, uHostLen);
    pstOut->acHost[uHostLen] = '\0';
    if (NULL != pcColon)
    {
      pcPortStart = pcColon + 1;
    }
  }

  if (NULL != pcPortStart)
  {
    unsigned long ulPort = 0ul;
    const char *pcQ = pcPortStart;
    while (pcQ < pcAuthEnd)
    {
      if ((*pcQ < '0') || (*pcQ > '9'))
      {
        return DM_INVALID;
      }
      ulPort = (ulPort * 10ul) + (unsigned long)(*pcQ - '0');
      pcQ++;
    }
    if ((ulPort < 1ul) || (ulPort > 65535ul))
    {
      return DM_INVALID;
    }
    pstOut->u16Port = (uint16)ulPort;
  }

  if ('[' == pcP[0])
  {
    (void)snprintf(pstOut->acHostHdr, sizeof(pstOut->acHostHdr), "[%s]:%u", pstOut->acHost,
                   (unsigned)pstOut->u16Port);
  }
  else
  {
    bool_t bDefPort = (((DM_TRUE == pstOut->bHttps) && (443u == pstOut->u16Port)) ||
                       ((DM_FALSE == pstOut->bHttps) && (80u == pstOut->u16Port)))
                          ? DM_TRUE
                          : DM_FALSE;
    if (DM_TRUE == bDefPort)
    {
      bf_str_copy(pstOut->acHostHdr, sizeof(pstOut->acHostHdr), pstOut->acHost);
    }
    else
    {
      (void)snprintf(pstOut->acHostHdr, sizeof(pstOut->acHostHdr), "%s:%u", pstOut->acHost,
                     (unsigned)pstOut->u16Port);
    }
  }

  if ('\0' == *pcAuthEnd)
  {
    bf_str_copy(pstOut->acPath, sizeof(pstOut->acPath), "/");
  }
  else if ('/' == *pcAuthEnd)
  {
    const char *pcHash = strchr(pcAuthEnd, '#');
    size_t uPathLen = (NULL != pcHash) ? (size_t)(pcHash - pcAuthEnd) : strlen(pcAuthEnd);
    if (uPathLen >= sizeof(pstOut->acPath))
    {
      return DM_RANGE;
    }
    memcpy(pstOut->acPath, pcAuthEnd, uPathLen);
    pstOut->acPath[uPathLen] = '\0';
  }
  else
  {
    bf_str_copy(pstOut->acPath, sizeof(pstOut->acPath), "/");
  }
  return DM_OK;
}

static void voice_http__zero_free_req(dm_io voice_http_slot_st *pstS)
{
  if (NULL != pstS->pu8ReqBuf)
  {
    dm_mem_zeroize(pstS->pu8ReqBuf, pstS->uReqLen);
    dm_free_tag(pstS->pu8ReqBuf);
    pstS->pu8ReqBuf = NULL;
    pstS->uReqLen = 0u;
  }
  if (NULL != pstS->pu8BodyCopy)
  {
    dm_mem_zeroize(pstS->pu8BodyCopy, pstS->uBodyCopyLen);
    dm_free_tag(pstS->pu8BodyCopy);
    pstS->pu8BodyCopy = NULL;
    pstS->uBodyCopyLen = 0u;
  }
  dm_mem_zeroize(pstS->acBearer, sizeof(pstS->acBearer));
}

static void voice_http__release_slot(dm_io voice_http_slot_st *pstS)
{
  bf_voice_http_done_cb pfDone = pstS->pfDone;
  void *pvUser = pstS->pvUser;
  int iRc = pstS->iResultRc;
  int32 i32Status = pstS->i32HttpStatus;
  char *pcBody = pstS->pcRespBody;
  size_t uBodyLen = pstS->uRespBodyLen;
  char acErr[256];

  bf_str_copy(acErr, sizeof(acErr), pstS->acErrMsg);
  pstS->pcRespBody = NULL;
  pstS->uRespBodyLen = 0u;
  voice_http__zero_free_req(pstS);
  if (NULL != pstS->pcRxBuf)
  {
    dm_free_tag(pstS->pcRxBuf);
    pstS->pcRxBuf = NULL;
    pstS->uRxLen = 0u;
    pstS->uRxCap = 0u;
  }
  memset(pstS, 0, sizeof(*pstS));

  if (NULL != pfDone)
  {
    pfDone(iRc, i32Status, (NULL != pcBody) ? pcBody : "", uBodyLen, acErr, pvUser);
  }
  if (NULL != pcBody)
  {
    dm_free_tag(pcBody);
  }
}

static void voice_http__maybe_release(dm_io voice_http_slot_st *pstS)
{
  if ((DM_TRUE == pstS->bDone) && (0 == pstS->iOpenHandles) && (DM_FALSE == pstS->bGaiActive) &&
      (DM_FALSE == pstS->bWorkActive))
  {
    voice_http__release_slot(pstS);
  }
}

static void voice_http__on_tcp_close_free(dm_io dm_handle_st *pstH)
{
  voice_http_slot_st *pstS = (voice_http_slot_st *)dm_handle_get_data(pstH);

  dm_free_tag(pstH);
  if (NULL == pstS)
  {
    return;
  }
  if (pstS->iOpenHandles > 0)
  {
    pstS->iOpenHandles--;
  }
  voice_http__maybe_release(pstS);
}

static void voice_http__close_handles(dm_io voice_http_slot_st *pstS)
{
  if ((DM_TRUE == pstS->bTcpInit) && (DM_FALSE == pstS->bTcpClosing) && (NULL != pstS->pstTcp))
  {
    dm_tcp_st *pstTcp = pstS->pstTcp;
    pstS->pstTcp = NULL;
    pstS->bTcpInit = DM_FALSE;
    if ((DM_OK == pstS->iResultRc) && (DM_TRUE == pstS->bReturnToPool))
    {
      (void)dm_read_stop((dm_stream_st *)pstTcp);
      dm_handle_set_data((dm_handle_st *)pstTcp, NULL);
      if (pstS->iOpenHandles > 0)
      {
        pstS->iOpenHandles--;
      }
      bf_voice_pool_put(pstS->stUrl.acHost, pstS->stUrl.u16Port, pstTcp);
    }
    else
    {
      pstS->bTcpClosing = DM_TRUE;
      (void)dm_read_stop((dm_stream_st *)pstTcp);
      dm_close((dm_handle_st *)pstTcp, voice_http__on_tcp_close_free);
    }
  }
  voice_http__maybe_release(pstS);
}

static void voice_http__finish(dm_io voice_http_slot_st *pstS, dm_in int iRc, dm_in int32 i32Status,
                               dm_in const char *pcBody, dm_in size_t uBodyLen,
                               dm_in const char *pcErrMsg)
{
  if (DM_TRUE == pstS->bDone)
  {
    return;
  }
  pstS->bDone = DM_TRUE;
  pstS->u64DeadlineMonoMs = 0u;
  voice_http__dl_rearm();
  pstS->iResultRc = iRc;
  pstS->i32HttpStatus = i32Status;
  bf_str_copy(pstS->acErrMsg, sizeof(pstS->acErrMsg), pcErrMsg);

  if ((NULL != pcBody) && (uBodyLen > 0u))
  {
    pstS->pcRespBody = (char *)dm_malloc_tag(uBodyLen + 1u, BF_MEM_TAG_HTTP);
    if (NULL != pstS->pcRespBody)
    {
      memcpy(pstS->pcRespBody, pcBody, uBodyLen);
      pstS->pcRespBody[uBodyLen] = '\0';
      pstS->uRespBodyLen = uBodyLen;
    }
    else
    {
      pstS->iResultRc = DM_ALLOC;
      bf_str_copy(pstS->acErrMsg, sizeof(pstS->acErrMsg), "out of memory");
    }
  }
  voice_http__close_handles(pstS);
}

static int voice_http__decode_chunked(dm_in const char *pcIn, dm_in size_t uInLen,
                                      dm_out char **ppcOut, dm_out size_t *puOutLen)
{
  char *pcBuf = NULL;
  size_t uOut = 0u;
  size_t uPos = 0u;

  *ppcOut = NULL;
  *puOutLen = 0u;
  pcBuf = (char *)dm_malloc_tag(uInLen + 1u, BF_MEM_TAG_HTTP);
  if (NULL == pcBuf)
  {
    return DM_ALLOC;
  }

  while (uPos < uInLen)
  {
    const char *pcCrlf = memchr(pcIn + uPos, '\n', uInLen - uPos);
    size_t uChunkLen = 0u;
    size_t uLineEnd = 0u;
    size_t uI = 0u;

    if (NULL == pcCrlf)
    {
      dm_free_tag(pcBuf);
      return DM_IO;
    }
    uLineEnd = (size_t)(pcCrlf - pcIn);
    for (uI = uPos; uI < uLineEnd; uI++)
    {
      char cCh = pcIn[uI];
      if ((';' == cCh) || ('\r' == cCh) || (' ' == cCh))
      {
        break;
      }
      if ((cCh >= '0') && (cCh <= '9'))
      {
        uChunkLen = (uChunkLen * 16u) + (size_t)(cCh - '0');
      }
      else if ((cCh >= 'a') && (cCh <= 'f'))
      {
        uChunkLen = (uChunkLen * 16u) + (size_t)(10 + (cCh - 'a'));
      }
      else if ((cCh >= 'A') && (cCh <= 'F'))
      {
        uChunkLen = (uChunkLen * 16u) + (size_t)(10 + (cCh - 'A'));
      }
      else
      {
        dm_free_tag(pcBuf);
        return DM_IO;
      }
      if (uChunkLen > BF_VOICE_HTTP_RESP_MAX)
      {
        dm_free_tag(pcBuf);
        return DM_OVERFLOW;
      }
    }
    uPos = uLineEnd + 1u;
    if (0u == uChunkLen)
    {
      break;
    }
    if ((uPos + uChunkLen > uInLen) || (uOut + uChunkLen > BF_VOICE_HTTP_RESP_MAX))
    {
      dm_free_tag(pcBuf);
      return DM_IO;
    }
    memcpy(pcBuf + uOut, pcIn + uPos, uChunkLen);
    uOut += uChunkLen;
    uPos += uChunkLen;
    if ((uPos < uInLen) && ('\r' == pcIn[uPos]))
    {
      uPos++;
    }
    if ((uPos < uInLen) && ('\n' == pcIn[uPos]))
    {
      uPos++;
    }
  }
  pcBuf[uOut] = '\0';
  *ppcOut = pcBuf;
  *puOutLen = uOut;
  return DM_OK;
}

static void voice_http__parse_tcp_response(dm_io voice_http_slot_st *pstS)
{
  const char *pcSep = NULL;
  const char *pcBody = NULL;
  size_t uHdrLen = 0u;
  size_t uBodyLen = 0u;
  int32 i32Status = 0;
  bool_t bChunked = DM_FALSE;
  int64 i64ContentLen = -1;
  const char *pcLine = NULL;

  if ((NULL == pstS->pcRxBuf) || (pstS->uRxLen < 12u))
  {
    voice_http__finish(pstS, DM_IO, 0, NULL, 0u, "empty or truncated HTTP response");
    return;
  }
  pcSep = strstr(pstS->pcRxBuf, "\r\n\r\n");
  if (NULL == pcSep)
  {
    voice_http__finish(pstS, DM_IO, 0, NULL, 0u, "malformed HTTP response header");
    return;
  }
  if (0 != strncmp(pstS->pcRxBuf, "HTTP/1.", 7u))
  {
    voice_http__finish(pstS, DM_IO, 0, NULL, 0u, "unsupported HTTP protocol version");
    return;
  }
  {
    const char *pcSp = strchr(pstS->pcRxBuf, ' ');
    if (NULL == pcSp)
    {
      voice_http__finish(pstS, DM_IO, 0, NULL, 0u, "missing HTTP status code");
      return;
    }
    i32Status = (int32)strtol(pcSp + 1, NULL, 10);
  }
  if ((301 == i32Status) || (302 == i32Status) || (303 == i32Status) || (307 == i32Status) ||
      (308 == i32Status))
  {
    voice_http__finish(pstS, DM_PERM, i32Status, NULL, 0u,
                       "HTTP redirect refused to protect credentials");
    return;
  }

  uHdrLen = (size_t)(pcSep - pstS->pcRxBuf);
  pcLine = strstr(pstS->pcRxBuf, "\r\n");
  while ((NULL != pcLine) && ((size_t)(pcLine - pstS->pcRxBuf) < uHdrLen))
  {
    const char *pcNext = NULL;
    pcLine += 2;
    if ((size_t)(pcLine - pstS->pcRxBuf) >= uHdrLen)
    {
      break;
    }
    pcNext = strstr(pcLine, "\r\n");
    if (0 == voice_http__ascii_strncasecmp(pcLine, "Transfer-Encoding:", 18u))
    {
      if (NULL != strstr(pcLine, "chunked"))
      {
        bChunked = DM_TRUE;
      }
    }
    else if (0 == voice_http__ascii_strncasecmp(pcLine, "Content-Length:", 15u))
    {
      i64ContentLen = (int64)strtoll(pcLine + 15, NULL, 10);
    }
    pcLine = pcNext;
  }

  pcBody = pcSep + 4;
  uBodyLen = pstS->uRxLen - (size_t)(pcBody - pstS->pcRxBuf);
  if (DM_TRUE == bChunked)
  {
    char *pcDec = NULL;
    size_t uDecLen = 0u;
    int iDecRc = voice_http__decode_chunked(pcBody, uBodyLen, &pcDec, &uDecLen);
    if (DM_OK != iDecRc)
    {
      voice_http__finish(pstS, iDecRc, i32Status, NULL, 0u, "chunked body decode failed");
      return;
    }
    voice_http__finish(pstS, DM_OK, i32Status, pcDec, uDecLen, "");
    dm_free_tag(pcDec);
    return;
  }
  if ((i64ContentLen >= 0) && ((size_t)i64ContentLen < uBodyLen))
  {
    uBodyLen = (size_t)i64ContentLen;
  }
  voice_http__finish(pstS, DM_OK, i32Status, pcBody, uBodyLen, "");
}

static void voice_http__on_dl_due(dm_io void *pvUser)
{
  voice_http_slot_st *apstDue[BF_VOICE_HTTP_MAX_INFLIGHT];
  uint32 u32Due = 0u;
  uint32 u32I = 0u;
  uint64 u64Now = (uint64)bf_now_mono_ms();

  (void)pvUser;
  for (u32I = 0u; u32I < BF_VOICE_HTTP_MAX_INFLIGHT; u32I++)
  {
    voice_http_slot_st *pstS = &g_astHttpSlots[u32I];
    if ((DM_FALSE == pstS->bUsed) || (DM_TRUE == pstS->bDone) || (0u == pstS->u64DeadlineMonoMs))
    {
      continue;
    }
    if ((int64)(u64Now - pstS->u64DeadlineMonoMs) >= 0)
    {
      pstS->u64DeadlineMonoMs = 0u;
      apstDue[u32Due++] = pstS;
    }
  }
  for (u32I = 0u; u32I < u32Due; u32I++)
  {
    if (DM_FALSE == apstDue[u32I]->bDone)
    {
      voice_http__finish(apstDue[u32I], DM_TIMEOUT, 0, NULL, 0u, "ASR HTTP request timed out");
    }
  }
  voice_http__dl_rearm();
}

static void voice_http__on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug,
                                 dm_out dm_buf_st *pstBuf)
{
  size_t uSz = (uSug > 16384u) ? 16384u : ((uSug < 4096u) ? 4096u : uSug);
  char *pcMem = (char *)dm_malloc_tag(uSz, BF_MEM_TAG_HTTP);

  (void)pstH;
  *pstBuf = dm_buf_init(pcMem, (NULL != pcMem) ? (unsigned int)uSz : 0u);
}

static void voice_http__start_fresh_tcp(dm_io voice_http_slot_st *pstS);

static bool_t voice_http__try_stale_retry(dm_io voice_http_slot_st *pstS)
{
  dm_tcp_st *pstDead = NULL;

  if ((DM_FALSE == pstS->bReusedConn) || (DM_TRUE == pstS->bRetriedStale) ||
      (NULL == pstS->pu8ReqBuf) || (0u == pstS->uReqLen))
  {
    return DM_FALSE;
  }
  pstS->bReusedConn = DM_FALSE;
  pstS->bRetriedStale = DM_TRUE;
  pstS->bReturnToPool = DM_FALSE;
  pstS->uRxLen = 0u;
  bf_voice_pool_note_stale_retry();
  if (NULL != pstS->pstTcp)
  {
    pstDead = pstS->pstTcp;
    pstS->pstTcp = NULL;
    pstS->bTcpInit = DM_FALSE;
    if (pstS->iOpenHandles > 0)
    {
      pstS->iOpenHandles--;
    }
    (void)dm_read_stop((dm_stream_st *)pstDead);
    dm_handle_set_data((dm_handle_st *)pstDead, NULL);
    dm_close((dm_handle_st *)pstDead, voice_http__on_tcp_close_free);
  }
  voice_http__start_fresh_tcp(pstS);
  return DM_TRUE;
}

static void voice_http__on_read(dm_io dm_stream_st *pstStream, dm_in ssize_t nRead,
                                dm_in const dm_buf_st *pstBuf)
{
  voice_http_slot_st *pstS = (voice_http_slot_st *)dm_handle_get_data((dm_handle_st *)pstStream);
  bool_t bCanKeepAlive = DM_FALSE;

  if (NULL == pstS)
  {
    if (NULL != pstBuf->base)
    {
      dm_free_tag(pstBuf->base);
    }
    return;
  }
  if (nRead > 0)
  {
    size_t uAdd = (size_t)nRead;
    if (NULL != pstS->pu8ReqBuf)
    {
      /* 收到首字节响应，说明暖连接活跃，立刻擦零并释放请求缓冲 */
      voice_http__zero_free_req(pstS);
    }
    if ((pstS->uRxLen + uAdd) > (BF_VOICE_HTTP_HDR_MAX + BF_VOICE_HTTP_RESP_MAX))
    {
      dm_free_tag(pstBuf->base);
      voice_http__finish(pstS, DM_OVERFLOW, 0, NULL, 0u, "ASR HTTP response exceeds 256KiB cap");
      return;
    }
    if ((pstS->uRxLen + uAdd + 1u) > pstS->uRxCap)
    {
      size_t uNewCap = (pstS->uRxCap > 0u) ? (pstS->uRxCap * 2u) : BF_VOICE_HTTP_RX_INIT;
      char *pcNew = NULL;
      while (uNewCap < (pstS->uRxLen + uAdd + 1u))
      {
        uNewCap *= 2u;
      }
      pcNew = (NULL != pstS->pcRxBuf) ? (char *)dm_realloc_tag(pstS->pcRxBuf, uNewCap)
                                      : (char *)dm_malloc_tag(uNewCap, BF_MEM_TAG_HTTP);
      if (NULL == pcNew)
      {
        dm_free_tag(pstBuf->base);
        voice_http__finish(pstS, DM_ALLOC, 0, NULL, 0u, "out of memory reading HTTP response");
        return;
      }
      pstS->pcRxBuf = pcNew;
      pstS->uRxCap = uNewCap;
    }
    memcpy(pstS->pcRxBuf + pstS->uRxLen, pstBuf->base, uAdd);
    pstS->uRxLen += uAdd;
    pstS->pcRxBuf[pstS->uRxLen] = '\0';
  }
  if (NULL != pstBuf->base)
  {
    dm_free_tag(pstBuf->base);
  }
  if ((nRead > 0) &&
      (DM_TRUE == bf_voice_http_rx_frame_ready(pstS->pcRxBuf, pstS->uRxLen, &bCanKeepAlive)))
  {
    pstS->bReturnToPool = bCanKeepAlive;
    voice_http__parse_tcp_response(pstS);
    return;
  }
  if (nRead < 0)
  {
    if ((0u == pstS->uRxLen) && (DM_TRUE == voice_http__try_stale_retry(pstS)))
    {
      return;
    }
    pstS->bReturnToPool = DM_FALSE;
    if (DM_EOF == (int)nRead)
    {
      voice_http__parse_tcp_response(pstS);
    }
    else
    {
      voice_http__finish(pstS, DM_IO, 0, NULL, 0u, "HTTP read error from ASR endpoint");
    }
  }
}

static void voice_http__on_write(dm_io dm_write_st *pstReq, dm_in int iStatus)
{
  voice_http_slot_st *pstS = (voice_http_slot_st *)dm_req_get_data((dm_req_st *)pstReq);

  if (NULL == pstS)
  {
    return;
  }
  if (DM_TRUE == pstS->bDone)
  {
    voice_http__zero_free_req(pstS);
    return;
  }
  if (0 != iStatus)
  {
    if (DM_TRUE == voice_http__try_stale_retry(pstS))
    {
      return;
    }
    voice_http__zero_free_req(pstS);
    voice_http__finish(pstS, DM_IO, 0, NULL, 0u, "failed to send HTTP request to ASR endpoint");
    return;
  }
  /* 新连接写毕即刻擦零；复用暖连接保留至首字节到达以支持过期连接透明重试 1 次 */
  if (DM_FALSE == pstS->bReusedConn)
  {
    voice_http__zero_free_req(pstS);
  }
  if (0 != dm_read_start((dm_stream_st *)pstS->pstTcp, voice_http__on_alloc, voice_http__on_read))
  {
    if (DM_TRUE == voice_http__try_stale_retry(pstS))
    {
      return;
    }
    voice_http__finish(pstS, DM_IO, 0, NULL, 0u, "failed to start HTTP read");
  }
}

static void voice_http__send_on_tcp(dm_io voice_http_slot_st *pstS)
{
  dm_buf_st stBuf;

  dm_req_set_data((dm_req_st *)&pstS->stWrReq, pstS);
  stBuf = dm_buf_init((char *)pstS->pu8ReqBuf, (unsigned int)pstS->uReqLen);
  if (0 != dm_write(&pstS->stWrReq, (dm_stream_st *)pstS->pstTcp, &stBuf, 1u, voice_http__on_write))
  {
    if (DM_TRUE == voice_http__try_stale_retry(pstS))
    {
      return;
    }
    voice_http__finish(pstS, DM_IO, 0, NULL, 0u, "TCP write submit failed");
  }
}

static void voice_http__on_connect(dm_io dm_connect_st *pstReq, dm_in int iStatus)
{
  voice_http_slot_st *pstS = (voice_http_slot_st *)dm_req_get_data((dm_req_st *)pstReq);

  if ((NULL == pstS) || (DM_TRUE == pstS->bDone))
  {
    return;
  }
  if (0 != iStatus)
  {
    voice_http__finish(pstS, DM_IO, 0, NULL, 0u, "TCP connect failed to ASR endpoint");
    return;
  }
  voice_http__send_on_tcp(pstS);
}

static void voice_http__start_tcp_connect(dm_io voice_http_slot_st *pstS,
                                          dm_in const struct sockaddr *pstSa)
{
  pstS->pstTcp = (dm_tcp_st *)dm_calloc_tag(1u, sizeof(dm_tcp_st), BF_MEM_TAG_HTTP);
  if (NULL == pstS->pstTcp)
  {
    voice_http__finish(pstS, DM_ALLOC, 0, NULL, 0u, "out of memory allocating TCP handle");
    return;
  }
  if (0 != dm_tcp_init(dm_default_loop(), pstS->pstTcp))
  {
    dm_free_tag(pstS->pstTcp);
    pstS->pstTcp = NULL;
    voice_http__finish(pstS, DM_IO, 0, NULL, 0u, "dm_tcp_init failed");
    return;
  }
  pstS->bTcpInit = DM_TRUE;
  pstS->iOpenHandles++;
  dm_handle_set_data((dm_handle_st *)pstS->pstTcp, pstS);
  dm_req_set_data((dm_req_st *)&pstS->stConnReq, pstS);
  if (0 != dm_tcp_connect(&pstS->stConnReq, pstS->pstTcp, pstSa, voice_http__on_connect))
  {
    voice_http__finish(pstS, DM_IO, 0, NULL, 0u, "dm_tcp_connect failed");
  }
}

static void voice_http__on_gai(dm_io dm_getaddrinfo_st *pstReq, dm_in int iStatus,
                               dm_in struct addrinfo *pstRes)
{
  voice_http_slot_st *pstS = (voice_http_slot_st *)dm_req_get_data((dm_req_st *)pstReq);

  if (NULL == pstS)
  {
    if (NULL != pstRes)
    {
      dm_freeaddrinfo(pstRes);
    }
    return;
  }
  pstS->bGaiActive = DM_FALSE;
  if (DM_TRUE == pstS->bDone)
  {
    if (NULL != pstRes)
    {
      dm_freeaddrinfo(pstRes);
    }
    voice_http__maybe_release(pstS);
    return;
  }
  if ((0 != iStatus) || (NULL == pstRes) || (NULL == pstRes->ai_addr))
  {
    if (NULL != pstRes)
    {
      dm_freeaddrinfo(pstRes);
    }
    voice_http__finish(pstS, DM_IO, 0, NULL, 0u, "DNS resolution failed for ASR endpoint");
    return;
  }
  voice_http__start_tcp_connect(pstS, pstRes->ai_addr);
  dm_freeaddrinfo(pstRes);
}

static int voice_http__build_raw_req(dm_io voice_http_slot_st *pstS,
                                     dm_in const bf_voice_http_req_st *pstReq)
{
  char acHdr[2048];
  int iHdr = 0;
  size_t uTotal = 0u;

  memset(acHdr, 0, sizeof(acHdr));
  if ((NULL != pstReq->pcBearerOpt) && ('\0' != pstReq->pcBearerOpt[0]))
  {
    iHdr = snprintf(acHdr, sizeof(acHdr),
                    "POST %s HTTP/1.1\r\n"
                    "Host: %s\r\n"
                    "User-Agent: BotFlow-ASR/1.0\r\n"
                    "Accept: application/json\r\n"
                    "Authorization: Bearer %s\r\n"
                    "Content-Type: %s\r\n"
                    "Content-Length: %zu\r\n"
                    "Connection: keep-alive\r\n\r\n",
                    pstS->stUrl.acPath, pstS->stUrl.acHostHdr, pstReq->pcBearerOpt,
                    pstReq->pcContentType, pstReq->uBodyLen);
  }
  else
  {
    iHdr = snprintf(acHdr, sizeof(acHdr),
                    "POST %s HTTP/1.1\r\n"
                    "Host: %s\r\n"
                    "User-Agent: BotFlow-ASR/1.0\r\n"
                    "Accept: application/json\r\n"
                    "Content-Type: %s\r\n"
                    "Content-Length: %zu\r\n"
                    "Connection: keep-alive\r\n\r\n",
                    pstS->stUrl.acPath, pstS->stUrl.acHostHdr, pstReq->pcContentType,
                    pstReq->uBodyLen);
  }
  if ((iHdr <= 0) || ((size_t)iHdr >= sizeof(acHdr)))
  {
    dm_mem_zeroize(acHdr, sizeof(acHdr));
    return DM_RANGE;
  }

  uTotal = (size_t)iHdr + pstReq->uBodyLen;
  pstS->pu8ReqBuf = (uint8 *)dm_malloc_tag(uTotal, BF_MEM_TAG_HTTP);
  if (NULL == pstS->pu8ReqBuf)
  {
    dm_mem_zeroize(acHdr, sizeof(acHdr));
    return DM_ALLOC;
  }
  memcpy(pstS->pu8ReqBuf, acHdr, (size_t)iHdr);
  dm_mem_zeroize(acHdr, sizeof(acHdr));
  if (pstReq->uBodyLen > 0u)
  {
    memcpy(pstS->pu8ReqBuf + (size_t)iHdr, pstReq->pu8Body, pstReq->uBodyLen);
  }
  pstS->uReqLen = uTotal;
  return DM_OK;
}

static void voice_http__https_run_curl_work(dm_io voice_http_slot_st *pstS,
                                            dm_in const char *pcCurlBin,
                                            dm_in const char *pcCfgPath,
                                            dm_in const char *pcBodyPath)
{
  char acCtHdr[200];
  char acDataArg[540];
  char acMaxTime[16];
  const char *apcArgs[17];
  char *pcOut = NULL;
  size_t uOutLen = 0u;
  dm_proc_opt_st stOpt;
  dm_proc_res_st stRes;
  uint32 u32Sec = (pstS->u32TimeoutMs + 999u) / 1000u;
  uint32 u32Arg = 0u;

  if (u32Sec < 1u)
  {
    u32Sec = 1u;
  }
  (void)snprintf(acMaxTime, sizeof(acMaxTime), "%u", (unsigned)u32Sec);
  (void)snprintf(acCtHdr, sizeof(acCtHdr), "Content-Type: %s", pstS->acContentType);
  (void)snprintf(acDataArg, sizeof(acDataArg), "@%s", pcBodyPath);

  apcArgs[u32Arg++] = "-sS";
  apcArgs[u32Arg++] = "--proto";
  apcArgs[u32Arg++] = "=https";
  apcArgs[u32Arg++] = "--max-redirs";
  apcArgs[u32Arg++] = "0";
  apcArgs[u32Arg++] = "--max-time";
  apcArgs[u32Arg++] = acMaxTime;
  apcArgs[u32Arg++] = "-K";
  apcArgs[u32Arg++] = pcCfgPath;
  apcArgs[u32Arg++] = "-H";
  apcArgs[u32Arg++] = acCtHdr;
  apcArgs[u32Arg++] = "--data-binary";
  apcArgs[u32Arg++] = acDataArg;
  apcArgs[u32Arg++] = "-w";
  apcArgs[u32Arg++] = "\n%{http_code}";
  apcArgs[u32Arg++] = pstS->acFullUrl;
  apcArgs[u32Arg] = NULL;

  pcOut = (char *)dm_calloc_tag(1u, BF_VOICE_HTTP_RESP_MAX + 64u, BF_MEM_TAG_HTTP);
  if (NULL == pcOut)
  {
    pstS->iResultRc = DM_ALLOC;
    bf_str_copy(pstS->acErrMsg, sizeof(pstS->acErrMsg), "out of memory");
    return;
  }
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stRes, 0, sizeof(stRes));
  stOpt.pcExe = pcCurlBin;
  stOpt.ppcArgs = apcArgs;
  stOpt.u32TimeoutMs = pstS->u32TimeoutMs + 1000u;
  stOpt.u32MaxOutBytes = (uint32)(BF_VOICE_HTTP_RESP_MAX + 32u);
  stOpt.bHideWindow = DM_TRUE;
  pstS->iResultRc =
      proc_run_isolated(&stOpt, pcOut, BF_VOICE_HTTP_RESP_MAX + 32u, &uOutLen, &stRes);
  if ((DM_OK == pstS->iResultRc) && (DM_FALSE == stRes.bTimedOut) && (0 == stRes.iExitCode) &&
      (uOutLen > 0u))
  {
    char *pcLastNl = NULL;
    pcOut[uOutLen] = '\0';
    pcLastNl = strrchr(pcOut, '\n');
    if (NULL != pcLastNl)
    {
      pstS->i32HttpStatus = (int32)strtol(pcLastNl + 1, NULL, 10);
      *pcLastNl = '\0';
      pstS->pcRespBody = pcOut;
      pstS->uRespBodyLen = (size_t)(pcLastNl - pcOut);
      return;
    }
    pstS->iResultRc = DM_IO;
    bf_str_copy(pstS->acErrMsg, sizeof(pstS->acErrMsg), "invalid HTTPS output");
  }
  else
  {
    pstS->iResultRc = (DM_TRUE == stRes.bTimedOut) ? DM_TIMEOUT : DM_IO;
    bf_str_copy(pstS->acErrMsg, sizeof(pstS->acErrMsg),
                (DM_TRUE == stRes.bTimedOut) ? "HTTPS request timed out" : "HTTPS request failed");
  }
  dm_free_tag(pcOut);
}

static void voice_http__https_worker(dm_io dm_work_st *pstWork)
{
  voice_http_slot_st *pstS = (voice_http_slot_st *)dm_req_get_data((dm_req_st *)pstWork);
  char acCurlBin[512];
  char acTmpDir[384];
  char acCfgPath[512];
  char acBodyPath[512];
  char acCfgBuf[1024];
  uint8 au8Rand[8];
  size_t uTmpLen = sizeof(acTmpDir);

  if (NULL == pstS)
  {
    return;
  }
  memset(acCurlBin, 0, sizeof(acCurlBin));
  if (DM_FALSE == catalog_find_bin_in_path("curl", acCurlBin, sizeof(acCurlBin)))
  {
    pstS->iResultRc = DM_NOT_FOUND;
    bf_str_copy(pstS->acErrMsg, sizeof(pstS->acErrMsg), "HTTPS transport requires curl in PATH");
    return;
  }
  memset(acTmpDir, 0, sizeof(acTmpDir));
  if ((0 != dm_os_tmpdir(acTmpDir, &uTmpLen)) || ('\0' == acTmpDir[0]))
  {
    pstS->iResultRc = DM_IO;
    bf_str_copy(pstS->acErrMsg, sizeof(pstS->acErrMsg), "tmpdir unavailable");
    return;
  }
  memset(au8Rand, 0, sizeof(au8Rand));
  (void)dm_crypto_random(au8Rand, sizeof(au8Rand));
  (void)snprintf(acCfgPath, sizeof(acCfgPath), "%s/bf_vasr_%02x%02x%02x%02x%02x%02x%02x%02x.cfg",
                 acTmpDir, au8Rand[0], au8Rand[1], au8Rand[2], au8Rand[3], au8Rand[4], au8Rand[5],
                 au8Rand[6], au8Rand[7]);
  (void)snprintf(acBodyPath, sizeof(acBodyPath), "%s/bf_vasr_%02x%02x%02x%02x%02x%02x%02x%02x.bin",
                 acTmpDir, au8Rand[0], au8Rand[1], au8Rand[2], au8Rand[3], au8Rand[4], au8Rand[5],
                 au8Rand[6], au8Rand[7]);

  memset(acCfgBuf, 0, sizeof(acCfgBuf));
  if ('\0' != pstS->acBearer[0])
  {
    (void)snprintf(acCfgBuf, sizeof(acCfgBuf),
                   "header = \"Authorization: Bearer %s\"\n"
                   "header = \"Accept: application/json\"\n",
                   pstS->acBearer);
  }
  else
  {
    bf_str_copy(acCfgBuf, sizeof(acCfgBuf), "header = \"Accept: application/json\"\n");
  }
  dm_mem_zeroize(pstS->acBearer, sizeof(pstS->acBearer));

  if ((DM_OK != dm_fs_write_atomic(acCfgPath, acCfgBuf, strlen(acCfgBuf), 0600)) ||
      (DM_OK != dm_fs_write_atomic(acBodyPath, pstS->pu8BodyCopy, pstS->uBodyCopyLen, 0600)))
  {
    dm_mem_zeroize(acCfgBuf, sizeof(acCfgBuf));
    (void)dm_fs_rm_rf(acCfgPath);
    (void)dm_fs_rm_rf(acBodyPath);
    pstS->iResultRc = DM_IO;
    bf_str_copy(pstS->acErrMsg, sizeof(pstS->acErrMsg), "failed to stage HTTPS request");
    return;
  }
  dm_mem_zeroize(acCfgBuf, sizeof(acCfgBuf));

  voice_http__https_run_curl_work(pstS, acCurlBin, acCfgPath, acBodyPath);

  /* 覆零并删除临时凭据与载荷文件，0 残留 */
  {
    char acZero[64];
    memset(acZero, 0, sizeof(acZero));
    (void)dm_fs_write_atomic(acCfgPath, acZero, sizeof(acZero), 0600);
    (void)dm_fs_rm_rf(acCfgPath);
    (void)dm_fs_rm_rf(acBodyPath);
  }
}

static void voice_http__https_after(dm_io dm_work_st *pstWork, dm_in int iStatus)
{
  voice_http_slot_st *pstS = (voice_http_slot_st *)dm_req_get_data((dm_req_st *)pstWork);

  if (NULL == pstS)
  {
    return;
  }
  pstS->bWorkActive = DM_FALSE;
  if ((0 != iStatus) && (DM_OK == pstS->iResultRc))
  {
    pstS->iResultRc = DM_IO;
    bf_str_copy(pstS->acErrMsg, sizeof(pstS->acErrMsg), "HTTPS worker cancelled");
  }
  if ((DM_OK == pstS->iResultRc) && ((301 == pstS->i32HttpStatus) || (302 == pstS->i32HttpStatus) ||
                                     (303 == pstS->i32HttpStatus) || (307 == pstS->i32HttpStatus) ||
                                     (308 == pstS->i32HttpStatus)))
  {
    pstS->iResultRc = DM_PERM;
    bf_str_copy(pstS->acErrMsg, sizeof(pstS->acErrMsg),
                "HTTPS redirect refused to protect credentials");
  }
  pstS->bDone = DM_TRUE;
  voice_http__maybe_release(pstS);
}

static void voice_http__start_fresh_tcp(dm_io voice_http_slot_st *pstS)
{
  struct sockaddr_in stAddr4;
  struct sockaddr_in6 stAddr6;
  const struct sockaddr *pstSa = NULL;
  char acPort[16];
  struct addrinfo stHints;

  memset(&stAddr4, 0, sizeof(stAddr4));
  memset(&stAddr6, 0, sizeof(stAddr6));
  if (0 == voice_http__ascii_strncasecmp(pstS->stUrl.acHost, "localhost", 10u))
  {
    if (0 == dm_ip4_addr("127.0.0.1", (int)pstS->stUrl.u16Port, &stAddr4))
    {
      pstSa = (const struct sockaddr *)&stAddr4;
    }
  }
  else if (0 == dm_ip4_addr(pstS->stUrl.acHost, (int)pstS->stUrl.u16Port, &stAddr4))
  {
    pstSa = (const struct sockaddr *)&stAddr4;
  }
  else if (0 == dm_ip6_addr(pstS->stUrl.acHost, (int)pstS->stUrl.u16Port, &stAddr6))
  {
    pstSa = (const struct sockaddr *)&stAddr6;
  }
  if (NULL != pstSa)
  {
    voice_http__start_tcp_connect(pstS, pstSa);
    return;
  }

  memset(&stHints, 0, sizeof(stHints));
  stHints.ai_family = AF_UNSPEC;
  stHints.ai_socktype = SOCK_STREAM;
  (void)snprintf(acPort, sizeof(acPort), "%u", (unsigned)pstS->stUrl.u16Port);
  dm_req_set_data((dm_req_st *)&pstS->stGaiReq, pstS);
  pstS->bGaiActive = DM_TRUE;
  if (0 != dm_getaddrinfo(dm_default_loop(), &pstS->stGaiReq, voice_http__on_gai,
                          pstS->stUrl.acHost, acPort, &stHints))
  {
    pstS->bGaiActive = DM_FALSE;
    voice_http__finish(pstS, DM_IO, 0, NULL, 0u, "dm_getaddrinfo submit failed");
  }
}

static int voice_http__start_plain_tcp(dm_io voice_http_slot_st *pstS,
                                       dm_in const bf_voice_http_req_st *pstReq)
{
  dm_tcp_st *pstWarm = NULL;
  int iRc = DM_OK;

  iRc = voice_http__build_raw_req(pstS, pstReq);
  if (DM_OK != iRc)
  {
    memset(pstS, 0, sizeof(*pstS));
    return iRc;
  }
  if ((NULL == g_stVoiceHttpDl.pfOnDue) || (DM_TRUE == g_stVoiceHttpDl.bStopping))
  {
    bf_sched_deadline_init(&g_stVoiceHttpDl, voice_http__on_dl_due, NULL);
  }
  pstS->u64DeadlineMonoMs = (uint64)bf_now_mono_ms() + (uint64)pstS->u32TimeoutMs;
  voice_http__dl_rearm();

  pstWarm = bf_voice_pool_take(pstS->stUrl.acHost, pstS->stUrl.u16Port);
  if (NULL != pstWarm)
  {
    pstS->pstTcp = pstWarm;
    pstS->bTcpInit = DM_TRUE;
    pstS->bReusedConn = DM_TRUE;
    pstS->iOpenHandles++;
    dm_handle_set_data((dm_handle_st *)pstS->pstTcp, pstS);
    voice_http__send_on_tcp(pstS);
    return DM_OK;
  }
  voice_http__start_fresh_tcp(pstS);
  return DM_OK;
}

int bf_voice_http_post(dm_in const bf_voice_http_req_st *pstReq, dm_in bf_voice_http_done_cb pfDone,
                       dm_io void *pvUser)
{
  voice_http_slot_st *pstS = NULL;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((NULL == pstReq) || (NULL == pstReq->pcUrl) || (NULL == pstReq->pcContentType) ||
      ('\0' == pstReq->pcContentType[0]) || (NULL == pfDone) ||
      ((pstReq->uBodyLen > 0u) && (NULL == pstReq->pu8Body)))
  {
    return DM_INVALID;
  }
  if ((DM_FALSE == voice_http__check_hdr_val(pstReq->pcBearerOpt)) ||
      (DM_FALSE == voice_http__check_hdr_val(pstReq->pcContentType)))
  {
    return DM_INVALID;
  }
  iRc = bf_voice_check_asr_url(pstReq->pcUrl);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  for (u32I = 0u; u32I < BF_VOICE_HTTP_MAX_INFLIGHT; u32I++)
  {
    if (DM_FALSE == g_astHttpSlots[u32I].bUsed)
    {
      pstS = &g_astHttpSlots[u32I];
      break;
    }
  }
  if (NULL == pstS)
  {
    return DM_BUSY;
  }
  memset(pstS, 0, sizeof(*pstS));
  iRc = voice_http__parse_url(pstReq->pcUrl, &pstS->stUrl);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  pstS->bUsed = DM_TRUE;
  pstS->bHttps = pstS->stUrl.bHttps;
  pstS->u32TimeoutMs =
      (pstReq->u32TimeoutMs < BF_VOICE_TIMEOUT_MIN_MS)
          ? BF_VOICE_TIMEOUT_DEFAULT_MS
          : ((pstReq->u32TimeoutMs > BF_VOICE_TIMEOUT_MAX_MS) ? BF_VOICE_TIMEOUT_MAX_MS
                                                              : pstReq->u32TimeoutMs);
  pstS->pfDone = pfDone;
  pstS->pvUser = pvUser;
  bf_str_copy(pstS->acFullUrl, sizeof(pstS->acFullUrl), pstReq->pcUrl);
  bf_str_copy(pstS->acContentType, sizeof(pstS->acContentType), pstReq->pcContentType);

  if (DM_TRUE == pstS->bHttps)
  {
    if ((NULL != pstReq->pcBearerOpt) && ('\0' != pstReq->pcBearerOpt[0]))
    {
      bf_str_copy(pstS->acBearer, sizeof(pstS->acBearer), pstReq->pcBearerOpt);
    }
    if (pstReq->uBodyLen > 0u)
    {
      pstS->pu8BodyCopy = (uint8 *)dm_malloc_tag(pstReq->uBodyLen, BF_MEM_TAG_HTTP);
      if (NULL == pstS->pu8BodyCopy)
      {
        voice_http__zero_free_req(pstS);
        memset(pstS, 0, sizeof(*pstS));
        return DM_ALLOC;
      }
      memcpy(pstS->pu8BodyCopy, pstReq->pu8Body, pstReq->uBodyLen);
      pstS->uBodyCopyLen = pstReq->uBodyLen;
    }
    dm_req_set_data((dm_req_st *)&pstS->stWork, pstS);
    pstS->bWorkActive = DM_TRUE;
    if (0 != dm_queue_work(dm_default_loop(), &pstS->stWork, voice_http__https_worker,
                           voice_http__https_after))
    {
      pstS->bWorkActive = DM_FALSE;
      voice_http__zero_free_req(pstS);
      memset(pstS, 0, sizeof(*pstS));
      return DM_IO;
    }
    return DM_OK;
  }

  return voice_http__start_plain_tcp(pstS, pstReq);
}

void bf_voice_http_fini(void)
{
  bf_voice_pool_stats_st stStats;
  uint32 u32I = 0u;

  memset(&stStats, 0, sizeof(stStats));
  bf_voice_pool_stats_get(&stStats);
  if ((stStats.u64Hits > 0u) || (stStats.u64StaleRetries > 0u))
  {
    DM_LOG_INFO("voice_http_pool fini hits=%llu misses=%llu retries=%llu evictions=%llu",
                (unsigned long long)stStats.u64Hits, (unsigned long long)stStats.u64Misses,
                (unsigned long long)stStats.u64StaleRetries,
                (unsigned long long)stStats.u64Evictions);
  }
  bf_voice_pool_fini();
  bf_sched_deadline_fini(&g_stVoiceHttpDl);
  for (u32I = 0u; u32I < BF_VOICE_HTTP_MAX_INFLIGHT; u32I++)
  {
    voice_http_slot_st *pstS = &g_astHttpSlots[u32I];
    if (DM_FALSE == pstS->bUsed)
    {
      continue;
    }
    pstS->pfDone = NULL;
    pstS->bReturnToPool = DM_FALSE;
    if (DM_TRUE == pstS->bGaiActive)
    {
      (void)dm_cancel((dm_req_st *)&pstS->stGaiReq);
    }
    voice_http__finish(pstS, DM_LINK_ERR_STATE, 0, NULL, 0u, "voice module shutting down");
  }
}
