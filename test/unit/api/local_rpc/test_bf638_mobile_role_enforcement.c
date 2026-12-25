/**
 ******************************************************************************
 * @file    test_bf638_mobile_role_enforcement.c
 * @brief   BF-638 (SWEEP-BE-01) 16 项严格回归与真实回环 HTTP/WS 安全验证：
 *          - TC-BE01-01..02: 令牌分级、缺头/非法头/双头冲突、角色解析、128 满槽 Fail-Closed
 *          - TC-BE01-03..07: 真实 HTTP 移动权限放行、Tier 3 越权拒收、5712、6421、本机 UI
 *          - TC-BE01-08..10: 真实 RFC 6455 WS 钳制/踢断/防重握手提权 + 插件 ticket/direct 200
 *          - TC-BE01-11..14: F-01(peer-proxy & 6415) / F-02(AUD-15急停) / F-03(Git & Copy沙箱)
 *          - TC-BE01-15..16: F-04(HTTP 保活双向不可变/0回退/冲突403) + BF-658 60s RL 0泄密
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"
#include "svc/blob/bf_svc_blob.h"
#include "svc/catalog/bf_svc_catalog.h"
#include "svc/gate/bf_svc_gate.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/usage/bf_svc_usage.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*bf_dfx_log_sink_fn)(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                   dm_io void *pvUser);
extern void bf_dfx_log_set_mono_ms(dm_in uint64 u64NowMonoMs);
extern void bf_dfx_log_set_sink(dm_in bf_dfx_log_sink_fn pfSink, dm_io void *pvUser);

#define T_CHK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define T_EQ(a, b)                                                                                 \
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

#define LOCAL_TOK "BF638_LOCAL_SECRET_TOKEN_0123456789ABCDEF"

typedef struct rpc_cap
{
  bool_t bDone;
  int iRc;
  char acJson[8192];
} rpc_cap_st;

typedef struct peer_reply_cap
{
  uint32 u32Count;
  int iLastRc;
  char acLastJson[1024];
} peer_reply_cap_st;

typedef struct dfx_cap
{
  uint32 u32Total;
  uint32 u32WsFail;
  uint32 u32WsEsc;
  uint32 u32SecretLeaks;
  char acSecret1[128];
  char acSecret2[128];
} dfx_cap_st;

static uint16 g_u16HttpPort = 0u;
static char g_acTmpRoot[384];
static char g_acGitRepo[448];
static char g_acMobileTok[128];
static char g_acMobileDevID[64];
static int64 g_i64ProjID = 0;
static peer_reply_cap_st g_stPeerCap;
static dfx_cap_st g_stDfxCap;

static void drain_loop(void)
{
  int i = 0;
  for (i = 0; i < 64; i++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static void on_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen, dm_io void *pvU)
{
  rpc_cap_st *pstC = (rpc_cap_st *)pvU;
  size_t uCp = (uLen < (sizeof(pstC->acJson) - 1u)) ? uLen : (sizeof(pstC->acJson) - 1u);
  pstC->iRc = iRc;
  if ((NULL != pcJson) && (uCp > 0u))
  {
    memcpy(pstC->acJson, pcJson, uCp);
  }
  pstC->acJson[uCp] = '\0';
  pstC->bDone = DM_TRUE;
}

static void run_rpc(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                    dm_in const char *pcReq, dm_out rpc_cap_st *pstCap)
{
  int iLim = 0;
  memset(pstCap, 0, sizeof(*pstCap));
  (void)bf_api_local_rpc_dispatch_async(u32Role, u8Flags, u32LinkID, pcReq, strlen(pcReq),
                                        on_rpc_done, pstCap);
  while ((DM_FALSE == pstCap->bDone) && (iLim < 5000))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    iLim++;
  }
}

static uint32 rd_u32_be(dm_in const uint8 *pu8)
{
  return ((uint32)pu8[0] << 24u) | ((uint32)pu8[1] << 16u) | ((uint32)pu8[2] << 8u) |
         (uint32)pu8[3];
}

static int mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                        dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvU)
{
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32PayLen = 0u;
  (void)pcPeerID;
  (void)pvU;

  if ((BF_CHAN_ID_RPC != u8ChanID) || (u32Len < DM_FRAME_HEAD))
  {
    return DM_OK;
  }
  memset(&stHead, 0, sizeof(stHead));
  if (DM_OK != dm_frame_get(pu8Frame, &stHead))
  {
    return DM_OK;
  }
  pu8Pay = pu8Frame + DM_FRAME_HEAD;
  u32PayLen = stHead.u32Len;
  if ((BF_SYNC_RPC_OP_RESP == stHead.u.stNotify.u16TopicID) && (u32PayLen >= 8u))
  {
    size_t uJLen = (size_t)(u32PayLen - 8u);
    size_t uCp = (uJLen < (sizeof(g_stPeerCap.acLastJson) - 1u))
                     ? uJLen
                     : (sizeof(g_stPeerCap.acLastJson) - 1u);
    g_stPeerCap.u32Count++;
    g_stPeerCap.iLastRc = (int)(int32)rd_u32_be(pu8Pay + 4u);
    if (uCp > 0u)
    {
      memcpy(g_stPeerCap.acLastJson, pu8Pay + 8u, uCp);
    }
    g_stPeerCap.acLastJson[uCp] = '\0';
  }
  return DM_OK;
}

static void on_dfx_sink(dm_in dm_log_level_et eLevel, dm_in const char *pcLine, dm_io void *pvU)
{
  dfx_cap_st *pstC = (dfx_cap_st *)pvU;
  (void)eLevel;
  if ((NULL == pstC) || (NULL == pcLine))
  {
    return;
  }
  pstC->u32Total++;
  if (NULL != strstr(pcLine, "WS_HELLO_AUTH_FAIL"))
  {
    pstC->u32WsFail++;
  }
  if (NULL != strstr(pcLine, "WS_ROLE_ESCALATION_DENY"))
  {
    pstC->u32WsEsc++;
  }
  if (('\0' != pstC->acSecret1[0]) && (NULL != strstr(pcLine, pstC->acSecret1)))
  {
    pstC->u32SecretLeaks++;
  }
  if (('\0' != pstC->acSecret2[0]) && (NULL != strstr(pcLine, pstC->acSecret2)))
  {
    pstC->u32SecretLeaks++;
  }
}

static int dummy_ext_ok(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                        dm_in const char *pcReqJson, dm_in size_t uReqLen,
                        dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvDoneUser,
                        dm_io void *pvExtUser)
{
  static const char s_acOk[] = "{\"ok\":true}";
  (void)u32Role;
  (void)u8Flags;
  (void)u32LinkID;
  (void)pcReqJson;
  (void)uReqLen;
  (void)pvExtUser;
  if (NULL != pfDone)
  {
    pfDone(DM_OK, s_acOk, sizeof(s_acOk) - 1u, pvDoneUser);
  }
  return DM_OK;
}

static void free_handle_cb(dm_io dm_handle_st *pstH)
{
  dm_free_tag(pstH);
}

static uint16 alloc_ephemeral_port(void)
{
  dm_tcp_st *pstT = (dm_tcp_st *)dm_calloc_tag(1u, sizeof(*pstT), DM_MEM_TAG_SCENARIO);
  struct sockaddr_in stBind;
  struct sockaddr_storage stGot;
  int iLen = (int)sizeof(stGot);
  uint16 u16Port = 0u;

  if (NULL == pstT)
  {
    return 0u;
  }
  (void)dm_tcp_init(dm_default_loop(), pstT);
  (void)dm_ip4_addr("127.0.0.1", 0, &stBind);
  (void)dm_tcp_bind(pstT, (const struct sockaddr *)&stBind, 0u);
  (void)dm_tcp_getsockname(pstT, (struct sockaddr *)&stGot, &iLen);
  u16Port = ntohs(((const struct sockaddr_in *)&stGot)->sin_port);
  dm_close((dm_handle_st *)pstT, free_handle_cb);
  drain_loop();
  return u16Port;
}

/* ==================== Loopback TCP Client (HTTP Keep-Alive + WS) ==================== */

typedef struct loop_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWr;
  bool_t bConnected;
  bool_t bWriteDone;
  bool_t bEof;
  bool_t bClosed;
  int iErr;
  uint8 au8Buf[16384];
  size_t uLen;
} loop_cli_st;

static void lcli_on_close(dm_io dm_handle_st *pstH)
{
  loop_cli_st *pstC = (loop_cli_st *)pstH->data;
  pstC->bClosed = DM_TRUE;
}

static void lcli_on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uSug;
  pstB->base = (char *)dm_malloc_tag(4096u, DM_MEM_TAG_SCENARIO);
  pstB->len = (NULL != pstB->base) ? 4096u : 0u;
}

static void lcli_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nR, dm_in const dm_buf_st *pstB)
{
  loop_cli_st *pstC = (loop_cli_st *)pstS->data;
  if (nR > 0)
  {
    size_t uAvail = sizeof(pstC->au8Buf) - 1u - pstC->uLen;
    size_t uCp = ((size_t)nR < uAvail) ? (size_t)nR : uAvail;
    if (uCp > 0u)
    {
      memcpy(pstC->au8Buf + pstC->uLen, pstB->base, uCp);
      pstC->uLen += uCp;
      pstC->au8Buf[pstC->uLen] = '\0';
    }
  }
  if (NULL != pstB->base)
  {
    dm_free_tag(pstB->base);
  }
  if (nR < 0)
  {
    pstC->bEof = DM_TRUE;
    if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
    {
      dm_close((dm_handle_st *)&pstC->stTcp, lcli_on_close);
    }
  }
}

static void lcli_on_wr(dm_io dm_write_st *pstW, dm_in int iSt)
{
  loop_cli_st *pstC = container_of(pstW, loop_cli_st, stWr);
  pstC->bWriteDone = DM_TRUE;
  if (0 != iSt)
  {
    pstC->iErr = iSt;
  }
}

static void lcli_on_conn(dm_io dm_connect_st *pstConn, dm_in int iSt)
{
  loop_cli_st *pstC = container_of(pstConn, loop_cli_st, stConn);
  pstC->bConnected = DM_TRUE;
  pstC->iErr = iSt;
  if (0 == iSt)
  {
    (void)dm_read_start((dm_stream_st *)&pstC->stTcp, lcli_on_alloc, lcli_on_read);
  }
}

static int lcli_connect(dm_out loop_cli_st *pstC, dm_in uint16 u16Port)
{
  struct sockaddr_in stAddr;
  int iLim = 0;

  memset(pstC, 0, sizeof(*pstC));
  if (0 != dm_tcp_init(dm_default_loop(), &pstC->stTcp))
  {
    return DM_FAILD;
  }
  pstC->stTcp.data = pstC;
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  if (0 != dm_tcp_connect(&pstC->stConn, &pstC->stTcp, (const struct sockaddr *)&stAddr,
                          lcli_on_conn))
  {
    return DM_FAILD;
  }
  while ((DM_FALSE == pstC->bConnected) && (iLim < 2000))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    iLim++;
  }
  return ((DM_TRUE == pstC->bConnected) && (0 == pstC->iErr)) ? DM_OK : DM_FAILD;
}

static int lcli_send(dm_io loop_cli_st *pstC, dm_in const void *pvData, dm_in size_t uLen)
{
  dm_buf_st stB = dm_buf_init((char *)(uintptr_t)pvData, (unsigned int)uLen);
  int iLim = 0;

  pstC->bWriteDone = DM_FALSE;
  if (0 != dm_write(&pstC->stWr, (dm_stream_st *)&pstC->stTcp, &stB, 1u, lcli_on_wr))
  {
    return DM_FAILD;
  }
  while ((DM_FALSE == pstC->bWriteDone) && (iLim < 2000))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    iLim++;
  }
  return (0 == pstC->iErr) ? DM_OK : DM_FAILD;
}

static void lcli_close(dm_io loop_cli_st *pstC)
{
  int iLim = 0;
  if ((DM_FALSE == pstC->bClosed) && !dm_is_closing((dm_handle_st *)&pstC->stTcp))
  {
    dm_close((dm_handle_st *)&pstC->stTcp, lcli_on_close);
  }
  while ((DM_FALSE == pstC->bClosed) && (iLim < 1000))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    iLim++;
  }
  drain_loop();
}

static bool_t http_parse_one_resp(dm_io loop_cli_st *pstC, dm_out int *piStatus, dm_out char *pcBody,
                                  dm_in size_t uBodyCap)
{
  const char *pcEnd = NULL;
  const char *pcCl = NULL;
  size_t uHdrLen = 0u;
  size_t uCl = 0u;
  size_t uTot = 0u;
  int iLim = 0;

  while (iLim < 4000)
  {
    pcEnd = strstr((const char *)pstC->au8Buf, "\r\n\r\n");
    if (NULL != pcEnd)
    {
      uHdrLen = (size_t)(pcEnd - (const char *)pstC->au8Buf) + 4u;
      pcCl = strstr((const char *)pstC->au8Buf, "Content-Length:");
      if (NULL == pcCl)
      {
        pcCl = strstr((const char *)pstC->au8Buf, "content-length:");
      }
      uCl = (NULL != pcCl) ? (size_t)strtoull(pcCl + 15u, NULL, 10) : 0u;
      uTot = uHdrLen + uCl;
      if (pstC->uLen >= uTot)
      {
        break;
      }
    }
    if (DM_TRUE == pstC->bEof)
    {
      break;
    }
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    iLim++;
  }
  if (NULL == pcEnd)
  {
    return DM_FALSE;
  }
  *piStatus = 0;
  (void)sscanf((const char *)pstC->au8Buf, "HTTP/1.%*d %d", piStatus);
  {
    size_t uAvail = (pstC->uLen > uHdrLen) ? (pstC->uLen - uHdrLen) : 0u;
    size_t uTake = (uCl > 0u && uCl <= uAvail) ? uCl : uAvail;
    size_t uCp = (uTake < (uBodyCap - 1u)) ? uTake : (uBodyCap - 1u);
    if (uCp > 0u)
    {
      memcpy(pcBody, pstC->au8Buf + uHdrLen, uCp);
    }
    pcBody[uCp] = '\0';
    uTot = (uHdrLen + uTake <= pstC->uLen) ? (uHdrLen + uTake) : pstC->uLen;
    if (pstC->uLen > uTot)
    {
      memmove(pstC->au8Buf, pstC->au8Buf + uTot, pstC->uLen - uTot);
      pstC->uLen -= uTot;
    }
    else
    {
      pstC->uLen = 0u;
    }
    pstC->au8Buf[pstC->uLen] = '\0';
  }
  return DM_TRUE;
}

static bool_t http_do_req_on_cli(dm_io loop_cli_st *pstC, dm_in const char *pcMethod,
                                 dm_in const char *pcPath, dm_in const char *pcExtraHdrs,
                                 dm_in const char *pcBody, dm_in bool_t bKeepAlive,
                                 dm_out int *piStatus, dm_out char *pcRespBody,
                                 dm_in size_t uRespCap)
{
  char acReq[4096];
  size_t uBLen = (NULL != pcBody) ? strlen(pcBody) : 0u;
  int iN = snprintf(acReq, sizeof(acReq),
                    "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nContent-Type: application/json\r\n"
                    "Content-Length: %llu\r\nConnection: %s\r\n%s\r\n%s",
                    pcMethod, pcPath, (unsigned)g_u16HttpPort, (unsigned long long)uBLen,
                    (DM_TRUE == bKeepAlive) ? "keep-alive" : "close",
                    (NULL != pcExtraHdrs) ? pcExtraHdrs : "", (NULL != pcBody) ? pcBody : "");
  if ((iN <= 0) || ((size_t)iN >= sizeof(acReq)))
  {
    return DM_FALSE;
  }
  if (DM_OK != lcli_send(pstC, acReq, (size_t)iN))
  {
    return DM_FALSE;
  }
  return http_parse_one_resp(pstC, piStatus, pcRespBody, uRespCap);
}

static bool_t http_post_rpc(dm_in const char *pcPath, dm_in const char *pcTokOpt,
                            dm_in const char *pcBody, dm_out int *piStatus, dm_out char *pcResp,
                            dm_in size_t uRespCap)
{
  loop_cli_st stC;
  char acHdr[256] = "";
  bool_t bOk = DM_FALSE;

  if (DM_OK != lcli_connect(&stC, g_u16HttpPort))
  {
    return DM_FALSE;
  }
  if ((NULL != pcTokOpt) && ('\0' != pcTokOpt[0]))
  {
    (void)snprintf(acHdr, sizeof(acHdr), "Authorization: Bearer %s\r\n", pcTokOpt);
  }
  bOk = http_do_req_on_cli(&stC, "POST", pcPath, acHdr, pcBody, DM_FALSE, piStatus, pcResp,
                           uRespCap);
  lcli_close(&stC);
  return bOk;
}

static bool_t ws_handshake(dm_out loop_cli_st *pstC)
{
  static const char s_acReq[] =
      "GET /ws HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
  const char *pcEnd = NULL;
  int iLim = 0;

  if (DM_OK != lcli_connect(pstC, g_u16HttpPort))
  {
    return DM_FALSE;
  }
  if (DM_OK != lcli_send(pstC, s_acReq, sizeof(s_acReq) - 1u))
  {
    lcli_close(pstC);
    return DM_FALSE;
  }
  while ((DM_FALSE == pstC->bEof) && (iLim < 2000))
  {
    pcEnd = strstr((const char *)pstC->au8Buf, "\r\n\r\n");
    if (NULL != pcEnd)
    {
      break;
    }
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    iLim++;
  }
  if ((NULL == pcEnd) || (NULL == strstr((const char *)pstC->au8Buf, " 101 ")))
  {
    lcli_close(pstC);
    return DM_FALSE;
  }
  {
    size_t uHdr = (size_t)(pcEnd - (const char *)pstC->au8Buf) + 4u;
    if (pstC->uLen > uHdr)
    {
      memmove(pstC->au8Buf, pstC->au8Buf + uHdr, pstC->uLen - uHdr);
      pstC->uLen -= uHdr;
    }
    else
    {
      pstC->uLen = 0u;
    }
  }
  return DM_TRUE;
}

static bool_t ws_send_text_masked(dm_io loop_cli_st *pstC, dm_in const char *pcText)
{
  uint8 au8Frame[2048];
  size_t uLen = strlen(pcText);
  size_t uOff = 0u;
  uint8 au8Mask[4] = {0x37u, 0xFAu, 0x21u, 0x3Du};
  size_t uI = 0u;

  if ((uLen + 10u) > sizeof(au8Frame))
  {
    return DM_FALSE;
  }
  au8Frame[uOff++] = 0x81u;
  if (uLen < 126u)
  {
    au8Frame[uOff++] = (uint8)(0x80u | uLen);
  }
  else
  {
    au8Frame[uOff++] = (uint8)(0x80u | 126u);
    au8Frame[uOff++] = (uint8)((uLen >> 8u) & 0xFFu);
    au8Frame[uOff++] = (uint8)(uLen & 0xFFu);
  }
  memcpy(au8Frame + uOff, au8Mask, 4u);
  uOff += 4u;
  for (uI = 0u; uI < uLen; uI++)
  {
    au8Frame[uOff + uI] = (uint8)pcText[uI] ^ au8Mask[uI & 3u];
  }
  return (DM_OK == lcli_send(pstC, au8Frame, uOff + uLen)) ? DM_TRUE : DM_FALSE;
}

static bool_t ws_recv_text(dm_io loop_cli_st *pstC, dm_out char *pcOut, dm_in size_t uOutCap)
{
  int iLim = 0;
  pcOut[0] = '\0';
  while (iLim < 3000)
  {
    if (pstC->uLen >= 2u)
    {
      uint8 u8Op = (uint8)(pstC->au8Buf[0] & 0x0Fu);
      uint64 u64PLen = (uint64)(pstC->au8Buf[1] & 0x7Fu);
      size_t uOff = 2u;
      if (126u == u64PLen)
      {
        if (pstC->uLen < 4u)
        {
          goto pump;
        }
        u64PLen = ((uint64)pstC->au8Buf[2] << 8u) | (uint64)pstC->au8Buf[3];
        uOff = 4u;
      }
      if (pstC->uLen >= (uOff + (size_t)u64PLen))
      {
        size_t uTot = uOff + (size_t)u64PLen;
        if (1u == u8Op)
        {
          size_t uCp = ((size_t)u64PLen < (uOutCap - 1u)) ? (size_t)u64PLen : (uOutCap - 1u);
          memcpy(pcOut, pstC->au8Buf + uOff, uCp);
          pcOut[uCp] = '\0';
        }
        if (pstC->uLen > uTot)
        {
          memmove(pstC->au8Buf, pstC->au8Buf + uTot, pstC->uLen - uTot);
          pstC->uLen -= uTot;
        }
        else
        {
          pstC->uLen = 0u;
        }
        if (1u == u8Op)
        {
          return DM_TRUE;
        }
        continue;
      }
    }
    if (DM_TRUE == pstC->bEof)
    {
      return DM_FALSE;
    }
  pump:
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    iLim++;
  }
  return DM_FALSE;
}

static bool_t ws_wait_eof(dm_io loop_cli_st *pstC)
{
  int iLim = 0;
  while ((DM_FALSE == pstC->bEof) && (iLim < 2000))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    iLim++;
  }
  return pstC->bEof;
}

/* ==================== TC-BE01-01..16 ==================== */

static int tc_be01_01_classifier_and_role_parse(void)
{
  dm_http_req_st stReq;
  dm_http_hdr_kv_st astHdrs[2];
  bool_t bHasHdr = DM_TRUE;

  T_EQ(bf__rpc_classify_auth_token(LOCAL_TOK), BF_RPC_TOK_LOCAL);
  T_EQ(bf__rpc_classify_auth_token(g_acMobileTok), BF_RPC_TOK_MOBILE);
  T_EQ(bf__rpc_classify_auth_token("wrong_token"), BF_RPC_TOK_NONE);
  T_EQ(bf__rpc_classify_auth_token(""), BF_RPC_TOK_NONE);

  T_EQ(bf__ws_parse_role(NULL), DM_ROLE_UI);
  T_EQ(bf__ws_parse_role(""), DM_ROLE_UI);
  T_EQ(bf__ws_parse_role("ui"), DM_ROLE_UI);
  T_EQ(bf__ws_parse_role("mobile"), DM_ROLE_MOBILE);
  T_EQ(bf__ws_parse_role("shell"), DM_ROLE_SHELL);
  T_EQ(bf__ws_parse_role("cli"), DM_ROLE_CLI);
  T_EQ(bf__ws_parse_role("diag"), DM_ROLE_DIAG);
  T_EQ(bf__ws_parse_role("peer"), DM_ROLE_PEER);
  T_EQ(bf__ws_parse_role("admin"), 0u);
  T_EQ(bf__ws_parse_role("root"), 0u);

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcPath = "/rpc";
  T_EQ(bf__rpc_http_classify_req(&stReq, &bHasHdr), BF_RPC_TOK_NONE);
  T_EQ(bHasHdr, DM_FALSE);

  stReq.pcAuthHeader = "Basic dXNlcjpwYXNz";
  T_EQ(bf__rpc_http_classify_req(&stReq, &bHasHdr), BF_RPC_TOK_NONE);
  T_EQ(bHasHdr, DM_TRUE);

  stReq.pcAuthHeader = "Bearer ";
  T_EQ(bf__rpc_http_classify_req(&stReq, &bHasHdr), BF_RPC_TOK_NONE);
  T_EQ(bHasHdr, DM_TRUE);

  stReq.pcAuthHeader = "Bearer " LOCAL_TOK;
  memset(astHdrs, 0, sizeof(astHdrs));
  astHdrs[0].pcName = "X-BotFlow-Token";
  astHdrs[0].pcValue = g_acMobileTok;
  stReq.pastHeaders = astHdrs;
  stReq.u32HeaderCount = 1u;
  T_EQ(bf__rpc_http_classify_req(&stReq, &bHasHdr), BF_RPC_TOK_NONE);
  T_EQ(bHasHdr, DM_TRUE);

  astHdrs[0].pcValue = LOCAL_TOK;
  T_EQ(bf__rpc_http_classify_req(&stReq, &bHasHdr), BF_RPC_TOK_LOCAL);
  T_EQ(bHasHdr, DM_TRUE);
  return 0;
}

static int tc_be01_02_conn_bind_full_table_fail_closed(void)
{
  uint32 u32I = 0u;
  bf__rpc_conn_auth_st *pstSlot0 = NULL;

  memset(g_stLocalRpc.astConnAuth, 0, sizeof(g_stLocalRpc.astConnAuth));
  for (u32I = 0u; u32I < BF_RPC_CONN_AUTH_CAP; u32I++)
  {
    uint32 u32R = (0u == u32I) ? DM_ROLE_UI : DM_ROLE_MOBILE;
    T_EQ(bf__rpc_conn_bind((dm_conn_id_t)(1001u + u32I), u32R), DM_TRUE);
  }
  /* 129th bind MUST fail closed without overwriting slot 0 */
  T_EQ(bf__rpc_conn_bind(99999u, DM_ROLE_MOBILE), DM_FALSE);
  T_CHK(NULL == bf__rpc_conn_find(99999u));
  pstSlot0 = bf__rpc_conn_find(1001u);
  T_CHK(NULL != pstSlot0);
  T_EQ(pstSlot0->u32BoundRole, DM_ROLE_UI);

  bf__rpc_conn_close_notify(1002u);
  T_EQ(bf__rpc_conn_bind(99999u, DM_ROLE_MOBILE), DM_TRUE);
  memset(g_stLocalRpc.astConnAuth, 0, sizeof(g_stLocalRpc.astConnAuth));
  return 0;
}

static int tc_be01_03_http_mobile_allowed_rpcs(void)
{
  static const char *s_apcBodies[] = {
      "{\"id\":1,\"method\":\"chat.snapshot\",\"params\":{}}",
      "{\"id\":2,\"method\":\"acct.provider.list\",\"params\":{}}",
      "{\"id\":3,\"method\":\"tool.attachment.policy_get\",\"params\":{}}",
      "{\"id\":4,\"method\":\"tool.plugin.list\",\"params\":{}}",
      "{\"id\":5,\"method\":\"tool.host.assets.scan\",\"params\":{\"kind\":\"all\"}}",
      "{\"id\":6,\"method\":\"dev.remote_control.policy\",\"params\":{\"action\":\"get\"}}"};
  size_t uI = 0u;

  for (uI = 0u; uI < (sizeof(s_apcBodies) / sizeof(s_apcBodies[0])); uI++)
  {
    int iSt = 0;
    char acResp[8192];
    T_CHK(DM_TRUE ==
          http_post_rpc("/rpc", g_acMobileTok, s_apcBodies[uI], &iSt, acResp, sizeof(acResp)));
    T_EQ(iSt, 200);
    if (NULL == strstr(acResp, "\"ok\":true"))
    {
      (void)fprintf(stderr, "  [TC-03 detail] idx=%zu resp=%s\n", uI, acResp);
      return 1;
    }
  }
  return 0;
}

static int tc_be01_04_http_mobile_tier3_denied(void)
{
  typedef struct deny_case
  {
    const char *pcPath;
    const char *pcBody;
  } deny_case_st;
  static const deny_case_st s_astCases[] = {
      {"/rpc", "{\"id\":1,\"method\":\"tool.cu.lease.release\",\"params\":{\"force\":true}}"},
      {"/rpc", "{\"id\":2,\"method\":\"chat.bot.extra_dirs.set\",\"params\":{\"bot_id\":1}}"},
      {"/rpc/sensitive",
       "{\"id\":3,\"method\":\"acct.provider.upsert\",\"params\":{\"vendor\":\"openai\"}}"},
      {"/rpc/sensitive",
       "{\"id\":4,\"method\":\"acct.proxy.set\",\"params\":{\"url\":\"http://1.2.3.4\"}}"},
      {"/rpc/sensitive", "{\"id\":5,\"method\":\"tool.browser.autofill\",\"params\":{}}"},
      {"/rpc/sensitive",
       "{\"id\":6,\"method\":\"dev.cluster.enroll\",\"params\":{\"action\":\"issue_qr\"}}"},
      {"/rpc/sensitive", "{\"id\":7,\"method\":\"proxy.upstream.upsert\",\"params\":{}}"},
      {"/rpc", "{\"id\":8,\"method\":\"dev.tool.exec\",\"params\":{}}"}};
  size_t uI = 0u;

  for (uI = 0u; uI < (sizeof(s_astCases) / sizeof(s_astCases[0])); uI++)
  {
    int iSt = 0;
    char acResp[4096];
    T_CHK(DM_TRUE == http_post_rpc(s_astCases[uI].pcPath, g_acMobileTok, s_astCases[uI].pcBody,
                                   &iSt, acResp, sizeof(acResp)));
    T_CHK((200 == iSt) || (403 == iSt));
    T_CHK(NULL != strstr(acResp, "\"ok\":false"));
    T_CHK(NULL != strstr(acResp, "-100008"));
  }
  return 0;
}

static int tc_be01_05_diag_harness_policy(void)
{
  int iSt = 0;
  char acResp[8192];
  dm_json_doc_t *pstDoc = NULL;
  int iErr = DM_OK;
  rpc_cap_st stCap;

  /* Direct handler check for custom_path and custom_paths rejection */
  {
    const char *pcJ1 = "{\"vendor\":\"claude\",\"custom_path\":\"/tmp/evil\"}";
    const char *pcJ2 = "{\"custom_paths\":{\"claude\":\"/tmp/evil\"}}";
    pstDoc = dm_json_read(pcJ1, strlen(pcJ1), 4096u, &iErr);
    T_CHK(NULL != pstDoc);
    memset(&stCap, 0, sizeof(stCap));
    T_EQ(bf__rpc_handle_tool_diag_harness(DM_ROLE_MOBILE, dm_json_doc_root(pstDoc), on_rpc_done,
                                          &stCap),
         DM_PERM);
    dm_json_doc_free(pstDoc);

    pstDoc = dm_json_read(pcJ2, strlen(pcJ2), 4096u, &iErr);
    T_CHK(NULL != pstDoc);
    memset(&stCap, 0, sizeof(stCap));
    T_EQ(bf__rpc_handle_tool_diag_harness(DM_ROLE_MOBILE, dm_json_doc_root(pstDoc), on_rpc_done,
                                          &stCap),
         DM_PERM);
    dm_json_doc_free(pstDoc);
  }

  /* HTTP path: custom_path MUST return DM_PERM */
  T_CHK(DM_TRUE == http_post_rpc("/rpc", g_acMobileTok,
                                 "{\"id\":1,\"method\":\"tool.diag.harness\",\"params\":"
                                 "{\"vendor\":\"claude\",\"custom_path\":\"/tmp/evil\"}}",
                                 &iSt, acResp, sizeof(acResp)));
  T_CHK(NULL != strstr(acResp, "-100008"));

  /* HTTP path: read-only diag.harness with mobile token */
  T_CHK(DM_TRUE == http_post_rpc("/rpc", g_acMobileTok,
                                 "{\"id\":2,\"method\":\"tool.diag.harness\",\"params\":{}}", &iSt,
                                 acResp, sizeof(acResp)));
  T_EQ(iSt, 200);
  if (NULL == strstr(acResp, "\"ok\":true"))
  {
    (void)fprintf(stderr, "  [TC-05 detail] readonly 5712 resp=%s\n", acResp);
    return 1;
  }
  return 0;
}

static int tc_be01_06_enroll_join_qr_and_logout(void)
{
  char acTempTok[128] = "";
  char acTempDev[64] = "";
  int iSt = 0;
  char acResp[4096];

  /* Issue ephemeral mobile token, verify logout revokes it -> next HTTP call returns 401 */
  T_EQ(bf_cluster_session_token_issue("dev_mob_logout", "MobLogout", BF_ROLE_TIER_CONTROL_ONLY,
                                      acTempTok, sizeof(acTempTok), acTempDev, sizeof(acTempDev)),
       DM_OK);
  T_CHK(DM_TRUE == http_post_rpc("/rpc/sensitive", acTempTok,
                                 "{\"id\":1,\"method\":\"dev.cluster.enroll\","
                                 "\"params\":{\"action\":\"logout\"}}",
                                 &iSt, acResp, sizeof(acResp)));
  T_EQ(iSt, 200);
  T_CHK(NULL != strstr(acResp, "\"revoked\":true"));

  T_CHK(DM_TRUE == http_post_rpc("/rpc", acTempTok,
                                 "{\"id\":2,\"method\":\"chat.snapshot\",\"params\":{}}", &iSt,
                                 acResp, sizeof(acResp)));
  T_EQ(iSt, 401);

  /* Pre-auth join_qr without Bearer header is handled by pre-auth enroll special route */
  {
    char acLoginBuf[256];
    bf_cluster_qr_st stQr;
    char acBody[1024];
    (void)snprintf(
        acLoginBuf, sizeof(acLoginBuf),
        "{\"action\":\"login\",\"account_name\":\"bf638_owner\",\"passphrase\":\"Pass#6380\"}");
    T_EQ(bf_cluster_enroll_rpc(DM_FRAME_F_SENSITIVE, acLoginBuf, strlen(acLoginBuf), NULL), DM_OK);
    memset(&stQr, 0, sizeof(stQr));
    T_EQ(bf_cluster_issue_qr(&stQr), DM_OK);
    (void)snprintf(acBody, sizeof(acBody),
                   "{\"id\":3,\"method\":\"dev.cluster.enroll\",\"params\":{\"action\":\"join_qr\","
                   "\"qr_uri\":\"%s\",\"device_name\":\"iPadTest\",\"role_tier\":1}}",
                   stQr.acQrUri);
    T_CHK(DM_TRUE == http_post_rpc("/rpc/sensitive", NULL, acBody, &iSt, acResp, sizeof(acResp)));
    T_EQ(iSt, 200);
    T_CHK(NULL != strstr(acResp, "\"session_token\""));
  }
  return 0;
}

static int tc_be01_07_local_ui_token_regression(void)
{
  int iSt = 0;
  char acResp[4096];

  T_CHK(DM_TRUE == http_post_rpc("/rpc", LOCAL_TOK,
                                 "{\"id\":1,\"method\":\"acct.provider.list\",\"params\":{}}", &iSt,
                                 acResp, sizeof(acResp)));
  T_EQ(iSt, 200);
  T_CHK(NULL != strstr(acResp, "\"ok\":true"));

  T_CHK(DM_TRUE == http_post_rpc("/rpc", LOCAL_TOK,
                                 "{\"id\":2,\"method\":\"dev.remote_control.policy\","
                                 "\"params\":{\"action\":\"set\",\"allow_desktop_takeover\":false}}",
                                 &iSt, acResp, sizeof(acResp)));
  T_EQ(iSt, 200);
  T_CHK(NULL != strstr(acResp, "\"ok\":true"));

  T_CHK(DM_TRUE == http_post_rpc("/rpc", LOCAL_TOK,
                                 "{\"id\":3,\"method\":\"tool.cu.lease.release\","
                                 "\"params\":{\"force\":false}}",
                                 &iSt, acResp, sizeof(acResp)));
  T_EQ(iSt, 200);
  T_CHK(NULL != strstr(acResp, "\"ok\":true"));
  return 0;
}

static int tc_be01_08_ws_mobile_clamp_and_deny(void)
{
  loop_cli_st stWs;
  char acSend[512];
  char acRecv[4096];

  T_CHK(DM_TRUE == ws_handshake(&stWs));
  (void)snprintf(acSend, sizeof(acSend),
                 "{\"id\":1,\"method\":\"dm.hello\",\"params\":{\"role\":\"ui\","
                 "\"device_form_factor\":\"tablet\",\"role_tier\":1,\"token\":\"%s\"}}",
                 g_acMobileTok);
  T_CHK(DM_TRUE == ws_send_text_masked(&stWs, acSend));
  T_CHK(DM_TRUE == ws_recv_text(&stWs, acRecv, sizeof(acRecv)));
  T_CHK(NULL != strstr(acRecv, "\"ok\":true"));
  T_CHK(NULL != strstr(acRecv, "\"bound_role\":\"mobile\""));

  /* Same WS calling 5665 & 5925 MUST be denied with DM_PERM */
  T_CHK(DM_TRUE ==
        ws_send_text_masked(&stWs, "{\"id\":2,\"method\":\"tool.cu.lease.release\","
                                   "\"params\":{\"force\":true}}"));
  T_CHK(DM_TRUE == ws_recv_text(&stWs, acRecv, sizeof(acRecv)));
  T_CHK(NULL != strstr(acRecv, "-100008"));

  T_CHK(DM_TRUE ==
        ws_send_text_masked(&stWs, "{\"id\":3,\"method\":\"chat.bot.extra_dirs.set\","
                                   "\"params\":{\"bot_id\":1,\"dirs\":[\"/tmp\"]}}"));
  T_CHK(DM_TRUE == ws_recv_text(&stWs, acRecv, sizeof(acRecv)));
  T_CHK(NULL != strstr(acRecv, "-100008"));

  lcli_close(&stWs);
  return 0;
}

static int tc_be01_09_ws_escalation_and_rehello_kick(void)
{
  static const char *s_apcBadRoles[] = {"shell", "cli", "admin"};
  size_t uI = 0u;
  loop_cli_st stWs;
  char acSend[512];
  char acRecv[4096];

  for (uI = 0u; uI < (sizeof(s_apcBadRoles) / sizeof(s_apcBadRoles[0])); uI++)
  {
    T_CHK(DM_TRUE == ws_handshake(&stWs));
    (void)snprintf(acSend, sizeof(acSend),
                   "{\"id\":1,\"method\":\"dm.hello\",\"params\":{\"role\":\"%s\",\"token\":\"%s\"}}",
                   s_apcBadRoles[uI], g_acMobileTok);
    T_CHK(DM_TRUE == ws_send_text_masked(&stWs, acSend));
    T_CHK(DM_TRUE == ws_recv_text(&stWs, acRecv, sizeof(acRecv)));
    T_CHK(NULL != strstr(acRecv, "\"ok\":false"));
    T_CHK(DM_TRUE == ws_wait_eof(&stWs));
    lcli_close(&stWs);
  }

  /* Second dm.hello {role:"ui"} on already-authed mobile WS MUST reject and close */
  T_CHK(DM_TRUE == ws_handshake(&stWs));
  (void)snprintf(acSend, sizeof(acSend),
                 "{\"id\":1,\"method\":\"dm.hello\",\"params\":{\"role\":\"mobile\","
                 "\"token\":\"%s\"}}",
                 g_acMobileTok);
  T_CHK(DM_TRUE == ws_send_text_masked(&stWs, acSend));
  T_CHK(DM_TRUE == ws_recv_text(&stWs, acRecv, sizeof(acRecv)));
  T_CHK(NULL != strstr(acRecv, "\"bound_role\":\"mobile\""));

  (void)snprintf(acSend, sizeof(acSend),
                 "{\"id\":2,\"method\":\"dm.hello\",\"params\":{\"role\":\"ui\",\"token\":\"%s\"}}",
                 LOCAL_TOK);
  T_CHK(DM_TRUE == ws_send_text_masked(&stWs, acSend));
  T_CHK(DM_TRUE == ws_recv_text(&stWs, acRecv, sizeof(acRecv)));
  T_CHK(NULL != strstr(acRecv, "-100008"));
  T_CHK(DM_TRUE == ws_wait_eof(&stWs));
  lcli_close(&stWs);
  return 0;
}

static int tc_be01_10_plugin_ticket_and_direct_http(void)
{
  char acPlugDir[448];
  char acManifest[512];
  char acIndex[512];
  char acResp[4096];
  char acTicket[96] = "";
  int iSt = 0;
  loop_cli_st stC;
  char acHdr[256];
  char acPath[256];
  dm_json_doc_t *pstDoc = NULL;
  int iErr = DM_OK;
  const char *pcManJson = "{\"id\":\"demo-p\",\"name\":\"Demo\",\"version\":\"1.0.0\","
                          "\"mode\":\"static\",\"entry\":\"index.html\",\"trusted\":true}";

  (void)snprintf(acPlugDir, sizeof(acPlugDir), "%s/builtin_plugins/demo-p", g_acTmpRoot);
  (void)dm_fs_mkdir_p(acPlugDir, 0700);
  (void)snprintf(acManifest, sizeof(acManifest), "%s/manifest.json", acPlugDir);
  (void)snprintf(acIndex, sizeof(acIndex), "%s/index.html", acPlugDir);
  T_EQ(dm_fs_write_atomic(acManifest, pcManJson, strlen(pcManJson), 0600), DM_OK);
  T_EQ(dm_fs_write_atomic(acIndex, "<html>ok</html>", 15u, 0600), DM_OK);

  /* 5730 list + 5732 ticket via mobile Bearer */
  T_CHK(DM_TRUE == http_post_rpc("/rpc", g_acMobileTok,
                                 "{\"id\":1,\"method\":\"tool.plugin.list\","
                                 "\"params\":{\"refresh\":true}}",
                                 &iSt, acResp, sizeof(acResp)));
  T_EQ(iSt, 200);
  T_CHK(DM_TRUE == http_post_rpc("/rpc", g_acMobileTok,
                                 "{\"id\":2,\"method\":\"tool.plugin.launch\","
                                 "\"params\":{\"plugin_id\":\"demo-p\"}}",
                                 &iSt, acResp, sizeof(acResp)));
  T_EQ(iSt, 200);
  pstDoc = dm_json_read(acResp, strlen(acResp), 16384u, &iErr);
  T_CHK(NULL != pstDoc);
  bf_str_copy(acTicket, sizeof(acTicket),
              dm_json_str(dm_json_doc_root(pstDoc), "/result/proxy_ticket", ""));
  dm_json_doc_free(pstDoc);
  T_CHK('\0' != acTicket[0]);

  /* GET /plugin/<ticket>/demo-p/index.html -> 200 */
  T_EQ(lcli_connect(&stC, g_u16HttpPort), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "/plugin/%s/demo-p/index.html", acTicket);
  T_CHK(DM_TRUE == http_do_req_on_cli(&stC, "GET", acPath, "", "", DM_FALSE, &iSt, acResp,
                                      sizeof(acResp)));
  lcli_close(&stC);
  T_EQ(iSt, 200);

  /* GET /plugin/direct/demo-p/index.html with mobile Bearer -> 200 */
  T_EQ(lcli_connect(&stC, g_u16HttpPort), DM_OK);
  (void)snprintf(acHdr, sizeof(acHdr), "Authorization: Bearer %s\r\n", g_acMobileTok);
  T_CHK(DM_TRUE == http_do_req_on_cli(&stC, "GET", "/plugin/direct/demo-p/index.html", acHdr, "",
                                      DM_FALSE, &iSt, acResp, sizeof(acResp)));
  lcli_close(&stC);
  T_EQ(iSt, 200);
  return 0;
}

static int tc_be01_11_f01_peer_proxy_and_6415(void)
{
  rpc_cap_st stCap;
  bf_cluster_remote_ctrl_resp_st stRc;

  memset(&stRc, 0, sizeof(stRc));
  T_EQ(bf_cluster_remote_control_policy(DM_ROLE_UI, "set", DM_FALSE, &stRc), DM_OK);

  /* MOBILE 6415 set with target_device_id + disconnect_all blocked BEFORE proxy */
  run_rpc(DM_ROLE_MOBILE, 0u, BF_RPC_DEV_REMOTE_CONTROL_POLICY,
          "{\"action\":\"set\",\"target_device_id\":\"peer_b\",\"allow_desktop_takeover\":true}",
          &stCap);
  T_EQ(stCap.iRc, DM_PERM);

  run_rpc(DM_ROLE_MOBILE, 0u, BF_RPC_DEV_REMOTE_CONTROL_POLICY, "{\"action\":\"disconnect_all\"}",
          &stCap);
  T_EQ(stCap.iRc, DM_PERM);

  /* Peer-proxy inbound 5633 & 5664 with channel_kind="local" MUST return DM_PERM when disabled */
  memset(&g_stPeerCap, 0, sizeof(g_stPeerCap));
  bf_api_local_rpc_on_peer_req("peer_a", 701u, BF_RPC_TOOL_TERM_OPEN, 0u, "{}", 2u, NULL);
  T_EQ(g_stPeerCap.u32Count, 1u);
  T_EQ(g_stPeerCap.iLastRc, DM_PERM);

  memset(&g_stPeerCap, 0, sizeof(g_stPeerCap));
  {
    static const char s_acCuLocal[] =
        "{\"action\":\"click\",\"channel_kind\":\"local\",\"x\":10,\"y\":10}";
    bf_api_local_rpc_on_peer_req("peer_a", 702u, BF_RPC_TOOL_CU_ACTION, 0u, s_acCuLocal,
                                 sizeof(s_acCuLocal) - 1u, NULL);
  }
  T_EQ(g_stPeerCap.u32Count, 1u);
  T_EQ(g_stPeerCap.iLastRc, DM_PERM);
  return 0;
}

static int tc_be01_12_f02_aud15_emergency_stop_immutable(void)
{
  bf_cluster_remote_ctrl_resp_st stRc;
  bf_cua_lease_st stLease;
  rpc_cap_st stCap;
  dm_json_doc_t *pstDoc = NULL;
  int iErr = DM_OK;

  memset(&stRc, 0, sizeof(stRc));
  T_EQ(bf_cluster_remote_control_policy(DM_ROLE_UI, "set", DM_TRUE, &stRc), DM_OK);

  /* Local UI triggers AUD-15 force=true -> sets bTakeoverPaused = DM_TRUE */
  run_rpc(DM_ROLE_UI, 0u, BF_RPC_TOOL_CU_LEASE_RELEASE, "{\"force\":true}", &stCap);
  T_EQ(stCap.iRc, DM_OK);
  memset(&stLease, 0, sizeof(stLease));
  (void)bf_biz_tool_cua_lease_status(bf_now_utc_ms(), &stLease);
  T_EQ(stLease.bTakeoverPaused, DM_TRUE);

  /* Direct handler check + full dispatch check for MOBILE stream_start & click */
  pstDoc = dm_json_read("{\"action\":\"stream_start\"}", 25u, 4096u, &iErr);
  T_CHK(NULL != pstDoc);
  memset(&stCap, 0, sizeof(stCap));
  T_EQ(bf__rpc_handle_cua_action(DM_ROLE_MOBILE, dm_json_doc_root(pstDoc), on_rpc_done, &stCap),
       DM_PERM);
  dm_json_doc_free(pstDoc);

  pstDoc = dm_json_read("{\"action\":\"click\",\"channel_kind\":\"local\"}", 41u, 4096u, &iErr);
  T_CHK(NULL != pstDoc);
  memset(&stCap, 0, sizeof(stCap));
  T_EQ(bf__rpc_handle_cua_action(DM_ROLE_MOBILE, dm_json_doc_root(pstDoc), on_rpc_done, &stCap),
       DM_PERM);
  dm_json_doc_free(pstDoc);

  /* Peer-proxy inbound 5664 stream_start MUST ALSO reject while paused */
  memset(&g_stPeerCap, 0, sizeof(g_stPeerCap));
  bf_api_local_rpc_on_peer_req("peer_a", 703u, BF_RPC_TOOL_CU_ACTION, 0u,
                               "{\"action\":\"stream_start\"}", 25u, NULL);
  T_EQ(g_stPeerCap.u32Count, 1u);
  T_EQ(g_stPeerCap.iLastRc, DM_PERM);

  /* bTakeoverPaused MUST STILL be DM_TRUE */
  memset(&stLease, 0, sizeof(stLease));
  (void)bf_biz_tool_cua_lease_status(bf_now_utc_ms(), &stLease);
  T_EQ(stLease.bTakeoverPaused, DM_TRUE);

  /* Only local DM_ROLE_UI stream_start can clear bTakeoverPaused */
  run_rpc(DM_ROLE_UI, 0u, BF_RPC_TOOL_CU_ACTION, "{\"action\":\"stream_start\"}", &stCap);
  memset(&stLease, 0, sizeof(stLease));
  (void)bf_biz_tool_cua_lease_status(bf_now_utc_ms(), &stLease);
  T_EQ(stLease.bTakeoverPaused, DM_FALSE);
  bf__rpc_cua_stream_stop_internal(DM_FALSE);
  (void)bf_cluster_remote_control_policy(DM_ROLE_UI, "set", DM_FALSE, &stRc);
  return 0;
}

static int tc_be01_13_f03_git_sandbox_and_patch_paths(void)
{
  char acBody[1024];
  char acWinDir[512];
  size_t uI = 0u;
  rpc_cap_st stCap;
  dm_json_doc_t *pstDoc = NULL;
  int iErr = DM_OK;

  /* Missing proj_id -> DM_PERM */
  pstDoc = dm_json_read("{\"repo_dir\":\"/etc\"}", 19u, 4096u, &iErr);
  T_CHK(NULL != pstDoc);
  memset(&stCap, 0, sizeof(stCap));
  T_EQ(bf__rpc_handle_tool_git(DM_ROLE_MOBILE, BF_RPC_TOOL_GIT_STATUS, dm_json_doc_root(pstDoc),
                               on_rpc_done, &stCap),
       DM_PERM);
  dm_json_doc_free(pstDoc);

  /* Valid proj_id + mismatched repo_dir -> DM_PERM */
  (void)snprintf(acBody, sizeof(acBody), "{\"proj_id\":%lld,\"repo_dir\":\"/etc\"}",
                 (long long)g_i64ProjID);
  pstDoc = dm_json_read(acBody, strlen(acBody), 4096u, &iErr);
  T_CHK(NULL != pstDoc);
  memset(&stCap, 0, sizeof(stCap));
  (void)bf__rpc_handle_tool_git(DM_ROLE_MOBILE, BF_RPC_TOOL_GIT_STATUS, dm_json_doc_root(pstDoc),
                                on_rpc_done, &stCap);
  while (DM_FALSE == stCap.bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  dm_json_doc_free(pstDoc);
  T_EQ(stCap.iRc, DM_PERM);

  /* QA Note 1: Windows backslash + trailing slash + flipped drive-letter case MUST match */
  bf_str_copy(acWinDir, sizeof(acWinDir), g_acGitRepo);
  if ((0 != isalpha((unsigned char)acWinDir[0])) && (':' == acWinDir[1]))
  {
    acWinDir[0] = (0 != isupper((unsigned char)acWinDir[0]))
                      ? (char)tolower((unsigned char)acWinDir[0])
                      : (char)toupper((unsigned char)acWinDir[0]);
  }
  {
    bf_jbuf_st stJ;
    char acNormIn[520];
    bf_str_copy(acNormIn, sizeof(acNormIn), acWinDir);
    for (uI = 0u; '\0' != acNormIn[uI]; uI++)
    {
      if ('/' == acNormIn[uI])
      {
        acNormIn[uI] = '\\';
      }
    }
    if ((strlen(acNormIn) + 2u) < sizeof(acNormIn))
    {
      size_t uL = strlen(acNormIn);
      acNormIn[uL] = '\\';
      acNormIn[uL + 1u] = '\0';
    }
    bf__jbuf_init(&stJ, 256u);
    bf__jbuf_append(&stJ, "{");
    bf__jbuf_kv_i64(&stJ, DM_FALSE, "proj_id", g_i64ProjID);
    bf__jbuf_kv_str(&stJ, DM_TRUE, "repo_dir", acNormIn);
    bf__jbuf_append(&stJ, "}");
    pstDoc = dm_json_read(stJ.pcBuf, stJ.uLen, 4096u, &iErr);
    bf__jbuf_fini(&stJ);
  }
  T_CHK(NULL != pstDoc);
  memset(&stCap, 0, sizeof(stCap));
  (void)bf__rpc_handle_tool_git(DM_ROLE_MOBILE, BF_RPC_TOOL_GIT_STATUS, dm_json_doc_root(pstDoc),
                                on_rpc_done, &stCap);
  while (DM_FALSE == stCap.bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  dm_json_doc_free(pstDoc);
  T_EQ(stCap.iRc, DM_OK);

  /* 5683 stage_hunk unsafe patch targets: .., .git, rename/copy, S5A-F01 modes/bin/ws/-p1 */
  {
    static const char *s_apcBadPatches[] = {
        "--- a/ok.c\\n+++ b/../../evil.c\\n@@ -1 +1 @@\\n-a\\n+b\\n",
        "--- a/ok.c\\n+++ b/.git/config\\n@@ -1 +1 @@\\n-a\\n+b\\n",
        "diff --git a/ok.c b/ok.c\\nrename from ok.c\\nrename to ../../evil.c\\n",
        "diff --git a/ok.c b/ok.c\\ncopy from ok.c\\ncopy to .git/hooks/pre-commit\\n",
        "diff --git a/evil_link b/evil_link\\nnew file mode 120000\\n"
        "--- /dev/null\\n+++ b/evil_link\\n@@ -0,0 +1 @@\\n+../../outside_secret\\n",
        "diff --git a/ok.c b/ok.c\\nold mode 100644\\nnew mode 120000\\n"
        "--- a/ok.c\\n+++ b/ok.c\\n@@ -1 +1 @@\\n-a\\n+../../outside_secret\\n",
        "diff --git a/sub b/sub\\nnew file mode 160000\\n--- /dev/null\\n+++ b/sub\\n",
        "diff --git a/bin.dat b/bin.dat\\nnew file mode 100644\\nGIT binary patch\\n"
        "literal 1\\nIcmZQz0000100001\\n",
        "--- a/ok.c\\n+++  /etc/passwd\\n@@ -1 +1 @@\\n-a\\n+b\\n",
        "--- a/ok.c\\n+++ x/-evil.c\\n@@ -1 +1 @@\\n-a\\n+b\\n"};
    for (uI = 0u; uI < (sizeof(s_apcBadPatches) / sizeof(s_apcBadPatches[0])); uI++)
    {
      (void)snprintf(acBody, sizeof(acBody), "{\"proj_id\":%lld,\"patch\":\"%s\"}",
                     (long long)g_i64ProjID, s_apcBadPatches[uI]);
      pstDoc = dm_json_read(acBody, strlen(acBody), 4096u, &iErr);
      T_CHK(NULL != pstDoc);
      memset(&stCap, 0, sizeof(stCap));
      T_EQ(bf__rpc_handle_tool_git(DM_ROLE_MOBILE, BF_RPC_TOOL_GIT_STAGE_HUNK,
                                   dm_json_doc_root(pstDoc), on_rpc_done, &stCap),
           DM_PERM);
      dm_json_doc_free(pstDoc);
    }
  }

  /* Valid regular-file patch (100644 + a/b/ + /dev/null) MUST pass validator (not DM_PERM) */
  {
    static const char s_acGoodPatch[] =
        "diff --git a/ok.c b/ok.c\\nnew file mode 100644\\n"
        "--- /dev/null\\n+++ b/ok.c\\n@@ -0,0 +1 @@\\n+hello\\n";
    (void)snprintf(acBody, sizeof(acBody), "{\"proj_id\":%lld,\"patch\":\"%s\"}",
                   (long long)g_i64ProjID, s_acGoodPatch);
    pstDoc = dm_json_read(acBody, strlen(acBody), 4096u, &iErr);
    T_CHK(NULL != pstDoc);
    memset(&stCap, 0, sizeof(stCap));
    T_EQ(bf__rpc_handle_tool_git(DM_ROLE_MOBILE, BF_RPC_TOOL_GIT_STAGE_HUNK,
                                 dm_json_doc_root(pstDoc), on_rpc_done, &stCap),
         DM_OK);
    while (DM_FALSE == stCap.bDone)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    dm_json_doc_free(pstDoc);
    T_CHK(DM_PERM != stCap.iRc);
  }

  /* Full dispatch check for 5680 through bf_rpc_server (requires Slice 1 Tier 2 grant) */
  (void)snprintf(acBody, sizeof(acBody), "{\"proj_id\":%lld}", (long long)g_i64ProjID);
  run_rpc(DM_ROLE_MOBILE, 0u, BF_RPC_TOOL_GIT_STATUS, acBody, &stCap);
  T_EQ(stCap.iRc, DM_OK);
  return 0;
}

static int tc_be01_14_f03_proj_copy_workdir_guard(void)
{
  char acBody[512];
  rpc_cap_st stCap;

  /* Direct biz handler verification (independent of Slice 1 meta table):
   * non-empty work_dir -> DM_PERM; omitted work_dir -> DM_OK */
  (void)snprintf(acBody, sizeof(acBody),
                 "{\"src_id\":%lld,\"name\":\"EscCopy\",\"work_dir\":\"/tmp/escape\"}",
                 (long long)g_i64ProjID);
  memset(&stCap, 0, sizeof(stCap));
  T_EQ(bf__rpc_dispatch_biz(DM_ROLE_MOBILE, 0u, BF_RPC_CHAT_PROJ_COPY_TEAM, acBody, strlen(acBody),
                            on_rpc_done, &stCap),
       DM_PERM);
  memset(&stCap, 0, sizeof(stCap));
  T_EQ(bf__rpc_dispatch_biz(DM_ROLE_MOBILE, 0u, BF_RPC_CHAT_PROJ_DEEP_COPY, acBody, strlen(acBody),
                            on_rpc_done, &stCap),
       DM_PERM);

  (void)snprintf(acBody, sizeof(acBody), "{\"src_id\":%lld,\"name\":\"DirectSafeCopy\"}",
                 (long long)g_i64ProjID);
  memset(&stCap, 0, sizeof(stCap));
  T_EQ(bf__rpc_dispatch_biz(DM_ROLE_MOBILE, 0u, BF_RPC_CHAT_PROJ_COPY_TEAM, acBody, strlen(acBody),
                            on_rpc_done, &stCap),
       DM_OK);
  while (DM_FALSE == stCap.bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  T_EQ(stCap.iRc, DM_OK);

  /* Full dispatch check through bf_rpc_server (requires Slice 1 Tier 2 grant) */
  (void)snprintf(acBody, sizeof(acBody),
                 "{\"src_id\":%lld,\"name\":\"EscCopy2\",\"work_dir\":\"/tmp/escape\"}",
                 (long long)g_i64ProjID);
  run_rpc(DM_ROLE_MOBILE, 0u, BF_RPC_CHAT_PROJ_COPY_TEAM, acBody, &stCap);
  T_EQ(stCap.iRc, DM_PERM);
  run_rpc(DM_ROLE_MOBILE, 0u, BF_RPC_CHAT_PROJ_DEEP_COPY, acBody, &stCap);
  T_EQ(stCap.iRc, DM_PERM);

  (void)snprintf(acBody, sizeof(acBody), "{\"src_id\":%lld,\"name\":\"SafeCopy\"}",
                 (long long)g_i64ProjID);
  run_rpc(DM_ROLE_MOBILE, 0u, BF_RPC_CHAT_PROJ_COPY_TEAM, acBody, &stCap);
  T_EQ(stCap.iRc, DM_OK);
  return 0;
}

static int tc_be01_15_f04_http_keepalive_and_conflict(void)
{
  loop_cli_st stC;
  int iSt = 0;
  char acHdr[256];
  char acBody[512];
  char acResp[4096];

  /* 1) Bind keep-alive conn with mobile dm.hello */
  T_EQ(lcli_connect(&stC, g_u16HttpPort), DM_OK);
  (void)snprintf(acHdr, sizeof(acHdr), "Authorization: Bearer %s\r\n", g_acMobileTok);
  (void)snprintf(acBody, sizeof(acBody),
                 "{\"id\":1,\"method\":\"dm.hello\",\"params\":{\"role\":\"mobile\","
                 "\"token\":\"%s\"}}",
                 g_acMobileTok);
  T_CHK(DM_TRUE == http_do_req_on_cli(&stC, "POST", "/rpc/sensitive", acHdr, acBody, DM_TRUE, &iSt,
                                      acResp, sizeof(acResp)));
  T_EQ(iSt, 200);
  T_CHK(NULL != strstr(acResp, "\"bound_role\":\"mobile\""));

  /* 2) Same keep-alive conn + invalid Bearer -> MUST return 401 (0 fallback to bAuthed) */
  T_CHK(DM_TRUE == http_do_req_on_cli(&stC, "POST", "/rpc", "Authorization: Bearer bad_invalid\r\n",
                                      "{\"id\":2,\"method\":\"chat.snapshot\",\"params\":{}}",
                                      DM_TRUE, &iSt, acResp, sizeof(acResp)));
  T_EQ(iSt, 401);

  /* 3) Same keep-alive conn + LOCAL token -> MUST return 403 DM_PERM (MOBILE->UI blocked) */
  (void)snprintf(acHdr, sizeof(acHdr), "Authorization: Bearer %s\r\n", LOCAL_TOK);
  T_CHK(DM_TRUE == http_do_req_on_cli(&stC, "POST", "/rpc", acHdr,
                                      "{\"id\":3,\"method\":\"chat.snapshot\",\"params\":{}}",
                                      DM_FALSE, &iSt, acResp, sizeof(acResp)));
  T_EQ(iSt, 403);
  T_CHK(NULL != strstr(acResp, "-100008"));
  lcli_close(&stC);

  /* 4) Reverse direction: LOCAL keep-alive conn -> switch to MOBILE token -> 403 DM_PERM */
  T_EQ(lcli_connect(&stC, g_u16HttpPort), DM_OK);
  (void)snprintf(acHdr, sizeof(acHdr), "Authorization: Bearer %s\r\n", LOCAL_TOK);
  (void)snprintf(acBody, sizeof(acBody),
                 "{\"id\":1,\"method\":\"dm.hello\",\"params\":{\"role\":\"ui\",\"token\":\"%s\"}}",
                 LOCAL_TOK);
  T_CHK(DM_TRUE == http_do_req_on_cli(&stC, "POST", "/rpc/sensitive", acHdr, acBody, DM_TRUE, &iSt,
                                      acResp, sizeof(acResp)));
  T_EQ(iSt, 200);
  (void)snprintf(acHdr, sizeof(acHdr), "Authorization: Bearer %s\r\n", g_acMobileTok);
  T_CHK(DM_TRUE == http_do_req_on_cli(&stC, "POST", "/rpc", acHdr,
                                      "{\"id\":2,\"method\":\"chat.snapshot\",\"params\":{}}",
                                      DM_FALSE, &iSt, acResp, sizeof(acResp)));
  T_EQ(iSt, 403);
  T_CHK(NULL != strstr(acResp, "-100008"));
  lcli_close(&stC);

  /* 5) dm.hello Header=LOCAL + Body=MOBILE -> MUST return 403 DM_PERM */
  (void)snprintf(acBody, sizeof(acBody),
                 "{\"id\":1,\"method\":\"dm.hello\",\"params\":{\"role\":\"ui\",\"token\":\"%s\"}}",
                 g_acMobileTok);
  T_CHK(DM_TRUE == http_post_rpc("/rpc/sensitive", LOCAL_TOK, acBody, &iSt, acResp, sizeof(acResp)));
  T_EQ(iSt, 403);
  T_CHK(NULL != strstr(acResp, "-100008"));
  return 0;
}

static void dummy_ws_send(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcFrame, dm_in size_t uLen,
                          dm_in bool_t bClosed, dm_io void *pvUser)
{
  (void)u64ConnID;
  (void)pcFrame;
  (void)uLen;
  (void)bClosed;
  (void)pvUser;
}

static int tc_be01_16_bf658_dfx_rl_and_zero_secret_leak(void)
{
  uint32 u32I = 0u;
  char acFrame[512];

  memset(&g_stDfxCap, 0, sizeof(g_stDfxCap));
  bf_str_copy(g_stDfxCap.acSecret1, sizeof(g_stDfxCap.acSecret1), LOCAL_TOK);
  bf_str_copy(g_stDfxCap.acSecret2, sizeof(g_stDfxCap.acSecret2), g_acMobileTok);
  dm_log_set_level(DM_LOG_LEVEL_INFO);
  bf_dfx_log_set_mono_ms(900000u);
  bf_dfx_log_set_sink(on_dfx_sink, &g_stDfxCap);

  for (u32I = 0u; u32I < 20u; u32I++)
  {
    (void)snprintf(acFrame, sizeof(acFrame),
                   "{\"id\":1,\"method\":\"dm.hello\",\"params\":{\"role\":\"shell\","
                   "\"token\":\"%s\"}}",
                   g_acMobileTok);
    bf__rpc_handle_ws_msg((dm_conn_id_t)(50000u + u32I), DM_FALSE, (uint8 *)acFrame,
                          (uint32)strlen(acFrame), dummy_ws_send, NULL);

    (void)snprintf(acFrame, sizeof(acFrame),
                   "{\"id\":2,\"method\":\"dm.hello\",\"params\":{\"role\":\"ui\","
                   "\"token\":\"bad_tok_%u\"}}",
                   (unsigned)u32I);
    bf__rpc_handle_ws_msg((dm_conn_id_t)(60000u + u32I), DM_FALSE, (uint8 *)acFrame,
                          (uint32)strlen(acFrame), dummy_ws_send, NULL);
    drain_loop();
  }

  bf_dfx_log_set_sink(NULL, NULL);
  bf_dfx_log_set_mono_ms(0u);
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  T_CHK(g_stDfxCap.u32WsEsc >= 1u);
  T_CHK(g_stDfxCap.u32WsEsc <= 5u);
  T_CHK(g_stDfxCap.u32WsFail >= 1u);
  T_CHK(g_stDfxCap.u32WsFail <= 5u);
  T_EQ(g_stDfxCap.u32SecretLeaks, 0u);
  return 0;
}

/* ==================== Setup / Teardown / Main ==================== */

static int setup_fixture(void)
{
  char acTmpBase[256];
  size_t uTLen = sizeof(acTmpBase);
  char acDbPath[448];
  char acBlobDir[448];
  char acPlugRoot[448];
  bf_svc_blob_opt_st stBlobOpt;
  bf_svc_sync_opt_st stSyncOpt;
  bf_svc_sync_transport_hooks_st stTrH;
  bf_biz_tool_opt_st stToolOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  rpc_cap_st stCap;
  dm_json_doc_t *pstDoc = NULL;
  int iErr = DM_OK;
  bf_jbuf_st stCreate;

  dm_log_set_console(0);
  dm_log_set_level(DM_LOG_LEVEL_WARN);
  T_EQ(dm_os_tmpdir(acTmpBase, &uTLen), 0);
  (void)snprintf(g_acTmpRoot, sizeof(g_acTmpRoot), "%s/bf638_s2_%llu", acTmpBase,
                 (unsigned long long)bf_now_utc_ms());
  (void)snprintf(g_acGitRepo, sizeof(g_acGitRepo), "%s/proj_repo", g_acTmpRoot);
  (void)snprintf(acBlobDir, sizeof(acBlobDir), "%s/blobs", g_acTmpRoot);
  (void)snprintf(acPlugRoot, sizeof(acPlugRoot), "%s/builtin_plugins", g_acTmpRoot);
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/test.db", g_acTmpRoot);
  T_EQ(dm_fs_mkdir_p(g_acGitRepo, 0700), DM_OK);
  T_EQ(dm_fs_mkdir_p(acBlobDir, 0700), DM_OK);
  T_EQ(dm_fs_mkdir_p(acPlugRoot, 0700), DM_OK);
  T_EQ(dm_os_setenv("BOTFLOW_PLUGIN_DIRS", acPlugRoot), 0);

  T_EQ(dm_link_init(), DM_OK);
  T_EQ(dm_db_open(acDbPath), DM_OK);
  dm_set_init_phase(DM_TRUE);
  T_EQ(bf_svc_push_init(NULL), DM_OK);
  T_EQ(bf_svc_sec_init(NULL), DM_OK);
  T_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stBlobOpt, 0, sizeof(stBlobOpt));
  stBlobOpt.pcDataDir = acBlobDir;
  T_EQ(bf_svc_blob_init(&stBlobOpt), DM_OK);
  T_EQ(bf_svc_usage_init(NULL), DM_OK);

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_bf638_host";
  T_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);
  memset(&stTrH, 0, sizeof(stTrH));
  stTrH.pfOnRpcReq = bf_api_local_rpc_on_peer_req;
  T_EQ(bf_svc_sync_transport_start(0u, &stTrH), DM_OK);
  T_EQ(sync_peer_register("peer_a", NULL, DM_TRUE, mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("peer_a", DM_TRUE);

  T_EQ(bf_biz_workspace_init(NULL), DM_OK);
  T_EQ(bf_biz_chat_init(NULL), DM_OK);
  T_EQ(bf_biz_task_init(NULL), DM_OK);
  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = g_acTmpRoot;
  T_EQ(bf_biz_tool_init(&stToolOpt), DM_OK);

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_bf638_host";
  stClOpt.pcLocalName = "HostWin";
  stClOpt.pcLocalOs = "windows";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  T_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);

  T_EQ(bf_cluster_session_token_issue("dev_bf638_ipad", "iPadPro", BF_ROLE_TIER_CONTROL_ONLY,
                                      g_acMobileTok, sizeof(g_acMobileTok), g_acMobileDevID,
                                      sizeof(g_acMobileDevID)),
       DM_OK);

  g_u16HttpPort = alloc_ephemeral_port();
  T_CHK(g_u16HttpPort > 0u);
  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalHost = "127.0.0.1";
  stRpcOpt.u16HttpPort = g_u16HttpPort;
  stRpcOpt.pcLocalDeviceID = "dev_bf638_host";
  stRpcOpt.pcAuthToken = LOCAL_TOK;
  stRpcOpt.pcDataDir = g_acTmpRoot;
  stRpcOpt.pfProxyDispatch = dummy_ext_ok;
  stRpcOpt.pfAcpDispatch = dummy_ext_ok;
  stRpcOpt.pfMcpDispatch = dummy_ext_ok;
  T_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* Create one workspace project pointing to g_acGitRepo */
  bf__jbuf_init(&stCreate, 256u);
  bf__jbuf_append(&stCreate, "{\"name\":\"BF638Proj\"");
  bf__jbuf_kv_str(&stCreate, DM_TRUE, "work_dir", g_acGitRepo);
  bf__jbuf_append(&stCreate, "}");
  run_rpc(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_CREATE, stCreate.pcBuf, &stCap);
  bf__jbuf_fini(&stCreate);
  T_EQ(stCap.iRc, DM_OK);
  pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 16384u, &iErr);
  T_CHK(NULL != pstDoc);
  g_i64ProjID = dm_json_int(dm_json_doc_root(pstDoc), "/id", 0);
  dm_json_doc_free(pstDoc);
  T_CHK(g_i64ProjID > 0);
  return 0;
}

static void teardown_fixture(void)
{
  bf_api_local_rpc_fini();
  dm_link_fini();
  bf_biz_cluster_fini();
  bf_biz_tool_fini();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_transport_stop();
  bf_svc_sync_fini();
  bf_svc_usage_fini();
  bf_svc_blob_fini();
  bf_svc_sched_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  drain_loop();
  dm_db_close();
  drain_loop();
  (void)dm_loop_close(dm_default_loop());
  (void)dm_os_unsetenv("BOTFLOW_PLUGIN_DIRS");
  (void)dm_fs_rm_rf(g_acTmpRoot);
}

int main(void)
{
  typedef struct tc_entry
  {
    const char *pcName;
    int (*pfFn)(void);
  } tc_entry_st;
  static const tc_entry_st s_astTcs[] = {
      {"TC-BE01-01", tc_be01_01_classifier_and_role_parse},
      {"TC-BE01-02", tc_be01_02_conn_bind_full_table_fail_closed},
      {"TC-BE01-03", tc_be01_03_http_mobile_allowed_rpcs},
      {"TC-BE01-04", tc_be01_04_http_mobile_tier3_denied},
      {"TC-BE01-05", tc_be01_05_diag_harness_policy},
      {"TC-BE01-06", tc_be01_06_enroll_join_qr_and_logout},
      {"TC-BE01-07", tc_be01_07_local_ui_token_regression},
      {"TC-BE01-08", tc_be01_08_ws_mobile_clamp_and_deny},
      {"TC-BE01-09", tc_be01_09_ws_escalation_and_rehello_kick},
      {"TC-BE01-10", tc_be01_10_plugin_ticket_and_direct_http},
      {"TC-BE01-11", tc_be01_11_f01_peer_proxy_and_6415},
      {"TC-BE01-12", tc_be01_12_f02_aud15_emergency_stop_immutable},
      {"TC-BE01-13", tc_be01_13_f03_git_sandbox_and_patch_paths},
      {"TC-BE01-14", tc_be01_14_f03_proj_copy_workdir_guard},
      {"TC-BE01-15", tc_be01_15_f04_http_keepalive_and_conflict},
      {"TC-BE01-16", tc_be01_16_bf658_dfx_rl_and_zero_secret_leak}};
  size_t uI = 0u;
  int iFails = 0;

  if (0 != setup_fixture())
  {
    (void)fprintf(stderr, "[FAIL] setup_fixture failed\n");
    teardown_fixture();
    return 1;
  }
  for (uI = 0u; uI < (sizeof(s_astTcs) / sizeof(s_astTcs[0])); uI++)
  {
    int iRc = s_astTcs[uI].pfFn();
    (void)fprintf(stdout, "[%s] %s\n", (0 == iRc) ? "PASS" : "FAIL", s_astTcs[uI].pcName);
    if (0 != iRc)
    {
      iFails++;
    }
  }
  teardown_fixture();
  if (0u != dm_mem_leaked_bytes())
  {
    (void)fprintf(stderr, "[FAIL] leaked bytes=%zu\n", dm_mem_leaked_bytes());
    return 1;
  }
  (void)fprintf(stdout, "[SUMMARY] passed=%zu/%zu fails=%d leaked=0\n",
                (sizeof(s_astTcs) / sizeof(s_astTcs[0])) - (size_t)iFails,
                sizeof(s_astTcs) / sizeof(s_astTcs[0]), iFails);
  return (0 == iFails) ? 0 : 1;
}
