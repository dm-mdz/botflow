/**
 ******************************************************************************
 * @file    test_bf1083_mcp_util_whitelist.c
 * @brief   BF-1083 Director-only MCP botflow_proj_set_utilization_whitelist
 *          unit test suite (0B leak):
 *          - tools/list role slicing (54u; Director sees tool, Foreman/Worker do not)
 *          - Director dry_run=true read (no mutation)
 *          - Director write excluded_bot_ids (dedup + effective_total/pct + persistence)
 *          - Director write excluded_roles + CAS expected_updated_at_ms conflict
 *          - Foreman & Worker rejected 403 / BF_MCP_E_FORBIDDEN (write & dry_run)
 *          - Cross-project proj_id rejected 403 / BF_MCP_E_FORBIDDEN
 *          - Invalid arguments rejected 400 / BF_MCP_E_BAD_REQ
 *          - Follower forwards BF_RPC_TASK_UTILIZATION_WHITELIST_SET (6160) to primary
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "api/mcp_server/bf_api_mcp.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_priv.h"
#include "biz/task/bf_biz_task.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/sync/bf_wire_gen.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/link.h>
#include <dm/link_http.h>
#include <dm/mem.h>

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

typedef struct bf1083_env
{
  int64 i64ProjA;
  int64 i64ProjB;
  int64 i64DirA;
  int64 i64ForemanA;
  int64 i64Worker1;
  int64 i64Worker2;
  int64 i64BotB;
  char acProjAUid[BF_WS_UID_CAP];
  char acDirAUid[BF_CHAT_UID_CAP];
  char acWorker2Uid[BF_CHAT_UID_CAP];
  uint64 u64FakeMonoMs;
  bool_t bDone;
  int iRc;
  int64 i64ID;
  char acLastUid[BF_WS_UID_CAP];
  uint32 u32FwdCount;
  uint32 u32FwdRespMode;
  char acLastFwdJson[1024];
} bf1083_env_st;

static bf1083_env_st g_stE;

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
  int iHttpStatus;
  char acBody[60000];
  size_t uBodyLen;
  bool_t bDone;
  int iErr;
} http_cli_st;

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

static void cli_on_close(dm_io dm_handle_st *pstH)
{
  (void)pstH;
}

static void cli_finish(dm_io http_cli_st *pstC)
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
  http_cli_st *pstC = container_of(pstT, http_cli_st, stTimer);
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

static void cli_try_parse(dm_io http_cli_st *pstC)
{
  char *pcHdrEnd = strstr(pstC->acResp, "\r\n\r\n");
  const char *pcCL = NULL;
  long lCL = -1;
  size_t uHdr = 0u;
  size_t uAvail = 0u;

  if (NULL == pcHdrEnd)
    return;
  (void)sscanf(pstC->acResp, "HTTP/1.%*d %d", &pstC->iHttpStatus);
  uHdr = (size_t)((pcHdrEnd + 4) - pstC->acResp);
  uAvail = pstC->uRespLen - uHdr;
  pcCL = strstr(pstC->acResp, "Content-Length:");
  if (NULL == pcCL)
    pcCL = strstr(pstC->acResp, "content-length:");
  if ((NULL != pcCL) && (pcCL < pcHdrEnd))
    lCL = strtol(pcCL + 15, NULL, 10);
  if ((lCL >= 0) && (uAvail >= (size_t)lCL))
  {
    size_t uCopy =
        ((size_t)lCL < (sizeof(pstC->acBody) - 1u)) ? (size_t)lCL : (sizeof(pstC->acBody) - 1u);
    if (uCopy > 0u)
      memcpy(pstC->acBody, pstC->acResp + uHdr, uCopy);
    pstC->acBody[uCopy] = '\0';
    pstC->uBodyLen = uCopy;
    cli_finish(pstC);
  }
}

static void cli_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead, dm_in const dm_buf_st *pstB)
{
  http_cli_st *pstC = (http_cli_st *)pstS->data;
  if (nRead > 0)
  {
    size_t uRoom = sizeof(pstC->acResp) - 1u - pstC->uRespLen;
    size_t uCopy = ((size_t)nRead < uRoom) ? (size_t)nRead : uRoom;
    if (uCopy > 0u)
    {
      memcpy(pstC->acResp + pstC->uRespLen, pstB->base, uCopy);
      pstC->uRespLen += uCopy;
      pstC->acResp[pstC->uRespLen] = '\0';
    }
    cli_try_parse(pstC);
  }
  else
  {
    cli_try_parse(pstC);
    cli_finish(pstC);
  }
  dm_free_tag(pstB->base);
}

static void cli_on_write(dm_io dm_write_st *pstW, dm_in int iSt)
{
  http_cli_st *pstC = (http_cli_st *)pstW->data;
  if (0 != iSt)
  {
    pstC->iErr = DM_IO;
    cli_finish(pstC);
  }
}

static void cli_on_connect(dm_io dm_connect_st *pstReq, dm_in int iSt)
{
  http_cli_st *pstC = (http_cli_st *)pstReq->data;
  dm_buf_st stB;
  if (0 != iSt)
  {
    pstC->iErr = DM_IO;
    cli_finish(pstC);
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, cli_on_alloc, cli_on_read);
  stB = dm_buf_init(pstC->pcReq, (uint32)pstC->uReqLen);
  pstC->stWrite.data = pstC;
  (void)dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stB, 1u, cli_on_write);
}

static int http_post_mcp(dm_in uint16 u16Port, dm_in const char *pcTok, dm_in const char *pcBody,
                         dm_out int *piStatus, dm_out char *pcRespOut, dm_in size_t uRespCap)
{
  http_cli_st *pstC = (http_cli_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_MEM_TAG_HTTP);
  struct sockaddr_in stAddr;
  size_t uBodyLen = strlen(pcBody);
  int iN = 0;
  int iRc = DM_OK;

  if (NULL == pstC)
    return DM_ALLOC;
  pstC->pcReq = (char *)dm_malloc_tag(uBodyLen + 512u, BF_MEM_TAG_HTTP);
  if (NULL == pstC->pcReq)
  {
    dm_free_tag(pstC);
    return DM_ALLOC;
  }
  iN = snprintf(pstC->pcReq, uBodyLen + 512u,
                "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                "Authorization: Bearer %s\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                (unsigned)u16Port, pcTok, uBodyLen, pcBody);
  pstC->uReqLen = (size_t)iN;

  (void)dm_tcp_init(dm_default_loop(), &pstC->stTcp);
  (void)dm_timer_init(dm_default_loop(), &pstC->stTimer);
  pstC->stTcp.data = pstC;
  pstC->stConn.data = pstC;
  (void)dm_timer_start(&pstC->stTimer, cli_on_timeout, 5000u, 0u);
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  (void)dm_tcp_connect(&pstC->stConn, &pstC->stTcp, (const struct sockaddr *)&stAddr,
                       cli_on_connect);
  while (DM_TRUE != pstC->bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  for (int iI = 0; iI < 6; iI++)
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);

  *piStatus = pstC->iHttpStatus;
  bf_str_copy(pcRespOut, uRespCap, pstC->acBody);
  iRc = pstC->iErr;
  dm_free_tag(pstC->pcReq);
  dm_free_tag(pstC);
  return iRc;
}

static int parse_rpc_err_code(dm_in const char *pcResp)
{
  dm_json_doc_t *pstD = dm_json_read(pcResp, strlen(pcResp), 65536u, NULL);
  int iCode = 0;
  if (NULL != pstD)
  {
    iCode = (int)dm_json_int(dm_json_doc_root(pstD), "/error/code", 0);
    dm_json_doc_free(pstD);
  }
  return iCode;
}

static dm_json_doc_t *parse_tool_payload(dm_in const char *pcResp)
{
  dm_json_doc_t *pstOuter = dm_json_read(pcResp, strlen(pcResp), 65536u, NULL);
  dm_json_doc_t *pstInner = NULL;
  const char *pcText = NULL;
  if (NULL != pstOuter)
  {
    pcText = dm_json_str(dm_json_doc_root(pstOuter), "/result/content/0/text", "");
    if ('\0' != pcText[0])
      pstInner = dm_json_read(pcText, strlen(pcText), 65536u, NULL);
    dm_json_doc_free(pstOuter);
  }
  return pstInner;
}

static bool_t hook_is_manager(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)pvUser;
  return ((i64ProjID == g_stE.i64ProjA) && (i64BotID == g_stE.i64DirA)) ? DM_TRUE : DM_FALSE;
}

static bool_t hook_is_foreman(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)pvUser;
  return ((i64ProjID == g_stE.i64ProjA) && (i64BotID == g_stE.i64ForemanA)) ? DM_TRUE : DM_FALSE;
}

static uint64 hook_mono_ms(dm_io void *pvUser)
{
  (void)pvUser;
  return g_stE.u64FakeMonoMs;
}

static void on_proj_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstRes,
                            dm_io void *pvUser)
{
  (void)pvUser;
  g_stE.iRc = iRc;
  g_stE.i64ID = (NULL != pstRes) ? pstRes->i64ID : 0;
  bf_str_copy(g_stE.acLastUid, sizeof(g_stE.acLastUid), (NULL != pstRes) ? pstRes->acProjUID : "");
  g_stE.bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_proj_got(dm_in int iRc, dm_in const bf_proj_st *pstP, dm_io void *pvUser)
{
  (void)pvUser;
  g_stE.iRc = iRc;
  g_stE.i64ID = (NULL != pstP) ? pstP->i64ID : 0;
  g_stE.bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstB,
                           dm_io void *pvUser)
{
  (void)pvUser;
  g_stE.iRc = iRc;
  g_stE.i64ID = (NULL != pstB) ? pstB->i64BotID : 0;
  bf_str_copy(g_stE.acLastUid, sizeof(g_stE.acLastUid), (NULL != pstB) ? pstB->acBotUID : "");
  g_stE.bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_timer_stop(dm_io dm_timer_st *pstT)
{
  dm_close((dm_handle_st *)pstT, cli_on_close);
  dm_stop(dm_default_loop());
}

static void run_loop_ms(dm_in uint32 u32Ms)
{
  dm_timer_st stT;
  (void)dm_timer_init(dm_default_loop(), &stT);
  (void)dm_timer_start(&stT, on_timer_stop, u32Ms, 0u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static int mock_primary_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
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
    uint32 u32ReqID = (u32PayLen >= 4u) ? get_u32_be(pu8Pay) : 0u;
    const uint8 *pu8Json = (const uint8 *)memchr(pu8Pay, '{', u32PayLen);
    char acResp[1024];
    size_t uSrcL = strlen(pcPeerID);
    size_t uDstL = strlen(g_stSync.acLocalDevID);
    size_t uRespL = 0u;
    uint8 *pu8R = NULL;

    if (0u == g_stE.u32FwdRespMode)
    {
      (void)snprintf(acResp, sizeof(acResp),
                     "{\"ok\":true,\"proj_id\":9999,\"proj_uid\":\"%s\",\"forwarded\":true,"
                     "\"excluded_bot_uids\":[\"%s\",\"%s\"],"
                     "\"utilization\":{\"effective_total\":2,\"effective_pct\":50,"
                     "\"excluded_bot_ids\":[88881,88882]}}",
                     g_stE.acProjAUid, g_stE.acWorker2Uid, g_stE.acDirAUid);
    }
    else
    {
      (void)snprintf(acResp, sizeof(acResp),
                     "{\"ok\":true,\"proj_id\":9999,\"forwarded\":true,"
                     "\"utilization\":{\"effective_total\":3,\"effective_pct\":33,"
                     "\"excluded_bot_ids\":[77771],\"excluded_bot_uids\":[\"%s\"]}}",
                     g_stE.acWorker2Uid);
    }
    uRespL = strlen(acResp);
    pu8R = (uint8 *)dm_malloc_tag(10u + uSrcL + uDstL + uRespL, BF_MEM_TAG_HTTP);

    g_stE.u32FwdCount++;
    g_stE.acLastFwdJson[0] = '\0';
    if (NULL != pu8Json)
    {
      size_t uJL = (size_t)((pu8Pay + u32PayLen) - pu8Json);
      if (uJL >= sizeof(g_stE.acLastFwdJson))
        uJL = sizeof(g_stE.acLastFwdJson) - 1u;
      memcpy(g_stE.acLastFwdJson, pu8Json, uJL);
      g_stE.acLastFwdJson[uJL] = '\0';
    }
    if (NULL != pu8R)
    {
      put_u32_be(pu8R, u32ReqID);
      put_u32_be(pu8R + 4u, 0u);
      pu8R[8u] = (uint8)uSrcL;
      pu8R[9u] = (uint8)uDstL;
      memcpy(pu8R + 10u, pcPeerID, uSrcL);
      memcpy(pu8R + 10u + uSrcL, g_stSync.acLocalDevID, uDstL);
      memcpy(pu8R + 10u + uSrcL + uDstL, acResp, uRespL);
      sync__rpc_on_frame(pcPeerID, BF_SYNC_RPC_OP_RESP, 0u, pu8R,
                         (uint32)(10u + uSrcL + uDstL + uRespL));
      dm_free_tag(pu8R);
    }
  }
  return DM_OK;
}

static int call_wl_tool(dm_in uint16 u16Port, dm_in const char *pcTok, dm_in int iReqId,
                        dm_in const char *pcArgsJson, dm_out int *piStatus, dm_out char *pcResp,
                        dm_in size_t uCap)
{
  char acBody[2048];
  g_stE.u64FakeMonoMs += 1500ull;
  (void)snprintf(acBody, sizeof(acBody),
                 "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_proj_set_utilization_whitelist\","
                 "\"arguments\":%s}}",
                 iReqId, pcArgsJson);
  return http_post_mcp(u16Port, pcTok, acBody, piStatus, pcResp, uCap);
}

static int run_suite(dm_in uint16 u16Port, dm_in const char *pcTokDir, dm_in const char *pcTokFor,
                     dm_in const char *pcTokWork)
{
  char *pcResp = (char *)dm_malloc_tag(60000u, BF_MEM_TAG_HTTP);
  char acArgs[512];
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  int iSt = 0;
  int64 i64UpdMs = 0;

  ASSERT_TRUE(NULL != pcResp);
  ASSERT_EQ(BF_MCP_BUILTIN_TOOL_COUNT, 54u);

  /* 1. Role-sliced tools/list: Director sees tool; Foreman & Worker do NOT */
  g_stE.u64FakeMonoMs += 1500ull;
  ASSERT_EQ(http_post_mcp(u16Port, pcTokDir,
                          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}", &iSt, pcResp,
                          60000u),
            DM_OK);
  ASSERT_EQ(iSt, 200);
  ASSERT_TRUE(NULL != strstr(pcResp, "\"name\":\"botflow_proj_set_utilization_whitelist\""));
  ASSERT_TRUE(NULL != strstr(pcResp, "\"excluded_bot_ids\""));
  ASSERT_TRUE(NULL != strstr(pcResp, "\"dry_run\""));

  g_stE.u64FakeMonoMs += 1500ull;
  ASSERT_EQ(http_post_mcp(u16Port, pcTokFor,
                          "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}", &iSt, pcResp,
                          60000u),
            DM_OK);
  ASSERT_EQ(iSt, 200);
  ASSERT_TRUE(NULL == strstr(pcResp, "botflow_proj_set_utilization_whitelist"));

  g_stE.u64FakeMonoMs += 1500ull;
  ASSERT_EQ(http_post_mcp(u16Port, pcTokWork,
                          "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/list\"}", &iSt, pcResp,
                          60000u),
            DM_OK);
  ASSERT_EQ(iSt, 200);
  ASSERT_TRUE(NULL == strstr(pcResp, "botflow_proj_set_utilization_whitelist"));

  /* 2. Director dry_run=true read PASS (1 active / 4 total -> 25%, 0 mutation) */
  ASSERT_EQ(call_wl_tool(u16Port, pcTokDir, 10, "{\"dry_run\":true}", &iSt, pcResp, 60000u), DM_OK);
  ASSERT_EQ(iSt, 200);
  pstDoc = parse_tool_payload(pcResp);
  ASSERT_TRUE(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  ASSERT_TRUE(DM_TRUE == dm_json_bool(pstR, "/ok", DM_FALSE));
  ASSERT_TRUE(DM_TRUE == dm_json_bool(pstR, "/dry_run", DM_FALSE));
  ASSERT_EQ(dm_json_int(pstR, "/proj_id", 0), g_stE.i64ProjA);
  ASSERT_EQ(dm_json_int(pstR, "/utilization/total_bots", 0), 4);
  ASSERT_EQ(dm_json_int(pstR, "/utilization/effective_total", 0), 4);
  ASSERT_EQ(dm_json_int(pstR, "/utilization/effective_pct", -1), 25);
  dm_json_doc_free(pstDoc);

  /* 3. Director write excluded_bot_ids (with duplicate + same-project proj_id) -> 1/2 = 50% */
  (void)snprintf(acArgs, sizeof(acArgs), "{\"proj_id\":%lld,\"excluded_bot_ids\":[%lld,%lld,%lld]}",
                 (long long)g_stE.i64ProjA, (long long)g_stE.i64DirA, (long long)g_stE.i64Worker2,
                 (long long)g_stE.i64DirA);
  ASSERT_EQ(call_wl_tool(u16Port, pcTokDir, 11, acArgs, &iSt, pcResp, 60000u), DM_OK);
  ASSERT_EQ(iSt, 200);
  pstDoc = parse_tool_payload(pcResp);
  ASSERT_TRUE(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  ASSERT_TRUE(DM_TRUE == dm_json_bool(pstR, "/ok", DM_FALSE));
  ASSERT_EQ(dm_json_int(pstR, "/utilization/effective_total", 0), 2);
  ASSERT_EQ(dm_json_int(pstR, "/utilization/effective_pct", -1), 50);
  i64UpdMs = dm_json_int(pstR, "/utilization/updated_at_ms", 0);
  ASSERT_TRUE(i64UpdMs > 0);
  dm_json_doc_free(pstDoc);

  /* Confirm persistence via dry_run=true */
  ASSERT_EQ(call_wl_tool(u16Port, pcTokDir, 12, "{\"dry_run\":true}", &iSt, pcResp, 60000u), DM_OK);
  ASSERT_EQ(iSt, 200);
  pstDoc = parse_tool_payload(pcResp);
  ASSERT_TRUE(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  ASSERT_EQ(dm_json_int(pstR, "/utilization/effective_total", 0), 2);
  ASSERT_EQ(dm_json_int(pstR, "/utilization/effective_pct", -1), 50);
  ASSERT_EQ(dm_json_int(pstR, "/utilization/updated_at_ms", 0), i64UpdMs);
  dm_json_doc_free(pstDoc);

  /* CAS stale expected_updated_at_ms fails closed without mutating */
  (void)snprintf(acArgs, sizeof(acArgs),
                 "{\"excluded_bot_ids\":[],\"expected_updated_at_ms\":%lld}",
                 (long long)(i64UpdMs - 1));
  ASSERT_EQ(call_wl_tool(u16Port, pcTokDir, 13, acArgs, &iSt, pcResp, 60000u), DM_OK);
  ASSERT_EQ(parse_rpc_err_code(pcResp), DM_BUSY);
  ASSERT_EQ(call_wl_tool(u16Port, pcTokDir, 14, "{\"dry_run\":true}", &iSt, pcResp, 60000u), DM_OK);
  ASSERT_EQ(iSt, 200);
  pstDoc = parse_tool_payload(pcResp);
  ASSERT_TRUE(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  ASSERT_EQ(dm_json_int(pstR, "/utilization/effective_total", 0), 2);
  dm_json_doc_free(pstDoc);

  /* 4. Foreman & Worker rejected 403 / BF_MCP_E_FORBIDDEN (both write & dry_run) */
  ASSERT_EQ(call_wl_tool(u16Port, pcTokFor, 20, "{\"excluded_bot_ids\":[]}", &iSt, pcResp, 60000u),
            DM_OK);
  ASSERT_EQ(iSt, 403);
  ASSERT_EQ(parse_rpc_err_code(pcResp), BF_MCP_E_FORBIDDEN);

  ASSERT_EQ(call_wl_tool(u16Port, pcTokFor, 21, "{\"dry_run\":true}", &iSt, pcResp, 60000u), DM_OK);
  ASSERT_EQ(iSt, 403);
  ASSERT_EQ(parse_rpc_err_code(pcResp), BF_MCP_E_FORBIDDEN);

  ASSERT_EQ(call_wl_tool(u16Port, pcTokWork, 22, "{\"excluded_bot_ids\":[]}", &iSt, pcResp, 60000u),
            DM_OK);
  ASSERT_EQ(iSt, 403);
  ASSERT_EQ(parse_rpc_err_code(pcResp), BF_MCP_E_FORBIDDEN);

  ASSERT_EQ(call_wl_tool(u16Port, pcTokWork, 23, "{\"dry_run\":true}", &iSt, pcResp, 60000u),
            DM_OK);
  ASSERT_EQ(iSt, 403);
  ASSERT_EQ(parse_rpc_err_code(pcResp), BF_MCP_E_FORBIDDEN);

  /* 5. Cross-project proj_id rejected 403 / BF_MCP_E_FORBIDDEN */
  (void)snprintf(acArgs, sizeof(acArgs), "{\"proj_id\":%lld,\"excluded_bot_ids\":[]}",
                 (long long)g_stE.i64ProjB);
  ASSERT_EQ(call_wl_tool(u16Port, pcTokDir, 30, acArgs, &iSt, pcResp, 60000u), DM_OK);
  ASSERT_EQ(iSt, 403);
  ASSERT_EQ(parse_rpc_err_code(pcResp), BF_MCP_E_FORBIDDEN);

  (void)snprintf(acArgs, sizeof(acArgs), "{\"proj_id\":%lld,\"dry_run\":true}",
                 (long long)g_stE.i64ProjB);
  ASSERT_EQ(call_wl_tool(u16Port, pcTokDir, 31, acArgs, &iSt, pcResp, 60000u), DM_OK);
  ASSERT_EQ(iSt, 403);
  ASSERT_EQ(parse_rpc_err_code(pcResp), BF_MCP_E_FORBIDDEN);

  /* 6. Invalid arguments rejected 400 / BF_MCP_E_BAD_REQ */
  {
    static const char *const s_apcBad[] = {
        "{}",
        "{\"excluded_bot_ids\":[-1]}",
        "{\"excluded_bot_ids\":[0]}",
        "{\"excluded_bot_ids\":123}",
        "{\"excluded_roles\":\"qa\"}",
        "{\"excluded_bot_ids\":[],\"dry_run\":\"yes\"}",
        "{\"excluded_bot_ids\":[],\"expected_updated_at_ms\":-5}",
        "{\"excluded_bot_ids\":[],\"unknown_field\":1}",
    };
    for (size_t uI = 0u; uI < (sizeof(s_apcBad) / sizeof(s_apcBad[0])); uI++)
    {
      ASSERT_EQ(
          call_wl_tool(u16Port, pcTokDir, (int)(40u + uI), s_apcBad[uI], &iSt, pcResp, 60000u),
          DM_OK);
      ASSERT_EQ(iSt, 400);
      ASSERT_EQ(parse_rpc_err_code(pcResp), BF_MCP_E_BAD_REQ);
    }
  }

  /* 7. BF-1111: Follower forwards 6160 using proj_uid + excluded_bot_uids (0 raw numeric PKs)
   *    and remaps divergent Primary numeric IDs back to follower local IDs. */
  g_stCluster.stStatus.eRole = BF_CROLE_FOLLOWER_SYNCED;
  bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
              sizeof(g_stCluster.stStatus.acPrimaryDeviceID), "dev_primary");
  bf_svc_sync_set_epoch(1u, DM_FALSE);
  bf_svc_sync_set_primary("dev_primary");
  ASSERT_EQ(sync_peer_register("dev_primary", NULL, DM_TRUE, mock_primary_tx, NULL), DM_OK);
  sync_peer_set_authed("dev_primary", DM_TRUE);

  /* 7a. Foreign-project bot_id rejected BEFORE forwarding (0 wire frames) */
  g_stE.u32FwdCount = 0u;
  (void)snprintf(acArgs, sizeof(acArgs), "{\"excluded_bot_ids\":[%lld]}", (long long)g_stE.i64BotB);
  ASSERT_EQ(call_wl_tool(u16Port, pcTokDir, 48, acArgs, &iSt, pcResp, 60000u), DM_OK);
  ASSERT_TRUE((403 == iSt) || (400 == iSt));
  ASSERT_EQ(g_stE.u32FwdCount, 0u);

  /* 7b. Unknown nonexistent bot_id rejected 400 BEFORE forwarding (0 wire frames) */
  (void)snprintf(acArgs, sizeof(acArgs), "{\"excluded_bot_ids\":[999999]}");
  ASSERT_EQ(call_wl_tool(u16Port, pcTokDir, 49, acArgs, &iSt, pcResp, 60000u), DM_OK);
  ASSERT_EQ(iSt, 400);
  ASSERT_EQ(parse_rpc_err_code(pcResp), BF_MCP_E_BAD_REQ);
  ASSERT_EQ(g_stE.u32FwdCount, 0u);

  /* 7c. Valid follower->primary forward: wire has proj_uid + excluded_bot_uids, ZERO numeric IDs;
   *     response remaps Primary proj_id=9999 & excluded_bot_ids=[88881,88882] -> local IDs! */
  g_stE.u32FwdCount = 0u;
  g_stE.u32FwdRespMode = 0u;
  (void)snprintf(acArgs, sizeof(acArgs),
                 "{\"excluded_bot_ids\":[%lld,%lld],\"excluded_roles\":[\"qa\"]}",
                 (long long)g_stE.i64Worker2, (long long)g_stE.i64DirA);
  ASSERT_EQ(call_wl_tool(u16Port, pcTokDir, 50, acArgs, &iSt, pcResp, 60000u), DM_OK);
  ASSERT_EQ(iSt, 200);
  ASSERT_EQ(g_stE.u32FwdCount, 1u);
  ASSERT_TRUE(NULL != strstr(g_stE.acLastFwdJson, "\"proj_uid\":\""));
  ASSERT_TRUE(NULL != strstr(g_stE.acLastFwdJson, g_stE.acProjAUid));
  ASSERT_TRUE(NULL != strstr(g_stE.acLastFwdJson, "\"excluded_bot_uids\":["));
  ASSERT_TRUE(NULL != strstr(g_stE.acLastFwdJson, g_stE.acWorker2Uid));
  ASSERT_TRUE(NULL != strstr(g_stE.acLastFwdJson, g_stE.acDirAUid));
  ASSERT_TRUE(NULL != strstr(g_stE.acLastFwdJson, "\"excluded_roles\":[\"qa\"]"));
  ASSERT_TRUE(NULL == strstr(g_stE.acLastFwdJson, "\"proj_id\""));
  ASSERT_TRUE(NULL == strstr(g_stE.acLastFwdJson, "\"excluded_bot_ids\""));
  pstDoc = parse_tool_payload(pcResp);
  ASSERT_TRUE(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  ASSERT_TRUE(DM_TRUE == dm_json_bool(pstR, "/forwarded", DM_FALSE));
  ASSERT_EQ(dm_json_int(pstR, "/proj_id", 0), g_stE.i64ProjA);
  {
    const dm_json_val_t *pstUtil = dm_json_obj_get(pstR, "utilization");
    const dm_json_val_t *pstIds =
        (NULL != pstUtil) ? dm_json_obj_get(pstUtil, "excluded_bot_ids") : NULL;
    int64 i64B0 = 0, i64B1 = 0;
    ASSERT_TRUE((NULL != pstIds) && (DM_JSON_ARR == dm_json_val_type(pstIds)));
    ASSERT_EQ(dm_json_arr_size(pstIds), 2u);
    ASSERT_TRUE(DM_TRUE == dm_json_val_int(dm_json_arr_get(pstIds, 0u), &i64B0));
    ASSERT_TRUE(DM_TRUE == dm_json_val_int(dm_json_arr_get(pstIds, 1u), &i64B1));
    ASSERT_EQ(i64B0, g_stE.i64Worker2);
    ASSERT_EQ(i64B1, g_stE.i64DirA);
  }
  dm_json_doc_free(pstDoc);

  /* 7d. Fallback remap when Primary nests excluded_bot_uids under /utilization/excluded_bot_uids */
  g_stE.u32FwdRespMode = 1u;
  (void)snprintf(acArgs, sizeof(acArgs), "{\"excluded_bot_ids\":[%lld]}",
                 (long long)g_stE.i64Worker2);
  ASSERT_EQ(call_wl_tool(u16Port, pcTokDir, 51, acArgs, &iSt, pcResp, 60000u), DM_OK);
  ASSERT_EQ(iSt, 200);
  ASSERT_EQ(g_stE.u32FwdCount, 2u);
  pstDoc = parse_tool_payload(pcResp);
  ASSERT_TRUE(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  ASSERT_EQ(dm_json_int(pstR, "/proj_id", 0), g_stE.i64ProjA);
  {
    const dm_json_val_t *pstUtil = dm_json_obj_get(pstR, "utilization");
    const dm_json_val_t *pstIds =
        (NULL != pstUtil) ? dm_json_obj_get(pstUtil, "excluded_bot_ids") : NULL;
    int64 i64B0 = 0;
    ASSERT_TRUE((NULL != pstIds) && (DM_JSON_ARR == dm_json_val_type(pstIds)));
    ASSERT_EQ(dm_json_arr_size(pstIds), 1u);
    ASSERT_TRUE(DM_TRUE == dm_json_val_int(dm_json_arr_get(pstIds, 0u), &i64B0));
    ASSERT_EQ(i64B0, g_stE.i64Worker2);
  }
  dm_json_doc_free(pstDoc);

  dm_free_tag(pcResp);
  return 0;
}

int main(void)
{
  char acDir[256];
  char acDb[320];
  char acTokDir[80];
  char acTokFor[80];
  char acTokWork[80];
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_biz_tool_opt_st stToolOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_svc_sync_opt_st stSyncOpt;
  bf_api_mcp_opt_st stMcpOpt;
  bf_ws_proj_create_req_st stProjReq;
  bf_ws_proj_update_req_st stProjUpd;
  bf_chat_bot_create_in_st stBotReq;
  uint16 u16Port = 0u;
  int iRc = DM_OK;
  int iTry = 0;
  size_t uLeak = 0u;

  memset(&g_stE, 0, sizeof(g_stE));
  g_stE.u64FakeMonoMs = 100000ull;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  ASSERT_EQ(dm_link_init(), DM_OK);

  ASSERT_EQ(bf_test_db_fixture_make_dir("bf1083_mcp", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_bf1083";
  ASSERT_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);
  ASSERT_EQ(bf_svc_sync_transport_start(0u, NULL), DM_OK);
  ASSERT_EQ(bf_svc_sec_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_proc_init(NULL), DM_OK);

  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_bf1083";
  stWsHooks.pcLocalOs = "mac";
  stWsHooks.pcBackupDir = acDir;
  ASSERT_EQ(bf_biz_workspace_init(&stWsHooks), DM_OK);

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_bf1083";
  stChatHooks.pfIsManagerBot = hook_is_manager;
  stChatHooks.pvUser = &g_stE;
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  ASSERT_EQ(bf_biz_task_init(NULL), DM_OK);

  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_biz_tool_init(&stToolOpt), DM_OK);

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_bf1083";
  stClOpt.pcLocalName = "MacBF1083";
  stClOpt.pcLocalOs = "mac";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = 20u;
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  ASSERT_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* Create ProjA & ProjB */
  memset(&stProjReq, 0, sizeof(stProjReq));
  stProjReq.pcName = "ProjA";
  stProjReq.pcStage = "S0";
  stProjReq.pcWorkDir = acDir;
  g_stE.bDone = DM_FALSE;
  ASSERT_EQ(bf_ws_proj_create(&stProjReq, on_proj_created, NULL), DM_OK);
  while (DM_TRUE != g_stE.bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  ASSERT_EQ(g_stE.iRc, DM_OK);
  g_stE.i64ProjA = g_stE.i64ID;
  bf_str_copy(g_stE.acProjAUid, sizeof(g_stE.acProjAUid), g_stE.acLastUid);
  ASSERT_TRUE('\0' != g_stE.acProjAUid[0]);

  stProjReq.pcName = "ProjB";
  g_stE.bDone = DM_FALSE;
  ASSERT_EQ(bf_ws_proj_create(&stProjReq, on_proj_created, NULL), DM_OK);
  while (DM_TRUE != g_stE.bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  ASSERT_EQ(g_stE.iRc, DM_OK);
  g_stE.i64ProjB = g_stE.i64ID;

  /* Create DirectorA, ForemanA, Worker1 (THINKING), Worker2 (IDLE) in ProjA */
  memset(&stBotReq, 0, sizeof(stBotReq));
  stBotReq.i64ProjID = g_stE.i64ProjA;
  stBotReq.pcName = "DirectorA";
  stBotReq.pcRole = "Director";
  stBotReq.pcVendor = "agy";
  stBotReq.pcExecDeviceID = "dev_bf1083";
  g_stE.bDone = DM_FALSE;
  ASSERT_EQ(bf_chat_bot_create(&stBotReq, on_bot_created, NULL), DM_OK);
  while (DM_TRUE != g_stE.bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  g_stE.i64DirA = g_stE.i64ID;
  bf_str_copy(g_stE.acDirAUid, sizeof(g_stE.acDirAUid), g_stE.acLastUid);
  ASSERT_TRUE('\0' != g_stE.acDirAUid[0]);

  memset(&stProjUpd, 0, sizeof(stProjUpd));
  stProjUpd.i64ID = g_stE.i64ProjA;
  stProjUpd.u32Mask = BF_PROJ_PATCH_MANAGER_BOT;
  stProjUpd.i64ManagerBotID = g_stE.i64DirA;
  g_stE.bDone = DM_FALSE;
  ASSERT_EQ(bf_ws_proj_update(&stProjUpd, on_proj_got, NULL), DM_OK);
  while (DM_TRUE != g_stE.bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  ASSERT_EQ(g_stE.iRc, DM_OK);

  stBotReq.pcName = "ForemanA";
  stBotReq.pcRole = "Foreman";
  g_stE.bDone = DM_FALSE;
  ASSERT_EQ(bf_chat_bot_create(&stBotReq, on_bot_created, NULL), DM_OK);
  while (DM_TRUE != g_stE.bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  g_stE.i64ForemanA = g_stE.i64ID;

  stBotReq.pcName = "Worker1";
  stBotReq.pcRole = "Coder";
  g_stE.bDone = DM_FALSE;
  ASSERT_EQ(bf_chat_bot_create(&stBotReq, on_bot_created, NULL), DM_OK);
  while (DM_TRUE != g_stE.bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  g_stE.i64Worker1 = g_stE.i64ID;

  stBotReq.pcName = "Worker2";
  stBotReq.pcRole = "Standby";
  g_stE.bDone = DM_FALSE;
  ASSERT_EQ(bf_chat_bot_create(&stBotReq, on_bot_created, NULL), DM_OK);
  while (DM_TRUE != g_stE.bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  g_stE.i64Worker2 = g_stE.i64ID;
  bf_str_copy(g_stE.acWorker2Uid, sizeof(g_stE.acWorker2Uid), g_stE.acLastUid);
  ASSERT_TRUE('\0' != g_stE.acWorker2Uid[0]);

  /* Create BotB inside ProjB to verify cross-project bot rejection on follower forward */
  stBotReq.i64ProjID = g_stE.i64ProjB;
  stBotReq.pcName = "ForeignBotB";
  stBotReq.pcRole = "Coder";
  g_stE.bDone = DM_FALSE;
  ASSERT_EQ(bf_chat_bot_create(&stBotReq, on_bot_created, NULL), DM_OK);
  while (DM_TRUE != g_stE.bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  g_stE.i64BotB = g_stE.i64ID;

  {
    bf_push_presence_set_st stPres;
    memset(&stPres, 0, sizeof(stPres));
    stPres.i64BotID = g_stE.i64Worker1;
    stPres.eState = BF_BOT_ST_QUEUED;
    stPres.pcExecDeviceID = "dev_bf1083";
    ASSERT_EQ(push_presence_set(&stPres), DM_OK);
    stPres.eState = BF_BOT_ST_THINKING;
    ASSERT_EQ(push_presence_set(&stPres), DM_OK);
  }

  ASSERT_EQ(gate_token_issue(g_stE.i64ProjA, g_stE.i64DirA, acTokDir, sizeof(acTokDir)), DM_OK);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjA, g_stE.i64ForemanA, acTokFor, sizeof(acTokFor)), DM_OK);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjA, g_stE.i64Worker1, acTokWork, sizeof(acTokWork)),
            DM_OK);

  for (iTry = 0; iTry < 16; iTry++)
  {
    u16Port = (uint16)(29500u + (uint16)((dm_hrtime() + (uint64)iTry * 41ull) % 10000ull));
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

  ASSERT_EQ(run_suite(u16Port, acTokDir, acTokFor, acTokWork), 0);

  bf_api_mcp_stop();
  bf_svc_proc_fini();
  run_loop_ms(30u);
  bf_biz_cluster_fini();
  bf_biz_tool_fini();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
  bf_svc_sync_transport_stop();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_link_fini();
  dm_db_close();
  run_loop_ms(50u);
  for (iTry = 0; iTry < 8; iTry++)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak: %zu bytes\n", uLeak);
    return 1;
  }

  printf("=== ALL BF-1083 MCP UTILIZATION WHITELIST TESTS PASSED (leaked=0B) ===\n");
  return 0;
}
