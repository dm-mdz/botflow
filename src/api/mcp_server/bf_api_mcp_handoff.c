/**
 ******************************************************************************
 * @file    bf_api_mcp_handoff.c
 * @brief   L4 MCP #28 botflow_chat_handoff_trigger 独立实现（BF-533）：
 *          支持自主换班 summary / handoff_file / state_file / must_read /
 *          reason / blocker_fp / defer_after_turn(默认 true)、mode(handoff|clean)、
 *          clear_redlines / force_cancel / target_bot_id 跨岗委托与 Tier-1 硬门禁。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.mcp.handoff"

#include "bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "svc/push/bf_svc_push.h"

#include <stdio.h>
#include <string.h>

typedef struct bf_mcp_handoff_ctx
{
  dm_conn_id_t u64ConnID;
  int64 i64ProjID;
  int64 i64CallerBotID;
  int64 i64TargetBotID;
  int64 i64ConvID;
  bf_mcp_tier_et eCallerTier;
  bf_chat_handoff_mode_en eMode;
  uint64 u64StartMonoMs;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  bool_t bClearRedlines;
  bool_t bForceCancel;
  bool_t bDeferAfterTurn;
  bool_t bForceFallback;
  char acReason[64];
  char acMode[32];
  char acBlockerFp[128];
  char acHandoffFile[512];
  char acStateFile[512];
  char *pcSummary;
  char *pcMustReadJson;
} bf_mcp_handoff_ctx_st;

static void bf_mcp__handoff_ctx_free(dm_io bf_mcp_handoff_ctx_st *pstH)
{
  if (NULL == pstH)
  {
    return;
  }
  if (NULL != pstH->pcSummary)
  {
    dm_free_tag(pstH->pcSummary);
  }
  if (NULL != pstH->pcMustReadJson)
  {
    dm_free_tag(pstH->pcMustReadJson);
  }
  dm_free_tag(pstH);
}

static char *bf_mcp__handoff_dup_str(dm_in const char *pcStr, dm_in size_t uMaxBytes)
{
  size_t uLen = 0u;
  char *pcOut = NULL;

  if ((NULL == pcStr) || ('\0' == pcStr[0]))
  {
    return NULL;
  }
  uLen = strlen(pcStr);
  if ((uMaxBytes > 0u) && (uLen > uMaxBytes))
  {
    uLen = uMaxBytes;
  }
  pcOut = (char *)dm_malloc_tag(uLen + 1u, BF_MEM_TAG_HTTP);
  if (NULL != pcOut)
  {
    memcpy(pcOut, pcStr, uLen);
    pcOut[uLen] = '\0';
  }
  return pcOut;
}

static char *bf_mcp__handoff_extract_must_read(dm_in const dm_json_val_t *pstRoot)
{
  const char *pcRawStr = dm_json_str(pstRoot, "/params/arguments/must_read", NULL);
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;

  if ((NULL != pcRawStr) && ('\0' != pcRawStr[0]))
  {
    return bf_mcp__handoff_dup_str(pcRawStr, 4096u);
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < 32u); u32I++)
  {
    char acPtr[48];
    const char *pcItem = NULL;

    (void)snprintf(acPtr, sizeof(acPtr), "/params/arguments/must_read/%u", (unsigned)u32I);
    pcItem = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcItem)
    {
      break;
    }
    if (0u == u32Cnt)
    {
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "[");
    }
    else
    {
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcItem);
      u32Cnt++;
    }
  }
  if ((DM_OK == iRc) && (u32Cnt > 0u))
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]");
  }
  if ((DM_OK != iRc) || (0u == u32Cnt))
  {
    if (NULL != pcBuf)
    {
      dm_free_tag(pcBuf);
    }
    return NULL;
  }
  return pcBuf;
}

static void bf_mcp__on_handoff_trigger_done(dm_in int iRc,
                                            dm_in const bf_chat_handoff_trigger_out_st *pstOut,
                                            dm_io void *pvUser)
{
  bf_mcp_handoff_ctx_st *pstH = (bf_mcp_handoff_ctx_st *)pvUser;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[256];
  int iBufRc = DM_OK;

  if (NULL == pstH)
  {
    return;
  }
  bf_mcp__set_active_dfx(pstH->i64CallerBotID, "tools/call", "botflow_chat_handoff_trigger",
                         pstH->u64StartMonoMs);
  if ((DM_OK != iRc) || (NULL == pstOut))
  {
    int iErr = (DM_OK != iRc) ? iRc : DM_FAILD;
    bf_mcp__reply_rpc_err(pstH->u64ConnID, bf_mcp__http_status_for_err(iErr), pstH->acRpcIDRaw,
                          iErr, bf_errno_name(iErr));
    bf_mcp__clear_active_dfx();
    bf_mcp__handoff_ctx_free(pstH);
    return;
  }

  (void)snprintf(acHead, sizeof(acHead),
                 "{\"ok\":%s,\"deferred\":%s,\"status\":\"%s\",\"bot_id\":%lld,\"conv_id\":%lld,"
                 "\"handoff_seq\":%u,\"msg_id\":%lld,\"conv_seq\":%lld",
                 (DM_TRUE == pstOut->bOk) ? "true" : "false",
                 (DM_TRUE == pstOut->bDeferred) ? "true" : "false",
                 (DM_TRUE == pstOut->bDeferred) ? "armed_for_idle_boundary" : "completed",
                 (long long)pstH->i64TargetBotID, (long long)pstH->i64ConvID,
                 (unsigned)pstOut->u32HandoffSeq, (long long)pstOut->i64MsgID,
                 (long long)pstOut->i64ConvSeq);
  iBufRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  if (DM_OK == iBufRc)
    iBufRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"mode\":");
  if (DM_OK == iBufRc)
    iBufRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstOut->acMode);
  if (DM_OK == iBufRc)
    iBufRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"reason\":");
  if (DM_OK == iBufRc)
    iBufRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstOut->acReason);
  if (DM_OK == iBufRc)
    iBufRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"old_sess\":");
  if (DM_OK == iBufRc)
    iBufRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstOut->acOldSess);
  if (DM_OK == iBufRc)
    iBufRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"new_sess\":");
  if (DM_OK == iBufRc)
    iBufRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstOut->acNewSess);
  if (DM_OK == iBufRc)
    iBufRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"summary\":");
  if (DM_OK == iBufRc)
    iBufRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstOut->acSummary);
  if (DM_OK == iBufRc)
    iBufRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");

  if ((DM_OK == iBufRc) && (NULL != pcBuf))
  {
    bf_mcp__reply_tool_ok(pstH->u64ConnID, pstH->acRpcIDRaw, pcBuf);
    bf_mcp__log_tool_done(pstH->i64CallerBotID, pstH->i64ConvID, "botflow_chat_handoff_trigger",
                          pstH->u64StartMonoMs, DM_TRUE);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstH->u64ConnID, 500, pstH->acRpcIDRaw, DM_ALLOC, "out of memory");
  }
  if (NULL != pcBuf)
  {
    dm_free_tag(pcBuf);
  }
  bf_mcp__clear_active_dfx();
  bf_mcp__handoff_ctx_free(pstH);
}

static void bf_mcp__handoff_submit(dm_io bf_mcp_handoff_ctx_st *pstH)
{
  bf_chat_handoff_trigger_in_st stIn;
  bool_t bIsClean = (BF_CHAT_HANDOFF_MODE_CLEAN == pstH->eMode) ? DM_TRUE : DM_FALSE;
  bool_t bCrossBot = (pstH->i64TargetBotID != pstH->i64CallerBotID) ? DM_TRUE : DM_FALSE;
  int iRc = DM_OK;

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64BotID = pstH->i64TargetBotID;
  stIn.i64ConvID = pstH->i64ConvID;
  stIn.eMode = pstH->eMode;
  stIn.bClearRedlines = pstH->bClearRedlines;
  stIn.bForceCancel = pstH->bForceCancel;
  stIn.bSkipSummary = bIsClean;
  stIn.bManual = ((BF_MCP_TIER_DIRECTOR == pstH->eCallerTier) &&
                  ((DM_TRUE == bIsClean) || (DM_TRUE == bCrossBot)))
                     ? DM_TRUE
                     : DM_FALSE;
  stIn.pcReasonOpt = ('\0' != pstH->acReason[0])
                         ? pstH->acReason
                         : ((DM_TRUE == bIsClean) ? "clean_reset" : "ai_self_handoff");
  stIn.pcModeOpt =
      ('\0' != pstH->acMode[0]) ? pstH->acMode : ((DM_TRUE == bIsClean) ? "clean" : "handoff");
  stIn.pcSelfSummaryOpt = (DM_TRUE == bIsClean) ? NULL : pstH->pcSummary;
  stIn.pcBlockerFpOpt = ('\0' != pstH->acBlockerFp[0]) ? pstH->acBlockerFp : NULL;
  stIn.pcHandoffFileOpt = ('\0' != pstH->acHandoffFile[0]) ? pstH->acHandoffFile : NULL;
  stIn.pcStateFileOpt = ('\0' != pstH->acStateFile[0]) ? pstH->acStateFile : NULL;
  stIn.pcMustReadJsonOpt = (DM_TRUE == bIsClean) ? NULL : pstH->pcMustReadJson;
  stIn.bForceFallback = pstH->bForceFallback;
  stIn.bDeferAfterTurn = pstH->bDeferAfterTurn;

  iRc = bf_chat_handoff_trigger(&stIn, bf_mcp__on_handoff_trigger_done, pstH);
  if (DM_OK != iRc)
  {
    bf_mcp__set_active_dfx(pstH->i64CallerBotID, "tools/call", "botflow_chat_handoff_trigger",
                           pstH->u64StartMonoMs);
    bf_mcp__reply_rpc_err(pstH->u64ConnID, bf_mcp__http_status_for_err(iRc), pstH->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    bf_mcp__clear_active_dfx();
    bf_mcp__handoff_ctx_free(pstH);
  }
}

static void bf_mcp__on_handoff_convs_listed(dm_in int iRc, dm_in const bf_chat_conv_st *pastConvs,
                                            dm_in uint32 u32Count, dm_io void *pvUser)
{
  bf_mcp_handoff_ctx_st *pstH = (bf_mcp_handoff_ctx_st *)pvUser;
  int64 i64Picked = 0;
  uint32 u32I = 0u;

  if (NULL == pstH)
  {
    return;
  }
  if ((DM_OK == iRc) && (NULL != pastConvs))
  {
    for (u32I = 0u; u32I < u32Count; u32I++)
    {
      const bf_chat_conv_st *pstC = &pastConvs[u32I];
      uint32 u32M = 0u;
      bool_t bMember = DM_FALSE;

      if (DM_TRUE == pstC->bDissolved)
      {
        continue;
      }
      for (u32M = 0u; u32M < pstC->u32MemberCount; u32M++)
      {
        if (pstC->ai64MemberBotIDs[u32M] == pstH->i64TargetBotID)
        {
          bMember = DM_TRUE;
          break;
        }
      }
      if (DM_FALSE == bMember)
      {
        continue;
      }
      if ((0 == strcmp(pstC->acKind, "dm")) || (0 == strcmp(pstC->acKind, "dm_human")))
      {
        i64Picked = pstC->i64ID;
        break;
      }
      if (0 == i64Picked)
      {
        i64Picked = pstC->i64ID;
      }
    }
  }
  if (i64Picked <= 0)
  {
    bf_mcp__reply_rpc_err(pstH->u64ConnID, 400, pstH->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing conv_id and no active conversation found for bot");
    bf_mcp__handoff_ctx_free(pstH);
    return;
  }
  pstH->i64ConvID = i64Picked;
  bf_mcp__handoff_submit(pstH);
}

static int bf_mcp__handoff_parse_mode(dm_in const char *pcMode,
                                      dm_out bf_chat_handoff_mode_en *peModeOut,
                                      dm_out const char **ppcNormOut)
{
  if ((NULL == pcMode) || (0 == strcmp(pcMode, "handoff")))
  {
    *peModeOut = BF_CHAT_HANDOFF_MODE_HANDOFF;
    *ppcNormOut = "handoff";
    return DM_OK;
  }
  if (0 == strcmp(pcMode, "clean"))
  {
    *peModeOut = BF_CHAT_HANDOFF_MODE_CLEAN;
    *ppcNormOut = "clean";
    return DM_OK;
  }
  return BF_MCP_E_BAD_REQ;
}

static bool_t bf_mcp__handoff_target_is_foreman(dm_in int64 i64ProjID,
                                                dm_in const bf_chat_bot_st *pstBot)
{
  if ((NULL == pstBot) || (DM_TRUE == pstBot->bEphemeral))
  {
    return DM_FALSE;
  }
  if (0 == strcmp(pstBot->acOrgRole, BF_CHAT_ORG_ROLE_FOREMAN))
  {
    return DM_TRUE;
  }
  if ((NULL != g_stMcpSrv.stOpt.pfIsForemanBot) &&
      (DM_TRUE ==
       g_stMcpSrv.stOpt.pfIsForemanBot(i64ProjID, pstBot->i64ID, g_stMcpSrv.stOpt.pvUser)))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static void bf_mcp__handoff_reply_err_free(dm_io bf_mcp_handoff_ctx_st *pstH, dm_in int iHttpStatus,
                                           dm_in int iErrCode, dm_in const char *pcMsg)
{
  bf_mcp__set_active_dfx(pstH->i64CallerBotID, "tools/call", "botflow_chat_handoff_trigger",
                         pstH->u64StartMonoMs);
  bf_mcp__reply_rpc_err(pstH->u64ConnID, iHttpStatus, pstH->acRpcIDRaw, iErrCode, pcMsg);
  bf_mcp__clear_active_dfx();
  bf_mcp__handoff_ctx_free(pstH);
}

static void bf_mcp__handoff_resolve_conv_and_submit(dm_io bf_mcp_handoff_ctx_st *pstH)
{
  if (pstH->i64ConvID <= 0)
  {
    bf_push_presence_st stPres;
    memset(&stPres, 0, sizeof(stPres));
    if ((DM_OK == push_presence_get(pstH->i64TargetBotID, &stPres)) && (stPres.i64ActiveConvID > 0))
    {
      pstH->i64ConvID = stPres.i64ActiveConvID;
    }
  }
  if (pstH->i64ConvID <= 0)
  {
    int iRc = bf_chat_conv_list(pstH->i64ProjID, DM_FALSE, bf_mcp__on_handoff_convs_listed, pstH);
    if (DM_OK != iRc)
    {
      bf_mcp__handoff_reply_err_free(pstH, bf_mcp__http_status_for_err(iRc), iRc,
                                     bf_errno_name(iRc));
    }
    return;
  }
  bf_mcp__handoff_submit(pstH);
}

static void bf_mcp__on_handoff_target_bot(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot,
                                          dm_io void *pvUser)
{
  bf_mcp_handoff_ctx_st *pstH = (bf_mcp_handoff_ctx_st *)pvUser;

  if (NULL == pstH)
  {
    return;
  }
  if (DM_TRUE != g_stMcpSrv.bRunning)
  {
    bf_mcp__handoff_ctx_free(pstH);
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstBot))
  {
    int iErr = (DM_OK != iRc) ? iRc : DM_NOT_FOUND;
    bf_mcp__handoff_reply_err_free(pstH, bf_mcp__http_status_for_err(iErr), iErr,
                                   "target bot not found");
    return;
  }
  if (pstBot->i64ProjID != pstH->i64ProjID)
  {
    bf_mcp__handoff_reply_err_free(pstH, 403, BF_MCP_E_FORBIDDEN,
                                   "cannot trigger handoff across projects");
    return;
  }
  if (BF_MCP_TIER_FOREMAN == pstH->eCallerTier)
  {
    if (BF_CHAT_HANDOFF_MODE_CLEAN == pstH->eMode)
    {
      bf_mcp__handoff_reply_err_free(
          pstH, 403, BF_MCP_E_FORBIDDEN,
          "clean session reset requires Tier-1 director; request top-level project manager");
      return;
    }
    if (DM_TRUE == bf_mcp__is_director_bot(pstH->i64ProjID, pstBot->i64ID))
    {
      bf_mcp__handoff_reply_err_free(pstH, 403, BF_MCP_E_FORBIDDEN,
                                     "foreman cannot trigger handoff on Tier-1 director bot");
      return;
    }
    if (DM_TRUE == bf_mcp__handoff_target_is_foreman(pstH->i64ProjID, pstBot))
    {
      bf_mcp__handoff_reply_err_free(pstH, 403, BF_MCP_E_FORBIDDEN,
                                     "foreman cannot trigger handoff on another foreman bot");
      return;
    }
  }
  if ((pstH->i64ConvID <= 0) && (pstBot->i64DmConvID > 0))
  {
    pstH->i64ConvID = pstBot->i64DmConvID;
  }
  bf_mcp__handoff_resolve_conv_and_submit(pstH);
}

void bf_mcp__chat_handoff_trigger(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                  dm_in const dm_json_val_t *pstRoot)
{
  bf_mcp_handoff_ctx_st *pstH = NULL;
  const char *pcSummary = dm_json_str(pstRoot, "/params/arguments/summary", NULL);
  const char *pcReason = dm_json_str(pstRoot, "/params/arguments/reason", "");
  const char *pcModeRaw = dm_json_str(pstRoot, "/params/arguments/mode", NULL);
  const char *pcModeNorm = "handoff";
  const char *pcBlocker = dm_json_str(pstRoot, "/params/arguments/blocker_fp", "");
  const char *pcHandoffFile = dm_json_str(pstRoot, "/params/arguments/handoff_file", "");
  const char *pcStateFile = dm_json_str(pstRoot, "/params/arguments/state_file", "");
  int64 i64ConvID = dm_json_int(pstRoot, "/params/arguments/conv_id", 0);
  int64 i64ReqTarget = dm_json_int(pstRoot, "/params/arguments/target_bot_id", -1);
  int64 i64TargetBotID = 0;
  bf_chat_handoff_mode_en eMode = BF_CHAT_HANDOFF_MODE_HANDOFF;
  bf_mcp_tier_et eCallerTier = BF_MCP_TIER_WORKER;
  bool_t bCrossBot = DM_FALSE;
  bool_t bClearRedlines = DM_FALSE;

  if (pstCtx->i64BotID <= 0)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "invalid bot_id");
    return;
  }
  if (DM_OK != bf_mcp__handoff_parse_mode(pcModeRaw, &eMode, &pcModeNorm))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "invalid mode (expected handoff or clean)");
    return;
  }
  if ((0 == i64ReqTarget) || (i64ReqTarget < -1))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "invalid target_bot_id");
    return;
  }
  i64TargetBotID = (i64ReqTarget > 0) ? i64ReqTarget : pstCtx->i64BotID;
  eCallerTier = bf_mcp_caller_tier(pstCtx);
  bCrossBot = (i64TargetBotID != pstCtx->i64BotID) ? DM_TRUE : DM_FALSE;
  bClearRedlines = dm_json_bool(pstRoot, "/params/arguments/clear_redlines",
                                (BF_CHAT_HANDOFF_MODE_CLEAN == eMode) ? DM_TRUE : DM_FALSE);

  if ((BF_CHAT_HANDOFF_MODE_CLEAN == eMode) && (BF_MCP_TIER_DIRECTOR != eCallerTier))
  {
    bf_mcp__reply_rpc_err(
        pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
        "clean session reset requires Tier-1 director; request top-level project manager");
    return;
  }
  if ((DM_TRUE == bClearRedlines) && (BF_MCP_TIER_DIRECTOR != eCallerTier))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "clearing redlines requires Tier-1 director");
    return;
  }
  if ((DM_TRUE == bCrossBot) && (BF_MCP_TIER_WORKER == eCallerTier))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "worker cannot trigger handoff for another bot");
    return;
  }

  pstH = (bf_mcp_handoff_ctx_st *)dm_calloc_tag(1u, sizeof(*pstH), BF_MEM_TAG_HTTP);
  if (NULL == pstH)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstH->u64ConnID = pstCtx->u64ConnID;
  pstH->i64ProjID = pstCtx->i64ProjID;
  pstH->i64CallerBotID = pstCtx->i64BotID;
  pstH->i64TargetBotID = i64TargetBotID;
  pstH->i64ConvID = i64ConvID;
  pstH->eCallerTier = eCallerTier;
  pstH->eMode = eMode;
  pstH->u64StartMonoMs = pstCtx->u64StartMonoMs;
  bf_str_copy(pstH->acRpcIDRaw, sizeof(pstH->acRpcIDRaw), pstCtx->acRpcIDRaw);
  pstH->bClearRedlines = bClearRedlines;
  pstH->bForceCancel = dm_json_bool(pstRoot, "/params/arguments/force_cancel", DM_FALSE);
  pstH->bDeferAfterTurn =
      (DM_TRUE == pstH->bForceCancel)
          ? DM_FALSE
          : dm_json_bool(pstRoot, "/params/arguments/defer_after_turn", DM_TRUE);
  pstH->bForceFallback = dm_json_bool(pstRoot, "/params/arguments/force_fallback", DM_FALSE);
  bf_str_copy(pstH->acReason, sizeof(pstH->acReason), pcReason);
  bf_str_copy(pstH->acMode, sizeof(pstH->acMode), pcModeNorm);
  bf_str_copy(pstH->acBlockerFp, sizeof(pstH->acBlockerFp), pcBlocker);
  bf_str_copy(pstH->acHandoffFile, sizeof(pstH->acHandoffFile), pcHandoffFile);
  bf_str_copy(pstH->acStateFile, sizeof(pstH->acStateFile), pcStateFile);
  pstH->pcSummary = bf_mcp__handoff_dup_str(pcSummary, BF_CHAT_HANDOFF_SUMMARY_MAX);
  pstH->pcMustReadJson = bf_mcp__handoff_extract_must_read(pstRoot);

  if (DM_TRUE == bCrossBot)
  {
    int iRc = bf_chat_bot_get(i64TargetBotID, bf_mcp__on_handoff_target_bot, pstH);
    if (DM_OK != iRc)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                            iRc, bf_errno_name(iRc));
      bf_mcp__handoff_ctx_free(pstH);
    }
    return;
  }
  bf_mcp__handoff_resolve_conv_and_submit(pstH);
}

/* ======================== BF-549: #36/#37 botflow_chat_redline_set / get ========================
 */

typedef struct bf_mcp_redline_ctx
{
  dm_conn_id_t u64ConnID;
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  uint64 u64StartMonoMs;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  bool_t bIsSet;
  uint64 u64ExpectedRev;
  bool_t bSupersedeOldSummary;
  uint32 u32ItemCount;
  char aacItems[BF_CHAT_REDLINE_MAX_ITEMS][BF_CHAT_REDLINE_ITEM_MAX_BYTES + 1u];
  char acStateFile[BF_CHAT_PATH_CAP];
  char acHandoffFile[BF_CHAT_PATH_CAP];
  char acWorkDir[BF_CHAT_PATH_CAP];
} bf_mcp_redline_ctx_st;

static void bf_mcp__on_redline_done(dm_in int iRc, dm_in const bf_chat_redline_state_st *pstState,
                                    dm_io void *pvUser)
{
  bf_mcp_redline_ctx_st *pstR = (bf_mcp_redline_ctx_st *)pvUser;
  const char *pcTool = (NULL != pstR && DM_TRUE == pstR->bIsSet) ? "botflow_chat_redline_set"
                                                                 : "botflow_chat_redline_get";
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[256];
  uint32 u32I = 0u;
  int iBufRc = DM_OK;

  if (NULL == pstR)
  {
    return;
  }
  bf_mcp__set_active_dfx(pstR->i64BotID, "tools/call", pcTool, pstR->u64StartMonoMs);
  if (BF_CHAT_E_REDLINE_CONFLICT == iRc)
  {
    char acMsg[128];
    uint64 u64CurRev = (NULL != pstState) ? pstState->u64Rev : 0u;
    (void)snprintf(acMsg, sizeof(acMsg), "redline version conflict: current_rev=%llu",
                   (unsigned long long)u64CurRev);
    bf_mcp__reply_rpc_err(pstR->u64ConnID, 409, pstR->acRpcIDRaw, BF_CHAT_E_REDLINE_CONFLICT,
                          acMsg);
    bf_mcp__clear_active_dfx();
    dm_free_tag(pstR);
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstState))
  {
    int iErr = (DM_OK != iRc) ? iRc : DM_FAILD;
    bf_mcp__reply_rpc_err(pstR->u64ConnID, bf_mcp__http_status_for_err(iErr), pstR->acRpcIDRaw,
                          iErr, bf_errno_name(iErr));
    bf_mcp__clear_active_dfx();
    dm_free_tag(pstR);
    return;
  }

  (void)snprintf(acHead, sizeof(acHead),
                 "{\"ok\":true,\"bot_id\":%lld,\"conv_id\":%lld,\"redline_rev\":%llu,"
                 "\"redline_updated_ms\":%lld,\"redline_source\":",
                 (long long)pstState->i64BotID, (long long)pstState->i64ConvID,
                 (unsigned long long)pstState->u64Rev, (long long)pstState->i64UpdatedMs);
  iBufRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  if (DM_OK == iBufRc)
    iBufRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstState->acSource);
  if (DM_OK == iBufRc)
    iBufRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"redlines\":[");
  for (u32I = 0u; (DM_OK == iBufRc) && (u32I < pstState->u32ItemCount); u32I++)
  {
    if (u32I > 0u)
      iBufRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    if (DM_OK == iBufRc)
      iBufRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstState->aacItems[u32I]);
  }
  if (DM_OK == iBufRc)
    iBufRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]");
  if ((DM_OK == iBufRc) && (DM_FALSE == pstR->bIsSet))
  {
    iBufRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"state_file\":");
    if (DM_OK == iBufRc)
      iBufRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstState->acStateFile);
    if (DM_OK == iBufRc)
      iBufRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"handoff_file\":");
    if (DM_OK == iBufRc)
      iBufRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstState->acHandoffFile);
    if (DM_OK == iBufRc)
      iBufRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"work_dir\":");
    if (DM_OK == iBufRc)
      iBufRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstState->acWorkDir);
  }
  if (DM_OK == iBufRc)
    iBufRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");

  if ((DM_OK == iBufRc) && (NULL != pcBuf))
  {
    bf_mcp__reply_tool_ok(pstR->u64ConnID, pstR->acRpcIDRaw, pcBuf);
    bf_mcp__log_tool_done(pstR->i64BotID, pstR->i64ConvID, pcTool, pstR->u64StartMonoMs,
                          pstR->bIsSet);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstR->u64ConnID, 500, pstR->acRpcIDRaw, DM_ALLOC, "out of memory");
  }
  if (NULL != pcBuf)
  {
    dm_free_tag(pcBuf);
  }
  bf_mcp__clear_active_dfx();
  dm_free_tag(pstR);
}

static void bf_mcp__redline_submit(dm_io bf_mcp_redline_ctx_st *pstR)
{
  int iRc = DM_OK;

  if (DM_TRUE == pstR->bIsSet)
  {
    const char *apcItems[BF_CHAT_REDLINE_MAX_ITEMS];
    bf_chat_redline_set_in_st stIn;
    uint32 u32I = 0u;

    memset(&stIn, 0, sizeof(stIn));
    for (u32I = 0u; u32I < pstR->u32ItemCount; u32I++)
    {
      apcItems[u32I] = pstR->aacItems[u32I];
    }
    stIn.i64BotID = pstR->i64BotID;
    stIn.i64ConvID = pstR->i64ConvID;
    stIn.u64ExpectedRev = pstR->u64ExpectedRev;
    stIn.bForceReplace = DM_FALSE;
    stIn.bSupersedeOldSummary = pstR->bSupersedeOldSummary;
    stIn.pcSourceOpt = "mcp";
    stIn.ppcItems = (pstR->u32ItemCount > 0u) ? apcItems : NULL;
    stIn.u32ItemCount = pstR->u32ItemCount;
    stIn.pcStateFileOpt = ('\0' != pstR->acStateFile[0]) ? pstR->acStateFile : NULL;
    stIn.pcHandoffFileOpt = ('\0' != pstR->acHandoffFile[0]) ? pstR->acHandoffFile : NULL;
    stIn.pcWorkDirOpt = ('\0' != pstR->acWorkDir[0]) ? pstR->acWorkDir : NULL;
    iRc = bf_chat_redline_set(&stIn, bf_mcp__on_redline_done, pstR);
  }
  else
  {
    iRc = bf_chat_redline_get(pstR->i64BotID, pstR->i64ConvID, bf_mcp__on_redline_done, pstR);
  }
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstR->u64ConnID, bf_mcp__http_status_for_err(iRc), pstR->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    dm_free_tag(pstR);
  }
}

static void bf_mcp__on_redline_convs_listed(dm_in int iRc, dm_in const bf_chat_conv_st *pastConvs,
                                            dm_in uint32 u32Count, dm_io void *pvUser)
{
  bf_mcp_redline_ctx_st *pstR = (bf_mcp_redline_ctx_st *)pvUser;
  int64 i64Picked = 0;
  uint32 u32I = 0u;

  if (NULL == pstR)
  {
    return;
  }
  if ((DM_OK == iRc) && (NULL != pastConvs))
  {
    for (u32I = 0u; u32I < u32Count; u32I++)
    {
      const bf_chat_conv_st *pstC = &pastConvs[u32I];
      uint32 u32M = 0u;
      bool_t bMember = DM_FALSE;
      if (DM_TRUE == pstC->bDissolved)
        continue;
      for (u32M = 0u; u32M < pstC->u32MemberCount; u32M++)
      {
        if (pstC->ai64MemberBotIDs[u32M] == pstR->i64BotID)
        {
          bMember = DM_TRUE;
          break;
        }
      }
      if (DM_FALSE == bMember)
        continue;
      if ((0 == strcmp(pstC->acKind, "dm")) || (0 == strcmp(pstC->acKind, "dm_human")))
      {
        i64Picked = pstC->i64ID;
        break;
      }
      if (0 == i64Picked)
        i64Picked = pstC->i64ID;
    }
  }
  if (i64Picked <= 0)
  {
    bf_mcp__reply_rpc_err(pstR->u64ConnID, 400, pstR->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing conv_id and no active conversation found for bot");
    dm_free_tag(pstR);
    return;
  }
  pstR->i64ConvID = i64Picked;
  bf_mcp__redline_submit(pstR);
}

static void bf_mcp__redline_resolve_and_run(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                            dm_io bf_mcp_redline_ctx_st *pstR)
{
  if (pstR->i64ConvID <= 0)
  {
    bf_push_presence_st stPres;
    memset(&stPres, 0, sizeof(stPres));
    if ((DM_OK == push_presence_get(pstCtx->i64BotID, &stPres)) && (stPres.i64ActiveConvID > 0))
    {
      pstR->i64ConvID = stPres.i64ActiveConvID;
    }
  }
  if (pstR->i64ConvID <= 0)
  {
    int iRc = bf_chat_conv_list(pstCtx->i64ProjID, DM_FALSE, bf_mcp__on_redline_convs_listed, pstR);
    if (DM_OK != iRc)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                            iRc, bf_errno_name(iRc));
      dm_free_tag(pstR);
    }
    return;
  }
  bf_mcp__redline_submit(pstR);
}

void bf_mcp__chat_redline_set(dm_in const bf_mcp_call_ctx_st *pstCtx,
                              dm_in const dm_json_val_t *pstRoot)
{
  bf_mcp_redline_ctx_st *pstR = NULL;
  int64 i64ExpRev = dm_json_int(pstRoot, "/params/arguments/expected_rev", -1);
  uint32 u32I = 0u;

  if (pstCtx->i64BotID <= 0)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "invalid bot_id");
    return;
  }
  if (i64ExpRev < 0)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "expected_rev is required and must be >= 0");
    return;
  }
  pstR = (bf_mcp_redline_ctx_st *)dm_calloc_tag(1u, sizeof(*pstR), BF_MEM_TAG_HTTP);
  if (NULL == pstR)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstR->u64ConnID = pstCtx->u64ConnID;
  pstR->i64ProjID = pstCtx->i64ProjID;
  pstR->i64BotID = pstCtx->i64BotID;
  pstR->i64ConvID = dm_json_int(pstRoot, "/params/arguments/conv_id", 0);
  pstR->u64StartMonoMs = pstCtx->u64StartMonoMs;
  bf_str_copy(pstR->acRpcIDRaw, sizeof(pstR->acRpcIDRaw), pstCtx->acRpcIDRaw);
  pstR->bIsSet = DM_TRUE;
  pstR->u64ExpectedRev = (uint64)i64ExpRev;
  pstR->bSupersedeOldSummary =
      dm_json_bool(pstRoot, "/params/arguments/supersede_old_summary", DM_FALSE);
  bf_str_copy(pstR->acStateFile, sizeof(pstR->acStateFile),
              dm_json_str(pstRoot, "/params/arguments/state_file", ""));
  bf_str_copy(pstR->acHandoffFile, sizeof(pstR->acHandoffFile),
              dm_json_str(pstRoot, "/params/arguments/handoff_file", ""));
  bf_str_copy(pstR->acWorkDir, sizeof(pstR->acWorkDir),
              dm_json_str(pstRoot, "/params/arguments/work_dir", ""));

  for (u32I = 0u; u32I <= BF_CHAT_REDLINE_MAX_ITEMS; u32I++)
  {
    char acPtr[48];
    const char *pcItem = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/params/arguments/redlines/%u", (unsigned)u32I);
    pcItem = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcItem)
    {
      break;
    }
    if (u32I >= BF_CHAT_REDLINE_MAX_ITEMS)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, DM_RANGE,
                            "redlines exceeds max 16 items");
      dm_free_tag(pstR);
      return;
    }
    bf_str_copy(pstR->aacItems[pstR->u32ItemCount], sizeof(pstR->aacItems[pstR->u32ItemCount]),
                pcItem);
    pstR->u32ItemCount++;
  }
  if ((0u == pstR->u32ItemCount) &&
      ((NULL == pstCtx->pcRawBody) || (NULL == strstr(pstCtx->pcRawBody, "\"redlines\""))))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "redlines array is required");
    dm_free_tag(pstR);
    return;
  }
  bf_mcp__redline_resolve_and_run(pstCtx, pstR);
}

void bf_mcp__chat_redline_get(dm_in const bf_mcp_call_ctx_st *pstCtx,
                              dm_in const dm_json_val_t *pstRoot)
{
  bf_mcp_redline_ctx_st *pstR = NULL;

  if (pstCtx->i64BotID <= 0)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "invalid bot_id");
    return;
  }
  pstR = (bf_mcp_redline_ctx_st *)dm_calloc_tag(1u, sizeof(*pstR), BF_MEM_TAG_HTTP);
  if (NULL == pstR)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstR->u64ConnID = pstCtx->u64ConnID;
  pstR->i64ProjID = pstCtx->i64ProjID;
  pstR->i64BotID = pstCtx->i64BotID;
  pstR->i64ConvID = dm_json_int(pstRoot, "/params/arguments/conv_id", 0);
  pstR->u64StartMonoMs = pstCtx->u64StartMonoMs;
  bf_str_copy(pstR->acRpcIDRaw, sizeof(pstR->acRpcIDRaw), pstCtx->acRpcIDRaw);
  pstR->bIsSet = DM_FALSE;
  bf_mcp__redline_resolve_and_run(pstCtx, pstR);
}
