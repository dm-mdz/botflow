/**
 ******************************************************************************
 * @file    test_api_cli.c
 * @brief   botflow-cli 全量单元测试：
 *          - 全部 15 组运维命令与顶层 status 快捷命令参数解析与 JSON 载荷构造；
 *          - BF-498 8 类瘦身：10 条删除命令 + 7 条旧别名返 exit 2、6 条隐藏命令不入 --help、
 *            proj copy-team --deep 与 asset upsert --source imported 规范归口；
 *          - 敏感位置参数与明文密钥标志硬拦截（exit 2），--secret-stdin / --content-stdin；
 *          - 0..9 十档语义退出码精确映射；
 *          - --json 模式下 stdout 100% 纯净合法 JSON、--verbose 日志全进 stderr；
 *          - 与 L4 Local RPC 真实端到端打通 + 退出前 dm_mem_leaked_bytes() == 0。
 ******************************************************************************
 */

#define BF_CLI_USE_DM_MEM 1

#include "api/cli/bf_cli_cmds_inc.h"
#include "../../common/bf_test_db_fixture.h"
#include "../../common/bf_test_rpc_sync.h"
#include "../../common/bf_test_vault_helper.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/link.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <plug_client.h>

#include <math.h>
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

typedef struct mock_transport_ctx
{
  int iForceRc;
  uint32 u32LastLinkID;
  uint8 u8LastFlags;
  uint16 u16LastGlobalPort;
  size_t uLastReqLen;
  char acLastReq[4096];
  const char *pcRespJson;
} mock_transport_ctx_st;

static int mock_transport(dm_in const bf_cli_global_opt_st *pstOpt,
                          dm_in const bf_cli_rpc_req_st *pstReq, dm_out char *pcRespBuf,
                          dm_in size_t uRespCap, dm_out size_t *puRespLen, dm_io void *pvUser)
{
  mock_transport_ctx_st *pstM = (mock_transport_ctx_st *)pvUser;
  const char *pcR = (NULL != pstM->pcRespJson) ? pstM->pcRespJson : "{\"ok\":true}";
  size_t uLen = strlen(pcR);

  pstM->u16LastGlobalPort = pstOpt->u16Port;
  pstM->u32LastLinkID = pstReq->u32LinkID;
  pstM->u8LastFlags = pstReq->u8FrameFlags;
  pstM->uLastReqLen = pstReq->uReqLen;
  bf_cli_str_copy(pstM->acLastReq, sizeof(pstM->acLastReq),
                  (NULL != pstReq->pcReqJson) ? pstReq->pcReqJson : "");
  if (uLen >= uRespCap)
  {
    uLen = uRespCap - 1u;
  }
  memcpy(pcRespBuf, pcR, uLen);
  pcRespBuf[uLen] = '\0';
  if (NULL != puRespLen)
  {
    *puRespLen = uLen;
  }
  return pstM->iForceRc;
}

static int inproc_rpc_transport(dm_in const bf_cli_global_opt_st *pstOpt,
                                dm_in const bf_cli_rpc_req_st *pstReq, dm_out char *pcRespBuf,
                                dm_in size_t uRespCap, dm_out size_t *puRespLen, dm_io void *pvUser)
{
  bf_api_rpc_resp_st stResp;
  int iRc = DM_OK;
  (void)pstOpt;
  (void)pvUser;
  memset(&stResp, 0, sizeof(stResp));
  iRc = bf_api_local_rpc_dispatch(DM_ROLE_CLI, pstReq->u8FrameFlags, pstReq->u32LinkID,
                                  pstReq->pcReqJson, pstReq->uReqLen, &stResp);
  if ((NULL != stResp.pcJson) && (stResp.uLen > 0u))
  {
    size_t uCopy = (stResp.uLen < (uRespCap - 1u)) ? stResp.uLen : (uRespCap - 1u);
    memcpy(pcRespBuf, stResp.pcJson, uCopy);
    pcRespBuf[uCopy] = '\0';
    if (NULL != puRespLen)
    {
      *puRespLen = uCopy;
    }
  }
  bf_api_local_rpc_resp_free(&stResp);
  return iRc;
}

static int run_cli_capture(int argc, const char *const *argv, const char *pcStdinText,
                           bf_cli_transport_fn pfTransport, void *pvUser, char *pcOutBuf,
                           size_t uOutCap, char *pcErrBuf, size_t uErrCap)
{
  FILE *pfIn = tmpfile();
  FILE *pfOut = tmpfile();
  FILE *pfErr = tmpfile();
  bf_cli_io_st stIo;
  int iExit = 0;
  size_t uN = 0u;

  CHECK((NULL != pfIn) && (NULL != pfOut) && (NULL != pfErr));
  if (NULL != pcStdinText)
  {
    (void)fwrite(pcStdinText, 1u, strlen(pcStdinText), pfIn);
    rewind(pfIn);
  }
  memset(&stIo, 0, sizeof(stIo));
  stIo.pfIn = pfIn;
  stIo.pfOut = pfOut;
  stIo.pfErr = pfErr;
  stIo.pfTransport = pfTransport;
  stIo.pvTransportUser = pvUser;

  iExit = bf_cli_exec(argc, (char *const *)argv, &stIo);

  rewind(pfOut);
  uN = fread(pcOutBuf, 1u, uOutCap - 1u, pfOut);
  pcOutBuf[uN] = '\0';

  rewind(pfErr);
  uN = fread(pcErrBuf, 1u, uErrCap - 1u, pfErr);
  pcErrBuf[uN] = '\0';

  (void)fclose(pfIn);
  (void)fclose(pfOut);
  (void)fclose(pfErr);
  return iExit;
}

static void assert_valid_json(const char *pcText)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcText, strlen(pcText), 0u, &iErr);
  CHECK(NULL != pstDoc);
  CHECK_EQ(iErr, DM_OK);
  dm_json_doc_free(pstDoc);
}

static void test_all_15_groups_parsing(void)
{
  static const struct
  {
    const char *apcArgv[12];
    int iArgc;
    uint32 u32ExpectLink;
  } s_astCases[] = {
      {{"botflow-cli", "proj", "create", "--name", "Demo", "--work-dir", "/tmp/d", "--json"},
       8,
       BF_RPC_CHAT_PROJ_CREATE},
      {{"botflow-cli", "bot", "switch-exec-device", "2", "--device", "dev_win", "--mode",
        "wait_idle", "--expected-bind-epoch", "5", "--json"},
       11,
       BF_RPC_BOT_EXEC_DEVICE_SWITCH},
      {{"botflow-cli", "bot", "managed-devices", "set", "2", "--devices", "dev_c:7,dev_d:1",
        "--json"},
       8,
       BF_RPC_BOT_MANAGED_DEVICES_SET},
      {{"botflow-cli", "bot", "managed-devices", "list", "2", "--json"},
       6,
       BF_RPC_BOT_MANAGED_DEVICES_LIST},
      {{"botflow-cli", "conv", "create", "--proj", "1", "--kind", "named_group", "--bots", "1,2",
        "--json"},
       10,
       BF_RPC_CHAT_CONV_CREATE},
      {{"botflow-cli", "msg", "withdraw", "--conv", "1", "--msg", "105", "--json"},
       8,
       BF_RPC_CHAT_MSG_WITHDRAW},
      {{"botflow-cli", "task", "reject", "10", "--reason", "missing tests", "--json"},
       7,
       BF_RPC_TASK_REJECT},
      {{"botflow-cli", "decision", "answer", "5", "--opt", "A", "--note", "ok", "--json"},
       9,
       BF_RPC_TASK_DECISION_ANSWER},
      {{"botflow-cli", "schedule", "upsert", "--proj", "1", "--bot", "2", "--expr", "every:60s",
        "--prompt", "hi", "--run-now"},
       12,
       BF_RPC_TASK_SCHEDULE_UPSERT},
      {{"botflow-cli", "cluster", "handover", "--target", "dev_mac", "--wait-idle", "--json"},
       7,
       BF_RPC_DEV_PRIMARY_HANDOVER},
      {{"botflow-cli", "cluster", "sync-policy", "set", "--proj-uid", "p1", "--enabled", "false",
        "--json"},
       9,
       BF_RPC_DEV_SYNC_POLICY_SET},
      {{"botflow-cli", "account", "quota", "probe", "--force", "--json"},
       6,
       BF_RPC_ACCT_QUOTA_PROBE},
      {{"botflow-cli", "proxy", "health", "reset", "--json"}, 5, BF_RPC_PROXY_HEALTH_RESET},
      {{"botflow-cli", "usage", "budget", "get", "--json"}, 5, BF_RPC_ACCT_BUDGET_GET},
      {{"botflow-cli", "usage", "budget", "set", "--scope", "global", "--warn-usd", "5",
        "--block-usd", "20", "--enabled"},
       11,
       BF_RPC_ACCT_BUDGET_SET},
      {{"botflow-cli", "sec", "todo", "answer", "todo_12", "--action", "allow", "--json"},
       8,
       BF_RPC_SEC_TODO_ANSWER},
      {{"botflow-cli", "tool", "harness", "probe", "--json"}, 5, BF_RPC_TOOL_DIAG_HARNESS},
      {{"botflow-cli", "tool", "file", "policy", "set", "--days", "30", "--json"},
       8,
       BF_RPC_TOOL_ATTACHMENT_POLICY_SET},
      {{"botflow-cli", "tool", "cua", "lease", "release", "--json"},
       6,
       BF_RPC_TOOL_CU_LEASE_RELEASE},
      {{"botflow-cli", "asset", "delete", "12", "--json"}, 5, BF_RPC_ACCT_ASSET_DELETE},
      {{"botflow-cli", "diag", "ping", "--json"}, 4, BF_RPC_DM_PING},
      {{"botflow-cli", "diag", "shutdown", "--json"}, 4, BF_RPC_DM_SHUTDOWN},
      {{"botflow-cli", "status", "--json"}, 3, BF_RPC_DEV_CLUSTER_STATUS}};
  size_t uI = 0u;
  mock_transport_ctx_st stMock;
  char acOut[4096];
  char acErr[1024];

  for (uI = 0u; uI < (sizeof(s_astCases) / sizeof(s_astCases[0])); uI++)
  {
    int iExit = 0;
    memset(&stMock, 0, sizeof(stMock));
    stMock.iForceRc = DM_OK;
    iExit = run_cli_capture(s_astCases[uI].iArgc, s_astCases[uI].apcArgv, NULL, mock_transport,
                            &stMock, acOut, sizeof(acOut), acErr, sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_OK);
    CHECK_EQ(stMock.u32LastLinkID, s_astCases[uI].u32ExpectLink);
    assert_valid_json(acOut);
  }
}

static void test_bf498_pruned_commands_rejected(void)
{
  static const struct
  {
    const char *apcArgv[8];
    int iArgc;
  } s_astRemoved[] = {
      /* 10 deleted commands */
      {{"botflow-cli", "bot", "bind-device", "2", "--device", "d1", "--json"}, 7},
      {{"botflow-cli", "group", "list", "--proj", "1", "--json"}, 6},
      {{"botflow-cli", "group", "upsert", "--proj", "1", "--name", "Dev", "--json"}, 8},
      {{"botflow-cli", "group", "delete", "1", "--json"}, 5},
      {{"botflow-cli", "cluster", "avatar", "set", "--file-path", "/tmp/a.png", "--json"}, 7},
      {{"botflow-cli", "tool", "git", "status", "--proj", "1", "--json"}, 7},
      {{"botflow-cli", "tool", "git", "diff", "--proj", "1", "--json"}, 7},
      {{"botflow-cli", "tool", "git", "log", "--proj", "1", "--json"}, 7},
      {{"botflow-cli", "tool", "git", "stage-hunk", "--proj", "1", "--json"}, 7},
      {{"botflow-cli", "tool", "git", "review", "list", "--proj", "1", "--json"}, 8},
      /* 7 merged old aliases */
      {{"botflow-cli", "account", "provider", "probe", "1", "--json"}, 6},
      {{"botflow-cli", "usage", "budget", "list", "--json"}, 5},
      {{"botflow-cli", "sec", "vault", "set", "--scope", "gh", "--json"}, 7},
      {{"botflow-cli", "asset", "import", "--name", "s1", "--kind", "skill", "--json"}, 8},
      {{"botflow-cli", "proj", "deep-copy", "1", "--name", "Clone", "--json"}, 7},
      {{"botflow-cli", "dm", "ping", "--json"}, 4},
      {{"botflow-cli", "dm", "shutdown", "--json"}, 4}};
  size_t uI = 0u;
  mock_transport_ctx_st stMock;
  char acOut[4096];
  char acErr[1024];

  for (uI = 0u; uI < (sizeof(s_astRemoved) / sizeof(s_astRemoved[0])); uI++)
  {
    int iExit = 0;
    memset(&stMock, 0, sizeof(stMock));
    iExit = run_cli_capture(s_astRemoved[uI].iArgc, s_astRemoved[uI].apcArgv, NULL, mock_transport,
                            &stMock, acOut, sizeof(acOut), acErr, sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_BAD_ARG);
    CHECK_EQ(stMock.u32LastLinkID, 0u);
    assert_valid_json(acOut);
  }
}

static void test_bf498_merged_and_hidden_help(void)
{
  mock_transport_ctx_st stMock;
  char acOut[8192];
  char acErr[1024];
  int iExit = 0;
  size_t uI = 0u;

  /* 1. proj copy-team without & with --deep */
  {
    const char *apcShallow[] = {"botflow-cli", "proj",  "copy-team", "3",
                                "--name",      "CopyA", "--json"};
    const char *apcDeep[] = {"botflow-cli", "proj",   "copy-team", "3",
                             "--deep",      "--name", "CopyB",     "--json"};
    const char *apcBadDeep[] = {"botflow-cli", "proj", "list", "--deep", "--json"};

    memset(&stMock, 0, sizeof(stMock));
    iExit = run_cli_capture(7, apcShallow, NULL, mock_transport, &stMock, acOut, sizeof(acOut),
                            acErr, sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_OK);
    CHECK_EQ(stMock.u32LastLinkID, BF_RPC_CHAT_PROJ_COPY_TEAM);
    CHECK(NULL != strstr(stMock.acLastReq, "\"src_id\":3"));
    assert_valid_json(acOut);

    memset(&stMock, 0, sizeof(stMock));
    iExit = run_cli_capture(8, apcDeep, NULL, mock_transport, &stMock, acOut, sizeof(acOut), acErr,
                            sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_OK);
    CHECK_EQ(stMock.u32LastLinkID, BF_RPC_CHAT_PROJ_DEEP_COPY);
    CHECK(NULL != strstr(stMock.acLastReq, "\"src_id\":3"));
    CHECK(NULL != strstr(acOut, "\"rpc\":\"chat.proj.deep_copy\""));
    assert_valid_json(acOut);

    memset(&stMock, 0, sizeof(stMock));
    iExit = run_cli_capture(5, apcBadDeep, NULL, mock_transport, &stMock, acOut, sizeof(acOut),
                            acErr, sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_BAD_ARG);
    assert_valid_json(acOut);
  }

  /* 2. Merged canonical replacements: account quota probe <id> & asset upsert --source imported */
  {
    const char *apcProbe[] = {"botflow-cli", "account", "quota", "probe", "7", "--json"};
    const char *apcAsset[] = {"botflow-cli", "asset", "upsert",   "--name",   "my_skill",
                              "--kind",      "skill", "--source", "imported", "--json"};
    memset(&stMock, 0, sizeof(stMock));
    iExit = run_cli_capture(6, apcProbe, NULL, mock_transport, &stMock, acOut, sizeof(acOut), acErr,
                            sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_OK);
    CHECK_EQ(stMock.u32LastLinkID, BF_RPC_ACCT_QUOTA_PROBE);
    CHECK(NULL != strstr(stMock.acLastReq, "\"id\":7"));
    assert_valid_json(acOut);

    memset(&stMock, 0, sizeof(stMock));
    iExit = run_cli_capture(10, apcAsset, NULL, mock_transport, &stMock, acOut, sizeof(acOut),
                            acErr, sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_OK);
    CHECK_EQ(stMock.u32LastLinkID, BF_RPC_ACCT_ASSET_UPSERT);
    CHECK(NULL != strstr(stMock.acLastReq, "\"source\":\"imported\""));
    assert_valid_json(acOut);
  }

  /* 3. Hidden internal orchestration commands omitted from --help (text & JSON), still parseable */
  {
    static const char *const s_apcHidden[] = {"tool term write",         "tool term resize",
                                              "tool browser lock",       "tool browser autofill",
                                              "tool file preview-token", "tool cua action"};
    static const char *const s_apcMustShow[] = {
        "status",           "account quota probe", "proxy status",       "usage budget get",
        "sec vault upsert", "asset upsert",        "tool harness probe", "tool browser acl",
        "tool cua lease",   "tool file policy",    "tool term open",     "diag ping",
        "diag shutdown"};
    const char *apcHelpTxt[] = {"botflow-cli", "--help"};
    const char *apcHelpJson[] = {"botflow-cli", "--help", "--json"};
    const char *apcRunHidden[] = {"botflow-cli", "tool", "cua", "action", "--json"};

    iExit = run_cli_capture(2, apcHelpTxt, NULL, mock_transport, &stMock, acOut, sizeof(acOut),
                            acErr, sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_OK);
    CHECK(NULL == strstr(acOut, "group list"));
    CHECK(NULL == strstr(acOut, "bot bind-device"));
    CHECK(NULL == strstr(acOut, "tool git status"));
    for (uI = 0u; uI < (sizeof(s_apcHidden) / sizeof(s_apcHidden[0])); uI++)
    {
      CHECK(NULL == strstr(acOut, s_apcHidden[uI]));
    }
    for (uI = 0u; uI < (sizeof(s_apcMustShow) / sizeof(s_apcMustShow[0])); uI++)
    {
      CHECK(NULL != strstr(acOut, s_apcMustShow[uI]));
    }

    iExit = run_cli_capture(3, apcHelpJson, NULL, mock_transport, &stMock, acOut, sizeof(acOut),
                            acErr, sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_OK);
    assert_valid_json(acOut);
    CHECK(NULL == strstr(acOut, "\"group\""));
    for (uI = 0u; uI < (sizeof(s_apcHidden) / sizeof(s_apcHidden[0])); uI++)
    {
      CHECK(NULL == strstr(acOut, s_apcHidden[uI]));
    }
    for (uI = 0u; uI < (sizeof(s_apcMustShow) / sizeof(s_apcMustShow[0])); uI++)
    {
      CHECK(NULL != strstr(acOut, s_apcMustShow[uI]));
    }

    memset(&stMock, 0, sizeof(stMock));
    iExit = run_cli_capture(5, apcRunHidden, NULL, mock_transport, &stMock, acOut, sizeof(acOut),
                            acErr, sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_OK);
    CHECK_EQ(stMock.u32LastLinkID, BF_RPC_TOOL_CU_ACTION);
    assert_valid_json(acOut);
  }
}

static void test_sensitive_guards_and_stdin(void)
{
  mock_transport_ctx_st stMock;
  char acOut[4096];
  char acErr[1024];
  int iExit = 0;

  /* 1. Positional secret on sensitive RPC rejected with exit code 2 */
  {
    const char *apcArgv[] = {"botflow-cli", "account", "provider", "upsert",     "--vendor",
                             "claude",      "--name",  "p1",       "my-raw-key", "--json"};
    memset(&stMock, 0, sizeof(stMock));
    iExit = run_cli_capture(10, apcArgv, NULL, mock_transport, &stMock, acOut, sizeof(acOut), acErr,
                            sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_BAD_ARG);
    assert_valid_json(acOut);
    CHECK(NULL != strstr(acOut, "--secret-stdin"));
  }

  /* 2. Forbidden --api-key / --secret flag rejected with exit code 2 */
  {
    const char *apcArgv[] = {"botflow-cli", "sec",      "vault", "upsert", "--scope",
                             "gh",          "--secret", "leak",  "--json"};
    memset(&stMock, 0, sizeof(stMock));
    iExit = run_cli_capture(9, apcArgv, NULL, mock_transport, &stMock, acOut, sizeof(acOut), acErr,
                            sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_BAD_ARG);
    assert_valid_json(acOut);
  }

  /* 3. --secret-stdin sets DM_FRAME_F_SENSITIVE (0x04) and does not echo secret */
  {
    const char *apcArgv[] = {"botflow-cli",    "account",   "provider", "upsert",
                             "--vendor",       "claude",    "--name",   "p1",
                             "--secret-stdin", "--verbose", "--json"};
    memset(&stMock, 0, sizeof(stMock));
    iExit = run_cli_capture(11, apcArgv, "MySecretValue#99\n", mock_transport, &stMock, acOut,
                            sizeof(acOut), acErr, sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_OK);
    CHECK_EQ(stMock.u32LastLinkID, BF_RPC_ACCT_PROVIDER_UPSERT);
    CHECK(0u != (stMock.u8LastFlags & (uint8)DM_FRAME_F_SENSITIVE));
    CHECK(NULL != strstr(stMock.acLastReq, "MySecretValue#99"));
    /* stdout is pure valid JSON and never leaks secret; --verbose goes ONLY to stderr */
    assert_valid_json(acOut);
    CHECK(NULL == strstr(acOut, "MySecretValue#99"));
    CHECK(NULL == strstr(acOut, "[botflow-cli]"));
    CHECK(NULL != strstr(acErr, "[botflow-cli]"));
  }

  /* 4. --content-stdin for bot mem set */
  {
    const char *apcArgv[] = {"botflow-cli",     "bot",   "mem",   "set",
                             "--scope",         "bot",   "--bot", "2",
                             "--content-stdin", "--json"};
    memset(&stMock, 0, sizeof(stMock));
    iExit = run_cli_capture(10, apcArgv, "private memory content", mock_transport, &stMock, acOut,
                            sizeof(acOut), acErr, sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_OK);
    CHECK_EQ(stMock.u32LastLinkID, BF_RPC_CHAT_MEM_SET);
    CHECK(NULL != strstr(stMock.acLastReq, "private memory content"));
    assert_valid_json(acOut);
  }

  /* 5. Strict --expected-bind-epoch validation */
  {
    const char *apcArgv[] = {"botflow-cli", "bot", "switch-exec-device",    "2",
                             "--device",    "d2",  "--expected-bind-epoch", "-3",
                             "--json"};
    memset(&stMock, 0, sizeof(stMock));
    iExit = run_cli_capture(9, apcArgv, NULL, mock_transport, &stMock, acOut, sizeof(acOut), acErr,
                            sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_BAD_ARG);
    assert_valid_json(acOut);
  }
}

static void test_exit_codes_0_to_9(void)
{
  static const struct
  {
    int iBackendErr;
    int iExpectExit;
  } s_astMap[10] = {
      {DM_OK, BF_CLI_EXIT_OK},                                     /* 0 */
      {DM__FAILD, BF_CLI_EXIT_INTERNAL},                           /* 1 */
      {DM__INVALID, BF_CLI_EXIT_BAD_ARG},                          /* 2 */
      {DM__PERM, BF_CLI_EXIT_AUTH_DENIED},                         /* 3 */
      {DM__NOT_FOUND, BF_CLI_EXIT_NOT_FOUND},                      /* 4 */
      {BF_CLUSTER_E_BOT_BUSY, BF_CLI_EXIT_CONFLICT},               /* 5 */
      {BF_CLUSTER_E_HARNESS_NOT_ENABLED, BF_CLI_EXIT_UNSATISFIED}, /* 6 */
      {BF_ACCT_E_BUDGET_BLOCKED, BF_CLI_EXIT_GUARDRAIL},           /* 7 */
      {BF_CLUSTER_E_DEVICE_OFFLINE, BF_CLI_EXIT_OFFLINE_TMO},      /* 8 */
      {BF_CLUSTER_E_STALE_EPOCH, BF_CLI_EXIT_STALE_EPOCH}          /* 9 */
  };
  const char *apcArgv[] = {"botflow-cli", "diag", "ping", "--json"};
  mock_transport_ctx_st stMock;
  char acOut[4096];
  char acErr[1024];
  size_t uI = 0u;

  for (uI = 0u; uI < 10u; uI++)
  {
    int iExit = 0;
    memset(&stMock, 0, sizeof(stMock));
    stMock.iForceRc = s_astMap[uI].iBackendErr;
    iExit = run_cli_capture(4, apcArgv, NULL, mock_transport, &stMock, acOut, sizeof(acOut), acErr,
                            sizeof(acErr));
    CHECK_EQ(iExit, s_astMap[uI].iExpectExit);
    assert_valid_json(acOut);
  }

  /* Offline / no transport -> exit code 8 */
  {
    int iExit =
        run_cli_capture(4, apcArgv, NULL, NULL, NULL, acOut, sizeof(acOut), acErr, sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_OFFLINE_TMO);
    assert_valid_json(acOut);
  }

  /* P0-3 schema split: BF_AGENT_E_HANDSHAKE == 8, BF_AGENT_E_HARNESS_DOWN == 6 */
  CHECK_EQ(bf_cli_exit_code(BF_AGENT_E_HANDSHAKE), BF_CLI_EXIT_OFFLINE_TMO);
  CHECK_EQ(bf_cli_exit_code(BF_AGENT_E_HARNESS_DOWN), BF_CLI_EXIT_UNSATISFIED);
}

static void test_end_to_end_local_rpc(void)
{
  bf_api_local_rpc_opt_st stOpt;
  char acOut[4096];
  char acErr[1024];
  const char *apcPing[] = {"botflow-cli", "--ipc", "/tmp/demo.sock", "diag", "ping", "--json"};
  const char *apcCat[] = {"botflow-cli", "--addr", "127.0.0.1:37373", "account",
                          "catalog",     "list",   "--json"};
  int iExit = 0;

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = "dev_cli_test";
  CHECK_EQ(bf_api_local_rpc_init(&stOpt), DM_OK);

  iExit = run_cli_capture(6, apcPing, NULL, inproc_rpc_transport, NULL, acOut, sizeof(acOut), acErr,
                          sizeof(acErr));
  CHECK_EQ(iExit, BF_CLI_EXIT_OK);
  assert_valid_json(acOut);
  CHECK(NULL != strstr(acOut, "\"pong\":true"));
  CHECK(NULL != strstr(acOut, "\"link_id\":2"));

  iExit = run_cli_capture(7, apcCat, NULL, inproc_rpc_transport, NULL, acOut, sizeof(acOut), acErr,
                          sizeof(acErr));
  CHECK_EQ(iExit, BF_CLI_EXIT_OK);
  assert_valid_json(acOut);
  CHECK(NULL != strstr(acOut, "\"claude\""));

  bf_api_local_rpc_fini();
}

static void test_audit_p1_5_cli_regressions(void)
{
  mock_transport_ctx_st stMock;
  char acOut[4096];
  char acErr[1024];
  int iExit = 0;

  /* 1. --port after subcommand must NOT be hijacked by global --port */
  {
    const char *apcA[] = {"botflow-cli", "proxy", "config", "set", "--port", "18080", "--json"};
    memset(&stMock, 0, sizeof(stMock));
    iExit = run_cli_capture(7, apcA, NULL, mock_transport, &stMock, acOut, sizeof(acOut), acErr,
                            sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_OK);
    CHECK_EQ(stMock.u32LastLinkID, BF_RPC_PROXY_CONFIG_SET);
    CHECK_EQ(stMock.u16LastGlobalPort, 0u);
    CHECK(NULL != strstr(stMock.acLastReq, "\"listen_port\":18080"));
    assert_valid_json(acOut);
  }
  {
    const char *apcB[] = {"botflow-cli", "--port", "9999",  "proxy", "config",
                          "set",         "--port", "18080", "--json"};
    memset(&stMock, 0, sizeof(stMock));
    iExit = run_cli_capture(9, apcB, NULL, mock_transport, &stMock, acOut, sizeof(acOut), acErr,
                            sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_OK);
    CHECK_EQ(stMock.u16LastGlobalPort, 9999u);
    CHECK(NULL != strstr(stMock.acLastReq, "\"listen_port\":18080"));
    assert_valid_json(acOut);
  }

  /* 2. --content-stdin supports >= 64KiB (70KiB UTF-8, no 4096B truncation!) */
  {
    const size_t uBigLen = 70u * 1024u;
    char *pcBig = (char *)dm_malloc_tag(uBigLen + 1u, DM_MEM_TAG_SCENARIO);
    const char *apcC[] = {"botflow-cli",     "bot",   "mem", "set", "--scope", "bot", "--bot", "2",
                          "--content-stdin", "--json"};
    CHECK(NULL != pcBig);
    memset(pcBig, 'A', uBigLen);
    pcBig[uBigLen] = '\0';
    memset(&stMock, 0, sizeof(stMock));
    iExit = run_cli_capture(10, apcC, pcBig, mock_transport, &stMock, acOut, sizeof(acOut), acErr,
                            sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_OK);
    CHECK(stMock.uLastReqLen > uBigLen);
    assert_valid_json(acOut);
    dm_free_tag(pcBig);
  }

  /* 3. --content-stdin > 256KiB returns overflow error (never truncates mid-UTF-8) */
  {
    const size_t uOverLen = (256u * 1024u) + 64u;
    char *pcOver = (char *)dm_malloc_tag(uOverLen + 1u, DM_MEM_TAG_SCENARIO);
    const char *apcD[] = {"botflow-cli",     "bot",   "mem", "set", "--scope", "bot", "--bot", "2",
                          "--content-stdin", "--json"};
    CHECK(NULL != pcOver);
    memset(pcOver, 'B', uOverLen);
    pcOver[uOverLen] = '\0';
    memset(&stMock, 0, sizeof(stMock));
    iExit = run_cli_capture(10, apcD, pcOver, mock_transport, &stMock, acOut, sizeof(acOut), acErr,
                            sizeof(acErr));
    CHECK(BF_CLI_EXIT_OK != iExit);
    assert_valid_json(acOut);
    dm_free_tag(pcOver);
  }

  /* 4. --file supports > 64KiB (80KiB import, no 4096B truncation!) */
  {
    char acImportDir[256];
    char acPath[320];
    const size_t uFileLen = 80u * 1024u;
    char *pcBuf = (char *)dm_malloc_tag(uFileLen, DM_MEM_TAG_SCENARIO);
    FILE *pf = NULL;
    const char *apcE[] = {"botflow-cli", "proj", "import", "--file", acPath, "--json"};
    CHECK_EQ(bf_test_db_fixture_make_dir("cli_import", acImportDir, sizeof(acImportDir)), DM_OK);
    (void)snprintf(acPath, sizeof(acPath), "%s/import.json", acImportDir);
    CHECK(NULL != pcBuf);
    memset(pcBuf, 'x', uFileLen);
    pf = fopen(acPath, "wb");
    CHECK(NULL != pf);
    CHECK_EQ(fwrite(pcBuf, 1u, uFileLen, pf), uFileLen);
    (void)fclose(pf);
    dm_free_tag(pcBuf);

    memset(&stMock, 0, sizeof(stMock));
    iExit = run_cli_capture(6, apcE, NULL, mock_transport, &stMock, acOut, sizeof(acOut), acErr,
                            sizeof(acErr));
    (void)dm_fs_rm_rf(acImportDir);
    CHECK_EQ(iExit, BF_CLI_EXIT_OK);
    CHECK(stMock.uLastReqLen > uFileLen);
    assert_valid_json(acOut);
  }

  /* 5. bf_cli_print_err with > 1000B message (quotes + Chinese UTF-8) emits valid closed JSON */
  {
    const char *pcPat = "\"中文\\\"测试";
    size_t uPLen = strlen(pcPat);
    char acHugeMsg[1200];
    size_t uPos = 0u;
    FILE *pfOut = tmpfile();
    FILE *pfErr = tmpfile();
    size_t uN = 0u;
    CHECK((NULL != pfOut) && (NULL != pfErr));
    while ((uPos + uPLen + 1u) < sizeof(acHugeMsg))
    {
      memcpy(acHugeMsg + uPos, pcPat, uPLen);
      uPos += uPLen;
    }
    acHugeMsg[uPos] = '\0';
    bf_cli_print_err(pfOut, pfErr, DM_TRUE, "test", "diag.ping", 2u, DM__INVALID, acHugeMsg);
    rewind(pfOut);
    uN = fread(acOut, 1u, sizeof(acOut) - 1u, pfOut);
    acOut[uN] = '\0';
    (void)fclose(pfOut);
    (void)fclose(pfErr);
    assert_valid_json(acOut);
  }

  /* 6. NaN / Inf rejected in --warn-usd and safely serialized as null in bf_cli_jb_kv_f64 */
  {
    const char *apcNan[] = {"botflow-cli", "usage",      "budget", "set",   "--scope",
                            "global",      "--warn-usd", "nan",    "--json"};
    char acJB[128];
    bf_cli_jb_st stJ;
    memset(&stMock, 0, sizeof(stMock));
    iExit = run_cli_capture(9, apcNan, NULL, mock_transport, &stMock, acOut, sizeof(acOut), acErr,
                            sizeof(acErr));
    CHECK_EQ(iExit, BF_CLI_EXIT_BAD_ARG);
    assert_valid_json(acOut);

    bf_cli_jb_init(&stJ, acJB, sizeof(acJB));
    bf_cli_jb_put_n(&stJ, "{", 1u);
    bf_cli_jb_kv_f64(&stJ, "a", (double)NAN);
    bf_cli_jb_kv_f64(&stJ, "b", (double)INFINITY);
    bf_cli_jb_put_n(&stJ, "}", 1u);
    assert_valid_json(acJB);
    CHECK(NULL != strstr(acJB, "\"a\":null"));
    CHECK(NULL != strstr(acJB, "\"b\":null"));
  }
}

typedef struct uds_client_ctx
{
  const char *pcSockPath;
  volatile int bDone;
  int iRcSensitiveOk;
  int iStatusSensitiveOk;
  int iRcNoFlag;
  int iStatusNoFlag;
} uds_client_ctx_st;

static void uds_client_thread(void *pvArg)
{
  uds_client_ctx_st *pstC = (uds_client_ctx_st *)pvArg;
  dm_plug_client_opt_st stCOpt;
  dm_plug_client_t *pstCli = NULL;
  dm_plug_req_st stReq;
  dm_plug_resp_st stResp;
  const char *pcPay = "{\"scope\":\"uds_test\",\"secret\":\"RealWireSecret#1\"}";
  int iErr = DM_OK;

  memset(&stCOpt, 0, sizeof(stCOpt));
  stCOpt.u16Proto = DM_PLUG_PROTO_IPC;
  stCOpt.pcHost = pstC->pcSockPath;
  stCOpt.u32ConnectMs = 3000u;
  pstCli = dm_plug_client_open(&stCOpt, &iErr);
  if (NULL == pstCli)
  {
    pstC->iRcSensitiveOk = iErr;
    pstC->bDone = 1;
    return;
  }

  /* 1. With u8Flag = DM_FRAME_F_SENSITIVE (0x04) -> DM_OK */
  memset(&stReq, 0, sizeof(stReq));
  memset(&stResp, 0, sizeof(stResp));
  stReq.u16OpID = (uint16)BF_RPC_SEC_VAULT_UPSERT;
  stReq.u16SubOp = (uint16)DM_ROLE_CLI;
  stReq.u8Flag = (uint8)DM_FRAME_F_SENSITIVE;
  stReq.pvReq = pcPay;
  stReq.uReqLen = strlen(pcPay);
  stReq.u32TimeoutMs = 3000u;
  pstC->iRcSensitiveOk = dm_plug_client_request(pstCli, &stReq, &stResp);
  pstC->iStatusSensitiveOk = stResp.iStatus;
  dm_plug_resp_free(&stResp);

  /* 2. With u8Flag = 0 -> rejected with BF_SEC_E_SENSITIVE_REQUIRED (-202004) */
  memset(&stResp, 0, sizeof(stResp));
  stReq.u8Flag = 0u;
  pstC->iRcNoFlag = dm_plug_client_request(pstCli, &stReq, &stResp);
  pstC->iStatusNoFlag = stResp.iStatus;
  dm_plug_resp_free(&stResp);

  dm_plug_client_close(pstCli);
  pstC->bDone = 1;
}

static void test_real_uds_ipc_sensitive_wire(void)
{
  char acTmp[256];
  char acDir[384];
  char acDb[448];
  char acSock[448];
  size_t uTmpLen = sizeof(acTmp);
  size_t uI = 0u;
  uint8 au8Rand[4];
  bf_svc_sec_hooks_st stSecHooks;
  bf_api_local_rpc_opt_st stRpcOpt;
  uds_client_ctx_st stCtx;
  dm_thread_t stThr;
  int iLoops = 0;

  memset(acTmp, 0, sizeof(acTmp));
  CHECK_EQ(dm_os_tmpdir(acTmp, &uTmpLen), 0);
  for (uI = 0u; '\0' != acTmp[uI]; uI++)
  {
    if ('\\' == acTmp[uI])
    {
      acTmp[uI] = '/';
    }
  }
  memset(au8Rand, 0, sizeof(au8Rand));
  CHECK_EQ(dm_crypto_random(au8Rand, sizeof(au8Rand)), DM_OK);
  (void)snprintf(acDir, sizeof(acDir), "%s/bf_cli_uds_%u_%02x%02x%02x%02x", acTmp,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  (void)snprintf(acDb, sizeof(acDb), "%s/t.db", acDir);
  /* Windows 路径含盘符 (如 C:/...)，libuv IPC 须使用 Named Pipe (\\.\pipe\...) */
  if (('\0' != acTmp[0]) && (':' == acTmp[1]))
  {
    (void)snprintf(acSock, sizeof(acSock), "\\\\.\\pipe\\bf_cli_uds_%u_%02x%02x%02x%02x",
                   (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                   (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  }
  else
  {
    (void)snprintf(acSock, sizeof(acSock), "%s/c.sock", acDir);
  }
  (void)dm_fs_rm_rf(acDir);
  CHECK_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);

  dm_set_init_phase(DM_TRUE);
  CHECK_EQ(dm_link_init(), DM_OK);
  CHECK_EQ(dm_db_open(acDb), DM_OK);
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  CHECK_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
  CHECK_EQ(bf_test_vault_unlock(acDir), DM_OK);
  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_uds";
  stRpcOpt.pcIpcPath = acSock;
  CHECK_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.pcSockPath = acSock;
  CHECK_EQ(dm_thread_create(&stThr, uds_client_thread, &stCtx), 0);
  while ((0 == stCtx.bDone) && (iLoops < 3000))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(1u);
    iLoops++;
  }
  CHECK_EQ(dm_thread_join(&stThr), 0);
  CHECK_EQ(stCtx.bDone, 1);
  CHECK_EQ(stCtx.iRcSensitiveOk, DM_PLUG_OK);
  CHECK_EQ(stCtx.iStatusSensitiveOk, DM_OK);
  CHECK_EQ(stCtx.iRcNoFlag, DM_PLUG_OK);
  CHECK_EQ(stCtx.iStatusNoFlag, BF_SEC_E_SENSITIVE_REQUIRED);

  for (iLoops = 0; iLoops < 20; iLoops++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
  bf_api_local_rpc_fini();
  bf_svc_sec_fini();
  bf_test_vault_fini();
  dm_db_close();
  dm_link_fini();
  for (iLoops = 0; iLoops < 20; iLoops++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
  (void)dm_fs_rm_rf(acDir);
}

typedef struct mock_dyn_resp_ctx
{
  const char *pcPayload;
  size_t uLen;
  bool_t bForceOverflow;
} mock_dyn_resp_ctx_st;

static int mock_dyn_transport(dm_in const bf_cli_global_opt_st *pstOpt,
                              dm_in const bf_cli_rpc_req_st *pstReq,
                              dm_io bf_cli_dynbuf_st *pstRespBuf, dm_io void *pvUser)
{
  mock_dyn_resp_ctx_st *pstC = (mock_dyn_resp_ctx_st *)pvUser;
  (void)pstOpt;
  (void)pstReq;
  if (DM_TRUE == pstC->bForceOverflow)
  {
    return DM__OVERFLOW;
  }
  if ((pstC->uLen >= BF_CLI_RESP_MAX) || (pstC->uLen >= pstRespBuf->uMaxCap))
  {
    return DM__OVERFLOW;
  }
  return bf_cli_dynbuf_append_n(pstRespBuf, pstC->pcPayload, pstC->uLen);
}

static int run_cli_capture_dyn(int argc, const char *const *argv,
                               bf_cli_transport_dyn_fn pfTransportDyn, void *pvUser, char *pcOutBuf,
                               size_t uOutCap, char *pcErrBuf, size_t uErrCap)
{
  FILE *pfIn = tmpfile();
  FILE *pfOut = tmpfile();
  FILE *pfErr = tmpfile();
  bf_cli_io_st stIo;
  int iExit = 0;
  size_t uN = 0u;

  CHECK((NULL != pfIn) && (NULL != pfOut) && (NULL != pfErr));
  memset(&stIo, 0, sizeof(stIo));
  stIo.pfIn = pfIn;
  stIo.pfOut = pfOut;
  stIo.pfErr = pfErr;
  stIo.pfTransportDyn = pfTransportDyn;
  stIo.pvTransportUser = pvUser;

  iExit = bf_cli_exec(argc, (char *const *)argv, &stIo);

  rewind(pfOut);
  uN = fread(pcOutBuf, 1u, uOutCap - 1u, pfOut);
  pcOutBuf[uN] = '\0';

  rewind(pfErr);
  uN = fread(pcErrBuf, 1u, uErrCap - 1u, pfErr);
  pcErrBuf[uN] = '\0';

  (void)fclose(pfIn);
  (void)fclose(pfOut);
  (void)fclose(pfErr);
  return iExit;
}

static void test_large_dynamic_resp_and_overflow(void)
{
  const char *apcList[] = {"botflow-cli", "task", "list", "--proj", "43430", "--json"};
  const size_t uBodyFill = 128u * 1024u;
  const size_t uPayCap = uBodyFill + 256u;
  const size_t uOutCap = uBodyFill + 1024u;
  char *pcPayload = (char *)dm_malloc_tag(uPayCap, DM_MEM_TAG_SCENARIO);
  char *pcOut = (char *)dm_malloc_tag(uOutCap, DM_MEM_TAG_SCENARIO);
  char acErr[1024];
  mock_dyn_resp_ctx_st stDyn;
  int iExit = 0;
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcBlob = NULL;
  size_t uPos = 0u;

  CHECK((NULL != pcPayload) && (NULL != pcOut));
  uPos = (size_t)snprintf(pcPayload, uPayCap, "{\"tasks\":[{\"id\":1,\"blob\":\"");
  memset(pcPayload + uPos, 'X', uBodyFill);
  uPos += uBodyFill;
  uPos += (size_t)snprintf(pcPayload + uPos, uPayCap - uPos, "\"}]}");

  /* 1. >64KiB (128KiB) valid JSON response via pfTransportDyn exits 0 & parses cleanly */
  memset(&stDyn, 0, sizeof(stDyn));
  stDyn.pcPayload = pcPayload;
  stDyn.uLen = uPos;
  stDyn.bForceOverflow = DM_FALSE;
  iExit = run_cli_capture_dyn(6, apcList, mock_dyn_transport, &stDyn, pcOut, uOutCap, acErr,
                              sizeof(acErr));
  CHECK_EQ(iExit, BF_CLI_EXIT_OK);
  CHECK(strlen(pcOut) > uBodyFill);
  pstDoc = dm_json_read(pcOut, strlen(pcOut), 0u, &iErr);
  CHECK((NULL != pstDoc) && (DM_OK == iErr));
  pstRoot = dm_json_doc_root(pstDoc);
  pcBlob = dm_json_str(pstRoot, "/data/tasks/0/blob", NULL);
  CHECK((NULL != pcBlob) && (uBodyFill == strlen(pcBlob)));
  dm_json_doc_free(pstDoc);

  /* 2. Overflow response returns non-zero exit with valid error JSON (never silent clamp) */
  memset(&stDyn, 0, sizeof(stDyn));
  stDyn.bForceOverflow = DM_TRUE;
  iExit = run_cli_capture_dyn(6, apcList, mock_dyn_transport, &stDyn, pcOut, uOutCap, acErr,
                              sizeof(acErr));
  CHECK(BF_CLI_EXIT_OK != iExit);
  CHECK_EQ(iExit, BF_CLI_EXIT_BAD_ARG);
  assert_valid_json(pcOut);
  CHECK(NULL != strstr(pcOut, "\"ok\":false"));
  CHECK(NULL != strstr(pcOut, "DM_OVERFLOW"));

  dm_free_tag(pcOut);
  dm_free_tag(pcPayload);
}

int main(void)
{
  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_log_set_console(0);

  test_all_15_groups_parsing();
  test_bf498_pruned_commands_rejected();
  test_bf498_merged_and_hidden_help();
  test_sensitive_guards_and_stdin();
  test_exit_codes_0_to_9();
  test_end_to_end_local_rpc();
  test_audit_p1_5_cli_regressions();
  test_real_uds_ipc_sensitive_wire();
  test_large_dynamic_resp_and_overflow();
  CHECK_EQ(dm_loop_close(dm_default_loop()), 0);

  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
  }
  CHECK_EQ(dm_mem_leaked_bytes(), 0u);
  (void)fprintf(stdout, "[PASS] test_api_cli (15 groups + status, BF-498 pruning, sensitive guard, "
                        "0..9 exit codes, pure JSON, 0 leaks)\n");
  return 0;
}
