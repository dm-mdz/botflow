/**
 ******************************************************************************
 * @file    bf_biz_chat_collab.c
 * @brief   B2 多 Bot 协作与防乒乓唤醒引擎（BF-269，BF-571）：
 *          - 群聊 @mention 成员校验（不越权、不唤醒发言者自己）；
 *          - dm_bot 持久化 want_wake=2（dm_bot_reply）与轮末防双醒去重；
 *          - [no-wake] / [NO_REPLY] / 独立行裸标记首末非空行匹配，无附件纯空白回复免互唤；
 *          - 连续唤醒链深 4 / 连锁 8 次精准截断，写 system 提醒并返 BF_CHAT_E_PINGPONG_LIMIT；
 *          - 暂停态跳过唤醒并返 BF_CHAT_E_PAUSED。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.collab"

#include "bf_biz_chat_priv.h"
#include "bf_biz_chat_wake_dedup.h"

#include <dm.h>
#include <dm/log.h>

#include <stdio.h>
#include <string.h>

int bf_chat__db_resolve_group_targets(dm_in dm_db_st *pstDb, dm_in const char *pcKind,
                                      dm_in int64 i64ConvID, dm_in int64 i64SenderBotID,
                                      dm_in const char *pcBodyText,
                                      dm_in const bf_chat_rt_snap_st *pstSnap,
                                      dm_out int64 *pi64PrimaryBotOut, dm_out int64 *pai64ExtraOut,
                                      dm_in uint32 u32ExtraCap, dm_out uint32 *pu32ExtraCntOut)
{
  dm_stmt_st *pstStmt = NULL;
  int64 ai64Members[BF_CHAT_CONV_MEMBER_MAX];
  char aacNames[BF_CHAT_CONV_MEMBER_MAX][BF_CHAT_NAME_CAP];
  uint32 u32MemCnt = 0u;
  uint32 u32I = 0u;
  uint32 u32HitCnt = 0u;
  int64 i64FirstCand = 0;
  int64 i64MgrCand = 0;
  int64 i64NonMgrCand = 0;
  int iRc = DM_OK;

  if (NULL != pi64PrimaryBotOut)
    *pi64PrimaryBotOut = 0;
  if (NULL != pu32ExtraCntOut)
    *pu32ExtraCntOut = 0u;
  if ((NULL == pstDb) || (i64ConvID <= 0) || (NULL == pi64PrimaryBotOut))
  {
    return DM_INVALID;
  }
  if (DM_TRUE == bf_chat_has_nowake_marker(pcBodyText))
  {
    return DM_OK;
  }

  iRc = dm_db_prep(pstDb,
                   "SELECT m.bot_id, b.name FROM chat_conv_member m "
                   "JOIN chat_bot b ON b.id = m.bot_id "
                   "WHERE m.conv_id=?1 AND NOT (b.ephemeral=1 AND b.retired_ms>0) "
                   "ORDER BY m.bot_id ASC;",
                   &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (u32MemCnt < BF_CHAT_CONV_MEMBER_MAX))
  {
    ai64Members[u32MemCnt] = dm_db_col_int64(pstStmt, 0);
    bf_chat__copy_str(aacNames[u32MemCnt], sizeof(aacNames[u32MemCnt]), dm_db_col_text(pstStmt, 1));
    u32MemCnt++;
  }
  dm_db_finalize(pstStmt);
  if (DM_DB_ROW == iRc)
    iRc = DM_OK;
  if ((DM_OK != iRc) || (0u == u32MemCnt))
    return iRc;

  /* 1. 优先解析显式 @BotName 成员（跳过发言者自身与已暂停 Bot） */
  for (u32I = 0u; u32I < u32MemCnt; u32I++)
  {
    int64 i64Bid = ai64Members[u32I];
    if ((i64Bid <= 0) || (i64Bid == i64SenderBotID))
      continue;
    if ((NULL != pstSnap) && (DM_TRUE == bf_chat__snap_bot_paused(pstSnap, i64Bid)))
      continue;
    if (0 == i64FirstCand)
      i64FirstCand = i64Bid;
    if ((0 == i64MgrCand) && (NULL != pstSnap) &&
        (DM_TRUE == bf_chat__snap_is_manager(pstSnap, i64Bid)))
    {
      i64MgrCand = i64Bid;
    }
    else if (0 == i64NonMgrCand)
    {
      i64NonMgrCand = i64Bid;
    }
    if (DM_TRUE == bf_chat__text_mentions_bot(pcBodyText, aacNames[u32I]))
    {
      if (0u == u32HitCnt)
      {
        *pi64PrimaryBotOut = i64Bid;
      }
      else if ((NULL != pai64ExtraOut) && (NULL != pu32ExtraCntOut) &&
               (*pu32ExtraCntOut < u32ExtraCap))
      {
        pai64ExtraOut[(*pu32ExtraCntOut)++] = i64Bid;
      }
      u32HitCnt++;
    }
  }

  /* 2. 无显式 @mention 时：dm_bot 任务派发/驳回优先给非管理执行 Bot，其余优先总管或首成员 */
  if (0u == u32HitCnt)
  {
    if ((NULL != pcKind) && (0 == strcmp(pcKind, "dm_bot")) && (0 == i64SenderBotID) &&
        (NULL != pcBodyText) && (i64NonMgrCand > 0) &&
        ((0 == strncmp(pcBodyText, "[任务派发 #", strlen("[任务派发 #"))) ||
         (0 == strncmp(pcBodyText, "[任务驳回 #", strlen("[任务驳回 #")))))
    {
      *pi64PrimaryBotOut = i64NonMgrCand;
    }
    else if (i64MgrCand > 0)
    {
      *pi64PrimaryBotOut = i64MgrCand;
    }
    else if ((NULL == pcKind) || (0 != strcmp(pcKind, "named_group")))
    {
      *pi64PrimaryBotOut = i64FirstCand;
    }
  }
  return DM_OK;
}

/* ======================== 多 Bot 发送与防乒乓唤醒主流程 ======================== */

typedef struct wake_member
{
  int64 i64BotID;
  char acName[BF_CHAT_NAME_CAP];
  uint32 u32WantWake;
} wake_member_st;

typedef struct wake_job
{
  int64 i64ConvID;
  int64 i64ProjID;
  int64 i64SenderBotID;
  char acSenderType[16];
  char acClientMsgID[128];
  char *pcBodyText;
  char *pcAttachmentsJson;
  bool_t bTriggerWake;
  bool_t bUseDefaultDmBotNoWake;
  bool_t bDedupHit;
  bool_t bSysDedupHit;
  uint32 u32CurChainDepth;
  uint32 u32CurChainCount;
  bf_chat_rt_snap_st stSnap;
  bf_chat_wake_res_st stRes;
  char acMsgUid[BF_CHAT_UID_CAP];
  char acSysMsgUid[BF_CHAT_UID_CAP];
  int64 i64CreatedMs;
  int64 i64SysConvSeq;
  char acSysNoticeBody[256];
  int iBizRc; /* 事务提交后返给上层的业务错误码（如 PINGPONG_LIMIT / PAUSED） */
  bf_chat_wake_cb pfDone;
  void *pvUser;
} wake_job_st;

static bool_t bf_chat__wake_has_attach(dm_in const char *pcAttachJson)
{
  return ((NULL != pcAttachJson) && ('[' == pcAttachJson[0]) && (0 != strcmp(pcAttachJson, "[]")))
             ? DM_TRUE
             : DM_FALSE;
}

static void bf_chat__db_load_active_chain(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                          dm_io uint32 *pu32Depth, dm_io uint32 *pu32Count,
                                          dm_out bool_t *pbTaskChainOut)
{
  dm_stmt_st *pstStmt = NULL;

  if (NULL != pbTaskChainOut)
  {
    *pbTaskChainOut = DM_FALSE;
  }
  if ((NULL == pstDb) || (i64BotID <= 0))
  {
    return;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT chain_depth, chain_count, trigger_by FROM chat_turn "
                          "WHERE bot_id=?1 AND status IN ('starting','streaming') "
                          "ORDER BY id DESC LIMIT 1;",
                          &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64BotID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      uint32 u32DbD = (uint32)dm_db_col_int(pstStmt, 0);
      uint32 u32DbC = (uint32)dm_db_col_int(pstStmt, 1);
      const char *pcTrig = dm_db_col_text(pstStmt, 2);
      if (u32DbD > *pu32Depth)
      {
        *pu32Depth = u32DbD;
      }
      if (u32DbC > *pu32Count)
      {
        *pu32Count = u32DbC;
      }
      if ((NULL != pbTaskChainOut) && (NULL != pcTrig) && (0 == strcmp(pcTrig, "task_chain")))
      {
        *pbTaskChainOut = DM_TRUE;
      }
    }
    dm_db_finalize(pstStmt);
  }
}

static int bf_chat__db_load_wake_members(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                         dm_in int64 i64SenderBotID,
                                         dm_out wake_member_st *pastMembers,
                                         dm_out uint32 *pu32MemCntOut,
                                         dm_out bool_t *pbSenderIsMemberOut)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32MemCnt = 0u;
  int iRc = dm_db_prep(pstDb,
                       "SELECT m.bot_id, b.name FROM chat_conv_member m "
                       "JOIN chat_bot b ON b.id = m.bot_id "
                       "WHERE m.conv_id=?1 AND NOT (b.ephemeral=1 AND b.retired_ms>0) "
                       "ORDER BY m.bot_id ASC;",
                       &pstStmt);

  *pu32MemCntOut = 0u;
  *pbSenderIsMemberOut = DM_FALSE;
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (u32MemCnt < BF_CHAT_CONV_MEMBER_MAX))
  {
    pastMembers[u32MemCnt].i64BotID = dm_db_col_int64(pstStmt, 0);
    bf_chat__copy_str(pastMembers[u32MemCnt].acName, sizeof(pastMembers[u32MemCnt].acName),
                      dm_db_col_text(pstStmt, 1));
    if (pastMembers[u32MemCnt].i64BotID == i64SenderBotID)
    {
      *pbSenderIsMemberOut = DM_TRUE;
    }
    u32MemCnt++;
  }
  dm_db_finalize(pstStmt);
  *pu32MemCntOut = u32MemCnt;
  return (DM_DB_ROW == iRc) ? DM_OK : iRc;
}

static int bf_chat__wake_apply_pingpong_db(dm_in dm_db_st *pstDb, dm_io wake_job_st *pstJ,
                                           dm_io wake_member_st *pastMembers,
                                           dm_in uint32 u32MemCnt, dm_in int64 i64Now,
                                           dm_io uint32 *pu32WantTotal,
                                           dm_out uint32 *pu32NextDepth,
                                           dm_out uint32 *pu32NextCount)
{
  bool_t bActiveTaskChain = DM_FALSE;
  bool_t bTaskChain = bf_chat__is_task_chain_msg(pstJ->acSenderType, pstJ->pcBodyText);
  uint32 u32MaxDepth = BF_CHAT_CHAIN_DEPTH_MAX;
  uint32 u32MaxCount = BF_CHAT_CHAIN_COUNT_MAX;
  bool_t bPairTripped = DM_FALSE;
  uint32 u32I = 0u;

  if (*pu32WantTotal > 0u)
  {
    bf_chat__db_load_active_chain(pstDb, pstJ->i64SenderBotID, &pstJ->u32CurChainDepth,
                                  &pstJ->u32CurChainCount, &bActiveTaskChain);
    if (DM_TRUE == bActiveTaskChain)
    {
      bTaskChain = DM_TRUE;
    }
  }
  if (DM_TRUE == bTaskChain)
  {
    u32MaxDepth = BF_CHAT_TASK_CHAIN_DEPTH_MAX;
    u32MaxCount = BF_CHAT_TASK_CHAIN_COUNT_MAX;
    for (u32I = 0u; u32I < u32MemCnt; u32I++)
    {
      if (pastMembers[u32I].u32WantWake > 0u)
      {
        pastMembers[u32I].u32WantWake = 3u;
      }
    }
  }
  else if ((*pu32WantTotal > 0u) && (pstJ->i64SenderBotID > 0))
  {
    for (u32I = 0u; u32I < u32MemCnt; u32I++)
    {
      if ((pastMembers[u32I].u32WantWake > 0u) &&
          (!bf_chat__snap_bot_paused(&pstJ->stSnap, pastMembers[u32I].i64BotID)) &&
          bf_chat__collab_pair_exceeded(pstJ->i64ProjID, pstJ->i64SenderBotID,
                                        pastMembers[u32I].i64BotID))
      {
        bPairTripped = DM_TRUE;
        break;
      }
    }
  }

  if ((*pu32WantTotal > 0u) && ((pstJ->i64SenderBotID > 0) || (pstJ->u32CurChainDepth > 0u) ||
                                (pstJ->u32CurChainCount > 0u)))
  {
    *pu32NextDepth = pstJ->u32CurChainDepth + 1u;
    *pu32NextCount = pstJ->u32CurChainCount + 1u;
    if ((*pu32NextDepth > u32MaxDepth) || (*pu32NextCount > u32MaxCount) ||
        (DM_TRUE == bPairTripped))
    {
      const char *pcNotice = (DM_TRUE == bTaskChain)
                                 ? "已达到有序任务链协作上限（链深 12 / 连锁 32 "
                                   "次），已暂停自动接力，请人工确认后继续"
                                 : "已达到多 Bot 自动协作上限（同对无进展 4 轮 / 链深 4 / 连锁 8 "
                                   "次），已暂停自动接力，请人工确认后继续";
      for (u32I = 0u; u32I < u32MemCnt; u32I++)
      {
        pastMembers[u32I].u32WantWake = 0u;
      }
      *pu32WantTotal = 0u;
      pstJ->stRes.bPingPongLimited = DM_TRUE;
      pstJ->iBizRc = BF_CHAT_E_PINGPONG_LIMIT;
      bf_chat__copy_str(pstJ->acSysNoticeBody, sizeof(pstJ->acSysNoticeBody), pcNotice);
      {
        char acKey[96];
        bf_chat_sys_msg_in_st stSysIn;
        bf_chat_sys_msg_out_st stSysOut;
        int iSysRc = DM_OK;
        memset(&stSysIn, 0, sizeof(stSysIn));
        memset(&stSysOut, 0, sizeof(stSysOut));
        (void)snprintf(acKey, sizeof(acKey), "pingpong:%lld:%lld", (long long)pstJ->i64ConvID,
                       (long long)pstJ->stRes.i64MsgID);
        stSysIn.i64ConvID = pstJ->i64ConvID;
        stSysIn.pcClientMsgID = acKey;
        stSysIn.pcMsgKind = "system";
        stSysIn.pcStatus = "done";
        stSysIn.pcBodyText = pcNotice;
        stSysIn.pcCardJson = "{\"reason\":\"pingpong_limit\"}";
        stSysIn.pcOriginDeviceID = pstJ->stSnap.acLocalDeviceID;
        stSysIn.i64NowMs = i64Now;
        iSysRc = bf_chat__db_insert_system_msg_ex(pstDb, &stSysIn, &stSysOut);
        if (DM_OK == iSysRc)
        {
          pstJ->stRes.i64SystemNoticeMsgID = stSysOut.i64MsgID;
          pstJ->i64SysConvSeq = stSysOut.i64ConvSeq;
          bf_chat__copy_str(pstJ->acSysMsgUid, sizeof(pstJ->acSysMsgUid), stSysOut.acMsgUID);
          pstJ->bSysDedupHit = stSysOut.bDedupHit;
        }
        return iSysRc;
      }
    }
  }
  return DM_OK;
}

static bool_t bf_chat__wake_should_suppress(dm_in const wake_job_st *pstJ, dm_in const char *pcKind,
                                            dm_in bool_t bMarker)
{
  bool_t bIsDmBot = (0 == strcmp(pcKind, "dm_bot")) ? DM_TRUE : DM_FALSE;
  bool_t bHasAttach = bf_chat__wake_has_attach(pstJ->pcAttachmentsJson);
  bool_t bFaultMsg =
      ((DM_TRUE == bIsDmBot) && (DM_TRUE == bf_chat__is_turn_fault_wake_msg(pstJ->pcBodyText)))
          ? DM_TRUE
          : DM_FALSE;
  bool_t bEffectiveWake = ((DM_TRUE == bIsDmBot) && (DM_TRUE == pstJ->bUseDefaultDmBotNoWake))
                              ? DM_FALSE
                              : pstJ->bTriggerWake;
  bool_t bEmptyNoAttach =
      ((DM_TRUE == bf_chat__str_blank(pstJ->pcBodyText)) && (DM_FALSE == bHasAttach)) ? DM_TRUE
                                                                                      : DM_FALSE;
  return (bMarker || bEmptyNoAttach || ((DM_FALSE == bEffectiveWake) && (DM_FALSE == bFaultMsg)))
             ? DM_TRUE
             : DM_FALSE;
}

static int bf_chat__wake_insert_msg_db(dm_in dm_db_st *pstDb, dm_io wake_job_st *pstJ,
                                       dm_in int64 i64Now)
{
  dm_stmt_st *pstStmt = NULL;
  char acMsgUid[BF_CHAT_UID_CAP];
  const char *pcAttach = ((NULL != pstJ->pcAttachmentsJson) && ('\0' != pstJ->pcAttachmentsJson[0]))
                             ? pstJ->pcAttachmentsJson
                             : "[]";
  int iRc = DM_OK;

  if ('\0' != pstJ->acClientMsgID[0])
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT id, conv_seq, msg_uid, created_ms FROM chat_msg "
                     "WHERE conv_id=?1 AND client_msg_id=?2 LIMIT 1;",
                     &pstStmt);
    if (DM_OK != iRc)
      return iRc;
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ConvID);
    (void)dm_db_bind_text(pstStmt, 2, pstJ->acClientMsgID, -1);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      pstJ->stRes.i64MsgID = dm_db_col_int64(pstStmt, 0);
      pstJ->stRes.i64ConvSeq = dm_db_col_int64(pstStmt, 1);
      bf_chat__copy_str(pstJ->acMsgUid, sizeof(pstJ->acMsgUid), dm_db_col_text(pstStmt, 2));
      pstJ->i64CreatedMs = dm_db_col_int64(pstStmt, 3);
      pstJ->bDedupHit = DM_TRUE;
      dm_db_finalize(pstStmt);
      return DM_OK;
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  iRc = bf_chat__db_alloc_conv_seq(pstDb, pstJ->i64ConvID, &pstJ->stRes.i64ConvSeq);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  bf_chat__gen_uuid(acMsgUid, sizeof(acMsgUid));
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO chat_msg "
                   "(msg_uid, conv_id, conv_seq, client_msg_id, sender_type, sender_bot_id, "
                   " msg_kind, body_text, card_json, attachments_json, queue_state, "
                   " reply_to_msg_id, fed_turn_id, turn_id, status, origin_device_id, "
                   " created_ms, updated_ms) "
                   "VALUES (?1, ?2, ?3, ?4, ?5, ?6, 'text', ?7, '{}', ?8, 'SENT', 0, 0, 0, "
                   "'done', ?9, ?10, ?10);",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, acMsgUid, -1);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ConvID);
  (void)dm_db_bind_int64(pstStmt, 3, pstJ->stRes.i64ConvSeq);
  (void)dm_db_bind_text(pstStmt, 4, pstJ->acClientMsgID, -1);
  (void)dm_db_bind_text(pstStmt, 5, pstJ->acSenderType, -1);
  (void)dm_db_bind_int64(pstStmt, 6, pstJ->i64SenderBotID);
  (void)dm_db_bind_text(pstStmt, 7, (NULL != pstJ->pcBodyText) ? pstJ->pcBodyText : "", -1);
  (void)dm_db_bind_text(pstStmt, 8, pcAttach, -1);
  (void)dm_db_bind_text(pstStmt, 9, pstJ->stSnap.acLocalDeviceID, -1);
  (void)dm_db_bind_int64(pstStmt, 10, i64Now);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_OK != iRc)
  {
    return iRc;
  }
  pstJ->stRes.i64MsgID = dm_db_last_rowid(pstDb);
  bf_chat__copy_str(pstJ->acMsgUid, sizeof(pstJ->acMsgUid), acMsgUid);
  pstJ->i64CreatedMs = i64Now;

  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_conv SET last_seq=?1, last_msg_ms=?2, updated_ms=?2 WHERE id=?3;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->stRes.i64ConvSeq);
  (void)dm_db_bind_int64(pstStmt, 2, i64Now);
  (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64ConvID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return iRc;
}

static int bf_chat__wake_enqueue_targets_db(dm_in dm_db_st *pstDb, dm_io wake_job_st *pstJ,
                                            dm_in const wake_member_st *pastMembers,
                                            dm_in uint32 u32MemCnt, dm_in uint32 u32NextDepth,
                                            dm_in uint32 u32NextCount, dm_in int64 i64Now,
                                            dm_out uint32 *pu32PausedSkippedOut)
{
  uint32 u32I = 0u;
  int iRc = DM_OK;

  *pu32PausedSkippedOut = 0u;
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32MemCnt); u32I++)
  {
    dm_stmt_st *pstStmt = NULL;
    uint32 u32FinalWake = pastMembers[u32I].u32WantWake;
    if (pastMembers[u32I].i64BotID == pstJ->i64SenderBotID)
    {
      continue;
    }
    if ((u32FinalWake > 0u) && bf_chat__snap_bot_paused(&pstJ->stSnap, pastMembers[u32I].i64BotID))
    {
      u32FinalWake = 0u;
      (*pu32PausedSkippedOut)++;
    }
    iRc = dm_db_prep(pstDb,
                     "INSERT OR IGNORE INTO chat_unread_pending "
                     "(conv_id, bot_id, msg_id, conv_seq, want_wake, chain_depth, chain_count, "
                     " consumed_turn_id, created_ms) "
                     "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, 0, ?8);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ConvID);
      (void)dm_db_bind_int64(pstStmt, 2, pastMembers[u32I].i64BotID);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->stRes.i64MsgID);
      (void)dm_db_bind_int64(pstStmt, 4, pstJ->stRes.i64ConvSeq);
      (void)dm_db_bind_int(pstStmt, 5, (int)u32FinalWake);
      (void)dm_db_bind_int(pstStmt, 6, (int)u32NextDepth);
      (void)dm_db_bind_int(pstStmt, 7, (int)u32NextCount);
      (void)dm_db_bind_int64(pstStmt, 8, i64Now);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
    if ((DM_OK == iRc) && (u32FinalWake > 0u) &&
        (pstJ->stRes.u32WokenCount < BF_CHAT_CONV_MEMBER_MAX))
    {
      pstJ->stRes.ai64WokenBotIDs[pstJ->stRes.u32WokenCount] = pastMembers[u32I].i64BotID;
      pstJ->stRes.au32WantWake[pstJ->stRes.u32WokenCount] = u32FinalWake;
      pstJ->stRes.u32WokenCount++;
      {
        bf_chat_wake_intent_in_st stWi;
        memset(&stWi, 0, sizeof(stWi));
        stWi.i64ConvID = pstJ->i64ConvID;
        stWi.i64BotID = pastMembers[u32I].i64BotID;
        stWi.pcKind = "wake_coalesced";
        stWi.i64NowMs = i64Now;
        (void)bf_chat__wake_intent_record_db(pstDb, &stWi);
      }
      if ((3u != u32FinalWake) && (pstJ->i64SenderBotID > 0))
      {
        bf_chat__collab_pair_bump(pstJ->i64ProjID, pstJ->i64SenderBotID, pastMembers[u32I].i64BotID,
                                  i64Now);
      }
    }
  }
  return iRc;
}

static bool_t bf_chat__wake_check_r1_pending_db(dm_in dm_db_st *pstDb,
                                                dm_in const wake_job_st *pstJ,
                                                dm_in int64 i64TargetBotID, dm_in int64 i64Now)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64UnconsumedCnt = 0;
  int64 i64MaxWakeMs = 0;
  int64 i64ActTurnID = 0;
  int64 i64ActStartedMs = 0;
  bool_t bRemoteBusy = DM_FALSE;
  int64 i64AgeMs = 0;

  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT COUNT(1), COALESCE(MAX(CASE WHEN want_wake > 0 THEN created_ms "
                          "ELSE 0 END), 0) "
                          "FROM chat_unread_pending "
                          "WHERE conv_id=?1 AND bot_id=?2 AND consumed_turn_id=0;",
                          &pstStmt))
  {
    return DM_FALSE;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ConvID);
  (void)dm_db_bind_int64(pstStmt, 2, i64TargetBotID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    i64UnconsumedCnt = dm_db_col_int64(pstStmt, 0);
    i64MaxWakeMs = dm_db_col_int64(pstStmt, 1);
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  if ((i64UnconsumedCnt >= (int64)BF_CHAT_BATCH_MSG_MAX) || (i64MaxWakeMs <= 0))
  {
    return DM_FALSE;
  }
  (void)bf_chat__db_active_turn_info(pstDb, i64TargetBotID, &pstJ->stSnap, i64Now, &i64ActTurnID,
                                     NULL);
  bRemoteBusy = bf_chat__snap_mailbox_busy(&pstJ->stSnap, i64TargetBotID, NULL, NULL);
  i64AgeMs = i64Now - i64MaxWakeMs;
  if (i64ActTurnID > 0)
  {
    if (DM_OK == dm_db_prep(pstDb, "SELECT started_ms FROM chat_turn WHERE id=?1;", &pstStmt))
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64ActTurnID);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        i64ActStartedMs = dm_db_col_int64(pstStmt, 0);
      }
      dm_db_finalize(pstStmt);
    }
    if (i64ActStartedMs > 0)
    {
      return (i64MaxWakeMs >= i64ActStartedMs) ? DM_TRUE : DM_FALSE;
    }
    return ((i64AgeMs >= 0) && (i64AgeMs < BF_CHAT_R1_REMOTE_BUSY_TTL_MS)) ? DM_TRUE : DM_FALSE;
  }
  if (DM_TRUE == bRemoteBusy)
  {
    return ((i64AgeMs >= 0) && (i64AgeMs < BF_CHAT_R1_REMOTE_BUSY_TTL_MS)) ? DM_TRUE : DM_FALSE;
  }
  return ((i64AgeMs >= 0) && (i64AgeMs < BF_CHAT_R1_IDLE_HANDOFF_MS)) ? DM_TRUE : DM_FALSE;
}

static void bf_chat__wake_apply_dedup_db(dm_in dm_db_st *pstDb, dm_in const wake_job_st *pstJ,
                                         dm_in const char *pcKind,
                                         dm_io wake_member_st *pastMembers, dm_in uint32 u32MemCnt,
                                         dm_in int64 i64Now, dm_io uint32 *pu32WantTotal,
                                         dm_out char *pcReasonOut, dm_in size_t uReasonCap,
                                         dm_out int64 *pi64HitTargetOut,
                                         dm_out int64 *pi64HitTaskOut)
{
  bool_t bIsDmBot = (0 == strcmp(pcKind, "dm_bot")) ? DM_TRUE : DM_FALSE;
  uint32 u32I = 0u;

  pcReasonOut[0] = '\0';
  *pi64HitTargetOut = 0;
  *pi64HitTaskOut = 0;
  if ((0u == *pu32WantTotal) || (0 != strcmp(pstJ->acSenderType, "bot")) ||
      (pstJ->i64SenderBotID <= 0) || (0 == strcmp(pcKind, "dm_human")) ||
      (pstJ->u32CurChainDepth >= BF_CHAT_CHAIN_DEPTH_MAX) ||
      (pstJ->u32CurChainCount >= BF_CHAT_CHAIN_COUNT_MAX) ||
      bf_chat__is_task_chain_msg(pstJ->acSenderType, pstJ->pcBodyText) ||
      bf_chat_wake_dedup_is_urgent(pstJ->pcBodyText))
  {
    return;
  }
  for (u32I = 0u; u32I < u32MemCnt; u32I++)
  {
    int64 i64Tgt = pastMembers[u32I].i64BotID;
    int64 i64HitTask = 0;
    const char *pcHitReason = NULL;

    if ((0u == pastMembers[u32I].u32WantWake) || bf_chat__snap_bot_paused(&pstJ->stSnap, i64Tgt))
    {
      continue;
    }
    if (bf_chat__wake_check_r1_pending_db(pstDb, pstJ, i64Tgt, i64Now))
    {
      pcHitReason = BF_CHAT_DEDUP_REASON_PENDING;
    }
    else if ((DM_TRUE == bIsDmBot) &&
             bf_chat_wake_dedup_match_task_chat(pstJ->i64ConvID, pstJ->i64SenderBotID, i64Tgt,
                                                pstJ->pcBodyText, i64Now, &i64HitTask))
    {
      pcHitReason = BF_CHAT_DEDUP_REASON_TASK_ID;
    }
    else if (bf_chat_wake_dedup_is_dup_payload(pstJ->i64ConvID, pstJ->i64SenderBotID, i64Tgt,
                                               pstJ->pcBodyText, i64Now))
    {
      pcHitReason = BF_CHAT_DEDUP_REASON_DUP_PAYLOAD;
    }
    if (NULL == pcHitReason)
    {
      continue;
    }
    pastMembers[u32I].u32WantWake = 0u;
    if (*pu32WantTotal > 0u)
    {
      (*pu32WantTotal)--;
    }
    if ('\0' == pcReasonOut[0])
    {
      bf_chat__copy_str(pcReasonOut, uReasonCap, pcHitReason);
      *pi64HitTargetOut = i64Tgt;
      *pi64HitTaskOut = i64HitTask;
    }
  }
}

static void bf_chat__wake_post_commit_dedup(dm_in const wake_job_st *pstJ, dm_in const char *pcKind,
                                            dm_in int64 i64Now, dm_in const char *pcDedupReason,
                                            dm_in int64 i64HitTarget, dm_in int64 i64HitTask)
{
  uint32 u32I = 0u;
  if ((0 == strcmp(pstJ->acSenderType, "bot")) && (pstJ->i64SenderBotID > 0) &&
      (0 != strcmp(pcKind, "dm_human")) &&
      (!bf_chat__is_task_chain_msg(pstJ->acSenderType, pstJ->pcBodyText)) &&
      (!bf_chat_wake_dedup_is_urgent(pstJ->pcBodyText)))
  {
    for (u32I = 0u; u32I < pstJ->stRes.u32WokenCount; u32I++)
    {
      bf_chat_wake_dedup_record_payload(pstJ->i64ProjID, pstJ->i64ConvID, pstJ->i64SenderBotID,
                                        pstJ->stRes.ai64WokenBotIDs[u32I], pstJ->pcBodyText,
                                        i64Now);
    }
  }
  if ((DM_OK == pstJ->iBizRc) && ('\0' != pcDedupReason[0]))
  {
    bf_chat_wake_dedup_record_reason(pstJ->stRes.i64MsgID, pcDedupReason, pstJ->i64ConvID,
                                     pstJ->i64SenderBotID, i64HitTarget, i64HitTask);
  }
}

static uint32 bf_chat__wake_select_targets(dm_in const wake_job_st *pstJ, dm_in const char *pcKind,
                                           dm_io wake_member_st *pastMembers,
                                           dm_in uint32 u32MemCnt)
{
  uint32 u32I = 0u;
  uint32 u32WantTotal = 0u;
  for (u32I = 0u; u32I < u32MemCnt; u32I++)
  {
    if (pastMembers[u32I].i64BotID == pstJ->i64SenderBotID)
    {
      continue;
    }
    if (0 == strcmp(pcKind, "dm_human"))
    {
      pastMembers[u32I].u32WantWake = 1u;
      u32WantTotal++;
    }
    else if (0 == strcmp(pcKind, "dm_bot"))
    {
      pastMembers[u32I].u32WantWake = 2u;
      u32WantTotal++;
    }
    else if ((0 == strcmp(pcKind, "named_group")) &&
             bf_chat__text_mentions_bot(pstJ->pcBodyText, pastMembers[u32I].acName))
    {
      pastMembers[u32I].u32WantWake = 1u;
      u32WantTotal++;
    }
  }
  return u32WantTotal;
}

/* 防乒乓硬校验：非任务自由聊天 4/8，有序任务链 12/32，精准截断并写 system 提示消息 */
static int bf_chat__wake_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  wake_job_st *pstJ = (wake_job_st *)pvUser;
  bool_t bDissolved = DM_FALSE;
  char acKind[BF_CHAT_SHORT_CAP] = "";
  wake_member_st astMembers[BF_CHAT_CONV_MEMBER_MAX];
  uint32 u32MemCnt = 0u;
  bool_t bSenderIsMember = DM_FALSE;
  bool_t bMarker = DM_FALSE;
  bool_t bSuppress = DM_FALSE;
  uint32 u32WantTotal = 0u;
  uint32 u32NextDepth = 0u;
  uint32 u32NextCount = 0u;
  uint32 u32PausedSkipped = 0u;
  char acDedupReason[BF_CHAT_DEDUP_REASON_CAP] = "";
  int64 i64DedupTargetID = 0;
  int64 i64DedupTaskID = 0;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  memset(astMembers, 0, sizeof(astMembers));
  pstJ->iBizRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  iRc = bf_chat__db_is_conv_dissolved(pstDb, pstJ->i64ConvID, &bDissolved, &pstJ->i64ProjID, acKind,
                                      sizeof(acKind));
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  if (bDissolved)
  {
    dm_db_rollback(pstDb);
    return BF_CHAT_E_DISSOLVED;
  }

  /* 读取该会话全部成员 Bot（严格防跨会话越权） */
  iRc = bf_chat__db_load_wake_members(pstDb, pstJ->i64ConvID, pstJ->i64SenderBotID, astMembers,
                                      &u32MemCnt, &bSenderIsMember);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }

  /* BF-571: 严禁非成员他 Bot 越权写入 dm_human 或任意会话 */
  if ((pstJ->i64SenderBotID > 0) && (!bSenderIsMember))
  {
    dm_db_rollback(pstDb);
    return BF_MCP_E_FORBIDDEN;
  }

  /* 落库发言消息 */
  iRc = bf_chat__wake_insert_msg_db(pstDb, pstJ, i64Now);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  if (DM_TRUE == pstJ->bDedupHit)
  {
    iRc = dm_db_commit(pstDb);
    if (DM_OK != iRc)
      dm_db_rollback(pstDb);
    return iRc;
  }
  /* BF-714: 同事务严格检错登记 blob_index + tool_attach_idx，任何错误整笔回滚 */
  if (DM_TRUE == bf_chat__wake_has_attach(pstJ->pcAttachmentsJson))
  {
    iRc = bf_chat__index_attach_json_checked_db(pstDb, pstJ->i64ProjID, pstJ->i64SenderBotID,
                                                pstJ->i64ConvID, pstJ->pcAttachmentsJson);
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
  }

  /* 计算唤醒意图（[no-wake]/[NO_REPLY] 与纯空白抑制；dm_bot 缺省不互唤，[TURN_FAULT ] 放行） */
  bMarker = bf_chat_has_nowake_marker(pstJ->pcBodyText);
  bSuppress = bf_chat__wake_should_suppress(pstJ, acKind, bMarker);
  pstJ->stRes.bSuppressedByMarker = bMarker;
  if (!bSuppress)
  {
    u32WantTotal = bf_chat__wake_select_targets(pstJ, acKind, astMembers, u32MemCnt);
  }

  /* BF-649: R1/R2/R3 阶段一唤醒去重（暂停目标豁免，事务提交前绝不写 R3 环） */
  bf_chat__wake_apply_dedup_db(pstDb, pstJ, acKind, astMembers, u32MemCnt, i64Now, &u32WantTotal,
                               acDedupReason, sizeof(acDedupReason), &i64DedupTargetID,
                               &i64DedupTaskID);

  /* 分级防乒乓硬校验：非任务自由聊天保持 4/8 + 同对无进展 4 轮熔断；有序任务链放宽至 12/32 */
  iRc = bf_chat__wake_apply_pingpong_db(pstDb, pstJ, astMembers, u32MemCnt, i64Now, &u32WantTotal,
                                        &u32NextDepth, &u32NextCount);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }

  /* 暂停态检查 & 持久化写入 chat_unread_pending */
  iRc = bf_chat__wake_enqueue_targets_db(pstDb, pstJ, astMembers, u32MemCnt, u32NextDepth,
                                         u32NextCount, i64Now, &u32PausedSkipped);

  /* 若所有应唤醒的目标均因暂停态被跳过，返回 BF_CHAT_E_PAUSED（未读已持久化保留） */
  if ((DM_OK == iRc) && (DM_OK == pstJ->iBizRc) && (u32WantTotal > 0u) &&
      (0u == pstJ->stRes.u32WokenCount) && (u32PausedSkipped > 0u))
  {
    pstJ->iBizRc = BF_CHAT_E_PAUSED;
  }

  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
    if (DM_OK == iRc)
    {
      if ((pstJ->i64SenderBotID > 0) && (0 == strcmp(acKind, "dm_bot")))
      {
        bf_chat__mark_bot_conv_sent(pstJ->i64SenderBotID, pstJ->i64ConvID);
      }
      bf_chat__wake_post_commit_dedup(pstJ, acKind, i64Now, acDedupReason, i64DedupTargetID,
                                      i64DedupTaskID);
    }
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

static void bf_chat__wake_emit_msg_push(dm_in const wake_job_st *pstJ)
{
  bf_chat_strbuf_st stSb;
  char acHead[448];
  const char *pcAttach = ((NULL != pstJ->pcAttachmentsJson) && ('\0' != pstJ->pcAttachmentsJson[0]))
                             ? pstJ->pcAttachmentsJson
                             : "[]";

  if (DM_FALSE == pstJ->bDedupHit)
  {
    bf_chat__sb_init(&stSb);
    (void)snprintf(
        acHead, sizeof(acHead),
        "{\"event\":\"msg_created\",\"kind\":\"msg_created\",\"id\":%lld,\"msg_id\":%lld,"
        "\"conv_id\":%lld,\"conv_seq\":%lld,\"sender_type\":\"%s\",\"sender_bot_id\":%lld,"
        "\"msg_kind\":\"text\",\"queue_state\":\"SENT\",\"reply_to_msg_id\":0,"
        "\"fed_turn_id\":0,\"turn_id\":0,\"created_ms\":%lld,\"msg_uid\":\"",
        (long long)pstJ->stRes.i64MsgID, (long long)pstJ->stRes.i64MsgID,
        (long long)pstJ->i64ConvID, (long long)pstJ->stRes.i64ConvSeq, pstJ->acSenderType,
        (long long)pstJ->i64SenderBotID, (long long)pstJ->i64CreatedMs);
    if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acHead)) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acMsgUid)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"body_text\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(
                      &stSb, (NULL != pstJ->pcBodyText) ? pstJ->pcBodyText : "")) &&
        (DM_OK ==
         bf_chat__sb_append_cstr(&stSb, "\",\"card_json\":\"{}\",\"attachments_json\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pcAttach)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"blocks_json\":\"[]\"}")))
    {
      bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "msg.send", stSb.pcBuf);
    }
    bf_chat__sb_free(&stSb);
    if ('\0' != pstJ->acMsgUid[0])
    {
      bf_chat__notify_sync_change("msg", pstJ->acMsgUid, NULL);
    }
  }
  if ((DM_TRUE == pstJ->stRes.bPingPongLimited) && (pstJ->stRes.i64SystemNoticeMsgID > 0) &&
      (DM_FALSE == pstJ->bSysDedupHit))
  {
    bf_chat__sb_init(&stSb);
    (void)snprintf(
        acHead, sizeof(acHead),
        "{\"event\":\"msg_created\",\"kind\":\"msg_created\",\"id\":%lld,\"msg_id\":%lld,"
        "\"conv_id\":%lld,\"conv_seq\":%lld,\"sender_type\":\"system\",\"sender_bot_id\":0,"
        "\"msg_kind\":\"system\",\"queue_state\":\"SENT\",\"created_ms\":%lld,\"msg_uid\":\"",
        (long long)pstJ->stRes.i64SystemNoticeMsgID, (long long)pstJ->stRes.i64SystemNoticeMsgID,
        (long long)pstJ->i64ConvID, (long long)pstJ->i64SysConvSeq, (long long)pstJ->i64CreatedMs);
    if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acHead)) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acSysMsgUid)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"body_text\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acSysNoticeBody)) &&
        (DM_OK == bf_chat__sb_append_cstr(
                      &stSb, "\",\"card_json\":\"{\\\"reason\\\":\\\"pingpong_limit\\\"}\","
                             "\"attachments_json\":\"[]\",\"blocks_json\":\"[]\"}")))
    {
      bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "msg.send", stSb.pcBuf);
    }
    bf_chat__sb_free(&stSb);
    if ('\0' != pstJ->acSysMsgUid[0])
    {
      bf_chat__notify_sync_change("msg", pstJ->acSysMsgUid, NULL);
    }
  }
}

static void bf_chat__wake_done(dm_in int iRc, dm_io void *pvUser)
{
  wake_job_st *pstJ = (wake_job_st *)pvUser;
  int iFinalRc = (DM_OK == iRc) ? pstJ->iBizRc : iRc;

  /* BF-491: 落库成功后实时补推 BF_CHAT_TOPIC_MSG("msg.send") 与跨端同步通知 */
  if ((DM_OK == iRc) && (pstJ->stRes.i64MsgID > 0))
  {
    if (0 == strcmp(pstJ->acSenderType, "human"))
    {
      bf_chat__collab_on_human_activity(pstJ->i64ProjID);
    }
    bf_chat__wake_emit_msg_push(pstJ);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iFinalRc, &pstJ->stRes, pstJ->pvUser);
  }
  if (NULL != pstJ->pcBodyText)
  {
    dm_free_tag(pstJ->pcBodyText);
  }
  if (NULL != pstJ->pcAttachmentsJson)
  {
    dm_free_tag(pstJ->pcAttachmentsJson);
  }
  dm_free_tag(pstJ);
}

int bf_chat_bot_send_and_wake(dm_in const bf_chat_wake_req_st *pstReq, dm_in bf_chat_wake_cb pfDone,
                              dm_io void *pvUser)
{
  wake_job_st *pstJ = NULL;
  bool_t bHasAttach = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstReq) || (pstReq->i64ConvID <= 0))
  {
    return DM_INVALID;
  }
  bHasAttach = bf_chat__wake_has_attach(pstReq->pcAttachmentsJson);
  if ((DM_TRUE == bf_chat__str_blank(pstReq->pcBodyText)) && (DM_FALSE == bHasAttach))
  {
    return DM_INVALID;
  }
  pstJ = (wake_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ConvID = pstReq->i64ConvID;
  pstJ->i64SenderBotID = pstReq->i64SenderBotID;
  bf_chat__copy_str(pstJ->acSenderType, sizeof(pstJ->acSenderType),
                    ((NULL != pstReq->pcSenderType) && ('\0' != pstReq->pcSenderType[0]))
                        ? pstReq->pcSenderType
                        : ((pstReq->i64SenderBotID > 0) ? "bot" : "human"));
  if ((NULL != pstReq->pcClientMsgID) && ('\0' != pstReq->pcClientMsgID[0]))
  {
    bf_chat__copy_str(pstJ->acClientMsgID, sizeof(pstJ->acClientMsgID), pstReq->pcClientMsgID);
  }
  pstJ->pcBodyText = bf_chat__strdup((NULL != pstReq->pcBodyText) ? pstReq->pcBodyText : "");
  if (DM_TRUE == bHasAttach)
  {
    pstJ->pcAttachmentsJson = bf_chat__strdup(pstReq->pcAttachmentsJson);
  }
  pstJ->bTriggerWake = pstReq->bTriggerWake;
  pstJ->bUseDefaultDmBotNoWake = pstReq->bUseDefaultDmBotNoWake;
  pstJ->u32CurChainDepth = pstReq->u32CurChainDepth;
  pstJ->u32CurChainCount = pstReq->u32CurChainCount;
  bf_chat__snap_capture(&pstJ->stSnap, pstReq->i64SenderBotID);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  if ((NULL == pstJ->pcBodyText) || ((DM_TRUE == bHasAttach) && (NULL == pstJ->pcAttachmentsJson)))
  {
    if (NULL != pstJ->pcBodyText)
      dm_free_tag(pstJ->pcBodyText);
    if (NULL != pstJ->pcAttachmentsJson)
      dm_free_tag(pstJ->pcAttachmentsJson);
    dm_free_tag(pstJ);
    return DM_ALLOC;
  }

  iRc = dm_db_submit(bf_chat__wake_db_job, bf_chat__wake_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ->pcBodyText);
    if (NULL != pstJ->pcAttachmentsJson)
      dm_free_tag(pstJ->pcAttachmentsJson);
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== chat_unread_pending 查询 ======================== */

typedef struct unread_list_job
{
  int64 i64BotID;
  bool_t bOnlyPending;
  bf_chat_unread_item_st *pastItems;
  uint32 u32Count;
  bf_chat_unread_cb pfDone;
  void *pvUser;
} unread_list_job_st;

static int bf_chat__unread_list_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  unread_list_job_st *pstJ = (unread_list_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cap = 128u;
  int iRc = DM_OK;

  pstJ->pastItems = (bf_chat_unread_item_st *)dm_calloc_tag(u32Cap, sizeof(bf_chat_unread_item_st),
                                                            DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->pastItems)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT id, conv_id, bot_id, msg_id, conv_seq, want_wake, "
                   "       chain_depth, chain_count, consumed_turn_id "
                   "FROM chat_unread_pending "
                   "WHERE bot_id=?1 AND (?2=0 OR consumed_turn_id=0) "
                   "ORDER BY conv_seq ASC, id ASC;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
  (void)dm_db_bind_int(pstStmt, 2, pstJ->bOnlyPending ? 1 : 0);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (pstJ->u32Count < u32Cap))
  {
    bf_chat_unread_item_st *pstIt = &pstJ->pastItems[pstJ->u32Count++];
    pstIt->i64ID = dm_db_col_int64(pstStmt, 0);
    pstIt->i64ConvID = dm_db_col_int64(pstStmt, 1);
    pstIt->i64BotID = dm_db_col_int64(pstStmt, 2);
    pstIt->i64MsgID = dm_db_col_int64(pstStmt, 3);
    pstIt->i64ConvSeq = dm_db_col_int64(pstStmt, 4);
    pstIt->u32WantWake = (uint32)dm_db_col_int(pstStmt, 5);
    pstIt->u32ChainDepth = (uint32)dm_db_col_int(pstStmt, 6);
    pstIt->u32ChainCount = (uint32)dm_db_col_int(pstStmt, 7);
    pstIt->i64ConsumedTurnID = dm_db_col_int64(pstStmt, 8);
  }
  dm_db_finalize(pstStmt);
  return (DM_DB_ROW == iRc) ? DM_OK : iRc;
}

static void bf_chat__unread_list_done(dm_in int iRc, dm_io void *pvUser)
{
  unread_list_job_st *pstJ = (unread_list_job_st *)pvUser;
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pastItems, pstJ->u32Count, pstJ->pvUser);
  }
  if (NULL != pstJ->pastItems)
  {
    dm_free_tag(pstJ->pastItems);
  }
  dm_free_tag(pstJ);
}

int bf_chat_unread_list(dm_in int64 i64BotID, dm_in bool_t bOnlyPending,
                        dm_in bf_chat_unread_cb pfDone, dm_io void *pvUser)
{
  unread_list_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64BotID <= 0)
  {
    return DM_INVALID;
  }
  pstJ = (unread_list_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64BotID = i64BotID;
  pstJ->bOnlyPending = bOnlyPending;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__unread_list_db_job, bf_chat__unread_list_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}
