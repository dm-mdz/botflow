/**
 ******************************************************************************
 * @file    bf_svc_gate_vault_scrub.c
 * @brief   BF-683 密码箱多编码流式脱敏擦除器：
 *          - 擦除 raw / Base64 / Base64URL / URL 大小写无关百分号编码 /
 *            JSON 转义(\n \" \\ \/) / 全量 PEM >=16c 逐行；
 *          - 动态无上限重叠窗口（overlap = max_needle - 1）防跨 chunk 切片漏网。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.vault.scrub"

#include "bf_mem_tags.h"
#include "bf_svc_sec_priv.h"

#include <dm/codec.h>
#include <dm/crypto.h>
#include <dm/mem.h>

#include <ctype.h>
#include <string.h>

#define BF_VAULT_SCRUB_NEEDLES_LIMIT 4096u

static int scrub__add_needle(dm_io bf_vault_scrubber_st *pstS, dm_in const char *pcPat,
                             dm_in size_t uLen, dm_in bool_t bUrlCi)
{
  uint32 u32I = 0u;
  char *pcCopy = NULL;

  if ((NULL == pstS) || (NULL == pcPat) || (uLen < 4u) ||
      (pstS->u32NeedleCount >= BF_VAULT_SCRUB_NEEDLES_LIMIT))
  {
    return DM_OK;
  }
  for (u32I = 0u; u32I < pstS->u32NeedleCount; u32I++)
  {
    if ((pstS->pstNeedles[u32I].uPatLen == uLen) &&
        (pstS->pstNeedles[u32I].bUrlCaseInsensitive == bUrlCi) &&
        (0 == memcmp(pstS->pstNeedles[u32I].pcPat, pcPat, uLen)))
    {
      return DM_OK;
    }
  }
  if (pstS->u32NeedleCount >= pstS->u32NeedleCap)
  {
    uint32 u32NewCap = (0u == pstS->u32NeedleCap) ? 16u : (pstS->u32NeedleCap * 2u);
    bf_vault_scrub_needle_st *pstNew = NULL;
    if (u32NewCap > BF_VAULT_SCRUB_NEEDLES_LIMIT)
      u32NewCap = BF_VAULT_SCRUB_NEEDLES_LIMIT;
    pstNew =
        (bf_vault_scrub_needle_st *)dm_calloc_tag(u32NewCap, sizeof(*pstNew), BF_MEM_TAG_CRYPTO);
    if (NULL == pstNew)
      return DM_ALLOC;
    if ((NULL != pstS->pstNeedles) && (pstS->u32NeedleCount > 0u))
    {
      memcpy(pstNew, pstS->pstNeedles, pstS->u32NeedleCount * sizeof(*pstNew));
      dm_crypto_zero(pstS->pstNeedles, pstS->u32NeedleCap * sizeof(*pstNew));
      dm_free_tag(pstS->pstNeedles);
    }
    pstS->pstNeedles = pstNew;
    pstS->u32NeedleCap = u32NewCap;
  }
  pcCopy = (char *)dm_malloc_tag(uLen + 1u, BF_MEM_TAG_CRYPTO);
  if (NULL == pcCopy)
    return DM_ALLOC;
  memcpy(pcCopy, pcPat, uLen);
  pcCopy[uLen] = '\0';
  pstS->pstNeedles[pstS->u32NeedleCount].pcPat = pcCopy;
  pstS->pstNeedles[pstS->u32NeedleCount].uPatLen = uLen;
  pstS->pstNeedles[pstS->u32NeedleCount].bUrlCaseInsensitive = bUrlCi;
  pstS->u32NeedleCount++;
  if (uLen > pstS->uMaxNeedleLen)
    pstS->uMaxNeedleLen = uLen;
  return DM_OK;
}

static size_t scrub__b64_encode(dm_in const uint8 *pu8In, dm_in size_t uInLen, dm_in bool_t bUrl,
                                dm_out char *pcOut, dm_in size_t uOutCap)
{
  uint32 u32Flags = (DM_TRUE == bUrl) ? (DM_BASE64_FLAG_URLSAFE | DM_BASE64_FLAG_NO_PAD)
                                      : DM_BASE64_FLAG_STANDARD;

  if ((NULL == pcOut) || (0u == uOutCap))
  {
    return 0u;
  }
  if (DM_OK != dm_base64_encode(pu8In, uInLen, pcOut, uOutCap, u32Flags))
  {
    pcOut[0] = '\0';
    return 0u;
  }
  return strlen(pcOut);
}

static size_t scrub__url_encode(dm_in const char *pcIn, dm_in size_t uInLen, dm_out char *pcOut,
                                dm_in size_t uOutCap)
{
  size_t uI = 0u;
  size_t uPos = 0u;

  for (uI = 0u; uI < uInLen; uI++)
  {
    unsigned char uc = (unsigned char)pcIn[uI];
    if (isalnum(uc) || ('-' == uc) || ('_' == uc) || ('.' == uc) || ('~' == uc))
    {
      if (uPos + 1u >= uOutCap)
        break;
      pcOut[uPos++] = (char)uc;
    }
    else
    {
      uint8 u8Byte = (uint8)uc;
      if (uPos + 3u >= uOutCap)
        break;
      pcOut[uPos++] = '%';
      (void)dm_hex_encode(&u8Byte, 1u, pcOut + uPos, uOutCap - uPos, DM_HEX_FLAG_UPPER);
      uPos += 2u;
    }
  }
  if (uPos < uOutCap)
    pcOut[uPos] = '\0';
  return uPos;
}

static size_t scrub__json_encode(dm_in const char *pcIn, dm_in size_t uInLen,
                                 dm_in bool_t bEscapeSlash, dm_out char *pcOut, dm_in size_t uCap)
{
  size_t uI = 0u;
  size_t uPos = 0u;

  for (uI = 0u; uI < uInLen; uI++)
  {
    char c = pcIn[uI];
    char cEsc = '\0';
    if ('\n' == c)
      cEsc = 'n';
    else if ('\r' == c)
      cEsc = 'r';
    else if ('\t' == c)
      cEsc = 't';
    else if (('"' == c) || ('\\' == c) || ((DM_TRUE == bEscapeSlash) && ('/' == c)))
      cEsc = c;
    if ('\0' != cEsc)
    {
      if (uPos + 2u >= uCap)
        break;
      pcOut[uPos++] = '\\';
      pcOut[uPos++] = cEsc;
    }
    else
    {
      if (uPos + 1u >= uCap)
        break;
      pcOut[uPos++] = c;
    }
  }
  if (uPos < uCap)
    pcOut[uPos] = '\0';
  return uPos;
}

static int scrub__add_pem_lines(dm_io bf_vault_scrubber_st *pstS, dm_in const char *pcSecret,
                                dm_in size_t uSecretLen)
{
  size_t uPos = 0u;
  int iRc = DM_OK;

  while ((uPos < uSecretLen) && (DM_OK == iRc))
  {
    size_t uLineStart = uPos;
    size_t uLineEnd = uPos;
    while ((uLineEnd < uSecretLen) && ('\n' != pcSecret[uLineEnd]) && ('\r' != pcSecret[uLineEnd]))
      uLineEnd++;
    uPos = uLineEnd;
    while ((uPos < uSecretLen) && (('\n' == pcSecret[uPos]) || ('\r' == pcSecret[uPos])))
      uPos++;
    while ((uLineStart < uLineEnd) &&
           ((' ' == pcSecret[uLineStart]) || ('\t' == pcSecret[uLineStart])))
      uLineStart++;
    while ((uLineEnd > uLineStart) &&
           ((' ' == pcSecret[uLineEnd - 1u]) || ('\t' == pcSecret[uLineEnd - 1u])))
      uLineEnd--;
    {
      size_t uLLen = uLineEnd - uLineStart;
      if ((uLLen >= 16u) &&
          !((uLLen >= 10u) && (0 == strncmp(pcSecret + uLineStart, "-----BEGIN", 10u))) &&
          !((uLLen >= 8u) && (0 == strncmp(pcSecret + uLineStart, "-----END", 8u))))
      {
        iRc = scrub__add_needle(pstS, pcSecret + uLineStart, uLLen, DM_FALSE);
      }
    }
  }
  return iRc;
}

int sec__vault_scrub_add_secret(dm_io bf_vault_scrubber_st *pstS, dm_in const char *pcSecret,
                                dm_in size_t uSecretLen)
{
  size_t uCap = 0u;
  char *pcTmp = NULL;
  size_t uEncLen = 0u;
  int iRc = DM_OK;

  if ((NULL == pstS) || (NULL == pcSecret) || (0u == uSecretLen))
    return DM_OK;
  iRc = scrub__add_needle(pstS, pcSecret, uSecretLen, DM_FALSE);
  if ((DM_OK == iRc) && (uSecretLen <= BF_SEC_SECRET_LARGE_MAX))
  {
    uCap = (uSecretLen * 3u) + 16u;
    pcTmp = (char *)dm_malloc_tag(uCap, BF_MEM_TAG_CRYPTO);
    if (NULL == pcTmp)
      iRc = DM_ALLOC;
    else
    {
      uEncLen = scrub__b64_encode((const uint8 *)pcSecret, uSecretLen, DM_FALSE, pcTmp, uCap);
      if (uEncLen >= 4u)
        iRc = scrub__add_needle(pstS, pcTmp, uEncLen, DM_FALSE);
      if (DM_OK == iRc)
      {
        uEncLen = scrub__b64_encode((const uint8 *)pcSecret, uSecretLen, DM_TRUE, pcTmp, uCap);
        if (uEncLen >= 4u)
          iRc = scrub__add_needle(pstS, pcTmp, uEncLen, DM_FALSE);
      }
      if (DM_OK == iRc)
      {
        uEncLen = scrub__url_encode(pcSecret, uSecretLen, pcTmp, uCap);
        if (uEncLen >= 4u)
          iRc = scrub__add_needle(pstS, pcTmp, uEncLen, DM_TRUE);
      }
      if (DM_OK == iRc)
      {
        uEncLen = scrub__json_encode(pcSecret, uSecretLen, DM_FALSE, pcTmp, uCap);
        if (uEncLen >= 4u)
          iRc = scrub__add_needle(pstS, pcTmp, uEncLen, DM_FALSE);
      }
      if ((DM_OK == iRc) && (NULL != memchr(pcSecret, '/', uSecretLen)))
      {
        uEncLen = scrub__json_encode(pcSecret, uSecretLen, DM_TRUE, pcTmp, uCap);
        if (uEncLen >= 4u)
          iRc = scrub__add_needle(pstS, pcTmp, uEncLen, DM_FALSE);
      }
      dm_crypto_zero(pcTmp, uCap);
      dm_free_tag(pcTmp);
    }
  }
  if ((DM_OK == iRc) && (NULL != memchr(pcSecret, '\n', uSecretLen)))
    iRc = scrub__add_pem_lines(pstS, pcSecret, uSecretLen);
  return iRc;
}

int bf_vault_scrubber_init(dm_out bf_vault_scrubber_st *pstS, dm_in const char *pcSecret,
                           dm_in size_t uSecretLen)
{
  int iRc = DM_OK;

  if (NULL == pstS)
    return DM_INVALID;
  memset(pstS, 0, sizeof(*pstS));
  iRc = sec__vault_scrub_add_secret(pstS, pcSecret, uSecretLen);
  if (DM_OK != iRc)
    bf_vault_scrubber_fini(pstS);
  return iRc;
}

int bf_vault_scrubber_add(dm_io bf_vault_scrubber_st *pstS, dm_in const char *pcSecret,
                          dm_in size_t uSecretLen)
{
  if (NULL == pstS)
    return DM_INVALID;
  return sec__vault_scrub_add_secret(pstS, pcSecret, uSecretLen);
}

static bool_t scrub__needle_eq(dm_in const bf_vault_scrub_needle_st *pstN, dm_in const char *pcBuf)
{
  size_t uI = 0u;

  if (pcBuf[0] != pstN->pcPat[0])
    return DM_FALSE;
  if (DM_FALSE == pstN->bUrlCaseInsensitive)
    return (0 == memcmp(pcBuf, pstN->pcPat, pstN->uPatLen)) ? DM_TRUE : DM_FALSE;
  while (uI < pstN->uPatLen)
  {
    if ('%' == pstN->pcPat[uI])
    {
      if (('%' != pcBuf[uI]) || ((uI + 2u) >= pstN->uPatLen))
        return DM_FALSE;
      if ((toupper((unsigned char)pcBuf[uI + 1u]) != (unsigned char)pstN->pcPat[uI + 1u]) ||
          (toupper((unsigned char)pcBuf[uI + 2u]) != (unsigned char)pstN->pcPat[uI + 2u]))
      {
        return DM_FALSE;
      }
      uI += 3u;
    }
    else
    {
      if (pcBuf[uI] != pstN->pcPat[uI])
        return DM_FALSE;
      uI++;
    }
  }
  return DM_TRUE;
}

static size_t scrub__match_at(dm_in const bf_vault_scrubber_st *pstS, dm_in const char *pcBuf,
                              dm_in size_t uTotal, dm_in size_t uPos)
{
  uint32 u32I = 0u;
  size_t uBest = 0u;

  for (u32I = 0u; u32I < pstS->u32NeedleCount; u32I++)
  {
    const bf_vault_scrub_needle_st *pstN = &pstS->pstNeedles[u32I];
    if ((pstN->uPatLen > uBest) && ((uPos + pstN->uPatLen) <= uTotal) &&
        (DM_TRUE == scrub__needle_eq(pstN, pcBuf + uPos)))
    {
      uBest = pstN->uPatLen;
    }
  }
  return uBest;
}

static int scrub__save_tail(dm_io bf_vault_scrubber_st *pstS, dm_in const char *pcSrc,
                            dm_in size_t uLen)
{
  if ((NULL != pstS->pcTail) && (pstS->uTailCap > 0u))
    dm_crypto_zero(pstS->pcTail, pstS->uTailCap);
  pstS->uTailLen = 0u;
  if (0u == uLen)
    return DM_OK;
  if ((uLen + 1u) > pstS->uTailCap)
  {
    size_t uNewCap = uLen + 1u;
    char *pcNew = (char *)dm_malloc_tag(uNewCap, BF_MEM_TAG_CRYPTO);
    if (NULL == pcNew)
      return DM_ALLOC;
    if (NULL != pstS->pcTail)
      dm_free_tag(pstS->pcTail);
    pstS->pcTail = pcNew;
    pstS->uTailCap = uNewCap;
  }
  memcpy(pstS->pcTail, pcSrc, uLen);
  pstS->pcTail[uLen] = '\0';
  pstS->uTailLen = uLen;
  return DM_OK;
}

int bf_vault_scrubber_feed(dm_io bf_vault_scrubber_st *pstS, dm_in const char *pcChunk,
                           dm_in size_t uChunkLen, dm_io bf_jbuf_st *pstOut)
{
  size_t uTotal = 0u;
  size_t uOverlap = 0u;
  size_t uPos = 0u;
  char *pcWork = NULL;
  int iRc = DM_OK;

  if ((NULL == pstS) || (NULL == pstOut))
    return DM_INVALID;
  if ((NULL == pcChunk) || (0u == uChunkLen))
    return DM_OK;
  if (0u == pstS->u32NeedleCount)
    return bf_jbuf_append_n(pstOut, pcChunk, uChunkLen);

  uTotal = pstS->uTailLen + uChunkLen;
  pcWork = (char *)dm_malloc_tag(uTotal + 1u, BF_MEM_TAG_CRYPTO);
  if (NULL == pcWork)
    return DM_ALLOC;
  if ((pstS->uTailLen > 0u) && (NULL != pstS->pcTail))
    memcpy(pcWork, pstS->pcTail, pstS->uTailLen);
  memcpy(pcWork + pstS->uTailLen, pcChunk, uChunkLen);
  pcWork[uTotal] = '\0';

  uOverlap = (pstS->uMaxNeedleLen > 1u) ? (pstS->uMaxNeedleLen - 1u) : 0u;
  while ((uPos < uTotal) && (DM_OK == iRc))
  {
    size_t uHit = scrub__match_at(pstS, pcWork, uTotal, uPos);
    if (uHit > 0u)
    {
      pstS->u32HitCount++;
      iRc = bf_jbuf_append_n(pstOut, BF_VAULT_SCRUB_TOKEN, strlen(BF_VAULT_SCRUB_TOKEN));
      uPos += uHit;
      continue;
    }
    if ((uTotal - uPos) <= uOverlap)
      break;
    iRc = bf_jbuf_append_n(pstOut, pcWork + uPos, 1u);
    uPos++;
  }

  if (DM_OK == iRc)
    iRc = scrub__save_tail(pstS, pcWork + uPos, (uPos < uTotal) ? (uTotal - uPos) : 0u);
  dm_crypto_zero(pcWork, uTotal + 1u);
  dm_free_tag(pcWork);
  return iRc;
}

static bool_t scrub__prefix_eq(dm_in const bf_vault_scrub_needle_st *pstN, dm_in const char *pcBuf,
                               dm_in size_t uRem)
{
  size_t uI = 0u;

  if ((uRem == 0u) || (uRem >= pstN->uPatLen) || (pcBuf[0] != pstN->pcPat[0]))
    return DM_FALSE;
  if (DM_FALSE == pstN->bUrlCaseInsensitive)
    return (0 == memcmp(pcBuf, pstN->pcPat, uRem)) ? DM_TRUE : DM_FALSE;
  while (uI < uRem)
  {
    if ('%' == pstN->pcPat[uI])
    {
      if ('%' != pcBuf[uI])
        return DM_FALSE;
      if (((uI + 1u) < uRem) &&
          (toupper((unsigned char)pcBuf[uI + 1u]) != (unsigned char)pstN->pcPat[uI + 1u]))
        return DM_FALSE;
      if (((uI + 2u) < uRem) &&
          (toupper((unsigned char)pcBuf[uI + 2u]) != (unsigned char)pstN->pcPat[uI + 2u]))
        return DM_FALSE;
      uI += 3u;
    }
    else
    {
      if (pcBuf[uI] != pstN->pcPat[uI])
        return DM_FALSE;
      uI++;
    }
  }
  return DM_TRUE;
}

static bool_t scrub__has_prefix_match(dm_in const bf_vault_scrubber_st *pstS,
                                      dm_in const char *pcBuf, dm_in size_t uRem)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < pstS->u32NeedleCount; u32I++)
  {
    if (DM_TRUE == scrub__prefix_eq(&pstS->pstNeedles[u32I], pcBuf, uRem))
      return DM_TRUE;
  }
  return DM_FALSE;
}

int bf_vault_scrubber_feed_prefix_hold(dm_io bf_vault_scrubber_st *pstS, dm_in const char *pcChunk,
                                       dm_in size_t uChunkLen, dm_io bf_jbuf_st *pstOut)
{
  size_t uTotal = 0u;
  size_t uOverlap = 0u;
  size_t uPos = 0u;
  char *pcWork = NULL;
  int iRc = DM_OK;

  if ((NULL == pstS) || (NULL == pstOut))
    return DM_INVALID;
  if ((NULL == pcChunk) || (0u == uChunkLen))
    return DM_OK;
  if (0u == pstS->u32NeedleCount)
    return bf_jbuf_append_n(pstOut, pcChunk, uChunkLen);

  uTotal = pstS->uTailLen + uChunkLen;
  pcWork = (char *)dm_malloc_tag(uTotal + 1u, BF_MEM_TAG_CRYPTO);
  if (NULL == pcWork)
    return DM_ALLOC;
  if ((pstS->uTailLen > 0u) && (NULL != pstS->pcTail))
    memcpy(pcWork, pstS->pcTail, pstS->uTailLen);
  memcpy(pcWork + pstS->uTailLen, pcChunk, uChunkLen);
  pcWork[uTotal] = '\0';

  uOverlap = (pstS->uMaxNeedleLen > 1u) ? (pstS->uMaxNeedleLen - 1u) : 0u;
  while ((uPos < uTotal) && (DM_OK == iRc))
  {
    size_t uHit = scrub__match_at(pstS, pcWork, uTotal, uPos);
    if (uHit > 0u)
    {
      pstS->u32HitCount++;
      iRc = bf_jbuf_append_n(pstOut, BF_VAULT_SCRUB_TOKEN, strlen(BF_VAULT_SCRUB_TOKEN));
      uPos += uHit;
      continue;
    }
    if (((uTotal - uPos) <= uOverlap) &&
        (DM_TRUE == scrub__has_prefix_match(pstS, pcWork + uPos, uTotal - uPos)))
      break;
    iRc = bf_jbuf_append_n(pstOut, pcWork + uPos, 1u);
    uPos++;
  }

  if (DM_OK == iRc)
    iRc = scrub__save_tail(pstS, pcWork + uPos, (uPos < uTotal) ? (uTotal - uPos) : 0u);
  dm_crypto_zero(pcWork, uTotal + 1u);
  dm_free_tag(pcWork);
  return iRc;
}

int bf_vault_scrubber_flush(dm_io bf_vault_scrubber_st *pstS, dm_io bf_jbuf_st *pstOut)
{
  size_t uPos = 0u;
  int iRc = DM_OK;

  if ((NULL == pstS) || (NULL == pstOut))
    return DM_INVALID;
  while ((uPos < pstS->uTailLen) && (NULL != pstS->pcTail) && (DM_OK == iRc))
  {
    size_t uHit = scrub__match_at(pstS, pstS->pcTail, pstS->uTailLen, uPos);
    if (uHit > 0u)
    {
      pstS->u32HitCount++;
      iRc = bf_jbuf_append_n(pstOut, BF_VAULT_SCRUB_TOKEN, strlen(BF_VAULT_SCRUB_TOKEN));
      uPos += uHit;
    }
    else
    {
      iRc = bf_jbuf_append_n(pstOut, pstS->pcTail + uPos, 1u);
      uPos++;
    }
  }
  if ((NULL != pstS->pcTail) && (pstS->uTailCap > 0u))
    dm_crypto_zero(pstS->pcTail, pstS->uTailCap);
  pstS->uTailLen = 0u;
  return iRc;
}

void bf_vault_scrubber_fini(dm_io bf_vault_scrubber_st *pstS)
{
  uint32 u32I = 0u;

  if (NULL == pstS)
    return;
  if (NULL != pstS->pstNeedles)
  {
    for (u32I = 0u; u32I < pstS->u32NeedleCount; u32I++)
    {
      if (NULL != pstS->pstNeedles[u32I].pcPat)
      {
        dm_crypto_zero(pstS->pstNeedles[u32I].pcPat, pstS->pstNeedles[u32I].uPatLen + 1u);
        dm_free_tag(pstS->pstNeedles[u32I].pcPat);
      }
    }
    dm_crypto_zero(pstS->pstNeedles, pstS->u32NeedleCap * sizeof(*pstS->pstNeedles));
    dm_free_tag(pstS->pstNeedles);
  }
  if (NULL != pstS->pcTail)
  {
    dm_crypto_zero(pstS->pcTail, pstS->uTailCap);
    dm_free_tag(pstS->pcTail);
  }
  dm_crypto_zero(pstS, sizeof(*pstS));
}
