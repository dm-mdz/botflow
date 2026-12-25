/**
 ******************************************************************************
 * @file    test_bf658_dfx_logging.c
 * @brief   BF-658 后端 DFX 运维日志治理单元测试（TC-BF658-01..04）：
 *          - TC-BF658-01: 60s 窗口 50,000 次突发限频防风暴与 suppressed=49997 汇总；
 *          - TC-BF658-02: DEBUG 零参数求值短路与动态切换级别生效；
 *          - TC-BF658-03: authorization=Bearer/Basic/Token、x-api-key、cookie、
 *            session_token、password、sk- 全词表零泄漏脱敏与单行清洗；
 *          - TC-BF658-04: 4 线程 x 10,000 次并发写共享限频桶 TSan 零竞争、
 *            模块归一化映射及 bf_rpc_ipc_auth / bf_rpc_transport 正常断开 0 WARN。
 ******************************************************************************
 */

#define DM_LOG_MOD "common.dfx.test"

#include "api/local_rpc/bf_rpc_priv.h"
#include "bf_test_db_fixture.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm.h>
#include <dm/link.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

typedef void (*t658_dfx_sink_fn)(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                 dm_io void *pvUser);

extern void bf_dfx_log_set_mono_ms(dm_in uint64 u64NowMonoMs);
extern void bf_dfx_log_set_sink(dm_in t658_dfx_sink_fn pfSink, dm_io void *pvUser);
extern void bf__on_dm_link_conn_ev(dm_in dm_link_conn_ev_et eEv, dm_in dm_conn_id_t u64ConnID,
                                   dm_in int iErr, dm_io void *pvUser);
extern void bf__on_ws_close(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16Code, dm_io void *pvUser);

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);          \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ_U64(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    unsigned long long _va = (unsigned long long)(a);                                              \
    unsigned long long _vb = (unsigned long long)(b);                                              \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s (%llu) != %s (%llu)\n", __FILE__, __LINE__, #a, _va, #b,   \
              _vb);                                                                                \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct t658_sink_state
{
  dm_mutex_t stMtx;
  uint32 u32Total;
  uint32 u32ErrorCnt;
  uint32 u32WarnCnt;
  uint32 u32InfoCnt;
  uint32 u32DebugCnt;
  char acLastLine[640];
} t658_sink_state_st;

static void t658__sink_init(dm_out t658_sink_state_st *pstS)
{
  memset(pstS, 0, sizeof(*pstS));
  (void)dm_mutex_init(&pstS->stMtx);
}

static void t658__sink_fini(dm_io t658_sink_state_st *pstS)
{
  dm_mutex_destroy(&pstS->stMtx);
}

static void t658__sink_reset(dm_io t658_sink_state_st *pstS)
{
  dm_mutex_lock(&pstS->stMtx);
  pstS->u32Total = 0u;
  pstS->u32ErrorCnt = 0u;
  pstS->u32WarnCnt = 0u;
  pstS->u32InfoCnt = 0u;
  pstS->u32DebugCnt = 0u;
  pstS->acLastLine[0] = '\0';
  dm_mutex_unlock(&pstS->stMtx);
}

static void t658__sink_cb(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                          dm_io void *pvUser)
{
  t658_sink_state_st *pstS = (t658_sink_state_st *)pvUser;
  if (NULL == pstS)
  {
    return;
  }
  dm_mutex_lock(&pstS->stMtx);
  pstS->u32Total++;
  if (DM_LOG_LEVEL_ERROR == eLevel)
  {
    pstS->u32ErrorCnt++;
  }
  else if (DM_LOG_LEVEL_WARN == eLevel)
  {
    pstS->u32WarnCnt++;
  }
  else if (DM_LOG_LEVEL_INFO == eLevel)
  {
    pstS->u32InfoCnt++;
  }
  else if (DM_LOG_LEVEL_DEBUG == eLevel)
  {
    pstS->u32DebugCnt++;
  }
  if (NULL != pcLine)
  {
    (void)snprintf(pstS->acLastLine, sizeof(pstS->acLastLine), "%s", pcLine);
  }
  dm_mutex_unlock(&pstS->stMtx);
}

/* TC-BF658-01: 60s 窗口突发 50,000 次限频防风暴 */
static int test_tc_bf658_01_rl_storm(void)
{
  t658_sink_state_st stSink;
  bf_dfx_rl_bucket_st stBkt;
  bf_dfx_ctx_st stCtx = {.pcOp = "SYNC_LINK_EOF", .i32Rc = DM_EOF};
  uint32 u32I = 0u;
  size_t uLeakBefore = dm_mem_leaked_bytes();

  t658__sink_init(&stSink);
  memset(&stBkt, 0, sizeof(stBkt));
  dm_log_set_level(DM_LOG_LEVEL_INFO);
  bf_dfx_log_set_sink(t658__sink_cb, &stSink);
  bf_dfx_log_set_mono_ms(100000u);

  for (u32I = 0u; u32I < 50000u; u32I++)
  {
    BF_DFX_WARN_RL(&stBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stCtx, "seq=%u", (unsigned)u32I);
  }
  ASSERT_EQ_U64(stSink.u32Total, 3u);
  ASSERT_EQ_U64(stBkt.u32Suppressed, 49997u);

  /* 推进 +60000ms 进入下一窗口，首条必携带 suppressed=49997 */
  bf_dfx_log_set_mono_ms(160000u);
  BF_DFX_WARN_RL(&stBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stCtx, "seq=50000");
  ASSERT_EQ_U64(stSink.u32Total, 4u);
  ASSERT_TRUE(NULL != strstr(stSink.acLastLine, "suppressed=49997"));
  ASSERT_EQ_U64(stBkt.u32Suppressed, 0u);

  bf_dfx_log_set_sink(NULL, NULL);
  bf_dfx_log_set_mono_ms(0u);
  t658__sink_fini(&stSink);
  ASSERT_EQ_U64(dm_mem_leaked_bytes(), uLeakBefore);
  return 0;
}

/* TC-BF658-02: DEBUG 零参数求值短路 */
static int test_tc_bf658_02_debug_short_circuit(void)
{
  t658_sink_state_st stSink;
  bf_dfx_ctx_st stCtx = {.pcOp = "SYNC_DELTA_APPLY", .i32Rc = DM_OK};
  dm_log_level_et eSaved = dm_log_get_level();
  uint32 u32Eval = 0u;

  t658__sink_init(&stSink);
  bf_dfx_log_set_sink(t658__sink_cb, &stSink);
  dm_log_set_level(DM_LOG_LEVEL_INFO);

  BF_DFX_DEBUG(&stCtx, "x=%u", (unsigned)(++u32Eval));
  BF_LOG_DEBUG("y=%u", (unsigned)(++u32Eval));
  ASSERT_EQ_U64(u32Eval, 0u);
  ASSERT_EQ_U64(stSink.u32Total, 0u);

  dm_log_set_level(DM_LOG_LEVEL_DEBUG);
  BF_DFX_DEBUG(&stCtx, "x=%u", (unsigned)(++u32Eval));
  BF_LOG_DEBUG("y=%u", (unsigned)(++u32Eval));
  ASSERT_EQ_U64(u32Eval, 2u);
  ASSERT_EQ_U64(stSink.u32DebugCnt, 1u);
  ASSERT_TRUE(NULL != strstr(stSink.acLastLine, "/7/SYNC_DELTA_APPLY(l):"));

  dm_log_set_level(eSaved);
  bf_dfx_log_set_sink(NULL, NULL);
  t658__sink_fini(&stSink);
  return 0;
}

/* TC-BF658-03: 全词表防泄密脱敏（含 authorization=Bearer/Basic/Token 与 P2-3）+ 单行清洗 */
static int test_tc_bf658_03_secret_redaction(void)
{
  t658_sink_state_st stSink;
  bf_dfx_ctx_st stCtx = {.pcOp = "AUTH_REDACT_TEST", .i32Rc = DM_OK};

  t658__sink_init(&stSink);
  dm_log_set_level(DM_LOG_LEVEL_INFO);
  bf_dfx_log_set_sink(t658__sink_cb, &stSink);

  /* 用例 1: 精准覆盖白板 §5.2 全部 6 类敏感凭据 + CRLF 单行清洗 */
  BF_DFX_WARN(&stCtx, "authorization=Bearer abc authorization: Basic ZZZ authorization=Token xyz "
                      "x-api-key=sk-12345 session_token=tok99 password=p1\r\nline2");
  ASSERT_EQ_U64(stSink.u32Total, 1u);
  ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "abc"));
  ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "ZZZ"));
  ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "xyz"));
  ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "12345"));
  ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "tok99"));
  ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "p1"));
  ASSERT_TRUE(NULL == strchr(stSink.acLastLine, '\r'));
  ASSERT_TRUE(NULL == strchr(stSink.acLastLine, '\n'));
  ASSERT_TRUE(NULL != strstr(stSink.acLastLine, "line2"));

  /* 用例 2: 覆盖 P2-3 冒号后空格、多空格自定义 scheme、引号值与 sk- 词边界不误伤 task-42 */
  t658__sink_reset(&stSink);
  BF_DFX_WARN(&stCtx, "authorization=  Bearer  multiSec x-api-key: rawHdr99 cookie: sid=ck77 "
                      "token=\"quotedTok\" label=task-42 sk-bare88");
  ASSERT_EQ_U64(stSink.u32Total, 1u);
  ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "multiSec"));
  ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "rawHdr99"));
  ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "ck77"));
  ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "quotedTok"));
  ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "bare88"));
  ASSERT_TRUE(NULL != strstr(stSink.acLastLine, "task-42"));

  bf_dfx_log_set_sink(NULL, NULL);
  t658__sink_fini(&stSink);
  return 0;
}

typedef struct t658_mt_arg
{
  bf_dfx_rl_bucket_st *pstBucket;
  uint32 u32Tid;
} t658_mt_arg_st;

static void t658__mt_worker(dm_io void *pvArg)
{
  t658_mt_arg_st *pstA = (t658_mt_arg_st *)pvArg;
  bf_dfx_ctx_st stCtx = {.pcOp = "SYNC_LINK_EOF", .i32Rc = DM_EOF};
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < 10000u; u32I++)
  {
    bf_dfx_log_emit_rl(DM_LOG_LEVEL_WARN, "svc.sync.tr", __FILE__, __LINE__, pstA->pstBucket,
                       BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stCtx, "tid=%u seq=%u",
                       (unsigned)pstA->u32Tid, (unsigned)u32I);
  }
}

/* TC-BF658-04: 4 线程并发限频 TSan 零竞争 + 模块归一化 + 正常断连 0 WARN */
static int test_tc_bf658_04_mt_tsan_and_disconnect_silence(void)
{
  t658_sink_state_st stSink;
  bf_dfx_rl_bucket_st stSharedBkt;
  dm_thread_t aTh[4];
  t658_mt_arg_st aArgs[4];
  bf_dfx_ctx_st stCtx = {.pcOp = "SYNC_LINK_EOF", .i32Rc = DM_EOF};
  uint32 u32I = 0u;

  t658__sink_init(&stSink);
  memset(&stSharedBkt, 0, sizeof(stSharedBkt));
  dm_log_set_level(DM_LOG_LEVEL_INFO);
  bf_dfx_log_set_sink(t658__sink_cb, &stSink);
  bf_dfx_log_set_mono_ms(200000u);

  for (u32I = 0u; u32I < 4u; u32I++)
  {
    aArgs[u32I].pstBucket = &stSharedBkt;
    aArgs[u32I].u32Tid = u32I;
    ASSERT_EQ_U64(dm_thread_create(&aTh[u32I], t658__mt_worker, &aArgs[u32I]), 0u);
  }
  for (u32I = 0u; u32I < 4u; u32I++)
  {
    ASSERT_EQ_U64(dm_thread_join(&aTh[u32I]), 0u);
  }

  ASSERT_EQ_U64(stSink.u32Total, 5u);
  ASSERT_EQ_U64(stSharedBkt.u32Suppressed, 39995u);
  ASSERT_TRUE(NULL != strstr(stSink.acLastLine, "%%01SYNC/4/SYNC_LINK_EOF(l):"));

  /* 推进 +60000ms 校验汇总 suppressed=39995 */
  bf_dfx_log_set_mono_ms(260000u);
  bf_dfx_log_emit_rl(DM_LOG_LEVEL_WARN, "svc.sync.tr", __FILE__, __LINE__, &stSharedBkt,
                     BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stCtx, "after_mt=1");
  ASSERT_EQ_U64(stSink.u32Total, 6u);
  ASSERT_TRUE(NULL != strstr(stSink.acLastLine, "suppressed=39995"));

  /* 校验模块归一化（SEC / TASK / CLUSTER / WS） */
  t658__sink_reset(&stSink);
  stCtx.pcOp = "SEC_SYNC_APPLY";
  bf_dfx_log_emit(DM_LOG_LEVEL_INFO, "svc.sec.sync", __FILE__, __LINE__, &stCtx, "k=1");
  ASSERT_TRUE(NULL != strstr(stSink.acLastLine, "%%01SEC/6/SEC_SYNC_APPLY(l):"));

  stCtx.pcOp = "WORKER_IDLE_UNSUBMITTED";
  bf_dfx_log_emit(DM_LOG_LEVEL_WARN, "biz.task.wiring", __FILE__, __LINE__, &stCtx, "k=2");
  ASSERT_TRUE(NULL != strstr(stSink.acLastLine, "%%01TASK/4/WORKER_IDLE_UNSUBMITTED(l):"));

  /* 刷屏点静默验证：100 次 DM_EOF / DM_ECONNRESET / DM_EPIPE / DM_TIMEOUT -> 0 WARN */
  t658__sink_reset(&stSink);
  bf_dfx_log_set_mono_ms(300000u);
  for (u32I = 0u; u32I < 50u; u32I++)
  {
    bf__on_dm_link_conn_ev(DM_LINK_EV_CLOSE, (dm_conn_id_t)(1000u + u32I), DM_EOF, NULL);
    bf__on_dm_link_conn_ev(DM_LINK_EV_CLOSE, (dm_conn_id_t)(2000u + u32I), DM_ECONNRESET, NULL);
  }
  bf__on_dm_link_conn_ev(DM_LINK_EV_CLOSE, 3001u, DM_EPIPE, NULL);
  bf__on_dm_link_conn_ev(DM_LINK_EV_CLOSE, 3002u, DM_TIMEOUT, NULL);
  ASSERT_EQ_U64(stSink.u32WarnCnt, 0u);
  ASSERT_EQ_U64(stSink.u32Total, 0u);

  /* 异常 IPC 断连走 60s burst=3 限频 */
  for (u32I = 0u; u32I < 20u; u32I++)
  {
    bf__on_dm_link_conn_ev(DM_LINK_EV_CLOSE, (dm_conn_id_t)(4000u + u32I), DM_IO, NULL);
  }
  ASSERT_EQ_U64(stSink.u32WarnCnt, 3u);
  ASSERT_TRUE(NULL != strstr(stSink.acLastLine, "%%01RPC/4/IPC_CONN_ERR(l):"));

  /* 正常 WS 关闭码 1000/1001/1005 与未认证 1006 -> 0 WARN；已认证异常 1006 -> 60s burst=5 限频 */
  t658__sink_reset(&stSink);
  bf__on_ws_close(5001u, 1000u, NULL);
  bf__on_ws_close(5002u, 1001u, NULL);
  bf__on_ws_close(5003u, 1005u, NULL);
  bf__on_ws_close(5004u, 1006u, NULL);
  ASSERT_EQ_U64(stSink.u32WarnCnt, 0u);
  for (u32I = 0u; u32I < 20u; u32I++)
  {
    dm_conn_id_t u64Cid = (dm_conn_id_t)(6000u + u32I);
    memset(&g_stLocalRpc.astWsConns[0], 0, sizeof(g_stLocalRpc.astWsConns[0]));
    g_stLocalRpc.astWsConns[0].bUsed = DM_TRUE;
    g_stLocalRpc.astWsConns[0].u64ConnID = u64Cid;
    g_stLocalRpc.astWsConns[0].bAuthed = DM_TRUE;
    g_stLocalRpc.astWsConns[0].bServerClosing = DM_FALSE;
    g_stLocalRpc.astWsConns[0].u32Role = DM_ROLE_UI;
    bf__on_ws_close(u64Cid, 1006u, NULL);
  }
  ASSERT_EQ_U64(stSink.u32WarnCnt, 5u);
  ASSERT_TRUE(NULL != strstr(stSink.acLastLine, "%%01RPC/4/WS_CONN_ABNORMAL(l):"));

  bf_dfx_log_set_sink(NULL, NULL);
  bf_dfx_log_set_mono_ms(0u);
  t658__sink_fini(&stSink);
  return 0;
}

/* TC-BF681-01: _RL 突发限频(burst=3u/5u)、suppressed=N 跨窗汇总与独立桶隔离 */
static int test_tc_bf681_01_rl_burst_and_bucket_isolation(void)
{
  t658_sink_state_st stSink;
  bf_dfx_rl_bucket_st stBktOp;
  bf_dfx_rl_bucket_st stBktDeny;
  bf_dfx_rl_bucket_st stBktCat;
  bf_dfx_ctx_st stCtxOp = {.pcOp = "SYNC_FLUSH_OVERSIZED", .i32Rc = DM_OVERFLOW};
  bf_dfx_ctx_st stCtxDeny = {.pcOp = "RPC_BROWSER_CDP_DENY", .i32Rc = DM_PERM};
  bf_dfx_ctx_st stCtxCat = {.pcOp = "CATALOG_PROXY_HIT", .i32Rc = DM_OK, .i64Ms = 12};
  uint32 u32I = 0u;
  size_t uLeakBefore = dm_mem_leaked_bytes();

  t658__sink_init(&stSink);
  memset(&stBktOp, 0, sizeof(stBktOp));
  memset(&stBktDeny, 0, sizeof(stBktDeny));
  memset(&stBktCat, 0, sizeof(stBktCat));
  dm_log_set_level(DM_LOG_LEVEL_INFO);
  bf_dfx_log_set_sink(t658__sink_cb, &stSink);
  bf_dfx_log_set_mono_ms(400000u);

  for (u32I = 0u; u32I < 20u; u32I++)
  {
    BF_DFX_WARN_RL(&stBktOp, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stCtxOp, "i=%u", (unsigned)u32I);
  }
  ASSERT_EQ_U64(stSink.u32WarnCnt, 3u);
  ASSERT_EQ_U64(stBktOp.u32Suppressed, 17u);

  /* 独立安全桶(burst=5u)与目录命中桶(INFO_RL burst=5u)不受业务超时桶耗尽影响 */
  for (u32I = 0u; u32I < 12u; u32I++)
  {
    BF_DFX_WARN_RL(&stBktDeny, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stCtxDeny, "i=%u", (unsigned)u32I);
  }
  for (u32I = 0u; u32I < 9u; u32I++)
  {
    BF_DFX_INFO_RL(&stBktCat, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stCtxCat, "i=%u", (unsigned)u32I);
  }
  ASSERT_EQ_U64(stSink.u32WarnCnt, 8u);
  ASSERT_EQ_U64(stSink.u32InfoCnt, 5u);
  ASSERT_EQ_U64(stBktDeny.u32Suppressed, 7u);
  ASSERT_EQ_U64(stBktCat.u32Suppressed, 4u);

  bf_dfx_log_set_mono_ms(460000u);
  BF_DFX_WARN_RL(&stBktOp, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stCtxOp, "next=1");
  ASSERT_TRUE(NULL != strstr(stSink.acLastLine, "suppressed=17"));
  BF_DFX_WARN_RL(&stBktDeny, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stCtxDeny, "next=1");
  ASSERT_TRUE(NULL != strstr(stSink.acLastLine, "suppressed=7"));
  BF_DFX_INFO_RL(&stBktCat, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stCtxCat, "next=1");
  ASSERT_TRUE(NULL != strstr(stSink.acLastLine, "suppressed=4"));
  ASSERT_EQ_U64(stBktOp.u32Suppressed, 0u);
  ASSERT_EQ_U64(stBktDeny.u32Suppressed, 0u);
  ASSERT_EQ_U64(stBktCat.u32Suppressed, 0u);

  bf_dfx_log_set_sink(NULL, NULL);
  bf_dfx_log_set_mono_ms(0u);
  t658__sink_fini(&stSink);
  ASSERT_EQ_U64(dm_mem_leaked_bytes(), uLeakBefore);
  return 0;
}

/* TC-BF681-02: BF_DFX_LEVEL_ENABLED 在 INFO 级别零开销短路与降级 DEBUG 恢复 */
static int test_tc_bf681_02_level_enabled_short_circuit(void)
{
  t658_sink_state_st stSink;
  bf_dfx_ctx_st stRec = {.pcOp = "RECONCILE_SKIP_FOLLOWER", .i32Rc = DM_OK};
  bf_dfx_ctx_st stCd = {.pcOp = "VENDOR_COOLDOWN_EXPIRED", .i32Rc = DM_OK};
  bf_dfx_ctx_st stSeal = {.pcOp = "ASYNC_SEG_SEAL", .i64TurnID = 77};
  dm_log_level_et eSaved = dm_log_get_level();
  uint32 u32Eval = 0u;
  size_t uLeakBefore = dm_mem_leaked_bytes();

  t658__sink_init(&stSink);
  bf_dfx_log_set_sink(t658__sink_cb, &stSink);

  dm_log_set_level(DM_LOG_LEVEL_INFO);
  ASSERT_TRUE(!BF_DFX_LEVEL_ENABLED(DM_LOG_LEVEL_DEBUG));
  ASSERT_TRUE(BF_DFX_LEVEL_ENABLED(DM_LOG_LEVEL_INFO));
  ASSERT_TRUE(BF_DFX_LEVEL_ENABLED(DM_LOG_LEVEL_WARN));
  BF_DFX_DEBUG(&stRec, "e=%u", (unsigned)(++u32Eval));
  BF_DFX_DEBUG(&stCd, "e=%u", (unsigned)(++u32Eval));
  BF_DFX_DEBUG(&stSeal, "e=%u", (unsigned)(++u32Eval));
  ASSERT_EQ_U64(u32Eval, 0u);
  ASSERT_EQ_U64(stSink.u32Total, 0u);

  dm_log_set_level(DM_LOG_LEVEL_WARN);
  ASSERT_TRUE(!BF_DFX_LEVEL_ENABLED(DM_LOG_LEVEL_INFO));
  ASSERT_TRUE(BF_DFX_LEVEL_ENABLED(DM_LOG_LEVEL_WARN));

  dm_log_set_level(DM_LOG_LEVEL_DEBUG);
  ASSERT_TRUE(BF_DFX_LEVEL_ENABLED(DM_LOG_LEVEL_DEBUG));
  BF_DFX_DEBUG(&stRec, "e=%u", (unsigned)(++u32Eval));
  BF_DFX_DEBUG(&stCd, "e=%u", (unsigned)(++u32Eval));
  BF_DFX_DEBUG(&stSeal, "e=%u", (unsigned)(++u32Eval));
  ASSERT_EQ_U64(u32Eval, 3u);
  ASSERT_EQ_U64(stSink.u32DebugCnt, 3u);
  ASSERT_TRUE(NULL != strstr(stSink.acLastLine, "/7/ASYNC_SEG_SEAL(l):"));

  dm_log_set_level(eSaved);
  bf_dfx_log_set_sink(NULL, NULL);
  t658__sink_fini(&stSink);
  ASSERT_EQ_U64(dm_mem_leaked_bytes(), uLeakBefore);
  return 0;
}

/* TC-BF681-03: Tier-1 ERROR / WARN 非限频边界永不丢日志 */
static int test_tc_bf681_03_tier1_non_suppression(void)
{
  t658_sink_state_st stSink;
  bf_dfx_ctx_st stErr = {.pcOp = "SCHED_TIMER_INIT_FAIL", .i32Rc = DM_IO};
  bf_dfx_ctx_st stWarn = {.pcOp = "ASYNC_ORIGIN_GUARD", .i32Rc = DM_PERM};
  uint32 u32I = 0u;
  size_t uLeakBefore = dm_mem_leaked_bytes();

  t658__sink_init(&stSink);
  dm_log_set_level(DM_LOG_LEVEL_INFO);
  bf_dfx_log_set_sink(t658__sink_cb, &stSink);

  for (u32I = 0u; u32I < 10u; u32I++)
  {
    BF_DFX_ERROR(&stErr, "seq=%u", (unsigned)u32I);
    ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "suppressed="));
    BF_DFX_WARN(&stWarn, "seq=%u", (unsigned)u32I);
    ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "suppressed="));
  }
  ASSERT_EQ_U64(stSink.u32ErrorCnt, 10u);
  ASSERT_EQ_U64(stSink.u32WarnCnt, 10u);
  ASSERT_EQ_U64(stSink.u32Total, 20u);

  bf_dfx_log_set_sink(NULL, NULL);
  t658__sink_fini(&stSink);
  ASSERT_EQ_U64(dm_mem_leaked_bytes(), uLeakBefore);
  return 0;
}

/* TC-BF681-04: _RL / ERROR / DEBUG 全路径零凭据泄漏脱敏 */
static int test_tc_bf681_04_zero_secret_leak_across_tiers(void)
{
  t658_sink_state_st stSink;
  bf_dfx_rl_bucket_st stBktW;
  bf_dfx_rl_bucket_st stBktI;
  bf_dfx_ctx_st stCtx = {.pcOp = "RPC_BROWSER_CDP_DENY", .i32Rc = DM_PERM};
  dm_log_level_et eSaved = dm_log_get_level();
  size_t uLeakBefore = dm_mem_leaked_bytes();

  t658__sink_init(&stSink);
  memset(&stBktW, 0, sizeof(stBktW));
  memset(&stBktI, 0, sizeof(stBktI));
  dm_log_set_level(DM_LOG_LEVEL_DEBUG);
  bf_dfx_log_set_sink(t658__sink_cb, &stSink);
  bf_dfx_log_set_mono_ms(500000u);

  BF_DFX_WARN_RL(&stBktW, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stCtx,
                 "authorization=Bearer s681a x-api-key=sk-681secret\r\n");
  ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "s681a"));
  ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "681secret"));
  ASSERT_TRUE(NULL == strchr(stSink.acLastLine, '\n'));

  stCtx.pcOp = "CATALOG_PROXY_HIT";
  BF_DFX_INFO_RL(&stBktI, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stCtx,
                 "session_token=st681b password=pw681c cookie: sid=ck681d");
  ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "st681b"));
  ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "pw681c"));
  ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "ck681d"));

  stCtx.pcOp = "VENDOR_COOLDOWN_EXPIRED";
  BF_DFX_DEBUG(&stCtx, "authorization: Token tk681e sk-bare681f");
  ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "tk681e"));
  ASSERT_TRUE(NULL == strstr(stSink.acLastLine, "bare681f"));

  dm_log_set_level(eSaved);
  bf_dfx_log_set_sink(NULL, NULL);
  bf_dfx_log_set_mono_ms(0u);
  t658__sink_fini(&stSink);
  ASSERT_EQ_U64(dm_mem_leaked_bytes(), uLeakBefore);
  return 0;
}

typedef struct t658_chain_sink
{
  dm_mutex_t stMtx;
  uint32 u32LimitCnt;
  uint32 u32BlockedCnt;
  uint32 u32WakeFailCnt;
  char acLastLimit[640];
  char acLastBlocked[640];
  char acLastWakeFail[640];
} t658_chain_sink_st;

typedef struct t658_async_wait
{
  int iPending;
  int iRc;
  int64 i64ID;
} t658_async_wait_st;

static void t658__chain_sink_cb(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                dm_io void *pvUser)
{
  t658_chain_sink_st *pstS = (t658_chain_sink_st *)pvUser;
  if ((NULL == pstS) || (NULL == pcLine) || (DM_LOG_LEVEL_WARN != eLevel))
  {
    return;
  }
  dm_mutex_lock(&pstS->stMtx);
  if (NULL != strstr(pcLine, "/4/TASK_CHAIN_LIMIT(l):"))
  {
    pstS->u32LimitCnt++;
    (void)snprintf(pstS->acLastLimit, sizeof(pstS->acLastLimit), "%s", pcLine);
  }
  else if (NULL != strstr(pcLine, "/4/TASK_CHAIN_BLOCKED(l):"))
  {
    pstS->u32BlockedCnt++;
    (void)snprintf(pstS->acLastBlocked, sizeof(pstS->acLastBlocked), "%s", pcLine);
  }
  else if (NULL != strstr(pcLine, "/4/TASK_WAKE_SEND_FAIL(l):"))
  {
    pstS->u32WakeFailCnt++;
    (void)snprintf(pstS->acLastWakeFail, sizeof(pstS->acLastWakeFail), "%s", pcLine);
  }
  dm_mutex_unlock(&pstS->stMtx);
}

static void t658__wait_pending(dm_in const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void t658__on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                                 dm_io void *pvUser)
{
  t658_async_wait_st *pstW = (t658_async_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->i64ID = (NULL != pstOut) ? pstOut->i64BotID : 0;
  pstW->iPending = 0;
}

static void t658__on_conv_ensured(dm_in int iRc, dm_in int64 i64ConvID, dm_in const char *pcUID,
                                  dm_io void *pvUser)
{
  t658_async_wait_st *pstW = (t658_async_wait_st *)pvUser;
  (void)pcUID;
  pstW->iRc = iRc;
  pstW->i64ID = i64ConvID;
  pstW->iPending = 0;
}

static void t658__on_task_created(dm_in int iRc, dm_in const bf_task_create_res_st *pstRes,
                                  dm_io void *pvUser)
{
  t658_async_wait_st *pstW = (t658_async_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->i64ID = (NULL != pstRes) ? pstRes->i64ID : 0;
  pstW->iPending = 0;
}

static int t658__db_fence_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  (void)pstDb;
  (void)pvUser;
  return DM_OK;
}

static void t658__db_fence_done(dm_in int iRc, dm_io void *pvUser)
{
  t658_async_wait_st *pstW = (t658_async_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

static int t658__db_fence_rounds(dm_in uint32 u32Rounds)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Rounds; u32I++)
  {
    t658_async_wait_st stF = {1, DM_OK, 0};
    ASSERT_EQ_U64((uint64)dm_db_submit(t658__db_fence_job, t658__db_fence_done, &stF),
                  (uint64)DM_OK);
    t658__wait_pending(&stF.iPending);
    ASSERT_EQ_U64((uint64)stF.iRc, (uint64)DM_OK);
  }
  return 0;
}

/* TC-BF658-05: 真实任务链突发 >20 次超限，3 处 WARN 各自 60s 限频 <=3 且跨窗汇总 suppressed */
static int test_tc_bf658_05_task_chain_warn_rl(void)
{
  bf_test_db_fixture_st stFix;
  bf_biz_workspace_hooks_st stWsH;
  bf_biz_chat_hooks_st stChatH;
  bf_chat_bot_create_in_st stBIn;
  t658_async_wait_st stW;
  t658_chain_sink_st stSink;
  char acSavedDir[BF_TEST_DB_PATH_CAP];
  char acTitle[48];
  int64 i64Proj = 9658;
  int64 i64BotID = 0;
  uint32 u32I = 0u;
  uint32 u32D = 0u;
  uint32 u32C = 0u;

  ASSERT_EQ_U64((uint64)bf_test_db_fixture_open_ex(&stFix, "bf658_rl", "bf658_rl.db", DM_TRUE),
                (uint64)DM_OK);
  (void)snprintf(acSavedDir, sizeof(acSavedDir), "%s", stFix.acDir);
  ASSERT_EQ_U64((uint64)bf_svc_push_init(NULL), (uint64)DM_OK);
  ASSERT_EQ_U64((uint64)bf_svc_sched_init(DM_TRUE, 1u), (uint64)DM_OK);
  ASSERT_EQ_U64((uint64)bf_svc_sync_init(NULL), (uint64)DM_OK);
  ASSERT_EQ_U64((uint64)bf_svc_sec_init(NULL), (uint64)DM_OK);
  memset(&stWsH, 0, sizeof(stWsH));
  stWsH.pcLocalDeviceID = "dev_bf658";
  stWsH.pcLocalOs = "darwin";
  stWsH.pcBackupDir = stFix.acDir;
  ASSERT_EQ_U64((uint64)bf_biz_workspace_init(&stWsH), (uint64)DM_OK);
  memset(&stChatH, 0, sizeof(stChatH));
  stChatH.pcLocalDeviceID = "dev_bf658";
  ASSERT_EQ_U64((uint64)bf_biz_chat_init(&stChatH), (uint64)DM_OK);
  ASSERT_EQ_U64((uint64)bf_biz_task_init_with_defaults(NULL, NULL), (uint64)DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = i64Proj;
  stBIn.pcName = "RlBurstBot";
  stBIn.pcExecDeviceID = "dev_bf658";
  stBIn.pcVendor = "claude";
  stBIn.pcModel = "sonnet";
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_U64((uint64)bf_chat_bot_create(&stBIn, t658__on_bot_created, &stW), (uint64)DM_OK);
  t658__wait_pending(&stW.iPending);
  ASSERT_EQ_U64((uint64)stW.iRc, (uint64)DM_OK);
  i64BotID = stW.i64ID;
  ASSERT_TRUE(i64BotID > 0);

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_U64(
      (uint64)bf_chat_conv_ensure_dm_human(i64Proj, i64BotID, t658__on_conv_ensured, &stW),
      (uint64)DM_OK);
  t658__wait_pending(&stW.iPending);
  ASSERT_EQ_U64((uint64)stW.iRc, (uint64)DM_OK);

  /* 预热 60s 突发窗口至 BF_CHAT_TASK_BURST_MAX(24)，确保后续 25 次派单全部触发真实限流链路 */
  bf_chat__collab_on_human_activity(i64Proj);
  for (u32I = 0u; u32I < 24u; u32I++)
  {
    if ((u32I > 0u) && (0u == (u32I % 8u)))
    {
      bf_chat_reset_proj_pingpong(i64Proj, DM_TRUE);
    }
    ASSERT_EQ_U64((uint64)bf_chat__collab_step_task_chain(i64Proj, 0, &u32D, &u32C), (uint64)DM_OK);
  }

  memset(&stSink, 0, sizeof(stSink));
  (void)dm_mutex_init(&stSink.stMtx);
  dm_log_set_level(DM_LOG_LEVEL_INFO);
  bf_dfx_log_set_sink(t658__chain_sink_cb, &stSink);
  bf_dfx_log_set_mono_ms(700000u);

  for (u32I = 0u; u32I < 25u; u32I++)
  {
    bf_task_create_req_st stReq;
    (void)snprintf(acTitle, sizeof(acTitle), "RL-Burst-%02u", (unsigned)(u32I + 1u));
    memset(&stReq, 0, sizeof(stReq));
    stReq.i64ProjID = i64Proj;
    stReq.i64AssigneeBotID = i64BotID;
    stReq.pcStage = "S4";
    stReq.pcTitle = acTitle;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_U64((uint64)bf_task_create(&stReq, t658__on_task_created, &stW), (uint64)DM_OK);
    t658__wait_pending(&stW.iPending);
    ASSERT_EQ_U64((uint64)stW.iRc, (uint64)DM_OK);
  }
  ASSERT_EQ_U64((uint64)t658__db_fence_rounds(3u), 0u);

  ASSERT_EQ_U64(stSink.u32LimitCnt, 3u);
  ASSERT_EQ_U64(stSink.u32BlockedCnt, 3u);
  ASSERT_EQ_U64(stSink.u32WakeFailCnt, 3u);

  /* 推进 +60000ms 进入下一窗口，再触发 1 次校验 3 处各自准确携带 suppressed=22 */
  bf_dfx_log_set_mono_ms(760000u);
  {
    bf_task_create_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.i64ProjID = i64Proj;
    stReq.i64AssigneeBotID = i64BotID;
    stReq.pcStage = "S4";
    stReq.pcTitle = "RL-Burst-NextWin";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_U64((uint64)bf_task_create(&stReq, t658__on_task_created, &stW), (uint64)DM_OK);
    t658__wait_pending(&stW.iPending);
    ASSERT_EQ_U64((uint64)stW.iRc, (uint64)DM_OK);
  }
  ASSERT_EQ_U64((uint64)t658__db_fence_rounds(3u), 0u);

  ASSERT_EQ_U64(stSink.u32LimitCnt, 4u);
  ASSERT_EQ_U64(stSink.u32BlockedCnt, 4u);
  ASSERT_EQ_U64(stSink.u32WakeFailCnt, 4u);
  ASSERT_TRUE(NULL != strstr(stSink.acLastLimit, "suppressed=22"));
  ASSERT_TRUE(NULL != strstr(stSink.acLastBlocked, "suppressed=22"));
  ASSERT_TRUE(NULL != strstr(stSink.acLastWakeFail, "suppressed=22"));

  bf_dfx_log_set_sink(NULL, NULL);
  bf_dfx_log_set_mono_ms(0u);
  dm_mutex_destroy(&stSink.stMtx);

  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  bf_test_db_fixture_close(&stFix);
  for (u32I = 0u; u32I < 8u; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
  ASSERT_EQ_U64((uint64)bf_test_db_fixture_path_exists(acSavedDir), (uint64)DM_FALSE);
  return 0;
}

int main(void)
{
  dm_set_loop_thread();
  dm_mem_tag_init();
  (void)dm_log_init(NULL, "test_bf658", DM_LOG_LEVEL_INFO, 0, 0);
  dm_log_set_console(0);
  if (0 != test_tc_bf658_01_rl_storm())
  {
    return 1;
  }
  if (0 != test_tc_bf658_02_debug_short_circuit())
  {
    return 1;
  }
  if (0 != test_tc_bf658_03_secret_redaction())
  {
    return 1;
  }
  if (0 != test_tc_bf658_04_mt_tsan_and_disconnect_silence())
  {
    return 1;
  }
  if (0 != test_tc_bf681_01_rl_burst_and_bucket_isolation())
  {
    return 1;
  }
  if (0 != test_tc_bf681_02_level_enabled_short_circuit())
  {
    return 1;
  }
  if (0 != test_tc_bf681_03_tier1_non_suppression())
  {
    return 1;
  }
  if (0 != test_tc_bf681_04_zero_secret_leak_across_tiers())
  {
    return 1;
  }
  if (0 != test_tc_bf658_05_task_chain_warn_rl())
  {
    return 1;
  }
  (void)dm_loop_close(dm_default_loop());
  ASSERT_EQ_U64(dm_mem_leaked_bytes(), 0u);
  dm_log_close();
  printf("test_bf658_dfx_logging: ALL PASS (9/9, leaked=0)\n");
  return 0;
}
