/**
 ******************************************************************************
 * @file    test_bf41509_harness_probe_env.c
 * @brief   #41509 回归单测：
 *          1) 极简 GUI PATH (/usr/bin:/bin:/usr/sbin:/sbin) 下 #!/usr/bin/env <sibling-rt>
 *             脚本型 CLI（如 codex / dsh）探测必须前置 dirname(exe) 成功返回版本；
 *          2) 版本探测失败（exit 127）时必须清空 acResolvedPath/acBinName，避免下游
 *             UI 将 logged_in=false && Boolean(binPath) 误判为「未登录」。
 ******************************************************************************
 */

#include "svc/usage/bf_catalog_gen.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/usage/bf_svc_usage.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm.h>
#include <dm/db.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/fs_util.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(expr))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr);                            \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct op_wait
{
  int iPending;
  int iRc;
} op_wait_st;

static void on_op_done(dm_in int iRc, dm_io void *pvUser)
{
  op_wait_st *pstW = (op_wait_st *)pvUser;
  if (NULL != pstW)
  {
    pstW->iRc = iRc;
    pstW->iPending = 0;
  }
}

static void drain_until(dm_in volatile int *piPending)
{
  int iGuard = 0;
  while ((0 != *piPending) && (iGuard++ < 4000))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void drain_loop(void)
{
  int iI = 0;
  for (iI = 0; iI < 64; iI++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static const bf_cat_probe_item_st *find_vendor(dm_in const bf_cat_probe_item_st *pastItems,
                                               dm_in uint32 u32Cnt, dm_in const char *pcVendor)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(pastItems[u32I].acVendorID, pcVendor))
    {
      return &pastItems[u32I];
    }
  }
  return NULL;
}

static int run_probe_for_override(dm_in const char *pcExePath, dm_out bf_cat_probe_item_st *pstOut)
{
  op_wait_st stOp;
  bf_cat_probe_item_st astProbes[BF_VENDOR_COUNT];
  const bf_cat_probe_item_st *pstCodex = NULL;
  uint32 u32Cnt = 0u;

  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  CHECK(DM_OK == catalog_cli_override_set("codex", pcExePath, on_op_done, &stOp));
  drain_until(&stOp.iPending);
  CHECK(DM_OK == stOp.iRc);

  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  CHECK(DM_OK == catalog_probe_local_clis_ex(DM_TRUE, on_op_done, &stOp));
  drain_until(&stOp.iPending);
  CHECK(DM_OK == stOp.iRc);

  memset(astProbes, 0, sizeof(astProbes));
  u32Cnt = catalog_probe_results_get(astProbes, BF_VENDOR_COUNT);
  pstCodex = find_vendor(astProbes, u32Cnt, "codex");
  CHECK(NULL != pstCodex);
  *pstOut = *pstCodex;
  return 0;
}

static int test_codex_login_status_cases(dm_in const char *pcTmpDir)
{
  char acAuthDir[320];
  char acLoggedInBin[384];
  char acLoggedOutBin[384];
  char acOrigApiKey[512];
  size_t uOrigKeyLen = sizeof(acOrigApiKey);
  bool_t bHadOrigKey = DM_FALSE;
  bf_cat_probe_item_st stCodex;
  const char *pcInScript = "#!/bin/sh\n"
                           "if [ \"$1\" = \"login\" ] && [ \"$2\" = \"status\" ]; then\n"
                           "  echo 'Logged in using ChatGPT'\n"
                           "  exit 0\n"
                           "fi\n"
                           "echo 'codex-cli 0.180.0'\n";
  const char *pcOutScript = "#!/bin/sh\n"
                            "if [ \"$1\" = \"login\" ] && [ \"$2\" = \"status\" ]; then\n"
                            "  echo 'Not logged in' >&2\n"
                            "  exit 1\n"
                            "fi\n"
                            "echo 'codex-cli 0.180.0'\n";

  memset(acOrigApiKey, 0, sizeof(acOrigApiKey));
  bHadOrigKey =
      (DM_OK == dm_os_getenv("OPENAI_API_KEY", acOrigApiKey, &uOrigKeyLen)) ? DM_TRUE : DM_FALSE;
  (void)snprintf(acAuthDir, sizeof(acAuthDir), "%s/auth_cases", pcTmpDir);
  (void)snprintf(acLoggedInBin, sizeof(acLoggedInBin), "%s/codex_in", acAuthDir);
  (void)snprintf(acLoggedOutBin, sizeof(acLoggedOutBin), "%s/codex_out", acAuthDir);
  CHECK(DM_OK == dm_fs_mkdir_p(acAuthDir, 0700));
  CHECK(DM_OK == dm_fs_write_atomic(acLoggedInBin, pcInScript, strlen(pcInScript), 0755));
  CHECK(DM_OK == dm_fs_write_atomic(acLoggedOutBin, pcOutScript, strlen(pcOutScript), 0755));

  /* Case 3: login status exit 0 "Logged in using ChatGPT" -> available & logged in */
  (void)dm_os_setenv("OPENAI_API_KEY", "");
  CHECK(0 == run_probe_for_override(acLoggedInBin, &stCodex));
  CHECK(DM_TRUE == stCodex.bAvailable);
  CHECK(DM_FALSE == stCodex.bAuthRequired);
  CHECK(0 == strcmp(stCodex.acResolvedPath, acLoggedInBin));

  /* Case 4: login status exit 1 "Not logged in" (no API key) -> unauthenticated */
  CHECK(0 == run_probe_for_override(acLoggedOutBin, &stCodex));
  CHECK(DM_FALSE == stCodex.bAvailable);
  CHECK(DM_TRUE == stCodex.bAuthRequired);
  CHECK(0 == strcmp(stCodex.acResolvedPath, acLoggedOutBin));

  /* Case 5: logged-out CLI WITH OPENAI_API_KEY set -> available via API key */
  CHECK(0 == dm_os_setenv("OPENAI_API_KEY", "bf-dummy-openai-key-41536"));
  CHECK(0 == run_probe_for_override(acLoggedOutBin, &stCodex));
  CHECK(DM_TRUE == stCodex.bAvailable);
  CHECK(DM_FALSE == stCodex.bAuthRequired);
  CHECK(0 == strcmp(stCodex.acResolvedPath, acLoggedOutBin));

  (void)dm_os_setenv("OPENAI_API_KEY", (DM_TRUE == bHadOrigKey) ? acOrigApiKey : "");
  return 0;
}

int main(void)
{
  char acTmpDir[256];
  char acDbPath[320];
  char acToolDir[320];
  char acBrokenDir[320];
  char acFakeRt[384];
  char acCodexOk[384];
  char acCodexFail[384];
  char acOrigPath[8192];
  size_t uOrigPathLen = sizeof(acOrigPath);
  bool_t bHadOrigPath = DM_FALSE;
  bool_t bWin = (0 == strcmp(dm_os_platform_tag(), "windows")) ? DM_TRUE : DM_FALSE;
  op_wait_st stOp;
  bf_cat_probe_item_st astProbes[BF_VENDOR_COUNT];
  const bf_cat_probe_item_st *pstCodex = NULL;
  uint32 u32Cnt = 0u;
  size_t uLeak = 0u;

  dm_set_loop_thread();
  memset(acOrigPath, 0, sizeof(acOrigPath));
  bHadOrigPath = (DM_OK == dm_os_getenv("PATH", acOrigPath, &uOrigPathLen)) ? DM_TRUE : DM_FALSE;

  CHECK(DM_OK == bf_test_db_fixture_make_dir("bf41509_probe", acTmpDir, sizeof(acTmpDir)));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/cat.db", acTmpDir);
  (void)snprintf(acToolDir, sizeof(acToolDir), "%s/custom_node_bin", acTmpDir);
  (void)snprintf(acBrokenDir, sizeof(acBrokenDir), "%s/broken_bin", acTmpDir);

  CHECK(DM_OK == dm_fs_mkdir_p(acToolDir, 0700));
  CHECK(DM_OK == dm_fs_mkdir_p(acBrokenDir, 0700));
  CHECK(DM_OK == dm_db_open(acDbPath));
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == bf_svc_proc_init(NULL));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  CHECK(DM_OK == bf_svc_usage_init(NULL));
  dm_set_init_phase(DM_FALSE);
  CHECK(0 == dm_os_setenv("BOTFLOW_E2E_NO_VENDOR_CLI", "1"));

  if (DM_FALSE == bWin)
  {
    const char *pcFakeRt = "#!/bin/sh\necho 'codex-cli 0.180.0-shebang'\n";
    const char *pcShebangCodex = "#!/usr/bin/env bf_fake_node_41509\n";
    const char *pcFailCodex =
        "#!/bin/sh\necho 'env: node: No such file or directory' >&2\nexit 127\n";

    (void)snprintf(acFakeRt, sizeof(acFakeRt), "%s/bf_fake_node_41509", acToolDir);
    (void)snprintf(acCodexOk, sizeof(acCodexOk), "%s/codex", acToolDir);
    (void)snprintf(acCodexFail, sizeof(acCodexFail), "%s/codex", acBrokenDir);
    CHECK(DM_OK == dm_fs_write_atomic(acFakeRt, pcFakeRt, strlen(pcFakeRt), 0755));
    CHECK(DM_OK == dm_fs_write_atomic(acCodexOk, pcShebangCodex, strlen(pcShebangCodex), 0755));
    CHECK(DM_OK == dm_fs_write_atomic(acCodexFail, pcFailCodex, strlen(pcFailCodex), 0755));

    /* Case 1: 极简 macOS .app GUI PATH 下，codex 通过 #!/usr/bin/env 找到同目录运行时 */
    CHECK(0 == dm_os_setenv("PATH", "/usr/bin:/bin:/usr/sbin:/sbin"));
    memset(&stOp, 0, sizeof(stOp));
    stOp.iPending = 1;
    CHECK(DM_OK == catalog_cli_override_set("codex", acCodexOk, on_op_done, &stOp));
    drain_until(&stOp.iPending);
    CHECK(DM_OK == stOp.iRc);

    memset(&stOp, 0, sizeof(stOp));
    stOp.iPending = 1;
    CHECK(DM_OK == catalog_probe_local_clis_ex(DM_TRUE, on_op_done, &stOp));
    drain_until(&stOp.iPending);
    CHECK(DM_OK == stOp.iRc);

    memset(astProbes, 0, sizeof(astProbes));
    u32Cnt = catalog_probe_results_get(astProbes, BF_VENDOR_COUNT);
    pstCodex = find_vendor(astProbes, u32Cnt, "codex");
    CHECK(NULL != pstCodex);
    CHECK(DM_TRUE == pstCodex->bAvailable);
    CHECK(DM_FALSE == pstCodex->bAuthRequired);
    CHECK(DM_FALSE == pstCodex->bTimedOut);
    CHECK(0 == pstCodex->iExitCode);
    CHECK(0 == strcmp(pstCodex->acVersion, "codex-cli 0.180.0-shebang"));
    CHECK(0 == strcmp(pstCodex->acResolvedPath, acCodexOk));

    /* Case 2: 版本探测失败（exit 127）时必须清空 acResolvedPath/acBinName，杜绝误判未登录 */
    memset(&stOp, 0, sizeof(stOp));
    stOp.iPending = 1;
    CHECK(DM_OK == catalog_cli_override_set("codex", acCodexFail, on_op_done, &stOp));
    drain_until(&stOp.iPending);
    CHECK(DM_OK == stOp.iRc);

    memset(&stOp, 0, sizeof(stOp));
    stOp.iPending = 1;
    CHECK(DM_OK == catalog_probe_local_clis_ex(DM_TRUE, on_op_done, &stOp));
    drain_until(&stOp.iPending);
    CHECK(DM_OK == stOp.iRc);

    memset(astProbes, 0, sizeof(astProbes));
    u32Cnt = catalog_probe_results_get(astProbes, BF_VENDOR_COUNT);
    pstCodex = find_vendor(astProbes, u32Cnt, "codex");
    CHECK(NULL != pstCodex);
    CHECK(DM_FALSE == pstCodex->bAvailable);
    CHECK(DM_FALSE == pstCodex->bAuthRequired);
    CHECK(127 == pstCodex->iExitCode);
    CHECK('\0' == pstCodex->acResolvedPath[0]);
    CHECK('\0' == pstCodex->acBinName[0]);
    CHECK(0 == strcmp(pstCodex->acCustomPath, acCodexFail));

    /* Case 3..5: BF-767 R1 Codex login status 鉴权探测（已登录 / 未登录 / OPENAI_API_KEY） */
    CHECK(0 == test_codex_login_status_cases(acTmpDir));
  }
  else
  {
    const char *pcFailCmd = "@echo off\r\nexit /b 127\r\n";
    (void)snprintf(acCodexFail, sizeof(acCodexFail), "%s\\codex.cmd", acBrokenDir);
    CHECK(DM_OK == dm_fs_write_atomic(acCodexFail, pcFailCmd, strlen(pcFailCmd), 0700));
    memset(&stOp, 0, sizeof(stOp));
    stOp.iPending = 1;
    CHECK(DM_OK == catalog_cli_override_set("codex", acCodexFail, on_op_done, &stOp));
    drain_until(&stOp.iPending);
    CHECK(DM_OK == stOp.iRc);
    memset(&stOp, 0, sizeof(stOp));
    stOp.iPending = 1;
    CHECK(DM_OK == catalog_probe_local_clis_ex(DM_TRUE, on_op_done, &stOp));
    drain_until(&stOp.iPending);
    CHECK(DM_OK == stOp.iRc);
    memset(astProbes, 0, sizeof(astProbes));
    u32Cnt = catalog_probe_results_get(astProbes, BF_VENDOR_COUNT);
    pstCodex = find_vendor(astProbes, u32Cnt, "codex");
    CHECK(NULL != pstCodex);
    CHECK(DM_FALSE == pstCodex->bAvailable);
    CHECK(DM_FALSE == pstCodex->bAuthRequired);
    CHECK('\0' == pstCodex->acResolvedPath[0]);
    CHECK('\0' == pstCodex->acBinName[0]);
  }

  if (DM_TRUE == bHadOrigPath)
  {
    (void)dm_os_setenv("PATH", acOrigPath);
  }
  (void)dm_os_setenv("BOTFLOW_E2E_NO_VENDOR_CLI", "0");
  drain_loop();
  bf_svc_usage_fini();
  bf_svc_sched_fini();
  bf_svc_proc_fini();
  dm_db_close();
  drain_loop();
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acTmpDir);

  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leaked: %zu bytes\n", uLeak);
    return 1;
  }
  printf(
      "[PASS] test_bf41509_harness_probe_env (minimal-PATH shebang + no false unauth, 0B leak)\n");
  return 0;
}
