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

void bf_chat__timeline_emit_finish_msg_push(dm_in const bf_chat_finish_push_meta_st *pstMeta)
{
  bf_chat_strbuf_st stMsgSb;
  char acHead[448];
  const char *pcBlk = NULL;
  const char *pcCard = NULL;

  if (NULL == pstMeta)
  {
    return;
  }
  pcBlk = ((NULL != pstMeta->pcBlocksJson) && ('[' == pstMeta->pcBlocksJson[0]))
              ? pstMeta->pcBlocksJson
              : "[]";
  pcCard = ((NULL != pstMeta->pcCardJson) && ('\0' != pstMeta->pcCardJson[0])) ? pstMeta->pcCardJson
                                                                               : "{}";
  bf_chat__sb_init(&stMsgSb);
  (void)snprintf(
      acHead, sizeof(acHead),
      "{\"event\":\"msg_created\",\"kind\":\"msg_created\",\"id\":%lld,\"msg_id\":%lld,"
      "\"conv_id\":%lld,\"conv_seq\":%lld,\"sender_type\":\"bot\",\"sender_bot_id\":%lld,"
      "\"msg_kind\":\"text\",\"queue_state\":\"SENT\",\"reply_to_msg_id\":%lld,"
      "\"turn_id\":%lld,\"created_ms\":%lld,\"finished_at_ms\":%lld,\"thinking_ms\":%lld,"
      "\"elapsed_ms\":%lld,\"msg_uid\":\"",
      (long long)pstMeta->i64ReplyMsgID, (long long)pstMeta->i64ReplyMsgID,
      (long long)pstMeta->i64ConvID, (long long)pstMeta->i64ReplySeq, (long long)pstMeta->i64BotID,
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
      (DM_OK == bf_chat__sb_append_cstr(&stMsgSb, "\",\"attachments_json\":\"[]\"}")))
  {
    bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "turn.finish", stMsgSb.pcBuf);
  }
  bf_chat__sb_free(&stMsgSb);
  if ((NULL != pstMeta->pcReplyUid) && ('\0' != pstMeta->pcReplyUid[0]))
  {
    bf_chat__notify_sync_change("msg", pstMeta->pcReplyUid, NULL);
  }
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
    {
      pcMsg = "unknown error";
    }
    if ((DM_TRUE == bf_contains_ci(pcMsg, "executable not found")) ||
        (DM_TRUE == bf_contains_ci(pcMsg, "BIN_MISSING")))
    {
      pcCode = "CLI_NOT_FOUND";
    }
    else if ((DM_TRUE == bf_contains_ci(pcMsg, "auth")) ||
             (DM_TRUE == bf_contains_ci(pcMsg, "login")) ||
             (DM_TRUE == bf_contains_ci(pcMsg, "401")))
    {
      pcCode = "AUTH_REQUIRED";
    }
    else if ((DM_TRUE == bf_contains_ci(pcMsg, "exited")) ||
             (DM_TRUE == bf_contains_ci(pcMsg, "disconnect")) ||
             (DM_TRUE == bf_contains_ci(pcMsg, "pipe")) ||
             (DM_TRUE == bf_contains_ci(pcMsg, "closed")))
    {
      pcCode = "DISCONNECTED";
    }
    else
    {
      pcCode = "ACP_TURN_ERROR";
    }
  }
  if (NULL != ppcErrCodeOut)
  {
    *ppcErrCodeOut = pcCode;
  }
  if (NULL != ppcErrMsgOut)
  {
    *ppcErrMsgOut = pcMsg;
  }
}

void bf_chat__timeline_emit_turn_finish_stream(
    dm_in int64 i64ConvID, dm_in int64 i64BotID, dm_in int64 i64TurnID,
    dm_in const char *pcTurnUidOpt, dm_in int64 i64ReplyMsgID, dm_in int64 i64ReplySeq,
    dm_in int64 i64FinishedAtMs, dm_in int64 i64ThinkingMs, dm_in const char *pcStatus,
    dm_in const char *pcReplyText, dm_in const bf_chat_finish_usage_parsed_st *pstU)
{
  bf_chat_strbuf_st stSb;
  char acHead[640];
  const char *pcTermKind = "done";
  const char *pcErrCode = "";
  const char *pcErrMsg = "";

  if (NULL == pstU)
  {
    return;
  }
  if ((NULL != pcStatus) && (0 == strcmp(pcStatus, "aborted")))
  {
    pcTermKind = "cancelled";
  }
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
    if ((DM_OK == iOk) && (DM_OK == bf_chat__sb_append_cstr(&stSb, "\"}")))
    {
      bf_chat__emit_push(BF_CHAT_TOPIC_TURN_STREAM, "turn.finish", stSb.pcBuf);
    }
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
