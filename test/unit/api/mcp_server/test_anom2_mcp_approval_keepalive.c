/**
 ******************************************************************************
 * @file    test_anom2_mcp_approval_keepalive.c
 * @brief   ANOM-2 确定性 L1 单元测试：
 *          - TC-A2-01: 纯 JSON 客户端突破 Slowloris 头部超时（3x 头部超时 0 EOF）+
 *                      审批通过返回 200 + 同一 Keep-Alive 连接复用第 2 个 ping 请求；
 *          - TC-A2-02: MCP Streamable HTTP SSE 保活（: approval_pending + >=2 帧
 *                      : keepalive + 终态 event: message 后优雅关连 + 定时器归零）；
 *          - TC-A2-03: 客户端提前断开立即取消 M4 todo 与清理 SSE 槽 + deny 审批返回；
 *          - TC-A2-04: 缺省 conv_id/turn_id 从 push_presence_get 兜底回填；
 *          - TC-A2-05: 半截 HTTP 请求头仍在 DM__HTTP_ST_HEAD 触发 Slowloris 断开；
 *          - 退出时 dm_mem_leaked_bytes() == 0。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/link.h>
#include <dm/link_http.h>
#include <dm/mem.h>

#include "api/mcp_server/bf_api_mcp.h"
#include "api/mcp_server/bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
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
      fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);          \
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

typedef struct anom2_env
{
  int64 i64ProjID;
  int64 i64MgrBotID;
  int64 i64AsyncID;
  int iAsyncRc;
  bool_t bAsyncDone;
  uint64 u64FakeMonoMs;
  uint32 u32ConnCloseCount;
} anom2_env_st;

static anom2_env_st g_stA2Env;

static void on_stop_timer(dm_io dm_timer_st *pstT)
{
  (void)pstT;
  dm_stop(dm_default_loop());
}

static void on_handle_noop_close(dm_io dm_handle_st *pstH)
{
  (void)pstH;
}

static void run_loop_ms(dm_in uint32 u32Ms)
{
  dm_timer_st stT;
  (void)dm_timer_init(dm_default_loop(), &stT);
  (void)dm_timer_start(&stT, on_stop_timer, (uint64)u32Ms, 0u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_timer_stop(&stT);
  dm_close((dm_handle_st *)&stT, on_handle_noop_close);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static uint64 hook_mono_ms(dm_io void *pvUser)
{
  anom2_env_st *pstE = (anom2_env_st *)pvUser;
  return pstE->u64FakeMonoMs;
}

static bool_t hook_is_manager_bot(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  anom2_env_st *pstE = (anom2_env_st *)pvUser;
  return ((i64ProjID == pstE->i64ProjID) && (i64BotID == pstE->i64MgrBotID)) ? DM_TRUE : DM_FALSE;
}

static void hook_sec_todo_reply(dm_in uint32 u32ReplyLinkID, dm_in const char *pcTodoID,
                                dm_in const char *pcAction, dm_in const char *pcAnswerJson,
                                dm_io void *pvUser)
{
  (void)pvUser;
  if (BF_SEC_REPLY_LINK_MCP_ADMIN_OP == u32ReplyLinkID)
  {
    bf_api_mcp_on_admin_op_reply(pcTodoID, pcAction, pcAnswerJson);
  }
}

static void hook_link_conn_cb(dm_in dm_link_conn_ev_et eEv, dm_in dm_conn_id_t u64ConnID,
                              dm_in int iErr, dm_io void *pvUser)
{
  (void)iErr;
  (void)pvUser;
  if (DM_LINK_EV_CLOSE == eEv)
  {
    g_stA2Env.u32ConnCloseCount++;
    bf_api_mcp_on_conn_close(u64ConnID);
  }
}

static void on_proj_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstRes,
                            dm_io void *pvUser)
{
  anom2_env_st *pstE = (anom2_env_st *)pvUser;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = ((DM_OK == iRc) && (NULL != pstRes)) ? pstRes->i64ID : 0;
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                           dm_io void *pvUser)
{
  anom2_env_st *pstE = (anom2_env_st *)pvUser;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = ((DM_OK == iRc) && (NULL != pstOut)) ? pstOut->i64BotID : 0;
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void wait_async(dm_io anom2_env_st *pstE)
{
  int i = 0;
  for (i = 0; (i < 50) && (DM_TRUE != pstE->bAsyncDone); i++)
  {
    run_loop_ms(20u);
  }
}

static int create_temp_bot(dm_in const char *pcName, dm_out int64 *pi64BotIDOut)
{
  bf_chat_bot_create_in_st stBR;
  memset(&stBR, 0, sizeof(stBR));
  stBR.i64ProjID = g_stA2Env.i64ProjID;
  stBR.pcName = pcName;
  stBR.pcRole = "coder";
  stBR.pcVendor = "claude";
  stBR.pcExecDeviceID = "dev_mac";
  g_stA2Env.bAsyncDone = DM_FALSE;
  g_stA2Env.iAsyncRc = DM_FAILD;
  if (DM_OK != bf_chat_bot_create(&stBR, on_bot_created, &g_stA2Env))
  {
    return DM_FAILD;
  }
  wait_async(&g_stA2Env);
  if (DM_OK != g_stA2Env.iAsyncRc)
  {
    return g_stA2Env.iAsyncRc;
  }
  *pi64BotIDOut = g_stA2Env.i64AsyncID;
  return DM_OK;
}

/* ========================================================================== */
/* 可保持长连接的纯 DM 回环 TCP/HTTP 测试客户端                               */
/* ========================================================================== */

typedef struct raw_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  bool_t bInited;
  bool_t bConnected;
  bool_t bClosed;
  int iErr;
  char acRx[32768];
  size_t uRxLen;
} raw_cli_st;

static void raw_on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstBuf)
{
  (void)pstH;
  (void)uSug;
  pstBuf->base = (char *)dm_malloc_tag(4096u, BF_MEM_TAG_HTTP);
  pstBuf->len = (NULL != pstBuf->base) ? 4096u : 0u;
}

static void raw_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t iNRead,
                        dm_in const dm_buf_st *pstBuf)
{
  raw_cli_st *pstC = container_of((dm_tcp_st *)pstS, raw_cli_st, stTcp);

  if (iNRead > 0)
  {
    size_t uAvail = (sizeof(pstC->acRx) - 1u) - pstC->uRxLen;
    size_t uCopy = ((size_t)iNRead < uAvail) ? (size_t)iNRead : uAvail;
    if (uCopy > 0u)
    {
      memcpy(pstC->acRx + pstC->uRxLen, pstBuf->base, uCopy);
      pstC->uRxLen += uCopy;
      pstC->acRx[pstC->uRxLen] = '\0';
    }
  }
  else if (iNRead < 0)
  {
    pstC->bClosed = DM_TRUE;
  }
  if (NULL != pstBuf->base)
  {
    dm_free_tag(pstBuf->base);
  }
}

static void raw_on_write(dm_io dm_write_st *pstW, dm_in int iStatus)
{
  raw_cli_st *pstC = container_of(pstW, raw_cli_st, stWrite);
  if (0 != iStatus)
  {
    pstC->iErr = iStatus;
  }
  if (NULL != pstW->data)
  {
    dm_free_tag(pstW->data);
    pstW->data = NULL;
  }
}

static void raw_on_connect(dm_io dm_connect_st *pstConn, dm_in int iStatus)
{
  raw_cli_st *pstC = container_of(pstConn, raw_cli_st, stConn);
  if (0 != iStatus)
  {
    pstC->iErr = iStatus;
    pstC->bClosed = DM_TRUE;
  }
  else
  {
    pstC->bConnected = DM_TRUE;
    (void)dm_read_start((dm_stream_st *)&pstC->stTcp, raw_on_alloc, raw_on_read);
  }
  dm_stop(dm_default_loop());
}

static int raw_cli_connect(dm_out raw_cli_st *pstC, dm_in uint16 u16Port)
{
  struct sockaddr_in stAddr;
  int iTry = 0;

  memset(pstC, 0, sizeof(*pstC));
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  if (DM_SUCCESS != dm_tcp_init(dm_default_loop(), &pstC->stTcp))
  {
    return DM_FAILD;
  }
  pstC->bInited = DM_TRUE;
  if (DM_SUCCESS !=
      dm_tcp_connect(&pstC->stConn, &pstC->stTcp, (const struct sockaddr *)&stAddr, raw_on_connect))
  {
    return DM_FAILD;
  }
  for (iTry = 0; (iTry < 20) && (DM_TRUE != pstC->bConnected) && (DM_TRUE != pstC->bClosed); iTry++)
  {
    run_loop_ms(20u);
  }
  return (DM_TRUE == pstC->bConnected) ? DM_OK : DM_FAILD;
}

static int raw_cli_send(dm_io raw_cli_st *pstC, dm_in const char *pcData, dm_in size_t uLen)
{
  char *pcCopy = (char *)dm_malloc_tag(uLen, BF_MEM_TAG_HTTP);
  dm_buf_st stBuf;

  if (NULL == pcCopy)
  {
    return DM_ALLOC;
  }
  memcpy(pcCopy, pcData, uLen);
  stBuf = dm_buf_init(pcCopy, (unsigned int)uLen);
  pstC->stWrite.data = pcCopy;
  if (DM_SUCCESS !=
      dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stBuf, 1u, raw_on_write))
  {
    dm_free_tag(pcCopy);
    pstC->stWrite.data = NULL;
    return DM_IO;
  }
  return DM_OK;
}

static int raw_cli_send_mcp(dm_io raw_cli_st *pstC, dm_in uint16 u16Port, dm_in const char *pcTok,
                            dm_in const char *pcAccept, dm_in const char *pcConnHdr,
                            dm_in const char *pcBody)
{
  char acReq[4096];
  size_t uBodyLen = strlen(pcBody);
  int iN = snprintf(acReq, sizeof(acReq),
                    "POST /mcp HTTP/1.1\r\n"
                    "Host: 127.0.0.1:%u\r\n"
                    "Authorization: Bearer %s\r\n"
                    "Content-Type: application/json\r\n"
                    "Accept: %s\r\n"
                    "Connection: %s\r\n"
                    "Content-Length: %zu\r\n\r\n%s",
                    (unsigned)u16Port, pcTok, pcAccept, pcConnHdr, uBodyLen, pcBody);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acReq)))
  {
    return DM_OVERFLOW;
  }
  return raw_cli_send(pstC, acReq, (size_t)iN);
}

static void raw_cli_close(dm_io raw_cli_st *pstC)
{
  if (DM_TRUE != pstC->bInited)
  {
    return;
  }
  if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
  {
    (void)dm_read_stop((dm_stream_st *)&pstC->stTcp);
    dm_close((dm_handle_st *)&pstC->stTcp, on_handle_noop_close);
  }
  run_loop_ms(30u);
  pstC->bInited = DM_FALSE;
}

static uint32 count_substr(dm_in const char *pcHaystack, dm_in const char *pcNeedle)
{
  uint32 u32Cnt = 0u;
  size_t uNLen = strlen(pcNeedle);
  const char *pcP = pcHaystack;

  while (NULL != (pcP = strstr(pcP, pcNeedle)))
  {
    u32Cnt++;
    pcP += uNLen;
  }
  return u32Cnt;
}

static int find_pending_todo(dm_out bf_sec_todo_item_st *pstOut, dm_out uint32 *pu32TotalOut)
{
  bf_sec_todo_item_st *pastItems =
      (bf_sec_todo_item_st *)dm_calloc_tag(16u, sizeof(*pastItems), DM_MEM_TAG_SCENARIO);
  uint32 u32Cnt = 0u;
  int iRc = DM_FAILD;

  if (NULL == pastItems)
  {
    return DM_ALLOC;
  }
  iRc = gate_todo_list(g_stA2Env.i64ProjID, "pending", pastItems, 16u, &u32Cnt);
  if (NULL != pu32TotalOut)
  {
    *pu32TotalOut = u32Cnt;
  }
  if ((DM_OK == iRc) && (u32Cnt > 0u) && (NULL != pstOut))
  {
    *pstOut = pastItems[0];
  }
  dm_free_tag(pastItems);
  return iRc;
}

static int answer_todo_human(dm_in const char *pcTodoID, dm_in const char *pcAction)
{
  bf_sec_todo_cas_ans_st stAns;
  memset(&stAns, 0, sizeof(stAns));
  stAns.pcTodoID = pcTodoID;
  stAns.pcAction = pcAction;
  stAns.bIsHuman = DM_TRUE;
  return gate_todo_answer_cas(&stAns);
}

/* ========================================================================== */
/* TC-A2-01 .. TC-A2-05                                                       */
/* ========================================================================== */

static int run_tc_a2_01(dm_in uint16 u16Port, dm_in const char *pcTok)
{
  int64 i64TempBot = 0;
  raw_cli_st stCli;
  char acBody[256];
  bf_sec_todo_item_st stTodo;
  uint32 u32Cnt = 0u;
  int iTry = 0;

  ASSERT_EQ(create_temp_bot("A2TempBot1", &i64TempBot), DM_OK);
  ASSERT_EQ(raw_cli_connect(&stCli, u16Port), DM_OK);

  (void)snprintf(acBody, sizeof(acBody),
                 "{\"jsonrpc\":\"2.0\",\"id\":101,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_bot_delete\","
                 "\"arguments\":{\"bot_id\":%lld,\"reason\":\"tc-a2-01\"}}}",
                 (long long)i64TempBot);
  ASSERT_EQ(raw_cli_send_mcp(&stCli, u16Port, pcTok, "application/json", "keep-alive", acBody),
            DM_OK);

  /* 等待 450ms（3x 头部超时 150ms）：验证 TCP 不断开、todo 未被取消 */
  run_loop_ms(450u);
  ASSERT_EQ(stCli.bClosed, DM_FALSE);
  ASSERT_EQ(stCli.uRxLen, 0u);
  ASSERT_EQ(bf_mcp__sse_wait_active_count(), 0u);
  memset(&stTodo, 0, sizeof(stTodo));
  ASSERT_EQ(find_pending_todo(&stTodo, &u32Cnt), DM_OK);
  ASSERT_EQ(u32Cnt, 1u);

  /* 审批通过 -> 客户端收到完整 HTTP 200 application/json */
  ASSERT_EQ(answer_todo_human(stTodo.acTodoID, "allow_once"), DM_OK);
  for (iTry = 0; (iTry < 30) && (NULL == strstr(stCli.acRx, "\\\"deleted\\\":true")); iTry++)
  {
    run_loop_ms(20u);
  }
  ASSERT_EQ(stCli.bClosed, DM_FALSE);
  ASSERT_TRUE(NULL != strstr(stCli.acRx, "HTTP/1.1 200 OK"));
  ASSERT_TRUE(NULL != strstr(stCli.acRx, "Content-Type: application/json"));
  ASSERT_TRUE(NULL != strstr(stCli.acRx, "\\\"approved\\\":true"));
  ASSERT_TRUE(NULL != strstr(stCli.acRx, "\\\"deleted\\\":true"));

  /* 同一 Keep-Alive 连接上复用发起第 2 个 ping 请求 */
  stCli.uRxLen = 0u;
  stCli.acRx[0] = '\0';
  g_stA2Env.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(raw_cli_send_mcp(&stCli, u16Port, pcTok, "application/json", "keep-alive",
                             "{\"jsonrpc\":\"2.0\",\"id\":102,\"method\":\"ping\"}"),
            DM_OK);
  for (iTry = 0; (iTry < 20) && (NULL == strstr(stCli.acRx, "\"id\":102")); iTry++)
  {
    run_loop_ms(20u);
  }
  ASSERT_TRUE(NULL != strstr(stCli.acRx, "HTTP/1.1 200 OK"));
  ASSERT_TRUE(NULL != strstr(stCli.acRx, "\"id\":102"));
  ASSERT_TRUE(NULL != strstr(stCli.acRx, "\"result\":{}"));

  /* 复用后空闲慢头仍受 Slowloris 150ms 保护 */
  run_loop_ms(260u);
  ASSERT_EQ(stCli.bClosed, DM_TRUE);

  raw_cli_close(&stCli);
  printf("  [OK] TC-A2-01 (no 10s EOF + Keep-Alive 2nd req + Slowloris re-armed)\n");
  return 0;
}

extern bool_t bf_mcp__sse_wait_timer_armed(void);

static int run_tc_a2_02(dm_in uint16 u16Port, dm_in const char *pcTok)
{
  int64 i64TempBot = 0;
  raw_cli_st stCli;
  char acBody[256];
  bf_sec_todo_item_st stTodo;
  uint32 u32Cnt = 0u;
  int iTry = 0;

  ASSERT_EQ(create_temp_bot("A2TempBot2", &i64TempBot), DM_OK);
  ASSERT_EQ(bf_mcp__sse_wait_active_count(), 0u);
  ASSERT_EQ(bf_mcp__sse_wait_timer_armed(), DM_FALSE);
  bf_mcp__sse_wait_set_keepalive_ms(60u);
  ASSERT_EQ(bf_mcp__sse_wait_timer_armed(), DM_FALSE);
  ASSERT_EQ(raw_cli_connect(&stCli, u16Port), DM_OK);

  g_stA2Env.u64FakeMonoMs += 2000ull;
  (void)snprintf(acBody, sizeof(acBody),
                 "{\"jsonrpc\":\"2.0\",\"id\":201,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_bot_delete\","
                 "\"arguments\":{\"bot_id\":%lld,\"reason\":\"tc-a2-02\"}}}",
                 (long long)i64TempBot);
  ASSERT_EQ(raw_cli_send_mcp(&stCli, u16Port, pcTok, "application/json, text/event-stream",
                             "keep-alive", acBody),
            DM_OK);

  /* 挂起 230ms：应收到 200 text/event-stream、: approval_pending 与 >=2 帧 : keepalive */
  run_loop_ms(230u);
  ASSERT_EQ(stCli.bClosed, DM_FALSE);
  ASSERT_EQ(bf_mcp__sse_wait_active_count(), 1u);
  ASSERT_EQ(bf_mcp__sse_wait_timer_armed(), DM_TRUE);
  ASSERT_TRUE(NULL != strstr(stCli.acRx, "HTTP/1.1 200 OK"));
  ASSERT_TRUE(NULL != strstr(stCli.acRx, "Content-Type: text/event-stream"));
  ASSERT_TRUE(NULL != strstr(stCli.acRx, ": approval_pending\n\n"));
  ASSERT_TRUE(count_substr(stCli.acRx, ": keepalive\n\n") >= 2u);

  memset(&stTodo, 0, sizeof(stTodo));
  ASSERT_EQ(find_pending_todo(&stTodo, &u32Cnt), DM_OK);
  ASSERT_EQ(u32Cnt, 1u);

  /* 审批通过 -> 收到 event: message\ndata: ... 且服务端优雅关闭流，定时器归零 */
  ASSERT_EQ(answer_todo_human(stTodo.acTodoID, "allow_once"), DM_OK);
  for (iTry = 0; (iTry < 30) && (DM_TRUE != stCli.bClosed); iTry++)
  {
    run_loop_ms(20u);
  }
  ASSERT_EQ(stCli.bClosed, DM_TRUE);
  ASSERT_EQ(bf_mcp__sse_wait_active_count(), 0u);
  ASSERT_EQ(bf_mcp__sse_wait_timer_armed(), DM_FALSE);
  ASSERT_TRUE(NULL != strstr(stCli.acRx, "event: message\ndata: {\"jsonrpc\":\"2.0\""));
  ASSERT_TRUE(NULL != strstr(stCli.acRx, "\\\"approved\\\":true"));
  ASSERT_TRUE(NULL != strstr(stCli.acRx, "\\\"deleted\\\":true"));

  raw_cli_close(&stCli);
  printf("  [OK] TC-A2-02 (SSE approval_pending + >=2 keepalive + graceful end)\n");
  return 0;
}

static int run_tc_a2_03(dm_in uint16 u16Port, dm_in const char *pcTok)
{
  int64 i64TempBot = 0;
  raw_cli_st stCli;
  char acBody[256];
  bf_sec_todo_item_st stTodo;
  uint32 u32Cnt = 0u;
  int iTry = 0;

  ASSERT_EQ(create_temp_bot("A2TempBot3", &i64TempBot), DM_OK);

  /* (A) 客户端主动提前断开 -> todo 立即取消、SSE 槽位归零 */
  ASSERT_EQ(raw_cli_connect(&stCli, u16Port), DM_OK);
  g_stA2Env.u64FakeMonoMs += 2000ull;
  (void)snprintf(acBody, sizeof(acBody),
                 "{\"jsonrpc\":\"2.0\",\"id\":301,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_bot_delete\","
                 "\"arguments\":{\"bot_id\":%lld,\"reason\":\"tc-a2-03a\"}}}",
                 (long long)i64TempBot);
  ASSERT_EQ(raw_cli_send_mcp(&stCli, u16Port, pcTok, "application/json, text/event-stream",
                             "keep-alive", acBody),
            DM_OK);
  for (iTry = 0; (iTry < 20) && (NULL == strstr(stCli.acRx, ": approval_pending\n\n")); iTry++)
  {
    run_loop_ms(20u);
  }
  ASSERT_EQ(bf_mcp__sse_wait_active_count(), 1u);
  ASSERT_EQ(bf_mcp__sse_wait_timer_armed(), DM_TRUE);
  ASSERT_EQ(find_pending_todo(&stTodo, &u32Cnt), DM_OK);
  ASSERT_EQ(u32Cnt, 1u);

  raw_cli_close(&stCli);
  run_loop_ms(60u);
  ASSERT_EQ(bf_mcp__sse_wait_active_count(), 0u);
  ASSERT_EQ(bf_mcp__sse_wait_timer_armed(), DM_FALSE);
  ASSERT_EQ(find_pending_todo(&stTodo, &u32Cnt), DM_OK);
  ASSERT_EQ(u32Cnt, 0u);

  /* (B) 审批拒绝 deny -> SSE 收到 denied 并优雅关闭 */
  ASSERT_EQ(raw_cli_connect(&stCli, u16Port), DM_OK);
  g_stA2Env.u64FakeMonoMs += 2000ull;
  (void)snprintf(acBody, sizeof(acBody),
                 "{\"jsonrpc\":\"2.0\",\"id\":302,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_bot_delete\","
                 "\"arguments\":{\"bot_id\":%lld,\"reason\":\"tc-a2-03b\"}}}",
                 (long long)i64TempBot);
  ASSERT_EQ(raw_cli_send_mcp(&stCli, u16Port, pcTok, "application/json, text/event-stream",
                             "keep-alive", acBody),
            DM_OK);
  for (iTry = 0; (iTry < 20) && (NULL == strstr(stCli.acRx, ": approval_pending\n\n")); iTry++)
  {
    run_loop_ms(20u);
  }
  memset(&stTodo, 0, sizeof(stTodo));
  ASSERT_EQ(find_pending_todo(&stTodo, &u32Cnt), DM_OK);
  ASSERT_EQ(u32Cnt, 1u);
  ASSERT_EQ(answer_todo_human(stTodo.acTodoID, "deny"), DM_OK);
  for (iTry = 0; (iTry < 30) && (DM_TRUE != stCli.bClosed); iTry++)
  {
    run_loop_ms(20u);
  }
  ASSERT_EQ(stCli.bClosed, DM_TRUE);
  ASSERT_EQ(bf_mcp__sse_wait_active_count(), 0u);
  ASSERT_EQ(bf_mcp__sse_wait_timer_armed(), DM_FALSE);
  ASSERT_TRUE(NULL != strstr(stCli.acRx, "event: message\ndata: "));
  ASSERT_TRUE(NULL != strstr(stCli.acRx, "\\\"ok\\\":false"));
  ASSERT_TRUE(NULL != strstr(stCli.acRx, "\\\"approved\\\":false"));
  ASSERT_TRUE(NULL != strstr(stCli.acRx, "\\\"status\\\":\\\"denied\\\""));

  raw_cli_close(&stCli);
  /* (C) BF-670: cleanup_all while waiter is active must disarm timer & zero active count */
  ASSERT_EQ(raw_cli_connect(&stCli, u16Port), DM_OK);
  g_stA2Env.u64FakeMonoMs += 2000ull;
  (void)snprintf(acBody, sizeof(acBody),
                 "{\"jsonrpc\":\"2.0\",\"id\":303,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_bot_delete\","
                 "\"arguments\":{\"bot_id\":%lld,\"reason\":\"tc-a2-03c\"}}}",
                 (long long)i64TempBot);
  ASSERT_EQ(raw_cli_send_mcp(&stCli, u16Port, pcTok, "application/json, text/event-stream",
                             "keep-alive", acBody),
            DM_OK);
  for (iTry = 0; (iTry < 20) && (NULL == strstr(stCli.acRx, ": approval_pending\n\n")); iTry++)
  {
    run_loop_ms(20u);
  }
  ASSERT_EQ(bf_mcp__sse_wait_active_count(), 1u);
  ASSERT_EQ(bf_mcp__sse_wait_timer_armed(), DM_TRUE);
  bf_mcp__sse_wait_cleanup_all();
  ASSERT_EQ(bf_mcp__sse_wait_active_count(), 0u);
  ASSERT_EQ(bf_mcp__sse_wait_timer_armed(), DM_FALSE);
  run_loop_ms(40u);
  raw_cli_close(&stCli);
  run_loop_ms(40u);

  printf("  [OK] TC-A2-03 (client drop cancels todo + SSE deny + cleanup_all disarm)\n");
  return 0;
}

static int run_tc_a2_04(dm_in uint16 u16Port, dm_in const char *pcTok)
{
  int64 i64TempBot = 0;
  raw_cli_st stCli;
  char acBody[256];
  bf_push_presence_set_st stSet;
  bf_push_presence_st stCur;
  bf_sec_todo_item_st stTodo;
  uint32 u32Cnt = 0u;
  int iTry = 0;

  ASSERT_EQ(create_temp_bot("A2TempBot4", &i64TempBot), DM_OK);
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = g_stA2Env.i64MgrBotID;
  stSet.eState = BF_BOT_ST_STARTING;
  stSet.i64ActiveConvID = 34;
  stSet.i64ActiveTurnID = 178;
  ASSERT_EQ(push_presence_set(&stSet), DM_OK);
  stSet.eState = BF_BOT_ST_THINKING;
  ASSERT_EQ(push_presence_set(&stSet), DM_OK);

  ASSERT_EQ(raw_cli_connect(&stCli, u16Port), DM_OK);
  g_stA2Env.u64FakeMonoMs += 2000ull;
  (void)snprintf(acBody, sizeof(acBody),
                 "{\"jsonrpc\":\"2.0\",\"id\":401,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_bot_delete\","
                 "\"arguments\":{\"bot_id\":%lld,\"reason\":\"tc-a2-04\"}}}",
                 (long long)i64TempBot);
  ASSERT_EQ(raw_cli_send_mcp(&stCli, u16Port, pcTok, "application/json", "close", acBody), DM_OK);

  for (iTry = 0; iTry < 20; iTry++)
  {
    run_loop_ms(20u);
    memset(&stTodo, 0, sizeof(stTodo));
    if ((DM_OK == find_pending_todo(&stTodo, &u32Cnt)) && (u32Cnt > 0u))
    {
      break;
    }
  }
  ASSERT_EQ(u32Cnt, 1u);
  ASSERT_EQ(stTodo.i64ConvID, 34);
  ASSERT_EQ(stTodo.i64TurnID, 178);

  memset(&stCur, 0, sizeof(stCur));
  ASSERT_EQ(push_presence_get(g_stA2Env.i64MgrBotID, &stCur), DM_OK);
  ASSERT_EQ(stCur.eState, BF_BOT_ST_WAITING_USER);
  ASSERT_EQ(stCur.i64ActiveConvID, 34);
  ASSERT_EQ(stCur.i64ActiveTurnID, 178);

  ASSERT_EQ(answer_todo_human(stTodo.acTodoID, "deny"), DM_OK);
  for (iTry = 0; (iTry < 20) && (DM_TRUE != stCli.bClosed); iTry++)
  {
    run_loop_ms(20u);
  }
  raw_cli_close(&stCli);
  printf("  [OK] TC-A2-04 (fallback conv_id=34, turn_id=178 preserved)\n");
  return 0;
}

static int run_tc_a2_05(dm_in uint16 u16Port)
{
  raw_cli_st stCli;
  static const char s_acHalfHdr[] = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\n";

  ASSERT_EQ(raw_cli_connect(&stCli, u16Port), DM_OK);
  ASSERT_EQ(raw_cli_send(&stCli, s_acHalfHdr, sizeof(s_acHalfHdr) - 1u), DM_OK);

  /* 头部超时为 150ms，半截头停顿 280ms 必被服务端硬杀 */
  run_loop_ms(280u);
  ASSERT_EQ(stCli.bClosed, DM_TRUE);
  raw_cli_close(&stCli);
  printf("  [OK] TC-A2-05 (Slowloris half-header still killed after 150ms)\n");
  return 0;
}

int main(void)
{
  char acDir[256];
  char acDbPath[320];
  char acTokMgr[80];
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_biz_tool_opt_st stToolOpt;
  bf_biz_cluster_opt_st stClOpt;
  dm_http_opt_st stHttpOpt;
  bf_api_mcp_opt_st stMcpOpt;
  bf_ws_proj_create_req_st stPR;
  bf_chat_bot_create_in_st stBR;
  uint16 u16Port = 0u;
  size_t uLeak = 0u;
  int iRc = 0;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  memset(&g_stA2Env, 0, sizeof(g_stA2Env));
  g_stA2Env.u64FakeMonoMs = 20000ull;

  (void)snprintf(acDir, sizeof(acDir), "/tmp/bf_anom2_mcp_%llu",
                 (unsigned long long)(dm_hrtime() % 1000000ull));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/anom2_test.db", acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0755), DM_OK);

  ASSERT_EQ(dm_link_init(), DM_OK);
  ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);

  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  stSecHooks.pfTodoReply = hook_sec_todo_reply;
  ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);

  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_mac";
  stWsHooks.pcLocalOs = "mac";
  stWsHooks.pcBackupDir = acDir;
  ASSERT_EQ(bf_biz_workspace_init(&stWsHooks), DM_OK);

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_mac";
  stChatHooks.pfIsManagerBot = hook_is_manager_bot;
  stChatHooks.pvUser = &g_stA2Env;
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  ASSERT_EQ(bf_biz_task_init(NULL), DM_OK);

  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_biz_tool_init(&stToolOpt), DM_OK);
  ASSERT_EQ(bf_biz_tool_migrate_db(dm_db_init_handle()), DM_OK);

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_mac";
  stClOpt.pcLocalName = "MacBook";
  stClOpt.pcLocalOs = "mac";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = 20u;
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  ASSERT_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);

  dm_set_init_phase(DM_FALSE);

  memset(&stPR, 0, sizeof(stPR));
  stPR.pcName = "Anom2Proj";
  stPR.pcWorkDir = acDir;
  g_stA2Env.bAsyncDone = DM_FALSE;
  ASSERT_EQ(bf_ws_proj_create(&stPR, on_proj_created, &g_stA2Env), DM_OK);
  wait_async(&g_stA2Env);
  ASSERT_EQ(g_stA2Env.iAsyncRc, DM_OK);
  g_stA2Env.i64ProjID = g_stA2Env.i64AsyncID;

  memset(&stBR, 0, sizeof(stBR));
  stBR.i64ProjID = g_stA2Env.i64ProjID;
  stBR.pcName = "A2MgrBot";
  stBR.pcVendor = "claude";
  stBR.pcExecDeviceID = "dev_mac";
  g_stA2Env.bAsyncDone = DM_FALSE;
  ASSERT_EQ(bf_chat_bot_create(&stBR, on_bot_created, &g_stA2Env), DM_OK);
  wait_async(&g_stA2Env);
  ASSERT_EQ(g_stA2Env.iAsyncRc, DM_OK);
  g_stA2Env.i64MgrBotID = g_stA2Env.i64AsyncID;

  ASSERT_EQ(
      gate_token_issue(g_stA2Env.i64ProjID, g_stA2Env.i64MgrBotID, acTokMgr, sizeof(acTokMgr)),
      DM_OK);

  memset(&stHttpOpt, 0, sizeof(stHttpOpt));
  stHttpOpt.u32HeaderTimeoutMs = 150u;
  stHttpOpt.bLocalhostOnly = DM_TRUE;
  ASSERT_EQ(dm_http_config_set(&stHttpOpt), DM_OK);

  dm_link_conn_cb_set(hook_link_conn_cb, NULL);

  memset(&stMcpOpt, 0, sizeof(stMcpOpt));
  stMcpOpt.u16Port = 0u;
  stMcpOpt.bPreserveHttpConfig = DM_TRUE;
  stMcpOpt.pfIsManagerBot = hook_is_manager_bot;
  stMcpOpt.pfNowMonoMs = hook_mono_ms;
  stMcpOpt.pvUser = &g_stA2Env;
  ASSERT_EQ(bf_api_mcp_start(&stMcpOpt), DM_OK);
  u16Port = bf_api_mcp_port();
  ASSERT_TRUE(u16Port > 0u);

  if (0 == iRc)
    iRc = run_tc_a2_01(u16Port, acTokMgr);
  if (0 == iRc)
    iRc = run_tc_a2_02(u16Port, acTokMgr);
  if (0 == iRc)
    iRc = run_tc_a2_03(u16Port, acTokMgr);
  if (0 == iRc)
    iRc = run_tc_a2_04(u16Port, acTokMgr);
  if (0 == iRc)
    iRc = run_tc_a2_05(u16Port);

  bf_api_mcp_stop();
  dm_link_conn_cb_set(NULL, NULL);
  (void)dm_http_config_set(NULL);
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
  run_loop_ms(60u);
  {
    int iD = 0;
    for (iD = 0; iD < 8; iD++)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
    }
  }
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  if (0 != iRc)
  {
    return iRc;
  }
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[PASS] test_anom2_mcp_approval_keepalive (0 bytes leaked)\n");
  return 0;
}
