/**
 ******************************************************************************
 * @file    bf_biz_chat_dispatch.c
 * @brief   B2 派发领队引擎（离线队列排空、静默未读唤醒与跨窗抢话后单条直发）
 *          及共享轮次建表/首轮判定 DB 助手。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.dispatch"

#include "bf_biz_chat_priv.h"

#include <dm.h>
#include <dm/log.h>

#include <stdio.h>
#include <string.h>

/* ======================== 1. 共享轮次 / Bot 校验 DB 助手 ======================== */

bool_t bf_chat__db_is_first_session_turn(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                         dm_in int64 i64ConvID, dm_in int64 i64TurnID)
{
  dm_stmt_st *pstStmt = NULL;
  bool_t bHasRef = DM_FALSE;
  bool_t bHasPrior = DM_FALSE;

  if ((NULL == pstDb) || (i64BotID <= 0) || (i64ConvID <= 0))
  {
    return DM_FALSE;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT 1 FROM chat_session_ref "
                          "WHERE bot_id=?1 AND native_sess_id != '' LIMIT 1;",
                          &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64BotID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      bHasRef = DM_TRUE;
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (DM_TRUE == bHasRef)
  {
    return DM_FALSE;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT 1 FROM chat_turn "
                          "WHERE bot_id=?1 AND conv_id=?2 AND id < ?3 LIMIT 1;",
                          &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64BotID);
    (void)dm_db_bind_int64(pstStmt, 2, i64ConvID);
    (void)dm_db_bind_int64(pstStmt, 3, i64TurnID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      bHasPrior = DM_TRUE;
    }
    dm_db_finalize(pstStmt);
  }
  return (DM_FALSE == bHasPrior) ? DM_TRUE : DM_FALSE;
}

int bf_chat__db_load_active_bot(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                dm_out bf_chat_bot_st *pstBot)
{
  int iRc = bf_chat__db_load_bot(pstDb, i64BotID, pstBot);
  if ((DM_OK == iRc) && (DM_TRUE == pstBot->bEphemeral) && (pstBot->i64RetiredMs > 0))
  {
    return BF_CHAT_E_WORKER_RETIRED;
  }
  return iRc;
}

int bf_chat__db_insert_turn_row(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID, dm_in int64 i64ConvID,
                                dm_in const bf_chat_bot_st *pstBot, dm_in const char *pcTriggerBy,
                                dm_in uint32 u32ChainDepth, dm_in uint32 u32ChainCount,
                                dm_in int64 i64Now, dm_out char *pcTurnUidOut,
                                dm_in size_t uTurnUidCap, dm_out int64 *pi64TurnIDOut)
{
  char acTurnUid[128];
  char acRand[BF_CHAT_UID_CAP];
  dm_stmt_st *pstStmt = NULL;
  const char *pcTrig = (NULL != pcTriggerBy) ? pcTriggerBy : "human";
  const char *pcStatus = (0 == strcmp(pcTrig, "async_wake")) ? "streaming" : "starting";
  int iRc = DM_OK;

  bf_chat__gen_uuid(acRand, sizeof(acRand));
  (void)snprintf(acTurnUid, sizeof(acTurnUid), "%.47s:%lld:%lld:%.36s", pstBot->acExecDeviceID,
                 (long long)i64ProjID, (long long)i64ConvID, acRand);
  if ((NULL != pcTurnUidOut) && (uTurnUidCap > 0u))
  {
    bf_chat__copy_str(pcTurnUidOut, uTurnUidCap, acTurnUid);
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO chat_turn "
                   "(turn_uid, proj_id, conv_id, bot_id, exec_device_id, bind_epoch, "
                   " trigger_by, chain_depth, chain_count, status, started_ms) "
                   "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11);",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, acTurnUid, -1);
  (void)dm_db_bind_int64(pstStmt, 2, i64ProjID);
  (void)dm_db_bind_int64(pstStmt, 3, i64ConvID);
  (void)dm_db_bind_int64(pstStmt, 4, pstBot->i64ID);
  (void)dm_db_bind_text(pstStmt, 5, pstBot->acExecDeviceID, -1);
  (void)dm_db_bind_int64(pstStmt, 6, pstBot->i64BindEpoch);
  (void)dm_db_bind_text(pstStmt, 7, pcTrig, -1);
  (void)dm_db_bind_int(pstStmt, 8, (int)u32ChainDepth);
  (void)dm_db_bind_int(pstStmt, 9, (int)u32ChainCount);
  (void)dm_db_bind_text(pstStmt, 10, pcStatus, -1);
  (void)dm_db_bind_int64(pstStmt, 11, i64Now);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if ((DM_OK == iRc) && (NULL != pi64TurnIDOut))
  {
    *pi64TurnIDOut = dm_db_last_rowid(pstDb);
  }
  return iRc;
}

int bf_chat__db_set_turn_fed_ids(dm_in dm_db_st *pstDb, dm_in int64 i64TurnID,
                                 dm_in const char *pcFedMsgIdsJson)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(pstDb, "UPDATE chat_turn SET fed_msg_ids_json=?1 WHERE id=?2;", &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, (NULL != pcFedMsgIdsJson) ? pcFedMsgIdsJson : "[]", -1);
  (void)dm_db_bind_int64(pstStmt, 2, i64TurnID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return iRc;
}

/* ======================== 2. 原子领队与 N>=2 合并（BF-263/265/262） ======================== */

typedef struct dispatch_job
{
  int64 i64ConvID;
  int64 i64BotID;
  char acTriggerBy[32];
  bf_chat_rt_snap_st stSnap;
  bf_chat_dispatch_out_st stOut;
  char aacSyncMsgUIDs[BF_CHAT_BATCH_MSG_MAX][BF_CHAT_UID_CAP];
  uint32 u32SyncMsgCount;
  int64 i64ProjID;
  bool_t bIsFirstSessionTurn;
  bool_t bRetryDevProbe;
  bool_t bDevProbeDone;
  char acProbeExecDev[BF_CHAT_DEV_CAP];
  uint32 u32MailboxGen;
  bf_chat_dispatch_cb pfDone;
  void *pvUser;
} dispatch_job_st;

static bool_t bf_chat__db_queued_is_task_chain(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID)
{
  dm_stmt_st *pstS = NULL;
  bool_t bHit = DM_FALSE;
  if (DM_OK ==
      dm_db_prep(pstDb,
                 "SELECT sender_type, body_text FROM chat_msg "
                 "WHERE conv_id=?1 AND queue_state='QUEUED' ORDER BY conv_seq ASC LIMIT 1;",
                 &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64ConvID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      bHit = bf_chat__is_task_chain_msg(dm_db_col_text(pstS, 0), dm_db_col_text(pstS, 1));
    }
    dm_db_finalize(pstS);
  }
  return bHit;
}

static void bf_chat__collect_sync_uids(dm_io dispatch_job_st *pstJ,
                                       dm_in const bf_fed_msg_row_st *pastRows,
                                       dm_in uint32 u32Count)
{
  uint32 u32I = 0u;
  pstJ->u32SyncMsgCount = 0u;
  for (u32I = 0u; (u32I < u32Count) && (pstJ->u32SyncMsgCount < BF_CHAT_BATCH_MSG_MAX); u32I++)
  {
    if ('\0' != pastRows[u32I].acMsgUID[0])
    {
      bf_chat__copy_str(pstJ->aacSyncMsgUIDs[pstJ->u32SyncMsgCount], BF_CHAT_UID_CAP,
                        pastRows[u32I].acMsgUID);
      pstJ->u32SyncMsgCount++;
    }
  }
}

static void bf_chat__free_fed_rows(dm_io bf_fed_msg_row_st *pastRows, dm_in uint32 u32Count)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    if (NULL != pastRows[u32I].pcBodyText)
    {
      dm_free_tag(pastRows[u32I].pcBodyText);
    }
    if (NULL != pastRows[u32I].pcAttachmentsJson)
    {
      dm_free_tag(pastRows[u32I].pcAttachmentsJson);
    }
  }
}

static bool_t bf_chat__db_conv_has_human_queued_for_bot(dm_in dm_db_st *pstDb,
                                                        dm_in int64 i64ConvID,
                                                        dm_in const char *pcKind,
                                                        dm_in int64 i64BotID,
                                                        dm_in const bf_chat_rt_snap_st *pstSnap)
{
  dm_stmt_st *pstStmt = NULL;
  bool_t bFound = DM_FALSE;

  if ((NULL == pstDb) || (i64ConvID <= 0) || (i64BotID <= 0))
  {
    return DM_FALSE;
  }
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT sender_bot_id, body_text FROM chat_msg "
                          "WHERE conv_id=?1 AND sender_type='human' AND queue_state='QUEUED' "
                          "ORDER BY conv_seq ASC, id ASC LIMIT 64;",
                          &pstStmt))
  {
    return DM_FALSE;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
  while (DM_DB_ROW == dm_db_step(pstStmt))
  {
    int64 i64SenderBot = dm_db_col_int64(pstStmt, 0);
    const char *pcBody = dm_db_col_text(pstStmt, 1);
    int64 i64Primary = 0;

    if ((NULL != pcBody) && (DM_TRUE == bf_chat_has_nowake_marker(pcBody)))
    {
      continue;
    }
    if ((NULL != pcKind) && (0 == strcmp(pcKind, "dm_human")))
    {
      bFound = DM_TRUE;
      break;
    }
    if (DM_OK == bf_chat__db_resolve_group_targets(pstDb, pcKind, i64ConvID, i64SenderBot,
                                                   (NULL != pcBody) ? pcBody : "", pstSnap,
                                                   &i64Primary, NULL, 0u, NULL))
    {
      if ((0 == i64Primary) || (i64Primary == i64BotID))
      {
        bFound = DM_TRUE;
        break;
      }
    }
  }
  dm_db_finalize(pstStmt);
  return bFound;
}

static bool_t bf_chat__db_find_human_queued_conv(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                                 dm_in const bf_chat_rt_snap_st *pstSnap,
                                                 dm_in int64 i64ExcludeConvID,
                                                 dm_out int64 *pi64ConvIDOut,
                                                 dm_out int64 *pi64ProjIDOut,
                                                 dm_out char *pcKindOut, dm_in size_t uKindCap)
{
  typedef struct bf_human_q_cand
  {
    int64 i64ConvID;
    int64 i64ProjID;
    char acKind[BF_CHAT_SHORT_CAP];
  } bf_human_q_cand_st;
  dm_stmt_st *pstStmt = NULL;
  bf_human_q_cand_st astCands[32];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  *pi64ConvIDOut = 0;
  *pi64ProjIDOut = 0;
  if ((NULL == pstDb) || (i64BotID <= 0))
  {
    return DM_FALSE;
  }
  memset(astCands, 0, sizeof(astCands));
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT m.conv_id, c.proj_id, c.kind FROM chat_msg m "
                          "JOIN chat_conv c ON c.id = m.conv_id "
                          "JOIN chat_conv_member cm ON cm.conv_id = c.id "
                          "WHERE cm.bot_id=?1 AND c.dissolved=0 AND c.kind!='dm_human' "
                          "  AND m.sender_type='human' AND m.queue_state='QUEUED' "
                          "  AND (?2<=0 OR m.conv_id!=?2) "
                          "GROUP BY m.conv_id ORDER BY MIN(m.id) ASC LIMIT 32;",
                          &pstStmt))
  {
    return DM_FALSE;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64BotID);
  (void)dm_db_bind_int64(pstStmt, 2, i64ExcludeConvID);
  while ((u32Cnt < (uint32)ARRAY_SIZE(astCands)) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    astCands[u32Cnt].i64ConvID = dm_db_col_int64(pstStmt, 0);
    astCands[u32Cnt].i64ProjID = dm_db_col_int64(pstStmt, 1);
    bf_chat__copy_str(astCands[u32Cnt].acKind, sizeof(astCands[u32Cnt].acKind),
                      dm_db_col_text(pstStmt, 2));
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (DM_TRUE == bf_chat__db_conv_has_human_queued_for_bot(
                       pstDb, astCands[u32I].i64ConvID, astCands[u32I].acKind, i64BotID, pstSnap))
    {
      *pi64ConvIDOut = astCands[u32I].i64ConvID;
      *pi64ProjIDOut = astCands[u32I].i64ProjID;
      if ((NULL != pcKindOut) && (uKindCap > 0u))
      {
        bf_chat__copy_str(pcKindOut, uKindCap, astCands[u32I].acKind);
      }
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static int bf_chat__db_pick_dispatch_target(
    dm_in dm_db_st *pstDb, dm_in const dispatch_job_st *pstJ, dm_in int64 i64BotID,
    dm_in bool_t bAllowAny, dm_io char *pcCurKind, dm_in size_t uKindCap, dm_io int64 *pi64ConvID,
    dm_io int64 *pi64ProjID, dm_out int64 *pi64QueuedCnt, dm_out bool_t *pbUnreadWake,
    dm_out uint32 *pu32WantWake, dm_out uint32 *pu32ChainDepth, dm_out uint32 *pu32ChainCount)
{
  dm_stmt_st *pstStmt = NULL;
  bool_t bErrHumanOnly =
      (0 == strcmp(pstJ->acTriggerBy, "error_dm_human_drain")) ? DM_TRUE : DM_FALSE;
  int iRc = DM_OK;

  *pi64QueuedCnt = 0;
  *pbUnreadWake = DM_FALSE;
  /* BF-1162 Step 0a: dm_human 含 QUEUED 无条件绝对优先于一切 dm_bot/group 唤醒与排空 */
  if ((NULL != pcCurKind) && (0 != strcmp(pcCurKind, "dm_human")))
  {
    int64 i64HConv = 0;
    int64 i64HProj = 0;
    if (DM_TRUE == bf_chat__db_find_dm_human_queued_conv(pstDb, i64BotID, &i64HConv, &i64HProj))
    {
      *pi64ConvID = i64HConv;
      if (i64HProj > 0)
      {
        *pi64ProjID = i64HProj;
      }
      bf_chat__copy_str(pcCurKind, uKindCap, "dm_human");
      *pi64QueuedCnt = 1;
      return DM_OK;
    }
    if (DM_TRUE == bErrHumanOnly)
    {
      return DM_OK;
    }
    /* BF-648 Step 0b: 跨会话排空时群聊人类 QUEUED 优先于 dm_bot/系统排队 */
    if ((DM_TRUE == bAllowAny) &&
        (DM_FALSE == bf_chat__db_conv_has_human_queued_for_bot(pstDb, *pi64ConvID, pcCurKind,
                                                               i64BotID, &pstJ->stSnap)))
    {
      int64 i64GrpConv = 0;
      int64 i64GrpProj = 0;
      char acGrpKind[BF_CHAT_SHORT_CAP] = "";
      if (DM_TRUE == bf_chat__db_find_human_queued_conv(pstDb, i64BotID, &pstJ->stSnap, *pi64ConvID,
                                                        &i64GrpConv, &i64GrpProj, acGrpKind,
                                                        sizeof(acGrpKind)))
      {
        *pi64ConvID = i64GrpConv;
        if (i64GrpProj > 0)
        {
          *pi64ProjID = i64GrpProj;
        }
        bf_chat__copy_str(pcCurKind, uKindCap, acGrpKind);
        *pi64QueuedCnt = 1;
        return DM_OK;
      }
    }
  }
  iRc = dm_db_prep(
      pstDb, "SELECT COUNT(1) FROM chat_msg WHERE conv_id=?1 AND queue_state='QUEUED';", &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, *pi64ConvID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      *pi64QueuedCnt = dm_db_col_int64(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (DM_TRUE == bErrHumanOnly)
  {
    return iRc;
  }
  if ((DM_OK == iRc) && (*pi64QueuedCnt > 0) && (NULL != pcCurKind) &&
      (0 != strcmp(pcCurKind, "dm_human")) && (0 != strcmp(pcCurKind, "dm_bot")) &&
      (DM_FALSE ==
       bf_chat__db_queued_conv_matches_bot(pstDb, *pi64ConvID, pcCurKind, i64BotID, &pstJ->stSnap)))
  {
    *pi64QueuedCnt = 0;
  }
  if ((DM_OK == iRc) && (0 == *pi64QueuedCnt) && (DM_TRUE == bAllowAny))
  {
    int64 i64OtherConv = 0;
    int64 i64OtherProj = 0;
    iRc = bf_chat__db_find_bot_queued_conv_for_bot(pstDb, i64BotID, &pstJ->stSnap, *pi64ConvID,
                                                   DM_FALSE, &i64OtherConv, &i64OtherProj);
    if ((DM_OK == iRc) && (i64OtherConv > 0))
    {
      bool_t bDummyDiss = DM_FALSE;
      *pi64ConvID = i64OtherConv;
      if (i64OtherProj > 0)
      {
        *pi64ProjID = i64OtherProj;
      }
      if ((NULL != pcCurKind) && (uKindCap > 0u))
      {
        (void)bf_chat__db_is_conv_dissolved(pstDb, i64OtherConv, &bDummyDiss, NULL, pcCurKind,
                                            uKindCap);
      }
      *pi64QueuedCnt = 1;
    }
  }
  if ((DM_OK == iRc) && (0 == *pi64QueuedCnt))
  {
    iRc = bf_chat__db_pick_unread_wake(pstDb, pi64ConvID, i64BotID, bAllowAny, pbUnreadWake,
                                       pu32WantWake, pu32ChainDepth, pu32ChainCount, pi64ProjID);
  }
  return iRc;
}

static int bf_chat__db_resolve_dispatch_conv_bot(
    dm_in dm_db_st *pstDb, dm_io dispatch_job_st *pstJ, dm_in bool_t bAllowAny, dm_in int64 i64Now,
    dm_io int64 *pi64ConvID, dm_io int64 *pi64BotID, dm_out int64 *pi64ProjID, dm_out char *pcKind,
    dm_in size_t uKindCap, dm_out bf_chat_bot_st *pstBot, dm_out bool_t *pbNoWorkOut)
{
  bool_t bDissolved = DM_FALSE;
  int iRc = DM_OK;

  *pbNoWorkOut = DM_FALSE;
  if ((*pi64ConvID <= 0) && (*pi64BotID > 0))
  {
    iRc = bf_chat__db_find_bot_queued_conv_for_bot(pstDb, *pi64BotID, &pstJ->stSnap, 0, DM_TRUE,
                                                   pi64ConvID, NULL);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    if (*pi64ConvID <= 0)
    {
      *pbNoWorkOut = DM_TRUE;
      return DM_OK;
    }
  }

  iRc =
      bf_chat__db_is_conv_dissolved(pstDb, *pi64ConvID, &bDissolved, pi64ProjID, pcKind, uKindCap);
  if ((DM_OK == iRc) && (DM_TRUE == bDissolved) && (DM_TRUE == bAllowAny) && (*pi64BotID > 0))
  {
    int64 i64AltConv = 0;
    iRc = bf_chat__db_find_bot_queued_conv_for_bot(pstDb, *pi64BotID, &pstJ->stSnap, *pi64ConvID,
                                                   DM_TRUE, &i64AltConv, pi64ProjID);
    if ((DM_OK == iRc) && (i64AltConv > 0))
    {
      *pi64ConvID = i64AltConv;
      iRc = bf_chat__db_is_conv_dissolved(pstDb, *pi64ConvID, &bDissolved, pi64ProjID, pcKind,
                                          uKindCap);
    }
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (bDissolved)
  {
    return BF_CHAT_E_DISSOLVED;
  }
  pstJ->i64ProjID = *pi64ProjID;

  if (*pi64BotID <= 0)
  {
    (void)bf_chat__db_find_dm_member(pstDb, *pi64ConvID, pi64BotID);
  }
  if (*pi64BotID <= 0)
  {
    return DM_INVALID;
  }
  iRc = bf_chat__db_load_active_bot(pstDb, *pi64BotID, pstBot);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (bf_chat__snap_bot_paused(&pstJ->stSnap, *pi64BotID))
  {
    return BF_CHAT_E_PAUSED;
  }
  {
    bool_t bDevFound = DM_FALSE;
    bool_t bDevOn = bf_chat__snap_dev_online_ex(&pstJ->stSnap, pstBot->acExecDeviceID, &bDevFound);
    if (DM_FALSE == bDevFound)
    {
      pstJ->bRetryDevProbe = DM_TRUE;
      bf_chat__copy_str(pstJ->acProbeExecDev, sizeof(pstJ->acProbeExecDev), pstBot->acExecDeviceID);
      *pbNoWorkOut = DM_TRUE;
      return DM_OK;
    }
    if (DM_FALSE == bDevOn)
    {
      return BF_CHAT_E_EXEC_OFFLINE;
    }
  }
  {
    bf_chat_mb_admit_out_st stAdmit;
    (void)bf_chat_mailbox_admit_db(pstDb, &pstJ->stSnap, *pi64BotID, *pi64ConvID,
                                   BF_MB_INTENT_DISPATCH_QUEUED, NULL, i64Now, &stAdmit);
    return (BF_MB_ACT_LAUNCH == stAdmit.eAction) ? DM_OK : DM_BUSY;
  }
}

static int bf_chat__db_finalize_dispatch_rows(
    dm_in dm_db_st *pstDb, dm_io dispatch_job_st *pstJ, dm_in const bf_chat_bot_st *pstBot,
    dm_in int64 i64ProjID, dm_in int64 i64ConvID, dm_in int64 i64TurnID, dm_in const char *pcKind,
    dm_in bool_t bUnreadWake, dm_io bf_fed_msg_row_st *pastRows, dm_in uint32 u32RowCnt)
{
  uint32 u32I = 0u;
  int iRc = DM_OK;

  for (u32I = 0u; u32I < u32RowCnt; u32I++)
  {
    if (pastRows[u32I].i64ReplyToMsgID > 0)
    {
      (void)bf_chat__db_load_reply_ref(
          pstDb, i64ConvID, pastRows[u32I].i64ReplyToMsgID, &pastRows[u32I].i64RefSeq,
          pastRows[u32I].acRefSender, sizeof(pastRows[u32I].acRefSender),
          pastRows[u32I].acRefPreview, sizeof(pastRows[u32I].acRefPreview));
    }
  }
  if (DM_FALSE == bUnreadWake)
  {
    bf_chat__collect_sync_uids(pstJ, pastRows, u32RowCnt);
  }
  pstJ->stOut.i64TurnID = i64TurnID;
  pstJ->stOut.i64ConvID = i64ConvID;
  pstJ->stOut.i64BotID = pstBot->i64ID;
  bf_chat__copy_str(pstJ->stOut.acBotUID, sizeof(pstJ->stOut.acBotUID), pstBot->acBotUID);
  (void)bf_chat_conv_get_uid_db(pstDb, i64ConvID, pstJ->stOut.acConvUID,
                                sizeof(pstJ->stOut.acConvUID));
  bf_chat__copy_str(pstJ->stOut.acExecDeviceID, sizeof(pstJ->stOut.acExecDeviceID),
                    pstBot->acExecDeviceID);
  pstJ->stOut.i64BindEpoch = pstBot->i64BindEpoch;
  pstJ->stOut.u32FedCount = u32RowCnt;
  pstJ->stOut.i64FirstMsgID = pastRows[0].i64ID;
  pstJ->stOut.i64LastMsgID = pastRows[u32RowCnt - 1u].i64ID;
  bf_chat__db_fill_dispatch_channel(pstDb, i64ConvID, pstBot->i64ID, pcKind, &pstJ->stOut);

  iRc = bf_chat__build_merged_prompt(pastRows, u32RowCnt, &pstJ->stOut);
  if (DM_OK == iRc)
  {
    pstJ->i64ProjID = i64ProjID;
    pstJ->bIsFirstSessionTurn =
        bf_chat__db_is_first_session_turn(pstDb, pstBot->i64ID, i64ConvID, i64TurnID);
    iRc = bf_chat__db_set_turn_fed_ids(pstDb, i64TurnID, pstJ->stOut.pcFedMsgIdsJson);
  }
  return iRc;
}

static int bf_chat__dispatch_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  dispatch_job_st *pstJ = (dispatch_job_st *)pvUser;
  bool_t bUnreadWake = DM_FALSE;
  bool_t bAllowAny = DM_FALSE;
  bool_t bNoWork = DM_FALSE;
  int64 i64ProjID = 0;
  int64 i64BotID = pstJ->i64BotID;
  int64 i64DispConvID = pstJ->i64ConvID;
  char acCurKind[BF_CHAT_SHORT_CAP] = "";
  bf_chat_bot_st stBot;
  int64 i64QueuedCnt = 0;
  int64 i64NewTurnID = 0;
  int64 i64Now = bf_now_utc_ms();
  uint32 u32WantWake = 0u;
  uint32 u32ChainDepth = 0u;
  uint32 u32ChainCount = 0u;
  const char *pcEffTrigger = pstJ->acTriggerBy;
  bf_fed_msg_row_st astRows[BF_CHAT_BATCH_MSG_MAX];
  uint32 u32RowCnt = 0u;
  int iRc = DM_OK;

  memset(astRows, 0, sizeof(astRows));
  memset(&stBot, 0, sizeof(stBot));
  bAllowAny = ((0 == strcmp(pstJ->acTriggerBy, "turn_finish")) ||
               (0 == strcmp(pstJ->acTriggerBy, "turn_cancel")) ||
               (0 == strcmp(pstJ->acTriggerBy, "handoff_done")) ||
               (0 == strcmp(pstJ->acTriggerBy, "handoff_done_resume")))
                  ? DM_TRUE
                  : DM_FALSE;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = bf_chat__db_resolve_dispatch_conv_bot(pstDb, pstJ, bAllowAny, i64Now, &i64DispConvID,
                                              &i64BotID, &i64ProjID, acCurKind, sizeof(acCurKind),
                                              &stBot, &bNoWork);
  if ((DM_OK != iRc) || (DM_TRUE == bNoWork))
  {
    if (DM_OK == iRc)
    {
      return dm_db_commit(pstDb);
    }
    dm_db_rollback(pstDb);
    return iRc;
  }

  /* Step 1 (BF-372): 先排空当前会话 QUEUED，无则跨会话 FIFO 排空同 Bot 的 QUEUED / unread_wake */
  iRc = bf_chat__db_pick_dispatch_target(
      pstDb, pstJ, i64BotID, bAllowAny, acCurKind, sizeof(acCurKind), &i64DispConvID, &i64ProjID,
      &i64QueuedCnt, &bUnreadWake, &u32WantWake, &u32ChainDepth, &u32ChainCount);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  if ((0 == i64QueuedCnt) && (DM_FALSE == bUnreadWake))
  {
    return dm_db_commit(pstDb);
  }
  if (DM_TRUE == bUnreadWake)
  {
    pcEffTrigger =
        (3u == u32WantWake) ? "task_chain" : ((2u == u32WantWake) ? "dm_bot_reply" : "mention");
  }
  else if (DM_TRUE == bf_chat__db_queued_is_task_chain(pstDb, i64DispConvID))
  {
    pcEffTrigger = "task_chain";
  }

  /* Step 2: 创建新轮次 chat_turn（透传链深与连锁计数） */
  iRc = bf_chat__db_insert_turn_row(pstDb, i64ProjID, i64DispConvID, &stBot, pcEffTrigger,
                                    u32ChainDepth, u32ChainCount, i64Now, pstJ->stOut.acTurnUID,
                                    sizeof(pstJ->stOut.acTurnUID), &i64NewTurnID);

  /* Step 3 & 4: 抢占 QUEUED 或 chat_unread_pending 并拼装派发上下文 */
  if (DM_OK == iRc)
  {
    iRc = bf_chat__db_claim_fed_rows(pstDb, bUnreadWake, i64DispConvID, i64BotID, i64NewTurnID,
                                     i64Now, &pstJ->stSnap, astRows, pstJ->stOut.ai64FedMsgIDs,
                                     &u32RowCnt);
    if ((DM_OK == iRc) && (u32RowCnt > 0u) && ('\0' != pstJ->stOut.acTurnUID[0]))
    {
      dm_stmt_st *pstUpd = NULL;
      if (DM_OK == dm_db_prep(pstDb,
                              "UPDATE chat_msg SET fed_turn_uid=?1 "
                              "WHERE fed_turn_id=?2 AND fed_turn_uid='';",
                              &pstUpd))
      {
        (void)dm_db_bind_text(pstUpd, 1, pstJ->stOut.acTurnUID, -1);
        (void)dm_db_bind_int64(pstUpd, 2, i64NewTurnID);
        (void)dm_db_step(pstUpd);
        dm_db_finalize(pstUpd);
      }
    }
  }
  if ((DM_OK == iRc) && (u32RowCnt > 0u))
  {
    iRc = bf_chat__db_finalize_dispatch_rows(pstDb, pstJ, &stBot, i64ProjID, i64DispConvID,
                                             i64NewTurnID, acCurKind, bUnreadWake, astRows,
                                             u32RowCnt);
    if (DM_OK == iRc)
    {
      bf_chat__wake_intent_ack_db(pstDb, i64DispConvID, stBot.i64ID);
    }
  }

  bf_chat__free_fed_rows(astRows, u32RowCnt);
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  if (DM_OK == iRc)
  {
    return DM_OK;
  }
  dm_db_rollback(pstDb);
  return iRc;
}

static bf_chat_on_bot_settled_idle_fn g_pfOnBotSettledIdle = NULL;
static void *g_pvOnBotSettledIdleUser = NULL;
static bf_chat_on_bot_settled_idle_fn g_pfOnBotHandoffIdle = NULL;
static void *g_pvOnBotHandoffIdleUser = NULL;

void bf_chat_set_settled_idle_hook(dm_in bf_chat_on_bot_settled_idle_fn pfFn, dm_io void *pvUser)
{
  g_pfOnBotSettledIdle = pfFn;
  g_pvOnBotSettledIdleUser = pvUser;
}

void bf_chat_set_handoff_idle_hook(dm_in bf_chat_on_bot_settled_idle_fn pfFn, dm_io void *pvUser)
{
  g_pfOnBotHandoffIdle = pfFn;
  g_pvOnBotHandoffIdleUser = pvUser;
}

static void bf_chat__dispatch_done(dm_in int iRc, dm_io void *pvUser)
{
  dispatch_job_st *pstJ = (dispatch_job_st *)pvUser;
  if ((DM_OK == iRc) && (DM_TRUE == pstJ->bRetryDevProbe) && (DM_FALSE == pstJ->bDevProbeDone) &&
      (pstJ->u32MailboxGen == bf_chat_mailbox_gen()))
  {
    pstJ->bRetryDevProbe = DM_FALSE;
    pstJ->bDevProbeDone = DM_TRUE;
    if (DM_FALSE == bf_chat__is_device_online(pstJ->acProbeExecDev))
    {
      iRc = BF_CHAT_E_EXEC_OFFLINE;
    }
    else
    {
      bf_chat__snap_capture(&pstJ->stSnap, pstJ->i64BotID);
      bf_chat_mailbox_snap_force_dev(&pstJ->stSnap, pstJ->acProbeExecDev, DM_TRUE);
      if (DM_OK == dm_db_submit(bf_chat__dispatch_db_job, bf_chat__dispatch_done, pstJ))
      {
        return;
      }
      iRc = DM_BUSY;
    }
  }
  if (pstJ->u32MailboxGen == bf_chat_mailbox_gen())
  {
    if ((DM_OK == iRc) && (pstJ->stOut.u32FedCount > 0u))
    {
      uint32 u32I = 0u;
      for (u32I = 0u; u32I < pstJ->u32SyncMsgCount; u32I++)
      {
        bf_chat__notify_sync_change("msg", pstJ->aacSyncMsgUIDs[u32I], NULL);
      }
      if (DM_TRUE == pstJ->bIsFirstSessionTurn)
      {
        bf_chat__prepend_bot_assets_preamble(pstJ->i64ProjID, pstJ->stOut.i64BotID,
                                             &pstJ->stOut.pcMergedPrompt);
      }
      bf_chat__clear_bot_task_submitted(pstJ->stOut.i64BotID);
      bf_chat__clear_bot_conv_sent(pstJ->stOut.i64BotID);
      bf_chat__cache_set_active_turn(pstJ->stOut.i64BotID, pstJ->stOut.i64TurnID,
                                     pstJ->stOut.i64ConvID);
      bf_chat_mailbox_mark_active(pstJ->stOut.i64BotID, pstJ->stOut.acBotUID, pstJ->stOut.i64TurnID,
                                  pstJ->stOut.acTurnUID, pstJ->stOut.i64ConvID,
                                  pstJ->stOut.acExecDeviceID);
      bf_chat__emit_msg_dispatched_push(&pstJ->stOut);
      if (NULL != g_stBfChatMgr.stHooks.pfOnDispatch)
      {
        g_stBfChatMgr.stHooks.pfOnDispatch(&pstJ->stOut, g_stBfChatMgr.stHooks.pvUser);
      }
    }
    else if ((DM_OK == iRc) && (0u == pstJ->stOut.u32FedCount) && (pstJ->i64BotID > 0))
    {
      bf_chat_mailbox_clear_preempt(pstJ->i64BotID, pstJ->i64ConvID);
      if ((0 == strcmp(pstJ->acTriggerBy, "turn_finish")) && (NULL != g_pfOnBotSettledIdle))
      {
        g_pfOnBotSettledIdle(pstJ->i64BotID, pstJ->i64ConvID, g_pvOnBotSettledIdleUser);
      }
      else if ((0 == strcmp(pstJ->acTriggerBy, "handoff_done_resume")) &&
               (NULL != g_pfOnBotHandoffIdle))
      {
        g_pfOnBotHandoffIdle(pstJ->i64BotID, pstJ->i64ConvID, g_pvOnBotHandoffIdleUser);
      }
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  }
  bf_chat_dispatch_out_free(&pstJ->stOut);
  dm_free_tag(pstJ);
}

int bf_chat_dispatch_queued(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                            dm_in const char *pcTriggerBy, dm_in bf_chat_dispatch_cb pfDone,
                            dm_io void *pvUser)
{
  dispatch_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64ConvID <= 0) && (i64BotID <= 0))
  {
    return DM_INVALID;
  }
  pstJ = (dispatch_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ConvID = i64ConvID;
  pstJ->i64BotID = i64BotID;
  bf_chat__copy_str(pstJ->acTriggerBy, sizeof(pstJ->acTriggerBy),
                    ((NULL != pcTriggerBy) && ('\0' != pcTriggerBy[0])) ? pcTriggerBy : "human");
  bf_chat__snap_capture(&pstJ->stSnap, i64BotID);
  pstJ->u32MailboxGen = bf_chat_mailbox_gen();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__dispatch_db_job, bf_chat__dispatch_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat_wake_dispatch_queued(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                 dm_in bf_chat_dispatch_cb pfDone, dm_io void *pvUser)
{
  return bf_chat_dispatch_queued(i64ConvID, i64BotID, "human", pfDone, pvUser);
}

/* ======================== 3. bf_chat_dispatch_single_msg（跨窗抢话后直发单条） ==================
 */

typedef struct single_disp_job
{
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64MsgID;
  int64 i64ProjID;
  bool_t bExactSingleOnly;
  bool_t bIsFirstSessionTurn;
  bf_chat_rt_snap_st stSnap;
  bf_chat_dispatch_out_st stDisp;
  char aacSyncMsgUIDs[BF_CHAT_BATCH_MSG_MAX][BF_CHAT_UID_CAP];
  uint32 u32SyncMsgCount;
  bool_t bRetryDevProbe;
  bool_t bDevProbeDone;
  char acProbeExecDev[BF_CHAT_DEV_CAP];
  uint32 u32MailboxGen;
  bf_chat_rc_cb pfDone;
  void *pvUser;
} single_disp_job_st;

static int bf_chat__single_disp_resolve_bot_db(dm_in dm_db_st *pstDb,
                                               dm_io single_disp_job_st *pstJ,
                                               dm_in const char *pcKind,
                                               dm_out bf_chat_bot_st *pstBot)
{
  int64 i64BotID = pstJ->i64BotID;
  int iRc = DM_OK;

  if (i64BotID <= 0)
  {
    if (0 == strcmp(pcKind, "dm_human"))
    {
      (void)bf_chat__db_find_dm_member(pstDb, pstJ->i64ConvID, &i64BotID);
    }
    else
    {
      (void)bf_chat__db_resolve_group_targets(pstDb, pcKind, pstJ->i64ConvID, 0, "", &pstJ->stSnap,
                                              &i64BotID, NULL, 0u, NULL);
    }
  }
  if (i64BotID <= 0)
  {
    return DM_INVALID;
  }
  iRc = bf_chat__db_load_bot(pstDb, i64BotID, pstBot);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (bf_chat__snap_bot_paused(&pstJ->stSnap, i64BotID))
  {
    return BF_CHAT_E_PAUSED;
  }
  {
    bool_t bDevFound = DM_FALSE;
    bool_t bDevOn = bf_chat__snap_dev_online_ex(&pstJ->stSnap, pstBot->acExecDeviceID, &bDevFound);
    if (DM_FALSE == bDevFound)
    {
      pstJ->bRetryDevProbe = DM_TRUE;
      bf_chat__copy_str(pstJ->acProbeExecDev, sizeof(pstJ->acProbeExecDev), pstBot->acExecDeviceID);
      return DM_OK;
    }
    if (DM_FALSE == bDevOn)
    {
      return BF_CHAT_E_EXEC_OFFLINE;
    }
  }
  return DM_OK;
}

static int bf_chat__single_disp_load_rows_db(dm_in dm_db_st *pstDb, dm_io single_disp_job_st *pstJ,
                                             dm_in const char *pcKind, dm_in int64 i64BotID,
                                             dm_out bf_fed_msg_row_st *pastRows,
                                             dm_out uint32 *pu32CountOut)
{
  dm_stmt_st *pstStmt = NULL;
  bf_fed_msg_row_st stTarget;
  char acTargetUid[BF_CHAT_UID_CAP] = "";
  bool_t bIsDm =
      ((NULL != pcKind) && ((0 == strcmp(pcKind, "dm_human")) || (0 == strcmp(pcKind, "dm_bot"))))
          ? DM_TRUE
          : DM_FALSE;
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;

  memset(&stTarget, 0, sizeof(stTarget));
  *pu32CountOut = 0u;
  pstJ->u32SyncMsgCount = 0u;
  iRc = dm_db_prep(pstDb,
                   "SELECT id, conv_seq, body_text, reply_to_msg_id, attachments_json, msg_uid "
                   "FROM chat_msg WHERE id=?1 AND conv_id=?2 "
                   "  AND queue_state IN ('QUEUED','SENT') LIMIT 1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64MsgID);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ConvID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    stTarget.i64ID = dm_db_col_int64(pstStmt, 0);
    stTarget.i64ConvSeq = dm_db_col_int64(pstStmt, 1);
    stTarget.pcBodyText = bf_chat__strdup(dm_db_col_text(pstStmt, 2));
    stTarget.i64ReplyToMsgID = dm_db_col_int64(pstStmt, 3);
    stTarget.pcAttachmentsJson = bf_chat__strdup(dm_db_col_text(pstStmt, 4));
    bf_chat__copy_str(acTargetUid, sizeof(acTargetUid), dm_db_col_text(pstStmt, 5));
    if ((NULL == stTarget.pcBodyText) || (NULL == stTarget.pcAttachmentsJson))
    {
      iRc = DM_ALLOC;
    }
  }
  else
  {
    iRc = DM_NOT_FOUND;
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_OK != iRc)
  {
    bf_chat__free_fed_rows(&stTarget, 1u);
    return iRc;
  }

  /* BF-676 [P1-3] / BF-675: bExactSingleOnly 仅发点击消息；常规 DM 收编历史未撤回 QUEUED */
  if ((DM_FALSE == pstJ->bExactSingleOnly) && (DM_TRUE == bIsDm) && (BF_CHAT_BATCH_MSG_MAX > 1u))
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT id, conv_seq, body_text, reply_to_msg_id, attachments_json, msg_uid "
                     "FROM chat_msg WHERE conv_id=?1 AND queue_state='QUEUED' AND id != ?2 "
                     "  AND conv_seq < ?3 AND COALESCE(sender_bot_id, 0) != ?4 "
                     "ORDER BY conv_seq ASC LIMIT ?5;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ConvID);
      (void)dm_db_bind_int64(pstStmt, 2, stTarget.i64ID);
      (void)dm_db_bind_int64(pstStmt, 3, stTarget.i64ConvSeq);
      (void)dm_db_bind_int64(pstStmt, 4, i64BotID);
      (void)dm_db_bind_int(pstStmt, 5, (int)(BF_CHAT_BATCH_MSG_MAX - 1u));
      while ((u32Cnt < (BF_CHAT_BATCH_MSG_MAX - 1u)) && (DM_DB_ROW == dm_db_step(pstStmt)))
      {
        bf_fed_msg_row_st *pstR = &pastRows[u32Cnt];
        pstR->i64ID = dm_db_col_int64(pstStmt, 0);
        pstR->i64ConvSeq = dm_db_col_int64(pstStmt, 1);
        pstR->pcBodyText = bf_chat__strdup(dm_db_col_text(pstStmt, 2));
        pstR->i64ReplyToMsgID = dm_db_col_int64(pstStmt, 3);
        pstR->pcAttachmentsJson = bf_chat__strdup(dm_db_col_text(pstStmt, 4));
        if (pstJ->u32SyncMsgCount < BF_CHAT_BATCH_MSG_MAX)
        {
          bf_chat__copy_str(pstJ->aacSyncMsgUIDs[pstJ->u32SyncMsgCount++],
                            sizeof(pstJ->aacSyncMsgUIDs[0]), dm_db_col_text(pstStmt, 5));
        }
        u32Cnt++;
        if ((NULL == pstR->pcBodyText) || (NULL == pstR->pcAttachmentsJson))
        {
          iRc = DM_ALLOC;
          break;
        }
      }
      dm_db_finalize(pstStmt);
    }
  }
  if (DM_OK != iRc)
  {
    bf_chat__free_fed_rows(pastRows, u32Cnt);
    bf_chat__free_fed_rows(&stTarget, 1u);
    return iRc;
  }
  pastRows[u32Cnt++] = stTarget;
  if (pstJ->u32SyncMsgCount < BF_CHAT_BATCH_MSG_MAX)
  {
    bf_chat__copy_str(pstJ->aacSyncMsgUIDs[pstJ->u32SyncMsgCount++],
                      sizeof(pstJ->aacSyncMsgUIDs[0]), acTargetUid);
  }
  *pu32CountOut = u32Cnt;
  return DM_OK;
}

static int bf_chat__single_disp_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  single_disp_job_st *pstJ = (single_disp_job_st *)pvUser;
  bf_chat_bot_st stBot;
  bf_fed_msg_row_st astRows[BF_CHAT_BATCH_MSG_MAX];
  dm_stmt_st *pstStmt = NULL;
  bool_t bDissolved = DM_FALSE;
  int64 i64ProjID = 0;
  int64 i64TurnID = 0;
  int64 i64Now = bf_now_utc_ms();
  uint32 u32RowCnt = 0u;
  uint32 u32I = 0u;
  char acKind[BF_CHAT_SHORT_CAP] = "";
  int iRc = DM_OK;

  memset(&stBot, 0, sizeof(stBot));
  memset(astRows, 0, sizeof(astRows));
  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = bf_chat__db_is_conv_dissolved(pstDb, pstJ->i64ConvID, &bDissolved, &i64ProjID, acKind,
                                      sizeof(acKind));
  if ((DM_OK == iRc) && (DM_TRUE == bDissolved))
  {
    iRc = BF_CHAT_E_DISSOLVED;
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__single_disp_resolve_bot_db(pstDb, pstJ, acKind, &stBot);
  }
  if ((DM_OK == iRc) && (DM_TRUE == pstJ->bRetryDevProbe))
  {
    return dm_db_commit(pstDb);
  }
  if (DM_OK == iRc)
  {
    bf_chat_mb_admit_out_st stAdmit;
    (void)bf_chat_mailbox_admit_db(pstDb, &pstJ->stSnap, stBot.i64ID, pstJ->i64ConvID,
                                   BF_MB_INTENT_DISPATCH_SINGLE, NULL, i64Now, &stAdmit);
    if (BF_MB_ACT_LAUNCH != stAdmit.eAction)
    {
      iRc = DM_BUSY;
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__single_disp_load_rows_db(pstDb, pstJ, acKind, stBot.i64ID, astRows, &u32RowCnt);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__db_insert_turn_row(pstDb, i64ProjID, pstJ->i64ConvID, &stBot, "human", 0u, 0u,
                                      i64Now, pstJ->stDisp.acTurnUID,
                                      sizeof(pstJ->stDisp.acTurnUID), &i64TurnID);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_msg SET queue_state='DISPATCHED', fed_turn_id=?1, "
                     "fed_turn_uid=?5, updated_ms=?2 "
                     "WHERE id=?3 AND conv_id=?4 AND queue_state='QUEUED';",
                     &pstStmt);
    for (u32I = 0u; (DM_OK == iRc) && (u32I < u32RowCnt); u32I++)
    {
      dm_db_reset(pstStmt);
      (void)dm_db_bind_int64(pstStmt, 1, i64TurnID);
      (void)dm_db_bind_int64(pstStmt, 2, i64Now);
      (void)dm_db_bind_int64(pstStmt, 3, astRows[u32I].i64ID);
      (void)dm_db_bind_int64(pstStmt, 4, pstJ->i64ConvID);
      (void)dm_db_bind_text(pstStmt, 5, pstJ->stDisp.acTurnUID, -1);
      iRc = dm_db_step(pstStmt);
      if ((DM_OK == iRc) && (astRows[u32I].i64ID == pstJ->i64MsgID) && (1 != dm_db_changes(pstDb)))
      {
        iRc = BF_CHAT_E_ALREADY_DISPATCHED;
      }
    }
    if (NULL != pstStmt)
    {
      dm_db_finalize(pstStmt);
    }
  }
  if (DM_OK == iRc)
  {
    for (u32I = 0u; u32I < u32RowCnt; u32I++)
    {
      if (astRows[u32I].i64ReplyToMsgID > 0)
      {
        (void)bf_chat__db_load_reply_ref(
            pstDb, pstJ->i64ConvID, astRows[u32I].i64ReplyToMsgID, &astRows[u32I].i64RefSeq,
            astRows[u32I].acRefSender, sizeof(astRows[u32I].acRefSender),
            astRows[u32I].acRefPreview, sizeof(astRows[u32I].acRefPreview));
      }
      pstJ->stDisp.ai64FedMsgIDs[u32I] = astRows[u32I].i64ID;
    }
    pstJ->i64ProjID = i64ProjID;
    pstJ->bIsFirstSessionTurn =
        bf_chat__db_is_first_session_turn(pstDb, stBot.i64ID, pstJ->i64ConvID, i64TurnID);
    pstJ->stDisp.i64TurnID = i64TurnID;
    pstJ->stDisp.i64ConvID = pstJ->i64ConvID;
    pstJ->stDisp.i64BotID = stBot.i64ID;
    bf_chat__copy_str(pstJ->stDisp.acBotUID, sizeof(pstJ->stDisp.acBotUID), stBot.acBotUID);
    (void)bf_chat_conv_get_uid_db(pstDb, pstJ->i64ConvID, pstJ->stDisp.acConvUID,
                                  sizeof(pstJ->stDisp.acConvUID));
    bf_chat__copy_str(pstJ->stDisp.acExecDeviceID, sizeof(pstJ->stDisp.acExecDeviceID),
                      stBot.acExecDeviceID);
    pstJ->stDisp.i64BindEpoch = stBot.i64BindEpoch;
    pstJ->stDisp.u32FedCount = u32RowCnt;
    pstJ->stDisp.i64FirstMsgID = astRows[0].i64ID;
    pstJ->stDisp.i64LastMsgID = astRows[u32RowCnt - 1u].i64ID;
    bf_chat__db_fill_dispatch_channel(pstDb, pstJ->i64ConvID, stBot.i64ID, acKind, &pstJ->stDisp);
    iRc = bf_chat__build_merged_prompt(astRows, u32RowCnt, &pstJ->stDisp);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__db_set_turn_fed_ids(pstDb, i64TurnID, pstJ->stDisp.pcFedMsgIdsJson);
  }
  bf_chat__free_fed_rows(astRows, u32RowCnt);
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  if (DM_OK == iRc)
  {
    return DM_OK;
  }
  dm_db_rollback(pstDb);
  return iRc;
}

static void bf_chat__single_disp_done(dm_in int iRc, dm_io void *pvUser)
{
  single_disp_job_st *pstJ = (single_disp_job_st *)pvUser;

  if ((DM_OK == iRc) && (DM_TRUE == pstJ->bRetryDevProbe) && (DM_FALSE == pstJ->bDevProbeDone) &&
      (pstJ->u32MailboxGen == bf_chat_mailbox_gen()))
  {
    pstJ->bRetryDevProbe = DM_FALSE;
    pstJ->bDevProbeDone = DM_TRUE;
    if (DM_FALSE == bf_chat__is_device_online(pstJ->acProbeExecDev))
    {
      iRc = BF_CHAT_E_EXEC_OFFLINE;
    }
    else
    {
      bf_chat__snap_capture(&pstJ->stSnap, pstJ->i64BotID);
      bf_chat_mailbox_snap_force_dev(&pstJ->stSnap, pstJ->acProbeExecDev, DM_TRUE);
      if (DM_OK == dm_db_submit(bf_chat__single_disp_db_job, bf_chat__single_disp_done, pstJ))
      {
        return;
      }
      iRc = DM_BUSY;
    }
  }
  if (pstJ->u32MailboxGen == bf_chat_mailbox_gen())
  {
    if ((DM_OK == iRc) && (pstJ->stDisp.u32FedCount > 0u))
    {
      uint32 u32I = 0u;
      for (u32I = 0u; u32I < pstJ->u32SyncMsgCount; u32I++)
      {
        if ('\0' != pstJ->aacSyncMsgUIDs[u32I][0])
        {
          bf_chat__notify_sync_change("msg", pstJ->aacSyncMsgUIDs[u32I], NULL);
        }
      }
      if (DM_TRUE == pstJ->bIsFirstSessionTurn)
      {
        bf_chat__prepend_bot_assets_preamble(pstJ->i64ProjID, pstJ->stDisp.i64BotID,
                                             &pstJ->stDisp.pcMergedPrompt);
      }
      bf_chat__clear_bot_task_submitted(pstJ->stDisp.i64BotID);
      bf_chat__clear_bot_conv_sent(pstJ->stDisp.i64BotID);
      bf_chat__emit_msg_dispatched_push(&pstJ->stDisp);
      bf_chat__cache_set_active_turn(pstJ->stDisp.i64BotID, pstJ->stDisp.i64TurnID,
                                     pstJ->stDisp.i64ConvID);
      bf_chat_mailbox_mark_active(pstJ->stDisp.i64BotID, pstJ->stDisp.acBotUID,
                                  pstJ->stDisp.i64TurnID, pstJ->stDisp.acTurnUID,
                                  pstJ->stDisp.i64ConvID, pstJ->stDisp.acExecDeviceID);
      if (NULL != g_stBfChatMgr.stHooks.pfOnDispatch)
      {
        g_stBfChatMgr.stHooks.pfOnDispatch(&pstJ->stDisp, g_stBfChatMgr.stHooks.pvUser);
      }
    }
    else
    {
      bf_chat_mailbox_clear_preempt(pstJ->i64BotID, pstJ->i64ConvID);
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  bf_chat_dispatch_out_free(&pstJ->stDisp);
  dm_free_tag(pstJ);
}

int bf_chat_dispatch_single_msg_ex(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                   dm_in int64 i64MsgID, dm_in bool_t bExactSingleOnly,
                                   dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser)
{
  single_disp_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64ConvID <= 0) || (i64MsgID <= 0))
  {
    return DM_INVALID;
  }
  pstJ = (single_disp_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ConvID = i64ConvID;
  pstJ->i64BotID = i64BotID;
  pstJ->i64MsgID = i64MsgID;
  pstJ->bExactSingleOnly = bExactSingleOnly;
  bf_chat__snap_capture(&pstJ->stSnap, i64BotID);
  pstJ->u32MailboxGen = bf_chat_mailbox_gen();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__single_disp_db_job, bf_chat__single_disp_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat_dispatch_single_msg(dm_in int64 i64ConvID, dm_in int64 i64BotID, dm_in int64 i64MsgID,
                                dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser)
{
  return bf_chat_dispatch_single_msg_ex(i64ConvID, i64BotID, i64MsgID, DM_FALSE, pfDone, pvUser);
}

/* ======================== BF-869: Deferred msg_created Push & History JSON
 * ======================== */

void bf_chat_timeline_emit_msg_created_push_ex(
    dm_in const bf_chat_msg_send_out_st *pstOut, dm_in int64 i64ConvID, dm_in int64 i64ReplyToMsgID,
    dm_in int64 i64CreatedMs, dm_in const char *pcSenderType, dm_in const char *pcClientMsgID,
    dm_in const char *pcBodyText, dm_in const char *pcAttachmentsJson,
    dm_in const char *pcCardJsonOpt)
{
  bf_chat_strbuf_st stSb;
  bf_chat_notice_class_st stNotice;
  char acHead[512];
  const char *pcCard =
      ((NULL != pcCardJsonOpt) && ('\0' != pcCardJsonOpt[0])) ? pcCardJsonOpt : "{}";
  const char *pcActMode = NULL;
  const char *pcEff = NULL;
  bool_t bCanW = DM_FALSE;
  bool_t bCanP = DM_FALSE;

  if (NULL == pstOut)
    return;
  pcActMode =
      ('\0' != pstOut->acActualDeliveryMode[0]) ? pstOut->acActualDeliveryMode : "immediate";
  pcEff = bf_chat_project_effective_qstate(pstOut->eQueueState, i64ConvID, pstOut->i64MsgID, NULL,
                                           pstOut->bExecDeviceOffline, &bCanW, &bCanP);
  (void)bf_chat_classify_notice_kind(pcSenderType, "text", pcBodyText, pcCard, &stNotice);
  bf_chat__sb_init(&stSb);
  (void)snprintf(
      acHead, sizeof(acHead),
      "{\"event\":\"msg_created\",\"kind\":\"msg_created\",\"id\":%lld,\"msg_id\":%lld,"
      "\"conv_id\":%lld,\"conv_seq\":%lld,\"queue_state\":\"%s\",\"effective_queue_state\":\"%s\","
      "\"can_withdraw\":%s,\"can_promote\":%s,\"exec_device_offline\":%s,"
      "\"actual_delivery_mode\":\"%s\",\"reply_to_msg_id\":%lld,\"fed_turn_id\":%lld,"
      "\"turn_id\":0,\"created_ms\":%lld,\"sender_type\":\"",
      (long long)pstOut->i64MsgID, (long long)pstOut->i64MsgID, (long long)i64ConvID,
      (long long)pstOut->i64ConvSeq, pcEff, pcEff, bCanW ? "true" : "false",
      bCanP ? "true" : "false", pstOut->bExecDeviceOffline ? "true" : "false", pcActMode,
      (long long)i64ReplyToMsgID, (long long)pstOut->i64TurnID, (long long)i64CreatedMs);
  if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acHead)) &&
      (DM_OK ==
       bf_chat__sb_append_json_escaped(&stSb, (NULL != pcSenderType) ? pcSenderType : "")) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"client_msg_id\":\"")) &&
      (DM_OK ==
       bf_chat__sb_append_json_escaped(&stSb, (NULL != pcClientMsgID) ? pcClientMsgID : "")) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"msg_uid\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstOut->acMsgUID)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"body_text\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, (NULL != pcBodyText) ? pcBodyText : "")) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"card_json\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pcCard)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"attachments_json\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(
                    &stSb, (NULL != pcAttachmentsJson) ? pcAttachmentsJson : "[]")) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\"")))
  {
    bf_chat_timeline_append_notice_fields(&stSb, &stNotice);
    if (DM_OK == bf_chat__sb_append_cstr(&stSb, "}"))
      bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "msg.send", stSb.pcBuf);
  }
  bf_chat__sb_free(&stSb);
}

static void bf_d__kv_s(dm_io bf_jbuf_st *pstB, dm_in const char *pcK, dm_in const char *pcV)
{
  (void)bf_jbuf_append_s(pstB, pcK);
  (void)bf_jbuf_append_json_str(pstB, (NULL != pcV) ? pcV : "");
}

static void bf_d__kv_i(dm_io bf_jbuf_st *pstB, dm_in const char *pcK, dm_in int64 i64V)
{
  (void)bf_jbuf_append_s(pstB, pcK);
  (void)bf_jbuf_append_i64(pstB, i64V);
}

static void bf_d__hist_append_tel(dm_io bf_jbuf_st *pstOut,
                                  dm_in const bf_chat_conv_telemetry_st *pstTel)
{
  char acTel[384];
  const char *pcCtxSrc = ('\0' != pstTel->acContextSource[0]) ? pstTel->acContextSource : "none";
  bf_d__kv_s(pstOut, ",\"last_turn_status\":", pstTel->acLastTurnStatus);
  if ((DM_FALSE == pstTel->bPresent) && ('\0' == pstTel->acLastTurnStatus[0]))
    return;
  (void)snprintf(
      acTel, sizeof(acTel),
      ",\"telemetry\":{\"present\":%s,\"context_known\":%s,\"turn_id\":%lld,\"bot_id\":%lld,"
      "\"used_tokens\":%llu,\"context_window\":%llu,\"ttft_ms\":%lld,\"elapsed_ms\":%lld,"
      "\"output_tps\":%.3f,\"cache_hit_rate\":%.4f,\"input_tokens\":%llu,"
      "\"output_tokens\":%llu,\"cached_input_tokens\":%llu,\"context_source\":",
      pstTel->bPresent ? "true" : "false", pstTel->bContextKnown ? "true" : "false",
      (long long)pstTel->i64TurnID, (long long)pstTel->i64BotID,
      (unsigned long long)pstTel->u64UsedTokens, (unsigned long long)pstTel->u64ContextWindow,
      (long long)pstTel->i64TtftMs, (long long)pstTel->i64ElapsedMs, pstTel->dOutputTps,
      pstTel->dCacheHitRate, (unsigned long long)pstTel->u64InputTokens,
      (unsigned long long)pstTel->u64OutputTokens,
      (unsigned long long)pstTel->u64CachedInputTokens);
  (void)bf_jbuf_append_s(pstOut, acTel);
  (void)bf_jbuf_append_json_str(pstOut, pcCtxSrc);
  bf_d__kv_s(pstOut, ",\"last_turn_status\":", pstTel->acLastTurnStatus);
  (void)bf_jbuf_append_c(pstOut, '}');
}

int bf_chat_history_serialize_json(dm_in const bf_chat_msg_st *pastMsgs, dm_in uint32 u32Count,
                                   dm_in bool_t bHasMore,
                                   dm_in const bf_chat_conv_telemetry_st *pstTelOpt,
                                   dm_io bf_jbuf_st *pstOut)
{
  uint32 u32I = 0u;
  if (NULL == pstOut)
    return DM_INVALID;
  (void)bf_jbuf_append_s(pstOut, bHasMore ? "{\"has_more\":true,\"items\":["
                                          : "{\"has_more\":false,\"items\":[");
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    const bf_chat_msg_st *pstM = &pastMsgs[u32I];
    bf_chat_notice_class_st stNotice;
    bool_t bCanW = DM_FALSE;
    bool_t bCanP = DM_FALSE;
    const char *pcEff = bf_chat_project_effective_qstate(
        pstM->eQueueState, pstM->i64ConvID, pstM->i64ID, pstM->acStatus, DM_FALSE, &bCanW, &bCanP);
    char *pcNormBlk = NULL;
    if (u32I > 0u)
      (void)bf_jbuf_append_c(pstOut, ',');
    (void)bf_chat_classify_notice_kind(pstM->acSenderType, pstM->acMsgKind, pstM->pcBodyText,
                                       pstM->pcCardJson, &stNotice);
    (void)bf_chat_timeline_normalize_blocks(pstM->pcBlocksJson, &pcNormBlk);
    bf_d__kv_i(pstOut, "{\"id\":", pstM->i64ID);
    bf_d__kv_s(pstOut, ",\"msg_uid\":", pstM->acMsgUID);
    if ('\0' != pstM->acClientMsgID[0])
      bf_d__kv_s(pstOut, ",\"client_msg_id\":", pstM->acClientMsgID);
    bf_d__kv_i(pstOut, ",\"conv_id\":", pstM->i64ConvID);
    bf_d__kv_i(pstOut, ",\"conv_seq\":", pstM->i64ConvSeq);
    bf_d__kv_s(pstOut, ",\"sender_type\":", pstM->acSenderType);
    bf_d__kv_i(pstOut, ",\"sender_bot_id\":", pstM->i64SenderBotID);
    bf_d__kv_s(pstOut, ",\"msg_kind\":", pstM->acMsgKind);
    bf_d__kv_s(pstOut, ",\"body_text\":", pstM->pcBodyText);
    bf_d__kv_s(pstOut, ",\"thinking\":", pstM->pcThinkingText);
    bf_d__kv_i(pstOut, ",\"thinking_ms\":", pstM->i64ThinkingMs);
    bf_d__kv_s(pstOut, ",\"card_json\":", (NULL != pstM->pcCardJson) ? pstM->pcCardJson : "{}");
    bf_d__kv_s(pstOut, ",\"attachments_json\":",
               (NULL != pstM->pcAttachmentsJson) ? pstM->pcAttachmentsJson : "[]");
    (void)bf_jbuf_append_s(pstOut, ",\"attachments\":");
    (void)bf_chat_append_enriched_attachments_json(
        pstOut, (NULL != pstM->pcAttachmentsJson) ? pstM->pcAttachmentsJson : "[]",
        g_stBfChatMgr.acLocalDeviceID);
    bf_d__kv_s(pstOut, ",\"queue_state\":", pcEff);
    bf_d__kv_s(pstOut, ",\"effective_queue_state\":", pcEff);
    (void)bf_jbuf_append_s(pstOut, bCanW ? ",\"can_withdraw\":true" : ",\"can_withdraw\":false");
    (void)bf_jbuf_append_s(pstOut, bCanP ? ",\"can_promote\":true" : ",\"can_promote\":false");
    bf_d__kv_i(pstOut, ",\"reply_to_msg_id\":", pstM->i64ReplyToMsgID);
    bf_d__kv_i(pstOut, ",\"fed_turn_id\":", pstM->i64FedTurnID);
    bf_d__kv_s(pstOut, ",\"fed_turn_uid\":", pstM->acFedTurnUID);
    bf_d__kv_i(pstOut, ",\"turn_id\":", pstM->i64TurnID);
    bf_d__kv_s(pstOut, ",\"turn_uid\":", pstM->acTurnUID);
    bf_d__kv_s(pstOut, ",\"status\":", pstM->acStatus);
    bf_d__kv_i(pstOut, ",\"created_ms\":", pstM->i64CreatedMs);
    bf_d__kv_i(pstOut, ",\"updated_ms\":", pstM->i64UpdatedMs);
    bf_d__kv_s(pstOut, ",\"blocks_json\":", (NULL != pcNormBlk) ? pcNormBlk : "[]");
    bf_d__kv_i(pstOut, ",\"finished_at_ms\":", pstM->i64FinishedAtMs);
    bf_chat_timeline_append_notice_fields(pstOut, &stNotice);
    (void)bf_jbuf_append_c(pstOut, '}');
    if (NULL != pcNormBlk)
      dm_free_tag(pcNormBlk);
  }
  (void)bf_jbuf_append_c(pstOut, ']');
  if (NULL != pstTelOpt)
    bf_d__hist_append_tel(pstOut, pstTelOpt);
  (void)bf_jbuf_append_c(pstOut, '}');
  return (DM_TRUE == pstOut->bOom) ? DM_ALLOC : DM_OK;
}
