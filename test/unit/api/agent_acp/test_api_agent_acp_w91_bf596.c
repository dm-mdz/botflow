/**
 ******************************************************************************
 * @file    test_api_agent_acp_w91_bf596.c
 * @brief   W9.1 BF-596 活跃生成段 output_tps 扣除工具耗时与 ttft_ms 首次有效输出口径
 *          专项 L1 单元测试全集（覆盖 TC-W91-596-01..05 全部 5 例 + 0 字节泄漏）。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include "api/agent_acp/bf_api_acp.h"
#include "common/bf_common_util.h"
#include "api/agent_acp/bf_api_acp_priv.h"

#include <stdio.h>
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

/* 统一回拨槽位单调时钟锚点，精确模拟 dt 毫秒流逝而无真实 sleep 抖动 */
static void shift_slot_mono_back(bf_acp_slot_st *pstSlot, int64 i64DeltaMs)
{
  if ((NULL == pstSlot) || (i64DeltaMs <= 0))
  {
    return;
  }
  if (pstSlot->i64PromptStartMs > 0)
  {
    pstSlot->i64PromptStartMs -= i64DeltaMs;
  }
  if (pstSlot->i64FirstChunkMonoMs > 0)
  {
    pstSlot->i64FirstChunkMonoMs -= i64DeltaMs;
  }
  if (pstSlot->i64GenSegStartMonoMs > 0)
  {
    pstSlot->i64GenSegStartMonoMs -= i64DeltaMs;
  }
  if (pstSlot->i64ToolWaitStartMonoMs > 0)
  {
    pstSlot->i64ToolWaitStartMonoMs -= i64DeltaMs;
  }
  if (pstSlot->i64LastToolDoneMonoMs > 0)
  {
    pstSlot->i64LastToolDoneMonoMs -= i64DeltaMs;
  }
}

static void setup_mock_slot(bf_acp_slot_st **ppstSlotOut, const char *pcVendor, uint64 u64ReqID)
{
  bf_acp_proc_st *pstProc = &g_stAcpMgr.astProcs[0];
  bf_acp_slot_st *pstSlot = &g_stAcpMgr.astSlots[0];

  memset(pstProc, 0, sizeof(*pstProc));
  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = 1u;
  pstProc->u32Gen = 1u;
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->hProc = BF_PROC_H_INVALID;
  pstProc->u32ActiveTurns = 1u;
  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), pcVendor);

  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->u32ProcID = 1u;
  pstSlot->u32ProcGen = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->i64ProjID = 596;
  pstSlot->i64BotID = 59601;
  pstSlot->i64ConvID = 59611;
  pstSlot->i64ActiveTurnID = 596001;
  pstSlot->u32ActiveTurns = 1u;
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), pcVendor);
  bf_str_copy(pstSlot->acModel, sizeof(pstSlot->acModel),
              (0 == strcmp(pcVendor, "codex")) ? "gpt-5.4" : "claude-sonnet-4-6");
  bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "sess_bf596");
  if (u64ReqID > 0u)
  {
    (void)bf_acp__slot_push_prompt_route(pstSlot, u64ReqID, pstSlot->i64ConvID,
                                         pstSlot->i64ActiveTurnID, 0, 0);
  }
  bf_acp__telemetry_on_prompt_start(pstSlot);
  *ppstSlotOut = pstSlot;
}

static int decode_line(const char *pcJson, bf_acp_update_ev_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  return bf_acp_decode_update_line(1u, pcJson, strlen(pcJson), pstOut);
}

/* ========================================================================== */
/* TC-W91-596-01: 先调多轮工具后总结（消虚高 + 修正 TTFT）                     */
/* ========================================================================== */

static int test_tc_w91_596_01_tools_then_summary(void)
{
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_update_ev_st stEv;

  setup_mock_slot(&pstSlot, "claude", 1001u);

  /* t = 300ms: 首个 tool_call(running) 无前置 thought/text -> 立即锁定 ttft_ms ~300ms */
  shift_slot_mono_back(pstSlot, 300);
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":"
                        "{\"sessionId\":\"sess_bf596\",\"update\":{\"sessionUpdate\":\"tool_call\","
                        "\"toolCallId\":\"t1\",\"title\":\"bash\",\"status\":\"in_progress\"}}}",
                        &stEv),
            DM_OK);
  ASSERT_EQ(pstSlot->bHasFirstOutput, DM_TRUE);
  ASSERT_TRUE((pstSlot->i64LastTtftMs >= 280) && (pstSlot->i64LastTtftMs < 600));
  ASSERT_EQ(pstSlot->u32RunningToolCount, 1u);

  /* tool#1 执行 2000ms 后完成 */
  shift_slot_mono_back(pstSlot, 2000);
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":"
                        "{\"sessionId\":\"sess_bf596\",\"update\":"
                        "{\"sessionUpdate\":\"tool_call_update\",\"toolCallId\":\"t1\","
                        "\"status\":\"completed\"}}}",
                        &stEv),
            DM_OK);
  ASSERT_EQ(pstSlot->u32RunningToolCount, 0u);
  ASSERT_TRUE(pstSlot->i64ToolExecMs >= 1950);

  /* 轮间静默生成工具参数 400ms -> 发 tool#2(running) */
  shift_slot_mono_back(pstSlot, 400);
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":"
                        "{\"sessionId\":\"sess_bf596\",\"update\":{\"sessionUpdate\":\"tool_call\","
                        "\"toolCallId\":\"t2\",\"title\":\"read\",\"status\":\"in_progress\"}}}",
                        &stEv),
            DM_OK);
  ASSERT_TRUE((pstSlot->i64ActiveGenMs >= 380) && (pstSlot->i64ActiveGenMs <= 500));
  ASSERT_EQ(pstSlot->u32RunningToolCount, 1u);

  /* tool#2 执行 2000ms 后完成 */
  shift_slot_mono_back(pstSlot, 2000);
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":"
                        "{\"sessionId\":\"sess_bf596\",\"update\":"
                        "{\"sessionUpdate\":\"tool_call_update\",\"toolCallId\":\"t2\","
                        "\"status\":\"completed\"}}}",
                        &stEv),
            DM_OK);
  ASSERT_EQ(pstSlot->u32RunningToolCount, 0u);
  ASSERT_TRUE(pstSlot->i64ToolExecMs >= 3800);

  /* 最后 600ms 流式输出总结并结单（output_tokens = 100） */
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":"
                        "{\"sessionId\":\"sess_bf596\",\"update\":"
                        "{\"sessionUpdate\":\"agent_message_chunk\","
                        "\"content\":{\"type\":\"text\",\"text\":\"Summary done.\"}}}}",
                        &stEv),
            DM_OK);
  ASSERT_EQ(pstSlot->bGenActive, DM_TRUE);
  shift_slot_mono_back(pstSlot, 600);
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"id\":1001,\"result\":{\"stopReason\":\"end_turn\","
                        "\"usage\":{\"inputTokens\":500,\"outputTokens\":100}}}",
                        &stEv),
            DM_OK);

  ASSERT_TRUE((pstSlot->i64LastTtftMs >= 280) && (pstSlot->i64LastTtftMs < 600));
  ASSERT_TRUE(pstSlot->i64ToolExecMs >= 3800);
  ASSERT_TRUE((pstSlot->i64ActiveGenMs >= 950) && (pstSlot->i64ActiveGenMs <= 1200));
  ASSERT_TRUE((pstSlot->dLastOutputTps >= 70.0) && (pstSlot->dLastOutputTps <= 140.0));
  printf("  [PASS] TC-W91-596-01: tools-then-summary ttft=%lldms active=%lldms tool=%lldms "
         "tps=%.2f\n",
         (long long)pstSlot->i64LastTtftMs, (long long)pstSlot->i64ActiveGenMs,
         (long long)pstSlot->i64ToolExecMs, pstSlot->dLastOutputTps);
  return 0;
}

/* ========================================================================== */
/* TC-W91-596-02: 先说话中间跑长工具后收尾（消虚低）                           */
/* ========================================================================== */

static int test_tc_w91_596_02_text_tool_text(void)
{
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_update_ev_st stEv;

  setup_mock_slot(&pstSlot, "agy", 1002u);

  /* t = 200ms: 吐首段正文持续 400ms */
  shift_slot_mono_back(pstSlot, 200);
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":"
                        "{\"sessionId\":\"sess_bf596\",\"update\":"
                        "{\"sessionUpdate\":\"agent_message_chunk\","
                        "\"content\":{\"type\":\"text\",\"text\":\"Checking build...\"}}}}",
                        &stEv),
            DM_OK);
  ASSERT_TRUE((pstSlot->i64LastTtftMs >= 180) && (pstSlot->i64LastTtftMs < 400));

  shift_slot_mono_back(pstSlot, 400);
  /* 发起 3000ms 本地编译工具 */
  ASSERT_EQ(
      decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":"
                  "{\"sessionId\":\"sess_bf596\",\"update\":{\"sessionUpdate\":\"tool_call\","
                  "\"toolCallId\":\"build1\",\"title\":\"cmake\",\"status\":\"in_progress\"}}}",
                  &stEv),
      DM_OK);
  ASSERT_EQ(pstSlot->bGenActive, DM_FALSE);
  ASSERT_TRUE((pstSlot->i64ActiveGenMs >= 380) && (pstSlot->i64ActiveGenMs <= 500));

  shift_slot_mono_back(pstSlot, 3000);
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":"
                        "{\"sessionId\":\"sess_bf596\",\"update\":"
                        "{\"sessionUpdate\":\"tool_call_update\",\"toolCallId\":\"build1\","
                        "\"status\":\"completed\"}}}",
                        &stEv),
            DM_OK);
  ASSERT_TRUE(pstSlot->i64ToolExecMs >= 2900);

  /* 续吐 600ms 尾段正文并结单（output_tokens = 100） */
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":"
                        "{\"sessionId\":\"sess_bf596\",\"update\":"
                        "{\"sessionUpdate\":\"agent_message_chunk\","
                        "\"content\":{\"type\":\"text\",\"text\":\"Build passed.\"}}}}",
                        &stEv),
            DM_OK);
  shift_slot_mono_back(pstSlot, 600);
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"id\":1002,\"result\":{\"stopReason\":\"end_turn\","
                        "\"usage\":{\"inputTokens\":800,\"outputTokens\":100}}}",
                        &stEv),
            DM_OK);

  ASSERT_TRUE((pstSlot->i64LastTtftMs >= 180) && (pstSlot->i64LastTtftMs < 400));
  ASSERT_TRUE(pstSlot->i64ToolExecMs >= 2900);
  ASSERT_TRUE((pstSlot->i64ActiveGenMs >= 950) && (pstSlot->i64ActiveGenMs <= 1200));
  ASSERT_TRUE((pstSlot->dLastOutputTps >= 70.0) && (pstSlot->dLastOutputTps <= 140.0));
  printf("  [PASS] TC-W91-596-02: text-tool-text ttft=%lldms active=%lldms tool=%lldms tps=%.2f\n",
         (long long)pstSlot->i64LastTtftMs, (long long)pstSlot->i64ActiveGenMs,
         (long long)pstSlot->i64ToolExecMs, pstSlot->dLastOutputTps);
  return 0;
}

/* ========================================================================== */
/* TC-W91-596-03: 并行多工具与重复状态帧去重（并集计时、防下溢）                */
/* ========================================================================== */

static int test_tc_w91_596_03_parallel_tools_dedup(void)
{
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_update_ev_st stEv;

  setup_mock_slot(&pstSlot, "claude", 1003u);
  shift_slot_mono_back(pstSlot, 100);

  /* tool_1 启动 */
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":"
                        "{\"sessionId\":\"sess_bf596\",\"update\":{\"sessionUpdate\":\"tool_call\","
                        "\"toolCallId\":\"tool_1\",\"status\":\"in_progress\"}}}",
                        &stEv),
            DM_OK);
  ASSERT_EQ(pstSlot->u32RunningToolCount, 1u);

  /* 500ms 后并行启动 tool_2，并重复下发 tool_1 的 in_progress */
  shift_slot_mono_back(pstSlot, 500);
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":"
                        "{\"sessionId\":\"sess_bf596\",\"update\":{\"sessionUpdate\":\"tool_call\","
                        "\"toolCallId\":\"tool_2\",\"status\":\"in_progress\"}}}",
                        &stEv),
            DM_OK);
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":"
                        "{\"sessionId\":\"sess_bf596\",\"update\":"
                        "{\"sessionUpdate\":\"tool_call_update\",\"toolCallId\":\"tool_1\","
                        "\"status\":\"in_progress\"}}}",
                        &stEv),
            DM_OK);
  ASSERT_EQ(pstSlot->u32RunningToolCount, 2u);

  /* 再过 1000ms：tool_1 完成（仍在等待 tool_2），再重发 1 次 tool_1 completed（防下溢） */
  shift_slot_mono_back(pstSlot, 1000);
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":"
                        "{\"sessionId\":\"sess_bf596\",\"update\":"
                        "{\"sessionUpdate\":\"tool_call_update\",\"toolCallId\":\"tool_1\","
                        "\"status\":\"completed\"}}}",
                        &stEv),
            DM_OK);
  ASSERT_EQ(pstSlot->u32RunningToolCount, 1u);
  ASSERT_TRUE(pstSlot->i64ToolWaitStartMonoMs > 0);
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":"
                        "{\"sessionId\":\"sess_bf596\",\"update\":"
                        "{\"sessionUpdate\":\"tool_call_update\",\"toolCallId\":\"tool_1\","
                        "\"status\":\"completed\"}}}",
                        &stEv),
            DM_OK);
  ASSERT_EQ(pstSlot->u32RunningToolCount, 1u);

  /* 再过 500ms：tool_2 完成 -> 并集总耗时约 2000ms（非 1500+1500=3000ms），计数严格归 0 */
  shift_slot_mono_back(pstSlot, 500);
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":"
                        "{\"sessionId\":\"sess_bf596\",\"update\":"
                        "{\"sessionUpdate\":\"tool_call_update\",\"toolCallId\":\"tool_2\","
                        "\"status\":\"completed\"}}}",
                        &stEv),
            DM_OK);
  ASSERT_EQ(pstSlot->u32RunningToolCount, 0u);
  ASSERT_EQ(pstSlot->i64ToolWaitStartMonoMs, 0);
  ASSERT_TRUE((pstSlot->i64ToolExecMs >= 1950) && (pstSlot->i64ToolExecMs <= 2200));
  printf("  [PASS] TC-W91-596-03: parallel tools union tool_exec_ms=%lldms running=%u\n",
         (long long)pstSlot->i64ToolExecMs, (unsigned)pstSlot->u32RunningToolCount);
  return 0;
}

/* ========================================================================== */
/* TC-W91-596-04: Codex v2 双通路 + usage_json v2 增量字段校验                 */
/* ========================================================================== */

static int test_tc_w91_596_04_codex_and_usage_json(void)
{
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_update_ev_st stEv;
  char acUsageJson[768];
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;

  setup_mock_slot(&pstSlot, "codex", 0u);
  bf_str_copy(pstSlot->acActiveCodexTurnID, sizeof(pstSlot->acActiveCodexTurnID), "ct_596");

  /* t = 250ms: Codex item/started(commandExecution) 锁定 ttft_ms ~250ms */
  shift_slot_mono_back(pstSlot, 250);
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"item/started\",\"params\":"
                        "{\"threadId\":\"sess_bf596\",\"item\":{\"id\":\"cmd_1\","
                        "\"type\":\"commandExecution\",\"command\":\"ctest\","
                        "\"status\":\"inProgress\"}}}",
                        &stEv),
            DM_OK);
  ASSERT_EQ(pstSlot->bHasFirstOutput, DM_TRUE);
  ASSERT_TRUE((pstSlot->i64LastTtftMs >= 200) && (pstSlot->i64LastTtftMs < 500));
  ASSERT_EQ(pstSlot->u32RunningToolCount, 1u);

  /* 工具运行 2500ms 后 item/completed */
  shift_slot_mono_back(pstSlot, 2500);
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"item/completed\",\"params\":"
                        "{\"threadId\":\"sess_bf596\",\"item\":{\"id\":\"cmd_1\","
                        "\"type\":\"commandExecution\",\"command\":\"ctest\","
                        "\"status\":\"completed\"}}}",
                        &stEv),
            DM_OK);
  ASSERT_EQ(pstSlot->u32RunningToolCount, 0u);
  ASSERT_TRUE(pstSlot->i64ToolExecMs >= 2400);

  /* 流式生成 1000ms + thread/tokenUsage/updated + turn/completed */
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"item/agentMessage/delta\",\"params\":"
                        "{\"threadId\":\"sess_bf596\",\"delta\":\"All tests green.\"}}",
                        &stEv),
            DM_OK);
  shift_slot_mono_back(pstSlot, 1000);
  ASSERT_EQ(
      decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"thread/tokenUsage/updated\",\"params\":"
                  "{\"threadId\":\"sess_bf596\",\"tokenUsage\":{\"modelContextWindow\":200000,"
                  "\"last\":{\"inputTokens\":1000,\"outputTokens\":100,\"totalTokens\":1100}}}}",
                  &stEv),
      DM_OK);
  ASSERT_EQ(decode_line("{\"jsonrpc\":\"2.0\",\"method\":\"turn/completed\",\"params\":"
                        "{\"threadId\":\"sess_bf596\",\"turn\":{\"id\":\"ct_596\","
                        "\"status\":\"completed\"}}}",
                        &stEv),
            DM_OK);

  ASSERT_TRUE((pstSlot->i64LastTtftMs >= 200) && (pstSlot->i64LastTtftMs < 500));
  ASSERT_TRUE(pstSlot->i64ToolExecMs >= 2400);
  ASSERT_TRUE(pstSlot->i64ActiveGenMs >= 950);
  ASSERT_TRUE((pstSlot->dLastOutputTps >= 70.0) && (pstSlot->dLastOutputTps <= 140.0));

  memset(acUsageJson, 0, sizeof(acUsageJson));
  bf_acp__telemetry_format_usage_json(pstSlot, &stEv, acUsageJson, sizeof(acUsageJson));
  pstDoc = dm_json_read(acUsageJson, strlen(acUsageJson), 0u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  ASSERT_EQ(dm_json_int(pstR, "/usage_schema_v", 0), 2);
  ASSERT_TRUE(dm_json_int(pstR, "/active_gen_ms", 0) >= 950);
  ASSERT_TRUE(dm_json_int(pstR, "/tool_exec_ms", 0) >= 2400);
  ASSERT_TRUE(dm_json_int(pstR, "/ttft_ms", 0) >= 200);
  dm_json_doc_free(pstDoc);

  printf("  [PASS] TC-W91-596-04: Codex v2 dual-path + usage_json=%s\n", acUsageJson);
  return 0;
}

/* ========================================================================== */
/* TC-W91-596-05: /compact 零输出轮 0.00 + 纯对话手拨向后兼容                  */
/* ========================================================================== */

static int test_tc_w91_596_05_zero_output_and_compat(void)
{
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_update_ev_st stEv;

  /* 1. /compact 零输出轮：无 chunk 且无 tool_call -> output_tps 严格 0.0 */
  setup_mock_slot(&pstSlot, "claude", 1005u);
  shift_slot_mono_back(pstSlot, 1500);
  pstSlot->u64LastRawOut = 80u;
  memset(&stEv, 0, sizeof(stEv));
  bf_acp__fill_ev_slot_ctx(pstSlot, &stEv);
  bf_acp__telemetry_on_turn_done(pstSlot, &stEv);
  ASSERT_TRUE(pstSlot->dLastOutputTps == 0.0);
  ASSERT_TRUE(stEv.dOutputTps == 0.0);

  /* 2. 纯对话无工具轮次：兼容既有单测手拨 i64FirstChunkMonoMs = now - 500 */
  setup_mock_slot(&pstSlot, "agy", 1006u);
  pstSlot->i64FirstChunkMonoMs = (int64)(uint64)bf_now_mono_ms() - 500;
  pstSlot->u64LastRawOut = 250u;
  memset(&stEv, 0, sizeof(stEv));
  bf_acp__fill_ev_slot_ctx(pstSlot, &stEv);
  bf_acp__telemetry_on_turn_done(pstSlot, &stEv);
  ASSERT_TRUE((pstSlot->dLastOutputTps >= 400.0) && (pstSlot->dLastOutputTps <= 600.0));

  printf("  [PASS] TC-W91-596-05: /compact zero-output tps=0.00 + pure-dialogue compat tps=%.2f\n",
         pstSlot->dLastOutputTps);
  return 0;
}

int main(void)
{
  bf_api_acp_hooks_st stHooks;

  dm_mem_tag_init();
  dm_set_loop_thread();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.bDispatchToBiz = DM_FALSE;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  printf("[test_api_agent_acp_w91_bf596] starting BF-596 suite...\n");
  if (0 != test_tc_w91_596_01_tools_then_summary())
  {
    return 1;
  }
  if (0 != test_tc_w91_596_02_text_tool_text())
  {
    return 1;
  }
  if (0 != test_tc_w91_596_03_parallel_tools_dedup())
  {
    return 1;
  }
  if (0 != test_tc_w91_596_04_codex_and_usage_json())
  {
    return 1;
  }
  if (0 != test_tc_w91_596_05_zero_output_and_compat())
  {
    return 1;
  }

  bf_api_acp_fini();
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  (void)dm_loop_close(dm_default_loop());
  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", dm_mem_leaked_bytes());
    return 1;
  }
  printf("[test_api_agent_acp_w91_bf596] ALL PASSED (leaked_bytes=0).\n");
  return 0;
}
