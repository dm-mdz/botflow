/**
 ******************************************************************************
 * @file    test_wave2_rpc.c
 * @brief   Phase 3 Wave 2 端到端 C11 回归测试：
 *          1. W1 加固回归：预览令牌 symlink 逃逸拦截、catalog CLI 覆盖并发/重置；
 *          2. P0-6 & P1-3：chat.export 无 dst_path 返回 payload_json；chat.import 支持
 *             /data 子对象（v2.1 格式）与 /payload_json，幂等去重并回填 7 实体计数；
 *          3. P0-14 & P1-5：oplog_pull / todo_proxy / reconcile；
 *             AuthKey 登录 / logout）+ dev.sync.oplog_pull / todo_proxy / turn.reconcile；
 *          4. P0-13：CUA stream_start/stream_stop/capture + permission_denied 降级，
 *             浏览器 CDP & Autofill 双向桥接挂起与 bridge_reply 唤醒；
 *          5. 20 MiB+ 流式 POST /file/upload（21 MiB 真实环回 TCP 传输，X-BotFlow-Token
 *             鉴权，文件名穿越净化）+ GET /file/<token>?thumb=1（图片缩略图 + 视频不转码）。
 ******************************************************************************
 */

#include "api/agent_acp/bf_api_acp.h"
#include "../../common/bf_test_rpc_sync.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/usage/bf_svc_catalog.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
extern int bf_svc_push_sub_add(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32TopicMask);
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <io.h>
#include <process.h>
typedef SOCKET bf_sock_t;
#define BF_INVALID_SOCK INVALID_SOCKET
#define bf_close_sock(s) closesocket(s)
#define bf_sleep_ms(ms) Sleep((DWORD)(ms))
#define bf_getpid() ((int)_getpid())
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int bf_sock_t;
#define BF_INVALID_SOCK (-1)
#define bf_close_sock(s) close(s)
#define bf_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
#define bf_getpid() ((int)getpid())
#endif
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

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
/* 工具与事件捕获                                                              */
/* ========================================================================== */

static void drain_loop(void)
{
  int iI = 0;
  for (iI = 0; iI < 6; iI++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static void pump_loop_ms(uint32 u32Ms)
{
  uint64 u64End = dm_hrtime() + ((uint64)u32Ms * 1000000ULL);
  while (dm_hrtime() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf_sleep_ms(2u);
  }
}

typedef struct push_cap
{
  uint32 u32CuaFrameCount;
  uint32 u32CuaPermDeniedCount;
  uint32 u32CuaUnsupportedCount;
  uint32 u32BrowserCdpReqCount;
  uint32 u32BrowserAutofillReqCount;
  uint32 u32SecretLeakCount;
  char acLastCdpReqID[64];
  char acLastCdpMethod[64];
  char acLastCdpUrl[256];
  char acLastAutofillReqID[64];
  char acLastPayload[2048];
} push_cap_st;

static push_cap_st g_stPush;       /* bf_svc_push 2048 槽重放环订阅捕获（审计零泄漏） */
static push_cap_st g_stShellWsCap; /* DM_ROLE_SHELL 定向 WS 捕获 */
static push_cap_st g_stUiWsCap;    /* DM_ROLE_UI 定向 WS 捕获 */

static void parse_cap_payload(dm_io push_cap_st *pstCap, dm_in const char *pcJson,
                              dm_in size_t uLen, dm_in bool_t bWrappedInWsEnv)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;

  if ((NULL == pstCap) || (NULL == pcJson) || (0u == uLen))
    return;
  if (NULL != strstr(pcJson, "SuperSecretPwd!99"))
  {
    pstCap->u32SecretLeakCount++;
  }
  pstDoc = dm_json_read(pcJson, uLen, 1048576u, &iErr);
  if (NULL != pstDoc)
  {
    const dm_json_val_t *pstRoot = dm_json_doc_root(pstDoc);
    const char *pcKind =
        dm_json_str(pstRoot, (DM_TRUE == bWrappedInWsEnv) ? "/payload/kind" : "/kind", "");
    const char *pcStatus =
        dm_json_str(pstRoot, (DM_TRUE == bWrappedInWsEnv) ? "/payload/status" : "/status", "");
    const char *pcReqID =
        dm_json_str(pstRoot, (DM_TRUE == bWrappedInWsEnv) ? "/payload/req_id" : "/req_id", "");
    if (0 == strcmp(pcKind, "cua_frame"))
    {
      pstCap->u32CuaFrameCount++;
    }
    else if ((0 == strcmp(pcKind, "cua_state")) && (0 == strcmp(pcStatus, "permission_denied")))
    {
      pstCap->u32CuaPermDeniedCount++;
    }
    else if ((0 == strcmp(pcKind, "cua_state")) && (0 == strcmp(pcStatus, "unsupported")))
    {
      pstCap->u32CuaUnsupportedCount++;
    }
    else if (0 == strcmp(pcKind, "browser_cdp_req"))
    {
      const char *pcMethod =
          dm_json_str(pstRoot, (DM_TRUE == bWrappedInWsEnv) ? "/payload/method" : "/method", "");
      const char *pcUrl = dm_json_str(
          pstRoot, (DM_TRUE == bWrappedInWsEnv) ? "/payload/params/url" : "/params/url", "");
      pstCap->u32BrowserCdpReqCount++;
      (void)snprintf(pstCap->acLastCdpReqID, sizeof(pstCap->acLastCdpReqID), "%s", pcReqID);
      (void)snprintf(pstCap->acLastCdpMethod, sizeof(pstCap->acLastCdpMethod), "%s", pcMethod);
      (void)snprintf(pstCap->acLastCdpUrl, sizeof(pstCap->acLastCdpUrl), "%s", pcUrl);
    }
    else if (0 == strcmp(pcKind, "browser_autofill_req"))
    {
      pstCap->u32BrowserAutofillReqCount++;
      (void)snprintf(pstCap->acLastAutofillReqID, sizeof(pstCap->acLastAutofillReqID), "%s",
                     pcReqID);
    }
    dm_json_doc_free(pstDoc);
  }
}

static void on_role_ws_capture(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcFrame,
                               dm_in size_t uLen, dm_in bool_t bClosed, dm_io void *pvUser)
{
  push_cap_st *pstCap = (push_cap_st *)pvUser;
  (void)u64ConnID;
  (void)bClosed;
  parse_cap_payload(pstCap, pcFrame, uLen, DM_TRUE);
}

static int on_test_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                             dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)u64ConnID;
  (void)pvUser;
  if ((BF_TOPIC_TOOL_STATE != u16TopicID) || (NULL == pvJson) || (0u == u32Len))
    return DM_OK;
  parse_cap_payload(&g_stPush, (const char *)pvJson, (size_t)u32Len, DM_FALSE);
  return DM_OK;
}

/* 同步等待单次 RPC 派发 */
typedef struct rpc_wait
{
  bool_t bDone;
  int iRc;
  bf_api_rpc_resp_st stResp;
} rpc_wait_st;

static void on_rpc_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                        dm_io void *pvUser)
{
  rpc_wait_st *pstW = (rpc_wait_st *)pvUser;
  pstW->iRc = iRc;
  if ((NULL != pcRespJson) && (uRespLen > 0u))
  {
    pstW->stResp.pcJson = (char *)dm_malloc_tag(uRespLen + 1u, BF_RPC_MEM_TAG);
    if (NULL != pstW->stResp.pcJson)
    {
      memcpy(pstW->stResp.pcJson, pcRespJson, uRespLen);
      pstW->stResp.pcJson[uRespLen] = '\0';
      pstW->stResp.uLen = uRespLen;
    }
  }
  pstW->bDone = DM_TRUE;
}

static int dispatch_sync(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                         dm_in const char *pcJson, dm_out bf_api_rpc_resp_st *pstRespOut)
{
  memset(pstRespOut, 0, sizeof(*pstRespOut));
  return bf_api_local_rpc_dispatch(u32Role, u8Flags, u32LinkID, pcJson, strlen(pcJson), pstRespOut);
}

static int on_sync_flush_db(dm_io dm_db_st *pstDb, dm_io void *pvArg)
{
  int *piRc = (int *)pvArg;
  *piRc = sync_flush_now(pstDb, "dev_peer_1");
  return *piRc;
}

typedef struct w1a_disp_probe
{
  uint32 u32Calls;
  int64 i64LastTurnID;
  int64 i64LastConvID;
  int64 i64LastBotID;
  char acLastPrompt[256];
} w1a_disp_probe_st;

/* The hook stays installed across later cases, beyond the continue test's scope. */
static w1a_disp_probe_st g_stDispatchProbe;

static void w1a_on_dispatch_probe(dm_in const bf_chat_dispatch_out_st *pstDisp, dm_io void *pvUser)
{
  w1a_disp_probe_st *pstP = &g_stDispatchProbe;
  (void)pvUser;
  if (NULL == pstDisp)
  {
    return;
  }
  pstP->u32Calls++;
  pstP->i64LastTurnID = pstDisp->i64TurnID;
  pstP->i64LastConvID = pstDisp->i64ConvID;
  pstP->i64LastBotID = pstDisp->i64BotID;
  (void)snprintf(pstP->acLastPrompt, sizeof(pstP->acLastPrompt), "%s",
                 (NULL != pstDisp->pcMergedPrompt) ? pstDisp->pcMergedPrompt : "");
}

typedef struct w1a_turn_st_probe
{
  int64 i64TurnID;
  char acStatus[32];
  bool_t bDone;
} w1a_turn_st_probe_st;

static int w1a_query_turn_status_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  w1a_turn_st_probe_st *pstP = (w1a_turn_st_probe_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(pstDb, "SELECT status FROM chat_turn WHERE id=?1;", &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstP->i64TurnID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      (void)snprintf(pstP->acStatus, sizeof(pstP->acStatus), "%s", dm_db_col_text(pstStmt, 0));
    }
    dm_db_finalize(pstStmt);
  }
  return DM_OK;
}

static void w1a_query_turn_status_done(dm_in int iRc, dm_io void *pvUser)
{
  w1a_turn_st_probe_st *pstP = (w1a_turn_st_probe_st *)pvUser;
  (void)iRc;
  pstP->bDone = DM_TRUE;
}

typedef struct w1a_chat_op_wait
{
  bool_t bDone;
  int iRc;
  int64 i64ID;
  int64 i64TurnID;
  bf_queue_state_en eQState;
} w1a_chat_op_wait_st;

static void w1a_on_msg_send(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut,
                            dm_io void *pvUser)
{
  w1a_chat_op_wait_st *pstW = (w1a_chat_op_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->i64ID = pstOut->i64MsgID;
    pstW->i64TurnID = pstOut->i64TurnID;
    pstW->eQState = pstOut->eQueueState;
  }
  pstW->bDone = DM_TRUE;
}

static void w1a_on_dispatch_cb(dm_in int iRc, dm_in const bf_chat_dispatch_out_st *pstOut,
                               dm_io void *pvUser)
{
  w1a_chat_op_wait_st *pstW = (w1a_chat_op_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->i64TurnID = pstOut->i64TurnID;
  }
  pstW->bDone = DM_TRUE;
}

static void w1a_on_turn_finish_cb(dm_in int iRc, dm_in int64 i64MsgID, dm_in const char *pcUid,
                                  dm_io void *pvUser)
{
  w1a_chat_op_wait_st *pstW = (w1a_chat_op_wait_st *)pvUser;
  (void)pcUid;
  pstW->iRc = iRc;
  pstW->i64ID = i64MsgID;
  pstW->bDone = DM_TRUE;
}

static void w1a_on_rc_cb(dm_in int iRc, dm_io void *pvUser)
{
  w1a_chat_op_wait_st *pstW = (w1a_chat_op_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->bDone = DM_TRUE;
}

static void on_sync_flush_done(dm_in int iRc, dm_io void *pvArg)
{
  (void)iRc;
  (void)pvArg;
}

static int64 json_i64(dm_in const char *pcJson, dm_in size_t uLen, dm_in const char *pcPtr,
                      dm_in int64 i64Def)
{
  int iErr = DM_OK;
  int64 i64V = i64Def;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, uLen, 4u * 1024u * 1024u, &iErr);
  if (NULL != pstDoc)
  {
    i64V = dm_json_int(dm_json_doc_root(pstDoc), pcPtr, i64Def);
    dm_json_doc_free(pstDoc);
  }
  return i64V;
}

static bool_t json_str_copy(dm_in const char *pcJson, dm_in size_t uLen, dm_in const char *pcPtr,
                            dm_out char *pcOut, dm_in size_t uCap)
{
  int iErr = DM_OK;
  bool_t bOk = DM_FALSE;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, uLen, 4u * 1024u * 1024u, &iErr);
  if ((NULL != pcOut) && (uCap > 0u))
    pcOut[0] = '\0';
  if (NULL != pstDoc)
  {
    const char *pcS = dm_json_str(dm_json_doc_root(pstDoc), pcPtr, NULL);
    if (NULL != pcS)
    {
      (void)snprintf(pcOut, uCap, "%s", pcS);
      bOk = DM_TRUE;
    }
    dm_json_doc_free(pstDoc);
  }
  return bOk;
}

/* ========================================================================== */
/* Mock CUA 执行回调（可切换正常截屏 / DM_PERM 缺屏幕录制权限）               */
/* ========================================================================== */

static uint32 g_u32CuaExecCalls = 0u;
static char g_acLastExecAction[32] = "";
static char g_acLastExecChan[32] = "";
static bool_t g_bLastExecNorm = DM_FALSE;
static double g_dLastExecNormX = 0.0;
static double g_dLastExecNormY = 0.0;
static double g_dLastExecNormToX = 0.0;
static double g_dLastExecNormToY = 0.0;
static int32 g_i32LastExecDx = 0;
static int32 g_i32LastExecDy = 0;
static uint32 g_u32LastExecMods = 0u;
static char g_acLastExecKey[64] = "";
static char g_acLastExecText[128] = "";

static int mock_cua_exec(dm_in const bf_tool_cua_action_req_st *pstReq, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL != pstReq)
  {
    (void)snprintf(g_acLastExecAction, sizeof(g_acLastExecAction), "%s",
                   (NULL != pstReq->pcAction) ? pstReq->pcAction : "");
    (void)snprintf(g_acLastExecChan, sizeof(g_acLastExecChan), "%s",
                   (NULL != pstReq->pcChannelKind) ? pstReq->pcChannelKind : "");
    g_bLastExecNorm = pstReq->bNormCoord;
    g_dLastExecNormX = pstReq->dNormX;
    g_dLastExecNormY = pstReq->dNormY;
    g_dLastExecNormToX = pstReq->dNormToX;
    g_dLastExecNormToY = pstReq->dNormToY;
    g_i32LastExecDx = pstReq->i32DeltaX;
    g_i32LastExecDy = pstReq->i32DeltaY;
    g_u32LastExecMods = pstReq->u32Modifiers;
    (void)snprintf(g_acLastExecKey, sizeof(g_acLastExecKey), "%s",
                   (NULL != pstReq->pcKey) ? pstReq->pcKey : "");
    (void)snprintf(g_acLastExecText, sizeof(g_acLastExecText), "%s",
                   (NULL != pstReq->pcText) ? pstReq->pcText : "");
  }
  g_u32CuaExecCalls++;
  return DM_OK;
}

static uint64 mock_cua_idle_ms(dm_io void *pvUser)
{
  (void)pvUser;
  return 60000ULL; /* 空闲 60s，允许接管 */
}

typedef struct usage_op_wait
{
  bool_t bDone;
  int iRc;
} usage_op_wait_st;

static void on_usage_op_done(dm_in int iRc, dm_io void *pvUser)
{
  usage_op_wait_st *pstOp = (usage_op_wait_st *)pvUser;
  pstOp->iRc = iRc;
  pstOp->bDone = DM_TRUE;
}

static void wait_usage_op(const usage_op_wait_st *pstOp)
{
  uint64 u64Deadline = dm_hrtime() + 5000000000ULL;
  while ((DM_FALSE == pstOp->bDone) && (dm_hrtime() < u64Deadline))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    if (DM_FALSE == pstOp->bDone)
      bf_sleep_ms(1u);
  }
  CHECK(DM_TRUE == pstOp->bDone);
}

/* 极简 1x1 合法 PNG（68 字节）供缩略图测试使用 */
static const uint8 g_au8TinyPng[] = {
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48,
    0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00,
    0x00, 0x90, 0x77, 0x53, 0xDE, 0x00, 0x00, 0x00, 0x0C, 0x49, 0x44, 0x41, 0x54, 0x08,
    0xD7, 0x63, 0xF8, 0xCF, 0xC0, 0x00, 0x00, 0x03, 0x01, 0x01, 0x00, 0x18, 0xDD, 0x8D,
    0xB0, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};

/* ========================================================================== */
/* Import/Export 桥接（与 main_hooks.c 同构）                                  */
/* ========================================================================== */

static int br_export_extra_db(dm_in dm_db_st *pstDb, dm_in bool_t bIncludeArchived,
                              dm_out char **ppcExtraJsonOut, dm_out char **ppcRedactedJsonOut,
                              dm_io void *pvUser)
{
  (void)pvUser;
  return bf_chat_export_extra_db(pstDb, bIncludeArchived, ppcExtraJsonOut, ppcRedactedJsonOut);
}

static int br_import_extra_db(dm_in dm_db_st *pstDb, dm_in const char *pcSourceTag,
                              dm_in const char *pcPayloadJson, dm_in size_t uPayloadLen,
                              dm_in const char *pcBackupPathOpt,
                              dm_out bf_ws_import_extra_counts_st *pstOut, dm_io void *pvUser)
{
  bf_chat_import_counts_st stCnt;
  int iRc = DM_OK;

  (void)pvUser;
  memset(&stCnt, 0, sizeof(stCnt));
  iRc = bf_chat_import_extra_db(pstDb, pcSourceTag, pcPayloadJson, uPayloadLen, pcBackupPathOpt,
                                &stCnt);
  if ((DM_OK == iRc) && (NULL != pstOut))
  {
    pstOut->u32Roles = stCnt.u32Roles;
    pstOut->u32Groups = stCnt.u32Groups;
    pstOut->u32Bots = stCnt.u32Bots;
    pstOut->u32Convs = stCnt.u32Convs;
    pstOut->u32Msgs = stCnt.u32Msgs;
    pstOut->u32Mems = stCnt.u32Mems;
    pstOut->u32SkippedDups = stCnt.u32SkippedDups;
  }
  return iRc;
}

/* ========================================================================== */
/* 环回 TCP HTTP 客户端线程（支持 21 MiB 真实流式上传 + GET 预览/缩略图）       */
/* ========================================================================== */

typedef struct tcp_http_job
{
  uint16 u16Port;
  const char *pcReqHeader;
  uint64 u64BodyBytes; /* 若 > 0，则按 64KB 块流式发送伪随机模式字节 */
  uint8 u8PatternSeed;
  int iHttpStatus;
  char acRespBuf[4096];
  size_t uRespLen;
  size_t uRespBodyOffset;
  uint8 *pu8RespBodyCopy;
  size_t uRespBodyLen;
  bool_t bDone;
  int iErr;
  char acExpectedSha256[DM_SHA256_HEX_SIZE];
} tcp_http_job_st;

static int send_all_fd(bf_sock_t tFd, const void *pvBuf, size_t uLen)
{
  const uint8 *pu8P = (const uint8 *)pvBuf;
  size_t uSent = 0u;
  while (uSent < uLen)
  {
#ifdef _WIN32
    int iChunk = ((uLen - uSent) > 65536u) ? 65536 : (int)(uLen - uSent);
    int ssN = send(tFd, (const char *)(pu8P + uSent), iChunk, 0);
#else
    ssize_t ssN = send(tFd, pu8P + uSent, uLen - uSent, 0);
#endif
    if (ssN <= 0)
      return -1;
    uSent += (size_t)ssN;
  }
  return 0;
}

static void *tcp_http_client_thread(void *pvArg)
{
  tcp_http_job_st *pstJ = (tcp_http_job_st *)pvArg;
  struct sockaddr_in stAddr;
  bf_sock_t iFd = BF_INVALID_SOCK;
  uint8 *pu8Chunk = NULL;

  iFd = socket(AF_INET, SOCK_STREAM, 0);
  if (BF_INVALID_SOCK == iFd)
  {
    pstJ->iErr = -1;
    pstJ->bDone = DM_TRUE;
    return NULL;
  }
  memset(&stAddr, 0, sizeof(stAddr));
  stAddr.sin_family = AF_INET;
  stAddr.sin_port = htons(pstJ->u16Port);
  (void)inet_pton(AF_INET, "127.0.0.1", &stAddr.sin_addr);
  if (0 != connect(iFd, (struct sockaddr *)&stAddr, sizeof(stAddr)))
  {
    bf_close_sock(iFd);
    pstJ->iErr = -2;
    pstJ->bDone = DM_TRUE;
    return NULL;
  }

  if (0 != send_all_fd(iFd, pstJ->pcReqHeader, strlen(pstJ->pcReqHeader)))
  {
    bf_close_sock(iFd);
    pstJ->iErr = -3;
    pstJ->bDone = DM_TRUE;
    return NULL;
  }

  if (pstJ->u64BodyBytes > 0u)
  {
    dm_sha256_ctx_t stSha;
    uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
    uint64 u64Rem = pstJ->u64BodyBytes;
    size_t uI = 0u;
    pu8Chunk = (uint8 *)malloc(65536u);
    if (NULL == pu8Chunk)
    {
      bf_close_sock(iFd);
      pstJ->iErr = -4;
      pstJ->bDone = DM_TRUE;
      return NULL;
    }
    for (uI = 0u; uI < 65536u; uI++)
    {
      pu8Chunk[uI] = (uint8)((uI * 31u + pstJ->u8PatternSeed) & 0xFFu);
    }
    dm_sha256_init(&stSha);
    while (u64Rem > 0u)
    {
      size_t uNow = (u64Rem > 65536u) ? 65536u : (size_t)u64Rem;
      dm_sha256_update(&stSha, pu8Chunk, uNow);
      if (0 != send_all_fd(iFd, pu8Chunk, uNow))
      {
        /* 401 等鉴权失败时服务端会主动断流，允许继续读响应 */
        break;
      }
      u64Rem -= uNow;
    }
    dm_sha256_final(&stSha, au8Dig);
    (void)dm_sha256_to_hex(au8Dig, pstJ->acExpectedSha256, sizeof(pstJ->acExpectedSha256));
    free(pu8Chunk);
  }

  /* 读完整响应直到服务端关闭或收到 Content-Length 满字节 */
  {
    size_t uCap = 131072u;
    uint8 *pu8All = (uint8 *)malloc(uCap);
    size_t uGot = 0u;
    size_t uHdrEnd = 0u;
    size_t uExpectedTotal = 0u;
    if (NULL != pu8All)
    {
      for (;;)
      {
        ssize_t ssN = 0;
        if ((uGot + 4096u) > uCap)
        {
          size_t uNewCap = uCap * 2u;
          uint8 *pu8Next = (uint8 *)realloc(pu8All, uNewCap);
          if (NULL == pu8Next)
            break;
          pu8All = pu8Next;
          uCap = uNewCap;
        }
#ifdef _WIN32
        {
          size_t uAvail = uCap - uGot - 1u;
          int iWant = (uAvail > 65536u) ? 65536 : (int)uAvail;
          ssN = recv(iFd, (char *)(pu8All + uGot), iWant, 0);
        }
#else
        ssN = recv(iFd, pu8All + uGot, uCap - uGot - 1u, 0);
#endif
        if (ssN <= 0)
          break;
        uGot += (size_t)ssN;
        pu8All[uGot] = '\0';
        if (0u == uHdrEnd)
        {
          char *pcSep = strstr((char *)pu8All, "\r\n\r\n");
          if (NULL != pcSep)
          {
            const char *pcCl = strstr((char *)pu8All, "Content-Length:");
            uHdrEnd = (size_t)(pcSep - (char *)pu8All) + 4u;
            if (NULL != pcCl)
            {
              unsigned long long ullCl = strtoull(pcCl + 15, NULL, 10);
              uExpectedTotal = uHdrEnd + (size_t)ullCl;
            }
          }
        }
        if ((uExpectedTotal > 0u) && (uGot >= uExpectedTotal))
          break;
      }

      if (uGot > 0u)
      {
        size_t uCopy =
            (uGot < (sizeof(pstJ->acRespBuf) - 1u)) ? uGot : (sizeof(pstJ->acRespBuf) - 1u);
        memcpy(pstJ->acRespBuf, pu8All, uCopy);
        pstJ->acRespBuf[uCopy] = '\0';
        pstJ->uRespLen = uCopy;
        if (0 == strncmp(pstJ->acRespBuf, "HTTP/1.", 7u))
        {
          const char *pcSp = strchr(pstJ->acRespBuf, ' ');
          if (NULL != pcSp)
            pstJ->iHttpStatus = atoi(pcSp + 1);
        }
        if ((uHdrEnd > 0u) && (uGot >= uHdrEnd))
        {
          pstJ->uRespBodyOffset = uHdrEnd;
          pstJ->uRespBodyLen = uGot - uHdrEnd;
          pstJ->pu8RespBodyCopy = (uint8 *)malloc(pstJ->uRespBodyLen + 1u);
          if (NULL != pstJ->pu8RespBodyCopy)
          {
            memcpy(pstJ->pu8RespBodyCopy, pu8All + uHdrEnd, pstJ->uRespBodyLen);
            pstJ->pu8RespBodyCopy[pstJ->uRespBodyLen] = '\0';
          }
        }
      }
      free(pu8All);
    }
  }
  bf_close_sock(iFd);
  pstJ->bDone = DM_TRUE;
  return NULL;
}

static void run_tcp_http_job(tcp_http_job_st *pstJ)
{
  pthread_t stTid;
  uint64 u64Deadline = dm_hrtime() + 15000000000ULL;

  CHECK_EQ(pthread_create(&stTid, NULL, tcp_http_client_thread, pstJ), 0);
  while ((DM_FALSE == pstJ->bDone) && (dm_hrtime() < u64Deadline))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf_sleep_ms(1u);
  }
  CHECK_EQ(pthread_join(stTid, NULL), 0);
  CHECK(DM_TRUE == pstJ->bDone);
}

/* ========================================================================== */
/* 主测试流程                                                                  */
/* ========================================================================== */

typedef struct w3_peer_tx_cap
{
  bool_t bReturnBusy;
  uint32 u32Chan2Cnt;
  uint32 u32Chan4Cnt;
  uint32 u32LastFrameSeq;
  uint16 u16LastChan4SubOp;
  uint32 au32ChunkLens[8];
  uint8 *apu8Chunks[8];
  uint32 u32StoredChunks;
} w3_peer_tx_cap_st;

static int w3_mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                           dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  w3_peer_tx_cap_st *pstC = (w3_peer_tx_cap_st *)pvUser;
  dm_frame_head_st stHead;

  (void)pcPeerID;
  if (NULL == pstC)
  {
    return DM_OK;
  }
  if (DM_TRUE == pstC->bReturnBusy)
  {
    return DM_BUSY;
  }
  if ((BF_CHAN_ID_RPC == u8ChanID) && (u32Len >= DM_FRAME_HEAD))
  {
    pstC->u32Chan2Cnt++;
  }
  else if ((BF_CHAN_ID_BLOB_MEDIA == u8ChanID) && (u32Len >= DM_FRAME_HEAD))
  {
    memset(&stHead, 0, sizeof(stHead));
    if (DM_OK == dm_frame_get(pu8Frame, &stHead))
    {
      const uint8 *pu8Pay = pu8Frame + DM_FRAME_HEAD;
      uint32 u32PayLen = stHead.u32Len;
      pstC->u32Chan4Cnt++;
      pstC->u16LastChan4SubOp = stHead.u.stNotify.u16TopicID;
      if (u32PayLen >= 12u)
      {
        pstC->u32LastFrameSeq = ((uint32)pu8Pay[8] << 24u) | ((uint32)pu8Pay[9] << 16u) |
                                ((uint32)pu8Pay[10] << 8u) | (uint32)pu8Pay[11];
      }
      if ((pstC->u32StoredChunks < 8u) && (u32PayLen > 0u))
      {
        uint8 *pu8Dup = (uint8 *)dm_malloc_tag(u32PayLen, DM_MEM_TAG_SCENARIO);
        if (NULL != pu8Dup)
        {
          memcpy(pu8Dup, pu8Pay, u32PayLen);
          pstC->apu8Chunks[pstC->u32StoredChunks] = pu8Dup;
          pstC->au32ChunkLens[pstC->u32StoredChunks] = u32PayLen;
          pstC->u32StoredChunks++;
        }
      }
    }
  }
  return DM_OK;
}

static void w3_peer_tx_cap_reset_chunks(w3_peer_tx_cap_st *pstC)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < pstC->u32StoredChunks; u32I++)
  {
    if (NULL != pstC->apu8Chunks[u32I])
    {
      dm_free_tag(pstC->apu8Chunks[u32I]);
      pstC->apu8Chunks[u32I] = NULL;
    }
    pstC->au32ChunkLens[u32I] = 0u;
  }
  pstC->u32StoredChunks = 0u;
}

static uint32 g_u32W3WsUiFrames = 0u;
static char g_acW3WsLastFrame[512] = "";

static void w3_ws_capture_cb(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcFrame,
                             dm_in size_t uLen, dm_in bool_t bClosed, dm_io void *pvUser)
{
  (void)u64ConnID;
  (void)bClosed;
  (void)pvUser;
  if ((NULL != pcFrame) && (uLen > 0u) && (NULL != strstr(pcFrame, "\"kind\":\"cua_frame\"")))
  {
    size_t uCopy =
        (uLen < (sizeof(g_acW3WsLastFrame) - 1u)) ? uLen : (sizeof(g_acW3WsLastFrame) - 1u);
    memcpy(g_acW3WsLastFrame, pcFrame, uCopy);
    g_acW3WsLastFrame[uCopy] = '\0';
    g_u32W3WsUiFrames++;
  }
}

static void test_w3_s1a_rpc_and_peer_stream(const char *pcDir, int64 i64ProjID)
{
  bf_api_rpc_resp_st stResp;
  char acReq[1024];
  char acRefID[128] = "";
  char acTodoID[65] = "";
  int64 i64TaskID = 0;

  /* ---- 1. BF-527: 5 项 R_MB 正向授权 + AUD-15 5665 硬拒 + 2 处轻量兼容 ---- */
  /* 1a. sec.vault.upsert (4613) with R_MB + DM_FRAME_F_SENSITIVE */
  CHECK_EQ(dispatch_sync(DM_ROLE_MOBILE, DM_FRAME_F_SENSITIVE, BF_RPC_SEC_VAULT_UPSERT,
                         "{\"scope\":\"proj\",\"secret\":\"w3_mob_secret\",\"note\":\"mob_k\"}",
                         &stResp),
           DM_OK);
  {
    int iJErr = DM_OK;
    dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, stResp.uLen, 4096u, &iJErr);
    CHECK(NULL != pstD);
    (void)snprintf(acRefID, sizeof(acRefID), "%s",
                   dm_json_str(dm_json_doc_root(pstD), "/ref_id", ""));
    dm_json_doc_free(pstD);
  }
  CHECK('\0' != acRefID[0]);
  bf_api_local_rpc_resp_free(&stResp);

  /* 1b. sec.vault.delete (4614) with R_MB + fallback /id key */
  (void)snprintf(acReq, sizeof(acReq), "{\"id\":\"%s\"}", acRefID);
  CHECK_EQ(dispatch_sync(DM_ROLE_MOBILE, 0u, BF_RPC_SEC_VAULT_DELETE, acReq, &stResp), DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  /* 1c. acct.asset.upsert (4872) with R_MB */
  CHECK_EQ(dispatch_sync(DM_ROLE_MOBILE, 0u, BF_RPC_ACCT_ASSET_UPSERT,
                         "{\"kind\":\"mcp\",\"name\":\"w3_mob_mcp\",\"source\":\"custom\","
                         "\"spec_json\":\"{\\\"enabled\\\":true}\"}",
                         &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  /* 1d. task.update (6152) & task.submit (6147) with R_MB */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":%lld,\"bot_id\":1,\"title\":\"W3 Mob Task\",\"desc\":\"desc\"}",
                 (long long)i64ProjID);
  CHECK_EQ(dispatch_sync(DM_ROLE_MOBILE, 0u, BF_RPC_TASK_CREATE, acReq, &stResp), DM_OK);
  {
    int iJErr = DM_OK;
    dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, stResp.uLen, 4096u, &iJErr);
    CHECK(NULL != pstD);
    i64TaskID = dm_json_int(dm_json_doc_root(pstD), "/id",
                            dm_json_int(dm_json_doc_root(pstD), "/task_id", 0));
    dm_json_doc_free(pstD);
  }
  CHECK(i64TaskID > 0);
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"title\":\"W3 Mob Task Upd\"}",
                 (long long)i64TaskID);
  CHECK_EQ(dispatch_sync(DM_ROLE_MOBILE, 0u, BF_RPC_TASK_UPDATE, acReq, &stResp), DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"note\":\"done by mob\"}",
                 (long long)i64TaskID);
  CHECK_EQ(dispatch_sync(DM_ROLE_MOBILE, 0u, BF_RPC_TASK_SUBMIT, acReq, &stResp), DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  /* 1e. sec.todo.answer fallback /reason key */
  {
    bf_sec_todo_req_st stTReq;
    memset(&stTReq, 0, sizeof(stTReq));
    stTReq.eKind = BF_SEC_TODO_ACP_PERM;
    stTReq.i64ProjID = i64ProjID;
    stTReq.pcTitle = "W3 reason compat";
    stTReq.pcOriginDeviceID = "dev_wave2";
    CHECK_EQ(gate_todo_open(&stTReq, acTodoID, sizeof(acTodoID)), DM_OK);
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"todo_id\":\"%s\",\"action\":\"deny\",\"reason\":\"legacy_reason\"}",
                   acTodoID);
    CHECK_EQ(dispatch_sync(DM_ROLE_MOBILE, 0u, BF_RPC_SEC_TODO_ANSWER, acReq, &stResp), DM_OK);
    bf_api_local_rpc_resp_free(&stResp);
  }

  /* 1f. AUD-15 硬红线：MOBILE 调用 tool.cu.lease.release (5665) 必拒 DM_PERM */
  CHECK_EQ(
      dispatch_sync(DM_ROLE_MOBILE, 0u, BF_RPC_TOOL_CU_LEASE_RELEASE, "{\"force\":true}", &stResp),
      DM_PERM);
  bf_api_local_rpc_resp_free(&stResp);

  /* ---- 2. BF-523: policy(get) 负例防误锁 + human_takeover L4 门控 + 完整结构体透传 ---- */
  /* 先显式置为关闭态（前面 Wave2 用例可能遗留开启态），再复位 bTakeoverPaused */
  CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_CONTROL_POLICY,
                         "{\"action\":\"set\",\"allow_desktop_takeover\":false}", &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);
  bf_biz_tool_cua_set_takeover_paused(DM_FALSE);
  CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_CONTROL_POLICY, "{\"action\":\"get\"}",
                         &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_CU_LEASE_STATUS, "{}", &stResp), DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"takeover_paused\":false"));
  bf_api_local_rpc_resp_free(&stResp);

  /* 正常本机 Bot CUA 动作绝不被只读 policy(get) 误锁 */
  CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_CU_ACTION,
                         "{\"proj_id\":1,\"bot_id\":55,\"action\":\"click\",\"x\":100,\"y\":200,"
                         "\"human_idle_ms\":5000}",
                         &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  /* allow_desktop_takeover == false 时 human_takeover 在 L4 直接拦截 DM_PERM */
  CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_CU_ACTION,
                         "{\"channel_kind\":\"human_takeover\",\"action\":\"click\","
                         "\"coord_space\":\"norm01\",\"norm_x\":0.5,\"norm_y\":0.25}",
                         &stResp),
           DM_PERM);
  bf_api_local_rpc_resp_free(&stResp);

  /* 开启 allow_desktop_takeover == true 后验证 8 类动作与浮点坐标透传 */
  CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_CONTROL_POLICY,
                         "{\"action\":\"set\",\"allow_desktop_takeover\":true}", &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_CU_ACTION,
                         "{\"channel_kind\":\"human_takeover\",\"action\":\"click\","
                         "\"x\":0.5,\"y\":0.25,\"params\":{\"coord_space\":\"norm01\","
                         "\"norm_x\":0.5,\"norm_y\":0.25,\"button\":\"right\"}}",
                         &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(0 == strcmp(g_acLastExecAction, "rclick"));
  CHECK(0 == strcmp(g_acLastExecChan, "human_takeover"));
  CHECK_EQ(g_bLastExecNorm, DM_TRUE);
  CHECK((g_dLastExecNormX > 0.49) && (g_dLastExecNormX < 0.51));
  CHECK((g_dLastExecNormY > 0.24) && (g_dLastExecNormY < 0.26));

  CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_CU_ACTION,
                         "{\"channel_kind\":\"human_takeover\",\"action\":\"drag\","
                         "\"params\":{\"coord_space\":\"norm01\",\"from\":{\"x\":0.1,\"y\":0.2},"
                         "\"to\":{\"x\":0.8,\"y\":0.9}}}",
                         &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(0 == strcmp(g_acLastExecAction, "drag"));
  CHECK((g_dLastExecNormToX > 0.79) && (g_dLastExecNormToY > 0.89));

  CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_CU_ACTION,
                         "{\"channel_kind\":\"human_takeover\",\"action\":\"mouse_wheel\","
                         "\"params\":{\"coord_space\":\"norm01\",\"norm_x\":0.5,\"norm_y\":0.5,"
                         "\"delta_x\":12,\"delta_y\":-120}}",
                         &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(0 == strcmp(g_acLastExecAction, "scroll"));
  CHECK_EQ(g_i32LastExecDx, 12);
  CHECK_EQ(g_i32LastExecDy, -120);

  CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_CU_ACTION,
                         "{\"channel_kind\":\"human_takeover\",\"action\":\"key\","
                         "\"key\":\"Return\",\"modifiers\":8,\"text\":\"hello\"}",
                         &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(0 == strcmp(g_acLastExecAction, "key"));
  CHECK(0 == strcmp(g_acLastExecKey, "Return"));
  CHECK_EQ(g_u32LastExecMods, 8u);

  /* 写急停 disconnect_all -> 置位 bTakeoverPaused=true 并阻断后续动作 -> set(true) 复位恢复 */
  CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_CONTROL_POLICY,
                         "{\"action\":\"disconnect_all\"}", &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_CU_LEASE_STATUS, "{}", &stResp), DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"takeover_paused\":true"));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_CU_ACTION,
                         "{\"proj_id\":1,\"bot_id\":55,\"action\":\"click\",\"x\":1,\"y\":1,"
                         "\"human_idle_ms\":5000}",
                         &stResp),
           BF_TOOL_E_TAKEOVER_ACTIVE);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_CONTROL_POLICY,
                         "{\"action\":\"set\",\"allow_desktop_takeover\":true}", &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_CU_ACTION,
                         "{\"channel_kind\":\"human_takeover\",\"action\":\"click\","
                         "\"coord_space\":\"norm01\",\"norm_x\":0.3,\"norm_y\":0.4}",
                         &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  /* 关闭策略以还原洁净态 */
  CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_CONTROL_POLICY,
                         "{\"action\":\"set\",\"allow_desktop_takeover\":false}", &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);
  bf_biz_tool_cua_set_takeover_paused(DM_FALSE);

  /* ---- 3. BF-523: Channel 2 PTY + Channel 4 CUA 直发/分片重组/drop-oldest 背压/畸形包/peer_lost
   * ---- */
  {
    w3_peer_tx_cap_st stTxCap;
    uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
    uint8 *pu8Jpeg180 = NULL;
    uint8 *pu8Jpeg480 = NULL;
    uint64 u64DropBefore = 0u;
    uint32 u32SeqI = 0u;
    static const char s_acHello[] = "{\"id\":1,\"method\":\"dm.hello\",\"params\":{\"role\":\"ui\","
                                    "\"token\":\"tok_wave2_upload_42\"}}";
    uint8 au8HelloBuf[128];

    memset(&stTxCap, 0, sizeof(stTxCap));
    memset(au8Pub, 0x33, sizeof(au8Pub));
    CHECK_EQ(sync_peer_register("peer_w3_ctrl", au8Pub, DM_TRUE, w3_mock_peer_tx, &stTxCap), DM_OK);
    sync_peer_set_authed("peer_w3_ctrl", DM_TRUE);

    /* 挂载一个模拟 UI WS 连接以验证重组交付 cua_frame */
    g_u32W3WsUiFrames = 0u;
    g_acW3WsLastFrame[0] = '\0';
    memcpy(au8HelloBuf, s_acHello, sizeof(s_acHello));
    bf__rpc_handle_ws_msg(9901ULL, DM_FALSE, au8HelloBuf, (uint32)(sizeof(s_acHello) - 1u),
                          w3_ws_capture_cb, NULL);

    /* 非直连对等端硬拒返 DM_UNSUPPORTED（严禁塞入 Channel 2） */
    CHECK_EQ(bf__rpc_peer_stream_cua_sub_add("peer_indirect_99"), DM_UNSUPPORTED);

    /* 直连对等端登记成功 */
    CHECK_EQ(bf__rpc_peer_stream_cua_sub_add("peer_w3_ctrl"), DM_OK);
    CHECK_EQ(bf__rpc_peer_stream_cua_sub_count(), 1u);

    /* 3a. <=240KB (180KB) 单帧直发并回环重组交付 UI */
    pu8Jpeg180 = (uint8 *)dm_malloc_tag(180u * 1024u, DM_MEM_TAG_SCENARIO);
    CHECK(NULL != pu8Jpeg180);
    memset(pu8Jpeg180, 0x5Au, 180u * 1024u);
    pu8Jpeg180[0] = 0xFFu;
    pu8Jpeg180[1] = 0xD8u;
    bf__rpc_peer_stream_cua_broadcast(pu8Jpeg180, 180u * 1024u, 11u, 1280u, 720u, 18u);
    CHECK_EQ(stTxCap.u32Chan4Cnt, 1u);
    CHECK_EQ(stTxCap.u16LastChan4SubOp, BF_BLOB_SUB_STREAM_PUSH_CUA);
    CHECK_EQ(stTxCap.u32StoredChunks, 1u);
    bf_svc_sync_stream_on_media_frame("peer_w3_ctrl", BF_BLOB_SUB_STREAM_PUSH_CUA,
                                      stTxCap.apu8Chunks[0], stTxCap.au32ChunkLens[0]);
    CHECK_EQ(g_u32W3WsUiFrames, 1u);
    CHECK(NULL != strstr(g_acW3WsLastFrame, "\"target_device_id\":\"peer_w3_ctrl\""));
    w3_peer_tx_cap_reset_chunks(&stTxCap);
    dm_free_tag(pu8Jpeg180);

    /* 3b. >240KB (480KB) 拆 3 片每片 <=200KB，乱序喂入 (2, 0, 1) 精准重组 */
    stTxCap.u32Chan4Cnt = 0u;
    pu8Jpeg480 = (uint8 *)dm_malloc_tag(480u * 1024u, DM_MEM_TAG_SCENARIO);
    CHECK(NULL != pu8Jpeg480);
    memset(pu8Jpeg480, 0xA5u, 480u * 1024u);
    pu8Jpeg480[0] = 0xFFu;
    pu8Jpeg480[1] = 0xD8u;
    bf__rpc_peer_stream_cua_broadcast(pu8Jpeg480, 480u * 1024u, 12u, 1920u, 1080u, 25u);
    CHECK_EQ(stTxCap.u32Chan4Cnt, 3u);
    CHECK_EQ(stTxCap.u32StoredChunks, 3u);
    CHECK(stTxCap.au32ChunkLens[0] <= (200u * 1024u + 24u));
    CHECK(stTxCap.au32ChunkLens[1] <= (200u * 1024u + 24u));
    CHECK(stTxCap.au32ChunkLens[2] <= (200u * 1024u + 24u));
    bf_svc_sync_stream_on_media_frame("peer_w3_ctrl", BF_BLOB_SUB_STREAM_PUSH_CUA,
                                      stTxCap.apu8Chunks[2], stTxCap.au32ChunkLens[2]);
    bf_svc_sync_stream_on_media_frame("peer_w3_ctrl", BF_BLOB_SUB_STREAM_PUSH_CUA,
                                      stTxCap.apu8Chunks[0], stTxCap.au32ChunkLens[0]);
    CHECK_EQ(g_u32W3WsUiFrames, 1u); /* 缺 chunk 1 尚未交付 */
    bf_svc_sync_stream_on_media_frame("peer_w3_ctrl", BF_BLOB_SUB_STREAM_PUSH_CUA,
                                      stTxCap.apu8Chunks[1], stTxCap.au32ChunkLens[1]);
    CHECK_EQ(g_u32W3WsUiFrames, 2u); /* 3 片收齐立刻交付 */
    w3_peer_tx_cap_reset_chunks(&stTxCap);

    /* 3c. drop-oldest 单槽背压：槽忙连灌 10 帧 -> 丢弃 9 帧，flush 仅发最新帧 seq=110 */
    stTxCap.bReturnBusy = DM_TRUE;
    stTxCap.u32Chan4Cnt = 0u;
    u64DropBefore = bf__rpc_peer_stream_cua_dropped_count();
    for (u32SeqI = 101u; u32SeqI <= 110u; u32SeqI++)
    {
      bf__rpc_peer_stream_cua_broadcast(pu8Jpeg480, 1024u, u32SeqI, 640u, 360u, 5u);
    }
    CHECK_EQ(bf__rpc_peer_stream_cua_dropped_count() - u64DropBefore, 9u);
    stTxCap.bReturnBusy = DM_FALSE;
    bf__rpc_peer_stream_cua_flush_pending();
    CHECK_EQ(stTxCap.u32Chan4Cnt, 1u);
    CHECK_EQ(stTxCap.u32LastFrameSeq, 110u);
    w3_peer_tx_cap_reset_chunks(&stTxCap);
    dm_free_tag(pu8Jpeg480);

    /* 3d. 畸形/越界/非法 chunkCnt 包注入 -> 0 崩溃 0 交付 0 泄漏 */
    {
      uint8 au8Bad[32];
      uint32 u32Before = g_u32W3WsUiFrames;
      memset(au8Bad, 0, sizeof(au8Bad));
      bf_svc_sync_stream_on_media_frame("peer_w3_ctrl", BF_BLOB_SUB_STREAM_PUSH_CUA, au8Bad, 10u);
      bf_svc_sync_stream_on_media_frame("peer_w3_ctrl", BF_BLOB_SUB_STREAM_PUSH_CUA, au8Bad, 32u);
      au8Bad[0] = 0x42u;
      au8Bad[1] = 0x43u;
      au8Bad[2] = 1u;
      au8Bad[14] = 0u;
      au8Bad[15] = 99u; /* illegal chunkCnt > 16 */
      bf_svc_sync_stream_on_media_frame("peer_w3_ctrl", BF_BLOB_SUB_STREAM_PUSH_CUA, au8Bad, 32u);
      bf_svc_sync_stream_on_media_frame("peer_w3_ctrl", BF_BLOB_SUB_STREAM_PUSH_CUA, au8Bad,
                                        BF_CHAN_MAX_FRAME_BLOB_MEDIA);
      CHECK_EQ(g_u32W3WsUiFrames, u32Before);
    }

    /* 3e. Channel 2 PTY 远程输出推流 + peer_lost 全清理 */
    stTxCap.u32Chan2Cnt = 0u;
    bf__rpc_peer_stream_term_sub_add(77u, "peer_w3_ctrl");
    {
      static const char s_acTermOut[] = "{\"term_id\":77,\"data\":\"hello\"}";
      CHECK_EQ(bf__rpc_peer_stream_on_local_term_push(BF_TOPIC_TERM_STREAM, s_acTermOut,
                                                      (uint32)(sizeof(s_acTermOut) - 1u)),
               DM_OK);
    }
    CHECK_EQ(stTxCap.u32Chan2Cnt, 1u);

    bf_svc_sync_stream_on_peer_lost("peer_w3_ctrl");
    CHECK_EQ(bf__rpc_peer_stream_cua_sub_count(), 0u);
    bf__rpc_handle_ws_close(9901ULL);
    sync_peer_disconnect("peer_w3_ctrl");
  }

  /* ---- 4. BF-532 #2: tool.git.stage_hunk(stage_file:true) 路径强校验与未跟踪文件暂存 ---- */
  {
    char acGitDir[512];
    char acGitDirJson[512];
    char acUntracked[576];
    char acCmd[704];
    size_t uK = 0u;

    (void)snprintf(acGitDir, sizeof(acGitDir), "%s/w3_git_stage_repo", pcDir);
    (void)snprintf(acGitDirJson, sizeof(acGitDirJson), "%s", acGitDir);
    for (uK = 0u; '\0' != acGitDirJson[uK]; uK++)
    {
      if ('\\' == acGitDirJson[uK])
      {
        acGitDirJson[uK] = '/';
      }
    }
    CHECK_EQ(dm_fs_mkdir_p(acGitDir, 0700), DM_OK);
    (void)snprintf(acCmd, sizeof(acCmd), "git -C \"%s\" init -q", acGitDir);
    CHECK_EQ(system(acCmd), 0);

    (void)snprintf(acUntracked, sizeof(acUntracked), "%s/untracked_w3.txt", acGitDir);
    CHECK_EQ(dm_fs_write_atomic(acUntracked, "w3\n", 3u, 0600), DM_OK);

    /* B1 (DAO-110): 非移动端 5680..5683 空参数（无 repo_dir 且无 proj_id）统一硬拒 DM_INVALID */
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_GIT_STATUS, "{}", &stResp), DM_INVALID);
    bf_api_local_rpc_resp_free(&stResp);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_GIT_DIFF, "{}", &stResp), DM_INVALID);
    bf_api_local_rpc_resp_free(&stResp);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_GIT_LOG, "{}", &stResp), DM_INVALID);
    bf_api_local_rpc_resp_free(&stResp);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_GIT_STAGE_HUNK, "{}", &stResp), DM_INVALID);
    bf_api_local_rpc_resp_free(&stResp);

    /* 6 类恶意路径硬拒 DM_INVALID */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"repo_dir\":\"%s\",\"stage_file\":true,\"file_path\":\"\"}", acGitDirJson);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_GIT_STAGE_HUNK, acReq, &stResp), DM_INVALID);
    bf_api_local_rpc_resp_free(&stResp);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"repo_dir\":\"%s\",\"stage_file\":true,\"file_path\":\"/etc/passwd\"}",
                   acGitDirJson);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_GIT_STAGE_HUNK, acReq, &stResp), DM_INVALID);
    bf_api_local_rpc_resp_free(&stResp);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"repo_dir\":\"%s\",\"stage_file\":true,\"file_path\":\"../escape.txt\"}",
                   acGitDirJson);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_GIT_STAGE_HUNK, acReq, &stResp), DM_INVALID);
    bf_api_local_rpc_resp_free(&stResp);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"repo_dir\":\"%s\",\"stage_file\":true,\"file_path\":\"-u\"}", acGitDirJson);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_GIT_STAGE_HUNK, acReq, &stResp), DM_INVALID);
    bf_api_local_rpc_resp_free(&stResp);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"repo_dir\":\"%s\",\"stage_file\":true,\"file_path\":\".git/HEAD\"}",
                   acGitDirJson);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_GIT_STAGE_HUNK, acReq, &stResp), DM_INVALID);
    bf_api_local_rpc_resp_free(&stResp);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"repo_dir\":\"%s\",\"stage_file\":true,\"file_path\":\"a\\\\b.txt\"}",
                   acGitDirJson);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_GIT_STAGE_HUNK, acReq, &stResp), DM_INVALID);
    bf_api_local_rpc_resp_free(&stResp);

    /* 合法未跟踪文件豁免 patch 成功暂存 */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"repo_dir\":\"%s\",\"stage_file\":true,\"file_path\":\"untracked_w3.txt\"}",
                   acGitDirJson);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_GIT_STAGE_HUNK, acReq, &stResp), DM_OK);
    bf_api_local_rpc_resp_free(&stResp);
  }
  (void)fprintf(stdout, "  [PASS] test_w3_s1a_rpc_and_peer_stream (BF-527/BF-523/BF-532)\n");
}

int main(void)
{
  char acDir[256];
  char acDb[320];
  char acWork[320];
  char acOutFile[320];
  char acLinkFile[384];
  bf_svc_push_hooks_st stPushHooks;
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_tool_opt_st stToolOpt;
  bf_biz_cluster_opt_st stClusterOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_api_rpc_resp_st stResp;
  uint16 u16HttpPort = (uint16)(42100u + ((uint32)bf_getpid() % 1000u));
  int64 i64ProjID = 0;
  int64 i64BotID = 0;
  int64 i64ConvID = 0;
  char acReq[4096];
  char acTmpBase[192];
  size_t uTmpLen = sizeof(acTmpBase);

  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  memset(acTmpBase, 0, sizeof(acTmpBase));
  if (0 != dm_os_tmpdir(acTmpBase, &uTmpLen))
  {
    (void)snprintf(acTmpBase, sizeof(acTmpBase), "/tmp");
  }
  else
  {
    size_t uK = 0u;
    for (uK = 0u; '\0' != acTmpBase[uK]; uK++)
    {
      if ('\\' == acTmpBase[uK])
        acTmpBase[uK] = '/';
    }
    while ((uK > 1u) && ('/' == acTmpBase[uK - 1u]))
    {
      acTmpBase[--uK] = '\0';
    }
  }
  (void)snprintf(acDir, sizeof(acDir), "%s/bf_wave2_rpc_%d", acTmpBase, bf_getpid());
  (void)dm_fs_rm_rf(acDir);
  CHECK_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/wave2.db", acDir);
  (void)snprintf(acWork, sizeof(acWork), "%s/work", acDir);
  CHECK_EQ(dm_fs_mkdir_p(acWork, 0700), DM_OK);

  /* 初始化核心栈 */
  dm_set_init_phase(DM_TRUE);
  CHECK_EQ(dm_db_open(acDb), DM_OK);
  CHECK_EQ(dm_link_init(), DM_OK);
  CHECK_EQ(bf_svc_proc_init(NULL), DM_OK);
  CHECK_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);

  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = on_test_push_send;
  CHECK_EQ(bf_svc_push_init(&stPushHooks), DM_OK);

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_wave2";
  stSyncOpt.u32DebounceMs = 50u;
  CHECK_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);

  CHECK_EQ(bf_svc_sec_init(NULL), DM_OK);
  CHECK_EQ(bf_svc_usage_init(NULL), DM_OK);

  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pfExportExtraDb = br_export_extra_db;
  stWsHooks.pfImportExtraDb = br_import_extra_db;
  CHECK_EQ(bf_biz_workspace_init(&stWsHooks), DM_OK);
  CHECK_EQ(bf_biz_chat_init(NULL), DM_OK);
  CHECK_EQ(bf_biz_task_init(NULL), DM_OK);

  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = acDir;
  stToolOpt.pfExecCua = mock_cua_exec;
  stToolOpt.pfGetHumanIdleMs = mock_cua_idle_ms;
  CHECK_EQ(bf_biz_tool_init(&stToolOpt), DM_OK);

  memset(&stClusterOpt, 0, sizeof(stClusterOpt));
  stClusterOpt.pcLocalDeviceID = "dev_wave2";
  stClusterOpt.pcLocalName = "Wave2 Mac";
  stClusterOpt.pcLocalOs = "macos";
  stClusterOpt.pcLocalFormFactor = "desktop";
  stClusterOpt.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stClusterOpt.eInitialRole = BF_CROLE_PRIMARY;
  CHECK_EQ(bf_biz_cluster_init(&stClusterOpt), DM_OK);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_wave2";
  stRpcOpt.pcLocalHost = "127.0.0.1";
  stRpcOpt.u16HttpPort = u16HttpPort;
  stRpcOpt.pcAuthToken = "tok_wave2_upload_42";
  CHECK_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  CHECK_EQ(bf_svc_push_register_hooks(&stPushHooks), DM_OK);
  CHECK_EQ(bf_svc_push_sub_add(9001u, 0u), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* ======================================================================== */
  /* 1. W1 加固回归：catalog CLI override 线程安全 + 预览令牌 symlink 逃逸拦截 */
  /* ======================================================================== */
  {
    char acCliPath[256];
    usage_op_wait_st stOp = {DM_FALSE, -999};
    CHECK_EQ(catalog_cli_override_set("claude", "/usr/bin/true", on_usage_op_done, &stOp), DM_OK);
    wait_usage_op(&stOp);
    CHECK_EQ(stOp.iRc, DM_OK);
    CHECK(DM_TRUE == catalog_cli_override_get("claude", acCliPath, sizeof(acCliPath)));
    CHECK(0 == strcmp(acCliPath, "/usr/bin/true"));
    stOp.bDone = DM_FALSE;
    stOp.iRc = -999;
    CHECK_EQ(catalog_cli_override_set("claude", "", on_usage_op_done, &stOp), DM_OK);
    wait_usage_op(&stOp);
    CHECK_EQ(stOp.iRc, DM_OK);
    CHECK(DM_FALSE == catalog_cli_override_get("claude", acCliPath, sizeof(acCliPath)));

    /* 创建项目 + 项目外部文件 + 项目内 symlink 指向外部文件 -> 预览令牌必须被拒 */
    (void)snprintf(acReq, sizeof(acReq), "{\"name\":\"W2Proj\",\"work_dir\":\"%s\"}", acWork);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_CREATE, acReq, &stResp), DM_OK);
    i64ProjID = json_i64(stResp.pcJson, stResp.uLen, "/id", 0);
    CHECK(i64ProjID > 0);
    bf_api_local_rpc_resp_free(&stResp);

    (void)snprintf(acOutFile, sizeof(acOutFile), "%s/outside_secret.txt", acDir);
    (void)snprintf(acLinkFile, sizeof(acLinkFile), "%s/escape_link.txt", acWork);
    CHECK_EQ(dm_fs_write_atomic(acOutFile, "topsecret", 9u, 0600), DM_OK);
    {
      bf_tool_preview_token_st stTok;
      dm_fs_st stSym;
      memset(&stTok, 0, sizeof(stTok));
      memset(&stSym, 0, sizeof(stSym));
      if (0 == dm_fs_symlink(NULL, &stSym, acOutFile, acLinkFile, 0, NULL))
      {
        CHECK_EQ(bf_biz_tool_file_preview_token_issue(acWork, i64ProjID, acLinkFile,
                                                      1764820800000LL, &stTok),
                 BF_TOOL_E_PATH_ESCAPE);
      }
      dm_fs_req_cleanup(&stSym);
      CHECK_EQ(bf_biz_tool_file_preview_token_issue_direct(i64ProjID, acOutFile, 1764820800000LL,
                                                           &stTok),
               BF_TOOL_E_PATH_ESCAPE);
    }
  }

  /* ======================================================================== */
  /* 2. P0-6 & P1-3：全库 Export（无 dst_path 返 payload_json）+ v2.1 Import    */
  /* ======================================================================== */
  {
    char *pcExportPayload = NULL;
    char acImpReq[65536];

    /* 写入 Role / Group / Bot / Conv / Msg / Global Memory */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"proj_id\":%lld,\"name\":\"Coder\",\"system_prompt\":\"Be concise\"}",
                   (long long)i64ProjID);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_CHAT_ROLE_UPSERT, acReq, &stResp), DM_OK);
    bf_api_local_rpc_resp_free(&stResp);

    (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld,\"name\":\"Backend\"}",
                   (long long)i64ProjID);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_CHAT_GROUP_UPSERT, acReq, &stResp), DM_OK);
    bf_api_local_rpc_resp_free(&stResp);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"proj_id\":%lld,\"name\":\"W2Bot\",\"vendor\":\"claude\"}",
                   (long long)i64ProjID);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_CREATE, acReq, &stResp), DM_OK);
    i64BotID = json_i64(stResp.pcJson, stResp.uLen, "/id", 0);
    CHECK(i64BotID > 0);
    bf_api_local_rpc_resp_free(&stResp);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"proj_id\":%lld,\"kind\":\"named_group\",\"title\":\"W2 Conv\","
                   "\"bots\":[%lld]}",
                   (long long)i64ProjID, (long long)i64BotID);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_CHAT_CONV_CREATE, acReq, &stResp), DM_OK);
    i64ConvID = json_i64(stResp.pcJson, stResp.uLen, "/id", 0);
    CHECK(i64ConvID > 0);
    bf_api_local_rpc_resp_free(&stResp);

    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_CHAT_MEM_SET,
                           "{\"scope_type\":\"global\",\"scope_id\":0,"
                           "\"content\":\"Remember C11 zero warnings\"}",
                           &stResp),
             DM_OK);
    bf_api_local_rpc_resp_free(&stResp);

    /* chat.export 不传 dst_path -> 必须返回 ok=true + payload_json 包含 7 类实体 */
    CHECK_EQ(
        dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_CHAT_EXPORT, "{\"include_archived\":true}", &stResp),
        DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"ok\":true"));
    CHECK(NULL != strstr(stResp.pcJson, "\"payload_json\":"));
    {
      int iErr = DM_OK;
      dm_json_doc_t *pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 4u * 1024u * 1024u, &iErr);
      const char *pcPl = NULL;
      CHECK(NULL != pstDoc);
      pcPl = dm_json_str(dm_json_doc_root(pstDoc), "/payload_json", NULL);
      CHECK(NULL != pcPl);
      CHECK(NULL != strstr(pcPl, "\"projects\""));
      CHECK(NULL != strstr(pcPl, "\"roles\""));
      CHECK(NULL != strstr(pcPl, "\"groups\""));
      CHECK(NULL != strstr(pcPl, "\"bots\""));
      CHECK(NULL != strstr(pcPl, "\"convs\""));
      CHECK(NULL != strstr(pcPl, "\"global_memory\""));
      pcExportPayload = (char *)dm_malloc_tag(strlen(pcPl) + 1u, BF_RPC_MEM_TAG);
      CHECK(NULL != pcExportPayload);
      memcpy(pcExportPayload, pcPl, strlen(pcPl) + 1u);
      dm_json_doc_free(pstDoc);
    }
    bf_api_local_rpc_resp_free(&stResp);

    /* chat.import 接收 /data 子对象（v2.1 bf-import 格式） */
    {
      char acV21Work[320];
      (void)snprintf(acV21Work, sizeof(acV21Work), "%s/v21_proj", acDir);
      CHECK_EQ(dm_fs_mkdir_p(acV21Work, 0700), DM_OK);
      (void)snprintf(
          acImpReq, sizeof(acImpReq),
          "{\"source_tag\":\"v2.1-legacy\",\"data\":{"
          "\"version\":1,"
          "\"projects\":[{\"id\":\"p_leg_1\",\"name\":\"LegacyProj\",\"work_dir\":\"%s\"}],"
          "\"roles\":[{\"id\":\"r_leg_1\",\"proj_id\":\"p_leg_1\",\"name\":\"LegacyRole\","
          "\"system_prompt\":\"hi\"}],"
          "\"groups\":[{\"id\":\"g_leg_1\",\"proj_id\":\"p_leg_1\",\"name\":\"LegacyGrp\"}],"
          "\"bots\":[{\"id\":\"b_leg_1\",\"proj_id\":\"p_leg_1\",\"name\":\"LegacyBot\","
          "\"vendor\":\"claude\"}],"
          "\"convs\":[{\"id\":\"c_leg_1\",\"proj_id\":\"p_leg_1\",\"bot_id\":\"b_leg_1\","
          "\"title\":\"LegacyConv\"}],"
          "\"msgs\":["
          "{\"id\":\"m_leg_1\",\"conv_id\":\"c_leg_1\",\"sender\":\"user\","
          "\"content\":\"hello from v2.1\"},"
          "{\"id\":\"m_leg_2\",\"conv_id\":\"c_leg_1\",\"sender\":\"assistant\","
          "\"text\":\"hello via text fallback\"}"
          "],"
          "\"global_memory\":\"v2.1 memory content\""
          "}}",
          acV21Work);
      CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_CHAT_IMPORT, acImpReq, &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"ok\":true"));
      CHECK_EQ(json_i64(stResp.pcJson, stResp.uLen, "/imported/projects", 0), 1);
      CHECK_EQ(json_i64(stResp.pcJson, stResp.uLen, "/imported/roles", 0), 1);
      CHECK_EQ(json_i64(stResp.pcJson, stResp.uLen, "/imported/groups", 0), 1);
      CHECK_EQ(json_i64(stResp.pcJson, stResp.uLen, "/imported/bots", 0), 1);
      CHECK_EQ(json_i64(stResp.pcJson, stResp.uLen, "/imported/convs", 0), 1);
      CHECK_EQ(json_i64(stResp.pcJson, stResp.uLen, "/imported/msgs", 0), 2);
      CHECK_EQ(json_i64(stResp.pcJson, stResp.uLen, "/imported/mems", 0), 1);
      CHECK(NULL != strstr(stResp.pcJson, "\"backup_path\":"));
      bf_api_local_rpc_resp_free(&stResp);

      /* 验证导入的 content / text 正文与 sender 均完整落库非空（真机气泡回归） */
      CHECK_EQ(
          dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_CHAT_EXPORT, "{\"include_archived\":true}", &stResp),
          DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "hello from v2.1"));
      CHECK(NULL != strstr(stResp.pcJson, "hello via text fallback"));
      bf_api_local_rpc_resp_free(&stResp);

      /* 第二次重复导入同一数据 -> 必须幂等去重 skipped_duplicates > 0 */
      CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_CHAT_IMPORT, acImpReq, &stResp), DM_OK);
      CHECK_EQ(json_i64(stResp.pcJson, stResp.uLen, "/imported/bots", -1), 0);
      CHECK(json_i64(stResp.pcJson, stResp.uLen, "/skipped_duplicates", 0) >= 5);
      bf_api_local_rpc_resp_free(&stResp);
    }
    dm_free_tag(pcExportPayload);
  }

  /* ======================================================================== */
  /* 3. P0-14 & P1-5：oplog_pull + todo_proxy + reconcile                      */
  /* ======================================================================== */
  /* dev.sync.oplog_pull + todo_proxy_open/answer + turn.reconcile */
  {
    char acTodoID[96];

    {
      bf_sync_entity_reg_st stReg;
      int iFlushRc = -999;
      memset(&stReg, 0, sizeof(stReg));
      stReg.pcEntityType = "chat_msg";
      stReg.u32SchemaVer = 1u;
      stReg.bPrimaryAuthoritative = DM_TRUE;
      bf_svc_sync_set_epoch(1u, DM_TRUE);
      CHECK_EQ(sync_register_entity(&stReg), DM_OK);
      CHECK_EQ(sync_notify_delete("chat_msg", "msg_tombstone_w2"), DM_OK);
      CHECK_EQ(dm_db_submit(on_sync_flush_db, on_sync_flush_done, &iFlushRc), DM_OK);
      pump_loop_ms(30u);
      CHECK_EQ(iFlushRc, DM_OK);
    }
    CHECK_EQ(dispatch_sync(DM_ROLE_PEER, 0u, BF_RPC_DEV_SYNC_OPLOG_PULL,
                           "{\"peer_id\":\"dev_peer_1\",\"since_ms\":0}", &stResp),
             DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "msg_tombstone_w2"));
    CHECK(NULL != strstr(stResp.pcJson, "\"items\":[{"));
    bf_api_local_rpc_resp_free(&stResp);

    CHECK_EQ(dispatch_sync(DM_ROLE_PEER, 0u, BF_RPC_DEV_SEC_TODO_PROXY_OPEN,
                           "{\"proj_id\":1,\"bot_id\":1,\"kind\":\"confirm\","
                           "\"title\":\"Remote Approve\",\"body\":\"Allow deploy?\"}",
                           &stResp),
             DM_OK);
    CHECK(DM_TRUE ==
          json_str_copy(stResp.pcJson, stResp.uLen, "/todo_id", acTodoID, sizeof(acTodoID)));
    CHECK('\0' != acTodoID[0]);
    bf_api_local_rpc_resp_free(&stResp);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"todo_id\":\"%s\",\"decision\":\"allow_once\",\"ver\":1}", acTodoID);
    CHECK_EQ(dispatch_sync(DM_ROLE_PEER, 0u, BF_RPC_DEV_SEC_TODO_PROXY_ANSWER, acReq, &stResp),
             DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"ok\":true"));
    bf_api_local_rpc_resp_free(&stResp);

    CHECK_EQ(dispatch_sync(DM_ROLE_PEER, 0u, BF_RPC_DEV_TURN_RECONCILE,
                           "{\"bot_id\":1,\"turn_id\":0,\"bind_epoch\":0}", &stResp),
             DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"ok\":true"));
    bf_api_local_rpc_resp_free(&stResp);
  }

  /* ======================================================================== */
  /* 4. P0-13 + 红队安全加固：CUA 策略硬门控/非重放流 + Shell 专属 CDP/Autofill */
  /* ======================================================================== */
  {
    rpc_wait_st stCdpWait;
    rpc_wait_st stAfWait;
    char acReply[512];
    dm_conn_id_t u64ShellConn = 10001u;
    dm_conn_id_t u64UiConn = 10002u;
    uint8 au8Hello[256];
    int iHN = 0;

    memset(&g_stPush, 0, sizeof(g_stPush));
    memset(&g_stShellWsCap, 0, sizeof(g_stShellWsCap));
    memset(&g_stUiWsCap, 0, sizeof(g_stUiWsCap));

    /* 通过真实 WS dm.hello 握手绑定 DM_ROLE_SHELL(10001) 与 DM_ROLE_UI(10002) */
    iHN = snprintf((char *)au8Hello, sizeof(au8Hello),
                   "{\"id\":1,\"method\":\"dm.hello\","
                   "\"params\":{\"token\":\"tok_wave2_upload_42\",\"role\":\"shell\"}}");
    bf__rpc_handle_ws_msg(u64ShellConn, DM_FALSE, au8Hello, (uint32)iHN, on_role_ws_capture,
                          &g_stShellWsCap);
    iHN = snprintf((char *)au8Hello, sizeof(au8Hello),
                   "{\"id\":2,\"method\":\"dm.hello\","
                   "\"params\":{\"token\":\"tok_wave2_upload_42\",\"role\":\"ui\"}}");
    bf__rpc_handle_ws_msg(u64UiConn, DM_FALSE, au8Hello, (uint32)iHN, on_role_ws_capture,
                          &g_stUiWsCap);

    /* 4.1 BF-675 + P0-2：新库默认 allow_desktop_takeover=true；显式关闭后 stream_start/capture
     * 必须被 DM_PERM 拦截 */
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_CONTROL_POLICY, "{\"action\":\"get\"}",
                           &stResp),
             DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"allow_desktop_takeover\":true"));
    bf_api_local_rpc_resp_free(&stResp);

    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_CONTROL_POLICY,
                           "{\"action\":\"set\",\"allow_desktop_takeover\":false}", &stResp),
             DM_OK);
    bf_api_local_rpc_resp_free(&stResp);

    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_CU_ACTION,
                           "{\"target_device_id\":\"dev_wave2\",\"action\":\"stream_start\"}",
                           &stResp),
             DM_PERM);
    CHECK(NULL != strstr(stResp.pcJson, "allow_desktop_takeover"));
    bf_api_local_rpc_resp_free(&stResp);

    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_CU_ACTION,
                           "{\"target_device_id\":\"dev_wave2\",\"action\":\"capture\"}", &stResp),
             DM_PERM);
    bf_api_local_rpc_resp_free(&stResp);

    /* 开启 allow_desktop_takeover 后：CUA click + stream_start 生效，且 cua_frame 仅直发 UI
     * 不进重放环 */
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_CONTROL_POLICY,
                           "{\"action\":\"set\",\"allow_desktop_takeover\":true}", &stResp),
             DM_OK);
    bf_api_local_rpc_resp_free(&stResp);

    g_u32CuaExecCalls = 0u;
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_CU_ACTION,
                           "{\"proj_id\":1,\"bot_id\":1,\"turn_id\":1,"
                           "\"action\":\"click\",\"x\":100,\"y\":200,\"human_idle_ms\":60000}",
                           &stResp),
             DM_OK);
    CHECK(g_u32CuaExecCalls >= 1u);
    bf_api_local_rpc_resp_free(&stResp);

    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_CU_ACTION,
                           "{\"target_device_id\":\"dev_wave2\",\"action\":\"stream_start\"}",
                           &stResp),
             DM_OK);
    if (NULL != strstr(stResp.pcJson, "\"streaming\":true"))
    {
      CHECK(g_stUiWsCap.u32CuaFrameCount >= 1u);
      CHECK_EQ(g_stShellWsCap.u32CuaFrameCount, 0u);
      /* 核心红线：cua_frame 绝不进 bf_svc_push 2048 槽重放环 */
      CHECK_EQ(g_stPush.u32CuaFrameCount, 0u);
    }
    else if (NULL != strstr(stResp.pcJson, "\"unsupported\":true"))
    {
      CHECK(NULL != strstr(stResp.pcJson, "\"streaming\":false"));
      CHECK(NULL != strstr(stResp.pcJson, "\"permission_denied\":false"));
      CHECK(NULL != strstr(stResp.pcJson, "\"error_code\":\"DM_UNSUPPORTED\""));
      CHECK(g_stPush.u32CuaUnsupportedCount >= 1u);
    }
    else
    {
      CHECK(NULL != strstr(stResp.pcJson, "\"permission_denied\":true"));
      CHECK(NULL != strstr(stResp.pcJson, "\"streaming\":false"));
      CHECK(g_stPush.u32CuaPermDeniedCount >= 1u);
    }
    bf_api_local_rpc_resp_free(&stResp);

    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_CU_ACTION,
                           "{\"target_device_id\":\"dev_wave2\",\"action\":\"stream_stop\"}",
                           &stResp),
             DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"streaming\":false"));
    bf_api_local_rpc_resp_free(&stResp);

    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_CU_LEASE_RELEASE,
                           "{\"proj_id\":1,\"bot_id\":1}", &stResp),
             DM_OK);
    bf_api_local_rpc_resp_free(&stResp);

    /* 4.3 浏览器 CDP 双向桥接：仅发给 DM_ROLE_SHELL、CSPRNG req_id、非 Shell 伪造 bridge_reply 必拒
     */
    memset(&stCdpWait, 0, sizeof(stCdpWait));
    {
      const char *pcCdpReq =
          "{\"proj_id\":1,\"method\":\"Runtime.evaluate\",\"params\":{\"expression\":\"1+1\"}}";
      CHECK_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_BROWSER_CDP, pcCdpReq,
                                               strlen(pcCdpReq), on_rpc_done, &stCdpWait),
               DM_OK);
    }
    CHECK(DM_FALSE == stCdpWait.bDone);
    CHECK(g_stShellWsCap.u32BrowserCdpReqCount >= 1u);
    CHECK_EQ(g_stUiWsCap.u32BrowserCdpReqCount, 0u);
    CHECK_EQ(g_stPush.u32BrowserCdpReqCount, 0u);
    CHECK(0 == strncmp(g_stShellWsCap.acLastCdpReqID, "cdp_", 4u));
    CHECK_EQ(strlen(g_stShellWsCap.acLastCdpReqID), 36u); /* "cdp_" + 32 hex */

    /* P2-2：非 DM_ROLE_SHELL 伪造 bridge_reply 必须被 DM_PERM 硬拦截 */
    (void)snprintf(acReply, sizeof(acReply),
                   "{\"bridge_reply\":true,\"req_id\":\"%s\",\"ok\":true,"
                   "\"result\":{\"title\":\"EvilSpoof\"}}",
                   g_stShellWsCap.acLastCdpReqID);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_BROWSER_CDP, acReply, &stResp), DM_PERM);
    bf_api_local_rpc_resp_free(&stResp);
    CHECK(DM_FALSE == stCdpWait.bDone);

    /* 已认证 DM_ROLE_SHELL 经 WS 路径发送 bridge_reply(linkId=5650) 立即完成挂起请求 */
    {
      uint8 au8WsReply[512];
      int iRN = snprintf((char *)au8WsReply, sizeof(au8WsReply),
                         "{\"id\":11,\"link_id\":5650,\"params\":{\"bridge_reply\":true,"
                         "\"req_id\":\"%s\",\"ok\":true,\"result\":{\"title\":\"BotFlow\"}}}",
                         g_stShellWsCap.acLastCdpReqID);
      bf__rpc_handle_ws_msg(u64ShellConn, DM_FALSE, au8WsReply, (uint32)iRN, on_role_ws_capture,
                            &g_stShellWsCap);
    }
    CHECK(DM_TRUE == stCdpWait.bDone);
    CHECK_EQ(stCdpWait.iRc, DM_OK);
    CHECK(NULL != strstr(stCdpWait.stResp.pcJson, "\"title\":\"BotFlow\""));
    bf_api_local_rpc_resp_free(&stCdpWait.stResp);

    /* 4.3b BF-560 P1-1: Page.navigate 同步向 DM_ROLE_SHELL 与 DM_ROLE_UI 推送同条非敏感通知 */
    {
      rpc_wait_st stNavWait;
      uint32 u32ShellBefore = g_stShellWsCap.u32BrowserCdpReqCount;
      const char *pcNavReq = "{\"proj_id\":1,\"method\":\"Page.navigate\","
                             "\"params\":{\"url\":\"https://app.example.com/docs\"}}";
      memset(&stNavWait, 0, sizeof(stNavWait));
      CHECK_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_BROWSER_CDP, pcNavReq,
                                               strlen(pcNavReq), on_rpc_done, &stNavWait),
               DM_OK);
      CHECK(DM_FALSE == stNavWait.bDone);
      CHECK_EQ(g_stShellWsCap.u32BrowserCdpReqCount, u32ShellBefore + 1u);
      CHECK_EQ(g_stUiWsCap.u32BrowserCdpReqCount, 1u);
      CHECK_EQ(strcmp(g_stShellWsCap.acLastCdpMethod, "Page.navigate"), 0);
      CHECK_EQ(strcmp(g_stUiWsCap.acLastCdpMethod, "Page.navigate"), 0);
      CHECK_EQ(strcmp(g_stUiWsCap.acLastCdpUrl, "https://app.example.com/docs"), 0);
      CHECK_EQ(strcmp(g_stUiWsCap.acLastCdpReqID, g_stShellWsCap.acLastCdpReqID), 0);
      CHECK_EQ(g_stUiWsCap.u32BrowserAutofillReqCount, 0u);
      CHECK_EQ(g_stPush.u32BrowserCdpReqCount, 0u);
      {
        uint8 au8WsReply[512];
        int iRN = snprintf((char *)au8WsReply, sizeof(au8WsReply),
                           "{\"id\":13,\"link_id\":5650,\"params\":{\"bridge_reply\":true,"
                           "\"req_id\":\"%s\",\"ok\":true,\"result\":{\"frameId\":\"f1\"}}}",
                           g_stShellWsCap.acLastCdpReqID);
        bf__rpc_handle_ws_msg(u64ShellConn, DM_FALSE, au8WsReply, (uint32)iRN, on_role_ws_capture,
                              &g_stShellWsCap);
      }
      CHECK(DM_TRUE == stNavWait.bDone);
      CHECK_EQ(stNavWait.iRc, DM_OK);
      bf_api_local_rpc_resp_free(&stNavWait.stResp);
    }

    /* 4.4 P0-1 浏览器 Autofill：仅投递给 DM_ROLE_SHELL，UI 0 收到，push 2048 重放环 0 明文残留 */
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, (uint8)DM_FRAME_F_SENSITIVE, BF_RPC_SEC_VAULT_SUBMIT,
                           "{\"todo_id\":\"todo_af_w2\",\"vault_key\":\"bf_w2_site_pwd\","
                           "\"scope\":\"https://app.example.com\","
                           "\"secret_value\":\"SuperSecretPwd!99\"}",
                           &stResp),
             DM_OK);
    bf_api_local_rpc_resp_free(&stResp);

    memset(&stAfWait, 0, sizeof(stAfWait));
    {
      const char *pcAfReq = "{\"proj_id\":1,\"ref_id\":\"bf_w2_site_pwd\","
                            "\"expected_origin\":\"https://app.example.com\","
                            "\"target_url\":\"https://app.example.com/login\","
                            "\"selector\":\"input[type=password]\",\"await_bridge\":true}";
      CHECK_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, (uint8)DM_FRAME_F_SENSITIVE,
                                               BF_RPC_TOOL_BROWSER_AUTOFILL, pcAfReq,
                                               strlen(pcAfReq), on_rpc_done, &stAfWait),
               DM_OK);
      pump_loop_ms(30u);
    }
    CHECK(DM_FALSE == stAfWait.bDone);
    CHECK_EQ(g_stShellWsCap.u32BrowserAutofillReqCount, 1u);
    CHECK_EQ(g_stUiWsCap.u32BrowserAutofillReqCount, 0u);
    CHECK_EQ(g_stUiWsCap.u32SecretLeakCount, 0u);
    CHECK_EQ(g_stPush.u32BrowserAutofillReqCount, 0u);
    CHECK_EQ(g_stPush.u32SecretLeakCount, 0u);
    CHECK(0 == strncmp(g_stShellWsCap.acLastAutofillReqID, "af_", 3u));
    CHECK_EQ(strlen(g_stShellWsCap.acLastAutofillReqID), 35u); /* "af_" + 32 hex */

    /* 完整重放整个 bf_svc_push 2048 槽重放环，证明 0 明文密码、0 cua_frame 残留 */
    {
      uint32 u32Replayed = 0u;
      CHECK_EQ(push_replay_since(9001u, 0u, &u32Replayed), DM_OK);
      CHECK_EQ(g_stPush.u32SecretLeakCount, 0u);
      CHECK_EQ(g_stPush.u32BrowserAutofillReqCount, 0u);
      CHECK_EQ(g_stPush.u32CuaFrameCount, 0u);
    }

    /* 非 Shell 伪造 5652 bridge_reply 被 DM_PERM 拦截 */
    (void)snprintf(acReply, sizeof(acReply),
                   "{\"bridge_reply\":true,\"req_id\":\"%s\",\"ok\":true,\"filled\":99}",
                   g_stShellWsCap.acLastAutofillReqID);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, (uint8)DM_FRAME_F_SENSITIVE, BF_RPC_TOOL_BROWSER_AUTOFILL,
                           acReply, &stResp),
             DM_PERM);
    bf_api_local_rpc_resp_free(&stResp);
    CHECK(DM_FALSE == stAfWait.bDone);

    /* 已认证 DM_ROLE_SHELL 经 WS 路径发送 bridge_reply(linkId=5652) 唤醒完成 */
    {
      uint8 au8WsReply[512];
      int iRN = snprintf((char *)au8WsReply, sizeof(au8WsReply),
                         "{\"id\":12,\"link_id\":5652,\"params\":{\"bridge_reply\":true,"
                         "\"req_id\":\"%s\",\"ok\":true,\"filled\":1}}",
                         g_stShellWsCap.acLastAutofillReqID);
      bf__rpc_handle_ws_msg(u64ShellConn, DM_FALSE, au8WsReply, (uint32)iRN, on_role_ws_capture,
                            &g_stShellWsCap);
    }
    CHECK(DM_TRUE == stAfWait.bDone);
    CHECK_EQ(stAfWait.iRc, DM_OK);
    CHECK(NULL != strstr(stAfWait.stResp.pcJson, "\"filled\":1"));
    bf_api_local_rpc_resp_free(&stAfWait.stResp);

    /* 断开 Shell WS 连接后：autofill 与 CDP 必须 fail-closed 拒收，且绝不向 UI 发送 */
    bf__rpc_handle_ws_close(u64ShellConn);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, (uint8)DM_FRAME_F_SENSITIVE, BF_RPC_TOOL_BROWSER_AUTOFILL,
                           "{\"proj_id\":1,\"ref_id\":\"bf_w2_site_pwd\","
                           "\"expected_origin\":\"https://app.example.com\","
                           "\"target_url\":\"https://app.example.com/login\"}",
                           &stResp),
             DM_LINK_ERR_STATE);
    bf_api_local_rpc_resp_free(&stResp);
    CHECK_EQ(g_stUiWsCap.u32SecretLeakCount, 0u);
    CHECK_EQ(g_stPush.u32SecretLeakCount, 0u);

    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_BROWSER_CDP,
                           "{\"proj_id\":1,\"method\":\"Runtime.evaluate\","
                           "\"params\":{\"expression\":\"1+1\"}}",
                           &stResp),
             DM_LINK_ERR_STATE);
    bf_api_local_rpc_resp_free(&stResp);

    /* Shell 离线时 Page.navigate 也必须 fail-closed，且绝不向 UI 发送幽灵通知 */
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TOOL_BROWSER_CDP,
                           "{\"proj_id\":1,\"method\":\"Page.navigate\","
                           "\"params\":{\"url\":\"https://app.example.com/offline\"}}",
                           &stResp),
             DM_LINK_ERR_STATE);
    bf_api_local_rpc_resp_free(&stResp);
    CHECK_EQ(g_stUiWsCap.u32BrowserCdpReqCount, 1u);

    bf__rpc_handle_ws_close(u64UiConn);
  }

  /* ======================================================================== */
  /* 5. 大文件 21 MiB 流式 POST /file/upload + GET /file/<token>?thumb=1      */
  /* ======================================================================== */
  {
    tcp_http_job_st stJob;
    char acHdr[1024];
    char acSavedPath[512];
    char acSavedSha[128];
    char acSavedName[128];
    char acMode[32];
    struct stat stStat;
    const uint64 u64BigBytes = 21ULL * 1024ULL * 1024ULL; /* 21 MiB (> 20 MiB 阈值) */

    /* 5.1 未携带 Token 的上传必须被 401 拒收 */
    memset(&stJob, 0, sizeof(stJob));
    stJob.u16Port = u16HttpPort;
    (void)snprintf(acHdr, sizeof(acHdr),
                   "POST /file/upload HTTP/1.1\r\n"
                   "Host: 127.0.0.1:%u\r\n"
                   "X-BotFlow-Filename: unauth.bin\r\n"
                   "Content-Length: 16\r\n"
                   "Connection: close\r\n\r\n",
                   (unsigned)u16HttpPort);
    stJob.pcReqHeader = acHdr;
    stJob.u64BodyBytes = 16u;
    run_tcp_http_job(&stJob);
    CHECK_EQ(stJob.iHttpStatus, 401);
    free(stJob.pu8RespBodyCopy);

    /* 5.2 合法 X-BotFlow-Token 流式上传 21 MiB + 路径穿越文件名净化 */
    memset(&stJob, 0, sizeof(stJob));
    stJob.u16Port = u16HttpPort;
    (void)snprintf(acHdr, sizeof(acHdr),
                   "POST /file/upload HTTP/1.1\r\n"
                   "Host: 127.0.0.1:%u\r\n"
                   "X-BotFlow-Token: tok_wave2_upload_42\r\n"
                   "X-BotFlow-Filename: ..%%2F..%%2Fbig%%20video.mp4\r\n"
                   "X-BotFlow-Mime: video/mp4\r\n"
                   "X-BotFlow-Proj-Id: %lld\r\n"
                   "Content-Length: %llu\r\n"
                   "Connection: close\r\n\r\n",
                   (unsigned)u16HttpPort, (long long)i64ProjID, (unsigned long long)u64BigBytes);
    stJob.pcReqHeader = acHdr;
    stJob.u64BodyBytes = u64BigBytes;
    stJob.u8PatternSeed = 0x5Au;
    run_tcp_http_job(&stJob);
    CHECK_EQ(stJob.iHttpStatus, 200);
    CHECK(NULL != stJob.pu8RespBodyCopy);
    CHECK(DM_TRUE == json_str_copy((const char *)stJob.pu8RespBodyCopy, stJob.uRespBodyLen, "/path",
                                   acSavedPath, sizeof(acSavedPath)));
    CHECK(DM_TRUE == json_str_copy((const char *)stJob.pu8RespBodyCopy, stJob.uRespBodyLen,
                                   "/sha256", acSavedSha, sizeof(acSavedSha)));
    CHECK(DM_TRUE == json_str_copy((const char *)stJob.pu8RespBodyCopy, stJob.uRespBodyLen, "/name",
                                   acSavedName, sizeof(acSavedName)));
    CHECK(DM_TRUE == json_str_copy((const char *)stJob.pu8RespBodyCopy, stJob.uRespBodyLen,
                                   "/delivery_mode", acMode, sizeof(acMode)));
    CHECK(0 == strcmp(acMode, "path_ref"));
    CHECK(0 == strcmp(acSavedName, "big video.mp4"));
    CHECK(NULL == strstr(acSavedPath, ".."));
    CHECK_EQ(json_i64((const char *)stJob.pu8RespBodyCopy, stJob.uRespBodyLen, "/size_bytes", 0),
             (int64)u64BigBytes);
    CHECK(0 == strcmp(acSavedSha, stJob.acExpectedSha256));
    CHECK_EQ(stat(acSavedPath, &stStat), 0);
    CHECK_EQ((uint64)stStat.st_size, u64BigBytes);
    free(stJob.pu8RespBodyCopy);

    /* 5.3 图片原图与 ?thumb=1 缩略图 + 视频 ?thumb=1 严禁转码（原样字节返回） */
    {
      char acPngPath[384];
      char acMp4Path[384];
      const uint8 au8Mp4Bytes[16] = {0x00, 0x00, 0x00, 0x10, 'f',  't',  'y',  'p',
                                     'i',  's',  'o',  'm',  0x01, 0x02, 0x03, 0x04};
      bf_tool_preview_token_st stPngTok;
      bf_tool_preview_token_st stMp4Tok;

      (void)snprintf(acPngPath, sizeof(acPngPath), "%s/sample.png", acWork);
      (void)snprintf(acMp4Path, sizeof(acMp4Path), "%s/sample.mp4", acWork);
      CHECK_EQ(dm_fs_write_atomic(acPngPath, g_au8TinyPng, sizeof(g_au8TinyPng), 0600), DM_OK);
      CHECK_EQ(dm_fs_write_atomic(acMp4Path, au8Mp4Bytes, sizeof(au8Mp4Bytes), 0600), DM_OK);

      memset(&stPngTok, 0, sizeof(stPngTok));
      CHECK_EQ(bf_biz_tool_file_preview_token_issue(acWork, i64ProjID, acPngPath, 0, &stPngTok),
               DM_OK);

      /* GET 原图 */
      memset(&stJob, 0, sizeof(stJob));
      stJob.u16Port = u16HttpPort;
      (void)snprintf(acHdr, sizeof(acHdr),
                     "GET /file/%s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
                     stPngTok.acToken, (unsigned)u16HttpPort);
      stJob.pcReqHeader = acHdr;
      run_tcp_http_job(&stJob);
      CHECK_EQ(stJob.iHttpStatus, 200);
      CHECK_EQ(stJob.uRespBodyLen, sizeof(g_au8TinyPng));
      CHECK(0 == memcmp(stJob.pu8RespBodyCopy, g_au8TinyPng, sizeof(g_au8TinyPng)));
      free(stJob.pu8RespBodyCopy);

      /* GET ?thumb=1（同一 token 支持 3 次消费；返回有效 JPEG 缩略图或回退 PNG） */
      memset(&stJob, 0, sizeof(stJob));
      stJob.u16Port = u16HttpPort;
      (void)snprintf(
          acHdr, sizeof(acHdr),
          "GET /file/%s?thumb=1 HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
          stPngTok.acToken, (unsigned)u16HttpPort);
      stJob.pcReqHeader = acHdr;
      run_tcp_http_job(&stJob);
      CHECK_EQ(stJob.iHttpStatus, 200);
      CHECK(stJob.uRespBodyLen > 0u);
      CHECK((NULL != strstr(stJob.acRespBuf, "image/jpeg")) ||
            (NULL != strstr(stJob.acRespBuf, "image/png")));
      free(stJob.pu8RespBodyCopy);

      /* GET 视频 ?thumb=1：严禁转码，必须原样返回 16 字节 MP4 内容 */
      memset(&stMp4Tok, 0, sizeof(stMp4Tok));
      CHECK_EQ(bf_biz_tool_file_preview_token_issue(acWork, i64ProjID, acMp4Path, 0, &stMp4Tok),
               DM_OK);
      memset(&stJob, 0, sizeof(stJob));
      stJob.u16Port = u16HttpPort;
      (void)snprintf(
          acHdr, sizeof(acHdr),
          "GET /file/%s?thumb=1 HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
          stMp4Tok.acToken, (unsigned)u16HttpPort);
      stJob.pcReqHeader = acHdr;
      run_tcp_http_job(&stJob);
      CHECK_EQ(stJob.iHttpStatus, 200);
      CHECK_EQ(stJob.uRespBodyLen, sizeof(au8Mp4Bytes));
      CHECK(0 == memcmp(stJob.pu8RespBodyCopy, au8Mp4Bytes, sizeof(au8Mp4Bytes)));
      free(stJob.pu8RespBodyCopy);
    }
  }

  /* ======================================================================== */
  /* 6. Wave 1 (W1-A): BF-520 chat.snapshot presences + BF-521 续跑派发/回滚  */
  /*                   + BF-533 RPC 5931 新字段                               */
  /* ======================================================================== */
  {
    bf_api_rpc_resp_st stResp;
    bf_push_presence_set_st stPSet;
    bf_push_presence_st stPCur;
    w1a_chat_op_wait_st stW;
    bf_chat_msg_send_in_st stMsgIn;
    int64 i64W1BotID = 0;
    int64 i64W1ConvID = 0;
    int64 i64Turn1 = 0;
    int64 i64TurnCont = 0;
    char acReq[512];

    /* 6.1 创建测试 Bot & DM 会话 */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"proj_id\":%lld,\"name\":\"W1ABot\",\"vendor\":\"claude\","
                   "\"exec_device_id\":\"local\"}",
                   (long long)i64ProjID);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_CREATE, acReq, &stResp), DM_OK);
    i64W1BotID = json_i64(stResp.pcJson, stResp.uLen, "/id", 0);
    i64W1ConvID = json_i64(stResp.pcJson, stResp.uLen, "/dm_conv_id", 0);
    bf_api_local_rpc_resp_free(&stResp);
    CHECK(i64W1BotID > 0);
    CHECK(i64W1ConvID > 0);

    /* 6.2 BF-520 / S-02: chat.snapshot (5914) 携带 presences 数组 */
    memset(&stPSet, 0, sizeof(stPSet));
    stPSet.i64BotID = i64W1BotID;
    stPSet.eState = BF_BOT_ST_WAITING_USER;
    stPSet.i64ActiveConvID = i64W1ConvID;
    stPSet.pcWaitKind = "question";
    stPSet.pcWaitRefID = "td_snap_w1a";
    CHECK_EQ(push_presence_set(&stPSet), DM_OK);

    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_CHAT_SNAPSHOT, "{}", &stResp), DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"presences\":["));
    CHECK(NULL != strstr(stResp.pcJson, "\"state\":7"));
    CHECK(NULL != strstr(stResp.pcJson, "\"state_name\":\"WAITING_USER\""));
    CHECK(NULL != strstr(stResp.pcJson, "\"wait_kind\":\"question\""));
    CHECK(NULL != strstr(stResp.pcJson, "\"wait_ref_id\":\"td_snap_w1a\""));
    bf_api_local_rpc_resp_free(&stResp);

    memset(&stPSet, 0, sizeof(stPSet));
    stPSet.i64BotID = i64W1BotID;
    stPSet.eState = BF_BOT_ST_IDLE;
    CHECK_EQ(push_presence_set(&stPSet), DM_OK);

    /* 6.3 BF-521 (TC-L1-16): 无 pfOnDispatch 时续跑必须干净回滚，绝不锁死后续新消息 */
    memset(&stW, 0, sizeof(stW));
    CHECK(NULL == g_stBfChatMgr.stHooks.pfOnDispatch);
    CHECK_EQ(bf_chat_msg_continue(i64W1ConvID, i64W1BotID, w1a_on_dispatch_cb, &stW), DM_OK);
    while (DM_FALSE == stW.bDone)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    CHECK_EQ(stW.iRc, DM_UNSUPPORTED);
    CHECK_EQ(stW.i64TurnID, 0);
    pump_loop_ms(30u);

    /* 紧接着发一条普通消息：绝不被僵尸 starting 卡成 QUEUED */
    memset(&stMsgIn, 0, sizeof(stMsgIn));
    stMsgIn.i64ConvID = i64W1ConvID;
    stMsgIn.i64TargetBotID = i64W1BotID;
    stMsgIn.pcBodyText = "请继续上次中断的代码实现";
    memset(&stW, 0, sizeof(stW));
    CHECK_EQ(bf_chat_msg_send(&stMsgIn, w1a_on_msg_send, &stW), DM_OK);
    while (DM_FALSE == stW.bDone)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    CHECK_EQ(stW.iRc, DM_OK);
    CHECK_EQ(stW.eQState, BF_QSTATE_DISPATCHED);
    i64Turn1 = stW.i64TurnID;
    CHECK(i64Turn1 > 0);

    /* 将该轮收口为 error，模拟失败/中断尾回合 */
    memset(&stW, 0, sizeof(stW));
    CHECK_EQ(bf_chat_turn_finish(i64Turn1, i64W1ConvID, i64W1BotID, "timeout", "{}", "error",
                                 w1a_on_turn_finish_cb, &stW),
             DM_OK);
    while (DM_FALSE == stW.bDone)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    CHECK_EQ(stW.iRc, DM_OK);

    /* 6.4 BF-521 (TC-L1-15 & TC-L1-17): 注册 pfOnDispatch 后 RPC chat.msg.continue 精准派发 1 次 */
    /* Switch on the loop after turn completion. Re-init would race the sync DB worker. */
    memset(&g_stDispatchProbe, 0, sizeof(g_stDispatchProbe));
    g_stBfChatMgr.stHooks.pfOnDispatch = w1a_on_dispatch_probe;

    (void)snprintf(acReq, sizeof(acReq), "{\"conv_id\":%lld,\"bot_id\":%lld}",
                   (long long)i64W1ConvID, (long long)i64W1BotID);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_CONTINUE, acReq, &stResp), DM_OK);
    i64TurnCont = json_i64(stResp.pcJson, stResp.uLen, "/turn_id", 0);
    bf_api_local_rpc_resp_free(&stResp);
    CHECK(i64TurnCont > 0);
    CHECK_EQ(g_stDispatchProbe.u32Calls, 1u);
    CHECK_EQ(g_stDispatchProbe.i64LastTurnID, i64TurnCont);
    CHECK_EQ(g_stDispatchProbe.i64LastConvID, i64W1ConvID);
    CHECK_EQ(g_stDispatchProbe.i64LastBotID, i64W1BotID);
    CHECK('\0' != g_stDispatchProbe.acLastPrompt[0]);
    memset(&stPCur, 0, sizeof(stPCur));
    CHECK_EQ(push_presence_get(i64W1BotID, &stPCur), DM_OK);
    CHECK_EQ(stPCur.eState, BF_BOT_ST_STARTING);

    /* TC-L1-17: 活跃轮次期间重复 continue 必须被 DM_BUSY 安全拦截且不破坏当前轮次 */
    memset(&stW, 0, sizeof(stW));
    CHECK_EQ(bf_chat_msg_continue(i64W1ConvID, i64W1BotID, w1a_on_dispatch_cb, &stW), DM_OK);
    while (DM_FALSE == stW.bDone)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    CHECK_EQ(stW.iRc, DM_BUSY);
    CHECK_EQ(g_stDispatchProbe.u32Calls, 1u);

    /* 取消活跃续跑轮次并核验 DB status=aborted */
    memset(&stW, 0, sizeof(stW));
    CHECK_EQ(bf_chat_turn_cancel(i64TurnCont, i64W1BotID, w1a_on_rc_cb, &stW), DM_OK);
    while (DM_FALSE == stW.bDone)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    CHECK_EQ(stW.iRc, DM_OK);
    {
      w1a_turn_st_probe_st stTP;
      memset(&stTP, 0, sizeof(stTP));
      stTP.i64TurnID = i64TurnCont;
      CHECK_EQ(dm_db_submit(w1a_query_turn_status_db, w1a_query_turn_status_done, &stTP), DM_OK);
      while (DM_FALSE == stTP.bDone)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      }
      CHECK(0 == strcmp(stTP.acStatus, "aborted"));
    }

    /* 6.5 BF-533 / S-18: RPC 5931 chat.handoff.trigger 透传新字段并返回 deferred/handoff_seq/msg_id
     */
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"bot_id\":%lld,\"conv_id\":%lld,\"reason\":\"manual_ui\","
                   "\"summary\":\"RPC 5931 handoff test\",\"state_file\":\"/tmp/STATE.md\","
                   "\"must_read\":[\"a.md\",\"b.md\"],\"defer_after_turn\":false}",
                   (long long)i64W1BotID, (long long)i64W1ConvID);
    CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_CHAT_HANDOFF_TRIGGER, acReq, &stResp), DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"ok\":true"));
    CHECK(NULL != strstr(stResp.pcJson, "\"deferred\":false"));
    CHECK(json_i64(stResp.pcJson, stResp.uLen, "/handoff_seq", 0) >= 1);
    CHECK(json_i64(stResp.pcJson, stResp.uLen, "/msg_id", 0) > 0);
    bf_api_local_rpc_resp_free(&stResp);

    /* 6.6 Wave 1 L2a 跨切片联动 #1：W1-B ACP runner + perm 写 11 态 presence
     *     (THINKING / TOOL_CALLING / WAITING_USER / ERROR) -> W1-A bf_svc_push -> 5914 snapshot */
    {
      bf_api_acp_hooks_st stAcpHooks;
      bf_acp_slot_st *pstSlot = NULL;
      bf_acp_turn_runner_st *pstRun = NULL;
      bf_acp_update_ev_st stToolEv;
      dm_json_doc_t *pstPermDoc = NULL;
      int iJErr = 0;
      int64 i64L2aTurnID = 0;
      char acWaitRef[128];

      /* 创建真实活跃轮次，便于 runner_on_turn_done 完整落库并写 ERROR presence */
      memset(&stMsgIn, 0, sizeof(stMsgIn));
      stMsgIn.i64ConvID = i64W1ConvID;
      stMsgIn.i64TargetBotID = i64W1BotID;
      stMsgIn.pcBodyText = "L2a cross-slice ACP presence probe";
      memset(&stW, 0, sizeof(stW));
      CHECK_EQ(bf_chat_msg_send(&stMsgIn, w1a_on_msg_send, &stW), DM_OK);
      while (DM_FALSE == stW.bDone)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      }
      CHECK_EQ(stW.iRc, DM_OK);
      i64L2aTurnID = stW.i64TurnID;
      CHECK(i64L2aTurnID > 0);

      memset(&stAcpHooks, 0, sizeof(stAcpHooks));
      stAcpHooks.bDispatchToBiz = DM_TRUE;
      CHECK_EQ(bf_api_acp_init(&stAcpHooks), DM_OK);

      pstSlot = &g_stAcpMgr.astSlots[0];
      memset(pstSlot, 0, sizeof(*pstSlot));
      pstSlot->bUsed = DM_TRUE;
      pstSlot->u32SlotID = 1u;
      pstSlot->u32Gen = 1u;
      pstSlot->eState = BF_ACP_ST_READY;
      pstSlot->hProc = BF_PROC_H_INVALID;
      pstSlot->i64ProjID = i64ProjID;
      pstSlot->i64BotID = i64W1BotID;
      pstSlot->i64ConvID = i64W1ConvID;
      pstSlot->i64ActiveTurnID = i64L2aTurnID;

      pstRun = &g_astAcpRunners[0];
      memset(pstRun, 0, sizeof(*pstRun));
      pstRun->bUsed = DM_TRUE;
      pstRun->bPromptSent = DM_TRUE;
      pstRun->u32SlotID = 1u;
      pstRun->i64TurnID = i64L2aTurnID;
      pstRun->i64ConvID = i64W1ConvID;
      pstRun->i64BotID = i64W1BotID;
      (void)snprintf(pstRun->acDeviceID, sizeof(pstRun->acDeviceID), "local");

      /* 1) THINKING -> 5914 chat.snapshot */
      bf_acp__runner_on_thought_chunk(pstSlot, "L2a thinking step");
      CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_CHAT_SNAPSHOT, "{}", &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"presences\":["));
      CHECK(NULL != strstr(stResp.pcJson, "\"state\":5"));
      CHECK(NULL != strstr(stResp.pcJson, "\"state_name\":\"THINKING\""));
      bf_api_local_rpc_resp_free(&stResp);

      /* 2) TOOL_CALLING -> 5914 chat.snapshot */
      memset(&stToolEv, 0, sizeof(stToolEv));
      stToolEv.eKind = BF_ACP_U_TOOL_CALL;
      (void)snprintf(stToolEv.acToolID, sizeof(stToolEv.acToolID), "tc_l2a_1");
      (void)snprintf(stToolEv.acToolName, sizeof(stToolEv.acToolName), "run_command");
      (void)snprintf(stToolEv.acToolStatus, sizeof(stToolEv.acToolStatus), "running");
      bf_acp__runner_on_tool_call(pstSlot, &stToolEv);
      CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_CHAT_SNAPSHOT, "{}", &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"state\":6"));
      CHECK(NULL != strstr(stResp.pcJson, "\"state_name\":\"TOOL_CALLING\""));
      bf_api_local_rpc_resp_free(&stResp);

      /* 3) WAITING_USER (ACP permission wait) -> 5914 chat.snapshot -> reply 恢复 THINKING */
      {
        const char *pcPermJson =
            "{\"params\":{\"toolCall\":{\"title\":\"Run build\",\"kind\":\"execute\"},"
            "\"options\":[{\"optionId\":\"allow_once\",\"kind\":\"allow_once\"},"
            "{\"optionId\":\"reject_once\",\"kind\":\"reject_once\"}]}}";
        pstPermDoc = dm_json_read(pcPermJson, strlen(pcPermJson), 0u, &iJErr);
      }
      CHECK(NULL != pstPermDoc);
      bf_acp__handle_perm_request(pstSlot, dm_json_doc_root(pstPermDoc), 901, NULL);
      dm_json_doc_free(pstPermDoc);
      CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_CHAT_SNAPSHOT, "{}", &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"state\":7"));
      CHECK(NULL != strstr(stResp.pcJson, "\"state_name\":\"WAITING_USER\""));
      CHECK(NULL != strstr(stResp.pcJson, "\"wait_kind\":\"approval\""));
      bf_api_local_rpc_resp_free(&stResp);

      memset(&stPCur, 0, sizeof(stPCur));
      CHECK_EQ(push_presence_get(i64W1BotID, &stPCur), DM_OK);
      CHECK_EQ(stPCur.eState, BF_BOT_ST_WAITING_USER);
      CHECK(0 == strcmp(stPCur.acWaitKind, "approval"));
      CHECK('\0' != stPCur.acWaitRefID[0]);
      (void)snprintf(acWaitRef, sizeof(acWaitRef), "%s", stPCur.acWaitRefID);
      bf_acp_on_todo_reply(acWaitRef, "allow_once", NULL);
      memset(&stPCur, 0, sizeof(stPCur));
      CHECK_EQ(push_presence_get(i64W1BotID, &stPCur), DM_OK);
      CHECK_EQ(stPCur.eState, BF_BOT_ST_THINKING);
      (void)gate_todo_cancel(acWaitRef, "l2a_test_done");

      /* 4) ERROR (runner turn_done error) -> 5914 chat.snapshot */
      bf_acp__runner_on_turn_done(pstSlot, NULL, DM_TRUE, "L2A_ENGINE_ERR_42");
      pump_loop_ms(60u);
      CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_CHAT_SNAPSHOT, "{}", &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"state\":9"));
      CHECK(NULL != strstr(stResp.pcJson, "\"state_name\":\"ERROR\""));
      CHECK(NULL != strstr(stResp.pcJson, "\"error_summary\":\"L2A_ENGINE_ERR_42\""));
      bf_api_local_rpc_resp_free(&stResp);

      /* 5) QA-W1-02: chat.bot.update 修改 vendor/model 后主动清回 IDLE 并推进 presence_seq */
      {
        uint64 u64ErrSeq = 0u;
        char acUpdReq[256];
        memset(&stPCur, 0, sizeof(stPCur));
        CHECK_EQ(push_presence_get(i64W1BotID, &stPCur), DM_OK);
        CHECK_EQ(stPCur.eState, BF_BOT_ST_ERROR);
        u64ErrSeq = stPCur.u64PresenceSeq;
        (void)snprintf(acUpdReq, sizeof(acUpdReq),
                       "{\"id\":%lld,\"vendor\":\"agy\",\"model\":\"gemini-3-flash\"}",
                       (long long)i64W1BotID);
        CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_UPDATE, acUpdReq, &stResp), DM_OK);
        bf_api_local_rpc_resp_free(&stResp);
        memset(&stPCur, 0, sizeof(stPCur));
        CHECK_EQ(push_presence_get(i64W1BotID, &stPCur), DM_OK);
        CHECK_EQ(stPCur.eState, BF_BOT_ST_IDLE);
        CHECK('\0' == stPCur.acErrorSummary[0]);
        CHECK(stPCur.u64PresenceSeq > u64ErrSeq);
      }

      /* 6) QA-W1-06: sec.interaction.request 进 WAITING_USER -> sec.todo.answer 恢复 IDLE */
      {
        char acIntReq[384];
        char acAnsReq[384];
        char acIntTodo[65];
        dm_json_doc_t *pstIDoc = NULL;
        (void)snprintf(acIntReq, sizeof(acIntReq),
                       "{\"kind\":\"question\",\"proj_id\":%lld,\"conv_id\":%lld,\"bot_id\":%lld,"
                       "\"title\":\"QA-W1-06 Question\"}",
                       (long long)i64ProjID, (long long)i64W1ConvID, (long long)i64W1BotID);
        CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_SEC_INTERACTION_REQUEST, acIntReq, &stResp),
                 DM_OK);
        pstIDoc = dm_json_read(stResp.pcJson, strlen(stResp.pcJson), 0u, &iJErr);
        CHECK(NULL != pstIDoc);
        (void)snprintf(acIntTodo, sizeof(acIntTodo), "%s",
                       dm_json_str(dm_json_doc_root(pstIDoc), "/todo_id", ""));
        dm_json_doc_free(pstIDoc);
        bf_api_local_rpc_resp_free(&stResp);
        CHECK('\0' != acIntTodo[0]);

        memset(&stPCur, 0, sizeof(stPCur));
        CHECK_EQ(push_presence_get(i64W1BotID, &stPCur), DM_OK);
        CHECK_EQ(stPCur.eState, BF_BOT_ST_WAITING_USER);
        CHECK(0 == strcmp(stPCur.acWaitKind, "question"));
        CHECK(0 == strcmp(stPCur.acWaitRefID, acIntTodo));

        (void)snprintf(acAnsReq, sizeof(acAnsReq),
                       "{\"todo_id\":\"%s\",\"action\":\"allow_once\","
                       "\"answer_json\":\"{\\\"selected\\\":[\\\"opt_a\\\"]}\"}",
                       acIntTodo);
        CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_SEC_TODO_ANSWER, acAnsReq, &stResp), DM_OK);
        bf_api_local_rpc_resp_free(&stResp);
        memset(&stPCur, 0, sizeof(stPCur));
        CHECK_EQ(push_presence_get(i64W1BotID, &stPCur), DM_OK);
        CHECK_EQ(stPCur.eState, BF_BOT_ST_IDLE);
      }

      /* 7) QA-W1-05: task.decision.create -> sec.todo.answer 双向同步裁决 task_decision */
      {
        char acDecReq[512];
        char acAnsReq[384];
        char acListReq[128];
        char acTwinTodo[65];
        dm_json_doc_t *pstDDoc = NULL;
        int iJErr = DM_OK;
        (void)snprintf(acDecReq, sizeof(acDecReq),
                       "{\"proj_id\":%lld,\"conv_id\":%lld,\"bot_id\":%lld,"
                       "\"title\":\"QA-W1-05 Twin Sync\",\"context_text\":\"sync check\","
                       "\"options_json\":\"[{\\\"id\\\":\\\"opt_a\\\",\\\"label\\\":\\\"A\\\"}]\"}",
                       (long long)i64ProjID, (long long)i64W1ConvID, (long long)i64W1BotID);
        CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TASK_DECISION_CREATE, acDecReq, &stResp),
                 DM_OK);
        pstDDoc = dm_json_read(stResp.pcJson, strlen(stResp.pcJson), 0u, &iJErr);
        CHECK(NULL != pstDDoc);
        (void)snprintf(acTwinTodo, sizeof(acTwinTodo), "%s",
                       dm_json_str(dm_json_doc_root(pstDDoc), "/m4_todo_id", ""));
        dm_json_doc_free(pstDDoc);
        bf_api_local_rpc_resp_free(&stResp);
        CHECK('\0' != acTwinTodo[0]);

        (void)snprintf(acAnsReq, sizeof(acAnsReq),
                       "{\"todo_id\":\"%s\",\"action\":\"allow_once\","
                       "\"answer_json\":\"{\\\"answer_opt\\\":\\\"opt_a\\\"}\"}",
                       acTwinTodo);
        CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_SEC_TODO_ANSWER, acAnsReq, &stResp), DM_OK);
        bf_api_local_rpc_resp_free(&stResp);

        (void)snprintf(acListReq, sizeof(acListReq), "{\"proj_id\":%lld,\"status\":\"OPEN\"}",
                       (long long)i64ProjID);
        CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TASK_DECISION_LIST, acListReq, &stResp),
                 DM_OK);
        CHECK(NULL == strstr(stResp.pcJson, "QA-W1-05 Twin Sync"));
        bf_api_local_rpc_resp_free(&stResp);

        memset(&stPCur, 0, sizeof(stPCur));
        CHECK_EQ(push_presence_get(i64W1BotID, &stPCur), DM_OK);
        CHECK_EQ(stPCur.eState, BF_BOT_ST_IDLE);
      }

      pstSlot->bUsed = DM_FALSE;
      bf_api_acp_fini();
      pump_loop_ms(40u);
    }

    /* ====================================================================== */
    /* 8. W2-C Local RPC 回归：BF-524 / BF-525 / BF-537 / BF-539 / W1 P2      */
    /* ====================================================================== */
    {
      int64 i64AssetID = 0;
      char acWtDir[320];

      /* BF-524: task.pause(project) -> task.list 顶层返 paused_scopes -> task.resume 清除 */
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"scope\":\"project\",\"scope_id\":\"%lld\",\"proj_id\":%lld,"
                     "\"reason\":\"w2c freeze\"}",
                     (long long)i64ProjID, (long long)i64ProjID);
      CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TASK_PAUSE, acReq, &stResp), DM_OK);
      bf_api_local_rpc_resp_free(&stResp);

      (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld}", (long long)i64ProjID);
      CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TASK_LIST, acReq, &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"paused_scopes\":["));
      CHECK(NULL != strstr(stResp.pcJson, "w2c freeze"));
      bf_api_local_rpc_resp_free(&stResp);

      (void)snprintf(acReq, sizeof(acReq),
                     "{\"scope\":\"project\",\"scope_id\":\"%lld\",\"proj_id\":%lld}",
                     (long long)i64ProjID, (long long)i64ProjID);
      CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TASK_RESUME, acReq, &stResp), DM_OK);
      bf_api_local_rpc_resp_free(&stResp);

      /* BF-525: acct.asset.list 返 spec_json + acct.asset.delete 兼容 asset_id */
      CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_ACCT_ASSET_UPSERT,
                             "{\"kind\":\"mcp\",\"name\":\"w2c_mcp\",\"source\":\"custom\","
                             "\"spec_json\":\"{\\\"transport\\\":\\\"http\\\","
                             "\\\"url\\\":\\\"https://w2c.test/mcp\\\"}\"}",
                             &stResp),
               DM_OK);
      i64AssetID = json_i64(stResp.pcJson, stResp.uLen, "/id", 0);
      CHECK(i64AssetID > 0);
      bf_api_local_rpc_resp_free(&stResp);

      CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_ACCT_ASSET_LIST, "{\"kind\":\"mcp\"}", &stResp),
               DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"spec_json\":"));
      CHECK(NULL != strstr(stResp.pcJson, "https://w2c.test/mcp"));
      bf_api_local_rpc_resp_free(&stResp);

      (void)snprintf(acReq, sizeof(acReq), "{\"asset_id\":%lld}", (long long)i64AssetID);
      CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_ACCT_ASSET_DELETE, acReq, &stResp), DM_OK);
      bf_api_local_rpc_resp_free(&stResp);

      /* BF-537: task.schedule.upsert(timezone) -> task.schedule.list 序列化 5 新字段 */
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"proj_id\":%lld,\"bot_id\":%lld,\"expr\":\"0 9 * * *\","
                     "\"timezone\":\"UTC\",\"prompt\":\"w2c sched check\",\"enabled\":true}",
                     (long long)i64ProjID, (long long)i64BotID);
      CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TASK_SCHEDULE_UPSERT, acReq, &stResp), DM_OK);
      bf_api_local_rpc_resp_free(&stResp);

      (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld}", (long long)i64ProjID);
      CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TASK_SCHEDULE_LIST, acReq, &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"timezone\":\"UTC\""));
      CHECK(NULL != strstr(stResp.pcJson, "\"last_status\":"));
      CHECK(NULL != strstr(stResp.pcJson, "\"run_count\":"));
      CHECK(NULL != strstr(stResp.pcJson, "\"skip_count\":"));
      bf_api_local_rpc_resp_free(&stResp);

      /* BF-539: dev.bot_work_dir.set/get 本机读写 + 远端 device_id 走 peer_proxy */
      (void)snprintf(acWtDir, sizeof(acWtDir), "%s/wt_bot_rpc", acDir);
      CHECK_EQ(dm_fs_mkdir_p(acWtDir, 0700), DM_OK);
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"bot_uid\":\"bu_w2c_1\",\"device_id\":\"dev_wave2\","
                     "\"local_work_dir\":\"%s\"}",
                     acWtDir);
      CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_DEV_BOT_WORK_DIR_SET, acReq, &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "wt_bot_rpc"));
      CHECK(NULL != strstr(stResp.pcJson, "\"path_exists\":true"));
      bf_api_local_rpc_resp_free(&stResp);

      CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_DEV_BOT_WORK_DIR_GET,
                             "{\"bot_uid\":\"bu_w2c_1\",\"device_id\":\"dev_wave2\"}", &stResp),
               DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "wt_bot_rpc"));
      bf_api_local_rpc_resp_free(&stResp);

      CHECK(DM_OK !=
            dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_DEV_BOT_WORK_DIR_GET,
                          "{\"bot_uid\":\"bu_w2c_1\",\"device_id\":\"dev_remote_offline\"}",
                          &stResp));
      bf_api_local_rpc_resp_free(&stResp);

      /* W1 P2: sec.todo.answer 兼容 /selected_ids/0 与 /free_text */
      {
        char acDecReq[512];
        char acAnsReq[512];
        char acListReq[128];
        char acTwinTodo[65];
        dm_json_doc_t *pstDDoc = NULL;
        int iJErr = DM_OK;
        (void)snprintf(acDecReq, sizeof(acDecReq),
                       "{\"proj_id\":%lld,\"conv_id\":%lld,\"bot_id\":%lld,"
                       "\"title\":\"W1P2 SelectedIds\",\"context_text\":\"compat check\","
                       "\"options_json\":\"[{\\\"id\\\":\\\"opt_b\\\",\\\"label\\\":\\\"B\\\"}]\"}",
                       (long long)i64ProjID, (long long)i64ConvID, (long long)i64BotID);
        CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TASK_DECISION_CREATE, acDecReq, &stResp),
                 DM_OK);
        pstDDoc = dm_json_read(stResp.pcJson, strlen(stResp.pcJson), 0u, &iJErr);
        CHECK(NULL != pstDDoc);
        (void)snprintf(acTwinTodo, sizeof(acTwinTodo), "%s",
                       dm_json_str(dm_json_doc_root(pstDDoc), "/m4_todo_id", ""));
        dm_json_doc_free(pstDDoc);
        bf_api_local_rpc_resp_free(&stResp);

        (void)snprintf(acAnsReq, sizeof(acAnsReq),
                       "{\"todo_id\":\"%s\",\"action\":\"allow_once\","
                       "\"answer_json\":\"{\\\"selected_ids\\\":[\\\"opt_b\\\"],"
                       "\\\"free_text\\\":\\\"w1p2_free_note\\\"}\"}",
                       acTwinTodo);
        CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_SEC_TODO_ANSWER, acAnsReq, &stResp), DM_OK);
        bf_api_local_rpc_resp_free(&stResp);

        (void)snprintf(acListReq, sizeof(acListReq), "{\"proj_id\":%lld,\"status\":\"ANSWERED\"}",
                       (long long)i64ProjID);
        CHECK_EQ(dispatch_sync(DM_ROLE_UI, 0u, BF_RPC_TASK_DECISION_LIST, acListReq, &stResp),
                 DM_OK);
        CHECK(NULL != strstr(stResp.pcJson, "\"answer_opt\":\"opt_b\""));
        CHECK(NULL != strstr(stResp.pcJson, "\"answer_note\":\"w1p2_free_note\""));
        bf_api_local_rpc_resp_free(&stResp);
      }
    }
  }

  test_w3_s1a_rpc_and_peer_stream(acDir, i64ProjID);

  /* 优雅清理与 0 字节泄漏校验 */
  drain_loop();
  g_stBfChatMgr.stHooks.pfOnDispatch = NULL;
  bf_api_local_rpc_fini();
  bf_biz_cluster_fini();
  bf_biz_tool_fini();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_usage_fini();
  bf_svc_sec_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  bf_svc_proc_fini();
  dm_db_close();
  dm_link_fini();
  drain_loop();
  (void)dm_fs_rm_rf(acDir);
  CHECK_EQ(dm_loop_close(dm_default_loop()), 0);

  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
  }
  CHECK_EQ(dm_mem_leaked_bytes(), 0u);
  (void)fprintf(stdout, "[PASS] test_wave2_rpc (W1 harden + import/export + direct sync + "
                        "CUA/CDP/Autofill + 21MiB HTTP stream upload + thumb=1, 0 leaks)\n");
  return 0;
}
