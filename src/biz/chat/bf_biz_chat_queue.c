/**
 ******************************************************************************
 * @file    bf_biz_chat_queue.c
 * @brief   B2 核心消息发送与撤回引擎（BF-266/263/265/262）：
 *          - client_msg_id 幂等防重与单会话严格连续 conv_seq；
 *          - 离线不自动切机入队、原生 Steer / 跨窗抢话 / 静默未读路由；
 *          - BEGIN IMMEDIATE 原子 CAS 撤回 vs 领队严格互斥。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.queue"

#include "bf_biz_chat_priv.h"

#include <dm.h>
#include <dm/json.h>
#include "common/bf_dfx_log.h"

#include <stdio.h>
#include <string.h>

/* ======================== 1. chat.msg.send（BF-266 防重 + 排队/离线） ======================== */

typedef struct msg_send_job
{
  int64 i64ConvID;
  int64 i64TargetBotID;
  char acConvUID[BF_CHAT_UID_CAP];
  char acBotUID[BF_CHAT_UID_CAP];
  char acReplyToMsgUID[BF_CHAT_UID_CAP];
  char acClientMsgID[BF_CHAT_UID_CAP];
  char acSenderType[16];
  int64 i64SenderBotID;
  char *pcBodyText;
  char *pcAttachmentsJson;
  int64 i64ReplyToMsgID;
  int64 i64CreatedMs;
  char acOriginDeviceID[BF_CHAT_DEV_CAP];
  bf_chat_delivery_mode_en eDeliveryMode;
  bf_chat_rt_snap_st stSnap;
  bf_chat_msg_send_out_st stOut;
  bf_chat_dispatch_out_st stImmDispatch; /* 空闲直跑或原生插队时给主线程回调 */
  int64 ai64ExtraBots[7];
  uint32 u32ExtraBotCnt;
  bool_t bAutoWakeQueue;
  bool_t bIsSteer;
  bool_t bTriggerInterruptSend;
  bool_t bPreemptResumeOldConv;
  bool_t bInsertSilentUnread;
  bool_t bQueueDeferProbe;
  bool_t bPromoteSkipped;
  bool_t bDedupProbeDevOnline;
  int64 i64ResolvedBotID;
  char acResolvedKind[BF_CHAT_SHORT_CAP];
  char acResolvedExecDev[BF_CHAT_DEV_CAP];
  int64 i64SilentUnreadBotID;
  int64 i64WakeBotID;
  int64 i64InterruptTurnID;
  int64 i64InterruptBotID;
  int64 i64ProjID;
  bool_t bIsFirstSessionTurn;
  char aacExtraSyncMsgUIDs[BF_CHAT_BATCH_MSG_MAX][BF_CHAT_UID_CAP];
  uint32 u32ExtraSyncMsgCount;
  bf_chat_msg_send_cb pfDone;
  void *pvUser;
} msg_send_job_st;

typedef enum bf_send_route
{
  BF_SEND_ROUTE_IMMEDIATE = 0,
  BF_SEND_ROUTE_QUEUE = 1,
  BF_SEND_ROUTE_STEER = 2,
  BF_SEND_ROUTE_PREEMPT_HUMAN = 3,
  BF_SEND_ROUTE_UNREAD_SILENT = 4
} bf_send_route_en;

static bf_send_route_en bf_chat__msg_send_decide_route(dm_in dm_db_st *pstDb,
                                                       dm_io msg_send_job_st *pstJ,
                                                       dm_in const bf_chat_bot_st *pstBot,
                                                       dm_in int64 i64QueuedCnt, dm_in int64 i64Now,
                                                       dm_out int64 *pi64SteerTurnOut)
{
  bf_chat_mb_admit_out_st stAdmit;
  int64 i64ActiveTurnID = 0;
  int64 i64ActiveConvID = 0;
  bool_t bSameConvActive = DM_FALSE;
  bool_t bNativeSteer = DM_FALSE;
  bool_t bDevFound = DM_FALSE;
  bool_t bDevOnline = DM_TRUE;
  bool_t bIsHuman = (0 == strcmp(pstJ->acSenderType, "human")) ? DM_TRUE : DM_FALSE;
  bf_chat_mb_intent_en eIntent =
      (DM_TRUE == bIsHuman) ? BF_MB_INTENT_HUMAN_SEND : BF_MB_INTENT_SYSTEM_WAKEUP;

  *pi64SteerTurnOut = 0;
  bDevOnline = bf_chat__snap_dev_online_ex(&pstJ->stSnap, pstBot->acExecDeviceID, &bDevFound);
  if ((DM_TRUE == bDevFound) && (DM_FALSE == bDevOnline))
  {
    /* 离线唯一暂存路径：绝不自动切机，照常编 conv_seq 入 QUEUED（保留上限 -207012 与 5921 撤回） */
    pstJ->stOut.bExecDeviceOffline = DM_TRUE;
    return BF_SEND_ROUTE_QUEUE;
  }
  if (DM_FALSE == bDevFound)
  {
    /* BF-725 J1223-201734: 未缓存/截断远端执行设备（任意 delivery_mode）走 Step-2 主线程实探 */
    pstJ->bQueueDeferProbe = DM_TRUE;
    return BF_SEND_ROUTE_QUEUE;
  }
  (void)bf_chat_mailbox_admit_db(pstDb, &pstJ->stSnap, pstBot->i64ID, pstJ->i64ConvID, eIntent,
                                 NULL, i64Now, &stAdmit);
  i64ActiveTurnID = stAdmit.i64ActiveTurnID;
  i64ActiveConvID = stAdmit.i64ActiveConvID;
  if (BF_MB_ACT_COALESCE_UNREAD == stAdmit.eAction)
  {
    /* BF-639 P0-12: Bot/系统/批次唤醒在目标 Bot 忙（含远端/M2在席忙）时静默合并进 unread_pending，
     * 严禁打断或并发启动第二个轮次 */
    pstJ->bInsertSilentUnread = DM_TRUE;
    pstJ->i64SilentUnreadBotID = pstBot->i64ID;
    return BF_SEND_ROUTE_UNREAD_SILENT;
  }
  if (BF_MB_ACT_BUSY_ACTIVE == stAdmit.eAction)
  {
    /* BF-648 Route #3: 显式 delivery_mode="queue" 在线忙时直接真 DB 入队，绝不打断在途轮 */
    if (BF_DELIVERY_QUEUE == pstJ->eDeliveryMode)
    {
      return BF_SEND_ROUTE_QUEUE;
    }
    if (i64ActiveTurnID <= 0)
    {
      if ((DM_TRUE == bIsHuman) && (BF_DELIVERY_INTERRUPT == pstJ->eDeliveryMode))
      {
        pstJ->bTriggerInterruptSend = DM_TRUE;
        pstJ->i64InterruptTurnID = 0;
        pstJ->i64InterruptBotID = pstBot->i64ID;
        return BF_SEND_ROUTE_PREEMPT_HUMAN;
      }
      return BF_SEND_ROUTE_QUEUE;
    }
    bSameConvActive = (i64ActiveConvID == pstJ->i64ConvID) ? DM_TRUE : DM_FALSE;
    if (DM_FALSE == bSameConvActive)
    {
      if ((DM_TRUE == bIsHuman) && (BF_DELIVERY_INTERRUPT == pstJ->eDeliveryMode))
      {
        /* BF-674 Opt A: 人类显式直发打断，安全取消旧窗并立即派发，结束后恢复旧窗 */
        pstJ->bTriggerInterruptSend = DM_TRUE;
        pstJ->bPreemptResumeOldConv = DM_TRUE;
        pstJ->i64InterruptTurnID = i64ActiveTurnID;
        pstJ->i64InterruptBotID = pstBot->i64ID;
        return BF_SEND_ROUTE_PREEMPT_HUMAN;
      }
      /* BF-648 Route #4: 废除跨会话自动硬掐断，改为真 DB 入队待当前轮自然结束后优先派发 */
      return BF_SEND_ROUTE_QUEUE;
    }
    bNativeSteer = bf_chat__snap_bot_can_steer(&pstJ->stSnap, pstBot->i64ID, pstBot->acVendor);
    if ((DM_TRUE == bNativeSteer) && (DM_TRUE == pstJ->stSnap.bHasSteerHook) &&
        (DM_TRUE == bf_chat__db_turn_is_steerable(pstDb, i64ActiveTurnID, pstBot->i64BindEpoch)))
    {
      *pi64SteerTurnOut = i64ActiveTurnID;
      return BF_SEND_ROUTE_STEER;
    }
    /* BF-648 Route #7: 仅同窗不支持 Steer（如 gemini）走同窗安全 cancel+resend */
    pstJ->bTriggerInterruptSend = DM_TRUE;
    pstJ->bPreemptResumeOldConv = DM_FALSE;
    pstJ->i64InterruptTurnID = i64ActiveTurnID;
    pstJ->i64InterruptBotID = pstBot->i64ID;
    return BF_SEND_ROUTE_PREEMPT_HUMAN;
  }
  if ((BF_DELIVERY_QUEUE == pstJ->eDeliveryMode) &&
      (DM_TRUE == bf_chat__snap_bot_retiring(&pstJ->stSnap, pstBot->i64ID)))
  {
    return BF_SEND_ROUTE_QUEUE;
  }
  /* BF-1162: 非 dm_human 入站若目标 Bot 存在 dm_human QUEUED，严禁插队，改为入队并优先唤醒 dm_human
   */
  if ((0 != strcmp(pstJ->acResolvedKind, "dm_human")) &&
      (DM_TRUE == bf_chat__db_find_dm_human_queued_conv(pstDb, pstBot->i64ID, NULL, NULL)))
  {
    pstJ->bAutoWakeQueue = DM_TRUE;
    pstJ->i64WakeBotID = pstBot->i64ID;
    return BF_SEND_ROUTE_QUEUE;
  }
  if (i64QueuedCnt > 0)
  {
    pstJ->bAutoWakeQueue = DM_TRUE;
    pstJ->i64WakeBotID = pstBot->i64ID;
    return BF_SEND_ROUTE_QUEUE;
  }
  if (BF_DELIVERY_QUEUE == pstJ->eDeliveryMode)
  {
    /* BF-725 J1223-201734-2: QUEUED 先行 + Step-2 主线程精准探活与租约预留，0 孤儿 chat_turn */
    pstJ->bQueueDeferProbe = DM_TRUE;
    return BF_SEND_ROUTE_QUEUE;
  }
  return BF_SEND_ROUTE_IMMEDIATE;
}

static bf_dfx_rl_bucket_st s_stTaskChainBlockedRlBkt;

static int bf_chat__db_msg_send_insert_turn(dm_in dm_db_st *pstDb, dm_io msg_send_job_st *pstJ,
                                            dm_in const bf_chat_bot_st *pstBot,
                                            dm_in int64 i64ProjID, dm_in int64 i64Now,
                                            dm_out int64 *pi64TurnID)
{
  const char *pcTriggerBy = "human";
  uint32 u32ChainDepth = 0u;
  uint32 u32ChainCount = 0u;
  int iRc = DM_OK;

  if (DM_TRUE == bf_chat__is_task_chain_msg(pstJ->acSenderType, pstJ->pcBodyText))
  {
    /* P2-W9-03: 批量派发（[任务派发 #]）落库会在 DB 线程排队连续执行，单条清零单链深度，
     * 保留 Storm(64/10m) 与 Burst(24/60s) 滑动窗口防爆；驳回/提审/复工等链路不重置。 */
    if ((0 == strcmp(pstJ->acSenderType, "system")) &&
        (0 == strncmp(pstJ->pcBodyText, "[任务派发 #", strlen("[任务派发 #"))))
    {
      bf_chat_reset_proj_pingpong(i64ProjID, DM_TRUE);
    }
    iRc = bf_chat__collab_step_task_chain(i64ProjID, i64Now, &u32ChainDepth, &u32ChainCount);
    if (DM_OK != iRc)
    {
      bf_dfx_ctx_st stDfx = {.pcOp = "TASK_CHAIN_BLOCKED",
                             .i64ConvID = pstJ->i64ConvID,
                             .i64BotID = pstBot->i64ID,
                             .i32Rc = iRc};
      BF_DFX_WARN_RL(&s_stTaskChainBlockedRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx, "proj=%lld",
                     (long long)i64ProjID);
      return iRc;
    }
    pcTriggerBy = "task_chain";
  }

  iRc = bf_chat__db_insert_turn_row(
      pstDb, i64ProjID, pstJ->i64ConvID, pstBot, pcTriggerBy, u32ChainDepth, u32ChainCount, i64Now,
      pstJ->stImmDispatch.acTurnUID, sizeof(pstJ->stImmDispatch.acTurnUID), pi64TurnID);
  if (DM_OK == iRc)
  {
    bf_chat__copy_str(pstJ->stOut.acActualDeliveryMode, sizeof(pstJ->stOut.acActualDeliveryMode),
                      "immediate");
  }
  return iRc;
}

static int bf_chat__db_validate_impersonate(dm_in dm_db_st *pstDb,
                                            dm_in const msg_send_job_st *pstJ,
                                            dm_in const char *pcKind, dm_in int64 i64ProjID)
{
  static bf_dfx_rl_bucket_st s_stHumanDmBotRl;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  if ((0 == strcmp(pstJ->acSenderType, "human")) && (0 == strcmp(pcKind, "dm_bot")))
  {
    bf_dfx_ctx_st stDfx = {
        .pcOp = "CHAT_HUMAN_DM_BOT_REJECTED", .i64ConvID = pstJ->i64ConvID, .i32Rc = DM_PERM};
    BF_DFX_WARN_RL(&s_stHumanDmBotRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx, "proj=%lld",
                   (long long)i64ProjID);
    return DM_PERM;
  }
  if (0 != strcmp(pstJ->acSenderType, "bot"))
  {
    return DM_OK;
  }
  if (pstJ->i64SenderBotID <= 0)
  {
    return DM_INVALID;
  }
  if (0 == strcmp(pcKind, "dm_human"))
  {
    return DM_PERM;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT 1 FROM chat_conv_member m JOIN chat_bot b ON b.id=m.bot_id "
                   "WHERE m.conv_id=?1 AND m.bot_id=?2 AND b.proj_id=?3 "
                   "  AND NOT (b.ephemeral=1 AND b.retired_ms>0) LIMIT 1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, pstJ->i64ConvID);
  (void)dm_db_bind_int64(pstS, 2, pstJ->i64SenderBotID);
  (void)dm_db_bind_int64(pstS, 3, i64ProjID);
  iRc = (DM_DB_ROW == dm_db_step(pstS)) ? DM_OK : DM_PERM;
  dm_db_finalize(pstS);
  return iRc;
}

static void bf_chat__db_find_dm_bot_peer(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                         dm_in int64 i64SkipBotID, dm_out int64 *pi64Out)
{
  dm_stmt_st *pstS = NULL;
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT bot_id FROM chat_conv_member WHERE conv_id=?1 AND bot_id!=?2 "
                          "ORDER BY bot_id ASC LIMIT 1;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64ConvID);
    (void)dm_db_bind_int64(pstS, 2, i64SkipBotID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      *pi64Out = dm_db_col_int64(pstS, 0);
    }
    dm_db_finalize(pstS);
  }
}

static void bf_chat__db_resolve_send_target(dm_in dm_db_st *pstDb, dm_io msg_send_job_st *pstJ,
                                            dm_in const char *pcKind, dm_io int64 *pi64BotID)
{
  if (*pi64BotID <= 0)
  {
    if (0 == strcmp(pcKind, "dm_human"))
    {
      (void)bf_chat__db_find_dm_member(pstDb, pstJ->i64ConvID, pi64BotID);
    }
    else if (0 == strcmp(pcKind, "dm_bot"))
    {
      bf_chat__db_find_dm_bot_peer(pstDb, pstJ->i64ConvID, pstJ->i64SenderBotID, pi64BotID);
    }
    else
    {
      (void)bf_chat__db_resolve_group_targets(
          pstDb, pcKind, pstJ->i64ConvID, pstJ->i64SenderBotID, pstJ->pcBodyText, &pstJ->stSnap,
          pi64BotID, pstJ->ai64ExtraBots, (uint32)ARRAY_SIZE(pstJ->ai64ExtraBots),
          &pstJ->u32ExtraBotCnt);
    }
  }
  if ((0 == strcmp(pstJ->acSenderType, "bot")) && (pstJ->i64SenderBotID > 0) &&
      (*pi64BotID == pstJ->i64SenderBotID))
  {
    *pi64BotID = 0;
  }
}

static int bf_chat__db_insert_pending_unreads(dm_in dm_db_st *pstDb,
                                              dm_in const msg_send_job_st *pstJ,
                                              dm_in int64 i64NextSeq, dm_in int64 i64Now)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32E = 0u;
  int iRc = DM_OK;

  if ((DM_TRUE == pstJ->bInsertSilentUnread) && (pstJ->i64SilentUnreadBotID > 0) &&
      (pstJ->stOut.i64MsgID > 0))
  {
    uint32 u32WantWake = bf_chat__is_task_chain_msg(pstJ->acSenderType, pstJ->pcBodyText) ? 3u : 1u;
    iRc = dm_db_prep(pstDb,
                     "INSERT OR IGNORE INTO chat_unread_pending "
                     "(conv_id, bot_id, msg_id, conv_seq, want_wake, chain_depth, chain_count, "
                     " created_ms) VALUES (?1, ?2, ?3, ?4, ?5, 0, 0, ?6);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ConvID);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64SilentUnreadBotID);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->stOut.i64MsgID);
      (void)dm_db_bind_int64(pstStmt, 4, i64NextSeq);
      (void)dm_db_bind_int(pstStmt, 5, (int)u32WantWake);
      (void)dm_db_bind_int64(pstStmt, 6, i64Now);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }
  for (u32E = 0u; (DM_OK == iRc) && (pstJ->stOut.i64MsgID > 0) && (u32E < pstJ->u32ExtraBotCnt);
       u32E++)
  {
    iRc = dm_db_prep(pstDb,
                     "INSERT OR IGNORE INTO chat_unread_pending "
                     "(conv_id, bot_id, msg_id, conv_seq, want_wake, chain_depth, chain_count, "
                     " created_ms) VALUES (?1, ?2, ?3, ?4, 1, 0, 0, ?5);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ConvID);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->ai64ExtraBots[u32E]);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->stOut.i64MsgID);
      (void)dm_db_bind_int64(pstStmt, 4, i64NextSeq);
      (void)dm_db_bind_int64(pstStmt, 5, i64Now);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }
  return iRc;
}

static int bf_chat__db_check_send_dedup(dm_in dm_db_st *pstDb, dm_io msg_send_job_st *pstJ,
                                        dm_out bool_t *pbHitOut)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  *pbHitOut = DM_FALSE;
  if ('\0' == pstJ->acClientMsgID[0])
  {
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT id, msg_uid, conv_seq, queue_state, fed_turn_id, card_json "
                   "FROM chat_msg WHERE conv_id=?1 AND client_msg_id=?2;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ConvID);
  (void)dm_db_bind_text(pstStmt, 2, pstJ->acClientMsgID, -1);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    const char *pcDedupCard = NULL;
    pstJ->stOut.i64MsgID = dm_db_col_int64(pstStmt, 0);
    bf_chat__copy_str(pstJ->stOut.acMsgUID, sizeof(pstJ->stOut.acMsgUID),
                      dm_db_col_text(pstStmt, 1));
    pstJ->stOut.i64ConvSeq = dm_db_col_int64(pstStmt, 2);
    pstJ->stOut.eQueueState = bf_chat__qstate_parse(dm_db_col_text(pstStmt, 3));
    pstJ->stOut.i64TurnID = dm_db_col_int64(pstStmt, 4);
    pcDedupCard = dm_db_col_text(pstStmt, 5);
    if (BF_QSTATE_WITHDRAWN == pstJ->stOut.eQueueState)
    {
      bf_chat__copy_str(pstJ->stOut.acActualDeliveryMode, sizeof(pstJ->stOut.acActualDeliveryMode),
                        "withdrawn");
    }
    else if (BF_QSTATE_QUEUED == pstJ->stOut.eQueueState)
    {
      bf_chat__copy_str(pstJ->stOut.acActualDeliveryMode, sizeof(pstJ->stOut.acActualDeliveryMode),
                        "queued");
    }
    else
    {
      bf_chat__copy_str(pstJ->stOut.acActualDeliveryMode, sizeof(pstJ->stOut.acActualDeliveryMode),
                        ((NULL != pcDedupCard) && (NULL != strstr(pcDedupCard, "\"steered\":true")))
                            ? "steered"
                            : "immediate");
    }
    pstJ->stOut.bDedupHit = DM_TRUE;
    *pbHitOut = DM_TRUE;
  }
  dm_db_finalize(pstStmt);
  if ((DM_TRUE == *pbHitOut) && (BF_QSTATE_QUEUED == pstJ->stOut.eQueueState))
  {
    bool_t bDummyDiss = DM_FALSE;
    char acKind[BF_CHAT_SHORT_CAP] = "";
    int64 i64DedupBotID = pstJ->i64TargetBotID;
    bf_chat_bot_st stDedupBot;

    memset(&stDedupBot, 0, sizeof(stDedupBot));
    (void)bf_chat__db_is_conv_dissolved(pstDb, pstJ->i64ConvID, &bDummyDiss, NULL, acKind,
                                        sizeof(acKind));
    bf_chat__db_resolve_send_target(pstDb, pstJ, acKind, &i64DedupBotID);
    if ((i64DedupBotID > 0) && (DM_OK == bf_chat__db_load_bot(pstDb, i64DedupBotID, &stDedupBot)))
    {
      bool_t bDevFound = DM_FALSE;
      bool_t bDevOn =
          bf_chat__snap_dev_online_ex(&pstJ->stSnap, stDedupBot.acExecDeviceID, &bDevFound);
      if (DM_TRUE == bDevFound)
        pstJ->stOut.bExecDeviceOffline = !bDevOn;
      else
      {
        pstJ->bDedupProbeDevOnline = DM_TRUE;
        bf_chat__copy_str(pstJ->acResolvedExecDev, sizeof(pstJ->acResolvedExecDev),
                          stDedupBot.acExecDeviceID);
      }
    }
  }
  return DM_OK;
}

static int bf_chat__db_apply_send_route(dm_in dm_db_st *pstDb, dm_io msg_send_job_st *pstJ,
                                        dm_in const bf_chat_bot_st *pstBot, dm_in bool_t bHasBot,
                                        dm_in bf_send_route_en eRoute, dm_in int64 i64QueuedCnt,
                                        dm_in int64 i64SteerTurnID, dm_in int64 i64ProjID,
                                        dm_in int64 i64Now, dm_out bf_queue_state_en *peStateOut,
                                        dm_out const char **ppcCardJsonOut,
                                        dm_out int64 *pi64TurnIDOut)
{
  static bf_dfx_rl_bucket_st s_stQueueFullRl;
  int iRc = DM_OK;

  *peStateOut = BF_QSTATE_SENT;
  *ppcCardJsonOut = "{}";
  *pi64TurnIDOut = 0;
  if (!bHasBot)
  {
    bf_chat__copy_str(pstJ->stOut.acActualDeliveryMode, sizeof(pstJ->stOut.acActualDeliveryMode),
                      "immediate");
    return DM_OK;
  }
  if (BF_SEND_ROUTE_QUEUE == eRoute)
  {
    if ((uint32)i64QueuedCnt >= pstJ->stSnap.u32QueueMaxPerConv)
    {
      if ((0 == strcmp(pstJ->acSenderType, "system")) &&
          (DM_FALSE == pstJ->stOut.bExecDeviceOffline))
      {
        pstJ->bQueueDeferProbe = DM_FALSE;
        pstJ->bAutoWakeQueue = DM_TRUE;
        pstJ->i64WakeBotID = pstBot->i64ID;
        pstJ->bInsertSilentUnread = DM_TRUE;
        pstJ->i64SilentUnreadBotID = pstBot->i64ID;
        *peStateOut = BF_QSTATE_SENT;
        bf_chat__copy_str(pstJ->stOut.acActualDeliveryMode,
                          sizeof(pstJ->stOut.acActualDeliveryMode), "coalesced_unread");
        return DM_OK;
      }
      bf_dfx_ctx_st stDfx = {.pcOp = "CHAT_QUEUE_FULL",
                             .i64ConvID = pstJ->i64ConvID,
                             .i64BotID = pstBot->i64ID,
                             .i32Rc = BF_CHAT_E_QUEUE_FULL};
      BF_DFX_WARN_RL(&s_stQueueFullRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                     "conv_id=%lld bot_id=%lld queued=%lld max=%u exec_offline=%d",
                     (long long)pstJ->i64ConvID, (long long)pstBot->i64ID, (long long)i64QueuedCnt,
                     (unsigned)pstJ->stSnap.u32QueueMaxPerConv,
                     (DM_TRUE == pstJ->stOut.bExecDeviceOffline) ? 1 : 0);
      return BF_CHAT_E_QUEUE_FULL;
    }
    *peStateOut = BF_QSTATE_QUEUED;
    bf_chat__copy_str(pstJ->stOut.acActualDeliveryMode, sizeof(pstJ->stOut.acActualDeliveryMode),
                      "queued");
  }
  else if (BF_SEND_ROUTE_PREEMPT_HUMAN == eRoute)
  {
    *peStateOut = BF_QSTATE_QUEUED;
    bf_chat__copy_str(pstJ->stOut.acActualDeliveryMode, sizeof(pstJ->stOut.acActualDeliveryMode),
                      ((DM_TRUE == pstJ->bPreemptResumeOldConv) || (0 == pstJ->i64InterruptTurnID))
                          ? "interrupted"
                          : "steered");
  }
  else if (BF_SEND_ROUTE_UNREAD_SILENT == eRoute)
  {
    *peStateOut = BF_QSTATE_SENT;
    bf_chat__copy_str(pstJ->stOut.acActualDeliveryMode, sizeof(pstJ->stOut.acActualDeliveryMode),
                      "immediate");
  }
  else if (BF_SEND_ROUTE_STEER == eRoute)
  {
    dm_stmt_st *pstTS = NULL;
    *pi64TurnIDOut = i64SteerTurnID;
    *peStateOut = BF_QSTATE_DISPATCHED;
    *ppcCardJsonOut = "{\"steered\":true}";
    pstJ->bIsSteer = DM_TRUE;
    if (DM_OK == dm_db_prep(pstDb, "SELECT turn_uid FROM chat_turn WHERE id=?1;", &pstTS))
    {
      (void)dm_db_bind_int64(pstTS, 1, i64SteerTurnID);
      if (DM_DB_ROW == dm_db_step(pstTS))
      {
        bf_chat__copy_str(pstJ->stImmDispatch.acTurnUID, sizeof(pstJ->stImmDispatch.acTurnUID),
                          dm_db_col_text(pstTS, 0));
      }
      dm_db_finalize(pstTS);
    }
    bf_chat__copy_str(pstJ->stOut.acActualDeliveryMode, sizeof(pstJ->stOut.acActualDeliveryMode),
                      "steered");
  }
  else
  {
    iRc = bf_chat__db_msg_send_insert_turn(pstDb, pstJ, pstBot, i64ProjID, i64Now, pi64TurnIDOut);
    if (DM_OK == iRc)
    {
      *peStateOut = BF_QSTATE_DISPATCHED;
    }
  }
  return iRc;
}

static int bf_chat__db_insert_user_msg(dm_in dm_db_st *pstDb, dm_io msg_send_job_st *pstJ,
                                       dm_in int64 i64NextSeq, dm_in bf_queue_state_en eState,
                                       dm_in const char *pcCardJson, dm_in int64 i64TurnID,
                                       dm_in int64 i64Now)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  bf_chat__gen_uuid(pstJ->stOut.acMsgUID, sizeof(pstJ->stOut.acMsgUID));
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO chat_msg "
                   "(msg_uid, conv_id, conv_seq, client_msg_id, sender_type, sender_bot_id, "
                   " msg_kind, body_text, card_json, attachments_json, queue_state, "
                   " reply_to_msg_id, fed_turn_id, turn_id, status, origin_device_id, "
                   " created_ms, updated_ms, fed_turn_uid) "
                   "VALUES (?1, ?2, ?3, ?4, ?5, ?6, 'text', ?7, ?14, ?8, ?9, ?10, ?11, 0, "
                   "'done', ?12, ?13, ?13, ?15);",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pstJ->stOut.acMsgUID, -1);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ConvID);
  (void)dm_db_bind_int64(pstStmt, 3, i64NextSeq);
  (void)dm_db_bind_text(pstStmt, 4, pstJ->acClientMsgID, -1);
  (void)dm_db_bind_text(pstStmt, 5, pstJ->acSenderType, -1);
  (void)dm_db_bind_int64(pstStmt, 6, pstJ->i64SenderBotID);
  (void)dm_db_bind_text(pstStmt, 7, pstJ->pcBodyText, -1);
  (void)dm_db_bind_text(pstStmt, 8, pstJ->pcAttachmentsJson, -1);
  (void)dm_db_bind_text(pstStmt, 9, bf_chat__qstate_str(eState), -1);
  (void)dm_db_bind_int64(pstStmt, 10, pstJ->i64ReplyToMsgID);
  (void)dm_db_bind_int64(pstStmt, 11, i64TurnID);
  (void)dm_db_bind_text(pstStmt, 12, pstJ->acOriginDeviceID, -1);
  (void)dm_db_bind_int64(pstStmt, 13, i64Now);
  (void)dm_db_bind_text(pstStmt, 14, pcCardJson, -1);
  (void)dm_db_bind_text(pstStmt, 15, (i64TurnID > 0) ? pstJ->stImmDispatch.acTurnUID : "", -1);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if (DM_OK == iRc)
  {
    pstJ->stOut.i64MsgID = dm_db_last_rowid(pstDb);
    pstJ->stOut.i64ConvSeq = i64NextSeq;
    pstJ->stOut.eQueueState = eState;
    pstJ->stOut.i64TurnID = i64TurnID;
    if (i64TurnID > 0)
    {
      bf_chat__copy_str(pstJ->stOut.acTurnUID, sizeof(pstJ->stOut.acTurnUID),
                        pstJ->stImmDispatch.acTurnUID);
    }
    pstJ->i64CreatedMs = i64Now;
  }
  return iRc;
}

static int bf_chat__db_steer_claim_hist_queued(dm_in dm_db_st *pstDb, dm_io msg_send_job_st *pstJ,
                                               dm_in int64 i64BotID, dm_in int64 i64NextSeq,
                                               dm_in int64 i64TurnID, dm_in int64 i64Now,
                                               dm_out bf_fed_msg_row_st *pastRows,
                                               dm_out uint32 *pu32HistCntOut)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  *pu32HistCntOut = 0u;
  pstJ->u32ExtraSyncMsgCount = 0u;
  if (BF_CHAT_BATCH_MSG_MAX <= 1u)
  {
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT id, conv_seq, body_text, reply_to_msg_id, attachments_json, msg_uid "
                   "FROM chat_msg WHERE conv_id=?1 AND queue_state='QUEUED' AND conv_seq < ?2 "
                   "  AND COALESCE(sender_bot_id, 0) != ?3 ORDER BY conv_seq ASC LIMIT ?4;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ConvID);
  (void)dm_db_bind_int64(pstStmt, 2, i64NextSeq);
  (void)dm_db_bind_int64(pstStmt, 3, i64BotID);
  (void)dm_db_bind_int(pstStmt, 4, (int)(BF_CHAT_BATCH_MSG_MAX - 1u));
  while ((u32Cnt < (BF_CHAT_BATCH_MSG_MAX - 1u)) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    bf_fed_msg_row_st *pstR = &pastRows[u32Cnt];
    pstR->i64ID = dm_db_col_int64(pstStmt, 0);
    pstR->i64ConvSeq = dm_db_col_int64(pstStmt, 1);
    pstR->pcBodyText = bf_chat__strdup(dm_db_col_text(pstStmt, 2));
    pstR->i64ReplyToMsgID = dm_db_col_int64(pstStmt, 3);
    pstR->pcAttachmentsJson = bf_chat__strdup(dm_db_col_text(pstStmt, 4));
    if (pstJ->u32ExtraSyncMsgCount < BF_CHAT_BATCH_MSG_MAX)
    {
      bf_chat__copy_str(pstJ->aacExtraSyncMsgUIDs[pstJ->u32ExtraSyncMsgCount++],
                        sizeof(pstJ->aacExtraSyncMsgUIDs[0]), dm_db_col_text(pstStmt, 5));
    }
    u32Cnt++;
    if ((NULL == pstR->pcBodyText) || (NULL == pstR->pcAttachmentsJson))
    {
      iRc = DM_ALLOC;
      break;
    }
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if ((DM_OK == iRc) && (u32Cnt > 0u))
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_msg SET queue_state='DISPATCHED', fed_turn_id=?1, "
                     "fed_turn_uid=?2, updated_ms=?3 "
                     "WHERE id=?4 AND conv_id=?5 AND queue_state='QUEUED';",
                     &pstStmt);
    for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Cnt); u32I++)
    {
      dm_db_reset(pstStmt);
      (void)dm_db_bind_int64(pstStmt, 1, i64TurnID);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->stImmDispatch.acTurnUID, -1);
      (void)dm_db_bind_int64(pstStmt, 3, i64Now);
      (void)dm_db_bind_int64(pstStmt, 4, pastRows[u32I].i64ID);
      (void)dm_db_bind_int64(pstStmt, 5, pstJ->i64ConvID);
      iRc = dm_db_step(pstStmt);
    }
    if (NULL != pstStmt)
    {
      dm_db_finalize(pstStmt);
    }
  }
  if (DM_OK != iRc)
  {
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      if (NULL != pastRows[u32I].pcBodyText)
        dm_free_tag(pastRows[u32I].pcBodyText);
      if (NULL != pastRows[u32I].pcAttachmentsJson)
        dm_free_tag(pastRows[u32I].pcAttachmentsJson);
    }
    pstJ->u32ExtraSyncMsgCount = 0u;
    return iRc;
  }
  *pu32HistCntOut = u32Cnt;
  return DM_OK;
}

static int bf_chat__db_prepare_imm_dispatch(dm_in dm_db_st *pstDb, dm_io msg_send_job_st *pstJ,
                                            dm_in const bf_chat_bot_st *pstBot,
                                            dm_in const char *pcKind, dm_in int64 i64NextSeq,
                                            dm_in int64 i64TurnID, dm_in int64 i64Now,
                                            dm_in int64 i64QueuedCnt)
{
  bf_fed_msg_row_st astRows[BF_CHAT_BATCH_MSG_MAX];
  bool_t bIsDm =
      ((NULL != pcKind) && ((0 == strcmp(pcKind, "dm_human")) || (0 == strcmp(pcKind, "dm_bot"))))
          ? DM_TRUE
          : DM_FALSE;
  uint32 u32HistCnt = 0u;
  uint32 u32RowCnt = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  memset(astRows, 0, sizeof(astRows));
  if ((DM_TRUE == pstJ->bIsSteer) && (i64QueuedCnt > 0) && (DM_TRUE == bIsDm))
  {
    iRc = bf_chat__db_steer_claim_hist_queued(pstDb, pstJ, pstBot->i64ID, i64NextSeq, i64TurnID,
                                              i64Now, astRows, &u32HistCnt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  astRows[u32HistCnt].i64ID = pstJ->stOut.i64MsgID;
  astRows[u32HistCnt].i64ConvSeq = i64NextSeq;
  astRows[u32HistCnt].i64ReplyToMsgID = pstJ->i64ReplyToMsgID;
  astRows[u32HistCnt].pcBodyText = pstJ->pcBodyText;
  astRows[u32HistCnt].pcAttachmentsJson = pstJ->pcAttachmentsJson;
  u32RowCnt = u32HistCnt + 1u;

  for (u32I = 0u; u32I < u32RowCnt; u32I++)
  {
    if (astRows[u32I].i64ReplyToMsgID > 0)
    {
      (void)bf_chat__db_load_reply_ref(
          pstDb, pstJ->i64ConvID, astRows[u32I].i64ReplyToMsgID, &astRows[u32I].i64RefSeq,
          astRows[u32I].acRefSender, sizeof(astRows[u32I].acRefSender), astRows[u32I].acRefPreview,
          sizeof(astRows[u32I].acRefPreview));
    }
    pstJ->stImmDispatch.ai64FedMsgIDs[u32I] = astRows[u32I].i64ID;
  }
  pstJ->stImmDispatch.i64TurnID = i64TurnID;
  pstJ->stImmDispatch.i64ConvID = pstJ->i64ConvID;
  pstJ->stImmDispatch.i64BotID = pstBot->i64ID;
  bf_chat__copy_str(pstJ->stImmDispatch.acBotUID, sizeof(pstJ->stImmDispatch.acBotUID),
                    pstBot->acBotUID);
  (void)bf_chat_conv_get_uid_db(pstDb, pstJ->i64ConvID, pstJ->stImmDispatch.acConvUID,
                                sizeof(pstJ->stImmDispatch.acConvUID));
  bf_chat__copy_str(pstJ->stImmDispatch.acExecDeviceID, sizeof(pstJ->stImmDispatch.acExecDeviceID),
                    pstBot->acExecDeviceID);
  pstJ->stImmDispatch.i64BindEpoch = pstBot->i64BindEpoch;
  pstJ->stImmDispatch.u32FedCount = u32RowCnt;
  pstJ->stImmDispatch.i64FirstMsgID = astRows[0].i64ID;
  pstJ->stImmDispatch.i64LastMsgID = astRows[u32RowCnt - 1u].i64ID;
  bf_chat__db_fill_dispatch_channel(pstDb, pstJ->i64ConvID, pstBot->i64ID, pcKind,
                                    &pstJ->stImmDispatch);
  iRc = bf_chat__build_merged_prompt(astRows, u32RowCnt, &pstJ->stImmDispatch);
  for (u32I = 0u; u32I < u32HistCnt; u32I++)
  {
    if (NULL != astRows[u32I].pcBodyText)
      dm_free_tag(astRows[u32I].pcBodyText);
    if (NULL != astRows[u32I].pcAttachmentsJson)
      dm_free_tag(astRows[u32I].pcAttachmentsJson);
  }
  if ((DM_OK == iRc) && (DM_FALSE == pstJ->bIsSteer))
  {
    pstJ->bIsFirstSessionTurn =
        bf_chat__db_is_first_session_turn(pstDb, pstBot->i64ID, pstJ->i64ConvID, i64TurnID);
  }
  if ((DM_OK == iRc) && (DM_TRUE == pstJ->bIsSteer))
  {
    iRc = bf_chat__db_append_fed_msg_ids(pstDb, i64TurnID, pstJ->stImmDispatch.ai64FedMsgIDs,
                                         u32RowCnt);
  }
  else if (DM_OK == iRc)
  {
    iRc = bf_chat__db_set_turn_fed_ids(pstDb, i64TurnID, pstJ->stImmDispatch.pcFedMsgIdsJson);
  }
  return iRc;
}

static int bf_chat__db_resolve_send_uids(dm_in dm_db_st *pstDb, dm_io msg_send_job_st *pstJ,
                                         dm_io int64 *pi64BotID)
{
  if ('\0' != pstJ->acConvUID[0])
  {
    pstJ->i64ConvID = bf_chat_conv_find_id_by_uid_db(pstDb, pstJ->acConvUID);
    if (pstJ->i64ConvID <= 0)
      return DM_NOT_FOUND;
  }
  if ('\0' != pstJ->acBotUID[0])
  {
    pstJ->i64TargetBotID = bf_chat_bot_find_id_by_uid_db(pstDb, pstJ->acBotUID);
    *pi64BotID = pstJ->i64TargetBotID;
    if (pstJ->i64TargetBotID <= 0)
      return DM_NOT_FOUND;
  }
  if ('\0' != pstJ->acReplyToMsgUID[0])
  {
    dm_stmt_st *pstRS = NULL;
    int64 i64FoundID = 0;
    if (DM_OK == dm_db_prep(pstDb, "SELECT id FROM chat_msg WHERE msg_uid=?1;", &pstRS))
    {
      (void)dm_db_bind_text(pstRS, 1, pstJ->acReplyToMsgUID, -1);
      if (DM_DB_ROW == dm_db_step(pstRS))
        i64FoundID = dm_db_col_int64(pstRS, 0);
      dm_db_finalize(pstRS);
    }
    pstJ->i64ReplyToMsgID = i64FoundID;
    if (i64FoundID <= 0)
      return DM_NOT_FOUND;
  }
  return (pstJ->i64ConvID > 0) ? DM_OK : DM_NOT_FOUND;
}

static int bf_chat__msg_send_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  msg_send_job_st *pstJ = (msg_send_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  bool_t bDedupHit = DM_FALSE;
  bool_t bDissolved = DM_FALSE;
  int64 i64ProjID = 0;
  char acKind[BF_CHAT_SHORT_CAP] = "";
  int64 i64BotID = pstJ->i64TargetBotID;
  bf_chat_bot_st stBot;
  bool_t bHasBot = DM_FALSE;
  bf_send_route_en eRoute = BF_SEND_ROUTE_IMMEDIATE;
  int64 i64SteerTurnID = 0;
  int64 i64QueuedCnt = 0;
  bf_queue_state_en eState = BF_QSTATE_SENT;
  const char *pcCardJson = "{}";
  int64 i64NextSeq = 0;
  int64 i64TurnID = 0;
  int64 i64Now = bf_now_utc_ms();
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  memset(&stBot, 0, sizeof(stBot));

  /* BF-638 P0-8: 跨机代理入站按全局 UID 优先解析本机 conv_id / bot_id /
   * reply_to_msg_id，未命中即失败关闭 */
  iRc = bf_chat__db_resolve_send_uids(pstDb, pstJ, &i64BotID);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }

  /* Step 1: client_msg_id 幂等防重（BF-266） */
  iRc = bf_chat__db_check_send_dedup(pstDb, pstJ, &bDedupHit);
  if ((DM_OK != iRc) || (DM_TRUE == bDedupHit))
  {
    if (DM_OK == iRc)
    {
      return dm_db_commit(pstDb);
    }
    dm_db_rollback(pstDb);
    return iRc;
  }

  /* Step 2: 校验会话存在且未解散 */
  iRc = bf_chat__db_is_conv_dissolved(pstDb, pstJ->i64ConvID, &bDissolved, &i64ProjID, acKind,
                                      sizeof(acKind));
  if ((DM_OK == iRc) && (DM_TRUE == bDissolved))
  {
    iRc = BF_CHAT_E_DISSOLVED;
  }
  if (DM_OK == iRc)
  {
    pstJ->i64ProjID = i64ProjID;
    iRc = bf_chat__db_validate_impersonate(pstDb, pstJ, acKind, i64ProjID);
  }

  /* Step 3: 推导目标 Bot 并决策路由（离线入队 / 原生 Steer / 跨窗抢话 / 静默未读 / 直跑） */
  if (DM_OK == iRc)
  {
    bf_chat__db_resolve_send_target(pstDb, pstJ, acKind, &i64BotID);
    if (i64BotID > 0)
    {
      iRc = bf_chat__db_load_active_bot(pstDb, i64BotID, &stBot);
      if ((DM_OK == iRc) && bf_chat__snap_bot_paused(&pstJ->stSnap, i64BotID))
      {
        iRc = BF_CHAT_E_PAUSED;
      }
      if (DM_OK == iRc)
      {
        bHasBot = DM_TRUE;
        pstJ->i64ResolvedBotID = stBot.i64ID;
        bf_chat__copy_str(pstJ->acResolvedKind, sizeof(pstJ->acResolvedKind), acKind);
        bf_chat__copy_str(pstJ->acResolvedExecDev, sizeof(pstJ->acResolvedExecDev),
                          stBot.acExecDeviceID);
        iRc = bf_chat__db_count_conv_queued(pstDb, pstJ->i64ConvID, &i64QueuedCnt);
      }
      if (DM_OK == iRc)
      {
        eRoute = bf_chat__msg_send_decide_route(pstDb, pstJ, &stBot, i64QueuedCnt, i64Now,
                                                &i64SteerTurnID);
      }
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__db_apply_send_route(pstDb, pstJ, &stBot, bHasBot, eRoute, i64QueuedCnt,
                                       i64SteerTurnID, i64ProjID, i64Now, &eState, &pcCardJson,
                                       &i64TurnID);
  }

  /* Step 4: 分配严格递增 conv_seq、落库消息并准备即时派发/未读 */
  if (DM_OK == iRc)
  {
    iRc = bf_chat__db_alloc_conv_seq(pstDb, pstJ->i64ConvID, &i64NextSeq);
  }
  if (DM_OK == iRc)
  {
    iRc =
        bf_chat__db_insert_user_msg(pstDb, pstJ, i64NextSeq, eState, pcCardJson, i64TurnID, i64Now);
  }
  if ((DM_OK == iRc) && (i64TurnID > 0))
  {
    iRc = bf_chat__db_prepare_imm_dispatch(pstDb, pstJ, &stBot, acKind, i64NextSeq, i64TurnID,
                                           i64Now, i64QueuedCnt);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__db_insert_pending_unreads(pstDb, pstJ, i64NextSeq, i64Now);
  }

  /* Step 5: 推进会话游标 */
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_conv SET last_seq=?1, last_msg_ms=?2, updated_ms=?2 WHERE id=?3;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64NextSeq);
      (void)dm_db_bind_int64(pstStmt, 2, i64Now);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64ConvID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  if (DM_OK == iRc)
  {
    return dm_db_commit(pstDb);
  }
  dm_db_rollback(pstDb);
  return iRc;
}

static void bf_chat__msg_send_notify_extra_steer(dm_in const msg_send_job_st *pstJ)
{
  uint32 u32K = 0u;
  if ((NULL == pstJ) || (0u == pstJ->u32ExtraSyncMsgCount))
  {
    return;
  }
  for (u32K = 0u; u32K < pstJ->u32ExtraSyncMsgCount; u32K++)
  {
    if ('\0' != pstJ->aacExtraSyncMsgUIDs[u32K][0])
    {
      bf_chat__notify_sync_change("msg", pstJ->aacExtraSyncMsgUIDs[u32K], NULL);
    }
  }
  bf_chat__emit_msg_dispatched_push(&pstJ->stImmDispatch);
}

static int bf_chat__queue_promote_idle_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  msg_send_job_st *pstJ = (msg_send_job_st *)pvUser;
  bf_chat_bot_st stBot;
  int64 i64Now = bf_now_utc_ms();
  int64 i64TurnID = 0;
  bool_t bAhead = DM_FALSE;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
    return iRc;
  memset(&stBot, 0, sizeof(stBot));
  if (!bf_chat__db_queue_promote_ready(pstDb, pstJ->i64ConvID, pstJ->stOut.i64MsgID,
                                       pstJ->stOut.i64ConvSeq, pstJ->i64ResolvedBotID,
                                       &pstJ->stSnap, i64Now, &pstJ->stOut.eQueueState, &bAhead) ||
      ((0 != strcmp(pstJ->acResolvedKind, "dm_human")) &&
       bf_chat__db_find_dm_human_queued_conv(pstDb, pstJ->i64ResolvedBotID, NULL, NULL) &&
       (bAhead = DM_TRUE)))
  {
    pstJ->bPromoteSkipped = DM_TRUE;
    if (DM_TRUE == bAhead)
    {
      pstJ->bAutoWakeQueue = DM_TRUE;
      pstJ->i64WakeBotID = pstJ->i64ResolvedBotID;
    }
    return dm_db_commit(pstDb);
  }
  iRc = bf_chat__db_load_active_bot(pstDb, pstJ->i64ResolvedBotID, &stBot);
  if (DM_OK == iRc)
    iRc =
        bf_chat__db_msg_send_insert_turn(pstDb, pstJ, &stBot, pstJ->i64ProjID, i64Now, &i64TurnID);
  if (DM_OK == iRc)
    iRc = bf_chat__db_queue_mark_dispatched(pstDb, pstJ->i64ConvID, pstJ->stOut.i64MsgID, i64TurnID,
                                            pstJ->stImmDispatch.acTurnUID, i64Now);
  if (DM_OK == iRc)
    iRc = bf_chat__db_prepare_imm_dispatch(pstDb, pstJ, &stBot, pstJ->acResolvedKind,
                                           pstJ->stOut.i64ConvSeq, i64TurnID, i64Now, 0);
  if (DM_OK == iRc)
    iRc = dm_db_commit(pstDb);
  if (DM_OK == iRc)
  {
    pstJ->stOut.eQueueState = BF_QSTATE_DISPATCHED;
    pstJ->stOut.i64TurnID = i64TurnID;
    bf_chat__copy_str(pstJ->stOut.acTurnUID, sizeof(pstJ->stOut.acTurnUID),
                      pstJ->stImmDispatch.acTurnUID);
    return DM_OK;
  }
  pstJ->stOut.eQueueState = BF_QSTATE_QUEUED;
  pstJ->stOut.i64TurnID = 0;
  pstJ->stOut.acTurnUID[0] = '\0';
  dm_db_rollback(pstDb);
  return iRc;
}

static void bf_chat__msg_send_finish_common(dm_in int iRc, dm_io msg_send_job_st *pstJ)
{
  if ((DM_OK == iRc) && (!pstJ->stOut.bDedupHit))
  {
    const char *pcCard = (DM_TRUE == pstJ->bIsSteer) ? "{\"steered\":true}" : "{}";
    if (0 == strcmp(pstJ->acSenderType, "human"))
    {
      bf_chat__collab_on_human_activity(pstJ->i64ProjID);
    }
    else if ((0 == strcmp(pstJ->acSenderType, "bot")) && (pstJ->i64SenderBotID > 0))
    {
      bf_chat_reset_proj_pingpong(pstJ->i64ProjID, DM_TRUE);
    }
    bf_chat__notify_sync_change("msg", pstJ->stOut.acMsgUID, NULL);
    if ((DM_TRUE == pstJ->bIsSteer) && (pstJ->stOut.i64TurnID > 0))
    {
      int iSteerRc =
          (NULL != g_stBfChatMgr.stHooks.pfOnSteer)
              ? g_stBfChatMgr.stHooks.pfOnSteer(&pstJ->stImmDispatch, g_stBfChatMgr.stHooks.pvUser)
              : DM_UNSUPPORTED;
      if (DM_OK != iSteerRc)
      {
        bf_chat__requeue_failed_steer(
            pstJ->i64ConvID, pstJ->stImmDispatch.i64BotID, pstJ->stOut.i64TurnID, iSteerRc,
            pstJ->stImmDispatch.ai64FedMsgIDs, pstJ->stImmDispatch.u32FedCount);
        bf_chat__emit_msg_requeued_push(pstJ->i64ConvID, pstJ->stImmDispatch.i64BotID,
                                        pstJ->stImmDispatch.ai64FedMsgIDs,
                                        pstJ->stImmDispatch.u32FedCount);
        pstJ->stOut.eQueueState = BF_QSTATE_QUEUED;
        pstJ->stOut.i64TurnID = 0;
        bf_chat__copy_str(pstJ->stOut.acActualDeliveryMode,
                          sizeof(pstJ->stOut.acActualDeliveryMode), "queued");
      }
      else
        bf_chat__msg_send_notify_extra_steer(pstJ);
    }
    else if (pstJ->stOut.i64TurnID > 0)
    {
      if (DM_TRUE == pstJ->bIsFirstSessionTurn)
        bf_chat__prepend_bot_assets_preamble(pstJ->i64ProjID, pstJ->stImmDispatch.i64BotID,
                                             &pstJ->stImmDispatch.pcMergedPrompt);
      bf_chat__clear_bot_task_submitted(pstJ->stImmDispatch.i64BotID);
      bf_chat__clear_bot_conv_sent(pstJ->stImmDispatch.i64BotID);
      bf_chat__cache_set_active_turn(pstJ->stImmDispatch.i64BotID, pstJ->stOut.i64TurnID,
                                     pstJ->i64ConvID);
      bf_chat_mailbox_mark_active(pstJ->stImmDispatch.i64BotID, pstJ->stImmDispatch.acBotUID,
                                  pstJ->stOut.i64TurnID, pstJ->stImmDispatch.acTurnUID,
                                  pstJ->i64ConvID, pstJ->stImmDispatch.acExecDeviceID);
      if (NULL != g_stBfChatMgr.stHooks.pfOnDispatch)
        g_stBfChatMgr.stHooks.pfOnDispatch(&pstJ->stImmDispatch, g_stBfChatMgr.stHooks.pvUser);
    }
    if ((DM_TRUE == pstJ->bTriggerInterruptSend) && (pstJ->i64InterruptBotID > 0) &&
        (NULL != g_stBfChatMgr.stHooks.pfOnInterruptAndSend))
    {
      int iIntRc = DM_OK;
      bf_chat_mailbox_arm_preempt_msg(pstJ->i64InterruptBotID, pstJ->i64InterruptTurnID,
                                      pstJ->i64ConvID, pstJ->stOut.i64MsgID);
      iIntRc = g_stBfChatMgr.stHooks.pfOnInterruptAndSend(
          pstJ->i64InterruptTurnID, pstJ->i64InterruptBotID, pstJ->i64ConvID, pstJ->stOut.i64MsgID,
          pstJ->bPreemptResumeOldConv, g_stBfChatMgr.stHooks.pvUser);
      if (DM_OK == iIntRc)
        pstJ->stOut.eQueueState = BF_QSTATE_DISPATCHED;
      else
      {
        bf_chat__handle_interrupt_send_fail(iIntRc, pstJ->i64InterruptTurnID,
                                            pstJ->i64InterruptBotID, pstJ->i64ConvID);
        pstJ->stOut.eQueueState = BF_QSTATE_QUEUED;
        bf_chat__copy_str(pstJ->stOut.acActualDeliveryMode,
                          sizeof(pstJ->stOut.acActualDeliveryMode), "queued");
      }
    }
    bf_chat_timeline_emit_msg_created_push_ex(
        &pstJ->stOut, pstJ->i64ConvID, pstJ->i64ReplyToMsgID, pstJ->i64CreatedMs,
        pstJ->acSenderType, pstJ->acClientMsgID, pstJ->pcBodyText, pstJ->pcAttachmentsJson, pcCard);
    if ((DM_FALSE == pstJ->bIsSteer) && (pstJ->stOut.i64TurnID > 0) &&
        (pstJ->stImmDispatch.u32FedCount > 0u))
      bf_chat__emit_msg_dispatched_push(&pstJ->stImmDispatch);
    if ((DM_TRUE == pstJ->bAutoWakeQueue) && (pstJ->i64WakeBotID > 0))
      (void)bf_chat_wake_dispatch_queued(pstJ->i64ConvID, pstJ->i64WakeBotID, NULL, NULL);
    for (uint32 u32E = 0u; u32E < pstJ->u32ExtraBotCnt; u32E++)
      (void)bf_chat_wake_dispatch_queued(pstJ->i64ConvID, pstJ->ai64ExtraBots[u32E], NULL, NULL);
  }
  if (NULL != pstJ->pfDone)
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  bf_chat_dispatch_out_free(&pstJ->stImmDispatch);
  if (NULL != pstJ->pcBodyText)
    dm_free_tag(pstJ->pcBodyText);
  if (NULL != pstJ->pcAttachmentsJson)
    dm_free_tag(pstJ->pcAttachmentsJson);
  dm_free_tag(pstJ);
}

static void bf_chat__queue_promote_idle_done(dm_in int iRc, dm_io void *pvUser)
{
  msg_send_job_st *pstJ = (msg_send_job_st *)pvUser;
  if ((DM_OK == iRc) && (DM_FALSE == pstJ->bPromoteSkipped) && (pstJ->stOut.i64TurnID > 0))
  {
    bf_chat__msg_send_finish_common(DM_OK, pstJ);
    return;
  }
  bf_chat_mailbox_release_launch(pstJ->i64ResolvedBotID, pstJ->i64ConvID);
  if (DM_OK != iRc)
    pstJ->stOut.eQueueState = BF_QSTATE_QUEUED;
  pstJ->stOut.i64TurnID = 0;
  pstJ->stOut.acTurnUID[0] = '\0';
  bf_chat__copy_str(pstJ->stOut.acActualDeliveryMode, sizeof(pstJ->stOut.acActualDeliveryMode),
                    (BF_QSTATE_WITHDRAWN == pstJ->stOut.eQueueState) ? "withdrawn" : "queued");
  if ((BF_QSTATE_QUEUED == pstJ->stOut.eQueueState) && (DM_FALSE == pstJ->bAutoWakeQueue))
    bf_chat__retire_exit_drain(pstJ->i64ConvID, pstJ->i64ResolvedBotID, "queue_promote_retry");
  bf_chat__msg_send_finish_common(DM_OK, pstJ);
}

static void bf_chat__msg_send_done(dm_in int iRc, dm_io void *pvUser)
{
  msg_send_job_st *pstJ = (msg_send_job_st *)pvUser;
  if ((DM_OK == iRc) && (DM_TRUE == pstJ->bDedupProbeDevOnline))
    pstJ->stOut.bExecDeviceOffline = !bf_chat__is_device_online(pstJ->acResolvedExecDev);
  if ((DM_OK == iRc) && (!pstJ->stOut.bDedupHit) && (DM_TRUE == pstJ->bQueueDeferProbe) &&
      (pstJ->i64ResolvedBotID > 0))
  {
    bool_t bLiveOffline = !bf_chat__is_device_online(pstJ->acResolvedExecDev);
    bool_t bLiveBusy = bf_chat_mailbox_is_bot_busy(pstJ->i64ResolvedBotID, NULL, NULL) ||
                       (bf_chat_mailbox_preempt_conv(pstJ->i64ResolvedBotID) > 0);
    bool_t bLiveRetiring = bf_chat__is_bot_retiring_or_handoff(pstJ->i64ResolvedBotID);
    if (bLiveOffline || bLiveBusy || bLiveRetiring)
    {
      pstJ->stOut.bExecDeviceOffline = bLiveOffline;
      pstJ->stOut.eQueueState = BF_QSTATE_QUEUED;
      pstJ->stOut.i64TurnID = 0;
      bf_chat__copy_str(pstJ->stOut.acActualDeliveryMode, sizeof(pstJ->stOut.acActualDeliveryMode),
                        "queued");
      bf_chat__msg_send_finish_common(DM_OK, pstJ);
      return;
    }
    if (!bf_chat_mailbox_reserve_launch(pstJ->i64ResolvedBotID, pstJ->i64ConvID))
    {
      bf_chat__retire_exit_drain(pstJ->i64ConvID, pstJ->i64ResolvedBotID, "queue_promote_retry");
      bf_chat__msg_send_finish_common(DM_OK, pstJ);
      return;
    }
    bf_chat__snap_capture(&pstJ->stSnap, pstJ->i64ResolvedBotID);
    if (DM_OK !=
        dm_db_submit(bf_chat__queue_promote_idle_db_job, bf_chat__queue_promote_idle_done, pstJ))
    {
      bf_chat_mailbox_release_launch(pstJ->i64ResolvedBotID, pstJ->i64ConvID);
      bf_chat__retire_exit_drain(pstJ->i64ConvID, pstJ->i64ResolvedBotID, "queue_promote_retry");
      bf_chat__msg_send_finish_common(DM_OK, pstJ);
    }
    return;
  }
  bf_chat__msg_send_finish_common(iRc, pstJ);
}

int bf_chat_msg_send(dm_in const bf_chat_msg_send_in_st *pstIn, dm_in bf_chat_msg_send_cb pfDone,
                     dm_io void *pvUser)
{
  msg_send_job_st *pstJ = NULL;
  bool_t bHasBody = DM_FALSE;
  bool_t bHasAttach = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstIn) || ((pstIn->i64ConvID <= 0) && ('\0' == pstIn->acConvUID[0])))
  {
    return DM_INVALID;
  }
  bHasBody = !bf_chat__str_blank(pstIn->pcBodyText);
  bHasAttach = bf_chat__attachments_nonempty(pstIn->pcAttachmentsJson);
  if ((!bHasBody) && (!bHasAttach))
  {
    return DM_INVALID;
  }
  if ((NULL != pstIn->pcSenderType) && ('\0' != pstIn->pcSenderType[0]))
  {
    if ((0 != strcmp(pstIn->pcSenderType, "human")) && (0 != strcmp(pstIn->pcSenderType, "bot")) &&
        (0 != strcmp(pstIn->pcSenderType, "system")))
    {
      return DM_INVALID;
    }
    if ((0 == strcmp(pstIn->pcSenderType, "bot")) && (pstIn->i64SenderBotID <= 0))
    {
      return DM_INVALID;
    }
  }

  pstJ = (msg_send_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ConvID = pstIn->i64ConvID;
  pstJ->i64TargetBotID = pstIn->i64TargetBotID;
  bf_chat__copy_str(pstJ->acConvUID, sizeof(pstJ->acConvUID), pstIn->acConvUID);
  bf_chat__copy_str(pstJ->acBotUID, sizeof(pstJ->acBotUID), pstIn->acBotUID);
  bf_chat__copy_str(pstJ->acReplyToMsgUID, sizeof(pstJ->acReplyToMsgUID), pstIn->acReplyToMsgUID);
  if ('\0' != pstJ->acConvUID[0])
  {
    pstJ->i64ConvID = bf_chat_conv_find_id_by_uid_cached(pstJ->acConvUID);
  }
  if ('\0' != pstJ->acBotUID[0])
  {
    pstJ->i64TargetBotID = bf_chat_bot_find_id_by_uid_cached(pstJ->acBotUID);
  }
  if (NULL != pstIn->pcClientMsgID)
  {
    bf_chat__copy_str(pstJ->acClientMsgID, sizeof(pstJ->acClientMsgID), pstIn->pcClientMsgID);
    bf_chat__copy_str(pstJ->stOut.acClientMsgID, sizeof(pstJ->stOut.acClientMsgID),
                      pstJ->acClientMsgID);
  }
  bf_chat__copy_str(pstJ->acSenderType, sizeof(pstJ->acSenderType),
                    ((NULL != pstIn->pcSenderType) && ('\0' != pstIn->pcSenderType[0]))
                        ? pstIn->pcSenderType
                        : "human");
  pstJ->i64SenderBotID = pstIn->i64SenderBotID;
  pstJ->pcBodyText = bf_chat__strdup((NULL != pstIn->pcBodyText) ? pstIn->pcBodyText : "");
  pstJ->pcAttachmentsJson =
      bf_chat__strdup(((NULL != pstIn->pcAttachmentsJson) && ('\0' != pstIn->pcAttachmentsJson[0]))
                          ? pstIn->pcAttachmentsJson
                          : "[]");
  pstJ->i64ReplyToMsgID = pstIn->i64ReplyToMsgID;
  pstJ->eDeliveryMode = pstIn->eDeliveryMode;
  bf_chat__copy_str(pstJ->acOriginDeviceID, sizeof(pstJ->acOriginDeviceID),
                    ((NULL != pstIn->pcOriginDeviceID) && ('\0' != pstIn->pcOriginDeviceID[0]))
                        ? pstIn->pcOriginDeviceID
                        : g_stBfChatMgr.acLocalDeviceID);
  bf_chat__snap_capture(&pstJ->stSnap, pstJ->i64TargetBotID);
  bf_chat__snap_capture_steer(&pstJ->stSnap, pstJ->i64ConvID);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  if ((NULL == pstJ->pcBodyText) || (NULL == pstJ->pcAttachmentsJson))
  {
    if (NULL != pstJ->pcBodyText)
    {
      dm_free_tag(pstJ->pcBodyText);
    }
    if (NULL != pstJ->pcAttachmentsJson)
    {
      dm_free_tag(pstJ->pcAttachmentsJson);
    }
    dm_free_tag(pstJ);
    return DM_ALLOC;
  }

  /* BF-475/BF-554/BF-648：显式 queue 不得刷断流式输出，仅非 queue 且可原生插队时落盘前半段 */
  if ((BF_DELIVERY_QUEUE != pstJ->eDeliveryMode) && (NULL != g_stBfChatMgr.stHooks.pfFlushPartial))
  {
    int64 i64FlushBot = pstJ->i64TargetBotID;
    if ((pstJ->i64ConvID > 0) &&
        (DM_TRUE ==
         bf_chat__can_pre_flush_steer(&pstJ->stSnap, pstJ->i64ConvID, i64FlushBot, &i64FlushBot)))
    {
      g_stBfChatMgr.stHooks.pfFlushPartial(pstJ->i64ConvID, i64FlushBot,
                                           g_stBfChatMgr.stHooks.pvUser);
    }
  }

  iRc = dm_db_submit(bf_chat__msg_send_db_job, bf_chat__msg_send_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ->pcBodyText);
    dm_free_tag(pstJ->pcAttachmentsJson);
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== 2. 原子 CAS 撤回（BF-263） ======================== */

typedef struct msg_withdraw_job
{
  int64 i64ConvID;
  int64 i64MsgID;
  char acMsgUid[BF_CHAT_UID_CAP];
  bf_chat_withdraw_out_st stOut;
  bf_chat_withdraw_cb pfDone;
  void *pvUser;
} msg_withdraw_job_st;

static int bf_chat__msg_withdraw_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  msg_withdraw_job_st *pstJ = (msg_withdraw_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  pstJ->stOut.i64ConvID = pstJ->i64ConvID;
  pstJ->stOut.i64MsgID = pstJ->i64MsgID;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  /* 单事务 BEGIN IMMEDIATE 原子 CAS：仅 QUEUED -> WITHDRAWN */
  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_msg SET queue_state='WITHDRAWN', updated_ms=?1 "
                   "WHERE id=?2 AND conv_id=?3 AND queue_state='QUEUED';",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64Now);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64MsgID);
  (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64ConvID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }

  if (1 == dm_db_changes(pstDb))
  {
    /* 撤回赢：读取原正文与附件返回给发起端回填输入框 */
    iRc = dm_db_prep(
        pstDb, "SELECT msg_uid, body_text, attachments_json FROM chat_msg WHERE id=?1;", &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64MsgID);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        bf_chat__copy_str(pstJ->acMsgUid, sizeof(pstJ->acMsgUid), dm_db_col_text(pstStmt, 0));
        pstJ->stOut.pcBodyText = bf_chat__strdup(dm_db_col_text(pstStmt, 1));
        pstJ->stOut.pcAttachmentsJson = bf_chat__strdup(dm_db_col_text(pstStmt, 2));
      }
      dm_db_finalize(pstStmt);
    }
    if ((NULL == pstJ->stOut.pcBodyText) || (NULL == pstJ->stOut.pcAttachmentsJson))
    {
      dm_db_rollback(pstDb);
      return DM_ALLOC;
    }
    return dm_db_commit(pstDb);
  }

  /* changes() == 0：精确区分领队已取走 vs 不存在/已撤回 */
  iRc = dm_db_prep(pstDb, "SELECT queue_state FROM chat_msg WHERE id=?1 AND conv_id=?2;", &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64MsgID);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ConvID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    bf_queue_state_en eCur = bf_chat__qstate_parse(dm_db_col_text(pstStmt, 0));
    dm_db_finalize(pstStmt);
    dm_db_rollback(pstDb);
    if ((BF_QSTATE_DISPATCHED == eCur) || (BF_QSTATE_SENT == eCur))
    {
      return BF_CHAT_E_ALREADY_DISPATCHED;
    }
    return DM_NOT_FOUND;
  }
  dm_db_finalize(pstStmt);
  dm_db_rollback(pstDb);
  return DM_NOT_FOUND;
}

static void bf_chat__msg_withdraw_done(dm_in int iRc, dm_io void *pvUser)
{
  msg_withdraw_job_st *pstJ = (msg_withdraw_job_st *)pvUser;
  if (DM_OK == iRc)
  {
    char acPush[256];
    bf_chat__notify_sync_change("msg", pstJ->acMsgUid, NULL);
    (void)snprintf(acPush, sizeof(acPush),
                   "{\"event\":\"msg_withdrawn\",\"conv_id\":%lld,\"msg_id\":%lld}",
                   (long long)pstJ->i64ConvID, (long long)pstJ->i64MsgID);
    bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "msg.withdraw", acPush);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  }
  bf_chat_withdraw_out_free(&pstJ->stOut);
  dm_free_tag(pstJ);
}

int bf_chat_msg_withdraw(dm_in int64 i64ConvID, dm_in int64 i64MsgID,
                         dm_in bf_chat_withdraw_cb pfDone, dm_io void *pvUser)
{
  msg_withdraw_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64ConvID <= 0) || (i64MsgID <= 0))
  {
    return DM_INVALID;
  }
  pstJ = (msg_withdraw_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ConvID = i64ConvID;
  pstJ->i64MsgID = i64MsgID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__msg_withdraw_db_job, bf_chat__msg_withdraw_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}
