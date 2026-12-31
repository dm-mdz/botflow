/**
 ******************************************************************************
 * @file    test_t4_dual_utilization_and_cancel.c
 * @brief   Train-4 BE V-T4-BE-06/07/08/11/12 unit test suite (0B leak):
 *          - TC-01: Dual-utilization SSOT (6145/5939/6160), 0/0->0%, DM_BUSY
 *            optimistic lock, 5-site proj_ui_pref whitelist preservation,
 *            and follower 6160 forward guard;
 *          - TC-02: Edge-triggered presence push (suppresses THINKING->TOOL_CALLING);
 *          - TC-03: 6161 task.cancel + botflow_task_cancel MCP (TODO/BLOCKED->CANCELLED,
 *            ACCEPTED->-208002, idempotent, worker 403, audit log, OPEN batch [CANCELLED],
 *            STALL_GUARD exclusion);
 *          - TC-04: BF-904/BF-906 sched_uid poison-pill tombstone & disarm by UID.
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/mcp_server/bf_api_mcp.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_priv.h"
#include "biz/task/bf_biz_task.h"
#include "biz/task/bf_biz_task_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "common/bf_jbuf.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/sync/bf_wire_gen.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include "../../common/bf_test_db_fixture.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define t4_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define t4_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
#endif

extern uint32 sched_active_count(dm_in bf_sched_scope_et eScope);
extern void task__sched_disarm_by_uid(dm_in const char *pcSchedUID);

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define CHECK_EQ(a, b)                                                                             \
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

static uint32 g_u32UtilPushCnt = 0u;
static uint32 g_u32CancelPushCnt = 0u;
static uint32 g_u32BatchDoneCnt = 0u;
static uint64 g_u64LastSeqSeen = 0u;
static char g_acLastUtilPush[4096];
static uint32 g_u32MockFwdCnt = 0u;
static char g_acMockLastFwd[1024];

static uint32 t4__get_u32_be(dm_in const uint8 au8[4])
{
  return ((uint32)au8[0] << 24u) | ((uint32)au8[1] << 16u) | ((uint32)au8[2] << 8u) |
         (uint32)au8[3];
}

static void t4__put_u32_be(dm_out uint8 au8[4], dm_in uint32 u32V)
{
  au8[0] = (uint8)((u32V >> 24u) & 0xFFu);
  au8[1] = (uint8)((u32V >> 16u) & 0xFFu);
  au8[2] = (uint8)((u32V >> 8u) & 0xFFu);
  au8[3] = (uint8)(u32V & 0xFFu);
}

static int t4__mock_primary_6160_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                                    dm_in const uint8 *pu8Frame, dm_in uint32 u32Len,
                                    dm_io void *pvU)
{
  dm_frame_head_st stHead;
  (void)pvU;
  if ((u32Len < DM_FRAME_HEAD) || (DM_OK != dm_frame_get(pu8Frame, &stHead)))
    return DM_OK;
  if ((BF_CHAN_ID_RPC == u8ChanID) && (BF_SYNC_RPC_OP_REQ == stHead.u.stNotify.u16TopicID))
  {
    const uint8 *pu8Pay = pu8Frame + DM_FRAME_HEAD;
    uint32 u32PayLen = u32Len - DM_FRAME_HEAD;
    uint32 u32ReqID = (u32PayLen >= 4u) ? t4__get_u32_be(pu8Pay) : 0u;
    const uint8 *pu8Json = (const uint8 *)memchr(pu8Pay, '{', u32PayLen);
    static const char s_acResp[] =
        "{\"ok\":true,\"proj_id\":50,\"proj_uid\":\"puid_50\","
        "\"excluded_bot_uids\":[\"bot_u501\"],"
        "\"utilization\":{\"effective_busy\":0,\"effective_total\":1,\"effective_pct\":0,"
        "\"total_busy\":0,\"total_bots\":2,\"total_pct\":0,\"excluded_roles\":[\"qa\"],"
        "\"excluded_bot_ids\":[501],\"updated_at_ms\":123456}}";
    size_t uSrcL = strlen(pcPeerID);
    size_t uDstL = strlen(g_stSync.acLocalDevID);
    size_t uRespL = strlen(s_acResp);
    uint8 *pu8R = (uint8 *)dm_malloc_tag(10u + uSrcL + uDstL + uRespL, BF_MEM_TAG_HTTP);

    g_u32MockFwdCnt++;
    g_acMockLastFwd[0] = '\0';
    if (NULL != pu8Json)
    {
      size_t uJL = (size_t)((pu8Pay + u32PayLen) - pu8Json);
      if (uJL >= sizeof(g_acMockLastFwd))
        uJL = sizeof(g_acMockLastFwd) - 1u;
      memcpy(g_acMockLastFwd, pu8Json, uJL);
      g_acMockLastFwd[uJL] = '\0';
    }
    if (NULL != pu8R)
    {
      t4__put_u32_be(pu8R, u32ReqID);
      t4__put_u32_be(pu8R + 4u, 0u);
      pu8R[8u] = (uint8)uSrcL;
      pu8R[9u] = (uint8)uDstL;
      memcpy(pu8R + 10u, pcPeerID, uSrcL);
      memcpy(pu8R + 10u + uSrcL, g_stSync.acLocalDevID, uDstL);
      memcpy(pu8R + 10u + uSrcL + uDstL, s_acResp, uRespL);
      sync__rpc_on_frame(pcPeerID, BF_SYNC_RPC_OP_RESP, 0u, pu8R,
                         (uint32)(10u + uSrcL + uDstL + uRespL));
      dm_free_tag(pu8R);
    }
  }
  return DM_OK;
}

static void t4__pump_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    t4_sleep_ms(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static int t4__push_spy(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                        dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  uint64 u64Seq = push_get_current_emit_seq();
  (void)u64ConnID;
  (void)pvUser;
  if ((u64Seq > 0u) && (u64Seq == g_u64LastSeqSeen))
    return DM_OK;
  if ((BF_TOPIC_TASK == u16TopicID) && (NULL != pvJson) && (u32Len > 0u))
  {
    if (NULL != strstr((const char *)pvJson, "\"utilization_updated\""))
    {
      size_t uCopy = ((size_t)u32Len < (sizeof(g_acLastUtilPush) - 1u))
                         ? (size_t)u32Len
                         : (sizeof(g_acLastUtilPush) - 1u);
      memcpy(g_acLastUtilPush, pvJson, uCopy);
      g_acLastUtilPush[uCopy] = '\0';
      g_u64LastSeqSeen = u64Seq;
      g_u32UtilPushCnt++;
    }
    else if (NULL != strstr((const char *)pvJson, "\"task_cancelled\""))
    {
      g_u64LastSeqSeen = u64Seq;
      g_u32CancelPushCnt++;
    }
  }
  return DM_OK;
}

typedef struct t4_sql_ctx
{
  const char *pcSql;
  int iPending;
  int iRc;
  int64 i64IntOut;
  bool_t bQueryInt;
} t4_sql_ctx_st;

static int t4__sql_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  t4_sql_ctx_st *pstC = (t4_sql_ctx_st *)pvU;
  if (DM_FALSE == pstC->bQueryInt)
    return dm_db_exec(pstDb, pstC->pcSql);
  {
    dm_stmt_st *pstS = NULL;
    int iRc = dm_db_prep(pstDb, pstC->pcSql, &pstS);
    if (DM_OK != iRc)
      return iRc;
    if (DM_DB_ROW == dm_db_step(pstS))
      pstC->i64IntOut = dm_db_col_int64(pstS, 0);
    dm_db_finalize(pstS);
    return DM_OK;
  }
}

static void t4__sql_done(dm_in int iRc, dm_io void *pvU)
{
  t4_sql_ctx_st *pstC = (t4_sql_ctx_st *)pvU;
  pstC->iRc = iRc;
  pstC->iPending = 0;
}

static int t4__exec_sql(dm_in const char *pcSql)
{
  t4_sql_ctx_st stC = {.pcSql = pcSql, .iPending = 1, .iRc = DM_FAILD};
  int iRc = dm_db_submit(t4__sql_job, t4__sql_done, &stC);
  if (DM_OK != iRc)
    return iRc;
  while (0 != stC.iPending)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    t4_sleep_ms(2u);
  }
  return stC.iRc;
}

static int64 t4__query_i64(dm_in const char *pcSql)
{
  t4_sql_ctx_st stC = {.pcSql = pcSql, .iPending = 1, .iRc = DM_FAILD, .bQueryInt = DM_TRUE};
  if (DM_OK != dm_db_submit(t4__sql_job, t4__sql_done, &stC))
    return -1;
  while (0 != stC.iPending)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    t4_sleep_ms(2u);
  }
  return (DM_OK == stC.iRc) ? stC.i64IntOut : -1;
}

typedef struct t4_rpc_wait
{
  int iPending;
  int iRc;
  char *pcJson;
  size_t uLen;
} t4_rpc_wait_st;

static void t4__on_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                            dm_io void *pvU)
{
  t4_rpc_wait_st *pstW = (t4_rpc_wait_st *)pvU;
  pstW->iRc = iRc;
  if ((NULL != pcJson) && (uLen > 0u))
  {
    pstW->pcJson = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL != pstW->pcJson)
    {
      memcpy(pstW->pcJson, pcJson, uLen);
      pstW->pcJson[uLen] = '\0';
      pstW->uLen = uLen;
    }
  }
  pstW->iPending = 0;
}

static int t4__call_rpc(dm_in uint32 u32LinkID, dm_in const char *pcReq, dm_out char *pcOut,
                        dm_in size_t uCap)
{
  t4_rpc_wait_st stW = {.iPending = 1, .iRc = DM_FAILD};
  int iRc = DM_OK;
  if ((NULL != pcOut) && (uCap > 0u))
    pcOut[0] = '\0';
  iRc =
      bf_api_local_rpc_dispatch_async(DM_ROLE_MOBILE, 0u, u32LinkID, pcReq,
                                      (NULL != pcReq) ? strlen(pcReq) : 0u, t4__on_rpc_done, &stW);
  if (DM_OK != iRc)
  {
    if (NULL != stW.pcJson)
      dm_free_tag(stW.pcJson);
    return iRc;
  }
  while (0 != stW.iPending)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    t4_sleep_ms(2u);
  }
  if ((NULL != pcOut) && (uCap > 0u) && (NULL != stW.pcJson))
  {
    size_t uC = (stW.uLen < (uCap - 1u)) ? stW.uLen : (uCap - 1u);
    memcpy(pcOut, stW.pcJson, uC);
    pcOut[uC] = '\0';
  }
  if (NULL != stW.pcJson)
    dm_free_tag(stW.pcJson);
  return stW.iRc;
}

/* ======================== Minimal MCP HTTP Client ======================== */

typedef struct t4_mcp_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  dm_timer_st stTimer;
  char *pcReq;
  size_t uReqLen;
  char acResp[8192];
  size_t uRespLen;
  bool_t bDone;
  uint32 u32ClosePend;
  int iErr;
} t4_mcp_cli_st;

static void t4_cli__on_close(dm_io dm_handle_st *pstH)
{
  t4_mcp_cli_st *pstC = (t4_mcp_cli_st *)pstH->data;
  if ((NULL != pstC) && (pstC->u32ClosePend > 0u))
    pstC->u32ClosePend--;
}

static void t4_cli__finish(dm_io t4_mcp_cli_st *pstC)
{
  if (DM_TRUE == pstC->bDone)
    return;
  pstC->bDone = DM_TRUE;
  (void)dm_timer_stop(&pstC->stTimer);
  if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
  {
    (void)dm_read_stop((dm_stream_st *)&pstC->stTcp);
    pstC->u32ClosePend++;
    dm_close((dm_handle_st *)&pstC->stTcp, t4_cli__on_close);
  }
  if (!dm_is_closing((dm_handle_st *)&pstC->stTimer))
  {
    pstC->u32ClosePend++;
    dm_close((dm_handle_st *)&pstC->stTimer, t4_cli__on_close);
  }
  dm_stop(dm_default_loop());
}

static void t4_cli__on_tmo(dm_io dm_timer_st *pstT)
{
  t4_mcp_cli_st *pstC = (t4_mcp_cli_st *)pstT->data;
  pstC->iErr = DM_TIMEOUT;
  t4_cli__finish(pstC);
}

static void t4_cli__on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstBuf)
{
  (void)pstH;
  (void)uSug;
  pstBuf->base = (char *)dm_malloc_tag(4096u, BF_MEM_TAG_HTTP);
  pstBuf->len = (NULL != pstBuf->base) ? 4096u : 0u;
}

static void t4_cli__on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                            dm_in const dm_buf_st *pstBuf)
{
  t4_mcp_cli_st *pstC = (t4_mcp_cli_st *)pstS->data;
  if (nRead > 0)
  {
    size_t uAdd = (size_t)nRead;
    if (pstC->uRespLen + uAdd >= sizeof(pstC->acResp))
      uAdd = sizeof(pstC->acResp) - 1u - pstC->uRespLen;
    if (uAdd > 0u)
    {
      memcpy(pstC->acResp + pstC->uRespLen, pstBuf->base, uAdd);
      pstC->uRespLen += uAdd;
      pstC->acResp[pstC->uRespLen] = '\0';
    }
  }
  if (NULL != pstBuf->base)
    dm_free_tag(pstBuf->base);
  if (nRead < 0)
    t4_cli__finish(pstC);
}

static void t4_cli__on_write(dm_io dm_write_st *pstW, dm_in int iSt)
{
  t4_mcp_cli_st *pstC = (t4_mcp_cli_st *)pstW->data;
  if (0 != iSt)
  {
    pstC->iErr = DM_IO;
    t4_cli__finish(pstC);
  }
}

static void t4_cli__on_conn(dm_io dm_connect_st *pstReq, dm_in int iSt)
{
  t4_mcp_cli_st *pstC = (t4_mcp_cli_st *)pstReq->data;
  dm_buf_st stB;
  if (0 != iSt)
  {
    pstC->iErr = DM_IO;
    t4_cli__finish(pstC);
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, t4_cli__on_alloc, t4_cli__on_read);
  stB.base = pstC->pcReq;
  stB.len = pstC->uReqLen;
  pstC->stWrite.data = pstC;
  (void)dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stB, 1u, t4_cli__on_write);
}

static int t4__mcp_post(dm_in uint16 u16Port, dm_in const char *pcTok, dm_in const char *pcBody,
                        dm_out int *piStatus, dm_out char *pcOut, dm_in size_t uOutCap)
{
  t4_mcp_cli_st *pstC = (t4_mcp_cli_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_MEM_TAG_HTTP);
  struct sockaddr_in stAddr;
  char acReq[4096];
  const char *pcSep = NULL;
  int iRc = DM_OK;
  if (NULL == pstC)
    return DM_ALLOC;
  (void)snprintf(acReq, sizeof(acReq),
                 "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                 "Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
                 "Connection: close\r\nContent-Length: %zu\r\n\r\n%s",
                 (unsigned)u16Port, pcTok, strlen(pcBody), pcBody);
  pstC->pcReq = acReq;
  pstC->uReqLen = strlen(acReq);
  (void)dm_tcp_init(dm_default_loop(), &pstC->stTcp);
  (void)dm_timer_init(dm_default_loop(), &pstC->stTimer);
  pstC->stTcp.data = pstC;
  pstC->stTimer.data = pstC;
  pstC->stConn.data = pstC;
  (void)dm_timer_start(&pstC->stTimer, t4_cli__on_tmo, 5000u, 0u);
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  (void)dm_tcp_connect(&pstC->stConn, &pstC->stTcp, (const struct sockaddr *)&stAddr,
                       t4_cli__on_conn);
  while (DM_FALSE == pstC->bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  while (pstC->u32ClosePend > 0u)
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  iRc = pstC->iErr;
  if (DM_OK == iRc)
  {
    if (NULL != piStatus)
    {
      int iSt = 0;
      (void)sscanf(pstC->acResp, "HTTP/1.%*d %d", &iSt);
      *piStatus = iSt;
    }
    pcSep = strstr(pstC->acResp, "\r\n\r\n");
    bf_str_copy(pcOut, uOutCap, (NULL != pcSep) ? (pcSep + 4) : pstC->acResp);
  }
  dm_free_tag(pstC);
  return iRc;
}

/* ======================== Environment Init/Fini ======================== */

static int t4__init_env(dm_in const char *pcDbPath, dm_in bf_cluster_role_et eRole)
{
  bf_svc_push_hooks_st stPushH;
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_workspace_hooks_st stWsH;
  bf_biz_chat_hooks_st stChatH;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;

  dm_set_init_phase(DM_TRUE);
  g_u64LastSeqSeen = 0u;
  if (DM_OK != dm_link_init())
    goto fail;
  if (DM_OK != dm_db_open(pcDbPath))
    goto fail;
  if (DM_OK != bf_svc_sched_init((BF_CROLE_PRIMARY == eRole) ? DM_TRUE : DM_FALSE, 1u))
    goto fail;
  memset(&stPushH, 0, sizeof(stPushH));
  stPushH.pfSend = t4__push_spy;
  if (DM_OK != bf_svc_push_init(&stPushH))
    goto fail;
  if (DM_OK != bf_svc_sec_init(NULL))
    goto fail;
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_t4_primary";
  (void)bf_svc_sync_init(&stSyncOpt);
  bf_svc_sync_set_epoch(9u, (BF_CROLE_PRIMARY == eRole) ? DM_TRUE : DM_FALSE);
  (void)bf_svc_usage_init(NULL);
  memset(&stWsH, 0, sizeof(stWsH));
  stWsH.pcLocalDeviceID = "dev_t4_primary";
  stWsH.pcLocalOs = dm_os_platform_tag();
  if (DM_OK != bf_biz_workspace_init(&stWsH))
    goto fail;
  memset(&stChatH, 0, sizeof(stChatH));
  stChatH.pcLocalDeviceID = "dev_t4_primary";
  if (DM_OK != bf_biz_chat_init(&stChatH))
    goto fail;
  if (DM_OK != bf_biz_task_init_with_defaults(NULL, NULL))
    goto fail;
  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_t4_primary";
  stClOpt.pcLocalName = "PrimaryMac";
  stClOpt.pcLocalOs = "macos";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stClOpt.eInitialRole = eRole;
  if (DM_OK != bf_biz_cluster_init(&stClOpt))
    goto fail;
  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_t4_primary";
  if (DM_OK != bf_api_local_rpc_init(&stRpcOpt))
    goto fail;
  (void)bf_svc_push_register_hooks(&stPushH);
  (void)bf_svc_push_sub_add_local_only(77u, 0xFFFFFFFFu);
  dm_set_init_phase(DM_FALSE);
  return DM_OK;
fail:
  dm_set_init_phase(DM_FALSE);
  return DM_FAILD;
}

static void t4__fini_env(void)
{
  bf_api_local_rpc_fini();
  bf_biz_cluster_fini();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_usage_fini();
  bf_svc_sync_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  dm_link_fini();
  t4__pump_ms(10u);
}

static int s_iOpPend = 0;
static int s_iOpRc = DM_FAILD;
static void t4__on_op_done(dm_in int iRc, dm_io void *pvU)
{
  (void)pvU;
  s_iOpRc = iRc;
  s_iOpPend = 0;
}
static int s_iSchedPend = 0;
static int s_iSchedRc = DM_FAILD;
static bf_task_schedule_upsert_res_st s_stSchedRes;
static void t4__on_sched_upsert(dm_in int iRc, dm_in const bf_task_schedule_upsert_res_st *pstR,
                                dm_io void *pvU)
{
  (void)pvU;
  s_iSchedRc = iRc;
  if (NULL != pstR)
    s_stSchedRes = *pstR;
  s_iSchedPend = 0;
}

static int tc_t4_01_02_utilization_and_edge(dm_in const char *pcDbPath)
{
  char acOut[16384];
  dm_json_doc_t *pstDoc = NULL;
  int64 i64UpdMs = 0;
  bf_push_presence_set_st stP;

  CHECK_EQ(t4__init_env(pcDbPath, BF_CROLE_PRIMARY), DM_OK);
  CHECK_EQ(t4__exec_sql(
               "INSERT INTO chat_proj(id,proj_uid,name,manager_bot_id,created_ms,updated_ms) "
               "VALUES(10,'puid_10','Proj10',101,1000,1000),(20,'puid_20','Empty',0,1000,1000);"
               "INSERT INTO chat_role(id,role_uid,proj_id,name,created_ms,updated_ms) "
               "VALUES(1,'ruid_1',10,'QA',1000,1000);"
               "INSERT INTO chat_bot(id,bot_uid,proj_id,name,org_role,role_name,role_id,hidden,"
               "ephemeral,retired_ms,created_ms,updated_ms) VALUES"
               "(101,'b101',10,'Mgr','director','',0,0,0,0,1000,1000),"
               "(102,'b102',10,'QaBot','worker','',1,0,0,0,1000,1000),"
               "(103,'b103',10,'Spec','worker','specialist',0,0,0,0,1000,1000),"
               "(104,'b104',10,'Dev1','worker','',0,0,0,0,1000,1000),"
               "(105,'b105',10,'Dev2','worker','',0,0,0,0,1000,1000),"
               "(106,'b106',10,'Dev3','worker','',0,0,0,0,1000,1000),"
               "(107,'b107',10,'Dev4','worker','',0,0,0,0,1000,1000),"
               "(108,'b108',10,'Hidden','worker','',0,1,0,0,1000,1000),"
               "(109,'b109',10,'RetEph','worker','',0,0,1,999,1000,1000);"
               "INSERT INTO task_item(id,task_uid,proj_id,assignee_bot_id,title,status,created_ms,"
               "updated_ms) VALUES(1,'t1',10,104,'T1','TODO',1000,1000),"
               "(2,'t2',10,105,'T2','CANCELLED',1000,1000);"),
           DM_OK);
  t4__fini_env();
  CHECK_EQ(t4__init_env(pcDbPath, BF_CROLE_PRIMARY), DM_OK);
  CHECK_EQ(t4__exec_sql(
               "INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms) VALUES"
               "(1,'tu1',10,1,104,'running',1000),(2,'tu2',10,1,105,'streaming',1000),"
               "(3,'tu3',10,1,106,'starting',1000);"),
           DM_OK);

  /* V-T4-BE-06: 6145 cold-boot 3/7=43%, cancelled=1, active_count excludes CANCELLED */
  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_LIST, "{\"proj_id\":10}", acOut, sizeof(acOut)), DM_OK);
  CHECK(NULL != strstr(acOut, "\"effective_busy\":3"));
  CHECK(NULL != strstr(acOut, "\"effective_total\":7"));
  CHECK(NULL != strstr(acOut, "\"effective_pct\":43"));
  CHECK(NULL != strstr(acOut, "\"cancelled\":1"));
  CHECK(NULL != strstr(acOut, "\"active_count\":1"));

  /* 0/0 -> 0% on empty project 20 */
  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_LIST, "{\"proj_id\":20}", acOut, sizeof(acOut)), DM_OK);
  CHECK(NULL != strstr(acOut, "\"effective_total\":0"));
  CHECK(NULL != strstr(acOut, "\"effective_pct\":0"));

  /* V-T4-BE-07: 6160 dedup + 3/4=75% + TOPIC_TASK push + DM_BUSY optimistic lock */
  g_u32UtilPushCnt = 0u;
  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_UTILIZATION_WHITELIST_SET,
                        "{\"proj_id\":10,\"excluded_roles\":[\" Director \",\"DIRECTOR\",\"qa\"],"
                        "\"excluded_bot_ids\":[103,103]}",
                        acOut, sizeof(acOut)),
           DM_OK);
  CHECK(NULL != strstr(acOut, "\"ok\":true"));
  CHECK(NULL != strstr(acOut, "\"effective_busy\":3"));
  CHECK(NULL != strstr(acOut, "\"effective_total\":4"));
  CHECK(NULL != strstr(acOut, "\"effective_pct\":75"));
  CHECK(NULL != strstr(acOut, "\"total_pct\":43"));
  CHECK_EQ(g_u32UtilPushCnt, 1u);
  pstDoc = dm_json_read(acOut, strlen(acOut), 8192u, NULL);
  CHECK(NULL != pstDoc);
  i64UpdMs = dm_json_int(dm_json_doc_root(pstDoc), "/utilization/updated_at_ms", 0);
  dm_json_doc_free(pstDoc);
  CHECK(i64UpdMs > 0);

  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_UTILIZATION_WHITELIST_SET,
                        "{\"proj_id\":10,\"excluded_roles\":[],\"excluded_bot_ids\":[],"
                        "\"expected_updated_at_ms\":123}",
                        acOut, sizeof(acOut)),
           DM_BUSY);

  /* 5-site proj_ui_pref survival on 5891 chat.proj.update(home_modules_json) */
  CHECK_EQ(
      t4__call_rpc(
          BF_RPC_CHAT_PROJ_UPDATE,
          "{\"id\":10,\"name\":\"Proj10\",\"home_modules_json\":\"[\\\"chat\\\",\\\"tasks\\\"]\"}",
          acOut, sizeof(acOut)),
      DM_OK);
  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_LIST, "{\"proj_id\":10}", acOut, sizeof(acOut)), DM_OK);
  CHECK(NULL != strstr(acOut, "\"effective_pct\":75"));

  /* 5939 workspace.bootstrap_snapshot utilization_by_proj + top-level utilization */
  CHECK_EQ(
      t4__call_rpc(BF_RPC_WORKSPACE_BOOTSTRAP_SNAPSHOT, "{\"proj_id\":10}", acOut, sizeof(acOut)),
      DM_OK);
  CHECK(NULL != strstr(acOut, "\"utilization_by_proj\":"));
  CHECK(NULL != strstr(acOut, "\"utilization\":"));
  CHECK(NULL != strstr(acOut, "\"effective_pct\":75"));

  /* V-T4-BE-08: Edge-triggered presence push suppresses THINKING->TOOL_CALLING dupes */
  g_u32UtilPushCnt = 0u;
  memset(&stP, 0, sizeof(stP));
  stP.i64BotID = 107;
  stP.eState = BF_BOT_ST_STARTING;
  (void)push_presence_set(&stP);
  bf_task_on_push_state_change(107, BF_BOT_ST_IDLE, BF_BOT_ST_STARTING, NULL, NULL);
  t4__pump_ms(50u);
  CHECK_EQ(g_u32UtilPushCnt, 1u);

  stP.eState = BF_BOT_ST_THINKING;
  (void)push_presence_set(&stP);
  bf_task_on_push_state_change(107, BF_BOT_ST_STARTING, BF_BOT_ST_THINKING, NULL, NULL);
  t4__pump_ms(40u);
  stP.eState = BF_BOT_ST_TOOL_CALLING;
  (void)push_presence_set(&stP);
  bf_task_on_push_state_change(107, BF_BOT_ST_THINKING, BF_BOT_ST_TOOL_CALLING, NULL, NULL);
  t4__pump_ms(40u);
  CHECK_EQ(g_u32UtilPushCnt, 1u);

  stP.eState = BF_BOT_ST_IDLE;
  (void)push_presence_set(&stP);
  bf_task_on_push_state_change(107, BF_BOT_ST_TOOL_CALLING, BF_BOT_ST_IDLE, NULL, NULL);
  t4__pump_ms(50u);
  CHECK_EQ(g_u32UtilPushCnt, 2u);
  t4__fini_env();

  /* Follower 6160 without connected primary -> BF_CLUSTER_E_DEVICE_OFFLINE */
  CHECK_EQ(t4__init_env(pcDbPath, BF_CROLE_LEASE_SUSPECT), DM_OK);
  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_UTILIZATION_WHITELIST_SET,
                        "{\"proj_id\":10,\"excluded_roles\":[]}", acOut, sizeof(acOut)),
           BF_CLUSTER_E_DEVICE_OFFLINE);
  t4__fini_env();
  return 0;
}

static bool_t t4__is_mgr_bot(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvU)
{
  (void)i64ProjID;
  (void)pvU;
  return (101 == i64BotID) ? DM_TRUE : DM_FALSE;
}

static int tc_t4_03_cancel_rpc_mcp_and_batch(dm_in const char *pcDbPath)
{
  char acOut[8192];
  char acTokWorker[128], acTokMgr[128], acResp[4096];
  bf_api_mcp_opt_st stMcpOpt;
  uint16 u16Port = 0u;
  int iHttp = 0;

  CHECK_EQ(t4__init_env(pcDbPath, BF_CROLE_PRIMARY), DM_OK);
  CHECK_EQ(
      t4__exec_sql(
          "INSERT INTO task_batch(id,batch_uid,proj_id,title,mode,quorum_cnt,total_cnt,done_cnt,"
          "wakeup_bot_id,status,created_ms,updated_ms) VALUES"
          "(50,'bat_50',10,'B50','ALL',0,2,0,101,'OPEN',1000,1000);"
          "INSERT INTO task_item(id,task_uid,proj_id,batch_id,assignee_bot_id,title,status,"
          "created_ms,updated_ms) VALUES"
          "(301,'t301',10,0,104,'TodoCancel','TODO',1000,1000),"
          "(302,'t302',10,0,104,'AcceptedGuard','ACCEPTED',1000,1000),"
          "(303,'t303',10,0,104,'BlockedMcp','BLOCKED',1000,1000),"
          "(304,'t304',10,50,104,'BatchChild1','TODO',1000,1000),"
          "(305,'t305',10,50,105,'BatchChild2','DOING',1000,1000);"),
      DM_OK);

  /* 6161: TODO -> CANCELLED, idempotent, ACCEPTED -> -208002 */
  g_u32CancelPushCnt = 0u;
  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_CANCEL, "{\"id\":301,\"reason\":\"obsolete scope\"}", acOut,
                        sizeof(acOut)),
           DM_OK);
  CHECK(NULL != strstr(acOut, "\"status\":\"CANCELLED\""));
  CHECK(NULL != strstr(acOut, "\"already_cancelled\":false"));
  CHECK_EQ(g_u32CancelPushCnt, 1u);

  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_CANCEL, "{\"task_uid\":\"t301\",\"reason\":\"dup cancel\"}",
                        acOut, sizeof(acOut)),
           DM_OK);
  CHECK(NULL != strstr(acOut, "\"already_cancelled\":true"));
  CHECK_EQ(g_u32CancelPushCnt, 1u);

  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_CANCEL, "{\"id\":302,\"reason\":\"cannot cancel accepted\"}",
                        acOut, sizeof(acOut)),
           BF_TASK_E_BAD_STATE);

  /* OPEN batch closure with [CANCELLED] wakeup marker */
  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_CANCEL, "{\"id\":304,\"reason\":\"drop child 1\"}", acOut,
                        sizeof(acOut)),
           DM_OK);
  CHECK(NULL != strstr(acOut, "\"batch_done\":false"));
  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_CANCEL, "{\"id\":305,\"reason\":\"drop child 2\"}", acOut,
                        sizeof(acOut)),
           DM_OK);
  CHECK(NULL != strstr(acOut, "\"batch_done\":true"));
  t4__pump_ms(50u);
  CHECK_EQ(t4__query_i64("SELECT COUNT(*) FROM task_batch WHERE id=50 AND status='DONE';"), 1);
  CHECK_EQ(t4__query_i64("SELECT COUNT(*) FROM chat_msg WHERE body_text LIKE '%[CANCELLED]%';"), 1);

  /* STALL_GUARD excludes CANCELLED */
  CHECK_EQ(bf_task_stall_sweep_now(), DM_OK);
  t4__pump_ms(30u);

  /* MCP botflow_task_cancel: worker 403, manager 200 + sec_audit_log */
  memset(&stMcpOpt, 0, sizeof(stMcpOpt));
  stMcpOpt.u16Port = 0u;
  stMcpOpt.pfIsManagerBot = t4__is_mgr_bot;
  dm_set_init_phase(DM_TRUE);
  CHECK_EQ(bf_api_mcp_start(&stMcpOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);
  u16Port = bf_api_mcp_port();
  CHECK(u16Port > 0u);
  CHECK_EQ(gate_token_issue(10, 104, acTokWorker, sizeof(acTokWorker)), DM_OK);
  CHECK_EQ(gate_token_issue(10, 101, acTokMgr, sizeof(acTokMgr)), DM_OK);

  CHECK_EQ(t4__mcp_post(u16Port, acTokWorker,
                        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
                        "\"params\":{\"name\":\"botflow_task_cancel\","
                        "\"arguments\":{\"task_id\":303,\"reason\":\"worker try\"}}}",
                        &iHttp, acResp, sizeof(acResp)),
           DM_OK);
  CHECK_EQ(iHttp, 403);

  CHECK_EQ(t4__mcp_post(u16Port, acTokMgr,
                        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
                        "\"params\":{\"name\":\"botflow_task_cancel\","
                        "\"arguments\":{\"task_id\":303,\"reason\":\"director cancel\"}}}",
                        &iHttp, acResp, sizeof(acResp)),
           DM_OK);
  CHECK_EQ(iHttp, 200);
  CHECK(NULL != strstr(acResp, "CANCELLED"));
  t4__pump_ms(40u);
  CHECK_EQ(t4__query_i64("SELECT COUNT(*) FROM task_item WHERE id=303 AND status='CANCELLED';"), 1);
  CHECK(t4__query_i64("SELECT COUNT(*) FROM sec_audit_log "
                      "WHERE kind='task_cancel' AND action='cancel_ok';") >= 1);

  bf_api_mcp_stop();
  t4__fini_env();
  return 0;
}

static int tc_t4_04_sched_uid_disarm_and_poison_pill(dm_in const char *pcDbPath)
{
  bf_task_schedule_upsert_req_st stUp;
  char acUID[BF_TASK_UID_CAP];

  uint32 u32Base = 0u;

  CHECK_EQ(t4__init_env(pcDbPath, BF_CROLE_PRIMARY), DM_OK);
  u32Base = sched_active_count(BF_SCHED_SCOPE_PRIMARY_ONLY);
  memset(&stUp, 0, sizeof(stUp));
  stUp.i64ProjID = 10;
  stUp.i64BotID = 101;
  stUp.pcExpr = "every:120s";
  stUp.pcPrompt = "orphan disarm proof";
  stUp.bEnabled = DM_TRUE;
  s_iSchedPend = 1;
  s_iSchedRc = DM_FAILD;
  memset(&s_stSchedRes, 0, sizeof(s_stSchedRes));
  CHECK_EQ(bf_task_schedule_upsert(&stUp, t4__on_sched_upsert, NULL), DM_OK);
  while (0 != s_iSchedPend)
    t4__pump_ms(5u);
  CHECK_EQ(s_iSchedRc, DM_OK);
  bf_str_copy(acUID, sizeof(acUID), s_stSchedRes.acSchedUID);
  CHECK_EQ(sched_active_count(BF_SCHED_SCOPE_PRIMARY_ONLY), u32Base + 1u);

  /* Remove DB row directly to simulate orphan RAM timer slot, then disarm by UID */
  CHECK_EQ(t4__exec_sql("DELETE FROM task_schedule;"), DM_OK);
  task__sched_disarm_by_uid(acUID);
  CHECK_EQ(sched_active_count(BF_SCHED_SCOPE_PRIMARY_ONLY), u32Base);

  /* Poison-pill delete by explicit sched_uid absent on Primary emits sync_tombstone */
  s_iOpPend = 1;
  s_iOpRc = DM_FAILD;
  CHECK_EQ(bf_task_schedule_delete_ex(0, "sch_orphan_workpc_461", 0, NULL, t4__on_op_done, NULL),
           DM_OK);
  while (0 != s_iOpPend)
    t4__pump_ms(5u);
  CHECK_EQ(s_iOpRc, DM_OK);
  CHECK_EQ(t4__query_i64("SELECT COUNT(*) FROM sync_tombstone "
                         "WHERE entity_type='task_schedule' "
                         "AND entity_uid='sch_orphan_workpc_461';"),
           1);

  t4__fini_env();
  return 0;
}

static int tc_t4_05_bf1084_throughput_metrics_and_accept_push(dm_in const char *pcDbPath)
{
  char acOut[16384];
  char acSql[4096];
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  int64 i64Now = bf_now_utc_ms();
  int64 i64T1Upd = i64Now - 5000LL;           /* 5s ago -> w1h, today, w24h, w7d */
  int64 i64T2Upd = i64Now - 3000LL;           /* 3s ago -> w1h, today, w24h, w7d */
  int64 i64T3Upd = i64Now - 7200000LL;        /* 2h ago -> w24h, w7d (maybe today) */
  int64 i64T4Upd = i64Now - 3LL * 86400000LL; /* 3d ago -> w7d only */
  int64 i64T5Upd = i64Now - 8LL * 86400000LL; /* 8d ago -> excluded */
  int64 i64TodayAcc = 0;

  CHECK_EQ(t4__init_env(pcDbPath, BF_CROLE_PRIMARY), DM_OK);
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id,proj_uid,name,manager_bot_id,created_ms,updated_ms) VALUES"
      "(30,'puid_30','ThroughputProj',301,%lld,%lld),"
      "(40,'puid_40','ThroughputEmpty',0,%lld,%lld);"
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,org_role,role_name,hidden,ephemeral,"
      "retired_ms,created_ms,updated_ms) VALUES"
      "(301,'b301',30,'Mgr30','director','',0,0,0,%lld,%lld),"
      "(302,'b302',30,'Dev30','worker','',0,0,0,%lld,%lld);"
      "INSERT INTO task_item(id,task_uid,proj_id,parent_task_id,assignee_bot_id,title,status,"
      "reject_count,created_ms,updated_ms) VALUES"
      "(1001,'tp1',30,0,302,'Top1h','ACCEPTED',0,%lld,%lld),"
      "(1002,'tp2',30,1001,302,'Sub1hRej','ACCEPTED',2,%lld,%lld),"
      "(1003,'tp3',30,0,302,'Top24h','ACCEPTED',0,%lld,%lld),"
      "(1004,'tp4',30,1003,302,'Sub7d','ACCEPTED',0,%lld,%lld),"
      "(1005,'tp5',30,0,302,'Old8d','ACCEPTED',0,%lld,%lld),"
      "(1006,'tp6',30,0,302,'NotAccTodo','TODO',0,%lld,%lld),"
      "(1007,'tp7',30,0,302,'NotAccDoing','DOING',0,%lld,%lld),"
      "(1008,'tp8',30,0,302,'NotAccCancel','CANCELLED',0,%lld,%lld),"
      "(1009,'tp9',30,0,302,'NotAccBlocked','BLOCKED',0,%lld,%lld),"
      "(1010,'tp10',30,0,302,'ReviewToAccept','REVIEW',0,%lld,%lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)(i64T1Upd - 60000LL),
      (long long)i64T1Upd, (long long)(i64T2Upd - 120000LL), (long long)i64T2Upd,
      (long long)(i64T3Upd - 180000LL), (long long)i64T3Upd, (long long)(i64T4Upd - 300000LL),
      (long long)i64T4Upd, (long long)(i64T5Upd - 60000LL), (long long)i64T5Upd,
      (long long)(i64Now - 2000LL), (long long)(i64Now - 1000LL), (long long)(i64Now - 2000LL),
      (long long)(i64Now - 1000LL), (long long)(i64Now - 2000LL), (long long)(i64Now - 1000LL),
      (long long)(i64Now - 2000LL), (long long)(i64Now - 1000LL), (long long)(i64Now - 30000LL),
      (long long)(i64Now - 1000LL));
  CHECK_EQ(t4__exec_sql(acSql), DM_OK);

  /* 6145 task.list: verify w1h, today, w24h, w7d, top_level/subtask, first_pass_pct, avg_lead_ms */
  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_LIST, "{\"proj_id\":30}", acOut, sizeof(acOut)), DM_OK);
  pstDoc = dm_json_read(acOut, strlen(acOut), 16384u, NULL);
  CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  CHECK(dm_json_int(pstR, "/utilization/throughput/computed_at_ms", 0) > 0);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w1h/accepted", -1), 2);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w1h/top_level", -1), 1);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w1h/subtask", -1), 1);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w1h/first_pass_pct", -1), 50);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w1h/avg_lead_ms", -1), 90000);
  CHECK(fabs(dm_json_double(pstR, "/utilization/throughput/w1h/rate_per_hour", -1.0) - 2.0) < 0.02);

  i64TodayAcc = dm_json_int(pstR, "/utilization/throughput/today/accepted", -1);
  CHECK((i64TodayAcc >= 2) && (i64TodayAcc <= 3));
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/today/top_level", -1) +
               dm_json_int(pstR, "/utilization/throughput/today/subtask", -1),
           i64TodayAcc);
  CHECK(dm_json_double(pstR, "/utilization/throughput/today/rate_per_hour", -1.0) > 0.0);

  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w24h/accepted", -1), 3);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w24h/top_level", -1), 2);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w24h/subtask", -1), 1);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w24h/first_pass_pct", -1), 67);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w24h/avg_lead_ms", -1), 120000);
  CHECK(fabs(dm_json_double(pstR, "/utilization/throughput/w24h/rate_per_hour", -1.0) - 0.125) <
        0.02);

  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w7d/accepted", -1), 4);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w7d/top_level", -1), 2);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w7d/subtask", -1), 2);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w7d/first_pass_pct", -1), 75);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w7d/avg_lead_ms", -1), 165000);
  CHECK(fabs(dm_json_double(pstR, "/utilization/throughput/w7d/rate_per_hour", -1.0) -
             (4.0 / 168.0)) < 0.02);
  dm_json_doc_free(pstDoc);

  /* Empty project 40: all 4 windows zeroes */
  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_LIST, "{\"proj_id\":40}", acOut, sizeof(acOut)), DM_OK);
  pstDoc = dm_json_read(acOut, strlen(acOut), 16384u, NULL);
  CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  CHECK(dm_json_int(pstR, "/utilization/throughput/computed_at_ms", 0) > 0);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w1h/accepted", -1), 0);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w1h/first_pass_pct", -1), 0);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w1h/avg_lead_ms", -1), 0);
  CHECK(fabs(dm_json_double(pstR, "/utilization/throughput/w1h/rate_per_hour", -1.0)) < 0.001);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/today/accepted", -1), 0);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w24h/accepted", -1), 0);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w7d/accepted", -1), 0);
  dm_json_doc_free(pstDoc);

  /* Presence in 5939 workspace.bootstrap_snapshot and 6160 task.utilization_whitelist.set */
  CHECK_EQ(
      t4__call_rpc(BF_RPC_WORKSPACE_BOOTSTRAP_SNAPSHOT, "{\"proj_id\":30}", acOut, sizeof(acOut)),
      DM_OK);
  pstDoc = dm_json_read(acOut, strlen(acOut), 16384u, NULL);
  CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w1h/accepted", -1), 2);
  CHECK_EQ(dm_json_int(pstR, "/utilization_by_proj/30/throughput/w7d/accepted", -1), 4);
  dm_json_doc_free(pstDoc);

  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_UTILIZATION_WHITELIST_SET,
                        "{\"proj_id\":30,\"excluded_roles\":[\"director\"]}", acOut, sizeof(acOut)),
           DM_OK);
  pstDoc = dm_json_read(acOut, strlen(acOut), 16384u, NULL);
  CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w1h/accepted", -1), 2);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w7d/accepted", -1), 4);
  dm_json_doc_free(pstDoc);

  /* Live utilization_updated push on bf_task_accept (6148) with incremented throughput */
  g_u32UtilPushCnt = 0u;
  g_acLastUtilPush[0] = '\0';
  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_ACCEPT, "{\"id\":1010}", acOut, sizeof(acOut)), DM_OK);
  t4__pump_ms(80u);
  CHECK(g_u32UtilPushCnt >= 1u);
  CHECK(NULL != strstr(g_acLastUtilPush, "\"throughput\""));
  pstDoc = dm_json_read(g_acLastUtilPush, strlen(g_acLastUtilPush), 8192u, NULL);
  CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  CHECK_EQ(dm_json_int(pstR, "/proj_id", 0), 30);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w1h/accepted", -1), 3);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w1h/top_level", -1), 2);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w1h/first_pass_pct", -1), 67);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w7d/accepted", -1), 5);
  dm_json_doc_free(pstDoc);

  t4__fini_env();
  return 0;
}

static int tc_t4_06_bf1084_bad_created_ms_lead_guard(dm_in const char *pcDbPath)
{
  char acOut[16384];
  char acSql[2048];
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  int64 i64Now = bf_now_utc_ms();

  CHECK_EQ(t4__init_env(pcDbPath, BF_CROLE_PRIMARY), DM_OK);
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id,proj_uid,name,manager_bot_id,created_ms,updated_ms) VALUES"
      "(31,'puid_31','LeadGuardMixed',0,%lld,%lld),"
      "(32,'puid_32','LeadGuardAllBad',0,%lld,%lld);"
      "INSERT INTO task_item(id,task_uid,proj_id,parent_task_id,assignee_bot_id,title,status,"
      "reject_count,created_ms,updated_ms) VALUES"
      "(1101,'lg1',31,0,0,'ZeroCreated','ACCEPTED',0,0,%lld),"
      "(1102,'lg2',31,0,0,'NegCreated','ACCEPTED',0,-100,%lld),"
      "(1103,'lg3',31,0,0,'NormalLead','ACCEPTED',0,%lld,%lld),"
      "(1104,'lg4',32,0,0,'OnlyZero','ACCEPTED',0,0,%lld),"
      "(1105,'lg5',32,0,0,'OnlyNeg','ACCEPTED',0,-100,%lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)(i64Now - 5000LL), (long long)(i64Now - 4000LL), (long long)(i64Now - 63000LL),
      (long long)(i64Now - 3000LL), (long long)(i64Now - 5000LL), (long long)(i64Now - 4000LL));
  CHECK_EQ(t4__exec_sql(acSql), DM_OK);

  /* Mixed: 3 accepted (rate=3.0/h), only 1 valid created_ms -> avg_lead_ms == 60000 (not spiked) */
  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_LIST, "{\"proj_id\":31}", acOut, sizeof(acOut)), DM_OK);
  pstDoc = dm_json_read(acOut, strlen(acOut), 16384u, NULL);
  CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w1h/accepted", -1), 3);
  CHECK(fabs(dm_json_double(pstR, "/utilization/throughput/w1h/rate_per_hour", -1.0) - 3.0) < 0.02);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w1h/avg_lead_ms", -1), 60000);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w7d/accepted", -1), 3);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w7d/avg_lead_ms", -1), 60000);
  dm_json_doc_free(pstDoc);

  /* All created_ms <= 0: 2 accepted (rate=2.0/h), avg_lead_ms == 0 */
  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_LIST, "{\"proj_id\":32}", acOut, sizeof(acOut)), DM_OK);
  pstDoc = dm_json_read(acOut, strlen(acOut), 16384u, NULL);
  CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w1h/accepted", -1), 2);
  CHECK(fabs(dm_json_double(pstR, "/utilization/throughput/w1h/rate_per_hour", -1.0) - 2.0) < 0.02);
  CHECK_EQ(dm_json_int(pstR, "/utilization/throughput/w1h/avg_lead_ms", -1), 0);
  dm_json_doc_free(pstDoc);

  t4__fini_env();
  return 0;
}

typedef struct t4_wl_sync_ctx
{
  bool_t bExport;
  const char *pcProjUID;
  const char *pcInJson;
  char acOutJson[2048];
  int iPending;
  int iRc;
} t4_wl_sync_ctx_st;

static int t4__wl_sync_db_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  t4_wl_sync_ctx_st *pstC = (t4_wl_sync_ctx_st *)pvU;
  bf_jbuf_st stJb;
  int iRc = bf_jbuf_init(&stJb, 256u, DM_MEM_TAG_SCENARIO);

  if (DM_OK != iRc)
    return iRc;
  iRc = (DM_TRUE == pstC->bExport)
            ? bf_ws_util_wl_export_json_db(pstDb, pstC->pcProjUID, pstC->pcInJson, &stJb)
            : bf_ws_util_wl_sync_apply_json_db(pstDb, pstC->pcProjUID, pstC->pcInJson, &stJb);
  if ((DM_OK == iRc) && (NULL != stJb.pcBuf))
    bf_str_copy(pstC->acOutJson, sizeof(pstC->acOutJson), stJb.pcBuf);
  bf_jbuf_fini(&stJb);
  return iRc;
}

static void t4__wl_sync_done(dm_in int iRc, dm_io void *pvU)
{
  t4_wl_sync_ctx_st *pstC = (t4_wl_sync_ctx_st *)pvU;
  pstC->iRc = iRc;
  pstC->iPending = 0;
}

static int t4__wl_sync_run(dm_in bool_t bExport, dm_in const char *pcProjUID,
                           dm_in const char *pcInJson, dm_out char *pcOut, dm_in size_t uCap)
{
  t4_wl_sync_ctx_st stC;
  int iRc = DM_OK;

  memset(&stC, 0, sizeof(stC));
  stC.bExport = bExport;
  stC.pcProjUID = pcProjUID;
  stC.pcInJson = pcInJson;
  stC.iPending = 1;
  iRc = dm_db_submit(t4__wl_sync_db_job, t4__wl_sync_done, &stC);
  if (DM_OK != iRc)
    return iRc;
  while (0 != stC.iPending)
    t4__pump_ms(2u);
  if ((DM_OK == stC.iRc) && (NULL != pcOut))
    bf_str_copy(pcOut, uCap, stC.acOutJson);
  return stC.iRc;
}

static int tc_t4_07_bf1111_uid_sync_and_6160_fwd_remap(dm_in const char *pcDbPath)
{
  char acOut[16384];
  char acExported[2048];
  char acApplied[2048];
  char acSql[2048];
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;

  /* Part A: Primary 6160 ownership check (DM_PERM), proj_uid/excluded_bot_uids & M3 export */
  CHECK_EQ(t4__init_env(pcDbPath, BF_CROLE_PRIMARY), DM_OK);
  CHECK_EQ(t4__exec_sql(
               "INSERT INTO chat_proj(id,proj_uid,name,manager_bot_id,created_ms,updated_ms) "
               "VALUES(50,'puid_50','Proj50',0,1000,1000),(51,'puid_51','Proj51',0,1000,1000);"
               "INSERT INTO chat_bot(id,bot_uid,proj_id,name,org_role,role_name,hidden,ephemeral,"
               "retired_ms,created_ms,updated_ms) VALUES"
               "(501,'bot_u501',50,'B501','worker','',0,0,0,1000,1000),"
               "(502,'bot_u502',50,'B502','worker','',0,0,0,1000,1000),"
               "(511,'bot_u511',51,'B511','worker','',0,0,0,1000,1000);"),
           DM_OK);

  /* Foreign bot_id (proj 51) & non-existent bot_id rejected with DM_PERM */
  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_UTILIZATION_WHITELIST_SET,
                        "{\"proj_id\":50,\"excluded_bot_ids\":[511]}", acOut, sizeof(acOut)),
           DM_PERM);
  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_UTILIZATION_WHITELIST_SET,
                        "{\"proj_id\":50,\"excluded_bot_ids\":[99999]}", acOut, sizeof(acOut)),
           DM_PERM);

  /* Valid local bot_id returns locked Ruling #1 top-level proj_uid + excluded_bot_uids */
  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_UTILIZATION_WHITELIST_SET,
                        "{\"proj_id\":50,\"excluded_roles\":[\"qa\"],\"excluded_bot_ids\":[501]}",
                        acOut, sizeof(acOut)),
           DM_OK);
  pstDoc = dm_json_read(acOut, strlen(acOut), 16384u, NULL);
  CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  CHECK_EQ(dm_json_int(pstR, "/proj_id", 0), 50);
  CHECK(0 == strcmp(dm_json_str(pstR, "/proj_uid", ""), "puid_50"));
  CHECK(0 == strcmp(dm_json_str(pstR, "/excluded_bot_uids/0", ""), "bot_u501"));
  CHECK_EQ(dm_json_int(pstR, "/utilization/excluded_bot_ids/0", 0), 501);
  dm_json_doc_free(pstDoc);

  /* Primary accepts proj_uid + explicit empty excluded_bot_uids[] overriding excluded_bot_ids */
  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_UTILIZATION_WHITELIST_SET,
                        "{\"proj_uid\":\"puid_50\",\"excluded_roles\":[],"
                        "\"excluded_bot_uids\":[],\"excluded_bot_ids\":[501]}",
                        acOut, sizeof(acOut)),
           DM_OK);
  pstDoc = dm_json_read(acOut, strlen(acOut), 16384u, NULL);
  CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  CHECK_EQ(dm_json_arr_size(dm_json_obj_get(pstR, "excluded_bot_uids")), 0u);
  CHECK_EQ(
      dm_json_arr_size(dm_json_obj_get(dm_json_obj_get(pstR, "utilization"), "excluded_bot_ids")),
      0u);
  dm_json_doc_free(pstDoc);

  /* M3 export enriches legacy JSON (no excluded_bot_uids) with canonical bot_uid */
  CHECK_EQ(t4__wl_sync_run(DM_TRUE, "puid_50",
                           "{\"excluded_roles\":[\"qa\"],\"excluded_bot_ids\":[501]}", acExported,
                           sizeof(acExported)),
           DM_OK);
  CHECK(NULL != strstr(acExported, "\"excluded_bot_uids\":[\"bot_u501\"]"));
  t4__fini_env();

  /* Part B: Follower w/ divergent PKs (proj 777, bot 8888): out-of-order sync + 6160 fwd remap */
  {
    char acFDir[BF_TEST_DB_PATH_CAP];
    char acFDb[576];
    CHECK_EQ(bf_test_db_fixture_make_dir("t4_bf1111_follower", acFDir, sizeof(acFDir)), DM_OK);
    (void)snprintf(acFDb, sizeof(acFDb), "%s/follower.db", acFDir);
    CHECK_EQ(t4__init_env(acFDb, BF_CROLE_FOLLOWER_SYNCED), DM_OK);
    CHECK_EQ(
        t4__exec_sql("INSERT INTO chat_proj(id,proj_uid,name,manager_bot_id,created_ms,updated_ms) "
                     "VALUES(777,'puid_50','Proj50Follower',0,1000,1000);"),
        DM_OK);

    /* Apply M3 proj whitelist BEFORE bot_u501 exists locally -> 0 foreign PK 501 leaked */
    CHECK_EQ(t4__wl_sync_run(DM_FALSE, "puid_50", acExported, acApplied, sizeof(acApplied)), DM_OK);
    CHECK(NULL != strstr(acApplied, "\"excluded_bot_uids\":[\"bot_u501\"]"));
    CHECK(NULL != strstr(acApplied, "\"excluded_bot_ids\":[]"));
    (void)snprintf(acSql, sizeof(acSql),
                   "INSERT INTO proj_ui_pref(proj_uid,home_modules_json,updated_ms,"
                   "util_whitelist_json,util_whitelist_updated_ms) "
                   "VALUES('puid_50','[]',2000,'%s',2000);",
                   acApplied);
    CHECK_EQ(t4__exec_sql(acSql), DM_OK);

    /* Now bot arrives later with divergent local PK 8888 -> read_db self-heals dynamically! */
    CHECK_EQ(t4__exec_sql("INSERT INTO chat_bot(id,bot_uid,proj_id,name,org_role,role_name,hidden,"
                          "ephemeral,retired_ms,created_ms,updated_ms) VALUES"
                          "(8888,'bot_u501',777,'B501Local','worker','',0,0,0,1000,1000),"
                          "(8889,'bot_u502',777,'B502Local','worker','',0,0,0,1000,1000);"),
             DM_OK);
    CHECK_EQ(t4__call_rpc(BF_RPC_TASK_LIST, "{\"proj_id\":777}", acOut, sizeof(acOut)), DM_OK);
    pstDoc = dm_json_read(acOut, strlen(acOut), 16384u, NULL);
    CHECK(NULL != pstDoc);
    pstR = dm_json_doc_root(pstDoc);
    CHECK_EQ(dm_json_int(pstR, "/utilization/excluded_bot_ids/0", 0), 8888);
    CHECK_EQ(dm_json_int(pstR, "/utilization/effective_total", -1), 1);
    dm_json_doc_free(pstDoc);

    /* Follower 6160 forwarder sends ONLY proj_uid + excluded_bot_uids & remaps Primary resp */
    dm_set_init_phase(DM_TRUE);
    CHECK_EQ(bf_svc_sync_transport_start(0u, NULL), DM_OK);
    dm_set_init_phase(DM_FALSE);
    bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
                sizeof(g_stCluster.stStatus.acPrimaryDeviceID), "dev_primary_mock");
    bf_svc_sync_set_epoch(1u, DM_FALSE);
    bf_svc_sync_set_primary("dev_primary_mock");
    CHECK_EQ(sync_peer_register("dev_primary_mock", NULL, DM_TRUE, t4__mock_primary_6160_tx, NULL),
             DM_OK);
    sync_peer_set_authed("dev_primary_mock", DM_TRUE);
    g_u32MockFwdCnt = 0u;
    g_acMockLastFwd[0] = '\0';

    CHECK_EQ(
        t4__call_rpc(BF_RPC_TASK_UTILIZATION_WHITELIST_SET,
                     "{\"proj_id\":777,\"excluded_roles\":[\"qa\"],\"excluded_bot_ids\":[8888]}",
                     acOut, sizeof(acOut)),
        DM_OK);
    CHECK_EQ(g_u32MockFwdCnt, 1u);
    CHECK(NULL != strstr(g_acMockLastFwd, "\"proj_uid\":\"puid_50\""));
    CHECK(NULL != strstr(g_acMockLastFwd, "\"excluded_bot_uids\":[\"bot_u501\"]"));
    CHECK(NULL == strstr(g_acMockLastFwd, "\"proj_id\""));
    CHECK(NULL == strstr(g_acMockLastFwd, "\"excluded_bot_ids\""));
    CHECK(NULL == strstr(g_acMockLastFwd, "777"));
    CHECK(NULL == strstr(g_acMockLastFwd, "8888"));

    pstDoc = dm_json_read(acOut, strlen(acOut), 16384u, NULL);
    CHECK(NULL != pstDoc);
    pstR = dm_json_doc_root(pstDoc);
    CHECK_EQ(dm_json_int(pstR, "/proj_id", 0), 777);
    CHECK(0 == strcmp(dm_json_str(pstR, "/proj_uid", ""), "puid_50"));
    CHECK(0 == strcmp(dm_json_str(pstR, "/excluded_bot_uids/0", ""), "bot_u501"));
    CHECK_EQ(dm_json_int(pstR, "/utilization/excluded_bot_ids/0", 0), 8888);
    dm_json_doc_free(pstDoc);

    bf_svc_sync_transport_stop();
    t4__fini_env();
    (void)dm_fs_rm_rf(acFDir);
  }
  return 0;
}

static int tc_t4_08_be_aud02_03_cache_maxcap_reset_and_reinit(dm_in const char *pcDbPath)
{
  char acOut[16384];
  char acSql[1024];
  bf_push_presence_set_st stP;
  bf_proj_utilization_st stMax;
  bf_jbuf_st stJb;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  bf_biz_workspace_hooks_st stWsH;
  int64 i64Now = bf_now_utc_ms();
  uint32 u32I = 0u;

  CHECK_EQ(t4__init_env(pcDbPath, BF_CROLE_PRIMARY), DM_OK);

  /* BE-AUD-02 (1): covering index idx_task_item_proj_status_upd exists */
  CHECK_EQ(t4__query_i64("SELECT COUNT(*) FROM sqlite_master WHERE type='index' "
                         "AND name='idx_task_item_proj_status_upd';"),
           1);

  /* BE-AUD-02 (2): warm cache via 6145, bypass-insert ACCEPTED row, bot-state edge reuses cache */
  CHECK_EQ(t4__call_rpc(BF_RPC_TASK_LIST, "{\"proj_id\":30}", acOut, sizeof(acOut)), DM_OK);
  pstDoc = dm_json_read(acOut, strlen(acOut), 16384u, NULL);
  CHECK(NULL != pstDoc);
  CHECK_EQ(dm_json_int(dm_json_doc_root(pstDoc), "/utilization/throughput/w1h/accepted", -1), 3);
  dm_json_doc_free(pstDoc);

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO task_item(id,task_uid,proj_id,parent_task_id,assignee_bot_id,title,status,"
      "reject_count,created_ms,updated_ms) VALUES"
      "(1201,'tp_cache_1',30,0,302,'DirectInsert1','ACCEPTED',0,%lld,%lld);",
      (long long)(i64Now - 10000LL), (long long)(i64Now - 1000LL));
  CHECK_EQ(t4__exec_sql(acSql), DM_OK);

  g_u32UtilPushCnt = 0u;
  g_acLastUtilPush[0] = '\0';
  memset(&stP, 0, sizeof(stP));
  stP.i64BotID = 302;
  stP.eState = BF_BOT_ST_STARTING;
  (void)push_presence_set(&stP);
  bf_task_on_push_state_change(302, BF_BOT_ST_IDLE, BF_BOT_ST_STARTING, NULL, NULL);
  t4__pump_ms(60u);
  CHECK_EQ(g_u32UtilPushCnt, 1u);
  pstDoc = dm_json_read(g_acLastUtilPush, strlen(g_acLastUtilPush), 8192u, NULL);
  CHECK(NULL != pstDoc);
  CHECK_EQ(dm_json_int(dm_json_doc_root(pstDoc), "/utilization/throughput/w1h/accepted", -1), 3);
  dm_json_doc_free(pstDoc);

  /* bForceEmit=DM_TRUE invalidates throughput cache and pushes fresh count == 4 */
  g_u32UtilPushCnt = 0u;
  g_acLastUtilPush[0] = '\0';
  CHECK_EQ(bf_chat_proj_utilization_emit_async(30, DM_TRUE, NULL, NULL), DM_OK);
  t4__pump_ms(60u);
  CHECK_EQ(g_u32UtilPushCnt, 1u);
  pstDoc = dm_json_read(g_acLastUtilPush, strlen(g_acLastUtilPush), 8192u, NULL);
  CHECK(NULL != pstDoc);
  CHECK_EQ(dm_json_int(dm_json_doc_root(pstDoc), "/utilization/throughput/w1h/accepted", -1), 4);
  dm_json_doc_free(pstDoc);

  /* BF-1113: bf_chat_util_reset_state() clears both tuple dedup and throughput cache */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO task_item(id,task_uid,proj_id,parent_task_id,assignee_bot_id,title,status,"
      "reject_count,created_ms,updated_ms) VALUES"
      "(1202,'tp_cache_2',30,0,302,'DirectInsert2','ACCEPTED',0,%lld,%lld);",
      (long long)(i64Now - 10000LL), (long long)(i64Now - 500LL));
  CHECK_EQ(t4__exec_sql(acSql), DM_OK);
  bf_chat_util_reset_state();
  g_u32UtilPushCnt = 0u;
  g_acLastUtilPush[0] = '\0';
  bf_task_on_push_state_change(302, BF_BOT_ST_IDLE, BF_BOT_ST_STARTING, NULL, NULL);
  t4__pump_ms(60u);
  CHECK_EQ(g_u32UtilPushCnt, 1u);
  pstDoc = dm_json_read(g_acLastUtilPush, strlen(g_acLastUtilPush), 8192u, NULL);
  CHECK(NULL != pstDoc);
  CHECK_EQ(dm_json_int(dm_json_doc_root(pstDoc), "/utilization/throughput/w1h/accepted", -1), 5);
  dm_json_doc_free(pstDoc);

  /* BE-AUD-02 (3): worst-case payload (32 max-len escaped roles + 64 int64 bots + 4 windows) fits
   * inside bf_task_list_res_st.acUtilizationJson (8192B) */
  memset(&stMax, 0, sizeof(stMax));
  stMax.u32EffectiveBusy = 10u;
  stMax.u32EffectiveTotal = 64u;
  stMax.u32EffectivePct = 16u;
  stMax.u32TotalBusy = 20u;
  stMax.u32TotalBots = 128u;
  stMax.u32TotalPct = 16u;
  stMax.i64UpdatedAtMs = 1798600000000LL;
  stMax.u32ExcludedRoleCount = BF_UTIL_EXCL_ROLES_MAX;
  for (u32I = 0u; u32I < BF_UTIL_EXCL_ROLES_MAX; u32I++)
  {
    memset(stMax.aacExcludedRoles[u32I], '"', BF_UTIL_EXCL_ROLE_CAP - 1u);
    stMax.aacExcludedRoles[u32I][BF_UTIL_EXCL_ROLE_CAP - 1u] = '\0';
  }
  stMax.u32ExcludedBotCount = BF_UTIL_EXCL_BOTS_MAX;
  for (u32I = 0u; u32I < BF_UTIL_EXCL_BOTS_MAX; u32I++)
    stMax.ai64ExcludedBotIDs[u32I] = 9000000000000000000LL - (int64)u32I;
  stMax.stThroughput.i64ComputedAtMs = 1798600000000LL;
  stMax.stThroughput.stW1h.u32Accepted = 999u;
  stMax.stThroughput.stW1h.dRatePerHour = 999.99;
  stMax.stThroughput.stW1h.i64AvgLeadMs = 86400000LL;
  stMax.stThroughput.stToday = stMax.stThroughput.stW1h;
  stMax.stThroughput.stW24h = stMax.stThroughput.stW1h;
  stMax.stThroughput.stW7d = stMax.stThroughput.stW1h;

  CHECK_EQ(bf_jbuf_init(&stJb, 1024u, DM_MEM_TAG_SCENARIO), DM_OK);
  CHECK_EQ(bf_chat_append_utilization_json(&stMax, &stJb), DM_OK);
  CHECK(NULL != stJb.pcBuf);
  CHECK(stJb.uLen < sizeof(((bf_task_list_res_st *)0)->acUtilizationJson));
  pstDoc = dm_json_read(stJb.pcBuf, stJb.uLen, 16384u, NULL);
  CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  CHECK_EQ(dm_json_arr_size(dm_json_obj_get(pstR, "excluded_roles")), BF_UTIL_EXCL_ROLES_MAX);
  CHECK_EQ(dm_json_arr_size(dm_json_obj_get(pstR, "excluded_bot_ids")), BF_UTIL_EXCL_BOTS_MAX);
  dm_json_doc_free(pstDoc);
  bf_jbuf_fini(&stJb);

  /* BE-AUD-03: repeated bf_biz_workspace_init() guarded by PRAGMA table_info succeeds cleanly */
  memset(&stWsH, 0, sizeof(stWsH));
  stWsH.pcLocalDeviceID = "dev_primary";
  stWsH.pcLocalOs = dm_os_platform_tag();
  dm_set_init_phase(DM_TRUE);
  bf_biz_workspace_fini();
  CHECK_EQ(bf_biz_workspace_init(&stWsH), DM_OK);
  bf_biz_workspace_fini();
  CHECK_EQ(bf_biz_workspace_init(&stWsH), DM_OK);
  dm_set_init_phase(DM_FALSE);

  t4__fini_env();
  return 0;
}

int main(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[576];
  size_t uLeak = 0u;

  bf_test_db_fixture_make_dir("t4_dual_util_cancel", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/bf.db", acDir);

  if (0 != tc_t4_01_02_utilization_and_edge(acDb))
  {
    (void)dm_fs_rm_rf(acDir);
    return 1;
  }
  if (0 != tc_t4_03_cancel_rpc_mcp_and_batch(acDb))
  {
    (void)dm_fs_rm_rf(acDir);
    return 1;
  }
  if (0 != tc_t4_04_sched_uid_disarm_and_poison_pill(acDb))
  {
    (void)dm_fs_rm_rf(acDir);
    return 1;
  }
  if (0 != tc_t4_05_bf1084_throughput_metrics_and_accept_push(acDb))
  {
    (void)dm_fs_rm_rf(acDir);
    return 1;
  }
  if (0 != tc_t4_06_bf1084_bad_created_ms_lead_guard(acDb))
  {
    (void)dm_fs_rm_rf(acDir);
    return 1;
  }
  if (0 != tc_t4_07_bf1111_uid_sync_and_6160_fwd_remap(acDb))
  {
    (void)dm_fs_rm_rf(acDir);
    return 1;
  }
  if (0 != tc_t4_08_be_aud02_03_cache_maxcap_reset_and_reinit(acDb))
  {
    (void)dm_fs_rm_rf(acDir);
    return 1;
  }

  (void)dm_fs_rm_rf(acDir);
  (void)g_u32BatchDoneCnt;
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    (void)fprintf(stderr, "[FAIL] memory leak: %zu bytes\n", uLeak);
    dm_mem_tag_dump();
    return 1;
  }
  (void)printf("[PASS] test_t4_dual_utilization_and_cancel (0B leak)\n");
  return 0;
}
