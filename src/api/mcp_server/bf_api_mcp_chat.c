/**
 ******************************************************************************
 * @file    bf_api_mcp_chat.c
 * @brief   BF-491 / BF-571 L4 MCP 多 Bot 协作对话工具实现：
 *          - botflow_chat_list_convs：返回含 bot_id/name/role_name 的 members 数组、
 *            member_bot_ids、is_member，非管理 Bot 严格仅见自身成员会话；
 *          - botflow_chat_send：支持 conv_id 直发或 target_bot_id 自动 find-or-create
 *            同项目双 Bot 的 dm_bot 单聊（严禁跨项目越权）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.mcp.chat"

#include "bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_wake_dedup.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_svc_push.h"

#include <stdio.h>
#include <string.h>

typedef struct bf_mcp_bot_brief
{
  int64 i64ID;
  char acName[BF_CHAT_NAME_CAP];
  char acRole[BF_CHAT_NAME_CAP];
} bf_mcp_bot_brief_st;

typedef struct bf_mcp_conv_list_ctx
{
  dm_conn_id_t u64ConnID;
  int64 i64ProjID;
  int64 i64BotID;
  bool_t bIsManager;
  bool_t bIncludeRetired;
  uint64 u64StartMonoMs;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  bf_mcp_bot_brief_st *pastBots;
  uint32 u32BotCount;
} bf_mcp_conv_list_ctx_st;

typedef struct bf_mcp_chat_send_ctx
{
  dm_conn_id_t u64ConnID;
  int64 i64BotID;
  int64 i64ConvID;
  int64 i64PeerBotID;
  bool_t bRoutedDmBot;
  bool_t bWakeDefaultedOff;
  bool_t bTriggerWake;
  bool_t bUseDefaultDmBotNoWake;
  uint32 u32ChainDepth;
  uint32 u32ChainCount;
  uint64 u64StartMonoMs;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  char *pcSendText;
  bf_mcp_attach_ingested_st *pstAttach;
} bf_mcp_chat_send_ctx_st;

typedef struct bf_mcp_target_dm_ctx
{
  dm_conn_id_t u64ConnID;
  int64 i64ProjID;
  int64 i64SelfBotID;
  int64 i64PeerBotID;
  bool_t bSelfIsManager;
  uint64 u64StartMonoMs;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  char *pcSendText;
  bool_t bTriggerWake;
  bool_t bUseDefaultDmBotNoWake;
  bool_t bWakeDefaultedOff;
  uint32 u32ChainDepth;
  uint32 u32ChainCount;
  bf_mcp_attach_req_item_st astAttachItems[BF_MCP_ATTACH_MAX_ITEMS];
  uint32 u32AttachCount;
} bf_mcp_target_dm_ctx_st;

static bool_t bf_mcp__chat_is_manager_bot(dm_in int64 i64ProjID, dm_in int64 i64BotID)
{
  return bf_mcp__is_director_bot(i64ProjID, i64BotID);
}

/* ========================================================================== */
/* 1. botflow_chat_list_convs（含 members / member_bot_ids / 权限过滤）         */
/* ========================================================================== */

static bool_t bf_mcp__conv_has_member(dm_in const bf_chat_conv_st *pstC, dm_in int64 i64BotID)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < pstC->u32MemberCount; u32I++)
  {
    if (pstC->ai64MemberBotIDs[u32I] == i64BotID)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static const bf_mcp_bot_brief_st *bf_mcp__find_bot_brief(dm_in const bf_mcp_bot_brief_st *pastBots,
                                                         dm_in uint32 u32Count,
                                                         dm_in int64 i64BotID)
{
  uint32 u32I = 0u;

  if (NULL == pastBots)
  {
    return NULL;
  }
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    if (pastBots[u32I].i64ID == i64BotID)
    {
      return &pastBots[u32I];
    }
  }
  return NULL;
}

static const bf_chat_conv_member_info_st *
bf_mcp__find_conv_member_info(dm_in const bf_chat_conv_st *pstC, dm_in int64 i64BotID)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < pstC->u32MemberInfoCount; u32I++)
  {
    if (pstC->astMembers[u32I].i64BotID == i64BotID)
    {
      return &pstC->astMembers[u32I];
    }
  }
  return NULL;
}

static int bf_mcp__append_conv_members(dm_io char **ppcBuf, dm_io size_t *puLen,
                                       dm_io size_t *puCap, dm_in const bf_chat_conv_st *pstC,
                                       dm_in const bf_mcp_bot_brief_st *pastBots,
                                       dm_in uint32 u32BotCnt, dm_in int64 i64QueryProjID)
{
  uint32 u32M = 0u;
  int iRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"member_bot_ids\":[");

  for (u32M = 0u; (DM_OK == iRc) && (u32M < pstC->u32MemberCount); u32M++)
  {
    char acNum[32];
    (void)snprintf(acNum, sizeof(acNum), "%s%lld", (u32M > 0u) ? "," : "",
                   (long long)pstC->ai64MemberBotIDs[u32M]);
    iRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, acNum);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, "],\"members\":[");
  }
  for (u32M = 0u; (DM_OK == iRc) && (u32M < pstC->u32MemberCount); u32M++)
  {
    int64 i64MemID = pstC->ai64MemberBotIDs[u32M];
    const bf_chat_conv_member_info_st *pstMi = bf_mcp__find_conv_member_info(pstC, i64MemID);
    const bf_mcp_bot_brief_st *pstB =
        (NULL == pstMi) ? bf_mcp__find_bot_brief(pastBots, u32BotCnt, i64MemID) : NULL;
    const char *pcName = (NULL != pstMi) ? pstMi->acName : ((NULL != pstB) ? pstB->acName : "");
    const char *pcRole = (NULL != pstMi) ? pstMi->acRoleName : ((NULL != pstB) ? pstB->acRole : "");
    const char *pcProj = (NULL != pstMi) ? pstMi->acProjName : "";
    int64 i64MemProjID = (NULL != pstMi) ? pstMi->i64ProjID : i64QueryProjID;
    bool_t bMemCross = (NULL != pstMi) ? pstMi->bCrossProject : DM_FALSE;
    char acHead[96];
    char acTail[96];

    (void)snprintf(acHead, sizeof(acHead), "%s{\"bot_id\":%lld,\"name\":", (u32M > 0u) ? "," : "",
                   (long long)i64MemID);
    iRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, acHead);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pcName);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"role_name\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pcRole);
    if (DM_OK == iRc)
    {
      (void)snprintf(acTail, sizeof(acTail),
                     ",\"proj_id\":%lld,\"proj_name\":", (long long)i64MemProjID);
      iRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, acTail);
    }
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pcProj);
    if (DM_OK == iRc)
    {
      (void)snprintf(acTail, sizeof(acTail), ",\"cross_project\":%s}",
                     (DM_TRUE == bMemCross) ? "true" : "false");
      iRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, acTail);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, "]");
  }
  return iRc;
}

static void bf_mcp__conv_list_ctx_free(dm_io bf_mcp_conv_list_ctx_st *pstL)
{
  if (NULL == pstL)
  {
    return;
  }
  if (NULL != pstL->pastBots)
  {
    dm_free_tag(pstL->pastBots);
  }
  dm_free_tag(pstL);
}

static void bf_mcp__on_list_convs_done(dm_in int iRc, dm_in const bf_chat_conv_st *pastConvs,
                                       dm_in uint32 u32Count, dm_io void *pvUser)
{
  bf_mcp_conv_list_ctx_st *pstL = (bf_mcp_conv_list_ctx_st *)pvUser;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint32 u32I = 0u;
  uint32 u32Emit = 0u;

  if (NULL == pstL)
  {
    return;
  }
  bf_mcp__set_active_dfx(pstL->i64BotID, "tools/call", "botflow_chat_list_convs",
                         pstL->u64StartMonoMs);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstL->u64ConnID, bf_mcp__http_status_for_err(iRc), pstL->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    bf_mcp__clear_active_dfx();
    bf_mcp__conv_list_ctx_free(pstL);
    return;
  }

  iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"convs\":[");
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Count) && (NULL != pastConvs); u32I++)
  {
    const bf_chat_conv_st *pstC = &pastConvs[u32I];
    bool_t bIsMember = bf_mcp__conv_has_member(pstC, pstL->i64BotID);
    char acPart[192];

    if ((DM_TRUE != pstL->bIsManager) && (DM_TRUE != bIsMember))
    {
      continue;
    }
    if (u32Emit > 0u)
    {
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    }
    if (DM_OK == iRc)
    {
      (void)snprintf(acPart, sizeof(acPart), "{\"id\":%lld,\"conv_uid\":", (long long)pstC->i64ID);
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acPart);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstC->acConvUID);
    }
    if (DM_OK == iRc)
    {
      (void)snprintf(acPart, sizeof(acPart),
                     ",\"kind\":\"%s\",\"is_member\":%s,\"cross_project\":%s,\"title\":",
                     pstC->acKind, (DM_TRUE == bIsMember) ? "true" : "false",
                     (DM_TRUE == pstC->bCrossProject) ? "true" : "false");
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acPart);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstC->acTitle);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__append_conv_members(&pcBuf, &uLen, &uCap, pstC, pstL->pastBots,
                                        pstL->u32BotCount, pstL->i64ProjID);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
    }
    u32Emit++;
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]}");
  }
  if ((DM_OK == iRc) && (NULL != pcBuf))
  {
    bf_mcp__reply_tool_ok(pstL->u64ConnID, pstL->acRpcIDRaw, pcBuf);
    bf_mcp__log_tool_done(pstL->i64BotID, 0, "botflow_chat_list_convs", pstL->u64StartMonoMs,
                          DM_FALSE);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstL->u64ConnID, 500, pstL->acRpcIDRaw, DM_ALLOC, "out of memory");
  }
  dm_free_tag(pcBuf);
  bf_mcp__clear_active_dfx();
  bf_mcp__conv_list_ctx_free(pstL);
}

static void bf_mcp__on_list_convs_bots(dm_in int iRc, dm_in const bf_chat_bot_st *pastBots,
                                       dm_in uint32 u32Count, dm_io void *pvUser)
{
  bf_mcp_conv_list_ctx_st *pstL = (bf_mcp_conv_list_ctx_st *)pvUser;
  uint32 u32I = 0u;

  if (NULL == pstL)
  {
    return;
  }
  if ((DM_OK == iRc) && (NULL != pastBots) && (u32Count > 0u))
  {
    pstL->pastBots = (bf_mcp_bot_brief_st *)dm_calloc_tag(u32Count, sizeof(bf_mcp_bot_brief_st),
                                                          BF_MEM_TAG_HTTP);
    if (NULL != pstL->pastBots)
    {
      for (u32I = 0u; u32I < u32Count; u32I++)
      {
        pstL->pastBots[u32I].i64ID = pastBots[u32I].i64ID;
        bf_str_copy(pstL->pastBots[u32I].acName, sizeof(pstL->pastBots[u32I].acName),
                    pastBots[u32I].acName);
        bf_str_copy(pstL->pastBots[u32I].acRole, sizeof(pstL->pastBots[u32I].acRole),
                    pastBots[u32I].acRole);
      }
      pstL->u32BotCount = u32Count;
    }
  }
  iRc = bf_chat_conv_list_ex(pstL->i64ProjID, DM_FALSE, pstL->bIncludeRetired,
                             bf_mcp__on_list_convs_done, pstL);
  if (DM_OK != iRc)
  {
    bf_mcp__set_active_dfx(pstL->i64BotID, "tools/call", "botflow_chat_list_convs",
                           pstL->u64StartMonoMs);
    bf_mcp__reply_rpc_err(pstL->u64ConnID, bf_mcp__http_status_for_err(iRc), pstL->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    bf_mcp__clear_active_dfx();
    bf_mcp__conv_list_ctx_free(pstL);
  }
}

static void bf_mcp__tool_chat_list_convs(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                         dm_in const dm_json_val_t *pstRoot)
{
  bf_mcp_conv_list_ctx_st *pstL =
      (bf_mcp_conv_list_ctx_st *)dm_calloc_tag(1u, sizeof(*pstL), BF_MEM_TAG_HTTP);
  int iRc = DM_OK;

  if (NULL == pstL)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstL->u64ConnID = pstCtx->u64ConnID;
  pstL->i64ProjID = pstCtx->i64ProjID;
  pstL->i64BotID = pstCtx->i64BotID;
  pstL->bIsManager = bf_mcp_tier_at_least(pstCtx, BF_MCP_TIER_FOREMAN);
  pstL->bIncludeRetired = dm_json_bool(pstRoot, "/params/arguments/include_retired", DM_FALSE);
  pstL->u64StartMonoMs = pstCtx->u64StartMonoMs;
  bf_str_copy(pstL->acRpcIDRaw, sizeof(pstL->acRpcIDRaw), pstCtx->acRpcIDRaw);

  iRc = bf_chat_bot_list(pstCtx->i64ProjID, DM_TRUE, bf_mcp__on_list_convs_bots, pstL);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    bf_mcp__conv_list_ctx_free(pstL);
  }
}

/* ========================================================================== */
/* 2. botflow_chat_send（BF-563: conv_id 直发 或 target_bot_id 直达 dm_human） */
/* ========================================================================== */

static void bf_mcp__chat_send_ctx_free(dm_io bf_mcp_chat_send_ctx_st *pstS)
{
  if (NULL == pstS)
    return;
  dm_free_tag(pstS->pcSendText);
  bf_mcp__chat_attach_ingested_free(pstS->pstAttach);
  dm_free_tag(pstS);
}

static void bf_mcp__on_chat_send_done(dm_in int iRc, dm_in const bf_chat_wake_res_st *pstRes,
                                      dm_io void *pvUser)
{
  bf_mcp_chat_send_ctx_st *pstS = (bf_mcp_chat_send_ctx_st *)pvUser;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint32 u32W = 0u;

  if (NULL == pstS)
  {
    return;
  }
  bf_mcp__chat_attach_finalize_pins(pstS->pstAttach, iRc);
  bf_mcp__set_active_dfx(pstS->i64BotID, "tools/call", "botflow_chat_send", pstS->u64StartMonoMs);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstS->u64ConnID, bf_mcp__http_status_for_err(iRc), pstS->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
  }
  else if (NULL != pstRes)
  {
    char acPart[512];
    char acDedupReason[BF_CHAT_DEDUP_REASON_CAP] = "";
    bool_t bDedupCoalesced =
        bf_chat_wake_dedup_consume_reason(pstRes->i64MsgID, acDedupReason, sizeof(acDedupReason));
    bf_push_presence_st stPres;
    bool_t bHasPeerPres = DM_FALSE;
    const char *pcPeerState = "IDLE";
    const char *pcWarn = NULL;

    memset(&stPres, 0, sizeof(stPres));
    if (pstS->i64PeerBotID > 0)
    {
      bHasPeerPres = DM_TRUE;
      if (DM_OK == push_presence_get(pstS->i64PeerBotID, &stPres))
        pcPeerState = push_presence_state_name(stPres.eState);
      else
        stPres.eState = BF_BOT_ST_IDLE;
    }
    for (u32W = 0u; (pstS->i64ConvID > 0) && (u32W < pstRes->u32WokenCount); u32W++)
    {
      (void)bf_chat_wake_dispatch_queued(pstS->i64ConvID, pstRes->ai64WokenBotIDs[u32W], NULL,
                                         NULL);
    }
    (void)snprintf(acPart, sizeof(acPart),
                   "{\"ok\":true,\"msg_id\":%lld,\"conv_id\":%lld,\"conv_seq\":%lld,"
                   "%s\"woken\":%s,\"woken_count\":%u,\"woken_bot_ids\":[",
                   (long long)pstRes->i64MsgID, (long long)pstS->i64ConvID,
                   (long long)pstRes->i64ConvSeq,
                   (DM_TRUE == pstS->bRoutedDmBot) ? "\"routed_kind\":\"dm_bot\"," : "",
                   (pstRes->u32WokenCount > 0u) ? "true" : "false", pstRes->u32WokenCount);
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acPart);
    for (u32W = 0u; (DM_OK == iRc) && (u32W < pstRes->u32WokenCount); u32W++)
    {
      char acNum[32];
      (void)snprintf(acNum, sizeof(acNum), "%s%lld", (u32W > 0u) ? "," : "",
                     (long long)pstRes->ai64WokenBotIDs[u32W]);
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acNum);
    }
    if (DM_OK == iRc)
    {
      if ((DM_TRUE == bHasPeerPres) && (BF_BOT_ST_ERROR == stPres.eState))
      {
        pcWarn = "peer_in_error_state";
      }
      else if ((0u == pstRes->u32WokenCount) && (DM_FALSE == pstRes->bSuppressedByMarker) &&
               (DM_FALSE == pstRes->bPingPongLimited) && (DM_FALSE == bDedupCoalesced) &&
               (DM_TRUE == pstS->bWakeDefaultedOff))
      {
        pcWarn = "target_not_woken_pass_wake_true";
      }
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]");
    }
    if ((DM_OK == iRc) && (DM_TRUE == bHasPeerPres))
    {
      (void)snprintf(acPart, sizeof(acPart), ",\"peer_presence_state\":\"%s\"", pcPeerState);
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acPart);
    }
    if (DM_OK == iRc)
    {
      (void)snprintf(acPart, sizeof(acPart), ",\"suppressed_by_marker\":%s,\"pingpong_limited\":%s",
                     (DM_TRUE == pstRes->bSuppressedByMarker) ? "true" : "false",
                     (DM_TRUE == pstRes->bPingPongLimited) ? "true" : "false");
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acPart);
    }
    if ((DM_OK == iRc) && (DM_TRUE == bDedupCoalesced))
    {
      (void)snprintf(acPart, sizeof(acPart), ",\"dedup_coalesced\":true,\"dedup_reason\":\"%s\"",
                     acDedupReason);
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acPart);
    }
    if ((DM_OK == iRc) && (NULL != pcWarn))
    {
      (void)snprintf(acPart, sizeof(acPart), ",\"wake_warning\":\"%s\"", pcWarn);
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acPart);
    }
    if ((DM_OK == iRc) && (NULL != pstS->pstAttach) && (NULL != pstS->pstAttach->pcReceiptJson))
    {
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"attachments\":");
      if (DM_OK == iRc)
        iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, pstS->pstAttach->pcReceiptJson);
    }
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
    if ((DM_OK == iRc) && (NULL != pcBuf))
    {
      bf_mcp__reply_tool_ok(pstS->u64ConnID, pstS->acRpcIDRaw, pcBuf);
      bf_mcp__log_tool_done(pstS->i64BotID, pstS->i64ConvID, "botflow_chat_send",
                            pstS->u64StartMonoMs, DM_TRUE);
    }
    else
    {
      bf_mcp__reply_rpc_err(pstS->u64ConnID, 500, pstS->acRpcIDRaw, DM_ALLOC, "out of memory");
    }
    dm_free_tag(pcBuf);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstS->u64ConnID, 500, pstS->acRpcIDRaw, DM_FAILD, "empty result");
  }
  bf_mcp__clear_active_dfx();
  bf_mcp__chat_send_ctx_free(pstS);
}

static void bf_mcp__chat_send_dispatch_now(dm_io bf_mcp_chat_send_ctx_st *pstS)
{
  bf_chat_wake_req_st stReq;
  int iRc = DM_OK;
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64ConvID = pstS->i64ConvID;
  stReq.i64SenderBotID = pstS->i64BotID;
  stReq.pcSenderType = "bot";
  stReq.pcBodyText = (NULL != pstS->pcSendText) ? pstS->pcSendText : "";
  stReq.pcAttachmentsJson = (NULL != pstS->pstAttach) ? pstS->pstAttach->pcAttachmentsJson : NULL;
  stReq.bTriggerWake = pstS->bTriggerWake;
  stReq.bUseDefaultDmBotNoWake = pstS->bUseDefaultDmBotNoWake;
  stReq.u32CurChainDepth = pstS->u32ChainDepth;
  stReq.u32CurChainCount = pstS->u32ChainCount;

  iRc = bf_chat_bot_send_and_wake(&stReq, bf_mcp__on_chat_send_done, pstS);
  if (DM_OK != iRc)
  {
    bf_mcp__chat_attach_finalize_pins(pstS->pstAttach, iRc);
    bf_mcp__set_active_dfx(pstS->i64BotID, "tools/call", "botflow_chat_send", pstS->u64StartMonoMs);
    bf_mcp__reply_rpc_err(pstS->u64ConnID, bf_mcp__http_status_for_err(iRc), pstS->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    bf_mcp__clear_active_dfx();
    bf_mcp__chat_send_ctx_free(pstS);
  }
}

static void bf_mcp__on_chat_attach_ingested(dm_in int iRc, dm_in const char *pcErrMsg,
                                            dm_io bf_mcp_attach_ingested_st *pstIngested,
                                            dm_io void *pvUser)
{
  bf_mcp_chat_send_ctx_st *pstS = (bf_mcp_chat_send_ctx_st *)pvUser;
  if (NULL == pstS)
  {
    bf_mcp__chat_attach_ingested_free(pstIngested);
    return;
  }
  if (DM_OK != iRc)
  {
    int iHttp = (BF_TOOL_E_PATH_ESCAPE == iRc) ? 403 : bf_mcp__http_status_for_err(iRc);
    bf_mcp__chat_attach_ingested_free(pstIngested);
    bf_mcp__set_active_dfx(pstS->i64BotID, "tools/call", "botflow_chat_send", pstS->u64StartMonoMs);
    bf_mcp__reply_rpc_err(pstS->u64ConnID, iHttp, pstS->acRpcIDRaw, iRc,
                          (NULL != pcErrMsg) ? pcErrMsg : bf_errno_name(iRc));
    bf_mcp__clear_active_dfx();
    bf_mcp__chat_send_ctx_free(pstS);
    return;
  }
  pstS->pstAttach = pstIngested;
  bf_mcp__chat_send_dispatch_now(pstS);
}

static void bf_mcp__target_dm_free(dm_io bf_mcp_target_dm_ctx_st *pstD)
{
  if (NULL == pstD)
    return;
  if (NULL != pstD->pcSendText)
    dm_free_tag(pstD->pcSendText);
  dm_free_tag(pstD);
}

static void bf_mcp__on_target_dm_found(dm_in int iRc, dm_in int64 i64ConvID,
                                       dm_in const char *pcUid, dm_io void *pvUser)
{
  bf_mcp_target_dm_ctx_st *pstD = (bf_mcp_target_dm_ctx_st *)pvUser;
  bf_mcp_chat_send_ctx_st *pstS = NULL;

  (void)pcUid;
  if (NULL == pstD)
    return;
  if ((DM_OK != iRc) || (i64ConvID <= 0))
  {
    int iCode = (DM_OK != iRc) ? iRc : DM_NOT_FOUND;
    bf_mcp__set_active_dfx(pstD->i64SelfBotID, "tools/call", "botflow_chat_send",
                           pstD->u64StartMonoMs);
    bf_mcp__reply_rpc_err(pstD->u64ConnID, bf_mcp__http_status_for_err(iCode), pstD->acRpcIDRaw,
                          iCode, "target bot dm_bot conversation not found");
    bf_mcp__clear_active_dfx();
    bf_mcp__target_dm_free(pstD);
    return;
  }

  pstS = (bf_mcp_chat_send_ctx_st *)dm_calloc_tag(1u, sizeof(*pstS), BF_MEM_TAG_HTTP);
  if (NULL == pstS)
  {
    bf_mcp__set_active_dfx(pstD->i64SelfBotID, "tools/call", "botflow_chat_send",
                           pstD->u64StartMonoMs);
    bf_mcp__reply_rpc_err(pstD->u64ConnID, 500, pstD->acRpcIDRaw, DM_ALLOC, "out of memory");
    bf_mcp__clear_active_dfx();
    bf_mcp__target_dm_free(pstD);
    return;
  }
  pstS->u64ConnID = pstD->u64ConnID;
  pstS->i64BotID = pstD->i64SelfBotID;
  pstS->i64ConvID = i64ConvID;
  pstS->i64PeerBotID = pstD->i64PeerBotID;
  pstS->bRoutedDmBot = DM_TRUE;
  pstS->bWakeDefaultedOff = pstD->bWakeDefaultedOff;
  pstS->bTriggerWake = pstD->bTriggerWake;
  pstS->bUseDefaultDmBotNoWake = pstD->bUseDefaultDmBotNoWake;
  pstS->u32ChainDepth = pstD->u32ChainDepth;
  pstS->u32ChainCount = pstD->u32ChainCount;
  pstS->u64StartMonoMs = pstD->u64StartMonoMs;
  bf_str_copy(pstS->acRpcIDRaw, sizeof(pstS->acRpcIDRaw), pstD->acRpcIDRaw);
  pstS->pcSendText = pstD->pcSendText;
  pstD->pcSendText = NULL;

  if (pstD->u32AttachCount > 0u)
  {
    iRc = bf_mcp__chat_attach_ingest_async(pstD->i64ProjID, pstD->i64SelfBotID, i64ConvID, DM_FALSE,
                                           pstD->astAttachItems, pstD->u32AttachCount,
                                           bf_mcp__on_chat_attach_ingested, pstS);
    if (DM_OK != iRc)
    {
      bf_mcp__set_active_dfx(pstD->i64SelfBotID, "tools/call", "botflow_chat_send",
                             pstD->u64StartMonoMs);
      bf_mcp__reply_rpc_err(pstD->u64ConnID, bf_mcp__http_status_for_err(iRc), pstD->acRpcIDRaw,
                            iRc, bf_errno_name(iRc));
      bf_mcp__clear_active_dfx();
      bf_mcp__chat_send_ctx_free(pstS);
    }
    bf_mcp__target_dm_free(pstD);
    return;
  }

  bf_mcp__chat_send_dispatch_now(pstS);
  bf_mcp__target_dm_free(pstD);
}

static void bf_mcp__on_target_dm_peer_bot(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot,
                                          dm_io void *pvUser)
{
  bf_mcp_target_dm_ctx_st *pstD = (bf_mcp_target_dm_ctx_st *)pvUser;

  if (NULL == pstD)
    return;
  if ((DM_OK != iRc) || (NULL == pstBot))
  {
    int iCode = (DM_OK != iRc) ? iRc : DM_NOT_FOUND;
    bf_mcp__set_active_dfx(pstD->i64SelfBotID, "tools/call", "botflow_chat_send",
                           pstD->u64StartMonoMs);
    bf_mcp__reply_rpc_err(pstD->u64ConnID, bf_mcp__http_status_for_err(iCode), pstD->acRpcIDRaw,
                          iCode, "target bot not found");
    bf_mcp__clear_active_dfx();
    bf_mcp__target_dm_free(pstD);
    return;
  }
  /* 跨项目边界：仅允许项目主控与跨项目主控互通，非主控普通 Bot 严拦 403 */
  if (pstBot->i64ProjID != pstD->i64ProjID)
  {
    bool_t bPeerMgr = bf_mcp__chat_is_manager_bot(pstBot->i64ProjID, pstBot->i64ID);
    if ((DM_TRUE != pstD->bSelfIsManager) || (DM_TRUE != bPeerMgr))
    {
      bf_mcp__set_active_dfx(pstD->i64SelfBotID, "tools/call", "botflow_chat_send",
                             pstD->u64StartMonoMs);
      bf_mcp__reply_rpc_err(pstD->u64ConnID, 403, pstD->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                            "cannot message bot across projects");
      bf_mcp__clear_active_dfx();
      bf_mcp__target_dm_free(pstD);
      return;
    }
  }
  iRc = bf_chat_conv_ensure_dm_bot(pstD->i64ProjID, pstD->i64SelfBotID, pstD->i64PeerBotID,
                                   bf_mcp__on_target_dm_found, pstD);
  if (DM_OK != iRc)
  {
    bf_mcp__set_active_dfx(pstD->i64SelfBotID, "tools/call", "botflow_chat_send",
                           pstD->u64StartMonoMs);
    bf_mcp__reply_rpc_err(pstD->u64ConnID, bf_mcp__http_status_for_err(iRc), pstD->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    bf_mcp__clear_active_dfx();
    bf_mcp__target_dm_free(pstD);
  }
}

static void bf_mcp__resolve_chat_send_wake(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                           dm_in const dm_json_val_t *pstRoot,
                                           dm_out bool_t *pbTriggerWakeOut,
                                           dm_out bool_t *pbUseDefaultDmBotNoWakeOut,
                                           dm_out bool_t *pbExplicitWakeOut)
{
  bool_t bWT = dm_json_bool(pstRoot, "/params/arguments/wake", DM_TRUE);
  bool_t bWF = dm_json_bool(pstRoot, "/params/arguments/wake", DM_FALSE);
  bool_t bTT = dm_json_bool(pstRoot, "/params/arguments/trigger_wake", DM_TRUE);
  bool_t bTF = dm_json_bool(pstRoot, "/params/arguments/trigger_wake", DM_FALSE);

  if (bWT == bWF)
  {
    *pbTriggerWakeOut = bWT;
    *pbUseDefaultDmBotNoWakeOut = DM_FALSE;
    *pbExplicitWakeOut = DM_TRUE;
    return;
  }
  if (bTT == bTF)
  {
    *pbTriggerWakeOut = bTT;
    *pbUseDefaultDmBotNoWakeOut = DM_FALSE;
    *pbExplicitWakeOut = DM_TRUE;
    return;
  }
  *pbExplicitWakeOut = DM_FALSE;
  *pbTriggerWakeOut = DM_TRUE;
  /* BF-647: Director/Foreman defaults wake=true on dm_bot; Worker defaults dm_bot no-wake */
  *pbUseDefaultDmBotNoWakeOut =
      (DM_TRUE == bf_mcp_tier_at_least(pstCtx, BF_MCP_TIER_FOREMAN)) ? DM_FALSE : DM_TRUE;
}

static void bf_mcp__target_dm_send_start(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                         dm_in int64 i64PeerID, dm_in const dm_json_val_t *pstRoot,
                                         dm_in const char *pcText,
                                         dm_in const bf_mcp_attach_req_item_st *pastAttach,
                                         dm_in uint32 u32AttachCnt)
{
  bf_mcp_target_dm_ctx_st *pstD =
      (bf_mcp_target_dm_ctx_st *)dm_calloc_tag(1u, sizeof(*pstD), BF_MEM_TAG_HTTP);
  bool_t bExplicitWake = DM_FALSE;
  size_t uLen = 0u;
  int iRc = DM_OK;

  if (NULL == pstD)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstD->u64ConnID = pstCtx->u64ConnID;
  pstD->i64ProjID = pstCtx->i64ProjID;
  pstD->i64SelfBotID = pstCtx->i64BotID;
  pstD->i64PeerBotID = i64PeerID;
  pstD->bSelfIsManager = bf_mcp_tier_at_least(pstCtx, BF_MCP_TIER_DIRECTOR);
  pstD->u64StartMonoMs = pstCtx->u64StartMonoMs;
  bf_str_copy(pstD->acRpcIDRaw, sizeof(pstD->acRpcIDRaw), pstCtx->acRpcIDRaw);

  uLen = strlen(pcText);
  pstD->pcSendText = (char *)dm_malloc_tag(uLen + 1u, BF_MEM_TAG_HTTP);
  if (NULL == pstD->pcSendText)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    bf_mcp__target_dm_free(pstD);
    return;
  }
  memcpy(pstD->pcSendText, pcText, uLen + 1u);
  if ((NULL != pastAttach) && (u32AttachCnt > 0u))
  {
    pstD->u32AttachCount =
        (u32AttachCnt > BF_MCP_ATTACH_MAX_ITEMS) ? BF_MCP_ATTACH_MAX_ITEMS : u32AttachCnt;
    memcpy(pstD->astAttachItems, pastAttach,
           sizeof(bf_mcp_attach_req_item_st) * pstD->u32AttachCount);
  }
  bf_mcp__resolve_chat_send_wake(pstCtx, pstRoot, &pstD->bTriggerWake,
                                 &pstD->bUseDefaultDmBotNoWake, &bExplicitWake);
  pstD->bWakeDefaultedOff =
      ((DM_TRUE == pstD->bUseDefaultDmBotNoWake) && (DM_FALSE == bExplicitWake)) ? DM_TRUE
                                                                                 : DM_FALSE;
  pstD->u32ChainDepth = (uint32)dm_json_u64(pstRoot, "/params/arguments/chain_depth", 0u);
  pstD->u32ChainCount = (uint32)dm_json_u64(pstRoot, "/params/arguments/chain_count", 0u);

  iRc = bf_chat_bot_get(i64PeerID, bf_mcp__on_target_dm_peer_bot, pstD);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    bf_mcp__target_dm_free(pstD);
  }
}

static void bf_mcp__tool_chat_send(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                   dm_in const dm_json_val_t *pstRoot)
{
  bf_mcp_attach_req_item_st astAttach[BF_MCP_ATTACH_MAX_ITEMS];
  uint32 u32AttachCnt = 0u;
  const char *pcAttachErr = NULL;
  bf_mcp_chat_send_ctx_st *pstS = NULL;
  const char *pcText = dm_json_str(pstRoot, "/params/arguments/text", NULL);
  int64 i64ConvID = dm_json_int(pstRoot, "/params/arguments/conv_id", 0);
  int64 i64PeerID = dm_json_int(pstRoot, "/params/arguments/target_bot_id", 0);
  size_t uTextLen = 0u;
  int iRc = DM_OK;

  if (NULL == pcText)
  {
    pcText = dm_json_str(pstRoot, "/params/arguments/body_text", NULL);
  }
  if (i64PeerID <= 0)
  {
    i64PeerID = dm_json_int(pstRoot, "/params/arguments/peer_bot_id", 0);
  }
  iRc = bf_mcp__chat_attach_parse(pstRoot, astAttach, &u32AttachCnt, &pcAttachErr);
  if (DM_OK != iRc)
  {
    int iHttp = (BF_TOOL_E_PATH_ESCAPE == iRc) ? 403 : 400;
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, iHttp, pstCtx->acRpcIDRaw, iRc,
                          (NULL != pcAttachErr) ? pcAttachErr : bf_errno_name(iRc));
    return;
  }
  if (NULL == pcText)
    pcText = "";
  if (('\0' == pcText[0]) && (0u == u32AttachCnt))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing text");
    return;
  }
  if (('\0' != pcText[0]) &&
      (DM_TRUE != bf_mcp__check_text_limit(pstCtx, "text", pcText, BF_MCP_CHAT_SEND_MAX_BYTES)))
  {
    return;
  }
  if (i64ConvID <= 0)
  {
    if ((i64PeerID <= 0) || (i64PeerID == pstCtx->i64BotID))
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                            "missing conv_id or valid target_bot_id");
      return;
    }
    bf_mcp__target_dm_send_start(pstCtx, i64PeerID, pstRoot, pcText, astAttach, u32AttachCnt);
    return;
  }

  pstS = (bf_mcp_chat_send_ctx_st *)dm_calloc_tag(1u, sizeof(*pstS), BF_MEM_TAG_HTTP);
  if (NULL == pstS)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstS->u64ConnID = pstCtx->u64ConnID;
  pstS->i64BotID = pstCtx->i64BotID;
  pstS->i64ConvID = i64ConvID;
  pstS->i64PeerBotID = (i64PeerID > 0) ? i64PeerID : 0;
  pstS->u64StartMonoMs = pstCtx->u64StartMonoMs;
  bf_str_copy(pstS->acRpcIDRaw, sizeof(pstS->acRpcIDRaw), pstCtx->acRpcIDRaw);

  uTextLen = strlen(pcText);
  pstS->pcSendText = (char *)dm_malloc_tag(uTextLen + 1u, BF_MEM_TAG_HTTP);
  if (NULL == pstS->pcSendText)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    bf_mcp__chat_send_ctx_free(pstS);
    return;
  }
  memcpy(pstS->pcSendText, pcText, uTextLen + 1u);
  {
    bool_t bExplicitWake = DM_FALSE;
    bf_mcp__resolve_chat_send_wake(pstCtx, pstRoot, &pstS->bTriggerWake,
                                   &pstS->bUseDefaultDmBotNoWake, &bExplicitWake);
    pstS->bWakeDefaultedOff =
        ((DM_TRUE == pstS->bUseDefaultDmBotNoWake) && (DM_FALSE == bExplicitWake)) ? DM_TRUE
                                                                                   : DM_FALSE;
  }
  pstS->u32ChainDepth = (uint32)dm_json_u64(pstRoot, "/params/arguments/chain_depth", 0u);
  pstS->u32ChainCount = (uint32)dm_json_u64(pstRoot, "/params/arguments/chain_count", 0u);

  if (u32AttachCnt > 0u)
  {
    iRc = bf_mcp__chat_attach_ingest_async(pstCtx->i64ProjID, pstCtx->i64BotID, i64ConvID, DM_TRUE,
                                           astAttach, u32AttachCnt, bf_mcp__on_chat_attach_ingested,
                                           pstS);
    if (DM_OK != iRc)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                            iRc, bf_errno_name(iRc));
      bf_mcp__chat_send_ctx_free(pstS);
    }
    return;
  }
  bf_mcp__chat_send_dispatch_now(pstS);
}

bool_t bf_mcp__dispatch_chat_collab(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                    dm_in const char *pcToolName,
                                    dm_in const dm_json_val_t *pstRoot)
{
  if (0 == strcmp(pcToolName, "botflow_chat_list_convs"))
  {
    bf_mcp__tool_chat_list_convs(pstCtx, pstRoot);
    return DM_TRUE;
  }
  if (0 == strcmp(pcToolName, "botflow_chat_send"))
  {
    bf_mcp__tool_chat_send(pstCtx, pstRoot);
    return DM_TRUE;
  }
  return DM_FALSE;
}
