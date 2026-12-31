/**
 ******************************************************************************
 * @file    bf_api_proxy_wire.c
 * @brief   HTTP/1.1 请求头、响应头与 Chunked 十六进制长度无状态解析器（零 OS 头）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.proxy.wire"

#include "bf_api_proxy_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool_t bf__proxy_chunk_parse_hex(dm_in const char *pcLine, dm_out size_t *puOut)
{
  size_t uVal = 0u;
  size_t i = 0u;
  bool_t bAny = DM_FALSE;

  if ((NULL == pcLine) || (NULL == puOut))
  {
    return DM_FALSE;
  }
  while (('\0' != pcLine[i]) && (';' != pcLine[i]) && ('\r' != pcLine[i]) && (' ' != pcLine[i]))
  {
    char c = pcLine[i];
    uint32 u32D = 0u;
    if ((c >= '0') && (c <= '9'))
    {
      u32D = (uint32)(c - '0');
    }
    else if ((c >= 'a') && (c <= 'f'))
    {
      u32D = 10u + (uint32)(c - 'a');
    }
    else if ((c >= 'A') && (c <= 'F'))
    {
      u32D = 10u + (uint32)(c - 'A');
    }
    else
    {
      return DM_FALSE;
    }
    if (uVal > ((SIZE_MAX - (size_t)u32D) >> 4u))
    {
      return DM_FALSE;
    }
    uVal = (uVal << 4u) | (size_t)u32D;
    if (uVal > (size_t)BF_PROXY_MAX_REQ_BODY_BYTES)
    {
      return DM_FALSE;
    }
    bAny = DM_TRUE;
    i++;
  }
  *puOut = uVal;
  return bAny;
}

bool_t bf__proxy_is_safe_http_target(dm_in const char *pcTarget)
{
  size_t i = 0u;

  if ((NULL == pcTarget) || ('/' != pcTarget[0]))
  {
    return DM_FALSE;
  }
  if (NULL != strstr(pcTarget, ".."))
  {
    return DM_FALSE;
  }
  for (i = 0u; '\0' != pcTarget[i]; i++)
  {
    uint8 u8C = (uint8)pcTarget[i];
    if ((u8C <= 0x20u) || (u8C >= 0x7Fu))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

int bf__proxy_chunk_decode_buf(dm_in const char *pcIn, dm_in size_t uInLen,
                               dm_in size_t uMaxOutBytes, dm_io bf_jbuf_st *pstOut)
{
  size_t uPos = 0u;

  if ((NULL == pcIn) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  pstOut->uLen = 0u;
  if (NULL != pstOut->pcBuf)
  {
    pstOut->pcBuf[0] = '\0';
  }

  while (uPos < uInLen)
  {
    const char *pcCrlf = (const char *)memchr(pcIn + uPos, '\n', uInLen - uPos);
    size_t uLineLen = 0u;
    char acLine[128];
    size_t uChunkSz = 0u;

    if (NULL == pcCrlf)
    {
      if ((uInLen - uPos) > BF_PROXY_MAX_SSE_LINE_BYTES)
      {
        return DM_OVERFLOW;
      }
      return 0; /* Need more bytes */
    }
    uLineLen = (size_t)(pcCrlf - (pcIn + uPos));
    if (uLineLen > BF_PROXY_MAX_SSE_LINE_BYTES)
    {
      return DM_OVERFLOW;
    }
    if ((uLineLen > 0u) && ('\r' == pcIn[uPos + uLineLen - 1u]))
    {
      uLineLen--;
    }
    if (uLineLen >= sizeof(acLine))
    {
      return DM_HTTP_BAD_REQ;
    }
    memcpy(acLine, pcIn + uPos, uLineLen);
    acLine[uLineLen] = '\0';
    if (DM_FALSE == bf__proxy_chunk_parse_hex(acLine, &uChunkSz))
    {
      return DM_HTTP_BAD_REQ;
    }
    uPos = (size_t)((pcCrlf + 1u) - pcIn);

    if (0u == uChunkSz)
    {
      /* Need trailing CRLF (or empty trailer ending with CRLF) */
      if ((uPos + 2u <= uInLen) && ('\r' == pcIn[uPos]) && ('\n' == pcIn[uPos + 1u]))
      {
        return 1;
      }
      if ((uPos + 1u <= uInLen) && ('\n' == pcIn[uPos]))
      {
        return 1;
      }
      return 0;
    }
    if ((uChunkSz > uMaxOutBytes) || (pstOut->uLen > (uMaxOutBytes - uChunkSz)))
    {
      return DM_OVERFLOW;
    }
    if ((uInLen - uPos) < (uChunkSz + 2u))
    {
      return 0; /* Need more bytes */
    }
    if (DM_OK != bf_jbuf_append_n(pstOut, pcIn + uPos, uChunkSz))
    {
      return DM_ALLOC;
    }
    uPos += uChunkSz;
    if (('\r' != pcIn[uPos]) || ('\n' != pcIn[uPos + 1u]))
    {
      return DM_HTTP_BAD_REQ;
    }
    uPos += 2u;
  }
  return 0;
}

static void bf__proxy_apply_up_hdr_line(dm_in const char *pcLine, dm_in size_t uLLen,
                                        dm_io bf_proxy_http_resp_hdr_st *pstOut)
{
  const char *pcColon = (const char *)memchr(pcLine, ':', uLLen);
  size_t uKLen = 0u;
  const char *pcV = NULL;
  size_t uVLen = 0u;

  if (NULL == pcColon)
  {
    return;
  }
  uKLen = (size_t)(pcColon - pcLine);
  pcV = pcColon + 1u;
  uVLen = (size_t)((pcLine + uLLen) - pcV);
  while ((uVLen > 0u) && ((' ' == *pcV) || ('\t' == *pcV)))
  {
    pcV++;
    uVLen--;
  }
  if ((12u == uKLen) && (0 == bf__proxy_strncasecmp(pcLine, "content-type", 12u)))
  {
    size_t uCp = (uVLen < (sizeof(pstOut->acContentType) - 1u))
                     ? uVLen
                     : (sizeof(pstOut->acContentType) - 1u);
    memcpy(pstOut->acContentType, pcV, uCp);
    pstOut->acContentType[uCp] = '\0';
    if (NULL != strstr(pstOut->acContentType, "text/event-stream"))
    {
      pstOut->bIsSse = DM_TRUE;
    }
  }
  else if ((14u == uKLen) && (0 == bf__proxy_strncasecmp(pcLine, "content-length", 14u)))
  {
    char acTmp[32];
    size_t uCp = (uVLen < (sizeof(acTmp) - 1u)) ? uVLen : (sizeof(acTmp) - 1u);
    memcpy(acTmp, pcV, uCp);
    acTmp[uCp] = '\0';
    pstOut->u64ContentLen = (uint64)strtoull(acTmp, NULL, 10);
    pstOut->bHasContentLen = DM_TRUE;
  }
  else if ((17u == uKLen) && (0 == bf__proxy_strncasecmp(pcLine, "transfer-encoding", 17u)))
  {
    if ((uVLen >= 7u) && (0 == bf__proxy_strncasecmp(pcV, "chunked", 7u)))
    {
      pstOut->bIsChunked = DM_TRUE;
    }
  }
}

bool_t bf__proxy_parse_up_headers(dm_in const char *pcHdr, dm_in size_t uHdrLen,
                                  dm_out bf_proxy_http_resp_hdr_st *pstOut)
{
  const char *pcLine = pcHdr;
  const char *pcEnd = pcHdr + uHdrLen;
  bool_t bFirstLine = DM_TRUE;

  if ((NULL == pcHdr) || (NULL == pstOut))
  {
    return DM_FALSE;
  }
  memset(pstOut, 0, sizeof(*pstOut));

  while (pcLine < pcEnd)
  {
    const char *pcNl = (const char *)memchr(pcLine, '\n', (size_t)(pcEnd - pcLine));
    size_t uLLen = (NULL != pcNl) ? (size_t)(pcNl - pcLine) : (size_t)(pcEnd - pcLine);
    while ((uLLen > 0u) && ('\r' == pcLine[uLLen - 1u]))
    {
      uLLen--;
    }

    if (DM_TRUE == bFirstLine)
    {
      const char *pcSp = (const char *)memchr(pcLine, ' ', uLLen);
      bFirstLine = DM_FALSE;
      if (NULL == pcSp)
      {
        return DM_FALSE;
      }
      pstOut->iStatus = (int)strtol(pcSp + 1u, NULL, 10);
      if (pstOut->iStatus < 100)
      {
        return DM_FALSE;
      }
    }
    else if (uLLen > 0u)
    {
      bf__proxy_apply_up_hdr_line(pcLine, uLLen, pstOut);
    }

    if (NULL == pcNl)
    {
      break;
    }
    pcLine = pcNl + 1u;
  }
  return DM_TRUE;
}

static void proxy__copy_hdr_slice(dm_out char *pcDst, dm_in size_t uCap, dm_in const char *pcSrc,
                                  dm_in size_t uLen)
{
  size_t uCp = (uLen < (uCap - 1u)) ? uLen : (uCap - 1u);

  if ((NULL == pcDst) || (0u == uCap))
  {
    return;
  }
  if (uCp > 0u)
  {
    memcpy(pcDst, pcSrc, uCp);
  }
  pcDst[uCp] = '\0';
}

static bool_t proxy__parse_client_req_line(dm_in const char *pcLine, dm_in size_t uLLen,
                                           dm_out bf_proxy_http_req_hdr_st *pstOut)
{
  const char *pcSp1 = (const char *)memchr(pcLine, ' ', uLLen);
  const char *pcSp2 = NULL;
  const char *pcQ = NULL;
  size_t uMLen = 0u;
  size_t uTLen = 0u;

  if (NULL == pcSp1)
  {
    return DM_FALSE;
  }
  uMLen = (size_t)(pcSp1 - pcLine);
  if ((0u == uMLen) || (uMLen >= sizeof(pstOut->acMethod)))
  {
    return DM_FALSE;
  }
  memcpy(pstOut->acMethod, pcLine, uMLen);
  pstOut->acMethod[uMLen] = '\0';

  pcSp2 = (const char *)memchr(pcSp1 + 1u, ' ', (size_t)((pcLine + uLLen) - (pcSp1 + 1u)));
  if (NULL == pcSp2)
  {
    return DM_FALSE;
  }
  uTLen = (size_t)(pcSp2 - (pcSp1 + 1u));
  pcQ = (const char *)memchr(pcSp1 + 1u, '?', uTLen);
  if (NULL != pcQ)
  {
    size_t uPLen = (size_t)(pcQ - (pcSp1 + 1u));
    size_t uQLen = uTLen - uPLen - 1u;
    proxy__copy_hdr_slice(pstOut->acPath, sizeof(pstOut->acPath), pcSp1 + 1u, uPLen);
    proxy__copy_hdr_slice(pstOut->acQuery, sizeof(pstOut->acQuery), pcQ + 1u, uQLen);
    return DM_TRUE;
  }
  proxy__copy_hdr_slice(pstOut->acPath, sizeof(pstOut->acPath), pcSp1 + 1u, uTLen);
  return DM_TRUE;
}

static void proxy__apply_client_hdr_line(dm_in const char *pcLine, dm_in size_t uLLen,
                                         dm_io bf_proxy_http_req_hdr_st *pstOut)
{
  const char *pcColon = (const char *)memchr(pcLine, ':', uLLen);
  size_t uKLen = 0u;
  const char *pcV = NULL;
  size_t uVLen = 0u;

  if (NULL == pcColon)
  {
    return;
  }
  uKLen = (size_t)(pcColon - pcLine);
  pcV = pcColon + 1u;
  uVLen = (size_t)((pcLine + uLLen) - pcV);
  while ((uVLen > 0u) && ((' ' == *pcV) || ('\t' == *pcV)))
  {
    pcV++;
    uVLen--;
  }

  if ((13u == uKLen) && (0 == bf__proxy_strncasecmp(pcLine, "authorization", 13u)))
  {
    if ((uVLen > 7u) && (0 == bf__proxy_strncasecmp(pcV, "Bearer ", 7u)))
    {
      proxy__copy_hdr_slice(pstOut->acInToken, sizeof(pstOut->acInToken), pcV + 7u, uVLen - 7u);
    }
    return;
  }
  if (((9u == uKLen) && (0 == bf__proxy_strncasecmp(pcLine, "x-api-key", 9u))) ||
      ((14u == uKLen) && (0 == bf__proxy_strncasecmp(pcLine, "x-goog-api-key", 14u))))
  {
    if ('\0' == pstOut->acInToken[0])
    {
      proxy__copy_hdr_slice(pstOut->acInToken, sizeof(pstOut->acInToken), pcV, uVLen);
    }
    return;
  }
  if ((17u == uKLen) && (0 == bf__proxy_strncasecmp(pcLine, "x-bf-proxy-vendor", 17u)))
  {
    proxy__copy_hdr_slice(pstOut->acVendorHint, sizeof(pstOut->acVendorHint), pcV, uVLen);
    return;
  }
  if ((12u == uKLen) && (0 == bf__proxy_strncasecmp(pcLine, "x-bf-proj-id", 12u)))
  {
    char acTmp[32];
    proxy__copy_hdr_slice(acTmp, sizeof(acTmp), pcV, uVLen);
    pstOut->i64ProjID = (int64)strtoll(acTmp, NULL, 10);
    return;
  }
  if ((12u == uKLen) && (0 == bf__proxy_strncasecmp(pcLine, "content-type", 12u)))
  {
    proxy__copy_hdr_slice(pstOut->acContentType, sizeof(pstOut->acContentType), pcV, uVLen);
    return;
  }
  if ((14u == uKLen) && (0 == bf__proxy_strncasecmp(pcLine, "content-length", 14u)))
  {
    char acTmp[32];
    proxy__copy_hdr_slice(acTmp, sizeof(acTmp), pcV, uVLen);
    pstOut->u64ContentLen = (uint64)strtoull(acTmp, NULL, 10);
    return;
  }
  if ((17u == uKLen) && (0 == bf__proxy_strncasecmp(pcLine, "transfer-encoding", 17u)))
  {
    if ((7u == uVLen) && (0 == bf__proxy_strncasecmp(pcV, "chunked", 7u)))
    {
      pstOut->bChunked = DM_TRUE;
    }
    else
    {
      pstOut->bUnsupportedTe = DM_TRUE;
    }
    return;
  }
  if ((17u == uKLen) && (0 == bf__proxy_strncasecmp(pcLine, "anthropic-version", 17u)))
  {
    proxy__copy_hdr_slice(pstOut->stFwd.acAnthropicVer, sizeof(pstOut->stFwd.acAnthropicVer), pcV,
                          uVLen);
  }
  else if ((14u == uKLen) && (0 == bf__proxy_strncasecmp(pcLine, "anthropic-beta", 14u)))
  {
    proxy__copy_hdr_slice(pstOut->stFwd.acAnthropicBeta, sizeof(pstOut->stFwd.acAnthropicBeta), pcV,
                          uVLen);
  }
  else if ((12u == uKLen) && (0 == bf__proxy_strncasecmp(pcLine, "http-referer", 12u)))
  {
    proxy__copy_hdr_slice(pstOut->stFwd.acHttpReferer, sizeof(pstOut->stFwd.acHttpReferer), pcV,
                          uVLen);
  }
  else if ((7u == uKLen) && (0 == bf__proxy_strncasecmp(pcLine, "x-title", 7u)))
  {
    proxy__copy_hdr_slice(pstOut->stFwd.acXTitle, sizeof(pstOut->stFwd.acXTitle), pcV, uVLen);
  }
  else if ((6u == uKLen) && (0 == bf__proxy_strncasecmp(pcLine, "accept", 6u)))
  {
    proxy__copy_hdr_slice(pstOut->stFwd.acAccept, sizeof(pstOut->stFwd.acAccept), pcV, uVLen);
  }
}

bool_t bf__proxy_parse_client_headers(dm_in const char *pcHdr, dm_in size_t uHdrLen,
                                      dm_out bf_proxy_http_req_hdr_st *pstOut)
{
  const char *pcLine = pcHdr;
  const char *pcEnd = pcHdr + uHdrLen;
  bool_t bFirstLine = DM_TRUE;

  if ((NULL == pcHdr) || (NULL == pstOut))
  {
    return DM_FALSE;
  }
  memset(pstOut, 0, sizeof(*pstOut));

  while (pcLine < pcEnd)
  {
    const char *pcNl = (const char *)memchr(pcLine, '\n', (size_t)(pcEnd - pcLine));
    size_t uLLen = (NULL != pcNl) ? (size_t)(pcNl - pcLine) : (size_t)(pcEnd - pcLine);
    while ((uLLen > 0u) && ('\r' == pcLine[uLLen - 1u]))
    {
      uLLen--;
    }

    if (DM_TRUE == bFirstLine)
    {
      bFirstLine = DM_FALSE;
      if (DM_FALSE == proxy__parse_client_req_line(pcLine, uLLen, pstOut))
      {
        return DM_FALSE;
      }
    }
    else if (uLLen > 0u)
    {
      proxy__apply_client_hdr_line(pcLine, uLLen, pstOut);
    }

    if (NULL == pcNl)
    {
      break;
    }
    pcLine = pcNl + 1u;
  }
  return DM_TRUE;
}

static int wire__append_hdr_kv(dm_io bf_jbuf_st *pstWire, dm_in const char *pcName,
                               dm_in const char *pcVal)
{
  int iRc = DM_OK;
  if ((NULL == pcVal) || ('\0' == pcVal[0]))
  {
    return DM_OK;
  }
  iRc = bf_jbuf_append_s(pstWire, pcName);
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstWire, ": ");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstWire, pcVal);
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstWire, "\r\n");
  return iRc;
}

int bf__proxy_build_up_wire_req_ex(dm_in const char *pcMethod, dm_in const char *pcOutPath,
                                   dm_in const bf_proxy_url_parts_st *pstUrl,
                                   dm_in bool_t bPrependBasePath, dm_in const char *pcContentType,
                                   dm_in bf_proxy_auth_mode_et eAuthMode,
                                   dm_in const char *pcSecret, dm_in const char *pcBody,
                                   dm_in size_t uBodyLen,
                                   dm_in const bf_proxy_wire_extra_st *pstExtraOpt,
                                   dm_io bf_jbuf_st *pstWire)
{
  char acHostHdr[384];
  int iN = 0;
  int iRc = DM_OK;
  bool_t bOmitPort = ((DM_TRUE == pstUrl->bIsHttps) && (443u == pstUrl->u16Port)) ||
                     ((DM_FALSE == pstUrl->bIsHttps) && (80u == pstUrl->u16Port));
  const char *pcTarget = ((NULL != pcOutPath) && ('\0' != pcOutPath[0])) ? pcOutPath : "/";
  const bf_proxy_fwd_hdrs_st *pstFwd = (NULL != pstExtraOpt) ? pstExtraOpt->pstFwd : NULL;
  bool_t bIsAnth = (NULL != pstExtraOpt) ? pstExtraOpt->bIsAnthropicCompat : DM_FALSE;

  iRc = bf_jbuf_append_s(pstWire, pcMethod);
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_c(pstWire, ' ');
  }
  if ((DM_OK == iRc) && (DM_TRUE == bPrependBasePath) && ('\0' != pstUrl->acBasePath[0]))
  {
    iRc = bf_jbuf_append_s(pstWire, pstUrl->acBasePath);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(pstWire, pcTarget);
  }
  if ((DM_OK == iRc) && (BF_PROXY_AUTH_QUERY == eAuthMode) && (NULL != pcSecret) &&
      ('\0' != pcSecret[0]))
  {
    iRc = bf_jbuf_append_s(pstWire, (NULL != strchr(pcTarget, '?')) ? "&key=" : "?key=");
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstWire, pcSecret);
    }
  }
  if (DM_OK == iRc)
  {
    const char *pcCt = ((NULL != pcContentType) && ('\0' != pcContentType[0])) ? pcContentType
                                                                               : "application/json";
    if (DM_TRUE == bOmitPort)
    {
      iN = snprintf(acHostHdr, sizeof(acHostHdr),
                    " HTTP/1.1\r\nHost: %s\r\nContent-Type: %s\r\n"
                    "Content-Length: %zu\r\nConnection: close\r\n",
                    pstUrl->acHost, pcCt, uBodyLen);
    }
    else
    {
      iN = snprintf(acHostHdr, sizeof(acHostHdr),
                    " HTTP/1.1\r\nHost: %s:%u\r\nContent-Type: %s\r\n"
                    "Content-Length: %zu\r\nConnection: close\r\n",
                    pstUrl->acHost, (unsigned)pstUrl->u16Port, pcCt, uBodyLen);
    }
    if ((iN > 0) && ((size_t)iN < sizeof(acHostHdr)))
    {
      iRc = bf_jbuf_append_n(pstWire, acHostHdr, (size_t)iN);
    }
  }
  if (DM_OK == iRc)
  {
    const char *pcAnthVer =
        ((NULL != pstFwd) && ('\0' != pstFwd->acAnthropicVer[0])) ? pstFwd->acAnthropicVer : "";
    if (('\0' == pcAnthVer[0]) && (DM_TRUE == bIsAnth))
    {
      pcAnthVer = "2023-06-01";
    }
    iRc = wire__append_hdr_kv(pstWire, "anthropic-version", pcAnthVer);
  }
  if ((DM_OK == iRc) && (NULL != pstFwd))
  {
    iRc = wire__append_hdr_kv(pstWire, "anthropic-beta", pstFwd->acAnthropicBeta);
    if (DM_OK == iRc)
      iRc = wire__append_hdr_kv(pstWire, "HTTP-Referer", pstFwd->acHttpReferer);
    if (DM_OK == iRc)
      iRc = wire__append_hdr_kv(pstWire, "X-Title", pstFwd->acXTitle);
    if (DM_OK == iRc)
      iRc = wire__append_hdr_kv(pstWire, "Accept", pstFwd->acAccept);
  }
  if ((DM_OK == iRc) && (NULL != pcSecret) && ('\0' != pcSecret[0]))
  {
    if (BF_PROXY_AUTH_BEARER == eAuthMode)
    {
      iRc = bf_jbuf_append_s(pstWire, "Authorization: Bearer ");
      if (DM_OK == iRc)
      {
        iRc = bf_jbuf_append_s(pstWire, pcSecret);
      }
      if (DM_OK == iRc)
      {
        iRc = bf_jbuf_append_s(pstWire, "\r\n");
      }
    }
    else if (BF_PROXY_AUTH_X_API_KEY == eAuthMode)
    {
      iRc = bf_jbuf_append_s(pstWire, "x-api-key: ");
      if (DM_OK == iRc)
      {
        iRc = bf_jbuf_append_s(pstWire, pcSecret);
      }
      if (DM_OK == iRc)
      {
        iRc = bf_jbuf_append_s(pstWire, "\r\n");
      }
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(pstWire, "\r\n");
  }
  if ((DM_OK == iRc) && (uBodyLen > 0u) && (NULL != pcBody))
  {
    iRc = bf_jbuf_append_n(pstWire, pcBody, uBodyLen);
  }
  return iRc;
}

void bf__proxy_tail_capture(dm_io char *pcTail, dm_in size_t uCap, dm_io size_t *puLen,
                            dm_in const char *pcData, dm_in size_t uLen)
{
  size_t uMax = 0u;
  if ((NULL == pcTail) || (NULL == puLen) || (NULL == pcData) || (uCap <= 1u) || (0u == uLen))
  {
    return;
  }
  uMax = uCap - 1u;
  if (uLen >= uMax)
  {
    memcpy(pcTail, pcData + (uLen - uMax), uMax);
    pcTail[uMax] = '\0';
    *puLen = uMax;
    return;
  }
  if ((*puLen + uLen) > uMax)
  {
    size_t uKeep = uMax - uLen;
    memmove(pcTail, pcTail + (*puLen - uKeep), uKeep);
    *puLen = uKeep;
  }
  memcpy(pcTail + *puLen, pcData, uLen);
  *puLen += uLen;
  pcTail[*puLen] = '\0';
}

static bool_t bf__proxy_parse_usage_json(dm_in const char *pcJson, dm_in size_t uLen,
                                         dm_io bf_proxy_usage_ev_st *pstOut)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int64 i64In = 0;
  int64 i64Out = 0;
  int64 i64Cr = 0;
  int64 i64Cc = 0;
  const char *pcModel = NULL;

  pstDoc = dm_json_read(pcJson, uLen, 65536u, NULL);
  if (NULL == pstDoc)
  {
    return DM_FALSE;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcModel = dm_json_str(pstRoot, "/model", dm_json_str(pstRoot, "/message/model", ""));
  if (('\0' != pcModel[0]) && ('\0' == pstOut->acModel[0]))
  {
    bf_str_copy(pstOut->acModel, sizeof(pstOut->acModel), pcModel);
  }
  i64In =
      dm_json_int(pstRoot, "/usage/input_tokens",
                  dm_json_int(pstRoot, "/usage/prompt_tokens",
                              dm_json_int(pstRoot, "/usageMetadata/promptTokenCount",
                                          dm_json_int(pstRoot, "/message/usage/input_tokens", 0))));
  i64Out = dm_json_int(
      pstRoot, "/usage/output_tokens",
      dm_json_int(pstRoot, "/usage/completion_tokens",
                  dm_json_int(pstRoot, "/usageMetadata/candidatesTokenCount",
                              dm_json_int(pstRoot, "/message/usage/output_tokens", 0))));
  i64Cr = dm_json_int(pstRoot, "/usage/cache_read_input_tokens",
                      dm_json_int(pstRoot, "/usageMetadata/cachedContentTokenCount", 0));
  i64Cc = dm_json_int(pstRoot, "/usage/cache_creation_input_tokens", 0);
  dm_json_doc_free(pstDoc);

  if (i64In > pstOut->i64InputTokens)
  {
    pstOut->i64InputTokens = i64In;
  }
  if (i64Out > pstOut->i64OutputTokens)
  {
    pstOut->i64OutputTokens = i64Out;
  }
  if (i64Cr > pstOut->i64CacheReadTokens)
  {
    pstOut->i64CacheReadTokens = i64Cr;
  }
  if (i64Cc > pstOut->i64CacheCreateTokens)
  {
    pstOut->i64CacheCreateTokens = i64Cc;
  }
  return ((pstOut->i64InputTokens > 0) || (pstOut->i64OutputTokens > 0) ||
          (pstOut->i64CacheReadTokens > 0))
             ? DM_TRUE
             : DM_FALSE;
}

bool_t bf__proxy_extract_passthrough_usage(dm_in const char *pcBuf, dm_in size_t uLen,
                                           dm_io bf_proxy_usage_ev_st *pstOut)
{
  const char *pcP = pcBuf;
  const char *pcEnd = NULL;
  bool_t bFound = DM_FALSE;

  if ((NULL == pcBuf) || (0u == uLen) || (NULL == pstOut))
  {
    return DM_FALSE;
  }
  if (DM_TRUE == bf__proxy_parse_usage_json(pcBuf, uLen, pstOut))
  {
    return DM_TRUE;
  }
  pcEnd = pcBuf + uLen;
  while (pcP < pcEnd)
  {
    const char *pcNl = (const char *)memchr(pcP, '\n', (size_t)(pcEnd - pcP));
    size_t uLineLen = (NULL != pcNl) ? (size_t)(pcNl - pcP) : (size_t)(pcEnd - pcP);
    if ((uLineLen > 6u) && (0 == strncmp(pcP, "data:", 5u)))
    {
      const char *pcJ = pcP + 5u;
      size_t uJLen = uLineLen - 5u;
      while ((uJLen > 0u) && ((' ' == *pcJ) || ('\t' == *pcJ)))
      {
        pcJ++;
        uJLen--;
      }
      if ((uJLen > 1u) && ('{' == *pcJ) &&
          (DM_TRUE == bf__proxy_parse_usage_json(pcJ, uJLen, pstOut)))
      {
        bFound = DM_TRUE;
      }
    }
    pcP = (NULL != pcNl) ? (pcNl + 1) : pcEnd;
  }
  return bFound;
}

void bf__proxy_chunk_dec_reset(dm_io bf_proxy_chunk_dec_st *pstDec)
{
  if (NULL == pstDec)
  {
    return;
  }
  pstDec->u8State = 0u;
  pstDec->uChunkRem = 0u;
  pstDec->stLine.uLen = 0u;
  if (NULL != pstDec->stLine.pcBuf)
  {
    pstDec->stLine.pcBuf[0] = '\0';
  }
}

int bf__proxy_chunk_dec_feed(dm_io bf_proxy_chunk_dec_st *pstDec, dm_in const char *pcData,
                             dm_in size_t uLen, dm_in bf_proxy_chunk_data_cb pfOnData,
                             dm_io void *pvUser)
{
  size_t i = 0u;
  int iRc = DM_OK;

  if ((NULL == pstDec) || (NULL == pfOnData))
  {
    return DM_INVALID;
  }
  while ((i < uLen) && (DM_OK == iRc) && (3u != pstDec->u8State))
  {
    if (0u == pstDec->u8State)
    {
      if ('\n' == pcData[i])
      {
        size_t uSz = 0u;
        const char *pcLine = (NULL != pstDec->stLine.pcBuf) ? pstDec->stLine.pcBuf : "";
        if (DM_FALSE == bf__proxy_chunk_parse_hex(pcLine, &uSz))
        {
          return DM_HTTP_BAD_REQ;
        }
        pstDec->stLine.uLen = 0u;
        if (0u == uSz)
        {
          pstDec->u8State = 3u;
        }
        else
        {
          pstDec->uChunkRem = uSz;
          pstDec->u8State = 1u;
        }
      }
      else if ('\r' != pcData[i])
      {
        if (pstDec->stLine.uLen >= BF_PROXY_MAX_SSE_LINE_BYTES)
        {
          return DM_OVERFLOW;
        }
        iRc = bf_jbuf_append_c(&pstDec->stLine, pcData[i]);
      }
      i++;
    }
    else if (1u == pstDec->u8State)
    {
      size_t uAvail = uLen - i;
      size_t uTake = (uAvail < pstDec->uChunkRem) ? uAvail : pstDec->uChunkRem;
      iRc = pfOnData(pvUser, pcData + i, uTake);
      i += uTake;
      pstDec->uChunkRem -= uTake;
      if (0u == pstDec->uChunkRem)
      {
        pstDec->u8State = 2u;
      }
    }
    else if (2u == pstDec->u8State)
    {
      if ('\n' == pcData[i])
      {
        pstDec->u8State = 0u;
      }
      i++;
    }
  }
  return iRc;
}
