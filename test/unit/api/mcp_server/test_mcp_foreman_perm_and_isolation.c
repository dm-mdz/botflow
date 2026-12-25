/**
 ******************************************************************************
 * @file    test_mcp_foreman_perm_and_isolation.c
 * @brief   Slice 1a-mcp 单元测试：3 级 MCP 权限矩阵（Worker / Foreman / Director）、
 *          工头反静默切模、禁克隆一级项目管理、跨项目记忆/日程/分身/私聊隔离与 0 泄漏验证。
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
  {
    return;
  }
  pstC->bDone = DM_TRUE;
  (void)dm_timer_stop(&pstC->stTimer);
  if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
  {
    (void)dm_read_stop((dm_stream_st *)&pstC->stTcp);
    dm_close((dm_handle_st *)&pstC->stTcp, cli_on_close);
  }
  if (!dm_is_closing((dm_handle_st *)&pstC->stTimer))
  {
    dm_close((dm_handle_st *)&pstC->stTimer, cli_on_close);
  }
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
  long lContentLen = -1;

  if (NULL == pcHdrEnd)
  {
    return;
  }
  (void)sscanf(pstC->acResp, "HTTP/1.%*d %d", &pstC->iHttpStatus);
  uHdrBytes = (size_t)((pcHdrEnd + 4) - pstC->acResp);
  uBodyAvail = pstC->uRespLen - uHdrBytes;
  pcCL = strstr(pstC->acResp, "Content-Length:");
  if (NULL == pcCL)
  {
    pcCL = strstr(pstC->acResp, "content-length:");
  }
  if ((NULL != pcCL) && (pcCL < pcHdrEnd))
  {
    lContentLen = strtol(pcCL + 15, NULL, 10);
  }
  if ((lContentLen >= 0) && (uBodyAvail >= (size_t)lContentLen))
  {
    size_t uCopy = ((size_t)lContentLen < (sizeof(pstC->acBody) - 1u))
                       ? (size_t)lContentLen
                       : (sizeof(pstC->acBody) - 1u);
    if (uCopy > 0u)
    {
      memcpy(pstC->acBody, pstC->acResp + uHdrBytes, uCopy);
    }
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
  {
    dm_free_tag(pstBuf->base);
  }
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
  {
    return DM_ALLOC;
  }
  memset(&stC, 0, sizeof(stC));
  iN = snprintf(pcRaw, uBodyLen + 512u,
                "POST /mcp HTTP/1.1\r\n"
                "Host: 127.0.0.1:%u\r\n"
                "Authorization: Bearer %s\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: %zu\r\n"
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
  {
    return stC.iErr;
  }
  *piStatusOut = stC.iHttpStatus;
  if ((NULL != pcBodyOut) && (uBodyCap > 0u))
  {
    size_t uCopy = (stC.uBodyLen < (uBodyCap - 1u)) ? stC.uBodyLen : (uBodyCap - 1u);
    if (uCopy > 0u)
    {
      memcpy(pcBodyOut, stC.acBody, uCopy);
    }
    pcBodyOut[uCopy] = '\0';
  }
  return DM_OK;
}

static void on_stop_timer(dm_in dm_timer_st *pstT)
{
  (void)pstT;
  dm_stop(dm_default_loop());
}

static void run_loop_ms(dm_in uint32 u32Ms)
{
  dm_timer_st stT;
  memset(&stT, 0, sizeof(stT));
  (void)dm_timer_init(dm_default_loop(), &stT);
  (void)dm_timer_start(&stT, on_stop_timer, u32Ms, 0u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_timer_stop(&stT);
  dm_close((dm_handle_st *)&stT, NULL);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static int parse_err_code(dm_in const char *pcBody)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstD = dm_json_read(pcBody, strlen(pcBody), 0u, &iErr);
  int iCode = 0;

  if (NULL == pstD)
  {
    return -999999;
  }
  iCode = (int)dm_json_int(dm_json_doc_root(pstD), "/error/code", 0);
  dm_json_doc_free(pstD);
  return iCode;
}

static int64 parse_data_int(dm_in const char *pcBody, dm_in const char *pcPtr)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstD = dm_json_read(pcBody, strlen(pcBody), 0u, &iErr);
  int64 i64Val = 0;

  if (NULL == pstD)
  {
    return 0;
  }
  i64Val = dm_json_int(dm_json_doc_root(pstD), pcPtr, 0);
  dm_json_doc_free(pstD);
  return i64Val;
}

typedef struct perm_env
{
  int64 i64ProjA;
  int64 i64ProjB;
  int64 i64DirA;
  char acDirAUid[64];
  int64 i64ForemanA;
  int64 i64ForemanA2;
  int64 i64WorkerA;
  int64 i64PeerA;
  int64 i64HiddenGroupA;
  int64 i64EphemeralA;
  int64 i64DirB;
  int64 i64ForeignB;
  int64 i64EphemeralB;
  int64 i64SchedB;
  bool_t bSpoofEphemeralAsForeman;
  uint64 u64FakeMonoMs;
  bool_t bAsyncDone;
  int iAsyncRc;
  int64 i64AsyncID;
  char acAsyncUid[64];
  uint32 u32BatchDoneCnt;
  int64 i64LastBatchWakeBotID;
} perm_env_st;

static perm_env_st g_stE;

static bool_t hook_is_manager(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  perm_env_st *pstE = (perm_env_st *)pvUser;
  if (((i64ProjID == pstE->i64ProjA) || (i64ProjID <= 0)) && (i64BotID == pstE->i64DirA))
  {
    return DM_TRUE;
  }
  if (((i64ProjID == pstE->i64ProjB) || (i64ProjID <= 0)) && (i64BotID == pstE->i64DirB))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t hook_is_foreman(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  perm_env_st *pstE = (perm_env_st *)pvUser;
  if (((i64ProjID == pstE->i64ProjA) || (i64ProjID <= 0)) && (i64BotID == pstE->i64ForemanA))
  {
    return DM_TRUE;
  }
  if ((DM_TRUE == pstE->bSpoofEphemeralAsForeman) && (pstE->i64EphemeralA > 0) &&
      (i64BotID == pstE->i64EphemeralA))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static uint64 hook_mono_ms(dm_io void *pvUser)
{
  perm_env_st *pstE = (perm_env_st *)pvUser;
  return pstE->u64FakeMonoMs;
}

static void hook_on_batch_done(dm_in int64 i64BatchID, dm_in int64 i64ProjID,
                               dm_in int64 i64WakeupBotID, dm_in bool_t bTimedOut,
                               dm_in int32 i32DoneCnt, dm_in int32 i32TotalCnt, dm_io void *pvUser)
{
  perm_env_st *pstE = (perm_env_st *)pvUser;
  (void)i64BatchID;
  (void)i64ProjID;
  (void)bTimedOut;
  (void)i32DoneCnt;
  (void)i32TotalCnt;
  pstE->u32BatchDoneCnt++;
  pstE->i64LastBatchWakeBotID = i64WakeupBotID;
}

static void wait_async(dm_io perm_env_st *pstE)
{
  uint32 u32I = 0u;
  for (u32I = 0u; (DM_TRUE != pstE->bAsyncDone) && (u32I < 200u); u32I++)
  {
    run_loop_ms(10u);
  }
}

static void on_proj_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstR,
                            dm_io void *pvUser)
{
  perm_env_st *pstE = (perm_env_st *)pvUser;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = (NULL != pstR) ? pstR->i64ID : 0;
  pstE->bAsyncDone = DM_TRUE;
}

static void on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                           dm_io void *pvUser)
{
  perm_env_st *pstE = (perm_env_st *)pvUser;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = (NULL != pstOut) ? pstOut->i64BotID : 0;
  pstE->acAsyncUid[0] = '\0';
  if (NULL != pstOut)
  {
    (void)snprintf(pstE->acAsyncUid, sizeof(pstE->acAsyncUid), "%s", pstOut->acBotUID);
  }
  pstE->bAsyncDone = DM_TRUE;
}

static void on_conv_created(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid,
                            dm_io void *pvUser)
{
  perm_env_st *pstE = (perm_env_st *)pvUser;
  (void)pcUid;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = i64ID;
  pstE->bAsyncDone = DM_TRUE;
}

static void on_mem_set(dm_in int iRc, dm_in const bf_chat_mem_st *pstMem, dm_io void *pvUser)
{
  perm_env_st *pstE = (perm_env_st *)pvUser;
  (void)pstMem;
  pstE->iAsyncRc = iRc;
  pstE->bAsyncDone = DM_TRUE;
}

static void on_rpc_tools_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                              dm_io void *pvUser)
{
  char *pcOut = (char *)pvUser;
  (void)iRc;
  if ((NULL != pcOut) && (NULL != pcRespJson) && (uRespLen > 0u))
  {
    size_t uCopy = (uRespLen < 16383u) ? uRespLen : 16383u;
    memcpy(pcOut, pcRespJson, uCopy);
    pcOut[uCopy] = '\0';
  }
}

static int verify_registry_matrix(void)
{
  bf_mcp_tool_meta_st astTools[BF_MCP_BUILTIN_TOOL_COUNT];
  uint32 u32Cnt = 0u;
  uint32 u32Dir = 0u;
  uint32 u32For = 0u;
  uint32 u32All = 0u;
  uint32 u32I = 0u;
  char *pcRpcOut = NULL;

  ASSERT_EQ(bf_mcp_tools_list(astTools, BF_MCP_BUILTIN_TOOL_COUNT, &u32Cnt), DM_OK);
  ASSERT_EQ(u32Cnt, BF_MCP_BUILTIN_TOOL_COUNT);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (BF_MCP_TIER_DIRECTOR == astTools[u32I].eMinTier)
    {
      ASSERT_EQ(astTools[u32I].bManagerOnly, DM_TRUE);
      u32Dir++;
    }
    else if (BF_MCP_TIER_FOREMAN == astTools[u32I].eMinTier)
    {
      ASSERT_EQ(astTools[u32I].bManagerOnly, DM_TRUE);
      u32For++;
    }
    else
    {
      ASSERT_EQ(astTools[u32I].eMinTier, BF_MCP_TIER_WORKER);
      ASSERT_EQ(astTools[u32I].bManagerOnly, DM_FALSE);
      u32All++;
    }
  }
  ASSERT_EQ(u32Dir, 10u);
  ASSERT_EQ(u32For, 8u);
  ASSERT_EQ(u32All, 27u);

  pcRpcOut = (char *)dm_calloc_tag(1u, 16384u, BF_MEM_TAG_HTTP);
  ASSERT_TRUE(NULL != pcRpcOut);
  ASSERT_EQ(bf_mcp_rpc_dispatch(0u, 0u, BF_RPC_MCP_TOOLS_LIST, "{}", 2u, on_rpc_tools_done,
                                pcRpcOut, NULL),
            DM_OK);
  ASSERT_TRUE(NULL != strstr(pcRpcOut, "\"required_tier\":\"director\""));
  ASSERT_TRUE(NULL != strstr(pcRpcOut, "\"required_tier\":\"foreman\""));
  ASSERT_TRUE(NULL != strstr(pcRpcOut, "\"required_tier\":\"all\""));
  dm_free_tag(pcRpcOut);
  return 0;
}

static int run_worker_denied_checks(dm_in uint16 u16Port, dm_in const char *pcTokWorker)
{
  char acReq[512];
  char acResp[65536];
  int iStatus = 0;

  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, pcTokWorker,
                          "{\"jsonrpc\":\"2.0\",\"id\":101,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_task_create\","
                          "\"arguments\":{\"title\":\"worker_try\"}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  ASSERT_EQ(http_post_mcp(u16Port, pcTokWorker,
                          "{\"jsonrpc\":\"2.0\",\"id\":102,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_task_batch_create\","
                          "\"arguments\":{\"title\":\"b\",\"tasks\":[{\"title\":\"t1\"}]}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  ASSERT_EQ(http_post_mcp(u16Port, pcTokWorker,
                          "{\"jsonrpc\":\"2.0\",\"id\":103,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_task_accept\","
                          "\"arguments\":{\"task_id\":1}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  ASSERT_EQ(http_post_mcp(u16Port, pcTokWorker,
                          "{\"jsonrpc\":\"2.0\",\"id\":104,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_task_reject\","
                          "\"arguments\":{\"task_id\":1,\"reason\":\"no\"}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":105,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_worker_spawn\","
                 "\"arguments\":{\"parent_bot_id\":%lld}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokWorker, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  ASSERT_EQ(http_post_mcp(u16Port, pcTokWorker,
                          "{\"jsonrpc\":\"2.0\",\"id\":106,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_task_schedule_upsert\","
                          "\"arguments\":{\"expr\":\"every:120s\",\"prompt\":\"ping\"}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":107,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_mem_get\","
                 "\"arguments\":{\"scope\":\"bot\",\"bot_id\":%lld}}}",
                 (long long)g_stE.i64PeerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokWorker, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  /* Worker 仅见自身成员会话，不可见 HiddenGroupA */
  ASSERT_EQ(http_post_mcp(u16Port, pcTokWorker,
                          "{\"jsonrpc\":\"2.0\",\"id\":108,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_chat_list_convs\",\"arguments\":{}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL == strstr(acResp, "HiddenGroupA"));
  return 0;
}

static int run_foreman_allowed_checks(dm_in uint16 u16Port, dm_in const char *pcTokForeman,
                                      dm_in const char *pcTokWorker)
{
  char acReq[1024];
  char acResp[65536];
  char acTokEph[128];
  int iStatus = 0;
  int64 i64TaskID = 0;
  int64 i64SchedA = 0;

  /* 1. 工头创建任务 + Worker 提审 + 工头打回 + 再提审 + 工头签收 */
  g_stE.u64FakeMonoMs += 2000ull;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":201,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_create\","
                 "\"arguments\":{\"title\":\"ForemanWaveTask\",\"assignee_bot_id\":%lld}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  i64TaskID = parse_data_int(acResp, "/result/data/id");
  ASSERT_TRUE(i64TaskID > 0);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":202,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_submit\","
                 "\"arguments\":{\"task_id\":%lld,\"note\":\"v1\"}}}",
                 (long long)i64TaskID);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokWorker, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":203,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_reject\","
                 "\"arguments\":{\"task_id\":%lld,\"reason\":\"fix edge\"}}}",
                 (long long)i64TaskID);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":204,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_submit\","
                 "\"arguments\":{\"task_id\":%lld,\"note\":\"v2\"}}}",
                 (long long)i64TaskID);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokWorker, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":205,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_accept\","
                 "\"arguments\":{\"task_id\":%lld}}}",
                 (long long)i64TaskID);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);

  /* 2. 工头建并行批次 */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":206,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_batch_create\","
                 "\"arguments\":{\"title\":\"Wave1\",\"mode\":\"ALL\","
                 "\"tasks\":[{\"title\":\"Sub1\",\"assignee_bot_id\":%lld}]}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(parse_data_int(acResp, "/result/data/batch_id") > 0);

  /* 3. 工头派生同项目临时分身（无模型/vendor/effort 覆写） */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":207,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_worker_spawn\","
                 "\"arguments\":{\"parent_bot_id\":%lld,\"label\":\"CloneA\"}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  g_stE.i64EphemeralA = parse_data_int(acResp, "/result/data/bot_id");
  ASSERT_TRUE(g_stE.i64EphemeralA > 0);

  /* 3b. 防分身提权：即使钩子误返 foreman，bEphemeral=true 必强降为 WORKER 拒返 403 */
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjA, g_stE.i64EphemeralA, acTokEph, sizeof(acTokEph)),
            DM_OK);
  g_stE.bSpoofEphemeralAsForeman = DM_TRUE;
  ASSERT_EQ(http_post_mcp(u16Port, acTokEph,
                          "{\"jsonrpc\":\"2.0\",\"id\":208,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_task_create\","
                          "\"arguments\":{\"title\":\"eph_escalate\"}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  g_stE.bSpoofEphemeralAsForeman = DM_FALSE;
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  /* 4. 工头退休同项目临时分身（D-2 Option A 允许） */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":209,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_worker_retire\","
                 "\"arguments\":{\"bot_id\":%lld,\"reason\":\"wave_done\"}}}",
                 (long long)g_stE.i64EphemeralA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);

  /* 5. 工头管理同项目日程（创建 -> 列表 -> 删除） */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":210,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_schedule_upsert\","
                 "\"arguments\":{\"expr\":\"every:120s\",\"prompt\":\"check wave\","
                 "\"bot_id\":%lld}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  i64SchedA = parse_data_int(acResp, "/result/data/id");
  ASSERT_TRUE(i64SchedA > 0);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":211,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_schedule_delete\","
                 "\"arguments\":{\"id\":%lld}}}",
                 (long long)i64SchedA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);

  /* 6. 工头读取同项目子工私有记忆 + 列出同项目所有会话 + 同项目发消息 */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":212,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_mem_get\","
                 "\"arguments\":{\"scope\":\"bot\",\"bot_id\":%lld}}}",
                 (long long)g_stE.i64PeerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "peer_secret_A"));

  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman,
                          "{\"jsonrpc\":\"2.0\",\"id\":213,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_chat_list_convs\",\"arguments\":{}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "HiddenGroupA"));

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":214,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_send\","
                 "\"arguments\":{\"target_bot_id\":%lld,\"text\":\"ping peer\","
                 "\"trigger_wake\":false}}}",
                 (long long)g_stE.i64PeerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  return 0;
}

static int run_foreman_blocked_checks(dm_in uint16 u16Port, dm_in const char *pcTokForeman)
{
  char acReq[1024];
  char acResp[65536];
  int iStatus = 0;

  /* 1. P0-2 反静默切模：工头覆写 vendor / model / effort / allow_cooled_down 全拒 403 */
  g_stE.u64FakeMonoMs += 2000ull;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":301,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_worker_spawn\","
                 "\"arguments\":{\"parent_bot_id\":%lld,\"vendor\":\"codex\"}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":302,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_worker_spawn\","
                 "\"arguments\":{\"parent_bot_id\":%lld,\"model\":\"gpt-5\"}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":303,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_worker_spawn\","
                 "\"arguments\":{\"parent_bot_id\":%lld,\"effort\":\"high\"}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":304,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_worker_spawn\","
                 "\"arguments\":{\"parent_bot_id\":%lld,\"allow_cooled_down\":true}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  /* 2. P0-2 禁克隆一级项目管理（按 ID 和按 UID 双路拦截） */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":305,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_worker_spawn\","
                 "\"arguments\":{\"parent_bot_id\":%lld}}}",
                 (long long)g_stE.i64DirA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":306,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_worker_spawn\","
                 "\"arguments\":{\"parent_bot_uid\":\"%s\"}}}",
                 g_stE.acDirAUid);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  /* 3. 禁退休一级项目管理 / 常驻岗 / 跨项目临时分身 */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":307,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_worker_retire\","
                 "\"arguments\":{\"bot_id\":%lld}}}",
                 (long long)g_stE.i64DirA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":308,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_worker_retire\","
                 "\"arguments\":{\"bot_id\":%lld}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(parse_err_code(acResp), BF_CHAT_E_WORKER_NOT_EPHEMERAL);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":309,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_worker_retire\","
                 "\"arguments\":{\"bot_id\":%lld}}}",
                 (long long)g_stE.i64EphemeralB);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  /* 4. P0-2 同项目隔离：跨项目 mem_get / schedule_delete / schedule_upsert / chat_send 全拒 403 */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":310,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_mem_get\","
                 "\"arguments\":{\"scope\":\"bot\",\"bot_id\":%lld}}}",
                 (long long)g_stE.i64ForeignB);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":311,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_schedule_delete\","
                 "\"arguments\":{\"id\":%lld}}}",
                 (long long)g_stE.i64SchedB);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":312,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_schedule_upsert\","
                 "\"arguments\":{\"id\":%lld,\"expr\":\"every:300s\",\"prompt\":\"hijack\"}}}",
                 (long long)g_stE.i64SchedB);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":313,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_send\","
                 "\"arguments\":{\"target_bot_id\":%lld,\"text\":\"cross proj\","
                 "\"trigger_wake\":false}}}",
                 (long long)g_stE.i64DirB);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  /* 5. Director 专属工具与门禁：工头一律 403 */
  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman,
                          "{\"jsonrpc\":\"2.0\",\"id\":314,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_chat_mem_set\","
                          "\"arguments\":{\"scope\":\"global\",\"content\":\"no\"}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":315,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_mem_set\","
                 "\"arguments\":{\"scope\":\"bot\",\"bot_id\":%lld,\"content\":\"hijack\"}}}",
                 (long long)g_stE.i64PeerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman,
                          "{\"jsonrpc\":\"2.0\",\"id\":316,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_proj_set_stages\","
                          "\"arguments\":{\"stages_json\":\"[]\"}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":317,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_bot_switch_exec_device\","
                 "\"arguments\":{\"bot_id\":%lld,\"target_device_id\":\"dev_mac\"}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":318,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                 "\"arguments\":{\"bot_id\":%lld,\"items\":[]}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman,
                          "{\"jsonrpc\":\"2.0\",\"id\":319,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_bot_create\","
                          "\"arguments\":{\"name\":\"RogueBot\"}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":320,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_bot_update\","
                 "\"arguments\":{\"bot_id\":%lld,\"name\":\"Renamed\"}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":321,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_bot_delete\","
                 "\"arguments\":{\"bot_id\":%lld}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":322,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_conv_dissolve\","
                 "\"arguments\":{\"conv_id\":%lld}}}",
                 (long long)g_stE.i64HiddenGroupA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman,
                          "{\"jsonrpc\":\"2.0\",\"id\":323,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_proj_create\","
                          "\"arguments\":{\"name\":\"RogueProj\"}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":324,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_tool_exec\","
                 "\"arguments\":{\"target_device_id\":\"dev_mac\",\"op\":\"file_read\","
                 "\"bot_id\":%lld}}}",
                 (long long)g_stE.i64PeerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);
  return 0;
}

static int run_director_allowed_checks(dm_in uint16 u16Port, dm_in const char *pcTokDirA,
                                       dm_in const char *pcTokDirB)
{
  char acReq[1024];
  char acResp[65536];
  int iStatus = 0;

  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, pcTokDirA,
                          "{\"jsonrpc\":\"2.0\",\"id\":401,\"method\":\"tools/list\"}", &iStatus,
                          acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 200);
  /* BF-639 P0-11B: POST /mcp tools/list 剥离 4 个非 MCP 规范私有元数据键，仅保留标准字段 */
  ASSERT_TRUE(NULL == strstr(acResp, "\"required_tier\""));
  ASSERT_TRUE(NULL == strstr(acResp, "\"manager_only\""));
  ASSERT_TRUE(NULL == strstr(acResp, "\"perm_level\""));
  ASSERT_TRUE(NULL == strstr(acResp, "\"module\""));
  ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_proj_set_stages\""));
  ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_task_batch_create\""));
  ASSERT_TRUE(NULL != strstr(acResp, "\"clear_redlines\""));
  ASSERT_TRUE(NULL != strstr(acResp, "\"force_cancel\""));
  ASSERT_TRUE(NULL != strstr(acResp, "\"target_bot_id\""));

  ASSERT_EQ(http_post_mcp(u16Port, pcTokDirA,
                          "{\"jsonrpc\":\"2.0\",\"id\":402,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_proj_set_stages\","
                          "\"arguments\":{\"stages_json\":"
                          "\"[{\\\"name\\\":\\\"S4\\\",\\\"done\\\":1,\\\"total\\\":2}]\"}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 200);

  ASSERT_EQ(http_post_mcp(u16Port, pcTokDirA,
                          "{\"jsonrpc\":\"2.0\",\"id\":403,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_chat_mem_set\","
                          "\"arguments\":{\"scope\":\"global\",\"content\":\"dir_global\"}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 200);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":404,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_mem_set\","
                 "\"arguments\":{\"scope\":\"bot\",\"bot_id\":%lld,\"content\":\"dir_override\"}}}",
                 (long long)g_stE.i64PeerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokDirA, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);

  /* Director 允许覆写 effort 派生分身 */
  (void)snprintf(
      acReq, sizeof(acReq),
      "{\"jsonrpc\":\"2.0\",\"id\":405,\"method\":\"tools/call\","
      "\"params\":{\"name\":\"botflow_worker_spawn\","
      "\"arguments\":{\"parent_bot_id\":%lld,\"effort\":\"high\",\"label\":\"DirClone\"}}}",
      (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokDirA, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);

  /* Director 允许跨项目主控互通 */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":406,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_send\","
                 "\"arguments\":{\"target_bot_id\":%lld,\"text\":\"director sync\","
                 "\"trigger_wake\":false}}}",
                 (long long)g_stE.i64DirB);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokDirA, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);

  /* 跨项目日程隔离：DirA 不能删 ProjB 日程，DirB 可删 ProjB 日程 */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":407,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_schedule_delete\","
                 "\"arguments\":{\"id\":%lld}}}",
                 (long long)g_stE.i64SchedB);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokDirA, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  ASSERT_EQ(http_post_mcp(u16Port, pcTokDirB, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  return 0;
}

static int run_batch_accept_echo_checks(dm_in uint16 u16Port, dm_in const char *pcTokDirA,
                                        dm_in const char *pcTokForeman,
                                        dm_in const char *pcTokWorker)
{
  char acReq[1024];
  char acResp[65536];
  int iStatus = 0;
  int64 i64Tid1 = 0;
  int64 i64Tid2 = 0;

  /* 1. 工头自建批次并亲自签收最后子任务 -> bf_task_accept_by 识别工头 ID，精准抑制自回声 */
  g_stE.u64FakeMonoMs += 2000ull;
  g_stE.u32BatchDoneCnt = 0u;
  g_stE.i64LastBatchWakeBotID = 0;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":501,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_batch_create\","
                 "\"arguments\":{\"title\":\"EchoSuppressWave\",\"mode\":\"ALL\","
                 "\"tasks\":[{\"title\":\"SubSelf\",\"assignee_bot_id\":%lld}]}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  i64Tid1 = parse_data_int(acResp, "/result/data/task_ids/0");
  ASSERT_TRUE(i64Tid1 > 0);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":502,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_submit\","
                 "\"arguments\":{\"task_id\":%lld,\"note\":\"done1\"}}}",
                 (long long)i64Tid1);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokWorker, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":503,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_accept\","
                 "\"arguments\":{\"task_id\":%lld}}}",
                 (long long)i64Tid1);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "\"batch_done\":true"));
  ASSERT_EQ(g_stE.u32BatchDoneCnt, 0u);

  /* 2. 工头建批次但由一级项目管理代签收 -> 签收方 != 唤醒方，应正常唤醒工头 */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":504,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_batch_create\","
                 "\"arguments\":{\"title\":\"CrossAcceptWave\",\"mode\":\"ALL\","
                 "\"tasks\":[{\"title\":\"SubCross\",\"assignee_bot_id\":%lld}]}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  i64Tid2 = parse_data_int(acResp, "/result/data/task_ids/0");
  ASSERT_TRUE(i64Tid2 > 0);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":505,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_submit\","
                 "\"arguments\":{\"task_id\":%lld,\"note\":\"done2\"}}}",
                 (long long)i64Tid2);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokWorker, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":506,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_accept\","
                 "\"arguments\":{\"task_id\":%lld}}}",
                 (long long)i64Tid2);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokDirA, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "\"batch_done\":true"));
  ASSERT_EQ(g_stE.u32BatchDoneCnt, 1u);
  ASSERT_EQ(g_stE.i64LastBatchWakeBotID, g_stE.i64ForemanA);
  return 0;
}

static int run_handoff_clean_gate_checks(dm_in uint16 u16Port, dm_in const char *pcTokDirA,
                                         dm_in const char *pcTokForeman,
                                         dm_in const char *pcTokWorker)
{
  char acReq[1024];
  char acResp[65536];
  int iStatus = 0;

  /* 0. 非法 mode 字符串一律 400 BF_MCP_E_BAD_REQ */
  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, pcTokDirA,
                          "{\"jsonrpc\":\"2.0\",\"id\":600,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                          "\"arguments\":{\"mode\":\"bogus\"}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 400);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_BAD_REQ);

  /* 1. Worker clean on self -> 403 BF_MCP_E_FORBIDDEN */
  ASSERT_EQ(http_post_mcp(u16Port, pcTokWorker,
                          "{\"jsonrpc\":\"2.0\",\"id\":601,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                          "\"arguments\":{\"mode\":\"clean\"}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  /* 1b. Worker handoff on another bot -> 403 BF_MCP_E_FORBIDDEN */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":602,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                 "\"arguments\":{\"mode\":\"handoff\",\"target_bot_id\":%lld}}}",
                 (long long)g_stE.i64PeerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokWorker, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  /* 2. Foreman clean on self -> 403 BF_MCP_E_FORBIDDEN */
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman,
                          "{\"jsonrpc\":\"2.0\",\"id\":603,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                          "\"arguments\":{\"mode\":\"clean\"}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  /* 3. Foreman clean on same-project worker -> 403 BF_MCP_E_FORBIDDEN */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":604,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                 "\"arguments\":{\"mode\":\"clean\",\"target_bot_id\":%lld}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  /* 4. Foreman handoff on self -> 200 ALLOWED */
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman,
                          "{\"jsonrpc\":\"2.0\",\"id\":605,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                          "\"arguments\":{\"mode\":\"handoff\",\"summary\":\"foreman self shift\","
                          "\"defer_after_turn\":false}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "\"ok\":true"));
  ASSERT_EQ(parse_data_int(acResp, "/result/data/bot_id"), g_stE.i64ForemanA);

  /* 5. Foreman handoff on same-project subordinate worker -> 200 ALLOWED */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":606,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                 "\"arguments\":{\"mode\":\"handoff\",\"target_bot_id\":%lld,"
                 "\"summary\":\"foreman rotate worker\",\"defer_after_turn\":false}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "\"ok\":true"));
  ASSERT_EQ(parse_data_int(acResp, "/result/data/bot_id"), g_stE.i64WorkerA);

  /* 6a. Foreman handoff on Tier-1 Director -> 403 BF_MCP_E_FORBIDDEN */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":607,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                 "\"arguments\":{\"mode\":\"handoff\",\"target_bot_id\":%lld}}}",
                 (long long)g_stE.i64DirA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  /* 6b. Foreman handoff on another Foreman -> 403 BF_MCP_E_FORBIDDEN */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":608,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                 "\"arguments\":{\"mode\":\"handoff\",\"target_bot_id\":%lld}}}",
                 (long long)g_stE.i64ForemanA2);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  /* 6c. Foreman handoff on cross-project worker -> 403 BF_MCP_E_FORBIDDEN */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":609,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                 "\"arguments\":{\"mode\":\"handoff\",\"target_bot_id\":%lld}}}",
                 (long long)g_stE.i64ForeignB);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  /* 7. Director clean on same-project Foreman -> 200 ALLOWED */
  g_stE.u64FakeMonoMs += 2000ull;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":610,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                 "\"arguments\":{\"mode\":\"clean\",\"target_bot_id\":%lld,"
                 "\"clear_redlines\":true,\"force_cancel\":false}}}",
                 (long long)g_stE.i64ForemanA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokDirA, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "\"ok\":true"));
  ASSERT_TRUE(NULL != strstr(acResp, "\"mode\":\"clean\""));
  ASSERT_EQ(parse_data_int(acResp, "/result/data/bot_id"), g_stE.i64ForemanA);

  /* 8. Director clean on cross-project bot -> 403 BF_MCP_E_FORBIDDEN */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":611,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                 "\"arguments\":{\"mode\":\"clean\",\"target_bot_id\":%lld}}}",
                 (long long)g_stE.i64ForeignB);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokDirA, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  /* 9a. Worker handoff with clear_redlines=true -> 403 BF_MCP_E_FORBIDDEN */
  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, pcTokWorker,
                          "{\"jsonrpc\":\"2.0\",\"id\":612,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                          "\"arguments\":{\"mode\":\"handoff\",\"clear_redlines\":true}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);
  ASSERT_TRUE(NULL != strstr(acResp, "clearing redlines requires Tier-1 director"));

  /* 9b. Foreman handoff with clear_redlines=true (self & subordinate) -> 403 BF_MCP_E_FORBIDDEN */
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman,
                          "{\"jsonrpc\":\"2.0\",\"id\":613,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                          "\"arguments\":{\"mode\":\"handoff\",\"clear_redlines\":true}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);
  ASSERT_TRUE(NULL != strstr(acResp, "clearing redlines requires Tier-1 director"));

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":614,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                 "\"arguments\":{\"mode\":\"handoff\",\"target_bot_id\":%lld,"
                 "\"clear_redlines\":true}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);
  ASSERT_TRUE(NULL != strstr(acResp, "clearing redlines requires Tier-1 director"));

  /* 10a. Foreman cross-bot handoff sets bManual=DM_FALSE -> respects bCircuitOpen */
  g_stE.u64FakeMonoMs += 2000ull;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":615,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                 "\"arguments\":{\"mode\":\"handoff\",\"target_bot_id\":%lld,"
                 "\"blocker_fp\":\"fp_cb_test\",\"defer_after_turn\":false}}}",
                 (long long)g_stE.i64PeerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "\"ok\":true"));

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":616,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                 "\"arguments\":{\"mode\":\"handoff\",\"target_bot_id\":%lld,"
                 "\"blocker_fp\":\"fp_cb_test\",\"defer_after_turn\":false}}}",
                 (long long)g_stE.i64PeerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "\"ok\":true"));

  /* 3rd same blocker_fp trips bCircuitOpen=DM_TRUE (hourly count stays 2 < 3) */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":617,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                 "\"arguments\":{\"mode\":\"handoff\",\"target_bot_id\":%lld,"
                 "\"blocker_fp\":\"fp_cb_test\",\"defer_after_turn\":false}}}",
                 (long long)g_stE.i64PeerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(parse_err_code(acResp), DM_BUSY);
  ASSERT_TRUE(NULL == strstr(acResp, "\"ok\":true"));

  /* Subsequent Foreman cross-bot handoff WITHOUT blocker_fp STILL blocked by bCircuitOpen */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":618,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                 "\"arguments\":{\"mode\":\"handoff\",\"target_bot_id\":%lld,"
                 "\"defer_after_turn\":false}}}",
                 (long long)g_stE.i64PeerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(parse_err_code(acResp), DM_BUSY);
  ASSERT_TRUE(NULL == strstr(acResp, "\"ok\":true"));

  /* 10b. Foreman cross-bot handoff respects BF_CHAT_HANDOFF_HOURLY_CAP (3/h) on WorkerA
   * (WorkerA already had 1 handoff in step 5; 2 more reach 3/h, 4th MUST return DM_BUSY) */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":619,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                 "\"arguments\":{\"mode\":\"handoff\",\"target_bot_id\":%lld,"
                 "\"summary\":\"shift2\",\"defer_after_turn\":false}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "\"ok\":true"));

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":620,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                 "\"arguments\":{\"mode\":\"handoff\",\"target_bot_id\":%lld,"
                 "\"summary\":\"shift3\",\"defer_after_turn\":false}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "\"ok\":true"));

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":621,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                 "\"arguments\":{\"mode\":\"handoff\",\"target_bot_id\":%lld,"
                 "\"summary\":\"shift4_over_cap\",\"defer_after_turn\":false}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokForeman, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(parse_err_code(acResp), DM_BUSY);
  ASSERT_TRUE(NULL == strstr(acResp, "\"ok\":true"));

  /* Tier-1 Director cross-bot handoff STILL retains bManual=DM_TRUE override */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":622,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_handoff_trigger\","
                 "\"arguments\":{\"mode\":\"handoff\",\"target_bot_id\":%lld,"
                 "\"summary\":\"director_override\",\"defer_after_turn\":false}}}",
                 (long long)g_stE.i64WorkerA);
  ASSERT_EQ(http_post_mcp(u16Port, pcTokDirA, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "\"ok\":true"));
  return 0;
}

int main(void)
{
  char acDir[256];
  char acDbPath[320];
  char acTokDirA[128];
  char acTokDirB[128];
  char acTokForemanA[128];
  char acTokWorkerA[128];
  char acReq[512];
  char acResp[65536];
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_biz_task_hooks_st stTaskHooks;
  bf_biz_tool_opt_st stToolOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_mcp_opt_st stMcpOpt;
  uint16 u16Port = 0u;
  int iRc = DM_OK;
  int iTry = 0;
  int iStatus = 0;
  size_t uLeak = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  memset(&g_stE, 0, sizeof(g_stE));
  g_stE.u64FakeMonoMs = 100000ull;

  (void)snprintf(acDir, sizeof(acDir), "/tmp/bf_mcp_3tier_%llu",
                 (unsigned long long)(dm_hrtime() % 1000000ull));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/mcp3tier.db", acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0755), DM_OK);

  ASSERT_EQ(dm_link_init(), DM_OK);
  ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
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
  memset(&stTaskHooks, 0, sizeof(stTaskHooks));
  stTaskHooks.pfOnBatchDone = hook_on_batch_done;
  stTaskHooks.pvUser = &g_stE;
  ASSERT_EQ(bf_biz_task_init(&stTaskHooks), DM_OK);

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
  stClOpt.pcLocalHarnessesJson = "[{\"vendor\":\"claude\",\"enabled\":true,\"status\":\"ok\"}]";
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  ASSERT_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  {
    bf_ws_proj_create_req_st stPR;
    bf_chat_bot_create_in_st stBR;
    bf_chat_conv_create_in_st stCR;
    int64 ai64Mem[2];

    memset(&stPR, 0, sizeof(stPR));
    stPR.pcName = "ProjA";
    stPR.pcWorkDir = acDir;
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_ws_proj_create(&stPR, on_proj_created, &g_stE), DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    g_stE.i64ProjA = g_stE.i64AsyncID;

    stPR.pcName = "ProjB";
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_ws_proj_create(&stPR, on_proj_created, &g_stE), DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    g_stE.i64ProjB = g_stE.i64AsyncID;

    memset(&stBR, 0, sizeof(stBR));
    stBR.i64ProjID = g_stE.i64ProjA;
    stBR.pcVendor = "claude";
    stBR.pcExecDeviceID = "dev_mac";
    stBR.pcName = "DirectorA";
    stBR.pcRole = "director";
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_bot_create(&stBR, on_bot_created, &g_stE), DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    g_stE.i64DirA = g_stE.i64AsyncID;
    (void)snprintf(g_stE.acDirAUid, sizeof(g_stE.acDirAUid), "%s", g_stE.acAsyncUid);

    stBR.pcName = "ForemanA";
    stBR.pcRole = "foreman";
    stBR.pcOrgRole = BF_CHAT_ORG_ROLE_FOREMAN;
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_bot_create(&stBR, on_bot_created, &g_stE), DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    g_stE.i64ForemanA = g_stE.i64AsyncID;

    stBR.pcName = "ForemanA2";
    stBR.pcRole = "foreman";
    stBR.pcOrgRole = BF_CHAT_ORG_ROLE_FOREMAN;
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_bot_create(&stBR, on_bot_created, &g_stE), DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    g_stE.i64ForemanA2 = g_stE.i64AsyncID;

    stBR.pcOrgRole = BF_CHAT_ORG_ROLE_WORKER;
    stBR.pcName = "WorkerA";
    stBR.pcRole = "coder";
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_bot_create(&stBR, on_bot_created, &g_stE), DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    g_stE.i64WorkerA = g_stE.i64AsyncID;

    stBR.pcName = "PeerA";
    stBR.pcRole = "qa";
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_bot_create(&stBR, on_bot_created, &g_stE), DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    g_stE.i64PeerA = g_stE.i64AsyncID;

    stBR.i64ProjID = g_stE.i64ProjB;
    stBR.pcName = "DirectorB";
    stBR.pcRole = "director";
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_bot_create(&stBR, on_bot_created, &g_stE), DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    g_stE.i64DirB = g_stE.i64AsyncID;

    stBR.pcName = "ForeignB";
    stBR.pcRole = "coder";
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_bot_create(&stBR, on_bot_created, &g_stE), DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    g_stE.i64ForeignB = g_stE.i64AsyncID;

    /* 写入同项目与跨项目 Bot 私有记忆 */
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_mem_set("bot", g_stE.i64PeerA, "peer_secret_A", 13u, DM_FALSE, g_stE.i64ProjA,
                              g_stE.i64PeerA, on_mem_set, &g_stE),
              DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);

    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_mem_set("bot", g_stE.i64ForeignB, "foreign_secret_B", 16u, DM_FALSE,
                              g_stE.i64ProjB, g_stE.i64ForeignB, on_mem_set, &g_stE),
              DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);

    /* 创建仅含 DirectorA + PeerA 的群聊（验证 Worker 看不到、Foreman 看得到） */
    ai64Mem[0] = g_stE.i64DirA;
    ai64Mem[1] = g_stE.i64PeerA;
    memset(&stCR, 0, sizeof(stCR));
    stCR.i64ProjID = g_stE.i64ProjA;
    stCR.pcKind = "named_group";
    stCR.pcTitle = "HiddenGroupA";
    stCR.pi64MemberBotIDs = ai64Mem;
    stCR.u32MemberCount = 2u;
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_conv_create(&stCR, on_conv_created, &g_stE), DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    g_stE.i64HiddenGroupA = g_stE.i64AsyncID;
  }

  ASSERT_EQ(gate_token_issue(g_stE.i64ProjA, g_stE.i64DirA, acTokDirA, sizeof(acTokDirA)), DM_OK);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjB, g_stE.i64DirB, acTokDirB, sizeof(acTokDirB)), DM_OK);
  ASSERT_EQ(
      gate_token_issue(g_stE.i64ProjA, g_stE.i64ForemanA, acTokForemanA, sizeof(acTokForemanA)),
      DM_OK);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjA, g_stE.i64WorkerA, acTokWorkerA, sizeof(acTokWorkerA)),
            DM_OK);

  for (iTry = 0; iTry < 16; iTry++)
  {
    u16Port = (uint16)(26000u + (uint16)((dm_hrtime() + (uint64)iTry * 31ull) % 12000ull));
    memset(&stMcpOpt, 0, sizeof(stMcpOpt));
    stMcpOpt.u16Port = u16Port;
    stMcpOpt.u32RateLimitPerSec = 100u;
    stMcpOpt.pfIsManagerBot = hook_is_manager;
    stMcpOpt.pfIsForemanBot = hook_is_foreman;
    stMcpOpt.pfNowMonoMs = hook_mono_ms;
    stMcpOpt.pvUser = &g_stE;
    iRc = bf_api_mcp_start(&stMcpOpt);
    if (DM_OK == iRc)
    {
      break;
    }
  }
  ASSERT_EQ(iRc, DM_OK);

  /* 在 ProjB 内预置一个日程与一个临时分身供跨项目越权测试 */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_schedule_upsert\","
                 "\"arguments\":{\"expr\":\"every:300s\",\"prompt\":\"projB job\","
                 "\"bot_id\":%lld}}}",
                 (long long)g_stE.i64ForeignB);
  ASSERT_EQ(http_post_mcp(u16Port, acTokDirB, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  g_stE.i64SchedB = parse_data_int(acResp, "/result/data/id");
  ASSERT_TRUE(g_stE.i64SchedB > 0);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_worker_spawn\","
                 "\"arguments\":{\"parent_bot_id\":%lld,\"label\":\"CloneB\"}}}",
                 (long long)g_stE.i64ForeignB);
  ASSERT_EQ(http_post_mcp(u16Port, acTokDirB, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  g_stE.i64EphemeralB = parse_data_int(acResp, "/result/data/bot_id");
  ASSERT_TRUE(g_stE.i64EphemeralB > 0);

  ASSERT_EQ(verify_registry_matrix(), 0);
  ASSERT_EQ(run_worker_denied_checks(u16Port, acTokWorkerA), 0);
  ASSERT_EQ(run_foreman_allowed_checks(u16Port, acTokForemanA, acTokWorkerA), 0);
  ASSERT_EQ(run_foreman_blocked_checks(u16Port, acTokForemanA), 0);
  ASSERT_EQ(run_director_allowed_checks(u16Port, acTokDirA, acTokDirB), 0);
  ASSERT_EQ(run_batch_accept_echo_checks(u16Port, acTokDirA, acTokForemanA, acTokWorkerA), 0);
  ASSERT_EQ(run_handoff_clean_gate_checks(u16Port, acTokDirA, acTokForemanA, acTokWorkerA), 0);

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

  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[PASS] test_mcp_foreman_perm_and_isolation (0 bytes leaked)\n");
  return 0;
}
