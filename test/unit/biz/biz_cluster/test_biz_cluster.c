/**
 ******************************************************************************
 * @file    test_biz_cluster.c
 * @brief   B5 多设备集群、选主切主（BF-187）、按 Bot 切换唯一主运行电脑（6427）
 *          与纳管电脑 4 道安全关（6417/6428/6429）全分支单元测试。
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_rturn_priv.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm.h>
#include <dm/codec.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern uint32 sched_active_count(dm_in bf_sched_scope_et eScope);

static char g_acClusterRunDir[BF_TEST_DB_PATH_CAP];

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct test_cluster_env
{
  int64 i64WallMs;
  uint64 u64MonoMs;

  /* Mock Bot 状态（模拟 B2 chat_bot） */
  bf_cluster_bot_info_st stBot2;
  uint32 u32CommitSwitchCalls;
  uint32 u32TurnCancelCalls;
  uint32 u32DiscardSlotCalls;
  int64 i64LastDiscardEpoch;
  uint32 u32WakeQueuedCalls;

  /* 集群行为观测 */
  bool_t bAnyActiveTurn;
  bool_t bUserActive;
  uint32 u32FlushSyncCalls;
  uint32 u32ForwardHandoverCalls;
  uint32 u32RollbackEvents;
  uint32 u32OutageBannerEvents;
  uint32 u32ExecOfflineEvents;

  /* 外部 epoch 探针模拟 */
  bool_t bProbeEnabled;
  uint64 u64ProbeEpoch;
  char acProbePrimary[64];
} test_cluster_env_st;

static test_cluster_env_st g_stEnv;

static void test__hex_encode(const uint8 *pu8In, size_t uLen, char *pcOut)
{
  static const char s_acHex[] = "0123456789abcdef";
  size_t uI = 0u;
  for (uI = 0u; uI < uLen; uI++)
  {
    pcOut[uI * 2u] = s_acHex[(pu8In[uI] >> 4u) & 0x0Fu];
    pcOut[uI * 2u + 1u] = s_acHex[pu8In[uI] & 0x0Fu];
  }
  pcOut[uLen * 2u] = '\0';
}

static uint64 test__mono_ms(dm_io void *pvUser)
{
  (void)pvUser;
  return g_stEnv.u64MonoMs;
}

static int64 test__wall_ms(dm_io void *pvUser)
{
  (void)pvUser;
  return g_stEnv.i64WallMs;
}

static int test__bot_get(dm_in int64 i64BotID, dm_out bf_cluster_bot_info_st *pstOut,
                         dm_io void *pvUser)
{
  (void)pvUser;
  if (i64BotID != g_stEnv.stBot2.i64BotID)
  {
    return DM_NOT_FOUND;
  }
  *pstOut = g_stEnv.stBot2;
  return DM_OK;
}

static int test__bot_commit_switch(dm_in int64 i64BotID, dm_in const char *pcTargetDevID,
                                   dm_in bool_t bHasExpectedEpoch, dm_in int64 i64ExpectedEpoch,
                                   dm_out int64 *pi64NewEpoch, dm_io void *pvUser)
{
  (void)pvUser;
  if (i64BotID != g_stEnv.stBot2.i64BotID)
  {
    return DM_NOT_FOUND;
  }
  if ((DM_TRUE == bHasExpectedEpoch) && (i64ExpectedEpoch != g_stEnv.stBot2.i64BindEpoch))
  {
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  snprintf(g_stEnv.stBot2.acExecDeviceID, sizeof(g_stEnv.stBot2.acExecDeviceID), "%s",
           pcTargetDevID);
  g_stEnv.stBot2.i64BindEpoch++;
  g_stEnv.u32CommitSwitchCalls++;
  if (NULL != pi64NewEpoch)
  {
    *pi64NewEpoch = g_stEnv.stBot2.i64BindEpoch;
  }
  return DM_OK;
}

static int test__bot_wake_queued(dm_in int64 i64BotID, dm_out uint32 *pu32Dispatched,
                                 dm_io void *pvUser)
{
  (void)pvUser;
  if (i64BotID == g_stEnv.stBot2.i64BotID)
  {
    *pu32Dispatched = g_stEnv.stBot2.u32QueuedCount;
    g_stEnv.stBot2.u32QueuedCount = 0u;
    g_stEnv.u32WakeQueuedCalls++;
  }
  return DM_OK;
}

static int test__turn_cancel(dm_in int64 i64BotID, dm_in const char *pcDeviceID, dm_io void *pvUser)
{
  (void)i64BotID;
  (void)pcDeviceID;
  (void)pvUser;
  g_stEnv.u32TurnCancelCalls++;
  g_stEnv.stBot2.bTurnRunning = DM_FALSE;
  return DM_OK;
}

static void test__discard_slot(dm_in int64 i64BotID, dm_in const char *pcOldDeviceID,
                               dm_in int64 i64NewBindEpoch, dm_io void *pvUser)
{
  (void)i64BotID;
  (void)pcOldDeviceID;
  (void)pvUser;
  g_stEnv.u32DiscardSlotCalls++;
  g_stEnv.i64LastDiscardEpoch = i64NewBindEpoch;
}

static bool_t test__has_active_turn(dm_io void *pvUser)
{
  (void)pvUser;
  return g_stEnv.bAnyActiveTurn;
}

static int test__check_ws_path(dm_in int64 i64ProjID, dm_in const char *pcProjUID,
                               dm_in int64 i64BotID, dm_in const char *pcTargetDevID,
                               dm_in const char *pcTargetPath, dm_io void *pvUser)
{
  (void)i64ProjID;
  (void)pcProjUID;
  (void)i64BotID;
  (void)pcTargetDevID;
  (void)pvUser;
  if ((NULL == pcTargetPath) || (0 != strncmp(pcTargetPath, "/workspace/proj1/", 17u)))
  {
    return BF_TOOL_E_PATH_ESCAPE;
  }
  return DM_OK;
}

static bool_t test__user_active(dm_io void *pvUser)
{
  (void)pvUser;
  return g_stEnv.bUserActive;
}

static uint32 test__disconnect_rc(dm_io void *pvUser)
{
  (void)pvUser;
  return 2u;
}

static int test__flush_sync(dm_in const char *pcTargetDevID, dm_io void *pvUser)
{
  (void)pcTargetDevID;
  (void)pvUser;
  g_stEnv.u32FlushSyncCalls++;
  return DM_OK;
}

static int test__probe_epoch(dm_out uint64 *pu64RemoteEpoch, dm_out char *pcRemotePrimary,
                             dm_in size_t uCap, dm_io void *pvUser)
{
  (void)pvUser;
  if (DM_TRUE != g_stEnv.bProbeEnabled)
  {
    return DM_TIMEOUT;
  }
  *pu64RemoteEpoch = g_stEnv.u64ProbeEpoch;
  snprintf(pcRemotePrimary, uCap, "%s", g_stEnv.acProbePrimary);
  return DM_OK;
}

static int test__forward_handover(dm_in const char *pcPrimaryDevID, dm_in const char *pcTargetDevID,
                                  dm_in bool_t bWaitIdle, dm_io void *pvUser)
{
  (void)pcPrimaryDevID;
  (void)pcTargetDevID;
  (void)bWaitIdle;
  (void)pvUser;
  g_stEnv.u32ForwardHandoverCalls++;
  return DM_OK;
}

static void test__on_event(dm_in const char *pcEvent, dm_in const char *pcPayloadJson,
                           dm_io void *pvUser)
{
  (void)pcPayloadJson;
  (void)pvUser;
  if (0 == strcmp(pcEvent, "handover_rollback"))
  {
    g_stEnv.u32RollbackEvents++;
  }
  else if (0 == strcmp(pcEvent, "primary_outage_banner"))
  {
    g_stEnv.u32OutageBannerEvents++;
  }
  else if (0 == strcmp(pcEvent, "exec_device_offline"))
  {
    g_stEnv.u32ExecOfflineEvents++;
  }
}

static void test__dummy_sched_cb(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  (void)pstCtx;
  (void)pvUser;
}

static void test__drain_loop(void)
{
  int iI = 0;
  for (iI = 0; iI < 12; iI++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(5u);
  }
}

static void test__make_opt(bf_biz_cluster_opt_st *pstOpt, const char *pcDevID, uint32 u32Tier,
                           bf_cluster_role_et eRole)
{
  memset(pstOpt, 0, sizeof(*pstOpt));
  pstOpt->pcLocalDeviceID = pcDevID;
  pstOpt->pcLocalName = pcDevID;
  pstOpt->pcLocalOs = "mac";
  pstOpt->pcLocalFormFactor = (u32Tier < BF_ROLE_TIER_LAPTOP) ? "tablet" : "desktop";
  pstOpt->u32LocalRoleTier = u32Tier;
  pstOpt->pcLocalHarnessesJson = "[{\"vendor\":\"claude\",\"enabled\":true,\"status\":\"ok\"}]";
  pstOpt->eInitialRole = eRole;
  pstOpt->pfBotGetInfo = test__bot_get;
  pstOpt->pfBotCommitSwitch = test__bot_commit_switch;
  pstOpt->pfBotWakeQueued = test__bot_wake_queued;
  pstOpt->pfTurnCancel = test__turn_cancel;
  pstOpt->pfDiscardSlot = test__discard_slot;
  pstOpt->pfHasAnyActiveTurn = test__has_active_turn;
  pstOpt->pfCheckWorkspacePath = test__check_ws_path;
  pstOpt->pfIsLocalUserActive = test__user_active;
  pstOpt->pfDisconnectRemoteCtrl = test__disconnect_rc;
  pstOpt->pfFlushSync = test__flush_sync;
  pstOpt->pfProbeRemoteEpoch = test__probe_epoch;
  pstOpt->pfForwardHandover = test__forward_handover;
  pstOpt->pfOnEvent = test__on_event;
  pstOpt->pfNowMonoMs = test__mono_ms;
  pstOpt->pfNowWallMs = test__wall_ms;
}

static void test__make_node(bf_cluster_node_st *pstN, const char *pcID, const char *pcForm,
                            uint32 u32Tier, bool_t bOnline, bool_t bMetered, uint64 u64Seq,
                            const char *pcHarnesses)
{
  memset(pstN, 0, sizeof(*pstN));
  snprintf(pstN->acDeviceID, sizeof(pstN->acDeviceID), "%s", pcID);
  snprintf(pstN->acName, sizeof(pstN->acName), "%s", pcID);
  snprintf(pstN->acOs, sizeof(pstN->acOs), "%s", (0 == strcmp(pcForm, "tablet")) ? "ios" : "linux");
  snprintf(pstN->acFormFactor, sizeof(pstN->acFormFactor), "%s", pcForm);
  pstN->u32RoleTier = u32Tier;
  pstN->bOnline = bOnline;
  pstN->bIsMetered = bMetered;
  pstN->u64LastSyncSeq = u64Seq;
  snprintf(pstN->acHarnessesJson, sizeof(pstN->acHarnessesJson), "%s",
           (NULL != pcHarnesses) ? pcHarnesses : "[]");
  pstN->i64LastSeenMs = g_stEnv.i64WallMs;
  pstN->i64UpdatedMs = g_stEnv.i64WallMs;
}

static int test__verify_6_tables_exist(dm_db_st *pstDb)
{
  static const char *const s_apcTables[6] = {"dev_node",           "dev_cluster_state",
                                             "dev_account_state",  "dev_cluster_allowlist",
                                             "bot_managed_device", "dev_proj_sync_policy"};
  size_t uI = 0u;

  for (uI = 0u; uI < 6u; uI++)
  {
    dm_stmt_st *pstStmt = NULL;
    int iFound = 0;
    CHECK(DM_OK == dm_db_prep(pstDb,
                              "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name=?;",
                              &pstStmt));
    CHECK(DM_OK == dm_db_bind_text(pstStmt, 1, s_apcTables[uI], -1));
    CHECK(DM_DB_ROW == dm_db_step(pstStmt));
    iFound = dm_db_col_int(pstStmt, 0);
    dm_db_finalize(pstStmt);
    CHECK(1 == iFound);
  }
  return 0;
}

/* ========================================================================== */
/* 用例 1：6 表迁移、账号/二维码/头像/白名单、项目同步策略与远控开关          */
/* ========================================================================== */
static int test_case_enroll_qr_avatar_sync_rc(const char *pcDbPath)
{
  bf_biz_cluster_opt_st stOpt;
  bf_cluster_qr_st stQr;
  bf_cluster_account_st stAcct;
  bf_cluster_remote_ctrl_resp_st stRcResp;
  bf_cluster_node_st stIpad;
  bool_t bSyncEnabled = DM_TRUE;
  char *pcHugeAv = NULL;
  char acLoginBuf[160];
  size_t uLoginLen = 0u;
  size_t uZ = 0u;
  char acTamperedQr[512];

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.i64WallMs = 1764820800000LL;
  g_stEnv.u64MonoMs = 10000u;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  test__make_opt(&stOpt, "dev_mac", BF_ROLE_TIER_LAPTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  CHECK(0 == test__verify_6_tables_exist(dm_db_init_handle()));
  dm_set_init_phase(DM_FALSE);

  /* P0-3: 6421 缺 0x04 敏感帧必须先擦零入参明文缓冲再拒收 */
  snprintf(
      acLoginBuf, sizeof(acLoginBuf),
      "{\"action\":\"login\",\"account_name\":\"tester&exp=999\",\"passphrase\":\"Pass#1234\"}");
  uLoginLen = strlen(acLoginBuf);
  CHECK(BF_SEC_E_SENSITIVE_REQUIRED == bf_cluster_enroll_rpc(0u, acLoginBuf, uLoginLen, NULL));
  for (uZ = 0u; uZ < uLoginLen; uZ++)
  {
    CHECK('\0' == acLoginBuf[uZ]);
  }
  /* P0-3 & P2-5: 带 0x04 敏感帧登录成功，退出后同样全擦零，且 account_name 含 &exp= 时 QR
   * 自动百分号编码 */
  snprintf(
      acLoginBuf, sizeof(acLoginBuf),
      "{\"action\":\"login\",\"account_name\":\"tester&exp=999\",\"passphrase\":\"Pass#1234\"}");
  uLoginLen = strlen(acLoginBuf);
  CHECK(DM_OK == bf_cluster_enroll_rpc(DM_FRAME_F_SENSITIVE, acLoginBuf, uLoginLen, NULL));
  for (uZ = 0u; uZ < uLoginLen; uZ++)
  {
    CHECK('\0' == acLoginBuf[uZ]);
  }
  CHECK(DM_OK == bf_cluster_account_get(&stAcct));
  CHECK(DM_TRUE == stAcct.bEnrolled);
  CHECK(0 == strcmp(stAcct.acAccountName, "tester&exp=999"));
  CHECK('\0' != stAcct.acGroupKeyRef[0]);

  /* 二维码签发（TTL 300s、百分号编码防注入）、正常验证、篡改拒收、过期拒收 */
  CHECK(DM_OK == bf_cluster_issue_qr(&stQr));
  CHECK(0 == strncmp(stQr.acQrUri, "botflow://account-pair?", 23u));
  CHECK(NULL != strstr(stQr.acQrUri, "account=tester%26exp%3D999&"));
  CHECK((stQr.i64ExpiresMs - stQr.i64IssuedMs) == BF_CLUSTER_QR_TTL_MS);
  CHECK(DM_OK == bf_cluster_verify_qr(stQr.acQrUri, g_stEnv.i64WallMs + 1000LL));
  CHECK(DM_TIMEOUT == bf_cluster_verify_qr(stQr.acQrUri, stQr.i64ExpiresMs + 1LL));

  snprintf(acTamperedQr, sizeof(acTamperedQr), "%s", stQr.acQrUri);
  acTamperedQr[strlen(acTamperedQr) - 1u] =
      (acTamperedQr[strlen(acTamperedQr) - 1u] == 'a') ? 'b' : 'a';
  CHECK(DM_CRYPTO_AUTH == bf_cluster_verify_qr(acTamperedQr, g_stEnv.i64WallMs + 1000LL));

  /* P2-3: 头像上限校验（base64 > 128KB 拒绝，非字符串 plush 对象 > 4KB 同样拒绝，合法 JSON 成功）
   */
  pcHugeAv = (char *)dm_malloc_tag(BF_CLUSTER_AVATAR_B64_MAX + 64u, DM_MEM_TAG_SCENARIO);
  CHECK(NULL != pcHugeAv);
  memcpy(pcHugeAv, "{\"base64\":\"", 11u);
  memset(pcHugeAv + 11u, 'A', BF_CLUSTER_AVATAR_B64_MAX + 1u);
  memcpy(pcHugeAv + 11u + BF_CLUSTER_AVATAR_B64_MAX + 1u, "\"}", 3u);
  CHECK(DM_OVERFLOW == bf_cluster_avatar_set(pcHugeAv, strlen(pcHugeAv)));
  dm_free_tag(pcHugeAv);
  pcHugeAv = (char *)dm_malloc_tag(BF_CLUSTER_AVATAR_PLUSH_MAX + 128u, DM_MEM_TAG_SCENARIO);
  CHECK(NULL != pcHugeAv);
  memcpy(pcHugeAv, "{\"plush\":{\"blob\":\"", 18u);
  memset(pcHugeAv + 18u, 'P', BF_CLUSTER_AVATAR_PLUSH_MAX + 16u);
  memcpy(pcHugeAv + 18u + BF_CLUSTER_AVATAR_PLUSH_MAX + 16u, "\"}}", 4u);
  CHECK(DM_OVERFLOW == bf_cluster_avatar_set(pcHugeAv, strlen(pcHugeAv)));
  dm_free_tag(pcHugeAv);
  pcHugeAv = NULL;
  {
    const char *pcGoodAv = "{\"base64\":\"aGVsbG8=\",\"plush\":\"cat\"}";
    CHECK(DM_OK == bf_cluster_avatar_set(pcGoodAv, strlen(pcGoodAv)));
  }

  /* 远控总开关：MOBILE 角色硬拦返 DM_PERM(-100008)，UI 放行 */
  CHECK(DM_PERM ==
        bf_cluster_remote_control_policy(BF_CLUSTER_ROLE_MOBILE, "set", DM_TRUE, &stRcResp));
  CHECK(DM_OK == bf_cluster_remote_control_policy(BF_CLUSTER_ROLE_UI, "set", DM_TRUE, &stRcResp));
  CHECK(DM_TRUE == stRcResp.bAllowDesktopTakeover);
  CHECK(DM_OK == bf_cluster_remote_control_policy(BF_CLUSTER_ROLE_UI, "disconnect_all", DM_FALSE,
                                                  &stRcResp));
  CHECK(2u == stRcResp.u32Disconnected);

  /* 项目同步开关持久化 + 禁止平板升权 */
  CHECK(DM_OK == bf_cluster_sync_policy_set("proj_uid_01", DM_FALSE));
  CHECK(DM_OK == bf_cluster_sync_policy_get("proj_uid_01", &bSyncEnabled));
  CHECK(DM_FALSE == bSyncEnabled);

  test__make_node(&stIpad, "dev_ipad", "tablet", BF_ROLE_TIER_CONTROL_ONLY, DM_TRUE, DM_FALSE, 1u,
                  "[]");
  CHECK(DM_OK == bf_cluster_node_upsert(&stIpad));
  CHECK(BF_CLUSTER_E_CAP_UNSUPPORTED ==
        bf_cluster_node_update("dev_ipad", NULL, BF_ROLE_TIER_DESKTOP, -1));

  test__drain_loop();
  bf_biz_cluster_fini();
  dm_db_close();

  /* 重启冷装载核验持久化落库 */
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);
  CHECK(DM_OK == bf_cluster_sync_policy_get("proj_uid_01", &bSyncEnabled));
  CHECK(DM_FALSE == bSyncEnabled);
  CHECK(DM_OK == bf_cluster_account_get(&stAcct));
  CHECK(DM_TRUE == stAcct.bEnrolled);
  CHECK(0 == strcmp(stAcct.acAccountName, "tester&exp=999"));

  test__drain_loop();
  bf_biz_cluster_fini();
  dm_db_close();
  return 0;
}

/* ========================================================================== */
/* 用例 2：休眠冻结 LEASE_SUSPECT、NTP 负向回拨、高 epoch 降备 + M5 清主定时   */
/* ========================================================================== */
static int test_case_sleep_freeze_ntp_and_demote(const char *pcDbPath)
{
  bf_biz_cluster_opt_st stOpt;
  bf_cluster_status_st stSt;
  bf_sched_job_req_st stJob;
  uint32 u32JobID = 0u;

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.i64WallMs = 1764820800000LL;
  g_stEnv.u64MonoMs = 10000u;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  test__make_opt(&stOpt, "dev_mac", BF_ROLE_TIER_LAPTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  /* 注册 2 个 PRIMARY_ONLY + 1 个 LOCAL_ONLY 定时任务 */
  memset(&stJob, 0, sizeof(stJob));
  stJob.eScope = BF_SCHED_SCOPE_PRIMARY_ONLY;
  stJob.u32DelayMs = 60000u;
  stJob.u32RepeatMs = 60000u;
  stJob.pfCb = test__dummy_sched_cb;
  stJob.pcKey = "p_job_1";
  CHECK(DM_OK == sched_schedule(&stJob, &u32JobID));
  stJob.pcKey = "p_job_2";
  CHECK(DM_OK == sched_schedule(&stJob, &u32JobID));
  stJob.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stJob.pcKey = "l_job_1";
  CHECK(DM_OK == sched_schedule(&stJob, &u32JobID));
  CHECK(2u == sched_active_count(BF_SCHED_SCOPE_PRIMARY_ONLY));
  /* BF-320/BF-652: bf_biz_cluster_init 已注册 cluster.watchdog + remote.watchdog + l_job_1 = 3 */
  CHECK(3u == sched_active_count(BF_SCHED_SCOPE_LOCAL_ONLY));

  /* 基线 tick */
  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));

  /* NTP 负向回拨 -3000ms：绝不误触发 LEASE_SUSPECT */
  g_stEnv.i64WallMs -= 3000LL;
  g_stEnv.u64MonoMs += 1000u;
  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_PRIMARY == stSt.eRole);
  CHECK(DM_FALSE == stSt.bWriteFrozen);
  CHECK(DM_OK == bf_cluster_check_write_epoch(1u));

  /* 正向跳变 +7000ms（无探针回应）→ 立刻进 LEASE_SUSPECT 冻结本地写 */
  g_stEnv.bProbeEnabled = DM_FALSE;
  g_stEnv.i64WallMs += 7000LL;
  g_stEnv.u64MonoMs += 1000u;
  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_LEASE_SUSPECT == stSt.eRole);
  CHECK(DM_TRUE == stSt.bWriteFrozen);
  CHECK(BF_CLUSTER_E_STALE_EPOCH == bf_cluster_check_write_epoch(1u));

  /* 重建为主，测正向跳变探得更高 remote_epoch=2 → 自动降备 + M5 清主定时 */
  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sched_fini();
  dm_db_close();

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  stJob.eScope = BF_SCHED_SCOPE_PRIMARY_ONLY;
  stJob.pcKey = "p_job_1";
  CHECK(DM_OK == sched_schedule(&stJob, &u32JobID));
  stJob.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stJob.pcKey = "l_job_1";
  CHECK(DM_OK == sched_schedule(&stJob, &u32JobID));

  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
  g_stEnv.bProbeEnabled = DM_TRUE;
  g_stEnv.u64ProbeEpoch = 2u;
  snprintf(g_stEnv.acProbePrimary, sizeof(g_stEnv.acProbePrimary), "dev_win11");
  g_stEnv.i64WallMs += 7000LL;
  g_stEnv.u64MonoMs += 1000u;
  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));

  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_FOLLOWER_SYNCED == stSt.eRole);
  CHECK(2u == stSt.u64ClusterEpoch);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_win11"));
  CHECK(0u == sched_active_count(BF_SCHED_SCOPE_PRIMARY_ONLY));
  CHECK(3u == sched_active_count(BF_SCHED_SCOPE_LOCAL_ONLY));
  CHECK(BF_CLUSTER_E_STALE_EPOCH == bf_cluster_check_write_epoch(1u));

  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sched_fini();
  dm_db_close();
  return 0;
}

/* ========================================================================== */
/* 用例 3：选主排序 30>20>10 拒 tier=1、outage 范围与 BF-187 10s 回滚切主     */
/* ========================================================================== */
static int test_case_election_and_bf187_handover(const char *pcDbPath)
{
  bf_biz_cluster_opt_st stOpt;
  bf_cluster_policy_st stPol;
  bf_cluster_node_st stSrv, stWin, stIpad;
  bf_cluster_handover_resp_st stHo;
  bf_cluster_status_st stSt;
  char acWinner[64];

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.i64WallMs = 1764820800000LL;
  g_stEnv.u64MonoMs = 10000u;
  g_stEnv.stBot2.i64BotID = 2;
  snprintf(g_stEnv.stBot2.acVendor, sizeof(g_stEnv.stBot2.acVendor), "claude");
  snprintf(g_stEnv.stBot2.acExecDeviceID, sizeof(g_stEnv.stBot2.acExecDeviceID), "dev_mac");
  g_stEnv.stBot2.i64BindEpoch = 1;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  test__make_opt(&stOpt, "dev_mac", BF_ROLE_TIER_LAPTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  /* outage_timeout_sec 严格校验 60..1800 */
  memset(&stPol, 0, sizeof(stPol));
  snprintf(stPol.acPolicyMode, sizeof(stPol.acPolicyMode), "auto_priority");
  stPol.u32OutageTimeoutSec = 59u;
  CHECK(DM_RANGE == bf_cluster_policy_set(&stPol));
  stPol.u32OutageTimeoutSec = 1801u;
  CHECK(DM_RANGE == bf_cluster_policy_set(&stPol));
  stPol.u32OutageTimeoutSec = 60u;
  CHECK(DM_OK == bf_cluster_policy_set(&stPol));

  /* 选主硬排序：30(服务器) > 20(常开电脑) > 10(普通电脑)，严禁 tier=1 */
  test__make_node(&stSrv, "dev_linux_srv", "desktop", BF_ROLE_TIER_SERVER, DM_TRUE, DM_FALSE, 10u,
                  "[]");
  test__make_node(&stWin, "dev_win11", "desktop", BF_ROLE_TIER_DESKTOP, DM_TRUE, DM_FALSE, 99u,
                  "[]");
  test__make_node(&stIpad, "dev_ipad", "tablet", BF_ROLE_TIER_CONTROL_ONLY, DM_TRUE, DM_FALSE, 999u,
                  "[]");
  CHECK(DM_OK == bf_cluster_node_upsert(&stSrv));
  CHECK(DM_OK == bf_cluster_node_upsert(&stWin));
  CHECK(DM_OK == bf_cluster_node_upsert(&stIpad));

  CHECK(DM_OK == bf_cluster_elect_winner(acWinner, sizeof(acWinner)));
  CHECK(0 == strcmp(acWinner, "dev_linux_srv"));

  /* 仅 iPad 企图晋升/切主均拒返 BF_CLUSTER_E_CAP_UNSUPPORTED(-209008) */
  CHECK(BF_CLUSTER_E_CAP_UNSUPPORTED == bf_cluster_primary_promote("dev_ipad", DM_FALSE, NULL));
  CHECK(BF_CLUSTER_E_CAP_UNSUPPORTED == bf_cluster_primary_handover("dev_ipad", DM_FALSE, &stHo));

  /* BF-187 平滑切主：忙碌未传 wait_idle 返 -209022 */
  g_stEnv.bAnyActiveTurn = DM_TRUE;
  CHECK(BF_CLUSTER_E_BOT_BUSY == bf_cluster_primary_handover("dev_win11", DM_FALSE, &stHo));

  /* 传入 wait_idle=true → pending；P1-4 回归：仍忙碌时 on_all_turns_idle 必须拒返 -209022 */
  CHECK(DM_OK == bf_cluster_primary_handover("dev_win11", DM_TRUE, &stHo));
  CHECK(0 == strcmp(stHo.acState, "pending"));
  CHECK(BF_CLUSTER_E_BOT_BUSY == bf_cluster_on_all_turns_idle());
  /* P1-4 回归：目标掉线后再变空闲，on_all_turns_idle 必须复核目标在线并拒返 -209007 */
  stWin.bOnline = DM_FALSE;
  CHECK(DM_OK == bf_cluster_node_upsert(&stWin));
  g_stEnv.bAnyActiveTurn = DM_FALSE;
  CHECK(BF_CLUSTER_E_DEVICE_OFFLINE == bf_cluster_on_all_turns_idle());
  /* 恢复在线重新发起 wait_idle → 全部空闲后进入 freezing 并冲刷 M3 */
  stWin.bOnline = DM_TRUE;
  CHECK(DM_OK == bf_cluster_node_upsert(&stWin));
  g_stEnv.bAnyActiveTurn = DM_TRUE;
  CHECK(DM_OK == bf_cluster_primary_handover("dev_win11", DM_TRUE, &stHo));
  g_stEnv.bAnyActiveTurn = DM_FALSE;
  CHECK(DM_OK == bf_cluster_on_all_turns_idle());
  CHECK(1u == g_stEnv.u32FlushSyncCalls);
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_HANDOVER_FREEZING == stSt.eRole);
  CHECK(DM_TRUE == stSt.bWriteFrozen);

  /* 冲刷超时 10s 未获 ack → 自动回滚恢复为主并广播 handover_rollback */
  g_stEnv.u64MonoMs += 10000u;
  g_stEnv.i64WallMs += 1000LL;
  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
  CHECK(1u == g_stEnv.u32RollbackEvents);
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_PRIMARY == stSt.eRole);
  CHECK(DM_FALSE == stSt.bWriteFrozen);

  /* 正常切主确认：新主晋升 epoch+1，旧主降备，且 Bot 2 的 exec_device_id 保持不变！ */
  CHECK(DM_OK == bf_cluster_primary_handover("dev_win11", DM_FALSE, &stHo));
  CHECK(0 == strcmp(stHo.acState, "freezing"));
  CHECK(DM_OK == bf_cluster_handover_ack("dev_win11", 2u));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_FOLLOWER_SYNCED == stSt.eRole);
  CHECK(2u == stSt.u64ClusterEpoch);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_win11"));
  CHECK(0 == strcmp(g_stEnv.stBot2.acExecDeviceID, "dev_mac"));
  CHECK(1 == g_stEnv.stBot2.i64BindEpoch);
  CHECK(0u == g_stEnv.u32CommitSwitchCalls);

  /* 降备后验证从机发起 handover 自动透传至当前主设备（BF-187） */
  CHECK(DM_OK == bf_cluster_primary_handover("dev_linux_srv", DM_FALSE, &stHo));
  CHECK(0 == strcmp(stHo.acState, "forwarded"));
  CHECK(1u == g_stEnv.u32ForwardHandoverCalls);

  /* 验证主设备失联 30s 推黄条 + 60s 自动选主（仅 tier>=10 参选；将 dev_linux_srv 设为离线，本机
   * dev_mac(tier=10) 与仅 iPad(tier=1) 竞争胜出） */
  stSrv.bOnline = DM_FALSE;
  stWin.bOnline = DM_FALSE;
  CHECK(DM_OK == bf_cluster_node_upsert(&stSrv));
  CHECK(DM_OK == bf_cluster_node_upsert(&stWin));
  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
  g_stEnv.u64MonoMs += 30000u;
  g_stEnv.i64WallMs += 1000LL;
  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
  CHECK(1u == g_stEnv.u32OutageBannerEvents);
  g_stEnv.u64MonoMs += 30000u;
  g_stEnv.i64WallMs += 1000LL;
  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_PRIMARY == stSt.eRole);
  CHECK(3u == stSt.u64ClusterEpoch);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_mac"));

  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sched_fini();
  dm_db_close();
  return 0;
}

/* ========================================================================== */
/* 用例 4：6427 按 Bot 切换唯一主运行电脑全分支 + 掉线 60s 绝不自动切机       */
/* ========================================================================== */
static int test_case_bot_exec_switch_and_no_autofailover(const char *pcDbPath)
{
  bf_biz_cluster_opt_st stOpt;
  bf_cluster_node_st stWin, stOffice, stOff, stIpad;
  bf_bot_exec_switch_req_st stReq;
  bf_bot_exec_switch_resp_st stResp;
  bf_bot_managed_dev_view_st astViews[8];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.i64WallMs = 1764820800000LL;
  g_stEnv.u64MonoMs = 10000u;
  g_stEnv.stBot2.i64BotID = 2;
  snprintf(g_stEnv.stBot2.acVendor, sizeof(g_stEnv.stBot2.acVendor), "claude");
  snprintf(g_stEnv.stBot2.acExecDeviceID, sizeof(g_stEnv.stBot2.acExecDeviceID), "dev_mac");
  g_stEnv.stBot2.i64BindEpoch = 1;
  g_stEnv.stBot2.u32QueuedCount = 2u;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  test__make_opt(&stOpt, "dev_mac", BF_ROLE_TIER_LAPTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  test__make_node(&stWin, "dev_win11", "desktop", BF_ROLE_TIER_DESKTOP, DM_TRUE, DM_FALSE, 5u,
                  "[{\"vendor\":\"claude\",\"enabled\":true,\"status\":\"ok\"}]");
  test__make_node(&stOffice, "dev_office", "desktop", BF_ROLE_TIER_DESKTOP, DM_TRUE, DM_FALSE, 5u,
                  "[{\"vendor\":\"claude\",\"enabled\":false,\"status\":\"missing\"}]");
  test__make_node(&stOff, "dev_offline", "desktop", BF_ROLE_TIER_DESKTOP, DM_FALSE, DM_FALSE, 5u,
                  "[{\"vendor\":\"claude\",\"enabled\":true,\"status\":\"ok\"}]");
  test__make_node(&stIpad, "dev_ipad", "tablet", BF_ROLE_TIER_CONTROL_ONLY, DM_TRUE, DM_FALSE, 5u,
                  "[]");
  CHECK(DM_OK == bf_cluster_node_upsert(&stWin));
  CHECK(DM_OK == bf_cluster_node_upsert(&stOffice));
  CHECK(DM_OK == bf_cluster_node_upsert(&stOff));
  CHECK(DM_OK == bf_cluster_node_upsert(&stIpad));

  /* 核验绿标 / 蓝灰标 / 控制端能力分类 */
  CHECK(DM_OK == bf_cluster_node_list(2, astViews, 8u, &u32Cnt));
  CHECK(5u == u32Cnt);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(astViews[u32I].acDeviceID, "dev_win11"))
    {
      CHECK(BF_BOT_DEV_HARNESS_READY == astViews[u32I].eBotCap);
    }
    else if (0 == strcmp(astViews[u32I].acDeviceID, "dev_office"))
    {
      CHECK(BF_BOT_DEV_MANAGED_ONLY == astViews[u32I].eBotCap);
    }
    else if (0 == strcmp(astViews[u32I].acDeviceID, "dev_ipad"))
    {
      CHECK(BF_BOT_DEV_CONTROL_ONLY == astViews[u32I].eBotCap);
    }
  }

  /* 1) 无/未启 harness 电脑 → -209021 */
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64BotID = 2;
  snprintf(stReq.acTargetDeviceID, sizeof(stReq.acTargetDeviceID), "dev_office");
  CHECK(BF_CLUSTER_E_HARNESS_NOT_ENABLED == bf_cluster_bot_exec_device_switch(&stReq, &stResp));

  /* 2) 离线电脑 → -209007 */
  snprintf(stReq.acTargetDeviceID, sizeof(stReq.acTargetDeviceID), "dev_offline");
  CHECK(BF_CLUSTER_E_DEVICE_OFFLINE == bf_cluster_bot_exec_device_switch(&stReq, &stResp));

  /* 3) iPad(tier=1) → -209008 */
  snprintf(stReq.acTargetDeviceID, sizeof(stReq.acTargetDeviceID), "dev_ipad");
  CHECK(BF_CLUSTER_E_CAP_UNSUPPORTED == bf_cluster_bot_exec_device_switch(&stReq, &stResp));

  /* 4) 过期 expected_bind_epoch → -209004 */
  snprintf(stReq.acTargetDeviceID, sizeof(stReq.acTargetDeviceID), "dev_win11");
  stReq.bHasExpectedBindEpoch = DM_TRUE;
  stReq.i64ExpectedBindEpoch = 99;
  CHECK(BF_CLUSTER_E_STALE_EPOCH == bf_cluster_bot_exec_device_switch(&stReq, &stResp));

  /* 5) 运行中：reject(-209022) / wait_idle(挂起+空闲切绑) / stop_now(强停即切) */
  g_stEnv.stBot2.bTurnRunning = DM_TRUE;
  stReq.i64ExpectedBindEpoch = 1;
  stReq.eMode = BF_SWITCH_MODE_REJECT;
  CHECK(BF_CLUSTER_E_BOT_BUSY == bf_cluster_bot_exec_device_switch(&stReq, &stResp));

  stReq.eMode = BF_SWITCH_MODE_WAIT_IDLE;
  stReq.bHasExpectedBindEpoch = DM_FALSE;
  CHECK(DM_OK == bf_cluster_bot_exec_device_switch(&stReq, &stResp));
  CHECK(0 == strcmp(stResp.acState, "pending"));
  CHECK(1 == g_stEnv.stBot2.i64BindEpoch);
  /* P1-4 回归：仍在运行中提前调 on_bot_turn_idle 必须拒返 -209022 且不消耗挂起槽 */
  CHECK(BF_CLUSTER_E_BOT_BUSY == bf_cluster_on_bot_turn_idle(2, &stResp));

  /* 当前轮自然结束后原子切绑，bind_epoch->2，旧槽废弃，2 条排队合并拉起 */
  g_stEnv.stBot2.bTurnRunning = DM_FALSE;
  CHECK(DM_OK == bf_cluster_on_bot_turn_idle(2, &stResp));
  CHECK(0 == strcmp(stResp.acState, "committed"));
  CHECK(0 == strcmp(stResp.acExecDeviceID, "dev_win11"));
  CHECK(2 == stResp.i64BindEpoch);
  CHECK(2u == stResp.u32DispatchedQueued);
  CHECK(1u == g_stEnv.u32DiscardSlotCalls);
  CHECK(2 == g_stEnv.i64LastDiscardEpoch);
  CHECK(BF_CLUSTER_E_STALE_EPOCH == bf_cluster_verify_bot_bind_epoch(2, 1));
  CHECK(DM_OK == bf_cluster_verify_bot_bind_epoch(2, 2));

  /* P1-4 回归：先挂起 wait_idle(不带 expected_bind_epoch) -> 期间 stop_now 切走 ->
   * 旧挂起已被清零不再覆写 */
  g_stEnv.stBot2.bTurnRunning = DM_TRUE;
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64BotID = 2;
  snprintf(stReq.acTargetDeviceID, sizeof(stReq.acTargetDeviceID), "dev_win11");
  stReq.eMode = BF_SWITCH_MODE_WAIT_IDLE;
  CHECK(DM_OK == bf_cluster_bot_exec_device_switch(&stReq, &stResp));
  CHECK(0 == strcmp(stResp.acState, "pending"));

  /* stop_now：运行中立即取消旧槽并切回 dev_mac，bind_epoch->3，同时清除旧 wait_idle 挂起槽 */
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64BotID = 2;
  snprintf(stReq.acTargetDeviceID, sizeof(stReq.acTargetDeviceID), "dev_mac");
  stReq.bHasExpectedBindEpoch = DM_TRUE;
  stReq.i64ExpectedBindEpoch = 2;
  stReq.eMode = BF_SWITCH_MODE_STOP_NOW;
  CHECK(DM_OK == bf_cluster_bot_exec_device_switch(&stReq, &stResp));
  CHECK(1u == g_stEnv.u32TurnCancelCalls);
  CHECK(0 == strcmp(stResp.acExecDeviceID, "dev_mac"));
  CHECK(3 == stResp.i64BindEpoch);
  CHECK(DM_OK == bf_cluster_on_bot_turn_idle(2, &stResp));
  CHECK(0 == strcmp(g_stEnv.stBot2.acExecDeviceID, "dev_mac"));
  CHECK(3 == g_stEnv.stBot2.i64BindEpoch);

  /* 再切到 dev_win11(bind_epoch=4)，随后模拟 dev_win11 掉线 60s：铁律绝不自动切机！ */
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64BotID = 2;
  snprintf(stReq.acTargetDeviceID, sizeof(stReq.acTargetDeviceID), "dev_win11");
  CHECK(DM_OK == bf_cluster_bot_exec_device_switch(&stReq, &stResp));
  CHECK(4 == stResp.i64BindEpoch);

  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
  {
    int iSec = 0;
    for (iSec = 0; iSec < 60; iSec++)
    {
      g_stEnv.i64WallMs += 1000LL;
      g_stEnv.u64MonoMs += 1000u;
      CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
    }
  }
  {
    bf_cluster_node_st stCheckNode;
    CHECK(DM_OK == bf_cluster_node_get("dev_win11", &stCheckNode));
    CHECK(DM_FALSE == stCheckNode.bOnline);
    CHECK(g_stEnv.u32ExecOfflineEvents >= 1u);
    /* 核心铁律断言：exec_device_id 与 bind_epoch 绝不自动漂移 */
    CHECK(0 == strcmp(g_stEnv.stBot2.acExecDeviceID, "dev_win11"));
    CHECK(4 == g_stEnv.stBot2.i64BindEpoch);
  }

  test__drain_loop();
  bf_biz_cluster_fini();
  dm_db_close();
  return 0;
}

/* ========================================================================== */
/* 用例 5：无 harness 电脑入纳管清单 + dev.tool.exec(6417) 4 道安全关逐关攻防 */
/* ========================================================================== */
static int test__cluster_tool_exec_sign(dm_in const uint8 au8OriginEdPriv[64],
                                        dm_in const bf_tool_exec_req_st *pstReq,
                                        dm_out uint8 au8SigOut[64])
{
  char acMsg[1536];
  int iN = 0;

  if ((NULL == au8OriginEdPriv) || (NULL == pstReq) || (NULL == au8SigOut) ||
      ('\0' == pstReq->acOriginDeviceID[0]) || ('\0' == pstReq->acTargetDeviceID[0]) ||
      ('\0' == pstReq->acOp[0]) || ('\0' == pstReq->acPayloadSha256[0]) ||
      ('\0' == pstReq->acNonce[0]))
  {
    return DM_INVALID;
  }
  iN = snprintf(acMsg, sizeof(acMsg), "%llu|%lld|%lld|%s|%s|%s|%s|%s|%s",
                (unsigned long long)pstReq->u64ClusterEpoch, (long long)pstReq->i64BotID,
                (long long)pstReq->i64BindEpoch, pstReq->acOriginDeviceID, pstReq->acTargetDeviceID,
                pstReq->acOp, pstReq->acTargetPath, pstReq->acPayloadSha256, pstReq->acNonce);
  if ((iN < 0) || ((size_t)iN >= sizeof(acMsg)))
  {
    return DM_OVERFLOW;
  }
  return dm_crypto_ed25519_sign(au8OriginEdPriv, (const uint8 *)acMsg, (size_t)iN, au8SigOut);
}

static int test_case_managed_and_4_security_gates(const char *pcDbPath)
{
  bf_biz_cluster_opt_st stOpt;
  bf_svc_sec_hooks_st stSecHooks;
  bf_cluster_node_st stOffice, stWin, stIpad;
  bf_bot_managed_item_st stItem;
  bf_cluster_allow_ent_st stAllow;
  bf_tool_exec_req_st stExec;
  bf_tool_exec_resp_st stExecResp;
  bf_cluster_remote_ctrl_resp_st stRcResp;
  bf_sec_todo_cas_ans_st stAns;
  uint8 au8MacPriv[DM_CRYPTO_ED25519_PRIV_LEN];
  uint8 au8MacPub[DM_CRYPTO_ED25519_PUB_LEN];
  uint32 u32ManagedCnt = 0u;

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.i64WallMs = 1764820800000LL;
  g_stEnv.u64MonoMs = 10000u;
  g_stEnv.stBot2.i64BotID = 2;
  snprintf(g_stEnv.stBot2.acVendor, sizeof(g_stEnv.stBot2.acVendor), "claude");
  snprintf(g_stEnv.stBot2.acExecDeviceID, sizeof(g_stEnv.stBot2.acExecDeviceID), "dev_mac");
  g_stEnv.stBot2.i64BindEpoch = 2;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = g_acClusterRunDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  CHECK(DM_OK == bf_svc_sec_init(&stSecHooks));
  test__make_opt(&stOpt, "dev_office", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  stOpt.pcLocalHarnessesJson = "[]";
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  test__make_node(&stOffice, "dev_office", "desktop", BF_ROLE_TIER_DESKTOP, DM_TRUE, DM_FALSE, 1u,
                  "[]");
  test__make_node(&stWin, "dev_win11", "desktop", BF_ROLE_TIER_DESKTOP, DM_TRUE, DM_FALSE, 1u,
                  "[{\"vendor\":\"claude\",\"enabled\":true,\"status\":\"ok\"}]");
  test__make_node(&stIpad, "dev_ipad", "tablet", BF_ROLE_TIER_CONTROL_ONLY, DM_TRUE, DM_FALSE, 1u,
                  "[]");
  CHECK(DM_OK == bf_cluster_node_upsert(&stOffice));
  CHECK(DM_OK == bf_cluster_node_upsert(&stWin));
  CHECK(DM_OK == bf_cluster_node_upsert(&stIpad));

  /* 严禁 tier=1 手机/平板加入纳管清单 */
  memset(&stItem, 0, sizeof(stItem));
  snprintf(stItem.acTargetDeviceID, sizeof(stItem.acTargetDeviceID), "dev_ipad");
  stItem.bEnabled = DM_TRUE;
  stItem.u32ScopeMask = BF_MANAGED_SCOPE_ALL;
  CHECK(BF_CLUSTER_E_CAP_UNSUPPORTED ==
        bf_cluster_bot_managed_devices_set(2, &stItem, 1u, &u32ManagedCnt));

  /* 允许无 harness 电脑 dev_office 加入纳管清单 */
  snprintf(stItem.acTargetDeviceID, sizeof(stItem.acTargetDeviceID), "dev_office");
  CHECK(DM_OK == bf_cluster_bot_managed_devices_set(2, &stItem, 1u, &u32ManagedCnt));
  CHECK(1u == u32ManagedCnt);

  /* 来源电脑 dev_mac 加入集群白名单并生成 Ed25519 密钥对 */
  CHECK(DM_OK == dm_crypto_ed25519_keygen(au8MacPriv, au8MacPub));
  memset(&stAllow, 0, sizeof(stAllow));
  snprintf(stAllow.acDeviceID, sizeof(stAllow.acDeviceID), "dev_mac");
  snprintf(stAllow.acDeviceName, sizeof(stAllow.acDeviceName), "MacBook");
  stAllow.u32RoleTier = BF_ROLE_TIER_LAPTOP;
  test__hex_encode(au8MacPub, sizeof(au8MacPub), stAllow.acEd25519PubHex);
  stAllow.iRevoked = BF_ALLOW_ST_ACTIVE;
  CHECK(DM_OK == bf_cluster_allowlist_add(&stAllow));

  /* 构造基础请求 */
  memset(&stExec, 0, sizeof(stExec));
  stExec.i64BotID = 2;
  stExec.i64ProjID = 10;
  stExec.u64ClusterEpoch = 1u;
  stExec.i64BindEpoch = 2;
  snprintf(stExec.acProjUID, sizeof(stExec.acProjUID), "proj1");
  snprintf(stExec.acOriginDeviceID, sizeof(stExec.acOriginDeviceID), "dev_mac");
  snprintf(stExec.acTargetDeviceID, sizeof(stExec.acTargetDeviceID), "dev_win11");
  snprintf(stExec.acOp, sizeof(stExec.acOp), "file.read");
  snprintf(stExec.acTargetPath, sizeof(stExec.acTargetPath), "/workspace/proj1/README.md");
  snprintf(stExec.acPayloadSha256, sizeof(stExec.acPayloadSha256),
           "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  snprintf(stExec.acNonce, sizeof(stExec.acNonce), "nonce-001");
  CHECK(DM_OK == test__cluster_tool_exec_sign(au8MacPriv, &stExec, stExec.au8Sig));
  stExec.bHasSig = DM_TRUE;

  /* 关 1：向未纳管电脑 dev_win11 发起 → BF_CLUSTER_E_NOT_MANAGED(-209023) */
  CHECK(BF_CLUSTER_E_NOT_MANAGED == bf_cluster_dev_tool_exec(&stExec, &stExecResp));

  /* 切换目标为已纳管无 harness 电脑 dev_office */
  snprintf(stExec.acTargetDeviceID, sizeof(stExec.acTargetDeviceID), "dev_office");
  CHECK(DM_OK == test__cluster_tool_exec_sign(au8MacPriv, &stExec, stExec.au8Sig));

  /* 关 2a：P0-4 回归——epoch==0 绝不短路、过期 bind_epoch/错发起机拒返 -209004 */
  stExec.u64ClusterEpoch = 0u;
  CHECK(BF_CLUSTER_E_STALE_EPOCH == bf_cluster_dev_tool_exec(&stExec, &stExecResp));
  stExec.u64ClusterEpoch = 1u;
  stExec.i64BindEpoch = 1;
  CHECK(BF_CLUSTER_E_STALE_EPOCH == bf_cluster_dev_tool_exec(&stExec, &stExecResp));
  stExec.i64BindEpoch = 2;
  /* 篡改 target_path 但不重签 → Ed25519 验签失败返 -209010（证明路径已纳入签名） */
  snprintf(stExec.acTargetPath, sizeof(stExec.acTargetPath), "/workspace/proj1/TAMPER.md");
  CHECK(BF_CLUSTER_E_REMOTE_EXEC_DENIED == bf_cluster_dev_tool_exec(&stExec, &stExecResp));
  snprintf(stExec.acTargetPath, sizeof(stExec.acTargetPath), "/workspace/proj1/README.md");
  /* 空 nonce 拒返 -209010 */
  stExec.acNonce[0] = '\0';
  CHECK(BF_CLUSTER_E_REMOTE_EXEC_DENIED == bf_cluster_dev_tool_exec(&stExec, &stExecResp));
  snprintf(stExec.acNonce, sizeof(stExec.acNonce), "nonce-001");
  /* 篡改 Ed25519 签名 → BF_CLUSTER_E_REMOTE_EXEC_DENIED(-209010) */
  stExec.au8Sig[0] ^= 0xFFu;
  CHECK(BF_CLUSTER_E_REMOTE_EXEC_DENIED == bf_cluster_dev_tool_exec(&stExec, &stExecResp));
  stExec.au8Sig[0] ^= 0xFFu;

  /* 关 2b：撤销中态 → BF_CLUSTER_E_REVOKE_PENDING(-209013)；已撤销 → -209010 */
  stAllow.iRevoked = BF_ALLOW_ST_REVOKE_PENDING;
  CHECK(DM_OK == bf_cluster_allowlist_add(&stAllow));
  CHECK(BF_CLUSTER_E_REVOKE_PENDING == bf_cluster_dev_tool_exec(&stExec, &stExecResp));
  CHECK(DM_OK == bf_cluster_allowlist_revoke("dev_mac"));
  CHECK(BF_CLUSTER_E_REMOTE_EXEC_DENIED == bf_cluster_dev_tool_exec(&stExec, &stExecResp));
  /* 恢复白名单激活态继续测试第 3/4 关 */
  stAllow.iRevoked = BF_ALLOW_ST_ACTIVE;
  CHECK(DM_OK == bf_cluster_allowlist_add(&stAllow));

  /* 关 3：越界路径（/etc/passwd、..、%2e）→ BF_TOOL_E_PATH_ESCAPE(-206002) */
  snprintf(stExec.acTargetPath, sizeof(stExec.acTargetPath), "/etc/passwd");
  snprintf(stExec.acNonce, sizeof(stExec.acNonce), "nonce-002");
  CHECK(DM_OK == test__cluster_tool_exec_sign(au8MacPriv, &stExec, stExec.au8Sig));
  CHECK(BF_TOOL_E_PATH_ESCAPE == bf_cluster_dev_tool_exec(&stExec, &stExecResp));

  snprintf(stExec.acTargetPath, sizeof(stExec.acTargetPath), "/workspace/proj1/../secret");
  snprintf(stExec.acNonce, sizeof(stExec.acNonce), "nonce-003");
  CHECK(DM_OK == test__cluster_tool_exec_sign(au8MacPriv, &stExec, stExec.au8Sig));
  CHECK(BF_TOOL_E_PATH_ESCAPE == bf_cluster_dev_tool_exec(&stExec, &stExecResp));

  /* 关 3 合法路径 + 只读 file.read：直接放行；同一 nonce 二次重放拒返 -209010 */
  snprintf(stExec.acTargetPath, sizeof(stExec.acTargetPath), "/workspace/proj1/src/a.c");
  snprintf(stExec.acNonce, sizeof(stExec.acNonce), "nonce-004");
  CHECK(DM_OK == test__cluster_tool_exec_sign(au8MacPriv, &stExec, stExec.au8Sig));
  CHECK(DM_OK == bf_cluster_dev_tool_exec(&stExec, &stExecResp));
  CHECK(DM_TRUE == stExecResp.bAllowed);
  CHECK(BF_CLUSTER_E_REMOTE_EXEC_DENIED == bf_cluster_dev_tool_exec(&stExec, &stExecResp));

  /* 关 4a：BF-675 默认开启后，显式关闭 allow_desktop_takeover 须硬拦 cua.action 返 DM_PERM(-100008)
   */
  CHECK(DM_OK == bf_cluster_remote_control_policy(BF_CLUSTER_ROLE_UI, "set", DM_FALSE, &stRcResp));
  snprintf(stExec.acOp, sizeof(stExec.acOp), "cua.action");
  snprintf(stExec.acNonce, sizeof(stExec.acNonce), "nonce-005");
  CHECK(DM_OK == test__cluster_tool_exec_sign(au8MacPriv, &stExec, stExec.au8Sig));
  CHECK(DM_PERM == bf_cluster_dev_tool_exec(&stExec, &stExecResp));

  /* 开启远控总开关，但本机人工 2000ms 内活跃 → BF_TOOL_E_TAKEOVER_ACTIVE(-206004) */
  CHECK(DM_OK == bf_cluster_remote_control_policy(BF_CLUSTER_ROLE_UI, "set", DM_TRUE, &stRcResp));
  g_stEnv.bUserActive = DM_TRUE;
  snprintf(stExec.acNonce, sizeof(stExec.acNonce), "nonce-006");
  CHECK(DM_OK == test__cluster_tool_exec_sign(au8MacPriv, &stExec, stExec.au8Sig));
  CHECK(BF_TOOL_E_TAKEOVER_ACTIVE == bf_cluster_dev_tool_exec(&stExec, &stExecResp));
  g_stEnv.bUserActive = DM_FALSE;

  /* 关 4b：高危 file.write 未授权 → 挂起 M4 审批待办（DM_BUSY + todo_id） */
  snprintf(stExec.acOp, sizeof(stExec.acOp), "file.write");
  snprintf(stExec.acNonce, sizeof(stExec.acNonce), "nonce-007");
  CHECK(DM_OK == test__cluster_tool_exec_sign(au8MacPriv, &stExec, stExec.au8Sig));
  CHECK(DM_BUSY == bf_cluster_dev_tool_exec(&stExec, &stExecResp));
  CHECK(DM_TRUE == stExecResp.bPendingApproval);
  CHECK('\0' != stExecResp.acTodoID[0]);

  /* 人类在 M4 批准 allow_always 后带新 nonce 复调 4 道关直接放行 */
  memset(&stAns, 0, sizeof(stAns));
  stAns.pcTodoID = stExecResp.acTodoID;
  stAns.pcAction = "allow_always";
  stAns.bIsHuman = DM_TRUE;
  CHECK(DM_OK == gate_todo_answer_cas(&stAns));
  test__drain_loop();
  snprintf(stExec.acNonce, sizeof(stExec.acNonce), "nonce-008");
  CHECK(DM_OK == test__cluster_tool_exec_sign(au8MacPriv, &stExec, stExec.au8Sig));
  CHECK(DM_OK == bf_cluster_dev_tool_exec(&stExec, &stExecResp));
  CHECK(DM_TRUE == stExecResp.bAllowed);
  CHECK(DM_FALSE == stExecResp.bPendingApproval);

  /* P0-4 第 3 关 fail-closed 回归：未注册 pfCheckWorkspacePath 时任何路径必须拒返 -206002 */
  bf_biz_cluster_fini();
  stOpt.pfCheckWorkspacePath = NULL;
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  CHECK(DM_OK == bf_cluster_node_upsert(&stOffice));
  CHECK(DM_OK == bf_cluster_bot_managed_devices_set(2, &stItem, 1u, &u32ManagedCnt));
  CHECK(DM_OK == bf_cluster_allowlist_add(&stAllow));
  snprintf(stExec.acOp, sizeof(stExec.acOp), "file.read");
  snprintf(stExec.acTargetPath, sizeof(stExec.acTargetPath), "/tmp/not_etc.txt");
  snprintf(stExec.acNonce, sizeof(stExec.acNonce), "nonce-009");
  CHECK(DM_OK == test__cluster_tool_exec_sign(au8MacPriv, &stExec, stExec.au8Sig));
  CHECK(BF_TOOL_E_PATH_ESCAPE == bf_cluster_dev_tool_exec(&stExec, &stExecResp));

  dm_crypto_zero(au8MacPriv, sizeof(au8MacPriv));
  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sec_fini();
  dm_db_close();
  return 0;
}

/* ========================================================================== */
/* 用例 6：Wave 2 局域网 UDP 信标发现（启停无泄漏 + 邻居发现 + 自环忽略）      */
/* ========================================================================== */
static int test_case_lan_udp_beacon_discovery(const char *pcDbPath)
{
  bf_biz_cluster_opt_st stOpt;
  bf_cluster_node_st stFound;
  bool_t bWantReply = DM_FALSE;
  char acNonce[64];
  char acTag[40];
  char acEnrollReq[256];
  char acPeerBeacon[512];
  char acWrongTagBeacon[512];
  char acSelfBeacon[512];
  int iRc = DM_OK;

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.i64WallMs = 1764820800000LL;
  g_stEnv.u64MonoMs = 10000u;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  test__make_opt(&stOpt, "dev_mac_lan", BF_ROLE_TIER_LAPTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  /* BF-300: 未登录前必须拒收一切 LAN 信标，严禁写 dev_node */
  (void)snprintf(
      acWrongTagBeacon, sizeof(acWrongTagBeacon),
      "{\"kind\":\"bf_lan_beacon\",\"v\":3,\"group_tag\":\"00000000000000000000000000000000\","
      "\"device_id\":\"dev_lan_unauth\",\"name\":\"Stranger\",\"os\":\"linux\","
      "\"form_factor\":\"desktop\",\"role_tier\":20,\"cluster_epoch\":1}");
  CHECK(DM_PERM == bf_cluster_lan_handle_beacon_json(acWrongTagBeacon, strlen(acWrongTagBeacon),
                                                     "192.168.10.99", &bWantReply, acNonce,
                                                     sizeof(acNonce)));
  CHECK(DM_NOT_FOUND == bf_cluster_node_get("dev_lan_unauth", &stFound));

  /* 登录账号并获取 D3 HKDF group_tag */
  (void)snprintf(acEnrollReq, sizeof(acEnrollReq),
                 "{\"action\":\"login\",\"account_name\":\"lan_user@test\",\"passphrase\":\"secret-"
                 "pass-300\"}");
  CHECK(DM_OK ==
        bf_cluster_enroll_rpc(DM_FRAME_F_SENSITIVE, acEnrollReq, strlen(acEnrollReq), NULL));
  memset(acTag, 0, sizeof(acTag));
  CHECK(DM_OK == bf_cluster_lan_group_tag_get(acTag, sizeof(acTag)));
  CHECK(32u == strlen(acTag));

  /* 启动与停止 UDP 信标（在受限沙箱端口冲突时也允许降级但不崩不漏） */
  iRc = bf_cluster_lan_beacon_start(0u);
  CHECK((DM_OK == iRc) || (DM_IO == iRc) || (DM_PERM == iRc));
  bf_cluster_lan_beacon_stop();

  /* 异账号 group_tag 不匹配：直接丢弃，严禁写入 dev_node */
  CHECK(DM_PERM == bf_cluster_lan_handle_beacon_json(acWrongTagBeacon, strlen(acWrongTagBeacon),
                                                     "192.168.10.99", &bWantReply, acNonce,
                                                     sizeof(acNonce)));
  CHECK(DM_NOT_FOUND == bf_cluster_node_get("dev_lan_unauth", &stFound));

  /* 同账号 group_tag 匹配：自动发现节点并写入 addr_lan + online=true */
  (void)snprintf(acPeerBeacon, sizeof(acPeerBeacon),
                 "{\"kind\":\"bf_lan_beacon\",\"v\":3,\"group_tag\":\"%s\","
                 "\"device_id\":\"dev_lan_peer_9\",\"name\":\"Studio Mac\",\"os\":\"macos\","
                 "\"form_factor\":\"desktop\",\"role_tier\":20,\"cluster_epoch\":1}",
                 acTag);
  (void)snprintf(acSelfBeacon, sizeof(acSelfBeacon),
                 "{\"kind\":\"bf_lan_beacon\",\"v\":3,\"group_tag\":\"%s\","
                 "\"device_id\":\"dev_mac_lan\",\"name\":\"Self\",\"os\":\"macos\","
                 "\"form_factor\":\"desktop\",\"role_tier\":10,\"cluster_epoch\":1}",
                 acTag);
  memset(acNonce, 0, sizeof(acNonce));
  CHECK(DM_OK == bf_cluster_lan_handle_beacon_json(acPeerBeacon, strlen(acPeerBeacon),
                                                   "192.168.10.42", &bWantReply, acNonce,
                                                   sizeof(acNonce)));
  /* 注入本机自环信标包：必须安全忽略 */
  CHECK(DM_OK == bf_cluster_lan_handle_beacon_json(acSelfBeacon, strlen(acSelfBeacon), "127.0.0.1",
                                                   &bWantReply, acNonce, sizeof(acNonce)));

  memset(&stFound, 0, sizeof(stFound));
  CHECK(DM_OK == bf_cluster_node_get("dev_lan_peer_9", &stFound));
  CHECK(0 == strcmp(stFound.acAddrLan, "192.168.10.42"));
  CHECK(DM_TRUE == stFound.bOnline);
  CHECK(0 == strcmp(stFound.acName, "Studio Mac"));

  test__drain_loop();
  bf_biz_cluster_fini();
  dm_db_close();
  return 0;
}

static int test_case_bf354_host_dedup_and_remove(const char *pcDbPath)
{
  bf_biz_cluster_opt_st stOpt;
  bf_cluster_node_st stOldWin;
  bf_cluster_node_st stNewWin;
  bf_cluster_node_st stLoopOff;
  bf_cluster_node_st stMacOff;
  bf_cluster_node_st stProbe;

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.i64WallMs = 1764820800000LL;
  g_stEnv.u64MonoMs = 10000u;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  test__make_opt(&stOpt, "dev_mac_main", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  /* 1. Seed 3 offline nodes: same IP+OS (should dedup), same IP+other OS (keep), loopback (keep) */
  test__make_node(&stOldWin, "dev_win_old", "desktop", BF_ROLE_TIER_DESKTOP, DM_FALSE, DM_FALSE, 1u,
                  "[]");
  snprintf(stOldWin.acOs, sizeof(stOldWin.acOs), "windows");
  snprintf(stOldWin.acAddrLan, sizeof(stOldWin.acAddrLan), "192.168.1.88:41689");
  stOldWin.i64LastSeenMs = g_stEnv.i64WallMs - 60000LL;
  CHECK(DM_OK == bf_cluster_node_upsert(&stOldWin));

  test__make_node(&stMacOff, "dev_mac_other", "desktop", BF_ROLE_TIER_DESKTOP, DM_FALSE, DM_FALSE,
                  1u, "[]");
  snprintf(stMacOff.acOs, sizeof(stMacOff.acOs), "mac");
  snprintf(stMacOff.acAddrLan, sizeof(stMacOff.acAddrLan), "192.168.1.88:41689");
  stMacOff.i64LastSeenMs = g_stEnv.i64WallMs - 60000LL;
  CHECK(DM_OK == bf_cluster_node_upsert(&stMacOff));

  test__make_node(&stLoopOff, "dev_loop_off", "desktop", BF_ROLE_TIER_DESKTOP, DM_FALSE, DM_FALSE,
                  1u, "[]");
  snprintf(stLoopOff.acOs, sizeof(stLoopOff.acOs), "windows");
  snprintf(stLoopOff.acAddrLan, sizeof(stLoopOff.acAddrLan), "127.0.0.1:41689");
  stLoopOff.i64LastSeenMs = g_stEnv.i64WallMs - 60000LL;
  CHECK(DM_OK == bf_cluster_node_upsert(&stLoopOff));
  test__drain_loop();

  /* 2. Upsert new online Windows node on 192.168.1.88 -> dev_win_old auto-deduped, others kept */
  test__make_node(&stNewWin, "dev_win_new", "desktop", BF_ROLE_TIER_DESKTOP, DM_TRUE, DM_FALSE, 2u,
                  "[]");
  snprintf(stNewWin.acOs, sizeof(stNewWin.acOs), "windows");
  snprintf(stNewWin.acAddrLan, sizeof(stNewWin.acAddrLan), "192.168.1.88:41695");
  stNewWin.i64LastSeenMs = g_stEnv.i64WallMs;
  CHECK(DM_OK == bf_cluster_node_upsert(&stNewWin));
  test__drain_loop();

  CHECK(DM_NOT_FOUND == bf_cluster_node_get("dev_win_old", &stProbe));
  CHECK(DM_OK == bf_cluster_node_get("dev_win_new", &stProbe));
  CHECK(DM_OK == bf_cluster_node_get("dev_mac_other", &stProbe));
  CHECK(DM_OK == bf_cluster_node_get("dev_loop_off", &stProbe));

  /* 3. Manual remove: rejects local & online, succeeds on offline */
  CHECK(DM_PERM == bf_cluster_node_remove("dev_mac_main"));
  CHECK(DM_BUSY == bf_cluster_node_remove("dev_win_new"));
  CHECK(DM_OK == bf_cluster_node_remove("dev_mac_other"));
  test__drain_loop();
  CHECK(DM_NOT_FOUND == bf_cluster_node_get("dev_mac_other", &stProbe));

  test__drain_loop();
  bf_biz_cluster_fini();
  dm_db_close();
  return 0;
}

static int test__bf366_ser_dev_node_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  char **ppcOut = (char **)pvUser;
  bf__sync_entity_st *pstEnt = sync__find_entity("dev_node");
  if ((NULL == pstEnt) || (NULL == pstEnt->stReg.pfSerialize))
  {
    return DM_NOT_FOUND;
  }
  return pstEnt->stReg.pfSerialize(pstDb, "dev_peer_366", ppcOut, pstEnt->stReg.pvCtx);
}

static void test__bf366_ser_done(dm_in int iRc, dm_io void *pvUser)
{
  (void)iRc;
  (void)pvUser;
}

static int test_case_bf366_heartbeat_no_storm_and_mark_offline(const char *pcDbPath)
{
  bf_biz_cluster_opt_st stOpt;
  bf_svc_sync_opt_st stSyncOpt;
  bf_cluster_node_st stPeer;
  bf_cluster_node_st stGot;
  char *pcJson = NULL;
  uint32 u32BaseDirty = 0u;
  int i = 0;

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.i64WallMs = 1764820800000LL;
  g_stEnv.u64MonoMs = 10000u;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_mac_366";
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  test__make_opt(&stOpt, "dev_mac_366", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  test__make_node(&stPeer, "dev_peer_366", "desktop", BF_ROLE_TIER_DESKTOP, DM_TRUE, DM_FALSE, 1u,
                  "[]");
  snprintf(stPeer.acAddrLan, sizeof(stPeer.acAddrLan), "192.168.1.5:41689");
  CHECK(DM_OK == bf_cluster_node_upsert(&stPeer));
  test__drain_loop();

  /* Record dirty count after initial insert, then fire 10 heartbeats + same-meta upserts */
  u32BaseDirty = sync_dirty_count();
  for (i = 0; i < 10; i++)
  {
    g_stEnv.i64WallMs += 5000LL;
    CHECK(DM_OK == bf_cluster_node_heartbeat("dev_peer_366", (uint32)(2 + i), 1u));
    stPeer.i64LastSeenMs = g_stEnv.i64WallMs;
    stPeer.u32RttMs = (uint32)(5 + i);
    CHECK(DM_OK == bf_cluster_node_upsert(&stPeer));
  }
  CHECK(sync_dirty_count() == u32BaseDirty);

  /* dev_node sync serialization must strip volatile rtt_ms and last_seen_ms */
  test__drain_loop();
  CHECK(DM_OK == dm_db_submit(test__bf366_ser_dev_node_job, test__bf366_ser_done, &pcJson));
  test__drain_loop();
  CHECK(NULL != pcJson);
  CHECK(NULL == strstr(pcJson, "\"rtt_ms\""));
  CHECK(NULL == strstr(pcJson, "\"last_seen_ms\""));
  dm_free_tag(pcJson);
  pcJson = NULL;

  /* Explicit mark_offline flips bOnline -> false and triggers reconcile */
  CHECK(DM_OK == bf_cluster_node_mark_offline("dev_peer_366"));
  memset(&stGot, 0, sizeof(stGot));
  CHECK(DM_OK == bf_cluster_node_get("dev_peer_366", &stGot));
  CHECK(DM_FALSE == stGot.bOnline);

  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  dm_db_close();
  return 0;
}

typedef struct test_bf384_hash_chk
{
  const char *pcDeviceID;
  const char *pcPlainTok;
  bool_t bFound;
  bool_t bHasPlaintext;
  char acStoredHash[65];
} test_bf384_hash_chk_st;

static int test__bf384_check_db_hash_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  test_bf384_hash_chk_st *pstC = (test_bf384_hash_chk_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT session_token_hash FROM dev_cluster_allowlist WHERE device_id=?1;",
                 &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pstC->pcDeviceID, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcH = dm_db_col_text(pstS, 0);
      pstC->bFound = DM_TRUE;
      snprintf(pstC->acStoredHash, sizeof(pstC->acStoredHash), "%s", (NULL != pcH) ? pcH : "");
      if ((NULL != pcH) && (0 == strcmp(pcH, pstC->pcPlainTok)))
      {
        pstC->bHasPlaintext = DM_TRUE;
      }
    }
    dm_db_finalize(pstS);
  }
  return DM_OK;
}

static int test_case_bf382_and_bf384_sync_and_token(const char *pcDbPath)
{
  bf_biz_cluster_opt_st stOpt;
  bf_svc_sync_opt_st stSyncOpt;
  bf_cluster_node_st stPeer;
  bf_cluster_node_st stProbe;
  char acTok[65];
  char acDevOut[BF_CLUSTER_DEV_ID_CAP];
  test_bf384_hash_chk_st stChk;

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.i64WallMs = 1764820800000LL;
  g_stEnv.u64MonoMs = 10000u;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_mac_p";
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  test__make_opt(&stOpt, "dev_mac_p", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  /* BF-384: 签发持久化令牌 -> 库内仅存 SHA-256 哈希 -> 完全关库重启后仍有效 -> 吊销即失效 */
  memset(acTok, 0, sizeof(acTok));
  memset(acDevOut, 0, sizeof(acDevOut));
  CHECK(DM_OK == bf_cluster_session_token_issue("ipad_pro_1", "iPad Pro", BF_ROLE_TIER_CONTROL_ONLY,
                                                acTok, sizeof(acTok), acDevOut, sizeof(acDevOut)));
  CHECK(64u == strlen(acTok));
  CHECK(0 == strcmp(acDevOut, "ipad_pro_1"));
  CHECK(DM_TRUE == bf_cluster_session_token_verify(acTok));
  test__drain_loop();

  memset(&stChk, 0, sizeof(stChk));
  stChk.pcDeviceID = "ipad_pro_1";
  stChk.pcPlainTok = acTok;
  CHECK(DM_OK == dm_db_submit(test__bf384_check_db_hash_job, NULL, &stChk));
  test__drain_loop();
  CHECK(DM_TRUE == stChk.bFound);
  CHECK(DM_FALSE == stChk.bHasPlaintext);
  CHECK(64u == strlen(stChk.acStoredHash));

  /* BF-384 N-4: 已有同 device_id 更新 allowlist 且新入参无 session_token_hash 时不得冲掉原哈希 */
  {
    bf_cluster_allow_ent_st stMetaUpd;
    memset(&stMetaUpd, 0, sizeof(stMetaUpd));
    snprintf(stMetaUpd.acDeviceID, sizeof(stMetaUpd.acDeviceID), "ipad_pro_1");
    snprintf(stMetaUpd.acDeviceName, sizeof(stMetaUpd.acDeviceName), "iPad Pro Updated");
    stMetaUpd.u32RoleTier = BF_ROLE_TIER_CONTROL_ONLY;
    snprintf(stMetaUpd.acEd25519PubHex, sizeof(stMetaUpd.acEd25519PubHex),
             "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20");
    stMetaUpd.iRevoked = BF_ALLOW_ST_ACTIVE;
    CHECK(DM_OK == bf_cluster_allowlist_add(&stMetaUpd));
    CHECK(DM_TRUE == bf_cluster_session_token_verify(acTok));
    test__drain_loop();
  }

  /* BF-382: 本地 dev_node 记录 addr_lan，同步回放远端携带不同 addr_lan 的增量不得覆盖本地 addr_lan
   */
  test__make_node(&stPeer, "dev_win_s", "desktop", BF_ROLE_TIER_DESKTOP, DM_TRUE, DM_FALSE, 5u,
                  "[]");
  snprintf(stPeer.acAddrLan, sizeof(stPeer.acAddrLan), "192.168.1.50:41689");
  stPeer.i64UpdatedMs = g_stEnv.i64WallMs;
  CHECK(DM_OK == bf_cluster_node_upsert(&stPeer));
  test__drain_loop();

  /* 完全重启核心（关闭 DB 并重新打开加载）验证持久化令牌 survive restart */
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  dm_db_close();

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  CHECK(DM_TRUE == bf_cluster_session_token_verify(acTok));
  CHECK(DM_OK == bf_cluster_node_get("dev_win_s", &stProbe));
  CHECK(0 == strcmp(stProbe.acAddrLan, "192.168.1.50:41689"));
  CHECK(DM_OK == bf_cluster_session_token_revoke_by_token(acTok));
  CHECK(DM_FALSE == bf_cluster_session_token_verify(acTok));

  dm_crypto_zero(acTok, sizeof(acTok));
  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  dm_db_close();
  return 0;
}

typedef struct test_bf380_usage_wait
{
  int iPending;
  int iRc;
  bf_usage_summary_st stSum;
  uint32 u32Turns;
} test_bf380_usage_wait_st;

static void test__bf380_op_done(dm_in int iRc, dm_io void *pvUser)
{
  test_bf380_usage_wait_st *pstW = (test_bf380_usage_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending--;
}

static void test__bf380_turns_done(dm_in int iRc, dm_in const bf_usage_query_res_st *pstRes,
                                   dm_io void *pvUser)
{
  test_bf380_usage_wait_st *pstW = (test_bf380_usage_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstRes)
  {
    pstW->stSum = pstRes->stSum;
    pstW->u32Turns = pstRes->u32Count;
  }
  pstW->iPending--;
}

typedef struct test_bf380_export_ctx
{
  char acUsageSha[65];
  uint32 u32UsageCount;
  char acBudgetSha[65];
  uint32 u32BudgetCount;
  char *pcDeltaJson;
  int iRc;
  int iPending;
} test_bf380_export_ctx_st;

static int test__bf380_export_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  test_bf380_export_ctx_st *pstC = (test_bf380_export_ctx_st *)pvUser;
  char *pcUsageUids = NULL;
  char *pcBudgetUids = NULL;
  char *pcU1 = NULL;
  char *pcU2 = NULL;
  char *pcBdg = NULL;
  int iRc = usage_sync_usage_digest_db(pstDb, pstC->acUsageSha, &pstC->u32UsageCount, &pcUsageUids);
  if (DM_OK == iRc)
  {
    iRc =
        usage_sync_budget_digest_db(pstDb, pstC->acBudgetSha, &pstC->u32BudgetCount, &pcBudgetUids);
  }
  if (DM_OK == iRc)
  {
    iRc = usage_sync_usage_serialize_db(pstDb, "dev_mac_p:1:10:101", &pcU1);
  }
  if (DM_OK == iRc)
  {
    iRc = usage_sync_usage_serialize_db(pstDb, "dev_mac_p:1:10:102", &pcU2);
  }
  if (DM_OK == iRc)
  {
    iRc = usage_sync_budget_serialize_db(pstDb, "global:0:daily", &pcBdg);
  }
  if ((DM_OK == iRc) && (NULL != pcU1) && (NULL != pcU2) && (NULL != pcBdg))
  {
    size_t uNeed = strlen(pcU1) + strlen(pcU2) + strlen(pcBdg) + 512u;
    pstC->pcDeltaJson = (char *)dm_malloc_tag(uNeed, DM_MEM_TAG_SCENARIO);
    if (NULL == pstC->pcDeltaJson)
    {
      iRc = DM_ALLOC;
    }
    else
    {
      (void)snprintf(pstC->pcDeltaJson, uNeed,
                     "{\"type\":\"delta\",\"epoch\":1,\"seq\":1,\"items\":["
                     "{\"entity_type\":\"acct_usage\",\"uid\":\"dev_mac_p:1:10:101\",\"op\":"
                     "\"put\",\"payload\":%s},"
                     "{\"entity_type\":\"acct_usage\",\"uid\":\"dev_mac_p:1:10:102\",\"op\":"
                     "\"put\",\"payload\":%s},"
                     "{\"entity_type\":\"acct_budget\",\"uid\":\"global:0:daily\",\"op\":\"put\","
                     "\"payload\":%s}"
                     "]}",
                     pcU1, pcU2, pcBdg);
    }
  }
  if (NULL != pcUsageUids)
    dm_free_tag(pcUsageUids);
  if (NULL != pcBudgetUids)
    dm_free_tag(pcBudgetUids);
  if (NULL != pcU1)
    dm_free_tag(pcU1);
  if (NULL != pcU2)
    dm_free_tag(pcU2);
  if (NULL != pcBdg)
    dm_free_tag(pcBdg);
  pstC->iRc = iRc;
  return iRc;
}

static void test__bf380_export_done(dm_in int iRc, dm_io void *pvUser)
{
  test_bf380_export_ctx_st *pstC = (test_bf380_export_ctx_st *)pvUser;
  if (DM_OK != iRc)
  {
    pstC->iRc = iRc;
  }
  pstC->iPending--;
}

typedef struct test_bf380_apply_ctx
{
  const char *pcDeltaJson;
  int iRc;
  uint32 u32Applied;
  uint32 u32Changed;
  char acUsageSha[65];
  uint32 u32UsageCount;
  int iPending;
} test_bf380_apply_ctx_st;

static int test__bf380_apply_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  test_bf380_apply_ctx_st *pstA = (test_bf380_apply_ctx_st *)pvUser;
  char *pcUids = NULL;
  pstA->iRc =
      sync_apply_delta_frame(pstDb, "dev_mac_p", pstA->pcDeltaJson, strlen(pstA->pcDeltaJson));
  pstA->u32Applied = g_stSync.u32LastDeltaApplied;
  pstA->u32Changed = g_stSync.u32LastDeltaChanged;
  if (DM_OK == pstA->iRc)
  {
    (void)usage_sync_usage_digest_db(pstDb, pstA->acUsageSha, &pstA->u32UsageCount, &pcUids);
  }
  if (NULL != pcUids)
  {
    dm_free_tag(pcUids);
  }
  return pstA->iRc;
}

static void test__bf380_apply_done(dm_in int iRc, dm_io void *pvUser)
{
  test_bf380_apply_ctx_st *pstA = (test_bf380_apply_ctx_st *)pvUser;
  if (DM_OK != iRc)
  {
    pstA->iRc = iRc;
  }
  sync_drain_main_pending();
  pstA->iPending--;
}

static int test_case_bf380_usage_and_budget_sync(dm_in const char *pcPriDb,
                                                 dm_in const char *pcSecDb)
{
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_cluster_opt_st stOpt;
  bf_usage_budget_cfg_st stBdg;
  bf_usage_turn_in_st stT1;
  bf_usage_turn_in_st stT2;
  test_bf380_usage_wait_st stW;
  test_bf380_export_ctx_st stExp;
  test_bf380_apply_ctx_st stApp;
  bf_usage_budget_cfg_st stGotBdg;
  double dSpent = 0.0;

  /* 1. 主节点记账 2 轮用量 + 设全局日预算 -> 导出 M3 增量帧与摘要 */
  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.i64WallMs = 1764820800000LL;
  g_stEnv.u64MonoMs = 10000u;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcPriDb));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_mac_p";
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  CHECK(DM_OK == bf_svc_usage_init(NULL));
  bf_cluster_wire_usage_sync();
  test__make_opt(&stOpt, "dev_mac_p", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  memset(&stBdg, 0, sizeof(stBdg));
  stBdg.pcScopeType = "global";
  stBdg.i64ScopeID = 0;
  stBdg.pcPeriod = "daily";
  stBdg.dWarnUsd = 5.0;
  stBdg.dBlockUsd = 20.0;
  stBdg.i64WarnTokens = 500000;
  stBdg.bEnabled = DM_TRUE;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  CHECK(DM_OK == usage_budget_set(&stBdg, test__bf380_op_done, &stW));
  test__drain_loop();
  CHECK((0 == stW.iPending) && (DM_OK == stW.iRc));

  memset(&stT1, 0, sizeof(stT1));
  stT1.i64TurnID = 101;
  stT1.i64ProjID = 1;
  stT1.i64ConvID = 10;
  stT1.i64BotID = 2;
  stT1.pcDeviceID = "dev_mac_p";
  stT1.pcVendor = "claude";
  stT1.pcModel = "claude-sonnet-4-5";
  stT1.i64RawInputTokens = 10000;
  stT1.i64RawOutputTokens = 2000;
  stT1.i64RawCacheReadTokens = 3000;
  stT1.dUpstreamCostUsd = 1.25;
  stT1.i64StartMs = 1000;
  stT1.i64FirstChunkMs = 1250;
  stT1.i64EndMs = 3250;
  stT1.bAlreadyNormalized = DM_TRUE;
  stT1.pcDataSource = "acp";
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  CHECK(DM_OK == usage_record_turn_async(&stT1, test__bf380_op_done, &stW));
  test__drain_loop();
  CHECK((0 == stW.iPending) && (DM_OK == stW.iRc));

  memset(&stT2, 0, sizeof(stT2));
  stT2.i64TurnID = 102;
  stT2.i64ProjID = 1;
  stT2.i64ConvID = 10;
  stT2.i64BotID = 3;
  stT2.pcDeviceID = "dev_mac_p";
  stT2.pcVendor = "codex";
  stT2.pcModel = "gpt-5.4";
  stT2.i64RawInputTokens = 8000;
  stT2.i64RawOutputTokens = 1500;
  stT2.i64RawReasoningTokens = 500;
  stT2.dUpstreamCostUsd = 0.75;
  stT2.i64StartMs = 4000;
  stT2.i64FirstChunkMs = 4300;
  stT2.i64EndMs = 6300;
  stT2.bAlreadyNormalized = DM_TRUE;
  stT2.pcDataSource = "acp";
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  CHECK(DM_OK == usage_record_turn_async(&stT2, test__bf380_op_done, &stW));
  test__drain_loop();
  CHECK((0 == stW.iPending) && (DM_OK == stW.iRc));

  memset(&stExp, 0, sizeof(stExp));
  stExp.iPending = 1;
  CHECK(DM_OK == dm_db_submit(test__bf380_export_job, test__bf380_export_done, &stExp));
  test__drain_loop();
  CHECK((0 == stExp.iPending) && (DM_OK == stExp.iRc) && (NULL != stExp.pcDeltaJson));
  CHECK((2u == stExp.u32UsageCount) && (1u == stExp.u32BudgetCount));

  bf_biz_cluster_fini();
  bf_svc_usage_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();

  /* 2. 全新空从节点（模拟 Win11/WSL）接收 delta 回放 -> 验证用量汇总/明细/预算全一致 */
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcSecDb));
  CHECK(DM_OK == bf_svc_sched_init(DM_FALSE, 1u));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_win_s";
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  CHECK(DM_OK == bf_svc_usage_init(NULL));
  bf_cluster_wire_usage_sync();
  test__make_opt(&stOpt, "dev_win_s", BF_ROLE_TIER_DESKTOP, BF_CROLE_FOLLOWER_SYNCED);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  CHECK(DM_NOT_FOUND == usage_budget_get("global", 0, "daily", &stGotBdg, &dSpent));

  memset(&stApp, 0, sizeof(stApp));
  stApp.pcDeltaJson = stExp.pcDeltaJson;
  stApp.iPending = 1;
  CHECK(DM_OK == dm_db_submit(test__bf380_apply_job, test__bf380_apply_done, &stApp));
  test__drain_loop();
  CHECK((0 == stApp.iPending) && (DM_OK == stApp.iRc));
  CHECK((3u == stApp.u32Applied) && (3u == stApp.u32Changed));
  CHECK((2u == stApp.u32UsageCount) && (0 == strcmp(stExp.acUsageSha, stApp.acUsageSha)));

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  CHECK(DM_OK == usage_query_turns(0, NULL, 0, 0, 1u, test__bf380_turns_done, &stW));
  test__drain_loop();
  CHECK((0 == stW.iPending) && (DM_OK == stW.iRc));
  CHECK(2 == stW.stSum.i64RowCount);
  CHECK(18000 == stW.stSum.i64InputTokens);
  CHECK(3500 == stW.stSum.i64OutputTokens);
  CHECK(3000 == stW.stSum.i64CacheReadTokens);
  CHECK(500 == stW.stSum.i64ReasoningTokens);
  CHECK(fabs(stW.stSum.dCostUsd - 2.0) < 1e-6);

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  CHECK(DM_OK == usage_query_turns(1, NULL, 0, 0, 10u, test__bf380_turns_done, &stW));
  test__drain_loop();
  CHECK((0 == stW.iPending) && (DM_OK == stW.iRc) && (2u == stW.u32Turns));

  memset(&stGotBdg, 0, sizeof(stGotBdg));
  dSpent = 0.0;
  CHECK(DM_OK == usage_budget_get("global", 0, "daily", &stGotBdg, &dSpent));
  CHECK((DM_TRUE == stGotBdg.bEnabled) && (fabs(stGotBdg.dWarnUsd - 5.0) < 1e-6) &&
        (fabs(stGotBdg.dBlockUsd - 20.0) < 1e-6) && (fabs(dSpent - 2.0) < 1e-6));

  /* 3. 幂等与防同步环验证：重复回放同一 delta 帧 -> changes=0、无翻倍累加、无脏回声 */
  memset(&stApp, 0, sizeof(stApp));
  stApp.pcDeltaJson = stExp.pcDeltaJson;
  stApp.iPending = 1;
  CHECK(DM_OK == dm_db_submit(test__bf380_apply_job, test__bf380_apply_done, &stApp));
  test__drain_loop();
  CHECK((0 == stApp.iPending) && (DM_OK == stApp.iRc));
  CHECK(0u == stApp.u32Changed);
  CHECK(0u == g_stSync.u32DirtyCnt);

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  CHECK(DM_OK == usage_query_turns(0, NULL, 0, 0, 1u, test__bf380_turns_done, &stW));
  test__drain_loop();
  CHECK((0 == stW.iPending) && (DM_OK == stW.iRc) && (2 == stW.stSum.i64RowCount));
  CHECK(fabs(stW.stSum.dCostUsd - 2.0) < 1e-6);

  dm_free_tag(stExp.pcDeltaJson);
  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_usage_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  return 0;
}

typedef struct test_bf446_disc_log
{
  uint32 u32Calls;
  char acLastPeer[64];
  char acLastHost[64];
  uint16 u16LastSyncPort;
  uint16 u16LastHttpPort;
} test_bf446_disc_log_st;

static void test__bf446_on_peer_disc(dm_in const char *pcPeerID, dm_in const char *pcHost,
                                     dm_in uint16 u16SyncPort, dm_in uint16 u16HttpPort,
                                     dm_io void *pvUser)
{
  test_bf446_disc_log_st *pstL = (test_bf446_disc_log_st *)pvUser;
  pstL->u32Calls++;
  snprintf(pstL->acLastPeer, sizeof(pstL->acLastPeer), "%s", pcPeerID);
  snprintf(pstL->acLastHost, sizeof(pstL->acLastHost), "%s", pcHost);
  pstL->u16LastSyncPort = u16SyncPort;
  pstL->u16LastHttpPort = u16HttpPort;
}

static int test_case_bf446_storm_wsl_direct_lan_stress(const char *pcDbPath)
{
  bf_biz_cluster_opt_st stOpt;
  bf_svc_sync_opt_st stSyncOpt;
  test_bf380_apply_ctx_st stApp;
  test_bf446_disc_log_st stDisc;
  bf_cluster_node_st stNode;
  dm_db_stats_st stDbA;
  dm_db_stats_st stDbB;
  char acEnroll[256];
  char acTag[40];
  char acBeacon[512];
  char acNonce[64];
  bool_t bWantReply = DM_FALSE;
  int i = 0;

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.i64WallMs = 1764820800000LL;
  g_stEnv.u64MonoMs = 10000u;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_mac_446";
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  test__make_opt(&stOpt, "dev_mac_446", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);
  (void)sched_cancel_key("cluster.watchdog");

  /* 1. dev_node 同内容更高 updated_ms 回放必须 changed == 0，彻底斩断 10s 空闲同步风暴 */
  {
    const char *pcDelta1 =
        "{\"type\":\"delta\",\"epoch\":1,\"seq\":1,\"items\":["
        "{\"entity_type\":\"dev_node\",\"uid\":\"dev_storm_1\",\"op\":\"put\",\"payload\":{"
        "\"device_id\":\"dev_storm_1\",\"name\":\"Win11\",\"os\":\"windows\","
        "\"device_form_factor\":\"desktop\",\"role_tier\":20,\"is_metered\":0,\"online\":1,"
        "\"addr_tsnet\":\"\",\"harnesses_json\":\"[]\",\"last_sync_seq\":5,"
        "\"updated_ms\":1764820801000}}]}";
    const char *pcDelta2 =
        "{\"type\":\"delta\",\"epoch\":1,\"seq\":2,\"items\":["
        "{\"entity_type\":\"dev_node\",\"uid\":\"dev_storm_1\",\"op\":\"put\",\"payload\":{"
        "\"device_id\":\"dev_storm_1\",\"name\":\"Win11\",\"os\":\"windows\","
        "\"device_form_factor\":\"desktop\",\"role_tier\":20,\"is_metered\":0,\"online\":1,"
        "\"addr_tsnet\":\"\",\"harnesses_json\":\"[]\",\"last_sync_seq\":5,"
        "\"updated_ms\":1764820811000}}]}";
    memset(&stApp, 0, sizeof(stApp));
    stApp.pcDeltaJson = pcDelta1;
    stApp.iPending = 1;
    CHECK(DM_OK == dm_db_submit(test__bf380_apply_job, test__bf380_apply_done, &stApp));
    test__drain_loop();
    CHECK((0 == stApp.iPending) && (DM_OK == stApp.iRc));
    CHECK(1u == stApp.u32Changed);

    memset(&stApp, 0, sizeof(stApp));
    stApp.pcDeltaJson = pcDelta2;
    stApp.iPending = 1;
    CHECK(DM_OK == dm_db_submit(test__bf380_apply_job, test__bf380_apply_done, &stApp));
    test__drain_loop();
    CHECK((0 == stApp.iPending) && (DM_OK == stApp.iRc));
    CHECK(0u == stApp.u32Changed);
  }

  /* 2. 心跳/重复 upsert 30s 写盘节流 + 看门狗 DB 10s 节流 */
  test__drain_loop();
  CHECK(DM_OK == bf_cluster_node_heartbeat("dev_storm_1", 3u, 5u));
  test__drain_loop();
  memset(&stDbA, 0, sizeof(stDbA));
  dm_db_stats_get(&stDbA);
  g_stEnv.i64WallMs += 5000LL;
  CHECK(DM_OK == bf_cluster_node_heartbeat("dev_storm_1", 4u, 5u));
  g_stEnv.i64WallMs += 10000LL;
  CHECK(DM_OK == bf_cluster_node_heartbeat("dev_storm_1", 5u, 5u));
  memset(&stDbB, 0, sizeof(stDbB));
  dm_db_stats_get(&stDbB);
  CHECK(stDbB.u64JobsSubmitted == stDbA.u64JobsSubmitted);
  g_stEnv.i64WallMs += 20000LL;
  CHECK(DM_OK == bf_cluster_node_heartbeat("dev_storm_1", 6u, 5u));
  dm_db_stats_get(&stDbB);
  CHECK(stDbB.u64JobsSubmitted == (stDbA.u64JobsSubmitted + 1u));
  test__drain_loop();

  /* 看门狗 1s 巡检 5 次仅触发 1 次 DB sync，满 10s 才触发第 2 次 */
  dm_db_stats_get(&stDbA);
  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
  dm_db_stats_get(&stDbB);
  CHECK(stDbB.u64JobsSubmitted == (stDbA.u64JobsSubmitted + 1u));
  test__drain_loop();
  for (i = 0; i < 4; i++)
  {
    g_stEnv.i64WallMs += 1000LL;
    g_stEnv.u64MonoMs += 1000u;
    dm_db_stats_get(&stDbA);
    CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
    dm_db_stats_get(&stDbB);
    CHECK(stDbB.u64JobsSubmitted == stDbA.u64JobsSubmitted);
    test__drain_loop();
  }
  g_stEnv.i64WallMs += 7000LL;
  g_stEnv.u64MonoMs += 7000u;
  dm_db_stats_get(&stDbA);
  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
  dm_db_stats_get(&stDbB);
  CHECK(stDbB.u64JobsSubmitted == (stDbA.u64JobsSubmitted + 1u));
  test__drain_loop();

  /* 3. WSL 虚拟网卡过滤 + rank=0 拒收 + OS 非空保护 */
  snprintf(acEnroll, sizeof(acEnroll),
           "{\"action\":\"login\",\"account_name\":\"bf446@test\",\"passphrase\":\"Pass#4460\"}");
  CHECK(DM_OK == bf_cluster_enroll_rpc(DM_FRAME_F_SENSITIVE, acEnroll, strlen(acEnroll), NULL));
  CHECK(DM_OK == bf_cluster_lan_group_tag_get(acTag, sizeof(acTag)));
  memset(&stDisc, 0, sizeof(stDisc));
  bf_cluster_set_peer_discovered_cb(test__bf446_on_peer_disc, &stDisc);

  /* rank=0 (100.64.x.x / 169.254.x.x / 198.18.x.x) 必须丢弃不入库 */
  snprintf(acBeacon, sizeof(acBeacon),
           "{\"kind\":\"bf_lan_beacon\",\"v\":3,\"group_tag\":\"%s\","
           "\"device_id\":\"dev_ts_bad\",\"name\":\"Bad\",\"os\":\"linux\","
           "\"form_factor\":\"desktop\",\"role_tier\":20,\"port\":41689}",
           acTag);
  CHECK(DM_OK == bf_cluster_lan_handle_beacon_json(acBeacon, strlen(acBeacon), "100.64.0.9",
                                                   &bWantReply, acNonce, sizeof(acNonce)));
  CHECK(DM_OK == bf_cluster_lan_handle_beacon_json(acBeacon, strlen(acBeacon), "169.254.1.2",
                                                   &bWantReply, acNonce, sizeof(acNonce)));
  CHECK(DM_OK == bf_cluster_lan_handle_beacon_json(acBeacon, strlen(acBeacon), "198.18.0.5",
                                                   &bWantReply, acNonce, sizeof(acNonce)));
  CHECK(DM_NOT_FOUND == bf_cluster_node_get("dev_ts_bad", &stNode));
  CHECK(0u == stDisc.u32Calls);

  /* 物理局域网 192.168.1.20 (rank=2) 入库，随后 WSL 172.24.16.1 (rank=1) 绝不覆盖 */
  snprintf(acBeacon, sizeof(acBeacon),
           "{\"kind\":\"bf_lan_beacon\",\"v\":3,\"group_tag\":\"%s\","
           "\"device_id\":\"dev_win_wsl\",\"name\":\"WinWSL\",\"os\":\"windows\","
           "\"form_factor\":\"desktop\",\"role_tier\":20,\"port\":41689}",
           acTag);
  CHECK(DM_OK == bf_cluster_lan_handle_beacon_json(acBeacon, strlen(acBeacon), "192.168.1.20",
                                                   &bWantReply, acNonce, sizeof(acNonce)));
  CHECK(DM_OK == bf_cluster_node_get("dev_win_wsl", &stNode));
  CHECK(0 == strcmp(stNode.acAddrLan, "192.168.1.20:41689"));
  CHECK(1u == stDisc.u32Calls);

  /* WSL 信标不带 os 字段且来源为 172.24.16.1 -> addr_lan 与 os 均不被覆盖、不触发 peer_disc */
  snprintf(acBeacon, sizeof(acBeacon),
           "{\"kind\":\"bf_lan_beacon\",\"v\":3,\"group_tag\":\"%s\","
           "\"device_id\":\"dev_win_wsl\",\"name\":\"WinWSL\",\"os\":\"unknown\","
           "\"form_factor\":\"desktop\",\"role_tier\":20,\"port\":41689}",
           acTag);
  CHECK(DM_OK == bf_cluster_lan_handle_beacon_json(acBeacon, strlen(acBeacon), "172.24.16.1",
                                                   &bWantReply, acNonce, sizeof(acNonce)));
  CHECK(DM_OK == bf_cluster_node_get("dev_win_wsl", &stNode));
  CHECK(0 == strcmp(stNode.acAddrLan, "192.168.1.20:41689"));
  CHECK(0 == strcmp(stNode.acOs, "windows"));
  CHECK(1u == stDisc.u32Calls);

  /* 4. BF-579: 彻底移除 add_peer，保留 SQLite 老库 addr_tsnet 列兼容与启清旧列 */
  test__drain_loop();
  {
    dm_stmt_st *pstChk = NULL;
    char acEnrollAddPeer[128];
    snprintf(acEnrollAddPeer, sizeof(acEnrollAddPeer),
             "{\"action\":\"add_peer\",\"host\":\"100.64.0.77\",\"port\":41689}");
    CHECK(DM_INVALID == bf_cluster_enroll_rpc(DM_FRAME_F_SENSITIVE, acEnrollAddPeer,
                                              strlen(acEnrollAddPeer), NULL));

    /* 老库兼容：写脏 addr_tsnet 后重启初始化自动清零，列仍保留不 DROP */
    test__drain_loop();
    bf_biz_cluster_fini();
    bf_svc_sync_fini();
    dm_set_init_phase(DM_TRUE);
    CHECK(DM_OK == dm_db_prep(dm_db_init_handle(),
                              "UPDATE dev_node SET addr_tsnet='100.64.1.2' WHERE device_id=?1;",
                              &pstChk));
    CHECK(DM_OK == dm_db_bind_text(pstChk, 1, "dev_mac_446", -1));
    CHECK(DM_DB_DONE == dm_db_step(pstChk));
    dm_db_finalize(pstChk);
    pstChk = NULL;
    CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
    CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
    CHECK(DM_OK == dm_db_prep(dm_db_init_handle(),
                              "SELECT addr_tsnet FROM dev_node WHERE device_id=?1;", &pstChk));
    CHECK(DM_OK == dm_db_bind_text(pstChk, 1, "dev_mac_446", -1));
    CHECK(DM_DB_ROW == dm_db_step(pstChk));
    CHECK(0 == strcmp(dm_db_col_text(pstChk, 0), ""));
    dm_db_finalize(pstChk);
    dm_set_init_phase(DM_FALSE);
  }
  bf_cluster_set_peer_discovered_cb(NULL, NULL);

  /* 5. LAN 堆句柄高频启停压测（30 次 start -> poke -> stop，0 崩溃 0 内存泄漏） */
  for (i = 0; i < 30; i++)
  {
    int iRc = bf_cluster_lan_beacon_start(0u);
    CHECK((DM_OK == iRc) || (DM_IO == iRc) || (DM_PERM == iRc));
    bf_cluster_lan_beacon_poke();
    bf_cluster_lan_beacon_stop();
  }

  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  dm_db_close();
  return 0;
}

typedef struct test_bf447_rpc_wire
{
  uint32 u32RpcReqCount;
  uint32 u32LastLinkID;
  char acLastPeer[64];
  char acLastBody[512];
  bool_t bAutoReplyAccept;
  bool_t bRejectAccept;
  uint64 u64ReplyEpoch;
} test_bf447_rpc_wire_st;

static uint32 test__bf447_get_u32_be(const uint8 *pu8P)
{
  return (((uint32)pu8P[0] << 24u) | ((uint32)pu8P[1] << 16u) | ((uint32)pu8P[2] << 8u) |
          (uint32)pu8P[3]);
}

static void test__bf447_put_u32_be(uint8 *pu8P, uint32 u32V)
{
  pu8P[0] = (uint8)((u32V >> 24u) & 0xFFu);
  pu8P[1] = (uint8)((u32V >> 16u) & 0xFFu);
  pu8P[2] = (uint8)((u32V >> 8u) & 0xFFu);
  pu8P[3] = (uint8)(u32V & 0xFFu);
}

static int test__bf447_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                               dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  test_bf447_rpc_wire_st *pstW = (test_bf447_rpc_wire_st *)pvUser;
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32PayLen = 0u;
  uint32 u32ReqID = 0u;
  uint32 u32LinkID = 0u;
  uint8 u8SrcLen = 0u;
  uint8 u8DstLen = 0u;
  size_t uOff = 0u;
  size_t uBodyLen = 0u;

  if ((BF_CHAN_ID_RPC != u8ChanID) || (u32Len < DM_FRAME_HEAD))
  {
    return DM_OK;
  }
  memset(&stHead, 0, sizeof(stHead));
  if (DM_OK != dm_frame_get(pu8Frame, &stHead))
  {
    return DM_OK;
  }
  if ((BF_SYNC_RPC_OP_REQ != stHead.u.stNotify.u16TopicID) || (stHead.u32Len < 10u))
  {
    return DM_OK;
  }
  pu8Pay = pu8Frame + DM_FRAME_HEAD;
  u32PayLen = stHead.u32Len;
  u32ReqID = test__bf447_get_u32_be(pu8Pay);
  u32LinkID = test__bf447_get_u32_be(pu8Pay + 4u);
  u8SrcLen = pu8Pay[8u];
  u8DstLen = pu8Pay[9u];
  uOff = 10u + (size_t)u8SrcLen + (size_t)u8DstLen;
  if (uOff > u32PayLen)
  {
    return DM_OK;
  }
  uBodyLen = (size_t)u32PayLen - uOff;
  pstW->u32RpcReqCount++;
  pstW->u32LastLinkID = u32LinkID;
  snprintf(pstW->acLastPeer, sizeof(pstW->acLastPeer), "%s", pcPeerID);
  if (uBodyLen >= sizeof(pstW->acLastBody))
  {
    uBodyLen = sizeof(pstW->acLastBody) - 1u;
  }
  memcpy(pstW->acLastBody, pu8Pay + uOff, uBodyLen);
  pstW->acLastBody[uBodyLen] = '\0';

  if ((DM_TRUE == pstW->bAutoReplyAccept) && (6407u == u32LinkID) &&
      (NULL != strstr(pstW->acLastBody, "\"accept_promote\"")))
  {
    char acResp[160];
    uint8 au8RespPay[320];
    size_t uRespLen = 0u;
    size_t uSrcL = strlen(pcPeerID);
    size_t uDstL = strlen(g_stSync.acLocalDevID);
    if (DM_TRUE == pstW->bRejectAccept)
    {
      snprintf(acResp, sizeof(acResp), "{\"ok\":false,\"error\":{\"code\":-209004}}");
    }
    else
    {
      snprintf(acResp, sizeof(acResp),
               "{\"ok\":true,\"state\":\"committed\",\"cluster_epoch\":%llu}",
               (unsigned long long)pstW->u64ReplyEpoch);
    }
    uRespLen = strlen(acResp);
    test__bf447_put_u32_be(au8RespPay, u32ReqID);
    test__bf447_put_u32_be(au8RespPay + 4u, 0u);
    au8RespPay[8u] = (uint8)uSrcL;
    au8RespPay[9u] = (uint8)uDstL;
    memcpy(au8RespPay + 10u, pcPeerID, uSrcL);
    memcpy(au8RespPay + 10u + uSrcL, g_stSync.acLocalDevID, uDstL);
    memcpy(au8RespPay + 10u + uSrcL + uDstL, acResp, uRespLen);
    sync__rpc_on_frame(pcPeerID, BF_SYNC_RPC_OP_RESP, 0u, au8RespPay,
                       (uint32)(10u + uSrcL + uDstL + uRespLen));
  }
  return DM_OK;
}

static uint32 g_u32Bf447RoleEvents = 0u;

static void test__bf447_on_event(dm_in const char *pcEvent, dm_in const char *pcPayloadJson,
                                 dm_io void *pvUser)
{
  test__on_event(pcEvent, pcPayloadJson, pvUser);
  if (0 == strcmp(pcEvent, "cluster_role_changed"))
  {
    g_u32Bf447RoleEvents++;
  }
}

static int test_case_bf447_epoch_unfreeze_and_handover_6407(const char *pcDbPath)
{
  bf_biz_cluster_opt_st stOpt;
  bf_svc_sync_opt_st stSyncOpt;
  bf_cluster_node_st stWin;
  bf_cluster_status_st stSt;
  bf_cluster_handover_resp_st stHo;
  test_bf447_rpc_wire_st stWire;

  /* 1. 从机 Epoch 跟随 + acPrimaryDevID 同步（移除了错误的 check_write_epoch 拦截） */
  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_u32Bf447RoleEvents = 0u;
  g_stEnv.i64WallMs = 1764820800000LL;
  g_stEnv.u64MonoMs = 10000u;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  CHECK(DM_OK == bf_svc_sched_init(DM_FALSE, 1u));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_mac_447";
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  test__make_opt(&stOpt, "dev_mac_447", BF_ROLE_TIER_DESKTOP, BF_CROLE_FOLLOWER_SYNCED);
  stOpt.pfOnEvent = test__bf447_on_event;
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  CHECK(DM_OK == bf_cluster_sync_remote_epoch(5u, "dev_win_447"));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_FOLLOWER_SYNCED == stSt.eRole);
  CHECK(5u == stSt.u64ClusterEpoch);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_win_447"));
  CHECK(DM_FALSE == stSt.bWriteFrozen);
  CHECK(5u == g_stSync.u64ClusterEpoch);
  CHECK(0 == strcmp(g_stSync.acPrimaryDevID, "dev_win_447"));
  CHECK(g_u32Bf447RoleEvents >= 1u);

  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();

  /* 2. 休眠 LEASE_SUSPECT：无对端保持 PRIMARY；有对端进冻结、HB_ACK 确认后 3s 自动解冻 */
  memset(&g_stEnv, 0, sizeof(g_stEnv));
  memset(&stWire, 0, sizeof(stWire));
  g_u32Bf447RoleEvents = 0u;
  g_stEnv.i64WallMs = 1764820800000LL;
  g_stEnv.u64MonoMs = 20000u;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_mac_447";
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  test__make_opt(&stOpt, "dev_mac_447", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  stOpt.pfProbeRemoteEpoch = NULL;
  stOpt.pfFlushSync = NULL;
  stOpt.pfForwardHandover = NULL;
  stOpt.pfOnEvent = test__bf447_on_event;
  bf_cluster_wire_default_opt(&stOpt);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);
  CHECK(DM_OK == bf_cluster_sync_transport_start(0u, NULL, NULL));

  /* 重新把本机升为主以重置持久化状态（c12 共用 DB） */
  {
    uint64 u64Ep = 0u;
    CHECK(DM_OK == bf_cluster_primary_promote("dev_mac_447", DM_TRUE, &u64Ep));
    CHECK(6u == u64Ep);
    CHECK(0 == strcmp(g_stSync.acPrimaryDevID, "dev_mac_447"));
  }

  /* 2a. 无已认证对端时正向跳变 +8s 不冻结，保持 PRIMARY */
  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
  g_stEnv.i64WallMs += 8000LL;
  g_stEnv.u64MonoMs += 1000u;
  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_PRIMARY == stSt.eRole);
  CHECK(DM_FALSE == stSt.bWriteFrozen);

  /* 2b. 注册已认证在线对端 dev_win_447 -> 正向跳变 +8s 进入 LEASE_SUSPECT 冻结写 */
  test__make_node(&stWin, "dev_win_447", "desktop", BF_ROLE_TIER_DESKTOP, DM_TRUE, DM_FALSE, 1u,
                  "[]");
  CHECK(DM_OK == bf_cluster_node_upsert(&stWin));
  CHECK(DM_OK == sync_peer_register("dev_win_447", NULL, DM_TRUE, test__bf447_peer_tx, &stWire));
  sync_peer_set_authed("dev_win_447", DM_TRUE);
  CHECK(DM_TRUE == bf_svc_sync_has_authed_peer(NULL));

  g_stEnv.i64WallMs += 8000LL;
  g_stEnv.u64MonoMs += 1000u;
  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_LEASE_SUSPECT == stSt.eRole);
  CHECK(DM_TRUE == stSt.bWriteFrozen);

  /* 收到远端 HB_ACK 回报 <= localEpoch(6)，2s 内仍冻结，满 3s 自动解冻恢复 PRIMARY */
  CHECK(DM_OK == bf_cluster_sync_remote_epoch(6u, "dev_mac_447"));
  g_stEnv.i64WallMs += 2000LL;
  g_stEnv.u64MonoMs += 2000u;
  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_LEASE_SUSPECT == stSt.eRole);
  CHECK(DM_TRUE == stSt.bWriteFrozen);

  g_u32Bf447RoleEvents = 0u;
  g_stEnv.i64WallMs += 1000LL;
  g_stEnv.u64MonoMs += 1000u;
  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_PRIMARY == stSt.eRole);
  CHECK(DM_FALSE == stSt.bWriteFrozen);
  CHECK(g_u32Bf447RoleEvents >= 1u);

  /* 3. 主→从平滑切主 6407 完整闭环（sync_flush_async -> 6407 accept_promote -> ack 降备） */
  stWire.bAutoReplyAccept = DM_TRUE;
  stWire.bRejectAccept = DM_FALSE;
  stWire.u64ReplyEpoch = 7u;
  CHECK(DM_OK == bf_cluster_primary_handover("dev_win_447", DM_FALSE, &stHo));
  CHECK(DM_TRUE == stHo.bOk);
  CHECK(0 == strcmp(stHo.acState, "freezing"));
  test__drain_loop();

  CHECK(stWire.u32RpcReqCount == 1u);
  CHECK(6407u == stWire.u32LastLinkID);
  CHECK(0 == strcmp(stWire.acLastPeer, "dev_win_447"));
  CHECK(NULL != strstr(stWire.acLastBody, "\"action\":\"accept_promote\""));
  CHECK(NULL != strstr(stWire.acLastBody, "\"expected_epoch\":6"));

  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_FOLLOWER_SYNCED == stSt.eRole);
  CHECK(7u == stSt.u64ClusterEpoch);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_win_447"));
  CHECK(DM_FALSE == stSt.bWriteFrozen);
  CHECK(0 == strcmp(g_stSync.acPrimaryDevID, "dev_win_447"));

  /* 4. 从机发起 handover 自动经 Channel 2 转发 6407 至主设备 dev_win_447 */
  CHECK(DM_OK == bf_cluster_primary_handover("dev_mac_447", DM_TRUE, &stHo));
  CHECK(DM_TRUE == stHo.bOk);
  CHECK(0 == strcmp(stHo.acState, "forwarded"));
  CHECK(stWire.u32RpcReqCount == 2u);
  CHECK(6407u == stWire.u32LastLinkID);
  CHECK(0 == strcmp(stWire.acLastPeer, "dev_win_447"));
  CHECK(NULL != strstr(stWire.acLastBody, "\"target_device_id\":\"dev_mac_447\""));
  CHECK(NULL != strstr(stWire.acLastBody, "\"wait_idle\":true"));

  /* 5. 目标节点处理 6407 accept_promote 升主（epoch 7+1=8），拒绝过期 expected_epoch */
  CHECK(DM_INVALID == bf_cluster_primary_handover_accept("dev_wrong_id", 7u, &stHo));
  CHECK(BF_CLUSTER_E_STALE_EPOCH == bf_cluster_primary_handover_accept("dev_mac_447", 5u, &stHo));
  CHECK(DM_OK == bf_cluster_primary_handover_accept("dev_mac_447", 7u, &stHo));
  CHECK(DM_TRUE == stHo.bOk);
  CHECK(0 == strcmp(stHo.acState, "committed"));
  CHECK(8u == stHo.u64ClusterEpoch);
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_PRIMARY == stSt.eRole);
  CHECK(8u == stSt.u64ClusterEpoch);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_mac_447"));
  CHECK(0 == strcmp(g_stSync.acPrimaryDevID, "dev_mac_447"));

  /* 6. 对端拒绝 accept_promote 时旧主自动回滚恢复 PRIMARY + 推 handover_rollback */
  stWire.bAutoReplyAccept = DM_TRUE;
  stWire.bRejectAccept = DM_TRUE;
  g_stEnv.u32RollbackEvents = 0u;
  CHECK(DM_OK == bf_cluster_primary_handover("dev_win_447", DM_FALSE, &stHo));
  test__drain_loop();
  CHECK(1u == g_stEnv.u32RollbackEvents);
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_PRIMARY == stSt.eRole);
  CHECK(DM_FALSE == stSt.bWriteFrozen);
  CHECK(8u == stSt.u64ClusterEpoch);

  /* 7. LEASE_SUSPECT 期间收到更高 epoch HB_ACK 立刻降备解冻 */
  g_stEnv.i64WallMs += 8000LL;
  g_stEnv.u64MonoMs += 1000u;
  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_LEASE_SUSPECT == stSt.eRole);
  CHECK(DM_TRUE == stSt.bWriteFrozen);
  CHECK(DM_OK == bf_cluster_sync_remote_epoch(9u, "dev_win_447"));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_FOLLOWER_SYNCED == stSt.eRole);
  CHECK(DM_FALSE == stSt.bWriteFrozen);
  CHECK(9u == stSt.u64ClusterEpoch);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_win_447"));

  test__drain_loop();
  bf_cluster_sync_transport_stop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  return 0;
}

typedef struct test_bf611_wire
{
  uint32 u32DigestSent;
  uint32 u32OplogReqSent;
} test_bf611_wire_st;

static int test__bf611_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                               dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  test_bf611_wire_st *pstW = (test_bf611_wire_st *)pvUser;
  dm_frame_head_st stHead;
  (void)pcPeerID;
  if ((NULL != pstW) && (BF_CHAN_ID_SYNC == u8ChanID) && (u32Len >= DM_FRAME_HEAD) &&
      (0 == dm_frame_get(pu8Frame, &stHead)))
  {
    if (BF_SYNC_OP_DIGEST == stHead.u.stNotify.u16TopicID)
    {
      pstW->u32DigestSent++;
    }
    else if (BF_SYNC_OP_OPLOG_REQ == stHead.u.stNotify.u16TopicID)
    {
      pstW->u32OplogReqSent++;
    }
  }
  return DM_OK;
}

static uint32 g_u32Bf611SinkHits = 0u;

static void test__bf611_sink_free(dm_io dm_handle_st *pstH)
{
  dm_free_tag(pstH);
}

static void test__bf611_sink_accept(dm_io dm_stream_st *pstSrv, dm_in int iStatus)
{
  dm_tcp_st *pstCli = NULL;
  if (iStatus < 0)
  {
    return;
  }
  pstCli = (dm_tcp_st *)dm_calloc_tag(1u, sizeof(dm_tcp_st), DM_MEM_TAG_UV_TCP);
  if (NULL == pstCli)
  {
    return;
  }
  if ((0 == dm_tcp_init(dm_default_loop(), pstCli)) &&
      (0 == dm_accept(pstSrv, (dm_stream_st *)pstCli)))
  {
    g_u32Bf611SinkHits++;
  }
  dm_close((dm_handle_st *)pstCli, test__bf611_sink_free);
}

static int test_case_bf611_demote_no_digest_and_dedup_removes_target(const char *pcDbPath)
{
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_cluster_opt_st stOpt;
  bf_svc_sync_transport_hooks_st stHooks;
  test_bf611_wire_st stWire;
  bf_cluster_node_st stOldWin;
  bf_cluster_node_st stNewWin;
  bf_cluster_node_st stProbe;
  dm_tcp_st *pstSink = NULL;
  struct sockaddr_in stAddr;
  struct sockaddr_storage stBound;
  int iLen = (int)sizeof(stBound);
  uint16 u16SinkPort = 0u;
  uint32 u32I = 0u;

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  memset(&stWire, 0, sizeof(stWire));
  memset(&stHooks, 0, sizeof(stHooks));
  g_stEnv.i64WallMs = 1764820800000LL;
  g_stEnv.u64MonoMs = 10000u;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_win_611";
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  test__make_opt(&stOpt, "dev_win_611", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  CHECK(DM_OK == sync_peer_register("dev_mac", NULL, DM_TRUE, test__bf611_peer_tx, &stWire));
  sync_peer_set_authed("dev_mac", DM_TRUE);

  /* 1. 降级为 Follower：绝不向 dev_mac 发送任何 BF_SYNC_OP_DIGEST */
  CHECK(DM_OK == bf_cluster_sync_remote_epoch(3u, "dev_mac"));
  test__drain_loop();
  sync_drain_main_pending();
  CHECK(0u == stWire.u32DigestSent);

  /* 2. BF-354 去重删离线幽灵节点联动摘除传输层目标，后续 tick 0 拨号 */
  CHECK(DM_OK == bf_svc_sync_transport_start(0u, &stHooks));
  pstSink = (dm_tcp_st *)dm_calloc_tag(1u, sizeof(dm_tcp_st), DM_MEM_TAG_UV_TCP);
  CHECK(NULL != pstSink);
  g_u32Bf611SinkHits = 0u;
  CHECK(0 == dm_tcp_init(dm_default_loop(), pstSink));
  memset(&stAddr, 0, sizeof(stAddr));
  (void)dm_ip4_addr("127.0.0.1", 0, &stAddr);
  CHECK(0 == dm_tcp_bind(pstSink, (const struct sockaddr *)&stAddr, 0u));
  CHECK(0 == dm_listen((dm_stream_st *)pstSink, 16, test__bf611_sink_accept));
  memset(&stBound, 0, sizeof(stBound));
  CHECK(0 == dm_tcp_getsockname(pstSink, (struct sockaddr *)&stBound, &iLen));
  u16SinkPort =
      (uint16)dm_frame_rd16((const uint8 *)&((const struct sockaddr_in *)&stBound)->sin_port);

  test__make_node(&stOldWin, "dev_win_old", "desktop", BF_ROLE_TIER_DESKTOP, DM_FALSE, DM_FALSE, 1u,
                  "[]");
  snprintf(stOldWin.acOs, sizeof(stOldWin.acOs), "windows");
  snprintf(stOldWin.acAddrLan, sizeof(stOldWin.acAddrLan), "192.168.1.88:41689");
  stOldWin.i64LastSeenMs = g_stEnv.i64WallMs - 60000LL;
  CHECK(DM_OK == bf_cluster_node_upsert(&stOldWin));
  CHECK(DM_OK == bf_svc_sync_transport_ensure_peer("dev_win_old", "127.0.0.1", u16SinkPort, 0u));

  test__make_node(&stNewWin, "dev_win_new", "desktop", BF_ROLE_TIER_DESKTOP, DM_TRUE, DM_FALSE, 2u,
                  "[]");
  snprintf(stNewWin.acOs, sizeof(stNewWin.acOs), "windows");
  snprintf(stNewWin.acAddrLan, sizeof(stNewWin.acAddrLan), "192.168.1.88:41689");
  stNewWin.i64LastSeenMs = g_stEnv.i64WallMs;
  CHECK(DM_OK == bf_cluster_node_upsert(&stNewWin));
  test__drain_loop();
  CHECK(DM_NOT_FOUND == bf_cluster_node_get("dev_win_old", &stProbe));

  g_u32Bf611SinkHits = 0u;
  for (u32I = 0u; u32I < 16u; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  CHECK(0u == g_u32Bf611SinkHits);

  dm_close((dm_handle_st *)pstSink, test__bf611_sink_free);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  bf_svc_sync_transport_stop();
  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  printf("[PASS] TC-BF611-07 demote_no_digest_and_dedup_removes_target\n");
  return 0;
}

static int test_case_anom6_api_key_harness_and_persist(const char *pcDbPath)
{
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_cluster_opt_st stOpt;
  bf_cluster_node_st stOffice;
  bf_cluster_node_st stTablet;
  bf_cluster_node_st stLocal;
  bf_bot_exec_switch_req_st stReq;
  bf_bot_exec_switch_resp_st stResp;

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.i64WallMs = 1764820800000LL;
  g_stEnv.u64MonoMs = 10000u;
  g_stEnv.stBot2.i64BotID = 2;
  g_stEnv.stBot2.i64BindEpoch = 1;
  snprintf(g_stEnv.stBot2.acVendor, sizeof(g_stEnv.stBot2.acVendor), "deepseek");
  snprintf(g_stEnv.stBot2.acExecDeviceID, sizeof(g_stEnv.stBot2.acExecDeviceID), "dev_mac_anom6");

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_mac_anom6";
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  test__make_opt(&stOpt, "dev_mac_anom6", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  stOpt.pcLocalHarnessesJson = "[]";
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  test__make_node(&stOffice, "dev_office_empty", "desktop", BF_ROLE_TIER_DESKTOP, DM_TRUE, DM_FALSE,
                  5u, "[]");
  test__make_node(&stTablet, "dev_tablet_only", "tablet", BF_ROLE_TIER_CONTROL_ONLY, DM_TRUE,
                  DM_FALSE, 5u, "[]");
  CHECK(DM_OK == bf_cluster_node_upsert(&stOffice));
  CHECK(DM_OK == bf_cluster_node_upsert(&stTablet));

  /* 1. API Key 厂商（deepseek）在桌面节点即使 harnesses_json 为 [] 也判定就绪，平板仍拒 */
  CHECK(DM_TRUE == bf_cluster_node_has_harness(&stOffice, "deepseek"));
  CHECK(BF_BOT_DEV_HARNESS_READY == bf_cluster_eval_bot_dev_cap(&stOffice, "deepseek"));
  CHECK(DM_FALSE == bf_cluster_node_has_harness(&stTablet, "deepseek"));
  CHECK(BF_BOT_DEV_CONTROL_ONLY == bf_cluster_eval_bot_dev_cap(&stTablet, "deepseek"));
  CHECK(DM_FALSE == bf_cluster_node_has_harness(&stOffice, "claude"));

  /* 2. deepseek Bot 切到空 harnesses_json 桌面节点成功，claude Bot 仍返 HARNESS_NOT_ENABLED */
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64BotID = 2;
  snprintf(stReq.acTargetDeviceID, sizeof(stReq.acTargetDeviceID), "dev_office_empty");
  CHECK(DM_OK == bf_cluster_bot_exec_device_switch(&stReq, &stResp));
  CHECK(0 == strcmp(stResp.acExecDeviceID, "dev_office_empty"));

  snprintf(g_stEnv.stBot2.acVendor, sizeof(g_stEnv.stBot2.acVendor), "claude");
  CHECK(BF_CLUSTER_E_HARNESS_NOT_ENABLED == bf_cluster_bot_exec_device_switch(&stReq, &stResp));

  /* 3. bf_cluster_sync_local_harnesses 即使无 CLI 探针也写入 deepseek，且重启不被 "[]" 抹空 */
  bf_cluster_sync_local_harnesses();
  memset(&stLocal, 0, sizeof(stLocal));
  CHECK(DM_OK == bf_cluster_node_get("dev_mac_anom6", &stLocal));
  CHECK(NULL != strstr(stLocal.acHarnessesJson, "\"deepseek\""));
  CHECK(DM_OK == bf_cluster_local_harnesses_update(
                     "[{\"vendor\":\"claude\",\"enabled\":true,\"status\":\"ok\"},"
                     "{\"vendor\":\"codex\",\"enabled\":true,\"status\":\"ok\"}]"));
  test__drain_loop();

  bf_biz_cluster_fini();
  dm_set_init_phase(DM_TRUE);
  stOpt.pcLocalHarnessesJson = "[]";
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);
  memset(&stLocal, 0, sizeof(stLocal));
  CHECK(DM_OK == bf_cluster_node_get("dev_mac_anom6", &stLocal));
  CHECK(NULL != strstr(stLocal.acHarnessesJson, "\"claude\""));
  CHECK(NULL != strstr(stLocal.acHarnessesJson, "\"codex\""));
  /* #41509: 探针尚未返回前（u32Cnt==0），bf_cluster_sync_local_harnesses 不得抹掉已持久化非空列表
   */
  bf_cluster_sync_local_harnesses();
  memset(&stLocal, 0, sizeof(stLocal));
  CHECK(DM_OK == bf_cluster_node_get("dev_mac_anom6", &stLocal));
  CHECK(NULL != strstr(stLocal.acHarnessesJson, "\"claude\""));
  CHECK(NULL != strstr(stLocal.acHarnessesJson, "\"codex\""));

  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  printf("[PASS] ANOM-6 api_key_harness_and_persist\n");
  return 0;
}

typedef struct test_bf661_dfx_cap
{
  uint32 u32OkCount;
  uint32 u32FailCount;
  uint32 u32SuppressedCount;
  char acLastLine[512];
} test_bf661_dfx_cap_st;

typedef void (*test_bf661_dfx_sink_fn)(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                       dm_io void *pvUser);
extern void bf_dfx_log_set_mono_ms(dm_in uint64 u64NowMonoMs);
extern void bf_dfx_log_set_sink(dm_in test_bf661_dfx_sink_fn pfSink, dm_io void *pvUser);

static void test__bf661_dfx_sink(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                 dm_io void *pvUser)
{
  test_bf661_dfx_cap_st *pstC = (test_bf661_dfx_cap_st *)pvUser;
  (void)eLevel;
  if ((NULL == pstC) || (NULL == pcLine))
  {
    return;
  }
  bf_str_copy(pstC->acLastLine, sizeof(pstC->acLastLine), pcLine);
  if (NULL != strstr(pcLine, "%%01CLUSTER/6/PRIMARY_HANDOVER(l):"))
  {
    pstC->u32OkCount++;
  }
  if (NULL != strstr(pcLine, "%%01CLUSTER/3/PRIMARY_HANDOVER_FAIL(l):"))
  {
    pstC->u32FailCount++;
    if (NULL != strstr(pcLine, "suppressed="))
    {
      pstC->u32SuppressedCount++;
    }
  }
}

static char g_acBf661LastRolePayload[512];
static char g_acBf661LastRollbackPayload[512];

static void test__bf661_on_event(dm_in const char *pcEvent, dm_in const char *pcPayloadJson,
                                 dm_io void *pvUser)
{
  test__on_event(pcEvent, pcPayloadJson, pvUser);
  if ((NULL != pcEvent) && (NULL != pcPayloadJson))
  {
    if (0 == strcmp(pcEvent, "cluster_role_changed"))
    {
      bf_str_copy(g_acBf661LastRolePayload, sizeof(g_acBf661LastRolePayload), pcPayloadJson);
    }
    else if (0 == strcmp(pcEvent, "handover_rollback"))
    {
      bf_str_copy(g_acBf661LastRollbackPayload, sizeof(g_acBf661LastRollbackPayload),
                  pcPayloadJson);
    }
  }
}

static uint32 test__bf661_count_substr(const char *pcHay, const char *pcNeedle)
{
  uint32 u32Cnt = 0u;
  const char *pcP = pcHay;
  size_t uNLen = strlen(pcNeedle);
  while ((NULL != pcP) && (NULL != (pcP = strstr(pcP, pcNeedle))))
  {
    u32Cnt++;
    pcP += uNLen;
  }
  return u32Cnt;
}

static int test_case_bf661_manual_primary_l3(const char *pcDbPath)
{
  bf_biz_cluster_opt_st stOpt;
  bf_svc_sync_opt_st stSyncOpt;
  bf_cluster_node_st stN;
  bf_cluster_status_st stSt;
  bf_cluster_handover_resp_st stHo;
  test_bf661_dfx_cap_st stDfx;
  uint64 u64Ep = 0u;
  uint32 u32I = 0u;

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  memset(&stDfx, 0, sizeof(stDfx));
  g_acBf661LastRolePayload[0] = '\0';
  g_acBf661LastRollbackPayload[0] = '\0';
  g_stEnv.i64WallMs = 1764820800000LL;
  g_stEnv.u64MonoMs = 50000u;

  bf_dfx_log_set_mono_ms(100000u);
  bf_dfx_log_set_sink(test__bf661_dfx_sink, &stDfx);

  /* 1. bf_cluster_node_is_compute 纵深防御：tier / form_factor / os */
  test__make_node(&stN, "dev_comp", "desktop", BF_ROLE_TIER_DESKTOP, DM_TRUE, DM_FALSE, 1u, "[]");
  bf_str_copy(stN.acOs, sizeof(stN.acOs), "macos");
  CHECK(DM_TRUE == bf_cluster_node_is_compute(&stN));

  stN.u32RoleTier = BF_ROLE_TIER_CONTROL_ONLY;
  CHECK(DM_FALSE == bf_cluster_node_is_compute(&stN));

  stN.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  bf_str_copy(stN.acFormFactor, sizeof(stN.acFormFactor), "tablet");
  CHECK(DM_FALSE == bf_cluster_node_is_compute(&stN));

  bf_str_copy(stN.acFormFactor, sizeof(stN.acFormFactor), "phone");
  CHECK(DM_FALSE == bf_cluster_node_is_compute(&stN));

  bf_str_copy(stN.acFormFactor, sizeof(stN.acFormFactor), "desktop");
  bf_str_copy(stN.acOs, sizeof(stN.acOs), "iPadOS");
  CHECK(DM_FALSE == bf_cluster_node_is_compute(&stN));
  bf_str_copy(stN.acOs, sizeof(stN.acOs), "iOS");
  CHECK(DM_FALSE == bf_cluster_node_is_compute(&stN));
  bf_str_copy(stN.acOs, sizeof(stN.acOs), "Android");
  CHECK(DM_FALSE == bf_cluster_node_is_compute(&stN));

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_mac_661";
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  test__make_opt(&stOpt, "dev_mac_661", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  stOpt.pfFlushSync = NULL;
  stOpt.pfForwardHandover = NULL;
  stOpt.pfOnEvent = test__bf661_on_event;
  bf_cluster_wire_default_opt(&stOpt);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);
  CHECK(DM_OK == bf_cluster_sync_transport_start(0u, NULL, NULL));

  /* 2. 离线计算目标即便 force=true 也必须拒返 DEVICE_OFFLINE */
  test__make_node(&stN, "dev_off_661", "desktop", BF_ROLE_TIER_DESKTOP, DM_FALSE, DM_FALSE, 1u,
                  "[]");
  CHECK(DM_OK == bf_cluster_node_upsert(&stN));
  CHECK(BF_CLUSTER_E_DEVICE_OFFLINE == bf_cluster_primary_promote("dev_off_661", DM_TRUE, &u64Ep));
  CHECK(stDfx.u32FailCount >= 1u);

  /* 3. 本机 6406 升主：推含单份 "event":"cluster_role_changed" 与 primary_device_id + DFX */
  g_acBf661LastRolePayload[0] = '\0';
  CHECK(DM_OK == bf_cluster_primary_promote("dev_mac_661", DM_TRUE, &u64Ep));
  CHECK(u64Ep >= 2u);
  CHECK(NULL != strstr(g_acBf661LastRolePayload, "\"event\":\"cluster_role_changed\""));
  CHECK(NULL != strstr(g_acBf661LastRolePayload, "\"primary_device_id\":\"dev_mac_661\""));
  CHECK(1u == test__bf661_count_substr(g_acBf661LastRolePayload, "\"event\""));
  CHECK(stDfx.u32OkCount >= 1u);

  /* 4. force_promote_accept：按 max(local+1, min_epoch) 升主并拒绝错误目标 */
  CHECK(DM_INVALID == bf_cluster_primary_force_promote_accept("dev_other_661", 10u, &stHo));
  CHECK(DM_OK == bf_cluster_primary_force_promote_accept("dev_mac_661", 12u, &stHo));
  CHECK(DM_TRUE == stHo.bOk);
  CHECK(0 == strcmp(stHo.acState, "committed"));
  CHECK(12u == stHo.u64ClusterEpoch);
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_PRIMARY == stSt.eRole);
  CHECK(12u == stSt.u64ClusterEpoch);

  /* 5. 主节点在真实 transport 活跃但目标未认证 Channel 2 时，冻结前同步拒返 DEVICE_OFFLINE */
  test__make_node(&stN, "dev_win_661", "desktop", BF_ROLE_TIER_DESKTOP, DM_TRUE, DM_FALSE, 1u,
                  "[]");
  CHECK(DM_OK == bf_cluster_node_upsert(&stN));
  CHECK(BF_CLUSTER_E_DEVICE_OFFLINE == bf_cluster_primary_handover("dev_win_661", DM_FALSE, &stHo));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_PRIMARY == stSt.eRole);
  CHECK(DM_FALSE == stSt.bWriteFrozen);

  /* 6. BF-658 60s 限频：60s 内连续失败最多放行 5 条，+61s 后下一条带 suppressed= */
  stDfx.u32FailCount = 0u;
  stDfx.u32SuppressedCount = 0u;
  bf_dfx_log_set_mono_ms(200000u);
  for (u32I = 0u; u32I < 8u; u32I++)
  {
    CHECK(BF_CLUSTER_E_DEVICE_OFFLINE ==
          bf_cluster_primary_promote("dev_off_661", DM_TRUE, &u64Ep));
  }
  CHECK(stDfx.u32FailCount <= 5u);
  bf_dfx_log_set_mono_ms(261000u);
  CHECK(BF_CLUSTER_E_DEVICE_OFFLINE == bf_cluster_primary_promote("dev_off_661", DM_TRUE, &u64Ep));
  CHECK(stDfx.u32SuppressedCount >= 1u);

  bf_dfx_log_set_sink(NULL, NULL);
  bf_dfx_log_set_mono_ms(0u);
  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sync_transport_stop();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  test__drain_loop();
  printf("[PASS] test_case_bf661_manual_primary_l3\n");
  return 0;
}

extern bool_t bf__cl_rturn_keepalive_armed(void);

static int test_case_bf670_rturn_lazy_timer_and_fini(const char *pcDbPath)
{
  bf_biz_cluster_opt_st stOpt;
  bf_svc_sync_opt_st stSyncOpt;

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.i64WallMs = 1764820800000LL;
  g_stEnv.u64MonoMs = 50000u;

  (void)dm_fs_rm_rf(pcDbPath);
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_bf670";
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  test__make_opt(&stOpt, "dev_bf670", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  stOpt.pfFlushSync = NULL;
  stOpt.pfForwardHandover = NULL;
  bf_cluster_wire_default_opt(&stOpt);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  /* 1. 0 active rturns: keepalive timer must stay disarmed even across watchdog cfg update */
  CHECK(DM_FALSE == bf_cluster_rturn_has_active());
  CHECK(DM_FALSE == bf__cl_rturn_keepalive_armed());
  bf_cluster_rturn_set_watchdog_cfg(60000u, 5000u);
  CHECK(DM_FALSE == bf__cl_rturn_keepalive_armed());

  /* 2. 0->1 active rturn arms keepalive timer; watchdog cfg keeps it armed */
  memset(&g_astOutRTurns[0], 0, sizeof(g_astOutRTurns[0]));
  g_astOutRTurns[0].bUsed = DM_TRUE;
  g_astOutRTurns[0].i64TurnID = 67001;
  g_astOutRTurns[0].i64BotID = 101;
  bf__cl_rturn_keepalive_sync();
  CHECK(DM_TRUE == bf_cluster_rturn_has_active());
  CHECK(DM_TRUE == bf__cl_rturn_keepalive_armed());
  bf_cluster_rturn_set_watchdog_cfg(60000u, 15000u);
  CHECK(DM_TRUE == bf__cl_rturn_keepalive_armed());

  /* 3. bf_biz_cluster_fini() while active rturn exists must clear tables & disarm timer (0B leak)
   */
  bf_biz_cluster_fini();
  CHECK(DM_FALSE == bf_cluster_rturn_has_active());
  CHECK(DM_FALSE == bf__cl_rturn_keepalive_armed());

  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  test__drain_loop();
  (void)dm_fs_rm_rf(pcDbPath);
  printf("[PASS] TC-BF670 cluster rturn lazy timer & fini teardown\n");
  return 0;
}

static int test_case_bf675_allow_takeover_default_and_v3_migration(const char *pcFreshDb,
                                                                   const char *pcLegacyDb)
{
  bf_biz_cluster_opt_st stOpt;
  bf_cluster_status_st stStatus;
  bf_cluster_remote_ctrl_resp_st stRc;
  bf_cluster_node_st stNode;
  bf_bot_managed_item_st stItem;
  bf_cluster_allow_ent_st stAllow;
  uint32 u32ManagedCnt = 0u;
  uint8 au8MacPriv[DM_CRYPTO_ED25519_PRIV_LEN];
  uint8 au8MacPub[DM_CRYPTO_ED25519_PUB_LEN];
  bf_tool_exec_req_st stExec;
  bf_tool_exec_resp_st stExecResp;

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.i64WallMs = 1764820800000LL;
  g_stEnv.u64MonoMs = 60000u;
  g_stEnv.stBot2.i64BotID = 2;
  snprintf(g_stEnv.stBot2.acVendor, sizeof(g_stEnv.stBot2.acVendor), "claude");
  snprintf(g_stEnv.stBot2.acExecDeviceID, sizeof(g_stEnv.stBot2.acExecDeviceID), "dev_caller_675");
  g_stEnv.stBot2.i64BindEpoch = 2;

  /* TC-BF675-01: 全新空库初始化默认 allow_desktop_takeover == DM_TRUE */
  (void)dm_fs_rm_rf(pcFreshDb);
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcFreshDb));
  test__make_opt(&stOpt, "dev_bf675_fresh", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  memset(&stStatus, 0, sizeof(stStatus));
  CHECK(DM_OK == bf_cluster_status_get(&stStatus));
  CHECK(DM_TRUE == stStatus.bAllowDesktopTakeover);
  CHECK(DM_OK == bf_cluster_remote_control_policy(BF_CLUSTER_ROLE_UI, "get", DM_FALSE, &stRc));
  CHECK(DM_TRUE == stRc.bAllowDesktopTakeover);

  bf_biz_cluster_fini();
  dm_db_close();
  test__drain_loop();
  (void)dm_fs_rm_rf(pcFreshDb);

  /* TC-BF675-02: 老库 v2 (无 allow_desktop_takeover_explicit 列, allow_desktop_takeover=0)
   * 经 v3 幂等迁移升级为 DM_TRUE，再次重启不重复迁移且仍保持 DM_TRUE */
  (void)dm_fs_rm_rf(pcLegacyDb);
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcLegacyDb));
  CHECK(DM_OK == dm_db_exec(dm_db_init_handle(),
                            "CREATE TABLE IF NOT EXISTS dm_schema_version ("
                            "  mod        TEXT PRIMARY KEY,"
                            "  ver        INTEGER NOT NULL,"
                            "  updated_ms INTEGER NOT NULL"
                            ");"
                            "CREATE TABLE IF NOT EXISTS dev_node ("
                            "  device_id          TEXT PRIMARY KEY,"
                            "  name               TEXT NOT NULL DEFAULT '',"
                            "  os                 TEXT NOT NULL DEFAULT '',"
                            "  device_form_factor TEXT NOT NULL DEFAULT 'desktop',"
                            "  role_tier          INTEGER NOT NULL DEFAULT 1,"
                            "  is_metered         INTEGER NOT NULL DEFAULT 0,"
                            "  online             INTEGER NOT NULL DEFAULT 0,"
                            "  rtt_ms             INTEGER NOT NULL DEFAULT 0,"
                            "  addr_lan           TEXT NOT NULL DEFAULT '',"
                            "  addr_tsnet         TEXT NOT NULL DEFAULT '',"
                            "  harnesses_json     TEXT NOT NULL DEFAULT '[]',"
                            "  last_sync_seq      INTEGER NOT NULL DEFAULT 0,"
                            "  last_seen_ms       INTEGER NOT NULL DEFAULT 0,"
                            "  updated_ms         INTEGER NOT NULL"
                            ");"
                            "CREATE TABLE IF NOT EXISTS dev_cluster_state ("
                            "  id                     INTEGER PRIMARY KEY CHECK (id = 1),"
                            "  cluster_epoch          INTEGER NOT NULL DEFAULT 1,"
                            "  voted_epoch            INTEGER NOT NULL DEFAULT 0,"
                            "  voted_for              TEXT NOT NULL DEFAULT '',"
                            "  primary_device_id      TEXT NOT NULL DEFAULT '',"
                            "  policy_mode            TEXT NOT NULL DEFAULT 'auto_priority',"
                            "  preferred_primary_id   TEXT NOT NULL DEFAULT '',"
                            "  outage_timeout_sec     INTEGER NOT NULL DEFAULT 300,"
                            "  relay_bw_limit_kbps    INTEGER NOT NULL DEFAULT 0,"
                            "  allow_desktop_takeover INTEGER NOT NULL DEFAULT 0,"
                            "  updated_ms             INTEGER NOT NULL"
                            ");"
                            "CREATE TABLE IF NOT EXISTS dev_account_state ("
                            "  id            INTEGER PRIMARY KEY CHECK (id = 1),"
                            "  account_name  TEXT NOT NULL DEFAULT '',"
                            "  group_key_ref TEXT NOT NULL DEFAULT '',"
                            "  avatar_json   TEXT NOT NULL DEFAULT '{}',"
                            "  enrolled      INTEGER NOT NULL DEFAULT 0,"
                            "  enrolled_ms   INTEGER NOT NULL DEFAULT 0,"
                            "  updated_ms    INTEGER NOT NULL"
                            ");"
                            "CREATE TABLE IF NOT EXISTS dev_cluster_allowlist ("
                            "  device_id          TEXT PRIMARY KEY,"
                            "  device_name        TEXT NOT NULL DEFAULT '',"
                            "  role_tier          INTEGER NOT NULL DEFAULT 1,"
                            "  ed25519_pub_hex    TEXT NOT NULL,"
                            "  x25519_pub_hex     TEXT NOT NULL,"
                            "  revoked            INTEGER NOT NULL DEFAULT 0,"
                            "  enrolled_ms        INTEGER NOT NULL,"
                            "  updated_ms         INTEGER NOT NULL,"
                            "  session_token_hash TEXT NOT NULL DEFAULT ''"
                            ");"
                            "CREATE TABLE IF NOT EXISTS bot_managed_device ("
                            "  bot_id           INTEGER NOT NULL,"
                            "  target_device_id TEXT NOT NULL,"
                            "  scope_mask       INTEGER NOT NULL DEFAULT 7,"
                            "  enabled          INTEGER NOT NULL DEFAULT 1,"
                            "  updated_ms       INTEGER NOT NULL,"
                            "  PRIMARY KEY (bot_id, target_device_id)"
                            ");"
                            "CREATE TABLE IF NOT EXISTS dev_proj_sync_policy ("
                            "  proj_uid     TEXT PRIMARY KEY,"
                            "  sync_enabled INTEGER NOT NULL DEFAULT 1,"
                            "  updated_ms   INTEGER NOT NULL"
                            ");"
                            "INSERT INTO dm_schema_version(mod, ver, updated_ms) "
                            "VALUES('biz_cluster', 2, 1000);"
                            "INSERT INTO dev_cluster_state(id, allow_desktop_takeover, updated_ms) "
                            "VALUES(1, 0, 1000);"));
  test__make_opt(&stOpt, "dev_bf675_legacy", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  CHECK(DM_OK == bf_cluster_status_get(&stStatus));
  CHECK(DM_TRUE == stStatus.bAllowDesktopTakeover);
  CHECK(DM_OK == bf_cluster_remote_control_policy(BF_CLUSTER_ROLE_UI, "get", DM_FALSE, &stRc));
  CHECK(DM_TRUE == stRc.bAllowDesktopTakeover);

  /* 重启一次验证 v3 幂等：仍为 DM_TRUE */
  bf_biz_cluster_fini();
  dm_db_close();
  test__drain_loop();
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcLegacyDb));
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);
  CHECK(DM_OK == bf_cluster_status_get(&stStatus));
  CHECK(DM_TRUE == stStatus.bAllowDesktopTakeover);

  /* TC-BF675-03: UI 显式关闭 -> 落库重启仍保留 DM_FALSE + cua.action 硬拦 DM_PERM
   * + MOBILE set 红线拦截 + 再显式开启重启保持 DM_TRUE */
  CHECK(DM_OK == bf_cluster_remote_control_policy(BF_CLUSTER_ROLE_UI, "set", DM_FALSE, &stRc));
  CHECK(DM_FALSE == stRc.bAllowDesktopTakeover);
  test__drain_loop();

  bf_biz_cluster_fini();
  dm_db_close();
  test__drain_loop();

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcLegacyDb));
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  CHECK(DM_OK == bf_cluster_status_get(&stStatus));
  CHECK(DM_FALSE == stStatus.bAllowDesktopTakeover);
  CHECK(DM_OK == bf_cluster_remote_control_policy(BF_CLUSTER_ROLE_UI, "get", DM_FALSE, &stRc));
  CHECK(DM_FALSE == stRc.bAllowDesktopTakeover);

  /* 显式关闭态下 cua.action 仍硬拦 DM_PERM */
  test__make_node(&stNode, "dev_bf675_legacy", "desktop", BF_ROLE_TIER_DESKTOP, DM_TRUE, DM_FALSE,
                  1u, "[]");
  CHECK(DM_OK == bf_cluster_node_upsert(&stNode));
  memset(&stItem, 0, sizeof(stItem));
  snprintf(stItem.acTargetDeviceID, sizeof(stItem.acTargetDeviceID), "dev_bf675_legacy");
  stItem.bEnabled = DM_TRUE;
  stItem.u32ScopeMask = BF_MANAGED_SCOPE_ALL;
  CHECK(DM_OK == bf_cluster_bot_managed_devices_set(2, &stItem, 1u, &u32ManagedCnt));
  CHECK(DM_OK == dm_crypto_ed25519_keygen(au8MacPriv, au8MacPub));
  memset(&stAllow, 0, sizeof(stAllow));
  snprintf(stAllow.acDeviceID, sizeof(stAllow.acDeviceID), "dev_caller_675");
  snprintf(stAllow.acDeviceName, sizeof(stAllow.acDeviceName), "Caller");
  stAllow.u32RoleTier = BF_ROLE_TIER_LAPTOP;
  test__hex_encode(au8MacPub, sizeof(au8MacPub), stAllow.acEd25519PubHex);
  stAllow.iRevoked = BF_ALLOW_ST_ACTIVE;
  CHECK(DM_OK == bf_cluster_allowlist_add(&stAllow));

  memset(&stExec, 0, sizeof(stExec));
  stExec.i64BotID = 2;
  stExec.i64ProjID = 10;
  stExec.u64ClusterEpoch = 1u;
  stExec.i64BindEpoch = 2;
  snprintf(stExec.acProjUID, sizeof(stExec.acProjUID), "proj1");
  snprintf(stExec.acOriginDeviceID, sizeof(stExec.acOriginDeviceID), "dev_caller_675");
  snprintf(stExec.acTargetDeviceID, sizeof(stExec.acTargetDeviceID), "dev_bf675_legacy");
  snprintf(stExec.acOp, sizeof(stExec.acOp), "cua.action");
  snprintf(stExec.acTargetPath, sizeof(stExec.acTargetPath), "/workspace/proj1/a.c");
  snprintf(stExec.acPayloadSha256, sizeof(stExec.acPayloadSha256),
           "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  snprintf(stExec.acNonce, sizeof(stExec.acNonce), "bf675-nonce-1");
  CHECK(DM_OK == test__cluster_tool_exec_sign(au8MacPriv, &stExec, stExec.au8Sig));
  stExec.bHasSig = DM_TRUE;
  CHECK(DM_PERM == bf_cluster_dev_tool_exec(&stExec, &stExecResp));

  /* MOBILE 角色 set true/false 均须硬拦 DM_PERM */
  CHECK(DM_PERM == bf_cluster_remote_control_policy(BF_CLUSTER_ROLE_MOBILE, "set", DM_TRUE, &stRc));
  CHECK(DM_PERM ==
        bf_cluster_remote_control_policy(BF_CLUSTER_ROLE_MOBILE, "set", DM_FALSE, &stRc));
  CHECK(DM_OK == bf_cluster_status_get(&stStatus));
  CHECK(DM_FALSE == stStatus.bAllowDesktopTakeover);

  /* 再显式开启 -> 落库重启保持 DM_TRUE */
  CHECK(DM_OK == bf_cluster_remote_control_policy(BF_CLUSTER_ROLE_UI, "set", DM_TRUE, &stRc));
  CHECK(DM_TRUE == stRc.bAllowDesktopTakeover);
  test__drain_loop();

  bf_biz_cluster_fini();
  dm_db_close();
  test__drain_loop();

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcLegacyDb));
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);
  CHECK(DM_OK == bf_cluster_status_get(&stStatus));
  CHECK(DM_TRUE == stStatus.bAllowDesktopTakeover);

  bf_biz_cluster_fini();
  dm_db_close();
  test__drain_loop();
  (void)dm_fs_rm_rf(pcLegacyDb);
  printf("[PASS] TC-BF675-01/02/03 allow_desktop_takeover default ON, v3 migration & explicit "
         "disable persistence\n");
  return 0;
}

extern uint32 bf__cluster_lan_ip_rank(dm_in const char *pcIp);

typedef struct test_bf654_dfx_cap
{
  bool_t bSawLanLoopback;
  bool_t bSawSyncLoopback;
} test_bf654_dfx_cap_st;

typedef struct test_bf654_conn_ctx
{
  bool_t bDone;
  int iStatus;
  bool_t bClosed;
} test_bf654_conn_ctx_st;

static void test__bf654_env_set(const char *pcName, const char *pcVal)
{
#ifdef _WIN32
  (void)_putenv_s(pcName, (NULL != pcVal) ? pcVal : "");
#else
  if ((NULL != pcVal) && ('\0' != pcVal[0]))
  {
    (void)dm_os_setenv(pcName, pcVal);
  }
  else
  {
    (void)dm_os_unsetenv(pcName);
  }
#endif
}

static void test__bf654_dfx_sink(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                 dm_io void *pvUser)
{
  test_bf654_dfx_cap_st *pstCap = (test_bf654_dfx_cap_st *)pvUser;
  (void)eLevel;
  if ((NULL == pstCap) || (NULL == pcLine))
  {
    return;
  }
  if ((NULL != strstr(pcLine, "LAN_BEACON_STARTED")) && (NULL != strstr(pcLine, "bind=127.0.0.1")))
  {
    pstCap->bSawLanLoopback = DM_TRUE;
  }
  if ((NULL != strstr(pcLine, "SYNC_TR_LISTEN")) && (NULL != strstr(pcLine, "bind=127.0.0.1")))
  {
    pstCap->bSawSyncLoopback = DM_TRUE;
  }
}

static void test__bf654_on_close(dm_io dm_handle_st *pstH)
{
  test_bf654_conn_ctx_st *pstC = (test_bf654_conn_ctx_st *)pstH->data;
  if (NULL != pstC)
  {
    pstC->bClosed = DM_TRUE;
  }
  dm_free_tag(pstH);
}

static void test__bf654_on_connect(dm_io dm_connect_st *pstReq, dm_in int iStatus)
{
  test_bf654_conn_ctx_st *pstC = (test_bf654_conn_ctx_st *)pstReq->data;
  dm_tcp_st *pstTcp = (dm_tcp_st *)pstReq->handle;
  if (NULL != pstC)
  {
    pstC->bDone = DM_TRUE;
    pstC->iStatus = iStatus;
  }
  dm_free_tag(pstReq);
  if (NULL != pstTcp)
  {
    dm_close((dm_handle_st *)pstTcp, test__bf654_on_close);
  }
}

static int test_case_bf654_loopback_bind_env(const char *pcDbPath)
{
  bf_biz_cluster_opt_st stOpt;
  bf_svc_sync_opt_st stSyncOpt;
  bf_svc_sync_transport_hooks_st stHooks;
  test_bf654_dfx_cap_st stCap;
  test_bf654_conn_ctx_st stConn;
  char acOldBind[64];
  char acOldLanHost[64];
  char acOldSyncHost[64];
  char acOldLanLb[64];
  char acOldSyncPort[64];
  const char *pcEnv = NULL;
  uint16 u16Port = 0u;
  dm_tcp_st *pstCli = NULL;
  dm_connect_st *pstReq = NULL;
  struct sockaddr_in stAddr;
  uint32 u32Tick = 0u;

  acOldBind[0] = '\0';
  acOldLanHost[0] = '\0';
  acOldSyncHost[0] = '\0';
  acOldLanLb[0] = '\0';
  acOldSyncPort[0] = '\0';
  pcEnv = getenv("BOTFLOW_BIND_LOOPBACK");
  if (NULL != pcEnv)
    bf_str_copy(acOldBind, sizeof(acOldBind), pcEnv);
  pcEnv = getenv("BOTFLOW_LAN_BIND_HOST");
  if (NULL != pcEnv)
    bf_str_copy(acOldLanHost, sizeof(acOldLanHost), pcEnv);
  pcEnv = getenv("BOTFLOW_SYNC_BIND_HOST");
  if (NULL != pcEnv)
    bf_str_copy(acOldSyncHost, sizeof(acOldSyncHost), pcEnv);
  pcEnv = getenv("BOTFLOW_LAN_LOOPBACK");
  if (NULL != pcEnv)
    bf_str_copy(acOldLanLb, sizeof(acOldLanLb), pcEnv);
  pcEnv = getenv("BOTFLOW_SYNC_PORT");
  if (NULL != pcEnv)
    bf_str_copy(acOldSyncPort, sizeof(acOldSyncPort), pcEnv);

  /* 1. Production default (env unset): 127.0.0.1 is NOT treated as LAN rank=2 */
  test__bf654_env_set("BOTFLOW_BIND_LOOPBACK", NULL);
  test__bf654_env_set("BOTFLOW_LAN_BIND_HOST", NULL);
  test__bf654_env_set("BOTFLOW_SYNC_BIND_HOST", NULL);
  test__bf654_env_set("BOTFLOW_LAN_LOOPBACK", NULL);
  CHECK(0u == bf__cluster_lan_ip_rank("127.0.0.1"));

  /* 2. Specific LAN override enables loopback rank=2 */
  test__bf654_env_set("BOTFLOW_LAN_BIND_HOST", "127.0.0.1");
  CHECK(2u == bf__cluster_lan_ip_rank("127.0.0.1"));
  test__bf654_env_set("BOTFLOW_LAN_BIND_HOST", NULL);

  /* 3. BOTFLOW_BIND_LOOPBACK=1 binds both LAN UDP & Sync TCP to 127.0.0.1 */
  test__bf654_env_set("BOTFLOW_BIND_LOOPBACK", "1");
  test__bf654_env_set("BOTFLOW_SYNC_PORT", "0");
  CHECK(2u == bf__cluster_lan_ip_rank("127.0.0.1"));

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  memset(&stHooks, 0, sizeof(stHooks));
  memset(&stCap, 0, sizeof(stCap));
  memset(&stConn, 0, sizeof(stConn));
  g_stEnv.i64WallMs = 1764820800000LL;
  g_stEnv.u64MonoMs = 10000u;

  bf_dfx_log_set_sink(test__bf654_dfx_sink, &stCap);
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_win_bf654";
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  test__make_opt(&stOpt, "dev_win_bf654", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  CHECK(DM_OK == bf_cluster_lan_beacon_start(0u));
  CHECK(DM_TRUE == stCap.bSawLanLoopback);
  CHECK(DM_OK == bf_svc_sync_transport_start(0u, &stHooks));
  CHECK(DM_TRUE == stCap.bSawSyncLoopback);
  u16Port = bf_svc_sync_transport_port();
  CHECK(u16Port > 0u);

  pstCli = (dm_tcp_st *)dm_calloc_tag(1u, sizeof(dm_tcp_st), DM_MEM_TAG_UV_TCP);
  pstReq = (dm_connect_st *)dm_calloc_tag(1u, sizeof(dm_connect_st), DM_MEM_TAG_SCENARIO);
  CHECK((NULL != pstCli) && (NULL != pstReq));
  CHECK(0 == dm_tcp_init(dm_default_loop(), pstCli));
  pstCli->data = &stConn;
  pstReq->data = &stConn;
  memset(&stAddr, 0, sizeof(stAddr));
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  CHECK(0 ==
        dm_tcp_connect(pstReq, pstCli, (const struct sockaddr *)&stAddr, test__bf654_on_connect));
  for (u32Tick = 0u;
       (u32Tick < 40u) && ((DM_FALSE == stConn.bDone) || (DM_FALSE == stConn.bClosed)); u32Tick++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(5u);
  }
  CHECK((DM_TRUE == stConn.bDone) && (0 == stConn.iStatus) && (DM_TRUE == stConn.bClosed));

  bf_svc_sync_transport_stop();
  bf_cluster_lan_beacon_stop();
  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  bf_dfx_log_set_sink(NULL, NULL);

  test__bf654_env_set("BOTFLOW_BIND_LOOPBACK", ('\0' != acOldBind[0]) ? acOldBind : NULL);
  test__bf654_env_set("BOTFLOW_LAN_BIND_HOST", ('\0' != acOldLanHost[0]) ? acOldLanHost : NULL);
  test__bf654_env_set("BOTFLOW_SYNC_BIND_HOST", ('\0' != acOldSyncHost[0]) ? acOldSyncHost : NULL);
  test__bf654_env_set("BOTFLOW_LAN_LOOPBACK", ('\0' != acOldLanLb[0]) ? acOldLanLb : NULL);
  test__bf654_env_set("BOTFLOW_SYNC_PORT", ('\0' != acOldSyncPort[0]) ? acOldSyncPort : NULL);
  printf("  [PASS] TC-BF654-01: BOTFLOW_BIND_LOOPBACK=1 binds LAN+Sync to 127.0.0.1\n");
  return 0;
}

static int test_case_bf898_mobile_allowlist_node_list_and_ws_presence(dm_in const char *pcDbPath)
{
  bf_biz_cluster_opt_st stOpt;
  bf_svc_sync_opt_st stSyncOpt;
  bf_bot_managed_dev_view_st astViews[BF_CLUSTER_NODE_MAX];
  char acIpadTok[80];
  char acAndroidTok[80];
  char acRevokedTok[80];
  char acDevOut[BF_CLUSTER_DEV_ID_CAP];
  char acWinner[BF_CLUSTER_DEV_ID_CAP];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  bool_t bFoundIpad = DM_FALSE;
  bool_t bFoundAndroid = DM_FALSE;
  bool_t bFoundRevoked = DM_FALSE;

  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_mac_primary";
  stSyncOpt.u32DebounceMs = 50u;
  stOpt.pcLocalDeviceID = "dev_mac_primary";
  stOpt.pcLocalName = "Mac Mini";
  stOpt.pcLocalOs = "macos";
  stOpt.pcLocalFormFactor = "desktop";
  stOpt.u32LocalRoleTier = BF_ROLE_TIER_WORKSTATION;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  CHECK(DM_OK == bf_cluster_session_token_issue("ipad_air4_01", "iPad Air 4",
                                                BF_ROLE_TIER_CONTROL_ONLY, acIpadTok,
                                                sizeof(acIpadTok), acDevOut, sizeof(acDevOut)));
  CHECK(0 == strcmp(acDevOut, "ipad_air4_01"));
  CHECK(DM_OK == bf_cluster_session_token_issue("android_mob_01", "vivo V2463A",
                                                BF_ROLE_TIER_CONTROL_ONLY, acAndroidTok,
                                                sizeof(acAndroidTok), acDevOut, sizeof(acDevOut)));
  CHECK(DM_OK == bf_cluster_session_token_issue("iphone_revoked_01", "Revoked Phone",
                                                BF_ROLE_TIER_CONTROL_ONLY, acRevokedTok,
                                                sizeof(acRevokedTok), acDevOut, sizeof(acDevOut)));
  CHECK(DM_OK == bf_cluster_allowlist_revoke("iphone_revoked_01"));

  memset(acDevOut, 0, sizeof(acDevOut));
  CHECK(DM_TRUE == bf_cluster_session_token_verify_dev(acIpadTok, acDevOut, sizeof(acDevOut)));
  CHECK(0 == strcmp(acDevOut, "ipad_air4_01"));

  /* Connect iPad Air 4 mobile WS session -> online=true in dev.node.list (bot_id=0) */
  bf_cluster_mobile_session_set("ipad_air4_01", DM_TRUE);

  memset(astViews, 0, sizeof(astViews));
  CHECK(DM_OK == bf_cluster_node_list(0, astViews, BF_CLUSTER_NODE_MAX, &u32Cnt));
  CHECK(3u == u32Cnt);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(astViews[u32I].acDeviceID, "ipad_air4_01"))
    {
      bFoundIpad = DM_TRUE;
      CHECK(DM_TRUE == astViews[u32I].bOnline);
      CHECK(BF_ROLE_TIER_CONTROL_ONLY == astViews[u32I].u32RoleTier);
      CHECK(DM_FALSE == astViews[u32I].bCanRunBot);
      CHECK(BF_BOT_DEV_CONTROL_ONLY == astViews[u32I].eBotCap);
      CHECK(0 == strcmp(astViews[u32I].acOs, "ios"));
      CHECK(0 == strcmp(astViews[u32I].acFormFactor, "tablet"));
    }
    else if (0 == strcmp(astViews[u32I].acDeviceID, "android_mob_01"))
    {
      bFoundAndroid = DM_TRUE;
      CHECK(DM_FALSE == astViews[u32I].bOnline);
      CHECK(BF_ROLE_TIER_CONTROL_ONLY == astViews[u32I].u32RoleTier);
      CHECK(DM_FALSE == astViews[u32I].bCanRunBot);
      CHECK(0 == strcmp(astViews[u32I].acOs, "android"));
      CHECK(0 == strcmp(astViews[u32I].acFormFactor, "phone"));
    }
    else if (0 == strcmp(astViews[u32I].acDeviceID, "iphone_revoked_01"))
    {
      bFoundRevoked = DM_TRUE;
    }
  }
  CHECK((DM_TRUE == bFoundIpad) && (DM_TRUE == bFoundAndroid) && (DM_FALSE == bFoundRevoked));

  /* Election must still exclude role_tier=1 controllers; bot_id>0 list stays compute-only */
  memset(acWinner, 0, sizeof(acWinner));
  CHECK(DM_OK == bf_cluster_elect_winner(acWinner, sizeof(acWinner)));
  CHECK(0 == strcmp(acWinner, "dev_mac_primary"));
  CHECK(DM_OK == bf_cluster_node_list(2, astViews, BF_CLUSTER_NODE_MAX, &u32Cnt));
  CHECK(1u == u32Cnt);

  /* Disconnect iPad WS session -> flips back to online=false */
  bf_cluster_mobile_session_set("ipad_air4_01", DM_FALSE);
  CHECK(DM_OK == bf_cluster_node_list(0, astViews, BF_CLUSTER_NODE_MAX, &u32Cnt));
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(astViews[u32I].acDeviceID, "ipad_air4_01"))
    {
      CHECK(DM_FALSE == astViews[u32I].bOnline);
    }
  }

  dm_crypto_zero(acIpadTok, sizeof(acIpadTok));
  dm_crypto_zero(acAndroidTok, sizeof(acAndroidTok));
  dm_crypto_zero(acRevokedTok, sizeof(acRevokedTok));
  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  dm_db_close();
  printf("  [PASS] TC-BF898: mobile allowlist role_tier=1 & WS online presence in dev.node.list\n");
  return 0;
}

typedef struct test_p1_5_tomb_chk
{
  const char *pcDevID;
  bool_t bNodeExists;
  bool_t bManagedExists;
  bool_t bTombExists;
  bool_t bHashExists;
  const char *pcReplayJson;
  int iReplayRc;
  uint32 u32ReplayChanged;
  int iDone;
} test_p1_5_tomb_chk_st;

static int test__p1_5_check_and_replay_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  test_p1_5_tomb_chk_st *pstC = (test_p1_5_tomb_chk_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  char acSha[DM_SHA256_HEX_SIZE];

  if (NULL != pstC->pcReplayJson)
  {
    pstC->iReplayRc = sync_apply_delta_frame(pstDb, "dev_offline_peer", pstC->pcReplayJson,
                                             strlen(pstC->pcReplayJson));
    pstC->u32ReplayChanged = g_stSync.u32LastDeltaChanged;
  }
  pstC->bNodeExists = DM_FALSE;
  if (DM_OK == dm_db_prep(pstDb, "SELECT 1 FROM dev_node WHERE device_id=?1;", &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pstC->pcDevID, -1);
    pstC->bNodeExists = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
  }
  pstC->bManagedExists = DM_FALSE;
  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT 1 FROM bot_managed_device WHERE target_device_id=?1;", &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pstC->pcDevID, -1);
    pstC->bManagedExists = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
  }
  (void)sync__tombstone_exists_db(pstDb, "dev_node", pstC->pcDevID, &pstC->bTombExists);
  (void)sync__hash_get_db(pstDb, "dev_node", pstC->pcDevID, acSha, &pstC->bHashExists);
  return DM_OK;
}

static void test__p1_5_done(dm_in int iRc, dm_io void *pvUser)
{
  test_p1_5_tomb_chk_st *pstC = (test_p1_5_tomb_chk_st *)pvUser;
  (void)iRc;
  if (NULL != pstC)
  {
    pstC->iDone = 1;
  }
}

static void test__p1_5_wait(dm_in const test_p1_5_tomb_chk_st *pstC)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + 5000u;
  while ((0 == pstC->iDone) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    if (0 == pstC->iDone)
    {
      dm_sleep(1u);
    }
  }
}

static void test__p1_5_wait_dirty(dm_in uint32 u32MinCnt)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + 2000u;
  while ((sync_dirty_count() < u32MinCnt) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    if (sync_dirty_count() < u32MinCnt)
    {
      dm_sleep(2u);
    }
  }
}

static int test_case_p1_5_dev_node_tombstone_and_anti_resurrect(dm_in const char *pcDbPath)
{
  bf_biz_cluster_opt_st stOpt;
  bf_svc_sync_opt_st stSyncOpt;
  bf_cluster_node_st stGhost;
  bf_cluster_node_st stOld;
  bf_cluster_node_st stProbe;
  bf__sync_entity_st *pstEnt = NULL;
  test_p1_5_tomb_chk_st stChk;
  uint32 u32Pruned = 0u;

  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_p15_primary";
  stSyncOpt.u32DebounceMs = 5000u;
  stOpt.pcLocalDeviceID = "dev_p15_primary";
  stOpt.pcLocalName = "Primary";
  stOpt.pcLocalOs = "macos";
  stOpt.pcLocalFormFactor = "desktop";
  stOpt.u32LocalRoleTier = BF_ROLE_TIER_WORKSTATION;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  bf_svc_sync_set_epoch(5u, DM_TRUE);
  bf_svc_sync_set_primary("dev_p15_primary");
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  pstEnt = sync__find_entity("dev_node");
  CHECK((NULL != pstEnt) && (NULL != pstEnt->stReg.pfDelete));

  /* 1. bf_cluster_node_remove -> atomic DB delete + sync_tombstone + stale put rejected */
  test__make_node(&stGhost, "dev_p15_ghost", "desktop", BF_ROLE_TIER_DESKTOP, DM_FALSE, DM_FALSE,
                  1u, "[]");
  stGhost.i64LastSeenMs = g_stEnv.i64WallMs - 10000LL;
  stGhost.i64UpdatedMs = g_stEnv.i64WallMs;
  CHECK(DM_OK == bf_cluster_node_upsert(&stGhost));
  test__drain_loop();
  CHECK(DM_OK == bf_cluster_node_remove("dev_p15_ghost"));
  CHECK(DM_NOT_FOUND == bf_cluster_node_get("dev_p15_ghost", &stProbe));
  test__p1_5_wait_dirty(1u);
  CHECK(sync_dirty_count() >= 1u);

  memset(&stChk, 0, sizeof(stChk));
  stChk.pcDevID = "dev_p15_ghost";
  stChk.pcReplayJson =
      "{\"type\":\"delta\",\"epoch\":5,\"seq\":9,\"items\":["
      "{\"entity_type\":\"dev_node\",\"uid\":\"dev_p15_ghost\",\"op\":\"put\",\"deleted_ms\":0,"
      "\"payload\":{\"device_id\":\"dev_p15_ghost\",\"name\":\"Ghost\",\"os\":\"windows\","
      "\"device_form_factor\":\"desktop\",\"role_tier\":20,\"online\":1,"
      "\"updated_ms\":1999999999000}}]}";
  CHECK(DM_OK == dm_db_submit(test__p1_5_check_and_replay_db, test__p1_5_done, &stChk));
  test__p1_5_wait(&stChk);
  CHECK(1 == stChk.iDone);
  CHECK((DM_OK == stChk.iReplayRc) && (0u == stChk.u32ReplayChanged));
  CHECK((DM_FALSE == stChk.bNodeExists) && (DM_FALSE == stChk.bManagedExists));
  CHECK((DM_TRUE == stChk.bTombExists) && (DM_FALSE == stChk.bHashExists));

  /* 2. bf_cluster_node_prune_offline -> atomic DB delete + durable tombstone */
  test__make_node(&stOld, "dev_p15_old", "desktop", BF_ROLE_TIER_DESKTOP, DM_FALSE, DM_FALSE, 1u,
                  "[]");
  stOld.i64LastSeenMs = g_stEnv.i64WallMs - (48LL * 3600LL * 1000LL);
  stOld.i64UpdatedMs = stOld.i64LastSeenMs;
  CHECK(DM_OK == bf_cluster_node_upsert(&stOld));
  test__drain_loop();
  CHECK(DM_OK == bf_cluster_node_prune_offline(g_stEnv.i64WallMs, 3600LL * 1000LL, &u32Pruned));
  CHECK(1u == u32Pruned);
  test__drain_loop();
  memset(&stChk, 0, sizeof(stChk));
  stChk.pcDevID = "dev_p15_old";
  CHECK(DM_OK == dm_db_submit(test__p1_5_check_and_replay_db, test__p1_5_done, &stChk));
  test__p1_5_wait(&stChk);
  CHECK(1 == stChk.iDone);
  CHECK((DM_FALSE == stChk.bNodeExists) && (DM_TRUE == stChk.bTombExists));

  /* 3. Remote op="del" cannot self-delete local_device_id */
  memset(&stChk, 0, sizeof(stChk));
  stChk.pcDevID = "dev_p15_primary";
  stChk.pcReplayJson = "{\"type\":\"delta\",\"epoch\":5,\"seq\":11,\"items\":["
                       "{\"entity_type\":\"dev_node\",\"uid\":\"dev_p15_primary\",\"op\":\"del\","
                       "\"deleted_ms\":1796800999000}]}";
  CHECK(DM_OK == dm_db_submit(test__p1_5_check_and_replay_db, test__p1_5_done, &stChk));
  test__p1_5_wait(&stChk);
  CHECK(1 == stChk.iDone);
  CHECK(DM_TRUE == stChk.bNodeExists);

  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  dm_db_close();
  printf("  [PASS] TC-P1-5-DEVNODE: dev_node pfDelete + durable tombstone + anti-resurrect\n");
  return 0;
}

typedef struct bf871_loop_peer
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  uint8 au8Priv[DM_CRYPTO_ED25519_PRIV_LEN];
  uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
  char acDevID[64];
  char acGroupTag[40];
  bool_t bEofOrErr;
  bool_t bClosed;
  char acScratch[1024];
} bf871_loop_peer_st;

static void bf871__peer_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  bf871_loop_peer_st *pstP = (bf871_loop_peer_st *)pstH->data;
  (void)uSug;
  pstB->base = pstP->acScratch;
  pstB->len = sizeof(pstP->acScratch);
}

static void bf871__peer_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                             dm_in const dm_buf_st *pstB)
{
  bf871_loop_peer_st *pstP = (bf871_loop_peer_st *)pstS->data;
  (void)pstB;
  if ((NULL != pstP) && (nRead < 0))
    pstP->bEofOrErr = DM_TRUE;
}

static void bf871__peer_on_connect(dm_io dm_connect_st *pstReq, dm_in int iStatus)
{
  bf871_loop_peer_st *pstP = (bf871_loop_peer_st *)pstReq->data;
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
  char acPubHex[65], acSigHex[129], acMsg[128], acHello[512];
  int iLen = 0;

  if ((NULL == pstP) || (iStatus < 0))
  {
    if (NULL != pstP)
      pstP->bEofOrErr = DM_TRUE;
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstP->stTcp, bf871__peer_alloc, bf871__peer_read);
  (void)dm_hex_encode(pstP->au8Pub, sizeof(pstP->au8Pub), acPubHex, sizeof(acPubHex),
                      DM_HEX_FLAG_LOWER);
  (void)snprintf(acMsg, sizeof(acMsg), "%s:nonce-bf871", pstP->acDevID);
  (void)dm_crypto_ed25519_sign(pstP->au8Priv, (const uint8 *)acMsg, strlen(acMsg), au8Sig);
  (void)dm_hex_encode(au8Sig, sizeof(au8Sig), acSigHex, sizeof(acSigHex), DM_HEX_FLAG_LOWER);
  iLen = snprintf(acHello, sizeof(acHello),
                  "{\"proto_ver\":3,\"device_id\":\"%s\",\"name\":\"%s\","
                  "\"os\":\"linux\",\"device_form_factor\":\"desktop\",\"role\":\"follower\","
                  "\"role_tier\":20,\"cluster_epoch\":1,\"primary_device_id\":\"dev_bf871\","
                  "\"group_tag\":\"%s\",\"ed25519_pub\":\"%s\","
                  "\"nonce\":\"nonce-bf871\",\"sig_hex\":\"%s\",\"sync_port\":0}",
                  pstP->acDevID, pstP->acDevID, pstP->acGroupTag, acPubHex, acSigHex);
  (void)sync__tr_send_stream_framed(&pstP->stTcp, BF_CHAN_ID_CTRL, BF_SYNC_OP_HELLO, 1u, acHello,
                                    (uint32)iLen);
}

static void bf871__peer_on_closed(dm_io dm_handle_st *pstH)
{
  bf871_loop_peer_st *pstP = (bf871_loop_peer_st *)pstH->data;
  if (NULL != pstP)
    pstP->bClosed = DM_TRUE;
}

static int bf871__run_hello_probe(uint16 u16Port, const char *pcDevID, const char *pcGroupTag,
                                  bool_t bExpectAuthed)
{
  bf871_loop_peer_st stPeer;
  struct sockaddr_in stAddr;
  uint64 u64End = 0u;
  bool_t bAuthed = DM_FALSE;

  memset(&stPeer, 0, sizeof(stPeer));
  bf_str_copy(stPeer.acDevID, sizeof(stPeer.acDevID), pcDevID);
  bf_str_copy(stPeer.acGroupTag, sizeof(stPeer.acGroupTag), pcGroupTag);
  CHECK(DM_OK == dm_crypto_ed25519_keygen(stPeer.au8Priv, stPeer.au8Pub));
  CHECK(0 == dm_tcp_init(dm_default_loop(), &stPeer.stTcp));
  stPeer.stTcp.data = &stPeer;
  stPeer.stConn.data = &stPeer;
  memset(&stAddr, 0, sizeof(stAddr));
  CHECK(0 == dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr));
  CHECK(0 == dm_tcp_connect(&stPeer.stConn, &stPeer.stTcp, (const struct sockaddr *)&stAddr,
                            bf871__peer_on_connect));
  u64End = (uint64)bf_now_mono_ms() + 1500u;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    if ((DM_TRUE == bExpectAuthed) && (DM_TRUE == bf_svc_sync_is_direct_peer(pcDevID)))
    {
      bAuthed = DM_TRUE;
      break;
    }
    if ((DM_FALSE == bExpectAuthed) && (DM_TRUE == stPeer.bEofOrErr))
      break;
    dm_sleep(5u);
  }
  if (DM_FALSE == bExpectAuthed)
    bAuthed = bf_svc_sync_is_direct_peer(pcDevID);
  dm_close((dm_handle_st *)&stPeer.stTcp, bf871__peer_on_closed);
  u64End = (uint64)bf_now_mono_ms() + 1000u;
  while ((DM_FALSE == stPeer.bClosed) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  CHECK(bAuthed == bExpectAuthed);
  return 0;
}

static int test_case_bf871_unenrolled_loopback_hello_denied(const char *pcDbPath)
{
  bf_biz_cluster_opt_st stOpt;
  bf_svc_sync_opt_st stSyncOpt;
  bf_cluster_node_st stKnown;
  char acEnroll[] = "{\"action\":\"login\",\"account_name\":\"bf871@example.com\","
                    "\"passphrase\":\"bf871-pass-1234\"}";
  char acTag[40];
  uint16 u16Port = 0u;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_bf871";
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  test__make_opt(&stOpt, "dev_bf871", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  bf_cluster_wire_default_opt(&stOpt);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  /* Pre-seed dev_node on untouched unenrolled node: MUST STILL reject 127.0.0.1 HELLO (DM_PERM) */
  test__make_node(&stKnown, "dev_peer_871", "desktop", BF_ROLE_TIER_DESKTOP, DM_TRUE, DM_FALSE, 1u,
                  "[]");
  CHECK(DM_OK == bf_cluster_node_upsert(&stKnown));
  CHECK(DM_OK == bf_cluster_sync_transport_start(0u, NULL, NULL));
  u16Port = bf_svc_sync_transport_port();
  CHECK(u16Port > 0u);
  CHECK(0 == bf871__run_hello_probe(u16Port, "dev_peer_871", "", DM_FALSE));

  /* After enrolling with valid 32-hex group_tag, matching HELLO succeeds */
  CHECK(DM_OK == bf_cluster_enroll_rpc(DM_FRAME_F_SENSITIVE, acEnroll, strlen(acEnroll), NULL));
  memset(acTag, 0, sizeof(acTag));
  CHECK(DM_OK == bf_cluster_lan_group_tag_get(acTag, sizeof(acTag)));
  CHECK(32u == strlen(acTag));
  CHECK(0 == bf871__run_hello_probe(u16Port, "dev_peer_871", acTag, DM_TRUE));

  bf_cluster_sync_transport_stop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  test__drain_loop();
  printf("[PASS] test_case_bf871_unenrolled_loopback_hello_denied\n");
  return 0;
}

int main(void)
{
  const char *pcDir = g_acClusterRunDir;
  char acDbPath[BF_TEST_DB_PATH_CAP + 64u];
  size_t uLeak = 0u;

  dm_mem_tag_init();
  dm_set_loop_thread();

  if (DM_OK !=
      bf_test_db_fixture_make_dir("biz_cluster", g_acClusterRunDir, sizeof(g_acClusterRunDir)))
  {
    fprintf(stderr, "[FAIL] bf_test_db_fixture_make_dir(biz_cluster)\n");
    return 1;
  }

  snprintf(acDbPath, sizeof(acDbPath), "%s/c1.db", pcDir);
  if (0 != test_case_enroll_qr_avatar_sync_rc(acDbPath))
  {
    (void)dm_fs_rm_rf(pcDir);
    return 1;
  }

  snprintf(acDbPath, sizeof(acDbPath), "%s/c2.db", pcDir);
  if (0 != test_case_sleep_freeze_ntp_and_demote(acDbPath))
  {
    (void)dm_fs_rm_rf(pcDir);
    return 1;
  }

  snprintf(acDbPath, sizeof(acDbPath), "%s/c3.db", pcDir);
  if (0 != test_case_election_and_bf187_handover(acDbPath))
  {
    (void)dm_fs_rm_rf(pcDir);
    return 1;
  }

  snprintf(acDbPath, sizeof(acDbPath), "%s/c4.db", pcDir);
  if (0 != test_case_bot_exec_switch_and_no_autofailover(acDbPath))
  {
    (void)dm_fs_rm_rf(pcDir);
    return 1;
  }

  snprintf(acDbPath, sizeof(acDbPath), "%s/c5.db", pcDir);
  if (0 != test_case_managed_and_4_security_gates(acDbPath))
  {
    (void)dm_fs_rm_rf(pcDir);
    return 1;
  }

  snprintf(acDbPath, sizeof(acDbPath), "%s/c6.db", pcDir);
  if (0 != test_case_lan_udp_beacon_discovery(acDbPath))
  {
    (void)dm_fs_rm_rf(pcDir);
    return 1;
  }

  snprintf(acDbPath, sizeof(acDbPath), "%s/c7.db", pcDir);
  if (0 != test_case_bf354_host_dedup_and_remove(acDbPath))
  {
    (void)dm_fs_rm_rf(pcDir);
    return 1;
  }

  snprintf(acDbPath, sizeof(acDbPath), "%s/c8.db", pcDir);
  if (0 != test_case_bf366_heartbeat_no_storm_and_mark_offline(acDbPath))
  {
    (void)dm_fs_rm_rf(pcDir);
    return 1;
  }

  snprintf(acDbPath, sizeof(acDbPath), "%s/c9.db", pcDir);
  if (0 != test_case_bf382_and_bf384_sync_and_token(acDbPath))
  {
    (void)dm_fs_rm_rf(pcDir);
    return 1;
  }

  {
    char acSecDb[BF_TEST_DB_PATH_CAP + 64u];
    snprintf(acDbPath, sizeof(acDbPath), "%s/c10_pri.db", pcDir);
    snprintf(acSecDb, sizeof(acSecDb), "%s/c10_sec.db", pcDir);
    if (0 != test_case_bf380_usage_and_budget_sync(acDbPath, acSecDb))
    {
      (void)dm_fs_rm_rf(pcDir);
      return 1;
    }
  }

  snprintf(acDbPath, sizeof(acDbPath), "%s/c11_bf446.db", pcDir);
  if (0 != test_case_bf446_storm_wsl_direct_lan_stress(acDbPath))
  {
    (void)dm_fs_rm_rf(pcDir);
    return 1;
  }

  snprintf(acDbPath, sizeof(acDbPath), "%s/c12_bf447.db", pcDir);
  if (0 != test_case_bf447_epoch_unfreeze_and_handover_6407(acDbPath))
  {
    (void)dm_fs_rm_rf(pcDir);
    return 1;
  }

  snprintf(acDbPath, sizeof(acDbPath), "%s/c13_bf611.db", pcDir);
  if (0 != test_case_bf611_demote_no_digest_and_dedup_removes_target(acDbPath))
  {
    (void)dm_fs_rm_rf(pcDir);
    return 1;
  }

  snprintf(acDbPath, sizeof(acDbPath), "%s/c14_anom6.db", pcDir);
  if (0 != test_case_anom6_api_key_harness_and_persist(acDbPath))
  {
    (void)dm_fs_rm_rf(pcDir);
    return 1;
  }

  snprintf(acDbPath, sizeof(acDbPath), "%s/c15_bf661.db", pcDir);
  if (0 != test_case_bf661_manual_primary_l3(acDbPath))
  {
    (void)dm_fs_rm_rf(pcDir);
    return 1;
  }

  snprintf(acDbPath, sizeof(acDbPath), "%s/c16_bf670.db", pcDir);
  if (0 != test_case_bf670_rturn_lazy_timer_and_fini(acDbPath))
  {
    (void)dm_fs_rm_rf(pcDir);
    return 1;
  }

  {
    char acFreshDb[BF_TEST_DB_PATH_CAP + 64u];
    char acLegacyDb[BF_TEST_DB_PATH_CAP + 64u];
    snprintf(acFreshDb, sizeof(acFreshDb), "%s/c17_bf675_fresh.db", pcDir);
    snprintf(acLegacyDb, sizeof(acLegacyDb), "%s/c17_bf675_legacy.db", pcDir);
    if (0 != test_case_bf675_allow_takeover_default_and_v3_migration(acFreshDb, acLegacyDb))
    {
      (void)dm_fs_rm_rf(pcDir);
      return 1;
    }
  }

  snprintf(acDbPath, sizeof(acDbPath), "%s/c18_bf654.db", pcDir);
  if (0 != test_case_bf654_loopback_bind_env(acDbPath))
  {
    (void)dm_fs_rm_rf(pcDir);
    return 1;
  }

  snprintf(acDbPath, sizeof(acDbPath), "%s/c19_bf898.db", pcDir);
  if (0 != test_case_bf898_mobile_allowlist_node_list_and_ws_presence(acDbPath))
  {
    (void)dm_fs_rm_rf(pcDir);
    return 1;
  }

  snprintf(acDbPath, sizeof(acDbPath), "%s/c20_p1_5.db", pcDir);
  if (0 != test_case_p1_5_dev_node_tombstone_and_anti_resurrect(acDbPath))
  {
    (void)dm_fs_rm_rf(pcDir);
    return 1;
  }

  snprintf(acDbPath, sizeof(acDbPath), "%s/c21_bf871.db", pcDir);
  if (0 != test_case_bf871_unenrolled_loopback_hello_denied(acDbPath))
  {
    (void)dm_fs_rm_rf(pcDir);
    return 1;
  }

  (void)dm_fs_rm_rf(pcDir);
  test__drain_loop();
  (void)dm_loop_close(dm_default_loop());
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leaked: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[PASS] test_biz_cluster (all 21 suites, leaked=0)\n");
  return 0;
}
