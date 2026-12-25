/**
 ******************************************************************************
 * @file    bf_svc_catalog.h
 * @brief   M6 模型目录与用量统计服务公开入口头（转发至 bf_svc_usage_ext.h，
 *          并导出 BF-483 隐藏模型跨端持久化契约）。
 ******************************************************************************
 */
#ifndef BF_SVC_CATALOG_H
#define BF_SVC_CATALOG_H

#include "../usage/bf_svc_usage_ext.h"

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_CAT_HIDDEN_MODELS_MAX 256u
#define BF_CAT_MODEL_KEY_CAP 160u

/* BF-483: 隐藏模型键列表（"vendor:model_id"）内存读取与跨端持久化 */
uint32 catalog_hidden_models_get(dm_out char aacOut[][BF_CAT_MODEL_KEY_CAP], dm_in uint32 u32Cap);
int catalog_hidden_models_set(dm_in const char *const *ppcKeys, dm_in uint32 u32Cnt,
                              dm_in bf_usage_op_done_cb pfDone, dm_io void *pvUser);

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_CATALOG_H */
