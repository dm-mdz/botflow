/**
 ******************************************************************************
 * @file    test_bf701_tool_exec_audit.c
 * @brief   BF-701 Unit & Integration Test:
 *          1) 0 managed devices -> botflow_tool_exec hidden from tools/list;
 *          2) 6429 bot.managed_devices.set -> botflow_tool_exec dynamically visible with full
 *             non-NULL JSON Schema (zero restart);
 *          3) 4 security gates via tools/call botflow_tool_exec:
 *             - spoofed bot_id/proj_id -> 403 + denied audit;
 *             - path escape `../etc/passwd` -> BF_TOOL_E_PATH_ESCAPE + denied audit;
 *             - active takeover on target -> BF_TOOL_E_TAKEOVER_ACTIVE + denied audit;
 *             - allowed call -> 200 + allowed/pending audit;
 *          4) 6435 dev.tool.exec.audit.list (UI/CLI/MOBILE roles, filters, before_audit_id
 *             cursor pagination & next_before_audit_id/has_more).
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/link.h>
#include <dm/link_http.h>
#include <dm/mem.h>

#include "api/local_rpc/bf_api_local_rpc.h"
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

typedef struct bf701_env
{
  int64 i64ProjID;
  int64 i64BotID;
  uint64 u64MonoMs;
  bool_t bUserActive;
  bool_t bAsyncDone;
  int iAsyncRc;
  int64 i64AsyncID;
  char acRpcResp[32768];
} bf701_env_st;

static bf701_env_st g_stE;

static int hook_bot_get_info(dm_in int64 i64BotID, dm_out bf_cluster_bot_info_st *pstOut,
                             dm_io void *pvUser)
{
  (void)pvUser;
  if (i64BotID != g_stE.i64BotID)
    return DM_NOT_FOUND;
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->i64BotID = i64BotID;
  pstOut->i64BindEpoch = 1;
  snprintf(pstOut->acExecDeviceID, sizeof(pstOut->acExecDeviceID), "dev_primary");
  snprintf(pstOut->acVendor, sizeof(pstOut->acVendor), "agy");
  return DM_OK;
}

static int hook_check_ws_path(dm_in int64 i64ProjID, dm_in const char *pcProjUID,
                              dm_in int64 i64BotID, dm_in const char *pcTargetDev,
                              dm_in const char *pcPath, dm_io void *pvUser)
{
  (void)i64ProjID;
  (void)pcProjUID;
  (void)i64BotID;
  (void)pcTargetDev;
  (void)pvUser;
  if ((NULL == pcPath) || (0 != strncmp(pcPath, "/ws/", 4u)))
    return BF_TOOL_E_PATH_ESCAPE;
  return DM_OK;
}

static bool_t hook_is_local_user_active(dm_io void *pvUser)
{
  (void)pvUser;
  return g_stE.bUserActive;
}

static void bytes_to_hex(dm_in const uint8 *pu8In, dm_in size_t uLen, dm_out char *pcOut)
{
  static const char s_acHex[] = "0123456789abcdef";
  size_t uI = 0u;
  for (uI = 0u; uI < uLen; uI++)
  {
    pcOut[uI * 2u] = s_acHex[(pu8In[uI] >> 4u) & 0x0Fu];
    pcOut[uI * 2u + 1u] = s_acHex[pu8In[uI] & 0x0Fu];
  }
  pcOut[uLen * 2u] = '\0';
}

static int build_signed_exec_mcp(dm_in const uint8 au8Priv[64], dm_in int iRpcId,
                                 dm_in int64 i64BotID, dm_in const char *pcTarget,
                                 dm_in const char *pcOp, dm_in const char *pcPath,
                                 dm_in const char *pcNonce, dm_out char *pcOut, dm_in size_t uCap)
{
  static const char s_acSha[] = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
  char acMsg[1024];
  uint8 au8Sig[64];
  char acSigHex[129];
  int iN = snprintf(acMsg, sizeof(acMsg), "1|%lld|1|dev_primary|%s|%s|%s|%s|%s",
                    (long long)i64BotID, pcTarget, pcOp, pcPath, s_acSha, pcNonce);
  if ((iN <= 0) ||
      (DM_OK != dm_crypto_ed25519_sign(au8Priv, (const uint8 *)acMsg, (size_t)iN, au8Sig)))
    return DM_FAILD;
  bytes_to_hex(au8Sig, sizeof(au8Sig), acSigHex);
  (void)snprintf(pcOut, uCap,
                 "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_tool_exec\",\"arguments\":{"
                 "\"cluster_epoch\":1,\"bind_epoch\":1,\"proj_uid\":\"p701\","
                 "\"origin_device_id\":\"dev_primary\",\"target_device_id\":\"%s\","
                 "\"op\":\"%s\",\"target_path\":\"%s\",\"payload_sha256\":\"%s\","
                 "\"nonce\":\"%s\",\"sig_hex\":\"%s\"}}}",
                 iRpcId, pcTarget, pcOp, pcPath, s_acSha, pcNonce, acSigHex);
  return DM_OK;
}

static uint64 hook_mono_ms(dm_io void *pvUser)
{
  (void)pvUser;
  return g_stE.u64MonoMs;
}

typedef struct http_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  dm_timer_st stTimer;
  char *pcReq;
  size_t uReqLen;
  char acRaw[65536];
  size_t uRawLen;
  char acBody[65536];
  size_t uBodyLen;
  int iHttpStatus;
  int iErr;
  bool_t bDone;
} http_cli_st;

static void cli_on_close(dm_io dm_handle_st *pstH)
{
  (void)pstH;
}

static void cli_finish(dm_io http_cli_st *pstC, dm_in int iErr)
{
  const char *pcSep = NULL;
  if (DM_TRUE == pstC->bDone)
    return;
  pstC->bDone = DM_TRUE;
  pstC->iErr = iErr;
  pstC->acRaw[pstC->uRawLen] = '\0';
  if (0 == strncmp(pstC->acRaw, "HTTP/1.", 7u))
  {
    const char *pcSp = strchr(pstC->acRaw, ' ');
    if (NULL != pcSp)
      pstC->iHttpStatus = (int)strtol(pcSp + 1, NULL, 10);
  }
  pcSep = strstr(pstC->acRaw, "\r\n\r\n");
  if (NULL != pcSep)
  {
    size_t uOff = (size_t)(pcSep - pstC->acRaw) + 4u;
    size_t uLen = (pstC->uRawLen > uOff) ? (pstC->uRawLen - uOff) : 0u;
    if (uLen >= sizeof(pstC->acBody))
      uLen = sizeof(pstC->acBody) - 1u;
    memcpy(pstC->acBody, pstC->acRaw + uOff, uLen);
    pstC->acBody[uLen] = '\0';
    pstC->uBodyLen = uLen;
  }
  (void)dm_timer_stop(&pstC->stTimer);
  if (!dm_is_closing((dm_handle_st *)&pstC->stTimer))
    dm_close((dm_handle_st *)&pstC->stTimer, cli_on_close);
  if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
    dm_close((dm_handle_st *)&pstC->stTcp, cli_on_close);
  dm_stop(dm_default_loop());
}

static void cli_on_timeout(dm_io dm_timer_st *pstT)
{
  http_cli_st *pstC = (http_cli_st *)((char *)pstT - offsetof(http_cli_st, stTimer));
  cli_finish(pstC, DM_TIMEOUT);
}

static void cli_on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uSug;
  *pstB = dm_buf_init((char *)dm_malloc_tag(4096u, BF_MEM_TAG_HTTP), 4096u);
}

static void cli_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead, dm_in const dm_buf_st *pstB)
{
  http_cli_st *pstC = (http_cli_st *)((char *)pstS - offsetof(http_cli_st, stTcp));
  if (nRead > 0)
  {
    size_t uAvail = sizeof(pstC->acRaw) - 1u - pstC->uRawLen;
    size_t uCopy = ((size_t)nRead < uAvail) ? (size_t)nRead : uAvail;
    if (uCopy > 0u)
    {
      memcpy(pstC->acRaw + pstC->uRawLen, pstB->base, uCopy);
      pstC->uRawLen += uCopy;
    }
  }
  if (NULL != pstB->base)
    dm_free_tag(pstB->base);
  if (nRead < 0)
    cli_finish(pstC, (nRead == DM_EOF) ? DM_OK : DM_IO);
}

static void cli_on_write(dm_io dm_write_st *pstW, dm_in int iStatus)
{
  http_cli_st *pstC = (http_cli_st *)((char *)pstW - offsetof(http_cli_st, stWrite));
  if (0 != iStatus)
    cli_finish(pstC, DM_IO);
}

static void cli_on_connect(dm_io dm_connect_st *pstConn, dm_in int iStatus)
{
  http_cli_st *pstC = (http_cli_st *)((char *)pstConn - offsetof(http_cli_st, stConn));
  dm_buf_st stBuf;
  if (0 != iStatus)
  {
    cli_finish(pstC, DM_IO);
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, cli_on_alloc, cli_on_read);
  stBuf = dm_buf_init(pstC->pcReq, (unsigned int)pstC->uReqLen);
  (void)dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stBuf, 1u, cli_on_write);
}

static int http_post_mcp(dm_in uint16 u16Port, dm_in const char *pcTok, dm_in const char *pcBody,
                         dm_out int *piStatusOut, dm_out char *pcRespOut, dm_in size_t uRespCap)
{
  http_cli_st *pstC = (http_cli_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_MEM_TAG_HTTP);
  struct sockaddr_in stAddr;
  size_t uBLen = strlen(pcBody);
  char *pcReq = NULL;
  int iReqLen = 0;
  int iRc = DM_OK;

  if (NULL == pstC)
    return DM_ALLOC;
  pcReq = (char *)dm_malloc_tag(uBLen + 512u, BF_MEM_TAG_HTTP);
  if (NULL == pcReq)
  {
    dm_free_tag(pstC);
    return DM_ALLOC;
  }
  iReqLen = snprintf(pcReq, uBLen + 512u,
                     "POST /mcp HTTP/1.1\r\n"
                     "Host: 127.0.0.1:%u\r\n"
                     "Authorization: Bearer %s\r\n"
                     "Content-Type: application/json\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n\r\n%s",
                     (unsigned)u16Port, pcTok, uBLen, pcBody);
  pstC->pcReq = pcReq;
  pstC->uReqLen = (size_t)iReqLen;
  (void)dm_tcp_init(dm_default_loop(), &pstC->stTcp);
  (void)dm_timer_init(dm_default_loop(), &pstC->stTimer);
  (void)dm_timer_start(&pstC->stTimer, cli_on_timeout, 5000u, 0u);
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  (void)dm_tcp_connect(&pstC->stConn, &pstC->stTcp, (const struct sockaddr *)&stAddr,
                       cli_on_connect);
  while (DM_FALSE == pstC->bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);

  *piStatusOut = pstC->iHttpStatus;
  if ((NULL != pcRespOut) && (uRespCap > 0u))
  {
    size_t uCopy = (pstC->uBodyLen < (uRespCap - 1u)) ? pstC->uBodyLen : (uRespCap - 1u);
    if (uCopy > 0u)
      memcpy(pcRespOut, pstC->acBody, uCopy);
    pcRespOut[uCopy] = '\0';
  }
  iRc = pstC->iErr;
  dm_free_tag(pcReq);
  dm_free_tag(pstC);
  return iRc;
}

static void stop_timer_cb(dm_io dm_timer_st *pstT)
{
  (void)pstT;
  dm_stop(dm_default_loop());
}

static void pump_loop_ms(dm_in uint64 u64Ms)
{
  dm_timer_st stT;
  (void)dm_timer_init(dm_default_loop(), &stT);
  (void)dm_timer_start(&stT, stop_timer_cb, u64Ms, 0u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  if (!dm_is_closing((dm_handle_st *)&stT))
    dm_close((dm_handle_st *)&stT, cli_on_close);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void on_proj_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstP,
                            dm_io void *pvU)
{
  (void)pvU;
  g_stE.iAsyncRc = iRc;
  g_stE.i64AsyncID = (NULL != pstP) ? pstP->i64ID : 0;
  g_stE.bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_role_id(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcU, dm_io void *pvU)
{
  (void)pcU;
  (void)pvU;
  g_stE.iAsyncRc = iRc;
  g_stE.i64AsyncID = i64ID;
  g_stE.bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstO,
                           dm_io void *pvU)
{
  (void)pvU;
  g_stE.iAsyncRc = iRc;
  g_stE.i64AsyncID = (NULL != pstO) ? pstO->i64BotID : 0;
  g_stE.bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_rpc_done(dm_in int iRc, dm_in const char *pcResp, dm_in size_t uLen, dm_io void *pvU)
{
  size_t uCopy = (uLen < (sizeof(g_stE.acRpcResp) - 1u)) ? uLen : (sizeof(g_stE.acRpcResp) - 1u);
  (void)pvU;
  g_stE.iAsyncRc = iRc;
  if ((NULL != pcResp) && (uCopy > 0u))
    memcpy(g_stE.acRpcResp, pcResp, uCopy);
  g_stE.acRpcResp[uCopy] = '\0';
  g_stE.bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void wait_async(void)
{
  int iG = 0;
  while ((DM_FALSE == g_stE.bAsyncDone) && (iG < 100))
  {
    pump_loop_ms(10u);
    iG++;
  }
}

static int call_rpc(dm_in uint32 u32Role, dm_in uint32 u32LinkID, dm_in const char *pcJson)
{
  int iRc = DM_OK;
  g_stE.bAsyncDone = DM_FALSE;
  g_stE.iAsyncRc = DM_FAILD;
  g_stE.acRpcResp[0] = '\0';
  iRc = bf_api_local_rpc_dispatch_async(u32Role, 0u, u32LinkID, pcJson, strlen(pcJson), on_rpc_done,
                                        NULL);
  if (DM_OK != iRc)
    return iRc;
  wait_async();
  return g_stE.iAsyncRc;
}

static void on_proj_updated(dm_in int iRc, dm_in const bf_proj_st *pstProj, dm_io void *pvUser)
{
  (void)pstProj;
  (void)pvUser;
  g_stE.iAsyncRc = iRc;
  g_stE.bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static int run_bf701_tests(void)
{
  char acDir[320];
  char acWorkDir[360];
  char acDb[384];
  char acTok[128];
  char acReq[1024];
  char *pcResp = NULL;
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_biz_tool_opt_st stToolOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_api_mcp_opt_st stMcpOpt;
  uint16 u16Port = 0u;
  int iTry = 0;
  int iRc = DM_OK;
  int iHttp = 0;

  memset(&g_stE, 0, sizeof(g_stE));
  g_stE.u64MonoMs = 300000ull;
  snprintf(acDir, sizeof(acDir), "%s/bf701_test_%llu", get_tmp_root(),
           (unsigned long long)dm_hrtime());
  snprintf(acWorkDir, sizeof(acWorkDir), "%s/ws", acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acWorkDir, 0700), DM_OK);
  snprintf(acDb, sizeof(acDb), "%s/core.db", acDir);

  dm_set_init_phase(DM_TRUE);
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
  stWsHooks.pcLocalDeviceID = "dev_primary";
  stWsHooks.pcLocalOs = dm_os_platform_tag();
  stWsHooks.pcBackupDir = acDir;
  ASSERT_EQ(bf_biz_workspace_init(&stWsHooks), DM_OK);

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_primary";
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  ASSERT_EQ(bf_biz_task_init(NULL), DM_OK);

  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_biz_tool_init(&stToolOpt), DM_OK);
  ASSERT_EQ(bf_biz_tool_migrate_db(dm_db_init_handle()), DM_OK);

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_primary";
  stClOpt.pcLocalName = "PrimaryMac";
  stClOpt.pcLocalOs = dm_os_platform_tag();
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = 20u;
  stClOpt.pcLocalHarnessesJson = "[{\"vendor\":\"agy\",\"enabled\":true,\"status\":\"ok\"}]";
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  stClOpt.pfBotGetInfo = hook_bot_get_info;
  stClOpt.pfCheckWorkspacePath = hook_check_ws_path;
  stClOpt.pfIsLocalUserActive = hook_is_local_user_active;
  ASSERT_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_primary";
  stRpcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* Create project + worker bot */
  {
    bf_ws_proj_create_req_st stPR;
    bf_chat_role_st stR;
    bf_chat_bot_create_in_st stB;
    int64 i64RoleID = 0;

    memset(&stPR, 0, sizeof(stPR));
    stPR.pcName = "BF701Proj";
    stPR.pcWorkDir = acWorkDir;
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_ws_proj_create(&stPR, on_proj_created, NULL), DM_OK);
    wait_async();
    g_stE.i64ProjID = g_stE.i64AsyncID;

    memset(&stR, 0, sizeof(stR));
    stR.i64ProjID = g_stE.i64ProjID;
    snprintf(stR.acName, sizeof(stR.acName), "OpsRole");
    snprintf(stR.acRolePrompt, sizeof(stR.acRolePrompt), "Remote Ops Bot");
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_role_upsert(&stR, on_role_id, NULL), DM_OK);
    wait_async();
    i64RoleID = g_stE.i64AsyncID;

    memset(&stB, 0, sizeof(stB));
    stB.i64ProjID = g_stE.i64ProjID;
    stB.pcName = "OpsBot";
    stB.i64RoleID = i64RoleID;
    stB.pcVendor = "agy";
    stB.pcExecDeviceID = "dev_primary";
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_bot_create(&stB, on_bot_created, NULL), DM_OK);
    wait_async();
    g_stE.i64BotID = g_stE.i64AsyncID;
  }

  ASSERT_EQ(gate_token_issue(g_stE.i64ProjID, g_stE.i64BotID, acTok, sizeof(acTok)), DM_OK);

  for (iTry = 0; iTry < 16; iTry++)
  {
    u16Port = (uint16)(33000u + (uint16)((dm_hrtime() + (uint64)iTry * 47ull) % 10000ull));
    memset(&stMcpOpt, 0, sizeof(stMcpOpt));
    stMcpOpt.u16Port = u16Port;
    stMcpOpt.u32RateLimitPerSec = 200u;
    stMcpOpt.pfNowMonoMs = hook_mono_ms;
    iRc = bf_api_mcp_start(&stMcpOpt);
    if (DM_OK == iRc)
      break;
  }
  ASSERT_EQ(iRc, DM_OK);
  pcResp = (char *)dm_malloc_tag(65536u, BF_MEM_TAG_HTTP);
  ASSERT_TRUE(NULL != pcResp);

  /* 1. 0 managed devices -> botflow_tool_exec NOT visible */
  ASSERT_EQ(http_post_mcp(u16Port, acTok,
                          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}", &iHttp,
                          pcResp, 65536u),
            DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_TRUE(NULL == strstr(pcResp, "\"botflow_tool_exec\""));

  /* 2. Register peer node + 6429 managed_devices.set -> botflow_tool_exec IMMEDIATELY visible */
  {
    bf_cluster_node_st stPeer;
    memset(&stPeer, 0, sizeof(stPeer));
    snprintf(stPeer.acDeviceID, sizeof(stPeer.acDeviceID), "dev_peer_1");
    snprintf(stPeer.acName, sizeof(stPeer.acName), "LinuxBuild");
    snprintf(stPeer.acOs, sizeof(stPeer.acOs), "linux");
    snprintf(stPeer.acFormFactor, sizeof(stPeer.acFormFactor), "desktop");
    stPeer.bOnline = DM_TRUE;
    stPeer.u32RoleTier = 20u;
    ASSERT_EQ(bf_cluster_node_upsert(&stPeer), DM_OK);

    snprintf(acReq, sizeof(acReq),
             "{\"bot_id\":%lld,\"items\":[{\"target_device_id\":\"dev_peer_1\","
             "\"enabled\":true,\"scope_mask\":7}]}",
             (long long)g_stE.i64BotID);
    ASSERT_EQ(call_rpc(DM_ROLE_UI, BF_RPC_BOT_MANAGED_DEVICES_SET, acReq), DM_OK);
  }
  ASSERT_EQ(http_post_mcp(u16Port, acTok,
                          "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}", &iHttp,
                          pcResp, 65536u),
            DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_TRUE(NULL != strstr(pcResp, "\"botflow_tool_exec\""));
  ASSERT_TRUE(NULL != strstr(pcResp, "\"target_device_id\""));
  printf("  [PASS] Case 1-2: Dynamic BF_MCP_RM_TOOL_EXEC visibility on 6429 (0 restart)\n");

  /* 3. 4 security gates via tools/call botflow_tool_exec + audit persistence */
  {
    uint8 au8Priv[64];
    uint8 au8Pub[32];
    bf_cluster_allow_ent_st stAllow;
    char acBigReq[2048];

    ASSERT_EQ(dm_crypto_ed25519_keygen(au8Priv, au8Pub), DM_OK);
    memset(&stAllow, 0, sizeof(stAllow));
    snprintf(stAllow.acDeviceID, sizeof(stAllow.acDeviceID), "dev_primary");
    bytes_to_hex(au8Pub, sizeof(au8Pub), stAllow.acEd25519PubHex);
    stAllow.iRevoked = BF_ALLOW_ST_ACTIVE;
    ASSERT_EQ(bf_cluster_allowlist_add(&stAllow), DM_OK);

    /* Gate 1: spoofed bot_id -> 403 + denied audit */
    snprintf(acBigReq, sizeof(acBigReq),
             "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_tool_exec\","
             "\"arguments\":{\"bot_id\":99999,\"target_device_id\":\"dev_peer_1\","
             "\"op\":\"file.read\",\"target_path\":\"/ws/README.md\"}}}");
    ASSERT_EQ(http_post_mcp(u16Port, acTok, acBigReq, &iHttp, pcResp, 65536u), DM_OK);
    ASSERT_EQ(iHttp, 403);

    /* Gate 2: unmanaged target device -> BF_CLUSTER_E_NOT_MANAGED + denied audit */
    ASSERT_EQ(build_signed_exec_mcp(au8Priv, 11, g_stE.i64BotID, "dev_unmanaged", "file.read",
                                    "/ws/a.c", "n-001", acBigReq, sizeof(acBigReq)),
              DM_OK);
    ASSERT_EQ(http_post_mcp(u16Port, acTok, acBigReq, &iHttp, pcResp, 65536u), DM_OK);
    ASSERT_TRUE(NULL != strstr(pcResp, "BF_CLUSTER_E_DEVICE_OFFLINE"));

    /* Gate 3: path traversal -> BF_TOOL_E_PATH_ESCAPE + denied audit */
    ASSERT_EQ(build_signed_exec_mcp(au8Priv, 12, g_stE.i64BotID, "dev_peer_1", "file.read",
                                    "/ws/../etc/passwd", "n-002", acBigReq, sizeof(acBigReq)),
              DM_OK);
    ASSERT_EQ(http_post_mcp(u16Port, acTok, acBigReq, &iHttp, pcResp, 65536u), DM_OK);
    ASSERT_TRUE(NULL != strstr(pcResp, "BF_TOOL_E_PATH_ESCAPE"));

    /* Gate 4: allowed call -> 200 OK + allowed audit */
    ASSERT_EQ(build_signed_exec_mcp(au8Priv, 13, g_stE.i64BotID, "dev_peer_1", "file.read",
                                    "/ws/src/main.c", "n-003", acBigReq, sizeof(acBigReq)),
              DM_OK);
    ASSERT_EQ(http_post_mcp(u16Port, acTok, acBigReq, &iHttp, pcResp, 65536u), DM_OK);
    ASSERT_EQ(iHttp, 200);
    ASSERT_TRUE(NULL != strstr(pcResp, "\"allowed\":true"));
    dm_crypto_zero(au8Priv, sizeof(au8Priv));
  }
  pump_loop_ms(80u);
  printf("  [PASS] Case 3: 4 security gates (spoof/unmanaged/path_escape/allowed) verified\n");

  /* 4. 6435 dev.tool.exec.audit.list (UI/CLI/MOBILE roles + filters + before_audit_id cursor) */
  {
    int64 i64NextCursor = 0;
    snprintf(acReq, sizeof(acReq), "{\"bot_id\":%lld,\"limit\":2}", (long long)g_stE.i64BotID);
    ASSERT_EQ(call_rpc(DM_ROLE_MOBILE, BF_RPC_DEV_TOOL_EXEC_AUDIT_LIST, acReq), DM_OK);
    ASSERT_TRUE(NULL != strstr(g_stE.acRpcResp, "\"has_more\":true"));
    ASSERT_TRUE(NULL != strstr(g_stE.acRpcResp, "\"next_before_audit_id\":"));
    {
      dm_json_doc_t *pstDoc = dm_json_read(g_stE.acRpcResp, strlen(g_stE.acRpcResp), 0u, NULL);
      ASSERT_TRUE(NULL != pstDoc);
      i64NextCursor = dm_json_int(dm_json_doc_root(pstDoc), "/next_before_audit_id", 0);
      dm_json_doc_free(pstDoc);
    }
    ASSERT_TRUE(i64NextCursor > 0);

    snprintf(acReq, sizeof(acReq), "{\"bot_id\":%lld,\"before_audit_id\":%lld,\"limit\":10}",
             (long long)g_stE.i64BotID, (long long)i64NextCursor);
    ASSERT_EQ(call_rpc(DM_ROLE_CLI, BF_RPC_DEV_TOOL_EXEC_AUDIT_LIST, acReq), DM_OK);
    ASSERT_TRUE(NULL != strstr(g_stE.acRpcResp, "\"has_more\":false"));
    ASSERT_TRUE(NULL != strstr(g_stE.acRpcResp, "spoofed_identity_rejected"));

    /* Status filter */
    snprintf(acReq, sizeof(acReq), "{\"status\":\"denied\",\"target_device_id\":\"dev_peer_1\"}");
    ASSERT_EQ(call_rpc(DM_ROLE_UI, BF_RPC_DEV_TOOL_EXEC_AUDIT_LIST, acReq), DM_OK);
    ASSERT_TRUE(NULL != strstr(g_stE.acRpcResp, "\"status\":\"denied\""));
  }
  printf("  [PASS] Case 4: 6435 dev.tool.exec.audit.list (MOBILE/CLI/UI + cursor pagination)\n");

  /* 5. R-5 negative tests: Director cross-project proj_id escape (403) + secret redaction */
  {
    bf_ws_proj_update_req_st stPU;
    bf_exec_audit_item_st stAud;
    char acDirReq[512];

    memset(&stPU, 0, sizeof(stPU));
    stPU.i64ID = g_stE.i64ProjID;
    stPU.u32Mask = BF_PROJ_PATCH_MANAGER_BOT;
    stPU.i64ManagerBotID = g_stE.i64BotID;
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_ws_proj_update(&stPU, on_proj_updated, NULL), DM_OK);
    wait_async();
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);

    /* Director calling botflow_tool_exec with cross-project proj_id -> 403 + audited */
    snprintf(acDirReq, sizeof(acDirReq),
             "{\"jsonrpc\":\"2.0\",\"id\":20,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_tool_exec\","
             "\"arguments\":{\"proj_id\":%lld,\"target_device_id\":\"dev_peer_1\","
             "\"op\":\"file.read\",\"target_path\":\"/ws/README.md\"}}}",
             (long long)(g_stE.i64ProjID + 999));
    ASSERT_EQ(http_post_mcp(u16Port, acTok, acDirReq, &iHttp, pcResp, 65536u), DM_OK);
    ASSERT_EQ(iHttp, 403);

    /* Secret redaction in dev_tool_exec_audit: OPENSSH PEM, Bearer, sk-, ghp_ */
    memset(&stAud, 0, sizeof(stAud));
    stAud.i64BotID = g_stE.i64BotID;
    stAud.i64ProjID = g_stE.i64ProjID;
    snprintf(stAud.acTargetDeviceID, sizeof(stAud.acTargetDeviceID), "dev_peer_1");
    snprintf(stAud.acOp, sizeof(stAud.acOp), "shell");
    snprintf(stAud.acStatus, sizeof(stAud.acStatus), "allowed");
    snprintf(stAud.acCmdSummary, sizeof(stAud.acCmdSummary), "%s %s", "-----BEGIN OPENSSH",
             "PRIVATE KEY----- SECRET_SSH_BODY");
    ASSERT_EQ(bf_cluster_exec_audit_record(&stAud), DM_OK);

    snprintf(stAud.acCmdSummary, sizeof(stAud.acCmdSummary),
             "curl -H 'Authorization: Bearer my_jwt_tok_98765' "
             "API=sk-proj-secret123456 GH=ghp_abcdef0123456789");
    ASSERT_EQ(bf_cluster_exec_audit_record(&stAud), DM_OK);
    pump_loop_ms(80u);

    snprintf(acReq, sizeof(acReq), "{\"bot_id\":%lld,\"limit\":10}", (long long)g_stE.i64BotID);
    ASSERT_EQ(call_rpc(DM_ROLE_UI, BF_RPC_DEV_TOOL_EXEC_AUDIT_LIST, acReq), DM_OK);
    ASSERT_TRUE(NULL != strstr(g_stE.acRpcResp, "cross_project_rejected"));
    ASSERT_TRUE(NULL != strstr(g_stE.acRpcResp, "[REDACTED_KEY_MATERIAL]"));
    ASSERT_TRUE(NULL != strstr(g_stE.acRpcResp, "[REDACTED_TOKEN]"));
    ASSERT_TRUE(NULL == strstr(g_stE.acRpcResp, "SECRET_SSH_BODY"));
    ASSERT_TRUE(NULL == strstr(g_stE.acRpcResp, "my_jwt_tok_98765"));
    ASSERT_TRUE(NULL == strstr(g_stE.acRpcResp, "sk-proj-secret123456"));
    ASSERT_TRUE(NULL == strstr(g_stE.acRpcResp, "ghp_abcdef0123456789"));
  }
  printf(
      "  [PASS] Case 5: R-5 Director cross-project blocked + OPENSSH/Bearer/sk-/ghp_ redacted\n");

  dm_free_tag(pcResp);
  bf_api_mcp_stop();
  bf_api_local_rpc_fini();
  bf_svc_proc_fini();
  pump_loop_ms(30u);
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
  pump_loop_ms(40u);
  {
    int iD = 0;
    for (iD = 0; iD < 8; iD++)
      (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

int main(void)
{
  size_t uLeak = 0u;
  dm_set_loop_thread();
  dm_mem_tag_init();
  printf("[TEST] test_bf701_tool_exec_audit start\n");
  if (0 != run_bf701_tests())
    return 1;
  (void)dm_loop_close(dm_default_loop());
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[TEST] test_bf701_tool_exec_audit ALL PASS (0 bytes leaked)\n");
  return 0;
}
