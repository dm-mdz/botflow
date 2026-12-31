/**
 ******************************************************************************
 * @file    bf_api_mcp_worker.c
 * @brief   BF-613 L4 MCP 弹性分身工具实现（botflow_worker_spawn / botflow_worker_retire）。
 *          严格遵守 BF-ARCH-01（零 #include api/agent_acp/）与 BF-ARCH-02（零跨层 SQL）：
 *          仅校验 bIsManager 并透传 i64CallerBotID / i64CallerProjID 给 L3 bf_chat_worker_*，
 *          在回调后由 L4 经 Channel 2 下发远端 work_dir 与宿主停槽 RPC。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.mcp.worker"

#include "bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm/json.h>

#include <stdio.h>
#include <string.h>

#define BF_MCP_WORKER_PEER_TMO_MS 12000u

static bf_dfx_rl_bucket_st g_stMcpWkInhRlBkt;

typedef struct bf_mcp_wk_spawn_ctx
{
  dm_conn_id_t u64ConnID;
  int64 i64CallerBotID;
  uint64 u64StartMonoMs;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  bool_t bInheritedWorkDir;
  bf_chat_worker_spawn_out_st stOut;
} bf_mcp_wk_spawn_ctx_st;

typedef struct bf_mcp_wk_retire_ctx
{
  dm_conn_id_t u64ConnID;
  int64 i64CallerBotID;
  int64 i64CallerProjID;
  uint64 u64StartMonoMs;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  int64 i64BotID;
  char acBotUID[BF_CHAT_UID_CAP];
  char acReason[128];
  bool_t bForceOfflineRetire;
  bool_t bForceStopBusy;
  bool_t bRemoteHostStopped;
  uint32 u32RemoteStoppedSlots;
  uint32 u32RemoteRevokedTokens;
  uint32 u32RemoteCancelledTodos;
} bf_mcp_wk_retire_ctx_st;

static void bf_mcp__wk_reply_spawn_ok(dm_in const bf_mcp_wk_spawn_ctx_st *pstA,
                                      dm_in const bf_chat_worker_spawn_out_st *pstOut)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acNum[192];
  int iRc = DM_OK;

  (void)snprintf(acNum, sizeof(acNum),
                 "{\"ok\":true,\"bot_id\":%lld,\"bot_uid\":", (long long)pstOut->stBot.i64ID);
  iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acNum);
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstOut->stBot.acBotUID);
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"name\":");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstOut->stBot.acName);
  if (DM_OK == iRc)
  {
    (void)snprintf(acNum, sizeof(acNum), ",\"parent_bot_id\":%lld,\"parent_bot_uid\":",
                   (long long)pstOut->stBot.i64ParentBotID);
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acNum);
  }
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstOut->stBot.acParentBotUID);
  if (DM_OK == iRc)
  {
    (void)snprintf(acNum, sizeof(acNum),
                   ",\"role_id\":%lld,\"dm_conv_id\":%lld,\"exec_device_id\":",
                   (long long)pstOut->stBot.i64RoleID, (long long)pstOut->stBot.i64DmConvID);
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acNum);
  }
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstOut->stBot.acExecDeviceID);
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"perm_mode\":");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstOut->stBot.acPermMode);
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"work_dir\":");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstOut->acWorkDir);
  if (DM_OK == iRc)
  {
    (void)snprintf(acNum, sizeof(acNum),
                   ",\"ephemeral\":true,\"active_worker_count\":%u,\"quota_max\":%u",
                   (unsigned)pstOut->u32ActiveWorkerCount, (unsigned)pstOut->u32QuotaMax);
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acNum);
  }
  if ((DM_OK == iRc) && (DM_TRUE == pstOut->bCooldownWarning))
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"cooldown_warning\":{\"reason\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstOut->acCooldownReason);
    if (DM_OK == iRc)
    {
      (void)snprintf(acNum, sizeof(acNum), ",\"remaining_sec\":%u,\"reset_at_ms\":%lld}",
                     (unsigned)pstOut->u32CooldownRemainingSec,
                     (long long)pstOut->i64CooldownResetAtMs);
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acNum);
    }
  }
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
  if ((DM_OK == iRc) && (NULL != pcBuf))
  {
    bf_mcp__reply_tool_ok(pstA->u64ConnID, pstA->acRpcIDRaw, pcBuf);
    bf_mcp__log_tool_done(pstA->i64CallerBotID, pstOut->stBot.i64DmConvID, "botflow_worker_spawn",
                          pstA->u64StartMonoMs, DM_TRUE);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, 500, pstA->acRpcIDRaw, DM_ALLOC, "out of memory");
  }
  dm_free_tag(pcBuf);
}

static void bf_mcp__wk_reply_retire_ok(dm_in const bf_mcp_wk_retire_ctx_st *pstA,
                                       dm_in const bf_chat_worker_retire_out_st *pstOut)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acNum[224];
  int iRc = DM_OK;

  (void)snprintf(acNum, sizeof(acNum),
                 "{\"ok\":true,\"bot_id\":%lld,\"bot_uid\":", (long long)pstOut->i64BotID);
  iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acNum);
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstOut->acBotUID);
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"parent_bot_uid\":");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstOut->acParentBotUID);
  if (DM_OK == iRc)
  {
    (void)snprintf(acNum, sizeof(acNum),
                   ",\"retired_ms\":%lld,\"already_retired\":%s,\"stopped_slots\":%u,"
                   "\"revoked_tokens\":%u,\"cancelled_todos\":%u,\"remote_host_stopped\":%s,"
                   "\"force_stopped_busy\":%s,\"aborted_turns\":%u}",
                   (long long)pstOut->i64RetiredMs,
                   (DM_TRUE == pstOut->bAlreadyRetired) ? "true" : "false",
                   (unsigned)pstOut->u32StoppedSlots, (unsigned)pstOut->u32RevokedTokens,
                   (unsigned)pstOut->u32CancelledTodos,
                   (DM_TRUE == pstOut->bRemoteHostStopped) ? "true" : "false",
                   (DM_TRUE == pstOut->bForceStoppedBusy) ? "true" : "false",
                   (unsigned)pstOut->u32AbortedTurns);
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acNum);
  }
  if ((DM_OK == iRc) && (NULL != pcBuf))
  {
    bf_mcp__reply_tool_ok(pstA->u64ConnID, pstA->acRpcIDRaw, pcBuf);
    bf_mcp__log_tool_done(pstA->i64CallerBotID, 0, "botflow_worker_retire", pstA->u64StartMonoMs,
                          DM_TRUE);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, 500, pstA->acRpcIDRaw, DM_ALLOC, "out of memory");
  }
  dm_free_tag(pcBuf);
}

/* ======================== botflow_worker_spawn ======================== */

static void bf_mcp__wk_log_inh_warn(dm_in const bf_mcp_wk_spawn_ctx_st *pstA, dm_in int iRc,
                                    dm_in const char *pcStep)
{
  bf_dfx_ctx_st stDfx;

  memset(&stDfx, 0, sizeof(stDfx));
  stDfx.pcOp = "WORKER_WORKDIR_INH_FAIL";
  stDfx.i64BotID = pstA->stOut.stBot.i64ID;
  stDfx.i64ConvID = pstA->stOut.stBot.i64DmConvID;
  stDfx.i32Rc = iRc;
  BF_DFX_WARN_RL(&g_stMcpWkInhRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                 "step=%s parent=%s dev=%s", pcStep, pstA->stOut.stBot.acParentBotUID,
                 pstA->stOut.stBot.acExecDeviceID);
}

static void bf_mcp__wk_on_remote_wd_done(dm_in int iRc, dm_in const char *pcRespJson,
                                         dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf_mcp_wk_spawn_ctx_st *pstA = (bf_mcp_wk_spawn_ctx_st *)pvUser;
  (void)pcRespJson;
  (void)uRespLen;
  if (NULL == pstA)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    if (DM_TRUE == pstA->bInheritedWorkDir)
    {
      pstA->stOut.acWorkDir[0] = '\0';
      pstA->stOut.bWorkDirInherited = DM_FALSE;
      bf_mcp__wk_log_inh_warn(pstA, iRc, "remote_set");
      bf_mcp__wk_reply_spawn_ok(pstA, &pstA->stOut);
      dm_free_tag(pstA);
      return;
    }
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iRc), pstA->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    dm_free_tag(pstA);
    return;
  }
  bf_mcp__wk_reply_spawn_ok(pstA, &pstA->stOut);
  dm_free_tag(pstA);
}

static int bf_mcp__wk_submit_remote_wd_set(dm_io bf_mcp_wk_spawn_ctx_st *pstA)
{
  char *pcReq = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  int iB = DM_OK;
  int iCallRc = DM_OK;

  iB = bf_mcp__sb_append_cstr(&pcReq, &uLen, &uCap, "{\"bot_uid\":");
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_json_str(&pcReq, &uLen, &uCap, pstA->stOut.stBot.acBotUID);
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcReq, &uLen, &uCap, ",\"device_id\":");
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_json_str(&pcReq, &uLen, &uCap, pstA->stOut.stBot.acExecDeviceID);
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcReq, &uLen, &uCap, ",\"local_work_dir\":");
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_json_str(&pcReq, &uLen, &uCap, pstA->stOut.acWorkDir);
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcReq, &uLen, &uCap, "}");
  if ((DM_OK != iB) || (NULL == pcReq))
  {
    dm_free_tag(pcReq);
    return DM_ALLOC;
  }
  iCallRc = bf_svc_sync_rpc_call_peer_checked(
      pstA->stOut.stBot.acExecDeviceID, BF_RPC_DEV_BOT_WORK_DIR_SET, 0u, pcReq, uLen,
      BF_MCP_WORKER_PEER_TMO_MS, bf_mcp__wk_on_remote_wd_done, pstA);
  dm_free_tag(pcReq);
  return iCallRc;
}

static void bf_mcp__wk_on_remote_parent_wd_got(dm_in int iRc, dm_in const char *pcRespJson,
                                               dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf_mcp_wk_spawn_ctx_st *pstA = (bf_mcp_wk_spawn_ctx_st *)pvUser;
  dm_json_doc_t *pstDoc = NULL;
  const char *pcDir = NULL;
  int iErr = DM_OK;

  if (NULL == pstA)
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
        bf_str_copy(pstA->stOut.acWorkDir, sizeof(pstA->stOut.acWorkDir), pcDir);
        pstA->stOut.bWorkDirInherited = DM_TRUE;
      }
      dm_json_doc_free(pstDoc);
    }
  }
  else if (DM_OK != iRc)
  {
    bf_mcp__wk_log_inh_warn(pstA, iRc, "remote_get");
  }
  if ('\0' != pstA->stOut.acWorkDir[0])
  {
    int iSetRc = bf_mcp__wk_submit_remote_wd_set(pstA);
    if (DM_OK == iSetRc)
    {
      return;
    }
    pstA->stOut.acWorkDir[0] = '\0';
    pstA->stOut.bWorkDirInherited = DM_FALSE;
    bf_mcp__wk_log_inh_warn(pstA, iSetRc, "remote_set_submit");
  }
  bf_mcp__wk_reply_spawn_ok(pstA, &pstA->stOut);
  dm_free_tag(pstA);
}

static void bf_mcp__wk_on_spawn_done(dm_in int iRc, dm_in const bf_chat_worker_spawn_out_st *pstOut,
                                     dm_io void *pvUser)
{
  bf_mcp_wk_spawn_ctx_st *pstA = (bf_mcp_wk_spawn_ctx_st *)pvUser;
  if (NULL == pstA)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstOut))
  {
    int iErr = (DM_OK != iRc) ? iRc : DM_FAILD;
    const char *pcMsg = ((BF_CLUSTER_E_VENDOR_COOLDOWN == iErr) && (NULL != pstOut) &&
                         ('\0' != pstOut->acCooldownReason[0]))
                            ? pstOut->acCooldownReason
                            : bf_errno_name(iErr);
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iErr), pstA->acRpcIDRaw,
                          iErr, pcMsg);
    dm_free_tag(pstA);
    return;
  }
  if ((DM_TRUE == pstOut->bNeedRemoteWorkDir) && ('\0' != pstOut->acWorkDir[0]) &&
      ('\0' != pstOut->stBot.acExecDeviceID[0]))
  {
    int iCallRc = DM_OK;
    pstA->stOut = *pstOut;
    pstA->bInheritedWorkDir = DM_FALSE;
    iCallRc = bf_mcp__wk_submit_remote_wd_set(pstA);
    if (DM_OK != iCallRc)
    {
      bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iCallRc), pstA->acRpcIDRaw,
                            iCallRc, bf_errno_name(iCallRc));
      dm_free_tag(pstA);
    }
    return;
  }
  if ((DM_TRUE == pstOut->bRemoteExec) && ('\0' == pstOut->acWorkDir[0]) &&
      ('\0' != pstOut->stBot.acParentBotUID[0]) && ('\0' != pstOut->stBot.acExecDeviceID[0]))
  {
    char *pcReq = NULL;
    size_t uLen = 0u;
    size_t uCap = 0u;
    int iB = DM_OK;
    int iCallRc = DM_ALLOC;

    pstA->stOut = *pstOut;
    pstA->bInheritedWorkDir = DM_TRUE;
    iB = bf_mcp__sb_append_cstr(&pcReq, &uLen, &uCap, "{\"bot_uid\":");
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_json_str(&pcReq, &uLen, &uCap, pstOut->stBot.acParentBotUID);
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_cstr(&pcReq, &uLen, &uCap, ",\"device_id\":");
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_json_str(&pcReq, &uLen, &uCap, pstOut->stBot.acExecDeviceID);
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_cstr(&pcReq, &uLen, &uCap, "}");
    if ((DM_OK == iB) && (NULL != pcReq))
    {
      iCallRc = bf_svc_sync_rpc_call_peer_checked(
          pstOut->stBot.acExecDeviceID, BF_RPC_DEV_BOT_WORK_DIR_GET, 0u, pcReq, uLen,
          BF_MCP_WORKER_PEER_TMO_MS, bf_mcp__wk_on_remote_parent_wd_got, pstA);
    }
    dm_free_tag(pcReq);
    if (DM_OK == iCallRc)
    {
      return;
    }
    bf_mcp__wk_log_inh_warn(pstA, iCallRc, "remote_get_submit");
    bf_mcp__wk_reply_spawn_ok(pstA, &pstA->stOut);
    dm_free_tag(pstA);
    return;
  }
  bf_mcp__wk_reply_spawn_ok(pstA, pstOut);
  dm_free_tag(pstA);
}

typedef struct bf_mcp_wk_uid_chk
{
  dm_conn_id_t u64ConnID;
  int64 i64CallerBotID;
  int64 i64CallerProjID;
  uint64 u64StartMonoMs;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  char acParentBotUID[BF_CHAT_UID_CAP];
  char acLabel[BF_CHAT_NAME_CAP];
  char acWorkDir[BF_CHAT_PATH_CAP];
  char acExecDeviceID[BF_CHAT_DEV_CAP];
  char acPermMode[BF_CHAT_SHORT_CAP];
} bf_mcp_wk_uid_chk_st;

static void bf_mcp__wk_submit_spawn(dm_in dm_conn_id_t u64ConnID, dm_in int64 i64CallerBotID,
                                    dm_in uint64 u64StartMonoMs, dm_in const char *pcRpcIDRaw,
                                    dm_in const bf_chat_worker_spawn_in_st *pstIn)
{
  bf_mcp_wk_spawn_ctx_st *pstA =
      (bf_mcp_wk_spawn_ctx_st *)dm_calloc_tag(1u, sizeof(*pstA), BF_MEM_TAG_HTTP);
  int iRc = DM_OK;

  if (NULL == pstA)
  {
    bf_mcp__reply_rpc_err(u64ConnID, 500, pcRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstA->u64ConnID = u64ConnID;
  pstA->i64CallerBotID = i64CallerBotID;
  pstA->u64StartMonoMs = u64StartMonoMs;
  bf_str_copy(pstA->acRpcIDRaw, sizeof(pstA->acRpcIDRaw), pcRpcIDRaw);

  iRc = bf_chat_worker_spawn(pstIn, bf_mcp__wk_on_spawn_done, pstA);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(u64ConnID, bf_mcp__http_status_for_err(iRc), pcRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    dm_free_tag(pstA);
  }
}

static void bf_mcp__wk_on_foreman_uid_checked(dm_in int iRc, dm_in const bf_chat_bot_st *pastBots,
                                              dm_in uint32 u32Count, dm_io void *pvUser)
{
  bf_mcp_wk_uid_chk_st *pstC = (bf_mcp_wk_uid_chk_st *)pvUser;
  bf_chat_worker_spawn_in_st stIn;
  uint32 u32I = 0u;

  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK == iRc) && (NULL != pastBots))
  {
    for (u32I = 0u; u32I < u32Count; u32I++)
    {
      if ((0 == strcmp(pastBots[u32I].acBotUID, pstC->acParentBotUID)) &&
          (DM_TRUE == bf_mcp__is_director_bot(pstC->i64CallerProjID, pastBots[u32I].i64ID)))
      {
        bf_mcp__reply_rpc_err(pstC->u64ConnID, 403, pstC->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                              "foreman cannot clone Tier-1 director bot");
        dm_free_tag(pstC);
        return;
      }
    }
  }
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64CallerBotID = pstC->i64CallerBotID;
  stIn.i64CallerProjID = pstC->i64CallerProjID;
  stIn.pcParentBotUID = pstC->acParentBotUID;
  stIn.pcLabel = ('\0' != pstC->acLabel[0]) ? pstC->acLabel : NULL;
  stIn.pcWorkDir = ('\0' != pstC->acWorkDir[0]) ? pstC->acWorkDir : NULL;
  stIn.pcExecDeviceID = ('\0' != pstC->acExecDeviceID[0]) ? pstC->acExecDeviceID : NULL;
  stIn.pcPermMode = ('\0' != pstC->acPermMode[0]) ? pstC->acPermMode : NULL;
  bf_mcp__wk_submit_spawn(pstC->u64ConnID, pstC->i64CallerBotID, pstC->u64StartMonoMs,
                          pstC->acRpcIDRaw, &stIn);
  dm_free_tag(pstC);
}

static bool_t bf_mcp__wk_has_nonempty(dm_in const char *pcStr)
{
  return ((NULL != pcStr) && ('\0' != pcStr[0])) ? DM_TRUE : DM_FALSE;
}

static bool_t bf_mcp__wk_foreman_check_uid_async(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                                 dm_in const bf_chat_worker_spawn_in_st *pstIn)
{
  int64 i64ByUid = bf_chat_bot_find_id_by_uid_cached(pstIn->pcParentBotUID);
  bf_mcp_wk_uid_chk_st *pstC = NULL;
  int iListRc = DM_OK;

  if ((i64ByUid > 0) && (DM_TRUE == bf_mcp__is_director_bot(pstCtx->i64ProjID, i64ByUid)))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "foreman cannot clone Tier-1 director bot");
    return DM_TRUE;
  }
  if (i64ByUid > 0)
  {
    return DM_FALSE;
  }
  pstC = (bf_mcp_wk_uid_chk_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_MEM_TAG_HTTP);
  if (NULL == pstC)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return DM_TRUE;
  }
  pstC->u64ConnID = pstCtx->u64ConnID;
  pstC->i64CallerBotID = pstCtx->i64BotID;
  pstC->i64CallerProjID = pstCtx->i64ProjID;
  pstC->u64StartMonoMs = pstCtx->u64StartMonoMs;
  bf_str_copy(pstC->acRpcIDRaw, sizeof(pstC->acRpcIDRaw), pstCtx->acRpcIDRaw);
  bf_str_copy(pstC->acParentBotUID, sizeof(pstC->acParentBotUID), pstIn->pcParentBotUID);
  bf_str_copy(pstC->acLabel, sizeof(pstC->acLabel), (NULL != pstIn->pcLabel) ? pstIn->pcLabel : "");
  bf_str_copy(pstC->acWorkDir, sizeof(pstC->acWorkDir),
              (NULL != pstIn->pcWorkDir) ? pstIn->pcWorkDir : "");
  bf_str_copy(pstC->acExecDeviceID, sizeof(pstC->acExecDeviceID),
              (NULL != pstIn->pcExecDeviceID) ? pstIn->pcExecDeviceID : "");
  bf_str_copy(pstC->acPermMode, sizeof(pstC->acPermMode),
              (NULL != pstIn->pcPermMode) ? pstIn->pcPermMode : "");
  iListRc = bf_chat_bot_list(pstCtx->i64ProjID, DM_TRUE, bf_mcp__wk_on_foreman_uid_checked, pstC);
  if (DM_OK != iListRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iListRc),
                          pstCtx->acRpcIDRaw, iListRc, bf_errno_name(iListRc));
    dm_free_tag(pstC);
  }
  return DM_TRUE;
}

static void bf_mcp__tool_worker_spawn(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                      dm_in const dm_json_val_t *pstRoot)
{
  bf_chat_worker_spawn_in_st stIn;
  bf_mcp_tier_et eTier = bf_mcp_caller_tier(pstCtx);

  if (DM_TRUE == bf_mcp__reject_vault_perm_arg(pstCtx, pstRoot, "botflow_worker_spawn"))
  {
    return;
  }
  if (DM_TRUE != bf_mcp_tier_at_least(pstCtx, BF_MCP_TIER_FOREMAN))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "botflow_worker_spawn requires foreman or director bot");
    return;
  }
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64CallerBotID = pstCtx->i64BotID;
  stIn.i64CallerProjID = pstCtx->i64ProjID;
  stIn.i64ParentBotID = dm_json_int(pstRoot, "/params/arguments/parent_bot_id", 0);
  stIn.pcParentBotUID = dm_json_str(pstRoot, "/params/arguments/parent_bot_uid", NULL);
  stIn.pcLabel = dm_json_str(pstRoot, "/params/arguments/label", NULL);
  stIn.pcWorkDir = dm_json_str(pstRoot, "/params/arguments/work_dir", NULL);
  stIn.pcExecDeviceID = dm_json_str(pstRoot, "/params/arguments/exec_device_id", NULL);
  stIn.pcVendor = dm_json_str(pstRoot, "/params/arguments/vendor", NULL);
  stIn.pcModel = dm_json_str(pstRoot, "/params/arguments/model", NULL);
  stIn.pcEffort = dm_json_str(pstRoot, "/params/arguments/effort", NULL);
  stIn.pcPermMode = dm_json_str(pstRoot, "/params/arguments/perm_mode", NULL);
  stIn.bAllowCooledDown = dm_json_bool(pstRoot, "/params/arguments/allow_cooled_down", DM_FALSE);

  if ((stIn.i64ParentBotID <= 0) && (DM_FALSE == bf_mcp__wk_has_nonempty(stIn.pcParentBotUID)))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing parent_bot_id or parent_bot_uid");
    return;
  }
  /* P0-2: 工头严禁覆写 vendor/model/effort/allow_cooled_down，且严禁克隆一级项目管理 */
  if (BF_MCP_TIER_FOREMAN == eTier)
  {
    if ((DM_TRUE == bf_mcp__wk_has_nonempty(stIn.pcVendor)) ||
        (DM_TRUE == bf_mcp__wk_has_nonempty(stIn.pcModel)) ||
        (DM_TRUE == bf_mcp__wk_has_nonempty(stIn.pcEffort)) || (DM_TRUE == stIn.bAllowCooledDown))
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                            "foreman cannot override vendor/model/effort/allow_cooled_down");
      return;
    }
    if ((stIn.i64ParentBotID > 0) &&
        (DM_TRUE == bf_mcp__is_director_bot(pstCtx->i64ProjID, stIn.i64ParentBotID)))
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                            "foreman cannot clone Tier-1 director bot");
      return;
    }
    if ((stIn.i64ParentBotID <= 0) &&
        (DM_TRUE == bf_mcp__wk_foreman_check_uid_async(pstCtx, &stIn)))
    {
      return;
    }
  }
  bf_mcp__wk_submit_spawn(pstCtx->u64ConnID, pstCtx->i64BotID, pstCtx->u64StartMonoMs,
                          pstCtx->acRpcIDRaw, &stIn);
}

/* ======================== botflow_worker_retire ======================== */

static void bf_mcp__wk_on_retire_done(dm_in int iRc,
                                      dm_in const bf_chat_worker_retire_out_st *pstOut,
                                      dm_io void *pvUser)
{
  bf_mcp_wk_retire_ctx_st *pstA = (bf_mcp_wk_retire_ctx_st *)pvUser;
  if (NULL == pstA)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstOut))
  {
    int iErr = (DM_OK != iRc) ? iRc : DM_FAILD;
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iErr), pstA->acRpcIDRaw,
                          iErr, bf_errno_name(iErr));
    dm_free_tag(pstA);
    return;
  }
  bf_mcp__wk_reply_retire_ok(pstA, pstOut);
  dm_free_tag(pstA);
}

static void bf_mcp__wk_commit_retire(dm_io bf_mcp_wk_retire_ctx_st *pstA)
{
  bf_chat_worker_retire_in_st stIn;
  int iRc = DM_OK;

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64CallerBotID = pstA->i64CallerBotID;
  stIn.i64CallerProjID = pstA->i64CallerProjID;
  stIn.i64BotID = pstA->i64BotID;
  stIn.pcBotUID = ('\0' != pstA->acBotUID[0]) ? pstA->acBotUID : NULL;
  stIn.pcReason = ('\0' != pstA->acReason[0]) ? pstA->acReason : NULL;
  stIn.bForceOfflineRetire = pstA->bForceOfflineRetire;
  stIn.bForceStopBusy = pstA->bForceStopBusy;
  stIn.bRemoteHostStopped = pstA->bRemoteHostStopped;
  stIn.u32RemoteStoppedSlots = pstA->u32RemoteStoppedSlots;
  stIn.u32RemoteRevokedTokens = pstA->u32RemoteRevokedTokens;
  stIn.u32RemoteCancelledTodos = pstA->u32RemoteCancelledTodos;
  iRc = bf_chat_worker_retire(&stIn, bf_mcp__wk_on_retire_done, pstA);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iRc), pstA->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    dm_free_tag(pstA);
  }
}

static void bf_mcp__wk_on_remote_stop_done(dm_in int iRc, dm_in const char *pcRespJson,
                                           dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf_mcp_wk_retire_ctx_st *pstA = (bf_mcp_wk_retire_ctx_st *)pvUser;
  if (NULL == pstA)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    if ((BF_CHAT_E_WORKER_BUSY == iRc) || (DM_FALSE == pstA->bForceOfflineRetire))
    {
      bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iRc), pstA->acRpcIDRaw,
                            iRc, bf_errno_name(iRc));
      dm_free_tag(pstA);
      return;
    }
    bf_mcp__wk_commit_retire(pstA);
    return;
  }
  if ((NULL != pcRespJson) && (uRespLen > 0u))
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstD = dm_json_read(pcRespJson, uRespLen, 8192u, &iErr);
    if (NULL != pstD)
    {
      const dm_json_val_t *pstR = dm_json_doc_root(pstD);
      pstA->u32RemoteStoppedSlots = (uint32)dm_json_u64(pstR, "/stopped_slots", 0u);
      pstA->u32RemoteRevokedTokens = (uint32)dm_json_u64(pstR, "/revoked_tokens", 0u);
      pstA->u32RemoteCancelledTodos = (uint32)dm_json_u64(pstR, "/cancelled_todos", 0u);
      dm_json_doc_free(pstD);
    }
  }
  pstA->bRemoteHostStopped = DM_TRUE;
  bf_mcp__wk_commit_retire(pstA);
}

static void bf_mcp__wk_dispatch_remote_stop(dm_io bf_mcp_wk_retire_ctx_st *pstA,
                                            dm_in const bf_chat_worker_retire_precheck_out_st *pstP)
{
  char *pcReq = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  int iB = DM_OK;
  int iCallRc = DM_OK;

  iB = bf_mcp__sb_append_cstr(&pcReq, &uLen, &uCap, "{\"bot_uid\":");
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_json_str(&pcReq, &uLen, &uCap, pstP->acBotUID);
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcReq, &uLen, &uCap, ",\"reason\":");
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_json_str(&pcReq, &uLen, &uCap, pstA->acReason);
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcReq, &uLen, &uCap,
                                (DM_TRUE == pstA->bForceStopBusy)
                                    ? ",\"remote_host_stop_only\":true,\"force_stop_busy\":true}"
                                    : ",\"remote_host_stop_only\":true}");
  if ((DM_OK != iB) || (NULL == pcReq))
  {
    dm_free_tag(pcReq);
    bf_mcp__reply_rpc_err(pstA->u64ConnID, 500, pstA->acRpcIDRaw, DM_ALLOC, "out of memory");
    dm_free_tag(pstA);
    return;
  }
  iCallRc = bf_svc_sync_rpc_call_peer_checked(pstP->acExecDeviceID, BF_RPC_CHAT_BOT_WORKER_RETIRE,
                                              0u, pcReq, uLen, BF_MCP_WORKER_PEER_TMO_MS,
                                              bf_mcp__wk_on_remote_stop_done, pstA);
  dm_free_tag(pcReq);
  if (DM_OK != iCallRc)
  {
    if (DM_TRUE == pstA->bForceOfflineRetire)
    {
      bf_mcp__wk_commit_retire(pstA);
    }
    else
    {
      bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(BF_CHAT_E_EXEC_OFFLINE),
                            pstA->acRpcIDRaw, BF_CHAT_E_EXEC_OFFLINE,
                            bf_errno_name(BF_CHAT_E_EXEC_OFFLINE));
      dm_free_tag(pstA);
    }
  }
}

static void bf_mcp__wk_on_precheck_done(dm_in int iRc,
                                        dm_in const bf_chat_worker_retire_precheck_out_st *pstPre,
                                        dm_io void *pvUser)
{
  bf_mcp_wk_retire_ctx_st *pstA = (bf_mcp_wk_retire_ctx_st *)pvUser;
  if (NULL == pstA)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstPre))
  {
    int iErr = (DM_OK != iRc) ? iRc : DM_FAILD;
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iErr), pstA->acRpcIDRaw,
                          iErr, bf_errno_name(iErr));
    dm_free_tag(pstA);
    return;
  }
  pstA->i64BotID = pstPre->i64BotID;
  bf_str_copy(pstA->acBotUID, sizeof(pstA->acBotUID), pstPre->acBotUID);
  if (DM_TRUE == pstPre->bAlreadyRetired)
  {
    bf_chat_worker_retire_out_st stIdem;
    memset(&stIdem, 0, sizeof(stIdem));
    stIdem.i64BotID = pstPre->i64BotID;
    bf_str_copy(stIdem.acBotUID, sizeof(stIdem.acBotUID), pstPre->acBotUID);
    bf_str_copy(stIdem.acParentBotUID, sizeof(stIdem.acParentBotUID), pstPre->acParentBotUID);
    stIdem.i64RetiredMs = pstPre->i64RetiredMs;
    stIdem.bAlreadyRetired = DM_TRUE;
    bf_mcp__wk_reply_retire_ok(pstA, &stIdem);
    dm_free_tag(pstA);
    return;
  }
  if ((DM_FALSE == pstPre->bIsLocalExec) && ('\0' != pstPre->acExecDeviceID[0]))
  {
    if (DM_TRUE == pstA->bForceStopBusy)
    {
      (void)bf_cluster_rturn_cancel(0, pstPre->i64BotID, NULL);
    }
    if (DM_TRUE == bf_svc_sync_has_authed_peer(pstPre->acExecDeviceID))
    {
      bf_mcp__wk_dispatch_remote_stop(pstA, pstPre);
      return;
    }
    if (DM_FALSE == pstA->bForceOfflineRetire)
    {
      bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(BF_CHAT_E_EXEC_OFFLINE),
                            pstA->acRpcIDRaw, BF_CHAT_E_EXEC_OFFLINE,
                            bf_errno_name(BF_CHAT_E_EXEC_OFFLINE));
      dm_free_tag(pstA);
      return;
    }
  }
  bf_mcp__wk_commit_retire(pstA);
}

static void bf_mcp__tool_worker_retire(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                       dm_in const dm_json_val_t *pstRoot)
{
  bf_chat_worker_retire_precheck_in_st stPre;
  bf_mcp_wk_retire_ctx_st *pstA = NULL;
  int64 i64BotID = 0;
  const char *pcBotUID = NULL;
  const char *pcReason = NULL;
  int iRc = DM_OK;

  if (DM_TRUE != bf_mcp_tier_at_least(pstCtx, BF_MCP_TIER_FOREMAN))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "botflow_worker_retire requires foreman or director bot");
    return;
  }
  i64BotID = dm_json_int(pstRoot, "/params/arguments/bot_id", 0);
  pcBotUID = dm_json_str(pstRoot, "/params/arguments/bot_uid", NULL);
  pcReason = dm_json_str(pstRoot, "/params/arguments/reason", "");
  if ((i64BotID <= 0) && ((NULL == pcBotUID) || ('\0' == pcBotUID[0])))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing bot_id or bot_uid");
    return;
  }
  if ((i64BotID > 0) && (DM_TRUE == bf_mcp__is_director_bot(pstCtx->i64ProjID, i64BotID)))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "cannot retire Tier-1 director bot");
    return;
  }
  pstA = (bf_mcp_wk_retire_ctx_st *)dm_calloc_tag(1u, sizeof(*pstA), BF_MEM_TAG_HTTP);
  if (NULL == pstA)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstA->u64ConnID = pstCtx->u64ConnID;
  pstA->i64CallerBotID = pstCtx->i64BotID;
  pstA->i64CallerProjID = pstCtx->i64ProjID;
  pstA->u64StartMonoMs = pstCtx->u64StartMonoMs;
  bf_str_copy(pstA->acRpcIDRaw, sizeof(pstA->acRpcIDRaw), pstCtx->acRpcIDRaw);
  pstA->i64BotID = i64BotID;
  if (NULL != pcBotUID)
  {
    bf_str_copy(pstA->acBotUID, sizeof(pstA->acBotUID), pcBotUID);
  }
  bf_str_copy(pstA->acReason, sizeof(pstA->acReason), pcReason);
  pstA->bForceOfflineRetire =
      dm_json_bool(pstRoot, "/params/arguments/force_offline_retire", DM_FALSE);
  pstA->bForceStopBusy = dm_json_bool(pstRoot, "/params/arguments/force_stop_busy", DM_FALSE);

  memset(&stPre, 0, sizeof(stPre));
  stPre.i64CallerBotID = pstCtx->i64BotID;
  stPre.i64CallerProjID = pstCtx->i64ProjID;
  stPre.i64BotID = i64BotID;
  stPre.pcBotUID = pcBotUID;
  stPre.bForceStopBusy = pstA->bForceStopBusy;
  iRc = bf_chat_worker_precheck_retire(&stPre, bf_mcp__wk_on_precheck_done, pstA);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    dm_free_tag(pstA);
  }
}

bool_t bf_mcp__dispatch_worker(dm_in const bf_mcp_call_ctx_st *pstCtx, dm_in const char *pcToolName,
                               dm_in const dm_json_val_t *pstRoot)
{
  if (0 == strcmp(pcToolName, "botflow_worker_spawn"))
  {
    bf_mcp__tool_worker_spawn(pstCtx, pstRoot);
    return DM_TRUE;
  }
  if (0 == strcmp(pcToolName, "botflow_worker_retire"))
  {
    bf_mcp__tool_worker_retire(pstCtx, pstRoot);
    return DM_TRUE;
  }
  return DM_FALSE;
}

/* ========================================================================== */
/* ANOM-1: 从节点 MCP 切机 / 纳管设备经 Channel 2 (6427/6429) 转发主控          */
/* ========================================================================== */

typedef struct bf_mcp_dev_fwd_ctx
{
  dm_conn_id_t u64ConnID;
  int64 i64BotID;
  uint32 u32LinkID;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  char acTargetDev[BF_CLUSTER_DEV_ID_CAP];
  char acMode[24];
  bool_t bHasExpected;
  int64 i64Expected;
  bf_bot_managed_item_st astItems[32];
  uint32 u32ItemCount;
  bf_bot_exec_switch_resp_st stSwResp;
} bf_mcp_dev_fwd_ctx_st;

static void bf_mcp__on_sw_mirror_done(dm_in int iRc, dm_in int64 i64NewEpoch, dm_io void *pvUser)
{
  bf_mcp_dev_fwd_ctx_st *pstF = (bf_mcp_dev_fwd_ctx_st *)pvUser;
  (void)i64NewEpoch;
  if (NULL == pstF)
    return;
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstF->u64ConnID, bf_mcp__http_status_for_err(iRc), pstF->acRpcIDRaw, iRc,
                          "follower mirror persist failed");
    dm_free_tag(pstF);
    return;
  }
  if (NULL != g_stMcpSrv.stOpt.pfOnExecSwitched)
    (void)g_stMcpSrv.stOpt.pfOnExecSwitched(
        pstF->stSwResp.i64BotID, pstF->stSwResp.acExecDeviceID, pstF->stSwResp.i64BindEpoch,
        pstF->stSwResp.u32DispatchedQueued, g_stMcpSrv.stOpt.pvUser);
  bf_mcp__reply_switch_resp(pstF->u64ConnID, pstF->acRpcIDRaw, &pstF->stSwResp);
  dm_free_tag(pstF);
}

static int bf_mcp__build_dev_fwd_json(dm_in const bf_mcp_dev_fwd_ctx_st *pstF,
                                      dm_in const char *pcBotUid, dm_out char **ppcOut,
                                      dm_out size_t *puLenOut)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  int iRc = DM_OK;
  uint32 u32I = 0u;

  *ppcOut = NULL;
  *puLenOut = 0u;
  iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"bot_uid\":");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcBotUid);
  if (BF_RPC_BOT_EXEC_DEVICE_SWITCH == pstF->u32LinkID)
  {
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"target_device_id\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstF->acTargetDev);
    if ((DM_OK == iRc) && (DM_TRUE == pstF->bHasExpected))
    {
      char acEp[64];
      (void)snprintf(acEp, sizeof(acEp), ",\"expected_bind_epoch\":%lld",
                     (long long)pstF->i64Expected);
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acEp);
    }
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"mode\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstF->acMode);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
  }
  else
  {
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"items\":[");
    for (u32I = 0u; (DM_OK == iRc) && (u32I < pstF->u32ItemCount); u32I++)
    {
      const bf_bot_managed_item_st *pstIt = &pstF->astItems[u32I];
      char acTail[96];
      if (u32I > 0u)
        iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
      if (DM_OK == iRc)
        iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"target_device_id\":");
      if (DM_OK == iRc)
        iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstIt->acTargetDeviceID);
      if (DM_OK == iRc)
      {
        (void)snprintf(acTail, sizeof(acTail), ",\"enabled\":%s,\"scope_mask\":%u}",
                       (DM_TRUE == pstIt->bEnabled) ? "true" : "false", pstIt->u32ScopeMask);
        iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acTail);
      }
    }
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]}");
  }
  if ((DM_OK != iRc) || (NULL == pcBuf))
  {
    dm_free_tag(pcBuf);
    return (DM_OK != iRc) ? iRc : DM_ALLOC;
  }
  *ppcOut = pcBuf;
  *puLenOut = uLen;
  return DM_OK;
}

static void bf_mcp__on_dev_fwd_done(dm_in int iRc, dm_in const char *pcRespJson,
                                    dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf_mcp_dev_fwd_ctx_st *pstF = (bf_mcp_dev_fwd_ctx_st *)pvUser;
  dm_json_doc_t *pstDoc = NULL;
  int iErr = DM_OK;

  if (NULL == pstF)
    return;
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstF->u64ConnID, bf_mcp__http_status_for_err(iRc), pstF->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    dm_free_tag(pstF);
    return;
  }
  if ((NULL != pcRespJson) && (uRespLen > 0u))
    pstDoc = dm_json_read(pcRespJson, uRespLen, 8192u, &iErr);
  if (BF_RPC_BOT_EXEC_DEVICE_SWITCH == pstF->u32LinkID)
  {
    bf_bot_exec_switch_resp_st stResp;
    memset(&stResp, 0, sizeof(stResp));
    stResp.bOk = DM_TRUE;
    stResp.i64BotID = pstF->i64BotID;
    bf_str_copy(stResp.acExecDeviceID, sizeof(stResp.acExecDeviceID), pstF->acTargetDev);
    bf_str_copy(stResp.acState, sizeof(stResp.acState), "committed");
    if (NULL != pstDoc)
    {
      const dm_json_val_t *pstR = dm_json_doc_root(pstDoc);
      const char *pcExec = dm_json_str(pstR, "/exec_device_id", NULL);
      const char *pcState = dm_json_str(pstR, "/state", NULL);
      if ((NULL != pcExec) && ('\0' != pcExec[0]))
        bf_str_copy(stResp.acExecDeviceID, sizeof(stResp.acExecDeviceID), pcExec);
      if ((NULL != pcState) && ('\0' != pcState[0]))
        bf_str_copy(stResp.acState, sizeof(stResp.acState), pcState);
      stResp.i64BindEpoch = dm_json_int(pstR, "/bind_epoch", 0);
      stResp.u32DispatchedQueued = (uint32)dm_json_u64(pstR, "/dispatched_queued", 0u);
    }
    if ((0 == strcmp(stResp.acState, "committed")) && (stResp.i64BotID > 0) &&
        ('\0' != stResp.acExecDeviceID[0]) && (stResp.i64BindEpoch > 0))
    {
      int iMirRc = DM_OK;
      pstF->stSwResp = stResp;
      if (NULL != pstDoc)
        dm_json_doc_free(pstDoc);
      iMirRc =
          bf_cluster_bot_apply_remote_commit(stResp.i64BotID, stResp.acExecDeviceID,
                                             stResp.i64BindEpoch, bf_mcp__on_sw_mirror_done, pstF);
      if (DM_OK != iMirRc)
        bf_mcp__on_sw_mirror_done(iMirRc, 0, pstF);
      return;
    }
    if (NULL != g_stMcpSrv.stOpt.pfOnExecSwitched)
      (void)g_stMcpSrv.stOpt.pfOnExecSwitched(stResp.i64BotID, stResp.acExecDeviceID,
                                              stResp.i64BindEpoch, stResp.u32DispatchedQueued,
                                              g_stMcpSrv.stOpt.pvUser);
    bf_mcp__reply_switch_resp(pstF->u64ConnID, pstF->acRpcIDRaw, &stResp);
  }
  else
  {
    char acResp[96];
    uint32 u32Managed =
        (NULL != pstDoc) ? (uint32)dm_json_u64(dm_json_doc_root(pstDoc), "/managed_count", 0u) : 0u;
    (void)snprintf(acResp, sizeof(acResp), "{\"ok\":true,\"managed_count\":%u}", u32Managed);
    bf_mcp__reply_tool_ok(pstF->u64ConnID, pstF->acRpcIDRaw, acResp);
  }
  if (NULL != pstDoc)
    dm_json_doc_free(pstDoc);
  dm_free_tag(pstF);
}

static void bf_mcp__dev_fwd_send(dm_io bf_mcp_dev_fwd_ctx_st *pstF, dm_in const char *pcBotUid)
{
  char *pcReq = NULL;
  size_t uLen = 0u;
  int iRc = DM_OK;

  iRc = bf_mcp__build_dev_fwd_json(pstF, pcBotUid, &pcReq, &uLen);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstF->u64ConnID, 500, pstF->acRpcIDRaw, iRc, "out of memory");
    dm_free_tag(pstF);
    return;
  }
  iRc = bf_svc_sync_rpc_call_primary(pstF->u32LinkID, 0u, pcReq, uLen, BF_MCP_WORKER_PEER_TMO_MS,
                                     bf_mcp__on_dev_fwd_done, pstF);
  dm_free_tag(pcReq);
  if (DM_OK != iRc)
  {
    if ((DM_NOT_FOUND == iRc) ||
        ((DM_INVALID == iRc) && (DM_FALSE == bf_svc_sync_has_authed_peer(NULL))))
    {
      bf_mcp__reply_rpc_err(
          pstF->u64ConnID, bf_mcp__http_status_for_err(BF_CLUSTER_E_DEVICE_OFFLINE),
          pstF->acRpcIDRaw, BF_CLUSTER_E_DEVICE_OFFLINE, "primary device offline");
    }
    else
    {
      bf_mcp__reply_rpc_err(pstF->u64ConnID, bf_mcp__http_status_for_err(iRc), pstF->acRpcIDRaw,
                            iRc, bf_errno_name(iRc));
    }
    dm_free_tag(pstF);
  }
}

static void bf_mcp__on_dev_fwd_bot_loaded(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot,
                                          dm_io void *pvUser)
{
  bf_mcp_dev_fwd_ctx_st *pstF = (bf_mcp_dev_fwd_ctx_st *)pvUser;
  if (NULL == pstF)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstBot) || ('\0' == pstBot->acBotUID[0]))
  {
    int iCode = (DM_OK != iRc) ? iRc : DM_NOT_FOUND;
    bf_mcp__reply_rpc_err(pstF->u64ConnID, bf_mcp__http_status_for_err(iCode), pstF->acRpcIDRaw,
                          iCode, "bot uid not found");
    dm_free_tag(pstF);
    return;
  }
  bf_mcp__dev_fwd_send(pstF, pstBot->acBotUID);
}

static void bf_mcp__start_dev_fwd(dm_io bf_mcp_dev_fwd_ctx_st *pstF, dm_in const char *pcUidOpt)
{
  char acUid[BF_CHAT_UID_CAP];
  int iRc = DM_OK;

  if ((NULL != pcUidOpt) && ('\0' != pcUidOpt[0]))
  {
    bf_mcp__dev_fwd_send(pstF, pcUidOpt);
    return;
  }
  memset(acUid, 0, sizeof(acUid));
  if (DM_OK == bf_chat_bot_get_uid_cached(pstF->i64BotID, acUid, sizeof(acUid)))
  {
    bf_mcp__dev_fwd_send(pstF, acUid);
    return;
  }
  iRc = bf_chat_bot_get(pstF->i64BotID, bf_mcp__on_dev_fwd_bot_loaded, pstF);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstF->u64ConnID, bf_mcp__http_status_for_err(iRc), pstF->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    dm_free_tag(pstF);
  }
}

bool_t bf_mcp__try_fwd_switch_exec_device(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                          dm_in const bf_bot_exec_switch_req_st *pstReq,
                                          dm_in const char *pcMode, dm_in const char *pcBotUidOpt)
{
  char acPrimary[BF_CLUSTER_DEV_ID_CAP];
  bf_mcp_dev_fwd_ctx_st *pstF = NULL;

  if (DM_TRUE != bf_svc_sync_rpc_resolve_primary(acPrimary, sizeof(acPrimary)))
  {
    return DM_FALSE;
  }
  pstF = (bf_mcp_dev_fwd_ctx_st *)dm_calloc_tag(1u, sizeof(*pstF), BF_MEM_TAG_HTTP);
  if (NULL == pstF)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return DM_TRUE;
  }
  pstF->u64ConnID = pstCtx->u64ConnID;
  pstF->i64BotID = pstReq->i64BotID;
  pstF->u32LinkID = BF_RPC_BOT_EXEC_DEVICE_SWITCH;
  bf_str_copy(pstF->acRpcIDRaw, sizeof(pstF->acRpcIDRaw), pstCtx->acRpcIDRaw);
  bf_str_copy(pstF->acTargetDev, sizeof(pstF->acTargetDev), pstReq->acTargetDeviceID);
  bf_str_copy(pstF->acMode, sizeof(pstF->acMode), pcMode);
  pstF->bHasExpected = pstReq->bHasExpectedBindEpoch;
  pstF->i64Expected = pstReq->i64ExpectedBindEpoch;
  bf_mcp__start_dev_fwd(pstF, pcBotUidOpt);
  return DM_TRUE;
}

bool_t bf_mcp__try_fwd_set_managed_devices(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                           dm_in int64 i64BotID,
                                           dm_in const bf_bot_managed_item_st *pastItems,
                                           dm_in uint32 u32Count, dm_in const char *pcBotUidOpt)
{
  char acPrimary[BF_CLUSTER_DEV_ID_CAP];
  bf_mcp_dev_fwd_ctx_st *pstF = NULL;

  if (DM_TRUE != bf_svc_sync_rpc_resolve_primary(acPrimary, sizeof(acPrimary)))
  {
    return DM_FALSE;
  }
  pstF = (bf_mcp_dev_fwd_ctx_st *)dm_calloc_tag(1u, sizeof(*pstF), BF_MEM_TAG_HTTP);
  if (NULL == pstF)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return DM_TRUE;
  }
  pstF->u64ConnID = pstCtx->u64ConnID;
  pstF->i64BotID = i64BotID;
  pstF->u32LinkID = BF_RPC_BOT_MANAGED_DEVICES_SET;
  bf_str_copy(pstF->acRpcIDRaw, sizeof(pstF->acRpcIDRaw), pstCtx->acRpcIDRaw);
  if ((u32Count > 0u) && (NULL != pastItems))
  {
    uint32 u32N = (u32Count <= 32u) ? u32Count : 32u;
    memcpy(pstF->astItems, pastItems, u32N * sizeof(pastItems[0]));
    pstF->u32ItemCount = u32N;
  }
  bf_mcp__start_dev_fwd(pstF, pcBotUidOpt);
  return DM_TRUE;
}

void bf_mcp__append_vendor_cooldowns_json(dm_io char **ppcBuf, dm_io size_t *puLen,
                                          dm_io size_t *puCap)
{
  bf_cluster_cooldown_info_st astCds[64];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  char acNum[160];

  if ((NULL == ppcBuf) || (NULL == puLen) || (NULL == puCap))
  {
    return;
  }
  u32Cnt = bf_cluster_cooldown_list(astCds, 64u);
  (void)bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"vendor_cooldowns\":[");
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (u32I > 0u)
      (void)bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
    (void)bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, "{\"device_id\":");
    (void)bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, astCds[u32I].acDeviceID);
    (void)bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"vendor\":");
    (void)bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, astCds[u32I].acVendor);
    (void)bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"error_code\":");
    (void)bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, astCds[u32I].acErrCode);
    (void)snprintf(acNum, sizeof(acNum),
                   ",\"remaining_sec\":%u,\"reset_at_ms\":%lld,\"ttl_source\":",
                   (unsigned)astCds[u32I].u32RemainingSec, (long long)astCds[u32I].i64ResetAtUtcMs);
    (void)bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, acNum);
    (void)bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, astCds[u32I].acTtlSource);
    (void)bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"detail\":");
    (void)bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, astCds[u32I].acDetail);
    (void)bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, "}");
  }
  (void)bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, "]");
}
