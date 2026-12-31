/**
 * @file    test_bf766_codex_quota_and_exhausted.c
 * @brief   BF-766: Codex Plus (5h+7d) vs Pro/10x/20x/50x (no 5h, weekly/overall only)
 *          quota window parsing & immediate QUOTA_EXHAUSTED cache invalidation + forced refresh.
 */

#include "svc/usage/bf_svc_usage_ext.h"

#include <dm.h>
#include <dm/db.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/fs_util.h>
#include <dm/mem.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

static int g_iFails = 0;

#define BF_ASSERT(cond, msg)                                                                       \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg));                            \
      g_iFails++;                                                                                  \
      return;                                                                                      \
    }                                                                                              \
  } while (0)

#if !defined(_WIN32)
typedef struct t766_op_wait
{
  bool_t bDone;
  int iRc;
} t766_op_wait_st;

typedef struct t766_quota_wait
{
  bool_t bDone;
  int iRc;
  bf_quota_info_st stInfo;
} t766_quota_wait_st;

static void t766__on_op_done(dm_in int iRc, dm_io void *pvUser)
{
  t766_op_wait_st *pstW = (t766_op_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->bDone = DM_TRUE;
}

static void t766__on_quota_done(dm_in int iRc, dm_in const bf_quota_info_st *pstQ,
                                dm_io void *pvUser)
{
  t766_quota_wait_st *pstW = (t766_quota_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstQ)
  {
    pstW->stInfo = *pstQ;
  }
  pstW->bDone = DM_TRUE;
}

static bool_t t766__pump_until(dm_in const bool_t *pbFlag, dm_in uint32 u32MaxMs)
{
  uint64 u64Deadline = dm_hrtime() + ((uint64)u32MaxMs * 1000000ULL);
  while ((DM_FALSE == *pbFlag) && (dm_hrtime() < u64Deadline))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(5u);
  }
  return *pbFlag;
}
#endif

static void test_codex_plus_5h_and_7d(void)
{
  const char *pcJson =
      "{\"id\":2,\"result\":{\"rateLimits\":{\"planType\":\"plus\","
      "\"primary\":{\"usedPercent\":25,\"windowDurationMins\":300,\"resetsAt\":1796600000},"
      "\"secondary\":{\"usedPercent\":40,\"windowDurationMins\":10080,\"resetsAt\":1797000000}}}}";
  bf_quota_info_st stQ;

  BF_ASSERT(DM_OK == usage_quota_parse_codex_app_server_json(pcJson, strlen(pcJson), &stQ),
            "Plus JSON must parse");
  BF_ASSERT(DM_TRUE == stQ.bValid, "Plus valid");
  BF_ASSERT(0 == strcmp(stQ.acPlan, "plus"), "plan == plus");
  BF_ASSERT(2u == stQ.u32BucketCount, "Plus has 2 buckets (5h + 7d)");
  BF_ASSERT(0 == strcmp(stQ.astBuckets[0].acWindow, "5h"), "bucket0 == 5h");
  BF_ASSERT(fabs(stQ.astBuckets[0].dRemainingRatio - 0.75) < 1e-6, "bucket0 remain 0.75");
  BF_ASSERT(0 == strcmp(stQ.astBuckets[1].acWindow, "7d"), "bucket1 == 7d");
  BF_ASSERT(fabs(stQ.astBuckets[1].dRemainingRatio - 0.60) < 1e-6, "bucket1 remain 0.60");
  BF_ASSERT(fabs(stQ.dRemainingRatio - 0.60) < 1e-6, "summary min remain 0.60");
  BF_ASSERT(1796600000000LL == stQ.i64ResetMs, "earliest reset normalized to ms");
}

static void test_codex_pro_10x_20x_50x_no_5h(void)
{
  const char *pcProNullPrimary =
      "{\"id\":2,\"result\":{\"rate_limits\":{\"plan_type\":\"pro\","
      "\"primary\":null,"
      "\"secondary\":{\"used_percent\":35,\"window_minutes\":10080,\"resets_at\":1797100000}}}}";
  const char *pcPro20xWithDummy5h =
      "{\"id\":2,\"result\":{\"rateLimits\":{\"planType\":\"pro_20x\","
      "\"primary\":{\"usedPercent\":90,\"windowDurationMins\":300,\"resetsAt\":1796600000},"
      "\"secondary\":{\"usedPercent\":25,\"windowDurationMins\":10080,\"resetsAt\":1797200000}}}}";
  const char *pc10xNoMins =
      "{\"id\":2,\"result\":{\"rate_limits\":{\"plan_type\":\"10x\","
      "\"primary\":{\"used_percent\":40,\"resets_at\":1797300000},\"secondary\":null}}}";
  const char *pc50xWeekly =
      "{\"id\":2,\"result\":{\"rateLimits\":{\"planType\":\"50x\","
      "\"primary\":{\"usedPercent\":10,\"windowDurationMins\":10080,\"resetsAt\":1797400000},"
      "\"secondary\":null}}}";
  bf_quota_info_st stQ;

  BF_ASSERT(DM_OK == usage_quota_parse_codex_app_server_json(pcProNullPrimary,
                                                             strlen(pcProNullPrimary), &stQ),
            "Pro null primary snake_case must parse");
  BF_ASSERT(1u == stQ.u32BucketCount, "Pro emits 1 bucket only");
  BF_ASSERT(0 == strcmp(stQ.acPlan, "pro"), "plan == pro");
  BF_ASSERT(0 == strcmp(stQ.astBuckets[0].acWindow, "7d"), "Pro bucket is 7d (no 5h)");
  BF_ASSERT(fabs(stQ.dRemainingRatio - 0.65) < 1e-6, "Pro remaining 0.65");

  BF_ASSERT(DM_OK == usage_quota_parse_codex_app_server_json(pcPro20xWithDummy5h,
                                                             strlen(pcPro20xWithDummy5h), &stQ),
            "Pro 20x must parse");
  BF_ASSERT(1u == stQ.u32BucketCount, "Pro 20x must drop 5h slot");
  BF_ASSERT(0 == strcmp(stQ.acPlan, "pro_20x"), "plan == pro_20x");
  BF_ASSERT(0 == strcmp(stQ.astBuckets[0].acWindow, "7d"), "Pro 20x bucket is 7d");
  BF_ASSERT(fabs(stQ.dRemainingRatio - 0.75) < 1e-6, "Pro 20x summary from 7d (0.75)");

  BF_ASSERT(DM_OK ==
                usage_quota_parse_codex_app_server_json(pc10xNoMins, strlen(pc10xNoMins), &stQ),
            "10x overall must parse");
  BF_ASSERT(1u == stQ.u32BucketCount, "10x emits 1 bucket");
  BF_ASSERT(0 == strcmp(stQ.acPlan, "10x"), "plan == 10x");
  BF_ASSERT(0 == strcmp(stQ.astBuckets[0].acWindow, "overall"), "10x window == overall (no 5h)");
  BF_ASSERT(fabs(stQ.dRemainingRatio - 0.60) < 1e-6, "10x remaining 0.60");

  BF_ASSERT(DM_OK ==
                usage_quota_parse_codex_app_server_json(pc50xWeekly, strlen(pc50xWeekly), &stQ),
            "50x weekly must parse");
  BF_ASSERT(1u == stQ.u32BucketCount, "50x emits 1 bucket");
  BF_ASSERT(0 == strcmp(stQ.acPlan, "50x"), "plan == 50x");
  BF_ASSERT(0 == strcmp(stQ.astBuckets[0].acWindow, "7d"), "50x window == 7d");
  BF_ASSERT(fabs(stQ.dRemainingRatio - 0.90) < 1e-6, "50x remaining 0.90");
}

static void test_quota_exhausted_no_loop_safe(void)
{
  bf_quota_info_st stQ;

  usage_quota_reset();
  usage_quota_on_exhausted("codex");
  BF_ASSERT(DM_OK == usage_quota_peek_cache("codex", &stQ), "peek after exhausted ok");
  BF_ASSERT(DM_TRUE == stQ.bValid, "exhausted slot valid");
  BF_ASSERT(DM_TRUE == stQ.bStale, "exhausted slot marked stale");
  BF_ASSERT(fabs(stQ.dRemainingRatio) < 1e-9, "exhausted remaining == 0.0");
  BF_ASSERT(0 == strcmp(stQ.acDataSource, "exhausted"), "data_source == exhausted");
  usage_quota_reset();
}

#if !defined(_WIN32)
static void test_quota_exhausted_invalidates_warm_cache_and_refreshes(void)
{
  char acDir[256];
  char acDb[320];
  char acStateFile[320];
  char acScript[320];
  char acBody[1024];
  t766_op_wait_st stOp;
  t766_quota_wait_st stQw;
  bf_quota_info_st stPeek;
  uint64 u64Deadline = 0u;
  bool_t bRefreshed = DM_FALSE;

  BF_ASSERT(DM_OK == bf_test_db_fixture_make_dir("t766_quota", acDir, sizeof(acDir)),
            "mkdtemp quota");
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);
  (void)snprintf(acStateFile, sizeof(acStateFile), "%s/mock_resp.json", acDir);
  (void)snprintf(acScript, sizeof(acScript), "%s/mock_codex.sh", acDir);

  {
    const char *pcFull =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"rateLimits\":{\"planType\":\"pro\","
        "\"primary\":null,"
        "\"secondary\":{\"usedPercent\":0,\"windowDurationMins\":10080,\"resetsAt\":1797500000}}}}"
        "\n";
    BF_ASSERT(DM_OK == dm_fs_write_atomic(acStateFile, pcFull, strlen(pcFull), 0600),
              "write full resp");
  }
  (void)snprintf(acBody, sizeof(acBody),
                 "#!/bin/sh\n"
                 "while IFS= read -r line; do\n"
                 "  case \"$line\" in\n"
                 "    *'\"id\":1'*) printf '{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}\\n' ;;\n"
                 "    *'\"id\":2'*) cat \"%s\"; exit 0 ;;\n"
                 "  esac\n"
                 "done\n",
                 acStateFile);
  BF_ASSERT(DM_OK == dm_fs_write_atomic(acScript, acBody, strlen(acBody), 0700),
            "write mock codex");
  BF_ASSERT(0 == chmod(acScript, 0755), "chmod mock codex");

  dm_set_init_phase(DM_TRUE);
  BF_ASSERT(DM_OK == dm_db_open(acDb), "db open");
  BF_ASSERT(DM_OK == bf_svc_usage_init(NULL), "usage init");
  dm_set_init_phase(DM_FALSE);

  memset(&stOp, 0, sizeof(stOp));
  BF_ASSERT(DM_OK == catalog_cli_override_set("codex", acScript, t766__on_op_done, &stOp),
            "override set");
  BF_ASSERT(DM_TRUE == t766__pump_until(&stOp.bDone, 3000u) && (DM_OK == stOp.iRc),
            "override persisted");

  memset(&stQw, 0, sizeof(stQw));
  BF_ASSERT(DM_OK == usage_quota_get("codex", DM_TRUE, t766__on_quota_done, &stQw), "warm get");
  BF_ASSERT(DM_TRUE == t766__pump_until(&stQw.bDone, 5000u) && (DM_OK == stQw.iRc), "warm done");
  BF_ASSERT(DM_TRUE == stQw.stInfo.bValid, "warm valid");
  BF_ASSERT(fabs(stQw.stInfo.dRemainingRatio - 1.0) < 1e-6, "warm ratio 1.0");
  BF_ASSERT(1u == stQw.stInfo.u32BucketCount, "warm 1 bucket (7d)");
  BF_ASSERT(0 == strcmp(stQw.stInfo.astBuckets[0].acWindow, "7d"), "warm window 7d");

  {
    const char *pcEmpty =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"rateLimits\":{\"planType\":\"pro\","
        "\"primary\":null,"
        "\"secondary\":{\"usedPercent\":100,\"windowDurationMins\":10080,"
        "\"resetsAt\":1797600000}}}}\n";
    BF_ASSERT(DM_OK == dm_fs_write_atomic(acStateFile, pcEmpty, strlen(pcEmpty), 0600),
              "write exhausted resp");
  }
  usage_quota_on_exhausted("codex");

  memset(&stPeek, 0, sizeof(stPeek));
  BF_ASSERT(DM_OK == usage_quota_peek_cache("codex", &stPeek), "immediate peek ok");
  BF_ASSERT(DM_TRUE == stPeek.bValid, "immediate peek valid");
  BF_ASSERT(DM_TRUE == stPeek.bStale, "immediate peek stale");
  BF_ASSERT(fabs(stPeek.dRemainingRatio) < 1e-9, "immediate peek ratio == 0.0 (never stale 1.0!)");
  BF_ASSERT(1u == stPeek.u32BucketCount, "bucket preserved");
  BF_ASSERT(fabs(stPeek.astBuckets[0].dRemainingRatio) < 1e-9, "bucket ratio == 0.0");
  BF_ASSERT(0 == strcmp(stPeek.acDataSource, "exhausted"), "immediate data_source == exhausted");

  u64Deadline = dm_hrtime() + (5000ULL * 1000000ULL);
  while (dm_hrtime() < u64Deadline)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    memset(&stPeek, 0, sizeof(stPeek));
    if ((DM_OK == usage_quota_peek_cache("codex", &stPeek)) && (DM_FALSE == stPeek.bStale) &&
        (0 == strcmp(stPeek.acDataSource, "exact")))
    {
      bRefreshed = DM_TRUE;
      break;
    }
    dm_sleep(10u);
  }
  BF_ASSERT(DM_TRUE == bRefreshed, "forced refresh after QUOTA_EXHAUSTED must complete");
  BF_ASSERT(fabs(stPeek.dRemainingRatio) < 1e-9, "refreshed ratio == 0.0");
  BF_ASSERT(1u == stPeek.u32BucketCount && (0 == strcmp(stPeek.astBuckets[0].acWindow, "7d")),
            "refreshed Pro window == 7d (no 5h)");

  bf_svc_usage_fini();
  (void)dm_db_close();
  (void)dm_fs_rm_rf(acDir);
}

static void test_codex_quota_minimal_path_sibling_runtime(void)
{
  char acDir[256];
  char acBinDir[288];
  char acDb[320];
  char acRt[320];
  char acCodex[320];
  char acOldPath[4096];
  const char *pcOrigPath = getenv("PATH");
  bool_t bHadOrigPath = (NULL != pcOrigPath) ? DM_TRUE : DM_FALSE;
  t766_op_wait_st stOp;
  t766_quota_wait_st stQw;
  bool_t bGetOk = DM_FALSE;
  const char *pcRtBody = "#!/bin/sh\nexec /bin/sh \"$@\"\n";
  const char *pcCodexBody =
      "#!/usr/bin/env bf766_rt\n"
      "while IFS= read -r line; do\n"
      "  case \"$line\" in\n"
      "    *'\"id\":1'*) printf '{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}\\n' ;;\n"
      "    *'\"id\":2'*) printf '{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"rateLimits\":"
      "{\"planType\":\"pro\",\"primary\":null,\"secondary\":{\"usedPercent\":20,"
      "\"windowDurationMins\":10080,\"resetsAt\":1797700000}}}}\\n'; exit 0 ;;\n"
      "  esac\n"
      "done\n";

  memset(acOldPath, 0, sizeof(acOldPath));
  if (DM_TRUE == bHadOrigPath)
  {
    (void)snprintf(acOldPath, sizeof(acOldPath), "%s", pcOrigPath);
  }
  BF_ASSERT(DM_OK == bf_test_db_fixture_make_dir("t766_minpath", acDir, sizeof(acDir)),
            "mkdtemp minpath");
  (void)snprintf(acBinDir, sizeof(acBinDir), "%s/bin", acDir);
  (void)dm_fs_mkdir_p(acBinDir, 0700);
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);
  (void)snprintf(acRt, sizeof(acRt), "%s/bf766_rt", acBinDir);
  (void)snprintf(acCodex, sizeof(acCodex), "%s/codex", acBinDir);

  BF_ASSERT(DM_OK == dm_fs_write_atomic(acRt, pcRtBody, strlen(pcRtBody), 0700), "write rt");
  BF_ASSERT(0 == chmod(acRt, 0755), "chmod rt");
  BF_ASSERT(DM_OK == dm_fs_write_atomic(acCodex, pcCodexBody, strlen(pcCodexBody), 0700),
            "write codex");
  BF_ASSERT(0 == chmod(acCodex, 0755), "chmod codex");

  dm_set_init_phase(DM_TRUE);
  BF_ASSERT(DM_OK == dm_db_open(acDb), "minpath db open");
  BF_ASSERT(DM_OK == bf_svc_usage_init(NULL), "minpath usage init");
  dm_set_init_phase(DM_FALSE);

  memset(&stOp, 0, sizeof(stOp));
  BF_ASSERT(DM_OK == catalog_cli_override_set("codex", acCodex, t766__on_op_done, &stOp),
            "minpath override set");
  BF_ASSERT(DM_TRUE == t766__pump_until(&stOp.bDone, 3000u) && (DM_OK == stOp.iRc),
            "minpath override persisted");

  (void)setenv("PATH", "/usr/bin:/bin:/usr/sbin:/sbin", 1);
  memset(&stQw, 0, sizeof(stQw));
  if (DM_OK == usage_quota_get("codex", DM_TRUE, t766__on_quota_done, &stQw))
  {
    bGetOk = t766__pump_until(&stQw.bDone, 5000u);
  }
  if (DM_TRUE == bHadOrigPath)
  {
    (void)setenv("PATH", acOldPath, 1);
  }
  else
  {
    (void)unsetenv("PATH");
  }

  bf_svc_usage_fini();
  (void)dm_db_close();
  (void)dm_fs_rm_rf(acDir);

  BF_ASSERT(DM_TRUE == bGetOk && (DM_OK == stQw.iRc),
            "minimal PATH codex quota probe must succeed");
  BF_ASSERT(DM_TRUE == stQw.stInfo.bValid, "minimal PATH quota valid");
  BF_ASSERT(fabs(stQw.stInfo.dRemainingRatio - 0.80) < 1e-6, "minimal PATH remain 0.80");
  BF_ASSERT(1u == stQw.stInfo.u32BucketCount &&
                (0 == strcmp(stQw.stInfo.astBuckets[0].acWindow, "7d")),
            "minimal PATH Pro 7d bucket");
}

static void test_quota_exhausted_drops_stale_inflight_and_refreshes(void)
{
  char acDir[256];
  char acDb[320];
  char acCountFile[320];
  char acReadyFile[320];
  char acScript[320];
  char acBody[1400];
  char acCntBuf[32];
  t766_op_wait_st stOp;
  t766_quota_wait_st stQw1;
  bf_quota_info_st stPeek;
  uint64 u64Deadline = 0u;
  bool_t bInFlightReady = DM_FALSE;
  bool_t bPostRefreshed = DM_FALSE;
  int iRunCnt = 0;

  BF_ASSERT(DM_OK == bf_test_db_fixture_make_dir("t766_race", acDir, sizeof(acDir)),
            "mkdtemp race");
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);
  (void)snprintf(acCountFile, sizeof(acCountFile), "%s/count.txt", acDir);
  (void)snprintf(acReadyFile, sizeof(acReadyFile), "%s/inflight.ready", acDir);
  (void)snprintf(acScript, sizeof(acScript), "%s/mock_codex_race.sh", acDir);

  BF_ASSERT(DM_OK == dm_fs_write_atomic(acCountFile, "0\n", 2u, 0600), "init count");
  (void)snprintf(acBody, sizeof(acBody),
                 "#!/bin/sh\n"
                 "n=$(cat \"%s\" 2>/dev/null || echo 0)\n"
                 "n=$((n + 1))\n"
                 "printf '%%s\\n' \"$n\" > \"%s\"\n"
                 "while IFS= read -r line; do\n"
                 "  case \"$line\" in\n"
                 "    *'\"id\":1'*)\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}\\n'\n"
                 "      if [ \"$n\" -eq 1 ]; then : > \"%s\"; fi\n"
                 "      ;;\n"
                 "    *'\"id\":2'*)\n"
                 "      if [ \"$n\" -eq 1 ]; then\n"
                 "        sleep 0.25\n"
                 "        printf '{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"rateLimits\":"
                 "{\"planType\":\"pro\",\"primary\":null,\"secondary\":{\"usedPercent\":0,"
                 "\"windowDurationMins\":10080,\"resetsAt\":1797800000}}}}\\n'\n"
                 "      else\n"
                 "        printf '{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"rateLimits\":"
                 "{\"planType\":\"pro\",\"primary\":null,\"secondary\":{\"usedPercent\":100,"
                 "\"windowDurationMins\":10080,\"resetsAt\":1797900000}}}}\\n'\n"
                 "      fi\n"
                 "      exit 0\n"
                 "      ;;\n"
                 "  esac\n"
                 "done\n",
                 acCountFile, acCountFile, acReadyFile);
  BF_ASSERT(DM_OK == dm_fs_write_atomic(acScript, acBody, strlen(acBody), 0700), "write race mock");
  BF_ASSERT(0 == chmod(acScript, 0755), "chmod race mock");

  dm_set_init_phase(DM_TRUE);
  BF_ASSERT(DM_OK == dm_db_open(acDb), "race db open");
  BF_ASSERT(DM_OK == bf_svc_usage_init(NULL), "race usage init");
  dm_set_init_phase(DM_FALSE);

  memset(&stOp, 0, sizeof(stOp));
  BF_ASSERT(DM_OK == catalog_cli_override_set("codex", acScript, t766__on_op_done, &stOp),
            "race override set");
  BF_ASSERT(DM_TRUE == t766__pump_until(&stOp.bDone, 3000u) && (DM_OK == stOp.iRc),
            "race override persisted");

  memset(&stQw1, 0, sizeof(stQw1));
  BF_ASSERT(DM_OK == usage_quota_get("codex", DM_TRUE, t766__on_quota_done, &stQw1),
            "start pre-exhaustion inflight");
  u64Deadline = dm_hrtime() + (3000ULL * 1000000ULL);
  while (dm_hrtime() < u64Deadline)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    if (0 == access(acReadyFile, F_OK))
    {
      bInFlightReady = DM_TRUE;
      break;
    }
    dm_sleep(5u);
  }
  BF_ASSERT(DM_TRUE == bInFlightReady, "pre-exhaustion probe reached in-flight");

  usage_quota_on_exhausted("codex");
  BF_ASSERT(DM_TRUE == t766__pump_until(&stQw1.bDone, 5000u), "stale in-flight completed");
  BF_ASSERT(fabs(stQw1.stInfo.dRemainingRatio) < 1e-9, "stale full-quota waiter result dropped");
  BF_ASSERT(0 == strcmp(stQw1.stInfo.acDataSource, "exhausted"),
            "waiter sees exhausted instead of stale 1.0");

  u64Deadline = dm_hrtime() + (5000ULL * 1000000ULL);
  while (dm_hrtime() < u64Deadline)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    memset(&stPeek, 0, sizeof(stPeek));
    if (DM_OK == usage_quota_peek_cache("codex", &stPeek))
    {
      BF_ASSERT(fabs(stPeek.dRemainingRatio) < 1e-9, "ratio never reverts to stale 1.0");
      if ((DM_FALSE == stPeek.bStale) && (0 == strcmp(stPeek.acDataSource, "exact")))
      {
        bPostRefreshed = DM_TRUE;
        break;
      }
    }
    dm_sleep(10u);
  }
  BF_ASSERT(DM_TRUE == bPostRefreshed, "post-exhaustion fresh refresh must complete");
  {
    FILE *pf = fopen(acCountFile, "r");
    memset(acCntBuf, 0, sizeof(acCntBuf));
    if (NULL != pf)
    {
      if (NULL == fgets(acCntBuf, (int)sizeof(acCntBuf), pf))
      {
        acCntBuf[0] = '\0';
      }
      (void)fclose(pf);
      iRunCnt = atoi(acCntBuf);
    }
  }
  BF_ASSERT(2 == iRunCnt, "exactly 2 probes ran (stale dropped + fresh post-exhaustion)");

  bf_svc_usage_fini();
  (void)dm_db_close();
  (void)dm_fs_rm_rf(acDir);
}
static void t766__restore_env_var(dm_in const char *pcKey, dm_in bool_t bHad,
                                  dm_in const char *pcVal)
{
  if (DM_TRUE == bHad)
  {
    (void)setenv(pcKey, pcVal, 1);
  }
  else
  {
    (void)unsetenv(pcKey);
  }
}

static void t766__read_trimmed_file(dm_in const char *pcPath, dm_out char *pcBuf, dm_in size_t uCap)
{
  FILE *pf = NULL;
  size_t uLen = 0u;

  memset(pcBuf, 0, uCap);
  pf = fopen(pcPath, "r");
  if (NULL == pf)
  {
    return;
  }
  if (NULL != fgets(pcBuf, (int)uCap, pf))
  {
    uLen = strlen(pcBuf);
    while ((uLen > 0u) && (('\n' == pcBuf[uLen - 1u]) || ('\r' == pcBuf[uLen - 1u])))
    {
      pcBuf[--uLen] = '\0';
    }
  }
  (void)fclose(pf);
}

static void test_codex_quota_split_home_codex_home_and_crlf_guard(void)
{
  char acDir[256];
  char acEmptyHome[320];
  char acCodexHome[320];
  char acAuthFile[352];
  char acSeenFile[352];
  char acDb[320];
  char acScript[320];
  char acBody[1024];
  char acBadLf[384];
  char acBadCr[384];
  char acOldHome[512];
  char acOldCodexHome[512];
  const char *pcOrigHome = getenv("HOME");
  const char *pcOrigCodexHome = getenv("CODEX_HOME");
  bool_t bHadHome = (NULL != pcOrigHome) ? DM_TRUE : DM_FALSE;
  bool_t bHadCodexHome = (NULL != pcOrigCodexHome) ? DM_TRUE : DM_FALSE;
  t766_op_wait_st stOp;
  t766_quota_wait_st stQwOk;
  t766_quota_wait_st stQwLf;
  t766_quota_wait_st stQwCr;
  bool_t bOkDone = DM_FALSE;
  bool_t bLfDone = DM_FALSE;
  bool_t bCrDone = DM_FALSE;
  char acSeenOk[512];
  char acSeenLf[512];
  char acSeenCr[512];

  memset(acOldHome, 0, sizeof(acOldHome));
  memset(acOldCodexHome, 0, sizeof(acOldCodexHome));
  if (DM_TRUE == bHadHome)
  {
    (void)snprintf(acOldHome, sizeof(acOldHome), "%s", pcOrigHome);
  }
  if (DM_TRUE == bHadCodexHome)
  {
    (void)snprintf(acOldCodexHome, sizeof(acOldCodexHome), "%s", pcOrigCodexHome);
  }

  BF_ASSERT(DM_OK == bf_test_db_fixture_make_dir("t766_codex_home", acDir, sizeof(acDir)),
            "mkdtemp codex_home");
  (void)snprintf(acEmptyHome, sizeof(acEmptyHome), "%s/empty_home", acDir);
  (void)snprintf(acCodexHome, sizeof(acCodexHome), "%s/codex_home", acDir);
  (void)snprintf(acAuthFile, sizeof(acAuthFile), "%s/auth.json", acCodexHome);
  (void)snprintf(acSeenFile, sizeof(acSeenFile), "%s/seen_codex_home.txt", acDir);
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);
  (void)snprintf(acScript, sizeof(acScript), "%s/mock_codex_home.sh", acDir);

  (void)dm_fs_mkdir_p(acEmptyHome, 0700);
  (void)dm_fs_mkdir_p(acCodexHome, 0700);
  BF_ASSERT(DM_OK == dm_fs_write_atomic(acAuthFile, "{\"ok\":true}\n", 12u, 0600),
            "write split codex auth sentinel");

  (void)snprintf(acBody, sizeof(acBody),
                 "#!/bin/sh\n"
                 "printf '%%s\\n' \"${CODEX_HOME:-UNSET}\" > \"%s\"\n"
                 "while IFS= read -r line; do\n"
                 "  case \"$line\" in\n"
                 "    *'\"id\":1'*) printf '{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}\\n' ;;\n"
                 "    *'\"id\":2'*)\n"
                 "      if [ -n \"$CODEX_HOME\" ] && [ -f \"$CODEX_HOME/auth.json\" ] && "
                 "[ \"$CODEX_HOME\" != \"$HOME\" ]; then\n"
                 "        printf '{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"rateLimits\":"
                 "{\"planType\":\"pro\",\"primary\":null,\"secondary\":{\"usedPercent\":30,"
                 "\"windowDurationMins\":10080,\"resetsAt\":1798000000}}}}\\n'\n"
                 "        exit 0\n"
                 "      fi\n"
                 "      exit 1\n"
                 "      ;;\n"
                 "  esac\n"
                 "done\n",
                 acSeenFile);
  BF_ASSERT(DM_OK == dm_fs_write_atomic(acScript, acBody, strlen(acBody), 0700),
            "write split-home mock codex");
  BF_ASSERT(0 == chmod(acScript, 0755), "chmod split-home mock codex");

  dm_set_init_phase(DM_TRUE);
  BF_ASSERT(DM_OK == dm_db_open(acDb), "split-home db open");
  BF_ASSERT(DM_OK == bf_svc_usage_init(NULL), "split-home usage init");
  dm_set_init_phase(DM_FALSE);

  memset(&stOp, 0, sizeof(stOp));
  BF_ASSERT(DM_OK == catalog_cli_override_set("codex", acScript, t766__on_op_done, &stOp),
            "split-home override set");
  BF_ASSERT(DM_TRUE == t766__pump_until(&stOp.bDone, 3000u) && (DM_OK == stOp.iRc),
            "split-home override persisted");

  /* Case 1: split HOME (empty) + valid CODEX_HOME must forward CODEX_HOME and return valid=true */
  (void)setenv("HOME", acEmptyHome, 1);
  (void)setenv("CODEX_HOME", acCodexHome, 1);
  memset(&stQwOk, 0, sizeof(stQwOk));
  if (DM_OK == usage_quota_get("codex", DM_TRUE, t766__on_quota_done, &stQwOk))
  {
    bOkDone = t766__pump_until(&stQwOk.bDone, 5000u);
  }
  t766__read_trimmed_file(acSeenFile, acSeenOk, sizeof(acSeenOk));

  /* Case 2: LF injection in CODEX_HOME must be rejected (never forwarded to child) */
  usage_quota_reset();
  (void)snprintf(acBadLf, sizeof(acBadLf), "%s\nINJECTED=1", acCodexHome);
  (void)setenv("CODEX_HOME", acBadLf, 1);
  memset(&stQwLf, 0, sizeof(stQwLf));
  if (DM_OK == usage_quota_get("codex", DM_TRUE, t766__on_quota_done, &stQwLf))
  {
    bLfDone = t766__pump_until(&stQwLf.bDone, 5000u);
  }
  t766__read_trimmed_file(acSeenFile, acSeenLf, sizeof(acSeenLf));

  /* Case 3: CR injection in CODEX_HOME must be rejected (never forwarded to child) */
  usage_quota_reset();
  (void)snprintf(acBadCr, sizeof(acBadCr), "%s\rINJECTED=1", acCodexHome);
  (void)setenv("CODEX_HOME", acBadCr, 1);
  memset(&stQwCr, 0, sizeof(stQwCr));
  if (DM_OK == usage_quota_get("codex", DM_TRUE, t766__on_quota_done, &stQwCr))
  {
    bCrDone = t766__pump_until(&stQwCr.bDone, 5000u);
  }
  t766__read_trimmed_file(acSeenFile, acSeenCr, sizeof(acSeenCr));

  t766__restore_env_var("HOME", bHadHome, acOldHome);
  t766__restore_env_var("CODEX_HOME", bHadCodexHome, acOldCodexHome);

  bf_svc_usage_fini();
  (void)dm_db_close();
  (void)dm_fs_rm_rf(acDir);

  BF_ASSERT(DM_TRUE == bOkDone && (DM_OK == stQwOk.iRc),
            "split HOME + CODEX_HOME quota probe must succeed");
  BF_ASSERT(DM_TRUE == stQwOk.stInfo.bValid, "split HOME + CODEX_HOME quota valid=true");
  BF_ASSERT(1u == stQwOk.stInfo.u32BucketCount &&
                (0 == strcmp(stQwOk.stInfo.astBuckets[0].acWindow, "7d")),
            "split HOME + CODEX_HOME 7d bucket");
  BF_ASSERT(fabs(stQwOk.stInfo.dRemainingRatio - 0.70) < 1e-6, "split HOME remain 0.70");
  BF_ASSERT(0 == strcmp(acSeenOk, acCodexHome), "mock codex received exact CODEX_HOME");
  BF_ASSERT(DM_TRUE == bLfDone && (DM_FALSE == stQwLf.stInfo.bValid),
            "LF-injected CODEX_HOME must not produce valid quota");
  BF_ASSERT(0 == strcmp(acSeenLf, "UNSET"), "LF-injected CODEX_HOME stripped from child env");
  BF_ASSERT(DM_TRUE == bCrDone && (DM_FALSE == stQwCr.stInfo.bValid),
            "CR-injected CODEX_HOME must not produce valid quota");
  BF_ASSERT(0 == strcmp(acSeenCr, "UNSET"), "CR-injected CODEX_HOME stripped from child env");
}
#endif

int main(void)
{
  size_t uLeak = 0u;

  test_codex_plus_5h_and_7d();
  test_codex_pro_10x_20x_50x_no_5h();
  test_quota_exhausted_no_loop_safe();
#if !defined(_WIN32)
  test_quota_exhausted_invalidates_warm_cache_and_refreshes();
  test_codex_quota_minimal_path_sibling_runtime();
  test_quota_exhausted_drops_stale_inflight_and_refreshes();
  test_codex_quota_split_home_codex_home_and_crlf_guard();
#endif

  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    fprintf(stderr, "[FAIL] memory leak: %zu bytes\n", uLeak);
    g_iFails++;
  }
  if (0 != g_iFails)
  {
    fprintf(stderr, "[test_bf766_codex_quota_and_exhausted] FAILED (%d)\n", g_iFails);
    return 1;
  }
  printf("[test_bf766_codex_quota_and_exhausted] ALL PASS (leaked_bytes=0)\n");
  return 0;
}
