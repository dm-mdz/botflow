/**
 ******************************************************************************
 * @file    test_bf656_isolation_persist.c
 * @brief   Train-4 BF-656 BE Vendor CLI Isolation & Durable 5712 Persistence
 *          L1 + Negative CTest suite (TC-656-01 .. TC-656-06 + S1223-154533).
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/screen.h>

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "common/bf_common_util.h"
#include "svc/catalog/bf_svc_catalog.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/usage/bf_svc_usage.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);          \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ(a, b)                                                                            \
  do                                                                                               \
  {                                                                                                \
    long long _va = (long long)(a);                                                                \
    long long _vb = (long long)(b);                                                                \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, #b,   \
              _vb);                                                                                \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define ASSERT_STR_EQ(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    const char *_sa = (a);                                                                         \
    const char *_sb = (b);                                                                         \
    if ((NULL == _sa) || (NULL == _sb) || (0 != strcmp(_sa, _sb)))                                 \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: '%s' != '%s'\n", __FILE__, __LINE__,                          \
              (NULL != _sa) ? _sa : "(null)", (NULL != _sb) ? _sb : "(null)");                     \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

typedef struct bf656_env_guard
{
  bool_t bHadPath;
  bool_t bHadHome;
  bool_t bHadIso;
  bool_t bHadNmh;
  char acOrigPath[8192];
  char acOrigHome[1024];
  char acOrigIso[64];
  char acOrigNmh[64];
} bf656_env_guard_st;

typedef struct bf656_rpc_wait
{
  int iPending;
  int iRc;
  char acResp[8192];
} bf656_rpc_wait_st;

typedef struct bf656_db_sql_job
{
  const char *pcSql;
  int iRc;
  int iPending;
} bf656_db_sql_job_st;

typedef struct bf656_db_query_ovr
{
  const char *pcVendor;
  bool_t bFound;
  char acSpec[1024];
  int iRc;
  int iPending;
} bf656_db_query_ovr_st;

typedef struct bf656_op_wait
{
  int iPending;
  int iRc;
} bf656_op_wait_st;

static void bf656_wait_loop(const int *piPending)
{
  uint32 u32Guard = 0u;
  while ((*piPending > 0) && (u32Guard < 10000u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    u32Guard++;
  }
  ASSERT_EQ(*piPending, 0);
}

static void bf656_drain_loop(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < 32u; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static void bf656_env_save(bf656_env_guard_st *pstG)
{
  size_t uLen = 0u;
  memset(pstG, 0, sizeof(*pstG));

  uLen = sizeof(pstG->acOrigPath);
  if (DM_OK == dm_os_getenv("PATH", pstG->acOrigPath, &uLen))
    pstG->bHadPath = DM_TRUE;
  uLen = sizeof(pstG->acOrigHome);
  if (DM_OK == dm_os_getenv("HOME", pstG->acOrigHome, &uLen))
    pstG->bHadHome = DM_TRUE;
  uLen = sizeof(pstG->acOrigIso);
  if (DM_OK == dm_os_getenv("BOTFLOW_E2E_NO_VENDOR_CLI", pstG->acOrigIso, &uLen))
    pstG->bHadIso = DM_TRUE;
  uLen = sizeof(pstG->acOrigNmh);
  if (DM_OK == dm_os_getenv("BOTFLOW_NO_NMH_POINTER", pstG->acOrigNmh, &uLen))
    pstG->bHadNmh = DM_TRUE;
}

static void bf656_env_restore(const bf656_env_guard_st *pstG)
{
  if (DM_TRUE == pstG->bHadPath)
    (void)dm_os_setenv("PATH", pstG->acOrigPath);
  else
    (void)dm_os_unsetenv("PATH");
  if (DM_TRUE == pstG->bHadHome)
    (void)dm_os_setenv("HOME", pstG->acOrigHome);
  else
    (void)dm_os_unsetenv("HOME");
  if (DM_TRUE == pstG->bHadIso)
    (void)dm_os_setenv("BOTFLOW_E2E_NO_VENDOR_CLI", pstG->acOrigIso);
  else
    (void)dm_os_unsetenv("BOTFLOW_E2E_NO_VENDOR_CLI");
  if (DM_TRUE == pstG->bHadNmh)
    (void)dm_os_setenv("BOTFLOW_NO_NMH_POINTER", pstG->acOrigNmh);
  else
    (void)dm_os_unsetenv("BOTFLOW_NO_NMH_POINTER");
}

static void bf656_make_tmp_dir(const char *pcTag, char *pcOut, size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8Rand[4];

  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ(dm_os_tmpdir(acTmp, &uLen), 0);
  memset(au8Rand, 0, sizeof(au8Rand));
  ASSERT_EQ(dm_crypto_random(au8Rand, sizeof(au8Rand)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf656_%s_%u_%02x%02x%02x%02x", acTmp, pcTag,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  ASSERT_EQ(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

static bool_t bf656_file_exists(const char *pcPath)
{
  FILE *pf = fopen(pcPath, "rb");
  if (NULL != pf)
  {
    (void)fclose(pf);
    return DM_TRUE;
  }
  return DM_FALSE;
}

static void bf656_write_exec_script(const char *pcPath, const char *pcBody)
{
  ASSERT_EQ(dm_fs_write_atomic(pcPath, pcBody, strlen(pcBody), 0755), DM_OK);
}

static void bf656_setup_sentinels(const char *pcBinDir, const char *pcMarkerPath)
{
  static const char *const s_apcBins[] = {
      "claude", "codex", "gemini", "agy", "opencode", "claude-agent-acp", "codex-acp",
  };
  char acScript[1024];
  char acBinPath[640];
  uint32 u32I = 0u;

  ASSERT_EQ(dm_fs_mkdir_p(pcBinDir, 0700), DM_OK);
  (void)snprintf(acScript, sizeof(acScript),
                 "#!/bin/sh\necho hit >> \"%s\"\necho \"sentinel 9.9.9\"\nexit 0\n", pcMarkerPath);
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcBins); u32I++)
  {
    (void)snprintf(acBinPath, sizeof(acBinPath), "%s/%s", pcBinDir, s_apcBins[u32I]);
    bf656_write_exec_script(acBinPath, acScript);
  }
}

static void bf656_write_shim(const char *pcPath, const char *pcVer, const char *pcHitMarkerOpt)
{
  char acScript[1024];
  if (NULL != pcHitMarkerOpt)
  {
    (void)snprintf(acScript, sizeof(acScript),
                   "#!/bin/sh\necho shim >> \"%s\"\necho \"%s\"\nexit 0\n", pcHitMarkerOpt, pcVer);
  }
  else
  {
    (void)snprintf(acScript, sizeof(acScript), "#!/bin/sh\necho \"%s\"\nexit 0\n", pcVer);
  }
  bf656_write_exec_script(pcPath, acScript);
}

static void bf656_on_rpc_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                              dm_io void *pvUser)
{
  bf656_rpc_wait_st *pstW = (bf656_rpc_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->acResp[0] = '\0';
  if ((NULL != pcRespJson) && (uRespLen > 0u))
  {
    size_t uCopy =
        (uRespLen < (sizeof(pstW->acResp) - 1u)) ? uRespLen : (sizeof(pstW->acResp) - 1u);
    memcpy(pstW->acResp, pcRespJson, uCopy);
    pstW->acResp[uCopy] = '\0';
  }
  pstW->iPending--;
}

static void bf656_on_op_done(dm_in int iRc, dm_io void *pvUser)
{
  bf656_op_wait_st *pstW = (bf656_op_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending--;
}

static int bf656_call_5712(const char *pcJson, char *pcRespOut, size_t uRespCap)
{
  bf656_rpc_wait_st stW;
  int iSubmitRc = DM_OK;

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  iSubmitRc = bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_DIAG_HARNESS, pcJson,
                                              strlen(pcJson), bf656_on_rpc_done, &stW);
  if (stW.iPending > 0)
  {
    ASSERT_EQ(iSubmitRc, DM_OK);
    bf656_wait_loop(&stW.iPending);
  }
  if ((NULL != pcRespOut) && (uRespCap > 0u))
  {
    bf_str_copy(pcRespOut, uRespCap, stW.acResp);
  }
  return stW.iRc;
}

static int bf656_db_exec_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf656_db_sql_job_st *pstJ = (bf656_db_sql_job_st *)pvUser;
  return dm_db_exec(pstDb, pstJ->pcSql);
}

static void bf656_db_exec_done(dm_in int iRc, dm_io void *pvUser)
{
  bf656_db_sql_job_st *pstJ = (bf656_db_sql_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending--;
}

static void bf656_db_exec_sync(const char *pcSql)
{
  bf656_db_sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.pcSql = pcSql;
  stJ.iPending = 1;
  ASSERT_EQ(dm_db_submit(bf656_db_exec_job, bf656_db_exec_done, &stJ), DM_OK);
  bf656_wait_loop(&stJ.iPending);
  ASSERT_EQ(stJ.iRc, DM_OK);
}

static int bf656_db_query_ovr_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf656_db_query_ovr_st *pstQ = (bf656_db_query_ovr_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(
      pstDb, "SELECT spec_json FROM acct_asset WHERE kind='cli_override' AND name=?1;", &pstStmt);
  int iStep = 0;

  if (DM_OK != iRc)
    return iRc;
  ASSERT_EQ(dm_db_bind_text(pstStmt, 1, pstQ->pcVendor, -1), DM_OK);
  iStep = dm_db_step(pstStmt);
  if (DM_DB_ROW == iStep)
  {
    const char *pcSpec = dm_db_col_text(pstStmt, 0);
    pstQ->bFound = DM_TRUE;
    if (NULL != pcSpec)
      bf_str_copy(pstQ->acSpec, sizeof(pstQ->acSpec), pcSpec);
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static void bf656_db_query_ovr_done(dm_in int iRc, dm_io void *pvUser)
{
  bf656_db_query_ovr_st *pstQ = (bf656_db_query_ovr_st *)pvUser;
  pstQ->iRc = iRc;
  pstQ->iPending--;
}

static bool_t bf656_db_read_override_path(const char *pcVendor, char *pcPathOut, size_t uCap)
{
  bf656_db_query_ovr_st stQ;
  memset(&stQ, 0, sizeof(stQ));
  stQ.pcVendor = pcVendor;
  stQ.iPending = 1;
  if ((NULL != pcPathOut) && (uCap > 0u))
    pcPathOut[0] = '\0';
  ASSERT_EQ(dm_db_submit(bf656_db_query_ovr_job, bf656_db_query_ovr_done, &stQ), DM_OK);
  bf656_wait_loop(&stQ.iPending);
  ASSERT_EQ(stQ.iRc, DM_OK);
  if (DM_FALSE == stQ.bFound)
    return DM_FALSE;
  {
    dm_json_doc_t *pstDoc = dm_json_read(stQ.acSpec, strlen(stQ.acSpec), 4096u, NULL);
    ASSERT_TRUE(NULL != pstDoc);
    if ((NULL != pcPathOut) && (uCap > 0u))
    {
      bf_str_copy(pcPathOut, uCap, dm_json_str(dm_json_doc_root(pstDoc), "/path", ""));
    }
    dm_json_doc_free(pstDoc);
  }
  return DM_TRUE;
}

static void bf656_stack_init(const char *pcDir, const char *pcDbPath)
{
  bf_svc_proc_opt_st stProcOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_api_acp_hooks_st stAcpHooks;

  memset(&stProcOpt, 0, sizeof(stProcOpt));
  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  memset(&stAcpHooks, 0, sizeof(stAcpHooks));

  stRpcOpt.pcDataDir = pcDir;
  stRpcOpt.pcLocalDeviceID = "dev_bf656_iso";
  stRpcOpt.pfOnModelReprobe = bf_acp_probe_vendor_models_force;

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(pcDbPath), DM_OK);
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_usage_init(NULL), DM_OK);
  ASSERT_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  ASSERT_EQ(bf_api_acp_init(&stAcpHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);
}

static void bf656_stack_fini(bool_t bCloseDb)
{
  bf_api_acp_fini();
  bf_api_local_rpc_fini();
  bf_svc_usage_fini();
  bf_svc_proc_fini();
  if (DM_TRUE == bCloseDb)
  {
    dm_db_close();
  }
  bf656_drain_loop();
}

static void bf656_assert_harness_status(const char *pcRespJson, const char *pcVendor,
                                        const char *pcExpectedStatus, const char *pcExpectedPathOpt)
{
  dm_json_doc_t *pstDoc = dm_json_read(pcRespJson, strlen(pcRespJson), 32768u, NULL);
  const dm_json_val_t *pstRoot = NULL;
  uint32 u32I = 0u;
  bool_t bMatched = DM_FALSE;

  ASSERT_TRUE(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  for (u32I = 0u; u32I < 32u; u32I++)
  {
    char acPtr[64];
    const char *pcVid = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/harnesses/%u/vendor", (unsigned)u32I);
    pcVid = dm_json_str(pstRoot, acPtr, "");
    if ('\0' == pcVid[0])
    {
      break;
    }
    if (0 == strcmp(pcVid, pcVendor))
    {
      (void)snprintf(acPtr, sizeof(acPtr), "/harnesses/%u/status", (unsigned)u32I);
      ASSERT_STR_EQ(dm_json_str(pstRoot, acPtr, ""), pcExpectedStatus);
      if (NULL != pcExpectedPathOpt)
      {
        (void)snprintf(acPtr, sizeof(acPtr), "/harnesses/%u/path", (unsigned)u32I);
        ASSERT_STR_EQ(dm_json_str(pstRoot, acPtr, ""), pcExpectedPathOpt);
      }
      bMatched = DM_TRUE;
      break;
    }
  }
  dm_json_doc_free(pstDoc);
  ASSERT_TRUE(DM_TRUE == bMatched);
}

/* ---------- TC-656-01: Zero Host Discovery Under Populated PATH + Fixed Dirs ---------- */

static void test_tc_656_01_zero_host_discovery(void)
{
  bf656_env_guard_st stEnv;
  char acDir[512];
  char acBinDir[560];
  char acMarker[560];
  char acShim[560];
  char acOut[512];
  static const char *const s_apcVendors[] = {
      "claude", "codex", "gemini", "agy", "opencode", "claude-agent-acp", "CODEX.EXE",
  };
  uint32 u32I = 0u;

  bf656_env_save(&stEnv);
  bf656_make_tmp_dir("tc01", acDir, sizeof(acDir));
  (void)snprintf(acBinDir, sizeof(acBinDir), "%s/bin", acDir);
  (void)snprintf(acMarker, sizeof(acMarker), "%s/sentinel_hit.flag", acDir);
  (void)snprintf(acShim, sizeof(acShim), "%s/iso_shim.sh", acDir);

  bf656_setup_sentinels(acBinDir, acMarker);
  bf656_write_shim(acShim, "iso-shim 1.0.0", NULL);

  ASSERT_EQ(dm_os_setenv("PATH", acBinDir), 0);
  ASSERT_EQ(dm_os_setenv("HOME", acDir), 0);
  ASSERT_EQ(dm_os_setenv("BOTFLOW_NO_NMH_POINTER", "1"), 0);
  ASSERT_EQ(dm_os_setenv("BOTFLOW_E2E_NO_VENDOR_CLI", "1"), 0);

  ASSERT_EQ(catalog_cli_override_only_mode(), DM_TRUE);
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcVendors); u32I++)
  {
    ASSERT_EQ(catalog_find_bin_in_path(s_apcVendors[u32I], acOut, sizeof(acOut)), DM_FALSE);
  }
  ASSERT_EQ(catalog_find_bin_in_path(acShim, acOut, sizeof(acOut)), DM_TRUE);
  ASSERT_STR_EQ(acOut, acShim);
  ASSERT_EQ(bf656_file_exists(acMarker), DM_FALSE);

  bf656_env_restore(&stEnv);
  printf("[CASE] TC-656-01 PASS\n");
}

/* ---------- TC-656-02: Zero Host Probe Before/During 5712 + Quota/Updater Guards ---------- */

static void test_tc_656_02_zero_host_probe_5712(void)
{
  bf656_env_guard_st stEnv;
  char acDir[512];
  char acDb[560];
  char acBinDir[560];
  char acMarker[560];
  char acCodexShim[560];
  char acAcpShim[560];
  char acReq[1024];
  char acResp[8192];
  uint32 u32I = 0u;

  bf656_env_save(&stEnv);
  bf656_make_tmp_dir("tc02", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/bf656.db", acDir);
  (void)snprintf(acBinDir, sizeof(acBinDir), "%s/bin", acDir);
  (void)snprintf(acMarker, sizeof(acMarker), "%s/sentinel_hit.flag", acDir);
  (void)snprintf(acCodexShim, sizeof(acCodexShim), "%s/iso_codex.sh", acDir);
  (void)snprintf(acAcpShim, sizeof(acAcpShim), "%s/claude-agent-acp", acDir);

  bf656_setup_sentinels(acBinDir, acMarker);
  bf656_write_shim(acCodexShim, "codex-iso 2.0.0", NULL);
  bf656_write_shim(acAcpShim, "claude-acp-iso 1.0.0", NULL);

  ASSERT_EQ(dm_os_setenv("PATH", acBinDir), 0);
  ASSERT_EQ(dm_os_setenv("HOME", acDir), 0);
  ASSERT_EQ(dm_os_setenv("BOTFLOW_NO_NMH_POINTER", "1"), 0);
  ASSERT_EQ(dm_os_setenv("BOTFLOW_E2E_NO_VENDOR_CLI", "1"), 0);

  bf656_stack_init(acDir, acDb);

  /* 1. 5712 {} before any override -> all missing, 0 sentinel execution */
  ASSERT_EQ(bf656_call_5712("{}", acResp, sizeof(acResp)), DM_OK);
  for (u32I = 0u; u32I < (uint32)BF_VENDOR_COUNT; u32I++)
  {
    bf656_assert_harness_status(acResp, g_astBfVendors[u32I].pcID, "missing", "");
  }
  ASSERT_EQ(bf656_file_exists(acMarker), DM_FALSE);

  /* 2. Updater tick & quota prewarm stay silent under override-only mode */
  ASSERT_EQ(bf_acp__updater_tick_now(999999999ULL, bf_now_utc_ms()), 0u);
  (void)usage_quota_prewarm_available();
  bf656_drain_loop();
  ASSERT_EQ(bf656_file_exists(acMarker), DM_FALSE);

  /* 3. 5712 with explicit codex shim -> ONLY codex ok, others missing, 0 host spawns */
  (void)snprintf(acReq, sizeof(acReq), "{\"custom_paths\":{\"codex\":\"%s\"}}", acCodexShim);
  ASSERT_EQ(bf656_call_5712(acReq, acResp, sizeof(acResp)), DM_OK);
  bf656_assert_harness_status(acResp, "codex", "ok", acCodexShim);
  bf656_assert_harness_status(acResp, "claude", "missing", "");
  bf656_assert_harness_status(acResp, "gemini", "missing", "");
  ASSERT_EQ(bf656_file_exists(acMarker), DM_FALSE);

  /* 4. 5712 with claude-agent-acp custom shim -> never spawns companion claude sentinel */
  (void)snprintf(acReq, sizeof(acReq), "{\"custom_paths\":{\"claude\":\"%s\"}}", acAcpShim);
  ASSERT_EQ(bf656_call_5712(acReq, acResp, sizeof(acResp)), DM_OK);
  bf656_assert_harness_status(acResp, "claude", "ok", acAcpShim);
  ASSERT_EQ(bf656_file_exists(acMarker), DM_FALSE);

  bf656_stack_fini(DM_TRUE);
  bf656_env_restore(&stEnv);
  printf("[CASE] TC-656-02 PASS\n");
}

/* ---------- TC-656-03: Negative CTest — ACP Fallback Blocked & Bare Name Rejected ---------- */

static void test_tc_656_03_negative_acp_fallback_blocked(void)
{
  bf656_env_guard_st stEnv;
  char acDir[512];
  char acDb[560];
  char acBinDir[560];
  char acMarker[560];
  char acResp[8192];
  char acOvr[512];
  bf_acp_spawn_req_st stReq;
  uint32 u32Slot = 99u;

  bf656_env_save(&stEnv);
  bf656_make_tmp_dir("tc03", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/bf656.db", acDir);
  (void)snprintf(acBinDir, sizeof(acBinDir), "%s/bin", acDir);
  (void)snprintf(acMarker, sizeof(acMarker), "%s/sentinel_hit.flag", acDir);

  bf656_setup_sentinels(acBinDir, acMarker);
  ASSERT_EQ(dm_os_setenv("PATH", acBinDir), 0);
  ASSERT_EQ(dm_os_setenv("HOME", acDir), 0);
  ASSERT_EQ(dm_os_setenv("BOTFLOW_NO_NMH_POINTER", "1"), 0);
  ASSERT_EQ(dm_os_setenv("BOTFLOW_E2E_NO_VENDOR_CLI", "1"), 0);

  bf656_stack_init(acDir, acDb);

  /* 1. No claude override persisted -> bf_acp_acquire_slot MUST fail closed BF_PROC_E_BIN_MISSING
   */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "claude";
  stReq.pcPermMode = "default";
  stReq.pcCwd = acDir;
  stReq.i64ProjID = 1;
  stReq.i64BotID = 11;
  stReq.i64ConvID = 101;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Slot), BF_PROC_E_BIN_MISSING);
  ASSERT_EQ(u32Slot, 0u);
  ASSERT_EQ(bf656_file_exists(acMarker), DM_FALSE);

  /* 2. Bare vendor name override rejected DM_INVALID in 5712 (both custom_paths & custom_path) */
  ASSERT_EQ(bf656_call_5712("{\"custom_paths\":{\"codex\":\"codex\"}}", acResp, sizeof(acResp)),
            DM_INVALID);
  ASSERT_EQ(catalog_cli_override_get("codex", acOvr, sizeof(acOvr)), DM_FALSE);
  ASSERT_EQ(
      bf656_call_5712("{\"vendor\":\"claude\",\"custom_path\":\"claude\"}", acResp, sizeof(acResp)),
      DM_INVALID);
  ASSERT_EQ(catalog_cli_override_get("claude", acOvr, sizeof(acOvr)), DM_FALSE);

  /* 3. Strict type & unknown vendor validation */
  ASSERT_EQ(bf656_call_5712("{\"custom_paths\":{\"codex\":123}}", acResp, sizeof(acResp)),
            DM_INVALID);
  ASSERT_EQ(bf656_call_5712("{\"vendor\":\"bogus_vendor\",\"custom_path\":\"/tmp/x\"}", acResp,
                            sizeof(acResp)),
            BF_CAT_E_VENDOR_UNKNOWN);
  ASSERT_EQ(bf656_file_exists(acMarker), DM_FALSE);

  bf656_stack_fini(DM_TRUE);
  bf656_env_restore(&stEnv);
  printf("[CASE] TC-656-03 PASS\n");
}

/* ---------- TC-656-04: Durable 5712 Persistence & Simulated Restart Continuity ---------- */

static void test_tc_656_04_durable_persist_and_restart(void)
{
  bf656_env_guard_st stEnv;
  char acDir[512];
  char acDb[560];
  char acBinDir[560];
  char acMarker[560];
  char acCodexShim[560];
  char acClaudeShim[560];
  char acReq[1536];
  char acResp[8192];
  char acPath[512];
  bf_acp_spawn_req_st stReq;
  uint32 u32Slot = 0u;

  bf656_env_save(&stEnv);
  bf656_make_tmp_dir("tc04", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/bf656.db", acDir);
  (void)snprintf(acBinDir, sizeof(acBinDir), "%s/bin", acDir);
  (void)snprintf(acMarker, sizeof(acMarker), "%s/sentinel_hit.flag", acDir);
  (void)snprintf(acCodexShim, sizeof(acCodexShim), "%s/codex_shim.sh", acDir);
  (void)snprintf(acClaudeShim, sizeof(acClaudeShim), "%s/claude_shim.sh", acDir);

  bf656_setup_sentinels(acBinDir, acMarker);
  bf656_write_shim(acCodexShim, "codex-persist 1.1", NULL);
  bf656_write_shim(acClaudeShim, "claude-persist 1.2", NULL);

  ASSERT_EQ(dm_os_setenv("PATH", acBinDir), 0);
  ASSERT_EQ(dm_os_setenv("HOME", acDir), 0);
  ASSERT_EQ(dm_os_setenv("BOTFLOW_NO_NMH_POINTER", "1"), 0);
  ASSERT_EQ(dm_os_setenv("BOTFLOW_E2E_NO_VENDOR_CLI", "1"), 0);

  bf656_stack_init(acDir, acDb);

  (void)snprintf(acReq, sizeof(acReq), "{\"custom_paths\":{\"codex\":\"%s\",\"claude\":\"%s\"}}",
                 acCodexShim, acClaudeShim);
  ASSERT_EQ(bf656_call_5712(acReq, acResp, sizeof(acResp)), DM_OK);

  /* Immediately verify durable rows in SQLite before any extra pump */
  ASSERT_EQ(bf656_db_read_override_path("codex", acPath, sizeof(acPath)), DM_TRUE);
  ASSERT_STR_EQ(acPath, acCodexShim);
  ASSERT_EQ(bf656_db_read_override_path("claude", acPath, sizeof(acPath)), DM_TRUE);
  ASSERT_STR_EQ(acPath, acClaudeShim);

  /* Simulate full core restart on same DB */
  bf656_stack_fini(DM_TRUE);
  bf656_stack_init(acDir, acDb);

  ASSERT_EQ(catalog_cli_override_get("codex", acPath, sizeof(acPath)), DM_TRUE);
  ASSERT_STR_EQ(acPath, acCodexShim);
  ASSERT_EQ(catalog_cli_override_get("claude", acPath, sizeof(acPath)), DM_TRUE);
  ASSERT_STR_EQ(acPath, acClaudeShim);

  /* Unpersisted gemini still fails closed */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "gemini";
  stReq.pcPermMode = "default";
  stReq.pcCwd = acDir;
  stReq.i64ProjID = 1;
  stReq.i64BotID = 12;
  stReq.i64ConvID = 102;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Slot), BF_PROC_E_BIN_MISSING);

  /* Clear claude override -> DB row removed -> post-restart ACP fails closed */
  ASSERT_EQ(bf656_call_5712("{\"vendor\":\"claude\",\"custom_path\":\"\"}", acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(bf656_db_read_override_path("claude", acPath, sizeof(acPath)), DM_FALSE);

  bf656_stack_fini(DM_TRUE);
  bf656_stack_init(acDir, acDb);

  ASSERT_EQ(catalog_cli_override_get("claude", acPath, sizeof(acPath)), DM_FALSE);
  ASSERT_EQ(catalog_cli_override_get("codex", acPath, sizeof(acPath)), DM_TRUE);
  ASSERT_STR_EQ(acPath, acCodexShim);
  stReq.pcVendor = "claude";
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Slot), BF_PROC_E_BIN_MISSING);
  ASSERT_EQ(bf656_file_exists(acMarker), DM_FALSE);

  bf656_stack_fini(DM_TRUE);
  bf656_env_restore(&stEnv);
  printf("[CASE] TC-656-04 PASS\n");
}

/* ---------- TC-656-05: Negative CTest — Abort, Post-Commit Readback Mismatch & Closed DB
 * ---------- */

static void test_tc_656_05_negative_db_persist_failures(void)
{
  bf656_env_guard_st stEnv;
  char acDir[512];
  char acDb[560];
  char acBinDir[560];
  char acMarker[560];
  char acShimHit[560];
  char acCodexShim[560];
  char acReq[1024];
  char acResp[8192];
  char acPath[512];
  bf_acp_spawn_req_st stReq;
  bf_cat_cli_override_ent_st stEnt;
  bf656_op_wait_st stOp;
  uint32 u32Slot = 0u;
  int iRc = DM_OK;

  bf656_env_save(&stEnv);
  bf656_make_tmp_dir("tc05", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/bf656.db", acDir);
  (void)snprintf(acBinDir, sizeof(acBinDir), "%s/bin", acDir);
  (void)snprintf(acMarker, sizeof(acMarker), "%s/sentinel_hit.flag", acDir);
  (void)snprintf(acShimHit, sizeof(acShimHit), "%s/shim_probe_hit.flag", acDir);
  (void)snprintf(acCodexShim, sizeof(acCodexShim), "%s/codex_shim.sh", acDir);

  bf656_setup_sentinels(acBinDir, acMarker);
  bf656_write_shim(acCodexShim, "codex-neg 1.0", acShimHit);

  ASSERT_EQ(dm_os_setenv("PATH", acBinDir), 0);
  ASSERT_EQ(dm_os_setenv("HOME", acDir), 0);
  ASSERT_EQ(dm_os_setenv("BOTFLOW_NO_NMH_POINTER", "1"), 0);
  ASSERT_EQ(dm_os_setenv("BOTFLOW_E2E_NO_VENDOR_CLI", "1"), 0);

  bf656_stack_init(acDir, acDb);
  (void)snprintf(acReq, sizeof(acReq), "{\"custom_paths\":{\"codex\":\"%s\"}}", acCodexShim);

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "codex";
  stReq.pcPermMode = "default";
  stReq.pcCwd = acDir;
  stReq.i64ProjID = 1;
  stReq.i64BotID = 15;
  stReq.i64ConvID = 105;

  /* 5a. BEFORE INSERT ABORT trigger -> 5712 fails, 0 mem mutation, 0 probe, 0 DB row */
  bf656_db_exec_sync(
      "CREATE TRIGGER trig_fail_cli_ovr BEFORE INSERT ON acct_asset "
      "WHEN NEW.kind='cli_override' BEGIN SELECT RAISE(ABORT, 'injected_persist_fail'); END;");
  iRc = bf656_call_5712(acReq, acResp, sizeof(acResp));
  ASSERT_TRUE(DM_OK != iRc);
  ASSERT_EQ(catalog_cli_override_get("codex", acPath, sizeof(acPath)), DM_FALSE);
  ASSERT_EQ(bf656_file_exists(acShimHit), DM_FALSE);
  ASSERT_EQ(bf656_db_read_override_path("codex", acPath, sizeof(acPath)), DM_FALSE);
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Slot), BF_PROC_E_BIN_MISSING);
  bf656_db_exec_sync("DROP TRIGGER trig_fail_cli_ovr;");

  /* 5b-1. AFTER INSERT UPDATE trigger corrupting spec_json: commit succeeds, readback catches DM_IO
   */
  bf656_db_exec_sync(
      "CREATE TRIGGER trig_corrupt_cli_ovr AFTER INSERT ON acct_asset "
      "WHEN NEW.kind='cli_override' BEGIN "
      "UPDATE acct_asset SET spec_json='{\"path\":\"/corrupted/wrong\"}' WHERE id=NEW.id; END;");
  iRc = bf656_call_5712(acReq, acResp, sizeof(acResp));
  ASSERT_EQ(iRc, DM_IO);
  ASSERT_EQ(catalog_cli_override_get("codex", acPath, sizeof(acPath)), DM_FALSE);
  ASSERT_EQ(bf656_file_exists(acShimHit), DM_FALSE);
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Slot), BF_PROC_E_BIN_MISSING);
  bf656_db_exec_sync("DROP TRIGGER trig_corrupt_cli_ovr;");
  bf656_db_exec_sync("DELETE FROM acct_asset WHERE kind='cli_override';");

  /* 5b-2. AFTER INSERT DELETE trigger: commit succeeds, readback catches missing row DM_IO */
  bf656_db_exec_sync("CREATE TRIGGER trig_drop_cli_ovr AFTER INSERT ON acct_asset "
                     "WHEN NEW.kind='cli_override' BEGIN "
                     "DELETE FROM acct_asset WHERE id=NEW.id; END;");
  iRc = bf656_call_5712(acReq, acResp, sizeof(acResp));
  ASSERT_EQ(iRc, DM_IO);
  ASSERT_EQ(catalog_cli_override_get("codex", acPath, sizeof(acPath)), DM_FALSE);
  ASSERT_EQ(bf656_file_exists(acShimHit), DM_FALSE);
  bf656_db_exec_sync("DROP TRIGGER trig_drop_cli_ovr;");

  /* Verify durable DB state after simulated restart matches empty DB */
  bf656_stack_fini(DM_TRUE);
  bf656_stack_init(acDir, acDb);
  ASSERT_EQ(catalog_cli_override_get("codex", acPath, sizeof(acPath)), DM_FALSE);
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Slot), BF_PROC_E_BIN_MISSING);

  /* 5c. Closed-DB DM_LINK_ERR_STATE fail-closed (NEVER swallowed as DM_OK) */
  dm_db_close();
  memset(&stEnt, 0, sizeof(stEnt));
  bf_str_copy(stEnt.acVendor, sizeof(stEnt.acVendor), "codex");
  bf_str_copy(stEnt.acPath, sizeof(stEnt.acPath), acCodexShim);
  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ(catalog_cli_overrides_set_batch(&stEnt, 1u, bf656_on_op_done, &stOp),
            DM_LINK_ERR_STATE);
  ASSERT_EQ(catalog_cli_override_get("codex", acPath, sizeof(acPath)), DM_FALSE);
  ASSERT_EQ(bf656_call_5712(acReq, acResp, sizeof(acResp)), DM_LINK_ERR_STATE);
  ASSERT_EQ(catalog_cli_override_get("codex", acPath, sizeof(acPath)), DM_FALSE);
  ASSERT_EQ(bf656_file_exists(acShimHit), DM_FALSE);
  ASSERT_EQ(bf656_file_exists(acMarker), DM_FALSE);

  bf656_stack_fini(DM_FALSE);
  bf656_env_restore(&stEnv);
  printf("[CASE] TC-656-05 PASS\n");
}

/* ---------- TC-656-06: Production Parity When Gate Unset ---------- */

static void test_tc_656_06_production_parity(void)
{
  bf656_env_guard_st stEnv;
  char acDir[512];
  char acBinDir[560];
  char acMarker[560];
  char acOut[512];
  char acExp[640];

  bf656_env_save(&stEnv);
  bf656_make_tmp_dir("tc06", acDir, sizeof(acDir));
  (void)snprintf(acBinDir, sizeof(acBinDir), "%s/bin", acDir);
  (void)snprintf(acMarker, sizeof(acMarker), "%s/sentinel_hit.flag", acDir);
  (void)snprintf(acExp, sizeof(acExp), "%s/codex", acBinDir);

  bf656_setup_sentinels(acBinDir, acMarker);
  ASSERT_EQ(dm_os_setenv("PATH", acBinDir), 0);
  ASSERT_EQ(dm_os_setenv("HOME", acDir), 0);
  (void)dm_os_unsetenv("BOTFLOW_E2E_NO_VENDOR_CLI");

  ASSERT_EQ(catalog_cli_override_only_mode(), DM_FALSE);
  ASSERT_EQ(catalog_find_bin_in_path("codex", acOut, sizeof(acOut)), DM_TRUE);
  ASSERT_STR_EQ(acOut, acExp);

  ASSERT_EQ(dm_os_setenv("BOTFLOW_E2E_NO_VENDOR_CLI", "0"), 0);
  ASSERT_EQ(catalog_cli_override_only_mode(), DM_FALSE);
  ASSERT_EQ(catalog_find_bin_in_path("codex", acOut, sizeof(acOut)), DM_TRUE);

  bf656_env_restore(&stEnv);
  printf("[CASE] TC-656-06 PASS\n");
}

static bool_t bf656_should_run(const char *pcFilter, const char *pcCaseID)
{
  if ((NULL == pcFilter) || ('\0' == pcFilter[0]))
  {
    return DM_TRUE;
  }
  return (NULL != strstr(pcCaseID, pcFilter)) ? DM_TRUE : DM_FALSE;
}

int main(int argc, char **argv)
{
  const char *pcFilter = (argc > 1) ? argv[1] : NULL;
  uint32 u32Executed = 0u;

  if (DM_TRUE == bf656_should_run(pcFilter, "TC-656-01"))
  {
    test_tc_656_01_zero_host_discovery();
    u32Executed++;
  }
  if (DM_TRUE == bf656_should_run(pcFilter, "TC-656-02"))
  {
    test_tc_656_02_zero_host_probe_5712();
    u32Executed++;
  }
  if (DM_TRUE == bf656_should_run(pcFilter, "TC-656-03"))
  {
    test_tc_656_03_negative_acp_fallback_blocked();
    u32Executed++;
  }
  if (DM_TRUE == bf656_should_run(pcFilter, "TC-656-04"))
  {
    test_tc_656_04_durable_persist_and_restart();
    u32Executed++;
  }
  if (DM_TRUE == bf656_should_run(pcFilter, "TC-656-05"))
  {
    test_tc_656_05_negative_db_persist_failures();
    u32Executed++;
  }
  if (DM_TRUE == bf656_should_run(pcFilter, "TC-656-06"))
  {
    test_tc_656_06_production_parity();
    u32Executed++;
  }

  ASSERT_TRUE(u32Executed > 0u);
  (void)dm_loop_close(dm_default_loop());
  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leaked: %zu bytes\n", dm_mem_leaked_bytes());
    return 1;
  }
  printf("[ALL PASS] test_bf656_isolation_persist (cases_executed=%u, leaked_bytes=0)\n",
         (unsigned)u32Executed);
  return 0;
}
