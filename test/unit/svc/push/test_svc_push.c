/**
 ******************************************************************************
 * @file    test_svc_push.c
 * @brief   M2 消息与状态推送服务单元测试（覆盖 TC-SVC-006 ~ TC-SVC-008、TC-SVC-035 与 0 泄漏）。
 ******************************************************************************
 */

#include "api/local_rpc/bf_rpc_gen.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"

#include <dm.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct bf_svc_push_stats
{
  uint64 u64GlobalSeq;
  uint64 u64PresenceSeq;
  uint64 u64EmitCount;
  uint64 u64PresenceEmitCount;
  uint64 u64StreamSentCount;
  uint64 u64BackpressureDrops;
  uint64 u64StaleTurnRejected;
  uint64 u64LeaseSweptCount;
} bf_svc_push_stats_st;

typedef void (*bf_svc_push_disconnect_fn)(dm_in dm_conn_id_t u64ConnID, dm_io void *pvUser);

extern void bf_svc_push_set_mono_ms(dm_in uint64 u64NowMonoMs);
extern void bf_svc_push_set_disconnect_cb(dm_in bf_svc_push_disconnect_fn pfDisconnect,
                                          dm_io void *pvUser);
extern int bf_svc_push_sub_add(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32TopicMask);
extern void bf_svc_push_sub_remove(dm_in dm_conn_id_t u64ConnID);
extern int bf_svc_push_conn_set_queued(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32QueuedBytes);
extern int bf_svc_push_conn_flush_reliable(dm_in dm_conn_id_t u64ConnID,
                                           dm_out uint32 *pu32FlushedOut);
extern void bf_svc_push_get_stats(dm_out bf_svc_push_stats_st *pstOut);

typedef void (*bf_dfx_log_sink_fn)(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                   dm_io void *pvUser);
extern void bf_dfx_log_set_mono_ms(dm_in uint64 u64NowMonoMs);
extern void bf_dfx_log_set_sink(dm_in bf_dfx_log_sink_fn pfSink, dm_io void *pvUser);

#define T_CHECK(cond)                                                                              \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);    \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

typedef struct mock_sink
{
  uint32 u32TotalSent;
  uint32 u32BotEvents;
  uint32 u32MsgEvents;
  uint32 u32C1Stream;
  uint32 u32C2Stream;
  uint32 u32C2Msg;
  uint32 u32C2BotIdle;
  uint64 u64LastReplaySeq;
  uint32 u32ReplayCount;
  bool_t bC2Paused;
  dm_conn_id_t u64LastConn;
  char acLastBotJson[512];
} mock_sink_st;

static int mock_send_cb(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                        dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  mock_sink_st *pstS = (mock_sink_st *)pvUser;
  const char *pcJson = (const char *)pvJson;

  pstS->u32TotalSent++;
  pstS->u64LastConn = u64ConnID;
  if ((2u == u64ConnID) && (DM_TRUE == pstS->bC2Paused))
  {
    return DM_BUSY;
  }

  if (BF_TOPIC_BOT == u16TopicID)
  {
    pstS->u32BotEvents++;
    if ((NULL != pcJson) && (u32Len > 0u))
    {
      size_t uCp = (u32Len < (sizeof(pstS->acLastBotJson) - 1u))
                       ? (size_t)u32Len
                       : (sizeof(pstS->acLastBotJson) - 1u);
      memcpy(pstS->acLastBotJson, pcJson, uCp);
      pstS->acLastBotJson[uCp] = '\0';
    }
    if ((2u == u64ConnID) && (NULL != pcJson) && (NULL != strstr(pcJson, "\"state\":0")))
    {
      pstS->u32C2BotIdle++;
    }
  }
  else if (BF_TOPIC_MSG == u16TopicID)
  {
    pstS->u32MsgEvents++;
    if (2u == u64ConnID)
    {
      pstS->u32C2Msg++;
    }
    if ((10u == u64ConnID) && (NULL != pcJson) && (u32Len > 0u))
    {
      int iErr = DM_OK;
      dm_json_doc_t *pstDoc = dm_json_read(pcJson, u32Len, 4096u, &iErr);
      T_CHECK(NULL != pstDoc);
      uint64 u64Seq = dm_json_u64(dm_json_doc_root(pstDoc), "/seq", 0u);
      T_CHECK(u64Seq > pstS->u64LastReplaySeq);
      pstS->u64LastReplaySeq = u64Seq;
      pstS->u32ReplayCount++;
      dm_json_doc_free(pstDoc);
    }
  }
  else if (BF_TOPIC_TURN_STREAM == u16TopicID)
  {
    if (1u == u64ConnID)
    {
      pstS->u32C1Stream++;
    }
    else if (2u == u64ConnID)
    {
      pstS->u32C2Stream++;
    }
  }
  return DM_OK;
}

/* TC-SVC-006 (BF-476): 60s 租约续租（零冗余帧）与 3s 扫盘自动回收回 IDLE */
static void test_lease_60s_expire_and_heartbeat(void)
{
  mock_sink_st stSink;
  bf_svc_push_hooks_st stHooks;
  bf_push_presence_set_st stSet;
  bf_push_presence_st stCur;
  bf_svc_push_stats_st stStatsBefore;
  bf_svc_push_stats_st stStatsAfter;
  uint64 u64SeqStreaming = 0u;
  uint32 u32Swept = 0u;

  T_CHECK(60000u == BF_PUSH_LEASE_MS);
  memset(&stSink, 0, sizeof(stSink));
  stHooks.pfSend = mock_send_cb;
  stHooks.pvUser = &stSink;

  T_CHECK(DM_OK == bf_svc_push_init(&stHooks));
  T_CHECK(DM_OK == bf_svc_push_sub_add(1u, 0u));

  /* t = 1000ms: IDLE -> STARTING -> STREAMING */
  bf_svc_push_set_mono_ms(1000u);
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 101;
  stSet.eState = BF_BOT_ST_STARTING;
  stSet.i64ActiveTurnID = 5001;
  stSet.i64ActiveConvID = 9001;
  stSet.pcExecDeviceID = "dev-mac-01";
  T_CHECK(DM_OK == push_presence_set(&stSet));

  stSet.eState = BF_BOT_ST_STREAMING;
  T_CHECK(DM_OK == push_presence_set(&stSet));

  T_CHECK(DM_OK == push_presence_get(101, &stCur));
  T_CHECK(BF_BOT_ST_STREAMING == stCur.eState);
  T_CHECK(DM_TRUE == stCur.bCanStop);
  T_CHECK(5001 == stCur.i64ActiveTurnID);
  u64SeqStreaming = stCur.u64PresenceSeq;

  /* 第 6s (t=7000ms)、第 11s (t=12000ms) 心跳续租：确认零冗余推送帧 */
  bf_svc_push_get_stats(&stStatsBefore);
  bf_svc_push_set_mono_ms(7000u);
  T_CHECK(DM_OK == push_presence_heartbeat(101, 5001));
  T_CHECK(0u == push_presence_sweep(7000u));

  bf_svc_push_set_mono_ms(12000u);
  T_CHECK(DM_OK == push_presence_heartbeat(101, 5001));
  T_CHECK(0u == push_presence_sweep(12000u));

  bf_svc_push_get_stats(&stStatsAfter);
  T_CHECK(stStatsAfter.u64EmitCount == stStatsBefore.u64EmitCount);

  /* 停止心跳后第 15s (t=27000ms) 与第 59.999s (t=71999ms)：仍处于 STREAMING（到期点
   * 12000+60000=72000ms） */
  T_CHECK(0u == push_presence_sweep(27000u));
  T_CHECK(0u == push_presence_sweep(71999u));
  T_CHECK(DM_OK == push_presence_get(101, &stCur));
  T_CHECK(BF_BOT_ST_STREAMING == stCur.eState);

  /* 到达 60s 租约到期点 (t=72000ms) 自动回收回 IDLE */
  u32Swept = push_presence_sweep(72000u);
  T_CHECK(1u == u32Swept);

  T_CHECK(DM_OK == push_presence_get(101, &stCur));
  T_CHECK(BF_BOT_ST_IDLE == stCur.eState);
  T_CHECK(0 == stCur.i64ActiveTurnID);
  T_CHECK(DM_FALSE == stCur.bCanStop);
  T_CHECK(stCur.u64PresenceSeq > u64SeqStreaming);
  T_CHECK(stSink.u32BotEvents == 3u); /* STARTING + STREAMING + swept IDLE */

  bf_svc_push_fini();
  (void)printf("[PASS] TC-SVC-006 lease_60s_expire_and_heartbeat\n");
}

/* TC-SVC-007: 2048 槽环形重放缺口 (-202101)、精确补推 50 条与旧 turn_id 回写拦截 */
static void test_replay_2048_gap_and_stale_turn(void)
{
  mock_sink_st stSink;
  bf_svc_push_hooks_st stHooks;
  bf_push_presence_set_st stSet;
  bf_push_presence_st stCur;
  uint32 u32I = 0u;
  uint32 u32Replayed = 0u;
  char acBuf[64];

  memset(&stSink, 0, sizeof(stSink));
  stHooks.pfSend = mock_send_cb;
  stHooks.pvUser = &stSink;

  T_CHECK(DM_OK == bf_svc_push_init(&stHooks));
  bf_svc_push_set_mono_ms(5000u);

  /* 连续发射 2100 条非流式 TOPIC_MSG 事件 */
  for (u32I = 1u; u32I <= 2100u; u32I++)
  {
    int iLen = snprintf(acBuf, sizeof(acBuf), "{\"seq\":%u}", (unsigned)u32I);
    T_CHECK(iLen > 0);
    T_CHECK(DM_OK == push_emit(BF_TOPIC_MSG, "msg", acBuf, (uint32)iLen));
  }

  /* last_seq=1 已被 2048 槽覆写 -> 精确返回 -202101 (BF_PUSH_E_REPLAY_GAP) */
  T_CHECK(BF_PUSH_E_REPLAY_GAP == push_replay_since(10u, 1u, &u32Replayed));
  T_CHECK(0u == u32Replayed);

  /* last_seq=2050 -> 无缺口补推 50 条 (2051..2100)，严格递增 */
  T_CHECK(DM_OK == push_replay_since(10u, 2050u, &u32Replayed));
  T_CHECK(50u == u32Replayed);
  T_CHECK(50u == stSink.u32ReplayCount);
  T_CHECK(2100u == stSink.u64LastReplaySeq);

  /* Bot 走完 turn=777 回 IDLE 后，尝试以旧 turn_id=777 或非法直跳写入 STREAMING */
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 202;
  stSet.eState = BF_BOT_ST_STARTING;
  stSet.i64ActiveTurnID = 777;
  T_CHECK(DM_OK == push_presence_set(&stSet));
  stSet.eState = BF_BOT_ST_IDLE;
  T_CHECK(DM_OK == push_presence_set(&stSet));

  /* 延迟旧包试图把已 IDLE 的 Bot 改回 STREAMING（非法跃迁） */
  stSet.eState = BF_BOT_ST_STREAMING;
  stSet.i64ActiveTurnID = 777;
  T_CHECK(DM_INVALID == push_presence_set(&stSet));

  /* 延迟旧包试图用已完成 turn_id=777 重新 STARTING（旧 turn 防护） */
  stSet.eState = BF_BOT_ST_STARTING;
  stSet.i64ActiveTurnID = 777;
  T_CHECK(DM_INVALID == push_presence_set(&stSet));

  T_CHECK(DM_OK == push_presence_get(202, &stCur));
  T_CHECK(BF_BOT_ST_IDLE == stCur.eState);

  bf_svc_push_fini();
  (void)printf("[PASS] TC-SVC-007 replay_2048_gap_and_stale_turn\n");
}

/* TC-SVC-008: 慢客户端流式背压 (-202102) 不拖垮健康客户端，恢复后必达终态 100% 送达 */
static void test_slow_client_backpressure(void)
{
  mock_sink_st stSink;
  bf_svc_push_hooks_st stHooks;
  bf_push_presence_set_st stSet;
  bf_svc_push_stats_st stStats;
  char acChunk[1200];
  uint32 u32I = 0u;
  uint32 u32BpHits = 0u;
  uint32 u32Flushed = 0u;

  memset(&stSink, 0, sizeof(stSink));
  memset(acChunk, 'x', sizeof(acChunk) - 1u);
  acChunk[0] = '{';
  acChunk[sizeof(acChunk) - 2u] = '}';
  acChunk[sizeof(acChunk) - 1u] = '\0';

  stHooks.pfSend = mock_send_cb;
  stHooks.pvUser = &stSink;

  T_CHECK(DM_OK == bf_svc_push_init(&stHooks));
  bf_svc_push_set_mono_ms(10000u);
  T_CHECK(DM_OK == bf_svc_push_sub_add(1u, 0u)); /* 健康客户端 C1 */
  T_CHECK(DM_OK == bf_svc_push_sub_add(2u, 0u)); /* 慢客户端 C2 */

  /* 先把 Bot 置为 STREAMING */
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 303;
  stSet.eState = BF_BOT_ST_STARTING;
  stSet.i64ActiveTurnID = 888;
  T_CHECK(DM_OK == push_presence_set(&stSet));
  stSet.eState = BF_BOT_ST_STREAMING;
  T_CHECK(DM_OK == push_presence_set(&stSet));

  /* 模拟 C2 暂停读取，TCP 写队列积压超过 512KB 高水位 */
  stSink.bC2Paused = DM_TRUE;
  T_CHECK(DM_OK == bf_svc_push_conn_set_queued(2u, 600u * 1024u));

  /* 灌入 1000 条 TOPIC_TURN_STREAM（> 1MB） */
  for (u32I = 0u; u32I < 1000u; u32I++)
  {
    int iRc = push_emit(BF_TOPIC_TURN_STREAM, "s", acChunk, (uint32)(sizeof(acChunk) - 1u));
    if (BF_PUSH_E_BACKPRESSURE == iRc)
    {
      u32BpHits++;
    }
  }
  T_CHECK(1000u == stSink.u32C1Stream); /* C1 无延迟 100% 收到 */
  T_CHECK(0u == stSink.u32C2Stream);    /* C2 流式中间帧全部被背压丢弃 */
  T_CHECK(1000u == u32BpHits);

  bf_svc_push_get_stats(&stStats);
  T_CHECK(1000u == stStats.u64BackpressureDrops);

  /* 回合结束：发必达 TOPIC_MSG 与 TOPIC_BOT(IDLE) */
  T_CHECK(DM_OK == push_emit(BF_TOPIC_MSG, "m", "{\"msg_id\":99,\"final\":true}", 26u));
  stSet.eState = BF_BOT_ST_IDLE;
  T_CHECK(DM_OK == push_presence_set(&stSet));

  /* 恢复 C2 读取并冲刷必达队列：确认末尾完整消息与 IDLE 态 100% 送达 */
  stSink.bC2Paused = DM_FALSE;
  T_CHECK(DM_OK == bf_svc_push_conn_set_queued(2u, 0u));
  T_CHECK(DM_OK == bf_svc_push_conn_flush_reliable(2u, &u32Flushed));
  T_CHECK(2u == u32Flushed);
  T_CHECK(1u == stSink.u32C2Msg);
  T_CHECK(1u == stSink.u32C2BotIdle);

  bf_svc_push_fini();
  (void)printf("[PASS] TC-SVC-008 slow_client_backpressure\n");
}

/* TC-SVC-035: 512 个 Bot 槽位上限、第 513 个返 DM_BUSY 与最久 IDLE 槽安全淘汰 */
static void test_bot_512_slots_and_eviction(void)
{
  bf_push_presence_set_st stSet;
  bf_push_presence_st stCur;
  uint32 u32I = 0u;

  T_CHECK(DM_OK == bf_svc_push_init(NULL));

  /* 填满 512 个活跃 QUEUED Bot 槽 */
  for (u32I = 1u; u32I <= BF_PUSH_BOT_MAX; u32I++)
  {
    bf_svc_push_set_mono_ms(1000u + (uint64)u32I);
    memset(&stSet, 0, sizeof(stSet));
    stSet.i64BotID = (int64)u32I;
    stSet.eState = BF_BOT_ST_QUEUED;
    stSet.i64ActiveTurnID = (int64)(10000u + u32I);
    T_CHECK(DM_OK == push_presence_set(&stSet));
  }

  /* 第 513 个活跃 Bot 优雅返 DM_BUSY(-100005)，不越界 */
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 513;
  stSet.eState = BF_BOT_ST_QUEUED;
  stSet.i64ActiveTurnID = 20513;
  T_CHECK(DM_BUSY == push_presence_set(&stSet));

  /* 将 Bot #1 转回 IDLE 后，第 513 个 Bot 触发最久 IDLE 槽安全淘汰成功入住 */
  bf_svc_push_set_mono_ms(5000u);
  stSet.i64BotID = 1;
  stSet.eState = BF_BOT_ST_IDLE;
  stSet.i64ActiveTurnID = 10001;
  T_CHECK(DM_OK == push_presence_set(&stSet));

  bf_svc_push_set_mono_ms(6000u);
  stSet.i64BotID = 513;
  stSet.eState = BF_BOT_ST_QUEUED;
  stSet.i64ActiveTurnID = 20513;
  T_CHECK(DM_OK == push_presence_set(&stSet));

  T_CHECK(DM_OK == push_presence_get(513, &stCur));
  T_CHECK(BF_BOT_ST_QUEUED == stCur.eState);

  bf_svc_push_fini();
  (void)printf("[PASS] TC-SVC-035 bot_512_slots_and_eviction\n");
}

typedef struct reentrant_ctx
{
  uint32 u32SendCalls;
  uint32 u32DisconnectCalls;
  dm_conn_id_t u64DisconnectedConn;
  bool_t bJsonEscapedOk;
} reentrant_ctx_st;

static int reentrant_send_cb(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                             dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  reentrant_ctx_st *pstC = (reentrant_ctx_st *)pvUser;
  pstC->u32SendCalls++;
  if (BF_TOPIC_BOT == u16TopicID)
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstDoc = dm_json_read((const char *)pvJson, u32Len, 4096u, &iErr);
    T_CHECK(NULL != pstDoc);
    const char *pcDev = dm_json_str(dm_json_doc_root(pstDoc), "/exec_device_id", "");
    if (0 == strcmp(pcDev, "dev-\"quoted\"\\slash"))
    {
      pstC->bJsonEscapedOk = DM_TRUE;
    }
    dm_json_doc_free(pstDoc);
  }
  /* 回调重入移除当前订阅：严禁 u32RelCnt-- 下溢死循环 */
  if (99u == u64ConnID)
  {
    bf_svc_push_sub_remove(u64ConnID);
  }
  return DM_OK;
}

static void on_push_disconnect_cb(dm_in dm_conn_id_t u64ConnID, dm_io void *pvUser)
{
  reentrant_ctx_st *pstC = (reentrant_ctx_st *)pvUser;
  pstC->u32DisconnectCalls++;
  pstC->u64DisconnectedConn = u64ConnID;
}

/* P1-2 + P2 回归：pfSend 重入 sub_remove 无下溢死循环 + JSON 转义 + 30s 断连回调 */
static void test_reentrant_flush_json_escape_and_stall_disc(void)
{
  reentrant_ctx_st stCtx;
  bf_svc_push_hooks_st stHooks;
  bf_push_presence_set_st stSet;
  uint32 u32Flushed = 0u;

  memset(&stCtx, 0, sizeof(stCtx));
  stHooks.pfSend = reentrant_send_cb;
  stHooks.pvUser = &stCtx;

  T_CHECK(DM_OK == bf_svc_push_init(&stHooks));
  bf_svc_push_set_disconnect_cb(on_push_disconnect_cb, &stCtx);
  bf_svc_push_set_mono_ms(1000u);
  T_CHECK(DM_OK == bf_svc_push_sub_add(99u, 0u));
  T_CHECK(DM_OK == bf_svc_push_sub_add(88u, 0u));

  /* 1. 验证 acExecDeviceID 含引号与反斜杠时标准 JSON 转义无注入破坏 */
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 707;
  stSet.eState = BF_BOT_ST_STARTING;
  stSet.i64ActiveTurnID = 70701;
  stSet.pcExecDeviceID = "dev-\"quoted\"\\slash";
  T_CHECK(DM_OK == push_presence_set(&stSet));
  T_CHECK(DM_TRUE == stCtx.bJsonEscapedOk);

  /* 2. 向 conn=99 积压 3 条必达消息，flush 时首次 pfSend 回调重入 sub_remove(99) */
  T_CHECK(DM_OK == bf_svc_push_sub_add(99u, 0u));
  T_CHECK(DM_OK == bf_svc_push_conn_set_queued(99u, 600u * 1024u));
  T_CHECK(DM_OK == push_emit(BF_TOPIC_MSG, "m", "{\"n\":1}", 7u));
  T_CHECK(DM_OK == push_emit(BF_TOPIC_MSG, "m", "{\"n\":2}", 7u));
  T_CHECK(DM_OK == push_emit(BF_TOPIC_MSG, "m", "{\"n\":3}", 7u));
  T_CHECK(DM_OK == bf_svc_push_conn_set_queued(99u, 0u));
  stCtx.u32SendCalls = 0u;
  T_CHECK(DM_OK == bf_svc_push_conn_flush_reliable(99u, &u32Flushed));
  T_CHECK(1u == u32Flushed);
  T_CHECK(1u == stCtx.u32SendCalls);

  /* 3. conn=88 必达队列停滞 >= 30s 触发退订与断连回调 */
  T_CHECK(DM_OK == bf_svc_push_conn_set_queued(88u, 600u * 1024u));
  bf_svc_push_set_mono_ms(10000u);
  T_CHECK(DM_OK == push_emit(BF_TOPIC_MSG, "m", "{\"k\":1}", 7u));
  bf_svc_push_set_mono_ms(41000u);
  T_CHECK(DM_OK == push_emit(BF_TOPIC_MSG, "m", "{\"k\":2}", 7u));
  T_CHECK(1u == stCtx.u32DisconnectCalls);
  T_CHECK(88u == stCtx.u64DisconnectedConn);

  bf_svc_push_fini();
  (void)printf("[PASS] P1-2/P2 reentrant_flush_json_escape_and_stall_disc\n");
}

typedef struct dfx_cap
{
  uint32 u32Count;
  dm_log_level_et eLastLvl;
  char acLastLine[640];
} dfx_cap_st;

static void on_dfx_capture(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                           dm_io void *pvUser)
{
  dfx_cap_st *pstC = (dfx_cap_st *)pvUser;
  pstC->u32Count++;
  pstC->eLastLvl = eLevel;
  (void)snprintf(pstC->acLastLine, sizeof(pstC->acLastLine), "%s", (NULL != pcLine) ? pcLine : "");
}

/* BF-477: VRP/Comware 单行结构化格式、凭据脱敏与 60s 热路径限频汇总 */
static void test_dfx_log_vrp_format_and_ratelimit(void)
{
  dfx_cap_st stCap;
  bf_dfx_rl_bucket_st stBkt;
  bf_dfx_ctx_st stCtx;
  uint32 u32I = 0u;

  memset(&stCap, 0, sizeof(stCap));
  memset(&stBkt, 0, sizeof(stBkt));
  bf_dfx_log_set_sink(on_dfx_capture, &stCap);
  bf_dfx_log_set_mono_ms(10000u);

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.pcOp = "mcp.http.err";
  stCtx.i64ConvID = 12;
  stCtx.i64BotID = 3;
  stCtx.i64TurnID = 99;
  stCtx.u32SlotID = 4u;
  stCtx.i32Rc = -204002;
  stCtx.i64Ms = 7;

  bf_dfx_log_emit(DM_LOG_LEVEL_WARN, "api.mcp", __FILE__, __LINE__, &stCtx,
                  "http=400\nBearer super_secret_tok token=abc12345");
  T_CHECK(1u == stCap.u32Count);
  T_CHECK(DM_LOG_LEVEL_WARN == stCap.eLastLvl);
  T_CHECK(0 == strncmp(stCap.acLastLine,
                       "%%01MCP/4/MCP_HTTP_ERR(l): conv=12 bot=3 turn=99 slot=4 rc=-204002 ms=7 ",
                       72u));
  T_CHECK(NULL == strchr(stCap.acLastLine, '\n'));
  T_CHECK(NULL == strstr(stCap.acLastLine, "super_secret_tok"));
  T_CHECK(NULL == strstr(stCap.acLastLine, "abc12345"));

  /* 60s 窗口突发上限 3 条：连打 10 条仅放行 3 条，其余 7 条静默累计并在下一窗口首条带 suppressed=7
   */
  stCap.u32Count = 0u;
  stCtx.pcOp = "PUSH_BACKPRESSURE_DROP";
  for (u32I = 0u; u32I < 10u; u32I++)
  {
    bf_dfx_log_emit_rl(DM_LOG_LEVEL_WARN, "svc.push", __FILE__, __LINE__, &stBkt,
                       BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stCtx, "seq=%u", (unsigned)u32I);
  }
  T_CHECK(3u == stCap.u32Count);
  T_CHECK(7u == stBkt.u32Suppressed);

  /* 推进 60000ms 进入下一窗口：首条输出附 suppressed=7 且清零计数 */
  bf_dfx_log_set_mono_ms(70000u);
  bf_dfx_log_emit_rl(DM_LOG_LEVEL_WARN, "svc.push", __FILE__, __LINE__, &stBkt,
                     BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stCtx, "seq=10");
  T_CHECK(4u == stCap.u32Count);
  T_CHECK(0u == stBkt.u32Suppressed);
  T_CHECK(NULL != strstr(stCap.acLastLine, "%%01PUSH/4/PUSH_BACKPRESSURE_DROP(l):"));
  T_CHECK(NULL != strstr(stCap.acLastLine, "suppressed=7"));

  bf_dfx_log_set_sink(NULL, NULL);
  bf_dfx_log_set_mono_ms(0u);
  (void)printf("[PASS] BF-477 dfx_log_vrp_format_and_ratelimit\n");
}

/* TC-L1-10 / TC-L1-11 (BF-520): 11 态枚举向后兼容、state_name 双兼容序列化、WAITING_USER/ERROR 免扫
 */
static void test_bf520_11state_presence_and_waiting_user_lease(void)
{
  mock_sink_st stSink;
  bf_svc_push_hooks_st stHooks;
  bf_push_presence_set_st stSet;
  bf_push_presence_st stCur;
  bf_push_presence_st astAll[16];
  uint64 u64PrevSeq = 0u;
  uint32 u32AllCnt = 0u;

  /* 1. 枚举数值向后兼容 (0..4 不变，5..10 顺序追加) 与 state_name 映射 */
  T_CHECK(0 == (int)BF_BOT_ST_IDLE);
  T_CHECK(1 == (int)BF_BOT_ST_QUEUED);
  T_CHECK(2 == (int)BF_BOT_ST_STARTING);
  T_CHECK(3 == (int)BF_BOT_ST_STREAMING);
  T_CHECK(4 == (int)BF_BOT_ST_CANCELLING);
  T_CHECK(5 == (int)BF_BOT_ST_THINKING);
  T_CHECK(6 == (int)BF_BOT_ST_TOOL_CALLING);
  T_CHECK(7 == (int)BF_BOT_ST_WAITING_USER);
  T_CHECK(8 == (int)BF_BOT_ST_PAUSED);
  T_CHECK(9 == (int)BF_BOT_ST_ERROR);
  T_CHECK(10 == (int)BF_BOT_ST_OFFLINE);
  T_CHECK(0 == strcmp(push_presence_state_name(BF_BOT_ST_IDLE), "IDLE"));
  T_CHECK(0 == strcmp(push_presence_state_name(BF_BOT_ST_THINKING), "THINKING"));
  T_CHECK(0 == strcmp(push_presence_state_name(BF_BOT_ST_TOOL_CALLING), "TOOL_CALLING"));
  T_CHECK(0 == strcmp(push_presence_state_name(BF_BOT_ST_WAITING_USER), "WAITING_USER"));
  T_CHECK(0 == strcmp(push_presence_state_name(BF_BOT_ST_PAUSED), "PAUSED"));
  T_CHECK(0 == strcmp(push_presence_state_name(BF_BOT_ST_ERROR), "ERROR"));
  T_CHECK(0 == strcmp(push_presence_state_name(BF_BOT_ST_OFFLINE), "OFFLINE"));

  memset(&stSink, 0, sizeof(stSink));
  stHooks.pfSend = mock_send_cb;
  stHooks.pvUser = &stSink;
  T_CHECK(DM_OK == bf_svc_push_init(&stHooks));
  T_CHECK(DM_OK == bf_svc_push_sub_add(1u, 0u));
  bf_svc_push_set_mono_ms(10000u);

  /* 2. 非法跃迁保护：IDLE -> STREAMING / CANCELLING 仍被拦 */
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 901;
  stSet.eState = BF_BOT_ST_STREAMING;
  T_CHECK(DM_INVALID == push_presence_set(&stSet));
  stSet.eState = BF_BOT_ST_CANCELLING;
  T_CHECK(DM_INVALID == push_presence_set(&stSet));

  /* 3. 全链路跃迁：IDLE -> STARTING -> THINKING -> TOOL_CALLING -> WAITING_USER */
  stSet.eState = BF_BOT_ST_STARTING;
  stSet.i64ActiveTurnID = 7001;
  stSet.i64ActiveConvID = 8001;
  stSet.pcExecDeviceID = "dev-w1a";
  T_CHECK(DM_OK == push_presence_set(&stSet));

  stSet.eState = BF_BOT_ST_THINKING;
  T_CHECK(DM_OK == push_presence_set(&stSet));
  T_CHECK(NULL != strstr(stSink.acLastBotJson, "\"state\":5"));
  T_CHECK(NULL != strstr(stSink.acLastBotJson, "\"state_name\":\"THINKING\""));

  stSet.eState = BF_BOT_ST_TOOL_CALLING;
  T_CHECK(DM_OK == push_presence_set(&stSet));
  T_CHECK(NULL != strstr(stSink.acLastBotJson, "\"state\":6"));
  T_CHECK(NULL != strstr(stSink.acLastBotJson, "\"state_name\":\"TOOL_CALLING\""));

  stSet.eState = BF_BOT_ST_WAITING_USER;
  stSet.pcWaitKind = "question";
  stSet.pcWaitRefID = "td_q_901";
  T_CHECK(DM_OK == push_presence_set(&stSet));
  T_CHECK(DM_OK == push_presence_get(901, &stCur));
  T_CHECK(BF_BOT_ST_WAITING_USER == stCur.eState);
  T_CHECK(DM_TRUE == stCur.bCanStop);
  T_CHECK(0u == stCur.u64LeaseExpireMs);
  T_CHECK(0 == strcmp(stCur.acWaitKind, "question"));
  T_CHECK(0 == strcmp(stCur.acWaitRefID, "td_q_901"));
  T_CHECK(NULL != strstr(stSink.acLastBotJson, "\"state\":7"));
  T_CHECK(NULL != strstr(stSink.acLastBotJson, "\"state_name\":\"WAITING_USER\""));
  T_CHECK(NULL != strstr(stSink.acLastBotJson, "\"wait_kind\":\"question\""));
  T_CHECK(NULL != strstr(stSink.acLastBotJson, "\"wait_ref_id\":\"td_q_901\""));
  u64PrevSeq = stCur.u64PresenceSeq;

  /* 4. 对照组 Bot 902 处于 STREAMING：120s 后仅 902 被扫回 IDLE，901 严格保持 WAITING_USER */
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 902;
  stSet.eState = BF_BOT_ST_STARTING;
  stSet.i64ActiveTurnID = 7002;
  T_CHECK(DM_OK == push_presence_set(&stSet));
  stSet.eState = BF_BOT_ST_STREAMING;
  T_CHECK(DM_OK == push_presence_set(&stSet));

  T_CHECK(1u == push_presence_sweep(130000u));
  T_CHECK(DM_OK == push_presence_get(902, &stCur));
  T_CHECK(BF_BOT_ST_IDLE == stCur.eState);
  T_CHECK(DM_OK == push_presence_get(901, &stCur));
  T_CHECK(BF_BOT_ST_WAITING_USER == stCur.eState);
  T_CHECK(0 == strcmp(stCur.acWaitRefID, "td_q_901"));
  T_CHECK(stCur.u64PresenceSeq == u64PrevSeq);

  /* 5. 切离 WAITING_USER -> STREAMING -> ERROR (带摘要且免扫) -> 新轮 STARTING 清摘要 */
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 901;
  stSet.eState = BF_BOT_ST_STREAMING;
  stSet.i64ActiveTurnID = 7001;
  T_CHECK(DM_OK == push_presence_set(&stSet));
  T_CHECK(DM_OK == push_presence_get(901, &stCur));
  T_CHECK('\0' == stCur.acWaitKind[0]);
  T_CHECK('\0' == stCur.acWaitRefID[0]);

  stSet.eState = BF_BOT_ST_ERROR;
  stSet.pcErrorSummary = "CLI auth expired";
  T_CHECK(DM_OK == push_presence_set(&stSet));
  T_CHECK(0u == push_presence_sweep(260000u));
  T_CHECK(DM_OK == push_presence_get(901, &stCur));
  T_CHECK(BF_BOT_ST_ERROR == stCur.eState);
  T_CHECK(0 == strcmp(stCur.acErrorSummary, "CLI auth expired"));
  T_CHECK(DM_FALSE == stCur.bCanStop);

  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 901;
  stSet.eState = BF_BOT_ST_STARTING;
  stSet.i64ActiveTurnID = 7003;
  T_CHECK(DM_OK == push_presence_set(&stSet));
  T_CHECK(DM_OK == push_presence_get(901, &stCur));
  T_CHECK(BF_BOT_ST_STARTING == stCur.eState);
  T_CHECK('\0' == stCur.acErrorSummary[0]);

  /* 6. PAUSED / OFFLINE + push_presence_list_all 快照导出 */
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 903;
  stSet.eState = BF_BOT_ST_PAUSED;
  T_CHECK(DM_OK == push_presence_set(&stSet));
  stSet.i64BotID = 904;
  stSet.eState = BF_BOT_ST_OFFLINE;
  T_CHECK(DM_OK == push_presence_set(&stSet));
  u32AllCnt = push_presence_list_all(astAll, 16u);
  T_CHECK(u32AllCnt >= 4u);

  bf_svc_push_fini();
  (void)printf("[PASS] TC-L1-10/11 BF-520 11-state presence & WAITING_USER/ERROR lease exempt\n");
}

static void test_w91_bf598_presence_last_completed_monotonic(void)
{
  mock_sink_st stSink;
  bf_svc_push_hooks_st stHooks;
  bf_push_presence_set_st stSet;
  bf_push_presence_st stGot;
  bf_push_presence_st astAll[8];
  uint32 u32AllCnt = 0u;
  uint32 u32I = 0u;
  bool_t bFound980 = DM_FALSE;

  memset(&stSink, 0, sizeof(stSink));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfSend = mock_send_cb;
  stHooks.pvUser = &stSink;

  bf_svc_push_set_mono_ms(200000u);
  T_CHECK(DM_OK == bf_svc_push_init(&stHooks));
  T_CHECK(DM_OK == bf_svc_push_sub_add(1u, 0u));

  /* 1. 未设置 last_completed_at_ms 时不输出该字段（IDLE -> STARTING -> THINKING） */
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 980;
  stSet.eState = BF_BOT_ST_STARTING;
  stSet.i64ActiveTurnID = 5981;
  stSet.i64ActiveConvID = 10;
  stSet.pcExecDeviceID = "dev_mac";
  T_CHECK(DM_OK == push_presence_set(&stSet));
  stSet.eState = BF_BOT_ST_THINKING;
  T_CHECK(DM_OK == push_presence_set(&stSet));
  T_CHECK(NULL == strstr(stSink.acLastBotJson, "\"last_completed_at_ms\""));

  /* 2. done 切 IDLE 写入 5000 -> 保留并输出到 TOPIC_BOT JSON */
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 980;
  stSet.eState = BF_BOT_ST_IDLE;
  stSet.i64LastCompletedAtMs = 5000;
  T_CHECK(DM_OK == push_presence_set(&stSet));
  memset(&stGot, 0, sizeof(stGot));
  T_CHECK(DM_OK == push_presence_get(980, &stGot));
  T_CHECK(5000 == stGot.i64LastCompletedAtMs);
  T_CHECK(NULL != strstr(stSink.acLastBotJson, "\"last_completed_at_ms\":5000"));

  /* 3. IDLE -> STARTING -> THINKING(0) -> IDLE(0) 跨态不丢失 5000 */
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 980;
  stSet.eState = BF_BOT_ST_STARTING;
  stSet.i64ActiveTurnID = 5982;
  stSet.i64ActiveConvID = 11;
  stSet.pcExecDeviceID = "dev_mac";
  T_CHECK(DM_OK == push_presence_set(&stSet));
  stSet.eState = BF_BOT_ST_THINKING;
  T_CHECK(DM_OK == push_presence_set(&stSet));
  T_CHECK(DM_OK == push_presence_get(980, &stGot));
  T_CHECK(5000 == stGot.i64LastCompletedAtMs);
  T_CHECK(NULL != strstr(stSink.acLastBotJson, "\"last_completed_at_ms\":5000"));

  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 980;
  stSet.eState = BF_BOT_ST_IDLE;
  stSet.i64LastCompletedAtMs = 0;
  T_CHECK(DM_OK == push_presence_set(&stSet));
  T_CHECK(DM_OK == push_presence_get(980, &stGot));
  T_CHECK(5000 == stGot.i64LastCompletedAtMs);
  T_CHECK(NULL != strstr(stSink.acLastBotJson, "\"last_completed_at_ms\":5000"));

  /* 4. 更小值 3000 不回退，更大值 8000 单调推进且 list_all 导出 */
  stSet.i64LastCompletedAtMs = 3000;
  T_CHECK(DM_OK == push_presence_set(&stSet));
  T_CHECK(DM_OK == push_presence_get(980, &stGot));
  T_CHECK(5000 == stGot.i64LastCompletedAtMs);

  stSet.i64LastCompletedAtMs = 8000;
  T_CHECK(DM_OK == push_presence_set(&stSet));
  T_CHECK(DM_OK == push_presence_get(980, &stGot));
  T_CHECK(8000 == stGot.i64LastCompletedAtMs);
  T_CHECK(NULL != strstr(stSink.acLastBotJson, "\"last_completed_at_ms\":8000"));

  u32AllCnt = push_presence_list_all(astAll, 8u);
  for (u32I = 0u; u32I < u32AllCnt; u32I++)
  {
    if (980 == astAll[u32I].i64BotID)
    {
      T_CHECK(8000 == astAll[u32I].i64LastCompletedAtMs);
      bFound980 = DM_TRUE;
    }
  }
  T_CHECK(DM_TRUE == bFound980);

  bf_svc_push_fini();
  (void)printf("[PASS] TC-W91-598-C3 BF-598 presence last_completed_at_ms monotonic & TOPIC_BOT\n");
}

static void test_bf617_remote_presence_and_anti_loop(void)
{
  mock_sink_st stSink;
  bf_svc_push_hooks_st stHooks;
  bf_push_presence_set_st stSet;
  bf_push_presence_st stGot;
  bf_push_presence_st astAct[8];
  uint32 u32ActCnt = 0u;
  uint32 u32LocalSubBefore = 0u;

  memset(&stSink, 0, sizeof(stSink));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfSend = mock_send_cb;
  stHooks.pvUser = &stSink;

  T_CHECK(DM_OK == bf_svc_push_init(&stHooks));
  bf_svc_push_set_mono_ms(300000u);
  T_CHECK(DM_OK == bf_svc_push_sub_add(1u, 0u));
  T_CHECK(DM_OK == bf_svc_push_sub_add_local_only(2u, 0u));

  /* 1. 本机写入：普通 UI 订阅与 local_only 订阅均收到 */
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 6171;
  stSet.eState = BF_BOT_ST_STARTING;
  stSet.i64ActiveTurnID = 1001;
  stSet.i64ActiveConvID = 2001;
  stSet.pcExecDeviceID = "dev_local";
  T_CHECK(DM_OK == push_presence_set(&stSet));
  T_CHECK(2u == stSink.u32TotalSent);

  /* 2. 远端写入（支持 IDLE->THINKING 直接追平）：仅普通 UI 订阅收到，local_only 订阅 0 收到 */
  u32LocalSubBefore = stSink.u32TotalSent;
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 6172;
  stSet.eState = BF_BOT_ST_THINKING;
  stSet.i64ActiveConvID = 2002;
  stSet.pcExecDeviceID = "dev_win";
  T_CHECK(DM_OK == push_presence_set_remote("dev_win", 0u, 10u, &stSet));
  T_CHECK((u32LocalSubBefore + 1u) == stSink.u32TotalSent);
  T_CHECK(1u == stSink.u64LastConn);
  T_CHECK(DM_OK == push_presence_get(6172, &stGot));
  T_CHECK(BF_BOT_ST_THINKING == stGot.eState);
  T_CHECK(0 == strcmp(stGot.acExecDeviceID, "dev_win"));
  T_CHECK(DM_TRUE == stGot.bCanStop);

  /* 3. 乱序旧 remote_seq 被忽略，不回退状态 */
  stSet.eState = BF_BOT_ST_IDLE;
  T_CHECK(DM_OK == push_presence_set_remote("dev_win", 0u, 9u, &stSet));
  T_CHECK(DM_OK == push_presence_get(6172, &stGot));
  T_CHECK(BF_BOT_ST_THINKING == stGot.eState);

  /* 4. push_emit_remote 仅通知普通订阅，绝不触发 local_only 订阅 */
  u32LocalSubBefore = stSink.u32TotalSent;
  T_CHECK(DM_OK == push_emit_remote(5u, "peer.stream", "{\"kind\":\"delta\"}", 16u));
  T_CHECK((u32LocalSubBefore + 1u) == stSink.u32TotalSent);
  T_CHECK(1u == stSink.u64LastConn);

  /* 5. 远端长思考续租：50s 后续租，+50s(总 100s) 仍不过期，+61s 才过期且过期不回传 local_only */
  bf_svc_push_set_mono_ms(350000u);
  T_CHECK(DM_OK == push_presence_heartbeat_remote("dev_win", 6172));
  T_CHECK(0u == push_presence_sweep(350000u));
  bf_svc_push_set_mono_ms(400000u);
  T_CHECK(DM_OK == push_presence_heartbeat(6171, 1001));
  T_CHECK(0u == push_presence_sweep(400000u));
  T_CHECK(DM_OK == push_presence_get(6172, &stGot));
  T_CHECK(BF_BOT_ST_THINKING == stGot.eState);

  /* 6. list_local_active 仅导出本机活跃 Bot 6171，不含远端 Bot 6172 */
  u32ActCnt = push_presence_list_local_active(astAct, 8u);
  T_CHECK(1u == u32ActCnt);
  T_CHECK(6171 == astAct[0].i64BotID);

  /* 7. 本机活跃 Bot 不被无关远端 IDLE 误覆盖 */
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 6171;
  stSet.eState = BF_BOT_ST_IDLE;
  T_CHECK(DM_OK == push_presence_set_remote("dev_win", 0u, 11u, &stSet));
  T_CHECK(DM_OK == push_presence_get(6171, &stGot));
  T_CHECK(BF_BOT_ST_STARTING == stGot.eState);

  /* 8. peer_lost 清零远端 Bot 6172 -> IDLE，不影响本机 Bot 6171，且绝不触发 local_only 订阅 */
  u32LocalSubBefore = stSink.u32TotalSent;
  T_CHECK(1u == push_presence_clear_peer("dev_win"));
  T_CHECK((u32LocalSubBefore + 1u) == stSink.u32TotalSent);
  T_CHECK(1u == stSink.u64LastConn);
  T_CHECK(DM_OK == push_presence_get(6172, &stGot));
  T_CHECK(BF_BOT_ST_IDLE == stGot.eState);
  T_CHECK(DM_OK == push_presence_get(6171, &stGot));
  T_CHECK(BF_BOT_ST_STARTING == stGot.eState);

  bf_svc_push_fini();
  (void)printf("[PASS] TC-BF617-M2 remote presence, local_only anti-loop, lease & peer clear\n");
}

int main(int argc, char **argv)
{
  const char *pcCase = NULL;
  int i = 0;

  dm_set_loop_thread();
  dm_mem_tag_init();

  for (i = 1; i < argc; i++)
  {
    if (0 == strncmp(argv[i], "--case=", 7))
    {
      pcCase = argv[i] + 7;
    }
  }

  if ((NULL == pcCase) || (0 == strcmp(pcCase, "lease_15s_expire_and_heartbeat")) ||
      (0 == strcmp(pcCase, "lease_60s_expire_and_heartbeat")))
  {
    test_lease_60s_expire_and_heartbeat();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "dfx_log_vrp_format_and_ratelimit")))
  {
    test_dfx_log_vrp_format_and_ratelimit();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "replay_2048_gap_and_stale_turn")))
  {
    test_replay_2048_gap_and_stale_turn();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "slow_client_backpressure")))
  {
    test_slow_client_backpressure();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bot_512_slots_and_eviction")))
  {
    test_bot_512_slots_and_eviction();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "reentrant_flush_json_escape_and_stall_disc")))
  {
    test_reentrant_flush_json_escape_and_stall_disc();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf520_11state_presence_and_waiting_user_lease")))
  {
    test_bf520_11state_presence_and_waiting_user_lease();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "w91_bf598_presence_last_completed_monotonic")))
  {
    test_w91_bf598_presence_last_completed_monotonic();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf617_remote_presence_and_anti_loop")))
  {
    test_bf617_remote_presence_and_anti_loop();
  }

  dm_mem_dump();
  T_CHECK(0u == dm_mem_leaked_bytes());
  (void)printf("[ALL PASS] test_svc_push (leaked_bytes=0)\n");
  return 0;
}
