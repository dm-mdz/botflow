/**
 ******************************************************************************
 * @file    test_bf1110_time_reentrant.c
 * @brief   BF-1110 L1 CTest: lock-free reentrant bf_time_local_and_utc +
 *          DST-safe bf_time_local_midnight_ms accuracy & multi-thread stress
 *          concurrently with dm_log() (0 race, 0B leak).
 ******************************************************************************
 */

#define DM_LOG_MOD "test.bf1110"

#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"

#include <dm.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define T1110_ASSERT(cond)                                                                         \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

typedef struct t1110_worker_ctx
{
  uint32 u32Id;
  uint32 u32Iters;
  int iFailed;
} t1110_worker_ctx_st;

static void test_utc_calendar_vectors(void)
{
  typedef struct utc_vec
  {
    int64 i64Sec;
    int iYear;
    int iMon;
    int iMday;
    int iHour;
    int iMin;
    int iSec;
    int iWday;
    int iYday;
  } utc_vec_st;

  static const utc_vec_st s_astVecs[] = {
      {0LL, 1970, 1, 1, 0, 0, 0, 4, 0},
      {86400LL * 3LL, 1970, 1, 4, 0, 0, 0, 0, 3},
      {-86400LL, 1969, 12, 31, 0, 0, 0, 3, 364},
      {951827696LL, 2000, 2, 29, 12, 34, 56, 2, 59},
      {1709251199LL, 2024, 2, 29, 23, 59, 59, 4, 59},
      {1709251200LL, 2024, 3, 1, 0, 0, 0, 5, 60},
      {1772964000LL, 2026, 3, 8, 10, 0, 0, 0, 66},
      {1793527200LL, 2026, 11, 1, 10, 0, 0, 0, 304},
      {4107542400LL, 2100, 3, 1, 0, 0, 0, 1, 59},
  };
  size_t uI = 0u;

  for (uI = 0u; uI < (sizeof(s_astVecs) / sizeof(s_astVecs[0])); uI++)
  {
    struct tm stLoc;
    struct tm stUtc;
    T1110_ASSERT(DM_TRUE == bf_time_local_and_utc((time_t)s_astVecs[uI].i64Sec, &stLoc, &stUtc));
    T1110_ASSERT((stUtc.tm_year + 1900) == s_astVecs[uI].iYear);
    T1110_ASSERT((stUtc.tm_mon + 1) == s_astVecs[uI].iMon);
    T1110_ASSERT(stUtc.tm_mday == s_astVecs[uI].iMday);
    T1110_ASSERT(stUtc.tm_hour == s_astVecs[uI].iHour);
    T1110_ASSERT(stUtc.tm_min == s_astVecs[uI].iMin);
    T1110_ASSERT(stUtc.tm_sec == s_astVecs[uI].iSec);
    T1110_ASSERT(stUtc.tm_wday == s_astVecs[uI].iWday);
    T1110_ASSERT(stUtc.tm_yday == s_astVecs[uI].iYday);
    T1110_ASSERT(0 == stUtc.tm_isdst);
    /* Also verify valid local time ranges (especially 0LL & -86400LL on Win11 UCRT) */
    T1110_ASSERT((stLoc.tm_year + 1900) >= (s_astVecs[uI].iYear - 1));
    T1110_ASSERT((stLoc.tm_year + 1900) <= (s_astVecs[uI].iYear + 1));
    T1110_ASSERT((stLoc.tm_mon >= 0) && (stLoc.tm_mon <= 11));
    T1110_ASSERT((stLoc.tm_mday >= 1) && (stLoc.tm_mday <= 31));
    T1110_ASSERT((stLoc.tm_hour >= 0) && (stLoc.tm_hour <= 23));
    T1110_ASSERT((stLoc.tm_min >= 0) && (stLoc.tm_min <= 59));
    T1110_ASSERT((stLoc.tm_sec >= 0) && (stLoc.tm_sec <= 60));
    T1110_ASSERT((stLoc.tm_wday >= 0) && (stLoc.tm_wday <= 6));
    T1110_ASSERT((stLoc.tm_yday >= 0) && (stLoc.tm_yday <= 365));
  }
  T1110_ASSERT(DM_FALSE == bf_time_local_and_utc((time_t)0, NULL, NULL));
  T1110_ASSERT(DM_FALSE == bf_time_plat_localtime((time_t)0, NULL));
  T1110_ASSERT(0 == bf_time_local_midnight_ms(0));
  T1110_ASSERT(0 == bf_time_local_midnight_ms(-1000));
}

static void verify_midnight_invariant(dm_in int64 i64NowMs)
{
  int64 i64MidMs = bf_time_local_midnight_ms(i64NowMs);
  struct tm stNow;
  struct tm stMid;
  struct tm stPrev;

  T1110_ASSERT(i64MidMs > 0);
  T1110_ASSERT(i64MidMs <= i64NowMs);
  T1110_ASSERT(0 == (i64MidMs % 1000LL));
  T1110_ASSERT(DM_TRUE == bf_time_plat_localtime((time_t)(i64NowMs / 1000LL), &stNow));
  T1110_ASSERT(DM_TRUE == bf_time_plat_localtime((time_t)(i64MidMs / 1000LL), &stMid));
  T1110_ASSERT(stMid.tm_year == stNow.tm_year);
  T1110_ASSERT(stMid.tm_mon == stNow.tm_mon);
  T1110_ASSERT(stMid.tm_mday == stNow.tm_mday);
  T1110_ASSERT((0 == stMid.tm_hour) && (0 == stMid.tm_min) && (0 == stMid.tm_sec));
  T1110_ASSERT(DM_TRUE == bf_time_plat_localtime((time_t)((i64MidMs / 1000LL) - 1LL), &stPrev));
  T1110_ASSERT((stPrev.tm_year != stNow.tm_year) || (stPrev.tm_mon != stNow.tm_mon) ||
               (stPrev.tm_mday != stNow.tm_mday));
}

static void test_dst_and_full_year_midnights(void)
{
  /* Sweep all 366 days of leap year 2024 + all 365 days of 2026 across 4 times/day
   * (covers normal days, DST spring-forward, DST fall-back, and year boundaries). */
  static const int64 s_ai64OffsetsSec[] = {5LL, 9000LL, 43200LL, 86395LL};
  int64 i64Start2024 = 1704067200LL; /* 2024-01-01 00:00:00 UTC */
  int64 i64Start2026 = 1767225600LL; /* 2026-01-01 00:00:00 UTC */
  int64 i64Day = 0;
  size_t uO = 0u;

  for (i64Day = 0; i64Day < 366; i64Day++)
  {
    for (uO = 0u; uO < (sizeof(s_ai64OffsetsSec) / sizeof(s_ai64OffsetsSec[0])); uO++)
    {
      verify_midnight_invariant(
          ((i64Start2024 + (i64Day * 86400LL) + s_ai64OffsetsSec[uO]) * 1000LL) + 321LL);
    }
  }
  for (i64Day = 0; i64Day < 365; i64Day++)
  {
    for (uO = 0u; uO < (sizeof(s_ai64OffsetsSec) / sizeof(s_ai64OffsetsSec[0])); uO++)
    {
      verify_midnight_invariant(
          ((i64Start2026 + (i64Day * 86400LL) + s_ai64OffsetsSec[uO]) * 1000LL) + 789LL);
    }
  }
}

static void t1110__time_worker(dm_io void *pvArg)
{
  t1110_worker_ctx_st *pstC = (t1110_worker_ctx_st *)pvArg;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < pstC->u32Iters; u32I++)
  {
    /* Alternate widely separated years (2000 leap day vs 2026 DST vs 2024 leap day)
     * so any static struct tm overwrite across threads immediately fails assertions. */
    int64 i64Sec =
        (0u == ((u32I + pstC->u32Id) % 3u))
            ? 951827696LL                                         /* 2000-02-29 12:34:56 UTC */
            : ((1u == ((u32I + pstC->u32Id) % 3u)) ? 1772964000LL /* 2026-03-08 10:00 */
                                                   : 1793527200LL /* 2026-11-01 10:00 */);
    int iExpectY = (951827696LL == i64Sec) ? 2000 : 2026;
    int iExpectM = (951827696LL == i64Sec) ? 2 : ((1772964000LL == i64Sec) ? 3 : 11);
    int iExpectD = (951827696LL == i64Sec) ? 29 : ((1772964000LL == i64Sec) ? 8 : 1);
    struct tm stLoc;
    struct tm stUtc;
    struct tm stMid;
    int64 i64MidMs = 0;

    if (DM_FALSE == bf_time_local_and_utc((time_t)i64Sec, &stLoc, &stUtc))
    {
      pstC->iFailed = 1;
      return;
    }
    if (((stUtc.tm_year + 1900) != iExpectY) || ((stUtc.tm_mon + 1) != iExpectM) ||
        (stUtc.tm_mday != iExpectD))
    {
      pstC->iFailed = 2;
      return;
    }
    i64MidMs = bf_time_local_midnight_ms((i64Sec * 1000LL) + 555LL);
    if ((i64MidMs <= 0) || (i64MidMs > ((i64Sec * 1000LL) + 555LL)))
    {
      pstC->iFailed = 3;
      return;
    }
    if (DM_FALSE == bf_time_plat_localtime((time_t)(i64MidMs / 1000LL), &stMid))
    {
      pstC->iFailed = 4;
      return;
    }
    if ((stMid.tm_year != stLoc.tm_year) || (stMid.tm_mon != stLoc.tm_mon) ||
        (stMid.tm_mday != stLoc.tm_mday) || (0 != stMid.tm_hour) || (0 != stMid.tm_min) ||
        (0 != stMid.tm_sec))
    {
      pstC->iFailed = 5;
      return;
    }
  }
}

static void t1110__log_worker(dm_io void *pvArg)
{
  t1110_worker_ctx_st *pstC = (t1110_worker_ctx_st *)pvArg;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < pstC->u32Iters; u32I++)
  {
    DM_LOG_DEBUG("bf1110 concurrent log tid=%u iter=%u", (unsigned)pstC->u32Id, (unsigned)u32I);
  }
}

static void test_multithread_stress_with_dm_log(void)
{
  dm_thread_t ahThreads[8];
  t1110_worker_ctx_st astCtx[8];
  uint32 u32I = 0u;

  memset(astCtx, 0, sizeof(astCtx));
  for (u32I = 0u; u32I < 4u; u32I++)
  {
    astCtx[u32I].u32Id = u32I;
    astCtx[u32I].u32Iters = 10000u;
    T1110_ASSERT(0 == dm_thread_create(&ahThreads[u32I], t1110__time_worker, &astCtx[u32I]));
  }
  for (u32I = 4u; u32I < 8u; u32I++)
  {
    astCtx[u32I].u32Id = u32I;
    astCtx[u32I].u32Iters = 2000u;
    T1110_ASSERT(0 == dm_thread_create(&ahThreads[u32I], t1110__log_worker, &astCtx[u32I]));
  }
  for (u32I = 0u; u32I < 8u; u32I++)
  {
    T1110_ASSERT(0 == dm_thread_join(&ahThreads[u32I]));
    T1110_ASSERT(0 == astCtx[u32I].iFailed);
  }
}

int main(void)
{
  size_t uLeaked = 0u;

  dm_mem_tag_init();
  (void)dm_log_init(NULL, "bf1110", DM_LOG_LEVEL_DEBUG, 0, 0);
  dm_log_set_console(0);

  test_utc_calendar_vectors();
  test_dst_and_full_year_midnights();
  test_multithread_stress_with_dm_log();

  dm_log_close();

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] test_bf1110_time_reentrant leaked %zu bytes\n", uLeaked);
    return 1;
  }
  printf("[PASS] test_bf1110_time_reentrant (UTC vectors, 2-year DST sweep, 8-thread stress, 0B "
         "leak)\n");
  return 0;
}
