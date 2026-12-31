/**
 ******************************************************************************
 * @file    test_anom9_task_uid_fwd.c
 * @brief   子轨 4C (ANOM-9) 确定性单元测试（TC-A9-01 ~ TC-A9-05）：
 *          - TC-A9-01: bf_task_submit_ex/accept_ex/reject_ex 与 RPC 6147/6148/6149
 *            按 task_uid + proj_uid 闭环流转与下游解锁；
 *          - TC-A9-02: 跨项目 proj_uid / proj_id 隔离（一律拒返 DM_PERM，状态 0 变更）
 *            及从库 bf_task_lookup_uid_async 的 AND proj_id=?2 防碰撞；
 *          - TC-A9-03: 从节点三种入参经 Channel 2 (6147/6148/6149) 透明转发主控；
 *          - TC-A9-04: 非 manager 本地 403 拦截与主控离线返 BF_CLUSTER_E_DEVICE_OFFLINE；
 *          - TC-A9-05: botflow_task_list 输出 task_uid 及 wiring 唤醒文案包含 uid=tk_...；
 *          - 退出时 dm_mem_leaked_bytes() == 0。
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

/* ======================== 极简 DM 回环 HTTP 客户端 ======================== */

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

static int http_do_post(dm_in uint16 u16Port, dm_in const char *pcBearer, dm_in const char *pcBody,
                        dm_out int *piStatusOut, dm_out char *pcBodyOut, dm_in size_t uBodyCap)
{
  http_cli_ctx_st stC;
  struct sockaddr_in stAddr;
  size_t uBodyLen = strlen(pcBody);
  char *pcRaw = NULL;
  int iN = 0;

  memset(&stC, 0, sizeof(stC));
  pcRaw = (char *)dm_malloc_tag(uBodyLen + 512u, BF_MEM_TAG_HTTP);
  if (NULL == pcRaw)
  {
    return DM_ALLOC;
  }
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

static void on_stop_timer(dm_io dm_timer_st *pstT)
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
  if (!dm_is_closing((dm_handle_st *)&stT))
  {
    dm_close((dm_handle_st *)&stT, cli_on_close);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void wait_pending(const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

/* ======================== 测试环境与异步回调 ======================== */

typedef struct a9_env
{
  int iPending;
  int iRc;
  int64 i64Proj1;
  char acProj1UID[64];
  int64 i64Proj2;
  char acProj2UID[64];
  int64 i64MgrBotID;
  int64 i64WorkerBotID;
  uint64 u64FakeMonoMs;
  bf_task_create_res_st stCreate;
  bf_task_item_st stItem;
  bf_task_accept_res_st stAccept;
  bf_task_reject_res_st stReject;
  char acLookupTaskUID[BF_TASK_UID_CAP];
  char acLookupProjUID[64];
} a9_env_st;

static a9_env_st g_stEnv;

static void on_proj1_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstRes,
                             dm_io void *pvUser)
{
  a9_env_st *pstE = (a9_env_st *)pvUser;
  pstE->iRc = iRc;
  if ((DM_OK == iRc) && (NULL != pstRes))
  {
    pstE->i64Proj1 = pstRes->i64ID;
    bf_str_copy(pstE->acProj1UID, sizeof(pstE->acProj1UID), pstRes->acProjUID);
  }
  pstE->iPending--;
}

static void on_proj2_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstRes,
                             dm_io void *pvUser)
{
  a9_env_st *pstE = (a9_env_st *)pvUser;
  pstE->iRc = iRc;
  if ((DM_OK == iRc) && (NULL != pstRes))
  {
    pstE->i64Proj2 = pstRes->i64ID;
    bf_str_copy(pstE->acProj2UID, sizeof(pstE->acProj2UID), pstRes->acProjUID);
  }
  pstE->iPending--;
}

static void on_bot_created_id(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                              dm_io void *pvUser)
{
  int64 *pi64Out = (int64 *)pvUser;
  g_stEnv.iRc = iRc;
  if ((DM_OK == iRc) && (NULL != pstOut))
  {
    *pi64Out = pstOut->i64BotID;
  }
  g_stEnv.iPending--;
}

static void on_task_created(dm_in int iRc, dm_in const bf_task_create_res_st *pstRes,
                            dm_io void *pvUser)
{
  a9_env_st *pstE = (a9_env_st *)pvUser;
  pstE->iRc = iRc;
  if (NULL != pstRes)
  {
    pstE->stCreate = *pstRes;
  }
  pstE->iPending--;
}

static void on_task_op(dm_in int iRc, dm_io void *pvUser)
{
  a9_env_st *pstE = (a9_env_st *)pvUser;
  pstE->iRc = iRc;
  pstE->iPending--;
}

static void on_task_accept(dm_in int iRc, dm_in const bf_task_accept_res_st *pstRes,
                           dm_io void *pvUser)
{
  a9_env_st *pstE = (a9_env_st *)pvUser;
  pstE->iRc = iRc;
  if (NULL != pstRes)
  {
    pstE->stAccept = *pstRes;
  }
  pstE->iPending--;
}

static void on_task_reject(dm_in int iRc, dm_in const bf_task_reject_res_st *pstRes,
                           dm_io void *pvUser)
{
  a9_env_st *pstE = (a9_env_st *)pvUser;
  pstE->iRc = iRc;
  if (NULL != pstRes)
  {
    pstE->stReject = *pstRes;
  }
  pstE->iPending--;
}

static void on_proj_updated(dm_in int iRc, dm_in const bf_proj_st *pstProj, dm_io void *pvUser)
{
  a9_env_st *pstE = (a9_env_st *)pvUser;
  (void)pstProj;
  pstE->iRc = iRc;
  pstE->iPending--;
}

typedef struct read_one_job
{
  int64 i64TaskID;
  bf_task_item_st stItem;
} read_one_job_st;

static int read_one_task_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  read_one_job_st *pstJ = (read_one_job_st *)pvUser;
  return task__read_one_db(pstDb, pstJ->i64TaskID, &pstJ->stItem);
}

static void on_read_one_done(dm_in int iRc, dm_io void *pvUser)
{
  read_one_job_st *pstJ = (read_one_job_st *)pvUser;
  g_stEnv.iRc = iRc;
  if (DM_OK == iRc)
  {
    g_stEnv.stItem = pstJ->stItem;
  }
  g_stEnv.iPending--;
}

static int fetch_task_sync(dm_in int64 i64TaskID)
{
  read_one_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.i64TaskID = i64TaskID;
  g_stEnv.iPending = 1;
  if (DM_OK != dm_db_submit(read_one_task_db, on_read_one_done, &stJ))
  {
    return DM_FAILD;
  }
  wait_pending(&g_stEnv.iPending);
  return g_stEnv.iRc;
}

static void on_uid_lookup(dm_in int iRc, dm_in const char *pcTaskUID, dm_in const char *pcProjUID,
                          dm_io void *pvUser)
{
  a9_env_st *pstE = (a9_env_st *)pvUser;
  pstE->iRc = iRc;
  bf_str_copy(pstE->acLookupTaskUID, sizeof(pstE->acLookupTaskUID),
              (NULL != pcTaskUID) ? pcTaskUID : "");
  bf_str_copy(pstE->acLookupProjUID, sizeof(pstE->acLookupProjUID),
              (NULL != pcProjUID) ? pcProjUID : "");
  pstE->iPending--;
}

static bool_t hook_is_manager(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  a9_env_st *pstE = (a9_env_st *)pvUser;
  return (((i64ProjID == pstE->i64Proj1) || (i64ProjID <= 0)) && (i64BotID == pstE->i64MgrBotID))
             ? DM_TRUE
             : DM_FALSE;
}

static uint64 hook_mono_ms(dm_io void *pvUser)
{
  a9_env_st *pstE = (a9_env_st *)pvUser;
  return pstE->u64FakeMonoMs;
}

/* ======================== Channel 2 转发拦截探针 ======================== */

typedef struct a9_fwd_wire
{
  uint32 u32TotalCalls;
  uint32 u32LastLinkID;
  char acLastBody[1024];
} a9_fwd_wire_st;

static uint32 a9_get_u32_be(dm_in const uint8 au8In[4])
{
  return ((uint32)au8In[0] << 24u) | ((uint32)au8In[1] << 16u) | ((uint32)au8In[2] << 8u) |
         (uint32)au8In[3];
}

static void a9_put_u32_be(dm_out uint8 au8Out[4], dm_in uint32 u32V)
{
  au8Out[0] = (uint8)((u32V >> 24u) & 0xFFu);
  au8Out[1] = (uint8)((u32V >> 16u) & 0xFFu);
  au8Out[2] = (uint8)((u32V >> 8u) & 0xFFu);
  au8Out[3] = (uint8)(u32V & 0xFFu);
}

static int a9_primary_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                              dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  a9_fwd_wire_st *pstW = (a9_fwd_wire_st *)pvUser;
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
  {
    return DM_OK;
  }
  memset(&stHead, 0, sizeof(stHead));
  if ((DM_OK != dm_frame_get(pu8Frame, &stHead)) ||
      (BF_SYNC_RPC_OP_REQ != stHead.u.stNotify.u16TopicID) || (stHead.u32Len < 10u))
  {
    return DM_OK;
  }
  pu8Pay = pu8Frame + DM_FRAME_HEAD;
  u32ReqID = a9_get_u32_be(pu8Pay);
  u32LinkID = a9_get_u32_be(pu8Pay + 4u);
  uOff = 10u + (size_t)pu8Pay[8u] + (size_t)pu8Pay[9u];
  if (uOff > stHead.u32Len)
  {
    return DM_OK;
  }
  uBodyLen = (size_t)stHead.u32Len - uOff;
  if (uBodyLen >= sizeof(pstW->acLastBody))
  {
    uBodyLen = sizeof(pstW->acLastBody) - 1u;
  }
  memcpy(pstW->acLastBody, pu8Pay + uOff, uBodyLen);
  pstW->acLastBody[uBodyLen] = '\0';
  pstW->u32TotalCalls++;
  pstW->u32LastLinkID = u32LinkID;

  if (BF_RPC_TASK_SUBMIT == u32LinkID)
  {
    (void)snprintf(acResp, sizeof(acResp), "{\"ok\":true}");
  }
  else if (BF_RPC_TASK_ACCEPT == u32LinkID)
  {
    (void)snprintf(
        acResp, sizeof(acResp),
        "{\"ok\":true,\"id\":2836,\"batch_done\":true,\"unblocked_task_ids\":[3001,3002]}");
  }
  else if (BF_RPC_TASK_REJECT == u32LinkID)
  {
    (void)snprintf(acResp, sizeof(acResp),
                   "{\"ok\":true,\"id\":2836,\"reject_count\":2,\"status\":\"DOING\"}");
  }
  else if (BF_RPC_TASK_SCHEDULE_DELETE == u32LinkID)
  {
    (void)snprintf(acResp, sizeof(acResp), "{\"ok\":true}");
  }
  else
  {
    return DM_OK;
  }
  uSrcL = strlen(pcPeerID);
  uDstL = strlen(g_stSync.acLocalDevID);
  uRespLen = strlen(acResp);
  a9_put_u32_be(au8RespPay, u32ReqID);
  a9_put_u32_be(au8RespPay + 4u, 0u);
  au8RespPay[8u] = (uint8)uSrcL;
  au8RespPay[9u] = (uint8)uDstL;
  memcpy(au8RespPay + 10u, pcPeerID, uSrcL);
  memcpy(au8RespPay + 10u + uSrcL, g_stSync.acLocalDevID, uDstL);
  memcpy(au8RespPay + 10u + uSrcL + uDstL, acResp, uRespLen);
  sync__rpc_on_frame(pcPeerID, BF_SYNC_RPC_OP_RESP, 0u, au8RespPay,
                     (uint32)(10u + uSrcL + uDstL + uRespLen));
  return DM_OK;
}

/* ======================== 查 chat_msg 校验唤醒文案 ======================== */

typedef struct msg_scan_job
{
  bool_t bSawDispatchUid;
  bool_t bSawSubmitUid;
  bool_t bSawRejectUid;
  char acTask1UID[BF_TASK_UID_CAP];
  char acTask2UID[BF_TASK_UID_CAP];
} msg_scan_job_st;

static int scan_wake_msgs_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  msg_scan_job_st *pstS = (msg_scan_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  char acNeedle1[128];
  char acNeedle2[128];
  int iRc = DM_OK;

  (void)snprintf(acNeedle1, sizeof(acNeedle1), "uid=%s", pstS->acTask1UID);
  (void)snprintf(acNeedle2, sizeof(acNeedle2), "uid=%s", pstS->acTask2UID);
  iRc = dm_db_prep(pstDb, "SELECT body_text FROM chat_msg ORDER BY id ASC;", &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while (DM_DB_ROW == dm_db_step(pstStmt))
  {
    const char *pcBody = dm_db_col_text(pstStmt, 0);
    if (NULL == pcBody)
    {
      continue;
    }
    if ((NULL != strstr(pcBody, "[任务派发")) && (NULL != strstr(pcBody, acNeedle2)))
    {
      pstS->bSawDispatchUid = DM_TRUE;
    }
    if ((NULL != strstr(pcBody, "[任务提审")) && (NULL != strstr(pcBody, acNeedle1)))
    {
      pstS->bSawSubmitUid = DM_TRUE;
    }
    if ((NULL != strstr(pcBody, "[任务驳回")) && (NULL != strstr(pcBody, acNeedle1)))
    {
      pstS->bSawRejectUid = DM_TRUE;
    }
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static void on_scan_done(dm_in int iRc, dm_io void *pvUser)
{
  (void)pvUser;
  g_stEnv.iRc = iRc;
  g_stEnv.iPending--;
}

static void on_sched_upsert_a9(dm_in int iRc, dm_in const bf_task_schedule_upsert_res_st *pstRes,
                               dm_io void *pvUser)
{
  bf_task_schedule_upsert_res_st *pstOut = (bf_task_schedule_upsert_res_st *)pvUser;
  g_stEnv.iRc = iRc;
  if ((DM_OK == iRc) && (NULL != pstRes) && (NULL != pstOut))
  {
    *pstOut = *pstRes;
  }
  g_stEnv.iPending--;
}

static void on_sched_list_a9(dm_in int iRc, dm_in const bf_task_schedule_list_res_st *pstRes,
                             dm_io void *pvUser)
{
  uint32 *pu32Cnt = (uint32 *)pvUser;
  g_stEnv.iRc = iRc;
  if ((DM_OK == iRc) && (NULL != pstRes) && (NULL != pu32Cnt))
  {
    *pu32Cnt = pstRes->u32Count;
  }
  g_stEnv.iPending--;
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

static void make_temp_dir(dm_out char *pcOut, dm_in size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8Rand[4];

  memset(acTmp, 0, sizeof(acTmp));
  (void)dm_os_tmpdir(acTmp, &uLen);
  memset(au8Rand, 0, sizeof(au8Rand));
  (void)dm_crypto_random(au8Rand, sizeof(au8Rand));
  (void)snprintf(pcOut, uCap, "%s/bf_anom9_%u_%02x%02x%02x%02x", acTmp, (unsigned)dm_os_getpid(),
                 (unsigned)au8Rand[0], (unsigned)au8Rand[1], (unsigned)au8Rand[2],
                 (unsigned)au8Rand[3]);
  (void)dm_fs_mkdir_p(pcOut, 0700);
}

int main(void)
{
  char acDir[320];
  char acDbPath[384];
  char acWs1[384];
  char acWs2[384];
  char acTokMgr[80];
  char acTokWorker[80];
  char acReq[1024];
  char acResp[60000];
  int iStatus = 0;
  uint16 u16Port = 0u;
  int64 i64Task1ID = 0;
  int64 i64Task2ID = 0;
  int64 i64Task3ID = 0;
  char acTask1UID[BF_TASK_UID_CAP];
  char acTask2UID[BF_TASK_UID_CAP];
  char acTask3UID[BF_TASK_UID_CAP];
  bf_svc_sec_hooks_st stSecHooks;
  bf_ws_proj_create_req_st stProjReq;
  bf_chat_bot_create_in_st stBotIn;
  bf_task_create_req_st stTaskReq;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_mcp_opt_st stMcpOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_svc_sync_opt_st stSyncOpt;
  bf_svc_sync_transport_hooks_st stTrHooks;
  a9_fwd_wire_st stWire;
  size_t uLeak = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.u64FakeMonoMs = 10000ull;

  make_temp_dir(acDir, sizeof(acDir));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/anom9.db", acDir);
  (void)snprintf(acWs1, sizeof(acWs1), "%s/ws1", acDir);
  (void)snprintf(acWs2, sizeof(acWs2), "%s/ws2", acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acWs1, 0700), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acWs2, 0700), DM_OK);

  ASSERT_EQ(dm_link_init(), DM_OK);
  ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
  ASSERT_EQ(bf_biz_workspace_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_task_init_with_defaults(NULL, NULL), DM_OK);

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_desktop-win-01_a9";
  stClOpt.pcLocalName = "desktop-win-01";
  stClOpt.pcLocalOs = "windows";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stClOpt.pcLocalHarnessesJson = "[]";
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  ASSERT_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  ASSERT_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);

  {
    int iTry = 0;
    int iStartRc = DM_FAILD;
    for (iTry = 0; iTry < 16; iTry++)
    {
      u16Port = (uint16)(24000u + (uint16)((dm_hrtime() + (uint64)iTry * 23ull) % 14000ull));
      memset(&stMcpOpt, 0, sizeof(stMcpOpt));
      stMcpOpt.u16Port = u16Port;
      stMcpOpt.u32RateLimitPerSec = 1000u;
      stMcpOpt.pfIsManagerBot = hook_is_manager;
      stMcpOpt.pfNowMonoMs = hook_mono_ms;
      stMcpOpt.pvUser = &g_stEnv;
      iStartRc = bf_api_mcp_start(&stMcpOpt);
      if (DM_OK == iStartRc)
      {
        break;
      }
    }
    ASSERT_EQ(iStartRc, DM_OK);
  }
  ASSERT_TRUE(bf_api_mcp_port() == u16Port);

  /* 创建项目 1 + 项目 2 + Manager/Worker Bot */
  memset(&stProjReq, 0, sizeof(stProjReq));
  stProjReq.pcName = "ProjA9One";
  stProjReq.pcWorkDir = acWs1;
  g_stEnv.iPending = 1;
  ASSERT_EQ(bf_ws_proj_create(&stProjReq, on_proj1_created, &g_stEnv), DM_OK);
  wait_pending(&g_stEnv.iPending);
  ASSERT_EQ(g_stEnv.iRc, DM_OK);
  ASSERT_TRUE(g_stEnv.i64Proj1 > 0);
  ASSERT_TRUE('\0' != g_stEnv.acProj1UID[0]);

  memset(&stProjReq, 0, sizeof(stProjReq));
  stProjReq.pcName = "ProjA9Two";
  stProjReq.pcWorkDir = acWs2;
  g_stEnv.iPending = 1;
  ASSERT_EQ(bf_ws_proj_create(&stProjReq, on_proj2_created, &g_stEnv), DM_OK);
  wait_pending(&g_stEnv.iPending);
  ASSERT_EQ(g_stEnv.iRc, DM_OK);
  ASSERT_TRUE(g_stEnv.i64Proj2 > 0);
  ASSERT_TRUE(0 != strcmp(g_stEnv.acProj1UID, g_stEnv.acProj2UID));

  memset(&stBotIn, 0, sizeof(stBotIn));
  stBotIn.i64ProjID = g_stEnv.i64Proj1;
  stBotIn.pcName = "ManagerBot";
  stBotIn.pcVendor = "claude";
  stBotIn.pcModel = "claude-sonnet";
  g_stEnv.iPending = 1;
  ASSERT_EQ(bf_chat_bot_create(&stBotIn, on_bot_created_id, &g_stEnv.i64MgrBotID), DM_OK);
  wait_pending(&g_stEnv.iPending);
  ASSERT_EQ(g_stEnv.iRc, DM_OK);

  {
    bf_ws_proj_update_req_st stUpd;
    memset(&stUpd, 0, sizeof(stUpd));
    stUpd.i64ID = g_stEnv.i64Proj1;
    stUpd.u32Mask = BF_PROJ_PATCH_MANAGER_BOT;
    stUpd.i64ManagerBotID = g_stEnv.i64MgrBotID;
    g_stEnv.iPending = 1;
    ASSERT_EQ(bf_ws_proj_update(&stUpd, on_proj_updated, &g_stEnv), DM_OK);
    wait_pending(&g_stEnv.iPending);
    ASSERT_EQ(g_stEnv.iRc, DM_OK);
  }

  memset(&stBotIn, 0, sizeof(stBotIn));
  stBotIn.i64ProjID = g_stEnv.i64Proj1;
  stBotIn.pcName = "WorkerBot";
  stBotIn.pcVendor = "claude";
  stBotIn.pcModel = "claude-sonnet";
  g_stEnv.iPending = 1;
  ASSERT_EQ(bf_chat_bot_create(&stBotIn, on_bot_created_id, &g_stEnv.i64WorkerBotID), DM_OK);
  wait_pending(&g_stEnv.iPending);
  ASSERT_EQ(g_stEnv.iRc, DM_OK);

  ASSERT_EQ(gate_token_issue(g_stEnv.i64Proj1, g_stEnv.i64MgrBotID, acTokMgr, sizeof(acTokMgr)),
            DM_OK);
  ASSERT_EQ(
      gate_token_issue(g_stEnv.i64Proj1, g_stEnv.i64WorkerBotID, acTokWorker, sizeof(acTokWorker)),
      DM_OK);

  /* 创建任务 1（上游）与任务 2（下游） */
  memset(&stTaskReq, 0, sizeof(stTaskReq));
  stTaskReq.i64ProjID = g_stEnv.i64Proj1;
  stTaskReq.i64AssigneeBotID = g_stEnv.i64WorkerBotID;
  stTaskReq.pcTitle = "ANOM9 Upstream Task";
  stTaskReq.pcDesc = "Do upstream work";
  g_stEnv.iPending = 1;
  ASSERT_EQ(bf_task_create(&stTaskReq, on_task_created, &g_stEnv), DM_OK);
  wait_pending(&g_stEnv.iPending);
  ASSERT_EQ(g_stEnv.iRc, DM_OK);
  i64Task1ID = g_stEnv.stCreate.i64ID;
  bf_str_copy(acTask1UID, sizeof(acTask1UID), g_stEnv.stCreate.acTaskUID);
  ASSERT_TRUE(i64Task1ID > 0);
  ASSERT_TRUE('\0' != acTask1UID[0]);

  memset(&stTaskReq, 0, sizeof(stTaskReq));
  stTaskReq.i64ProjID = g_stEnv.i64Proj1;
  stTaskReq.i64UpstreamID = i64Task1ID;
  stTaskReq.i64AssigneeBotID = g_stEnv.i64WorkerBotID;
  stTaskReq.pcTitle = "ANOM9 Downstream Task";
  stTaskReq.pcDesc = "Unlock after upstream accepted";
  g_stEnv.iPending = 1;
  ASSERT_EQ(bf_task_create(&stTaskReq, on_task_created, &g_stEnv), DM_OK);
  wait_pending(&g_stEnv.iPending);
  ASSERT_EQ(g_stEnv.iRc, DM_OK);
  i64Task2ID = g_stEnv.stCreate.i64ID;
  bf_str_copy(acTask2UID, sizeof(acTask2UID), g_stEnv.stCreate.acTaskUID);

  /* ==================== TC-A9-02: 跨项目 proj_uid / proj_id 隔离红线 ==================== */
  {
    bf_task_ref_st stBadProjUid = {0, acTask1UID, g_stEnv.acProj2UID, 0};
    bf_task_ref_st stBadProjId = {0, acTask1UID, NULL, g_stEnv.i64Proj2};

    g_stEnv.iPending = 1;
    ASSERT_EQ(bf_task_submit_ex(&stBadProjUid, "cross-proj attempt", on_task_op, &g_stEnv), DM_OK);
    wait_pending(&g_stEnv.iPending);
    ASSERT_EQ(g_stEnv.iRc, DM_PERM);

    g_stEnv.iPending = 1;
    ASSERT_EQ(bf_task_accept_ex(&stBadProjUid, on_task_accept, &g_stEnv), DM_OK);
    wait_pending(&g_stEnv.iPending);
    ASSERT_EQ(g_stEnv.iRc, DM_PERM);

    g_stEnv.iPending = 1;
    ASSERT_EQ(bf_task_reject_ex(&stBadProjUid, "nope", on_task_reject, &g_stEnv), DM_OK);
    wait_pending(&g_stEnv.iPending);
    ASSERT_EQ(g_stEnv.iRc, DM_PERM);

    g_stEnv.iPending = 1;
    ASSERT_EQ(bf_task_submit_ex(&stBadProjId, "cross-proj id", on_task_op, &g_stEnv), DM_OK);
    wait_pending(&g_stEnv.iPending);
    ASSERT_EQ(g_stEnv.iRc, DM_PERM);

    /* 验证任务 1 状态未变（仍为 TODO） */
    ASSERT_EQ(fetch_task_sync(i64Task1ID), DM_OK);
    ASSERT_STR_EQ(g_stEnv.stItem.acStatus, "TODO");

    /* 验证 bf_task_lookup_uid_async 强制 AND proj_id=?2 防错映 */
    g_stEnv.iPending = 1;
    ASSERT_EQ(bf_task_lookup_uid_async(i64Task1ID, g_stEnv.i64Proj2, on_uid_lookup, &g_stEnv),
              DM_OK);
    wait_pending(&g_stEnv.iPending);
    ASSERT_EQ(g_stEnv.iRc, DM_OK);
    ASSERT_STR_EQ(g_stEnv.acLookupProjUID, g_stEnv.acProj2UID);
    ASSERT_STR_EQ(g_stEnv.acLookupTaskUID, "");
  }

  /* ==================== TC-A9-01: task_uid + proj_uid 闭环流转 + 下游解锁 ==================== */
  {
    bf_task_ref_st stGood = {0, acTask1UID, g_stEnv.acProj1UID, 0};
    char acCachedUID[BF_TASK_UID_CAP];

    g_stEnv.iPending = 1;
    ASSERT_EQ(bf_task_submit_ex(&stGood, "first submit by uid", on_task_op, &g_stEnv), DM_OK);
    wait_pending(&g_stEnv.iPending);
    ASSERT_EQ(g_stEnv.iRc, DM_OK);

    g_stEnv.iPending = 1;
    ASSERT_EQ(bf_task_reject_ex(&stGood, "needs unit test", on_task_reject, &g_stEnv), DM_OK);
    wait_pending(&g_stEnv.iPending);
    ASSERT_EQ(g_stEnv.iRc, DM_OK);
    ASSERT_EQ(g_stEnv.stReject.i64ID, i64Task1ID);
    ASSERT_EQ(g_stEnv.stReject.i32RejectCount, 1);
    ASSERT_STR_EQ(g_stEnv.stReject.acStatus, "DOING");

    g_stEnv.iPending = 1;
    ASSERT_EQ(bf_task_submit_ex(&stGood, "second submit by uid", on_task_op, &g_stEnv), DM_OK);
    wait_pending(&g_stEnv.iPending);
    ASSERT_EQ(g_stEnv.iRc, DM_OK);

    g_stEnv.iPending = 1;
    ASSERT_EQ(bf_task_accept_ex(&stGood, on_task_accept, &g_stEnv), DM_OK);
    wait_pending(&g_stEnv.iPending);
    ASSERT_EQ(g_stEnv.iRc, DM_OK);
    ASSERT_EQ(g_stEnv.stAccept.i64ID, i64Task1ID);
    ASSERT_EQ(g_stEnv.stAccept.u32UnblockedCount, 1u);
    ASSERT_EQ(g_stEnv.stAccept.ai64UnblockedIDs[0], i64Task2ID);

    ASSERT_TRUE(DM_TRUE == task__uid_cache_get(i64Task2ID, acCachedUID, sizeof(acCachedUID)));
    ASSERT_STR_EQ(acCachedUID, acTask2UID);
  }

  /* 额外验证 RPC 6147/6149/6148 直收 task_uid + proj_uid */
  {
    bf_api_rpc_resp_st stResp;
    char acRpcReq[256];

    (void)snprintf(acRpcReq, sizeof(acRpcReq),
                   "{\"task_uid\":\"%s\",\"proj_uid\":\"%s\",\"note\":\"rpc submit\"}", acTask2UID,
                   g_stEnv.acProj1UID);
    memset(&stResp, 0, sizeof(stResp));
    ASSERT_EQ(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_TASK_SUBMIT, acRpcReq,
                                        strlen(acRpcReq), &stResp),
              DM_OK);
    ASSERT_EQ(stResp.iCode, DM_OK);
    bf_api_local_rpc_resp_free(&stResp);

    (void)snprintf(acRpcReq, sizeof(acRpcReq),
                   "{\"task_uid\":\"%s\",\"proj_uid\":\"%s\",\"reason\":\"rpc reject\"}",
                   acTask2UID, g_stEnv.acProj2UID);
    memset(&stResp, 0, sizeof(stResp));
    ASSERT_EQ(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_TASK_REJECT, acRpcReq,
                                        strlen(acRpcReq), &stResp),
              DM_PERM);
    ASSERT_EQ(stResp.iCode, DM_PERM);
    bf_api_local_rpc_resp_free(&stResp);

    (void)snprintf(acRpcReq, sizeof(acRpcReq), "{\"task_uid\":\"%s\",\"proj_uid\":\"%s\"}",
                   acTask2UID, g_stEnv.acProj1UID);
    memset(&stResp, 0, sizeof(stResp));
    ASSERT_EQ(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_TASK_ACCEPT, acRpcReq,
                                        strlen(acRpcReq), &stResp),
              DM_OK);
    ASSERT_EQ(stResp.iCode, DM_OK);
    bf_api_local_rpc_resp_free(&stResp);
  }

  /* 排空 wiring 异步发消息并验证 TC-A9-05（唤醒文案与 botflow_task_list 均含 task_uid） */
  run_loop_ms(80u);
  {
    msg_scan_job_st stScan;
    memset(&stScan, 0, sizeof(stScan));
    bf_str_copy(stScan.acTask1UID, sizeof(stScan.acTask1UID), acTask1UID);
    bf_str_copy(stScan.acTask2UID, sizeof(stScan.acTask2UID), acTask2UID);
    g_stEnv.iPending = 1;
    ASSERT_EQ(dm_db_submit(scan_wake_msgs_db, on_scan_done, &stScan), DM_OK);
    wait_pending(&g_stEnv.iPending);
    ASSERT_EQ(g_stEnv.iRc, DM_OK);
    ASSERT_TRUE(DM_TRUE == stScan.bSawDispatchUid);
    ASSERT_TRUE(DM_TRUE == stScan.bSawSubmitUid);
    ASSERT_TRUE(DM_TRUE == stScan.bSawRejectUid);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":9051,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_task_list\","
                   "\"arguments\":{\"include_done\":true}}}");
    ASSERT_EQ(http_do_post(u16Port, acTokMgr, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acResp, "\"task_uid\":\""));
    ASSERT_TRUE(NULL != strstr(acResp, acTask1UID));
  }

  /* 创建本地任务 3（供从节点形态 B 与离线守护验证） */
  memset(&stTaskReq, 0, sizeof(stTaskReq));
  stTaskReq.i64ProjID = g_stEnv.i64Proj1;
  stTaskReq.i64AssigneeBotID = g_stEnv.i64WorkerBotID;
  stTaskReq.pcTitle = "ANOM9 Local Task 3";
  g_stEnv.iPending = 1;
  ASSERT_EQ(bf_task_create(&stTaskReq, on_task_created, &g_stEnv), DM_OK);
  wait_pending(&g_stEnv.iPending);
  ASSERT_EQ(g_stEnv.iRc, DM_OK);
  i64Task3ID = g_stEnv.stCreate.i64ID;
  bf_str_copy(acTask3UID, sizeof(acTask3UID), g_stEnv.stCreate.acTaskUID);

  /* ==================== TC-A9-03 & TC-A9-04: 从节点转发 + 权限与离线守卫 ==================== */
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  memset(&stTrHooks, 0, sizeof(stTrHooks));
  memset(&stWire, 0, sizeof(stWire));
  stSyncOpt.pcLocalDeviceID = "dev_desktop-win-01_a9";
  ASSERT_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);
  ASSERT_EQ(bf_svc_sync_transport_start(0u, &stTrHooks), DM_OK);
  ASSERT_EQ(bf_cluster_sync_remote_epoch(12u, "dev_primary_a9"), DM_OK);

  /* TC-A9-04a: 主控离线时，submit 返 DEVICE_OFFLINE 且本地任务 3 保持 TODO (0 写入) */
  g_stEnv.u64FakeMonoMs += 2000ull;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":9041,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_submit\","
                 "\"arguments\":{\"task_id\":%lld,\"note\":\"offline try\"}}}",
                 (long long)i64Task3ID);
  ASSERT_EQ(http_do_post(u16Port, acTokWorker, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(parse_err_code(acResp), BF_CLUSTER_E_DEVICE_OFFLINE);
  ASSERT_EQ(stWire.u32TotalCalls, 0u);

  ASSERT_EQ(fetch_task_sync(i64Task3ID), DM_OK);
  ASSERT_STR_EQ(g_stEnv.stItem.acStatus, "TODO");

  /* 注册已认证主控节点 */
  ASSERT_EQ(sync_peer_register("dev_primary_a9", NULL, DM_TRUE, a9_primary_peer_tx, &stWire),
            DM_OK);
  sync_peer_set_authed("dev_primary_a9", DM_TRUE);

  /* TC-A9-04b: 非 manager 调 accept/reject 在转发前即被本地 403 拦截 (0 转发) */
  g_stEnv.u64FakeMonoMs += 2000ull;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":9042,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_accept\","
                 "\"arguments\":{\"task_uid\":\"tk_forbid\"}}}");
  ASSERT_EQ(http_do_post(u16Port, acTokWorker, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);
  ASSERT_EQ(stWire.u32TotalCalls, 0u);

  g_stEnv.u64FakeMonoMs += 2000ull;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":9043,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_reject\","
                 "\"arguments\":{\"task_id\":2836,\"reason\":\"unauthorized\"}}}");
  ASSERT_EQ(http_do_post(u16Port, acTokWorker, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 403);
  ASSERT_EQ(parse_err_code(acResp), BF_MCP_E_FORBIDDEN);
  ASSERT_EQ(stWire.u32TotalCalls, 0u);

  /* TC-A9-03 形态 A: 显式传 task_uid -> 经 6147 带 task_uid + proj_uid 转发主控 */
  g_stEnv.u64FakeMonoMs += 2000ull;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":9031,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_submit\","
                 "\"arguments\":{\"task_uid\":\"tk_explicit_x\",\"note\":\"form A done\"}}}");
  ASSERT_EQ(http_do_post(u16Port, acTokWorker, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_EQ(stWire.u32TotalCalls, 1u);
  ASSERT_EQ(stWire.u32LastLinkID, BF_RPC_TASK_SUBMIT);
  ASSERT_TRUE(NULL != strstr(stWire.acLastBody, "\"task_uid\":\"tk_explicit_x\""));
  ASSERT_TRUE(NULL != strstr(stWire.acLastBody, g_stEnv.acProj1UID));
  ASSERT_TRUE(NULL != strstr(stWire.acLastBody, "\"note\":\"form A done\""));

  /* TC-A9-03 形态 B: 传从库本地行号 task_id -> 自动转译为 task_uid 经 6148 转发主控 */
  g_stEnv.u64FakeMonoMs += 2000ull;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":9032,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_accept\","
                 "\"arguments\":{\"task_id\":%lld}}}",
                 (long long)i64Task3ID);
  ASSERT_EQ(http_do_post(u16Port, acTokMgr, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_EQ(stWire.u32TotalCalls, 2u);
  ASSERT_EQ(stWire.u32LastLinkID, BF_RPC_TASK_ACCEPT);
  ASSERT_TRUE(NULL != strstr(stWire.acLastBody, "\"task_uid\":\""));
  ASSERT_TRUE(NULL != strstr(stWire.acLastBody, acTask3UID));
  ASSERT_TRUE(NULL != strstr(stWire.acLastBody, g_stEnv.acProj1UID));
  ASSERT_TRUE(NULL != strstr(acResp, "\"unblocked_count\":2"));
  ASSERT_TRUE(NULL != strstr(acResp, "\"batch_done\":true"));

  /* TC-A9-03 形态 C: 传主库行号 2836（本地无此行）-> 不报本地 NOT_FOUND，携带 id+proj_uid 经 6149
   * 转发 */
  g_stEnv.u64FakeMonoMs += 2000ull;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":9033,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_task_reject\","
                 "\"arguments\":{\"task_id\":2836,\"reason\":\"fix primary row\"}}}");
  ASSERT_EQ(http_do_post(u16Port, acTokMgr, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iStatus, 200);
  ASSERT_EQ(stWire.u32TotalCalls, 3u);
  ASSERT_EQ(stWire.u32LastLinkID, BF_RPC_TASK_REJECT);
  ASSERT_TRUE(NULL != strstr(stWire.acLastBody, "\"id\":2836"));
  ASSERT_TRUE(NULL == strstr(stWire.acLastBody, "\"task_uid\""));
  ASSERT_TRUE(NULL != strstr(stWire.acLastBody, g_stEnv.acProj1UID));
  ASSERT_TRUE(NULL != strstr(stWire.acLastBody, "\"reason\":\"fix primary row\""));
  ASSERT_TRUE(NULL != strstr(acResp, "\"reject_count\":2"));

  /* ==================== BF-904: 6158 & MCP botflow_task_schedule_delete 跨节点测试
   * ==================== */
  {
    bf_task_schedule_upsert_req_st stSReq;
    bf_task_schedule_upsert_res_st stSB;
    bf_task_schedule_upsert_res_st stSC;
    bf_task_schedule_upsert_res_st stSD;
    bf_api_rpc_resp_st stResp;
    char acRpcReq[256];
    uint32 u32Cnt = 99u;

    memset(&stSReq, 0, sizeof(stSReq));
    stSReq.i64ProjID = g_stEnv.i64Proj1;
    stSReq.i64BotID = g_stEnv.i64WorkerBotID;
    stSReq.pcExpr = "every:60s";
    stSReq.pcPrompt = "bf904 fwd sched B";
    stSReq.bEnabled = DM_TRUE;

    memset(&stSB, 0, sizeof(stSB));
    g_stEnv.iPending = 1;
    ASSERT_EQ(bf_task_schedule_upsert(&stSReq, on_sched_upsert_a9, &stSB), DM_OK);
    wait_pending(&g_stEnv.iPending);
    ASSERT_EQ(g_stEnv.iRc, DM_OK);

    stSReq.pcPrompt = "bf904 fwd sched C";
    memset(&stSC, 0, sizeof(stSC));
    g_stEnv.iPending = 1;
    ASSERT_EQ(bf_task_schedule_upsert(&stSReq, on_sched_upsert_a9, &stSC), DM_OK);
    wait_pending(&g_stEnv.iPending);
    ASSERT_EQ(g_stEnv.iRc, DM_OK);

    /* Follower + Primary online: MCP delete by id -> forwards sched_uid+proj_uid & cleans local */
    g_stEnv.u64FakeMonoMs += 2000ull;
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":9044,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_task_schedule_delete\","
                   "\"arguments\":{\"id\":%lld}}}",
                   (long long)stSB.i64ID);
    ASSERT_EQ(http_do_post(u16Port, acTokMgr, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_EQ(stWire.u32TotalCalls, 4u);
    ASSERT_EQ(stWire.u32LastLinkID, BF_RPC_TASK_SCHEDULE_DELETE);
    ASSERT_TRUE(NULL != strstr(stWire.acLastBody, stSB.acSchedUID));
    ASSERT_TRUE(NULL != strstr(stWire.acLastBody, g_stEnv.acProj1UID));

    /* Follower + Primary online: RPC 6158 by sched_uid -> forwards & cleans local */
    (void)snprintf(acRpcReq, sizeof(acRpcReq), "{\"sched_uid\":\"%s\"}", stSC.acSchedUID);
    memset(&stResp, 0, sizeof(stResp));
    ASSERT_EQ(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_TASK_SCHEDULE_DELETE, acRpcReq,
                                        strlen(acRpcReq), &stResp),
              DM_OK);
    ASSERT_EQ(stResp.iCode, DM_OK);
    bf_api_local_rpc_resp_free(&stResp);
    ASSERT_EQ(stWire.u32TotalCalls, 5u);
    ASSERT_EQ(stWire.u32LastLinkID, BF_RPC_TASK_SCHEDULE_DELETE);
    ASSERT_TRUE(NULL != strstr(stWire.acLastBody, stSC.acSchedUID));
    ASSERT_TRUE(NULL != strstr(stWire.acLastBody, g_stEnv.acProj1UID));

    g_stEnv.iPending = 1;
    ASSERT_EQ(bf_task_schedule_list(g_stEnv.i64Proj1, 0, on_sched_list_a9, &u32Cnt), DM_OK);
    wait_pending(&g_stEnv.iPending);
    ASSERT_EQ(u32Cnt, 0u);

    /* Follower + Primary offline: MCP delete by sched_uid falls back to local tombstone delete */
    sync_peer_set_authed("dev_primary_a9", DM_FALSE);
    stSReq.pcPrompt = "bf904 offline fallback D";
    memset(&stSD, 0, sizeof(stSD));
    g_stEnv.iPending = 1;
    ASSERT_EQ(bf_task_schedule_upsert(&stSReq, on_sched_upsert_a9, &stSD), DM_OK);
    wait_pending(&g_stEnv.iPending);
    ASSERT_EQ(g_stEnv.iRc, DM_OK);

    g_stEnv.u64FakeMonoMs += 2000ull;
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"jsonrpc\":\"2.0\",\"id\":9045,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_task_schedule_delete\","
                   "\"arguments\":{\"sched_uid\":\"%s\"}}}",
                   stSD.acSchedUID);
    ASSERT_EQ(http_do_post(u16Port, acTokMgr, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_EQ(stWire.u32TotalCalls, 5u);

    g_stEnv.iPending = 1;
    ASSERT_EQ(bf_task_schedule_list(g_stEnv.i64Proj1, 0, on_sched_list_a9, &u32Cnt), DM_OK);
    wait_pending(&g_stEnv.iPending);
    ASSERT_EQ(u32Cnt, 0u);
  }

  /* 清理与 0 内存泄漏断言 */
  bf_svc_sync_transport_stop();
  bf_svc_sync_fini();
  bf_api_mcp_stop();
  bf_api_local_rpc_fini();
  run_loop_ms(30u);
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
  }
  ASSERT_EQ(uLeak, 0u);
  printf("ALL ANOM-9 TESTS PASSED (TC-A9-01 ~ TC-A9-05, leak=0)\n");
  return 0;
}
