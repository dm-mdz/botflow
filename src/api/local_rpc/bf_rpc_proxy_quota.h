/**
 ******************************************************************************
 * @file    bf_rpc_proxy_quota.h
 * @brief   BF-640 Track-640 跨主机额度查询与探测代理头（4869 acct.quota.get /
 *          4880 acct.quota.probe Channel 2 透明转发，零改动 bf_svc_quota.c）。
 ******************************************************************************
 */
#ifndef BF_RPC_PROXY_QUOTA_H
#define BF_RPC_PROXY_QUOTA_H

#include "bf_rpc_priv.h"

#ifdef __cplusplus
extern "C"
{
#endif

bool_t bf__rpc_try_proxy_acct_quota(dm_in uint32 u32LinkID, dm_in const dm_json_val_t *pstRoot,
                                    dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                    dm_out int *piRcOut);

#ifdef __cplusplus
}
#endif

#endif /* BF_RPC_PROXY_QUOTA_H */
