/**
 ******************************************************************************
 * @file    bf_biz_voice_fmt.c
 * @brief   BF-500 确定性口语分点换行规整状态机（移植自一苇 yw_voice_pipe_format_list_newlines）。
 *          识别「第一..十[个/点/步/条/项/种]+分隔符」「首先/其次/最后+分隔符」「1./2.」，
 *          严格拒绝「第一名」「第二天」等非分点语境与 1.8 小数误判。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.voice.fmt"

#include "bf_biz_voice_asr.h"

#include <dm.h>
#include <string.h>

static int voice_fmt__utf8_eq3(dm_in const char *pcS, dm_in uint8 u8A, dm_in uint8 u8B,
                               dm_in uint8 u8C)
{
  return (((uint8)pcS[0] == u8A) && ((uint8)pcS[1] == u8B) && ((uint8)pcS[2] == u8C)) ? 1 : 0;
}

static int voice_fmt__is_list_sep(dm_in const char *pcP)
{
  char cCh = pcP[0];

  if (('\0' == cCh) || (',' == cCh) || (':' == cCh) || ('.' == cCh) || (' ' == cCh) ||
      ('\t' == cCh) || ('\r' == cCh) || ('\n' == cCh))
  {
    return 1;
  }
  if ((0 != pcP[0]) && (0 != pcP[1]) && (0 != pcP[2]))
  {
    /* ，(EF BC 8C) 、(E3 80 81) ：(EF BC 9A) 。(E3 80 82) ；(EF BC 9B) ！(EF BC 81) ？(EF BC 9F) */
    if ((0 != voice_fmt__utf8_eq3(pcP, 0xEFu, 0xBCu, 0x8Cu)) ||
        (0 != voice_fmt__utf8_eq3(pcP, 0xE3u, 0x80u, 0x81u)) ||
        (0 != voice_fmt__utf8_eq3(pcP, 0xEFu, 0xBCu, 0x9Au)) ||
        (0 != voice_fmt__utf8_eq3(pcP, 0xE3u, 0x80u, 0x82u)) ||
        (0 != voice_fmt__utf8_eq3(pcP, 0xEFu, 0xBCu, 0x9Bu)) ||
        (0 != voice_fmt__utf8_eq3(pcP, 0xEFu, 0xBCu, 0x81u)) ||
        (0 != voice_fmt__utf8_eq3(pcP, 0xEFu, 0xBCu, 0x9Fu)))
    {
      return 1;
    }
  }
  return 0;
}

static int voice_fmt__prev_is_boundary(dm_in const char *pcStart, dm_in size_t uPos)
{
  char cCh = '\0';

  if (0u == uPos)
  {
    return 1;
  }
  cCh = pcStart[uPos - 1u];
  if (('\n' == cCh) || ('\r' == cCh) || (' ' == cCh) || ('\t' == cCh) || ('.' == cCh) ||
      (',' == cCh) || (';' == cCh) || ('!' == cCh) || ('?' == cCh) || (':' == cCh))
  {
    return 1;
  }
  if (uPos >= 3u)
  {
    const char *pcPrev = pcStart + uPos - 3u;
    if ((0 != voice_fmt__utf8_eq3(pcPrev, 0xE3u, 0x80u, 0x82u)) ||
        (0 != voice_fmt__utf8_eq3(pcPrev, 0xEFu, 0xBCu, 0x81u)) ||
        (0 != voice_fmt__utf8_eq3(pcPrev, 0xEFu, 0xBCu, 0x9Fu)) ||
        (0 != voice_fmt__utf8_eq3(pcPrev, 0xEFu, 0xBCu, 0x9Bu)) ||
        (0 != voice_fmt__utf8_eq3(pcPrev, 0xEFu, 0xBCu, 0x8Cu)) ||
        (0 != voice_fmt__utf8_eq3(pcPrev, 0xEFu, 0xBCu, 0x9Au)))
    {
      return 1;
    }
  }
  return 0;
}

static uint8 voice_fmt__match_cn_digit(dm_in const char *pcP)
{
  static const uint8 s_au8Dig[10][3] = {
      {0xE4u, 0xB8u, 0x80u}, /* 一 */
      {0xE4u, 0xBAu, 0x8Cu}, /* 二 */
      {0xE4u, 0xB8u, 0x89u}, /* 三 */
      {0xE5u, 0x9Bu, 0x9Bu}, /* 四 */
      {0xE4u, 0xBAu, 0x94u}, /* 五 */
      {0xE5u, 0x85u, 0xADu}, /* 六 */
      {0xE4u, 0xB8u, 0x83u}, /* 七 */
      {0xE5u, 0x85u, 0xABu}, /* 八 */
      {0xE4u, 0xB9u, 0x9Du}, /* 九 */
      {0xE5u, 0x8Du, 0x81u}, /* 十 */
  };
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < 10u; u32I++)
  {
    if (0 != voice_fmt__utf8_eq3(pcP, s_au8Dig[u32I][0], s_au8Dig[u32I][1], s_au8Dig[u32I][2]))
    {
      return (uint8)(u32I + 1u);
    }
  }
  return 0u;
}

static int voice_fmt__is_cn_classifier(dm_in const char *pcP)
{
  /* 个(E4 B8 AA) 点(E7 82 B9) 步(E6 AD A5) 条(E6 9D A1) 项(E9 A1 B9) 种(E7 A7 8D) */
  if ((0 != voice_fmt__utf8_eq3(pcP, 0xE4u, 0xB8u, 0xAAu)) ||
      (0 != voice_fmt__utf8_eq3(pcP, 0xE7u, 0x82u, 0xB9u)) ||
      (0 != voice_fmt__utf8_eq3(pcP, 0xE6u, 0xADu, 0xA5u)) ||
      (0 != voice_fmt__utf8_eq3(pcP, 0xE6u, 0x9Du, 0xA1u)) ||
      (0 != voice_fmt__utf8_eq3(pcP, 0xE9u, 0xA1u, 0xB9u)) ||
      (0 != voice_fmt__utf8_eq3(pcP, 0xE7u, 0xA7u, 0x8Du)))
  {
    return 1;
  }
  return 0;
}

static uint8 voice_fmt__match_cn_ordinal(dm_in const char *pcP, dm_in size_t uRem,
                                         dm_out size_t *puAdvOut)
{
  uint8 u8Ord = 0u;
  size_t uAdv = 6u;

  if ((uRem < 6u) || (0 == voice_fmt__utf8_eq3(pcP, 0xE7u, 0xACu, 0xACu)))
  {
    return 0u;
  }
  u8Ord = voice_fmt__match_cn_digit(pcP + 3u);
  if (0u == u8Ord)
  {
    return 0u;
  }
  if (((uRem - uAdv) >= 3u) && (0 != voice_fmt__is_cn_classifier(pcP + uAdv)))
  {
    uAdv += 3u;
  }
  if (0 != voice_fmt__is_list_sep(pcP + uAdv))
  {
    *puAdvOut = uAdv;
    return u8Ord;
  }
  return 0u;
}

static uint8 voice_fmt__match_discourse(dm_in const char *pcP, dm_in size_t uRem,
                                        dm_out size_t *puAdvOut)
{
  uint8 u8Disc = 0u;

  if (uRem < 6u)
  {
    return 0u;
  }
  if ((0 != voice_fmt__utf8_eq3(pcP, 0xE9u, 0xA6u, 0x96u)) &&
      (0 != voice_fmt__utf8_eq3(pcP + 3u, 0xE5u, 0x85u, 0x88u)))
  {
    u8Disc = 1u; /* 首先 */
  }
  else if ((0 != voice_fmt__utf8_eq3(pcP, 0xE5u, 0x85u, 0xB6u)) &&
           (0 != voice_fmt__utf8_eq3(pcP + 3u, 0xE6u, 0xACu, 0xA1u)))
  {
    u8Disc = 2u; /* 其次 */
  }
  else if ((0 != voice_fmt__utf8_eq3(pcP, 0xE6u, 0x9Cu, 0x80u)) &&
           (0 != voice_fmt__utf8_eq3(pcP + 3u, 0xE5u, 0x90u, 0x8Eu)))
  {
    u8Disc = 3u; /* 最后 */
  }
  if ((u8Disc > 0u) && (0 != voice_fmt__is_list_sep(pcP + 6u)))
  {
    *puAdvOut = 6u;
    return u8Disc;
  }
  return 0u;
}

static uint8 voice_fmt__match_arabic(dm_in const char *pcStart, dm_in size_t uPos,
                                     dm_in size_t uLen, dm_out size_t *puAdvOut)
{
  const char *pcP = pcStart + uPos;
  size_t uRem = uLen - uPos;
  size_t uNumLen = 1u;
  uint8 u8Num = 0u;

  if ((uRem < 2u) || (pcP[0] < '1') || (pcP[0] > '9'))
  {
    return 0u;
  }
  u8Num = (uint8)(pcP[0] - '0');
  if (('1' == pcP[0]) && ('0' == pcP[1]) && (uRem >= 3u))
  {
    uNumLen = 2u;
    u8Num = 10u;
  }
  if (('.' == pcP[uNumLen]) &&
      (((uPos + uNumLen + 1u) >= uLen) || (pcP[uNumLen + 1u] < '0') || (pcP[uNumLen + 1u] > '9')))
  {
    *puAdvOut = uNumLen + 1u;
    return u8Num;
  }
  if (')' == pcP[uNumLen])
  {
    *puAdvOut = uNumLen + 1u;
    return u8Num;
  }
  if (((uRem - uNumLen) >= 3u) && ((0 != voice_fmt__utf8_eq3(pcP + uNumLen, 0xE3u, 0x80u, 0x81u)) ||
                                   (0 != voice_fmt__utf8_eq3(pcP + uNumLen, 0xEFu, 0xBCu, 0x89u))))
  {
    *puAdvOut = uNumLen + 3u;
    return u8Num;
  }
  return 0u;
}

static uint8 voice_fmt__match_list_marker(dm_in const char *pcStart, dm_in size_t uPos,
                                          dm_in size_t uLen, dm_out size_t *puAdvOut)
{
  const char *pcP = pcStart + uPos;
  size_t uRem = uLen - uPos;
  uint8 u8Ord = 0u;

  *puAdvOut = 0u;
  if (0 == voice_fmt__prev_is_boundary(pcStart, uPos))
  {
    return 0u;
  }
  u8Ord = voice_fmt__match_cn_ordinal(pcP, uRem, puAdvOut);
  if (u8Ord > 0u)
  {
    return u8Ord;
  }
  u8Ord = voice_fmt__match_discourse(pcP, uRem, puAdvOut);
  if (u8Ord > 0u)
  {
    return u8Ord;
  }
  return voice_fmt__match_arabic(pcStart, uPos, uLen, puAdvOut);
}

int bf_voice_format_list_newlines(dm_in const char *pcIn, dm_io bool_t *pbInList,
                                  dm_io uint8 *pu8LastOrd, dm_out char *pcOut, dm_in size_t uCap)
{
  bool_t bLocalInList = DM_FALSE;
  uint8 u8LocalOrd = 0u;
  size_t uInLen = 0u;
  size_t uPos = 0u;
  size_t uOut = 0u;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return DM_INVALID;
  }
  pcOut[0] = '\0';
  if ((NULL == pcIn) || ('\0' == pcIn[0]))
  {
    return DM_SUCCESS;
  }
  if (NULL == pbInList)
  {
    pbInList = &bLocalInList;
  }
  if (NULL == pu8LastOrd)
  {
    pu8LastOrd = &u8LocalOrd;
  }

  uInLen = strlen(pcIn);
  while ((uPos < uInLen) && ((uOut + 1u) < uCap))
  {
    size_t uAdv = 0u;
    uint8 u8Ord = voice_fmt__match_list_marker(pcIn, uPos, uInLen, &uAdv);
    if ((u8Ord > 0u) && (uAdv > 0u))
    {
      bool_t bNeedNl = DM_FALSE;
      if (1u == u8Ord)
      {
        *pbInList = DM_TRUE;
        *pu8LastOrd = 1u;
      }
      else if (DM_TRUE == *pbInList)
      {
        bNeedNl = ((0u == uOut) || ('\n' != pcOut[uOut - 1u])) ? DM_TRUE : DM_FALSE;
        *pu8LastOrd = u8Ord;
      }
      if ((DM_TRUE == bNeedNl) && ((uOut + 1u) < uCap))
      {
        if ((uOut > 0u) && (' ' == pcOut[uOut - 1u]))
        {
          uOut--;
        }
        pcOut[uOut++] = '\n';
      }
      if ((uOut + uAdv) >= uCap)
      {
        uAdv = (uCap - 1u) - uOut;
      }
      memcpy(pcOut + uOut, pcIn + uPos, uAdv);
      uOut += uAdv;
      uPos += uAdv;
      continue;
    }
    pcOut[uOut++] = pcIn[uPos++];
  }
  pcOut[uOut] = '\0';
  return DM_SUCCESS;
}
