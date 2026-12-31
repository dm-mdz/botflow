/**
 ******************************************************************************
 * @file    test_bf684_early_phase_and_ws_liveness.c
 * @brief   P0 #39435 (BF-684-BE) 回归单元测试：
 *          - TC-BF684-01: BE-1 普通轮 bPrecreateInFlight 期间不吞首帧 connecting 与心跳，
 *                         同时保持 ANOM-15 隐式异步轮抑制；
 *          - TC-BF684-02: BE-2a bf_chat_turn_precreate_msg 同事务回填 chat_turn
 *                         status='streaming' + reply_msg_id（不覆写首段 reply_msg_id）；
 *          - TC-BF684-03: BE-2b chat.snapshot(5914) 附带 enriched active_streams 数组；
 *          - TC-BF684-04: BE-2c WS 懒启停保活定时器 + push_fail/abnormal_close 计数进 dm.stat
 *                         + fini 后排干 loop 0B 泄漏。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include "../../common/bf_test_db_fixture.h"
#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_stream_msg.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/usage/bf_svc_catalog.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/sync/bf_wire_gen.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <stdio.h>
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

typedef struct push_item
{
  uint16 u16Topic;
  char acJson[1024];
} push_item_st;

typedef struct push_cap
{
  push_item_st astItems[32];
  uint32 u32Cnt;
} push_cap_st;

static push_cap_st g_stPush;

static int on_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                        dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  size_t uCopy = 0u;
  (void)u64ConnID;
  (void)pvUser;
  if ((NULL == pvJson) || (0u == u32Len) || (g_stPush.u32Cnt >= 32u))
    return DM_OK;
  uCopy = (u32Len < (sizeof(g_stPush.astItems[0].acJson) - 1u))
              ? (size_t)u32Len
              : (sizeof(g_stPush.astItems[0].acJson) - 1u);
  g_stPush.astItems[g_stPush.u32Cnt].u16Topic = u16TopicID;
  memcpy(g_stPush.astItems[g_stPush.u32Cnt].acJson, pvJson, uCopy);
  g_stPush.astItems[g_stPush.u32Cnt].acJson[uCopy] = '\0';
  g_stPush.u32Cnt++;
  return DM_OK;
}

static void drain_loop_nowait(void)
{
  int i = 0;
  for (i = 0; i < 32; i++)
  {
    if (0 == dm_run(dm_default_loop(), DM_RUN_NOWAIT))
      break;
  }
}

static void wait_until_zero(const int *piPending)
{
  while (*piPending > 0)
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
}

/* TC-BF684-01: BE-1 普通轮首帧 connecting & 心跳不被 bPrecreateInFlight 吞没；隐式异步轮仍抑制 */
static int test_tc_bf684_01_be1_early_phase_and_heartbeat(void)
{
  bf_svc_push_hooks_st stPushH;
  bf_api_acp_hooks_st stAcpH;
  bf_acp_turn_runner_st *pstRun = NULL;
  uint32 u32I = 0u;
  bool_t bSawConnecting = DM_FALSE;
  bool_t bSawHeartbeat = DM_FALSE;

  memset(&g_stPush, 0, sizeof(g_stPush));
  memset(&stPushH, 0, sizeof(stPushH));
  stPushH.pfSend = on_push_send;
  ASSERT_EQ(bf_svc_push_init(&stPushH), DM_OK);
  ASSERT_EQ(bf_svc_push_sub_add_local_only(1u, 0xFFFFFFFFu), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stAcpH, 0, sizeof(stAcpH));
  stAcpH.bDispatchToBiz = DM_FALSE;
  ASSERT_EQ(bf_api_acp_init(&stAcpH), DM_OK);

  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u64RunSeq = 684u;
  pstRun->i64ConvID = 100;
  pstRun->i64BotID = 10;
  pstRun->i64TurnID = 500;
  pstRun->i64StartedAtMs = bf_now_utc_ms();
  pstRun->bIsImplicitAsync = DM_FALSE;
  pstRun->bPrecreateInFlight = DM_TRUE;
  pstRun->i64StreamingMsgID = 0;

  /* 普通轮：bPrecreateInFlight==DM_TRUE 时必须照常发出 connecting 与 stream_heartbeat */
  bf_acp__runner_emit_phase(pstRun, "connecting");
  bf_acp__presence_keepalive_tick();
  for (u32I = 0u; u32I < g_stPush.u32Cnt; u32I++)
  {
    if (BF_TOPIC_TURN_STREAM != g_stPush.astItems[u32I].u16Topic)
      continue;
    if ((NULL != strstr(g_stPush.astItems[u32I].acJson, "\"phase\":\"connecting\"")) &&
        (NULL != strstr(g_stPush.astItems[u32I].acJson, "\"turn_id\":500")))
      bSawConnecting = DM_TRUE;
    if ((NULL != strstr(g_stPush.astItems[u32I].acJson, "\"event\":\"turn_snapshot\"")) &&
        (NULL != strstr(g_stPush.astItems[u32I].acJson, "\"reason\":\"heartbeat\"")) &&
        (NULL != strstr(g_stPush.astItems[u32I].acJson, "\"turn_id\":500")))
      bSawHeartbeat = DM_TRUE;
  }
  ASSERT_EQ(bSawConnecting, DM_TRUE);
  ASSERT_EQ(bSawHeartbeat, DM_TRUE);

  /* ANOM-15 隐式异步轮：bIsImplicitAsync==DM_TRUE && bPrecreateInFlight==DM_TRUE 仍须抑制 */
  g_stPush.u32Cnt = 0u;
  pstRun->bIsImplicitAsync = DM_TRUE;
  pstRun->bPrecreateInFlight = DM_TRUE;
  bf_acp__runner_emit_phase(pstRun, "connecting");
  bf_acp__presence_keepalive_tick();
  for (u32I = 0u; u32I < g_stPush.u32Cnt; u32I++)
  {
    ASSERT_TRUE(BF_TOPIC_TURN_STREAM != g_stPush.astItems[u32I].u16Topic);
  }

  bf_api_acp_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  drain_loop_nowait();
  printf("  [PASS] TC-BF684-01: BE-1 early connecting/heartbeat emitted; ANOM-15 guard intact\n");
  return 0;
}

typedef struct pre_wait
{
  int iPending;
  int iRc;
  bf_chat_stream_msg_precreate_out_st stOut;
} pre_wait_st;

static void on_pre_done(dm_in int iRc, dm_in const bf_chat_stream_msg_precreate_out_st *pstOut,
                        dm_io void *pvUser)
{
  pre_wait_st *pstW = (pre_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
}

typedef struct turn_row_q
{
  int iPending;
  int iRc;
  char acStatus[32];
  int64 i64ReplyMsgID;
} turn_row_q_st;

static int seed_turn_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  (void)pvUser;
  (void)dm_db_exec(pstDb, "INSERT INTO chat_conv (id, conv_uid, proj_id, kind, title, last_seq, "
                          "created_ms, updated_ms) "
                          "VALUES (100, 'conv_684', 1, 'dm_human', 'BF684', 0, 1000, 1000);");
  (void)dm_db_exec(pstDb, "INSERT INTO chat_turn (id, turn_uid, proj_id, conv_id, bot_id, status, "
                          "reply_msg_id, exec_device_id, started_ms, fed_msg_ids_json) "
                          "VALUES (500, 'trn_684', 1, 100, 10, 'starting', 0, 'dev_local', 1000, "
                          "'[]');");
  return DM_OK;
}

static int query_turn_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  turn_row_q_st *pstQ = (turn_row_q_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, "SELECT status, reply_msg_id FROM chat_turn WHERE id=500;", &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    bf_str_copy(pstQ->acStatus, sizeof(pstQ->acStatus), dm_db_col_text(pstS, 0));
    pstQ->i64ReplyMsgID = dm_db_col_int64(pstS, 1);
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static void on_turn_q_done(dm_in int iRc, dm_io void *pvUser)
{
  turn_row_q_st *pstQ = (turn_row_q_st *)pvUser;
  pstQ->iRc = iRc;
  pstQ->iPending = 0;
}

/* TC-BF684-02: BE-2a precreate 同事务回填 chat_turn status='streaming' & reply_msg_id */
static int test_tc_bf684_02_be2a_chat_turn_streaming_backfill(void)
{
  bf_test_db_fixture_st stFix;
  bf_biz_chat_hooks_st stChatH;
  bf_chat_stream_msg_precreate_in_st stPre;
  pre_wait_st stPreW;
  turn_row_q_st stQ;
  int64 i64FirstID = 0;

  ASSERT_EQ(bf_test_db_fixture_open_ex(&stFix, "bf684_02", "bf684_02.db", DM_TRUE), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stChatH, 0, sizeof(stChatH));
  stChatH.pcLocalDeviceID = "dev_local";
  ASSERT_EQ(bf_biz_chat_init(&stChatH), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stQ, 0, sizeof(stQ));
  stQ.iPending = 1;
  ASSERT_EQ(dm_db_submit(seed_turn_db_job, on_turn_q_done, &stQ), DM_OK);
  wait_until_zero(&stQ.iPending);
  ASSERT_EQ(stQ.iRc, DM_OK);

  /* 首段预建：chat_turn 必须立刻变为 streaming 且 reply_msg_id == i64FirstID */
  memset(&stPre, 0, sizeof(stPre));
  memset(&stPreW, 0, sizeof(stPreW));
  stPre.i64TurnID = 500;
  stPre.i64ConvID = 100;
  stPre.i64BotID = 10;
  stPre.bIsSegment = DM_FALSE;
  stPre.pcLocalDeviceID = "dev_local";
  stPreW.iPending = 1;
  ASSERT_EQ(bf_chat_turn_precreate_msg(&stPre, on_pre_done, &stPreW), DM_OK);
  wait_until_zero(&stPreW.iPending);
  ASSERT_EQ(stPreW.iRc, DM_OK);
  i64FirstID = stPreW.stOut.i64MsgID;
  ASSERT_TRUE(i64FirstID > 0);

  memset(&stQ, 0, sizeof(stQ));
  stQ.iPending = 1;
  ASSERT_EQ(dm_db_submit(query_turn_db_job, on_turn_q_done, &stQ), DM_OK);
  wait_until_zero(&stQ.iPending);
  ASSERT_EQ(stQ.iRc, DM_OK);
  ASSERT_EQ(strcmp(stQ.acStatus, "streaming"), 0);
  ASSERT_EQ(stQ.i64ReplyMsgID, i64FirstID);

  /* 二段预建：保留首段 reply_msg_id 不被覆写 */
  memset(&stPreW, 0, sizeof(stPreW));
  stPre.bIsSegment = DM_TRUE;
  stPreW.iPending = 1;
  ASSERT_EQ(bf_chat_turn_precreate_msg(&stPre, on_pre_done, &stPreW), DM_OK);
  wait_until_zero(&stPreW.iPending);
  ASSERT_EQ(stPreW.iRc, DM_OK);
  ASSERT_TRUE(stPreW.stOut.i64MsgID > i64FirstID);

  memset(&stQ, 0, sizeof(stQ));
  stQ.iPending = 1;
  ASSERT_EQ(dm_db_submit(query_turn_db_job, on_turn_q_done, &stQ), DM_OK);
  wait_until_zero(&stQ.iPending);
  ASSERT_EQ(stQ.iRc, DM_OK);
  ASSERT_EQ(strcmp(stQ.acStatus, "streaming"), 0);
  ASSERT_EQ(stQ.i64ReplyMsgID, i64FirstID);

  bf_biz_chat_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  bf_test_db_fixture_close(&stFix);
  drain_loop_nowait();
  printf(
      "  [PASS] TC-BF684-02: BE-2a chat_turn backfilled to streaming + preserved reply_msg_id\n");
  return 0;
}

typedef struct rpc_wait
{
  int iPending;
  int iRc;
  char acResp[8192];
} rpc_wait_st;

static void on_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                        dm_io void *pvUser)
{
  rpc_wait_st *pstW = (rpc_wait_st *)pvUser;
  size_t uCopy = 0u;
  pstW->iRc = iRc;
  if ((NULL != pcJson) && (uLen > 0u))
  {
    uCopy = (uLen < (sizeof(pstW->acResp) - 1u)) ? uLen : (sizeof(pstW->acResp) - 1u);
    memcpy(pstW->acResp, pcJson, uCopy);
    pstW->acResp[uCopy] = '\0';
  }
  pstW->iPending = 0;
}

static int mock_get_active_stream(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                  dm_out char **ppcJsonOut, dm_out size_t *puLenOut,
                                  dm_io void *pvUser)
{
  const char *pcMock =
      "[{\"conv_id\":100,\"bot_id\":10,\"turn_id\":500,\"phase\":\"thinking\",\"text\":\"hi\"}]";
  size_t uLen = strlen(pcMock);
  char *pcBuf = NULL;
  (void)i64ConvID;
  (void)i64BotID;
  (void)pvUser;
  pcBuf = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcBuf)
    return DM_ALLOC;
  memcpy(pcBuf, pcMock, uLen + 1u);
  *ppcJsonOut = pcBuf;
  *puLenOut = uLen;
  return DM_OK;
}

/* TC-BF684-03: BE-2b chat.snapshot(5914) 附带 enriched active_streams 与空数组回退 */
static int test_tc_bf684_03_be2b_chat_snapshot_active_streams(void)
{
  bf_test_db_fixture_st stFix;
  bf_biz_workspace_hooks_st stWsH;
  bf_biz_chat_hooks_st stChatH;
  bf_api_local_rpc_opt_st stOpt;
  rpc_wait_st stW;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;

  ASSERT_EQ(bf_test_db_fixture_open_ex(&stFix, "bf684_03", "bf684_03.db", DM_TRUE), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_sync_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sec_init(NULL), DM_OK);
  memset(&stWsH, 0, sizeof(stWsH));
  stWsH.pcLocalDeviceID = "dev_local";
  stWsH.pcLocalOs = "darwin";
  stWsH.pcBackupDir = stFix.acDir;
  ASSERT_EQ(bf_biz_workspace_init(&stWsH), DM_OK);
  memset(&stChatH, 0, sizeof(stChatH));
  stChatH.pcLocalDeviceID = "dev_local";
  ASSERT_EQ(bf_biz_chat_init(&stChatH), DM_OK);

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = "dev_local";
  stOpt.pcDataDir = stFix.acDir;
  stOpt.pfGetActiveStream = mock_get_active_stream;
  ASSERT_EQ(bf_api_local_rpc_init(&stOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_SNAPSHOT, "{}", 2u,
                                            on_rpc_done, &stW),
            DM_OK);
  wait_until_zero(&stW.iPending);
  ASSERT_EQ(stW.iRc, DM_OK);
  pstDoc = dm_json_read(stW.acResp, strlen(stW.acResp), 0u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  ASSERT_EQ(dm_json_bool(pstRoot, "/ok", DM_FALSE), DM_TRUE);
  ASSERT_TRUE(dm_json_int(pstRoot, "/server_now_ms", 0) > 0);
  ASSERT_EQ(dm_json_int(pstRoot, "/active_streams/0/turn_id", 0), 500);
  ASSERT_EQ(strcmp(dm_json_str(pstRoot, "/active_streams/0/phase", ""), "thinking"), 0);
  dm_json_doc_free(pstDoc);

  /* 空/NULL hook 回退为 "active_streams":[] */
  g_stLocalRpc.stOpt.pfGetActiveStream = NULL;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_SNAPSHOT, "{}", 2u,
                                            on_rpc_done, &stW),
            DM_OK);
  wait_until_zero(&stW.iPending);
  ASSERT_EQ(stW.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stW.acResp, "\"active_streams\":[]"));

  bf_api_local_rpc_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  bf_test_db_fixture_close(&stFix);
  drain_loop_nowait();
  printf("  [PASS] TC-BF684-03: BE-2b chat.snapshot active_streams enriched + empty fallback\n");
  return 0;
}

/* TC-BF684-04: BE-2c WS DFX 计数 + dm.stat 透出 + 懒启停定时器 fini 排干 0B 泄漏 */
static int test_tc_bf684_04_be2c_ws_dfx_stat_and_lazy_timer_0leak(void)
{
  bf_test_db_fixture_st stFix;
  bf_api_local_rpc_opt_st stOpt;
  rpc_wait_st stW;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iSendRc = DM_OK;

  ASSERT_EQ(bf_test_db_fixture_open_ex(&stFix, "bf684_04", "bf684_04.db", DM_TRUE), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_sync_init(NULL), DM_OK);
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = "dev_local";
  stOpt.pcDataDir = stFix.acDir;
  ASSERT_EQ(bf_api_local_rpc_init(&stOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 0 真连接 -> 定时器严禁预分配 */
  ASSERT_TRUE(DM_FALSE == g_stLocalRpc.bWsKaArmed);

  /* 模拟真连接入槽并触发懒启动，再模拟 1006 异常断开 + 发送失败 */
  g_stLocalRpc.astWsConns[0].bUsed = DM_TRUE;
  g_stLocalRpc.astWsConns[0].u64ConnID = 9901u;
  g_stLocalRpc.astWsConns[0].bAuthed = DM_TRUE;
  g_stLocalRpc.astWsConns[0].u32Role = DM_ROLE_UI;
  g_stLocalRpc.astWsConns[0].pfSend = NULL;
  bf__rpc_ws_keepalive_sync();
  ASSERT_TRUE(DM_TRUE == g_stLocalRpc.bWsKaArmed);

  bf__on_ws_close(9901u, 1006u, NULL);
  ASSERT_EQ(g_stLocalRpc.u64WsAbnormalClose, 1u);

  iSendRc = bf__ws_send_checked("test_push", 9901u, "{}", 2u);
  ASSERT_TRUE(DM_OK != iSendRc);
  ASSERT_EQ(g_stLocalRpc.u64WsPushSendFail, 1u);

  /* 查 dm.stat 验证 3 项计数完整透出 */
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(
      bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_DM_STAT, "{}", 2u, on_rpc_done, &stW),
      DM_OK);
  wait_until_zero(&stW.iPending);
  ASSERT_EQ(stW.iRc, DM_OK);
  pstDoc = dm_json_read(stW.acResp, strlen(stW.acResp), 0u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  ASSERT_EQ(dm_json_int(pstRoot, "/ws_abnormal_close", -1), 1);
  ASSERT_EQ(dm_json_int(pstRoot, "/ws_push_send_fail", -1), 1);
  ASSERT_EQ(dm_json_int(pstRoot, "/ws_keepalive_drops", -1), 0);
  dm_json_doc_free(pstDoc);

  /* fini 关闭异步 timer 句柄后排干 dm_default_loop 保障 0B 泄漏 */
  bf_api_local_rpc_fini();
  drain_loop_nowait();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  bf_test_db_fixture_close(&stFix);
  drain_loop_nowait();
  printf("  [PASS] TC-BF684-04: BE-2c WS DFX/dm.stat counters & lazy timer 0B leak\n");
  return 0;
}

typedef struct b1new01_peer_cap
{
  uint32 u32TxCount;
  uint32 u32LastLinkID;
  bool_t bReplyNow;
  char acReplyJson[512];
} b1new01_peer_cap_st;

static b1new01_peer_cap_st g_stB1New01Peer;

static uint32 b1__get_u32_be(dm_in const uint8 au8[4])
{
  return ((uint32)au8[0] << 24u) | ((uint32)au8[1] << 16u) | ((uint32)au8[2] << 8u) |
         (uint32)au8[3];
}

static void b1__put_u32_be(dm_out uint8 au8[4], dm_in uint32 u32V)
{
  au8[0] = (uint8)((u32V >> 24u) & 0xFFu);
  au8[1] = (uint8)((u32V >> 16u) & 0xFFu);
  au8[2] = (uint8)((u32V >> 8u) & 0xFFu);
  au8[3] = (uint8)(u32V & 0xFFu);
}

static int b1new01_mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                                dm_in const uint8 *pu8Frame, dm_in uint32 u32Len,
                                dm_io void *pvUser)
{
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32ReqID = 0u;
  uint32 u32LinkID = 0u;
  (void)pvUser;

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
  u32ReqID = b1__get_u32_be(pu8Pay);
  u32LinkID = b1__get_u32_be(pu8Pay + 4u);
  g_stB1New01Peer.u32TxCount++;
  g_stB1New01Peer.u32LastLinkID = u32LinkID;

  if (DM_TRUE == g_stB1New01Peer.bReplyNow)
  {
    const char *pcSrc = pcPeerID;
    const char *pcDst = "dev_follower";
    size_t uSL = strlen(pcSrc);
    size_t uDL = strlen(pcDst);
    size_t uRL = strlen(g_stB1New01Peer.acReplyJson);
    uint8 au8Resp[1024];
    uint32 u32PayLen = (uint32)(10u + uSL + uDL + uRL);
    if (u32PayLen <= sizeof(au8Resp))
    {
      b1__put_u32_be(au8Resp, u32ReqID);
      b1__put_u32_be(au8Resp + 4u, (uint32)DM_OK);
      au8Resp[8] = (uint8)uSL;
      au8Resp[9] = (uint8)uDL;
      memcpy(au8Resp + 10u, pcSrc, uSL);
      memcpy(au8Resp + 10u + uSL, pcDst, uDL);
      memcpy(au8Resp + 10u + uSL + uDL, g_stB1New01Peer.acReplyJson, uRL);
      sync__rpc_on_frame(pcPeerID, BF_SYNC_RPC_OP_RESP, 0u, au8Resp, u32PayLen);
    }
  }
  return DM_OK;
}

static void on_b1new_usage_op_done(dm_in int iRc, dm_io void *pvUser)
{
  int *piPend = (int *)pvUser;
  (void)iRc;
  if (NULL != piPend)
  {
    *piPend = 0;
  }
}

static int seed_b1new01_uid_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  (void)pvUser;
  (void)dm_db_exec(pstDb, "INSERT INTO chat_bot (id, bot_uid, proj_id, name, created_ms, "
                          "updated_ms) VALUES (9, 'bot_remote_9', 1, 'RemoteBot9', 1000, 1000);");
  (void)dm_db_exec(pstDb, "INSERT INTO chat_conv (id, conv_uid, proj_id, kind, title, last_seq, "
                          "created_ms, updated_ms) "
                          "VALUES (77, 'conv_remote_77', 1, 'dm_human', 'Remote77', 0, 1000, "
                          "1000);");
  return DM_OK;
}

/* TC-B1NEW-01: Follower chat.snapshot(5914) 异步扇出远端忙节点并安全处理同步失败路径 */
static int test_tc_b1new_01_snapshot_cluster_fanout(void)
{
  bf_test_db_fixture_st stFix;
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_workspace_hooks_st stWsH;
  bf_biz_chat_hooks_st stChatH;
  bf_api_local_rpc_opt_st stOpt;
  bf_push_presence_set_st stPSet;
  turn_row_q_st stSeedQ;
  rpc_wait_st stW;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;

  ASSERT_EQ(bf_test_db_fixture_open_ex(&stFix, "b1new_01", "b1new_01.db", DM_TRUE), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_follower";
  ASSERT_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);
  {
    bf_svc_sync_transport_hooks_st stTrH;
    memset(&stTrH, 0, sizeof(stTrH));
    ASSERT_EQ(bf_svc_sync_transport_start(0u, &stTrH), DM_OK);
  }
  ASSERT_EQ(bf_svc_sec_init(NULL), DM_OK);
  memset(&stWsH, 0, sizeof(stWsH));
  stWsH.pcLocalDeviceID = "dev_follower";
  stWsH.pcLocalOs = "linux";
  stWsH.pcBackupDir = stFix.acDir;
  ASSERT_EQ(bf_biz_workspace_init(&stWsH), DM_OK);
  memset(&stChatH, 0, sizeof(stChatH));
  stChatH.pcLocalDeviceID = "dev_follower";
  ASSERT_EQ(bf_biz_chat_init(&stChatH), DM_OK);

  /* 写入本地 bot/conv UID 映射并重载 UID 缓存 */
  memset(&stSeedQ, 0, sizeof(stSeedQ));
  stSeedQ.iPending = 1;
  dm_set_init_phase(DM_FALSE);
  ASSERT_EQ(dm_db_submit(seed_b1new01_uid_db_job, on_turn_q_done, &stSeedQ), DM_OK);
  wait_until_zero(&stSeedQ.iPending);
  ASSERT_EQ(stSeedQ.iRc, DM_OK);
  dm_set_init_phase(DM_TRUE);
  bf_biz_chat_fini();
  ASSERT_EQ(bf_biz_chat_init(&stChatH), DM_OK);

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = "dev_follower";
  stOpt.pcDataDir = stFix.acDir;
  stOpt.pfGetActiveStream = NULL;
  ASSERT_EQ(bf_api_local_rpc_init(&stOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 注册远端忙 peer 并通过 mock tx 返回 1 条远端活跃流（带 conv_uid/bot_uid 跨机映射） */
  memset(&g_stB1New01Peer, 0, sizeof(g_stB1New01Peer));
  g_stB1New01Peer.bReplyNow = DM_TRUE;
  bf_str_copy(g_stB1New01Peer.acReplyJson, sizeof(g_stB1New01Peer.acReplyJson),
              "{\"active_streams\":[{\"conv_id\":999,\"conv_uid\":\"conv_remote_77\","
              "\"bot_id\":888,\"bot_uid\":\"bot_remote_9\",\"turn_id\":808,"
              "\"phase\":\"streaming\",\"text\":\"remote_ok\"}],\"server_now_ms\":1799000000000}");
  ASSERT_EQ(sync_peer_register("dev_primary", NULL, DM_TRUE, b1new01_mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev_primary", DM_TRUE);

  memset(&stPSet, 0, sizeof(stPSet));
  stPSet.i64BotID = 9;
  stPSet.pcBotUID = "bot_remote_9";
  stPSet.eState = BF_BOT_ST_STREAMING;
  stPSet.i64ActiveTurnID = 808;
  stPSet.i64ActiveConvID = 77;
  stPSet.pcExecDeviceID = "dev_primary";
  ASSERT_EQ(push_presence_set_remote("dev_primary", 1u, 1u, &stPSet), DM_OK);

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_SNAPSHOT, "{}", 2u,
                                            on_rpc_done, &stW),
            DM_OK);
  wait_until_zero(&stW.iPending);
  ASSERT_EQ(stW.iRc, DM_OK);
  ASSERT_EQ(g_stB1New01Peer.u32TxCount, 1u);
  ASSERT_EQ(g_stB1New01Peer.u32LastLinkID, BF_RPC_CHAT_STREAM_RESUME);
  pstDoc = dm_json_read(stW.acResp, strlen(stW.acResp), 0u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  ASSERT_EQ(dm_json_bool(pstRoot, "/ok", DM_FALSE), DM_TRUE);
  ASSERT_EQ(dm_json_int(pstRoot, "/active_streams/0/conv_id", 0), 77);
  ASSERT_EQ(dm_json_int(pstRoot, "/active_streams/0/bot_id", 0), 9);
  ASSERT_EQ(dm_json_int(pstRoot, "/active_streams/0/turn_id", 0), 808);
  ASSERT_EQ(strcmp(dm_json_str(pstRoot, "/active_streams/0/phase", ""), "streaming"), 0);
  dm_json_doc_free(pstDoc);

  /* R1 P2-1 回归: 全部远端 peer 未注册导致 bf_svc_sync_rpc_call 同步失败时，0 UAF 返回本地流 */
  memset(&stPSet, 0, sizeof(stPSet));
  stPSet.i64BotID = 11;
  stPSet.pcBotUID = "bot_offline_11";
  stPSet.eState = BF_BOT_ST_THINKING;
  stPSet.i64ActiveTurnID = 909;
  stPSet.i64ActiveConvID = 88;
  stPSet.pcExecDeviceID = "dev_offline_peer";
  ASSERT_EQ(push_presence_set_remote("dev_offline_peer", 1u, 1u, &stPSet), DM_OK);
  (void)push_presence_clear_peer("dev_primary");
  g_stLocalRpc.stOpt.pfGetActiveStream = mock_get_active_stream;

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_SNAPSHOT, "{}", 2u,
                                            on_rpc_done, &stW),
            DM_OK);
  wait_until_zero(&stW.iPending);
  ASSERT_EQ(stW.iRc, DM_OK);
  pstDoc = dm_json_read(stW.acResp, strlen(stW.acResp), 0u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  ASSERT_EQ(dm_json_int(pstRoot, "/active_streams/0/turn_id", 0), 500);
  dm_json_doc_free(pstDoc);

  bf_api_local_rpc_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
  bf_svc_sync_transport_stop();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  bf_test_db_fixture_close(&stFix);
  drain_loop_nowait();
  printf("  [PASS] TC-B1NEW-01: chat.snapshot(5914) cluster fanout & sync-fail safety\n");
  return 0;
}

/* TC-B1NEW-02: 4869 acct.quota.get(force=false) 冷未命中 <50ms 非阻塞返 pending */
static int test_tc_b1new_02_quota_get_nonblocking_peek(void)
{
  bf_test_db_fixture_st stFix;
  bf_api_local_rpc_opt_st stOpt;
  rpc_wait_st stW;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iOpPend = 1;
  int64 i64T0 = 0;
  int64 i64Elapsed = 0;

  ASSERT_EQ(bf_test_db_fixture_open_ex(&stFix, "b1new_02", "b1new_02.db", DM_TRUE), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_sync_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_usage_init(NULL), DM_OK);
  usage_quota_reset();

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = "dev_local";
  stOpt.pcDataDir = stFix.acDir;
  ASSERT_EQ(bf_api_local_rpc_init(&stOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 配置不存在的 codex override 让 vendor_is_ready=true 且不会拉起长耗时真实进程 */
  iOpPend = 1;
  ASSERT_EQ(catalog_cli_override_set("codex", "/nonexistent/b1new02_dummy_codex",
                                     on_b1new_usage_op_done, &iOpPend),
            DM_OK);
  wait_until_zero(&iOpPend);

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  i64T0 = bf_now_utc_ms();
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_ACCT_QUOTA_GET,
                                            "{\"vendor\":\"codex\"}", 18u, on_rpc_done, &stW),
            DM_OK);
  i64Elapsed = bf_now_utc_ms() - i64T0;
  ASSERT_EQ(stW.iPending, 0);
  ASSERT_EQ(stW.iRc, DM_OK);
  ASSERT_TRUE(i64Elapsed < 50);

  pstDoc = dm_json_read(stW.acResp, strlen(stW.acResp), 0u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  ASSERT_EQ(strcmp(dm_json_str(pstRoot, "/vendor", ""), "codex"), 0);
  ASSERT_EQ(dm_json_bool(pstRoot, "/supported", DM_FALSE), DM_TRUE);
  ASSERT_EQ(dm_json_bool(pstRoot, "/valid", DM_TRUE), DM_FALSE);
  ASSERT_EQ(dm_json_bool(pstRoot, "/stale", DM_FALSE), DM_TRUE);
  ASSERT_EQ(strcmp(dm_json_str(pstRoot, "/data_source", ""), "pending"), 0);
  dm_json_doc_free(pstDoc);

  /* 不支持厂商仍返回 supported:false */
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_ACCT_QUOTA_GET,
                                            "{\"vendor\":\"deepseek\"}", 21u, on_rpc_done, &stW),
            DM_OK);
  ASSERT_EQ(stW.iPending, 0);
  ASSERT_EQ(stW.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stW.acResp, "\"supported\":false"));

  usage_quota_reset();
  bf_api_local_rpc_fini();
  drain_loop_nowait();
  bf_svc_usage_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  bf_test_db_fixture_close(&stFix);
  drain_loop_nowait();
  printf("  [PASS] TC-B1NEW-02: 4869 acct.quota.get cold miss non-blocking pending (<50ms)\n");
  return 0;
}

/* TC-B1NEW-03: 7937 catalog.list 0 本地活模型回退 11 静态模型；有活模型时优先活模型 */
static int test_tc_b1new_03_catalog_list_static_fallback(void)
{
  bf_test_db_fixture_st stFix;
  bf_api_local_rpc_opt_st stOpt;
  rpc_wait_st stW;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  uint32 u32ModelCnt = 0u;
  uint32 u32I = 0u;
  char acPtr[64];

  ASSERT_EQ(bf_test_db_fixture_open_ex(&stFix, "b1new_03", "b1new_03.db", DM_TRUE), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_sync_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_usage_init(NULL), DM_OK);
  catalog_runtime_models_clear();

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = "dev_linux_offline";
  stOpt.pcDataDir = stFix.acDir;
  ASSERT_EQ(bf_api_local_rpc_init(&stOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 1. 0 本地运行时模型 -> 返回 11 项静态模型，models_live=false 且 default_model 非空 */
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CATALOG_LIST, "{}", 2u,
                                            on_rpc_done, &stW),
            DM_OK);
  wait_until_zero(&stW.iPending);
  ASSERT_EQ(stW.iRc, DM_OK);
  pstDoc = dm_json_read(stW.acResp, strlen(stW.acResp), 0u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  for (u32I = 0u; u32I < BF_VENDOR_COUNT; u32I++)
  {
    const char *pcDef = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/vendors/%u/models_live", (unsigned)u32I);
    ASSERT_EQ(dm_json_bool(pstRoot, acPtr, DM_TRUE), DM_FALSE);
    (void)snprintf(acPtr, sizeof(acPtr), "/vendors/%u/default_model", (unsigned)u32I);
    pcDef = dm_json_str(pstRoot, acPtr, "");
    ASSERT_TRUE('\0' != pcDef[0]);
  }
  for (u32I = 0u; u32I < 32u; u32I++)
  {
    (void)snprintf(acPtr, sizeof(acPtr), "/models/%u/id", (unsigned)u32I);
    if (NULL == dm_json_str(pstRoot, acPtr, NULL))
    {
      break;
    }
    u32ModelCnt++;
  }
  ASSERT_EQ(u32ModelCnt, BF_CATALOG_MODEL_COUNT);
  dm_json_doc_free(pstDoc);

  /* 2. 注入 1 条运行时模型 -> 优先返回该活模型，非活厂商维持既有 default_model="" */
  {
    bf_cat_runtime_model_st stLive;
    memset(&stLive, 0, sizeof(stLive));
    bf_str_copy(stLive.acModelID, sizeof(stLive.acModelID), "live-test-model");
    bf_str_copy(stLive.acDisplayName, sizeof(stLive.acDisplayName), "Live Test Model");
    stLive.u32ContextWindow = 200000u;
    ASSERT_EQ(catalog_runtime_models_set("agy", "live-test-model", &stLive, 1u), DM_OK);
  }
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CATALOG_LIST, "{}", 2u,
                                            on_rpc_done, &stW),
            DM_OK);
  wait_until_zero(&stW.iPending);
  ASSERT_EQ(stW.iRc, DM_OK);
  pstDoc = dm_json_read(stW.acResp, strlen(stW.acResp), 0u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  ASSERT_EQ(strcmp(dm_json_str(pstRoot, "/models/0/id", ""), "live-test-model"), 0);
  ASSERT_TRUE(NULL == dm_json_str(pstRoot, "/models/1/id", NULL));
  ASSERT_EQ(strcmp(dm_json_str(pstRoot, "/vendors/0/default_model", ""), "live-test-model"), 0);
  ASSERT_EQ(dm_json_bool(pstRoot, "/vendors/0/models_live", DM_FALSE), DM_TRUE);
  ASSERT_EQ(strcmp(dm_json_str(pstRoot, "/vendors/1/default_model", "nonempty"), ""), 0);
  dm_json_doc_free(pstDoc);

  catalog_runtime_models_clear();
  bf_api_local_rpc_fini();
  drain_loop_nowait();
  bf_svc_usage_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  bf_test_db_fixture_close(&stFix);
  drain_loop_nowait();
  printf("  [PASS] TC-B1NEW-03: 7937 catalog.list 11-model static fallback & live priority\n");
  return 0;
}

/* TC-B1NEW-06: WS 1006 仅计已鉴权非服务端主动关闭真异常断开 */
static int test_tc_b1new_06_ws_abnormal_close_filtering(void)
{
  bf_test_db_fixture_st stFix;
  bf_api_local_rpc_opt_st stOpt;

  ASSERT_EQ(bf_test_db_fixture_open_ex(&stFix, "b1new_06", "b1new_06.db", DM_TRUE), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_sync_init(NULL), DM_OK);
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = "dev_local";
  stOpt.pcDataDir = stFix.acDir;
  ASSERT_EQ(bf_api_local_rpc_init(&stOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 1. 无槽位(已提前清理/未注册探连) 1006 -> 不计 ws_abnormal_close */
  bf__on_ws_close(9910u, 1006u, NULL);
  ASSERT_EQ(g_stLocalRpc.u64WsAbnormalClose, 0u);

  /* 2. 未鉴权槽位 1006 -> 不计 ws_abnormal_close */
  g_stLocalRpc.astWsConns[0].bUsed = DM_TRUE;
  g_stLocalRpc.astWsConns[0].u64ConnID = 9911u;
  g_stLocalRpc.astWsConns[0].bAuthed = DM_FALSE;
  g_stLocalRpc.astWsConns[0].bServerClosing = DM_FALSE;
  g_stLocalRpc.astWsConns[0].u32Role = DM_ROLE_UI;
  bf__on_ws_close(9911u, 1006u, NULL);
  ASSERT_EQ(g_stLocalRpc.u64WsAbnormalClose, 0u);

  /* 3. 已鉴权但已标 bServerClosing=true (服务端主动踢除/关机) 1006 -> 不计 */
  g_stLocalRpc.astWsConns[0].bUsed = DM_TRUE;
  g_stLocalRpc.astWsConns[0].u64ConnID = 9912u;
  g_stLocalRpc.astWsConns[0].bAuthed = DM_TRUE;
  g_stLocalRpc.astWsConns[0].bServerClosing = DM_FALSE;
  g_stLocalRpc.astWsConns[0].u32Role = DM_ROLE_UI;
  bf__rpc_ws_mark_closing(9912u);
  bf__on_ws_close(9912u, 1006u, NULL);
  ASSERT_EQ(g_stLocalRpc.u64WsAbnormalClose, 0u);

  /* 4. 已鉴权活连接真实 1006 -> 精确 +1 */
  g_stLocalRpc.astWsConns[0].bUsed = DM_TRUE;
  g_stLocalRpc.astWsConns[0].u64ConnID = 9913u;
  g_stLocalRpc.astWsConns[0].bAuthed = DM_TRUE;
  g_stLocalRpc.astWsConns[0].bServerClosing = DM_FALSE;
  g_stLocalRpc.astWsConns[0].u32Role = DM_ROLE_UI;
  bf__on_ws_close(9913u, 1006u, NULL);
  ASSERT_EQ(g_stLocalRpc.u64WsAbnormalClose, 1u);

  bf_api_local_rpc_fini();
  drain_loop_nowait();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  bf_test_db_fixture_close(&stFix);
  drain_loop_nowait();
  printf("  [PASS] TC-B1NEW-06: WS 1006 filters unauthed/server-closing & keeps real abnormal\n");
  return 0;
}

int main(void)
{
  size_t uLeak = 0u;

  dm_mem_tag_init();
  dm_set_loop_thread();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  printf("[test_bf684_early_phase_and_ws_liveness] starting 8 TCs...\n");
  if (0 != test_tc_bf684_01_be1_early_phase_and_heartbeat())
    return 1;
  if (0 != test_tc_bf684_02_be2a_chat_turn_streaming_backfill())
    return 1;
  if (0 != test_tc_bf684_03_be2b_chat_snapshot_active_streams())
    return 1;
  if (0 != test_tc_bf684_04_be2c_ws_dfx_stat_and_lazy_timer_0leak())
    return 1;
  if (0 != test_tc_b1new_01_snapshot_cluster_fanout())
    return 1;
  if (0 != test_tc_b1new_02_quota_get_nonblocking_peek())
    return 1;
  if (0 != test_tc_b1new_03_catalog_list_static_fallback())
    return 1;
  if (0 != test_tc_b1new_06_ws_abnormal_close_filtering())
    return 1;

  drain_loop_nowait();
  (void)dm_loop_close(dm_default_loop());
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[PASS] test_bf684_early_phase_and_ws_liveness (8/8 TCs, leaked_bytes=0)\n");
  return 0;
}
