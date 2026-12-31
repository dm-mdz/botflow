/**
 ******************************************************************************
 * @file    test_bf794_acp_qwen_kimi.c
 * @brief   BF-794 Stage 2 Track A + GAP-B5 单元测试：
 *          - Qwen (/r/qwen/v1 + OPENAI/DASHSCOPE) & Kimi (/r/kimi/v1 + KIMI/MOONSHOT/OPENAI)
 *            以及 claude/codex/opencode/deepseek 前缀路由中转环境变量；
 *          - OpenCode 动态 <=7680B OPENCODE_CONFIG_CONTENT 合并、去重 acGuardEnv、
 *            成败双路径 dm_crypto_zero + dm_free_tag（0B 泄漏）；
 *          - 自动更新器显式三态（kimi=BF_ACP_UPD_NONE 双阻断、agy=NATIVE_CLI、qwen=NPM_GLOBAL）；
 *          - 遥测声明式 !bInputIncludesCache 缓存命中口径；
 *          - Catalog 运行期厂商容量（16u）与 6 家族模型前缀 + 默认窗口解析。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/fs_util.h>
#include <dm/mem.h>

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "common/bf_common_util.h"
#include "svc/usage/bf_catalog_gen.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_iFails = 0;

#define CHECK(cond, msg)                                                                           \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg));                            \
      g_iFails++;                                                                                  \
    }                                                                                              \
  } while (0)

static bool_t t794__has_env(dm_in const char *const *ppcEnv, dm_in uint32 u32Cnt,
                            dm_in const char *pcExact)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if ((NULL != ppcEnv[u32I]) && (0 == strcmp(ppcEnv[u32I], pcExact)))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void test_relay_env_qwen_kimi_and_prefix_routes(void)
{
  char aacBufs[BF_ACP_RELAY_ENV_MAX][640];
  const char *apcEnv[24];
  uint32 u32Cnt = 0u;
  const char *pcBase = "http://127.0.0.1:18765";
  const char *pcTok = "bfprx_unit_tok_794";
  bf_acp_spawn_cmd_st stCmd;
  const char *apcQwenArgs[1] = {"--acp"};

  /* 1. F1: qwen -> /r/qwen/v1 + OPENAI_API_KEY + DASHSCOPE_API_KEY + OPENAI_MODEL + --auth-type */
  memset(aacBufs, 0, sizeof(aacBufs));
  u32Cnt = 0u;
  bf_acp__append_relay_env("qwen", NULL, pcBase, pcTok, aacBufs, apcEnv, &u32Cnt);
  CHECK(4u == u32Cnt, "qwen default emits 4 relay env vars");
  CHECK(DM_TRUE ==
            t794__has_env(apcEnv, u32Cnt, "OPENAI_BASE_URL=http://127.0.0.1:18765/r/qwen/v1"),
        "qwen OPENAI_BASE_URL uses /r/qwen/v1");
  CHECK(DM_TRUE == t794__has_env(apcEnv, u32Cnt, "OPENAI_API_KEY=bfprx_unit_tok_794"),
        "qwen OPENAI_API_KEY");
  CHECK(DM_TRUE == t794__has_env(apcEnv, u32Cnt, "DASHSCOPE_API_KEY=bfprx_unit_tok_794"),
        "qwen DASHSCOPE_API_KEY");
  CHECK(DM_TRUE == t794__has_env(apcEnv, u32Cnt, "OPENAI_MODEL=qwen3.8-max"),
        "qwen default OPENAI_MODEL");

  memset(aacBufs, 0, sizeof(aacBufs));
  u32Cnt = 0u;
  bf_acp__append_relay_env("qwen", "qwen3-coder-plus", pcBase, pcTok, aacBufs, apcEnv, &u32Cnt);
  CHECK(DM_TRUE == t794__has_env(apcEnv, u32Cnt, "OPENAI_MODEL=qwen3-coder-plus"),
        "qwen custom OPENAI_MODEL");

  bf_acp__prepare_spawn_cmd("qwen", apcQwenArgs, 1u, &stCmd);
  bf_acp__append_relay_spawn_args("qwen", DM_FALSE, &stCmd);
  CHECK(1u == stCmd.u32ArgCount, "qwen without relay keeps default --acp only (OAuth preserved)");
  bf_acp__append_relay_spawn_args("qwen", DM_TRUE, &stCmd);
  CHECK(2u == stCmd.u32ArgCount, "qwen with relay appends --auth-type=openai");
  CHECK(0 == strcmp(stCmd.apcArgs[1], "--auth-type=openai"),
        "qwen relay arg is --auth-type=openai");
  bf_acp__append_relay_spawn_args("qwen", DM_TRUE, &stCmd);
  CHECK(2u == stCmd.u32ArgCount, "qwen relay --auth-type=openai append is idempotent");

  /* 2. F2: kimi -> 4 KIMI_MODEL_* (real kimi 2.11.0) + 5 legacy compat vars */
  memset(aacBufs, 0, sizeof(aacBufs));
  u32Cnt = 0u;
  bf_acp__append_relay_env("kimi", NULL, pcBase, pcTok, aacBufs, apcEnv, &u32Cnt);
  CHECK(9u == u32Cnt, "kimi emits 9 relay env vars (4 KIMI_MODEL_* + 5 legacy)");
  CHECK(DM_TRUE ==
            t794__has_env(apcEnv, u32Cnt, "KIMI_MODEL_BASE_URL=http://127.0.0.1:18765/r/kimi/v1"),
        "kimi KIMI_MODEL_BASE_URL uses /r/kimi/v1");
  CHECK(DM_TRUE == t794__has_env(apcEnv, u32Cnt, "KIMI_MODEL_API_KEY=bfprx_unit_tok_794"),
        "kimi KIMI_MODEL_API_KEY");
  CHECK(DM_TRUE == t794__has_env(apcEnv, u32Cnt, "KIMI_MODEL_NAME=kimi-k3.1-pro"),
        "kimi default KIMI_MODEL_NAME");
  CHECK(DM_TRUE == t794__has_env(apcEnv, u32Cnt, "KIMI_MODEL_PROVIDER_TYPE=kimi"),
        "kimi KIMI_MODEL_PROVIDER_TYPE=kimi");
  CHECK(DM_TRUE == t794__has_env(apcEnv, u32Cnt, "KIMI_BASE_URL=http://127.0.0.1:18765/r/kimi/v1"),
        "kimi legacy KIMI_BASE_URL uses /r/kimi/v1");
  CHECK(DM_TRUE == t794__has_env(apcEnv, u32Cnt, "KIMI_API_KEY=bfprx_unit_tok_794"),
        "kimi legacy KIMI_API_KEY");
  CHECK(DM_TRUE == t794__has_env(apcEnv, u32Cnt, "MOONSHOT_API_KEY=bfprx_unit_tok_794"),
        "kimi legacy MOONSHOT_API_KEY");
  CHECK(DM_TRUE ==
            t794__has_env(apcEnv, u32Cnt, "OPENAI_BASE_URL=http://127.0.0.1:18765/r/kimi/v1"),
        "kimi legacy OPENAI_BASE_URL uses /r/kimi/v1");
  CHECK(DM_TRUE == t794__has_env(apcEnv, u32Cnt, "OPENAI_API_KEY=bfprx_unit_tok_794"),
        "kimi legacy OPENAI_API_KEY");

  memset(aacBufs, 0, sizeof(aacBufs));
  u32Cnt = 0u;
  bf_acp__append_relay_env("kimi", "kimi-for-coding", pcBase, pcTok, aacBufs, apcEnv, &u32Cnt);
  CHECK(DM_TRUE == t794__has_env(apcEnv, u32Cnt, "KIMI_MODEL_NAME=kimi-for-coding"),
        "kimi custom KIMI_MODEL_NAME");

  /* 3. claude / codex / opencode prefix-routed relay URLs */
  memset(aacBufs, 0, sizeof(aacBufs));
  u32Cnt = 0u;
  bf_acp__append_relay_env("claude", NULL, pcBase, pcTok, aacBufs, apcEnv, &u32Cnt);
  CHECK(3u == u32Cnt, "claude emits 3 relay env vars");
  CHECK(DM_TRUE ==
            t794__has_env(apcEnv, u32Cnt, "ANTHROPIC_BASE_URL=http://127.0.0.1:18765/r/anthropic"),
        "claude ANTHROPIC_BASE_URL uses /r/anthropic");

  memset(aacBufs, 0, sizeof(aacBufs));
  u32Cnt = 0u;
  bf_acp__append_relay_env("codex", NULL, pcBase, pcTok, aacBufs, apcEnv, &u32Cnt);
  CHECK(2u == u32Cnt, "codex emits 2 relay env vars");
  CHECK(DM_TRUE ==
            t794__has_env(apcEnv, u32Cnt, "OPENAI_BASE_URL=http://127.0.0.1:18765/r/openai/v1"),
        "codex OPENAI_BASE_URL uses /r/openai/v1");

  memset(aacBufs, 0, sizeof(aacBufs));
  u32Cnt = 0u;
  bf_acp__append_relay_env("opencode", NULL, pcBase, pcTok, aacBufs, apcEnv, &u32Cnt);
  CHECK(4u == u32Cnt, "opencode emits 4 relay env vars");
  CHECK(DM_TRUE ==
            t794__has_env(apcEnv, u32Cnt, "OPENAI_BASE_URL=http://127.0.0.1:18765/r/openai/v1"),
        "opencode OPENAI_BASE_URL uses /r/openai/v1");
  CHECK(DM_TRUE ==
            t794__has_env(apcEnv, u32Cnt, "ANTHROPIC_BASE_URL=http://127.0.0.1:18765/r/anthropic"),
        "opencode ANTHROPIC_BASE_URL uses /r/anthropic");
}

typedef struct t794_oc_builder_ctx
{
  uint32 u32Calls;
  bool_t bLastRestrict;
  const char *pcPayload;
  bool_t bReturnTrue;
} t794_oc_builder_ctx_st;

static bool_t t794__oc_builder(dm_in bool_t bRestrictSubagents, dm_out char *pcJsonOut,
                               dm_in size_t uJsonCap, dm_io void *pvUser)
{
  t794_oc_builder_ctx_st *pstC = (t794_oc_builder_ctx_st *)pvUser;

  pstC->u32Calls++;
  pstC->bLastRestrict = bRestrictSubagents;
  if ((DM_TRUE != pstC->bReturnTrue) || (NULL == pstC->pcPayload))
  {
    return DM_FALSE;
  }
  bf_str_copy(pcJsonOut, uJsonCap, pstC->pcPayload);
  return DM_TRUE;
}

static bool_t t794__oc_builder_huge(dm_in bool_t bRestrictSubagents, dm_out char *pcJsonOut,
                                    dm_in size_t uJsonCap, dm_io void *pvUser)
{
  size_t uFill = 0u;

  (void)bRestrictSubagents;
  (void)pvUser;
  if (uJsonCap < 32u)
  {
    return DM_FALSE;
  }
  /* Build a valid-looking JSON string that fills up to uJsonCap-1 (exact boundary) */
  uFill = uJsonCap - 10u;
  memcpy(pcJsonOut, "{\"k\":\"", 6u);
  memset(pcJsonOut + 6u, 'a', uFill);
  memcpy(pcJsonOut + 6u + uFill, "\"}", 3u);
  return DM_TRUE;
}

static void test_opencode_cfg_env_merge_and_bounds(void)
{
  t794_oc_builder_ctx_st stCtx;
  char *pcEnv = NULL;
  size_t uCap = 0u;
  const char *pcMerged =
      "{\"permission\":{\"task\":\"deny\"},\"provider\":{\"zhipu\":{\"npm\":\"@ai-sdk/anthropic\","
      "\"options\":{\"baseURL\":\"http://127.0.0.1:18765/r/up/1/v1\",\"apiKey\":\"bfprx_t\","
      "\"setCacheKey\":true}}}}";

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.bReturnTrue = DM_TRUE;
  stCtx.pcPayload = pcMerged;

  /* Non-opencode vendor must return NULL without invoking builder */
  pcEnv = bf_acp__build_opencode_cfg_env("qwen", DM_TRUE, t794__oc_builder, &stCtx, &uCap);
  CHECK((NULL == pcEnv) && (0u == uCap) && (0u == stCtx.u32Calls),
        "non-opencode skips OpenCode config builder");

  /* Valid merged JSON with bRestrictSubagents=DM_TRUE */
  pcEnv = bf_acp__build_opencode_cfg_env("opencode", DM_TRUE, t794__oc_builder, &stCtx, &uCap);
  CHECK((NULL != pcEnv) && (uCap > 0u) && (1u == stCtx.u32Calls) &&
            (DM_TRUE == stCtx.bLastRestrict),
        "opencode invokes builder with bRestrictSubagents=DM_TRUE");
  if (NULL != pcEnv)
  {
    CHECK(0 == strncmp(pcEnv, "OPENCODE_CONFIG_CONTENT={", 25u),
          "env has single OPENCODE_CONFIG_CONTENT= prefix");
    CHECK(strlen(pcEnv) <= BF_ACP_OPENCODE_ENV_MAX, "env length <= 7680B");
    CHECK(NULL != strstr(pcEnv, "\"setCacheKey\":true"), "preserves setCacheKey:true");
    bf_acp__free_opencode_cfg_env(&pcEnv, uCap);
    CHECK(NULL == pcEnv, "free helper zeroes and clears pointer");
  }

  /* Already-prefixed output must not double-prefix */
  stCtx.pcPayload = "OPENCODE_CONFIG_CONTENT={\"permission\":{\"task\":\"deny\"}}";
  pcEnv = bf_acp__build_opencode_cfg_env("opencode", DM_TRUE, t794__oc_builder, &stCtx, &uCap);
  CHECK(NULL != pcEnv, "pre-prefixed JSON accepted");
  if (NULL != pcEnv)
  {
    CHECK(0 == strcmp(pcEnv, "OPENCODE_CONFIG_CONTENT={\"permission\":{\"task\":\"deny\"}}"),
          "no duplicate OPENCODE_CONFIG_CONTENT= prefix");
    bf_acp__free_opencode_cfg_env(&pcEnv, uCap);
  }

  /* CR/LF injection rejected fail-closed */
  stCtx.pcPayload = "{\"a\":1}\nINJECT=1";
  pcEnv = bf_acp__build_opencode_cfg_env("opencode", DM_FALSE, t794__oc_builder, &stCtx, &uCap);
  CHECK(NULL == pcEnv, "LF injection rejected fail-closed");

  /* Boundary <=7680B accepted cleanly */
  pcEnv = bf_acp__build_opencode_cfg_env("opencode", DM_FALSE, t794__oc_builder_huge, NULL, &uCap);
  CHECK((NULL != pcEnv) && (strlen(pcEnv) <= BF_ACP_OPENCODE_ENV_MAX),
        "max-cap JSON stays <= 7680B");
  bf_acp__free_opencode_cfg_env(&pcEnv, uCap);
}

static void test_opencode_mux_spawn_dedup_and_fail_zeroize(void)
{
  char acTmp[256];
  char acDir[320];
  char acOutFile[384];
  char acStub[384];
  char acBody[512];
  char acOldPath[4096];
  size_t uTmpLen = sizeof(acTmp);
  size_t uPathLen = sizeof(acOldPath);
  uint8 au8Rand[4];
  bf_svc_proc_opt_st stProcOpt;
  bf_api_acp_hooks_st stHooks;
  t794_oc_builder_ctx_st stOcCtx;
  bf_acp_spawn_req_st stReq;
  uint32 u32Slot = 0u;
  int iRc = DM_OK;
  bool_t bWin = (0 == strcmp(dm_os_platform_tag(), "windows")) ? DM_TRUE : DM_FALSE;

  if (DM_TRUE == bWin)
  {
    return;
  }
  memset(acTmp, 0, sizeof(acTmp));
  memset(acOldPath, 0, sizeof(acOldPath));
  if (0 != dm_os_tmpdir(acTmp, &uTmpLen))
  {
    CHECK(0, "dm_os_tmpdir failed");
    return;
  }
  (void)dm_os_getenv("PATH", acOldPath, &uPathLen);
  memset(au8Rand, 0, sizeof(au8Rand));
  (void)dm_crypto_random(au8Rand, sizeof(au8Rand));
  (void)snprintf(acDir, sizeof(acDir), "%s/bf_t794_oc_%u_%02x%02x", acTmp, (unsigned)dm_os_getpid(),
                 (unsigned)au8Rand[0], (unsigned)au8Rand[1]);
  CHECK(DM_OK == dm_fs_mkdir_p(acDir, 0700), "mkdir oc temp dir");
  (void)snprintf(acOutFile, sizeof(acOutFile), "%s/oc_env.txt", acDir);
  (void)snprintf(acStub, sizeof(acStub), "%s/opencode", acDir);

  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1ULL), "sched init");
  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDir;
  CHECK(DM_OK == bf_svc_proc_init(&stProcOpt), "proc init");

  memset(&stOcCtx, 0, sizeof(stOcCtx));
  stOcCtx.bReturnTrue = DM_TRUE;
  stOcCtx.pcPayload =
      "{\"permission\":{\"task\":\"deny\"},\"provider\":{\"kimi\":{\"options\":{\"setCacheKey\":"
      "true}}}}";
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfBuildOpenCodeConfig = t794__oc_builder;
  stHooks.pvUser = &stOcCtx;
  CHECK(DM_OK == bf_api_acp_init(&stHooks), "acp init with pfBuildOpenCodeConfig");

  (void)dm_os_setenv("PATH", acDir);

  /* 1) Failure path: bad shebang causes proc_spawn_managed ENOENT; must zeroize & free */
  CHECK(DM_OK == dm_fs_write_atomic(acStub, "#!/nonexistent_bf794_interp\n", 28u, 0755),
        "write bad-shebang opencode stub");
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64BotID = 901;
  stReq.i64ConvID = 901;
  stReq.pcVendor = "opencode";
  stReq.pcCwd = acDir;
  stReq.bRestrictSubagents = DM_TRUE;
  iRc = bf_acp_acquire_slot(&stReq, &u32Slot);
  CHECK(DM_OK != iRc, "bad-shebang opencode fails proc_spawn_managed cleanly");
  CHECK((1u == stOcCtx.u32Calls) && (DM_TRUE == stOcCtx.bLastRestrict),
        "builder called on spawn failure path before cleanup");

  /* 2) Success path: stub sees single merged OPENCODE_CONFIG_CONTENT (0 duplicate acGuardEnv) */
  {
    FILE *pf = NULL;
    char acDump[1024];
    uint64 u64Deadline = 0u;
    size_t uRead = 0u;

    (void)snprintf(acBody, sizeof(acBody),
                   "#!/bin/sh\n"
                   "/usr/bin/env | /usr/bin/grep '^OPENCODE_CONFIG_CONTENT=' > \"%s\"\n"
                   "exit 0\n",
                   acOutFile);
    CHECK(DM_OK == dm_fs_write_atomic(acStub, acBody, strlen(acBody), 0755), "write oc stub");

    iRc = bf_acp_acquire_slot(&stReq, &u32Slot);
    CHECK(DM_OK == iRc, "opencode stub spawn succeeds");
    u64Deadline = dm_hrtime() + (3000ULL * 1000000ULL);
    while (dm_hrtime() < u64Deadline)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      pf = fopen(acOutFile, "r");
      if (NULL != pf)
      {
        memset(acDump, 0, sizeof(acDump));
        uRead = fread(acDump, 1u, sizeof(acDump) - 1u, pf);
        (void)fclose(pf);
        if (uRead > 0u)
        {
          break;
        }
      }
      dm_sleep(10u);
    }
    CHECK(uRead > 0u, "stub dumped OPENCODE_CONFIG_CONTENT");
    CHECK(NULL != strstr(acDump, "\"setCacheKey\":true"), "merged provider config reached child");
    CHECK(NULL != strstr(acDump, "\"task\":\"deny\""), "permission.task=deny preserved");
    {
      const char *pcFirst = strstr(acDump, "OPENCODE_CONFIG_CONTENT=");
      const char *pcSecond =
          (NULL != pcFirst) ? strstr(pcFirst + 24u, "OPENCODE_CONFIG_CONTENT=") : NULL;
      CHECK((NULL != pcFirst) && (NULL == pcSecond),
            "duplicate acGuardEnv suppressed (exactly 1 OPENCODE_CONFIG_CONTENT)");
    }
    (void)bf_acp_stop_slot(u32Slot);
  }

  (void)dm_os_setenv("PATH", acOldPath);
  bf_api_acp_fini();
  bf_svc_proc_fini();
  bf_svc_sched_fini();
  {
    uint64 u64DrainEnd = dm_hrtime() + (1000ULL * 1000000ULL);
    while ((0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT)) && (dm_hrtime() < u64DrainEnd))
    {
      dm_sleep(5u);
    }
  }
  (void)dm_fs_rm_rf(acDir);
}

static void test_updater_three_state_kimi_agy_qwen(void)
{
  char acTmp[256];
  char acDir[320];
  char acNpm[384];
  char acOldPath[4096];
  size_t uTmpLen = sizeof(acTmp);
  size_t uPathLen = sizeof(acOldPath);
  uint8 au8Rand[4];
  bool_t bWin = (0 == strcmp(dm_os_platform_tag(), "windows")) ? DM_TRUE : DM_FALSE;
  bf_cat_probe_item_st stProbe;
  char acExe[512];
  const char *apcArgs[4];
  uint32 u32ArgCnt = 0u;
  bool_t bOk = DM_FALSE;

  memset(acTmp, 0, sizeof(acTmp));
  memset(acOldPath, 0, sizeof(acOldPath));
  (void)dm_os_tmpdir(acTmp, &uTmpLen);
  (void)dm_os_getenv("PATH", acOldPath, &uPathLen);
  memset(au8Rand, 0, sizeof(au8Rand));
  (void)dm_crypto_random(au8Rand, sizeof(au8Rand));
  (void)snprintf(acDir, sizeof(acDir), "%s/bf_t794_upd_%u_%02x%02x", acTmp,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1]);
  CHECK(DM_OK == dm_fs_mkdir_p(acDir, 0700), "mkdir upd dir");

  if (DM_TRUE == bWin)
  {
    (void)snprintf(acNpm, sizeof(acNpm), "%s/npm.cmd", acDir);
    (void)dm_fs_write_atomic(acNpm, "@echo off\r\nexit /b 0\r\n", 20u, 0755);
  }
  else
  {
    (void)snprintf(acNpm, sizeof(acNpm), "%s/npm", acDir);
    (void)dm_fs_write_atomic(acNpm, "#!/bin/sh\nexit 0\n", 17u, 0755);
  }
  (void)dm_os_setenv("PATH", acDir);

  /* 1. kimi -> BF_ACP_UPD_NONE: MUST return DM_FALSE (blocks BOTH native & npm) */
  memset(&stProbe, 0, sizeof(stProbe));
  bf_str_copy(stProbe.acVendorID, sizeof(stProbe.acVendorID), "kimi");
  bf_str_copy(stProbe.acResolvedPath, sizeof(stProbe.acResolvedPath), "/fake/bin/kimi");
  stProbe.bAvailable = DM_TRUE;
  memset(acExe, 0, sizeof(acExe));
  memset((void *)apcArgs, 0, sizeof(apcArgs));
  u32ArgCnt = 0u;
  bOk = bf_acp__updater_resolve_cmd("kimi", &stProbe, acExe, sizeof(acExe), apcArgs, &u32ArgCnt);
  CHECK(DM_FALSE == bOk, "kimi BF_ACP_UPD_NONE blocks both native and npm updates");

  /* 2. agy -> BF_ACP_UPD_NATIVE_CLI: preserves exact <agy_path> update */
  memset(&stProbe, 0, sizeof(stProbe));
  bf_str_copy(stProbe.acVendorID, sizeof(stProbe.acVendorID), "agy");
  bf_str_copy(stProbe.acResolvedPath, sizeof(stProbe.acResolvedPath), "/fake/bin/agy");
  stProbe.bAvailable = DM_TRUE;
  memset(acExe, 0, sizeof(acExe));
  memset((void *)apcArgs, 0, sizeof(apcArgs));
  u32ArgCnt = 0u;
  bOk = bf_acp__updater_resolve_cmd("agy", &stProbe, acExe, sizeof(acExe), apcArgs, &u32ArgCnt);
  CHECK((DM_TRUE == bOk) && (0 == strcmp(acExe, "/fake/bin/agy")) && (1u == u32ArgCnt) &&
            (0 == strcmp(apcArgs[0], "update")),
        "agy preserves BF_ACP_UPD_NATIVE_CLI (<path> update)");

  /* 3. qwen -> BF_ACP_UPD_NPM_GLOBAL (@qwen-code/qwen-code@latest) */
  memset(&stProbe, 0, sizeof(stProbe));
  bf_str_copy(stProbe.acVendorID, sizeof(stProbe.acVendorID), "qwen");
  bf_str_copy(stProbe.acResolvedPath, sizeof(stProbe.acResolvedPath), "/fake/bin/qwen");
  stProbe.bAvailable = DM_TRUE;
  memset(acExe, 0, sizeof(acExe));
  memset((void *)apcArgs, 0, sizeof(apcArgs));
  u32ArgCnt = 0u;
  bOk = bf_acp__updater_resolve_cmd("qwen", &stProbe, acExe, sizeof(acExe), apcArgs, &u32ArgCnt);
  CHECK((DM_TRUE == bOk) && (3u == u32ArgCnt) && (0 == strcmp(apcArgs[0], "install")) &&
            (0 == strcmp(apcArgs[1], "-g")) &&
            (0 == strcmp(apcArgs[2], "@qwen-code/qwen-code@latest")),
        "qwen uses BF_ACP_UPD_NPM_GLOBAL (@qwen-code/qwen-code@latest)");

  (void)dm_os_setenv("PATH", acOldPath);
  (void)dm_fs_rm_rf(acDir);
}

static void test_catalog_context_window_and_rt_cap(void)
{
  uint32 u32I = 0u;
  bf_cat_runtime_model_st stMod;
  bf_cat_runtime_model_st astOut[4];
  uint32 u32Out = 0u;
  bool_t bLive = DM_FALSE;

  /* 6-family model prefix hints (S2_R3 §1.5 & §3.2) */
  CHECK(983616u == catalog_resolve_context_window("qwen", "qwen3.8-max"), "qwen3.8-max 983616");
  CHECK(1000000u == catalog_resolve_context_window("qwen", "qwen3.7-plus"), "qwen3.7-plus 1000000");
  CHECK(262144u == catalog_resolve_context_window("qwen", "qwen3-coder-plus"),
        "qwen3-coder-plus 262144");
  CHECK(1048576u == catalog_resolve_context_window("kimi", "kimi-k3.1-pro"),
        "kimi-k3.1-pro 1048576");
  CHECK(1048576u == catalog_resolve_context_window("opencode", "moonshot-v1-auto"),
        "moonshot prefix 1048576");
  CHECK(1048576u == catalog_resolve_context_window("opencode", "glm-5.4"), "glm-5.4 1048576");
  CHECK(1000000u == catalog_resolve_context_window("opencode", "glm-5.3-flash"),
        "glm-5.3-flash 1000000");
  CHECK(1000000u == catalog_resolve_context_window("opencode", "MiniMax-M4"), "MiniMax-M4 1000000");
  CHECK(256000u == catalog_resolve_context_window("opencode", "ark-code-latest"),
        "ark-code-latest 256000");
  CHECK(262144u == catalog_resolve_context_window("opencode", "doubao-seed-2-1-pro-260915"),
        "doubao-seed 262144");
  CHECK(500000u == catalog_resolve_context_window("opencode", "grok-4.7"), "grok-4.7 500000");

  /* Declarative vendor default fallback windows */
  CHECK(1048576u == catalog_resolve_context_window("agy", ""), "agy default 1048576");
  CHECK(200000u == catalog_resolve_context_window("claude", ""), "claude default 200000");
  CHECK(400000u == catalog_resolve_context_window("codex", ""), "codex default 400000");
  CHECK(1048576u == catalog_resolve_context_window("gemini", ""), "gemini default 1048576");
  CHECK(131072u == catalog_resolve_context_window("deepseek", ""), "deepseek default 131072");
  CHECK(200000u == catalog_resolve_context_window("opencode", ""), "opencode default 200000");
  CHECK(983616u == catalog_resolve_context_window("qwen", ""), "qwen default 983616");
  CHECK(1048576u == catalog_resolve_context_window("kimi", ""), "kimi default 1048576");

  /* BF_CAT_RT_VENDOR_CAP bumped 8u -> 16u: storing 10 distinct vendors must all persist */
  catalog_runtime_models_clear();
  memset(&stMod, 0, sizeof(stMod));
  bf_str_copy(stMod.acModelID, sizeof(stMod.acModelID), "m-test");
  bf_str_copy(stMod.acDisplayName, sizeof(stMod.acDisplayName), "Test Model");
  stMod.u32ContextWindow = 983616u;
  for (u32I = 0u; u32I < 10u; u32I++)
  {
    char acV[32];
    (void)snprintf(acV, sizeof(acV), "vendor_%u", (unsigned)u32I);
    CHECK(DM_OK == catalog_runtime_models_set(acV, "m-test", &stMod, 1u), "set runtime model");
  }
  {
    char acDef[128];
    memset(acDef, 0, sizeof(acDef));
    bLive = catalog_runtime_models_get("vendor_9", acDef, sizeof(acDef), astOut, 4u, &u32Out);
    CHECK((DM_TRUE == bLive) && (1u == u32Out) && (0 == strcmp(acDef, "m-test")),
          "10th runtime vendor stored (cap >= 16u)");
  }
  catalog_runtime_models_clear();
}

static void test_telemetry_declarative_cache_policy(void)
{
  bf_acp_update_ev_st stEv;

  /* claude: bInputIncludesCache=DM_FALSE -> split cache denom = 100 + 300 + 0 = 400 -> 0.75 */
  memset(&stEv, 0, sizeof(stEv));
  bf_str_copy(stEv.acVendor, sizeof(stEv.acVendor), "claude");
  stEv.u64InputTokens = 100u;
  stEv.u64CacheReadTokens = 300u;
  stEv.u64OutputTokens = 50u;
  bf_acp__telemetry_on_usage_update(NULL, &stEv, DM_FALSE);
  CHECK(fabs(stEv.dCacheHitRate - 0.75) < 1e-6, "claude split cache rate == 0.75");

  /* codex: bInputIncludesCache=DM_TRUE -> inclusive denom = 400 -> 300/400 = 0.75 */
  memset(&stEv, 0, sizeof(stEv));
  bf_str_copy(stEv.acVendor, sizeof(stEv.acVendor), "codex");
  stEv.u64InputTokens = 400u;
  stEv.u64CacheReadTokens = 300u;
  stEv.u64OutputTokens = 50u;
  bf_acp__telemetry_on_usage_update(NULL, &stEv, DM_FALSE);
  CHECK(fabs(stEv.dCacheHitRate - 0.75) < 1e-6, "codex inclusive cache rate == 0.75");

  /* deepseek: bInputIncludesCache=DM_TRUE -> inclusive denom = 400 -> 200/400 = 0.50 */
  memset(&stEv, 0, sizeof(stEv));
  bf_str_copy(stEv.acVendor, sizeof(stEv.acVendor), "deepseek");
  stEv.u64InputTokens = 400u;
  stEv.u64CacheReadTokens = 200u;
  stEv.u64OutputTokens = 50u;
  bf_acp__telemetry_on_usage_update(NULL, &stEv, DM_FALSE);
  CHECK(fabs(stEv.dCacheHitRate - 0.50) < 1e-6, "deepseek inclusive cache rate == 0.50");
}

int main(void)
{
  size_t uLeak = 0u;

  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  test_relay_env_qwen_kimi_and_prefix_routes();
  test_opencode_cfg_env_merge_and_bounds();
  test_opencode_mux_spawn_dedup_and_fail_zeroize();
  test_updater_three_state_kimi_agy_qwen();
  test_catalog_context_window_and_rt_cap();
  test_telemetry_declarative_cache_policy();

  (void)dm_loop_close(dm_default_loop());
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leaked: %zu bytes\n", uLeak);
    g_iFails++;
  }
  if (0 != g_iFails)
  {
    fprintf(stderr, "[test_bf794_acp_qwen_kimi] FAILED (%d)\n", g_iFails);
    return 1;
  }
  printf("[test_bf794_acp_qwen_kimi] ALL PASS (leaked_bytes=0)\n");
  return 0;
}
