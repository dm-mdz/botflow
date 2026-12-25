/**
 ******************************************************************************
 * @file    bf_biz_tool_browser_redact.c
 * @brief   B4 内置浏览器 DOM 脱敏通用缓冲与属性匹配辅助函数（自 browser.c 拆出）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.tool.browser"

#include "bf_biz_tool_priv.h"

#include <dm/crypto.h>
#include <dm/mem.h>

#include <string.h>

int bf__tool_buf_append(dm_io bf__tool_buf_st *pstB, dm_in const char *pcSrc, dm_in size_t uAdd)
{
  size_t uNeed = 0u;

  if (0u == uAdd)
  {
    return DM_OK;
  }
  if (uAdd > (SIZE_MAX - pstB->uLen - 1u))
  {
    return DM_OVERFLOW;
  }
  uNeed = pstB->uLen + uAdd + 1u;
  if (uNeed > (BF_BROWSER_DOM_MAX_BYTES + 65536u))
  {
    return DM_OVERFLOW;
  }
  if (uNeed > pstB->uCap)
  {
    size_t uNewCap = (0u == pstB->uCap) ? 256u : pstB->uCap;
    char *pcNew = NULL;
    while (uNewCap < uNeed)
    {
      if (uNewCap > (SIZE_MAX / 2u))
      {
        uNewCap = uNeed;
        break;
      }
      uNewCap *= 2u;
    }
    pcNew = (char *)dm_malloc_tag(uNewCap, DM_MEM_TAG_SCENARIO);
    if (NULL == pcNew)
    {
      return DM_ALLOC;
    }
    if ((NULL != pstB->pcData) && (pstB->uLen > 0u))
    {
      memcpy(pcNew, pstB->pcData, pstB->uLen);
    }
    if (NULL != pstB->pcData)
    {
      dm_crypto_zero(pstB->pcData, pstB->uCap);
      dm_free_tag(pstB->pcData);
    }
    pstB->pcData = pcNew;
    pstB->uCap = uNewCap;
  }
  memcpy(pstB->pcData + pstB->uLen, pcSrc, uAdd);
  pstB->uLen += uAdd;
  pstB->pcData[pstB->uLen] = '\0';
  return DM_OK;
}

bool_t bf__tool_ieq_n(dm_in const char *pcA, dm_in size_t uLen, dm_in const char *pcLit)
{
  size_t uI = 0u;
  size_t uLitLen = strlen(pcLit);

  if (uLen != uLitLen)
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < uLen; uI++)
  {
    if (bf__tool_ascii_lower(pcA[uI]) != bf__tool_ascii_lower(pcLit[uI]))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

bool_t bf__tool_icontains_n(dm_in const char *pcHay, dm_in size_t uHayLen,
                            dm_in const char *pcNeedle)
{
  size_t uNLen = strlen(pcNeedle);
  size_t uI = 0u;

  if ((0u == uNLen) || (uHayLen < uNLen))
  {
    return DM_FALSE;
  }
  for (uI = 0u; (uI + uNLen) <= uHayLen; uI++)
  {
    if (DM_TRUE == bf__tool_ieq_n(pcHay + uI, uNLen, pcNeedle))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bool_t bf__tool_is_ws(dm_in char cCh)
{
  return ((' ' == cCh) || ('\t' == cCh) || ('\r' == cCh) || ('\n' == cCh) || ('\f' == cCh))
             ? DM_TRUE
             : DM_FALSE;
}

bool_t bf__tool_is_void_tag(dm_in const char *pcTag, dm_in size_t uLen)
{
  static const char *const s_apcVoid[] = {"area",  "base",   "br",    "col",  "embed",
                                          "hr",    "img",    "input", "link", "meta",
                                          "param", "source", "track", "wbr"};
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < ARRAY_SIZE(s_apcVoid); u32I++)
  {
    if (DM_TRUE == bf__tool_ieq_n(pcTag, uLen, s_apcVoid[u32I]))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

int bf__tool_emit_redacted_values(dm_in const char *pcTag, dm_in size_t uTagLen,
                                  dm_in const bf__tool_tag_attr_st *pastAttrs,
                                  dm_in uint32 u32AttrCnt, dm_io bf__tool_buf_st *pstOut)
{
  size_t uEmit = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  for (u32I = 0u; u32I < u32AttrCnt; u32I++)
  {
    const bf__tool_tag_attr_st *pstA = &pastAttrs[u32I];
    if ((DM_TRUE == pstA->bHasVal) &&
        (DM_TRUE == bf__tool_ieq_n(pcTag + pstA->uNameOff, pstA->uNameLen, "value")))
    {
      iRc = bf__tool_buf_append(pstOut, pcTag + uEmit, pstA->uRawValStart - uEmit);
      if (DM_OK != iRc)
      {
        return iRc;
      }
      iRc = bf__tool_buf_append(pstOut, "\"[REDACTED]\"", 12u);
      if (DM_OK != iRc)
      {
        return iRc;
      }
      uEmit = pstA->uRawValEnd;
    }
  }
  return bf__tool_buf_append(pstOut, pcTag + uEmit, uTagLen - uEmit);
}
