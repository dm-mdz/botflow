/**
 ******************************************************************************
 * @file    bf_svc_usage_priv.h
 * @brief   M6 模型目录与用量统计内部桥接（仅供 src/svc/usage/ 模块内部复用）。
 ******************************************************************************
 */
#ifndef BF_SVC_USAGE_PRIV_H
#define BF_SVC_USAGE_PRIV_H

#include "bf_svc_usage_ext.h"
#include "common/bf_common_util.h"

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_USAGE_BUDGET_MAX 64u

#ifndef BF_ACCT_E_SWITCHING
#define BF_ACCT_E_SWITCHING (-203005)
#endif

typedef struct bf_usage_budget_slot
{
  bool_t bUsed;
  char acScopeType[16];
  int64 i64ScopeID;
  char acPeriod[16];
  double dWarnUsd;
  double dBlockUsd;
  int64 i64WarnTokens;
  bool_t bEnabled;
  double dSpentUsd;
  int64 i64SpentTokens;
} bf_usage_budget_slot_st;

int64 usage__clamp_nonneg(dm_in int64 i64Val);
double usage__clamp_usd(dm_in double dVal);
int64 usage__period_start_ms(dm_in const char *pcPeriod, dm_in int64 i64NowMs);
int usage__query_period_spend_db(dm_in dm_db_st *pstDb, dm_in const char *pcScopeType,
                                 dm_in int64 i64ScopeID, dm_in const char *pcPeriod,
                                 dm_in int64 i64NowMs, dm_out double *pdUsdOut,
                                 dm_out int64 *pi64TokOut);
bool_t usage__is_inited(void);
uint32 usage__epoch_get(void);
void usage__budgets_replace_mem(dm_in const bf_usage_budget_slot_st *pastSlots,
                                dm_in uint32 u32Count);
void usage_sync__notify_budget(dm_in const char *pcScopeType, dm_in int64 i64ScopeID,
                               dm_in const char *pcPeriod);
const bf_svc_usage_hooks_st *usage__hooks_get(void);
void cat__probe_reset(void);
void cat__cli_overrides_reset(void);
int cat__cli_overrides_load_db(dm_in void *pvDb);
void cat__asset_cache_upsert(dm_in int64 i64ID, dm_in const char *pcKind, dm_in const char *pcName,
                             dm_in const char *pcSource, dm_in const char *pcSpecJson);
void cat__skills_cache_reset(void);
int cat__skills_cache_load_db(dm_in void *pvDb);
void cat__skills_cache_delete(dm_in int64 i64ID);

void cat__mcp_cache_reset(void);
int cat__mcp_cache_load_db(dm_in void *pvDb);
void cat__mcp_cache_delete(dm_in int64 i64ID);
void cat__mcp_cache_assign(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in int64 i64AssetID,
                           dm_in bool_t bUnassign, dm_in bool_t bEnabled);
bool_t cat__try_bin_in_dir(dm_in const char *pcDir, dm_in size_t uDirLen, dm_in const char *pcBin,
                           dm_out char *pcOut, dm_in size_t uCap);
bool_t cat__find_bin_in_path(dm_in const char *pcBin, dm_out char *pcOut, dm_in size_t uCap);
bool_t cat__is_excluded_gemini_api_bin(dm_in const char *pcBinOrPath);
bool_t cat__build_probe_path_for_exe(dm_in const char *pcExe, dm_out char *pcOut,
                                     dm_in size_t uCap);
void usage_sync__asset_uid_by_id_db(dm_in dm_db_st *pstDb, dm_in int64 i64ID, dm_out char *pcOut,
                                    dm_in size_t uCap);

#define BF_QUOTA_TTL_MS (600LL * 1000LL)
#define BF_QUOTA_PATROL_FRESH_SKIP_MS (540LL * 1000LL)
#define BF_QUOTA_MANUAL_COOLDOWN_MS (10LL * 1000LL)

int64 quota__normalize_epoch_ms(dm_in int64 i64Raw);
double quota__clamp_ratio(dm_in double dVal);
int64 quota__parse_iso8601_ms(dm_in const char *pcIso);
char **quota__build_probe_env(dm_in const bf_usage_proxy_cfg_st *pstProxy, dm_in bool_t bAgyExtras);
int quota__probe_claude_work(dm_in const bf_usage_proxy_cfg_st *pstProxy,
                             dm_out bf_quota_info_st *pstOut);
bool_t quota__vendor_supported(dm_in const char *pcVendor);
uint32 quota__slot_snapshot_valid(dm_out bf_quota_info_st *pastOut, dm_in uint32 u32Cap);
void quota__slot_hydrate(dm_in const bf_quota_info_st *pstInfo);
int quota__patrol_trigger_vendor(dm_in const char *pcVendor, dm_in int64 i64NowMs,
                                 dm_out bool_t *pbReadyOut, dm_out bool_t *pbSkippedOut);
void quota_patrol__on_slot_updated(dm_in const bf_quota_info_st *pstInfo, dm_in bool_t bPersist);
void quota_patrol__stop_and_drain(void);

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_USAGE_PRIV_H */
