/**
 ******************************************************************************
 * @file    bf_svc_usage.c
 * @brief   M6 用量统计与预算熔断核心实现（5 张 acct_* 独占表迁移、128 槽 LRU 水位线差分、
 *          缓存命中扣重根治 63 倍虚高、DB changes()==1 严格幂等预算累加与日/月周期过滤）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.usage"

#include "bf_svc_usage_priv.h"
#include "../sched/bf_svc_sched.h"

#include <dm.h>
#include <dm/db.h>
#include "common/bf_dfx_log.h"
#include <dm/mem.h>

#include <math.h>
#include <stdio.h>
#include <string.h>

#define BF_USAGE_WATERMARK_MAX 128u
#define BF_USAGE_DEDUP_MAX 512u
#define BF_USAGE_COOLDOWN_MAX 64u
#define BF_USAGE_UID_CAP 128u
#define BF_USAGE_KEY_CAP 128u

typedef struct bf_usage_wm_slot
{
  bool_t bUsed;
  char acSessionKey[BF_USAGE_KEY_CAP];
  bf_usage_tokens_st stPrevRaw;
  uint64 u64Tick;
} bf_usage_wm_slot_st;

typedef struct bf_usage_cd_slot
{
  bool_t bUsed;
  char acKey[96];
  int64 i64ExpireMs;
} bf_usage_cd_slot_st;

typedef struct bf_usage_mgr
{
  bool_t bInited;
  bf_svc_usage_hooks_st stHooks;
  bf_usage_cooldown_active_fn pfCdActive;
  bf_usage_cooldown_mark_fn pfCdMark;
  void *pvCdUser;
  uint64 u64WmTick;
  bf_usage_wm_slot_st astWatermarks[BF_USAGE_WATERMARK_MAX];
  char aacDedupUids[BF_USAGE_DEDUP_MAX][BF_USAGE_UID_CAP];
  uint32 u32DedupHead;
  uint32 u32DedupCount;
  bf_usage_budget_slot_st astBudgets[BF_USAGE_BUDGET_MAX];
  bf_usage_cd_slot_st astCooldowns[BF_USAGE_COOLDOWN_MAX];
} bf_usage_mgr_st;

static bf_usage_mgr_st g_stUsageMgr;

/* ======================== 5 张独占表 DDL（03 册 §3.1） ======================== */

static const char *const g_apcUsageMigSqls[] = {
    "CREATE TABLE IF NOT EXISTS acct_provider ("
    "  id             INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  vendor         TEXT    NOT NULL,"
    "  name           TEXT    NOT NULL,"
    "  auth_kind      TEXT    NOT NULL DEFAULT 'oauth',"
    "  base_url       TEXT    NOT NULL DEFAULT '',"
    "  default_model  TEXT    NOT NULL DEFAULT '',"
    "  secret_ref     TEXT    NOT NULL DEFAULT '',"
    "  extra_json     TEXT    NOT NULL DEFAULT '{}',"
    "  is_active      INTEGER NOT NULL DEFAULT 0,"
    "  updated_ms     INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_acct_provider_vendor"
    "  ON acct_provider (vendor, is_active DESC);"
    "CREATE TABLE IF NOT EXISTS acct_usage ("
    "  id                     INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  turn_id                INTEGER NOT NULL DEFAULT 0,"
    "  turn_uid               TEXT    NOT NULL UNIQUE,"
    "  proj_id                INTEGER NOT NULL DEFAULT 0,"
    "  conv_id                INTEGER NOT NULL DEFAULT 0,"
    "  bot_id                 INTEGER NOT NULL DEFAULT 0,"
    "  task_id                INTEGER NOT NULL DEFAULT 0,"
    "  device_id              TEXT    NOT NULL DEFAULT 'local',"
    "  vendor                 TEXT    NOT NULL DEFAULT '',"
    "  model                  TEXT    NOT NULL DEFAULT '',"
    "  provider_id            INTEGER NOT NULL DEFAULT 0,"
    "  input_tokens           INTEGER NOT NULL DEFAULT 0,"
    "  output_tokens          INTEGER NOT NULL DEFAULT 0,"
    "  cache_read_tokens      INTEGER NOT NULL DEFAULT 0,"
    "  cache_creation_tokens  INTEGER NOT NULL DEFAULT 0,"
    "  reasoning_tokens       INTEGER NOT NULL DEFAULT 0,"
    "  cost_usd               REAL    NOT NULL DEFAULT 0.0,"
    "  ttft_ms                INTEGER NOT NULL DEFAULT 0,"
    "  gen_ms                 INTEGER NOT NULL DEFAULT 0,"
    "  tps                    REAL    NOT NULL DEFAULT 0.0,"
    "  data_source            TEXT    NOT NULL DEFAULT 'acp',"
    "  created_ms             INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_acct_usage_proj_time"
    "  ON acct_usage (proj_id, created_ms DESC);"
    "CREATE INDEX IF NOT EXISTS idx_acct_usage_vendor_time"
    "  ON acct_usage (vendor, created_ms DESC);"
    "CREATE TABLE IF NOT EXISTS acct_budget ("
    "  id           INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  scope_type   TEXT    NOT NULL,"
    "  scope_id     INTEGER NOT NULL DEFAULT 0,"
    "  period       TEXT    NOT NULL DEFAULT 'monthly',"
    "  warn_usd     REAL    NOT NULL DEFAULT 0.0,"
    "  block_usd    REAL    NOT NULL DEFAULT 0.0,"
    "  warn_tokens  INTEGER NOT NULL DEFAULT 0,"
    "  enabled      INTEGER NOT NULL DEFAULT 1,"
    "  updated_ms   INTEGER NOT NULL,"
    "  UNIQUE (scope_type, scope_id, period)"
    ");"
    "CREATE TABLE IF NOT EXISTS acct_asset ("
    "  id           INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  kind         TEXT    NOT NULL,"
    "  name         TEXT    NOT NULL,"
    "  source       TEXT    NOT NULL DEFAULT 'custom',"
    "  spec_json    TEXT    NOT NULL DEFAULT '{}',"
    "  updated_ms   INTEGER NOT NULL,"
    "  UNIQUE (kind, name)"
    ");"
    "CREATE TABLE IF NOT EXISTS acct_asset_assign ("
    "  proj_id      INTEGER NOT NULL,"
    "  bot_id       INTEGER NOT NULL DEFAULT 0,"
    "  asset_id     INTEGER NOT NULL,"
    "  enabled      INTEGER NOT NULL DEFAULT 1,"
    "  updated_ms   INTEGER NOT NULL,"
    "  PRIMARY KEY (proj_id, bot_id, asset_id),"
    "  FOREIGN KEY (asset_id) REFERENCES acct_asset(id) ON DELETE CASCADE"
    ");",
    "CREATE INDEX IF NOT EXISTS idx_acct_usage_time ON acct_usage (created_ms DESC);"};

/* ======================== 内部通用工具 ======================== */

const bf_svc_usage_hooks_st *usage__hooks_get(void)
{
  return &g_stUsageMgr.stHooks;
}

bool_t usage__is_inited(void)
{
  return g_stUsageMgr.bInited;
}

void usage__budgets_replace_mem(dm_in const bf_usage_budget_slot_st *pastSlots,
                                dm_in uint32 u32Count)
{
  uint32 u32N = (u32Count <= BF_USAGE_BUDGET_MAX) ? u32Count : BF_USAGE_BUDGET_MAX;

  memset(g_stUsageMgr.astBudgets, 0, sizeof(g_stUsageMgr.astBudgets));
  if ((NULL != pastSlots) && (u32N > 0u))
  {
    memcpy(g_stUsageMgr.astBudgets, pastSlots, u32N * sizeof(bf_usage_budget_slot_st));
  }
}

int64 usage__clamp_nonneg(dm_in int64 i64Val)
{
  return (i64Val > 0) ? i64Val : 0;
}

double usage__clamp_usd(dm_in double dVal)
{
  if ((!isfinite(dVal)) || (dVal < 0.0))
  {
    return 0.0;
  }
  return dVal;
}

/* ======================== 冷却表辅助 ======================== */

static bool_t usage__cd_active(dm_in const char *pcKey, dm_in int64 i64NowMs)
{
  uint32 u32I = 0u;

  if (NULL != g_stUsageMgr.pfCdActive)
  {
    return g_stUsageMgr.pfCdActive(pcKey, i64NowMs, g_stUsageMgr.pvCdUser);
  }
  for (u32I = 0u; u32I < BF_USAGE_COOLDOWN_MAX; u32I++)
  {
    const bf_usage_cd_slot_st *pstC = &g_stUsageMgr.astCooldowns[u32I];
    if ((DM_TRUE == pstC->bUsed) && (0 == strcmp(pstC->acKey, pcKey)))
    {
      return (i64NowMs < pstC->i64ExpireMs) ? DM_TRUE : DM_FALSE;
    }
  }
  return DM_FALSE;
}

static void usage__cd_mark(dm_in const char *pcKey, dm_in int64 i64NowMs, dm_in int64 i64DurMs)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;

  if (NULL != g_stUsageMgr.pfCdMark)
  {
    (void)g_stUsageMgr.pfCdMark(pcKey, i64NowMs, i64DurMs, g_stUsageMgr.pvCdUser);
    return;
  }
  for (u32I = 0u; u32I < BF_USAGE_COOLDOWN_MAX; u32I++)
  {
    bf_usage_cd_slot_st *pstC = &g_stUsageMgr.astCooldowns[u32I];
    if ((DM_TRUE == pstC->bUsed) && (0 == strcmp(pstC->acKey, pcKey)))
    {
      pstC->i64ExpireMs = i64NowMs + i64DurMs;
      return;
    }
    if ((DM_FALSE == pstC->bUsed) && (i32Free < 0))
    {
      i32Free = (int32)u32I;
    }
  }
  if (i32Free >= 0)
  {
    bf_usage_cd_slot_st *pstC = &g_stUsageMgr.astCooldowns[i32Free];
    pstC->bUsed = DM_TRUE;
    bf_str_copy(pstC->acKey, sizeof(pstC->acKey), pcKey);
    pstC->i64ExpireMs = i64NowMs + i64DurMs;
  }
}

/* ======================== 预算缓存与周期汇总查询 ======================== */

static bf_usage_budget_slot_st *
usage__budget_cache_upsert(dm_in const bf_usage_budget_cfg_st *pstCfg)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;
  const char *pcPeriod =
      ((NULL != pstCfg->pcPeriod) && ('\0' != pstCfg->pcPeriod[0])) ? pstCfg->pcPeriod : "monthly";

  for (u32I = 0u; u32I < BF_USAGE_BUDGET_MAX; u32I++)
  {
    bf_usage_budget_slot_st *pstB = &g_stUsageMgr.astBudgets[u32I];
    if (DM_TRUE == pstB->bUsed)
    {
      if ((0 == strcmp(pstB->acScopeType, pstCfg->pcScopeType)) &&
          (pstB->i64ScopeID == pstCfg->i64ScopeID) && (0 == strcmp(pstB->acPeriod, pcPeriod)))
      {
        pstB->dWarnUsd = usage__clamp_usd(pstCfg->dWarnUsd);
        pstB->dBlockUsd = usage__clamp_usd(pstCfg->dBlockUsd);
        pstB->i64WarnTokens = usage__clamp_nonneg(pstCfg->i64WarnTokens);
        pstB->bEnabled = pstCfg->bEnabled;
        return pstB;
      }
    }
    else if (i32Free < 0)
    {
      i32Free = (int32)u32I;
    }
  }
  if (i32Free < 0)
  {
    return NULL;
  }
  {
    bf_usage_budget_slot_st *pstB = &g_stUsageMgr.astBudgets[i32Free];
    memset(pstB, 0, sizeof(*pstB));
    pstB->bUsed = DM_TRUE;
    bf_str_copy(pstB->acScopeType, sizeof(pstB->acScopeType), pstCfg->pcScopeType);
    pstB->i64ScopeID = pstCfg->i64ScopeID;
    bf_str_copy(pstB->acPeriod, sizeof(pstB->acPeriod), pcPeriod);
    pstB->dWarnUsd = usage__clamp_usd(pstCfg->dWarnUsd);
    pstB->dBlockUsd = usage__clamp_usd(pstCfg->dBlockUsd);
    pstB->i64WarnTokens = usage__clamp_nonneg(pstCfg->i64WarnTokens);
    pstB->bEnabled = pstCfg->bEnabled;
    return pstB;
  }
}

static int usage__load_state_db(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64NowMs = bf_now_utc_ms();
  int iRc = DM_OK;
  uint32 u32I = 0u;

  iRc = dm_db_prep(pstDb,
                   "SELECT scope_type, scope_id, period, warn_usd, block_usd, warn_tokens, enabled "
                   "FROM acct_budget;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    while (DM_DB_ROW == dm_db_step(pstStmt))
    {
      bf_usage_budget_cfg_st stCfg;
      memset(&stCfg, 0, sizeof(stCfg));
      stCfg.pcScopeType = dm_db_col_text(pstStmt, 0);
      stCfg.i64ScopeID = dm_db_col_int64(pstStmt, 1);
      stCfg.pcPeriod = dm_db_col_text(pstStmt, 2);
      stCfg.dWarnUsd = dm_db_col_double(pstStmt, 3);
      stCfg.dBlockUsd = dm_db_col_double(pstStmt, 4);
      stCfg.i64WarnTokens = dm_db_col_int64(pstStmt, 5);
      stCfg.bEnabled = (0 != dm_db_col_int(pstStmt, 6)) ? DM_TRUE : DM_FALSE;
      (void)usage__budget_cache_upsert(&stCfg);
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  for (u32I = 0u; u32I < BF_USAGE_BUDGET_MAX; u32I++)
  {
    bf_usage_budget_slot_st *pstB = &g_stUsageMgr.astBudgets[u32I];
    if (DM_FALSE == pstB->bUsed)
    {
      continue;
    }
    (void)usage__query_period_spend_db(pstDb, pstB->acScopeType, pstB->i64ScopeID, pstB->acPeriod,
                                       i64NowMs, &pstB->dSpentUsd, &pstB->i64SpentTokens);
  }
  return DM_OK;
}

/* ======================== 生命周期管理 ======================== */

int bf_svc_usage_init(dm_in const bf_svc_usage_hooks_st *pstHooks)
{
  dm_db_st *pstDb = NULL;
  int iRc = DM_OK;

  if (DM_TRUE == g_stUsageMgr.bInited)
  {
    return DM_OK;
  }
  memset(&g_stUsageMgr, 0, sizeof(g_stUsageMgr));
  if (NULL != pstHooks)
  {
    g_stUsageMgr.stHooks = *pstHooks;
  }

  pstDb = dm_db_init_handle();
  if (NULL != pstDb)
  {
    iRc = dm_db_migrate(pstDb, "svc_catalog", g_apcUsageMigSqls,
                        (uint32)ARRAY_SIZE(g_apcUsageMigSqls));
    if (DM_OK != iRc)
    {
      BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "USAGE_DB_MIGRATE_FAIL", .i32Rc = iRc}), NULL);
      return iRc;
    }
    (void)usage__load_state_db(pstDb);
  }

  cat__probe_reset();
  cat__cli_overrides_reset();
  cat__skills_cache_reset();
  cat__mcp_cache_reset();
  if (NULL != pstDb)
  {
    (void)cat__cli_overrides_load_db(pstDb);
    (void)cat__skills_cache_load_db(pstDb);
    (void)cat__mcp_cache_load_db(pstDb);
  }
  usage_quota_reset();
  catalog_runtime_models_clear();
  g_stUsageMgr.bInited = DM_TRUE;
  return DM_OK;
}

void bf_svc_usage_fini(void)
{
  cat__probe_reset();
  cat__cli_overrides_reset();
  cat__skills_cache_reset();
  cat__mcp_cache_reset();
  usage_quota_reset();
  catalog_runtime_models_clear();
  memset(&g_stUsageMgr, 0, sizeof(g_stUsageMgr));
}

int bf_svc_usage_register_hooks(dm_in const bf_svc_usage_hooks_st *pstHooks)
{
  if (NULL == pstHooks)
  {
    return DM_INVALID;
  }
  g_stUsageMgr.stHooks = *pstHooks;
  return DM_OK;
}

void usage_set_cooldown_hooks(dm_in bf_usage_cooldown_active_fn pfActive,
                              dm_in bf_usage_cooldown_mark_fn pfMark, dm_io void *pvUser)
{
  g_stUsageMgr.pfCdActive = pfActive;
  g_stUsageMgr.pfCdMark = pfMark;
  g_stUsageMgr.pvCdUser = pvUser;
}

/* ======================== 128 槽 LRU 会话水位线差分 ======================== */

static void usage__apply_watermark_diff(dm_in const char *pcSessionKey,
                                        dm_in const bf_usage_tokens_st *pstRaw,
                                        dm_out bf_usage_tokens_st *pstDelta)
{
  uint32 u32I = 0u;
  int32 i32Hit = -1;
  int32 i32Evict = 0;
  uint64 u64MinTick = 0xFFFFFFFFFFFFFFFFULL;

  g_stUsageMgr.u64WmTick++;
  for (u32I = 0u; u32I < BF_USAGE_WATERMARK_MAX; u32I++)
  {
    bf_usage_wm_slot_st *pstS = &g_stUsageMgr.astWatermarks[u32I];
    if ((DM_TRUE == pstS->bUsed) && (0 == strcmp(pstS->acSessionKey, pcSessionKey)))
    {
      i32Hit = (int32)u32I;
      break;
    }
    if (DM_FALSE == pstS->bUsed)
    {
      i32Evict = (int32)u32I;
      u64MinTick = 0u;
    }
    else if (pstS->u64Tick < u64MinTick)
    {
      u64MinTick = pstS->u64Tick;
      i32Evict = (int32)u32I;
    }
  }

  if (i32Hit < 0)
  {
    bf_usage_wm_slot_st *pstS = &g_stUsageMgr.astWatermarks[i32Evict];
    pstS->bUsed = DM_TRUE;
    bf_str_copy(pstS->acSessionKey, sizeof(pstS->acSessionKey), pcSessionKey);
    pstS->stPrevRaw = *pstRaw;
    pstS->u64Tick = g_stUsageMgr.u64WmTick;
    *pstDelta = *pstRaw;
    return;
  }

  {
    bf_usage_wm_slot_st *pstS = &g_stUsageMgr.astWatermarks[i32Hit];
    pstDelta->i64InputTokens = (pstRaw->i64InputTokens >= pstS->stPrevRaw.i64InputTokens)
                                   ? (pstRaw->i64InputTokens - pstS->stPrevRaw.i64InputTokens)
                                   : pstRaw->i64InputTokens;
    pstDelta->i64OutputTokens = (pstRaw->i64OutputTokens >= pstS->stPrevRaw.i64OutputTokens)
                                    ? (pstRaw->i64OutputTokens - pstS->stPrevRaw.i64OutputTokens)
                                    : pstRaw->i64OutputTokens;
    pstDelta->i64CacheReadTokens =
        (pstRaw->i64CacheReadTokens >= pstS->stPrevRaw.i64CacheReadTokens)
            ? (pstRaw->i64CacheReadTokens - pstS->stPrevRaw.i64CacheReadTokens)
            : pstRaw->i64CacheReadTokens;
    pstDelta->i64CacheCreateTokens =
        (pstRaw->i64CacheCreateTokens >= pstS->stPrevRaw.i64CacheCreateTokens)
            ? (pstRaw->i64CacheCreateTokens - pstS->stPrevRaw.i64CacheCreateTokens)
            : pstRaw->i64CacheCreateTokens;
    pstDelta->i64ReasoningTokens =
        (pstRaw->i64ReasoningTokens >= pstS->stPrevRaw.i64ReasoningTokens)
            ? (pstRaw->i64ReasoningTokens - pstS->stPrevRaw.i64ReasoningTokens)
            : pstRaw->i64ReasoningTokens;
    pstS->stPrevRaw = *pstRaw;
    pstS->u64Tick = g_stUsageMgr.u64WmTick;
  }
}

static bool_t usage__dedup_check_and_mark(dm_in const char *pcTurnUid)
{
  uint32 u32I = 0u;
  uint32 u32N = g_stUsageMgr.u32DedupCount;

  for (u32I = 0u; u32I < u32N; u32I++)
  {
    if (0 == strcmp(g_stUsageMgr.aacDedupUids[u32I], pcTurnUid))
    {
      return DM_TRUE;
    }
  }
  bf_str_copy(g_stUsageMgr.aacDedupUids[g_stUsageMgr.u32DedupHead], BF_USAGE_UID_CAP, pcTurnUid);
  g_stUsageMgr.u32DedupHead = (g_stUsageMgr.u32DedupHead + 1u) % BF_USAGE_DEDUP_MAX;
  if (g_stUsageMgr.u32DedupCount < BF_USAGE_DEDUP_MAX)
  {
    g_stUsageMgr.u32DedupCount++;
  }
  return DM_FALSE;
}

/* ======================== 预算刷新与告警/熔断评估 ======================== */

static bf_budget_level_et usage__eval_slot(dm_in const bf_usage_budget_slot_st *pstB)
{
  if ((DM_FALSE == pstB->bUsed) || (DM_FALSE == pstB->bEnabled))
  {
    return BF_BUDGET_OK;
  }
  if ((pstB->dBlockUsd > 0.0) && (pstB->dSpentUsd >= pstB->dBlockUsd))
  {
    return BF_BUDGET_BLOCKED;
  }
  if (((pstB->dWarnUsd > 0.0) && (pstB->dSpentUsd >= pstB->dWarnUsd)) ||
      ((pstB->i64WarnTokens > 0) && (pstB->i64SpentTokens >= pstB->i64WarnTokens)))
  {
    return BF_BUDGET_WARN;
  }
  return BF_BUDGET_OK;
}

static void usage__budget_accumulate_and_alert(dm_in int64 i64ProjID, dm_in double dCostUsd,
                                               dm_in int64 i64TotalTokens, dm_in int64 i64NowMs)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_USAGE_BUDGET_MAX; u32I++)
  {
    bf_usage_budget_slot_st *pstB = &g_stUsageMgr.astBudgets[u32I];
    bool_t bMatch = DM_FALSE;
    bf_budget_level_et eLvl = BF_BUDGET_OK;

    if (DM_FALSE == pstB->bUsed)
    {
      continue;
    }
    if (0 == strcmp(pstB->acScopeType, "global"))
    {
      bMatch = DM_TRUE;
    }
    else if ((0 == strcmp(pstB->acScopeType, "project")) && (pstB->i64ScopeID == i64ProjID))
    {
      bMatch = DM_TRUE;
    }
    if (DM_FALSE == bMatch)
    {
      continue;
    }

    pstB->dSpentUsd += dCostUsd;
    pstB->i64SpentTokens += i64TotalTokens;
    eLvl = usage__eval_slot(pstB);

    if (BF_BUDGET_OK != eLvl)
    {
      char acCdKey[96];
      if (0 == strcmp(pstB->acScopeType, "global"))
      {
        (void)snprintf(acCdKey, sizeof(acCdKey), "budget.%s.global",
                       (BF_BUDGET_BLOCKED == eLvl) ? "block" : "warn");
      }
      else
      {
        (void)snprintf(acCdKey, sizeof(acCdKey), "budget.%s.proj%lld",
                       (BF_BUDGET_BLOCKED == eLvl) ? "block" : "warn", (long long)pstB->i64ScopeID);
      }

      if (DM_FALSE == usage__cd_active(acCdKey, i64NowMs))
      {
        usage__cd_mark(acCdKey, i64NowMs, BF_USAGE_WARN_COOLDOWN_MS);
        if (NULL != g_stUsageMgr.stHooks.pfBudgetAlert)
        {
          g_stUsageMgr.stHooks.pfBudgetAlert(
              (0 == strcmp(pstB->acScopeType, "global")) ? 0 : pstB->i64ScopeID, eLvl,
              pstB->dSpentUsd, g_stUsageMgr.stHooks.pvUser);
        }
      }
    }
  }
}

/* ======================== 唯一记账口：usage_record_turn（03 册 §3.3） ======================== */

typedef struct usage_record_job
{
  int64 i64TurnID;
  char acTurnUid[BF_USAGE_UID_CAP];
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TaskID;
  char acDeviceID[64];
  char acVendor[32];
  char acModel[96];
  int64 i64ProviderID;
  bf_usage_tokens_st stTok;
  int64 i64TotalTokens;
  double dCostUsd;
  int64 i64TtftMs;
  int64 i64GenMs;
  double dTps;
  char acDataSource[24];
  int64 i64CreatedMs;
  bool_t bInserted;
  bf_usage_op_done_cb pfDone;
  void *pvUser;
} usage_record_job_st;

static int usage__record_turn_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  usage_record_job_st *pstJ = (usage_record_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO acct_usage("
      "turn_id, turn_uid, proj_id, conv_id, bot_id, task_id, device_id, vendor, model, "
      "provider_id, input_tokens, output_tokens, cache_read_tokens, cache_creation_tokens, "
      "reasoning_tokens, cost_usd, ttft_ms, gen_ms, tps, data_source, created_ms) "
      "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16, ?17, "
      "?18, ?19, ?20, ?21) "
      "ON CONFLICT(turn_uid) DO NOTHING;",
      &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64TurnID);
    (void)dm_db_bind_text(pstStmt, 2, pstJ->acTurnUid, -1);
    (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64ProjID);
    (void)dm_db_bind_int64(pstStmt, 4, pstJ->i64ConvID);
    (void)dm_db_bind_int64(pstStmt, 5, pstJ->i64BotID);
    (void)dm_db_bind_int64(pstStmt, 6, pstJ->i64TaskID);
    (void)dm_db_bind_text(pstStmt, 7, pstJ->acDeviceID, -1);
    (void)dm_db_bind_text(pstStmt, 8, pstJ->acVendor, -1);
    (void)dm_db_bind_text(pstStmt, 9, pstJ->acModel, -1);
    (void)dm_db_bind_int64(pstStmt, 10, pstJ->i64ProviderID);
    (void)dm_db_bind_int64(pstStmt, 11, pstJ->stTok.i64InputTokens);
    (void)dm_db_bind_int64(pstStmt, 12, pstJ->stTok.i64OutputTokens);
    (void)dm_db_bind_int64(pstStmt, 13, pstJ->stTok.i64CacheReadTokens);
    (void)dm_db_bind_int64(pstStmt, 14, pstJ->stTok.i64CacheCreateTokens);
    (void)dm_db_bind_int64(pstStmt, 15, pstJ->stTok.i64ReasoningTokens);
    (void)dm_db_bind_double(pstStmt, 16, pstJ->dCostUsd);
    (void)dm_db_bind_int64(pstStmt, 17, pstJ->i64TtftMs);
    (void)dm_db_bind_int64(pstStmt, 18, pstJ->i64GenMs);
    (void)dm_db_bind_double(pstStmt, 19, pstJ->dTps);
    (void)dm_db_bind_text(pstStmt, 20, pstJ->acDataSource, -1);
    (void)dm_db_bind_int64(pstStmt, 21, pstJ->i64CreatedMs);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    if (DM_OK == iRc)
    {
      pstJ->bInserted = (1 == dm_db_changes(pstDb)) ? DM_TRUE : DM_FALSE;
    }
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

static void usage__record_turn_done(dm_in int iRc, dm_io void *pvUser)
{
  usage_record_job_st *pstJ = (usage_record_job_st *)pvUser;

  /* P1-5: 仅在 DB 实际新插 1 行（changes()==1）后才累加预算，彻底防重启重报翻倍 */
  if ((DM_OK == iRc) && (DM_TRUE == pstJ->bInserted))
  {
    usage__budget_accumulate_and_alert(pstJ->i64ProjID, pstJ->dCostUsd, pstJ->i64TotalTokens,
                                       pstJ->i64CreatedMs);
    if (NULL != g_stUsageMgr.stHooks.pfSyncNotify)
    {
      (void)g_stUsageMgr.stHooks.pfSyncNotify("acct_usage", pstJ->acTurnUid, NULL,
                                              g_stUsageMgr.stHooks.pvUser);
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int usage_record_turn_async(dm_in const bf_usage_turn_in_st *pstIn,
                            dm_in bf_usage_op_done_cb pfDone, dm_io void *pvUser)
{
  const bf_cat_vendor_st *pstVendor = NULL;
  const char *pcDev = NULL;
  char acTurnUid[BF_USAGE_UID_CAP];
  bf_usage_tokens_st stRaw;
  bf_usage_tokens_st stDelta;
  double dUpstreamCost = 0.0;
  double dCost = 0.0;
  int64 i64TtftMs = 0;
  int64 i64GenMs = 0;
  double dTps = 0.0;
  int64 i64NowMs = bf_now_utc_ms();
  int64 i64TotTok = 0;
  bool_t bIsDup = DM_FALSE;
  usage_record_job_st *pstJob = NULL;
  int iRc = DM_OK;

  if (NULL == pstIn)
  {
    return DM_INVALID;
  }

  pcDev =
      ((NULL != pstIn->pcDeviceID) && ('\0' != pstIn->pcDeviceID[0])) ? pstIn->pcDeviceID : "local";
  (void)snprintf(acTurnUid, sizeof(acTurnUid), "%s:%lld:%lld:%lld", pcDev,
                 (long long)pstIn->i64ProjID, (long long)pstIn->i64ConvID,
                 (long long)pstIn->i64TurnID);

  stRaw.i64InputTokens = usage__clamp_nonneg(pstIn->i64RawInputTokens);
  stRaw.i64OutputTokens = usage__clamp_nonneg(pstIn->i64RawOutputTokens);
  stRaw.i64CacheReadTokens = usage__clamp_nonneg(pstIn->i64RawCacheReadTokens);
  stRaw.i64CacheCreateTokens = usage__clamp_nonneg(pstIn->i64RawCacheCreateTokens);
  stRaw.i64ReasoningTokens = usage__clamp_nonneg(pstIn->i64RawReasoningTokens);
  dUpstreamCost = usage__clamp_usd(pstIn->dUpstreamCostUsd);

  bIsDup = usage__dedup_check_and_mark(acTurnUid);
  stDelta = stRaw;

  if ((DM_FALSE == bIsDup) && (DM_FALSE == pstIn->bAlreadyNormalized))
  {
    pstVendor = bf_cat_vendor_by_id(pstIn->pcVendor);
    if ((NULL != pstVendor) && (DM_TRUE == pstVendor->bUsageIsCumulative) &&
        (NULL != pstIn->pcSessionKey) && ('\0' != pstIn->pcSessionKey[0]))
    {
      usage__apply_watermark_diff(pstIn->pcSessionKey, &stRaw, &stDelta);
    }
    if ((NULL != pstVendor) && (DM_TRUE == pstVendor->bInputIncludesCache))
    {
      if (stDelta.i64CacheReadTokens > 0)
      {
        stDelta.i64InputTokens = (stDelta.i64InputTokens >= stDelta.i64CacheReadTokens)
                                     ? (stDelta.i64InputTokens - stDelta.i64CacheReadTokens)
                                     : 0;
      }
    }
  }

  dCost = (dUpstreamCost > 0.0) ? dUpstreamCost
                                : catalog_pricing(pstIn->pcVendor, pstIn->pcModel, &stDelta);
  dCost = usage__clamp_usd(dCost);

  i64TtftMs = (pstIn->i64FirstChunkMs > pstIn->i64StartMs)
                  ? (pstIn->i64FirstChunkMs - pstIn->i64StartMs)
                  : 0;
  i64GenMs = ((pstIn->i64EndMs > pstIn->i64FirstChunkMs) && (pstIn->i64FirstChunkMs > 0))
                 ? (pstIn->i64EndMs - pstIn->i64FirstChunkMs)
                 : 0;
  dTps = (i64GenMs > 0) ? (((double)stDelta.i64OutputTokens * 1000.0) / (double)i64GenMs) : 0.0;
  if (!isfinite(dTps) || (dTps < 0.0))
  {
    dTps = 0.0;
  }
  i64TotTok = stDelta.i64InputTokens + stDelta.i64OutputTokens + stDelta.i64CacheCreateTokens;

  pstJob = (usage_record_job_st *)dm_calloc_tag(1u, sizeof(*pstJob), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJob)
  {
    return DM_ALLOC;
  }
  pstJob->i64TurnID = pstIn->i64TurnID;
  bf_str_copy(pstJob->acTurnUid, sizeof(pstJob->acTurnUid), acTurnUid);
  pstJob->i64ProjID = pstIn->i64ProjID;
  pstJob->i64ConvID = pstIn->i64ConvID;
  pstJob->i64BotID = pstIn->i64BotID;
  pstJob->i64TaskID = pstIn->i64TaskID;
  bf_str_copy(pstJob->acDeviceID, sizeof(pstJob->acDeviceID), pcDev);
  bf_str_copy(pstJob->acVendor, sizeof(pstJob->acVendor), pstIn->pcVendor);
  bf_str_copy(pstJob->acModel, sizeof(pstJob->acModel), pstIn->pcModel);
  pstJob->i64ProviderID = pstIn->i64ProviderID;
  pstJob->stTok = stDelta;
  pstJob->i64TotalTokens = i64TotTok;
  pstJob->dCostUsd = dCost;
  pstJob->i64TtftMs = i64TtftMs;
  pstJob->i64GenMs = i64GenMs;
  pstJob->dTps = dTps;
  bf_str_copy(pstJob->acDataSource, sizeof(pstJob->acDataSource),
              ((NULL != pstIn->pcDataSource) && ('\0' != pstIn->pcDataSource[0]))
                  ? pstIn->pcDataSource
                  : "acp");
  pstJob->i64CreatedMs = i64NowMs;
  pstJob->pfDone = pfDone;
  pstJob->pvUser = pvUser;

  usage_quota_mark_dirty(pstIn->pcVendor);
  iRc = dm_db_submit(usage__record_turn_job, usage__record_turn_done, pstJob);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJob);
    if (DM_LINK_ERR_STATE == iRc)
    {
      if (DM_FALSE == bIsDup)
      {
        usage__budget_accumulate_and_alert(pstIn->i64ProjID, dCost, i64TotTok, i64NowMs);
      }
      if (NULL != pfDone)
      {
        pfDone(DM_OK, pvUser);
      }
      return DM_OK;
    }
    return iRc;
  }
  return DM_OK;
}

int usage_record_turn(dm_in const bf_usage_turn_in_st *pstIn)
{
  return usage_record_turn_async(pstIn, NULL, NULL);
}

/* ======================== 预算闸门检查与配置 ======================== */

int budget_check_gate(dm_in int64 i64ProjID, dm_out bf_budget_level_et *peLevel)
{
  bf_budget_level_et eWorst = BF_BUDGET_OK;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_USAGE_BUDGET_MAX; u32I++)
  {
    const bf_usage_budget_slot_st *pstB = &g_stUsageMgr.astBudgets[u32I];
    bool_t bMatch = DM_FALSE;
    bf_budget_level_et eLvl = BF_BUDGET_OK;

    if ((DM_FALSE == pstB->bUsed) || (DM_FALSE == pstB->bEnabled))
    {
      continue;
    }
    if (0 == strcmp(pstB->acScopeType, "global"))
    {
      bMatch = DM_TRUE;
    }
    else if ((0 == strcmp(pstB->acScopeType, "project")) && (pstB->i64ScopeID == i64ProjID))
    {
      bMatch = DM_TRUE;
    }
    if (DM_FALSE == bMatch)
    {
      continue;
    }

    eLvl = usage__eval_slot(pstB);
    if (eLvl > eWorst)
    {
      eWorst = eLvl;
    }
  }

  if (NULL != peLevel)
  {
    *peLevel = eWorst;
  }
  return (BF_BUDGET_BLOCKED == eWorst) ? BF_ACCT_E_BUDGET_BLOCKED : DM_OK;
}

typedef struct usage_budget_set_job
{
  char acScopeType[16];
  int64 i64ScopeID;
  char acPeriod[16];
  double dWarnUsd;
  double dBlockUsd;
  int64 i64WarnTokens;
  bool_t bEnabled;
  int64 i64NowMs;
  double dLoadedUsd;
  int64 i64LoadedTokens;
  bf_usage_op_done_cb pfDone;
  void *pvUser;
} usage_budget_set_job_st;

static int usage__budget_set_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  usage_budget_set_job_st *pstJ = (usage_budget_set_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO acct_budget("
      "scope_type, scope_id, period, warn_usd, block_usd, warn_tokens, enabled, updated_ms) "
      "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8) "
      "ON CONFLICT(scope_type, scope_id, period) DO UPDATE SET "
      "warn_usd=excluded.warn_usd, block_usd=excluded.block_usd, "
      "warn_tokens=excluded.warn_tokens, enabled=excluded.enabled, updated_ms=excluded.updated_ms;",
      &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, pstJ->acScopeType, -1);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ScopeID);
    (void)dm_db_bind_text(pstStmt, 3, pstJ->acPeriod, -1);
    (void)dm_db_bind_double(pstStmt, 4, pstJ->dWarnUsd);
    (void)dm_db_bind_double(pstStmt, 5, pstJ->dBlockUsd);
    (void)dm_db_bind_int64(pstStmt, 6, pstJ->i64WarnTokens);
    (void)dm_db_bind_int(pstStmt, 7, (DM_TRUE == pstJ->bEnabled) ? 1 : 0);
    (void)dm_db_bind_int64(pstStmt, 8, pstJ->i64NowMs);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  if (DM_OK == iRc)
  {
    /* 按当前 daily/monthly 周期起算回填已消耗（P1-5） */
    iRc = usage__query_period_spend_db(pstDb, pstJ->acScopeType, pstJ->i64ScopeID, pstJ->acPeriod,
                                       pstJ->i64NowMs, &pstJ->dLoadedUsd, &pstJ->i64LoadedTokens);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

static void usage__budget_set_done(dm_in int iRc, dm_io void *pvUser)
{
  usage_budget_set_job_st *pstJ = (usage_budget_set_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < BF_USAGE_BUDGET_MAX; u32I++)
    {
      bf_usage_budget_slot_st *pstB = &g_stUsageMgr.astBudgets[u32I];
      if ((DM_TRUE == pstB->bUsed) && (0 == strcmp(pstB->acScopeType, pstJ->acScopeType)) &&
          (pstB->i64ScopeID == pstJ->i64ScopeID) && (0 == strcmp(pstB->acPeriod, pstJ->acPeriod)))
      {
        pstB->dSpentUsd = pstJ->dLoadedUsd;
        pstB->i64SpentTokens = pstJ->i64LoadedTokens;
        break;
      }
    }
    usage_sync__notify_budget(pstJ->acScopeType, pstJ->i64ScopeID, pstJ->acPeriod);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

static bool_t usage__norm_budget_scope(dm_in const char *pcInScope, dm_in const char *pcInPeriod,
                                       dm_out char *pcOutScope, dm_in size_t uScopeCap,
                                       dm_out char *pcOutPeriod, dm_in size_t uPerCap)
{
  const char *pcPer = ((NULL != pcInPeriod) && ('\0' != pcInPeriod[0])) ? pcInPeriod : "monthly";
  if ((NULL == pcInScope) || ('\0' == pcInScope[0]))
  {
    return DM_FALSE;
  }
  if (0 == strcmp(pcInScope, "daily_global"))
  {
    bf_str_copy(pcOutScope, uScopeCap, "global");
    bf_str_copy(pcOutPeriod, uPerCap, "daily");
    return DM_TRUE;
  }
  if (0 == strcmp(pcInScope, "proj"))
  {
    bf_str_copy(pcOutScope, uScopeCap, "project");
    bf_str_copy(pcOutPeriod, uPerCap, pcPer);
    return DM_TRUE;
  }
  if ((0 == strcmp(pcInScope, "global")) || (0 == strcmp(pcInScope, "project")))
  {
    bf_str_copy(pcOutScope, uScopeCap, pcInScope);
    bf_str_copy(pcOutPeriod, uPerCap, pcPer);
    return DM_TRUE;
  }
  return DM_FALSE;
}

int usage_budget_set(dm_in const bf_usage_budget_cfg_st *pstCfg, dm_in bf_usage_op_done_cb pfDone,
                     dm_io void *pvUser)
{
  bf_usage_budget_cfg_st stNorm;
  char acScope[16];
  char acPeriod[16];
  bf_usage_budget_slot_st *pstSlot = NULL;
  usage_budget_set_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pstCfg) ||
      (DM_FALSE == usage__norm_budget_scope(pstCfg->pcScopeType, pstCfg->pcPeriod, acScope,
                                            sizeof(acScope), acPeriod, sizeof(acPeriod))))
  {
    return DM_INVALID;
  }
  stNorm = *pstCfg;
  stNorm.pcScopeType = acScope;
  stNorm.pcPeriod = acPeriod;
  if (0 == strcmp(acScope, "global"))
  {
    stNorm.i64ScopeID = 0;
  }

  pstSlot = usage__budget_cache_upsert(&stNorm);
  if (NULL == pstSlot)
  {
    return DM_BUSY;
  }
  if (NULL != g_stUsageMgr.pfCdMark)
  {
    char acW[64];
    char acB[64];
    if (0 == strcmp(pstSlot->acScopeType, "global"))
    {
      sched_cooldown_clear("budget.warn.global");
      sched_cooldown_clear("budget.block.global");
    }
    else
    {
      (void)snprintf(acW, sizeof(acW), "budget.warn.proj%lld", (long long)pstSlot->i64ScopeID);
      (void)snprintf(acB, sizeof(acB), "budget.block.proj%lld", (long long)pstSlot->i64ScopeID);
      sched_cooldown_clear(acW);
      sched_cooldown_clear(acB);
    }
  }

  pstJ = (usage_budget_set_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  bf_str_copy(pstJ->acScopeType, sizeof(pstJ->acScopeType), pstSlot->acScopeType);
  pstJ->i64ScopeID = pstSlot->i64ScopeID;
  bf_str_copy(pstJ->acPeriod, sizeof(pstJ->acPeriod), pstSlot->acPeriod);
  pstJ->dWarnUsd = pstSlot->dWarnUsd;
  pstJ->dBlockUsd = pstSlot->dBlockUsd;
  pstJ->i64WarnTokens = pstSlot->i64WarnTokens;
  pstJ->bEnabled = pstSlot->bEnabled;
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(usage__budget_set_job, usage__budget_set_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    if (DM_LINK_ERR_STATE == iRc)
    {
      if (NULL != pfDone)
      {
        pfDone(DM_OK, pvUser);
      }
      return DM_OK;
    }
    return iRc;
  }
  return DM_OK;
}

int usage_budget_get(dm_in const char *pcScopeType, dm_in int64 i64ScopeID,
                     dm_in const char *pcPeriod, dm_out bf_usage_budget_cfg_st *pstOut,
                     dm_out double *pdSpentUsdOut)
{
  uint32 u32I = 0u;
  char acScope[16];
  char acPer[16];
  int64 i64Sid = i64ScopeID;

  if ((NULL == pcScopeType) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  if (DM_FALSE == usage__norm_budget_scope(pcScopeType, pcPeriod, acScope, sizeof(acScope), acPer,
                                           sizeof(acPer)))
  {
    return DM_NOT_FOUND;
  }
  if (0 == strcmp(acScope, "global"))
  {
    i64Sid = 0;
  }
  for (u32I = 0u; u32I < BF_USAGE_BUDGET_MAX; u32I++)
  {
    const bf_usage_budget_slot_st *pstB = &g_stUsageMgr.astBudgets[u32I];
    if ((DM_TRUE == pstB->bUsed) && (0 == strcmp(pstB->acScopeType, acScope)) &&
        (pstB->i64ScopeID == i64Sid) && (0 == strcmp(pstB->acPeriod, acPer)))
    {
      pstOut->pcScopeType = pstB->acScopeType;
      pstOut->i64ScopeID = pstB->i64ScopeID;
      pstOut->pcPeriod = pstB->acPeriod;
      pstOut->dWarnUsd = pstB->dWarnUsd;
      pstOut->dBlockUsd = pstB->dBlockUsd;
      pstOut->i64WarnTokens = pstB->i64WarnTokens;
      pstOut->bEnabled = pstB->bEnabled;
      if (NULL != pdSpentUsdOut)
      {
        *pdSpentUsdOut = pstB->dSpentUsd;
      }
      return DM_OK;
    }
  }
  return DM_NOT_FOUND;
}

/* ======================== 逐轮明细与汇总联合查询（P0-2 / BF-692） ======================== */

typedef struct usage_turns_job
{
  int64 i64ProjID;
  char acVendor[32];
  int64 i64SinceMs;
  int32 i32TzOffsetMin;
  uint32 u32Limit;
  bf_usage_summary_st stSum;
  bf_usage_turn_row_st *pastRows;
  uint32 u32Count;
  bf_usage_daily_bucket_st *pastDaily;
  uint32 u32DailyCount;
  bf_usage_vendor_bucket_st *pastVendors;
  uint32 u32VendorCount;
  bf_usage_turns_cb pfDone;
  void *pvUser;
} usage_turns_job_st;

static int usage__query_summary_db(dm_in dm_db_st *pstDb, dm_io usage_turns_job_st *pstJ)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(
      pstDb,
      "SELECT COUNT(*), COALESCE(SUM(input_tokens), 0), COALESCE(SUM(output_tokens), 0), "
      "COALESCE(SUM(cache_read_tokens), 0), COALESCE(SUM(cache_creation_tokens), 0), "
      "COALESCE(SUM(reasoning_tokens), 0), COALESCE(SUM(cost_usd), 0.0) "
      "FROM acct_usage "
      "WHERE (?1 <= 0 OR proj_id=?1) AND (?2 = '' OR vendor=?2) AND (?3 <= 0 OR created_ms >= ?3);",
      &pstStmt);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
  (void)dm_db_bind_text(pstStmt, 2, pstJ->acVendor, -1);
  (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64SinceMs);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    pstJ->stSum.i64RowCount = dm_db_col_int64(pstStmt, 0);
    pstJ->stSum.i64InputTokens = dm_db_col_int64(pstStmt, 1);
    pstJ->stSum.i64OutputTokens = dm_db_col_int64(pstStmt, 2);
    pstJ->stSum.i64CacheReadTokens = dm_db_col_int64(pstStmt, 3);
    pstJ->stSum.i64CacheCreateTokens = dm_db_col_int64(pstStmt, 4);
    pstJ->stSum.i64ReasoningTokens = dm_db_col_int64(pstStmt, 5);
    pstJ->stSum.dCostUsd = usage__clamp_usd(dm_db_col_double(pstStmt, 6));
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static int usage__query_daily_db(dm_in dm_db_st *pstDb, dm_io usage_turns_job_st *pstJ)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64TzOffsetMs = (int64)pstJ->i32TzOffsetMin * 60000LL;
  uint32 u32I = 0u;
  int iRc = dm_db_prep(
      pstDb,
      "SELECT strftime('%Y-%m-%d', (created_ms + ?4) / 1000.0, 'unixepoch') AS d, "
      "COUNT(*), COALESCE(SUM(input_tokens), 0), COALESCE(SUM(output_tokens), 0), "
      "COALESCE(SUM(cache_read_tokens), 0), COALESCE(SUM(cache_creation_tokens), 0), "
      "COALESCE(SUM(reasoning_tokens), 0), COALESCE(SUM(cost_usd), 0.0) "
      "FROM acct_usage "
      "WHERE (?1 <= 0 OR proj_id=?1) AND (?2 = '' OR vendor=?2) AND (?3 <= 0 OR created_ms >= ?3) "
      "GROUP BY d ORDER BY d DESC LIMIT ?5;",
      &pstStmt);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
  (void)dm_db_bind_text(pstStmt, 2, pstJ->acVendor, -1);
  (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64SinceMs);
  (void)dm_db_bind_int64(pstStmt, 4, i64TzOffsetMs);
  (void)dm_db_bind_int64(pstStmt, 5, (int64)BF_USAGE_DAILY_BUCKET_MAX);
  while ((pstJ->u32DailyCount < BF_USAGE_DAILY_BUCKET_MAX) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    bf_usage_daily_bucket_st *pstD = &pstJ->pastDaily[pstJ->u32DailyCount++];
    memset(pstD, 0, sizeof(*pstD));
    bf_str_copy(pstD->acDate, sizeof(pstD->acDate), dm_db_col_text(pstStmt, 0));
    pstD->i64Turns = dm_db_col_int64(pstStmt, 1);
    pstD->i64InputTokens = dm_db_col_int64(pstStmt, 2);
    pstD->i64OutputTokens = dm_db_col_int64(pstStmt, 3);
    pstD->i64CacheReadTokens = dm_db_col_int64(pstStmt, 4);
    pstD->i64CacheCreateTokens = dm_db_col_int64(pstStmt, 5);
    pstD->i64ReasoningTokens = dm_db_col_int64(pstStmt, 6);
    pstD->dCostUsd = usage__clamp_usd(dm_db_col_double(pstStmt, 7));
  }
  dm_db_finalize(pstStmt);
  for (u32I = 0u; u32I < (pstJ->u32DailyCount / 2u); u32I++)
  {
    uint32 u32Opp = pstJ->u32DailyCount - 1u - u32I;
    bf_usage_daily_bucket_st stTmp = pstJ->pastDaily[u32I];
    pstJ->pastDaily[u32I] = pstJ->pastDaily[u32Opp];
    pstJ->pastDaily[u32Opp] = stTmp;
  }
  return DM_OK;
}

static int usage__query_vendor_db(dm_in dm_db_st *pstDb, dm_io usage_turns_job_st *pstJ)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(
      pstDb,
      "SELECT vendor, COUNT(*), COALESCE(SUM(input_tokens), 0), COALESCE(SUM(output_tokens), 0), "
      "COALESCE(SUM(cache_read_tokens), 0), COALESCE(SUM(cache_creation_tokens), 0), "
      "COALESCE(SUM(reasoning_tokens), 0), COALESCE(SUM(cost_usd), 0.0) "
      "FROM acct_usage "
      "WHERE (?1 <= 0 OR proj_id=?1) AND (?2 = '' OR vendor=?2) AND (?3 <= 0 OR created_ms >= ?3) "
      "GROUP BY vendor "
      "ORDER BY (COALESCE(SUM(input_tokens), 0) + COALESCE(SUM(output_tokens), 0) + "
      "COALESCE(SUM(cache_read_tokens), 0) + COALESCE(SUM(cache_creation_tokens), 0) + "
      "COALESCE(SUM(reasoning_tokens), 0)) DESC, vendor ASC LIMIT ?4;",
      &pstStmt);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
  (void)dm_db_bind_text(pstStmt, 2, pstJ->acVendor, -1);
  (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64SinceMs);
  (void)dm_db_bind_int64(pstStmt, 4, (int64)BF_USAGE_VENDOR_BUCKET_MAX);
  while ((pstJ->u32VendorCount < BF_USAGE_VENDOR_BUCKET_MAX) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    bf_usage_vendor_bucket_st *pstV = &pstJ->pastVendors[pstJ->u32VendorCount++];
    memset(pstV, 0, sizeof(*pstV));
    bf_str_copy(pstV->acVendor, sizeof(pstV->acVendor), dm_db_col_text(pstStmt, 0));
    pstV->i64Turns = dm_db_col_int64(pstStmt, 1);
    pstV->i64InputTokens = dm_db_col_int64(pstStmt, 2);
    pstV->i64OutputTokens = dm_db_col_int64(pstStmt, 3);
    pstV->i64CacheReadTokens = dm_db_col_int64(pstStmt, 4);
    pstV->i64CacheCreateTokens = dm_db_col_int64(pstStmt, 5);
    pstV->i64ReasoningTokens = dm_db_col_int64(pstStmt, 6);
    pstV->dCostUsd = usage__clamp_usd(dm_db_col_double(pstStmt, 7));
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static int usage__query_turns_rows_db(dm_in dm_db_st *pstDb, dm_io usage_turns_job_st *pstJ)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(
      pstDb,
      "SELECT id, proj_id, bot_id, conv_id, turn_id, vendor, model, "
      "input_tokens, output_tokens, cache_read_tokens, cache_creation_tokens, reasoning_tokens, "
      "cost_usd, ttft_ms, gen_ms, tps, data_source, created_ms "
      "FROM acct_usage "
      "WHERE (?1 <= 0 OR proj_id=?1) AND (?2 = '' OR vendor=?2) AND (?3 <= 0 OR created_ms >= ?3) "
      "ORDER BY created_ms DESC, id DESC LIMIT ?4;",
      &pstStmt);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
  (void)dm_db_bind_text(pstStmt, 2, pstJ->acVendor, -1);
  (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64SinceMs);
  (void)dm_db_bind_int64(pstStmt, 4, (int64)pstJ->u32Limit);
  while ((pstJ->u32Count < pstJ->u32Limit) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    bf_usage_turn_row_st *pstR = &pstJ->pastRows[pstJ->u32Count++];
    memset(pstR, 0, sizeof(*pstR));
    pstR->i64ID = dm_db_col_int64(pstStmt, 0);
    pstR->i64ProjID = dm_db_col_int64(pstStmt, 1);
    pstR->i64BotID = dm_db_col_int64(pstStmt, 2);
    pstR->i64ConvID = dm_db_col_int64(pstStmt, 3);
    pstR->i64TurnID = dm_db_col_int64(pstStmt, 4);
    bf_str_copy(pstR->acVendor, sizeof(pstR->acVendor), dm_db_col_text(pstStmt, 5));
    bf_str_copy(pstR->acModel, sizeof(pstR->acModel), dm_db_col_text(pstStmt, 6));
    pstR->i64InputTokens = dm_db_col_int64(pstStmt, 7);
    pstR->i64OutputTokens = dm_db_col_int64(pstStmt, 8);
    pstR->i64CacheReadTokens = dm_db_col_int64(pstStmt, 9);
    pstR->i64CacheCreateTokens = dm_db_col_int64(pstStmt, 10);
    pstR->i64ReasoningTokens = dm_db_col_int64(pstStmt, 11);
    pstR->dCostUsd = usage__clamp_usd(dm_db_col_double(pstStmt, 12));
    pstR->i64TtftMs = dm_db_col_int64(pstStmt, 13);
    pstR->i64GenMs = dm_db_col_int64(pstStmt, 14);
    pstR->dTps = dm_db_col_double(pstStmt, 15);
    bf_str_copy(pstR->acDataSource, sizeof(pstR->acDataSource), dm_db_col_text(pstStmt, 16));
    pstR->i64CreatedMs = dm_db_col_int64(pstStmt, 17);
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static int usage__query_turns_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  usage_turns_job_st *pstJ = (usage_turns_job_st *)pvUser;
  int iRc = usage__query_summary_db(pstDb, pstJ);

  if (DM_OK == iRc)
  {
    iRc = usage__query_daily_db(pstDb, pstJ);
  }
  if (DM_OK == iRc)
  {
    iRc = usage__query_vendor_db(pstDb, pstJ);
  }
  if (DM_OK == iRc)
  {
    iRc = usage__query_turns_rows_db(pstDb, pstJ);
  }
  return iRc;
}

static void usage__query_turns_free_job(dm_io usage_turns_job_st *pstJ)
{
  if (NULL == pstJ)
  {
    return;
  }
  if (NULL != pstJ->pastVendors)
  {
    dm_free_tag(pstJ->pastVendors);
  }
  if (NULL != pstJ->pastDaily)
  {
    dm_free_tag(pstJ->pastDaily);
  }
  if (NULL != pstJ->pastRows)
  {
    dm_free_tag(pstJ->pastRows);
  }
  dm_free_tag(pstJ);
}

static void usage__query_turns_done(dm_in int iRc, dm_io void *pvUser)
{
  usage_turns_job_st *pstJ = (usage_turns_job_st *)pvUser;
  bf_usage_query_res_st stRes;

  memset(&stRes, 0, sizeof(stRes));
  stRes.stSum = pstJ->stSum;
  stRes.pastRows = pstJ->pastRows;
  stRes.u32Count = pstJ->u32Count;
  stRes.pastDaily = pstJ->pastDaily;
  stRes.u32DailyCount = pstJ->u32DailyCount;
  stRes.pastVendors = pstJ->pastVendors;
  stRes.u32VendorCount = pstJ->u32VendorCount;
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &stRes, pstJ->pvUser);
  }
  usage__query_turns_free_job(pstJ);
}

int usage_query_turns(dm_in int64 i64ProjID, dm_in const char *pcVendorOpt, dm_in int64 i64SinceMs,
                      dm_in int32 i32TzOffsetMin, dm_in uint32 u32Limit,
                      dm_in bf_usage_turns_cb pfDone, dm_io void *pvUser)
{
  usage_turns_job_st *pstJ = NULL;
  uint32 u32Lim = (0u == u32Limit) ? BF_USAGE_TURNS_QUERY_MAX : u32Limit;
  int32 i32Tz = i32TzOffsetMin;
  int iRc = DM_OK;

  if (NULL == pfDone)
  {
    return DM_INVALID;
  }
  if (u32Lim > BF_USAGE_TURNS_QUERY_MAX)
  {
    u32Lim = BF_USAGE_TURNS_QUERY_MAX;
  }
  if (i32Tz < -BF_USAGE_TZ_OFFSET_MIN_LIMIT)
  {
    i32Tz = -BF_USAGE_TZ_OFFSET_MIN_LIMIT;
  }
  if (i32Tz > BF_USAGE_TZ_OFFSET_MIN_LIMIT)
  {
    i32Tz = BF_USAGE_TZ_OFFSET_MIN_LIMIT;
  }
  pstJ = (usage_turns_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->pastRows = (bf_usage_turn_row_st *)dm_calloc_tag(u32Lim, sizeof(bf_usage_turn_row_st),
                                                         DM_MEM_TAG_SCENARIO);
  pstJ->pastDaily = (bf_usage_daily_bucket_st *)dm_calloc_tag(
      BF_USAGE_DAILY_BUCKET_MAX, sizeof(bf_usage_daily_bucket_st), DM_MEM_TAG_SCENARIO);
  pstJ->pastVendors = (bf_usage_vendor_bucket_st *)dm_calloc_tag(
      BF_USAGE_VENDOR_BUCKET_MAX, sizeof(bf_usage_vendor_bucket_st), DM_MEM_TAG_SCENARIO);
  if ((NULL == pstJ->pastRows) || (NULL == pstJ->pastDaily) || (NULL == pstJ->pastVendors))
  {
    usage__query_turns_free_job(pstJ);
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  bf_str_copy(pstJ->acVendor, sizeof(pstJ->acVendor), pcVendorOpt);
  pstJ->i64SinceMs = (i64SinceMs > 0) ? i64SinceMs : 0;
  pstJ->i32TzOffsetMin = i32Tz;
  pstJ->u32Limit = u32Lim;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(usage__query_turns_job, usage__query_turns_done, pstJ);
  if (DM_OK != iRc)
  {
    usage__query_turns_free_job(pstJ);
    return iRc;
  }
  return DM_OK;
}
