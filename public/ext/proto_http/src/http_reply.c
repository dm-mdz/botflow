/**
 ******************************************************************************
 * @file    http_reply.c
 * @brief   DM HTTP 响应/HEAD 帧序列化、SSE 推流、TX 队列/在途双维度背压查询与 RFC 9110
 *          Range 206 单字节区间解析器实现。
 *          线程约束：dm_http_range_parse 任意线程安全；其余公开 API 仅在 dm_default_loop() 调用。
 ******************************************************************************
 */

#define DM_LOG_MOD "link.http"
#include "proto_http_internal.h"
#include <dm.h>
#include <dm/link.h>
#include <dm/link_http.h>
#include <dm/list.h>
#include <dm/mem.h>

#include <limits.h> /* UINT_MAX */
#include <stdint.h> /* SIZE_MAX / UINT64_MAX */
#include <stdio.h>  /* snprintf */
#include <string.h> /* memchr / memcpy / memset / strchr / strlen */

/* ============================ 状态短语与响应头校验 ============================ */

static const char *dm__http_status_text(dm_in int iStatus)
{
  static const int s_aiCodes[] = {101, 200, 201, 204, 206, 400, 401, 403, 404, 405,
                                  408, 409, 413, 416, 422, 431, 500, 502, 503, 504};
  static const char *const s_apcTexts[] = {"Switching Protocols",
                                           "OK",
                                           "Created",
                                           "No Content",
                                           "Partial Content",
                                           "Bad Request",
                                           "Unauthorized",
                                           "Forbidden",
                                           "Not Found",
                                           "Method Not Allowed",
                                           "Request Timeout",
                                           "Conflict",
                                           "Payload Too Large",
                                           "Range Not Satisfiable",
                                           "Unprocessable Entity",
                                           "Request Header Fields Too Large",
                                           "Internal Server Error",
                                           "Bad Gateway",
                                           "Service Unavailable",
                                           "Gateway Timeout"};
  size_t uI = 0u;

  for (uI = 0u; uI < ARRAY_SIZE(s_aiCodes); uI++)
  {
    if (s_aiCodes[uI] == iStatus)
    {
      return s_apcTexts[uI];
    }
  }
  return "OK";
}

static int dm__http_hdr_name_is_valid(dm_in const char *pcName, dm_out size_t *puLen)
{
  size_t uI = 0u;

  if ((NULL == pcName) || ('\0' == pcName[0]))
  {
    return 0;
  }
  for (uI = 0u; '\0' != pcName[uI]; uI++)
  {
    uint8 u8Ch = (uint8)pcName[uI];
    int iAlnum = ((u8Ch >= (uint8)'A') && (u8Ch <= (uint8)'Z')) ||
                 ((u8Ch >= (uint8)'a') && (u8Ch <= (uint8)'z')) ||
                 ((u8Ch >= (uint8)'0') && (u8Ch <= (uint8)'9'));
    if ((!iAlnum) && (NULL == strchr("!#$%&'*+-.^_`|~", (int)u8Ch)))
    {
      return 0;
    }
  }
  if ((0 == dm__http_strcasecmp(pcName, "content-length")) ||
      (0 == dm__http_strcasecmp(pcName, "transfer-encoding")) ||
      (0 == dm__http_strcasecmp(pcName, "connection")) ||
      (0 == dm__http_strcasecmp(pcName, "content-type")))
  {
    return 0;
  }
  *puLen = uI;
  return 1;
}

static int dm__http_hdr_val_is_valid(dm_in const char *pcVal, dm_out size_t *puLen)
{
  size_t uI = 0u;

  if (NULL == pcVal)
  {
    return 0;
  }
  for (uI = 0u; '\0' != pcVal[uI]; uI++)
  {
    uint8 u8Ch = (uint8)pcVal[uI];
    if (((u8Ch < 0x20u) && (0x09u != u8Ch)) || (0x7Fu == u8Ch))
    {
      return 0;
    }
  }
  if (NULL != puLen)
  {
    *puLen = uI;
  }
  return 1;
}

static int dm__http_extra_hdrs_validate(dm_in const dm_http_hdr_kv_st *pastExtraHdrs,
                                        dm_in uint32 u32ExtraHdrCount, dm_in size_t uBaseLen,
                                        dm_out size_t *puHdrLen)
{
  size_t uHdrLen = uBaseLen;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < u32ExtraHdrCount; u32I++)
  {
    size_t uNameLen = 0u;
    size_t uValLen = 0u;

    if ((!dm__http_hdr_name_is_valid(pastExtraHdrs[u32I].pcName, &uNameLen)) ||
        (!dm__http_hdr_val_is_valid(pastExtraHdrs[u32I].pcValue, &uValLen)))
    {
      return DM_INVALID;
    }
    if ((uNameLen > DM_HTTP_MAX_HEADER_BYTES) || (uValLen > DM_HTTP_MAX_HEADER_BYTES) ||
        ((uNameLen + uValLen + 4u) > ((DM_HTTP_MAX_HEADER_BYTES - 2u) - uHdrLen)))
    {
      return DM_OVERFLOW;
    }
    uHdrLen += uNameLen + uValLen + 4u;
  }
  *puHdrLen = uHdrLen + 2u;
  return DM_OK;
}

static size_t dm__http_extra_hdrs_write(dm_out uint8 *pu8Dst, dm_in size_t uOff,
                                        dm_in const dm_http_hdr_kv_st *pastExtraHdrs,
                                        dm_in uint32 u32ExtraHdrCount)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < u32ExtraHdrCount; u32I++)
  {
    const dm_http_hdr_kv_st *pstKv = &pastExtraHdrs[u32I];
    size_t uNLen = strlen(pstKv->pcName);
    size_t uVLen = strlen(pstKv->pcValue);

    memcpy(pu8Dst + uOff, pstKv->pcName, uNLen);
    pu8Dst[uOff + uNLen] = (uint8)':';
    pu8Dst[uOff + uNLen + 1u] = (uint8)' ';
    uOff += uNLen + 2u;
    if (uVLen > 0u)
    {
      memcpy(pu8Dst + uOff, pstKv->pcValue, uVLen);
      uOff += uVLen;
    }
    pu8Dst[uOff] = (uint8)'\r';
    pu8Dst[uOff + 1u] = (uint8)'\n';
    uOff += 2u;
  }
  pu8Dst[uOff] = (uint8)'\r';
  pu8Dst[uOff + 1u] = (uint8)'\n';
  return uOff + 2u;
}

static void dm__http_reply_commit_state(dm_io dm__http_conn_st *pstConn, dm_in uint8 u8Close)
{
  pstConn->u8Replied = 1u;
  if (0u != u8Close)
  {
    pstConn->u8AwaitingReply = 0u;
    pstConn->u8State = DM__HTTP_ST_CLOSING;
    dm__http_head_wait_del(pstConn);
  }
  else if (0u != pstConn->u8AwaitingReply)
  {
    dm__http_resume_after_async(pstConn);
  }
}

static int dm__http_conn_can_reply(dm_in const dm__http_conn_st *pstConn)
{
  if ((NULL == pstConn) || (0u != pstConn->u8Closing) || (0u != pstConn->u8ShuttingDown))
  {
    return 0;
  }
  return ((DM__HTTP_ST_HEAD == pstConn->u8State) || (DM__HTTP_ST_BODY == pstConn->u8State)) ? 1 : 0;
}

/* ============================ 完整响应与 HEAD 帧发送 ============================ */

static int dm__http_resp_fmt_base(dm_out char *pcDst, dm_in size_t uCap,
                                  dm_in const dm_http_resp_st *pstResp, dm_in const char *pcConnHdr)
{
  const char *pcCt = ((NULL != pstResp->pcContentType) && ('\0' != pstResp->pcContentType[0]))
                         ? pstResp->pcContentType
                         : "application/octet-stream";

  return snprintf(pcDst, uCap,
                  "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %u\r\nConnection: %s\r\n",
                  pstResp->iStatus, dm__http_status_text(pstResp->iStatus), pcCt,
                  pstResp->u32BodyLen, pcConnHdr);
}

static int dm__http_resp_validate_len(dm_in const dm_http_resp_st *pstResp,
                                      dm_in const char *pcConnHdr, dm_out int *piBaseLen,
                                      dm_out size_t *puHdrLen)
{
  int iBaseLen = 0;

  if ((NULL == pstResp) || (pstResp->iStatus < 100) || (pstResp->iStatus > 599) ||
      ((pstResp->u32BodyLen > 0u) && (NULL == pstResp->pvBody)) ||
      ((pstResp->u32ExtraHdrCount > 0u) && (NULL == pstResp->pastExtraHdrs)))
  {
    return DM_INVALID;
  }
  if ((NULL != pstResp->pcContentType) && ('\0' != pstResp->pcContentType[0]) &&
      (!dm__http_hdr_val_is_valid(pstResp->pcContentType, NULL)))
  {
    return DM_INVALID;
  }
  iBaseLen = dm__http_resp_fmt_base(NULL, 0u, pstResp, pcConnHdr);
  if ((iBaseLen < 0) || ((size_t)iBaseLen > (DM_HTTP_MAX_HEADER_BYTES - 2u)))
  {
    return DM_OVERFLOW;
  }
  *piBaseLen = iBaseLen;
  return dm__http_extra_hdrs_validate(pstResp->pastExtraHdrs, pstResp->u32ExtraHdrCount,
                                      (size_t)iBaseLen, puHdrLen);
}

int dm__http_reply_ex_conn(dm_io dm__http_conn_st *pstConn, dm_in const dm_http_resp_st *pstResp,
                           dm_in uint8 u8ForceClose)
{
  uint8 u8WantClose =
      ((NULL != pstConn) && (0u != pstConn->u8PeerEof) && (0u == u8ForceClose)) ? 1u : u8ForceClose;
  const char *pcConnHdr =
      ((NULL != pstConn) && (0u == u8WantClose) && (DM_FALSE != pstConn->bKeepAlive)) ? "keep-alive"
                                                                                      : "close";
  uint8 u8Close =
      ((0u != u8WantClose) || (NULL == pstConn) || (DM_FALSE == pstConn->bKeepAlive)) ? 1u : 0u;
  dm__http_write_st *pstWrite = NULL;
  int iBaseLen = 0;
  size_t uHdrLen = 0u;
  uint32 u32Total = 0u;
  size_t uOff = 0u;
  int iWritten = 0;
  int iRc = dm__http_resp_validate_len(pstResp, pcConnHdr, &iBaseLen, &uHdrLen);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (!dm__http_conn_can_reply(pstConn))
  {
    return DM_LINK_ERR_STATE;
  }
  if ((0u == u8Close) && (pstConn->stTcp.write_queue_size >= DM__HTTP_TX_HIGH_WATER))
  {
    return DM_BUSY;
  }
  if (pstResp->u32BodyLen > (UINT_MAX - (uint32)uHdrLen))
  {
    if (0u != u8ForceClose)
    {
      dm__http_close_conn_inner(pstConn, DM_RANGE);
    }
    return DM_RANGE;
  }
  u32Total = (uint32)uHdrLen + pstResp->u32BodyLen;
  pstWrite = (dm__http_write_st *)dm_malloc_tag(sizeof(dm__http_write_st) + (size_t)u32Total,
                                                DM_MEM_TAG_HTTP);
  if (NULL == pstWrite)
  {
    if (0u != u8ForceClose)
    {
      dm__http_close_conn_inner(pstConn, DM_ALLOC);
    }
    return DM_ALLOC;
  }
  iWritten =
      dm__http_resp_fmt_base((char *)pstWrite->au8Data, (size_t)iBaseLen + 1u, pstResp, pcConnHdr);
  if (iWritten != iBaseLen)
  {
    dm_free_tag(pstWrite);
    if (0u != u8ForceClose)
    {
      dm__http_close_conn_inner(pstConn, DM_OVERFLOW);
    }
    return DM_OVERFLOW;
  }
  uOff = dm__http_extra_hdrs_write(pstWrite->au8Data, (size_t)iWritten, pstResp->pastExtraHdrs,
                                   pstResp->u32ExtraHdrCount);
  if (pstResp->u32BodyLen > 0u)
  {
    memcpy(pstWrite->au8Data + uOff, pstResp->pvBody, (size_t)pstResp->u32BodyLen);
  }
  iRc = dm__http_write_submit(pstConn, pstWrite, u32Total, u8Close,
                              (2u == u8ForceClose) ? DM_HTTP_BAD_REQ : DM_SUCCESS);
  if (DM_OK != iRc)
  {
    if (0u != u8ForceClose)
    {
      dm__http_close_conn_inner(pstConn, iRc);
    }
    return iRc;
  }
  dm__http_reply_commit_state(pstConn, u8Close);
  return DM_OK;
}

void dm__http_send_err_close(dm_io dm__http_conn_st *pstConn, dm_in int iStatus)
{
  const char *pcMsg = dm__http_status_text(iStatus);
  dm_http_resp_st stResp = {.iStatus = iStatus,
                            .pcContentType = "text/plain",
                            .pvBody = pcMsg,
                            .u32BodyLen = (uint32)strlen(pcMsg),
                            .bForceClose = DM_TRUE};

  if ((NULL == pstConn) || (0u != pstConn->u8Closing) || (DM__HTTP_ST_CLOSING == pstConn->u8State))
  {
    return;
  }
  if (DM_OK != dm__http_reply_ex_conn(pstConn, &stResp, 2u))
  {
    dm__http_close_conn_inner(pstConn, DM_HTTP_BAD_REQ);
  }
}

static int dm__http_head_fmt_base(dm_out char *pcDst, dm_in size_t uCap,
                                  dm_in const dm_http_head_resp_st *pstHead,
                                  dm_in const char *pcConnHdr)
{
  const char *pcCt = ((NULL != pstHead->pcContentType) && ('\0' != pstHead->pcContentType[0]))
                         ? pstHead->pcContentType
                         : "application/octet-stream";

  return snprintf(
      pcDst, uCap,
      "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %llu\r\nConnection: %s\r\n",
      pstHead->iStatus, dm__http_status_text(pstHead->iStatus), pcCt,
      (unsigned long long)pstHead->u64ContentLength, pcConnHdr);
}

static int dm__http_head_validate_len(dm_in const dm_http_head_resp_st *pstHead,
                                      dm_in const char *pcConnHdr, dm_out int *piBaseLen,
                                      dm_out size_t *puHdrLen)
{
  int iBaseLen = 0;

  if ((NULL == pstHead) || (pstHead->iStatus < 100) || (pstHead->iStatus > 599) ||
      ((pstHead->u32ExtraHdrCount > 0u) && (NULL == pstHead->pastExtraHdrs)))
  {
    return DM_INVALID;
  }
  if ((NULL != pstHead->pcContentType) && ('\0' != pstHead->pcContentType[0]) &&
      (!dm__http_hdr_val_is_valid(pstHead->pcContentType, NULL)))
  {
    return DM_INVALID;
  }
  iBaseLen = dm__http_head_fmt_base(NULL, 0u, pstHead, pcConnHdr);
  if ((iBaseLen < 0) || ((size_t)iBaseLen > (DM_HTTP_MAX_HEADER_BYTES - 2u)))
  {
    return DM_OVERFLOW;
  }
  *piBaseLen = iBaseLen;
  return dm__http_extra_hdrs_validate(pstHead->pastExtraHdrs, pstHead->u32ExtraHdrCount,
                                      (size_t)iBaseLen, puHdrLen);
}

static int dm__http_reply_head_ex_conn(dm_io dm__http_conn_st *pstConn,
                                       dm_in const dm_http_head_resp_st *pstHead,
                                       dm_in uint8 u8ForceClose)
{
  uint8 u8WantClose =
      ((NULL != pstConn) && (0u != pstConn->u8PeerEof) && (0u == u8ForceClose)) ? 1u : u8ForceClose;
  const char *pcConnHdr =
      ((NULL != pstConn) && (0u == u8WantClose) && (DM_FALSE != pstConn->bKeepAlive)) ? "keep-alive"
                                                                                      : "close";
  uint8 u8Close =
      ((0u != u8WantClose) || (NULL == pstConn) || (DM_FALSE == pstConn->bKeepAlive)) ? 1u : 0u;
  dm__http_write_st *pstWrite = NULL;
  int iBaseLen = 0;
  size_t uHdrLen = 0u;
  int iWritten = 0;
  int iRc = dm__http_head_validate_len(pstHead, pcConnHdr, &iBaseLen, &uHdrLen);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (!dm__http_conn_can_reply(pstConn))
  {
    return DM_LINK_ERR_STATE;
  }
  if ((0u == u8Close) && (pstConn->stTcp.write_queue_size >= DM__HTTP_TX_HIGH_WATER))
  {
    return DM_BUSY;
  }
  pstWrite =
      (dm__http_write_st *)dm_malloc_tag(sizeof(dm__http_write_st) + uHdrLen, DM_MEM_TAG_HTTP);
  if (NULL == pstWrite)
  {
    if (0u != u8ForceClose)
    {
      dm__http_close_conn_inner(pstConn, DM_ALLOC);
    }
    return DM_ALLOC;
  }
  iWritten =
      dm__http_head_fmt_base((char *)pstWrite->au8Data, (size_t)iBaseLen + 1u, pstHead, pcConnHdr);
  if (iWritten != iBaseLen)
  {
    dm_free_tag(pstWrite);
    if (0u != u8ForceClose)
    {
      dm__http_close_conn_inner(pstConn, DM_OVERFLOW);
    }
    return DM_OVERFLOW;
  }
  (void)dm__http_extra_hdrs_write(pstWrite->au8Data, (size_t)iWritten, pstHead->pastExtraHdrs,
                                  pstHead->u32ExtraHdrCount);
  iRc = dm__http_write_submit(pstConn, pstWrite, (uint32)uHdrLen, u8Close, DM_SUCCESS);
  if (DM_OK != iRc)
  {
    if (0u != u8ForceClose)
    {
      dm__http_close_conn_inner(pstConn, iRc);
    }
    return iRc;
  }
  dm__http_reply_commit_state(pstConn, u8Close);
  return DM_OK;
}

/* ============================ RFC 9110 Range 解析器 ============================ */

static int dm__http_is_bytes_prefix(dm_in const char *pcStr)
{
  static const char s_acLow[] = "bytes=";
  static const char s_acUp[] = "BYTES=";
  size_t uI = 0u;

  for (uI = 0u; uI < 6u; uI++)
  {
    if ((pcStr[uI] != s_acLow[uI]) && (pcStr[uI] != s_acUp[uI]))
    {
      return 0;
    }
  }
  return 1;
}

static int dm__http_parse_u64(dm_in const char *pcStart, dm_in const char *pcEnd,
                              dm_out uint64 *pu64Out)
{
  uint64 u64Val = 0u;
  const char *pcCur = pcStart;

  if (pcStart >= pcEnd)
  {
    return 0;
  }
  while (pcCur < pcEnd)
  {
    uint64 u64Digit = 0u;
    if ((*pcCur < '0') || (*pcCur > '9'))
    {
      return 0;
    }
    u64Digit = (uint64)(*pcCur - '0');
    if (u64Val > ((UINT64_MAX - u64Digit) / 10u))
    {
      return 0;
    }
    u64Val = (u64Val * 10u) + u64Digit;
    pcCur++;
  }
  *pu64Out = u64Val;
  return 1;
}

int dm_http_range_parse(dm_in const char *pcRangeHdr, dm_in uint64 u64TotalBytes,
                        dm_in uint64 u64MaxChunkBytes, dm_out dm_http_range_st *pstOut)
{
  const char *pcCur = pcRangeHdr;
  const char *pcEnd = NULL;
  const char *pcDash = NULL;
  uint64 u64Start = 0u;
  uint64 u64End = 0u;
  uint64 u64Len = 0u;

  if (NULL == pstOut)
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->eStatus = DM_HTTP_RANGE_NONE;
  pstOut->u64Total = u64TotalBytes;
  if (NULL == pcCur)
  {
    return DM_OK;
  }
  while ((' ' == *pcCur) || ('\t' == *pcCur))
  {
    pcCur++;
  }
  if (('\0' == *pcCur) || (!dm__http_is_bytes_prefix(pcCur)))
  {
    return DM_OK;
  }
  pcCur += 6u;
  while ((' ' == *pcCur) || ('\t' == *pcCur))
  {
    pcCur++;
  }
  pcEnd = pcCur + strlen(pcCur);
  while ((pcEnd > pcCur) && ((' ' == pcEnd[-1]) || ('\t' == pcEnd[-1])))
  {
    pcEnd--;
  }
  if (pcCur >= pcEnd)
  {
    pstOut->eStatus = DM_HTTP_RANGE_UNSAT;
    return DM_OK;
  }
  if (NULL != memchr(pcCur, ',', (size_t)(pcEnd - pcCur)))
  {
    pstOut->eStatus = DM_HTTP_RANGE_MULTI;
    return DM_OK;
  }
  pcDash = (const char *)memchr(pcCur, '-', (size_t)(pcEnd - pcCur));
  if (NULL == pcDash)
  {
    pstOut->eStatus = DM_HTTP_RANGE_UNSAT;
    return DM_OK;
  }
  if (pcCur == pcDash)
  {
    uint64 u64Suffix = 0u;
    if ((!dm__http_parse_u64(pcDash + 1u, pcEnd, &u64Suffix)) || (0u == u64Suffix) ||
        (0u == u64TotalBytes))
    {
      pstOut->eStatus = DM_HTTP_RANGE_UNSAT;
      return DM_OK;
    }
    u64Start = (u64Suffix >= u64TotalBytes) ? 0u : (u64TotalBytes - u64Suffix);
    u64End = u64TotalBytes - 1u;
  }
  else
  {
    if (!dm__http_parse_u64(pcCur, pcDash, &u64Start))
    {
      pstOut->eStatus = DM_HTTP_RANGE_UNSAT;
      return DM_OK;
    }
    if ((pcDash + 1u) < pcEnd)
    {
      if ((!dm__http_parse_u64(pcDash + 1u, pcEnd, &u64End)) || (u64Start > u64End))
      {
        pstOut->eStatus = DM_HTTP_RANGE_UNSAT;
        return DM_OK;
      }
    }
    else
    {
      if (0u == u64TotalBytes)
      {
        pstOut->eStatus = DM_HTTP_RANGE_UNSAT;
        return DM_OK;
      }
      u64End = u64TotalBytes - 1u;
    }
    if ((0u == u64TotalBytes) || (u64Start >= u64TotalBytes))
    {
      pstOut->eStatus = DM_HTTP_RANGE_UNSAT;
      return DM_OK;
    }
    if (u64End >= u64TotalBytes)
    {
      u64End = u64TotalBytes - 1u;
    }
  }
  u64Len = (u64End - u64Start) + 1u;
  if ((u64MaxChunkBytes > 0u) && (u64Len > u64MaxChunkBytes))
  {
    u64End = u64Start + (u64MaxChunkBytes - 1u);
    u64Len = u64MaxChunkBytes;
  }
  pstOut->eStatus = DM_HTTP_RANGE_OK;
  pstOut->u64Start = u64Start;
  pstOut->u64End = u64End;
  pstOut->u64Length = u64Len;
  return DM_OK;
}

/* ============================ 公开响应、背压查询与 SSE API ============================ */

int dm_http_reply(dm_in dm_conn_id_t u64ConnID, dm_in int iStatus, dm_in const char *pcContentType,
                  dm_in const void *pvBody, dm_in uint32 u32Len)
{
  dm_http_resp_st stResp = {
      .iStatus = iStatus, .pcContentType = pcContentType, .pvBody = pvBody, .u32BodyLen = u32Len};

  return dm__http_reply_ex_conn(dm__http_conn_find(u64ConnID), &stResp, 0u);
}

int dm_http_reply_ex(dm_in dm_conn_id_t u64ConnID, dm_in const dm_http_resp_st *pstResp)
{
  uint8 u8ForceClose = ((NULL != pstResp) && (DM_FALSE != pstResp->bForceClose)) ? 1u : 0u;

  return dm__http_reply_ex_conn(dm__http_conn_find(u64ConnID), pstResp, u8ForceClose);
}

int dm_http_reply_head_ex(dm_in dm_conn_id_t u64ConnID, dm_in const dm_http_head_resp_st *pstHead)
{
  uint8 u8ForceClose = ((NULL != pstHead) && (DM_FALSE != pstHead->bForceClose)) ? 1u : 0u;

  return dm__http_reply_head_ex_conn(dm__http_conn_find(u64ConnID), pstHead, u8ForceClose);
}

size_t dm_http_tx_queued_bytes(dm_in dm_conn_id_t u64ConnID)
{
  if (DM_CONN_ID_INVALID == u64ConnID)
  {
    dm_list_st *pstList = dm__http_conn_list_get();
    dm_list_node_st *pstNode = NULL;
    size_t uTotal = 0u;

    if (NULL == pstList)
    {
      return 0u;
    }
    DM_LIST_FOREACH(pstList, pstNode)
    {
      const dm__http_conn_st *pstConn = DM_LIST_ENTRY(pstNode, dm__http_conn_st, stConnNode);
      if (0u == pstConn->u8Closing)
      {
        size_t uQ = pstConn->stTcp.write_queue_size;
        uTotal = (uQ > (SIZE_MAX - uTotal)) ? SIZE_MAX : (uTotal + uQ);
      }
    }
    return uTotal;
  }
  else
  {
    const dm__http_conn_st *pstConn = dm__http_conn_find(u64ConnID);
    if ((NULL == pstConn) || (0u != pstConn->u8Closing))
    {
      return 0u;
    }
    return pstConn->stTcp.write_queue_size;
  }
}

size_t dm_http_tx_inflight_bytes(dm_in dm_conn_id_t u64ConnID)
{
  if (DM_CONN_ID_INVALID == u64ConnID)
  {
    return dm__http_inflight_global_get();
  }
  else
  {
    const dm__http_conn_st *pstConn = dm__http_conn_find(u64ConnID);
    return (NULL != pstConn) ? pstConn->uInflightTxBytes : 0u;
  }
}

int dm_http_sse_begin(dm_in dm_conn_id_t u64ConnID)
{
  static const char s_acSseHdr[] = "HTTP/1.1 200 OK\r\n"
                                   "Content-Type: text/event-stream\r\n"
                                   "Cache-Control: no-cache\r\n"
                                   "Connection: keep-alive\r\n\r\n";
  dm__http_conn_st *pstConn = dm__http_conn_find(u64ConnID);
  int iRc = DM_OK;

  if (!dm__http_conn_can_reply(pstConn))
  {
    return DM_LINK_ERR_STATE;
  }
  dm__http_head_wait_del(pstConn);
  pstConn->u8State = DM__HTTP_ST_SSE;
  iRc = dm__http_write_buf(pstConn, (const uint8 *)s_acSseHdr, (uint32)(sizeof(s_acSseHdr) - 1u));
  if (DM_OK != iRc)
  {
    pstConn->u8State = DM__HTTP_ST_BODY;
    return iRc;
  }
  pstConn->u8Replied = 1u;
  pstConn->u8AwaitingReply = 0u;
  dm__http_buf_free(&pstConn->stPendingRx, 1);
  return DM_OK;
}

static int dm__http_sse_can_tx(dm_in const dm__http_conn_st *pstConn)
{
  return (NULL != pstConn) && (0u == pstConn->u8Closing) && (0u == pstConn->u8ShuttingDown) &&
         (0u == pstConn->u8SseDrainClose) && (DM__HTTP_ST_SSE == pstConn->u8State);
}

static int dm__http_sse_is_busy(dm_in const dm__http_conn_st *pstConn)
{
  return (pstConn->stTcp.write_queue_size >= DM__HTTP_TX_HIGH_WATER) ||
         (pstConn->uInflightTxBytes >= DM__HTTP_TX_HIGH_WATER);
}

static int dm__http_sse_event_valid(dm_in const char *pcEvent)
{
  size_t uI = 0u;

  if ((NULL == pcEvent) || ('\0' == pcEvent[0]))
  {
    return 1;
  }
  for (uI = 0u; '\0' != pcEvent[uI]; uI++)
  {
    if (('\r' == pcEvent[uI]) || ('\n' == pcEvent[uI]))
    {
      return 0;
    }
  }
  return 1;
}

static size_t dm__http_sse_calc_len(dm_in const char *pcEvent, dm_in const char *pcData)
{
  size_t uLen = 1u; /* 末尾空行 '\n' */
  const char *pcCur = pcData;

  if ((NULL != pcEvent) && ('\0' != pcEvent[0]))
  {
    uLen += 7u + strlen(pcEvent) + 1u; /* "event: " + event + "\n" */
  }
  for (;;)
  {
    const char *pcNl = strchr(pcCur, '\n');
    size_t uLineLen = (NULL != pcNl) ? (size_t)(pcNl - pcCur) : strlen(pcCur);
    uLen += 6u + uLineLen + 1u; /* "data: " + line + "\n" */
    if (NULL == pcNl)
    {
      break;
    }
    pcCur = pcNl + 1u;
  }
  return uLen;
}

static int dm__http_sse_build_event(dm_in const char *pcEvent, dm_in const char *pcData,
                                    dm_out dm__http_write_st **ppstWriteOut,
                                    dm_out uint32 *pu32LenOut)
{
  const char *pcUseData = (NULL != pcData) ? pcData : "";
  size_t uNeed = dm__http_sse_calc_len(pcEvent, pcUseData);
  dm__http_write_st *pstWrite = NULL;
  size_t uOff = 0u;
  const char *pcCur = pcUseData;

  if (uNeed > ((size_t)UINT_MAX - sizeof(dm__http_write_st)))
  {
    return DM_RANGE;
  }
  pstWrite = (dm__http_write_st *)dm_malloc_tag(sizeof(dm__http_write_st) + uNeed, DM_MEM_TAG_HTTP);
  if (NULL == pstWrite)
  {
    return DM_ALLOC;
  }
  if ((NULL != pcEvent) && ('\0' != pcEvent[0]))
  {
    size_t uEvLen = strlen(pcEvent);
    memcpy(pstWrite->au8Data + uOff, "event: ", 7u);
    memcpy(pstWrite->au8Data + uOff + 7u, pcEvent, uEvLen);
    uOff += 7u + uEvLen;
    pstWrite->au8Data[uOff++] = (uint8)'\n';
  }
  for (;;)
  {
    const char *pcNl = strchr(pcCur, '\n');
    size_t uLineLen = (NULL != pcNl) ? (size_t)(pcNl - pcCur) : strlen(pcCur);
    memcpy(pstWrite->au8Data + uOff, "data: ", 6u);
    uOff += 6u;
    if (uLineLen > 0u)
    {
      memcpy(pstWrite->au8Data + uOff, pcCur, uLineLen);
      uOff += uLineLen;
    }
    pstWrite->au8Data[uOff++] = (uint8)'\n';
    if (NULL == pcNl)
    {
      break;
    }
    pcCur = pcNl + 1u;
  }
  pstWrite->au8Data[uOff++] = (uint8)'\n';
  *ppstWriteOut = pstWrite;
  *pu32LenOut = (uint32)uOff;
  return DM_OK;
}

int dm_http_sse_send(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcEvent,
                     dm_in const char *pcData)
{
  dm__http_conn_st *pstConn = dm__http_conn_find(u64ConnID);
  dm__http_write_st *pstWrite = NULL;
  uint32 u32Len = 0u;
  int iRc = DM_OK;

  if (!dm__http_sse_can_tx(pstConn))
  {
    return DM_LINK_ERR_STATE;
  }
  if (!dm__http_sse_event_valid(pcEvent))
  {
    return DM_INVALID;
  }
  if (dm__http_sse_is_busy(pstConn))
  {
    return DM_BUSY;
  }
  iRc = dm__http_sse_build_event(pcEvent, pcData, &pstWrite, &u32Len);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  return dm__http_write_submit(pstConn, pstWrite, u32Len, 0u, 0);
}

int dm_http_sse_comment(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcComment)
{
  dm__http_conn_st *pstConn = dm__http_conn_find(u64ConnID);
  dm__http_write_st *pstWrite = NULL;
  size_t uTextLen = 0u;
  size_t uNeed = 0u;
  size_t uI = 0u;

  if (!dm__http_sse_can_tx(pstConn))
  {
    return DM_LINK_ERR_STATE;
  }
  if (dm__http_sse_is_busy(pstConn))
  {
    return DM_BUSY;
  }
  if ((NULL == pcComment) || ('\0' == pcComment[0]))
  {
    uNeed = 3u;
    pstWrite =
        (dm__http_write_st *)dm_malloc_tag(sizeof(dm__http_write_st) + uNeed, DM_MEM_TAG_HTTP);
    if (NULL == pstWrite)
    {
      return DM_ALLOC;
    }
    pstWrite->au8Data[0] = (uint8)':';
    pstWrite->au8Data[1] = (uint8)'\n';
    pstWrite->au8Data[2] = (uint8)'\n';
    return dm__http_write_submit(pstConn, pstWrite, (uint32)uNeed, 0u, 0);
  }
  uTextLen = strlen(pcComment);
  if (uTextLen > ((size_t)UINT_MAX - sizeof(dm__http_write_st) - 4u))
  {
    return DM_RANGE;
  }
  uNeed = 2u + uTextLen + 2u;
  pstWrite = (dm__http_write_st *)dm_malloc_tag(sizeof(dm__http_write_st) + uNeed, DM_MEM_TAG_HTTP);
  if (NULL == pstWrite)
  {
    return DM_ALLOC;
  }
  pstWrite->au8Data[0] = (uint8)':';
  pstWrite->au8Data[1] = (uint8)' ';
  for (uI = 0u; uI < uTextLen; uI++)
  {
    char cCh = pcComment[uI];
    pstWrite->au8Data[2u + uI] = (('\r' == cCh) || ('\n' == cCh)) ? (uint8)' ' : (uint8)cCh;
  }
  pstWrite->au8Data[2u + uTextLen] = (uint8)'\n';
  pstWrite->au8Data[3u + uTextLen] = (uint8)'\n';
  return dm__http_write_submit(pstConn, pstWrite, (uint32)uNeed, 0u, 0);
}

int dm_http_sse_end(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcEvent,
                    dm_in const char *pcData)
{
  dm__http_conn_st *pstConn = dm__http_conn_find(u64ConnID);
  dm__http_write_st *pstWrite = NULL;
  uint32 u32Len = 0u;
  int iRc = DM_OK;

  if (!dm__http_sse_can_tx(pstConn))
  {
    return DM_LINK_ERR_STATE;
  }
  if (NULL == pcData)
  {
    if (NULL != pcEvent)
    {
      return DM_INVALID;
    }
    pstConn->u8SseDrainClose = 1u;
    if (0u == pstConn->u32PendingWrites)
    {
      dm__http_graceful_close(pstConn, DM_SUCCESS);
    }
    return DM_OK;
  }
  if (!dm__http_sse_event_valid(pcEvent))
  {
    return DM_INVALID;
  }
  if (dm__http_sse_is_busy(pstConn))
  {
    return DM_BUSY;
  }
  iRc = dm__http_sse_build_event(pcEvent, pcData, &pstWrite, &u32Len);
  if (DM_OK != iRc)
  {
    if (DM_ALLOC == iRc)
    {
      dm__http_close_conn_inner(pstConn, DM_ALLOC);
    }
    return iRc;
  }
  iRc = dm__http_write_submit(pstConn, pstWrite, u32Len, 1u, DM_SUCCESS);
  if (DM_OK != iRc)
  {
    dm__http_close_conn_inner(pstConn, iRc);
    return iRc;
  }
  pstConn->u8SseDrainClose = 1u;
  return DM_OK;
}
