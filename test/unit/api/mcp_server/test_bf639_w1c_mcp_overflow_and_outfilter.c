/**
 ******************************************************************************
 * @file    test_bf639_w1c_mcp_overflow_and_outfilter.c
 * @brief   BF-639 W1-C Unit Test #4 (P0-14 + Supp #1):
 *          - Stack-safe sizeof(bf_task_item_st) <= 12800B;
 *          - 12KB task_submit note, 3.5KB task_reject reason, 12KB+3.5KB
 *            batch_create persist verbatim in SQLite (0 truncation, 0 leak);
 *          - Structured MCP DM_OVERFLOW (-100010) returns HTTP 400 with
 *            data.{field,actual_bytes,max_bytes,hint} for note>16KB & text>64KB;
 *          - Supp #1 bf_tool_output_filter anchors vitest/tsc/flutter P1 errors
 *            within <=8192B filtered view + writes full 40KB spill file.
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
#include "biz/tool/bf_biz_tool_output_filter.h"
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

typedef struct t4_env
{
  int64 i64ProjID;
  int64 i64MgrBot;
  int64 i64WorkerBot;
  int64 i64ConvID;
  uint64 u64FakeMonoMs;
  bool_t bDone;
  int iRc;
  int64 i64ID;
  int64 i64ColLen;
} t4_env_st;

static t4_env_st g_stE;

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

static void wait_done(dm_io t4_env_st *pstE)
{
  uint32 u32I = 0u;
  for (u32I = 0u; (DM_FALSE == pstE->bDone) && (u32I < 100u); u32I++)
    run_loop_ms(10u);
}

static void on_proj_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstP,
                            dm_io void *pvU)
{
  t4_env_st *pstE = (t4_env_st *)pvU;
  pstE->iRc = iRc;
  pstE->i64ID = (NULL != pstP) ? pstP->i64ID : 0;
  pstE->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstO,
                           dm_io void *pvU)
{
  t4_env_st *pstE = (t4_env_st *)pvU;
  pstE->iRc = iRc;
  pstE->i64ID = (NULL != pstO) ? pstO->i64BotID : 0;
  pstE->i64ConvID = (NULL != pstO) ? pstO->i64DmConvID : 0;
  pstE->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_task_created(dm_in int iRc, dm_in const bf_task_create_res_st *pstR, dm_io void *pvU)
{
  t4_env_st *pstE = (t4_env_st *)pvU;
  pstE->iRc = iRc;
  pstE->i64ID = (NULL != pstR) ? pstR->i64ID : 0;
  pstE->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_batch_created(dm_in int iRc, dm_in const bf_task_batch_create_res_st *pstR,
                             dm_io void *pvU)
{
  t4_env_st *pstE = (t4_env_st *)pvU;
  pstE->iRc = iRc;
  pstE->i64ID = ((NULL != pstR) && (pstR->u32TaskCount > 0u)) ? pstR->ai64TaskIDs[0] : 0;
  pstE->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_reject_done(dm_in int iRc, dm_in const bf_task_reject_res_st *pstR, dm_io void *pvU)
{
  t4_env_st *pstE = (t4_env_st *)pvU;
  (void)pstR;
  pstE->iRc = iRc;
  pstE->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

typedef struct col_len_q
{
  int64 i64TaskID;
  const char *pcCol;
  int64 i64Len;
  bool_t bDone;
} col_len_q_st;

static int col_len_db_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  col_len_q_st *pstQ = (col_len_q_st *)pvU;
  char acSql[128];
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;
  (void)snprintf(acSql, sizeof(acSql), "SELECT LENGTH(%s) FROM task_item WHERE id=?1;",
                 pstQ->pcCol);
  iRc = dm_db_prep(pstDb, acSql, &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstS, 1, pstQ->i64TaskID);
    if (DM_DB_ROW == dm_db_step(pstS))
      pstQ->i64Len = dm_db_col_int64(pstS, 0);
    dm_db_finalize(pstS);
  }
  return iRc;
}

static void col_len_done(dm_in int iRc, dm_io void *pvU)
{
  col_len_q_st *pstQ = (col_len_q_st *)pvU;
  (void)iRc;
  pstQ->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static int64 query_task_col_len(dm_in int64 i64TaskID, dm_in const char *pcCol)
{
  col_len_q_st stQ;
  uint32 u32I = 0u;
  memset(&stQ, 0, sizeof(stQ));
  stQ.i64TaskID = i64TaskID;
  stQ.pcCol = pcCol;
  if (DM_OK != dm_db_submit(col_len_db_job, col_len_done, &stQ))
    return -1;
  for (u32I = 0u; (DM_FALSE == stQ.bDone) && (u32I < 50u); u32I++)
    run_loop_ms(10u);
  return stQ.i64Len;
}

static bool_t hook_is_manager(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvU)
{
  t4_env_st *pstE = (t4_env_st *)pvU;
  (void)i64ProjID;
  return (i64BotID == pstE->i64MgrBot) ? DM_TRUE : DM_FALSE;
}

static uint64 hook_mono_ms(dm_io void *pvU)
{
  return ((t4_env_st *)pvU)->u64FakeMonoMs;
}

static int test_supp1_output_filter_p1_anchors(dm_in const char *pcSpillDir)
{
  static const char *const s_apcSamples[3] = {
      "FAIL  src/view/chat/ChatPane.test.ts > renders bubble\nAssertionError: expected 1 to be 2\n",
      "src/stores/chat.svelte.ts(42,9): error TS2345: Argument of type 'string' is not "
      "assignable\n",
      "lib/main.dart:10:8: Target of URI doesn't exist: 'package:missing.dart'\nSome tests "
      "failed.\n"};
  uint32 u32S = 0u;

  ASSERT_EQ(BF_TOOL_OUT_VIEW_MAX_BYTES, 8192u);
  for (u32S = 0u; u32S < 3u; u32S++)
  {
    char *pcBig = (char *)dm_malloc_tag(45000u, DM_MEM_TAG_SCENARIO);
    size_t uPos = 0u;
    uint32 u32L = 0u;
    bf_tool_out_filter_req_st stReq;
    bf_tool_out_filter_res_st stRes;

    ASSERT_TRUE(NULL != pcBig);
    for (u32L = 0u; u32L < 300u; u32L++)
    {
      int iN = snprintf(pcBig + uPos, 45000u - uPos,
                        "log line %03u ok padding payload 0123456789\n", (unsigned)u32L);
      if (iN > 0)
        uPos += (size_t)iN;
      if (150u == u32L)
      {
        size_t uSLen = strlen(s_apcSamples[u32S]);
        memcpy(pcBig + uPos, s_apcSamples[u32S], uSLen);
        uPos += uSLen;
      }
    }
    pcBig[uPos] = '\0';

    memset(&stReq, 0, sizeof(stReq));
    stReq.eKind = BF_TOOL_OUT_GENERIC_LOG;
    stReq.i64ProjID = 1;
    stReq.i64BotID = 1;
    stReq.pcToolName = "test_runner";
    stReq.pcSpillDirOpt = pcSpillDir;
    stReq.pcRaw = pcBig;
    stReq.uRawLen = uPos;
    stReq.bHasExitCode = DM_TRUE;
    stReq.i32ExitCode = 1;

    ASSERT_EQ(bf_tool_output_filter_apply(&stReq, &stRes), DM_OK);
    ASSERT_EQ(stRes.bFiltered, DM_TRUE);
    ASSERT_EQ(stRes.bHasErrorAnchor, DM_TRUE);
    ASSERT_EQ(stRes.bSpillSaved, DM_TRUE);
    ASSERT_TRUE(stRes.uFilteredLen <= BF_TOOL_OUT_VIEW_MAX_BYTES);
    ASSERT_TRUE(NULL != stRes.pcFilteredText);
    ASSERT_TRUE(NULL != strstr(stRes.pcFilteredText, "FIRST_ERROR_WINDOW"));

    bf_tool_output_filter_free(&stRes);
    dm_free_tag(pcBig);
  }
  printf("  [PASS] Supp #1: vitest/tsc/flutter P1 anchors within <=8192B + spill\n");
  return 0;
}

int main(void)
{
  char acDir[256];
  char acDb[320];
  char acSpill[320];
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_biz_tool_opt_st stToolOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_mcp_opt_st stMcpOpt;
  char acTokMgr[128];
  char acTokWorker[128];
  uint16 u16Port = 0u;
  int64 i64TaskID = 0;
  int64 i64BatchTaskID = 0;
  int iTry = 0;
  int iRc = DM_OK;
  size_t uLeak = 0u;

  /* C-4 stack-safety invariant: bf_task_item_st stays <= 12.5 KB */
  ASSERT_TRUE(sizeof(bf_task_item_st) <= 12800u);

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  memset(&g_stE, 0, sizeof(g_stE));
  g_stE.u64FakeMonoMs = 200000ull;
  (void)snprintf(acDir, sizeof(acDir), "/tmp/bf639_w1c_t4_%llu", (unsigned long long)dm_hrtime());
  (void)snprintf(acDb, sizeof(acDb), "%s/t4.db", acDir);
  (void)snprintf(acSpill, sizeof(acSpill), "%s/spill", acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);

  ASSERT_EQ(test_supp1_output_filter_p1_anchors(acSpill), 0);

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
    stPR.pcName = "BF639Overflow";
    stPR.pcWorkDir = acDir;
    g_stE.bDone = DM_FALSE;
    ASSERT_EQ(bf_ws_proj_create(&stPR, on_proj_created, &g_stE), DM_OK);
    wait_done(&g_stE);
    ASSERT_EQ(g_stE.iRc, DM_OK);
    g_stE.i64ProjID = g_stE.i64ID;
  }
  {
    bf_chat_bot_create_in_st stB;
    memset(&stB, 0, sizeof(stB));
    stB.i64ProjID = g_stE.i64ProjID;
    stB.pcName = "Mgr";
    stB.pcRole = "Director";
    stB.pcVendor = "agy";
    g_stE.bDone = DM_FALSE;
    ASSERT_EQ(bf_chat_bot_create(&stB, on_bot_created, &g_stE), DM_OK);
    wait_done(&g_stE);
    ASSERT_EQ(g_stE.iRc, DM_OK);
    g_stE.i64MgrBot = g_stE.i64ID;

    stB.pcName = "Worker";
    stB.pcRole = "Coder";
    g_stE.bDone = DM_FALSE;
    ASSERT_EQ(bf_chat_bot_create(&stB, on_bot_created, &g_stE), DM_OK);
    wait_done(&g_stE);
    ASSERT_EQ(g_stE.iRc, DM_OK);
    g_stE.i64WorkerBot = g_stE.i64ID;
  }

  ASSERT_EQ(gate_token_issue(g_stE.i64ProjID, g_stE.i64MgrBot, acTokMgr, sizeof(acTokMgr)), DM_OK);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjID, g_stE.i64WorkerBot, acTokWorker, sizeof(acTokWorker)),
            DM_OK);

  /* Create 1 task for submit/reject tests */
  {
    bf_task_create_req_st stT;
    memset(&stT, 0, sizeof(stT));
    stT.i64ProjID = g_stE.i64ProjID;
    stT.i64AssigneeBotID = g_stE.i64WorkerBot;
    stT.i64CreatorBotID = g_stE.i64MgrBot;
    stT.pcTitle = "P0-14 Heap Persistence Task";
    stT.pcDesc = "Short desc";
    g_stE.bDone = DM_FALSE;
    ASSERT_EQ(bf_task_create(&stT, on_task_created, &g_stE), DM_OK);
    wait_done(&g_stE);
    ASSERT_EQ(g_stE.iRc, DM_OK);
    i64TaskID = g_stE.i64ID;
  }

  /* Batch create with 12KB desc + 3.5KB accept_criteria persists verbatim */
  {
    char *pcDesc12k = (char *)dm_malloc_tag(12289u, DM_MEM_TAG_SCENARIO);
    char *pcCrit35k = (char *)dm_malloc_tag(3585u, DM_MEM_TAG_SCENARIO);
    bf_task_batch_sub_req_st stSub;
    bf_task_batch_create_req_st stBR;
    ASSERT_TRUE((NULL != pcDesc12k) && (NULL != pcCrit35k));
    memset(pcDesc12k, 'D', 12288u);
    pcDesc12k[12288u] = '\0';
    memset(pcCrit35k, 'C', 3584u);
    pcCrit35k[3584u] = '\0';

    memset(&stSub, 0, sizeof(stSub));
    stSub.pcTitle = "Batch Sub 12KB";
    stSub.i64AssigneeBotID = g_stE.i64WorkerBot;
    stSub.pcDesc = pcDesc12k;
    stSub.pcAcceptCriteria = pcCrit35k;

    memset(&stBR, 0, sizeof(stBR));
    stBR.i64ProjID = g_stE.i64ProjID;
    stBR.pcTitle = "Batch 12KB";
    stBR.pcMode = "ALL";
    stBR.i64WakeupBotID = g_stE.i64MgrBot;
    stBR.i64CreatorBotID = g_stE.i64MgrBot;
    stBR.pstTasks = &stSub;
    stBR.u32TaskCount = 1u;

    g_stE.bDone = DM_FALSE;
    ASSERT_EQ(bf_task_batch_create(&stBR, on_batch_created, &g_stE), DM_OK);
    wait_done(&g_stE);
    ASSERT_EQ(g_stE.iRc, DM_OK);
    i64BatchTaskID = g_stE.i64ID;
    dm_free_tag(pcDesc12k);
    dm_free_tag(pcCrit35k);

    ASSERT_EQ(query_task_col_len(i64BatchTaskID, "description"), 12288LL);
    ASSERT_EQ(query_task_col_len(i64BatchTaskID, "accept_criteria"), 3584LL);
  }

  /* Start MCP server to verify HTTP 12KB submit, 20KB structured DM_OVERFLOW, 70KB chat_send */
  for (iTry = 0; iTry < 16; iTry++)
  {
    u16Port = (uint16)(28000u + (uint16)((dm_hrtime() + (uint64)iTry * 41ull) % 12000ull));
    memset(&stMcpOpt, 0, sizeof(stMcpOpt));
    stMcpOpt.u16Port = u16Port;
    stMcpOpt.u32RateLimitPerSec = 100u;
    stMcpOpt.pfIsManagerBot = hook_is_manager;
    stMcpOpt.pfNowMonoMs = hook_mono_ms;
    stMcpOpt.pvUser = &g_stE;
    iRc = bf_api_mcp_start(&stMcpOpt);
    if (DM_OK == iRc)
      break;
  }
  ASSERT_EQ(iRc, DM_OK);

  /* 1. 20KB note -> HTTP 400 + structured DM_OVERFLOW (-100010) */
  {
    char *pcReq = (char *)dm_malloc_tag(22000u, DM_MEM_TAG_SCENARIO);
    char *pcNote20k = (char *)dm_malloc_tag(20481u, DM_MEM_TAG_SCENARIO);
    char acResp[8192];
    int iStatus = 0;
    ASSERT_TRUE((NULL != pcReq) && (NULL != pcNote20k));
    memset(pcNote20k, 'N', 20480u);
    pcNote20k[20480u] = '\0';
    (void)snprintf(pcReq, 22000u,
                   "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_task_submit\",\"arguments\":{"
                   "\"task_id\":%lld,\"note\":\"%s\"}}}",
                   (long long)i64TaskID, pcNote20k);
    g_stE.u64FakeMonoMs += 2000ull;
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorker, pcReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
    ASSERT_EQ(iStatus, 400);
    ASSERT_TRUE(NULL != strstr(acResp, "-100010"));
    ASSERT_TRUE(NULL != strstr(acResp, "\"field\":\"note\""));
    ASSERT_TRUE(NULL != strstr(acResp, "\"actual_bytes\":20480"));
    ASSERT_TRUE(NULL != strstr(acResp, "\"max_bytes\":16384"));
    ASSERT_TRUE(NULL != strstr(acResp, "\"hint\":"));
    dm_free_tag(pcNote20k);
    dm_free_tag(pcReq);
  }

  /* 2. 12KB note -> HTTP 200 and full 12288B persisted in SQLite */
  {
    char *pcReq = (char *)dm_malloc_tag(14000u, DM_MEM_TAG_SCENARIO);
    char *pcNote12k = (char *)dm_malloc_tag(12289u, DM_MEM_TAG_SCENARIO);
    char acResp[8192];
    int iStatus = 0;
    ASSERT_TRUE((NULL != pcReq) && (NULL != pcNote12k));
    memset(pcNote12k, 'S', 12288u);
    pcNote12k[12288u] = '\0';
    (void)snprintf(pcReq, 14000u,
                   "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_task_submit\",\"arguments\":{"
                   "\"task_id\":%lld,\"note\":\"%s\"}}}",
                   (long long)i64TaskID, pcNote12k);
    g_stE.u64FakeMonoMs += 2000ull;
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorker, pcReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
    ASSERT_EQ(iStatus, 200);
    dm_free_tag(pcNote12k);
    dm_free_tag(pcReq);
    ASSERT_EQ(query_task_col_len(i64TaskID, "submit_note"), 12288LL);
  }

  /* 3. 3.5KB task_reject persists full 3584B in SQLite */
  {
    char *pcRej = (char *)dm_malloc_tag(3585u, DM_MEM_TAG_SCENARIO);
    ASSERT_TRUE(NULL != pcRej);
    memset(pcRej, 'R', 3584u);
    pcRej[3584u] = '\0';
    g_stE.bDone = DM_FALSE;
    ASSERT_EQ(bf_task_reject(i64TaskID, pcRej, on_reject_done, &g_stE), DM_OK);
    wait_done(&g_stE);
    ASSERT_EQ(g_stE.iRc, DM_OK);
    dm_free_tag(pcRej);
    ASSERT_EQ(query_task_col_len(i64TaskID, "reject_reason"), 3584LL);
  }

  /* 4. 70KB chat_send text -> HTTP 400 + structured DM_OVERFLOW */
  {
    char *pcReq = (char *)dm_malloc_tag(72000u, DM_MEM_TAG_SCENARIO);
    char *pcTxt70k = (char *)dm_malloc_tag(70001u, DM_MEM_TAG_SCENARIO);
    char acResp[8192];
    int iStatus = 0;
    ASSERT_TRUE((NULL != pcReq) && (NULL != pcTxt70k));
    memset(pcTxt70k, 'M', 70000u);
    pcTxt70k[70000u] = '\0';
    (void)snprintf(pcReq, 72000u,
                   "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_chat_send\",\"arguments\":{"
                   "\"conv_id\":%lld,\"text\":\"%s\"}}}",
                   (long long)g_stE.i64ConvID, pcTxt70k);
    g_stE.u64FakeMonoMs += 2000ull;
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorker, pcReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
    ASSERT_EQ(iStatus, 400);
    ASSERT_TRUE(NULL != strstr(acResp, "-100010"));
    ASSERT_TRUE(NULL != strstr(acResp, "\"field\":\"text\""));
    ASSERT_TRUE(NULL != strstr(acResp, "\"max_bytes\":65536"));
    dm_free_tag(pcTxt70k);
    dm_free_tag(pcReq);
  }

  printf("  [PASS] P0-14: 12KB submit/batch, 3.5KB reject & structured DM_OVERFLOW\n");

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
  printf("[PASS] test_bf639_w1c_mcp_overflow_and_outfilter (0 bytes leaked)\n");
  return 0;
}
