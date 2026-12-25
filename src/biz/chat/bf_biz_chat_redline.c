/**
 ******************************************************************************
 * @file    bf_biz_chat_redline.c
 * @brief   BF-549 改动 7：长对话压缩恢复红线置顶防僵尸（单真相源 CAS 覆写、
 *          0行/多行一致性、meta_json 保活合并与三段式分级预算拼装器）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.redline"

#include "bf_biz_chat_priv.h"

#include <dm/fs_util.h>
#include <dm/json.h>

#include <stdio.h>
#include <string.h>

static void bf_rl__free_str(dm_io char **ppcStr)
{
  if ((NULL != ppcStr) && (NULL != *ppcStr))
  {
    dm_free_tag(*ppcStr);
    *ppcStr = NULL;
  }
}

void bf_chat_set_preamble_invalidate_hook(dm_in bf_chat_preamble_invalidate_fn pfFn,
                                          dm_io void *pvUser)
{
  g_stBfChatMgr.pfPreambleInvalidate = pfFn;
  g_stBfChatMgr.pvPreambleInvalidateUser = pvUser;
}

void bf_chat__redline_clear_mem(dm_in int64 i64BotID, dm_in int64 i64ConvID)
{
  bf_chat_compact_slot_st *pstSlot = bf_chat__compact_slot_find(i64BotID, i64ConvID, DM_FALSE);
  if (NULL != pstSlot)
  {
    pstSlot->bPreCompactFired = DM_FALSE;
    pstSlot->bPreambleIsHandoff = DM_FALSE;
    memset(&pstSlot->stRedline, 0, sizeof(pstSlot->stRedline));
    bf_rl__free_str(&pstSlot->pcPreamble);
    pstSlot->uPreambleLen = 0u;
    bf_rl__free_str(&pstSlot->pcLastSummary);
    bf_rl__free_str(&pstSlot->pcLastMetaJson);
  }
  if (NULL != g_stBfChatMgr.pfPreambleInvalidate)
  {
    g_stBfChatMgr.pfPreambleInvalidate(i64BotID, i64ConvID, g_stBfChatMgr.pvPreambleInvalidateUser);
  }
}

void bf_chat__redline_parse_meta(dm_in const char *pcMetaJson,
                                 dm_out bf_chat_redline_state_st *pstOut)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  uint32 u32I = 0u;

  if (NULL == pstOut)
  {
    return;
  }
  if ((NULL == pcMetaJson) || ('{' != pcMetaJson[0]))
  {
    return;
  }
  pstDoc = dm_json_read(pcMetaJson, strlen(pcMetaJson), 0u, NULL);
  if (NULL == pstDoc)
  {
    return;
  }
  pstR = dm_json_doc_root(pstDoc);
  pstOut->u64Rev = dm_json_u64(pstR, "/redline_rev", 0u);
  pstOut->i64UpdatedMs = dm_json_int(pstR, "/redline_updated_ms", 0);
  bf_chat__copy_str(pstOut->acSource, sizeof(pstOut->acSource),
                    dm_json_str(pstR, "/redline_source", ""));
  bf_chat__copy_str(pstOut->acStateFile, sizeof(pstOut->acStateFile),
                    dm_json_str(pstR, "/state_file", ""));
  bf_chat__copy_str(pstOut->acHandoffFile, sizeof(pstOut->acHandoffFile),
                    dm_json_str(pstR, "/handoff_file", ""));
  bf_chat__copy_str(pstOut->acWorkDir, sizeof(pstOut->acWorkDir),
                    dm_json_str(pstR, "/work_dir", ""));
  pstOut->u32ItemCount = 0u;
  for (u32I = 0u; u32I < BF_CHAT_REDLINE_MAX_ITEMS; u32I++)
  {
    char acPtr[32];
    const char *pcItem = NULL;
    size_t uSafe = 0u;
    (void)snprintf(acPtr, sizeof(acPtr), "/redlines/%u", (unsigned)u32I);
    pcItem = dm_json_str(pstR, acPtr, NULL);
    if (NULL == pcItem)
    {
      break;
    }
    if ('\0' == pcItem[0])
    {
      continue;
    }
    uSafe = bf_chat__utf8_safe_len(pcItem, strlen(pcItem), BF_CHAT_REDLINE_ITEM_MAX_BYTES);
    if (uSafe > 0u)
    {
      memcpy(pstOut->aacItems[pstOut->u32ItemCount], pcItem, uSafe);
      pstOut->aacItems[pstOut->u32ItemCount][uSafe] = '\0';
      pstOut->u32ItemCount++;
    }
  }
  dm_json_doc_free(pstDoc);
}

static int bf_rl__sb_cat(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                         dm_in const char *pcSrc, dm_in size_t uN)
{
  size_t uNeed = *puLen + uN + 1u;

  if (uNeed > *puCap)
  {
    size_t uNewCap = (*puCap > 0u) ? (*puCap * 2u) : 256u;
    char *pcNew = NULL;
    while (uNewCap < uNeed)
    {
      uNewCap *= 2u;
    }
    pcNew = (char *)dm_malloc_tag(uNewCap, DM_MEM_TAG_SCENARIO);
    if (NULL == pcNew)
    {
      return DM_ALLOC;
    }
    if ((NULL != *ppcBuf) && (*puLen > 0u))
    {
      memcpy(pcNew, *ppcBuf, *puLen);
    }
    if (NULL != *ppcBuf)
    {
      dm_free_tag(*ppcBuf);
    }
    *ppcBuf = pcNew;
    *puCap = uNewCap;
  }
  if (uN > 0u)
  {
    memcpy(*ppcBuf + *puLen, pcSrc, uN);
    *puLen += uN;
  }
  (*ppcBuf)[*puLen] = '\0';
  return DM_OK;
}

static int bf_rl__sb_cstr(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                          dm_in const char *pcStr)
{
  return bf_rl__sb_cat(ppcBuf, puLen, puCap, pcStr, strlen(pcStr));
}

static int bf_rl__sb_jstr(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                          dm_in const char *pcStr)
{
  const unsigned char *pu = (const unsigned char *)((NULL != pcStr) ? pcStr : "");
  int iRc = bf_rl__sb_cat(ppcBuf, puLen, puCap, "\"", 1u);

  while ((DM_OK == iRc) && ('\0' != *pu))
  {
    unsigned char uc = *pu++;
    char acEsc[8];
    if ('"' == uc)
      iRc = bf_rl__sb_cat(ppcBuf, puLen, puCap, "\\\"", 2u);
    else if ('\\' == uc)
      iRc = bf_rl__sb_cat(ppcBuf, puLen, puCap, "\\\\", 2u);
    else if ('\n' == uc)
      iRc = bf_rl__sb_cat(ppcBuf, puLen, puCap, "\\n", 2u);
    else if ('\r' == uc)
      iRc = bf_rl__sb_cat(ppcBuf, puLen, puCap, "\\r", 2u);
    else if ('\t' == uc)
      iRc = bf_rl__sb_cat(ppcBuf, puLen, puCap, "\\t", 2u);
    else if (uc < 0x20u)
    {
      int iN = snprintf(acEsc, sizeof(acEsc), "\\u%04x", (unsigned)uc);
      if (iN > 0)
        iRc = bf_rl__sb_cat(ppcBuf, puLen, puCap, acEsc, (size_t)iN);
    }
    else
    {
      char cCh = (char)uc;
      iRc = bf_rl__sb_cat(ppcBuf, puLen, puCap, &cCh, 1u);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_rl__sb_cat(ppcBuf, puLen, puCap, "\"", 1u);
  }
  return iRc;
}

static int bf_rl__sb_kv_str(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                            dm_io bool_t *pbNeedComma, dm_in const char *pcKey,
                            dm_in const char *pcVal)
{
  int iRc = DM_OK;

  if ((NULL == pcVal) || ('\0' == pcVal[0]))
  {
    return DM_OK;
  }
  if (DM_TRUE == *pbNeedComma)
    iRc = bf_rl__sb_cat(ppcBuf, puLen, puCap, ",", 1u);
  if (DM_OK == iRc)
    iRc = bf_rl__sb_jstr(ppcBuf, puLen, puCap, pcKey);
  if (DM_OK == iRc)
    iRc = bf_rl__sb_cat(ppcBuf, puLen, puCap, ":", 1u);
  if (DM_OK == iRc)
    iRc = bf_rl__sb_jstr(ppcBuf, puLen, puCap, pcVal);
  if (DM_OK == iRc)
    *pbNeedComma = DM_TRUE;
  return iRc;
}

static int bf_rl__copy_must_read(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                 dm_io bool_t *pbNeedComma, dm_in const dm_json_val_t *pstBase)
{
  const char *pcStr = NULL;
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;

  if (NULL == pstBase)
  {
    return DM_OK;
  }
  pcStr = dm_json_str(pstBase, "/must_read", NULL);
  if ((NULL != pcStr) && ('\0' != pcStr[0]))
  {
    return bf_rl__sb_kv_str(ppcBuf, puLen, puCap, pbNeedComma, "must_read", pcStr);
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < 32u); u32I++)
  {
    char acPtr[32];
    const char *pcItem = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/must_read/%u", (unsigned)u32I);
    pcItem = dm_json_str(pstBase, acPtr, NULL);
    if (NULL == pcItem)
    {
      break;
    }
    if (0u == u32Cnt)
    {
      if (DM_TRUE == *pbNeedComma)
        iRc = bf_rl__sb_cat(ppcBuf, puLen, puCap, ",", 1u);
      if (DM_OK == iRc)
        iRc = bf_rl__sb_cstr(ppcBuf, puLen, puCap, "\"must_read\":[");
    }
    else
    {
      iRc = bf_rl__sb_cat(ppcBuf, puLen, puCap, ",", 1u);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_rl__sb_jstr(ppcBuf, puLen, puCap, pcItem);
      u32Cnt++;
    }
  }
  if ((DM_OK == iRc) && (u32Cnt > 0u))
  {
    iRc = bf_rl__sb_cat(ppcBuf, puLen, puCap, "]", 1u);
    *pbNeedComma = DM_TRUE;
  }
  return iRc;
}

static int bf_rl__build_meta_json(dm_in const char *pcBaseMetaOpt,
                                  dm_in const bf_chat_redline_state_st *pstState,
                                  dm_in const char *pcStateOpt, dm_in const char *pcHandoffOpt,
                                  dm_in const char *pcWorkOpt, dm_out char **ppcOut)
{
  dm_json_doc_t *pstBaseDoc = NULL;
  const dm_json_val_t *pstB = NULL;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  bool_t bComma = DM_FALSE;
  const char *pcSF = NULL;
  const char *pcHF = NULL;
  const char *pcWD = NULL;
  const char *pcAT = NULL;
  const char *pcRF = NULL;
  const char *pcMode = NULL;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  *ppcOut = NULL;
  if ((NULL != pcBaseMetaOpt) && ('{' == pcBaseMetaOpt[0]))
  {
    pstBaseDoc = dm_json_read(pcBaseMetaOpt, strlen(pcBaseMetaOpt), 0u, NULL);
    if (NULL != pstBaseDoc)
    {
      pstB = dm_json_doc_root(pstBaseDoc);
    }
  }

  pcSF = ((NULL != pcStateOpt) && ('\0' != pcStateOpt[0]))
             ? pcStateOpt
             : ((NULL != pstB) ? dm_json_str(pstB, "/state_file", NULL) : NULL);
  pcHF = ((NULL != pcHandoffOpt) && ('\0' != pcHandoffOpt[0]))
             ? pcHandoffOpt
             : ((NULL != pstB) ? dm_json_str(pstB, "/handoff_file", NULL) : NULL);
  pcWD = ((NULL != pcWorkOpt) && ('\0' != pcWorkOpt[0]))
             ? pcWorkOpt
             : ((NULL != pstB) ? dm_json_str(pstB, "/work_dir", NULL) : NULL);
  pcAT = (NULL != pstB) ? dm_json_str(pstB, "/active_task", NULL) : NULL;
  pcRF = (NULL != pstB) ? dm_json_str(pstB, "/roster_file", NULL) : NULL;
  pcMode = (NULL != pstB) ? dm_json_str(pstB, "/handoff_mode", NULL) : NULL;

  iRc = bf_rl__sb_cat(&pcBuf, &uLen, &uCap, "{", 1u);
  if (DM_OK == iRc)
    iRc = bf_rl__sb_kv_str(&pcBuf, &uLen, &uCap, &bComma, "state_file", pcSF);
  if (DM_OK == iRc)
    iRc = bf_rl__sb_kv_str(&pcBuf, &uLen, &uCap, &bComma, "handoff_file", pcHF);
  if (DM_OK == iRc)
    iRc = bf_rl__sb_kv_str(&pcBuf, &uLen, &uCap, &bComma, "work_dir", pcWD);
  if (DM_OK == iRc)
    iRc = bf_rl__sb_kv_str(&pcBuf, &uLen, &uCap, &bComma, "active_task", pcAT);
  if (DM_OK == iRc)
    iRc = bf_rl__sb_kv_str(&pcBuf, &uLen, &uCap, &bComma, "roster_file", pcRF);
  if (DM_OK == iRc)
    iRc = bf_rl__sb_kv_str(&pcBuf, &uLen, &uCap, &bComma, "handoff_mode", pcMode);
  if (DM_OK == iRc)
    iRc = bf_rl__copy_must_read(&pcBuf, &uLen, &uCap, &bComma, pstB);

  if ((DM_OK == iRc) && (NULL != pstState) && (pstState->u64Rev > 0u))
  {
    char acNum[128];
    (void)snprintf(acNum, sizeof(acNum), "%s\"redline_rev\":%llu,\"redline_updated_ms\":%lld",
                   (DM_TRUE == bComma) ? "," : "", (unsigned long long)pstState->u64Rev,
                   (long long)pstState->i64UpdatedMs);
    iRc = bf_rl__sb_cstr(&pcBuf, &uLen, &uCap, acNum);
    bComma = DM_TRUE;
    if (DM_OK == iRc)
      iRc = bf_rl__sb_cstr(&pcBuf, &uLen, &uCap, ",\"redline_source\":");
    if (DM_OK == iRc)
      iRc = bf_rl__sb_jstr(&pcBuf, &uLen, &uCap, pstState->acSource);
    if (DM_OK == iRc)
      iRc = bf_rl__sb_cstr(&pcBuf, &uLen, &uCap, ",\"redlines\":[");
    for (u32I = 0u; (DM_OK == iRc) && (u32I < pstState->u32ItemCount); u32I++)
    {
      if (u32I > 0u)
        iRc = bf_rl__sb_cat(&pcBuf, &uLen, &uCap, ",", 1u);
      if (DM_OK == iRc)
        iRc = bf_rl__sb_jstr(&pcBuf, &uLen, &uCap, pstState->aacItems[u32I]);
    }
    if (DM_OK == iRc)
      iRc = bf_rl__sb_cat(&pcBuf, &uLen, &uCap, "]", 1u);
  }
  if (DM_OK == iRc)
    iRc = bf_rl__sb_cat(&pcBuf, &uLen, &uCap, "}", 1u);

  if (NULL != pstBaseDoc)
  {
    dm_json_doc_free(pstBaseDoc);
  }
  if ((DM_OK != iRc) || (NULL == pcBuf))
  {
    if (NULL != pcBuf)
    {
      dm_free_tag(pcBuf);
    }
    return (DM_OK != iRc) ? iRc : DM_ALLOC;
  }
  *ppcOut = pcBuf;
  return DM_OK;
}

static void bf_rl__load_best_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                dm_out bf_chat_redline_state_st *pstStateOut,
                                dm_out char **ppcBestMetaOpt, dm_out int *piRowCountOpt)
{
  dm_stmt_st *pstStmt = NULL;
  bool_t bPicked = DM_FALSE;
  int iRows = 0;

  if (NULL != pstStateOut)
  {
    memset(pstStateOut, 0, sizeof(*pstStateOut));
    pstStateOut->i64BotID = i64BotID;
    pstStateOut->i64ConvID = i64ConvID;
  }
  if (NULL != ppcBestMetaOpt)
  {
    *ppcBestMetaOpt = NULL;
  }
  if (NULL != piRowCountOpt)
  {
    *piRowCountOpt = 0;
  }
  if ((NULL == pstDb) || (i64BotID <= 0))
  {
    return;
  }
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT handoff_meta_json FROM chat_session_ref "
                          "WHERE bot_id=?1 ORDER BY updated_ms DESC;",
                          &pstStmt))
  {
    return;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64BotID);
  while (DM_DB_ROW == dm_db_step(pstStmt))
  {
    const char *pcMeta = dm_db_col_text(pstStmt, 0);
    bf_chat_redline_state_st stCand;
    iRows++;
    memset(&stCand, 0, sizeof(stCand));
    stCand.i64BotID = i64BotID;
    stCand.i64ConvID = i64ConvID;
    bf_chat__redline_parse_meta(pcMeta, &stCand);
    if ((DM_FALSE == bPicked) || ((NULL != pstStateOut) && (stCand.u64Rev > pstStateOut->u64Rev)))
    {
      bPicked = DM_TRUE;
      if (NULL != pstStateOut)
      {
        *pstStateOut = stCand;
      }
      if (NULL != ppcBestMetaOpt)
      {
        bf_rl__free_str(ppcBestMetaOpt);
        *ppcBestMetaOpt = bf_chat__strdup((NULL != pcMeta) ? pcMeta : "{}");
      }
    }
  }
  dm_db_finalize(pstStmt);
  if (NULL != piRowCountOpt)
  {
    *piRowCountOpt = iRows;
  }
}

int bf_chat__redline_merge_meta_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                   dm_in int64 i64ConvID, dm_in const char *pcInMetaJson,
                                   dm_out char **ppcMergedOut)
{
  bf_chat_redline_state_st stIn;
  bf_chat_redline_state_st stExisting;
  const char *pcUse = ((NULL != pcInMetaJson) && ('{' == pcInMetaJson[0])) ? pcInMetaJson : "{}";

  *ppcMergedOut = NULL;
  memset(&stIn, 0, sizeof(stIn));
  bf_chat__redline_parse_meta(pcUse, &stIn);
  if (stIn.u64Rev > 0u)
  {
    *ppcMergedOut = bf_chat__strdup(pcUse);
    return (NULL != *ppcMergedOut) ? DM_OK : DM_ALLOC;
  }
  bf_rl__load_best_db(pstDb, i64BotID, i64ConvID, &stExisting, NULL, NULL);
  if (0u == stExisting.u64Rev)
  {
    *ppcMergedOut = bf_chat__strdup(pcUse);
    return (NULL != *ppcMergedOut) ? DM_OK : DM_ALLOC;
  }
  return bf_rl__build_meta_json(pcUse, &stExisting, NULL, NULL, NULL, ppcMergedOut);
}

int bf_chat__redline_load_meta_json_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                       dm_in int64 i64ConvID, dm_out char **ppcMetaOut)
{
  bf_chat_redline_state_st stTmp;
  bf_rl__load_best_db(pstDb, i64BotID, i64ConvID, &stTmp, ppcMetaOut, NULL);
  return DM_OK;
}

void bf_chat__redline_fill_status_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                     dm_in int64 i64ConvID, dm_out bf_chat_redline_state_st *pstOut)
{
  bf_rl__load_best_db(pstDb, i64BotID, i64ConvID, pstOut, NULL, NULL);
}

/* ============================ 三段式分级预算拼装器 ============================ */

static void bf_rl__append_ptr_line(dm_io bf_chat_strbuf_st *pstSb, dm_in size_t uCapBytes,
                                   dm_in const char *pcKey, dm_in const char *pcVal)
{
  char acLine[BF_CHAT_PATH_CAP + 48u];
  size_t uAdd = 0u;
  if ((NULL == pcVal) || ('\0' == pcVal[0]))
  {
    return;
  }
  (void)snprintf(acLine, sizeof(acLine), "- %s: %s\n", pcKey, pcVal);
  uAdd = strlen(acLine);
  if ((pstSb->uLen + uAdd) <= uCapBytes)
  {
    (void)bf_chat__sb_append(pstSb, acLine, uAdd);
  }
}

static void bf_rl__build_head_segment(dm_in const bf_chat_redline_state_st *pstRl,
                                      dm_io bf_chat_strbuf_st *pstHead)
{
  char acBuf[256];
  const char *pcFtr = "[/PINNED_REDLINES]\n";
  size_t uFtrLen = strlen(pcFtr);
  uint32 u32I = 0u;

  if ((NULL == pstRl) || (0u == pstRl->u64Rev))
  {
    return;
  }
  if (0u == pstRl->u32ItemCount)
  {
    (void)snprintf(acBuf, sizeof(acBuf), "[PINNED_REDLINES rev=%llu cleared=true]\n",
                   (unsigned long long)pstRl->u64Rev);
    (void)bf_chat__sb_append_cstr(pstHead, acBuf);
    return;
  }
  (void)snprintf(
      acBuf, sizeof(acBuf),
      "[PINNED_REDLINES rev=%llu source=%s]\n"
      "Rule: These invariants are the single source of truth; if any text below conflicts, "
      "these redlines win.\n",
      (unsigned long long)pstRl->u64Rev,
      ('\0' != pstRl->acSource[0]) ? pstRl->acSource : "bot_sync");
  (void)bf_chat__sb_append_cstr(pstHead, acBuf);
  for (u32I = 0u; u32I < pstRl->u32ItemCount; u32I++)
  {
    char acLine[BF_CHAT_REDLINE_ITEM_MAX_BYTES + 16u];
    size_t uAdd = 0u;
    (void)snprintf(acLine, sizeof(acLine), "%u. %s\n", (unsigned)(u32I + 1u),
                   pstRl->aacItems[u32I]);
    uAdd = strlen(acLine);
    if ((pstHead->uLen + uAdd + uFtrLen) > BF_CHAT_REDLINE_BLOCK_MAX_BYTES)
    {
      break;
    }
    (void)bf_chat__sb_append(pstHead, acLine, uAdd);
  }
  (void)bf_chat__sb_append(pstHead, pcFtr, uFtrLen);
}

static void bf_rl__build_tail_segment(dm_in const dm_json_val_t *pstR,
                                      dm_in const char *pcStateFile,
                                      dm_in const char *pcHandoffFile, dm_in const char *pcWorkDir,
                                      dm_in const char *pcActiveTask,
                                      dm_in const char *pcRosterFile,
                                      dm_io bf_chat_strbuf_st *pstTail)
{
  const char *pcHdr = "[SCENE_POINTERS]\n";
  const char *pcFtr = "[/SCENE_POINTERS]\n";
  size_t uMaxBody = BF_CHAT_POINTER_BLOCK_MAX_BYTES - strlen(pcFtr);
  const char *pcMustStr = (NULL != pstR) ? dm_json_str(pstR, "/must_read", NULL) : NULL;
  uint32 u32I = 0u;
  bool_t bHasAny = DM_FALSE;

  (void)bf_chat__sb_append_cstr(pstTail, pcHdr);
  bf_rl__append_ptr_line(pstTail, uMaxBody, "state_file", pcStateFile);
  bf_rl__append_ptr_line(pstTail, uMaxBody, "handoff_file", pcHandoffFile);
  bf_rl__append_ptr_line(pstTail, uMaxBody, "work_dir", pcWorkDir);
  bf_rl__append_ptr_line(pstTail, uMaxBody, "active_task", pcActiveTask);
  bf_rl__append_ptr_line(pstTail, uMaxBody, "roster_file", pcRosterFile);
  if ((NULL != pcMustStr) && ('\0' != pcMustStr[0]))
  {
    bf_rl__append_ptr_line(pstTail, uMaxBody, "must_read", pcMustStr);
  }
  else if (NULL != pstR)
  {
    for (u32I = 0u; u32I < 16u; u32I++)
    {
      char acPtr[32];
      const char *pcItem = NULL;
      size_t uNeed = 0u;
      (void)snprintf(acPtr, sizeof(acPtr), "/must_read/%u", (unsigned)u32I);
      pcItem = dm_json_str(pstR, acPtr, NULL);
      if ((NULL == pcItem) || ('\0' == pcItem[0]))
      {
        break;
      }
      uNeed = (DM_FALSE == bHasAny ? 13u : 2u) + strlen(pcItem) + 1u;
      if ((pstTail->uLen + uNeed) > uMaxBody)
      {
        break;
      }
      (void)bf_chat__sb_append_cstr(pstTail, (DM_FALSE == bHasAny) ? "- must_read: " : ", ");
      (void)bf_chat__sb_append_cstr(pstTail, pcItem);
      bHasAny = DM_TRUE;
    }
    if (DM_TRUE == bHasAny)
    {
      (void)bf_chat__sb_append_cstr(pstTail, "\n");
    }
  }
  if (pstTail->uLen == strlen(pcHdr))
  {
    bf_chat__sb_free(pstTail);
    return;
  }
  (void)bf_chat__sb_append_cstr(pstTail, pcFtr);
}

static void bf_rl__append_summary_mid(dm_in bool_t bIsHandoff, dm_in const char *pcSummary,
                                      dm_in size_t uMidBudget, dm_io bf_chat_strbuf_st *pstMid)
{
  const char *pcTruncNote =
      "...(summary truncated; read state_file/handoff_file in [SCENE_POINTERS] for full details)\n";
  const char *pcSumPref = (DM_TRUE == bIsHandoff) ? "" : "handoff_summary: ";
  size_t uPrefLen = strlen(pcSumPref);
  size_t uSumLen = strlen(pcSummary);
  size_t uNeedNl = ('\n' == pcSummary[uSumLen - 1u]) ? 0u : 1u;

  if ((uPrefLen + uSumLen + uNeedNl) <= uMidBudget)
  {
    if (uPrefLen > 0u)
    {
      (void)bf_chat__sb_append(pstMid, pcSumPref, uPrefLen);
    }
    (void)bf_chat__sb_append(pstMid, pcSummary, uSumLen);
    if (0u != uNeedNl)
    {
      (void)bf_chat__sb_append_cstr(pstMid, "\n");
    }
    return;
  }
  {
    size_t uNoteLen = strlen(pcTruncNote);
    size_t uAllow =
        (uMidBudget > (uPrefLen + uNoteLen + 1u)) ? (uMidBudget - uPrefLen - uNoteLen - 1u) : 0u;
    size_t uSafe = bf_handoff__safe_trim_boundary(pcSummary, uSumLen, uAllow);
    if (uSafe > 0u)
    {
      if (uPrefLen > 0u)
      {
        (void)bf_chat__sb_append(pstMid, pcSumPref, uPrefLen);
      }
      (void)bf_chat__sb_append(pstMid, pcSummary, uSafe);
      (void)bf_chat__sb_append_cstr(pstMid, "\n");
    }
    if (uMidBudget >= uNoteLen)
    {
      (void)bf_chat__sb_append(pstMid, pcTruncNote, uNoteLen);
    }
  }
}

static void bf_rl__append_state_mid(dm_in bool_t bIsHandoff, dm_in bool_t bHasSum,
                                    dm_in const char *pcStateFile, dm_in size_t uMidBudget,
                                    dm_io bf_chat_strbuf_st *pstMid)
{
  size_t uRem = (uMidBudget > pstMid->uLen) ? (uMidBudget - pstMid->uLen) : 0u;
  const char *pcExHdr = (DM_TRUE == bIsHandoff) ? "" : "state_excerpt:\n";
  size_t uExHdrLen = strlen(pcExHdr);
  char *pcData = NULL;
  size_t uFileLen = 0u;
  size_t uAllow = 0u;
  size_t uSafe = 0u;

  if ((NULL == pcStateFile) || ('\0' == pcStateFile[0]))
  {
    return;
  }
  if ((DM_FALSE == bIsHandoff) && (uRem <= (uExHdrLen + 16u)))
  {
    return;
  }
  if ((DM_TRUE == bIsHandoff) && ((DM_TRUE == bHasSum) || (uRem <= 16u)))
  {
    return;
  }
  if ((DM_OK != dm_fs_read_file(pcStateFile, 64u * 1024u, &pcData, &uFileLen)) || (NULL == pcData))
  {
    return;
  }
  uAllow = (uRem > (uExHdrLen + 1u)) ? (uRem - uExHdrLen - 1u) : 0u;
  uSafe = bf_chat__utf8_safe_len(pcData, uFileLen, uAllow);
  if (uSafe > 0u)
  {
    if (uExHdrLen > 0u)
    {
      (void)bf_chat__sb_append(pstMid, pcExHdr, uExHdrLen);
    }
    (void)bf_chat__sb_append(pstMid, pcData, uSafe);
    if ('\n' != pcData[uSafe - 1u])
    {
      (void)bf_chat__sb_append_cstr(pstMid, "\n");
    }
  }
  dm_free(pcData);
}

typedef struct rl_preamble_meta
{
  dm_json_doc_t *pstDoc;
  const dm_json_val_t *pstRoot;
  bf_chat_redline_state_st stRl;
  const char *pcStateFile;
  const char *pcHandoffFile;
  const char *pcWorkDir;
  const char *pcActiveTask;
  const char *pcRosterFile;
  const char *pcHandoffMode;
} rl_preamble_meta_st;

static void bf_rl__resolve_preamble_meta(dm_in const bf_chat_redline_state_st *pstRedlineOpt,
                                         dm_in const char *pcMetaJson,
                                         dm_in const char *pcFallbackStateFile,
                                         dm_in const char *pcFallbackRosterFile,
                                         dm_out rl_preamble_meta_st *pstM)
{
  memset(pstM, 0, sizeof(*pstM));
  pstM->pcStateFile = pcFallbackStateFile;
  pstM->pcHandoffFile = "";
  pstM->pcWorkDir = "";
  pstM->pcActiveTask = "";
  pstM->pcRosterFile = pcFallbackRosterFile;
  if ((NULL != pcMetaJson) && ('{' == pcMetaJson[0]))
  {
    bf_chat__redline_parse_meta(pcMetaJson, &pstM->stRl);
    pstM->pstDoc = dm_json_read(pcMetaJson, strlen(pcMetaJson), 0u, NULL);
    if (NULL != pstM->pstDoc)
    {
      const char *pcMS = NULL;
      const char *pcMR = NULL;
      pstM->pstRoot = dm_json_doc_root(pstM->pstDoc);
      pcMS = dm_json_str(pstM->pstRoot, "/state_file", NULL);
      if ((NULL != pcMS) && ('\0' != pcMS[0]))
      {
        pstM->pcStateFile = pcMS;
      }
      pcMR = dm_json_str(pstM->pstRoot, "/roster_file", NULL);
      if ((NULL != pcMR) && ('\0' != pcMR[0]))
      {
        pstM->pcRosterFile = pcMR;
      }
      pstM->pcHandoffFile = dm_json_str(pstM->pstRoot, "/handoff_file", "");
      pstM->pcWorkDir = dm_json_str(pstM->pstRoot, "/work_dir", "");
      pstM->pcActiveTask = dm_json_str(pstM->pstRoot, "/active_task", "");
      pstM->pcHandoffMode = dm_json_str(pstM->pstRoot, "/handoff_mode", NULL);
    }
  }
  if ((NULL != pstRedlineOpt) && (pstRedlineOpt->u64Rev >= pstM->stRl.u64Rev) &&
      (pstRedlineOpt->u64Rev > 0u))
  {
    pstM->stRl = *pstRedlineOpt;
    if (('\0' != pstM->stRl.acStateFile[0]) &&
        ((NULL == pstM->pcStateFile) || ('\0' == pstM->pcStateFile[0])))
    {
      pstM->pcStateFile = pstM->stRl.acStateFile;
    }
    if (('\0' != pstM->stRl.acHandoffFile[0]) && ('\0' == pstM->pcHandoffFile[0]))
    {
      pstM->pcHandoffFile = pstM->stRl.acHandoffFile;
    }
    if (('\0' != pstM->stRl.acWorkDir[0]) && ('\0' == pstM->pcWorkDir[0]))
    {
      pstM->pcWorkDir = pstM->stRl.acWorkDir;
    }
  }
}

size_t bf_chat__compact_format_tiered_preamble(dm_in bool_t bIsHandoff,
                                               dm_in const bf_chat_redline_state_st *pstRedlineOpt,
                                               dm_in const char *pcSummary,
                                               dm_in const char *pcMetaJson,
                                               dm_in const char *pcFallbackStateFile,
                                               dm_in const char *pcFallbackRosterFile,
                                               dm_out char *pcOut, dm_in size_t uCap)
{
  const char *pcOuterHdr = "[POST_COMPACT_RECOVERY]\n";
  const char *pcL2Hint = "";
  const char *pcOuterFtr =
      (DM_TRUE == bIsHandoff) ? "[/SESSION_HANDOFF]" : "[/POST_COMPACT_RECOVERY]";
  const char *pcMidHdr = "[RECOVERY_SUMMARY]\n";
  const char *pcMidFtr = "[/RECOVERY_SUMMARY]\n";
  rl_preamble_meta_st stM;
  bf_chat_strbuf_st stHead;
  bf_chat_strbuf_st stTail;
  bf_chat_strbuf_st stMid;
  bf_chat_strbuf_st stAll;
  size_t uMaxTotal = 0u;
  size_t uFixed = 0u;
  size_t uMidBudget = 0u;
  size_t uFinal = 0u;

  if ((NULL == pcOut) || (uCap <= 64u))
  {
    return 0u;
  }
  pcOut[0] = '\0';
  bf_chat__sb_init(&stHead);
  bf_chat__sb_init(&stTail);
  bf_chat__sb_init(&stMid);
  bf_chat__sb_init(&stAll);
  bf_rl__resolve_preamble_meta(pstRedlineOpt, pcMetaJson, pcFallbackStateFile, pcFallbackRosterFile,
                               &stM);
  if (DM_TRUE == bIsHandoff)
  {
    if ((NULL != stM.pcHandoffMode) && (0 == strcmp(stM.pcHandoffMode, "crash_recovery")))
    {
      pcOuterHdr = "[SESSION_HANDOFF mode=crash_recovery]\n";
      pcL2Hint = "L2 Recovery: check last 5-10 dm_human turns / git status / tail 50L of "
                 "state_file if needed; ask 1 concise question if still ambiguous.\n";
    }
    else
    {
      pcOuterHdr = "[SESSION_HANDOFF mode=graceful]\n";
    }
  }

  bf_rl__build_head_segment(&stM.stRl, &stHead);
  bf_rl__build_tail_segment(stM.pstRoot, stM.pcStateFile, stM.pcHandoffFile, stM.pcWorkDir,
                            stM.pcActiveTask, stM.pcRosterFile, &stTail);

  uMaxTotal =
      ((uCap - 1u) < BF_CHAT_RECOVERY_PREAMBLE_MAX) ? (uCap - 1u) : BF_CHAT_RECOVERY_PREAMBLE_MAX;
  uFixed = strlen(pcOuterHdr) + strlen(pcL2Hint) + strlen(pcOuterFtr) + stHead.uLen + stTail.uLen +
           strlen(pcMidHdr) + strlen(pcMidFtr);
  uMidBudget = (uMaxTotal > uFixed) ? (uMaxTotal - uFixed) : 0u;

  if (uMidBudget > 0u)
  {
    bool_t bHasSum = ((NULL != pcSummary) && ('\0' != pcSummary[0])) ? DM_TRUE : DM_FALSE;
    if (DM_TRUE == bHasSum)
    {
      bf_rl__append_summary_mid(bIsHandoff, pcSummary, uMidBudget, &stMid);
    }
    bf_rl__append_state_mid(bIsHandoff, bHasSum, stM.pcStateFile, uMidBudget, &stMid);
  }

  (void)bf_chat__sb_append_cstr(&stAll, pcOuterHdr);
  if ('\0' != pcL2Hint[0])
  {
    (void)bf_chat__sb_append_cstr(&stAll, pcL2Hint);
  }
  if (stHead.uLen > 0u)
  {
    (void)bf_chat__sb_append(&stAll, stHead.pcBuf, stHead.uLen);
  }
  if (stMid.uLen > 0u)
  {
    (void)bf_chat__sb_append_cstr(&stAll, pcMidHdr);
    (void)bf_chat__sb_append(&stAll, stMid.pcBuf, stMid.uLen);
    (void)bf_chat__sb_append_cstr(&stAll, pcMidFtr);
  }
  if (stTail.uLen > 0u)
  {
    (void)bf_chat__sb_append(&stAll, stTail.pcBuf, stTail.uLen);
  }
  (void)bf_chat__sb_append_cstr(&stAll, pcOuterFtr);

  if (NULL != stAll.pcBuf)
  {
    uFinal = bf_chat__utf8_safe_len(stAll.pcBuf, stAll.uLen, uMaxTotal);
    memcpy(pcOut, stAll.pcBuf, uFinal);
    pcOut[uFinal] = '\0';
  }
  bf_chat__sb_free(&stAll);
  bf_chat__sb_free(&stMid);
  bf_chat__sb_free(&stTail);
  bf_chat__sb_free(&stHead);
  if (NULL != stM.pstDoc)
  {
    dm_json_doc_free(stM.pstDoc);
  }
  return uFinal;
}

/* ============================ 公开异步 API：set / get ============================ */

typedef struct redline_set_job
{
  int64 i64BotID;
  int64 i64ConvID;
  uint64 u64ExpectedRev;
  bool_t bForceReplace;
  bool_t bSupersedeOldSummary;
  bool_t bHasPendingDb;
  bf_chat_redline_state_st stReq;
  bf_chat_redline_state_st stOut;
  char *pcNewMetaJson;
  bf_chat_redline_cb pfDone;
  void *pvUser;
} redline_set_job_st;

static int bf_rl__set_update_rows_db(dm_in dm_db_st *pstDb, dm_io redline_set_job_st *pstJ,
                                     dm_in int64 i64Now)
{
  int64 ai64RowIDs[16];
  char *apcRowMeta[16];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  dm_stmt_st *pstSel = NULL;
  int iRc = DM_OK;

  memset(apcRowMeta, 0, sizeof(apcRowMeta));
  iRc = dm_db_prep(pstDb,
                   "SELECT rowid, handoff_meta_json, handoff_pending_inject "
                   "FROM chat_session_ref WHERE bot_id=?1;",
                   &pstSel);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstSel, 1, pstJ->i64BotID);
    while ((DM_DB_ROW == dm_db_step(pstSel)) && (u32Cnt < 16u))
    {
      ai64RowIDs[u32Cnt] = dm_db_col_int64(pstSel, 0);
      apcRowMeta[u32Cnt] = bf_chat__strdup(dm_db_col_text(pstSel, 1));
      if (0 != dm_db_col_int(pstSel, 2))
      {
        pstJ->bHasPendingDb = DM_TRUE;
      }
      u32Cnt++;
    }
    dm_db_finalize(pstSel);
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Cnt); u32I++)
  {
    char *pcMerged = NULL;
    dm_stmt_st *pstUpd = NULL;
    iRc = bf_rl__build_meta_json(apcRowMeta[u32I], &pstJ->stOut, pstJ->stReq.acStateFile,
                                 pstJ->stReq.acHandoffFile, pstJ->stReq.acWorkDir, &pcMerged);
    if (DM_OK != iRc)
    {
      break;
    }
    if (DM_TRUE == pstJ->bSupersedeOldSummary)
    {
      char acNote[220];
      (void)snprintf(acNote, sizeof(acNote),
                     "[SUPERSEDED_NOTICE] Previous summary invalidated by redline update "
                     "(rev=%llu); follow [PINNED_REDLINES] and [SCENE_POINTERS] strictly.\n",
                     (unsigned long long)pstJ->stOut.u64Rev);
      iRc = dm_db_prep(pstDb,
                       "UPDATE chat_session_ref SET handoff_meta_json=?1, "
                       "handoff_summary_text=?2, updated_ms=?3 WHERE rowid=?4;",
                       &pstUpd);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_text(pstUpd, 1, pcMerged, -1);
        (void)dm_db_bind_text(pstUpd, 2, acNote, -1);
        (void)dm_db_bind_int64(pstUpd, 3, i64Now);
        (void)dm_db_bind_int64(pstUpd, 4, ai64RowIDs[u32I]);
        iRc = dm_db_step(pstUpd);
        dm_db_finalize(pstUpd);
      }
    }
    else
    {
      iRc = dm_db_prep(pstDb,
                       "UPDATE chat_session_ref SET handoff_meta_json=?1, updated_ms=?2 "
                       "WHERE rowid=?3;",
                       &pstUpd);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_text(pstUpd, 1, pcMerged, -1);
        (void)dm_db_bind_int64(pstUpd, 2, i64Now);
        (void)dm_db_bind_int64(pstUpd, 3, ai64RowIDs[u32I]);
        iRc = dm_db_step(pstUpd);
        dm_db_finalize(pstUpd);
      }
    }
    if (0u == u32I)
    {
      pstJ->pcNewMetaJson = pcMerged;
    }
    else
    {
      dm_free_tag(pcMerged);
    }
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    bf_rl__free_str(&apcRowMeta[u32I]);
  }
  return iRc;
}

static int bf_rl__set_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  redline_set_job_st *pstJ = (redline_set_job_st *)pvUser;
  bf_chat_redline_state_st stCur;
  int iRows = 0;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  bf_rl__load_best_db(pstDb, pstJ->i64BotID, pstJ->i64ConvID, &stCur, NULL, &iRows);
  if ((DM_FALSE == pstJ->bForceReplace) && (pstJ->u64ExpectedRev != stCur.u64Rev))
  {
    pstJ->stOut = stCur;
    dm_db_rollback(pstDb);
    return BF_CHAT_E_REDLINE_CONFLICT;
  }

  pstJ->stOut = pstJ->stReq;
  pstJ->stOut.i64BotID = pstJ->i64BotID;
  pstJ->stOut.i64ConvID = pstJ->i64ConvID;
  pstJ->stOut.u64Rev = stCur.u64Rev + 1u;
  pstJ->stOut.i64UpdatedMs = i64Now;
  if ('\0' == pstJ->stOut.acStateFile[0])
  {
    bf_chat__copy_str(pstJ->stOut.acStateFile, sizeof(pstJ->stOut.acStateFile), stCur.acStateFile);
  }
  if ('\0' == pstJ->stOut.acHandoffFile[0])
  {
    bf_chat__copy_str(pstJ->stOut.acHandoffFile, sizeof(pstJ->stOut.acHandoffFile),
                      stCur.acHandoffFile);
  }
  if ('\0' == pstJ->stOut.acWorkDir[0])
  {
    bf_chat__copy_str(pstJ->stOut.acWorkDir, sizeof(pstJ->stOut.acWorkDir), stCur.acWorkDir);
  }

  if (0 == iRows)
  {
    bf_chat_bot_st stBot;
    const char *pcDev = bf_chat__norm_sess_device_id(NULL);
    const char *pcVen = "agy";
    dm_stmt_st *pstIns = NULL;
    char *pcMeta = NULL;
    memset(&stBot, 0, sizeof(stBot));
    if (DM_OK == bf_chat__db_load_bot(pstDb, pstJ->i64BotID, &stBot))
    {
      pcDev = bf_chat__norm_sess_device_id(stBot.acExecDeviceID);
      if ('\0' != stBot.acVendor[0])
      {
        pcVen = stBot.acVendor;
      }
    }
    iRc = bf_rl__build_meta_json("{}", &pstJ->stOut, pstJ->stReq.acStateFile,
                                 pstJ->stReq.acHandoffFile, pstJ->stReq.acWorkDir, &pcMeta);
    if (DM_OK == iRc)
    {
      iRc = dm_db_prep(pstDb,
                       "INSERT INTO chat_session_ref "
                       "(bot_id, device_id, vendor, native_sess_id, cwd_norm, skip_perms, "
                       " created_ms, updated_ms, handoff_meta_json) "
                       "VALUES (?1, ?2, ?3, '', '', ?4, ?5, ?5, ?6) "
                       "ON CONFLICT(bot_id, device_id, vendor) DO UPDATE SET "
                       " handoff_meta_json=excluded.handoff_meta_json, "
                       " updated_ms=excluded.updated_ms;",
                       &pstIns);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_int64(pstIns, 1, pstJ->i64BotID);
        (void)dm_db_bind_text(pstIns, 2, pcDev, -1);
        (void)dm_db_bind_text(pstIns, 3, pcVen, -1);
        (void)dm_db_bind_int(pstIns, 4, stBot.bSkipPerms ? 1 : 0);
        (void)dm_db_bind_int64(pstIns, 5, i64Now);
        (void)dm_db_bind_text(pstIns, 6, pcMeta, -1);
        iRc = dm_db_step(pstIns);
        dm_db_finalize(pstIns);
      }
      pstJ->pcNewMetaJson = pcMeta;
    }
  }
  else
  {
    iRc = bf_rl__set_update_rows_db(pstDb, pstJ, i64Now);
  }

  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

static void bf_rl__rebuild_slot_preamble(dm_io bf_chat_compact_slot_st *pstSlot,
                                         dm_in const redline_set_job_st *pstJ)
{
  bf_chat_strbuf_st stSum;
  char *pcBuf = NULL;
  size_t uLen = 0u;

  bf_chat__sb_init(&stSum);
  if (DM_TRUE == pstJ->bSupersedeOldSummary)
  {
    char acNote[220];
    (void)snprintf(acNote, sizeof(acNote),
                   "[SUPERSEDED_NOTICE] Previous summary invalidated by redline update "
                   "(rev=%llu); follow [PINNED_REDLINES] and [SCENE_POINTERS] strictly.\n",
                   (unsigned long long)pstJ->stOut.u64Rev);
    (void)bf_chat__sb_append_cstr(&stSum, acNote);
    bf_rl__free_str(&pstSlot->pcLastSummary);
    pstSlot->pcLastSummary = bf_chat__strdup(acNote);
  }
  else if ((NULL != pstSlot->pcLastSummary) && ('\0' != pstSlot->pcLastSummary[0]))
  {
    (void)bf_chat__sb_append_cstr(&stSum, pstSlot->pcLastSummary);
  }
  pcBuf = (char *)dm_malloc_tag(BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL != pcBuf)
  {
    uLen = bf_chat__compact_format_tiered_preamble(
        pstSlot->bPreambleIsHandoff, &pstSlot->stRedline, (NULL != stSum.pcBuf) ? stSum.pcBuf : "",
        pstSlot->pcLastMetaJson, g_stBfChatMgr.stCompactCfg.acStateFile,
        g_stBfChatMgr.stCompactCfg.acRosterFile, pcBuf, BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u);
    bf_rl__free_str(&pstSlot->pcPreamble);
    pstSlot->uPreambleLen = 0u;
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
  bf_chat__sb_free(&stSum);
  if (NULL != g_stBfChatMgr.pfPreambleInvalidate)
  {
    g_stBfChatMgr.pfPreambleInvalidate(pstJ->i64BotID, pstJ->i64ConvID,
                                       g_stBfChatMgr.pvPreambleInvalidateUser);
  }
}

static void bf_rl__set_done(dm_in int iRc, dm_io void *pvUser)
{
  redline_set_job_st *pstJ = (redline_set_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    bf_chat_compact_slot_st *pstSlot =
        bf_chat__compact_slot_find(pstJ->i64BotID, pstJ->i64ConvID, DM_TRUE);
    if (NULL != pstSlot)
    {
      pstSlot->stRedline = pstJ->stOut;
      if (NULL != pstJ->pcNewMetaJson)
      {
        bf_rl__free_str(&pstSlot->pcLastMetaJson);
        pstSlot->pcLastMetaJson = bf_chat__strdup(pstJ->pcNewMetaJson);
      }
      if ((NULL != pstSlot->pcPreamble) || (DM_TRUE == pstJ->bHasPendingDb))
      {
        bf_rl__rebuild_slot_preamble(pstSlot, pstJ);
      }
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  }
  bf_rl__free_str(&pstJ->pcNewMetaJson);
  dm_free_tag(pstJ);
}

int bf_chat_redline_set(dm_in const bf_chat_redline_set_in_st *pstIn,
                        dm_in bf_chat_redline_cb pfDone, dm_io void *pvUser)
{
  redline_set_job_st *pstJ = NULL;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((NULL == pstIn) || (pstIn->i64BotID <= 0))
  {
    return DM_INVALID;
  }
  if ((pstIn->u32ItemCount > 0u) && (NULL == pstIn->ppcItems))
  {
    return DM_INVALID;
  }
  if (pstIn->u32ItemCount > BF_CHAT_REDLINE_MAX_ITEMS)
  {
    return DM_OVERFLOW;
  }
  pstJ = (redline_set_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64BotID = pstIn->i64BotID;
  pstJ->i64ConvID = pstIn->i64ConvID;
  pstJ->u64ExpectedRev = pstIn->u64ExpectedRev;
  pstJ->bForceReplace = pstIn->bForceReplace;
  pstJ->bSupersedeOldSummary = pstIn->bSupersedeOldSummary;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  bf_chat__copy_str(pstJ->stReq.acSource, sizeof(pstJ->stReq.acSource),
                    ((NULL != pstIn->pcSourceOpt) && ('\0' != pstIn->pcSourceOpt[0]))
                        ? pstIn->pcSourceOpt
                        : ((DM_TRUE == pstIn->bForceReplace) ? "user_override" : "bot_sync"));
  if (NULL != pstIn->pcStateFileOpt)
    bf_chat__copy_str(pstJ->stReq.acStateFile, sizeof(pstJ->stReq.acStateFile),
                      pstIn->pcStateFileOpt);
  if (NULL != pstIn->pcHandoffFileOpt)
    bf_chat__copy_str(pstJ->stReq.acHandoffFile, sizeof(pstJ->stReq.acHandoffFile),
                      pstIn->pcHandoffFileOpt);
  if (NULL != pstIn->pcWorkDirOpt)
    bf_chat__copy_str(pstJ->stReq.acWorkDir, sizeof(pstJ->stReq.acWorkDir), pstIn->pcWorkDirOpt);
  for (u32I = 0u; u32I < pstIn->u32ItemCount; u32I++)
  {
    const char *pcItem = pstIn->ppcItems[u32I];
    size_t uSafe = 0u;
    if ((NULL == pcItem) || ('\0' == pcItem[0]))
    {
      continue;
    }
    uSafe = bf_chat__utf8_safe_len(pcItem, strlen(pcItem), BF_CHAT_REDLINE_ITEM_MAX_BYTES);
    if (uSafe > 0u)
    {
      memcpy(pstJ->stReq.aacItems[pstJ->stReq.u32ItemCount], pcItem, uSafe);
      pstJ->stReq.aacItems[pstJ->stReq.u32ItemCount][uSafe] = '\0';
      pstJ->stReq.u32ItemCount++;
    }
  }
  iRc = dm_db_submit(bf_rl__set_db_job, bf_rl__set_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct redline_get_job
{
  int64 i64BotID;
  int64 i64ConvID;
  bf_chat_redline_state_st stOut;
  bf_chat_redline_cb pfDone;
  void *pvUser;
} redline_get_job_st;

static int bf_rl__get_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  redline_get_job_st *pstJ = (redline_get_job_st *)pvUser;
  bf_rl__load_best_db(pstDb, pstJ->i64BotID, pstJ->i64ConvID, &pstJ->stOut, NULL, NULL);
  return DM_OK;
}

static void bf_rl__get_done(dm_in int iRc, dm_io void *pvUser)
{
  redline_get_job_st *pstJ = (redline_get_job_st *)pvUser;
  if ((DM_OK == iRc) && (pstJ->stOut.u64Rev > 0u))
  {
    bf_chat_compact_slot_st *pstSlot =
        bf_chat__compact_slot_find(pstJ->i64BotID, pstJ->i64ConvID, DM_TRUE);
    if (NULL != pstSlot)
    {
      pstSlot->stRedline = pstJ->stOut;
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_redline_get(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                        dm_in bf_chat_redline_cb pfDone, dm_io void *pvUser)
{
  redline_get_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64BotID <= 0) || (NULL == pfDone))
  {
    return DM_INVALID;
  }
  pstJ = (redline_get_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64BotID = i64BotID;
  pstJ->i64ConvID = i64ConvID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_rl__get_db_job, bf_rl__get_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}
