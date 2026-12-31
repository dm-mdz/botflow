/**
 ******************************************************************************
 * @file    test_bf833_ws_hello_replay.c
 * @brief   BF-833 Real-Core T1 Wire Test Suite (10 Cases, 0 Fake Stubs, 0B Leak):
 *          - T1: 2 WS subscribers + stream interleaving (global seq + seq=0 stream)
 *          - T2: Cold first dm.hello (omitted / empty boot_id) -> 0 replay
 *          - T3: Known same-boot cursor=0 w/ pending=1 -> replay seq=1 post-ack
 *          - T4: Same-boot 1->4 ordered replay incl. TOPIC_DEV sync_applied
 *          - T5: Mid-replay disconnect (DM_IO) clean abort + reconnect resume
 *          - T6: Exact 2048 pending boundary (0->2048 & 1->2049) replays all
 *          - T7: Exact 2049 pending boundary (0->2049 & 1->2050) -> need_snapshot
 *          - T8: Future / skewed cursor (> server_push_seq) -> need_snapshot
 *          - T9: Changed boot_id / host -> need_snapshot
 *          - T10: Post-ack replay gap race -> ONE canonical REPLAY_GAP envelope
 ******************************************************************************
 */

#include <dm.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include "../../common/bf_test_db_fixture.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"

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

typedef struct ws_cap
{
  uint32 u32TotalFrames;
  uint32 u32AckCount;
  uint32 u32PushCount;
  uint32 u32RelCount;
  uint32 u32StreamCount;
  uint32 u32GapCount;
  bool_t bLastClosed;
  bool_t bOrderOk;
  uint64 u64FirstRelSeq;
  uint64 u64LastRelSeq;
  uint64 au64RelSeqs[16];
  uint16 au16RelTopics[16];
  char acAckJson[1024];
  char acGapJson[512];
  char acRelPayloads[8][256];
  /* Optional T10 hook: emit N reliable events right when dm.hello ack is delivered */
  uint32 u32BurstOnAck;
  bool_t bInBurst;
} ws_cap_st;

static void drain_loop_nowait(void)
{
  int i = 0;
  for (i = 0; i < 32; i++)
  {
    if (0 == dm_run(dm_default_loop(), DM_RUN_NOWAIT))
      break;
  }
}

static void on_ws_cap_frame(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcFrame,
                            dm_in size_t uLen, dm_in bool_t bClosed, dm_io void *pvUser)
{
  ws_cap_st *pstCap = (ws_cap_st *)pvUser;
  dm_json_doc_t *pstD = NULL;
  const dm_json_val_t *pstR = NULL;
  (void)u64ConnID;

  if ((NULL == pstCap) || (NULL == pcFrame) || (0u == uLen))
    return;
  if (DM_TRUE == pstCap->bInBurst)
    return;

  pstCap->u32TotalFrames++;
  pstCap->bLastClosed = bClosed;

  pstD = dm_json_read(pcFrame, uLen, 4096u, NULL);
  if (NULL == pstD)
    return;
  pstR = dm_json_doc_root(pstD);

  if (1u == dm_json_u64(pstR, "/link_id", 0u))
  {
    size_t uCopy =
        (uLen < (sizeof(pstCap->acAckJson) - 1u)) ? uLen : (sizeof(pstCap->acAckJson) - 1u);
    memcpy(pstCap->acAckJson, pcFrame, uCopy);
    pstCap->acAckJson[uCopy] = '\0';
    pstCap->u32AckCount++;
    dm_json_doc_free(pstD);

    if (pstCap->u32BurstOnAck > 0u)
    {
      uint32 u32I = 0u;
      uint32 u32N = pstCap->u32BurstOnAck;
      pstCap->u32BurstOnAck = 0u;
      pstCap->bInBurst = DM_TRUE;
      for (u32I = 0u; u32I < u32N; u32I++)
      {
        char acMsg[64];
        int iN = snprintf(acMsg, sizeof(acMsg), "{\"burst\":%u}", (unsigned)u32I);
        (void)push_emit(BF_TOPIC_MSG, "burst", acMsg, (uint32)iN);
      }
      pstCap->bInBurst = DM_FALSE;
    }
    return;
  }

  if (DM_TRUE == dm_json_bool(pstR, "/gap", DM_FALSE))
  {
    size_t uCopy =
        (uLen < (sizeof(pstCap->acGapJson) - 1u)) ? uLen : (sizeof(pstCap->acGapJson) - 1u);
    memcpy(pstCap->acGapJson, pcFrame, uCopy);
    pstCap->acGapJson[uCopy] = '\0';
    pstCap->u32GapCount++;
    dm_json_doc_free(pstD);
    return;
  }

  if (dm_json_u64(pstR, "/topic", 0u) > 0u)
  {
    uint16 u16Topic = (uint16)dm_json_u64(pstR, "/topic", 0u);
    uint64 u64Seq = dm_json_u64(pstR, "/seq", 0u);
    pstCap->u32PushCount++;
    if ((BF_TOPIC_TURN_STREAM == u16Topic) || (BF_TOPIC_TERM_STREAM == u16Topic))
    {
      if (0u != u64Seq)
        pstCap->bOrderOk = DM_FALSE;
      pstCap->u32StreamCount++;
    }
    else
    {
      if (0u == pstCap->u32RelCount)
        pstCap->u64FirstRelSeq = u64Seq;
      else if (u64Seq != (pstCap->u64LastRelSeq + 1u))
        pstCap->bOrderOk = DM_FALSE;
      pstCap->u64LastRelSeq = u64Seq;
      if (pstCap->u32RelCount < 16u)
      {
        pstCap->au64RelSeqs[pstCap->u32RelCount] = u64Seq;
        pstCap->au16RelTopics[pstCap->u32RelCount] = u16Topic;
      }
      if (pstCap->u32RelCount < 8u)
      {
        size_t uCopy = (uLen < (sizeof(pstCap->acRelPayloads[0]) - 1u))
                           ? uLen
                           : (sizeof(pstCap->acRelPayloads[0]) - 1u);
        memcpy(pstCap->acRelPayloads[pstCap->u32RelCount], pcFrame, uCopy);
        pstCap->acRelPayloads[pstCap->u32RelCount][uCopy] = '\0';
      }
      pstCap->u32RelCount++;
    }
  }
  dm_json_doc_free(pstD);
}

static void init_cap(dm_out ws_cap_st *pstCap)
{
  memset(pstCap, 0, sizeof(*pstCap));
  pstCap->bOrderOk = DM_TRUE;
}

static int setup_core(dm_out bf_test_db_fixture_st *pstFix, dm_in const char *pcName)
{
  bf_api_local_rpc_opt_st stOpt;
  ASSERT_EQ(bf_test_db_fixture_open_ex(pstFix, pcName, "bf833.db", DM_TRUE), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_sync_init(NULL), DM_OK);
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = "dev_bf833_test";
  stOpt.pcDataDir = pstFix->acDir;
  ASSERT_EQ(bf_api_local_rpc_init(&stOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);
  return 0;
}

static void teardown_core(dm_io bf_test_db_fixture_st *pstFix)
{
  bf_api_local_rpc_fini();
  drain_loop_nowait();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  bf_test_db_fixture_close(pstFix);
  drain_loop_nowait();
}

static void send_ws_hello(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcBootOpt,
                          dm_in uint64 u64LastSeq, dm_io ws_cap_st *pstCap)
{
  uint8 au8Buf[512];
  int iN = 0;
  if (NULL == pcBootOpt)
  {
    iN = snprintf((char *)au8Buf, sizeof(au8Buf),
                  "{\"id\":1,\"method\":\"dm.hello\",\"params\":{\"role\":\"ui\","
                  "\"last_push_seq\":%llu}}",
                  (unsigned long long)u64LastSeq);
  }
  else
  {
    iN = snprintf((char *)au8Buf, sizeof(au8Buf),
                  "{\"id\":1,\"method\":\"dm.hello\",\"params\":{\"role\":\"ui\","
                  "\"boot_id\":\"%s\",\"last_push_seq\":%llu}}",
                  pcBootOpt, (unsigned long long)u64LastSeq);
  }
  bf__rpc_handle_ws_msg(u64ConnID, DM_FALSE, au8Buf, (uint32)iN, on_ws_cap_frame, pstCap);
}

static int assert_hello_ack(dm_in const ws_cap_st *pstCap, dm_in bool_t bExpNeedSnap,
                            dm_in uint64 u64ExpReplayed, dm_in uint64 u64ExpServerSeq)
{
  dm_json_doc_t *pstD = NULL;
  const dm_json_val_t *pstR = NULL;
  ASSERT_EQ(pstCap->u32AckCount, 1u);
  ASSERT_EQ(pstCap->bLastClosed, DM_FALSE);
  pstD = dm_json_read(pstCap->acAckJson, strlen(pstCap->acAckJson), 4096u, NULL);
  ASSERT_TRUE(NULL != pstD);
  pstR = dm_json_doc_root(pstD);
  ASSERT_EQ(dm_json_bool(pstR, "/ok", DM_FALSE), DM_TRUE);
  ASSERT_EQ(dm_json_bool(pstR, "/result/ok", DM_FALSE), DM_TRUE);
  ASSERT_EQ(dm_json_bool(pstR, "/result/need_snapshot", !bExpNeedSnap), bExpNeedSnap);
  ASSERT_EQ(dm_json_u64(pstR, "/result/replayed", 999999u), u64ExpReplayed);
  ASSERT_EQ(dm_json_u64(pstR, "/result/server_push_seq", 999999u), u64ExpServerSeq);
  dm_json_doc_free(pstD);
  return 0;
}

static int emit_reliable_n(dm_in uint32 u32Count, dm_in uint16 u16Topic)
{
  uint32 u32I = 0u;
  char acBuf[64];
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    int iN = snprintf(acBuf, sizeof(acBuf), "{\"n\":%u}", (unsigned)u32I);
    ASSERT_TRUE(iN > 0);
    ASSERT_EQ(push_emit(u16Topic, "ev", acBuf, (uint32)iN), DM_OK);
  }
  return 0;
}

/* T1: 2 authed subscribers + 5 TURN_STREAM (+ TERM_STREAM) interleaved w/ 2 reliable frames */
static int t1_two_subscribers_and_stream_interleaving(void)
{
  bf_test_db_fixture_st stFix;
  ws_cap_st stA, stB;
  int iRc = 0;

  if (0 != setup_core(&stFix, "bf833_t1"))
    return 1;
  init_cap(&stA);
  init_cap(&stB);
  send_ws_hello(0x8330001ULL, NULL, 0u, &stA);
  send_ws_hello(0x8330002ULL, NULL, 0u, &stB);
  ASSERT_EQ(assert_hello_ack(&stA, DM_FALSE, 0u, 0u), 0);
  ASSERT_EQ(assert_hello_ack(&stB, DM_FALSE, 0u, 0u), 0);

  ASSERT_EQ(push_emit(BF_TOPIC_MSG, "m1", "{\"ev\":\"r1\"}", 11u), DM_OK);
  ASSERT_EQ(push_emit(BF_TOPIC_TURN_STREAM, "s1", "{\"d\":1}", 7u), DM_OK);
  ASSERT_EQ(push_emit(BF_TOPIC_TURN_STREAM, "s2", "{\"d\":2}", 7u), DM_OK);
  ASSERT_EQ(push_emit(BF_TOPIC_TURN_STREAM, "s3", "{\"d\":3}", 7u), DM_OK);
  ASSERT_EQ(push_emit(BF_TOPIC_DEV, "d2", "{\"ev\":\"r2\"}", 11u), DM_OK);
  ASSERT_EQ(push_emit(BF_TOPIC_TURN_STREAM, "s4", "{\"d\":4}", 7u), DM_OK);
  ASSERT_EQ(push_emit(BF_TOPIC_TURN_STREAM, "s5", "{\"d\":5}", 7u), DM_OK);
  ASSERT_EQ(push_emit(BF_TOPIC_TERM_STREAM, "t1", "{\"t\":1}", 7u), DM_OK);

  ASSERT_EQ(push_get_global_seq(), 2u);
  ASSERT_EQ(push_get_current_emit_seq(), 0u);
  ASSERT_EQ(stA.bOrderOk, DM_TRUE);
  ASSERT_EQ(stB.bOrderOk, DM_TRUE);
  ASSERT_EQ(stA.u32RelCount, 2u);
  ASSERT_EQ(stB.u32RelCount, 2u);
  ASSERT_EQ(stA.au64RelSeqs[0], 1u);
  ASSERT_EQ(stA.au64RelSeqs[1], 2u);
  ASSERT_EQ(stB.au64RelSeqs[0], 1u);
  ASSERT_EQ(stB.au64RelSeqs[1], 2u);
  ASSERT_EQ(stA.u32StreamCount, 6u);
  ASSERT_EQ(stB.u32StreamCount, 6u);

  bf__rpc_handle_ws_close(0x8330001ULL);
  bf__rpc_handle_ws_close(0x8330002ULL);
  teardown_core(&stFix);
  printf("  [PASS] T1: two subscribers identical seq=1,2 & stream seq=0\n");
  return iRc;
}

/* T2: Cold first hello (omitted boot_id or empty "") -> need_snapshot=false, replayed=0 */
static int t2_cold_first_hello_omitted_boot_no_replay(void)
{
  bf_test_db_fixture_st stFix;
  ws_cap_st stA, stB;

  if (0 != setup_core(&stFix, "bf833_t2"))
    return 1;
  ASSERT_EQ(emit_reliable_n(2u, BF_TOPIC_MSG), 0);

  init_cap(&stA);
  send_ws_hello(0x8330011ULL, NULL, 0u, &stA);
  ASSERT_EQ(assert_hello_ack(&stA, DM_FALSE, 0u, 2u), 0);
  ASSERT_EQ(stA.u32RelCount, 0u);
  ASSERT_EQ(stA.u32TotalFrames, 1u);

  init_cap(&stB);
  send_ws_hello(0x8330012ULL, "", 1u, &stB);
  ASSERT_EQ(assert_hello_ack(&stB, DM_FALSE, 0u, 2u), 0);
  ASSERT_EQ(stB.u32RelCount, 0u);
  ASSERT_EQ(stB.u32TotalFrames, 1u);

  bf__rpc_handle_ws_close(0x8330011ULL);
  bf__rpc_handle_ws_close(0x8330012ULL);
  teardown_core(&stFix);
  printf("  [PASS] T2: cold first hello (omitted/empty boot_id) -> 0 replay\n");
  return 0;
}

/* T3: Known same-boot cursor=0 with pending=1 -> need_snapshot=false, replayed=1, frame seq=1 */
static int t3_known_same_boot_cursor_zero_replays_pending(void)
{
  bf_test_db_fixture_st stFix;
  ws_cap_st stCap;

  if (0 != setup_core(&stFix, "bf833_t3"))
    return 1;
  ASSERT_EQ(push_emit(BF_TOPIC_MSG, "m1", "{\"ev\":\"cursor0_ev1\"}", 20u), DM_OK);
  ASSERT_EQ(push_get_global_seq(), 1u);

  init_cap(&stCap);
  send_ws_hello(0x8330021ULL, g_stLocalRpc.acBootID, 0u, &stCap);
  ASSERT_EQ(assert_hello_ack(&stCap, DM_FALSE, 1u, 1u), 0);
  ASSERT_EQ(stCap.bOrderOk, DM_TRUE);
  ASSERT_EQ(stCap.u32RelCount, 1u);
  ASSERT_EQ(stCap.au64RelSeqs[0], 1u);
  ASSERT_EQ(stCap.au16RelTopics[0], BF_TOPIC_MSG);
  ASSERT_TRUE(NULL != strstr(stCap.acRelPayloads[0], "cursor0_ev1"));

  bf__rpc_handle_ws_close(0x8330021ULL);
  teardown_core(&stFix);
  printf("  [PASS] T3: known same-boot cursor=0 pending=1 -> replayed=1 seq=1 post-ack\n");
  return 0;
}

/* T4: Same-boot disconnect at seq=1, emit 2,3(TOPIC_DEV sync_applied),4 -> ordered replay 2,3,4 */
static int t4_same_boot_1_to_4_ordered_replay(void)
{
  bf_test_db_fixture_st stFix;
  ws_cap_st stC1, stC2;

  if (0 != setup_core(&stFix, "bf833_t4"))
    return 1;
  init_cap(&stC1);
  send_ws_hello(0x8330031ULL, NULL, 0u, &stC1);
  ASSERT_EQ(push_emit(BF_TOPIC_MSG, "m1", "{\"n\":1}", 7u), DM_OK);
  ASSERT_EQ(stC1.u64LastRelSeq, 1u);
  bf__rpc_handle_ws_close(0x8330031ULL);

  ASSERT_EQ(push_emit(BF_TOPIC_MSG, "m2", "{\"n\":2}", 7u), DM_OK);
  ASSERT_EQ(push_emit(BF_TOPIC_DEV, "sync", "{\"event\":\"sync_applied\"}", 24u), DM_OK);
  ASSERT_EQ(push_emit(BF_TOPIC_BOT, "b4", "{\"n\":4}", 7u), DM_OK);

  init_cap(&stC2);
  send_ws_hello(0x8330032ULL, g_stLocalRpc.acBootID, 1u, &stC2);
  ASSERT_EQ(assert_hello_ack(&stC2, DM_FALSE, 3u, 4u), 0);
  ASSERT_EQ(stC2.bOrderOk, DM_TRUE);
  ASSERT_EQ(stC2.u32RelCount, 3u);
  ASSERT_EQ(stC2.au64RelSeqs[0], 2u);
  ASSERT_EQ(stC2.au64RelSeqs[1], 3u);
  ASSERT_EQ(stC2.au64RelSeqs[2], 4u);
  ASSERT_EQ(stC2.au16RelTopics[1], BF_TOPIC_DEV);
  ASSERT_TRUE(NULL != strstr(stC2.acRelPayloads[1], "sync_applied"));

  bf__rpc_handle_ws_close(0x8330032ULL);
  teardown_core(&stFix);
  printf("  [PASS] T4: same-boot 1->4 ordered replay incl. TOPIC_DEV sync_applied\n");
  return 0;
}

typedef struct fail2_hook_ctx
{
  uint32 u32Calls;
  uint32 u32FailAtCall;
} fail2_hook_ctx_st;

static int on_fail2_push_hook(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                              dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  fail2_hook_ctx_st *pstF = (fail2_hook_ctx_st *)pvUser;
  pstF->u32Calls++;
  if (pstF->u32Calls == pstF->u32FailAtCall)
  {
    bf__rpc_handle_ws_close(u64ConnID);
    return DM_IO;
  }
  return bf__rpc_push_send_ws(u64ConnID, u16TopicID, pvJson, u32Len, NULL);
}

/* T5: Mid-replay pfSend returning DM_IO aborts cleanly (0 UAF/0B leak) & reconnect resumes */
static int t5_mid_replay_disconnect_clean_abort(void)
{
  bf_test_db_fixture_st stFix;
  ws_cap_st stC1, stC2;
  fail2_hook_ctx_st stFail;
  bf_svc_push_hooks_st stH;

  if (0 != setup_core(&stFix, "bf833_t5"))
    return 1;
  ASSERT_EQ(emit_reliable_n(4u, BF_TOPIC_MSG), 0);

  memset(&stFail, 0, sizeof(stFail));
  stFail.u32FailAtCall = 2u;
  memset(&stH, 0, sizeof(stH));
  stH.pfSend = on_fail2_push_hook;
  stH.pvUser = &stFail;
  ASSERT_EQ(bf_svc_push_register_hooks(&stH), DM_OK);

  init_cap(&stC1);
  send_ws_hello(0x8330041ULL, g_stLocalRpc.acBootID, 1u, &stC1);
  ASSERT_EQ(assert_hello_ack(&stC1, DM_FALSE, 3u, 4u), 0);
  ASSERT_EQ(stFail.u32Calls, 2u);
  ASSERT_EQ(stC1.u32RelCount, 1u);
  ASSERT_EQ(stC1.au64RelSeqs[0], 2u);
  ASSERT_EQ(push_get_current_emit_seq(), 0u);

  stH.pfSend = bf__rpc_push_send_ws;
  stH.pvUser = NULL;
  ASSERT_EQ(bf_svc_push_register_hooks(&stH), DM_OK);

  init_cap(&stC2);
  send_ws_hello(0x8330042ULL, g_stLocalRpc.acBootID, 2u, &stC2);
  ASSERT_EQ(assert_hello_ack(&stC2, DM_FALSE, 2u, 4u), 0);
  ASSERT_EQ(stC2.bOrderOk, DM_TRUE);
  ASSERT_EQ(stC2.u32RelCount, 2u);
  ASSERT_EQ(stC2.au64RelSeqs[0], 3u);
  ASSERT_EQ(stC2.au64RelSeqs[1], 4u);

  bf__rpc_handle_ws_close(0x8330042ULL);
  teardown_core(&stFix);
  printf("  [PASS] T5: mid-replay DM_IO clean abort & reconnect resume 3,4\n");
  return 0;
}

/* T6: Exact 2048 pending boundary (0->2048 & 1->2049) replays all 2048 frames cleanly */
static int t6_exact_2048_pending_boundary_replays_all(void)
{
  bf_test_db_fixture_st stFix;
  ws_cap_st stA, stB;

  if (0 != setup_core(&stFix, "bf833_t6"))
    return 1;
  ASSERT_EQ(emit_reliable_n(2048u, BF_TOPIC_MSG), 0);

  init_cap(&stA);
  send_ws_hello(0x8330051ULL, g_stLocalRpc.acBootID, 0u, &stA);
  ASSERT_EQ(assert_hello_ack(&stA, DM_FALSE, 2048u, 2048u), 0);
  ASSERT_EQ(stA.bOrderOk, DM_TRUE);
  ASSERT_EQ(stA.u32RelCount, 2048u);
  ASSERT_EQ(stA.u64FirstRelSeq, 1u);
  ASSERT_EQ(stA.u64LastRelSeq, 2048u);
  bf__rpc_handle_ws_close(0x8330051ULL);

  ASSERT_EQ(emit_reliable_n(1u, BF_TOPIC_MSG), 0);
  init_cap(&stB);
  send_ws_hello(0x8330052ULL, g_stLocalRpc.acBootID, 1u, &stB);
  ASSERT_EQ(assert_hello_ack(&stB, DM_FALSE, 2048u, 2049u), 0);
  ASSERT_EQ(stB.bOrderOk, DM_TRUE);
  ASSERT_EQ(stB.u32RelCount, 2048u);
  ASSERT_EQ(stB.u64FirstRelSeq, 2u);
  ASSERT_EQ(stB.u64LastRelSeq, 2049u);
  bf__rpc_handle_ws_close(0x8330052ULL);

  teardown_core(&stFix);
  printf("  [PASS] T6: exact 2048 pending boundary (0->2048 & 1->2049) replays all\n");
  return 0;
}

/* T7: Exact 2049 pending boundary (0->2049 & 1->2050) -> need_snapshot=true, 0 replay */
static int t7_exact_2049_pending_boundary_triggers_snapshot(void)
{
  bf_test_db_fixture_st stFix;
  ws_cap_st stA, stB;

  if (0 != setup_core(&stFix, "bf833_t7"))
    return 1;
  ASSERT_EQ(emit_reliable_n(2049u, BF_TOPIC_MSG), 0);

  init_cap(&stA);
  send_ws_hello(0x8330061ULL, g_stLocalRpc.acBootID, 0u, &stA);
  ASSERT_EQ(assert_hello_ack(&stA, DM_TRUE, 0u, 2049u), 0);
  ASSERT_EQ(stA.u32RelCount, 0u);
  bf__rpc_handle_ws_close(0x8330061ULL);

  ASSERT_EQ(emit_reliable_n(1u, BF_TOPIC_MSG), 0);
  init_cap(&stB);
  send_ws_hello(0x8330062ULL, g_stLocalRpc.acBootID, 1u, &stB);
  ASSERT_EQ(assert_hello_ack(&stB, DM_TRUE, 0u, 2050u), 0);
  ASSERT_EQ(stB.u32RelCount, 0u);
  bf__rpc_handle_ws_close(0x8330062ULL);

  teardown_core(&stFix);
  printf("  [PASS] T7: exact 2049 pending boundary -> need_snapshot=true, 0 replay\n");
  return 0;
}

/* T8: Future / skewed cursor (> global_seq) -> need_snapshot=true, replayed=0 */
static int t8_future_skewed_cursor_triggers_snapshot(void)
{
  bf_test_db_fixture_st stFix;
  ws_cap_st stCap;

  if (0 != setup_core(&stFix, "bf833_t8"))
    return 1;
  ASSERT_EQ(emit_reliable_n(3u, BF_TOPIC_MSG), 0);

  init_cap(&stCap);
  send_ws_hello(0x8330071ULL, g_stLocalRpc.acBootID, 99999u, &stCap);
  ASSERT_EQ(assert_hello_ack(&stCap, DM_TRUE, 0u, 3u), 0);
  ASSERT_EQ(stCap.u32RelCount, 0u);

  bf__rpc_handle_ws_close(0x8330071ULL);
  teardown_core(&stFix);
  printf("  [PASS] T8: future skewed cursor -> need_snapshot=true, 0 replay\n");
  return 0;
}

/* T9: Changed boot_id / host -> need_snapshot=true, replayed=0 */
static int t9_changed_boot_or_host_triggers_snapshot(void)
{
  bf_test_db_fixture_st stFix;
  ws_cap_st stCap;

  if (0 != setup_core(&stFix, "bf833_t9"))
    return 1;
  ASSERT_EQ(emit_reliable_n(3u, BF_TOPIC_MSG), 0);

  init_cap(&stCap);
  send_ws_hello(0x8330081ULL, "other-boot-id", 1u, &stCap);
  ASSERT_EQ(assert_hello_ack(&stCap, DM_TRUE, 0u, 3u), 0);
  ASSERT_EQ(stCap.u32RelCount, 0u);

  bf__rpc_handle_ws_close(0x8330081ULL);
  teardown_core(&stFix);
  printf("  [PASS] T9: changed boot_id -> need_snapshot=true, 0 replay\n");
  return 0;
}

/* T10: Post-ack ring overflow emits ONE canonical REPLAY_GAP envelope */
static int t10_post_ack_replay_gap_emits_canonical_envelope(void)
{
  bf_test_db_fixture_st stFix;
  ws_cap_st stCap;
  dm_json_doc_t *pstD = NULL;
  const dm_json_val_t *pstR = NULL;

  if (0 != setup_core(&stFix, "bf833_t10"))
    return 1;
  ASSERT_EQ(emit_reliable_n(2u, BF_TOPIC_MSG), 0);

  init_cap(&stCap);
  stCap.u32BurstOnAck = 2049u;
  send_ws_hello(0x8330091ULL, g_stLocalRpc.acBootID, 1u, &stCap);
  ASSERT_EQ(assert_hello_ack(&stCap, DM_FALSE, 1u, 2u), 0);
  ASSERT_EQ(stCap.u32GapCount, 1u);

  pstD = dm_json_read(stCap.acGapJson, strlen(stCap.acGapJson), 4096u, NULL);
  ASSERT_TRUE(NULL != pstD);
  pstR = dm_json_doc_root(pstD);
  ASSERT_EQ(dm_json_u64(pstR, "/topic", 0u), (uint64)BF_TOPIC_BOT);
  ASSERT_EQ(dm_json_u64(pstR, "/seq", 999u), 0u);
  ASSERT_EQ(dm_json_bool(pstR, "/gap", DM_FALSE), DM_TRUE);
  ASSERT_EQ(strcmp(dm_json_str(pstR, "/event", ""), "REPLAY_GAP"), 0);
  ASSERT_EQ(dm_json_int(pstR, "/errorCode", 0), BF_PUSH_E_REPLAY_GAP);
  ASSERT_EQ(strcmp(dm_json_str(pstR, "/payload/event", ""), "REPLAY_GAP"), 0);
  ASSERT_EQ(strcmp(dm_json_str(pstR, "/payload/reason", ""), "post_ack_replay_gap"), 0);
  ASSERT_EQ(dm_json_bool(pstR, "/payload/need_snapshot", DM_FALSE), DM_TRUE);
  ASSERT_EQ(dm_json_u64(pstR, "/payload/server_push_seq", 0u), 2051u);
  dm_json_doc_free(pstD);

  bf__rpc_handle_ws_close(0x8330091ULL);
  teardown_core(&stFix);
  printf("  [PASS] T10: post-ack replay gap emits ONE canonical REPLAY_GAP envelope\n");
  return 0;
}

int main(void)
{
  size_t uLeak = 0u;

  dm_mem_tag_init();
  dm_set_loop_thread();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  printf("[test_bf833_ws_hello_replay] starting 10 T1 cases...\n");
  if (0 != t1_two_subscribers_and_stream_interleaving())
    return 1;
  if (0 != t2_cold_first_hello_omitted_boot_no_replay())
    return 1;
  if (0 != t3_known_same_boot_cursor_zero_replays_pending())
    return 1;
  if (0 != t4_same_boot_1_to_4_ordered_replay())
    return 1;
  if (0 != t5_mid_replay_disconnect_clean_abort())
    return 1;
  if (0 != t6_exact_2048_pending_boundary_replays_all())
    return 1;
  if (0 != t7_exact_2049_pending_boundary_triggers_snapshot())
    return 1;
  if (0 != t8_future_skewed_cursor_triggers_snapshot())
    return 1;
  if (0 != t9_changed_boot_or_host_triggers_snapshot())
    return 1;
  if (0 != t10_post_ack_replay_gap_emits_canonical_envelope())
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
  printf("[PASS] test_bf833_ws_hello_replay (10/10 T1 cases, leaked_bytes=0)\n");
  return 0;
}
