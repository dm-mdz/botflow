/**
 ******************************************************************************
 * @file    bf_common_util.h
 * @brief   BotFlow L1 公共基础内联工具（BF-319）：
 *          - NUL 安全字符串拷贝 bf_str_copy（重叠安全、防 NULL/零容量越界）；
 *          - 跨平台 UTC 毫秒时钟 bf_now_utc_ms 与单调毫秒时钟 bf_now_mono_ms（0 OS 宏）。
 ******************************************************************************
 */
#ifndef BF_COMMON_UTIL_H
#define BF_COMMON_UTIL_H

#include <dm.h>
#include <dm/adapter.h>
#include <dm/type.h>
#include <dm/utf8.h>

#include <stddef.h>
#include <string.h>
#include <time.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_IMPORT_FILE_MAX_BYTES (256u * 1024u * 1024u)

static inline void bf_str_copy(dm_out char *pcDst, dm_in size_t uDstCap, dm_in const char *pcSrc)
{
  size_t uLen = 0u;

  if ((NULL == pcDst) || (0u == uDstCap))
  {
    return;
  }
  if (NULL == pcSrc)
  {
    pcDst[0] = '\0';
    return;
  }
  uLen = strlen(pcSrc);
  if (uLen >= uDstCap)
  {
    uLen = uDstCap - 1u;
  }
  if (uLen > 0u)
  {
    memmove(pcDst, pcSrc, uLen);
  }
  pcDst[uLen] = '\0';
}

static inline int64 bf_now_utc_ms(void)
{
  dm_timeval64_st stTv;

  memset(&stTv, 0, sizeof(stTv));
  if (0 == dm_gettimeofday(&stTv))
  {
    return (int64)stTv.tv_sec * 1000LL + (int64)(stTv.tv_usec / 1000);
  }
  return (int64)(dm_hrtime() / 1000000ULL);
}

static inline int64 bf_now_mono_ms(void)
{
  return (int64)(dm_hrtime() / 1000000ULL);
}

static inline char bf_ascii_lower(dm_in char cCh)
{
  if ((cCh >= 'A') && (cCh <= 'Z'))
  {
    return (char)(cCh + ('a' - 'A'));
  }
  return cCh;
}

static inline bool_t bf_mem_contains_ci(dm_in const char *pcHay, dm_in size_t uHayLen,
                                        dm_in const char *pcNeedle)
{
  size_t uNLen = 0u;
  size_t uI = 0u;

  if ((NULL == pcHay) || (NULL == pcNeedle))
  {
    return DM_FALSE;
  }
  uNLen = strlen(pcNeedle);
  if ((0u == uNLen) || (uHayLen < uNLen))
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI <= (uHayLen - uNLen); uI++)
  {
    size_t uJ = 0u;
    while ((uJ < uNLen) && (bf_ascii_lower(pcHay[uI + uJ]) == bf_ascii_lower(pcNeedle[uJ])))
    {
      uJ++;
    }
    if (uJ == uNLen)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static inline const char *bf_find_ci(dm_in const char *pcHay, dm_in const char *pcNeedle)
{
  size_t uHLen = 0u;
  size_t uNLen = 0u;
  size_t uI = 0u;

  if ((NULL == pcHay) || (NULL == pcNeedle))
  {
    return NULL;
  }
  uNLen = strlen(pcNeedle);
  uHLen = strlen(pcHay);
  if ((0u == uNLen) || (uHLen < uNLen))
  {
    return NULL;
  }
  for (uI = 0u; uI <= (uHLen - uNLen); uI++)
  {
    size_t uJ = 0u;
    while ((uJ < uNLen) && (bf_ascii_lower(pcHay[uI + uJ]) == bf_ascii_lower(pcNeedle[uJ])))
    {
      uJ++;
    }
    if (uJ == uNLen)
    {
      return pcHay + uI;
    }
  }
  return NULL;
}

static inline bool_t bf_contains_ci(dm_in const char *pcHay, dm_in const char *pcNeedle)
{
  return (NULL != bf_find_ci(pcHay, pcNeedle)) ? DM_TRUE : DM_FALSE;
}

static inline size_t bf_utf8_slice_len(dm_in const char *pcStr, dm_in size_t uTotalLen,
                                       dm_in size_t uMaxBytes)
{
  size_t uSafe = 0u;

  if ((NULL == pcStr) || (0u == uTotalLen) || (0u == uMaxBytes))
  {
    return 0u;
  }
  if (uTotalLen <= uMaxBytes)
  {
    return uTotalLen;
  }
  uSafe = dm_utf8_safe_len(pcStr, uTotalLen, uMaxBytes);
  return (uSafe > 0u) ? uSafe : uMaxBytes;
}

static inline bool_t bf_env_get(dm_in const char *pcName, dm_out char *pcBuf, dm_in size_t uCap)
{
  size_t uSz = uCap;

  if ((NULL == pcName) || ('\0' == pcName[0]) || (NULL == pcBuf) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcBuf[0] = '\0';
  if ((DM_OK == dm_os_getenv(pcName, pcBuf, &uSz)) && ('\0' != pcBuf[0]))
  {
    return DM_TRUE;
  }
  pcBuf[0] = '\0';
  return DM_FALSE;
}

static inline bool_t bf_env_truthy(dm_in const char *pcName)
{
  char acVal[16];

  if (DM_TRUE != bf_env_get(pcName, acVal, sizeof(acVal)))
  {
    return DM_FALSE;
  }
  return ((0 == strcmp(acVal, "1")) || (0 == strcmp(acVal, "true")) ||
          (0 == strcmp(acVal, "TRUE")) || (0 == strcmp(acVal, "yes")) ||
          (0 == strcmp(acVal, "YES")))
             ? DM_TRUE
             : DM_FALSE;
}

/* Reentrant platform localtime & lock-free UTC/midnight helpers (0 OS macros, BF-ARCH-03) */
bool_t bf_time_plat_localtime(dm_in time_t tSec, dm_out struct tm *pstLocOut);
bool_t bf_time_local_and_utc(dm_in time_t tSec, dm_out struct tm *pstLocOut,
                             dm_out struct tm *pstUtcOutOpt);
int64 bf_time_local_midnight_ms(dm_in int64 i64NowMs);

#ifdef __cplusplus
}
#endif

#endif /* BF_COMMON_UTIL_H */
