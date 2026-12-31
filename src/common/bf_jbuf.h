/**
 ******************************************************************************
 * @file    bf_jbuf.h
 * @brief   BotFlow L1 统一动态 JSON/字符串缓冲（BF-319）：
 *          - 全部内存走 DM SLUB 标签分配器（dm_malloc_tag/dm_realloc_tag/dm_free_tag）；
 *          - 支持自定义 mem tag、最大容量上限保护、溢出保护与 RFC 8259 JSON 字符串转义；
 *          - 严守 0 裸 malloc/free、0 OS 宏、0 %zu（Win UCRT64 -Werror 兼容）。
 ******************************************************************************
 */
#ifndef BF_JBUF_H
#define BF_JBUF_H

#include <dm/errno.h>
#include <dm/mem.h>
#include <dm/type.h>
#include <dm/utf8.h>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_JBUF_INIT_MIN_CAP 64u
#define BF_JBUF_DEFAULT_MAX_CAP (64u * 1024u * 1024u)

extern const char g_acBfJbufHexLower[16];

typedef struct bf_jbuf
{
  char *pcBuf;
  size_t uLen;
  size_t uCap;
  size_t uMaxCap; /* 0 表示使用默认上限 BF_JBUF_DEFAULT_MAX_CAP */
  int iMemTag;    /* <=0 表示使用默认 DM_MEM_TAG_SCENARIO */
  bool_t bOom;
} bf_jbuf_st;

static inline int bf_jbuf_reserve(dm_io bf_jbuf_st *pstB, dm_in size_t uExtra)
{
  size_t uMaxCap = 0u;
  size_t uNeed = 0u;
  size_t uNewCap = 0u;
  char *pcNew = NULL;
  int iTag = 0;

  if (NULL == pstB)
  {
    return DM_INVALID;
  }
  if (DM_TRUE == pstB->bOom)
  {
    return DM_ALLOC;
  }
  uMaxCap = (pstB->uMaxCap > 0u) ? pstB->uMaxCap : BF_JBUF_DEFAULT_MAX_CAP;
  if ((uExtra > (SIZE_MAX - 1u)) || (pstB->uLen > (SIZE_MAX - 1u - uExtra)))
  {
    pstB->bOom = DM_TRUE;
    return DM_OVERFLOW;
  }
  uNeed = pstB->uLen + uExtra + 1u;
  if (uNeed > uMaxCap)
  {
    pstB->bOom = DM_TRUE;
    return DM_OVERFLOW;
  }
  if (uNeed <= pstB->uCap)
  {
    return DM_OK;
  }
  uNewCap = (pstB->uCap > 0u) ? pstB->uCap : BF_JBUF_INIT_MIN_CAP;
  while (uNewCap < uNeed)
  {
    if (uNewCap > (uMaxCap / 2u))
    {
      uNewCap = uNeed;
      break;
    }
    uNewCap *= 2u;
  }
  iTag = (pstB->iMemTag > 0) ? pstB->iMemTag : DM_MEM_TAG_SCENARIO;
  if (NULL == pstB->pcBuf)
  {
    pcNew = (char *)dm_malloc_tag(uNewCap, iTag);
  }
  else
  {
    pcNew = (char *)dm_realloc_tag(pstB->pcBuf, uNewCap);
  }
  if (NULL == pcNew)
  {
    pstB->bOom = DM_TRUE;
    return DM_ALLOC;
  }
  pstB->pcBuf = pcNew;
  pstB->uCap = uNewCap;
  pstB->pcBuf[pstB->uLen] = '\0';
  return DM_OK;
}

static inline int bf_jbuf_init(dm_out bf_jbuf_st *pstB, dm_in size_t uInitCap, dm_in int iMemTag)
{
  if (NULL == pstB)
  {
    return DM_INVALID;
  }
  memset(pstB, 0, sizeof(*pstB));
  pstB->iMemTag = (iMemTag > 0) ? iMemTag : DM_MEM_TAG_SCENARIO;
  if (uInitCap > 0u)
  {
    return bf_jbuf_reserve(pstB, uInitCap - 1u);
  }
  return DM_OK;
}

static inline void bf_jbuf_fini(dm_io bf_jbuf_st *pstB)
{
  if (NULL == pstB)
  {
    return;
  }
  if (NULL != pstB->pcBuf)
  {
    dm_free_tag(pstB->pcBuf);
  }
  memset(pstB, 0, sizeof(*pstB));
}

static inline int bf_jbuf_append_n(dm_io bf_jbuf_st *pstB, dm_in const char *pcData,
                                   dm_in size_t uLen)
{
  int iRc = DM_OK;

  if (NULL == pstB)
  {
    return DM_INVALID;
  }
  if ((0u == uLen) || (NULL == pcData))
  {
    return (DM_TRUE == pstB->bOom) ? DM_ALLOC : DM_OK;
  }
  iRc = bf_jbuf_reserve(pstB, uLen);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  memcpy(pstB->pcBuf + pstB->uLen, pcData, uLen);
  pstB->uLen += uLen;
  pstB->pcBuf[pstB->uLen] = '\0';
  return DM_OK;
}

static inline int bf_jbuf_append_s(dm_io bf_jbuf_st *pstB, dm_in const char *pcStr)
{
  if (NULL == pcStr)
  {
    return (NULL == pstB) ? DM_INVALID : ((DM_TRUE == pstB->bOom) ? DM_ALLOC : DM_OK);
  }
  return bf_jbuf_append_n(pstB, pcStr, strlen(pcStr));
}

static inline int bf_jbuf_append_c(dm_io bf_jbuf_st *pstB, dm_in char cCh)
{
  return bf_jbuf_append_n(pstB, &cCh, 1u);
}

static inline int bf_jbuf_append_i64(dm_io bf_jbuf_st *pstB, dm_in int64 i64Val)
{
  char acNum[32];
  int iN = snprintf(acNum, sizeof(acNum), "%lld", (long long)i64Val);

  if ((iN < 0) || ((size_t)iN >= sizeof(acNum)))
  {
    return DM_OVERFLOW;
  }
  return bf_jbuf_append_n(pstB, acNum, (size_t)iN);
}

static inline int bf_jbuf_append_u64(dm_io bf_jbuf_st *pstB, dm_in uint64 u64Val)
{
  char acNum[32];
  int iN = snprintf(acNum, sizeof(acNum), "%llu", (unsigned long long)u64Val);

  if ((iN < 0) || ((size_t)iN >= sizeof(acNum)))
  {
    return DM_OVERFLOW;
  }
  return bf_jbuf_append_n(pstB, acNum, (size_t)iN);
}

static inline size_t bf_utf8_valid_seq_len_n(dm_in const unsigned char *pu, dm_in size_t uRem)
{
  size_t uStep = 0u;

  if ((NULL == pu) || (0u == uRem))
  {
    return 0u;
  }
  return (DM_OK == dm_utf8_decode_one((const char *)pu, uRem, NULL, &uStep)) ? uStep : 0u;
}

int bf_jbuf_append_json_escaped(dm_io bf_jbuf_st *pstB, dm_in const char *pcStr);
int bf_utf8_sanitize_copy_if_needed(dm_in const char *pcData, dm_in size_t uLen,
                                    dm_out char **ppcCleanOut, dm_out size_t *puCleanLenOut);

static inline int bf_jbuf_append_json_str(dm_io bf_jbuf_st *pstB, dm_in const char *pcStr)
{
  int iRc = bf_jbuf_append_c(pstB, '"');

  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_json_escaped(pstB, pcStr);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_c(pstB, '"');
  }
  return iRc;
}

static inline size_t bf_json_scan_skip_ws(dm_in const char *pcS, dm_in size_t uLen,
                                          dm_in size_t uPos)
{
  while ((uPos < uLen) &&
         ((' ' == pcS[uPos]) || ('\t' == pcS[uPos]) || ('\r' == pcS[uPos]) || ('\n' == pcS[uPos])))
  {
    uPos++;
  }
  return uPos;
}

static inline bool_t bf_json_scan_str(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uStart,
                                      dm_out size_t *puEnd)
{
  size_t uP = uStart + 1u;

  if ((NULL == pcS) || (NULL == puEnd) || (uStart >= uLen) || ('"' != pcS[uStart]))
  {
    return DM_FALSE;
  }
  while (uP < uLen)
  {
    if ('\\' == pcS[uP])
    {
      uP += 2u;
      continue;
    }
    if ('"' == pcS[uP])
    {
      *puEnd = uP + 1u;
      return DM_TRUE;
    }
    uP++;
  }
  return DM_FALSE;
}

#ifdef __cplusplus
}
#endif

#endif /* BF_JBUF_H */
