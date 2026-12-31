/**
 ******************************************************************************
 * @file    bf_svc_usage.h
 * @brief   M6 模型目录与用量统计服务公开契约（唯一记账口、水位差分扣重与预算熔断闸门）。
 ******************************************************************************
 */
#ifndef BF_SVC_USAGE_H
#define BF_SVC_USAGE_H

#include <dm/errno.h>
#include <dm/type.h>
#include "bf_catalog_gen.h"
#include "common/bf_sync_ref_resolver.h"

#ifdef __cplusplus
extern "C"
{
#endif

typedef struct bf_usage_tokens
{
  int64 i64InputTokens;
  int64 i64OutputTokens;
  int64 i64CacheReadTokens;
  int64 i64CacheCreateTokens;
  int64 i64ReasoningTokens;
} bf_usage_tokens_st;

typedef struct bf_usage_turn_in
{
  int64 i64TurnID;
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TaskID;
  const char *pcDeviceID;
  const char *pcVendor;
  const char *pcModel;
  int64 i64ProviderID;
  const char *pcSessionKey;
  int64 i64RawInputTokens;
  int64 i64RawOutputTokens;
  int64 i64RawCacheReadTokens;
  int64 i64RawCacheCreateTokens;
  int64 i64RawReasoningTokens;
  double dUpstreamCostUsd;
  int64 i64StartMs;
  int64 i64FirstChunkMs;
  int64 i64EndMs;
  bool_t bAlreadyNormalized;
  const char *pcDataSource;
} bf_usage_turn_in_st;

typedef enum bf_budget_level
{
  BF_BUDGET_OK = 0,
  BF_BUDGET_WARN = 1,
  BF_BUDGET_BLOCKED = 2
} bf_budget_level_et;

typedef void (*bf_cat_probe_done_cb)(dm_in int iRc, dm_io void *pvUser);

typedef int (*bf_svc_usage_sync_cb)(dm_in const char *pcEntityType, dm_in const char *pcUid,
                                    dm_in const char *pcJsonOpt, dm_io void *pvUser);
typedef void (*bf_svc_usage_budget_alert_cb)(dm_in int64 i64ProjID, dm_in bf_budget_level_et eLevel,
                                             dm_in double dSpentUsd, dm_io void *pvUser);

typedef struct bf_svc_usage_hooks
{
  bf_svc_usage_sync_cb pfSyncNotify;
  bf_svc_usage_budget_alert_cb pfBudgetAlert;
  void *pvUser;
} bf_svc_usage_hooks_st;

int bf_svc_usage_init(dm_in const bf_svc_usage_hooks_st *pstHooks);
void bf_svc_usage_fini(void);
int bf_svc_usage_register_hooks(dm_in const bf_svc_usage_hooks_st *pstHooks);
void bf_svc_usage_set_ref_resolver(dm_in const bf_sync_ref_resolver_vtbl_st *pstVtbl);

const bf_cat_model_st *catalog_model_find(dm_in const char *pcVendor, dm_in const char *pcModelID);
double catalog_pricing(dm_in const char *pcVendor, dm_in const char *pcModel,
                       dm_in const bf_usage_tokens_st *pstTok);
int catalog_probe_local_clis(dm_in bf_cat_probe_done_cb pfDone, dm_io void *pvUser);
void catalog_probe_drain_shutdown(void);
int usage_record_turn(dm_in const bf_usage_turn_in_st *pstIn);
int budget_check_gate(dm_in int64 i64ProjID, dm_out bf_budget_level_et *peLevel);

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_USAGE_H */
