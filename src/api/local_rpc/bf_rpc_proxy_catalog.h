/**
 ******************************************************************************
 * @file    bf_rpc_proxy_catalog.h
 * @brief   BF-658 Per-device model catalog Channel-2 proxy (7937 catalog.list /
 *          5377 agent.vendor.list) with Primary hidden_model_keys overlay,
 *          graceful offline fallback, and 60s-RL DFX telemetry.
 ******************************************************************************
 */
#ifndef BF_RPC_PROXY_CATALOG_H
#define BF_RPC_PROXY_CATALOG_H

#include "bf_rpc_priv.h"

#ifdef __cplusplus
extern "C"
{
#endif

bool_t bf__rpc_try_proxy_catalog_for_device(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                            dm_in uint32 u32LinkID,
                                            dm_in const dm_json_val_t *pstRoot,
                                            dm_in bf__rpc_catalog_local_fn pfFallbackLocal,
                                            dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);

void bf__rpc_catalog_stamp_local_fields(dm_io bf_jbuf_st *pstB, dm_in bool_t bAnyLive);

#ifdef __cplusplus
}
#endif

#endif /* BF_RPC_PROXY_CATALOG_H */
