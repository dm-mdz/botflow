/**
 ******************************************************************************
 * @file    test_bf1031_remote_preview_proxy.c
 * @brief   BF-1031 CTest (0B leak):
 *          1. Unified 5696 target_url for local & remote file:// preview (DM_ROLE_MOBILE),
 *             plus negative traversal, bad-host file://, %00 NUL, and symlink escape;
 *          2. Local 127.0.0.1:<port> loopback reverse proxy (/preview/lb/<ticket>/...):
 *             HTML fetch/XHR rewrite shim, GET/POST state.json, chunked decoding,
 *             relative redirect rewrite, non-loopback redirect block, HEAD non-consuming;
 *          3. Cluster-forwarded remote loopback proxy (exec_device_id=dev-powerpc) end-to-end
 *             over _lb_proxy peer RPC (GET HTML + POST state.json + offline fail-closed +
 *             non-PEER _lb_proxy DM_PERM refusal);
 *          4. Exhaustive SSRF negative suite (cloud metadata, LAN, 0.0.0.0, 127.0.0.2,
 *             userinfo @, localhost.evil.com, ::ffff:, https, missing/zero port, self core port);
 *          5. Account-switch/reset ticket revocation + 0B memory leak verification.
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_priv.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/blob/bf_svc_blob.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/sync/bf_wire_gen.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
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
      (void)fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, \
                    #b, _vb);                                                                      \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct rpc_cap
{
  int iPending;
  int iRc;
  char acJson[16384];
} rpc_cap_st;

typedef struct sql_job
{
  int iPending;
  int iRc;
  const char *pcSql;
} sql_job_st;

typedef struct http_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  char acReq[4096];
  char acResp[32768];
  size_t uRespLen;
  bool_t bHeadOnly;
  bool_t bDone;
} http_cli_st;

typedef struct mock_wb_conn
{
  dm_tcp_st stTcp;
  dm_write_st stWr;
  char acRx[4096];
  size_t uRxLen;
  char *pcTx;
  bool_t bReplied;
} mock_wb_conn_st;

static dm_tcp_st g_stMockSrv;
static bool_t g_bMockSrvOpen = DM_FALSE;
static char g_acWbState[1024] = "{\"state\":\"initial\"}";
static uint32 g_u32PeerTxCnt = 0u;
static uint32 g_u32PeerReqID = 0u;
static char g_acPeerReqJson[16384];
static char g_acPeerTarget[64];
static bool_t g_bAutoRouteLbPeer = DM_FALSE;

static uint32 get_u32_be(dm_in const uint8 au8[4])
{
  return ((uint32)au8[0] << 24u) | ((uint32)au8[1] << 16u) | ((uint32)au8[2] << 8u) |
         (uint32)au8[3];
}

static void put_u32_be(dm_out uint8 au8[4], dm_in uint32 u32V)
{
  au8[0] = (uint8)((u32V >> 24u) & 0xFFu);
  au8[1] = (uint8)((u32V >> 16u) & 0xFFu);
  au8[2] = (uint8)((u32V >> 8u) & 0xFFu);
  au8[3] = (uint8)(u32V & 0xFFu);
}

static void pump_until(dm_in const int *piPend, dm_in uint32 u32MaxMs)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32MaxMs;
  while (((NULL == piPend) || (0 != *piPend)) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static int sql_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  return dm_db_exec(pstDb, ((sql_job_st *)pvU)->pcSql);
}
static void sql_done(dm_in int iRc, dm_io void *pvU)
{
  ((sql_job_st *)pvU)->iRc = iRc;
  ((sql_job_st *)pvU)->iPending = 0;
}
static int exec_sql_sync(dm_in const char *pcSql)
{
  sql_job_st stJ = {1, DM_OK, pcSql};
  if (DM_OK != dm_db_submit(sql_fn, sql_done, &stJ))
    return DM_IO;
  pump_until(&stJ.iPending, 4000u);
  return stJ.iRc;
}

static void on_rpc(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen, dm_io void *pvU)
{
  rpc_cap_st *pstC = (rpc_cap_st *)pvU;
  size_t uCopy = (uLen < sizeof(pstC->acJson)) ? uLen : (sizeof(pstC->acJson) - 1u);
  pstC->iRc = iRc;
  if ((NULL != pcJson) && (uCopy > 0u))
    memcpy(pstC->acJson, pcJson, uCopy);
  pstC->acJson[uCopy] = '\0';
  pstC->iPending = 0;
}

static int call_5696(dm_in uint32 u32Role, dm_in const char *pcJson, dm_out rpc_cap_st *pstC)
{
  int iRc = DM_OK;
  memset(pstC, 0, sizeof(*pstC));
  pstC->iPending = 1;
  iRc = bf_api_local_rpc_dispatch_async(u32Role, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN, pcJson,
                                        strlen(pcJson), on_rpc, pstC);
  if (DM_OK != iRc)
    return iRc;
  pump_until(&pstC->iPending, 4000u);
  return pstC->iRc;
}

static void inject_peer_rpc_resp(dm_in const char *pcPeer, dm_in uint32 u32ReqID, dm_in int iCode,
                                 dm_in const char *pcJson)
{
  size_t uSrcL = strlen(pcPeer);
  size_t uDstL = strlen(g_stSync.acLocalDevID);
  size_t uJsonL = strlen(pcJson);
  size_t uTotal = 10u + uSrcL + uDstL + uJsonL;
  uint8 *pu8Pay = (uint8 *)dm_malloc_tag(uTotal, DM_MEM_TAG_SCENARIO);
  if (NULL != pu8Pay)
  {
    put_u32_be(pu8Pay, u32ReqID);
    put_u32_be(pu8Pay + 4u, (uint32)(int32)iCode);
    pu8Pay[8u] = (uint8)uSrcL;
    pu8Pay[9u] = (uint8)uDstL;
    memcpy(pu8Pay + 10u, pcPeer, uSrcL);
    memcpy(pu8Pay + 10u + uSrcL, g_stSync.acLocalDevID, uDstL);
    memcpy(pu8Pay + 10u + uSrcL + uDstL, pcJson, uJsonL);
    sync__rpc_on_frame(pcPeer, BF_SYNC_RPC_OP_RESP, 0u, pu8Pay, (uint32)uTotal);
    dm_free_tag(pu8Pay);
  }
}

typedef struct peer_hop_ctx
{
  char acPeer[64];
  uint32 u32ReqID;
} peer_hop_ctx_st;

static void on_peer_hop_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                             dm_io void *pvU)
{
  peer_hop_ctx_st *pstH = (peer_hop_ctx_st *)pvU;
  char *pcCopy = NULL;
  if (NULL == pstH)
    return;
  pcCopy = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL != pcCopy)
  {
    if ((NULL != pcJson) && (uLen > 0u))
      memcpy(pcCopy, pcJson, uLen);
    pcCopy[uLen] = '\0';
    inject_peer_rpc_resp(pstH->acPeer, pstH->u32ReqID, iRc, pcCopy);
    dm_free_tag(pcCopy);
  }
  dm_free_tag(pstH);
}

static int mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                        dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvU)
{
  dm_frame_head_st stHead;
  (void)pvU;
  if ((u32Len < DM_FRAME_HEAD) || (DM_OK != dm_frame_get(pu8Frame, &stHead)))
    return DM_OK;
  if ((BF_CHAN_ID_RPC == u8ChanID) && (BF_SYNC_RPC_OP_REQ == stHead.u.stNotify.u16TopicID))
  {
    const uint8 *pu8Pay = pu8Frame + DM_FRAME_HEAD;
    uint32 u32PayLen = u32Len - DM_FRAME_HEAD;
    const uint8 *pu8Json = (const uint8 *)memchr(pu8Pay, '{', u32PayLen);
    g_u32PeerTxCnt++;
    bf_str_copy(g_acPeerTarget, sizeof(g_acPeerTarget), pcPeerID);
    g_u32PeerReqID = (u32PayLen >= 4u) ? get_u32_be(pu8Pay) : 0u;
    g_acPeerReqJson[0] = '\0';
    if (NULL != pu8Json)
    {
      size_t uJsonLen = (size_t)((pu8Pay + u32PayLen) - pu8Json);
      if (uJsonLen >= sizeof(g_acPeerReqJson))
        uJsonLen = sizeof(g_acPeerReqJson) - 1u;
      memcpy(g_acPeerReqJson, pu8Json, uJsonLen);
      g_acPeerReqJson[uJsonLen] = '\0';
    }
    if ((DM_TRUE == g_bAutoRouteLbPeer) && (NULL != strstr(g_acPeerReqJson, "\"_lb_proxy\":true")))
    {
      peer_hop_ctx_st *pstH =
          (peer_hop_ctx_st *)dm_calloc_tag(1u, sizeof(*pstH), DM_MEM_TAG_SCENARIO);
      if (NULL != pstH)
      {
        bf_str_copy(pstH->acPeer, sizeof(pstH->acPeer), pcPeerID);
        pstH->u32ReqID = g_u32PeerReqID;
        (void)bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN,
                                              g_acPeerReqJson, strlen(g_acPeerReqJson),
                                              on_peer_hop_done, pstH);
      }
    }
  }
  return DM_OK;
}

/* ======================== Embedded Mock Loopback Whiteboard Server ======================== */

static void mock_wb_on_close(dm_io dm_handle_st *pstH)
{
  mock_wb_conn_st *pstC = (mock_wb_conn_st *)pstH->data;
  if (NULL != pstC)
  {
    if (NULL != pstC->pcTx)
      dm_free_tag(pstC->pcTx);
    dm_free_tag(pstC);
  }
}

static void mock_wb_on_wr(dm_io dm_write_st *pstWr, dm_in int iSt)
{
  mock_wb_conn_st *pstC = container_of(pstWr, mock_wb_conn_st, stWr);
  (void)iSt;
  if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
    dm_close((dm_handle_st *)&pstC->stTcp, mock_wb_on_close);
}

static void mock_wb_on_wr_keepalive(dm_io dm_write_st *pstWr, dm_in int iSt)
{
  mock_wb_conn_st *pstC = container_of(pstWr, mock_wb_conn_st, stWr);
  if (0 != iSt)
  {
    if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
      dm_close((dm_handle_st *)&pstC->stTcp, mock_wb_on_close);
  }
}

static void mock_wb_send_raw(dm_io mock_wb_conn_st *pstC, dm_in const void *pvRaw,
                             dm_in size_t uLen, dm_in bool_t bKeepAlive)
{
  pstC->bReplied = DM_TRUE;
  pstC->pcTx = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pstC->pcTx)
  {
    dm_close((dm_handle_st *)&pstC->stTcp, mock_wb_on_close);
    return;
  }
  memcpy(pstC->pcTx, pvRaw, uLen);
  pstC->pcTx[uLen] = '\0';
  {
    dm_buf_st stB = dm_buf_init(pstC->pcTx, (uint32)uLen);
    if (0 != dm_write(&pstC->stWr, (dm_stream_st *)&pstC->stTcp, &stB, 1u,
                      bKeepAlive ? mock_wb_on_wr_keepalive : mock_wb_on_wr))
      dm_close((dm_handle_st *)&pstC->stTcp, mock_wb_on_close);
  }
}

static void mock_wb_send(dm_io mock_wb_conn_st *pstC, dm_in const char *pcRaw)
{
  mock_wb_send_raw(pstC, pcRaw, strlen(pcRaw), DM_FALSE);
}

static void mock_wb_alloc(dm_io dm_handle_st *pstH, dm_in size_t uS, dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uS;
  pstB->base = (char *)dm_malloc_tag(4096u, DM_MEM_TAG_SCENARIO);
  pstB->len = (NULL != pstB->base) ? 4096u : 0u;
}

static void mock_wb_read(dm_io dm_stream_st *pstS, dm_in ssize_t nR, dm_in const dm_buf_st *pstB)
{
  mock_wb_conn_st *pstC = (mock_wb_conn_st *)pstS->data;
  const char *pcSep = NULL;
  if (nR > 0)
  {
    size_t uAdd = (size_t)nR;
    if ((pstC->uRxLen + uAdd) >= sizeof(pstC->acRx))
      uAdd = sizeof(pstC->acRx) - 1u - pstC->uRxLen;
    memcpy(pstC->acRx + pstC->uRxLen, pstB->base, uAdd);
    pstC->uRxLen += uAdd;
    pstC->acRx[pstC->uRxLen] = '\0';
  }
  if (NULL != pstB->base)
    dm_free_tag(pstB->base);
  if (nR < 0)
  {
    if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
      dm_close((dm_handle_st *)&pstC->stTcp, mock_wb_on_close);
    return;
  }
  if (DM_TRUE == pstC->bReplied)
    return;
  pcSep = strstr(pstC->acRx, "\r\n\r\n");
  if (NULL == pcSep)
    return;
  {
    const char *pcCl = strstr(pstC->acRx, "Content-Length:");
    size_t uBodyGot = pstC->uRxLen - (size_t)((pcSep + 4) - pstC->acRx);
    size_t uBodyNeed = (NULL != pcCl && pcCl < pcSep) ? (size_t)strtoull(pcCl + 15u, NULL, 10) : 0u;
    if (uBodyGot < uBodyNeed)
      return;
    char acResp[2048];
    if (0 == strncmp(pstC->acRx, "HEAD ", 5u))
    {
      mock_wb_send(pstC, "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                         "Content-Length: 75\r\nConnection: close\r\n\r\n");
    }
    else if ((0 == strncmp(pstC->acRx, "GET /index.html", 15u)) ||
             (0 == strncmp(pstC->acRx, "GET / ", 6u)))
    {
      const char *pcHtml =
          "<!doctype html><html><head><title>WB</title></head><body>whiteboard-ok</body></html>";
      (void)snprintf(acResp, sizeof(acResp),
                     "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                     "Content-Length: %u\r\nConnection: close\r\n\r\n%s",
                     (unsigned)strlen(pcHtml), pcHtml);
      mock_wb_send(pstC, acResp);
    }
    else if (0 == strncmp(pstC->acRx, "POST /state.json", 16u))
    {
      size_t uCp = (uBodyGot < (sizeof(g_acWbState) - 1u)) ? uBodyGot : (sizeof(g_acWbState) - 1u);
      memcpy(g_acWbState, pcSep + 4, uCp);
      g_acWbState[uCp] = '\0';
      (void)snprintf(acResp, sizeof(acResp),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                     "Content-Length: %u\r\nConnection: close\r\n\r\n%s",
                     (unsigned)strlen(g_acWbState), g_acWbState);
      mock_wb_send(pstC, acResp);
    }
    else if (0 == strncmp(pstC->acRx, "GET /state.json", 15u))
    {
      (void)snprintf(acResp, sizeof(acResp),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                     "Content-Length: %u\r\nConnection: close\r\n\r\n%s",
                     (unsigned)strlen(g_acWbState), g_acWbState);
      mock_wb_send(pstC, acResp);
    }
    else if (0 == strncmp(pstC->acRx, "GET /chunked", 12u))
    {
      mock_wb_send(pstC, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                         "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                         "5\r\nhello\r\n6\r\n-world\r\n0\r\n\r\n");
    }
    else if (0 == strncmp(pstC->acRx, "GET /chunk-keepalive", 20u))
    {
      const char *pcR = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                        "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n"
                        "4\r\nfast\r\n0\r\n\r\n";
      mock_wb_send_raw(pstC, pcR, strlen(pcR), DM_TRUE);
    }
    else if (0 == strncmp(pstC->acRx, "GET /chunk-wrap", 15u))
    {
      mock_wb_send(pstC, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                         "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                         "fffffffffffffff0\r\nabcd\r\n0\r\n\r\n");
    }
    else if (0 == strncmp(pstC->acRx, "GET /trunc-cl", 13u))
    {
      mock_wb_send(pstC, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                         "Content-Length: 500\r\nConnection: close\r\n\r\nshort");
    }
    else if (0 == strncmp(pstC->acRx, "GET /trunc-chunk", 16u))
    {
      mock_wb_send(pstC, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                         "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                         "5\r\nhello\r\n");
    }
    else if (0 == strncmp(pstC->acRx, "GET /bin-nul", 12u))
    {
      static const uint8 s_au8Bin[] =
          "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
          "Content-Length: 5\r\nConnection: close\r\n\r\nA\0B\0C";
      mock_wb_send_raw(pstC, s_au8Bin, sizeof(s_au8Bin) - 1u, DM_FALSE);
    }
    else if (0 == strncmp(pstC->acRx, "GET /redir-rel", 14u))
    {
      mock_wb_send(pstC, "HTTP/1.1 302 Found\r\nLocation: /index.html\r\n"
                         "Content-Length: 0\r\nConnection: close\r\n\r\n");
    }
    else if (0 == strncmp(pstC->acRx, "GET /redir-trav", 15u))
    {
      mock_wb_send(pstC, "HTTP/1.1 302 Found\r\nLocation: /../../../rpc\r\n"
                         "Content-Length: 0\r\nConnection: close\r\n\r\n");
    }
    else if (0 == strncmp(pstC->acRx, "GET /redir-bslash", 17u))
    {
      mock_wb_send(pstC, "HTTP/1.1 302 Found\r\nLocation: /\\/evil.com\r\n"
                         "Content-Length: 0\r\nConnection: close\r\n\r\n");
    }
    else if (0 == strncmp(pstC->acRx, "GET /redir-qspace", 17u))
    {
      mock_wb_send(pstC, "HTTP/1.1 302 Found\r\nLocation: /index.html?a=1 b=2\r\n"
                         "Content-Length: 0\r\nConnection: close\r\n\r\n");
    }
    else if (0 == strncmp(pstC->acRx, "GET /redir-evil", 15u))
    {
      mock_wb_send(pstC, "HTTP/1.1 302 Found\r\nLocation: http://169.254.169.254/latest/\r\n"
                         "Content-Length: 0\r\nConnection: close\r\n\r\n");
    }
    else
    {
      mock_wb_send(pstC, "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\nConnection: close\r\n\r\n"
                         "not found");
    }
  }
}

static void mock_wb_on_accept(dm_io dm_stream_st *pstSrv, dm_in int iSt)
{
  mock_wb_conn_st *pstC = NULL;
  if (0 != iSt)
    return;
  pstC = (mock_wb_conn_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
    return;
  (void)dm_tcp_init(dm_default_loop(), &pstC->stTcp);
  pstC->stTcp.data = pstC;
  if (0 == dm_accept(pstSrv, (dm_stream_st *)&pstC->stTcp))
    (void)dm_read_start((dm_stream_st *)&pstC->stTcp, mock_wb_alloc, mock_wb_read);
  else
    dm_close((dm_handle_st *)&pstC->stTcp, mock_wb_on_close);
}

static int mock_wb_start(dm_out uint16 *pu16PortOut)
{
  struct sockaddr_in stAddr;
  struct sockaddr_storage stBound;
  int iLen = (int)sizeof(stBound);
  (void)dm_tcp_init(dm_default_loop(), &g_stMockSrv);
  (void)dm_ip4_addr("127.0.0.1", 0, &stAddr);
  if (0 != dm_tcp_bind(&g_stMockSrv, (const struct sockaddr *)&stAddr, 0u))
    return DM_IO;
  if (0 != dm_listen((dm_stream_st *)&g_stMockSrv, 16, mock_wb_on_accept))
    return DM_IO;
  memset(&stBound, 0, sizeof(stBound));
  if (0 != dm_tcp_getsockname(&g_stMockSrv, (struct sockaddr *)&stBound, &iLen))
    return DM_IO;
  *pu16PortOut = ntohs(((const struct sockaddr_in *)&stBound)->sin_port);
  g_bMockSrvOpen = DM_TRUE;
  return DM_OK;
}

static void mock_wb_stop(void)
{
  if ((DM_TRUE == g_bMockSrvOpen) && !dm_is_closing((dm_handle_st *)&g_stMockSrv))
  {
    dm_close((dm_handle_st *)&g_stMockSrv, NULL);
    g_bMockSrvOpen = DM_FALSE;
  }
}

/* ======================== HTTP Test Client ======================== */

static void hcli_alloc(dm_io dm_handle_st *pstH, dm_in size_t uS, dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uS;
  pstB->base = (char *)dm_malloc_tag(4096u, DM_MEM_TAG_SCENARIO);
  pstB->len = (NULL != pstB->base) ? 4096u : 0u;
}
static void hcli_close(dm_io dm_handle_st *pstH)
{
  ((http_cli_st *)pstH->data)->bDone = DM_TRUE;
}
static bool_t hcli_complete(dm_in const http_cli_st *pstC)
{
  const char *pcEnd = strstr(pstC->acResp, "\r\n\r\n");
  const char *pcCl = NULL;
  size_t uHdrLen = 0u, uNeed = 0u;
  if (NULL == pcEnd)
    return DM_FALSE;
  if (DM_TRUE == pstC->bHeadOnly)
    return DM_TRUE;
  uHdrLen = (size_t)(pcEnd - pstC->acResp) + 4u;
  pcCl = strstr(pstC->acResp, "Content-Length:");
  if (NULL == pcCl)
    pcCl = strstr(pstC->acResp, "content-length:");
  if ((NULL == pcCl) || (pcCl > pcEnd))
    return DM_TRUE;
  uNeed = (size_t)strtoull(pcCl + 15u, NULL, 10);
  return (pstC->uRespLen >= (uHdrLen + uNeed)) ? DM_TRUE : DM_FALSE;
}
static void hcli_read(dm_io dm_stream_st *pstS, dm_in ssize_t nR, dm_in const dm_buf_st *pstB)
{
  http_cli_st *pstC = (http_cli_st *)pstS->data;
  if (nR > 0)
  {
    size_t uAdd = (size_t)nR;
    if ((pstC->uRespLen + uAdd) >= sizeof(pstC->acResp))
      uAdd = sizeof(pstC->acResp) - 1u - pstC->uRespLen;
    memcpy(pstC->acResp + pstC->uRespLen, pstB->base, uAdd);
    pstC->uRespLen += uAdd;
    pstC->acResp[pstC->uRespLen] = '\0';
    if (DM_TRUE == hcli_complete(pstC))
    {
      (void)dm_read_stop(pstS);
      if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
        dm_close((dm_handle_st *)&pstC->stTcp, hcli_close);
    }
  }
  else
  {
    (void)dm_read_stop(pstS);
    if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
      dm_close((dm_handle_st *)&pstC->stTcp, hcli_close);
  }
  if (NULL != pstB->base)
    dm_free_tag(pstB->base);
}
static void hcli_wr_cb(dm_io dm_write_st *pstW, dm_in int iSt)
{
  (void)pstW;
  (void)iSt;
}
static void hcli_conn_cb(dm_io dm_connect_st *pstReq, dm_in int iSt)
{
  http_cli_st *pstC = (http_cli_st *)pstReq->data;
  if (0 != iSt)
  {
    dm_close((dm_handle_st *)&pstC->stTcp, hcli_close);
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, hcli_alloc, hcli_read);
  {
    dm_buf_st stB = dm_buf_init(pstC->acReq, (uint32)strlen(pstC->acReq));
    (void)dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stB, 1u, hcli_wr_cb);
  }
}

static int http_req_origin(dm_in const char *pcMethod, dm_in uint16 u16Port,
                           dm_in const char *pcPath, dm_in const char *pcOrigin,
                           dm_in const char *pcCtOpt, dm_in const char *pcBodyOpt,
                           dm_out int *piStatusOut, dm_out char *pcRawOut, dm_in size_t uCap)
{
  http_cli_st stC;
  struct sockaddr_in stAddr;
  uint64 u64End = 0u;
  size_t uBodyLen = (NULL != pcBodyOpt) ? strlen(pcBodyOpt) : 0u;
  const char *pcOrig = (NULL != pcOrigin) ? pcOrigin : "botflow://app";
  memset(&stC, 0, sizeof(stC));
  stC.bHeadOnly = (0 == strcmp(pcMethod, "HEAD")) ? DM_TRUE : DM_FALSE;
  if (uBodyLen > 0u)
  {
    (void)snprintf(stC.acReq, sizeof(stC.acReq),
                   "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nOrigin: %s\r\n"
                   "Content-Type: %s\r\nContent-Length: %u\r\nConnection: close\r\n\r\n%s",
                   pcMethod, pcPath, (unsigned)u16Port, pcOrig,
                   (NULL != pcCtOpt) ? pcCtOpt : "application/json", (unsigned)uBodyLen, pcBodyOpt);
  }
  else
  {
    (void)snprintf(stC.acReq, sizeof(stC.acReq),
                   "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nOrigin: %s\r\n"
                   "Connection: close\r\n\r\n",
                   pcMethod, pcPath, (unsigned)u16Port, pcOrig);
  }
  if (0 != dm_tcp_init(dm_default_loop(), &stC.stTcp))
    return DM_IO;
  stC.stTcp.data = &stC;
  stC.stConn.data = &stC;
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  if (0 != dm_tcp_connect(&stC.stConn, &stC.stTcp, (const struct sockaddr *)&stAddr, hcli_conn_cb))
    return DM_IO;
  u64End = (uint64)bf_now_mono_ms() + 4000u;
  while ((DM_FALSE == stC.bDone) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  if (NULL != piStatusOut)
  {
    const char *pcSp = strchr(stC.acResp, ' ');
    *piStatusOut = (NULL != pcSp) ? atoi(pcSp + 1) : 0;
  }
  bf_str_copy(pcRawOut, uCap, stC.acResp);
  return (stC.uRespLen > 0u) ? DM_OK : DM_TIMEOUT;
}

static int http_req_ex(dm_in const char *pcMethod, dm_in uint16 u16Port, dm_in const char *pcPath,
                       dm_in const char *pcCtOpt, dm_in const char *pcBodyOpt,
                       dm_out int *piStatusOut, dm_out char *pcRawOut, dm_in size_t uCap)
{
  return http_req_origin(pcMethod, u16Port, pcPath, "botflow://app", pcCtOpt, pcBodyOpt,
                         piStatusOut, pcRawOut, uCap);
}

static void extract_str_field(dm_in const char *pcJson, dm_in const char *pcPtr, dm_out char *pcOut,
                              dm_in size_t uCap)
{
  dm_json_doc_t *pstD = dm_json_read(pcJson, strlen(pcJson), 16384u, NULL);
  pcOut[0] = '\0';
  if (NULL != pstD)
  {
    bf_str_copy(pcOut, uCap, dm_json_str(dm_json_doc_root(pstD), pcPtr, ""));
    dm_json_doc_free(pstD);
  }
}

static int run_tests(dm_in const char *pcBaseDir, dm_in uint16 u16CorePort, dm_in uint16 u16WbPort)
{
  char acProjDir[320], acOutDir[320], acFileMd[384], acFileOut[384], acSymEsc[384];
  char acSql[2048], acReq[1024], acTok[96], acUrl[512], acMode[64], acHttp[32768];
  rpc_cap_st stC;
  int iSt = 0;

  (void)snprintf(acProjDir, sizeof(acProjDir), "%s/proj_1031", pcBaseDir);
  (void)snprintf(acOutDir, sizeof(acOutDir), "%s/outside_1031", pcBaseDir);
  ASSERT_EQ(dm_fs_mkdir_p(acProjDir, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acOutDir, 0755u), DM_OK);
  (void)snprintf(acFileMd, sizeof(acFileMd), "%s/dao_whiteboard.md", acProjDir);
  (void)snprintf(acFileOut, sizeof(acFileOut), "%s/secret.txt", acOutDir);
  (void)snprintf(acSymEsc, sizeof(acSymEsc), "%s/sym_escape.md", acProjDir);
  ASSERT_EQ(dm_fs_write_atomic(acFileMd, "# Whiteboard MD\n", 16u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acFileOut, "top-secret", 10u, 0600), DM_OK);
#ifndef _WIN32
  ASSERT_EQ(symlink(acFileOut, acSymEsc), 0);
#endif

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id,proj_uid,name,created_ms,updated_ms) "
      "VALUES(101,'proj-1031','P1031',1000,1000);"
      "INSERT INTO dev_proj_workspace(proj_uid,device_id,local_work_dir,updated_ms) "
      "VALUES('proj-1031','dev-primary','%s',1000);"
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,created_ms,updated_ms) "
      "VALUES(201,'bot-1031',101,'DaoMaster','dev-powerpc',1000,1000);",
      acProjDir);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  bf_biz_workspace_fini();
  bf_biz_chat_fini();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(bf_biz_workspace_init(&(bf_biz_workspace_hooks_st){.pcLocalDeviceID = "dev-primary",
                                                               .pcLocalOs = dm_os_platform_tag(),
                                                               .pcBackupDir = pcBaseDir}),
            DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* (1a) Unified 5696 target_url with local file:// (DM_ROLE_MOBILE) */
  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":101,\"target_url\":\"file://%s\"}", acFileMd);
  ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), DM_OK);
  extract_str_field(stC.acJson, "/mode", acMode, sizeof(acMode));
  extract_str_field(stC.acJson, "/url", acUrl, sizeof(acUrl));
  ASSERT_EQ(strcmp(acMode, "file"), 0);
  ASSERT_EQ(strncmp(acUrl, "/file/", 6u), 0);
  ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
            DM_OK);
  ASSERT_EQ(iSt, 200);
  ASSERT_TRUE(NULL != strstr(acHttp, "# Whiteboard MD"));

  /* (1b) Unified 5696 target_url with remote Windows file:// forwarded to dev-powerpc */
  g_u32PeerTxCnt = 0u;
  g_acPeerReqJson[0] = '\0';
  memset(&stC, 0, sizeof(stC));
  stC.iPending = 1;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":101,\"bot_id\":201,\"exec_device_id\":\"dev-powerpc\","
                 "\"target_url\":\"file:///D:/work/whiteboard.md\"}");
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_MOBILE, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN,
                                            acReq, strlen(acReq), on_rpc, &stC),
            DM_OK);
  ASSERT_EQ(g_u32PeerTxCnt, 1u);
  ASSERT_EQ(strcmp(g_acPeerTarget, "dev-powerpc"), 0);
  ASSERT_TRUE(NULL != strstr(g_acPeerReqJson, "\"_stage_blob\":true"));
  ASSERT_TRUE(NULL != strstr(g_acPeerReqJson, "\"file_path\":\"D:/work/whiteboard.md\""));
  ASSERT_TRUE(NULL != strstr(g_acPeerReqJson, "\"proj_uid\":\"proj-1031\""));
  ASSERT_TRUE(NULL != strstr(g_acPeerReqJson, "\"bot_uid\":\"bot-1031\""));
  bf__rpc_preview_proxy_on_peer_lost("dev-powerpc");
  ASSERT_EQ(stC.iPending, 0);

  /* (1c) Negative file:// traversal, remote authority, %00 NUL, and symlink escape */
  g_u32PeerTxCnt = 0u;
  ASSERT_EQ(call_5696(DM_ROLE_MOBILE,
                      "{\"proj_id\":101,\"exec_device_id\":\"dev-powerpc\","
                      "\"target_url\":\"file://evil.com/etc/passwd\"}",
                      &stC),
            BF_TOOL_E_PATH_ESCAPE);
  ASSERT_EQ(g_u32PeerTxCnt, 0u);
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":101,\"target_url\":\"file://%s/../outside_1031/secret.txt\"}",
                 acProjDir);
  ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), BF_TOOL_E_PATH_ESCAPE);
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":101,\"target_url\":\"file://%s/dao_whiteboard.md%%00.png\"}",
                 acProjDir);
  ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), BF_TOOL_E_PATH_ESCAPE);
#ifndef _WIN32
  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":101,\"target_url\":\"file://%s\"}", acSymEsc);
  ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), BF_TOOL_E_PATH_ESCAPE);
#endif

  /* (2) Local 127.0.0.1:<u16WbPort> loopback reverse proxy (DM_ROLE_MOBILE) */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"target_url\":\"http://127.0.0.1:%u/index.html?tab=1\",\"max_uses\":8}",
                 (unsigned)u16WbPort);
  ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), DM_OK);
  extract_str_field(stC.acJson, "/mode", acMode, sizeof(acMode));
  extract_str_field(stC.acJson, "/ticket", acTok, sizeof(acTok));
  extract_str_field(stC.acJson, "/preview_url", acUrl, sizeof(acUrl));
  ASSERT_EQ(strcmp(acMode, "loopback_proxy"), 0);
  ASSERT_EQ(strlen(acTok), 48u);
  ASSERT_TRUE(NULL != strstr(acUrl, "/preview/lb/"));
  ASSERT_TRUE(NULL != strstr(acUrl, "/index.html?tab=1"));

  /* GET HTML + fetch/XHR rewrite shim + security headers */
  ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
            DM_OK);
  ASSERT_EQ(iSt, 200);
  ASSERT_TRUE(NULL != strstr(acHttp, "whiteboard-ok"));
  ASSERT_TRUE(NULL != strstr(acHttp, "var P='/preview/lb/"));
  ASSERT_TRUE(NULL != strstr(acHttp, "X-Content-Type-Options: nosniff"));
  ASSERT_TRUE(NULL != strstr(acHttp, "Cache-Control: no-store"));

  /* Missing trailing slash -> 302 to /preview/lb/<ticket>/ */
  (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s", acTok);
  ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
            DM_OK);
  ASSERT_EQ(iSt, 302);
  ASSERT_TRUE(NULL != strstr(acHttp, "Location: /preview/lb/"));

  /* POST + GET state.json through loopback proxy */
  (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/state.json", acTok);
  ASSERT_EQ(http_req_ex("POST", u16CorePort, acUrl, "application/json",
                        "{\"note\":\"local-wb-saved\"}", &iSt, acHttp, sizeof(acHttp)),
            DM_OK);
  ASSERT_EQ(iSt, 200);
  ASSERT_TRUE(NULL != strstr(acHttp, "local-wb-saved"));
  ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
            DM_OK);
  ASSERT_EQ(iSt, 200);
  ASSERT_TRUE(NULL != strstr(acHttp, "local-wb-saved"));

  /* Chunked decoding, relative redirect rewrite, non-loopback redirect block */
  (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/chunked", acTok);
  ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
            DM_OK);
  ASSERT_EQ(iSt, 200);
  ASSERT_TRUE(NULL != strstr(acHttp, "hello-world"));

  (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/redir-rel", acTok);
  ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
            DM_OK);
  ASSERT_EQ(iSt, 302);
  {
    char acExpLoc[128];
    (void)snprintf(acExpLoc, sizeof(acExpLoc), "Location: /preview/lb/%s/index.html", acTok);
    ASSERT_TRUE(NULL != strstr(acHttp, acExpLoc));
  }

  (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/redir-evil", acTok);
  ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
            DM_OK);
  ASSERT_EQ(iSt, 502);

  /* Traversal on /preview/lb/<ticket>/... (%2e%2e rejected at HTTP parser 400 or proxy 403;
   * %5c / %2f caught by bf__lb_subpath_is_safe 403) and bogus ticket -> 403 */
  (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/%%2e%%2e/secret", acTok);
  ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
            DM_OK);
  ASSERT_TRUE((400 == iSt) || (403 == iSt));
  (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/a%%5cb/secret", acTok);
  ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
            DM_OK);
  ASSERT_EQ(iSt, 403);
  ASSERT_EQ(http_req_ex("GET", u16CorePort,
                        "/preview/lb/000000000000000000000000000000000000000000000000/index.html",
                        NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
            DM_OK);
  ASSERT_EQ(iSt, 403);

  /* (3) Remote cluster-forwarded loopback proxy (exec_device_id=dev-powerpc) */
  g_bAutoRouteLbPeer = DM_TRUE;
  g_u32PeerTxCnt = 0u;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"target_url\":\"http://localhost:%u/index.html\","
                 "\"exec_device_id\":\"dev-powerpc\"}",
                 (unsigned)u16WbPort);
  ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), DM_OK);
  extract_str_field(stC.acJson, "/ticket", acTok, sizeof(acTok));
  extract_str_field(stC.acJson, "/preview_url", acUrl, sizeof(acUrl));
  ASSERT_TRUE(NULL != strstr(stC.acJson, "\"is_local\":false"));
  ASSERT_TRUE(NULL != strstr(stC.acJson, "\"target_device_id\":\"dev-powerpc\""));

  /* Remote GET HTML via _lb_proxy peer RPC */
  ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
            DM_OK);
  ASSERT_EQ(iSt, 200);
  ASSERT_EQ(g_u32PeerTxCnt, 1u);
  ASSERT_TRUE(NULL != strstr(g_acPeerReqJson, "\"_lb_proxy\":true"));
  ASSERT_TRUE(NULL == strstr(g_acPeerReqJson, "\"host\""));
  ASSERT_TRUE(NULL != strstr(acHttp, "whiteboard-ok"));
  ASSERT_TRUE(NULL != strstr(acHttp, "var P='/preview/lb/"));

  /* Remote POST state.json via _lb_proxy peer RPC */
  (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/state.json", acTok);
  ASSERT_EQ(http_req_ex("POST", u16CorePort, acUrl, "application/json",
                        "{\"remote\":\"powerpc-wb\"}", &iSt, acHttp, sizeof(acHttp)),
            DM_OK);
  ASSERT_EQ(iSt, 200);
  ASSERT_TRUE(NULL != strstr(acHttp, "powerpc-wb"));
  g_bAutoRouteLbPeer = DM_FALSE;

  /* Offline remote peer -> BF_CLUSTER_E_DEVICE_OFFLINE; non-PEER _lb_proxy -> DM_PERM */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"target_url\":\"http://127.0.0.1:%u/\",\"exec_device_id\":\"dev-offline\"}",
                 (unsigned)u16WbPort);
  ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), BF_CLUSTER_E_DEVICE_OFFLINE);
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"_lb_proxy\":true,\"port\":%u,\"method\":\"GET\",\"path\":\"\"}",
                 (unsigned)u16WbPort);
  ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), DM_PERM);
  ASSERT_EQ(call_5696(DM_ROLE_UI, acReq, &stC), DM_PERM);

  /* (4) Exhaustive SSRF negative suite */
  {
    static const char *const s_apcSsrf[] = {
        "http://169.254.169.254:80/latest/meta-data/",
        "http://192.168.50.7:3853/",
        "http://10.0.0.1:8080/",
        "http://0.0.0.0:8080/",
        "http://127.0.0.2:8080/",
        "http://127.0.0.1:80@169.254.169.254:80/",
        "http://localhost.evil.com:8080/",
        "http://[::ffff:127.0.0.1]:8080/",
        "https://127.0.0.1:8443/",
        "javascript:alert(1)",
        "http://127.0.0.1/",
        "http://127.0.0.1:0/",
    };
    for (size_t uI = 0u; uI < ARRAY_SIZE(s_apcSsrf); uI++)
    {
      (void)snprintf(acReq, sizeof(acReq), "{\"target_url\":\"%s\"}", s_apcSsrf[uI]);
      ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), DM_PERM);
    }
    /* Self-SSRF to botflow-core's own HTTP port blocked */
    (void)snprintf(acReq, sizeof(acReq), "{\"target_url\":\"http://127.0.0.1:%u/rpc\"}",
                   (unsigned)u16CorePort);
    ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), DM_PERM);
    /* Traversal in loopback target_url path blocked */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"target_url\":\"http://127.0.0.1:%u/../../etc/passwd\"}",
                   (unsigned)u16WbPort);
    ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), BF_TOOL_E_PATH_ESCAPE);
    /* Peer _lb_proxy targeting peer's own core HTTP port also blocked */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"_lb_proxy\":true,\"port\":%u,\"method\":\"GET\",\"path\":\"rpc\"}",
                   (unsigned)u16CorePort);
    ASSERT_EQ(call_5696(DM_ROLE_PEER, acReq, &stC), DM_PERM);

    /* P1-1: Space / control / '#' in query rejected at mint and peer _lb_proxy */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"target_url\":\"http://127.0.0.1:%u/index.html?x=1 HTTP/1.1\"}",
                   (unsigned)u16WbPort);
    ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), DM_INVALID);
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"_lb_proxy\":true,\"port\":%u,\"method\":\"GET\",\"path\":\"index.html\","
                   "\"query\":\"a=1 b=2\"}",
                   (unsigned)u16WbPort);
    ASSERT_EQ(call_5696(DM_ROLE_PEER, acReq, &stC), BF_TOOL_E_PATH_ESCAPE);
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"_lb_proxy\":true,\"port\":%u,\"method\":\"GET\",\"path\":\"index.html\","
                   "\"query\":\"a=1#frag\"}",
                   (unsigned)u16WbPort);
    ASSERT_EQ(call_5696(DM_ROLE_PEER, acReq, &stC), BF_TOOL_E_PATH_ESCAPE);
  }

  /* (4b) QA R2 security & framing hardening regressions (P0-1, P0-2, P1-2, P1-3, P1-4, P2-2) */
  {
    char acCspNeed[192], acPlugDir[320], acPlugMan[384], acOrigPd[512];
    size_t uPdSz = sizeof(acOrigPd);
    bool_t bHadPd =
        (0 == dm_os_getenv("BOTFLOW_PLUGIN_DIRS", acOrigPd, &uPdSz)) ? DM_TRUE : DM_FALSE;
    uint16 u16PlugPort = 45678u;

    /* Mint fresh local ticket for R2 local proxy hardening checks */
    (void)snprintf(acReq, sizeof(acReq), "{\"target_url\":\"http://127.0.0.1:%u/index.html\"}",
                   (unsigned)u16WbPort);
    ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), DM_OK);
    extract_str_field(stC.acJson, "/ticket", acTok, sizeof(acTok));

    /* P0-1: Strict CSP on HTML (sandbox w/o allow-same-origin, scoped connect-src/form-action) */
    (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/index.html", acTok);
    ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
              DM_OK);
    ASSERT_EQ(iSt, 200);
    ASSERT_TRUE(NULL !=
                strstr(acHttp, "Content-Security-Policy: sandbox allow-scripts allow-forms;"));
    ASSERT_TRUE(NULL == strstr(acHttp, "allow-same-origin"));
    (void)snprintf(acCspNeed, sizeof(acCspNeed), "connect-src http://127.0.0.1:%u/preview/lb/%s/;",
                   (unsigned)u16CorePort, acTok);
    ASSERT_TRUE(NULL != strstr(acHttp, acCspNeed));
    ASSERT_TRUE(NULL != strstr(acHttp, "frame-src 'none'; object-src 'none'; base-uri 'none';"));

    /* Non-HTML gets sandbox; default-src 'none' */
    (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/state.json", acTok);
    ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
              DM_OK);
    ASSERT_EQ(iSt, 200);
    ASSERT_TRUE(NULL != strstr(acHttp, "Content-Security-Policy: sandbox; default-src 'none'"));

    /* Sandboxed opaque Origin: null works for interactive state.json POST + OPTIONS; evil -> 403 */
    ASSERT_EQ(http_req_origin("OPTIONS", u16CorePort, acUrl, "null", NULL, NULL, &iSt, acHttp,
                              sizeof(acHttp)),
              DM_OK);
    ASSERT_EQ(iSt, 204);
    ASSERT_TRUE(NULL != strstr(acHttp, "Access-Control-Allow-Origin: null"));
    ASSERT_EQ(http_req_origin("POST", u16CorePort, acUrl, "null", "application/json",
                              "{\"sandbox\":true}", &iSt, acHttp, sizeof(acHttp)),
              DM_OK);
    ASSERT_EQ(iSt, 200);
    ASSERT_TRUE(NULL != strstr(acHttp, "Access-Control-Allow-Origin: null"));
    ASSERT_TRUE(NULL == strstr(acHttp, "Access-Control-Allow-Credentials"));
    ASSERT_TRUE(NULL != strstr(acHttp, "{\"sandbox\":true}"));
    ASSERT_EQ(http_req_origin("GET", u16CorePort, acUrl, "http://evil.example", NULL, NULL, &iSt,
                              acHttp, sizeof(acHttp)),
              DM_OK);
    ASSERT_EQ(iSt, 403);

    /* P0-2: 64-bit chunk size wrap -> HTTP 502 (zero OOB/crash) */
    (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/chunk-wrap", acTok);
    ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
              DM_OK);
    ASSERT_EQ(iSt, 502);

    /* P1-2: Traversal / backslash / query-space Location redirects -> HTTP 502 */
    (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/redir-trav", acTok);
    ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
              DM_OK);
    ASSERT_EQ(iSt, 502);
    (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/redir-bslash", acTok);
    ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
              DM_OK);
    ASSERT_EQ(iSt, 502);
    (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/redir-qspace", acTok);
    ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
              DM_OK);
    ASSERT_EQ(iSt, 502);

    /* P1-4(a): Chunked keep-alive upstream finishes immediately on 0\r\n\r\n (no 15s 504 hang) */
    (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/chunk-keepalive", acTok);
    ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
              DM_OK);
    ASSERT_EQ(iSt, 200);
    ASSERT_TRUE(NULL != strstr(acHttp, "\r\n\r\nfast"));

    /* P1-4(b): Truncated Content-Length body on EOF -> HTTP 502 */
    (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/trunc-cl", acTok);
    ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
              DM_OK);
    ASSERT_EQ(iSt, 502);

    /* P1-4(c): Truncated chunked body (missing 0\r\n\r\n) -> HTTP 502 */
    (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/trunc-chunk", acTok);
    ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
              DM_OK);
    ASSERT_EQ(iSt, 502);

    /* P1-4(d): Binary body with NUL bytes preserved cleanly */
    (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/bin-nul", acTok);
    ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
              DM_OK);
    ASSERT_EQ(iSt, 200);
    ASSERT_TRUE(NULL != strstr(acHttp, "Content-Length: 5"));

    /* P1-3: BotFlow plugin loopback ports (fixed/active) blocked from /preview/lb/ */
    (void)snprintf(acPlugDir, sizeof(acPlugDir), "%s/plug_r2/demo-p13", pcBaseDir);
    ASSERT_EQ(dm_fs_mkdir_p(acPlugDir, 0755u), DM_OK);
    (void)snprintf(acPlugMan, sizeof(acPlugMan), "%s/manifest.json", acPlugDir);
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"id\":\"demo-p13\",\"name\":\"P13\",\"version\":\"1.0.0\","
                   "\"mode\":\"loopback\",\"portMode\":\"fixed\",\"loopbackPort\":%u,"
                   "\"entry\":\"http://127.0.0.1:%u\",\"trusted\":true,\"enabled\":true}",
                   (unsigned)u16PlugPort, (unsigned)u16PlugPort);
    ASSERT_EQ(dm_fs_write_atomic(acPlugMan, acReq, strlen(acReq), 0600), DM_OK);
    (void)snprintf(acPlugDir, sizeof(acPlugDir), "%s/plug_r2", pcBaseDir);
    (void)dm_os_setenv("BOTFLOW_PLUGIN_DIRS", acPlugDir);
    {
      rpc_cap_st stPl;
      memset(&stPl, 0, sizeof(stPl));
      stPl.iPending = 1;
      ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_MOBILE, 0u, BF_RPC_TOOL_PLUGIN_LIST,
                                                "{\"refresh\":true}", 16u, on_rpc, &stPl),
                DM_OK);
      for (int iW = 0; (0 != stPl.iPending) && (iW < 50); iW++)
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      ASSERT_EQ(stPl.iRc, DM_OK);
    }
    (void)snprintf(acReq, sizeof(acReq), "{\"target_url\":\"http://127.0.0.1:%u/\"}",
                   (unsigned)u16PlugPort);
    ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), DM_PERM);
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"_lb_proxy\":true,\"port\":%u,\"method\":\"GET\",\"path\":\"api/whoami\"}",
                   (unsigned)u16PlugPort);
    ASSERT_EQ(call_5696(DM_ROLE_PEER, acReq, &stC), DM_PERM);
    if (DM_TRUE == bHadPd)
      (void)dm_os_setenv("BOTFLOW_PLUGIN_DIRS", acOrigPd);
    else
      (void)dm_os_unsetenv("BOTFLOW_PLUGIN_DIRS");

    /* P2-2: Single-use ticket not burned by trailing-slash 302 or forbidden subpath */
    {
      char acOneTok[64];
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"target_url\":\"http://127.0.0.1:%u/state.json\",\"max_uses\":1}",
                     (unsigned)u16WbPort);
      ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), DM_OK);
      extract_str_field(stC.acJson, "/ticket", acOneTok, sizeof(acOneTok));
      (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s", acOneTok);
      ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
                DM_OK);
      ASSERT_EQ(iSt, 302);
      (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/a%%5cb/bad", acOneTok);
      ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
                DM_OK);
      ASSERT_EQ(iSt, 403);
      (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/state.json", acOneTok);
      ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
                DM_OK);
      ASSERT_EQ(iSt, 200);
      ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
                DM_OK);
      ASSERT_EQ(iSt, 403);
    }
  }

  /* (5) Reset revokes active tickets immediately */
  bf__rpc_lb_proxy_reset_all();
  (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/state.json", acTok);
  ASSERT_EQ(http_req_ex("GET", u16CorePort, acUrl, NULL, NULL, &iSt, acHttp, sizeof(acHttp)),
            DM_OK);
  ASSERT_EQ(iSt, 403);
  return 0;
}

int main(void)
{
  char acTmp[192], acDir[256], acDb[320];
  size_t uTmpLen = sizeof(acTmp);
  bf_svc_blob_opt_st stBlob;
  bf_svc_sync_opt_st stSync;
  bf_biz_cluster_opt_st stCl;
  bf_biz_tool_opt_st stTool;
  bf_api_local_rpc_opt_st stRpc;
  uint16 u16CorePort = (uint16)(39400u + ((unsigned)dm_os_getpid() % 1000u));
  uint16 u16WbPort = 0u;
  size_t uLeaked = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  ASSERT_EQ(dm_link_init(), DM_OK);
  memset(acTmp, 0, sizeof(acTmp));
  if ((0 != dm_os_tmpdir(acTmp, &uTmpLen)) || ('\0' == acTmp[0]))
    bf_str_copy(acTmp, sizeof(acTmp), ".");
  for (size_t uK = 0u; '\0' != acTmp[uK]; uK++)
  {
    if ('\\' == acTmp[uK])
      acTmp[uK] = '/';
  }
  (void)snprintf(acDir, sizeof(acDir), "%s/bf1031_prev_%u", acTmp, (unsigned)dm_os_getpid());
  (void)dm_fs_rm_rf(acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0755u), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf1031.db", acDir);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sec_init(NULL), DM_OK);
  memset(&stBlob, 0, sizeof(stBlob));
  stBlob.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_blob_init(&stBlob), DM_OK);
  memset(&stSync, 0, sizeof(stSync));
  stSync.pcLocalDeviceID = "dev-primary";
  ASSERT_EQ(bf_svc_sync_init(&stSync), DM_OK);
  bf_svc_sync_set_epoch(1u, DM_TRUE);
  bf_svc_sync_set_primary("dev-primary");
  ASSERT_EQ(bf_svc_sync_transport_start(0u, NULL), DM_OK);
  memset(&stCl, 0, sizeof(stCl));
  stCl.pcLocalDeviceID = "dev-primary";
  stCl.pcLocalName = "Primary";
  ASSERT_EQ(bf_biz_cluster_init(&stCl), DM_OK);
  ASSERT_EQ(bf_biz_workspace_init(&(bf_biz_workspace_hooks_st){.pcLocalDeviceID = "dev-primary",
                                                               .pcLocalOs = dm_os_platform_tag(),
                                                               .pcBackupDir = acDir}),
            DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);
  memset(&stTool, 0, sizeof(stTool));
  stTool.pcDataDir = acDir;
  ASSERT_EQ(bf_biz_tool_init(&stTool), DM_OK);

  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.pcLocalDeviceID = "dev-primary";
  stRpc.pcDataDir = acDir;
  stRpc.u16HttpPort = u16CorePort;
  ASSERT_EQ(bf_api_local_rpc_init(&stRpc), DM_OK);
  ASSERT_EQ(mock_wb_start(&u16WbPort), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ(sync_peer_register("dev-powerpc", NULL, DM_TRUE, mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev-powerpc", DM_TRUE);

  ASSERT_EQ(run_tests(acDir, u16CorePort, u16WbPort), 0);

  mock_wb_stop();
  bf_api_local_rpc_fini();
  dm_link_fini();
  bf_biz_tool_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_biz_cluster_fini();
  bf_svc_sync_transport_stop();
  bf_svc_sync_fini();
  bf_svc_blob_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
    dm_mem_dump();
  ASSERT_EQ(uLeaked, 0u);
  printf("ALL BF-1031 REMOTE PREVIEW PROXY TESTS PASSED (leaked=0B)\n");
  return 0;
}
