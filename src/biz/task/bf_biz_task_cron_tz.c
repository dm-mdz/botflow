/**
 ******************************************************************************
 * @file    bf_biz_task_cron_tz.c
 * @brief   B3 5 段 Cron / every:<N>s 解析与纯 ISO C11 本地/显式时区计算引擎
 *          （0 OS 宏、禁 localtime_r，显式 dm_mutex_t + Howard Hinnant 纯整数日历，
 *           支持宿主机真实本地时区、UTC、±HH:MM 与主流 IANA 时区含 DST；BF-532/537）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.task.cron"

#include "bf_biz_task_priv.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

typedef enum task_tz_kind
{
  TASK_TZ_HOST_LOCAL = 0,
  TASK_TZ_FIXED_MIN = 1,
  TASK_TZ_DST_US = 2,
  TASK_TZ_DST_EU = 3,
  TASK_TZ_DST_AU = 4
} task_tz_kind_et;

typedef struct task_tz_spec
{
  task_tz_kind_et eKind;
  int32 i32StdOffsetMin;
  int32 i32DstOffsetMin;
} task_tz_spec_st;

static dm_mutex_t g_stTzMu;
static bool_t g_bTzMuInited = DM_FALSE;

void task_tz__init(void)
{
  if (DM_TRUE == g_bTzMuInited)
  {
    dm_mutex_destroy(&g_stTzMu);
    g_bTzMuInited = DM_FALSE;
  }
  if (0 == dm_mutex_init(&g_stTzMu))
  {
    g_bTzMuInited = DM_TRUE;
  }
}

void task_tz__fini(void)
{
  if (DM_TRUE == g_bTzMuInited)
  {
    dm_mutex_destroy(&g_stTzMu);
    g_bTzMuInited = DM_FALSE;
  }
}

static void task_tz__ensure_mu(void)
{
  if (DM_FALSE == g_bTzMuInited)
  {
    if (0 == dm_mutex_init(&g_stTzMu))
    {
      g_bTzMuInited = DM_TRUE;
    }
  }
}

/* Howard Hinnant 纯整数 days_from_civil（1970-01-01 -> 0，0 OS 依赖） */
static int64 task_tz__days_from_civil(dm_in int64 i64Year, dm_in int iMonth, dm_in int iDay)
{
  int64 i64Y = i64Year - ((iMonth <= 2) ? 1LL : 0LL);
  int64 i64Era = ((i64Y >= 0) ? i64Y : (i64Y - 399LL)) / 400LL;
  uint32 u32Yoe = (uint32)(i64Y - (i64Era * 400LL));
  uint32 u32M = (uint32)(iMonth + ((iMonth > 2) ? -3 : 9));
  uint32 u32Doy = (((153u * u32M) + 2u) / 5u) + (uint32)iDay - 1u;
  uint32 u32Doe = (u32Yoe * 365u) + (u32Yoe / 4u) - (u32Yoe / 100u) + u32Doy;
  return (i64Era * 146097LL) + (int64)u32Doe - 719468LL;
}

/* Howard Hinnant 纯整数 civil_from_days（0 OS 依赖） */
void task_tz__civil_from_days(dm_in int64 i64Days, dm_out int *piYear, dm_out int *piMonth,
                              dm_out int *piDay, dm_out int *piDow)
{
  int64 i64Z = i64Days + 719468LL;
  int64 i64Era = ((i64Z >= 0) ? i64Z : (i64Z - 146096LL)) / 146097LL;
  int64 i64Doe = i64Z - (i64Era * 146097LL);
  int64 i64Yoe = (i64Doe - (i64Doe / 1460LL) + (i64Doe / 36524LL) - (i64Doe / 146096LL)) / 365LL;
  int64 i64Y = i64Yoe + (i64Era * 400LL);
  int64 i64Doy = i64Doe - ((365LL * i64Yoe) + (i64Yoe / 4LL) - (i64Yoe / 100LL));
  int64 i64Mp = ((5LL * i64Doy) + 2LL) / 153LL;
  int64 i64D = i64Doy - (((153LL * i64Mp) + 2LL) / 5LL) + 1LL;
  int64 i64M = i64Mp + ((i64Mp < 10LL) ? 3LL : -9LL);
  int64 i64W = (i64Days + 4LL) % 7LL;

  if (i64W < 0)
  {
    i64W += 7LL;
  }
  *piYear = (int)(i64Y + ((i64M <= 2LL) ? 1LL : 0LL));
  *piMonth = (int)i64M;
  *piDay = (int)i64D;
  *piDow = (int)i64W; /* 0=Sunday .. 6=Saturday */
}

int64 task_tz__floor_div(dm_in int64 i64A, dm_in int64 i64B)
{
  int64 i64Q = i64A / i64B;
  int64 i64R = i64A % i64B;
  if ((i64R != 0) && (i64R < 0))
  {
    i64Q--;
  }
  return i64Q;
}

static int64 task_tz__nth_sunday_day(dm_in int iYear, dm_in int iMonth, dm_in int iNth)
{
  int64 i64First = task_tz__days_from_civil(iYear, iMonth, 1);
  int iY = 0;
  int iM = 0;
  int iD = 0;
  int iDow = 0;
  int iDelta = 0;

  task_tz__civil_from_days(i64First, &iY, &iM, &iD, &iDow);
  iDelta = (7 - iDow) % 7;
  return i64First + (int64)iDelta + ((int64)(iNth - 1) * 7LL);
}

static int64 task_tz__last_sunday_day(dm_in int iYear, dm_in int iMonth)
{
  int iNextY = (12 == iMonth) ? (iYear + 1) : iYear;
  int iNextM = (12 == iMonth) ? 1 : (iMonth + 1);
  int64 i64Last = task_tz__days_from_civil(iNextY, iNextM, 1) - 1LL;
  int iY = 0;
  int iM = 0;
  int iD = 0;
  int iDow = 0;

  task_tz__civil_from_days(i64Last, &iY, &iM, &iD, &iDow);
  return i64Last - (int64)iDow;
}

static int32 task_tz__host_local_offset_min(dm_in int64 i64UtcSec)
{
  time_t tSec = (time_t)i64UtcSec;
  struct tm stLoc;
  struct tm stUtc;
  bool_t bOk = DM_FALSE;
  int64 i64LocMin = 0;
  int64 i64UtcMin = 0;

  memset(&stLoc, 0, sizeof(stLoc));
  memset(&stUtc, 0, sizeof(stUtc));
  task_tz__ensure_mu();
  if (DM_TRUE == g_bTzMuInited)
  {
    dm_mutex_lock(&g_stTzMu);
  }
  {
    struct tm *pstL = localtime(&tSec);
    if (NULL != pstL)
    {
      stLoc = *pstL;
      struct tm *pstU = gmtime(&tSec);
      if (NULL != pstU)
      {
        stUtc = *pstU;
        bOk = DM_TRUE;
      }
    }
  }
  if (DM_TRUE == g_bTzMuInited)
  {
    dm_mutex_unlock(&g_stTzMu);
  }
  if (DM_FALSE == bOk)
  {
    return 0;
  }
  i64LocMin =
      (task_tz__days_from_civil((int64)stLoc.tm_year + 1900LL, stLoc.tm_mon + 1, stLoc.tm_mday) *
       1440LL) +
      ((int64)stLoc.tm_hour * 60LL) + (int64)stLoc.tm_min;
  i64UtcMin =
      (task_tz__days_from_civil((int64)stUtc.tm_year + 1900LL, stUtc.tm_mon + 1, stUtc.tm_mday) *
       1440LL) +
      ((int64)stUtc.tm_hour * 60LL) + (int64)stUtc.tm_min;
  return (int32)(i64LocMin - i64UtcMin);
}

static int32 task_tz__offset_min_at_utc(dm_in const task_tz_spec_st *pstTz, dm_in int64 i64UtcSec)
{
  int iY = 0;
  int iM = 0;
  int iD = 0;
  int iDow = 0;
  int64 i64UtcDay = 0;

  if (TASK_TZ_HOST_LOCAL == pstTz->eKind)
  {
    return task_tz__host_local_offset_min(i64UtcSec);
  }
  if (TASK_TZ_FIXED_MIN == pstTz->eKind)
  {
    return pstTz->i32StdOffsetMin;
  }

  i64UtcDay = task_tz__floor_div(i64UtcSec, 86400LL);
  task_tz__civil_from_days(i64UtcDay, &iY, &iM, &iD, &iDow);
  if (TASK_TZ_DST_US == pstTz->eKind)
  {
    int64 i64StartUtc = (task_tz__nth_sunday_day(iY, 3, 2) * 86400LL) + (2LL * 3600LL) -
                        ((int64)pstTz->i32StdOffsetMin * 60LL);
    int64 i64EndUtc = (task_tz__nth_sunday_day(iY, 11, 1) * 86400LL) + (2LL * 3600LL) -
                      ((int64)pstTz->i32DstOffsetMin * 60LL);
    return ((i64UtcSec >= i64StartUtc) && (i64UtcSec < i64EndUtc)) ? pstTz->i32DstOffsetMin
                                                                   : pstTz->i32StdOffsetMin;
  }
  if (TASK_TZ_DST_EU == pstTz->eKind)
  {
    int64 i64StartUtc = (task_tz__last_sunday_day(iY, 3) * 86400LL) + 3600LL;
    int64 i64EndUtc = (task_tz__last_sunday_day(iY, 10) * 86400LL) + 3600LL;
    return ((i64UtcSec >= i64StartUtc) && (i64UtcSec < i64EndUtc)) ? pstTz->i32DstOffsetMin
                                                                   : pstTz->i32StdOffsetMin;
  }
  if (TASK_TZ_DST_AU == pstTz->eKind)
  {
    /* 南半球 DST：10 月首个周日 02:00 std 开始 -> 次年 4 月首个周日 03:00 dst 结束 */
    int64 i64EndUtc = (task_tz__nth_sunday_day(iY, 4, 1) * 86400LL) + (3LL * 3600LL) -
                      ((int64)pstTz->i32DstOffsetMin * 60LL);
    int64 i64StartUtc = (task_tz__nth_sunday_day(iY, 10, 1) * 86400LL) + (2LL * 3600LL) -
                        ((int64)pstTz->i32StdOffsetMin * 60LL);
    return ((i64UtcSec < i64EndUtc) || (i64UtcSec >= i64StartUtc)) ? pstTz->i32DstOffsetMin
                                                                   : pstTz->i32StdOffsetMin;
  }
  return 0;
}

static bool_t task_tz__parse_offset_str(dm_in const char *pcStr, dm_out int32 *pi32OffMin)
{
  int iSign = 1;
  uint32 u32H = 0u;
  uint32 u32M = 0u;
  size_t uLen = 0u;
  int32 i32Total = 0;

  if ((NULL == pcStr) || (('\0' == pcStr[0])))
  {
    return DM_FALSE;
  }
  if ('+' == pcStr[0])
  {
    iSign = 1;
    pcStr++;
  }
  else if ('-' == pcStr[0])
  {
    iSign = -1;
    pcStr++;
  }
  else
  {
    return DM_FALSE;
  }
  uLen = strlen(pcStr);
  if ((1u == uLen) || (2u == uLen))
  {
    if (DM_FALSE == task__parse_uint(pcStr, uLen, &u32H))
    {
      return DM_FALSE;
    }
  }
  else if ((4u == uLen) && (NULL == strchr(pcStr, ':')))
  {
    if ((DM_FALSE == task__parse_uint(pcStr, 2u, &u32H)) ||
        (DM_FALSE == task__parse_uint(pcStr + 2u, 2u, &u32M)))
    {
      return DM_FALSE;
    }
  }
  else if ((5u == uLen) && (':' == pcStr[2]))
  {
    if ((DM_FALSE == task__parse_uint(pcStr, 2u, &u32H)) ||
        (DM_FALSE == task__parse_uint(pcStr + 3u, 2u, &u32M)))
    {
      return DM_FALSE;
    }
  }
  else if ((4u == uLen) && (':' == pcStr[1]))
  {
    if ((DM_FALSE == task__parse_uint(pcStr, 1u, &u32H)) ||
        (DM_FALSE == task__parse_uint(pcStr + 2u, 2u, &u32M)))
    {
      return DM_FALSE;
    }
  }
  else
  {
    return DM_FALSE;
  }
  if ((u32H > 14u) || (u32M >= 60u))
  {
    return DM_FALSE;
  }
  i32Total = iSign * (int32)((u32H * 60u) + u32M);
  if ((i32Total < -720) || (i32Total > 840))
  {
    return DM_FALSE;
  }
  *pi32OffMin = i32Total;
  return DM_TRUE;
}

static int task_tz__parse(dm_in const char *pcTz, dm_out task_tz_spec_st *pstOut)
{
  typedef struct tz_iana_ent
  {
    const char *pcName;
    task_tz_kind_et eKind;
    int32 i32Std;
    int32 i32Dst;
  } tz_iana_ent_st;
  static const tz_iana_ent_st s_astIana[] = {{"Asia/Shanghai", TASK_TZ_FIXED_MIN, 480, 480},
                                             {"Asia/Chongqing", TASK_TZ_FIXED_MIN, 480, 480},
                                             {"Asia/Hong_Kong", TASK_TZ_FIXED_MIN, 480, 480},
                                             {"Asia/Taipei", TASK_TZ_FIXED_MIN, 480, 480},
                                             {"Asia/Singapore", TASK_TZ_FIXED_MIN, 480, 480},
                                             {"Asia/Tokyo", TASK_TZ_FIXED_MIN, 540, 540},
                                             {"Asia/Seoul", TASK_TZ_FIXED_MIN, 540, 540},
                                             {"Asia/Kolkata", TASK_TZ_FIXED_MIN, 330, 330},
                                             {"America/Los_Angeles", TASK_TZ_DST_US, -480, -420},
                                             {"America/Denver", TASK_TZ_DST_US, -420, -360},
                                             {"America/Chicago", TASK_TZ_DST_US, -360, -300},
                                             {"America/New_York", TASK_TZ_DST_US, -300, -240},
                                             {"Europe/London", TASK_TZ_DST_EU, 0, 60},
                                             {"Europe/Berlin", TASK_TZ_DST_EU, 60, 120},
                                             {"Europe/Paris", TASK_TZ_DST_EU, 60, 120},
                                             {"Australia/Sydney", TASK_TZ_DST_AU, 600, 660}};
  char acClean[64];
  uint32 u32I = 0u;
  int32 i32Off = 0;

  memset(pstOut, 0, sizeof(*pstOut));
  if ((NULL == pcTz) || (0u == task__trim_copy(acClean, sizeof(acClean), pcTz)) ||
      (0 == strcmp(acClean, "local")) || (0 == strcmp(acClean, "LOCAL")))
  {
    pstOut->eKind = TASK_TZ_HOST_LOCAL;
    return DM_OK;
  }
  if ((0 == strcmp(acClean, "UTC")) || (0 == strcmp(acClean, "Z")) || (0 == strcmp(acClean, "GMT")))
  {
    pstOut->eKind = TASK_TZ_FIXED_MIN;
    pstOut->i32StdOffsetMin = 0;
    return DM_OK;
  }
  if ((0 == strncmp(acClean, "UTC", 3u)) &&
      (DM_TRUE == task_tz__parse_offset_str(acClean + 3u, &i32Off)))
  {
    pstOut->eKind = TASK_TZ_FIXED_MIN;
    pstOut->i32StdOffsetMin = i32Off;
    return DM_OK;
  }
  if (DM_TRUE == task_tz__parse_offset_str(acClean, &i32Off))
  {
    pstOut->eKind = TASK_TZ_FIXED_MIN;
    pstOut->i32StdOffsetMin = i32Off;
    return DM_OK;
  }
  for (u32I = 0u; u32I < ARRAY_SIZE(s_astIana); u32I++)
  {
    if (0 == strcmp(acClean, s_astIana[u32I].pcName))
    {
      pstOut->eKind = s_astIana[u32I].eKind;
      pstOut->i32StdOffsetMin = s_astIana[u32I].i32Std;
      pstOut->i32DstOffsetMin = s_astIana[u32I].i32Dst;
      return DM_OK;
    }
  }
  return DM_INVALID;
}

/* ======================== 5 段 Cron 与 every:<N>s 解析器 ======================== */

bool_t task__parse_uint(dm_in const char *pcStr, dm_in size_t uLen, dm_out uint32 *pu32Out)
{
  uint64 u64Acc = 0u;
  size_t uI = 0u;

  if ((NULL == pcStr) || (0u == uLen) || (uLen > 10u))
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < uLen; uI++)
  {
    if ((pcStr[uI] < '0') || (pcStr[uI] > '9'))
    {
      return DM_FALSE;
    }
    u64Acc = (u64Acc * 10u) + (uint64)(pcStr[uI] - '0');
    if (u64Acc > 0xFFFFFFFFull)
    {
      return DM_FALSE;
    }
  }
  *pu32Out = (uint32)u64Acc;
  return DM_TRUE;
}

static bool_t task__cron_parse_part(dm_in const char *pcPart, dm_in size_t uPartLen,
                                    dm_in uint32 u32MinVal, dm_in uint32 u32MaxVal,
                                    dm_in bool_t bIsDow, dm_io uint64 *pu64Mask)
{
  size_t uSlash = 0u;
  bool_t bHasSlash = DM_FALSE;
  uint32 u32Step = 1u;
  size_t uRangeLen = uPartLen;
  uint32 u32Lo = u32MinVal;
  uint32 u32Hi = u32MaxVal;
  uint32 u32V = 0u;

  if (0u == uPartLen)
  {
    return DM_FALSE;
  }
  for (uSlash = 0u; uSlash < uPartLen; uSlash++)
  {
    if ('/' == pcPart[uSlash])
    {
      bHasSlash = DM_TRUE;
      break;
    }
  }
  if (DM_TRUE == bHasSlash)
  {
    size_t uStepLen = uPartLen - uSlash - 1u;
    if ((0u == uStepLen) ||
        (DM_FALSE == task__parse_uint(pcPart + uSlash + 1u, uStepLen, &u32Step)) || (0u == u32Step))
    {
      return DM_FALSE;
    }
    uRangeLen = uSlash;
  }
  if (0u == uRangeLen)
  {
    return DM_FALSE;
  }
  if ((1u != uRangeLen) || ('*' != pcPart[0]))
  {
    size_t uDash = 0u;
    bool_t bHasDash = DM_FALSE;
    for (uDash = 0u; uDash < uRangeLen; uDash++)
    {
      if ('-' == pcPart[uDash])
      {
        bHasDash = DM_TRUE;
        break;
      }
    }
    if (DM_TRUE == bHasDash)
    {
      if ((DM_FALSE == task__parse_uint(pcPart, uDash, &u32Lo)) ||
          (DM_FALSE == task__parse_uint(pcPart + uDash + 1u, uRangeLen - uDash - 1u, &u32Hi)))
      {
        return DM_FALSE;
      }
    }
    else
    {
      if (DM_FALSE == task__parse_uint(pcPart, uRangeLen, &u32Lo))
      {
        return DM_FALSE;
      }
      u32Hi = (DM_TRUE == bHasSlash) ? u32MaxVal : u32Lo;
    }
    if ((u32Lo < u32MinVal) || (u32Hi > u32MaxVal) || (u32Lo > u32Hi))
    {
      return DM_FALSE;
    }
  }
  for (u32V = u32Lo; u32V <= u32Hi; u32V += u32Step)
  {
    uint32 u32Bit = ((DM_TRUE == bIsDow) && (7u == u32V)) ? 0u : u32V;
    *pu64Mask |= (1ull << u32Bit);
    if ((u32Hi - u32V) < u32Step)
    {
      break;
    }
  }
  return DM_TRUE;
}

static bool_t task__cron_parse_field(dm_in const char *pcTok, dm_in size_t uTokLen,
                                     dm_in uint32 u32MinVal, dm_in uint32 u32MaxVal,
                                     dm_in bool_t bIsDow, dm_out uint64 *pu64MaskOut,
                                     dm_out bool_t *pbWildOut)
{
  uint64 u64Mask = 0u;
  size_t uPos = 0u;

  if ((NULL == pcTok) || (0u == uTokLen))
  {
    return DM_FALSE;
  }
  if (NULL != pbWildOut)
  {
    *pbWildOut = ((1u == uTokLen) && ('*' == pcTok[0])) ? DM_TRUE : DM_FALSE;
  }
  while (uPos < uTokLen)
  {
    size_t uComma = uPos;
    while ((uComma < uTokLen) && (',' != pcTok[uComma]))
    {
      uComma++;
    }
    if (DM_FALSE ==
        task__cron_parse_part(pcTok + uPos, uComma - uPos, u32MinVal, u32MaxVal, bIsDow, &u64Mask))
    {
      return DM_FALSE;
    }
    uPos = uComma;
    if ((uPos < uTokLen) && (',' == pcTok[uPos]))
    {
      uPos++;
      if (uPos >= uTokLen)
      {
        return DM_FALSE;
      }
    }
  }
  if (0u == u64Mask)
  {
    return DM_FALSE;
  }
  *pu64MaskOut = u64Mask;
  return DM_TRUE;
}

int task_tz__cron_parse(dm_in const char *pcExpr, dm_out bf__task_cron_spec_st *pstOut)
{
  char acClean[128];
  size_t uLen = 0u;
  const char *apcTok[6];
  size_t auTokLen[6];
  uint32 u32TokCnt = 0u;
  size_t uI = 0u;
  uint64 u64M = 0u;

  if ((NULL == pcExpr) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  uLen = task__trim_copy(acClean, sizeof(acClean), pcExpr);
  if (0u == uLen)
  {
    return DM_INVALID;
  }
  if ((uLen > 7u) && (0 == memcmp(acClean, "every:", 6u)) && ('s' == acClean[uLen - 1u]))
  {
    uint32 u32Sec = 0u;
    if ((DM_FALSE == task__parse_uint(acClean + 6u, uLen - 7u, &u32Sec)) ||
        (u32Sec < BF_TASK_SCHED_MIN_SEC) || (u32Sec > BF_TASK_SCHED_MAX_SEC))
    {
      return DM_INVALID;
    }
    pstOut->bIsEvery = DM_TRUE;
    pstOut->u32EverySec = u32Sec;
    return DM_OK;
  }

  while (uI < uLen)
  {
    size_t uStart = 0u;
    while ((uI < uLen) && ((' ' == acClean[uI]) || ('\t' == acClean[uI])))
    {
      uI++;
    }
    if (uI >= uLen)
    {
      break;
    }
    if (u32TokCnt >= 6u)
    {
      return DM_INVALID;
    }
    uStart = uI;
    while ((uI < uLen) && (' ' != acClean[uI]) && ('\t' != acClean[uI]))
    {
      uI++;
    }
    apcTok[u32TokCnt] = acClean + uStart;
    auTokLen[u32TokCnt] = uI - uStart;
    u32TokCnt++;
  }
  if (5u != u32TokCnt)
  {
    return DM_INVALID;
  }
  if ((DM_FALSE == task__cron_parse_field(apcTok[0], auTokLen[0], 0u, 59u, DM_FALSE, &u64M, NULL)))
  {
    return DM_INVALID;
  }
  pstOut->u64MinMask = u64M;
  if (DM_FALSE == task__cron_parse_field(apcTok[1], auTokLen[1], 0u, 23u, DM_FALSE, &u64M, NULL))
  {
    return DM_INVALID;
  }
  pstOut->u32HourMask = (uint32)u64M;
  if (DM_FALSE ==
      task__cron_parse_field(apcTok[2], auTokLen[2], 1u, 31u, DM_FALSE, &u64M, &pstOut->bDomWild))
  {
    return DM_INVALID;
  }
  pstOut->u32DomMask = (uint32)u64M;
  if (DM_FALSE == task__cron_parse_field(apcTok[3], auTokLen[3], 1u, 12u, DM_FALSE, &u64M, NULL))
  {
    return DM_INVALID;
  }
  pstOut->u32MonMask = (uint32)u64M;
  if (DM_FALSE ==
      task__cron_parse_field(apcTok[4], auTokLen[4], 0u, 7u, DM_TRUE, &u64M, &pstOut->bDowWild))
  {
    return DM_INVALID;
  }
  pstOut->u32DowMask = (uint32)u64M;
  return DM_OK;
}

bool_t task_tz__cron_day_match(dm_in const bf__task_cron_spec_st *pstS, dm_in int iMonth,
                               dm_in int iDay, dm_in int iDow)
{
  bool_t bDomHit = (0u != (pstS->u32DomMask & (1u << (uint32)iDay))) ? DM_TRUE : DM_FALSE;
  bool_t bDowHit = (0u != (pstS->u32DowMask & (1u << (uint32)iDow))) ? DM_TRUE : DM_FALSE;

  if (0u == (pstS->u32MonMask & (1u << (uint32)iMonth)))
  {
    return DM_FALSE;
  }
  if ((DM_FALSE == pstS->bDomWild) && (DM_FALSE == pstS->bDowWild))
  {
    return ((DM_TRUE == bDomHit) || (DM_TRUE == bDowHit)) ? DM_TRUE : DM_FALSE;
  }
  return ((DM_TRUE == bDomHit) && (DM_TRUE == bDowHit)) ? DM_TRUE : DM_FALSE;
}

static int64 task_tz__local_wall_to_utc_ms(dm_in const task_tz_spec_st *pstTz, dm_in int64 i64Day,
                                           dm_in int iHour, dm_in int iMin, dm_in int32 i32HintOff)
{
  int64 i64WallSec = (i64Day * 86400LL) + ((int64)iHour * 3600LL) + ((int64)iMin * 60LL);
  int64 i64UtcEst = i64WallSec - ((int64)i32HintOff * 60LL);
  int32 i32Off1 = task_tz__offset_min_at_utc(pstTz, i64UtcEst);
  int64 i64Utc1 = i64WallSec - ((int64)i32Off1 * 60LL);
  int32 i32Off2 = task_tz__offset_min_at_utc(pstTz, i64Utc1);
  return (i64WallSec - ((int64)i32Off2 * 60LL)) * 1000LL;
}

int32 task_tz__host_offset_min_at_utc(dm_in int64 i64UtcSec)
{
  return task_tz__host_local_offset_min(i64UtcSec);
}

int64 task_tz__host_wall_to_utc_ms(dm_in int64 i64Day, dm_in int iHour, dm_in int iMin,
                                   dm_in int32 i32HintOff)
{
  task_tz_spec_st stHost;
  memset(&stHost, 0, sizeof(stHost));
  stHost.eKind = TASK_TZ_HOST_LOCAL;
  return task_tz__local_wall_to_utc_ms(&stHost, i64Day, iHour, iMin, i32HintOff);
}

static bool_t task_tz__scan_day_hours(dm_in const bf__task_cron_spec_st *pstSpec,
                                      dm_in const task_tz_spec_st *pstTz, dm_in int64 i64CandDay,
                                      dm_in int iStartH, dm_in int iStartMOfStartH,
                                      dm_in int32 i32InitOff, dm_in int64 i64BaseMs,
                                      dm_out int64 *pi64HitMs)
{
  int iH = 0;

  for (iH = iStartH; iH < 24; iH++)
  {
    int iM = 0;
    int iM0 = (iH == iStartH) ? iStartMOfStartH : 0;
    if (0u == (pstSpec->u32HourMask & (1u << (uint32)iH)))
    {
      continue;
    }
    for (iM = iM0; iM < 60; iM++)
    {
      if (0u != (pstSpec->u64MinMask & (1ull << (uint32)iM)))
      {
        int64 i64CandUtcMs = task_tz__local_wall_to_utc_ms(pstTz, i64CandDay, iH, iM, i32InitOff);
        if (i64CandUtcMs > i64BaseMs)
        {
          *pi64HitMs = i64CandUtcMs;
          return DM_TRUE;
        }
      }
    }
  }
  return DM_FALSE;
}

int bf_task_sched_validate_expr_tz(dm_in const char *pcExpr, dm_in const char *pcTimezone,
                                   dm_in int64 i64NowMs, dm_out int64 *pi64NextRunMs,
                                   dm_out uint32 *pu32IntervalSec)
{
  bf__task_cron_spec_st stSpec;
  task_tz_spec_st stTz;
  int64 i64BaseMs = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();
  int32 i32InitOff = 0;
  int64 i64LocalMin = 0;
  int64 i64StartDay = 0;
  int iStartMinOfDay = 0;
  int iDayOff = 0;
  int iRc = DM_OK;

  iRc = task_tz__parse(pcTimezone, &stTz);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = task_tz__cron_parse(pcExpr, &stSpec);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (NULL != pu32IntervalSec)
  {
    *pu32IntervalSec = (DM_TRUE == stSpec.bIsEvery) ? stSpec.u32EverySec : 0u;
  }
  if (DM_TRUE == stSpec.bIsEvery)
  {
    if (NULL != pi64NextRunMs)
    {
      *pi64NextRunMs = i64BaseMs + ((int64)stSpec.u32EverySec * 1000LL);
    }
    return DM_OK;
  }

  i32InitOff = task_tz__offset_min_at_utc(&stTz, task_tz__floor_div(i64BaseMs, 1000LL));
  i64LocalMin = task_tz__floor_div(i64BaseMs + ((int64)i32InitOff * 60000LL), 60000LL) + 1LL;
  i64StartDay = task_tz__floor_div(i64LocalMin, 1440LL);
  iStartMinOfDay = (int)(i64LocalMin - (i64StartDay * 1440LL));

  for (iDayOff = 0; iDayOff < 1466; iDayOff++)
  {
    int iYear = 0;
    int iMonth = 0;
    int iDay = 0;
    int iDow = 0;
    int64 i64HitMs = 0;
    int iStartH = (0 == iDayOff) ? (iStartMinOfDay / 60) : 0;
    int iStartM = (0 == iDayOff) ? (iStartMinOfDay % 60) : 0;

    task_tz__civil_from_days(i64StartDay + (int64)iDayOff, &iYear, &iMonth, &iDay, &iDow);
    (void)iYear;
    if (DM_FALSE == task_tz__cron_day_match(&stSpec, iMonth, iDay, iDow))
    {
      continue;
    }
    if (DM_TRUE == task_tz__scan_day_hours(&stSpec, &stTz, i64StartDay + (int64)iDayOff, iStartH,
                                           iStartM, i32InitOff, i64BaseMs, &i64HitMs))
    {
      if (NULL != pi64NextRunMs)
      {
        *pi64NextRunMs = i64HitMs;
      }
      return DM_OK;
    }
  }
  return DM_INVALID;
}
