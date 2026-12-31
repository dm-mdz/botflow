/**
 ******************************************************************************
 * @file    test_bf_vault_lease_30m.c
 * @brief   S1226-200321 Role-Agnostic Vault 30-Minute Lease deterministic CTest:
 *          1) Role-agnostic exposure & zero static vault_fill_mask bypass across
 *             Worker (mask=0) and Director (mask=3);
 *          2) First on-demand use -> vault_grant_card -> human allow_30m ->
 *             30-minute lease persisted -> reuse within 30m auto-passes (0 popup)
 *             -> cross-Bot & cross-Ref isolation preserved;
 *          3) Deterministic 30m boundary (T+1799999ms active vs T+1800000ms expired)
 *             + live HTTP MCP expiry re-prompts fresh approval;
 *          4) Pre-request via MCP botflow_sec_vault_request_access & Settings RPC
 *             4620/4621/4622 works before tool use (0 plaintext, 0B leak).
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/link.h>
#include <dm/link_http.h>
#include <dm/log.h>
#include <dm/mem.h>
#include "../../common/bf_test_vault_helper.h"

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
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
#include "svc/sec/bf_svc_sec_priv.h"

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

static const char *g_pcSecretA = "S1226_VaultSecret_Alpha_991!";
static const char *g_pcSecretB = "S1226_VaultSecret_Beta_772!";

typedef struct lease_env
{
  int64 i64ProjID;
  int64 i64DirBot;
  int64 i64WorkerA;
  int64 i64WorkerB;
  uint64 u64MonoMs;
  bool_t bAsyncDone;
  int iAsyncRc;
  int64 i64AsyncID;
  char acRpcResp[16384];
} lease_env_st;

static lease_env_st g_stE;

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

typedef struct auto_ans
{
  const char *pcAction;
  uint32 u32Answered;
  char acLastDetail[4096];
} auto_ans_st;

static auto_ans_st g_stAns;

static bool_t hook_is_manager(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)i64ProjID;
  (void)pvUser;
  return (i64BotID == g_stE.i64DirBot) ? DM_TRUE : DM_FALSE;
}

static uint64 hook_mono_ms(dm_io void *pvUser)
{
  (void)pvUser;
  return g_stE.u64MonoMs;
}

static void pump_loop_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void wait_async(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; (u32I < 400u) && (DM_FALSE == g_stE.bAsyncDone); u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(5u);
  }
}

static void on_proj_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstRes,
                            dm_io void *pvU)
{
  (void)pvU;
  g_stE.iAsyncRc = iRc;
  g_stE.i64AsyncID = (NULL != pstRes) ? pstRes->i64ID : 0;
  g_stE.bAsyncDone = DM_TRUE;
}

static void on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                           dm_io void *pvU)
{
  (void)pvU;
  g_stE.iAsyncRc = iRc;
  g_stE.i64AsyncID = (NULL != pstOut) ? pstOut->i64BotID : 0;
  g_stE.bAsyncDone = DM_TRUE;
}

static void on_rpc_done(dm_in int iRc, dm_in const char *pcResp, dm_in size_t uLen, dm_io void *pvU)
{
  size_t uCopy = (uLen < sizeof(g_stE.acRpcResp)) ? uLen : (sizeof(g_stE.acRpcResp) - 1u);
  (void)pvU;
  g_stE.iAsyncRc = iRc;
  if ((NULL != pcResp) && (uCopy > 0u))
    memcpy(g_stE.acRpcResp, pcResp, uCopy);
  g_stE.acRpcResp[uCopy] = '\0';
  g_stE.bAsyncDone = DM_TRUE;
}

static int call_local_rpc(dm_in uint32 u32LinkID, dm_in const char *pcReq)
{
  int iRc = DM_OK;
  g_stE.bAsyncDone = DM_FALSE;
  g_stE.iAsyncRc = DM_TIMEOUT;
  g_stE.acRpcResp[0] = '\0';
  iRc = bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, u32LinkID, pcReq, strlen(pcReq),
                                        on_rpc_done, NULL);
  if (DM_OK != iRc)
    return iRc;
  wait_async();
  return g_stE.iAsyncRc;
}

static int create_bot(dm_in int64 i64ProjID, dm_in const char *pcName, dm_in uint32 u32VaultMask,
                      dm_out int64 *pi64Out)
{
  bf_chat_bot_create_in_st stIn;
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64ProjID = i64ProjID;
  stIn.pcName = pcName;
  stIn.pcRole = pcName;
  stIn.pcVendor = "agy";
  stIn.u32VaultFillMask = u32VaultMask;
  g_stE.bAsyncDone = DM_FALSE;
  ASSERT_EQ(bf_chat_bot_create(&stIn, on_bot_created, NULL), DM_OK);
  wait_async();
  ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
  *pi64Out = g_stE.i64AsyncID;
  return 0;
}

static void on_cas_done(dm_in int iRc, dm_in const char *pcTodoID, dm_io void *pvUser)
{
  (void)iRc;
  (void)pcTodoID;
  (void)pvUser;
}

static void on_ans_tick(dm_io dm_timer_st *pstT)
{
  bf_sec_todo_item_st astTodos[8];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  (void)pstT;
  if ((NULL == g_stAns.pcAction) || (g_stAns.u32Answered > 0u))
    return;
  memset(astTodos, 0, sizeof(astTodos));
  if (DM_OK != gate_todo_list(0, "pending", astTodos, 8u, &u32Cnt))
    return;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(astTodos[u32I].acKind, "vault_grant_card"))
    {
      bf_sec_todo_cas_ans_st stA;
      memset(&stA, 0, sizeof(stA));
      stA.pcTodoID = astTodos[u32I].acTodoID;
      stA.pcAction = g_stAns.pcAction;
      stA.pcAnswerJson = "{}";
      stA.pcNote = "boss";
      stA.bIsHuman = DM_TRUE;
      stA.i64ActorBotID = 0;
      bf_str_copy(g_stAns.acLastDetail, sizeof(g_stAns.acLastDetail), astTodos[u32I].acDetailJson);
      g_stAns.u32Answered++;
      (void)gate_todo_answer_cas_async(&stA, on_cas_done, NULL);
      break;
    }
  }
}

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
  if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
  {
    (void)dm_read_stop((dm_stream_st *)&pstC->stTcp);
    dm_close((dm_handle_st *)&pstC->stTcp, cli_on_close);
  }
  if (!dm_is_closing((dm_handle_st *)&pstC->stTimer))
    dm_close((dm_handle_st *)&pstC->stTimer, cli_on_close);
}

static void cli_on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uSug;
  pstB->base = (char *)dm_malloc_tag(4096u, BF_MEM_TAG_HTTP);
  pstB->len = (NULL != pstB->base) ? 4096u : 0u;
}

static void cli_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                        dm_in const dm_buf_st *pstBuf)
{
  http_cli_st *pstC = (http_cli_st *)pstS->data;
  if (nRead > 0)
  {
    size_t uRoom = sizeof(pstC->acRaw) - 1u - pstC->uRawLen;
    size_t uCp = ((size_t)nRead < uRoom) ? (size_t)nRead : uRoom;
    if (uCp > 0u)
    {
      memcpy(pstC->acRaw + pstC->uRawLen, pstBuf->base, uCp);
      pstC->uRawLen += uCp;
    }
  }
  if (NULL != pstBuf->base)
    dm_free_tag(pstBuf->base);
  if (nRead < 0)
    cli_finish(pstC, (DM_EOF == nRead) ? DM_OK : DM_IO);
}

static void cli_on_write(dm_io dm_write_st *pstW, dm_in int iStatus)
{
  http_cli_st *pstC = (http_cli_st *)pstW->data;
  if (0 != iStatus)
    cli_finish(pstC, DM_IO);
}

static void cli_on_connect(dm_io dm_connect_st *pstReq, dm_in int iStatus)
{
  http_cli_st *pstC = (http_cli_st *)pstReq->data;
  dm_buf_st stBuf;
  if (0 != iStatus)
  {
    cli_finish(pstC, DM_IO);
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, cli_on_alloc, cli_on_read);
  stBuf = dm_buf_init(pstC->pcReq, (unsigned int)pstC->uReqLen);
  pstC->stWrite.data = pstC;
  (void)dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stBuf, 1u, cli_on_write);
}

static void cli_on_timeout(dm_io dm_timer_st *pstT)
{
  cli_finish((http_cli_st *)pstT->data, DM_TIMEOUT);
}

static int http_post_mcp(dm_in uint16 u16Port, dm_in const char *pcTok, dm_in const char *pcBody,
                         dm_in const char *pcAutoActionOpt, dm_out int *piHttpOut,
                         dm_out char *pcRespOut, dm_in size_t uRespCap)
{
  http_cli_st stC;
  dm_timer_st stAnsT;
  struct sockaddr_in stAddr;
  size_t uBodyLen = strlen(pcBody);
  size_t uReqCap = uBodyLen + 512u;
  int iRc = DM_OK;

  memset(&stC, 0, sizeof(stC));
  memset(&g_stAns, 0, sizeof(g_stAns));
  g_stAns.pcAction = pcAutoActionOpt;
  stC.pcReq = (char *)dm_malloc_tag(uReqCap, BF_MEM_TAG_HTTP);
  if (NULL == stC.pcReq)
    return DM_ALLOC;
  stC.uReqLen = (size_t)snprintf(
      stC.pcReq, uReqCap,
      "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nAuthorization: Bearer %s\r\n"
      "Content-Type: application/json\r\nConnection: close\r\nContent-Length: %zu\r\n\r\n%s",
      (unsigned)u16Port, pcTok, uBodyLen, pcBody);

  (void)dm_tcp_init(dm_default_loop(), &stC.stTcp);
  stC.stTcp.data = &stC;
  (void)dm_timer_init(dm_default_loop(), &stC.stTimer);
  stC.stTimer.data = &stC;
  (void)dm_timer_start(&stC.stTimer, cli_on_timeout, 5000u, 0u);
  (void)dm_timer_init(dm_default_loop(), &stAnsT);
  (void)dm_timer_start(&stAnsT, on_ans_tick, 20u, 15u);

  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  stC.stConn.data = &stC;
  (void)dm_tcp_connect(&stC.stConn, &stC.stTcp, (const struct sockaddr *)&stAddr, cli_on_connect);
  while (DM_FALSE == stC.bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  (void)dm_timer_stop(&stAnsT);
  dm_close((dm_handle_st *)&stAnsT, cli_on_close);
  pump_loop_ms(30u);

  *piHttpOut = stC.iHttpStatus;
  if ((NULL != pcRespOut) && (uRespCap > 0u))
    bf_str_copy(pcRespOut, uRespCap, stC.acBody);
  iRc = stC.iErr;
  dm_free_tag(stC.pcReq);
  return iRc;
}

static int run_cases(dm_in uint16 u16Port, dm_in uint32 u32TermID, dm_in const char *pcTokDir,
                     dm_in const char *pcTokA, dm_in const char *pcTokB, dm_in const char *pcRefA,
                     dm_in const char *pcRefB, dm_out char *pcResp, dm_in size_t uRespCap)
{
  char acReq[1024];
  char acGrantID[65];
  bf_sec_vault_grant_st astG[16];
  bf_sec_vault_grant_st stPeek;
  uint32 u32Cnt = 0u;
  int iHttp = 0;

  /* 1. Role-agnostic tools/list (Worker mask=0 & Director mask=3 both see pre-request tool;
   *    Director with legacy mask=3 STILL requires approval — zero static role bypass!) */
  ASSERT_EQ(http_post_mcp(u16Port, pcTokA,
                          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}", NULL, &iHttp,
                          pcResp, uRespCap),
            DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_TRUE(NULL != strstr(pcResp, "\"botflow_sec_vault_request_access\""));
  ASSERT_TRUE(NULL != strstr(pcResp, "\"botflow_tool_term_write_secret\""));
  ASSERT_TRUE(NULL != strstr(pcResp, "\"botflow_browser_autofill\""));

  snprintf(acReq, sizeof(acReq),
           "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
           "\"params\":{\"name\":\"botflow_tool_term_write_secret\","
           "\"arguments\":{\"term_id\":%u,\"ref_id\":\"%s\"}}}",
           (unsigned)u32TermID, pcRefA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokDir, acReq, "deny", &iHttp, pcResp, uRespCap), DM_OK);
  ASSERT_EQ(iHttp, 403);
  ASSERT_EQ(g_stAns.u32Answered, 1u);
  ASSERT_TRUE(NULL != strstr(g_stAns.acLastDetail, "\"lease_ttl_sec\":1800"));
  ASSERT_TRUE(NULL != strstr(g_stAns.acLastDetail, "\"allow_30m\""));
  printf("  [PASS] Case 1: Role-agnostic & zero static vault_fill_mask=3 bypass\n");

  /* 2. First use -> allow_30m grants 30m lease -> reuse within 30m auto-passes (0 popup)
   *    -> cross-Bot (WorkerB) & cross-Ref (RefB) still prompt! */
  ASSERT_EQ(http_post_mcp(u16Port, pcTokA, acReq, "allow_30m", &iHttp, pcResp, uRespCap), DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_EQ(g_stAns.u32Answered, 1u);
  ASSERT_TRUE(NULL == strstr(pcResp, g_pcSecretA));

  /* 2nd & 3rd calls within 30m: NO auto-answer handler -> must auto-pass 0-popup! */
  ASSERT_EQ(http_post_mcp(u16Port, pcTokA, acReq, NULL, &iHttp, pcResp, uRespCap), DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_TRUE(NULL == strstr(pcResp, g_pcSecretA));

  /* Cross-Bot isolation: WorkerB has no lease -> prompts & deny=403 */
  ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, "deny", &iHttp, pcResp, uRespCap), DM_OK);
  ASSERT_EQ(iHttp, 403);
  ASSERT_EQ(g_stAns.u32Answered, 1u);

  /* Cross-Ref isolation: WorkerA requesting RefB -> prompts & deny=403 */
  snprintf(acReq, sizeof(acReq),
           "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\","
           "\"params\":{\"name\":\"botflow_tool_term_write_secret\","
           "\"arguments\":{\"term_id\":%u,\"ref_id\":\"%s\"}}}",
           (unsigned)u32TermID, pcRefB);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokA, acReq, "deny", &iHttp, pcResp, uRespCap), DM_OK);
  ASSERT_EQ(iHttp, 403);
  ASSERT_EQ(g_stAns.u32Answered, 1u);
  printf("  [PASS] Case 2: First use -> allow_30m -> 0-popup reuse + cross-Bot/Ref isolation\n");

  /* 3. Deterministic 30m (1800000ms) boundary + live HTTP MCP expiry re-prompt */
  ASSERT_EQ(gate_vault_grant_list(pcRefA, g_stE.i64WorkerA, DM_FALSE, astG, 16u, &u32Cnt), DM_OK);
  ASSERT_EQ(u32Cnt, 1u);
  ASSERT_EQ(strcmp(astG[0].acMode, "lease"), 0);
  ASSERT_TRUE(astG[0].i64ExpiresMs >= astG[0].i64CreatedMs + BF_VAULT_LEASE_TTL_MS - 1000);
  ASSERT_TRUE(astG[0].i64ExpiresMs <= astG[0].i64CreatedMs + BF_VAULT_LEASE_TTL_MS + 1000);

  /* 1ms before expiry -> ACTIVE; exact expiry & 1ms after -> EXPIRED! */
  ASSERT_EQ(gate_vault_grant_peek_lease(pcRefA, g_stE.i64WorkerA, NULL, NULL, "term_secret", "*",
                                        astG[0].i64ExpiresMs - 1, &stPeek),
            DM_TRUE);
  ASSERT_EQ(gate_vault_grant_check_consume(pcRefA, g_stE.i64WorkerA, NULL, NULL, "term_secret", "*",
                                           astG[0].i64ExpiresMs - 1, acGrantID, sizeof(acGrantID)),
            DM_TRUE);
  ASSERT_EQ(gate_vault_grant_peek_lease(pcRefA, g_stE.i64WorkerA, NULL, NULL, "term_secret", "*",
                                        astG[0].i64ExpiresMs, &stPeek),
            DM_FALSE);
  ASSERT_EQ(gate_vault_grant_check_consume(pcRefA, g_stE.i64WorkerA, NULL, NULL, "term_secret", "*",
                                           astG[0].i64ExpiresMs, NULL, 0u),
            DM_FALSE);
  ASSERT_EQ(gate_vault_grant_check_consume(pcRefA, g_stE.i64WorkerA, NULL, NULL, "term_secret", "*",
                                           astG[0].i64ExpiresMs + 1, NULL, 0u),
            DM_FALSE);

  /* Live HTTP MCP short-expiry test on WorkerB + RefB: valid -> wait expiry -> re-prompts! */
  {
    int64 i64ShortExp = bf_now_utc_ms() + 60;
    snprintf(acReq, sizeof(acReq),
             "{\"ref_id\":\"%s\",\"bot_id\":%lld,\"usage_kind\":\"*\",\"scope_pattern\":\"*\","
             "\"mode\":\"lease\",\"expires_ms\":%lld}",
             pcRefB, (long long)g_stE.i64WorkerB, (long long)i64ShortExp);
    ASSERT_EQ(call_local_rpc(BF_RPC_SEC_VAULT_GRANT_SET, acReq), DM_OK);
    ASSERT_TRUE(NULL != strstr(g_stE.acRpcResp, "\"mode\":\"lease\""));

    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_tool_term_write_secret\","
             "\"arguments\":{\"term_id\":%u,\"ref_id\":\"%s\"}}}",
             (unsigned)u32TermID, pcRefB);
    ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, NULL, &iHttp, pcResp, uRespCap), DM_OK);
    ASSERT_EQ(iHttp, 200);

    pump_loop_ms(80u);
    /* Expired lease hidden by default in 4620, visible with include_expired=true */
    ASSERT_EQ(call_local_rpc(BF_RPC_SEC_VAULT_GRANT_LIST, "{\"include_expired\":false}"), DM_OK);
    ASSERT_TRUE(NULL != strstr(g_stE.acRpcResp, "\"default_lease_ttl_sec\":1800"));
    ASSERT_TRUE(NULL != strstr(g_stE.acRpcResp, "\"role_agnostic\":true"));
    ASSERT_EQ(call_local_rpc(BF_RPC_SEC_VAULT_GRANT_LIST, "{\"include_expired\":true}"), DM_OK);
    ASSERT_TRUE(NULL != strstr(g_stE.acRpcResp, "\"expired\":true"));

    /* Next real HTTP MCP call MUST trigger fresh approval after expiry! */
    ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, "deny", &iHttp, pcResp, uRespCap), DM_OK);
    ASSERT_EQ(iHttp, 403);
    ASSERT_EQ(g_stAns.u32Answered, 1u);
  }
  printf("  [PASS] Case 3: Deterministic 30m boundary (T+1799999 vs T+1800000) + live expiry\n");

  /* 4. Pre-request via botflow_sec_vault_request_access before tool use + 0-popup reuse + revoke */
  snprintf(acReq, sizeof(acReq),
           "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/call\","
           "\"params\":{\"name\":\"botflow_sec_vault_request_access\","
           "\"arguments\":{\"ref_id\":\"%s\",\"reason\":\"pre-auth before deploy\"}}}",
           pcRefB);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, "allow_30m", &iHttp, pcResp, uRespCap), DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_EQ(g_stAns.u32Answered, 1u);
  ASSERT_TRUE(NULL != strstr(g_stAns.acLastDetail, "\"pre_request\":true"));
  ASSERT_TRUE(NULL != strstr(g_stAns.acLastDetail, "pre-auth before deploy"));
  ASSERT_TRUE(NULL != strstr(pcResp, "\\\"granted\\\":true"));
  ASSERT_TRUE(NULL != strstr(pcResp, "\\\"reused\\\":false"));
  ASSERT_TRUE(NULL == strstr(pcResp, g_pcSecretB));

  /* 2nd pre-request within 30m reuses active lease immediately with 0 popup */
  ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, NULL, &iHttp, pcResp, uRespCap), DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_TRUE(NULL != strstr(pcResp, "\\\"reused\\\":true"));

  /* Tool use after pre-request auto-passes with 0 popup & 0 plaintext */
  snprintf(acReq, sizeof(acReq),
           "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\","
           "\"params\":{\"name\":\"botflow_tool_term_write_secret\","
           "\"arguments\":{\"term_id\":%u,\"ref_id\":\"%s\"}}}",
           (unsigned)u32TermID, pcRefB);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, NULL, &iHttp, pcResp, uRespCap), DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_TRUE(NULL == strstr(pcResp, g_pcSecretB));

  /* Human Settings 4621 default pre-grant (no usage_kind/mode/ttl_sec -> defaults lease 30m *) */
  snprintf(acReq, sizeof(acReq), "{\"ref_id\":\"%s\",\"bot_id\":%lld}", pcRefB,
           (long long)g_stE.i64DirBot);
  ASSERT_EQ(call_local_rpc(BF_RPC_SEC_VAULT_GRANT_SET, acReq), DM_OK);
  ASSERT_TRUE(NULL != strstr(g_stE.acRpcResp, "\"lease_ttl_sec\":1800"));
  snprintf(acReq, sizeof(acReq),
           "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"tools/call\","
           "\"params\":{\"name\":\"botflow_tool_term_write_secret\","
           "\"arguments\":{\"term_id\":%u,\"ref_id\":\"%s\"}}}",
           (unsigned)u32TermID, pcRefB);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokDir, acReq, NULL, &iHttp, pcResp, uRespCap), DM_OK);
  ASSERT_EQ(iHttp, 200);
  printf("  [PASS] Case 4: Pre-request MCP + Settings 4621 30m lease before tool use\n");

  /* 5. D1: Enforce max 1800s from original approval across Settings 4621, pending once,
   *    upgrade/reload, shorter TTL preservation, effective response consistency & 4622 revoke */
  {
    int64 i64Now = bf_now_utc_ms();
    int64 i64RespExp = 0;
    int64 i64RespTtl = 0;
    char acLongId[65];
    char acShortId[65];
    char acOnceId[65];
    dm_json_doc_t *pstD = NULL;

    /* 5a. Settings 4621 excess ttl_sec=7200 -> clamped to <= now+1800000 & lease_ttl_sec==1800 */
    snprintf(acReq, sizeof(acReq),
             "{\"ref_id\":\"%s\",\"bot_id\":%lld,\"mode\":\"lease\",\"ttl_sec\":7200}", pcRefA,
             (long long)g_stE.i64WorkerB);
    ASSERT_EQ(call_local_rpc(BF_RPC_SEC_VAULT_GRANT_SET, acReq), DM_OK);
    pstD = dm_json_read(g_stE.acRpcResp, strlen(g_stE.acRpcResp), 0u, NULL);
    ASSERT_TRUE(NULL != pstD);
    bf_str_copy(acLongId, sizeof(acLongId), dm_json_str(dm_json_doc_root(pstD), "/grant_id", ""));
    i64RespExp = dm_json_int(dm_json_doc_root(pstD), "/expires_ms", 0);
    i64RespTtl = dm_json_int(dm_json_doc_root(pstD), "/lease_ttl_sec", 0);
    dm_json_doc_free(pstD);
    ASSERT_EQ(i64RespTtl, 1800);
    ASSERT_TRUE(i64RespExp <= bf_now_utc_ms() + BF_VAULT_LEASE_TTL_MS);
    ASSERT_EQ(gate_vault_grant_peek_lease(pcRefA, g_stE.i64WorkerB, NULL, NULL, "term_secret", "*",
                                          i64RespExp - 1, &stPeek),
              DM_TRUE);
    ASSERT_EQ(stPeek.i64ExpiresMs, i64RespExp);
    ASSERT_EQ(gate_vault_grant_peek_lease(pcRefA, g_stE.i64WorkerB, NULL, NULL, "term_secret", "*",
                                          i64RespExp, &stPeek),
              DM_FALSE);
    /* Revoke via 4622 immediately revokes & blocks tool use */
    snprintf(acReq, sizeof(acReq), "{\"grant_id\":\"%s\"}", acLongId);
    ASSERT_EQ(call_local_rpc(BF_RPC_SEC_VAULT_GRANT_REVOKE, acReq), DM_OK);
    ASSERT_EQ(gate_vault_grant_peek_lease(pcRefA, g_stE.i64WorkerB, NULL, NULL, "term_secret", "*",
                                          i64RespExp - 1, &stPeek),
              DM_FALSE);

    /* 5b. Settings 4621 excess explicit expires_ms (+24h) -> clamped to 1800s */
    snprintf(acReq, sizeof(acReq),
             "{\"ref_id\":\"%s\",\"bot_id\":%lld,\"mode\":\"lease\",\"expires_ms\":%lld}", pcRefA,
             (long long)g_stE.i64WorkerB, (long long)(i64Now + 86400000LL));
    ASSERT_EQ(call_local_rpc(BF_RPC_SEC_VAULT_GRANT_SET, acReq), DM_OK);
    pstD = dm_json_read(g_stE.acRpcResp, strlen(g_stE.acRpcResp), 0u, NULL);
    ASSERT_TRUE(NULL != pstD);
    bf_str_copy(acLongId, sizeof(acLongId), dm_json_str(dm_json_doc_root(pstD), "/grant_id", ""));
    i64RespExp = dm_json_int(dm_json_doc_root(pstD), "/expires_ms", 0);
    i64RespTtl = dm_json_int(dm_json_doc_root(pstD), "/lease_ttl_sec", 0);
    dm_json_doc_free(pstD);
    ASSERT_EQ(i64RespTtl, 1800);
    ASSERT_TRUE(i64RespExp <= bf_now_utc_ms() + BF_VAULT_LEASE_TTL_MS);
    snprintf(acReq, sizeof(acReq), "{\"grant_id\":\"%s\"}", acLongId);
    ASSERT_EQ(call_local_rpc(BF_RPC_SEC_VAULT_GRANT_REVOKE, acReq), DM_OK);

    /* 5c. Settings 4621 shorter ttl_sec=60 -> preserved (~60s) & response lease_ttl_sec==60 */
    snprintf(acReq, sizeof(acReq),
             "{\"ref_id\":\"%s\",\"bot_id\":%lld,\"mode\":\"lease\",\"ttl_sec\":60}", pcRefA,
             (long long)g_stE.i64WorkerB);
    ASSERT_EQ(call_local_rpc(BF_RPC_SEC_VAULT_GRANT_SET, acReq), DM_OK);
    pstD = dm_json_read(g_stE.acRpcResp, strlen(g_stE.acRpcResp), 0u, NULL);
    ASSERT_TRUE(NULL != pstD);
    bf_str_copy(acShortId, sizeof(acShortId), dm_json_str(dm_json_doc_root(pstD), "/grant_id", ""));
    i64RespExp = dm_json_int(dm_json_doc_root(pstD), "/expires_ms", 0);
    i64RespTtl = dm_json_int(dm_json_doc_root(pstD), "/lease_ttl_sec", 0);
    dm_json_doc_free(pstD);
    ASSERT_EQ(i64RespTtl, 60);
    ASSERT_EQ(gate_vault_grant_peek_lease(pcRefA, g_stE.i64WorkerB, NULL, NULL, "term_secret", "*",
                                          i64RespExp - 1, &stPeek),
              DM_TRUE);
    ASSERT_EQ(stPeek.i64ExpiresMs, i64RespExp);
    ASSERT_EQ(gate_vault_grant_peek_lease(pcRefA, g_stE.i64WorkerB, NULL, NULL, "term_secret", "*",
                                          i64RespExp, &stPeek),
              DM_FALSE);
    snprintf(acReq, sizeof(acReq), "{\"grant_id\":\"%s\"}", acShortId);
    ASSERT_EQ(call_local_rpc(BF_RPC_SEC_VAULT_GRANT_REVOKE, acReq), DM_OK);

    /* 5d. Pending one-use grant (4621 mode="once" & pre-request allow_once) capped at 1800s */
    snprintf(acReq, sizeof(acReq), "{\"ref_id\":\"%s\",\"bot_id\":%lld,\"mode\":\"once\"}", pcRefA,
             (long long)g_stE.i64WorkerB);
    ASSERT_EQ(call_local_rpc(BF_RPC_SEC_VAULT_GRANT_SET, acReq), DM_OK);
    pstD = dm_json_read(g_stE.acRpcResp, strlen(g_stE.acRpcResp), 0u, NULL);
    ASSERT_TRUE(NULL != pstD);
    bf_str_copy(acOnceId, sizeof(acOnceId), dm_json_str(dm_json_doc_root(pstD), "/grant_id", ""));
    i64RespExp = dm_json_int(dm_json_doc_root(pstD), "/expires_ms", 0);
    i64RespTtl = dm_json_int(dm_json_doc_root(pstD), "/lease_ttl_sec", 0);
    dm_json_doc_free(pstD);
    ASSERT_TRUE(i64RespExp > 0);
    ASSERT_EQ(i64RespTtl, 1800);
    /* Expired at exact equality -> NOT consumed; valid at expires_ms - 1 -> consumed once */
    ASSERT_EQ(gate_vault_grant_check_consume(pcRefA, g_stE.i64WorkerB, NULL, NULL, "term_secret",
                                             "*", i64RespExp, NULL, 0u),
              DM_FALSE);
    ASSERT_EQ(gate_vault_grant_check_consume(pcRefA, g_stE.i64WorkerB, NULL, NULL, "term_secret",
                                             "*", i64RespExp - 1, acGrantID, sizeof(acGrantID)),
              DM_TRUE);
    ASSERT_EQ(strcmp(acGrantID, acOnceId), 0);
    ASSERT_EQ(gate_vault_grant_check_consume(pcRefA, g_stE.i64WorkerB, NULL, NULL, "term_secret",
                                             "*", i64RespExp - 1, NULL, 0u),
              DM_FALSE);

    /* 5e. Pre-request MCP with allow_once returns non-zero bounded expires_ms */
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":15,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_sec_vault_request_access\","
             "\"arguments\":{\"ref_id\":\"%s\",\"usage_kind\":\"term_secret\"}}}",
             pcRefA);
    ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, "allow_once", &iHttp, pcResp, uRespCap), DM_OK);
    ASSERT_EQ(iHttp, 200);
    ASSERT_TRUE(NULL != strstr(pcResp, "\\\"mode\\\":\\\"once\\\""));
    ASSERT_TRUE(NULL == strstr(pcResp, "\\\"expires_ms\\\":0"));
    ASSERT_EQ(gate_vault_grant_list(pcRefA, g_stE.i64WorkerB, DM_FALSE, astG, 16u, &u32Cnt), DM_OK);
    ASSERT_EQ(u32Cnt, 1u);
    ASSERT_EQ(strcmp(astG[0].acMode, "once"), 0);
    ASSERT_EQ(astG[0].i64ExpiresMs, astG[0].i64CreatedMs + BF_VAULT_LEASE_TTL_MS);
    ASSERT_EQ(gate_vault_grant_revoke(astG[0].acGrantID), DM_OK);
  }
  printf("  [PASS] Case 5: D1 1800s ceiling (4621/shorter TTL/pending once/4622 revoke)\n");

  /* 6. D2: Scoped pre-request preserves usage_kind & scope_pattern through 30m approval,
   *    blocks cross-usage & cross-origin, while retaining default reuse */
  {
    /* GAP-SEC-01: cross-origin browser_autofill grant for RefA (alpha.example.com) MUST fail */
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":19,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_sec_vault_request_access\","
             "\"arguments\":{\"ref_id\":\"%s\",\"usage_kind\":\"browser_autofill\","
             "\"scope_pattern\":\"https://scoped.example.com\",\"reason\":\"cross-origin\"}}}",
             pcRefA);
    ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, "allow_30m", &iHttp, pcResp, uRespCap), DM_OK);
    ASSERT_EQ(iHttp, 403);

    /* WorkerB requests narrow browser_autofill on RefA's matching origin https://alpha.example.com
     */
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":20,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_sec_vault_request_access\","
             "\"arguments\":{\"ref_id\":\"%s\",\"usage_kind\":\"browser_autofill\","
             "\"scope_pattern\":\"https://alpha.example.com\",\"reason\":\"login form\"}}}",
             pcRefA);
    ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, "allow_30m", &iHttp, pcResp, uRespCap), DM_OK);
    ASSERT_EQ(iHttp, 200);
    ASSERT_EQ(g_stAns.u32Answered, 1u);
    ASSERT_TRUE(NULL != strstr(pcResp, "\\\"usage_kind\\\":\\\"browser_autofill\\\""));
    ASSERT_TRUE(NULL != strstr(pcResp, "\\\"scope_pattern\\\":\\\"https://alpha.example.com\\\""));

    /* Stored grant & 4620 list MUST preserve exact narrow usage_kind & scope_pattern */
    ASSERT_EQ(gate_vault_grant_list(pcRefA, g_stE.i64WorkerB, DM_FALSE, astG, 16u, &u32Cnt), DM_OK);
    ASSERT_EQ(u32Cnt, 1u);
    ASSERT_EQ(strcmp(astG[0].acMode, "lease"), 0);
    ASSERT_EQ(strcmp(astG[0].acUsageKind, "browser_autofill"), 0);
    ASSERT_EQ(strcmp(astG[0].acScopePattern, "https://alpha.example.com"), 0);

    /* Same narrow pre-request reuses active lease with 0 popup */
    ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, NULL, &iHttp, pcResp, uRespCap), DM_OK);
    ASSERT_EQ(iHttp, 200);
    ASSERT_TRUE(NULL != strstr(pcResp, "\\\"reused\\\":true"));

    /* Matching browser_autofill origin passes; different origin & term_secret MUST NOT match! */
    ASSERT_EQ(gate_vault_grant_check_consume(pcRefA, g_stE.i64WorkerB, NULL, NULL,
                                             "browser_autofill", "https://alpha.example.com", 0,
                                             acGrantID, sizeof(acGrantID)),
              DM_TRUE);
    ASSERT_EQ(gate_vault_grant_check_consume(pcRefA, g_stE.i64WorkerB, NULL, NULL,
                                             "browser_autofill", "https://evil.example.com", 0,
                                             NULL, 0u),
              DM_FALSE);
    ASSERT_EQ(gate_vault_grant_check_consume(pcRefA, g_stE.i64WorkerB, NULL, NULL, "term_secret",
                                             "*", 0, NULL, 0u),
              DM_FALSE);

    /* Live HTTP MCP term_write_secret on WorkerB + RefA MUST still prompt (not widened!) */
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":21,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_tool_term_write_secret\","
             "\"arguments\":{\"term_id\":%u,\"ref_id\":\"%s\"}}}",
             (unsigned)u32TermID, pcRefA);
    ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, "deny", &iHttp, pcResp, uRespCap), DM_OK);
    ASSERT_EQ(iHttp, 403);
    ASSERT_EQ(g_stAns.u32Answered, 1u);

    /* Broad pre-request (wildcard) does NOT reuse the narrow grant -> prompts */
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":22,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_sec_vault_request_access\","
             "\"arguments\":{\"ref_id\":\"%s\"}}}",
             pcRefA);
    ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, "deny", &iHttp, pcResp, uRespCap), DM_OK);
    ASSERT_EQ(iHttp, 403);
    ASSERT_EQ(g_stAns.u32Answered, 1u);
    ASSERT_EQ(gate_vault_grant_revoke(astG[0].acGrantID), DM_OK);
  }
  printf("  [PASS] Case 6: D2 Scoped pre-request preserved & isolated (browser origin / usage)\n");

  /* 8. D2 R3: Full-path vault_run pre-request preserved & reused on exact executable only
   *    (rejects other exe, same-basename different dir, bare basename); basename & revoke
   *    semantics preserved (0B leak) */
  {
    bool_t bWin = (0 == strcmp(dm_os_platform_tag(), "windows")) ? DM_TRUE : DM_FALSE;
    const char *pcFullExe = (DM_TRUE == bWin) ? "C:/Windows/System32/whoami.exe" : "/usr/bin/true";
    const char *pcBaseExe = (DM_TRUE == bWin) ? "whoami" : "true";
    const char *pcAltDir = (DM_TRUE == bWin) ? "C:/Temp/whoami.exe" : "/tmp/true";
    const char *pcOtherExe = (DM_TRUE == bWin) ? "C:/Windows/System32/hostname.exe" : "/bin/ls";
    char acExpTarget[128];
    char acExpScope[128];
    char acBaseGrantID[65];
    dm_json_doc_t *pstD = NULL;

    snprintf(acExpTarget, sizeof(acExpTarget), "\"target_origin_or_cmd\":\"%s\"", pcFullExe);
    snprintf(acExpScope, sizeof(acExpScope), "\\\"scope_pattern\\\":\\\"%s\\\"", pcFullExe);

    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":30,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_sec_vault_request_access\","
             "\"arguments\":{\"ref_id\":\"%s\",\"usage_kind\":\"vault_run\","
             "\"scope_pattern\":\"%s\",\"reason\":\"scoped full-path exe\"}}}",
             pcRefA, pcFullExe);
    ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, "allow_30m", &iHttp, pcResp, uRespCap), DM_OK);
    ASSERT_EQ(iHttp, 200);
    ASSERT_EQ(g_stAns.u32Answered, 1u);
    ASSERT_TRUE(NULL != strstr(g_stAns.acLastDetail, acExpTarget));
    ASSERT_TRUE(NULL != strstr(pcResp, "\\\"usage_kind\\\":\\\"vault_run\\\""));
    ASSERT_TRUE(NULL != strstr(pcResp, acExpScope));

    ASSERT_EQ(gate_vault_grant_list(pcRefA, g_stE.i64WorkerB, DM_FALSE, astG, 16u, &u32Cnt), DM_OK);
    ASSERT_EQ(u32Cnt, 1u);
    ASSERT_EQ(strcmp(astG[0].acUsageKind, "vault_run"), 0);
    ASSERT_EQ(strcmp(astG[0].acScopePattern, pcFullExe), 0);

    /* Same full-path pre-request reuses (0 popup); bare basename MUST NOT reuse */
    ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, NULL, &iHttp, pcResp, uRespCap), DM_OK);
    ASSERT_EQ(iHttp, 200);
    ASSERT_TRUE(NULL != strstr(pcResp, "\\\"reused\\\":true"));

    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":31,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_sec_vault_request_access\","
             "\"arguments\":{\"ref_id\":\"%s\",\"usage_kind\":\"vault_run\","
             "\"scope_pattern\":\"%s\"}}}",
             pcRefA, pcBaseExe);
    ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, "deny", &iHttp, pcResp, uRespCap), DM_OK);
    ASSERT_EQ(iHttp, 403);
    ASSERT_EQ(g_stAns.u32Answered, 1u);

    /* Live MCP botflow_sec_vault_run on exact full path reuses grant with 0 popup */
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":32,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_sec_vault_run\","
             "\"arguments\":{\"ref_id\":\"%s\",\"exe\":\"%s\"}}}",
             pcRefA, pcFullExe);
    ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, NULL, &iHttp, pcResp, uRespCap), DM_OK);
    ASSERT_EQ(iHttp, 200);
    ASSERT_TRUE(NULL == strstr(pcResp, g_pcSecretA));

    /* Different exe, same-basename different dir, & bare basename MUST prompt */
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":33,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_sec_vault_run\","
             "\"arguments\":{\"ref_id\":\"%s\",\"exe\":\"%s\"}}}",
             pcRefA, pcOtherExe);
    ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, "deny", &iHttp, pcResp, uRespCap), DM_OK);
    ASSERT_EQ(iHttp, 403);
    ASSERT_EQ(g_stAns.u32Answered, 1u);

    snprintf(acExpTarget, sizeof(acExpTarget), "\"target_origin_or_cmd\":\"%s\"", pcAltDir);
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":34,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_sec_vault_run\","
             "\"arguments\":{\"ref_id\":\"%s\",\"exe\":\"%s\"}}}",
             pcRefA, pcAltDir);
    ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, "deny", &iHttp, pcResp, uRespCap), DM_OK);
    ASSERT_EQ(iHttp, 403);
    ASSERT_EQ(g_stAns.u32Answered, 1u);
    ASSERT_TRUE(NULL != strstr(g_stAns.acLastDetail, acExpTarget));

    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":35,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_sec_vault_run\","
             "\"arguments\":{\"ref_id\":\"%s\",\"exe\":\"%s\"}}}",
             pcRefA, pcBaseExe);
    ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, "deny", &iHttp, pcResp, uRespCap), DM_OK);
    ASSERT_EQ(iHttp, 403);
    ASSERT_EQ(g_stAns.u32Answered, 1u);

    /* Revoke full-path grant via 4622 -> live vault_run on exact full path now prompts */
    snprintf(acReq, sizeof(acReq), "{\"grant_id\":\"%s\"}", astG[0].acGrantID);
    ASSERT_EQ(call_local_rpc(BF_RPC_SEC_VAULT_GRANT_REVOKE, acReq), DM_OK);
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":36,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_sec_vault_run\","
             "\"arguments\":{\"ref_id\":\"%s\",\"exe\":\"%s\"}}}",
             pcRefA, pcFullExe);
    ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, "deny", &iHttp, pcResp, uRespCap), DM_OK);
    ASSERT_EQ(iHttp, 403);
    ASSERT_EQ(g_stAns.u32Answered, 1u);

    /* Existing basename semantics still match full path and reject different exe */
    snprintf(acReq, sizeof(acReq),
             "{\"ref_id\":\"%s\",\"bot_id\":%lld,\"usage_kind\":\"vault_run\","
             "\"scope_pattern\":\"%s\",\"mode\":\"lease\"}",
             pcRefA, (long long)g_stE.i64WorkerB, pcBaseExe);
    ASSERT_EQ(call_local_rpc(BF_RPC_SEC_VAULT_GRANT_SET, acReq), DM_OK);
    pstD = dm_json_read(g_stE.acRpcResp, strlen(g_stE.acRpcResp), 0u, NULL);
    ASSERT_TRUE(NULL != pstD);
    bf_str_copy(acBaseGrantID, sizeof(acBaseGrantID),
                dm_json_str(dm_json_doc_root(pstD), "/grant_id", ""));
    dm_json_doc_free(pstD);

    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":37,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_sec_vault_run\","
             "\"arguments\":{\"ref_id\":\"%s\",\"exe\":\"%s\"}}}",
             pcRefA, pcFullExe);
    ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, NULL, &iHttp, pcResp, uRespCap), DM_OK);
    ASSERT_EQ(iHttp, 200);

    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":38,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_sec_vault_run\","
             "\"arguments\":{\"ref_id\":\"%s\",\"exe\":\"%s\"}}}",
             pcRefA, pcOtherExe);
    ASSERT_EQ(http_post_mcp(u16Port, pcTokB, acReq, "deny", &iHttp, pcResp, uRespCap), DM_OK);
    ASSERT_EQ(iHttp, 403);
    ASSERT_EQ(g_stAns.u32Answered, 1u);
    ASSERT_EQ(gate_vault_grant_revoke(acBaseGrantID), DM_OK);
  }
  printf("  [PASS] Case 8: D2 R3 Full-path exact reuse vs alt-dir/other/basename\n");
  return 0;
}

typedef struct reload_seed_ctx
{
  const char *pcRefA;
  int64 i64BotID;
  int64 i64CreatedRecent;
  int64 i64CreatedOverdue;
  int64 i64CreatedLong;
  int iRc;
  bool_t bDone;
} reload_seed_ctx_st;

static int reload_seed_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  reload_seed_ctx_st *pstC = (reload_seed_ctx_st *)pvUser;
  char acSql[512];
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK == iRc)
  {
    /* 1) Historical permanent grant from 10m ago -> reloads as lease ending at created+1800s */
    snprintf(acSql, sizeof(acSql),
             "INSERT INTO sec_vault_grant(grant_id,ref_id,bot_id,caller_device_id,"
             "target_device_id,usage_kind,scope_pattern,mode,expires_ms,created_ms,revoked_ms) "
             "VALUES('vg_upg_10m','%s',%lld,'*','dev_vlease','*','*','always',0,%lld,0);",
             pstC->pcRefA, (long long)pstC->i64BotID, (long long)pstC->i64CreatedRecent);
    iRc = dm_db_exec(pstDb, acSql);
  }
  if (DM_OK == iRc)
  {
    /* 2) Historical permanent grant from >=30m ago -> retired on upgrade reload */
    snprintf(
        acSql, sizeof(acSql),
        "INSERT INTO sec_vault_grant(grant_id,ref_id,bot_id,caller_device_id,"
        "target_device_id,usage_kind,scope_pattern,mode,expires_ms,created_ms,revoked_ms) "
        "VALUES('vg_upg_30m_old','%s',%lld,'*','dev_vlease','term_secret','*','always',0,%lld,0);",
        pstC->pcRefA, (long long)(pstC->i64BotID + 100), (long long)pstC->i64CreatedOverdue);
    iRc = dm_db_exec(pstDb, acSql);
  }
  if (DM_OK == iRc)
  {
    /* 3) Stored grant with +24h expires_ms from 5m ago -> clamped on reload to created+1800s */
    snprintf(
        acSql, sizeof(acSql),
        "INSERT INTO sec_vault_grant(grant_id,ref_id,bot_id,caller_device_id,"
        "target_device_id,usage_kind,scope_pattern,mode,expires_ms,created_ms,revoked_ms) "
        "VALUES('vg_upg_24h','%s',%lld,'*','dev_vlease','vault_run','deploy','lease',%lld,%lld,0);",
        pstC->pcRefA, (long long)(pstC->i64BotID + 200),
        (long long)(pstC->i64CreatedLong + 86400000LL), (long long)pstC->i64CreatedLong);
    iRc = dm_db_exec(pstDb, acSql);
  }
  if (DM_OK == iRc)
    iRc = dm_db_commit(pstDb);
  else
    dm_db_rollback(pstDb);

  if (DM_OK == iRc)
  {
    sec__vault_grant_fini();
    iRc = sec__vault_grant_init(pstDb);
  }
  pstC->iRc = iRc;
  pstC->bDone = DM_TRUE;
  return iRc;
}

static void reload_seed_done(dm_in int iRc, dm_io void *pvUser)
{
  reload_seed_ctx_st *pstC = (reload_seed_ctx_st *)pvUser;
  if (DM_OK != iRc)
    pstC->iRc = iRc;
  pstC->bDone = DM_TRUE;
}

static int run_upgrade_reload_case(dm_in const char *pcRefA)
{
  reload_seed_ctx_st stR;
  bf_sec_vault_grant_st astG[16];
  bf_sec_vault_grant_st stPeek;
  uint32 u32Cnt = 0u;
  int64 i64Now = bf_now_utc_ms();
  int iG = 0;

  memset(&stR, 0, sizeof(stR));
  stR.pcRefA = pcRefA;
  stR.i64BotID = 9001;
  stR.i64CreatedRecent = i64Now - 600000LL;   /* 10m ago */
  stR.i64CreatedOverdue = i64Now - 1800000LL; /* exact 30m ago */
  stR.i64CreatedLong = i64Now - 300000LL;     /* 5m ago */

  ASSERT_EQ(dm_db_submit(reload_seed_job, reload_seed_done, &stR), DM_OK);
  while ((DM_FALSE == stR.bDone) && (iG < 200))
  {
    pump_loop_ms(10u);
    iG++;
  }
  ASSERT_EQ(stR.bDone, DM_TRUE);
  ASSERT_EQ(stR.iRc, DM_OK);

  /* 1) 10m-old legacy 'always' reloaded as 'lease' expiring at exact created+1800000 */
  ASSERT_EQ(gate_vault_grant_list(pcRefA, stR.i64BotID, DM_FALSE, astG, 16u, &u32Cnt), DM_OK);
  ASSERT_EQ(u32Cnt, 1u);
  ASSERT_EQ(strcmp(astG[0].acGrantID, "vg_upg_10m"), 0);
  ASSERT_EQ(strcmp(astG[0].acMode, "lease"), 0);
  ASSERT_EQ(astG[0].i64ExpiresMs, stR.i64CreatedRecent + BF_VAULT_LEASE_TTL_MS);
  ASSERT_EQ(gate_vault_grant_peek_lease(pcRefA, stR.i64BotID, NULL, NULL, "term_secret", "*",
                                        stR.i64CreatedRecent + BF_VAULT_LEASE_TTL_MS - 1, &stPeek),
            DM_TRUE);
  ASSERT_EQ(gate_vault_grant_peek_lease(pcRefA, stR.i64BotID, NULL, NULL, "term_secret", "*",
                                        stR.i64CreatedRecent + BF_VAULT_LEASE_TTL_MS, &stPeek),
            DM_FALSE);

  /* 2) >=30m-old legacy 'always' retired on reload */
  ASSERT_EQ(gate_vault_grant_list(pcRefA, stR.i64BotID + 100, DM_FALSE, astG, 16u, &u32Cnt), DM_OK);
  ASSERT_EQ(u32Cnt, 0u);
  ASSERT_EQ(gate_vault_grant_check_consume(pcRefA, stR.i64BotID + 100, NULL, NULL, "term_secret",
                                           "*", i64Now, NULL, 0u),
            DM_FALSE);

  /* 3) +24h stored expires_ms clamped on reload to created+1800000 */
  ASSERT_EQ(gate_vault_grant_list(pcRefA, stR.i64BotID + 200, DM_FALSE, astG, 16u, &u32Cnt), DM_OK);
  ASSERT_EQ(u32Cnt, 1u);
  ASSERT_EQ(strcmp(astG[0].acGrantID, "vg_upg_24h"), 0);
  ASSERT_EQ(astG[0].i64ExpiresMs, stR.i64CreatedLong + BF_VAULT_LEASE_TTL_MS);
  ASSERT_EQ(gate_vault_grant_peek_lease(pcRefA, stR.i64BotID + 200, NULL, NULL, "vault_run",
                                        "deploy", stR.i64CreatedLong + BF_VAULT_LEASE_TTL_MS,
                                        &stPeek),
            DM_FALSE);
  printf(
      "  [PASS] Case 7: D1 Upgrade/reload normalizes from original created_ms & retires >=30m\n");
  return 0;
}

int main(void)
{
  char acDir[256], acDb[320], acWork[320];
  char acTokDir[128], acTokA[128], acTokB[128];
  char acRefA[65], acRefB[65];
  char *pcResp = NULL;
  bf_svc_sec_hooks_st stSec;
  bf_biz_workspace_hooks_st stWs;
  bf_biz_chat_hooks_st stChat;
  bf_biz_tool_opt_st stTool;
  bf_biz_cluster_opt_st stCl;
  bf_api_local_rpc_opt_st stRpc;
  bf_api_mcp_opt_st stMcp;
  bf_tool_term_open_req_st stTReq;
  bf_tool_term_info_st stTInfo;
  uint16 u16Port = 0u;
  int iTry = 0;
  int iRc = DM_OK;
  size_t uLeaked = 0u;

  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_log_set_console(0);
  memset(&g_stE, 0, sizeof(g_stE));
  g_stE.u64MonoMs = 100000ull;

  dm_set_init_phase(DM_TRUE);
  {
    char acTmp[192];
    size_t uTmpLen = sizeof(acTmp);
    memset(acTmp, 0, sizeof(acTmp));
    if ((0 != dm_os_tmpdir(acTmp, &uTmpLen)) || ('\0' == acTmp[0]))
      snprintf(acTmp, sizeof(acTmp), "/tmp");
    snprintf(acDir, sizeof(acDir), "%s/bf_vlease30m_%llu", acTmp, (unsigned long long)dm_hrtime());
  }
  snprintf(acWork, sizeof(acWork), "%s/ws", acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acWork, 0700), DM_OK);
  snprintf(acDb, sizeof(acDb), "%s/core.db", acDir);

  ASSERT_EQ(dm_link_init(), DM_OK);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_proc_init(NULL), DM_OK);

  memset(&stSec, 0, sizeof(stSec));
  stSec.pcDataDir = acDir;
  stSec.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ(bf_svc_sec_init(&stSec), DM_OK);
  ASSERT_EQ(bf_test_vault_unlock(acDir), DM_OK);
  bf_svc_sec_set_local_device_id("dev_vlease");

  memset(&stWs, 0, sizeof(stWs));
  stWs.pcLocalDeviceID = "dev_vlease";
  stWs.pcLocalOs = dm_os_platform_tag();
  stWs.pcBackupDir = acDir;
  ASSERT_EQ(bf_biz_workspace_init(&stWs), DM_OK);

  memset(&stChat, 0, sizeof(stChat));
  stChat.pcLocalDeviceID = "dev_vlease";
  stChat.pfIsManagerBot = hook_is_manager;
  ASSERT_EQ(bf_biz_chat_init(&stChat), DM_OK);
  ASSERT_EQ(bf_biz_task_init(NULL), DM_OK);

  memset(&stTool, 0, sizeof(stTool));
  stTool.pcDataDir = acDir;
  ASSERT_EQ(bf_biz_tool_init(&stTool), DM_OK);
  ASSERT_EQ(bf_biz_tool_migrate_db(dm_db_init_handle()), DM_OK);

  memset(&stCl, 0, sizeof(stCl));
  stCl.pcLocalDeviceID = "dev_vlease";
  stCl.pcLocalName = "MacMini";
  stCl.pcLocalOs = dm_os_platform_tag();
  stCl.pcLocalFormFactor = "desktop";
  stCl.u32LocalRoleTier = 20u;
  stCl.pcLocalHarnessesJson = "[{\"vendor\":\"agy\",\"enabled\":true,\"status\":\"ok\"}]";
  stCl.eInitialRole = BF_CROLE_PRIMARY;
  ASSERT_EQ(bf_biz_cluster_init(&stCl), DM_OK);

  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.pcLocalDeviceID = "dev_vlease";
  stRpc.pcDataDir = acDir;
  ASSERT_EQ(bf_api_local_rpc_init(&stRpc), DM_OK);
  dm_set_init_phase(DM_FALSE);

  {
    bf_ws_proj_create_req_st stPR;
    memset(&stPR, 0, sizeof(stPR));
    stPR.pcName = "VaultLease30mProj";
    stPR.pcWorkDir = acWork;
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_ws_proj_create(&stPR, on_proj_created, NULL), DM_OK);
    wait_async();
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    g_stE.i64ProjID = g_stE.i64AsyncID;
  }
  ASSERT_EQ(create_bot(g_stE.i64ProjID, "DirectorMask3", BF_VAULT_FILL_ALL, &g_stE.i64DirBot), 0);
  ASSERT_EQ(create_bot(g_stE.i64ProjID, "WorkerA", 0u, &g_stE.i64WorkerA), 0);
  ASSERT_EQ(create_bot(g_stE.i64ProjID, "WorkerB", 0u, &g_stE.i64WorkerB), 0);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjID, g_stE.i64DirBot, acTokDir, sizeof(acTokDir)), DM_OK);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjID, g_stE.i64WorkerA, acTokA, sizeof(acTokA)), DM_OK);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjID, g_stE.i64WorkerB, acTokB, sizeof(acTokB)), DM_OK);

  {
    char acPay[256];
    snprintf(acPay, sizeof(acPay),
             "{\"scope\":\"https://alpha.example.com\",\"username\":\"uA\",\"secret\":\"%s\"}",
             g_pcSecretA);
    ASSERT_EQ(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)acPay, strlen(acPay), acRefA,
                                      sizeof(acRefA)),
              DM_OK);
    snprintf(acPay, sizeof(acPay),
             "{\"scope\":\"https://beta.example.com\",\"username\":\"uB\",\"secret\":\"%s\"}",
             g_pcSecretB);
    ASSERT_EQ(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)acPay, strlen(acPay), acRefB,
                                      sizeof(acRefB)),
              DM_OK);
  }

  for (iTry = 0; iTry < 16; iTry++)
  {
    u16Port = (uint16)(32000u + (uint16)((dm_hrtime() + (uint64)iTry * 47ull) % 10000ull));
    memset(&stMcp, 0, sizeof(stMcp));
    stMcp.u16Port = u16Port;
    stMcp.u32RateLimitPerSec = 200u;
    stMcp.pfIsManagerBot = hook_is_manager;
    stMcp.pfNowMonoMs = hook_mono_ms;
    iRc = bf_api_mcp_start(&stMcp);
    if (DM_OK == iRc)
      break;
  }
  ASSERT_EQ(iRc, DM_OK);

  memset(&stTReq, 0, sizeof(stTReq));
  memset(&stTInfo, 0, sizeof(stTInfo));
  stTReq.i64ProjID = g_stE.i64ProjID;
  stTReq.pcProgram = (0 == strcmp(dm_os_platform_tag(), "windows")) ? "cmd.exe" : "/bin/cat";
  stTReq.pcCwd = acWork;
  stTReq.u16Cols = 80u;
  stTReq.u16Rows = 24u;
  stTReq.bPty = DM_TRUE;
  ASSERT_EQ(bf_biz_tool_term_open(&stTReq, &stTInfo), DM_OK);

  pcResp = (char *)dm_malloc_tag(65536u, BF_MEM_TAG_HTTP);
  ASSERT_TRUE(NULL != pcResp);

  printf("[TEST] test_bf_vault_lease_30m start\n");
  ASSERT_EQ(run_cases(u16Port, stTInfo.u32TermID, acTokDir, acTokA, acTokB, acRefA, acRefB, pcResp,
                      65536u),
            0);
  ASSERT_EQ(run_upgrade_reload_case(acRefA), 0);

  dm_free_tag(pcResp);
  (void)bf_biz_tool_term_close(stTInfo.u32TermID);
  bf_api_mcp_stop();
  pump_loop_ms(60u);
  bf_api_local_rpc_fini();
  bf_svc_proc_fini();
  pump_loop_ms(30u);
  bf_biz_cluster_fini();
  bf_biz_tool_fini();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
  bf_test_vault_fini();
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
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
    dm_mem_dump();
  ASSERT_EQ(uLeaked, 0u);
  printf("ALL S1226-200321 VAULT 30M LEASE TESTS PASSED (leaked=0B)\n");
  return 0;
}
