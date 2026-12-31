/**
 ******************************************************************************
 * @file    bf_biz_chat_session.c
 * @brief   B2 原生会话单条精准查询、SQLite 历史重建续聊上下文摘要、
 *          以及上下文黄金水位平滑交接（handoff_summary）持久化（BF-277）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.sess"

#include "bf_biz_chat_priv.h"
#include "bf_biz_chat_state_slot.h"

#include "common/bf_dfx_log.h"
#include <dm/utf8.h>
#include <stdio.h>
#include <string.h>

#define BF_CHAT_REC_DEFAULT_MSGS 12u
#define BF_CHAT_REC_MAX_MSGS 32u
#define BF_CHAT_REC_DEFAULT_BYTES 2560u
#define BF_CHAT_REC_LINE_RUNES 120u

/* ========================================================================== */
/* UTF-8 安全字节截断与历史摘要构建辅助（DB 线程纯数据操作）                   */
/* ========================================================================== */

static size_t bf_chat__sess_utf8_safe_len(dm_in const char *pcStr, dm_in size_t uLen,
                                          dm_in size_t uMaxBytes)
{
  size_t uCut = (uLen < uMaxBytes) ? uLen : uMaxBytes;
  const char *pcNul = NULL;

  if ((NULL == pcStr) || (0u == uCut))
  {
    return 0u;
  }
  pcNul = (const char *)memchr(pcStr, '\0', uCut);
  if (NULL != pcNul)
  {
    uCut = (size_t)(pcNul - pcStr);
  }
  return dm_utf8_safe_len(pcStr, uCut, uCut);
}

typedef struct rec_msg_item
{
  char acRole[16];
  char acKind[24];
  char acExcerpt[512];
} rec_msg_item_st;

static void bf_chat__rec_compact_text(dm_in const char *pcIn, dm_out char *pcOut, dm_in size_t uCap)
{
  char acTmp[512];
  size_t uI = 0u;
  size_t uO = 0u;
  bool_t bPrevSpace = DM_FALSE;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  pcOut[0] = '\0';
  if ((NULL == pcIn) || ('\0' == pcIn[0]))
  {
    return;
  }
  bf_chat__utf8_prefix(pcIn, BF_CHAT_REC_LINE_RUNES, acTmp, sizeof(acTmp));
  for (uI = 0u; ('\0' != acTmp[uI]) && ((uO + 1u) < uCap); uI++)
  {
    char cCh = acTmp[uI];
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
  pcOut[uO] = '\0';
}

int bf_chat__db_build_history_summary(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                      dm_in uint32 u32MaxMsgs, dm_in size_t uMaxBytes,
                                      dm_in const char *pcHeader, dm_out char **ppcOut,
                                      dm_out size_t *puLenOut)
{
  dm_stmt_st *pstStmt = NULL;
  rec_msg_item_st *pastItems = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32StartIdx = 0u;
  uint32 u32I = 0u;
  bf_chat_strbuf_st stSb;
  int iRc = DM_OK;

  *ppcOut = NULL;
  *puLenOut = 0u;
  pastItems = (rec_msg_item_st *)dm_calloc_tag(u32MaxMsgs, sizeof(*pastItems), DM_MEM_TAG_SCENARIO);
  if (NULL == pastItems)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT sender_type, msg_kind, body_text "
                   "FROM chat_msg "
                   "WHERE conv_id=?1 AND queue_state != 'WITHDRAWN' AND msg_kind != 'turn_trace' "
                   "AND (body_text != '' OR msg_kind = 'session_handoff') "
                   "ORDER BY conv_seq DESC LIMIT ?2;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    dm_free_tag(pastItems);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
  (void)dm_db_bind_int(pstStmt, 2, (int)u32MaxMsgs);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (u32Cnt < u32MaxMsgs))
  {
    const char *pcRole = dm_db_col_text(pstStmt, 0);
    const char *pcKind = dm_db_col_text(pstStmt, 1);
    const char *pcBody = dm_db_col_text(pstStmt, 2);
    bf_chat__copy_str(pastItems[u32Cnt].acRole, sizeof(pastItems[0].acRole),
                      (NULL != pcRole) ? pcRole : "user");
    bf_chat__copy_str(pastItems[u32Cnt].acKind, sizeof(pastItems[0].acKind),
                      (NULL != pcKind) ? pcKind : "text");
    bf_chat__rec_compact_text(pcBody, pastItems[u32Cnt].acExcerpt, sizeof(pastItems[0].acExcerpt));
    if (('\0' != pastItems[u32Cnt].acExcerpt[0]) ||
        (0 == strcmp(pastItems[u32Cnt].acKind, "session_handoff")))
    {
      u32Cnt++;
    }
  }
  dm_db_finalize(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    iRc = DM_OK;
  }
  if ((DM_OK != iRc) || (0u == u32Cnt))
  {
    dm_free_tag(pastItems);
    return iRc;
  }

  /* 反转为时间正序（旧 -> 新） */
  for (u32I = 0u; u32I < (u32Cnt / 2u); u32I++)
  {
    rec_msg_item_st stTmp = pastItems[u32I];
    pastItems[u32I] = pastItems[u32Cnt - 1u - u32I];
    pastItems[u32Cnt - 1u - u32I] = stTmp;
  }
  /* 若带恢复/交接标题且存在最近 compaction / session_handoff 摘要，从该交接锚点起拼装；/history
   * 传空标题则保留全量近 N 条 */
  if ((NULL != pcHeader) && ('\0' != pcHeader[0]))
  {
    for (u32I = u32Cnt; u32I > 0u; u32I--)
    {
      if ((0 == strcmp(pastItems[u32I - 1u].acKind, "compaction")) ||
          (0 == strcmp(pastItems[u32I - 1u].acKind, "session_handoff")))
      {
        u32StartIdx = u32I - 1u;
        break;
      }
    }
  }

  bf_chat__sb_init(&stSb);
  iRc = bf_chat__sb_append_cstr(&stSb, pcHeader);
  {
    uint32 u32Emitted = 0u;
    for (u32I = u32StartIdx; (DM_OK == iRc) && (u32I < u32Cnt); u32I++)
    {
      const char *pcTag = "user";
      char acLine[600];
      if ('\0' == pastItems[u32I].acExcerpt[0])
      {
        continue;
      }
      if ((0 == strcmp(pastItems[u32I].acKind, "compaction")) ||
          (0 == strcmp(pastItems[u32I].acKind, "session_handoff")))
      {
        pcTag = "handoff";
      }
      else if (0 == strcmp(pastItems[u32I].acRole, "bot"))
      {
        pcTag = "assistant";
      }
      else if (0 == strcmp(pastItems[u32I].acRole, "system"))
      {
        pcTag = "system";
      }
      (void)snprintf(acLine, sizeof(acLine), "- [%s]: %s\n", pcTag, pastItems[u32I].acExcerpt);
      if ((stSb.uLen + strlen(acLine)) > uMaxBytes)
      {
        break;
      }
      iRc = bf_chat__sb_append_cstr(&stSb, acLine);
      u32Emitted++;
    }
    dm_free_tag(pastItems);
    if ((DM_OK != iRc) || (NULL == stSb.pcBuf) || (0u == u32Emitted))
    {
      bf_chat__sb_free(&stSb);
      return iRc;
    }
  }
  {
    size_t uSafe = bf_chat__sess_utf8_safe_len(stSb.pcBuf, stSb.uLen, uMaxBytes);
    stSb.pcBuf[uSafe] = '\0';
    *ppcOut = stSb.pcBuf;
    *puLenOut = uSafe;
  }
  return DM_OK;
}

/* ========================================================================== */
/* 1. bf_chat_session_find：精准查询单条 chat_session_ref                      */
/* ========================================================================== */

typedef struct sess_find_job
{
  int64 i64BotID;
  int64 i64ConvID;
  char acDeviceID[BF_CHAT_DEV_CAP];
  char acVendor[BF_CHAT_SHORT_CAP];
  bool_t bFound;
  bf_chat_session_ref_st stOut;
  bf_chat_sess_find_cb pfDone;
  void *pvUser;
} sess_find_job_st;

static int bf_chat__sess_find_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sess_find_job_st *pstJ = (sess_find_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ('\0' != pstJ->acDeviceID[0])
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT id, bot_id, device_id, vendor, native_sess_id, cwd_norm, "
                     "       skip_perms, created_ms, updated_ms, last_seen_conv_seq "
                     "FROM chat_session_ref "
                     "WHERE bot_id=?1 AND device_id=?2 AND vendor=?3 "
                     "  AND native_sess_id != '' LIMIT 1;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->acDeviceID, -1);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->acVendor, -1);
    }
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT id, bot_id, device_id, vendor, native_sess_id, cwd_norm, "
                     "       skip_perms, created_ms, updated_ms, last_seen_conv_seq "
                     "FROM chat_session_ref "
                     "WHERE bot_id=?1 AND vendor=?2 AND native_sess_id != '' "
                     "ORDER BY updated_ms DESC, id DESC LIMIT 1;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->acVendor, -1);
    }
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    pstJ->bFound = DM_TRUE;
    pstJ->stOut.i64ID = dm_db_col_int64(pstStmt, 0);
    pstJ->stOut.i64BotID = dm_db_col_int64(pstStmt, 1);
    pstJ->stOut.i64ConvID = 0;
    bf_chat__copy_str(pstJ->stOut.acDeviceID, sizeof(pstJ->stOut.acDeviceID),
                      dm_db_col_text(pstStmt, 2));
    bf_chat__copy_str(pstJ->stOut.acVendor, sizeof(pstJ->stOut.acVendor),
                      dm_db_col_text(pstStmt, 3));
    bf_chat__copy_str(pstJ->stOut.acNativeSessID, sizeof(pstJ->stOut.acNativeSessID),
                      dm_db_col_text(pstStmt, 4));
    bf_chat__copy_str(pstJ->stOut.acCwdNorm, sizeof(pstJ->stOut.acCwdNorm),
                      dm_db_col_text(pstStmt, 5));
    pstJ->stOut.bSkipPerms = (0 != dm_db_col_int(pstStmt, 6)) ? DM_TRUE : DM_FALSE;
    pstJ->stOut.i64CreatedMs = dm_db_col_int64(pstStmt, 7);
    pstJ->stOut.i64UpdatedMs = dm_db_col_int64(pstStmt, 8);
    pstJ->stOut.i64LastSeenConvSeq = dm_db_col_int64(pstStmt, 9);
    iRc = DM_OK;
  }
  dm_db_finalize(pstStmt);
  return iRc;
}

static void bf_chat__sess_find_done(dm_in int iRc, dm_io void *pvUser)
{
  sess_find_job_st *pstJ = (sess_find_job_st *)pvUser;
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->bFound, (DM_TRUE == pstJ->bFound) ? &pstJ->stOut : NULL, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

const char *bf_chat__norm_sess_device_id(dm_in const char *pcDev)
{
  const char *pcLocal = g_stBfChatMgr.acLocalDeviceID;
  if ('\0' == pcLocal[0])
  {
    return ((NULL != pcDev) && ('\0' != pcDev[0])) ? pcDev : "dev_local";
  }
  if ((NULL == pcDev) || ('\0' == pcDev[0]) || (0 == strcmp(pcDev, "local")) ||
      (0 == strcmp(pcDev, "dev_local")))
  {
    return pcLocal;
  }
  return pcDev;
}

int bf_chat_session_find(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in const char *pcDeviceID,
                         dm_in const char *pcVendor, dm_in bf_chat_sess_find_cb pfDone,
                         dm_io void *pvUser)
{
  sess_find_job_st *pstJ = NULL;
  const char *pcNormDev = "";
  int iRc = DM_OK;

  if ((i64BotID <= 0) || bf_chat__str_blank(pcVendor))
  {
    return DM_INVALID;
  }
  pstJ = (sess_find_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64BotID = i64BotID;
  pstJ->i64ConvID = i64ConvID;
  if ((NULL != pcDeviceID) && ('\0' != pcDeviceID[0]))
  {
    pcNormDev = bf_chat__norm_sess_device_id(pcDeviceID);
  }
  bf_chat__copy_str(pstJ->acDeviceID, sizeof(pstJ->acDeviceID), pcNormDev);
  bf_chat__copy_str(pstJ->acVendor, sizeof(pstJ->acVendor), pcVendor);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__sess_find_db_job, bf_chat__sess_find_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ========================================================================== */
/* 2. bf_chat_build_recovery_context：SQLite 最近历史摘要重建续聊上下文        */
/* ========================================================================== */

typedef struct rec_ctx_job
{
  int64 i64ConvID;
  int64 i64BotID;
  uint32 u32MaxMsgs;
  size_t uMaxBytes;
  char *pcContext;
  size_t uLen;
  bf_chat_recovery_ctx_cb pfDone;
  void *pvUser;
} rec_ctx_job_st;

static int bf_chat__rec_ctx_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  rec_ctx_job_st *pstJ = (rec_ctx_job_st *)pvUser;
  static const char s_acHdr[] =
      "[SESSION_RECOVERY_CONTEXT]\n"
      "The previous native CLI session is unavailable. Recent conversation history:\n";
  char acCapsule[BF_STATE_CAPSULE_MAX_BYTES + 1u];
  size_t uCapLen = 0u;

  acCapsule[0] = '\0';
  if ((DM_OK == bf_chat_state_slot_load_capsule_db(pstDb, pstJ->i64ConvID, acCapsule,
                                                   sizeof(acCapsule), &uCapLen)) &&
      (uCapLen > 0u))
  {
    char acDelta[BF_STATE_DELTA_MAX_BYTES + 1u];
    size_t uDeltaLen = 0u;
    bf_chat_strbuf_st stSb;
    int iRc = DM_OK;
    bf_chat__sb_init(&stSb);
    (void)bf_chat_state_slot_build_away_delta_db(pstDb, pstJ->i64ConvID, 0, pstJ->uMaxBytes,
                                                 acDelta, sizeof(acDelta), &uDeltaLen);
    iRc = bf_chat__sb_append_cstr(&stSb, s_acHdr);
    if (DM_OK == iRc)
      iRc = bf_chat__sb_append_cstr(&stSb, acCapsule);
    if ((DM_OK == iRc) && (uDeltaLen > 0u))
      iRc = bf_chat__sb_append_cstr(&stSb, acDelta);
    if ((DM_OK == iRc) && (NULL != stSb.pcBuf))
    {
      size_t uSafe = bf_chat__sess_utf8_safe_len(stSb.pcBuf, stSb.uLen, pstJ->uMaxBytes);
      stSb.pcBuf[uSafe] = '\0';
      pstJ->pcContext = stSb.pcBuf;
      pstJ->uLen = uSafe;
      return DM_OK;
    }
    bf_chat__sb_free(&stSb);
  }
  return bf_chat__db_build_history_summary(pstDb, pstJ->i64ConvID, pstJ->u32MaxMsgs,
                                           pstJ->uMaxBytes, s_acHdr, &pstJ->pcContext, &pstJ->uLen);
}

static void bf_chat__rec_ctx_done(dm_in int iRc, dm_io void *pvUser)
{
  rec_ctx_job_st *pstJ = (rec_ctx_job_st *)pvUser;
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, (NULL != pstJ->pcContext) ? pstJ->pcContext : "", pstJ->uLen, pstJ->pvUser);
  }
  if (NULL != pstJ->pcContext)
  {
    dm_free_tag(pstJ->pcContext);
  }
  dm_free_tag(pstJ);
}

int bf_chat_build_recovery_context(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                   dm_in uint32 u32MaxMsgs, dm_in size_t uMaxBytes,
                                   dm_in bf_chat_recovery_ctx_cb pfDone, dm_io void *pvUser)
{
  rec_ctx_job_st *pstJ = NULL;
  uint32 u32Lim = (0u == u32MaxMsgs) ? BF_CHAT_REC_DEFAULT_MSGS : u32MaxMsgs;
  size_t uBytes = (0u == uMaxBytes) ? BF_CHAT_REC_DEFAULT_BYTES : uMaxBytes;
  int iRc = DM_OK;

  if (i64ConvID <= 0)
  {
    return DM_INVALID;
  }
  if (u32Lim > BF_CHAT_REC_MAX_MSGS)
  {
    u32Lim = BF_CHAT_REC_MAX_MSGS;
  }
  if (uBytes > BF_CHAT_RECOVERY_PREAMBLE_MAX)
  {
    uBytes = BF_CHAT_RECOVERY_PREAMBLE_MAX;
  }
  pstJ = (rec_ctx_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ConvID = i64ConvID;
  pstJ->i64BotID = i64BotID;
  pstJ->u32MaxMsgs = u32Lim;
  pstJ->uMaxBytes = uBytes;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__rec_ctx_db_job, bf_chat__rec_ctx_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ========================================================================== */
/* 3. bf_chat_handoff_persist：黄金水位交接摘要落库 + 清旧会话引用 + 存前导    */
/* ========================================================================== */

typedef struct handoff_job
{
  int64 i64BotID;
  int64 i64ConvID;
  uint64 u64UsedTokens;
  uint64 u64ContextWindow;
  char acLocalDeviceID[BF_CHAT_DEV_CAP];
  char acActionId[96];
  char *pcExplicitSummary;
  char *pcPersistedSummary;
  int64 i64MsgID;
  int64 i64ConvSeq;
  char acMsgUID[BF_CHAT_UID_CAP];
  bool_t bDedupHit;
  bf_chat_id_cb pfDone;
  void *pvUser;
} handoff_job_st;

static int bf_chat__handoff_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  handoff_job_st *pstJ = (handoff_job_st *)pvUser;
  char acCard[192];
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  if ((NULL != pstJ->pcExplicitSummary) && ('\0' != pstJ->pcExplicitSummary[0]))
  {
    pstJ->pcPersistedSummary = bf_chat__strdup(pstJ->pcExplicitSummary);
    if (NULL == pstJ->pcPersistedSummary)
    {
      return DM_ALLOC;
    }
  }
  else
  {
    size_t uLen = 0u;
    iRc = bf_chat__db_build_history_summary(
        pstDb, pstJ->i64ConvID, 10u, 1536u,
        "## Context Watermark Handoff Summary\nRecent key turns preserved for clean session:\n",
        &pstJ->pcPersistedSummary, &uLen);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    if ((NULL == pstJ->pcPersistedSummary) || (0u == uLen))
    {
      pstJ->pcPersistedSummary = bf_chat__strdup(
          "## Context Watermark Handoff Summary\nContinue cleanly in a fresh native session.");
      if (NULL == pstJ->pcPersistedSummary)
      {
        return DM_ALLOC;
      }
    }
  }

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)snprintf(acCard, sizeof(acCard),
                 "{\"mode\":\"watermark_handoff\",\"before_tokens\":%llu,\"after_tokens\":0,"
                 "\"context_window\":%llu}",
                 (unsigned long long)pstJ->u64UsedTokens,
                 (unsigned long long)pstJ->u64ContextWindow);
  {
    char acClientID[160];
    char acNonce[BF_CHAT_UID_CAP];
    bf_chat_sys_msg_in_st stSysIn;
    bf_chat_sys_msg_out_st stSysOut;
    if ('\0' != pstJ->acActionId[0])
    {
      (void)snprintf(acClientID, sizeof(acClientID), "wm_handoff:%lld:%lld:%s",
                     (long long)pstJ->i64ConvID, (long long)pstJ->i64BotID, pstJ->acActionId);
    }
    else
    {
      bf_chat__gen_uuid(acNonce, sizeof(acNonce));
      (void)snprintf(acClientID, sizeof(acClientID), "wm_handoff:%lld:%lld:%s",
                     (long long)pstJ->i64ConvID, (long long)pstJ->i64BotID, acNonce);
    }
    memset(&stSysIn, 0, sizeof(stSysIn));
    stSysIn.i64ConvID = pstJ->i64ConvID;
    stSysIn.i64SenderBotID = pstJ->i64BotID;
    stSysIn.pcClientMsgID = acClientID;
    stSysIn.pcMsgKind = "compaction";
    stSysIn.pcBodyText = pstJ->pcPersistedSummary;
    stSysIn.pcCardJson = acCard;
    stSysIn.pcOriginDeviceID = pstJ->acLocalDeviceID;
    stSysIn.i64NowMs = i64Now;
    iRc = bf_chat__db_insert_system_msg_ex(pstDb, &stSysIn, &stSysOut);
    if (DM_OK == iRc)
    {
      pstJ->i64MsgID = stSysOut.i64MsgID;
      pstJ->i64ConvSeq = stSysOut.i64ConvSeq;
      bf_chat__copy_str(pstJ->acMsgUID, sizeof(pstJ->acMsgUID), stSysOut.acMsgUID);
      pstJ->bDedupHit = stSysOut.bDedupHit;
    }
  }
  if ((DM_OK == iRc) && (DM_FALSE == pstJ->bDedupHit))
  {
    bf_chat_soft_reset_in_st stSr;
    bf_chat_state_slot_st stSlot;
    memset(&stSr, 0, sizeof(stSr));
    stSr.i64BotID = pstJ->i64BotID;
    stSr.i64ConvID = pstJ->i64ConvID;
    stSr.bPendingInject = DM_TRUE;
    stSr.pcSummaryOpt = pstJ->pcPersistedSummary;
    stSr.pcMetaJsonOpt = "{}";
    stSr.i64NowMs = i64Now;
    iRc = bf_chat__session_soft_reset_db(pstDb, &stSr);
    if (DM_OK == iRc)
    {
      memset(&stSlot, 0, sizeof(stSlot));
      stSlot.i64ConvID = pstJ->i64ConvID;
      bf_chat__copy_str(stSlot.acSlotKey, sizeof(stSlot.acSlotKey), "checkpoint");
      stSlot.u8TrustRing = BF_STATE_RING_T;
      bf_chat__copy_str(stSlot.acContent, sizeof(stSlot.acContent),
                        (NULL != pstJ->pcPersistedSummary) ? pstJ->pcPersistedSummary : "");
      stSlot.i64UpdatedSeq = pstJ->i64ConvSeq;
      stSlot.i64UpdatedMs = i64Now;
      (void)bf_chat_state_slot_upsert_db(pstDb, &stSlot);
    }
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

static void bf_chat__handoff_done(dm_in int iRc, dm_io void *pvUser)
{
  handoff_job_st *pstJ = (handoff_job_st *)pvUser;
  if ((DM_OK == iRc) && (DM_FALSE == pstJ->bDedupHit))
  {
    char acPush[360];
    bf_chat__compact_store_preamble(pstJ->i64BotID, pstJ->i64ConvID, pstJ->pcPersistedSummary);
    (void)snprintf(acPush, sizeof(acPush),
                   "{\"kind\":\"compaction\",\"conv_id\":%lld,\"msg_id\":%lld,\"conv_seq\":%lld,"
                   "\"msg_uid\":\"%s\",\"state\":\"done\",\"mode\":\"watermark_handoff\","
                   "\"before_tokens\":%llu,\"after_tokens\":0}",
                   (long long)pstJ->i64ConvID, (long long)pstJ->i64MsgID,
                   (long long)pstJ->i64ConvSeq, pstJ->acMsgUID,
                   (unsigned long long)pstJ->u64UsedTokens);
    bf_chat__emit_push(BF_CHAT_TOPIC_TURN_STREAM, "watermark.handoff", acPush);
    bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "watermark.handoff", acPush);
    if ('\0' != pstJ->acMsgUID[0])
    {
      bf_chat__notify_sync_change("msg", pstJ->acMsgUID, NULL);
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->i64MsgID, pstJ->acMsgUID, pstJ->pvUser);
  }
  if (NULL != pstJ->pcExplicitSummary)
  {
    dm_free_tag(pstJ->pcExplicitSummary);
  }
  if (NULL != pstJ->pcPersistedSummary)
  {
    dm_free_tag(pstJ->pcPersistedSummary);
  }
  dm_free_tag(pstJ);
}

int bf_chat_handoff_persist_ex(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                               dm_in uint64 u64UsedTokens, dm_in uint64 u64ContextWindow,
                               dm_in const char *pcSummaryOpt, dm_in const char *pcActionIdOpt,
                               dm_in bf_chat_id_cb pfDone, dm_io void *pvUser)
{
  handoff_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64BotID <= 0) || (i64ConvID <= 0))
  {
    return DM_INVALID;
  }
  pstJ = (handoff_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64BotID = i64BotID;
  pstJ->i64ConvID = i64ConvID;
  pstJ->u64UsedTokens = u64UsedTokens;
  pstJ->u64ContextWindow = u64ContextWindow;
  bf_chat__copy_str(pstJ->acLocalDeviceID, sizeof(pstJ->acLocalDeviceID),
                    g_stBfChatMgr.acLocalDeviceID);
  if ((NULL != pcActionIdOpt) && ('\0' != pcActionIdOpt[0]))
  {
    bf_chat__copy_str(pstJ->acActionId, sizeof(pstJ->acActionId), pcActionIdOpt);
  }
  if ((NULL != pcSummaryOpt) && ('\0' != pcSummaryOpt[0]))
  {
    pstJ->pcExplicitSummary = bf_chat__strdup(pcSummaryOpt);
    if (NULL == pstJ->pcExplicitSummary)
    {
      dm_free_tag(pstJ);
      return DM_ALLOC;
    }
  }
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__handoff_db_job, bf_chat__handoff_done, pstJ);
  if (DM_OK != iRc)
  {
    if (NULL != pstJ->pcExplicitSummary)
    {
      dm_free_tag(pstJ->pcExplicitSummary);
    }
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat_handoff_persist(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in uint64 u64UsedTokens,
                            dm_in uint64 u64ContextWindow, dm_in const char *pcSummaryOpt,
                            dm_in bf_chat_id_cb pfDone, dm_io void *pvUser)
{
  return bf_chat_handoff_persist_ex(i64BotID, i64ConvID, u64UsedTokens, u64ContextWindow,
                                    pcSummaryOpt, NULL, pfDone, pvUser);
}

/* ========================================================================== */
/* 4. BF-533/BF-532: chat_session_ref 软重置 + 重启持久化前导查询与清零        */
/* ========================================================================== */

int bf_chat__session_soft_reset_db(dm_in dm_db_st *pstDb,
                                   dm_in const bf_chat_soft_reset_in_st *pstIn)
{
  dm_stmt_st *pstStmt = NULL;
  int iRows = 0;
  int iRc = DM_OK;
  const char *pcNewSess = NULL;
  const char *pcSum = NULL;
  const char *pcMeta = "{}";
  char *pcMergedMeta = NULL;

  if ((NULL == pstDb) || (NULL == pstIn) || (pstIn->i64BotID <= 0))
  {
    return DM_INVALID;
  }
  pcNewSess = (NULL != pstIn->pcNewSessOpt) ? pstIn->pcNewSessOpt : "";
  pcSum = (NULL != pstIn->pcSummaryOpt) ? pstIn->pcSummaryOpt : "";
  if (DM_TRUE == pstIn->bClearRedlines)
  {
    pcMeta = "{}";
    if (DM_FALSE == pstIn->bPendingInject)
    {
      pcSum = "";
    }
  }
  else
  {
    if ((NULL != pstIn->pcMetaJsonOpt) && ('\0' != pstIn->pcMetaJsonOpt[0]))
    {
      pcMeta = pstIn->pcMetaJsonOpt;
    }
    if ((DM_OK == bf_chat__redline_merge_meta_db(pstDb, pstIn->i64BotID, pstIn->i64ConvID, pcMeta,
                                                 &pcMergedMeta)) &&
        (NULL != pcMergedMeta))
    {
      pcMeta = pcMergedMeta;
    }
  }
  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT COUNT(*) FROM chat_session_ref WHERE bot_id=?1;", &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstIn->i64BotID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      iRows = dm_db_col_int(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (iRows > 0)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_session_ref SET native_sess_id=?1, compact_count=0, "
                     "watermark_zone='GREEN', last_handoff_ms=?2, "
                     "handoff_count=CASE WHEN ?3 > 0 THEN ?3 ELSE handoff_count + 1 END, "
                     "handoff_pending_inject=?4, handoff_summary_text=?5, handoff_meta_json=?6, "
                     "updated_ms=?2 WHERE bot_id=?7;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pcNewSess, -1);
      (void)dm_db_bind_int64(pstStmt, 2, pstIn->i64NowMs);
      (void)dm_db_bind_int(pstStmt, 3, (int)pstIn->u32HandoffSeqOpt);
      (void)dm_db_bind_int(pstStmt, 4, pstIn->bPendingInject ? 1 : 0);
      (void)dm_db_bind_text(pstStmt, 5, pcSum, -1);
      (void)dm_db_bind_text(pstStmt, 6, pcMeta, -1);
      (void)dm_db_bind_int64(pstStmt, 7, pstIn->i64BotID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
    if (NULL != pcMergedMeta)
    {
      dm_free_tag(pcMergedMeta);
    }
    return iRc;
  }
  {
    bf_chat_bot_st stBot;
    const char *pcDev = bf_chat__norm_sess_device_id(NULL);
    const char *pcVen = "agy";
    uint32 u32Seq = (pstIn->u32HandoffSeqOpt > 0u) ? pstIn->u32HandoffSeqOpt : 1u;
    memset(&stBot, 0, sizeof(stBot));
    if (DM_OK == bf_chat__db_load_bot(pstDb, pstIn->i64BotID, &stBot))
    {
      pcDev = bf_chat__norm_sess_device_id(stBot.acExecDeviceID);
      if ('\0' != stBot.acVendor[0])
      {
        pcVen = stBot.acVendor;
      }
    }
    iRc = dm_db_prep(
        pstDb,
        "INSERT INTO chat_session_ref "
        "(bot_id, device_id, vendor, native_sess_id, cwd_norm, skip_perms, "
        " created_ms, updated_ms, compact_count, watermark_zone, last_handoff_ms, "
        " last_compact_ms, handoff_count, handoff_pending_inject, handoff_summary_text, "
        " handoff_meta_json) "
        "VALUES (?1, ?2, ?3, ?4, '', ?5, ?6, ?6, 0, 'GREEN', ?6, 0, ?7, ?8, ?9, ?10) "
        "ON CONFLICT(bot_id, device_id, vendor) DO UPDATE SET "
        " native_sess_id=excluded.native_sess_id, compact_count=0, watermark_zone='GREEN', "
        " last_handoff_ms=excluded.last_handoff_ms, handoff_count=excluded.handoff_count, "
        " handoff_pending_inject=excluded.handoff_pending_inject, "
        " handoff_summary_text=excluded.handoff_summary_text, "
        " handoff_meta_json=excluded.handoff_meta_json, updated_ms=excluded.updated_ms;",
        &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstIn->i64BotID);
      (void)dm_db_bind_text(pstStmt, 2, pcDev, -1);
      (void)dm_db_bind_text(pstStmt, 3, pcVen, -1);
      (void)dm_db_bind_text(pstStmt, 4, pcNewSess, -1);
      (void)dm_db_bind_int(pstStmt, 5, stBot.bSkipPerms ? 1 : 0);
      (void)dm_db_bind_int64(pstStmt, 6, pstIn->i64NowMs);
      (void)dm_db_bind_int(pstStmt, 7, (int)u32Seq);
      (void)dm_db_bind_int(pstStmt, 8, pstIn->bPendingInject ? 1 : 0);
      (void)dm_db_bind_text(pstStmt, 9, pcSum, -1);
      (void)dm_db_bind_text(pstStmt, 10, pcMeta, -1);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  if (NULL != pcMergedMeta)
  {
    dm_free_tag(pcMergedMeta);
  }
  return iRc;
}

typedef struct handoff_peek_job
{
  int64 i64BotID;
  int64 i64ConvID;
  char acFallbackStateFile[BF_CHAT_PATH_CAP];
  bool_t bPending;
  char *pcPreamble;
  size_t uLen;
  bf_chat_handoff_peek_cb pfDone;
  void *pvUser;
} handoff_peek_job_st;

static int bf_handoff__peek_persisted_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  handoff_peek_job_st *pstJ = (handoff_peek_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(pstDb,
                       "SELECT handoff_summary_text, handoff_meta_json FROM chat_session_ref "
                       "WHERE bot_id=?1 AND handoff_pending_inject=1 "
                       "ORDER BY updated_ms DESC LIMIT 1;",
                       &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    const char *pcSum = dm_db_col_text(pstStmt, 0);
    const char *pcMeta = dm_db_col_text(pstStmt, 1);
    pstJ->pcPreamble =
        (char *)dm_malloc_tag(BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL != pstJ->pcPreamble)
    {
      pstJ->uLen = bf_chat__compact_format_handoff_capsule(pcSum, pcMeta, pstJ->acFallbackStateFile,
                                                           pstJ->pcPreamble,
                                                           BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u);
      pstJ->bPending = (pstJ->uLen > 0u) ? DM_TRUE : DM_FALSE;
    }
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static void bf_handoff__peek_persisted_done(dm_in int iRc, dm_io void *pvUser)
{
  handoff_peek_job_st *pstJ = (handoff_peek_job_st *)pvUser;
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->bPending, (NULL != pstJ->pcPreamble) ? pstJ->pcPreamble : "",
                 pstJ->uLen, pstJ->pvUser);
  }
  if (NULL != pstJ->pcPreamble)
  {
    dm_free_tag(pstJ->pcPreamble);
  }
  dm_free_tag(pstJ);
}

int bf_chat_handoff_peek_persisted(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                   dm_in bf_chat_handoff_peek_cb pfDone, dm_io void *pvUser)
{
  handoff_peek_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64BotID <= 0)
  {
    return DM_INVALID;
  }
  pstJ = (handoff_peek_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64BotID = i64BotID;
  pstJ->i64ConvID = i64ConvID;
  bf_chat__copy_str(pstJ->acFallbackStateFile, sizeof(pstJ->acFallbackStateFile),
                    g_stBfChatMgr.stCompactCfg.acStateFile);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_handoff__peek_persisted_db_job, bf_handoff__peek_persisted_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct handoff_mark_job
{
  int64 i64BotID;
  int64 i64ConvID;
  int64 i64NowMs;
  bf_chat_rc_cb pfDone;
  void *pvUser;
} handoff_mark_job_st;

static int bf_handoff__mark_injected_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  handoff_mark_job_st *pstJ = (handoff_mark_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(pstDb,
                       "UPDATE chat_session_ref SET handoff_pending_inject=0, updated_ms=?1 "
                       "WHERE bot_id=?2 AND handoff_pending_inject=1;",
                       &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64NowMs);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64BotID);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  return iRc;
}

static void bf_handoff__mark_injected_done(dm_in int iRc, dm_io void *pvUser)
{
  handoff_mark_job_st *pstJ = (handoff_mark_job_st *)pvUser;
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_handoff_mark_injected(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                  dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser)
{
  handoff_mark_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64BotID <= 0)
  {
    return DM_INVALID;
  }
  pstJ = (handoff_mark_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64BotID = i64BotID;
  pstJ->i64ConvID = i64ConvID;
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_handoff__mark_injected_db_job, bf_handoff__mark_injected_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat__db_slash_reset_session(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                    dm_in int64 i64ConvID, dm_in bool_t bBuildSummary,
                                    dm_in const char *pcHdr, dm_in const char *pcFallback,
                                    dm_in int64 i64NowMs, dm_out char **ppcSummaryOut)
{
  bf_chat_soft_reset_in_st stSr;
  char *pcSum = NULL;
  size_t uSumLen = 0u;

  if (NULL != ppcSummaryOut)
  {
    *ppcSummaryOut = NULL;
  }
  if (DM_TRUE == bBuildSummary)
  {
    (void)bf_chat__db_build_history_summary(pstDb, i64ConvID, 8u, 1536u, pcHdr, &pcSum, &uSumLen);
    if ((NULL == pcSum) || (0u == uSumLen))
    {
      if (NULL != pcSum)
      {
        dm_free_tag(pcSum);
      }
      pcSum = bf_chat__strdup(pcFallback);
    }
  }
  memset(&stSr, 0, sizeof(stSr));
  stSr.i64BotID = i64BotID;
  stSr.i64ConvID = i64ConvID;
  stSr.bPendingInject = bBuildSummary;
  stSr.bClearRedlines = (DM_FALSE == bBuildSummary) ? DM_TRUE : DM_FALSE;
  stSr.pcSummaryOpt = pcSum;
  stSr.pcMetaJsonOpt = "{}";
  stSr.i64NowMs = i64NowMs;
  if (NULL != ppcSummaryOut)
  {
    *ppcSummaryOut = pcSum;
  }
  else if (NULL != pcSum)
  {
    int iRc = bf_chat__session_soft_reset_db(pstDb, &stSr);
    dm_free_tag(pcSum);
    return iRc;
  }
  return bf_chat__session_soft_reset_db(pstDb, &stSr);
}

/* ========================================================================== */
/* Migration #9 (BF-622 F-1a): chat_session_ref 原地无损重建（55 表白名单合规） */
/* ========================================================================== */

typedef struct bf_chat_v9_sess_row
{
  int64 i64BotID;
  char acDeviceID[BF_CHAT_DEV_CAP];
  char acVendor[BF_CHAT_SHORT_CAP];
  char acNativeSessID[BF_CHAT_UID_CAP];
  char acCwdNorm[512];
  int iSkipPerms;
  int64 i64CreatedMs;
  int64 i64UpdatedMs;
  int iCompactCount;
  char acZone[16];
  int64 i64LastHandoffMs;
  int64 i64LastCompactMs;
  int iHandoffCount;
  int iPendingInject;
  char *pcSummary;
  char *pcMeta;
} bf_chat_v9_sess_row_st;

static void bf_chat__v9_free_rows(dm_io bf_chat_v9_sess_row_st *pastRows, dm_in uint32 u32Cnt)
{
  uint32 u32I = 0u;

  if (NULL == pastRows)
  {
    return;
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (NULL != pastRows[u32I].pcSummary)
    {
      dm_free_tag(pastRows[u32I].pcSummary);
    }
    if (NULL != pastRows[u32I].pcMeta)
    {
      dm_free_tag(pastRows[u32I].pcMeta);
    }
  }
  dm_free_tag(pastRows);
}

static bool_t bf_chat__v9_col_is_legacy(dm_in const char *pcName)
{
  return ((NULL != pcName) && (0 == strcmp(pcName, "conv_id"))) ? DM_TRUE : DM_FALSE;
}

static int bf_chat__v9_load_merged_rows_init(dm_in dm_db_st *pstDb,
                                             dm_out bf_chat_v9_sess_row_st **ppastOut,
                                             dm_out uint32 *pu32CntOut)
{
  dm_stmt_st *pstS = NULL;
  bf_chat_v9_sess_row_st *pastRows = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32Cap = 0u;
  int iRc = DM_OK;
  static const char s_acSql[] =
      "SELECT g.bot_id, g.device_id, g.vendor,"
      " COALESCE((SELECT r.native_sess_id FROM chat_session_ref r"
      "  WHERE r.bot_id=g.bot_id AND r.device_id=g.device_id AND r.vendor=g.vendor"
      "  ORDER BY (r.native_sess_id!='') DESC, r.updated_ms DESC, r.id DESC LIMIT 1),''),"
      " COALESCE((SELECT r.cwd_norm FROM chat_session_ref r"
      "  WHERE r.bot_id=g.bot_id AND r.device_id=g.device_id AND r.vendor=g.vendor"
      "  ORDER BY (r.native_sess_id!='') DESC, (r.cwd_norm!='') DESC, r.updated_ms DESC,"
      "           r.id DESC LIMIT 1),''),"
      " COALESCE((SELECT r.skip_perms FROM chat_session_ref r"
      "  WHERE r.bot_id=g.bot_id AND r.device_id=g.device_id AND r.vendor=g.vendor"
      "  ORDER BY (r.native_sess_id!='') DESC, r.updated_ms DESC, r.id DESC LIMIT 1),0),"
      " g.min_created_ms, g.max_updated_ms, g.max_compact_count,"
      " CASE WHEN g.max_compact_count>=5 THEN 'RED'"
      "      WHEN g.max_compact_count>=3 THEN 'YELLOW' ELSE 'GREEN' END,"
      " g.max_last_handoff_ms, g.max_last_compact_ms, g.max_handoff_count,"
      " g.max_pending_inject,"
      " COALESCE((SELECT r.handoff_summary_text FROM chat_session_ref r"
      "  WHERE r.bot_id=g.bot_id AND r.device_id=g.device_id AND r.vendor=g.vendor"
      "    AND r.handoff_summary_text!=''"
      "  ORDER BY r.handoff_pending_inject DESC, r.updated_ms DESC, r.id DESC LIMIT 1),''),"
      " COALESCE((SELECT r.handoff_meta_json FROM chat_session_ref r"
      "  WHERE r.bot_id=g.bot_id AND r.handoff_meta_json!='' AND r.handoff_meta_json!='{}'"
      "  ORDER BY CASE WHEN instr(r.handoff_meta_json,'\"redline_rev\":')>0"
      "                THEN CAST(ltrim(substr(r.handoff_meta_json,"
      "                     instr(r.handoff_meta_json,'\"redline_rev\":')+14)) AS INTEGER)"
      "                ELSE 0 END DESC, r.updated_ms DESC, r.id DESC LIMIT 1),'{}')"
      " FROM (SELECT bot_id, device_id, vendor, MIN(created_ms) AS min_created_ms,"
      "  MAX(updated_ms) AS max_updated_ms, MAX(compact_count) AS max_compact_count,"
      "  MAX(last_handoff_ms) AS max_last_handoff_ms,"
      "  MAX(last_compact_ms) AS max_last_compact_ms,"
      "  MAX(handoff_count) AS max_handoff_count,"
      "  MAX(handoff_pending_inject) AS max_pending_inject"
      " FROM chat_session_ref GROUP BY bot_id, device_id, vendor) g;";

  *ppastOut = NULL;
  *pu32CntOut = 0u;
  iRc = dm_db_prep(pstDb, s_acSql, &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    bf_chat_v9_sess_row_st *pstR = NULL;
    if (u32Cnt >= u32Cap)
    {
      uint32 u32NewCap = (0u == u32Cap) ? 16u : (u32Cap * 2u);
      bf_chat_v9_sess_row_st *pstNew =
          (bf_chat_v9_sess_row_st *)dm_realloc_tag(pastRows, (size_t)u32NewCap * sizeof(*pastRows));
      if (NULL == pstNew)
      {
        dm_db_finalize(pstS);
        bf_chat__v9_free_rows(pastRows, u32Cnt);
        return DM_ALLOC;
      }
      pastRows = pstNew;
      u32Cap = u32NewCap;
    }
    pstR = &pastRows[u32Cnt];
    memset(pstR, 0, sizeof(*pstR));
    pstR->i64BotID = dm_db_col_int64(pstS, 0);
    bf_chat__copy_str(pstR->acDeviceID, sizeof(pstR->acDeviceID), dm_db_col_text(pstS, 1));
    bf_chat__copy_str(pstR->acVendor, sizeof(pstR->acVendor), dm_db_col_text(pstS, 2));
    bf_chat__copy_str(pstR->acNativeSessID, sizeof(pstR->acNativeSessID), dm_db_col_text(pstS, 3));
    bf_chat__copy_str(pstR->acCwdNorm, sizeof(pstR->acCwdNorm), dm_db_col_text(pstS, 4));
    pstR->iSkipPerms = dm_db_col_int(pstS, 5);
    pstR->i64CreatedMs = dm_db_col_int64(pstS, 6);
    pstR->i64UpdatedMs = dm_db_col_int64(pstS, 7);
    pstR->iCompactCount = dm_db_col_int(pstS, 8);
    bf_chat__copy_str(pstR->acZone, sizeof(pstR->acZone), dm_db_col_text(pstS, 9));
    pstR->i64LastHandoffMs = dm_db_col_int64(pstS, 10);
    pstR->i64LastCompactMs = dm_db_col_int64(pstS, 11);
    pstR->iHandoffCount = dm_db_col_int(pstS, 12);
    pstR->iPendingInject = dm_db_col_int(pstS, 13);
    pstR->pcSummary = bf_chat__strdup(dm_db_col_text(pstS, 14));
    pstR->pcMeta = bf_chat__strdup(dm_db_col_text(pstS, 15));
    u32Cnt++;
  }
  dm_db_finalize(pstS);
  if (DM_OK != iRc)
  {
    bf_chat__v9_free_rows(pastRows, u32Cnt);
    return iRc;
  }
  *ppastOut = pastRows;
  *pu32CntOut = u32Cnt;
  return DM_OK;
}

int bf_chat__migrate_session_ref_v9_init(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstS = NULL;
  bool_t bTableExists = DM_FALSE;
  bool_t bHasLegacyCol = DM_FALSE;
  bf_chat_v9_sess_row_st *pastRows = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if (DM_OK != dm_db_prep(pstDb, "PRAGMA table_info(chat_session_ref);", &pstS))
  {
    return DM_OK;
  }
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    bTableExists = DM_TRUE;
    if (DM_TRUE == bf_chat__v9_col_is_legacy(dm_db_col_text(pstS, 1)))
    {
      bHasLegacyCol = DM_TRUE;
    }
  }
  dm_db_finalize(pstS);
  pstS = NULL;
  if (DM_FALSE == bTableExists)
  {
    return bf_chat_state_slot_migrate_v14_init(pstDb);
  }
  if (DM_FALSE == bHasLegacyCol)
  {
    (void)dm_db_exec(pstDb,
                     "CREATE INDEX IF NOT EXISTS idx_chat_session_ref_bot ON chat_session_ref "
                     "(bot_id, updated_ms DESC);");
    iRc = bf_chat__session_ref_dedup_aliases_db(pstDb);
    return (DM_OK == iRc) ? bf_chat_state_slot_migrate_v14_init(pstDb) : iRc;
  }

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = bf_chat__v9_load_merged_rows_init(pstDb, &pastRows, &u32Cnt);
  if (DM_OK == iRc)
  {
    iRc =
        dm_db_exec(pstDb, "DROP TABLE chat_session_ref;"
                          "CREATE TABLE chat_session_ref ("
                          "  id                     INTEGER PRIMARY KEY AUTOINCREMENT,"
                          "  bot_id                 INTEGER NOT NULL,"
                          "  device_id              TEXT    NOT NULL,"
                          "  vendor                 TEXT    NOT NULL,"
                          "  native_sess_id         TEXT    NOT NULL DEFAULT '',"
                          "  cwd_norm               TEXT    NOT NULL DEFAULT '',"
                          "  skip_perms             INTEGER NOT NULL DEFAULT 0,"
                          "  created_ms             INTEGER NOT NULL,"
                          "  updated_ms             INTEGER NOT NULL,"
                          "  compact_count          INTEGER NOT NULL DEFAULT 0,"
                          "  watermark_zone         TEXT    NOT NULL DEFAULT 'GREEN',"
                          "  last_handoff_ms        INTEGER NOT NULL DEFAULT 0,"
                          "  last_compact_ms        INTEGER NOT NULL DEFAULT 0,"
                          "  handoff_count          INTEGER NOT NULL DEFAULT 0,"
                          "  handoff_pending_inject INTEGER NOT NULL DEFAULT 0,"
                          "  handoff_summary_text   TEXT    NOT NULL DEFAULT '',"
                          "  handoff_meta_json      TEXT    NOT NULL DEFAULT '{}',"
                          "  UNIQUE (bot_id, device_id, vendor));"
                          "CREATE INDEX IF NOT EXISTS idx_chat_session_ref_bot ON chat_session_ref "
                          "(bot_id, updated_ms DESC);");
  }
  if ((DM_OK == iRc) && (u32Cnt > 0u))
  {
    iRc = dm_db_prep(
        pstDb,
        "INSERT INTO chat_session_ref "
        "(bot_id, device_id, vendor, native_sess_id, cwd_norm, skip_perms, created_ms, "
        " updated_ms, compact_count, watermark_zone, last_handoff_ms, last_compact_ms, "
        " handoff_count, handoff_pending_inject, handoff_summary_text, handoff_meta_json) "
        "VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16);",
        &pstS);
    for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Cnt); u32I++)
    {
      const bf_chat_v9_sess_row_st *pstR = &pastRows[u32I];
      dm_db_reset(pstS);
      (void)dm_db_bind_int64(pstS, 1, pstR->i64BotID);
      (void)dm_db_bind_text(pstS, 2, pstR->acDeviceID, -1);
      (void)dm_db_bind_text(pstS, 3, pstR->acVendor, -1);
      (void)dm_db_bind_text(pstS, 4, pstR->acNativeSessID, -1);
      (void)dm_db_bind_text(pstS, 5, pstR->acCwdNorm, -1);
      (void)dm_db_bind_int(pstS, 6, pstR->iSkipPerms);
      (void)dm_db_bind_int64(pstS, 7, pstR->i64CreatedMs);
      (void)dm_db_bind_int64(pstS, 8, pstR->i64UpdatedMs);
      (void)dm_db_bind_int(pstS, 9, pstR->iCompactCount);
      (void)dm_db_bind_text(pstS, 10, pstR->acZone, -1);
      (void)dm_db_bind_int64(pstS, 11, pstR->i64LastHandoffMs);
      (void)dm_db_bind_int64(pstS, 12, pstR->i64LastCompactMs);
      (void)dm_db_bind_int(pstS, 13, pstR->iHandoffCount);
      (void)dm_db_bind_int(pstS, 14, pstR->iPendingInject);
      (void)dm_db_bind_text(pstS, 15, (NULL != pstR->pcSummary) ? pstR->pcSummary : "", -1);
      (void)dm_db_bind_text(pstS, 16, (NULL != pstR->pcMeta) ? pstR->pcMeta : "{}", -1);
      iRc = dm_db_step(pstS);
    }
    if (NULL != pstS)
    {
      dm_db_finalize(pstS);
    }
  }
  bf_chat__v9_free_rows(pastRows, u32Cnt);
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
    if (DM_OK == iRc)
    {
      iRc = bf_chat__session_ref_dedup_aliases_db(pstDb);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_chat_state_slot_migrate_v14_init(pstDb);
    }
    return iRc;
  }
  dm_db_rollback(pstDb);
  return iRc;
}

typedef struct sess_alias_pair
{
  int64 i64BotID;
  char acVendor[32];
} sess_alias_pair_st;

static int bf_chat__sess_dedup_one_pair_db(dm_in dm_db_st *pstDb, dm_in const char *pcLocal,
                                           dm_in int64 i64BotID, dm_in const char *pcVendor,
                                           dm_io uint32 *pu32Deduped)
{
  dm_stmt_st *pstS = NULL;
  int64 i64CanonID = 0, i64BestAliasID = 0, i64MaxLh = 0, i64TargetID = 0;
  int iMaxHc = 0, iMaxPi = 0, iRc = DM_OK;
  char acBestSess[128] = "";
  char *pcBestSum = NULL, *pcBestMeta = NULL;
  uint32 u32AliasCnt = 0u;

  iRc = dm_db_prep(pstDb,
                   "SELECT id FROM chat_session_ref "
                   "WHERE bot_id=?1 AND device_id=?2 AND vendor=?3 LIMIT 1;",
                   &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, i64BotID);
  (void)dm_db_bind_text(pstS, 2, pcLocal, -1);
  (void)dm_db_bind_text(pstS, 3, pcVendor, -1);
  if (DM_DB_ROW == dm_db_step(pstS))
    i64CanonID = dm_db_col_int64(pstS, 0);
  dm_db_finalize(pstS);
  pstS = NULL;

  iRc = dm_db_prep(pstDb,
                   "SELECT id, native_sess_id, last_handoff_ms, handoff_count, "
                   "       handoff_pending_inject, handoff_summary_text, handoff_meta_json "
                   "FROM chat_session_ref "
                   "WHERE bot_id=?1 AND vendor=?2 AND device_id IN ('','local','dev_local') "
                   "  AND device_id != ?3 ORDER BY updated_ms DESC, id DESC;",
                   &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, i64BotID);
  (void)dm_db_bind_text(pstS, 2, pcVendor, -1);
  (void)dm_db_bind_text(pstS, 3, pcLocal, -1);
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    int64 i64Id = dm_db_col_int64(pstS, 0), i64Lh = dm_db_col_int64(pstS, 2);
    int iHc = dm_db_col_int(pstS, 3), iPi = dm_db_col_int(pstS, 4);
    const char *pcSess = dm_db_col_text(pstS, 1), *pcSum = dm_db_col_text(pstS, 5),
               *pcMeta = dm_db_col_text(pstS, 6);
    if (0 == i64BestAliasID)
      i64BestAliasID = i64Id;
    if (iHc > iMaxHc)
      iMaxHc = iHc;
    if (iPi > iMaxPi)
      iMaxPi = iPi;
    if (i64Lh > i64MaxLh)
      i64MaxLh = i64Lh;
    if (('\0' == acBestSess[0]) && (NULL != pcSess) && ('\0' != pcSess[0]))
      bf_chat__copy_str(acBestSess, sizeof(acBestSess), pcSess);
    if ((NULL == pcBestSum) && (NULL != pcSum) && ('\0' != pcSum[0]))
      pcBestSum = bf_chat__strdup(pcSum);
    if ((NULL == pcBestMeta) && (NULL != pcMeta) && ('\0' != pcMeta[0]) &&
        (0 != strcmp(pcMeta, "{}")))
      pcBestMeta = bf_chat__strdup(pcMeta);
    u32AliasCnt++;
  }
  dm_db_finalize(pstS);
  pstS = NULL;
  if (0u == u32AliasCnt)
    goto done;
  i64TargetID = (i64CanonID > 0) ? i64CanonID : i64BestAliasID;
  iRc = dm_db_prep(pstDb,
                   "DELETE FROM chat_session_ref "
                   "WHERE bot_id=?1 AND vendor=?2 AND device_id IN ('','local','dev_local') "
                   "  AND device_id != ?3 AND id != ?4;",
                   &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstS, 1, i64BotID);
    (void)dm_db_bind_text(pstS, 2, pcVendor, -1);
    (void)dm_db_bind_text(pstS, 3, pcLocal, -1);
    (void)dm_db_bind_int64(pstS, 4, i64TargetID);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(
        pstDb,
        "UPDATE chat_session_ref SET device_id=?1, handoff_count=MAX(handoff_count,?2), "
        "  handoff_pending_inject=MAX(handoff_pending_inject,?3), "
        "  last_handoff_ms=MAX(last_handoff_ms,?4), "
        "  native_sess_id=CASE WHEN native_sess_id='' AND ?5!='' THEN ?5 "
        "                      ELSE native_sess_id END, "
        "  handoff_summary_text=CASE WHEN handoff_summary_text='' AND ?6!='' THEN ?6 "
        "                             ELSE handoff_summary_text END, "
        "  handoff_meta_json=CASE WHEN handoff_meta_json IN ('','{}') AND ?7 NOT IN ('','{}') "
        "                          THEN ?7 ELSE handoff_meta_json END "
        "WHERE id=?8;",
        &pstS);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstS, 1, pcLocal, -1);
      (void)dm_db_bind_int(pstS, 2, iMaxHc);
      (void)dm_db_bind_int(pstS, 3, iMaxPi);
      (void)dm_db_bind_int64(pstS, 4, i64MaxLh);
      (void)dm_db_bind_text(pstS, 5, acBestSess, -1);
      (void)dm_db_bind_text(pstS, 6, (NULL != pcBestSum) ? pcBestSum : "", -1);
      (void)dm_db_bind_text(pstS, 7, (NULL != pcBestMeta) ? pcBestMeta : "{}", -1);
      (void)dm_db_bind_int64(pstS, 8, i64TargetID);
      iRc = dm_db_step(pstS);
      dm_db_finalize(pstS);
    }
  }
  if (DM_OK == iRc)
    *pu32Deduped += u32AliasCnt;
done:
  if (NULL != pcBestSum)
    dm_free_tag(pcBestSum);
  if (NULL != pcBestMeta)
    dm_free_tag(pcBestMeta);
  return iRc;
}

int bf_chat__session_ref_dedup_aliases_db(dm_in dm_db_st *pstDb)
{
  const char *pcLocal = g_stBfChatMgr.acLocalDeviceID;
  dm_stmt_st *pstS = NULL;
  sess_alias_pair_st *pastPairs = NULL;
  uint32 u32Cnt = 0u, u32Cap = 0u, u32Deduped = 0u, u32I = 0u;
  int iRc = DM_OK;

  if ((NULL == pstDb) || ('\0' == pcLocal[0]) || (0 == strcmp(pcLocal, "local")) ||
      (0 == strcmp(pcLocal, "dev_local")))
    return DM_OK;
  iRc = dm_db_prep(pstDb,
                   "SELECT DISTINCT bot_id, vendor FROM chat_session_ref "
                   "WHERE device_id IN ('','local','dev_local') AND device_id != ?1;",
                   &pstS);
  if (DM_OK != iRc)
    return DM_OK;
  (void)dm_db_bind_text(pstS, 1, pcLocal, -1);
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    if (u32Cnt >= u32Cap)
    {
      uint32 u32NewCap = (0u == u32Cap) ? 16u : (u32Cap * 2u);
      sess_alias_pair_st *pastNew =
          (sess_alias_pair_st *)dm_calloc_tag(u32NewCap, sizeof(*pastNew), DM_MEM_TAG_SCENARIO);
      if (NULL == pastNew)
      {
        iRc = DM_ALLOC;
        break;
      }
      if (NULL != pastPairs)
      {
        memcpy(pastNew, pastPairs, sizeof(*pastNew) * u32Cnt);
        dm_free_tag(pastPairs);
      }
      pastPairs = pastNew;
      u32Cap = u32NewCap;
    }
    pastPairs[u32Cnt].i64BotID = dm_db_col_int64(pstS, 0);
    bf_chat__copy_str(pastPairs[u32Cnt].acVendor, sizeof(pastPairs[u32Cnt].acVendor),
                      dm_db_col_text(pstS, 1));
    u32Cnt++;
  }
  dm_db_finalize(pstS);
  if ((DM_OK != iRc) || (0u == u32Cnt))
  {
    if (NULL != pastPairs)
      dm_free_tag(pastPairs);
    return iRc;
  }
  iRc = dm_db_begin(pstDb);
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Cnt); u32I++)
    iRc = bf_chat__sess_dedup_one_pair_db(pstDb, pcLocal, pastPairs[u32I].i64BotID,
                                          pastPairs[u32I].acVendor, &u32Deduped);
  dm_free_tag(pastPairs);
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
    if ((DM_OK == iRc) && (u32Deduped > 0u))
      BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "SESSION_REF_DEDUP"}), "rows=%u", (unsigned)u32Deduped);
    return iRc;
  }
  dm_db_rollback(pstDb);
  return iRc;
}
