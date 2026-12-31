/**
 ******************************************************************************
 * @file    bf_biz_chat_wake_replay.c
 * @brief   BF-1104 重启唤醒持久化续跑（chat_wake_intent + 孤儿 QUEUED 消息重放 +
 *          风暴熔断）与 BF-1106 空闲边界无感自动换班（DB 守卫 + 排空 bPendingAfterTurn）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.wake_replay"

#include "bf_biz_chat_priv.h"
#include "common/bf_common_util.h"
#include "svc/sched/bf_svc_sched.h"

#include <dm.h>
#include <dm/log.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool_t s_abIdleEvalBusy[BF_CHAT_HANDOFF_SLOTS];

void bf_chat__wake_replay_reset_mem(void)
{
  memset(s_abIdleEvalBusy, 0, sizeof(s_abIdleEvalBusy));
  bf_chat__wake_err_retry_cancel_all();
  bf_chat__wake_err_retry_set_backoff_ms(0u, 0u);
}

/* ======================== BF-1104: chat_wake_intent DDL 与读写 ======================== */

int bf_chat__wake_intent_ensure_table_db(dm_in dm_db_st *pstDb)
{
  static const char *const kDdl = "CREATE TABLE IF NOT EXISTS chat_wake_intent ("
                                  "  intent_uid   TEXT    PRIMARY KEY,"
                                  "  conv_id      INTEGER NOT NULL,"
                                  "  bot_id       INTEGER NOT NULL,"
                                  "  kind         TEXT    NOT NULL,"
                                  "  payload_hash TEXT    NOT NULL DEFAULT '',"
                                  "  task_id      INTEGER NOT NULL DEFAULT 0,"
                                  "  retry_count  INTEGER NOT NULL DEFAULT 0,"
                                  "  max_retries  INTEGER NOT NULL DEFAULT 2,"
                                  "  created_ms   INTEGER NOT NULL,"
                                  "  expires_ms   INTEGER NOT NULL,"
                                  "  status       TEXT    NOT NULL DEFAULT 'pending'"
                                  ");"
                                  "CREATE INDEX IF NOT EXISTS idx_chat_wake_intent_pending"
                                  "  ON chat_wake_intent (status, expires_ms);"
                                  "CREATE INDEX IF NOT EXISTS idx_chat_wake_intent_conv_bot"
                                  "  ON chat_wake_intent (conv_id, bot_id, status);";

  if (NULL == pstDb)
  {
    return DM_OK;
  }
  return dm_db_exec(pstDb, kDdl);
}

int bf_chat__wake_intent_record_db(dm_in dm_db_st *pstDb,
                                   dm_in const bf_chat_wake_intent_in_st *pstIn)
{
  dm_stmt_st *pstS = NULL;
  char acUid[96];
  char acRand[BF_CHAT_UID_CAP];
  const char *pcKind = "wake";
  const char *pcHash = "";
  int64 i64Now = 0;
  int64 i64Exp = 0;
  uint32 u32Max = BF_WAKE_INTENT_MAX_RETRIES;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstIn) || (pstIn->i64ConvID <= 0) || (pstIn->i64BotID <= 0))
  {
    return DM_OK;
  }
  iRc = bf_chat__wake_intent_ensure_table_db(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  i64Now = (pstIn->i64NowMs > 0) ? pstIn->i64NowMs : bf_now_utc_ms();
  i64Exp = i64Now + ((pstIn->i64TtlMsOpt > 0) ? pstIn->i64TtlMsOpt : BF_WAKE_INTENT_TTL_MS);
  if (pstIn->u32MaxRetriesOpt > 0u)
  {
    u32Max = pstIn->u32MaxRetriesOpt;
  }
  if ((NULL != pstIn->pcKind) && ('\0' != pstIn->pcKind[0]))
  {
    pcKind = pstIn->pcKind;
  }
  if (NULL != pstIn->pcPayloadHashOpt)
  {
    pcHash = pstIn->pcPayloadHashOpt;
  }

  /* 未指定显式 intent_uid 时按 (conv_id, bot_id, kind, task_id) 合并刷活，防热路径表膨胀 */
  if ((NULL == pstIn->pcIntentUidOpt) || ('\0' == pstIn->pcIntentUidOpt[0]))
  {
    if (DM_OK == dm_db_prep(pstDb,
                            "UPDATE chat_wake_intent SET expires_ms=MAX(expires_ms,?1) "
                            "WHERE status='pending' AND conv_id=?2 AND bot_id=?3 "
                            "AND kind=?4 AND task_id=?5 AND expires_ms>?6;",
                            &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, i64Exp);
      (void)dm_db_bind_int64(pstS, 2, pstIn->i64ConvID);
      (void)dm_db_bind_int64(pstS, 3, pstIn->i64BotID);
      (void)dm_db_bind_text(pstS, 4, pcKind, -1);
      (void)dm_db_bind_int64(pstS, 5, pstIn->i64TaskID);
      (void)dm_db_bind_int64(pstS, 6, i64Now);
      iRc = dm_db_step(pstS);
      dm_db_finalize(pstS);
      pstS = NULL;
      if ((DM_OK == iRc) && (dm_db_changes(pstDb) > 0))
      {
        return DM_OK;
      }
    }
    bf_chat__gen_uuid(acRand, sizeof(acRand));
    (void)snprintf(acUid, sizeof(acUid), "wake:%lld:%lld:%.36s", (long long)pstIn->i64ConvID,
                   (long long)pstIn->i64BotID, acRand);
  }
  else
  {
    bf_chat__copy_str(acUid, sizeof(acUid), pstIn->pcIntentUidOpt);
  }

  iRc = dm_db_prep(pstDb,
                   "INSERT OR IGNORE INTO chat_wake_intent "
                   "(intent_uid,conv_id,bot_id,kind,payload_hash,task_id,"
                   "retry_count,max_retries,created_ms,expires_ms,status) "
                   "VALUES (?1,?2,?3,?4,?5,?6,0,?7,?8,?9,'pending');",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, acUid, -1);
  (void)dm_db_bind_int64(pstS, 2, pstIn->i64ConvID);
  (void)dm_db_bind_int64(pstS, 3, pstIn->i64BotID);
  (void)dm_db_bind_text(pstS, 4, pcKind, -1);
  (void)dm_db_bind_text(pstS, 5, pcHash, -1);
  (void)dm_db_bind_int64(pstS, 6, pstIn->i64TaskID);
  (void)dm_db_bind_int(pstS, 7, (int)u32Max);
  (void)dm_db_bind_int64(pstS, 8, i64Now);
  (void)dm_db_bind_int64(pstS, 9, i64Exp);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  return iRc;
}

void bf_chat__wake_intent_ack_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID, dm_in int64 i64BotID)
{
  dm_stmt_st *pstS = NULL;

  if ((NULL == pstDb) || ((i64ConvID <= 0) && (i64BotID <= 0)))
  {
    return;
  }
  if (DM_OK != bf_chat__wake_intent_ensure_table_db(pstDb))
  {
    return;
  }
  if ((i64ConvID > 0) && (i64BotID > 0))
  {
    if (DM_OK == dm_db_prep(pstDb,
                            "UPDATE chat_wake_intent SET status='acked' "
                            "WHERE status='pending' AND conv_id=?1 AND bot_id=?2;",
                            &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, i64ConvID);
      (void)dm_db_bind_int64(pstS, 2, i64BotID);
      (void)dm_db_step(pstS);
      dm_db_finalize(pstS);
    }
    return;
  }
  if (i64ConvID > 0)
  {
    if (DM_OK == dm_db_prep(pstDb,
                            "UPDATE chat_wake_intent SET status='acked' "
                            "WHERE status='pending' AND conv_id=?1;",
                            &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, i64ConvID);
      (void)dm_db_step(pstS);
      dm_db_finalize(pstS);
    }
  }
  else
  {
    if (DM_OK == dm_db_prep(pstDb,
                            "UPDATE chat_wake_intent SET status='acked' "
                            "WHERE status='pending' AND bot_id=?1;",
                            &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, i64BotID);
      (void)dm_db_step(pstS);
      dm_db_finalize(pstS);
    }
  }
}

void bf_chat__wake_intent_on_admit_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                      dm_in int64 i64BotID, dm_in bf_chat_mb_intent_en eIntent,
                                      dm_in bf_chat_mb_action_en eAct)
{
  bf_chat_wake_intent_in_st stWi;

  if ((NULL == pstDb) || (i64ConvID <= 0) || (i64BotID <= 0))
  {
    return;
  }
  if ((BF_MB_ACT_COALESCE_UNREAD == eAct) || (BF_MB_ACT_BUSY_ACTIVE == eAct))
  {
    memset(&stWi, 0, sizeof(stWi));
    stWi.i64ConvID = i64ConvID;
    stWi.i64BotID = i64BotID;
    stWi.pcKind = (BF_MB_INTENT_HUMAN_SEND == eIntent) ? "human_queued" : "wake_coalesced";
    (void)bf_chat__wake_intent_record_db(pstDb, &stWi);
    return;
  }
  if ((BF_MB_ACT_LAUNCH == eAct) && (BF_MB_INTENT_BOOT_RESUME != eIntent))
  {
    bf_chat__wake_intent_ack_db(pstDb, i64ConvID, i64BotID);
  }
}

/* ======================== BF-1104: 终态判断与断电重放采集 ======================== */

bool_t bf_chat__wake_replay_task_is_terminal_db(dm_in dm_db_st *pstDb, dm_in int64 i64TaskID)
{
  dm_stmt_st *pstS = NULL;
  bool_t bTerm = DM_FALSE;

  if ((NULL == pstDb) || (i64TaskID <= 0))
  {
    return DM_FALSE;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT 1 FROM task_item WHERE id=?1 "
                          "AND status IN ('REVIEW','DONE','ACCEPTED','CANCELLED') LIMIT 1;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64TaskID);
    bTerm = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
  }
  return bTerm;
}

static bool_t bf_wake__db_has_newer_done_turn(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                              dm_in int64 i64BotID, dm_in int64 i64SinceMs)
{
  dm_stmt_st *pstS = NULL;
  bool_t bDone = DM_FALSE;

  if ((NULL == pstDb) || (i64ConvID <= 0) || (i64BotID <= 0))
  {
    return DM_FALSE;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT 1 FROM chat_turn WHERE conv_id=?1 AND bot_id=?2 "
                          "AND status='done' AND COALESCE(NULLIF(finished_ms,0),started_ms)>=?3 "
                          "LIMIT 1;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64ConvID);
    (void)dm_db_bind_int64(pstS, 2, i64BotID);
    (void)dm_db_bind_int64(pstS, 3, i64SinceMs);
    bDone = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
  }
  return bDone;
}

static void bf_wake__db_set_intent_status(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                          dm_in const char *pcStatus)
{
  dm_stmt_st *pstS = NULL;
  if ((NULL == pstDb) || (NULL == pcUid) || ('\0' == pcUid[0]) || (NULL == pcStatus))
  {
    return;
  }
  if (DM_OK ==
      dm_db_prep(pstDb, "UPDATE chat_wake_intent SET status=?1 WHERE intent_uid=?2;", &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcStatus, -1);
    (void)dm_db_bind_text(pstS, 2, pcUid, -1);
    (void)dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
}

static bool_t bf_wake__cand_exists(dm_in const bf_chat_wake_replay_cand_st *pastOut,
                                   dm_in uint32 u32Cnt, dm_in int64 i64ConvID, dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if ((pastOut[u32I].i64ConvID == i64ConvID) && (pastOut[u32I].i64BotID == i64BotID))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf_wake__intent_blocked_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid)
{
  dm_stmt_st *pstS = NULL;
  bool_t bBlocked = DM_FALSE;

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT status, retry_count, max_retries FROM chat_wake_intent "
                          "WHERE intent_uid=?1 LIMIT 1;",
                          &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcSt = dm_db_col_text(pstS, 0);
      int iRetry = dm_db_col_int(pstS, 1);
      int iMax = dm_db_col_int(pstS, 2);
      if ((NULL == pcSt) || (0 != strcmp(pcSt, "pending")) || (iRetry >= iMax))
      {
        bBlocked = DM_TRUE;
      }
    }
    dm_db_finalize(pstS);
  }
  return bBlocked;
}

static void bf_wake__collect_pending_intents_db(dm_in dm_db_st *pstDb, dm_in int64 i64NowMs,
                                                dm_out bf_chat_wake_replay_cand_st *pastOut,
                                                dm_in uint32 u32Cap, dm_io uint32 *pu32Cnt)
{
  static const char *const kSql =
      "SELECT w.intent_uid,w.conv_id,w.bot_id,w.kind,w.task_id,w.created_ms,"
      "COALESCE(b.bot_uid,''),COALESCE(c.conv_uid,''),COALESCE(b.exec_device_id,'') "
      "FROM chat_wake_intent w JOIN chat_conv c ON c.id=w.conv_id "
      "LEFT JOIN chat_bot b ON b.id=w.bot_id "
      "WHERE w.status='pending' AND w.expires_ms>?1 AND w.retry_count<w.max_retries "
      "AND c.dissolved=0 AND w.bot_id>0 "
      "ORDER BY w.created_ms ASC,w.intent_uid ASC LIMIT 64;";
  dm_stmt_st *pstS = NULL;

  if (DM_OK != dm_db_prep(pstDb, kSql, &pstS))
  {
    return;
  }
  (void)dm_db_bind_int64(pstS, 1, i64NowMs);
  while ((DM_DB_ROW == dm_db_step(pstS)) && (*pu32Cnt < u32Cap))
  {
    const char *pcUid = dm_db_col_text(pstS, 0);
    int64 i64Conv = dm_db_col_int64(pstS, 1);
    int64 i64Bot = dm_db_col_int64(pstS, 2);
    int64 i64Task = dm_db_col_int64(pstS, 4);
    int64 i64Crt = dm_db_col_int64(pstS, 5);

    if (bf_wake__db_has_newer_done_turn(pstDb, i64Conv, i64Bot, i64Crt) ||
        bf_chat__wake_replay_task_is_terminal_db(pstDb, i64Task))
    {
      bf_wake__db_set_intent_status(pstDb, pcUid, "acked");
      continue;
    }
    if (bf_wake__cand_exists(pastOut, *pu32Cnt, i64Conv, i64Bot))
    {
      continue;
    }
    {
      bf_chat_wake_replay_cand_st *pstC = &pastOut[(*pu32Cnt)++];
      memset(pstC, 0, sizeof(*pstC));
      pstC->i64ConvID = i64Conv;
      pstC->i64BotID = i64Bot;
      pstC->i64TaskID = i64Task;
      bf_chat__copy_str(pstC->acIntentUid, sizeof(pstC->acIntentUid), pcUid);
      bf_chat__copy_str(pstC->acKind, sizeof(pstC->acKind), dm_db_col_text(pstS, 3));
      bf_chat__copy_str(pstC->acBotUID, sizeof(pstC->acBotUID), dm_db_col_text(pstS, 6));
      bf_chat__copy_str(pstC->acConvUID, sizeof(pstC->acConvUID), dm_db_col_text(pstS, 7));
      bf_chat__copy_str(pstC->acExecDeviceID, sizeof(pstC->acExecDeviceID),
                        dm_db_col_text(pstS, 8));
      bf_chat__copy_str(pstC->acFedIdsJson, sizeof(pstC->acFedIdsJson), "[]");
    }
  }
  dm_db_finalize(pstS);
}

static void bf_wake__collect_orphan_queued_db(dm_in dm_db_st *pstDb, dm_in int64 i64NowMs,
                                              dm_out bf_chat_wake_replay_cand_st *pastOut,
                                              dm_in uint32 u32Cap, dm_io uint32 *pu32Cnt)
{
  static const char *const kSql =
      "SELECT m.id,m.conv_id,COALESCE(cm.bot_id,0),m.created_ms,"
      "COALESCE(b.bot_uid,''),COALESCE(c.conv_uid,''),COALESCE(b.exec_device_id,'') "
      "FROM chat_msg m JOIN chat_conv c ON c.id=m.conv_id "
      "JOIN chat_conv_member cm ON cm.conv_id=m.conv_id "
      "LEFT JOIN chat_bot b ON b.id=cm.bot_id "
      "WHERE m.queue_state='QUEUED' AND c.dissolved=0 AND c.kind!='group' "
      "AND m.created_ms>0 AND m.created_ms>=?1 AND cm.bot_id>0 "
      "AND m.sender_bot_id!=cm.bot_id "
      "ORDER BY m.created_ms ASC,m.id ASC LIMIT 64;";
  dm_stmt_st *pstS = NULL;

  if ((*pu32Cnt >= u32Cap) || (DM_OK != dm_db_prep(pstDb, kSql, &pstS)))
  {
    return;
  }
  (void)dm_db_bind_int64(pstS, 1, i64NowMs - BF_WAKE_INTENT_TTL_MS);
  while ((DM_DB_ROW == dm_db_step(pstS)) && (*pu32Cnt < u32Cap))
  {
    int64 i64Msg = dm_db_col_int64(pstS, 0);
    int64 i64Conv = dm_db_col_int64(pstS, 1);
    int64 i64Bot = dm_db_col_int64(pstS, 2);
    int64 i64Crt = dm_db_col_int64(pstS, 3);
    char acUid[96];
    bf_chat_wake_intent_in_st stWi;

    if (bf_wake__cand_exists(pastOut, *pu32Cnt, i64Conv, i64Bot) ||
        bf_wake__db_has_newer_done_turn(pstDb, i64Conv, i64Bot, i64Crt))
    {
      continue;
    }
    (void)snprintf(acUid, sizeof(acUid), "orphan_qmsg:%lld:%lld:%lld", (long long)i64Conv,
                   (long long)i64Bot, (long long)i64Msg);
    if (bf_wake__intent_blocked_db(pstDb, acUid))
    {
      continue;
    }
    memset(&stWi, 0, sizeof(stWi));
    stWi.pcIntentUidOpt = acUid;
    stWi.i64ConvID = i64Conv;
    stWi.i64BotID = i64Bot;
    stWi.pcKind = "orphan_queued_msg";
    stWi.i64NowMs = i64Crt;
    stWi.i64TtlMsOpt = BF_WAKE_INTENT_TTL_MS;
    stWi.u32MaxRetriesOpt = BF_WAKE_INTENT_MAX_RETRIES;
    (void)bf_chat__wake_intent_record_db(pstDb, &stWi);
    {
      bf_chat_wake_replay_cand_st *pstC = &pastOut[(*pu32Cnt)++];
      memset(pstC, 0, sizeof(*pstC));
      pstC->i64ConvID = i64Conv;
      pstC->i64BotID = i64Bot;
      pstC->i64MsgID = i64Msg;
      bf_chat__copy_str(pstC->acIntentUid, sizeof(pstC->acIntentUid), acUid);
      bf_chat__copy_str(pstC->acKind, sizeof(pstC->acKind), "orphan_queued_msg");
      bf_chat__copy_str(pstC->acBotUID, sizeof(pstC->acBotUID), dm_db_col_text(pstS, 4));
      bf_chat__copy_str(pstC->acConvUID, sizeof(pstC->acConvUID), dm_db_col_text(pstS, 5));
      bf_chat__copy_str(pstC->acExecDeviceID, sizeof(pstC->acExecDeviceID),
                        dm_db_col_text(pstS, 6));
      (void)snprintf(pstC->acFedIdsJson, sizeof(pstC->acFedIdsJson), "[%lld]", (long long)i64Msg);
    }
  }
  dm_db_finalize(pstS);
}

uint32 bf_chat__wake_replay_collect_db(dm_in dm_db_st *pstDb, dm_in int64 i64NowMs,
                                       dm_out bf_chat_wake_replay_cand_st *pastOut,
                                       dm_in uint32 u32Cap)
{
  dm_stmt_st *pstS = NULL;
  uint32 u32EffCap = (u32Cap > BF_WAKE_REPLAY_MAX_BOOT) ? BF_WAKE_REPLAY_MAX_BOOT : u32Cap;
  uint32 u32Cnt = 0u;

  if ((NULL == pstDb) || (NULL == pastOut) || (0u == u32EffCap))
  {
    return 0u;
  }
  if (DM_OK != bf_chat__wake_intent_ensure_table_db(pstDb))
  {
    return 0u;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "UPDATE chat_wake_intent SET status='expired' "
                          "WHERE status='pending' AND expires_ms<=?1;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64NowMs);
    (void)dm_db_step(pstS);
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  (void)dm_db_exec(pstDb, "UPDATE chat_wake_intent SET status='exhausted' "
                          "WHERE status='pending' AND retry_count>=max_retries;");

  bf_wake__collect_pending_intents_db(pstDb, i64NowMs, pastOut, u32EffCap, &u32Cnt);
  bf_wake__collect_orphan_queued_db(pstDb, i64NowMs, pastOut, u32EffCap, &u32Cnt);
  return u32Cnt;
}

bool_t bf_chat__wake_replay_claim_db(dm_in dm_db_st *pstDb, dm_in const char *pcIntentUid,
                                     dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                     dm_in int64 i64NowMs)
{
  dm_stmt_st *pstS = NULL;
  int iRetry = 0;
  int iMax = 0;
  int64 i64Exp = 0;
  int64 i64Task = 0;
  int64 i64Crt = 0;
  char acStatus[24] = "";
  bool_t bFound = DM_FALSE;

  if ((NULL == pstDb) || (NULL == pcIntentUid) || ('\0' == pcIntentUid[0]))
  {
    return DM_FALSE;
  }
  if (DM_OK != bf_chat__wake_intent_ensure_table_db(pstDb))
  {
    return DM_FALSE;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT retry_count,max_retries,expires_ms,status,task_id,created_ms "
                          "FROM chat_wake_intent WHERE intent_uid=?1 LIMIT 1;",
                          &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcIntentUid, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      bFound = DM_TRUE;
      iRetry = dm_db_col_int(pstS, 0);
      iMax = dm_db_col_int(pstS, 1);
      i64Exp = dm_db_col_int64(pstS, 2);
      bf_chat__copy_str(acStatus, sizeof(acStatus), dm_db_col_text(pstS, 3));
      i64Task = dm_db_col_int64(pstS, 4);
      i64Crt = dm_db_col_int64(pstS, 5);
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if ((!bFound) || (0 != strcmp(acStatus, "pending")))
  {
    return DM_FALSE;
  }
  if (i64Exp <= i64NowMs)
  {
    bf_wake__db_set_intent_status(pstDb, pcIntentUid, "expired");
    return DM_FALSE;
  }
  if (iRetry >= iMax)
  {
    bf_wake__db_set_intent_status(pstDb, pcIntentUid, "exhausted");
    return DM_FALSE;
  }
  if (bf_wake__db_has_newer_done_turn(pstDb, i64ConvID, i64BotID, i64Crt) ||
      bf_chat__wake_replay_task_is_terminal_db(pstDb, i64Task))
  {
    bf_wake__db_set_intent_status(pstDb, pcIntentUid, "acked");
    return DM_FALSE;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "UPDATE chat_wake_intent "
                          "SET retry_count=retry_count+1,"
                          "status=CASE WHEN (retry_count+1)>=max_retries "
                          "THEN 'exhausted' ELSE 'pending' END "
                          "WHERE intent_uid=?1 AND status='pending' AND retry_count<max_retries;",
                          &pstS))
  {
    int iRc = DM_OK;
    (void)dm_db_bind_text(pstS, 1, pcIntentUid, -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
    if ((DM_OK == iRc) && (dm_db_changes(pstDb) > 0))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

/* ======================== BF-1106: 空闲边界无感自动换班守卫与驱动 ======================== */

static bool_t bf_handoff__db_row_exists_1i(dm_in dm_db_st *pstDb, dm_in const char *pcSql,
                                           dm_in int64 i64Arg1)
{
  dm_stmt_st *pstS = NULL;
  bool_t bHit = DM_FALSE;

  if (DM_OK == dm_db_prep(pstDb, pcSql, &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64Arg1);
    bHit = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
  }
  return bHit;
}

bool_t bf_chat__handoff_db_can_auto_idle(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                         dm_in int64 i64ConvID)
{
  dm_stmt_st *pstS = NULL;

  if ((NULL == pstDb) || (i64BotID <= 0))
  {
    return DM_FALSE;
  }
  /* 1) 零活跃/取消中轮次 */
  if (bf_handoff__db_row_exists_1i(
          pstDb,
          "SELECT 1 FROM chat_turn WHERE bot_id=?1 "
          "AND status IN ('queued','starting','running','streaming','cancelling') LIMIT 1;",
          i64BotID))
  {
    return DM_FALSE;
  }
  /* 2) 零待发排队消息与未读唤醒 */
  if (bf_handoff__db_row_exists_1i(
          pstDb,
          "SELECT 1 FROM chat_msg m JOIN chat_conv_member cm ON cm.conv_id=m.conv_id "
          "WHERE cm.bot_id=?1 AND m.queue_state='QUEUED' AND m.sender_bot_id!=?1 LIMIT 1;",
          i64BotID))
  {
    return DM_FALSE;
  }
  if ((i64ConvID > 0) &&
      (DM_OK == dm_db_prep(pstDb,
                           "SELECT 1 FROM chat_msg WHERE conv_id=?1 "
                           "AND queue_state='QUEUED' AND sender_bot_id!=?2 LIMIT 1;",
                           &pstS)))
  {
    bool_t bQueued = DM_FALSE;
    (void)dm_db_bind_int64(pstS, 1, i64ConvID);
    (void)dm_db_bind_int64(pstS, 2, i64BotID);
    bQueued = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
    if (bQueued)
    {
      return DM_FALSE;
    }
  }
  if (bf_handoff__db_row_exists_1i(
          pstDb,
          "SELECT 1 FROM chat_unread_pending "
          "WHERE bot_id=?1 AND want_wake=1 AND consumed_turn_id=0 LIMIT 1;",
          i64BotID))
  {
    return DM_FALSE;
  }
  /* 3) 零待批审批（sec_gate_pending 缺表时静默放行） */
  if (bf_handoff__db_row_exists_1i(
          pstDb, "SELECT 1 FROM sec_gate_pending WHERE bot_id=?1 AND status='pending' LIMIT 1;",
          i64BotID))
  {
    return DM_FALSE;
  }
  /* 4) 零在途或返修任务（task_item 缺表时静默放行） */
  if (bf_handoff__db_row_exists_1i(
          pstDb,
          "SELECT 1 FROM task_item WHERE assignee_bot_id=?1 "
          "AND status IN ('DOING','IN_PROGRESS','RUNNING','REWORK','REJECTED') LIMIT 1;",
          i64BotID))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bf_handoff_slot_st *bf_wake__find_handoff_slot(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                                      dm_in bool_t bAlloc,
                                                      dm_out uint32 *pu32IdxOut)
{
  uint32 u32I = 0u;
  int iFree = -1;

  for (u32I = 0u; u32I < BF_CHAT_HANDOFF_SLOTS; u32I++)
  {
    bf_handoff_slot_st *pstS = &g_astHandoffSlots[u32I];
    if (pstS->bUsed && (pstS->i64BotID == i64BotID))
    {
      if (i64ConvID > 0)
      {
        pstS->i64ConvID = i64ConvID;
      }
      if (NULL != pu32IdxOut)
      {
        *pu32IdxOut = u32I;
      }
      return pstS;
    }
    if ((!pstS->bUsed) && (iFree < 0))
    {
      iFree = (int)u32I;
    }
  }
  if ((!bAlloc) || (iFree < 0))
  {
    return NULL;
  }
  memset(&g_astHandoffSlots[iFree], 0, sizeof(g_astHandoffSlots[iFree]));
  g_astHandoffSlots[iFree].bUsed = DM_TRUE;
  g_astHandoffSlots[iFree].i64BotID = i64BotID;
  g_astHandoffSlots[iFree].i64ConvID = i64ConvID;
  bf_chat__copy_str(g_astHandoffSlots[iFree].acWatermarkZone,
                    sizeof(g_astHandoffSlots[iFree].acWatermarkZone), "GREEN");
  if (NULL != pu32IdxOut)
  {
    *pu32IdxOut = (uint32)iFree;
  }
  return &g_astHandoffSlots[iFree];
}

typedef struct bf_handoff_idle_eval_job
{
  uint32 u32SlotIdx;
  int64 i64BotID;
  int64 i64ConvID;
  uint64 u64UsedTokens;
  uint64 u64ContextWindow;
  uint32 u32RedPctStreak;
  uint32 u32DbCompactCnt;
  bool_t bCanAutoIdle;
  char acReason[48];
  char acOldSessID[128];
} bf_handoff_idle_eval_job_st;

static int bf_handoff__idle_eval_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_handoff_idle_eval_job_st *pstJ = (bf_handoff_idle_eval_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;

  pstJ->bCanAutoIdle = bf_chat__handoff_db_can_auto_idle(pstDb, pstJ->i64BotID, pstJ->i64ConvID);
  if (DM_FALSE == pstJ->bCanAutoIdle)
  {
    return DM_OK;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT conv_id, COALESCE(native_sess_id,''), COALESCE(compact_count,0) "
                          "FROM chat_session_ref WHERE bot_id=?1 ORDER BY updated_ms DESC LIMIT 1;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, pstJ->i64BotID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      if (pstJ->i64ConvID <= 0)
      {
        pstJ->i64ConvID = dm_db_col_int64(pstS, 0);
      }
      if ('\0' == pstJ->acOldSessID[0])
      {
        bf_chat__copy_str(pstJ->acOldSessID, sizeof(pstJ->acOldSessID), dm_db_col_text(pstS, 1));
      }
      if (dm_db_col_int(pstS, 2) > 0)
      {
        pstJ->u32DbCompactCnt = (uint32)dm_db_col_int(pstS, 2);
      }
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if ((pstJ->i64ConvID <= 0) &&
      (DM_OK == dm_db_prep(pstDb,
                           "SELECT conv_id FROM chat_turn WHERE bot_id=?1 "
                           "ORDER BY id DESC LIMIT 1;",
                           &pstS)))
  {
    (void)dm_db_bind_int64(pstS, 1, pstJ->i64BotID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      pstJ->i64ConvID = dm_db_col_int64(pstS, 0);
    }
    dm_db_finalize(pstS);
  }
  return DM_OK;
}

static void bf_handoff__idle_eval_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_handoff_idle_eval_job_st *pstJ = (bf_handoff_idle_eval_job_st *)pvUser;
  bf_handoff_slot_st *pstS = NULL;
  bf_chat_handoff_eval_in_st stIn;
  bf_chat_handoff_eval_out_st stOut;

  if (pstJ->u32SlotIdx < BF_CHAT_HANDOFF_SLOTS)
  {
    s_abIdleEvalBusy[pstJ->u32SlotIdx] = DM_FALSE;
  }
  if ((DM_OK != iRc) || (!g_stBfChatMgr.bInited) || (DM_FALSE == pstJ->bCanAutoIdle) ||
      (pstJ->i64ConvID <= 0) || bf_chat__cache_bot_has_active_turn(pstJ->i64BotID, NULL) ||
      bf_chat_mailbox_is_bot_busy(pstJ->i64BotID, NULL, NULL) ||
      bf_chat_mailbox_is_launch_reserved(pstJ->i64BotID))
  {
    dm_free_tag(pstJ);
    return;
  }
  pstS = bf_wake__find_handoff_slot(pstJ->i64BotID, pstJ->i64ConvID, DM_FALSE, NULL);
  if ((NULL == pstS) || (DM_TRUE == pstS->bHandoffInFlight) || (NULL != pstS->pstDeferred))
  {
    dm_free_tag(pstJ);
    return;
  }
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64BotID = pstJ->i64BotID;
  stIn.i64ConvID = pstJ->i64ConvID;
  stIn.u32ContextPct = pstS->u32LastContextPct;
  stIn.u32CompactCount = (pstJ->u32DbCompactCnt > pstS->u32CompactCount) ? pstJ->u32DbCompactCnt
                                                                         : pstS->u32CompactCount;
  stIn.u64UsedTokens = pstJ->u64UsedTokens;
  stIn.u64ContextWindow = pstJ->u64ContextWindow;
  stIn.bIsIdleBoundary = DM_TRUE;
  stIn.bTaskBoundary = DM_TRUE;
  stIn.bHasPendingApproval = DM_FALSE;
  if ((pstJ->u32RedPctStreak >= 2u) && (pstS->u32HighPctStreak == 0u))
  {
    pstS->u32HighPctStreak = 1u;
  }
  if (DM_OK == bf_chat_handoff_evaluate(&stIn, &stOut))
  {
    if (BF_HANDOFF_ACT_AUTO_HANDOFF == stOut.eAction)
    {
      bf_chat_handoff_trigger_in_st stTrig;
      pstS->bPendingAfterTurn = DM_FALSE;
      memset(&stTrig, 0, sizeof(stTrig));
      stTrig.i64BotID = pstJ->i64BotID;
      stTrig.i64ConvID = pstJ->i64ConvID;
      stTrig.pcReasonOpt = ('\0' != pstJ->acReason[0]) ? pstJ->acReason : stOut.acReason;
      stTrig.pcOldSessOpt = pstJ->acOldSessID;
      stTrig.u64BeforeTokens = pstJ->u64UsedTokens;
      stTrig.u64ContextWindow = pstJ->u64ContextWindow;
      (void)bf_chat_handoff_trigger(&stTrig, NULL, NULL);
    }
    else if ((BF_HANDOFF_ACT_NONE == stOut.eAction) ||
             (BF_HANDOFF_ACT_CIRCUIT_OPEN == stOut.eAction) ||
             (0 == strcmp(stOut.acGuardCode, "G3")) || (0 == strcmp(stOut.acGuardCode, "G4")))
    {
      pstS->bPendingAfterTurn = DM_FALSE;
    }
  }
  dm_free_tag(pstJ);
}

static bool_t bf_handoff__slot_needs_idle_eval(dm_in const bf_handoff_slot_st *pstS,
                                               dm_in bool_t bForceEval)
{
  if (NULL == pstS)
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == bForceEval) || (DM_TRUE == pstS->bPendingAfterTurn) ||
      (pstS->u32CompactCount >= BF_CHAT_HANDOFF_COMPACT_YELLOW) ||
      (pstS->u32LastContextPct >= 80u) || (pstS->u32HighPctStreak >= 2u) ||
      (0 == strcmp(pstS->acWatermarkZone, "RED")) || (0 == strcmp(pstS->acWatermarkZone, "YELLOW")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

void bf_chat__handoff_on_boundary_ev(dm_in const bf_chat_handoff_idle_ev_st *pstEv)
{
  bf_handoff_slot_st *pstS = NULL;
  bf_handoff_idle_eval_job_st *pstJ = NULL;
  uint32 u32Idx = 0u;

  if ((NULL == pstEv) || (pstEv->i64BotID <= 0) || (!g_stBfChatMgr.bInited))
  {
    return;
  }
  pstS = bf_wake__find_handoff_slot(pstEv->i64BotID, pstEv->i64ConvID, pstEv->bForceEval, &u32Idx);
  if (NULL == pstS)
  {
    return;
  }
  if (pstEv->u32ContextPct > 0u)
  {
    pstS->u32LastContextPct = pstEv->u32ContextPct;
  }
  if (pstEv->u32CompactCount > pstS->u32CompactCount)
  {
    pstS->u32CompactCount = pstEv->u32CompactCount;
  }
  if ((DM_TRUE == pstS->bHandoffInFlight) || (NULL != pstS->pstDeferred) ||
      (DM_TRUE == s_abIdleEvalBusy[u32Idx]) ||
      bf_chat__cache_bot_has_active_turn(pstEv->i64BotID, NULL) ||
      bf_chat_mailbox_is_bot_busy(pstEv->i64BotID, NULL, NULL) ||
      bf_chat_mailbox_is_launch_reserved(pstEv->i64BotID) ||
      (!bf_handoff__slot_needs_idle_eval(pstS, pstEv->bForceEval)))
  {
    return;
  }
  pstJ = (bf_handoff_idle_eval_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return;
  }
  pstJ->u32SlotIdx = u32Idx;
  pstJ->i64BotID = pstEv->i64BotID;
  pstJ->i64ConvID = (pstEv->i64ConvID > 0) ? pstEv->i64ConvID : pstS->i64ConvID;
  pstJ->u64UsedTokens = pstEv->u64UsedTokens;
  pstJ->u64ContextWindow = pstEv->u64ContextWindow;
  pstJ->u32RedPctStreak = pstEv->u32RedPctStreak;
  bf_chat__copy_str(pstJ->acReason, sizeof(pstJ->acReason), pstEv->acReason);
  bf_chat__copy_str(pstJ->acOldSessID, sizeof(pstJ->acOldSessID), pstEv->acOldSessID);
  s_abIdleEvalBusy[u32Idx] = DM_TRUE;
  if (DM_OK != dm_db_submit(bf_handoff__idle_eval_db_job, bf_handoff__idle_eval_done, pstJ))
  {
    s_abIdleEvalBusy[u32Idx] = DM_FALSE;
    dm_free_tag(pstJ);
  }
}

void bf_chat__handoff_on_idle_settled(dm_in int64 i64BotID, dm_in int64 i64ConvID)
{
  bf_chat_handoff_idle_ev_st stEv;
  memset(&stEv, 0, sizeof(stEv));
  stEv.i64BotID = i64BotID;
  stEv.i64ConvID = i64ConvID;
  bf_chat__handoff_on_boundary_ev(&stEv);
}

void bf_chat__handoff_sync_metrics(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in uint32 u32Pct,
                                   dm_in uint32 u32CompactCnt, dm_in uint32 u32RedStreak)
{
  bf_handoff_slot_st *pstS = NULL;

  if (i64BotID <= 0)
  {
    return;
  }
  pstS = bf_wake__find_handoff_slot(i64BotID, i64ConvID, DM_TRUE, NULL);
  if (NULL == pstS)
  {
    return;
  }
  if (u32Pct > 0u)
  {
    pstS->u32LastContextPct = u32Pct;
  }
  if (u32CompactCnt > pstS->u32CompactCount)
  {
    pstS->u32CompactCount = u32CompactCnt;
  }
  if (u32RedStreak > pstS->u32HighPctStreak)
  {
    pstS->u32HighPctStreak = u32RedStreak;
  }
}

void bf_chat__handoff_trigger_idle_eval(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                        dm_in uint64 u64UsedTok, dm_in uint64 u64CtxWin,
                                        dm_in const char *pcReasonOpt)
{
  bf_chat_handoff_idle_ev_st stEv;
  bf_handoff_slot_st *pstS = NULL;

  if (i64BotID <= 0)
  {
    return;
  }
  memset(&stEv, 0, sizeof(stEv));
  stEv.i64BotID = i64BotID;
  stEv.i64ConvID = i64ConvID;
  stEv.u64UsedTokens = u64UsedTok;
  stEv.u64ContextWindow = u64CtxWin;
  stEv.bForceEval = DM_TRUE;
  pstS = bf_wake__find_handoff_slot(i64BotID, i64ConvID, DM_FALSE, NULL);
  if (NULL != pstS)
  {
    stEv.u32ContextPct = pstS->u32LastContextPct;
    stEv.u32CompactCount = pstS->u32CompactCount;
    stEv.u32RedPctStreak = pstS->u32HighPctStreak;
  }
  bf_chat__copy_str(stEv.acReason, sizeof(stEv.acReason), (NULL != pcReasonOpt) ? pcReasonOpt : "");
  bf_chat__handoff_on_boundary_ev(&stEv);
}

/* ======================== BF-1170 Option A: 瞬态错误后有界跨会话唤醒重试 ========================
 */

#define BF_WAKE_ERR_RETRY_SLOTS 64u
#define BF_WAKE_ERR_RETRY_DELAY1_DEF_MS 5000u
#define BF_WAKE_ERR_RETRY_DELAY2_DEF_MS 15000u

typedef struct bf_wake_err_retry_slot
{
  bool_t bUsed;
  int64 i64BotID;
  int64 i64ConvID;
  int64 i64ErroredConvID;
  uint32 u32SchedJobID;
  uint32 u32Attempt;
  uint32 u32ConsecFired;
  uint32 u32Epoch;
  char acIntentUid[96];
  char acSchedKey[64];
} bf_wake_err_retry_slot_st;

static bf_wake_err_retry_slot_st s_astErrRetry[BF_WAKE_ERR_RETRY_SLOTS];
static uint32 s_u32ErrRetryDelay1Ms = BF_WAKE_ERR_RETRY_DELAY1_DEF_MS;
static uint32 s_u32ErrRetryDelay2Ms = BF_WAKE_ERR_RETRY_DELAY2_DEF_MS;

void bf_chat__wake_err_retry_set_backoff_ms(dm_in uint32 u32FirstMs, dm_in uint32 u32SecondMs)
{
  s_u32ErrRetryDelay1Ms = (u32FirstMs > 0u) ? u32FirstMs : BF_WAKE_ERR_RETRY_DELAY1_DEF_MS;
  s_u32ErrRetryDelay2Ms = (u32SecondMs > 0u) ? u32SecondMs : BF_WAKE_ERR_RETRY_DELAY2_DEF_MS;
}

bool_t bf_chat__is_transient_turn_error(dm_in const char *pcErrText)
{
  static const char *const kNonTrans[] = {"401",
                                          "403",
                                          "400",
                                          "invalid_request",
                                          "invalid api",
                                          "invalid_api",
                                          "unauthorized",
                                          "forbidden",
                                          "permission",
                                          "quota_exhausted",
                                          "insufficient_quota",
                                          "billing",
                                          "fatal",
                                          "bad request",
                                          "bad_request",
                                          "authentication",
                                          "model_not_found",
                                          "context_length_exceeded"};
  static const char *const kTrans[] = {"429",
                                       "rate limit",
                                       "rate_limit",
                                       "ratelimit",
                                       "too many requests",
                                       "timeout",
                                       "timed out",
                                       "timed_out",
                                       "502",
                                       "503",
                                       "504",
                                       "overloaded",
                                       "network",
                                       "connection",
                                       "disconnected",
                                       "econnreset",
                                       "econnrefused",
                                       "etimedout",
                                       "epipe",
                                       "temporarily unavailable",
                                       "service unavailable",
                                       "bad gateway",
                                       "gateway timeout",
                                       "try again",
                                       "transient",
                                       "socket hang up",
                                       "broken pipe"};
  uint32 u32I = 0u;

  if ((NULL == pcErrText) || ('\0' == pcErrText[0]))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(kNonTrans); u32I++)
  {
    if (bf_contains_ci(pcErrText, kNonTrans[u32I]))
    {
      return DM_FALSE;
    }
  }
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(kTrans); u32I++)
  {
    if (bf_contains_ci(pcErrText, kTrans[u32I]))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bf_wake_err_retry_slot_st *bf_wake__err_retry_find(dm_in int64 i64BotID, dm_in bool_t bAlloc,
                                                          dm_out uint32 *pu32IdxOut)
{
  uint32 u32I = 0u;
  int iFree = -1;

  for (u32I = 0u; u32I < BF_WAKE_ERR_RETRY_SLOTS; u32I++)
  {
    if (s_astErrRetry[u32I].bUsed && (s_astErrRetry[u32I].i64BotID == i64BotID))
    {
      if (NULL != pu32IdxOut)
      {
        *pu32IdxOut = u32I;
      }
      return &s_astErrRetry[u32I];
    }
    if ((!s_astErrRetry[u32I].bUsed) && (iFree < 0))
    {
      iFree = (int)u32I;
    }
  }
  if ((!bAlloc) || (iFree < 0))
  {
    return NULL;
  }
  memset(&s_astErrRetry[iFree], 0, sizeof(s_astErrRetry[iFree]));
  s_astErrRetry[iFree].bUsed = DM_TRUE;
  s_astErrRetry[iFree].i64BotID = i64BotID;
  if (NULL != pu32IdxOut)
  {
    *pu32IdxOut = (uint32)iFree;
  }
  return &s_astErrRetry[iFree];
}

void bf_chat__wake_err_retry_cancel(dm_in int64 i64BotID)
{
  bf_wake_err_retry_slot_st *pstS = NULL;

  if (i64BotID <= 0)
  {
    return;
  }
  pstS = bf_wake__err_retry_find(i64BotID, DM_FALSE, NULL);
  if (NULL == pstS)
  {
    return;
  }
  pstS->u32Epoch++;
  if (0u != pstS->u32SchedJobID)
  {
    (void)sched_cancel(pstS->u32SchedJobID);
    pstS->u32SchedJobID = 0u;
  }
  if ('\0' != pstS->acSchedKey[0])
  {
    (void)sched_cancel_key(pstS->acSchedKey);
  }
  pstS->i64ConvID = 0;
  pstS->acIntentUid[0] = '\0';
}

void bf_chat__wake_err_retry_reset_bot(dm_in int64 i64BotID)
{
  bf_wake_err_retry_slot_st *pstS = NULL;

  if (i64BotID <= 0)
  {
    return;
  }
  bf_chat__wake_err_retry_cancel(i64BotID);
  pstS = bf_wake__err_retry_find(i64BotID, DM_FALSE, NULL);
  if (NULL != pstS)
  {
    pstS->u32ConsecFired = 0u;
    pstS->bUsed = DM_FALSE;
  }
}

void bf_chat__wake_err_retry_cancel_all(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_WAKE_ERR_RETRY_SLOTS; u32I++)
  {
    if (!s_astErrRetry[u32I].bUsed)
    {
      continue;
    }
    if (0u != s_astErrRetry[u32I].u32SchedJobID)
    {
      (void)sched_cancel(s_astErrRetry[u32I].u32SchedJobID);
    }
    if ('\0' != s_astErrRetry[u32I].acSchedKey[0])
    {
      (void)sched_cancel_key(s_astErrRetry[u32I].acSchedKey);
    }
  }
  memset(s_astErrRetry, 0, sizeof(s_astErrRetry));
}

bool_t bf_chat__wake_err_find_pending_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                         dm_in int64 i64ErroredConvID, dm_in int64 i64NowMs,
                                         dm_out bf_chat_wake_err_retry_req_st *pstOut)
{
  static const char *const kSql =
      "SELECT w.intent_uid,w.conv_id,w.retry_count,w.task_id,w.created_ms "
      "FROM chat_wake_intent w JOIN chat_conv c ON c.id=w.conv_id "
      "WHERE w.bot_id=?1 AND w.conv_id!=?2 AND w.status='pending' "
      "AND w.kind='wake_coalesced' AND w.retry_count<w.max_retries "
      "AND w.expires_ms>?3 AND c.dissolved=0 "
      "ORDER BY w.created_ms ASC,w.intent_uid ASC LIMIT 8;";
  dm_stmt_st *pstS = NULL;
  bool_t bFound = DM_FALSE;

  if ((NULL == pstDb) || (NULL == pstOut) || (i64BotID <= 0))
  {
    return DM_FALSE;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  if (DM_OK != bf_chat__wake_intent_ensure_table_db(pstDb))
  {
    return DM_FALSE;
  }
  if (DM_OK != dm_db_prep(pstDb, kSql, &pstS))
  {
    return DM_FALSE;
  }
  (void)dm_db_bind_int64(pstS, 1, i64BotID);
  (void)dm_db_bind_int64(pstS, 2, i64ErroredConvID);
  (void)dm_db_bind_int64(pstS, 3, i64NowMs);
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcUid = dm_db_col_text(pstS, 0);
    int64 i64Conv = dm_db_col_int64(pstS, 1);
    int iRetry = dm_db_col_int(pstS, 2);
    int64 i64Task = dm_db_col_int64(pstS, 3);
    int64 i64Crt = dm_db_col_int64(pstS, 4);

    if (bf_wake__db_has_newer_done_turn(pstDb, i64Conv, i64BotID, i64Crt) ||
        bf_chat__wake_replay_task_is_terminal_db(pstDb, i64Task))
    {
      bf_wake__db_set_intent_status(pstDb, pcUid, "acked");
      continue;
    }
    pstOut->i64BotID = i64BotID;
    pstOut->i64ConvID = i64Conv;
    pstOut->i64ErroredConvID = i64ErroredConvID;
    pstOut->u32Attempt = (iRetry > 0) ? (uint32)iRetry : 0u;
    bf_chat__copy_str(pstOut->acIntentUid, sizeof(pstOut->acIntentUid), pcUid);
    bFound = DM_TRUE;
    break;
  }
  dm_db_finalize(pstS);
  return bFound;
}

typedef struct bf_wake_err_claim_job
{
  uint32 u32SlotIdx;
  uint32 u32Epoch;
  int64 i64BotID;
  int64 i64ConvID;
  int64 i64ErroredConvID;
  uint32 u32Attempt;
  char acIntentUid[96];
  bool_t bClaimed;
} bf_wake_err_claim_job_st;

typedef struct bf_wake_err_disp_ctx
{
  int64 i64BotID;
  int64 i64ConvID;
  int64 i64ErroredConvID;
  uint32 u32NextAttempt;
  char acIntentUid[96];
} bf_wake_err_disp_ctx_st;

static int bf_wake__err_retry_claim_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_wake_err_claim_job_st *pstJ = (bf_wake_err_claim_job_st *)pvUser;
  bool_t bDis = DM_FALSE;
  int64 i64Now = bf_now_utc_ms();
  bool_t bHasWork = DM_FALSE;
  dm_stmt_st *pstS = NULL;

  if ((DM_OK != bf_chat__db_is_conv_dissolved(pstDb, pstJ->i64ConvID, &bDis, NULL, NULL, 0u)) ||
      bDis)
  {
    bf_wake__db_set_intent_status(pstDb, pstJ->acIntentUid, "acked");
    return DM_OK;
  }
  if (bf_handoff__db_row_exists_1i(
          pstDb,
          "SELECT 1 FROM chat_turn WHERE bot_id=?1 "
          "AND status IN ('queued','starting','running','streaming','cancelling') LIMIT 1;",
          pstJ->i64BotID))
  {
    return DM_OK;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT 1 FROM chat_msg WHERE conv_id=?1 AND queue_state='QUEUED' "
                          "LIMIT 1;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, pstJ->i64ConvID);
    bHasWork = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if ((!bHasWork) &&
      (DM_OK == dm_db_prep(pstDb,
                           "SELECT 1 FROM chat_unread_pending "
                           "WHERE conv_id=?1 AND bot_id=?2 AND consumed_turn_id=0 AND want_wake>0 "
                           "LIMIT 1;",
                           &pstS)))
  {
    (void)dm_db_bind_int64(pstS, 1, pstJ->i64ConvID);
    (void)dm_db_bind_int64(pstS, 2, pstJ->i64BotID);
    bHasWork = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
  }
  if (!bHasWork)
  {
    bf_wake__db_set_intent_status(pstDb, pstJ->acIntentUid, "acked");
    return DM_OK;
  }
  pstJ->bClaimed = bf_chat__wake_replay_claim_db(pstDb, pstJ->acIntentUid, pstJ->i64ConvID,
                                                 pstJ->i64BotID, i64Now);
  return DM_OK;
}

static void bf_wake__err_retry_disp_done(dm_in int iRc, dm_in const bf_chat_dispatch_out_st *pstOut,
                                         dm_io void *pvUser)
{
  bf_wake_err_disp_ctx_st *pstC = (bf_wake_err_disp_ctx_st *)pvUser;
  if (NULL == pstC)
  {
    return;
  }
  if (g_stBfChatMgr.bInited &&
      ((DM_OK != iRc) || ((NULL != pstOut) && (0u == pstOut->u32FedCount))) &&
      (pstC->u32NextAttempt < BF_WAKE_INTENT_MAX_RETRIES) &&
      (!bf_chat__is_bot_paused(pstC->i64BotID)) &&
      (!bf_chat__cache_bot_has_active_turn(pstC->i64BotID, NULL)) &&
      (!bf_chat_mailbox_is_bot_busy(pstC->i64BotID, NULL, NULL)))
  {
    bf_chat_wake_err_retry_req_st stNext;
    memset(&stNext, 0, sizeof(stNext));
    stNext.i64BotID = pstC->i64BotID;
    stNext.i64ConvID = pstC->i64ConvID;
    stNext.i64ErroredConvID = pstC->i64ErroredConvID;
    stNext.u32Attempt = pstC->u32NextAttempt;
    bf_chat__copy_str(stNext.acIntentUid, sizeof(stNext.acIntentUid), pstC->acIntentUid);
    bf_chat__wake_err_retry_arm(&stNext);
  }
  dm_free_tag(pstC);
}

static void bf_wake__err_retry_claim_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_wake_err_claim_job_st *pstJ = (bf_wake_err_claim_job_st *)pvUser;
  bf_wake_err_retry_slot_st *pstS = NULL;

  if ((DM_OK == iRc) && (DM_TRUE == pstJ->bClaimed) && g_stBfChatMgr.bInited &&
      (pstJ->u32SlotIdx < BF_WAKE_ERR_RETRY_SLOTS))
  {
    pstS = &s_astErrRetry[pstJ->u32SlotIdx];
    if (pstS->bUsed && (pstS->u32Epoch == pstJ->u32Epoch) &&
        (!bf_chat__is_bot_paused(pstJ->i64BotID)) &&
        (!bf_chat__cache_bot_has_active_turn(pstJ->i64BotID, NULL)) &&
        (!bf_chat_mailbox_is_bot_busy(pstJ->i64BotID, NULL, NULL)) &&
        (!bf_chat_mailbox_is_launch_reserved(pstJ->i64BotID)))
    {
      bf_wake_err_disp_ctx_st *pstCtx =
          (bf_wake_err_disp_ctx_st *)dm_calloc_tag(1u, sizeof(*pstCtx), DM_MEM_TAG_SCENARIO);
      if (NULL != pstCtx)
      {
        pstCtx->i64BotID = pstJ->i64BotID;
        pstCtx->i64ConvID = pstJ->i64ConvID;
        pstCtx->i64ErroredConvID = pstJ->i64ErroredConvID;
        pstCtx->u32NextAttempt = pstJ->u32Attempt + 1u;
        bf_chat__copy_str(pstCtx->acIntentUid, sizeof(pstCtx->acIntentUid), pstJ->acIntentUid);
        if (DM_OK != bf_chat_wake_dispatch_queued(pstJ->i64ConvID, pstJ->i64BotID,
                                                  bf_wake__err_retry_disp_done, pstCtx))
        {
          dm_free_tag(pstCtx);
        }
      }
    }
  }
  dm_free_tag(pstJ);
}

static void bf_wake__err_retry_timer_cb(dm_in const bf_sched_fire_ctx_st *pstCtx,
                                        dm_io void *pvUser)
{
  uint32 u32Idx = (uint32)(uintptr_t)pvUser;
  bf_wake_err_retry_slot_st *pstS = NULL;
  bf_wake_err_claim_job_st *pstJ = NULL;

  (void)pstCtx;
  if ((!g_stBfChatMgr.bInited) || (u32Idx >= BF_WAKE_ERR_RETRY_SLOTS))
  {
    return;
  }
  pstS = &s_astErrRetry[u32Idx];
  pstS->u32SchedJobID = 0u;
  if ((!pstS->bUsed) || (pstS->i64BotID <= 0) || (pstS->i64ConvID <= 0) ||
      ('\0' == pstS->acIntentUid[0]))
  {
    return;
  }
  if (bf_chat__is_bot_paused(pstS->i64BotID) ||
      bf_chat__cache_bot_has_active_turn(pstS->i64BotID, NULL) ||
      bf_chat_mailbox_is_bot_busy(pstS->i64BotID, NULL, NULL) ||
      bf_chat_mailbox_is_launch_reserved(pstS->i64BotID))
  {
    pstS->i64ConvID = 0;
    pstS->acIntentUid[0] = '\0';
    return;
  }
  pstJ = (bf_wake_err_claim_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return;
  }
  pstS->u32ConsecFired++;
  pstJ->u32SlotIdx = u32Idx;
  pstJ->u32Epoch = pstS->u32Epoch;
  pstJ->i64BotID = pstS->i64BotID;
  pstJ->i64ConvID = pstS->i64ConvID;
  pstJ->i64ErroredConvID = pstS->i64ErroredConvID;
  pstJ->u32Attempt = pstS->u32Attempt;
  bf_chat__copy_str(pstJ->acIntentUid, sizeof(pstJ->acIntentUid), pstS->acIntentUid);
  if (DM_OK != dm_db_submit(bf_wake__err_retry_claim_db_job, bf_wake__err_retry_claim_done, pstJ))
  {
    dm_free_tag(pstJ);
  }
}

void bf_chat__wake_err_retry_arm(dm_in const bf_chat_wake_err_retry_req_st *pstReq)
{
  bf_wake_err_retry_slot_st *pstS = NULL;
  bf_sched_job_req_st stSched;
  uint32 u32Idx = 0u;
  uint32 u32EffAttempt = 0u;
  uint32 u32DelayMs = 0u;

  if ((NULL == pstReq) || (!g_stBfChatMgr.bInited) || (pstReq->i64BotID <= 0) ||
      (pstReq->i64ConvID <= 0) || ('\0' == pstReq->acIntentUid[0]))
  {
    return;
  }
  pstS = bf_wake__err_retry_find(pstReq->i64BotID, DM_TRUE, &u32Idx);
  if (NULL == pstS)
  {
    return;
  }
  u32EffAttempt =
      (pstS->u32ConsecFired > pstReq->u32Attempt) ? pstS->u32ConsecFired : pstReq->u32Attempt;
  if (u32EffAttempt >= BF_WAKE_INTENT_MAX_RETRIES)
  {
    return;
  }
  bf_chat__wake_err_retry_cancel(pstReq->i64BotID);
  pstS->i64ConvID = pstReq->i64ConvID;
  pstS->i64ErroredConvID = pstReq->i64ErroredConvID;
  pstS->u32Attempt = u32EffAttempt;
  bf_chat__copy_str(pstS->acIntentUid, sizeof(pstS->acIntentUid), pstReq->acIntentUid);
  (void)snprintf(pstS->acSchedKey, sizeof(pstS->acSchedKey), "chat.wake.err_retry.%lld",
                 (long long)pstReq->i64BotID);
  u32DelayMs = (0u == u32EffAttempt) ? s_u32ErrRetryDelay1Ms : s_u32ErrRetryDelay2Ms;
  memset(&stSched, 0, sizeof(stSched));
  stSched.pcKey = pstS->acSchedKey;
  stSched.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stSched.u32DelayMs = u32DelayMs;
  stSched.u32RepeatMs = 0u;
  stSched.pfCb = bf_wake__err_retry_timer_cb;
  stSched.pvUser = (void *)(uintptr_t)u32Idx;
  (void)sched_schedule(&stSched, &pstS->u32SchedJobID);
}
