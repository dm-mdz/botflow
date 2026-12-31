/**
 ******************************************************************************
 * @file    test_bf639_w1c_mcp_profile_and_role_tools.c
 * @brief   BF-639 W1-C Unit Test #1 (P0-11A / P0-11B / P0-11C):
 *          - P0-11A: strict code whitelist (botflow only + declarative role allowlist), qa profile,
 *            AGY --gemini-dir even with 0 blocked user MCPs, Codex TOML parser;
 *          - P0-11B: role-sliced MCP tools/list exact counts (Coder=10, QA=14,
 *            Foreman=19, Director=27, Director+<mcp_tools:admin>=31) and 0
 *            non-spec private keys (perm_level/manager_only/required_tier/module);
 *          - P0-11C: same-conv [CHANNEL] dedup, conv-switch re-emit, session-load
 *            reset, and compact <botflow_host_tool_map> with large-log guidance.
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/link.h>
#include <dm/link_http.h>
#include <dm/mem.h>

#include "api/agent_acp/bf_api_acp_priv.h"
#include "api/mcp_server/bf_api_mcp.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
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

#define ASSERT_STR_EQ(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    if (0 != strcmp((a), (b)))                                                                     \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: '%s' != '%s'\n", __FILE__, __LINE__, (a), (b));               \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct w1c_env
{
  int64 i64ProjID;
  int64 i64DirBot;
  int64 i64DirAdminBot;
  int64 i64ForemanBot;
  int64 i64CoderBot;
  int64 i64QaBot;
  uint64 u64FakeMonoMs;
  bool_t bAsyncDone;
  int iAsyncRc;
  int64 i64AsyncID;
} w1c_env_st;

static w1c_env_st g_stE;

typedef struct http_cli_ctx
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  dm_timer_st stTimer;
  char *pcReq;
  size_t uReqLen;
  char acResp[65536];
  size_t uRespLen;
  int iHttpStatus;
  char acBody[60000];
  size_t uBodyLen;
  bool_t bDone;
  int iErr;
} http_cli_ctx_st;

static void cli_on_close(dm_io dm_handle_st *pstH)
{
  (void)pstH;
}

static void cli_finish(dm_io http_cli_ctx_st *pstC)
{
  if (DM_TRUE == pstC->bDone)
    return;
  pstC->bDone = DM_TRUE;
  (void)dm_timer_stop(&pstC->stTimer);
  if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
  {
    (void)dm_read_stop((dm_stream_st *)&pstC->stTcp);
    dm_close((dm_handle_st *)&pstC->stTcp, cli_on_close);
  }
  if (!dm_is_closing((dm_handle_st *)&pstC->stTimer))
    dm_close((dm_handle_st *)&pstC->stTimer, cli_on_close);
  dm_stop(dm_default_loop());
}

static void cli_on_timeout(dm_io dm_timer_st *pstT)
{
  http_cli_ctx_st *pstC = container_of(pstT, http_cli_ctx_st, stTimer);
  pstC->iErr = DM_TIMEOUT;
  cli_finish(pstC);
}

static void cli_on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstBuf)
{
  (void)pstH;
  (void)uSug;
  pstBuf->base = (char *)dm_malloc_tag(4096u, BF_MEM_TAG_HTTP);
  pstBuf->len = (NULL != pstBuf->base) ? 4096u : 0u;
}

static void cli_try_parse_http(dm_io http_cli_ctx_st *pstC)
{
  char *pcHdrEnd = strstr(pstC->acResp, "\r\n\r\n");
  size_t uHdrBytes = 0u;
  size_t uBodyAvail = 0u;
  const char *pcCL = NULL;
  long lCL = -1;

  if (NULL == pcHdrEnd)
    return;
  (void)sscanf(pstC->acResp, "HTTP/1.%*d %d", &pstC->iHttpStatus);
  uHdrBytes = (size_t)((pcHdrEnd + 4) - pstC->acResp);
  uBodyAvail = pstC->uRespLen - uHdrBytes;
  pcCL = strstr(pstC->acResp, "Content-Length:");
  if (NULL == pcCL)
    pcCL = strstr(pstC->acResp, "content-length:");
  if ((NULL != pcCL) && (pcCL < pcHdrEnd))
    lCL = strtol(pcCL + 15, NULL, 10);
  if ((lCL >= 0) && (uBodyAvail >= (size_t)lCL))
  {
    size_t uCopy =
        ((size_t)lCL < (sizeof(pstC->acBody) - 1u)) ? (size_t)lCL : (sizeof(pstC->acBody) - 1u);
    if (uCopy > 0u)
      memcpy(pstC->acBody, pstC->acResp + uHdrBytes, uCopy);
    pstC->acBody[uCopy] = '\0';
    pstC->uBodyLen = uCopy;
    cli_finish(pstC);
  }
}

static void cli_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                        dm_in const dm_buf_st *pstBuf)
{
  http_cli_ctx_st *pstC = container_of((dm_tcp_st *)pstS, http_cli_ctx_st, stTcp);
  if (nRead > 0)
  {
    size_t uAvail = (sizeof(pstC->acResp) - 1u) - pstC->uRespLen;
    size_t uCopy = ((size_t)nRead < uAvail) ? (size_t)nRead : uAvail;
    if (uCopy > 0u)
    {
      memcpy(pstC->acResp + pstC->uRespLen, pstBuf->base, uCopy);
      pstC->uRespLen += uCopy;
      pstC->acResp[pstC->uRespLen] = '\0';
    }
    cli_try_parse_http(pstC);
  }
  else if (nRead < 0)
  {
    cli_finish(pstC);
  }
  if (NULL != pstBuf->base)
    dm_free_tag(pstBuf->base);
}

static void cli_on_write(dm_io dm_write_st *pstReq, dm_in int iStatus)
{
  http_cli_ctx_st *pstC = container_of(pstReq, http_cli_ctx_st, stWrite);
  if (0 != iStatus)
  {
    pstC->iErr = iStatus;
    cli_finish(pstC);
  }
}

static void cli_on_connect(dm_io dm_connect_st *pstConn, dm_in int iStatus)
{
  http_cli_ctx_st *pstC = container_of(pstConn, http_cli_ctx_st, stConn);
  dm_buf_st stBuf;
  if (0 != iStatus)
  {
    pstC->iErr = iStatus;
    cli_finish(pstC);
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, cli_on_alloc, cli_on_read);
  stBuf.base = pstC->pcReq;
  stBuf.len = (unsigned int)pstC->uReqLen;
  (void)dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stBuf, 1u, cli_on_write);
}

static int http_post_mcp(dm_in uint16 u16Port, dm_in const char *pcBearer, dm_in const char *pcBody,
                         dm_out int *piStatusOut, dm_out char *pcBodyOut, dm_in size_t uBodyCap)
{
  http_cli_ctx_st stC;
  struct sockaddr_in stAddr;
  size_t uBodyLen = strlen(pcBody);
  char *pcRaw = (char *)dm_malloc_tag(uBodyLen + 512u, BF_MEM_TAG_HTTP);
  int iN = 0;

  if (NULL == pcRaw)
    return DM_ALLOC;
  memset(&stC, 0, sizeof(stC));
  iN = snprintf(pcRaw, uBodyLen + 512u,
                "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nAuthorization: Bearer %s\r\n"
                "Content-Type: application/json\r\nContent-Length: %zu\r\n"
                "Connection: close\r\n\r\n%s",
                (unsigned)u16Port, pcBearer, uBodyLen, pcBody);
  stC.pcReq = pcRaw;
  stC.uReqLen = (iN > 0) ? (size_t)iN : 0u;
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  (void)dm_tcp_init(dm_default_loop(), &stC.stTcp);
  (void)dm_timer_init(dm_default_loop(), &stC.stTimer);
  (void)dm_timer_start(&stC.stTimer, cli_on_timeout, 5000u, 0u);
  (void)dm_tcp_connect(&stC.stConn, &stC.stTcp, (const struct sockaddr *)&stAddr, cli_on_connect);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  dm_free_tag(pcRaw);
  if (DM_OK != stC.iErr)
    return stC.iErr;
  *piStatusOut = stC.iHttpStatus;
  if ((NULL != pcBodyOut) && (uBodyCap > 0u))
  {
    size_t uCopy = (stC.uBodyLen < (uBodyCap - 1u)) ? stC.uBodyLen : (uBodyCap - 1u);
    if (uCopy > 0u)
      memcpy(pcBodyOut, stC.acBody, uCopy);
    pcBodyOut[uCopy] = '\0';
  }
  return DM_OK;
}

static void on_stop_t(dm_io dm_timer_st *pstT)
{
  (void)pstT;
  dm_stop(dm_default_loop());
}

static void run_loop_ms(dm_in uint32 u32Ms)
{
  dm_timer_st stT;
  (void)dm_timer_init(dm_default_loop(), &stT);
  (void)dm_timer_start(&stT, on_stop_t, u32Ms, 0u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  if (!dm_is_closing((dm_handle_st *)&stT))
    dm_close((dm_handle_st *)&stT, cli_on_close);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void wait_async(dm_io w1c_env_st *pstE)
{
  uint32 u32I = 0u;
  for (u32I = 0u; (DM_FALSE == pstE->bAsyncDone) && (u32I < 100u); u32I++)
  {
    run_loop_ms(10u);
  }
}

static void on_proj_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstP,
                            dm_io void *pvU)
{
  w1c_env_st *pstE = (w1c_env_st *)pvU;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = (NULL != pstP) ? pstP->i64ID : 0;
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_role_upserted(dm_in int iRc, dm_in int64 i64RoleID, dm_in const char *pcUid,
                             dm_io void *pvU)
{
  w1c_env_st *pstE = (w1c_env_st *)pvU;
  (void)pcUid;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = i64RoleID;
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                           dm_io void *pvU)
{
  w1c_env_st *pstE = (w1c_env_st *)pvU;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = (NULL != pstOut) ? pstOut->i64BotID : 0;
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static bool_t hook_is_manager(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvU)
{
  w1c_env_st *pstE = (w1c_env_st *)pvU;
  (void)i64ProjID;
  return ((i64BotID == pstE->i64DirBot) || (i64BotID == pstE->i64DirAdminBot)) ? DM_TRUE : DM_FALSE;
}

static bool_t hook_is_foreman(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvU)
{
  w1c_env_st *pstE = (w1c_env_st *)pvU;
  (void)i64ProjID;
  return (i64BotID == pstE->i64ForemanBot) ? DM_TRUE : DM_FALSE;
}

static uint64 hook_mono_ms(dm_io void *pvU)
{
  w1c_env_st *pstE = (w1c_env_st *)pvU;
  return pstE->u64FakeMonoMs;
}

static uint32 count_tools_in_resp(dm_in const char *pcResp)
{
  uint32 u32Cnt = 0u;
  const char *pcP = pcResp;
  while (NULL != (pcP = strstr(pcP, "\"inputSchema\":")))
  {
    u32Cnt++;
    pcP += 14;
  }
  return u32Cnt;
}

static int test_p0_11a_profile_and_launch_args(dm_in const char *pcTmpDir)
{
  char acProf[32];
  bf_acp_slot_st stSlot;
  bf_acct_asset_item_st stAsset;
  char aacArgs[BF_ACP_CMD_ARGS_MAX][256];
  char acFakeHome[512];
  char acGemCfgDir[576];
  char acGemMcp[640];
  char acCodexDir[576];
  char acCodexToml[640];
  const char *pcOldHome = getenv("HOME");
  const char *pcOldCodex = getenv("CODEX_HOME");
  char acOldHome[512];
  char acOldCodex[512];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  bool_t bSawGemDir = DM_FALSE;
  bool_t bSawDisableChrome = DM_FALSE;
  bool_t bSawDisableCua = DM_FALSE;
  bool_t bSawDisableBotflow = DM_FALSE;
  bool_t bSawDisableCustom = DM_FALSE;
  static const char s_acGemEmpty[] =
      "{\"mcpServers\":{\"botflow_x\":{\"url\":\"http://127.0.0.1\"}}}\n";
  static const char s_acCodexToml[] = "[mcp_servers.chrome-devtools]\ncommand = \"npx\"\n\n"
                                      "[mcp_servers.cua-driver]\ncommand = \"cua\"\n\n"
                                      "[mcp_servers.botflow]\nurl = \"http://127.0.0.1\"\n\n"
                                      "[mcp_servers.custom-ext]\ncommand = \"custom-ext\"\n";

  /* 1. Profile resolution including qa / test / ui-test aliases */
  bf_acp__mcp_profile_reset_cache();
  bf_acp__mcp_profile_resolve(1, "QA <mcp_profile:qa>", NULL, acProf, sizeof(acProf));
  ASSERT_STR_EQ(acProf, "qa");
  bf_acp__mcp_profile_resolve(1, "QC <mcp_profile:ui-test>", NULL, acProf, sizeof(acProf));
  ASSERT_STR_EQ(acProf, "qa");
  bf_acp__mcp_profile_resolve(1, "Coder", NULL, acProf, sizeof(acProf));
  ASSERT_STR_EQ(acProf, "code");

  /* 2. Strict code whitelist vs qa allowlist vs declarative chat_role.mcp_bindings_json */
  memset(&stSlot, 0, sizeof(stSlot));
  memset(&stAsset, 0, sizeof(stAsset));
  stSlot.i64ProjID = 1;
  stSlot.i64BotID = 10;

  bf_str_copy(stSlot.acMcpProfile, sizeof(stSlot.acMcpProfile), "code");
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAsset, "botflow"), DM_TRUE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAsset, "botflow_abc"), DM_TRUE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAsset, "custom-ext"), DM_FALSE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAsset, "chrome-devtools"), DM_FALSE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAsset, "playwright-ext"), DM_FALSE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAsset, "cua-driver"), DM_FALSE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAsset, "ego-browser"), DM_FALSE);

  bf_str_copy(stSlot.acMcpProfile, sizeof(stSlot.acMcpProfile), "qa");
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAsset, "botflow"), DM_TRUE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAsset, "custom-ext"), DM_FALSE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAsset, "chrome-devtools"), DM_TRUE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAsset, "playwright-ext"), DM_TRUE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAsset, "cua-driver"), DM_TRUE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAsset, "ego-browser"), DM_TRUE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAsset, "blender-mcp"), DM_FALSE);

  /* T4-ISS-07: declarative chat_role.mcp_bindings_json allowlist supersedes profile */
  {
    bf_acp_spawn_req_st stBindReq;
    memset(&stBindReq, 0, sizeof(stBindReq));
    stBindReq.i64RoleID = 9;
    stBindReq.pcMcpBindingsJson = "[{\"asset_name\":\"custom-ext\",\"required\":true}]";
    bf_acp__mcp_bind_init_slot(&stSlot, &stBindReq);
    ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAsset, "botflow"), DM_TRUE);
    ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAsset, "custom-ext"), DM_TRUE);
    ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAsset, "chrome-devtools"), DM_FALSE);
    ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAsset, "unlisted-srv"), DM_FALSE);
  }

  /* 3. BF-642: AGY no longer emits --gemini-dir + Codex TOML parser preserved */
  acOldHome[0] = '\0';
  acOldCodex[0] = '\0';
  if (NULL != pcOldHome)
    bf_str_copy(acOldHome, sizeof(acOldHome), pcOldHome);
  if (NULL != pcOldCodex)
    bf_str_copy(acOldCodex, sizeof(acOldCodex), pcOldCodex);

  (void)snprintf(acFakeHome, sizeof(acFakeHome), "%s/fakehome", pcTmpDir);
  (void)snprintf(acGemCfgDir, sizeof(acGemCfgDir), "%s/.gemini/config", acFakeHome);
  (void)snprintf(acGemMcp, sizeof(acGemMcp), "%s/mcp_config.json", acGemCfgDir);
  (void)snprintf(acCodexDir, sizeof(acCodexDir), "%s/.codex", acFakeHome);
  (void)snprintf(acCodexToml, sizeof(acCodexToml), "%s/config.toml", acCodexDir);
  ASSERT_EQ(dm_fs_mkdir_p(acGemCfgDir, 0700), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acGemMcp, s_acGemEmpty, sizeof(s_acGemEmpty) - 1u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acCodexDir, 0700), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acCodexToml, s_acCodexToml, sizeof(s_acCodexToml) - 1u, 0600),
            DM_OK);

#ifdef _WIN32
  (void)_putenv_s("HOME", acFakeHome);
  (void)_putenv_s("CODEX_HOME", acCodexDir);
#else
  (void)dm_os_setenv("HOME", acFakeHome);
  (void)dm_os_setenv("CODEX_HOME", acCodexDir);
#endif

  memset(aacArgs, 0, sizeof(aacArgs));
  u32Cnt = bf_acp__mcp_profile_append_launch_args("agy", "code", pcTmpDir, aacArgs, 0u);
  ASSERT_EQ(u32Cnt, 0u);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(aacArgs[u32I], "--gemini-dir"))
      bSawGemDir = DM_TRUE;
  }
  ASSERT_EQ(bSawGemDir, DM_FALSE);

  memset(aacArgs, 0, sizeof(aacArgs));
  u32Cnt = bf_acp__mcp_profile_append_launch_args("codex", "code", pcTmpDir, aacArgs, 0u);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(aacArgs[u32I], "mcp_servers.chrome-devtools.enabled=false"))
      bSawDisableChrome = DM_TRUE;
    if (0 == strcmp(aacArgs[u32I], "mcp_servers.cua-driver.enabled=false"))
      bSawDisableCua = DM_TRUE;
    if (0 == strcmp(aacArgs[u32I], "mcp_servers.botflow.enabled=false"))
      bSawDisableBotflow = DM_TRUE;
    if (0 == strcmp(aacArgs[u32I], "mcp_servers.custom-ext.enabled=false"))
      bSawDisableCustom = DM_TRUE;
  }
  ASSERT_EQ(bSawDisableChrome, DM_TRUE);
  ASSERT_EQ(bSawDisableCua, DM_TRUE);
  ASSERT_EQ(bSawDisableBotflow, DM_FALSE);
  ASSERT_EQ(bSawDisableCustom, DM_TRUE);

#ifdef _WIN32
  (void)_putenv_s("HOME", acOldHome);
  (void)_putenv_s("CODEX_HOME", acOldCodex);
#else
  if ('\0' != acOldHome[0])
    (void)dm_os_setenv("HOME", acOldHome);
  else
    (void)dm_os_unsetenv("HOME");
  if ('\0' != acOldCodex[0])
    (void)dm_os_setenv("CODEX_HOME", acOldCodex);
  else
    (void)dm_os_unsetenv("CODEX_HOME");
#endif

  printf("  [PASS] P0-11A/BF-642: code/qa whitelist, AGY native base & Codex TOML parser\n");
  return 0;
}

static int test_p0_11c_channel_dedup_and_tool_map(void)
{
  bf_acp_slot_st stSlot;
  bf_acp_prompt_req_st stReq;
  char *pcOut = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;

  memset(&stSlot, 0, sizeof(stSlot));
  stSlot.bUsed = DM_TRUE;
  stSlot.i64ProjID = 1;
  stSlot.i64BotID = 100;
  stSlot.i64ConvID = 501;
  stSlot.bRestrictSubagents = DM_TRUE;
  bf_str_copy(stSlot.acVendor, sizeof(stSlot.acVendor), "agy");

  memset(&stReq, 0, sizeof(stReq));
  stReq.i64ConvID = 501;
  stReq.pcConvKindOpt = "dm_bot";
  stReq.pcRolePromptOpt = "Coder";

  /* Verify AGY native system channel emits compact <botflow_host_tool_map> with slice guidance */
  {
    char *pcMeta = NULL;
    size_t uMLen = 0u;
    size_t uMCap = 0u;
    bf_str_copy(stSlot.acRolePrompt, sizeof(stSlot.acRolePrompt), "Coder");
    ASSERT_EQ(bf_acp__guard_append_session_meta(&pcMeta, &uMLen, &uMCap, &stSlot), DM_OK);
    ASSERT_TRUE(NULL != pcMeta);
    ASSERT_TRUE(NULL != strstr(pcMeta, "<botflow_host_tool_map>"));
    ASSERT_TRUE(NULL != strstr(pcMeta, "Large logs/reads"));
    dm_free_tag(pcMeta);
  }

  /* Turn 1: emits [CHANNEL conv_id=501 ...] */
  ASSERT_EQ(bf_acp__guard_build_prompt_zones(&stSlot, &stReq, 100, 501, &pcOut, &uLen, &uCap),
            DM_OK);
  ASSERT_TRUE(NULL != pcOut);
  ASSERT_TRUE(NULL != strstr(pcOut, "[CHANNEL conv_id=501 kind=dm_bot"));
  dm_free_tag(pcOut);
  pcOut = NULL;
  uLen = 0u;
  uCap = 0u;

  /* Turn 2 same conv & kind: [CHANNEL ...] deduplicated */
  ASSERT_EQ(bf_acp__guard_build_prompt_zones(&stSlot, &stReq, 100, 501, &pcOut, &uLen, &uCap),
            DM_OK);
  ASSERT_TRUE(NULL != pcOut);
  ASSERT_TRUE(NULL == strstr(pcOut, "[CHANNEL "));
  dm_free_tag(pcOut);
  pcOut = NULL;
  uLen = 0u;
  uCap = 0u;

  /* Turn 3 switching conv -> re-emits [CHANNEL conv_id=502 ...] */
  stReq.i64ConvID = 502;
  stReq.pcConvKindOpt = "dm_human";
  ASSERT_EQ(bf_acp__guard_build_prompt_zones(&stSlot, &stReq, 100, 502, &pcOut, &uLen, &uCap),
            DM_OK);
  ASSERT_TRUE(NULL != pcOut);
  ASSERT_TRUE(NULL != strstr(pcOut, "[CHANNEL conv_id=502 kind=dm_human"));
  dm_free_tag(pcOut);
  pcOut = NULL;
  uLen = 0u;
  uCap = 0u;

  /* Session reload resets channel dedup state -> re-emits on same conv 502 */
  bf_acp__guard_on_session_loaded(&stSlot);
  ASSERT_EQ(bf_acp__guard_build_prompt_zones(&stSlot, &stReq, 100, 502, &pcOut, &uLen, &uCap),
            DM_OK);
  ASSERT_TRUE(NULL != pcOut);
  ASSERT_TRUE(NULL != strstr(pcOut, "[CHANNEL conv_id=502 kind=dm_human"));
  dm_free_tag(pcOut);

  printf("  [PASS] P0-11C: same-conv [CHANNEL] dedup, conv-switch & session-load re-emit\n");
  return 0;
}

static int create_bot_with_prompt(dm_in int64 i64ProjID, dm_in const char *pcName,
                                  dm_in const char *pcRolePrompt, dm_out int64 *pi64BotOut)
{
  bf_chat_role_st stRole;
  bf_chat_bot_create_in_st stIn;
  int64 i64RoleID = 0;

  if ((NULL != pcRolePrompt) && ('\0' != pcRolePrompt[0]))
  {
    memset(&stRole, 0, sizeof(stRole));
    stRole.i64ProjID = i64ProjID;
    bf_str_copy(stRole.acName, sizeof(stRole.acName), pcName);
    bf_str_copy(stRole.acRolePrompt, sizeof(stRole.acRolePrompt), pcRolePrompt);
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_role_upsert(&stRole, on_role_upserted, &g_stE), DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    i64RoleID = g_stE.i64AsyncID;
  }
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64ProjID = i64ProjID;
  stIn.pcName = pcName;
  stIn.pcRole = pcName;
  stIn.i64RoleID = i64RoleID;
  stIn.pcVendor = "agy";
  stIn.pcPermMode = "default";
  g_stE.bAsyncDone = DM_FALSE;
  ASSERT_EQ(bf_chat_bot_create(&stIn, on_bot_created, &g_stE), DM_OK);
  wait_async(&g_stE);
  ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
  *pi64BotOut = g_stE.i64AsyncID;
  return 0;
}

static int verify_tools_list_slice(dm_in uint16 u16Port, dm_in const char *pcTok,
                                   dm_in uint32 u32ExpectedCnt, dm_in const char *pcMustHave,
                                   dm_in const char *pcMustNotHave)
{
  char acResp[65536];
  int iStatus = 0;

  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, pcTok,
                          "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/list\"}", &iStatus,
                          acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_EQ(count_tools_in_resp(acResp), u32ExpectedCnt);
  ASSERT_TRUE(NULL == strstr(acResp, "\"perm_level\""));
  ASSERT_TRUE(NULL == strstr(acResp, "\"manager_only\""));
  ASSERT_TRUE(NULL == strstr(acResp, "\"required_tier\""));
  ASSERT_TRUE(NULL == strstr(acResp, "\"module\""));
  if (NULL != pcMustHave)
    ASSERT_TRUE(NULL != strstr(acResp, pcMustHave));
  if (NULL != pcMustNotHave)
    ASSERT_TRUE(NULL == strstr(acResp, pcMustNotHave));
  return 0;
}

int main(void)
{
  char acDir[256];
  char acDb[320];
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_biz_tool_opt_st stToolOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_mcp_opt_st stMcpOpt;
  bf_mcp_tool_meta_st astAll[64];
  uint32 u32AllCnt = 0u;
  char acTokCoder[128];
  char acTokQa[128];
  char acTokForeman[128];
  char acTokDir[128];
  char acTokDirAdmin[128];
  uint16 u16Port = 0u;
  int iTry = 0;
  int iRc = DM_OK;
  size_t uLeak = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  memset(&g_stE, 0, sizeof(g_stE));
  g_stE.u64FakeMonoMs = 100000ull;
  ASSERT_EQ(bf_test_db_fixture_make_dir("bf639_t1", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/t1.db", acDir);

  ASSERT_EQ(test_p0_11a_profile_and_launch_args(acDir), 0);
  ASSERT_EQ(test_p0_11c_channel_dedup_and_tool_map(), 0);

  ASSERT_EQ(dm_link_init(), DM_OK);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_proc_init(NULL), DM_OK);
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_mac";
  stWsHooks.pcLocalOs = "mac";
  stWsHooks.pcBackupDir = acDir;
  ASSERT_EQ(bf_biz_workspace_init(&stWsHooks), DM_OK);
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_mac";
  stChatHooks.pfIsManagerBot = hook_is_manager;
  stChatHooks.pvUser = &g_stE;
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  ASSERT_EQ(bf_biz_task_init(NULL), DM_OK);
  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_biz_tool_init(&stToolOpt), DM_OK);
  ASSERT_EQ(bf_biz_tool_migrate_db(dm_db_init_handle()), DM_OK);
  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_mac";
  stClOpt.pcLocalName = "Mac";
  stClOpt.pcLocalOs = "mac";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = 20u;
  stClOpt.pcLocalHarnessesJson = "[{\"vendor\":\"agy\",\"enabled\":true,\"status\":\"ok\"}]";
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  ASSERT_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  {
    bf_ws_proj_create_req_st stPR;
    memset(&stPR, 0, sizeof(stPR));
    stPR.pcName = "BF639W1C";
    stPR.pcWorkDir = acDir;
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_ws_proj_create(&stPR, on_proj_created, &g_stE), DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    g_stE.i64ProjID = g_stE.i64AsyncID;
  }

  ASSERT_EQ(create_bot_with_prompt(g_stE.i64ProjID, "Coder", "C11 Coder", &g_stE.i64CoderBot), 0);
  ASSERT_EQ(
      create_bot_with_prompt(g_stE.i64ProjID, "QA", "Tester <mcp_profile:qa>", &g_stE.i64QaBot), 0);
  ASSERT_EQ(
      create_bot_with_prompt(g_stE.i64ProjID, "Foreman", "Wave Foreman", &g_stE.i64ForemanBot), 0);
  ASSERT_EQ(
      create_bot_with_prompt(g_stE.i64ProjID, "Director", "Project Director", &g_stE.i64DirBot), 0);
  ASSERT_EQ(create_bot_with_prompt(g_stE.i64ProjID, "DirAdmin", "Director <mcp_tools:admin>",
                                   &g_stE.i64DirAdminBot),
            0);

  ASSERT_EQ(gate_token_issue(g_stE.i64ProjID, g_stE.i64CoderBot, acTokCoder, sizeof(acTokCoder)),
            DM_OK);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjID, g_stE.i64QaBot, acTokQa, sizeof(acTokQa)), DM_OK);
  ASSERT_EQ(
      gate_token_issue(g_stE.i64ProjID, g_stE.i64ForemanBot, acTokForeman, sizeof(acTokForeman)),
      DM_OK);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjID, g_stE.i64DirBot, acTokDir, sizeof(acTokDir)), DM_OK);
  ASSERT_EQ(
      gate_token_issue(g_stE.i64ProjID, g_stE.i64DirAdminBot, acTokDirAdmin, sizeof(acTokDirAdmin)),
      DM_OK);

  /* 5124 metadata still returns full 48 tools (incl. BF-616 + BF-724 + BF-732 + BF-762 +
   * BF-750/683/701) */
  ASSERT_EQ(bf_mcp_tools_list(astAll, 64u, &u32AllCnt), DM_OK);
  ASSERT_EQ(u32AllCnt, BF_MCP_BUILTIN_TOOL_COUNT);

  for (iTry = 0; iTry < 16; iTry++)
  {
    u16Port = (uint16)(27000u + (uint16)((dm_hrtime() + (uint64)iTry * 37ull) % 12000ull));
    memset(&stMcpOpt, 0, sizeof(stMcpOpt));
    stMcpOpt.u16Port = u16Port;
    stMcpOpt.u32RateLimitPerSec = 100u;
    stMcpOpt.pfIsManagerBot = hook_is_manager;
    stMcpOpt.pfIsForemanBot = hook_is_foreman;
    stMcpOpt.pfNowMonoMs = hook_mono_ms;
    stMcpOpt.pvUser = &g_stE;
    iRc = bf_api_mcp_start(&stMcpOpt);
    if (DM_OK == iRc)
      break;
  }
  ASSERT_EQ(iRc, DM_OK);

  ASSERT_EQ(verify_tools_list_slice(u16Port, acTokCoder, 20u, "\"botflow_task_submit\"",
                                    "\"botflow_cu_action\""),
            0);
  /* BF-750 + BF-762 + S1226-200321 + T4-ISS-07: QA bot has CORE + VAULT_RUN + QA_UI + BROWSER */
  ASSERT_EQ(verify_tools_list_slice(u16Port, acTokQa, 24u, "\"botflow_browser_act\"",
                                    "\"botflow_tool_exec\""),
            0);
  ASSERT_EQ(verify_tools_list_slice(u16Port, acTokForeman, 30u, "\"botflow_task_batch_create\"",
                                    "\"botflow_bot_set_managed_devices\""),
            0);
  ASSERT_EQ(verify_tools_list_slice(u16Port, acTokDir, 44u, "\"botflow_bot_set_managed_devices\"",
                                    "\"botflow_bot_delete\""),
            0);
  ASSERT_EQ(verify_tools_list_slice(u16Port, acTokDirAdmin, 46u, "\"botflow_bot_delete\"",
                                    "\"botflow_tool_term_open\""),
            0);
  printf("  [PASS] P0-11B: role-sliced tools/list (20/24/30/44/46) & 0 private keys\n");

  bf_api_mcp_stop();
  bf_svc_proc_fini();
  run_loop_ms(30u);
  bf_biz_cluster_fini();
  bf_biz_tool_fini();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_link_fini();
  dm_db_close();
  run_loop_ms(50u);
  {
    int iD = 0;
    for (iD = 0; iD < 8; iD++)
      (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[PASS] test_bf639_w1c_mcp_profile_and_role_tools (0 bytes leaked)\n");
  return 0;
}
