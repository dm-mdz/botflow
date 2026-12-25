/**
 ******************************************************************************
 * @file    test_bf613_worker_mcp_rpc.c
 * @brief   BF-613 W1-B 单元测试：
 *          1. gate_token_revoke_by_bot 零宽限硬吊销（不误伤兄弟 Bot）；
 *          2. bf_acp_stop_bot_slots 单槽停机（bSharedMux 共享进程不误杀母岗）；
 *          3. 184 RPC 元数据、bf__chat_append_bot 新字段与 remote_host_stop_only DM_ROLE_PEER
 * 门禁；
 *          4. RPC 5933..5936 全流程（spawn -> retire -> idempotent -> retired.list -> wake -> peer
 * host_stop）；
 *          5. MCP 41 工具 tools/list 完整 inputSchema 非截断校验与 manager_only / bad_req / E2E
 * 闭环。
 ******************************************************************************
 */

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "api/mcp_server/bf_api_mcp.h"
#include "../../common/bf_test_seams.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/blob/bf_svc_blob.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/usage/bf_svc_usage.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/screen.h>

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

/* ========================================================================== */
/* 纯 DM 回环 HTTP 客户端（用于真实验证 MCP /mcp JSON-RPC 响应）                */
/* ========================================================================== */

typedef struct bf613_http_cli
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
  uint32 u32ClosePending;
  int iErr;
} bf613_http_cli_st;

static void cli__on_tcp_close(dm_io dm_handle_st *pstH)
{
  bf613_http_cli_st *pstC = container_of((dm_tcp_st *)pstH, bf613_http_cli_st, stTcp);
  if (pstC->u32ClosePending > 0u)
  {
    pstC->u32ClosePending--;
  }
}

static void cli__on_timer_close(dm_io dm_handle_st *pstH)
{
  bf613_http_cli_st *pstC = container_of((dm_timer_st *)pstH, bf613_http_cli_st, stTimer);
  if (pstC->u32ClosePending > 0u)
  {
    pstC->u32ClosePending--;
  }
}

static void cli__finish(dm_io bf613_http_cli_st *pstC)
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
    pstC->u32ClosePending++;
    dm_close((dm_handle_st *)&pstC->stTcp, cli__on_tcp_close);
  }
  if (!dm_is_closing((dm_handle_st *)&pstC->stTimer))
  {
    pstC->u32ClosePending++;
    dm_close((dm_handle_st *)&pstC->stTimer, cli__on_timer_close);
  }
  dm_stop(dm_default_loop());
}

static void cli__on_timeout(dm_io dm_timer_st *pstT)
{
  bf613_http_cli_st *pstC = container_of(pstT, bf613_http_cli_st, stTimer);
  pstC->iErr = DM_TIMEOUT;
  cli__finish(pstC);
}

static void cli__on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstBuf)
{
  (void)pstH;
  (void)uSug;
  pstBuf->base = (char *)dm_malloc_tag(4096u, BF_MEM_TAG_HTTP);
  pstBuf->len = (NULL != pstBuf->base) ? 4096u : 0u;
}

static void cli__try_parse(dm_io bf613_http_cli_st *pstC)
{
  char *pcHdrEnd = strstr(pstC->acResp, "\r\n\r\n");
  size_t uHdrBytes = 0u;
  size_t uBodyAvail = 0u;
  const char *pcCL = NULL;
  long lCL = -1;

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
    lCL = strtol(pcCL + 15, NULL, 10);
  }
  if ((lCL >= 0) && (uBodyAvail >= (size_t)lCL))
  {
    size_t uCopy =
        ((size_t)lCL < (sizeof(pstC->acBody) - 1u)) ? (size_t)lCL : (sizeof(pstC->acBody) - 1u);
    memcpy(pstC->acBody, pstC->acResp + uHdrBytes, uCopy);
    pstC->acBody[uCopy] = '\0';
    pstC->uBodyLen = uCopy;
    cli__finish(pstC);
  }
}

static void cli__on_read(dm_io dm_stream_st *pstS, dm_in ssize_t iN, dm_in const dm_buf_st *pstBuf)
{
  bf613_http_cli_st *pstC = container_of((dm_tcp_st *)pstS, bf613_http_cli_st, stTcp);
  if (iN > 0)
  {
    size_t uRoom = sizeof(pstC->acResp) - 1u - pstC->uRespLen;
    size_t uTake = ((size_t)iN < uRoom) ? (size_t)iN : uRoom;
    if (uTake > 0u)
    {
      memcpy(pstC->acResp + pstC->uRespLen, pstBuf->base, uTake);
      pstC->uRespLen += uTake;
      pstC->acResp[pstC->uRespLen] = '\0';
    }
    cli__try_parse(pstC);
  }
  else
  {
    cli__try_parse(pstC);
    if (DM_TRUE != pstC->bDone)
    {
      char *pcHdrEnd = strstr(pstC->acResp, "\r\n\r\n");
      if (NULL != pcHdrEnd)
      {
        size_t uHdr = (size_t)((pcHdrEnd + 4) - pstC->acResp);
        size_t uAvail = pstC->uRespLen - uHdr;
        size_t uCopy =
            (uAvail < (sizeof(pstC->acBody) - 1u)) ? uAvail : (sizeof(pstC->acBody) - 1u);
        memcpy(pstC->acBody, pstC->acResp + uHdr, uCopy);
        pstC->acBody[uCopy] = '\0';
        pstC->uBodyLen = uCopy;
      }
      cli__finish(pstC);
    }
  }
  if (NULL != pstBuf->base)
  {
    dm_free_tag(pstBuf->base);
  }
}

static void cli__on_write(dm_io dm_write_st *pstW, dm_in int iStatus)
{
  bf613_http_cli_st *pstC = container_of(pstW, bf613_http_cli_st, stWrite);
  if (0 != iStatus)
  {
    pstC->iErr = DM_FAILD;
    cli__finish(pstC);
  }
}

static void cli__on_connect(dm_io dm_connect_st *pstConn, dm_in int iStatus)
{
  bf613_http_cli_st *pstC = container_of(pstConn, bf613_http_cli_st, stConn);
  dm_buf_st stB;
  if (0 != iStatus)
  {
    pstC->iErr = DM_FAILD;
    cli__finish(pstC);
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, cli__on_alloc, cli__on_read);
  stB.base = pstC->pcReq;
  stB.len = (unsigned int)pstC->uReqLen;
  if (0 != dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stB, 1u, cli__on_write))
  {
    pstC->iErr = DM_FAILD;
    cli__finish(pstC);
  }
}

static int mcp_http_post(dm_in uint16 u16Port, dm_in const char *pcTok, dm_in const char *pcBody,
                         dm_out int *piStatus, dm_out char *pcRespOut, dm_in size_t uRespCap)
{
  bf613_http_cli_st *pstC = (bf613_http_cli_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_MEM_TAG_HTTP);
  struct sockaddr_in stAddr;
  size_t uBodyLen = strlen(pcBody);
  int iReqLen = 0;
  int iRc = DM_OK;

  CHECK(NULL != pstC);
  pstC->pcReq = (char *)dm_malloc_tag(uBodyLen + 512u, BF_MEM_TAG_HTTP);
  CHECK(NULL != pstC->pcReq);
  iReqLen = snprintf(pstC->pcReq, uBodyLen + 512u,
                     "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nAuthorization: Bearer %s\r\n"
                     "Content-Type: application/json\r\nContent-Length: %zu\r\n"
                     "Connection: close\r\n\r\n%s",
                     (unsigned)u16Port, pcTok, uBodyLen, pcBody);
  CHECK(iReqLen > 0);
  pstC->uReqLen = (size_t)iReqLen;
  CHECK_EQ(dm_tcp_init(dm_default_loop(), &pstC->stTcp), 0);
  CHECK_EQ(dm_timer_init(dm_default_loop(), &pstC->stTimer), 0);
  CHECK_EQ(dm_timer_start(&pstC->stTimer, cli__on_timeout, 5000u, 0u), 0);
  CHECK_EQ(dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr), 0);
  CHECK_EQ(dm_tcp_connect(&pstC->stConn, &pstC->stTcp, (const struct sockaddr *)&stAddr,
                          cli__on_connect),
           0);
  while (DM_TRUE != pstC->bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  {
    uint32 u32Guard = 0u;
    while ((pstC->u32ClosePending > 0u) && (u32Guard < 1024u))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      u32Guard++;
    }
    CHECK_EQ(pstC->u32ClosePending, 0u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  iRc = pstC->iErr;
  if (NULL != piStatus)
  {
    *piStatus = pstC->iHttpStatus;
  }
  if ((NULL != pcRespOut) && (uRespCap > 0u))
  {
    size_t uCopy = (pstC->uBodyLen < (uRespCap - 1u)) ? pstC->uBodyLen : (uRespCap - 1u);
    memcpy(pcRespOut, pstC->acBody, uCopy);
    pcRespOut[uCopy] = '\0';
  }
  dm_free_tag(pstC->pcReq);
  dm_free_tag(pstC);
  return iRc;
}

/* ========================================================================== */
/* 测试辅助与异步等待                                                          */
/* ========================================================================== */

typedef struct bf613_env
{
  int64 i64ProjID;
  int64 i64MgrBotID;
  int64 i64AnchorBotID;
  char acAnchorBotUID[BF_CHAT_UID_CAP];
  bool_t bAsyncDone;
  int iAsyncRc;
  int64 i64AsyncID;
  char acAsyncUID[BF_CHAT_UID_CAP];
} bf613_env_st;

static bf613_env_st g_stEnv;

static void make_temp_dir(const char *pcTag, char *pcOut, size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  size_t uI = 0u;
  uint8 au8Rand[4];

  memset(acTmp, 0, sizeof(acTmp));
  CHECK_EQ(dm_os_tmpdir(acTmp, &uLen), 0);
  for (uI = 0u; '\0' != acTmp[uI]; uI++)
  {
    if ('\\' == acTmp[uI])
    {
      acTmp[uI] = '/';
    }
  }
  memset(au8Rand, 0, sizeof(au8Rand));
  CHECK_EQ(dm_crypto_random(au8Rand, sizeof(au8Rand)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf613_w1b_%s_%u_%02x%02x%02x%02x", acTmp, pcTag,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  (void)dm_fs_rm_rf(pcOut);
  CHECK_EQ(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

static void wait_async(void)
{
  uint32 u32Guard = 0u;
  while ((DM_TRUE != g_stEnv.bAsyncDone) && (u32Guard < 4096u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    u32Guard++;
  }
  CHECK_EQ(g_stEnv.bAsyncDone, DM_TRUE);
}

static void on_proj_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstRes,
                            dm_io void *pvUser)
{
  (void)pvUser;
  g_stEnv.iAsyncRc = iRc;
  if ((DM_OK == iRc) && (NULL != pstRes))
  {
    g_stEnv.i64ProjID = pstRes->i64ID;
    g_stEnv.i64MgrBotID = pstRes->i64ManagerBotID;
  }
  g_stEnv.bAsyncDone = DM_TRUE;
}

static void on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                           dm_io void *pvUser)
{
  (void)pvUser;
  g_stEnv.iAsyncRc = iRc;
  if ((DM_OK == iRc) && (NULL != pstOut))
  {
    g_stEnv.i64AsyncID = pstOut->i64BotID;
    bf_str_copy(g_stEnv.acAsyncUID, sizeof(g_stEnv.acAsyncUID), pstOut->acBotUID);
  }
  g_stEnv.bAsyncDone = DM_TRUE;
}

static uint32 hook_worker_retire_stop(dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)pvUser;
  return bf_acp_stop_bot_slots(i64BotID);
}

static bool_t hook_is_manager_bot(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)pvUser;
  return ((i64ProjID == g_stEnv.i64ProjID) && (i64BotID == g_stEnv.i64MgrBotID)) ? DM_TRUE
                                                                                 : DM_FALSE;
}

static int dispatch_json(dm_in uint32 u32Role, dm_in uint32 u32LinkID, dm_in const char *pcJson,
                         dm_out bf_api_rpc_resp_st *pstResp)
{
  return bf_api_local_rpc_dispatch(u32Role, 0u, u32LinkID, pcJson, strlen(pcJson), pstResp);
}

/* ========================================================================== */
/* Case 1: gate_token_revoke_by_bot 零宽限期硬吊销                              */
/* ========================================================================== */

static void test_gate_token_revoke_by_bot(void)
{
  char acTokA1[128];
  char acTokA2[128];
  char acTokB[128];
  bf_sec_token_info_st stInfo;

  CHECK_EQ(gate_token_revoke_by_bot(0), 0u);
  CHECK_EQ(gate_token_revoke_by_bot(-5), 0u);

  CHECK_EQ(gate_token_issue(1, 501, acTokA1, sizeof(acTokA1)), DM_OK);
  CHECK_EQ(gate_token_issue(1, 501, acTokA2, sizeof(acTokA2)), DM_OK);
  CHECK_EQ(gate_token_issue(1, 502, acTokB, sizeof(acTokB)), DM_OK);

  CHECK_EQ(gate_token_verify(acTokA1, &stInfo), DM_OK);
  CHECK_EQ(stInfo.i64BotID, 501);
  CHECK_EQ(gate_token_verify(acTokA2, &stInfo), DM_OK);
  CHECK_EQ(gate_token_verify(acTokB, &stInfo), DM_OK);

  /* 按 BotID 零宽限期吊销：立即全部失效（无 60s 宽限），兄弟 Bot 令牌保持有效 */
  CHECK_EQ(gate_token_revoke_by_bot(501), 2u);
  CHECK_EQ(gate_token_verify(acTokA1, NULL), BF_SEC_E_BAD_TOKEN);
  CHECK_EQ(gate_token_verify(acTokA2, NULL), BF_SEC_E_BAD_TOKEN);
  CHECK_EQ(gate_token_verify(acTokB, &stInfo), DM_OK);
  CHECK_EQ(stInfo.i64BotID, 502);

  /* 重复吊销幂等返回 0，并清理兄弟 Bot 令牌 */
  CHECK_EQ(gate_token_revoke_by_bot(501), 0u);
  CHECK_EQ(gate_token_revoke_by_bot(502), 1u);
  CHECK_EQ(gate_token_verify(acTokB, NULL), BF_SEC_E_BAD_TOKEN);
}

/* ========================================================================== */
/* Case 2: bf_acp_stop_bot_slots 共享复用进程不误杀母岗                         */
/* ========================================================================== */

static void test_acp_stop_bot_slots_shared_mux(void)
{
  bf_acp_proc_st *pstProc = &g_stAcpMgr.astProcs[0];
  bf_acp_slot_st *pstParent = &g_stAcpMgr.astSlots[0];
  bf_acp_slot_st *pstWorker = &g_stAcpMgr.astSlots[1];
  char acWorkerTok[128];

  CHECK_EQ(gate_token_issue(1, 620, acWorkerTok, sizeof(acWorkerTok)), DM_OK);

  memset(pstProc, 0, sizeof(*pstProc));
  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = 1u;
  pstProc->u32Gen = 1u;
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->hProc = BF_PROC_H_INVALID;
  pstProc->bSharedMux = DM_TRUE;
  pstProc->bRealProc = DM_FALSE;
  pstProc->u32AttachedSlots = 2u;
  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "agy");

  memset(pstParent, 0, sizeof(*pstParent));
  pstParent->bUsed = DM_TRUE;
  pstParent->u32SlotID = 1u;
  pstParent->u32Gen = 1u;
  pstParent->u32ProcID = 1u;
  pstParent->u32ProcGen = 1u;
  pstParent->eState = BF_ACP_ST_READY;
  pstParent->bSharedMux = DM_TRUE;
  pstParent->i64ProjID = 1;
  pstParent->i64BotID = 610;
  pstParent->i64ConvID = 6101;
  bf_str_copy(pstParent->acVendor, sizeof(pstParent->acVendor), "agy");
  bf_str_copy(pstParent->acNativeSessID, sizeof(pstParent->acNativeSessID), "sess-parent-610");

  memset(pstWorker, 0, sizeof(*pstWorker));
  pstWorker->bUsed = DM_TRUE;
  pstWorker->u32SlotID = 2u;
  pstWorker->u32Gen = 1u;
  pstWorker->u32ProcID = 1u;
  pstWorker->u32ProcGen = 1u;
  pstWorker->eState = BF_ACP_ST_READY;
  pstWorker->bSharedMux = DM_TRUE;
  pstWorker->i64ProjID = 1;
  pstWorker->i64BotID = 620;
  pstWorker->i64ConvID = 6201;
  bf_str_copy(pstWorker->acVendor, sizeof(pstWorker->acVendor), "agy");
  bf_str_copy(pstWorker->acNativeSessID, sizeof(pstWorker->acNativeSessID), "sess-worker-620");
  bf_str_copy(pstWorker->acMcpToken, sizeof(pstWorker->acMcpToken), acWorkerTok);

  /* 仅停分身 620 的槽位：母岗 610 与共享进程保持 READY */
  CHECK_EQ(bf_acp_stop_bot_slots(620), 1u);
  CHECK_EQ(pstWorker->bUsed, DM_FALSE);
  CHECK_EQ(pstParent->bUsed, DM_TRUE);
  CHECK_EQ(pstParent->eState, BF_ACP_ST_READY);
  CHECK_EQ(pstProc->bUsed, DM_TRUE);
  CHECK_EQ(pstProc->eState, BF_ACP_ST_READY);
  CHECK_EQ(pstProc->u32AttachedSlots, 1u);
  CHECK_EQ(bf_acp_stop_bot_slots(620), 0u);

  /* 清理测试母岗槽位与共享进程 */
  (void)bf_acp_stop_bot_slots(610);
  memset(pstProc, 0, sizeof(*pstProc));
  (void)gate_token_revoke_by_bot(620);
}

/* ========================================================================== */
/* Case 3: 184 RPC 元数据、append_bot 新字段与 remote_host_stop_only 权限门禁   */
/* ========================================================================== */

static void test_rpc_meta_append_and_gates(void)
{
  const bf_rpc_meta_st *pstM = NULL;
  bf_chat_bot_st stBot;
  bf_jbuf_st stB;
  bf_api_rpc_resp_st stResp;
  dm_json_doc_t *pstDoc = NULL;
  int iErr = DM_OK;

  CHECK_EQ(bf_api_local_rpc_count(), BF_RPC_COUNT);
  CHECK_EQ(BF_RPC_COUNT, 188u);

  pstM = bf_api_local_rpc_find(BF_RPC_CHAT_BOT_RETIRED_LIST);
  CHECK(NULL != pstM);
  CHECK_EQ(pstM->bPrimaryOnly, DM_FALSE);
  CHECK(0u != (pstM->u32RolesMask & DM_ROLE_MOBILE));

  pstM = bf_api_local_rpc_find(BF_RPC_CHAT_BOT_WORKER_SPAWN);
  CHECK(NULL != pstM);
  CHECK_EQ(pstM->bPrimaryOnly, DM_TRUE);
  CHECK(0u != (pstM->u32RolesMask & DM_ROLE_MOBILE));

  pstM = bf_api_local_rpc_find(BF_RPC_CHAT_BOT_WORKER_RETIRE);
  CHECK(NULL != pstM);
  CHECK_EQ(pstM->bPrimaryOnly, DM_FALSE);
  CHECK(0u != (pstM->u32RolesMask & DM_ROLE_PEER));
  CHECK(0u != (pstM->u32RolesMask & DM_ROLE_MOBILE));

  pstM = bf_api_local_rpc_find(BF_RPC_CHAT_BOT_WORKER_WAKE);
  CHECK(NULL != pstM);
  CHECK_EQ(pstM->bPrimaryOnly, DM_TRUE);
  CHECK(0u != (pstM->u32RolesMask & DM_ROLE_MOBILE));

  /* bf__chat_append_bot 必须透传 4 个新字段 */
  memset(&stBot, 0, sizeof(stBot));
  stBot.i64ID = 42;
  stBot.i64ParentBotID = 7;
  bf_str_copy(stBot.acBotUID, sizeof(stBot.acBotUID), "uid-w-42");
  bf_str_copy(stBot.acParentBotUID, sizeof(stBot.acParentBotUID), "uid-p-7");
  stBot.bEphemeral = DM_TRUE;
  stBot.i64RetiredMs = 1766052000123LL;
  bf__jbuf_init(&stB, 256u);
  bf__chat_append_bot(&stB, &stBot);
  pstDoc = dm_json_read(stB.pcBuf, stB.uLen, 4096u, &iErr);
  CHECK(NULL != pstDoc);
  CHECK_EQ(dm_json_int(dm_json_doc_root(pstDoc), "/parent_bot_id", 0), 7);
  CHECK(0 == strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/parent_bot_uid", ""), "uid-p-7"));
  CHECK_EQ(dm_json_bool(dm_json_doc_root(pstDoc), "/ephemeral", DM_FALSE), DM_TRUE);
  CHECK_EQ(dm_json_int(dm_json_doc_root(pstDoc), "/retired_ms", 0), 1766052000123LL);
  dm_json_doc_free(pstDoc);
  bf__jbuf_fini(&stB);

  /* P2-3: 非 PEER 角色携带 remote_host_stop_only=true 必须硬拒 DM_PERM */
  CHECK_EQ(dispatch_json(DM_ROLE_UI, BF_RPC_CHAT_BOT_WORKER_RETIRE,
                         "{\"bot_id\":1,\"remote_host_stop_only\":true}", &stResp),
           DM_PERM);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK_EQ(dispatch_json(DM_ROLE_CLI, BF_RPC_CHAT_BOT_WORKER_RETIRE,
                         "{\"bot_id\":1,\"remote_host_stop_only\":true}", &stResp),
           DM_PERM);
  bf_api_local_rpc_resp_free(&stResp);
  /* BF-693: DM_ROLE_MOBILE now allowed on 5934 worker.spawn (empty params hits DM_INVALID, not
   * DM_PERM) */
  CHECK_EQ(dispatch_json(DM_ROLE_MOBILE, BF_RPC_CHAT_BOT_WORKER_SPAWN, "{}", &stResp), DM_INVALID);
  bf_api_local_rpc_resp_free(&stResp);
}

/* ========================================================================== */
/* Case 4: RPC 5933..5936 与 MCP 41 工具端到端闭环                              */
/* ========================================================================== */

static void test_rpc_and_mcp_worker_e2e(void)
{
  bf_api_rpc_resp_st stResp;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iErr = DM_OK;
  char acReq[512];
  char acResp[60000];
  char acTokMgr[128];
  char acTokNormal[128];
  char acWorkerUID[BF_CHAT_UID_CAP];
  int64 i64WorkerID = 0;
  bf_api_mcp_opt_st stMcpOpt;
  uint16 u16Port = 0u;
  int iTry = 0;
  int iRc = DM_FAILD;
  int iStatus = 0;

  /* 1. RPC 5934 spawn */
  (void)snprintf(acReq, sizeof(acReq), "{\"parent_bot_id\":%lld,\"label\":\"core-w1b-2\"}",
                 (long long)g_stEnv.i64AnchorBotID);
  CHECK_EQ(dispatch_json(DM_ROLE_UI, BF_RPC_CHAT_BOT_WORKER_SPAWN, acReq, &stResp), DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 16384u, &iErr);
  CHECK(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  i64WorkerID = dm_json_int(pstRoot, "/bot_id", 0);
  CHECK(i64WorkerID > 0);
  bf_str_copy(acWorkerUID, sizeof(acWorkerUID), dm_json_str(pstRoot, "/bot_uid", ""));
  CHECK('\0' != acWorkerUID[0]);
  CHECK_EQ(dm_json_bool(pstRoot, "/bot/ephemeral", DM_FALSE), DM_TRUE);
  CHECK_EQ(dm_json_int(pstRoot, "/bot/parent_bot_id", 0), g_stEnv.i64AnchorBotID);
  CHECK_EQ(dm_json_u64(pstRoot, "/active_worker_count", 0u), 1u);
  CHECK_EQ(dm_json_u64(pstRoot, "/quota_max", 0u), BF_CHAT_WORKER_MAX_ACTIVE_PER_PROJ);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  /* 2. RPC 5935 retire + 幂等二次 retire */
  (void)snprintf(acReq, sizeof(acReq), "{\"bot_id\":%lld,\"reason\":\"unit_test\"}",
                 (long long)i64WorkerID);
  CHECK_EQ(dispatch_json(DM_ROLE_UI, BF_RPC_CHAT_BOT_WORKER_RETIRE, acReq, &stResp), DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 8192u, &iErr);
  CHECK(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  CHECK_EQ(dm_json_bool(pstRoot, "/ok", DM_FALSE), DM_TRUE);
  CHECK_EQ(dm_json_bool(pstRoot, "/already_retired", DM_TRUE), DM_FALSE);
  CHECK(dm_json_int(pstRoot, "/retired_ms", 0) > 0);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(dispatch_json(DM_ROLE_UI, BF_RPC_CHAT_BOT_WORKER_RETIRE, acReq, &stResp), DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 8192u, &iErr);
  CHECK(NULL != pstDoc);
  CHECK_EQ(dm_json_bool(dm_json_doc_root(pstDoc), "/already_retired", DM_FALSE), DM_TRUE);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  /* 3. RPC 5933 retired.list */
  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld,\"parent_bot_uid\":\"%s\",\"limit\":10}",
                 (long long)g_stEnv.i64ProjID, g_stEnv.acAnchorBotUID);
  CHECK_EQ(dispatch_json(DM_ROLE_MOBILE, BF_RPC_CHAT_BOT_RETIRED_LIST, acReq, &stResp), DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 16384u, &iErr);
  CHECK(NULL != pstDoc);
  CHECK_EQ(dm_json_u64(dm_json_doc_root(pstDoc), "/total", 0u), 1u);
  CHECK_EQ(dm_json_int(dm_json_doc_root(pstDoc), "/items/0/id", 0), i64WorkerID);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  /* 4. RPC 5936 wake */
  (void)snprintf(acReq, sizeof(acReq), "{\"bot_id\":%lld}", (long long)i64WorkerID);
  CHECK_EQ(dispatch_json(DM_ROLE_UI, BF_RPC_CHAT_BOT_WORKER_WAKE, acReq, &stResp), DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 16384u, &iErr);
  CHECK(NULL != pstDoc);
  CHECK_EQ(dm_json_bool(dm_json_doc_root(pstDoc), "/ok", DM_FALSE), DM_TRUE);
  CHECK_EQ(dm_json_int(dm_json_doc_root(pstDoc), "/bot/retired_ms", -1), 0);
  CHECK_EQ(dm_json_u64(dm_json_doc_root(pstDoc), "/active_worker_count", 0u), 1u);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  /* 5. PEER 角色调 remote_host_stop_only=true 经 L3 host_stop 成功 */
  (void)snprintf(acReq, sizeof(acReq), "{\"bot_uid\":\"%s\",\"remote_host_stop_only\":true}",
                 acWorkerUID);
  CHECK_EQ(dispatch_json(DM_ROLE_PEER, BF_RPC_CHAT_BOT_WORKER_RETIRE, acReq, &stResp), DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 8192u, &iErr);
  CHECK(NULL != pstDoc);
  CHECK_EQ(dm_json_bool(dm_json_doc_root(pstDoc), "/remote_host_stopped", DM_FALSE), DM_TRUE);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  /* 6. 启动本地 MCP 服务验证 41 工具与非截断 inputSchema（P2-1）及权限门禁 */
  CHECK_EQ(gate_token_issue(g_stEnv.i64ProjID, g_stEnv.i64MgrBotID, acTokMgr, sizeof(acTokMgr)),
           DM_OK);
  CHECK_EQ(
      gate_token_issue(g_stEnv.i64ProjID, g_stEnv.i64AnchorBotID, acTokNormal, sizeof(acTokNormal)),
      DM_OK);

  for (iTry = 0; iTry < 16; iTry++)
  {
    u16Port = (uint16)(29000u + (uint16)((dm_hrtime() + (uint64)iTry * 23ull) % 10000ull));
    memset(&stMcpOpt, 0, sizeof(stMcpOpt));
    stMcpOpt.u16Port = u16Port;
    stMcpOpt.u32RateLimitPerSec = 60u;
    stMcpOpt.pfIsManagerBot = hook_is_manager_bot;
    iRc = bf_api_mcp_start(&stMcpOpt);
    if (DM_OK == iRc)
    {
      break;
    }
  }
  CHECK_EQ(iRc, DM_OK);

  CHECK_EQ(mcp_http_post(u16Port, acTokMgr,
                         "{\"jsonrpc\":\"2.0\",\"id\":6130,\"method\":\"tools/list\"}", &iStatus,
                         acResp, sizeof(acResp)),
           DM_OK);
  CHECK_EQ(iStatus, 200);
  pstDoc = dm_json_read(acResp, strlen(acResp), 65536u, &iErr);
  CHECK(NULL != pstDoc);
  CHECK(NULL != strstr(acResp, "\"botflow_worker_spawn\""));
  CHECK(NULL != strstr(acResp, "\"botflow_worker_retire\""));
  CHECK(NULL != strstr(acResp, "\"parent_bot_uid\""));
  CHECK(NULL != strstr(acResp, "\"force_offline_retire\""));
  dm_json_doc_free(pstDoc);

  /* 非管理 Bot 调 spawn / retire 硬返 403 / -204003 */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":6131,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_worker_spawn\",\"arguments\":{"
                 "\"parent_bot_id\":%lld}}}",
                 (long long)g_stEnv.i64AnchorBotID);
  CHECK_EQ(mcp_http_post(u16Port, acTokNormal, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  CHECK_EQ(iStatus, 403);
  CHECK(NULL != strstr(acResp, "-204003"));

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":6132,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_worker_retire\",\"arguments\":{"
                 "\"bot_id\":%lld}}}",
                 (long long)i64WorkerID);
  CHECK_EQ(mcp_http_post(u16Port, acTokNormal, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  CHECK_EQ(iStatus, 403);
  CHECK(NULL != strstr(acResp, "-204003"));

  /* 管理 Bot 缺参硬返 400 / -204002 */
  CHECK_EQ(mcp_http_post(u16Port, acTokMgr,
                         "{\"jsonrpc\":\"2.0\",\"id\":6133,\"method\":\"tools/call\","
                         "\"params\":{\"name\":\"botflow_worker_spawn\",\"arguments\":{}}}",
                         &iStatus, acResp, sizeof(acResp)),
           DM_OK);
  CHECK_EQ(iStatus, 400);
  CHECK(NULL != strstr(acResp, "-204002"));

  /* 管理 Bot MCP 派生 + 收缩完整闭环 */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":6134,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_worker_spawn\",\"arguments\":{"
                 "\"parent_bot_id\":%lld,\"label\":\"mcp-w1b\"}}}",
                 (long long)g_stEnv.i64AnchorBotID);
  CHECK_EQ(mcp_http_post(u16Port, acTokMgr, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  CHECK_EQ(iStatus, 200);
  CHECK(NULL != strstr(acResp, "mcp-w1b"));
  CHECK(NULL != strstr(acResp, "\\\"ephemeral\\\":true"));

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"jsonrpc\":\"2.0\",\"id\":6135,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_worker_retire\",\"arguments\":{"
                 "\"bot_id\":%lld,\"reason\":\"mcp_done\"}}}",
                 (long long)i64WorkerID);
  CHECK_EQ(mcp_http_post(u16Port, acTokMgr, acReq, &iStatus, acResp, sizeof(acResp)), DM_OK);
  CHECK_EQ(iStatus, 200);
  CHECK(NULL != strstr(acResp, "\\\"ok\\\":true"));

  bf_api_mcp_stop();
}

int main(void)
{
  char acDir[512];
  char acDbPath[576];
  bf_biz_workspace_hooks_st stWs;
  bf_biz_chat_hooks_st stChat;
  bf_api_local_rpc_opt_st stRpc;
  bf_api_acp_hooks_st stAcp;
  bf_ws_proj_create_req_st stPR;
  bf_chat_bot_create_in_st stBR;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  make_temp_dir("main", acDir, sizeof(acDir));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/bf613.db", acDir);

  CHECK_EQ(dm_link_init(), DM_OK);
  CHECK_EQ(dm_db_open(acDbPath), DM_OK);
  CHECK_EQ(bf_svc_proc_init(NULL), DM_OK);
  CHECK_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  CHECK_EQ(bf_svc_push_init(NULL), DM_OK);
  CHECK_EQ(bf_svc_sync_init(
               &(bf_svc_sync_opt_st){.pcLocalDeviceID = "dev-win-w1b", .u32DebounceMs = 50u}),
           DM_OK);
  CHECK_EQ(bf_svc_sec_init(&(bf_svc_sec_hooks_st){.pcDataDir = acDir, .bIsolatedSecrets = DM_TRUE}),
           DM_OK);
  CHECK_EQ(bf_svc_usage_init(NULL), DM_OK);
  CHECK_EQ(bf_svc_blob_init(&(bf_svc_blob_opt_st){.pcDataDir = acDir}), DM_OK);

  memset(&stWs, 0, sizeof(stWs));
  stWs.pcLocalDeviceID = "dev-win-w1b";
  stWs.pcLocalOs = dm_os_platform_tag();
  stWs.pcBackupDir = acDir;
  bf_ws_wire_default_hooks(&stWs);
  CHECK_EQ(bf_biz_workspace_init(&stWs), DM_OK);

  memset(&stChat, 0, sizeof(stChat));
  stChat.pcLocalDeviceID = "dev-win-w1b";
  stChat.pfOnWorkerRetireStop = hook_worker_retire_stop;
  bf_chat_wire_default_hooks(&stChat);
  CHECK_EQ(bf_biz_chat_init(&stChat), DM_OK);

  memset(&stAcp, 0, sizeof(stAcp));
  stAcp.pcDataDir = acDir;
  CHECK_EQ(bf_api_acp_init(&stAcp), DM_OK);

  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.pcLocalDeviceID = "dev-win-w1b";
  stRpc.pcDataDir = acDir;
  CHECK_EQ(bf_api_local_rpc_init(&stRpc), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 创建项目 + 常驻母岗 */
  memset(&g_stEnv, 0, sizeof(g_stEnv));
  memset(&stPR, 0, sizeof(stPR));
  stPR.pcName = "BF613Proj";
  g_stEnv.bAsyncDone = DM_FALSE;
  CHECK_EQ(bf_ws_proj_create(&stPR, on_proj_created, NULL), DM_OK);
  wait_async();
  CHECK_EQ(g_stEnv.iAsyncRc, DM_OK);
  CHECK(g_stEnv.i64ProjID > 0);

  memset(&stBR, 0, sizeof(stBR));
  stBR.i64ProjID = g_stEnv.i64ProjID;
  stBR.pcName = "AnchorDev";
  stBR.pcRole = "core";
  g_stEnv.bAsyncDone = DM_FALSE;
  CHECK_EQ(bf_chat_bot_create(&stBR, on_bot_created, NULL), DM_OK);
  wait_async();
  CHECK_EQ(g_stEnv.iAsyncRc, DM_OK);
  g_stEnv.i64AnchorBotID = g_stEnv.i64AsyncID;
  bf_str_copy(g_stEnv.acAnchorBotUID, sizeof(g_stEnv.acAnchorBotUID), g_stEnv.acAsyncUID);

  test_gate_token_revoke_by_bot();
  test_acp_stop_bot_slots_shared_mux();
  test_rpc_meta_append_and_gates();
  test_rpc_and_mcp_worker_e2e();

  bf_api_local_rpc_fini();
  bf_api_acp_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_blob_fini();
  bf_svc_usage_fini();
  bf_svc_sec_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  bf_svc_proc_fini();
  dm_link_fini();
  dm_db_close();
  {
    int iD = 0;
    for (iD = 0; iD < 16; iD++)
    {
      if (0 == dm_run(dm_default_loop(), DM_RUN_NOWAIT))
      {
        break;
      }
      dm_sleep(5u);
    }
    for (iD = 0; iD < 8; iD++)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
    }
  }
  (void)dm_fs_rm_rf(acDir);
  CHECK_EQ(dm_loop_close(dm_default_loop()), 0);
  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
  }
  CHECK_EQ(dm_mem_leaked_bytes(), 0u);
  (void)printf("[PASS] test_bf613_worker_mcp_rpc\n");
  return 0;
}
