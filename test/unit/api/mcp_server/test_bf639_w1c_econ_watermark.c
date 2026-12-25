/**
 ******************************************************************************
 * @file    test_bf639_w1c_econ_watermark.c
 * @brief   BF-639 W1-C Unit Test #3 (P0-13):
 *          - Economic watermark caps min(pct, abs) for 1M/200k/128k windows
 *            across Worker (160k/200k/220k) and Director (100k/140k/160k);
 *          - Live slot zone transition + DB chat_session_ref.watermark_zone sync;
 *          - Turn-1 G2 min_turns=2 bypass when used >= abs handoff cap while
 *            retaining G1 (idle/pending approval), G3 (hourly), G4 (circuit).
 ******************************************************************************
 */

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/mem.h>

#include "api/agent_acp/bf_api_acp_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"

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

#define ASSERT_STR_EQ(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    if (0 != strcmp((a), (b)))                                                                     \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: '%s' != '%s'\n", __FILE__, __LINE__, (a), (b));               \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

static void on_close_noop(dm_io dm_handle_st *pstH)
{
  (void)pstH;
}

static void on_stop_t(dm_io dm_timer_st *pstT)
{
  (void)pstT;
  dm_stop(dm_default_loop());
}

static void run_loop_ms(dm_in uint32 u32Ms)
{
  dm_timer_st stT;
  (void)dm_timer_init(dm_default_loop(), &stT);
  (void)dm_timer_start(&stT, on_stop_t, u32Ms, 0u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  if (!dm_is_closing((dm_handle_st *)&stT))
    dm_close((dm_handle_st *)&stT, on_close_noop);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

typedef struct zone_probe
{
  int64 i64BotID;
  char acZone[32];
  int iCompactCount;
  bool_t bDone;
} zone_probe_st;

static void on_seed_done(dm_in int iRc, dm_io void *pvU)
{
  *(int *)pvU = iRc;
  dm_stop(dm_default_loop());
}

static int read_zone_db(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  zone_probe_st *pstP = (zone_probe_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(
      pstDb, "SELECT watermark_zone, compact_count FROM chat_session_ref WHERE bot_id=?1;", &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstS, 1, pstP->i64BotID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcZ = dm_db_col_text(pstS, 0);
      if (NULL != pcZ)
        bf_str_copy(pstP->acZone, sizeof(pstP->acZone), pcZ);
      pstP->iCompactCount = dm_db_col_int(pstS, 1);
    }
    dm_db_finalize(pstS);
  }
  return iRc;
}

static void on_probe_done(dm_in int iRc, dm_io void *pvU)
{
  zone_probe_st *pstP = (zone_probe_st *)pvU;
  (void)iRc;
  pstP->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static int query_db_zone_and_compact(dm_in int64 i64BotID, dm_out char *pcOut, dm_in size_t uCap,
                                     dm_out int *piCompactOut)
{
  zone_probe_st stP;
  uint32 u32I = 0u;
  memset(&stP, 0, sizeof(stP));
  stP.i64BotID = i64BotID;
  ASSERT_EQ(dm_db_submit(read_zone_db, on_probe_done, &stP), DM_OK);
  for (u32I = 0u; (DM_FALSE == stP.bDone) && (u32I < 50u); u32I++)
    run_loop_ms(10u);
  ASSERT_EQ(stP.bDone, DM_TRUE);
  if (NULL != pcOut)
    bf_str_copy(pcOut, uCap, stP.acZone);
  if (NULL != piCompactOut)
    *piCompactOut = stP.iCompactCount;
  return 0;
}

static int query_db_zone(dm_in int64 i64BotID, dm_out char *pcOut, dm_in size_t uCap)
{
  return query_db_zone_and_compact(i64BotID, pcOut, uCap, NULL);
}

static void on_trig_noop(dm_in int iRc, dm_in const bf_chat_handoff_trigger_out_st *pstO,
                         dm_io void *pvU)
{
  (void)iRc;
  (void)pstO;
  if (NULL != pvU)
    *(bool_t *)pvU = DM_TRUE;
  dm_stop(dm_default_loop());
}

int main(void)
{
  char acDir[256];
  char acDb[320];
  bf_biz_workspace_hooks_st stWsHooks;
  bf_api_acp_hooks_st stAcpHooks;
  bf_acp_slot_st stSlot;
  bf_acp_econ_caps_st stCaps;
  bf_chat_handoff_eval_in_st stEv;
  bf_chat_handoff_eval_out_st stOut;
  char acZone[32];
  size_t uLeak = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  (void)snprintf(acDir, sizeof(acDir), "/tmp/bf639_w1c_t3_%llu", (unsigned long long)dm_hrtime());
  (void)snprintf(acDb, sizeof(acDb), "%s/t3.db", acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);

  /* 1. BF-665 dao 0.2.1 caps matrix: 1M / 200k / 128k / unknown(0) across Worker & Director */
  memset(&stSlot, 0, sizeof(stSlot));
  stSlot.bIsManager = DM_FALSE;
  bf_acp__watermark_resolve_caps(&stSlot, 1000000ULL, &stCaps);
  ASSERT_EQ(stCaps.u64YellowTokens, 700000ULL);
  ASSERT_EQ(stCaps.u64HandoffTokens, 920000ULL);
  ASSERT_EQ(stCaps.u64RedTokens, 920000ULL);

  bf_acp__watermark_resolve_caps(&stSlot, 200000ULL, &stCaps);
  ASSERT_EQ(stCaps.u64YellowTokens, 140000ULL);
  ASSERT_EQ(stCaps.u64HandoffTokens, 184000ULL);
  ASSERT_EQ(stCaps.u64RedTokens, 184000ULL);

  bf_acp__watermark_resolve_caps(&stSlot, 128000ULL, &stCaps);
  ASSERT_EQ(stCaps.u64YellowTokens, 89600ULL);
  ASSERT_EQ(stCaps.u64HandoffTokens, 117760ULL);
  ASSERT_EQ(stCaps.u64RedTokens, 117760ULL);

  stSlot.bIsManager = DM_TRUE;
  bf_acp__watermark_resolve_caps(&stSlot, 1000000ULL, &stCaps);
  ASSERT_EQ(stCaps.u64YellowTokens, 700000ULL);
  ASSERT_EQ(stCaps.u64HandoffTokens, 920000ULL);
  ASSERT_EQ(stCaps.u64RedTokens, 920000ULL);

  bf_acp__watermark_resolve_caps(&stSlot, 0ULL, &stCaps);
  ASSERT_EQ(stCaps.u64YellowTokens, 400000ULL);
  ASSERT_EQ(stCaps.u64HandoffTokens, 520000ULL);
  ASSERT_EQ(stCaps.u64RedTokens, 520000ULL);

  /* 2. Live slot zone + DB chat_session_ref.watermark_zone sync (BF-665 dao dual-table) */
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_mac";
  stWsHooks.pcLocalOs = "mac";
  stWsHooks.pcBackupDir = acDir;
  ASSERT_EQ(bf_biz_workspace_init(&stWsHooks), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stAcpHooks, 0, sizeof(stAcpHooks));
  stAcpHooks.bDispatchToBiz = DM_TRUE;
  ASSERT_EQ(bf_api_acp_init(&stAcpHooks), DM_OK);

  {
    bf_chat_session_ref_st stRef;
    int iSeedRc = -1;
    memset(&stRef, 0, sizeof(stRef));
    stRef.i64BotID = 9001;
    stRef.i64ConvID = 1001;
    bf_str_copy(stRef.acDeviceID, sizeof(stRef.acDeviceID), "dev_mac");
    bf_str_copy(stRef.acVendor, sizeof(stRef.acVendor), "agy");
    bf_str_copy(stRef.acNativeSessID, sizeof(stRef.acNativeSessID), "sess_wm_1");
    ASSERT_EQ(bf_chat_session_upsert(&stRef, on_seed_done, &iSeedRc), DM_OK);
    for (uint32 u32W = 0u; (-1 == iSeedRc) && (u32W < 50u); u32W++)
      run_loop_ms(10u);
    ASSERT_EQ(iSeedRc, DM_OK);
  }

  memset(&stSlot, 0, sizeof(stSlot));
  stSlot.bUsed = DM_TRUE;
  stSlot.u32SlotID = 1u;
  stSlot.i64BotID = 9001;
  stSlot.i64ConvID = 1001;
  stSlot.bIsManager = DM_FALSE;

  /* 1M window at 200K..600K with compact_count=0..2 MUST stay GREEN */
  bf_acp__watermark_on_usage(&stSlot, 206583ULL, 1048576ULL, 19u);
  ASSERT_EQ(stSlot.u8WatermarkZone, 0u);
  bf_acp__watermark_on_usage(&stSlot, 600000ULL, 1000000ULL, 60u);
  ASSERT_EQ(stSlot.u8WatermarkZone, 0u);
  run_loop_ms(40u);
  ASSERT_EQ(query_db_zone(9001, acZone, sizeof(acZone)), 0);
  ASSERT_STR_EQ(acZone, "GREEN");

  /* >=70% enters YELLOW pre-sync only (never RED) */
  bf_acp__watermark_on_usage(&stSlot, 720000ULL, 1000000ULL, 72u);
  ASSERT_EQ(stSlot.u8WatermarkZone, 1u);
  run_loop_ms(40u);
  ASSERT_EQ(query_db_zone(9001, acZone, sizeof(acZone)), 0);
  ASSERT_STR_EQ(acZone, "YELLOW");

  /* Table 2 compact_count >= 5 mid-turn enters RED and syncs DB */
  stSlot.u32ActiveTurns = 1u;
  bf_acp__watermark_on_compaction_done(&stSlot, 40000ULL);
  bf_acp__watermark_on_compaction_done(&stSlot, 40000ULL);
  bf_acp__watermark_on_compaction_done(&stSlot, 40000ULL);
  bf_acp__watermark_on_compaction_done(&stSlot, 40000ULL);
  bf_acp__watermark_on_compaction_done(&stSlot, 40000ULL);
  ASSERT_EQ(stSlot.u32CompactCount, 5u);
  ASSERT_EQ(stSlot.u8WatermarkZone, 2u);
  run_loop_ms(40u);
  ASSERT_EQ(query_db_zone(9001, acZone, sizeof(acZone)), 0);
  ASSERT_STR_EQ(acZone, "RED");

  /* Director slot on 1M at 140K..600K (compact=0..2) also stays strictly GREEN */
  bf_acp__watermark_reset_slot(&stSlot);
  stSlot.bIsManager = DM_TRUE;
  bf_acp__watermark_on_usage(&stSlot, 140000ULL, 1048576ULL, 13u);
  ASSERT_EQ(stSlot.u8WatermarkZone, 0u);
  bf_acp__watermark_on_usage(&stSlot, 206583ULL, 1048576ULL, 19u);
  ASSERT_EQ(stSlot.u8WatermarkZone, 0u);
  bf_acp__watermark_on_usage(&stSlot, 600000ULL, 1000000ULL, 60u);
  ASSERT_EQ(stSlot.u8WatermarkZone, 0u);

  /* ACP compaction_update(status="completed"): i64ConvID>0 MUST persist compact_count==1 (no +2) */
  {
    bf_chat_session_ref_st stRef5;
    bf_chat_session_ref_st stRef6;
    int iSeedRc = -1;
    int iDbCompact = -1;
    bf_acp_slot_st *pstMgrSlot = &g_stAcpMgr.astSlots[0];
    bf_acp_update_ev_st stAcpEv;
    const char *pcCompDone =
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/"
        "update\",\"params\":{\"sessionId\":\"sess_wm_5\","
        "\"update\":{\"sessionUpdate\":\"compaction_update\",\"status\":\"completed\","
        "\"beforeTokens\":512000,\"afterTokens\":42000}}}";

    memset(&stRef5, 0, sizeof(stRef5));
    stRef5.i64BotID = 9005;
    stRef5.i64ConvID = 1005;
    bf_str_copy(stRef5.acDeviceID, sizeof(stRef5.acDeviceID), "dev_mac");
    bf_str_copy(stRef5.acVendor, sizeof(stRef5.acVendor), "agy");
    bf_str_copy(stRef5.acNativeSessID, sizeof(stRef5.acNativeSessID), "sess_wm_5");
    ASSERT_EQ(bf_chat_session_upsert(&stRef5, on_seed_done, &iSeedRc), DM_OK);
    for (uint32 u32W = 0u; (-1 == iSeedRc) && (u32W < 50u); u32W++)
      run_loop_ms(10u);
    ASSERT_EQ(iSeedRc, DM_OK);

    memset(pstMgrSlot, 0, sizeof(*pstMgrSlot));
    pstMgrSlot->bUsed = DM_TRUE;
    pstMgrSlot->u32SlotID = 1u;
    pstMgrSlot->eState = BF_ACP_ST_READY;
    pstMgrSlot->i64BotID = 9005;
    pstMgrSlot->i64ConvID = 1005;
    pstMgrSlot->u32RedPctStreak = 1u;
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcCompDone, strlen(pcCompDone), &stAcpEv), DM_OK);
    ASSERT_EQ(pstMgrSlot->u32CompactCount, 1u);
    ASSERT_EQ(pstMgrSlot->u32RedPctStreak, 0u);
    run_loop_ms(60u);
    ASSERT_EQ(query_db_zone_and_compact(9005, acZone, sizeof(acZone), &iDbCompact), 0);
    ASSERT_EQ(iDbCompact, 1);

    /* With compaction_start -> compaction_done (i64ConvID>0 & i64MsgID>0): DB MUST be +1 (total 2,
     * NOT 3) */
    {
      const char *pcCompStart =
          "{\"jsonrpc\":\"2.0\",\"method\":\"session/"
          "update\",\"params\":{\"sessionId\":\"sess_wm_5\","
          "\"update\":{\"sessionUpdate\":\"compaction_update\",\"phase\":\"start\","
          "\"beforeTokens\":520000}}}";
      ASSERT_EQ(bf_acp_decode_update_line(1u, pcCompStart, strlen(pcCompStart), &stAcpEv), DM_OK);
      run_loop_ms(60u);
      ASSERT_TRUE(pstMgrSlot->i64CompactionMsgID > 0);
      ASSERT_EQ(bf_acp_decode_update_line(1u, pcCompDone, strlen(pcCompDone), &stAcpEv), DM_OK);
      ASSERT_EQ(pstMgrSlot->u32CompactCount, 2u);
      run_loop_ms(60u);
      ASSERT_EQ(query_db_zone_and_compact(9005, acZone, sizeof(acZone), &iDbCompact), 0);
      ASSERT_EQ(iDbCompact, 2);
    }

    /* Fallback i64ConvID==0 path persists compact_count==1 via compact_sync */
    iSeedRc = -1;
    memset(&stRef6, 0, sizeof(stRef6));
    stRef6.i64BotID = 9006;
    stRef6.i64ConvID = 0;
    bf_str_copy(stRef6.acDeviceID, sizeof(stRef6.acDeviceID), "dev_mac");
    bf_str_copy(stRef6.acVendor, sizeof(stRef6.acVendor), "agy");
    bf_str_copy(stRef6.acNativeSessID, sizeof(stRef6.acNativeSessID), "sess_wm_6");
    ASSERT_EQ(bf_chat_session_upsert(&stRef6, on_seed_done, &iSeedRc), DM_OK);
    for (uint32 u32W = 0u; (-1 == iSeedRc) && (u32W < 50u); u32W++)
      run_loop_ms(10u);
    ASSERT_EQ(iSeedRc, DM_OK);

    memset(pstMgrSlot, 0, sizeof(*pstMgrSlot));
    pstMgrSlot->bUsed = DM_TRUE;
    pstMgrSlot->u32SlotID = 1u;
    pstMgrSlot->eState = BF_ACP_ST_READY;
    pstMgrSlot->i64BotID = 9006;
    pstMgrSlot->i64ConvID = 0;
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcCompDone, strlen(pcCompDone), &stAcpEv), DM_OK);
    ASSERT_EQ(pstMgrSlot->u32CompactCount, 1u);
    run_loop_ms(60u);
    ASSERT_EQ(query_db_zone_and_compact(9006, acZone, sizeof(acZone), &iDbCompact), 0);
    ASSERT_EQ(iDbCompact, 1);
    pstMgrSlot->bUsed = DM_FALSE;
  }

  /* BF-665 R2 P1-2 & P2-1: 64KB chunked incremental transcript probe + memory zone refresh */
  {
    char acLogsDir[512];
    char acTranscript[640];
    char acSavedAppData[512];
    const char *pcOldAppData = getenv("ANTIGRAVITY_APP_DATA_DIR");
    bool_t bHadOldAppData = DM_FALSE;
    FILE *pfT = NULL;
    uint32 u32Pad = 0u;
    bf_acp_slot_st stProbeSlot;

    acSavedAppData[0] = '\0';
    if ((NULL != pcOldAppData) && ('\0' != pcOldAppData[0]))
    {
      bf_str_copy(acSavedAppData, sizeof(acSavedAppData), pcOldAppData);
      bHadOldAppData = DM_TRUE;
    }
    (void)snprintf(acLogsDir, sizeof(acLogsDir), "%s/brain/sess_inc_1/.system_generated/logs",
                   acDir);
    ASSERT_EQ(dm_fs_mkdir_p(acLogsDir, 0700), DM_OK);
    (void)snprintf(acTranscript, sizeof(acTranscript), "%s/transcript.jsonl", acLogsDir);
    pfT = fopen(acTranscript, "wb");
    ASSERT_TRUE(NULL != pfT);
    /* Write >75KB single non-compaction line spanning >1 64KB chunk + 1 CHECKPOINT */
    fputs("{\"type\":\"PLANNER_RESPONSE\",\"text\":\"", pfT);
    for (u32Pad = 0u; u32Pad < 78000u; u32Pad++)
      fputc('a', pfT);
    fputs("\"}\n", pfT);
    fputs("{\"type\":\"CHECKPOINT\",\"status\":\"DONE\"}\n", pfT);
    fclose(pfT);
#ifdef _WIN32
    ASSERT_EQ(_putenv_s("ANTIGRAVITY_APP_DATA_DIR", acDir), 0);
#else
    ASSERT_EQ(setenv("ANTIGRAVITY_APP_DATA_DIR", acDir, 1), 0);
#endif

    memset(&stProbeSlot, 0, sizeof(stProbeSlot));
    stProbeSlot.bUsed = DM_TRUE;
    stProbeSlot.i64BotID = 9006;
    stProbeSlot.i64ConvID = 0;
    bf_str_copy(stProbeSlot.acVendor, sizeof(stProbeSlot.acVendor), "agy");
    bf_str_copy(stProbeSlot.acNativeSessID, sizeof(stProbeSlot.acNativeSessID), "sess_inc_1");
    bf_acp_probe_slot_compacts(&stProbeSlot);
    ASSERT_EQ(stProbeSlot.u32CompactCount, 1u);
    ASSERT_EQ(stProbeSlot.u8WatermarkZone, 0u);

    /* Unchanged file fast-path returns same count; appending 2 compact_boundary -> count=3 & YELLOW
     */
    ASSERT_EQ(bf_acp_probe_agy_compacts("agy", "sess_inc_1"), 1u);
    pfT = fopen(acTranscript, "ab");
    ASSERT_TRUE(NULL != pfT);
    fputs("{\"type\":\"compact_boundary\"}\n{\"type\":\"compact_boundary\"}\n", pfT);
    fclose(pfT);
    bf_acp_probe_slot_compacts(&stProbeSlot);
    ASSERT_EQ(stProbeSlot.u32CompactCount, 3u);
    ASSERT_EQ(stProbeSlot.u8WatermarkZone, 1u);
    run_loop_ms(40u);
    if (DM_TRUE == bHadOldAppData)
    {
#ifdef _WIN32
      (void)_putenv_s("ANTIGRAVITY_APP_DATA_DIR", acSavedAppData);
#else
      (void)setenv("ANTIGRAVITY_APP_DATA_DIR", acSavedAppData, 1);
#endif
    }
    else
    {
#ifdef _WIN32
      (void)_putenv_s("ANTIGRAVITY_APP_DATA_DIR", "");
#else
      (void)unsetenv("ANTIGRAVITY_APP_DATA_DIR");
#endif
    }
  }

  /* 3. bf_chat_handoff_evaluate: 1M 200K..600K green + unknown-window fallback + G1/G2/G4 guards */
  memset(&stEv, 0, sizeof(stEv));
  stEv.i64BotID = 9002;
  stEv.i64ConvID = 1002;
  stEv.bIsManager = DM_TRUE;
  stEv.u32ContextPct = 19u;
  stEv.u32CompactCount = 2u;
  stEv.u64UsedTokens = 206583ULL;
  stEv.u64ContextWindow = 1048576ULL;
  stEv.bIsIdleBoundary = DM_TRUE;
  stEv.i64NowMs = 1000000LL;
  ASSERT_EQ(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ(stOut.eOverallZone, BF_WM_ZONE_GREEN);
  ASSERT_EQ(stOut.eAction, BF_HANDOFF_ACT_NONE);
  ASSERT_STR_EQ(stOut.acReason, "green");

  stEv.u32ContextPct = 57u;
  stEv.u64UsedTokens = 600000ULL;
  ASSERT_EQ(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ(stOut.eOverallZone, BF_WM_ZONE_GREEN);
  ASSERT_EQ(stOut.eAction, BF_HANDOFF_ACT_NONE);

  /* Unknown context_window==0 fallback: 530K x 2 turns + G2 enforced until >=2 turns */
  memset(&stEv, 0, sizeof(stEv));
  stEv.i64BotID = 9003;
  stEv.i64ConvID = 1003;
  stEv.bIsManager = DM_TRUE;
  stEv.u64UsedTokens = 530000ULL;
  stEv.u64ContextWindow = 0ULL;
  stEv.bIsIdleBoundary = DM_TRUE;
  stEv.i64NowMs = 1000000LL;
  ASSERT_EQ(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ(stOut.eAction, BF_HANDOFF_ACT_PRE_COMPACT_SYNC_ADVISED);
  ASSERT_EQ(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ(stOut.eAction, BF_HANDOFF_ACT_BLOCKED_GUARD);
  ASSERT_STR_EQ(stOut.acGuardCode, "G2");

  bf_chat__handoff_on_turn_finished(9003, 1003, 400000ULL, 0ULL);
  bf_chat__handoff_on_turn_finished(9003, 1003, 530000ULL, 0ULL);
  ASSERT_EQ(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ(stOut.eOverallZone, BF_WM_ZONE_RED);
  ASSERT_EQ(stOut.eAction, BF_HANDOFF_ACT_AUTO_HANDOFF);
  ASSERT_STR_EQ(stOut.acReason, "mode_b_watermark");

  /* G1 still enforced when not idle or pending approval */
  stEv.bIsIdleBoundary = DM_FALSE;
  ASSERT_EQ(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ(stOut.eAction, BF_HANDOFF_ACT_BLOCKED_GUARD);
  ASSERT_STR_EQ(stOut.acGuardCode, "G1");

  stEv.bIsIdleBoundary = DM_TRUE;
  stEv.bHasPendingApproval = DM_TRUE;
  ASSERT_EQ(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ(stOut.eAction, BF_HANDOFF_ACT_BLOCKED_GUARD);
  ASSERT_STR_EQ(stOut.acGuardCode, "G1");

  /* G4 circuit breaker still enforced after 2 consecutive same-blocker handoffs */
  {
    int iH = 0;
    for (iH = 0; iH < 2; iH++)
    {
      bf_chat_handoff_trigger_in_st stTr;
      bool_t bDone = DM_FALSE;
      memset(&stTr, 0, sizeof(stTr));
      stTr.i64BotID = 9004;
      stTr.i64ConvID = 1004;
      stTr.bManual = DM_TRUE;
      stTr.pcBlockerFpOpt = "same_blocker_fp_x";
      stTr.pcSelfSummaryOpt = "handoff summary";
      ASSERT_EQ(bf_chat_handoff_trigger(&stTr, on_trig_noop, &bDone), DM_OK);
      run_loop_ms(40u);
    }
    memset(&stEv, 0, sizeof(stEv));
    stEv.i64BotID = 9004;
    stEv.i64ConvID = 1004;
    stEv.u32CompactCount = 5u;
    stEv.u64UsedTokens = 210000ULL;
    stEv.u64ContextWindow = 1000000ULL;
    stEv.bIsIdleBoundary = DM_TRUE;
    stEv.pcBlockerFpOpt = "same_blocker_fp_x";
    stEv.i64NowMs = bf_now_utc_ms() + 300000LL;
    ASSERT_EQ(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
    ASSERT_EQ(stOut.eAction, BF_HANDOFF_ACT_CIRCUIT_OPEN);
    ASSERT_STR_EQ(stOut.acGuardCode, "G4");
  }

  bf_api_acp_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  run_loop_ms(50u);
  {
    int iD = 0;
    for (iD = 0; iD < 8; iD++)
      (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[PASS] test_bf639_w1c_econ_watermark (0 bytes leaked)\n");
  return 0;
}
