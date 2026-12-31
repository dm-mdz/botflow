/**
 ******************************************************************************
 * @file    bf_rpc_proxy_quota.c
 * @brief   BF-640 Track-640 跨主机额度查询与探测代理（4869 / 4880）：
 *          - target_device_id 为空/"local"/本机 ID 时返回 DM_FALSE 走本机执行（天然防环路）；
 *          - 远端目标经 Channel 2 (bf_svc_sync_rpc_call，支持星型中继) 透明转发；
 *          - 目标离线或超时时以 DM_OK 返回结构化非阻塞状态 JSON，不阻断本机额度展示。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.quota_proxy"

#include "bf_rpc_proxy_quota.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm/log.h>
#include <dm/mem.h>

#include <string.h>

#define BF_QUOTA_PROXY_TMO_MIN_MS 3000u
#define BF_QUOTA_PROXY_TMO_MAX_MS 25000u
#define BF_QUOTA_PROXY_GET_TMO_MS 12000u
#define BF_QUOTA_PROXY_PROBE_TMO_MS 25000u

typedef struct bf__quota_proxy_ctx
{
  char acTargetDev[BF_CLUSTER_DEV_ID_CAP];
  char acVendor[32];
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__quota_proxy_ctx_st;

static void bf__quota_proxy_emit_status(dm_in const char *pcTargetDev, dm_in const char *pcVendor,
                                        dm_in bool_t bOffline, dm_in bf_api_rpc_done_cb pfDone,
                                        dm_io void *pvUser)
{
  bf_jbuf_st stB;

  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_str(&stB, DM_FALSE, "device_id", (NULL != pcTargetDev) ? pcTargetDev : "");
  bf__jbuf_kv_str(&stB, DM_TRUE, "vendor", (NULL != pcVendor) ? pcVendor : "");
  bf__jbuf_kv_bool(&stB, DM_TRUE, "supported", DM_TRUE);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "valid", DM_FALSE);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "stale", DM_TRUE);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "offline", bOffline);
  if (DM_FALSE == bOffline)
  {
    bf__jbuf_kv_bool(&stB, DM_TRUE, "timed_out", DM_TRUE);
    bf__jbuf_kv_str(&stB, DM_TRUE, "data_source", "timeout");
    bf__jbuf_kv_str(&stB, DM_TRUE, "error_code", "TIMEOUT");
  }
  else
  {
    bf__jbuf_kv_str(&stB, DM_TRUE, "data_source", "offline");
    bf__jbuf_kv_str(&stB, DM_TRUE, "error_code", "DEVICE_OFFLINE");
  }
  bf__jbuf_append(&stB, ",\"buckets\":[]}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
}

static void bf__quota_proxy_on_resp(dm_in int iRc, dm_in const char *pcRespJson,
                                    dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__quota_proxy_ctx_st *pstC = (bf__quota_proxy_ctx_st *)pvUser;

  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK == iRc) && (NULL != pcRespJson) && (uRespLen > 0u))
  {
    bf__rpc_emit_done(pstC->pfDone, pstC->pvUser, DM_OK, pcRespJson, uRespLen);
  }
  else if (DM_NOT_FOUND == iRc)
  {
    bf__quota_proxy_emit_status(pstC->acTargetDev, pstC->acVendor, DM_TRUE, pstC->pfDone,
                                pstC->pvUser);
  }
  else
  {
    bf__quota_proxy_emit_status(pstC->acTargetDev, pstC->acVendor, DM_FALSE, pstC->pfDone,
                                pstC->pvUser);
  }
  dm_free_tag(pstC);
}

static uint32 bf__quota_proxy_clamp_tmo(dm_in const dm_json_val_t *pstRoot, dm_in bool_t bForce)
{
  uint64 u64Raw = dm_json_u64(pstRoot, "/timeout_ms", 0u);
  uint32 u32Eff = (DM_TRUE == bForce) ? BF_QUOTA_PROXY_PROBE_TMO_MS : BF_QUOTA_PROXY_GET_TMO_MS;

  if (u64Raw > 0u)
  {
    if (u64Raw < (uint64)BF_QUOTA_PROXY_TMO_MIN_MS)
    {
      u32Eff = BF_QUOTA_PROXY_TMO_MIN_MS;
    }
    else if (u64Raw > (uint64)BF_QUOTA_PROXY_TMO_MAX_MS)
    {
      u32Eff = BF_QUOTA_PROXY_TMO_MAX_MS;
    }
    else
    {
      u32Eff = (uint32)u64Raw;
    }
  }
  return u32Eff;
}

bool_t bf__rpc_try_proxy_acct_quota(dm_in uint32 u32LinkID, dm_in const dm_json_val_t *pstRoot,
                                    dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                    dm_out int *piRcOut)
{
  const char *pcTarget = NULL;
  const char *pcVendor = NULL;
  bool_t bForce = DM_FALSE;
  uint32 u32TmoMs = 0u;
  bf_jbuf_st stReq;
  bf__quota_proxy_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  *piRcOut = DM_OK;
  if (NULL == pstRoot)
  {
    return DM_FALSE;
  }
  pcTarget = dm_json_str(pstRoot, "/target_device_id", "");
  if ('\0' == pcTarget[0])
  {
    pcTarget = dm_json_str(pstRoot, "/device_id", "");
  }
  if (('\0' == pcTarget[0]) || (0 == strcmp(pcTarget, "local")) ||
      (0 == strcmp(pcTarget, g_stLocalRpc.acLocalDeviceID)))
  {
    return DM_FALSE;
  }
  pcVendor = dm_json_str(pstRoot, "/vendor", "");
  bForce = ((BF_RPC_ACCT_QUOTA_PROBE == u32LinkID) ||
            (DM_TRUE == dm_json_bool(pstRoot, "/force", DM_FALSE)))
               ? DM_TRUE
               : DM_FALSE;
  u32TmoMs = bf__quota_proxy_clamp_tmo(pstRoot, bForce);

  if (DM_FALSE == bf_svc_sync_has_authed_peer(pcTarget))
  {
    bf__quota_proxy_emit_status(pcTarget, pcVendor, DM_TRUE, pfDone, pvUser);
    *piRcOut = DM_OK;
    return DM_TRUE;
  }

  pstC = (bf__quota_proxy_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    *piRcOut = DM_ALLOC;
    return DM_TRUE;
  }
  bf_str_copy(pstC->acTargetDev, sizeof(pstC->acTargetDev), pcTarget);
  bf_str_copy(pstC->acVendor, sizeof(pstC->acVendor), pcVendor);
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;

  bf__jbuf_init(&stReq, 192u);
  bf__jbuf_append(&stReq, "{");
  bf__jbuf_kv_str(&stReq, DM_FALSE, "vendor", pcVendor);
  bf__jbuf_kv_str(&stReq, DM_TRUE, "target_device_id", pcTarget);
  bf__jbuf_kv_bool(&stReq, DM_TRUE, "force", bForce);
  bf__jbuf_kv_u64(&stReq, DM_TRUE, "timeout_ms", (uint64)u32TmoMs);
  bf__jbuf_append(&stReq, "}");
  if ((DM_TRUE == stReq.bOom) || (NULL == stReq.pcBuf))
  {
    bf__jbuf_fini(&stReq);
    dm_free_tag(pstC);
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    *piRcOut = DM_ALLOC;
    return DM_TRUE;
  }
  iRc = bf_svc_sync_rpc_call_peer_checked(pcTarget, u32LinkID, 0u, stReq.pcBuf, stReq.uLen,
                                          u32TmoMs, bf__quota_proxy_on_resp, pstC);
  bf__jbuf_fini(&stReq);
  if (DM_OK != iRc)
  {
    bool_t bOff = ((DM_NOT_FOUND == iRc) ||
                   ((DM_INVALID == iRc) && (DM_FALSE == bf_svc_sync_has_authed_peer(pcTarget))))
                      ? DM_TRUE
                      : DM_FALSE;
    dm_free_tag(pstC);
    bf__quota_proxy_emit_status(pcTarget, pcVendor, bOff, pfDone, pvUser);
  }
  *piRcOut = DM_OK;
  return DM_TRUE;
}
