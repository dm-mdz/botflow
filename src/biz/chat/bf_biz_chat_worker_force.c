/**
 ******************************************************************************
 * @file    bf_biz_chat_worker_force.c
 * @brief   BF-620 R3-1 强退分身 SQL（结算 streaming 消息、撤回非群组 QUEUED、清
 *          chat_unread_pending、任务联动）与主线程冷却快照助手。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.worker.force"

#include "bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"

#include <dm/log.h>

#include <stdio.h>
#include <string.h>

void bf_worker__cd_snap_capture(dm_out bf_worker_cd_snap_st *pstSnap)
{
  bf_cluster_cooldown_info_st astBuf[BF_WORKER_CD_SNAP_MAX];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  if (NULL == pstSnap)
  {
    return;
  }
  memset(pstSnap, 0, sizeof(*pstSnap));
  u32Cnt = bf_cluster_cooldown_list(astBuf, BF_WORKER_CD_SNAP_MAX);
  for (u32I = 0u; (u32I < u32Cnt) && (u32I < BF_WORKER_CD_SNAP_MAX); u32I++)
  {
    bf_worker_cd_ent_st *pstDst = &pstSnap->astItems[pstSnap->u32Count++];
    bf_chat__copy_str(pstDst->acDeviceID, sizeof(pstDst->acDeviceID), astBuf[u32I].acDeviceID);
    bf_chat__copy_str(pstDst->acVendor, sizeof(pstDst->acVendor), astBuf[u32I].acVendor);
    bf_chat__copy_str(pstDst->acErrCode, sizeof(pstDst->acErrCode), astBuf[u32I].acErrCode);
    bf_chat__copy_str(pstDst->acDetail, sizeof(pstDst->acDetail), astBuf[u32I].acDetail);
    pstDst->u32RemainingSec = astBuf[u32I].u32RemainingSec;
    pstDst->i64ResetAtUtcMs = astBuf[u32I].i64ResetAtUtcMs;
  }
}

bool_t bf_worker__cd_snap_find(dm_in const bf_worker_cd_snap_st *pstSnap, dm_in const char *pcDev,
                               dm_in const char *pcVendor, dm_out bf_worker_cd_ent_st *pstOut)
{
  uint32 u32I = 0u;

  if (NULL != pstOut)
  {
    memset(pstOut, 0, sizeof(*pstOut));
  }
  if ((NULL == pstSnap) || (NULL == pcDev) || ('\0' == pcDev[0]) || (NULL == pcVendor) ||
      ('\0' == pcVendor[0]))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < pstSnap->u32Count; u32I++)
  {
    const bf_worker_cd_ent_st *pstE = &pstSnap->astItems[u32I];
    if ((0 == strcmp(pstE->acDeviceID, pcDev)) && (0 == strcmp(pstE->acVendor, pcVendor)))
    {
      if (NULL != pstOut)
      {
        *pstOut = *pstE;
      }
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static int bf_worker__force_settle_streaming_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                                dm_in int64 i64NowMs,
                                                dm_out char (*paacAbortedMsgUids)[BF_CHAT_UID_CAP],
                                                dm_in uint32 u32MsgUidCap,
                                                dm_out uint32 *pu32AbortedMsgCntOut)
{
  dm_stmt_st *pstS = NULL;
  uint32 u32MsgCnt = 0u;
  int iRc = DM_OK;

  if ((NULL != paacAbortedMsgUids) && (u32MsgUidCap > 0u))
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT msg_uid FROM chat_msg "
                     "WHERE sender_bot_id = ?1 AND status = 'streaming' "
                     "  AND (body_text != '' OR thinking_text != '' "
                     "       OR (blocks_json != '' AND blocks_json != '[]')) "
                     "LIMIT 16;",
                     &pstS);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_int64(pstS, 1, i64BotID);
    while ((DM_DB_ROW == dm_db_step(pstS)) && (u32MsgCnt < u32MsgUidCap))
    {
      bf_chat__copy_str(paacAbortedMsgUids[u32MsgCnt], BF_CHAT_UID_CAP, dm_db_col_text(pstS, 0));
      if ('\0' != paacAbortedMsgUids[u32MsgCnt][0])
      {
        u32MsgCnt++;
      }
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (NULL != pu32AbortedMsgCntOut)
  {
    *pu32AbortedMsgCntOut = u32MsgCnt;
  }

  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_msg "
                   "SET status = 'aborted', finished_at_ms = ?1, updated_ms = ?1 "
                   "WHERE sender_bot_id = ?2 AND status = 'streaming' "
                   "  AND (body_text != '' OR thinking_text != '' "
                   "       OR (blocks_json != '' AND blocks_json != '[]'));",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, i64NowMs);
  (void)dm_db_bind_int64(pstS, 2, i64BotID);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  pstS = NULL;
  if (DM_OK != iRc)
  {
    return iRc;
  }

  iRc = dm_db_prep(pstDb,
                   "DELETE FROM chat_msg "
                   "WHERE sender_bot_id = ?1 AND status = 'streaming' "
                   "  AND body_text = '' AND thinking_text = '' "
                   "  AND (blocks_json = '' OR blocks_json = '[]');",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, i64BotID);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  return iRc;
}

int bf_worker__force_clear_busy_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                   dm_in int64 i64NowMs, dm_in const char *pcReasonOpt,
                                   dm_out uint32 *pu32AbortedTurnsOut,
                                   dm_out char (*paacAbortedMsgUids)[BF_CHAT_UID_CAP],
                                   dm_in uint32 u32MsgUidCap, dm_out uint32 *pu32AbortedMsgCntOut)
{
  dm_stmt_st *pstS = NULL;
  char acErr[192];
  int iRc = DM_OK;

  if (NULL != pu32AbortedTurnsOut)
  {
    *pu32AbortedTurnsOut = 0u;
  }
  if (NULL != pu32AbortedMsgCntOut)
  {
    *pu32AbortedMsgCntOut = 0u;
  }
  if ((NULL == pstDb) || (i64BotID <= 0))
  {
    return DM_INVALID;
  }
  (void)snprintf(acErr, sizeof(acErr), "[WORKER_FORCE_RETIRED] %s",
                 ((NULL != pcReasonOpt) && ('\0' != pcReasonOpt[0])) ? pcReasonOpt
                                                                     : "force_stop_busy");

  /* Step 3a: 终结活跃轮次（使用真实列 status/error_msg/finished_ms） */
  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_turn "
                   "SET status = 'aborted', error_msg = ?3, finished_ms = ?1 "
                   "WHERE bot_id = ?2 AND status IN ('queued', 'starting', 'streaming');",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, i64NowMs);
  (void)dm_db_bind_int64(pstS, 2, i64BotID);
  (void)dm_db_bind_text(pstS, 3, acErr, -1);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  pstS = NULL;
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (NULL != pu32AbortedTurnsOut)
  {
    int iChg = dm_db_changes(pstDb);
    *pu32AbortedTurnsOut = (iChg > 0) ? (uint32)iChg : 0u;
  }

  /* Step 3a-2 (BF-620 R3-1): 结算残留 streaming 消息（非空 aborted / 空行物理 DELETE） */
  iRc = bf_worker__force_settle_streaming_db(pstDb, i64BotID, i64NowMs, paacAbortedMsgUids,
                                             u32MsgUidCap, pu32AbortedMsgCntOut);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  /* Step 3b (P0-1): 仅撤回发向该分身的非 named_group 离线 QUEUED 消息（不碰群聊与自发消息） */
  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_msg "
                   "SET queue_state = 'WITHDRAWN', updated_ms = ?1 "
                   "WHERE queue_state = 'QUEUED' "
                   "  AND sender_bot_id != ?2 "
                   "  AND conv_id IN ("
                   "    SELECT cm.conv_id FROM chat_conv_member cm "
                   "    JOIN chat_conv c ON c.id = cm.conv_id "
                   "    WHERE cm.bot_id = ?2 AND c.kind != 'named_group'"
                   "  );",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, i64NowMs);
  (void)dm_db_bind_int64(pstS, 2, i64BotID);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  pstS = NULL;
  if (DM_OK != iRc)
  {
    return iRc;
  }

  /* Step 3c: 清除该分身全部待消费唤醒（覆盖 want_wake=1/2 及群聊 @） */
  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_unread_pending "
                   "SET consumed_turn_id = -1 "
                   "WHERE bot_id = ?1 AND consumed_turn_id = 0 AND want_wake > 0;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, i64BotID);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  return iRc;
}

void bf_worker__force_post_commit(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                  dm_in const char *pcReasonOpt,
                                  dm_in const char (*paacAbortedMsgUids)[BF_CHAT_UID_CAP],
                                  dm_in uint32 u32AbortedMsgCnt)
{
  uint32 u32I = 0u;
  for (u32I = 0u; (NULL != paacAbortedMsgUids) && (u32I < u32AbortedMsgCnt); u32I++)
  {
    if ('\0' != paacAbortedMsgUids[u32I][0])
    {
      bf_chat__notify_sync_change("msg", paacAbortedMsgUids[u32I], NULL);
    }
  }
  if (i64BotID > 0)
  {
    (void)bf_task_on_bot_turn_failed(
        i64ProjID, i64BotID, 0, "WORKER_FORCE_RETIRED",
        ((NULL != pcReasonOpt) && ('\0' != pcReasonOpt[0])) ? pcReasonOpt : "force_stop_busy");
  }
}
