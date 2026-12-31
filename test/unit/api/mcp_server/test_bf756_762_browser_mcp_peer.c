/**
 ******************************************************************************
 * @file    test_bf756_762_browser_mcp_peer.c
 * @brief   L1/L2 tests for BF-756, BF-666 & BF-762:
 *          - MCP browser schemas & turbo/browser capability exposure
 *          - peer_id cross-node pre-proxy ACL/lock/anti-loop/managed-dev auth
 *          - DM_ROLE_MOBILE takeover-only gate & <=5fps / <=64KB JPEG caps
 *          - 5656 tool.browser.act ergonomic verbs & plaintext password block
 *          - Atomic 5657 tool.browser.takeover.resolve (CAS + unlock + wake)
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_priv.h"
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
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/link.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define CHECK_EQ(a, b)                                                                             \
  do                                                                                               \
  {                                                                                                \
    int64 _va = (int64)(a);                                                                        \
    int64 _vb = (int64)(b);                                                                        \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a,      \
                    (long long)_va, #b, (long long)_vb);                                           \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

typedef struct br_env
{
  int64 i64ProjID;
  int64 i64TurboBot;
  int64 i64TagBot;
  bool_t bAsyncDone;
  int iAsyncRc;
  int64 i64AsyncID;
  uint64 u64MonoMs;
} br_env_st;

typedef struct ws_cap
{
  uint32 u32CdpCnt;
  uint32 u32ActCnt;
  char acLastReqID[64];
  char acLastTabID[64];
  char acLastKind[64];
  char acLastOp[64];
} ws_cap_st;

typedef struct rpc_wait
{
  bool_t bDone;
  int iRc;
  char acJson[2048];
} rpc_wait_st;

typedef struct http_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  dm_timer_st stTimer;
  char *pcReq;
  size_t uReqLen;
  char acResp[65536];
  size_t uRespLen;
  int iStatus;
  char acBody[60000];
  bool_t bDone;
  int iErr;
} http_cli_st;

typedef struct peer_wire_cap
{
  uint32 u32ReqCnt;
  char acLastReq[2048];
  bool_t bReplyOversized;
} peer_wire_cap_st;

static br_env_st g_stEnv;
static ws_cap_st g_stShellCap;
static peer_wire_cap_st g_stPeerWire;

static uint32 peer_get_u32_be(dm_in const uint8 *pu8P)
{
  return (((uint32)pu8P[0]) << 24u) | (((uint32)pu8P[1]) << 16u) | (((uint32)pu8P[2]) << 8u) |
         (uint32)pu8P[3];
}

static void peer_put_u32_be(dm_out uint8 *pu8P, dm_in uint32 u32V)
{
  pu8P[0] = (uint8)((u32V >> 24u) & 0xFFu);
  pu8P[1] = (uint8)((u32V >> 16u) & 0xFFu);
  pu8P[2] = (uint8)((u32V >> 8u) & 0xFFu);
  pu8P[3] = (uint8)(u32V & 0xFFu);
}

static int mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                        dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvU)
{
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32PayLen = 0u;
  (void)pvU;

  if ((BF_CHAN_ID_RPC != u8ChanID) || (u32Len < DM_FRAME_HEAD))
    return DM_OK;
  memset(&stHead, 0, sizeof(stHead));
  if (DM_OK != dm_frame_get(pu8Frame, &stHead))
    return DM_OK;
  pu8Pay = pu8Frame + DM_FRAME_HEAD;
  u32PayLen = stHead.u32Len;
  if ((BF_SYNC_RPC_OP_REQ == stHead.u.stNotify.u16TopicID) && (u32PayLen >= 10u))
  {
    uint32 u32ReqID = peer_get_u32_be(pu8Pay);
    uint32 u32Off = 10u + (uint32)pu8Pay[8] + (uint32)pu8Pay[9];
    size_t uReqLen = (u32PayLen > u32Off) ? (size_t)(u32PayLen - u32Off) : 0u;
    size_t uCopy = (uReqLen < sizeof(g_stPeerWire.acLastReq))
                       ? uReqLen
                       : (sizeof(g_stPeerWire.acLastReq) - 1u);
    size_t uReplyLen = (DM_TRUE == g_stPeerWire.bReplyOversized) ? 90064u : 36u;
    uint8 *pu8Resp = (uint8 *)dm_calloc_tag(1u, 10u + uReplyLen + 32u, BF_MEM_TAG_HTTP);

    CHECK(NULL != pu8Resp);
    g_stPeerWire.u32ReqCnt++;
    if (uCopy > 0u)
      memcpy(g_stPeerWire.acLastReq, pu8Pay + u32Off, uCopy);
    g_stPeerWire.acLastReq[uCopy] = '\0';
    peer_put_u32_be(pu8Resp, u32ReqID);
    peer_put_u32_be(pu8Resp + 4u, (uint32)DM_OK);
    if (DM_TRUE == g_stPeerWire.bReplyOversized)
    {
      const char *pcPre = "{\"ok\":true,\"result\":{\"data\":\"";
      const char *pcSuf = "\"}}";
      size_t uPre = strlen(pcPre);
      size_t uSuf = strlen(pcSuf);
      memcpy(pu8Resp + 10u, pcPre, uPre);
      memset(pu8Resp + 10u + uPre, 'A', 90000u);
      memcpy(pu8Resp + 10u + uPre + 90000u, pcSuf, uSuf);
      uReplyLen = uPre + 90000u + uSuf;
    }
    else
    {
      const char *pcOk = "{\"ok\":true,\"result\":{\"data\":\"AAAA\"}}";
      uReplyLen = strlen(pcOk);
      memcpy(pu8Resp + 10u, pcOk, uReplyLen);
    }
    sync__rpc_on_frame(pcPeerID, BF_SYNC_RPC_OP_RESP, 0u, pu8Resp, (uint32)(10u + uReplyLen));
    dm_free_tag(pu8Resp);
  }
  return DM_OK;
}

static void on_nop_timer(dm_io dm_timer_st *pstT)
{
  (void)pstT;
  dm_stop(dm_default_loop());
}

static void on_nop_close(dm_io dm_handle_st *pstH)
{
  (void)pstH;
}

static void run_loop_ms(dm_in uint32 u32Ms)
{
  dm_timer_st stT;
  (void)dm_timer_init(dm_default_loop(), &stT);
  (void)dm_timer_start(&stT, on_nop_timer, u32Ms, 0u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_timer_stop(&stT);
  dm_close((dm_handle_st *)&stT, on_nop_close);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void wait_async(dm_io br_env_st *pstE)
{
  int iGuard = 0;
  while ((DM_FALSE == pstE->bAsyncDone) && (iGuard++ < 100))
  {
    run_loop_ms(10u);
  }
  CHECK(DM_TRUE == pstE->bAsyncDone);
}

static void on_proj_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstP,
                            dm_io void *pvUser)
{
  br_env_st *pstE = (br_env_st *)pvUser;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = (NULL != pstP) ? pstP->i64ID : 0;
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_role_upserted(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUID,
                             dm_io void *pvUser)
{
  br_env_st *pstE = (br_env_st *)pvUser;
  (void)pcUID;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = i64ID;
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstO,
                           dm_io void *pvUser)
{
  br_env_st *pstE = (br_env_st *)pvUser;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = (NULL != pstO) ? pstO->i64BotID : 0;
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                        dm_io void *pvUser)
{
  rpc_wait_st *pstW = (rpc_wait_st *)pvUser;
  size_t uCopy = (uLen < (sizeof(pstW->acJson) - 1u)) ? uLen : (sizeof(pstW->acJson) - 1u);
  pstW->iRc = iRc;
  if ((NULL != pcJson) && (uCopy > 0u))
    memcpy(pstW->acJson, pcJson, uCopy);
  pstW->acJson[uCopy] = '\0';
  pstW->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static int dispatch_sync(dm_in uint32 u32Role, dm_in uint32 u32LinkID, dm_in const char *pcJson,
                         dm_out rpc_wait_st *pstOut)
{
  int iRc = DM_OK;
  int iGuard = 0;

  memset(pstOut, 0, sizeof(*pstOut));
  iRc = bf_api_local_rpc_dispatch_async(u32Role, 0u, u32LinkID, pcJson, strlen(pcJson), on_rpc_done,
                                        pstOut);
  if ((DM_OK == iRc) && (DM_FALSE == pstOut->bDone))
  {
    while ((DM_FALSE == pstOut->bDone) && (iGuard++ < 100))
      run_loop_ms(10u);
  }
  return (DM_TRUE == pstOut->bDone) ? pstOut->iRc : iRc;
}

static void on_shell_ws_send(dm_in dm_conn_id_t u64Conn, dm_in const char *pcFrame,
                             dm_in size_t uLen, dm_in bool_t bClosed, dm_io void *pvUser)
{
  ws_cap_st *pstC = (ws_cap_st *)pvUser;
  int iErr = DM_OK;
  dm_json_doc_t *pstD = NULL;

  (void)u64Conn;
  (void)bClosed;
  if ((NULL == pstC) || (NULL == pcFrame) || (0u == uLen))
    return;
  pstD = dm_json_read(pcFrame, uLen, 65536u, &iErr);
  if (NULL == pstD)
    return;
  {
    const dm_json_val_t *pstR = dm_json_doc_root(pstD);
    const char *pcKind = dm_json_str(pstR, "/payload/kind", dm_json_str(pstR, "/kind", ""));
    const char *pcReq = dm_json_str(pstR, "/payload/req_id", dm_json_str(pstR, "/req_id", ""));
    const char *pcTab = dm_json_str(pstR, "/payload/tab_id", dm_json_str(pstR, "/tab_id", ""));
    if (0 == strcmp(pcKind, "browser_cdp_req"))
    {
      pstC->u32CdpCnt++;
      bf_str_copy(pstC->acLastKind, sizeof(pstC->acLastKind), pcKind);
      bf_str_copy(pstC->acLastReqID, sizeof(pstC->acLastReqID), pcReq);
      bf_str_copy(pstC->acLastTabID, sizeof(pstC->acLastTabID), pcTab);
      bf_str_copy(pstC->acLastOp, sizeof(pstC->acLastOp),
                  dm_json_str(pstR, "/payload/method", dm_json_str(pstR, "/method", "")));
    }
    else if (0 == strcmp(pcKind, "browser_act_req"))
    {
      pstC->u32ActCnt++;
      bf_str_copy(pstC->acLastKind, sizeof(pstC->acLastKind), pcKind);
      bf_str_copy(pstC->acLastReqID, sizeof(pstC->acLastReqID), pcReq);
      bf_str_copy(pstC->acLastTabID, sizeof(pstC->acLastTabID), pcTab);
      bf_str_copy(pstC->acLastOp, sizeof(pstC->acLastOp),
                  dm_json_str(pstR, "/payload/action", dm_json_str(pstR, "/action", "")));
    }
  }
  dm_json_doc_free(pstD);
}

static void cli_done(dm_io http_cli_st *pstC)
{
  if (DM_TRUE == pstC->bDone)
    return;
  pstC->bDone = DM_TRUE;
  (void)dm_timer_stop(&pstC->stTimer);
  if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
  {
    (void)dm_read_stop((dm_stream_st *)&pstC->stTcp);
    dm_close((dm_handle_st *)&pstC->stTcp, on_nop_close);
  }
  if (!dm_is_closing((dm_handle_st *)&pstC->stTimer))
    dm_close((dm_handle_st *)&pstC->stTimer, on_nop_close);
  dm_stop(dm_default_loop());
}

static void cli_on_tmo(dm_io dm_timer_st *pstT)
{
  http_cli_st *pstC = container_of(pstT, http_cli_st, stTimer);
  pstC->iErr = DM_TIMEOUT;
  cli_done(pstC);
}

static void cli_on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uSug;
  pstB->base = (char *)dm_malloc_tag(4096u, BF_MEM_TAG_HTTP);
  pstB->len = (NULL != pstB->base) ? 4096u : 0u;
}

static void cli_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead, dm_in const dm_buf_st *pstB)
{
  http_cli_st *pstC = container_of((dm_tcp_st *)pstS, http_cli_st, stTcp);
  if (nRead > 0)
  {
    size_t uAvail = (sizeof(pstC->acResp) - 1u) - pstC->uRespLen;
    size_t uCopy = ((size_t)nRead < uAvail) ? (size_t)nRead : uAvail;
    if (uCopy > 0u)
    {
      memcpy(pstC->acResp + pstC->uRespLen, pstB->base, uCopy);
      pstC->uRespLen += uCopy;
      pstC->acResp[pstC->uRespLen] = '\0';
    }
    {
      char *pcEnd = strstr(pstC->acResp, "\r\n\r\n");
      if (NULL != pcEnd)
      {
        const char *pcCL = strstr(pstC->acResp, "Content-Length:");
        size_t uHdr = (size_t)((pcEnd + 4) - pstC->acResp);
        long lCL = -1;
        (void)sscanf(pstC->acResp, "HTTP/1.%*d %d", &pstC->iStatus);
        if (NULL == pcCL)
          pcCL = strstr(pstC->acResp, "content-length:");
        if ((NULL != pcCL) && (pcCL < pcEnd))
          lCL = strtol(pcCL + 15, NULL, 10);
        if ((lCL >= 0) && ((pstC->uRespLen - uHdr) >= (size_t)lCL))
        {
          size_t uB = ((size_t)lCL < (sizeof(pstC->acBody) - 1u)) ? (size_t)lCL
                                                                  : (sizeof(pstC->acBody) - 1u);
          memcpy(pstC->acBody, pstC->acResp + uHdr, uB);
          pstC->acBody[uB] = '\0';
          cli_done(pstC);
        }
      }
    }
  }
  else
  {
    cli_done(pstC);
  }
  if (NULL != pstB->base)
    dm_free_tag(pstB->base);
}

static void cli_on_write(dm_io dm_write_st *pstW, dm_in int iStatus)
{
  http_cli_st *pstC = container_of(pstW, http_cli_st, stWrite);
  if (0 != iStatus)
  {
    pstC->iErr = iStatus;
    cli_done(pstC);
  }
}

static void cli_on_conn(dm_io dm_connect_st *pstCn, dm_in int iStatus)
{
  http_cli_st *pstC = container_of(pstCn, http_cli_st, stConn);
  dm_buf_st stBuf;
  if (0 != iStatus)
  {
    pstC->iErr = iStatus;
    cli_done(pstC);
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, cli_on_alloc, cli_on_read);
  stBuf = dm_buf_init(pstC->pcReq, (unsigned int)pstC->uReqLen);
  (void)dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stBuf, 1u, cli_on_write);
}

static int http_post_mcp(dm_in uint16 u16Port, dm_in const char *pcTok, dm_in const char *pcBody,
                         dm_out int *piStatus, dm_out char *pcOut, dm_in size_t uOutCap)
{
  http_cli_st *pstC = (http_cli_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_MEM_TAG_HTTP);
  struct sockaddr_in stAddr;
  size_t uBodyLen = strlen(pcBody);
  int iN = 0;
  int iErr = DM_OK;

  CHECK(NULL != pstC);
  pstC->pcReq = (char *)dm_malloc_tag(uBodyLen + 512u, BF_MEM_TAG_HTTP);
  CHECK(NULL != pstC->pcReq);
  iN = snprintf(pstC->pcReq, uBodyLen + 512u,
                "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nAuthorization: Bearer %s\r\n"
                "Content-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n"
                "%s",
                (unsigned)u16Port, pcTok, uBodyLen, pcBody);
  pstC->uReqLen = (size_t)iN;
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  (void)dm_tcp_init(dm_default_loop(), &pstC->stTcp);
  (void)dm_timer_init(dm_default_loop(), &pstC->stTimer);
  (void)dm_timer_start(&pstC->stTimer, cli_on_tmo, 3000u, 0u);
  (void)dm_tcp_connect(&pstC->stConn, &pstC->stTcp, (const struct sockaddr *)&stAddr, cli_on_conn);
  while (DM_FALSE == pstC->bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  *piStatus = pstC->iStatus;
  bf_str_copy(pcOut, uOutCap, pstC->acBody);
  iErr = pstC->iErr;
  dm_free_tag(pstC->pcReq);
  dm_free_tag(pstC);
  return iErr;
}

static uint64 hook_mono_ms(dm_io void *pvUser)
{
  br_env_st *pstE = (br_env_st *)pvUser;
  pstE->u64MonoMs += 1000ull;
  return pstE->u64MonoMs;
}

static int create_bot(dm_in int64 i64ProjID, dm_in const char *pcName, dm_in const char *pcPrompt,
                      dm_in const char *pcPermMode, dm_out int64 *pi64BotOut)
{
  bf_chat_role_st stR;
  bf_chat_bot_create_in_st stIn;
  int64 i64RoleID = 0;

  memset(&stR, 0, sizeof(stR));
  stR.i64ProjID = i64ProjID;
  bf_str_copy(stR.acName, sizeof(stR.acName), pcName);
  bf_str_copy(stR.acRolePrompt, sizeof(stR.acRolePrompt), pcPrompt);
  g_stEnv.bAsyncDone = DM_FALSE;
  CHECK_EQ(bf_chat_role_upsert(&stR, on_role_upserted, &g_stEnv), DM_OK);
  wait_async(&g_stEnv);
  CHECK_EQ(g_stEnv.iAsyncRc, DM_OK);
  i64RoleID = g_stEnv.i64AsyncID;

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64ProjID = i64ProjID;
  stIn.pcName = pcName;
  stIn.pcRole = pcName;
  stIn.i64RoleID = i64RoleID;
  stIn.pcVendor = "agy";
  stIn.pcPermMode = pcPermMode;
  g_stEnv.bAsyncDone = DM_FALSE;
  CHECK_EQ(bf_chat_bot_create(&stIn, on_bot_created, &g_stEnv), DM_OK);
  wait_async(&g_stEnv);
  CHECK_EQ(g_stEnv.iAsyncRc, DM_OK);
  *pi64BotOut = g_stEnv.i64AsyncID;
  return 0;
}

static void verify_mcp_schemas_and_exposure(dm_in uint16 u16Port, dm_in const char *pcTokTurbo,
                                            dm_in const char *pcTokTag)
{
  bf_mcp_tool_meta_st astAll[64];
  uint32 u32Cnt = 0u;
  uint32 u32Found = 0u;
  uint32 u32I = 0u;
  char acResp[65536];
  int iSt = 0;

  CHECK_EQ(bf_mcp_tools_list(astAll, 64u, &u32Cnt), DM_OK);
  CHECK_EQ(u32Cnt, BF_MCP_BUILTIN_TOOL_COUNT);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if ((0 == strcmp(astAll[u32I].pcName, "botflow_browser_cdp")) ||
        (0 == strcmp(astAll[u32I].pcName, "botflow_browser_act")) ||
        (0 == strcmp(astAll[u32I].pcName, "botflow_browser_takeover")) ||
        (0 == strcmp(astAll[u32I].pcName, "botflow_browser_autofill")))
    {
      int iErr = DM_OK;
      dm_json_doc_t *pstD = NULL;
      CHECK(NULL != astAll[u32I].pcInputSchemaJson);
      pstD = dm_json_read(astAll[u32I].pcInputSchemaJson, strlen(astAll[u32I].pcInputSchemaJson),
                          8192u, &iErr);
      CHECK(NULL != pstD);
      dm_json_doc_free(pstD);
      u32Found++;
    }
  }
  CHECK_EQ(u32Found, 4u);

  /* Regular project bot with perm_mode=turbo sees cdp/act/takeover (+ BF-750 runtime-gated
   * autofill), excludes botflow_tool_exec when unmanaged */
  CHECK_EQ(http_post_mcp(u16Port, pcTokTurbo,
                         "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}", &iSt, acResp,
                         sizeof(acResp)),
           DM_OK);
  CHECK_EQ(iSt, 200);
  CHECK(NULL != strstr(acResp, "\"botflow_browser_cdp\""));
  CHECK(NULL != strstr(acResp, "\"botflow_browser_act\""));
  CHECK(NULL != strstr(acResp, "\"botflow_browser_takeover\""));
  CHECK(NULL != strstr(acResp, "\"peer_id\""));
  CHECK(NULL != strstr(acResp, "\"botflow_browser_autofill\""));
  CHECK(NULL == strstr(acResp, "\"botflow_tool_exec\""));

  /* Regular project bot with <mcp_tools:browser> ALSO sees cdp/act/takeover */
  CHECK_EQ(http_post_mcp(u16Port, pcTokTag,
                         "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}", &iSt, acResp,
                         sizeof(acResp)),
           DM_OK);
  CHECK_EQ(iSt, 200);
  CHECK(NULL != strstr(acResp, "\"botflow_browser_cdp\""));
  CHECK(NULL != strstr(acResp, "\"botflow_browser_act\""));
  CHECK(NULL != strstr(acResp, "\"botflow_browser_takeover\""));
  printf("  [PASS] BF-756/762: 4 browser schemas valid + turbo & <mcp_tools:browser> exposure\n");
}

static void verify_peer_mobile_act_and_takeover(dm_in uint16 u16Port, dm_in const char *pcTokTurbo)
{
  const dm_conn_id_t u64ShellConn = 9001ull;
  uint8 au8Hello[] = "{\"id\":1,\"method\":\"dm.hello\",\"params\":{\"role\":\"shell\"}}";
  rpc_wait_st stW;
  char acReq[512];
  char acResp[16384];
  int iSt = 0;

  /* Connect simulated DM_ROLE_SHELL WS bridge */
  bf__rpc_handle_ws_msg(u64ShellConn, DM_FALSE, au8Hello, (uint32)strlen((char *)au8Hello),
                        on_shell_ws_send, &g_stShellCap);

  /* Blacklist evil.example to test pre-proxy URL ACL */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":%lld,\"mode\":\"blacklist\",\"pattern\":\"*evil.example*\","
                 "\"enabled\":true}",
                 (long long)g_stEnv.i64ProjID);
  CHECK_EQ(dispatch_sync(DM_ROLE_UI, BF_RPC_TOOL_BROWSER_ACL_SET, acReq, &stW), DM_OK);

  /* 1. Cross-node peer_id: pre-proxy URL ACL denial, anti-loop, unmanaged peer, offline peer */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":%lld,\"peer_id\":\"dev-remote\",\"method\":\"Page.navigate\","
                 "\"params\":{\"url\":\"https://evil.example/x\"}}",
                 (long long)g_stEnv.i64ProjID);
  CHECK_EQ(dispatch_sync(DM_ROLE_UI, BF_RPC_TOOL_BROWSER_CDP, acReq, &stW), BF_TOOL_E_ACL_DENIED);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":%lld,\"peer_id\":\"dev-remote\",\"hop_count\":1,"
                 "\"method\":\"Page.reload\"}",
                 (long long)g_stEnv.i64ProjID);
  CHECK_EQ(dispatch_sync(DM_ROLE_UI, BF_RPC_TOOL_BROWSER_CDP, acReq, &stW), DM_PERM);
  CHECK_EQ(dispatch_sync(DM_ROLE_PEER, BF_RPC_TOOL_BROWSER_CDP, acReq, &stW), DM_PERM);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":%lld,\"bot_id\":%lld,\"peer_id\":\"dev-unmanaged\","
                 "\"method\":\"Page.reload\"}",
                 (long long)g_stEnv.i64ProjID, (long long)g_stEnv.i64TurboBot);
  CHECK_EQ(dispatch_sync(DM_ROLE_UI, BF_RPC_TOOL_BROWSER_CDP, acReq, &stW),
           BF_CLUSTER_E_NOT_MANAGED);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":%lld,\"peer_id\":\"dev-offline\",\"method\":\"Page.reload\"}",
                 (long long)g_stEnv.i64ProjID);
  CHECK_EQ(dispatch_sync(DM_ROLE_UI, BF_RPC_TOOL_BROWSER_CDP, acReq, &stW),
           BF_CLUSTER_E_DEVICE_OFFLINE);
  printf("  [PASS] BF-756: peer_id pre-proxy ACL, hop_count anti-loop, managed-dev & offline\n");

  /* 2. BF-762 tool.browser.act: invalid verb, password fill blocked, valid act -> bridge_reply */
  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld,\"action\":\"evil_verb\"}",
                 (long long)g_stEnv.i64ProjID);
  CHECK_EQ(dispatch_sync(DM_ROLE_UI, BF_RPC_TOOL_BROWSER_ACT, acReq, &stW), DM_INVALID);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":%lld,\"action\":\"fill\",\"selector\":\"input[type=password]\","
                 "\"value\":\"hunter2\"}",
                 (long long)g_stEnv.i64ProjID);
  CHECK_EQ(dispatch_sync(DM_ROLE_UI, BF_RPC_TOOL_BROWSER_ACT, acReq, &stW), DM_PERM);

  /* R-4: MCP botflow_browser_act password guard CANNOT be bypassed when params is non-empty */
  CHECK_EQ(http_post_mcp(u16Port, pcTokTurbo,
                         "{\"jsonrpc\":\"2.0\",\"id\":101,\"method\":\"tools/call\","
                         "\"params\":{\"name\":\"botflow_browser_act\",\"arguments\":{"
                         "\"action\":\"fill\",\"params\":{\"x\":1},"
                         "\"selector\":\"input[type=password]\",\"value\":\"hunter2\"}}}",
                         &iSt, acResp, sizeof(acResp)),
           DM_OK);
  CHECK_EQ(iSt, 403);
  CHECK_EQ(http_post_mcp(u16Port, pcTokTurbo,
                         "{\"jsonrpc\":\"2.0\",\"id\":102,\"method\":\"tools/call\","
                         "\"params\":{\"name\":\"botflow_browser_act\",\"arguments\":{"
                         "\"action\":\"fill\",\"params\":{\"x\":1},"
                         "\"is_password\":true,\"value\":\"hunter2\"}}}",
                         &iSt, acResp, sizeof(acResp)),
           DM_OK);
  CHECK_EQ(iSt, 403);
  CHECK_EQ(http_post_mcp(u16Port, pcTokTurbo,
                         "{\"jsonrpc\":\"2.0\",\"id\":103,\"method\":\"tools/call\","
                         "\"params\":{\"name\":\"botflow_browser_act\",\"arguments\":{"
                         "\"action\":\"fill\",\"params\":{\"selector\":\"safe\","
                         "\"is_password\":false},\"selector\":\"input[type=password]\","
                         "\"value\":\"hunter2\"}}}",
                         &iSt, acResp, sizeof(acResp)),
           DM_OK);
  CHECK_EQ(iSt, 403);
  CHECK_EQ(http_post_mcp(u16Port, pcTokTurbo,
                         "{\"jsonrpc\":\"2.0\",\"id\":104,\"method\":\"tools/call\","
                         "\"params\":{\"name\":\"botflow_browser_act\",\"arguments\":{"
                         "\"action\":\"fill\",\"params\":{\"x\":1},"
                         "\"field\":\"user_passwd\",\"value\":\"hunter2\"}}}",
                         &iSt, acResp, sizeof(acResp)),
           DM_OK);
  CHECK_EQ(iSt, 403);
  printf("  [PASS] R-4: MCP botflow_browser_act password guard non-empty params bypass blocked\n");

  {
    rpc_wait_st stActW;
    uint8 au8Reply[512];
    int iRN = 0;
    memset(&stActW, 0, sizeof(stActW));
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"proj_id\":%lld,\"action\":\"click\",\"tab_id\":\"tab-9\","
                   "\"params\":{\"ref\":\"btn_ok\"}}",
                   (long long)g_stEnv.i64ProjID);
    CHECK_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_BROWSER_ACT, acReq,
                                             strlen(acReq), on_rpc_done, &stActW),
             DM_OK);
    CHECK_EQ(g_stShellCap.u32ActCnt, 1u);
    CHECK(0 == strcmp(g_stShellCap.acLastTabID, "tab-9"));
    CHECK(0 == strcmp(g_stShellCap.acLastOp, "click"));
    iRN = snprintf((char *)au8Reply, sizeof(au8Reply),
                   "{\"id\":21,\"link_id\":5656,\"params\":{\"bridge_reply\":true,"
                   "\"req_id\":\"%s\",\"ok\":true,\"result\":{\"clicked\":true}}}",
                   g_stShellCap.acLastReqID);
    bf__rpc_handle_ws_msg(u64ShellConn, DM_FALSE, au8Reply, (uint32)iRN, on_shell_ws_send,
                          &g_stShellCap);
    CHECK(DM_TRUE == stActW.bDone);
    CHECK_EQ(stActW.iRc, DM_OK);
    CHECK(NULL != strstr(stActW.acJson, "\"clicked\":true"));
  }
  printf("  [PASS] BF-762: 5656 tool.browser.act verbs, password-fill block & bridge_reply\n");

  /* 3. BF-666 DM_ROLE_MOBILE: blocked without takeover; allowed during takeover with <=5fps/64KB */
  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld,\"method\":\"Page.captureScreenshot\"}",
                 (long long)g_stEnv.i64ProjID);
  CHECK_EQ(dispatch_sync(DM_ROLE_MOBILE, BF_RPC_TOOL_BROWSER_CDP, acReq, &stW), DM_PERM);

  /* Open takeover via MCP botflow_browser_takeover (opens 4610 todo + locks 5653) */
  CHECK_EQ(
      http_post_mcp(u16Port, pcTokTurbo,
                    "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\","
                    "\"params\":{\"name\":\"botflow_browser_takeover\","
                    "\"arguments\":{\"title\":\"Solve CAPTCHA\",\"origin\":\"https://app.ok\"}}}",
                    &iSt, acResp, sizeof(acResp)),
      DM_OK);
  CHECK_EQ(iSt, 200);
  {
    const char *pcTd = strstr(acResp, "todo_id\\\":\\\"");
    char acTodoID[65];
    size_t uL = 0u;
    CHECK(NULL != pcTd);
    pcTd += 12;
    while (('\0' != pcTd[uL]) && ('\\' != pcTd[uL]) && (uL + 1u < sizeof(acTodoID)))
    {
      acTodoID[uL] = pcTd[uL];
      uL++;
    }
    acTodoID[uL] = '\0';
    CHECK(uL > 0u);

    /* AI blocked during takeover, even before peer relay */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"proj_id\":%lld,\"peer_id\":\"dev-remote\",\"method\":\"Page.reload\"}",
                   (long long)g_stEnv.i64ProjID);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, BF_RPC_TOOL_BROWSER_CDP, acReq, &stW),
             BF_TOOL_E_TAKEOVER_ACTIVE);

    /* Mobile fps>5 or max_bytes>64KB rejected DM_OVERFLOW */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"proj_id\":%lld,\"method\":\"Page.startScreencast\","
                   "\"params\":{\"max_fps\":10}}",
                   (long long)g_stEnv.i64ProjID);
    CHECK_EQ(dispatch_sync(DM_ROLE_MOBILE, BF_RPC_TOOL_BROWSER_CDP, acReq, &stW), DM_OVERFLOW);

    /* Mobile valid screencast frame reply >64KB rejected DM_OVERFLOW, rapid 2nd frame DM_BUSY */
    {
      rpc_wait_st stMobW;
      char *pcBig = (char *)dm_malloc_tag(96000u, BF_MEM_TAG_HTTP);
      size_t uOff = 0u;
      CHECK(NULL != pcBig);
      memset(&stMobW, 0, sizeof(stMobW));
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"proj_id\":%lld,\"method\":\"Page.captureScreenshot\","
                     "\"params\":{\"max_fps\":5,\"max_bytes\":65536}}",
                     (long long)g_stEnv.i64ProjID);
      CHECK_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_MOBILE, 0u, BF_RPC_TOOL_BROWSER_CDP, acReq,
                                               strlen(acReq), on_rpc_done, &stMobW),
               DM_OK);
      /* Rapid 2nd call within 200ms rejected with DM_BUSY (<=5fps) */
      CHECK_EQ(dispatch_sync(DM_ROLE_MOBILE, BF_RPC_TOOL_BROWSER_CDP, acReq, &stW), DM_BUSY);
      /* Reply with >64KB base64 JPEG -> rejected DM_OVERFLOW */
      uOff = (size_t)snprintf(pcBig, 96000u,
                              "{\"id\":31,\"link_id\":5650,\"params\":{\"bridge_reply\":true,"
                              "\"req_id\":\"%s\",\"ok\":true,\"result\":{\"data\":\"",
                              g_stShellCap.acLastReqID);
      memset(pcBig + uOff, 'A', 90000u);
      uOff += 90000u;
      memcpy(pcBig + uOff, "\"}}}", 5u);
      uOff += 4u;
      bf__rpc_handle_ws_msg(u64ShellConn, DM_FALSE, (uint8 *)pcBig, (uint32)uOff, on_shell_ws_send,
                            &g_stShellCap);
      dm_free_tag(pcBig);
      CHECK(DM_TRUE == stMobW.bDone);
      CHECK_EQ(stMobW.iRc, DM_OVERFLOW);
    }
    printf("  [PASS] BF-666: DM_ROLE_MOBILE takeover-only + <=5fps + <=64KB JPEG caps\n");

    /* R-3: hop_count replace (strictly ONE hop_count:1), MOBILE <=64KB remote reply guard,
     * and remote DM_ROLE_PEER + mobile_takeover lock check */
    {
      const char *pcHop1 = NULL;
      rpc_wait_st stPeerW;
      uint8 au8Reply[512];
      int iRN = 0;

      bf__rpc_browser_mobile_reset();
      memset(&g_stPeerWire, 0, sizeof(g_stPeerWire));
      g_stPeerWire.bReplyOversized = DM_TRUE;
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"proj_id\":%lld,\"peer_id\":\"dev-remote-ok\",\"hop_count\":0,"
                     "\"method\":\"Page.captureScreenshot\"}",
                     (long long)g_stEnv.i64ProjID);
      CHECK_EQ(dispatch_sync(DM_ROLE_MOBILE, BF_RPC_TOOL_BROWSER_CDP, acReq, &stW), DM_OVERFLOW);
      CHECK_EQ(g_stPeerWire.u32ReqCnt, 1u);
      CHECK(NULL == strstr(g_stPeerWire.acLastReq, "\"hop_count\":0"));
      pcHop1 = strstr(g_stPeerWire.acLastReq, "\"hop_count\":1");
      CHECK(NULL != pcHop1);
      CHECK(NULL == strstr(pcHop1 + 13, "\"hop_count\""));
      CHECK(NULL != strstr(g_stPeerWire.acLastReq, "\"mobile_takeover\":true"));

      bf__rpc_browser_mobile_reset();
      g_stPeerWire.bReplyOversized = DM_FALSE;
      CHECK_EQ(dispatch_sync(DM_ROLE_MOBILE, BF_RPC_TOOL_BROWSER_CDP, acReq, &stW), DM_OK);
      CHECK(NULL != strstr(stW.acJson, "\"data\":\"AAAA\""));

      /* Remote target receiving DM_ROLE_PEER + mobile_takeover:true succeeds during takeover */
      memset(&stPeerW, 0, sizeof(stPeerW));
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"proj_id\":%lld,\"peer_id\":\"dev_local\",\"hop_count\":1,"
                     "\"mobile_takeover\":true,\"method\":\"Page.reload\"}",
                     (long long)g_stEnv.i64ProjID);
      CHECK_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_TOOL_BROWSER_CDP, acReq,
                                               strlen(acReq), on_rpc_done, &stPeerW),
               DM_OK);
      iRN = snprintf((char *)au8Reply, sizeof(au8Reply),
                     "{\"id\":41,\"link_id\":5650,\"params\":{\"bridge_reply\":true,"
                     "\"req_id\":\"%s\",\"ok\":true,\"result\":{\"reloaded\":true}}}",
                     g_stShellCap.acLastReqID);
      bf__rpc_handle_ws_msg(u64ShellConn, DM_FALSE, au8Reply, (uint32)iRN, on_shell_ws_send,
                            &g_stShellCap);
      CHECK(DM_TRUE == stPeerW.bDone);
      CHECK_EQ(stPeerW.iRc, DM_OK);

      /* Remote DM_ROLE_PEER without mobile_takeover (AI relay) & local UI spoof still blocked */
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"proj_id\":%lld,\"peer_id\":\"dev_local\",\"hop_count\":1,"
                     "\"method\":\"Page.reload\"}",
                     (long long)g_stEnv.i64ProjID);
      CHECK_EQ(dispatch_sync(DM_ROLE_PEER, BF_RPC_TOOL_BROWSER_CDP, acReq, &stW),
               BF_TOOL_E_TAKEOVER_ACTIVE);
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"proj_id\":%lld,\"mobile_takeover\":true,\"method\":\"Page.reload\"}",
                     (long long)g_stEnv.i64ProjID);
      CHECK_EQ(dispatch_sync(DM_ROLE_UI, BF_RPC_TOOL_BROWSER_CDP, acReq, &stW),
               BF_TOOL_E_TAKEOVER_ACTIVE);
      printf(
          "  [PASS] R-3: hop_count replace + MOBILE <=64KB remote guard + PEER takeover relay\n");
    }

    /* R-2: 5657 cross-project hijack, wrong-kind todo, and unknown todo rejected BEFORE CAS */
    {
      bf_sec_todo_req_st stOther;
      bf_browser_lock_state_st stLockChk;
      char acOtherTodo[65];

      memset(&stOther, 0, sizeof(stOther));
      stOther.pcKindStr = "vault_grant";
      stOther.i64ProjID = g_stEnv.i64ProjID;
      stOther.i64BotID = g_stEnv.i64TurboBot;
      stOther.pcTitle = "Vault Grant Test";
      CHECK_EQ(gate_todo_open(&stOther, acOtherTodo, sizeof(acOtherTodo)), DM_OK);

      /* Wrong proj_id with valid takeover todo -> DM_PERM, lock stays active */
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"proj_id\":%lld,\"todo_id\":\"%s\",\"note\":\"hijack\"}",
                     (long long)(g_stEnv.i64ProjID + 9999), acTodoID);
      CHECK_EQ(dispatch_sync(DM_ROLE_MOBILE, BF_RPC_TOOL_BROWSER_TAKEOVER_RESOLVE, acReq, &stW),
               DM_PERM);

      /* Same proj_id with non-browser_takeover todo -> DM_PERM, lock stays active */
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"proj_id\":%lld,\"todo_id\":\"%s\",\"note\":\"wrong_kind\"}",
                     (long long)g_stEnv.i64ProjID, acOtherTodo);
      CHECK_EQ(dispatch_sync(DM_ROLE_MOBILE, BF_RPC_TOOL_BROWSER_TAKEOVER_RESOLVE, acReq, &stW),
               DM_PERM);

      /* Unknown todo_id -> DM_NOT_FOUND */
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"proj_id\":%lld,\"todo_id\":\"td_unknown_999\",\"note\":\"bad\"}",
                     (long long)g_stEnv.i64ProjID);
      CHECK_EQ(dispatch_sync(DM_ROLE_MOBILE, BF_RPC_TOOL_BROWSER_TAKEOVER_RESOLVE, acReq, &stW),
               DM_NOT_FOUND);

      memset(&stLockChk, 0, sizeof(stLockChk));
      CHECK_EQ(bf_biz_tool_browser_lock_get(g_stEnv.i64ProjID, &stLockChk), DM_OK);
      CHECK_EQ(stLockChk.u32TakeoverCount, 1u);
      (void)gate_todo_cancel(acOtherTodo, "cleanup");
      printf("  [PASS] R-2: 5657 cross-project & wrong-kind todo rejected before CAS/unlock\n");
    }

    /* 4. Atomic 5657 tool.browser.takeover.resolve: unlocks 5653 + resolves 4610 + wakes bot */
    (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld,\"todo_id\":\"%s\",\"note\":\"done\"}",
                   (long long)g_stEnv.i64ProjID, acTodoID);
    CHECK_EQ(dispatch_sync(DM_ROLE_MOBILE, BF_RPC_TOOL_BROWSER_TAKEOVER_RESOLVE, acReq, &stW),
             DM_OK);
    CHECK(NULL != strstr(stW.acJson, "\"action\":\"hand_back\""));
    CHECK(NULL != strstr(stW.acJson, "\"takeover_active\":false"));
    CHECK(NULL != strstr(stW.acJson, "\"takeover_count\":0"));

    /* Duplicate resolve rejected by CAS (cannot double-unlock or double-wake) */
    CHECK(DM_OK !=
          dispatch_sync(DM_ROLE_MOBILE, BF_RPC_TOOL_BROWSER_TAKEOVER_RESOLVE, acReq, &stW));

    /* Mobile is immediately blocked again now that takeover lock is 0 (both local & PEER relay) */
    (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld,\"method\":\"Page.reload\"}",
                   (long long)g_stEnv.i64ProjID);
    CHECK_EQ(dispatch_sync(DM_ROLE_MOBILE, BF_RPC_TOOL_BROWSER_CDP, acReq, &stW), DM_PERM);
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"proj_id\":%lld,\"peer_id\":\"dev_local\",\"hop_count\":1,"
                   "\"mobile_takeover\":true,\"method\":\"Page.reload\"}",
                   (long long)g_stEnv.i64ProjID);
    CHECK_EQ(dispatch_sync(DM_ROLE_PEER, BF_RPC_TOOL_BROWSER_CDP, acReq, &stW), DM_PERM);

    /* UI peer relay strips spoofed mobile_takeover and replaces hop_count:0 -> hop_count:1 */
    memset(&g_stPeerWire, 0, sizeof(g_stPeerWire));
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"proj_id\":%lld,\"peer_id\":\"dev-remote-ok\",\"hop_count\":0,"
                   "\"mobile_takeover\":true,\"method\":\"Page.reload\"}",
                   (long long)g_stEnv.i64ProjID);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, BF_RPC_TOOL_BROWSER_CDP, acReq, &stW), DM_OK);
    CHECK(NULL == strstr(g_stPeerWire.acLastReq, "\"mobile_takeover\""));
    CHECK(NULL == strstr(g_stPeerWire.acLastReq, "\"hop_count\":0"));
    CHECK(NULL != strstr(g_stPeerWire.acLastReq, "\"hop_count\":1"));
    printf("  [PASS] BF-762: atomic 5657 takeover.resolve CAS + unlock + mobile/peer re-blocked\n");
  }

  bf__rpc_handle_ws_close(u64ShellConn);
}

int main(void)
{
  char acDir[256];
  char acDb[320];
  bf_svc_sec_hooks_st stSec;
  bf_biz_workspace_hooks_st stWs;
  bf_biz_chat_hooks_st stChat;
  bf_biz_tool_opt_st stTool;
  bf_biz_cluster_opt_st stCl;
  bf_svc_sync_opt_st stSync;
  bf_svc_sync_transport_hooks_st stTr;
  bf_api_local_rpc_opt_st stRpc;
  bf_api_mcp_opt_st stMcp;
  char acTokTurbo[128];
  char acTokTag[128];
  uint16 u16Port = 0u;
  int iTry = 0;
  int iRc = DM_OK;
  size_t uLeak = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  memset(&g_stEnv, 0, sizeof(g_stEnv));
  memset(&g_stShellCap, 0, sizeof(g_stShellCap));
  g_stEnv.u64MonoMs = 200000ull;
  {
    const char *pcTmp = getenv("TEMP");
    if ((NULL == pcTmp) || ('\0' == pcTmp[0]))
      pcTmp = getenv("TMPDIR");
    if ((NULL == pcTmp) || ('\0' == pcTmp[0]))
      pcTmp = "/tmp";
    (void)snprintf(acDir, sizeof(acDir), "%s/bf756_762_test_%llu", pcTmp,
                   (unsigned long long)dm_hrtime());
  }
  (void)snprintf(acDb, sizeof(acDb), "%s/t.db", acDir);
  CHECK_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);

  CHECK_EQ(dm_link_init(), DM_OK);
  CHECK_EQ(dm_db_open(acDb), DM_OK);
  CHECK_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  CHECK_EQ(bf_svc_push_init(NULL), DM_OK);
  CHECK_EQ(bf_svc_proc_init(NULL), DM_OK);
  memset(&stSec, 0, sizeof(stSec));
  stSec.pcDataDir = acDir;
  stSec.bIsolatedSecrets = DM_TRUE;
  CHECK_EQ(bf_svc_sec_init(&stSec), DM_OK);
  memset(&stWs, 0, sizeof(stWs));
  stWs.pcLocalDeviceID = "dev_local";
  stWs.pcLocalOs = dm_os_platform_tag();
  stWs.pcBackupDir = acDir;
  CHECK_EQ(bf_biz_workspace_init(&stWs), DM_OK);
  memset(&stChat, 0, sizeof(stChat));
  stChat.pcLocalDeviceID = "dev_local";
  CHECK_EQ(bf_biz_chat_init(&stChat), DM_OK);
  CHECK_EQ(bf_biz_task_init(NULL), DM_OK);
  memset(&stTool, 0, sizeof(stTool));
  stTool.pcDataDir = acDir;
  CHECK_EQ(bf_biz_tool_init(&stTool), DM_OK);
  CHECK_EQ(bf_biz_tool_migrate_db(dm_db_init_handle()), DM_OK);
  memset(&stSync, 0, sizeof(stSync));
  stSync.pcLocalDeviceID = "dev_local";
  CHECK_EQ(bf_svc_sync_init(&stSync), DM_OK);
  memset(&stCl, 0, sizeof(stCl));
  stCl.pcLocalDeviceID = "dev_local";
  stCl.pcLocalName = "LocalHost";
  stCl.pcLocalOs = dm_os_platform_tag();
  stCl.pcLocalFormFactor = "desktop";
  stCl.u32LocalRoleTier = 20u;
  stCl.pcLocalHarnessesJson = "[]";
  stCl.eInitialRole = BF_CROLE_PRIMARY;
  CHECK_EQ(bf_biz_cluster_init(&stCl), DM_OK);
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.pcLocalDeviceID = "dev_local";
  stRpc.pcDataDir = acDir;
  CHECK_EQ(bf_api_local_rpc_init(&stRpc), DM_OK);
  dm_set_init_phase(DM_FALSE);
  memset(&stTr, 0, sizeof(stTr));
  CHECK_EQ(bf_svc_sync_transport_start(0u, &stTr), DM_OK);
  CHECK_EQ(sync_peer_register("dev-remote-ok", NULL, DM_TRUE, mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev-remote-ok", DM_TRUE);

  {
    bf_ws_proj_create_req_st stPR;
    memset(&stPR, 0, sizeof(stPR));
    stPR.pcName = "BF756Proj";
    stPR.pcWorkDir = acDir;
    g_stEnv.bAsyncDone = DM_FALSE;
    CHECK_EQ(bf_ws_proj_create(&stPR, on_proj_created, &g_stEnv), DM_OK);
    wait_async(&g_stEnv);
    CHECK_EQ(g_stEnv.iAsyncRc, DM_OK);
    g_stEnv.i64ProjID = g_stEnv.i64AsyncID;
  }

  CHECK_EQ(create_bot(g_stEnv.i64ProjID, "TurboWorker", "Regular dev bot", "turbo",
                      &g_stEnv.i64TurboBot),
           0);
  CHECK_EQ(create_bot(g_stEnv.i64ProjID, "BrowserWorker", "Dev <mcp_tools:browser>", "default",
                      &g_stEnv.i64TagBot),
           0);
  CHECK_EQ(gate_token_issue(g_stEnv.i64ProjID, g_stEnv.i64TurboBot, acTokTurbo, sizeof(acTokTurbo)),
           DM_OK);
  CHECK_EQ(gate_token_issue(g_stEnv.i64ProjID, g_stEnv.i64TagBot, acTokTag, sizeof(acTokTag)),
           DM_OK);

  for (iTry = 0; iTry < 16; iTry++)
  {
    u16Port = (uint16)(29000u + (uint16)((dm_hrtime() + (uint64)iTry * 41ull) % 10000ull));
    memset(&stMcp, 0, sizeof(stMcp));
    stMcp.u16Port = u16Port;
    stMcp.u32RateLimitPerSec = 100u;
    stMcp.bPreserveHttpConfig = DM_TRUE;
    stMcp.pfBrowserCdp = bf_api_local_rpc_browser_cdp;
    stMcp.pfBrowserCdpEx = bf_api_local_rpc_browser_cdp_ex;
    stMcp.pfBrowserAct = bf_api_local_rpc_browser_act;
    stMcp.pfNowMonoMs = hook_mono_ms;
    stMcp.pvUser = &g_stEnv;
    iRc = bf_api_mcp_start(&stMcp);
    if (DM_OK == iRc)
      break;
  }
  CHECK_EQ(iRc, DM_OK);

  verify_mcp_schemas_and_exposure(u16Port, acTokTurbo, acTokTag);
  verify_peer_mobile_act_and_takeover(u16Port, acTokTurbo);

  bf_api_mcp_stop();
  bf_svc_sync_transport_stop();
  run_loop_ms(20u);
  bf_api_local_rpc_fini();
  bf_svc_proc_fini();
  run_loop_ms(30u);
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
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
  for (iTry = 0; iTry < 8; iTry++)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_loop_close(dm_default_loop());

  uLeak = dm_mem_leaked_bytes();
  CHECK_EQ(uLeak, 0u);
  printf("test_bf756_762_browser_mcp_peer: ALL PASSED (leaked=0B)\n");
  return 0;
}
