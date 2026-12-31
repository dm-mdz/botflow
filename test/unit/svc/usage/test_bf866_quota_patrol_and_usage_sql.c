/**
 ******************************************************************************
 * @file    test_bf866_quota_patrol_and_usage_sql.c
 * @brief   BF-866 Slice-2 L1 回归：10m M5 巡查、0600 quota_cache.json 水合/容错/BF-836 隔离、
 *          0ms 纯只读 4869 缓存、10s 手动冷却、BF_TOPIC_ACCT 推送与 4875 全维 SQL 聚合。
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/usage/bf_svc_usage_ext.h"
#include "svc/usage/bf_svc_usage_priv.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_ASSERT(cond, msg)                                                                       \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s (%s)\n", __FILE__, __LINE__, #cond, (msg));                \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define T866_TOPIC_ACCT 9u

typedef struct t866_push_cap
{
  uint32 u32Count;
  char acLastJson[2048];
} t866_push_cap_st;

typedef struct t866_quota_wait
{
  bool_t bDone;
  int iRc;
  bf_quota_info_st stInfo;
} t866_quota_wait_st;

typedef struct t866_usage_wait
{
  bool_t bDone;
  int iRc;
  bf_usage_summary_st stSum;
  uint32 u32Rows;
  uint32 u32Daily;
  uint32 u32Hourly;
  uint32 u32Vendors;
  uint32 u32Models;
  uint32 u32Projects;
  uint32 u32Bots;
  bf_usage_hourly_bucket_st astHourly[BF_USAGE_HOURLY_BUCKET_MAX];
  bf_usage_vendor_bucket_st astVendors[8];
  bf_usage_model_bucket_st astModels[8];
  bf_usage_proj_bucket_st astProjs[8];
  bf_usage_bot_bucket_st astBots[8];
} t866_usage_wait_st;

static int t866__on_push(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                         dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  t866_push_cap_st *pstC = (t866_push_cap_st *)pvUser;
  size_t uCopy = 0u;
  (void)u64ConnID;
  if ((NULL == pstC) || (T866_TOPIC_ACCT != u16TopicID))
    return DM_OK;
  pstC->u32Count++;
  uCopy =
      (u32Len < (sizeof(pstC->acLastJson) - 1u)) ? (size_t)u32Len : (sizeof(pstC->acLastJson) - 1u);
  if ((NULL != pvJson) && (uCopy > 0u))
    memcpy(pstC->acLastJson, pvJson, uCopy);
  pstC->acLastJson[uCopy] = '\0';
  return DM_OK;
}

static void t866__on_quota(dm_in int iRc, dm_in const bf_quota_info_st *pstQ, dm_io void *pvUser)
{
  t866_quota_wait_st *pstW = (t866_quota_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstQ)
    pstW->stInfo = *pstQ;
  pstW->bDone = DM_TRUE;
}

static void t866__on_usage_op(dm_in int iRc, dm_io void *pvUser)
{
  int *piPend = (int *)pvUser;
  (void)iRc;
  if (NULL != piPend)
    (*piPend)--;
}

static void t866__on_usage_query(dm_in int iRc, dm_in const bf_usage_query_res_st *pstRes,
                                 dm_io void *pvUser)
{
  t866_usage_wait_st *pstW = (t866_usage_wait_st *)pvUser;
  pstW->iRc = iRc;
  if ((DM_OK == iRc) && (NULL != pstRes))
  {
    pstW->stSum = pstRes->stSum;
    pstW->u32Rows = pstRes->u32Count;
    pstW->u32Daily = pstRes->u32DailyCount;
    pstW->u32Hourly = pstRes->u32HourlyCount;
    pstW->u32Vendors = pstRes->u32VendorCount;
    pstW->u32Models = pstRes->u32ModelCount;
    pstW->u32Projects = pstRes->u32ProjectCount;
    pstW->u32Bots = pstRes->u32BotCount;
    if ((NULL != pstRes->pastHourly) && (pstRes->u32HourlyCount <= BF_USAGE_HOURLY_BUCKET_MAX))
      memcpy(pstW->astHourly, pstRes->pastHourly,
             pstRes->u32HourlyCount * sizeof(bf_usage_hourly_bucket_st));
    if (NULL != pstRes->pastVendors)
    {
      uint32 u32N = (pstRes->u32VendorCount < 8u) ? pstRes->u32VendorCount : 8u;
      memcpy(pstW->astVendors, pstRes->pastVendors, u32N * sizeof(bf_usage_vendor_bucket_st));
    }
    if (NULL != pstRes->pastModels)
    {
      uint32 u32N = (pstRes->u32ModelCount < 8u) ? pstRes->u32ModelCount : 8u;
      memcpy(pstW->astModels, pstRes->pastModels, u32N * sizeof(bf_usage_model_bucket_st));
    }
    if (NULL != pstRes->pastProjects)
    {
      uint32 u32N = (pstRes->u32ProjectCount < 8u) ? pstRes->u32ProjectCount : 8u;
      memcpy(pstW->astProjs, pstRes->pastProjects, u32N * sizeof(bf_usage_proj_bucket_st));
    }
    if (NULL != pstRes->pastBots)
    {
      uint32 u32N = (pstRes->u32BotCount < 8u) ? pstRes->u32BotCount : 8u;
      memcpy(pstW->astBots, pstRes->pastBots, u32N * sizeof(bf_usage_bot_bucket_st));
    }
  }
  pstW->bDone = DM_TRUE;
}

static void t866__pump_until(dm_in const bool_t *pbDone, dm_in uint32 u32MaxMs)
{
  uint64 u64End = dm_hrtime() + ((uint64)u32MaxMs * 1000000ULL);
  while ((DM_FALSE == *pbDone) && (dm_hrtime() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
}

static void t866__drain_loop(dm_in uint32 u32Rounds)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Rounds; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
}

/* TC-BF866-U01/U04/U05/U08/U09/U10: patrol lifecycle, 0ms peek, cache hydration/corrupt, push */
static void test_bf866_patrol_cache_hydration_and_push(void)
{
  bf_test_db_fixture_st stFix;
  t866_push_cap_st stPush;
  bf_quota_info_st stQ;
  t866_quota_wait_st stW;
  char acCachePath[768];
  char acJson[1024];
  char *pcRaw = NULL;
  size_t uLen = 0u;
  int64 i64Now = bf_now_utc_ms();
  int64 i64Next = 0;
  uint32 u32I = 0u;

  memset(&stPush, 0, sizeof(stPush));
  {
    bf_svc_push_hooks_st stHooks = {t866__on_push, &stPush};
    BF_ASSERT(DM_OK == bf_test_db_fixture_open_ex(&stFix, "bf866_patrol", "bf866.db", DM_TRUE),
              "open fixture");
    BF_ASSERT(DM_OK == bf_svc_push_init(&stHooks), "push init");
    BF_ASSERT(DM_OK == bf_svc_push_sub_add_local_only(1ULL, (1u << T866_TOPIC_ACCT)), "sub acct");
  }
  BF_ASSERT(DM_OK == bf_svc_sched_init(DM_TRUE, 1u), "sched init");
  BF_ASSERT(DM_OK == bf_svc_usage_init(NULL), "usage init");
  dm_set_init_phase(DM_FALSE);

  /* 1. Seed valid quota_cache.json with 1 fresh (agy) + 1 stale >10m (codex) entry */
  (void)snprintf(acCachePath, sizeof(acCachePath), "%s/quota_cache.json", stFix.acDir);
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"schema_version\":1,\"saved_ms\":%lld,\"items\":["
                 "{\"vendor\":\"agy\",\"valid\":true,\"stale\":false,\"remaining_ratio\":0.82,"
                 "\"plan\":\"Pro\",\"data_source\":\"exact\",\"updated_ms\":%lld,"
                 "\"buckets\":[{\"group\":\"claude\",\"window\":\"5h\",\"remaining_ratio\":0.82,"
                 "\"reset_ms\":%lld}]},"
                 "{\"vendor\":\"codex\",\"valid\":true,\"stale\":false,\"remaining_ratio\":0.45,"
                 "\"plan\":\"Plus\",\"data_source\":\"exact\",\"updated_ms\":%lld,\"buckets\":[]}"
                 "]}",
                 (long long)i64Now, (long long)(i64Now - 60000LL), (long long)(i64Now + 3600000LL),
                 (long long)(i64Now - 700000LL));
  BF_ASSERT(DM_OK == dm_fs_write_atomic(acCachePath, acJson, strlen(acJson), 0600),
            "seed quota_cache.json");

  /* 2. Start patrol -> hydrates cache + arms M5 job */
  usage_quota_patrol_start(stFix.acDir, "dev_bf866_win");
  i64Next = usage_quota_patrol_next_ms();
  BF_ASSERT(i64Next > i64Now, "next_patrol_ms armed");

  /* 3. Pure 0ms read-only peek (20 calls): 0 in-flight, agy fresh, codex stale (not zeroed!) */
  for (u32I = 0u; u32I < 20u; u32I++)
  {
    memset(&stQ, 0, sizeof(stQ));
    BF_ASSERT(DM_OK == usage_quota_peek_cache("agy", &stQ), "peek agy");
    BF_ASSERT(DM_TRUE == stQ.bValid, "agy valid");
    BF_ASSERT(DM_FALSE == stQ.bStale, "agy fresh within 600s");
    BF_ASSERT(DM_FALSE == stQ.bInFlight, "agy 0 auto-kick");
    BF_ASSERT(fabs(stQ.dRemainingRatio - 0.82) < 1e-6, "agy ratio 0.82");
    BF_ASSERT(1u == stQ.u32BucketCount, "agy 1 bucket hydrated");
    BF_ASSERT(stQ.i64NextPatrolMs == i64Next, "next_patrol_ms populated");
  }

  memset(&stQ, 0, sizeof(stQ));
  BF_ASSERT(DM_OK == usage_quota_peek_cache("codex", &stQ), "peek codex");
  BF_ASSERT(DM_TRUE == stQ.bValid, "codex valid");
  BF_ASSERT(DM_TRUE == stQ.bStale, "codex >600s marked stale");
  BF_ASSERT(DM_FALSE == stQ.bInFlight, "codex 0 auto-kick");
  BF_ASSERT(fabs(stQ.dRemainingRatio - 0.45) < 1e-6, "codex ratio preserved (never zeroed)");

  /* 4. Non-force usage_quota_get(force=false) MUST stay pure sync 0ms cache read */
  memset(&stW, 0, sizeof(stW));
  BF_ASSERT(DM_OK == usage_quota_get("agy", DM_FALSE, t866__on_quota, &stW), "get force=false");
  BF_ASSERT(DM_TRUE == stW.bDone, "force=false completed synchronously");
  BF_ASSERT(DM_FALSE == stW.stInfo.bInFlight, "force=false 0 probe");

  /* 5. Verify 9-min freshness skip via quota__patrol_trigger_vendor (TC-BF866-U03) */
  {
    bool_t bReady = DM_FALSE;
    bool_t bSkipped = DM_FALSE;
    int iPatRc = quota__patrol_trigger_vendor("agy", i64Now, &bReady, &bSkipped);
    if (DM_TRUE == bReady)
    {
      BF_ASSERT(DM_OK == iPatRc && DM_TRUE == bSkipped,
                "ready agy refreshed <9m ago MUST be skipped");
    }
  }

  /* 6. Exhausted hook persists quota_cache.json & emits BF_TOPIC_ACCT acct.quota.updated */
  stPush.u32Count = 0u;
  usage_quota_on_exhausted("codex");
  t866__drain_loop(30u);
  BF_ASSERT(stPush.u32Count >= 1u, "BF_TOPIC_ACCT push emitted");
  BF_ASSERT(NULL != strstr(stPush.acLastJson, "\"event\":\"acct.quota.updated\""),
            "event == acct.quota.updated");
  BF_ASSERT(NULL != strstr(stPush.acLastJson, "\"device_id\":\"dev_bf866_win\""),
            "push carries device_id");
  BF_ASSERT(NULL != strstr(stPush.acLastJson, "\"data_source\":\"exhausted\""),
            "push carries exhausted");
  BF_ASSERT(DM_OK == dm_fs_read_file(acCachePath, 65536u, &pcRaw, &uLen), "re-read saved cache");
  BF_ASSERT(NULL != strstr(pcRaw, "\"exhausted\""), "saved cache updated on disk");
  BF_ASSERT(NULL == strstr(pcRaw, "Bearer") && NULL == strstr(pcRaw, "sk-"), "0 secrets in cache");
  dm_free(pcRaw);

  /* 6. BF-836 account switch reset wipes cache & stops patrol; corrupt file self-heals */
  usage_quota_reset();
  BF_ASSERT(0 == usage_quota_patrol_next_ms(), "patrol stopped on reset");
  memset(&stQ, 0, sizeof(stQ));
  BF_ASSERT(DM_OK == usage_quota_peek_cache("agy", &stQ), "peek after reset");
  BF_ASSERT(DM_FALSE == stQ.bValid, "account A data cleared after reset");

  BF_ASSERT(DM_OK == dm_fs_write_atomic(acCachePath, "{bad json", 9u, 0600), "write corrupt json");
  usage_quota_patrol_start(stFix.acDir, "dev_bf866_acct_b");
  BF_ASSERT(usage_quota_patrol_next_ms() > 0, "patrol armed despite corrupt cache");
  memset(&stQ, 0, sizeof(stQ));
  BF_ASSERT(DM_OK == usage_quota_peek_cache("agy", &stQ), "peek after corrupt ok");
  BF_ASSERT(DM_FALSE == stQ.bValid, "corrupt cache ignored cleanly");

  bf_svc_usage_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  bf_test_db_fixture_close(&stFix);
  t866__drain_loop(10u);
  printf("  [PASS] BF-866 patrol lifecycle, 0ms peek, 0600 cache hydration/corrupt & push\n");
}

/* TC-BF866-U05/U12/U13: 4875 SQL aggregation (by_model/by_project/by_bot/hourly/cache_hit) */
static void test_bf866_usage_sql_aggregation_full(void)
{
  bf_test_db_fixture_st stFix;
  bf_usage_turn_in_st stIn;
  t866_usage_wait_st stQry;
  bf_quota_info_st stPeek;
  int iPend = 0;
  int64 i64Now = bf_now_utc_ms();
  uint32 u32I = 0u;
  int64 i64ExpectIn = 0;
  int64 i64ExpectOut = 0;
  int64 i64ExpectCr = 0;
  int64 i64ExpectCc = 0;
  int64 i64ExpectRs = 0;
  double dExpectHit = 0.0;

  BF_ASSERT(DM_OK == bf_test_db_fixture_open_ex(&stFix, "bf866_sql", "bf866_sql.db", DM_TRUE),
            "open sql fixture");
  BF_ASSERT(DM_OK == bf_svc_push_init(NULL), "push init");
  BF_ASSERT(DM_OK == bf_svc_sched_init(DM_TRUE, 1u), "sched init");
  BF_ASSERT(DM_OK == bf_svc_usage_init(NULL), "usage init");
  dm_set_init_phase(DM_FALSE);

  /* Hydrate fresh agy quota to verify usage_record_turn_async does NOT dirty it (U05) */
  {
    bf_quota_info_st stSeed;
    memset(&stSeed, 0, sizeof(stSeed));
    bf_str_copy(stSeed.acVendor, sizeof(stSeed.acVendor), "agy");
    stSeed.bValid = DM_TRUE;
    stSeed.bStale = DM_FALSE;
    stSeed.dRemainingRatio = 0.77;
    stSeed.i64UpdatedMs = i64Now - 30000LL;
    bf_str_copy(stSeed.acDataSource, sizeof(stSeed.acDataSource), "exact");
    quota__slot_hydrate(&stSeed);
  }

  /* Insert 30 turns across 2 projects, 3 bots, 3 vendors, 4 models */
  for (u32I = 0u; u32I < 30u; u32I++)
  {
    const char *apcV[3] = {"agy", "codex", "claude"};
    const char *apcM[4] = {"gemini-4-neon", "gpt-5.4", "claude-sonnet-4", "gemini-4-flash"};
    int64 i64In = 1000LL + (int64)(u32I * 100u);
    int64 i64Out = 200LL + (int64)(u32I * 10u);
    int64 i64Cr = 3000LL;
    int64 i64Cc = 500LL;
    int64 i64Rs = 100LL;

    memset(&stIn, 0, sizeof(stIn));
    stIn.i64TurnID = (int64)(u32I + 1u);
    stIn.i64ProjID = (0u == (u32I % 2u)) ? 10 : 20;
    stIn.i64ConvID = 100 + (int64)(u32I % 3u);
    stIn.i64BotID = (int64)(1 + (u32I % 3u));
    stIn.pcDeviceID = "dev_sql";
    stIn.pcVendor = apcV[u32I % 3u];
    stIn.pcModel = apcM[u32I % 4u];
    stIn.i64RawInputTokens = i64In;
    stIn.i64RawOutputTokens = i64Out;
    stIn.i64RawCacheReadTokens = i64Cr;
    stIn.i64RawCacheCreateTokens = i64Cc;
    stIn.i64RawReasoningTokens = i64Rs;
    stIn.dUpstreamCostUsd = 0.05;
    stIn.bAlreadyNormalized = DM_TRUE;
    iPend++;
    BF_ASSERT(DM_OK == usage_record_turn_async(&stIn, t866__on_usage_op, &iPend), "record turn");
    i64ExpectIn += i64In;
    i64ExpectOut += i64Out;
    i64ExpectCr += i64Cr;
    i64ExpectCc += i64Cc;
    i64ExpectRs += i64Rs;
  }
  {
    uint64 u64End = dm_hrtime() + (5000ULL * 1000000ULL);
    while ((iPend > 0) && (dm_hrtime() < u64End))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      dm_sleep(2u);
    }
  }
  BF_ASSERT(0 == iPend, "all 30 turns committed");

  /* Verify U05: turn recording did NOT dirty or kick agy quota */
  memset(&stPeek, 0, sizeof(stPeek));
  BF_ASSERT(DM_OK == usage_quota_peek_cache("agy", &stPeek), "peek agy after turns");
  BF_ASSERT(DM_TRUE == stPeek.bValid && DM_FALSE == stPeek.bStale && DM_FALSE == stPeek.bInFlight,
            "agy remains fresh & 0 auto-kick after turn recording");

  /* Query with limit=5 (truncated turns) -> SQL aggregates MUST cover all 30 rows! */
  memset(&stQry, 0, sizeof(stQry));
  BF_ASSERT(DM_OK == usage_query_turns(0, NULL, 0, 480, 5u, t866__on_usage_query, &stQry),
            "query turns");
  t866__pump_until(&stQry.bDone, 5000u);
  BF_ASSERT(DM_TRUE == stQry.bDone && DM_OK == stQry.iRc, "query done ok");
  BF_ASSERT(5u == stQry.u32Rows, "turns truncated to limit=5");
  BF_ASSERT(30 == stQry.stSum.i64RowCount, "summary covers all 30 rows");
  BF_ASSERT(stQry.stSum.i64InputTokens == i64ExpectIn, "input sum exact");
  BF_ASSERT(stQry.stSum.i64OutputTokens == i64ExpectOut, "output sum exact");
  BF_ASSERT(stQry.stSum.i64TotalTokens ==
                (i64ExpectIn + i64ExpectOut + i64ExpectCr + i64ExpectCc + i64ExpectRs),
            "total_tokens exact");
  BF_ASSERT(stQry.stSum.i64EffectiveBilledTokens ==
                (i64ExpectIn + i64ExpectOut + i64ExpectCc + i64ExpectRs),
            "effective_billed_tokens exact");
  dExpectHit = (double)i64ExpectCr / (double)(i64ExpectIn + i64ExpectCr + i64ExpectCc);
  BF_ASSERT(fabs(stQry.stSum.dCacheHitRatio - dExpectHit) < 1e-6, "cache_hit_ratio exact");
  BF_ASSERT(fabs(stQry.stSum.dCacheHitPct - (dExpectHit * 100.0)) < 1e-4, "cache_hit_pct exact");
  BF_ASSERT(24u == stQry.u32Hourly, "hourly_buckets has 24 slots");
  BF_ASSERT(3u == stQry.u32Vendors, "3 vendors aggregated");
  BF_ASSERT(4u == stQry.u32Models, "4 models aggregated");
  BF_ASSERT(2u == stQry.u32Projects, "2 projects aggregated");
  BF_ASSERT(3u == stQry.u32Bots, "3 bots aggregated");
  BF_ASSERT(stQry.astModels[0].i64TotalTokens >= stQry.astModels[1].i64TotalTokens,
            "by_model sorted DESC");
  BF_ASSERT(stQry.astProjs[0].i64TotalTokens >= stQry.astProjs[1].i64TotalTokens,
            "by_project sorted DESC");
  BF_ASSERT(stQry.astBots[0].i64TotalTokens >= stQry.astBots[1].i64TotalTokens,
            "by_bot sorted DESC");

  /* Empty filter -> 0 NaN/Inf, 24 zero hourly slots */
  memset(&stQry, 0, sizeof(stQry));
  BF_ASSERT(DM_OK == usage_query_turns(9999, NULL, 0, 0, 10u, t866__on_usage_query, &stQry),
            "query empty proj");
  t866__pump_until(&stQry.bDone, 5000u);
  BF_ASSERT(DM_TRUE == stQry.bDone && DM_OK == stQry.iRc, "empty query ok");
  BF_ASSERT(0 == stQry.stSum.i64RowCount && fabs(stQry.stSum.dCacheHitRatio) < 1e-9,
            "empty summary zero");
  BF_ASSERT(24u == stQry.u32Hourly, "empty hourly still 24 slots");

  /* BF-1110: Filtered parity checks across proj, vendor, since, and combined filters */
  {
    int64 i64Proj10Rows = 0, i64Proj10In = 0;
    int64 i64ClaudeRows = 0, i64ClaudeIn = 0;
    int64 i64ComboRows = 0, i64ComboIn = 0;
    int64 i64SinceCut = bf_now_utc_ms() - 3600000LL;
    uint32 u32K = 0u;
    for (u32K = 0u; u32K < 30u; u32K++)
    {
      int64 i64P = (0u == (u32K % 2u)) ? 10 : 20;
      int64 i64In = 1000LL + (int64)(u32K * 100u);
      if (10 == i64P)
      {
        i64Proj10Rows++;
        i64Proj10In += i64In;
      }
      if (2u == (u32K % 3u))
      {
        i64ClaudeRows++;
        i64ClaudeIn += i64In;
        if (10 == i64P)
        {
          i64ComboRows++;
          i64ComboIn += i64In;
        }
      }
    }

    /* 1) proj_id=10 only */
    memset(&stQry, 0, sizeof(stQry));
    BF_ASSERT(DM_OK == usage_query_turns(10, NULL, 0, 480, 50u, t866__on_usage_query, &stQry),
              "query proj=10");
    t866__pump_until(&stQry.bDone, 5000u);
    BF_ASSERT(DM_TRUE == stQry.bDone && DM_OK == stQry.iRc, "proj=10 ok");
    BF_ASSERT(stQry.stSum.i64RowCount == i64Proj10Rows && stQry.stSum.i64InputTokens == i64Proj10In,
              "proj=10 summary exact");
    BF_ASSERT(1u == stQry.u32Projects && 10 == stQry.astProjs[0].i64ProjID, "proj=10 bucket exact");

    /* 2) vendor='claude' only */
    memset(&stQry, 0, sizeof(stQry));
    BF_ASSERT(DM_OK == usage_query_turns(0, "claude", 0, 480, 50u, t866__on_usage_query, &stQry),
              "query vendor=claude");
    t866__pump_until(&stQry.bDone, 5000u);
    BF_ASSERT(DM_TRUE == stQry.bDone && DM_OK == stQry.iRc, "vendor=claude ok");
    BF_ASSERT(stQry.stSum.i64RowCount == i64ClaudeRows && stQry.stSum.i64InputTokens == i64ClaudeIn,
              "vendor=claude summary exact");
    BF_ASSERT(1u == stQry.u32Vendors && 0 == strcmp(stQry.astVendors[0].acVendor, "claude"),
              "vendor=claude bucket exact");

    /* 3) since-only */
    memset(&stQry, 0, sizeof(stQry));
    BF_ASSERT(DM_OK ==
                  usage_query_turns(0, NULL, i64SinceCut, 480, 50u, t866__on_usage_query, &stQry),
              "query since-only");
    t866__pump_until(&stQry.bDone, 5000u);
    BF_ASSERT(DM_TRUE == stQry.bDone && DM_OK == stQry.iRc, "since-only ok");
    BF_ASSERT(30 == stQry.stSum.i64RowCount && 30u == stQry.u32Rows, "since-only covers all 30");

    /* 4) combined proj=10 + vendor='claude' + since */
    memset(&stQry, 0, sizeof(stQry));
    BF_ASSERT(DM_OK == usage_query_turns(10, "claude", i64SinceCut, 480, 50u, t866__on_usage_query,
                                         &stQry),
              "query combo");
    t866__pump_until(&stQry.bDone, 5000u);
    BF_ASSERT(DM_TRUE == stQry.bDone && DM_OK == stQry.iRc, "combo ok");
    BF_ASSERT(stQry.stSum.i64RowCount == i64ComboRows && stQry.stSum.i64InputTokens == i64ComboIn,
              "combo summary exact");
    BF_ASSERT(stQry.u32Rows == (uint32)i64ComboRows && 24u == stQry.u32Hourly,
              "combo rows & hourly exact");
  }

  bf_svc_usage_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  bf_test_db_fixture_close(&stFix);
  t866__drain_loop(10u);
  printf("  [PASS] BF-866 4875 full SQL aggregation (daily/hourly/vendor/model/proj/bot)\n");
}

typedef struct t1110_eqp_req
{
  const char *pcSql;
  const char *pcExpectIdx;
  bool_t bDone;
  bool_t bMatched;
  bool_t bHadPlainScan;
  char acPlan[512];
} t1110_eqp_req_st;

static int t1110__eqp_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  t1110_eqp_req_st *pstR = (t1110_eqp_req_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  char acEqp[768];
  size_t uPos = 0u;

  (void)snprintf(acEqp, sizeof(acEqp), "EXPLAIN QUERY PLAN %s", pstR->pcSql);
  if (DM_OK != dm_db_prep(pstDb, acEqp, &pstS))
  {
    return DM_IO;
  }
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcDet = dm_db_col_text(pstS, 3);
    if (NULL != pcDet)
    {
      int iN = snprintf(pstR->acPlan + uPos, sizeof(pstR->acPlan) - uPos, "%s%s",
                        (uPos > 0u) ? " | " : "", pcDet);
      if ((iN > 0) && (((size_t)iN) < (sizeof(pstR->acPlan) - uPos)))
      {
        uPos += (size_t)iN;
      }
      if ((NULL != strstr(pcDet, "USING ")) && (NULL != strstr(pcDet, pstR->pcExpectIdx)))
      {
        pstR->bMatched = DM_TRUE;
      }
      if ((NULL != strstr(pcDet, "SCAN acct_usage")) && (NULL == strstr(pcDet, "USING ")))
      {
        pstR->bHadPlainScan = DM_TRUE;
      }
    }
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static void t1110__eqp_done(dm_in int iRc, dm_io void *pvUser)
{
  t1110_eqp_req_st *pstR = (t1110_eqp_req_st *)pvUser;
  (void)iRc;
  pstR->bDone = DM_TRUE;
}

static void test_bf1110_usage_query_explain_index_plans(void)
{
  static const struct
  {
    const char *pcSql;
    const char *pcExpectIdx;
  } s_astCases[] = {
      {"SELECT COUNT(*), COALESCE(SUM(input_tokens), 0) FROM acct_usage WHERE proj_id=?1;",
       "idx_acct_usage_proj_time"},
      {"SELECT COUNT(*), COALESCE(SUM(input_tokens), 0) FROM acct_usage WHERE vendor=?1;",
       "idx_acct_usage_vendor_time"},
      {"SELECT COUNT(*), COALESCE(SUM(input_tokens), 0) FROM acct_usage WHERE created_ms >= ?1;",
       "idx_acct_usage_time"},
      {"SELECT COUNT(*), COALESCE(SUM(input_tokens), 0) FROM acct_usage "
       "WHERE proj_id=?1 AND created_ms >= ?2;",
       "idx_acct_usage_proj_time"},
      {"SELECT COUNT(*), COALESCE(SUM(input_tokens), 0) FROM acct_usage "
       "WHERE vendor=?1 AND created_ms >= ?2;",
       "idx_acct_usage_vendor_time"},
      {"SELECT CAST(strftime('%H', (created_ms + ?4) / 1000.0, 'unixepoch') AS INTEGER) AS h, "
       "COUNT(*), COALESCE(SUM(input_tokens), 0) FROM acct_usage "
       "WHERE proj_id=?1 AND created_ms >= ?2 AND created_ms < ?3 GROUP BY h ORDER BY h ASC;",
       "idx_acct_usage_proj_time"},
      {"SELECT CAST(strftime('%H', (created_ms + ?4) / 1000.0, 'unixepoch') AS INTEGER) AS h, "
       "COUNT(*), COALESCE(SUM(input_tokens), 0) FROM acct_usage "
       "WHERE vendor=?1 AND created_ms >= ?2 AND created_ms < ?3 GROUP BY h ORDER BY h ASC;",
       "idx_acct_usage_vendor_time"},
      {"SELECT CAST(strftime('%H', (created_ms + ?3) / 1000.0, 'unixepoch') AS INTEGER) AS h, "
       "COUNT(*), COALESCE(SUM(input_tokens), 0) FROM acct_usage "
       "WHERE created_ms >= ?1 AND created_ms < ?2 GROUP BY h ORDER BY h ASC;",
       "idx_acct_usage_time"},
  };
  bf_test_db_fixture_st stFix;
  size_t uI = 0u;

  BF_ASSERT(DM_OK == bf_test_db_fixture_open_ex(&stFix, "bf1110_eqp", "bf1110_eqp.db", DM_TRUE),
            "open eqp db");
  BF_ASSERT(DM_OK == bf_svc_push_init(NULL), "push init for eqp");
  BF_ASSERT(DM_OK == bf_svc_sched_init(DM_TRUE, 1u), "sched init for eqp");
  BF_ASSERT(DM_OK == bf_svc_usage_init(NULL), "usage init for eqp");
  dm_set_init_phase(DM_FALSE);

  for (uI = 0u; uI < (sizeof(s_astCases) / sizeof(s_astCases[0])); uI++)
  {
    t1110_eqp_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.pcSql = s_astCases[uI].pcSql;
    stReq.pcExpectIdx = s_astCases[uI].pcExpectIdx;
    BF_ASSERT(DM_OK == dm_db_submit(t1110__eqp_db, t1110__eqp_done, &stReq), "submit eqp");
    t866__pump_until(&stReq.bDone, 5000u);
    BF_ASSERT(DM_TRUE == stReq.bDone, "eqp done");
    BF_ASSERT(DM_TRUE == stReq.bMatched, stReq.acPlan);
    BF_ASSERT(DM_FALSE == stReq.bHadPlainScan, stReq.acPlan);
  }

  bf_svc_usage_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  bf_test_db_fixture_close(&stFix);
  t866__drain_loop(10u);
  printf("  [PASS] BF-1110 EXPLAIN QUERY PLAN uses idx_acct_usage_* across all 8 filter shapes\n");
}

int main(void)
{
  size_t uLeaked = 0u;

  dm_mem_tag_init();
  dm_set_loop_thread();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  test_bf866_patrol_cache_hydration_and_push();
  test_bf866_usage_sql_aggregation_full();
  test_bf1110_usage_query_explain_index_plans();

  (void)dm_loop_close(dm_default_loop());
  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] test_bf866_quota_patrol_and_usage_sql leaked %zu bytes\n", uLeaked);
    return 1;
  }
  printf("[test_bf866_quota_patrol_and_usage_sql] ALL PASSED (dm_mem_leaked_bytes == 0)\n");
  return 0;
}
