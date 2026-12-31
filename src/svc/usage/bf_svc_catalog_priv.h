/**
 ******************************************************************************
 * @file    bf_svc_catalog_priv.h
 * @brief   M6 模型目录与资产管理子模块内部桥接声明（严禁跨模块包含）。
 ******************************************************************************
 */
#ifndef BF_SVC_CATALOG_PRIV_H
#define BF_SVC_CATALOG_PRIV_H

#include "bf_svc_usage_priv.h"

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_CAT_ASSET_LIST_MAX 128u

bool_t cat__has_path_sep(dm_in const char *pcPath);
int cat__build_probe_env_for_exe(dm_in const char *pcExe, dm_out char ***pppcEnvOut);

void cat__notify_mcp_assign_changed(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                    dm_in int64 i64AssetID);

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_CATALOG_PRIV_H */
