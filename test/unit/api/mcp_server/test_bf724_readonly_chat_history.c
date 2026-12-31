/**
 ******************************************************************************
 * @file    test_bf724_readonly_chat_history.c
 * @brief   BF-724 Comprehensive T1 Unit & Integration Suite (11 deterministic cases):
 *          1) Universal tools/list visibility across Worker/Foreman/Director/QA/Ephemeral (44u);
 *          2) Cross-project & cross-role discovery
 * (project_id/bot_id/conv_id/session_id/kind/query); 3) Migration-9 chat_session_ref (NO conv_id
 * col): 200 single / 409 ambiguous (+ >20 total_candidates before 20-cap!) / 404 absent or
 * remote-only / 400 mismatch; 4) Backward/Forward/Cursor/Tail pagination & 74/75 WITHDRAWN
 * filtering; 5) UTF-8 codepoint-boundary byte budget, first-row overflow clamp, forward/backward
 * cursor; 6) Unconditional secret & PEM redaction + attachment host path stripping; 7) Strict zero
 * side effects (last_read_seq, chat_unread_pending, chat_msg, wakes); 8) Write redline 403
 * preserved for Worker/Foreman cross-project send (Director allowed); 9) botflow_chat_list_convs
 * same-project isolation regression guard; 10) Error handling & bounds (400/404/malformed
 * cursor/limit clamp); 11) bot_id-only 200 vs 409 ambiguous_bot_conv disambiguation.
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

#include "api/mcp_server/bf_api_mcp.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_history_ro.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_dfx_log.h"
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

typedef struct bf724_env
{
  int64 i64ProjA;
  int64 i64ProjB;
  int64 i64DirA;
  int64 i64ForemanA;
  int64 i64WorkerA;
  int64 i64QaA;
  int64 i64EphA;
  int64 i64DirB;
  int64 i64WorkerB;
  int64 i64SingleBotB;
  uint64 u64FakeMonoMs;
  uint32 u32WakeCalls;
  bool_t bAsyncDone;
  int iAsyncRc;
  int64 i64AsyncID;
} bf724_env_st;

static bf724_env_st g_stE;

typedef struct http_cli_ctx
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  dm_timer_st stTimer;
  char *pcReq;
  size_t uReqLen;
  char acResp[131072];
  size_t uRespLen;
  int iHttpStatus;
  char acBody[120000];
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
    pstC->iErr = DM_FAILD;
    cli_finish(pstC);
  }
}

static void cli_on_connect(dm_io dm_connect_st *pstReq, dm_in int iStatus)
{
  http_cli_ctx_st *pstC = container_of(pstReq, http_cli_ctx_st, stConn);
  dm_buf_st stB;
  if (0 != iStatus)
  {
    pstC->iErr = DM_FAILD;
    cli_finish(pstC);
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, cli_on_alloc, cli_on_read);
  stB.base = pstC->pcReq;
  stB.len = (unsigned int)pstC->uReqLen;
  (void)dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stB, 1u, cli_on_write);
}

static int http_post_mcp(dm_in uint16 u16Port, dm_in const char *pcTok, dm_in const char *pcBody,
                         dm_out int *piStatusOut, dm_out char *pcRespOut, dm_in size_t uRespCap)
{
  http_cli_ctx_st *pstC = (http_cli_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_MEM_TAG_HTTP);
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
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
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

static void wait_async(dm_io bf724_env_st *pstE)
{
  int iG = 0;
  while ((DM_FALSE == pstE->bAsyncDone) && (iG < 200))
  {
    run_loop_ms(10u);
    iG++;
  }
}

static void on_proj_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstP,
                            dm_io void *pvU)
{
  bf724_env_st *pstE = (bf724_env_st *)pvU;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = (NULL != pstP) ? pstP->i64ID : 0;
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_role_id(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid, dm_io void *pvU)
{
  bf724_env_st *pstE = (bf724_env_st *)pvU;
  (void)pcUid;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = i64ID;
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                           dm_io void *pvU)
{
  bf724_env_st *pstE = (bf724_env_st *)pvU;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = (NULL != pstOut) ? pstOut->i64BotID : 0;
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_worker_spawned(dm_in int iRc, dm_in const bf_chat_worker_spawn_out_st *pstOut,
                              dm_io void *pvU)
{
  bf724_env_st *pstE = (bf724_env_st *)pvU;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = (NULL != pstOut) ? pstOut->stBot.i64ID : 0;
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

typedef struct sql_exec_job
{
  const char *pcSql;
  int64 i64Out;
  bool_t bQueryI64;
  bool_t bDone;
  int iRc;
} sql_exec_job_st;

static int sql_exec_db(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_exec_job_st *pstJ = (sql_exec_job_st *)pvU;
  if (DM_TRUE == pstJ->bQueryI64)
  {
    dm_stmt_st *pstS = NULL;
    int iRc = dm_db_prep(pstDb, pstJ->pcSql, &pstS);
    if (DM_OK != iRc)
      return iRc;
    if (DM_DB_ROW == dm_db_step(pstS))
      pstJ->i64Out = dm_db_col_int64(pstS, 0);
    dm_db_finalize(pstS);
    return DM_OK;
  }
  return dm_db_exec(pstDb, pstJ->pcSql);
}

static void sql_exec_done(dm_in int iRc, dm_io void *pvU)
{
  sql_exec_job_st *pstJ = (sql_exec_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static int run_db_sql(dm_in const char *pcSql)
{
  sql_exec_job_st stJ;
  int iG = 0;
  memset(&stJ, 0, sizeof(stJ));
  stJ.pcSql = pcSql;
  if (DM_OK != dm_db_submit(sql_exec_db, sql_exec_done, &stJ))
    return DM_FAILD;
  while ((DM_FALSE == stJ.bDone) && (iG < 100))
  {
    run_loop_ms(10u);
    iG++;
  }
  return stJ.iRc;
}

static int64 query_db_i64(dm_in const char *pcSql)
{
  sql_exec_job_st stJ;
  int iG = 0;
  memset(&stJ, 0, sizeof(stJ));
  stJ.pcSql = pcSql;
  stJ.bQueryI64 = DM_TRUE;
  if (DM_OK != dm_db_submit(sql_exec_db, sql_exec_done, &stJ))
    return -1;
  while ((DM_FALSE == stJ.bDone) && (iG < 100))
  {
    run_loop_ms(10u);
    iG++;
  }
  return (DM_OK == stJ.iRc) ? stJ.i64Out : -1;
}

static bool_t hook_is_manager(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvU)
{
  bf724_env_st *pstE = (bf724_env_st *)pvU;
  if ((i64ProjID == pstE->i64ProjA) && (i64BotID == pstE->i64DirA))
    return DM_TRUE;
  if ((i64ProjID == pstE->i64ProjB) && (i64BotID == pstE->i64DirB))
    return DM_TRUE;
  return DM_FALSE;
}

static bool_t hook_is_foreman(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvU)
{
  bf724_env_st *pstE = (bf724_env_st *)pvU;
  return ((i64ProjID == pstE->i64ProjA) && (i64BotID == pstE->i64ForemanA)) ? DM_TRUE : DM_FALSE;
}

static uint64 hook_mono_ms(dm_io void *pvU)
{
  bf724_env_st *pstE = (bf724_env_st *)pvU;
  pstE->u64FakeMonoMs += 10u;
  return pstE->u64FakeMonoMs;
}

static void hook_on_dispatch(dm_in const bf_chat_dispatch_out_st *pstEv, dm_io void *pvU)
{
  bf724_env_st *pstE = (bf724_env_st *)pvU;
  (void)pstEv;
  pstE->u32WakeCalls++;
}

static int create_bot(dm_in int64 i64ProjID, dm_in const char *pcName, dm_in const char *pcPrompt,
                      dm_in const char *pcOrgRole, dm_out int64 *pi64Out)
{
  bf_chat_role_st stR;
  bf_chat_bot_create_in_st stB;
  int64 i64RoleID = 0;

  memset(&stR, 0, sizeof(stR));
  stR.i64ProjID = i64ProjID;
  snprintf(stR.acName, sizeof(stR.acName), "%sRole", pcName);
  snprintf(stR.acRolePrompt, sizeof(stR.acRolePrompt), "%s", pcPrompt);
  g_stE.bAsyncDone = DM_FALSE;
  ASSERT_EQ(bf_chat_role_upsert(&stR, on_role_id, &g_stE), DM_OK);
  wait_async(&g_stE);
  ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
  i64RoleID = g_stE.i64AsyncID;

  memset(&stB, 0, sizeof(stB));
  stB.i64ProjID = i64ProjID;
  stB.pcName = pcName;
  stB.i64RoleID = i64RoleID;
  stB.pcVendor = "agy";
  stB.pcExecDeviceID = "dev_mac";
  stB.pcOrgRole = pcOrgRole;
  g_stE.bAsyncDone = DM_FALSE;
  ASSERT_EQ(bf_chat_bot_create(&stB, on_bot_created, &g_stE), DM_OK);
  wait_async(&g_stE);
  ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
  *pi64Out = g_stE.i64AsyncID;
  return 0;
}

static bool_t is_valid_utf8(dm_in const char *pcStr)
{
  const unsigned char *p = (const unsigned char *)pcStr;
  while (0u != *p)
  {
    if (*p < 0x80u)
      p += 1;
    else if ((*p & 0xE0u) == 0xC0u)
    {
      if ((p[1] & 0xC0u) != 0x80u)
        return DM_FALSE;
      p += 2;
    }
    else if ((*p & 0xF0u) == 0xE0u)
    {
      if (((p[1] & 0xC0u) != 0x80u) || ((p[2] & 0xC0u) != 0x80u))
        return DM_FALSE;
      p += 3;
    }
    else if ((*p & 0xF8u) == 0xF0u)
    {
      if (((p[1] & 0xC0u) != 0x80u) || ((p[2] & 0xC0u) != 0x80u) || ((p[3] & 0xC0u) != 0x80u))
        return DM_FALSE;
      p += 4;
    }
    else
      return DM_FALSE;
  }
  return DM_TRUE;
}

static int parse_tool_data(dm_in const char *pcResp, dm_out dm_json_doc_t **ppstDocOut)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstOuter = dm_json_read(pcResp, strlen(pcResp), 131072u, &iErr);
  const dm_json_val_t *pstRoot = NULL;
  const char *pcText = NULL;
  dm_json_doc_t *pstInner = NULL;

  *ppstDocOut = NULL;
  if (NULL == pstOuter)
    return DM_JSON_SYNTAX;
  pstRoot = dm_json_doc_root(pstOuter);
  pcText = dm_json_str(pstRoot, "/result/content/0/text", NULL);
  if (NULL == pcText)
  {
    dm_json_doc_free(pstOuter);
    return DM_NOT_FOUND;
  }
  pstInner = dm_json_read(pcText, strlen(pcText), 131072u, &iErr);
  dm_json_doc_free(pstOuter);
  if (NULL == pstInner)
    return DM_JSON_SYNTAX;
  *ppstDocOut = pstInner;
  return DM_OK;
}

int main(void)
{
  char acDir[256];
  char acDb[320];
  char acSql[4096];
  char acReq[2048];
  char *pcResp = NULL;
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_biz_tool_opt_st stToolOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_mcp_opt_st stMcpOpt;
  char acTokDirA[128];
  char acTokForA[128];
  char acTokWorkA[128];
  char acTokQaA[128];
  char acTokEphA[128];
  uint16 u16Port = 0u;
  int iHttp = 0;
  int iTry = 0;
  int iRc = DM_OK;
  int64 i64ConvDirBDm = 0;
  int64 i64ConvSingleB = 0;
  int64 i64ConvGrpB1 = 0;
  int64 i64ConvGrpB2 = 0;
  int64 i64ConvPag = 0;
  int64 i64ConvBudget = 0;
  int64 i64ConvSecret = 0;
  int64 i64ConvDissolved = 0;
  size_t uLeak = 0u;

  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_set_init_phase(DM_TRUE);
  memset(&g_stE, 0, sizeof(g_stE));
  g_stE.u64FakeMonoMs = 200000ull;
  pcResp = (char *)dm_malloc_tag(120000u, BF_MEM_TAG_HTTP);
  ASSERT_TRUE(NULL != pcResp);

  ASSERT_EQ(bf_test_db_fixture_make_dir("bf724_t1", acDir, sizeof(acDir)), DM_OK);
  snprintf(acDb, sizeof(acDb), "%s/t1.db", acDir);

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
  stChatHooks.pfOnDispatch = hook_on_dispatch;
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

  /* Create Project A & Project B */
  {
    bf_ws_proj_create_req_st stPR;
    memset(&stPR, 0, sizeof(stPR));
    stPR.pcName = "AlphaProjA";
    stPR.pcWorkDir = acDir;
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_ws_proj_create(&stPR, on_proj_created, &g_stE), DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    g_stE.i64ProjA = g_stE.i64AsyncID;

    stPR.pcName = "BetaTargetProjB";
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_ws_proj_create(&stPR, on_proj_created, &g_stE), DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    g_stE.i64ProjB = g_stE.i64AsyncID;
  }

  ASSERT_EQ(create_bot(g_stE.i64ProjA, "DirA", "Director A", "worker", &g_stE.i64DirA), 0);
  ASSERT_EQ(create_bot(g_stE.i64ProjA, "ForemanA", "Foreman A", "foreman", &g_stE.i64ForemanA), 0);
  ASSERT_EQ(create_bot(g_stE.i64ProjA, "WorkerA", "Worker A", "worker", &g_stE.i64WorkerA), 0);
  ASSERT_EQ(create_bot(g_stE.i64ProjA, "QaA", "QA <mcp_profile:qa>", "worker", &g_stE.i64QaA), 0);
  ASSERT_EQ(create_bot(g_stE.i64ProjB, "DirB", "Director B", "worker", &g_stE.i64DirB), 0);
  ASSERT_EQ(create_bot(g_stE.i64ProjB, "WorkerB", "Worker B", "worker", &g_stE.i64WorkerB), 0);
  ASSERT_EQ(
      create_bot(g_stE.i64ProjB, "SingleBotB", "Single Conv Bot", "worker", &g_stE.i64SingleBotB),
      0);

  /* Spawn ephemeral worker in ProjA */
  {
    bf_chat_worker_spawn_in_st stW;
    memset(&stW, 0, sizeof(stW));
    stW.i64CallerProjID = g_stE.i64ProjA;
    stW.i64ParentBotID = g_stE.i64DirA;
    stW.pcLabel = "EphA";
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_worker_spawn(&stW, on_worker_spawned, &g_stE), DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    g_stE.i64EphA = g_stE.i64AsyncID;
  }

  /* Bind real manager_bot_id on ProjA & ProjB */
  snprintf(acSql, sizeof(acSql),
           "UPDATE chat_proj SET manager_bot_id=%lld WHERE id=%lld;"
           "UPDATE chat_proj SET manager_bot_id=%lld WHERE id=%lld;",
           (long long)g_stE.i64DirA, (long long)g_stE.i64ProjA, (long long)g_stE.i64DirB,
           (long long)g_stE.i64ProjB);
  ASSERT_EQ(run_db_sql(acSql), DM_OK);

  /* Verify Migration-9 chat_session_ref has NO conv_id column! */
  ASSERT_EQ(query_db_i64("SELECT COUNT(*) FROM pragma_table_info('chat_session_ref') "
                         "WHERE name='conv_id';"),
            0);

  /* Lookup auto-created dm_human convs for DirB & SingleBotB */
  snprintf(acSql, sizeof(acSql),
           "SELECT c.id FROM chat_conv c JOIN chat_conv_member m ON m.conv_id=c.id "
           "WHERE m.bot_id=%lld AND c.kind='dm_human' LIMIT 1;",
           (long long)g_stE.i64DirB);
  i64ConvDirBDm = query_db_i64(acSql);
  ASSERT_TRUE(i64ConvDirBDm > 0);

  snprintf(acSql, sizeof(acSql),
           "SELECT c.id FROM chat_conv c JOIN chat_conv_member m ON m.conv_id=c.id "
           "WHERE m.bot_id=%lld AND c.kind='dm_human' LIMIT 1;",
           (long long)g_stE.i64SingleBotB);
  i64ConvSingleB = query_db_i64(acSql);
  ASSERT_TRUE(i64ConvSingleB > 0);

  /* Seed named_group convs, dissolved conv, pagination conv (75 msgs), budget conv, secret conv */
  ASSERT_EQ(
      run_db_sql(
          "INSERT INTO chat_conv(conv_uid,proj_id,kind,title,dissolved,last_seq,last_read_seq,"
          "last_msg_ms,created_ms,updated_ms) VALUES"
          "('bf724_g1',2,'named_group','BetaWarRoom1',0,1,0,1798000010000,1798000000000,"
          "1798000010000),"
          "('bf724_g2',2,'named_group','BetaWarRoom2',0,1,0,1798000020000,1798000000000,"
          "1798000020000),"
          "('bf724_dis',2,'named_group','OldArchived',1,1,0,1798000001000,1798000000000,"
          "1798000001000),"
          "('bf724_pag',2,'named_group','PagConv75',0,75,5,1798000075000,1798000000000,"
          "1798000075000),"
          "('bf724_bgt',2,'named_group','BudgetConv',0,11,0,1798000080000,1798000000000,"
          "1798000080000),"
          "('bf724_sec',2,'named_group','SecretConv',0,2,0,1798000090000,1798000000000,"
          "1798000090000);"),
      DM_OK);
  i64ConvGrpB1 = query_db_i64("SELECT id FROM chat_conv WHERE conv_uid='bf724_g1';");
  i64ConvGrpB2 = query_db_i64("SELECT id FROM chat_conv WHERE conv_uid='bf724_g2';");
  i64ConvDissolved = query_db_i64("SELECT id FROM chat_conv WHERE conv_uid='bf724_dis';");
  i64ConvPag = query_db_i64("SELECT id FROM chat_conv WHERE conv_uid='bf724_pag';");
  i64ConvBudget = query_db_i64("SELECT id FROM chat_conv WHERE conv_uid='bf724_bgt';");
  i64ConvSecret = query_db_i64("SELECT id FROM chat_conv WHERE conv_uid='bf724_sec';");
  ASSERT_TRUE((i64ConvGrpB1 > 0) && (i64ConvGrpB2 > 0) && (i64ConvPag > 0) && (i64ConvBudget > 0) &&
              (i64ConvSecret > 0) && (i64ConvDissolved > 0));

  /* Attach DirB to multiple convs (plus 22 total convs for WorkerB to prove >20 total_candidates!)
   */
  snprintf(acSql, sizeof(acSql),
           "INSERT OR IGNORE INTO chat_conv_member(conv_id,bot_id,joined_ms) VALUES"
           "(%lld,%lld,1),(%lld,%lld,1),(%lld,%lld,1),(%lld,%lld,1),(%lld,%lld,1),(%lld,%lld,1);",
           (long long)i64ConvGrpB1, (long long)g_stE.i64DirB, (long long)i64ConvGrpB2,
           (long long)g_stE.i64DirB, (long long)i64ConvDissolved, (long long)g_stE.i64DirB,
           (long long)i64ConvPag, (long long)g_stE.i64DirB, (long long)i64ConvBudget,
           (long long)g_stE.i64DirB, (long long)i64ConvSecret, (long long)g_stE.i64DirB);
  ASSERT_EQ(run_db_sql(acSql), DM_OK);

  /* Seed 22 distinct convs for WorkerB to test QA #40636 PIN #2 (total_candidates=22 > 20 cap) */
  {
    int iC = 0;
    for (iC = 1; iC <= 22; iC++)
    {
      snprintf(acSql, sizeof(acSql),
               "INSERT INTO chat_conv(conv_uid,proj_id,kind,title,dissolved,last_seq,last_read_seq,"
               "last_msg_ms,created_ms,updated_ms) VALUES('bf724_m22_%d',%lld,'named_group',"
               "'ManyConv%d',0,0,0,%lld,1,1);"
               "INSERT OR IGNORE INTO chat_conv_member(conv_id,bot_id,joined_ms) "
               "VALUES((SELECT id FROM chat_conv WHERE conv_uid='bf724_m22_%d'),%lld,1);",
               iC, (long long)g_stE.i64ProjB, iC, (long long)(1798000000000LL + iC), iC,
               (long long)g_stE.i64WorkerB);
      ASSERT_EQ(run_db_sql(acSql), DM_OK);
    }
  }

  /* Seed Migration-9 chat_session_ref rows (NO conv_id column) */
  snprintf(acSql, sizeof(acSql),
           "INSERT INTO chat_session_ref(bot_id,device_id,vendor,native_sess_id,watermark_zone,"
           "created_ms,updated_ms) VALUES"
           "(%lld,'dev_mac','agy','sess_single_bot_b','GREEN',1,1798000100000),"
           "(%lld,'dev_mac','agy','sess_multi_dir_b','YELLOW',1,1798000200000),"
           "(%lld,'dev_mac','agy','sess_many22_worker_b','GREEN',1,1798000300000);",
           (long long)g_stE.i64SingleBotB, (long long)g_stE.i64DirB, (long long)g_stE.i64WorkerB);
  ASSERT_EQ(run_db_sql(acSql), DM_OK);

  /* Seed message in SingleBotB dm_human */
  snprintf(acSql, sizeof(acSql),
           "INSERT INTO chat_msg(msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,body_text,"
           "queue_state,created_ms,updated_ms) VALUES('m_single_1',%lld,1,'bot',%lld,"
           "'hello from single bot b','SENT',1798000100000,1798000100000);"
           "UPDATE chat_conv SET last_seq=1,last_msg_ms=1798000100000 WHERE id=%lld;",
           (long long)i64ConvSingleB, (long long)g_stE.i64SingleBotB, (long long)i64ConvSingleB);
  ASSERT_EQ(run_db_sql(acSql), DM_OK);

  /* Seed 75 msgs in PagConv75 (seq 40 = WITHDRAWN -> 74 visible!) */
  {
    int iM = 0;
    for (iM = 1; iM <= 75; iM++)
    {
      snprintf(acSql, sizeof(acSql),
               "INSERT INTO chat_msg(msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,body_text,"
               "queue_state,created_ms,updated_ms) VALUES('m_pag_%d',%lld,%d,'bot',%lld,"
               "'pag_msg_%02d','%s',%lld,%lld);",
               iM, (long long)i64ConvPag, iM, (long long)g_stE.i64DirB, iM,
               (40 == iM) ? "WITHDRAWN" : "SENT", (long long)(1798000000000LL + iM),
               (long long)(1798000000000LL + iM));
      ASSERT_EQ(run_db_sql(acSql), DM_OK);
    }
  }

  /* Seed BudgetConv: seq 1..10 (each 800 ASCII bytes), seq 11 (10KB multi-byte Chinese UTF-8) */
  {
    char ac800[816];
    char acZh[10200];
    int iM = 0;
    memset(ac800, 'A', 800u);
    ac800[800] = '\0';
    for (iM = 1; iM <= 10; iM++)
    {
      snprintf(acSql, sizeof(acSql),
               "INSERT INTO chat_msg(msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,body_text,"
               "queue_state,created_ms,updated_ms) VALUES('m_bgt_%d',%lld,%d,'human',0,'%s',"
               "'SENT',%lld,%lld);",
               iM, (long long)i64ConvBudget, iM, ac800, (long long)(1798000000000LL + iM),
               (long long)(1798000000000LL + iM));
      ASSERT_EQ(run_db_sql(acSql), DM_OK);
    }
    acZh[0] = '\0';
    for (iM = 0; iM < 1100; iM++)
      strcat(acZh, "\xE4\xB8\xAD\xE6\x96\x87\xE6\xB5\x8B"); /* 9 UTF-8 bytes x 1100 = 9900B */
    {
      char *pcBigSql = (char *)dm_malloc_tag(12000u, DM_MEM_TAG_SCENARIO);
      ASSERT_TRUE(NULL != pcBigSql);
      snprintf(pcBigSql, 12000u,
               "INSERT INTO chat_msg(msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,body_text,"
               "queue_state,created_ms,updated_ms) VALUES('m_bgt_11',%lld,11,'bot',%lld,'%s',"
               "'SENT',1798000080000,1798000080000);",
               (long long)i64ConvBudget, (long long)g_stE.i64DirB, acZh);
      ASSERT_EQ(run_db_sql(pcBigSql), DM_OK);
      dm_free_tag(pcBigSql);
    }
  }

  /* Seed SecretConv: 7 secret patterns + attachment with host path */
  snprintf(acSql, sizeof(acSql),
           "INSERT INTO chat_msg(msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,body_text,"
           "attachments_json,queue_state,created_ms,updated_ms) VALUES('m_sec_1',%lld,1,'bot',%lld,"
           "'Authorization: Bearer eyJhbGciOiJIUzI1NiJ9.secret\n"
           "sk-live1234567890abcdef ghp_abcdefghijklmnopqrstuvwxyz123456\n"
           "X-BotFlow-Token: tok_abc987654 password=MySecret123 AKIAIOSFODNN7EXAMPLE\n"
           "-----BEGIN "
           "OPENSSH PRIVATE KEY-----\nb3BlbnNzaC1rZXktdjE=\n"
           "-----END "
           "OPENSSH PRIVATE KEY-----',"
           "'[{\"attachment_id\":\"att_1\",\"name\":\"a.png\",\"sha256\":\"deadbeef\","
           "\"mime_type\":\"image/png\",\"size_bytes\":42,\"kind\":\"image\","
           "\"path\":\"/Users/example/secret/a.png\"}]','SENT',1798000090000,1798000090000);",
           (long long)i64ConvSecret, (long long)g_stE.i64DirB);
  ASSERT_EQ(run_db_sql(acSql), DM_OK);

  /* Issue tokens & start MCP server */
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjA, g_stE.i64DirA, acTokDirA, sizeof(acTokDirA)), DM_OK);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjA, g_stE.i64ForemanA, acTokForA, sizeof(acTokForA)),
            DM_OK);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjA, g_stE.i64WorkerA, acTokWorkA, sizeof(acTokWorkA)),
            DM_OK);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjA, g_stE.i64QaA, acTokQaA, sizeof(acTokQaA)), DM_OK);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjA, g_stE.i64EphA, acTokEphA, sizeof(acTokEphA)), DM_OK);

  for (iTry = 0; iTry < 16; iTry++)
  {
    u16Port = (uint16)(31000u + (uint16)((dm_hrtime() + (uint64)iTry * 43ull) % 9000ull));
    memset(&stMcpOpt, 0, sizeof(stMcpOpt));
    stMcpOpt.u16Port = u16Port;
    stMcpOpt.u32RateLimitPerSec = 500u;
    stMcpOpt.pfIsManagerBot = hook_is_manager;
    stMcpOpt.pfIsForemanBot = hook_is_foreman;
    stMcpOpt.pfNowMonoMs = hook_mono_ms;
    stMcpOpt.pvUser = &g_stE;
    iRc = bf_api_mcp_start(&stMcpOpt);
    if (DM_OK == iRc)
      break;
  }
  ASSERT_EQ(iRc, DM_OK);

  /* Case 1: Universal tools/list visibility across all 5 roles */
  {
    const char *apcToks[5] = {acTokWorkA, acTokForA, acTokDirA, acTokQaA, acTokEphA};
    int iT = 0;
    ASSERT_EQ(BF_MCP_BUILTIN_TOOL_COUNT, 54u);
    for (iT = 0; iT < 5; iT++)
    {
      ASSERT_EQ(http_post_mcp(u16Port, apcToks[iT],
                              "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}", &iHttp,
                              pcResp, 120000u),
                DM_OK);
      ASSERT_EQ(iHttp, 200);
      ASSERT_TRUE(NULL != strstr(pcResp, "\"botflow_chat_history_discover\""));
      ASSERT_TRUE(NULL != strstr(pcResp, "\"botflow_chat_history_read\""));
    }
    printf("  [PASS] Case 1: Universal tools/list visibility (Worker/Foreman/Director/QA/Eph)\n");
  }

  /* Case 2: Cross-project & cross-role discovery (project_id/query/session_id prefix/dissolved) */
  {
    dm_json_doc_t *pstD = NULL;
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_chat_history_discover\","
             "\"arguments\":{\"project_id\":%lld,\"query\":\"BetaWarRoom1\"}}}",
             (long long)g_stE.i64ProjB);
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA, acReq, &iHttp, pcResp, 120000u), DM_OK);
    ASSERT_EQ(iHttp, 200);
    ASSERT_EQ(parse_tool_data(pcResp, &pstD), DM_OK);
    ASSERT_EQ(dm_json_bool(dm_json_doc_root(pstD), "/read_only", DM_FALSE), DM_TRUE);
    ASSERT_EQ(dm_json_int(dm_json_doc_root(pstD), "/returned_count", 0), 1);
    ASSERT_EQ(
        strcmp(dm_json_str(dm_json_doc_root(pstD), "/items/0/proj_name", ""), "BetaTargetProjB"),
        0);
    ASSERT_TRUE(NULL == strstr(pcResp, "role_prompt"));
    dm_json_doc_free(pstD);

    /* Query by proj_name works without chat_proj SQL in biz/chat */
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA,
                            "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\","
                            "\"params\":{\"name\":\"botflow_chat_history_discover\","
                            "\"arguments\":{\"query\":\"BetaTargetProjB\",\"limit\":5}}}",
                            &iHttp, pcResp, 120000u),
              DM_OK);
    ASSERT_EQ(iHttp, 200);
    ASSERT_EQ(parse_tool_data(pcResp, &pstD), DM_OK);
    ASSERT_EQ(dm_json_int(dm_json_doc_root(pstD), "/returned_count", 0), 5);
    ASSERT_EQ(dm_json_bool(dm_json_doc_root(pstD), "/has_more", DM_FALSE), DM_TRUE);
    dm_json_doc_free(pstD);

    /* Session prefix discovery */
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA,
                            "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\","
                            "\"params\":{\"name\":\"botflow_chat_history_discover\","
                            "\"arguments\":{\"session_id\":\"sess_single_\"}}}",
                            &iHttp, pcResp, 120000u),
              DM_OK);
    ASSERT_EQ(iHttp, 200);
    ASSERT_EQ(parse_tool_data(pcResp, &pstD), DM_OK);
    ASSERT_EQ(dm_json_int(dm_json_doc_root(pstD), "/items/0/conv_id", 0), i64ConvSingleB);
    dm_json_doc_free(pstD);

    /* Dissolved excluded by default, included with include_dissolved=true */
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA,
                            "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\","
                            "\"params\":{\"name\":\"botflow_chat_history_discover\","
                            "\"arguments\":{\"query\":\"OldArchived\"}}}",
                            &iHttp, pcResp, 120000u),
              DM_OK);
    ASSERT_EQ(iHttp, 200);
    ASSERT_EQ(parse_tool_data(pcResp, &pstD), DM_OK);
    ASSERT_EQ(dm_json_int(dm_json_doc_root(pstD), "/returned_count", -1), 0);
    dm_json_doc_free(pstD);

    ASSERT_EQ(
        http_post_mcp(u16Port, acTokWorkA,
                      "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\","
                      "\"params\":{\"name\":\"botflow_chat_history_discover\","
                      "\"arguments\":{\"query\":\"OldArchived\",\"include_dissolved\":true}}}",
                      &iHttp, pcResp, 120000u),
        DM_OK);
    ASSERT_EQ(iHttp, 200);
    ASSERT_EQ(parse_tool_data(pcResp, &pstD), DM_OK);
    ASSERT_EQ(dm_json_int(dm_json_doc_root(pstD), "/returned_count", 0), 1);
    dm_json_doc_free(pstD);
    printf("  [PASS] Case 2: Cross-project/role discovery (proj_name/session prefix/dissolved)\n");
  }

  /* Case 3: Migration-9 session_id resolution & 409 disambiguation (+ >20 total_candidates pin!) */
  {
    dm_json_doc_t *pstD = NULL;
    int iErr = DM_OK;
    /* 3a: Single conv -> 200 OK */
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA,
                            "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/call\","
                            "\"params\":{\"name\":\"botflow_chat_history_read\","
                            "\"arguments\":{\"session_id\":\"sess_single_bot_b\"}}}",
                            &iHttp, pcResp, 120000u),
              DM_OK);
    ASSERT_EQ(iHttp, 200);
    ASSERT_EQ(parse_tool_data(pcResp, &pstD), DM_OK);
    ASSERT_EQ(dm_json_int(dm_json_doc_root(pstD), "/matched_conv_ids/0", 0), i64ConvSingleB);
    ASSERT_EQ(strcmp(dm_json_str(dm_json_doc_root(pstD), "/messages/0/body_text", ""),
                     "hello from single bot b"),
              0);
    dm_json_doc_free(pstD);

    /* 3b: Multi-conv DirB -> explicit HTTP 409 ambiguous_session_id */
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA,
                            "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\","
                            "\"params\":{\"name\":\"botflow_chat_history_read\","
                            "\"arguments\":{\"session_id\":\"sess_multi_dir_b\"}}}",
                            &iHttp, pcResp, 120000u),
              DM_OK);
    ASSERT_EQ(iHttp, 409);
    pstD = dm_json_read(pcResp, strlen(pcResp), 120000u, &iErr);
    ASSERT_TRUE(NULL != pstD);
    ASSERT_EQ(strcmp(dm_json_str(dm_json_doc_root(pstD), "/error/data/error_code", ""),
                     "ambiguous_session_id"),
              0);
    ASSERT_EQ(dm_json_bool(dm_json_doc_root(pstD), "/error/data/ambiguous", DM_FALSE), DM_TRUE);
    ASSERT_TRUE(dm_json_int(dm_json_doc_root(pstD), "/error/data/total_candidates", 0) >= 6);
    dm_json_doc_free(pstD);

    /* 3b-pin2: WorkerB has 23 distinct convs (dm_human + 22 named_group) -> total_candidates==23,
     * candidate_convs capped at 20, HTTP 409! */
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA,
                            "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"tools/call\","
                            "\"params\":{\"name\":\"botflow_chat_history_read\","
                            "\"arguments\":{\"session_id\":\"sess_many22_worker_b\"}}}",
                            &iHttp, pcResp, 120000u),
              DM_OK);
    ASSERT_EQ(iHttp, 409);
    pstD = dm_json_read(pcResp, strlen(pcResp), 120000u, &iErr);
    ASSERT_TRUE(NULL != pstD);
    ASSERT_EQ(dm_json_int(dm_json_doc_root(pstD), "/error/data/total_candidates", 0), 23);
    ASSERT_TRUE(dm_json_int(dm_json_doc_root(pstD), "/error/data/candidate_convs/19/conv_id", 0) >
                0);
    ASSERT_EQ(dm_json_int(dm_json_doc_root(pstD), "/error/data/candidate_convs/20/conv_id", -1),
              -1);
    dm_json_doc_free(pstD);

    /* Retry with kind:"dm_human" -> 200 OK */
    ASSERT_EQ(
        http_post_mcp(u16Port, acTokWorkA,
                      "{\"jsonrpc\":\"2.0\",\"id\":13,\"method\":\"tools/call\","
                      "\"params\":{\"name\":\"botflow_chat_history_read\","
                      "\"arguments\":{\"session_id\":\"sess_multi_dir_b\",\"kind\":\"dm_human\"}}}",
                      &iHttp, pcResp, 120000u),
        DM_OK);
    ASSERT_EQ(iHttp, 200);

    /* Retry with explicit matching conv_id -> 200 OK */
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":14,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_chat_history_read\","
             "\"arguments\":{\"session_id\":\"sess_multi_dir_b\",\"conv_id\":%lld}}}",
             (long long)i64ConvGrpB1);
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA, acReq, &iHttp, pcResp, 120000u), DM_OK);
    ASSERT_EQ(iHttp, 200);

    /* Unrelated conv_id -> 400 */
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":15,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_chat_history_read\","
             "\"arguments\":{\"session_id\":\"sess_single_bot_b\",\"conv_id\":%lld}}}",
             (long long)i64ConvGrpB1);
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA, acReq, &iHttp, pcResp, 120000u), DM_OK);
    ASSERT_EQ(iHttp, 400);

    /* Unknown / remote-only session_id -> 404 */
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA,
                            "{\"jsonrpc\":\"2.0\",\"id\":16,\"method\":\"tools/call\","
                            "\"params\":{\"name\":\"botflow_chat_history_read\","
                            "\"arguments\":{\"session_id\":\"sess_remote_only_absent\"}}}",
                            &iHttp, pcResp, 120000u),
              DM_OK);
    ASSERT_EQ(iHttp, 404);
    printf("  [PASS] Case 3: Migration-9 session_id 200/409(23>20)/400/404 disambiguation\n");
  }

  /* Case 4: Backward & Forward cursor pagination + 74/75 WITHDRAWN count */
  {
    int iSeen[76];
    int iTotal = 0;
    char acCur[48];
    int iPage = 0;
    memset(iSeen, 0, sizeof(iSeen));
    acCur[0] = '\0';
    for (iPage = 0; iPage < 6; iPage++)
    {
      dm_json_doc_t *pstD = NULL;
      int iK = 0;
      if ('\0' == acCur[0])
      {
        snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":20,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_history_read\","
                 "\"arguments\":{\"conv_id\":%lld,\"tail\":true,\"limit\":20}}}",
                 (long long)i64ConvPag);
      }
      else
      {
        snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":21,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_history_read\","
                 "\"arguments\":{\"conv_id\":%lld,\"cursor\":\"%s\",\"limit\":20}}}",
                 (long long)i64ConvPag, acCur);
      }
      ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA, acReq, &iHttp, pcResp, 120000u), DM_OK);
      ASSERT_EQ(iHttp, 200);
      ASSERT_EQ(parse_tool_data(pcResp, &pstD), DM_OK);
      for (iK = 0; iK < 25; iK++)
      {
        char acP[48];
        int64 i64Seq = 0;
        snprintf(acP, sizeof(acP), "/messages/%d/conv_seq", iK);
        i64Seq = dm_json_int(dm_json_doc_root(pstD), acP, -1);
        if (i64Seq < 0)
          break;
        ASSERT_TRUE((i64Seq >= 1) && (i64Seq <= 75) && (40 != i64Seq));
        ASSERT_EQ(iSeen[i64Seq], 0);
        iSeen[i64Seq] = 1;
        iTotal++;
      }
      if (DM_FALSE == dm_json_bool(dm_json_doc_root(pstD), "/has_more", DM_FALSE))
      {
        dm_json_doc_free(pstD);
        break;
      }
      snprintf(acCur, sizeof(acCur), "%s", dm_json_str(dm_json_doc_root(pstD), "/next_cursor", ""));
      ASSERT_EQ(acCur[0], 'b');
      dm_json_doc_free(pstD);
    }
    ASSERT_EQ(iTotal, 74);
    ASSERT_EQ(iSeen[40], 0);

    /* Forward pagination walks all 74 via a:<last_seq> */
    memset(iSeen, 0, sizeof(iSeen));
    iTotal = 0;
    acCur[0] = '\0';
    for (iPage = 0; iPage < 6; iPage++)
    {
      dm_json_doc_t *pstD = NULL;
      int iK = 0;
      if ('\0' == acCur[0])
      {
        snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":22,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_history_read\","
                 "\"arguments\":{\"conv_id\":%lld,\"tail\":false,\"limit\":20}}}",
                 (long long)i64ConvPag);
      }
      else
      {
        snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":23,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_history_read\","
                 "\"arguments\":{\"conv_id\":%lld,\"cursor\":\"%s\",\"limit\":20}}}",
                 (long long)i64ConvPag, acCur);
      }
      ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA, acReq, &iHttp, pcResp, 120000u), DM_OK);
      ASSERT_EQ(iHttp, 200);
      ASSERT_EQ(parse_tool_data(pcResp, &pstD), DM_OK);
      for (iK = 0; iK < 25; iK++)
      {
        char acP[48];
        int64 i64Seq = 0;
        snprintf(acP, sizeof(acP), "/messages/%d/conv_seq", iK);
        i64Seq = dm_json_int(dm_json_doc_root(pstD), acP, -1);
        if (i64Seq < 0)
          break;
        ASSERT_EQ(iSeen[i64Seq], 0);
        iSeen[i64Seq] = 1;
        iTotal++;
      }
      if (DM_FALSE == dm_json_bool(dm_json_doc_root(pstD), "/has_more", DM_FALSE))
      {
        dm_json_doc_free(pstD);
        break;
      }
      snprintf(acCur, sizeof(acCur), "%s", dm_json_str(dm_json_doc_root(pstD), "/next_cursor", ""));
      ASSERT_EQ(acCur[0], 'a');
      dm_json_doc_free(pstD);
    }
    ASSERT_EQ(iTotal, 74);

    /* Both before_seq & after_seq -> 400 */
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":24,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_chat_history_read\","
             "\"arguments\":{\"conv_id\":%lld,\"before_seq\":10,\"after_seq\":5}}}",
             (long long)i64ConvPag);
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA, acReq, &iHttp, pcResp, 120000u), DM_OK);
    ASSERT_EQ(iHttp, 400);
    printf("  [PASS] Case 4: Backward/Forward/Cursor pagination & 74/75 WITHDRAWN count\n");
  }

  /* Case 5: UTF-8 codepoint-boundary truncation, first-row overflow, forward/backward budget cursor
   */
  {
    dm_json_doc_t *pstD = NULL;
    const char *pcBody = NULL;
    int iTotalWalk = 0;
    char acCur[48];
    int iP = 0;

    /* 5a: Multi-byte Chinese UTF-8 truncated cleanly <= 256 bytes */
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":30,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_chat_history_read\","
             "\"arguments\":{\"conv_id\":%lld,\"tail\":true,\"limit\":1,\"max_body_chars\":256}}}",
             (long long)i64ConvBudget);
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA, acReq, &iHttp, pcResp, 120000u), DM_OK);
    ASSERT_EQ(iHttp, 200);
    ASSERT_EQ(parse_tool_data(pcResp, &pstD), DM_OK);
    pcBody = dm_json_str(dm_json_doc_root(pstD), "/messages/0/body_text", "");
    ASSERT_TRUE(strlen(pcBody) <= 256u);
    ASSERT_TRUE(strlen(pcBody) >= 252u);
    ASSERT_EQ(is_valid_utf8(pcBody), DM_TRUE);
    ASSERT_EQ(dm_json_bool(dm_json_doc_root(pstD), "/messages/0/truncated", DM_FALSE), DM_TRUE);
    ASSERT_EQ(dm_json_int(dm_json_doc_root(pstD), "/messages/0/full_body_chars", 0), 9900);
    dm_json_doc_free(pstD);

    /* 5b: First-row overflow clamp (max_body=8000, max_total=2048 -> 1 row <= 2048B, 0 livelock!)
     */
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":31,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_chat_history_read\","
             "\"arguments\":{\"conv_id\":%lld,\"tail\":true,\"limit\":5,"
             "\"max_body_chars\":8000,\"max_total_chars\":2048}}}",
             (long long)i64ConvBudget);
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA, acReq, &iHttp, pcResp, 120000u), DM_OK);
    ASSERT_EQ(iHttp, 200);
    ASSERT_EQ(parse_tool_data(pcResp, &pstD), DM_OK);
    pcBody = dm_json_str(dm_json_doc_root(pstD), "/messages/0/body_text", "");
    ASSERT_TRUE(strlen(pcBody) <= 2048u);
    ASSERT_EQ(is_valid_utf8(pcBody), DM_TRUE);
    ASSERT_TRUE(dm_json_int(dm_json_doc_root(pstD), "/total_chars_returned", 99999) <= 2048);
    ASSERT_EQ(dm_json_int(dm_json_doc_root(pstD), "/messages/1/conv_seq", -1), -1);
    ASSERT_EQ(dm_json_bool(dm_json_doc_root(pstD), "/has_more", DM_FALSE), DM_TRUE);
    ASSERT_EQ(strcmp(dm_json_str(dm_json_doc_root(pstD), "/next_cursor", ""), "b:11"), 0);
    dm_json_doc_free(pstD);

    /* 5c: Forward budget cursor walks 1..10 (800B each, max_total=2048 -> 2/page, cursor a:2..) */
    acCur[0] = '\0';
    for (iP = 0; iP < 8; iP++)
    {
      int iK = 0;
      if ('\0' == acCur[0])
      {
        snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":32,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_history_read\","
                 "\"arguments\":{\"conv_id\":%lld,\"tail\":false,\"limit\":20,"
                 "\"max_total_chars\":2048}}}",
                 (long long)i64ConvBudget);
      }
      else
      {
        snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":33,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_history_read\","
                 "\"arguments\":{\"conv_id\":%lld,\"cursor\":\"%s\",\"limit\":20,"
                 "\"max_total_chars\":2048}}}",
                 (long long)i64ConvBudget, acCur);
      }
      ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA, acReq, &iHttp, pcResp, 120000u), DM_OK);
      ASSERT_EQ(iHttp, 200);
      ASSERT_EQ(parse_tool_data(pcResp, &pstD), DM_OK);
      if (0 == iP)
      {
        ASSERT_EQ(strcmp(dm_json_str(dm_json_doc_root(pstD), "/next_cursor", ""), "a:2"), 0);
      }
      for (iK = 0; iK < 10; iK++)
      {
        char acP[48];
        snprintf(acP, sizeof(acP), "/messages/%d/conv_seq", iK);
        if (dm_json_int(dm_json_doc_root(pstD), acP, -1) < 0)
          break;
        iTotalWalk++;
      }
      if (DM_FALSE == dm_json_bool(dm_json_doc_root(pstD), "/has_more", DM_FALSE))
      {
        dm_json_doc_free(pstD);
        break;
      }
      snprintf(acCur, sizeof(acCur), "%s", dm_json_str(dm_json_doc_root(pstD), "/next_cursor", ""));
      dm_json_doc_free(pstD);
    }
    ASSERT_EQ(iTotalWalk, 11);
    printf(
        "  [PASS] Case 5: UTF-8 boundary truncation + first-row clamp + forward budget cursor\n");
  }

  /* Case 6: Secret & PEM redaction + attachment host path stripping */
  {
    dm_json_doc_t *pstD = NULL;
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":40,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_chat_history_read\","
             "\"arguments\":{\"conv_id\":%lld}}}",
             (long long)i64ConvSecret);
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA, acReq, &iHttp, pcResp, 120000u), DM_OK);
    ASSERT_EQ(iHttp, 200);
    ASSERT_EQ(parse_tool_data(pcResp, &pstD), DM_OK);
    ASSERT_TRUE(dm_json_int(dm_json_doc_root(pstD), "/redacted_count", 0) >= 6);
    ASSERT_TRUE(NULL == strstr(pcResp, "eyJhbGciOiJIUzI1NiJ9"));
    ASSERT_TRUE(NULL == strstr(pcResp, "live1234567890abcdef"));
    ASSERT_TRUE(NULL == strstr(pcResp, "abcdefghijklmnopqrstuvwxyz123456"));
    ASSERT_TRUE(NULL == strstr(pcResp, "tok_abc987654"));
    ASSERT_TRUE(NULL == strstr(pcResp, "MySecret123"));
    ASSERT_TRUE(NULL == strstr(pcResp, "IOSFODNN7EXAMPLE"));
    ASSERT_TRUE(NULL == strstr(pcResp, "b3BlbnNzaC1rZXktdjE="));
    ASSERT_TRUE(NULL != strstr(pcResp, "[REDACTED_PRIVATE_KEY]"));
    ASSERT_TRUE(NULL == strstr(pcResp, "/Users/example/secret/a.png"));
    ASSERT_EQ(
        strcmp(dm_json_str(dm_json_doc_root(pstD), "/messages/0/attachments/0/name", ""), "a.png"),
        0);
    dm_json_doc_free(pstD);
    printf("  [PASS] Case 6: Secret/PEM redaction + attachment path stripped\n");
  }

  /* Case 7: Zero side effects after 10 cross-project discover+read calls */
  {
    int64 i64ReadBefore =
        query_db_i64("SELECT last_read_seq FROM chat_conv WHERE conv_uid='bf724_pag';");
    int64 i64UnreadBefore = query_db_i64("SELECT COUNT(*) FROM chat_unread_pending;");
    int64 i64MsgBefore = query_db_i64("SELECT COUNT(*) FROM chat_msg;");
    uint32 u32WakesBefore = g_stE.u32WakeCalls;
    int iR = 0;
    for (iR = 0; iR < 5; iR++)
    {
      ASSERT_EQ(
          http_post_mcp(u16Port, acTokWorkA,
                        "{\"jsonrpc\":\"2.0\",\"id\":50,\"method\":\"tools/call\","
                        "\"params\":{\"name\":\"botflow_chat_history_discover\",\"arguments\":{}}}",
                        &iHttp, pcResp, 120000u),
          DM_OK);
      ASSERT_EQ(iHttp, 200);
      snprintf(acReq, sizeof(acReq),
               "{\"jsonrpc\":\"2.0\",\"id\":51,\"method\":\"tools/call\","
               "\"params\":{\"name\":\"botflow_chat_history_read\","
               "\"arguments\":{\"conv_id\":%lld,\"limit\":5}}}",
               (long long)i64ConvPag);
      ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA, acReq, &iHttp, pcResp, 120000u), DM_OK);
      ASSERT_EQ(iHttp, 200);
    }
    ASSERT_EQ(query_db_i64("SELECT last_read_seq FROM chat_conv WHERE conv_uid='bf724_pag';"),
              i64ReadBefore);
    ASSERT_EQ(query_db_i64("SELECT COUNT(*) FROM chat_unread_pending;"), i64UnreadBefore);
    ASSERT_EQ(query_db_i64("SELECT COUNT(*) FROM chat_msg;"), i64MsgBefore);
    ASSERT_EQ(g_stE.u32WakeCalls, u32WakesBefore);
    printf("  [PASS] Case 7: Strict zero side effects (last_read_seq/unread/msg/wakes delta=0)\n");
  }

  /* Case 8: Write redline strictly unchanged (Worker/Foreman 403; DirA->DirB 200) */
  {
    int64 i64MsgBefore = query_db_i64("SELECT COUNT(*) FROM chat_msg;");
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":60,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_chat_send\","
             "\"arguments\":{\"target_bot_id\":%lld,\"text\":\"cross proj attempt\"}}}",
             (long long)g_stE.i64DirB);
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA, acReq, &iHttp, pcResp, 120000u), DM_OK);
    ASSERT_EQ(iHttp, 403);
    ASSERT_EQ(http_post_mcp(u16Port, acTokForA, acReq, &iHttp, pcResp, 120000u), DM_OK);
    ASSERT_EQ(iHttp, 403);

    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":61,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_chat_send\","
             "\"arguments\":{\"conv_id\":%lld,\"text\":\"cross conv attempt\"}}}",
             (long long)i64ConvGrpB1);
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA, acReq, &iHttp, pcResp, 120000u), DM_OK);
    ASSERT_EQ(iHttp, 403);
    ASSERT_EQ(http_post_mcp(u16Port, acTokForA, acReq, &iHttp, pcResp, 120000u), DM_OK);
    ASSERT_EQ(iHttp, 403);
    ASSERT_EQ(query_db_i64("SELECT COUNT(*) FROM chat_msg;"), i64MsgBefore);

    /* Director A -> Director B cross-project send still allowed */
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":62,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_chat_send\","
             "\"arguments\":{\"target_bot_id\":%lld,\"text\":\"dir to dir ok\",\"wake\":false}}}",
             (long long)g_stE.i64DirB);
    ASSERT_EQ(http_post_mcp(u16Port, acTokDirA, acReq, &iHttp, pcResp, 120000u), DM_OK);
    ASSERT_EQ(iHttp, 200);
    printf("  [PASS] Case 8: Write redline 403 unchanged (Worker/Foreman blocked; Dir->Dir ok)\n");
  }

  /* Case 9: Existing botflow_chat_list_convs stays same-project isolated */
  ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA,
                          "{\"jsonrpc\":\"2.0\",\"id\":70,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_chat_list_convs\",\"arguments\":{}}}",
                          &iHttp, pcResp, 120000u),
            DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_TRUE(NULL == strstr(pcResp, "BetaWarRoom1"));
  ASSERT_TRUE(NULL == strstr(pcResp, "PagConv75"));
  printf("  [PASS] Case 9: botflow_chat_list_convs same-project isolation preserved\n");

  /* Case 10: Error handling & bounds */
  ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA,
                          "{\"jsonrpc\":\"2.0\",\"id\":80,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_chat_history_read\",\"arguments\":{}}}",
                          &iHttp, pcResp, 120000u),
            DM_OK);
  ASSERT_EQ(iHttp, 400);

  ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA,
                          "{\"jsonrpc\":\"2.0\",\"id\":81,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_chat_history_read\","
                          "\"arguments\":{\"conv_id\":999999}}}",
                          &iHttp, pcResp, 120000u),
            DM_OK);
  ASSERT_EQ(iHttp, 404);

  snprintf(acReq, sizeof(acReq),
           "{\"jsonrpc\":\"2.0\",\"id\":82,\"method\":\"tools/call\","
           "\"params\":{\"name\":\"botflow_chat_history_read\","
           "\"arguments\":{\"conv_id\":%lld,\"cursor\":\"bad_cur\"}}}",
           (long long)i64ConvPag);
  ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA, acReq, &iHttp, pcResp, 120000u), DM_OK);
  ASSERT_EQ(iHttp, 400);

  {
    dm_json_doc_t *pstD = NULL;
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":83,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_chat_history_read\","
             "\"arguments\":{\"conv_id\":%lld,\"limit\":999}}}",
             (long long)i64ConvPag);
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA, acReq, &iHttp, pcResp, 120000u), DM_OK);
    ASSERT_EQ(iHttp, 200);
    ASSERT_EQ(parse_tool_data(pcResp, &pstD), DM_OK);
    ASSERT_TRUE(dm_json_int(dm_json_doc_root(pstD), "/messages/49/conv_seq", 0) > 0);
    ASSERT_EQ(dm_json_int(dm_json_doc_root(pstD), "/messages/50/conv_seq", -1), -1);
    dm_json_doc_free(pstD);
  }
  printf("  [PASS] Case 10: Error handling (400/404/bad cursor) & limit clamp to 50\n");

  /* Case 11: bot_id-only disambiguation (single dm_human 200 vs multi named_group 409) */
  {
    dm_json_doc_t *pstD = NULL;
    int iErr = DM_OK;
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":90,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_chat_history_read\","
             "\"arguments\":{\"bot_id\":%lld}}}",
             (long long)g_stE.i64SingleBotB);
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA, acReq, &iHttp, pcResp, 120000u), DM_OK);
    ASSERT_EQ(iHttp, 200);

    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":91,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_chat_history_read\","
             "\"arguments\":{\"bot_id\":%lld,\"kind\":\"named_group\"}}}",
             (long long)g_stE.i64DirB);
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorkA, acReq, &iHttp, pcResp, 120000u), DM_OK);
    ASSERT_EQ(iHttp, 409);
    pstD = dm_json_read(pcResp, strlen(pcResp), 120000u, &iErr);
    ASSERT_TRUE(NULL != pstD);
    ASSERT_EQ(strcmp(dm_json_str(dm_json_doc_root(pstD), "/error/data/error_code", ""),
                     "ambiguous_bot_conv"),
              0);
    ASSERT_TRUE(dm_json_int(dm_json_doc_root(pstD), "/error/data/total_candidates", 0) >= 5);
    dm_json_doc_free(pstD);
    printf("  [PASS] Case 11: bot_id-only 200 vs 409 ambiguous_bot_conv disambiguation\n");
  }

  dm_free_tag(pcResp);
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
  printf("[PASS] test_bf724_readonly_chat_history ALL 11 CASES PASS (0 bytes leaked)\n");
  return 0;
}
