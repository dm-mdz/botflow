/**
 ******************************************************************************
 * @file    bf_biz_cluster_wiring.c
 * @brief   B5 集群默认跨业务钩子、设备身份持久化、本机算力探针回写、M6 资产同步
 *          注册及 M3/M7 同步传输层生命周期装配（归位 biz/cluster，严守 BF-ARCH-01）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.cluster.wiring"

#include "bf_biz_cluster_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/task/bf_biz_task.h"
#include "biz/voice/bf_biz_voice_asr.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/usage/bf_catalog_gen.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm/fs_util.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Channel 2 RPC ID（与 schema/rpc_api.json 对齐，L3 严禁反向包含 L4 头） */
#define BF_CL_RPC_DEV_PRIMARY_HANDOVER 6407u

static char g_acClwDataDir[512];

/* ==================== 设备身份解析与持久化（BF-357） ==================== */

static bool_t bf__clw_valid_dev_id(dm_in const char *pcID)
{
  size_t uLen = 0u;
  size_t uI = 0u;

  if ((NULL == pcID) || ('\0' == pcID[0]) || (0 == strcmp(pcID, "dev_local")))
  {
    return DM_FALSE;
  }
  uLen = strlen(pcID);
  if ((uLen < 6u) || (uLen > 56u))
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < uLen; uI++)
  {
    char c = pcID[uI];
    bool_t bOk = (((c >= 'a') && (c <= 'z')) || ((c >= 'A') && (c <= 'Z')) ||
                  ((c >= '0') && (c <= '9')) || ('-' == c) || ('_' == c))
                     ? DM_TRUE
                     : DM_FALSE;
    if (DM_FALSE == bOk)
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static void bf__clw_sanitize_host_slug(dm_in const char *pcHost, dm_out char *pcSlug,
                                       dm_in size_t uCap)
{
  size_t uI = 0u;
  size_t uOut = 0u;
  size_t uLimit = (uCap > 21u) ? 20u : ((uCap > 1u) ? (uCap - 1u) : 0u);

  if ((NULL == pcSlug) || (0u == uCap))
  {
    return;
  }
  pcSlug[0] = '\0';
  if (NULL == pcHost)
  {
    bf_str_copy(pcSlug, uCap, "host");
    return;
  }
  for (uI = 0u; ('\0' != pcHost[uI]) && (uOut < uLimit); uI++)
  {
    char c = pcHost[uI];
    if ('.' == c)
    {
      break;
    }
    if ((c >= 'A') && (c <= 'Z'))
    {
      c = (char)(c + ('a' - 'A'));
    }
    if (((c >= 'a') && (c <= 'z')) || ((c >= '0') && (c <= '9')))
    {
      pcSlug[uOut++] = c;
    }
    else if ((('-' == c) || ('_' == c) || (' ' == c)) && (uOut > 0u) && ('-' != pcSlug[uOut - 1u]))
    {
      pcSlug[uOut++] = '-';
    }
  }
  while ((uOut > 0u) && ('-' == pcSlug[uOut - 1u]))
  {
    uOut--;
  }
  pcSlug[uOut] = '\0';
  if (0u == uOut)
  {
    bf_str_copy(pcSlug, uCap, "host");
  }
}

static bool_t bf__clw_try_load_dev_id(dm_in const char *pcPath, dm_out char *pcDevIdOut,
                                      dm_in size_t uDevIdCap)
{
  char *pcSaved = NULL;
  size_t uSavedLen = 0u;

  if ((DM_OK != dm_fs_read_file(pcPath, 128u, &pcSaved, &uSavedLen)) || (NULL == pcSaved))
  {
    return DM_FALSE;
  }
  while ((uSavedLen > 0u) &&
         (('\n' == pcSaved[uSavedLen - 1u]) || ('\r' == pcSaved[uSavedLen - 1u]) ||
          (' ' == pcSaved[uSavedLen - 1u]) || ('\t' == pcSaved[uSavedLen - 1u])))
  {
    pcSaved[--uSavedLen] = '\0';
  }
  if (DM_TRUE == bf__clw_valid_dev_id(pcSaved))
  {
    bf_str_copy(pcDevIdOut, uDevIdCap, pcSaved);
    dm_free_tag(pcSaved);
    return DM_TRUE;
  }
  dm_free_tag(pcSaved);
  return DM_FALSE;
}

void bf_cluster_resolve_device_identity(dm_in const char *pcDataDir,
                                        dm_in const char *pcCliDeviceID, dm_out char *pcDevIdOut,
                                        dm_in size_t uDevIdCap, dm_out char *pcNameOut,
                                        dm_in size_t uNameCap)
{
  char acHost[128];
  size_t uHostLen = sizeof(acHost);
  char acPath[640];
  char acSlug[32];
  uint8 au8Rand[4];

  memset(acHost, 0, sizeof(acHost));
  if ((NULL != pcDataDir) && ('\0' != pcDataDir[0]))
  {
    bf_str_copy(g_acClwDataDir, sizeof(g_acClwDataDir), pcDataDir);
  }
  if ((0 != dm_os_gethostname(acHost, &uHostLen)) || ('\0' == acHost[0]))
  {
    bf_str_copy(acHost, sizeof(acHost), "botflow-host");
  }
  else
  {
    char *pcDot = strchr(acHost, '.');
    if ((NULL != pcDot) && (pcDot > acHost))
    {
      *pcDot = '\0';
    }
  }

  if ((NULL != pcCliDeviceID) && ('\0' != pcCliDeviceID[0]) &&
      (0 != strcmp(pcCliDeviceID, "dev_local")))
  {
    bf_str_copy(pcDevIdOut, uDevIdCap, pcCliDeviceID);
    bf_str_copy(pcNameOut, uNameCap, pcCliDeviceID);
    return;
  }

  bf_str_copy(pcNameOut, uNameCap, acHost);
  memset(acPath, 0, sizeof(acPath));
  if ((NULL != pcDataDir) && ('\0' != pcDataDir[0]))
  {
    (void)snprintf(acPath, sizeof(acPath), "%s/device_id", pcDataDir);
    if (DM_TRUE == bf__clw_try_load_dev_id(acPath, pcDevIdOut, uDevIdCap))
    {
      return;
    }
  }

  bf__clw_sanitize_host_slug(acHost, acSlug, sizeof(acSlug));
  memset(au8Rand, 0, sizeof(au8Rand));
  (void)dm_crypto_random(au8Rand, sizeof(au8Rand));
  (void)snprintf(pcDevIdOut, uDevIdCap, "dev_%s_%02x%02x%02x%02x", acSlug, (unsigned)au8Rand[0],
                 (unsigned)au8Rand[1], (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  if ('\0' != acPath[0])
  {
    (void)dm_fs_write_atomic(acPath, pcDevIdOut, strlen(pcDevIdOut), 0600);
  }
}

/* ==================== B5 默认跨业务钩子（B1/B2/B3） ==================== */

static int bf__clw_bot_get(dm_in int64 i64BotID, dm_out bf_cluster_bot_info_st *pstOut,
                           dm_io void *pvUser)
{
  int iRc = DM_OK;
  (void)pvUser;
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->i64BotID = i64BotID;
  iRc =
      bf_chat_bot_get_exec_info(i64BotID, pstOut->acExecDeviceID, sizeof(pstOut->acExecDeviceID),
                                &pstOut->i64BindEpoch, pstOut->acVendor, sizeof(pstOut->acVendor));
  if (DM_OK == iRc)
    pstOut->bTurnRunning = ((DM_TRUE == bf_chat_bot_has_active_turn(i64BotID)) ||
                            (bf_cluster_rturn_out_turn_for_bot(i64BotID, NULL) > 0))
                               ? DM_TRUE
                               : DM_FALSE;
  return iRc;
}

static int bf__clw_bot_commit(dm_in int64 i64BotID, dm_in const char *pcTargetDevID,
                              dm_in bool_t bHasExp, dm_in int64 i64Exp, dm_out int64 *pi64NewEpoch,
                              dm_io void *pvUser)
{
  char acCur[BF_CLUSTER_DEV_ID_CAP], acVen[32];
  int64 i64Cur = 0;
  int iRc =
      bf_chat_bot_get_exec_info(i64BotID, acCur, sizeof(acCur), &i64Cur, acVen, sizeof(acVen));
  (void)pvUser;
  if (DM_OK != iRc)
    return iRc;
  if ((DM_TRUE == bHasExp) && (i64Exp != i64Cur))
    return BF_CLUSTER_E_STALE_EPOCH;
  iRc = bf_chat_bot_commit_exec_switch(i64BotID, pcTargetDevID, i64Cur, NULL, NULL);
  if ((DM_OK == iRc) && (NULL != pi64NewEpoch))
    *pi64NewEpoch = i64Cur + 1;
  return iRc;
}

static int bf__clw_bot_commit_async(dm_in int64 i64BotID, dm_in const char *pcTargetDevID,
                                    dm_in bool_t bHasExp, dm_in int64 i64Exp,
                                    dm_in bf_cluster_bot_commit_done_fn pfDone,
                                    dm_io void *pvDoneUser, dm_io void *pvUser)
{
  char acCur[BF_CLUSTER_DEV_ID_CAP], acVen[32];
  int64 i64Cur = 0;
  int iRc =
      bf_chat_bot_get_exec_info(i64BotID, acCur, sizeof(acCur), &i64Cur, acVen, sizeof(acVen));
  (void)pvUser;
  if (DM_OK != iRc)
    return iRc;
  if ((DM_TRUE == bHasExp) && (i64Exp != i64Cur))
    return BF_CLUSTER_E_STALE_EPOCH;
  return bf_chat_bot_commit_exec_switch(i64BotID, pcTargetDevID, i64Cur, pfDone, pvDoneUser);
}

static int bf__clw_bot_mirror_commit(dm_in int64 i64BotID, dm_in const char *pcTargetDevID,
                                     dm_in int64 i64BindEpoch,
                                     dm_in bf_cluster_bot_commit_done_fn pfDone,
                                     dm_io void *pvDoneUser, dm_io void *pvUser)
{
  (void)pvUser;
  if (i64BindEpoch <= 0)
    return DM_INVALID;
  return bf_chat_bot_commit_exec_switch(i64BotID, pcTargetDevID, -i64BindEpoch, pfDone, pvDoneUser);
}

static int bf__clw_flush_sync_all(dm_in bf_cluster_sync_flush_done_fn pfDone,
                                  dm_io void *pvDoneUser, dm_io void *pvUser)
{
  (void)pvUser;
  return sync_flush_async(NULL, pfDone, pvDoneUser);
}

static int bf__clw_bot_wake(dm_in int64 i64BotID, dm_out uint32 *pu32Disp, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL != pu32Disp)
    *pu32Disp = 0u;
  return bf_chat_wake_dispatch_queued(0, i64BotID, NULL, NULL);
}

static int bf__clw_check_ws_path(dm_in int64 i64ProjID, dm_in const char *pcProjUID,
                                 dm_in int64 i64BotID, dm_in const char *pcDev,
                                 dm_in const char *pcPath, dm_io void *pvUser)
{
  char acReal[BF_WS_PATH_CAP];
  (void)i64ProjID;
  (void)pvUser;
  return bf_ws_check_path_in_workspace(pcProjUID, i64BotID, pcDev, pcPath, acReal, sizeof(acReal));
}

static void bf__clw_on_primary_promoted(dm_in uint64 u64Epoch, dm_io void *pvUser)
{
  (void)u64Epoch;
  (void)pvUser;
  (void)bf_task_sched_reload_primary();
}

typedef struct bf__clw_handover_ctx
{
  char acTargetDevID[BF_CLUSTER_DEV_ID_CAP];
  uint64 u64ExpectedEpoch;
  uint64 u64Gen;
} bf__clw_handover_ctx_st;

static void bf__clw_fwd_handover_done(dm_in int iRc, dm_in const char *pcRespJson,
                                      dm_in size_t uRespLen, dm_io void *pvUser)
{
  (void)pcRespJson;
  (void)uRespLen;
  (void)pvUser;
  if (DM_OK != iRc)
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "HANDOVER_FWD_FAIL", .i32Rc = iRc}), NULL);
  }
}

static bf_dfx_rl_bucket_st s_stClHandoverFailRl;

void bf__cluster_dfx_handover(dm_in bool_t bOk, dm_in int iRc, dm_in const char *pcMode,
                              dm_in const char *pcTargetDev, dm_in uint64 u64Epoch,
                              dm_in const char *pcReason)
{
  bf_dfx_ctx_st stCtx;
  const char *pcFrom = ('\0' != g_stCluster.stStatus.acLocalDeviceID[0])
                           ? g_stCluster.stStatus.acLocalDeviceID
                           : "unknown";
  const char *pcM = (NULL != pcMode) ? pcMode : "handover";
  const char *pcT = ((NULL != pcTargetDev) && ('\0' != pcTargetDev[0])) ? pcTargetDev : "none";
  const char *pcR = (NULL != pcReason) ? pcReason : ((DM_TRUE == bOk) ? "ok" : "error");

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.pcOp = (DM_TRUE == bOk) ? "PRIMARY_HANDOVER" : "PRIMARY_HANDOVER_FAIL";
  stCtx.i32Rc = (int32)iRc;
  if (DM_TRUE == bOk)
  {
    bf_dfx_log_emit(DM_LOG_LEVEL_INFO, "CLUSTER", __FILE__, __LINE__, &stCtx,
                    "mode=%s from=%s target=%s epoch=%llu reason=%s", pcM, pcFrom, pcT,
                    (unsigned long long)u64Epoch, pcR);
  }
  else
  {
    bf_dfx_log_emit_rl(DM_LOG_LEVEL_ERROR, "CLUSTER", __FILE__, __LINE__, &s_stClHandoverFailRl,
                       BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stCtx,
                       "mode=%s from=%s target=%s epoch=%llu reason=%s", pcM, pcFrom, pcT,
                       (unsigned long long)u64Epoch, pcR);
  }
}

static int bf__clw_forward_handover(dm_in const char *pcPrimaryDevID,
                                    dm_in const char *pcTargetDevID, dm_in bool_t bWaitIdle,
                                    dm_io void *pvUser)
{
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstObj = NULL;
  char *pcJson = NULL;
  size_t uLen = 0u;
  int iRc = DM_OK;

  (void)pvUser;
  if ((NULL == pcPrimaryDevID) || ('\0' == pcPrimaryDevID[0]) || (NULL == pcTargetDevID) ||
      ('\0' == pcTargetDevID[0]))
    return DM_INVALID;
  if ((bf_svc_sync_transport_port() > 0u) &&
      (DM_FALSE == bf_svc_sync_has_authed_peer(pcPrimaryDevID)))
  {
    bf__cluster_dfx_handover(DM_FALSE, BF_CLUSTER_E_DEVICE_OFFLINE, "handover_fwd", pcPrimaryDevID,
                             g_stCluster.stStatus.u64ClusterEpoch, "primary_peer_offline");
    return BF_CLUSTER_E_DEVICE_OFFLINE;
  }
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
    return DM_ALLOC;
  pstObj = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstObj);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "target_device_id", pcTargetDevID);
  (void)dm_json_mut_obj_add_bool(pstDoc, pstObj, "wait_idle", bWaitIdle);
  pcJson = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcJson)
    return DM_ALLOC;
  iRc = bf_svc_sync_rpc_call_peer_checked(pcPrimaryDevID, BF_CL_RPC_DEV_PRIMARY_HANDOVER, 0u,
                                          pcJson, uLen, BF_CLUSTER_HANDOVER_TMO_MS,
                                          bf__clw_fwd_handover_done, NULL);
  dm_json_free(pcJson);
  return iRc;
}

static void bf__clw_on_accept_promote_done(dm_in int iRc, dm_in const char *pcRespJson,
                                           dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__clw_handover_ctx_st *pstC = (bf__clw_handover_ctx_st *)pvUser;
  bool_t bOk = DM_FALSE;
  uint64 u64NewEpoch = 0u;

  if (NULL == pstC)
    return;
  if ((DM_TRUE != g_stCluster.bInited) ||
      (BF_CROLE_HANDOVER_FREEZING != g_stCluster.stStatus.eRole) ||
      (pstC->u64Gen != g_stCluster.u64HandoverGen))
  {
    dm_free_tag(pstC);
    return;
  }
  if ((DM_OK == iRc) && (NULL != pcRespJson) && (uRespLen > 0u))
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstDoc = dm_json_read(pcRespJson, uRespLen, 8192u, &iErr);
    if (NULL != pstDoc)
    {
      const dm_json_val_t *pstR = dm_json_doc_root(pstDoc);
      bOk = dm_json_bool(pstR, "/ok", DM_FALSE);
      u64NewEpoch = dm_json_u64(pstR, "/cluster_epoch", 0u);
      dm_json_doc_free(pstDoc);
    }
  }
  if ((DM_OK == iRc) && (DM_TRUE == bOk) && (u64NewEpoch > pstC->u64ExpectedEpoch))
  {
    if (DM_OK != bf_cluster_handover_ack(pstC->acTargetDevID, u64NewEpoch))
    {
      bf__cluster_rollback_handover("handover_ack_failed");
    }
  }
  else
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "HANDOVER_PROMOTE_REJECT", .i32Rc = iRc}),
                "target=%s ok=%d epoch=%llu", pstC->acTargetDevID, (int)bOk,
                (unsigned long long)u64NewEpoch);
    bf__cluster_rollback_handover("accept_promote_failed");
  }
  dm_free_tag(pstC);
}

static void bf__clw_on_flush_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__clw_handover_ctx_st *pstC = (bf__clw_handover_ctx_st *)pvUser;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstObj = NULL;
  char *pcJson = NULL;
  size_t uLen = 0u;
  int iCallRc = DM_OK;

  if (NULL == pstC)
  {
    return;
  }
  if ((DM_TRUE != g_stCluster.bInited) ||
      (BF_CROLE_HANDOVER_FREEZING != g_stCluster.stStatus.eRole) ||
      (pstC->u64Gen != g_stCluster.u64HandoverGen))
  {
    dm_free_tag(pstC);
    return;
  }
  if (DM_OK != iRc)
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "HANDOVER_FLUSH_FAIL", .i32Rc = iRc}), "target=%s",
                pstC->acTargetDevID);
    bf__cluster_rollback_handover("sync_flush_failed");
    dm_free_tag(pstC);
    return;
  }
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    bf__cluster_rollback_handover("oom");
    dm_free_tag(pstC);
    return;
  }
  pstObj = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstObj);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "action", "accept_promote");
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "target_device_id", pstC->acTargetDevID);
  (void)dm_json_mut_obj_add_u64(pstDoc, pstObj, "expected_epoch", pstC->u64ExpectedEpoch);
  pcJson = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcJson)
  {
    bf__cluster_rollback_handover("oom");
    dm_free_tag(pstC);
    return;
  }
  iCallRc = bf_svc_sync_rpc_call_peer_checked(pstC->acTargetDevID, BF_CL_RPC_DEV_PRIMARY_HANDOVER,
                                              0u, pcJson, uLen, BF_CLUSTER_HANDOVER_TMO_MS,
                                              bf__clw_on_accept_promote_done, pstC);
  dm_json_free(pcJson);
  if (DM_OK != iCallRc)
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "HANDOVER_SEND_FAIL", .i32Rc = iCallRc}), "target=%s",
                pstC->acTargetDevID);
    bf__cluster_rollback_handover("accept_promote_send_failed");
    dm_free_tag(pstC);
  }
}

int bf__cluster_default_flush_sync(dm_in const char *pcTargetDevID, dm_io void *pvUser)
{
  bf__clw_handover_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  (void)pvUser;
  if ((NULL == pcTargetDevID) || ('\0' == pcTargetDevID[0]))
  {
    return DM_INVALID;
  }
  pstC = (bf__clw_handover_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    bf__cluster_rollback_handover("oom");
    return DM_ALLOC;
  }
  bf_str_copy(pstC->acTargetDevID, sizeof(pstC->acTargetDevID), pcTargetDevID);
  pstC->u64ExpectedEpoch = g_stCluster.stStatus.u64ClusterEpoch;
  pstC->u64Gen = g_stCluster.u64HandoverGen;
  iRc = sync_flush_async(pcTargetDevID, bf__clw_on_flush_done, pstC);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstC);
    bf__cluster_rollback_handover("flush_submit_failed");
  }
  return iRc;
}

static void bf__clw_on_probe_updated(dm_io void *pvUser)
{
  (void)pvUser;
  bf_cluster_sync_local_harnesses();
}

void bf_cluster_wire_default_opt(dm_io bf_biz_cluster_opt_st *pstOpt)
{
  if (NULL == pstOpt)
    return;
  catalog_probe_set_on_updated_hook(bf__clw_on_probe_updated, NULL);
  if (NULL == pstOpt->pfBotGetInfo)
    pstOpt->pfBotGetInfo = bf__clw_bot_get;
  if (NULL == pstOpt->pfBotCommitSwitch)
    pstOpt->pfBotCommitSwitch = bf__clw_bot_commit;
  if (NULL == pstOpt->pfBotCommitSwitchAsync)
    pstOpt->pfBotCommitSwitchAsync = bf__clw_bot_commit_async;
  if (NULL == pstOpt->pfBotMirrorCommit)
    pstOpt->pfBotMirrorCommit = bf__clw_bot_mirror_commit;
  if (NULL == pstOpt->pfFlushSyncAll)
    pstOpt->pfFlushSyncAll = bf__clw_flush_sync_all;
  if (NULL == pstOpt->pfBotWakeQueued)
    pstOpt->pfBotWakeQueued = bf__clw_bot_wake;
  if (NULL == pstOpt->pfCheckWorkspacePath)
    pstOpt->pfCheckWorkspacePath = bf__clw_check_ws_path;
  if (NULL == pstOpt->pfOnPrimaryPromoted)
    pstOpt->pfOnPrimaryPromoted = bf__clw_on_primary_promoted;
  if (NULL == pstOpt->pfForwardHandover)
    pstOpt->pfForwardHandover = bf__clw_forward_handover;
  if (NULL == pstOpt->pfFlushSync)
    pstOpt->pfFlushSync = bf__cluster_default_flush_sync;
}

/* ==================== 本机算力探针回写至本节点 ==================== */

static void bf__clw_buf_append(dm_io char *pcBuf, dm_in size_t uCap, dm_io size_t *puPos,
                               dm_in const char *pcStr, dm_in size_t uLen)
{
  if ((NULL == pcBuf) || (NULL == puPos) || (NULL == pcStr) || (*puPos + 1u >= uCap))
    return;
  if (uLen > (uCap - 1u - *puPos))
    uLen = uCap - 1u - *puPos;
  if (uLen > 0u)
  {
    memcpy(pcBuf + *puPos, pcStr, uLen);
    *puPos += uLen;
  }
  pcBuf[*puPos] = '\0';
}

static void bf__clw_append_harness_obj(dm_io char *pcBuf, dm_in size_t uCap, dm_io size_t *puPos,
                                       dm_io uint32 *pu32Out, dm_in const char *pcVendor,
                                       dm_in const char *pcVersion, dm_in const char *pcBin)
{
  dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
  dm_json_mut_val_t *pstObj = NULL;
  char *pcItem = NULL;
  size_t uItemLen = 0u;
  if (NULL == pstDoc)
    return;
  pstObj = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstObj);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "vendor", (NULL != pcVendor) ? pcVendor : "");
  (void)dm_json_mut_obj_add_bool(pstDoc, pstObj, "enabled", DM_TRUE);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "status", "ok");
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "version", (NULL != pcVersion) ? pcVersion : "");
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "bin", (NULL != pcBin) ? pcBin : "");
  pcItem = dm_json_write(pstDoc, &uItemLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcItem)
    return;
  if (*pu32Out > 0u)
    bf__clw_buf_append(pcBuf, uCap, puPos, ",", 1u);
  bf__clw_buf_append(pcBuf, uCap, puPos, pcItem, uItemLen);
  dm_json_free(pcItem);
  (*pu32Out)++;
}

void bf_cluster_sync_local_harnesses(void)
{
  bf_cat_probe_item_st astItems[16];
  uint32 u32Cnt = catalog_probe_results_get(astItems, (uint32)ARRAY_SIZE(astItems));
  char acBuf[BF_CLUSTER_HARNESS_CAP];
  bool_t abEmitted[BF_VENDOR_COUNT];
  size_t uPos = 0u;
  uint32 u32Out = 0u;
  uint32 u32I = 0u;
  uint32 u32V = 0u;

  if (0u == u32Cnt)
  {
    bf_cluster_node_st stCur;
    if ((DM_OK == bf_cluster_node_get(g_stCluster.stStatus.acLocalDeviceID, &stCur)) &&
        ('\0' != stCur.acHarnessesJson[0]) && (0 != strcmp(stCur.acHarnessesJson, "[]")))
      return;
  }
  memset(abEmitted, 0, sizeof(abEmitted));
  acBuf[0] = '\0';
  bf__clw_buf_append(acBuf, sizeof(acBuf), &uPos, "[", 1u);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if ((DM_TRUE != astItems[u32I].bAvailable) || (DM_TRUE == astItems[u32I].bTimedOut) ||
        (0 != astItems[u32I].iExitCode))
      continue;
    bf__clw_append_harness_obj(acBuf, sizeof(acBuf), &uPos, &u32Out, astItems[u32I].acVendorID,
                               astItems[u32I].acVersion, astItems[u32I].acResolvedPath);
    for (u32V = 0u; u32V < BF_VENDOR_COUNT; u32V++)
      if (0 == strcmp(g_astBfVendors[u32V].pcID, astItems[u32I].acVendorID))
        abEmitted[u32V] = DM_TRUE;
  }
  for (u32V = 0u; u32V < BF_VENDOR_COUNT; u32V++)
  {
    if ((DM_TRUE != abEmitted[u32V]) && ((0u == g_astBfVendors[u32V].u32ProbeBinCount) ||
                                         (0 == strcmp(g_astBfVendors[u32V].pcID, "deepseek"))))
      bf__clw_append_harness_obj(acBuf, sizeof(acBuf), &uPos, &u32Out, g_astBfVendors[u32V].pcID,
                                 "api_key", "");
  }
  bf__clw_buf_append(acBuf, sizeof(acBuf), &uPos, "]", 1u);
  (void)bf_cluster_local_harnesses_update(acBuf);
}

void bf__cluster_wd_sweep_heartbeats(dm_in int64 i64NowWallMs)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_CLUSTER_NODE_MAX; u32I++)
  {
    bf_cluster_node_st *pstN = &g_stCluster.astNodes[u32I].stNode;
    if ((DM_TRUE != g_stCluster.astNodes[u32I].bUsed) || (DM_TRUE != pstN->bOnline))
    {
      continue;
    }
    if (0 == strcmp(pstN->acDeviceID, g_stCluster.stStatus.acLocalDeviceID))
    {
      pstN->i64LastSeenMs = i64NowWallMs;
      if ((g_stCluster.astNodes[u32I].i64LastSavedMs <= 0) ||
          (i64NowWallMs < g_stCluster.astNodes[u32I].i64LastSavedMs) ||
          ((i64NowWallMs - g_stCluster.astNodes[u32I].i64LastSavedMs) >= 60000LL))
      {
        g_stCluster.astNodes[u32I].i64LastSavedMs = i64NowWallMs;
        (void)bf__cluster_submit_save_node(pstN);
      }
      continue;
    }
    if ((i64NowWallMs > pstN->i64LastSeenMs) &&
        ((i64NowWallMs - pstN->i64LastSeenMs) > (int64)BF_CLUSTER_OFFLINE_MS))
    {
      pstN->bOnline = DM_FALSE;
      pstN->i64UpdatedMs = i64NowWallMs;
      g_stCluster.astNodes[u32I].i64LastSavedMs = i64NowWallMs;
      (void)bf__cluster_submit_save_node(pstN);
      bf__cluster_emit_node_offline(pstN->acDeviceID);
    }
  }
}

void bf__cluster_wd_check_handover_timeout(dm_in uint64 u64NowMonoMs)
{
  dm_json_mut_doc_t *pstDoc = NULL;
  char acTarget[BF_CLUSTER_DEV_ID_CAP];

  if ((BF_CROLE_HANDOVER_FREEZING != g_stCluster.stStatus.eRole) ||
      (u64NowMonoMs < g_stCluster.u64HandoverStartMonoMs) ||
      ((u64NowMonoMs - g_stCluster.u64HandoverStartMonoMs) < (uint64)BF_CLUSTER_HANDOVER_TMO_MS))
  {
    return;
  }
  bf_str_copy(acTarget, sizeof(acTarget), g_stCluster.stStatus.acHandoverTarget);
  bf__cluster_dfx_handover(DM_FALSE, DM_TIMEOUT, "handover_timeout", acTarget,
                           g_stCluster.stStatus.u64ClusterEpoch, "handover_timeout_10s");
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL != pstDoc)
  {
    dm_json_mut_val_t *pstObj = dm_json_mut_obj(pstDoc);
    dm_json_mut_set_root(pstDoc, pstObj);
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "event", "handover_rollback");
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "target_device_id", acTarget);
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "reason", "handover_timeout_10s");
  }
  g_stCluster.stStatus.eRole = BF_CROLE_PRIMARY;
  g_stCluster.stStatus.bWriteFrozen = DM_FALSE;
  bf_str_copy(g_stCluster.stStatus.acHandoverState, sizeof(g_stCluster.stStatus.acHandoverState),
              "idle");
  g_stCluster.stStatus.acHandoverTarget[0] = '\0';
  g_stCluster.u64HandoverStartMonoMs = 0u;
  g_stCluster.u64HandoverGen++;
  bf__cluster_emit_mut_doc(BF_CLUSTER_TOPIC_DEV, "handover_rollback", pstDoc);
}

static void bf__cluster_wd_promote_self_primary(dm_in const char *pcWinner)
{
  uint64 u64NextEpoch = g_stCluster.stStatus.u64ClusterEpoch + 1u;

  g_stCluster.stStatus.eRole = BF_CROLE_CANDIDATE;
  g_stCluster.stStatus.u64VotedEpoch = u64NextEpoch;
  bf_str_copy(g_stCluster.stStatus.acVotedFor, sizeof(g_stCluster.stStatus.acVotedFor), pcWinner);
  g_stCluster.stStatus.u64ClusterEpoch = u64NextEpoch;
  bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
              sizeof(g_stCluster.stStatus.acPrimaryDeviceID), pcWinner);
  g_stCluster.stStatus.eRole = BF_CROLE_PRIMARY;
  g_stCluster.stStatus.bWriteFrozen = DM_FALSE;
  g_stCluster.u64PrimaryLostSinceMonoMs = 0u;
  g_stCluster.bOutageBannerEmitted = DM_FALSE;
  sched_set_primary(DM_TRUE, u64NextEpoch);
  bf_svc_sync_set_epoch(u64NextEpoch, DM_TRUE);
  bf_svc_sync_set_primary(g_stCluster.stStatus.acPrimaryDeviceID);
  (void)bf__cluster_submit_save_state();
  if (NULL != g_stCluster.stOpt.pfOnPrimaryPromoted)
  {
    g_stCluster.stOpt.pfOnPrimaryPromoted(u64NextEpoch, g_stCluster.stOpt.pvUser);
  }
  bf__cluster_emit_role_changed("PRIMARY", u64NextEpoch, pcWinner);
}

void bf__cluster_wd_check_primary_outage(dm_in uint64 u64NowMonoMs)
{
  bf__cluster_node_slot_st *pstPrimary = NULL;
  uint64 u64LostMs = 0u;

  if (BF_CROLE_FOLLOWER_SYNCED != g_stCluster.stStatus.eRole)
  {
    return;
  }
  pstPrimary = bf__cluster_find_node(g_stCluster.stStatus.acPrimaryDeviceID);
  if ((NULL != pstPrimary) && (DM_TRUE == pstPrimary->stNode.bOnline))
  {
    g_stCluster.u64PrimaryLostSinceMonoMs = 0u;
    g_stCluster.bOutageBannerEmitted = DM_FALSE;
    return;
  }
  if (0u == g_stCluster.u64PrimaryLostSinceMonoMs)
  {
    g_stCluster.u64PrimaryLostSinceMonoMs = u64NowMonoMs;
  }
  u64LostMs = (u64NowMonoMs >= g_stCluster.u64PrimaryLostSinceMonoMs)
                  ? (u64NowMonoMs - g_stCluster.u64PrimaryLostSinceMonoMs)
                  : 0u;
  if ((DM_FALSE == g_stCluster.bOutageBannerEmitted) &&
      (u64LostMs >= (uint64)BF_CLUSTER_BANNER_DELAY_MS))
  {
    dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
    g_stCluster.bOutageBannerEmitted = DM_TRUE;
    if (NULL != pstDoc)
    {
      dm_json_mut_val_t *pstObj = dm_json_mut_obj(pstDoc);
      dm_json_mut_set_root(pstDoc, pstObj);
      (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "primary_device_id",
                                    g_stCluster.stStatus.acPrimaryDeviceID);
      (void)dm_json_mut_obj_add_u64(pstDoc, pstObj, "lost_ms", u64LostMs);
      (void)dm_json_mut_obj_add_u64(pstDoc, pstObj, "outage_timeout_sec",
                                    (uint64)g_stCluster.stStatus.u32OutageTimeoutSec);
      bf__cluster_emit_mut_doc(BF_CLUSTER_TOPIC_DEV, "primary_outage_banner", pstDoc);
    }
  }
  if ((0 != strcmp(g_stCluster.stStatus.acPolicyMode, "manual_only")) &&
      (g_stCluster.stOpt.u32LocalRoleTier >= BF_ROLE_TIER_LAPTOP) &&
      (u64LostMs >= ((uint64)g_stCluster.stStatus.u32OutageTimeoutSec * 1000ull)))
  {
    char acWinner[BF_CLUSTER_DEV_ID_CAP];
    g_stCluster.stStatus.eRole = BF_CROLE_PREVOTE;
    if ((DM_OK == bf_cluster_elect_winner(acWinner, sizeof(acWinner))) &&
        (0 == strcmp(acWinner, g_stCluster.stStatus.acLocalDeviceID)))
    {
      bf__cluster_wd_promote_self_primary(acWinner);
    }
    else
    {
      g_stCluster.stStatus.eRole = BF_CROLE_FOLLOWER_SYNCED;
    }
  }
}

void bf__cluster_emit_role_changed(dm_in const char *pcRole, dm_in uint64 u64Epoch,
                                   dm_in const char *pcPrimary)
{
  dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL != pstDoc)
  {
    dm_json_mut_val_t *pstObj = dm_json_mut_obj(pstDoc);
    dm_json_mut_set_root(pstDoc, pstObj);
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "event", "cluster_role_changed");
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "role", pcRole);
    (void)dm_json_mut_obj_add_u64(pstDoc, pstObj, "cluster_epoch", u64Epoch);
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "primary", pcPrimary);
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "primary_device_id", pcPrimary);
    bf__cluster_emit_mut_doc(BF_CLUSTER_TOPIC_DEV, "cluster_role_changed", pstDoc);
  }
}

void bf__cluster_demote_to_follower(dm_in uint64 u64NewEpoch, dm_in const char *pcNewPrimary,
                                    dm_in const char *pcReason)
{
  g_stCluster.stStatus.u64ClusterEpoch = u64NewEpoch;
  bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
              sizeof(g_stCluster.stStatus.acPrimaryDeviceID), pcNewPrimary);
  g_stCluster.stStatus.eRole = BF_CROLE_FOLLOWER_SYNCED;
  g_stCluster.stStatus.bWriteFrozen = DM_FALSE;
  bf_str_copy(g_stCluster.stStatus.acHandoverState, sizeof(g_stCluster.stStatus.acHandoverState),
              "idle");
  g_stCluster.stStatus.acHandoverTarget[0] = '\0';
  g_stCluster.bHandoverPendingIdle = DM_FALSE;
  g_stCluster.u64HandoverStartMonoMs = 0u;
  g_stCluster.u64HandoverGen++;
  g_stCluster.u64LeaseSuspectStartMonoMs = 0u;
  g_stCluster.u32LeaseProbePending = 0u;
  g_stCluster.bLeaseProbeAcked = DM_FALSE;

  (void)sched_cancel_primary_all();
  sched_set_primary(DM_FALSE, u64NewEpoch);
  bf_svc_sync_set_epoch(u64NewEpoch, DM_FALSE);
  bf_svc_sync_set_primary(g_stCluster.stStatus.acPrimaryDeviceID);
  (void)pcReason;
  (void)bf_svc_sync_request_catchup(pcNewPrimary);
  (void)bf__cluster_submit_save_state();
  bf_cluster_force_push_local_node("demote_to_follower", DM_TRUE);

  bf__cluster_emit_role_changed("FOLLOWER_SYNCED", u64NewEpoch, pcNewPrimary);
}

static void bf__cluster_resolve_direct_split_brain(dm_in uint64 u64Epoch,
                                                   dm_in const char *pcRemotePrimary)
{
  const char *pcLocal = g_stCluster.stStatus.acLocalDeviceID;
  if (0 == strcmp(g_stCluster.stStatus.acPolicyMode, "manual_only"))
  {
    const char *pcPref = g_stCluster.stStatus.acPreferredPrimaryID;
    if (('\0' != pcPref[0]) && (0 == strcmp(pcPref, pcLocal)))
    {
      (void)bf_cluster_primary_promote_at(pcLocal, u64Epoch + 1u, NULL);
    }
    else if (('\0' != pcPref[0]) && (0 == strcmp(pcPref, pcRemotePrimary)))
    {
      bf__cluster_demote_to_follower(u64Epoch, pcRemotePrimary, "equal_epoch_split_brain");
    }
    else
    {
      char acEv[256];
      g_stCluster.stStatus.bWriteFrozen = DM_TRUE;
      (void)snprintf(acEv, sizeof(acEv),
                     "{\"event\":\"cluster.split_brain\",\"epoch\":%llu,"
                     "\"local_primary\":\"%s\",\"remote_primary\":\"%s\"}",
                     (unsigned long long)u64Epoch, pcLocal, pcRemotePrimary);
      bf__cluster_emit_event(BF_CLUSTER_TOPIC_DEV, "cluster.split_brain", acEv);
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "CLUSTER_SPLIT_BRAIN_MANUAL_HOLD"}),
                  "epoch=%llu local=%s remote=%s", (unsigned long long)u64Epoch, pcLocal,
                  pcRemotePrimary);
    }
    return;
  }
  if (bf__cluster_compare_two_nodes(pcLocal, pcRemotePrimary) > 0)
  {
    (void)bf_cluster_primary_promote_at(pcLocal, u64Epoch + 1u, NULL);
  }
  else
  {
    bf__cluster_demote_to_follower(u64Epoch, pcRemotePrimary, "equal_epoch_split_brain");
  }
}

int bf_cluster_sync_remote_epoch_from(dm_in const char *pcSenderDevID, dm_in uint64 u64RemoteEpoch,
                                      dm_in const char *pcRemotePrimary)
{
  if (DM_TRUE != g_stCluster.bInited)
  {
    return DM_LINK_ERR_STATE;
  }
  if (u64RemoteEpoch > g_stCluster.stStatus.u64ClusterEpoch)
  {
    if ((NULL != pcRemotePrimary) && ('\0' != pcRemotePrimary[0]) &&
        (0 != strcmp(pcRemotePrimary, g_stCluster.stStatus.acLocalDeviceID)))
    {
      bf__cluster_demote_to_follower(u64RemoteEpoch, pcRemotePrimary, "remote_epoch_sync");
    }
    else
    {
      g_stCluster.stStatus.u64ClusterEpoch = u64RemoteEpoch;
      if ((NULL != pcRemotePrimary) && ('\0' != pcRemotePrimary[0]))
      {
        bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
                    sizeof(g_stCluster.stStatus.acPrimaryDeviceID), pcRemotePrimary);
      }
      bf_svc_sync_set_epoch(u64RemoteEpoch,
                            (BF_CROLE_PRIMARY == g_stCluster.stStatus.eRole) ? DM_TRUE : DM_FALSE);
      bf_svc_sync_set_primary(g_stCluster.stStatus.acPrimaryDeviceID);
      (void)bf__cluster_submit_save_state();
    }
    return DM_OK;
  }
  if (u64RemoteEpoch < g_stCluster.stStatus.u64ClusterEpoch)
  {
    return DM_OK;
  }
  /* Case C: u64RemoteEpoch == u64LocalEpoch */
  if ((NULL == pcRemotePrimary) || ('\0' == pcRemotePrimary[0]) ||
      (0 == strcmp(pcRemotePrimary, g_stCluster.stStatus.acPrimaryDeviceID)))
  {
    if (BF_CROLE_LEASE_SUSPECT == g_stCluster.stStatus.eRole)
    {
      g_stCluster.bLeaseProbeAcked = DM_TRUE;
      if (g_stCluster.u32LeaseProbePending > 0u)
      {
        g_stCluster.u32LeaseProbePending--;
      }
    }
    return DM_OK;
  }
  if ((u64RemoteEpoch <= 1u) || (BF_CROLE_HANDOVER_FREEZING == g_stCluster.stStatus.eRole) ||
      (BF_CROLE_PREVOTE == g_stCluster.stStatus.eRole))
  {
    return DM_OK;
  }
  if (BF_CROLE_LEASE_SUSPECT == g_stCluster.stStatus.eRole)
  {
    bf__cluster_demote_to_follower(u64RemoteEpoch, pcRemotePrimary, "lease_suspect_conflict");
    return DM_OK;
  }
  if (BF_CROLE_FOLLOWER_SYNCED == g_stCluster.stStatus.eRole)
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "CLUSTER_DIVERGENT_HB_FOLLOWER"}),
                "epoch=%llu local_prim=%s remote_prim=%s", (unsigned long long)u64RemoteEpoch,
                g_stCluster.stStatus.acPrimaryDeviceID, pcRemotePrimary);
    return DM_OK;
  }
  if ((BF_CROLE_PRIMARY == g_stCluster.stStatus.eRole) &&
      (0 == strcmp(g_stCluster.stStatus.acPrimaryDeviceID, g_stCluster.stStatus.acLocalDeviceID)) &&
      (0 != strcmp(pcRemotePrimary, g_stCluster.stStatus.acLocalDeviceID)))
  {
    bool_t bIsDirectSelfClaim = ((NULL != pcSenderDevID) && ('\0' != pcSenderDevID[0]) &&
                                 (0 == strcmp(pcSenderDevID, pcRemotePrimary)))
                                    ? DM_TRUE
                                    : DM_FALSE;
    if (DM_FALSE == bIsDirectSelfClaim)
    {
      BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "CLUSTER_EQUAL_EPOCH_HEARSAY_IGNORE"}),
                  "sender=%s claimed=%s epoch=%llu", (NULL != pcSenderDevID) ? pcSenderDevID : "",
                  pcRemotePrimary, (unsigned long long)u64RemoteEpoch);
      return DM_OK;
    }
    bf__cluster_resolve_direct_split_brain(u64RemoteEpoch, pcRemotePrimary);
  }
  return DM_OK;
}

int bf_cluster_sync_remote_epoch(dm_in uint64 u64RemoteEpoch, dm_in const char *pcRemotePrimary)
{
  return bf_cluster_sync_remote_epoch_from(pcRemotePrimary, u64RemoteEpoch, pcRemotePrimary);
}

void bf__cluster_rollback_handover(dm_in const char *pcReason)
{
  dm_json_mut_doc_t *pstDoc = NULL;
  char acTarget[BF_CLUSTER_DEV_ID_CAP];
  const char *pcEffReason = (NULL != pcReason) ? pcReason : "handover_rollback";

  if ((DM_TRUE != g_stCluster.bInited) ||
      (BF_CROLE_HANDOVER_FREEZING != g_stCluster.stStatus.eRole))
  {
    return;
  }
  bf_str_copy(acTarget, sizeof(acTarget), g_stCluster.stStatus.acHandoverTarget);
  bf__cluster_dfx_handover(DM_FALSE, DM_IO, "handover_rollback", acTarget,
                           g_stCluster.stStatus.u64ClusterEpoch, pcEffReason);
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL != pstDoc)
  {
    dm_json_mut_val_t *pstObj = dm_json_mut_obj(pstDoc);
    dm_json_mut_set_root(pstDoc, pstObj);
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "event", "handover_rollback");
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "target_device_id", acTarget);
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "reason", pcEffReason);
  }
  g_stCluster.stStatus.eRole = BF_CROLE_PRIMARY;
  g_stCluster.stStatus.bWriteFrozen = DM_FALSE;
  bf_str_copy(g_stCluster.stStatus.acHandoverState, sizeof(g_stCluster.stStatus.acHandoverState),
              "idle");
  g_stCluster.stStatus.acHandoverTarget[0] = '\0';
  g_stCluster.u64HandoverStartMonoMs = 0u;
  g_stCluster.bHandoverPendingIdle = DM_FALSE;
  g_stCluster.u64HandoverGen++;
  bf__cluster_emit_mut_doc(BF_CLUSTER_TOPIC_DEV, "handover_rollback", pstDoc);
}

void bf__cluster_on_sleep_jump(dm_in uint64 u64NowMonoMs)
{
  if (NULL != g_stCluster.stOpt.pfProbeRemoteEpoch)
  {
    uint64 u64RemoteEpoch = 0u;
    char acRemotePrimary[BF_CLUSTER_DEV_ID_CAP];
    g_stCluster.stStatus.eRole = BF_CROLE_LEASE_SUSPECT;
    g_stCluster.stStatus.bWriteFrozen = DM_TRUE;
    memset(acRemotePrimary, 0, sizeof(acRemotePrimary));
    if (DM_OK == g_stCluster.stOpt.pfProbeRemoteEpoch(&u64RemoteEpoch, acRemotePrimary,
                                                      sizeof(acRemotePrimary),
                                                      g_stCluster.stOpt.pvUser))
    {
      if (u64RemoteEpoch > g_stCluster.stStatus.u64ClusterEpoch)
      {
        bf__cluster_demote_to_follower(u64RemoteEpoch, acRemotePrimary, "lease_suspect_demote");
      }
      else
      {
        g_stCluster.stStatus.eRole = BF_CROLE_PRIMARY;
        g_stCluster.stStatus.bWriteFrozen = DM_FALSE;
      }
    }
    return;
  }
  if (DM_FALSE == bf_svc_sync_has_authed_peer(NULL))
  {
    BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "LEASE_STAY_PRIMARY"}), "reason=no_authed_peers");
    return;
  }
  g_stCluster.stStatus.eRole = BF_CROLE_LEASE_SUSPECT;
  g_stCluster.stStatus.bWriteFrozen = DM_TRUE;
  g_stCluster.u64LeaseSuspectStartMonoMs = u64NowMonoMs;
  g_stCluster.bLeaseProbeAcked = DM_FALSE;
  g_stCluster.u32LeaseProbePending = bf_svc_sync_transport_ping_all();
  BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "LEASE_ENTER_SUSPECT"}), "pinged=%u",
              (unsigned)g_stCluster.u32LeaseProbePending);
}

void bf__cluster_check_lease_unfreeze(dm_in uint64 u64NowMonoMs)
{
  if ((BF_CROLE_LEASE_SUSPECT != g_stCluster.stStatus.eRole) ||
      (0u == g_stCluster.u64LeaseSuspectStartMonoMs) ||
      (u64NowMonoMs < g_stCluster.u64LeaseSuspectStartMonoMs) ||
      ((u64NowMonoMs - g_stCluster.u64LeaseSuspectStartMonoMs) <
       (uint64)BF_CLUSTER_LEASE_UNFREEZE_MS))
  {
    return;
  }
  if ((DM_TRUE == g_stCluster.bLeaseProbeAcked) || (0u == g_stCluster.u32LeaseProbePending) ||
      (DM_FALSE == bf_svc_sync_has_authed_peer(NULL)))
  {
    g_stCluster.stStatus.eRole = BF_CROLE_PRIMARY;
    g_stCluster.stStatus.bWriteFrozen = DM_FALSE;
    g_stCluster.u64LeaseSuspectStartMonoMs = 0u;
    g_stCluster.u32LeaseProbePending = 0u;
    g_stCluster.bLeaseProbeAcked = DM_FALSE;
    bf__cluster_emit_role_changed("PRIMARY", g_stCluster.stStatus.u64ClusterEpoch,
                                  g_stCluster.stStatus.acPrimaryDeviceID);
    BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "LEASE_RESTORE_PRIMARY"}), "epoch=%llu",
                (unsigned long long)g_stCluster.stStatus.u64ClusterEpoch);
  }
}

int bf_cluster_primary_promote_at(dm_in const char *pcTargetDevID, dm_in uint64 u64TargetEpoch,
                                  dm_out uint64 *pu64NewEpoch)
{
  bf__cluster_node_slot_st *pstTarget = NULL;
  bool_t bTargetIsLocal = DM_FALSE;

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pcTargetDevID) || ('\0' == pcTargetDevID[0]))
  {
    return DM_INVALID;
  }
  if (u64TargetEpoch <= g_stCluster.stStatus.u64ClusterEpoch)
  {
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  pstTarget = bf__cluster_find_node(pcTargetDevID);
  if (NULL == pstTarget)
  {
    return DM_NOT_FOUND;
  }
  if (DM_FALSE == bf_cluster_node_is_compute(&pstTarget->stNode))
  {
    return BF_CLUSTER_E_CAP_UNSUPPORTED;
  }
  bTargetIsLocal =
      (0 == strcmp(pcTargetDevID, g_stCluster.stStatus.acLocalDeviceID)) ? DM_TRUE : DM_FALSE;
  if (DM_TRUE == bTargetIsLocal)
  {
    g_stCluster.stStatus.u64ClusterEpoch = u64TargetEpoch;
    bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
                sizeof(g_stCluster.stStatus.acPrimaryDeviceID), pcTargetDevID);
    g_stCluster.stStatus.eRole = BF_CROLE_PRIMARY;
    g_stCluster.stStatus.bWriteFrozen = DM_FALSE;
    bf_str_copy(g_stCluster.stStatus.acHandoverState, sizeof(g_stCluster.stStatus.acHandoverState),
                "idle");
    g_stCluster.stStatus.acHandoverTarget[0] = '\0';
    g_stCluster.bHandoverPendingIdle = DM_FALSE;
    g_stCluster.u64HandoverStartMonoMs = 0u;
    g_stCluster.u64HandoverGen++;
    g_stCluster.u64LeaseSuspectStartMonoMs = 0u;
    g_stCluster.u32LeaseProbePending = 0u;
    g_stCluster.bLeaseProbeAcked = DM_FALSE;
    g_stCluster.u64PrimaryLostSinceMonoMs = 0u;
    g_stCluster.bOutageBannerEmitted = DM_FALSE;

    sched_set_primary(DM_TRUE, u64TargetEpoch);
    bf_svc_sync_set_epoch(u64TargetEpoch, DM_TRUE);
    bf_svc_sync_set_primary(g_stCluster.stStatus.acPrimaryDeviceID);
    (void)bf__cluster_submit_save_state();
    if (NULL != g_stCluster.stOpt.pfOnPrimaryPromoted)
    {
      g_stCluster.stOpt.pfOnPrimaryPromoted(u64TargetEpoch, g_stCluster.stOpt.pvUser);
    }
    bf__cluster_emit_role_changed("PRIMARY", u64TargetEpoch, pcTargetDevID);
    (void)bf_svc_sync_transport_ping_all();
  }
  else
  {
    bf__cluster_demote_to_follower(u64TargetEpoch, pcTargetDevID, "primary_promote_at");
  }
  if (NULL != pu64NewEpoch)
  {
    *pu64NewEpoch = u64TargetEpoch;
  }
  return DM_OK;
}

int bf_cluster_primary_handover_accept(dm_in const char *pcTargetDevID,
                                       dm_in uint64 u64ExpectedEpoch,
                                       dm_out bf_cluster_handover_resp_st *pstResp)
{
  uint64 u64NewEpoch = 0u;
  int iRc = DM_OK;

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pcTargetDevID) || ('\0' == pcTargetDevID[0]))
  {
    return DM_INVALID;
  }
  if (NULL != pstResp)
  {
    memset(pstResp, 0, sizeof(*pstResp));
  }
  if (0 != strcmp(pcTargetDevID, g_stCluster.stStatus.acLocalDeviceID))
  {
    return DM_INVALID;
  }
  if (0u == u64ExpectedEpoch)
  {
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  iRc = bf_cluster_primary_promote_at(g_stCluster.stStatus.acLocalDeviceID, u64ExpectedEpoch + 1u,
                                      &u64NewEpoch);
  if (DM_OK != iRc)
  {
    bf__cluster_dfx_handover(DM_FALSE, iRc, "handover_accept", pcTargetDevID, u64ExpectedEpoch,
                             "accept_failed");
    return iRc;
  }
  bf__cluster_dfx_handover(DM_TRUE, DM_OK, "handover_accept", pcTargetDevID, u64NewEpoch, "ok");
  if (NULL != pstResp)
  {
    pstResp->bOk = DM_TRUE;
    bf_str_copy(pstResp->acState, sizeof(pstResp->acState), "committed");
    pstResp->u64ClusterEpoch = u64NewEpoch;
  }
  return DM_OK;
}

int bf_cluster_primary_force_promote_accept(dm_in const char *pcTargetDevID,
                                            dm_in uint64 u64MinEpoch,
                                            dm_out bf_cluster_handover_resp_st *pstResp)
{
  bf__cluster_node_slot_st *pstSelf = NULL;
  uint64 u64TargetEpoch = 0u;
  uint64 u64NewEpoch = 0u;
  int iRc = DM_OK;

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pcTargetDevID) || ('\0' == pcTargetDevID[0]))
  {
    return DM_INVALID;
  }
  if (NULL != pstResp)
  {
    memset(pstResp, 0, sizeof(*pstResp));
  }
  if (0 != strcmp(pcTargetDevID, g_stCluster.stStatus.acLocalDeviceID))
  {
    return DM_INVALID;
  }
  pstSelf = bf__cluster_find_node(pcTargetDevID);
  if (NULL == pstSelf)
  {
    return DM_NOT_FOUND;
  }
  if (DM_FALSE == bf_cluster_node_is_compute(&pstSelf->stNode))
  {
    bf__cluster_dfx_handover(DM_FALSE, BF_CLUSTER_E_CAP_UNSUPPORTED, "force_promote", pcTargetDevID,
                             g_stCluster.stStatus.u64ClusterEpoch, "control_only");
    return BF_CLUSTER_E_CAP_UNSUPPORTED;
  }
  u64TargetEpoch = g_stCluster.stStatus.u64ClusterEpoch + 1u;
  if (u64MinEpoch > u64TargetEpoch)
  {
    u64TargetEpoch = u64MinEpoch;
  }
  iRc = bf_cluster_primary_promote_at(g_stCluster.stStatus.acLocalDeviceID, u64TargetEpoch,
                                      &u64NewEpoch);
  if (DM_OK != iRc)
  {
    bf__cluster_dfx_handover(DM_FALSE, iRc, "force_promote", pcTargetDevID, u64TargetEpoch,
                             "force_promote_failed");
    return iRc;
  }
  bf__cluster_dfx_handover(DM_TRUE, DM_OK, "force_promote", pcTargetDevID, u64NewEpoch, "ok");
  if (NULL != pstResp)
  {
    pstResp->bOk = DM_TRUE;
    bf_str_copy(pstResp->acState, sizeof(pstResp->acState), "committed");
    pstResp->u64ClusterEpoch = u64NewEpoch;
  }
  return DM_OK;
}

/* ==================== M6 资产同步与冷却表注册 ==================== */

static bool_t bf__clw_cd_active(dm_in const char *pcKey, dm_in int64 i64NowMs, dm_io void *pvUser)
{
  (void)pvUser;
  return sched_cooldown_active(pcKey, i64NowMs);
}

static int bf__clw_cd_mark(dm_in const char *pcKey, dm_in int64 i64NowMs, dm_in int64 i64DurMs,
                           dm_io void *pvUser)
{
  (void)pvUser;
  return sched_cooldown_mark(pcKey, i64NowMs, i64DurMs);
}

static int bf__clw_usage_sync_notify(dm_in const char *pcEntityType, dm_in const char *pcUid,
                                     dm_in const char *pcJsonOpt, dm_io void *pvUser)
{
  (void)pvUser;
  if ((NULL != pcJsonOpt) && (NULL != strstr(pcJsonOpt, "\"deleted\":true")))
  {
    return sync_notify_delete(pcEntityType, pcUid);
  }
  return sync_notify_change(pcEntityType, pcUid, pcJsonOpt);
}

static int bf__clw_asset_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                dm_out char **ppcOut, dm_io void *pvCtx)
{
  (void)pvCtx;
  return usage_sync_asset_serialize_db(pstDb, pcUid, ppcOut);
}

static int bf__clw_asset_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                  dm_in const char *pcJson, dm_io void *pvCtx)
{
  (void)pvCtx;
  return usage_sync_asset_apply_db(pstDb, pcUid, pcJson);
}

static int bf__clw_asset_del_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_io void *pvCtx)
{
  (void)pvCtx;
  return usage_sync_asset_delete_db(pstDb, pcUid);
}

static int bf__clw_asset_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                dm_io void *pvCtx)
{
  (void)pvCtx;
  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acEntityType, sizeof(pstOut->acEntityType), "acct_asset");
  return usage_sync_asset_digest_db(pstDb, pstOut->acSha256Hex, &pstOut->u32LiveCount,
                                    &pstOut->pcLiveUidsJson);
}

static int bf__clw_usage_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                dm_out char **ppcOut, dm_io void *pvCtx)
{
  (void)pvCtx;
  return usage_sync_usage_serialize_db(pstDb, pcUid, ppcOut);
}

static int bf__clw_usage_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                  dm_in const char *pcJson, dm_io void *pvCtx)
{
  (void)pvCtx;
  return usage_sync_usage_apply_db(pstDb, pcUid, pcJson);
}

static int bf__clw_usage_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                dm_io void *pvCtx)
{
  int iRc = DM_OK;
  (void)pvCtx;
  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acEntityType, sizeof(pstOut->acEntityType), "acct_usage");
  iRc = usage_sync_usage_digest_db(pstDb, pstOut->acSha256Hex, &pstOut->u32LiveCount,
                                   &pstOut->pcLiveUidsJson);
  if (DM_OK == iRc)
  {
    pstOut->bTruncated = (pstOut->u32LiveCount > BF_USAGE_SYNC_DIGEST_UID_CAP) ? DM_TRUE : DM_FALSE;
  }
  return iRc;
}

static int bf__clw_usage_list_page_db(dm_in dm_db_st *pstDb, dm_in int64 i64AfterMs,
                                      dm_in const char *pcAfterUid, dm_in uint32 u32Limit,
                                      dm_out char **ppcUidsJsonOut, dm_out uint32 *pu32CountOut,
                                      dm_out int64 *pi64NextMsOut, dm_out char *pcNextUidOut,
                                      dm_in size_t uNextUidCap, dm_out bool_t *pbHasMoreOut,
                                      dm_io void *pvCtx)
{
  bf_usage_sync_page_cursor_st stAfter;
  bf_usage_sync_page_cursor_st stNext;
  int iRc = DM_OK;

  (void)pvCtx;
  memset(&stAfter, 0, sizeof(stAfter));
  memset(&stNext, 0, sizeof(stNext));
  stAfter.i64AfterCreatedMs = i64AfterMs;
  bf_str_copy(stAfter.acAfterTurnUid, sizeof(stAfter.acAfterTurnUid), pcAfterUid);
  iRc = usage_sync_usage_list_page_db(pstDb, &stAfter, u32Limit, ppcUidsJsonOut, pu32CountOut,
                                      &stNext, pbHasMoreOut);
  if (DM_OK == iRc)
  {
    if (NULL != pi64NextMsOut)
    {
      *pi64NextMsOut = stNext.i64AfterCreatedMs;
    }
    if ((NULL != pcNextUidOut) && (uNextUidCap > 0u))
    {
      bf_str_copy(pcNextUidOut, uNextUidCap, stNext.acAfterTurnUid);
    }
  }
  return iRc;
}

static int bf__clw_budget_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                 dm_out char **ppcOut, dm_io void *pvCtx)
{
  (void)pvCtx;
  return usage_sync_budget_serialize_db(pstDb, pcUid, ppcOut);
}

static int bf__clw_budget_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                   dm_in const char *pcJson, dm_io void *pvCtx)
{
  (void)pvCtx;
  return usage_sync_budget_apply_db(pstDb, pcUid, pcJson);
}

static int bf__clw_budget_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                 dm_io void *pvCtx)
{
  (void)pvCtx;
  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acEntityType, sizeof(pstOut->acEntityType), "acct_budget");
  return usage_sync_budget_digest_db(pstDb, pstOut->acSha256Hex, &pstOut->u32LiveCount,
                                     &pstOut->pcLiveUidsJson);
}

static void bf__clw_usage_after_commit(dm_in uint32 u32AppliedCount, dm_io void *pvCtx)
{
  (void)pvCtx;
  if (u32AppliedCount > 0u)
  {
    usage_sync_refresh_budgets_async();
  }
}

void bf_cluster_wire_usage_sync(void)
{
  bf_svc_usage_hooks_st stUH;
  bf_sync_entity_reg_st stReg;

  memset(&stUH, 0, sizeof(stUH));
  stUH.pfSyncNotify = bf__clw_usage_sync_notify;
  (void)bf_svc_usage_register_hooks(&stUH);
  usage_set_cooldown_hooks(bf__clw_cd_active, bf__clw_cd_mark, NULL);

  memset(&stReg, 0, sizeof(stReg));
  stReg.pcEntityType = "acct_asset";
  stReg.u32SchemaVer = 1u;
  stReg.pfSerialize = bf__clw_asset_ser_db;
  stReg.pfApply = bf__clw_asset_apply_db;
  stReg.pfDelete = bf__clw_asset_del_db;
  stReg.pfDigest = bf__clw_asset_dig_db;
  stReg.bProjectScoped = DM_FALSE;
  (void)sync_register_entity(&stReg);

  /* BF-380 / BF-695: acct_usage 为只追加幂等账本，pfDelete=NULL 防误删，pfListPage 破 500 截断 */
  memset(&stReg, 0, sizeof(stReg));
  stReg.pcEntityType = "acct_usage";
  stReg.u32SchemaVer = 1u;
  stReg.pfSerialize = bf__clw_usage_ser_db;
  stReg.pfApply = bf__clw_usage_apply_db;
  stReg.pfDigest = bf__clw_usage_dig_db;
  stReg.pfAfterCommit = bf__clw_usage_after_commit;
  stReg.pfListPage = bf__clw_usage_list_page_db;
  stReg.bProjectScoped = DM_FALSE;
  (void)sync_register_entity(&stReg);

  memset(&stReg, 0, sizeof(stReg));
  stReg.pcEntityType = "acct_budget";
  stReg.u32SchemaVer = 1u;
  stReg.pfSerialize = bf__clw_budget_ser_db;
  stReg.pfApply = bf__clw_budget_apply_db;
  stReg.pfDigest = bf__clw_budget_dig_db;
  stReg.pfAfterCommit = bf__clw_usage_after_commit;
  stReg.bProjectScoped = DM_FALSE;
  (void)sync_register_entity(&stReg);

  /* BF-628: 随集群同步装配语音 ASR 非敏感配置 M3 实体（0 改动 src/main*.c） */
  (void)bf_biz_voice_init(('\0' != g_acClwDataDir[0]) ? g_acClwDataDir : NULL);
}

void bf__cluster_on_sync_policy_changed(dm_in const char *pcProjUID, dm_in bool_t bOldEnabled,
                                        dm_in bool_t bNewEnabled)
{
  if ((NULL == pcProjUID) || ('\0' == pcProjUID[0]))
  {
    return;
  }
  if ((DM_FALSE == bOldEnabled) && (DM_TRUE == bNewEnabled))
  {
    if (BF_CROLE_PRIMARY == g_stCluster.stStatus.eRole)
    {
      BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "PROJ_SYNC_REENABLED"}), "role=primary proj_uid=%s",
                  pcProjUID);
      (void)sync_trigger_reconcile("proj_sync_enabled");
    }
    else
    {
      BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "PROJ_SYNC_REENABLED"}), "role=follower proj_uid=%s",
                  pcProjUID);
      (void)bf_svc_sync_request_catchup(NULL);
    }
  }
}
