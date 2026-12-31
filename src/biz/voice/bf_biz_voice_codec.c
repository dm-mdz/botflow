/**
 ******************************************************************************
 * @file    bf_biz_voice_codec.c
 * @brief   BF-500 语音 ASR 纯确定性原语：URL 安全红线校验、44B 16kHz WAV 封装、
 *          RFC 4648 Base64 解码、RFC 7578 multipart 拼装与 OpenAI JSON/纯文本响应解析。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.voice.codec"

#include "bf_biz_voice_priv.h"
#include "common/bf_common_util.h"
#include "bf_mem_tags.h"

#include <dm.h>
#include <dm/codec.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

#define BF_VOICE_BOUNDARY_CAP 64u

static bool_t voice_cd__host_eq_nocase(dm_in const char *pcHost, dm_in size_t uLen,
                                       dm_in const char *pcLit)
{
  size_t uI = 0u;
  size_t uLitLen = strlen(pcLit);

  if (uLen != uLitLen)
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < uLen; uI++)
  {
    if (bf_ascii_lower(pcHost[uI]) != bf_ascii_lower(pcLit[uI]))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static void voice_cd__put_u16_le(dm_out uint8 *pu8Dst, dm_in uint16 u16Val)
{
  pu8Dst[0] = (uint8)(u16Val & 0xFFu);
  pu8Dst[1] = (uint8)((u16Val >> 8u) & 0xFFu);
}

static void voice_cd__put_u32_le(dm_out uint8 *pu8Dst, dm_in uint32 u32Val)
{
  pu8Dst[0] = (uint8)(u32Val & 0xFFu);
  pu8Dst[1] = (uint8)((u32Val >> 8u) & 0xFFu);
  pu8Dst[2] = (uint8)((u32Val >> 16u) & 0xFFu);
  pu8Dst[3] = (uint8)((u32Val >> 24u) & 0xFFu);
}

static void voice_cd__sanitize_field(dm_in const char *pcIn, dm_out char *pcOut, dm_in size_t uCap)
{
  size_t uOut = 0u;
  size_t uI = 0u;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  pcOut[0] = '\0';
  if (NULL == pcIn)
  {
    return;
  }
  for (uI = 0u; ('\0' != pcIn[uI]) && ((uOut + 1u) < uCap); uI++)
  {
    uint8 u8Ch = (uint8)pcIn[uI];
    if (('\r' == (char)u8Ch) || ('\n' == (char)u8Ch))
    {
      pcOut[uOut++] = ' ';
    }
    else if ((u8Ch >= 0x20u) && (0x7Fu != u8Ch))
    {
      pcOut[uOut++] = (char)u8Ch;
    }
  }
  pcOut[uOut] = '\0';
}

static bool_t voice_cd__host_chars_valid(dm_in const char *pcHost, dm_in size_t uLen)
{
  size_t uI = 0u;

  if ((NULL == pcHost) || (0u == uLen) || (uLen > 253u))
  {
    return DM_FALSE;
  }
  if (('.' == pcHost[0]) || ('-' == pcHost[0]) || ('.' == pcHost[uLen - 1u]) ||
      ('-' == pcHost[uLen - 1u]))
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < uLen; uI++)
  {
    char cCh = pcHost[uI];
    bool_t bOk = (((cCh >= 'a') && (cCh <= 'z')) || ((cCh >= 'A') && (cCh <= 'Z')) ||
                  ((cCh >= '0') && (cCh <= '9')) || ('.' == cCh) || ('-' == cCh))
                     ? DM_TRUE
                     : DM_FALSE;
    if ((DM_FALSE == bOk) || (('.' == cCh) && (uI > 0u) && ('.' == pcHost[uI - 1u])))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static bool_t voice_cd__ipv6_valid(dm_in const char *pcInner, dm_in size_t uLen)
{
  size_t uI = 0u;
  bool_t bHasColon = DM_FALSE;

  if ((NULL == pcInner) || (uLen < 2u) || (uLen > 251u))
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < uLen; uI++)
  {
    char cCh = pcInner[uI];
    bool_t bOk = (((cCh >= '0') && (cCh <= '9')) || ((cCh >= 'a') && (cCh <= 'f')) ||
                  ((cCh >= 'A') && (cCh <= 'F')) || (':' == cCh) || ('.' == cCh))
                     ? DM_TRUE
                     : DM_FALSE;
    if (DM_FALSE == bOk)
    {
      return DM_FALSE;
    }
    if (':' == cCh)
    {
      bHasColon = DM_TRUE;
    }
  }
  return bHasColon;
}

static bool_t voice_cd__port_valid(dm_in const char *pcStart, dm_in const char *pcEnd)
{
  uint32 u32Val = 0u;
  const char *pcP = pcStart;

  if ((NULL == pcStart) || (NULL == pcEnd) || (pcEnd <= pcStart) ||
      ((size_t)(pcEnd - pcStart) > 5u))
  {
    return DM_FALSE;
  }
  for (pcP = pcStart; pcP < pcEnd; pcP++)
  {
    if ((*pcP < '0') || (*pcP > '9'))
    {
      return DM_FALSE;
    }
    u32Val = (u32Val * 10u) + (uint32)(*pcP - '0');
  }
  return ((u32Val >= 1u) && (u32Val <= 65535u)) ? DM_TRUE : DM_FALSE;
}

static bool_t voice_cd__parse_ipv4_strict(dm_in const char *pcHost, dm_in size_t uLen,
                                          dm_out uint8 au8Oct[4])
{
  uint32 u32Part = 0u;
  size_t uI = 0u;
  size_t uSegStart = 0u;

  for (uI = 0u; uI <= uLen; uI++)
  {
    if ((uI == uLen) || ('.' == pcHost[uI]))
    {
      size_t uSegLen = uI - uSegStart;
      uint32 u32Val = 0u;
      size_t uJ = 0u;

      if ((u32Part >= 4u) || (0u == uSegLen) || (uSegLen > 3u) ||
          ((uSegLen > 1u) && ('0' == pcHost[uSegStart])))
      {
        return DM_FALSE;
      }
      for (uJ = uSegStart; uJ < uI; uJ++)
      {
        if ((pcHost[uJ] < '0') || (pcHost[uJ] > '9'))
        {
          return DM_FALSE;
        }
        u32Val = (u32Val * 10u) + (uint32)(pcHost[uJ] - '0');
      }
      if (u32Val > 255u)
      {
        return DM_FALSE;
      }
      au8Oct[u32Part++] = (uint8)u32Val;
      uSegStart = uI + 1u;
    }
  }
  return (4u == u32Part) ? DM_TRUE : DM_FALSE;
}

static bool_t voice_cd__host_allows_plain_http(dm_in const char *pcHost, dm_in size_t uLen,
                                               dm_in bool_t bIsIpv6)
{
  uint8 au8Oct[4] = {0};

  if (DM_TRUE == bIsIpv6)
  {
    return voice_cd__host_eq_nocase(pcHost, uLen, "::1");
  }
  if (DM_TRUE == voice_cd__host_eq_nocase(pcHost, uLen, "localhost"))
  {
    return DM_TRUE;
  }
  if (DM_TRUE == voice_cd__parse_ipv4_strict(pcHost, uLen, au8Oct))
  {
    if ((127u == au8Oct[0]) || (10u == au8Oct[0]))
    {
      return DM_TRUE;
    }
    if ((192u == au8Oct[0]) && (168u == au8Oct[1]))
    {
      return DM_TRUE;
    }
    if ((172u == au8Oct[0]) && (au8Oct[1] >= 16u) && (au8Oct[1] <= 31u))
    {
      return DM_TRUE;
    }
    return DM_FALSE;
  }
  if ((uLen > 6u) && ('.' != pcHost[uLen - 7u]) &&
      (DM_TRUE == voice_cd__host_eq_nocase(pcHost + (uLen - 6u), 6u, ".local")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

int bf_voice_check_asr_url(dm_in const char *pcUrl)
{
  const uint8 *pu8Scan = NULL;
  const char *pcHost = NULL;
  const char *pcAuthEnd = NULL;
  const char *pcHostInner = NULL;
  size_t uHostLen = 0u;
  bool_t bHttps = DM_FALSE;
  bool_t bIsIpv6 = DM_FALSE;

  if ((NULL == pcUrl) || ('\0' == pcUrl[0]))
  {
    return DM_INVALID;
  }
  for (pu8Scan = (const uint8 *)pcUrl; 0u != *pu8Scan; pu8Scan++)
  {
    if ((*pu8Scan <= 0x20u) || (0x7Fu == *pu8Scan))
    {
      return DM_INVALID;
    }
  }
  if (0 == strncmp(pcUrl, "https://", 8u))
  {
    bHttps = DM_TRUE;
    pcHost = pcUrl + 8u;
  }
  else if (0 == strncmp(pcUrl, "http://", 7u))
  {
    bHttps = DM_FALSE;
    pcHost = pcUrl + 7u;
  }
  else
  {
    return DM_PERM;
  }

  pcAuthEnd = pcHost;
  while (('\0' != *pcAuthEnd) && ('/' != *pcAuthEnd) && ('?' != *pcAuthEnd) && ('#' != *pcAuthEnd))
  {
    if (('@' == *pcAuthEnd) || ('\\' == *pcAuthEnd))
    {
      return DM_INVALID;
    }
    pcAuthEnd++;
  }
  if (pcAuthEnd <= pcHost)
  {
    return DM_INVALID;
  }

  if ('[' == pcHost[0])
  {
    const char *pcClose = memchr(pcHost + 1, ']', (size_t)(pcAuthEnd - (pcHost + 1)));
    if (NULL == pcClose)
    {
      return DM_INVALID;
    }
    bIsIpv6 = DM_TRUE;
    pcHostInner = pcHost + 1;
    uHostLen = (size_t)(pcClose - pcHostInner);
    if (DM_FALSE == voice_cd__ipv6_valid(pcHostInner, uHostLen))
    {
      return DM_INVALID;
    }
    if (((pcClose + 1) < pcAuthEnd) &&
        ((':' != pcClose[1]) || (DM_FALSE == voice_cd__port_valid(pcClose + 2, pcAuthEnd))))
    {
      return DM_INVALID;
    }
  }
  else
  {
    const char *pcColon = memchr(pcHost, ':', (size_t)(pcAuthEnd - pcHost));
    const char *pcHostEnd = (NULL != pcColon) ? pcColon : pcAuthEnd;
    if ((NULL != pcColon) && (NULL != memchr(pcColon + 1, ':', (size_t)(pcAuthEnd - pcColon - 1))))
    {
      return DM_INVALID;
    }
    pcHostInner = pcHost;
    uHostLen = (size_t)(pcHostEnd - pcHost);
    if (DM_FALSE == voice_cd__host_chars_valid(pcHostInner, uHostLen))
    {
      return DM_INVALID;
    }
    if ((NULL != pcColon) && (DM_FALSE == voice_cd__port_valid(pcColon + 1, pcAuthEnd)))
    {
      return DM_INVALID;
    }
  }

  if (DM_TRUE == bHttps)
  {
    return DM_OK;
  }
  return (DM_TRUE == voice_cd__host_allows_plain_http(pcHostInner, uHostLen, bIsIpv6)) ? DM_OK
                                                                                       : DM_PERM;
}

int bf_voice_encode_wav_hdr(dm_in size_t uPcmBytes, dm_in uint32 u32SampleRate,
                            dm_out uint8 au8Hdr[BF_VOICE_WAV_HDR_LEN])
{
  uint32 u32Rate = (0u == u32SampleRate) ? BF_VOICE_SAMPLE_RATE : u32SampleRate;
  uint32 u32DataBytes = 0u;

  if ((NULL == au8Hdr) || (0u != (uPcmBytes & 1u)) || (uPcmBytes > BF_VOICE_MAX_AUDIO_BYTES) ||
      (u32Rate < 8000u) || (u32Rate > 48000u))
  {
    return DM_INVALID;
  }
  u32DataBytes = (uint32)uPcmBytes;

  memcpy(au8Hdr, "RIFF", 4u);
  voice_cd__put_u32_le(au8Hdr + 4u, 36u + u32DataBytes);
  memcpy(au8Hdr + 8u, "WAVE", 4u);
  memcpy(au8Hdr + 12u, "fmt ", 4u);
  voice_cd__put_u32_le(au8Hdr + 16u, 16u);
  voice_cd__put_u16_le(au8Hdr + 20u, 1u);
  voice_cd__put_u16_le(au8Hdr + 22u, 1u);
  voice_cd__put_u32_le(au8Hdr + 24u, u32Rate);
  voice_cd__put_u32_le(au8Hdr + 28u, u32Rate * 2u);
  voice_cd__put_u16_le(au8Hdr + 32u, 2u);
  voice_cd__put_u16_le(au8Hdr + 34u, 16u);
  memcpy(au8Hdr + 36u, "data", 4u);
  voice_cd__put_u32_le(au8Hdr + 40u, u32DataBytes);
  return DM_OK;
}

int bf_voice_b64_decode(dm_in const char *pcB64, dm_in size_t uB64Len, dm_out uint8 *pu8Out,
                        dm_in size_t uOutCap, dm_out size_t *puOutLen)
{
  size_t uOut = uOutCap;
  int iRc = DM_OK;

  if ((NULL == pcB64) || (NULL == pu8Out) || (NULL == puOutLen))
  {
    return DM_INVALID;
  }
  *puOutLen = 0u;
  iRc = dm_base64_decode(pcB64, uB64Len, pu8Out, &uOut,
                         DM_BASE64_FLAG_STANDARD | DM_BASE64_FLAG_SKIP_WS | DM_BASE64_FLAG_NO_PAD);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  *puOutLen = uOut;
  return DM_OK;
}

static size_t voice_cd__mp_append(dm_out uint8 *pu8Dst, dm_in size_t uOff, dm_in const void *pvSrc,
                                  dm_in size_t uLen)
{
  if ((NULL != pu8Dst) && (uLen > 0u))
  {
    memcpy(pu8Dst + uOff, pvSrc, uLen);
  }
  return uOff + uLen;
}

static size_t voice_cd__mp_append_text(dm_out uint8 *pu8Dst, dm_in size_t uOff,
                                       dm_in const char *pcBoundary, dm_in const char *pcName,
                                       dm_in const char *pcVal)
{
  char acHdr[256];
  int iHdr = 0;

  if ((NULL == pcVal) || ('\0' == pcVal[0]))
  {
    return uOff;
  }
  iHdr =
      snprintf(acHdr, sizeof(acHdr), "--%s\r\nContent-Disposition: form-data; name=\"%s\"\r\n\r\n",
               pcBoundary, pcName);
  if ((iHdr <= 0) || ((size_t)iHdr >= sizeof(acHdr)))
  {
    return uOff;
  }
  uOff = voice_cd__mp_append(pu8Dst, uOff, acHdr, (size_t)iHdr);
  uOff = voice_cd__mp_append(pu8Dst, uOff, pcVal, strlen(pcVal));
  uOff = voice_cd__mp_append(pu8Dst, uOff, "\r\n", 2u);
  return uOff;
}

int bf_voice_build_multipart(dm_in const bf_voice_mp_in_st *pstIn, dm_out uint8 **ppu8BodyOut,
                             dm_out size_t *puBodyLenOut)
{
  char acFileHdr[256];
  char acEnd[128];
  char acModel[BF_VOICE_MODEL_CAP];
  char acLang[BF_VOICE_LANG_CAP];
  char acPrompt[1024];
  char acBoundary[BF_VOICE_BOUNDARY_CAP];
  int iFileHdr = 0;
  int iEnd = 0;
  size_t uTotal = 0u;
  size_t uOff = 0u;
  uint8 *pu8Body = NULL;

  if ((NULL == pstIn) || (NULL == pstIn->pu8Audio) || (0u == pstIn->uAudioLen) ||
      (NULL == pstIn->pcFilename) || (NULL == pstIn->pcMimeType) || (NULL == pstIn->pcBoundary) ||
      ('\0' == pstIn->pcBoundary[0]) || (NULL == ppu8BodyOut) || (NULL == puBodyLenOut))
  {
    return DM_INVALID;
  }
  *ppu8BodyOut = NULL;
  *puBodyLenOut = 0u;

  voice_cd__sanitize_field(pstIn->pcBoundary, acBoundary, sizeof(acBoundary));
  voice_cd__sanitize_field(pstIn->pcModel, acModel, sizeof(acModel));
  voice_cd__sanitize_field(pstIn->pcLanguage, acLang, sizeof(acLang));
  if (DM_TRUE == voice_cd__host_eq_nocase(acLang, strlen(acLang), "auto"))
  {
    acLang[0] = '\0';
  }
  voice_cd__sanitize_field(pstIn->pcPrompt, acPrompt, sizeof(acPrompt));

  iFileHdr = snprintf(acFileHdr, sizeof(acFileHdr),
                      "--%s\r\nContent-Disposition: form-data; name=\"file\"; filename=\"%s\"\r\n"
                      "Content-Type: %s\r\n\r\n",
                      acBoundary, pstIn->pcFilename, pstIn->pcMimeType);
  iEnd = snprintf(acEnd, sizeof(acEnd), "--%s--\r\n", acBoundary);
  if ((iFileHdr <= 0) || ((size_t)iFileHdr >= sizeof(acFileHdr)) || (iEnd <= 0) ||
      ((size_t)iEnd >= sizeof(acEnd)))
  {
    return DM_RANGE;
  }

  uTotal = (size_t)iFileHdr + pstIn->uAudioLen + 2u;
  uTotal = voice_cd__mp_append_text(NULL, uTotal, acBoundary, "model", acModel);
  uTotal = voice_cd__mp_append_text(NULL, uTotal, acBoundary, "language", acLang);
  uTotal = voice_cd__mp_append_text(NULL, uTotal, acBoundary, "prompt", acPrompt);
  uTotal += (size_t)iEnd;

  pu8Body = (uint8 *)dm_malloc_tag(uTotal, BF_MEM_TAG_HTTP);
  if (NULL == pu8Body)
  {
    return DM_ALLOC;
  }
  uOff = voice_cd__mp_append(pu8Body, uOff, acFileHdr, (size_t)iFileHdr);
  uOff = voice_cd__mp_append(pu8Body, uOff, pstIn->pu8Audio, pstIn->uAudioLen);
  uOff = voice_cd__mp_append(pu8Body, uOff, "\r\n", 2u);
  uOff = voice_cd__mp_append_text(pu8Body, uOff, acBoundary, "model", acModel);
  uOff = voice_cd__mp_append_text(pu8Body, uOff, acBoundary, "language", acLang);
  uOff = voice_cd__mp_append_text(pu8Body, uOff, acBoundary, "prompt", acPrompt);
  uOff = voice_cd__mp_append(pu8Body, uOff, acEnd, (size_t)iEnd);

  *ppu8BodyOut = pu8Body;
  *puBodyLenOut = uOff;
  return DM_OK;
}

int bf_voice_parse_response(dm_in const char *pcResp, dm_in size_t uRespLen, dm_out char *pcTextOut,
                            dm_in size_t uTextCap)
{
  dm_json_doc_t *pstDoc = NULL;
  size_t uStart = 0u;
  size_t uEnd = 0u;
  size_t uCopy = 0u;

  if ((NULL == pcResp) || (NULL == pcTextOut) || (0u == uTextCap))
  {
    return DM_INVALID;
  }
  pcTextOut[0] = '\0';
  if (0u == uRespLen)
  {
    return DM_OK;
  }

  pstDoc = dm_json_read(pcResp, uRespLen, BF_VOICE_HTTP_RESP_MAX, NULL);
  if (NULL != pstDoc)
  {
    const dm_json_val_t *pstRoot = dm_json_doc_root(pstDoc);
    const char *pcText = dm_json_str(pstRoot, "/text", NULL);
    int iRc = DM_IO;

    if (NULL != pcText)
    {
      bf_str_copy(pcTextOut, uTextCap, pcText);
      iRc = DM_OK;
    }
    dm_json_doc_free(pstDoc);
    return iRc;
  }

  uEnd = uRespLen;
  while ((uStart < uEnd) && ((' ' == pcResp[uStart]) || ('\t' == pcResp[uStart]) ||
                             ('\r' == pcResp[uStart]) || ('\n' == pcResp[uStart])))
  {
    uStart++;
  }
  while ((uEnd > uStart) && ((' ' == pcResp[uEnd - 1u]) || ('\t' == pcResp[uEnd - 1u]) ||
                             ('\r' == pcResp[uEnd - 1u]) || ('\n' == pcResp[uEnd - 1u])))
  {
    uEnd--;
  }
  uCopy = uEnd - uStart;
  if (uCopy >= uTextCap)
  {
    uCopy = uTextCap - 1u;
  }
  if (uCopy > 0u)
  {
    memcpy(pcTextOut, pcResp + uStart, uCopy);
  }
  pcTextOut[uCopy] = '\0';
  return DM_OK;
}

static int voice_codec__strncasecmp(dm_in const char *pcA, dm_in const char *pcB, dm_in size_t uN)
{
  size_t uI = 0u;
  for (uI = 0u; uI < uN; uI++)
  {
    char cA = pcA[uI];
    char cB = pcB[uI];
    if ((cA >= 'A') && (cA <= 'Z'))
      cA = (char)(cA + ('a' - 'A'));
    if ((cB >= 'A') && (cB <= 'Z'))
      cB = (char)(cB + ('a' - 'A'));
    if (cA != cB)
      return (int)(unsigned char)cA - (int)(unsigned char)cB;
    if ('\0' == cA)
      return 0;
  }
  return 0;
}

static bool_t voice_codec__chunked_complete(dm_in const char *pcBody, dm_in size_t uBodyLen)
{
  size_t uPos = 0u;
  while (uPos < uBodyLen)
  {
    const char *pcNl = memchr(pcBody + uPos, '\n', uBodyLen - uPos);
    size_t uChunk = 0u, uLineEnd = 0u, uI = 0u;
    if (NULL == pcNl)
      return DM_FALSE;
    uLineEnd = (size_t)(pcNl - pcBody);
    for (uI = uPos; uI < uLineEnd; uI++)
    {
      char c = pcBody[uI];
      if ((';' == c) || ('\r' == c) || (' ' == c))
        break;
      if ((c >= '0') && (c <= '9'))
        uChunk = (uChunk * 16u) + (size_t)(c - '0');
      else if ((c >= 'a') && (c <= 'f'))
        uChunk = (uChunk * 16u) + (size_t)(10 + (c - 'a'));
      else if ((c >= 'A') && (c <= 'F'))
        uChunk = (uChunk * 16u) + (size_t)(10 + (c - 'A'));
      else
        return DM_FALSE;
    }
    uPos = uLineEnd + 1u;
    if (0u == uChunk)
      return (((uPos + 2u) <= uBodyLen) && (0 == memcmp(pcBody + uPos, "\r\n", 2u))) ? DM_TRUE
                                                                                     : DM_FALSE;
    if ((uPos + uChunk + 2u) > uBodyLen)
      return DM_FALSE;
    uPos += uChunk;
    if ((uPos < uBodyLen) && ('\r' == pcBody[uPos]))
      uPos++;
    if ((uPos < uBodyLen) && ('\n' == pcBody[uPos]))
      uPos++;
  }
  return DM_FALSE;
}

static bool_t voice_codec__hdr_has_close(dm_in const char *pcLine, dm_in size_t uLineLen)
{
  size_t uK = 0u;
  for (uK = 11u; (uK + 5u) <= uLineLen; uK++)
  {
    if (0 == voice_codec__strncasecmp(pcLine + uK, "close", 5u))
      return DM_TRUE;
  }
  return DM_FALSE;
}

bool_t bf_voice_http_rx_frame_ready(dm_in const char *pcBuf, dm_in size_t uLen,
                                    dm_out bool_t *pbCanKeepAlive)
{
  const char *pcSep = NULL;
  const char *pcLine = NULL;
  const char *pcBody = NULL;
  size_t uHdrLen = 0u, uBodyLen = 0u;
  bool_t bChunked = DM_FALSE;
  bool_t bConnClose = DM_FALSE;
  bool_t bHttp11 = DM_FALSE;
  int64 i64ContentLen = -1;

  *pbCanKeepAlive = DM_FALSE;
  if ((NULL == pcBuf) || (uLen < 12u))
    return DM_FALSE;
  pcSep = strstr(pcBuf, "\r\n\r\n");
  if (NULL == pcSep)
    return DM_FALSE;
  bHttp11 = (0 == strncmp(pcBuf, "HTTP/1.1", 8u)) ? DM_TRUE : DM_FALSE;
  uHdrLen = (size_t)(pcSep - pcBuf);
  pcLine = strstr(pcBuf, "\r\n");
  while ((NULL != pcLine) && ((size_t)(pcLine - pcBuf) < uHdrLen))
  {
    const char *pcNext = NULL;
    pcLine += 2;
    if ((size_t)(pcLine - pcBuf) >= uHdrLen)
      break;
    pcNext = strstr(pcLine, "\r\n");
    if (0 == voice_codec__strncasecmp(pcLine, "Transfer-Encoding:", 18u))
    {
      if (NULL != strstr(pcLine, "chunked"))
        bChunked = DM_TRUE;
    }
    else if (0 == voice_codec__strncasecmp(pcLine, "Content-Length:", 15u))
    {
      i64ContentLen = (int64)strtoll(pcLine + 15, NULL, 10);
    }
    else if (0 == voice_codec__strncasecmp(pcLine, "Connection:", 11u))
    {
      size_t uLineLen =
          (NULL != pcNext) ? (size_t)(pcNext - pcLine) : (uHdrLen - (size_t)(pcLine - pcBuf));
      if (DM_TRUE == voice_codec__hdr_has_close(pcLine, uLineLen))
        bConnClose = DM_TRUE;
    }
    pcLine = pcNext;
  }
  pcBody = pcSep + 4;
  uBodyLen = uLen - (size_t)(pcBody - pcBuf);
  if ((i64ContentLen >= 0) && (uBodyLen >= (size_t)i64ContentLen))
  {
    *pbCanKeepAlive =
        ((DM_TRUE == bHttp11) && (DM_FALSE == bConnClose) && (uBodyLen == (size_t)i64ContentLen))
            ? DM_TRUE
            : DM_FALSE;
    return DM_TRUE;
  }
  if ((DM_TRUE == bChunked) && (DM_TRUE == voice_codec__chunked_complete(pcBody, uBodyLen)))
  {
    *pbCanKeepAlive = ((DM_TRUE == bHttp11) && (DM_FALSE == bConnClose)) ? DM_TRUE : DM_FALSE;
    return DM_TRUE;
  }
  return DM_FALSE;
}
