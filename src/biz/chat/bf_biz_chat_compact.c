/**
 ******************************************************************************
 * @file    bf_biz_chat_compact.c
 * @brief   B2 原生 PreCompact 水位预警去抖与 PostCompact 有界恢复前导（<= 3 KiB）闭环。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.compact"

#include "bf_biz_chat_priv.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm/fs_util.h>
#include <dm/json.h>

#include <stdio.h>
#include <string.h>

static uint32 bf_chat__compact_threshold(void)
{
  if (DM_TRUE == g_stBfChatMgr.bCompactCfgExplicit)
  {
    return g_stBfChatMgr.stCompactCfg.u32PreCompactPct;
  }
  return BF_CHAT_PRECOMPACT_DEFAULT_PCT;
}

bf_chat_compact_slot_st *bf_chat__compact_slot_find(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                                    dm_in bool_t bAlloc)
{
  uint32 u32I = 0u;
  int iFree = -1;
  for (u32I = 0u; u32I < BF_CHAT_COMPACT_SLOTS; u32I++)
  {
    bf_chat_compact_slot_st *pstS = &g_stBfChatMgr.astCompactSlots[u32I];
    if (pstS->bUsed && (pstS->i64BotID == i64BotID))
    {
      if (i64ConvID > 0)
      {
        pstS->i64ConvID = i64ConvID;
      }
      return pstS;
    }
    if ((!pstS->bUsed) && (iFree < 0))
    {
      iFree = (int)u32I;
    }
  }
  if (!bAlloc)
  {
    return NULL;
  }
  if (iFree < 0)
  {
    iFree = 0;
    if (NULL != g_stBfChatMgr.astCompactSlots[0].pcPreamble)
    {
      dm_free_tag(g_stBfChatMgr.astCompactSlots[0].pcPreamble);
    }
    if (NULL != g_stBfChatMgr.astCompactSlots[0].pcLastSummary)
    {
      dm_free_tag(g_stBfChatMgr.astCompactSlots[0].pcLastSummary);
    }
    if (NULL != g_stBfChatMgr.astCompactSlots[0].pcLastMetaJson)
    {
      dm_free_tag(g_stBfChatMgr.astCompactSlots[0].pcLastMetaJson);
    }
  }
  memset(&g_stBfChatMgr.astCompactSlots[iFree], 0, sizeof(g_stBfChatMgr.astCompactSlots[iFree]));
  g_stBfChatMgr.astCompactSlots[iFree].bUsed = DM_TRUE;
  g_stBfChatMgr.astCompactSlots[iFree].i64BotID = i64BotID;
  g_stBfChatMgr.astCompactSlots[iFree].i64ConvID = i64ConvID;
  return &g_stBfChatMgr.astCompactSlots[iFree];
}

size_t bf_chat__utf8_safe_len(dm_in const char *pcStr, dm_in size_t uLen, dm_in size_t uMaxBytes)
{
  const uint8 *pu = (const uint8 *)pcStr;
  size_t uCut = (uLen < uMaxBytes) ? uLen : uMaxBytes;
  size_t uI = 0u;
  size_t uLastGood = 0u;

  if ((NULL == pcStr) || (0u == uCut))
  {
    return 0u;
  }
  while (uI < uCut)
  {
    uint8 b0 = pu[uI];
    size_t uNeed = 0u;
    if (0x00u == b0)
    {
      break;
    }
    if (b0 <= 0x7Fu)
    {
      uNeed = 1u;
    }
    else if ((b0 >= 0xC2u) && (b0 <= 0xDFu))
    {
      uNeed = 2u;
    }
    else if ((b0 >= 0xE0u) && (b0 <= 0xEFu))
    {
      uNeed = 3u;
    }
    else if ((b0 >= 0xF0u) && (b0 <= 0xF4u))
    {
      uNeed = 4u;
    }
    else
    {
      break;
    }
    if ((uI + uNeed) > uCut)
    {
      break;
    }
    if (((uNeed >= 2u) && ((pu[uI + 1u] & 0xC0u) != 0x80u)) ||
        ((uNeed >= 3u) && ((pu[uI + 2u] & 0xC0u) != 0x80u)) ||
        ((uNeed == 4u) && ((pu[uI + 3u] & 0xC0u) != 0x80u)))
    {
      break;
    }
    if (((0xE0u == b0) && (pu[uI + 1u] < 0xA0u)) || ((0xEDu == b0) && (pu[uI + 1u] >= 0xA0u)) ||
        ((0xF0u == b0) && (pu[uI + 1u] < 0x90u)) || ((0xF4u == b0) && (pu[uI + 1u] > 0x8Fu)))
    {
      break;
    }
    uI += uNeed;
    uLastGood = uI;
  }
  return uLastGood;
}

void bf_chat__compact_reset_state(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_CHAT_COMPACT_SLOTS; u32I++)
  {
    if (NULL != g_stBfChatMgr.astCompactSlots[u32I].pcPreamble)
    {
      dm_free_tag(g_stBfChatMgr.astCompactSlots[u32I].pcPreamble);
      g_stBfChatMgr.astCompactSlots[u32I].pcPreamble = NULL;
    }
    if (NULL != g_stBfChatMgr.astCompactSlots[u32I].pcLastSummary)
    {
      dm_free_tag(g_stBfChatMgr.astCompactSlots[u32I].pcLastSummary);
      g_stBfChatMgr.astCompactSlots[u32I].pcLastSummary = NULL;
    }
    if (NULL != g_stBfChatMgr.astCompactSlots[u32I].pcLastMetaJson)
    {
      dm_free_tag(g_stBfChatMgr.astCompactSlots[u32I].pcLastMetaJson);
      g_stBfChatMgr.astCompactSlots[u32I].pcLastMetaJson = NULL;
    }
  }
  memset(g_stBfChatMgr.astCompactSlots, 0, sizeof(g_stBfChatMgr.astCompactSlots));
}

bool_t bf_chat__compact_check_usage(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                    dm_in uint32 u32Pct)
{
  uint32 u32Thresh = bf_chat__compact_threshold();
  bf_chat_compact_slot_st *pstSlot = NULL;

  if (0u == u32Thresh)
  {
    return DM_FALSE;
  }
  pstSlot = bf_chat__compact_slot_find(i64BotID, i64ConvID, DM_TRUE);
  if (NULL == pstSlot)
  {
    return DM_FALSE;
  }
  if ((u32Pct >= u32Thresh) && (DM_TRUE != pstSlot->bPreCompactFired))
  {
    bf_chat_strbuf_st stPreSb;
    char acPreHead[192];
    pstSlot->bPreCompactFired = DM_TRUE;
    bf_chat__sb_init(&stPreSb);
    (void)snprintf(acPreHead, sizeof(acPreHead),
                   "{\"event\":\"EV_BOT_PRE_COMPACT\",\"bot_id\":%lld,\"conv_id\":%lld,"
                   "\"context_pct\":%u,\"threshold_pct\":%u,\"state_file\":\"",
                   (long long)i64BotID, (long long)i64ConvID, u32Pct, u32Thresh);
    (void)bf_chat__sb_append_cstr(&stPreSb, acPreHead);
    (void)bf_chat__sb_append_json_escaped(&stPreSb, g_stBfChatMgr.stCompactCfg.acStateFile);
    (void)bf_chat__sb_append_cstr(&stPreSb, "\",\"roster_file\":\"");
    (void)bf_chat__sb_append_json_escaped(&stPreSb, g_stBfChatMgr.stCompactCfg.acRosterFile);
    (void)bf_chat__sb_append_cstr(&stPreSb, "\"}");
    if (NULL != stPreSb.pcBuf)
    {
      bf_chat__emit_push(BF_CHAT_TOPIC_BOT, "EV_BOT_PRE_COMPACT", stPreSb.pcBuf);
    }
    bf_chat__sb_free(&stPreSb);
    if (NULL != g_stBfChatMgr.stCompactCfg.pfOnPreCompact)
    {
      g_stBfChatMgr.stCompactCfg.pfOnPreCompact(i64BotID, i64ConvID, u32Pct, u32Thresh,
                                                g_stBfChatMgr.stCompactCfg.pvUser);
    }
    return DM_TRUE;
  }
  if ((u32Pct + 10u) < u32Thresh)
  {
    pstSlot->bPreCompactFired = DM_FALSE;
  }
  return DM_FALSE;
}

void bf_chat__compact_store_preamble_ex(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                        dm_in const char *pcSummary,
                                        dm_in const char *pcMetaJsonOpt)
{
  bf_chat_compact_slot_st *pstSlot = bf_chat__compact_slot_find(i64BotID, i64ConvID, DM_TRUE);
  char *pcBuf = NULL;
  size_t uLen = 0u;

  if (NULL == pstSlot)
  {
    return;
  }
  pstSlot->bPreCompactFired = DM_FALSE;
  pstSlot->bPreambleIsHandoff = DM_FALSE;
  if (NULL != pstSlot->pcPreamble)
  {
    dm_free_tag(pstSlot->pcPreamble);
    pstSlot->pcPreamble = NULL;
    pstSlot->uPreambleLen = 0u;
  }
  if (NULL != pstSlot->pcLastSummary)
  {
    dm_free_tag(pstSlot->pcLastSummary);
    pstSlot->pcLastSummary = NULL;
  }
  if ((NULL != pcSummary) && ('\0' != pcSummary[0]))
  {
    pstSlot->pcLastSummary = bf_chat__strdup(pcSummary);
  }
  if ((NULL != pcMetaJsonOpt) && ('{' == pcMetaJsonOpt[0]))
  {
    if (NULL != pstSlot->pcLastMetaJson)
    {
      dm_free_tag(pstSlot->pcLastMetaJson);
    }
    pstSlot->pcLastMetaJson = bf_chat__strdup(pcMetaJsonOpt);
  }
  pcBuf = (char *)dm_malloc_tag(BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcBuf)
  {
    return;
  }
  uLen = bf_chat__compact_format_tiered_preamble(
      DM_FALSE, &pstSlot->stRedline, pcSummary,
      (NULL != pcMetaJsonOpt) ? pcMetaJsonOpt : pstSlot->pcLastMetaJson,
      g_stBfChatMgr.stCompactCfg.acStateFile, g_stBfChatMgr.stCompactCfg.acRosterFile, pcBuf,
      BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u);
  if (uLen > 0u)
  {
    pstSlot->pcPreamble = pcBuf;
    pstSlot->uPreambleLen = uLen;
  }
  else
  {
    dm_free_tag(pcBuf);
  }
}

void bf_chat__compact_store_preamble(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                     dm_in const char *pcSummary)
{
  bf_chat__compact_store_preamble_ex(i64BotID, i64ConvID, pcSummary, NULL);
}

size_t bf_chat__compact_format_handoff_capsule(dm_in const char *pcSummary,
                                               dm_in const char *pcMetaJson,
                                               dm_in const char *pcFallbackStateFile,
                                               dm_out char *pcOut, dm_in size_t uCap)
{
  return bf_chat__compact_format_tiered_preamble(
      DM_TRUE, NULL, pcSummary, pcMetaJson, pcFallbackStateFile,
      g_stBfChatMgr.stCompactCfg.acRosterFile, pcOut, uCap);
}

void bf_chat__compact_store_handoff_preamble(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                             dm_in const char *pcSummary,
                                             dm_in const char *pcMetaJson)
{
  bf_chat_compact_slot_st *pstSlot = NULL;
  char *pcBuf = NULL;
  size_t uLen = 0u;

  pstSlot = bf_chat__compact_slot_find(i64BotID, i64ConvID, DM_TRUE);
  if (NULL == pstSlot)
  {
    return;
  }
  pstSlot->bPreCompactFired = DM_FALSE;
  pstSlot->bPreambleIsHandoff = DM_TRUE;
  if (NULL != pstSlot->pcPreamble)
  {
    dm_free_tag(pstSlot->pcPreamble);
    pstSlot->pcPreamble = NULL;
    pstSlot->uPreambleLen = 0u;
  }
  if (NULL != pstSlot->pcLastSummary)
  {
    dm_free_tag(pstSlot->pcLastSummary);
    pstSlot->pcLastSummary = NULL;
  }
  if ((NULL != pcSummary) && ('\0' != pcSummary[0]))
  {
    pstSlot->pcLastSummary = bf_chat__strdup(pcSummary);
  }
  if ((NULL != pcMetaJson) && ('{' == pcMetaJson[0]))
  {
    if (NULL != pstSlot->pcLastMetaJson)
    {
      dm_free_tag(pstSlot->pcLastMetaJson);
    }
    pstSlot->pcLastMetaJson = bf_chat__strdup(pcMetaJson);
  }
  pcBuf = (char *)dm_malloc_tag(BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcBuf)
  {
    return;
  }
  uLen = bf_chat__compact_format_tiered_preamble(
      DM_TRUE, &pstSlot->stRedline, pcSummary,
      (NULL != pcMetaJson) ? pcMetaJson : pstSlot->pcLastMetaJson,
      g_stBfChatMgr.stCompactCfg.acStateFile, g_stBfChatMgr.stCompactCfg.acRosterFile, pcBuf,
      BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u);
  if (uLen > 0u)
  {
    pstSlot->pcPreamble = pcBuf;
    pstSlot->uPreambleLen = uLen;
  }
  else
  {
    dm_free_tag(pcBuf);
  }
}

int bf_chat_compact_hook_set(dm_in const bf_chat_compact_hook_cfg_st *pstCfg)
{
  if (NULL == pstCfg)
  {
    memset(&g_stBfChatMgr.stCompactCfg, 0, sizeof(g_stBfChatMgr.stCompactCfg));
    g_stBfChatMgr.stCompactCfg.u32PreCompactPct = BF_CHAT_PRECOMPACT_DEFAULT_PCT;
    g_stBfChatMgr.bCompactCfgExplicit = DM_FALSE;
    return DM_OK;
  }
  if (pstCfg->u32PreCompactPct > 100u)
  {
    return DM_RANGE;
  }
  g_stBfChatMgr.stCompactCfg = *pstCfg;
  g_stBfChatMgr.stCompactCfg.acStateFile[BF_CHAT_PATH_CAP - 1u] = '\0';
  g_stBfChatMgr.stCompactCfg.acRosterFile[BF_CHAT_PATH_CAP - 1u] = '\0';
  g_stBfChatMgr.bCompactCfgExplicit = DM_TRUE;
  return DM_OK;
}

int bf_chat_compact_hook_get(dm_out bf_chat_compact_hook_cfg_st *pstOut)
{
  if (NULL == pstOut)
  {
    return DM_INVALID;
  }
  if (DM_TRUE == g_stBfChatMgr.bCompactCfgExplicit)
  {
    *pstOut = g_stBfChatMgr.stCompactCfg;
  }
  else
  {
    memset(pstOut, 0, sizeof(*pstOut));
    pstOut->u32PreCompactPct = BF_CHAT_PRECOMPACT_DEFAULT_PCT;
  }
  return DM_OK;
}

int bf_chat_take_postcompact_preamble(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                      dm_out char *pcOut, dm_in size_t uCap,
                                      dm_out size_t *puOutLen)
{
  bf_chat_compact_slot_st *pstSlot = NULL;

  if (NULL == puOutLen)
  {
    return DM_INVALID;
  }
  *puOutLen = 0u;
  if ((NULL != pcOut) && (uCap > 0u))
  {
    pcOut[0] = '\0';
  }
  pstSlot = bf_chat__compact_slot_find(i64BotID, i64ConvID, DM_FALSE);
  if ((NULL == pstSlot) || (NULL == pstSlot->pcPreamble) || (0u == pstSlot->uPreambleLen))
  {
    return DM_OK;
  }
  if ((NULL == pcOut) || (0u == uCap))
  {
    return DM_INVALID;
  }
  if (uCap <= pstSlot->uPreambleLen)
  {
    *puOutLen = pstSlot->uPreambleLen;
    return DM_OVERFLOW;
  }
  memcpy(pcOut, pstSlot->pcPreamble, pstSlot->uPreambleLen);
  pcOut[pstSlot->uPreambleLen] = '\0';
  *puOutLen = pstSlot->uPreambleLen;
  dm_free_tag(pstSlot->pcPreamble);
  pstSlot->pcPreamble = NULL;
  pstSlot->uPreambleLen = 0u;
  return DM_OK;
}

static uint64 bf_chat__db_resolve_bot_win(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                          dm_io int64 *pi64BotID)
{
  bf_chat_bot_st stBot;
  int64 i64Bid = (NULL != pi64BotID) ? *pi64BotID : 0;

  if ((i64Bid <= 0) && (DM_OK == bf_chat__db_find_dm_member(pstDb, i64ConvID, &i64Bid)) &&
      (NULL != pi64BotID))
  {
    *pi64BotID = i64Bid;
  }
  memset(&stBot, 0, sizeof(stBot));
  if ((i64Bid > 0) && (DM_OK == bf_chat__db_load_bot(pstDb, i64Bid, &stBot)))
  {
    return (uint64)catalog_resolve_context_window(stBot.acVendor, stBot.acModel);
  }
  return (uint64)catalog_resolve_context_window(NULL, NULL);
}

static void bf_chat__parse_usage_telemetry(dm_in const char *pcUsage,
                                           dm_io bf_chat_conv_telemetry_st *pstOut)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  int64 i64Used = -1;
  int64 i64Cached = -1;
  const char *pcSrc = "";

  if ((NULL == pcUsage) || ('{' != pcUsage[0]))
  {
    return;
  }
  pstDoc = dm_json_read(pcUsage, strlen(pcUsage), 0u, NULL);
  if (NULL == pstDoc)
  {
    return;
  }
  pstR = dm_json_doc_root(pstDoc);
  i64Used = dm_json_int(pstR, "/used_tokens", -1);
  pcSrc = dm_json_str(pstR, "/context_source", "");
  i64Cached = dm_json_int(pstR, "/cached_input_tokens", -1);
  pstOut->u64ContextWindow = dm_json_u64(pstR, "/context_window", 0u);
  pstOut->i64TtftMs = dm_json_int(pstR, "/ttft_ms", 0);
  pstOut->i64ElapsedMs = dm_json_int(pstR, "/elapsed_ms", 0);
  pstOut->dOutputTps = dm_json_double(pstR, "/output_tps", 0.0);
  pstOut->dCacheHitRate = dm_json_double(pstR, "/cache_hit_rate", 0.0);
  {
    int64 i64Ver = dm_json_int(pstR, "/usage_schema_v", 1);
    int64 i64Uncached = (i64Ver >= 2) ? dm_json_int(pstR, "/uncached_input_tokens", -1) : -1;
    pstOut->u64InputTokens =
        (i64Uncached >= 0) ? (uint64)i64Uncached : dm_json_u64(pstR, "/input_tokens", 0u);
  }
  pstOut->u64OutputTokens = dm_json_u64(pstR, "/output_tokens", 0u);
  pstOut->u64CachedInputTokens =
      (i64Cached >= 0) ? (uint64)i64Cached : dm_json_u64(pstR, "/cache_read_tokens", 0u);
  if (i64Used >= 0)
  {
    pstOut->u64UsedTokens = (uint64)i64Used;
    pstOut->bContextKnown =
        ((i64Used > 0) || (0 == strcmp(pcSrc, "compacted"))) ? DM_TRUE : DM_FALSE;
    bf_chat__copy_str(pstOut->acContextSource, sizeof(pstOut->acContextSource),
                      ('\0' != pcSrc[0]) ? pcSrc : ((i64Used > 0) ? "authoritative" : "none"));
  }
  dm_json_doc_free(pstDoc);
}

void bf_chat__db_load_conv_telemetry(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                     dm_out bf_chat_conv_telemetry_st *pstOut)
{
  dm_stmt_st *pstStmt = NULL;
  bool_t bHasTurn = DM_FALSE;
  bool_t bHasComp = DM_FALSE;
  int64 i64TurnID = 0;
  int64 i64TurnBot = 0;
  int64 i64TurnFinMs = 0;
  int64 i64CompBot = 0;
  int64 i64CompMs = 0;
  char acUsage[768];
  char acCard[384];

  memset(pstOut, 0, sizeof(*pstOut));
  acUsage[0] = '\0';
  acCard[0] = '\0';
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT status FROM chat_turn WHERE conv_id=?1 ORDER BY id DESC LIMIT 1;",
                          &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      const char *pcSt = dm_db_col_text(pstStmt, 0);
      if (NULL != pcSt)
      {
        if (0 == strcmp(pcSt, "cancelled"))
        {
          bf_chat__copy_str(pstOut->acLastTurnStatus, sizeof(pstOut->acLastTurnStatus), "aborted");
        }
        else if ((0 == strcmp(pcSt, "done")) || (0 == strcmp(pcSt, "aborted")) ||
                 (0 == strcmp(pcSt, "error")) || (0 == strcmp(pcSt, "interrupted")))
        {
          bf_chat__copy_str(pstOut->acLastTurnStatus, sizeof(pstOut->acLastTurnStatus), pcSt);
        }
      }
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT id, bot_id, usage_json, finished_ms FROM chat_turn "
                          "WHERE conv_id=?1 AND status='done' ORDER BY id DESC LIMIT 1;",
                          &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      bHasTurn = DM_TRUE;
      i64TurnID = dm_db_col_int64(pstStmt, 0);
      i64TurnBot = dm_db_col_int64(pstStmt, 1);
      bf_chat__copy_str(acUsage, sizeof(acUsage), dm_db_col_text(pstStmt, 2));
      i64TurnFinMs = dm_db_col_int64(pstStmt, 3);
    }
    dm_db_finalize(pstStmt);
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT sender_bot_id, card_json, created_ms FROM chat_msg "
                          "WHERE conv_id=?1 AND msg_kind='compaction' ORDER BY id DESC LIMIT 1;",
                          &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      bHasComp = DM_TRUE;
      i64CompBot = dm_db_col_int64(pstStmt, 0);
      bf_chat__copy_str(acCard, sizeof(acCard), dm_db_col_text(pstStmt, 1));
      i64CompMs = dm_db_col_int64(pstStmt, 2);
    }
    dm_db_finalize(pstStmt);
  }
  if ((!bHasTurn) && (!bHasComp))
  {
    return;
  }
  pstOut->bPresent = DM_TRUE;
  pstOut->i64TurnID = i64TurnID;
  if (bHasComp && ((!bHasTurn) || (i64CompMs >= i64TurnFinMs)))
  {
    int64 i64Bot = (i64CompBot > 0) ? i64CompBot : i64TurnBot;
    if ('{' == acCard[0])
    {
      dm_json_doc_t *pstDoc = dm_json_read(acCard, strlen(acCard), 0u, NULL);
      if (NULL != pstDoc)
      {
        pstOut->u64UsedTokens = dm_json_u64(dm_json_doc_root(pstDoc), "/after_tokens", 0u);
        dm_json_doc_free(pstDoc);
      }
    }
    pstOut->u64ContextWindow = bf_chat__db_resolve_bot_win(pstDb, i64ConvID, &i64Bot);
    pstOut->i64BotID = i64Bot;
    pstOut->bContextKnown = DM_TRUE;
    bf_chat__copy_str(pstOut->acContextSource, sizeof(pstOut->acContextSource), "compacted");
    return;
  }

  pstOut->i64BotID = i64TurnBot;
  bf_chat__copy_str(pstOut->acContextSource, sizeof(pstOut->acContextSource), "none");
  bf_chat__parse_usage_telemetry(acUsage, pstOut);
  if (0u == pstOut->u64ContextWindow)
  {
    pstOut->u64ContextWindow = bf_chat__db_resolve_bot_win(pstDb, i64ConvID, &pstOut->i64BotID);
  }
}
