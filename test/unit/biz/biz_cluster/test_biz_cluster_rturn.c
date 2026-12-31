/**
 ******************************************************************************
 * @file    test_biz_cluster_rturn.c
 * @brief   BF-448 (W1-T4) 跨机 Bot 实时流式、跨机取消、双内存表去重与防串写会话单测：
 *          1. 发起端缺失 bot_uid/conv_uid 强制拒发并收口 error；
 *          2. 执行端未同步 conv_uid 严禁回退串写本地无辜会话（500ms 重试 1 次后明确失败；
 *             若 500ms 内同步落盘则精准解析 local_conv_id 成功拉起）；
 *          3. 执行端 6409 重复派发幂等去重返回 {"accepted":true,"dedup":true}；
 *          4. 发起端 6410 stream_event=true 透传 BF_TOPIC_TURN_STREAM 并刷新 presence，
 *             不触发终态 turn_finish；
 *          5. 执行端 runner 实时流式：phase/tool_step 立即带 origin ID 发出，delta/thinking
 *             80ms 合并节流（切换 kind、满 1024B 或轮末立即 flush）；
 *          6. 执行端 6423 带 origin_device_id 精准取消对应远端 ACP runner，绝不误动本地 DB
 *             同名自增 turn_id；
 *          7. 发起端 5380 无本地 runner 时触发 pfRemoteCancel；
 *          8. 发起端在途追踪表 g_astOutRTurns、bf_cluster_rturn_has_active 与 peer_lost 收口。
 ******************************************************************************
 */

#include "api/agent_acp/bf_api_acp.h"
#include "../../common/bf_test_rpc_sync.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/usage/bf_svc_catalog.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
extern int bf_svc_push_sub_add(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32TopicMask);
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#define bf_test_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define bf_test_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
#endif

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

static void pump_ms(uint32 u32Ms)
{
  uint64 u64End = dm_hrtime() + ((uint64)u32Ms * 1000000ULL);
  while (dm_hrtime() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf_test_sleep_ms(2u);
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

/* ========================================================================== */
/* 测试捕获上下文                                                              */
/* ========================================================================== */

typedef struct test_stream_rec
{
  char acOrigin[64];
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  char acTag[32];
  char acPayload[2048];
} test_stream_rec_st;

typedef struct test_rturn_cap
{
  /* Push capture */
  uint32 u32PushStreamCnt;
  char acLastPushStream[2048];
  bool_t bSawUidMissing;
  bool_t bSawPeerOffline;
  bool_t bSawHelloStream;

  /* Incoming exec capture */
  uint32 u32ExecCnt;
  bf_cluster_rturn_exec_st stLastExec;

  /* ACP remote stream capture */
  uint32 u32RStreamCnt;
  test_stream_rec_st astRStream[32];

  /* ACP remote finish capture */
  uint32 u32RFinishCnt;
  char acLastFinishStatus[32];
  char acLastFinishReply[512];

  /* ACP remote cancel capture */
  uint32 u32RCancelCnt;
  int64 i64LastCancelTurn;
  int64 i64LastCancelBot;

  /* RPC 6423 remote cancel capture */
  uint32 u32RpcRemoteCancelCnt;
  char acRpcCancelOrigin[64];
  int64 i64RpcCancelTurn;
  char acRpcCancelBotUid[64];
} test_rturn_cap_st;

static test_rturn_cap_st g_stCap;

static int on_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                        dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)u64ConnID;
  (void)pvUser;
  if (((uint16)BF_TOPIC_TURN_STREAM == u16TopicID) && (NULL != pvJson) && (u32Len > 0u))
  {
    size_t uCopy = (u32Len < sizeof(g_stCap.acLastPushStream) - 1u)
                       ? u32Len
                       : (sizeof(g_stCap.acLastPushStream) - 1u);
    memcpy(g_stCap.acLastPushStream, pvJson, uCopy);
    g_stCap.acLastPushStream[uCopy] = '\0';
    if (NULL != strstr(g_stCap.acLastPushStream, "REMOTE_UID_MISSING"))
    {
      g_stCap.bSawUidMissing = DM_TRUE;
    }
    if (NULL != strstr(g_stCap.acLastPushStream, "PEER_OFFLINE"))
    {
      g_stCap.bSawPeerOffline = DM_TRUE;
    }
    if (NULL != strstr(g_stCap.acLastPushStream, "hello_stream"))
    {
      g_stCap.bSawHelloStream = DM_TRUE;
    }
    g_stCap.u32PushStreamCnt++;
  }
  return DM_OK;
}

static void on_local_exec_cb(dm_in const bf_cluster_rturn_exec_st *pstReq, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL != pstReq)
  {
    g_stCap.stLastExec = *pstReq;
    g_stCap.stLastExec.pcPrompt = NULL;
    g_stCap.stLastExec.pcAttachJson = NULL;
    g_stCap.u32ExecCnt++;
  }
}

static void on_rpc_remote_turn_dispatch(dm_in const char *pcOriginDeviceID, dm_in int64 i64TurnID,
                                        dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                        dm_in const char *pcBotUid, dm_in const char *pcConvUid,
                                        dm_in const char *pcPrompt, dm_in const char *pcAttachJson,
                                        dm_io void *pvUser)
{
  (void)pvUser;
  bf_cluster_rturn_on_incoming(pcOriginDeviceID, i64TurnID, i64ConvID, i64BotID, pcBotUid,
                               pcConvUid, pcPrompt, pcAttachJson, on_local_exec_cb, NULL);
}

static int on_rpc_remote_turn_cancel(dm_in const char *pcOriginDeviceID,
                                     dm_in int64 i64OriginTurnID, dm_in const char *pcBotUid,
                                     dm_io void *pvUser)
{
  (void)pvUser;
  g_stCap.u32RpcRemoteCancelCnt++;
  (void)snprintf(g_stCap.acRpcCancelOrigin, sizeof(g_stCap.acRpcCancelOrigin), "%s",
                 (NULL != pcOriginDeviceID) ? pcOriginDeviceID : "");
  g_stCap.i64RpcCancelTurn = i64OriginTurnID;
  (void)snprintf(g_stCap.acRpcCancelBotUid, sizeof(g_stCap.acRpcCancelBotUid), "%s",
                 (NULL != pcBotUid) ? pcBotUid : "");
  return bf_acp_cancel_remote_turn(pcOriginDeviceID, i64OriginTurnID, pcBotUid);
}

static void on_acp_remote_stream(dm_in const char *pcOriginDev, dm_in int64 i64OriginTurnID,
                                 dm_in int64 i64OriginConvID, dm_in int64 i64OriginBotID,
                                 dm_in const char *pcTag, dm_in const char *pcPayloadJson,
                                 dm_in size_t uPayloadLen, dm_io void *pvUser)
{
  (void)pvUser;
  if (g_stCap.u32RStreamCnt < 32u)
  {
    test_stream_rec_st *pstR = &g_stCap.astRStream[g_stCap.u32RStreamCnt];
    size_t uCopy =
        (uPayloadLen < sizeof(pstR->acPayload) - 1u) ? uPayloadLen : (sizeof(pstR->acPayload) - 1u);
    memset(pstR, 0, sizeof(*pstR));
    (void)snprintf(pstR->acOrigin, sizeof(pstR->acOrigin), "%s",
                   (NULL != pcOriginDev) ? pcOriginDev : "");
    pstR->i64TurnID = i64OriginTurnID;
    pstR->i64ConvID = i64OriginConvID;
    pstR->i64BotID = i64OriginBotID;
    (void)snprintf(pstR->acTag, sizeof(pstR->acTag), "%s", (NULL != pcTag) ? pcTag : "");
    if ((NULL != pcPayloadJson) && (uCopy > 0u))
    {
      memcpy(pstR->acPayload, pcPayloadJson, uCopy);
      pstR->acPayload[uCopy] = '\0';
    }
  }
  g_stCap.u32RStreamCnt++;
}

static void on_acp_remote_finish(dm_in const bf_cluster_rturn_finish_in_st *pstIn,
                                 dm_io void *pvUser)
{
  const char *pcStatus = (NULL != pstIn) ? pstIn->pcStatus : NULL;
  const char *pcReplyText = (NULL != pstIn) ? pstIn->pcReplyText : NULL;
  (void)pvUser;
  g_stCap.u32RFinishCnt++;
  (void)snprintf(g_stCap.acLastFinishStatus, sizeof(g_stCap.acLastFinishStatus), "%s",
                 (NULL != pcStatus) ? pcStatus : "");
  (void)snprintf(g_stCap.acLastFinishReply, sizeof(g_stCap.acLastFinishReply), "%s",
                 (NULL != pcReplyText) ? pcReplyText : "");
}

static int on_acp_remote_cancel(dm_in int64 i64TurnID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)pvUser;
  g_stCap.u32RCancelCnt++;
  g_stCap.i64LastCancelTurn = i64TurnID;
  g_stCap.i64LastCancelBot = i64BotID;
  return DM_OK;
}

/* ========================================================================== */
/* DB 辅助查询/插入                                                            */
/* ========================================================================== */

typedef struct db_turn_status_ctx
{
  int64 i64TurnID;
  char acStatus[32];
  bool_t bDone;
} db_turn_status_ctx_st;

static int db_query_turn_status_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  db_turn_status_ctx_st *pstC = (db_turn_status_ctx_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  if (DM_OK == dm_db_prep(pstDb, "SELECT status FROM chat_turn WHERE id=?1;", &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstC->i64TurnID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      const char *pcS = dm_db_col_text(pstStmt, 0);
      (void)snprintf(pstC->acStatus, sizeof(pstC->acStatus), "%s", (NULL != pcS) ? pcS : "");
    }
    dm_db_finalize(pstStmt);
  }
  return DM_OK;
}

static void db_query_turn_status_done(dm_in int iRc, dm_io void *pvUser)
{
  db_turn_status_ctx_st *pstC = (db_turn_status_ctx_st *)pvUser;
  (void)iRc;
  pstC->bDone = DM_TRUE;
}

static int query_turn_status(int64 i64TurnID, char acOut[32])
{
  db_turn_status_ctx_st stC;
  memset(&stC, 0, sizeof(stC));
  stC.i64TurnID = i64TurnID;
  if (DM_OK != dm_db_submit(db_query_turn_status_job, db_query_turn_status_done, &stC))
  {
    return DM_IO;
  }
  while (DM_FALSE == stC.bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf_test_sleep_ms(2u);
  }
  (void)snprintf(acOut, 32u, "%s", stC.acStatus);
  return DM_OK;
}

typedef struct db_conv_uid_ctx
{
  int64 i64ConvID;
  int64 i64BotID;
  char acConvUid[64];
  char acBotUid[64];
  bool_t bDone;
} db_conv_uid_ctx_st;

static int db_get_uids_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  db_conv_uid_ctx_st *pstC = (db_conv_uid_ctx_st *)pvUser;
  if (pstC->i64BotID > 0)
  {
    (void)bf_chat_bot_get_uid_db(pstDb, pstC->i64BotID, pstC->acBotUid, sizeof(pstC->acBotUid));
  }
  if (pstC->i64ConvID > 0)
  {
    (void)bf_chat_conv_get_uid_db(pstDb, pstC->i64ConvID, pstC->acConvUid, sizeof(pstC->acConvUid));
  }
  return DM_OK;
}

static void db_get_uids_done(dm_in int iRc, dm_io void *pvUser)
{
  db_conv_uid_ctx_st *pstC = (db_conv_uid_ctx_st *)pvUser;
  (void)iRc;
  pstC->bDone = DM_TRUE;
}

static int query_uids(int64 i64BotID, int64 i64ConvID, char acBotUid[64], char acConvUid[64])
{
  db_conv_uid_ctx_st stC;
  memset(&stC, 0, sizeof(stC));
  stC.i64BotID = i64BotID;
  stC.i64ConvID = i64ConvID;
  if (DM_OK != dm_db_submit(db_get_uids_job, db_get_uids_done, &stC))
  {
    return DM_IO;
  }
  while (DM_FALSE == stC.bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf_test_sleep_ms(2u);
  }
  if (NULL != acBotUid)
  {
    (void)snprintf(acBotUid, 64u, "%s", stC.acBotUid);
  }
  if (NULL != acConvUid)
  {
    (void)snprintf(acConvUid, 64u, "%s", stC.acConvUid);
  }
  return DM_OK;
}

typedef struct db_insert_conv_ctx
{
  int64 i64ProjID;
  char acConvUid[64];
  int64 i64ConvID;
  bool_t bDone;
} db_insert_conv_ctx_st;

static int db_insert_conv_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  db_insert_conv_ctx_st *pstC = (db_insert_conv_ctx_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  if (DM_OK ==
      dm_db_prep(pstDb,
                 "INSERT INTO chat_conv(conv_uid, proj_id, kind, title, created_ms, updated_ms) "
                 "VALUES(?1, ?2, 'named_group', 'SyncedConv', 1000, 1000);",
                 &pstStmt))
  {
    (void)dm_db_bind_text(pstStmt, 1, pstC->acConvUid, -1);
    (void)dm_db_bind_int64(pstStmt, 2, pstC->i64ProjID);
    (void)dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  pstC->i64ConvID = bf_chat_conv_find_id_by_uid_db(pstDb, pstC->acConvUid);
  return DM_OK;
}

static void db_insert_conv_done(dm_in int iRc, dm_io void *pvUser)
{
  db_insert_conv_ctx_st *pstC = (db_insert_conv_ctx_st *)pvUser;
  (void)iRc;
  pstC->bDone = DM_TRUE;
}

typedef struct bot_create_wait
{
  bool_t bDone;
  int iRc;
  bf_chat_bot_create_out_st stOut;
} bot_create_wait_st;

static void on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                           dm_io void *pvUser)
{
  bot_create_wait_st *pstW = (bot_create_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->bDone = DM_TRUE;
}

typedef struct msg_send_wait
{
  bool_t bDone;
  int iRc;
  bf_chat_msg_send_out_st stOut;
} msg_send_wait_st;

static void on_msg_sent(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut,
                        dm_io void *pvUser)
{
  msg_send_wait_st *pstW = (msg_send_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->bDone = DM_TRUE;
}

typedef struct acp_rpc_wait
{
  bool_t bDone;
  int iRc;
  char acResp[256];
} acp_rpc_wait_st;

static void on_acp_rpc_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                            dm_io void *pvUser)
{
  acp_rpc_wait_st *pstW = (acp_rpc_wait_st *)pvUser;
  pstW->iRc = iRc;
  if ((NULL != pcRespJson) && (uRespLen > 0u))
  {
    size_t uCopy = (uRespLen < sizeof(pstW->acResp) - 1u) ? uRespLen : (sizeof(pstW->acResp) - 1u);
    memcpy(pstW->acResp, pcRespJson, uCopy);
    pstW->acResp[uCopy] = '\0';
  }
  pstW->bDone = DM_TRUE;
}

static int dispatch_rpc(uint32 u32Role, uint32 u32LinkID, const char *pcJson,
                        bf_api_rpc_resp_st *pstResp)
{
  return bf_api_local_rpc_dispatch(u32Role, 0u, u32LinkID, pcJson, strlen(pcJson), pstResp);
}

static int run_mock_acp_server(void)
{
  char acLine[4096];
  char acBig[1060];

  memset(acBig, 'Z', sizeof(acBig) - 1u);
  acBig[sizeof(acBig) - 1u] = '\0';
  while (NULL != fgets(acLine, (int)sizeof(acLine), stdin))
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstD = dm_json_read(acLine, strlen(acLine), 65536u, &iErr);
    const dm_json_val_t *pstR = NULL;
    const char *pcMethod = NULL;
    int64 i64ID = 0;

    if (NULL == pstD)
    {
      continue;
    }
    pstR = dm_json_doc_root(pstD);
    pcMethod = dm_json_str(pstR, "/method", "");
    i64ID = dm_json_int(pstR, "/id", 0);
    if (0 == strcmp(pcMethod, "initialize"))
    {
      (void)printf("{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"protocolVersion\":1,"
                   "\"agentCapabilities\":{\"loadSession\":false}}}\n",
                   (long long)i64ID);
      (void)fflush(stdout);
    }
    else if (0 == strcmp(pcMethod, "session/new"))
    {
      (void)printf("{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"sessionId\":\"sess_t4\"}}\n",
                   (long long)i64ID);
      (void)fflush(stdout);
    }
    else if (0 == strcmp(pcMethod, "session/prompt"))
    {
      /* 1. 两个连续 thinking 分片（应合并） */
      (void)printf(
          "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
          "\"sessionId\":\"sess_t4\",\"update\":{\"sessionUpdate\":"
          "\"agent_thought_chunk\",\"content\":{\"type\":\"text\",\"text\":\"th1-\"}}}}\n");
      (void)printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                   "\"sessionId\":\"sess_t4\",\"update\":{\"sessionUpdate\":"
                   "\"agent_thought_chunk\",\"content\":{\"type\":\"text\",\"text\":\"th2\"}}}}\n");
      /* 2. tool_call 立即 flush thinking 并立刻发 tool_step */
      (void)printf(
          "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
          "\"sessionId\":\"sess_t4\",\"update\":{\"sessionUpdate\":\"tool_call\","
          "\"toolCallId\":\"tc_1\",\"title\":\"ReadFile\",\"status\":\"in_progress\"}}}\n");
      /* 3. 两个小 delta 合并，等 130ms 由 80ms 定时器合并发出 */
      (void)printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                   "\"sessionId\":\"sess_t4\",\"update\":{\"sessionUpdate\":"
                   "\"agent_message_chunk\",\"content\":{\"type\":\"text\",\"text\":\"hel\"}}}}\n");
      (void)printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                   "\"sessionId\":\"sess_t4\",\"update\":{\"sessionUpdate\":"
                   "\"agent_message_chunk\",\"content\":{\"type\":\"text\",\"text\":\"lo\"}}}}\n");
      (void)fflush(stdout);
      bf_test_sleep_ms(130u);
      /* 4. 超过 1024B 的大分片立即 flush */
      (void)printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                   "\"sessionId\":\"sess_t4\",\"update\":{\"sessionUpdate\":"
                   "\"agent_message_chunk\",\"content\":{\"type\":\"text\",\"text\":\"%s\"}}}}\n",
                   acBig);
      /* 5. 末尾小分片在轮末结果前立即 flush */
      (void)printf(
          "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
          "\"sessionId\":\"sess_t4\",\"update\":{\"sessionUpdate\":"
          "\"agent_message_chunk\",\"content\":{\"type\":\"text\",\"text\":\"!tail\"}}}}\n");
      (void)printf("{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\"}}\n",
                   (long long)i64ID);
      (void)fflush(stdout);
    }
    dm_json_doc_free(pstD);
  }
  return 0;
}

int main(int argc, char **argv)
{
  char acTmp[256];
  char acDir[320];
  char acDbPath[384];
  char acMockSh[384];
  size_t uTmpLen = sizeof(acTmp);
  bf_svc_push_hooks_st stPushHooks;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_acp_hooks_st stAcpHooks;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_api_rpc_resp_st stResp;
  int64 i64ProjID = 0;
  int64 i64BotID = 0;
  int64 i64ConvID = 0;
  char acBotUid[64];
  char acConvUid[64];
  int iRc = 0;

  if ((argc >= 2) && (0 == strcmp(argv[1], "--mock-acp")))
  {
    return run_mock_acp_server();
  }

  memset(&g_stCap, 0, sizeof(g_stCap));
  memset(acTmp, 0, sizeof(acTmp));
  if (0 != dm_os_tmpdir(acTmp, &uTmpLen))
  {
    (void)snprintf(acTmp, sizeof(acTmp), "/tmp");
  }
  (void)snprintf(acDir, sizeof(acDir), "%s/bf_test_rturn_%llu", acTmp,
                 (unsigned long long)dm_hrtime());
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/rturn.db", acDir);
#ifdef _WIN32
  (void)snprintf(acMockSh, sizeof(acMockSh), "%s\\mock_claude.cmd", acDir);
  {
    size_t uK = 0u;
    for (uK = 0u; '\0' != acMockSh[uK]; uK++)
    {
      if ('/' == acMockSh[uK])
      {
        acMockSh[uK] = '\\';
      }
    }
  }
#else
  (void)snprintf(acMockSh, sizeof(acMockSh), "%s/mock_claude.sh", acDir);
#endif
  CHECK_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);

  dm_set_init_phase(DM_TRUE);
  CHECK_EQ(dm_db_open(acDbPath), DM_OK);
  CHECK_EQ(bf_svc_proc_init(NULL), DM_OK);
  CHECK_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  CHECK_EQ(bf_svc_push_init(NULL), DM_OK);
  CHECK_EQ(bf_svc_sync_init(NULL), DM_OK);
  CHECK_EQ(bf_svc_sec_init(NULL), DM_OK);
  CHECK_EQ(bf_svc_usage_init(NULL), DM_OK);
  CHECK_EQ(bf_biz_workspace_init(NULL), DM_OK);
  CHECK_EQ(bf_biz_chat_init(NULL), DM_OK);
  CHECK_EQ(bf_biz_task_init(NULL), DM_OK);

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_local_t4";
  stClOpt.pcLocalName = "LocalT4";
  stClOpt.pcLocalOs = "macos";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  CHECK_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);

  memset(&stAcpHooks, 0, sizeof(stAcpHooks));
  stAcpHooks.pfRemoteStream = on_acp_remote_stream;
  stAcpHooks.pfRemoteFinish = on_acp_remote_finish;
  stAcpHooks.pfRemoteCancel = on_acp_remote_cancel;
  stAcpHooks.bDispatchToBiz = DM_TRUE;
  CHECK_EQ(bf_api_acp_init(&stAcpHooks), DM_OK);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_local_t4";
  stRpcOpt.pfAcpDispatch = bf_acp_rpc_dispatch;
  stRpcOpt.pfOnRemoteTurnDispatch = on_rpc_remote_turn_dispatch;
  stRpcOpt.pfOnRemoteTurnCancel = on_rpc_remote_turn_cancel;
  CHECK_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);

  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = on_push_send;
  CHECK_EQ(bf_svc_push_register_hooks(&stPushHooks), DM_OK);
  CHECK_EQ(bf_svc_push_sub_add(1001u, 0u), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 创建真实项目、Bot 与单聊会话 */
  {
    char acDirJson[320];
    char acReq[512];
    size_t uK = 0u;
    dm_json_doc_t *pstD = NULL;
    int iErr = DM_OK;
    bot_create_wait_st stBW;
    bf_chat_bot_create_in_st stBIn;

    (void)snprintf(acDirJson, sizeof(acDirJson), "%s", acDir);
    for (uK = 0u; '\0' != acDirJson[uK]; uK++)
    {
      if ('\\' == acDirJson[uK])
      {
        acDirJson[uK] = '/';
      }
    }
    (void)snprintf(acReq, sizeof(acReq), "{\"name\":\"RTurnProj\",\"work_dir\":\"%s\"}", acDirJson);
    CHECK_EQ(dispatch_rpc(DM_ROLE_UI, BF_RPC_CHAT_PROJ_CREATE, acReq, &stResp), DM_OK);
    pstD = dm_json_read(stResp.pcJson, stResp.uLen, 16384u, &iErr);
    CHECK(NULL != pstD);
    i64ProjID = dm_json_int(dm_json_doc_root(pstD), "/id", 0);
    dm_json_doc_free(pstD);
    bf_api_local_rpc_resp_free(&stResp);
    CHECK(i64ProjID > 0);

    memset(&stBW, 0, sizeof(stBW));
    memset(&stBIn, 0, sizeof(stBIn));
    stBIn.i64ProjID = i64ProjID;
    stBIn.pcName = "SyncBot";
    stBIn.pcVendor = "claude";
    stBIn.pcExecDeviceID = "dev_local_t4";
    CHECK_EQ(bf_chat_bot_create(&stBIn, on_bot_created, &stBW), DM_OK);
    while (DM_FALSE == stBW.bDone)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      bf_test_sleep_ms(2u);
    }
    CHECK_EQ(stBW.iRc, DM_OK);
    i64BotID = stBW.stOut.i64BotID;
    i64ConvID = stBW.stOut.i64DmConvID;
    CHECK(i64BotID > 0);
    CHECK(i64ConvID > 0);
    CHECK_EQ(query_uids(i64BotID, i64ConvID, acBotUid, acConvUid), DM_OK);
    CHECK('\0' != acBotUid[0]);
    CHECK('\0' != acConvUid[0]);
  }

  /* ======================================================================== */
  /* Test 1: 发起端缺失 conv_uid/bot_uid 强制拒发并收口 error                   */
  /* ======================================================================== */
  {
    bf_chat_dispatch_out_st stDisp;
    uint32 u32BeforePush = g_stCap.u32PushStreamCnt;
    memset(&stDisp, 0, sizeof(stDisp));
    stDisp.i64TurnID = 5001;
    stDisp.i64ConvID = 999999; /* DB 中不存在，查不到 conv_uid */
    stDisp.i64BotID = i64BotID;
    (void)snprintf(stDisp.acExecDeviceID, sizeof(stDisp.acExecDeviceID), "dev_exec_remote");
    stDisp.pcMergedPrompt = "hello";
    stDisp.pcDedupAttachJson = "[]";
    CHECK(DM_TRUE == bf_cluster_rturn_dispatch(&stDisp, NULL));
    pump_ms(80u);
    CHECK(DM_FALSE == bf_cluster_rturn_has_active());
    CHECK(g_stCap.u32PushStreamCnt > u32BeforePush);
    CHECK(DM_TRUE == g_stCap.bSawUidMissing);
  }

  /* ======================================================================== */
  /* Test 2: 执行端未同步 conv_uid 防串写（500ms 重试 1 次；失败不串写，        */
  /*         同步落盘后精准解析 local_conv_id 拉起）                            */
  /* ======================================================================== */
  {
    db_insert_conv_ctx_st stIns;
    g_stCap.u32ExecCnt = 0u;
    /* 2a: conv_uid 始终未同步，传入与本地无辜会话相同的 remote conv_id=i64ConvID */
    bf_cluster_rturn_on_incoming("dev_origin_a", 701, i64ConvID, 99, acBotUid,
                                 "conv_not_synced_ever", "hi", "[]", on_local_exec_cb, NULL);
    CHECK(DM_TRUE == bf_cluster_rturn_is_in_flight("dev_origin_a", 701));
    pump_ms(120u);
    CHECK_EQ(g_stCap.u32ExecCnt, 0u);
    /* 等待 500ms 重试触发并失败收口 */
    pump_ms(550u);
    CHECK_EQ(g_stCap.u32ExecCnt, 0u);
    CHECK(DM_FALSE == bf_cluster_rturn_is_in_flight("dev_origin_a", 701));

    /* 2b: 首次查不到 conv_uid，150ms 后同步落盘 -> 500ms 重试精准命中 local_conv_id */
    bf_cluster_rturn_on_incoming("dev_origin_a", 702, i64ConvID, 99, acBotUid, "conv_arrives_later",
                                 "hi2", "[]", on_local_exec_cb, NULL);
    pump_ms(100u);
    CHECK_EQ(g_stCap.u32ExecCnt, 0u);
    memset(&stIns, 0, sizeof(stIns));
    stIns.i64ProjID = i64ProjID;
    (void)snprintf(stIns.acConvUid, sizeof(stIns.acConvUid), "conv_arrives_later");
    CHECK_EQ(dm_db_submit(db_insert_conv_job, db_insert_conv_done, &stIns), DM_OK);
    while (DM_FALSE == stIns.bDone)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      bf_test_sleep_ms(2u);
    }
    CHECK(stIns.i64ConvID > 0);
    CHECK(stIns.i64ConvID != i64ConvID);
    pump_ms(550u);
    CHECK_EQ(g_stCap.u32ExecCnt, 1u);
    CHECK_EQ(g_stCap.stLastExec.i64ConvID, stIns.i64ConvID);
    CHECK_EQ(g_stCap.stLastExec.i64BotID, i64BotID);
    bf_cluster_rturn_in_release("dev_origin_a", 702);
  }

  /* ======================================================================== */
  /* Test 3: 执行端 6409 重复派发幂等去重 {"accepted":true,"dedup":true}        */
  /* ======================================================================== */
  {
    char acReq[512];
    g_stCap.u32ExecCnt = 0u;
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"origin_device_id\":\"dev_origin_b\",\"turn_id\":801,\"conv_id\":88,"
                   "\"bot_id\":77,\"bot_uid\":\"%s\",\"conv_uid\":\"%s\","
                   "\"exec_device_id\":\"dev_local_t4\",\"prompt\":\"ping\"}",
                   acBotUid, acConvUid);
    CHECK_EQ(dispatch_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_DISPATCH, acReq, &stResp), DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"accepted\":true"));
    CHECK(NULL == strstr(stResp.pcJson, "\"dedup\":true"));
    bf_api_local_rpc_resp_free(&stResp);
    pump_ms(80u);
    CHECK_EQ(g_stCap.u32ExecCnt, 1u);
    CHECK(DM_TRUE == bf_cluster_rturn_is_in_flight("dev_origin_b", 801));

    /* 重复派发同一 (origin_dev, turn_id)：幂等返回 dedup:true 且不再启动第二个 runner */
    CHECK_EQ(dispatch_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_DISPATCH, acReq, &stResp), DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"accepted\":true"));
    CHECK(NULL != strstr(stResp.pcJson, "\"dedup\":true"));
    bf_api_local_rpc_resp_free(&stResp);
    pump_ms(80u);
    CHECK_EQ(g_stCap.u32ExecCnt, 1u);

    /* finish 释放去重槽位 */
    {
      bf_cluster_rturn_finish_in_st stRf;
      memset(&stRf, 0, sizeof(stRf));
      stRf.pcOriginDeviceID = "dev_origin_b";
      stRf.i64OriginTurnID = 801;
      stRf.i64OriginConvID = 88;
      stRf.i64OriginBotID = 77;
      stRf.pcStatus = "done";
      stRf.pcReplyText = "ok";
      stRf.pcThinkingText = "";
      stRf.pcUsageJson = "{}";
      bf_cluster_rturn_finish(&stRf, NULL);
    }
    CHECK(DM_FALSE == bf_cluster_rturn_is_in_flight("dev_origin_b", 801));
  }

  /* ======================================================================== */
  /* Test 4: 发起端 6410 stream_event=true 透传 BF_TOPIC_TURN_STREAM 不走终态   */
  /* ======================================================================== */
  {
    msg_send_wait_st stMW;
    bf_chat_msg_send_in_st stMIn;
    char acReq[512];
    char acSt[32];
    bf_push_presence_st stPres;
    uint32 u32BeforePush = g_stCap.u32PushStreamCnt;

    memset(&stMW, 0, sizeof(stMW));
    memset(&stMIn, 0, sizeof(stMIn));
    stMIn.i64ConvID = i64ConvID;
    stMIn.i64TargetBotID = i64BotID;
    stMIn.pcBodyText = "stream test";
    CHECK_EQ(bf_chat_msg_send(&stMIn, on_msg_sent, &stMW), DM_OK);
    while (DM_FALSE == stMW.bDone)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      bf_test_sleep_ms(2u);
    }
    CHECK_EQ(stMW.iRc, DM_OK);
    CHECK(stMW.stOut.i64TurnID > 0);

    (void)snprintf(
        acReq, sizeof(acReq),
        "{\"stream_event\":true,\"turn_id\":%lld,\"conv_id\":%lld,\"bot_id\":%lld,"
        "\"event_tag\":\"turn_delta\","
        "\"payload_json\":\"{\\\"event\\\":\\\"turn_delta\\\",\\\"delta_kind\\\":\\\"text\\\","
        "\\\"turn_id\\\":%lld,\\\"bot_id\\\":%lld,\\\"conv_id\\\":%lld,"
        "\\\"text\\\":\\\"hello_stream\\\"}\"}",
        (long long)stMW.stOut.i64TurnID, (long long)i64ConvID, (long long)i64BotID,
        (long long)stMW.stOut.i64TurnID, (long long)i64BotID, (long long)i64ConvID);
    CHECK_EQ(dispatch_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_RECONCILE, acReq, &stResp), DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"ok\":true"));
    CHECK(NULL == strstr(stResp.pcJson, "\"reconciled\":true"));
    bf_api_local_rpc_resp_free(&stResp);

    CHECK(g_stCap.u32PushStreamCnt > u32BeforePush);
    CHECK(DM_TRUE == g_stCap.bSawHelloStream);
    memset(&stPres, 0, sizeof(stPres));
    CHECK_EQ(push_presence_get(i64BotID, &stPres), DM_OK);
    CHECK_EQ(stPres.eState, BF_BOT_ST_STREAMING);

    /* DB turn 必须仍处于 starting（未误走终态 turn_finish） */
    CHECK_EQ(query_turn_status(stMW.stOut.i64TurnID, acSt), DM_OK);
    CHECK(0 == strcmp(acSt, "starting"));

    /* Test 6 复用该本地 running turn：验证 6423 远端取消绝不误动本地 DB 的同名 turn_id！ */
    {
      bf_acp_remote_turn_req_st stRReq;
      bf_acp_slot_st stFakeSlot;
      int64 ai64Active[8];
      uint32 u32ActCnt = 0u;
      char acCancelReq[256];

      /* 启动远端 runner，其 i64OriginTurnID 故意与本地 DB turn_id 相同！ */
      g_stCap.u32RStreamCnt = 0u;
      g_stCap.u32RFinishCnt = 0u;
      memset(&stRReq, 0, sizeof(stRReq));
      stRReq.stDisp.i64TurnID = stMW.stOut.i64TurnID;
      stRReq.stDisp.i64ConvID = i64ConvID;
      stRReq.stDisp.i64BotID = i64BotID;
      (void)snprintf(stRReq.stDisp.acExecDeviceID, sizeof(stRReq.stDisp.acExecDeviceID),
                     "dev_local_t4");
      stRReq.stDisp.pcMergedPrompt = "remote prompt";
      (void)snprintf(stRReq.acOriginDeviceID, sizeof(stRReq.acOriginDeviceID), "dev_origin_c");
      stRReq.i64OriginTurnID = stMW.stOut.i64TurnID;
      stRReq.i64OriginConvID = 902;
      stRReq.i64OriginBotID = 903;
      bf_acp_on_remote_turn_exec(&stRReq);

      /* 验证 Test 5a: connecting phase 立即通过 pfRemoteStream 带 origin ID 发出 */
      CHECK(g_stCap.u32RStreamCnt >= 1u);
      CHECK(0 == strcmp(g_stCap.astRStream[0].acTag, "turn_snapshot"));
      CHECK(NULL != strstr(g_stCap.astRStream[0].acPayload, "\"reason\":\"phase\""));
      CHECK_EQ(g_stCap.astRStream[0].i64TurnID, stMW.stOut.i64TurnID);
      CHECK_EQ(g_stCap.astRStream[0].i64ConvID, 902);
      CHECK_EQ(g_stCap.astRStream[0].i64BotID, 903);
      CHECK(NULL != strstr(g_stCap.astRStream[0].acPayload, "\"conv_id\":902"));

      /* 绑定模拟 slot 以测试 delta/thinking 80ms 节流与 tool_step 立即发送 */
      memset(&stFakeSlot, 0, sizeof(stFakeSlot));
      stFakeSlot.bUsed = DM_TRUE;
      stFakeSlot.u32SlotID = 777u;
      /* 同步把 runner 挂到模拟 slot 777 且标 bPromptSent */
      /* 注：直接通过 bf_acp_list_active_turns 确认 runner 活跃 */
      u32ActCnt = bf_acp_list_active_turns(ai64Active, 8u, NULL);
      CHECK(u32ActCnt >= 1u);

      /* 注册 in-flight 去重槽位，再发 6423 跨机取消 */
      bf_cluster_rturn_on_incoming("dev_origin_c", stMW.stOut.i64TurnID, 902, 903, acBotUid,
                                   acConvUid, "x", "[]", NULL, NULL);
      g_stCap.u32RpcRemoteCancelCnt = 0u;
      (void)snprintf(acCancelReq, sizeof(acCancelReq),
                     "{\"origin_device_id\":\"dev_origin_c\",\"origin_turn_id\":%lld,"
                     "\"bot_uid\":\"%s\"}",
                     (long long)stMW.stOut.i64TurnID, acBotUid);
      CHECK_EQ(dispatch_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_CANCEL, acCancelReq, &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"ok\":true"));
      bf_api_local_rpc_resp_free(&stResp);
      CHECK_EQ(g_stCap.u32RpcRemoteCancelCnt, 1u);
      CHECK(0 == strcmp(g_stCap.acRpcCancelOrigin, "dev_origin_c"));
      CHECK_EQ(g_stCap.i64RpcCancelTurn, stMW.stOut.i64TurnID);
      CHECK(DM_FALSE == bf_cluster_rturn_is_in_flight("dev_origin_c", stMW.stOut.i64TurnID));
      CHECK_EQ(bf_acp_list_active_turns(ai64Active, 8u, NULL), 0u);

      /* 关键断言：本地 DB 的同名 turn_id 仍为 starting，未被 6423 误取消！ */
      CHECK_EQ(query_turn_status(stMW.stOut.i64TurnID, acSt), DM_OK);
      CHECK(0 == strcmp(acSt, "starting"));

      /* Test 7: 发起端 5380 无活跃本地 runner -> 触发 pfRemoteCancel */
      {
        acp_rpc_wait_st stCW;
        char acC5380[128];
        g_stCap.u32RCancelCnt = 0u;
        memset(&stCW, 0, sizeof(stCW));
        (void)snprintf(acC5380, sizeof(acC5380), "{\"turn_id\":%lld,\"bot_id\":%lld}",
                       (long long)stMW.stOut.i64TurnID, (long long)i64BotID);
        CHECK_EQ(bf_acp_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_AGENT_TURN_CANCEL, acC5380,
                                     strlen(acC5380), on_acp_rpc_done, &stCW, NULL),
                 DM_OK);
        while (DM_FALSE == stCW.bDone)
        {
          (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
          bf_test_sleep_ms(2u);
        }
        CHECK_EQ(stCW.iRc, DM_OK);
        CHECK_EQ(g_stCap.u32RCancelCnt, 1u);
        CHECK_EQ(g_stCap.i64LastCancelTurn, stMW.stOut.i64TurnID);
        CHECK_EQ(g_stCap.i64LastCancelBot, i64BotID);
        /* 此时本地 DB turn 才被 5380 合法标记为 aborted */
        CHECK_EQ(query_turn_status(stMW.stOut.i64TurnID, acSt), DM_OK);
        CHECK(0 == strcmp(acSt, "aborted"));
      }
    }
  }

  /* ======================================================================== */
  /* Test 5: 真实 Mock ACP 子进程端到端验证 80ms 合并节流 / kind 切换 /        */
  /*         >=1024B 立即 flush / tool_step / 轮末 flush 后再 pfRemoteFinish    */
  /* ======================================================================== */
  {
    char acScript[512];
    bf_acp_remote_turn_req_st stRReq;
    bool_t bGotPhase = DM_FALSE;
    bool_t bGotThought = DM_FALSE;
    bool_t bGotTool = DM_FALSE;
    bool_t bGotCoalescedHello = DM_FALSE;
    bool_t bGotBig = DM_FALSE;
    bool_t bGotTail = DM_FALSE;
    uint32 u32I = 0u;
    uint32 u32Wait = 0u;

#ifdef _WIN32
    (void)snprintf(acScript, sizeof(acScript), "@echo off\r\n\"%s\" --mock-acp %%*\r\n", argv[0]);
#else
    (void)snprintf(acScript, sizeof(acScript), "#!/bin/sh\nexec \"%s\" --mock-acp \"$@\"\n",
                   argv[0]);
#endif
    CHECK_EQ(dm_fs_write_atomic(acMockSh, acScript, strlen(acScript), 0755), DM_OK);
    CHECK_EQ(catalog_cli_override_set("claude", acMockSh, NULL, NULL), DM_OK);
    pump_ms(40u);

    g_stCap.u32RStreamCnt = 0u;
    g_stCap.u32RFinishCnt = 0u;
    memset(&stRReq, 0, sizeof(stRReq));
    stRReq.stDisp.i64TurnID = 950;
    stRReq.stDisp.i64ConvID = i64ConvID;
    stRReq.stDisp.i64BotID = i64BotID;
    (void)snprintf(stRReq.stDisp.acExecDeviceID, sizeof(stRReq.stDisp.acExecDeviceID),
                   "dev_local_t4");
    stRReq.stDisp.pcMergedPrompt = "coalesce test";
    (void)snprintf(stRReq.acOriginDeviceID, sizeof(stRReq.acOriginDeviceID), "dev_origin_s");
    stRReq.i64OriginTurnID = 950;
    stRReq.i64OriginConvID = 951;
    stRReq.i64OriginBotID = 952;
    bf_acp_on_remote_turn_exec(&stRReq);

    for (u32Wait = 0u; (u32Wait < 100u) && (0u == g_stCap.u32RFinishCnt); u32Wait++)
    {
      pump_ms(25u);
    }
    CHECK_EQ(g_stCap.u32RFinishCnt, 1u);
    CHECK(0 == strcmp(g_stCap.acLastFinishStatus, "done"));
    for (u32I = 0u; u32I < g_stCap.u32RStreamCnt; u32I++)
    {
      const test_stream_rec_st *pstRec = &g_stCap.astRStream[u32I];
      CHECK(0 == strcmp(pstRec->acOrigin, "dev_origin_s"));
      CHECK_EQ(pstRec->i64TurnID, 950);
      CHECK_EQ(pstRec->i64ConvID, 951);
      CHECK_EQ(pstRec->i64BotID, 952);
      if ((0 == strcmp(pstRec->acTag, "turn_snapshot")) &&
          (NULL != strstr(pstRec->acPayload, "\"reason\":\"phase\"")) &&
          (NULL != strstr(pstRec->acPayload, "\"conv_id\":951")))
      {
        bGotPhase = DM_TRUE;
      }
      if ((0 == strcmp(pstRec->acTag, "turn_delta")) &&
          (NULL != strstr(pstRec->acPayload, "\"delta_kind\":\"thinking\"")) &&
          (NULL != strstr(pstRec->acPayload, "th1-th2")))
      {
        bGotThought = DM_TRUE;
      }
      if ((0 == strcmp(pstRec->acTag, "turn_delta")) &&
          (NULL != strstr(pstRec->acPayload, "\"tool_name\":\"ReadFile\"")))
      {
        bGotTool = DM_TRUE;
      }
      if ((0 == strcmp(pstRec->acTag, "turn_delta")) &&
          (NULL != strstr(pstRec->acPayload, "\"text\":\"hello\"")))
      {
        bGotCoalescedHello = DM_TRUE;
      }
      if ((0 == strcmp(pstRec->acTag, "turn_delta")) &&
          (NULL != strstr(pstRec->acPayload, "ZZZZZZZZZZZZZZZZ")))
      {
        bGotBig = DM_TRUE;
      }
      if ((0 == strcmp(pstRec->acTag, "turn_delta")) &&
          (NULL != strstr(pstRec->acPayload, "!tail")))
      {
        bGotTail = DM_TRUE;
      }
    }
    CHECK(DM_TRUE == bGotPhase);
    CHECK(DM_TRUE == bGotThought);
    CHECK(DM_TRUE == bGotTool);
    CHECK(DM_TRUE == bGotCoalescedHello);
    CHECK(DM_TRUE == bGotBig);
    CHECK(DM_TRUE == bGotTail);
    CHECK_EQ(catalog_cli_override_set("claude", "", NULL, NULL), DM_OK);
    pump_ms(40u);
  }

  /* ======================================================================== */
  /* Test 8: 发起端在途追踪表 + bf_cluster_rturn_has_active + peer_lost 收口    */
  /* ======================================================================== */
  {
    msg_send_wait_st stMW;
    bf_chat_msg_send_in_st stMIn;
    bf_chat_dispatch_out_st stDisp;
    char acSt[32];
    bf_push_presence_st stPres;
    bf_push_presence_set_st stSet;
    uint32 u32BeforePush = g_stCap.u32PushStreamCnt;

    memset(&stMW, 0, sizeof(stMW));
    memset(&stMIn, 0, sizeof(stMIn));
    stMIn.i64ConvID = i64ConvID;
    stMIn.i64TargetBotID = i64BotID;
    stMIn.pcBodyText = "peer lost test";
    CHECK_EQ(bf_chat_msg_send(&stMIn, on_msg_sent, &stMW), DM_OK);
    while (DM_FALSE == stMW.bDone)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      bf_test_sleep_ms(2u);
    }
    CHECK_EQ(stMW.iRc, DM_OK);

    memset(&stSet, 0, sizeof(stSet));
    stSet.i64BotID = i64BotID;
    stSet.eState = BF_BOT_ST_STARTING;
    stSet.i64ActiveTurnID = stMW.stOut.i64TurnID;
    stSet.i64ActiveConvID = i64ConvID;
    stSet.pcExecDeviceID = "dev_exec_lost";
    (void)push_presence_set(&stSet);

    memset(&stDisp, 0, sizeof(stDisp));
    stDisp.i64TurnID = stMW.stOut.i64TurnID;
    stDisp.i64ConvID = i64ConvID;
    stDisp.i64BotID = i64BotID;
    (void)snprintf(stDisp.acExecDeviceID, sizeof(stDisp.acExecDeviceID), "dev_exec_lost");
    stDisp.pcMergedPrompt = "will lose peer";
    stDisp.pcDedupAttachJson = "[]";
    CHECK(DM_TRUE == bf_cluster_rturn_dispatch(&stDisp, NULL));
    CHECK(DM_TRUE == bf_cluster_rturn_has_active());

    /* 在途阶段对端断线 -> 立即收口 error、推送终态、置 presence ERROR 并清空在途表 (BF-845) */
    bf_cluster_rturn_on_peer_lost("dev_exec_lost");
    CHECK(DM_FALSE == bf_cluster_rturn_has_active());
    pump_ms(100u);
    CHECK(g_stCap.u32PushStreamCnt > u32BeforePush);
    CHECK(DM_TRUE == g_stCap.bSawPeerOffline);
    memset(&stPres, 0, sizeof(stPres));
    CHECK_EQ(push_presence_get(i64BotID, &stPres), DM_OK);
    CHECK_EQ(stPres.eState, BF_BOT_ST_ERROR);
    CHECK_EQ(query_turn_status(stMW.stOut.i64TurnID, acSt), DM_OK);
    CHECK(0 == strcmp(acSt, "error"));
  }

  /* 清理并核验 0 内存泄漏 */
  pump_ms(80u);
  bf_api_local_rpc_fini();
  bf_api_acp_fini();
  bf_biz_cluster_fini();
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
  drain_loop();
  (void)dm_fs_rm_rf(acDir);

  if (0u != dm_mem_leaked_bytes())
  {
    (void)fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", dm_mem_leaked_bytes());
    iRc = 1;
  }
  else
  {
    (void)printf("[PASS] test_biz_cluster_rturn (8/8 scenarios, 0 bytes leaked)\n");
  }
  return iRc;
}
