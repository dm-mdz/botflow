/**
 ******************************************************************************
 * @file    test_bf842_batch_create_sync.c
 * @brief   BF-842 (P1) 确定性单元测试（5 项 L1 用例，0 伪造桩，0B 泄漏）：
 *          1. case_batch_create_notifies_batch_and_all_child_tasks (1+4 sync);
 *          2. case_batch_create_resolves_cross_node_uids_and_rejects_mismatch;
 *          3. case_primary_legacy_numeric_path_preserved;
 *          4. case_follower_primary_offline_fails_closed_then_retries_clean;
 *          5. case_follower_mcp_batch_create_forwards_6159_and_submit_accept_succeed
 *             (real dual-DB drift: Follower 6/127/128 <-> Primary 43430/88404/88405).
 ******************************************************************************
 */

#include <dm.h>
#include "../../common/bf_test_rpc_sync.h"
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/link.h>
#include <dm/link_http.h>
#include <dm/mem.h>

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
    const char *_sa = (a);                                                                         \
    const char *_sb = (b);                                                                         \
    if ((NULL == _sa) || (NULL == _sb) || (0 != strcmp(_sa, _sb)))                                 \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: '%s' != '%s'\n", __FILE__, __LINE__,                          \
              (NULL != _sa) ? _sa : "(null)", (NULL != _sb) ? _sb : "(null)");                     \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

/* ======================== Test State & Dual-DB Wire ======================== */

typedef struct bf842_pending_rpc
{
  bool_t bPending;
  uint32 u32ReqID;
  uint32 u32LinkID;
  char acPeerID[64];
  char acBody[16384];
} bf842_pending_rpc_st;

typedef struct bf842_env
{
  int iPending;
  int iRc;
  uint64 u64FakeMonoMs;
  int64 i64ActiveProjID;
  int64 i64ActiveMgrBotID;
  char acPrimaryDb[512];
  char acFollowerDb[512];
  char acProj1UID[64];
  char acProj2UID[64];
  char acMgrBotUID[64];
  char acWrkBotUID[64];
  char acOtherBotUID[64];
  bf_task_batch_create_res_st stBatchRes;
  char acDeltaCap[65536];
  uint32 u32DeltaCnt;
  uint32 u32FwdCalls;
  uint32 u32LastFwdLink;
  char acLastFwdBody[16384];
  bf842_pending_rpc_st stPendRpc;
} bf842_env_st;

static bf842_env_st g_stE;

static uint32 be_get_u32(dm_in const uint8 au8[4])
{
  return ((uint32)au8[0] << 24u) | ((uint32)au8[1] << 16u) | ((uint32)au8[2] << 8u) |
         (uint32)au8[3];
}

static void be_put_u32(dm_out uint8 au8[4], dm_in uint32 u32V)
{
  au8[0] = (uint8)((u32V >> 24u) & 0xFFu);
  au8[1] = (uint8)((u32V >> 16u) & 0xFFu);
  au8[2] = (uint8)((u32V >> 8u) & 0xFFu);
  au8[3] = (uint8)(u32V & 0xFFu);
}

static void wait_pending(dm_in const int *piPend)
{
  while (*piPend > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void drain_loop(void)
{
  int iI = 0;
  for (iI = 0; iI < 12; iI++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

/* ======================== DB Helper Jobs ======================== */

typedef struct sql_exec_job
{
  const char *pcSql;
  int iRc;
  int iPend;
} sql_exec_job_st;

static int db_exec_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_exec_job_st *pstJ = (sql_exec_job_st *)pvU;
  return dm_db_exec(pstDb, pstJ->pcSql);
}

static void db_exec_done(dm_in int iRc, dm_io void *pvU)
{
  sql_exec_job_st *pstJ = (sql_exec_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPend--;
}

static int run_sql(dm_in const char *pcSql)
{
  sql_exec_job_st stJ = {pcSql, DM_OK, 1};
  int iRc = dm_db_submit(db_exec_fn, db_exec_done, &stJ);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  wait_pending(&stJ.iPend);
  return stJ.iRc;
}

typedef struct sql_query_job
{
  const char *pcSql;
  const char *pcArg;
  int64 i64Out;
  char acOut[256];
  int iRc;
  int iPend;
} sql_query_job_st;

static int db_query_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_query_job_st *pstQ = (sql_query_job_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstQ->pcSql, &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (NULL != pstQ->pcArg)
  {
    (void)dm_db_bind_text(pstS, 1, pstQ->pcArg, -1);
  }
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcT = dm_db_col_text(pstS, 0);
    pstQ->i64Out = dm_db_col_int64(pstS, 0);
    if (NULL != pcT)
    {
      bf_str_copy(pstQ->acOut, sizeof(pstQ->acOut), pcT);
    }
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static void db_query_done(dm_in int iRc, dm_io void *pvU)
{
  sql_query_job_st *pstQ = (sql_query_job_st *)pvU;
  pstQ->iRc = iRc;
  pstQ->iPend--;
}

static int64 query_i64(dm_in const char *pcSql, dm_in const char *pcArg)
{
  sql_query_job_st stQ;
  memset(&stQ, 0, sizeof(stQ));
  stQ.pcSql = pcSql;
  stQ.pcArg = pcArg;
  stQ.iPend = 1;
  (void)dm_db_submit(db_query_fn, db_query_done, &stQ);
  wait_pending(&stQ.iPend);
  return stQ.i64Out;
}

static void query_str(dm_in const char *pcSql, dm_in const char *pcArg, dm_out char *pcOut,
                      dm_in size_t uCap)
{
  sql_query_job_st stQ;
  memset(&stQ, 0, sizeof(stQ));
  stQ.pcSql = pcSql;
  stQ.pcArg = pcArg;
  stQ.iPend = 1;
  (void)dm_db_submit(db_query_fn, db_query_done, &stQ);
  wait_pending(&stQ.iPend);
  bf_str_copy(pcOut, uCap, stQ.acOut);
}

typedef struct sync_apply_job
{
  const char *pcDelta;
  int iRc;
  int iPend;
} sync_apply_job_st;

static int db_apply_delta_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sync_apply_job_st *pstA = (sync_apply_job_st *)pvU;
  return sync_apply_delta_frame(pstDb, "dev_primary", pstA->pcDelta, strlen(pstA->pcDelta));
}

static void db_apply_delta_done(dm_in int iRc, dm_io void *pvU)
{
  sync_apply_job_st *pstA = (sync_apply_job_st *)pvU;
  pstA->iRc = iRc;
  pstA->iPend--;
}

static int apply_delta_sync(dm_in const char *pcDelta)
{
  sync_apply_job_st stA = {pcDelta, DM_OK, 1};
  int iRc = dm_db_submit(db_apply_delta_fn, db_apply_delta_done, &stA);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  wait_pending(&stA.iPend);
  return stA.iRc;
}

static void on_sync_flush_done(dm_in int iRc, dm_io void *pvU)
{
  int *piPend = (int *)pvU;
  g_stE.iRc = iRc;
  (*piPend)--;
}

static void on_batch_created(dm_in int iRc, dm_in const bf_task_batch_create_res_st *pstRes,
                             dm_io void *pvU)
{
  bf842_env_st *pstE = (bf842_env_st *)pvU;
  pstE->iRc = iRc;
  if (NULL != pstRes)
  {
    pstE->stBatchRes = *pstRes;
  }
  pstE->iPending--;
}

typedef struct bf842_raw_rpc_cap
{
  bool_t bDone;
  int iRc;
  char acJson[8192];
} bf842_raw_rpc_cap_st;

static void on_raw_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                            dm_io void *pvU)
{
  bf842_raw_rpc_cap_st *pstC = (bf842_raw_rpc_cap_st *)pvU;
  size_t uCopy = (uLen < sizeof(pstC->acJson)) ? uLen : (sizeof(pstC->acJson) - 1u);
  pstC->iRc = iRc;
  if ((NULL != pcJson) && (uCopy > 0u))
  {
    memcpy(pstC->acJson, pcJson, uCopy);
  }
  pstC->acJson[uCopy] = '\0';
  pstC->bDone = DM_TRUE;
}

static void exec_pending_rpc_on_primary_db(void);

static int raw_rpc_call_follower(dm_in uint32 u32LinkID, dm_in const char *pcReq,
                                 dm_out bf842_raw_rpc_cap_st *pstCap)
{
  int iRc = DM_OK;
  memset(pstCap, 0, sizeof(*pstCap));
  iRc = bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, u32LinkID, pcReq, strlen(pcReq),
                                        on_raw_rpc_done, pstCap);
  while (DM_FALSE == pstCap->bDone)
  {
    int iAlive = dm_run(dm_default_loop(), DM_RUN_ONCE);
    if (DM_TRUE == g_stE.stPendRpc.bPending)
    {
      exec_pending_rpc_on_primary_db();
      continue;
    }
    if ((0 == iAlive) && (DM_FALSE == pstCap->bDone))
    {
      break;
    }
  }
  drain_loop();
  return (DM_TRUE == pstCap->bDone) ? pstCap->iRc : ((DM_OK != iRc) ? iRc : DM_TIMEOUT);
}

static bool_t hook_is_manager(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvU)
{
  bf842_env_st *pstE = (bf842_env_st *)pvU;
  return (((i64ProjID == pstE->i64ActiveProjID) || (i64ProjID <= 0)) &&
          (i64BotID == pstE->i64ActiveMgrBotID))
             ? DM_TRUE
             : DM_FALSE;
}

static uint64 hook_mono_ms(dm_io void *pvU)
{
  bf842_env_st *pstE = (bf842_env_st *)pvU;
  return pstE->u64FakeMonoMs;
}

/* ======================== Peer Wire + Top-Level Real Primary Exec ======================== */

static int peer_wire_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                        dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvU)
{
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32PayLen = 0u;
  (void)pvU;

  if (u32Len < DM_FRAME_HEAD)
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
  if ((DM_FRAME_HEAD + u32PayLen) > u32Len)
  {
    return DM_OK;
  }
  if ((BF_CHAN_ID_SYNC == u8ChanID) && (BF_SYNC_OP_DELTA == stHead.u.stNotify.u16TopicID))
  {
    size_t uCopy =
        (u32PayLen < sizeof(g_stE.acDeltaCap)) ? u32PayLen : (sizeof(g_stE.acDeltaCap) - 1u);
    memcpy(g_stE.acDeltaCap, pu8Pay, uCopy);
    g_stE.acDeltaCap[uCopy] = '\0';
    g_stE.u32DeltaCnt++;
    return DM_OK;
  }
  if ((BF_CHAN_ID_RPC == u8ChanID) && (BF_SYNC_RPC_OP_REQ == stHead.u.stNotify.u16TopicID) &&
      (u32PayLen >= 10u))
  {
    uint32 u32ReqID = be_get_u32(pu8Pay);
    uint32 u32LinkID = be_get_u32(pu8Pay + 4u);
    size_t uOff = 10u + (size_t)pu8Pay[8u] + (size_t)pu8Pay[9u];
    size_t uBodyLen = (uOff <= u32PayLen) ? (u32PayLen - uOff) : 0u;
    if (uBodyLen >= sizeof(g_stE.stPendRpc.acBody))
    {
      uBodyLen = sizeof(g_stE.stPendRpc.acBody) - 1u;
    }
    g_stE.stPendRpc.bPending = DM_TRUE;
    g_stE.stPendRpc.u32ReqID = u32ReqID;
    g_stE.stPendRpc.u32LinkID = u32LinkID;
    bf_str_copy(g_stE.stPendRpc.acPeerID, sizeof(g_stE.stPendRpc.acPeerID), pcPeerID);
    memcpy(g_stE.stPendRpc.acBody, pu8Pay + uOff, uBodyLen);
    g_stE.stPendRpc.acBody[uBodyLen] = '\0';
    g_stE.u32FwdCalls++;
    g_stE.u32LastFwdLink = u32LinkID;
    bf_str_copy(g_stE.acLastFwdBody, sizeof(g_stE.acLastFwdBody), g_stE.stPendRpc.acBody);
    dm_stop(dm_default_loop());
  }
  return DM_OK;
}

static void exec_pending_rpc_on_primary_db(void)
{
  bf842_pending_rpc_st stReq = g_stE.stPendRpc;
  bf_api_rpc_resp_st stResp;
  uint8 *pu8RespPay = NULL;
  const char *pcJson = NULL;
  size_t uSrcL = 0u, uDstL = 0u, uJsonL = 0u, uTotal = 0u;
  int iRc = DM_OK;

  g_stE.stPendRpc.bPending = DM_FALSE;
  memset(&stResp, 0, sizeof(stResp));

  /* Switch top-level DB handle from follower.db -> primary.db */
  dm_db_close();
  drain_loop();
  if (DM_OK != dm_db_open(g_stE.acPrimaryDb))
  {
    return;
  }
  g_stCluster.stStatus.eRole = BF_CROLE_PRIMARY;
  bf_svc_sync_set_epoch(12u, DM_TRUE);

  /* Execute REAL Primary RPC handler (6159 / 6147 / 6148) against primary.db */
  iRc = bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, stReq.u32LinkID, stReq.acBody,
                                  strlen(stReq.acBody), &stResp);

  /* If batch create succeeded, flush REAL M3 delta from primary.db */
  if ((BF_RPC_TASK_BATCH_CREATE == stReq.u32LinkID) && (DM_OK == iRc) && (DM_OK == stResp.iCode))
  {
    int iFP = 1;
    g_stE.acDeltaCap[0] = '\0';
    g_stE.u32DeltaCnt = 0u;
    if (DM_OK == sync_flush_async("dev_follower", on_sync_flush_done, &iFP))
    {
      wait_pending(&iFP);
    }
  }

  /* Switch back to follower.db & Follower role */
  g_stCluster.stStatus.eRole = BF_CROLE_FOLLOWER_SYNCED;
  bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
              sizeof(g_stCluster.stStatus.acPrimaryDeviceID), "dev_primary");
  bf_svc_sync_set_epoch(12u, DM_FALSE);
  bf_svc_sync_set_primary("dev_primary");
  dm_db_close();
  drain_loop();
  (void)dm_db_open(g_stE.acFollowerDb);

  /* Deliver REAL Primary Channel-2 response back to Follower */
  pcJson = (NULL != stResp.pcJson) ? stResp.pcJson : "{}";
  uSrcL = strlen(stReq.acPeerID);
  uDstL = strlen(g_stSync.acLocalDevID);
  uJsonL = strlen(pcJson);
  uTotal = 10u + uSrcL + uDstL + uJsonL;
  pu8RespPay = (uint8 *)dm_malloc_tag(uTotal, BF_MEM_TAG_HTTP);
  if (NULL != pu8RespPay)
  {
    be_put_u32(pu8RespPay, stReq.u32ReqID);
    be_put_u32(pu8RespPay + 4u, (uint32)((DM_OK != iRc) ? iRc : stResp.iCode));
    pu8RespPay[8u] = (uint8)uSrcL;
    pu8RespPay[9u] = (uint8)uDstL;
    memcpy(pu8RespPay + 10u, stReq.acPeerID, uSrcL);
    memcpy(pu8RespPay + 10u + uSrcL, g_stSync.acLocalDevID, uDstL);
    memcpy(pu8RespPay + 10u + uSrcL + uDstL, pcJson, uJsonL);
    sync__rpc_on_frame(stReq.acPeerID, BF_SYNC_RPC_OP_RESP, 0u, pu8RespPay, (uint32)uTotal);
    dm_free_tag(pu8RespPay);
  }
  bf_api_local_rpc_resp_free(&stResp);
}

/* ======================== Loopback HTTP Client ======================== */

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

static void cli_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                        dm_in const dm_buf_st *pstBuf)
{
  http_cli_ctx_st *pstC = container_of((dm_tcp_st *)pstS, http_cli_ctx_st, stTcp);
  if (nRead > 0)
  {
    size_t uAvail = (sizeof(pstC->acResp) - 1u) - pstC->uRespLen;
    size_t uCopy = ((size_t)nRead < uAvail) ? (size_t)nRead : uAvail;
    char *pcHdrEnd = NULL;
    if (uCopy > 0u)
    {
      memcpy(pstC->acResp + pstC->uRespLen, pstBuf->base, uCopy);
      pstC->uRespLen += uCopy;
      pstC->acResp[pstC->uRespLen] = '\0';
    }
    pcHdrEnd = strstr(pstC->acResp, "\r\n\r\n");
    if (NULL != pcHdrEnd)
    {
      const char *pcCL = strstr(pstC->acResp, "Content-Length:");
      long lCL = -1;
      size_t uHdr = (size_t)((pcHdrEnd + 4) - pstC->acResp);
      (void)sscanf(pstC->acResp, "HTTP/1.%*d %d", &pstC->iHttpStatus);
      if (NULL == pcCL)
      {
        pcCL = strstr(pstC->acResp, "content-length:");
      }
      if ((NULL != pcCL) && (pcCL < pcHdrEnd))
      {
        lCL = strtol(pcCL + 15, NULL, 10);
      }
      if ((lCL >= 0) && ((pstC->uRespLen - uHdr) >= (size_t)lCL))
      {
        size_t uBC =
            ((size_t)lCL < (sizeof(pstC->acBody) - 1u)) ? (size_t)lCL : (sizeof(pstC->acBody) - 1u);
        memcpy(pstC->acBody, pstC->acResp + uHdr, uBC);
        pstC->acBody[uBC] = '\0';
        pstC->uBodyLen = uBC;
        cli_finish(pstC);
      }
    }
  }
  else if (nRead < 0)
  {
    cli_finish(pstC);
  }
  dm_free_tag(pstBuf->base);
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

static int http_do_post(dm_in uint16 u16Port, dm_in const char *pcBearer, dm_in const char *pcBody,
                        dm_out int *piStatusOut, dm_out char *pcBodyOut, dm_in size_t uBodyCap)
{
  http_cli_ctx_st stC;
  struct sockaddr_in stAddr;
  size_t uBL = strlen(pcBody);
  char *pcRaw = (char *)dm_malloc_tag(uBL + 512u, BF_MEM_TAG_HTTP);
  int iN = 0;

  if (NULL == pcRaw)
  {
    return DM_ALLOC;
  }
  memset(&stC, 0, sizeof(stC));
  iN = snprintf(pcRaw, uBL + 512u,
                "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nAuthorization: Bearer %s\r\n"
                "Content-Type: application/json\r\nContent-Length: %zu\r\n"
                "Connection: close\r\n\r\n%s",
                (unsigned)u16Port, pcBearer, uBL, pcBody);
  stC.pcReq = pcRaw;
  stC.uReqLen = (iN > 0) ? (size_t)iN : 0u;
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  (void)dm_tcp_init(dm_default_loop(), &stC.stTcp);
  (void)dm_timer_init(dm_default_loop(), &stC.stTimer);
  (void)dm_timer_start(&stC.stTimer, cli_on_timeout, 8000u, 0u);
  (void)dm_tcp_connect(&stC.stConn, &stC.stTcp, (const struct sockaddr *)&stAddr, cli_on_connect);
  while (DM_FALSE == stC.bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    if (DM_TRUE == g_stE.stPendRpc.bPending)
    {
      exec_pending_rpc_on_primary_db();
    }
  }
  drain_loop();
  dm_free_tag(pcRaw);
  if (DM_OK != stC.iErr)
  {
    return stC.iErr;
  }
  *piStatusOut = stC.iHttpStatus;
  if ((NULL != pcBodyOut) && (uBodyCap > 0u))
  {
    bf_str_copy(pcBodyOut, uBodyCap, stC.acBody);
  }
  return DM_OK;
}

static int parse_rpc_err_code(dm_in const char *pcJson)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 0u, &iErr);
  int iCode = 0;
  if (NULL != pstDoc)
  {
    iCode = (int)dm_json_int(dm_json_doc_root(pstDoc), "/error/code", 0);
    dm_json_doc_free(pstDoc);
  }
  return iCode;
}

static bool_t extract_mcp_tool_text(dm_in const char *pcHttpBody, dm_out char *pcOut,
                                    dm_in size_t uCap)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcHttpBody, strlen(pcHttpBody), 0u, &iErr);
  const char *pcTxt = NULL;
  if (NULL == pstDoc)
  {
    return DM_FALSE;
  }
  pcTxt = dm_json_str(dm_json_doc_root(pstDoc), "/result/content/0/text", NULL);
  if (NULL != pcTxt)
  {
    bf_str_copy(pcOut, uCap, pcTxt);
  }
  dm_json_doc_free(pstDoc);
  return (NULL != pcTxt) ? DM_TRUE : DM_FALSE;
}

static void make_temp_dir(dm_out char *pcOut, dm_in size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8R[4];
  memset(acTmp, 0, sizeof(acTmp));
  (void)dm_os_tmpdir(acTmp, &uLen);
  memset(au8R, 0, sizeof(au8R));
  (void)dm_crypto_random(au8R, sizeof(au8R));
  (void)snprintf(pcOut, uCap, "%s/bf842_%u_%02x%02x%02x%02x", acTmp, (unsigned)dm_os_getpid(),
                 (unsigned)au8R[0], (unsigned)au8R[1], (unsigned)au8R[2], (unsigned)au8R[3]);
  (void)dm_fs_mkdir_p(pcOut, 0700);
}

static int seed_node_entities(dm_in int64 i64Proj1ID, dm_in int64 i64Proj2ID,
                              dm_in int64 i64MgrBotID, dm_in int64 i64WrkBotID,
                              dm_in int64 i64OtherBotID)
{
  char acSql[1536];
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id, proj_uid, name, manager_bot_id, created_ms, updated_ms) VALUES "
      "(%lld, '%s', 'BF842-Main', %lld, 1000, 1000),"
      "(%lld, '%s', 'BF842-Other', 0, 1000, 1000);"
      "INSERT INTO chat_bot(id, bot_uid, proj_id, name, created_ms, updated_ms) VALUES "
      "(%lld, '%s', %lld, 'MgrBot', 1000, 1000),"
      "(%lld, '%s', %lld, 'WrkBot', 1000, 1000),"
      "(%lld, '%s', %lld, 'OtherBot', 1000, 1000);",
      (long long)i64Proj1ID, g_stE.acProj1UID, (long long)i64MgrBotID, (long long)i64Proj2ID,
      g_stE.acProj2UID, (long long)i64MgrBotID, g_stE.acMgrBotUID, (long long)i64Proj1ID,
      (long long)i64WrkBotID, g_stE.acWrkBotUID, (long long)i64Proj1ID, (long long)i64OtherBotID,
      g_stE.acOtherBotUID, (long long)i64Proj2ID);
  return run_sql(acSql);
}

int main(void)
{
  char acDir[320], acWs1[384], acWs2[384];
  char acTokMgr[80], acTokWrk[80];
  char acReq[4096], acResp[60000], acToolJson[8192];
  char acSyncedBatchUID[BF_TASK_UID_CAP];
  char aacSyncedTaskUIDs[4][BF_TASK_UID_CAP];
  int iStatus = 0;
  uint16 u16Port = 0u;
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_mcp_opt_st stMcpOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_svc_sync_opt_st stSyncOpt;
  bf_svc_sync_transport_hooks_st stTrHooks;
  size_t uLeak = 0u;
  uint32 u32I = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  memset(&g_stE, 0, sizeof(g_stE));
  g_stE.u64FakeMonoMs = 10000ull;
  bf_str_copy(g_stE.acProj1UID, sizeof(g_stE.acProj1UID), "prj_bf842_shared_01");
  bf_str_copy(g_stE.acProj2UID, sizeof(g_stE.acProj2UID), "prj_bf842_other_02");
  bf_str_copy(g_stE.acMgrBotUID, sizeof(g_stE.acMgrBotUID), "bot_bf842_mgr_01");
  bf_str_copy(g_stE.acWrkBotUID, sizeof(g_stE.acWrkBotUID), "bot_bf842_wrk_01");
  bf_str_copy(g_stE.acOtherBotUID, sizeof(g_stE.acOtherBotUID), "bot_bf842_oth_02");

  make_temp_dir(acDir, sizeof(acDir));
  (void)snprintf(g_stE.acPrimaryDb, sizeof(g_stE.acPrimaryDb), "%s/primary.db", acDir);
  (void)snprintf(g_stE.acFollowerDb, sizeof(g_stE.acFollowerDb), "%s/follower.db", acDir);
  (void)snprintf(acWs1, sizeof(acWs1), "%s/ws1", acDir);
  (void)snprintf(acWs2, sizeof(acWs2), "%s/ws2", acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acWs1, 0700), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acWs2, 0700), DM_OK);

  ASSERT_EQ(dm_link_init(), DM_OK);
  ASSERT_EQ(dm_db_open(g_stE.acPrimaryDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  memset(&stTrHooks, 0, sizeof(stTrHooks));
  stSyncOpt.pcLocalDeviceID = "dev_primary";
  ASSERT_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);
  ASSERT_EQ(bf_biz_workspace_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_task_init(NULL), DM_OK);

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_primary";
  stClOpt.pcLocalName = "primary-host";
  stClOpt.pcLocalOs = "windows";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stClOpt.pcLocalHarnessesJson = "[]";
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  ASSERT_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  ASSERT_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);

  ASSERT_EQ(bf_svc_sync_transport_start(0u, &stTrHooks), DM_OK);
  bf_svc_sync_set_epoch(1u, DM_TRUE);
  ASSERT_EQ(sync_peer_register("dev_follower", NULL, DM_TRUE, peer_wire_tx, &g_stE), DM_OK);
  sync_peer_set_authed("dev_follower", DM_TRUE);

  /* Seed Primary DB with high drifted IDs: proj=43430, mgr=88404, wrk=88405 */
  ASSERT_EQ(seed_node_entities(43430, 43431, 88404, 88405, 88410), DM_OK);
  g_stE.i64ActiveProjID = 43430;
  g_stE.i64ActiveMgrBotID = 88404;

  {
    int iTry = 0;
    int iStartRc = DM_FAILD;
    for (iTry = 0; iTry < 16; iTry++)
    {
      u16Port = (uint16)(25000u + (uint16)((dm_hrtime() + (uint64)iTry * 29ull) % 13000ull));
      memset(&stMcpOpt, 0, sizeof(stMcpOpt));
      stMcpOpt.u16Port = u16Port;
      stMcpOpt.u32RateLimitPerSec = 1000u;
      stMcpOpt.pfIsManagerBot = hook_is_manager;
      stMcpOpt.pfNowMonoMs = hook_mono_ms;
      stMcpOpt.pvUser = &g_stE;
      iStartRc = bf_api_mcp_start(&stMcpOpt);
      if (DM_OK == iStartRc)
      {
        break;
      }
    }
    ASSERT_EQ(iStartRc, DM_OK);
  }

  /* ==================== CASE 1: 1+4 Sync Notification ==================== */
  {
    bf_task_batch_sub_req_st astSubs[4];
    bf_task_batch_create_req_st stReq;
    int iFlushPend = 1;

    memset(astSubs, 0, sizeof(astSubs));
    memset(&stReq, 0, sizeof(stReq));
    astSubs[0].pcTitle = "Child-1";
    astSubs[0].i64AssigneeBotID = 88405;
    astSubs[1].pcTitle = "Child-2";
    astSubs[1].i64AssigneeBotID = 88405;
    astSubs[2].pcTitle = "Child-3";
    astSubs[2].i64AssigneeBotID = 88405;
    astSubs[3].pcTitle = "Child-4";
    astSubs[3].i64AssigneeBotID = 88405;
    stReq.i64ProjID = 43430;
    stReq.pcTitle = "Case1-SyncBatch";
    stReq.pcMode = "ALL";
    stReq.i64WakeupBotID = 88404;
    stReq.i64CreatorBotID = 88404;
    stReq.pstTasks = astSubs;
    stReq.u32TaskCount = 4u;

    g_stE.iPending = 1;
    ASSERT_EQ(bf_task_batch_create(&stReq, on_batch_created, &g_stE), DM_OK);
    wait_pending(&g_stE.iPending);
    ASSERT_EQ(g_stE.iRc, DM_OK);
    ASSERT_EQ(g_stE.stBatchRes.u32TaskCount, 4u);
    ASSERT_TRUE(sync_dirty_count() >= 5u);

    g_stE.acDeltaCap[0] = '\0';
    g_stE.u32DeltaCnt = 0u;
    ASSERT_EQ(sync_flush_async("dev_follower", on_sync_flush_done, &iFlushPend), DM_OK);
    wait_pending(&iFlushPend);
    ASSERT_TRUE(g_stE.u32DeltaCnt >= 1u);
    ASSERT_TRUE(NULL != strstr(g_stE.acDeltaCap, g_stE.stBatchRes.acBatchUID));
    for (u32I = 0u; u32I < 4u; u32I++)
    {
      ASSERT_TRUE('\0' != g_stE.stBatchRes.aacTaskUIDs[u32I][0]);
      ASSERT_TRUE(NULL != strstr(g_stE.acDeltaCap, g_stE.stBatchRes.aacTaskUIDs[u32I]));
    }
  }

  /* ==================== CASE 2: Cross-Node UID Resolution & Refusal ==================== */
  {
    bf_api_rpc_resp_st stResp;
    int64 i64Before = query_i64("SELECT COUNT(*) FROM task_batch;", NULL);
    int64 i64After = 0;

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"proj_uid\":\"%s\",\"title\":\"Case2-UidBatch\",\"mode\":\"ALL\","
                   "\"wakeup_bot_uid\":\"%s\",\"creator_bot_uid\":\"%s\","
                   "\"tasks\":[{\"title\":\"UidSub1\",\"assignee_bot_uid\":\"%s\"},"
                   "{\"title\":\"UidSub2\",\"assignee_bot_uid\":\"%s\"}]}",
                   g_stE.acProj1UID, g_stE.acMgrBotUID, g_stE.acMgrBotUID, g_stE.acWrkBotUID,
                   g_stE.acWrkBotUID);
    memset(&stResp, 0, sizeof(stResp));
    ASSERT_EQ(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_TASK_BATCH_CREATE, acReq,
                                        strlen(acReq), &stResp),
              DM_OK);
    ASSERT_EQ(stResp.iCode, DM_OK);
    ASSERT_TRUE(NULL != strstr(stResp.pcJson, "\"task_uids\":[\"tsk_"));
    bf_api_local_rpc_resp_free(&stResp);

    i64After = query_i64("SELECT COUNT(*) FROM task_batch;", NULL);
    ASSERT_EQ(i64After, i64Before + 1);
    ASSERT_EQ(query_i64("SELECT proj_id FROM task_batch WHERE title='Case2-UidBatch';", NULL),
              43430);
    ASSERT_EQ(query_i64("SELECT assignee_bot_id FROM task_item WHERE title='UidSub1';", NULL),
              88405);

    /* Unknown proj_uid -> DM_NOT_FOUND */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"proj_uid\":\"prj_missing\",\"title\":\"Bad1\",\"wakeup_bot_uid\":\"%s\","
                   "\"tasks\":[{\"title\":\"T\",\"assignee_bot_uid\":\"%s\"}]}",
                   g_stE.acMgrBotUID, g_stE.acWrkBotUID);
    memset(&stResp, 0, sizeof(stResp));
    ASSERT_EQ(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_TASK_BATCH_CREATE, acReq,
                                        strlen(acReq), &stResp),
              DM_NOT_FOUND);
    bf_api_local_rpc_resp_free(&stResp);

    /* Unknown assignee_bot_uid -> DM_NOT_FOUND */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"proj_uid\":\"%s\",\"title\":\"Bad2\",\"wakeup_bot_uid\":\"%s\","
                   "\"tasks\":[{\"title\":\"T\",\"assignee_bot_uid\":\"bot_missing\"}]}",
                   g_stE.acProj1UID, g_stE.acMgrBotUID);
    memset(&stResp, 0, sizeof(stResp));
    ASSERT_EQ(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_TASK_BATCH_CREATE, acReq,
                                        strlen(acReq), &stResp),
              DM_NOT_FOUND);
    bf_api_local_rpc_resp_free(&stResp);

    /* Cross-project assignee_bot_uid -> DM_PERM */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"proj_uid\":\"%s\",\"title\":\"Bad3\",\"wakeup_bot_uid\":\"%s\","
                   "\"tasks\":[{\"title\":\"T\",\"assignee_bot_uid\":\"%s\"}]}",
                   g_stE.acProj1UID, g_stE.acMgrBotUID, g_stE.acOtherBotUID);
    memset(&stResp, 0, sizeof(stResp));
    ASSERT_EQ(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_TASK_BATCH_CREATE, acReq,
                                        strlen(acReq), &stResp),
              DM_PERM);
    bf_api_local_rpc_resp_free(&stResp);
    ASSERT_EQ(query_i64("SELECT COUNT(*) FROM task_batch;", NULL), i64After);
  }

  /* ==================== CASE 5: Legacy Numeric Primary/Standalone Path ==================== */
  {
    bf_api_rpc_resp_st stResp;
    const char *pcNumRpc =
        "{\"proj_id\":43430,\"title\":\"Case5-NumRpc\",\"mode\":\"ALL\",\"wakeup_bot_id\":88404,"
        "\"tasks\":[{\"title\":\"NumSub1\",\"bot_id\":88405}]}";

    memset(&stResp, 0, sizeof(stResp));
    ASSERT_EQ(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_TASK_BATCH_CREATE, pcNumRpc,
                                        strlen(pcNumRpc), &stResp),
              DM_OK);
    ASSERT_EQ(stResp.iCode, DM_OK);
    ASSERT_TRUE(NULL != strstr(stResp.pcJson, "\"task_ids\":["));
    ASSERT_TRUE(NULL != strstr(stResp.pcJson, "\"task_uids\":[\"tsk_"));
    bf_api_local_rpc_resp_free(&stResp);

    ASSERT_EQ(gate_token_issue(43430, 88404, acTokMgr, sizeof(acTokMgr)), DM_OK);
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":5001,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_task_batch_create\","
                   "\"arguments\":{\"title\":\"Case5-LocalMcp\",\"tasks\":["
                   "{\"title\":\"LocalMcpSub\",\"assignee_bot_id\":88405}]}}}");
    ASSERT_EQ(http_do_post(u16Port, acTokMgr, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "task_uids"));
  }

  /* ==================== Switch to Follower DB (proj=6, mgr=127, wrk=128) ==================== */
  bf_svc_sync_transport_stop();
  bf_svc_sync_fini();
  bf_biz_task_fini();
  task__uid_cache_reset();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  dm_db_close();
  drain_loop();

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(g_stE.acFollowerDb), DM_OK);
  stSyncOpt.pcLocalDeviceID = "dev_follower";
  ASSERT_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);
  ASSERT_EQ(bf_biz_workspace_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_task_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);
  ASSERT_EQ(bf_svc_sync_transport_start(0u, &stTrHooks), DM_OK);
  ASSERT_EQ(sync_peer_register("dev_follower", NULL, DM_TRUE, peer_wire_tx, &g_stE), DM_OK);
  sync_peer_set_authed("dev_follower", DM_TRUE);

  ASSERT_EQ(seed_node_entities(6, 7, 127, 128, 129), DM_OK);
  ASSERT_EQ(query_i64("SELECT id FROM chat_proj WHERE proj_uid=?1;", g_stE.acProj1UID), 6);
  ASSERT_EQ(query_i64("SELECT id FROM chat_bot WHERE bot_uid=?1;", g_stE.acMgrBotUID), 127);
  ASSERT_EQ(query_i64("SELECT id FROM chat_bot WHERE bot_uid=?1;", g_stE.acWrkBotUID), 128);
  g_stE.i64ActiveProjID = 6;
  g_stE.i64ActiveMgrBotID = 127;

  bf_str_copy(g_stCluster.stStatus.acLocalDeviceID, sizeof(g_stCluster.stStatus.acLocalDeviceID),
              "dev_follower");
  bf_str_copy(g_stSync.acLocalDevID, sizeof(g_stSync.acLocalDevID), "dev_follower");
  ASSERT_EQ(bf_cluster_sync_remote_epoch(12u, "dev_primary"), DM_OK);
  ASSERT_EQ(gate_token_issue(6, 127, acTokMgr, sizeof(acTokMgr)), DM_OK);
  ASSERT_EQ(gate_token_issue(6, 128, acTokWrk, sizeof(acTokWrk)), DM_OK);

  /* ==================== CASE 4: Offline Fail-Closed (0 Orphan Rows) ==================== */
  g_stE.u64FakeMonoMs += 2000ull;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":4001,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_batch_create\","
                 "\"arguments\":{\"title\":\"Case4-Offline\",\"tasks\":["
                 "{\"title\":\"Off1\",\"assignee_bot_id\":128},"
                 "{\"title\":\"Off2\",\"assignee_bot_id\":128},"
                 "{\"title\":\"Off3\",\"assignee_bot_id\":128},"
                 "{\"title\":\"Off4\",\"assignee_bot_id\":128}]}}}");
  ASSERT_EQ(http_do_post(u16Port, acTokMgr, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(parse_rpc_err_code(acResp), BF_CLUSTER_E_DEVICE_OFFLINE);
  ASSERT_EQ(query_i64("SELECT COUNT(*) FROM task_batch;", NULL), 0);
  ASSERT_EQ(query_i64("SELECT COUNT(*) FROM task_item;", NULL), 0);

  /* ==================== CASE 6a: Follower Raw /rpc 6159 Primary Offline -> -209007
   * ==================== */
  {
    bf842_raw_rpc_cap_st stRawCap;
    const char *pcRaw6159 = "{\"proj_id\":6,\"title\":\"Case6-RawOffline\",\"mode\":\"ALL\","
                            "\"wakeup_bot_id\":127,\"creator_bot_id\":127,"
                            "\"tasks\":[{\"title\":\"RawOff1\",\"assignee_bot_id\":128},"
                            "{\"title\":\"RawOff2\",\"bot_id\":128}]}";
    g_stCluster.stStatus.eRole = BF_CROLE_FOLLOWER_SYNCED;
    g_stE.u32FwdCalls = 0u;
    ASSERT_EQ(raw_rpc_call_follower(BF_RPC_TASK_BATCH_CREATE, pcRaw6159, &stRawCap),
              BF_CLUSTER_E_DEVICE_OFFLINE);
    ASSERT_EQ(g_stE.u32FwdCalls, 0u);
    ASSERT_EQ(query_i64("SELECT COUNT(*) FROM task_batch;", NULL), 0);
    ASSERT_EQ(query_i64("SELECT COUNT(*) FROM task_item;", NULL), 0);
  }

  /* ==================== CASE 3 & 4b: Reconnect + 6159 Fwd + 1+4 Sync + Submit/Accept
   * ==================== */
  ASSERT_EQ(sync_peer_register("dev_primary", NULL, DM_TRUE, peer_wire_tx, &g_stE), DM_OK);
  sync_peer_set_authed("dev_primary", DM_TRUE);

  /* ==================== CASE 6b: Follower Raw /rpc 6159 Primary Online -> Forward 6159
   * ==================== */
  {
    bf842_raw_rpc_cap_st stRawCap;
    const char *pcRaw6159 =
        "{\"proj_id\":6,\"title\":\"Case6-RawOnline\",\"mode\":\"ALL\","
        "\"wakeup_bot_id\":127,\"creator_bot_id\":127,"
        "\"tasks\":[{\"title\":\"RawOn1\",\"assignee_bot_id\":128,\"stage\":\"S4\","
        "\"desc\":\"raw fwd desc\",\"accept_criteria\":\"raw ok\"},"
        "{\"title\":\"RawOn2\",\"bot_id\":128}]}";
    g_stCluster.stStatus.eRole = BF_CROLE_FOLLOWER_SYNCED;
    g_stE.u32FwdCalls = 0u;
    g_stE.u32LastFwdLink = 0u;
    g_stE.acLastFwdBody[0] = '\0';
    ASSERT_EQ(raw_rpc_call_follower(BF_RPC_TASK_BATCH_CREATE, pcRaw6159, &stRawCap), DM_OK);
    ASSERT_EQ(g_stE.u32FwdCalls, 1u);
    ASSERT_EQ(g_stE.u32LastFwdLink, BF_RPC_TASK_BATCH_CREATE);
    ASSERT_TRUE(NULL != strstr(g_stE.acLastFwdBody, g_stE.acProj1UID));
    ASSERT_TRUE(NULL != strstr(g_stE.acLastFwdBody, g_stE.acMgrBotUID));
    ASSERT_TRUE(NULL != strstr(g_stE.acLastFwdBody, g_stE.acWrkBotUID));
    ASSERT_TRUE(NULL == strstr(g_stE.acLastFwdBody, "\"proj_id\""));
    ASSERT_TRUE(NULL == strstr(g_stE.acLastFwdBody, "\"assignee_bot_id\""));
    ASSERT_TRUE(NULL != strstr(stRawCap.acJson, "\"ok\":true"));
    ASSERT_TRUE(NULL != strstr(stRawCap.acJson, "\"batch_uid\":\"bat_"));
    ASSERT_TRUE(NULL != strstr(stRawCap.acJson, "\"task_count\":2"));
    ASSERT_TRUE(NULL != strstr(stRawCap.acJson, "\"task_uids\":[\"tsk_"));
    /* Follower wrote 0 local orphan rows (only Primary DB created the batch) */
    ASSERT_EQ(query_i64("SELECT COUNT(*) FROM task_batch;", NULL), 0);
    ASSERT_EQ(query_i64("SELECT COUNT(*) FROM task_item;", NULL), 0);
  }

  g_stE.u64FakeMonoMs += 2000ull;
  g_stE.u32FwdCalls = 0u;
  ASSERT_EQ(http_do_post(u16Port, acTokMgr, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_EQ(g_stE.u32FwdCalls, 1u);
  ASSERT_EQ(g_stE.u32LastFwdLink, BF_RPC_TASK_BATCH_CREATE);
  ASSERT_TRUE(NULL != strstr(g_stE.acLastFwdBody, g_stE.acProj1UID));
  ASSERT_TRUE(NULL != strstr(g_stE.acLastFwdBody, g_stE.acMgrBotUID));
  ASSERT_TRUE(NULL != strstr(g_stE.acLastFwdBody, g_stE.acWrkBotUID));
  ASSERT_TRUE(NULL == strstr(g_stE.acLastFwdBody, "\"proj_id\""));
  ASSERT_TRUE(NULL == strstr(g_stE.acLastFwdBody, "\"assignee_bot_id\""));

  /* Parse returned batch_uid + 4 task_uids from real Primary response */
  ASSERT_TRUE(extract_mcp_tool_text(acResp, acToolJson, sizeof(acToolJson)));
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstDoc = dm_json_read(acToolJson, strlen(acToolJson), 0u, &iErr);
    const dm_json_val_t *pstR = NULL;
    ASSERT_TRUE(NULL != pstDoc);
    pstR = dm_json_doc_root(pstDoc);
    ASSERT_EQ(dm_json_int(pstR, "/task_count", 0), 4);
    bf_str_copy(acSyncedBatchUID, sizeof(acSyncedBatchUID), dm_json_str(pstR, "/batch_uid", ""));
    ASSERT_TRUE('\0' != acSyncedBatchUID[0]);
    for (u32I = 0u; u32I < 4u; u32I++)
    {
      char acPtr[48];
      (void)snprintf(acPtr, sizeof(acPtr), "/task_uids/%u", (unsigned)u32I);
      bf_str_copy(aacSyncedTaskUIDs[u32I], BF_TASK_UID_CAP, dm_json_str(pstR, acPtr, ""));
      ASSERT_TRUE('\0' != aacSyncedTaskUIDs[u32I][0]);
    }
    dm_json_doc_free(pstDoc);
  }

  /* Verify Primary's real M3 delta contains 1 batch + 4 child tasks and apply to follower.db */
  ASSERT_TRUE(g_stE.u32DeltaCnt >= 1u);
  ASSERT_TRUE(NULL != strstr(g_stE.acDeltaCap, acSyncedBatchUID));
  for (u32I = 0u; u32I < 4u; u32I++)
  {
    ASSERT_TRUE(NULL != strstr(g_stE.acDeltaCap, aacSyncedTaskUIDs[u32I]));
  }
  ASSERT_EQ(apply_delta_sync(g_stE.acDeltaCap), DM_OK);
  ASSERT_EQ(query_i64("SELECT COUNT(*) FROM task_batch WHERE batch_uid=?1;", acSyncedBatchUID), 1);
  ASSERT_EQ(query_i64("SELECT COUNT(*) FROM task_item WHERE proj_id=6;", NULL), 4);
  ASSERT_EQ(
      query_i64("SELECT assignee_bot_id FROM task_item WHERE task_uid=?1;", aacSyncedTaskUIDs[0]),
      128);

  /* Follower Worker submits child task 0 by task_uid -> real Primary 6147 -> DM_OK (0 -208001) */
  g_stE.u64FakeMonoMs += 2000ull;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":3001,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_submit\","
                 "\"arguments\":{\"task_uid\":\"%s\",\"note\":\"dual-node submit ok\"}}}",
                 aacSyncedTaskUIDs[0]);
  ASSERT_EQ(http_do_post(u16Port, acTokWrk, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_EQ(g_stE.u32LastFwdLink, BF_RPC_TASK_SUBMIT);
  ASSERT_EQ(parse_rpc_err_code(acResp), 0);

  /* Follower Manager accepts child task 0 by task_uid -> real Primary 6148 -> DM_OK (0 -208001) */
  g_stE.u64FakeMonoMs += 2000ull;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":3002,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_accept\","
                 "\"arguments\":{\"task_uid\":\"%s\"}}}",
                 aacSyncedTaskUIDs[0]);
  ASSERT_EQ(http_do_post(u16Port, acTokMgr, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_EQ(g_stE.u32LastFwdLink, BF_RPC_TASK_ACCEPT);
  ASSERT_EQ(parse_rpc_err_code(acResp), 0);

  /* Verify on primary.db that child task 0 is ACCEPTED under Primary's drifted IDs (43430/88405) */
  dm_db_close();
  drain_loop();
  ASSERT_EQ(dm_db_open(g_stE.acPrimaryDb), DM_OK);
  {
    char acSt[32];
    acSt[0] = '\0';
    query_str("SELECT status FROM task_item WHERE task_uid=?1;", aacSyncedTaskUIDs[0], acSt,
              sizeof(acSt));
    ASSERT_STR_EQ(acSt, "ACCEPTED");
    ASSERT_EQ(query_i64("SELECT proj_id FROM task_item WHERE task_uid=?1;", aacSyncedTaskUIDs[0]),
              43430);
    ASSERT_EQ(
        query_i64("SELECT assignee_bot_id FROM task_item WHERE task_uid=?1;", aacSyncedTaskUIDs[0]),
        88405);
  }

  /* Clean teardown + 0B leak assertion */
  bf_svc_sync_transport_stop();
  bf_svc_sync_fini();
  bf_api_mcp_stop();
  bf_api_local_rpc_fini();
  drain_loop();
  bf_biz_cluster_fini();
  bf_biz_task_fini();
  task__uid_cache_reset();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_link_fini();
  dm_db_close();
  drain_loop();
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
  }
  ASSERT_EQ(uLeak, 0u);
  printf("ALL BF-842 TESTS PASSED (6/6 cases, leak=0)\n");
  return 0;
}
