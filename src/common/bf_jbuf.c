/**
 ******************************************************************************
 * @file    bf_jbuf.c
 * @brief   BotFlow L1 动态 JSON 缓冲只读转义表定义与头自包含编译校验（BF-319）。
 ******************************************************************************
 */

#include "common/bf_common_util.h"
#include "common/bf_jbuf.h"

const char g_acBfJbufHexLower[16] = {'0', '1', '2', '3', '4', '5', '6', '7',
                                     '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};

static int bf_jbuf__append_ascii_esc(dm_io bf_jbuf_st *pstB, dm_in unsigned char u8Ch)
{
  if ('"' == u8Ch)
  {
    return bf_jbuf_append_n(pstB, "\\\"", 2u);
  }
  if ('\\' == u8Ch)
  {
    return bf_jbuf_append_n(pstB, "\\\\", 2u);
  }
  if ('\b' == u8Ch)
  {
    return bf_jbuf_append_n(pstB, "\\b", 2u);
  }
  if ('\f' == u8Ch)
  {
    return bf_jbuf_append_n(pstB, "\\f", 2u);
  }
  if ('\n' == u8Ch)
  {
    return bf_jbuf_append_n(pstB, "\\n", 2u);
  }
  if ('\r' == u8Ch)
  {
    return bf_jbuf_append_n(pstB, "\\r", 2u);
  }
  if ('\t' == u8Ch)
  {
    return bf_jbuf_append_n(pstB, "\\t", 2u);
  }
  if (u8Ch < 0x20u)
  {
    char acEsc[6];
    acEsc[0] = '\\';
    acEsc[1] = 'u';
    acEsc[2] = '0';
    acEsc[3] = '0';
    acEsc[4] = g_acBfJbufHexLower[(u8Ch >> 4u) & 0x0Fu];
    acEsc[5] = g_acBfJbufHexLower[u8Ch & 0x0Fu];
    return bf_jbuf_append_n(pstB, acEsc, 6u);
  }
  return bf_jbuf_append_c(pstB, (char)u8Ch);
}

int bf_jbuf_append_json_escaped(dm_io bf_jbuf_st *pstB, dm_in const char *pcStr)
{
  const unsigned char *pu = NULL;
  size_t uLen = 0u;
  size_t uPos = 0u;
  size_t uRunStart = 0u;
  int iRc = DM_OK;

  if (NULL == pstB)
  {
    return DM_INVALID;
  }
  if (NULL == pcStr)
  {
    pcStr = "";
  }
  uLen = strlen(pcStr);
  if (0u == uLen)
  {
    if (NULL == pstB->pcBuf)
    {
      return bf_jbuf_reserve(pstB, 0u);
    }
    return (DM_TRUE == pstB->bOom) ? DM_ALLOC : DM_OK;
  }
  pu = (const unsigned char *)pcStr;
  while ((DM_OK == iRc) && (uPos < uLen))
  {
    unsigned char u8Ch = pu[uPos];
    if (u8Ch < 0x80u)
    {
      if ((u8Ch < 0x20u) || ('"' == u8Ch) || ('\\' == u8Ch))
      {
        if (uPos > uRunStart)
        {
          iRc = bf_jbuf_append_n(pstB, pcStr + uRunStart, uPos - uRunStart);
        }
        if (DM_OK == iRc)
        {
          iRc = bf_jbuf__append_ascii_esc(pstB, u8Ch);
        }
        uPos++;
        uRunStart = uPos;
      }
      else
      {
        uPos++;
      }
      continue;
    }
    {
      size_t uSeq = bf_utf8_valid_seq_len_n(pu + uPos, uLen - uPos);
      if (uSeq > 0u)
      {
        uPos += uSeq;
        continue;
      }
      if (uPos > uRunStart)
      {
        iRc = bf_jbuf_append_n(pstB, pcStr + uRunStart, uPos - uRunStart);
      }
      if (DM_OK == iRc)
      {
        iRc = bf_jbuf_append_n(pstB, "\xEF\xBF\xBD", 3u);
      }
      uPos++;
      uRunStart = uPos;
    }
  }
  if ((DM_OK == iRc) && (uPos > uRunStart))
  {
    iRc = bf_jbuf_append_n(pstB, pcStr + uRunStart, uPos - uRunStart);
  }
  return iRc;
}

int bf_utf8_sanitize_copy_if_needed(dm_in const char *pcData, dm_in size_t uLen,
                                    dm_out char **ppcCleanOut, dm_out size_t *puCleanLenOut)
{
  const unsigned char *pu = NULL;
  size_t uPos = 0u;
  size_t uFirstBad = 0u;
  size_t uOutLen = 0u;
  size_t uDst = 0u;
  char *pcOut = NULL;

  if ((NULL == ppcCleanOut) || (NULL == puCleanLenOut))
  {
    return DM_INVALID;
  }
  *ppcCleanOut = NULL;
  *puCleanLenOut = 0u;
  if ((NULL == pcData) || (0u == uLen))
  {
    return DM_OK;
  }
  pu = (const unsigned char *)pcData;
  while (uPos < uLen)
  {
    size_t uSeq = bf_utf8_valid_seq_len_n(pu + uPos, uLen - uPos);
    if (0u == uSeq)
    {
      break;
    }
    uPos += uSeq;
  }
  if (uPos >= uLen)
  {
    return DM_OK;
  }

  uFirstBad = uPos;
  uOutLen = uFirstBad;
  while (uPos < uLen)
  {
    size_t uSeq = bf_utf8_valid_seq_len_n(pu + uPos, uLen - uPos);
    size_t uAdd = (uSeq > 0u) ? uSeq : 3u;
    if (uOutLen > (SIZE_MAX - 1u - uAdd))
    {
      return DM_OVERFLOW;
    }
    uOutLen += uAdd;
    uPos += (uSeq > 0u) ? uSeq : 1u;
  }
  pcOut = (char *)dm_malloc_tag(uOutLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcOut)
  {
    return DM_ALLOC;
  }
  if (uFirstBad > 0u)
  {
    memcpy(pcOut, pcData, uFirstBad);
  }
  uDst = uFirstBad;
  uPos = uFirstBad;
  while (uPos < uLen)
  {
    size_t uSeq = bf_utf8_valid_seq_len_n(pu + uPos, uLen - uPos);
    if (uSeq > 0u)
    {
      memcpy(pcOut + uDst, pcData + uPos, uSeq);
      uDst += uSeq;
      uPos += uSeq;
    }
    else
    {
      memcpy(pcOut + uDst, "\xEF\xBF\xBD", 3u);
      uDst += 3u;
      uPos += 1u;
    }
  }
  pcOut[uDst] = '\0';
  *ppcCleanOut = pcOut;
  *puCleanLenOut = uDst;
  return DM_OK;
}
