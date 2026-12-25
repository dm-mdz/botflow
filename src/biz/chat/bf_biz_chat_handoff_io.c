/**
 ******************************************************************************
 * @file    bf_biz_chat_handoff_io.c
 * @brief   会话交接单摘要兜底、JSON 序列化、chat_msg 锚点落库与推送发射辅助。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.handoff"

#include "bf_biz_chat_priv.h"
#include "common/bf_dfx_log.h"

#include <dm.h>
#include <dm/fs_util.h>
#include <dm/json.h>

#include <stdio.h>
#include <string.h>

#define BF_CHAT_HANDOFF_STATE_BUDGET 1200u
#define BF_CHAT_HANDOFF_TASKS_BUDGET 900u
#define BF_CHAT_HANDOFF_HUMAN_BUDGET 1600u
#define BF_CHAT_HANDOFF_BOT_BUDGET 900u

static bool_t bf_handoff__is_word_byte(dm_in unsigned char u8Ch)
{
  return (((u8Ch >= 'a') && (u8Ch <= 'z')) || ((u8Ch >= 'A') && (u8Ch <= 'Z')) ||
          ((u8Ch >= '0') && (u8Ch <= '9')) || ('_' == u8Ch) || ('-' == u8Ch))
             ? DM_TRUE
             : DM_FALSE;
}

size_t bf_handoff__safe_trim_boundary(dm_in const char *pcText, dm_in size_t uLen,
                                      dm_in size_t uMaxBytes)
{
  size_t uSafe = 0u;
  size_t uMin = 0u;
  size_t uPos = 0u;

  if ((NULL == pcText) || (0u == uLen) || (0u == uMaxBytes))
  {
    return 0u;
  }
  if (uLen <= uMaxBytes)
  {
    return uLen;
  }
  uSafe = bf_chat__utf8_safe_len(pcText, uLen, uMaxBytes);
  if (0u == uSafe)
  {
    return 0u;
  }
  if (DM_FALSE == bf_handoff__is_word_byte((unsigned char)pcText[uSafe]))
  {
    return uSafe;
  }
  uMin = uSafe - (uSafe / 4u);
  for (uPos = uSafe; uPos > uMin; uPos--)
  {
    if ('\n' == pcText[uPos - 1u])
    {
      return uPos - 1u;
    }
  }
  for (uPos = uSafe; uPos > uMin; uPos--)
  {
    unsigned char u8C = (unsigned char)pcText[uPos - 1u];
    if ((' ' == u8C) || ('\t' == u8C) || ('\r' == u8C))
    {
      return uPos - 1u;
    }
    if ((',' == u8C) || ('.' == u8C) || (';' == u8C) || (':' == u8C) || ('!' == u8C) ||
        ('?' == u8C) || (')' == u8C) || (']' == u8C))
    {
      return uPos;
    }
  }
  return uSafe;
}

static void bf_handoff__append_budget(dm_io bf_chat_strbuf_st *pstSb, dm_in const char *pcHdr,
                                      dm_in const char *pcText, dm_in size_t uMaxBytes)
{
  size_t uSafe = 0u;
  if ((NULL == pcText) || ('\0' == pcText[0]))
  {
    return;
  }
  uSafe = bf_handoff__safe_trim_boundary(pcText, strlen(pcText), uMaxBytes);
  if (0u == uSafe)
  {
    return;
  }
  (void)bf_chat__sb_append_cstr(pstSb, pcHdr);
  (void)bf_chat__sb_append(pstSb, pcText, uSafe);
  (void)bf_chat__sb_append_cstr(pstSb, "\n");
}

static void bf_handoff__utf8_head_chars(dm_in const char *pcText, dm_in uint32 u32MaxChars,
                                        dm_in size_t uMaxBytes, dm_out char *pcOut,
                                        dm_in size_t uCap)
{
  size_t uLen = 0u;
  size_t uPos = 0u;
  size_t uLimit = 0u;
  uint32 u32Chars = 0u;

  if ((NULL == pcOut) || (0u == uCap))
    return;
  pcOut[0] = '\0';
  if ((NULL == pcText) || ('\0' == pcText[0]))
    return;
  uLen = strlen(pcText);
  uLimit = (uMaxBytes < (uCap - 1u)) ? uMaxBytes : (uCap - 1u);
  if (uLen < uLimit)
    uLimit = uLen;
  while (uPos < uLimit)
  {
    unsigned char u8C = (unsigned char)pcText[uPos];
    size_t uCharLen = 1u;
    if ((u8C & 0xE0u) == 0xC0u)
      uCharLen = 2u;
    else if ((u8C & 0xF0u) == 0xE0u)
      uCharLen = 3u;
    else if ((u8C & 0xF8u) == 0xF0u)
      uCharLen = 4u;
    if ((u32Chars >= u32MaxChars) || ((uPos + uCharLen) > uLimit))
      break;
    uPos += uCharLen;
    u32Chars++;
  }
  memcpy(pcOut, pcText, uPos);
  pcOut[uPos] = '\0';
}

static void bf_handoff__utf8_tail_chars(dm_in const char *pcText, dm_in uint32 u32MaxChars,
                                        dm_in size_t uMaxBytes, dm_out char *pcOut,
                                        dm_in size_t uCap)
{
  size_t uLen = 0u;
  size_t uStart = 0u;
  size_t uLimit = 0u;
  uint32 u32Chars = 0u;

  if ((NULL == pcOut) || (0u == uCap))
    return;
  pcOut[0] = '\0';
  if ((NULL == pcText) || ('\0' == pcText[0]))
    return;
  uLen = strlen(pcText);
  uStart = uLen;
  while (uStart > 0u)
  {
    uStart--;
    if (0x80u != (((unsigned char)pcText[uStart]) & 0xC0u))
    {
      u32Chars++;
      if (u32Chars >= u32MaxChars)
        break;
    }
  }
  uLimit = (uMaxBytes < (uCap - 1u)) ? uMaxBytes : (uCap - 1u);
  if ((uLen - uStart) > uLimit)
  {
    uStart = uLen - uLimit;
    while ((uStart < uLen) && (0x80u == (((unsigned char)pcText[uStart]) & 0xC0u)))
      uStart++;
  }
  memcpy(pcOut, pcText + uStart, uLen - uStart);
  pcOut[uLen - uStart] = '\0';
}

static void bf_handoff__append_active_tasks_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                               dm_io bf_chat_strbuf_st *pstSb)
{
  dm_stmt_st *pstS = NULL;
  bf_chat_strbuf_st stBuf;
  bool_t bIsLead = DM_FALSE;

  bf_chat__sb_init(&stBuf);
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT id, status, title FROM task_item "
                          "WHERE assignee_bot_id=?1 AND status IN ('DOING','REVIEW','TODO') "
                          "ORDER BY CASE status WHEN 'DOING' THEN 0 WHEN 'REVIEW' THEN 1 "
                          "ELSE 2 END, updated_ms DESC LIMIT 5;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64BotID);
    while (DM_DB_ROW == dm_db_step(pstS))
    {
      char acTitle[96];
      char acLine[160];
      bf_handoff__utf8_head_chars(dm_db_col_text(pstS, 2), 60u, 80u, acTitle, sizeof(acTitle));
      (void)snprintf(acLine, sizeof(acLine), "#%lld[%s] %s; ", (long long)dm_db_col_int64(pstS, 0),
                     dm_db_col_text(pstS, 1), acTitle);
      (void)bf_chat__sb_append_cstr(&stBuf, acLine);
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT COALESCE(b.org_role,'worker'), "
                          "EXISTS(SELECT 1 FROM chat_proj p WHERE p.manager_bot_id=b.id) "
                          "FROM chat_bot b WHERE b.id=?1;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64BotID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcRole = dm_db_col_text(pstS, 0);
      if ((dm_db_col_int(pstS, 1) > 0) || ((NULL != pcRole) && (0 == strcmp(pcRole, "foreman"))))
        bIsLead = DM_TRUE;
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if ((DM_TRUE == bIsLead) &&
      (DM_OK == dm_db_prep(pstDb,
                           "SELECT id, status, title FROM task_item "
                           "WHERE creator_bot_id=?1 AND assignee_bot_id!=?1 "
                           "AND status IN ('DOING','REVIEW') ORDER BY updated_ms DESC LIMIT 5;",
                           &pstS)))
  {
    (void)dm_db_bind_int64(pstS, 1, i64BotID);
    while (DM_DB_ROW == dm_db_step(pstS))
    {
      char acTitle[96];
      char acLine[160];
      bf_handoff__utf8_head_chars(dm_db_col_text(pstS, 2), 60u, 80u, acTitle, sizeof(acTitle));
      (void)snprintf(acLine, sizeof(acLine), "deleg#%lld[%s] %s; ",
                     (long long)dm_db_col_int64(pstS, 0), dm_db_col_text(pstS, 1), acTitle);
      (void)bf_chat__sb_append_cstr(&stBuf, acLine);
    }
    dm_db_finalize(pstS);
  }
  if ((NULL != stBuf.pcBuf) && (stBuf.uLen > 0u))
    bf_handoff__append_budget(pstSb, "- **Active Tasks**: ", stBuf.pcBuf,
                              BF_CHAT_HANDOFF_TASKS_BUDGET);
  bf_chat__sb_free(&stBuf);
}

static void bf_handoff__append_dm_human_anchors_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                                   dm_io bf_chat_strbuf_st *pstSb)
{
  dm_stmt_st *pstS = NULL;
  bf_chat_strbuf_st stAnchors;

  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT m.conv_seq, m.sender_type, m.body_text "
                          "FROM chat_msg m JOIN chat_conv c ON c.id = m.conv_id "
                          "WHERE c.kind = 'dm_human' "
                          "  AND (m.sender_bot_id = ?1 OR EXISTS ("
                          "       SELECT 1 FROM chat_conv_member cm "
                          "       WHERE cm.conv_id = c.id AND cm.bot_id = ?1)) "
                          "  AND m.queue_state != 'WITHDRAWN' "
                          "  AND m.msg_kind NOT IN ('turn_trace', 'session_handoff') "
                          "  AND m.body_text != '' "
                          "ORDER BY m.created_ms DESC, m.id DESC LIMIT 4;",
                          &pstS))
    return;
  bf_chat__sb_init(&stAnchors);
  (void)dm_db_bind_int64(pstS, 1, i64BotID);
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcSender = dm_db_col_text(pstS, 1);
    const char *pcBody = dm_db_col_text(pstS, 2);
    char acExcerpt[520];
    char acLine[576];
    if ((NULL != pcSender) && (0 == strcmp(pcSender, "bot")))
      bf_handoff__utf8_tail_chars(pcBody, 250u, 512u, acExcerpt, sizeof(acExcerpt));
    else
      bf_handoff__utf8_head_chars(pcBody, 250u, 512u, acExcerpt, sizeof(acExcerpt));
    (void)snprintf(acLine, sizeof(acLine), "#%lld(%s): %s; ", (long long)dm_db_col_int64(pstS, 0),
                   (NULL != pcSender) ? pcSender : "", acExcerpt);
    (void)bf_chat__sb_append_cstr(&stAnchors, acLine);
  }
  dm_db_finalize(pstS);
  if ((NULL != stAnchors.pcBuf) && (stAnchors.uLen > 0u))
    bf_handoff__append_budget(pstSb, "- **Recent dm_human (Priority)**: ", stAnchors.pcBuf,
                              BF_CHAT_HANDOFF_HUMAN_BUDGET);
  bf_chat__sb_free(&stAnchors);
}

static void bf_handoff__append_dm_bot_anchors_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                                 dm_io bf_chat_strbuf_st *pstSb)
{
  dm_stmt_st *pstS = NULL;
  bf_chat_strbuf_st stAnchors;

  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT m.conv_seq, m.sender_type, m.body_text "
                          "FROM chat_msg m JOIN chat_conv c ON c.id = m.conv_id "
                          "WHERE c.kind = 'dm_bot' "
                          "  AND (m.sender_bot_id = ?1 OR EXISTS ("
                          "       SELECT 1 FROM chat_conv_member cm "
                          "       WHERE cm.conv_id = c.id AND cm.bot_id = ?1)) "
                          "  AND m.queue_state != 'WITHDRAWN' "
                          "  AND m.msg_kind NOT IN ('turn_trace', 'session_handoff') "
                          "  AND m.body_text != '' "
                          "ORDER BY m.created_ms DESC, m.id DESC LIMIT 3;",
                          &pstS))
    return;
  bf_chat__sb_init(&stAnchors);
  (void)dm_db_bind_int64(pstS, 1, i64BotID);
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcSender = dm_db_col_text(pstS, 1);
    char acExcerpt[368];
    char acLine[424];
    bf_handoff__utf8_head_chars(dm_db_col_text(pstS, 2), 150u, 360u, acExcerpt, sizeof(acExcerpt));
    (void)snprintf(acLine, sizeof(acLine), "#%lld(%s): %s; ", (long long)dm_db_col_int64(pstS, 0),
                   (NULL != pcSender) ? pcSender : "", acExcerpt);
    (void)bf_chat__sb_append_cstr(&stAnchors, acLine);
  }
  dm_db_finalize(pstS);
  if ((NULL != stAnchors.pcBuf) && (stAnchors.uLen > 0u))
    bf_handoff__append_budget(pstSb, "- **Recent dm_bot**: ", stAnchors.pcBuf,
                              BF_CHAT_HANDOFF_BOT_BUDGET);
  bf_chat__sb_free(&stAnchors);
}

void bf_handoff__inherit_prev_meta_db(dm_in dm_db_st *pstDb, dm_in const char *pcPrevMetaOpt,
                                      dm_io bf_chat_handoff_trigger_job_st *pstJ)
{
  dm_stmt_st *pstS = NULL;

  if (NULL == pstJ)
    return;
  if ((NULL != pcPrevMetaOpt) && ('{' == pcPrevMetaOpt[0]))
  {
    dm_json_doc_t *pstDoc = dm_json_read(pcPrevMetaOpt, strlen(pcPrevMetaOpt), 0u, NULL);
    if (NULL != pstDoc)
    {
      const dm_json_val_t *pstR = dm_json_doc_root(pstDoc);
      const char *pcV = NULL;
      if (('\0' == pstJ->acStateFile[0]) &&
          (NULL != (pcV = dm_json_str(pstR, "/state_file", NULL))) && ('\0' != pcV[0]))
        bf_chat__copy_str(pstJ->acStateFile, sizeof(pstJ->acStateFile), pcV);
      if (('\0' == pstJ->acHandoffFile[0]) &&
          (NULL != (pcV = dm_json_str(pstR, "/handoff_file", NULL))) && ('\0' != pcV[0]))
        bf_chat__copy_str(pstJ->acHandoffFile, sizeof(pstJ->acHandoffFile), pcV);
      if (('\0' == pstJ->acWorkDir[0]) && (NULL != (pcV = dm_json_str(pstR, "/work_dir", NULL))) &&
          ('\0' != pcV[0]))
        bf_chat__copy_str(pstJ->acWorkDir, sizeof(pstJ->acWorkDir), pcV);
      if ((NULL == pstJ->pcMustReadJson) &&
          (NULL != (pcV = dm_json_str(pstR, "/must_read", NULL))) && ('\0' != pcV[0]))
        pstJ->pcMustReadJson = bf_chat__strdup(pcV);
      dm_json_doc_free(pstDoc);
    }
  }
  if (('\0' == pstJ->acWorkDir[0]) && (NULL != pstDb))
  {
    if (('\0' != pstJ->acLocalDeviceID[0]) &&
        (DM_OK == dm_db_prep(pstDb,
                             "SELECT w.local_work_dir FROM ws_bot_work_dir w "
                             "JOIN chat_bot b ON b.bot_uid = w.bot_uid "
                             "WHERE b.id = ?1 AND w.device_id = ?2 LIMIT 1;",
                             &pstS)))
    {
      (void)dm_db_bind_int64(pstS, 1, pstJ->i64BotID);
      (void)dm_db_bind_text(pstS, 2, pstJ->acLocalDeviceID, -1);
      if (DM_DB_ROW == dm_db_step(pstS))
        bf_chat__copy_str(pstJ->acWorkDir, sizeof(pstJ->acWorkDir), dm_db_col_text(pstS, 0));
      dm_db_finalize(pstS);
      pstS = NULL;
    }
    if (('\0' == pstJ->acWorkDir[0]) &&
        (DM_OK == dm_db_prep(pstDb,
                             "SELECT w.local_work_dir FROM ws_bot_work_dir w "
                             "JOIN chat_bot b ON b.bot_uid = w.bot_uid "
                             "WHERE b.id = ?1 ORDER BY w.updated_ms DESC LIMIT 1;",
                             &pstS)))
    {
      (void)dm_db_bind_int64(pstS, 1, pstJ->i64BotID);
      if (DM_DB_ROW == dm_db_step(pstS))
        bf_chat__copy_str(pstJ->acWorkDir, sizeof(pstJ->acWorkDir), dm_db_col_text(pstS, 0));
      dm_db_finalize(pstS);
    }
  }
}

void bf_handoff__build_fallback_db(dm_in dm_db_st *pstDb,
                                   dm_io bf_chat_handoff_trigger_job_st *pstJ)
{
  bf_chat_strbuf_st stSb;
  char acHead[160];
  size_t uFinal = 0u;

  bf_chat__sb_init(&stSb);
  (void)snprintf(acHead, sizeof(acHead),
                 "## Session Handoff (bot=#%lld conv=#%lld zone=%s compacts=%u)\n",
                 (long long)pstJ->i64BotID, (long long)pstJ->i64ConvID,
                 ('\0' != pstJ->acZone[0]) ? pstJ->acZone : "RED", pstJ->u32CompactCount);
  (void)bf_chat__sb_append_cstr(&stSb, acHead);

  if ('\0' != pstJ->acStateFile[0])
  {
    char *pcState = NULL;
    size_t uLen = 0u;
    if ((DM_OK == dm_fs_read_file(pstJ->acStateFile, 64u * 1024u, &pcState, &uLen)) &&
        (NULL != pcState))
    {
      bf_handoff__append_budget(&stSb, "- **State**: ", pcState, BF_CHAT_HANDOFF_STATE_BUDGET);
      dm_free(pcState);
    }
  }
  bf_handoff__append_active_tasks_db(pstDb, pstJ->i64BotID, &stSb);
  bf_handoff__append_dm_human_anchors_db(pstDb, pstJ->i64BotID, &stSb);
  bf_handoff__append_dm_bot_anchors_db(pstDb, pstJ->i64BotID, &stSb);
  if ((NULL != stSb.pcBuf) && (stSb.uLen > 0u))
  {
    uFinal = bf_handoff__safe_trim_boundary(stSb.pcBuf, stSb.uLen, BF_CHAT_HANDOFF_SUMMARY_MAX);
    memcpy(pstJ->stOut.acSummary, stSb.pcBuf, uFinal);
    pstJ->stOut.acSummary[uFinal] = '\0';
  }
  bf_chat__sb_free(&stSb);
}

int bf_handoff__build_card_json(dm_io bf_chat_handoff_trigger_job_st *pstJ)
{
  dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
  dm_json_mut_val_t *pstO = NULL;
  char *pcRaw = NULL;
  size_t uLen = 0u;

  if (NULL == pstDoc)
  {
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "kind", "handoff");
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "old_sess", pstJ->stOut.acOldSess);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "new_sess", pstJ->stOut.acNewSess);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "reason", pstJ->stOut.acReason);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "mode", pstJ->stOut.acMode);
  (void)dm_json_mut_obj_add_u64(pstDoc, pstO, "before_tokens", pstJ->u64BeforeTokens);
  (void)dm_json_mut_obj_add_u64(pstDoc, pstO, "context_window", pstJ->u64ContextWindow);
  (void)dm_json_mut_obj_add_u64(pstDoc, pstO, "compact_count", pstJ->u32CompactCount);
  (void)dm_json_mut_obj_add_u64(pstDoc, pstO, "handoff_seq", pstJ->stOut.u32HandoffSeq);
  if ('\0' != pstJ->acStateFile[0])
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "state_file", pstJ->acStateFile);
  }
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "summary", pstJ->stOut.acSummary);
  pcRaw = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcRaw)
  {
    return DM_ALLOC;
  }
  pstJ->pcCardJson = bf_chat__strdup(pcRaw);
  dm_json_free(pcRaw);
  return (NULL != pstJ->pcCardJson) ? DM_OK : DM_ALLOC;
}

int bf_handoff__build_meta_json(dm_io bf_chat_handoff_trigger_job_st *pstJ)
{
  dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
  dm_json_mut_val_t *pstO = NULL;
  char *pcRaw = NULL;
  size_t uLen = 0u;

  if (NULL == pstDoc)
  {
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  if ('\0' != pstJ->acStateFile[0])
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "state_file", pstJ->acStateFile);
  }
  if ('\0' != pstJ->acHandoffFile[0])
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "handoff_file", pstJ->acHandoffFile);
  }
  if ('\0' != pstJ->acWorkDir[0])
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "work_dir", pstJ->acWorkDir);
  }
  if ((NULL != pstJ->pcMustReadJson) && ('\0' != pstJ->pcMustReadJson[0]))
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "must_read", pstJ->pcMustReadJson);
  }
  (void)dm_json_mut_obj_add_str(
      pstDoc, pstO, "handoff_mode",
      (0 == strcmp(pstJ->stOut.acMode, "kernel_fallback")) ? "crash_recovery" : "graceful");
  pcRaw = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcRaw)
  {
    return DM_ALLOC;
  }
  pstJ->pcMetaJson = bf_chat__strdup(pcRaw);
  dm_json_free(pcRaw);
  return (NULL != pstJ->pcMetaJson) ? DM_OK : DM_ALLOC;
}

int bf_handoff__insert_msg_ex_db(dm_in dm_db_st *pstDb, dm_io bf_chat_handoff_trigger_job_st *pstJ,
                                 dm_in const char *pcActionIdOpt, dm_out bool_t *pbDedupHitOut)
{
  char acClientID[192];
  char acNonce[BF_CHAT_UID_CAP];
  bf_chat_sys_msg_in_st stSysIn;
  bf_chat_sys_msg_out_st stSysOut;
  int iRc = DM_OK;

  if (NULL != pbDedupHitOut)
  {
    *pbDedupHitOut = DM_FALSE;
  }
  if ((NULL != pcActionIdOpt) && ('\0' != pcActionIdOpt[0]))
  {
    (void)snprintf(acClientID, sizeof(acClientID), "handoff:%lld:%lld:%s",
                   (long long)pstJ->i64ConvID, (long long)pstJ->i64BotID, pcActionIdOpt);
  }
  else
  {
    bf_chat__gen_uuid(acNonce, sizeof(acNonce));
    (void)snprintf(acClientID, sizeof(acClientID), "handoff:%lld:%lld:%s",
                   (long long)pstJ->i64ConvID, (long long)pstJ->i64BotID, acNonce);
  }
  memset(&stSysIn, 0, sizeof(stSysIn));
  stSysIn.i64ConvID = pstJ->i64ConvID;
  stSysIn.i64SenderBotID = pstJ->i64BotID;
  stSysIn.pcClientMsgID = acClientID;
  stSysIn.pcMsgKind = "session_handoff";
  stSysIn.pcStatus = "done";
  stSysIn.pcBodyText = pstJ->stOut.acSummary;
  stSysIn.pcCardJson = pstJ->pcCardJson;
  stSysIn.pcOriginDeviceID = pstJ->acLocalDeviceID;
  stSysIn.i64NowMs = pstJ->i64NowMs;
  iRc = bf_chat__db_insert_system_msg_ex(pstDb, &stSysIn, &stSysOut);
  if (DM_OK == iRc)
  {
    pstJ->stOut.i64MsgID = stSysOut.i64MsgID;
    pstJ->stOut.i64ConvSeq = stSysOut.i64ConvSeq;
    bf_chat__copy_str(pstJ->acMsgUid, sizeof(pstJ->acMsgUid), stSysOut.acMsgUID);
    if (NULL != pbDedupHitOut)
    {
      *pbDedupHitOut = stSysOut.bDedupHit;
    }
  }
  return iRc;
}

int bf_handoff__insert_msg_db(dm_in dm_db_st *pstDb, dm_io bf_chat_handoff_trigger_job_st *pstJ)
{
  return bf_handoff__insert_msg_ex_db(pstDb, pstJ, NULL, NULL);
}

void bf_handoff__emit_push(dm_in const bf_chat_handoff_trigger_job_st *pstJ)
{
  bf_chat_strbuf_st stSb;
  char acHead[448];

  bf_chat__sb_init(&stSb);
  (void)snprintf(
      acHead, sizeof(acHead),
      "{\"event\":\"msg_created\",\"kind\":\"session_handoff\",\"id\":%lld,\"msg_id\":%lld,"
      "\"conv_id\":%lld,\"conv_seq\":%lld,\"sender_type\":\"system\",\"sender_bot_id\":%lld,"
      "\"msg_kind\":\"session_handoff\",\"queue_state\":\"SENT\",\"created_ms\":%lld,"
      "\"finished_at_ms\":%lld,\"handoff_seq\":%u,\"msg_uid\":\"",
      (long long)pstJ->stOut.i64MsgID, (long long)pstJ->stOut.i64MsgID, (long long)pstJ->i64ConvID,
      (long long)pstJ->stOut.i64ConvSeq, (long long)pstJ->i64BotID, (long long)pstJ->i64NowMs,
      (long long)pstJ->i64NowMs, pstJ->stOut.u32HandoffSeq);
  if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acHead)) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acMsgUid)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"body_text\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->stOut.acSummary)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"card_json\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, (NULL != pstJ->pcCardJson) ? pstJ->pcCardJson
                                                                                  : "{}")) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"blocks_json\":\"[]\",\"attachments_json\":"
                                               "\"[]\"}")))
  {
    bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "session.handoff", stSb.pcBuf);
    bf_chat__emit_push(BF_CHAT_TOPIC_TURN_STREAM, "session.handoff", stSb.pcBuf);
  }
  bf_chat__sb_free(&stSb);
  if ('\0' != pstJ->acMsgUid[0])
  {
    bf_chat__notify_sync_change("msg", pstJ->acMsgUid, NULL);
  }
  {
    bf_dfx_ctx_st stDfx;
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "HANDOFF_COMMIT";
    stDfx.i64ConvID = pstJ->i64ConvID;
    stDfx.i64BotID = pstJ->i64BotID;
    BF_DFX_INFO(&stDfx, "mode=%s reason=%s seq=%u summary_len=%llu", pstJ->stOut.acMode,
                pstJ->stOut.acReason, (unsigned)pstJ->stOut.u32HandoffSeq,
                (unsigned long long)strlen(pstJ->stOut.acSummary));
  }
}

bool_t bf_chat_is_bot_handoff_busy(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;

  if (i64BotID <= 0)
  {
    return DM_FALSE;
  }
  if (DM_TRUE == bf_chat__is_bot_retiring(i64BotID))
  {
    return DM_TRUE;
  }
  for (u32I = 0u; u32I < BF_CHAT_HANDOFF_SLOTS; u32I++)
  {
    const bf_handoff_slot_st *pstS = &g_astHandoffSlots[u32I];
    if ((DM_TRUE == pstS->bUsed) && (pstS->i64BotID == i64BotID) &&
        ((DM_TRUE == pstS->bHandoffInFlight) || (DM_TRUE == pstS->bPendingAfterTurn) ||
         (NULL != pstS->pstDeferred)))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}
