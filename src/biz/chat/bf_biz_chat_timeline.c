/**
 ******************************************************************************
 * @file    bf_biz_chat_timeline.c
 * @brief   BF-497 单轮穿插时间线 blocks_json 归一化/读写/推送与 finished_at_ms，
 *          以及 BF-479 同会话隔离引用上下文（发送者 + 240 码点摘录）加载。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.timeline"

#include "bf_biz_chat_priv.h"
#include "common/bf_common_util.h"

#include <dm.h>
#include <dm/json.h>
#include <dm/log.h>

#include <math.h>
#include <stdio.h>
#include <string.h>

#define BF_CHAT_REPLY_REF_RUNES 240u
#define BF_CHAT_TOOL_SUMMARY_MAX 512u
#define BF_CHAT_TL_TEXT_BUDGET (480u * 1024u)

typedef struct bf_tl_norm_blk
{
  char acKind[16];
  char *pcText;
  size_t uTextLen;
  int64 i64Ms;
  char acToolID[128];
  char acToolName[512];
  char acStatus[16];
  char acSummary[BF_CHAT_TOOL_SUMMARY_MAX + 1u];
} bf_tl_norm_blk_st;

static const char *bf_tl__norm_tool_status(dm_in const char *pcRaw)
{
  if ((NULL == pcRaw) || ('\0' == pcRaw[0]))
  {
    return "done";
  }
  if (0 == strcmp(pcRaw, "running"))
  {
    return "running";
  }
  if ((0 == strcmp(pcRaw, "error")) || (0 == strcmp(pcRaw, "failed")) ||
      (0 == strcmp(pcRaw, "aborted")) || (0 == strcmp(pcRaw, "cancelled")))
  {
    return "error";
  }
  return "done";
}

static void bf_tl__free_norm_blks(dm_io bf_tl_norm_blk_st *pastBlks, dm_in uint32 u32Cnt)
{
  uint32 u32I = 0u;
  if (NULL == pastBlks)
  {
    return;
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (NULL != pastBlks[u32I].pcText)
    {
      dm_free_tag(pastBlks[u32I].pcText);
      pastBlks[u32I].pcText = NULL;
    }
  }
  dm_free_tag(pastBlks);
}

static int bf_tl__append_blk_text(dm_io bf_tl_norm_blk_st *pstBlk, dm_in const char *pcText,
                                  dm_io size_t *puBudgetLeft)
{
  size_t uAdd = 0u;
  size_t uSafe = 0u;
  char *pcNew = NULL;

  if ((NULL == pcText) || ('\0' == pcText[0]) || (0u == *puBudgetLeft))
  {
    return DM_OK;
  }
  uAdd = strlen(pcText);
  uSafe = bf_chat__utf8_safe_len(pcText, uAdd, *puBudgetLeft);
  if (0u == uSafe)
  {
    return DM_OK;
  }
  if (NULL == pstBlk->pcText)
  {
    pcNew = (char *)dm_malloc_tag(uSafe + 1u, DM_MEM_TAG_SCENARIO);
  }
  else
  {
    pcNew = (char *)dm_realloc_tag(pstBlk->pcText, pstBlk->uTextLen + uSafe + 1u);
  }
  if (NULL == pcNew)
  {
    return DM_ALLOC;
  }
  memcpy(pcNew + pstBlk->uTextLen, pcText, uSafe);
  pstBlk->uTextLen += uSafe;
  pcNew[pstBlk->uTextLen] = '\0';
  pstBlk->pcText = pcNew;
  *puBudgetLeft -= uSafe;
  return DM_OK;
}

static const char *bf_tl__arr_str(dm_in const dm_json_val_t *pstRoot, dm_in uint32 u32Idx,
                                  dm_in const char *pcField, dm_in const char *pcDef)
{
  char acPtr[48];
  (void)snprintf(acPtr, sizeof(acPtr), "/%u/%s", u32Idx, pcField);
  return dm_json_str(pstRoot, acPtr, pcDef);
}

static int64 bf_tl__arr_i64(dm_in const dm_json_val_t *pstRoot, dm_in uint32 u32Idx,
                            dm_in const char *pcField, dm_in int64 i64Def)
{
  char acPtr[48];
  (void)snprintf(acPtr, sizeof(acPtr), "/%u/%s", u32Idx, pcField);
  return dm_json_int(pstRoot, acPtr, i64Def);
}

static void bf_tl__fill_tool_blk(dm_in const dm_json_val_t *pstRoot, dm_in uint32 u32Idx,
                                 dm_out bf_tl_norm_blk_st *pstDst)
{
  const char *pcTid = bf_tl__arr_str(pstRoot, u32Idx, "tool_id", "");
  const char *pcName = bf_tl__arr_str(pstRoot, u32Idx, "name", "");
  const char *pcStat = bf_tl__arr_str(pstRoot, u32Idx, "status", "done");
  const char *pcSum = bf_tl__arr_str(pstRoot, u32Idx, "summary", NULL);
  size_t uSafe = 0u;

  if ((NULL == pcSum) || ('\0' == pcSum[0]))
  {
    pcSum = bf_tl__arr_str(pstRoot, u32Idx, "title", NULL);
  }
  if ((NULL == pcSum) || ('\0' == pcSum[0]))
  {
    pcSum = bf_tl__arr_str(pstRoot, u32Idx, "detail", "");
  }
  bf_chat__copy_str(pstDst->acKind, sizeof(pstDst->acKind), "tool");
  bf_chat__copy_str(pstDst->acToolID, sizeof(pstDst->acToolID), pcTid);
  bf_chat__copy_str(pstDst->acToolName, sizeof(pstDst->acToolName), pcName);
  bf_chat__copy_str(pstDst->acStatus, sizeof(pstDst->acStatus), bf_tl__norm_tool_status(pcStat));
  uSafe = bf_chat__utf8_safe_len(pcSum, strlen(pcSum), BF_CHAT_TOOL_SUMMARY_MAX);
  if (uSafe > 0u)
  {
    memcpy(pstDst->acSummary, pcSum, uSafe);
  }
  pstDst->acSummary[uSafe] = '\0';
}

static int bf_tl__parse_blks(dm_in const dm_json_val_t *pstRoot, dm_out bf_tl_norm_blk_st *pastBlks,
                             dm_out uint32 *pu32CntOut)
{
  uint32 u32Idx = 0u;
  uint32 u32Cnt = 0u;
  size_t uBudget = BF_CHAT_TL_TEXT_BUDGET;
  int iRc = DM_OK;

  *pu32CntOut = 0u;
  for (u32Idx = 0u; (DM_OK == iRc) && (u32Idx < BF_CHAT_BLOCKS_MAX * 2u); u32Idx++)
  {
    const char *pcKind = bf_tl__arr_str(pstRoot, u32Idx, "kind", NULL);
    if (NULL == pcKind)
    {
      break;
    }
    if ((0 == strcmp(pcKind, "thinking")) || (0 == strcmp(pcKind, "text")))
    {
      const char *pcText = bf_tl__arr_str(pstRoot, u32Idx, "text", "");
      int64 i64Ms = bf_tl__arr_i64(pstRoot, u32Idx, "ms", 0);
      if ((u32Cnt > 0u) && (0 == strcmp(pastBlks[u32Cnt - 1u].acKind, pcKind)))
      {
        if (i64Ms > 0)
        {
          pastBlks[u32Cnt - 1u].i64Ms += i64Ms;
        }
        iRc = bf_tl__append_blk_text(&pastBlks[u32Cnt - 1u], pcText, &uBudget);
        continue;
      }
      if (u32Cnt >= BF_CHAT_BLOCKS_MAX)
      {
        break;
      }
      bf_chat__copy_str(pastBlks[u32Cnt].acKind, sizeof(pastBlks[0].acKind), pcKind);
      pastBlks[u32Cnt].i64Ms = (i64Ms > 0) ? i64Ms : 0;
      iRc = bf_tl__append_blk_text(&pastBlks[u32Cnt], pcText, &uBudget);
      u32Cnt++;
    }
    else if (0 == strcmp(pcKind, "tool"))
    {
      if (u32Cnt >= BF_CHAT_BLOCKS_MAX)
      {
        break;
      }
      bf_tl__fill_tool_blk(pstRoot, u32Idx, &pastBlks[u32Cnt]);
      u32Cnt++;
    }
  }
  *pu32CntOut = u32Cnt;
  return iRc;
}

static int bf_tl__serialize_one_blk(dm_io bf_chat_strbuf_st *pstSb, dm_in uint32 u32Seq,
                                    dm_in const bf_tl_norm_blk_st *pstBlk)
{
  char acHead[96];
  int iRc = DM_OK;

  (void)snprintf(acHead, sizeof(acHead), "%s{\"seq\":%u,\"kind\":\"", (u32Seq > 0u) ? "," : "",
                 u32Seq);
  iRc = bf_chat__sb_append_cstr(pstSb, acHead);
  if (DM_OK == iRc)
  {
    iRc = bf_chat__sb_append_json_escaped(pstSb, pstBlk->acKind);
  }
  if ((DM_OK == iRc) && (0 == strcmp(pstBlk->acKind, "tool")))
  {
    bf_chat_step_class_st stCls;
    const char *pcProbe = ('\0' != pstBlk->acToolName[0]) ? pstBlk->acToolName : pstBlk->acSummary;
    (void)bf_chat_classify_step_kind("tool", pcProbe, &stCls);
    if (DM_OK == iRc)
      iRc = bf_chat__sb_append_cstr(pstSb, "\",\"step_kind\":\"");
    if (DM_OK == iRc)
      iRc = bf_chat__sb_append_json_escaped(pstSb, stCls.acCategory);
    if ((DM_OK == iRc) && ('\0' != stCls.acMcpServer[0]))
    {
      iRc = bf_chat__sb_append_cstr(pstSb, "\",\"mcp_server\":\"");
      if (DM_OK == iRc)
        iRc = bf_chat__sb_append_json_escaped(pstSb, stCls.acMcpServer);
    }
    if ((DM_OK == iRc) && ('\0' != stCls.acImagePath[0]))
    {
      iRc = bf_chat__sb_append_cstr(pstSb, "\",\"image_path\":\"");
      if (DM_OK == iRc)
        iRc = bf_chat__sb_append_json_escaped(pstSb, stCls.acImagePath);
    }
    if (DM_OK == iRc)
      iRc = bf_chat__sb_append_cstr(pstSb, "\",\"tool_id\":\"");
    if (DM_OK == iRc)
      iRc = bf_chat__sb_append_json_escaped(pstSb, pstBlk->acToolID);
    if (DM_OK == iRc)
      iRc = bf_chat__sb_append_cstr(pstSb, "\",\"name\":\"");
    if (DM_OK == iRc)
      iRc = bf_chat__sb_append_json_escaped(pstSb, pstBlk->acToolName);
    if (DM_OK == iRc)
      iRc = bf_chat__sb_append_cstr(pstSb, "\",\"status\":\"");
    if (DM_OK == iRc)
      iRc = bf_chat__sb_append_json_escaped(pstSb, pstBlk->acStatus);
    if (DM_OK == iRc)
      iRc = bf_chat__sb_append_cstr(pstSb, "\",\"summary\":\"");
    if (DM_OK == iRc)
      iRc = bf_chat__sb_append_json_escaped(pstSb, pstBlk->acSummary);
    if (DM_OK == iRc)
      iRc = bf_chat__sb_append_cstr(pstSb, "\"}");
    return iRc;
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__sb_append_cstr(pstSb, "\",\"step_kind\":\"");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__sb_append_json_escaped(pstSb, pstBlk->acKind);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__sb_append_cstr(pstSb, "\",\"text\":\"");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__sb_append_json_escaped(pstSb, (NULL != pstBlk->pcText) ? pstBlk->pcText : "");
  }
  if ((DM_OK == iRc) && (0 == strcmp(pstBlk->acKind, "thinking")) && (pstBlk->i64Ms > 0))
  {
    (void)snprintf(acHead, sizeof(acHead), "\",\"ms\":%lld}", (long long)pstBlk->i64Ms);
    return bf_chat__sb_append_cstr(pstSb, acHead);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__sb_append_cstr(pstSb, "\"}");
  }
  return iRc;
}

static int bf_tl__serialize_blks(dm_in const bf_tl_norm_blk_st *pastBlks, dm_in uint32 u32Cnt,
                                 dm_out char **ppcOutJson)
{
  bf_chat_strbuf_st stSb;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  bf_chat__sb_init(&stSb);
  iRc = bf_chat__sb_append_cstr(&stSb, "[");
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Cnt); u32I++)
  {
    iRc = bf_tl__serialize_one_blk(&stSb, u32I, &pastBlks[u32I]);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__sb_append_cstr(&stSb, "]");
  }
  if ((DM_OK != iRc) || (NULL == stSb.pcBuf))
  {
    bf_chat__sb_free(&stSb);
    return (DM_OK != iRc) ? iRc : DM_ALLOC;
  }
  if (stSb.uLen > BF_CHAT_BLOCKS_JSON_MAX)
  {
    bf_chat__sb_free(&stSb);
    *ppcOutJson = bf_chat__strdup("[]");
    return (NULL != *ppcOutJson) ? DM_OK : DM_ALLOC;
  }
  *ppcOutJson = stSb.pcBuf;
  return DM_OK;
}

int bf_chat_timeline_normalize_blocks(dm_in const char *pcRawJson, dm_out char **ppcOutJson)
{
  dm_json_doc_t *pstDoc = NULL;
  bf_tl_norm_blk_st *pastBlks = NULL;
  uint32 u32Cnt = 0u;
  int iErr = DM_OK;
  int iRc = DM_OK;

  if (NULL == ppcOutJson)
  {
    return DM_INVALID;
  }
  *ppcOutJson = NULL;
  if ((NULL == pcRawJson) || ('[' != pcRawJson[0]))
  {
    *ppcOutJson = bf_chat__strdup("[]");
    return (NULL != *ppcOutJson) ? DM_OK : DM_ALLOC;
  }
  pstDoc = dm_json_read(pcRawJson, strlen(pcRawJson), BF_CHAT_BLOCKS_JSON_MAX * 2u, &iErr);
  if (NULL == pstDoc)
  {
    *ppcOutJson = bf_chat__strdup("[]");
    return (NULL != *ppcOutJson) ? DM_OK : DM_ALLOC;
  }
  pastBlks = (bf_tl_norm_blk_st *)dm_calloc_tag(BF_CHAT_BLOCKS_MAX, sizeof(*pastBlks),
                                                DM_MEM_TAG_SCENARIO);
  if (NULL == pastBlks)
  {
    dm_json_doc_free(pstDoc);
    return DM_ALLOC;
  }
  iRc = bf_tl__parse_blks(dm_json_doc_root(pstDoc), pastBlks, &u32Cnt);
  dm_json_doc_free(pstDoc);
  if (DM_OK == iRc)
  {
    iRc = bf_tl__serialize_blks(pastBlks, u32Cnt, ppcOutJson);
  }
  bf_tl__free_norm_blks(pastBlks, u32Cnt);
  return iRc;
}

void bf_chat__timeline_fill_msg_cols(dm_in dm_stmt_st *pstStmt, dm_in int iBlocksCol,
                                     dm_in int iFinishedCol, dm_io bf_chat_msg_st *pstMsg)
{
  const char *pcBlk = NULL;
  if ((NULL == pstStmt) || (NULL == pstMsg))
  {
    return;
  }
  pcBlk = dm_db_col_text(pstStmt, iBlocksCol);
  if ((NULL == pcBlk) || ('[' != pcBlk[0]))
  {
    pstMsg->pcBlocksJson = bf_chat__strdup("[]");
  }
  else
  {
    pstMsg->pcBlocksJson = bf_chat__strdup(pcBlk);
  }
  pstMsg->i64FinishedAtMs = dm_db_col_int64(pstStmt, iFinishedCol);
}

void bf_chat__timeline_parse_finish_usage(dm_in const char *pcUsageJson, dm_in int64 i64DefElapsed,
                                          dm_out bf_chat_finish_usage_parsed_st *pstOut)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstUDoc = NULL;
  const dm_json_val_t *pstURoot = NULL;
  int64 i64UElapsed = 0;
  const char *pcSrc = NULL;

  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->i64OutElapsed = i64DefElapsed;
  pstOut->i64UsedTok = -1;
  bf_chat__copy_str(pstOut->acCtxSrc, sizeof(pstOut->acCtxSrc), "none");
  if ((NULL == pcUsageJson) || ('{' != pcUsageJson[0]))
  {
    return;
  }
  pstUDoc = dm_json_read(pcUsageJson, strlen(pcUsageJson), 0u, &iErr);
  if (NULL == pstUDoc)
  {
    return;
  }
  pstURoot = dm_json_doc_root(pstUDoc);
  i64UElapsed = dm_json_int(pstURoot, "/elapsed_ms", 0);
  pcSrc = dm_json_str(pstURoot, "/context_source", "");
  if (i64UElapsed > 0)
  {
    pstOut->i64OutElapsed = i64UElapsed;
  }
  pstOut->i64Ttft = dm_json_int(pstURoot, "/ttft_ms", 0);
  if (pstOut->i64Ttft < 0)
  {
    pstOut->i64Ttft = 0;
  }
  pstOut->i64InTok = dm_json_int(pstURoot, "/input_tokens", 0);
  if (pstOut->i64InTok < 0)
  {
    pstOut->i64InTok = 0;
  }
  pstOut->i64OutTok = dm_json_int(pstURoot, "/output_tokens", 0);
  if (pstOut->i64OutTok < 0)
  {
    pstOut->i64OutTok = 0;
  }
  pstOut->i64CachedInTok = dm_json_int(pstURoot, "/cached_input_tokens", -1);
  if (pstOut->i64CachedInTok < 0)
  {
    pstOut->i64CachedInTok = dm_json_int(pstURoot, "/cache_read_tokens", 0);
  }
  if (pstOut->i64CachedInTok < 0)
  {
    pstOut->i64CachedInTok = 0;
  }
  pstOut->i64UsedTok = dm_json_int(pstURoot, "/used_tokens", -1);
  pstOut->u64CtxWin = dm_json_u64(pstURoot, "/context_window", 0u);
  if ('\0' != pcSrc[0])
  {
    bf_chat__copy_str(pstOut->acCtxSrc, sizeof(pstOut->acCtxSrc), pcSrc);
  }
  if (pstOut->i64UsedTok >= 0)
  {
    pstOut->bCtxKnown = ((pstOut->i64UsedTok > 0) || (0 == strcmp(pstOut->acCtxSrc, "compacted")))
                            ? DM_TRUE
                            : DM_FALSE;
  }
  pstOut->dOutTps = dm_json_double(pstURoot, "/output_tps", 0.0);
  if ((!isfinite(pstOut->dOutTps)) || (pstOut->dOutTps < 0.0))
  {
    pstOut->dOutTps = 0.0;
  }
  pstOut->dCacheHit = dm_json_double(pstURoot, "/cache_hit_rate", 0.0);
  if ((!isfinite(pstOut->dCacheHit)) || (pstOut->dCacheHit < 0.0))
  {
    pstOut->dCacheHit = 0.0;
  }
  if (pstOut->dCacheHit > 1.0)
  {
    pstOut->dCacheHit = 1.0;
  }
  {
    const char *pcAr = dm_json_str(pstURoot, "/abort_reason", "");
    if ((NULL != pcAr) && ('\0' != pcAr[0]))
    {
      bf_chat__copy_str(pstOut->acAbortReason, sizeof(pstOut->acAbortReason), pcAr);
    }
  }
  dm_json_doc_free(pstUDoc);
}

static int bf_tl__append_replaced_id(dm_io bf_chat_strbuf_st *pstSb, dm_in int64 i64RepID)
{
  char acRep[48];
  if (i64RepID <= 0)
    return DM_OK;
  (void)snprintf(acRep, sizeof(acRep), ",\"replaced_msg_id\":%lld", (long long)i64RepID);
  return bf_chat__sb_append_cstr(pstSb, acRep);
}

void bf_chat__timeline_emit_finish_msg_push(dm_in const bf_chat_finish_push_meta_st *pstMeta)
{
  bf_chat_strbuf_st stMsgSb;
  bf_chat_notice_class_st stNotice;
  char acHead[512];
  const char *pcBlk = NULL;
  const char *pcCard = NULL;
  const char *pcEff = NULL;
  bool_t bCanW = DM_FALSE;
  bool_t bCanP = DM_FALSE;

  if (NULL == pstMeta)
    return;
  pcBlk = ((NULL != pstMeta->pcBlocksJson) && ('[' == pstMeta->pcBlocksJson[0]))
              ? pstMeta->pcBlocksJson
              : "[]";
  pcCard = ((NULL != pstMeta->pcCardJson) && ('\0' != pstMeta->pcCardJson[0])) ? pstMeta->pcCardJson
                                                                               : "{}";
  pcEff =
      bf_chat_project_effective_qstate(BF_QSTATE_SENT, pstMeta->i64ConvID, pstMeta->i64ReplyMsgID,
                                       pstMeta->pcStatus, DM_FALSE, &bCanW, &bCanP);
  (void)bf_chat_classify_notice_kind("bot", "text", pstMeta->pcReplyText, pcCard, &stNotice);
  bf_chat__sb_init(&stMsgSb);
  (void)snprintf(
      acHead, sizeof(acHead),
      "{\"event\":\"msg_created\",\"kind\":\"msg_created\",\"id\":%lld,\"msg_id\":%lld,"
      "\"conv_id\":%lld,\"conv_seq\":%lld,\"sender_type\":\"bot\",\"sender_bot_id\":%lld,"
      "\"msg_kind\":\"text\",\"queue_state\":\"%s\",\"effective_queue_state\":\"%s\","
      "\"can_withdraw\":%s,\"can_promote\":%s,\"reply_to_msg_id\":%lld,"
      "\"turn_id\":%lld,\"created_ms\":%lld,\"finished_at_ms\":%lld,\"thinking_ms\":%lld,"
      "\"elapsed_ms\":%lld,\"msg_uid\":\"",
      (long long)pstMeta->i64ReplyMsgID, (long long)pstMeta->i64ReplyMsgID,
      (long long)pstMeta->i64ConvID, (long long)pstMeta->i64ReplySeq, (long long)pstMeta->i64BotID,
      pcEff, pcEff, bCanW ? "true" : "false", bCanP ? "true" : "false",
      (long long)pstMeta->i64ReplyToMsgID, (long long)pstMeta->i64TurnID,
      (long long)pstMeta->i64CreatedMs, (long long)pstMeta->i64FinishedAtMs,
      (long long)((pstMeta->i64ThinkingMs > 0) ? pstMeta->i64ThinkingMs : 0),
      (long long)pstMeta->i64ElapsedMs);
  if ((DM_OK == bf_chat__sb_append_cstr(&stMsgSb, acHead)) &&
      (DM_OK == bf_chat__sb_append_json_escaped(
                    &stMsgSb, (NULL != pstMeta->pcReplyUid) ? pstMeta->pcReplyUid : "")) &&
      (DM_OK == bf_chat__sb_append_cstr(&stMsgSb, "\",\"turn_uid\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(
                    &stMsgSb, (NULL != pstMeta->pcTurnUid) ? pstMeta->pcTurnUid : "")) &&
      (DM_OK == bf_chat__sb_append_cstr(&stMsgSb, "\",\"status\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(
                    &stMsgSb, (NULL != pstMeta->pcStatus) ? pstMeta->pcStatus : "done")) &&
      (DM_OK == bf_chat__sb_append_cstr(&stMsgSb, "\",\"body_text\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(
                    &stMsgSb, (NULL != pstMeta->pcReplyText) ? pstMeta->pcReplyText : "")) &&
      (DM_OK == bf_chat__sb_append_cstr(&stMsgSb, "\",\"thinking\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(
                    &stMsgSb, (NULL != pstMeta->pcThinkingText) ? pstMeta->pcThinkingText : "")) &&
      (DM_OK == bf_chat__sb_append_cstr(&stMsgSb, "\",\"blocks_json\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stMsgSb, pcBlk)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stMsgSb, "\",\"card_json\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stMsgSb, pcCard)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stMsgSb, "\",\"attachments_json\":\"[]\"")))
  {
    bf_chat_timeline_append_notice_fields(&stMsgSb, &stNotice);
    if ((DM_OK == bf_tl__append_replaced_id(&stMsgSb, pstMeta->i64ReplacedMsgID)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stMsgSb, "}")))
      bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "turn.finish", stMsgSb.pcBuf);
  }
  bf_chat__sb_free(&stMsgSb);
  if ((NULL != pstMeta->pcReplyUid) && ('\0' != pstMeta->pcReplyUid[0]))
    bf_chat__notify_sync_change("msg", pstMeta->pcReplyUid, NULL);
}

void bf_chat__timeline_extract_err(dm_in const char *pcStatus, dm_in const char *pcReplyText,
                                   dm_out const char **ppcErrCodeOut,
                                   dm_out const char **ppcErrMsgOut)
{
  const char *pcMsg = "";
  const char *pcCode = "";

  if ((NULL != pcStatus) && (0 == strcmp(pcStatus, "error")))
  {
    const char *pcTag = "[ACP Error] ";
    const char *pcFound = NULL;
    const char *pcNext = NULL;

    pcMsg = ((NULL != pcReplyText) && ('\0' != pcReplyText[0])) ? pcReplyText : "unknown error";
    pcFound = strstr(pcMsg, pcTag);
    while (NULL != pcFound)
    {
      pcNext = strstr(pcFound + 12, pcTag);
      if (NULL == pcNext)
      {
        pcMsg = pcFound + 12;
        break;
      }
      pcFound = pcNext;
    }
    if ('\0' == pcMsg[0])
      pcMsg = "unknown error";
    if ((DM_TRUE == bf_contains_ci(pcMsg, "executable not found")) ||
        (DM_TRUE == bf_contains_ci(pcMsg, "BIN_MISSING")))
      pcCode = "CLI_NOT_FOUND";
    else if ((DM_TRUE == bf_contains_ci(pcMsg, "auth")) ||
             (DM_TRUE == bf_contains_ci(pcMsg, "login")) ||
             (DM_TRUE == bf_contains_ci(pcMsg, "401")))
      pcCode = "AUTH_REQUIRED";
    else if ((DM_TRUE == bf_contains_ci(pcMsg, "exited")) ||
             (DM_TRUE == bf_contains_ci(pcMsg, "disconnect")) ||
             (DM_TRUE == bf_contains_ci(pcMsg, "pipe")) ||
             (DM_TRUE == bf_contains_ci(pcMsg, "closed")))
      pcCode = "DISCONNECTED";
    else
      pcCode = "ACP_TURN_ERROR";
  }
  if (NULL != ppcErrCodeOut)
    *ppcErrCodeOut = pcCode;
  if (NULL != ppcErrMsgOut)
    *ppcErrMsgOut = pcMsg;
}

void bf_chat__timeline_emit_turn_finish_stream(
    dm_in int64 i64ConvID, dm_in int64 i64BotID, dm_in int64 i64TurnID,
    dm_in const char *pcTurnUidOpt, dm_in int64 i64ReplyMsgID, dm_in int64 i64ReplySeq,
    dm_in int64 i64ReplacedMsgID, dm_in int64 i64FinishedAtMs, dm_in int64 i64ThinkingMs,
    dm_in const char *pcStatus, dm_in const char *pcReplyText,
    dm_in const bf_chat_finish_usage_parsed_st *pstU)
{
  bf_chat_strbuf_st stSb;
  char acHead[640];
  const char *pcTermKind = "done";
  const char *pcErrCode = "";
  const char *pcErrMsg = "";

  if (NULL == pstU)
    return;
  if ((NULL != pcStatus) && (0 == strcmp(pcStatus, "aborted")))
    pcTermKind = "cancelled";
  else if ((NULL != pcStatus) && (0 == strcmp(pcStatus, "error")))
  {
    pcTermKind = "error";
    bf_chat__timeline_extract_err(pcStatus, pcReplyText, &pcErrCode, &pcErrMsg);
  }
  bf_chat__sb_init(&stSb);
  (void)snprintf(
      acHead, sizeof(acHead),
      "{\"kind\":\"%s\",\"conv_id\":%lld,\"bot_id\":%lld,\"turn_id\":%lld,\"msg_id\":%lld,"
      "\"conv_seq\":%lld,\"finished_at_ms\":%lld,\"elapsed_ms\":%lld,\"thinking_ms\":%lld,"
      "\"ttft_ms\":%lld,\"output_tps\":%.2f,\"cache_hit_rate\":%.4f,\"input_tokens\":%lld,"
      "\"output_tokens\":%lld,\"cached_input_tokens\":%lld,\"used_tokens\":%llu,"
      "\"context_window\":%llu,\"context_source\":\"%s\",\"context_known\":%s,"
      "\"turn_uid\":\"",
      pcTermKind, (long long)i64ConvID, (long long)i64BotID, (long long)i64TurnID,
      (long long)i64ReplyMsgID, (long long)i64ReplySeq, (long long)i64FinishedAtMs,
      (long long)pstU->i64OutElapsed, (long long)((i64ThinkingMs > 0) ? i64ThinkingMs : 0),
      (long long)pstU->i64Ttft, pstU->dOutTps, pstU->dCacheHit, (long long)pstU->i64InTok,
      (long long)pstU->i64OutTok, (long long)pstU->i64CachedInTok,
      (unsigned long long)((pstU->i64UsedTok > 0) ? pstU->i64UsedTok : 0),
      (unsigned long long)pstU->u64CtxWin, pstU->acCtxSrc,
      (DM_TRUE == pstU->bCtxKnown) ? "true" : "false");
  if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acHead)) &&
      (DM_OK ==
       bf_chat__sb_append_json_escaped(&stSb, (NULL != pcTurnUidOpt) ? pcTurnUidOpt : "")) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"error_code\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pcErrCode)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"error_message\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pcErrMsg)))
  {
    const char *pcAr = pstU->acAbortReason;
    int iOk = DM_OK;
    if (('\0' == pcAr[0]) && (NULL != pcStatus))
    {
      if (0 == strcmp(pcStatus, "aborted"))
        pcAr = "user_stop";
      else if (0 == strcmp(pcStatus, "error"))
        pcAr = (0 == strcmp(pcErrCode, "DISCONNECTED")) ? "network_error" : "exec_crash";
    }
    if ('\0' != pcAr[0])
    {
      iOk = bf_chat__sb_append_cstr(&stSb, "\",\"abort_reason\":\"");
      if (DM_OK == iOk)
        iOk = bf_chat__sb_append_json_escaped(&stSb, pcAr);
    }
    if (DM_OK == iOk)
      iOk = bf_chat__sb_append_cstr(&stSb, "\"");
    if (DM_OK == iOk)
      iOk = bf_tl__append_replaced_id(&stSb, i64ReplacedMsgID);
    if ((DM_OK == iOk) && (DM_OK == bf_chat__sb_append_cstr(&stSb, "}")))
      bf_chat__emit_push(BF_CHAT_TOPIC_TURN_STREAM, "turn.finish", stSb.pcBuf);
  }
  bf_chat__sb_free(&stSb);
}

/* ======================== BF-479: 同会话引用上下文加载 ======================== */

static void bf_tl__compact_ref_preview(dm_in const char *pcBody, dm_in const char *pcAttachJson,
                                       dm_out char *pcOut, dm_in size_t uCap)
{
  char acRaw[1024];
  size_t uI = 0u;
  size_t uO = 0u;
  bool_t bPrevSpace = DM_FALSE;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  pcOut[0] = '\0';
  if ((NULL != pcBody) && ('\0' != pcBody[0]))
  {
    bf_chat__utf8_prefix(pcBody, BF_CHAT_REPLY_REF_RUNES, acRaw, sizeof(acRaw));
    for (uI = 0u; ('\0' != acRaw[uI]) && ((uO + 1u) < uCap); uI++)
    {
      char cCh = acRaw[uI];
      if (('\r' == cCh) || ('\n' == cCh) || ('\t' == cCh))
      {
        cCh = ' ';
      }
      if (' ' == cCh)
      {
        if ((0u == uO) || (DM_TRUE == bPrevSpace))
        {
          continue;
        }
        bPrevSpace = DM_TRUE;
      }
      else
      {
        bPrevSpace = DM_FALSE;
      }
      pcOut[uO++] = cCh;
    }
    while ((uO > 0u) && (' ' == pcOut[uO - 1u]))
    {
      uO--;
    }
    pcOut[uO] = '\0';
  }
  if (('\0' == pcOut[0]) && (DM_TRUE == bf_chat__attachments_nonempty(pcAttachJson)))
  {
    bf_chat__copy_str(pcOut, uCap, "[\xE5\x90\xAB\xE9\x99\x84\xE4\xBB\xB6]");
  }
}

static void bf_tl__resolve_ref_sender(dm_in const char *pcSenderType, dm_in const char *pcBotName,
                                      dm_out char *pcSender, dm_in size_t uSenderCap)
{
  if ((NULL == pcSender) || (0u == uSenderCap))
  {
    return;
  }
  if ((NULL != pcSenderType) && (0 == strcmp(pcSenderType, "bot")))
  {
    bf_chat__copy_str(pcSender, uSenderCap,
                      ((NULL != pcBotName) && ('\0' != pcBotName[0])) ? pcBotName : "Bot");
  }
  else if ((NULL != pcSenderType) && (0 == strcmp(pcSenderType, "system")))
  {
    bf_chat__copy_str(pcSender, uSenderCap, "\xE7\xB3\xBB\xE7\xBB\x9F");
  }
  else
  {
    bf_chat__copy_str(pcSender, uSenderCap, "\xE7\x94\xA8\xE6\x88\xB7");
  }
}

int bf_chat__db_load_reply_ref(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                               dm_in int64 i64ReplyToID, dm_out int64 *pi64RefSeq,
                               dm_out char *pcSender, dm_in size_t uSenderCap,
                               dm_out char *pcPreview, dm_in size_t uPreviewCap)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if (NULL != pi64RefSeq)
  {
    *pi64RefSeq = 0;
  }
  if ((NULL != pcSender) && (uSenderCap > 0u))
  {
    pcSender[0] = '\0';
  }
  if ((NULL != pcPreview) && (uPreviewCap > 0u))
  {
    pcPreview[0] = '\0';
  }
  if ((NULL == pstDb) || (i64ConvID <= 0) || (i64ReplyToID <= 0))
  {
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT m.conv_seq, m.sender_type, COALESCE(b.name, ''), m.body_text, "
                   "       m.attachments_json "
                   "FROM chat_msg m "
                   "LEFT JOIN chat_bot b ON b.id = m.sender_bot_id "
                   "WHERE m.id=?1 AND m.conv_id=?2 AND m.queue_state != 'WITHDRAWN';",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ReplyToID);
  (void)dm_db_bind_int64(pstStmt, 2, i64ConvID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    if (NULL != pi64RefSeq)
    {
      *pi64RefSeq = dm_db_col_int64(pstStmt, 0);
    }
    bf_tl__resolve_ref_sender(dm_db_col_text(pstStmt, 1), dm_db_col_text(pstStmt, 2), pcSender,
                              uSenderCap);
    bf_tl__compact_ref_preview(dm_db_col_text(pstStmt, 3), dm_db_col_text(pstStmt, 4), pcPreview,
                               uPreviewCap);
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

/* ======================== BF-554: 0 DDL 持久化 fed_msg_ids 分段游标 ======================== */

static int64 bf_tl__parse_card_last_fed_id(dm_in const char *pcCardJson)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  int64 i64Last = 0;
  uint32 u32I = 0u;

  if ((NULL == pcCardJson) || ('{' != pcCardJson[0]))
    return 0;
  pstDoc = dm_json_read(pcCardJson, strlen(pcCardJson), 0u, NULL);
  if (NULL == pstDoc)
    return 0;
  pstR = dm_json_doc_root(pstDoc);
  for (u32I = 0u; u32I < BF_CHAT_BATCH_MSG_MAX; u32I++)
  {
    char acPtr[32];
    int64 i64Val = 0;
    (void)snprintf(acPtr, sizeof(acPtr), "/fed_msg_ids/%u", u32I);
    i64Val = dm_json_int(pstR, acPtr, -1);
    if (i64Val <= 0)
      break;
    i64Last = i64Val;
  }
  if (i64Last <= 0)
    i64Last = dm_json_int(pstR, "/fed_msg_range/last_id", 0);
  dm_json_doc_free(pstDoc);
  return (i64Last > 0) ? i64Last : 0;
}

int bf_chat__db_slice_turn_fed_msgs(dm_in dm_db_st *pstDb, dm_in int64 i64TurnID,
                                    dm_in int64 i64ConvID, dm_out int64 *pai64Out,
                                    dm_in uint32 u32Cap, dm_out uint32 *pu32OutCnt)
{
  dm_stmt_st *pstS = NULL;
  int64 i64LastClaimed = 0;
  char acFedJson[1024] = "[]";
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  if (NULL != pu32OutCnt)
    *pu32OutCnt = 0u;
  if ((NULL == pstDb) || (i64TurnID <= 0) || (NULL == pai64Out) || (0u == u32Cap))
    return DM_OK;
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT card_json FROM chat_msg "
                          "WHERE turn_id=?1 AND conv_id=?2 AND sender_type='bot' "
                          "AND msg_kind='text' ORDER BY conv_seq DESC LIMIT 1;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64TurnID);
    (void)dm_db_bind_int64(pstS, 2, i64ConvID);
    if (DM_DB_ROW == dm_db_step(pstS))
      i64LastClaimed = bf_tl__parse_card_last_fed_id(dm_db_col_text(pstS, 0));
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT fed_msg_ids_json FROM chat_turn WHERE id=?1;", &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64TurnID);
    if (DM_DB_ROW == dm_db_step(pstS))
      bf_chat__copy_str(acFedJson, sizeof(acFedJson), dm_db_col_text(pstS, 0));
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  pstDoc = dm_json_read(acFedJson, strlen(acFedJson), 0u, NULL);
  if (NULL == pstDoc)
    return DM_OK;
  pstR = dm_json_doc_root(pstDoc);
  for (u32I = 0u; (u32I < BF_CHAT_BATCH_MSG_MAX) && (u32Cnt < u32Cap); u32I++)
  {
    char acPtr[24];
    int64 i64ID = 0;
    bool_t bWithdrawn = DM_FALSE;
    bool_t bDup = DM_FALSE;
    uint32 u32K = 0u;
    (void)snprintf(acPtr, sizeof(acPtr), "/%u", u32I);
    i64ID = dm_json_int(pstR, acPtr, -1);
    if (i64ID <= 0)
      break;
    if (i64ID <= i64LastClaimed)
      continue;
    for (u32K = 0u; u32K < u32Cnt; u32K++)
    {
      if (pai64Out[u32K] == i64ID)
        bDup = DM_TRUE;
    }
    if (DM_TRUE == bDup)
      continue;
    if (DM_OK == dm_db_prep(pstDb, "SELECT queue_state FROM chat_msg WHERE id=?1;", &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, i64ID);
      if ((DM_DB_ROW == dm_db_step(pstS)) && (0 == strcmp(dm_db_col_text(pstS, 0), "WITHDRAWN")))
        bWithdrawn = DM_TRUE;
      dm_db_finalize(pstS);
      pstS = NULL;
    }
    if (DM_FALSE == bWithdrawn)
      pai64Out[u32Cnt++] = i64ID;
  }
  dm_json_doc_free(pstDoc);
  if (NULL != pu32OutCnt)
    *pu32OutCnt = u32Cnt;
  return DM_OK;
}

void bf_chat__format_fed_card_json(dm_in bool_t bSegment, dm_in const int64 *pai64Ids,
                                   dm_in uint32 u32Cnt, dm_out char *pcOut, dm_in size_t uCap)
{
  size_t uPos = 0u;
  uint32 u32I = 0u;

  if ((NULL == pcOut) || (uCap < 8u))
    return;
  if ((0u == u32Cnt) || (NULL == pai64Ids))
  {
    bf_chat__copy_str(pcOut, uCap, (DM_TRUE == bSegment) ? "{\"segment\":true}" : "{}");
    return;
  }
  uPos += (size_t)snprintf(pcOut + uPos, uCap - uPos, "{%s\"fed_msg_ids\":[",
                           (DM_TRUE == bSegment) ? "\"segment\":true," : "");
  for (u32I = 0u; (u32I < u32Cnt) && (uPos + 24u < uCap); u32I++)
  {
    uPos += (size_t)snprintf(pcOut + uPos, uCap - uPos, "%s%lld", (u32I > 0u) ? "," : "",
                             (long long)pai64Ids[u32I]);
  }
  (void)snprintf(pcOut + uPos, (uCap > uPos) ? (uCap - uPos) : 0u,
                 "],\"fed_msg_range\":{\"first_id\":%lld,\"last_id\":%lld,\"count\":%u}}",
                 (long long)pai64Ids[0], (long long)pai64Ids[u32Cnt - 1u], (unsigned)u32Cnt);
}

void bf_chat__inject_card_abort_reason(dm_in const char *pcStatus, dm_in const char *pcUsageJson,
                                       dm_in const char *pcReplyText, dm_io char *pcCard,
                                       dm_in size_t uCap)
{
  char acReason[32];
  size_t uLen = 0u;
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;

  acReason[0] = '\0';
  if ((NULL == pcCard) || (0u == uCap) || (NULL == pcStatus) ||
      ((0 != strcmp(pcStatus, "aborted")) && (0 != strcmp(pcStatus, "error"))))
  {
    return;
  }
  if ((NULL != pcUsageJson) && ('\0' != pcUsageJson[0]))
  {
    pstDoc = dm_json_read(pcUsageJson, strlen(pcUsageJson), 0u, &iErr);
    if (NULL != pstDoc)
    {
      const char *pcR = dm_json_str(dm_json_doc_root(pstDoc), "/abort_reason", "");
      if ((NULL != pcR) && ('\0' != pcR[0]))
        bf_chat__copy_str(acReason, sizeof(acReason), pcR);
      dm_json_doc_free(pstDoc);
    }
  }
  if ('\0' == acReason[0])
  {
    if (0 == strcmp(pcStatus, "aborted"))
    {
      bf_chat__copy_str(acReason, sizeof(acReason), "user_stop");
    }
    else
    {
      const char *pcErrCode = NULL;
      bf_chat__timeline_extract_err(pcStatus, pcReplyText, &pcErrCode, NULL);
      bf_chat__copy_str(acReason, sizeof(acReason),
                        ((NULL != pcErrCode) && (0 == strcmp(pcErrCode, "DISCONNECTED")))
                            ? "network_error"
                            : "exec_crash");
    }
  }
  uLen = strlen(pcCard);
  if ((uLen >= 2u) && ('{' == pcCard[0]) && ('}' == pcCard[uLen - 1u]) &&
      (NULL == strstr(pcCard, "abort_reason")))
  {
    if (2u == uLen)
      (void)snprintf(pcCard, uCap, "{\"abort_reason\":\"%s\"}", acReason);
    else if ((uLen + strlen(acReason) + 24u) < uCap)
      (void)snprintf(pcCard + (uLen - 1u), uCap - (uLen - 1u), ",\"abort_reason\":\"%s\"}",
                     acReason);
  }
}

void bf_chat__timeline_emit_turn_cancel_stream(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                               dm_in int64 i64TurnID, dm_in const char *pcTurnUid,
                                               dm_in int64 i64MsgID, dm_in int64 i64ElapsedMs)
{
  bf_chat_strbuf_st stSb;
  char acHead[256];
  char acTail[192];

  bf_chat__sb_init(&stSb);
  (void)snprintf(acHead, sizeof(acHead),
                 "{\"kind\":\"cancelled\",\"conv_id\":%lld,\"bot_id\":%lld,\"turn_id\":%lld,"
                 "\"turn_uid\":\"",
                 (long long)i64ConvID, (long long)i64BotID, (long long)i64TurnID);
  (void)snprintf(acTail, sizeof(acTail),
                 "\",\"msg_id\":%lld,\"elapsed_ms\":%lld,\"abort_reason\":\"user_stop\","
                 "\"error_code\":\"\",\"error_message\":\"\"}",
                 (long long)i64MsgID, (long long)i64ElapsedMs);
  if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acHead)) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, (NULL != pcTurnUid) ? pcTurnUid : "")) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, acTail)))
  {
    bf_chat__emit_push(BF_CHAT_TOPIC_TURN_STREAM, "turn.cancel", stSb.pcBuf);
  }
  bf_chat__sb_free(&stSb);
}

/* ======================== BF-869: 16-Enum Step & Notice Classifiers ======================== */

static bool_t bf_tl__is_wch(dm_in char cCh)
{
  return (((cCh >= 'a') && (cCh <= 'z')) || ((cCh >= 'A') && (cCh <= 'Z')) ||
          ((cCh >= '0') && (cCh <= '9')) || ('_' == cCh))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf_tl__has_word_ci(dm_in const char *pcHay, dm_in const char *pcWord)
{
  size_t uWLen = strlen(pcWord);
  const char *pcP = pcHay;

  if ((NULL == pcHay) || (0u == uWLen))
    return DM_FALSE;
  while (NULL != (pcP = bf_find_ci(pcP, pcWord)))
  {
    bool_t bLeft = (pcP == pcHay) || !bf_tl__is_wch(pcP[-1]);
    bool_t bRight = ('\0' == pcP[uWLen]) || !bf_tl__is_wch(pcP[uWLen]);
    if ((DM_TRUE == bLeft) && (DM_TRUE == bRight))
      return DM_TRUE;
    pcP++;
  }
  return DM_FALSE;
}

static bool_t bf_tl__has_ext_ci(dm_in const char *pcPath, dm_in const char *const *papcExts,
                                dm_in size_t uCnt)
{
  const char *pcDot = (NULL != pcPath) ? strrchr(pcPath, '.') : NULL;
  size_t uI = 0u;

  if ((NULL == pcDot) || ('\0' == pcDot[1]))
    return DM_FALSE;
  pcDot++;
  for (uI = 0u; uI < uCnt; uI++)
  {
    const char *pcA = pcDot;
    const char *pcB = papcExts[uI];
    while (('\0' != *pcA) && ('\0' != *pcB) && (bf_ascii_lower(*pcA) == bf_ascii_lower(*pcB)))
    {
      pcA++;
      pcB++;
    }
    if (('\0' == *pcA) && ('\0' == *pcB))
      return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf_tl__is_img_path(dm_in const char *pcPath)
{
  static const char *const s_apcImg[] = {"png", "jpg", "jpeg", "webp", "gif", "bmp", "svg", "avif"};
  return bf_tl__has_ext_ci(pcPath, s_apcImg, ARRAY_SIZE(s_apcImg));
}

static bool_t bf_tl__is_src_path(dm_in const char *pcPath)
{
  static const char *const s_apcSrc[] = {
      "c",   "h",   "cc",   "cpp",  "hpp",  "ts",   "tsx",   "js",    "jsx",  "mjs",   "cjs",
      "py",  "rs",  "go",   "java", "kt",   "dart", "sh",    "zsh",   "bash", "ps1",   "bat",
      "md",  "txt", "json", "toml", "yaml", "yml",  "xml",   "html",  "css",  "scss",  "svelte",
      "sql", "ini", "cfg",  "conf", "lock", "env",  "cmake", "proto", "diff", "patch", "log"};
  return bf_tl__has_ext_ci(pcPath, s_apcSrc, ARRAY_SIZE(s_apcSrc));
}

static bool_t bf_tl__extract_path(dm_in const char *pcTitle, dm_out char *pcOut, dm_in size_t uCap,
                                  dm_out bool_t *pbExplicitOut)
{
  static const char *const s_apcPre[] = {"file",
                                         "read_file",
                                         "view_file",
                                         "get-content",
                                         "\xE8\xAF\xBB\xE5\x8F\x96",
                                         "\xE6\x9F\xA5\xE7\x9C\x8B\xE6\x96\x87\xE4\xBB\xB6",
                                         "\xE6\x9F\xA5\xE7\x9C\x8B\xE5\x9B\xBE\xE5\x83\x8F",
                                         "\xE6\x9F\xA5\xE7\x9C\x8B\xE5\x9B\xBE\xE7\x89\x87"};
  const char *pcS = pcTitle;
  size_t uI = 0u;
  size_t uLen = 0u;

  pcOut[0] = '\0';
  *pbExplicitOut = DM_FALSE;
  if (NULL == pcS)
    return DM_FALSE;
  while ((' ' == *pcS) || ('\t' == *pcS))
    pcS++;
  for (uI = 0u; uI < ARRAY_SIZE(s_apcPre); uI++)
  {
    size_t uPL = strlen(s_apcPre[uI]);
    if (bf_mem_contains_ci(pcS, (strlen(pcS) >= uPL) ? uPL : 0u, s_apcPre[uI]))
    {
      const char *pcR = pcS + uPL;
      if ((' ' == *pcR) || (':' == *pcR) || ((0 == strncmp(pcR, "\xEF\xBC\x9A", 3u))))
      {
        pcR += (0 == strncmp(pcR, "\xEF\xBC\x9A", 3u)) ? 3u : 1u;
        while ((' ' == *pcR) || (':' == *pcR) || ('"' == *pcR) || ('\'' == *pcR) || ('`' == *pcR))
          pcR++;
        bf_chat__copy_str(pcOut, uCap, pcR);
        *pbExplicitOut = DM_TRUE;
        break;
      }
    }
  }
  if ((DM_FALSE == *pbExplicitOut) && (NULL == strchr(pcS, ' ')) &&
      ((NULL != strchr(pcS, '/')) || (NULL != strchr(pcS, '\\'))))
  {
    bf_chat__copy_str(pcOut, uCap, pcS);
  }
  uLen = strlen(pcOut);
  while ((uLen > 0u) &&
         ((' ' == pcOut[uLen - 1u]) || ('"' == pcOut[uLen - 1u]) || ('\'' == pcOut[uLen - 1u]) ||
          ('`' == pcOut[uLen - 1u]) || (')' == pcOut[uLen - 1u]) || (',' == pcOut[uLen - 1u])))
    pcOut[--uLen] = '\0';
  if ((0u == uLen) || bf_contains_ci(pcOut, "http://") || bf_contains_ci(pcOut, "https://"))
  {
    pcOut[0] = '\0';
    *pbExplicitOut = DM_FALSE;
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t bf_tl__match_git_cmd(dm_in const char *pcTitle)
{
  static const char *const s_apcSub[] = {"status", "diff", "commit", "push",  "pull",  "checkout",
                                         "branch", "log",  "stash",  "merge", "rebase"};
  const char *pcP = pcTitle;
  size_t uI = 0u;

  while (NULL != (pcP = bf_find_ci(pcP, "git")))
  {
    bool_t bLeft = (pcP == pcTitle) || !bf_tl__is_wch(pcP[-1]);
    if ((DM_TRUE == bLeft) && ((' ' == pcP[3]) || ('\t' == pcP[3])))
    {
      const char *pcQ = pcP + 3;
      while ((' ' == *pcQ) || ('\t' == *pcQ))
        pcQ++;
      for (uI = 0u; uI < ARRAY_SIZE(s_apcSub); uI++)
      {
        size_t uSL = strlen(s_apcSub[uI]);
        if (bf_mem_contains_ci(pcQ, (strlen(pcQ) >= uSL) ? uSL : 0u, s_apcSub[uI]) &&
            (('\0' == pcQ[uSL]) || !bf_tl__is_wch(pcQ[uSL])))
          return DM_TRUE;
      }
    }
    pcP++;
  }
  return DM_FALSE;
}

static bool_t bf_tl__any_ci(dm_in const char *pcHay, dm_in const char *const *papcK,
                            dm_in size_t uCnt)
{
  size_t uI = 0u;
  for (uI = 0u; uI < uCnt; uI++)
  {
    if (DM_TRUE == bf_contains_ci(pcHay, papcK[uI]))
      return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf_tl__any_word_ci(dm_in const char *pcHay, dm_in const char *const *papcK,
                                 dm_in size_t uCnt)
{
  size_t uI = 0u;
  for (uI = 0u; uI < uCnt; uI++)
  {
    if (DM_TRUE == bf_tl__has_word_ci(pcHay, papcK[uI]))
      return DM_TRUE;
  }
  return DM_FALSE;
}

static const char *bf_tl__classify_primary(dm_in const char *pcT, dm_in const char *pcPath,
                                           dm_io bf_chat_step_class_st *pstC)
{
  static const char *const s_apcMcp[] = {
      "windows-mcp", "search service", "mcp_", "mcp:", "mcp-", "snapshot", "click", "screenshot"};
  static const char *const s_apcEdit[] = {"edit",
                                          "write_file",
                                          "file_change",
                                          "apply_patch",
                                          "patch",
                                          "replace",
                                          "\xE7\xBC\x96\xE8\xBE\x91",
                                          "\xE4\xBF\xAE\xE6\x94\xB9\xE6\x96\x87\xE4\xBB\xB6",
                                          "\xE5\x86\x99\xE5\x85\xA5"};
  static const char *const s_apcWeb[] = {"search_web", "web_search", "http://",
                                         "https://",   "fetch",      "\xE7\xBD\x91\xE9\xA1\xB5"};
  static const char *const s_apcImgExt[] = {".png", ".jpg", ".jpeg", ".webp",
                                            ".gif", ".bmp", ".svg",  ".avif"};
  static const char *const s_apcSkill[] = {"skill.md", "\xE6\x8A\x80\xE8\x83\xBD"};
  static const char *const s_apcBrowser[] = {"browser", "chrome",
                                             "\xE6\xB5\x8F\xE8\xA7\x88\xE5\x99\xA8"};
  static const char *const s_apcApproval[] = {"approval", "permission", "\xE6\x89\xB9\xE5\x87\x86"};
  size_t uI = 0u;

  if (bf_tl__any_ci(pcT, s_apcMcp, ARRAY_SIZE(s_apcMcp)) || bf_tl__has_word_ci(pcT, "mcp"))
  {
    const char *pcSrv = bf_contains_ci(pcT, "windows-mcp")
                            ? "windows-mcp"
                            : (bf_contains_ci(pcT, "search service") ? "Search Service" : "MCP");
    bf_chat__copy_str(pstC->acMcpServer, sizeof(pstC->acMcpServer), pcSrv);
    return "mcp";
  }
  if (DM_TRUE == bf_tl__match_git_cmd(pcT))
    return "git";
  if (bf_tl__any_ci(pcT, s_apcEdit, ARRAY_SIZE(s_apcEdit)))
    return "edit_file";
  if (bf_tl__any_ci(pcT, s_apcWeb, ARRAY_SIZE(s_apcWeb)))
    return "web";
  if (('\0' != pcPath[0]) && (DM_TRUE == bf_tl__is_img_path(pcPath)))
  {
    bf_chat__copy_str(pstC->acImagePath, sizeof(pstC->acImagePath), pcPath);
    return "image";
  }
  if (bf_contains_ci(pcT, "image") || (NULL != strstr(pcT, "\xE5\x9B\xBE\xE5\x83\x8F")))
    return "image";
  for (uI = 0u; uI < ARRAY_SIZE(s_apcImgExt); uI++)
  {
    const char *pcE = bf_find_ci(pcT, s_apcImgExt[uI]);
    if ((NULL != pcE) && !bf_tl__is_wch(pcE[strlen(s_apcImgExt[uI])]))
      return "image";
  }
  if (bf_tl__any_ci(pcT, s_apcSkill, ARRAY_SIZE(s_apcSkill)))
    return "skill";
  if (bf_tl__any_ci(pcT, s_apcBrowser, ARRAY_SIZE(s_apcBrowser)))
    return "browser";
  if (bf_tl__any_ci(pcT, s_apcApproval, ARRAY_SIZE(s_apcApproval)))
    return "approval";
  return NULL;
}

static const char *bf_tl__classify_secondary(dm_in const char *pcT, dm_in const char *pcPath)
{
  static const char *const s_apcSubW[] = {"invoke_subagent", "define_subagent", "manage_subagents",
                                          "spawn_agent",     "subagent",        "agent_call"};
  static const char *const s_apcCmp[] = {"compact", "\xE5\x8E\x8B\xE7\xBC\xA9"};
  static const char *const s_apcSrch[] = {"grep", "select-string", "find_by_name", "search",
                                          "\xE6\x90\x9C\xE7\xB4\xA2"};
  static const char *const s_apcLs[] = {"get-childitem", "list_dir", "\xE5\x88\x97\xE5\x87\xBA"};
  static const char *const s_apcRead[] = {"read_file", "view_file", "get-content",
                                          "\xE8\xAF\xBB\xE5\x8F\x96",
                                          "\xE6\x9F\xA5\xE7\x9C\x8B\xE6\x96\x87\xE4\xBB\xB6"};
  static const char *const s_apcBg[] = {"daemon", "background",
                                        "\xE5\x90\x8E\xE5\x8F\xB0\xE7\xBB\x88\xE7\xAB\xAF"};
  static const char *const s_apcCmd[] = {"command_execution",
                                         "exec_command",
                                         "cmd",
                                         "shell",
                                         "powershell",
                                         "bash",
                                         "run_command",
                                         "get-location",
                                         "write-output",
                                         "\xE5\x91\xBD\xE4\xBB\xA4"};

  if (bf_tl__any_word_ci(pcT, s_apcSubW, ARRAY_SIZE(s_apcSubW)) ||
      (NULL != strstr(pcT, "\xE5\xAD\x90\xE4\xBB\xA3\xE7\x90\x86")))
    return "subagent";
  if (bf_tl__any_ci(pcT, s_apcCmp, ARRAY_SIZE(s_apcCmp)))
    return "compact";
  if (bf_tl__any_ci(pcT, s_apcSrch, ARRAY_SIZE(s_apcSrch)))
    return "search_code";
  if (bf_tl__any_ci(pcT, s_apcLs, ARRAY_SIZE(s_apcLs)) || bf_tl__has_word_ci(pcT, "ls") ||
      bf_tl__has_word_ci(pcT, "dir"))
    return "list_dir";
  if (bf_tl__any_ci(pcT, s_apcRead, ARRAY_SIZE(s_apcRead)) || bf_tl__has_word_ci(pcT, "read"))
    return "read_file";
  if (bf_tl__any_ci(pcT, s_apcBg, ARRAY_SIZE(s_apcBg)))
    return "bg_terminal";
  if (bf_tl__any_ci(pcT, s_apcCmd, ARRAY_SIZE(s_apcCmd)) || bf_tl__has_word_ci(pcT, "execute") ||
      bf_tl__has_word_ci(pcT, "exec"))
    return "command";
  if (('\0' != pcPath[0]) && (DM_TRUE == bf_tl__is_src_path(pcPath)))
    return "read_file";
  return "tool";
}

const char *bf_chat_classify_step_kind(dm_in const char *pcBlockKind, dm_in const char *pcToolName,
                                       dm_out bf_chat_step_class_st *pstOutOpt)
{
  bf_chat_step_class_st stLocal;
  char acPath[512];
  bool_t bExp = DM_FALSE;
  const char *pcCat = "tool";
  const char *pcT = (NULL != pcToolName) ? pcToolName : "";

  memset(&stLocal, 0, sizeof(stLocal));
  if ((NULL != pcBlockKind) &&
      ((0 == strcmp(pcBlockKind, "text")) || (0 == strcmp(pcBlockKind, "thinking"))))
  {
    pcCat = (0 == strcmp(pcBlockKind, "text")) ? "text" : "thinking";
  }
  else
  {
    (void)bf_tl__extract_path(pcT, acPath, sizeof(acPath), &bExp);
    if (DM_TRUE == bExp)
    {
      size_t uPL = strlen(acPath);
      if ((uPL >= 8u) && bf_contains_ci(acPath + uPL - 8u, "skill.md") &&
          ((8u == uPL) || ('/' == acPath[uPL - 9u]) || ('\\' == acPath[uPL - 9u])))
        pcCat = "skill";
      else if (DM_TRUE == bf_tl__is_img_path(acPath))
      {
        bf_chat__copy_str(stLocal.acImagePath, sizeof(stLocal.acImagePath), acPath);
        pcCat = "image";
      }
      else
        pcCat = "read_file";
    }
    else
    {
      pcCat = bf_tl__classify_primary(pcT, acPath, &stLocal);
      if (NULL == pcCat)
        pcCat = bf_tl__classify_secondary(pcT, acPath);
    }
  }
  bf_chat__copy_str(stLocal.acCategory, sizeof(stLocal.acCategory), pcCat);
  if (NULL != pstOutOpt)
    *pstOutOpt = stLocal;
  return pcCat;
}

int bf_chat_timeline_append_blocks_json(dm_io bf_jbuf_st *pstB, dm_in const char *pcBlocksJson)
{
  char *pcNorm = NULL;
  int iRc = DM_OK;
  if (NULL == pstB)
    return DM_INVALID;
  iRc = bf_chat_timeline_normalize_blocks(pcBlocksJson, &pcNorm);
  if (DM_OK != iRc)
    return bf_jbuf_append_s(pstB, "[]");
  iRc = bf_jbuf_append_s(pstB, (NULL != pcNorm) ? pcNorm : "[]");
  if (NULL != pcNorm)
    dm_free_tag(pcNorm);
  return iRc;
}

void bf_chat_timeline_append_notice_fields(dm_io bf_jbuf_st *pstB,
                                           dm_in const bf_chat_notice_class_st *pstCls)
{
  uint32 u32I = 0u;
  const bf_chat_batch_review_meta_st *pstR = NULL;

  if ((NULL == pstB) || (NULL == pstCls))
    return;
  (void)bf_jbuf_append_s(pstB, ",\"notice_kind\":");
  (void)bf_jbuf_append_json_str(pstB, pstCls->acNoticeKind);
  (void)bf_jbuf_append_s(pstB, pstCls->bIsCritical
                                   ? ",\"is_critical\":true,\"collapsed_summary\":"
                                   : ",\"is_critical\":false,\"collapsed_summary\":");
  (void)bf_jbuf_append_json_str(pstB, pstCls->acCollapsedSummary);
  if (DM_FALSE == pstCls->stBatchReview.bPresent)
    return;
  pstR = &pstCls->stBatchReview;
  (void)bf_jbuf_append_s(pstB, ",\"batch_review\":{\"batch_id\":");
  (void)bf_jbuf_append_i64(pstB, pstR->i64BatchID);
  (void)bf_jbuf_append_s(pstB, ",\"done_count\":");
  (void)bf_jbuf_append_u64(pstB, (uint64)pstR->u32DoneCount);
  (void)bf_jbuf_append_s(pstB, ",\"total_count\":");
  (void)bf_jbuf_append_u64(pstB, (uint64)pstR->u32TotalCount);
  (void)bf_jbuf_append_s(pstB, ",\"status_note\":");
  (void)bf_jbuf_append_json_str(pstB, pstR->acStatusNote);
  (void)bf_jbuf_append_s(pstB, pstR->bTruncated ? ",\"truncated\":true,\"items\":["
                                                : ",\"truncated\":false,\"items\":[");
  for (u32I = 0u; u32I < pstR->u32ItemCount; u32I++)
  {
    if (u32I > 0u)
      (void)bf_jbuf_append_c(pstB, ',');
    (void)bf_jbuf_append_s(pstB, "{\"task_id\":");
    (void)bf_jbuf_append_i64(pstB, pstR->astItems[u32I].i64TaskID);
    (void)bf_jbuf_append_s(pstB, ",\"bot_id\":");
    (void)bf_jbuf_append_i64(pstB, pstR->astItems[u32I].i64BotID);
    (void)bf_jbuf_append_s(pstB, ",\"title\":");
    (void)bf_jbuf_append_json_str(pstB, pstR->astItems[u32I].acTitle);
    (void)bf_jbuf_append_s(pstB, ",\"status\":");
    (void)bf_jbuf_append_json_str(pstB, pstR->astItems[u32I].acStatus);
    (void)bf_jbuf_append_s(pstB, ",\"detail\":");
    (void)bf_jbuf_append_json_str(pstB, pstR->astItems[u32I].acDetail);
    (void)bf_jbuf_append_c(pstB, '}');
  }
  (void)bf_jbuf_append_s(pstB, "]}");
}

int bf_chat_bot_timeline_list_from_json(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                        dm_in bf_chat_raw_json_cb pfDone, dm_io void *pvUser)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  bf_chat_bot_timeline_in_st stIn;
  uint32 u32K = 0u;
  int iErr = DM_OK;

  if ((NULL == pcReqJson) || (0u == uReqLen))
    return DM_INVALID;
  pstDoc = dm_json_read(pcReqJson, uReqLen, 4096u, &iErr);
  if (NULL == pstDoc)
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  pstR = dm_json_doc_root(pstDoc);
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64ProjID = dm_json_int(pstR, "/proj_id", 0);
  stIn.i64BotID = dm_json_int(pstR, "/bot_id", 0);
  stIn.i64BeforeTsMs = dm_json_int(pstR, "/before_ts_ms", 0);
  stIn.i64BeforeMsgID = dm_json_int(pstR, "/before_msg_id", 0);
  stIn.u32Limit = (uint32)dm_json_u64(pstR, "/limit", 50u);
  for (u32K = 0u; u32K < 8u; u32K++)
  {
    char acPtr[32];
    const char *pcKind = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/conv_kinds/%u", (unsigned)u32K);
    pcKind = dm_json_str(pstR, acPtr, NULL);
    if (NULL == pcKind)
      break;
    if (0 == strcmp(pcKind, "dm_human"))
      stIn.u32KindMask |= BF_CHAT_TL_KIND_DM_HUMAN;
    else if (0 == strcmp(pcKind, "dm_bot"))
      stIn.u32KindMask |= BF_CHAT_TL_KIND_DM_BOT;
    else if (0 == strcmp(pcKind, "group"))
      stIn.u32KindMask |= BF_CHAT_TL_KIND_GROUP;
  }
  dm_json_doc_free(pstDoc);
  return bf_chat_bot_timeline_list_json(&stIn, pfDone, pvUser);
}
