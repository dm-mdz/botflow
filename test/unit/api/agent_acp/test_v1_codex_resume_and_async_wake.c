/**
 ******************************************************************************
 * @file    test_v1_codex_resume_and_async_wake.c
 * @brief   Track V1 P0/P1 实机缺陷专项 L1 回归测试：
 *          - TC-V1-01 (DEFECT-V1-CODEX-RESUME-HANG):
 *            1) thread/resume 必带 "excludeTurns":true，跳过全历史内联回灌；
 *            2) Codex turn/start 回执清除 u64PromptReqID 后，mux 按 u32ActiveTurns>0
 *               精确路由 turn/started、item/agentMessage/delta、turn/completed；
 *            3) thread/resume 握手期回放路由到 HANDSHAKING 槽并丢弃，绝不误击旧空闲槽；
 *            4) error(willRetry=true) 发出 warn/CODEX_RETRY 通知而不杀死活跃轮；
 *            5) item/completed(agentMessage) 无 delta 时兜底补发文本，绝不reply_msg_id=0；
 *            6) 超限 RX 行按行丢弃直至 '\n'，后续合法 JSON 帧零撕裂恢复。
 *          - TC-V1-02 (DEFECT-V1-ASYNC-WAKE-SWALLOW):
 *            1) 新槽 HANDSHAKING session/load 历史回放绝不触发旧空闲槽 async_wake；
 *            2) Bot 已有活跃轮次时 bf_acp__async_on_unsolicited_ev 与 bf_chat_async_turn_open
 *               双重拦截（DM_FALSE / DM_BUSY）；
 *            3) 切厂商（agy -> codex）后：旧槽 async_wake 遭围栏拦截；
 *               人类新消息绝不 Steer 进 async_wake 或写入其 fed_msg_ids_json，
 *               而是抢占清理旧 async_wake 并独立派发新 human 轮次；
 *            4) bf_chat__db_append_fed_msg_ids 严拒 async_wake 与终态/取消中轮次（DM_BUSY）。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/chat/bf_biz_chat_stream_msg.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"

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

static void wait_zero(const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void run_loop_ms(uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(5u);
  }
}

static int make_tmp_dir(const char *pcTag, char *pcOut, size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8Rand[4];

  memset(acTmp, 0, sizeof(acTmp));
  if (0 != dm_os_tmpdir(acTmp, &uLen))
  {
    return -1;
  }
  memset(au8Rand, 0, sizeof(au8Rand));
  if (DM_OK != dm_crypto_random(au8Rand, sizeof(au8Rand)))
  {
    return -1;
  }
  (void)snprintf(pcOut, uCap, "%s/bf_v1_%s_%u_%02x%02x%02x%02x", acTmp, pcTag,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  return (DM_OK == dm_fs_mkdir_p(pcOut, 0700)) ? 0 : -1;
}

typedef struct v1_update_probe
{
  uint32 u32TextCnt;
  uint32 u32TextSlotID;
  char acLastText[256];
  uint32 u32DoneCnt;
  uint32 u32DoneSlotID;
  uint32 u32RetryNoticeCnt;
  char acRetryCode[32];
  char acRetryLevel[16];
} v1_update_probe_st;

static void on_v1_acp_update(dm_in const bf_acp_update_ev_st *pstEv, dm_io void *pvUser)
{
  v1_update_probe_st *pstP = (v1_update_probe_st *)pvUser;
  if ((NULL == pstEv) || (NULL == pstP))
  {
    return;
  }
  if (BF_ACP_U_TEXT_CHUNK == pstEv->eKind)
  {
    pstP->u32TextCnt++;
    pstP->u32TextSlotID = pstEv->u32SlotID;
    bf_str_copy(pstP->acLastText, sizeof(pstP->acLastText), pstEv->acText);
  }
  else if (BF_ACP_U_TURN_DONE == pstEv->eKind)
  {
    pstP->u32DoneCnt++;
    pstP->u32DoneSlotID = pstEv->u32SlotID;
  }
  else if ((BF_ACP_U_NOTICE == pstEv->eKind) && (0 == strcmp(pstEv->acCode, "CODEX_RETRY")))
  {
    pstP->u32RetryNoticeCnt++;
    bf_str_copy(pstP->acRetryCode, sizeof(pstP->acRetryCode), pstEv->acCode);
    bf_str_copy(pstP->acRetryLevel, sizeof(pstP->acRetryLevel), pstEv->acLevel);
  }
}

/* ========================================================================== */
/* TC-V1-01: DEFECT-V1-CODEX-RESUME-HANG 协议、多路复用与行缓冲恢复验证        */
/* ========================================================================== */

static int test_v1_01_codex_resume_and_mux(void)
{
  bf_api_acp_hooks_st stAcpH;
  v1_update_probe_st stProbe;
  bf_acp_proc_st *pstProc = NULL;
  bf_acp_slot_st *pstIdle = NULL;
  bf_acp_slot_st *pstAct = NULL;
  bf_acp_trace_item_st astTrace[BF_ACP_TRACE_RING_MAX];
  uint32 u32TraceCnt = 0u;
  bool_t bFoundExcludeTurns = DM_FALSE;
  uint32 u32I = 0u;

  memset(&stProbe, 0, sizeof(stProbe));
  memset(&stAcpH, 0, sizeof(stAcpH));
  stAcpH.pfOnUpdate = on_v1_acp_update;
  stAcpH.pvUser = &stProbe;

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_api_acp_init(&stAcpH), DM_OK);
  dm_set_init_phase(DM_FALSE);

  pstProc = &g_stAcpMgr.astProcs[0];
  memset(pstProc, 0, sizeof(*pstProc));
  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = 1u;
  pstProc->u32Gen = 1u;
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->hProc = BF_PROC_H_MAKE(77u, 1u);
  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "codex");

  pstIdle = &g_stAcpMgr.astSlots[0];
  memset(pstIdle, 0, sizeof(*pstIdle));
  pstIdle->bUsed = DM_TRUE;
  pstIdle->u32SlotID = 1u;
  pstIdle->u32Gen = 1u;
  pstIdle->u32ProcID = 1u;
  pstIdle->u32ProcGen = 1u;
  pstIdle->eState = BF_ACP_ST_READY;
  pstIdle->i64BotID = 16;
  pstIdle->i64ConvID = 11;
  bf_str_copy(pstIdle->acVendor, sizeof(pstIdle->acVendor), "codex");
  bf_str_copy(pstIdle->acNativeSessID, sizeof(pstIdle->acNativeSessID), "thread_codex_v1");

  pstAct = &g_stAcpMgr.astSlots[1];
  memset(pstAct, 0, sizeof(*pstAct));
  pstAct->bUsed = DM_TRUE;
  pstAct->u32SlotID = 2u;
  pstAct->u32Gen = 2u;
  pstAct->u32ProcID = 1u;
  pstAct->u32ProcGen = 1u;
  pstAct->eState = BF_ACP_ST_HANDSHAKING;
  pstAct->i64BotID = 16;
  pstAct->i64ConvID = 11;
  bf_str_copy(pstAct->acVendor, sizeof(pstAct->acVendor), "codex");
  bf_str_copy(pstAct->acCwd, sizeof(pstAct->acCwd), "/tmp/work");
  bf_str_copy(pstAct->acWantedResumeSessID, sizeof(pstAct->acWantedResumeSessID),
              "thread_codex_v1");

  /* 1a. thread/resume 必须携带 "excludeTurns":true */
  (void)bf_acp__codex_send_thread_resume(pstAct, "thread_codex_v1");
  ASSERT_EQ(bf_acp_trace_list(0, astTrace, BF_ACP_TRACE_RING_MAX, &u32TraceCnt), DM_OK);
  for (u32I = 0u; u32I < u32TraceCnt; u32I++)
  {
    if ((0 == strcmp(astTrace[u32I].acDir, "tx")) &&
        (NULL != strstr(astTrace[u32I].acFrame, "\"method\":\"thread/resume\"")) &&
        (NULL != strstr(astTrace[u32I].acFrame, "\"excludeTurns\":true")))
    {
      bFoundExcludeTurns = DM_TRUE;
      break;
    }
  }
  ASSERT_EQ(bFoundExcludeTurns, DM_TRUE);

  /* 1b. 握手期通知必须路由到 HANDSHAKING 槽位 2 并被静默丢弃，绝不落到旧空闲槽位 1 */
  {
    const char *pcReplay = "{\"jsonrpc\":\"2.0\",\"method\":\"item/agentMessage/delta\","
                           "\"params\":{\"threadId\":\"thread_codex_v1\",\"delta\":\"STALE\"}}";
    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcReplay, strlen(pcReplay)), DM_OK);
    ASSERT_EQ(stProbe.u32TextCnt, 0u);
  }

  /* 1c. 模拟 turn/start 回执清除了 u64PromptReqID 但 u32ActiveTurns==1 场景 */
  pstAct->eState = BF_ACP_ST_READY;
  pstAct->acWantedResumeSessID[0] = '\0';
  bf_str_copy(pstAct->acNativeSessID, sizeof(pstAct->acNativeSessID), "thread_codex_v1");
  pstAct->u32ActiveTurns = 1u;
  pstAct->u64PromptReqID = 0u;
  pstAct->u32PromptRouteCount = 0u;
  pstProc->u32ActiveTurns = 1u;
  {
    const char *pcStart = "{\"jsonrpc\":\"2.0\",\"method\":\"turn/started\","
                          "\"params\":{\"threadId\":\"thread_codex_v1\","
                          "\"turn\":{\"id\":\"cturn_2\"}}}";
    const char *pcRetry = "{\"jsonrpc\":\"2.0\",\"method\":\"error\","
                          "\"params\":{\"threadId\":\"thread_codex_v1\",\"willRetry\":true,"
                          "\"error\":{\"message\":\"Reconnecting... 1/5\"}}}";
    const char *pcDelta = "{\"jsonrpc\":\"2.0\",\"method\":\"item/agentMessage/delta\","
                          "\"params\":{\"threadId\":\"thread_codex_v1\","
                          "\"delta\":\"ok_codex_turn2\"}}";
    const char *pcDone = "{\"jsonrpc\":\"2.0\",\"method\":\"turn/completed\","
                         "\"params\":{\"threadId\":\"thread_codex_v1\","
                         "\"turn\":{\"id\":\"cturn_2\",\"status\":\"completed\"}}}";

    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcStart, strlen(pcStart)), DM_OK);
    ASSERT_STR_EQ(pstAct->acActiveCodexTurnID, "cturn_2");
    ASSERT_STR_EQ(pstIdle->acActiveCodexTurnID, "");

    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcRetry, strlen(pcRetry)), DM_OK);
    ASSERT_EQ(stProbe.u32RetryNoticeCnt, 1u);
    ASSERT_STR_EQ(stProbe.acRetryLevel, "warn");
    ASSERT_STR_EQ(stProbe.acRetryCode, "CODEX_RETRY");
    ASSERT_EQ(pstAct->u32ActiveTurns, 1u);

    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcDelta, strlen(pcDelta)), DM_OK);
    ASSERT_EQ(stProbe.u32TextCnt, 1u);
    ASSERT_EQ(stProbe.u32TextSlotID, 2u);
    ASSERT_STR_EQ(stProbe.acLastText, "ok_codex_turn2");

    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcDone, strlen(pcDone)), DM_OK);
    ASSERT_EQ(stProbe.u32DoneCnt, 1u);
    ASSERT_EQ(stProbe.u32DoneSlotID, 2u);
    ASSERT_EQ(pstAct->u32ActiveTurns, 0u);
  }

  /* 1d. 无 delta 时 item/completed(agentMessage) 兜底补发最终文本 */
  pstAct->u32ActiveTurns = 1u;
  pstProc->u32ActiveTurns = 1u;
  {
    const char *pcComp = "{\"jsonrpc\":\"2.0\",\"method\":\"item/completed\","
                         "\"params\":{\"threadId\":\"thread_codex_v1\","
                         "\"item\":{\"type\":\"agentMessage\",\"id\":\"m1\","
                         "\"text\":\"fallback_codex_ok\"}}}";
    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcComp, strlen(pcComp)), DM_OK);
    ASSERT_EQ(stProbe.u32TextCnt, 2u);
    ASSERT_EQ(stProbe.u32TextSlotID, 2u);
    ASSERT_STR_EQ(stProbe.acLastText, "fallback_codex_ok");
  }

  /* 1e. 超限 RX 行丢弃至 '\n' 且后续 JSON 帧无损保留 */
  {
    const char *pcChunk1 = "0123456789abcdef";
    const char *pcChunk2 = "overflow_tail\n{\"jsonrpc\":\"2.0\"}\n";
    const uint8 *pu8P = (const uint8 *)pcChunk1;
    uint32 u32L = (uint32)strlen(pcChunk1);

    pstProc->uRxLen = BF_ACP_RX_LINE_MAX - 4u;
    pstProc->bRxDiscardUntilNl = DM_FALSE;
    ASSERT_EQ(bf_acp__proc_rx_prepare_chunk(pstProc, &pu8P, &u32L), DM_FALSE);
    ASSERT_EQ(pstProc->uRxLen, 0u);
    ASSERT_EQ(pstProc->bRxDiscardUntilNl, DM_TRUE);

    pu8P = (const uint8 *)pcChunk2;
    u32L = (uint32)strlen(pcChunk2);
    ASSERT_EQ(bf_acp__proc_rx_prepare_chunk(pstProc, &pu8P, &u32L), DM_TRUE);
    ASSERT_EQ(pstProc->bRxDiscardUntilNl, DM_FALSE);
    ASSERT_STR_EQ((const char *)pu8P, "{\"jsonrpc\":\"2.0\"}\n");
    ASSERT_EQ(u32L, (uint32)strlen("{\"jsonrpc\":\"2.0\"}\n"));
  }

  pstProc->hProc = BF_PROC_H_INVALID;
  bf_api_acp_fini();
  bf_svc_sched_fini();
  printf("  [PASS] TC-V1-01: Codex excludeTurns resume, active mux routing, retry notice & RX "
         "overflow recovery\n");
  return 0;
}

/* ========================================================================== */
/* TC-V1-02: DEFECT-V1-ASYNC-WAKE-SWALLOW 切厂商围栏与禁吞人类消息闭环         */
/* ========================================================================== */

typedef struct v1_bot_wait
{
  int iPending;
  int iRc;
  bf_chat_bot_create_out_st stOut;
} v1_bot_wait_st;

static void on_v1_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                              dm_io void *pvUser)
{
  v1_bot_wait_st *pstW = (v1_bot_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

typedef struct v1_bot_upd_wait
{
  int iPending;
  int iRc;
  bf_chat_bot_st stBot;
} v1_bot_upd_wait_st;

static void on_v1_bot_updated(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot, dm_io void *pvUser)
{
  v1_bot_upd_wait_st *pstW = (v1_bot_upd_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstBot)
  {
    pstW->stBot = *pstBot;
  }
  pstW->iPending = 0;
}

typedef struct v1_send_wait
{
  int iPending;
  int iRc;
  bf_chat_msg_send_out_st stOut;
} v1_send_wait_st;

static void on_v1_msg_sent(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut,
                           dm_io void *pvUser)
{
  v1_send_wait_st *pstW = (v1_send_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

typedef struct v1_async_open_wait
{
  int iPending;
  int iRc;
} v1_async_open_wait_st;

static void on_v1_async_open_done(dm_in int iRc, dm_in const bf_chat_async_turn_open_out_st *pstOut,
                                  dm_io void *pvUser)
{
  v1_async_open_wait_st *pstW = (v1_async_open_wait_st *)pvUser;
  (void)pstOut;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

typedef struct v1_sql_q
{
  const char *pcSql;
  int64 i64Val;
  char acText[256];
  int iPending;
  int iRc;
} v1_sql_q_st;

static int v1_sql_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  v1_sql_q_st *pstQ = (v1_sql_q_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstQ->pcSql, &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    pstQ->i64Val = dm_db_col_int64(pstS, 0);
    bf_str_copy(pstQ->acText, sizeof(pstQ->acText), dm_db_col_text(pstS, 0));
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static void on_v1_sql_done(dm_in int iRc, dm_io void *pvUser)
{
  v1_sql_q_st *pstQ = (v1_sql_q_st *)pvUser;
  pstQ->iRc = iRc;
  pstQ->iPending = 0;
}

static int run_sql_scalar(const char *pcSql, int64 *pi64Out, char *pcTextOut, size_t uCap)
{
  v1_sql_q_st stQ;
  memset(&stQ, 0, sizeof(stQ));
  stQ.pcSql = pcSql;
  stQ.iPending = 1;
  if (DM_OK != dm_db_submit(v1_sql_job, on_v1_sql_done, &stQ))
  {
    return -1;
  }
  wait_zero(&stQ.iPending);
  if (DM_OK != stQ.iRc)
  {
    return -1;
  }
  if (NULL != pi64Out)
  {
    *pi64Out = stQ.i64Val;
  }
  if ((NULL != pcTextOut) && (uCap > 0u))
  {
    bf_str_copy(pcTextOut, uCap, stQ.acText);
  }
  return 0;
}

typedef struct v1_append_fed_job
{
  int64 i64TurnID;
  int64 i64MsgID;
  int iPending;
  int iRc;
} v1_append_fed_job_st;

static int v1_append_fed_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  v1_append_fed_job_st *pstJ = (v1_append_fed_job_st *)pvUser;
  return bf_chat__db_append_fed_msg_ids(pstDb, pstJ->i64TurnID, &pstJ->i64MsgID, 1u);
}

static void on_v1_append_fed_done(dm_in int iRc, dm_io void *pvUser)
{
  v1_append_fed_job_st *pstJ = (v1_append_fed_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static uint32 g_u32DispatchedHumanCnt = 0u;
static int64 g_i64DispatchedHumanTurnID = 0;
static int64 g_i64DispatchedHumanMsgID = 0;

static void on_v1_chat_dispatch(dm_in const bf_chat_dispatch_out_st *pstDisp, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL != pstDisp)
  {
    g_u32DispatchedHumanCnt++;
    g_i64DispatchedHumanTurnID = pstDisp->i64TurnID;
    g_i64DispatchedHumanMsgID = pstDisp->i64FirstMsgID;
  }
}

static int test_v1_02_async_wake_vendor_switch_and_no_swallow(void)
{
  char acDir[256];
  char acDb[320];
  bf_biz_chat_hooks_st stChatH;
  bf_api_acp_hooks_st stAcpH;
  bf_chat_bot_create_in_st stBIn;
  v1_bot_wait_st stBW;
  bf_acp_proc_st *pstProc = NULL;
  bf_acp_slot_st *pstOldSlot = NULL;
  bf_acp_slot_st *pstNewSlot = NULL;
  bf_acp_update_ev_st stEv;
  int64 i64Cnt = 0;
  int64 i64AsyncTurnID = 0;
  char acFedJson[128];

  g_u32DispatchedHumanCnt = 0u;
  g_i64DispatchedHumanTurnID = 0;
  g_i64DispatchedHumanMsgID = 0;

  ASSERT_EQ(make_tmp_dir("async", acDir, sizeof(acDir)), 0);
  (void)snprintf(acDb, sizeof(acDb), "%s/async.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stChatH, 0, sizeof(stChatH));
  stChatH.pcLocalDeviceID = "dev_local";
  stChatH.pfOnDispatch = on_v1_chat_dispatch;
  stChatH.pfCanSteer = bf_acp_can_steer_bot;
  stChatH.pfOnSteer = bf_acp_on_chat_steer;
  stChatH.pfOnInterruptAndSend = bf_acp_arm_preempt_for_human;
  ASSERT_EQ(bf_biz_chat_init(&stChatH), DM_OK);
  memset(&stAcpH, 0, sizeof(stAcpH));
  stAcpH.bDispatchToBiz = DM_TRUE;
  ASSERT_EQ(bf_api_acp_init(&stAcpH), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 700;
  stBIn.pcName = "SwitchBot";
  stBIn.pcVendor = "agy";
  stBIn.pcExecDeviceID = "dev_local";
  memset(&stBW, 0, sizeof(stBW));
  stBW.iPending = 1;
  ASSERT_EQ(bf_chat_bot_create(&stBIn, on_v1_bot_created, &stBW), DM_OK);
  wait_zero(&stBW.iPending);
  ASSERT_EQ(stBW.iRc, DM_OK);

  pstProc = &g_stAcpMgr.astProcs[0];
  memset(pstProc, 0, sizeof(*pstProc));
  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = 1u;
  pstProc->u32Gen = 1u;
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->hProc = BF_PROC_H_INVALID;
  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "agy");

  /* 模拟 turn=194/195 场景：旧槽 1(READY,idle) 与新槽 2(HANDSHAKING,session/load) 共享同 sessionId
   */
  pstOldSlot = &g_stAcpMgr.astSlots[0];
  memset(pstOldSlot, 0, sizeof(*pstOldSlot));
  pstOldSlot->bUsed = DM_TRUE;
  pstOldSlot->u32SlotID = 1u;
  pstOldSlot->u32Gen = 1u;
  pstOldSlot->u32ProcID = 1u;
  pstOldSlot->u32ProcGen = 1u;
  pstOldSlot->eState = BF_ACP_ST_READY;
  pstOldSlot->stCaps.bCapSteer = DM_TRUE;
  pstOldSlot->i64ProjID = 700;
  pstOldSlot->i64BotID = stBW.stOut.i64BotID;
  pstOldSlot->i64ConvID = stBW.stOut.i64DmConvID;
  bf_str_copy(pstOldSlot->acVendor, sizeof(pstOldSlot->acVendor), "agy");
  bf_str_copy(pstOldSlot->acDeviceID, sizeof(pstOldSlot->acDeviceID), "dev_local");
  bf_str_copy(pstOldSlot->acNativeSessID, sizeof(pstOldSlot->acNativeSessID), "sess_agy_194");

  pstNewSlot = &g_stAcpMgr.astSlots[1];
  memset(pstNewSlot, 0, sizeof(*pstNewSlot));
  pstNewSlot->bUsed = DM_TRUE;
  pstNewSlot->u32SlotID = 2u;
  pstNewSlot->u32Gen = 2u;
  pstNewSlot->u32ProcID = 1u;
  pstNewSlot->u32ProcGen = 1u;
  pstNewSlot->eState = BF_ACP_ST_HANDSHAKING;
  pstNewSlot->i64ProjID = 700;
  pstNewSlot->i64BotID = stBW.stOut.i64BotID;
  pstNewSlot->i64ConvID = stBW.stOut.i64DmConvID;
  bf_str_copy(pstNewSlot->acVendor, sizeof(pstNewSlot->acVendor), "agy");
  bf_str_copy(pstNewSlot->acDeviceID, sizeof(pstNewSlot->acDeviceID), "dev_local");
  bf_str_copy(pstNewSlot->acWantedResumeSessID, sizeof(pstNewSlot->acWantedResumeSessID),
              "sess_agy_194");

  /* 2a. session/load 历史回放必须路由到 HANDSHAKING 槽 2 丢弃，绝不触发旧槽 1 async_wake */
  {
    const char *pcReplay =
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":"
        "{\"sessionId\":\"sess_agy_194\",\"update\":{\"sessionUpdate\":\"agent_message_chunk\","
        "\"content\":{\"type\":\"text\",\"text\":\"REPLAY_SHOULD_DROP\"}}}}";
    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcReplay, strlen(pcReplay)), DM_OK);
    ASSERT_EQ(pstOldSlot->bAsyncStreamActive, DM_FALSE);
    run_loop_ms(40u);
    ASSERT_EQ(run_sql_scalar("SELECT COUNT(*) FROM chat_turn WHERE trigger_by='async_wake';",
                             &i64Cnt, NULL, 0u),
              0);
    ASSERT_EQ(i64Cnt, 0);
  }

  /* 2b. 即使直接对旧槽 1 喂未归属事件，因槽 2 正在 HANDSHAKING/活跃，也必被拦截 */
  memset(&stEv, 0, sizeof(stEv));
  stEv.eKind = BF_ACP_U_TEXT_CHUNK;
  bf_str_copy(stEv.acText, sizeof(stEv.acText), "CONCURRENT_BLOCKED");
  ASSERT_EQ(bf_acp__async_on_unsolicited_ev(pstOldSlot, &stEv), DM_FALSE);

  /* 清掉槽 2 后，合法开启一条 async_wake 轮次 */
  pstNewSlot->bUsed = DM_FALSE;
  bf_acp__async_on_tool_observe(pstOldSlot, stBW.stOut.i64DmConvID, "invoke_subagent");
  bf_str_copy(stEv.acText, sizeof(stEv.acText), "LEGIT_ASYNC_CHUNK");
  ASSERT_EQ(bf_acp__async_on_unsolicited_ev(pstOldSlot, &stEv), DM_TRUE);
  run_loop_ms(80u);
  ASSERT_EQ(pstOldSlot->bAsyncStreamActive, DM_TRUE);
  i64AsyncTurnID = pstOldSlot->i64AsyncTurnID;
  ASSERT_TRUE(i64AsyncTurnID > 0);

  /* 2b-db. Bot 已有活跃轮次时，bf_chat_async_turn_open 必返 DM_BUSY 绝不再开并发 async_wake */
  {
    v1_async_open_wait_st stAO;
    memset(&stAO, 0, sizeof(stAO));
    stAO.iPending = 1;
    ASSERT_EQ(bf_chat_async_turn_open(stBW.stOut.i64BotID, stBW.stOut.i64DmConvID, "dev_local",
                                      on_v1_async_open_done, &stAO),
              DM_OK);
    wait_zero(&stAO.iPending);
    ASSERT_EQ(stAO.iRc, DM_BUSY);
  }

  /* 2c. 严禁直接把新消息追加进 async_wake 的 fed_msg_ids_json */
  {
    v1_append_fed_job_st stAF;
    memset(&stAF, 0, sizeof(stAF));
    stAF.i64TurnID = i64AsyncTurnID;
    stAF.i64MsgID = 999999;
    stAF.iPending = 1;
    ASSERT_EQ(dm_db_submit(v1_append_fed_db, on_v1_append_fed_done, &stAF), DM_OK);
    wait_zero(&stAF.iPending);
    ASSERT_EQ(stAF.iRc, DM_BUSY);
  }

  /* 2d. 切厂商 agy -> codex 后，验证 Steer 拦截 + 发送人类消息不吞进 async_wake 而是独立开新轮 */
  {
    bf_chat_bot_update_in_st stUIn;
    v1_bot_upd_wait_st stUW;
    bf_acp_prompt_req_st stSReq;
    bf_chat_msg_send_in_st stMIn;
    v1_send_wait_st stSW;
    char acSql[256];

    memset(&stUIn, 0, sizeof(stUIn));
    stUIn.i64BotID = stBW.stOut.i64BotID;
    stUIn.stBindPatch.u32Mask = BF_BIND_MASK_VENDOR;
    stUIn.stBindPatch.i64BotID = stBW.stOut.i64BotID;
    bf_str_copy(stUIn.stBindPatch.acDeviceID, sizeof(stUIn.stBindPatch.acDeviceID), "dev_local");
    bf_str_copy(stUIn.stBindPatch.acVendor, sizeof(stUIn.stBindPatch.acVendor), "codex");
    memset(&stUW, 0, sizeof(stUW));
    stUW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_update(&stUIn, on_v1_bot_updated, &stUW), DM_OK);
    wait_zero(&stUW.iPending);
    ASSERT_EQ(stUW.iRc, DM_OK);
    ASSERT_STR_EQ(stUW.stBot.acVendor, "codex");

    /* ACP 层严格拒绝将新消息 Steer 进 async_wake 槽 */
    ASSERT_EQ(bf_acp_can_steer_bot(stBW.stOut.i64BotID, stBW.stOut.i64DmConvID, "codex", NULL),
              DM_FALSE);
    memset(&stSReq, 0, sizeof(stSReq));
    stSReq.u32SlotID = pstOldSlot->u32SlotID;
    stSReq.i64TurnID = i64AsyncTurnID;
    stSReq.pcText = "MUST_NOT_STEER_INTO_ASYNC";
    ASSERT_EQ(bf_acp_send_steer(&stSReq, NULL), DM_BUSY);

    /* 人类发送消息：绝不写入 async_wake 的 fed_msg_ids_json，而是抢占清理后独立派发新轮次 */
    memset(&stMIn, 0, sizeof(stMIn));
    stMIn.i64ConvID = stBW.stOut.i64DmConvID;
    stMIn.pcBodyText = "VendorE2E-codex";
    memset(&stSW, 0, sizeof(stSW));
    stSW.iPending = 1;
    ASSERT_EQ(bf_chat_msg_send(&stMIn, on_v1_msg_sent, &stSW), DM_OK);
    wait_zero(&stSW.iPending);
    ASSERT_EQ(stSW.iRc, DM_OK);
    ASSERT_TRUE(stSW.stOut.i64MsgID > 0);
    ASSERT_TRUE(stSW.stOut.i64TurnID != i64AsyncTurnID);

    run_loop_ms(120u);

    /* 核验旧 async_wake 轮的 fed_msg_ids_json 仍为空数组 []，绝未吞掉人类消息 */
    acFedJson[0] = '\0';
    (void)snprintf(acSql, sizeof(acSql), "SELECT fed_msg_ids_json FROM chat_turn WHERE id=%lld;",
                   (long long)i64AsyncTurnID);
    ASSERT_EQ(run_sql_scalar(acSql, NULL, acFedJson, sizeof(acFedJson)), 0);
    ASSERT_STR_EQ(acFedJson, "[]");

    /* 核验人类消息已被独立派发为新的 human 轮次 */
    ASSERT_EQ(g_u32DispatchedHumanCnt, 1u);
    ASSERT_TRUE(g_i64DispatchedHumanTurnID > i64AsyncTurnID);
    ASSERT_EQ(g_i64DispatchedHumanMsgID, stSW.stOut.i64MsgID);

    /* 切厂商后若旧 agy 槽再收到未归属帧，必被围栏拦截并标记 bAsyncFenced=TRUE */
    bf_str_copy(stEv.acText, sizeof(stEv.acText), "LATE_OLD_VENDOR_EVENT");
    ASSERT_EQ(bf_acp__async_on_unsolicited_ev(pstOldSlot, &stEv), DM_FALSE);
    ASSERT_EQ(pstOldSlot->bAsyncFenced, DM_TRUE);
  }

  bf_api_acp_fini();
  run_loop_ms(60u);
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("  [PASS] TC-V1-02: async_wake handshake replay block, vendor-switch fence & zero "
         "fed_msg_ids swallow\n");
  return 0;
}

int main(void)
{
  dm_mem_tag_init();
  dm_set_loop_thread();
  dm_log_set_level(DM_LOG_LEVEL_WARN);
  printf("[test_v1_codex_resume_and_async_wake] starting Track V1 P0/P1 regression suite...\n");
  if (0 != test_v1_01_codex_resume_and_mux())
  {
    return 1;
  }
  if (0 != test_v1_02_async_wake_vendor_switch_and_no_swallow())
  {
    return 1;
  }
  run_loop_ms(60u);
  (void)dm_loop_close(dm_default_loop());
  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", dm_mem_leaked_bytes());
    return 1;
  }
  printf("[test_v1_codex_resume_and_async_wake] ALL PASSED (leaked_bytes=0).\n");
  return 0;
}
