/**
 ******************************************************************************
 * @file    bf_api_acp_steer.c
 * @brief   BF-475 L4 原生轮中插队（AGY/Claude 并发 prompt + 平滑 Handoff、
 *          Codex turn/steer + mismatch 降级、OpenCode _session/steering +
 *          promptRequired 降级）与 FIFO Prompt 路由表管理。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.steer"

#include "bf_api_acp_priv.h"
#include "biz/chat/bf_biz_chat_stream_msg.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"

#include <stdio.h>
#include <string.h>

static bf_dfx_rl_bucket_st g_stAcpSteerSplitRlBkt;

/* ========================================================================== */
/* 1. 多在途 session/prompt ReqID 数组与 Handoff 用量累加                      */
/* ========================================================================== */

static void bf_acp__slot_free_pending_steer(dm_io bf_acp_slot_st *pstSlot)
{
  if (NULL == pstSlot)
  {
    return;
  }
  if (NULL != pstSlot->pcPendingSteerText)
  {
    dm_free_tag(pstSlot->pcPendingSteerText);
    pstSlot->pcPendingSteerText = NULL;
  }
  if (NULL != pstSlot->pcPendingSteerAttachJson)
  {
    dm_free_tag(pstSlot->pcPendingSteerAttachJson);
    pstSlot->pcPendingSteerAttachJson = NULL;
  }
  pstSlot->i64PendingSteerTurnID = 0;
  pstSlot->u64SteerReqID = 0u;
  pstSlot->u64SteerReqSentMonoMs = 0u;
  pstSlot->u8SteerPendingKind = 0u;
  pstSlot->bSteerDeferredTurnDone = DM_FALSE;
  pstSlot->bSteerDeferredErr = DM_FALSE;
  pstSlot->acSteerDeferredStopReason[0] = '\0';
  pstSlot->acSteerDeferredErr[0] = '\0';
}

bool_t bf_acp__slot_push_prompt_route(dm_io bf_acp_slot_st *pstSlot, dm_in uint64 u64ID,
                                      dm_in int64 i64ConvID, dm_in int64 i64TurnID,
                                      dm_in int64 i64MsgID, dm_in int64 i64ConvSeq)
{
  uint64 u64Now = (uint64)bf_now_mono_ms();
  bf_acp_prompt_route_st *pstRoute = NULL;

  if ((NULL == pstSlot) || (0u == u64ID))
  {
    return DM_FALSE;
  }
  if ((0u == pstSlot->u32PromptRouteCount) && (0u != pstSlot->u64PromptReqID) &&
      (pstSlot->u64PromptReqID != u64ID))
  {
    pstRoute = &pstSlot->astPromptRoutes[0];
    memset(pstRoute, 0, sizeof(*pstRoute));
    pstRoute->u64ReqID = pstSlot->u64PromptReqID;
    pstRoute->i64ConvID = pstSlot->i64ConvID;
    pstRoute->i64TurnID = pstSlot->i64ActiveTurnID;
    pstRoute->u64SentMonoMs =
        (pstSlot->u64LastActiveMonoMs > 0u) ? pstSlot->u64LastActiveMonoMs : u64Now;
    pstSlot->u32PromptRouteCount = 1u;
  }
  if (pstSlot->u32PromptRouteCount >= BF_ACP_STEER_INFLIGHT_MAX)
  {
    return DM_FALSE;
  }
  pstRoute = &pstSlot->astPromptRoutes[pstSlot->u32PromptRouteCount];
  memset(pstRoute, 0, sizeof(*pstRoute));
  pstRoute->u64ReqID = u64ID;
  pstRoute->i64ConvID = (i64ConvID > 0) ? i64ConvID : pstSlot->i64ConvID;
  pstRoute->i64TurnID = (i64TurnID > 0) ? i64TurnID : pstSlot->i64ActiveTurnID;
  pstRoute->i64MsgID = i64MsgID;
  pstRoute->i64ConvSeq = i64ConvSeq;
  pstRoute->u64SentMonoMs = u64Now;
  pstSlot->u32PromptRouteCount++;
  pstSlot->u64PromptReqID = u64ID;
  return DM_TRUE;
}

void bf_acp__slot_bind_route_msg(dm_io bf_acp_slot_st *pstSlot, dm_in int64 i64TurnID,
                                 dm_in int64 i64MsgID, dm_in int64 i64ConvSeq)
{
  uint32 u32I = 0u;

  if ((NULL == pstSlot) || (i64MsgID <= 0))
  {
    return;
  }
  for (u32I = 0u; u32I < pstSlot->u32PromptRouteCount; u32I++)
  {
    bf_acp_prompt_route_st *pstR = &pstSlot->astPromptRoutes[u32I];
    if ((i64TurnID <= 0) || (pstR->i64TurnID == i64TurnID))
    {
      pstR->i64MsgID = i64MsgID;
      pstR->i64ConvSeq = i64ConvSeq;
    }
  }
}

void bf_acp__slot_clear_route_msg(dm_io bf_acp_slot_st *pstSlot, dm_in int64 i64TurnID)
{
  uint32 u32I = 0u;

  if (NULL == pstSlot)
    return;
  for (u32I = 0u; u32I < pstSlot->u32PromptRouteCount; u32I++)
  {
    bf_acp_prompt_route_st *pstR = &pstSlot->astPromptRoutes[u32I];
    if ((i64TurnID <= 0) || (pstR->i64TurnID == i64TurnID))
    {
      pstR->i64MsgID = 0;
      pstR->i64ConvSeq = 0;
    }
  }
}

bool_t bf_acp__slot_has_prompt_req(dm_in const bf_acp_slot_st *pstSlot, dm_in uint64 u64ID)
{
  uint32 u32I = 0u;

  if ((NULL == pstSlot) || (0u == u64ID))
  {
    return DM_FALSE;
  }
  if ((0u != pstSlot->u64PromptReqID) && (pstSlot->u64PromptReqID == u64ID))
  {
    return DM_TRUE;
  }
  for (u32I = 0u; u32I < pstSlot->u32PromptRouteCount; u32I++)
  {
    if (pstSlot->astPromptRoutes[u32I].u64ReqID == u64ID)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bool_t bf_acp__slot_remove_prompt_req(dm_io bf_acp_slot_st *pstSlot, dm_in uint64 u64ID)
{
  uint32 u32I = 0u;
  bool_t bRemoved = DM_FALSE;

  if ((NULL == pstSlot) || (0u == u64ID))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < pstSlot->u32PromptRouteCount; u32I++)
  {
    if (pstSlot->astPromptRoutes[u32I].u64ReqID == u64ID)
    {
      uint32 u32J = 0u;
      for (u32J = u32I; (u32J + 1u) < pstSlot->u32PromptRouteCount; u32J++)
      {
        pstSlot->astPromptRoutes[u32J] = pstSlot->astPromptRoutes[u32J + 1u];
      }
      pstSlot->u32PromptRouteCount--;
      memset(&pstSlot->astPromptRoutes[pstSlot->u32PromptRouteCount], 0,
             sizeof(pstSlot->astPromptRoutes[0]));
      bRemoved = DM_TRUE;
      break;
    }
  }
  if (pstSlot->u32PromptRouteCount > 0u)
  {
    pstSlot->u64PromptReqID = pstSlot->astPromptRoutes[pstSlot->u32PromptRouteCount - 1u].u64ReqID;
  }
  else if ((DM_TRUE == bRemoved) || (pstSlot->u64PromptReqID == u64ID))
  {
    pstSlot->u64PromptReqID = 0u;
    bRemoved = DM_TRUE;
  }
  return bRemoved;
}

uint32 bf_acp__slot_reap_stale_prompt_reqs_before(dm_io bf_acp_slot_st *pstSlot, dm_in uint64 u64ID,
                                                  dm_in uint64 u64NowMonoMs)
{
  uint32 u32Idx = 0u;
  uint32 u32K = 0u;
  uint32 u32Write = 0u;
  uint32 u32Reaped = 0u;
  bool_t bFound = DM_FALSE;

  if ((NULL == pstSlot) || (0u == u64ID) || (pstSlot->u32PromptRouteCount <= 1u))
    return 0u;
  for (u32Idx = 0u; u32Idx < pstSlot->u32PromptRouteCount; u32Idx++)
  {
    if (pstSlot->astPromptRoutes[u32Idx].u64ReqID == u64ID)
    {
      bFound = DM_TRUE;
      break;
    }
  }
  if ((DM_FALSE == bFound) || (0u == u32Idx))
    return 0u;
  for (u32K = 0u; u32K < pstSlot->u32PromptRouteCount; u32K++)
  {
    uint64 u64Sent = pstSlot->astPromptRoutes[u32K].u64SentMonoMs;
    if ((u32K < u32Idx) && (u64Sent > 0u) && (u64NowMonoMs >= u64Sent) &&
        ((u64NowMonoMs - u64Sent) >= BF_ACP_STALE_REQ_GRACE_MS))
    {
      u32Reaped++;
      continue;
    }
    pstSlot->astPromptRoutes[u32Write] = pstSlot->astPromptRoutes[u32K];
    u32Write++;
  }
  for (u32K = u32Write; u32K < pstSlot->u32PromptRouteCount; u32K++)
    memset(&pstSlot->astPromptRoutes[u32K], 0, sizeof(pstSlot->astPromptRoutes[u32K]));
  pstSlot->u32PromptRouteCount = u32Write;
  pstSlot->u64PromptReqID = (u32Write > 0u) ? pstSlot->astPromptRoutes[u32Write - 1u].u64ReqID : 0u;
  return u32Reaped;
}

void bf_acp__slot_clear_prompt_reqs(dm_io bf_acp_slot_st *pstSlot)
{
  if (NULL == pstSlot)
  {
    return;
  }
  memset(pstSlot->astPromptRoutes, 0, sizeof(pstSlot->astPromptRoutes));
  pstSlot->u32PromptRouteCount = 0u;
  pstSlot->u64PromptReqID = 0u;
  pstSlot->u32SteerChainCount = 0u;
  bf_acp__slot_free_pending_steer(pstSlot);
}

void bf_acp__merge_handoff_usage(dm_io bf_acp_slot_st *pstSlot, dm_io bf_acp_update_ev_st *pstOut,
                                 dm_in bool_t bIsHandoff)
{
  if (NULL == pstSlot)
  {
    return;
  }
  if (DM_TRUE == bIsHandoff)
  {
    pstSlot->u64HandoffRawIn += pstSlot->u64LastRawIn;
    pstSlot->u64HandoffRawOut += pstSlot->u64LastRawOut;
    pstSlot->u64HandoffRawCacheRead += pstSlot->u64LastRawCacheRead;
    pstSlot->u64HandoffRawCacheCreate += pstSlot->u64LastRawCacheCreate;
    pstSlot->u64HandoffRawReasoning += pstSlot->u64LastRawReasoning;
    pstSlot->dHandoffCostUsd += pstSlot->dLastCostUsd;
    pstSlot->u64LastRawIn = 0u;
    pstSlot->u64LastRawOut = 0u;
    pstSlot->u64LastRawCacheRead = 0u;
    pstSlot->u64LastRawCacheCreate = 0u;
    pstSlot->u64LastRawReasoning = 0u;
    pstSlot->dLastCostUsd = 0.0;
    return;
  }
  if ((pstSlot->u64HandoffRawIn > 0u) || (pstSlot->u64HandoffRawOut > 0u) ||
      (pstSlot->u64HandoffRawCacheRead > 0u) || (pstSlot->u64HandoffRawCacheCreate > 0u) ||
      (pstSlot->u64HandoffRawReasoning > 0u) || (pstSlot->dHandoffCostUsd > 0.0))
  {
    pstSlot->u64LastRawIn += pstSlot->u64HandoffRawIn;
    pstSlot->u64LastRawOut += pstSlot->u64HandoffRawOut;
    pstSlot->u64LastRawCacheRead += pstSlot->u64HandoffRawCacheRead;
    pstSlot->u64LastRawCacheCreate += pstSlot->u64HandoffRawCacheCreate;
    pstSlot->u64LastRawReasoning += pstSlot->u64HandoffRawReasoning;
    pstSlot->dLastCostUsd += pstSlot->dHandoffCostUsd;
    pstSlot->u64HandoffRawIn = 0u;
    pstSlot->u64HandoffRawOut = 0u;
    pstSlot->u64HandoffRawCacheRead = 0u;
    pstSlot->u64HandoffRawCacheCreate = 0u;
    pstSlot->u64HandoffRawReasoning = 0u;
    pstSlot->dHandoffCostUsd = 0.0;
    pstSlot->bHasUsageThisTurn = DM_TRUE;
    if (NULL != pstOut)
    {
      pstOut->u64InputTokens = pstSlot->u64LastRawIn;
      pstOut->u64OutputTokens = pstSlot->u64LastRawOut;
      pstOut->u64CacheReadTokens = pstSlot->u64LastRawCacheRead;
      pstOut->u64CacheCreateTokens = pstSlot->u64LastRawCacheCreate;
      pstOut->u64ReasoningTokens = pstSlot->u64LastRawReasoning;
    }
  }
}

/* ========================================================================== */
/* 2. 四家引擎原生 Steer 帧构建与发送（Codex / OpenCode / AGY & Claude）       */
/* ========================================================================== */

static char *bf_acp__steer_strdup(dm_in const char *pcStr)
{
  size_t uLen = 0u;
  char *pcOut = NULL;

  if (NULL == pcStr)
  {
    pcStr = "";
  }
  uLen = strlen(pcStr);
  pcOut = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcOut)
  {
    return NULL;
  }
  memcpy(pcOut, pcStr, uLen + 1u);
  return pcOut;
}

static bf_acp_attach_item_st *bf_acp__steer_parse_atts(dm_in const char *pcAttachJson,
                                                       dm_out uint32 *pu32CntOut)
{
  bf_acp_attach_item_st *pastAtts = NULL;

  *pu32CntOut = 0u;
  if ((NULL == pcAttachJson) || (strlen(pcAttachJson) <= 2u))
    return NULL;
  pastAtts = (bf_acp_attach_item_st *)dm_calloc_tag(BF_ACP_ATTACH_MAX, sizeof(*pastAtts),
                                                    DM_MEM_TAG_SCENARIO);
  if (NULL != pastAtts)
    *pu32CntOut = bf_acp__parse_dedup_attachments(pcAttachJson, pastAtts, BF_ACP_ATTACH_MAX);
  return pastAtts;
}

static int bf_acp__save_pending_steer(dm_io bf_acp_slot_st *pstSlot,
                                      dm_in const bf_acp_prompt_req_st *pstReq, dm_in uint8 u8Kind,
                                      dm_in uint64 u64ReqID)
{
  char *pcText = bf_acp__steer_strdup(pstReq->pcText);
  char *pcAtt = bf_acp__serialize_att_items(pstReq->pastAttachments, pstReq->u32AttachmentCount);

  if ((NULL == pcText) || (NULL == pcAtt))
  {
    if (NULL != pcText)
      dm_free_tag(pcText);
    if (NULL != pcAtt)
      dm_free_tag(pcAtt);
    return DM_ALLOC;
  }
  bf_acp__slot_free_pending_steer(pstSlot);
  pstSlot->pcPendingSteerText = pcText;
  pstSlot->pcPendingSteerAttachJson = pcAtt;
  pstSlot->i64PendingSteerTurnID =
      (pstReq->i64TurnID > 0) ? pstReq->i64TurnID : pstSlot->i64ActiveTurnID;
  pstSlot->u8SteerPendingKind = u8Kind;
  pstSlot->u64SteerReqID = u64ReqID;
  pstSlot->u64SteerReqSentMonoMs = (0u != u64ReqID) ? (uint64)bf_now_mono_ms() : 0u;
  return DM_OK;
}

static int bf_acp__send_codex_turn_steer(dm_io bf_acp_slot_st *pstSlot,
                                         dm_in const bf_acp_prompt_req_st *pstReq,
                                         dm_out bf_acp_prompt_res_st *pstRes)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[256];
  uint64 u64ReqID = 0u;
  bool_t bHasText = DM_FALSE;
  int iRc = DM_OK;

  if ('\0' == pstSlot->acActiveCodexTurnID[0])
  {
    return bf_acp__save_pending_steer(pstSlot, pstReq, 1u, 0u);
  }
  u64ReqID = g_stAcpMgr.u64NextRpcID++;
  (void)snprintf(acHead, sizeof(acHead),
                 "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"turn/steer\",\"params\":{"
                 "\"threadId\":",
                 (unsigned long long)u64ReqID);
  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstSlot->acNativeSessID);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"expectedTurnId\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstSlot->acActiveCodexTurnID);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"input\":[");
  if (DM_OK == iRc)
    iRc = bf_acp__build_prompt_text_block(NULL, pstReq, 0, 0, &pcBuf, &uLen, &uCap, &bHasText);
  if ((DM_OK == iRc) && (NULL != pstReq->pastAttachments) && (pstReq->u32AttachmentCount > 0u))
  {
    iRc = bf_acp__codex_append_input_images(pstReq->pastAttachments, pstReq->u32AttachmentCount,
                                            bHasText, &pcBuf, &uLen, &uCap,
                                            &pstRes->u32ImageSentCount);
  }
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]}}");
  if (DM_OK == iRc)
    iRc = bf_acp__save_pending_steer(pstSlot, pstReq, 1u, u64ReqID);
  if (DM_OK == iRc)
  {
    pstSlot->u64LastActiveMonoMs = (uint64)bf_now_mono_ms();
    iRc = bf_acp__send_line(pstSlot, pcBuf, uLen);
    if (DM_OK != iRc)
    {
      BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "CODEX_STEER_SEND_FAIL",
                                     .i64TurnID = pstReq->i64TurnID,
                                     .u32SlotID = pstSlot->u32SlotID,
                                     .i32Rc = iRc}),
                   "bytes=%llu err=%s", (unsigned long long)uLen, bf_errno_name(iRc));
      bf_acp__slot_free_pending_steer(pstSlot);
    }
  }
  if (NULL != pcBuf)
  {
    dm_free_tag(pcBuf);
  }
  if (DM_OK == iRc)
  {
    pstRes->u64RpcReqID = u64ReqID;
  }
  return iRc;
}

static int bf_acp__build_acp_prompt_blocks_json(dm_in const bf_acp_slot_st *pstSlot,
                                                dm_in const bf_acp_prompt_req_st *pstReq,
                                                dm_in uint64 u64ReqID, dm_in const char *pcMethod,
                                                dm_io char **ppcBuf, dm_io size_t *puLen,
                                                dm_io size_t *puCap,
                                                dm_out bf_acp_prompt_res_st *pstRes)
{
  char acHead[256];
  bool_t bHasText = DM_FALSE;
  int iRc = DM_OK;

  (void)snprintf(acHead, sizeof(acHead),
                 "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"%s\",\"params\":{\"sessionId\":",
                 (unsigned long long)u64ReqID, pcMethod);
  iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, acHead);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstSlot->acNativeSessID);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"prompt\":[");
  if (DM_OK == iRc)
    iRc = bf_acp__build_prompt_text_block(NULL, pstReq, 0, 0, ppcBuf, puLen, puCap, &bHasText);
  if (DM_OK == iRc)
    iRc = bf_acp__append_prompt_audios(pstSlot, pstReq, bHasText, ppcBuf, puLen, puCap, pstRes);
  if ((DM_OK == iRc) && (NULL != pstReq->pastAttachments) && (pstReq->u32AttachmentCount > 0u))
  {
    bool_t bNeedComma =
        ((DM_TRUE == bHasText) || (pstReq->u32AudioCount > 0u)) ? DM_TRUE : DM_FALSE;
    iRc = bf_acp__append_attachment_blocks(
        pstSlot, pstReq->pastAttachments, pstReq->u32AttachmentCount, bNeedComma, ppcBuf, puLen,
        puCap, &pstRes->u32ImageSentCount, &pstRes->u32ResourceLinkCount);
  }
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "]}}");
  return iRc;
}

static int bf_acp__send_opencode_steer(dm_io bf_acp_slot_st *pstSlot,
                                       dm_in const bf_acp_prompt_req_st *pstReq,
                                       dm_out bf_acp_prompt_res_st *pstRes)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint64 u64ReqID = 0u;
  int iRc = DM_OK;

  if (DM_TRUE != pstSlot->stCaps.bCapSteer)
  {
    return DM_UNSUPPORTED;
  }
  u64ReqID = g_stAcpMgr.u64NextRpcID++;
  iRc = bf_acp__build_acp_prompt_blocks_json(pstSlot, pstReq, u64ReqID, "_session/steering", &pcBuf,
                                             &uLen, &uCap, pstRes);
  if (DM_OK == iRc)
  {
    iRc = bf_acp__save_pending_steer(pstSlot, pstReq, 2u, u64ReqID);
  }
  if (DM_OK == iRc)
  {
    pstSlot->u64LastActiveMonoMs = (uint64)bf_now_mono_ms();
    iRc = bf_acp__send_line(pstSlot, pcBuf, uLen);
    if (DM_OK != iRc)
    {
      BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "OPENCODE_STEER_SEND_FAIL",
                                     .i64TurnID = pstReq->i64TurnID,
                                     .u32SlotID = pstSlot->u32SlotID,
                                     .i32Rc = iRc}),
                   "bytes=%llu err=%s", (unsigned long long)uLen, bf_errno_name(iRc));
      bf_acp__slot_free_pending_steer(pstSlot);
    }
  }
  if (NULL != pcBuf)
  {
    dm_free_tag(pcBuf);
  }
  if (DM_OK == iRc)
  {
    pstRes->u64RpcReqID = u64ReqID;
  }
  return iRc;
}

static int bf_acp__send_concurrent_prompt_steer(dm_io bf_acp_slot_st *pstSlot,
                                                dm_io bf_acp_proc_st *pstProc,
                                                dm_in const bf_acp_prompt_req_st *pstReq,
                                                dm_out bf_acp_prompt_res_st *pstRes)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint64 u64ReqID = 0u;
  int iRc = DM_OK;

  if (pstSlot->u32PromptRouteCount >= BF_ACP_STEER_INFLIGHT_MAX)
  {
    return DM_BUSY;
  }
  u64ReqID = g_stAcpMgr.u64NextRpcID++;
  iRc = bf_acp__build_acp_prompt_blocks_json(pstSlot, pstReq, u64ReqID, "session/prompt", &pcBuf,
                                             &uLen, &uCap, pstRes);
  if (DM_OK != iRc)
  {
    if (NULL != pcBuf)
      dm_free_tag(pcBuf);
    return iRc;
  }
  if (DM_FALSE == bf_acp__slot_push_prompt_route(pstSlot, u64ReqID, pstReq->i64ConvID,
                                                 pstReq->i64TurnID, pstReq->i64MsgID, 0))
  {
    dm_free_tag(pcBuf);
    return DM_BUSY;
  }
  pstSlot->u32ActiveTurns++;
  pstSlot->u64LastActiveMonoMs = (uint64)bf_now_mono_ms();
  pstProc->u32ActiveTurns++;
  pstProc->u64LastActiveMonoMs = pstSlot->u64LastActiveMonoMs;

  iRc = bf_acp__send_line(pstSlot, pcBuf, uLen);
  dm_free_tag(pcBuf);
  if (DM_OK != iRc)
  {
    BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "CONCUR_STEER_SEND_FAIL",
                                   .i64TurnID = pstReq->i64TurnID,
                                   .u32SlotID = pstSlot->u32SlotID,
                                   .i32Rc = iRc}),
                 "bytes=%llu err=%s", (unsigned long long)uLen, bf_errno_name(iRc));
    (void)bf_acp__slot_remove_prompt_req(pstSlot, u64ReqID);
    if (pstSlot->u32ActiveTurns > 0u)
      pstSlot->u32ActiveTurns--;
    if (pstProc->u32ActiveTurns > 0u)
      pstProc->u32ActiveTurns--;
    return iRc;
  }
  pstRes->u64RpcReqID = u64ReqID;
  return DM_OK;
}

int bf_acp_send_steer(dm_in const bf_acp_prompt_req_st *pstReq,
                      dm_out bf_acp_prompt_res_st *pstResOpt)
{
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_proc_st *pstProc = NULL;
  bf_acp_vendor_caps_st stVCaps;
  bf_acp_prompt_res_st stRes;
  int iRc = DM_OK;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pstReq))
  {
    return DM_INVALID;
  }
  pstSlot = bf_acp__slot_by_id(pstReq->u32SlotID);
  if (NULL == pstSlot)
  {
    return DM_NOT_FOUND;
  }
  if ((BF_ACP_ST_READY != pstSlot->eState) || (DM_TRUE == pstSlot->bCancellingTurn) ||
      (DM_TRUE == pstSlot->bAsyncStreamActive) || (DM_TRUE == pstSlot->bSteerDeferredTurnDone) ||
      (0u != pstSlot->u64SteerReqID))
  {
    return DM_BUSY;
  }
  pstProc = bf_acp__slot_proc(pstSlot);
  if (NULL == pstProc)
  {
    return BF_PROC_E_GONE;
  }
  memset(&stVCaps, 0, sizeof(stVCaps));
  (void)bf_acp_vendor_mux_caps_get(pstSlot->acVendor, &stVCaps);
  if (BF_ACP_STEER_NONE == stVCaps.eSteerMode)
  {
    return DM_UNSUPPORTED;
  }
  /* 若到达瞬间原轮已结束，零竞态直接退化为标准新轮 prompt，绝不丢消息 */
  if (0u == pstSlot->u32ActiveTurns)
  {
    iRc = bf_acp_send_prompt(pstReq, pstResOpt);
    if (DM_OK != iRc)
    {
      BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "STEER_IDLE_FB_FAIL",
                                     .i64TurnID = pstReq->i64TurnID,
                                     .u32SlotID = pstSlot->u32SlotID,
                                     .i32Rc = iRc}),
                   "err=%s", bf_errno_name(iRc));
    }
    return iRc;
  }

  if (pstSlot->u32SteerChainCount >= BF_ACP_TURN_MAX_STEER_CHAIN)
  {
    return DM_BUSY;
  }
  memset(&stRes, 0, sizeof(stRes));
  if (DM_TRUE == bf_acp__is_codex_vendor(pstSlot->acVendor))
  {
    iRc = bf_acp__send_codex_turn_steer(pstSlot, pstReq, &stRes);
  }
  else if (0 == strcmp(pstSlot->acVendor, "opencode"))
  {
    iRc = bf_acp__send_opencode_steer(pstSlot, pstReq, &stRes);
  }
  else
  {
    iRc = bf_acp__send_concurrent_prompt_steer(pstSlot, pstProc, pstReq, &stRes);
  }
  if (DM_OK == iRc)
  {
    pstSlot->u32SteerChainCount++;
    if (NULL != pstResOpt)
    {
      *pstResOpt = stRes;
    }
  }
  return iRc;
}

/* ========================================================================== */
/* 3. Steer 异步回执自动降级（Codex mismatch / OpenCode promptRequired）       */
/* ========================================================================== */

static int bf_acp__send_steer_fallback_prompt(dm_io bf_acp_slot_st *pstSlot, dm_in int64 i64TurnID,
                                              dm_in const char *pcText,
                                              dm_in const char *pcAttachJson)
{
  bf_acp_proc_st *pstProc = bf_acp__slot_proc(pstSlot);
  bf_acp_attach_item_st *pastAtts = NULL;
  bf_acp_prompt_req_st stReq;
  uint32 u32AttCnt = 0u;
  uint64 u64SavedIn = 0u;
  uint64 u64SavedOut = 0u;
  uint64 u64SavedCacheRead = 0u;
  uint64 u64SavedCacheCreate = 0u;
  uint64 u64SavedReasoning = 0u;
  double dSavedCost = 0.0;
  uint32 u32SavedSteerChain = 0u;
  int iRc = DM_OK;

  if ((NULL == pstSlot) || (NULL == pcText))
  {
    return DM_INVALID;
  }
  /* 备份原轮已累加的 handoff 用量与 steer 链数，防止 bf_acp_send_prompt 清零 */
  u32SavedSteerChain = pstSlot->u32SteerChainCount;
  u64SavedIn = pstSlot->u64HandoffRawIn;
  u64SavedOut = pstSlot->u64HandoffRawOut;
  u64SavedCacheRead = pstSlot->u64HandoffRawCacheRead;
  u64SavedCacheCreate = pstSlot->u64HandoffRawCacheCreate;
  u64SavedReasoning = pstSlot->u64HandoffRawReasoning;
  dSavedCost = pstSlot->dHandoffCostUsd;

  /* 若当前活着的 runner 仍有未落盘前半段，先分段落盘再发 fallback 新轮 */
  bf_acp_flush_partial_for_steer(pstSlot->i64ConvID, pstSlot->i64BotID, NULL);

  if ((NULL != pstProc) && (pstProc->u32ActiveTurns >= pstSlot->u32ActiveTurns))
  {
    pstProc->u32ActiveTurns -= pstSlot->u32ActiveTurns;
  }
  pstSlot->u32ActiveTurns = 0u;
  pstSlot->acActiveCodexTurnID[0] = '\0';
  bf_acp__slot_clear_prompt_reqs(pstSlot);

  pastAtts = bf_acp__steer_parse_atts(pcAttachJson, &u32AttCnt);
  memset(&stReq, 0, sizeof(stReq));
  stReq.u32SlotID = pstSlot->u32SlotID;
  stReq.i64ProjID = pstSlot->i64ProjID;
  stReq.i64ConvID = pstSlot->i64ConvID;
  stReq.i64BotID = pstSlot->i64BotID;
  stReq.i64TurnID = (i64TurnID > 0) ? i64TurnID : pstSlot->i64ActiveTurnID;
  stReq.pcText = pcText;
  stReq.pastAttachments = (u32AttCnt > 0u) ? pastAtts : NULL;
  stReq.u32AttachmentCount = u32AttCnt;
  iRc = bf_acp_send_prompt(&stReq, NULL);
  pstSlot->u32SteerChainCount = (DM_OK == iRc) ? (u32SavedSteerChain + 1u) : u32SavedSteerChain;
  pstSlot->u64HandoffRawIn = u64SavedIn;
  pstSlot->u64HandoffRawOut = u64SavedOut;
  pstSlot->u64HandoffRawCacheRead = u64SavedCacheRead;
  pstSlot->u64HandoffRawCacheCreate = u64SavedCacheCreate;
  pstSlot->u64HandoffRawReasoning = u64SavedReasoning;
  pstSlot->dHandoffCostUsd = dSavedCost;
  if (NULL != pastAtts)
  {
    dm_free_tag(pastAtts);
  }
  return iRc;
}

static void bf_acp__finish_deferred_steer_done(dm_io bf_acp_slot_st *pstSlot, dm_in bool_t bHasErr,
                                               dm_in const char *pcStopReason,
                                               dm_in const char *pcErrMsg,
                                               dm_io bf_acp_update_ev_st *pstOut)
{
  bf_acp_update_ev_st stLocalEv;
  bf_acp_update_ev_st *pstEv = (NULL != pstOut) ? pstOut : &stLocalEv;

  if (NULL == pstSlot)
  {
    return;
  }
  memset(pstEv, 0, sizeof(*pstEv));
  bf_acp__fill_ev_slot_ctx(pstSlot, pstEv);
  bf_acp__slot_stop_timer(pstSlot);
  pstSlot->bCancellingTurn = DM_FALSE;
  pstSlot->u32SteerChainCount = 0u;
  if (DM_TRUE == bHasErr)
  {
    const char *pcMsg = ((NULL != pcErrMsg) && ('\0' != pcErrMsg[0])) ? pcErrMsg : "ACP turn error";
    pstEv->eKind = BF_ACP_U_TURN_DONE;
    bf_acp__copy_str(pstEv->acStopReason, sizeof(pstEv->acStopReason), "error");
    bf_acp__copy_str(pstEv->acText, sizeof(pstEv->acText), pcMsg);
    if (NULL != g_stAcpMgr.stHooks.pfOnUpdate)
    {
      g_stAcpMgr.stHooks.pfOnUpdate(pstEv, g_stAcpMgr.stHooks.pvUser);
    }
    bf_acp__runner_on_turn_done(pstSlot, pstEv, DM_TRUE, pcMsg);
    bf_acp__finish_turn_if_draining(pstSlot);
    return;
  }
  if (DM_FALSE == pstSlot->bSilentRetireTurn)
    bf_acp__merge_handoff_usage(pstSlot, pstEv, DM_FALSE);
  bf_acp__complete_turn_done_ok(pstSlot, pstEv, pcStopReason);
}

void bf_acp__codex_flush_pending_steer(dm_io bf_acp_slot_st *pstSlot)
{
  char *pcText = NULL;
  char *pcAtt = NULL;
  int64 i64TurnID = 0;
  bf_acp_attach_item_st *pastAtts = NULL;
  bf_acp_prompt_req_st stReq;
  bf_acp_prompt_res_st stRes;
  uint32 u32AttCnt = 0u;

  if ((NULL == pstSlot) || (1u != pstSlot->u8SteerPendingKind) || (0u != pstSlot->u64SteerReqID) ||
      (NULL == pstSlot->pcPendingSteerText) || ('\0' == pstSlot->acActiveCodexTurnID[0]))
  {
    return;
  }
  pcText = pstSlot->pcPendingSteerText;
  pcAtt = pstSlot->pcPendingSteerAttachJson;
  i64TurnID = pstSlot->i64PendingSteerTurnID;
  pstSlot->pcPendingSteerText = NULL;
  pstSlot->pcPendingSteerAttachJson = NULL;
  pstSlot->u8SteerPendingKind = 0u;

  pastAtts = bf_acp__steer_parse_atts(pcAtt, &u32AttCnt);
  memset(&stReq, 0, sizeof(stReq));
  memset(&stRes, 0, sizeof(stRes));
  stReq.u32SlotID = pstSlot->u32SlotID;
  stReq.i64ProjID = pstSlot->i64ProjID;
  stReq.i64ConvID = pstSlot->i64ConvID;
  stReq.i64BotID = pstSlot->i64BotID;
  stReq.i64TurnID = i64TurnID;
  stReq.pcText = pcText;
  stReq.pastAttachments = (u32AttCnt > 0u) ? pastAtts : NULL;
  stReq.u32AttachmentCount = u32AttCnt;
  {
    int iSteerRc = bf_acp__send_codex_turn_steer(pstSlot, &stReq, &stRes);
    if (DM_OK != iSteerRc)
    {
      BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "CODEX_STEER_FLUSH_FAIL",
                                     .i64TurnID = i64TurnID,
                                     .u32SlotID = pstSlot->u32SlotID,
                                     .i32Rc = iSteerRc}),
                   "err=%s", bf_errno_name(iSteerRc));
    }
  }
  if (NULL != pastAtts)
    dm_free_tag(pastAtts);
  dm_free_tag(pcText);
  if (NULL != pcAtt)
    dm_free_tag(pcAtt);
}

void bf_acp__handle_steer_resp(dm_io bf_acp_slot_st *pstSlot, dm_in const dm_json_val_t *pstRoot,
                               dm_in bool_t bHasErr, dm_in const char *pcErrMsg,
                               dm_io bf_acp_update_ev_st *pstOut)
{
  uint8 u8Kind = 0u;
  char *pcText = NULL;
  char *pcAtt = NULL;
  int64 i64TurnID = 0;
  bool_t bNeedFallback = DM_FALSE;
  bool_t bWasDeferredDone = DM_FALSE;
  bool_t bWasDeferredErr = DM_FALSE;
  char acDefStop[32];
  char acDefErr[128];

  if (NULL == pstSlot)
  {
    return;
  }
  u8Kind = pstSlot->u8SteerPendingKind;
  pcText = pstSlot->pcPendingSteerText;
  pcAtt = pstSlot->pcPendingSteerAttachJson;
  i64TurnID = pstSlot->i64PendingSteerTurnID;
  bWasDeferredDone = pstSlot->bSteerDeferredTurnDone;
  bWasDeferredErr = pstSlot->bSteerDeferredErr;
  bf_acp__copy_str(acDefStop, sizeof(acDefStop), pstSlot->acSteerDeferredStopReason);
  bf_acp__copy_str(acDefErr, sizeof(acDefErr), pstSlot->acSteerDeferredErr);
  pstSlot->pcPendingSteerText = NULL;
  pstSlot->pcPendingSteerAttachJson = NULL;
  pstSlot->i64PendingSteerTurnID = 0;
  pstSlot->u64SteerReqID = 0u;
  pstSlot->u64SteerReqSentMonoMs = 0u;
  pstSlot->u8SteerPendingKind = 0u;
  pstSlot->bSteerDeferredTurnDone = DM_FALSE;
  pstSlot->bSteerDeferredErr = DM_FALSE;
  pstSlot->acSteerDeferredStopReason[0] = '\0';
  pstSlot->acSteerDeferredErr[0] = '\0';

  if (1u == u8Kind)
  {
    if (DM_TRUE == bHasErr)
    {
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "CODEX_STEER_ERR", .u32SlotID = pstSlot->u32SlotID}),
                  "err=%s deferred_done=%d active=%u", (NULL != pcErrMsg) ? pcErrMsg : "mismatch",
                  (int)bWasDeferredDone, (unsigned)pstSlot->u32ActiveTurns);
      bNeedFallback = DM_TRUE;
    }
    else
    {
      const char *pcNewTurn = dm_json_str(pstRoot, "/result/turnId", "");
      if ('\0' != pcNewTurn[0])
      {
        bf_acp__copy_str(pstSlot->acActiveCodexTurnID, sizeof(pstSlot->acActiveCodexTurnID),
                         pcNewTurn);
      }
    }
  }
  else if (2u == u8Kind)
  {
    const char *pcOutcome = dm_json_str(pstRoot, "/result/outcome", "");
    if ((DM_TRUE == bHasErr) || (0 == strcmp(pcOutcome, "promptRequired")))
    {
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "OPENCODE_STEER_ERR", .u32SlotID = pstSlot->u32SlotID}),
                  "outcome=%s has_err=%d deferred_done=%d active=%u", pcOutcome, (int)bHasErr,
                  (int)bWasDeferredDone, (unsigned)pstSlot->u32ActiveTurns);
      bNeedFallback = DM_TRUE;
    }
  }

  if ((DM_TRUE == bNeedFallback) && (NULL != pcText))
  {
    /* 仅当原轮已结束（bWasDeferredDone 或 u32ActiveTurns==0）才补发新轮，防活跃期撞车 */
    if ((DM_TRUE == bWasDeferredDone) || (0u == pstSlot->u32ActiveTurns))
    {
      int iFbRc = bf_acp__send_steer_fallback_prompt(pstSlot, i64TurnID, pcText, pcAtt);
      if (DM_OK != iFbRc)
      {
        char acFbErr[160];
        (void)snprintf(acFbErr, sizeof(acFbErr), "steer fallback prompt failed (%s, rc=%d)",
                       bf_errno_name(iFbRc), iFbRc);
        BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "STEER_FALLBACK_FAIL",
                                       .i64TurnID = i64TurnID,
                                       .u32SlotID = pstSlot->u32SlotID,
                                       .i32Rc = iFbRc}),
                     "vendor=%s err=%s deferred_done=%d", pstSlot->acVendor, bf_errno_name(iFbRc),
                     (int)bWasDeferredDone);
        if (DM_TRUE == bWasDeferredDone)
        {
          bf_acp__finish_deferred_steer_done(pstSlot, DM_TRUE, "error", acFbErr, pstOut);
        }
      }
    }
    else
    {
      BF_DFX_WARN(
          (&(bf_dfx_ctx_st){.pcOp = "STEER_FALLBACK_SKIP", .u32SlotID = pstSlot->u32SlotID}),
          "vendor=%s active=%u", pstSlot->acVendor, (unsigned)pstSlot->u32ActiveTurns);
    }
  }
  else if (DM_TRUE == bWasDeferredDone)
  {
    /* 极端乱序：原轮已先结单但 steer 回执报成功或无 fallback 文本 -> 立即补收口防止 runner 永久卡死
     */
    bf_acp__finish_deferred_steer_done(pstSlot, bWasDeferredErr, acDefStop, acDefErr, pstOut);
  }
  if (NULL != pcText)
    dm_free_tag(pcText);
  if (NULL != pcAtt)
    dm_free_tag(pcAtt);
}

/* ========================================================================== */
/* 4. Runner 挂接：能力判定、前半段分段落盘、本地/远端 Steer 派发              */
/* ========================================================================== */

static bf_acp_turn_runner_st *
bf_acp__find_active_runner(dm_in int64 i64TurnID, dm_in int64 i64BotID, dm_in int64 i64ConvID)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    if ((DM_TRUE != pstR->bUsed) || (DM_TRUE == pstR->bFinished))
    {
      continue;
    }
    if ((i64TurnID > 0) && (pstR->i64TurnID == i64TurnID))
    {
      return pstR;
    }
    if ((i64TurnID <= 0) && (i64ConvID > 0) && (pstR->i64ConvID == i64ConvID) &&
        ((i64BotID <= 0) || (pstR->i64BotID == i64BotID)))
    {
      return pstR;
    }
  }
  return NULL;
}

bool_t bf_acp_can_steer_bot(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                            dm_in const char *pcVendorOpt, dm_io void *pvUser)
{
  bf_acp_turn_runner_st *pstRun = NULL;
  bf_acp_vendor_caps_st stVCaps;

  (void)pvUser;
  if (DM_TRUE != g_stAcpMgr.bInited)
  {
    return DM_FALSE;
  }
  pstRun = bf_acp__find_active_runner(0, i64BotID, i64ConvID);
  if (NULL != pstRun)
  {
    bf_acp_slot_st *pstSlot =
        (pstRun->u32SlotID > 0u) ? bf_acp__slot_by_id(pstRun->u32SlotID) : NULL;
    if ((NULL == pstSlot) || (BF_ACP_ST_READY != pstSlot->eState) ||
        (DM_TRUE == pstSlot->bCancellingTurn) || (DM_TRUE != pstRun->bPromptSent) ||
        (DM_TRUE == pstRun->bIsImplicitAsync) || (DM_TRUE == pstSlot->bAsyncStreamActive) ||
        (0u == pstSlot->u32ActiveTurns) ||
        ((NULL != pcVendorOpt) && ('\0' != pcVendorOpt[0]) &&
         (0 != strcmp(pstSlot->acVendor, pcVendorOpt))) ||
        (DM_TRUE == pstSlot->bSteerDeferredTurnDone) || (0u != pstSlot->u64SteerReqID) ||
        (pstSlot->u32SteerChainCount >= BF_ACP_TURN_MAX_STEER_CHAIN))
    {
      return DM_FALSE;
    }
    memset(&stVCaps, 0, sizeof(stVCaps));
    (void)bf_acp_vendor_mux_caps_get(pstSlot->acVendor, &stVCaps);
    if (BF_ACP_STEER_NONE == stVCaps.eSteerMode)
    {
      return DM_FALSE;
    }
    return pstSlot->stCaps.bCapSteer;
  }
  /* 远端执行机活跃轮：按厂商原生能力矩阵判定 */
  if ((NULL != pcVendorOpt) && ('\0' != pcVendorOpt[0]))
  {
    memset(&stVCaps, 0, sizeof(stVCaps));
    if (DM_OK == bf_acp_vendor_mux_caps_get(pcVendorOpt, &stVCaps))
    {
      return (BF_ACP_STEER_NONE != stVCaps.eSteerMode) ? DM_TRUE : DM_FALSE;
    }
  }
  return DM_FALSE;
}

typedef enum bf_acp_flush_mode
{
  BF_ACP_FLUSH_PRE_STEER = 1,
  BF_ACP_FLUSH_PROMPT_DONE = 2
} bf_acp_flush_mode_en;

static void bf_acp__reset_runner_segment_bufs(dm_io bf_acp_turn_runner_st *pstRun,
                                              dm_io bf_acp_slot_st *pstSlot,
                                              dm_in bool_t bPrecreateNow)
{
  bf_acp__stream_persist_reset_runner(pstRun);
  pstRun->u32StreamSegGen++;
  pstRun->i64StreamingMsgID = 0;
  pstRun->i64StreamingConvSeq = 0;
  bf_acp__slot_clear_route_msg(pstSlot, pstRun->i64TurnID);
  pstRun->uReplyLen = 0u;
  if (NULL != pstRun->pcReplyBuf)
    pstRun->pcReplyBuf[0] = '\0';
  bf_acp__stream_state_reset_blocks(pstRun);
  pstRun->bHasFlushedSegment = DM_TRUE;
  pstRun->bEmittedStreaming = DM_FALSE;
  if (NULL != pstSlot)
  {
    pstSlot->uThinkingLen = 0u;
    if (NULL != pstSlot->pcThinkingBuf)
      pstSlot->pcThinkingBuf[0] = '\0';
    pstSlot->i64ThinkingMs = 0;
    pstSlot->i64ThinkStartMonoMs = 0;
    pstSlot->bThinkStopped = DM_FALSE;
  }
  if (DM_TRUE == bPrecreateNow)
  {
    bf_acp__steer_precreate_next_seg(pstRun);
  }
}

static bool_t bf_acp__flush_runner_segment(dm_io bf_acp_turn_runner_st *pstRun,
                                           dm_io bf_acp_slot_st *pstSlot,
                                           dm_in bf_acp_flush_mode_en eMode,
                                           dm_in bool_t bRequireCanSteer)
{
  const char *pcReply = "";
  const char *pcThink = "";
  const char *pcKind = "text";
  char *pcBlocksJson = NULL;
  size_t uBlocksLen = 0u;
  int64 i64ThinkMs = 0;
  uint32 u32Steps = 0u;
  bool_t bHasReply = DM_FALSE;
  bool_t bHasThink = DM_FALSE;
  bool_t bHasBlocks = DM_FALSE;
  int iRc = DM_OK;

  if (NULL == pstRun)
    return DM_FALSE;
  if ((DM_TRUE == bRequireCanSteer) &&
      (DM_FALSE ==
       bf_acp_can_steer_bot(pstRun->i64BotID, pstRun->i64ConvID, pstRun->acVendor, NULL)))
    return DM_FALSE;
  bHasReply = ((NULL != pstRun->pcReplyBuf) && (pstRun->uReplyLen > 0u)) ? DM_TRUE : DM_FALSE;
  bHasThink =
      ((NULL != pstSlot) && (NULL != pstSlot->pcThinkingBuf) && (pstSlot->uThinkingLen > 0u))
          ? DM_TRUE
          : DM_FALSE;
  bHasBlocks = (pstRun->u32BlockCount > 0u) ? DM_TRUE : DM_FALSE;

  if (BF_ACP_FLUSH_PROMPT_DONE == eMode)
  {
    if (DM_FALSE == bHasReply)
      return DM_FALSE;
  }
  else
  {
    if ((DM_FALSE == bHasReply) && (DM_FALSE == bHasThink) && (DM_FALSE == bHasBlocks))
    {
      if ((pstRun->i64StreamingMsgID > 0) || (DM_TRUE == pstRun->bPrecreateInFlight) ||
          (DM_TRUE == pstRun->bSegPrecreateInFlight))
      {
        int64 i64OldMsg = pstRun->i64StreamingMsgID;
        pstRun->u32StreamSegGen++;
        pstRun->i64StreamingMsgID = 0;
        pstRun->i64StreamingConvSeq = 0;
        pstRun->bHasFlushedSegment = DM_TRUE;
        bf_acp__slot_clear_route_msg(pstSlot, pstRun->i64TurnID);
        if ('\0' == pstRun->acOriginDeviceID[0])
          (void)bf_chat_turn_discard_streaming_msg(pstRun->i64TurnID, pstRun->i64ConvID,
                                                   pstRun->i64BotID, i64OldMsg, DM_TRUE);
      }
      return DM_FALSE;
    }
    if (DM_FALSE == bHasReply)
      pcKind = "turn_trace";
  }

  if ('\0' != pstRun->acOriginDeviceID[0])
  {
    bf_acp__rstream_flush(pstRun);
    bf_acp__reset_runner_segment_bufs(pstRun, pstSlot, DM_FALSE);
    return DM_TRUE;
  }
  bf_acp__rstream_flush(pstRun);
  pcReply = (DM_TRUE == bHasReply) ? pstRun->pcReplyBuf : "";
  if (DM_TRUE == bHasThink)
  {
    bf_acp__telemetry_stop_thinking(pstSlot);
    pcThink = pstSlot->pcThinkingBuf;
    i64ThinkMs = pstSlot->i64ThinkingMs;
  }
  if (DM_TRUE == bHasBlocks)
  {
    u32Steps = pstRun->u32BlockCount;
    (void)bf_acp__stream_state_format_blocks_json(pstRun, &pcBlocksJson, &uBlocksLen);
    (void)uBlocksLen;
  }
  if ((DM_TRUE == bHasReply) && (BF_ACP_FLUSH_PRE_STEER == eMode))
  {
    void *pvTailCtx = bf_acp__steer_begin_pre_steer_text_flush(pstRun, pstRun->i64StreamingMsgID);
    iRc = bf_chat_turn_flush_segment(
        pstRun->i64TurnID, pstRun->i64ConvID, pstRun->i64BotID, pcReply, pcThink, i64ThinkMs,
        (NULL != pcBlocksJson) ? pcBlocksJson : "[]",
        (NULL != pvTailCtx) ? bf_acp__on_pre_steer_text_flush_done : NULL, pvTailCtx);
    if (DM_OK != iRc)
      bf_acp__steer_abort_pre_steer_text_flush(pstRun, pvTailCtx);
  }
  else if (DM_TRUE == bHasReply)
  {
    iRc = bf_chat_turn_flush_segment(pstRun->i64TurnID, pstRun->i64ConvID, pstRun->i64BotID,
                                     pcReply, pcThink, i64ThinkMs,
                                     (NULL != pcBlocksJson) ? pcBlocksJson : "[]", NULL, NULL);
  }
  else
  {
    iRc = bf_chat_turn_flush_segment_ex(
        pstRun->i64TurnID, pstRun->i64ConvID, pstRun->i64BotID, pcKind, pcReply, pcThink,
        i64ThinkMs, (NULL != pcBlocksJson) ? pcBlocksJson : "[]", u32Steps, NULL, NULL);
  }
  if (NULL != pcBlocksJson)
    dm_free_tag(pcBlocksJson);
  if (DM_OK == iRc)
  {
    bf_acp__reset_runner_segment_bufs(pstRun, pstSlot, DM_FALSE);
    return DM_TRUE;
  }
  return DM_FALSE;
}

void bf_acp__steer_maybe_split_before_thought(dm_io bf_acp_slot_st *pstSlot,
                                              dm_io bf_acp_update_ev_st *pstOut)
{
  bf_acp_turn_runner_st *pstRun = NULL;
  const char *pcThink = "";
  char *pcBlocksJson = NULL;
  size_t uBlocksLen = 0u;
  int64 i64ThinkMs = 0;
  int64 i64OldMsgID = 0;
  int iRc = DM_OK;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pstSlot) ||
      (DM_TRUE == pstSlot->bSilentRetireTurn))
    return;
  pstRun =
      bf_acp__find_active_runner(pstSlot->i64ActiveTurnID, pstSlot->i64BotID, pstSlot->i64ConvID);
  if ((NULL == pstRun) || (pstRun->u32SlotID != pstSlot->u32SlotID) ||
      (DM_TRUE != pstRun->bPromptSent) || (0u == pstRun->u32SteerSplitBudget) ||
      (0u == pstRun->uReplyLen) || (0u == pstRun->u32BlockCount) || (NULL == pstRun->pastBlocks) ||
      (BF_ACP_SBLK_TEXT != pstRun->pastBlocks[pstRun->u32BlockCount - 1u].eKind) ||
      ('\0' != pstRun->acOriginDeviceID[0]))
    return;

  bf_acp__rstream_flush(pstRun);
  i64OldMsgID = pstRun->i64StreamingMsgID;
  if ((NULL != pstSlot->pcThinkingBuf) && (pstSlot->uThinkingLen > 0u))
  {
    bf_acp__telemetry_stop_thinking(pstSlot);
    pcThink = pstSlot->pcThinkingBuf;
    i64ThinkMs = pstSlot->i64ThinkingMs;
  }
  (void)bf_acp__stream_state_format_blocks_json(pstRun, &pcBlocksJson, &uBlocksLen);
  (void)uBlocksLen;
  iRc = bf_chat_turn_flush_segment_v2(pstRun->i64TurnID, pstRun->i64ConvID, pstRun->i64BotID,
                                      "text", pstRun->pcReplyBuf, pcThink, i64ThinkMs,
                                      (NULL != pcBlocksJson) ? pcBlocksJson : "[]",
                                      pstRun->u32BlockCount, DM_TRUE, NULL, NULL);
  if (NULL != pcBlocksJson)
    dm_free_tag(pcBlocksJson);
  if (DM_OK != iRc)
    return;

  {
    char acReset[512];
    int iN = snprintf(
        acReset, sizeof(acReset),
        "{\"event\":\"turn_snapshot\",\"reason\":\"segment_reset\",\"phase\":\"thinking\","
        "\"conv_id\":%lld,\"bot_id\":%lld,\"turn_id\":%lld,\"turn_uid\":\"%s\","
        "\"flushed_msg_id\":%lld,\"flushed_kind\":\"segment\",\"next_msg_id\":0,"
        "\"next_conv_seq\":0,\"server_now_ms\":%lld}",
        (long long)pstRun->i64ConvID, (long long)pstRun->i64BotID, (long long)pstRun->i64TurnID,
        pstRun->acTurnUID, (long long)i64OldMsgID, (long long)bf_now_utc_ms());
    if ((iN > 0) && ((size_t)iN < sizeof(acReset)))
      (void)push_emit((uint16)BF_TOPIC_TURN_STREAM, "turn_snapshot", acReset, (uint32)iN);
  }
  pstRun->u32SteerSplitBudget--;
  bf_acp__reset_runner_segment_bufs(pstRun, pstSlot, DM_FALSE);
  if (NULL != pstOut)
  {
    pstOut->i64MsgID = 0;
    pstOut->i64ConvSeq = 0;
  }
  {
    bf_dfx_ctx_st stDfx;
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "STEER_SPLIT";
    stDfx.i64ConvID = pstRun->i64ConvID;
    stDfx.i64BotID = pstRun->i64BotID;
    stDfx.i64TurnID = pstRun->i64TurnID;
    stDfx.u32SlotID = pstSlot->u32SlotID;
    BF_DFX_WARN_RL(&g_stAcpSteerSplitRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                   "old_msg=%lld budget_left=%u", (long long)i64OldMsgID,
                   (unsigned)pstRun->u32SteerSplitBudget);
  }
}

void bf_acp_flush_partial_for_steer(dm_in int64 i64ConvID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  bf_acp_turn_runner_st *pstRun = NULL;
  bf_acp_slot_st *pstSlot = NULL;

  (void)pvUser;
  if ((DM_TRUE != g_stAcpMgr.bInited) || (i64ConvID <= 0))
    return;
  pstRun = bf_acp__find_active_runner(0, i64BotID, i64ConvID);
  if (NULL != pstRun)
  {
    if (DM_TRUE != pstRun->bPromptSent)
      return;
    pstSlot = (pstRun->u32SlotID > 0u) ? bf_acp__slot_by_id(pstRun->u32SlotID) : NULL;
    (void)bf_acp__flush_runner_segment(pstRun, pstSlot, BF_ACP_FLUSH_PRE_STEER, DM_TRUE);
    return;
  }
  /* BF-554: 远端执行机活跃轮在主控端用流缓存直接落盘 segment/turn_trace（保证 conv_seq < U2） */
  bf_acp__rstream_cache_flush_for_steer(i64ConvID, i64BotID);
}

void bf_acp__flush_segment_on_prompt_done(dm_io bf_acp_slot_st *pstSlot)
{
  bf_acp_turn_runner_st *pstRun = NULL;
  bool_t bDisarmed = DM_FALSE;
  bool_t bFlushed = DM_FALSE;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pstSlot) ||
      (DM_TRUE == pstSlot->bSilentRetireTurn))
    return;
  pstRun =
      bf_acp__find_active_runner(pstSlot->i64ActiveTurnID, pstSlot->i64BotID, pstSlot->i64ConvID);
  if ((NULL == pstRun) || (pstRun->u32SlotID != pstSlot->u32SlotID) ||
      (DM_TRUE != pstRun->bPromptSent))
    return;
  bDisarmed = bf_acp__steer_disarm_tail_absorb(pstSlot);
  bFlushed = bf_acp__flush_runner_segment(pstRun, pstSlot, BF_ACP_FLUSH_PROMPT_DONE, DM_FALSE);
  if (((DM_TRUE == bFlushed) || (DM_TRUE == bDisarmed)) && (pstRun->u32SteerSplitBudget > 0u))
    pstRun->u32SteerSplitBudget--;
}

static int bf_acp__steer_runner_slot(dm_in const bf_acp_turn_runner_st *pstRun,
                                     dm_in const char *pcPrompt, dm_in const char *pcAttachJson)
{
  bf_acp_attach_item_st *pastAtts = NULL;
  bf_acp_prompt_req_st stReq;
  uint32 u32AttCnt = 0u;
  int iRc = DM_OK;

  if ((NULL == pstRun) || (0u == pstRun->u32SlotID))
  {
    return DM_NOT_FOUND;
  }
  pastAtts = bf_acp__steer_parse_atts(pcAttachJson, &u32AttCnt);
  memset(&stReq, 0, sizeof(stReq));
  stReq.u32SlotID = pstRun->u32SlotID;
  stReq.i64ProjID = pstRun->i64ProjID;
  stReq.i64ConvID = pstRun->i64ConvID;
  stReq.i64BotID = pstRun->i64BotID;
  stReq.i64TurnID = pstRun->i64TurnID;
  stReq.pcText = (NULL != pcPrompt) ? pcPrompt : "";
  stReq.pastAttachments = (u32AttCnt > 0u) ? pastAtts : NULL;
  stReq.u32AttachmentCount = u32AttCnt;
  iRc = bf_acp_send_steer(&stReq, NULL);
  if (NULL != pastAtts)
  {
    dm_free_tag(pastAtts);
  }
  return iRc;
}

int bf_acp_on_chat_steer(dm_in const bf_chat_dispatch_out_st *pstDisp, dm_io void *pvUser)
{
  bf_acp_turn_runner_st *pstRun = NULL;

  (void)pvUser;
  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pstDisp) || (pstDisp->i64TurnID <= 0))
  {
    return DM_INVALID;
  }
  pstRun = bf_acp__find_active_runner(pstDisp->i64TurnID, pstDisp->i64BotID, pstDisp->i64ConvID);
  if (NULL != pstRun)
  {
    if (DM_TRUE == pstRun->bIsImplicitAsync)
    {
      return DM_BUSY;
    }
    int iRc =
        bf_acp__steer_runner_slot(pstRun, pstDisp->pcMergedPrompt, pstDisp->pcDedupAttachJson);
    if (DM_OK == iRc)
    {
      pstRun->u32SteerSplitBudget++;
    }
    return iRc;
  }
  if (NULL != g_stAcpMgr.stHooks.pfRemoteSteer)
  {
    return g_stAcpMgr.stHooks.pfRemoteSteer(
        pstDisp->acTurnUID, pstDisp->i64TurnID, pstDisp->i64BotID, pstDisp->acBotUID,
        pstDisp->pcMergedPrompt, pstDisp->pcDedupAttachJson, g_stAcpMgr.stHooks.pvUser);
  }
  return DM_NOT_FOUND;
}

static bf_acp_turn_runner_st *bf_acp__find_steer_remote_runner(dm_in const char *pcTurnUID,
                                                               dm_in int64 i64OriginTurnID,
                                                               dm_in const char *pcBotUid)
{
  uint32 u32I = 0u;
  int64 i64BotID = 0;
  bf_acp_turn_runner_st *pstByBot = NULL;
  bf_acp_turn_runner_st *pstByTurnID = NULL;
  bool_t bHasTurnUid = ((NULL != pcTurnUID) && ('\0' != pcTurnUID[0])) ? DM_TRUE : DM_FALSE;
  bool_t bHasBotUid = ((NULL != pcBotUid) && ('\0' != pcBotUid[0])) ? DM_TRUE : DM_FALSE;

  if (DM_TRUE == bHasBotUid)
  {
    i64BotID = bf_chat_bot_find_id_by_uid_cached(pcBotUid);
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    if ((DM_TRUE != pstR->bUsed) || (DM_TRUE == pstR->bFinished))
    {
      continue;
    }
    if ((DM_TRUE == bHasTurnUid) && (0 == strcmp(pstR->acTurnUID, pcTurnUID)))
    {
      return pstR;
    }
    if ((NULL == pstByBot) && (DM_TRUE == bHasBotUid) &&
        ((0 == strcmp(pstR->acBotUID, pcBotUid)) ||
         ((i64BotID > 0) && (pstR->i64BotID == i64BotID))))
    {
      pstByBot = pstR;
    }
    if ((NULL == pstByTurnID) && (i64OriginTurnID > 0) &&
        ((pstR->i64OriginTurnID == i64OriginTurnID) || (pstR->i64TurnID == i64OriginTurnID)))
    {
      pstByTurnID = pstR;
    }
  }
  return (NULL != pstByBot) ? pstByBot : pstByTurnID;
}

int bf_acp_steer_remote_turn(dm_in const char *pcOriginDeviceID, dm_in const char *pcTurnUID,
                             dm_in int64 i64OriginTurnID, dm_in const char *pcBotUid,
                             dm_in const char *pcPrompt, dm_in const char *pcAttachJson,
                             dm_io void *pvUser)
{
  bf_acp_turn_runner_st *pstR = NULL;

  (void)pcOriginDeviceID;
  (void)pvUser;
  if ((DM_TRUE != g_stAcpMgr.bInited) ||
      (((NULL == pcTurnUID) || ('\0' == pcTurnUID[0])) &&
       ((NULL == pcBotUid) || ('\0' == pcBotUid[0])) && (i64OriginTurnID <= 0)))
  {
    return DM_INVALID;
  }
  /* BF-638 对称 steer：不再校验 origin_device_id 独占归属，优先按 turn_uid 其次 bot_uid 匹配 */
  pstR = bf_acp__find_steer_remote_runner(pcTurnUID, i64OriginTurnID, pcBotUid);
  if (NULL == pstR)
  {
    return DM_NOT_FOUND;
  }
  bf_acp__rstream_flush(pstR);
  bf_acp__reset_runner_segment_bufs(
      pstR, (pstR->u32SlotID > 0u) ? bf_acp__slot_by_id(pstR->u32SlotID) : NULL, DM_FALSE);
  return bf_acp__steer_runner_slot(pstR, pcPrompt, pcAttachJson);
}
