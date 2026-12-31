/**
 ******************************************************************************
 * @file    bf_time_plat.c
 * @brief   BF-1110 Windows 线程安全 localtime_s 适配 + 负/近纪元纯 C11 回退
 *          （覆盖 UCRT localtime_s 拒绝的负 time_t 与负时区 epoch=0；0 OS 宏/头文件）。
 ******************************************************************************
 */

#include "common/bf_common_util.h"

#include <string.h>
#include <time.h>

#define BF_TIME_REF_ANCHOR_SEC 86400LL

static int64 bf_time__days_from_civil(dm_in int64 i64Y, dm_in uint32 u32M, dm_in uint32 u32D)
{
  int64 i64Yr = i64Y - ((u32M <= 2u) ? 1LL : 0LL);
  int64 i64Era = ((i64Yr >= 0LL) ? i64Yr : (i64Yr - 399LL)) / 400LL;
  uint32 u32Yoe = (uint32)(i64Yr - (i64Era * 400LL));
  uint32 u32Doy = (((153u * (u32M + ((u32M > 2u) ? (uint32)-3 : 9u))) + 2u) / 5u) + u32D - 1u;
  uint32 u32Doe = (u32Yoe * 365u) + (u32Yoe / 4u) - (u32Yoe / 100u) + u32Doy;
  return (i64Era * 146097LL) + (int64)u32Doe - 719468LL;
}

static void bf_time__civil_from_epoch(dm_in int64 i64LocalSec, dm_out struct tm *pstOut)
{
  static const int s_aiCumDays[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
  int64 i64Days =
      (i64LocalSec >= 0LL) ? (i64LocalSec / 86400LL) : (((i64LocalSec + 1LL) / 86400LL) - 1LL);
  int64 i64Rem = i64LocalSec - (i64Days * 86400LL);
  int64 i64Z = i64Days + 719468LL;
  int64 i64Era = ((i64Z >= 0LL) ? i64Z : (i64Z - 146096LL)) / 146097LL;
  uint32 u32Doe = (uint32)(i64Z - (i64Era * 146097LL));
  uint32 u32Yoe = (u32Doe - (u32Doe / 1460u) + (u32Doe / 36524u) - (u32Doe / 146096u)) / 365u;
  int64 i64Y = (int64)u32Yoe + (i64Era * 400LL);
  uint32 u32Doy = u32Doe - ((365u * u32Yoe) + (u32Yoe / 4u) - (u32Yoe / 100u));
  uint32 u32Mp = ((5u * u32Doy) + 2u) / 153u;
  uint32 u32D = u32Doy - (((153u * u32Mp) + 2u) / 5u) + 1u;
  uint32 u32M = (u32Mp < 10u) ? (u32Mp + 3u) : (u32Mp - 9u);
  int iWday = (int)((i64Days + 4LL) % 7LL);
  int iLeap = 0;

  i64Y += (u32M <= 2u) ? 1LL : 0LL;
  if (iWday < 0)
  {
    iWday += 7;
  }
  if ((u32M > 2u) && (0LL == (i64Y % 4LL)) && ((0LL != (i64Y % 100LL)) || (0LL == (i64Y % 400LL))))
  {
    iLeap = 1;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->tm_year = (int)(i64Y - 1900LL);
  pstOut->tm_mon = (int)(u32M - 1u);
  pstOut->tm_mday = (int)u32D;
  pstOut->tm_hour = (int)(i64Rem / 3600LL);
  pstOut->tm_min = (int)((i64Rem % 3600LL) / 60LL);
  pstOut->tm_sec = (int)(i64Rem % 60LL);
  pstOut->tm_wday = iWday;
  pstOut->tm_yday = s_aiCumDays[u32M - 1u] + iLeap + (int)(u32D - 1u);
  pstOut->tm_isdst = -1;
}

static bool_t bf_time__win_fallback_localtime(dm_in time_t tSec, dm_out struct tm *pstLocOut)
{
  time_t tAnchor = (time_t)BF_TIME_REF_ANCHOR_SEC;
  struct tm stRef;
  int64 i64RefLocalSec = 0;
  int64 i64TzOffSec = 0;

  memset(&stRef, 0, sizeof(stRef));
  if (0 != localtime_s(&stRef, &tAnchor))
  {
    return DM_FALSE;
  }
  i64RefLocalSec = (bf_time__days_from_civil((int64)stRef.tm_year + 1900LL,
                                             (uint32)(stRef.tm_mon + 1), (uint32)stRef.tm_mday) *
                    86400LL) +
                   ((int64)stRef.tm_hour * 3600LL) + ((int64)stRef.tm_min * 60LL) +
                   (int64)stRef.tm_sec;
  i64TzOffSec = i64RefLocalSec - BF_TIME_REF_ANCHOR_SEC;
  bf_time__civil_from_epoch((int64)tSec + i64TzOffSec, pstLocOut);
  return DM_TRUE;
}

bool_t bf_time_plat_localtime(dm_in time_t tSec, dm_out struct tm *pstLocOut)
{
  if (NULL == pstLocOut)
  {
    return DM_FALSE;
  }
  memset(pstLocOut, 0, sizeof(*pstLocOut));
  if ((tSec >= (time_t)0) && (0 == localtime_s(pstLocOut, &tSec)))
  {
    return DM_TRUE;
  }
  return bf_time__win_fallback_localtime(tSec, pstLocOut);
}
