/**
 ******************************************************************************
 * @file    bf_svc_usage_ext.h
 * @brief   M6 模型目录、用量统计、预算闸门与资产管理扩展公开契约。
 *          不改动冻结头 bf_svc_usage.h 与生成桩 bf_catalog_gen.h。
 ******************************************************************************
 */
#ifndef BF_SVC_USAGE_EXT_H
#define BF_SVC_USAGE_EXT_H

#include "bf_svc_usage.h"
#include <dm/db.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* M6 错误码常量（与 schema/rpc_api.json 及 03 册 §3 对齐，不反向依赖 L4 头） */
#ifndef BF_ACCT_E_BUDGET_BLOCKED
#define BF_ACCT_E_BUDGET_BLOCKED (-203001)
#endif
#ifndef BF_ACCT_E_PROVIDER_NOT_FOUND
#define BF_ACCT_E_PROVIDER_NOT_FOUND (-203002)
#endif
#ifndef BF_ACCT_E_QUOTA_UNSUPPORTED
#define BF_ACCT_E_QUOTA_UNSUPPORTED (-203003)
#endif
#ifndef BF_ACCT_E_ASSET_NOT_FOUND
#define BF_ACCT_E_ASSET_NOT_FOUND (-203004)
#endif
#ifndef BF_CAT_E_VENDOR_UNKNOWN
#define BF_CAT_E_VENDOR_UNKNOWN (-215001)
#endif

#define BF_USAGE_WARN_COOLDOWN_MS (3600LL * 1000LL)

typedef void (*bf_usage_op_done_cb)(dm_in int iRc, dm_io void *pvUser);

/* 可选 M5 冷却表桥接（未注入时回退到 M6 内置冷却表） */
typedef bool_t (*bf_usage_cooldown_active_fn)(dm_in const char *pcKey, dm_in int64 i64NowMs,
                                              dm_io void *pvUser);
typedef int (*bf_usage_cooldown_mark_fn)(dm_in const char *pcKey, dm_in int64 i64NowMs,
                                         dm_in int64 i64DurationMs, dm_io void *pvUser);

typedef struct bf_usage_budget_cfg
{
  const char *pcScopeType; /* "global" | "project" */
  int64 i64ScopeID;        /* global=0, project=proj_id */
  const char *pcPeriod;    /* "daily" | "monthly" */
  double dWarnUsd;
  double dBlockUsd;
  int64 i64WarnTokens;
  bool_t bEnabled;
} bf_usage_budget_cfg_st;

typedef struct bf_usage_summary
{
  int64 i64RowCount;
  int64 i64InputTokens;
  int64 i64OutputTokens;
  int64 i64CacheReadTokens;
  int64 i64CacheCreateTokens;
  int64 i64ReasoningTokens;
  int64 i64TotalTokens;
  int64 i64EffectiveBilledTokens;
  double dCacheHitRatio;
  double dCacheHitPct;
  double dCostUsd;
} bf_usage_summary_st;

typedef struct bf_cat_probe_item
{
  char acVendorID[32];
  char acBinName[64];
  char acResolvedPath[512];
  char acCustomPath[512];
  char acVersion[128];
  bool_t bAvailable;
  bool_t bAuthRequired;
  bool_t bTimedOut;
  int iExitCode;
} bf_cat_probe_item_st;

#define BF_USAGE_TURNS_QUERY_MAX 500u
#define BF_USAGE_DAILY_BUCKET_MAX 400u
#define BF_USAGE_HOURLY_BUCKET_MAX 24u
#define BF_USAGE_VENDOR_BUCKET_MAX 64u
#define BF_USAGE_MODEL_BUCKET_MAX 64u
#define BF_USAGE_PROJ_BUCKET_MAX 64u
#define BF_USAGE_BOT_BUCKET_MAX 64u
#define BF_USAGE_TZ_OFFSET_MIN_LIMIT 840
#define BF_QUOTA_PATROL_PERIOD_MS 600000u

typedef struct bf_usage_daily_bucket
{
  char acDate[16];
  int64 i64Turns;
  int64 i64InputTokens;
  int64 i64OutputTokens;
  int64 i64CacheReadTokens;
  int64 i64CacheCreateTokens;
  int64 i64ReasoningTokens;
  int64 i64TotalTokens;
  double dCacheHitRatio;
  double dCacheHitPct;
  double dCostUsd;
} bf_usage_daily_bucket_st;

typedef struct bf_usage_hourly_bucket
{
  uint32 u32Hour;
  char acDate[16];
  int64 i64Turns;
  int64 i64InputTokens;
  int64 i64OutputTokens;
  int64 i64CacheReadTokens;
  int64 i64CacheCreateTokens;
  int64 i64ReasoningTokens;
  int64 i64TotalTokens;
  double dCacheHitRatio;
  double dCacheHitPct;
  uint32 u32Pct;
  double dCostUsd;
} bf_usage_hourly_bucket_st;

typedef struct bf_usage_vendor_bucket
{
  char acVendor[32];
  int64 i64Turns;
  int64 i64InputTokens;
  int64 i64OutputTokens;
  int64 i64CacheReadTokens;
  int64 i64CacheCreateTokens;
  int64 i64ReasoningTokens;
  int64 i64TotalTokens;
  double dCacheHitRatio;
  double dCacheHitPct;
  uint32 u32Pct;
  double dCostUsd;
} bf_usage_vendor_bucket_st;

typedef struct bf_usage_model_bucket
{
  char acModel[96];
  char acVendor[32];
  int64 i64Turns;
  int64 i64InputTokens;
  int64 i64OutputTokens;
  int64 i64CacheReadTokens;
  int64 i64CacheCreateTokens;
  int64 i64ReasoningTokens;
  int64 i64TotalTokens;
  double dCacheHitRatio;
  double dCacheHitPct;
  uint32 u32Pct;
  double dCostUsd;
} bf_usage_model_bucket_st;

typedef struct bf_usage_proj_bucket
{
  int64 i64ProjID;
  int64 i64Turns;
  int64 i64InputTokens;
  int64 i64OutputTokens;
  int64 i64CacheReadTokens;
  int64 i64CacheCreateTokens;
  int64 i64ReasoningTokens;
  int64 i64TotalTokens;
  double dCacheHitRatio;
  double dCacheHitPct;
  uint32 u32Pct;
  double dCostUsd;
} bf_usage_proj_bucket_st;

typedef struct bf_usage_bot_bucket
{
  int64 i64BotID;
  int64 i64Turns;
  int64 i64InputTokens;
  int64 i64OutputTokens;
  int64 i64CacheReadTokens;
  int64 i64CacheCreateTokens;
  int64 i64ReasoningTokens;
  int64 i64TotalTokens;
  double dCacheHitRatio;
  double dCacheHitPct;
  uint32 u32Pct;
  double dCostUsd;
} bf_usage_bot_bucket_st;

typedef struct bf_usage_turn_row
{
  int64 i64ID;
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  int64 i64TurnID;
  char acVendor[32];
  char acModel[96];
  int64 i64InputTokens;
  int64 i64OutputTokens;
  int64 i64CacheReadTokens;
  int64 i64CacheCreateTokens;
  int64 i64ReasoningTokens;
  double dCostUsd;
  int64 i64TtftMs;
  int64 i64GenMs;
  double dTps;
  char acDataSource[32];
  int64 i64CreatedMs;
} bf_usage_turn_row_st;

#define BF_QUOTA_BUCKET_MAX 16u

typedef struct bf_quota_bucket
{
  char acGroup[64];
  char acWindow[32];
  double dRemainingRatio;
  int64 i64ResetMs;
} bf_quota_bucket_st;

typedef struct bf_quota_info
{
  char acVendor[32];
  bool_t bValid;
  bool_t bStale;
  bool_t bInFlight;
  bool_t bThrottled;
  uint32 u32RetryAfterMs;
  double dRemainingRatio;
  double dRemainingUsd;
  double dUsedUsd;
  double dLimitUsd;
  int64 i64ResetMs;
  char acPlan[64];
  char acDataSource[24];
  int64 i64UpdatedMs;
  int64 i64NextPatrolMs;
  uint32 u32BucketCount;
  bf_quota_bucket_st astBuckets[BF_QUOTA_BUCKET_MAX];
  int iLastErr;
} bf_quota_info_st;

typedef struct bf_usage_proxy_cfg
{
  bool_t bEnabled;
  char acUrl[256];
  char acNoProxy[256];
} bf_usage_proxy_cfg_st;

typedef struct bf_usage_query_res
{
  bf_usage_summary_st stSum;
  const bf_usage_turn_row_st *pastRows;
  uint32 u32Count;
  const bf_usage_daily_bucket_st *pastDaily;
  uint32 u32DailyCount;
  const bf_usage_hourly_bucket_st *pastHourly;
  uint32 u32HourlyCount;
  const bf_usage_vendor_bucket_st *pastVendors;
  uint32 u32VendorCount;
  const bf_usage_model_bucket_st *pastModels;
  uint32 u32ModelCount;
  const bf_usage_proj_bucket_st *pastProjects;
  uint32 u32ProjectCount;
  const bf_usage_bot_bucket_st *pastBots;
  uint32 u32BotCount;
} bf_usage_query_res_st;

typedef bool_t (*bf_usage_proxy_get_fn)(dm_out bf_usage_proxy_cfg_st *pstOut, dm_io void *pvUser);
typedef void (*bf_usage_quota_cb)(dm_in int iRc, dm_in const bf_quota_info_st *pstQuota,
                                  dm_io void *pvUser);
typedef void (*bf_usage_turns_cb)(dm_in int iRc, dm_in const bf_usage_query_res_st *pstRes,
                                  dm_io void *pvUser);
typedef int (*bf_acct_vault_upsert_fn)(dm_in uint8 u8FrameFlag, dm_io uint8 *pu8Payload,
                                       dm_in size_t uPayloadLen, dm_out char *pcRefOut,
                                       dm_in size_t uRefCap, dm_io void *pvUser);

#define BF_CAT_RUNTIME_MODELS_MAX 64u

typedef struct bf_cat_runtime_model
{
  char acModelID[128];
  char acDisplayName[128];
  uint32 u32ContextWindow;
} bf_cat_runtime_model_st;

typedef struct bf_acct_asset_in
{
  int64 i64ID;        /* 0 = upsert by (kind, name); > 0 = update existing row by id (PARAM-02) */
  const char *pcKind; /* "mcp" | "skill" | "prompt" */
  const char *pcName;
  const char *pcSource; /* "builtin" | "custom" | "imported" */
  const char *pcSpecJson;
} bf_acct_asset_in_st;

typedef struct bf_acct_asset_assign_item
{
  int64 i64ProjID;
  int64 i64BotID;
  bool_t bEnabled;
} bf_acct_asset_assign_item_st;

#define BF_ACCT_ASSET_ASSIGN_MAX 16u

typedef struct bf_acct_asset_item
{
  int64 i64AssetID;
  char acKind[32];
  char acName[128];
  char acSource[32];
  char acSpecJson[512];
  bool_t bAssigned;
  uint32 u32AssignCount;
  bf_acct_asset_assign_item_st astAssigns[BF_ACCT_ASSET_ASSIGN_MAX];
} bf_acct_asset_item_st;

typedef struct bf_acct_provider_item
{
  int64 i64ProviderID;
  char acVendor[32];
  char acName[128];
  char acAuthKind[32];
  char acBaseUrl[256];
  char acDefaultModel[96];
  char acSecretRef[65];
  char acExtraJson[512];
  bool_t bIsActive;
  int64 i64UpdatedMs;
} bf_acct_provider_item_st;

typedef void (*bf_acct_provider_list_cb)(dm_in int iRc,
                                         dm_in const bf_acct_provider_item_st *pastItems,
                                         dm_in uint32 u32Count, dm_io void *pvUser);
typedef void (*bf_acct_asset_id_cb)(dm_in int iRc, dm_in int64 i64AssetID, dm_io void *pvUser);
typedef void (*bf_acct_asset_list_cb)(dm_in int iRc, dm_in const bf_acct_asset_item_st *pastItems,
                                      dm_in uint32 u32Count, dm_io void *pvUser);

typedef void (*bf_cat_probe_updated_fn)(dm_io void *pvUser);

/* 目录查询（直接消费 bf_catalog_gen.h，未知厂商返 BF_CAT_E_VENDOR_UNKNOWN(-215001)） */
int catalog_vendor_find(dm_in const char *pcVendor, dm_out const bf_cat_vendor_st **ppstOut);
uint32 catalog_probe_results_get(dm_out bf_cat_probe_item_st *pastOut, dm_in uint32 u32Cap);
int catalog_probe_local_clis_ex(dm_in bool_t bForce, dm_in bf_cat_probe_done_cb pfDone,
                                dm_io void *pvUser);
void catalog_probe_set_on_updated_hook(dm_in bf_cat_probe_updated_fn pfHook, dm_io void *pvUser);
typedef struct bf_cat_cli_override_ent
{
  char acVendor[32];
  char acPath[512];
} bf_cat_cli_override_ent_st;

bool_t catalog_cli_override_only_mode(void);
bool_t catalog_cli_override_get(dm_in const char *pcVendor, dm_out char *pcOut, dm_in size_t uCap);
int catalog_cli_override_set(dm_in const char *pcVendor, dm_in const char *pcCustomPath,
                             dm_in bf_usage_op_done_cb pfDone, dm_io void *pvUser);
int catalog_cli_overrides_set_batch(dm_in const bf_cat_cli_override_ent_st *pastEntries,
                                    dm_in uint32 u32Count, dm_in bf_usage_op_done_cb pfDone,
                                    dm_io void *pvUser);
bool_t catalog_find_bin_in_path(dm_in const char *pcBin, dm_out char *pcOut, dm_in size_t uCap);
#define BF_CAT_RUNTIME_THOUGHTS_MAX 8u

typedef struct bf_cat_runtime_thoughts
{
  char acCurrent[32];
  uint32 u32Count;
  char aacLevels[BF_CAT_RUNTIME_THOUGHTS_MAX][32];
} bf_cat_runtime_thoughts_st;

int catalog_runtime_models_set(dm_in const char *pcVendor, dm_in const char *pcCurrentModelID,
                               dm_in const bf_cat_runtime_model_st *pastModels,
                               dm_in uint32 u32Count);
bool_t catalog_runtime_models_get(dm_in const char *pcVendor, dm_out char *pcDefaultOut,
                                  dm_in size_t uDefCap, dm_out bf_cat_runtime_model_st *pastOut,
                                  dm_in uint32 u32Cap, dm_out uint32 *pu32CountOut);
int catalog_runtime_thoughts_set(dm_in const char *pcVendor,
                                 dm_in const bf_cat_runtime_thoughts_st *pstThoughts);
bool_t catalog_runtime_thoughts_get(dm_in const char *pcVendor,
                                    dm_out bf_cat_runtime_thoughts_st *pstOut);
void catalog_runtime_models_clear(void);
void catalog_runtime_models_clear_vendor(dm_in const char *pcVendorOpt);
uint32 catalog_resolve_context_window(dm_in const char *pcVendor, dm_in const char *pcModel);

/* BF-686: 运行时模型 TTL / CLI 指纹失效 / 共享 7937+5712 准入与防风暴节流 */
#define BF_CAT_MODEL_TTL_MS 1200000ULL
#define BF_CAT_FORCE_COOLDOWN_MS 45000ULL

typedef enum bf_cat_admit_state
{
  BF_CAT_ADMIT_RUN = 0,
  BF_CAT_ADMIT_PROBING = 1,
  BF_CAT_ADMIT_COOLDOWN = 2
} bf_cat_admit_state_et;

typedef struct bf_cat_admit_res
{
  bf_cat_admit_state_et eState;
  uint32 u32RetryAfterMs;
  uint64 u64SnapGen;
} bf_cat_admit_res_st;

typedef struct bf_cat_vendor_meta
{
  int64 i64UpdatedWallMs;
  bool_t bStale;
  bool_t bProbing;
  bool_t bThrottled;
  uint32 u32RetryAfterMs;
  uint64 u64PathGen;
} bf_cat_vendor_meta_st;

void catalog_refresh_policy_set(dm_in uint64 u64ModelTtlMs, dm_in uint64 u64ForceCooldownMs);
void catalog_refresh_bump_path_gen(dm_in const char *pcVendorOpt);
uint64 catalog_refresh_current_gen(dm_in const char *pcVendorOpt);
int catalog_refresh_try_admit(dm_in const char *pcVendorOpt, dm_in bool_t bForce,
                              dm_in bool_t bBypassCooldown, dm_out bf_cat_admit_res_st *pstOut);
void catalog_refresh_mark_done(dm_in const char *pcVendorOpt, dm_in uint64 u64SnapGen);
bool_t catalog_compute_cli_fingerprint(dm_in const bf_cat_probe_item_st *pstIt, dm_out char *pcOut,
                                       dm_in size_t uCap);
bool_t catalog_runtime_vendor_is_stale(dm_in const char *pcVendor);
void catalog_runtime_vendor_meta_get(dm_in const char *pcVendor,
                                     dm_out bf_cat_vendor_meta_st *pstOut);

/* 用量异步回调版、预算配置与聚合查询 */
int usage_record_turn_async(dm_in const bf_usage_turn_in_st *pstIn,
                            dm_in bf_usage_op_done_cb pfDone, dm_io void *pvUser);
int usage_budget_set(dm_in const bf_usage_budget_cfg_st *pstCfg, dm_in bf_usage_op_done_cb pfDone,
                     dm_io void *pvUser);
int usage_budget_get(dm_in const char *pcScopeType, dm_in int64 i64ScopeID,
                     dm_in const char *pcPeriod, dm_out bf_usage_budget_cfg_st *pstOut,
                     dm_out double *pdSpentUsdOut);
int usage_query_turns(dm_in int64 i64ProjID, dm_in const char *pcVendorOpt, dm_in int64 i64SinceMs,
                      dm_in int32 i32TzOffsetMin, dm_in uint32 u32Limit,
                      dm_in bf_usage_turns_cb pfDone, dm_io void *pvUser);
int usage_quota_get(dm_in const char *pcVendor, dm_in bool_t bForce, dm_in bf_usage_quota_cb pfDone,
                    dm_io void *pvUser);
int usage_quota_peek_cache(dm_in const char *pcVendor, dm_out bf_quota_info_st *pstOut);
int usage_quota_prewarm_available(void);
void usage_quota_patrol_start(dm_in const char *pcDataDir, dm_in const char *pcDeviceID);
int64 usage_quota_patrol_next_ms(void);
void usage_quota_on_exhausted(dm_in const char *pcVendor);
void usage_quota_set_proxy_provider(dm_in bf_usage_proxy_get_fn pfGetProxy, dm_io void *pvUser);
int usage_quota_parse_agy_json(dm_in const char *pcJson, dm_in size_t uLen,
                               dm_out bf_quota_info_st *pstOut);
int usage_quota_parse_codex_app_server_json(dm_in const char *pcJson, dm_in size_t uLen,
                                            dm_out bf_quota_info_st *pstOut);
int usage_quota_parse_claude_json(dm_in const char *pcJson, dm_in size_t uLen,
                                  dm_in const char *pcPlanOpt, dm_out bf_quota_info_st *pstOut);
void usage_quota_reset(void);
void usage_set_cooldown_hooks(dm_in bf_usage_cooldown_active_fn pfActive,
                              dm_in bf_usage_cooldown_mark_fn pfMark, dm_io void *pvUser);

/* 渠道配置（仅存 secret_ref，入口强检 0x04 敏感帧） */
void acct_provider_set_vault_hook(dm_in bf_acct_vault_upsert_fn pfVaultUpsert, dm_io void *pvUser);
int acct_provider_upsert_frame(dm_in uint8 u8FrameFlag, dm_io uint8 *pu8Payload,
                               dm_in size_t uPayloadLen, dm_in bf_usage_op_done_cb pfDone,
                               dm_io void *pvUser);
int acct_provider_delete(dm_in int64 i64ProviderID, dm_in bf_usage_op_done_cb pfDone,
                         dm_io void *pvUser);
int acct_provider_list(dm_in const char *pcVendorOpt, dm_in bf_acct_provider_list_cb pfDone,
                       dm_io void *pvUser);
int acct_provider_activate(dm_in int64 i64ProviderID, dm_in bf_usage_op_done_cb pfDone,
                           dm_io void *pvUser);

/* 资产管理（MCP/Skill/Prompt + 分配绑定 + 级联删除与 M3 墓碑通知） */
int acct_asset_upsert(dm_in const bf_acct_asset_in_st *pstIn, dm_in bf_acct_asset_id_cb pfDone,
                      dm_io void *pvUser);
int acct_asset_assign(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in int64 i64AssetID,
                      dm_in bool_t bEnabled, dm_in bf_usage_op_done_cb pfDone, dm_io void *pvUser);
int acct_asset_unassign(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in int64 i64AssetID,
                        dm_in bf_usage_op_done_cb pfDone, dm_io void *pvUser);
int acct_asset_list(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in bf_acct_asset_list_cb pfDone,
                    dm_io void *pvUser);
int acct_asset_delete(dm_in int64 i64AssetID, dm_in bf_usage_op_done_cb pfDone, dm_io void *pvUser);
uint32 catalog_skills_cache_list(dm_out bf_acct_asset_item_st *pastOut, dm_in uint32 u32Cap);
uint32 catalog_assets_for_bot(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in const char *pcKind,
                              dm_out bf_acct_asset_item_st *pastOut, dm_in uint32 u32Cap);
uint32 catalog_mcp_assets_for_bot(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                  dm_out bf_acct_asset_item_st *pastOut, dm_in uint32 u32Cap);
bool_t catalog_mcp_asset_find_by_name(dm_in const char *pcName,
                                      dm_out bf_acct_asset_item_st *pstOut);
bool_t bf_mcp_spec_has_plaintext_secret(dm_in const char *pcSpecJson);
int catalog_legacy_providers_snapshot_db(dm_in dm_db_st *pstDb,
                                         dm_out bf_acct_provider_item_st *pastOut,
                                         dm_in uint32 u32Cap, dm_out uint32 *pu32Cnt);
int usage_sync_asset_serialize_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                  dm_out char **ppcJsonOut);
int usage_sync_asset_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                              dm_in const char *pcJson);
int usage_sync_asset_delete_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid);
int usage_sync_asset_digest_db(dm_in dm_db_st *pstDb, dm_out char acShaHex[65],
                               dm_out uint32 *pu32LiveCount, dm_out char **ppcLiveUidsJson);
#define BF_USAGE_SYNC_DIGEST_UID_CAP 500u
#define BF_USAGE_SYNC_PAGE_LIMIT 500u

typedef struct bf_usage_sync_page_cursor
{
  int64 i64AfterCreatedMs;
  char acAfterTurnUid[128];
} bf_usage_sync_page_cursor_st;

int usage_sync_usage_serialize_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                  dm_out char **ppcJsonOut);
int usage_sync_usage_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                              dm_in const char *pcJson);
int usage_sync_usage_digest_db(dm_in dm_db_st *pstDb, dm_out char acShaHex[65],
                               dm_out uint32 *pu32LiveCount, dm_out char **ppcLiveUidsJson);
int usage_sync_usage_list_page_db(dm_in dm_db_st *pstDb,
                                  dm_in const bf_usage_sync_page_cursor_st *pstAfterOpt,
                                  dm_in uint32 u32Limit, dm_out char **ppcUidsJsonOut,
                                  dm_out uint32 *pu32CountOut,
                                  dm_out bf_usage_sync_page_cursor_st *pstNextOut,
                                  dm_out bool_t *pbHasMoreOut);
int usage_sync_budget_serialize_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                   dm_out char **ppcJsonOut);
int usage_sync_budget_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                               dm_in const char *pcJson);
int usage_sync_budget_digest_db(dm_in dm_db_st *pstDb, dm_out char acShaHex[65],
                                dm_out uint32 *pu32LiveCount, dm_out char **ppcLiveUidsJson);
void usage_sync_refresh_budgets_async(void);

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_USAGE_EXT_H */
