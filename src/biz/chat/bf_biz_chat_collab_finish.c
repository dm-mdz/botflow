/**
 ******************************************************************************
 * @file    bf_biz_chat_collab_finish.c
 * @brief   B2 turn_finish 事务内自动唤醒、未读拾取与认领子引擎（BF-269）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.collab"

#include "bf_biz_chat_priv.h"
#include "common/bf_dfx_log.h"

#include <dm.h>
#include <dm/log.h>

#include <stdio.h>
#include <string.h>

#define BF_CHAT_CLAIM_REMOTE_QUEUED_MAX_AGE_MS 300000LL

static bf_dfx_rl_bucket_st g_stClaimStaleRlBkt;

/* ======================== BF-269: turn_finish 事务内自动唤醒与防乒乓 ======================== */

static bool_t bf_chat__db_turn_task_dispatch_id(dm_in dm_db_st *pstDb, dm_in int64 i64TurnID,
                                                dm_out int64 *pi64TaskIDOut)
{
  dm_stmt_st *pstStmt = NULL;
  bool_t bYes = DM_FALSE;

  if (NULL != pi64TaskIDOut)
  {
    *pi64TaskIDOut = 0;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT body_text FROM chat_msg WHERE fed_turn_id=?1 "
                          "AND sender_type='system' "
                          "AND (body_text LIKE '[任务派发 #%' OR body_text LIKE '[任务驳回 #%') "
                          "LIMIT 1;",
                          &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64TurnID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      const char *pcBody = dm_db_col_text(pstStmt, 0);
      const char *pcHash = (NULL != pcBody) ? strchr(pcBody, '#') : NULL;
      bYes = DM_TRUE;
      if ((NULL != pcHash) && (NULL != pi64TaskIDOut))
      {
        int64 i64Parsed = 0;
        const char *pcP = pcHash + 1;
        while ((*pcP >= '0') && (*pcP <= '9'))
        {
          i64Parsed = (i64Parsed * 10) + (int64)(*pcP - '0');
          pcP++;
        }
        *pi64TaskIDOut = i64Parsed;
      }
    }
    dm_db_finalize(pstStmt);
  }
  return bYes;
}

static int64 bf_chat__db_find_proj_mgr_bot(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64MgrID = 0;

  if (i64ProjID <= 0)
  {
    return 0;
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT manager_bot_id FROM chat_proj WHERE id=?1;", &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      i64MgrID = dm_db_col_int64(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
  }
  return i64MgrID;
}

static int64 bf_chat__db_resolve_task_relay_target(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                                   dm_in int64 i64TaskID)
{
  int64 i64MgrBot = bf_chat__db_find_proj_mgr_bot(pstDb, i64ProjID);
  dm_stmt_st *pstStmt = NULL;

  if (i64TaskID <= 0)
  {
    return i64MgrBot;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT t.creator_bot_id, COALESCE(b.org_role, ''), "
                          "COALESCE(b.ephemeral, 0), COALESCE(b.retired_ms, 0) "
                          "FROM task_item t "
                          "LEFT JOIN chat_bot b ON b.id = t.creator_bot_id AND b.proj_id = ?1 "
                          "WHERE t.id = ?2 AND t.proj_id = ?1 LIMIT 1;",
                          &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
    (void)dm_db_bind_int64(pstStmt, 2, i64TaskID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      int64 i64Creator = dm_db_col_int64(pstStmt, 0);
      const char *pcRole = dm_db_col_text(pstStmt, 1);
      int iEph = dm_db_col_int(pstStmt, 2);
      int64 i64Ret = dm_db_col_int64(pstStmt, 3);
      dm_db_finalize(pstStmt);
      if (i64Creator > 0)
      {
        if ((i64Creator == i64MgrBot) ||
            ((NULL != pcRole) && (0 == strcmp(pcRole, BF_CHAT_ORG_ROLE_FOREMAN)) && (0 == iEph) &&
             (0 == i64Ret)))
        {
          return i64Creator;
        }
      }
      return i64MgrBot;
    }
    dm_db_finalize(pstStmt);
  }
  return i64MgrBot;
}

static int64 bf_chat__db_find_bot_dm_conv(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                          dm_in int64 i64BotID)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64ConvID = 0;

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT c.id FROM chat_conv c "
                          "JOIN chat_conv_member m ON m.conv_id = c.id "
                          "WHERE c.proj_id=?1 AND c.kind='dm_human' AND c.dissolved=0 "
                          "AND m.bot_id=?2 ORDER BY c.id ASC LIMIT 1;",
                          &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
    (void)dm_db_bind_int64(pstStmt, 2, i64BotID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      i64ConvID = dm_db_col_int64(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
  }
  return i64ConvID;
}

static int bf_chat__build_subbot_reply_card(dm_in const char *pcSubbotName,
                                            dm_in int64 i64SenderBotID, dm_in int64 i64TurnID,
                                            dm_out bf_chat_strbuf_st *pstSbOut)
{
  char acTail[128];
  int iRc = DM_OK;

  bf_chat__sb_init(pstSbOut);
  iRc = bf_chat__sb_append_cstr(pstSbOut, "{\"kind\":\"subbot_reply\",\"subbot_name\":\"");
  if (DM_OK == iRc)
  {
    iRc = bf_chat__sb_append_json_escaped(
        pstSbOut, ((NULL != pcSubbotName) && ('\0' != pcSubbotName[0])) ? pcSubbotName : "SubBot");
  }
  if (DM_OK == iRc)
  {
    (void)snprintf(acTail, sizeof(acTail), "\",\"source_bot_id\":%lld,\"source_turn_id\":%lld}",
                   (long long)i64SenderBotID, (long long)i64TurnID);
    iRc = bf_chat__sb_append_cstr(pstSbOut, acTail);
  }
  if (DM_OK != iRc)
  {
    bf_chat__sb_free(pstSbOut);
  }
  return iRc;
}

static int bf_chat__db_insert_mgr_relay_msg(dm_in dm_db_st *pstDb, dm_in int64 i64MgrConvID,
                                            dm_in int64 i64SenderBotID, dm_in int64 i64TurnID,
                                            dm_in const char *pcReply,
                                            dm_in const char *pcLocalDevID, dm_in int64 i64Now,
                                            dm_out int64 *pi64MsgIDOut, dm_out int64 *pi64SeqOut)
{
  dm_stmt_st *pstStmt = NULL;
  char acName[BF_CHAT_NAME_CAP] = "SubBot";
  char acUid[BF_CHAT_UID_CAP];
  char acClientID[96];
  char acBody[801];
  bf_chat_strbuf_st stCardSb;
  int64 i64Seq = 0;
  int iRc = DM_OK;

  acClientID[0] = '\0';
  if (i64TurnID > 0)
  {
    (void)snprintf(acClientID, sizeof(acClientID), "collab_fin:%lld:%lld", (long long)i64MgrConvID,
                   (long long)i64TurnID);
    iRc = dm_db_prep(pstDb,
                     "SELECT id, conv_seq FROM chat_msg "
                     "WHERE conv_id=?1 AND client_msg_id=?2 LIMIT 1;",
                     &pstStmt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_int64(pstStmt, 1, i64MgrConvID);
    (void)dm_db_bind_text(pstStmt, 2, acClientID, -1);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      *pi64MsgIDOut = dm_db_col_int64(pstStmt, 0);
      *pi64SeqOut = dm_db_col_int64(pstStmt, 1);
      dm_db_finalize(pstStmt);
      return DM_OK;
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  if (DM_OK == dm_db_prep(pstDb, "SELECT name FROM chat_bot WHERE id=?1;", &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64SenderBotID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      const char *pcBotName = dm_db_col_text(pstStmt, 0);
      if ((NULL != pcBotName) && ('\0' != pcBotName[0]))
      {
        bf_chat__copy_str(acName, sizeof(acName), pcBotName);
      }
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  iRc = bf_chat__build_subbot_reply_card(acName, i64SenderBotID, i64TurnID, &stCardSb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = bf_chat__db_alloc_conv_seq(pstDb, i64MgrConvID, &i64Seq);
  if (DM_OK != iRc)
  {
    bf_chat__sb_free(&stCardSb);
    return iRc;
  }
  bf_chat__gen_uuid(acUid, sizeof(acUid));
  bf_chat__utf8_prefix((NULL != pcReply) ? pcReply : "", 800u, acBody, sizeof(acBody));
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO chat_msg "
                   "(msg_uid, conv_id, conv_seq, client_msg_id, sender_type, sender_bot_id, "
                   " msg_kind, body_text, card_json, attachments_json, queue_state, "
                   " reply_to_msg_id, fed_turn_id, turn_id, status, origin_device_id, "
                   " created_ms, updated_ms) "
                   "VALUES (?1, ?2, ?3, ?8, 'bot', ?4, 'subbot_reply', ?5, ?9, '[]', 'SENT', "
                   "0, 0, 0, 'done', ?6, ?7, ?7);",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, acUid, -1);
    (void)dm_db_bind_int64(pstStmt, 2, i64MgrConvID);
    (void)dm_db_bind_int64(pstStmt, 3, i64Seq);
    (void)dm_db_bind_int64(pstStmt, 4, i64SenderBotID);
    (void)dm_db_bind_text(pstStmt, 5, acBody, -1);
    (void)dm_db_bind_text(pstStmt, 6, (NULL != pcLocalDevID) ? pcLocalDevID : "local", -1);
    (void)dm_db_bind_int64(pstStmt, 7, i64Now);
    (void)dm_db_bind_text(pstStmt, 8, acClientID, -1);
    (void)dm_db_bind_text(pstStmt, 9, (NULL != stCardSb.pcBuf) ? stCardSb.pcBuf : "{}", -1);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
    if (DM_OK == iRc)
    {
      *pi64MsgIDOut = dm_db_last_rowid(pstDb);
      *pi64SeqOut = i64Seq;
    }
  }
  bf_chat__sb_free(&stCardSb);
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_conv SET last_seq=?1, last_msg_ms=?2, updated_ms=?2 WHERE id=?3;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64Seq);
      (void)dm_db_bind_int64(pstStmt, 2, i64Now);
      (void)dm_db_bind_int64(pstStmt, 3, i64MgrConvID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  return iRc;
}

bool_t bf_chat__is_turn_fault_wake_msg(dm_in const char *pcText)
{
  if (NULL == pcText)
  {
    return DM_FALSE;
  }
  while ((' ' == *pcText) || ('\t' == *pcText) || ('\r' == *pcText) || ('\n' == *pcText))
  {
    pcText++;
  }
  return ((0 == strncmp(pcText, "[TURN_FAULT ", 12u)) ||
          (0 == strncmp(pcText, "[BOOT_ORPHAN_TASKS ", 19u)))
             ? DM_TRUE
             : DM_FALSE;
}

static uint32 bf_chat__db_collect_conv_wake_peers(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                                  dm_in int64 i64SenderBotID,
                                                  dm_in const char *pcKind,
                                                  dm_in const char *pcReplyText,
                                                  dm_out int64 *pai64Targets, dm_in uint32 u32Cap,
                                                  dm_out uint32 *pu32WantWakeOut)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cnt = 0u;
  bool_t bIsDmBot = (0 == strcmp(pcKind, "dm_bot")) ? DM_TRUE : DM_FALSE;
  bool_t bFaultAllow =
      ((DM_TRUE == bIsDmBot) && (DM_TRUE == bf_chat__is_turn_fault_wake_msg(pcReplyText)))
          ? DM_TRUE
          : DM_FALSE;

  *pu32WantWakeOut = (DM_TRUE == bFaultAllow) ? 2u : 1u;
  if ((DM_TRUE == bIsDmBot) && (DM_FALSE == bFaultAllow))
  {
    return 0u;
  }
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT m.bot_id, b.name FROM chat_conv_member m "
                          "JOIN chat_bot b ON b.id = m.bot_id "
                          "WHERE m.conv_id=?1 AND NOT (b.ephemeral=1 AND b.retired_ms>0) "
                          "ORDER BY m.bot_id ASC;",
                          &pstStmt))
  {
    return 0u;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
  while ((DM_DB_ROW == dm_db_step(pstStmt)) && (u32Cnt < u32Cap))
  {
    int64 i64Bid = dm_db_col_int64(pstStmt, 0);
    const char *pcName = dm_db_col_text(pstStmt, 1);
    if (i64Bid == i64SenderBotID)
    {
      continue;
    }
    if ((DM_TRUE == bFaultAllow) || (DM_TRUE == bf_chat__text_mentions_bot(pcReplyText, pcName)))
    {
      pai64Targets[u32Cnt++] = i64Bid;
    }
  }
  dm_db_finalize(pstStmt);
  return u32Cnt;
}

static bool_t bf_chat__db_turn_is_task_chain(dm_in dm_db_st *pstDb, dm_in int64 i64TurnID)
{
  dm_stmt_st *pstTrig = NULL;
  bool_t bTask = DM_FALSE;

  if (DM_OK == dm_db_prep(pstDb, "SELECT trigger_by FROM chat_turn WHERE id=?1;", &pstTrig))
  {
    (void)dm_db_bind_int64(pstTrig, 1, i64TurnID);
    if ((DM_DB_ROW == dm_db_step(pstTrig)) &&
        (0 == strcmp(dm_db_col_text(pstTrig, 0), "task_chain")))
    {
      bTask = DM_TRUE;
    }
    dm_db_finalize(pstTrig);
  }
  return bTask;
}

static int bf_chat__db_insert_finish_wakes(
    dm_in dm_db_st *pstDb, dm_in int64 i64ProjID, dm_in int64 i64TargetConvID, dm_in int64 i64BotID,
    dm_in int64 i64WakeMsgID, dm_in int64 i64WakeSeq, dm_in const int64 *pai64Targets,
    dm_in uint32 u32TargetCnt, dm_in uint32 u32WantWake, dm_in uint32 u32NextDepth,
    dm_in uint32 u32NextCount, dm_in uint32 u32MaxCount, dm_in bool_t bTaskChain,
    dm_in int64 i64Now, dm_in const bf_chat_rt_snap_st *pstSnap,
    dm_out bf_chat_wake_target_st *pastWakesOut, dm_in uint32 u32WakeCap,
    dm_out uint32 *pu32WakeCntOut)
{
  uint32 u32I = 0u;
  int iRc = DM_OK;

  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32TargetCnt); u32I++)
  {
    dm_stmt_st *pstStmt = NULL;
    uint32 u32FinalWake =
        ((NULL != pstSnap) && bf_chat__snap_bot_paused(pstSnap, pai64Targets[u32I])) ? 0u
                                                                                     : u32WantWake;
    uint32 u32ItemCount = u32NextCount + u32I;
    if (u32ItemCount > u32MaxCount)
    {
      u32FinalWake = 0u;
    }
    iRc = dm_db_prep(pstDb,
                     "INSERT OR IGNORE INTO chat_unread_pending "
                     "(conv_id, bot_id, msg_id, conv_seq, want_wake, chain_depth, chain_count, "
                     " consumed_turn_id, created_ms) "
                     "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, 0, ?8);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64TargetConvID);
      (void)dm_db_bind_int64(pstStmt, 2, pai64Targets[u32I]);
      (void)dm_db_bind_int64(pstStmt, 3, i64WakeMsgID);
      (void)dm_db_bind_int64(pstStmt, 4, i64WakeSeq);
      (void)dm_db_bind_int(pstStmt, 5, (int)u32FinalWake);
      (void)dm_db_bind_int(pstStmt, 6, (int)u32NextDepth);
      (void)dm_db_bind_int(pstStmt, 7, (int)u32ItemCount);
      (void)dm_db_bind_int64(pstStmt, 8, i64Now);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
    if ((DM_OK == iRc) && (u32FinalWake > 0u) && (*pu32WakeCntOut < u32WakeCap))
    {
      pastWakesOut[*pu32WakeCntOut].i64ConvID = i64TargetConvID;
      pastWakesOut[*pu32WakeCntOut].i64BotID = pai64Targets[u32I];
      (*pu32WakeCntOut)++;
      if (DM_FALSE == bTaskChain)
      {
        bf_chat__collab_pair_bump(i64ProjID, i64BotID, pai64Targets[u32I], i64Now);
      }
    }
  }
  return iRc;
}

int bf_chat__db_plan_turn_finish_wake(dm_in dm_db_st *pstDb, dm_in int64 i64TurnID,
                                      dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                      dm_in int64 i64ReplyMsgID, dm_in int64 i64ReplySeq,
                                      dm_in uint32 u32CurDepth, dm_in uint32 u32CurCount,
                                      dm_in const char *pcReplyText, dm_in const char *pcLocalDevID,
                                      dm_in int64 i64Now, dm_in const bf_chat_rt_snap_st *pstSnap,
                                      dm_out bf_chat_wake_target_st *pastWakesOut,
                                      dm_in uint32 u32WakeCap, dm_out uint32 *pu32WakeCntOut,
                                      dm_out int64 *pi64SysNoticeMsgIDOut)
{
  bool_t bDissolved = DM_FALSE;
  int64 i64ProjID = 0;
  char acKind[24];
  int64 ai64Targets[BF_CHAT_TURN_WAKE_MAX];
  uint32 u32TargetCnt = 0u;
  uint32 u32WantWake = 0u;
  int64 i64TargetConvID = i64ConvID;
  int64 i64WakeMsgID = i64ReplyMsgID;
  int64 i64WakeSeq = i64ReplySeq;
  uint32 u32NextDepth = 0u;
  uint32 u32NextCount = 0u;
  uint32 u32MaxDepth = BF_CHAT_CHAIN_DEPTH_MAX;
  uint32 u32MaxCount = BF_CHAT_CHAIN_COUNT_MAX;
  uint32 u32I = 0u;
  bool_t bTaskChain = DM_FALSE;
  bool_t bPairTripped = DM_FALSE;
  int iRc = DM_OK;

  *pu32WakeCntOut = 0u;
  *pi64SysNoticeMsgIDOut = 0;
  if (bf_chat__str_blank(pcReplyText) || (DM_TRUE == bf_chat_has_nowake_marker(pcReplyText)))
  {
    return DM_OK;
  }
  memset(acKind, 0, sizeof(acKind));
  if (DM_OK != bf_chat__db_is_conv_dissolved(pstDb, i64ConvID, &bDissolved, &i64ProjID, acKind,
                                             sizeof(acKind)) ||
      (DM_TRUE == bDissolved))
  {
    return DM_OK;
  }

  if (0 == strcmp(acKind, "named_group"))
  {
    u32TargetCnt =
        bf_chat__db_collect_conv_wake_peers(pstDb, i64ConvID, i64BotID, acKind, pcReplyText,
                                            ai64Targets, BF_CHAT_TURN_WAKE_MAX, &u32WantWake);
  }
  else if (0 == strcmp(acKind, "dm_bot"))
  {
    /* BF-622 F-2：关闭 dm_bot 普通轮末自动互唤，仅放行 BF-620 [TURN_FAULT ...] 白名单（防自唤） */
    if (DM_FALSE == bf_chat__is_turn_fault_wake_msg(pcReplyText))
    {
      return DM_OK;
    }
    u32TargetCnt =
        bf_chat__db_collect_conv_wake_peers(pstDb, i64ConvID, i64BotID, acKind, pcReplyText,
                                            ai64Targets, BF_CHAT_TURN_WAKE_MAX, &u32WantWake);
  }
  else if (0 == strcmp(acKind, "dm_human"))
  {
    int64 i64DispatchTaskID = 0;
    if (DM_TRUE == bf_chat__db_turn_task_dispatch_id(pstDb, i64TurnID, &i64DispatchTaskID))
    {
      bool_t bSub = bf_chat__consume_bot_task_submitted(i64BotID);
      bool_t bSent = bf_chat__consume_bot_conv_sent(i64BotID, 0);
      if (bSub || bSent)
        return DM_OK;
      int64 i64OwnerBot =
          bf_chat__db_resolve_task_relay_target(pstDb, i64ProjID, i64DispatchTaskID);
      int64 i64OwnerConv = ((i64OwnerBot > 0) && (i64OwnerBot != i64BotID))
                               ? bf_chat__db_find_bot_dm_conv(pstDb, i64ProjID, i64OwnerBot)
                               : 0;
      if (i64OwnerConv > 0)
      {
        iRc =
            bf_chat__db_insert_mgr_relay_msg(pstDb, i64OwnerConv, i64BotID, i64TurnID, pcReplyText,
                                             pcLocalDevID, i64Now, &i64WakeMsgID, &i64WakeSeq);
        if (DM_OK != iRc)
        {
          return iRc;
        }
        i64TargetConvID = i64OwnerConv;
        ai64Targets[0] = i64OwnerBot;
        u32TargetCnt = 1u;
        u32WantWake = 3u;
      }
    }
  }
  if (0u == u32TargetCnt)
  {
    return DM_OK;
  }

  bTaskChain = ((3u == u32WantWake) || bf_chat__db_turn_is_task_chain(pstDb, i64TurnID)) ? DM_TRUE
                                                                                         : DM_FALSE;
  if (DM_TRUE == bTaskChain)
  {
    u32MaxDepth = BF_CHAT_TASK_CHAIN_DEPTH_MAX;
    u32MaxCount = BF_CHAT_TASK_CHAIN_COUNT_MAX;
    u32WantWake = 3u;
  }
  else
  {
    for (u32I = 0u; u32I < u32TargetCnt; u32I++)
    {
      if (bf_chat__collab_pair_exceeded(i64ProjID, i64BotID, ai64Targets[u32I]))
      {
        bPairTripped = DM_TRUE;
        break;
      }
    }
  }

  u32NextDepth = u32CurDepth + 1u;
  u32NextCount = u32CurCount + 1u;
  if ((u32NextDepth > u32MaxDepth) || (u32NextCount > u32MaxCount) || (DM_TRUE == bPairTripped))
  {
    const char *pcCapNotice =
        (DM_TRUE == bTaskChain)
            ? "已达到有序任务链协作上限（链深 12 / 连锁 32 次），已暂停自动接力，请人工确认后继续"
            : "已达到多 Bot 自动协作上限（同对无进展 4 轮 / 链深 4 / 连锁 8 "
              "次），已暂停自动接力，请人工确认后继续";
    char acClientID[96];
    bf_chat_sys_msg_in_st stSysIn;
    bf_chat_sys_msg_out_st stSysOut;
    (void)snprintf(acClientID, sizeof(acClientID), "pingpong_turn:%lld:%lld",
                   (long long)i64TargetConvID, (long long)i64TurnID);
    memset(&stSysIn, 0, sizeof(stSysIn));
    stSysIn.i64ConvID = i64TargetConvID;
    stSysIn.i64TurnID = i64TurnID;
    stSysIn.pcClientMsgID = acClientID;
    stSysIn.pcMsgKind = "system";
    stSysIn.pcBodyText = pcCapNotice;
    stSysIn.pcCardJson = "{\"reason\":\"pingpong_limit\"}";
    stSysIn.pcOriginDeviceID = (NULL != pcLocalDevID) ? pcLocalDevID : "local";
    stSysIn.i64NowMs = i64Now;
    iRc = bf_chat__db_insert_system_msg_ex(pstDb, &stSysIn, &stSysOut);
    if ((DM_OK == iRc) && (NULL != pi64SysNoticeMsgIDOut))
    {
      *pi64SysNoticeMsgIDOut = stSysOut.i64MsgID;
    }
    return iRc;
  }
  return bf_chat__db_insert_finish_wakes(pstDb, i64ProjID, i64TargetConvID, i64BotID, i64WakeMsgID,
                                         i64WakeSeq, ai64Targets, u32TargetCnt, u32WantWake,
                                         u32NextDepth, u32NextCount, u32MaxCount, bTaskChain,
                                         i64Now, pstSnap, pastWakesOut, u32WakeCap, pu32WakeCntOut);
}

int bf_chat__db_pick_unread_wake(dm_in dm_db_st *pstDb, dm_io int64 *pi64ConvID,
                                 dm_in int64 i64BotID, dm_in bool_t bAllowAnyConv,
                                 dm_out bool_t *pbFoundOut, dm_out uint32 *pu32WantWakeOut,
                                 dm_out uint32 *pu32DepthOut, dm_out uint32 *pu32CountOut,
                                 dm_out int64 *pi64ProjIDOut)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64TargetConv = (NULL != pi64ConvID) ? *pi64ConvID : 0;
  int64 i64Cnt = 0;
  int iRc = DM_OK;

  *pbFoundOut = DM_FALSE;
  *pu32WantWakeOut = 0u;
  *pu32DepthOut = 0u;
  *pu32CountOut = 0u;
  if ((i64BotID <= 0) || (i64TargetConv <= 0))
  {
    return DM_OK;
  }

  iRc = dm_db_prep(pstDb,
                   "SELECT COUNT(1), COALESCE(MAX(want_wake), 0), "
                   "COALESCE(MAX(chain_depth), 0), COALESCE(MAX(chain_count), 0) "
                   "FROM chat_unread_pending "
                   "WHERE conv_id=?1 AND bot_id=?2 AND consumed_turn_id=0 AND want_wake>0;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64TargetConv);
    (void)dm_db_bind_int64(pstStmt, 2, i64BotID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      i64Cnt = dm_db_col_int64(pstStmt, 0);
      *pu32WantWakeOut = (uint32)dm_db_col_int(pstStmt, 1);
      *pu32DepthOut = (uint32)dm_db_col_int(pstStmt, 2);
      *pu32CountOut = (uint32)dm_db_col_int(pstStmt, 3);
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if ((DM_OK == iRc) && (0 == i64Cnt) && (DM_TRUE == bAllowAnyConv))
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT u.conv_id, c.proj_id, u.want_wake, u.chain_depth, u.chain_count "
                     "FROM chat_unread_pending u "
                     "JOIN chat_conv c ON c.id = u.conv_id "
                     "WHERE u.bot_id=?1 AND u.consumed_turn_id=0 AND u.want_wake>0 AND "
                     "c.dissolved=0 ORDER BY CASE WHEN c.kind='dm_human' THEN 0 ELSE 1 END, u.id "
                     "ASC LIMIT 1;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64BotID);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        *pi64ConvID = dm_db_col_int64(pstStmt, 0);
        if (NULL != pi64ProjIDOut)
        {
          *pi64ProjIDOut = dm_db_col_int64(pstStmt, 1);
        }
        *pu32WantWakeOut = (uint32)dm_db_col_int(pstStmt, 2);
        *pu32DepthOut = (uint32)dm_db_col_int(pstStmt, 3);
        *pu32CountOut = (uint32)dm_db_col_int(pstStmt, 4);
        i64Cnt = 1;
      }
      dm_db_finalize(pstStmt);
    }
  }
  if ((DM_OK == iRc) && (i64Cnt > 0))
  {
    *pbFoundOut = DM_TRUE;
  }
  return iRc;
}

static int bf_chat__db_claim_group_queued_rows(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                               dm_in const char *pcKind, dm_in int64 i64BotID,
                                               dm_in int64 i64TurnID, dm_in int64 i64Now,
                                               dm_in const bf_chat_rt_snap_st *pstSnap)
{
  dm_stmt_st *pstStmt = NULL;
  int64 ai64ClaimIDs[BF_CHAT_BATCH_MSG_MAX];
  uint32 u32ClaimCnt = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  iRc = dm_db_prep(pstDb,
                   "SELECT id, sender_bot_id, body_text FROM chat_msg "
                   "WHERE conv_id=?1 AND queue_state='QUEUED' "
                   "ORDER BY conv_seq ASC, id ASC LIMIT ?2;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
  (void)dm_db_bind_int(pstStmt, 2, (int)BF_CHAT_BATCH_MSG_MAX);
  while ((u32ClaimCnt < BF_CHAT_BATCH_MSG_MAX) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    int64 i64MsgID = dm_db_col_int64(pstStmt, 0);
    int64 i64SenderBot = dm_db_col_int64(pstStmt, 1);
    const char *pcBody = dm_db_col_text(pstStmt, 2);
    int64 i64Primary = 0;

    if ((i64SenderBot == i64BotID) ||
        ((NULL != pcBody) && (DM_TRUE == bf_chat_has_nowake_marker(pcBody))))
    {
      continue;
    }
    if (DM_OK == bf_chat__db_resolve_group_targets(pstDb, pcKind, i64ConvID, i64SenderBot,
                                                   (NULL != pcBody) ? pcBody : "", pstSnap,
                                                   &i64Primary, NULL, 0u, NULL))
    {
      if ((0 == i64Primary) || (i64Primary == i64BotID))
      {
        ai64ClaimIDs[u32ClaimCnt++] = i64MsgID;
      }
    }
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  if (0u == u32ClaimCnt)
  {
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_msg SET queue_state='DISPATCHED', fed_turn_id=?1, updated_ms=?2 "
                   "WHERE id=?3 AND queue_state='QUEUED';",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32ClaimCnt); u32I++)
  {
    (void)dm_db_reset(pstStmt);
    (void)dm_db_bind_int64(pstStmt, 1, i64TurnID);
    (void)dm_db_bind_int64(pstStmt, 2, i64Now);
    (void)dm_db_bind_int64(pstStmt, 3, ai64ClaimIDs[u32I]);
    iRc = dm_db_step(pstStmt);
  }
  dm_db_finalize(pstStmt);
  return iRc;
}

static void bf_chat__db_quarantine_stale_remote_queued(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                                       dm_in int64 i64BotID, dm_in int64 i64TurnID,
                                                       dm_in int64 i64Now)
{
  dm_stmt_st *pstQ = NULL;
  int iChanged = 0;

  if ((NULL == pstDb) || (i64ConvID <= 0) || ('\0' == g_stBfChatMgr.acLocalDeviceID[0]))
    return;
  if (DM_OK != dm_db_prep(pstDb,
                          "UPDATE chat_msg SET queue_state='SENT', updated_ms=?1 "
                          "WHERE conv_id=?2 AND queue_state='QUEUED' "
                          "AND origin_device_id!='' AND origin_device_id!=?3 "
                          "AND (?1 - created_ms) > ?4;",
                          &pstQ))
    return;
  (void)dm_db_bind_int64(pstQ, 1, i64Now);
  (void)dm_db_bind_int64(pstQ, 2, i64ConvID);
  (void)dm_db_bind_text(pstQ, 3, g_stBfChatMgr.acLocalDeviceID, -1);
  (void)dm_db_bind_int64(pstQ, 4, BF_CHAT_CLAIM_REMOTE_QUEUED_MAX_AGE_MS);
  if (DM_OK == dm_db_step(pstQ))
    iChanged = dm_db_changes(pstDb);
  dm_db_finalize(pstQ);
  if (iChanged > 0)
  {
    bf_dfx_ctx_st stDfx;
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "CLAIM_STALE_QUEUED_QUARANTINED";
    stDfx.i64ConvID = i64ConvID;
    stDfx.i64BotID = i64BotID;
    stDfx.i64TurnID = i64TurnID;
    bf_dfx_log_emit_rl(DM_LOG_LEVEL_WARN, DM_LOG_MOD, __FILE__, __LINE__, &g_stClaimStaleRlBkt,
                       BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx, "count=%d local=%s", iChanged,
                       g_stBfChatMgr.acLocalDeviceID);
  }
}

int bf_chat__db_claim_fed_rows(dm_in dm_db_st *pstDb, dm_in bool_t bUnreadWake,
                               dm_in int64 i64ConvID, dm_in int64 i64BotID, dm_in int64 i64TurnID,
                               dm_in int64 i64Now, dm_in const bf_chat_rt_snap_st *pstSnap,
                               dm_out bf_fed_msg_row_st *pastRows, dm_out int64 *pai64FedMsgIDs,
                               dm_out uint32 *pu32RowCntOut)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32RowCnt = 0u;
  int iRc = DM_OK;

  *pu32RowCntOut = 0u;
  if (DM_FALSE == bUnreadWake)
  {
    bool_t bDummyDiss = DM_FALSE;
    char acKind[BF_CHAT_SHORT_CAP] = "";

    bf_chat__db_quarantine_stale_remote_queued(pstDb, i64ConvID, i64BotID, i64TurnID, i64Now);
    (void)bf_chat__db_is_conv_dissolved(pstDb, i64ConvID, &bDummyDiss, NULL, acKind,
                                        sizeof(acKind));
    if (('\0' != acKind[0]) && (0 != strcmp(acKind, "dm_human")) && (0 != strcmp(acKind, "dm_bot")))
    {
      iRc = bf_chat__db_claim_group_queued_rows(pstDb, i64ConvID, acKind, i64BotID, i64TurnID,
                                                i64Now, pstSnap);
    }
    else
    {
      iRc = dm_db_prep(pstDb,
                       "UPDATE chat_msg SET queue_state='DISPATCHED', fed_turn_id=?1, "
                       "updated_ms=?2 WHERE id IN ("
                       "  SELECT id FROM chat_msg WHERE conv_id=?3 AND queue_state='QUEUED' "
                       "  ORDER BY conv_seq ASC LIMIT ?4"
                       ");",
                       &pstStmt);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_int64(pstStmt, 1, i64TurnID);
        (void)dm_db_bind_int64(pstStmt, 2, i64Now);
        (void)dm_db_bind_int64(pstStmt, 3, i64ConvID);
        (void)dm_db_bind_int(pstStmt, 4, (int)BF_CHAT_BATCH_MSG_MAX);
        iRc = dm_db_step(pstStmt);
        dm_db_finalize(pstStmt);
        pstStmt = NULL;
      }
    }
    if (DM_OK == iRc)
    {
      iRc = dm_db_prep(pstDb,
                       "SELECT id, conv_seq, body_text, reply_to_msg_id, attachments_json, msg_uid "
                       "FROM chat_msg WHERE conv_id=?1 AND fed_turn_id=?2 ORDER BY conv_seq ASC;",
                       &pstStmt);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
        (void)dm_db_bind_int64(pstStmt, 2, i64TurnID);
      }
    }
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_unread_pending SET consumed_turn_id=?1 "
                     "WHERE id IN ("
                     "  SELECT id FROM chat_unread_pending "
                     "  WHERE conv_id=?2 AND bot_id=?3 AND consumed_turn_id=0 "
                     "  ORDER BY conv_seq ASC, id ASC LIMIT ?4"
                     ");",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64TurnID);
      (void)dm_db_bind_int64(pstStmt, 2, i64ConvID);
      (void)dm_db_bind_int64(pstStmt, 3, i64BotID);
      (void)dm_db_bind_int(pstStmt, 4, (int)BF_CHAT_BATCH_MSG_MAX);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
    if (DM_OK == iRc)
    {
      iRc = dm_db_prep(
          pstDb,
          "SELECT m.id, m.conv_seq, m.body_text, m.reply_to_msg_id, m.attachments_json, m.msg_uid "
          "FROM chat_unread_pending u JOIN chat_msg m ON m.id = u.msg_id "
          "WHERE u.consumed_turn_id=?1 ORDER BY u.conv_seq ASC, u.id ASC;",
          &pstStmt);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_int64(pstStmt, 1, i64TurnID);
      }
    }
  }
  if ((DM_OK == iRc) && (NULL != pstStmt))
  {
    while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (u32RowCnt < BF_CHAT_BATCH_MSG_MAX))
    {
      bf_fed_msg_row_st *pstR = &pastRows[u32RowCnt];
      pstR->i64ID = dm_db_col_int64(pstStmt, 0);
      pstR->i64ConvSeq = dm_db_col_int64(pstStmt, 1);
      pstR->pcBodyText = bf_chat__strdup(dm_db_col_text(pstStmt, 2));
      pstR->i64ReplyToMsgID = dm_db_col_int64(pstStmt, 3);
      pstR->pcAttachmentsJson = bf_chat__strdup(dm_db_col_text(pstStmt, 4));
      bf_chat__copy_str(pstR->acMsgUID, sizeof(pstR->acMsgUID), dm_db_col_text(pstStmt, 5));
      if ((NULL == pstR->pcBodyText) || (NULL == pstR->pcAttachmentsJson))
      {
        u32RowCnt++;
        iRc = DM_ALLOC;
        break;
      }
      pai64FedMsgIDs[u32RowCnt] = pstR->i64ID;
      u32RowCnt++;
    }
    dm_db_finalize(pstStmt);
    if (DM_DB_ROW == iRc)
    {
      iRc = DM_OK;
    }
  }
  *pu32RowCntOut = u32RowCnt;
  return iRc;
}
