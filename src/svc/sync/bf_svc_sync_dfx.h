/**
 ******************************************************************************
 * @file    bf_svc_sync_dfx.h
 * @brief   M3 同步传输层热路径 DFX 限频告警辅助（独立 7 桶，60s 限频防日志风暴）。
 ******************************************************************************
 */
#ifndef BF_SVC_SYNC_DFX_H
#define BF_SVC_SYNC_DFX_H

#include <dm/type.h>

#define BF_SYNC_DFX_RX_HELLO_REJECT 0u
#define BF_SYNC_DFX_RX_HELLO_BAD_SIG 1u
#define BF_SYNC_DFX_RX_BAD_HDR 2u
#define BF_SYNC_DFX_RX_OVER_LIMIT 3u
#define BF_SYNC_DFX_RX_UNAUTHED 4u
#define BF_SYNC_DFX_RX_OVERFLOW 5u
#define BF_SYNC_DFX_RX_ALLOC_FAIL 6u
#define BF_SYNC_DFX_RX_MAX 7u

void sync__tr_dfx_rx_warn(dm_in uint32 u32Kind, dm_in const char *pcPeerID,
                          dm_in const char *pcRemoteIp, dm_in uint64 u64ValA, dm_in uint64 u64ValB);

#endif /* BF_SVC_SYNC_DFX_H */
