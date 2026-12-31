/**
 ******************************************************************************
 * @file    test_api_mcp_server.c
 * @brief   L4 本地 MCP Streamable HTTP + SSE 服务全量单元测试：
 *          1. 真实 127.0.0.1 回环 HTTP POST /mcp + GET /mcp (SSE)；
 *          2. 24 项内置 MCP 工具元数据注册表与 tools/list 校验；
 *          3. M4 Bearer Token 鉴权（-204001）、坏 JSON/入参（-204002）、
 *             普通 Bot 越权调 botflow_bot_switch_exec_device / set_managed_devices /
 *             全局记忆写（-204003）、单 Bot 速率超限（-204004）；
 *          4. 管理 Bot 成功切换主运行电脑（B5 6427 + 合并续跑积压队列）、配置纳管电脑、
 *             botflow_cluster_nodes、botflow_tool_exec 4 道安全关；
 *          5. botflow_chat_send (trigger_wake:false + -207013 防乒乓)、
 *             botflow_chat_mem_set、botflow_task_create/submit/decision_create；
 *          6. 退出时 dm_mem_leaked_bytes() == 0。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include "../../common/bf_test_db_fixture.h"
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
#include "svc/push/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/sync/bf_wire_gen.h"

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

#define ASSERT_STR_EQ(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    const char *_sa = (a);                                                                         \
    const char *_sb = (b);                                                                         \
    if ((NULL == _sa) || (NULL == _sb) || (0 != strcmp(_sa, _sb)))                                 \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: '%s' != '%s'\n", __FILE__, __LINE__,                          \
              (NULL != _sa) ? _sa : "(null)", (NULL != _sb) ? _sb : "(null)");                     \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

static uint32 g_u32Bf603CloseCbCount = 0u;
static dm_conn_id_t g_u64Bf603LastClosedConn = DM_CONN_ID_INVALID;

static void bf603_on_conn_close_spy(dm_in dm_conn_id_t u64ConnID)
{
  g_u32Bf603CloseCbCount++;
  g_u64Bf603LastClosedConn = u64ConnID;
  bf_api_mcp_on_conn_close(u64ConnID);
}

/* ========================================================================== */
/* 纯 DM 跨平台回环 HTTP 客户端（零 OS 套接字头、零裸 malloc/free）            */
/* ========================================================================== */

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
  bool_t bSseMode;
  bool_t bSseSentBroadcast;
  int iErr;
} http_cli_ctx_st;

static void cli_on_close(dm_io dm_handle_st *pstH)
{
  (void)pstH;
  return;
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
  return;
}

static void cli_on_timeout(dm_io dm_timer_st *pstT)
{
  http_cli_ctx_st *pstC = container_of(pstT, http_cli_ctx_st, stTimer);
  pstC->iErr = DM_TIMEOUT;
  cli_finish(pstC);
  return;
}

static void cli_on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstBuf)
{
  (void)pstH;
  (void)uSug;
  pstBuf->base = (char *)dm_malloc_tag(4096u, BF_MEM_TAG_HTTP);
  pstBuf->len = (NULL != pstBuf->base) ? 4096u : 0u;
  return;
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

  if (DM_TRUE == pstC->bSseMode)
  {
    if ((DM_TRUE != pstC->bSseSentBroadcast) &&
        (NULL != strstr(pstC->acResp + uHdrBytes, "event: endpoint")))
    {
      pstC->bSseSentBroadcast = DM_TRUE;
      (void)bf_api_mcp_sse_broadcast("mcp_ping", "{\"ok\":true}");
    }
    if (NULL != strstr(pstC->acResp + uHdrBytes, "event: mcp_ping"))
    {
      size_t uCopy =
          (uBodyAvail < (sizeof(pstC->acBody) - 1u)) ? uBodyAvail : (sizeof(pstC->acBody) - 1u);
      memcpy(pstC->acBody, pstC->acResp + uHdrBytes, uCopy);
      pstC->acBody[uCopy] = '\0';
      pstC->uBodyLen = uCopy;
      cli_finish(pstC);
    }
    return;
  }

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
  return;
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
  return;
}

static void cli_on_write(dm_io dm_write_st *pstReq, dm_in int iStatus)
{
  http_cli_ctx_st *pstC = container_of(pstReq, http_cli_ctx_st, stWrite);
  if (0 != iStatus)
  {
    pstC->iErr = iStatus;
    cli_finish(pstC);
  }
  return;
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
  return;
}

typedef struct sse_conc_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  const char *pcReq;
  size_t uReqLen;
  char acResp[512];
  size_t uRespLen;
  int iHttpStatus;
  bool_t bGotHdr;
  bool_t bClosing;
  bool_t bClosed;
} sse_conc_cli_st;

static void sse_conc_on_close(dm_io dm_handle_st *pstH)
{
  sse_conc_cli_st *pstC = container_of((dm_tcp_st *)pstH, sse_conc_cli_st, stTcp);
  pstC->bClosed = DM_TRUE;
}

static void sse_conc_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                             dm_in const dm_buf_st *pstBuf)
{
  sse_conc_cli_st *pstC = container_of((dm_tcp_st *)pstS, sse_conc_cli_st, stTcp);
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
    if ((DM_FALSE == pstC->bGotHdr) && (NULL != strstr(pstC->acResp, "\r\n\r\n")))
    {
      (void)sscanf(pstC->acResp, "HTTP/1.%*d %d", &pstC->iHttpStatus);
      pstC->bGotHdr = DM_TRUE;
    }
  }
  if (NULL != pstBuf->base)
  {
    dm_free_tag(pstBuf->base);
  }
}

static void sse_conc_on_write(dm_io dm_write_st *pstReq, dm_in int iStatus)
{
  (void)pstReq;
  (void)iStatus;
}

static void sse_conc_on_connect(dm_io dm_connect_st *pstConn, dm_in int iStatus)
{
  sse_conc_cli_st *pstC = container_of(pstConn, sse_conc_cli_st, stConn);
  dm_buf_st stBuf;
  if (0 != iStatus)
  {
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, cli_on_alloc, sse_conc_on_read);
  stBuf.base = (char *)pstC->pcReq;
  stBuf.len = (unsigned int)pstC->uReqLen;
  (void)dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stBuf, 1u, sse_conc_on_write);
}

static int http_do_req(dm_in uint16 u16Port, dm_in const char *pcMethod, dm_in const char *pcPath,
                       dm_in const char *pcBearerOpt, dm_in const char *pcBodyOpt,
                       dm_in bool_t bSseMode, dm_out int *piStatusOut, dm_out char *pcBodyOut,
                       dm_in size_t uBodyCap)
{
  http_cli_ctx_st stC;
  struct sockaddr_in stAddr;
  size_t uBodyLen = (NULL != pcBodyOpt) ? strlen(pcBodyOpt) : 0u;
  char *pcRaw = NULL;
  int iN = 0;

  memset(&stC, 0, sizeof(stC));
  stC.bSseMode = bSseMode;
  pcRaw = (char *)dm_malloc_tag(uBodyLen + 512u, BF_MEM_TAG_HTTP);
  if (NULL == pcRaw)
  {
    return DM_ALLOC;
  }
  if (NULL != pcBearerOpt)
  {
    iN = snprintf(pcRaw, uBodyLen + 512u,
                  "%s %s HTTP/1.1\r\n"
                  "Host: 127.0.0.1:%u\r\n"
                  "Authorization: Bearer %s\r\n"
                  "Content-Type: application/json\r\n"
                  "Content-Length: %zu\r\n"
                  "Connection: close\r\n\r\n%s",
                  pcMethod, pcPath, (unsigned)u16Port, pcBearerOpt, uBodyLen,
                  (NULL != pcBodyOpt) ? pcBodyOpt : "");
  }
  else
  {
    iN = snprintf(pcRaw, uBodyLen + 512u,
                  "%s %s HTTP/1.1\r\n"
                  "Host: 127.0.0.1:%u\r\n"
                  "Content-Type: application/json\r\n"
                  "Content-Length: %zu\r\n"
                  "Connection: close\r\n\r\n%s",
                  pcMethod, pcPath, (unsigned)u16Port, uBodyLen,
                  (NULL != pcBodyOpt) ? pcBodyOpt : "");
  }
  stC.pcReq = pcRaw;
  stC.uReqLen = (iN > 0) ? (size_t)iN : 0u;

  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  (void)dm_tcp_init(dm_default_loop(), &stC.stTcp);
  (void)dm_timer_init(dm_default_loop(), &stC.stTimer);
  (void)dm_timer_start(&stC.stTimer, cli_on_timeout, 5000u, 0u);
  (void)dm_tcp_connect(&stC.stConn, &stC.stTcp, (const struct sockaddr *)&stAddr, cli_on_connect);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  /* 排空刚关闭的 TCP 与 Timer 句柄 */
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
  return;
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
  return;
}

/* ========================================================================== */
/* 测试业务桩（连接 B2 与 B5 钩子）                                            */
/* ========================================================================== */

typedef void (*bf_dfx_log_sink_fn)(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                   dm_io void *pvUser);
extern void bf_dfx_log_set_sink(dm_in bf_dfx_log_sink_fn pfSink, dm_io void *pvUser);

typedef struct test_env
{
  int64 i64ProjID;
  int64 i64OtherProjID;
  int64 i64OtherProjBotID;
  int64 i64OtherProjMgrBotID;
  int64 i64MgrBotID;
  int64 i64MgrDmConvID;
  int64 i64NormalBotID;
  int64 i64NormalDmConvID;
  int64 i64WorkerBotID;
  int64 i64DmConvID;
  int64 i64GroupConvID;
  char acWorkerExecDev[64];
  int64 i64WorkerBindEpoch;
  uint32 u32WorkerQueued;
  uint32 u32WakeCalls;
  uint32 u32SwitchHookCalls;
  uint64 u64FakeMonoMs;
  uint64 u64FakeHumanIdleMs;
  uint32 u32CuaExecCalls;
  uint32 u32CdpCalls;
  int iCdpMockRc;
  char acLastCdpMethod[64];
  char acLastCdpParams[256];
  uint32 u32DfxCount;
  char acLastDfxLine[512];
  bool_t bAsyncDone;
  int iAsyncRc;
  int64 i64AsyncID;
} test_env_st;

static test_env_st g_stEnv;

typedef struct l2a_mcp_handoff_wait
{
  bool_t bDone;
  int iRc;
  int64 i64TurnID;
  bool_t bPending;
  char acBuf[2048];
} l2a_mcp_handoff_wait_st;

static void l2a_on_msg_send(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut,
                            dm_io void *pvUser)
{
  l2a_mcp_handoff_wait_st *pstW = (l2a_mcp_handoff_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->i64TurnID = (NULL != pstOut) ? pstOut->i64TurnID : 0;
  pstW->bDone = DM_TRUE;
}

static void l2a_on_turn_finish(dm_in int iRc, dm_in int64 i64MsgID, dm_in const char *pcUid,
                               dm_io void *pvUser)
{
  l2a_mcp_handoff_wait_st *pstW = (l2a_mcp_handoff_wait_st *)pvUser;
  (void)i64MsgID;
  (void)pcUid;
  pstW->iRc = iRc;
  pstW->bDone = DM_TRUE;
}

static void l2a_on_peek(dm_in int iRc, dm_in bool_t bPending, dm_in const char *pcPre,
                        dm_in size_t uLen, dm_io void *pvUser)
{
  l2a_mcp_handoff_wait_st *pstW = (l2a_mcp_handoff_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->bPending = bPending;
  if ((NULL != pcPre) && (uLen > 0u))
  {
    size_t uCp = (uLen < sizeof(pstW->acBuf) - 1u) ? uLen : (sizeof(pstW->acBuf) - 1u);
    memcpy(pstW->acBuf, pcPre, uCp);
    pstW->acBuf[uCp] = '\0';
  }
  else
  {
    pstW->acBuf[0] = '\0';
  }
  pstW->bDone = DM_TRUE;
}

static bool_t hook_is_manager_bot(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  test_env_st *pstE = (test_env_st *)pvUser;
  if (((i64ProjID == pstE->i64ProjID) || (i64ProjID <= 0)) && (i64BotID == pstE->i64MgrBotID))
  {
    return DM_TRUE;
  }
  if ((pstE->i64OtherProjMgrBotID > 0) &&
      ((i64ProjID == pstE->i64OtherProjID) || (i64ProjID <= 0)) &&
      (i64BotID == pstE->i64OtherProjMgrBotID))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

typedef struct anom1_fwd_wire
{
  uint32 u32SwitchCalls;
  uint32 u32ManagedCalls;
  char acLastBody[512];
} anom1_fwd_wire_st;

static uint32 anom1_get_u32_be(dm_in const uint8 au8In[4])
{
  return ((uint32)au8In[0] << 24u) | ((uint32)au8In[1] << 16u) | ((uint32)au8In[2] << 8u) |
         (uint32)au8In[3];
}

static void anom1_put_u32_be(dm_out uint8 au8Out[4], dm_in uint32 u32V)
{
  au8Out[0] = (uint8)((u32V >> 24u) & 0xFFu);
  au8Out[1] = (uint8)((u32V >> 16u) & 0xFFu);
  au8Out[2] = (uint8)((u32V >> 8u) & 0xFFu);
  au8Out[3] = (uint8)(u32V & 0xFFu);
}

static int anom1_primary_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                                 dm_in const uint8 *pu8Frame, dm_in uint32 u32Len,
                                 dm_io void *pvUser)
{
  anom1_fwd_wire_st *pstW = (anom1_fwd_wire_st *)pvUser;
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32ReqID = 0u;
  uint32 u32LinkID = 0u;
  size_t uOff = 0u;
  size_t uBodyLen = 0u;
  char acResp[256];
  uint8 au8RespPay[512];
  size_t uSrcL = 0u;
  size_t uDstL = 0u;
  size_t uRespLen = 0u;

  if ((BF_CHAN_ID_RPC != u8ChanID) || (u32Len < DM_FRAME_HEAD))
    return DM_OK;
  memset(&stHead, 0, sizeof(stHead));
  if ((DM_OK != dm_frame_get(pu8Frame, &stHead)) ||
      (BF_SYNC_RPC_OP_REQ != stHead.u.stNotify.u16TopicID) || (stHead.u32Len < 10u))
    return DM_OK;
  pu8Pay = pu8Frame + DM_FRAME_HEAD;
  u32ReqID = anom1_get_u32_be(pu8Pay);
  u32LinkID = anom1_get_u32_be(pu8Pay + 4u);
  uOff = 10u + (size_t)pu8Pay[8u] + (size_t)pu8Pay[9u];
  if (uOff > stHead.u32Len)
    return DM_OK;
  uBodyLen = (size_t)stHead.u32Len - uOff;
  if (uBodyLen >= sizeof(pstW->acLastBody))
    uBodyLen = sizeof(pstW->acLastBody) - 1u;
  memcpy(pstW->acLastBody, pu8Pay + uOff, uBodyLen);
  pstW->acLastBody[uBodyLen] = '\0';

  if (BF_RPC_BOT_EXEC_DEVICE_SWITCH == u32LinkID)
  {
    pstW->u32SwitchCalls++;
    (void)snprintf(acResp, sizeof(acResp),
                   "{\"ok\":true,\"bot_id\":777,\"exec_device_id\":\"dev_win11\","
                   "\"bind_epoch\":9,\"state\":\"committed\",\"dispatched_queued\":1}");
  }
  else if (BF_RPC_BOT_MANAGED_DEVICES_SET == u32LinkID)
  {
    pstW->u32ManagedCalls++;
    (void)snprintf(acResp, sizeof(acResp), "{\"ok\":true,\"managed_count\":2}");
  }
  else
  {
    return DM_OK;
  }
  uSrcL = strlen(pcPeerID);
  uDstL = strlen(g_stSync.acLocalDevID);
  uRespLen = strlen(acResp);
  anom1_put_u32_be(au8RespPay, u32ReqID);
  anom1_put_u32_be(au8RespPay + 4u, 0u);
  au8RespPay[8u] = (uint8)uSrcL;
  au8RespPay[9u] = (uint8)uDstL;
  memcpy(au8RespPay + 10u, pcPeerID, uSrcL);
  memcpy(au8RespPay + 10u + uSrcL, g_stSync.acLocalDevID, uDstL);
  memcpy(au8RespPay + 10u + uSrcL + uDstL, acResp, uRespLen);
  sync__rpc_on_frame(pcPeerID, BF_SYNC_RPC_OP_RESP, 0u, au8RespPay,
                     (uint32)(10u + uSrcL + uDstL + uRespLen));
  return DM_OK;
}

static uint64 hook_mono_ms(dm_io void *pvUser)
{
  test_env_st *pstE = (test_env_st *)pvUser;
  return pstE->u64FakeMonoMs;
}

static uint64 hook_cua_idle_ms(dm_io void *pvUser)
{
  test_env_st *pstE = (test_env_st *)pvUser;
  return pstE->u64FakeHumanIdleMs;
}

static int hook_cua_exec(dm_in const bf_tool_cua_action_req_st *pstReq, dm_io void *pvUser)
{
  test_env_st *pstE = (test_env_st *)pvUser;
  (void)pstReq;
  pstE->u32CuaExecCalls++;
  return DM_OK;
}

static int hook_on_exec_switched(dm_in int64 i64BotID, dm_in const char *pcNewDev,
                                 dm_in int64 i64NewEpoch, dm_in uint32 u32Dispatched,
                                 dm_io void *pvUser)
{
  test_env_st *pstE = (test_env_st *)pvUser;
  (void)i64BotID;
  (void)pcNewDev;
  (void)i64NewEpoch;
  (void)u32Dispatched;
  pstE->u32SwitchHookCalls++;
  return DM_OK;
}

static void hook_dfx_sink(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                          dm_io void *pvUser)
{
  test_env_st *pstE = (test_env_st *)pvUser;
  (void)eLevel;
  pstE->u32DfxCount++;
  (void)snprintf(pstE->acLastDfxLine, sizeof(pstE->acLastDfxLine), "%s",
                 (NULL != pcLine) ? pcLine : "");
}

static int hook_browser_cdp(dm_in int64 i64ProjID, dm_in const char *pcMethod,
                            dm_in const char *pcUrlOpt, dm_in const char *pcParamsJsonOpt,
                            dm_in uint32 u32TimeoutMs, dm_in bf_mcp_rpc_done_cb pfDone,
                            dm_io void *pvDoneUser, dm_io void *pvUser)
{
  test_env_st *pstE = (test_env_st *)pvUser;
  (void)i64ProjID;
  (void)pcUrlOpt;
  (void)u32TimeoutMs;
  pstE->u32CdpCalls++;
  (void)snprintf(pstE->acLastCdpMethod, sizeof(pstE->acLastCdpMethod), "%s",
                 (NULL != pcMethod) ? pcMethod : "");
  (void)snprintf(pstE->acLastCdpParams, sizeof(pstE->acLastCdpParams), "%s",
                 (NULL != pcParamsJsonOpt) ? pcParamsJsonOpt : "");
  if (DM_OK == pstE->iCdpMockRc)
  {
    static const char s_acOk[] = "{\"ok\":true,\"result\":{\"value\":42}}";
    pfDone(DM_OK, s_acOk, sizeof(s_acOk) - 1u, pvDoneUser);
    return DM_OK;
  }
  pfDone(pstE->iCdpMockRc, NULL, 0u, pvDoneUser);
  return pstE->iCdpMockRc;
}

static int cluster_bot_get(dm_in int64 i64BotID, dm_out bf_cluster_bot_info_st *pstOut,
                           dm_io void *pvUser)
{
  test_env_st *pstE = (test_env_st *)pvUser;
  if (i64BotID != pstE->i64WorkerBotID)
  {
    return DM_NOT_FOUND;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->i64BotID = i64BotID;
  (void)snprintf(pstOut->acVendor, sizeof(pstOut->acVendor), "claude");
  (void)snprintf(pstOut->acExecDeviceID, sizeof(pstOut->acExecDeviceID), "%s",
                 pstE->acWorkerExecDev);
  pstOut->i64BindEpoch = pstE->i64WorkerBindEpoch;
  pstOut->bTurnRunning = DM_FALSE;
  pstOut->u32QueuedCount = pstE->u32WorkerQueued;
  return DM_OK;
}

static int cluster_bot_commit_switch(dm_in int64 i64BotID, dm_in const char *pcTargetDev,
                                     dm_in bool_t bHasExpected, dm_in int64 i64Expected,
                                     dm_out int64 *pi64NewEpoch, dm_io void *pvUser)
{
  test_env_st *pstE = (test_env_st *)pvUser;
  if (i64BotID != pstE->i64WorkerBotID)
  {
    return DM_NOT_FOUND;
  }
  if ((DM_TRUE == bHasExpected) && (i64Expected != pstE->i64WorkerBindEpoch))
  {
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  (void)snprintf(pstE->acWorkerExecDev, sizeof(pstE->acWorkerExecDev), "%s", pcTargetDev);
  pstE->i64WorkerBindEpoch++;
  *pi64NewEpoch = pstE->i64WorkerBindEpoch;
  return DM_OK;
}

static int cluster_bot_mirror_commit(dm_in int64 i64BotID, dm_in const char *pcTargetDev,
                                     dm_in int64 i64BindEpoch,
                                     dm_in bf_cluster_bot_commit_done_fn pfDone,
                                     dm_io void *pvDoneUser, dm_io void *pvUser)
{
  test_env_st *pstE = (test_env_st *)pvUser;
  if (i64BotID != pstE->i64WorkerBotID)
  {
    return DM_NOT_FOUND;
  }
  (void)snprintf(pstE->acWorkerExecDev, sizeof(pstE->acWorkerExecDev), "%s", pcTargetDev);
  pstE->i64WorkerBindEpoch = i64BindEpoch;
  if (NULL != pfDone)
  {
    pfDone(DM_OK, i64BindEpoch, pvDoneUser);
  }
  return DM_OK;
}

static int cluster_bot_wake_queued(dm_in int64 i64BotID, dm_out uint32 *pu32Dispatched,
                                   dm_io void *pvUser)
{
  test_env_st *pstE = (test_env_st *)pvUser;
  (void)i64BotID;
  pstE->u32WakeCalls++;
  *pu32Dispatched = pstE->u32WorkerQueued;
  pstE->u32WorkerQueued = 0u;
  return DM_OK;
}

static void on_proj_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstRes,
                            dm_io void *pvUser)
{
  test_env_st *pstE = (test_env_st *)pvUser;
  pstE->iAsyncRc = iRc;
  if ((DM_OK == iRc) && (NULL != pstRes))
  {
    pstE->i64AsyncID = pstRes->i64ID;
  }
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
  return;
}

static void on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                           dm_io void *pvUser)
{
  test_env_st *pstE = (test_env_st *)pvUser;
  pstE->iAsyncRc = iRc;
  if ((DM_OK == iRc) && (NULL != pstOut))
  {
    pstE->i64AsyncID = pstOut->i64BotID;
    pstE->i64DmConvID = pstOut->i64DmConvID;
  }
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
  return;
}

static void on_conv_created(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid,
                            dm_io void *pvUser)
{
  test_env_st *pstE = (test_env_st *)pvUser;
  (void)pcUid;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = i64ID;
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
  return;
}

static void wait_async(dm_io test_env_st *pstE)
{
  int i = 0;
  for (i = 0; (i < 50) && (DM_TRUE != pstE->bAsyncDone); i++)
  {
    run_loop_ms(30u);
  }
  return;
}

static int parse_err_code(dm_in const char *pcJson)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 0u, &iErr);
  int iCode = 0;
  if (NULL == pstDoc)
  {
    return 0;
  }
  iCode = (int)dm_json_int(dm_json_doc_root(pstDoc), "/error/code", 0);
  dm_json_doc_free(pstDoc);
  return iCode;
}

/* ========================================================================== */
/* 主测试流程                                                                  */
/* ========================================================================== */

typedef struct bf402_mcp_wake_ctx
{
  dm_timer_st stTimer;
  int64 i64ProjID;
  int64 i64CheckBotID;
  const char *pcExpectedKind;
  const char *pcAction;
  const char *pcAnswerJson;
  bool_t bWoke;
  char acSeenKind[32];
  char acSeenTodoID[65];
  bf_push_presence_st stSeenPres;
} bf402_mcp_wake_ctx_st;

typedef struct w5_admin_wake_ctx
{
  dm_timer_st stTimer;
  int64 i64ProjID;
  int64 i64MgrBotID;
  const char *pcHumanAction;
  bool_t bTestSecurityGuards;
  bool_t bWoke;
  bool_t bSawDangerousOpt;
  bool_t bSawAllowAlwaysDisabled;
  int iDelegateRc;
  int iAlwaysRc;
  int iHumanRc;
  char acTodoID[65];
} w5_admin_wake_ctx_st;

static void hook_sec_todo_reply(dm_in uint32 u32ReplyLinkID, dm_in const char *pcTodoID,
                                dm_in const char *pcAction, dm_in const char *pcAnswerJson,
                                dm_io void *pvUser)
{
  (void)pvUser;
  if (BF_SEC_REPLY_LINK_MCP_ADMIN_OP == u32ReplyLinkID)
  {
    bf_api_mcp_on_admin_op_reply(pcTodoID, pcAction, pcAnswerJson);
  }
  else if (BF_SEC_REPLY_LINK_MCP_INTERACTION == u32ReplyLinkID)
  {
    bf_api_mcp_on_todo_reply(pcTodoID, pcAction, pcAnswerJson);
  }
}

static void w5_on_admin_wake_timer(dm_io dm_timer_st *pstT)
{
  w5_admin_wake_ctx_st *pstW = container_of(pstT, w5_admin_wake_ctx_st, stTimer);
  bf_sec_todo_item_st *pastItems = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  if (DM_TRUE == pstW->bWoke)
    return;
  pastItems = (bf_sec_todo_item_st *)dm_calloc_tag(16u, sizeof(*pastItems), DM_MEM_TAG_SCENARIO);
  if (NULL == pastItems)
    return;
  if (DM_OK != gate_todo_list(pstW->i64ProjID, "pending", pastItems, 16u, &u32Cnt))
  {
    dm_free_tag(pastItems);
    return;
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if ((0 == strcmp(pastItems[u32I].acKind, "mcp_tool")) &&
        (NULL != strstr(pastItems[u32I].acDetailJson, "\"allow_always_disabled\":true")))
    {
      bf_sec_todo_cas_ans_st stAns;
      pstW->bWoke = DM_TRUE;
      (void)snprintf(pstW->acTodoID, sizeof(pstW->acTodoID), "%s", pastItems[u32I].acTodoID);
      pstW->bSawDangerousOpt =
          (NULL != strstr(pastItems[u32I].acDetailJson, "\"dangerous\":true")) ? DM_TRUE : DM_FALSE;
      pstW->bSawAllowAlwaysDisabled = DM_TRUE;
      if (DM_TRUE == pstW->bTestSecurityGuards)
      {
        memset(&stAns, 0, sizeof(stAns));
        stAns.pcTodoID = pastItems[u32I].acTodoID;
        stAns.pcAction = "allow_once";
        stAns.bIsHuman = DM_FALSE;
        stAns.i64ActorBotID = pstW->i64MgrBotID;
        pstW->iDelegateRc = gate_todo_answer_cas(&stAns);

        memset(&stAns, 0, sizeof(stAns));
        stAns.pcTodoID = pastItems[u32I].acTodoID;
        stAns.pcAction = "allow_always";
        stAns.bIsHuman = DM_TRUE;
        pstW->iAlwaysRc = gate_todo_answer_cas(&stAns);
      }
      memset(&stAns, 0, sizeof(stAns));
      stAns.pcTodoID = pastItems[u32I].acTodoID;
      stAns.pcAction = pstW->pcHumanAction;
      stAns.bIsHuman = DM_TRUE;
      pstW->iHumanRc = gate_todo_answer_cas(&stAns);
      (void)dm_timer_stop(pstT);
      dm_free_tag(pastItems);
      return;
    }
  }
  dm_free_tag(pastItems);
}

typedef struct p1_w5_large_wake_ctx
{
  dm_timer_st stTimer;
  int64 i64ProjID;
  const char *pcAnswerJson;
  bool_t bWoke;
  bool_t bValidDetailJson;
  bool_t bHasPayloadObj;
  bool_t bNoDupPayloadJson;
  bool_t bSawTailMarker;
  size_t uDetailLen;
  int iCasRc;
  char acSeenTodoID[65];
} p1_w5_large_wake_ctx_st;

static void p1_w5_on_large_review_wake_timer(dm_io dm_timer_st *pstT)
{
  p1_w5_large_wake_ctx_st *pstW = container_of(pstT, p1_w5_large_wake_ctx_st, stTimer);
  bf_sec_todo_item_st *pastItems = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  if (DM_TRUE == pstW->bWoke)
    return;
  pastItems = (bf_sec_todo_item_st *)dm_calloc_tag(16u, sizeof(*pastItems), DM_MEM_TAG_SCENARIO);
  if (NULL == pastItems)
    return;
  if (DM_OK == gate_todo_list(pstW->i64ProjID, "pending", pastItems, 16u, &u32Cnt))
  {
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      if ((0 == strcmp(pastItems[u32I].acKind, "review_checklist")) &&
          (NULL != strstr(pastItems[u32I].acTitle, "P1-W5-1")))
      {
        int iErr = DM_OK;
        dm_json_doc_t *pstDoc = NULL;
        bf_sec_todo_cas_ans_st stAns;
        const char *pcDet = pastItems[u32I].acDetailJson;

        pstW->bWoke = DM_TRUE;
        pstW->uDetailLen = strlen(pcDet);
        (void)snprintf(pstW->acSeenTodoID, sizeof(pstW->acSeenTodoID), "%s",
                       pastItems[u32I].acTodoID);
        pstW->bHasPayloadObj = (NULL != strstr(pcDet, "\"payload\":{")) ? DM_TRUE : DM_FALSE;
        pstW->bNoDupPayloadJson = (NULL == strstr(pcDet, "\"payload_json\"")) ? DM_TRUE : DM_FALSE;
        pstDoc = dm_json_read(pcDet, pstW->uDetailLen, 65536u, &iErr);
        if (NULL != pstDoc)
        {
          const char *pcTail = dm_json_str(dm_json_doc_root(pstDoc), "/payload/tail_marker", "");
          pstW->bValidDetailJson = DM_TRUE;
          pstW->bSawTailMarker =
              (0 == strcmp(pcTail, "MCP_REVIEW_TAIL_2K_OK")) ? DM_TRUE : DM_FALSE;
          dm_json_doc_free(pstDoc);
        }
        memset(&stAns, 0, sizeof(stAns));
        stAns.pcTodoID = pastItems[u32I].acTodoID;
        stAns.pcAction = "allow_once";
        stAns.pcAnswerJson = pstW->pcAnswerJson;
        stAns.bIsHuman = DM_TRUE;
        pstW->iCasRc = gate_todo_answer_cas(&stAns);
        (void)dm_timer_stop(pstT);
        dm_free_tag(pastItems);
        return;
      }
    }
  }
  dm_free_tag(pastItems);
}

static void bf402_on_wake_timer(dm_io dm_timer_st *pstT)
{
  bf402_mcp_wake_ctx_st *pstW = container_of(pstT, bf402_mcp_wake_ctx_st, stTimer);
  bf_sec_todo_item_st *pastItems = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  if (DM_TRUE == pstW->bWoke)
  {
    return;
  }
  pastItems = (bf_sec_todo_item_st *)dm_calloc_tag(16u, sizeof(*pastItems), DM_MEM_TAG_SCENARIO);
  if (NULL == pastItems)
  {
    return;
  }
  if (DM_OK == gate_todo_list(pstW->i64ProjID, "pending", pastItems, 16u, &u32Cnt))
  {
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      if (0 == strcmp(pastItems[u32I].acKind, pstW->pcExpectedKind))
      {
        pstW->bWoke = DM_TRUE;
        (void)snprintf(pstW->acSeenKind, sizeof(pstW->acSeenKind), "%s", pastItems[u32I].acKind);
        (void)snprintf(pstW->acSeenTodoID, sizeof(pstW->acSeenTodoID), "%s",
                       pastItems[u32I].acTodoID);
        if (pstW->i64CheckBotID > 0)
        {
          (void)push_presence_get(pstW->i64CheckBotID, &pstW->stSeenPres);
        }
        bf_api_mcp_on_todo_reply(pastItems[u32I].acTodoID, pstW->pcAction, pstW->pcAnswerJson);
        (void)dm_timer_stop(pstT);
        dm_free_tag(pastItems);
        return;
      }
    }
  }
  dm_free_tag(pastItems);
}

typedef struct bf649_clean_ctx
{
  int iPending;
  int64 i64BotID;
  int64 i64TurnID;
  int64 i64ConvID;
} bf649_clean_ctx_st;

static int bf649_find_turn_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf649_clean_ctx_st *pstC = (bf649_clean_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT id, conv_id FROM chat_turn WHERE bot_id=?1 "
                          "AND status IN ('queued','starting','running','streaming') "
                          "ORDER BY id DESC LIMIT 1;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, pstC->i64BotID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      pstC->i64TurnID = dm_db_col_int64(pstS, 0);
      pstC->i64ConvID = dm_db_col_int64(pstS, 1);
    }
    dm_db_finalize(pstS);
  }
  (void)dm_db_exec(pstDb,
                   "UPDATE chat_unread_pending SET consumed_turn_id=1 WHERE consumed_turn_id=0;");
  return DM_OK;
}

static void bf649_clean_done(dm_in int iRc, dm_io void *pvUser)
{
  (void)iRc;
  ((bf649_clean_ctx_st *)pvUser)->iPending = 0;
}

static void bf649_finish_cb(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid,
                            dm_io void *pvUser)
{
  (void)iRc;
  (void)i64ID;
  (void)pcUid;
  ((bf649_clean_ctx_st *)pvUser)->iPending = 0;
}

static void bf649_settle_bot_for_next_test(dm_in int64 i64BotID)
{
  bf649_clean_ctx_st stC = {1, i64BotID, 0, 0};
  if (DM_OK == dm_db_submit(bf649_find_turn_db, bf649_clean_done, &stC))
  {
    while (0 != stC.iPending)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
  }
  if ((stC.i64TurnID > 0) && (stC.i64ConvID > 0))
  {
    stC.iPending = 1;
    if (DM_OK == bf_chat_turn_finish(stC.i64TurnID, stC.i64ConvID, i64BotID, "settled", "{}",
                                     "done", bf649_finish_cb, &stC))
    {
      while (0 != stC.iPending)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      }
    }
  }
}

int main(void)
{
  char acDir[256];
  char acDbPath[320];
  char acTokMgr[80];
  char acTokNormal[80];
  char acResp[60000];
  int iStatus = 0;
  uint16 u16Port = 0u;
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_biz_tool_opt_st stToolOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_cluster_node_st stNode;
  bf_api_mcp_opt_st stMcpOpt;
  bf_mcp_tool_meta_st astTools[64];
  uint32 u32ToolCnt = 0u;
  size_t uLeak = 0u;
  int iRc = DM_OK;
  int iTry = 0;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.u64FakeMonoMs = 10000ull;

  ASSERT_EQ(bf_test_db_fixture_make_dir("p4b_mcp", acDir, sizeof(acDir)), DM_OK);
  {
    char *pcSlash = NULL;
    for (pcSlash = acDir; '\0' != *pcSlash; pcSlash++)
    {
      if ('\\' == *pcSlash)
      {
        *pcSlash = '/';
      }
    }
  }
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/mcp_test.db", acDir);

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
  stWsHooks.pcLocalOs = dm_os_platform_tag();
  stWsHooks.pcBackupDir = acDir;
  ASSERT_EQ(bf_biz_workspace_init(&stWsHooks), DM_OK);

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_mac";
  stChatHooks.pfIsManagerBot = hook_is_manager_bot;
  stChatHooks.pvUser = &g_stEnv;
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  ASSERT_EQ(bf_biz_task_init(NULL), DM_OK);

  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = acDir;
  stToolOpt.pfGetHumanIdleMs = hook_cua_idle_ms;
  stToolOpt.pfExecCua = hook_cua_exec;
  stToolOpt.pvUser = &g_stEnv;
  g_stEnv.u64FakeHumanIdleMs = 5000ull;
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
  stClOpt.pfBotGetInfo = cluster_bot_get;
  stClOpt.pfBotCommitSwitch = cluster_bot_commit_switch;
  stClOpt.pfBotMirrorCommit = cluster_bot_mirror_commit;
  stClOpt.pfBotWakeQueued = cluster_bot_wake_queued;
  stClOpt.pvUser = &g_stEnv;
  ASSERT_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);

  dm_set_init_phase(DM_FALSE);

  /* 登记集群节点：Win11(已启 claude harness)、OfficeWin(无 harness 仅可纳管)、iPad(tier=1) */
  memset(&stNode, 0, sizeof(stNode));
  (void)snprintf(stNode.acDeviceID, sizeof(stNode.acDeviceID), "dev_win11");
  (void)snprintf(stNode.acName, sizeof(stNode.acName), "Win11-GPU");
  (void)snprintf(stNode.acOs, sizeof(stNode.acOs), "win");
  (void)snprintf(stNode.acFormFactor, sizeof(stNode.acFormFactor), "desktop");
  stNode.u32RoleTier = 20u;
  stNode.bOnline = DM_TRUE;
  (void)snprintf(stNode.acHarnessesJson, sizeof(stNode.acHarnessesJson),
                 "[{\"vendor\":\"claude\",\"enabled\":true,\"status\":\"ok\"}]");
  ASSERT_EQ(bf_cluster_node_upsert(&stNode), DM_OK);

  memset(&stNode, 0, sizeof(stNode));
  (void)snprintf(stNode.acDeviceID, sizeof(stNode.acDeviceID), "dev_office");
  (void)snprintf(stNode.acName, sizeof(stNode.acName), "OfficeWin");
  (void)snprintf(stNode.acOs, sizeof(stNode.acOs), "win");
  (void)snprintf(stNode.acFormFactor, sizeof(stNode.acFormFactor), "desktop");
  stNode.u32RoleTier = 20u;
  stNode.bOnline = DM_TRUE;
  (void)snprintf(stNode.acHarnessesJson, sizeof(stNode.acHarnessesJson), "[]");
  ASSERT_EQ(bf_cluster_node_upsert(&stNode), DM_OK);

  memset(&stNode, 0, sizeof(stNode));
  (void)snprintf(stNode.acDeviceID, sizeof(stNode.acDeviceID), "dev_ipad");
  (void)snprintf(stNode.acName, sizeof(stNode.acName), "iPad");
  (void)snprintf(stNode.acOs, sizeof(stNode.acOs), "ios");
  (void)snprintf(stNode.acFormFactor, sizeof(stNode.acFormFactor), "tablet");
  stNode.u32RoleTier = BF_ROLE_TIER_CONTROL_ONLY;
  stNode.bOnline = DM_TRUE;
  (void)snprintf(stNode.acHarnessesJson, sizeof(stNode.acHarnessesJson), "[]");
  ASSERT_EQ(bf_cluster_node_upsert(&stNode), DM_OK);
  ASSERT_EQ(bf_cluster_node_heartbeat("dev_win11", 5u, 1u), DM_OK);
  ASSERT_EQ(bf_cluster_node_heartbeat("dev_office", 5u, 1u), DM_OK);
  ASSERT_EQ(bf_cluster_node_heartbeat("dev_ipad", 5u, 1u), DM_OK);
  {
    bf_ws_proj_create_req_st stPR;
    bf_chat_bot_create_in_st stBR;
    bf_chat_conv_create_in_st stCR;
    int64 ai64Members[2];

    memset(&stPR, 0, sizeof(stPR));
    stPR.pcName = "MCPTestProj";
    stPR.pcWorkDir = acDir;
    g_stEnv.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_ws_proj_create(&stPR, on_proj_created, &g_stEnv), DM_OK);
    wait_async(&g_stEnv);
    ASSERT_EQ(g_stEnv.iAsyncRc, DM_OK);
    g_stEnv.i64ProjID = g_stEnv.i64AsyncID;

    memset(&stBR, 0, sizeof(stBR));
    stBR.i64ProjID = g_stEnv.i64ProjID;
    stBR.pcName = "ManagerBot";
    stBR.pcVendor = "claude";
    stBR.pcExecDeviceID = "dev_mac";
    g_stEnv.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_bot_create(&stBR, on_bot_created, &g_stEnv), DM_OK);
    wait_async(&g_stEnv);
    ASSERT_EQ(g_stEnv.iAsyncRc, DM_OK);
    g_stEnv.i64MgrBotID = g_stEnv.i64AsyncID;
    g_stEnv.i64MgrDmConvID = g_stEnv.i64DmConvID;

    stBR.pcName = "NormalBot";
    stBR.pcRole = "coder";
    g_stEnv.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_bot_create(&stBR, on_bot_created, &g_stEnv), DM_OK);
    wait_async(&g_stEnv);
    ASSERT_EQ(g_stEnv.iAsyncRc, DM_OK);
    g_stEnv.i64NormalBotID = g_stEnv.i64AsyncID;
    g_stEnv.i64NormalDmConvID = g_stEnv.i64DmConvID;

    /* 创建第 2 个项目与外部 Bot，供 BF-491 验证跨项目 dm_bot 隔离 */
    stPR.pcName = "OtherProj";
    g_stEnv.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_ws_proj_create(&stPR, on_proj_created, &g_stEnv), DM_OK);
    wait_async(&g_stEnv);
    ASSERT_EQ(g_stEnv.iAsyncRc, DM_OK);
    g_stEnv.i64OtherProjID = g_stEnv.i64AsyncID;

    stBR.i64ProjID = g_stEnv.i64OtherProjID;
    stBR.pcName = "ForeignBot";
    stBR.pcRole = "outsider";
    g_stEnv.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_bot_create(&stBR, on_bot_created, &g_stEnv), DM_OK);
    wait_async(&g_stEnv);
    ASSERT_EQ(g_stEnv.iAsyncRc, DM_OK);
    g_stEnv.i64OtherProjBotID = g_stEnv.i64AsyncID;

    stBR.i64ProjID = g_stEnv.i64OtherProjID;
    stBR.pcName = "ForeignManager";
    stBR.pcRole = "director";
    g_stEnv.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_bot_create(&stBR, on_bot_created, &g_stEnv), DM_OK);
    wait_async(&g_stEnv);
    ASSERT_EQ(g_stEnv.iAsyncRc, DM_OK);
    g_stEnv.i64OtherProjMgrBotID = g_stEnv.i64AsyncID;

    g_stEnv.i64WorkerBotID = g_stEnv.i64NormalBotID;
    (void)snprintf(g_stEnv.acWorkerExecDev, sizeof(g_stEnv.acWorkerExecDev), "dev_mac");
    g_stEnv.i64WorkerBindEpoch = 1;
    g_stEnv.u32WorkerQueued = 2u;

    ai64Members[0] = g_stEnv.i64MgrBotID;
    ai64Members[1] = g_stEnv.i64NormalBotID;
    memset(&stCR, 0, sizeof(stCR));
    stCR.i64ProjID = g_stEnv.i64ProjID;
    stCR.pcKind = "named_group";
    stCR.pcTitle = "MCPGroup";
    stCR.pi64MemberBotIDs = ai64Members;
    stCR.u32MemberCount = 2u;
    g_stEnv.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_conv_create(&stCR, on_conv_created, &g_stEnv), DM_OK);
    wait_async(&g_stEnv);
    ASSERT_EQ(g_stEnv.iAsyncRc, DM_OK);
    g_stEnv.i64GroupConvID = g_stEnv.i64AsyncID;
  }

  /* 签发 M4 一次性 Bot Bearer Token（管理 Bot + 普通 Bot） */
  ASSERT_EQ(gate_token_issue(g_stEnv.i64ProjID, g_stEnv.i64MgrBotID, acTokMgr, sizeof(acTokMgr)),
            DM_OK);
  ASSERT_EQ(
      gate_token_issue(g_stEnv.i64ProjID, g_stEnv.i64NormalBotID, acTokNormal, sizeof(acTokNormal)),
      DM_OK);

  /* 启动本地回环 MCP 服务（限速设 5 req/s 便于验证 -204004，随后重置窗口） */
  for (iTry = 0; iTry < 16; iTry++)
  {
    u16Port = (uint16)(23000u + (uint16)((dm_hrtime() + (uint64)iTry * 17ull) % 15000ull));
    memset(&stMcpOpt, 0, sizeof(stMcpOpt));
    stMcpOpt.u16Port = u16Port;
    stMcpOpt.u32RateLimitPerSec = 5u;
    stMcpOpt.pfIsManagerBot = hook_is_manager_bot;
    stMcpOpt.pfOnExecSwitched = hook_on_exec_switched;
    stMcpOpt.pfNowMonoMs = hook_mono_ms;
    stMcpOpt.pvUser = &g_stEnv;
    iRc = bf_api_mcp_start(&stMcpOpt);
    if (DM_OK == iRc)
    {
      break;
    }
  }
  ASSERT_EQ(iRc, DM_OK);
  ASSERT_EQ(bf_api_mcp_is_running(), DM_TRUE);
  ASSERT_EQ(bf_api_mcp_port(), u16Port);

  /* 1. 核对 41 项内置工具元数据（5124 全量）与 BF-639 P0-11B 按岗位裁剪 tools/list */
  ASSERT_EQ(bf_mcp_tools_list(astTools, 64u, &u32ToolCnt), DM_OK);
  ASSERT_EQ(u32ToolCnt, BF_MCP_BUILTIN_TOOL_COUNT);

  ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}", DM_FALSE,
                        &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "botflow_bot_switch_exec_device"));
  /* #41502-A: botflow_bot_set_managed_devices belongs to BF_MCP_RM_DIRECTOR with full schema */
  {
    const char *pcMdevTool = strstr(acResp, "\"name\":\"botflow_bot_set_managed_devices\"");
    ASSERT_TRUE(NULL != pcMdevTool);
    ASSERT_TRUE(NULL != strstr(pcMdevTool, "\"device_ids\""));
    ASSERT_TRUE(NULL != strstr(pcMdevTool, "\"grant_all\""));
    ASSERT_TRUE(NULL != strstr(pcMdevTool, "\"scope_mask\""));
    ASSERT_TRUE(NULL != strstr(pcMdevTool, "\"items\""));
  }
  ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                        "{\"jsonrpc\":\"2.0\",\"id\":1001,\"method\":\"tools/list\"}", DM_FALSE,
                        &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL == strstr(acResp, "botflow_bot_set_managed_devices"));
  g_stEnv.u64FakeMonoMs += 1500ull;

  /* 2. 鉴权失败（缺失/非法 Token -> 401 + BF_MCP_E_UNAUTH(-204001)） */
  ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", NULL,
                        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}", DM_FALSE, &iStatus,
                        acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 401);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_UNAUTH);

  ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", "bad_token_123",
                        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"ping\"}", DM_FALSE, &iStatus,
                        acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 401);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_UNAUTH);

  /* 3. 坏 JSON 与非法参数 -> 400 + BF_MCP_E_BAD_REQ(-204002) */
  ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, "{broken json", DM_FALSE, &iStatus,
                        acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 400);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_BAD_REQ);

  /* 4. 普通 Bot 越权调 botflow_bot_switch_exec_device -> 403 + BF_MCP_E_FORBIDDEN(-204003) */
  {
    char acReq[512];
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_switch_exec_device\","
                   "\"arguments\":{\"bot_id\":%lld,\"target_device_id\":\"dev_win11\"}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 403);
    ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);
  }

  /* 5. 普通 Bot 越权写全局记忆 -> 403 + BF_MCP_E_FORBIDDEN(-204003) */
  ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                        "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\","
                        "\"params\":{\"name\":\"botflow_chat_mem_set\","
                        "\"arguments\":{\"scope\":\"global\",\"content\":\"hijack\"}}}",
                        DM_FALSE, &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

  /* 6. 普通 Bot 写自身私有记忆成功 + 触发速率超限（-204004） */
  ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                        "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\","
                        "\"params\":{\"name\":\"botflow_chat_mem_set\","
                        "\"arguments\":{\"scope\":\"bot\",\"content\":\"private memo ok\"}}}",
                        DM_FALSE, &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "private memo ok"));

  /* 普通 Bot 当前 1s 窗口内已发 3 次（#4,#5,#6），再发 2 次达上限 5，第 6 次必触发 -204004 */
  ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                        "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"ping\"}", DM_FALSE, &iStatus,
                        acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                        "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"ping\"}", DM_FALSE, &iStatus,
                        acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                        "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"ping\"}", DM_FALSE, &iStatus,
                        acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 429);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_RATE_LIMIT);

  /* 推进时钟进入下一个 1s 窗口 */
  g_stEnv.u64FakeMonoMs += 1500ull;

  /* 7. 管理 Bot 切换主运行电脑（先测缺 harness -> -209021，再测合法切换成功 + 唤醒 2 条积压消息）
   */
  {
    char acReq[512];
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_switch_exec_device\","
                   "\"arguments\":{\"bot_id\":%lld,\"target_device_id\":\"dev_office\","
                   "\"expected_bind_epoch\":1,\"mode\":\"reject\"}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(parse_err_code(acResp), BF_CLUSTER_E_HARNESS_NOT_ENABLED);

    /* 过期 expected_bind_epoch -> BF_CLUSTER_E_STALE_EPOCH(-209004) */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":101,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_switch_exec_device\","
                   "\"arguments\":{\"bot_id\":%lld,\"target_device_id\":\"dev_win11\","
                   "\"expected_bind_epoch\":99,\"mode\":\"reject\"}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(parse_err_code(acResp), BF_CLUSTER_E_STALE_EPOCH);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_switch_exec_device\","
                   "\"arguments\":{\"bot_id\":%lld,\"target_device_id\":\"dev_win11\","
                   "\"expected_bind_epoch\":1,\"mode\":\"reject\"}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"exec_device_id\":\"dev_win11\""));
    ASSERT_TRUE(NULL != strstr(acResp, "\"bind_epoch\":2"));
    ASSERT_TRUE(NULL != strstr(acResp, "\"dispatched_queued\":2"));
    ASSERT_STR_EQ(g_stEnv.acWorkerExecDev, "dev_win11");
    ASSERT_EQ(g_stEnv.u32WakeCalls, 1u);
    ASSERT_EQ(g_stEnv.u32SwitchHookCalls, 1u);
  }

  g_stEnv.u64FakeMonoMs += 1500ull;

  /* 8. 管理 Bot 配置纳管电脑（允许无 harness 的 dev_office，拒 iPad -209008）+ 查节点 + 4 道安全关
   */
  {
    char acReq[512];
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":120,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld,\"items\":[{\"target_device_id\":\"dev_ipad\","
                   "\"enabled\":true,\"scope_mask\":7}]}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(parse_err_code(acResp), BF_CLUSTER_E_CAP_UNSUPPORTED);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld,\"items\":[{\"target_device_id\":\"dev_office\","
                   "\"enabled\":true,\"scope_mask\":7}]}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"managed_count\":1"));

    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                          "{\"jsonrpc\":\"2.0\",\"id\":13,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_cluster_nodes\",\"arguments\":{}}}",
                          DM_FALSE, &iStatus, acResp, sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "dev_win11"));
    ASSERT_TRUE(NULL != strstr(acResp, "dev_office"));

    /* botflow_tool_exec 调未纳管电脑 dev_win11 -> 第 1 关拦截 BF_CLUSTER_E_NOT_MANAGED(-209023) */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":14,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_tool_exec\",\"arguments\":{\"bot_id\":%lld,"
                   "\"origin_device_id\":\"dev_mac\",\"target_device_id\":\"dev_win11\","
                   "\"op\":\"file.read\",\"target_path\":\"/tmp/a.txt\"}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(parse_err_code(acResp), BF_CLUSTER_E_NOT_MANAGED);

    /* 8b. #41502-A: worker/cross-project/bad-arg denials + device_ids + grant_all + revoke */
    g_stEnv.u64FakeMonoMs += 2000ull;
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":141,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld,\"device_ids\":[\"dev_office\"]}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 403);
    ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

    /* Director targeting cross-project bot -> 403 + DM_PERM */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":142,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld,\"device_ids\":[\"dev_office\"]}}}",
                   (long long)g_stEnv.i64OtherProjMgrBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 403);
    ASSERT_EQ(parse_err_code(acResp), DM_PERM);

    /* Director targeting non-existent bot -> 404 + DM_NOT_FOUND */
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                          "{\"jsonrpc\":\"2.0\",\"id\":143,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                          "\"arguments\":{\"bot_id\":999999,\"grant_all\":true}}}",
                          DM_FALSE, &iStatus, acResp, sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 404);
    ASSERT_EQ(parse_err_code(acResp), DM_NOT_FOUND);

    /* Missing mode / conflicting args / bad scope_mask / empty & non-string device_id -> 400 */
    g_stEnv.u64FakeMonoMs += 2000ull;
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":144,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 400);
    ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_BAD_REQ);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":145,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld,\"grant_all\":true,"
                   "\"device_ids\":[\"dev_office\"]}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 400);
    ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_BAD_REQ);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":146,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld,\"scope_mask\":-1,\"grant_all\":true}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 400);
    ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_BAD_REQ);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":147,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld,\"device_ids\":[\"\"]}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 400);
    ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_BAD_REQ);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":148,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld,\"device_ids\":[123]}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 400);
    ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_BAD_REQ);

    /* device_ids allowlist: grant dev_office + dev_win11 */
    g_stEnv.u64FakeMonoMs += 2000ull;
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":149,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld,"
                   "\"device_ids\":[\"dev_office\",\"dev_win11\"]}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"managed_count\":2"));
    ASSERT_TRUE(NULL != strstr(acResp, "dev_office"));
    ASSERT_TRUE(NULL != strstr(acResp, "dev_win11"));

    /* Reject tier=1 tablet & unknown device_id atomically */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":150,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld,\"device_ids\":[\"dev_ipad\"]}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(parse_err_code(acResp), BF_CLUSTER_E_CAP_UNSUPPORTED);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":151,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld,\"device_ids\":[\"dev_unknown_41502\"]}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 404);
    ASSERT_EQ(parse_err_code(acResp), DM_NOT_FOUND);

    /* device_ids: [] revokes all managed devices */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":152,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld,\"device_ids\":[]}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"managed_count\":0"));

    /* grant_all: true grants all desktop nodes (dev_mac, dev_win11, dev_office), excludes dev_ipad
     */
    g_stEnv.u64FakeMonoMs += 2000ull;
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":153,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld,\"grant_all\":true,\"scope_mask\":3}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"managed_count\":3"));
    ASSERT_TRUE(NULL != strstr(acResp, "dev_mac"));
    ASSERT_TRUE(NULL != strstr(acResp, "dev_win11"));
    ASSERT_TRUE(NULL != strstr(acResp, "dev_office"));
    ASSERT_TRUE(NULL == strstr(acResp, "dev_ipad"));

    /* grant_all: false revokes all managed devices */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":154,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld,\"grant_all\":false}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"managed_count\":0"));

    /* Restore dev_office managed state for subsequent tests */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":155,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld,\"device_ids\":[\"dev_office\"]}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"managed_count\":1"));
  }

  g_stEnv.u64FakeMonoMs += 1500ull;

  /* 9. botflow_chat_send：trigger_wake=false 不唤醒 + 链深 >= 4 触发 -207013 防乒乓 */
  {
    char acReq[512];
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":15,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_chat_send\",\"arguments\":{\"conv_id\":%lld,"
                   "\"text\":\"@ManagerBot FYI\",\"trigger_wake\":false}}}",
                   (long long)g_stEnv.i64GroupConvID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"woken_count\":0"));

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":16,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_chat_send\",\"arguments\":{\"conv_id\":%lld,"
                   "\"text\":\"@ManagerBot ping\",\"trigger_wake\":true,\"chain_depth\":4}}}",
                   (long long)g_stEnv.i64GroupConvID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(parse_err_code(acResp), BF_CHAT_E_PINGPONG_LIMIT);
  }

  /* 10. botflow_task_create(管理 Bot) + submit + decision_create */
  {
    char acReq[512];
    dm_json_doc_t *pstDoc = NULL;
    int64 i64TaskID = 0;
    int iErr = DM_OK;

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":17,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_task_create\",\"arguments\":{"
                   "\"title\":\"Verify MCP task\",\"assignee_bot_id\":%lld}}}",
                   (long long)g_stEnv.i64NormalBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    pstDoc = dm_json_read(acResp, strlen(acResp), 0u, &iErr);
    ASSERT_TRUE(NULL != pstDoc);
    i64TaskID = dm_json_int(dm_json_doc_root(pstDoc), "/result/data/id", 0);
    dm_json_doc_free(pstDoc);
    ASSERT_TRUE(i64TaskID > 0);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":18,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_task_submit\",\"arguments\":{"
                   "\"task_id\":%lld,\"note\":\"done\"}}}",
                   (long long)i64TaskID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"ok\":true"));

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":19,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_task_decision_create\",\"arguments\":{"
                   "\"title\":\"Choose rollout\",\"conv_id\":%lld}}}",
                   (long long)g_stEnv.i64GroupConvID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"decision_uid\""));
  }

  /* 11. P1-1 & P2-2 专项回归：越权读私有记忆、伪造 bot_id/proj_id、真实 B4 CUA、超长字符串 id、SSE
   * 36 次断连回收 */
  {
    char acReq[1024];
    dm_json_doc_t *pstDoc = NULL;
    int64 i64AuditID = 0;
    int iErr = DM_OK;
    int iSse = 0;

    g_stEnv.u64FakeMonoMs += 2000ull;

    /* 11a. 管理员先写自身私有记忆；普通 Bot 企图越权读取管理员私有记忆 -> 403 + -204003 */
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                          "{\"jsonrpc\":\"2.0\",\"id\":20,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_chat_mem_set\","
                          "\"arguments\":{\"scope\":\"bot\",\"content\":\"mgr_secret_memo\"}}}",
                          DM_FALSE, &iStatus, acResp, sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":21,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_chat_mem_get\","
                   "\"arguments\":{\"scope\":\"bot\",\"bot_id\":%lld}}}",
                   (long long)g_stEnv.i64MgrBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 403);
    ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

    /* 普通 Bot 不传 bot_id 仅读到自身私有记忆 */
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                          "{\"jsonrpc\":\"2.0\",\"id\":22,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_chat_mem_get\","
                          "\"arguments\":{\"scope\":\"bot\"}}}",
                          DM_FALSE, &iStatus, acResp, sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "private memo ok"));
    ASSERT_TRUE(NULL == strstr(acResp, "mgr_secret_memo"));

    /* 11b. 普通 Bot 在 botflow_tool_exec 伪造 bot_id 或 proj_id -> 403 + -204003 */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":23,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_tool_exec\",\"arguments\":{\"bot_id\":%lld,"
                   "\"origin_device_id\":\"dev_mac\",\"target_device_id\":\"dev_office\","
                   "\"op\":\"file.read\"}}}",
                   (long long)g_stEnv.i64MgrBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 403);
    ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

    ASSERT_EQ(
        http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                    "{\"jsonrpc\":\"2.0\",\"id\":24,\"method\":\"tools/call\","
                    "\"params\":{\"name\":\"botflow_tool_exec\",\"arguments\":{\"proj_id\":999,"
                    "\"origin_device_id\":\"dev_mac\",\"target_device_id\":\"dev_office\","
                    "\"op\":\"file.read\"}}}",
                    DM_FALSE, &iStatus, acResp, sizeof(acResp)),
        DM_OK);
    ASSERT_EQ(iStatus, 403);
    ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

    g_stEnv.u64FakeMonoMs += 2000ull;

    /* 11c. botflow_tool_cu_action 真走 B4 bf_biz_tool_cua_execute：2000ms 人工礼让 + 审计落库 + 15s
     * 独占租约 */
    g_stEnv.u64FakeHumanIdleMs = 500ull;
    ASSERT_EQ(
        http_do_req(
            u16Port, "POST", "/mcp", acTokNormal,
            "{\"jsonrpc\":\"2.0\",\"id\":25,\"method\":\"tools/call\","
            "\"params\":{\"name\":\"botflow_tool_cu_action\","
            "\"arguments\":{\"action\":\"click\",\"x\":10,\"y\":20,\"target_desc\":\"btn\"}}}",
            DM_FALSE, &iStatus, acResp, sizeof(acResp)),
        DM_OK);
    ASSERT_EQ(parse_err_code(acResp), BF_TOOL_E_TAKEOVER_ACTIVE);
    ASSERT_EQ(g_stEnv.u32CuaExecCalls, 0u);

    g_stEnv.u64FakeHumanIdleMs = 5000ull;
    ASSERT_EQ(
        http_do_req(
            u16Port, "POST", "/mcp", acTokNormal,
            "{\"jsonrpc\":\"2.0\",\"id\":26,\"method\":\"tools/call\","
            "\"params\":{\"name\":\"botflow_tool_cu_action\","
            "\"arguments\":{\"action\":\"click\",\"x\":10,\"y\":20,\"target_desc\":\"btn\"}}}",
            DM_FALSE, &iStatus, acResp, sizeof(acResp)),
        DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_EQ(g_stEnv.u32CuaExecCalls, 1u);
    pstDoc = dm_json_read(acResp, strlen(acResp), 0u, &iErr);
    ASSERT_TRUE(NULL != pstDoc);
    i64AuditID = dm_json_int(dm_json_doc_root(pstDoc), "/result/data/audit_id", 0);
    dm_json_doc_free(pstDoc);
    ASSERT_TRUE(i64AuditID > 0);

    /* 15s 租约被 NormalBot 持有期间，ManagerBot 抢占必返 DM_BUSY */
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                          "{\"jsonrpc\":\"2.0\",\"id\":27,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_cu_action\","
                          "\"arguments\":{\"action\":\"click\",\"x\":5,\"y\":5}}}",
                          DM_FALSE, &iStatus, acResp, sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(parse_err_code(acResp), DM_BUSY);

    /* 11d. P2-2 超长含转义字符 JSON-RPC string id 截断后仍为 100% 合法 JSON */
    ASSERT_EQ(
        http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                    "{\"jsonrpc\":\"2.0\",\"id\":\"req_0123456789_abcdefghij_klmnopqrst_uvwxyz_"
                    "\\\"quoted\\\"_\\\\\\\\_end_overflow_padding_999999\",\"method\":\"ping\"}",
                    DM_FALSE, &iStatus, acResp, sizeof(acResp)),
        DM_OK);
    ASSERT_EQ(iStatus, 200);
    pstDoc = dm_json_read(acResp, strlen(acResp), 0u, &iErr);
    ASSERT_TRUE(NULL != pstDoc);
    ASSERT_TRUE(NULL != dm_json_str(dm_json_doc_root(pstDoc), "/id", NULL));
    dm_json_doc_free(pstDoc);

    /* 11e. P2-2 GET /mcp SSE 建连/广播与连续 36 次断连回收（>32 槽上限不耗尽） */
    for (iSse = 0; iSse < 36; iSse++)
    {
      g_stEnv.u64FakeMonoMs += 1500ull;
      ASSERT_EQ(http_do_req(u16Port, "GET", "/mcp", acTokMgr, NULL, DM_TRUE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL != strstr(acResp, "event: endpoint"));
      ASSERT_TRUE(NULL != strstr(acResp, "event: mcp_ping"));
    }
    run_loop_ms(30u);
    ASSERT_EQ(bf_api_mcp_sse_active_count(), 0u);

    /* 11f. BF-402 botflow_request_user_interaction (non-blocking secure_input + async
     * takeover/custom) */
    g_stEnv.u64FakeMonoMs += 1500ull;
    ASSERT_EQ(
        http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                    "{\"jsonrpc\":\"2.0\",\"id\":4021,\"method\":\"tools/call\",\"params\":{"
                    "\"name\":\"botflow_request_user_interaction\",\"arguments\":{"
                    "\"kind\":\"secure_input\",\"scope\":\"corp.sso\",\"title\":\"输入 SSO 密码\","
                    "\"await_reply\":false}}}",
                    DM_FALSE, &iStatus, acResp, sizeof(acResp)),
        DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "secure_input"));
    ASSERT_TRUE(NULL != strstr(acResp, "ticket_id"));
    ASSERT_TRUE(NULL != strstr(acResp, "modal"));

    /* 异步挂起 takeover，M4 回执 hand_back 立刻唤醒续跑 */
    {
      bf402_mcp_wake_ctx_st stWake;
      memset(&stWake, 0, sizeof(stWake));
      stWake.i64ProjID = g_stEnv.i64ProjID;
      stWake.pcExpectedKind = "takeover";
      stWake.pcAction = "hand_back";
      stWake.pcAnswerJson = "{\"resumed_by\":\"user\"}";
      ASSERT_EQ(dm_timer_init(dm_default_loop(), &stWake.stTimer), 0);
      ASSERT_EQ(dm_timer_start(&stWake.stTimer, bf402_on_wake_timer, 20u, 20u), 0);
      g_stEnv.u64FakeMonoMs += 1500ull;
      ASSERT_EQ(
          http_do_req(
              u16Port, "POST", "/mcp", acTokMgr,
              "{\"jsonrpc\":\"2.0\",\"id\":4022,\"method\":\"tools/call\",\"params\":{"
              "\"name\":\"botflow_request_user_interaction\",\"arguments\":{"
              "\"kind\":\"takeover\",\"device_id\":\"win11-node\",\"display_mode\":\"inline_card\","
              "\"title\":\"接管远程电脑\",\"reason\":\"需人工完成人机验证\"}}}",
              DM_FALSE, &iStatus, acResp, sizeof(acResp)),
          DM_OK);
      (void)dm_timer_stop(&stWake.stTimer);
      dm_close((dm_handle_st *)&stWake.stTimer, NULL);
      run_loop_ms(20u);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(DM_TRUE == stWake.bWoke);
      ASSERT_TRUE(NULL != strstr(acResp, "hand_back"));
      ASSERT_TRUE(NULL != strstr(acResp, "takeover"));
      ASSERT_TRUE(NULL != strstr(acResp, "resolved"));
      (void)gate_todo_cancel(stWake.acSeenTodoID, "test_done");
    }

    /* 异步挂起开放自定义 kind="captcha_verify"，cancel 清理唤醒 */
    {
      bf402_mcp_wake_ctx_st stWake;
      memset(&stWake, 0, sizeof(stWake));
      stWake.i64ProjID = g_stEnv.i64ProjID;
      stWake.pcExpectedKind = "captcha_verify";
      stWake.pcAction = "cancel";
      stWake.pcAnswerJson = "{}";
      ASSERT_EQ(dm_timer_init(dm_default_loop(), &stWake.stTimer), 0);
      ASSERT_EQ(dm_timer_start(&stWake.stTimer, bf402_on_wake_timer, 20u, 20u), 0);
      g_stEnv.u64FakeMonoMs += 1500ull;
      ASSERT_EQ(
          http_do_req(
              u16Port, "POST", "/mcp", acTokMgr,
              "{\"jsonrpc\":\"2.0\",\"id\":4023,\"method\":\"tools/call\",\"params\":{"
              "\"name\":\"botflow_request_user_interaction\",\"arguments\":{"
              "\"kind\":\"captcha_verify\",\"display_mode\":\"modal\",\"title\":\"验证码\"}}}",
              DM_FALSE, &iStatus, acResp, sizeof(acResp)),
          DM_OK);
      (void)dm_timer_stop(&stWake.stTimer);
      dm_close((dm_handle_st *)&stWake.stTimer, NULL);
      run_loop_ms(20u);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(DM_TRUE == stWake.bWoke);
      ASSERT_TRUE(NULL != strstr(acResp, "captcha_verify"));
      ASSERT_TRUE(NULL != strstr(acResp, "cancel"));
      (void)gate_todo_cancel(stWake.acSeenTodoID, "test_done");
    }

    /* 11g. BF-476: MCP notifications/... 无 id 返 HTTP 202 Accepted（根治 400）+ 带 id 返 200 */
    g_stEnv.u64FakeMonoMs += 2000ull;
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                          "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/roots/list_changed\"}",
                          DM_FALSE, &iStatus, acResp, sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 202);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                          "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}",
                          DM_FALSE, &iStatus, acResp, sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 202);
    ASSERT_EQ(
        http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                    "{\"jsonrpc\":\"2.0\",\"id\":476,\"method\":\"notifications/initialized\"}",
                    DM_FALSE, &iStatus, acResp, sizeof(acResp)),
        DM_OK);
    ASSERT_EQ(iStatus, 200);

    /* 11h. BF-477 & BF-487: 0 静默吞 4xx/5xx DFX 日志 + botflow_browser_cdp 真桥接（绝不假回
     * ok:true） */
    bf_dfx_log_set_sink(hook_dfx_sink, &g_stEnv);
    g_stEnv.u32DfxCount = 0u;
    g_stEnv.u64FakeMonoMs += 2000ull;
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                          "{\"jsonrpc\":\"2.0\",\"id\":4871,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_browser_cdp\","
                          "\"arguments\":{\"method\":\"Runtime.evaluate\"}}}",
                          DM_FALSE, &iStatus, acResp, sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 503);
    ASSERT_EQ(parse_err_code(acResp), DM_LINK_ERR_STATE);
    ASSERT_TRUE(g_stEnv.u32DfxCount >= 1u);
    ASSERT_TRUE(NULL != strstr(g_stEnv.acLastDfxLine, "%%01MCP/3/MCP_HTTP_ERR(l):"));
    ASSERT_TRUE(NULL != strstr(g_stEnv.acLastDfxLine, "http=503"));

    /* 重挂 pfBrowserCdp 钩子（同端口跳过 listen），验证透传 params/result + 超时 504 + 离线 503 */
    bf_api_mcp_stop();
    stMcpOpt.bSkipListen = DM_TRUE;
    stMcpOpt.pfBrowserCdp = hook_browser_cdp;
    ASSERT_EQ(bf_api_mcp_start(&stMcpOpt), DM_OK);
    g_stEnv.iCdpMockRc = DM_OK;
    g_stEnv.u32CdpCalls = 0u;
    g_stEnv.u64FakeMonoMs += 2000ull;
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                          "{\"jsonrpc\":\"2.0\",\"id\":4872,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_browser_cdp\",\"arguments\":{"
                          "\"method\":\"Runtime.evaluate\",\"params\":{\"expression\":\"21*2\"}}}}",
                          DM_FALSE, &iStatus, acResp, sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_EQ(g_stEnv.u32CdpCalls, 1u);
    ASSERT_STR_EQ(g_stEnv.acLastCdpMethod, "Runtime.evaluate");
    ASSERT_TRUE(NULL != strstr(g_stEnv.acLastCdpParams, "21*2"));
    ASSERT_TRUE(NULL != strstr(acResp, "\"value\":42"));

    g_stEnv.iCdpMockRc = DM_TIMEOUT;
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                          "{\"jsonrpc\":\"2.0\",\"id\":4873,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_browser_cdp\","
                          "\"arguments\":{\"method\":\"Runtime.evaluate\",\"timeout_ms\":5000}}}",
                          DM_FALSE, &iStatus, acResp, sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 504);
    ASSERT_EQ(parse_err_code(acResp), DM_TIMEOUT);
    ASSERT_TRUE(NULL != strstr(g_stEnv.acLastDfxLine, "http=504"));
    bf_dfx_log_set_sink(NULL, NULL);

    /* 11i. BF-491 + BF-563: botflow_chat_list_convs(members, 0 dm_bot) +
     *      botflow_chat_open_dm 废除(-32601) + target_bot_id 直达 dm_human(跨项目 403) */
    g_stEnv.u64FakeMonoMs += 2000ull;
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                          "{\"jsonrpc\":\"2.0\",\"id\":4911,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_chat_list_convs\",\"arguments\":{}}}",
                          DM_FALSE, &iStatus, acResp, sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"members\":["));
    ASSERT_TRUE(NULL != strstr(acResp, "\"name\":\"ManagerBot\""));
    ASSERT_TRUE(NULL != strstr(acResp, "\"role_name\":\"coder\""));
    ASSERT_TRUE(NULL != strstr(acResp, "\"member_bot_ids\":["));
    ASSERT_TRUE(NULL == strstr(acResp, "\"kind\":\"dm_bot\""));

    /* BF-563: 已废除的 botflow_chat_open_dm 调用返回 JSON-RPC -32601 */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":4912,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_chat_open_dm\","
                   "\"arguments\":{\"target_bot_id\":%lld}}}",
                   (long long)g_stEnv.i64NormalBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(parse_err_code(acResp), -32601);

    /* BF-563 / ANOM-5: 跨项目非主控强拦 403；双主控跨项目放行且双向复用同一 dm_bot */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":4913,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_chat_send\","
                   "\"arguments\":{\"target_bot_id\":%lld,\"text\":\"cross proj hijack\"}}}",
                   (long long)g_stEnv.i64OtherProjBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 403);
    ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

    /* 非主控普通 Bot -> 跨项目主控 仍严拦 403 */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":49131,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_chat_send\","
                   "\"arguments\":{\"target_bot_id\":%lld,\"text\":\"normal to cross mgr\"}}}",
                   (long long)g_stEnv.i64OtherProjMgrBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 403);
    ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

    /* 项目主控 <-> 跨项目主控 放行且双向复用同一 dm_bot */
    {
      char acTokOtherMgr[128];
      int64 i64CrossConvA = 0;
      int64 i64CrossConvB = 0;

      ASSERT_EQ(gate_token_issue(g_stEnv.i64OtherProjID, g_stEnv.i64OtherProjMgrBotID,
                                 acTokOtherMgr, sizeof(acTokOtherMgr)),
                DM_OK);
      g_stEnv.u64FakeMonoMs += 2000ull;
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"jsonrpc\":\"2.0\",\"id\":49132,\"method\":\"tools/call\","
                     "\"params\":{\"name\":\"botflow_chat_send\","
                     "\"arguments\":{\"target_bot_id\":%lld,\"text\":\"mgr to cross mgr\"}}}",
                     (long long)g_stEnv.i64OtherProjMgrBotID);
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL != strstr(acResp, "\"routed_kind\":\"dm_bot\""));
      pstDoc = dm_json_read(acResp, strlen(acResp), 0u, &iErr);
      ASSERT_TRUE(NULL != pstDoc);
      i64CrossConvA = dm_json_int(dm_json_doc_root(pstDoc), "/result/data/conv_id", 0);
      ASSERT_TRUE(i64CrossConvA > 0);
      dm_json_doc_free(pstDoc);

      g_stEnv.u64FakeMonoMs += 2000ull;
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"jsonrpc\":\"2.0\",\"id\":49133,\"method\":\"tools/call\","
                     "\"params\":{\"name\":\"botflow_chat_send\","
                     "\"arguments\":{\"target_bot_id\":%lld,\"text\":\"cross mgr reply\","
                     "\"trigger_wake\":false}}}",
                     (long long)g_stEnv.i64MgrBotID);
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokOtherMgr, acReq, DM_FALSE, &iStatus,
                            acResp, sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);
      pstDoc = dm_json_read(acResp, strlen(acResp), 0u, &iErr);
      ASSERT_TRUE(NULL != pstDoc);
      i64CrossConvB = dm_json_int(dm_json_doc_root(pstDoc), "/result/data/conv_id", 0);
      ASSERT_EQ(i64CrossConvB, i64CrossConvA);
      dm_json_doc_free(pstDoc);
    }

    /* BF-571: botflow_chat_send(target_bot_id) 自动 find-or-create 同项目 dm_bot 并唤醒 */
    {
      int64 i64DmBotConvID = 0;
      g_stEnv.u64FakeMonoMs += 2000ull;
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"jsonrpc\":\"2.0\",\"id\":4914,\"method\":\"tools/call\","
                     "\"params\":{\"name\":\"botflow_chat_send\","
                     "\"arguments\":{\"target_bot_id\":%lld,\"text\":\"hello dm_bot direct\"}}}",
                     (long long)g_stEnv.i64NormalBotID);
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL != strstr(acResp, "\"routed_kind\":\"dm_bot\""));
      /* BF-647: Director/Foreman omitted wake defaults to wake=true (woken_count:1) */
      ASSERT_TRUE(NULL != strstr(acResp, "\"woken_count\":1"));
      pstDoc = dm_json_read(acResp, strlen(acResp), 0u, &iErr);
      ASSERT_TRUE(NULL != pstDoc);
      i64DmBotConvID = dm_json_int(dm_json_doc_root(pstDoc), "/result/data/conv_id", 0);
      ASSERT_TRUE(i64DmBotConvID > 0);
      ASSERT_TRUE(i64DmBotConvID != g_stEnv.i64NormalDmConvID);
      dm_json_doc_free(pstDoc);

      /* 显式 wake=true 唤醒同项目 dm_bot 对端 */
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"jsonrpc\":\"2.0\",\"id\":49141,\"method\":\"tools/call\","
                     "\"params\":{\"name\":\"botflow_chat_send\","
                     "\"arguments\":{\"target_bot_id\":%lld,\"text\":\"explicit wake\","
                     "\"wake\":true}}}",
                     (long long)g_stEnv.i64NormalBotID);
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL != strstr(acResp, "\"routed_kind\":\"dm_bot\""));
      ASSERT_TRUE(NULL != strstr(acResp, "\"woken_count\":1"));

      /* trigger_wake=false 幂等复用同一 dm_bot 静默投递 */
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"jsonrpc\":\"2.0\",\"id\":4915,\"method\":\"tools/call\","
                     "\"params\":{\"name\":\"botflow_chat_send\","
                     "\"arguments\":{\"target_bot_id\":%lld,\"text\":\"silent note\","
                     "\"trigger_wake\":false}}}",
                     (long long)g_stEnv.i64NormalBotID);
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL != strstr(acResp, "\"routed_kind\":\"dm_bot\""));
      ASSERT_TRUE(NULL != strstr(acResp, "\"woken_count\":0"));
      pstDoc = dm_json_read(acResp, strlen(acResp), 0u, &iErr);
      ASSERT_TRUE(NULL != pstDoc);
      ASSERT_EQ(dm_json_int(dm_json_doc_root(pstDoc), "/result/data/conv_id", 0), i64DmBotConvID);
      dm_json_doc_free(pstDoc);
    }

    /* 11j. BF-509: server/discover 与无 capability 探测方法返 HTTP 200 + JSON-RPC -32601（0 WARN）
     */
    bf_dfx_log_set_sink(hook_dfx_sink, &g_stEnv);
    g_stEnv.u32DfxCount = 0u;
    g_stEnv.acLastDfxLine[0] = '\0';
    g_stEnv.u64FakeMonoMs += 2000ull;
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                          "{\"jsonrpc\":\"2.0\",\"id\":5091,\"method\":\"server/discover\"}",
                          DM_FALSE, &iStatus, acResp, sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_EQ(parse_err_code(acResp), -32601);
    ASSERT_TRUE(NULL != strstr(acResp, "\"id\":5091"));
    ASSERT_TRUE(NULL != strstr(acResp, "\"Method not found\""));
    ASSERT_TRUE(NULL == strstr(g_stEnv.acLastDfxLine, "MCP_HTTP_ERR"));

    ASSERT_EQ(
        http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                    "{\"jsonrpc\":\"2.0\",\"id\":\"probe-res\",\"method\":\"resources/list\"}",
                    DM_FALSE, &iStatus, acResp, sizeof(acResp)),
        DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_EQ(parse_err_code(acResp), -32601);
    ASSERT_TRUE(NULL != strstr(acResp, "\"id\":\"probe-res\""));
    ASSERT_TRUE(NULL == strstr(g_stEnv.acLastDfxLine, "MCP_HTTP_ERR"));

    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                          "{\"jsonrpc\":\"2.0\",\"id\":5092,\"method\":\"prompts/list\"}", DM_FALSE,
                          &iStatus, acResp, sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_EQ(parse_err_code(acResp), -32601);
    ASSERT_TRUE(NULL == strstr(g_stEnv.acLastDfxLine, "MCP_HTTP_ERR"));

    /* 真正非法请求（如 tools/call 缺 params.name）仍返 HTTP 400 并记录 MCP_HTTP_ERR WARN */
    ASSERT_EQ(
        http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                    "{\"jsonrpc\":\"2.0\",\"id\":5093,\"method\":\"tools/call\",\"params\":{}}",
                    DM_FALSE, &iStatus, acResp, sizeof(acResp)),
        DM_OK);
    ASSERT_EQ(iStatus, 400);
    ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_BAD_REQ);
    ASSERT_TRUE(NULL != strstr(g_stEnv.acLastDfxLine, "MCP_HTTP_ERR"));
    ASSERT_TRUE(NULL != strstr(g_stEnv.acLastDfxLine, "http=400"));
    bf_dfx_log_set_sink(NULL, NULL);

    /* 11k. BF-528 (TC-L1-18 / S-07): question 挂起 -> WAITING_USER -> answer_json 唤醒 -> THINKING
     */
    {
      bf402_mcp_wake_ctx_st stWake;
      bf_push_presence_st stAfterPres;

      memset(&stWake, 0, sizeof(stWake));
      stWake.i64ProjID = g_stEnv.i64ProjID;
      stWake.i64CheckBotID = g_stEnv.i64MgrBotID;
      stWake.pcExpectedKind = "question";
      stWake.pcAction = "allow_once";
      stWake.pcAnswerJson = "{\"selected_ids\":[\"A\"],\"free_text\":\"ok\",\"action\":\"submit\"}";
      ASSERT_EQ(dm_timer_init(dm_default_loop(), &stWake.stTimer), 0);
      ASSERT_EQ(dm_timer_start(&stWake.stTimer, bf402_on_wake_timer, 20u, 20u), 0);
      g_stEnv.u64FakeMonoMs += 2000ull;
      ASSERT_EQ(
          http_do_req(
              u16Port, "POST", "/mcp", acTokMgr,
              "{\"jsonrpc\":\"2.0\",\"id\":5281,\"method\":\"tools/call\",\"params\":{"
              "\"name\":\"botflow_request_user_interaction\",\"arguments\":{"
              "\"kind\":\"question\",\"title\":\"请选择构建策略\","
              "\"payload_json\":\"{\\\"options\\\":[{\\\"id\\\":\\\"A\\\",\\\"label\\\":"
              "\\\"Release\\\","
              "\\\"recommended\\\":true}],\\\"allow_free_text\\\":true}\",\"await_reply\":true}}}",
              DM_FALSE, &iStatus, acResp, sizeof(acResp)),
          DM_OK);
      (void)dm_timer_stop(&stWake.stTimer);
      dm_close((dm_handle_st *)&stWake.stTimer, NULL);
      run_loop_ms(20u);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(DM_TRUE == stWake.bWoke);
      ASSERT_EQ(stWake.stSeenPres.eState, BF_BOT_ST_WAITING_USER);
      ASSERT_STR_EQ(stWake.stSeenPres.acWaitKind, "question");
      ASSERT_STR_EQ(stWake.stSeenPres.acWaitRefID, stWake.acSeenTodoID);
      ASSERT_TRUE(NULL != strstr(acResp, "selected_ids"));
      ASSERT_TRUE(NULL != strstr(acResp, "submit"));
      memset(&stAfterPres, 0, sizeof(stAfterPres));
      ASSERT_EQ(push_presence_get(g_stEnv.i64MgrBotID, &stAfterPres), DM_OK);
      ASSERT_EQ(stAfterPres.eState, BF_BOT_ST_THINKING);
      (void)gate_todo_cancel(stWake.acSeenTodoID, "test_done");
    }

    /* 11l. BF-639 P0-11B + BF-724 + BF-732 + BF-762 + BF-750/683/701 + S1226-200321: 49 项内置工具
     */
    ASSERT_EQ(BF_MCP_BUILTIN_TOOL_COUNT, 54u);
    g_stEnv.u64FakeMonoMs += 2000ull;
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                          "{\"jsonrpc\":\"2.0\",\"id\":5330,\"method\":\"tools/list\"}", DM_FALSE,
                          &iStatus, acResp, sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_chat_handoff_trigger\""));
    ASSERT_TRUE(NULL == strstr(acResp, "\"botflow_worker_spawn\""));
    ASSERT_TRUE(NULL == strstr(acResp, "\"botflow_chat_conv_dissolve\""));
    ASSERT_TRUE(NULL == strstr(acResp, "\"botflow_chat_open_dm\""));
    ASSERT_TRUE(NULL == strstr(acResp, "proj_delete"));

    g_stEnv.u64FakeMonoMs += 2000ull;
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                          "{\"jsonrpc\":\"2.0\",\"id\":53301,\"method\":\"tools/list\"}", DM_FALSE,
                          &iStatus, acResp, sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_worker_spawn\""));
    ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_worker_retire\""));
    ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_chat_handoff_trigger\""));
    ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_task_schedule_list\""));
    ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_task_schedule_upsert\""));
    ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_task_schedule_delete\""));
    ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_task_batch_create\""));
    ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_bot_list\""));
    ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_bot_create\""));
    ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_bot_update\""));
    ASSERT_TRUE(NULL == strstr(acResp, "\"botflow_chat_conv_dissolve\""));
    ASSERT_TRUE(NULL == strstr(acResp, "\"botflow_bot_delete\""));
    ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_proj_create\""));
    ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_proj_update\""));

    g_stEnv.u64FakeMonoMs += 2000ull;
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                          "{\"jsonrpc\":\"2.0\",\"id\":5331,\"method\":\"tools/call\",\"params\":{"
                          "\"name\":\"botflow_chat_handoff_trigger\",\"arguments\":{"
                          "\"summary\":\"MCP#28 self handoff summary\","
                          "\"state_file\":\"/tmp/STATE.md\","
                          "\"must_read\":[\"docs/a.md\",\"docs/b.md\"],"
                          "\"reason\":\"ai_self_handoff\","
                          "\"defer_after_turn\":false}}}",
                          DM_FALSE, &iStatus, acResp, sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"ok\":true"));
    ASSERT_TRUE(NULL != strstr(acResp, "\"deferred\":false"));
    ASSERT_TRUE(NULL != strstr(acResp, "MCP#28 self handoff summary"));

    /* 11m. Wave 1 L2a 跨切片联动 #2：W1-A MCP defer_after_turn=true 挂起 ->
     *      W1-B bf_chat_handoff_on_turn_idle 在轮次结束自动软重置落库持久化前导 + STATE.md 0 覆写
     */
    {
      char acStatePath[320];
      const char *pcStateOrig = "# L2A STATE.md Original\nkeep-every-byte=1\n";
      size_t uStateOrigLen = strlen(pcStateOrig);
      char *pcStateAfter = NULL;
      size_t uStateAfterLen = 0u;
      bf_chat_msg_send_in_st stSendIn;
      l2a_mcp_handoff_wait_st stW;
      int64 i64ActiveTurn = 0;

      /* 使用空闲的 ManagerBot 启动真实活跃轮次，验证 MCP defer_after_turn=true 挂起至空闲边界 */
      ASSERT_EQ(
          bf_chat_handoff_mark_injected(g_stEnv.i64MgrBotID, g_stEnv.i64MgrDmConvID, NULL, NULL),
          DM_OK);
      run_loop_ms(60u);

      /* 写入原始 STATE.md，后续校验字节 100% 不变 */
      (void)snprintf(acStatePath, sizeof(acStatePath), "%s/STATE.md", acDir);
      ASSERT_EQ(dm_fs_write_atomic(acStatePath, pcStateOrig, uStateOrigLen, 0600), DM_OK);

      /* 发送消息启动真实活跃轮次 */
      memset(&stSendIn, 0, sizeof(stSendIn));
      stSendIn.i64ConvID = g_stEnv.i64MgrDmConvID;
      stSendIn.i64TargetBotID = g_stEnv.i64MgrBotID;
      stSendIn.pcBodyText = "L2a deferred handoff active turn";
      memset(&stW, 0, sizeof(stW));
      ASSERT_EQ(bf_chat_msg_send(&stSendIn, l2a_on_msg_send, &stW), DM_OK);
      while (DM_FALSE == stW.bDone)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      }
      ASSERT_EQ(stW.iRc, DM_OK);
      i64ActiveTurn = stW.i64TurnID;
      ASSERT_TRUE(i64ActiveTurn > 0);

      /* 活跃轮次中经 MCP HTTP 调 botflow_chat_handoff_trigger(defer_after_turn=true) */
      g_stEnv.u64FakeMonoMs += 2000ull;
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"jsonrpc\":\"2.0\",\"id\":5332,\"method\":\"tools/call\",\"params\":{"
                     "\"name\":\"botflow_chat_handoff_trigger\",\"arguments\":{"
                     "\"conv_id\":%lld,"
                     "\"summary\":\"L2A_DEFERRED_SUMMARY_9527\","
                     "\"state_file\":\"%s\","
                     "\"must_read\":[\"docs/design.md\"],"
                     "\"reason\":\"ai_self_handoff\","
                     "\"defer_after_turn\":true}}}",
                     (long long)g_stEnv.i64MgrDmConvID, acStatePath);
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL != strstr(acResp, "\"ok\":true"));
      ASSERT_TRUE(NULL != strstr(acResp, "\"deferred\":true"));

      /* 轮次尚未结束：绝不提前切轨落库 pending */
      memset(&stW, 0, sizeof(stW));
      ASSERT_EQ(bf_chat_handoff_peek_persisted(g_stEnv.i64MgrBotID, g_stEnv.i64MgrDmConvID,
                                               l2a_on_peek, &stW),
                DM_OK);
      while (DM_FALSE == stW.bDone)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      }
      ASSERT_EQ(stW.iRc, DM_OK);
      ASSERT_EQ(stW.bPending, DM_FALSE);

      /* 结束轮次并触发 W1-B bf_chat_handoff_on_turn_idle 空闲边界自动执行软重置 */
      memset(&stW, 0, sizeof(stW));
      ASSERT_EQ(bf_chat_turn_finish(i64ActiveTurn, g_stEnv.i64MgrDmConvID, g_stEnv.i64MgrBotID,
                                    "turn complete", "{}", "done", l2a_on_turn_finish, &stW),
                DM_OK);
      while (DM_FALSE == stW.bDone)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      }
      ASSERT_EQ(stW.iRc, DM_OK);
      ASSERT_EQ(bf_chat_handoff_on_turn_idle(g_stEnv.i64MgrBotID, g_stEnv.i64MgrDmConvID), DM_OK);
      run_loop_ms(120u);

      /* 从 SQLite 持久化读回 [SESSION_HANDOFF] 前导并验 STATE.md 0 字节覆写 */
      memset(&stW, 0, sizeof(stW));
      ASSERT_EQ(bf_chat_handoff_peek_persisted(g_stEnv.i64MgrBotID, g_stEnv.i64MgrDmConvID,
                                               l2a_on_peek, &stW),
                DM_OK);
      while (DM_FALSE == stW.bDone)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      }
      ASSERT_EQ(stW.iRc, DM_OK);
      ASSERT_EQ(stW.bPending, DM_TRUE);
      ASSERT_TRUE(NULL != strstr(stW.acBuf, "[SESSION_HANDOFF mode="));
      ASSERT_TRUE(NULL != strstr(stW.acBuf, "L2A_DEFERRED_SUMMARY_9527"));
      ASSERT_TRUE(NULL != strstr(stW.acBuf, "STATE.md"));

      ASSERT_EQ(dm_fs_read_file(acStatePath, 4096u, &pcStateAfter, &uStateAfterLen), DM_OK);
      ASSERT_EQ(uStateAfterLen, uStateOrigLen);
      ASSERT_TRUE(0 == memcmp(pcStateAfter, pcStateOrig, uStateOrigLen));
      dm_free(pcStateAfter);

      /* 标记已送达后严格一次性清零 */
      ASSERT_EQ(
          bf_chat_handoff_mark_injected(g_stEnv.i64MgrBotID, g_stEnv.i64MgrDmConvID, NULL, NULL),
          DM_OK);
      run_loop_ms(60u);
      memset(&stW, 0, sizeof(stW));
      ASSERT_EQ(bf_chat_handoff_peek_persisted(g_stEnv.i64MgrBotID, g_stEnv.i64MgrDmConvID,
                                               l2a_on_peek, &stW),
                DM_OK);
      while (DM_FALSE == stW.bDone)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      }
      ASSERT_EQ(stW.iRc, DM_OK);
      ASSERT_EQ(stW.bPending, DM_FALSE);
    }

    /* 11m. W2-C 专项 L1 回归：BF-522 takeover 锁 / BF-530 term_read / BF-537 日程 / BF-538 批次 /
     * BF-539 Bot目录 / BF-540 花名册与 Plush 装扮+5s去重 */
    {
      bf_browser_lock_state_st stLk;
      char acReq[1024];
      char acWtDir[320];
      uint32 u32TermID = 0u;
      int64 i64SchedID = 0;
      int64 i64CreatedBotID = 0;
      int64 i64DedupBotID = 0;
      dm_json_doc_t *pstD = NULL;
      int iJErr = DM_OK;

      /* BF-522: botflow_browser_takeover 置位接管锁 -> 后续 CDP 返 403 + BF_TOOL_E_TAKEOVER_ACTIVE
       */
      g_stEnv.u64FakeMonoMs += 2000ull;
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                            "{\"jsonrpc\":\"2.0\",\"id\":6001,\"method\":\"tools/call\","
                            "\"params\":{\"name\":\"botflow_browser_takeover\","
                            "\"arguments\":{\"title\":\"Need human login\"}}}",
                            DM_FALSE, &iStatus, acResp, sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL != strstr(acResp, "takeover_active"));
      memset(&stLk, 0, sizeof(stLk));
      ASSERT_EQ(bf_biz_tool_browser_lock_get(g_stEnv.i64ProjID, &stLk), DM_OK);
      ASSERT_TRUE(stLk.u32TakeoverCount >= 1u);
      ASSERT_EQ(bf_biz_tool_browser_check_ai_access(g_stEnv.i64ProjID, BF_TOOL_BOP_CDP),
                BF_TOOL_E_TAKEOVER_ACTIVE);
      g_stEnv.u64FakeMonoMs += 2000ull;
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                            "{\"jsonrpc\":\"2.0\",\"id\":6002,\"method\":\"tools/call\","
                            "\"params\":{\"name\":\"botflow_browser_cdp\","
                            "\"arguments\":{\"method\":\"DOM.getOuterHTML\"}}}",
                            DM_FALSE, &iStatus, acResp, sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 403);
      ASSERT_EQ(parse_err_code(acResp), BF_TOOL_E_TAKEOVER_ACTIVE);
      ASSERT_EQ(
          bf_biz_tool_browser_lock(g_stEnv.i64ProjID, BF_TOOL_LOCK_TAKEOVER, DM_FALSE, "", &stLk),
          DM_OK);
      ASSERT_EQ(bf_biz_tool_browser_check_ai_access(g_stEnv.i64ProjID, BF_TOOL_BOP_CDP), DM_OK);

      /* BF-530 + BF-539: term_open 缺省取 Bot 独立 work_dir + term_read 返 raw_ring/clean_cmds */
      (void)snprintf(acWtDir, sizeof(acWtDir), "%s/bot_wt_dir", acDir);
      ASSERT_EQ(dm_fs_mkdir_p(acWtDir, 0700), DM_OK);
      {
        bf_chat_bot_st stGotBot;
        bool_t bGotDone = DM_FALSE;
        /* 通过 botflow_bot_list 取 normal bot 的 bot_uid 并写其独立 work_dir */
        g_stEnv.u64FakeMonoMs += 2000ull;
        ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                              "{\"jsonrpc\":\"2.0\",\"id\":6003,\"method\":\"tools/call\","
                              "\"params\":{\"name\":\"botflow_bot_list\",\"arguments\":{}}}",
                              DM_FALSE, &iStatus, acResp, sizeof(acResp)),
                  DM_OK);
        ASSERT_EQ(iStatus, 200);
        /* OBS-TOKEN-1: 默认 compact=true 省略 role_prompt/avatar_json，带 ephemeral */
        ASSERT_TRUE(NULL != strstr(acResp, "presence_state"));
        ASSERT_TRUE(NULL == strstr(acResp, "role_prompt"));
        ASSERT_TRUE(NULL != strstr(acResp, "ephemeral"));
        ASSERT_TRUE(NULL != strstr(acResp, "work_dir"));
        /* 显式 compact=false 才返回完整 role_prompt */
        g_stEnv.u64FakeMonoMs += 2000ull;
        ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                              "{\"jsonrpc\":\"2.0\",\"id\":60031,\"method\":\"tools/call\","
                              "\"params\":{\"name\":\"botflow_bot_list\","
                              "\"arguments\":{\"compact\":false}}}",
                              DM_FALSE, &iStatus, acResp, sizeof(acResp)),
                  DM_OK);
        ASSERT_EQ(iStatus, 200);
        ASSERT_TRUE(NULL != strstr(acResp, "role_prompt"));
        (void)stGotBot;
        (void)bGotDone;
      }
      g_stEnv.u64FakeMonoMs += 2000ull;
#ifdef _WIN32
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                            "{\"jsonrpc\":\"2.0\",\"id\":6004,\"method\":\"tools/call\","
                            "\"params\":{\"name\":\"botflow_tool_term_open\","
                            "\"arguments\":{\"program\":\"cmd.exe\",\"pty\":false}}}",
                            DM_FALSE, &iStatus, acResp, sizeof(acResp)),
                DM_OK);
#else
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                            "{\"jsonrpc\":\"2.0\",\"id\":6004,\"method\":\"tools/call\","
                            "\"params\":{\"name\":\"botflow_tool_term_open\","
                            "\"arguments\":{\"program\":\"/bin/cat\",\"pty\":false}}}",
                            DM_FALSE, &iStatus, acResp, sizeof(acResp)),
                DM_OK);
#endif
      ASSERT_EQ(iStatus, 200);
      {
        const char *pcTid = strstr(acResp, "term_id\\\":");
        ASSERT_TRUE(NULL != pcTid);
        u32TermID = (uint32)strtoul(pcTid + 10, NULL, 10);
        ASSERT_TRUE(u32TermID > 0u);
      }
      {
        static const char s_acOut[] = "BF530_READ_OK_42\n";
        ASSERT_EQ(bf_biz_tool_term_feed_output(u32TermID, (const uint8 *)s_acOut,
                                               (uint32)(sizeof(s_acOut) - 1u)),
                  DM_OK);
      }
      g_stEnv.u64FakeMonoMs += 2000ull;
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"jsonrpc\":\"2.0\",\"id\":6005,\"method\":\"tools/call\","
                     "\"params\":{\"name\":\"botflow_tool_term_read\","
                     "\"arguments\":{\"term_id\":%u}}}",
                     (unsigned)u32TermID);
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL != strstr(acResp, "raw_ring"));
      ASSERT_TRUE(NULL != strstr(acResp, "clean_cmds"));
      ASSERT_TRUE(NULL != strstr(acResp, "BF530_READ_OK_42"));
      (void)bf_biz_tool_term_close(u32TermID);
      run_loop_ms(120u);

      /* BF-537: 定时日程 MCP 鉴权与增查删 */
      g_stEnv.u64FakeMonoMs += 2000ull;
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                            "{\"jsonrpc\":\"2.0\",\"id\":6006,\"method\":\"tools/call\","
                            "\"params\":{\"name\":\"botflow_task_schedule_upsert\","
                            "\"arguments\":{\"expr\":\"0 9 * * *\",\"prompt\":\"daily\"}}}",
                            DM_FALSE, &iStatus, acResp, sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 403);
      ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

      g_stEnv.u64FakeMonoMs += 2000ull;
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"jsonrpc\":\"2.0\",\"id\":6007,\"method\":\"tools/call\","
                     "\"params\":{\"name\":\"botflow_task_schedule_upsert\","
                     "\"arguments\":{\"bot_id\":%lld,\"expr\":\"0 9 * * *\","
                     "\"timezone\":\"Asia/Shanghai\",\"prompt\":\"daily standup\"}}}",
                     (long long)g_stEnv.i64NormalBotID);
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL != strstr(acResp, "schedule_id"));
      ASSERT_TRUE(NULL != strstr(acResp, "next_run_ms"));
      {
        const char *pcSid = strstr(acResp, "schedule_id\\\":");
        ASSERT_TRUE(NULL != pcSid);
        i64SchedID = strtoll(pcSid + 14, NULL, 10);
        ASSERT_TRUE(i64SchedID > 0);
      }

      g_stEnv.u64FakeMonoMs += 2000ull;
      ASSERT_EQ(
          http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                      "{\"jsonrpc\":\"2.0\",\"id\":6008,\"method\":\"tools/call\","
                      "\"params\":{\"name\":\"botflow_task_schedule_list\",\"arguments\":{}}}",
                      DM_FALSE, &iStatus, acResp, sizeof(acResp)),
          DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL != strstr(acResp, "Asia/Shanghai"));
      ASSERT_TRUE(NULL != strstr(acResp, "daily standup"));

      g_stEnv.u64FakeMonoMs += 2000ull;
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"jsonrpc\":\"2.0\",\"id\":6009,\"method\":\"tools/call\","
                     "\"params\":{\"name\":\"botflow_task_schedule_delete\","
                     "\"arguments\":{\"id\":%lld}}}",
                     (long long)i64SchedID);
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal, acReq, DM_FALSE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 403);
      ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

      g_stEnv.u64FakeMonoMs += 2000ull;
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);

      /* BF-538: botflow_task_batch_create 鉴权与建批次 */
      g_stEnv.u64FakeMonoMs += 2000ull;
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"jsonrpc\":\"2.0\",\"id\":6010,\"method\":\"tools/call\","
                     "\"params\":{\"name\":\"botflow_task_batch_create\","
                     "\"arguments\":{\"title\":\"W2 Batch\",\"mode\":\"ALL\",\"tasks\":["
                     "{\"title\":\"Sub A\",\"assignee_bot_id\":%lld,\"desc\":\"d1\"},"
                     "{\"title\":\"Sub B\",\"assignee_bot_id\":%lld,\"desc\":\"d2\"}]}}}",
                     (long long)g_stEnv.i64NormalBotID, (long long)g_stEnv.i64MgrBotID);
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal, acReq, DM_FALSE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 403);
      ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

      g_stEnv.u64FakeMonoMs += 2000ull;
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL != strstr(acResp, "batch_id"));
      ASSERT_TRUE(NULL != strstr(acResp, "task_ids"));

      /* BF-540: botflow_bot_create / update（权限 + Plush 预设展开 + 5s 幂等去重 +
       * role_prompt/work_dir） */
      g_stEnv.u64FakeMonoMs += 2000ull;
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                            "{\"jsonrpc\":\"2.0\",\"id\":6011,\"method\":\"tools/call\","
                            "\"params\":{\"name\":\"botflow_bot_create\","
                            "\"arguments\":{\"name\":\"DeniedBot\"}}}",
                            DM_FALSE, &iStatus, acResp, sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 403);
      ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

      g_stEnv.u64FakeMonoMs += 2000ull;
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"jsonrpc\":\"2.0\",\"id\":6012,\"method\":\"tools/call\","
                     "\"params\":{\"name\":\"botflow_bot_create\",\"arguments\":{"
                     "\"name\":\"ArchBot540\",\"role_name\":\"架构师\","
                     "\"role_prompt\":\"Write precise LLD specs\","
                     "\"avatar_preset\":\"architect\",\"work_dir\":\"%s\"}}}",
                     acWtDir);
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL != strstr(acResp, "#FF8A3D"));
      ASSERT_TRUE(NULL != strstr(acResp, "beanie"));
      ASSERT_TRUE(NULL != strstr(acResp, "dedup\\\":false"));
      {
        const char *pcBid = strstr(acResp, "bot_id\\\":");
        ASSERT_TRUE(NULL != pcBid);
        i64CreatedBotID = strtoll(pcBid + 9, NULL, 10);
        ASSERT_TRUE(i64CreatedBotID > 0);
      }

      /* 5s 内同配置重发 -> 幂等命中返回同一 bot_id */
      g_stEnv.u64FakeMonoMs += 1500ull;
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL != strstr(acResp, "dedup\\\":true"));
      {
        const char *pcBid = strstr(acResp, "bot_id\\\":");
        ASSERT_TRUE(NULL != pcBid);
        i64DedupBotID = strtoll(pcBid + 9, NULL, 10);
        ASSERT_EQ(i64DedupBotID, i64CreatedBotID);
      }

      /* botflow_bot_update 更新装扮与角色提示词，并经 botflow_bot_list 读回核验 */
      g_stEnv.u64FakeMonoMs += 2000ull;
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"jsonrpc\":\"2.0\",\"id\":6013,\"method\":\"tools/call\","
                     "\"params\":{\"name\":\"botflow_bot_update\",\"arguments\":{"
                     "\"bot_id\":%lld,\"avatar_preset\":\"core\","
                     "\"role_prompt\":\"Core C11 developer prompt\"}}}",
                     (long long)i64CreatedBotID);
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL != strstr(acResp, "#E7B416"));
      ASSERT_TRUE(NULL != strstr(acResp, "drop"));

      g_stEnv.u64FakeMonoMs += 2000ull;
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                            "{\"jsonrpc\":\"2.0\",\"id\":6014,\"method\":\"tools/call\","
                            "\"params\":{\"name\":\"botflow_bot_list\","
                            "\"arguments\":{\"compact\":false}}}",
                            DM_FALSE, &iStatus, acResp, sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL != strstr(acResp, "Core C11 developer prompt"));
      ASSERT_TRUE(NULL != strstr(acResp, "bot_wt_dir"));
      (void)pstD;
      (void)iJErr;
    }

    /* 11n. W4 BF-549 / BF-639 P0-11B: redline_get 归 CORE，redline_set 归 DIRECTOR
     * 列表（直调仍放行） */
    {
      g_stEnv.u64FakeMonoMs += 2000ull;
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                            "{\"jsonrpc\":\"2.0\",\"id\":7001,\"method\":\"tools/list\"}", DM_FALSE,
                            &iStatus, acResp, sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL == strstr(acResp, "\"botflow_chat_redline_set\""));
      ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_chat_redline_get\""));
      g_stEnv.u64FakeMonoMs += 2000ull;
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                            "{\"jsonrpc\":\"2.0\",\"id\":70011,\"method\":\"tools/list\"}",
                            DM_FALSE, &iStatus, acResp, sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_chat_redline_set\""));

      /* 初次写入 expected_rev=0 -> 升至 rev=1 */
      g_stEnv.u64FakeMonoMs += 2000ull;
      ASSERT_EQ(
          http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                      "{\"jsonrpc\":\"2.0\",\"id\":7002,\"method\":\"tools/call\","
                      "\"params\":{\"name\":\"botflow_chat_redline_set\",\"arguments\":{"
                      "\"expected_rev\":0,\"redlines\":[\"Never touch libdm\",\"Keep 0 leaks\"]}}}",
                      DM_FALSE, &iStatus, acResp, sizeof(acResp)),
          DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL != strstr(acResp, "\\\"redline_rev\\\":1"));

      /* 携旧 expected_rev=0 并发冲突 -> HTTP 409 + -207014 + current_rev=1 */
      g_stEnv.u64FakeMonoMs += 2000ull;
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                            "{\"jsonrpc\":\"2.0\",\"id\":7003,\"method\":\"tools/call\","
                            "\"params\":{\"name\":\"botflow_chat_redline_set\",\"arguments\":{"
                            "\"expected_rev\":0,\"redlines\":[\"Stale write\"]}}}",
                            DM_FALSE, &iStatus, acResp, sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 409);
      ASSERT_TRUE(NULL != strstr(acResp, "-207014"));
      ASSERT_TRUE(NULL != strstr(acResp, "current_rev=1"));

      /* 调 #37 botflow_chat_redline_get 读最新 rev=1 后重试升至 rev=2 */
      g_stEnv.u64FakeMonoMs += 2000ull;
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                            "{\"jsonrpc\":\"2.0\",\"id\":7004,\"method\":\"tools/call\","
                            "\"params\":{\"name\":\"botflow_chat_redline_get\",\"arguments\":{}}}",
                            DM_FALSE, &iStatus, acResp, sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL != strstr(acResp, "\\\"redline_rev\\\":1"));
      ASSERT_TRUE(NULL != strstr(acResp, "Never touch libdm"));

      g_stEnv.u64FakeMonoMs += 2000ull;
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                            "{\"jsonrpc\":\"2.0\",\"id\":7005,\"method\":\"tools/call\","
                            "\"params\":{\"name\":\"botflow_chat_redline_set\",\"arguments\":{"
                            "\"expected_rev\":1,\"supersede_old_summary\":true,"
                            "\"redlines\":[\"Use pure OS TCP\",\"Keep 0 leaks\"]}}}",
                            DM_FALSE, &iStatus, acResp, sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 200);
      ASSERT_TRUE(NULL != strstr(acResp, "\\\"redline_rev\\\":2"));
      ASSERT_TRUE(NULL != strstr(acResp, "Use pure OS TCP"));
    }

    /* 11o. W5 BF-562 (强人审 3 高危管理 MCP + M4 防代审批/禁 allow_always) & BF-499
     * (review_checklist) */
    {
      bf_sec_todo_item_st *pastTodos =
          (bf_sec_todo_item_st *)dm_calloc_tag(32u, sizeof(*pastTodos), DM_MEM_TAG_SCENARIO);
      bf_sec_grant_item_st astGrants[32];
      uint32 u32TodoBefore = 0u;
      uint32 u32TodoAfter = 0u;
      uint32 u32GrantBefore = 0u;
      uint32 u32GrantAfter = 0u;
      bf_chat_bot_create_in_st stTmpB;
      bf_chat_conv_create_in_st stTmpG;
      int64 ai64GMem[2];
      int64 i64TempBotID = 0;
      int64 i64TempGrpID = 0;

      /* 开启主控 MCP 代审批规则，验证 M4 对 admin_op 仍无条件拒返 DM_PERM */
      ASSERT_EQ(gate_delegate_set(g_stEnv.i64ProjID, g_stEnv.i64MgrBotID,
                                  BF_SEC_DELEGATE_MCP | BF_SEC_DELEGATE_ACP, DM_TRUE, NULL, NULL),
                DM_OK);
      run_loop_ms(30u);

      /* 创建待删临时 Bot 与待解散临时群 */
      memset(&stTmpB, 0, sizeof(stTmpB));
      stTmpB.i64ProjID = g_stEnv.i64ProjID;
      stTmpB.pcName = "TempBotW5";
      stTmpB.pcVendor = "claude";
      stTmpB.pcExecDeviceID = "dev_mac";
      g_stEnv.bAsyncDone = DM_FALSE;
      ASSERT_EQ(bf_chat_bot_create(&stTmpB, on_bot_created, &g_stEnv), DM_OK);
      wait_async(&g_stEnv);
      ASSERT_EQ(g_stEnv.iAsyncRc, DM_OK);
      i64TempBotID = g_stEnv.i64AsyncID;

      ai64GMem[0] = g_stEnv.i64MgrBotID;
      ai64GMem[1] = i64TempBotID;
      memset(&stTmpG, 0, sizeof(stTmpG));
      stTmpG.i64ProjID = g_stEnv.i64ProjID;
      stTmpG.pcKind = "named_group";
      stTmpG.pcTitle = "TempGroupW5";
      stTmpG.pi64MemberBotIDs = ai64GMem;
      stTmpG.u32MemberCount = 2u;
      g_stEnv.bAsyncDone = DM_FALSE;
      ASSERT_EQ(bf_chat_conv_create(&stTmpG, on_conv_created, &g_stEnv), DM_OK);
      wait_async(&g_stEnv);
      ASSERT_EQ(g_stEnv.iAsyncRc, DM_OK);
      i64TempGrpID = g_stEnv.i64AsyncID;

      ASSERT_TRUE(NULL != pastTodos);
      ASSERT_EQ(gate_todo_list(g_stEnv.i64ProjID, "pending", pastTodos, 32u, &u32TodoBefore),
                DM_OK);
      ASSERT_EQ(gate_grant_list(g_stEnv.i64ProjID, 0, astGrants, 32u, &u32GrantBefore), DM_OK);

      /* 非主控普通 Bot 调用全部 3 个高危工具 -> 403 + -204003 且 0 新增审批待办 */
      g_stEnv.u64FakeMonoMs += 2000ull;
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"jsonrpc\":\"2.0\",\"id\":8001,\"method\":\"tools/call\","
                     "\"params\":{\"name\":\"botflow_chat_conv_dissolve\","
                     "\"arguments\":{\"conv_id\":%lld}}}",
                     (long long)i64TempGrpID);
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal, acReq, DM_FALSE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 403);
      ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

      (void)snprintf(
          acReq, sizeof(acReq),
          "{\"jsonrpc\":\"2.0\",\"id\":8002,\"method\":\"tools/call\","
          "\"params\":{\"name\":\"botflow_bot_delete\",\"arguments\":{\"bot_id\":%lld}}}",
          (long long)i64TempBotID);
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal, acReq, DM_FALSE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 403);
      ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal,
                            "{\"jsonrpc\":\"2.0\",\"id\":8003,\"method\":\"tools/call\","
                            "\"params\":{\"name\":\"botflow_proj_create\","
                            "\"arguments\":{\"name\":\"UnauthProj\"}}}",
                            DM_FALSE, &iStatus, acResp, sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 403);
      ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

      /* 主控越界负例（解散 dm_human / 删自己 / 删跨项目 Bot / 空项目名）全部前置硬拒、0 弹卡 */
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"jsonrpc\":\"2.0\",\"id\":8004,\"method\":\"tools/call\","
                     "\"params\":{\"name\":\"botflow_chat_conv_dissolve\","
                     "\"arguments\":{\"conv_id\":%lld}}}",
                     (long long)g_stEnv.i64MgrDmConvID);
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 403);
      ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

      (void)snprintf(
          acReq, sizeof(acReq),
          "{\"jsonrpc\":\"2.0\",\"id\":8005,\"method\":\"tools/call\","
          "\"params\":{\"name\":\"botflow_bot_delete\",\"arguments\":{\"bot_id\":%lld}}}",
          (long long)g_stEnv.i64MgrBotID);
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 403);
      ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

      (void)snprintf(
          acReq, sizeof(acReq),
          "{\"jsonrpc\":\"2.0\",\"id\":8006,\"method\":\"tools/call\","
          "\"params\":{\"name\":\"botflow_bot_delete\",\"arguments\":{\"bot_id\":%lld}}}",
          (long long)g_stEnv.i64OtherProjBotID);
      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                            sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 403);
      ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);

      ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                            "{\"jsonrpc\":\"2.0\",\"id\":8007,\"method\":\"tools/call\","
                            "\"params\":{\"name\":\"botflow_proj_create\","
                            "\"arguments\":{\"name\":\"   \"}}}",
                            DM_FALSE, &iStatus, acResp, sizeof(acResp)),
                DM_OK);
      ASSERT_EQ(iStatus, 400);
      ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_BAD_REQ);

      ASSERT_EQ(gate_todo_list(g_stEnv.i64ProjID, "pending", pastTodos, 32u, &u32TodoAfter), DM_OK);
      dm_free_tag(pastTodos);
      ASSERT_EQ(u32TodoAfter, u32TodoBefore);

      /* 3 项高危工具全闭环（先人工 deny 零副作用 + M4 防代审批/禁 allow_always，再 allow_once
       * 执行） */
      {
        w5_admin_wake_ctx_st stAW;

        /* (A) botflow_proj_create: deny + 防代审批(DM_PERM) + 禁
         * allow_always(BF_SEC_E_DANGEROUS_ALWAYS) */
        memset(&stAW, 0, sizeof(stAW));
        stAW.i64ProjID = g_stEnv.i64ProjID;
        stAW.i64MgrBotID = g_stEnv.i64MgrBotID;
        stAW.pcHumanAction = "deny";
        stAW.bTestSecurityGuards = DM_TRUE;
        ASSERT_EQ(dm_timer_init(dm_default_loop(), &stAW.stTimer), 0);
        ASSERT_EQ(dm_timer_start(&stAW.stTimer, w5_on_admin_wake_timer, 20u, 20u), 0);
        g_stEnv.u64FakeMonoMs += 2000ull;
        ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                              "{\"jsonrpc\":\"2.0\",\"id\":8010,\"method\":\"tools/call\","
                              "\"params\":{\"name\":\"botflow_proj_create\","
                              "\"arguments\":{\"name\":\"W5DeniedProj\",\"reason\":\"test\"}}}",
                              DM_FALSE, &iStatus, acResp, sizeof(acResp)),
                  DM_OK);
        (void)dm_timer_stop(&stAW.stTimer);
        dm_close((dm_handle_st *)&stAW.stTimer, NULL);
        run_loop_ms(20u);
        ASSERT_EQ(iStatus, 200);
        ASSERT_TRUE(DM_TRUE == stAW.bWoke);
        ASSERT_TRUE(DM_TRUE == stAW.bSawDangerousOpt);
        ASSERT_TRUE(DM_TRUE == stAW.bSawAllowAlwaysDisabled);
        ASSERT_EQ(stAW.iDelegateRc, DM_PERM);
        ASSERT_EQ(stAW.iAlwaysRc, BF_SEC_E_DANGEROUS_ALWAYS);
        ASSERT_EQ(stAW.iHumanRc, DM_OK);
        ASSERT_TRUE(NULL != strstr(acResp, "\\\"approved\\\":false"));
        ASSERT_TRUE(NULL != strstr(acResp, "\\\"status\\\":\\\"denied\\\""));
        ASSERT_EQ(gate_grant_list(g_stEnv.i64ProjID, 0, astGrants, 32u, &u32GrantAfter), DM_OK);
        ASSERT_EQ(u32GrantAfter, u32GrantBefore);

        /* (B) botflow_proj_create: allow_once -> 真实新建项目 */
        memset(&stAW, 0, sizeof(stAW));
        stAW.i64ProjID = g_stEnv.i64ProjID;
        stAW.i64MgrBotID = g_stEnv.i64MgrBotID;
        stAW.pcHumanAction = "allow_once";
        ASSERT_EQ(dm_timer_init(dm_default_loop(), &stAW.stTimer), 0);
        ASSERT_EQ(dm_timer_start(&stAW.stTimer, w5_on_admin_wake_timer, 20u, 20u), 0);
        g_stEnv.u64FakeMonoMs += 2000ull;
        ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                              "{\"jsonrpc\":\"2.0\",\"id\":8011,\"method\":\"tools/call\","
                              "\"params\":{\"name\":\"botflow_proj_create\","
                              "\"arguments\":{\"name\":\"W5ApprovedProj\",\"stage\":\"S1\"}}}",
                              DM_FALSE, &iStatus, acResp, sizeof(acResp)),
                  DM_OK);
        (void)dm_timer_stop(&stAW.stTimer);
        dm_close((dm_handle_st *)&stAW.stTimer, NULL);
        run_loop_ms(20u);
        ASSERT_EQ(iStatus, 200);
        ASSERT_TRUE(DM_TRUE == stAW.bWoke);
        ASSERT_TRUE(NULL != strstr(acResp, "\\\"approved\\\":true"));
        ASSERT_TRUE(NULL != strstr(acResp, "\\\"proj_id\\\":"));

        /* (C) botflow_chat_conv_dissolve: deny -> 仍活跃；allow_once -> 成功解散 */
        memset(&stAW, 0, sizeof(stAW));
        stAW.i64ProjID = g_stEnv.i64ProjID;
        stAW.i64MgrBotID = g_stEnv.i64MgrBotID;
        stAW.pcHumanAction = "deny";
        ASSERT_EQ(dm_timer_init(dm_default_loop(), &stAW.stTimer), 0);
        ASSERT_EQ(dm_timer_start(&stAW.stTimer, w5_on_admin_wake_timer, 20u, 20u), 0);
        (void)snprintf(acReq, sizeof(acReq),
                       "{\"jsonrpc\":\"2.0\",\"id\":8012,\"method\":\"tools/call\","
                       "\"params\":{\"name\":\"botflow_chat_conv_dissolve\","
                       "\"arguments\":{\"conv_id\":%lld,\"reason\":\"done\"}}}",
                       (long long)i64TempGrpID);
        ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                              sizeof(acResp)),
                  DM_OK);
        (void)dm_timer_stop(&stAW.stTimer);
        dm_close((dm_handle_st *)&stAW.stTimer, NULL);
        run_loop_ms(20u);
        ASSERT_EQ(iStatus, 200);
        ASSERT_TRUE(NULL != strstr(acResp, "\\\"approved\\\":false"));

        memset(&stAW, 0, sizeof(stAW));
        stAW.i64ProjID = g_stEnv.i64ProjID;
        stAW.i64MgrBotID = g_stEnv.i64MgrBotID;
        stAW.pcHumanAction = "allow_once";
        ASSERT_EQ(dm_timer_init(dm_default_loop(), &stAW.stTimer), 0);
        ASSERT_EQ(dm_timer_start(&stAW.stTimer, w5_on_admin_wake_timer, 20u, 20u), 0);
        ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                              sizeof(acResp)),
                  DM_OK);
        (void)dm_timer_stop(&stAW.stTimer);
        dm_close((dm_handle_st *)&stAW.stTimer, NULL);
        run_loop_ms(20u);
        ASSERT_EQ(iStatus, 200);
        ASSERT_TRUE(NULL != strstr(acResp, "\\\"approved\\\":true"));
        ASSERT_TRUE(NULL != strstr(acResp, "\\\"dissolved\\\":true"));

        /* (D) botflow_bot_delete: deny -> 仍存在；allow_once -> 成功删除 */
        memset(&stAW, 0, sizeof(stAW));
        stAW.i64ProjID = g_stEnv.i64ProjID;
        stAW.i64MgrBotID = g_stEnv.i64MgrBotID;
        stAW.pcHumanAction = "deny";
        ASSERT_EQ(dm_timer_init(dm_default_loop(), &stAW.stTimer), 0);
        ASSERT_EQ(dm_timer_start(&stAW.stTimer, w5_on_admin_wake_timer, 20u, 20u), 0);
        (void)snprintf(acReq, sizeof(acReq),
                       "{\"jsonrpc\":\"2.0\",\"id\":8013,\"method\":\"tools/call\","
                       "\"params\":{\"name\":\"botflow_bot_delete\","
                       "\"arguments\":{\"bot_id\":%lld,\"reason\":\"temp done\"}}}",
                       (long long)i64TempBotID);
        ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                              sizeof(acResp)),
                  DM_OK);
        (void)dm_timer_stop(&stAW.stTimer);
        dm_close((dm_handle_st *)&stAW.stTimer, NULL);
        run_loop_ms(20u);
        ASSERT_EQ(iStatus, 200);
        ASSERT_TRUE(NULL != strstr(acResp, "\\\"approved\\\":false"));

        memset(&stAW, 0, sizeof(stAW));
        stAW.i64ProjID = g_stEnv.i64ProjID;
        stAW.i64MgrBotID = g_stEnv.i64MgrBotID;
        stAW.pcHumanAction = "allow_once";
        ASSERT_EQ(dm_timer_init(dm_default_loop(), &stAW.stTimer), 0);
        ASSERT_EQ(dm_timer_start(&stAW.stTimer, w5_on_admin_wake_timer, 20u, 20u), 0);
        ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                              sizeof(acResp)),
                  DM_OK);
        (void)dm_timer_stop(&stAW.stTimer);
        dm_close((dm_handle_st *)&stAW.stTimer, NULL);
        run_loop_ms(20u);
        ASSERT_EQ(iStatus, 200);
        ASSERT_TRUE(NULL != strstr(acResp, "\\\"approved\\\":true"));
        ASSERT_TRUE(NULL != strstr(acResp, "\\\"deleted\\\":true"));
      }

      /* (E) BF-499 (TC-W5-499-L1-03): review_checklist -> wait_kind="review" + UTF-8 回执透传 */
      {
        bf402_mcp_wake_ctx_st stRevWake;
        memset(&stRevWake, 0, sizeof(stRevWake));
        stRevWake.i64ProjID = g_stEnv.i64ProjID;
        stRevWake.i64CheckBotID = g_stEnv.i64MgrBotID;
        stRevWake.pcExpectedKind = "review_checklist";
        stRevWake.pcAction = "allow_once";
        stRevWake.pcAnswerJson =
            "{\"kind\":\"review_checklist\",\"decision\":\"changes_requested\","
            "\"checked_ids\":[\"c1\",\"c3\"],\"unchecked_ids\":[\"c2\"],"
            "\"items\":[{\"id\":\"c2\",\"checked\":false,\"note\":\"需补充边界测试\"}]}";
        ASSERT_EQ(dm_timer_init(dm_default_loop(), &stRevWake.stTimer), 0);
        ASSERT_EQ(dm_timer_start(&stRevWake.stTimer, bf402_on_wake_timer, 20u, 20u), 0);
        g_stEnv.u64FakeMonoMs += 2000ull;
        ASSERT_EQ(
            http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                        "{\"jsonrpc\":\"2.0\",\"id\":8020,\"method\":\"tools/call\",\"params\":{"
                        "\"name\":\"botflow_request_user_interaction\",\"arguments\":{"
                        "\"kind\":\"review_checklist\",\"display_mode\":\"inline_card\","
                        "\"title\":\"W5 封版评审清单\","
                        "\"payload_json\":\"{\\\"items\\\":[{\\\"id\\\":\\\"c1\\\",\\\"title\\\":"
                        "\\\"编译\\\"}]}\","
                        "\"await_reply\":true}}}",
                        DM_FALSE, &iStatus, acResp, sizeof(acResp)),
            DM_OK);
        (void)dm_timer_stop(&stRevWake.stTimer);
        dm_close((dm_handle_st *)&stRevWake.stTimer, NULL);
        run_loop_ms(20u);
        ASSERT_EQ(iStatus, 200);
        ASSERT_TRUE(DM_TRUE == stRevWake.bWoke);
        ASSERT_EQ(stRevWake.stSeenPres.eState, BF_BOT_ST_WAITING_USER);
        ASSERT_STR_EQ(stRevWake.stSeenPres.acWaitKind, "review");
        ASSERT_TRUE(NULL != strstr(acResp, "changes_requested"));
        ASSERT_TRUE(NULL != strstr(acResp, "需补充边界测试"));
        (void)gate_todo_cancel(stRevWake.acSeenTodoID, "test_done");
      }

      /* (F) P1-W5-1 回归：>=2KiB 中文多分组 review_checklist 单份 payload + >=2KiB 带批注回执闭环
       */
      {
        p1_w5_large_wake_ctx_st stBigW;
        char *pcBigPayload = (char *)dm_calloc_tag(8192u, 1u, DM_MEM_TAG_SCENARIO);
        char *pcBigAns = (char *)dm_calloc_tag(8192u, 1u, DM_MEM_TAG_SCENARIO);
        char *pcBigReq = (char *)dm_calloc_tag(24576u, 1u, DM_MEM_TAG_SCENARIO);
        size_t uP = 0u;
        size_t uA = 0u;
        size_t uR = 0u;
        size_t uI = 0u;
        uint32 u32G = 0u;

        ASSERT_TRUE((NULL != pcBigPayload) && (NULL != pcBigAns) && (NULL != pcBigReq));
        uP = (size_t)snprintf(pcBigPayload, 8192u,
                              "{\"summary\":\"W5 真实中文分组评审清单\",\"sections\":[");
        for (u32G = 0u; u32G < 6u; u32G++)
        {
          uP += (size_t)snprintf(
              pcBigPayload + uP, 8192u - uP,
              "%s{\"title\":\"分组%u：核心链路与安全红线核验\",\"items\":["
              "{\"id\":\"g%u_a\",\"title\":\"核验 0 双份序列化与 16KiB 扩容\",\"detail\":\"确保 "
              "MCP 下发中文评审清单仅写入单一 payload 对象而不重复写入 payload_json\"},"
              "{\"id\":\"g%u_b\",\"title\":\"核验回执批注完整回传\",\"detail\":"
              "\"确保人工勾选与多段中文批注经 sec.todo.answer 完整无损透传回 MCP 调用方\"}]}",
              (u32G > 0u) ? "," : "", (unsigned)(u32G + 1u), (unsigned)(u32G + 1u),
              (unsigned)(u32G + 1u));
        }
        uP += (size_t)snprintf(pcBigPayload + uP, 8192u - uP,
                               "],\"tail_marker\":\"MCP_REVIEW_TAIL_2K_OK\"}");
        ASSERT_TRUE(uP >= 2200u);

        uA = (size_t)snprintf(pcBigAns, 8192u,
                              "{\"kind\":\"review_checklist\",\"decision\":\"changes_requested\","
                              "\"items\":[");
        for (u32G = 0u; u32G < 16u; u32G++)
        {
          uA += (size_t)snprintf(pcBigAns + uA, 8192u - uA,
                                 "%s{\"id\":\"g%u_a\",\"checked\":false,\"note\":\"第%"
                                 "u条人工批注：请核对中文多分组载荷在 512 字节以上边界下 JSON "
                                 "语法与回执透传完全一致\"}",
                                 (u32G > 0u) ? "," : "", (unsigned)(u32G + 1u),
                                 (unsigned)(u32G + 1u));
        }
        uA += (size_t)snprintf(pcBigAns + uA, 8192u - uA,
                               "],\"summary_note\":\"收尾批注验收通过_MCP_2K\"}");
        ASSERT_TRUE(uA >= 2200u);

        /* 转义 pcBigPayload 为 JSON 字符串写入 arguments.payload_json */
        uR = (size_t)snprintf(
            pcBigReq, 24576u,
            "{\"jsonrpc\":\"2.0\",\"id\":8021,\"method\":\"tools/call\",\"params\":{"
            "\"name\":\"botflow_request_user_interaction\",\"arguments\":{"
            "\"kind\":\"review_checklist\",\"display_mode\":\"inline_card\","
            "\"title\":\"P1-W5-1 大载荷中文评审\",\"await_reply\":true,\"payload_json\":\"");
        for (uI = 0u; (uI < uP) && ((uR + 4u) < 24576u); uI++)
        {
          char cCh = pcBigPayload[uI];
          if (('"' == cCh) || ('\\' == cCh))
          {
            pcBigReq[uR++] = '\\';
          }
          pcBigReq[uR++] = cCh;
        }
        (void)snprintf(pcBigReq + uR, 24576u - uR, "\"}}}");

        memset(&stBigW, 0, sizeof(stBigW));
        stBigW.i64ProjID = g_stEnv.i64ProjID;
        stBigW.pcAnswerJson = pcBigAns;
        ASSERT_EQ(dm_timer_init(dm_default_loop(), &stBigW.stTimer), 0);
        ASSERT_EQ(dm_timer_start(&stBigW.stTimer, p1_w5_on_large_review_wake_timer, 20u, 20u), 0);
        g_stEnv.u64FakeMonoMs += 2000ull;
        ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, pcBigReq, DM_FALSE, &iStatus,
                              acResp, sizeof(acResp)),
                  DM_OK);
        (void)dm_timer_stop(&stBigW.stTimer);
        dm_close((dm_handle_st *)&stBigW.stTimer, NULL);
        run_loop_ms(30u);

        ASSERT_EQ(iStatus, 200);
        ASSERT_TRUE(DM_TRUE == stBigW.bWoke);
        ASSERT_EQ(stBigW.iCasRc, DM_OK);
        ASSERT_TRUE(stBigW.uDetailLen >= 2200u);
        ASSERT_TRUE(DM_TRUE == stBigW.bValidDetailJson);
        ASSERT_TRUE(DM_TRUE == stBigW.bHasPayloadObj);
        ASSERT_TRUE(DM_TRUE == stBigW.bNoDupPayloadJson);
        ASSERT_TRUE(DM_TRUE == stBigW.bSawTailMarker);
        ASSERT_TRUE(NULL != strstr(acResp, "changes_requested"));
        ASSERT_TRUE(NULL != strstr(acResp, "收尾批注验收通过_MCP_2K"));
        ASSERT_TRUE(strlen(acResp) >= 4500u);

        dm_free_tag(pcBigPayload);
        dm_free_tag(pcBigAns);
        dm_free_tag(pcBigReq);
      }
    }
  }

  /* 11z. BF-603: 验证 local_rpc pfOnConnClose 透传触发 bf_api_mcp_on_conn_close 回收 SSE 槽位 */
  {
    bf_api_local_rpc_opt_st stRpcOpt;
    memset(&stRpcOpt, 0, sizeof(stRpcOpt));
    stRpcOpt.pfOnConnClose = bf603_on_conn_close_spy;
    g_u32Bf603CloseCbCount = 0u;
    g_u64Bf603LastClosedConn = DM_CONN_ID_INVALID;
    ASSERT_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
    g_stEnv.u64FakeMonoMs += 2000ull;
    ASSERT_EQ(http_do_req(u16Port, "GET", "/mcp", acTokMgr, NULL, DM_TRUE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "event: endpoint"));
    run_loop_ms(60u);
    ASSERT_TRUE(g_u32Bf603CloseCbCount >= 1u);
    ASSERT_TRUE(DM_CONN_ID_INVALID != g_u64Bf603LastClosedConn);
    ASSERT_EQ(bf_api_mcp_sse_active_count(), 0u);
    bf_api_local_rpc_fini();
    dm_link_conn_cb_set(NULL, NULL);
  }

  /* 11aa. ANOM-1: 从节点调用 MCP switch_exec_device / set_managed_devices 转发主控（6427/6429） */
  {
    bf_svc_sync_opt_st stSyncOpt;
    bf_svc_sync_transport_hooks_st stTrHooks;
    anom1_fwd_wire_st stWire;
    char acReq[512];

    memset(&stSyncOpt, 0, sizeof(stSyncOpt));
    memset(&stTrHooks, 0, sizeof(stTrHooks));
    memset(&stWire, 0, sizeof(stWire));
    stSyncOpt.pcLocalDeviceID = "dev_mac";
    ASSERT_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);
    ASSERT_EQ(bf_svc_sync_transport_start(0u, &stTrHooks), DM_OK);
    ASSERT_EQ(bf_cluster_sync_remote_epoch(9u, "dev_primary_mcp"), DM_OK);

    /* 主控未连线时返 DEVICE_OFFLINE（绝非 STALE_EPOCH） */
    g_stEnv.u64FakeMonoMs += 2000ull;
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":6181,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_switch_exec_device\","
                   "\"arguments\":{\"bot_id\":%lld,\"target_device_id\":\"dev_win11\","
                   "\"mode\":\"reject\"}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(parse_err_code(acResp), BF_CLUSTER_E_DEVICE_OFFLINE);

    /* 主控已认证在线时，经 Channel 2 (6427/6429) 携带 bot_uid 转发主控并成功返回 */
    ASSERT_EQ(sync_peer_register("dev_primary_mcp", NULL, DM_TRUE, anom1_primary_peer_tx, &stWire),
              DM_OK);
    sync_peer_set_authed("dev_primary_mcp", DM_TRUE);

    g_stEnv.u64FakeMonoMs += 2000ull;
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_EQ(stWire.u32SwitchCalls, 1u);
    ASSERT_TRUE(NULL != strstr(stWire.acLastBody, "\"bot_uid\":"));
    ASSERT_TRUE(NULL != strstr(acResp, "\"exec_device_id\":\"dev_win11\""));
    ASSERT_TRUE(NULL != strstr(acResp, "\"bind_epoch\":9"));

    g_stEnv.u64FakeMonoMs += 2000ull;
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":6182,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld,\"items\":[{\"target_device_id\":\"dev_office\","
                   "\"enabled\":true,\"scope_mask\":7}]}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_EQ(stWire.u32ManagedCalls, 1u);
    ASSERT_TRUE(NULL != strstr(stWire.acLastBody, "\"bot_uid\":"));
    ASSERT_TRUE(NULL != strstr(acResp, "\"managed_count\":2"));

    /* #41502-A: follower forwards device_ids[] & blocks cross-project target BEFORE forwarding */
    g_stEnv.u64FakeMonoMs += 2000ull;
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":61821,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld,\"device_ids\":[\"dev_office\"]}}}",
                   (long long)g_stEnv.i64OtherProjMgrBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 403);
    ASSERT_EQ(parse_err_code(acResp), DM_PERM);
    ASSERT_EQ(stWire.u32ManagedCalls, 1u);

    g_stEnv.u64FakeMonoMs += 2000ull;
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":61822,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld,\"device_ids\":[\"dev_office\"]}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_EQ(stWire.u32ManagedCalls, 2u);
    ASSERT_TRUE(NULL != strstr(stWire.acLastBody, "\"bot_uid\":"));
    ASSERT_TRUE(NULL != strstr(stWire.acLastBody, "dev_office"));

    bf_svc_sync_transport_stop();

    /* QA-BF680-P1-2: sync transport stopped on Follower -> HTTP 200 + DEVICE_OFFLINE (-209007) */
    g_stEnv.u64FakeMonoMs += 2000ull;
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":6183,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_switch_exec_device\","
                   "\"arguments\":{\"bot_id\":%lld,\"target_device_id\":\"dev_win11\","
                   "\"mode\":\"reject\"}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_EQ(parse_err_code(acResp), BF_CLUSTER_E_DEVICE_OFFLINE);
    ASSERT_TRUE(NULL != strstr(acResp, "primary device offline"));

    g_stEnv.u64FakeMonoMs += 2000ull;
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":6184,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_bot_set_managed_devices\","
                   "\"arguments\":{\"bot_id\":%lld,\"items\":[{\"target_device_id\":\"dev_office\","
                   "\"enabled\":true,\"scope_mask\":7}]}}}",
                   (long long)g_stEnv.i64WorkerBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_EQ(parse_err_code(acResp), BF_CLUSTER_E_DEVICE_OFFLINE);
    ASSERT_TRUE(NULL != strstr(acResp, "primary device offline"));

    bf_svc_sync_fini();
  }

  /* 11y. BF-647 TC-647-01..03: botflow_chat_send schema + unified Director/Worker wake policy */
  {
    char acReq[1024];
    int64 i64DmConv = 0;
    dm_json_doc_t *pstDoc = NULL;
    int iErr = DM_OK;

    g_stEnv.u64FakeMonoMs += 60000ull;
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr,
                          "{\"jsonrpc\":\"2.0\",\"id\":64701,\"method\":\"tools/list\"}", DM_FALSE,
                          &iStatus, acResp, sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    {
      const char *pcSendTool = strstr(acResp, "\"name\":\"botflow_chat_send\"");
      ASSERT_TRUE(NULL != pcSendTool);
      ASSERT_TRUE(NULL != strstr(pcSendTool, "\"wake\""));
      ASSERT_TRUE(NULL != strstr(pcSendTool, "\"trigger_wake\""));
      ASSERT_TRUE(NULL != strstr(pcSendTool, "\"target_bot_id\""));
      ASSERT_TRUE(NULL != strstr(pcSendTool, "\"conv_id\""));
    }

    /* BF-649: 结清 11i(4914/49141) 遗留活跃轮与未消费待醒行，保证 11y 独立测 BF-647 默认唤醒 */
    bf649_settle_bot_for_next_test(g_stEnv.i64NormalBotID);
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":64702,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_chat_send\","
                   "\"arguments\":{\"target_bot_id\":%lld,\"text\":\"dir default wake\"}}}",
                   (long long)g_stEnv.i64NormalBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"woken_count\":1"));
    pstDoc = dm_json_read(acResp, strlen(acResp), 0u, &iErr);
    ASSERT_TRUE(NULL != pstDoc);
    i64DmConv = dm_json_int(dm_json_doc_root(pstDoc), "/result/data/conv_id", 0);
    ASSERT_TRUE(i64DmConv > 0);
    dm_json_doc_free(pstDoc);

    {
      bf_chat_msg_send_in_st stRstIn;
      l2a_mcp_handoff_wait_st stRstW;
      memset(&stRstIn, 0, sizeof(stRstIn));
      memset(&stRstW, 0, sizeof(stRstW));
      stRstIn.i64ConvID = g_stEnv.i64MgrDmConvID;
      stRstIn.pcSenderType = "human";
      stRstIn.pcBodyText = "human reset for BF-647";
      ASSERT_EQ(bf_chat_msg_send(&stRstIn, l2a_on_msg_send, &stRstW), DM_OK);
      while (DM_FALSE == stRstW.bDone)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      }
      ASSERT_EQ(stRstW.iRc, DM_OK);
    }

    bf649_settle_bot_for_next_test(g_stEnv.i64MgrBotID);
    bf649_settle_bot_for_next_test(g_stEnv.i64NormalBotID);
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":64703,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_chat_send\","
                   "\"arguments\":{\"conv_id\":%lld,\"text\":\"dir conv_id default wake\"}}}",
                   (long long)i64DmConv);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"woken_count\":1"));

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":64704,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_chat_send\","
                   "\"arguments\":{\"conv_id\":%lld,\"text\":\"dir silent\",\"wake\":false}}}",
                   (long long)i64DmConv);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokMgr, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"woken_count\":0"));

    g_stEnv.u64FakeMonoMs += 2000ull;
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":64705,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_chat_send\","
                   "\"arguments\":{\"target_bot_id\":%lld,\"text\":\"worker default no-wake\"}}}",
                   (long long)g_stEnv.i64MgrBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"woken_count\":0"));
    ASSERT_TRUE(NULL != strstr(acResp, "\"wake_warning\":\"target_not_woken_pass_wake_true\""));

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":64706,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_chat_send\","
                   "\"arguments\":{\"target_bot_id\":%lld,\"text\":\"worker explicit wake\","
                   "\"wake\":true}}}",
                   (long long)g_stEnv.i64MgrBotID);
    ASSERT_EQ(http_do_req(u16Port, "POST", "/mcp", acTokNormal, acReq, DM_FALSE, &iStatus, acResp,
                          sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"woken_count\":1"));
    ASSERT_TRUE(NULL == strstr(acResp, "\"wake_warning\""));
  }

  /* 11z. BF-644-MCP-01: 64 concurrent GET /mcp SSE connections succeed (HTTP 200, 0 x 503) */
  {
    sse_conc_cli_st *pastSse =
        (sse_conc_cli_st *)dm_calloc_tag(64u, sizeof(*pastSse), BF_MEM_TAG_HTTP);
    struct sockaddr_in stAddr;
    char acSseReq[512];
    int iReqLen = 0;
    uint32 u32S = 0u;
    uint32 u32Ok = 0u;
    uint32 u32Closed = 0u;
    int64 i64Deadline = 0;

    ASSERT_TRUE(NULL != pastSse);
    iReqLen = snprintf(acSseReq, sizeof(acSseReq),
                       "GET /mcp HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                       "Authorization: Bearer %s\r\nAccept: text/event-stream\r\n\r\n",
                       (unsigned)u16Port, acTokMgr);
    ASSERT_TRUE(iReqLen > 0);
    (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
    for (u32S = 0u; u32S < 64u; u32S++)
    {
      if (0u == (u32S % 4u))
      {
        if (u32S > 0u)
        {
          uint32 u32W = 0u;
          int64 i64WaveDl = bf_now_utc_ms() + 1500LL;
          while (bf_now_utc_ms() < i64WaveDl)
          {
            u32W = 0u;
            for (uint32 u32K = 0u; u32K < u32S; u32K++)
            {
              if (DM_TRUE == pastSse[u32K].bGotHdr)
              {
                u32W++;
              }
            }
            if (u32W == u32S)
            {
              break;
            }
            (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
          }
        }
        g_stEnv.u64FakeMonoMs += 2000ull;
      }
      pastSse[u32S].pcReq = acSseReq;
      pastSse[u32S].uReqLen = (size_t)iReqLen;
      ASSERT_EQ(dm_tcp_init(dm_default_loop(), &pastSse[u32S].stTcp), DM_OK);
      ASSERT_EQ(dm_tcp_connect(&pastSse[u32S].stConn, &pastSse[u32S].stTcp,
                               (const struct sockaddr *)&stAddr, sse_conc_on_connect),
                DM_OK);
    }
    i64Deadline = bf_now_utc_ms() + 3000LL;
    g_stEnv.u64FakeMonoMs += 60000ull;
    while (bf_now_utc_ms() < i64Deadline)
    {
      u32Ok = 0u;
      for (u32S = 0u; u32S < 64u; u32S++)
      {
        if (DM_TRUE == pastSse[u32S].bGotHdr)
        {
          u32Ok++;
        }
      }
      if (64u == u32Ok)
      {
        break;
      }
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    ASSERT_EQ(u32Ok, 64u);
    for (u32S = 0u; u32S < 64u; u32S++)
    {
      ASSERT_EQ(pastSse[u32S].iHttpStatus, 200);
    }
    ASSERT_EQ(bf_api_mcp_sse_active_count(), 64u);
    for (u32S = 0u; u32S < 64u; u32S++)
    {
      pastSse[u32S].bClosing = DM_TRUE;
      dm_close((dm_handle_st *)&pastSse[u32S].stTcp, sse_conc_on_close);
    }
    i64Deadline = bf_now_utc_ms() + 3000LL;
    g_stEnv.u64FakeMonoMs += 60000ull;
    while (bf_now_utc_ms() < i64Deadline)
    {
      u32Closed = 0u;
      for (u32S = 0u; u32S < 64u; u32S++)
      {
        if (DM_TRUE == pastSse[u32S].bClosed)
        {
          u32Closed++;
        }
      }
      if ((64u == u32Closed) && (0u == bf_api_mcp_sse_active_count()))
      {
        break;
      }
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    ASSERT_EQ(u32Closed, 64u);
    ASSERT_EQ(bf_api_mcp_sse_active_count(), 0u);
    dm_free_tag(pastSse);
  }

  /* 11aa. BF-670: 0 active sse_wait waiters keeps timer disarmed across keepalive cfg update */
  {
    extern bool_t bf_mcp__sse_wait_timer_armed(void);
    extern void bf_mcp__sse_wait_set_keepalive_ms(dm_in uint32 u32Ms);
    ASSERT_EQ(bf_mcp__sse_wait_timer_armed(), DM_FALSE);
    bf_mcp__sse_wait_set_keepalive_ms(5000u);
    ASSERT_EQ(bf_mcp__sse_wait_timer_armed(), DM_FALSE);
  }

  /* 12. 完整关闭并核验 0 内存泄漏 */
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
  printf("[PASS] test_api_mcp_server (0 bytes leaked)\n");
  return 0;
}
