/**
 ******************************************************************************
 * @file    test_bf755_cli_browser_cdp.c
 * @brief   BF-755 L1 unit tests for botflow-cli browser subcommands:
 *          - tool browser cdp (--proj-id/--method/--params/--url/--peer-id/
 *            --tab-id/--timeout-ms)
 *          - --spec-file emitting raw top-level JSON object (no "spec_json" wrap)
 *          - tool browser act (5656) & tool browser takeover-resolve (5657)
 *          - invalid JSON rejection & 0B memory leaks
 ******************************************************************************
 */

#define BF_CLI_USE_DM_MEM 1

#include "api/cli/bf_cli_cmds_inc.h"

#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define CHECK_EQ(a, b)                                                                             \
  do                                                                                               \
  {                                                                                                \
    int64 _va = (int64)(a);                                                                        \
    int64 _vb = (int64)(b);                                                                        \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a,      \
                    (long long)_va, #b, (long long)_vb);                                           \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

static void test_cdp_cli_flags(void)
{
  char *argv[] = {"botflow-cli",  "tool",
                  "browser",      "cdp",
                  "--proj-id",    "42",
                  "--method",     "Page.navigate",
                  "--params",     "{\"url\":\"https://example.com/app\",\"wait\":true}",
                  "--url",        "https://example.com/app",
                  "--peer-id",    "dev-win-01",
                  "--tab-id",     "tab-7",
                  "--timeout-ms", "8500"};
  bf_cli_global_opt_st stOpt;
  bf_cli_rpc_req_st stReq;
  char acErr[256];
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  int iErr = DM_OK;

  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stReq, 0, sizeof(stReq));
  memset(acErr, 0, sizeof(acErr));
  CHECK_EQ(bf_cli_parse_args((int)(sizeof(argv) / sizeof(argv[0])), argv, NULL, &stOpt, &stReq,
                             acErr, sizeof(acErr)),
           DM_OK);
  CHECK_EQ(stReq.u32LinkID, BF_RPC_TOOL_BROWSER_CDP);
  CHECK_EQ(stOpt.u32TimeoutMs, 8500u);
  pstDoc = dm_json_read(stReq.pcReqJson, stReq.uReqLen, 65536u, &iErr);
  CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  CHECK_EQ(dm_json_int(pstR, "/proj_id", 0), 42);
  CHECK(0 == strcmp(dm_json_str(pstR, "/method", ""), "Page.navigate"));
  CHECK(0 == strcmp(dm_json_str(pstR, "/url", ""), "https://example.com/app"));
  CHECK(0 == strcmp(dm_json_str(pstR, "/peer_id", ""), "dev-win-01"));
  CHECK(0 == strcmp(dm_json_str(pstR, "/tab_id", ""), "tab-7"));
  CHECK_EQ(dm_json_u64(pstR, "/timeout_ms", 0u), 8500u);
  CHECK(0 == strcmp(dm_json_str(pstR, "/params/url", ""), "https://example.com/app"));
  CHECK_EQ(dm_json_bool(pstR, "/params/wait", DM_FALSE), DM_TRUE);
  dm_json_doc_free(pstDoc);
  bf_cli_rpc_req_fini(&stReq);
}

static void test_cdp_and_act_spec_file_raw_object(dm_in const char *pcTmpDir)
{
  char acSpecCdp[320];
  char acSpecAct[320];
  char acSpecBad[320];
  const char *pcCdpJson =
      "{\"proj_id\":9,\"method\":\"Runtime.evaluate\",\"params\":{\"expression\":\"1+1\"}}";
  const char *pcActJson =
      "{\"proj_id\":9,\"action\":\"click\",\"ref\":\"btn_login\",\"tab_id\":\"tab-2\"}";
  const char *pcBadJson = "[\"not-an-object\"]";
  bf_cli_global_opt_st stOpt;
  bf_cli_rpc_req_st stReq;
  char acErr[256];
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  int iErr = DM_OK;

  (void)snprintf(acSpecCdp, sizeof(acSpecCdp), "%s/cdp_spec.json", pcTmpDir);
  (void)snprintf(acSpecAct, sizeof(acSpecAct), "%s/act_spec.json", pcTmpDir);
  (void)snprintf(acSpecBad, sizeof(acSpecBad), "%s/bad_spec.json", pcTmpDir);
  CHECK_EQ(dm_fs_write_atomic(acSpecCdp, pcCdpJson, strlen(pcCdpJson), 0600), DM_OK);
  CHECK_EQ(dm_fs_write_atomic(acSpecAct, pcActJson, strlen(pcActJson), 0600), DM_OK);
  CHECK_EQ(dm_fs_write_atomic(acSpecBad, pcBadJson, strlen(pcBadJson), 0600), DM_OK);

  {
    char *argv[] = {"botflow-cli", "tool",    "browser",   "cdp",
                    "--spec-file", acSpecCdp, "--peer-id", "dev-mac-2"};
    memset(&stOpt, 0, sizeof(stOpt));
    memset(&stReq, 0, sizeof(stReq));
    CHECK_EQ(bf_cli_parse_args((int)(sizeof(argv) / sizeof(argv[0])), argv, NULL, &stOpt, &stReq,
                               acErr, sizeof(acErr)),
             DM_OK);
    CHECK(NULL == strstr(stReq.pcReqJson, "\"spec_json\""));
    pstDoc = dm_json_read(stReq.pcReqJson, stReq.uReqLen, 65536u, &iErr);
    CHECK(NULL != pstDoc);
    pstR = dm_json_doc_root(pstDoc);
    CHECK_EQ(dm_json_int(pstR, "/proj_id", 0), 9);
    CHECK(0 == strcmp(dm_json_str(pstR, "/method", ""), "Runtime.evaluate"));
    CHECK(0 == strcmp(dm_json_str(pstR, "/params/expression", ""), "1+1"));
    CHECK(0 == strcmp(dm_json_str(pstR, "/peer_id", ""), "dev-mac-2"));
    dm_json_doc_free(pstDoc);
    bf_cli_rpc_req_fini(&stReq);
  }

  {
    char *argv[] = {"botflow-cli", "tool", "browser", "act", "--spec-file", acSpecAct};
    memset(&stOpt, 0, sizeof(stOpt));
    memset(&stReq, 0, sizeof(stReq));
    CHECK_EQ(bf_cli_parse_args((int)(sizeof(argv) / sizeof(argv[0])), argv, NULL, &stOpt, &stReq,
                               acErr, sizeof(acErr)),
             DM_OK);
    CHECK_EQ(stReq.u32LinkID, BF_RPC_TOOL_BROWSER_ACT);
    CHECK(NULL == strstr(stReq.pcReqJson, "\"spec_json\""));
    pstDoc = dm_json_read(stReq.pcReqJson, stReq.uReqLen, 65536u, &iErr);
    CHECK(NULL != pstDoc);
    pstR = dm_json_doc_root(pstDoc);
    CHECK_EQ(dm_json_int(pstR, "/proj_id", 0), 9);
    CHECK(0 == strcmp(dm_json_str(pstR, "/action", ""), "click"));
    CHECK(0 == strcmp(dm_json_str(pstR, "/ref", ""), "btn_login"));
    CHECK(0 == strcmp(dm_json_str(pstR, "/tab_id", ""), "tab-2"));
    dm_json_doc_free(pstDoc);
    bf_cli_rpc_req_fini(&stReq);
  }

  {
    char *argvBad[] = {"botflow-cli", "tool", "browser", "cdp", "--spec-file", acSpecBad};
    memset(&stOpt, 0, sizeof(stOpt));
    memset(&stReq, 0, sizeof(stReq));
    CHECK_EQ(bf_cli_parse_args((int)(sizeof(argvBad) / sizeof(argvBad[0])), argvBad, NULL, &stOpt,
                               &stReq, acErr, sizeof(acErr)),
             DM__INVALID);
    bf_cli_rpc_req_fini(&stReq);
  }
  {
    static const char *const s_apcBadJson[] = {
        "notjson",           "{bad}", "{\"a\":}", "{[}]", "[1,2]", "{\"a\":1} trailing",
        "{\"a\":1}{\"b\":2}"};
    size_t uI = 0u;
    for (uI = 0u; uI < (sizeof(s_apcBadJson) / sizeof(s_apcBadJson[0])); uI++)
    {
      char *argvBadParams[] = {
          "botflow-cli", "tool",     "browser",     "cdp",      "--proj-id",
          "1",           "--method", "Page.reload", "--params", (char *)s_apcBadJson[uI]};
      memset(&stOpt, 0, sizeof(stOpt));
      memset(&stReq, 0, sizeof(stReq));
      CHECK_EQ(bf_cli_parse_args((int)(sizeof(argvBadParams) / sizeof(argvBadParams[0])),
                                 argvBadParams, NULL, &stOpt, &stReq, acErr, sizeof(acErr)),
               DM__INVALID);
      bf_cli_rpc_req_fini(&stReq);

      CHECK_EQ(dm_fs_write_atomic(acSpecBad, s_apcBadJson[uI], strlen(s_apcBadJson[uI]), 0600),
               DM_OK);
      {
        char *argvBadSpec[] = {"botflow-cli", "tool", "browser", "cdp", "--spec-file", acSpecBad};
        memset(&stOpt, 0, sizeof(stOpt));
        memset(&stReq, 0, sizeof(stReq));
        CHECK_EQ(bf_cli_parse_args((int)(sizeof(argvBadSpec) / sizeof(argvBadSpec[0])), argvBadSpec,
                                   NULL, &stOpt, &stReq, acErr, sizeof(acErr)),
                 DM__INVALID);
        bf_cli_rpc_req_fini(&stReq);
      }
    }
  }
}

static void test_act_and_takeover_resolve_cli(void)
{
  bf_cli_global_opt_st stOpt;
  bf_cli_rpc_req_st stReq;
  char acErr[256];
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  int iErr = DM_OK;

  {
    char *argv[] = {"botflow-cli", "tool", "browser",    "act",       "--proj-id",    "7",
                    "--action",    "fill", "--selector", "#search",   "--value",      "botflow",
                    "--tab-id",    "t1",   "--peer-id",  "dev-linux", "--timeout-ms", "6000"};
    memset(&stOpt, 0, sizeof(stOpt));
    memset(&stReq, 0, sizeof(stReq));
    CHECK_EQ(bf_cli_parse_args((int)(sizeof(argv) / sizeof(argv[0])), argv, NULL, &stOpt, &stReq,
                               acErr, sizeof(acErr)),
             DM_OK);
    CHECK_EQ(stReq.u32LinkID, BF_RPC_TOOL_BROWSER_ACT);
    pstDoc = dm_json_read(stReq.pcReqJson, stReq.uReqLen, 65536u, &iErr);
    CHECK(NULL != pstDoc);
    pstR = dm_json_doc_root(pstDoc);
    CHECK_EQ(dm_json_int(pstR, "/proj_id", 0), 7);
    CHECK(0 == strcmp(dm_json_str(pstR, "/action", ""), "fill"));
    CHECK(0 == strcmp(dm_json_str(pstR, "/selector", ""), "#search"));
    CHECK(0 == strcmp(dm_json_str(pstR, "/value", ""), "botflow"));
    CHECK(0 == strcmp(dm_json_str(pstR, "/tab_id", ""), "t1"));
    CHECK(0 == strcmp(dm_json_str(pstR, "/peer_id", ""), "dev-linux"));
    CHECK_EQ(dm_json_u64(pstR, "/timeout_ms", 0u), 6000u);
    dm_json_doc_free(pstDoc);
    bf_cli_rpc_req_fini(&stReq);
  }

  {
    char *argv[] = {"botflow-cli",      "tool",          "browser",
                    "takeover-resolve", "--proj-id",     "7",
                    "--todo-id",        "td_takeover_1", "--origin",
                    "https://app.ok",   "--note",        "captcha solved"};
    memset(&stOpt, 0, sizeof(stOpt));
    memset(&stReq, 0, sizeof(stReq));
    CHECK_EQ(bf_cli_parse_args((int)(sizeof(argv) / sizeof(argv[0])), argv, NULL, &stOpt, &stReq,
                               acErr, sizeof(acErr)),
             DM_OK);
    CHECK_EQ(stReq.u32LinkID, BF_RPC_TOOL_BROWSER_TAKEOVER_RESOLVE);
    pstDoc = dm_json_read(stReq.pcReqJson, stReq.uReqLen, 65536u, &iErr);
    CHECK(NULL != pstDoc);
    pstR = dm_json_doc_root(pstDoc);
    CHECK_EQ(dm_json_int(pstR, "/proj_id", 0), 7);
    CHECK(0 == strcmp(dm_json_str(pstR, "/todo_id", ""), "td_takeover_1"));
    CHECK(0 == strcmp(dm_json_str(pstR, "/origin", ""), "https://app.ok"));
    CHECK(NULL == strstr(stReq.pcReqJson, "\"expected_origin\""));
    CHECK(0 == strcmp(dm_json_str(pstR, "/note", ""), "captcha solved"));
    dm_json_doc_free(pstDoc);
    bf_cli_rpc_req_fini(&stReq);
  }

  {
    char *argv[] = {"botflow-cli", "tool",        "browser",  "lock",     "--proj-id",
                    "7",           "--lock-kind", "takeover", "--origin", "https://app.ok"};
    memset(&stOpt, 0, sizeof(stOpt));
    memset(&stReq, 0, sizeof(stReq));
    CHECK_EQ(bf_cli_parse_args((int)(sizeof(argv) / sizeof(argv[0])), argv, NULL, &stOpt, &stReq,
                               acErr, sizeof(acErr)),
             DM_OK);
    CHECK_EQ(stReq.u32LinkID, BF_RPC_TOOL_BROWSER_LOCK);
    pstDoc = dm_json_read(stReq.pcReqJson, stReq.uReqLen, 65536u, &iErr);
    CHECK(NULL != pstDoc);
    pstR = dm_json_doc_root(pstDoc);
    CHECK_EQ(dm_json_int(pstR, "/proj_id", 0), 7);
    CHECK(0 == strcmp(dm_json_str(pstR, "/origin", ""), "https://app.ok"));
    CHECK(NULL == strstr(stReq.pcReqJson, "\"expected_origin\""));
    dm_json_doc_free(pstDoc);
    bf_cli_rpc_req_fini(&stReq);
  }
}

int main(void)
{
  char acDir[256];
  size_t uLeaked = 0u;

  const char *pcTmp = getenv("TEMP");
  dm_mem_tag_init();
  if ((NULL == pcTmp) || ('\0' == pcTmp[0]))
    pcTmp = getenv("TMPDIR");
  if ((NULL == pcTmp) || ('\0' == pcTmp[0]))
    pcTmp = "/tmp";
  (void)snprintf(acDir, sizeof(acDir), "%s/bf755_cli_test_%llu", pcTmp,
                 (unsigned long long)dm_hrtime());
  CHECK_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);

  test_cdp_cli_flags();
  test_cdp_and_act_spec_file_raw_object(acDir);
  test_act_and_takeover_resolve_cli();

  uLeaked = dm_mem_leaked_bytes();
  CHECK_EQ(uLeaked, 0u);
  printf("test_bf755_cli_browser_cdp: ALL PASSED (leaked=0B)\n");
  return 0;
}
