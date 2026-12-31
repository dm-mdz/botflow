/**
 ******************************************************************************
 * @file    test_bf690_memkernel_handoff.c
 * @brief   BF-690 MemKernel Trust-Tiered State-Slot & Boundary-Only Handoff Tests:
 *          1. Zero-mutation same-session prefix invariant (strict 0B & NULL);
 *          2. Boundary 1 (First Arrival on new device/vendor -> capsule + delta);
 *          3. Boundary 2 (Switch-Back with away conv_seq gap -> [AWAY_DELTA]);
 *          4. Boundary 3 (Watermark Shift -> [STATE_CAPSULE] + [HANDOFF_SHEET]);
 *          5. SQLite Migration #14 (chat_state_slot + chat_session_ref.last_seen_conv_seq),
 *             overwrite-in-place <=4096B capsule & per-(bot,dev,vendor) seen_seq persistence;
 *          6. Trust-Ring U (60%) > T (25%) > A (15%) prioritized delta builder (<=6144B)
 *             with ANSI stripping & head/tail trimming on Ring A.
 ******************************************************************************
 */

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/mem.h>

#include "api/agent_acp/bf_api_acp_handoff_ctx.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/chat/bf_biz_chat_state_slot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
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
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, #b,   \
              _vb);                                                                                \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

static int test_boundary_only_composer_invariants(void)
{
  bf_acp_handoff_ctx_req_st stReq;
  bf_acp_handoff_ctx_res_st stRes;
  char acKeyA[256];
  char acKeyB[256];

  CHECK_EQ(
      bf_acp_handoff_ctx_format_session_key(42, "devA", "agy", "sess_a", acKeyA, sizeof(acKeyA)),
      DM_OK);
  CHECK_EQ(
      bf_acp_handoff_ctx_format_session_key(42, "devB", "codex", "thr_b", acKeyB, sizeof(acKeyB)),
      DM_OK);

  /* 1. Same-session turn with no away gap -> STRICT 0 bytes (Prompt Cache preserved!) */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcLastSessionKey = acKeyA;
  stReq.pcCurrSessionKey = acKeyA;
  stReq.bSessionFound = DM_TRUE;
  stReq.bWatermarkShift = DM_FALSE;
  stReq.i64LastSeenConvSeq = 10;
  stReq.i64LatestConvSeq = 10;
  stReq.pcStateCapsuleOpt = "[STATE_CAPSULE]\n- [U:goal] Ship Phase 2\n";
  stReq.pcAwayDeltaOpt = "- [U#10 user]: should not inject\n";

  CHECK_EQ(bf_acp_handoff_ctx_compose(&stReq, &stRes), DM_OK);
  CHECK_EQ(stRes.eBoundary, BF_ACP_BND_NONE);
  CHECK(NULL == stRes.pcComposed);
  CHECK_EQ(stRes.uComposedLen, 0u);
  bf_acp_handoff_ctx_free_res(&stRes);

  /* 2. Boundary 1: First arrival on new (devB, codex) with prior conv messages */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcLastSessionKey = acKeyA;
  stReq.pcCurrSessionKey = acKeyB;
  stReq.bSessionFound = DM_FALSE;
  stReq.i64LatestConvSeq = 15;
  stReq.pcStateCapsuleOpt = "[STATE_CAPSULE]\n- [U:redlines] ZERO libdm edits\n";
  stReq.pcAwayDeltaOpt = "- [U#15 user]: Start pillar 3\n";

  CHECK_EQ(bf_acp_handoff_ctx_compose(&stReq, &stRes), DM_OK);
  CHECK_EQ(stRes.eBoundary, BF_ACP_BND_FIRST_ARRIVAL);
  CHECK(NULL != stRes.pcComposed);
  CHECK(stRes.uComposedLen > 0u);
  CHECK(NULL != strstr(stRes.pcComposed, "kind=first_arrival"));
  CHECK(NULL != strstr(stRes.pcComposed, "[STATE_CAPSULE]"));
  CHECK(NULL != strstr(stRes.pcComposed, "ZERO libdm edits"));
  CHECK(NULL != strstr(stRes.pcComposed, "[HISTORY_DELTA]"));
  bf_acp_handoff_ctx_free_res(&stRes);

  /* 3. Boundary 2: Switch-back to existing native_sess_id with away gap seq 11..15 */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcLastSessionKey = acKeyB;
  stReq.pcCurrSessionKey = acKeyA;
  stReq.bSessionFound = DM_TRUE;
  stReq.i64LastSeenConvSeq = 10;
  stReq.i64LatestConvSeq = 15;
  stReq.pcStateCapsuleOpt = "[STATE_CAPSULE]\n- [U:decisions] Use 3-layer harness\n";
  stReq.pcAwayDeltaOpt = "- [U#11 user]: away turn 1\n- [T#14 system]: commit sha 1234\n";

  CHECK_EQ(bf_acp_handoff_ctx_compose(&stReq, &stRes), DM_OK);
  CHECK_EQ(stRes.eBoundary, BF_ACP_BND_SWITCH_BACK);
  CHECK(NULL != stRes.pcComposed);
  CHECK(NULL != strstr(stRes.pcComposed, "kind=switch_back seq=11..15"));
  CHECK(NULL != strstr(stRes.pcComposed, "[AWAY_DELTA]"));
  CHECK(NULL != strstr(stRes.pcComposed, "away turn 1"));
  bf_acp_handoff_ctx_free_res(&stRes);

  /* 4. Boundary 3: Watermark Shift -> [STATE_CAPSULE] + [HANDOFF_SHEET] */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcLastSessionKey = acKeyA;
  stReq.pcCurrSessionKey = acKeyA;
  stReq.bSessionFound = DM_TRUE;
  stReq.bWatermarkShift = DM_TRUE;
  stReq.pcStateCapsuleOpt = "[STATE_CAPSULE]\n- [T:checkpoint] sha=9f34e1a5\n";
  stReq.pcHandoffSheetOpt = "1. Goal: complete BF-690\n2. Next: run CTest\n";

  CHECK_EQ(bf_acp_handoff_ctx_compose(&stReq, &stRes), DM_OK);
  CHECK_EQ(stRes.eBoundary, BF_ACP_BND_WATERMARK_SHIFT);
  CHECK(NULL != stRes.pcComposed);
  CHECK(NULL != strstr(stRes.pcComposed, "kind=watermark_shift"));
  CHECK(NULL != strstr(stRes.pcComposed, "[HANDOFF_SHEET]"));
  bf_acp_handoff_ctx_free_res(&stRes);

  printf("  [PASS] test_boundary_only_composer_invariants\n");
  return 0;
}

static int test_trust_ring_uta_delta_budget(void)
{
  bf_chat_trust_msg_st astMsgs[6];
  char acLongA[1500];
  char acLongU[1000];
  char acDelta[BF_STATE_DELTA_MAX_BYTES + 64u];
  size_t uLen = 0u;
  const char *pcPosU = NULL;
  const char *pcPosT = NULL;
  const char *pcPosA = NULL;

  memset(acLongU, 'U', sizeof(acLongU) - 1u);
  acLongU[sizeof(acLongU) - 1u] = '\0';
  (void)memcpy(acLongU, "BOSS_REDLINE_CRITICAL:", 22u);

  (void)snprintf(acLongA, sizeof(acLongA), "\x1b[31mANSI_NOISE_HEAD\x1b[0m %0800d TAIL_MARKER_KEEP",
                 0);

  memset(astMsgs, 0, sizeof(astMsgs));
  /* Intentionally feed A first, then T, then U to prove U>T>A prioritization */
  astMsgs[0].i64ConvSeq = 1;
  astMsgs[0].u8TrustRing = BF_STATE_RING_A;
  astMsgs[0].pcSenderTag = "assistant";
  astMsgs[0].pcBody = acLongA;

  astMsgs[1].i64ConvSeq = 2;
  astMsgs[1].u8TrustRing = BF_STATE_RING_T;
  astMsgs[1].pcSenderTag = "tool";
  astMsgs[1].pcBody = "task=#41350 commit=abc1234";

  astMsgs[2].i64ConvSeq = 3;
  astMsgs[2].u8TrustRing = BF_STATE_RING_U;
  astMsgs[2].pcSenderTag = "user";
  astMsgs[2].pcBody = acLongU;

  astMsgs[3].i64ConvSeq = 4;
  astMsgs[3].u8TrustRing = BF_STATE_RING_A;
  astMsgs[3].pcSenderTag = "assistant";
  astMsgs[3].pcBody = acLongA;

  CHECK_EQ(
      bf_chat_state_slot_build_delta_from_msgs(astMsgs, 4u, 2000u, acDelta, sizeof(acDelta), &uLen),
      DM_OK);
  CHECK(uLen > 0u);
  CHECK(uLen <= 2000u);

  pcPosU = strstr(acDelta, "[U#3 user]: BOSS_REDLINE_CRITICAL:");
  pcPosT = strstr(acDelta, "[T#2 tool]: task=#41350");
  pcPosA = strstr(acDelta, "[A#1 assistant]:");
  CHECK(NULL != pcPosU);
  CHECK(NULL != pcPosT);
  CHECK(NULL != pcPosA);
  /* Strict ordering: U before T before A */
  CHECK(pcPosU < pcPosT);
  CHECK(pcPosT < pcPosA);
  /* ANSI escape codes stripped and head/tail trimmed on Ring A */
  CHECK(NULL == strstr(acDelta, "\x1b["));
  CHECK(NULL != strstr(pcPosA, "ANSI_NOISE_HEAD"));
  CHECK(NULL != strstr(pcPosA, " ... "));
  CHECK(NULL != strstr(pcPosA, "TAIL_MARKER_KEEP"));

  /* Hard cap <= 6144B even if caller passes 999999 */
  CHECK_EQ(bf_chat_state_slot_build_delta_from_msgs(astMsgs, 4u, 999999u, acDelta, sizeof(acDelta),
                                                    &uLen),
           DM_OK);
  CHECK(uLen <= BF_STATE_DELTA_MAX_BYTES);

  /* Ring classification verification */
  CHECK_EQ(bf_chat_state_slot_classify_ring("user", "text"), BF_STATE_RING_U);
  CHECK_EQ(bf_chat_state_slot_classify_ring("bot", "decision"), BF_STATE_RING_U);
  CHECK_EQ(bf_chat_state_slot_classify_ring("system", "compaction"), BF_STATE_RING_T);
  CHECK_EQ(bf_chat_state_slot_classify_ring("bot", "text"), BF_STATE_RING_A);

  printf("  [PASS] test_trust_ring_uta_delta_budget\n");
  return 0;
}

typedef struct find_wait_ctx
{
  bool_t bDone;
  int iRc;
  bool_t bFound;
  bf_chat_session_ref_st stRef;
} find_wait_ctx_st;

static void on_rc_done(dm_in int iRc, dm_io void *pvUser)
{
  find_wait_ctx_st *pstC = (find_wait_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_find_done(dm_in int iRc, dm_in bool_t bFound,
                         dm_in const bf_chat_session_ref_st *pstSess, dm_io void *pvUser)
{
  find_wait_ctx_st *pstC = (find_wait_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->bFound = bFound;
  if ((DM_TRUE == bFound) && (NULL != pstSess))
    pstC->stRef = *pstSess;
  pstC->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static int test_sqlite_state_slot_and_seen_seq(void)
{
  char acTmpBase[512];
  size_t uTmpLen = sizeof(acTmpBase);
  char acDir[640];
  char acDbPath[768];
  dm_db_st *pstDb = NULL;
  bf_biz_chat_hooks_st stHooks;
  bf_chat_state_slot_st stSlot;
  char acCapsule[BF_STATE_CAPSULE_MAX_BYTES + 64u];
  size_t uCapLen = 0u;
  bf_chat_session_ref_st stRef;
  find_wait_ctx_st stWait;

  dm_set_loop_thread();
  CHECK_EQ(dm_os_tmpdir(acTmpBase, &uTmpLen), 0);
  (void)snprintf(acDir, sizeof(acDir), "%s/bf690_db_test_%llu", acTmpBase,
                 (unsigned long long)bf_now_mono_ms());
  (void)dm_fs_rm_rf(acDir);
  CHECK_EQ(dm_fs_mkdir_p(acDir, 0755), DM_OK);
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/bf690.db", acDir);

  dm_set_init_phase(DM_TRUE);
  CHECK_EQ(dm_db_open(acDbPath), DM_OK);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcLocalDeviceID = "dev_mac_a";
  CHECK_EQ(bf_biz_chat_init(&stHooks), DM_OK);

  pstDb = dm_db_init_handle();
  CHECK(NULL != pstDb);

  /* 1. Overwrite-in-place canonical slots + <=4096B capsule budget */
  CHECK_EQ(bf_chat_state_slot_key_valid("goal"), DM_TRUE);
  CHECK_EQ(bf_chat_state_slot_key_valid("redlines"), DM_TRUE);
  CHECK_EQ(bf_chat_state_slot_key_valid("decisions"), DM_TRUE);
  CHECK_EQ(bf_chat_state_slot_key_valid("rejected_paths"), DM_TRUE);
  CHECK_EQ(bf_chat_state_slot_key_valid("checkpoint"), DM_TRUE);
  CHECK_EQ(bf_chat_state_slot_key_valid("invalid_key"), DM_FALSE);

  memset(&stSlot, 0, sizeof(stSlot));
  stSlot.i64ConvID = 101;
  bf_chat__copy_str(stSlot.acSlotKey, sizeof(stSlot.acSlotKey), "goal");
  stSlot.u8TrustRing = BF_STATE_RING_U;
  bf_chat__copy_str(stSlot.acContent, sizeof(stSlot.acContent), "Old goal v1");
  stSlot.i64UpdatedSeq = 1;
  CHECK_EQ(bf_chat_state_slot_upsert_db(pstDb, &stSlot), DM_OK);

  /* Overwrite same slot_key in place */
  bf_chat__copy_str(stSlot.acContent, sizeof(stSlot.acContent), "Final goal v2");
  stSlot.i64UpdatedSeq = 5;
  CHECK_EQ(bf_chat_state_slot_upsert_db(pstDb, &stSlot), DM_OK);

  bf_chat__copy_str(stSlot.acSlotKey, sizeof(stSlot.acSlotKey), "redlines");
  bf_chat__copy_str(stSlot.acContent, sizeof(stSlot.acContent), "Never touch libdm");
  stSlot.i64UpdatedSeq = 6;
  CHECK_EQ(bf_chat_state_slot_upsert_db(pstDb, &stSlot), DM_OK);

  bf_chat__copy_str(stSlot.acSlotKey, sizeof(stSlot.acSlotKey), "checkpoint");
  stSlot.u8TrustRing = BF_STATE_RING_T;
  bf_chat__copy_str(stSlot.acContent, sizeof(stSlot.acContent), "branch=proj/t2-2a");
  stSlot.i64UpdatedSeq = 7;
  CHECK_EQ(bf_chat_state_slot_upsert_db(pstDb, &stSlot), DM_OK);

  CHECK_EQ(bf_chat_state_slot_load_capsule_db(pstDb, 101, acCapsule, sizeof(acCapsule), &uCapLen),
           DM_OK);
  CHECK(uCapLen > 0u);
  CHECK(uCapLen <= BF_STATE_CAPSULE_MAX_BYTES);
  CHECK(NULL != strstr(acCapsule, "Final goal v2"));
  CHECK(NULL == strstr(acCapsule, "Old goal v1"));
  CHECK(NULL != strstr(acCapsule, "[U:redlines] Never touch libdm"));
  CHECK(NULL != strstr(acCapsule, "[T:checkpoint] branch=proj/t2-2a"));
  dm_set_init_phase(DM_FALSE);

  /* 2. Persist and read last_seen_conv_seq per (bot_id, device_id, vendor) */
  memset(&stRef, 0, sizeof(stRef));
  stRef.i64BotID = 77;
  bf_chat__copy_str(stRef.acDeviceID, sizeof(stRef.acDeviceID), "dev_mac_a");
  bf_chat__copy_str(stRef.acVendor, sizeof(stRef.acVendor), "agy");
  bf_chat__copy_str(stRef.acNativeSessID, sizeof(stRef.acNativeSessID), "agy_sess_77");
  stRef.i64LastSeenConvSeq = 12;

  memset(&stWait, 0, sizeof(stWait));
  CHECK_EQ(bf_chat_session_upsert(&stRef, on_rc_done, &stWait), DM_OK);
  dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  CHECK_EQ(stWait.bDone, DM_TRUE);
  CHECK_EQ(stWait.iRc, DM_OK);

  /* Advance monotonic last_seen_conv_seq 12 -> 25, then ignore stale 18 */
  memset(&stWait, 0, sizeof(stWait));
  CHECK_EQ(bf_chat_session_update_seen_seq(77, "dev_mac_a", "agy", 25, on_rc_done, &stWait), DM_OK);
  dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  CHECK_EQ(stWait.iRc, DM_OK);

  memset(&stWait, 0, sizeof(stWait));
  CHECK_EQ(bf_chat_session_update_seen_seq(77, "dev_mac_a", "agy", 18, on_rc_done, &stWait), DM_OK);
  dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  CHECK_EQ(stWait.iRc, DM_OK);

  memset(&stWait, 0, sizeof(stWait));
  CHECK_EQ(bf_chat_session_find(77, 101, "dev_mac_a", "agy", on_find_done, &stWait), DM_OK);
  dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  CHECK_EQ(stWait.bFound, DM_TRUE);
  CHECK_EQ(stWait.stRef.i64LastSeenConvSeq, 25);

  bf_biz_chat_fini();
  dm_db_close();
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  printf("  [PASS] test_sqlite_state_slot_and_seen_seq\n");
  return 0;
}

static int test_guard_boundary_prompt_zones_wiring(void)
{
  bf_acp_slot_st stSlot;
  bf_acp_prompt_req_st stReq;
  char *pcOut = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;

  memset(&stSlot, 0, sizeof(stSlot));
  stSlot.bUsed = DM_TRUE;
  stSlot.i64BotID = 88;
  stSlot.i64ConvID = 202;
  stSlot.bL1MemInjected = DM_TRUE;
  stSlot.i64LastChannelConvID = 202;
  (void)snprintf(stSlot.acLastChannelKind, sizeof(stSlot.acLastChannelKind), "dm_human");
  (void)snprintf(stSlot.acDeviceID, sizeof(stSlot.acDeviceID), "dev_mac");
  (void)snprintf(stSlot.acVendor, sizeof(stSlot.acVendor), "agy");
  (void)snprintf(stSlot.acNativeSessID, sizeof(stSlot.acNativeSessID), "sess_same_1");
  stSlot.i64LastCommittedConvSeq = 10;

  /* 1. Same-session turn with NO away gap -> STRICT 0 bytes injected (Prompt Cache preserved!) */
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64TurnID = 501;
  stReq.i64ConvID = 202;
  stReq.i64BotID = 88;
  stReq.pcConvKindOpt = "dm_human";
  stReq.bBoundarySessionKnown = DM_TRUE;
  stReq.bBoundarySessionFound = DM_TRUE;
  stReq.i64LastSeenConvSeq = 10;
  stReq.i64LatestConvSeq = 10;
  stReq.pcStateCapsuleOpt = "[STATE_CAPSULE]\n- [U:redlines] 0B cache test\n";
  stReq.pcAwayDeltaOpt = "- [U#10 user]: must NOT inject on same session\n";

  CHECK_EQ(bf_acp__guard_build_prompt_zones(&stSlot, &stReq, 88, 202, &pcOut, &uLen, &uCap), DM_OK);
  CHECK_EQ(uLen, 0u);
  CHECK((NULL != pcOut) && ('\0' == pcOut[0]));
  dm_free_tag(pcOut);
  pcOut = NULL;
  uLen = 0u;
  uCap = 0u;

  /* 2. Switch-back / away-gap (seq 11..15) -> injects [HANDOFF_BOUNDARY] + [STATE_CAPSULE] +
   * [AWAY_DELTA] */
  stReq.i64LastSeenConvSeq = 10;
  stReq.i64LatestConvSeq = 15;
  stReq.pcAwayDeltaOpt = "- [U#11 user]: away decision while on codex\n";

  CHECK_EQ(bf_acp__guard_build_prompt_zones(&stSlot, &stReq, 88, 202, &pcOut, &uLen, &uCap), DM_OK);
  CHECK(uLen > 0u);
  CHECK(NULL != pcOut);
  CHECK(NULL != strstr(pcOut, "[HANDOFF_BOUNDARY kind=switch_back seq=11..15]"));
  CHECK(NULL != strstr(pcOut, "[STATE_CAPSULE]"));
  CHECK(NULL != strstr(pcOut, "away decision while on codex"));
  dm_free_tag(pcOut);
  pcOut = NULL;
  uLen = 0u;
  uCap = 0u;

  /* 3. Subsequent turn on same session now caught up at seq 15 -> STRICT 0 bytes again */
  stReq.i64LastSeenConvSeq = 0; /* uses slot's updated i64LastCommittedConvSeq == 15 */
  stReq.i64LatestConvSeq = 15;
  CHECK_EQ(bf_acp__guard_build_prompt_zones(&stSlot, &stReq, 88, 202, &pcOut, &uLen, &uCap), DM_OK);
  CHECK_EQ(uLen, 0u);
  dm_free_tag(pcOut);
  pcOut = NULL;
  uLen = 0u;
  uCap = 0u;

  /* 4. First arrival on new (device, vendor) with prior conv history -> injects first_arrival */
  stReq.bBoundarySessionKnown = DM_TRUE;
  stReq.bBoundarySessionFound = DM_FALSE;
  stReq.i64LastSeenConvSeq = 0;
  stReq.i64LatestConvSeq = 20;
  stReq.pcAwayDeltaOpt = "- [U#20 user]: cold arrival summary\n";

  CHECK_EQ(bf_acp__guard_build_prompt_zones(&stSlot, &stReq, 88, 202, &pcOut, &uLen, &uCap), DM_OK);
  CHECK(uLen > 0u);
  CHECK(NULL != strstr(pcOut, "[HANDOFF_BOUNDARY kind=first_arrival latest=20]"));
  CHECK(NULL != strstr(pcOut, "cold arrival summary"));
  dm_free_tag(pcOut);

  printf("  [PASS] test_guard_boundary_prompt_zones_wiring\n");
  return 0;
}

int main(void)
{
  size_t uLeaked = 0u;
  int iRc = 0;

  dm_mem_tag_init();

  if (0 == iRc)
    iRc = test_boundary_only_composer_invariants();
  if (0 == iRc)
    iRc = test_trust_ring_uta_delta_budget();
  if (0 == iRc)
    iRc = test_sqlite_state_slot_and_seen_seq();
  if (0 == iRc)
    iRc = test_guard_boundary_prompt_zones_wiring();

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", uLeaked);
    return 1;
  }
  if (0 == iRc)
  {
    printf("[PASS] test_bf690_memkernel_handoff (all tests passed, 0B leaked)\n");
  }
  return iRc;
}
