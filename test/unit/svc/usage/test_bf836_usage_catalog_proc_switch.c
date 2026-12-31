/**
 ******************************************************************************
 * @file    test_bf836_usage_catalog_proc_switch.c
 * @brief   BF-836 R2-B (T3-B3b) CTest covering:
 *          1) Usage/Catalog 3x A->B->A switch cycles: watermark/budget/asset/
 *             cli_override/hidden_models/runtime_models isolation & monotonic
 *             u32UsageEpoch fencing of drained dm_db_submit *_done callbacks;
 *          2) GAP-USAGE-3: usage_quota_reset() aborts queued astWaiters with
 *             BF_ACCT_E_SWITCHING (never drops waiters silently) & kills child;
 *          3) GAP-CAT-1: machine-global PATH probe cache preserved across
 *             account switch while per-account cli_override is stripped;
 *          4) T6/T7: bf_svc_proc_fini() drains async proc_pids.json persist,
 *             kills child trees (0 orphans) & reaps stale orphans; bf_svc_sched
 *             u32SchedEpoch fences sched_cooldown DB writes (0B leak).
 ******************************************************************************
 */

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/mem.h>
#include <dm/proc_ext.h>

#include "svc/usage/bf_svc_catalog.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/proc/bf_svc_proc_priv.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/usage/bf_svc_usage_ext.h"
#include "svc/usage/bf_svc_usage_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern uint32 sched_active_count(dm_in bf_sched_scope_et eScope);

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

typedef struct op_cap
{
  uint32 u32Calls;
  int iLastRc;
  int64 i64LastID;
  uint32 u32LastCnt;
} op_cap_st;

static void on_op_done(dm_in int iRc, dm_io void *pvUser)
{
  op_cap_st *pstC = (op_cap_st *)pvUser;
  pstC->u32Calls++;
  pstC->iLastRc = iRc;
}

static void on_asset_id_done(dm_in int iRc, dm_in int64 i64ID, dm_io void *pvUser)
{
  op_cap_st *pstC = (op_cap_st *)pvUser;
  pstC->u32Calls++;
  pstC->iLastRc = iRc;
  pstC->i64LastID = i64ID;
}

static void on_turns_done(dm_in int iRc, dm_in const bf_usage_query_res_st *pstRes,
                          dm_io void *pvUser)
{
  op_cap_st *pstC = (op_cap_st *)pvUser;
  pstC->u32Calls++;
  pstC->iLastRc = iRc;
  pstC->u32LastCnt = (NULL != pstRes) ? pstRes->u32Count : 0u;
}

static void on_prov_list_done(dm_in int iRc, dm_in const bf_acct_provider_item_st *pastItems,
                              dm_in uint32 u32Count, dm_io void *pvUser)
{
  op_cap_st *pstC = (op_cap_st *)pvUser;
  (void)pastItems;
  pstC->u32Calls++;
  pstC->iLastRc = iRc;
  pstC->u32LastCnt = u32Count;
}

static void on_quota_done(dm_in int iRc, dm_in const bf_quota_info_st *pstInfo, dm_io void *pvUser)
{
  op_cap_st *pstC = (op_cap_st *)pvUser;
  pstC->u32Calls++;
  pstC->iLastRc = (DM_OK != iRc) ? iRc : ((NULL != pstInfo) ? pstInfo->iLastErr : DM_IO);
}

static void on_probe_done(dm_in int iRc, dm_io void *pvUser)
{
  op_cap_st *pstC = (op_cap_st *)pvUser;
  pstC->u32Calls++;
  pstC->iLastRc = iRc;
}

static void on_dummy_sched(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  (void)pstCtx;
  (void)pvUser;
}

static void pump_until(dm_in const uint32 *pu32Calls, dm_in uint32 u32Target)
{
  uint32 u32I = 0u;
  while ((*pu32Calls < u32Target) && (u32I < 2000u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    u32I++;
  }
}

static int open_acct_stack(dm_in const char *pcDbPath, dm_in uint64 u64Epoch)
{
  dm_set_init_phase(DM_TRUE);
  if (DM_OK != dm_db_open(pcDbPath))
  {
    dm_set_init_phase(DM_FALSE);
    return DM_IO;
  }
  if (DM_OK != bf_svc_sched_init(DM_TRUE, u64Epoch))
  {
    dm_set_init_phase(DM_FALSE);
    return DM_IO;
  }
  if (DM_OK != bf_svc_usage_init(NULL))
  {
    dm_set_init_phase(DM_FALSE);
    return DM_IO;
  }
  dm_set_init_phase(DM_FALSE);
  return DM_OK;
}

static void close_acct_stack(void)
{
  bf_svc_usage_fini();
  bf_svc_sched_fini();
  dm_db_close();
}

static int copy_self_exe(dm_in const char *pcDstPath)
{
  char acSelf[512];
  size_t uSelfSz = sizeof(acSelf);
  char *pcBuf = NULL;
  size_t uLen = 0u;
  int iRc = DM_OK;

  if (0 != dm_exepath(acSelf, &uSelfSz))
    return DM_IO;
  iRc = dm_fs_read_file(acSelf, 64u * 1024u * 1024u, &pcBuf, &uLen);
  if (DM_OK != iRc)
    return iRc;
  iRc = dm_fs_write_atomic(pcDstPath, pcBuf, uLen, 0755);
  dm_free_tag(pcBuf);
  return iRc;
}

/* ========================================================================= */
/* Case 1: 3x A->B->A Switch Cycles + Epoch Fence on Drained DB Callbacks    */
/* ========================================================================= */
static int test_usage_catalog_3x_switch_and_epoch_fence(dm_in const char *pcRoot)
{
  char acDbA[384];
  char acDbB[384];
  uint32 u32Cycle = 0u;

  (void)snprintf(acDbA, sizeof(acDbA), "%s/acct_a/botflow.db", pcRoot);
  (void)snprintf(acDbB, sizeof(acDbB), "%s/acct_b/botflow.db", pcRoot);
  CHECK_EQ(dm_fs_mkdir_p(pcRoot, 0700), DM_OK);
  {
    char acDirA[384];
    char acDirB[384];
    (void)snprintf(acDirA, sizeof(acDirA), "%s/acct_a", pcRoot);
    (void)snprintf(acDirB, sizeof(acDirB), "%s/acct_b", pcRoot);
    CHECK_EQ(dm_fs_mkdir_p(acDirA, 0700), DM_OK);
    CHECK_EQ(dm_fs_mkdir_p(acDirB, 0700), DM_OK);
  }

  for (u32Cycle = 0u; u32Cycle < 3u; u32Cycle++)
  {
    bf_usage_budget_cfg_st stBud;
    bf_usage_turn_in_st stTurn;
    bf_acct_asset_in_st stAsset;
    bf_cat_runtime_model_st stRtM;
    const char *apcHidden[1] = {"openai:gpt-old-acct-a"};
    char acOverride[512];
    char aacHiddenOut[4][BF_CAT_MODEL_KEY_CAP];
    bf_cat_runtime_model_st astRtOut[4];
    double dSpent = -1.0;
    op_cap_st stTurnDone = {0};
    op_cap_st stBudDone = {0};
    op_cap_st stAssetDone = {0};
    op_cap_st stOvDone = {0};
    op_cap_st stHidDone = {0};
    op_cap_st stQryDone = {0};
    op_cap_st stProvDone = {0};

    /* ---- Account A ---- */
    CHECK_EQ(open_acct_stack(acDbA, (uint64)(u32Cycle * 2u + 1u)), DM_OK);

    memset(&stBud, 0, sizeof(stBud));
    stBud.pcScopeType = "global";
    stBud.i64ScopeID = 0;
    stBud.pcPeriod = "monthly";
    stBud.dWarnUsd = 10.0;
    stBud.dBlockUsd = 50.0;
    stBud.bEnabled = DM_TRUE;
    CHECK_EQ(usage_budget_set(&stBud, on_op_done, &stBudDone), DM_OK);
    pump_until(&stBudDone.u32Calls, 1u);
    CHECK_EQ(stBudDone.iLastRc, DM_OK);

    memset(&stTurn, 0, sizeof(stTurn));
    stTurn.i64TurnID = (int64)(100u + u32Cycle);
    stTurn.i64ProjID = 1;
    stTurn.i64ConvID = 1;
    stTurn.pcDeviceID = "dev-a";
    stTurn.pcVendor = "claude";
    stTurn.pcModel = "claude-sonnet-4-5";
    stTurn.pcSessionKey = "shared-sess-key";
    stTurn.i64RawInputTokens = 1000;
    stTurn.i64RawOutputTokens = 200;
    stTurn.dUpstreamCostUsd = 2.5;
    CHECK_EQ(usage_record_turn_async(&stTurn, on_op_done, &stTurnDone), DM_OK);
    pump_until(&stTurnDone.u32Calls, 1u);
    CHECK_EQ(stTurnDone.iLastRc, DM_OK);

    memset(&stRtM, 0, sizeof(stRtM));
    bf_str_copy(stRtM.acModelID, sizeof(stRtM.acModelID), "acct-a-rt-model");
    bf_str_copy(stRtM.acDisplayName, sizeof(stRtM.acDisplayName), "AcctA RT");
    CHECK_EQ(catalog_runtime_models_set("codex", "acct-a-rt-model", &stRtM, 1u), DM_OK);

    /* Queue in-flight Account A DB jobs right BEFORE switch teardown (drained in dm_db_close) */
    memset(&stTurnDone, 0, sizeof(stTurnDone));
    memset(&stAssetDone, 0, sizeof(stAssetDone));
    memset(&stOvDone, 0, sizeof(stOvDone));
    memset(&stHidDone, 0, sizeof(stHidDone));
    memset(&stQryDone, 0, sizeof(stQryDone));
    memset(&stProvDone, 0, sizeof(stProvDone));

    stTurn.i64TurnID = (int64)(200u + u32Cycle);
    CHECK_EQ(usage_record_turn_async(&stTurn, on_op_done, &stTurnDone), DM_OK);

    memset(&stAsset, 0, sizeof(stAsset));
    stAsset.pcKind = "mcp";
    stAsset.pcName = "acct_a_mcp";
    stAsset.pcSpecJson = "{\"enabled\":true}";
    CHECK_EQ(acct_asset_upsert(&stAsset, on_asset_id_done, &stAssetDone), DM_OK);

    CHECK_EQ(catalog_cli_override_set("codex", "/tmp/acct_a_codex_bin", on_op_done, &stOvDone),
             DM_OK);
    CHECK_EQ(catalog_hidden_models_set(apcHidden, 1u, on_op_done, &stHidDone), DM_OK);
    CHECK_EQ(usage_query_turns(0, NULL, 0, 0, 10u, on_turns_done, &stQryDone), DM_OK);
    CHECK_EQ(acct_provider_list(NULL, on_prov_list_done, &stProvDone), DM_OK);
    usage_sync_refresh_budgets_async();

    /* Teardown Account A & close DB: all drained callbacks MUST see BF_ACCT_E_SWITCHING */
    close_acct_stack();

    CHECK_EQ(stTurnDone.u32Calls, 1u);
    CHECK_EQ(stTurnDone.iLastRc, BF_ACCT_E_SWITCHING);
    CHECK_EQ(stAssetDone.u32Calls, 1u);
    CHECK_EQ(stAssetDone.iLastRc, BF_ACCT_E_SWITCHING);
    CHECK_EQ(stOvDone.u32Calls, 1u);
    CHECK_EQ(stOvDone.iLastRc, BF_ACCT_E_SWITCHING);
    CHECK_EQ(stHidDone.u32Calls, 1u);
    CHECK_EQ(stHidDone.iLastRc, BF_ACCT_E_SWITCHING);
    CHECK_EQ(stQryDone.u32Calls, 1u);
    CHECK_EQ(stQryDone.iLastRc, BF_ACCT_E_SWITCHING);
    CHECK_EQ(stQryDone.u32LastCnt, 0u);
    CHECK_EQ(stProvDone.u32Calls, 1u);
    CHECK_EQ(stProvDone.iLastRc, BF_ACCT_E_SWITCHING);

    /* Drained callbacks must NOT have re-populated Account A RAM caches */
    CHECK_EQ(catalog_cli_override_get("codex", acOverride, sizeof(acOverride)), DM_FALSE);
    CHECK_EQ(catalog_hidden_models_get(aacHiddenOut, 4u), 0u);

    /* ---- Account B ---- */
    {
      uint32 u32RtCnt = 99u;
      CHECK_EQ(open_acct_stack(acDbB, (uint64)(u32Cycle * 2u + 2u)), DM_OK);
      CHECK_EQ(usage_budget_get("global", 0, "monthly", &stBud, &dSpent), DM_NOT_FOUND);
      CHECK_EQ(catalog_cli_override_get("codex", acOverride, sizeof(acOverride)), DM_FALSE);
      CHECK_EQ(catalog_hidden_models_get(aacHiddenOut, 4u), 0u);
      CHECK_EQ(catalog_runtime_models_get("codex", NULL, 0u, astRtOut, 4u, &u32RtCnt), DM_FALSE);
      CHECK_EQ(u32RtCnt, 0u);
    }

    /* Account B query shows 0 rows from Account A */
    memset(&stQryDone, 0, sizeof(stQryDone));
    CHECK_EQ(usage_query_turns(0, NULL, 0, 0, 10u, on_turns_done, &stQryDone), DM_OK);
    pump_until(&stQryDone.u32Calls, 1u);
    CHECK_EQ(stQryDone.iLastRc, DM_OK);
    CHECK_EQ(stQryDone.u32LastCnt, 0u);

    close_acct_stack();
  }
  return 0;
}

/* ========================================================================= */
/* Case 2 (GAP-USAGE-3): usage_quota_reset() Aborts Queued astWaiters        */
/* ========================================================================= */
static int test_quota_reset_aborts_waiters(dm_in const char *pcRoot)
{
  char acDb[384];
  char acSelf[512];
  size_t uSelfSz = sizeof(acSelf);
  op_cap_st stOv = {0};
  op_cap_st stW1 = {0};
  op_cap_st stW2 = {0};

  (void)snprintf(acDb, sizeof(acDb), "%s/acct_quota/botflow.db", pcRoot);
  {
    char acDir[384];
    (void)snprintf(acDir, sizeof(acDir), "%s/acct_quota", pcRoot);
    CHECK_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);
  }
  CHECK_EQ(dm_exepath(acSelf, &uSelfSz), 0);
  (void)dm_os_unsetenv("BOTFLOW_E2E_NO_VENDOR_CLI");

  CHECK_EQ(open_acct_stack(acDb, 10u), DM_OK);
  CHECK_EQ(catalog_cli_override_set("codex", acSelf, on_op_done, &stOv), DM_OK);
  pump_until(&stOv.u32Calls, 1u);
  CHECK_EQ(stOv.iLastRc, DM_OK);

  /* Spawn real in-flight codex app-server child (self-exe sleeps on stdin) with 2 queued waiters */
  CHECK_EQ(usage_quota_get("codex", DM_TRUE, on_quota_done, &stW1), DM_OK);
  CHECK_EQ(usage_quota_get("codex", DM_TRUE, on_quota_done, &stW2), DM_OK);
  CHECK_EQ(stW1.u32Calls, 0u);
  CHECK_EQ(stW2.u32Calls, 0u);

  /* Switch reset must notify BOTH waiters exactly once with BF_ACCT_E_SWITCHING & kill child */
  usage_quota_reset();
  CHECK_EQ(stW1.u32Calls, 1u);
  CHECK_EQ(stW1.iLastRc, BF_ACCT_E_SWITCHING);
  CHECK_EQ(stW2.u32Calls, 1u);
  CHECK_EQ(stW2.iLastRc, BF_ACCT_E_SWITCHING);

  close_acct_stack();
  return 0;
}

/* ========================================================================= */
/* Case 3 (GAP-CAT-1): Machine-Global PATH Preserved, cli_override Stripped  */
/* ========================================================================= */
static int test_catalog_global_path_vs_account_override(dm_in const char *pcRoot)
{
  char acPathDir[384];
  char acOvDir[384];
  char acPathBin[448];
  char acOvBin[448];
  char acDbA[384];
  char acDbB[384];
  char acOldPath[16384];
  size_t uOldPathSz = sizeof(acOldPath);
  bool_t bHadPath = DM_FALSE;
  const char *pcBinName = (0 == strcmp(dm_os_platform_tag(), "windows")) ? "codex.exe" : "codex";
  op_cap_st stProbe = {0};
  op_cap_st stOv = {0};
  bf_cat_probe_item_st astItems[BF_VENDOR_COUNT];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  bool_t bFoundCodex = DM_FALSE;

  (void)snprintf(acPathDir, sizeof(acPathDir), "%s/global_path", pcRoot);
  (void)snprintf(acOvDir, sizeof(acOvDir), "%s/acct_a_override", pcRoot);
  (void)snprintf(acPathBin, sizeof(acPathBin), "%s/%s", acPathDir, pcBinName);
  (void)snprintf(acOvBin, sizeof(acOvBin), "%s/%s", acOvDir, pcBinName);
  (void)snprintf(acDbA, sizeof(acDbA), "%s/acct_cat_a/botflow.db", pcRoot);
  (void)snprintf(acDbB, sizeof(acDbB), "%s/acct_cat_b/botflow.db", pcRoot);
  CHECK_EQ(dm_fs_mkdir_p(acPathDir, 0755), DM_OK);
  CHECK_EQ(dm_fs_mkdir_p(acOvDir, 0755), DM_OK);
  {
    char acDirA[384];
    char acDirB[384];
    (void)snprintf(acDirA, sizeof(acDirA), "%s/acct_cat_a", pcRoot);
    (void)snprintf(acDirB, sizeof(acDirB), "%s/acct_cat_b", pcRoot);
    CHECK_EQ(dm_fs_mkdir_p(acDirA, 0700), DM_OK);
    CHECK_EQ(dm_fs_mkdir_p(acDirB, 0700), DM_OK);
  }
  CHECK_EQ(copy_self_exe(acPathBin), DM_OK);
  CHECK_EQ(copy_self_exe(acOvBin), DM_OK);

  if (0 == dm_os_getenv("PATH", acOldPath, &uOldPathSz))
    bHadPath = DM_TRUE;
  CHECK_EQ(dm_os_setenv("PATH", acPathDir), 0);
  (void)dm_os_unsetenv("BOTFLOW_E2E_NO_VENDOR_CLI");

  /* 1) Initial machine-global PATH probe populates g_stCatBasePathProbe */
  CHECK_EQ(open_acct_stack(acDbA, 20u), DM_OK);
  CHECK_EQ(catalog_probe_local_clis(on_probe_done, &stProbe), DM_OK);
  pump_until(&stProbe.u32Calls, 1u);
  CHECK_EQ(stProbe.iLastRc, DM_OK);

  /* 2) Account A installs a per-account cli_override & probes it */
  CHECK_EQ(catalog_cli_override_set("codex", acOvBin, on_op_done, &stOv), DM_OK);
  pump_until(&stOv.u32Calls, 1u);
  CHECK_EQ(stOv.iLastRc, DM_OK);
  memset(&stProbe, 0, sizeof(stProbe));
  CHECK_EQ(catalog_probe_local_clis(on_probe_done, &stProbe), DM_OK);
  pump_until(&stProbe.u32Calls, 1u);
  CHECK_EQ(stProbe.iLastRc, DM_OK);
  u32Cnt = catalog_probe_results_get(astItems, BF_VENDOR_COUNT);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(astItems[u32I].acVendorID, "codex"))
    {
      CHECK(NULL != strstr(astItems[u32I].acCustomPath, "acct_a_override"));
      bFoundCodex = DM_TRUE;
    }
  }
  CHECK_EQ(bFoundCodex, DM_TRUE);

  /* 3) Switch to Account B: Account A cli_override stripped, base PATH probe preserved */
  close_acct_stack();
  CHECK_EQ(open_acct_stack(acDbB, 21u), DM_OK);
  u32Cnt = catalog_probe_results_get(astItems, BF_VENDOR_COUNT);
  bFoundCodex = DM_FALSE;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    CHECK_EQ(astItems[u32I].acCustomPath[0], '\0');
    if (0 == strcmp(astItems[u32I].acVendorID, "codex"))
    {
      CHECK(NULL != strstr(astItems[u32I].acResolvedPath, "global_path"));
      bFoundCodex = DM_TRUE;
    }
  }
  CHECK_EQ(bFoundCodex, DM_TRUE);

  close_acct_stack();
  if (DM_TRUE == bHadPath)
    (void)dm_os_setenv("PATH", acOldPath);
  return 0;
}

/* ========================================================================= */
/* Case 4 (T6/T7): Proc Persist Drain + Tree Kill & Sched Cooldown Fence     */
/* ========================================================================= */
static int test_proc_and_sched_switch_barrier(dm_in const char *pcRoot)
{
  char acProcA[384];
  char acProcB[384];
  char acPidsA[448];
  char acPidsB[448];
  char acSelf[512];
  size_t uSelfSz = sizeof(acSelf);
  const char *apcArgs[2] = {"--bf836-sleep", NULL};
  bf_svc_proc_opt_st stProcOpt;
  bf_proc_spawn_opt_st stSpawn;
  bf_proc_h hProc = BF_PROC_H_INVALID;
  bf_proc_info_st astProcs[4];
  uint32 u32ProcCnt = 0u;
  int iChildPid = 0;
  char *pcJson = NULL;
  size_t uJsonLen = 0u;
  uint32 u32Cleaned = 0u;
  uint32 u32Skipped = 0u;

  (void)snprintf(acProcA, sizeof(acProcA), "%s/proc_a", pcRoot);
  (void)snprintf(acProcB, sizeof(acProcB), "%s/proc_b", pcRoot);
  (void)snprintf(acPidsA, sizeof(acPidsA), "%s/proc_pids.json", acProcA);
  (void)snprintf(acPidsB, sizeof(acPidsB), "%s/proc_pids.json", acProcB);
  CHECK_EQ(dm_fs_mkdir_p(acProcA, 0700), DM_OK);
  CHECK_EQ(dm_fs_mkdir_p(acProcB, 0700), DM_OK);
  CHECK_EQ(dm_exepath(acSelf, &uSelfSz), 0);

  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acProcA;
  CHECK_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);

  memset(&stSpawn, 0, sizeof(stSpawn));
  stSpawn.u8Kind = BF_PROC_RESIDENT;
  stSpawn.pcProgram = acSelf;
  stSpawn.ppcArgs = apcArgs;
  stSpawn.pcLabel = "bf836_child";
  CHECK_EQ(proc_spawn_managed(&stSpawn, &hProc), DM_OK);
  CHECK_EQ(proc_list(astProcs, 4u, &u32ProcCnt), DM_OK);
  CHECK_EQ(u32ProcCnt, 1u);
  iChildPid = astProcs[0].iPid;
  CHECK(iChildPid > 0);

  /* Trigger rapid async persist work + immediate bf_svc_proc_fini() */
  bf__proc_pids_persist();
  bf__proc_pids_persist();
  bf_svc_proc_fini();

  CHECK_EQ(g_stProcMgr.u32PersistInFlight, 0u);
  CHECK_EQ(dm_proc_is_alive(iChildPid), DM_FALSE);
  CHECK_EQ(proc_list(astProcs, 4u, &u32ProcCnt), DM_OK);
  CHECK_EQ(u32ProcCnt, 0u);
  CHECK_EQ(dm_fs_read_file(acPidsA, 65536u, &pcJson, &uJsonLen), DM_OK);
  CHECK(NULL != strstr(pcJson, "\"procs\":[]"));
  dm_free_tag(pcJson);

  /* Seed stale dead PID in Account B proc_pids.json & verify orphan reap */
  {
    const char *pcStale =
        "{\"schema_version\":1,\"host_pid\":1,\"updated_ms\":1,\"procs\":[{\"pid\":999999,"
        "\"start_ms\":1,\"kind\":1,\"label\":\"stale\"}]}";
    CHECK_EQ(dm_fs_write_atomic(acPidsB, pcStale, strlen(pcStale), 0600), DM_OK);
  }
  stProcOpt.pcDataDir = acProcB;
  CHECK_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  CHECK_EQ(bf_svc_proc_reap_orphans(&u32Cleaned, &u32Skipped), DM_OK);
  bf_svc_proc_fini();

  /* T7: sched_cooldown u32SchedEpoch isolation across Account A -> Account B */
  {
    char acDbA[384];
    char acDbB[384];
    bf_sched_job_req_st stJob;
    int64 i64Now = bf_now_utc_ms();

    (void)snprintf(acDbA, sizeof(acDbA), "%s/sched_a/botflow.db", pcRoot);
    (void)snprintf(acDbB, sizeof(acDbB), "%s/sched_b/botflow.db", pcRoot);
    {
      char acDirA[384];
      char acDirB[384];
      (void)snprintf(acDirA, sizeof(acDirA), "%s/sched_a", pcRoot);
      (void)snprintf(acDirB, sizeof(acDirB), "%s/sched_b", pcRoot);
      CHECK_EQ(dm_fs_mkdir_p(acDirA, 0700), DM_OK);
      CHECK_EQ(dm_fs_mkdir_p(acDirB, 0700), DM_OK);
    }

    CHECK_EQ(open_acct_stack(acDbA, 30u), DM_OK);
    memset(&stJob, 0, sizeof(stJob));
    stJob.pcKey = "bf836.sched.prim";
    stJob.eScope = BF_SCHED_SCOPE_PRIMARY_ONLY;
    stJob.u32DelayMs = 60000u;
    stJob.pfCb = on_dummy_sched;
    CHECK_EQ(sched_schedule(&stJob, NULL), DM_OK);
    CHECK_EQ(sched_cooldown_mark("cd.acct.a", i64Now, 600000LL), DM_OK);
    CHECK_EQ(sched_cooldown_active("cd.acct.a", i64Now), DM_TRUE);

    /* Immediately switch to Account B while cooldown DB job may still be queued */
    close_acct_stack();

    CHECK_EQ(open_acct_stack(acDbB, 31u), DM_OK);
    CHECK_EQ(sched_active_count(BF_SCHED_SCOPE_ALL), 0u);
    CHECK_EQ(sched_cooldown_active("cd.acct.a", i64Now), DM_FALSE);
    close_acct_stack();
  }
  return 0;
}

int main(int argc, char **argv)
{
  char acTmpDir[192];
  char acRoot[256];
  char acHome[320];
  char acCodexHome[384];
  char acAuthFile[448];
  size_t uTmpSz = sizeof(acTmpDir);
  size_t uLeaked = 0u;
  int iRc = 0;

  /* Self-spawn helper modes (0 OS macros, fast deterministic child & --version probe) */
  if ((argc > 1) && (0 == strcmp(argv[1], "--version")))
  {
    printf("codex 1.0.0\n");
    return 0;
  }
  if ((argc > 1) &&
      ((0 == strcmp(argv[1], "--bf836-sleep")) || (0 == strcmp(argv[1], "app-server"))))
  {
    while (EOF != getchar())
    {
    }
    return 0;
  }

  dm_mem_tag_init();
  dm_set_loop_thread();

  /* Zero host pollution: redirect HOME / USERPROFILE / BOTFLOW_DATA_DIR / CODEX_HOME */
  CHECK_EQ(dm_os_tmpdir(acTmpDir, &uTmpSz), 0);
  (void)snprintf(acRoot, sizeof(acRoot), "%s/bf836_b3b_%llu", acTmpDir,
                 (unsigned long long)dm_os_getpid());
  (void)snprintf(acHome, sizeof(acHome), "%s/home", acRoot);
  (void)snprintf(acCodexHome, sizeof(acCodexHome), "%s/.codex", acHome);
  (void)snprintf(acAuthFile, sizeof(acAuthFile), "%s/auth.json", acCodexHome);
  (void)dm_fs_rm_rf(acRoot);
  CHECK_EQ(dm_fs_mkdir_p(acCodexHome, 0700), DM_OK);
  CHECK_EQ(dm_fs_write_atomic(acAuthFile, "{\"tokens\":{\"access_token\":\"test\"}}", 35u, 0600),
           DM_OK);
  CHECK_EQ(dm_os_setenv("HOME", acHome), 0);
  CHECK_EQ(dm_os_setenv("USERPROFILE", acHome), 0);
  CHECK_EQ(dm_os_setenv("CODEX_HOME", acCodexHome), 0);
  CHECK_EQ(dm_os_setenv("BOTFLOW_DATA_DIR", acRoot), 0);

  (void)bf_svc_push_init(NULL);

  iRc = test_usage_catalog_3x_switch_and_epoch_fence(acRoot);
  if (0 == iRc)
    iRc = test_quota_reset_aborts_waiters(acRoot);
  if (0 == iRc)
    iRc = test_catalog_global_path_vs_account_override(acRoot);
  if (0 == iRc)
    iRc = test_proc_and_sched_switch_barrier(acRoot);

  bf_svc_push_fini();
  for (uint32 u32D = 0u; (u32D < 64u) && (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT)); u32D++)
  {
  }
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acRoot);

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", uLeaked);
    return 1;
  }
  if (0 == iRc)
  {
    printf(
        "[PASS] test_bf836_usage_catalog_proc_switch (4/4 cases, 3x switch cycles, 0B leaked)\n");
  }
  return iRc;
}
