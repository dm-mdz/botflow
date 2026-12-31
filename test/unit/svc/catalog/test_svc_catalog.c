/**
 ******************************************************************************
 * @file    test_svc_catalog.c
 * @brief   M6 模型目录与用量统计服务单元测试（覆盖 TC-SVC-021 ~ TC-SVC-023, TC-SVC-034
 *          及 P0-4/P1-5/P2-3 红队回归：重启重复 turn_uid 不翻倍、全局按 vendor 过滤、
 *          acct_provider UPDATE 生效与 M1 proc_run_isolated 探针）。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/log.h>
#include <dm/mem.h>

#include "svc/usage/bf_svc_catalog.h"
#include "common/bf_common_util.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/usage/bf_svc_usage_ext.h"
#include "svc/usage/bf_svc_usage_priv.h"

extern int catalog_perm_mode_check(dm_in const char *pcVendor, dm_in const char *pcModeID,
                                   dm_out bool_t *pbSkipPerms);

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);          \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ_INT(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    int64 _va = (int64)(a);                                                                        \
    int64 _vb = (int64)(b);                                                                        \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a,            \
              (long long)_va, #b, (long long)_vb);                                                 \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

static void wait_until_done(const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void make_temp_dir(const char *pcTag, char *pcOut, size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8Rand[4];

  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ_INT(dm_os_tmpdir(acTmp, &uLen), 0);
  memset(au8Rand, 0, sizeof(au8Rand));
  ASSERT_EQ_INT(dm_crypto_random(au8Rand, sizeof(au8Rand)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf_p2d_%s_%u_%02x%02x%02x%02x", acTmp, pcTag,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  ASSERT_EQ_INT(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

typedef struct op_wait
{
  int iPending;
  int iRc;
  int64 i64ID;
} op_wait_st;

static void on_op_done(dm_in int iRc, dm_io void *pvUser)
{
  op_wait_st *pstW = (op_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending--;
}

static void on_asset_id_done(dm_in int iRc, dm_in int64 i64ID, dm_io void *pvUser)
{
  op_wait_st *pstW = (op_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->i64ID = i64ID;
  pstW->iPending--;
}

typedef struct sum_wait
{
  int iPending;
  int iRc;
  bf_usage_summary_st stSum;
} sum_wait_st;

static void on_summary_done(dm_in int iRc, dm_in const bf_usage_query_res_st *pstRes,
                            dm_io void *pvUser)
{
  sum_wait_st *pstW = (sum_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstRes)
  {
    pstW->stSum = pstRes->stSum;
  }
  pstW->iPending--;
}

static void query_summary_sync(int64 i64ProjID, const char *pcVendor, bf_usage_summary_st *pstOut)
{
  sum_wait_st stW;

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(usage_query_turns(i64ProjID, pcVendor, 0, 0, 1u, on_summary_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stW.iRc, DM_OK);
  *pstOut = stW.stSum;
}

/* ---------- TC-SVC-021: Codex 63 轮累计防虚高 + 第 64 轮归零重建 + 同步回放 ---------- */

static void test_tc_svc_021_codex_63_turns(void)
{
  char acDir[512];
  char acDb[560];
  bf_usage_turn_in_st stIn;
  bf_usage_summary_st stSum;
  op_wait_st stW;
  int k = 0;

  make_temp_dir("cat21", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/cat.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 63;
  for (k = 1; k <= 63; k++)
  {
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64TurnID = k;
    stIn.i64ProjID = 100;
    stIn.i64ConvID = 1;
    stIn.i64BotID = 1;
    stIn.pcDeviceID = "dev_a";
    stIn.pcVendor = "codex";
    stIn.pcModel = "gpt-5-codex";
    stIn.pcSessionKey = "codex:1:sess_63";
    stIn.i64RawInputTokens = 1000LL * (int64)k;
    stIn.i64RawCacheReadTokens = 400LL * (int64)k;
    stIn.i64RawOutputTokens = 200LL * (int64)k;
    stIn.i64StartMs = 1000LL;
    stIn.i64FirstChunkMs = 1150LL;
    stIn.i64EndMs = 2150LL;
    stIn.bAlreadyNormalized = DM_FALSE;
    stIn.pcDataSource = "acp";
    ASSERT_EQ_INT(usage_record_turn_async(&stIn, on_op_done, &stW), DM_OK);
  }
  wait_until_done(&stW.iPending);

  query_summary_sync(100, "codex", &stSum);
  ASSERT_EQ_INT(stSum.i64RowCount, 63);
  ASSERT_EQ_INT(stSum.i64InputTokens, 37800);
  ASSERT_EQ_INT(stSum.i64CacheReadTokens, 25200);
  ASSERT_EQ_INT(stSum.i64OutputTokens, 12600);
  ASSERT_TRUE(stSum.dCostUsd > 0.0);

  /* 第 64 轮会话重启归零 */
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64TurnID = 64;
  stIn.i64ProjID = 100;
  stIn.i64ConvID = 1;
  stIn.i64BotID = 1;
  stIn.pcDeviceID = "dev_a";
  stIn.pcVendor = "codex";
  stIn.pcModel = "gpt-5-codex";
  stIn.pcSessionKey = "codex:1:sess_63";
  stIn.i64RawInputTokens = 500;
  stIn.i64RawCacheReadTokens = 100;
  stIn.i64RawOutputTokens = 80;
  stIn.bAlreadyNormalized = DM_FALSE;
  ASSERT_EQ_INT(usage_record_turn_async(&stIn, on_op_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);

  query_summary_sync(100, "codex", &stSum);
  ASSERT_EQ_INT(stSum.i64RowCount, 64);
  ASSERT_EQ_INT(stSum.i64InputTokens, 37800 + 400);
  ASSERT_EQ_INT(stSum.i64CacheReadTokens, 25200 + 100);
  ASSERT_EQ_INT(stSum.i64OutputTokens, 12600 + 80);

  /* 同步回放 bAlreadyNormalized=DM_TRUE 不二次做差 */
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64TurnID = 65;
  stIn.i64ProjID = 100;
  stIn.i64ConvID = 1;
  stIn.i64BotID = 1;
  stIn.pcDeviceID = "dev_b";
  stIn.pcVendor = "codex";
  stIn.pcModel = "gpt-5-codex";
  stIn.pcSessionKey = "codex:1:sess_63";
  stIn.i64RawInputTokens = 300;
  stIn.i64RawCacheReadTokens = 100;
  stIn.i64RawOutputTokens = 50;
  stIn.bAlreadyNormalized = DM_TRUE;
  ASSERT_EQ_INT(usage_record_turn_async(&stIn, on_op_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);

  query_summary_sync(100, "codex", &stSum);
  ASSERT_EQ_INT(stSum.i64RowCount, 65);
  ASSERT_EQ_INT(stSum.i64InputTokens, 37800 + 400 + 300);
  ASSERT_EQ_INT(stSum.i64CacheReadTokens, 25200 + 100 + 100);
  ASSERT_EQ_INT(stSum.i64OutputTokens, 12600 + 80 + 50);

  /* P2-3: 全局 i64ProjID=0 按 vendor 过滤 */
  query_summary_sync(0, "codex", &stSum);
  ASSERT_EQ_INT(stSum.i64RowCount, 65);
  query_summary_sync(0, "claude", &stSum);
  ASSERT_EQ_INT(stSum.i64RowCount, 0);

  bf_svc_usage_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] TC-SVC-021 codex_63_turns + P2-3 vendor filter\n");
}

/* ---------- TC-SVC-022 + P1-5: 幂等去重 + 重启重复 turn_uid 不翻倍 + 预算冷却/熔断 ---------- */

typedef struct alert_counter
{
  int iWarnCount;
  int iBlockCount;
  double dLastUsd;
} alert_counter_st;

static void on_budget_alert(dm_in int64 i64ProjID, dm_in bf_budget_level_et eLevel,
                            dm_in double dSpentUsd, dm_io void *pvUser)
{
  alert_counter_st *pstC = (alert_counter_st *)pvUser;
  (void)i64ProjID;
  pstC->dLastUsd = dSpentUsd;
  if (BF_BUDGET_WARN == eLevel)
  {
    pstC->iWarnCount++;
  }
  else if (BF_BUDGET_BLOCKED == eLevel)
  {
    pstC->iBlockCount++;
  }
}

static void test_tc_svc_022_dedup_and_budget(void)
{
  char acDir[512];
  char acDb[560];
  bf_svc_usage_hooks_st stHooks;
  alert_counter_st stAlert;
  bf_usage_budget_cfg_st stBdg;
  bf_usage_budget_cfg_st stGotBdg;
  bf_usage_turn_in_st stIn;
  bf_usage_summary_st stSum;
  bf_budget_level_et eLvl = BF_BUDGET_OK;
  double dSpent = 0.0;
  op_wait_st stW;
  int i = 0;

  make_temp_dir("cat22", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/cat.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  memset(&stAlert, 0, sizeof(stAlert));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfBudgetAlert = on_budget_alert;
  stHooks.pvUser = &stAlert;
  ASSERT_EQ_INT(bf_svc_usage_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  memset(&stBdg, 0, sizeof(stBdg));
  stBdg.pcScopeType = "project";
  stBdg.i64ScopeID = 200;
  stBdg.pcPeriod = "monthly";
  stBdg.dWarnUsd = 1.0;
  stBdg.dBlockUsd = 2.0;
  stBdg.bEnabled = DM_TRUE;
  ASSERT_EQ_INT(usage_budget_set(&stBdg, on_op_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stW.iRc, DM_OK);

  /* ① 同一 turn_uid 重复提交 3 次（$0.60），仅入库 1 行且仅计费 1 次 */
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 3;
  for (i = 0; i < 3; i++)
  {
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64TurnID = 1;
    stIn.i64ProjID = 200;
    stIn.i64ConvID = 1;
    stIn.i64BotID = 1;
    stIn.pcDeviceID = "dev_a";
    stIn.pcVendor = "claude";
    stIn.pcModel = "claude-sonnet-4-5";
    stIn.i64RawInputTokens = 1000;
    stIn.i64RawOutputTokens = 500;
    stIn.dUpstreamCostUsd = 0.60;
    ASSERT_EQ_INT(usage_record_turn_async(&stIn, on_op_done, &stW), DM_OK);
  }
  wait_until_done(&stW.iPending);

  query_summary_sync(200, "claude", &stSum);
  ASSERT_EQ_INT(stSum.i64RowCount, 1);
  ASSERT_EQ_INT(usage_budget_get("project", 200, "monthly", &stGotBdg, &dSpent), DM_OK);
  ASSERT_TRUE(fabs(dSpent - 0.60) < 1e-6);

  /* P1-5: 关闭重启 DB + M6 后重报完全相同的 turn_uid -> 预算绝不翻倍！ */
  bf_svc_usage_fini();
  dm_db_close();

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_usage_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(usage_record_turn_async(&stIn, on_op_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);

  ASSERT_EQ_INT(usage_budget_get("project", 200, "monthly", &stGotBdg, &dSpent), DM_OK);
  ASSERT_TRUE(fabs(dSpent - 0.60) < 1e-6);
  ASSERT_EQ_INT(budget_check_gate(200, &eLvl), DM_OK);
  ASSERT_EQ_INT(eLvl, BF_BUDGET_OK);
  ASSERT_EQ_INT(stAlert.iWarnCount, 0);

  /* ② 再消费 $0.60 -> 累计 $1.20（触发 WARN 告警 1 次且不阻断） */
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  stIn.i64TurnID = 2;
  stIn.dUpstreamCostUsd = 0.60;
  ASSERT_EQ_INT(usage_record_turn_async(&stIn, on_op_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);

  ASSERT_EQ_INT(budget_check_gate(200, &eLvl), DM_OK);
  ASSERT_EQ_INT(eLvl, BF_BUDGET_WARN);
  ASSERT_EQ_INT(stAlert.iWarnCount, 1);

  /* 再消费 $0.10 -> 累计 $1.30（命中 3600s 冷却不轰炸） */
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  stIn.i64TurnID = 3;
  stIn.dUpstreamCostUsd = 0.10;
  ASSERT_EQ_INT(usage_record_turn_async(&stIn, on_op_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stAlert.iWarnCount, 1);

  /* ③ 再消费 $0.75 -> 累计 $2.05（触发硬熔断 -203001 BF_ACCT_E_BUDGET_BLOCKED） */
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  stIn.i64TurnID = 4;
  stIn.dUpstreamCostUsd = 0.75;
  ASSERT_EQ_INT(usage_record_turn_async(&stIn, on_op_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);

  ASSERT_EQ_INT(budget_check_gate(200, &eLvl), BF_ACCT_E_BUDGET_BLOCKED);
  ASSERT_EQ_INT(eLvl, BF_BUDGET_BLOCKED);
  ASSERT_EQ_INT(stAlert.iBlockCount, 1);

  bf_svc_usage_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] TC-SVC-022 dedup_and_budget_block + P1-5 restart dedup\n");
}

/* ---------- TC-SVC-023 + P1-5: 目录查询、acct_provider UPDATE、资产级联删除 ---------- */

typedef struct asset_list_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
  bf_acct_asset_item_st stFirst;
} asset_list_wait_st;

static void on_asset_list_done(dm_in int iRc, dm_in const bf_acct_asset_item_st *pastItems,
                               dm_in uint32 u32Count, dm_io void *pvUser)
{
  asset_list_wait_st *pstW = (asset_list_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->u32Count = u32Count;
  if ((u32Count > 0u) && (NULL != pastItems))
  {
    pstW->stFirst = pastItems[0];
  }
  pstW->iPending--;
}

typedef struct sync_del_rec
{
  int iDeletes;
  char acLastUid[64];
} sync_del_rec_st;

static int on_sync_notify(dm_in const char *pcEntityType, dm_in const char *pcUid,
                          dm_in const char *pcJsonOpt, dm_io void *pvUser)
{
  sync_del_rec_st *pstRec = (sync_del_rec_st *)pvUser;
  if ((0 == strcmp(pcEntityType, "acct_asset")) && (NULL != pcJsonOpt) &&
      (NULL != strstr(pcJsonOpt, "\"deleted\":true")))
  {
    pstRec->iDeletes++;
    (void)snprintf(pstRec->acLastUid, sizeof(pstRec->acLastUid), "%s", pcUid);
  }
  return DM_OK;
}

typedef struct prov_inspect
{
  int iPending;
  int iRc;
  int64 i64Count;
  char acName[128];
  int iActive;
} prov_inspect_st;

static int test__prov_inspect_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  prov_inspect_st *pstP = (prov_inspect_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;

  if (DM_OK == dm_db_prep(pstDb, "SELECT COUNT(*) FROM acct_provider;", &pstStmt))
  {
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      pstP->i64Count = dm_db_col_int64(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT name, is_active FROM acct_provider WHERE id=1;", &pstStmt))
  {
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      const char *pcN = dm_db_col_text(pstStmt, 0);
      if (NULL != pcN)
      {
        (void)snprintf(pstP->acName, sizeof(pstP->acName), "%s", pcN);
      }
      pstP->iActive = dm_db_col_int(pstStmt, 1);
    }
    dm_db_finalize(pstStmt);
  }
  return DM_OK;
}

static void test__prov_inspect_done(dm_in int iRc, dm_io void *pvUser)
{
  prov_inspect_st *pstP = (prov_inspect_st *)pvUser;
  pstP->iRc = iRc;
  pstP->iPending--;
}

static void test_tc_svc_023_catalog_provider_and_asset(void)
{
  char acDir[512];
  char acDb[560];
  bf_svc_usage_hooks_st stHooks;
  sync_del_rec_st stDel;
  const bf_cat_vendor_st *pstV = NULL;
  const bf_cat_model_st *pstM = NULL;
  bool_t bSkipPerms = DM_FALSE;
  bf_usage_tokens_st stTok;
  bf_acct_asset_in_st stAssetIn;
  op_wait_st stW;
  asset_list_wait_st stListW;
  prov_inspect_st stProv;
  uint8 au8Buf[512];
  const char *pcProvIns =
      "{\"vendor\":\"claude\",\"name\":\"p1\",\"secret_ref\":\"vault_1\",\"is_active\":false}";
  const char *pcProvUpd = "{\"id\":1,\"vendor\":\"claude\",\"name\":\"p1-updated\",\"secret_ref\":"
                          "\"vault_1\",\"is_active\":true}";
  const char *pcProvMiss = "{\"id\":999,\"vendor\":\"claude\",\"name\":\"none\"}";
  int64 i64AssetID = 0;

  make_temp_dir("cat23", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/cat.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  memset(&stDel, 0, sizeof(stDel));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfSyncNotify = on_sync_notify;
  stHooks.pvUser = &stDel;
  ASSERT_EQ_INT(bf_svc_usage_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* ① 未知厂商返 -215001 */
  ASSERT_EQ_INT(catalog_vendor_find("unknown_vendor", &pstV), BF_CAT_E_VENDOR_UNKNOWN);
  ASSERT_EQ_INT(catalog_vendor_find("codex", &pstV), DM_OK);
  ASSERT_TRUE((NULL != pstV) && (DM_TRUE == pstV->bUsageIsCumulative) &&
              (DM_TRUE == pstV->bInputIncludesCache));
  ASSERT_EQ_INT(catalog_perm_mode_check("codex", "fullAuto", &bSkipPerms), DM_OK);
  ASSERT_TRUE(DM_TRUE == bSkipPerms);
  ASSERT_EQ_INT(catalog_perm_mode_check("codex", "bogusMode", &bSkipPerms), DM_INVALID);

  pstM = catalog_model_find("claude", "claude-sonnet-4-5-20250929");
  ASSERT_TRUE((NULL != pstM) && (0 == strcmp(pstM->pcModelID, "claude-sonnet-4-5")));
  memset(&stTok, 0, sizeof(stTok));
  stTok.i64InputTokens = 1000000;
  stTok.i64OutputTokens = 1000000;
  ASSERT_TRUE(fabs(catalog_pricing("claude", "claude-sonnet-4-5", &stTok) - 18.0) < 1e-6);

  /* ② P1-5: acct_provider_upsert_frame 缺 0x04 返 -202004；INSERT 后支持 id>0 UPDATE */
  memcpy(au8Buf, pcProvIns, strlen(pcProvIns));
  ASSERT_EQ_INT(acct_provider_upsert_frame(0u, au8Buf, strlen(pcProvIns), NULL, NULL), (-202004));
  ASSERT_EQ_INT(au8Buf[0], 0);

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  memcpy(au8Buf, pcProvIns, strlen(pcProvIns));
  ASSERT_EQ_INT(
      acct_provider_upsert_frame(DM_FRAME_F_SENSITIVE, au8Buf, strlen(pcProvIns), on_op_done, &stW),
      DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stW.iRc, DM_OK);

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  memcpy(au8Buf, pcProvUpd, strlen(pcProvUpd));
  ASSERT_EQ_INT(
      acct_provider_upsert_frame(DM_FRAME_F_SENSITIVE, au8Buf, strlen(pcProvUpd), on_op_done, &stW),
      DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stW.iRc, DM_OK);

  memset(&stProv, 0, sizeof(stProv));
  stProv.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(test__prov_inspect_job, test__prov_inspect_done, &stProv), DM_OK);
  wait_until_done(&stProv.iPending);
  ASSERT_EQ_INT(stProv.i64Count, 1);
  ASSERT_TRUE(0 == strcmp(stProv.acName, "p1-updated"));
  ASSERT_EQ_INT(stProv.iActive, 1);

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  memcpy(au8Buf, pcProvMiss, strlen(pcProvMiss));
  ASSERT_EQ_INT(acct_provider_upsert_frame(DM_FRAME_F_SENSITIVE, au8Buf, strlen(pcProvMiss),
                                           on_op_done, &stW),
                DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stW.iRc, BF_ACCT_E_PROVIDER_NOT_FOUND);

  /* ③ 资产绑定、列表、级联删除与标准 M3 实体名 "acct_asset" 通知 */
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  memset(&stAssetIn, 0, sizeof(stAssetIn));
  stAssetIn.pcKind = "mcp";
  stAssetIn.pcName = "github-mcp";
  stAssetIn.pcSource = "custom";
  stAssetIn.pcSpecJson = "{\"cmd\":\"npx\"}";
  ASSERT_EQ_INT(acct_asset_upsert(&stAssetIn, on_asset_id_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  i64AssetID = stW.i64ID;
  ASSERT_TRUE(i64AssetID > 0);

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(acct_asset_assign(1, 2, i64AssetID, DM_TRUE, on_op_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);

  memset(&stListW, 0, sizeof(stListW));
  stListW.iPending = 1;
  ASSERT_EQ_INT(acct_asset_list(1, 2, on_asset_list_done, &stListW), DM_OK);
  wait_until_done(&stListW.iPending);
  ASSERT_EQ_INT(stListW.u32Count, 1);
  ASSERT_TRUE(DM_TRUE == stListW.stFirst.bAssigned);
  ASSERT_EQ_INT(stListW.stFirst.u32AssignCount, 1);

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(acct_asset_delete(i64AssetID, on_op_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stW.iRc, DM_OK);
  ASSERT_EQ_INT(stDel.iDeletes, 1);

  bf_svc_usage_fini();
  dm_db_close();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stListW, 0, sizeof(stListW));
  stListW.iPending = 1;
  ASSERT_EQ_INT(acct_asset_list(1, 2, on_asset_list_done, &stListW), DM_OK);
  wait_until_done(&stListW.iPending);
  ASSERT_EQ_INT(stListW.u32Count, 0);

  bf_svc_usage_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] TC-SVC-023 catalog + P1-5 provider UPDATE & asset delete\n");
}

/* ---------- TC-SVC-034 + P0-4: 负数/NaN 清洗与经 M1 脱敏探针冒烟 ---------- */

static void test_tc_svc_034_sanitize_and_probe(void)
{
  char acDir[512];
  char acDb[560];
  bf_usage_turn_in_st stIn;
  bf_usage_summary_st stSum;
  op_wait_st stW;

  make_temp_dir("cat34", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/cat.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 2;
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64TurnID = 1;
  stIn.i64ProjID = 300;
  stIn.pcVendor = "claude";
  stIn.pcModel = "claude-sonnet-4-5";
  stIn.i64RawInputTokens = -500;
  stIn.i64RawOutputTokens = -100;
  stIn.i64RawCacheReadTokens = -50;
  stIn.dUpstreamCostUsd = (double)NAN;
  ASSERT_EQ_INT(usage_record_turn_async(&stIn, on_op_done, &stW), DM_OK);

  stIn.i64TurnID = 2;
  stIn.dUpstreamCostUsd = (double)INFINITY;
  ASSERT_EQ_INT(usage_record_turn_async(&stIn, on_op_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);

  query_summary_sync(300, "claude", &stSum);
  ASSERT_EQ_INT(stSum.i64RowCount, 2);
  ASSERT_EQ_INT(stSum.i64InputTokens, 0);
  ASSERT_EQ_INT(stSum.i64OutputTokens, 0);
  ASSERT_TRUE(isfinite(stSum.dCostUsd) && (fabs(stSum.dCostUsd) < 1e-9));

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(catalog_probe_local_clis(on_op_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stW.iRc, DM_OK);

  bf_svc_usage_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] TC-SVC-034 sanitize_nan_neg + P0-4 M1 proc_run_isolated probe\n");
}

typedef struct prov_list_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
  bf_acct_provider_item_st astItems[16];
} prov_list_wait_st;

static void on_prov_list_done(dm_in int iRc, dm_in const bf_acct_provider_item_st *pastItems,
                              dm_in uint32 u32Count, dm_io void *pvUser)
{
  prov_list_wait_st *pstW = (prov_list_wait_st *)pvUser;
  uint32 u32N = (u32Count > 16u) ? 16u : u32Count;
  pstW->iRc = iRc;
  pstW->u32Count = u32Count;
  if ((NULL != pastItems) && (u32N > 0u))
  {
    memcpy(pstW->astItems, pastItems, u32N * sizeof(bf_acct_provider_item_st));
  }
  pstW->iPending--;
}

static void test_tc_svc_035_provider_list_and_activate(void)
{
  char acDir[512];
  char acDb[560];
  char acBin[512];
  uint8 au8Buf[512];
  op_wait_st stW;
  prov_list_wait_st stPL;
  const char *pcP1 = "{\"vendor\":\"claude\",\"name\":\"Claude Main\",\"auth_kind\":\"api_key\","
                     "\"secret_ref\":\"sec_1\",\"is_active\":true}";
  const char *pcP2 = "{\"vendor\":\"claude\",\"name\":\"Claude Backup\",\"auth_kind\":\"oauth\","
                     "\"secret_ref\":\"sec_2\",\"is_active\":false}";
  const char *pcP3 =
      "{\"vendor\":\"agy\",\"name\":\"AGY Default\",\"auth_kind\":\"oauth\",\"is_active\":true}";

  make_temp_dir("cat35", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/cat.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 3;
  memcpy(au8Buf, pcP1, strlen(pcP1));
  ASSERT_EQ_INT(
      acct_provider_upsert_frame(DM_FRAME_F_SENSITIVE, au8Buf, strlen(pcP1), on_op_done, &stW),
      DM_OK);
  memcpy(au8Buf, pcP2, strlen(pcP2));
  ASSERT_EQ_INT(
      acct_provider_upsert_frame(DM_FRAME_F_SENSITIVE, au8Buf, strlen(pcP2), on_op_done, &stW),
      DM_OK);
  memcpy(au8Buf, pcP3, strlen(pcP3));
  ASSERT_EQ_INT(
      acct_provider_upsert_frame(DM_FRAME_F_SENSITIVE, au8Buf, strlen(pcP3), on_op_done, &stW),
      DM_OK);
  wait_until_done(&stW.iPending);

  memset(&stPL, 0, sizeof(stPL));
  stPL.iPending = 1;
  ASSERT_EQ_INT(acct_provider_list(NULL, on_prov_list_done, &stPL), DM_OK);
  wait_until_done(&stPL.iPending);
  ASSERT_EQ_INT(stPL.iRc, DM_OK);
  ASSERT_EQ_INT(stPL.u32Count, 3);

  memset(&stPL, 0, sizeof(stPL));
  stPL.iPending = 1;
  ASSERT_EQ_INT(acct_provider_list("claude", on_prov_list_done, &stPL), DM_OK);
  wait_until_done(&stPL.iPending);
  ASSERT_EQ_INT(stPL.iRc, DM_OK);
  ASSERT_EQ_INT(stPL.u32Count, 2);
  ASSERT_TRUE(DM_TRUE == stPL.astItems[0].bIsActive);
  ASSERT_TRUE(DM_FALSE == stPL.astItems[1].bIsActive);

  /* 激活第二个 claude provider -> 自动将同 vendor 旧行置 is_active=0 */
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(acct_provider_activate(stPL.astItems[1].i64ProviderID, on_op_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stW.iRc, DM_OK);

  memset(&stPL, 0, sizeof(stPL));
  stPL.iPending = 1;
  ASSERT_EQ_INT(acct_provider_list("claude", on_prov_list_done, &stPL), DM_OK);
  wait_until_done(&stPL.iPending);
  ASSERT_EQ_INT(stPL.u32Count, 2);
  ASSERT_TRUE(DM_TRUE == stPL.astItems[0].bIsActive);
  ASSERT_TRUE(0 == strcmp(stPL.astItems[0].acName, "Claude Backup"));
  ASSERT_TRUE(DM_FALSE == stPL.astItems[1].bIsActive);

  /* 不存在的 provider ID 必须返 BF_ACCT_E_PROVIDER_NOT_FOUND */
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(acct_provider_activate(99999, on_op_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stW.iRc, BF_ACCT_E_PROVIDER_NOT_FOUND);

  /* 校验 catalog_find_bin_in_path 能找到常见系统二进制 */
#ifdef _WIN32
  ASSERT_TRUE(DM_TRUE == catalog_find_bin_in_path("cmd", acBin, sizeof(acBin)));
  ASSERT_TRUE(DM_TRUE == catalog_find_bin_in_path("cmd.exe", acBin, sizeof(acBin)));
#else
  ASSERT_TRUE(DM_TRUE == catalog_find_bin_in_path("sh", acBin, sizeof(acBin)));
#endif

  /* 跨平台扩展名(.exe/.cmd)与带引号分号分隔 PATH 项解析验证（Mac/Win11 均执行） */
  {
    char acBinDir1[560];
    char acBinDir2[560];
    char acFakeExe[640];
    char acFakeCmd[640];
    char acDirectNoExt[640];
    char *pcOrigPath = NULL;
    char *pcTestPath = NULL;
    size_t uOrigCap = 32768u;
    size_t uOrigLen = uOrigCap;
    size_t uTestCap = 0u;
    bool_t bHadOrig = DM_FALSE;

    (void)snprintf(acBinDir1, sizeof(acBinDir1), "%s/bin_one", acDir);
    (void)snprintf(acBinDir2, sizeof(acBinDir2), "%s/bin two", acDir);
    ASSERT_EQ_INT(dm_fs_mkdir_p(acBinDir1, 0755), DM_OK);
    ASSERT_EQ_INT(dm_fs_mkdir_p(acBinDir2, 0755), DM_OK);
    (void)snprintf(acFakeExe, sizeof(acFakeExe), "%s/bf_fake_cli.exe", acBinDir1);
    (void)snprintf(acFakeCmd, sizeof(acFakeCmd), "%s/bf_fake_shim.cmd", acBinDir2);
    ASSERT_EQ_INT(dm_fs_write_atomic(acFakeExe, "x", 1u, 0755), DM_OK);
    ASSERT_EQ_INT(dm_fs_write_atomic(acFakeCmd, "@echo off\r\n", 11u, 0755), DM_OK);

    pcOrigPath = (char *)dm_calloc_tag(1u, uOrigCap, DM_MEM_TAG_SCENARIO);
    ASSERT_TRUE(NULL != pcOrigPath);
    if (0 == dm_os_getenv("PATH", pcOrigPath, &uOrigLen))
    {
      bHadOrig = DM_TRUE;
    }

    uTestCap = strlen(acBinDir2) + strlen(acBinDir1) +
               ((DM_TRUE == bHadOrig) ? strlen(pcOrigPath) : 0u) + 16u;
    pcTestPath = (char *)dm_malloc_tag(uTestCap, DM_MEM_TAG_SCENARIO);
    ASSERT_TRUE(NULL != pcTestPath);
    if ((DM_TRUE == bHadOrig) && ('\0' != pcOrigPath[0]))
    {
      (void)snprintf(pcTestPath, uTestCap, "\"%s\";%s;%s", acBinDir2, acBinDir1, pcOrigPath);
    }
    else
    {
      (void)snprintf(pcTestPath, uTestCap, "\"%s\";%s", acBinDir2, acBinDir1);
    }
    ASSERT_EQ_INT(dm_os_setenv("PATH", pcTestPath), 0);

    ASSERT_TRUE(DM_TRUE == catalog_find_bin_in_path("bf_fake_cli", acBin, sizeof(acBin)));
    ASSERT_TRUE(NULL != strstr(acBin, "bf_fake_cli.exe"));
    ASSERT_TRUE(DM_TRUE == catalog_find_bin_in_path("bf_fake_shim", acBin, sizeof(acBin)));
    ASSERT_TRUE(NULL != strstr(acBin, "bf_fake_shim.cmd"));

    (void)snprintf(acDirectNoExt, sizeof(acDirectNoExt), "%s/bf_fake_cli", acBinDir1);
    ASSERT_TRUE(DM_TRUE == catalog_find_bin_in_path(acDirectNoExt, acBin, sizeof(acBin)));
    ASSERT_TRUE(NULL != strstr(acBin, "bf_fake_cli.exe"));

    if (DM_TRUE == bHadOrig)
    {
      (void)dm_os_setenv("PATH", pcOrigPath);
    }
    else
    {
      (void)dm_os_unsetenv("PATH");
    }
    dm_free_tag(pcTestPath);
    dm_free_tag(pcOrigPath);
  }

  bf_svc_usage_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] TC-SVC-035 acct_provider_list & activate + catalog_find_bin_in_path\n");
}

typedef struct turns_wait
{
  int iPending;
  int iRc;
  bf_usage_summary_st stSum;
  uint32 u32Count;
  bf_usage_turn_row_st astRows[16];
} turns_wait_st;

static void on_turns_done(dm_in int iRc, dm_in const bf_usage_query_res_st *pstRes,
                          dm_io void *pvUser)
{
  turns_wait_st *pstW = (turns_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstRes)
  {
    pstW->stSum = pstRes->stSum;
    pstW->u32Count = (pstRes->u32Count > 16u) ? 16u : pstRes->u32Count;
    if ((NULL != pstRes->pastRows) && (pstW->u32Count > 0u))
    {
      memcpy(pstW->astRows, pstRes->pastRows, pstW->u32Count * sizeof(bf_usage_turn_row_st));
    }
  }
  pstW->iPending--;
}

static void test_p3_wave1_quota_turns_and_cli_override(void)
{
  char acDir[256];
  char acDb[320];
  bf_quota_info_st stQ;
  bf_usage_turn_in_st stIn;
  bf_usage_budget_cfg_st stBdg;
  bf_usage_budget_cfg_st stBdgOut;
  double dSpent = 0.0;
  op_wait_st stOp;
  turns_wait_st stTw;
  char acOverride[512];
  bf_acct_asset_in_st stSkIn;
  bf_acct_asset_item_st astSkills[8];
  uint32 u32SkCnt = 0u;
  const char *pcAgyJson = "{\"plan\":\"Pro\",\"groups\":[{\"id\":\"claude\",\"label\":\"Claude\","
                          "\"buckets\":[{\"window\":\"5h\",\"remaining_fraction\":0.75,"
                          "\"reset_time\":\"2026-12-08T00:00:00Z\"}]}]}";
  const char *pcCodexAppJson =
      "{\"id\":2,\"result\":{\"rateLimits\":{\"planType\":\"prolite\","
      "\"primary\":{\"usedPercent\":20,\"windowDurationMins\":10080,\"resetsAt\":1796897314},"
      "\"secondary\":null}}}";
  const char *pcCodexTwoWinJson =
      "{\"id\":2,\"result\":{\"rateLimits\":{\"planType\":\"plus\","
      "\"primary\":{\"usedPercent\":25,\"windowDurationMins\":300,\"resetsAt\":1796600000},"
      "\"secondary\":{\"usedPercent\":40,\"windowDurationMins\":30,\"resetsAt\":1797000000}}}}";
  const char *pcClaudeJson =
      "{\"five_hour\":{\"utilization\":25.0,\"resets_at\":\"2026-12-08T18:00:00Z\"},"
      "\"seven_day\":{\"utilization\":60.0,\"resets_at\":\"2026-12-14T00:00:00Z\"},"
      "\"seven_day_opus\":{\"utilization\":10.0,\"resets_at\":\"2026-12-14T00:00:00Z\"}}";

  /* 1. Quota parsers: agy JSON, BF-400 codex app-server dynamic window, BF-401 claude OAuth JSON */
  memset(&stQ, 0, sizeof(stQ));
  ASSERT_EQ_INT(usage_quota_parse_agy_json(pcAgyJson, strlen(pcAgyJson), &stQ), DM_OK);
  ASSERT_TRUE(DM_TRUE == stQ.bValid);
  ASSERT_TRUE(stQ.dRemainingRatio > 0.74 && stQ.dRemainingRatio < 0.76);
  ASSERT_EQ_INT(stQ.u32BucketCount, 1);
  ASSERT_TRUE(0 == strcmp(stQ.acPlan, "Pro"));
  ASSERT_TRUE(0 == strcmp(stQ.acDataSource, "exact"));

  memset(&stQ, 0, sizeof(stQ));
  ASSERT_EQ_INT(
      usage_quota_parse_codex_app_server_json(pcCodexAppJson, strlen(pcCodexAppJson), &stQ), DM_OK);
  ASSERT_TRUE(DM_TRUE == stQ.bValid);
  ASSERT_EQ_INT(stQ.u32BucketCount, 1);
  ASSERT_TRUE(0 == strcmp(stQ.acPlan, "prolite"));
  ASSERT_TRUE(0 == strcmp(stQ.astBuckets[0].acWindow, "7d"));
  ASSERT_TRUE(stQ.astBuckets[0].dRemainingRatio > 0.79 && stQ.astBuckets[0].dRemainingRatio < 0.81);
  ASSERT_EQ_INT(stQ.astBuckets[0].i64ResetMs, 1796897314000LL);

  memset(&stQ, 0, sizeof(stQ));
  ASSERT_EQ_INT(
      usage_quota_parse_codex_app_server_json(pcCodexTwoWinJson, strlen(pcCodexTwoWinJson), &stQ),
      DM_OK);
  ASSERT_EQ_INT(stQ.u32BucketCount, 2);
  ASSERT_TRUE(0 == strcmp(stQ.astBuckets[0].acWindow, "5h"));
  ASSERT_TRUE(0 == strcmp(stQ.astBuckets[1].acWindow, "30m"));
  ASSERT_TRUE(stQ.dRemainingRatio > 0.59 && stQ.dRemainingRatio < 0.61);

  memset(&stQ, 0, sizeof(stQ));
  ASSERT_EQ_INT(usage_quota_parse_claude_json(pcClaudeJson, strlen(pcClaudeJson), "max", &stQ),
                DM_OK);
  ASSERT_TRUE(DM_TRUE == stQ.bValid);
  ASSERT_TRUE(0 == strcmp(stQ.acVendor, "claude"));
  ASSERT_TRUE(0 == strcmp(stQ.acPlan, "max"));
  ASSERT_EQ_INT(stQ.u32BucketCount, 3);
  ASSERT_TRUE(0 == strcmp(stQ.astBuckets[0].acWindow, "5h"));
  ASSERT_TRUE(0 == strcmp(stQ.astBuckets[1].acWindow, "7d"));
  ASSERT_TRUE(stQ.astBuckets[0].dRemainingRatio > 0.74 && stQ.astBuckets[0].dRemainingRatio < 0.76);
  ASSERT_TRUE(stQ.dRemainingRatio > 0.39 && stQ.dRemainingRatio < 0.41);
  ASSERT_TRUE(stQ.astBuckets[0].i64ResetMs > 0);

  /* 2. Turns query, daily_global budget & warn_tokens, CLI override persistence, skills cache */
  make_temp_dir("p3w1", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64ProjID = 7;
  stIn.i64BotID = 11;
  stIn.i64ConvID = 22;
  stIn.i64TurnID = 33;
  stIn.pcVendor = "claude";
  stIn.pcModel = "claude-sonnet-4-6";
  stIn.i64RawInputTokens = 1000;
  stIn.i64RawOutputTokens = 500;
  stIn.pcDataSource = "acp";
  stIn.i64StartMs = 1765000100000LL;
  stIn.i64EndMs = 1765000101000LL;
  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ_INT(usage_record_turn_async(&stIn, on_op_done, &stOp), DM_OK);
  wait_until_done(&stOp.iPending);
  ASSERT_EQ_INT(stOp.iRc, DM_OK);

  memset(&stTw, 0, sizeof(stTw));
  stTw.iPending = 1;
  ASSERT_EQ_INT(usage_query_turns(7, "claude", 0, 0, 50u, on_turns_done, &stTw), DM_OK);
  wait_until_done(&stTw.iPending);
  ASSERT_EQ_INT(stTw.iRc, DM_OK);
  ASSERT_EQ_INT(stTw.u32Count, 1);
  ASSERT_EQ_INT(stTw.stSum.i64RowCount, 1);
  ASSERT_EQ_INT(stTw.astRows[0].i64InputTokens, 1000);
  ASSERT_EQ_INT(stTw.astRows[0].i64OutputTokens, 500);

  memset(&stBdg, 0, sizeof(stBdg));
  stBdg.pcScopeType = "daily_global";
  stBdg.i64ScopeID = 0;
  stBdg.pcPeriod = "daily";
  stBdg.dWarnUsd = 5.0;
  stBdg.dBlockUsd = 10.0;
  stBdg.i64WarnTokens = 250000;
  stBdg.bEnabled = DM_TRUE;
  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ_INT(usage_budget_set(&stBdg, on_op_done, &stOp), DM_OK);
  wait_until_done(&stOp.iPending);
  ASSERT_EQ_INT(stOp.iRc, DM_OK);
  memset(&stBdgOut, 0, sizeof(stBdgOut));
  ASSERT_EQ_INT(usage_budget_get("daily_global", 0, "daily", &stBdgOut, &dSpent), DM_OK);
  ASSERT_EQ_INT(stBdgOut.i64WarnTokens, 250000);

  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ_INT(catalog_cli_override_set("codex", "/opt/custom/codex", on_op_done, &stOp), DM_OK);
  wait_until_done(&stOp.iPending);
  ASSERT_EQ_INT(stOp.iRc, DM_OK);
  ASSERT_TRUE(DM_TRUE == catalog_cli_override_get("codex", acOverride, sizeof(acOverride)));
  ASSERT_TRUE(0 == strcmp(acOverride, "/opt/custom/codex"));

  memset(&stSkIn, 0, sizeof(stSkIn));
  stSkIn.pcKind = "skill";
  stSkIn.pcName = "code-review";
  stSkIn.pcSource = "user";
  stSkIn.pcSpecJson = "{\"description\":\"Review PR\",\"arg_hint\":\"<branch>\"}";
  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ_INT(acct_asset_upsert(&stSkIn, on_asset_id_done, &stOp), DM_OK);
  wait_until_done(&stOp.iPending);
  ASSERT_EQ_INT(stOp.iRc, DM_OK);

  u32SkCnt = catalog_skills_cache_list(astSkills, (uint32)ARRAY_SIZE(astSkills));
  ASSERT_TRUE(u32SkCnt >= 1u);
  ASSERT_TRUE(0 == strcmp(astSkills[0].acName, "code-review"));

  /* Restart persistence verification for CLI override & skills cache */
  bf_svc_usage_fini();
  dm_db_close();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);
  ASSERT_TRUE(DM_TRUE == catalog_cli_override_get("codex", acOverride, sizeof(acOverride)));
  ASSERT_TRUE(0 == strcmp(acOverride, "/opt/custom/codex"));
  u32SkCnt = catalog_skills_cache_list(astSkills, (uint32)ARRAY_SIZE(astSkills));
  ASSERT_TRUE(u32SkCnt >= 1u);

  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ_INT(catalog_cli_override_set("codex", "", on_op_done, &stOp), DM_OK);
  wait_until_done(&stOp.iPending);
  ASSERT_EQ_INT(stOp.iRc, DM_OK);
  ASSERT_TRUE(DM_FALSE == catalog_cli_override_get("codex", acOverride, sizeof(acOverride)));

  bf_svc_usage_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] P3-W1 quota parsers + usage turns + daily_global budget + CLI override + skills "
         "cache\n");
}

#ifndef _WIN32
typedef struct quota_wait
{
  int iPending;
  int iRc;
  bf_quota_info_st stQuota;
} quota_wait_st;

static void on_quota_done(dm_in int iRc, dm_in const bf_quota_info_st *pstQuota, dm_io void *pvUser)
{
  quota_wait_st *pstW = (quota_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstQuota)
  {
    pstW->stQuota = *pstQuota;
  }
  pstW->iPending--;
}
#endif

static void test_p3_wave3_gemini_probe_and_quota_swr(void)
{
  char acDir[512];
  char acDb[560];
  char acBinDir[560];
  char acCodexHome[560];
  char acSessDir[600];
  char acSessFile[640];
  char *pcOrigPath = NULL;
  char *pcOrigHome = NULL;
  char *pcOrigCodexHome = NULL;
  size_t uLen = 0u;
  bool_t bHadPath = DM_FALSE;
  bool_t bHadHome = DM_FALSE;
  bool_t bHadCodexHome = DM_FALSE;
#ifndef _WIN32
  char acGeminiApiBin[640];
  char acGeminiRealBin[640];
  char acCodexBin[640];
  bf_cat_probe_item_st astProbes[BF_VENDOR_COUNT];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  op_wait_st stOp;
  quota_wait_st stQw;
#endif
  bf_quota_info_st stQ;
  const char *pcAgyEpochJson =
      "{\"plan\":\"Ultra\",\"groups\":[{\"name\":\"Gemini\",\"buckets\":["
      "{\"window\":\"5h\",\"remaining_fraction\":0.80,\"reset_epoch\":1796600000},"
      "{\"window\":\"7d\",\"remaining_ratio\":0.60,\"reset_at\":\"2026-12-10T14:12:00Z\"}]}]}";
  const char *pcCodexJsonl = "{\"type\":\"token_count\",\"payload\":{\"rate_limits\":{"
                             "\"plan_type\":\"Plus\","
                             "\"primary\":{\"used_percent\":15.0,\"resets_at\":1796603600},"
                             "\"secondary\":{\"used_percent\":35.0,\"resets_at\":1797200000}}}}\n";

  /* 0. 校验 agy JSON 兼容 reset_epoch (秒) 与 reset_at (ISO8601) */
  memset(&stQ, 0, sizeof(stQ));
  ASSERT_EQ_INT(usage_quota_parse_agy_json(pcAgyEpochJson, strlen(pcAgyEpochJson), &stQ), DM_OK);
  ASSERT_EQ_INT(stQ.u32BucketCount, 2);
  ASSERT_EQ_INT(stQ.astBuckets[0].i64ResetMs, 1796600000000LL);
  ASSERT_TRUE(stQ.astBuckets[1].i64ResetMs > 1796000000000LL);

  /* 0b. BF-514: 校验真实 `agy usage --json` 结构（weekly->7d, 0.5647, 0.9915, 0.5, 精确整数 0） */
  {
    const char *pcAgyLiveJson =
        "{\"status\":\"SUCCESS\",\"command\":{\"name\":\"usage\",\"data\":{\"groups\":["
        "{\"name\":\"Gemini Models\",\"buckets\":["
        "{\"id\":\"gemini-weekly\",\"window\":\"weekly\",\"remaining_fraction\":0.5647,"
        "\"reset_time\":\"2026-12-20T00:50:58Z\"},"
        "{\"id\":\"gemini-5h\",\"window\":\"5h\",\"remaining_fraction\":0.9915,"
        "\"reset_time\":\"2026-12-15T18:14:36Z\"}]},"
        "{\"name\":\"Claude and GPT models\",\"buckets\":["
        "{\"id\":\"3p-weekly\",\"window\":\"weekly\",\"remaining_fraction\":0.5,"
        "\"reset_time\":\"2026-12-22T12:27:50Z\"},"
        "{\"id\":\"3p-5h\",\"window\":\"5h\",\"remaining_fraction\":0,"
        "\"reset_time\":\"2026-12-15T17:27:50Z\"}]}]}}}";
    memset(&stQ, 0, sizeof(stQ));
    ASSERT_EQ_INT(usage_quota_parse_agy_json(pcAgyLiveJson, strlen(pcAgyLiveJson), &stQ), DM_OK);
    ASSERT_EQ_INT(stQ.bValid, DM_TRUE);
    ASSERT_EQ_INT(stQ.u32BucketCount, 4);
    ASSERT_TRUE(0 == strcmp(stQ.astBuckets[0].acGroup, "Gemini Models"));
    ASSERT_TRUE(0 == strcmp(stQ.astBuckets[0].acWindow, "7d"));
    ASSERT_TRUE(stQ.astBuckets[0].dRemainingRatio > 0.564 &&
                stQ.astBuckets[0].dRemainingRatio < 0.566);
    ASSERT_EQ_INT(stQ.astBuckets[0].i64ResetMs, 1797727858000LL);
    ASSERT_TRUE(0 == strcmp(stQ.astBuckets[1].acWindow, "5h"));
    ASSERT_TRUE(stQ.astBuckets[1].dRemainingRatio > 0.991 &&
                stQ.astBuckets[1].dRemainingRatio < 0.992);
    ASSERT_TRUE(0 == strcmp(stQ.astBuckets[2].acGroup, "Claude and GPT models"));
    ASSERT_TRUE(0 == strcmp(stQ.astBuckets[2].acWindow, "7d"));
    ASSERT_TRUE(stQ.astBuckets[2].dRemainingRatio > 0.499 &&
                stQ.astBuckets[2].dRemainingRatio < 0.501);
    ASSERT_TRUE(0 == strcmp(stQ.astBuckets[3].acWindow, "5h"));
    ASSERT_TRUE(stQ.astBuckets[3].dRemainingRatio >= 0.0 &&
                stQ.astBuckets[3].dRemainingRatio < 0.001);
    ASSERT_TRUE(stQ.dRemainingRatio >= 0.0 && stQ.dRemainingRatio < 0.001);
  }

  make_temp_dir("p3w3", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);
  (void)snprintf(acBinDir, sizeof(acBinDir), "%s/bin", acDir);
  (void)snprintf(acCodexHome, sizeof(acCodexHome), "%s/codex_home", acDir);
  (void)snprintf(acSessDir, sizeof(acSessDir), "%s/sessions", acCodexHome);
  (void)snprintf(acSessFile, sizeof(acSessFile), "%s/s1.jsonl", acSessDir);
  ASSERT_EQ_INT(dm_fs_mkdir_p(acBinDir, 0755), DM_OK);
  ASSERT_EQ_INT(dm_fs_mkdir_p(acSessDir, 0755), DM_OK);
  ASSERT_EQ_INT(dm_fs_write_atomic(acSessFile, pcCodexJsonl, strlen(pcCodexJsonl), 0644), DM_OK);

  pcOrigPath = (char *)dm_calloc_tag(1u, 32768u, DM_MEM_TAG_SCENARIO);
  pcOrigHome = (char *)dm_calloc_tag(1u, 1024u, DM_MEM_TAG_SCENARIO);
  pcOrigCodexHome = (char *)dm_calloc_tag(1u, 1024u, DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE((NULL != pcOrigPath) && (NULL != pcOrigHome) && (NULL != pcOrigCodexHome));

  uLen = 32768u;
  if (0 == dm_os_getenv("PATH", pcOrigPath, &uLen))
    bHadPath = DM_TRUE;
  uLen = 1024u;
  if (0 == dm_os_getenv("HOME", pcOrigHome, &uLen))
    bHadHome = DM_TRUE;
  uLen = 1024u;
  if (0 == dm_os_getenv("CODEX_HOME", pcOrigCodexHome, &uLen))
    bHadCodexHome = DM_TRUE;

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

#ifndef _WIN32
  /* 1. 隔离 PATH：仅有 gemini-api，屏蔽宿主机 agy/codex（让其 --version 返回非 0） */
  {
    const char *pcFakeScript = "#!/bin/sh\necho 'gemini-api 1.2.3'\n";
    const char *pcFailScript = "#!/bin/sh\nexit 1\n";
    char acFailAgy[640];
    char acFailCodex[640];
    (void)snprintf(acGeminiApiBin, sizeof(acGeminiApiBin), "%s/gemini-api", acBinDir);
    (void)snprintf(acFailAgy, sizeof(acFailAgy), "%s/agy", acBinDir);
    (void)snprintf(acFailCodex, sizeof(acFailCodex), "%s/codex", acBinDir);
    ASSERT_EQ_INT(dm_fs_write_atomic(acGeminiApiBin, pcFakeScript, strlen(pcFakeScript), 0755),
                  DM_OK);
    ASSERT_EQ_INT(dm_fs_write_atomic(acFailAgy, pcFailScript, strlen(pcFailScript), 0755), DM_OK);
    ASSERT_EQ_INT(dm_fs_write_atomic(acFailCodex, pcFailScript, strlen(pcFailScript), 0755), DM_OK);
  }
  ASSERT_EQ_INT(dm_os_setenv("PATH", acBinDir), 0);
  ASSERT_EQ_INT(dm_os_setenv("HOME", acDir), 0);
  ASSERT_EQ_INT(dm_os_setenv("CODEX_HOME", acCodexHome), 0);

  /* 即使 cli_override 指向 gemini-api，也不得将 gemini 误报为 available */
  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ_INT(catalog_cli_override_set("gemini", acGeminiApiBin, on_op_done, &stOp), DM_OK);
  wait_until_done(&stOp.iPending);
  ASSERT_EQ_INT(stOp.iRc, DM_OK);

  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ_INT(catalog_probe_local_clis_ex(DM_TRUE, on_op_done, &stOp), DM_OK);
  wait_until_done(&stOp.iPending);
  ASSERT_EQ_INT(stOp.iRc, DM_OK);

  memset(astProbes, 0, sizeof(astProbes));
  u32Cnt = catalog_probe_results_get(astProbes, BF_VENDOR_COUNT);
  ASSERT_TRUE(u32Cnt <= BF_VENDOR_COUNT);
  if (u32Cnt > BF_VENDOR_COUNT)
  {
    u32Cnt = BF_VENDOR_COUNT;
  }
  for (u32I = 0u; (u32I < u32Cnt) && (u32I < BF_VENDOR_COUNT); u32I++)
  {
    if (0 == strncmp(astProbes[u32I].acVendorID, "gemini", sizeof(astProbes[u32I].acVendorID)))
    {
      ASSERT_EQ_INT(astProbes[u32I].bAvailable, DM_FALSE);
    }
  }

  /* 清理 override，再放真 gemini 与 codex 脚本并验证 */
  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ_INT(catalog_cli_override_set("gemini", "", on_op_done, &stOp), DM_OK);
  wait_until_done(&stOp.iPending);

  /* 2. 在仅隔离出未就绪 agy 时：usage_quota_get(force=true) 必须同步跳过，0 后台子进程 */
  {
    bool_t bAgyAvail = DM_FALSE;
    for (u32I = 0u; (u32I < u32Cnt) && (u32I < BF_VENDOR_COUNT); u32I++)
    {
      if (0 == strncmp(astProbes[u32I].acVendorID, "agy", sizeof(astProbes[u32I].acVendorID)))
      {
        bAgyAvail = astProbes[u32I].bAvailable;
      }
    }
    ASSERT_EQ_INT(bAgyAvail, DM_FALSE);
    memset(&stQw, 0, sizeof(stQw));
    stQw.iPending = 1;
    ASSERT_EQ_INT(usage_quota_get("agy", DM_TRUE, on_quota_done, &stQw), DM_OK);
    ASSERT_EQ_INT(stQw.iPending, 0);
    ASSERT_EQ_INT(stQw.stQuota.bValid, DM_FALSE);
    ASSERT_EQ_INT(stQw.stQuota.acDataSource[0], '\0');
    ASSERT_EQ_INT(stQw.stQuota.iLastErr, DM_NOT_FOUND);
  }

  /* 放入真 gemini 与原生 codex app-server 模拟脚本，重新探测 */
  {
    const char *pcGeminiReal = "#!/bin/sh\necho 'gemini 0.9.0'\n";
    const char *pcCodexReal =
        "#!/bin/sh\n"
        "if [ \"$1\" = \"app-server\" ]; then\n"
        "  while IFS= read -r line; do\n"
        "    case \"$line\" in\n"
        "      *initialize*)\n"
        "        printf '{\"id\":1,\"result\":{\"userAgent\":\"codex-mock\"}}\\n'\n"
        "        ;;\n"
        "      *account/rateLimits/read*)\n"
        "        printf '{\"id\":2,\"result\":{\"rateLimits\":{\"planType\":\"plus\","
        "\"primary\":{\"usedPercent\":25,\"windowDurationMins\":300,\"resetsAt\":1796603600},"
        "\"secondary\":{\"usedPercent\":40,\"windowDurationMins\":10080,"
        "\"resetsAt\":1797200000}}}}\\n'\n"
        "        exit 0\n"
        "        ;;\n"
        "    esac\n"
        "  done\n"
        "  exit 0\n"
        "fi\n"
        "echo 'codex 1.0.0'\n";
    (void)snprintf(acGeminiRealBin, sizeof(acGeminiRealBin), "%s/gemini", acBinDir);
    (void)snprintf(acCodexBin, sizeof(acCodexBin), "%s/codex", acBinDir);
    ASSERT_EQ_INT(dm_fs_write_atomic(acGeminiRealBin, pcGeminiReal, strlen(pcGeminiReal), 0755),
                  DM_OK);
    ASSERT_EQ_INT(dm_fs_write_atomic(acCodexBin, pcCodexReal, strlen(pcCodexReal), 0755), DM_OK);
  }
  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ_INT(catalog_probe_local_clis_ex(DM_TRUE, on_op_done, &stOp), DM_OK);
  wait_until_done(&stOp.iPending);
  ASSERT_EQ_INT(stOp.iRc, DM_OK);

  memset(astProbes, 0, sizeof(astProbes));
  u32Cnt = catalog_probe_results_get(astProbes, BF_VENDOR_COUNT);
  ASSERT_TRUE(u32Cnt <= BF_VENDOR_COUNT);
  if (u32Cnt > BF_VENDOR_COUNT)
  {
    u32Cnt = BF_VENDOR_COUNT;
  }
  {
    bool_t bFoundGemini = DM_FALSE;
    bool_t bFoundCodex = DM_FALSE;
    for (u32I = 0u; (u32I < u32Cnt) && (u32I < BF_VENDOR_COUNT); u32I++)
    {
      if (0 == strncmp(astProbes[u32I].acVendorID, "gemini", sizeof(astProbes[u32I].acVendorID)))
      {
        bFoundGemini = DM_TRUE;
        ASSERT_EQ_INT(astProbes[u32I].bAvailable, DM_TRUE);
        ASSERT_TRUE(
            0 == strncmp(astProbes[u32I].acBinName, "gemini", sizeof(astProbes[u32I].acBinName)));
      }
      if (0 == strncmp(astProbes[u32I].acVendorID, "codex", sizeof(astProbes[u32I].acVendorID)))
      {
        bFoundCodex = DM_TRUE;
        ASSERT_EQ_INT(astProbes[u32I].bAvailable, DM_TRUE);
      }
    }
    ASSERT_TRUE((DM_TRUE == bFoundGemini) && (DM_TRUE == bFoundCodex));
  }

  /* BF-866: 启动后台预热（仅对已就绪通道 codex 探测，跳过未就绪 agy）；
   * force=false 为 0ms 纯缓存只读，等后台预热落槽后再读必 0ms 命中且不触碰手动刷新冷却 */
  ASSERT_EQ_INT(usage_quota_prewarm_available(), 1);
  {
    bf_quota_info_st stPeek;
    uint32 u32W = 0u;
    memset(&stPeek, 0, sizeof(stPeek));
    for (u32W = 0u; u32W < 1000u; u32W++)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      if ((DM_OK == usage_quota_peek_cache("codex", &stPeek)) && (DM_TRUE == stPeek.bValid))
        break;
      dm_sleep(5u);
    }
    ASSERT_EQ_INT(stPeek.bValid, DM_TRUE);
  }
  memset(&stQw, 0, sizeof(stQw));
  stQw.iPending = 1;
  ASSERT_EQ_INT(usage_quota_get("codex", DM_FALSE, on_quota_done, &stQw), DM_OK);
  ASSERT_EQ_INT(stQw.iPending, 0);
  ASSERT_EQ_INT(stQw.iRc, DM_OK);
  ASSERT_EQ_INT(stQw.stQuota.bValid, DM_TRUE);
  ASSERT_EQ_INT(stQw.stQuota.u32BucketCount, 2);
  ASSERT_TRUE(0 == strcmp(stQw.stQuota.astBuckets[0].acWindow, "5h"));
  ASSERT_TRUE(0 == strcmp(stQw.stQuota.astBuckets[1].acWindow, "7d"));
  ASSERT_EQ_INT(stQw.stQuota.astBuckets[0].i64ResetMs, 1796603600000LL);
  ASSERT_EQ_INT(stQw.stQuota.astBuckets[1].i64ResetMs, 1797200000000LL);

  /* 再次查询：命中已预热的新鲜缓存 -> 0ms 同步立即返回，不触发后台任务 */
  memset(&stQw, 0, sizeof(stQw));
  stQw.iPending = 1;
  ASSERT_EQ_INT(usage_quota_get("codex", DM_FALSE, on_quota_done, &stQw), DM_OK);
  ASSERT_EQ_INT(stQw.iPending, 0);
  ASSERT_EQ_INT(stQw.stQuota.bValid, DM_TRUE);
  ASSERT_EQ_INT(stQw.stQuota.u32BucketCount, 2);

  /* BF-514: force refresh 必须绕过 SWR 缓存，真实等待后台实时探测并返回最新值（并支持并发 waiter）
   */
  {
    const char *pcCodexUpdated =
        "#!/bin/sh\n"
        "if [ \"$1\" = \"app-server\" ]; then\n"
        "  while IFS= read -r line; do\n"
        "    case \"$line\" in\n"
        "      *initialize*)\n"
        "        printf '{\"id\":1,\"result\":{\"userAgent\":\"codex-mock\"}}\\n'\n"
        "        ;;\n"
        "      *account/rateLimits/read*)\n"
        "        printf '{\"id\":2,\"result\":{\"rateLimits\":{\"planType\":\"plus\","
        "\"primary\":{\"usedPercent\":10,\"windowDurationMins\":300,\"resetsAt\":1796603600},"
        "\"secondary\":{\"usedPercent\":44,\"windowDurationMins\":10080,"
        "\"resetsAt\":1797200000}}}}\\n'\n"
        "        exit 0\n"
        "        ;;\n"
        "    esac\n"
        "  done\n"
        "  exit 0\n"
        "fi\n"
        "echo 'codex 1.0.0'\n";
    quota_wait_st stQw2;
    ASSERT_EQ_INT(dm_fs_write_atomic(acCodexBin, pcCodexUpdated, strlen(pcCodexUpdated), 0755),
                  DM_OK);
    memset(&stQw, 0, sizeof(stQw));
    memset(&stQw2, 0, sizeof(stQw2));
    stQw.iPending = 1;
    stQw2.iPending = 1;
    ASSERT_EQ_INT(usage_quota_get("codex", DM_TRUE, on_quota_done, &stQw), DM_OK);
    ASSERT_EQ_INT(stQw.iPending, 1);
    ASSERT_EQ_INT(usage_quota_get("codex", DM_TRUE, on_quota_done, &stQw2), DM_OK);
    wait_until_done(&stQw.iPending);
    wait_until_done(&stQw2.iPending);
    ASSERT_EQ_INT(stQw.stQuota.bValid, DM_TRUE);
    ASSERT_EQ_INT(stQw.stQuota.bStale, DM_FALSE);
    ASSERT_TRUE(stQw.stQuota.astBuckets[0].dRemainingRatio > 0.89 &&
                stQw.stQuota.astBuckets[0].dRemainingRatio < 0.91);
    ASSERT_TRUE(stQw.stQuota.astBuckets[1].dRemainingRatio > 0.55 &&
                stQw.stQuota.astBuckets[1].dRemainingRatio < 0.57);
    ASSERT_TRUE(stQw2.stQuota.astBuckets[1].dRemainingRatio > 0.55 &&
                stQw2.stQuota.astBuckets[1].dRemainingRatio < 0.57);
  }

  /* BF-514: 校验 agy usage --json 端到端实时探测与 force=true 绕过旧缓存 */
  {
    char acAgyBin[640];
    const char *pcAgyMock1 =
        "#!/bin/sh\n"
        "if [ \"$1\" = \"usage\" ] && [ \"$2\" = \"--json\" ]; then\n"
        "  printf '{\"status\":\"SUCCESS\",\"command\":{\"name\":\"usage\",\"data\":{\"groups\":["
        "{\"name\":\"Gemini Models\",\"buckets\":["
        "{\"window\":\"weekly\",\"remaining_fraction\":0.5647,\"reset_time\":\"2026-12-20T00:50:"
        "58Z\"},"
        "{\"window\":\"5h\",\"remaining_fraction\":0.9915,\"reset_time\":\"2026-12-15T18:14:36Z\"}]"
        "},"
        "{\"name\":\"Claude and GPT models\",\"buckets\":["
        "{\"window\":\"weekly\",\"remaining_fraction\":0.5,\"reset_time\":\"2026-12-22T12:27:50Z\"}"
        ","
        "{\"window\":\"5h\",\"remaining_fraction\":0,\"reset_time\":\"2026-12-15T17:27:50Z\"}]}]}}}"
        "\\n'\n"
        "  exit 0\n"
        "fi\n"
        "echo 'agy 1.6.0'\n";
    const char *pcAgyMock2 =
        "#!/bin/sh\n"
        "if [ \"$1\" = \"usage\" ] && [ \"$2\" = \"--json\" ]; then\n"
        "  printf '{\"status\":\"SUCCESS\",\"command\":{\"name\":\"usage\",\"data\":{\"groups\":["
        "{\"name\":\"Gemini Models\",\"buckets\":["
        "{\"window\":\"weekly\",\"remaining_fraction\":0.42,\"reset_time\":\"2026-12-20T00:50:"
        "58Z\"},"
        "{\"window\":\"5h\",\"remaining_fraction\":0.85,\"reset_time\":\"2026-12-15T18:14:36Z\"}]}]"
        "}}}\\n'\n"
        "  exit 0\n"
        "fi\n"
        "echo 'agy 1.6.0'\n";
    (void)snprintf(acAgyBin, sizeof(acAgyBin), "%s/agy", acBinDir);
    ASSERT_EQ_INT(dm_fs_write_atomic(acAgyBin, pcAgyMock1, strlen(pcAgyMock1), 0755), DM_OK);
    memset(&stOp, 0, sizeof(stOp));
    stOp.iPending = 1;
    ASSERT_EQ_INT(catalog_probe_local_clis_ex(DM_TRUE, on_op_done, &stOp), DM_OK);
    wait_until_done(&stOp.iPending);
    ASSERT_EQ_INT(stOp.iRc, DM_OK);

    /* BF-866: 后台预热新就绪的 agy（不触碰 10s 手动刷新冷却），再以 force=false 0ms 纯缓存读取 */
    ASSERT_TRUE(usage_quota_prewarm_available() >= 1);
    {
      bf_quota_info_st stPeek;
      uint32 u32W = 0u;
      memset(&stPeek, 0, sizeof(stPeek));
      for (u32W = 0u; u32W < 1000u; u32W++)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
        if ((DM_OK == usage_quota_peek_cache("agy", &stPeek)) && (DM_TRUE == stPeek.bValid))
          break;
        dm_sleep(5u);
      }
      ASSERT_EQ_INT(stPeek.bValid, DM_TRUE);
    }
    memset(&stQw, 0, sizeof(stQw));
    stQw.iPending = 1;
    ASSERT_EQ_INT(usage_quota_get("agy", DM_FALSE, on_quota_done, &stQw), DM_OK);
    ASSERT_EQ_INT(stQw.iPending, 0);
    ASSERT_EQ_INT(stQw.stQuota.bValid, DM_TRUE);
    ASSERT_EQ_INT(stQw.stQuota.u32BucketCount, 4);
    ASSERT_TRUE(0 == strcmp(stQw.stQuota.astBuckets[0].acWindow, "7d"));
    ASSERT_TRUE(stQw.stQuota.astBuckets[0].dRemainingRatio > 0.56 &&
                stQw.stQuota.astBuckets[0].dRemainingRatio < 0.57);
    ASSERT_TRUE(stQw.stQuota.astBuckets[3].dRemainingRatio >= 0.0 &&
                stQw.stQuota.astBuckets[3].dRemainingRatio < 0.001);

    /* 更新 agy 模拟脚本后 force=true 必须直接等到新值 0.42，而非秒回旧缓存 0.5647 */
    ASSERT_EQ_INT(dm_fs_write_atomic(acAgyBin, pcAgyMock2, strlen(pcAgyMock2), 0755), DM_OK);
    memset(&stQw, 0, sizeof(stQw));
    stQw.iPending = 1;
    ASSERT_EQ_INT(usage_quota_get("agy", DM_TRUE, on_quota_done, &stQw), DM_OK);
    ASSERT_EQ_INT(stQw.iPending, 1);
    wait_until_done(&stQw.iPending);
    ASSERT_EQ_INT(stQw.stQuota.bValid, DM_TRUE);
    ASSERT_EQ_INT(stQw.stQuota.bStale, DM_FALSE);
    ASSERT_TRUE(stQw.stQuota.astBuckets[0].dRemainingRatio > 0.41 &&
                stQw.stQuota.astBuckets[0].dRemainingRatio < 0.43);
  }

  /* BF-401: 未安装/未登录 Claude 时优雅降级为 BF_ACCT_E_QUOTA_UNSUPPORTED */
  memset(&stQw, 0, sizeof(stQw));
  stQw.iPending = 1;
  ASSERT_EQ_INT(usage_quota_get("claude", DM_TRUE, on_quota_done, &stQw), DM_OK);
  wait_until_done(&stQw.iPending);
  ASSERT_EQ_INT(stQw.stQuota.bValid, DM_FALSE);
  ASSERT_EQ_INT(stQw.stQuota.iLastErr, BF_ACCT_E_QUOTA_UNSUPPORTED);
#endif

  /* 恢复环境变量 */
  if (DM_TRUE == bHadPath)
    (void)dm_os_setenv("PATH", pcOrigPath);
  else
    (void)dm_os_unsetenv("PATH");
  if (DM_TRUE == bHadHome)
    (void)dm_os_setenv("HOME", pcOrigHome);
  else
    (void)dm_os_unsetenv("HOME");
  if (DM_TRUE == bHadCodexHome)
    (void)dm_os_setenv("CODEX_HOME", pcOrigCodexHome);
  else
    (void)dm_os_unsetenv("CODEX_HOME");

  dm_free_tag(pcOrigPath);
  dm_free_tag(pcOrigHome);
  dm_free_tag(pcOrigCodexHome);
  bf_svc_usage_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] P3-W3 gemini probe precision + quota SWR prewarm & skip unlogged\n");
}

typedef struct vis_sync_spy
{
  uint32 u32Count;
  char acLastUid[64];
} vis_sync_spy_st;

static int on_vis_sync_notify(dm_in const char *pcEntityType, dm_in const char *pcUid,
                              dm_in const char *pcJsonOpt, dm_io void *pvUser)
{
  vis_sync_spy_st *pstSpy = (vis_sync_spy_st *)pvUser;
  (void)pcJsonOpt;
  if ((NULL != pstSpy) && (0 == strcmp(pcEntityType, "acct_asset")))
  {
    pstSpy->u32Count++;
    (void)snprintf(pstSpy->acLastUid, sizeof(pstSpy->acLastUid), "%s",
                   (NULL != pcUid) ? pcUid : "");
  }
  return DM_OK;
}

static void test_bf483_hidden_models_and_bf495_global_mcp(void)
{
  char acDir[256];
  char acDbPath[320];
  bf_svc_usage_hooks_st stHooks;
  vis_sync_spy_st stSpy;
  op_wait_st stOp;
  char aacKeys[16][BF_CAT_MODEL_KEY_CAP];
  uint32 u32Cnt = 0u;
  bf_acct_asset_in_st stIn;
  bf_acct_asset_item_st astMcp[16];
  int64 i64GlobalMcpID = 0;
  int64 i64DisabledMcpID = 0;
  int64 i64SkillID = 0;
  const char *apcSet[3] = {"agy:gemini-2.5-flash", "codex:o3", "agy:gemini-2.5-flash"};

  make_temp_dir("bf483_495", acDir, sizeof(acDir));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/botflow.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);

  memset(&stSpy, 0, sizeof(stSpy));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfSyncNotify = on_vis_sync_notify;
  stHooks.pvUser = &stSpy;
  ASSERT_EQ_INT(bf_svc_usage_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* ---- BF-483: hidden_model_keys persist & dedup & reload across restart ---- */
  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ_INT(catalog_hidden_models_set(apcSet, 3u, on_op_done, &stOp), DM_OK);
  wait_until_done(&stOp.iPending);
  ASSERT_EQ_INT(stOp.iRc, DM_OK);
  ASSERT_TRUE(stSpy.u32Count >= 1u);
  ASSERT_EQ_INT(strcmp(stSpy.acLastUid, "model_visibility:hidden_models"), 0);

  memset(aacKeys, 0, sizeof(aacKeys));
  u32Cnt = catalog_hidden_models_get(aacKeys, 16u);
  ASSERT_EQ_INT(u32Cnt, 2u);
  ASSERT_EQ_INT(strcmp(aacKeys[0], "agy:gemini-2.5-flash"), 0);
  ASSERT_EQ_INT(strcmp(aacKeys[1], "codex:o3"), 0);

  /* Restart svc_usage to prove DB reload from acct_asset */
  bf_svc_usage_fini();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(bf_svc_usage_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);
  memset(aacKeys, 0, sizeof(aacKeys));
  u32Cnt = catalog_hidden_models_get(aacKeys, 16u);
  ASSERT_EQ_INT(u32Cnt, 2u);
  ASSERT_EQ_INT(strcmp(aacKeys[0], "agy:gemini-2.5-flash"), 0);
  ASSERT_EQ_INT(strcmp(aacKeys[1], "codex:o3"), 0);

  /* Clear to empty list */
  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ_INT(catalog_hidden_models_set(NULL, 0u, on_op_done, &stOp), DM_OK);
  wait_until_done(&stOp.iPending);
  ASSERT_EQ_INT(stOp.iRc, DM_OK);
  ASSERT_EQ_INT(catalog_hidden_models_get(aacKeys, 16u), 0u);

  /* ---- BF-495: global MCP default-allow when u32AssignCount == 0 ---- */
  memset(&stIn, 0, sizeof(stIn));
  stIn.pcKind = "mcp";
  stIn.pcName = "global-fs-mcp";
  stIn.pcSource = "custom";
  stIn.pcSpecJson = "{\"command\":\"npx\",\"args\":[\"-y\",\"fs\"]}";
  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ_INT(acct_asset_upsert(&stIn, on_asset_id_done, &stOp), DM_OK);
  wait_until_done(&stOp.iPending);
  ASSERT_EQ_INT(stOp.iRc, DM_OK);
  i64GlobalMcpID = stOp.i64ID;

  /* Disabled global MCP (spec_json.enabled == false) MUST NOT match */
  stIn.pcKind = "mcp";
  stIn.pcName = "disabled-mcp";
  stIn.pcSpecJson = "{\"command\":\"npx\",\"enabled\":false}";
  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ_INT(acct_asset_upsert(&stIn, on_asset_id_done, &stOp), DM_OK);
  wait_until_done(&stOp.iPending);
  ASSERT_EQ_INT(stOp.iRc, DM_OK);
  i64DisabledMcpID = stOp.i64ID;
  ASSERT_TRUE(i64DisabledMcpID > 0);

  /* Unassigned skill MUST NOT leak into MCP list */
  stIn.pcKind = "skill";
  stIn.pcName = "unassigned-skill";
  stIn.pcSpecJson = "{\"enabled\":true}";
  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ_INT(acct_asset_upsert(&stIn, on_asset_id_done, &stOp), DM_OK);
  wait_until_done(&stOp.iPending);
  ASSERT_EQ_INT(stOp.iRc, DM_OK);
  i64SkillID = stOp.i64ID;
  ASSERT_TRUE(i64SkillID > 0);

  /* Zero assign rows -> global-fs-mcp matches any bot, disabled-mcp & skill do NOT */
  memset(astMcp, 0, sizeof(astMcp));
  u32Cnt = catalog_mcp_assets_for_bot(1, 2, astMcp, 16u);
  ASSERT_EQ_INT(u32Cnt, 1u);
  ASSERT_EQ_INT(astMcp[0].i64AssetID, i64GlobalMcpID);

  /* BF-910: Case-insensitive name & identical (command,args) MCP upserts collapse to 1 row */
  {
    int64 i64Cua1 = 0, i64Cua2 = 0, i64Cua3 = 0;
    stIn.pcKind = "mcp";
    stIn.pcName = "cua-driver";
    stIn.pcSource = "user";
    stIn.pcSpecJson = "{\"transport\":\"stdio\",\"command\":\"/Applications/CuaDriverLocal.app/"
                      "Contents/MacOS/cua-driver-local\",\"args\":[\"mcp\"]}";
    memset(&stOp, 0, sizeof(stOp));
    stOp.iPending = 1;
    ASSERT_EQ_INT(acct_asset_upsert(&stIn, on_asset_id_done, &stOp), DM_OK);
    wait_until_done(&stOp.iPending);
    ASSERT_EQ_INT(stOp.iRc, DM_OK);
    i64Cua1 = stOp.i64ID;
    ASSERT_TRUE(i64Cua1 > 0);

    stIn.pcName = "CUA-DRIVER";
    memset(&stOp, 0, sizeof(stOp));
    stOp.iPending = 1;
    ASSERT_EQ_INT(acct_asset_upsert(&stIn, on_asset_id_done, &stOp), DM_OK);
    wait_until_done(&stOp.iPending);
    ASSERT_EQ_INT(stOp.iRc, DM_OK);
    i64Cua2 = stOp.i64ID;
    ASSERT_EQ_INT(i64Cua2, i64Cua1);

    stIn.pcName = "cua-driver_a3df968b";
    memset(&stOp, 0, sizeof(stOp));
    stOp.iPending = 1;
    ASSERT_EQ_INT(acct_asset_upsert(&stIn, on_asset_id_done, &stOp), DM_OK);
    wait_until_done(&stOp.iPending);
    ASSERT_EQ_INT(stOp.iRc, DM_OK);
    i64Cua3 = stOp.i64ID;
    ASSERT_EQ_INT(i64Cua3, i64Cua1);

    memset(&stOp, 0, sizeof(stOp));
    stOp.iPending = 1;
    ASSERT_EQ_INT(acct_asset_delete(i64Cua1, on_op_done, &stOp), DM_OK);
    wait_until_done(&stOp.iPending);
    ASSERT_EQ_INT(stOp.iRc, DM_OK);
  }

  /* Global (0, 0) assign accepted; dangling (0, 2) rejected */
  ASSERT_EQ_INT(acct_asset_assign(0, 2, i64GlobalMcpID, DM_TRUE, on_op_done, &stOp), DM_INVALID);
  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ_INT(acct_asset_assign(0, 0, i64GlobalMcpID, DM_TRUE, on_op_done, &stOp), DM_OK);
  wait_until_done(&stOp.iPending);
  ASSERT_EQ_INT(stOp.iRc, DM_OK);

  /* Explicit bot-level disable (1, 2, enabled=0) overrides global (0, 0, enabled=1) */
  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ_INT(acct_asset_assign(1, 2, i64GlobalMcpID, DM_FALSE, on_op_done, &stOp), DM_OK);
  wait_until_done(&stOp.iPending);
  ASSERT_EQ_INT(stOp.iRc, DM_OK);
  ASSERT_EQ_INT(catalog_mcp_assets_for_bot(1, 2, astMcp, 16u), 0u);
  ASSERT_EQ_INT(catalog_mcp_assets_for_bot(1, 3, astMcp, 16u), 1u);

  bf_svc_usage_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] BF-483 hidden models persistence + BF-495 global MCP default-allow\n");
}

typedef struct bf525_snap_ctx
{
  int iPending;
  int iRc;
  uint32 u32Cnt;
  bf_acct_provider_item_st astItems[8];
} bf525_snap_ctx_st;

static int test__bf525_snap_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf525_snap_ctx_st *pstC = (bf525_snap_ctx_st *)pvUser;
  pstC->iRc = catalog_legacy_providers_snapshot_db(pstDb, pstC->astItems, 8u, &pstC->u32Cnt);
  return DM_OK;
}

static void test__bf525_snap_done(dm_in int iRc, dm_io void *pvUser)
{
  bf525_snap_ctx_st *pstC = (bf525_snap_ctx_st *)pvUser;
  (void)iRc;
  pstC->iPending--;
}

static void test_bf525_catalog_assets_filter_and_legacy_snap(void)
{
  char acDir[512];
  char acDb[560];
  op_wait_st stW;
  bf_acct_asset_in_st stIn;
  bf_acct_asset_item_st astOut[16];
  int64 i64SkillA = 0;
  int64 i64SkillB = 0;
  int64 i64SkillOff = 0;
  int64 i64PromptSys = 0;
  uint8 au8Buf[512];
  bf525_snap_ctx_st stSnap;
  const char *pcP1 = "{\"vendor\":\"codex\",\"name\":\"Relay One\",\"auth_kind\":\"api_key\","
                     "\"base_url\":\"https://api.example.com/v1\",\"secret_ref\":\"vault_r1\"}";
  const char *pcP2 = "{\"vendor\":\"claude\",\"name\":\"Empty Shell\",\"auth_kind\":\"oauth\","
                     "\"base_url\":\"\",\"secret_ref\":\"vault_r2\"}";

  make_temp_dir("bf525", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/bf525.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* Upsert 3 skills (S1 assigned to Bot 10, S2 to Bot 20, S3 disabled in spec_json) + 1 prompt */
  memset(&stIn, 0, sizeof(stIn));
  stIn.pcKind = "skill";
  stIn.pcName = "skill-a";
  stIn.pcSource = "custom";
  stIn.pcSpecJson = "{\"enabled\":true,\"summary\":\"Skill A\",\"trigger_name\":\"skill-a\"}";
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(acct_asset_upsert(&stIn, on_asset_id_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  i64SkillA = stW.i64ID;
  ASSERT_TRUE(i64SkillA > 0);

  stIn.pcName = "skill-b";
  stIn.pcSpecJson = "{\"enabled\":true,\"summary\":\"Skill B\",\"trigger_name\":\"skill-b\"}";
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(acct_asset_upsert(&stIn, on_asset_id_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  i64SkillB = stW.i64ID;
  ASSERT_TRUE(i64SkillB > 0);

  stIn.pcName = "skill-off";
  stIn.pcSpecJson = "{\"enabled\":false,\"summary\":\"Disabled\",\"trigger_name\":\"skill-off\"}";
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(acct_asset_upsert(&stIn, on_asset_id_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  i64SkillOff = stW.i64ID;
  ASSERT_TRUE(i64SkillOff > 0);

  stIn.pcKind = "prompt";
  stIn.pcName = "prompt-sys";
  stIn.pcSpecJson = "{\"enabled\":true,\"mode\":\"system_append\",\"content\":\"Always terse\"}";
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(acct_asset_upsert(&stIn, on_asset_id_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  i64PromptSys = stW.i64ID;
  ASSERT_TRUE(i64PromptSys > 0);

  /* Assign S1 -> (1, 10), S2 -> (1, 20), S3 -> (1, 10), Prompt -> (1, 10) */
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 4;
  ASSERT_EQ_INT(acct_asset_assign(1, 10, i64SkillA, DM_TRUE, on_op_done, &stW), DM_OK);
  ASSERT_EQ_INT(acct_asset_assign(1, 20, i64SkillB, DM_TRUE, on_op_done, &stW), DM_OK);
  ASSERT_EQ_INT(acct_asset_assign(1, 10, i64SkillOff, DM_TRUE, on_op_done, &stW), DM_OK);
  ASSERT_EQ_INT(acct_asset_assign(1, 10, i64PromptSys, DM_TRUE, on_op_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);

  /* Bot 10 gets only skill-a (skill-b belongs to Bot 20, skill-off has enabled=false) */
  ASSERT_EQ_INT(catalog_assets_for_bot(1, 10, "skill", astOut, 16u), 1u);
  ASSERT_TRUE(0 == strcmp(astOut[0].acName, "skill-a"));
  /* Bot 20 gets only skill-b */
  ASSERT_EQ_INT(catalog_assets_for_bot(1, 20, "skill", astOut, 16u), 1u);
  ASSERT_TRUE(0 == strcmp(astOut[0].acName, "skill-b"));
  /* Prompt filtering: Bot 10 gets prompt-sys, Bot 20 gets 0 */
  ASSERT_EQ_INT(catalog_assets_for_bot(1, 10, "prompt", astOut, 16u), 1u);
  ASSERT_TRUE(0 == strcmp(astOut[0].acName, "prompt-sys"));
  ASSERT_EQ_INT(catalog_assets_for_bot(1, 20, "prompt", astOut, 16u), 0u);

  /* Restart & reload from DB -> assignments and filter remain intact */
  bf_svc_usage_fini();
  dm_db_close();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);
  ASSERT_EQ_INT(catalog_assets_for_bot(1, 10, "skill", astOut, 16u), 1u);
  ASSERT_TRUE(0 == strcmp(astOut[0].acName, "skill-a"));
  ASSERT_EQ_INT(catalog_assets_for_bot(1, 10, "prompt", astOut, 16u), 1u);

  /* BF-526 legacy provider snapshot only returns rows with non-empty base_url + secret_ref */
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 2;
  memcpy(au8Buf, pcP1, strlen(pcP1));
  ASSERT_EQ_INT(
      acct_provider_upsert_frame(DM_FRAME_F_SENSITIVE, au8Buf, strlen(pcP1), on_op_done, &stW),
      DM_OK);
  memcpy(au8Buf, pcP2, strlen(pcP2));
  ASSERT_EQ_INT(
      acct_provider_upsert_frame(DM_FRAME_F_SENSITIVE, au8Buf, strlen(pcP2), on_op_done, &stW),
      DM_OK);
  wait_until_done(&stW.iPending);

  memset(&stSnap, 0, sizeof(stSnap));
  stSnap.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(test__bf525_snap_job, test__bf525_snap_done, &stSnap), DM_OK);
  wait_until_done(&stSnap.iPending);
  ASSERT_EQ_INT(stSnap.iRc, DM_OK);
  ASSERT_EQ_INT(stSnap.u32Cnt, 1u);
  ASSERT_TRUE(0 == strcmp(stSnap.astItems[0].acName, "Relay One"));
  ASSERT_TRUE(0 == strcmp(stSnap.astItems[0].acSecretRef, "vault_r1"));

  bf_svc_usage_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] BF-525 catalog_assets_for_bot filter + BF-526 legacy_providers_snapshot\n");
}

/* ---------- TC-W7-575-L1-19: 零二次扣减 + 预算总 Token 剔除 cache_read_tokens ---------- */

typedef struct w7_usage_inspect
{
  int iPending;
  int iRc;
  int64 i64InputTokens;
  int64 i64CacheReadTokens;
  int64 i64TotalTokens;
  int64 i64PeriodTok;
  double dPeriodUsd;
} w7_usage_inspect_st;

extern int usage__query_period_spend_db(dm_in dm_db_st *pstDb, dm_in const char *pcScopeType,
                                        dm_in int64 i64ScopeID, dm_in const char *pcPeriod,
                                        dm_in int64 i64NowMs, dm_out double *pdUsdOut,
                                        dm_out int64 *pi64TokOut);

static int test__w7_usage_inspect_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  w7_usage_inspect_st *pstI = (w7_usage_inspect_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT input_tokens, cache_read_tokens, output_tokens, "
                          "cache_creation_tokens FROM acct_usage WHERE proj_id=777 LIMIT 1;",
                          &pstStmt))
  {
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      pstI->i64InputTokens = dm_db_col_int64(pstStmt, 0);
      pstI->i64CacheReadTokens = dm_db_col_int64(pstStmt, 1);
      pstI->i64TotalTokens =
          pstI->i64InputTokens + dm_db_col_int64(pstStmt, 2) + dm_db_col_int64(pstStmt, 3);
    }
    dm_db_finalize(pstStmt);
  }
  return usage__query_period_spend_db(pstDb, "project", 777, "daily", bf_now_utc_ms(),
                                      &pstI->dPeriodUsd, &pstI->i64PeriodTok);
}

static void test__w7_usage_inspect_done(dm_in int iRc, dm_io void *pvUser)
{
  w7_usage_inspect_st *pstI = (w7_usage_inspect_st *)pvUser;
  pstI->iRc = iRc;
  pstI->iPending--;
}

static void test_tc_w7_575_l1_19_usage_no_double_sub_and_budget_excl_cache(void)
{
  char acDir[512];
  char acDb[560];
  bf_svc_usage_hooks_st stHooks;
  alert_counter_st stAlert;
  bf_usage_budget_cfg_st stB;
  bf_usage_turn_in_st stIn;
  bf_budget_level_et eLvl = BF_BUDGET_OK;
  op_wait_st stW;
  w7_usage_inspect_st stInsp;

  make_temp_dir("w7_usage19", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/usage.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  memset(&stAlert, 0, sizeof(stAlert));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfBudgetAlert = on_budget_alert;
  stHooks.pvUser = &stAlert;
  ASSERT_EQ_INT(bf_svc_usage_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stB, 0, sizeof(stB));
  stB.pcScopeType = "project";
  stB.i64ScopeID = 777;
  stB.pcPeriod = "daily";
  stB.i64WarnTokens = 10000;
  stB.dWarnUsd = 100.0;
  stB.dBlockUsd = 200.0;
  stB.bEnabled = DM_TRUE;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(usage_budget_set(&stB, on_op_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64TurnID = 77701;
  stIn.i64ProjID = 777;
  stIn.i64ConvID = 7771;
  stIn.i64BotID = 77;
  stIn.pcDeviceID = "dev_w7";
  stIn.pcVendor = "codex";
  stIn.pcModel = "gpt-5.4";
  stIn.i64RawInputTokens = 100000;
  stIn.i64RawCacheReadTokens = 95000;
  stIn.i64RawOutputTokens = 1000;
  stIn.i64RawCacheCreateTokens = 500;
  stIn.bAlreadyNormalized = DM_FALSE;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(usage_record_turn_async(&stIn, on_op_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);

  memset(&stInsp, 0, sizeof(stInsp));
  stInsp.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(test__w7_usage_inspect_job, test__w7_usage_inspect_done, &stInsp),
                DM_OK);
  wait_until_done(&stInsp.iPending);
  ASSERT_EQ_INT(stInsp.iRc, DM_OK);
  ASSERT_EQ_INT(stInsp.i64InputTokens, 5000);
  ASSERT_EQ_INT(stInsp.i64CacheReadTokens, 95000);
  ASSERT_EQ_INT(stInsp.i64TotalTokens, 6500);
  ASSERT_EQ_INT(stInsp.i64PeriodTok, 6500);

  ASSERT_EQ_INT(budget_check_gate(777, &eLvl), DM_OK);
  ASSERT_EQ_INT(eLvl, BF_BUDGET_OK);
  ASSERT_EQ_INT(stAlert.iWarnCount, 0);

  bf_svc_usage_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] TC-W7-575-L1-19 usage no double-sub & budget excludes cache_read_tokens\n");
}

extern bool_t cat__try_bin_in_dir(dm_in const char *pcDir, dm_in size_t uDirLen,
                                  dm_in const char *pcBin, dm_out char *pcOut, dm_in size_t uCap);

static void test_bf609_win_shim_cmd_priority(void)
{
  char acDir[512];
  char acShim[640];
  char acCmd[640];
  char acExeShim[640];
  char acExe[640];
  char acOut[1024];

  make_temp_dir("bf609_shim", acDir, sizeof(acDir));
  (void)snprintf(acShim, sizeof(acShim), "%s/mockcli", acDir);
  (void)snprintf(acCmd, sizeof(acCmd), "%s/mockcli.cmd", acDir);
  (void)snprintf(acExeShim, sizeof(acExeShim), "%s/onlyexe", acDir);
  (void)snprintf(acExe, sizeof(acExe), "%s/onlyexe.exe", acDir);

  ASSERT_EQ_INT(dm_fs_write_atomic(acShim, "#!/bin/sh\n", 10u, 0755), DM_OK);
  ASSERT_EQ_INT(dm_fs_write_atomic(acCmd, "@echo off\r\n", 11u, 0755), DM_OK);
  ASSERT_EQ_INT(dm_fs_write_atomic(acExeShim, "#!/bin/sh\n", 10u, 0755), DM_OK);
  ASSERT_EQ_INT(dm_fs_write_atomic(acExe, "MZ", 2u, 0755), DM_OK);

  memset(acOut, 0, sizeof(acOut));
  ASSERT_EQ_INT(cat__try_bin_in_dir(acDir, strlen(acDir), "mockcli", acOut, sizeof(acOut)),
                DM_TRUE);
  if (0 == strcmp(dm_os_platform_tag(), "windows"))
  {
    ASSERT_TRUE(NULL != strstr(acOut, "mockcli.cmd"));
  }
  else
  {
    ASSERT_TRUE(NULL == strstr(acOut, ".cmd"));
    ASSERT_TRUE(NULL != strstr(acOut, "mockcli"));
  }

  memset(acOut, 0, sizeof(acOut));
  ASSERT_EQ_INT(cat__try_bin_in_dir(acDir, strlen(acDir), "onlyexe", acOut, sizeof(acOut)),
                DM_TRUE);
  if (0 == strcmp(dm_os_platform_tag(), "windows"))
  {
    ASSERT_TRUE(NULL != strstr(acOut, "onlyexe.exe"));
  }

  /* 显式带扩展名参数必须原样命中，绝不追加 .exe */
  memset(acOut, 0, sizeof(acOut));
  ASSERT_EQ_INT(cat__try_bin_in_dir(acDir, strlen(acDir), "mockcli.cmd", acOut, sizeof(acOut)),
                DM_TRUE);
  ASSERT_TRUE(NULL != strstr(acOut, "mockcli.cmd"));
  ASSERT_TRUE(NULL == strstr(acOut, ".cmd.exe"));

  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] BF-609 D-P1-01 catalog Windows .exe/.cmd priority over extensionless shim\n");
}

typedef struct bf692_query_wait
{
  int iPending;
  int iRc;
  bf_usage_summary_st stSum;
  uint32 u32RowCount;
  uint32 u32DailyCount;
  bf_usage_daily_bucket_st astDaily[BF_USAGE_DAILY_BUCKET_MAX];
  uint32 u32VendorCount;
  bf_usage_vendor_bucket_st astVendors[BF_USAGE_VENDOR_BUCKET_MAX];
} bf692_query_wait_st;

static void bf692_on_query_done(dm_in int iRc, dm_in const bf_usage_query_res_st *pstRes,
                                dm_io void *pvUser)
{
  bf692_query_wait_st *pstW = (bf692_query_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstRes)
  {
    pstW->stSum = pstRes->stSum;
    pstW->u32RowCount = pstRes->u32Count;
    pstW->u32DailyCount = (pstRes->u32DailyCount <= BF_USAGE_DAILY_BUCKET_MAX)
                              ? pstRes->u32DailyCount
                              : BF_USAGE_DAILY_BUCKET_MAX;
    if ((NULL != pstRes->pastDaily) && (pstW->u32DailyCount > 0u))
    {
      memcpy(pstW->astDaily, pstRes->pastDaily,
             pstW->u32DailyCount * sizeof(bf_usage_daily_bucket_st));
    }
    pstW->u32VendorCount = (pstRes->u32VendorCount <= BF_USAGE_VENDOR_BUCKET_MAX)
                               ? pstRes->u32VendorCount
                               : BF_USAGE_VENDOR_BUCKET_MAX;
    if ((NULL != pstRes->pastVendors) && (pstW->u32VendorCount > 0u))
    {
      memcpy(pstW->astVendors, pstRes->pastVendors,
             pstW->u32VendorCount * sizeof(bf_usage_vendor_bucket_st));
    }
  }
  pstW->iPending--;
}

static void bf692_query_sync(int64 i64ProjID, const char *pcVendor, int64 i64SinceMs,
                             int32 i32TzOffsetMin, uint32 u32Limit, bf692_query_wait_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->iPending = 1;
  ASSERT_EQ_INT(usage_query_turns(i64ProjID, pcVendor, i64SinceMs, i32TzOffsetMin, u32Limit,
                                  bf692_on_query_done, pstOut),
                DM_OK);
  wait_until_done(&pstOut->iPending);
  ASSERT_EQ_INT(pstOut->iRc, DM_OK);
}

static void bf692_assert_buckets_match_sum(const bf692_query_wait_st *pstW)
{
  int64 i64DTurns = 0, i64DIn = 0, i64DOut = 0, i64DCr = 0, i64DCc = 0, i64DReas = 0;
  int64 i64VTurns = 0, i64VIn = 0, i64VOut = 0, i64VCr = 0, i64VCc = 0, i64VReas = 0;
  double dDCost = 0.0, dVCost = 0.0;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < pstW->u32DailyCount; u32I++)
  {
    const bf_usage_daily_bucket_st *pstD = &pstW->astDaily[u32I];
    if (u32I > 0u)
    {
      ASSERT_TRUE(strcmp(pstW->astDaily[u32I - 1u].acDate, pstD->acDate) < 0);
    }
    i64DTurns += pstD->i64Turns;
    i64DIn += pstD->i64InputTokens;
    i64DOut += pstD->i64OutputTokens;
    i64DCr += pstD->i64CacheReadTokens;
    i64DCc += pstD->i64CacheCreateTokens;
    i64DReas += pstD->i64ReasoningTokens;
    dDCost += pstD->dCostUsd;
  }
  ASSERT_EQ_INT(i64DTurns, pstW->stSum.i64RowCount);
  ASSERT_EQ_INT(i64DIn, pstW->stSum.i64InputTokens);
  ASSERT_EQ_INT(i64DOut, pstW->stSum.i64OutputTokens);
  ASSERT_EQ_INT(i64DCr, pstW->stSum.i64CacheReadTokens);
  ASSERT_EQ_INT(i64DCc, pstW->stSum.i64CacheCreateTokens);
  ASSERT_EQ_INT(i64DReas, pstW->stSum.i64ReasoningTokens);
  ASSERT_TRUE(fabs(dDCost - pstW->stSum.dCostUsd) < 1e-4);

  for (u32I = 0u; u32I < pstW->u32VendorCount; u32I++)
  {
    const bf_usage_vendor_bucket_st *pstV = &pstW->astVendors[u32I];
    if (u32I > 0u)
    {
      const bf_usage_vendor_bucket_st *pstPrev = &pstW->astVendors[u32I - 1u];
      int64 i64PrevTot = pstPrev->i64InputTokens + pstPrev->i64OutputTokens +
                         pstPrev->i64CacheReadTokens + pstPrev->i64CacheCreateTokens +
                         pstPrev->i64ReasoningTokens;
      int64 i64CurTot = pstV->i64InputTokens + pstV->i64OutputTokens + pstV->i64CacheReadTokens +
                        pstV->i64CacheCreateTokens + pstV->i64ReasoningTokens;
      ASSERT_TRUE(i64PrevTot >= i64CurTot);
    }
    i64VTurns += pstV->i64Turns;
    i64VIn += pstV->i64InputTokens;
    i64VOut += pstV->i64OutputTokens;
    i64VCr += pstV->i64CacheReadTokens;
    i64VCc += pstV->i64CacheCreateTokens;
    i64VReas += pstV->i64ReasoningTokens;
    dVCost += pstV->dCostUsd;
  }
  ASSERT_EQ_INT(i64VTurns, pstW->stSum.i64RowCount);
  ASSERT_EQ_INT(i64VIn, pstW->stSum.i64InputTokens);
  ASSERT_EQ_INT(i64VOut, pstW->stSum.i64OutputTokens);
  ASSERT_EQ_INT(i64VCr, pstW->stSum.i64CacheReadTokens);
  ASSERT_EQ_INT(i64VCc, pstW->stSum.i64CacheCreateTokens);
  ASSERT_EQ_INT(i64VReas, pstW->stSum.i64ReasoningTokens);
  ASSERT_TRUE(fabs(dVCost - pstW->stSum.dCostUsd) < 1e-4);
}

static int bf692_seed_1350_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  static const char *const s_apcVendors[3] = {"agy", "codex", "claude"};
  static const int64 s_ai64In[3] = {500, 200, 100};
  static const int64 s_ai64Reas[3] = {50, 150, 10};
  static const double s_adCost[3] = {0.03, 0.02, 0.01};
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;
  int i = 0;

  (void)pvUser;
  iRc = dm_db_exec(pstDb, "BEGIN IMMEDIATE;");
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO acct_usage(turn_id, turn_uid, proj_id, conv_id, bot_id, task_id, device_id, "
      "vendor, model, provider_id, input_tokens, output_tokens, cache_read_tokens, "
      "cache_creation_tokens, reasoning_tokens, cost_usd, ttft_ms, gen_ms, tps, data_source, "
      "created_ms) VALUES(?1, ?2, ?3, 1, 1, 0, 'local', ?4, 'm-bf692', 0, ?5, 40, 20, 10, ?6, "
      "?7, 100, 500, 20.0, 'acp', ?8);",
      &pstStmt);
  if (DM_OK != iRc)
  {
    (void)dm_db_exec(pstDb, "ROLLBACK;");
    return iRc;
  }
  for (i = 0; i < 1350; i++)
  {
    char acUid[48];
    int iV = i % 3;
    int64 i64Proj = (0 == (i % 2)) ? 1 : 2;
    int64 i64Ts = 0;
    if (i < 100)
    {
      i64Ts = 1797728400000LL + ((int64)i * 1000LL); /* 2026-12-20 01:00 UTC */
    }
    else if (i < 700)
    {
      i64Ts = 1797768000000LL + ((int64)(i - 100) * 1000LL); /* 2026-12-20 12:00 UTC */
    }
    else if (i < 950)
    {
      i64Ts = 1797681600000LL + ((int64)(i - 700) * 1000LL); /* 2026-12-19 12:00 UTC */
    }
    else if (i < 1150)
    {
      i64Ts = 1797336000000LL + ((int64)(i - 950) * 1000LL); /* 2026-12-15 12:00 UTC */
    }
    else
    {
      i64Ts = 1796040000000LL + ((int64)(i - 1150) * 1000LL); /* 2026-11-30 12:00 UTC */
    }
    (void)snprintf(acUid, sizeof(acUid), "bf692-turn-%d", i + 1);
    dm_db_reset(pstStmt);
    (void)dm_db_bind_int64(pstStmt, 1, (int64)(i + 1));
    (void)dm_db_bind_text(pstStmt, 2, acUid, -1);
    (void)dm_db_bind_int64(pstStmt, 3, i64Proj);
    (void)dm_db_bind_text(pstStmt, 4, s_apcVendors[iV], -1);
    (void)dm_db_bind_int64(pstStmt, 5, s_ai64In[iV]);
    (void)dm_db_bind_int64(pstStmt, 6, s_ai64Reas[iV]);
    (void)dm_db_bind_double(pstStmt, 7, s_adCost[iV]);
    (void)dm_db_bind_int64(pstStmt, 8, i64Ts);
    iRc = dm_db_step(pstStmt);
    if (DM_OK != iRc)
    {
      dm_db_finalize(pstStmt);
      (void)dm_db_exec(pstDb, "ROLLBACK;");
      return iRc;
    }
  }
  dm_db_finalize(pstStmt);
  return dm_db_exec(pstDb, "COMMIT;");
}

typedef struct bf692_idx_check
{
  int iPending;
  int iRc;
  bool_t bDowngradeToV1;
  int64 i64HasIdx;
  int64 i64MigVer;
} bf692_idx_check_st;

static int bf692_idx_check_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf692_idx_check_st *pstC = (bf692_idx_check_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if (DM_TRUE == pstC->bDowngradeToV1)
  {
    iRc = dm_db_exec(pstDb, "DROP INDEX IF EXISTS idx_acct_usage_time;"
                            "UPDATE dm_schema_version SET ver=1 WHERE mod='svc_catalog';");
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT COUNT(1) FROM sqlite_master WHERE type='index' "
                   "AND name='idx_acct_usage_time';",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    pstC->i64HasIdx = dm_db_col_int64(pstStmt, 0);
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  iRc = dm_db_prep(pstDb, "SELECT ver FROM dm_schema_version WHERE mod='svc_catalog';", &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    pstC->i64MigVer = dm_db_col_int64(pstStmt, 0);
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static void bf692_idx_check_done(dm_in int iRc, dm_io void *pvUser)
{
  bf692_idx_check_st *pstC = (bf692_idx_check_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending--;
}

static int bf692_seed_405_days_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;
  int i = 0;

  (void)pvUser;
  iRc = dm_db_exec(pstDb, "DELETE FROM acct_usage; BEGIN IMMEDIATE;");
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO acct_usage(turn_id, turn_uid, proj_id, conv_id, bot_id, task_id, device_id, "
      "vendor, model, provider_id, input_tokens, output_tokens, cache_read_tokens, "
      "cache_creation_tokens, reasoning_tokens, cost_usd, ttft_ms, gen_ms, tps, data_source, "
      "created_ms) VALUES(?1, ?2, 1, 1, 1, 0, 'local', 'agy', 'm-405', 0, 10, 5, 0, 0, 0, "
      "0.01, 10, 20, 10.0, 'acp', ?3);",
      &pstStmt);
  if (DM_OK != iRc)
  {
    (void)dm_db_exec(pstDb, "ROLLBACK;");
    return iRc;
  }
  for (i = 0; i < 405; i++)
  {
    char acUid[48];
    int64 i64Ts = 1797768000000LL - ((int64)i * 86400000LL);
    (void)snprintf(acUid, sizeof(acUid), "bf692-d405-%d", i);
    dm_db_reset(pstStmt);
    (void)dm_db_bind_int64(pstStmt, 1, (int64)(i + 1));
    (void)dm_db_bind_text(pstStmt, 2, acUid, -1);
    (void)dm_db_bind_int64(pstStmt, 3, i64Ts);
    iRc = dm_db_step(pstStmt);
    if (DM_OK != iRc)
    {
      dm_db_finalize(pstStmt);
      (void)dm_db_exec(pstDb, "ROLLBACK;");
      return iRc;
    }
  }
  dm_db_finalize(pstStmt);
  return dm_db_exec(pstDb, "COMMIT;");
}

static void test_bf692_usage_sql_daily_vendor_and_v2_migration(void)
{
  char acDir[512];
  char acDb[560];
  op_wait_st stOp;
  bf692_query_wait_st stW;
  bf692_idx_check_st stIdx;

  make_temp_dir("bf692", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/bf692.db", acDir);

  /* 1. Fresh DB init creates v2 idx_acct_usage_time */
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stIdx, 0, sizeof(stIdx));
  stIdx.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(bf692_idx_check_job, bf692_idx_check_done, &stIdx), DM_OK);
  wait_until_done(&stIdx.iPending);
  ASSERT_EQ_INT(stIdx.iRc, DM_OK);
  ASSERT_EQ_INT(stIdx.i64HasIdx, 1);
  ASSERT_EQ_INT(stIdx.i64MigVer, 2);

  /* 2. Seed 1,350 real multi-day/multi-vendor/multi-project rows */
  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(bf692_seed_1350_job, on_op_done, &stOp), DM_OK);
  wait_until_done(&stOp.iPending);
  ASSERT_EQ_INT(stOp.iRc, DM_OK);

  /* 3. 30d window (limit=500): turns capped at 500, summary/daily/vendor all 1,350 untruncated */
  bf692_query_sync(0, NULL, 1795219200000LL, 0, 500u, &stW);
  ASSERT_EQ_INT(stW.u32RowCount, 500);
  ASSERT_EQ_INT(stW.stSum.i64RowCount, 1350);
  ASSERT_EQ_INT(stW.u32DailyCount, 4);
  ASSERT_TRUE(0 == strcmp(stW.astDaily[0].acDate, "2026-11-30"));
  ASSERT_EQ_INT(stW.astDaily[0].i64Turns, 200);
  ASSERT_TRUE(0 == strcmp(stW.astDaily[1].acDate, "2026-12-15"));
  ASSERT_EQ_INT(stW.astDaily[1].i64Turns, 200);
  ASSERT_TRUE(0 == strcmp(stW.astDaily[2].acDate, "2026-12-19"));
  ASSERT_EQ_INT(stW.astDaily[2].i64Turns, 250);
  ASSERT_TRUE(0 == strcmp(stW.astDaily[3].acDate, "2026-12-20"));
  ASSERT_EQ_INT(stW.astDaily[3].i64Turns, 700);
  ASSERT_EQ_INT(stW.u32VendorCount, 3);
  ASSERT_TRUE(0 == strcmp(stW.astVendors[0].acVendor, "agy"));
  ASSERT_TRUE(0 == strcmp(stW.astVendors[1].acVendor, "codex"));
  ASSERT_TRUE(0 == strcmp(stW.astVendors[2].acVendor, "claude"));
  ASSERT_EQ_INT(stW.astVendors[0].i64Turns, 450);
  bf692_assert_buckets_match_sum(&stW);

  /* 4. 7d & 1d windows (limit=500) */
  bf692_query_sync(0, NULL, 1797206400000LL, 0, 500u, &stW);
  ASSERT_EQ_INT(stW.u32RowCount, 500);
  ASSERT_EQ_INT(stW.stSum.i64RowCount, 1150);
  ASSERT_EQ_INT(stW.u32DailyCount, 3);
  bf692_assert_buckets_match_sum(&stW);

  bf692_query_sync(0, NULL, 1797724800000LL, 0, 500u, &stW);
  ASSERT_EQ_INT(stW.u32RowCount, 500);
  ASSERT_EQ_INT(stW.stSum.i64RowCount, 700);
  ASSERT_EQ_INT(stW.u32DailyCount, 1);
  ASSERT_EQ_INT(stW.astDaily[0].i64Turns, 700);
  bf692_assert_buckets_match_sum(&stW);

  /* 5. Timezone offset: +480 keeps 100 01:00 UTC rows on 12-20; -480 shifts them to 12-19 */
  bf692_query_sync(0, NULL, 0, 480, 500u, &stW);
  ASSERT_EQ_INT(stW.astDaily[2].i64Turns, 250);
  ASSERT_EQ_INT(stW.astDaily[3].i64Turns, 700);
  bf692_assert_buckets_match_sum(&stW);

  bf692_query_sync(0, NULL, 0, -480, 500u, &stW);
  ASSERT_TRUE(0 == strcmp(stW.astDaily[2].acDate, "2026-12-19"));
  ASSERT_EQ_INT(stW.astDaily[2].i64Turns, 350);
  ASSERT_TRUE(0 == strcmp(stW.astDaily[3].acDate, "2026-12-20"));
  ASSERT_EQ_INT(stW.astDaily[3].i64Turns, 600);
  bf692_assert_buckets_match_sum(&stW);

  /* 6. proj_id=2 and vendor="codex" filters apply consistently across all aggregates */
  bf692_query_sync(2, NULL, 0, 0, 500u, &stW);
  ASSERT_EQ_INT(stW.stSum.i64RowCount, 675);
  ASSERT_EQ_INT(stW.u32RowCount, 500);
  bf692_assert_buckets_match_sum(&stW);

  bf692_query_sync(0, "codex", 0, 0, 500u, &stW);
  ASSERT_EQ_INT(stW.stSum.i64RowCount, 450);
  ASSERT_EQ_INT(stW.u32RowCount, 450);
  ASSERT_EQ_INT(stW.u32VendorCount, 1);
  ASSERT_TRUE(0 == strcmp(stW.astVendors[0].acVendor, "codex"));
  bf692_assert_buckets_match_sum(&stW);

  /* 7. >400 distinct days (405d): retains MOST RECENT 400 days including today in ASC order */
  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(bf692_seed_405_days_job, on_op_done, &stOp), DM_OK);
  wait_until_done(&stOp.iPending);
  ASSERT_EQ_INT(stOp.iRc, DM_OK);
  bf692_query_sync(0, NULL, 0, 0, 50u, &stW);
  ASSERT_EQ_INT(stW.u32DailyCount, BF_USAGE_DAILY_BUCKET_MAX);
  ASSERT_TRUE(0 == strcmp(stW.astDaily[BF_USAGE_DAILY_BUCKET_MAX - 1u].acDate, "2026-12-20"));
  ASSERT_TRUE(strcmp(stW.astDaily[0].acDate, stW.astDaily[BF_USAGE_DAILY_BUCKET_MAX - 1u].acDate) <
              0);

  /* 8. Simulate pre-populated v1 DB (ver=1, no idx_acct_usage_time) -> reopen upgrades v1->v2 */
  memset(&stIdx, 0, sizeof(stIdx));
  stIdx.iPending = 1;
  stIdx.bDowngradeToV1 = DM_TRUE;
  ASSERT_EQ_INT(dm_db_submit(bf692_idx_check_job, bf692_idx_check_done, &stIdx), DM_OK);
  wait_until_done(&stIdx.iPending);
  ASSERT_EQ_INT(stIdx.iRc, DM_OK);
  ASSERT_EQ_INT(stIdx.i64HasIdx, 0);
  ASSERT_EQ_INT(stIdx.i64MigVer, 1);

  bf_svc_usage_fini();
  dm_db_close();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stIdx, 0, sizeof(stIdx));
  stIdx.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(bf692_idx_check_job, bf692_idx_check_done, &stIdx), DM_OK);
  wait_until_done(&stIdx.iPending);
  ASSERT_EQ_INT(stIdx.iRc, DM_OK);
  ASSERT_EQ_INT(stIdx.i64HasIdx, 1);
  ASSERT_EQ_INT(stIdx.i64MigVer, 2);

  bf_svc_usage_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] BF-692 SQL daily_buckets + by_vendor + tz_offset_min + 405d cap + v1->v2 index\n");
}

static void test_bf693_param02_asset_rename_by_id(void)
{
  char acDir[512];
  char acDb[560];
  op_wait_st stW;
  asset_list_wait_st stListW;
  bf_acct_asset_in_st stIn;
  int64 i64Id1 = 0;
  int64 i64Id2 = 0;

  make_temp_dir("bf693_p02", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/bf693_p02.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 1. Insert MCP asset "old-name" */
  memset(&stIn, 0, sizeof(stIn));
  stIn.pcKind = "mcp";
  stIn.pcName = "old-name";
  stIn.pcSource = "custom";
  stIn.pcSpecJson = "{\"transport\":\"stdio\",\"command\":\"npx\"}";
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(acct_asset_upsert(&stIn, on_asset_id_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stW.iRc, DM_OK);
  i64Id1 = stW.i64ID;
  ASSERT_TRUE(i64Id1 > 0);

  /* 2. Rename in-place by i64ID -> must keep same ID and row count == 1 */
  stIn.i64ID = i64Id1;
  stIn.pcName = "new-name";
  stIn.pcSpecJson = "{\"transport\":\"stdio\",\"command\":\"uvx\"}";
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(acct_asset_upsert(&stIn, on_asset_id_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stW.iRc, DM_OK);
  ASSERT_EQ_INT(stW.i64ID, i64Id1);

  memset(&stListW, 0, sizeof(stListW));
  stListW.iPending = 1;
  ASSERT_EQ_INT(acct_asset_list(0, 0, on_asset_list_done, &stListW), DM_OK);
  wait_until_done(&stListW.iPending);
  ASSERT_EQ_INT(stListW.iRc, DM_OK);
  ASSERT_EQ_INT(stListW.u32Count, 1u);
  ASSERT_EQ_INT(stListW.stFirst.i64AssetID, i64Id1);
  ASSERT_TRUE(0 == strcmp(stListW.stFirst.acName, "new-name"));

  /* 3. Restart svc_usage -> verify persistence in SQLite */
  bf_svc_usage_fini();
  dm_db_close();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stListW, 0, sizeof(stListW));
  stListW.iPending = 1;
  ASSERT_EQ_INT(acct_asset_list(0, 0, on_asset_list_done, &stListW), DM_OK);
  wait_until_done(&stListW.iPending);
  ASSERT_EQ_INT(stListW.u32Count, 1u);
  ASSERT_EQ_INT(stListW.stFirst.i64AssetID, i64Id1);
  ASSERT_TRUE(0 == strcmp(stListW.stFirst.acName, "new-name"));

  /* 4. Insert second asset "other-name", then renaming id1 -> "other-name" must fail cleanly */
  stIn.i64ID = 0;
  stIn.pcName = "other-name";
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(acct_asset_upsert(&stIn, on_asset_id_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stW.iRc, DM_OK);
  i64Id2 = stW.i64ID;
  ASSERT_TRUE(i64Id2 > i64Id1);

  stIn.i64ID = i64Id1;
  stIn.pcName = "other-name";
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(acct_asset_upsert(&stIn, on_asset_id_done, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_TRUE(DM_OK != stW.iRc);

  memset(&stListW, 0, sizeof(stListW));
  stListW.iPending = 1;
  ASSERT_EQ_INT(acct_asset_list(0, 0, on_asset_list_done, &stListW), DM_OK);
  wait_until_done(&stListW.iPending);
  ASSERT_EQ_INT(stListW.u32Count, 2u);

  bf_svc_usage_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] BF-693 PARAM-02 acct_asset_upsert rename-by-id & conflict guard\n");
}

static bool_t bf741_env_contains(char *const *ppcEnv, const char *pcExact)
{
  size_t uI = 0u;
  if ((NULL == ppcEnv) || (NULL == pcExact))
  {
    return DM_FALSE;
  }
  for (uI = 0u; NULL != ppcEnv[uI]; uI++)
  {
    if (0 == strcmp(ppcEnv[uI], pcExact))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf741_env_has_prefix(char *const *ppcEnv, const char *pcPrefix)
{
  size_t uLen = (NULL != pcPrefix) ? strlen(pcPrefix) : 0u;
  size_t uI = 0u;
  if ((NULL == ppcEnv) || (0u == uLen))
  {
    return DM_FALSE;
  }
  for (uI = 0u; NULL != ppcEnv[uI]; uI++)
  {
    if (0 == strncmp(ppcEnv[uI], pcPrefix, uLen))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void test_bf741_agy_quota_parse_paired_and_resilience(void)
{
  bf_quota_info_st stQ;

  /* (a) Real 2-pool agy usage --json: Gemini wins (5h 0.5223 w/ reset), all 4 buckets intact */
  {
    const char *pcLive2Pool = "{\"command\":{\"name\":\"usage\",\"data\":{\"groups\":["
                              "{\"name\":\"Gemini Models\",\"buckets\":["
                              "{\"window\":\"weekly\",\"remaining_fraction\":0.8781,\"reset_time\":"
                              "\"2026-12-30T00:15:38Z\"},"
                              "{\"window\":\"5h\",\"remaining_fraction\":0.5223,\"reset_time\":"
                              "\"2026-12-25T06:39:53Z\"}]},"
                              "{\"name\":\"Claude and GPT models\",\"buckets\":["
                              "{\"window\":\"weekly\",\"remaining_fraction\":1},"
                              "{\"window\":\"5h\",\"remaining_fraction\":1}]}]}}}";
    memset(&stQ, 0, sizeof(stQ));
    ASSERT_EQ_INT(usage_quota_parse_agy_json(pcLive2Pool, strlen(pcLive2Pool), &stQ), DM_OK);
    ASSERT_EQ_INT(stQ.u32BucketCount, 4);
    ASSERT_TRUE(0 == strcmp(stQ.astBuckets[0].acGroup, "Gemini Models"));
    ASSERT_TRUE(0 == strcmp(stQ.astBuckets[2].acGroup, "Claude and GPT models"));
    ASSERT_TRUE((stQ.dRemainingRatio > 0.522) && (stQ.dRemainingRatio < 0.523));
    ASSERT_EQ_INT(stQ.i64ResetMs, 1798180793000LL);
  }

  /* (b1) Cross-pool zero-mix: Gemini 5h=0.40(reset=0)+7d=0.80(reset=2000) vs Claude 5h=0.70(1000)
   */
  {
    const char *pcCrossSame =
        "{\"groups\":["
        "{\"name\":\"Claude and GPT models\",\"buckets\":["
        "{\"window\":\"5h\",\"remaining_fraction\":0.70,\"reset_ms\":1799000001000}]},"
        "{\"name\":\"Gemini Models\",\"buckets\":["
        "{\"window\":\"5h\",\"remaining_fraction\":0.40},"
        "{\"window\":\"weekly\",\"remaining_fraction\":0.80,\"reset_ms\":1799000002000}]}]}";
    memset(&stQ, 0, sizeof(stQ));
    ASSERT_EQ_INT(usage_quota_parse_agy_json(pcCrossSame, strlen(pcCrossSame), &stQ), DM_OK);
    ASSERT_TRUE((stQ.dRemainingRatio > 0.399) && (stQ.dRemainingRatio < 0.401));
    ASSERT_EQ_INT(stQ.i64ResetMs, 1799000002000LL);
  }

  /* (b2) Cross-pool zero-mix: Gemini 5h=0.40(reset=0) alone vs Claude 5h=0.70(1000) -> reset=0 */
  {
    const char *pcCrossNone =
        "{\"groups\":["
        "{\"name\":\"Claude and GPT models\",\"buckets\":["
        "{\"window\":\"5h\",\"remaining_fraction\":0.70,\"reset_ms\":1799000001000}]},"
        "{\"name\":\"Gemini Models\",\"buckets\":["
        "{\"window\":\"5h\",\"remaining_fraction\":0.40}]}]}";
    memset(&stQ, 0, sizeof(stQ));
    ASSERT_EQ_INT(usage_quota_parse_agy_json(pcCrossNone, strlen(pcCrossNone), &stQ), DM_OK);
    ASSERT_TRUE((stQ.dRemainingRatio > 0.399) && (stQ.dRemainingRatio < 0.401));
    ASSERT_EQ_INT(stQ.i64ResetMs, 0LL);
  }

  /* (c) Equal-ratio tie-break prefers Gemini pool + its own reset over earlier Claude reset */
  {
    const char *pcTie =
        "{\"groups\":["
        "{\"name\":\"Claude and GPT models\",\"buckets\":["
        "{\"window\":\"5h\",\"remaining_fraction\":0.50,\"reset_ms\":1799000001000}]},"
        "{\"name\":\"Gemini Models\",\"buckets\":["
        "{\"window\":\"5h\",\"remaining_fraction\":0.50,\"reset_ms\":1799000002000}]}]}";
    memset(&stQ, 0, sizeof(stQ));
    ASSERT_EQ_INT(usage_quota_parse_agy_json(pcTie, strlen(pcTie), &stQ), DM_OK);
    ASSERT_TRUE((stQ.dRemainingRatio > 0.499) && (stQ.dRemainingRatio < 0.501));
    ASSERT_EQ_INT(stQ.i64ResetMs, 1799000002000LL);
  }

  /* (d) Missing remaining_fraction on bucket[0] uses continue so bucket[1] is still parsed */
  /* (e) Group fallback chain model/title avoids "Antigravity" default */
  {
    const char *pcResilient =
        "{\"data\":{\"groups\":["
        "{\"model\":\"Gemini Pro Pool\",\"buckets\":["
        "{\"window\":\"5h\",\"reset_ms\":1799000001000},"
        "{\"window\":\"weekly\",\"remaining_fraction\":0.65,\"reset_ms\":1799000003000}]},"
        "{\"title\":\"Claude Pool\",\"buckets\":["
        "{\"window\":\"5h\",\"remaining_ratio\":0.90,\"reset_ms\":1799000004000}]}]}}";
    memset(&stQ, 0, sizeof(stQ));
    ASSERT_EQ_INT(usage_quota_parse_agy_json(pcResilient, strlen(pcResilient), &stQ), DM_OK);
    ASSERT_EQ_INT(stQ.u32BucketCount, 2);
    ASSERT_TRUE(0 == strcmp(stQ.astBuckets[0].acGroup, "Gemini Pro Pool"));
    ASSERT_TRUE(0 == strcmp(stQ.astBuckets[0].acWindow, "7d"));
    ASSERT_TRUE((stQ.astBuckets[0].dRemainingRatio > 0.649) &&
                (stQ.astBuckets[0].dRemainingRatio < 0.651));
    ASSERT_TRUE(0 == strcmp(stQ.astBuckets[1].acGroup, "Claude Pool"));
    ASSERT_EQ_INT(stQ.i64ResetMs, 1799000003000LL);
  }
  printf("[PASS] BF-741 AGY quota paired-pool reset, continue & model/title fallback\n");
}

static void test_bf741_agy_quota_swr_stale_and_probe_env(void)
{
  char acOrigAppData[600];
  size_t uLen = sizeof(acOrigAppData);
  bool_t bHadAppData =
      (0 == dm_os_getenv("ANTIGRAVITY_APP_DATA_DIR", acOrigAppData, &uLen)) ? DM_TRUE : DM_FALSE;
  char **ppcEnv = NULL;

  /* (g) ANTIGRAVITY_APP_DATA_DIR pass-through (agy only) + CR/LF rejection */
  ASSERT_EQ_INT(dm_os_setenv("ANTIGRAVITY_APP_DATA_DIR", "/tmp/bf741_agy_profile"), 0);
  ppcEnv = quota__build_probe_env(NULL, DM_TRUE);
  ASSERT_TRUE(NULL != ppcEnv);
  ASSERT_EQ_INT(bf741_env_contains(ppcEnv, "ANTIGRAVITY_APP_DATA_DIR=/tmp/bf741_agy_profile"),
                DM_TRUE);
  proc_env_free(ppcEnv);

  ppcEnv = quota__build_probe_env(NULL, DM_FALSE);
  ASSERT_TRUE(NULL != ppcEnv);
  ASSERT_EQ_INT(bf741_env_has_prefix(ppcEnv, "ANTIGRAVITY_APP_DATA_DIR="), DM_FALSE);
  proc_env_free(ppcEnv);

  ASSERT_EQ_INT(dm_os_setenv("ANTIGRAVITY_APP_DATA_DIR", "/tmp/bad\nINJECT=1"), 0);
  ppcEnv = quota__build_probe_env(NULL, DM_TRUE);
  ASSERT_TRUE(NULL != ppcEnv);
  ASSERT_EQ_INT(bf741_env_has_prefix(ppcEnv, "ANTIGRAVITY_APP_DATA_DIR="), DM_FALSE);
  proc_env_free(ppcEnv);

  if (DM_TRUE == bHadAppData)
  {
    (void)dm_os_setenv("ANTIGRAVITY_APP_DATA_DIR", acOrigAppData);
  }
  else
  {
    (void)dm_os_unsetenv("ANTIGRAVITY_APP_DATA_DIR");
  }

#ifndef _WIN32
  /* (f) BF-866 pure 0ms usage_quota_peek_cache: fresh -> exact/bStale=0, 0 auto-kick */
  {
    char acDir[512];
    char acDb[576];
    char acBinDir[576];
    char acAgyBin[640];
    char *pcOrigPath = (char *)dm_calloc_tag(1u, 32768u, DM_MEM_TAG_SCENARIO);
    size_t uPathLen = 32768u;
    bool_t bHadPath = DM_FALSE;
    op_wait_st stOp;
    quota_wait_st stQw;
    bf_quota_info_st stPeek;
    const char *pcMockAgy = "#!/bin/sh\n"
                            "if [ \"$1\" = \"usage\" ]; then\n"
                            "  printf '{\"command\":{\"data\":{\"groups\":["
                            "{\"name\":\"Gemini Models\",\"buckets\":["
                            "{\"window\":\"5h\",\"remaining_fraction\":0.5223,\"reset_time\":"
                            "\"2026-12-25T06:39:53Z\"}]}"
                            "]}}}\\n'\n"
                            "  exit 0\n"
                            "fi\n"
                            "echo 'agy 1.0.0'\n";

    ASSERT_TRUE(NULL != pcOrigPath);
    if (0 == dm_os_getenv("PATH", pcOrigPath, &uPathLen))
    {
      bHadPath = DM_TRUE;
    }
    make_temp_dir("bf741_swr", acDir, sizeof(acDir));
    (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);
    (void)snprintf(acBinDir, sizeof(acBinDir), "%s/bin", acDir);
    (void)snprintf(acAgyBin, sizeof(acAgyBin), "%s/agy", acBinDir);
    ASSERT_EQ_INT(dm_fs_mkdir_p(acBinDir, 0755), DM_OK);
    ASSERT_EQ_INT(dm_fs_write_atomic(acAgyBin, pcMockAgy, strlen(pcMockAgy), 0755), DM_OK);
    ASSERT_EQ_INT(dm_os_setenv("PATH", acBinDir), 0);

    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
    ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
    dm_set_init_phase(DM_FALSE);

    memset(&stOp, 0, sizeof(stOp));
    stOp.iPending = 1;
    ASSERT_EQ_INT(catalog_probe_local_clis_ex(DM_TRUE, on_op_done, &stOp), DM_OK);
    wait_until_done(&stOp.iPending);
    ASSERT_EQ_INT(stOp.iRc, DM_OK);

    memset(&stQw, 0, sizeof(stQw));
    stQw.iPending = 1;
    ASSERT_EQ_INT(usage_quota_get("agy", DM_TRUE, on_quota_done, &stQw), DM_OK);
    wait_until_done(&stQw.iPending);
    ASSERT_EQ_INT(stQw.iRc, DM_OK);
    ASSERT_EQ_INT(stQw.stQuota.bValid, DM_TRUE);

    memset(&stPeek, 0, sizeof(stPeek));
    ASSERT_EQ_INT(usage_quota_peek_cache("agy", &stPeek), DM_OK);
    ASSERT_EQ_INT(stPeek.bValid, DM_TRUE);
    ASSERT_EQ_INT(stPeek.bStale, DM_FALSE);
    ASSERT_EQ_INT(stPeek.bInFlight, DM_FALSE);
    ASSERT_TRUE(0 == strcmp(stPeek.acDataSource, "exact"));

    /* BF-866: non-force get & peek_cache MUST stay pure read-only (0 background kick, exact intact)
     */
    memset(&stQw, 0, sizeof(stQw));
    stQw.iPending = 1;
    ASSERT_EQ_INT(usage_quota_get("agy", DM_FALSE, on_quota_done, &stQw), DM_OK);
    ASSERT_EQ_INT(stQw.iPending, 0);
    ASSERT_EQ_INT(stQw.iRc, DM_OK);
    ASSERT_EQ_INT(stQw.stQuota.bValid, DM_TRUE);
    ASSERT_EQ_INT(stQw.stQuota.bStale, DM_FALSE);
    ASSERT_EQ_INT(stQw.stQuota.bInFlight, DM_FALSE);
    ASSERT_TRUE(0 == strcmp(stQw.stQuota.acDataSource, "exact"));

    bf_svc_usage_fini();
    dm_db_close();
    if (DM_TRUE == bHadPath)
    {
      (void)dm_os_setenv("PATH", pcOrigPath);
    }
    dm_free_tag(pcOrigPath);
    (void)dm_fs_rm_rf(acDir);
  }
#endif
  printf("[PASS] BF-741 AGY quota SWR stale=estimated & ANTIGRAVITY_APP_DATA_DIR env guard\n");
}

static void test_bf741_r2_parse_collisions_and_sparse(void)
{
  bf_quota_info_st stQ;

  /* P1.1 (i): distinct groups A(.2, no reset) + B(.8, reset=1799000001000) with missing labels */
  {
    const char *pcAnon = "{\"groups\":["
                         "{\"buckets\":[{\"window\":\"5h\",\"remaining_fraction\":0.2}]},"
                         "{\"buckets\":[{\"window\":\"5h\",\"remaining_fraction\":0.8,\"reset_ms\":"
                         "1799000001000}]}]}";
    memset(&stQ, 0, sizeof(stQ));
    ASSERT_EQ_INT(usage_quota_parse_agy_json(pcAnon, strlen(pcAnon), &stQ), DM_OK);
    ASSERT_TRUE((stQ.dRemainingRatio > 0.199) && (stQ.dRemainingRatio < 0.201));
    ASSERT_EQ_INT(stQ.i64ResetMs, 0LL);
  }

  /* P1.1 (ii): distinct groups with identical duplicate labels -> still 0 cross-pool reset leak */
  {
    const char *pcDup =
        "{\"groups\":["
        "{\"name\":\"Same Pool\",\"buckets\":[{\"window\":\"5h\",\"remaining_fraction\":0.2}]},"
        "{\"name\":\"Same Pool\",\"buckets\":[{\"window\":\"5h\",\"remaining_fraction\":0.8,"
        "\"reset_ms\":1799000001000}]}]}";
    memset(&stQ, 0, sizeof(stQ));
    ASSERT_EQ_INT(usage_quota_parse_agy_json(pcDup, strlen(pcDup), &stQ), DM_OK);
    ASSERT_TRUE((stQ.dRemainingRatio > 0.199) && (stQ.dRemainingRatio < 0.201));
    ASSERT_EQ_INT(stQ.i64ResetMs, 0LL);
  }

  /* P1.1 (iii): distinct labels sharing identical 63-byte prefix (acGroup[64] truncation!) */
  {
    const char *pcTrunc63 =
        "{\"groups\":["
        "{\"name\":\"123456789012345678901234567890123456789012345678901234567890123A\","
        "\"buckets\":[{\"window\":\"5h\",\"remaining_fraction\":0.2}]},"
        "{\"name\":\"123456789012345678901234567890123456789012345678901234567890123B\","
        "\"buckets\":[{\"window\":\"5h\",\"remaining_fraction\":0.8,\"reset_ms\":1799000001000}]}]"
        "}";
    memset(&stQ, 0, sizeof(stQ));
    ASSERT_EQ_INT(usage_quota_parse_agy_json(pcTrunc63, strlen(pcTrunc63), &stQ), DM_OK);
    ASSERT_TRUE((stQ.dRemainingRatio > 0.199) && (stQ.dRemainingRatio < 0.201));
    ASSERT_EQ_INT(stQ.i64ResetMs, 0LL);
  }

  /* P2.1: anonymous group[0] with sparse buckets: [{}, {remaining_fraction:0.8,...}] -> DM_OK */
  {
    const char *pcSparse = "{\"groups\":[{\"buckets\":[{},"
                           "{\"window\":\"5h\",\"remaining_fraction\":0.8,\"reset_time\":\"2026-12-"
                           "25T06:39:53Z\"}]}]}";
    memset(&stQ, 0, sizeof(stQ));
    ASSERT_EQ_INT(usage_quota_parse_agy_json(pcSparse, strlen(pcSparse), &stQ), DM_OK);
    ASSERT_EQ_INT(stQ.u32BucketCount, 1);
    ASSERT_TRUE(0 == strcmp(stQ.astBuckets[0].acGroup, "Antigravity"));
    ASSERT_TRUE((stQ.dRemainingRatio > 0.799) && (stQ.dRemainingRatio < 0.801));
    ASSERT_EQ_INT(stQ.i64ResetMs, 1798180793000LL);
  }
  printf("[PASS] BF-741 R2 grp-idx collision isolation & anonymous sparse root\n");
}

static void test_bf741_r2_vendor_swr_parity(void)
{
#ifndef _WIN32
  /* P1.2 + P2.2: dirty AGY -> estimated on BOTH peek & non-force get; dirty Codex -> exact */
  char acDir[512];
  char acDb[576];
  char acBinDir[576];
  char acAgyBin[640];
  char acCodexBin[640];
  char *pcOrigPath = (char *)dm_calloc_tag(1u, 32768u, DM_MEM_TAG_SCENARIO);
  size_t uPathLen = 32768u;
  bool_t bHadPath = DM_FALSE;
  op_wait_st stOp;
  quota_wait_st stQw;
  bf_quota_info_st stPeek;
  const char *pcMockAgy = "#!/bin/sh\n"
                          "if [ \"$1\" = \"usage\" ]; then\n"
                          "  printf '{\"groups\":[{\"name\":\"Gemini Models\",\"buckets\":["
                          "{\"window\":\"5h\",\"remaining_fraction\":0.52,\"reset_time\":\"2026-12-"
                          "25T06:39:53Z\"}]}]}\\n'\n"
                          "  exit 0\n"
                          "fi\n"
                          "echo 'agy 1.0.0'\n";
  const char *pcMockCodex =
      "#!/bin/sh\n"
      "if [ \"$1\" = \"app-server\" ]; then\n"
      "  while IFS= read -r line; do\n"
      "    case \"$line\" in\n"
      "      *initialize*) printf '{\"id\":1,\"result\":{\"userAgent\":\"m\"}}\\n' ;;\n"
      "      *account/rateLimits/read*) printf '{\"id\":2,\"result\":{\"rateLimits\":{"
      "\"planType\":\"pro\",\"primary\":{\"usedPercent\":20,\"windowDurationMins\":300,"
      "\"resetsAt\":1796603600}}}}\\n'; exit 0 ;;\n"
      "    esac\n"
      "  done\n"
      "  exit 0\n"
      "fi\n"
      "echo 'codex 1.0.0'\n";

  ASSERT_TRUE(NULL != pcOrigPath);
  if (0 == dm_os_getenv("PATH", pcOrigPath, &uPathLen))
  {
    bHadPath = DM_TRUE;
  }
  make_temp_dir("bf741_r2_swr", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);
  (void)snprintf(acBinDir, sizeof(acBinDir), "%s/bin", acDir);
  (void)snprintf(acAgyBin, sizeof(acAgyBin), "%s/agy", acBinDir);
  (void)snprintf(acCodexBin, sizeof(acCodexBin), "%s/codex", acBinDir);
  ASSERT_EQ_INT(dm_fs_mkdir_p(acBinDir, 0755), DM_OK);
  ASSERT_EQ_INT(dm_fs_write_atomic(acAgyBin, pcMockAgy, strlen(pcMockAgy), 0755), DM_OK);
  ASSERT_EQ_INT(dm_fs_write_atomic(acCodexBin, pcMockCodex, strlen(pcMockCodex), 0755), DM_OK);
  ASSERT_EQ_INT(dm_os_setenv("PATH", acBinDir), 0);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stOp, 0, sizeof(stOp));
  stOp.iPending = 1;
  ASSERT_EQ_INT(catalog_probe_local_clis_ex(DM_TRUE, on_op_done, &stOp), DM_OK);
  wait_until_done(&stOp.iPending);

  /* Warm both AGY & Codex */
  memset(&stQw, 0, sizeof(stQw));
  stQw.iPending = 1;
  ASSERT_EQ_INT(usage_quota_get("agy", DM_TRUE, on_quota_done, &stQw), DM_OK);
  wait_until_done(&stQw.iPending);
  ASSERT_EQ_INT(stQw.stQuota.bValid, DM_TRUE);

  memset(&stQw, 0, sizeof(stQw));
  stQw.iPending = 1;
  ASSERT_EQ_INT(usage_quota_get("codex", DM_TRUE, on_quota_done, &stQw), DM_OK);
  wait_until_done(&stQw.iPending);
  ASSERT_EQ_INT(stQw.stQuota.bValid, DM_TRUE);

  /* BF-866: non-force get & peek_cache MUST be pure read-only cache peek (0 SWR auto-kick) */
  memset(&stQw, 0, sizeof(stQw));
  stQw.iPending = 1;
  ASSERT_EQ_INT(usage_quota_get("agy", DM_FALSE, on_quota_done, &stQw), DM_OK);
  ASSERT_EQ_INT(stQw.iPending, 0);
  ASSERT_EQ_INT(stQw.stQuota.bValid, DM_TRUE);
  ASSERT_EQ_INT(stQw.stQuota.bStale, DM_FALSE);
  ASSERT_EQ_INT(stQw.stQuota.bInFlight, DM_FALSE);
  ASSERT_TRUE(0 == strcmp(stQw.stQuota.acDataSource, "exact"));

  memset(&stPeek, 0, sizeof(stPeek));
  ASSERT_EQ_INT(usage_quota_peek_cache("agy", &stPeek), DM_OK);
  ASSERT_EQ_INT(stPeek.bValid, DM_TRUE);
  ASSERT_EQ_INT(stPeek.bStale, DM_FALSE);
  ASSERT_EQ_INT(stPeek.bInFlight, DM_FALSE);
  ASSERT_TRUE(0 == strcmp(stPeek.acDataSource, "exact"));

  memset(&stQw, 0, sizeof(stQw));
  stQw.iPending = 1;
  ASSERT_EQ_INT(usage_quota_get("codex", DM_FALSE, on_quota_done, &stQw), DM_OK);
  ASSERT_EQ_INT(stQw.iPending, 0);
  ASSERT_EQ_INT(stQw.stQuota.bValid, DM_TRUE);
  ASSERT_EQ_INT(stQw.stQuota.bStale, DM_FALSE);
  ASSERT_EQ_INT(stQw.stQuota.bInFlight, DM_FALSE);
  ASSERT_TRUE(0 == strcmp(stQw.stQuota.acDataSource, "exact"));

  memset(&stPeek, 0, sizeof(stPeek));
  ASSERT_EQ_INT(usage_quota_peek_cache("codex", &stPeek), DM_OK);
  ASSERT_EQ_INT(stPeek.bValid, DM_TRUE);
  ASSERT_EQ_INT(stPeek.bStale, DM_FALSE);
  ASSERT_EQ_INT(stPeek.bInFlight, DM_FALSE);
  ASSERT_TRUE(0 == strcmp(stPeek.acDataSource, "exact"));

  /* Manual force within 10s cooldown returns cached snapshot with bThrottled=DM_TRUE */
  memset(&stQw, 0, sizeof(stQw));
  stQw.iPending = 1;
  ASSERT_EQ_INT(usage_quota_get("agy", DM_TRUE, on_quota_done, &stQw), DM_OK);
  ASSERT_EQ_INT(stQw.iPending, 0);
  ASSERT_EQ_INT(stQw.stQuota.bThrottled, DM_TRUE);
  ASSERT_TRUE(stQw.stQuota.u32RetryAfterMs > 0u);

  memset(&stQw, 0, sizeof(stQw));
  stQw.iPending = 1;
  ASSERT_EQ_INT(usage_quota_get("codex", DM_TRUE, on_quota_done, &stQw), DM_OK);
  ASSERT_EQ_INT(stQw.iPending, 0);
  ASSERT_EQ_INT(stQw.stQuota.bThrottled, DM_TRUE);
  ASSERT_TRUE(stQw.stQuota.u32RetryAfterMs > 0u);

  bf_svc_usage_fini();
  dm_db_close();
  if (DM_TRUE == bHadPath)
  {
    (void)dm_os_setenv("PATH", pcOrigPath);
  }
  else
  {
    (void)dm_os_unsetenv("PATH");
  }
  dm_free_tag(pcOrigPath);
  (void)dm_fs_rm_rf(acDir);
#endif
  printf("[PASS] BF-741 R2 agy-only SWR stale=estimated parity (peek + non-force get)\n");
}

typedef struct bf780_probe_cb_ctx
{
  int *piDoneCount;
  int *piLastRc;
} bf780_probe_cb_ctx_st;

static void bf780__on_probe_updated(dm_io void *pvUser)
{
  int *piCalls = (int *)pvUser;
  if (NULL != piCalls)
  {
    (*piCalls)++;
  }
}

static void bf780__on_probe_done_free(dm_in int iRc, dm_io void *pvUser)
{
  bf780_probe_cb_ctx_st *pstCtx = (bf780_probe_cb_ctx_st *)pvUser;
  if (NULL != pstCtx)
  {
    if (NULL != pstCtx->piDoneCount)
    {
      (*pstCtx->piDoneCount)++;
    }
    if (NULL != pstCtx->piLastRc)
    {
      *pstCtx->piLastRc = iRc;
    }
    dm_free_tag(pstCtx);
  }
}

static void test_bf780_catalog_probe_abort_and_drain_on_shutdown(void)
{
  char acDir[512];
  char acDb[560];
  int iUpdatedCalls = 0;
  int iDoneCount = 0;
  int iLastRc = DM_OK;
  bf780_probe_cb_ctx_st *pstCtx = NULL;

  make_temp_dir("bf780_drain", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  catalog_probe_set_on_updated_hook(bf780__on_probe_updated, &iUpdatedCalls);

  /* 1) Queue fire-and-forget + callback probe, then immediately abort+drain */
  pstCtx = (bf780_probe_cb_ctx_st *)dm_calloc_tag(1u, sizeof(*pstCtx), DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != pstCtx);
  pstCtx->piDoneCount = &iDoneCount;
  pstCtx->piLastRc = &iLastRc;

  ASSERT_EQ_INT(catalog_probe_local_clis_ex(DM_TRUE, NULL, NULL), DM_OK);
  ASSERT_EQ_INT(catalog_probe_local_clis_ex(DM_TRUE, bf780__on_probe_done_free, pstCtx), DM_OK);

  catalog_probe_drain_shutdown();

  ASSERT_EQ_INT(iDoneCount, 1);
  ASSERT_EQ_INT(iLastRc, DM_IO);
  ASSERT_EQ_INT(iUpdatedCalls, 0);

  /* 2) New probes queued while shutdown abort is active must fail fast with DM_IO */
  ASSERT_EQ_INT(catalog_probe_local_clis_ex(DM_TRUE, NULL, NULL), DM_IO);

  /* 3) bf_svc_usage_fini() resets abort=0 via cat__probe_reset(); re-init allows probes again */
  catalog_probe_set_on_updated_hook(NULL, NULL);
  bf_svc_usage_fini();

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 4) Fire-and-forget probe followed directly by bf_svc_usage_fini() drains cleanly (0B leak) */
  ASSERT_EQ_INT(catalog_probe_local_clis_ex(DM_TRUE, NULL, NULL), DM_OK);
  bf_svc_usage_fini();

  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] BF-780 catalog_probe_abort_and_drain_on_shutdown (0B leak)\n");
}

int main(int argc, char **argv)
{
  const char *pcCase = NULL;
  int i = 0;

  for (i = 1; i < argc; i++)
  {
    if (0 == strncmp(argv[i], "--case=", 7u))
    {
      pcCase = argv[i] + 7u;
    }
  }

  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  if ((NULL == pcCase) || (0 == strcmp(pcCase, "codex_63_turns_no_inflation")))
  {
    test_tc_svc_021_codex_63_turns();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "dedup_and_budget_block")))
  {
    test_tc_svc_022_dedup_and_budget();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "catalog_and_asset_delete")))
  {
    test_tc_svc_023_catalog_provider_and_asset();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "sanitize_nan_neg")))
  {
    test_tc_svc_034_sanitize_and_probe();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "provider_list_activate")))
  {
    test_tc_svc_035_provider_list_and_activate();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "p3_wave1_quota_turns_override")))
  {
    test_p3_wave1_quota_turns_and_cli_override();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "p3_wave3_gemini_probe_quota_swr")))
  {
    test_p3_wave3_gemini_probe_and_quota_swr();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf483_bf495")))
  {
    test_bf483_hidden_models_and_bf495_global_mcp();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf525_assets")))
  {
    test_bf525_catalog_assets_filter_and_legacy_snap();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "w7_usage_no_cache_inflate")))
  {
    test_tc_w7_575_l1_19_usage_no_double_sub_and_budget_excl_cache();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf609_win_shim_cmd_priority")))
  {
    test_bf609_win_shim_cmd_priority();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf692_usage_sql_agg")))
  {
    test_bf692_usage_sql_daily_vendor_and_v2_migration();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf693_param02_asset_rename")))
  {
    test_bf693_param02_asset_rename_by_id();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf741_agy_quota_be")))
  {
    test_bf741_agy_quota_parse_paired_and_resilience();
    test_bf741_agy_quota_swr_stale_and_probe_env();
    test_bf741_r2_parse_collisions_and_sparse();
    test_bf741_r2_vendor_swr_parity();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf780_probe_drain")))
  {
    test_bf780_catalog_probe_abort_and_drain_on_shutdown();
  }

  (void)dm_loop_close(dm_default_loop());
  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leaked: %zu bytes\n", dm_mem_leaked_bytes());
    return 1;
  }
  printf("[OK] test_svc_catalog all passed (leaked_bytes=0)\n");
  return 0;
}
