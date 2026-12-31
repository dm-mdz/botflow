/**
 ******************************************************************************
 * @file    test_bf689_codex_usage_separation.c
 * @brief   BF-689 L1 单元测试：Codex 窗口快照（last）与多调用累计计费（total diff）分离。
 ******************************************************************************
 */

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "common/bf_common_util.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <math.h>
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

static int decode_codex_usage_line(bf_acp_slot_st *pstSlot, const char *pcThreadId, uint64 u64LIn,
                                   uint64 u64LCache, uint64 u64LOut, uint64 u64LReas, uint64 u64TIn,
                                   uint64 u64TCache, uint64 u64TOut, uint64 u64TReas, uint64 u64Win,
                                   bf_acp_update_ev_st *pstEvOut)
{
  char acLine[1024];
  dm_json_doc_t *pstDoc = NULL;
  int iErr = DM_OK;
  bool_t bHandled = DM_FALSE;

  (void)snprintf(
      acLine, sizeof(acLine),
      "{\"jsonrpc\":\"2.0\",\"method\":\"thread/tokenUsage/updated\",\"params\":{"
      "\"threadId\":\"%s\",\"tokenUsage\":{\"modelContextWindow\":%llu,"
      "\"last\":{\"inputTokens\":%llu,\"cachedInputTokens\":%llu,\"cacheWriteInputTokens\":0,"
      "\"outputTokens\":%llu,\"reasoningOutputTokens\":%llu,\"totalTokens\":%llu},"
      "\"total\":{\"inputTokens\":%llu,\"cachedInputTokens\":%llu,\"cacheWriteInputTokens\":0,"
      "\"outputTokens\":%llu,\"reasoningOutputTokens\":%llu,\"totalTokens\":%llu}}}}",
      pcThreadId, (unsigned long long)u64Win, (unsigned long long)u64LIn,
      (unsigned long long)u64LCache, (unsigned long long)u64LOut, (unsigned long long)u64LReas,
      (unsigned long long)(u64LIn + u64LOut), (unsigned long long)u64TIn,
      (unsigned long long)u64TCache, (unsigned long long)u64TOut, (unsigned long long)u64TReas,
      (unsigned long long)(u64TIn + u64TOut));

  pstDoc = dm_json_read(acLine, strlen(acLine), 0u, &iErr);
  if (NULL == pstDoc)
    return DM_JSON_SYNTAX;
  memset(pstEvOut, 0, sizeof(*pstEvOut));
  bHandled = bf_acp__codex_handle_notification(pstSlot, dm_json_doc_root(pstDoc),
                                               "thread/tokenUsage/updated", pstEvOut);
  dm_json_doc_free(pstDoc);
  return (DM_TRUE == bHandled) ? DM_OK : DM_FAILD;
}

static void init_codex_slot(bf_acp_slot_st *pstSlot, const char *pcThreadId)
{
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->i64ProjID = 10;
  pstSlot->i64BotID = 22;
  pstSlot->i64ConvID = 100;
  pstSlot->i64ActiveTurnID = 5001;
  pstSlot->u32ActiveTurns = 1u;
  bf_acp__copy_str(pstSlot->acVendor, sizeof(pstSlot->acVendor), "codex");
  bf_acp__copy_str(pstSlot->acModel, sizeof(pstSlot->acModel), "gpt-6.3-astra");
  bf_acp__copy_str(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), pcThreadId);
  bf_acp__telemetry_on_prompt_start(pstSlot);
}

/* TC-BF689-01: 21-call Codex trace exact match + duplicate idempotent */
static int tc_bf689_01_21call_trace_and_dup(void)
{
  bf_acp_slot_st stSlot;
  bf_acp_update_ev_st stEv;
  bf_usage_turn_in_st stRec;
  char acUsageJson[896];
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  uint64 u64CumIn = 0u, u64CumCache = 0u, u64CumOut = 0u, u64CumReas = 0u;
  uint32 u32Call = 0u;

  init_codex_slot(&stSlot, "thr_bot22_01");

  /* Calls 1..20 build up to exact Bot #22 trace, call 21 matches exact final snapshot:
   * Total across 21 calls: in=2,477,531, cached=2,402,298 (uncached=75,233), out=8,943, reas=2,100
   * Call #21 last snapshot: in=75,482 (712 uncached + 74,770 cached), out=474, used=75,956,
   * win=258,400 */
  for (u32Call = 1u; u32Call <= 20u; u32Call++)
  {
    uint64 u64StepIn = (u32Call == 20u) ? (2477531u - 75482u - u64CumIn) : 120102u;
    uint64 u64StepCache = (u32Call == 20u) ? (2402298u - 74770u - u64CumCache) : 116376u;
    uint64 u64StepOut = (u32Call == 20u) ? (8943u - 474u - u64CumOut) : 423u;
    uint64 u64StepReas = 100u;

    u64CumIn += u64StepIn;
    u64CumCache += u64StepCache;
    u64CumOut += u64StepOut;
    u64CumReas += u64StepReas;
    ASSERT_EQ(decode_codex_usage_line(&stSlot, "thr_bot22_01", u64StepIn, u64StepCache, u64StepOut,
                                      u64StepReas, u64CumIn, u64CumCache, u64CumOut, u64CumReas,
                                      258400u, &stEv),
              DM_OK);
  }
  /* Call #21 */
  u64CumIn += 75482u;
  u64CumCache += 74770u;
  u64CumOut += 474u;
  u64CumReas += 100u;
  ASSERT_EQ(u64CumIn, 2477531LL);
  ASSERT_EQ(u64CumCache, 2402298LL);
  ASSERT_EQ(u64CumOut, 8943LL);
  ASSERT_EQ(decode_codex_usage_line(&stSlot, "thr_bot22_01", 75482u, 74770u, 474u, 100u, u64CumIn,
                                    u64CumCache, u64CumOut, u64CumReas, 258400u, &stEv),
            DM_OK);

  /* Duplicate identical Call #21 event -> MUST be 100% idempotent */
  ASSERT_EQ(decode_codex_usage_line(&stSlot, "thr_bot22_01", 75482u, 74770u, 474u, 100u, u64CumIn,
                                    u64CumCache, u64CumOut, u64CumReas, 258400u, &stEv),
            DM_OK);
  ASSERT_EQ(stSlot.stBilling.u32TurnBillEvents, 21LL);

  /* Window snapshot stays strictly Call #21 (NOT polluted by cumulative 2.47M!) */
  ASSERT_EQ(stSlot.u64LastUsedTokens, 75956LL);
  ASSERT_EQ(stSlot.u64LastContextWindow, 258400LL);
  ASSERT_EQ(stSlot.u64NativeContextWindow, 258400LL);

  /* M6 acct_usage record gets exact 21-call cumulative totals */
  memset(&stRec, 0, sizeof(stRec));
  bf_acp__billing_apply_to_usage_rec(&stSlot, &stRec);
  ASSERT_EQ(stRec.i64RawInputTokens, 2477531LL);
  ASSERT_EQ(stRec.i64RawCacheReadTokens, 2402298LL);
  ASSERT_EQ(stRec.i64RawOutputTokens, 8943LL);
  ASSERT_EQ(stRec.i64RawReasoningTokens, 2100LL);

  /* Turn done telemetry & summary JSON preserve both window snapshot AND cumulative billing */
  memset(&stEv, 0, sizeof(stEv));
  bf_acp__telemetry_on_turn_done(&stSlot, &stEv);
  ASSERT_EQ(stEv.u64UsedTokens, 75956LL);
  ASSERT_EQ(stEv.u64ContextWindow, 258400LL);
  ASSERT_EQ(stEv.u64InputTokens, 2477531LL);
  ASSERT_EQ(stEv.u64CacheReadTokens, 2402298LL);
  ASSERT_EQ(stEv.u64OutputTokens, 8943LL);

  memset(acUsageJson, 0, sizeof(acUsageJson));
  bf_acp__telemetry_format_usage_json(&stSlot, &stEv, acUsageJson, sizeof(acUsageJson));
  ASSERT_TRUE(strlen(acUsageJson) < 512u);
  pstDoc = dm_json_read(acUsageJson, strlen(acUsageJson), 0u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  ASSERT_EQ(dm_json_int(pstRoot, "/used_tokens", 0), 75956LL);
  ASSERT_EQ(dm_json_int(pstRoot, "/context_window", 0), 258400LL);
  ASSERT_EQ(dm_json_int(pstRoot, "/input_tokens", 0), 2477531LL);
  ASSERT_EQ(dm_json_int(pstRoot, "/uncached_input_tokens", 0), 75233LL);
  ASSERT_EQ(dm_json_int(pstRoot, "/cached_input_tokens", 0), 2402298LL);
  ASSERT_EQ(dm_json_int(pstRoot, "/output_tokens", 0), 8943LL);
  ASSERT_EQ(dm_json_int(pstRoot, "/context/used", 0), 75956LL);
  ASSERT_EQ(dm_json_int(pstRoot, "/context/window", 0), 258400LL);
  ASSERT_EQ(dm_json_int(pstRoot, "/billing/in", 0), 2477531LL);
  ASSERT_EQ(dm_json_int(pstRoot, "/billing/out", 0), 8943LL);
  ASSERT_EQ(dm_json_int(pstRoot, "/billing/cache_read", 0), 2402298LL);
  ASSERT_EQ(dm_json_int(pstRoot, "/billing/calls", 0), 21LL);
  {
    double dRate = dm_json_double(pstRoot, "/cache_hit_rate", 0.0);
    double dExpect = 2402298.0 / 2477531.0;
    ASSERT_TRUE(fabs(dRate - dExpect) < 0.001);
  }
  dm_json_doc_free(pstDoc);

  /* Turn 2 on same thread diffs strictly from Turn 1 end baseline */
  bf_acp__telemetry_on_prompt_start(&stSlot);
  ASSERT_EQ(decode_codex_usage_line(&stSlot, "thr_bot22_01", 80000u, 78000u, 300u, 50u,
                                    u64CumIn + 80000u, u64CumCache + 78000u, u64CumOut + 300u,
                                    u64CumReas + 50u, 258400u, &stEv),
            DM_OK);
  memset(&stRec, 0, sizeof(stRec));
  bf_acp__billing_apply_to_usage_rec(&stSlot, &stRec);
  ASSERT_EQ(stRec.i64RawInputTokens, 80000LL);
  ASSERT_EQ(stRec.i64RawCacheReadTokens, 78000LL);
  ASSERT_EQ(stRec.i64RawOutputTokens, 300LL);
  printf("  [PASS] TC-BF689-01: 21-call trace exact match, dup idempotent, Turn-2 delta exact\n");
  return 0;
}

/* TC-BF689-02: Counter reset / wrap / thread switch / idle handshake seeding */
static int tc_bf689_02_reset_wrap_and_handshake_seed(void)
{
  bf_acp_slot_st stSlot;
  bf_acp_update_ev_st stEv;
  bf_usage_turn_in_st stRec;

  init_codex_slot(&stSlot, "thr_resume_01");
  /* Idle resume snapshot before turn starts -> seeds baseline only, 0 billed */
  stSlot.u32ActiveTurns = 0u;
  ASSERT_EQ(decode_codex_usage_line(&stSlot, "thr_resume_01", 10000u, 8000u, 200u, 0u, 500000u,
                                    450000u, 3000u, 100u, 258400u, &stEv),
            DM_OK);
  ASSERT_EQ(stSlot.stBilling.bHasTurnDelta, DM_FALSE);

  /* Turn starts: first call adds +12,000 in / +10,000 cache / +400 out */
  stSlot.u32ActiveTurns = 1u;
  bf_acp__telemetry_on_prompt_start(&stSlot);
  ASSERT_EQ(decode_codex_usage_line(&stSlot, "thr_resume_01", 12000u, 10000u, 400u, 20u, 512000u,
                                    460000u, 3400u, 120u, 258400u, &stEv),
            DM_OK);
  /* Process restart / compaction resets total counters downwards (5000 < 512000) -> NO underflow!
   */
  ASSERT_EQ(decode_codex_usage_line(&stSlot, "thr_resume_01", 5000u, 4000u, 150u, 10u, 5000u, 4000u,
                                    150u, 10u, 258400u, &stEv),
            DM_OK);
  /* Thread switch mid-turn -> accumulates cleanly without underflow */
  ASSERT_EQ(decode_codex_usage_line(&stSlot, "thr_resume_02", 3000u, 2000u, 100u, 5u, 3000u, 2000u,
                                    100u, 5u, 258400u, &stEv),
            DM_OK);

  memset(&stRec, 0, sizeof(stRec));
  bf_acp__billing_apply_to_usage_rec(&stSlot, &stRec);
  ASSERT_EQ(stRec.i64RawInputTokens, 12000LL + 5000LL + 3000LL);
  ASSERT_EQ(stRec.i64RawCacheReadTokens, 10000LL + 4000LL + 2000LL);
  ASSERT_EQ(stRec.i64RawOutputTokens, 400LL + 150LL + 100LL);
  ASSERT_EQ(stRec.i64RawReasoningTokens, 20LL + 10LL + 5LL);
  printf("  [PASS] TC-BF689-02: handshake seed + counter reset/wrap + thread switch 0 underflow\n");
  return 0;
}

/* TC-BF689-03: AGY single-call regression intact */
static int tc_bf689_03_agy_regression(void)
{
  bf_acp_slot_st stSlot;
  bf_acp_update_ev_st stEv;
  bf_usage_turn_in_st stRec;

  memset(&stSlot, 0, sizeof(stSlot));
  stSlot.bUsed = DM_TRUE;
  stSlot.u32SlotID = 2u;
  stSlot.eState = BF_ACP_ST_READY;
  stSlot.u32ActiveTurns = 1u;
  bf_acp__copy_str(stSlot.acVendor, sizeof(stSlot.acVendor), "agy");
  bf_acp__copy_str(stSlot.acModel, sizeof(stSlot.acModel), "gemini-4-neon-high");
  bf_acp__telemetry_on_prompt_start(&stSlot);

  memset(&stEv, 0, sizeof(stEv));
  stEv.eKind = BF_ACP_U_USAGE;
  stEv.u64InputTokens = 45000u;
  stEv.u64CacheReadTokens = 30000u;
  stEv.u64OutputTokens = 1200u;
  stEv.u64UsedTokens = 46200u;
  stEv.u64ContextWindow = 1000000u;
  bf_acp__telemetry_on_usage_update(&stSlot, &stEv, DM_FALSE);

  ASSERT_EQ(stSlot.stBilling.bHasTurnDelta, DM_FALSE);
  memset(&stRec, 0, sizeof(stRec));
  bf_acp__billing_apply_to_usage_rec(&stSlot, &stRec);
  ASSERT_EQ(stRec.i64RawInputTokens, 45000LL);
  ASSERT_EQ(stRec.i64RawCacheReadTokens, 30000LL);
  ASSERT_EQ(stRec.i64RawOutputTokens, 1200LL);
  ASSERT_EQ(stSlot.u64LastUsedTokens, 46200LL);
  ASSERT_EQ(stSlot.u64LastContextWindow, 1000000LL);
  printf("  [PASS] TC-BF689-03: AGY single-call billing fallback & window intact\n");
  return 0;
}

int main(void)
{
  size_t uLeakBefore = 0u;

  dm_mem_tag_init();
  uLeakBefore = dm_mem_leaked_bytes();
  printf("[test_bf689_codex_usage_separation] running...\n");
  if (0 != tc_bf689_01_21call_trace_and_dup())
    return 1;
  if (0 != tc_bf689_02_reset_wrap_and_handshake_seed())
    return 1;
  if (0 != tc_bf689_03_agy_regression())
    return 1;
  ASSERT_EQ(dm_mem_leaked_bytes(), uLeakBefore);
  printf("[test_bf689_codex_usage_separation] ALL PASS (0B leaked)\n");
  return 0;
}
