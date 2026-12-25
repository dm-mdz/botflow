/**
 ******************************************************************************
 * @file    bf_svc_sync_dfx.c
 * @brief   M3 同步传输层热路径 DFX 限频告警实现（7 独立 60s 限频桶，0 密钥泄露）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.sync.tr"

#include "bf_svc_sync_dfx.h"
#include "common/bf_dfx_log.h"

static bf_dfx_rl_bucket_st s_astSyncRxWarnRl[BF_SYNC_DFX_RX_MAX];

void sync__tr_dfx_rx_warn(dm_in uint32 u32Kind, dm_in const char *pcPeerID,
                          dm_in const char *pcRemoteIp, dm_in uint64 u64ValA, dm_in uint64 u64ValB)
{
  static const char *const s_apcOps[BF_SYNC_DFX_RX_MAX] = {
      "SYNC_HELLO_REJECT", "SYNC_HELLO_BAD_SIG", "SYNC_RX_BAD_HDR",    "SYNC_RX_OVER_LIMIT",
      "SYNC_RX_UNAUTHED",  "SYNC_RX_OVERFLOW",   "SYNC_RX_ALLOC_FAIL",
  };
  const char *pcPeer = ((NULL != pcPeerID) && ('\0' != pcPeerID[0])) ? pcPeerID : "-";
  const char *pcIp = ((NULL != pcRemoteIp) && ('\0' != pcRemoteIp[0])) ? pcRemoteIp : "-";
  bf_dfx_ctx_st stDfx;

  if (u32Kind >= BF_SYNC_DFX_RX_MAX)
  {
    return;
  }
  stDfx = (bf_dfx_ctx_st){.pcOp = s_apcOps[u32Kind]};
  BF_DFX_WARN_RL(&s_astSyncRxWarnRl[u32Kind], BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                 "peer=%s ip=%s a=%llu b=%llu", pcPeer, pcIp, (unsigned long long)u64ValA,
                 (unsigned long long)u64ValB);
}
