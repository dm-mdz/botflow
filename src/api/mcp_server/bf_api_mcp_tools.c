/**
 ******************************************************************************
 * @file    bf_api_mcp_tools.c
 * @brief   L4 MCP 内置工具路由与业务层（B1~B5 / M4）适配实现：
 *          - 严格执行 manager_only（-204003）与参数校验（-204002）；
 *          - 核心支持 botflow_bot_switch_exec_device（仅管理 Bot -> B5 6427 + B2 续跑）、
 *            botflow_bot_set_managed_devices（仅管理 Bot -> B5 6429）、
 *            botflow_bot_list_devices / botflow_cluster_nodes（B5 6428/6401）、
 *            botflow_tool_exec（B5 6417 4 道安全关）、
 *            botflow_chat_send（trigger_wake:false & -207013 防乒乓）、
 *            botflow_chat_mem_set（普通 Bot 写 global 拒返 -204003）、
 *            botflow_task_create/submit/accept/reject/decision_create 与 B1/B4/M4 工具。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.mcp.tools"

#include "bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"

#include <stdio.h>
#include <string.h>

static bf_dfx_rl_bucket_st g_stTaskCreateUnknownRl;

typedef struct bf_mcp_async_ctx
{
  dm_conn_id_t u64ConnID;
  int64 i64ConvID;
  int64 i64BotID;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  char acIgnoredFields[256];
  bf_bot_exec_switch_resp_st stSwitchResp;
} bf_mcp_async_ctx_st;

static bf_mcp_async_ctx_st *bf_mcp__async_new(dm_in const bf_mcp_call_ctx_st *pstCtx)
{
  bf_mcp_async_ctx_st *pstA =
      (bf_mcp_async_ctx_st *)dm_calloc_tag(1u, sizeof(*pstA), BF_MEM_TAG_HTTP);
  if (NULL != pstA)
  {
    pstA->u64ConnID = pstCtx->u64ConnID;
    bf_str_copy(pstA->acRpcIDRaw, sizeof(pstA->acRpcIDRaw), pstCtx->acRpcIDRaw);
  }
  return pstA;
}

static const char *bf_mcp__bot_cap_str(dm_in bf_bot_dev_cap_et eCap)
{
  switch (eCap)
  {
  case BF_BOT_DEV_HARNESS_READY:
    return "harness_ready";
  case BF_BOT_DEV_MANAGED_ONLY:
    return "managed_only";
  default:
    return "control_only";
  }
}

/* ========================================================================== */
/* B5 集群与按 Bot 切换运行电脑 / 纳管工具                                     */
/* ========================================================================== */

void bf_mcp__reply_switch_resp(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcRpcIDRaw,
                               dm_in const bf_bot_exec_switch_resp_st *pstResp)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acPart1[160];
  char acPart2[160];
  int iRc = DM_OK;

  (void)snprintf(acPart1, sizeof(acPart1),
                 "{\"ok\":true,\"bot_id\":%lld,\"exec_device_id\":", (long long)pstResp->i64BotID);
  (void)snprintf(acPart2, sizeof(acPart2),
                 ",\"bind_epoch\":%lld,\"dispatched_queued\":%u,\"state\":",
                 (long long)pstResp->i64BindEpoch, pstResp->u32DispatchedQueued);
  iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acPart1);
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstResp->acExecDeviceID);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acPart2);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstResp->acState);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
  }
  if ((DM_OK == iRc) && (NULL != pcBuf))
  {
    bf_mcp__reply_tool_ok(u64ConnID, pcRpcIDRaw, pcBuf);
  }
  else
  {
    bf_mcp__reply_rpc_err(u64ConnID, 500, pcRpcIDRaw, DM_ALLOC, "out of memory");
  }
  dm_free_tag(pcBuf);
  return;
}

static void bf_mcp__on_switch_wake_done(dm_in int iRc, dm_in const bf_chat_dispatch_out_st *pstOut,
                                        dm_io void *pvUser)
{
  bf_mcp_async_ctx_st *pstA = (bf_mcp_async_ctx_st *)pvUser;
  if (NULL == pstA)
  {
    return;
  }
  if ((DM_OK == iRc) && (NULL != pstOut))
  {
    pstA->stSwitchResp.u32DispatchedQueued = pstOut->u32FedCount;
  }
  bf_mcp__reply_switch_resp(pstA->u64ConnID, pstA->acRpcIDRaw, &pstA->stSwitchResp);
  dm_free_tag(pstA);
  return;
}

static void bf_mcp__on_exec_switch_async_done(dm_in int iRc,
                                              dm_in const bf_bot_exec_switch_resp_st *pstResp,
                                              dm_io void *pvUser)
{
  bf_mcp_async_ctx_st *pstA = (bf_mcp_async_ctx_st *)pvUser;
  bf_push_presence_st stPres;

  if (NULL == pstA)
    return;
  if ((DM_OK != iRc) || (NULL == pstResp))
  {
    int iErr = (DM_OK != iRc) ? iRc : DM_FAILD;
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iErr), pstA->acRpcIDRaw,
                          iErr, bf_errno_name(iErr));
    dm_free_tag(pstA);
    return;
  }
  pstA->stSwitchResp = *pstResp;
  if (NULL != g_stMcpSrv.stOpt.pfOnExecSwitched)
  {
    (void)g_stMcpSrv.stOpt.pfOnExecSwitched(pstResp->i64BotID, pstResp->acExecDeviceID,
                                            pstResp->i64BindEpoch, pstResp->u32DispatchedQueued,
                                            g_stMcpSrv.stOpt.pvUser);
  }
  memset(&stPres, 0, sizeof(stPres));
  if ((pstA->i64ConvID > 0) && (0u == pstResp->u32DispatchedQueued) &&
      (0 == strcmp(pstResp->acState, "committed")) &&
      !((DM_OK == push_presence_get(pstA->i64BotID, &stPres)) &&
        (BF_BOT_ST_ERROR == stPres.eState)))
  {
    if (DM_OK == bf_chat_wake_dispatch_queued(pstA->i64ConvID, pstA->i64BotID,
                                              bf_mcp__on_switch_wake_done, pstA))
    {
      return;
    }
  }
  bf_mcp__reply_switch_resp(pstA->u64ConnID, pstA->acRpcIDRaw, &pstA->stSwitchResp);
  dm_free_tag(pstA);
}

static void bf_mcp__tool_switch_exec_device(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                            dm_in const dm_json_val_t *pstRoot)
{
  bf_bot_exec_switch_req_st stReq;
  bf_mcp_async_ctx_st *pstA = NULL;
  const char *pcTarget = NULL;
  const char *pcMode = NULL;
  int64 i64BotID = 0;
  int64 i64Expected = -1;
  int64 i64ConvID = 0;
  int iRc = DM_OK;

  /* 铁律：仅一级项目管理（Director）允许调用 botflow_bot_switch_exec_device，非一级返 -204003 */
  if (DM_TRUE != bf_mcp_tier_at_least(pstCtx, BF_MCP_TIER_DIRECTOR))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "botflow_bot_switch_exec_device requires director bot");
    return;
  }

  i64BotID = dm_json_int(pstRoot, "/params/arguments/bot_id", 0);
  pcTarget = dm_json_str(pstRoot, "/params/arguments/target_device_id", NULL);
  pcMode = dm_json_str(pstRoot, "/params/arguments/mode", "reject");
  i64Expected = dm_json_int(pstRoot, "/params/arguments/expected_bind_epoch", -1);
  i64ConvID = dm_json_int(pstRoot, "/params/arguments/conv_id", 0);

  if ((i64BotID <= 0) || (NULL == pcTarget) || ('\0' == pcTarget[0]))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing bot_id or target_device_id");
    return;
  }

  memset(&stReq, 0, sizeof(stReq));
  stReq.i64BotID = i64BotID;
  bf_str_copy(stReq.acTargetDeviceID, sizeof(stReq.acTargetDeviceID), pcTarget);
  if (i64Expected >= 0)
  {
    stReq.bHasExpectedBindEpoch = DM_TRUE;
    stReq.i64ExpectedBindEpoch = i64Expected;
  }
  if (0 == strcmp(pcMode, "reject"))
  {
    stReq.eMode = BF_SWITCH_MODE_REJECT;
  }
  else if (0 == strcmp(pcMode, "wait_idle"))
  {
    stReq.eMode = BF_SWITCH_MODE_WAIT_IDLE;
  }
  else if (0 == strcmp(pcMode, "stop_now"))
  {
    stReq.eMode = BF_SWITCH_MODE_STOP_NOW;
  }
  else
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "invalid mode (expected reject|wait_idle|stop_now)");
    return;
  }

  {
    const char *pcUidOpt = dm_json_str(pstRoot, "/params/arguments/bot_uid", NULL);
    if (DM_TRUE == bf_mcp__try_fwd_switch_exec_device(pstCtx, &stReq, pcMode, pcUidOpt))
    {
      return;
    }
  }

  pstA = bf_mcp__async_new(pstCtx);
  if (NULL == pstA)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstA->i64ConvID = i64ConvID;
  pstA->i64BotID = i64BotID;
  iRc = bf_cluster_bot_exec_device_switch_async(&stReq, bf_mcp__on_exec_switch_async_done, pstA);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstA);
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
  }
  return;
}

static void bf_mcp__tool_list_devices(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                      dm_in const dm_json_val_t *pstRoot,
                                      dm_in bool_t bDefaultToSelf)
{
  bf_bot_managed_dev_view_st astViews[BF_CLUSTER_NODE_MAX];
  char acExecDev[BF_CLUSTER_DEV_ID_CAP];
  uint32 u32Count = 0u;
  uint32 u32I = 0u;
  int64 i64BotID = dm_json_int(pstRoot, "/params/arguments/bot_id",
                               (DM_TRUE == bDefaultToSelf) ? pstCtx->i64BotID : 0);
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  int iRc = DM_OK;

  memset(astViews, 0, sizeof(astViews));
  acExecDev[0] = '\0';
  if (i64BotID > 0)
  {
    iRc = bf_cluster_bot_managed_devices_list(i64BotID, acExecDev, sizeof(acExecDev), astViews,
                                              (uint32)ARRAY_SIZE(astViews), &u32Count);
  }
  else
  {
    iRc = bf_cluster_node_list(0, astViews, (uint32)ARRAY_SIZE(astViews), &u32Count);
  }
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    return;
  }

  iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"exec_device_id\":");
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, acExecDev);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"nodes\":[");
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Count) && (u32I < (uint32)ARRAY_SIZE(astViews));
       u32I++)
  {
    const bf_bot_managed_dev_view_st *pstV = &astViews[u32I];
    char acNums[256];
    if (u32I > 0u)
    {
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"device_id\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstV->acDeviceID);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"name\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstV->acName);
    }
    if (DM_OK == iRc)
    {
      (void)snprintf(acNums, sizeof(acNums),
                     ",\"os\":\"%s\",\"role_tier\":%u,\"online\":%s,\"bot_cap\":\"%s\","
                     "\"is_exec_device\":%s,\"is_managed\":%s,\"scope_mask\":%u}",
                     pstV->acOs, pstV->u32RoleTier, (DM_TRUE == pstV->bOnline) ? "true" : "false",
                     bf_mcp__bot_cap_str(pstV->eBotCap),
                     (DM_TRUE == pstV->bIsExecDevice) ? "true" : "false",
                     (DM_TRUE == pstV->bManagedEnabled) ? "true" : "false", pstV->u32ScopeMask);
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acNums);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]");
  }
  if (DM_OK == iRc)
  {
    bf_mcp__append_vendor_cooldowns_json(&pcBuf, &uLen, &uCap);
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
  }
  if ((DM_OK == iRc) && (NULL != pcBuf))
  {
    bf_mcp__reply_tool_ok(pstCtx->u64ConnID, pstCtx->acRpcIDRaw, pcBuf);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
  }
  dm_free_tag(pcBuf);
  return;
}

static void bf_mcp__on_mem_done(dm_in int iRc, dm_in const bf_chat_mem_st *pstMem,
                                dm_io void *pvUser)
{
  bf_mcp_async_ctx_st *pstA = (bf_mcp_async_ctx_st *)pvUser;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[160];

  if (NULL == pstA)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iRc), pstA->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    dm_free_tag(pstA);
    return;
  }
  (void)snprintf(acHead, sizeof(acHead),
                 "{\"ok\":true,\"scope\":\"%s\",\"bot_id\":%lld,\"rune_count\":%u,\"content\":",
                 (NULL != pstMem) ? pstMem->acScope : "",
                 (NULL != pstMem) ? (long long)pstMem->i64BotID : 0LL,
                 (NULL != pstMem) ? pstMem->u32RuneCount : 0u);
  if ((DM_OK == bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead)) &&
      (DM_OK == bf_mcp__sb_append_json_str(
                    &pcBuf, &uLen, &uCap,
                    ((NULL != pstMem) && (NULL != pstMem->pcContent)) ? pstMem->pcContent : "")) &&
      (DM_OK == bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}")))
  {
    bf_mcp__reply_tool_ok(pstA->u64ConnID, pstA->acRpcIDRaw, pcBuf);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, 500, pstA->acRpcIDRaw, DM_ALLOC, "out of memory");
  }
  dm_free_tag(pcBuf);
  dm_free_tag(pstA);
  return;
}

static void bf_mcp__tool_chat_mem_set(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                      dm_in const dm_json_val_t *pstRoot)
{
  const char *pcScope = dm_json_str(pstRoot, "/params/arguments/scope", "bot");
  const char *pcContent = dm_json_str(pstRoot, "/params/arguments/content", NULL);
  int64 i64TargetBot = dm_json_int(pstRoot, "/params/arguments/bot_id", pstCtx->i64BotID);
  bf_mcp_async_ctx_st *pstA = NULL;
  int iRc = DM_OK;

  if ((NULL == pcContent) || ((0 != strcmp(pcScope, "global")) && (0 != strcmp(pcScope, "bot"))))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "invalid scope or missing content");
    return;
  }
  /* 铁律：非一级项目管理写 scope="global" 或越权写其他 Bot 私有记忆均精确返 -204003 */
  if ((0 == strcmp(pcScope, "global")) &&
      (DM_TRUE != bf_mcp_tier_at_least(pstCtx, BF_MCP_TIER_DIRECTOR)))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "global memory write requires director bot");
    return;
  }
  if ((0 == strcmp(pcScope, "bot")) && (i64TargetBot != pstCtx->i64BotID) &&
      (DM_TRUE != bf_mcp_tier_at_least(pstCtx, BF_MCP_TIER_DIRECTOR)))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "cannot overwrite another bot memory");
    return;
  }

  pstA = bf_mcp__async_new(pstCtx);
  if (NULL == pstA)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  iRc = bf_chat_mem_set(pcScope, (0 == strcmp(pcScope, "global")) ? 0 : i64TargetBot, pcContent,
                        strlen(pcContent), DM_TRUE, pstCtx->i64ProjID, pstCtx->i64BotID,
                        bf_mcp__on_mem_done, pstA);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    dm_free_tag(pstA);
  }
  return;
}

typedef struct bf_mcp_mem_get_chk
{
  dm_conn_id_t u64ConnID;
  int64 i64CallerProjID;
  int64 i64TargetBotID;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
} bf_mcp_mem_get_chk_st;

static void bf_mcp__on_mem_get_target_bot(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot,
                                          dm_io void *pvUser)
{
  bf_mcp_mem_get_chk_st *pstC = (bf_mcp_mem_get_chk_st *)pvUser;
  bf_mcp_async_ctx_st *pstA = NULL;
  int iGetRc = DM_OK;

  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstBot))
  {
    int iCode = (DM_OK != iRc) ? iRc : DM_NOT_FOUND;
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iCode), pstC->acRpcIDRaw,
                          iCode, "target bot not found");
    dm_free_tag(pstC);
    return;
  }
  if (pstBot->i64ProjID != pstC->i64CallerProjID)
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, 403, pstC->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "cannot read bot memory across projects");
    dm_free_tag(pstC);
    return;
  }
  pstA = (bf_mcp_async_ctx_st *)dm_calloc_tag(1u, sizeof(*pstA), BF_MEM_TAG_HTTP);
  if (NULL == pstA)
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, 500, pstC->acRpcIDRaw, DM_ALLOC, "out of memory");
    dm_free_tag(pstC);
    return;
  }
  pstA->u64ConnID = pstC->u64ConnID;
  bf_str_copy(pstA->acRpcIDRaw, sizeof(pstA->acRpcIDRaw), pstC->acRpcIDRaw);
  iGetRc = bf_chat_mem_get("bot", pstC->i64TargetBotID, bf_mcp__on_mem_done, pstA);
  if (DM_OK != iGetRc)
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iGetRc), pstC->acRpcIDRaw,
                          iGetRc, bf_errno_name(iGetRc));
    dm_free_tag(pstA);
  }
  dm_free_tag(pstC);
}

static void bf_mcp__mem_get_foreman_check(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                          dm_in int64 i64TargetBot)
{
  bf_mcp_mem_get_chk_st *pstC =
      (bf_mcp_mem_get_chk_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_MEM_TAG_HTTP);
  int iRc = DM_OK;

  if (NULL == pstC)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstC->u64ConnID = pstCtx->u64ConnID;
  pstC->i64CallerProjID = pstCtx->i64ProjID;
  pstC->i64TargetBotID = i64TargetBot;
  bf_str_copy(pstC->acRpcIDRaw, sizeof(pstC->acRpcIDRaw), pstCtx->acRpcIDRaw);
  iRc = bf_chat_bot_get(i64TargetBot, bf_mcp__on_mem_get_target_bot, pstC);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    dm_free_tag(pstC);
  }
}

static void bf_mcp__tool_chat_mem_get(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                      dm_in const dm_json_val_t *pstRoot)
{
  const char *pcScope = dm_json_str(pstRoot, "/params/arguments/scope", "bot");
  int64 i64ReqBot = dm_json_int(pstRoot, "/params/arguments/bot_id", -1);
  int64 i64TargetBot = pstCtx->i64BotID;
  bf_mcp_tier_et eTier = bf_mcp_caller_tier(pstCtx);
  bf_mcp_async_ctx_st *pstA = NULL;
  int iRc = DM_OK;

  if ((0 != strcmp(pcScope, "global")) && (0 != strcmp(pcScope, "bot")))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "invalid scope");
    return;
  }
  if (0 == strcmp(pcScope, "bot"))
  {
    if (0 == i64ReqBot)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                            "invalid bot_id");
      return;
    }
    /* Worker 严禁偷看其他 Bot 私有记忆；Foreman 仅允许读取同项目 Bot 记忆 */
    if ((i64ReqBot > 0) && (i64ReqBot != pstCtx->i64BotID))
    {
      if (BF_MCP_TIER_WORKER == eTier)
      {
        bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                              "cannot read another bot private memory");
        return;
      }
      if (BF_MCP_TIER_FOREMAN == eTier)
      {
        bf_mcp__mem_get_foreman_check(pstCtx, i64ReqBot);
        return;
      }
    }
    i64TargetBot = (i64ReqBot > 0) ? i64ReqBot : pstCtx->i64BotID;
  }

  pstA = bf_mcp__async_new(pstCtx);
  if (NULL == pstA)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  iRc = bf_chat_mem_get(pcScope, (0 == strcmp(pcScope, "global")) ? 0 : i64TargetBot,
                        bf_mcp__on_mem_done, pstA);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    dm_free_tag(pstA);
  }
  return;
}

/* ========================================================================== */
/* B3 任务与决策工具（异步回调回包）                                           */
/* ========================================================================== */

static size_t bf_mcp__json_skip_ws(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos)
{
  while ((uPos < uLen) &&
         ((' ' == pcS[uPos]) || ('\t' == pcS[uPos]) || ('\r' == pcS[uPos]) || ('\n' == pcS[uPos])))
    uPos++;
  return uPos;
}

static size_t bf_mcp__json_skip_str(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos)
{
  if ((uPos >= uLen) || ('"' != pcS[uPos]))
    return uPos;
  uPos++;
  while (uPos < uLen)
  {
    if ('\\' == pcS[uPos])
      uPos += (uPos + 1u < uLen) ? 2u : 1u;
    else if ('"' == pcS[uPos])
      return uPos + 1u;
    else
      uPos++;
  }
  return uLen;
}

static size_t bf_mcp__json_skip_val(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos)
{
  uint32 u32Depth = 0u;
  uPos = bf_mcp__json_skip_ws(pcS, uLen, uPos);
  if (uPos >= uLen)
    return uLen;
  if ('"' == pcS[uPos])
    return bf_mcp__json_skip_str(pcS, uLen, uPos);
  if (('{' != pcS[uPos]) && ('[' != pcS[uPos]))
  {
    while ((uPos < uLen) && (',' != pcS[uPos]) && ('}' != pcS[uPos]) && (']' != pcS[uPos]) &&
           (' ' != pcS[uPos]) && ('\t' != pcS[uPos]) && ('\r' != pcS[uPos]) && ('\n' != pcS[uPos]))
      uPos++;
    return uPos;
  }
  while (uPos < uLen)
  {
    if ('"' == pcS[uPos])
    {
      uPos = bf_mcp__json_skip_str(pcS, uLen, uPos);
      continue;
    }
    if (('{' == pcS[uPos]) || ('[' == pcS[uPos]))
      u32Depth++;
    else if (('}' == pcS[uPos]) || (']' == pcS[uPos]))
    {
      if (u32Depth > 0u)
        u32Depth--;
      if (0u == u32Depth)
        return uPos + 1u;
    }
    uPos++;
  }
  return uLen;
}

static bool_t bf_mcp__json_find_obj_key(dm_in const char *pcS, dm_in size_t uLen,
                                        dm_in size_t uObjStart, dm_in const char *pcWantKey,
                                        dm_out size_t *puValStart)
{
  size_t uPos = bf_mcp__json_skip_ws(pcS, uLen, uObjStart);
  size_t uWantLen = strlen(pcWantKey);

  if ((uPos >= uLen) || ('{' != pcS[uPos]))
    return DM_FALSE;
  uPos = bf_mcp__json_skip_ws(pcS, uLen, uPos + 1u);
  while ((uPos < uLen) && ('}' != pcS[uPos]))
  {
    size_t uKeyS = 0u;
    size_t uKeyE = 0u;
    if ('"' != pcS[uPos])
      return DM_FALSE;
    uKeyS = uPos + 1u;
    uPos = bf_mcp__json_skip_str(pcS, uLen, uPos);
    uKeyE = (uPos > uKeyS) ? (uPos - 1u) : uKeyS;
    uPos = bf_mcp__json_skip_ws(pcS, uLen, uPos);
    if ((uPos >= uLen) || (':' != pcS[uPos]))
      return DM_FALSE;
    uPos = bf_mcp__json_skip_ws(pcS, uLen, uPos + 1u);
    if (((uKeyE - uKeyS) == uWantLen) && (0 == memcmp(pcS + uKeyS, pcWantKey, uWantLen)))
    {
      *puValStart = uPos;
      return DM_TRUE;
    }
    uPos = bf_mcp__json_skip_ws(pcS, uLen, bf_mcp__json_skip_val(pcS, uLen, uPos));
    if ((uPos < uLen) && (',' == pcS[uPos]))
      uPos = bf_mcp__json_skip_ws(pcS, uLen, uPos + 1u);
  }
  return DM_FALSE;
}

bool_t bf_mcp__args_key_val_char(dm_in const bf_mcp_call_ctx_st *pstCtx, dm_in const char *pcKey,
                                 dm_out char *pcFirstCharOut)
{
  size_t uParamsPos = 0u;
  size_t uArgsPos = 0u;
  size_t uValPos = 0u;

  if ((NULL == pstCtx) || (NULL == pcKey) || ('\0' == pcKey[0]) || (NULL == pstCtx->pcRawBody) ||
      (0u == pstCtx->uRawBodyLen))
  {
    return DM_FALSE;
  }
  if ((DM_TRUE != bf_mcp__json_find_obj_key(pstCtx->pcRawBody, pstCtx->uRawBodyLen, 0u, "params",
                                            &uParamsPos)) ||
      (DM_TRUE != bf_mcp__json_find_obj_key(pstCtx->pcRawBody, pstCtx->uRawBodyLen, uParamsPos,
                                            "arguments", &uArgsPos)) ||
      (DM_TRUE != bf_mcp__json_find_obj_key(pstCtx->pcRawBody, pstCtx->uRawBodyLen, uArgsPos, pcKey,
                                            &uValPos)))
  {
    return DM_FALSE;
  }
  uValPos = bf_mcp__json_skip_ws(pstCtx->pcRawBody, pstCtx->uRawBodyLen, uValPos);
  if (uValPos >= pstCtx->uRawBodyLen)
  {
    return DM_FALSE;
  }
  if (NULL != pcFirstCharOut)
  {
    *pcFirstCharOut = pstCtx->pcRawBody[uValPos];
  }
  return DM_TRUE;
}

static bool_t bf_mcp__task_create_known_arg(dm_in const char *pcKey, dm_in size_t uKeyLen)
{
  static const char *const apcKnown[] = {
      "title",           "description",     "desc",     "accept_criteria", "assignee_bot_id",
      "upstream_id",     "batch_id",        "stage",    "stage_name",      "parent_task_id",
      "parent_task_uid", "verbatim_intent", "ref_files"};
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(apcKnown); u32I++)
  {
    if ((strlen(apcKnown[u32I]) == uKeyLen) && (0 == memcmp(apcKnown[u32I], pcKey, uKeyLen)))
      return DM_TRUE;
  }
  return DM_FALSE;
}

static int bf_mcp__dup_arg_subjson(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcKey,
                                   dm_in size_t uMaxBytes, dm_in dm_json_type_et eExpect,
                                   dm_out char **ppcOut)
{
  const dm_json_val_t *pstP = dm_json_obj_get(pstRoot, "params");
  const dm_json_val_t *pstA = (NULL != pstP) ? dm_json_obj_get(pstP, "arguments") : NULL;
  const dm_json_val_t *pstV = (NULL != pstA) ? dm_json_obj_get(pstA, pcKey) : NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstCp = NULL;
  char *pcRaw = NULL;
  size_t uLen = 0u;
  *ppcOut = NULL;
  if (NULL == pstV)
    return DM_OK;
  if (dm_json_val_type(pstV) != eExpect)
    return DM_INVALID;
  pstDoc = dm_json_mut_new(DM_FALSE);
  pstCp = (NULL != pstDoc) ? dm_json_mut_copy(pstDoc, pstV) : NULL;
  if (NULL != pstCp)
  {
    dm_json_mut_set_root(pstDoc, pstCp);
    pcRaw = dm_json_write(pstDoc, &uLen);
  }
  if (NULL != pstDoc)
    dm_json_mut_free(pstDoc);
  if (NULL == pcRaw)
    return DM_ALLOC;
  if (uLen > uMaxBytes)
  {
    dm_json_free(pcRaw);
    return DM_RANGE;
  }
  *ppcOut = pcRaw;
  return DM_OK;
}

static void bf_mcp__collect_unknown_args(dm_in const char *pcRawBody, dm_in size_t uRawLen,
                                         dm_out char *pcOut, dm_in size_t uOutCap)
{
  size_t uParamsPos = 0u;
  size_t uArgsPos = 0u;
  size_t uPos = 0u;
  size_t uOutLen = 0u;
  uint32 u32Cnt = 0u;

  if ((NULL == pcOut) || (0u == uOutCap))
    return;
  pcOut[0] = '\0';
  if ((NULL == pcRawBody) || (0u == uRawLen))
    return;
  if ((DM_TRUE != bf_mcp__json_find_obj_key(pcRawBody, uRawLen, 0u, "params", &uParamsPos)) ||
      (DM_TRUE !=
       bf_mcp__json_find_obj_key(pcRawBody, uRawLen, uParamsPos, "arguments", &uArgsPos)))
    return;
  uPos = bf_mcp__json_skip_ws(pcRawBody, uRawLen, uArgsPos);
  if ((uPos >= uRawLen) || ('{' != pcRawBody[uPos]))
    return;
  uPos = bf_mcp__json_skip_ws(pcRawBody, uRawLen, uPos + 1u);
  while ((uPos < uRawLen) && ('}' != pcRawBody[uPos]) && (u32Cnt < 8u))
  {
    size_t uKeyS = 0u;
    size_t uKeyE = 0u;
    size_t uKeyLen = 0u;
    if ('"' != pcRawBody[uPos])
      break;
    uKeyS = uPos + 1u;
    uPos = bf_mcp__json_skip_str(pcRawBody, uRawLen, uPos);
    uKeyE = (uPos > uKeyS) ? (uPos - 1u) : uKeyS;
    uKeyLen = uKeyE - uKeyS;
    if ((uKeyLen > 0u) && (DM_FALSE == bf_mcp__task_create_known_arg(pcRawBody + uKeyS, uKeyLen)))
    {
      size_t uNeed = ((u32Cnt > 0u) ? 1u : 0u) + uKeyLen + 2u;
      if ((uOutLen + uNeed) < uOutCap)
      {
        if (u32Cnt > 0u)
          pcOut[uOutLen++] = ',';
        pcOut[uOutLen++] = '"';
        memcpy(pcOut + uOutLen, pcRawBody + uKeyS, uKeyLen);
        uOutLen += uKeyLen;
        pcOut[uOutLen++] = '"';
        pcOut[uOutLen] = '\0';
        u32Cnt++;
      }
    }
    uPos = bf_mcp__json_skip_ws(pcRawBody, uRawLen, uPos);
    if ((uPos >= uRawLen) || (':' != pcRawBody[uPos]))
      break;
    uPos = bf_mcp__json_skip_ws(pcRawBody, uRawLen,
                                bf_mcp__json_skip_val(pcRawBody, uRawLen, uPos + 1u));
    if ((uPos < uRawLen) && (',' == pcRawBody[uPos]))
      uPos = bf_mcp__json_skip_ws(pcRawBody, uRawLen, uPos + 1u);
  }
}

static void bf_mcp__on_task_create_done(dm_in int iRc, dm_in const bf_task_create_res_st *pstRes,
                                        dm_io void *pvUser)
{
  bf_mcp_async_ctx_st *pstA = (bf_mcp_async_ctx_st *)pvUser;
  char acResp[768];

  if (NULL == pstA)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iRc), pstA->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
  }
  else if (NULL != pstRes)
  {
    if ('\0' != pstA->acIgnoredFields[0])
    {
      (void)snprintf(acResp, sizeof(acResp),
                     "{\"ok\":true,\"id\":%lld,\"task_uid\":\"%s\",\"status\":\"%s\","
                     "\"ignored_fields\":[%s],"
                     "\"warning\":\"unknown arguments ignored; check botflow_task_create schema\"}",
                     (long long)pstRes->i64ID, pstRes->acTaskUID, pstRes->acStatus,
                     pstA->acIgnoredFields);
    }
    else
    {
      (void)snprintf(acResp, sizeof(acResp),
                     "{\"ok\":true,\"id\":%lld,\"task_uid\":\"%s\",\"status\":\"%s\"}",
                     (long long)pstRes->i64ID, pstRes->acTaskUID, pstRes->acStatus);
    }
    bf_mcp__reply_tool_ok(pstA->u64ConnID, pstA->acRpcIDRaw, acResp);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, 500, pstA->acRpcIDRaw, DM_FAILD, "empty result");
  }
  dm_free_tag(pstA);
  return;
}

static void bf_mcp__on_decision_create_done(dm_in int iRc,
                                            dm_in const bf_task_decision_create_res_st *pstRes,
                                            dm_io void *pvUser)
{
  bf_mcp_async_ctx_st *pstA = (bf_mcp_async_ctx_st *)pvUser;
  char acResp[256];

  if (NULL == pstA)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iRc), pstA->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
  }
  else if (NULL != pstRes)
  {
    (void)snprintf(acResp, sizeof(acResp),
                   "{\"ok\":true,\"id\":%lld,\"decision_uid\":\"%s\",\"todo_id\":\"%s\"}",
                   (long long)pstRes->i64ID, pstRes->acDecisionUID, pstRes->acM4TodoID);
    bf_mcp__reply_tool_ok(pstA->u64ConnID, pstA->acRpcIDRaw, acResp);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, 500, pstA->acRpcIDRaw, DM_FAILD, "empty result");
  }
  dm_free_tag(pstA);
  return;
}

static void bf_mcp__sb_append_opt_raw(dm_io int *piRc, dm_io char **ppcBuf, dm_io size_t *puLen,
                                      dm_io size_t *puCap, dm_in const char *pcPrefix,
                                      dm_in const char *pcRaw)
{
  if ((DM_OK == *piRc) && (NULL != pcRaw))
  {
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, pcPrefix);
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, pcRaw);
  }
}

static void bf_mcp__on_task_list_done(dm_in int iRc, dm_in const bf_task_list_res_st *pstRes,
                                      dm_io void *pvUser)
{
  bf_mcp_async_ctx_st *pstA = (bf_mcp_async_ctx_st *)pvUser;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint32 u32I = 0u;

  if (NULL == pstA)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iRc), pstA->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    dm_free_tag(pstA);
    return;
  }
  iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"tasks\":[");
  for (u32I = 0u; (DM_OK == iRc) && (NULL != pstRes) && (u32I < pstRes->u32Count); u32I++)
  {
    char acPart[128];
    if (u32I > 0u)
    {
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    }
    if (DM_OK == iRc)
    {
      (void)snprintf(acPart, sizeof(acPart),
                     "{\"id\":%lld,\"task_uid\":", (long long)pstRes->pstItems[u32I].i64ID);
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acPart);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstRes->pstItems[u32I].acTaskUID);
    }
    if (DM_OK == iRc)
    {
      (void)snprintf(acPart, sizeof(acPart),
                     ",\"status\":\"%s\",\"title\":", pstRes->pstItems[u32I].acStatus);
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acPart);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstRes->pstItems[u32I].acTitle);
    }
    if ((DM_OK == iRc) && (pstRes->pstItems[u32I].i64ParentTaskID > 0))
    {
      (void)snprintf(acPart, sizeof(acPart), ",\"parent_task_id\":%lld",
                     (long long)pstRes->pstItems[u32I].i64ParentTaskID);
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acPart);
    }
    if ((DM_OK == iRc) && (NULL != pstRes->pstItems[u32I].pcVerbatimIntent) &&
        ('\0' != pstRes->pstItems[u32I].pcVerbatimIntent[0]))
    {
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"verbatim_intent\":");
      if (DM_OK == iRc)
        iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap,
                                         pstRes->pstItems[u32I].pcVerbatimIntent);
    }
    bf_mcp__sb_append_opt_raw(&iRc, &pcBuf, &uLen, &uCap,
                              ",\"ref_files\":", pstRes->pstItems[u32I].pcRefFilesJson);
    bf_mcp__sb_append_opt_raw(&iRc, &pcBuf, &uLen, &uCap,
                              ",\"raw_metrics\":", pstRes->pstItems[u32I].pcRawMetricsJson);
    bf_mcp__sb_append_opt_raw(&iRc, &pcBuf, &uLen, &uCap,
                              ",\"blindspots\":", pstRes->pstItems[u32I].pcBlindspotsJson);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
  }
  if (DM_OK == iRc)
  {
    char acTail[160];
    uint32 u32Tot = (NULL != pstRes) ? pstRes->u32TotalCount : 0u;
    uint32 u32Lim = ((NULL != pstRes) && (pstRes->u32Limit > 0u)) ? pstRes->u32Limit : 30u;
    uint32 u32Off = (NULL != pstRes) ? pstRes->u32Offset : 0u;
    bool_t bMore = (NULL != pstRes) ? pstRes->bHasMore : DM_FALSE;
    (void)snprintf(acTail, sizeof(acTail),
                   "],\"total_count\":%u,\"limit\":%u,\"offset\":%u,\"has_more\":%s}",
                   (unsigned)u32Tot, (unsigned)u32Lim, (unsigned)u32Off,
                   (DM_TRUE == bMore) ? "true" : "false");
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acTail);
  }
  if ((DM_OK == iRc) && (NULL != pcBuf))
  {
    bf_mcp__reply_tool_ok(pstA->u64ConnID, pstA->acRpcIDRaw, pcBuf);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, 500, pstA->acRpcIDRaw, DM_ALLOC, "out of memory");
  }
  dm_free_tag(pcBuf);
  dm_free_tag(pstA);
  return;
}

static void bf_mcp__on_proj_get_done(dm_in int iRc, dm_in const bf_proj_st *pstProj,
                                     dm_io void *pvUser)
{
  bf_mcp_async_ctx_st *pstA = (bf_mcp_async_ctx_st *)pvUser;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[160];

  if (NULL == pstA)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iRc), pstA->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    dm_free_tag(pstA);
    return;
  }
  (void)snprintf(acHead, sizeof(acHead), "{\"ok\":true,\"proj_id\":%lld,\"stages\":",
                 (NULL != pstProj) ? (long long)pstProj->i64ID : 0LL);
  if ((DM_OK == bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead)) &&
      (DM_OK == bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap,
                                       ((NULL != pstProj) && ('\0' != pstProj->acStagesJson[0]))
                                           ? pstProj->acStagesJson
                                           : "[]")) &&
      (DM_OK == bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}")))
  {
    bf_mcp__reply_tool_ok(pstA->u64ConnID, pstA->acRpcIDRaw, pcBuf);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, 500, pstA->acRpcIDRaw, DM_ALLOC, "out of memory");
  }
  dm_free_tag(pcBuf);
  dm_free_tag(pstA);
  return;
}

static void bf_mcp__proj_update_reply_err(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcRpcID,
                                          dm_in int iRc)
{
  bool_t bBad =
      ((DM_INVALID == iRc) || (DM_OVERFLOW == iRc) || (DM_RANGE == iRc) || (DM_JSON_SYNTAX == iRc));
  bf_mcp__reply_rpc_err(u64ConnID, bBad ? 400 : bf_mcp__http_status_for_err(iRc), pcRpcID,
                        bBad ? BF_MCP_E_BAD_REQ : iRc, bf_errno_name(iRc));
}

static void bf_mcp__on_proj_update_done(dm_in int iRc, dm_in const bf_proj_st *pstP,
                                        dm_io void *pvUser)
{
  bf_mcp_async_ctx_st *pstA = (bf_mcp_async_ctx_st *)pvUser;
  char *pcB = NULL, acH[96], acT[96];
  size_t uL = 0u, uC = 0u;
  if (!pstA)
    return;
  if ((DM_OK != iRc) || !pstP)
    bf_mcp__proj_update_reply_err(pstA->u64ConnID, pstA->acRpcIDRaw,
                                  (DM_OK != iRc) ? iRc : DM_FAILD);
  else
  {
    const char *apcK[4] = {",\"proj_uid\":", ",\"name\":", ",\"description\":", ",\"stage\":"};
    const char *apcV[4] = {pstP->acProjUID, pstP->acName, pstP->acDesc, pstP->acStage};
    const char *pcSJ = pstP->acStagesJson[0] ? pstP->acStagesJson : "[]";
    uint32 uI = 0u;
    (void)snprintf(acH, sizeof(acH), "{\"ok\":true,\"proj_id\":%lld", (long long)pstP->i64ID);
    (void)snprintf(acT, sizeof(acT), ",\"sort_order\":%d,\"ext_director\":%s}",
                   (int)pstP->i32SortOrder, pstP->bExtDirector ? "true" : "false");
    iRc = bf_mcp__sb_append_cstr(&pcB, &uL, &uC, acH);
    for (uI = 0u; (DM_OK == iRc) && (uI < 4u); uI++)
      if (DM_OK == (iRc = bf_mcp__sb_append_cstr(&pcB, &uL, &uC, apcK[uI])))
        iRc = bf_mcp__sb_append_json_str(&pcB, &uL, &uC, apcV[uI]);
    if ((DM_OK == iRc) && (DM_OK == bf_mcp__sb_append_cstr(&pcB, &uL, &uC, ",\"stages\":")) &&
        (DM_OK == bf_mcp__sb_append_cstr(&pcB, &uL, &uC, pcSJ)) &&
        (DM_OK == bf_mcp__sb_append_cstr(&pcB, &uL, &uC, acT)) && pcB)
      bf_mcp__reply_tool_ok(pstA->u64ConnID, pstA->acRpcIDRaw, pcB);
    else
      bf_mcp__reply_rpc_err(pstA->u64ConnID, 500, pstA->acRpcIDRaw, DM_ALLOC, "out of memory");
    dm_free_tag(pcB);
  }
  dm_free_tag(pstA);
}

static void bf_mcp__call_proj_update(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                     dm_in const dm_json_val_t *pstRoot)
{
  static const char acForb[] =
      "work_dir\0local_work_dir\0home_modules\0home_modules_json\0manager_bot_id\0"
      "allowed_exec_devices\0allowed_exec_devices_json\0archived\0proj_uid\0";
  static const char acKeys[] =
      "proj_id\0id\0sort_order\0name\0stage\0desc\0description\0external_director\0ext_director\0";
  static const uint32 auB[4] = {BF_PROJ_PATCH_NAME, BF_PROJ_PATCH_STAGE, BF_PROJ_PATCH_DESC,
                                BF_PROJ_PATCH_DESC};
  const char *pcR = pstCtx->pcRawBody, *pcK = NULL;
  size_t uR = pstCtx->uRawBodyLen, uP = 0u, uA = 0u, uV = 0u, uS = 0u, uE = 0u;
  bf_ws_proj_update_req_st stReq = {0};
  const char **appcD[4] = {&stReq.pcName, &stReq.pcStage, &stReq.pcDesc, &stReq.pcDesc};
  char *pcStg = NULL, acPtr[48];
  bf_mcp_async_ctx_st *pstA = NULL;
  bool_t bSJ = DM_FALSE, bS = DM_FALSE;
  uint32 uI = 0u;
  int iRc = DM_OK;
  if (!bf_mcp__require_tier(pstCtx, BF_MCP_TIER_DIRECTOR, "botflow_proj_update requires director"))
    return;
  stReq.i64ID = pstCtx->i64ProjID;
  if (!pcR || !bf_mcp__json_find_obj_key(pcR, uR, 0u, "params", &uP) ||
      !bf_mcp__json_find_obj_key(pcR, uR, uP, "arguments", &uA) || (uA >= uR) || ('{' != pcR[uA]))
    iRc = DM_INVALID;
  for (pcK = acForb; (DM_OK == iRc) && *pcK; pcK += strlen(pcK) + 1u)
    if (bf_mcp__json_find_obj_key(pcR, uR, uA, pcK, &uV))
      iRc = BF_MCP_E_FORBIDDEN;
  for (pcK = acKeys; (DM_OK == iRc) && *pcK; pcK += strlen(pcK) + 1u, uI++)
    if (bf_mcp__json_find_obj_key(pcR, uR, uA, pcK, &uV))
    {
      (void)snprintf(acPtr, sizeof(acPtr), "/params/arguments/%s", pcK);
      if (uI < 3u)
      {
        int64 iA = dm_json_int(pstRoot, acPtr, 0);
        if ((iA != dm_json_int(pstRoot, acPtr, 1)) ||
            ((2u == uI) && ((iA < -2147483648LL) || (iA > 2147483647LL))))
          iRc = DM_INVALID;
        else if (2u == uI)
          stReq.i32SortOrder = (int32)iA, stReq.u32Mask |= BF_PROJ_PATCH_SORT_ORDER;
        else if ((iA <= 0) || (iA != pstCtx->i64ProjID))
          iRc = BF_MCP_E_FORBIDDEN;
      }
      else if (uI < 7u)
        stReq.u32Mask |= auB[uI - 3u],
            iRc = (*appcD[uI - 3u] = dm_json_str(pstRoot, acPtr, NULL)) ? DM_OK : DM_INVALID;
      else
        stReq.u32Mask |= BF_PROJ_PATCH_EXT_DIRECTOR,
            stReq.bExtDirector = dm_json_bool(pstRoot, acPtr, DM_FALSE),
            iRc =
                (stReq.bExtDirector != dm_json_bool(pstRoot, acPtr, DM_TRUE)) ? DM_INVALID : DM_OK;
    }
  bSJ = (DM_OK == iRc) && bf_mcp__json_find_obj_key(pcR, uR, uA, "stages_json", &uV);
  bS = (DM_OK == iRc) && bf_mcp__json_find_obj_key(pcR, uR, uA, "stages", &uS);
  if (bSJ && bS)
    iRc = DM_INVALID;
  else if (bS && (uS < uR) && ('[' == pcR[uS]))
  {
    size_t uSL = ((uE = bf_mcp__json_skip_val(pcR, uR, uS)) > uS) ? (uE - uS) : 0u;
    if ((uSL < 2u) || (']' != pcR[uE - 1u]) || (uSL >= BF_WS_STAGES_JSON_CAP))
      iRc = DM_OVERFLOW;
    else if (NULL != (pcStg = (char *)dm_malloc_tag(uSL + 1u, BF_MEM_TAG_HTTP)))
      memcpy(pcStg, pcR + uS, uSL), pcStg[uSL] = '\0', stReq.pcStagesJson = pcStg;
    else
      iRc = DM_ALLOC;
  }
  else if (bSJ || bS)
    iRc = (stReq.pcStagesJson = dm_json_str(
               pstRoot, bSJ ? "/params/arguments/stages_json" : "/params/arguments/stages", NULL))
              ? DM_OK
              : DM_INVALID;
  stReq.u32Mask |= (bSJ || bS) ? BF_PROJ_PATCH_STAGES_JSON : 0u;
  if (DM_OK == iRc)
    iRc = !stReq.u32Mask ? DM_INVALID
                         : ((pstA = bf_mcp__async_new(pstCtx))
                                ? bf_ws_proj_update(&stReq, bf_mcp__on_proj_update_done, pstA)
                                : DM_ALLOC);
  dm_free_tag(pcStg);
  if (DM_OK != iRc)
    bf_mcp__proj_update_reply_err(pstCtx->u64ConnID, pstCtx->acRpcIDRaw, iRc), dm_free_tag(pstA);
}

static int bf_mcp__call_task_list(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                  dm_in const dm_json_val_t *pstRoot,
                                  dm_out bf_mcp_async_ctx_st **ppstAOut)
{
  bf_task_list_opts_st stOpts;
  bf_mcp_async_ctx_st *pstA = bf_mcp__async_new(pstCtx);

  *ppstAOut = pstA;
  if (NULL == pstA)
  {
    return DM_ALLOC;
  }
  memset(&stOpts, 0, sizeof(stOpts));
  stOpts.i64ProjID = pstCtx->i64ProjID;
  stOpts.pcStatusOpt = dm_json_str(pstRoot, "/params/arguments/status", NULL);
  stOpts.i64AssigneeBotID = dm_json_int(pstRoot, "/params/arguments/assignee_bot_id", 0);
  stOpts.i64BatchID = dm_json_int(pstRoot, "/params/arguments/batch_id", 0);
  stOpts.bIncludeDone = dm_json_bool(pstRoot, "/params/arguments/include_done", DM_FALSE);
  stOpts.u32Limit = (uint32)dm_json_u64(pstRoot, "/params/arguments/limit", 30u);
  stOpts.u32Offset = (uint32)dm_json_u64(pstRoot, "/params/arguments/offset", 0u);
  return bf_task_list_ex(&stOpts, bf_mcp__on_task_list_done, pstA);
}

static int bf_mcp__call_task_create(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                    dm_in const dm_json_val_t *pstRoot,
                                    dm_out bf_mcp_async_ctx_st **ppstAOut,
                                    dm_out bool_t *pbRepliedOut)
{
  bf_task_create_req_st stReq;
  bf_mcp_async_ctx_st *pstA = NULL;
  const char *pcTitle = dm_json_str(pstRoot, "/params/arguments/title", NULL);
  const char *pcDesc = dm_json_str(pstRoot, "/params/arguments/description", NULL);
  const char *pcStage = dm_json_str(pstRoot, "/params/arguments/stage", NULL);
  const char *pcCriteria = dm_json_str(pstRoot, "/params/arguments/accept_criteria", "");
  const char *pcIntent = dm_json_str(pstRoot, "/params/arguments/verbatim_intent", NULL);
  const dm_json_val_t *pstP = dm_json_obj_get(pstRoot, "params");
  const dm_json_val_t *pstArgs = (NULL != pstP) ? dm_json_obj_get(pstP, "arguments") : NULL;
  const dm_json_val_t *pstIV =
      (NULL != pstArgs) ? dm_json_obj_get(pstArgs, "verbatim_intent") : NULL;
  char *pcRefJson = NULL;
  int iRc = DM_OK;

  *ppstAOut = NULL;
  *pbRepliedOut = DM_FALSE;
  if ((NULL == pcDesc) || ('\0' == pcDesc[0]))
    pcDesc = dm_json_str(pstRoot, "/params/arguments/desc", "");
  if ((NULL == pcStage) || ('\0' == pcStage[0]))
    pcStage = dm_json_str(pstRoot, "/params/arguments/stage_name", "");
  if (DM_TRUE != bf_mcp_tier_at_least(pstCtx, BF_MCP_TIER_FOREMAN))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "botflow_task_create requires foreman or director bot");
    *pbRepliedOut = DM_TRUE;
    return DM_OK;
  }
  if ((NULL == pcTitle) || ('\0' == pcTitle[0]))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing title");
    *pbRepliedOut = DM_TRUE;
    return DM_OK;
  }
  if ((NULL != pstIV) && (DM_JSON_STR != dm_json_val_type(pstIV)))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "verbatim_intent must be string");
    *pbRepliedOut = DM_TRUE;
    return DM_OK;
  }
  if ((NULL != pcIntent) && (strlen(pcIntent) > BF_TASK_VERBATIM_INTENT_MAX))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, DM_RANGE,
                          "verbatim_intent exceeds 8192 bytes");
    *pbRepliedOut = DM_TRUE;
    return DM_OK;
  }
  if ((DM_TRUE != bf_mcp__check_text_limit(pstCtx, "title", pcTitle, BF_TASK_TITLE_MAX)) ||
      (DM_TRUE != bf_mcp__check_text_limit(pstCtx, "desc", pcDesc, BF_TASK_DESC_MAX)) ||
      (DM_TRUE !=
       bf_mcp__check_text_limit(pstCtx, "accept_criteria", pcCriteria, BF_TASK_CRITERIA_MAX)))
  {
    *pbRepliedOut = DM_TRUE;
    return DM_OK;
  }
  iRc = bf_mcp__dup_arg_subjson(pstRoot, "ref_files", BF_TASK_REF_FILES_JSON_MAX, DM_JSON_ARR,
                                &pcRefJson);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(
        pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, (DM_RANGE == iRc) ? DM_RANGE : BF_MCP_E_BAD_REQ,
        (DM_RANGE == iRc) ? "ref_files exceeds 2048 bytes" : "ref_files must be string array");
    *pbRepliedOut = DM_TRUE;
    return DM_OK;
  }
  pstA = bf_mcp__async_new(pstCtx);
  *ppstAOut = pstA;
  if (NULL == pstA)
  {
    dm_json_free(pcRefJson);
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    *pbRepliedOut = DM_TRUE;
    return DM_ALLOC;
  }
  bf_mcp__collect_unknown_args(pstCtx->pcRawBody, pstCtx->uRawBodyLen, pstA->acIgnoredFields,
                               sizeof(pstA->acIgnoredFields));
  if ('\0' != pstA->acIgnoredFields[0])
  {
    bf_dfx_ctx_st stDfx;
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "TASK_CREATE_UNKNOWN_ARGS";
    stDfx.i64BotID = pstCtx->i64BotID;
    bf_dfx_log_emit_rl(DM_LOG_LEVEL_WARN, "MCP", __FILE__, __LINE__, &g_stTaskCreateUnknownRl,
                       BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx, "ignored=[%s]", pstA->acIgnoredFields);
  }
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64ProjID = pstCtx->i64ProjID;
  stReq.i64BatchID = dm_json_int(pstRoot, "/params/arguments/batch_id", 0);
  stReq.i64UpstreamID = dm_json_int(pstRoot, "/params/arguments/upstream_id", 0);
  stReq.i64ParentTaskID = dm_json_int(pstRoot, "/params/arguments/parent_task_id", 0);
  stReq.pcParentTaskUIDOpt = dm_json_str(pstRoot, "/params/arguments/parent_task_uid", NULL);
  stReq.i64AssigneeBotID =
      dm_json_int(pstRoot, "/params/arguments/assignee_bot_id", pstCtx->i64BotID);
  stReq.i64CreatorBotID = pstCtx->i64BotID;
  stReq.pcStage = pcStage;
  stReq.pcTitle = pcTitle;
  stReq.pcDesc = pcDesc;
  stReq.pcAcceptCriteria = pcCriteria;
  stReq.pcVerbatimIntent = pcIntent;
  stReq.pcRefFilesJson = pcRefJson;
  iRc = bf_task_create(&stReq, bf_mcp__on_task_create_done, pstA);
  dm_json_free(pcRefJson);
  return iRc;
}

static bool_t bf_mcp__dispatch_b1_b3(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                     dm_in const char *pcToolName,
                                     dm_in const dm_json_val_t *pstRoot)
{
  bf_mcp_async_ctx_st *pstA = NULL;
  int iRc = DM_OK;

  if (0 == strcmp(pcToolName, "botflow_proj_get_stages"))
  {
    pstA = bf_mcp__async_new(pstCtx);
    if (NULL == pstA)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
      return DM_TRUE;
    }
    iRc = bf_ws_proj_get(pstCtx->i64ProjID, NULL, NULL, bf_mcp__on_proj_get_done, pstA);
  }
  else if (0 == strcmp(pcToolName, "botflow_proj_set_stages"))
  {
    bf_ws_proj_update_req_st stReq;
    const char *pcStages = dm_json_str(pstRoot, "/params/arguments/stages_json", NULL);
    if (DM_TRUE != bf_mcp_tier_at_least(pstCtx, BF_MCP_TIER_DIRECTOR))
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                            "botflow_proj_set_stages requires director bot");
      return DM_TRUE;
    }
    if (NULL == pcStages)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                            "missing stages_json");
      return DM_TRUE;
    }
    pstA = bf_mcp__async_new(pstCtx);
    if (NULL == pstA)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
      return DM_TRUE;
    }
    memset(&stReq, 0, sizeof(stReq));
    stReq.u32Mask = BF_PROJ_PATCH_STAGES_JSON;
    stReq.i64ID = pstCtx->i64ProjID;
    stReq.pcStagesJson = pcStages;
    iRc = bf_ws_proj_update(&stReq, bf_mcp__on_proj_get_done, pstA);
  }
  else if (0 == strcmp(pcToolName, "botflow_proj_update"))
  {
    bf_mcp__call_proj_update(pstCtx, pstRoot);
    return DM_TRUE;
  }
  else if (0 == strcmp(pcToolName, "botflow_task_list"))
  {
    iRc = bf_mcp__call_task_list(pstCtx, pstRoot, &pstA);
    if (NULL == pstA)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
      return DM_TRUE;
    }
  }
  else if (0 == strcmp(pcToolName, "botflow_task_create"))
  {
    bool_t bReplied = DM_FALSE;
    iRc = bf_mcp__call_task_create(pstCtx, pstRoot, &pstA, &bReplied);
    if (DM_TRUE == bReplied)
    {
      return DM_TRUE;
    }
  }
  else if (0 == strcmp(pcToolName, "botflow_task_decision_create"))
  {
    bf_task_decision_create_req_st stReq;
    const char *pcTitle = dm_json_str(pstRoot, "/params/arguments/title", NULL);
    const char *pcOptionsJson = dm_json_str(pstRoot, "/params/arguments/options_json", NULL);
    if ((NULL == pcTitle) || ('\0' == pcTitle[0]))
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                            "missing title");
      return DM_TRUE;
    }
    if ((DM_TRUE != bf_mcp__check_text_limit(pstCtx, "title", pcTitle, BF_TASK_TITLE_MAX)) ||
        (DM_TRUE !=
         bf_mcp__check_text_limit(pstCtx, "options_json", pcOptionsJson, BF_TASK_OPTS_JSON_CAP)))
    {
      return DM_TRUE;
    }
    pstA = bf_mcp__async_new(pstCtx);
    if (NULL == pstA)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
      return DM_TRUE;
    }
    memset(&stReq, 0, sizeof(stReq));
    stReq.i64ProjID = pstCtx->i64ProjID;
    stReq.i64ConvID = dm_json_int(pstRoot, "/params/arguments/conv_id", 0);
    stReq.i64BotID = pstCtx->i64BotID;
    stReq.pcTitle = pcTitle;
    stReq.pcContextText = dm_json_str(pstRoot, "/params/arguments/context_text", "");
    stReq.pcOptionsJson = pcOptionsJson;
    stReq.bRequired = dm_json_bool(pstRoot, "/params/arguments/required", DM_TRUE);
    stReq.u32ExpireSec = (uint32)dm_json_u64(pstRoot, "/params/arguments/expire_sec", 0u);
    iRc = bf_task_decision_create(&stReq, bf_mcp__on_decision_create_done, pstA);
  }
  else
  {
    return DM_FALSE;
  }

  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    dm_free_tag(pstA);
  }
  return DM_TRUE;
}

/* ========================================================================== */
/* 工具总路由入口（由 bf_api_mcp_tier_perm.c 解析调用方三档层级后分发）         */
/* ========================================================================== */

void bf_mcp__tool_semantic_judge(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                 dm_in const dm_json_val_t *pstRoot);
bool_t bf_mcp__dispatch_role_mcp(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                 dm_in const char *pcToolName, dm_in const dm_json_val_t *pstRoot);
void bf_mcp_tool_task_cancel(dm_in const bf_mcp_call_ctx_st *pstCtx,
                             dm_in const dm_json_val_t *pstRoot);

void bf_mcp__dispatch_tool_call(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                dm_in const char *pcToolName, dm_in const dm_json_val_t *pstRoot)
{
  if (0 == strcmp(pcToolName, "botflow_bot_switch_exec_device"))
  {
    bf_mcp__tool_switch_exec_device(pstCtx, pstRoot);
    return;
  }
  if (0 == strcmp(pcToolName, "botflow_bot_set_managed_devices"))
  {
    bf_mcp__tool_set_managed_devices(pstCtx, pstRoot);
    return;
  }
  if (0 == strcmp(pcToolName, "botflow_bot_list_devices"))
  {
    bf_mcp__tool_list_devices(pstCtx, pstRoot, DM_TRUE);
    return;
  }
  if (0 == strcmp(pcToolName, "botflow_cluster_nodes"))
  {
    bf_mcp__tool_list_devices(pstCtx, pstRoot, DM_FALSE);
    return;
  }
  if (0 == strcmp(pcToolName, "botflow_tool_exec"))
  {
    bf_mcp__tool_exec_remote(pstCtx, pstRoot);
    return;
  }
  if (0 == strcmp(pcToolName, "botflow_sec_vault_run"))
  {
    bf_mcp__tool_sec_vault_run(pstCtx, pstRoot);
    return;
  }
  if (0 == strcmp(pcToolName, "botflow_sec_vault_request_access"))
  {
    bf_mcp__tool_sec_vault_request_access(pstCtx, pstRoot);
    return;
  }
  if (0 == strcmp(pcToolName, "botflow_chat_handoff_trigger"))
  {
    bf_mcp__chat_handoff_trigger(pstCtx, pstRoot);
    return;
  }
  if (0 == strcmp(pcToolName, "botflow_semantic_judge"))
  {
    bf_mcp__tool_semantic_judge(pstCtx, pstRoot);
    return;
  }
  if (0 == strcmp(pcToolName, "botflow_chat_redline_set"))
  {
    bf_mcp__chat_redline_set(pstCtx, pstRoot);
    return;
  }
  if (0 == strcmp(pcToolName, "botflow_chat_redline_get"))
  {
    bf_mcp__chat_redline_get(pstCtx, pstRoot);
    return;
  }
  if (DM_TRUE == bf_mcp__dispatch_chat_collab(pstCtx, pcToolName, pstRoot))
  {
    return;
  }
  if (0 == strcmp(pcToolName, "botflow_chat_mem_set"))
  {
    bf_mcp__tool_chat_mem_set(pstCtx, pstRoot);
    return;
  }
  if (0 == strcmp(pcToolName, "botflow_chat_mem_get"))
  {
    bf_mcp__tool_chat_mem_get(pstCtx, pstRoot);
    return;
  }
  if (DM_TRUE == bf_mcp__dispatch_sched_bot(pstCtx, pcToolName, pstRoot))
  {
    return;
  }
  if (0 == strcmp(pcToolName, "botflow_task_cancel"))
  {
    bf_mcp_tool_task_cancel(pstCtx, pstRoot);
    return;
  }
  if (DM_TRUE == bf_mcp__dispatch_task_fwd(pstCtx, pcToolName, pstRoot))
    return;
  if (DM_TRUE == bf_mcp__dispatch_b1_b3(pstCtx, pcToolName, pstRoot))
  {
    return;
  }
  if (DM_TRUE == bf_mcp__dispatch_b4_m4(pstCtx, pcToolName, pstRoot))
  {
    return;
  }
  if (DM_TRUE == bf_mcp__dispatch_admin_gate(pstCtx, pcToolName, pstRoot))
  {
    return;
  }
  if (DM_TRUE == bf_mcp__dispatch_worker(pstCtx, pcToolName, pstRoot))
  {
    return;
  }
  if (DM_TRUE == bf_mcp__dispatch_proj_dir(pstCtx, pcToolName, pstRoot))
  {
    return;
  }
  if (DM_TRUE == bf_mcp__dispatch_chat_history(pstCtx, pcToolName, pstRoot))
  {
    return;
  }
  if (DM_TRUE == bf_mcp__dispatch_role_mcp(pstCtx, pcToolName, pstRoot))
  {
    return;
  }

  bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, -32601, "unknown MCP tool");
}
