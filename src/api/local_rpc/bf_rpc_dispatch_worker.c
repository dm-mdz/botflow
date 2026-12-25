/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_worker.c
 * @brief   BF-613 L4 Local RPC 弹性分身分发器（5933..5936）：
 *          - 5933 chat.bot.retired.list
 *          - 5934 chat.bot.worker.spawn（含远端执行机 work_dir RPC 下发）
 *          - 5935 chat.bot.worker.retire（DM_ROLE_PEER 门禁、Secondary 转发 Primary、跨机停槽）
 *          - 5936 chat.bot.worker.wake
 *          严格遵守 BF-ARCH-01（零 #include api/agent_acp/）与 BF-ARCH-02（零 SQL）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.worker"

#include "bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm/json.h>

#include <string.h>

#define BF_RPC_WORKER_PEER_TMO_MS 12000u

static bf_dfx_rl_bucket_st g_stRpcWkInhRlBkt;

typedef struct bf__wk_spawn_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
  bool_t bInheritedWorkDir;
  bf_chat_worker_spawn_out_st stOut;
} bf__wk_spawn_ctx_st;

typedef struct bf__wk_retire_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
  int64 i64BotID;
  char acBotUID[BF_CHAT_UID_CAP];
  char acReason[128];
  bool_t bForceOfflineRetire;
  bool_t bForceStopBusy;
  bool_t bRemoteHostStopped;
  uint32 u32RemoteStoppedSlots;
  uint32 u32RemoteRevokedTokens;
  uint32 u32RemoteCancelledTodos;
} bf__wk_retire_ctx_st;

static bool_t bf__wk_is_remote_dev(dm_in const char *pcDev)
{
  return ((NULL != pcDev) && ('\0' != pcDev[0]) && (0 != strcmp(pcDev, "local")) &&
          (0 != strcmp(pcDev, g_stLocalRpc.acLocalDeviceID)))
             ? DM_TRUE
             : DM_FALSE;
}

static void bf__wk_emit_spawn_ok(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                 dm_in const bf_chat_worker_spawn_out_st *pstOut)
{
  bf_jbuf_st stB;
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{\"bot\":");
  bf__chat_append_bot(&stB, &pstOut->stBot);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "bot_id", pstOut->stBot.i64ID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "bot_uid", pstOut->stBot.acBotUID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "parent_bot_uid", pstOut->stBot.acParentBotUID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "dm_conv_id", pstOut->stBot.i64DmConvID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "exec_device_id", pstOut->stBot.acExecDeviceID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "work_dir", pstOut->acWorkDir);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "active_worker_count", (uint64)pstOut->u32ActiveWorkerCount);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "quota_max", (uint64)pstOut->u32QuotaMax);
  if (DM_TRUE == pstOut->bCooldownWarning)
  {
    bf__jbuf_append(&stB, ",\"cooldown_warning\":{");
    bf__jbuf_kv_str(&stB, DM_FALSE, "reason", pstOut->acCooldownReason);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "remaining_sec", (uint64)pstOut->u32CooldownRemainingSec);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "reset_at_ms", pstOut->i64CooldownResetAtMs);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
}

static void bf__wk_emit_retire_ok(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                  dm_in const bf_chat_worker_retire_out_st *pstOut)
{
  bf_jbuf_st stB;
  bf__jbuf_init(&stB, 320u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "bot_id", pstOut->i64BotID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "bot_uid", pstOut->acBotUID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "parent_bot_uid", pstOut->acParentBotUID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "retired_ms", pstOut->i64RetiredMs);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "already_retired", pstOut->bAlreadyRetired);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "stopped_slots", (uint64)pstOut->u32StoppedSlots);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "revoked_tokens", (uint64)pstOut->u32RevokedTokens);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "cancelled_todos", (uint64)pstOut->u32CancelledTodos);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "remote_host_stopped", pstOut->bRemoteHostStopped);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "force_stopped_busy", pstOut->bForceStoppedBusy);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "aborted_turns", (uint64)pstOut->u32AbortedTurns);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
}

/* ======================== 5933: chat.bot.retired.list ======================== */

static void bf__wk_on_list_retired(dm_in int iRc, dm_in const bf_chat_bot_st *pastBots,
                                   dm_in uint32 u32Count, dm_in uint32 u32Total,
                                   dm_in bool_t bHasMore, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  uint32 u32I = 0u;

  if (NULL == pstW)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, iRc, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{\"items\":[");
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__chat_append_bot(&stB, &pastBots[u32I]);
  }
  bf__jbuf_append(&stB, "]");
  bf__jbuf_kv_u64(&stB, DM_TRUE, "total", (uint64)u32Total);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "has_more", bHasMore);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static int bf__wk_h_list_retired(dm_in const dm_json_val_t *pstRoot,
                                 dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW =
      (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  bf_chat_worker_list_retired_in_st stIn;
  int iRc = DM_OK;

  if (NULL == pstW)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "out of memory");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  stIn.i64ParentBotID = dm_json_int(pstRoot, "/parent_bot_id", 0);
  stIn.pcParentBotUID = dm_json_str(pstRoot, "/parent_bot_uid", NULL);
  stIn.u32Limit = (uint32)dm_json_u64(pstRoot, "/limit", BF_CHAT_WORKER_RETIRED_LIST_DEFAULT);
  stIn.u32Offset = (uint32)dm_json_u64(pstRoot, "/offset", 0u);
  iRc = bf_chat_worker_list_retired(&stIn, bf__wk_on_list_retired, pstW);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
  }
  return iRc;
}

/* ======================== 5934: chat.bot.worker.spawn ======================== */

static void bf__wk_log_inh_warn(dm_in const bf__wk_spawn_ctx_st *pstC, dm_in int iRc,
                                dm_in const char *pcStep)
{
  bf_dfx_ctx_st stDfx;

  memset(&stDfx, 0, sizeof(stDfx));
  stDfx.pcOp = "WORKER_WORKDIR_INH_FAIL";
  stDfx.i64BotID = pstC->stOut.stBot.i64ID;
  stDfx.i64ConvID = pstC->stOut.stBot.i64DmConvID;
  stDfx.i32Rc = iRc;
  BF_DFX_WARN_RL(&g_stRpcWkInhRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                 "step=%s parent=%s dev=%s", pcStep, pstC->stOut.stBot.acParentBotUID,
                 pstC->stOut.stBot.acExecDeviceID);
}

static void bf__wk_on_remote_wd_done(dm_in int iRc, dm_in const char *pcRespJson,
                                     dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__wk_spawn_ctx_st *pstC = (bf__wk_spawn_ctx_st *)pvUser;
  if (NULL == pstC)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    if (DM_TRUE == pstC->bInheritedWorkDir)
    {
      pstC->stOut.acWorkDir[0] = '\0';
      pstC->stOut.bWorkDirInherited = DM_FALSE;
      bf__wk_log_inh_warn(pstC, iRc, "remote_set");
      bf__wk_emit_spawn_ok(pstC->pfDone, pstC->pvUser, &pstC->stOut);
      dm_free_tag(pstC);
      return;
    }
    if ((NULL != pcRespJson) && (uRespLen > 0u) && ('{' == pcRespJson[0]))
    {
      bf__rpc_emit_done(pstC->pfDone, pstC->pvUser, iRc, pcRespJson, uRespLen);
    }
    else
    {
      bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, "remote work_dir set failed");
    }
    dm_free_tag(pstC);
    return;
  }
  bf__wk_emit_spawn_ok(pstC->pfDone, pstC->pvUser, &pstC->stOut);
  dm_free_tag(pstC);
}

static int bf__wk_submit_remote_wd_set(dm_io bf__wk_spawn_ctx_st *pstC)
{
  bf_jbuf_st stReq;
  int iCallRc = DM_OK;

  bf__jbuf_init(&stReq, 384u);
  bf__jbuf_append(&stReq, "{");
  bf__jbuf_kv_str(&stReq, DM_FALSE, "bot_uid", pstC->stOut.stBot.acBotUID);
  bf__jbuf_kv_str(&stReq, DM_TRUE, "device_id", pstC->stOut.stBot.acExecDeviceID);
  bf__jbuf_kv_str(&stReq, DM_TRUE, "local_work_dir", pstC->stOut.acWorkDir);
  bf__jbuf_append(&stReq, "}");
  iCallRc = bf_svc_sync_rpc_call_peer_checked(
      pstC->stOut.stBot.acExecDeviceID, BF_RPC_DEV_BOT_WORK_DIR_SET, 0u,
      (NULL != stReq.pcBuf) ? stReq.pcBuf : "{}", stReq.uLen, BF_RPC_WORKER_PEER_TMO_MS,
      bf__wk_on_remote_wd_done, pstC);
  bf__jbuf_fini(&stReq);
  return iCallRc;
}

static void bf__wk_on_remote_parent_wd_got(dm_in int iRc, dm_in const char *pcRespJson,
                                           dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__wk_spawn_ctx_st *pstC = (bf__wk_spawn_ctx_st *)pvUser;
  dm_json_doc_t *pstDoc = NULL;
  const char *pcDir = NULL;
  int iErr = DM_OK;

  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK == iRc) && (NULL != pcRespJson) && (uRespLen > 0u))
  {
    pstDoc = dm_json_read(pcRespJson, uRespLen, 0u, &iErr);
    if (NULL != pstDoc)
    {
      pcDir = dm_json_str(dm_json_doc_root(pstDoc), "/local_work_dir", NULL);
      if ((NULL != pcDir) && ('\0' != pcDir[0]))
      {
        bf_str_copy(pstC->stOut.acWorkDir, sizeof(pstC->stOut.acWorkDir), pcDir);
        pstC->stOut.bWorkDirInherited = DM_TRUE;
      }
      dm_json_doc_free(pstDoc);
    }
  }
  else if (DM_OK != iRc)
  {
    bf__wk_log_inh_warn(pstC, iRc, "remote_get");
  }
  if ('\0' != pstC->stOut.acWorkDir[0])
  {
    int iSetRc = bf__wk_submit_remote_wd_set(pstC);
    if (DM_OK == iSetRc)
    {
      return;
    }
    pstC->stOut.acWorkDir[0] = '\0';
    pstC->stOut.bWorkDirInherited = DM_FALSE;
    bf__wk_log_inh_warn(pstC, iSetRc, "remote_set_submit");
  }
  bf__wk_emit_spawn_ok(pstC->pfDone, pstC->pvUser, &pstC->stOut);
  dm_free_tag(pstC);
}

static void bf__wk_on_spawn_done(dm_in int iRc, dm_in const bf_chat_worker_spawn_out_st *pstOut,
                                 dm_io void *pvUser)
{
  bf__wk_spawn_ctx_st *pstC = (bf__wk_spawn_ctx_st *)pvUser;
  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstOut))
  {
    int iErr = (DM_OK != iRc) ? iRc : DM_FAILD;
    const char *pcMsg = ((BF_CLUSTER_E_VENDOR_COOLDOWN == iErr) && (NULL != pstOut) &&
                         ('\0' != pstOut->acCooldownReason[0]))
                            ? pstOut->acCooldownReason
                            : NULL;
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iErr, pcMsg);
    dm_free_tag(pstC);
    return;
  }
  if ((DM_TRUE == pstOut->bNeedRemoteWorkDir) && ('\0' != pstOut->acWorkDir[0]) &&
      ('\0' != pstOut->stBot.acExecDeviceID[0]))
  {
    int iCallRc = DM_OK;
    pstC->stOut = *pstOut;
    pstC->bInheritedWorkDir = DM_FALSE;
    iCallRc = bf__wk_submit_remote_wd_set(pstC);
    if (DM_OK != iCallRc)
    {
      bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iCallRc, "remote work_dir rpc failed");
      dm_free_tag(pstC);
    }
    return;
  }
  if ((DM_TRUE == pstOut->bRemoteExec) && ('\0' == pstOut->acWorkDir[0]) &&
      ('\0' != pstOut->stBot.acParentBotUID[0]) && ('\0' != pstOut->stBot.acExecDeviceID[0]))
  {
    bf_jbuf_st stReq;
    int iCallRc = DM_OK;
    pstC->stOut = *pstOut;
    pstC->bInheritedWorkDir = DM_TRUE;
    bf__jbuf_init(&stReq, 256u);
    bf__jbuf_append(&stReq, "{");
    bf__jbuf_kv_str(&stReq, DM_FALSE, "bot_uid", pstOut->stBot.acParentBotUID);
    bf__jbuf_kv_str(&stReq, DM_TRUE, "device_id", pstOut->stBot.acExecDeviceID);
    bf__jbuf_append(&stReq, "}");
    iCallRc = bf_svc_sync_rpc_call_peer_checked(
        pstOut->stBot.acExecDeviceID, BF_RPC_DEV_BOT_WORK_DIR_GET, 0u,
        (NULL != stReq.pcBuf) ? stReq.pcBuf : "{}", stReq.uLen, BF_RPC_WORKER_PEER_TMO_MS,
        bf__wk_on_remote_parent_wd_got, pstC);
    bf__jbuf_fini(&stReq);
    if (DM_OK == iCallRc)
    {
      return;
    }
    bf__wk_log_inh_warn(pstC, iCallRc, "remote_get_submit");
    bf__wk_emit_spawn_ok(pstC->pfDone, pstC->pvUser, &pstC->stOut);
    dm_free_tag(pstC);
    return;
  }
  bf__wk_emit_spawn_ok(pstC->pfDone, pstC->pvUser, pstOut);
  dm_free_tag(pstC);
}

static int bf__wk_h_spawn(dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                          dm_io void *pvUser)
{
  bf__wk_spawn_ctx_st *pstC =
      (bf__wk_spawn_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  bf_chat_worker_spawn_in_st stIn;
  int iRc = DM_OK;

  if (NULL == pstC)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "out of memory");
    return DM_ALLOC;
  }
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64ParentBotID = dm_json_int(pstRoot, "/parent_bot_id", 0);
  stIn.pcParentBotUID = dm_json_str(pstRoot, "/parent_bot_uid", NULL);
  stIn.pcLabel = dm_json_str(pstRoot, "/label", NULL);
  stIn.pcWorkDir = dm_json_str(pstRoot, "/work_dir", NULL);
  stIn.pcExecDeviceID = dm_json_str(pstRoot, "/exec_device_id", NULL);
  stIn.pcVendor = dm_json_str(pstRoot, "/vendor", NULL);
  stIn.pcModel = dm_json_str(pstRoot, "/model", NULL);
  stIn.pcEffort = dm_json_str(pstRoot, "/effort", NULL);
  stIn.pcPermMode = dm_json_str(pstRoot, "/perm_mode", NULL);
  stIn.bAllowCooledDown = dm_json_bool(pstRoot, "/allow_cooled_down", DM_FALSE);
  iRc = bf_chat_worker_spawn(&stIn, bf__wk_on_spawn_done, pstC);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstC);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
  }
  return iRc;
}

/* ======================== 5935: chat.bot.worker.retire ======================== */

static void bf__wk_on_host_stop_done(dm_in int iRc,
                                     dm_in const bf_chat_worker_host_stop_out_st *pstOut,
                                     dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_chat_worker_retire_out_st stResp;

  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstOut))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  memset(&stResp, 0, sizeof(stResp));
  stResp.i64BotID = pstOut->i64BotID;
  bf_str_copy(stResp.acBotUID, sizeof(stResp.acBotUID), pstOut->acBotUID);
  stResp.u32StoppedSlots = pstOut->u32StoppedSlots;
  stResp.u32RevokedTokens = pstOut->u32RevokedTokens;
  stResp.u32CancelledTodos = pstOut->u32CancelledTodos;
  stResp.bRemoteHostStopped = DM_TRUE;
  bf__wk_emit_retire_ok(pstW->pfDone, pstW->pvUser, &stResp);
  dm_free_tag(pstW);
}

static void bf__wk_on_retire_done(dm_in int iRc, dm_in const bf_chat_worker_retire_out_st *pstOut,
                                  dm_io void *pvUser)
{
  bf__wk_retire_ctx_st *pstC = (bf__wk_retire_ctx_st *)pvUser;
  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstOut))
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstC);
    return;
  }
  bf__wk_emit_retire_ok(pstC->pfDone, pstC->pvUser, pstOut);
  dm_free_tag(pstC);
}

static void bf__wk_commit_retire(dm_io bf__wk_retire_ctx_st *pstC)
{
  bf_chat_worker_retire_in_st stIn;
  int iRc = DM_OK;

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64BotID = pstC->i64BotID;
  stIn.pcBotUID = ('\0' != pstC->acBotUID[0]) ? pstC->acBotUID : NULL;
  stIn.pcReason = ('\0' != pstC->acReason[0]) ? pstC->acReason : NULL;
  stIn.bForceOfflineRetire = pstC->bForceOfflineRetire;
  stIn.bForceStopBusy = pstC->bForceStopBusy;
  stIn.bRemoteHostStopped = pstC->bRemoteHostStopped;
  stIn.u32RemoteStoppedSlots = pstC->u32RemoteStoppedSlots;
  stIn.u32RemoteRevokedTokens = pstC->u32RemoteRevokedTokens;
  stIn.u32RemoteCancelledTodos = pstC->u32RemoteCancelledTodos;
  iRc = bf_chat_worker_retire(&stIn, bf__wk_on_retire_done, pstC);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, NULL);
    dm_free_tag(pstC);
  }
}

static void bf__wk_on_remote_stop_done(dm_in int iRc, dm_in const char *pcRespJson,
                                       dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__wk_retire_ctx_st *pstC = (bf__wk_retire_ctx_st *)pvUser;
  if (NULL == pstC)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    if ((BF_CHAT_E_WORKER_BUSY == iRc) || (DM_FALSE == pstC->bForceOfflineRetire))
    {
      bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, "remote worker host stop failed");
      dm_free_tag(pstC);
      return;
    }
    bf__wk_commit_retire(pstC);
    return;
  }
  if ((NULL != pcRespJson) && (uRespLen > 0u))
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstD = dm_json_read(pcRespJson, uRespLen, 8192u, &iErr);
    if (NULL != pstD)
    {
      const dm_json_val_t *pstR = dm_json_doc_root(pstD);
      pstC->u32RemoteStoppedSlots = (uint32)dm_json_u64(pstR, "/stopped_slots", 0u);
      pstC->u32RemoteRevokedTokens = (uint32)dm_json_u64(pstR, "/revoked_tokens", 0u);
      pstC->u32RemoteCancelledTodos = (uint32)dm_json_u64(pstR, "/cancelled_todos", 0u);
      dm_json_doc_free(pstD);
    }
  }
  pstC->bRemoteHostStopped = DM_TRUE;
  bf__wk_commit_retire(pstC);
}

static void bf__wk_on_precheck_done(dm_in int iRc,
                                    dm_in const bf_chat_worker_retire_precheck_out_st *pstPre,
                                    dm_io void *pvUser)
{
  bf__wk_retire_ctx_st *pstC = (bf__wk_retire_ctx_st *)pvUser;
  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstPre))
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstC);
    return;
  }
  pstC->i64BotID = pstPre->i64BotID;
  bf_str_copy(pstC->acBotUID, sizeof(pstC->acBotUID), pstPre->acBotUID);
  if (DM_TRUE == pstPre->bAlreadyRetired)
  {
    bf_chat_worker_retire_out_st stIdem;
    memset(&stIdem, 0, sizeof(stIdem));
    stIdem.i64BotID = pstPre->i64BotID;
    bf_str_copy(stIdem.acBotUID, sizeof(stIdem.acBotUID), pstPre->acBotUID);
    bf_str_copy(stIdem.acParentBotUID, sizeof(stIdem.acParentBotUID), pstPre->acParentBotUID);
    stIdem.i64RetiredMs = pstPre->i64RetiredMs;
    stIdem.bAlreadyRetired = DM_TRUE;
    bf__wk_emit_retire_ok(pstC->pfDone, pstC->pvUser, &stIdem);
    dm_free_tag(pstC);
    return;
  }
  if ((DM_FALSE == pstPre->bIsLocalExec) && ('\0' != pstPre->acExecDeviceID[0]))
  {
    if (DM_TRUE == pstC->bForceStopBusy)
    {
      (void)bf_cluster_rturn_cancel(0, pstPre->i64BotID, NULL);
    }
    if (DM_TRUE == bf_svc_sync_has_authed_peer(pstPre->acExecDeviceID))
    {
      bf_jbuf_st stReq;
      int iCallRc = DM_OK;
      bf__jbuf_init(&stReq, 256u);
      bf__jbuf_append(&stReq, "{");
      bf__jbuf_kv_str(&stReq, DM_FALSE, "bot_uid", pstPre->acBotUID);
      bf__jbuf_kv_str(&stReq, DM_TRUE, "reason", pstC->acReason);
      bf__jbuf_kv_bool(&stReq, DM_TRUE, "remote_host_stop_only", DM_TRUE);
      if (DM_TRUE == pstC->bForceStopBusy)
      {
        bf__jbuf_kv_bool(&stReq, DM_TRUE, "force_stop_busy", DM_TRUE);
      }
      bf__jbuf_append(&stReq, "}");
      iCallRc = bf_svc_sync_rpc_call_peer_checked(
          pstPre->acExecDeviceID, BF_RPC_CHAT_BOT_WORKER_RETIRE, 0u,
          (NULL != stReq.pcBuf) ? stReq.pcBuf : "{}", stReq.uLen, BF_RPC_WORKER_PEER_TMO_MS,
          bf__wk_on_remote_stop_done, pstC);
      bf__jbuf_fini(&stReq);
      if (DM_OK != iCallRc)
      {
        if (DM_TRUE == pstC->bForceOfflineRetire)
        {
          bf__wk_commit_retire(pstC);
        }
        else
        {
          bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, BF_CHAT_E_EXEC_OFFLINE,
                           "remote exec device unreachable");
          dm_free_tag(pstC);
        }
      }
      return;
    }
    if (DM_FALSE == pstC->bForceOfflineRetire)
    {
      bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, BF_CHAT_E_EXEC_OFFLINE,
                       "remote exec device offline");
      dm_free_tag(pstC);
      return;
    }
  }
  bf__wk_commit_retire(pstC);
}

static int bf__wk_h_retire(dm_in uint32 u32Role, dm_in const char *pcReqJson, dm_in size_t uReqLen,
                           dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                           dm_io void *pvUser)
{
  bool_t bRemoteStopOnly = dm_json_bool(pstRoot, "/remote_host_stop_only", DM_FALSE);
  bool_t bForceStopBusy = dm_json_bool(pstRoot, "/force_stop_busy", DM_FALSE);
  int64 i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  const char *pcBotUID = dm_json_str(pstRoot, "/bot_uid", NULL);
  const char *pcReason = dm_json_str(pstRoot, "/reason", "");
  bf_cluster_status_st stCl;

  if (DM_TRUE == bRemoteStopOnly)
  {
    bf__rpc_async_wrap_st *pstW = NULL;
    int iRc = DM_OK;
    if (DM_ROLE_PEER != u32Role)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "remote_host_stop_only requires peer role");
      return DM_PERM;
    }
    pstW = (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
    if (NULL == pstW)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "out of memory");
      return DM_ALLOC;
    }
    pstW->pfDone = pfDone;
    pstW->pvUser = pvUser;
    iRc = (DM_TRUE == bForceStopBusy)
              ? bf_chat_worker_host_stop_ex(i64BotID, pcBotUID, pcReason, DM_TRUE,
                                            bf__wk_on_host_stop_done, pstW)
              : bf_chat_worker_host_stop(i64BotID, pcBotUID, pcReason, bf__wk_on_host_stop_done,
                                         pstW);
    if (DM_OK != iRc)
    {
      dm_free_tag(pstW);
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    }
    return iRc;
  }

  /* Secondary 节点收到普通 retire 写请求 -> 转发集群 Primary 统一权威落盘 */
  if ((DM_ROLE_PEER != u32Role) && (DM_OK == bf_cluster_status_get(&stCl)) &&
      (BF_CROLE_PRIMARY != stCl.eRole) && (BF_CROLE_STANDALONE != stCl.eRole) &&
      (DM_TRUE == bf__wk_is_remote_dev(stCl.acPrimaryDeviceID)))
  {
    bf_rpc_fwd_opt_st stOpt;
    memset(&stOpt, 0, sizeof(stOpt));
    stOpt.pcTargetDevOpt = stCl.acPrimaryDeviceID;
    stOpt.u32LinkID = BF_RPC_CHAT_BOT_WORKER_RETIRE;
    stOpt.pcReqJson = (NULL != pcReqJson) ? pcReqJson : "{}";
    stOpt.uReqLen = (NULL != pcReqJson) ? uReqLen : 2u;
    stOpt.u32TimeoutMs = BF_RPC_WORKER_PEER_TMO_MS;
    stOpt.iOfflineErrOpt = BF_CHAT_E_EXEC_OFFLINE;
    stOpt.pcOfflineMsgOpt = "primary device offline";
    stOpt.pcErrMsgOpt = "forward retire to primary failed";
    return bf__rpc_proxy_forward(&stOpt, pfDone, pvUser);
  }

  {
    bf__wk_retire_ctx_st *pstC =
        (bf__wk_retire_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
    bf_chat_worker_retire_precheck_in_st stPre;
    int iRc = DM_OK;
    if (NULL == pstC)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "out of memory");
      return DM_ALLOC;
    }
    pstC->pfDone = pfDone;
    pstC->pvUser = pvUser;
    pstC->i64BotID = i64BotID;
    if (NULL != pcBotUID)
    {
      bf_str_copy(pstC->acBotUID, sizeof(pstC->acBotUID), pcBotUID);
    }
    bf_str_copy(pstC->acReason, sizeof(pstC->acReason), pcReason);
    pstC->bForceOfflineRetire = dm_json_bool(pstRoot, "/force_offline_retire", DM_FALSE);
    pstC->bForceStopBusy = bForceStopBusy;
    memset(&stPre, 0, sizeof(stPre));
    stPre.i64BotID = i64BotID;
    stPre.pcBotUID = pcBotUID;
    stPre.bForceStopBusy = bForceStopBusy;
    iRc = bf_chat_worker_precheck_retire(&stPre, bf__wk_on_precheck_done, pstC);
    if (DM_OK != iRc)
    {
      dm_free_tag(pstC);
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    }
    return iRc;
  }
}

/* ======================== 5936: chat.bot.worker.wake ======================== */

static void bf__wk_on_wake_done(dm_in int iRc, dm_in const bf_chat_worker_wake_out_st *pstOut,
                                dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;

  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstOut))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{\"ok\":true,\"bot\":");
  bf__chat_append_bot(&stB, &pstOut->stBot);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "active_worker_count", (uint64)pstOut->u32ActiveWorkerCount);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "quota_max", (uint64)pstOut->u32QuotaMax);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static int bf__wk_h_wake(dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                         dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW =
      (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  int64 i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  const char *pcBotUID = dm_json_str(pstRoot, "/bot_uid", NULL);
  int iRc = DM_OK;

  if (NULL == pstW)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "out of memory");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;
  iRc = bf_chat_worker_wake(i64BotID, pcBotUID, bf__wk_on_wake_done, pstW);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
  }
  return iRc;
}

/* ======================== 总分发入口 ======================== */

int bf__rpc_dispatch_worker(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                            dm_in const char *pcReqJson, dm_in size_t uReqLen,
                            dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = bf__rpc_parse_json(pcReqJson, uReqLen, &iErr);
  const dm_json_val_t *pstRoot = NULL;
  int iRc = DM_OK;

  (void)u8Flags;
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iErr, "invalid json request");
    return iErr;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  switch (u32LinkID)
  {
  case BF_RPC_CHAT_BOT_RETIRED_LIST:
    iRc = bf__wk_h_list_retired(pstRoot, pfDone, pvUser);
    break;
  case BF_RPC_CHAT_BOT_WORKER_SPAWN:
    iRc = bf__wk_h_spawn(pstRoot, pfDone, pvUser);
    break;
  case BF_RPC_CHAT_BOT_WORKER_RETIRE:
    iRc = bf__wk_h_retire(u32Role, pcReqJson, uReqLen, pstRoot, pfDone, pvUser);
    break;
  case BF_RPC_CHAT_BOT_WORKER_WAKE:
    iRc = bf__wk_h_wake(pstRoot, pfDone, pvUser);
    break;
  default:
    iRc = DM_LINK_ERR_NOT_FOUND;
    bf__rpc_emit_err(pfDone, pvUser, iRc, "worker rpc not found");
    break;
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}
