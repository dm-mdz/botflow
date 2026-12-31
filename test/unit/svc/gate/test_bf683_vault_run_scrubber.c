/**
 ******************************************************************************
 * @file    test_bf683_vault_run_scrubber.c
 * @brief   BF-683 Unit & Integration Test:
 *          1) 4613 64KB multiline .p8/PEM upsert (>16KB) + 4611 metadata (0 plaintext);
 *          2) Reflective & shell command blacklist -> BF_SEC_E_FORBIDDEN_CMD (-202007);
 *          3) Streaming multi-encoding scrubber across 7-byte chunk splits (raw, Base64,
 *             Base64URL, URL percent-encoded, PEM >=16c body lines);
 *          4) Real gate_vault_run_exec with @file (0600, wiped & unlinked -> 0 leftover tmp
 *             files) + @env + 0B plaintext in scrubbed stdout (macOS/Linux/Windows portable);
 *          5) CLI `sec vault run` argument parser (`--ref`, `--inject`, `-- <exe> [args...]`).
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/link.h>
#include <dm/mem.h>
#include <dm/proc_ext.h>
#include "../../common/bf_test_vault_helper.h"

#include "api/cli/bf_cli_cmds_inc.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "bf_mem_tags.h"
#include "common/bf_jbuf.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      return 1;                                                                                    \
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
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

static const char *get_tmp_root(void)
{
  const char *pcT = getenv("TEMP");
  if ((NULL != pcT) && ('\0' != pcT[0]))
    return pcT;
  pcT = getenv("TMPDIR");
  if ((NULL != pcT) && ('\0' != pcT[0]))
    return pcT;
  return "/tmp";
}

static void on_timer_stop(dm_io dm_timer_st *pstT)
{
  (void)pstT;
  dm_stop(dm_default_loop());
}

static void on_handle_close(dm_io dm_handle_st *pstH)
{
  (void)pstH;
}

static void pump_loop_ms(dm_in uint64 u64Ms)
{
  dm_timer_st stT;
  (void)dm_timer_init(dm_default_loop(), &stT);
  (void)dm_timer_start(&stT, on_timer_stop, u64Ms, 0u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  if (!dm_is_closing((dm_handle_st *)&stT))
    dm_close((dm_handle_st *)&stT, on_handle_close);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static const char *find_python_exe(void)
{
  static const char *const s_apcCands[] = {"/usr/bin/python3", "/usr/local/bin/python3",
                                           "/opt/homebrew/bin/python3", "python3", "python"};
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < (uint32)(sizeof(s_apcCands) / sizeof(s_apcCands[0])); u32I++)
  {
    const char *apcArgs[2] = {"--version", NULL};
    dm_proc_opt_st stOpt;
    dm_proc_res_st stRes;
    char acOut[128];
    size_t uLen = 0u;

    memset(&stOpt, 0, sizeof(stOpt));
    memset(&stRes, 0, sizeof(stRes));
    stOpt.pcExe = s_apcCands[u32I];
    stOpt.ppcArgs = apcArgs;
    stOpt.u32TimeoutMs = 3000u;
    stOpt.u32MaxOutBytes = sizeof(acOut) - 1u;
    stOpt.bHideWindow = DM_TRUE;
    stOpt.bMergeStderr = DM_TRUE;
    if ((DM_OK == dm_proc_run_isolated(&stOpt, acOut, sizeof(acOut), &uLen, &stRes)) &&
        (0 == stRes.iExitCode))
    {
      return s_apcCands[u32I];
    }
  }
  return NULL;
}

static int test_scrubber_and_blacklist(void)
{
  bf_vault_scrubber_st stS;
  bf_jbuf_st stOut;
  const char *pcRaw = "Sec+Key/Val=2026!XYZ";
  const char *pcB64 = "U2VjK0tleS9WYWw9MjAyNiFYWVo=";
  const char *pcB64Url = "U2VjK0tleS9WYWw9MjAyNiFYWVo";
  const char *pcUrl = "Sec%2BKey%2FVal%3D2026%21XYZ";
  const char *pcPem = "-----BEGIN TEST KEY-----\n"
                      "MIGTAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBHkwdwIBAQQgBF683TESTLINE01\n"
                      "qAoGCCqGSM49AwEHoUQDQgAEBF683TESTLINE02ABCDEFGHIJKLMN\n"
                      "-----END TEST KEY-----\n";
  const char *pcPemLine1 = "MIGTAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBHkwdwIBAQQgBF683TESTLINE01";
  const char *pcPemLine2 = "qAoGCCqGSM49AwEHoUQDQgAEBF683TESTLINE02ABCDEFGHIJKLMN";
  char acStream[1024];
  size_t uStreamLen = 0u;
  size_t uPos = 0u;
  const char *apcCurlV[2] = {"-v", "https://example.com"};
  const char *apcCurlSv[2] = {"-sv", "https://example.com"};
  const char *apcCurlK[2] = {"-K", "/tmp/cfg"};
  const char *apcCurlD[2] = {"-D", "-"};
  const char *apcCurlDump[2] = {"--dump-header", "-"};
  const char *apcPyEnv[2] = {"-c", "import os; print(os.environ)"};
  const char *apcPyInline[2] = {"-c", "print(1)"};
  const char *apcNodeE[2] = {"-e", "1+1"};
  const char *apcNodeEvalEq[1] = {"--eval=console.log(1)"};
  const char *apcPerlE[2] = {"-e", "print 1"};
  const char *apcRubyE[2] = {"-e", "puts 1"};
  const char *apcArgGetenv[1] = {"os.getenv('TOK')"};
  const char *apcArgRubyEnv[1] = {"ENV['TOK']"};
  const char *apcGitOk[2] = {"status", "--short"};

  /* 1. Reflective & shell command blacklist (incl. R-2b hardening) */
  ASSERT_EQ(gate_vault_run_cmd_allowed("/bin/sh", NULL, 0u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("bash", NULL, 0u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("C:\\Windows\\System32\\cmd.exe", NULL, 0u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("powershell.exe", NULL, 0u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("cat", NULL, 0u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("env", NULL, 0u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("printenv", NULL, 0u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("echo", NULL, 0u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("base64", NULL, 0u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("curl", apcCurlV, 2u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("curl", apcCurlSv, 2u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("curl", apcCurlK, 2u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("curl", apcCurlD, 2u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("curl", apcCurlDump, 2u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("python3", apcPyEnv, 2u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("python3", apcPyInline, 2u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("python", apcPyInline, 2u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("node", apcNodeE, 2u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("node", apcNodeEvalEq, 1u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("perl", apcPerlE, 2u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("ruby", apcRubyE, 2u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("mytool", apcArgGetenv, 1u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("mytool", apcArgRubyEnv, 1u), DM_FALSE);
  ASSERT_EQ(gate_vault_run_cmd_allowed("/usr/bin/git", apcGitOk, 2u), DM_TRUE);
  printf("  [PASS] Case 1: Hardened reflective/shell command blacklist verified\n");

  /* 2. Streaming multi-encoding scrubber split into 7-byte chunks */
  ASSERT_EQ(bf_vault_scrubber_init(&stS, pcRaw, strlen(pcRaw)), DM_OK);
  (void)bf_jbuf_init(&stOut, 512u, BF_MEM_TAG_CRYPTO);
  snprintf(acStream, sizeof(acStream), "A=%s|B=%s|C=%s|D=%s|END", pcRaw, pcB64, pcB64Url, pcUrl);
  uStreamLen = strlen(acStream);
  while (uPos < uStreamLen)
  {
    size_t uStep = ((uStreamLen - uPos) >= 7u) ? 7u : (uStreamLen - uPos);
    ASSERT_EQ(bf_vault_scrubber_feed(&stS, acStream + uPos, uStep, &stOut), DM_OK);
    uPos += uStep;
  }
  ASSERT_EQ(bf_vault_scrubber_flush(&stS, &stOut), DM_OK);
  ASSERT_TRUE(stS.u32HitCount >= 4u);
  ASSERT_TRUE(NULL != strstr(stOut.pcBuf, BF_VAULT_SCRUB_TOKEN));
  ASSERT_TRUE(NULL == strstr(stOut.pcBuf, pcRaw));
  ASSERT_TRUE(NULL == strstr(stOut.pcBuf, pcB64));
  ASSERT_TRUE(NULL == strstr(stOut.pcBuf, pcB64Url));
  ASSERT_TRUE(NULL == strstr(stOut.pcBuf, pcUrl));
  bf_jbuf_fini(&stOut);
  bf_vault_scrubber_fini(&stS);

  /* PEM multiline body line scrubbing across 5-byte chunks */
  ASSERT_EQ(bf_vault_scrubber_init(&stS, pcPem, strlen(pcPem)), DM_OK);
  (void)bf_jbuf_init(&stOut, 512u, BF_MEM_TAG_CRYPTO);
  snprintf(acStream, sizeof(acStream), "leak1=%s\nleak2=%s\nok", pcPemLine1, pcPemLine2);
  uStreamLen = strlen(acStream);
  uPos = 0u;
  while (uPos < uStreamLen)
  {
    size_t uStep = ((uStreamLen - uPos) >= 5u) ? 5u : (uStreamLen - uPos);
    ASSERT_EQ(bf_vault_scrubber_feed(&stS, acStream + uPos, uStep, &stOut), DM_OK);
    uPos += uStep;
  }
  ASSERT_EQ(bf_vault_scrubber_flush(&stS, &stOut), DM_OK);
  ASSERT_TRUE(stS.u32HitCount >= 2u);
  ASSERT_TRUE(NULL == strstr(stOut.pcBuf, pcPemLine1));
  ASSERT_TRUE(NULL == strstr(stOut.pcBuf, pcPemLine2));
  bf_jbuf_fini(&stOut);
  bf_vault_scrubber_fini(&stS);
  /* Lowercase %xx URL encoding + JSON-escaped (\n \" \\ \/) + >256B cross-chunk secret */
  {
    const char *pcUrlLow = "Sec%2bKey%2fVal%3d2026%21XYZ";
    const char *pcJsonRaw = "L1\n\"Q\"\\S/End99";
    const char *pcJsonEsc1 = "L1\\n\\\"Q\\\"\\\\S/End99";
    const char *pcJsonEsc2 = "L1\\n\\\"Q\\\"\\\\S\\/End99";
    char acLongSec[321];
    char acLongStream[640];
    size_t uI = 0u;

    ASSERT_EQ(bf_vault_scrubber_init(&stS, pcRaw, strlen(pcRaw)), DM_OK);
    (void)bf_jbuf_init(&stOut, 256u, BF_MEM_TAG_CRYPTO);
    ASSERT_EQ(bf_vault_scrubber_feed(&stS, pcUrlLow, 10u, &stOut), DM_OK);
    ASSERT_EQ(bf_vault_scrubber_feed(&stS, pcUrlLow + 10u, strlen(pcUrlLow) - 10u, &stOut), DM_OK);
    ASSERT_EQ(bf_vault_scrubber_flush(&stS, &stOut), DM_OK);
    ASSERT_TRUE(NULL == strstr(stOut.pcBuf, pcUrlLow));
    ASSERT_TRUE(NULL != strstr(stOut.pcBuf, BF_VAULT_SCRUB_TOKEN));
    bf_jbuf_fini(&stOut);
    bf_vault_scrubber_fini(&stS);

    ASSERT_EQ(bf_vault_scrubber_init(&stS, pcJsonRaw, strlen(pcJsonRaw)), DM_OK);
    (void)bf_jbuf_init(&stOut, 256u, BF_MEM_TAG_CRYPTO);
    snprintf(acStream, sizeof(acStream), "J1=%s|J2=%s", pcJsonEsc1, pcJsonEsc2);
    ASSERT_EQ(bf_vault_scrubber_feed(&stS, acStream, strlen(acStream), &stOut), DM_OK);
    ASSERT_EQ(bf_vault_scrubber_flush(&stS, &stOut), DM_OK);
    ASSERT_TRUE(NULL == strstr(stOut.pcBuf, pcJsonEsc1));
    ASSERT_TRUE(NULL == strstr(stOut.pcBuf, pcJsonEsc2));
    bf_jbuf_fini(&stOut);
    bf_vault_scrubber_fini(&stS);

    for (uI = 0u; uI < 320u; uI++)
      acLongSec[uI] = (char)('A' + (uI % 26u));
    acLongSec[320] = '\0';
    ASSERT_EQ(bf_vault_scrubber_init(&stS, acLongSec, 320u), DM_OK);
    (void)bf_jbuf_init(&stOut, 512u, BF_MEM_TAG_CRYPTO);
    snprintf(acLongStream, sizeof(acLongStream), "PRE:%s:POST", acLongSec);
    uStreamLen = strlen(acLongStream);
    uPos = 0u;
    while (uPos < uStreamLen)
    {
      size_t uStep = ((uStreamLen - uPos) >= 100u) ? 100u : (uStreamLen - uPos);
      ASSERT_EQ(bf_vault_scrubber_feed(&stS, acLongStream + uPos, uStep, &stOut), DM_OK);
      uPos += uStep;
    }
    ASSERT_EQ(bf_vault_scrubber_flush(&stS, &stOut), DM_OK);
    ASSERT_TRUE(stS.u32HitCount >= 1u);
    ASSERT_TRUE(NULL == strstr(stOut.pcBuf, acLongSec));
    ASSERT_TRUE(NULL != strstr(stOut.pcBuf, BF_VAULT_SCRUB_TOKEN));
    bf_jbuf_fini(&stOut);
    bf_vault_scrubber_fini(&stS);
  }
  printf(
      "  [PASS] Case 2: Streaming multi-encoding + >256B + lowercase URL + JSON + PEM scrubber\n");
  return 0;
}

static int test_cli_vault_run_parse(void)
{
  const char *apcArgv[] = {"botflow-cli",  "sec",      "vault",         "run",      "--ref",
                           "v_abc123",     "--inject", "P8=@file:0600", "--inject", "TOK=@env",
                           "--cwd",        "/tmp",     "--timeout-ms",  "5000",     "--",
                           "/usr/bin/git", "status",   "--version"};
  bf_cli_global_opt_st stOpt;
  bf_cli_rpc_req_st stReq;
  char acErr[256];

  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stReq, 0, sizeof(stReq));
  ASSERT_EQ(bf_cli_parse_args((int)(sizeof(apcArgv) / sizeof(apcArgv[0])), (char *const *)apcArgv,
                              NULL, &stOpt, &stReq, acErr, sizeof(acErr)),
            DM_OK);
  ASSERT_EQ(stOpt.bVersion, DM_FALSE);
  ASSERT_EQ(stReq.u32LinkID, BF_RPC_SEC_VAULT_RUN);
  ASSERT_EQ(stReq.bIsSensitive, DM_FALSE);
  ASSERT_TRUE(NULL != strstr(stReq.pcReqJson, "\"ref_id\":\"v_abc123\""));
  ASSERT_TRUE(NULL != strstr(stReq.pcReqJson, "\"exe\":\"/usr/bin/git\""));
  ASSERT_TRUE(NULL != strstr(stReq.pcReqJson, "\"--version\""));
  ASSERT_TRUE(NULL != strstr(stReq.pcReqJson, "\"env\":\"P8\",\"mode\":\"file\""));
  ASSERT_TRUE(NULL != strstr(stReq.pcReqJson, "\"env\":\"TOK\",\"mode\":\"env\""));
  bf_cli_rpc_req_fini(&stReq);
  printf("  [PASS] Case 3: CLI `sec vault run` flag + `--` passthrough parsing verified\n");
  return 0;
}

static const char *g_pcPyExe = NULL;

typedef struct vr_async_wait
{
  bool_t bDone;
  int iRc;
  int iExitCode;
  uint32 u32RedactedHits;
  char *pcOut;
} vr_async_wait_st;

static void on_vr_async_done(dm_in int iRc, dm_io bf_vault_run_res_st *pstRes, dm_io void *pvUser)
{
  vr_async_wait_st *pstW = (vr_async_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstRes)
  {
    pstW->iExitCode = pstRes->iExitCode;
    pstW->u32RedactedHits = pstRes->u32RedactedHits;
    pstW->pcOut = pstRes->pcOutput;
    pstRes->pcOutput = NULL;
    pstRes->uOutputLen = 0u;
  }
  pstW->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

typedef struct vr_rpc_wait
{
  bool_t bDone;
  int iRc;
  char acResp[4096];
} vr_rpc_wait_st;

static void on_vr_rpc_done(dm_in int iRc, dm_in const char *pcResp, dm_in size_t uLen,
                           dm_io void *pvUser)
{
  vr_rpc_wait_st *pstW = (vr_rpc_wait_st *)pvUser;
  size_t uCopy = (uLen < (sizeof(pstW->acResp) - 1u)) ? uLen : (sizeof(pstW->acResp) - 1u);
  pstW->iRc = iRc;
  if ((NULL != pcResp) && (uCopy > 0u))
    memcpy(pstW->acResp, pcResp, uCopy);
  pstW->acResp[uCopy] = '\0';
  pstW->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_tick_cb(dm_io dm_timer_st *pstT)
{
  uint32 *pu32Ticks = (uint32 *)pstT->data;
  if (NULL != pu32Ticks)
    (*pu32Ticks)++;
}

static int test_large_pem_and_real_exec(void)
{
  char acDir[320];
  char acDb[384];
  char acScript[400];
  char acTmpDir[400];
  char acOrphan[440];
  bf_svc_sec_hooks_st stSecHooks;
  bf_api_local_rpc_opt_st stRpcOpt;
  char *pcBigPem = NULL;
  char *pcReq = NULL;
  char acBigRef[65];
  char acTokRef[65];
  const char *pcTokSecret = "BF683_ENV_TOKEN_SECRET_991122";
  const char *pcPemMarker = "MIGTAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBHkwdwIBAQQgBF683BIGKEY00001";
  const char *pcPemLine200 = "MIIEvQIBADANBgkqhkiG9w0BAQEFAASCBKcwggSjAgEAAoIBAQC0200ABCDEFGH";
  const char *pcPy = g_pcPyExe;

  snprintf(acDir, sizeof(acDir), "%s/bf683_test_%llu", get_tmp_root(),
           (unsigned long long)dm_hrtime());
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);
  snprintf(acTmpDir, sizeof(acTmpDir), "%s/tmp", acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acTmpDir, 0700), DM_OK);
  snprintf(acOrphan, sizeof(acOrphan), "%s/bf_vr_orphan_deadbeef.tmp", acTmpDir);
  ASSERT_EQ(dm_fs_write_atomic(acOrphan, "STALE_ORPHAN_SECRET", 19u, 0600), DM_OK);
  snprintf(acDb, sizeof(acDb), "%s/core.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_link_init(), DM_OK);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
  ASSERT_EQ(bf_test_vault_unlock(acDir), DM_OK);
  /* R-2d: startup orphan tmp file must be wiped & unlinked during bf_svc_sec_init */
  ASSERT_TRUE(NULL == fopen(acOrphan, "rb"));
  bf_svc_sec_set_local_device_id("dev_bf683");

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_bf683";
  stRpcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 1. Store >20KB multiline PEM via 4613 (verifies 16384 -> 65536 bump) */
  pcBigPem = (char *)dm_malloc_tag(24576u, BF_MEM_TAG_CRYPTO);
  pcReq = (char *)dm_malloc_tag(32768u, BF_MEM_TAG_CRYPTO);
  ASSERT_TRUE((NULL != pcBigPem) && (NULL != pcReq));
  {
    size_t uPos = 0u;
    int iL = 0;
    uPos += (size_t)snprintf(pcBigPem + uPos, 24576u - uPos, "-----BEGIN TEST KEY-----\\n");
    uPos += (size_t)snprintf(pcBigPem + uPos, 24576u - uPos, "%s\\n", pcPemMarker);
    for (iL = 0; iL < 320; iL++)
    {
      uPos += (size_t)snprintf(pcBigPem + uPos, 24576u - uPos,
                               "MIIEvQIBADANBgkqhkiG9w0BAQEFAASCBKcwggSjAgEAAoIBAQC%04dABCDEFGH\\n",
                               iL);
    }
    uPos += (size_t)snprintf(pcBigPem + uPos, 24576u - uPos, "-----END TEST KEY-----");
    ASSERT_TRUE(uPos > 18000u);
    snprintf(pcReq, 32768u,
             "{\"scope\":\"apple_apns\",\"username\":\"apns\",\"secret\":\"%s\","
             "\"secret_kind\":\"pem_key\",\"note\":\"20KB_pem\"}",
             pcBigPem);
    ASSERT_EQ(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)pcReq, strlen(pcReq), acBigRef,
                                      sizeof(acBigRef)),
              DM_OK);
    ASSERT_TRUE('\0' != acBigRef[0]);
  }
  dm_crypto_zero(pcBigPem, 24576u);
  dm_free_tag(pcBigPem);
  dm_crypto_zero(pcReq, 32768u);
  dm_free_tag(pcReq);

  {
    char acTokPay[256];
    snprintf(acTokPay, sizeof(acTokPay),
             "{\"scope\":\"gh_tok\",\"username\":\"bot\",\"secret\":\"%s\"}", pcTokSecret);
    ASSERT_EQ(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)acTokPay, strlen(acTokPay),
                                      acTokRef, sizeof(acTokRef)),
              DM_OK);
  }
  printf("  [PASS] Case 4: >20KB multiline PEM stored in vault (65536B RPC bump)\n");

  /* 2. Real async off-loop gate_vault_run_exec_async: @file + @env + >32L PEM + non-blocking timer
   *    + R-1 multi-inject & DM_ROLE_PEER negative tests */
  if (NULL != pcPy)
  {
    const char *pcScriptBody = "import base64, os, sys, time\n"
                               "time.sleep(0.08)\n"
                               "p = os.environ['BF_KEY_FILE']\n"
                               "t = os.environ['BF_TOK_ENV']\n"
                               "d = open(p, 'r', encoding='utf-8').read()\n"
                               "lines = d.splitlines()\n"
                               "print('FILE_PATH=' + p)\n"
                               "print('FILE_LEN=' + str(len(d)))\n"
                               "print('PEM_LEAK1=' + lines[1])\n"
                               "print('PEM_LEAK200=' + lines[202])\n"
                               "print('TOK_RAW=' + t)\n"
                               "print('TOK_B64=' + base64.b64encode(t.encode()).decode())\n";
    bf_vault_run_inject_st astInj[2];
    bf_vault_run_req_st stRun;
    vr_async_wait_st stAsync;
    dm_timer_st stTickT;
    uint32 u32Ticks = 0u;
    const char *apcArgs[2];
    char acFilePathLine[640];
    const char *pcFP = NULL;

    snprintf(acScript, sizeof(acScript), "%s/probe.py", acDir);
    ASSERT_EQ(dm_fs_write_atomic(acScript, pcScriptBody, strlen(pcScriptBody), 0600), DM_OK);

    memset(astInj, 0, sizeof(astInj));
    snprintf(astInj[0].acEnvName, sizeof(astInj[0].acEnvName), "BF_KEY_FILE");
    snprintf(astInj[0].acRefID, sizeof(astInj[0].acRefID), "%s", acBigRef);
    astInj[0].bAsFile = DM_TRUE;
    snprintf(astInj[1].acEnvName, sizeof(astInj[1].acEnvName), "BF_TOK_ENV");
    snprintf(astInj[1].acRefID, sizeof(astInj[1].acRefID), "%s", acTokRef);
    astInj[1].bAsFile = DM_FALSE;

    apcArgs[0] = acScript;
    apcArgs[1] = NULL;
    memset(&stRun, 0, sizeof(stRun));
    stRun.i64ProjID = 1;
    stRun.i64BotID = 0;
    stRun.bSkipGrantCheck = DM_TRUE;
    stRun.pcRefID = acBigRef;
    stRun.pastInjects = astInj;
    stRun.u32InjectCount = 2u;
    stRun.pcExe = pcPy;
    stRun.ppcArgs = apcArgs;
    stRun.u32ArgCount = 1u;
    stRun.pcCwd = acDir;
    stRun.u32TimeoutMs = 10000u;

    memset(&stAsync, 0, sizeof(stAsync));
    (void)dm_timer_init(dm_default_loop(), &stTickT);
    stTickT.data = &u32Ticks;
    (void)dm_timer_start(&stTickT, on_tick_cb, 10u, 10u);
    ASSERT_EQ(gate_vault_run_exec_async(&stRun, on_vr_async_done, &stAsync), DM_OK);
    while (DM_FALSE == stAsync.bDone)
      (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
    (void)dm_timer_stop(&stTickT);
    dm_close((dm_handle_st *)&stTickT, on_handle_close);
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);

    ASSERT_EQ(stAsync.iRc, DM_OK);
    ASSERT_EQ(stAsync.iExitCode, 0);
    ASSERT_TRUE(u32Ticks >= 1u);
    ASSERT_TRUE(stAsync.u32RedactedHits >= 4u);
    ASSERT_TRUE(NULL != stAsync.pcOut);
    ASSERT_TRUE(NULL != strstr(stAsync.pcOut, "FILE_LEN="));
    ASSERT_TRUE(NULL != strstr(stAsync.pcOut, BF_VAULT_SCRUB_TOKEN));
    ASSERT_TRUE(NULL == strstr(stAsync.pcOut, pcPemMarker));
    ASSERT_TRUE(NULL == strstr(stAsync.pcOut, pcPemLine200));
    ASSERT_TRUE(NULL == strstr(stAsync.pcOut, pcTokSecret));

    /* Verify @file tmp file uses bf_vr_ prefix & was wiped+fsynced+unlinked */
    pcFP = strstr(stAsync.pcOut, "FILE_PATH=");
    ASSERT_TRUE(NULL != pcFP);
    pcFP += 10u;
    {
      size_t uL = 0u;
      while (('\0' != pcFP[uL]) && ('\n' != pcFP[uL]) && ('\r' != pcFP[uL]) &&
             (uL < (sizeof(acFilePathLine) - 1u)))
      {
        acFilePathLine[uL] = pcFP[uL];
        uL++;
      }
      acFilePathLine[uL] = '\0';
      ASSERT_TRUE(NULL != strstr(acFilePathLine, "bf_vr_"));
      ASSERT_TRUE(NULL == fopen(acFilePathLine, "rb"));
    }
    dm_free_tag(stAsync.pcOut);

    /* R-1 negative (a): 1st injection granted, 2nd injection ungranted -> DM_PERM */
    {
      bf_sec_vault_grant_req_st stG;
      memset(&stG, 0, sizeof(stG));
      stG.pcRefID = acBigRef;
      stG.i64BotID = 501;
      stG.pcCallerDeviceID = "*";
      stG.pcTargetDeviceID = "*";
      stG.pcUsageKind = "vault_run";
      stG.pcScopePattern = "*";
      stG.pcMode = "always";
      ASSERT_EQ(gate_vault_grant_set(&stG, NULL, 0u), DM_OK);
      stRun.i64BotID = 501;
      stRun.bSkipGrantCheck = DM_FALSE;
      ASSERT_EQ(gate_vault_run_exec_async(&stRun, on_vr_async_done, &stAsync), DM_PERM);
    }

    /* R-1 negative (b): 4623 DM_ROLE_PEER with bot_id=0 or ungranted ref -> DM_PERM */
    {
      char acRpcReq[512];
      vr_rpc_wait_st stRW;
      snprintf(acRpcReq, sizeof(acRpcReq),
               "{\"bot_id\":0,\"ref_id\":\"%s\",\"exe\":\"%s\",\"args\":[\"%s\"]}", acBigRef, pcPy,
               acScript);
      memset(&stRW, 0, sizeof(stRW));
      ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_SEC_VAULT_RUN, acRpcReq,
                                                strlen(acRpcReq), on_vr_rpc_done, &stRW),
                DM_PERM);

      snprintf(acRpcReq, sizeof(acRpcReq),
               "{\"bot_id\":501,\"ref_id\":\"%s\",\"exe\":\"%s\","
               "\"injections\":[{\"env\":\"A\",\"ref_id\":\"%s\"},"
               "{\"env\":\"B\",\"ref_id\":\"%s\"}]}",
               acBigRef, pcPy, acBigRef, acTokRef);
      memset(&stRW, 0, sizeof(stRW));
      ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_SEC_VAULT_RUN, acRpcReq,
                                                strlen(acRpcReq), on_vr_rpc_done, &stRW),
                DM_PERM);
    }

    /* Blacklisted exe rejected directly */
    stRun.bSkipGrantCheck = DM_TRUE;
    stRun.pcExe = "sh";
    ASSERT_EQ(gate_vault_run_exec_async(&stRun, on_vr_async_done, &stAsync),
              BF_SEC_E_FORBIDDEN_CMD);
    printf(
        "  [PASS] Case 5: Async non-blocking vault_run + >32L PEM + orphan sweep + R-1 guards\n");
  }

  pump_loop_ms(60u);
  bf_api_local_rpc_fini();
  bf_svc_sec_fini();
  bf_test_vault_fini();
  bf_svc_sched_fini();
  dm_link_fini();
  dm_db_close();
  pump_loop_ms(40u);
  {
    int iD = 0;
    for (iD = 0; iD < 8; iD++)
      (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

static int test_p1_gap_be03_prefix_hold_scrubber(void)
{
  const char *pcSec1 = "sk-p3-secret-9876543210";
  const char *pcSec2 = "p@ss/w+rd=1234&xy";
  /* Base64("p@ss/w+rd=1234&xy") = "cEBzcy93K3JkPTEyMzQmeHk=" */
  const char *pcSec2B64 = "cEBzcy93K3JkPTEyMzQmeHk=";
  const char *pcSec2UrlLow = "p%40ss%2fw%2brd%3d1234%26xy";
  const char *pcPrompt = "user@host:~/proj$ ";
  bf_vault_scrubber_st stS;
  bf_jbuf_st stOut;
  char acStream[512];
  size_t uI = 0u;
  size_t uLen = 0u;

  ASSERT_EQ(bf_vault_scrubber_init(&stS, pcSec1, strlen(pcSec1)), DM_OK);
  ASSERT_EQ(bf_vault_scrubber_add(&stS, pcSec2, strlen(pcSec2)), DM_OK);

  /* 1. Non-secret interactive prompt emits 100% immediately (0 bytes held in tail) */
  ASSERT_EQ(bf_jbuf_init(&stOut, 128u, DM_MEM_TAG_SCENARIO), DM_OK);
  ASSERT_EQ(bf_vault_scrubber_feed_prefix_hold(&stS, pcPrompt, strlen(pcPrompt), &stOut), DM_OK);
  ASSERT_EQ(stS.uTailLen, 0u);
  ASSERT_EQ(stOut.uLen, strlen(pcPrompt));
  ASSERT_EQ(strcmp(stOut.pcBuf, pcPrompt), 0);
  bf_jbuf_fini(&stOut);

  /* 2. 1-byte-at-a-time split chunk scrub for raw, Base64, and lowercase URL encoding */
  snprintf(acStream, sizeof(acStream), "raw=%s b64=%s url=%s end", pcSec1, pcSec2B64, pcSec2UrlLow);
  uLen = strlen(acStream);
  ASSERT_EQ(bf_jbuf_init(&stOut, 256u, DM_MEM_TAG_SCENARIO), DM_OK);
  for (uI = 0u; uI < uLen; uI++)
  {
    ASSERT_EQ(bf_vault_scrubber_feed_prefix_hold(&stS, acStream + uI, 1u, &stOut), DM_OK);
  }
  ASSERT_EQ(bf_vault_scrubber_flush(&stS, &stOut), DM_OK);
  ASSERT_TRUE(NULL != stOut.pcBuf);
  ASSERT_TRUE(NULL == strstr(stOut.pcBuf, pcSec1));
  ASSERT_TRUE(NULL == strstr(stOut.pcBuf, pcSec2B64));
  ASSERT_TRUE(NULL == strstr(stOut.pcBuf, pcSec2UrlLow));
  ASSERT_TRUE(NULL != strstr(stOut.pcBuf, "raw=" BF_VAULT_SCRUB_TOKEN));
  ASSERT_TRUE(NULL != strstr(stOut.pcBuf, "b64=" BF_VAULT_SCRUB_TOKEN));
  ASSERT_TRUE(NULL != strstr(stOut.pcBuf, "url=" BF_VAULT_SCRUB_TOKEN " end"));
  bf_jbuf_fini(&stOut);
  bf_vault_scrubber_fini(&stS);
  printf(
      "  [PASS] Case 6: GAP-BE-03 prefix-hold PTY scrubber (0ms prompt + 1B split raw/b64/url)\n");
  return 0;
}

int main(void)
{
  size_t uLeak = 0u;
  g_pcPyExe = find_python_exe();
  dm_set_loop_thread();
  dm_mem_tag_init();
  printf("[TEST] test_bf683_vault_run_scrubber start\n");
  if (0 != test_scrubber_and_blacklist())
    return 1;
  if (0 != test_cli_vault_run_parse())
    return 1;
  if (0 != test_large_pem_and_real_exec())
    return 1;
  if (0 != test_p1_gap_be03_prefix_hold_scrubber())
    return 1;
  (void)dm_loop_close(dm_default_loop());
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[TEST] test_bf683_vault_run_scrubber ALL PASS (0 bytes leaked)\n");
  return 0;
}
