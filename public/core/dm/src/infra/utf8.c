/**
 ******************************************************************************
 * @file    utf8.c
 * @brief   dm 零依赖 RFC 3629 UTF-8 校验、码点解码、安全截断与 U+FFFD 清洗实现。
 ******************************************************************************
 */

#include <dm/utf8.h>
#include <dm.h>

#include <stdint.h>
#include <string.h>

static bool_t dm__utf8_is_cont(dm_in uint8 u8Byte)
{
  return (0x80u == (u8Byte & 0xC0u)) ? DM_TRUE : DM_FALSE;
}

static bool_t dm__utf8_decode_3b(dm_in const uint8 *pu8, dm_in size_t uRem, dm_out uint32 *pu32Cp,
                                 dm_out size_t *puStep)
{
  uint8 u8B0 = pu8[0];
  uint8 u8B1 = 0u;
  uint8 u8B2 = 0u;

  if (uRem < 3u)
  {
    return DM_FALSE;
  }
  u8B1 = pu8[1];
  u8B2 = pu8[2];
  if (DM_FALSE == dm__utf8_is_cont(u8B2))
  {
    return DM_FALSE;
  }
  if (0xE0u == u8B0)
  {
    if ((u8B1 < 0xA0u) || (u8B1 > 0xBFu))
    {
      return DM_FALSE;
    }
  }
  else if (0xEDu == u8B0)
  {
    if ((u8B1 < 0x80u) || (u8B1 > 0x9Fu))
    {
      return DM_FALSE;
    }
  }
  else if (DM_FALSE == dm__utf8_is_cont(u8B1))
  {
    return DM_FALSE;
  }

  if (NULL != pu32Cp)
  {
    *pu32Cp =
        (((uint32)u8B0 & 0x0Fu) << 12u) | (((uint32)u8B1 & 0x3Fu) << 6u) | ((uint32)u8B2 & 0x3Fu);
  }
  *puStep = 3u;
  return DM_TRUE;
}

static bool_t dm__utf8_decode_4b(dm_in const uint8 *pu8, dm_in size_t uRem, dm_out uint32 *pu32Cp,
                                 dm_out size_t *puStep)
{
  uint8 u8B0 = pu8[0];
  uint8 u8B1 = 0u;
  uint8 u8B2 = 0u;
  uint8 u8B3 = 0u;

  if (uRem < 4u)
  {
    return DM_FALSE;
  }
  u8B1 = pu8[1];
  u8B2 = pu8[2];
  u8B3 = pu8[3];
  if ((DM_FALSE == dm__utf8_is_cont(u8B2)) || (DM_FALSE == dm__utf8_is_cont(u8B3)))
  {
    return DM_FALSE;
  }
  if (0xF0u == u8B0)
  {
    if ((u8B1 < 0x90u) || (u8B1 > 0xBFu))
    {
      return DM_FALSE;
    }
  }
  else if (0xF4u == u8B0)
  {
    if ((u8B1 < 0x80u) || (u8B1 > 0x8Fu))
    {
      return DM_FALSE;
    }
  }
  else if (DM_FALSE == dm__utf8_is_cont(u8B1))
  {
    return DM_FALSE;
  }

  if (NULL != pu32Cp)
  {
    *pu32Cp = (((uint32)u8B0 & 0x07u) << 18u) | (((uint32)u8B1 & 0x3Fu) << 12u) |
              (((uint32)u8B2 & 0x3Fu) << 6u) | ((uint32)u8B3 & 0x3Fu);
  }
  *puStep = 4u;
  return DM_TRUE;
}

static bool_t dm__utf8_decode_step(dm_in const uint8 *pu8, dm_in size_t uRem, dm_out uint32 *pu32Cp,
                                   dm_out size_t *puStep)
{
  uint8 u8B0 = 0u;

  if (0u == uRem)
  {
    return DM_FALSE;
  }
  u8B0 = pu8[0];
  if (u8B0 <= 0x7Fu)
  {
    if (NULL != pu32Cp)
    {
      *pu32Cp = (uint32)u8B0;
    }
    *puStep = 1u;
    return DM_TRUE;
  }
  if ((u8B0 >= 0xC2u) && (u8B0 <= 0xDFu))
  {
    if ((uRem < 2u) || (DM_FALSE == dm__utf8_is_cont(pu8[1])))
    {
      return DM_FALSE;
    }
    if (NULL != pu32Cp)
    {
      *pu32Cp = (((uint32)u8B0 & 0x1Fu) << 6u) | ((uint32)pu8[1] & 0x3Fu);
    }
    *puStep = 2u;
    return DM_TRUE;
  }
  if ((u8B0 >= 0xE0u) && (u8B0 <= 0xEFu))
  {
    return dm__utf8_decode_3b(pu8, uRem, pu32Cp, puStep);
  }
  if ((u8B0 >= 0xF0u) && (u8B0 <= 0xF4u))
  {
    return dm__utf8_decode_4b(pu8, uRem, pu32Cp, puStep);
  }
  return DM_FALSE;
}

/* 按 Unicode §3.9 D93b 计算当前非法起始位置的最大非法子序列长度（范围 1..3，恒 >= 1） */
static size_t dm__utf8_maximal_subpart(dm_in const uint8 *pu8, dm_in size_t uRem)
{
  uint8 u8B0 = pu8[0];
  uint8 u8B1 = (uRem >= 2u) ? pu8[1] : 0u;
  bool_t bSecondOk = DM_FALSE;

  if ((u8B0 >= 0xE0u) && (u8B0 <= 0xEFu) && (uRem >= 2u))
  {
    if (0xE0u == u8B0)
    {
      bSecondOk = ((u8B1 >= 0xA0u) && (u8B1 <= 0xBFu)) ? DM_TRUE : DM_FALSE;
    }
    else if (0xEDu == u8B0)
    {
      bSecondOk = ((u8B1 >= 0x80u) && (u8B1 <= 0x9Fu)) ? DM_TRUE : DM_FALSE;
    }
    else
    {
      bSecondOk = dm__utf8_is_cont(u8B1);
    }
    return (DM_TRUE == bSecondOk) ? 2u : 1u;
  }

  if ((u8B0 >= 0xF0u) && (u8B0 <= 0xF4u) && (uRem >= 2u))
  {
    if (0xF0u == u8B0)
    {
      bSecondOk = ((u8B1 >= 0x90u) && (u8B1 <= 0xBFu)) ? DM_TRUE : DM_FALSE;
    }
    else if (0xF4u == u8B0)
    {
      bSecondOk = ((u8B1 >= 0x80u) && (u8B1 <= 0x8Fu)) ? DM_TRUE : DM_FALSE;
    }
    else
    {
      bSecondOk = dm__utf8_is_cont(u8B1);
    }
    if (DM_FALSE == bSecondOk)
    {
      return 1u;
    }
    if ((uRem >= 3u) && (DM_TRUE == dm__utf8_is_cont(pu8[2])))
    {
      return 3u;
    }
    return 2u;
  }

  return 1u;
}

bool_t dm_utf8_is_valid(dm_in const char *pcStr, dm_in size_t uLen)
{
  const uint8 *pu8 = (const uint8 *)pcStr;
  size_t uPos = 0u;

  if (0u == uLen)
  {
    return DM_TRUE;
  }
  if (NULL == pcStr)
  {
    return DM_FALSE;
  }
  while (uPos < uLen)
  {
    size_t uStep = 0u;
    if (DM_FALSE == dm__utf8_decode_step(pu8 + uPos, uLen - uPos, NULL, &uStep))
    {
      return DM_FALSE;
    }
    uPos += uStep;
  }
  return DM_TRUE;
}

int dm_utf8_decode_one(dm_in const char *pcStr, dm_in size_t uLen, dm_out uint32 *pu32Cp,
                       dm_out size_t *puStep)
{
  if ((NULL == pcStr) || (0u == uLen) || (NULL == puStep))
  {
    return DM_INVALID;
  }
  if (DM_FALSE == dm__utf8_decode_step((const uint8 *)pcStr, uLen, pu32Cp, puStep))
  {
    return DM_INVALID;
  }
  return DM_OK;
}

int dm_utf8_count_codepoints(dm_in const char *pcStr, dm_in size_t uLen, dm_out size_t *puCount)
{
  const uint8 *pu8 = (const uint8 *)pcStr;
  size_t uPos = 0u;
  size_t uCount = 0u;

  if ((NULL == pcStr) && (uLen > 0u))
  {
    return DM_INVALID;
  }
  while (uPos < uLen)
  {
    size_t uStep = 0u;
    if (DM_FALSE == dm__utf8_decode_step(pu8 + uPos, uLen - uPos, NULL, &uStep))
    {
      return DM_INVALID;
    }
    uPos += uStep;
    uCount++;
  }
  if (NULL != puCount)
  {
    *puCount = uCount;
  }
  return DM_OK;
}

size_t dm_utf8_safe_len(dm_in const char *pcStr, dm_in size_t uLen, dm_in size_t uMaxBytes)
{
  const uint8 *pu8 = (const uint8 *)pcStr;
  size_t uLim = 0u;
  size_t uStart = 0u;
  size_t uBack = 0u;
  size_t uStep = 0u;

  if ((NULL == pcStr) || (0u == uLen) || (0u == uMaxBytes))
  {
    return 0u;
  }
  uLim = (uLen < uMaxBytes) ? uLen : uMaxBytes;
  uStart = uLim - 1u;

  while ((uStart > 0u) && (uBack < 3u) && (DM_TRUE == dm__utf8_is_cont(pu8[uStart])))
  {
    uStart--;
    uBack++;
  }
  if (DM_TRUE == dm__utf8_decode_step(pu8 + uStart, uLim - uStart, NULL, &uStep))
  {
    return uStart + uStep;
  }
  return uStart;
}

int dm_utf8_prefix_copy(dm_in const char *pcSrc, dm_in size_t uSrcLen, dm_in size_t uMaxCodepoints,
                        dm_out char *pcDst, dm_in size_t uDstCap)
{
  const uint8 *pu8 = (const uint8 *)pcSrc;
  size_t uSrcPos = 0u;
  size_t uDstPos = 0u;
  size_t uCpCount = 0u;

  if ((NULL == pcDst) || (0u == uDstCap) || ((NULL == pcSrc) && (uSrcLen > 0u)))
  {
    return DM_INVALID;
  }
  while ((uSrcPos < uSrcLen) && (uCpCount < uMaxCodepoints))
  {
    size_t uStep = 0u;
    if (DM_FALSE == dm__utf8_decode_step(pu8 + uSrcPos, uSrcLen - uSrcPos, NULL, &uStep))
    {
      break;
    }
    if (uStep > (uDstCap - 1u - uDstPos))
    {
      break;
    }
    memcpy(pcDst + uDstPos, pu8 + uSrcPos, uStep);
    uDstPos += uStep;
    uSrcPos += uStep;
    uCpCount++;
  }
  pcDst[uDstPos] = '\0';
  return DM_OK;
}

int dm_utf8_sanitize(dm_in const char *pcSrc, dm_in size_t uSrcLen, dm_out char *pcDst,
                     dm_in size_t uDstCap, dm_out size_t *puOutLen)
{
  static const uint8 s_au8Repl[3] = {0xEFu, 0xBFu, 0xBDu};
  const uint8 *pu8 = (const uint8 *)pcSrc;
  size_t uSrcPos = 0u;
  size_t uDstPos = 0u;
  size_t uNeed = 0u;
  bool_t bTruncated = DM_FALSE;

  if ((NULL == pcSrc) && (uSrcLen > 0u))
  {
    return DM_INVALID;
  }
  if ((NULL == pcDst) && ((0u != uDstCap) || (NULL == puOutLen)))
  {
    return DM_INVALID;
  }

  while (uSrcPos < uSrcLen)
  {
    size_t uStep = 0u;
    const uint8 *pu8Emit = NULL;
    size_t uEmitLen = 0u;

    if (DM_TRUE == dm__utf8_decode_step(pu8 + uSrcPos, uSrcLen - uSrcPos, NULL, &uStep))
    {
      pu8Emit = pu8 + uSrcPos;
      uEmitLen = uStep;
      uSrcPos += uStep;
    }
    else
    {
      size_t uBadLen = dm__utf8_maximal_subpart(pu8 + uSrcPos, uSrcLen - uSrcPos);
      pu8Emit = s_au8Repl;
      uEmitLen = 3u;
      uSrcPos += uBadLen;
    }

    if (uNeed > (SIZE_MAX - uEmitLen))
    {
      if ((NULL != pcDst) && (uDstCap > 0u))
      {
        pcDst[uDstPos] = '\0';
      }
      return DM_OVERFLOW;
    }
    uNeed += uEmitLen;

    if ((NULL != pcDst) && (uDstCap > 0u) && (DM_FALSE == bTruncated))
    {
      if (uEmitLen <= (uDstCap - 1u - uDstPos))
      {
        memcpy(pcDst + uDstPos, pu8Emit, uEmitLen);
        uDstPos += uEmitLen;
      }
      else
      {
        bTruncated = DM_TRUE;
      }
    }
  }

  if (NULL != puOutLen)
  {
    *puOutLen = uNeed;
  }
  if (NULL == pcDst)
  {
    return DM_OK;
  }
  if (0u == uDstCap)
  {
    return DM_OVERFLOW;
  }
  pcDst[uDstPos] = '\0';
  return ((DM_TRUE == bTruncated) || (uNeed >= uDstCap)) ? DM_OVERFLOW : DM_OK;
}
