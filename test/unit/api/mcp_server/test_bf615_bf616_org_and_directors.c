/**
 ******************************************************************************
 * @file    test_bf615_bf616_org_and_directors.c
 * @brief   BF-615 + BF-616 (narrowed) MCP unit tests:
 *          - BF-615: botflow_bot_list emits org_role + parent_bot_id + parent_bot_uid;
 *            botflow_bot_update sets/validates org_role (worker|foreman), attaches
 *            parent_bot_uid, clears parent_bot_uid with "", and echoes both;
 *          - BF-616: botflow_proj_list_directors returns cross-project director
 *            directory with presence_state & is_self_project for Director (200)
 *            and rejects Foreman / Worker with HTTP 403 (-204003); 0 leaks.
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

typedef struct t615_env
{
  int64 i64ProjA;
  int64 i64ProjB;
  int64 i64DirA;
  int64 i64DirB;
  int64 i64ForemanA;
  int64 i64WorkerA;
  char acForemanUid[BF_CHAT_UID_CAP];
  char acDirBUid[BF_CHAT_UID_CAP];
  uint64 u64FakeMonoMs;
  bool_t bDone;
  int iRc;
  int64 i64ID;
  int64 i64MgrID;
  char acUID[BF_CHAT_UID_CAP];
} t615_env_st;

static t615_env_st g_stE;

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

static void wait_done(dm_io t615_env_st *pstE)
{
  uint32 u32I = 0u;
  for (u32I = 0u; (DM_FALSE == pstE->bDone) && (u32I < 100u); u32I++)
    run_loop_ms(10u);
}

static void on_proj_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstP,
                            dm_io void *pvU)
{
  t615_env_st *pstE = (t615_env_st *)pvU;
  pstE->iRc = iRc;
  pstE->i64ID = (NULL != pstP) ? pstP->i64ID : 0;
  pstE->i64MgrID = (NULL != pstP) ? pstP->i64ManagerBotID : 0;
  pstE->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstO,
                           dm_io void *pvU)
{
  t615_env_st *pstE = (t615_env_st *)pvU;
  pstE->iRc = iRc;
  pstE->i64ID = (NULL != pstO) ? pstO->i64BotID : 0;
  pstE->acUID[0] = '\0';
  if (NULL != pstO)
    bf_str_copy(pstE->acUID, sizeof(pstE->acUID), pstO->acBotUID);
  pstE->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_proj_upd(dm_in int iRc, dm_in const bf_proj_st *pstP, dm_io void *pvU)
{
  t615_env_st *pstE = (t615_env_st *)pvU;
  (void)pstP;
  pstE->iRc = iRc;
  pstE->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static bool_t hook_is_manager(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvU)
{
  t615_env_st *pstE = (t615_env_st *)pvU;
  return (((i64ProjID == pstE->i64ProjA) && (i64BotID == pstE->i64DirA)) ||
          ((i64ProjID == pstE->i64ProjB) && (i64BotID == pstE->i64DirB)))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t hook_is_foreman(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvU)
{
  t615_env_st *pstE = (t615_env_st *)pvU;
  return ((i64ProjID == pstE->i64ProjA) && (i64BotID == pstE->i64ForemanA)) ? DM_TRUE : DM_FALSE;
}

static uint64 hook_mono_ms(dm_io void *pvU)
{
  return ((t615_env_st *)pvU)->u64FakeMonoMs;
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
  char acTokDirA[128];
  char acTokForemanA[128];
  char acTokWorkerA[128];
  char acReq[1024];
  char acResp[65536];
  uint16 u16Port = 0u;
  int iStatus = 0;
  int iTry = 0;
  int iRc = DM_OK;
  size_t uLeak = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  memset(&g_stE, 0, sizeof(g_stE));
  g_stE.u64FakeMonoMs = 300000ull;

  (void)snprintf(acDir, sizeof(acDir), "/tmp/bf615_616_%llu", (unsigned long long)dm_hrtime());
  (void)snprintf(acDb, sizeof(acDb), "%s/t.db", acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);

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

  /* Create 2 projects + bots */
  {
    bf_ws_proj_create_req_st stPR;
    bf_chat_bot_create_in_st stBR;
    bf_ws_proj_update_req_st stPU;

    memset(&stPR, 0, sizeof(stPR));
    stPR.pcName = "AlphaProj";
    stPR.pcWorkDir = acDir;
    g_stE.bDone = DM_FALSE;
    ASSERT_EQ(bf_ws_proj_create(&stPR, on_proj_created, &g_stE), DM_OK);
    wait_done(&g_stE);
    ASSERT_EQ(g_stE.iRc, DM_OK);
    g_stE.i64ProjA = g_stE.i64ID;
    g_stE.i64DirA = g_stE.i64MgrID;

    stPR.pcName = "BetaProj";
    g_stE.bDone = DM_FALSE;
    ASSERT_EQ(bf_ws_proj_create(&stPR, on_proj_created, &g_stE), DM_OK);
    wait_done(&g_stE);
    ASSERT_EQ(g_stE.iRc, DM_OK);
    g_stE.i64ProjB = g_stE.i64ID;
    g_stE.i64DirB = g_stE.i64MgrID;

    memset(&stBR, 0, sizeof(stBR));
    stBR.i64ProjID = g_stE.i64ProjA;
    stBR.pcVendor = "agy";
    stBR.pcExecDeviceID = "dev_mac";
    if (g_stE.i64DirA <= 0)
    {
      stBR.pcName = "DirAlpha";
      stBR.pcRole = "Director";
      g_stE.bDone = DM_FALSE;
      ASSERT_EQ(bf_chat_bot_create(&stBR, on_bot_created, &g_stE), DM_OK);
      wait_done(&g_stE);
      ASSERT_EQ(g_stE.iRc, DM_OK);
      g_stE.i64DirA = g_stE.i64ID;
      memset(&stPU, 0, sizeof(stPU));
      stPU.i64ID = g_stE.i64ProjA;
      stPU.u32Mask = BF_PROJ_PATCH_MANAGER_BOT;
      stPU.i64ManagerBotID = g_stE.i64DirA;
      g_stE.bDone = DM_FALSE;
      ASSERT_EQ(bf_ws_proj_update(&stPU, on_proj_upd, &g_stE), DM_OK);
      wait_done(&g_stE);
      ASSERT_EQ(g_stE.iRc, DM_OK);
    }

    stBR.i64ProjID = g_stE.i64ProjB;
    if (g_stE.i64DirB <= 0)
    {
      stBR.pcName = "DirBeta";
      stBR.pcRole = "Director";
      g_stE.bDone = DM_FALSE;
      ASSERT_EQ(bf_chat_bot_create(&stBR, on_bot_created, &g_stE), DM_OK);
      wait_done(&g_stE);
      ASSERT_EQ(g_stE.iRc, DM_OK);
      g_stE.i64DirB = g_stE.i64ID;
      bf_str_copy(g_stE.acDirBUid, sizeof(g_stE.acDirBUid), g_stE.acUID);
      memset(&stPU, 0, sizeof(stPU));
      stPU.i64ID = g_stE.i64ProjB;
      stPU.u32Mask = BF_PROJ_PATCH_MANAGER_BOT;
      stPU.i64ManagerBotID = g_stE.i64DirB;
      g_stE.bDone = DM_FALSE;
      ASSERT_EQ(bf_ws_proj_update(&stPU, on_proj_upd, &g_stE), DM_OK);
      wait_done(&g_stE);
      ASSERT_EQ(g_stE.iRc, DM_OK);
    }

    stBR.i64ProjID = g_stE.i64ProjA;
    stBR.pcName = "ForemanAlpha";
    stBR.pcRole = "Foreman";
    g_stE.bDone = DM_FALSE;
    ASSERT_EQ(bf_chat_bot_create(&stBR, on_bot_created, &g_stE), DM_OK);
    wait_done(&g_stE);
    ASSERT_EQ(g_stE.iRc, DM_OK);
    g_stE.i64ForemanA = g_stE.i64ID;
    bf_str_copy(g_stE.acForemanUid, sizeof(g_stE.acForemanUid), g_stE.acUID);

    stBR.pcName = "WorkerAlpha";
    stBR.pcRole = "Coder";
    g_stE.bDone = DM_FALSE;
    ASSERT_EQ(bf_chat_bot_create(&stBR, on_bot_created, &g_stE), DM_OK);
    wait_done(&g_stE);
    ASSERT_EQ(g_stE.iRc, DM_OK);
    g_stE.i64WorkerA = g_stE.i64ID;
  }

  /* Set DirB presence to THINKING (via valid IDLE -> STARTING -> THINKING transition) */
  {
    bf_push_presence_set_st stPSet;
    memset(&stPSet, 0, sizeof(stPSet));
    stPSet.i64BotID = g_stE.i64DirB;
    stPSet.i64ActiveTurnID = 101;
    stPSet.eState = BF_BOT_ST_STARTING;
    ASSERT_EQ(push_presence_set(&stPSet), DM_OK);
    stPSet.eState = BF_BOT_ST_THINKING;
    ASSERT_EQ(push_presence_set(&stPSet), DM_OK);
  }

  ASSERT_EQ(gate_token_issue(g_stE.i64ProjA, g_stE.i64DirA, acTokDirA, sizeof(acTokDirA)), DM_OK);
  ASSERT_EQ(
      gate_token_issue(g_stE.i64ProjA, g_stE.i64ForemanA, acTokForemanA, sizeof(acTokForemanA)),
      DM_OK);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjA, g_stE.i64WorkerA, acTokWorkerA, sizeof(acTokWorkerA)),
            DM_OK);

  for (iTry = 0; iTry < 16; iTry++)
  {
    u16Port = (uint16)(29000u + (uint16)((dm_hrtime() + (uint64)iTry * 43ull) % 12000ull));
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

  /* ================= BF-615: org_role + parent_bot_uid set / list / clear ================= */
  /* 1. Invalid org_role rejected with 400 */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_bot_update\","
                 "\"arguments\":{\"bot_id\":%lld,\"org_role\":\"director\"}}}",
                 (long long)g_stE.i64ForemanA);
  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, acTokDirA, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 400);

  /* 2. Promote ForemanAlpha to org_role="foreman" & echo */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_bot_update\","
                 "\"arguments\":{\"bot_id\":%lld,\"org_role\":\"foreman\"}}}",
                 (long long)g_stE.i64ForemanA);
  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, acTokDirA, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"org_role\\\":\\\"foreman\\\""));

  /* 3. Attach WorkerAlpha to ForemanAlpha via parent_bot_uid & echo */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_bot_update\","
                 "\"arguments\":{\"bot_id\":%lld,\"parent_bot_uid\":\"%s\"}}}",
                 (long long)g_stE.i64WorkerA, g_stE.acForemanUid);
  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, acTokDirA, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, g_stE.acForemanUid));

  /* 4. botflow_bot_list emits org_role + parent_bot_id + parent_bot_uid */
  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, acTokDirA,
                          "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_bot_list\",\"arguments\":{}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"org_role\\\":\\\"foreman\\\""));
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"parent_bot_id\\\":"));
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"parent_bot_uid\\\":"));
  ASSERT_TRUE(NULL != strstr(acResp, g_stE.acForemanUid));

  /* 5. Clear parent_bot_uid with "" & confirm echo + list cleared */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_bot_update\","
                 "\"arguments\":{\"bot_id\":%lld,\"parent_bot_uid\":\"\"}}}",
                 (long long)g_stE.i64WorkerA);
  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, acTokDirA, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"parent_bot_uid\\\":\\\"\\\""));

  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, acTokDirA,
                          "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_bot_list\",\"arguments\":{}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL == strstr(acResp, "\\\"parent_bot_uid\\\":\\\"bot_"));
  printf("  [PASS] BF-615: botflow_bot_update/list org_role & parent_bot_uid set/clear/echo\n");

  /* ================= BF-616: botflow_proj_list_directors (200 vs 403) ================= */
  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, acTokWorkerA,
                          "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_proj_list_directors\","
                          "\"arguments\":{}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_TRUE(NULL != strstr(acResp, "-204003"));

  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, acTokForemanA,
                          "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_proj_list_directors\","
                          "\"arguments\":{}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_TRUE(NULL != strstr(acResp, "-204003"));

  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, acTokDirA,
                          "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_proj_list_directors\","
                          "\"arguments\":{}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"directors\\\":["));
  ASSERT_TRUE(NULL != strstr(acResp, "AlphaProj"));
  ASSERT_TRUE(NULL != strstr(acResp, "BetaProj"));
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"is_self_project\\\":true"));
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"is_self_project\\\":false"));
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"director_bot_id\\\":"));
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"director_bot_uid\\\":"));
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"exec_device_id\\\":"));
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"presence_state\\\":\\\"THINKING\\\""));
  printf("  [PASS] BF-616: botflow_proj_list_directors Director=200 vs Foreman/Worker=403\n");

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
  printf("[PASS] test_bf615_bf616_org_and_directors (0 bytes leaked)\n");
  return 0;
}
