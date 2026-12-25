/**
 ******************************************************************************
 * @file    test_bf732_mcp_proj_create_update.c
 * @brief   BF-732 (#1002 P1) Director MCP botflow_proj_create + botflow_proj_update
 *          deterministic unit test suite covering TC-BF732-01..06:
 *          - TC-BF732-01: tools/list role slicing (Director/Foreman/Worker, RM_ADMIN hidden)
 *          - TC-BF732-02: botflow_proj_create M4 human gate intact & non-director 403
 *          - TC-BF732-03: botflow_proj_update happy path (DB + M3 sync + M2 push hooks)
 *          - TC-BF732-04: validation & botflow_proj_update-only 400/-204002 error mapping
 *          - TC-BF732-05: 8 forbidden fields fail-closed (alone & mixed with valid name)
 *          - TC-BF732-06: anti-spoofing (bidirectional proj_id/id, proj_uid, tier isolation,
 *                         0 DB/hook side effects, positive controls & 3x reject->valid recovery)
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
#include "svc/sync/bf_svc_sync.h"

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

#define ASSERT_STR_EQ(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    if (0 != strcmp((a), (b)))                                                                     \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: '%s' != '%s'\n", __FILE__, __LINE__, (a), (b));               \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct bf732_env
{
  int64 i64ProjA;
  int64 i64ProjB;
  char acProjAUid[BF_WS_UID_CAP];
  char acProjBUid[BF_WS_UID_CAP];
  int64 i64DirA;
  int64 i64ForemanA;
  int64 i64WorkerA;
  uint64 u64FakeMonoMs;
  bool_t bDone;
  int iRc;
  int64 i64ID;
  bf_proj_st stLastProj;
  uint32 u32PushProjUpdated;
  char acLastPushPayload[512];
  uint32 u32SyncProjCount;
  char acLastSyncProjUid[BF_WS_UID_CAP];
} bf732_env_st;

static bf732_env_st g_stE;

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

static void cli_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                        dm_in const dm_buf_st *pstBuf)
{
  http_cli_st *pstC = container_of((dm_tcp_st *)pstS, http_cli_st, stTcp);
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
    cli_try_parse(pstC);
  }
  else if (nRead < 0)
  {
    cli_finish(pstC);
  }
  dm_free_tag(pstBuf->base);
}

static void cli_on_write(dm_io dm_write_st *pstW, dm_in int iStatus)
{
  http_cli_st *pstC = container_of(pstW, http_cli_st, stWrite);
  if (0 != iStatus)
  {
    pstC->iErr = iStatus;
    cli_finish(pstC);
  }
}

static void cli_on_connect(dm_io dm_connect_st *pstConn, dm_in int iStatus)
{
  http_cli_st *pstC = container_of(pstConn, http_cli_st, stConn);
  dm_buf_st stB;
  if (0 != iStatus)
  {
    pstC->iErr = iStatus;
    cli_finish(pstC);
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, cli_on_alloc, cli_on_read);
  stB.base = pstC->pcReq;
  stB.len = (unsigned int)pstC->uReqLen;
  (void)dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stB, 1u, cli_on_write);
}

static int http_post_mcp(dm_in uint16 u16Port, dm_in const char *pcTok, dm_in const char *pcBody,
                         dm_out int *piStatus, dm_out char *pcOut, dm_in size_t uOutCap)
{
  http_cli_st stC;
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
                (unsigned)u16Port, pcTok, uBodyLen, pcBody);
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
  *piStatus = stC.iHttpStatus;
  if ((NULL != pcOut) && (uOutCap > 0u))
  {
    size_t uCopy = (stC.uBodyLen < (uOutCap - 1u)) ? stC.uBodyLen : (uOutCap - 1u);
    if (uCopy > 0u)
      memcpy(pcOut, stC.acBody, uCopy);
    pcOut[uCopy] = '\0';
  }
  return DM_OK;
}

static void on_stop_tm(dm_io dm_timer_st *pstT)
{
  (void)dm_timer_stop(pstT);
  dm_stop(dm_default_loop());
}

static void run_loop_ms(dm_in uint64 u64Ms)
{
  dm_timer_st stT;
  (void)dm_timer_init(dm_default_loop(), &stT);
  (void)dm_timer_start(&stT, on_stop_tm, u64Ms, 0u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  dm_close((dm_handle_st *)&stT, NULL);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static int parse_rpc_err_code(dm_in const char *pcBody)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstD = dm_json_read(pcBody, strlen(pcBody), 0u, &iErr);
  int iCode = 0;
  if (NULL == pstD)
    return 0;
  iCode = (int)dm_json_int(dm_json_doc_root(pstD), "/error/code", 0);
  dm_json_doc_free(pstD);
  return iCode;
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

static int spy_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                         dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)u64ConnID;
  (void)pvUser;
  if ((1u == u16TopicID) && (NULL != pvJson) && (u32Len > 0u))
  {
    size_t uCopy = (u32Len < (sizeof(g_stE.acLastPushPayload) - 1u))
                       ? u32Len
                       : sizeof(g_stE.acLastPushPayload) - 1u;
    memcpy(g_stE.acLastPushPayload, pvJson, uCopy);
    g_stE.acLastPushPayload[uCopy] = '\0';
    if (NULL != strstr(g_stE.acLastPushPayload, "\"event\":\"updated\""))
      g_stE.u32PushProjUpdated++;
  }
  return DM_OK;
}

static int spy_sync_proj_serialize(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                   dm_out char **ppcJsonOut, dm_io void *pvCtx)
{
  dm_json_mut_doc_t *pstD = NULL;
  dm_json_mut_val_t *pstR = NULL;
  size_t uLen = 0u;
  (void)pstDb;
  (void)pvCtx;
  g_stE.u32SyncProjCount++;
  bf_str_copy(g_stE.acLastSyncProjUid, sizeof(g_stE.acLastSyncProjUid),
              (NULL != pcUid) ? pcUid : "");
  pstD = dm_json_mut_new(DM_FALSE);
  if (NULL == pstD)
    return DM_ALLOC;
  pstR = dm_json_mut_obj(pstD);
  dm_json_mut_set_root(pstD, pstR);
  (void)dm_json_mut_obj_add_str(pstD, pstR, "proj_uid", (NULL != pcUid) ? pcUid : "");
  *ppcJsonOut = dm_json_write(pstD, &uLen);
  dm_json_mut_free(pstD);
  return (NULL != *ppcJsonOut) ? DM_OK : DM_ALLOC;
}

static void on_flush_done(dm_in int iRc, dm_io void *pvUser)
{
  (void)iRc;
  *(bool_t *)pvUser = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void flush_sync_now(void)
{
  bool_t bFlushed = DM_FALSE;
  if (DM_OK == sync_flush_async(NULL, on_flush_done, &bFlushed))
  {
    while (DM_TRUE != bFlushed)
      (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  run_loop_ms(10u);
}

static void on_proj_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstRes,
                            dm_io void *pvUser)
{
  (void)pvUser;
  g_stE.bDone = DM_TRUE;
  g_stE.iRc = iRc;
  if ((DM_OK == iRc) && (NULL != pstRes))
  {
    g_stE.i64ID = pstRes->i64ID;
    bf_str_copy(g_stE.stLastProj.acProjUID, sizeof(g_stE.stLastProj.acProjUID), pstRes->acProjUID);
  }
  dm_stop(dm_default_loop());
}

static void on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstBot,
                           dm_io void *pvUser)
{
  (void)pvUser;
  g_stE.bDone = DM_TRUE;
  g_stE.iRc = iRc;
  if ((DM_OK == iRc) && (NULL != pstBot))
    g_stE.i64ID = pstBot->i64BotID;
  dm_stop(dm_default_loop());
}

static void on_proj_got(dm_in int iRc, dm_in const bf_proj_st *pstProj, dm_io void *pvUser)
{
  (void)pvUser;
  g_stE.bDone = DM_TRUE;
  g_stE.iRc = iRc;
  if ((DM_OK == iRc) && (NULL != pstProj))
    g_stE.stLastProj = *pstProj;
  dm_stop(dm_default_loop());
}

static int fetch_proj(dm_in int64 i64ProjID, dm_out bf_proj_st *pstOut)
{
  g_stE.bDone = DM_FALSE;
  g_stE.iRc = DM_FAILD;
  memset(&g_stE.stLastProj, 0, sizeof(g_stE.stLastProj));
  if (DM_OK != bf_ws_proj_get(i64ProjID, NULL, NULL, on_proj_got, NULL))
    return DM_FAILD;
  while (DM_TRUE != g_stE.bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  if ((DM_OK == g_stE.iRc) && (NULL != pstOut))
    *pstOut = g_stE.stLastProj;
  return g_stE.iRc;
}

static bool_t proj_equal(dm_in const bf_proj_st *pstA, dm_in const bf_proj_st *pstB)
{
  return ((pstA->i64ID == pstB->i64ID) && (0 == strcmp(pstA->acName, pstB->acName)) &&
          (0 == strcmp(pstA->acDesc, pstB->acDesc)) &&
          (0 == strcmp(pstA->acStage, pstB->acStage)) &&
          (0 == strcmp(pstA->acStagesJson, pstB->acStagesJson)) &&
          (pstA->i32SortOrder == pstB->i32SortOrder) &&
          (pstA->bExtDirector == pstB->bExtDirector) && (pstA->bArchived == pstB->bArchived))
             ? DM_TRUE
             : DM_FALSE;
}

typedef struct gate_wake_ctx
{
  dm_timer_st stTimer;
  int64 i64ProjID;
  bool_t bWoke;
  bool_t bAllowAlwaysDisabled;
  int iSelfApproveRc;
  int iAllowAlwaysRc;
  int iHumanRc;
} gate_wake_ctx_st;

static void on_gate_wake_timer(dm_io dm_timer_st *pstT)
{
  gate_wake_ctx_st *pstW = container_of(pstT, gate_wake_ctx_st, stTimer);
  bf_sec_todo_item_st *past = NULL;
  uint32 uCnt = 0u;
  uint32 uI = 0u;

  if (DM_TRUE == pstW->bWoke)
    return;
  past = (bf_sec_todo_item_st *)dm_calloc_tag(16u, sizeof(*past), BF_MEM_TAG_HTTP);
  if (NULL == past)
    return;
  if (DM_OK == gate_todo_list(pstW->i64ProjID, "pending", past, 16u, &uCnt))
  {
    for (uI = 0u; uI < uCnt; uI++)
    {
      bf_sec_todo_cas_ans_st stAns;
      if ((0 != strcmp(past[uI].acKind, "mcp_tool")) ||
          (NULL == strstr(past[uI].acDetailJson, "\"allow_always_disabled\":true")))
        continue;
      pstW->bWoke = DM_TRUE;
      pstW->bAllowAlwaysDisabled = DM_TRUE;

      memset(&stAns, 0, sizeof(stAns));
      stAns.pcTodoID = past[uI].acTodoID;
      stAns.pcAction = "allow_once";
      stAns.bIsHuman = DM_FALSE;
      stAns.i64ActorBotID = g_stE.i64DirA;
      pstW->iSelfApproveRc = gate_todo_answer_cas(&stAns);

      memset(&stAns, 0, sizeof(stAns));
      stAns.pcTodoID = past[uI].acTodoID;
      stAns.pcAction = "allow_always";
      stAns.bIsHuman = DM_TRUE;
      pstW->iAllowAlwaysRc = gate_todo_answer_cas(&stAns);

      memset(&stAns, 0, sizeof(stAns));
      stAns.pcTodoID = past[uI].acTodoID;
      stAns.pcAction = "allow_once";
      stAns.bIsHuman = DM_TRUE;
      pstW->iHumanRc = gate_todo_answer_cas(&stAns);
      if (DM_OK == pstW->iHumanRc)
        bf_api_mcp_on_admin_op_reply(past[uI].acTodoID, "allow_once", "{}");
      break;
    }
  }
  dm_free_tag(past);
}

static int call_proj_update_expect(dm_in uint16 u16Port, dm_in const char *pcTok,
                                   dm_in const char *pcArgsJson, dm_in int iExpHttp,
                                   dm_in int iExpCode, dm_in const bf_proj_st *pstSnapA,
                                   dm_in const bf_proj_st *pstSnapB)
{
  char *pcReq = NULL;
  char *pcResp = NULL;
  size_t uCap = strlen(pcArgsJson) + 256u;
  int iStatus = 0;
  uint32 uPushBefore = g_stE.u32PushProjUpdated;
  uint32 uSyncBefore = g_stE.u32SyncProjCount;
  bf_proj_st stNowA;
  bf_proj_st stNowB;

  pcReq = (char *)dm_malloc_tag(uCap, BF_MEM_TAG_HTTP);
  pcResp = (char *)dm_malloc_tag(60000u, BF_MEM_TAG_HTTP);
  ASSERT_TRUE((NULL != pcReq) && (NULL != pcResp));
  (void)snprintf(pcReq, uCap,
                 "{\"jsonrpc\":\"2.0\",\"id\":732,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_proj_update\",\"arguments\":%s}}",
                 pcArgsJson);
  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, pcTok, pcReq, &iStatus, pcResp, 60000u), DM_OK);
  dm_free_tag(pcReq);
  if ((iStatus != iExpHttp) || (parse_rpc_err_code(pcResp) != iExpCode))
  {
    fprintf(stderr, "[FAIL] args=%.120s status=%d(exp %d) code=%d(exp %d) resp=%.200s\n",
            pcArgsJson, iStatus, iExpHttp, parse_rpc_err_code(pcResp), iExpCode, pcResp);
    dm_free_tag(pcResp);
    return 1;
  }
  dm_free_tag(pcResp);
  flush_sync_now();
  ASSERT_EQ(g_stE.u32PushProjUpdated, uPushBefore);
  ASSERT_EQ(g_stE.u32SyncProjCount, uSyncBefore);
  ASSERT_EQ(fetch_proj(g_stE.i64ProjA, &stNowA), DM_OK);
  ASSERT_TRUE(proj_equal(&stNowA, pstSnapA));
  if (NULL != pstSnapB)
  {
    ASSERT_EQ(fetch_proj(g_stE.i64ProjB, &stNowB), DM_OK);
    ASSERT_TRUE(proj_equal(&stNowB, pstSnapB));
  }
  return 0;
}

static int run_tc01_tools_list(dm_in uint16 u16Port, dm_in const char *pcTokDir,
                               dm_in const char *pcTokFor, dm_in const char *pcTokWork)
{
  char *pcResp = (char *)dm_malloc_tag(60000u, BF_MEM_TAG_HTTP);
  int iStatus = 0;
  const char *pcCreate = NULL;

  ASSERT_TRUE(NULL != pcResp);
  ASSERT_EQ(BF_MCP_BUILTIN_TOOL_COUNT, 45u);

  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, pcTokDir,
                          "{\"jsonrpc\":\"2.0\",\"id\":101,\"method\":\"tools/list\"}", &iStatus,
                          pcResp, 60000u),
            DM_OK);
  ASSERT_EQ(iStatus, 200);
  pcCreate = strstr(pcResp, "\"name\":\"botflow_proj_create\"");
  ASSERT_TRUE(NULL != pcCreate);
  ASSERT_TRUE(NULL != strstr(pcCreate, "\"required\":[\"name\"]"));
  ASSERT_TRUE(NULL != strstr(pcResp, "\"name\":\"botflow_proj_update\""));
  ASSERT_TRUE(NULL != strstr(pcResp, "\"stages_json\""));
  ASSERT_TRUE(NULL != strstr(pcResp, "\"ext_director\""));
  ASSERT_TRUE(NULL == strstr(pcResp, "\"botflow_bot_delete\""));
  ASSERT_TRUE(NULL == strstr(pcResp, "\"botflow_chat_conv_dissolve\""));

  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, pcTokFor,
                          "{\"jsonrpc\":\"2.0\",\"id\":102,\"method\":\"tools/list\"}", &iStatus,
                          pcResp, 60000u),
            DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL == strstr(pcResp, "\"botflow_proj_create\""));
  ASSERT_TRUE(NULL == strstr(pcResp, "\"botflow_proj_update\""));

  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, pcTokWork,
                          "{\"jsonrpc\":\"2.0\",\"id\":103,\"method\":\"tools/list\"}", &iStatus,
                          pcResp, 60000u),
            DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL == strstr(pcResp, "\"botflow_proj_create\""));
  ASSERT_TRUE(NULL == strstr(pcResp, "\"botflow_proj_update\""));

  dm_free_tag(pcResp);
  printf("  [PASS] TC-BF732-01: tools/list role slicing + explicit schemas + RM_ADMIN hidden\n");
  return 0;
}

static int run_tc02_proj_create_gate(dm_in uint16 u16Port, dm_in const char *pcTokDir,
                                     dm_in const char *pcTokFor, dm_in const char *pcTokWork)
{
  char acResp[8192];
  int iStatus = 0;
  gate_wake_ctx_st stW;

  /* Worker & Foreman rejected 403 / -204003 */
  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, pcTokWork,
                          "{\"jsonrpc\":\"2.0\",\"id\":201,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_proj_create\","
                          "\"arguments\":{\"name\":\"WorkerBad\"}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_rpc_err_code(acResp), BF_MCP_E_FORBIDDEN);

  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, pcTokFor,
                          "{\"jsonrpc\":\"2.0\",\"id\":202,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_proj_create\","
                          "\"arguments\":{\"name\":\"ForemanBad\"}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_rpc_err_code(acResp), BF_MCP_E_FORBIDDEN);

  /* Director hits M4 human gate: allow_always_disabled, anti-self-approve DM_PERM, human allow_once
   */
  memset(&stW, 0, sizeof(stW));
  stW.i64ProjID = g_stE.i64ProjA;
  ASSERT_EQ(dm_timer_init(dm_default_loop(), &stW.stTimer), 0);
  ASSERT_EQ(dm_timer_start(&stW.stTimer, on_gate_wake_timer, 20u, 20u), 0);
  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(u16Port, pcTokDir,
                          "{\"jsonrpc\":\"2.0\",\"id\":203,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_proj_create\","
                          "\"arguments\":{\"name\":\"BF732CreatedProj\",\"stage\":\"S0\","
                          "\"description\":\"created via director mcp\",\"reason\":\"tc02\"}}}",
                          &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  (void)dm_timer_stop(&stW.stTimer);
  dm_close((dm_handle_st *)&stW.stTimer, NULL);
  run_loop_ms(20u);

  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(DM_TRUE == stW.bWoke);
  ASSERT_TRUE(DM_TRUE == stW.bAllowAlwaysDisabled);
  ASSERT_EQ(stW.iSelfApproveRc, DM_PERM);
  ASSERT_EQ(stW.iAllowAlwaysRc, BF_SEC_E_DANGEROUS_ALWAYS);
  ASSERT_EQ(stW.iHumanRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"approved\\\":true"));
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"proj_id\\\":"));
  flush_sync_now();
  printf("  [PASS] TC-BF732-02: botflow_proj_create M4 gate intact & non-director 403/-204003\n");
  return 0;
}

static int run_tc03_happy_path(dm_in uint16 u16Port, dm_in const char *pcTokDir)
{
  char acResp[8192];
  int iStatus = 0;
  bf_proj_st stP;
  uint32 uPushBefore = 0u;
  uint32 uSyncBefore = 0u;

  flush_sync_now();
  uPushBefore = g_stE.u32PushProjUpdated;
  uSyncBefore = g_stE.u32SyncProjCount;

  /* 1) Update all fields using stages JSON array + special JSON chars in name */
  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(
      http_post_mcp(u16Port, pcTokDir,
                    "{\"jsonrpc\":\"2.0\",\"id\":301,\"method\":\"tools/call\","
                    "\"params\":{\"name\":\"botflow_proj_update\",\"arguments\":{"
                    "\"name\":\"Alpha \\\"Q\\\" Proj\","
                    "\"description\":\"Line1 desc\","
                    "\"stage\":\"S4\","
                    "\"stages\":[{\"name\":\"S1\",\"done\":2,\"total\":3,\"next_step\":\"go\"}],"
                    "\"sort_order\":7,"
                    "\"ext_director\":true}}}",
                    &iStatus, acResp, sizeof(acResp)),
      DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"ok\\\":true"));
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"sort_order\\\":7"));
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"ext_director\\\":true"));
  flush_sync_now();
  ASSERT_EQ(g_stE.u32PushProjUpdated, uPushBefore + 1u);
  ASSERT_TRUE(NULL != strstr(g_stE.acLastPushPayload, g_stE.acProjAUid));
  ASSERT_EQ(g_stE.u32SyncProjCount, uSyncBefore + 1u);
  ASSERT_STR_EQ(g_stE.acLastSyncProjUid, g_stE.acProjAUid);

  ASSERT_EQ(fetch_proj(g_stE.i64ProjA, &stP), DM_OK);
  ASSERT_STR_EQ(stP.acName, "Alpha \"Q\" Proj");
  ASSERT_STR_EQ(stP.acDesc, "Line1 desc");
  ASSERT_STR_EQ(stP.acStage, "S4");
  ASSERT_TRUE(NULL != strstr(stP.acStagesJson, "\"name\":\"S1\""));
  ASSERT_EQ(stP.i32SortOrder, 7);
  ASSERT_EQ(stP.bExtDirector, DM_TRUE);

  /* 2) Update aliases desc, external_director, stages_json string */
  uPushBefore = g_stE.u32PushProjUpdated;
  uSyncBefore = g_stE.u32SyncProjCount;
  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(http_post_mcp(
                u16Port, pcTokDir,
                "{\"jsonrpc\":\"2.0\",\"id\":302,\"method\":\"tools/call\","
                "\"params\":{\"name\":\"botflow_proj_update\",\"arguments\":{"
                "\"desc\":\"Alias desc\","
                "\"stages_json\":\"[{\\\"name\\\":\\\"S2\\\",\\\"done\\\":1,\\\"total\\\":1}]\","
                "\"external_director\":false}}}",
                &iStatus, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iStatus, 200);
  flush_sync_now();
  ASSERT_EQ(g_stE.u32PushProjUpdated, uPushBefore + 1u);
  ASSERT_EQ(g_stE.u32SyncProjCount, uSyncBefore + 1u);
  ASSERT_EQ(fetch_proj(g_stE.i64ProjA, &stP), DM_OK);
  ASSERT_STR_EQ(stP.acDesc, "Alias desc");
  ASSERT_TRUE(NULL != strstr(stP.acStagesJson, "\"name\":\"S2\""));
  ASSERT_EQ(stP.bExtDirector, DM_FALSE);

  /* 3) stages as JSON string */
  g_stE.u64FakeMonoMs += 2000ull;
  ASSERT_EQ(
      http_post_mcp(u16Port, pcTokDir,
                    "{\"jsonrpc\":\"2.0\",\"id\":303,\"method\":\"tools/call\","
                    "\"params\":{\"name\":\"botflow_proj_update\",\"arguments\":{"
                    "\"stages\":\"[{\\\"name\\\":\\\"S3\\\",\\\"done\\\":1,\\\"total\\\":2}]\"}}}",
                    &iStatus, acResp, sizeof(acResp)),
      DM_OK);
  ASSERT_EQ(iStatus, 200);
  flush_sync_now();
  ASSERT_EQ(fetch_proj(g_stE.i64ProjA, &stP), DM_OK);
  ASSERT_TRUE(NULL != strstr(stP.acStagesJson, "\"name\":\"S3\""));

  printf("  [PASS] TC-BF732-03: botflow_proj_update happy path (DB + M3 sync + M2 push hooks)\n");
  return 0;
}

static int run_tc04_validation_and_err_map(dm_in uint16 u16Port, dm_in const char *pcTokDir)
{
  bf_proj_st stSnapA;
  char *pcBig = NULL;
  uint32 uI = 0u;
  size_t uPos = 0u;

  flush_sync_now();
  ASSERT_EQ(fetch_proj(g_stE.i64ProjA, &stSnapA), DM_OK);

  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{}", 400, BF_MCP_E_BAD_REQ, &stSnapA, NULL),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{\"unknown_key\":123}", 400,
                                    BF_MCP_E_BAD_REQ, &stSnapA, NULL),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{\"name\":\"\"}", 400, BF_MCP_E_BAD_REQ,
                                    &stSnapA, NULL),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{\"name\":\"   \\t\\n \"}", 400,
                                    BF_MCP_E_BAD_REQ, &stSnapA, NULL),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{\"name\":123}", 400, BF_MCP_E_BAD_REQ,
                                    &stSnapA, NULL),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{\"stages_json\":\"{}\"}", 400,
                                    BF_MCP_E_BAD_REQ, &stSnapA, NULL),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{\"stages_json\":\"[bad\"}", 400,
                                    BF_MCP_E_BAD_REQ, &stSnapA, NULL),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{\"stages\":[],\"stages_json\":\"[]\"}",
                                    400, BF_MCP_E_BAD_REQ, &stSnapA, NULL),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{\"sort_order\":\"x\"}", 400,
                                    BF_MCP_E_BAD_REQ, &stSnapA, NULL),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{\"sort_order\":1.5}", 400,
                                    BF_MCP_E_BAD_REQ, &stSnapA, NULL),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{\"sort_order\":2147483648}", 400,
                                    BF_MCP_E_BAD_REQ, &stSnapA, NULL),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{\"ext_director\":\"yes\"}", 400,
                                    BF_MCP_E_BAD_REQ, &stSnapA, NULL),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{\"external_director\":1}", 400,
                                    BF_MCP_E_BAD_REQ, &stSnapA, NULL),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{\"proj_id\":\"abc\",\"name\":\"ok\"}", 400,
                                    BF_MCP_E_BAD_REQ, &stSnapA, NULL),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{\"id\":\"abc\",\"name\":\"ok\"}", 400,
                                    BF_MCP_E_BAD_REQ, &stSnapA, NULL),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{\"stages\":{}}", 400, BF_MCP_E_BAD_REQ,
                                    &stSnapA, NULL),
            0);

  /* Oversize name (>120), stage (>120), description (>4000) */
  pcBig = (char *)dm_malloc_tag(16384u, BF_MEM_TAG_HTTP);
  ASSERT_TRUE(NULL != pcBig);
  memcpy(pcBig, "{\"name\":\"", 9u);
  memset(pcBig + 9u, 'A', 121u);
  memcpy(pcBig + 130u, "\"}", 3u);
  ASSERT_EQ(
      call_proj_update_expect(u16Port, pcTokDir, pcBig, 400, BF_MCP_E_BAD_REQ, &stSnapA, NULL), 0);
  memcpy(pcBig, "{\"stage\":\"", 10u);
  memset(pcBig + 10u, 'S', 121u);
  memcpy(pcBig + 131u, "\"}", 3u);
  ASSERT_EQ(
      call_proj_update_expect(u16Port, pcTokDir, pcBig, 400, BF_MCP_E_BAD_REQ, &stSnapA, NULL), 0);
  memcpy(pcBig, "{\"description\":\"", 16u);
  memset(pcBig + 16u, 'D', 4001u);
  memcpy(pcBig + 4017u, "\"}", 3u);
  ASSERT_EQ(
      call_proj_update_expect(u16Port, pcTokDir, pcBig, 400, BF_MCP_E_BAD_REQ, &stSnapA, NULL), 0);

  /* Oversize stages_json (>BF_WS_STAGES_MAX=24 items -> DM_RANGE -> 400/-204002) */
  uPos = (size_t)snprintf(pcBig, 16384u, "{\"stages_json\":\"[");
  for (uI = 0u; uI < 25u; uI++)
  {
    uPos += (size_t)snprintf(pcBig + uPos, 16384u - uPos,
                             "%s{\\\"name\\\":\\\"S%u\\\",\\\"done\\\":0,\\\"total\\\":1}",
                             (uI > 0u) ? "," : "", (unsigned)uI);
  }
  (void)snprintf(pcBig + uPos, 16384u - uPos, "]\"}");
  ASSERT_EQ(
      call_proj_update_expect(u16Port, pcTokDir, pcBig, 400, BF_MCP_E_BAD_REQ, &stSnapA, NULL), 0);

  /* Oversize stages_json (>BF_WS_STAGES_JSON_CAP=8192 bytes -> DM_OVERFLOW -> 400/-204002) */
  uPos = (size_t)snprintf(pcBig, 16384u, "{\"stages_json\":\"[{\\\"name\\\":\\\"");
  memset(pcBig + uPos, 'B', 8300u);
  uPos += 8300u;
  (void)snprintf(pcBig + uPos, 16384u - uPos, "\\\",\\\"done\\\":0,\\\"total\\\":1}]\"}");
  ASSERT_EQ(
      call_proj_update_expect(u16Port, pcTokDir, pcBig, 400, BF_MCP_E_BAD_REQ, &stSnapA, NULL), 0);

  /* Oversize stages raw JSON array (>BF_WS_STAGES_JSON_CAP -> DM_OVERFLOW -> 400/-204002) */
  uPos = (size_t)snprintf(pcBig, 16384u, "{\"stages\":[{\"name\":\"");
  memset(pcBig + uPos, 'C', 8300u);
  uPos += 8300u;
  (void)snprintf(pcBig + uPos, 16384u - uPos, "\",\"done\":0,\"total\":1}]}");
  ASSERT_EQ(
      call_proj_update_expect(u16Port, pcTokDir, pcBig, 400, BF_MCP_E_BAD_REQ, &stSnapA, NULL), 0);

  dm_free_tag(pcBig);
  printf("  [PASS] TC-BF732-04: validation & 400/-204002 error mapping (0 DB/hook side effects)\n");
  return 0;
}

static int run_tc05_forbidden_fields(dm_in uint16 u16Port, dm_in const char *pcTokDir)
{
  static const char *const apcForbidPairs[8] = {
      "\"work_dir\":\"/tmp\"",
      "\"local_work_dir\":\"/tmp\"",
      "\"home_modules\":[\"stages\"]",
      "\"home_modules_json\":\"[\\\"stages\\\"]\"",
      "\"manager_bot_id\":99",
      "\"allowed_exec_devices\":[\"dev1\"]",
      "\"allowed_exec_devices_json\":\"[\\\"dev1\\\"]\"",
      "\"archived\":true",
  };
  bf_proj_st stSnapA;
  char acArgs[256];
  uint32 uI = 0u;

  flush_sync_now();
  ASSERT_EQ(fetch_proj(g_stE.i64ProjA, &stSnapA), DM_OK);
  for (uI = 0u; uI < 8u; uI++)
  {
    (void)snprintf(acArgs, sizeof(acArgs), "{%s}", apcForbidPairs[uI]);
    ASSERT_EQ(
        call_proj_update_expect(u16Port, pcTokDir, acArgs, 403, BF_MCP_E_FORBIDDEN, &stSnapA, NULL),
        0);
    (void)snprintf(acArgs, sizeof(acArgs), "{\"name\":\"ValidMixed\",%s}", apcForbidPairs[uI]);
    ASSERT_EQ(
        call_proj_update_expect(u16Port, pcTokDir, acArgs, 403, BF_MCP_E_FORBIDDEN, &stSnapA, NULL),
        0);
  }
  printf("  [PASS] TC-BF732-05: 8 forbidden fields fail-closed 403/-204003 (alone & mixed)\n");
  return 0;
}

static int run_tc06_anti_spoof_and_recovery(dm_in uint16 u16Port, dm_in const char *pcTokDir,
                                            dm_in const char *pcTokFor, dm_in const char *pcTokWork)
{
  bf_proj_st stSnapA;
  bf_proj_st stSnapB;
  char acArgs[256];
  char acResp[4096];
  int iStatus = 0;
  uint32 uCycle = 0u;

  flush_sync_now();
  ASSERT_EQ(fetch_proj(g_stE.i64ProjA, &stSnapA), DM_OK);
  ASSERT_EQ(fetch_proj(g_stE.i64ProjB, &stSnapB), DM_OK);

  /* (a) mismatched / non-positive proj_id */
  (void)snprintf(acArgs, sizeof(acArgs), "{\"proj_id\":%lld,\"name\":\"Spoof1\"}",
                 (long long)g_stE.i64ProjB);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, acArgs, 403, BF_MCP_E_FORBIDDEN, &stSnapA,
                                    &stSnapB),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{\"proj_id\":0,\"name\":\"Spoof2\"}", 403,
                                    BF_MCP_E_FORBIDDEN, &stSnapA, &stSnapB),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{\"proj_id\":-1,\"name\":\"Spoof3\"}", 403,
                                    BF_MCP_E_FORBIDDEN, &stSnapA, &stSnapB),
            0);

  /* (b) mismatched / non-positive id */
  (void)snprintf(acArgs, sizeof(acArgs), "{\"id\":%lld,\"name\":\"Spoof4\"}",
                 (long long)g_stE.i64ProjB);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, acArgs, 403, BF_MCP_E_FORBIDDEN, &stSnapA,
                                    &stSnapB),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{\"id\":0,\"name\":\"Spoof5\"}", 403,
                                    BF_MCP_E_FORBIDDEN, &stSnapA, &stSnapB),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, "{\"id\":-1,\"name\":\"Spoof6\"}", 403,
                                    BF_MCP_E_FORBIDDEN, &stSnapA, &stSnapB),
            0);

  /* (c) conflicting proj_id vs id in BOTH directions */
  (void)snprintf(acArgs, sizeof(acArgs), "{\"proj_id\":%lld,\"id\":%lld,\"name\":\"Spoof7\"}",
                 (long long)g_stE.i64ProjA, (long long)g_stE.i64ProjB);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, acArgs, 403, BF_MCP_E_FORBIDDEN, &stSnapA,
                                    &stSnapB),
            0);
  (void)snprintf(acArgs, sizeof(acArgs), "{\"proj_id\":%lld,\"id\":0,\"name\":\"Spoof8\"}",
                 (long long)g_stE.i64ProjA);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, acArgs, 403, BF_MCP_E_FORBIDDEN, &stSnapA,
                                    &stSnapB),
            0);
  (void)snprintf(acArgs, sizeof(acArgs), "{\"id\":%lld,\"proj_id\":%lld,\"name\":\"Spoof9\"}",
                 (long long)g_stE.i64ProjA, (long long)g_stE.i64ProjB);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, acArgs, 403, BF_MCP_E_FORBIDDEN, &stSnapA,
                                    &stSnapB),
            0);
  (void)snprintf(acArgs, sizeof(acArgs), "{\"id\":%lld,\"proj_id\":0,\"name\":\"Spoof10\"}",
                 (long long)g_stE.i64ProjA);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, acArgs, 403, BF_MCP_E_FORBIDDEN, &stSnapA,
                                    &stSnapB),
            0);

  /* (d) proj_uid present */
  (void)snprintf(acArgs, sizeof(acArgs), "{\"proj_uid\":\"%s\",\"name\":\"Spoof11\"}",
                 g_stE.acProjBUid);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir, acArgs, 403, BF_MCP_E_FORBIDDEN, &stSnapA,
                                    &stSnapB),
            0);

  /* (e) Worker & Foreman rejected 403/-204003 */
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokWork, "{\"name\":\"WorkerUpdate\"}", 403,
                                    BF_MCP_E_FORBIDDEN, &stSnapA, &stSnapB),
            0);
  ASSERT_EQ(call_proj_update_expect(u16Port, pcTokFor, "{\"name\":\"ForemanUpdate\"}", 403,
                                    BF_MCP_E_FORBIDDEN, &stSnapA, &stSnapB),
            0);

  /* Positive controls + >=3x reject->valid recovery */
  for (uCycle = 0u; uCycle < 3u; uCycle++)
  {
    bf_proj_st stAfterA;
    char acReq[512];
    char acExpName[64];
    uint32 uPushBefore = 0u;
    uint32 uSyncBefore = 0u;

    ASSERT_EQ(fetch_proj(g_stE.i64ProjA, &stSnapA), DM_OK);
    ASSERT_EQ(call_proj_update_expect(u16Port, pcTokDir,
                                      (0u == (uCycle % 2u)) ? "{\"work_dir\":\"/tmp\"}"
                                                            : "{\"stages_json\":\"[bad\"}",
                                      (0u == (uCycle % 2u)) ? 403 : 400,
                                      (0u == (uCycle % 2u)) ? BF_MCP_E_FORBIDDEN : BF_MCP_E_BAD_REQ,
                                      &stSnapA, &stSnapB),
              0);

    uPushBefore = g_stE.u32PushProjUpdated;
    uSyncBefore = g_stE.u32SyncProjCount;
    (void)snprintf(acExpName, sizeof(acExpName), "RecoveredProj-%u", (unsigned)uCycle);
    if (0u == uCycle)
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"jsonrpc\":\"2.0\",\"id\":600,\"method\":\"tools/call\","
                     "\"params\":{\"name\":\"botflow_proj_update\",\"arguments\":{"
                     "\"proj_id\":%lld,\"name\":\"%s\"}}}",
                     (long long)g_stE.i64ProjA, acExpName);
    else
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"jsonrpc\":\"2.0\",\"id\":601,\"method\":\"tools/call\","
                     "\"params\":{\"name\":\"botflow_proj_update\",\"arguments\":{"
                     "\"proj_id\":%lld,\"id\":%lld,\"name\":\"%s\"}}}",
                     (long long)g_stE.i64ProjA, (long long)g_stE.i64ProjA, acExpName);

    g_stE.u64FakeMonoMs += 2000ull;
    ASSERT_EQ(http_post_mcp(u16Port, pcTokDir, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
    ASSERT_EQ(iStatus, 200);
    flush_sync_now();
    ASSERT_EQ(g_stE.u32PushProjUpdated, uPushBefore + 1u);
    ASSERT_EQ(g_stE.u32SyncProjCount, uSyncBefore + 1u);
    ASSERT_EQ(fetch_proj(g_stE.i64ProjA, &stAfterA), DM_OK);
    ASSERT_STR_EQ(stAfterA.acName, acExpName);
    ASSERT_EQ(fetch_proj(g_stE.i64ProjB, &stAfterA), DM_OK);
    ASSERT_TRUE(proj_equal(&stAfterA, &stSnapB));
  }

  printf("  [PASS] TC-BF732-06: anti-spoof bidirectional proj_id/id + tier + 3x reject->valid\n");
  return 0;
}

int main(void)
{
  char acDir[256];
  char acDb[320];
  bf_svc_push_hooks_st stPushHooks;
  bf_svc_sync_opt_st stSyncOpt;
  bf_sync_entity_reg_st stSpyReg;
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_biz_tool_opt_st stToolOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_mcp_opt_st stMcpOpt;
  bf_ws_proj_create_req_st stProjReq;
  bf_ws_proj_update_req_st stProjUpd;
  bf_chat_bot_create_in_st stBotReq;
  char acTokDir[128];
  char acTokFor[128];
  char acTokWork[128];
  uint16 u16Port = 0u;
  size_t uLeak = 0u;
  int iRc = DM_FAILD;
  int iTry = 0;

  printf("=== test_bf732_mcp_proj_create_update ===\n");
  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  memset(&g_stE, 0, sizeof(g_stE));
  g_stE.u64FakeMonoMs = 100000ull;

  (void)snprintf(acDir, sizeof(acDir), "/tmp/bf_test_bf732_%llu", (unsigned long long)dm_hrtime());
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);

  ASSERT_EQ(dm_link_init(), DM_OK);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);

  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = spy_push_send;
  ASSERT_EQ(bf_svc_push_init(&stPushHooks), DM_OK);
  ASSERT_EQ(bf_svc_push_sub_add_local_only(9001ull, 0xFFFFFFFFu), DM_OK);
  ASSERT_EQ(bf_svc_proc_init(NULL), DM_OK);

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_bf732";
  stSyncOpt.u32DebounceMs = 50u;
  ASSERT_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);

  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);

  /* Register 'proj' M3 sync spy before workspace init to record sync_notify_change calls */
  memset(&stSpyReg, 0, sizeof(stSpyReg));
  stSpyReg.pcEntityType = "proj";
  stSpyReg.u32SchemaVer = 1u;
  stSpyReg.bPrimaryAuthoritative = DM_TRUE;
  stSpyReg.pfSerialize = spy_sync_proj_serialize;
  ASSERT_EQ(sync_register_entity(&stSpyReg), DM_OK);

  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_bf732";
  stWsHooks.pcLocalOs = "mac";
  stWsHooks.pcBackupDir = acDir;
  ASSERT_EQ(bf_biz_workspace_init(&stWsHooks), DM_OK);

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_bf732";
  stChatHooks.pfIsManagerBot = hook_is_manager;
  stChatHooks.pvUser = &g_stE;
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  ASSERT_EQ(bf_biz_task_init(NULL), DM_OK);

  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_biz_tool_init(&stToolOpt), DM_OK);
  ASSERT_EQ(bf_biz_tool_migrate_db(dm_db_init_handle()), DM_OK);

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_bf732";
  stClOpt.pcLocalName = "MacBF732";
  stClOpt.pcLocalOs = "mac";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = 20u;
  stClOpt.pcLocalHarnessesJson = "[{\"vendor\":\"agy\",\"enabled\":true,\"status\":\"ok\"}]";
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
  bf_str_copy(g_stE.acProjAUid, sizeof(g_stE.acProjAUid), g_stE.stLastProj.acProjUID);

  stProjReq.pcName = "ProjB";
  g_stE.bDone = DM_FALSE;
  ASSERT_EQ(bf_ws_proj_create(&stProjReq, on_proj_created, NULL), DM_OK);
  while (DM_TRUE != g_stE.bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  ASSERT_EQ(g_stE.iRc, DM_OK);
  g_stE.i64ProjB = g_stE.i64ID;
  bf_str_copy(g_stE.acProjBUid, sizeof(g_stE.acProjBUid), g_stE.stLastProj.acProjUID);

  /* Create Director (NO <mcp_tools:admin>), Foreman, Worker in ProjA */
  memset(&stBotReq, 0, sizeof(stBotReq));
  stBotReq.i64ProjID = g_stE.i64ProjA;
  stBotReq.pcName = "DirectorA";
  stBotReq.pcRole = "Director";
  stBotReq.pcVendor = "agy";
  stBotReq.pcExecDeviceID = "dev_bf732";
  g_stE.bDone = DM_FALSE;
  ASSERT_EQ(bf_chat_bot_create(&stBotReq, on_bot_created, NULL), DM_OK);
  while (DM_TRUE != g_stE.bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  ASSERT_EQ(g_stE.iRc, DM_OK);
  g_stE.i64DirA = g_stE.i64ID;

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
  ASSERT_EQ(g_stE.iRc, DM_OK);
  g_stE.i64ForemanA = g_stE.i64ID;

  stBotReq.pcName = "WorkerA";
  stBotReq.pcRole = "Coder";
  g_stE.bDone = DM_FALSE;
  ASSERT_EQ(bf_chat_bot_create(&stBotReq, on_bot_created, NULL), DM_OK);
  while (DM_TRUE != g_stE.bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  ASSERT_EQ(g_stE.iRc, DM_OK);
  g_stE.i64WorkerA = g_stE.i64ID;

  ASSERT_EQ(gate_token_issue(g_stE.i64ProjA, g_stE.i64DirA, acTokDir, sizeof(acTokDir)), DM_OK);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjA, g_stE.i64ForemanA, acTokFor, sizeof(acTokFor)), DM_OK);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjA, g_stE.i64WorkerA, acTokWork, sizeof(acTokWork)),
            DM_OK);

  for (iTry = 0; iTry < 16; iTry++)
  {
    u16Port = (uint16)(29000u + (uint16)((dm_hrtime() + (uint64)iTry * 41ull) % 10000ull));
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
  flush_sync_now();

  ASSERT_EQ(run_tc01_tools_list(u16Port, acTokDir, acTokFor, acTokWork), 0);
  ASSERT_EQ(run_tc02_proj_create_gate(u16Port, acTokDir, acTokFor, acTokWork), 0);
  ASSERT_EQ(run_tc03_happy_path(u16Port, acTokDir), 0);
  ASSERT_EQ(run_tc04_validation_and_err_map(u16Port, acTokDir), 0);
  ASSERT_EQ(run_tc05_forbidden_fields(u16Port, acTokDir), 0);
  ASSERT_EQ(run_tc06_anti_spoof_and_recovery(u16Port, acTokDir, acTokFor, acTokWork), 0);

  bf_api_mcp_stop();
  bf_svc_proc_fini();
  run_loop_ms(30u);
  bf_biz_cluster_fini();
  bf_biz_tool_fini();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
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

  printf("=== ALL BF-732 MCP TESTS PASSED ===\n");
  return 0;
}
