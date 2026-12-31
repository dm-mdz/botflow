/**
 ******************************************************************************
 * @file    bf_biz_cluster_rturn_ctrl.c
 * @brief   跨设备 Bot 轮次控制面：ack-gated 异步取消（cancel_async 5000ms）、
 *          对称插队（steer 带 turn_uid/bot_uid）与对端断线收口（on_peer_lost）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.cluster.rturn"

#include "bf_biz_cluster_rturn_priv.h"
#include "common/bf_dfx_log.h"

#include <dm/utf8.h>

#include <stdio.h>
#include <string.h>

static bf_dfx_rl_bucket_st g_stRTurnFailRlBkt;
static bf_dfx_rl_bucket_st g_stRTurnPeerLostRlBkt;
static int64 g_ai64FaultedTurnIDs[BF_CL_RTURN_TABLE_MAX];
static uint32 g_u32FaultedHead = 0u;

void bf__cl_rturn_fault_ring_reset(void)
{
  memset(g_ai64FaultedTurnIDs, 0, sizeof(g_ai64FaultedTurnIDs));
  g_u32FaultedHead = 0u;
}

bool_t bf_cluster_rturn_is_faulted(dm_in int64 i64TurnID)
{
  uint32 u32I = 0u;
  if (i64TurnID <= 0)
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_CL_RTURN_TABLE_MAX; u32I++)
  {
    if (g_ai64FaultedTurnIDs[u32I] == i64TurnID)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bool_t bf_cluster_rturn_claim_fault_once(dm_in int64 i64TurnID)
{
  if (i64TurnID <= 0)
  {
    return DM_FALSE;
  }
  if (DM_TRUE == bf_cluster_rturn_is_faulted(i64TurnID))
  {
    return DM_FALSE;
  }
  g_ai64FaultedTurnIDs[g_u32FaultedHead % BF_CL_RTURN_TABLE_MAX] = i64TurnID;
  g_u32FaultedHead = (g_u32FaultedHead + 1u) % BF_CL_RTURN_TABLE_MAX;
  return DM_TRUE;
}

void bf__cl_rturn_sanitize_utf8_in_place(dm_io char *pcStr)
{
  size_t uLen = 0u;
  size_t uI = 0u;

  if (NULL == pcStr)
  {
    return;
  }
  uLen = strlen(pcStr);
  if (DM_TRUE == dm_utf8_is_valid(pcStr, uLen))
  {
    return;
  }
  while (uI < uLen)
  {
    size_t uStep = 0u;
    if (DM_OK == dm_utf8_decode_one(pcStr + uI, uLen - uI, NULL, &uStep))
    {
      uI += uStep;
    }
    else
    {
      pcStr[uI] = '?';
      uI += 1u;
    }
  }
}

void bf_cluster_rturn_format_user_err_zh(dm_in int iRc, dm_in const char *pcErrCode,
                                         dm_in uint32 u32ExtraSec, dm_out char *pcOut,
                                         dm_in size_t uCap)
{
  const char *pcCode = (NULL != pcErrCode) ? pcErrCode : "";

  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  if ((0 == strcmp(pcCode, "REMOTE_UID_MISSING")) || (0 == strcmp(pcCode, "REMOTE_SYNC_MISSING")))
  {
    bf_str_copy(pcOut, uCap, "跨设备会话数据尚未同步完成，请稍候片刻再重试");
  }
  else if (0 == strcmp(pcCode, "REMOTE_TURN_SILENCE_TIMEOUT"))
  {
    bf_str_copy(pcOut, uCap, "远端执行设备长时间未返回输出，已自动中止本轮执行，请核查后重试");
  }
  else if (0 == strcmp(pcCode, "VENDOR_COOLDOWN"))
  {
    if (u32ExtraSec > 0u)
    {
      (void)snprintf(pcOut, uCap,
                     "目标执行设备的模型服务正在冷却中，预计约 %u 秒后恢复，请稍后再试",
                     (unsigned)u32ExtraSec);
    }
    else
    {
      bf_str_copy(pcOut, uCap, "目标执行设备的模型服务正在冷却中，请稍后再试");
    }
  }
  else if ((0 == strcmp(pcCode, "PEER_OFFLINE")) || (DM_NOT_FOUND == iRc))
  {
    bf_str_copy(pcOut, uCap, "目标执行设备当前离线或未连通，请检查设备在线状态后重试");
  }
  else if (DM_ALLOC == iRc)
  {
    bf_str_copy(pcOut, uCap,
                "远端执行设备任务派发失败：消息编码异常或系统内存不足，请精简附件后重试");
  }
  else if (DM_OVERFLOW == iRc)
  {
    bf_str_copy(pcOut, uCap, "远端执行设备任务派发失败：本轮消息或附件内容过长，请拆分后重试");
  }
  else if (DM_TIMEOUT == iRc)
  {
    bf_str_copy(pcOut, uCap, "向远端执行设备派发任务超时，请检查网络连接后重试");
  }
  else if (DM_BUSY == iRc)
  {
    bf_str_copy(pcOut, uCap, "远端执行设备当前繁忙，请稍后重试");
  }
  else if (DM_PERM == iRc)
  {
    bf_str_copy(pcOut, uCap, "目标执行设备未开启远程执行权限，请在设备设置中确认后重试");
  }
  else
  {
    bf_str_copy(pcOut, uCap, "向远端执行设备派发任务失败，请检查设备连接状态后重试");
  }
}

static void bf__cl_rturn_emit_err_stream_push(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                              dm_in int64 i64TurnID, dm_in const char *pcErrCode,
                                              dm_in const char *pcErrMsg)
{
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  char *pcRaw = NULL;
  size_t uLen = 0u;

  if (i64ConvID <= 0)
  {
    return;
  }
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    return;
  }
  pstO = dm_json_mut_obj(pstDoc);
  if (NULL != pstO)
  {
    int64 i64NowMs = bf_now_utc_ms();
    dm_json_mut_set_root(pstDoc, pstO);
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "event", "turn_snapshot");
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "reason", "terminal");
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "phase", "error");
    (void)dm_json_mut_obj_add_int(pstDoc, pstO, "conv_id", i64ConvID);
    (void)dm_json_mut_obj_add_int(pstDoc, pstO, "bot_id", i64BotID);
    (void)dm_json_mut_obj_add_int(pstDoc, pstO, "turn_id", i64TurnID);
    (void)dm_json_mut_obj_add_int(pstDoc, pstO, "msg_id", 0);
    (void)dm_json_mut_obj_add_int(pstDoc, pstO, "terminal_msg_id", 0);
    (void)dm_json_mut_obj_add_int(pstDoc, pstO, "elapsed_ms", 0);
    (void)dm_json_mut_obj_add_int(pstDoc, pstO, "finished_at_ms", i64NowMs);
    (void)dm_json_mut_obj_add_int(pstDoc, pstO, "server_now_ms", i64NowMs);
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "abort_reason", "network_error");
    (void)dm_json_mut_obj_add_bool(pstDoc, pstO, "can_continue", DM_TRUE);
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "err_code",
                                  (NULL != pcErrCode) ? pcErrCode : "REMOTE_ERROR");
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "err_msg", (NULL != pcErrMsg) ? pcErrMsg : "");
    pcRaw = dm_json_write(pstDoc, &uLen);
  }
  dm_json_mut_free(pstDoc);
  if (NULL != pcRaw)
  {
    (void)push_emit((uint16)BF_CL_TOPIC_TURN_STREAM, "turn_snapshot", pcRaw, (uint32)uLen);
    dm_json_free(pcRaw);
  }
}

static void bf__cl_rturn_set_err_presence(dm_in int64 i64BotID, dm_in const char *pcTargetDev,
                                          dm_in const char *pcErrMsg)
{
  bf_push_presence_set_st stErrPres;
  bf_push_presence_st stCheck;
  const char *pcPeer = ((NULL != pcTargetDev) && ('\0' != pcTargetDev[0])) ? pcTargetDev : "remote";

  if (i64BotID <= 0)
  {
    return;
  }
  memset(&stErrPres, 0, sizeof(stErrPres));
  stErrPres.i64BotID = i64BotID;
  stErrPres.eState = BF_BOT_ST_ERROR;
  stErrPres.pcExecDeviceID = pcPeer;
  stErrPres.pcErrorSummary = (NULL != pcErrMsg) ? pcErrMsg : "";
  (void)push_presence_set_remote(pcPeer, 0u, 0u, &stErrPres);
  memset(&stCheck, 0, sizeof(stCheck));
  if ((DM_OK != push_presence_get(i64BotID, &stCheck)) || (BF_BOT_ST_ERROR != stCheck.eState))
  {
    (void)push_presence_set(&stErrPres);
  }
}

void bf__cl_rturn_emit_err_terminal(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                    dm_in int64 i64TurnID, dm_in const char *pcTargetDev,
                                    dm_in const char *pcErrCode, dm_in const char *pcErrMsg)
{
  bf__cl_rturn_emit_err_stream_push(i64ConvID, i64BotID, i64TurnID, pcErrCode, pcErrMsg);
  bf__cl_rturn_set_err_presence(i64BotID, pcTargetDev, pcErrMsg);
}

typedef struct bf__cl_fail_done_ctx
{
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TurnID;
  bool_t bHadOutSlot;
  char acTargetDev[BF_CLUSTER_DEV_ID_CAP];
  char acErrCode[64];
  char acZhMsg[256];
} bf__cl_fail_done_ctx_st;

static void bf__cl_rturn_fail_finish_done(dm_in int iRc, dm_in int64 i64ReplyMsgID,
                                          dm_in const char *pcReplyUid, dm_io void *pvUser)
{
  bf__cl_fail_done_ctx_st *pstC = (bf__cl_fail_done_ctx_st *)pvUser;
  (void)pcReplyUid;
  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK == iRc) && (i64ReplyMsgID > 0))
  {
    (void)bf_cluster_rturn_claim_fault_once(pstC->i64TurnID);
    bf__cl_rturn_emit_err_terminal(pstC->i64ConvID, pstC->i64BotID, pstC->i64TurnID,
                                   pstC->acTargetDev, pstC->acErrCode, pstC->acZhMsg);
    if (pstC->i64BotID > 0)
    {
      (void)bf_task_on_bot_turn_failed(pstC->i64ProjID, pstC->i64BotID, pstC->i64TurnID,
                                       pstC->acErrCode, pstC->acZhMsg);
    }
  }
  else if ((DM_OK == iRc) && (DM_TRUE == pstC->bHadOutSlot) &&
           (0 == strcmp(pstC->acErrCode, "REMOTE_UID_MISSING")))
  {
    bf__cl_rturn_emit_err_stream_push(pstC->i64ConvID, pstC->i64BotID, pstC->i64TurnID,
                                      pstC->acErrCode, pstC->acZhMsg);
  }
  dm_free_tag(pstC);
}

void bf__cl_rturn_fail_out_turn(dm_in int64 i64ProjID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                dm_in int64 i64TurnID, dm_in const char *pcTargetDev,
                                dm_in const char *pcErrCode, dm_in int iRc,
                                dm_in uint32 u32CooldownSec, dm_in const char *pcVendor)
{
  bf__cl_out_rturn_st stMeta;
  bf__cl_fail_done_ctx_st *pstCtx = NULL;
  int64 i64EffProj = i64ProjID;
  int64 i64EffConv = i64ConvID;
  int64 i64EffBot = i64BotID;
  const char *pcEffDev = (NULL != pcTargetDev) ? pcTargetDev : "";
  const char *pcEffCode =
      ((NULL != pcErrCode) && ('\0' != pcErrCode[0])) ? pcErrCode : "REMOTE_DISPATCH_FAILED";
  bool_t bHadOutSlot = DM_FALSE;
  char acZhMsg[256];

  if (DM_TRUE == bf_cluster_rturn_is_faulted(i64TurnID))
  {
    return;
  }
  memset(&stMeta, 0, sizeof(stMeta));
  bHadOutSlot = bf__cl_out_take(i64TurnID, &stMeta);
  if (DM_TRUE == bHadOutSlot)
  {
    if (i64EffProj <= 0)
      i64EffProj = stMeta.i64ProjID;
    if (i64EffConv <= 0)
      i64EffConv = stMeta.i64ConvID;
    if (i64EffBot <= 0)
      i64EffBot = stMeta.i64BotID;
    if ('\0' == pcEffDev[0])
      pcEffDev = stMeta.acTargetDev;
  }
  bf_cluster_rturn_format_user_err_zh(iRc, pcEffCode, u32CooldownSec, acZhMsg, sizeof(acZhMsg));
  BF_DFX_WARN_RL(&g_stRTurnFailRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u,
                 (&(bf_dfx_ctx_st){.pcOp = "RTURN_FAIL_OUT",
                                   .i64ConvID = i64EffConv,
                                   .i64BotID = i64EffBot,
                                   .i64TurnID = i64TurnID,
                                   .i32Rc = iRc}),
                 "err=%s dev=%s vendor=%s cd_sec=%u", pcEffCode, pcEffDev,
                 (NULL != pcVendor) ? pcVendor : "", (unsigned)u32CooldownSec);
  pstCtx = (bf__cl_fail_done_ctx_st *)dm_calloc_tag(1u, sizeof(*pstCtx), DM_MEM_TAG_SCENARIO);
  if (NULL == pstCtx)
  {
    (void)bf_chat_turn_finish(i64TurnID, i64EffConv, i64EffBot, acZhMsg, "{}", "error", NULL, NULL);
    return;
  }
  pstCtx->i64ProjID = i64EffProj;
  pstCtx->i64ConvID = i64EffConv;
  pstCtx->i64BotID = i64EffBot;
  pstCtx->i64TurnID = i64TurnID;
  pstCtx->bHadOutSlot = bHadOutSlot;
  bf_str_copy(pstCtx->acTargetDev, sizeof(pstCtx->acTargetDev), pcEffDev);
  bf_str_copy(pstCtx->acErrCode, sizeof(pstCtx->acErrCode), pcEffCode);
  bf_str_copy(pstCtx->acZhMsg, sizeof(pstCtx->acZhMsg), acZhMsg);
  if (DM_OK != bf_chat_turn_finish(i64TurnID, i64EffConv, i64EffBot, acZhMsg, "{}", "error",
                                   bf__cl_rturn_fail_finish_done, pstCtx))
  {
    dm_free_tag(pstCtx);
  }
}

typedef struct bf__cl_reconcile_ctx
{
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TurnID;
  uint32 u32CooldownSec;
  int64 i64CooldownResetAtMs;
  bool_t bHadPayload;
  bool_t bHadOutSlot;
  char acStatus[24];
  char acExecDev[BF_CLUSTER_DEV_ID_CAP];
  char acVendor[32];
  char acErrCode[64];
  char acTtlSource[32];
  char acZhReply[256];
  char acRawDetail[256];
  bf_cluster_rturn_reconcile_done_cb pfDone;
  void *pvUser;
} bf__cl_reconcile_ctx_st;

static void bf__cl_rturn_reconcile_finish_done(dm_in int iRc, dm_in int64 i64ReplyMsgID,
                                               dm_in const char *pcReplyUid, dm_io void *pvUser)
{
  bf__cl_reconcile_ctx_st *pstC = (bf__cl_reconcile_ctx_st *)pvUser;
  bool_t bCommitted = DM_FALSE;

  (void)pcReplyUid;
  if (NULL == pstC)
  {
    return;
  }
  if (DM_OK == iRc)
  {
    if (DM_TRUE == pstC->bHadPayload)
    {
      bCommitted = (i64ReplyMsgID > 0) ? DM_TRUE : DM_FALSE;
    }
    else
    {
      bCommitted = ((i64ReplyMsgID > 0) || (DM_TRUE == pstC->bHadOutSlot)) ? DM_TRUE : DM_FALSE;
    }
  }
  if (DM_TRUE == bCommitted)
  {
    if (0 == strcmp(pstC->acStatus, "done"))
    {
      bf_chat_requeue_busy_reset(pstC->i64BotID, pstC->i64ConvID);
      if (('\0' != pstC->acExecDev[0]) && ('\0' != pstC->acVendor[0]))
      {
        (void)bf_cluster_cooldown_clear(pstC->acExecDev, pstC->acVendor);
      }
    }
    else if (0 == strcmp(pstC->acStatus, "error"))
    {
      const char *pcCode = ('\0' != pstC->acErrCode[0]) ? pstC->acErrCode : "REMOTE_TURN_ERROR";
      (void)bf_cluster_rturn_claim_fault_once(pstC->i64TurnID);
      if (((pstC->u32CooldownSec > 0u) || (pstC->i64CooldownResetAtMs > 0)) &&
          ('\0' != pstC->acExecDev[0]) && ('\0' != pstC->acVendor[0]))
      {
        bf_cluster_cooldown_mark(pstC->acExecDev, pstC->acVendor,
                                 ('\0' != pstC->acErrCode[0]) ? pstC->acErrCode : "QUOTA_EXHAUSTED",
                                 pstC->acRawDetail, pstC->u32CooldownSec * 1000u,
                                 pstC->i64CooldownResetAtMs, pstC->acTtlSource);
      }
      bf__cl_rturn_set_err_presence(pstC->i64BotID, pstC->acExecDev, pstC->acZhReply);
      (void)bf_task_on_bot_turn_failed(pstC->i64ProjID, pstC->i64BotID, pstC->i64TurnID, pcCode,
                                       pstC->acZhReply);
    }
    if (NULL != pstC->pfDone)
    {
      pstC->pfDone(DM_OK, DM_FALSE, pstC->pvUser);
    }
  }
  else if (NULL != pstC->pfDone)
  {
    pstC->pfDone(iRc, (DM_OK == iRc) ? DM_TRUE : DM_FALSE, pstC->pvUser);
  }
  dm_free_tag(pstC);
}

static bool_t bf__cl_rturn_parse_requeue_busy(dm_in const bf_cluster_rturn_reconcile_in_st *pstIn,
                                              dm_in const char *pcFallbackDev,
                                              dm_out bf_chat_requeue_busy_in_st *pstOut)
{
  bool_t bRequeueFlag = DM_FALSE;

  memset(pstOut, 0, sizeof(*pstOut));
  if ((0 != strcmp(pstIn->pcStatus, "error")) || (NULL == pstIn->pcErrCode) ||
      (0 != strcmp(pstIn->pcErrCode, "BOT_BUSY")))
    return DM_FALSE;

  pstOut->i64TurnID = pstIn->i64TurnID;
  pstOut->i64ConvID = pstIn->i64ConvID;
  pstOut->i64BotID = pstIn->i64BotID;
  if ((NULL != pstIn->pcUsageJson) && ('\0' != pstIn->pcUsageJson[0]))
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstDoc =
        dm_json_read(pstIn->pcUsageJson, strlen(pstIn->pcUsageJson), 2048u, &iErr);
    if (NULL != pstDoc)
    {
      const dm_json_val_t *pstRoot = dm_json_doc_root(pstDoc);
      bRequeueFlag = dm_json_bool(pstRoot, "/requeue_busy", DM_FALSE);
      pstOut->i64ActiveTurnID = dm_json_int(pstRoot, "/active_turn_id", 0);
      pstOut->i64ActiveConvID = dm_json_int(pstRoot, "/active_conv_id", 0);
      bf_str_copy(pstOut->acActiveTurnUID, sizeof(pstOut->acActiveTurnUID),
                  dm_json_str(pstRoot, "/active_turn_uid", ""));
      bf_str_copy(pstOut->acActiveBotUID, sizeof(pstOut->acActiveBotUID),
                  dm_json_str(pstRoot, "/active_bot_uid", ""));
      bf_str_copy(pstOut->acActiveExecDev, sizeof(pstOut->acActiveExecDev),
                  dm_json_str(pstRoot, "/active_exec_dev", ""));
      dm_json_doc_free(pstDoc);
    }
  }
  if ('\0' == pstOut->acActiveExecDev[0])
    bf_str_copy(pstOut->acActiveExecDev, sizeof(pstOut->acActiveExecDev),
                (NULL != pcFallbackDev) ? pcFallbackDev : "");
  if (DM_TRUE == bRequeueFlag)
    return DM_TRUE;
  /* Legacy Follower compat: BOT_BUSY with active turn metadata or another live turn on Primary */
  if ((pstOut->i64ActiveTurnID > 0) || (NULL != bf__cl_out_find(0, pstIn->i64BotID)))
    return DM_TRUE;
  {
    bf_push_presence_st stPres;
    memset(&stPres, 0, sizeof(stPres));
    if ((DM_OK == push_presence_get(pstIn->i64BotID, &stPres)) &&
        (BF_BOT_ST_IDLE != stPres.eState) && (BF_BOT_ST_ERROR != stPres.eState) &&
        (BF_BOT_ST_OFFLINE != stPres.eState) && (stPres.i64ActiveTurnID > 0) &&
        (stPres.i64ActiveTurnID != pstIn->i64TurnID))
    {
      pstOut->i64ActiveTurnID = stPres.i64ActiveTurnID;
      pstOut->i64ActiveConvID = stPres.i64ActiveConvID;
      bf_str_copy(pstOut->acActiveTurnUID, sizeof(pstOut->acActiveTurnUID), stPres.acActiveTurnUID);
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void bf__cl_rturn_reconcile_requeue_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__cl_reconcile_ctx_st *pstC = (bf__cl_reconcile_ctx_st *)pvUser;
  int iFinRc = DM_OK;

  if (NULL == pstC)
    return;
  if (DM_OK == iRc)
  {
    if (NULL != pstC->pfDone)
      pstC->pfDone(DM_OK, DM_FALSE, pstC->pvUser);
    dm_free_tag(pstC);
    return;
  }
  BF_DFX_WARN_RL(&g_stRTurnFailRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u,
                 (&(bf_dfx_ctx_st){.pcOp = "RTURN_REQUEUE_FALLBACK_ERR",
                                   .i64ConvID = pstC->i64ConvID,
                                   .i64BotID = pstC->i64BotID,
                                   .i64TurnID = pstC->i64TurnID,
                                   .i32Rc = iRc}),
                 "err=%s dev=%s", pstC->acErrCode, pstC->acExecDev);
  bf_cluster_rturn_format_user_err_zh((DM_OVERFLOW == iRc) ? DM_OVERFLOW : DM_BUSY, pstC->acErrCode,
                                      pstC->u32CooldownSec, pstC->acZhReply,
                                      sizeof(pstC->acZhReply));
  pstC->bHadPayload = ('\0' != pstC->acZhReply[0]) ? DM_TRUE : DM_FALSE;
  iFinRc = bf_chat_turn_finish_ex(pstC->i64TurnID, pstC->i64ConvID, pstC->i64BotID, pstC->acZhReply,
                                  "", 0, "{}", "error", bf__cl_rturn_reconcile_finish_done, pstC);
  if (DM_OK != iFinRc)
  {
    if (NULL != pstC->pfDone)
      pstC->pfDone(iFinRc, DM_FALSE, pstC->pvUser);
    dm_free_tag(pstC);
  }
}

int bf_cluster_rturn_reconcile_finish_async(dm_in const bf_cluster_rturn_reconcile_in_st *pstIn,
                                            dm_in bf_cluster_rturn_reconcile_done_cb pfDone,
                                            dm_io void *pvUser)
{
  bf_cluster_rturn_out_meta_st stOutMeta;
  bf_chat_requeue_busy_in_st stReqIn;
  bf__cl_reconcile_ctx_st *pstC = NULL;
  const char *pcReply = NULL;
  const char *pcThink = NULL;
  const char *pcUsage = NULL;
  const char *pcFinalReply = NULL;
  bool_t bHadOutSlot = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstIn) || (pstIn->i64TurnID <= 0) || (pstIn->i64ConvID <= 0) ||
      (pstIn->i64BotID <= 0) || (NULL == pstIn->pcStatus) || ('\0' == pstIn->pcStatus[0]))
  {
    return DM_INVALID;
  }
  if (DM_TRUE == bf_cluster_rturn_is_faulted(pstIn->i64TurnID))
  {
    if (NULL != pfDone)
    {
      pfDone(DM_OK, DM_TRUE, pvUser);
    }
    return DM_OK;
  }
  memset(&stOutMeta, 0, sizeof(stOutMeta));
  if ((0 == strcmp(pstIn->pcStatus, "done")) || (0 == strcmp(pstIn->pcStatus, "error")))
  {
    bHadOutSlot = bf_cluster_rturn_take_out_meta(pstIn->i64TurnID, &stOutMeta);
  }
  else
  {
    bf_cluster_rturn_on_reconciled(pstIn->i64TurnID);
  }
  pstC = (bf__cl_reconcile_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    return DM_ALLOC;
  }
  pcReply = (NULL != pstIn->pcReplyText) ? pstIn->pcReplyText : "";
  pcThink = (NULL != pstIn->pcThinkingText) ? pstIn->pcThinkingText : "";
  pcUsage =
      ((NULL != pstIn->pcUsageJson) && ('\0' != pstIn->pcUsageJson[0])) ? pstIn->pcUsageJson : "{}";
  pstC->i64ProjID = stOutMeta.i64ProjID;
  pstC->i64ConvID = pstIn->i64ConvID;
  pstC->i64BotID = pstIn->i64BotID;
  pstC->i64TurnID = pstIn->i64TurnID;
  pstC->u32CooldownSec = pstIn->u32CooldownSec;
  pstC->i64CooldownResetAtMs = pstIn->i64CooldownResetAtMs;
  pstC->bHadOutSlot = bHadOutSlot;
  bf_str_copy(pstC->acStatus, sizeof(pstC->acStatus), pstIn->pcStatus);
  bf_str_copy(pstC->acExecDev, sizeof(pstC->acExecDev),
              ((NULL != pstIn->pcExecDev) && ('\0' != pstIn->pcExecDev[0]))
                  ? pstIn->pcExecDev
                  : stOutMeta.acTargetDev);
  bf_str_copy(pstC->acVendor, sizeof(pstC->acVendor),
              ((NULL != pstIn->pcVendor) && ('\0' != pstIn->pcVendor[0])) ? pstIn->pcVendor
                                                                          : stOutMeta.acVendor);
  bf_str_copy(pstC->acErrCode, sizeof(pstC->acErrCode),
              (NULL != pstIn->pcErrCode) ? pstIn->pcErrCode : "");
  bf_str_copy(pstC->acTtlSource, sizeof(pstC->acTtlSource),
              ((NULL != pstIn->pcTtlSource) && ('\0' != pstIn->pcTtlSource[0])) ? pstIn->pcTtlSource
                                                                                : "default_ttl");
  bf_str_copy(pstC->acRawDetail, sizeof(pstC->acRawDetail), pcReply);
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;

  if (DM_TRUE == bf__cl_rturn_parse_requeue_busy(pstIn, pstC->acExecDev, &stReqIn))
  {
    iRc = bf_chat_requeue_busy_turn_by_id(&stReqIn, bf__cl_rturn_reconcile_requeue_done, pstC);
    if (DM_OK != iRc)
    {
      dm_free_tag(pstC);
    }
    return iRc;
  }

  pcFinalReply = pcReply;
  if (0 == strcmp(pstIn->pcStatus, "error"))
  {
    bf_cluster_rturn_format_user_err_zh(DM_FAILD, pstC->acErrCode, pstC->u32CooldownSec,
                                        pstC->acZhReply, sizeof(pstC->acZhReply));
    pcFinalReply = pstC->acZhReply;
  }
  pstC->bHadPayload = (('\0' != pcFinalReply[0]) || ('\0' != pcThink[0])) ? DM_TRUE : DM_FALSE;

  iRc = bf_chat_turn_finish_ex(pstC->i64TurnID, pstC->i64ConvID, pstC->i64BotID, pcFinalReply,
                               pcThink, pstIn->i64ThinkingMs, pcUsage, pstC->acStatus,
                               bf__cl_rturn_reconcile_finish_done, pstC);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstC);
  }
  return iRc;
}

typedef struct bf__cl_rcancel_ctx
{
  bf_cluster_rturn_cancel_cb pfDone;
  void *pvDoneUser;
  int64 i64OutTurnID;
  int64 i64OutBotID;
} bf__cl_rcancel_ctx_st;

static bool_t bf__cl_rturn_resolve_remote_target(
    dm_in int64 i64TurnID, dm_in int64 i64BotID, dm_in const char *pcTurnUID,
    dm_in const char *pcBotUID, dm_in bool_t bRemoveOutSlot, dm_out char *pcTargetDev,
    dm_in size_t uDevCap, dm_out int64 *pi64TurnOut, dm_out char *pcTurnUidOut,
    dm_in size_t uTurnCap, dm_out char *pcBotUidOut, dm_in size_t uBotCap)
{
  bf__cl_out_rturn_st *pstOut = NULL;
  bf_cluster_status_st stCl;

  pcTargetDev[0] = '\0';
  pcTurnUidOut[0] = '\0';
  pcBotUidOut[0] = '\0';
  *pi64TurnOut = 0;

  memset(&stCl, 0, sizeof(stCl));
  (void)bf_cluster_status_get(&stCl);

  pstOut = bf__cl_out_find(i64TurnID, i64BotID);
  if (NULL != pstOut)
  {
    bf_str_copy(pcTargetDev, uDevCap, pstOut->acTargetDev);
    *pi64TurnOut = pstOut->i64TurnID;
    bf_str_copy(pcTurnUidOut, uTurnCap,
                ((NULL != pcTurnUID) && ('\0' != pcTurnUID[0])) ? pcTurnUID : pstOut->acTurnUid);
    bf_str_copy(pcBotUidOut, uBotCap,
                ((NULL != pcBotUID) && ('\0' != pcBotUID[0])) ? pcBotUID : pstOut->acBotUid);
    if (DM_TRUE == bRemoveOutSlot)
    {
      memset(pstOut, 0, sizeof(*pstOut));
      bf__cl_rturn_keepalive_sync();
    }
    return ('\0' != pcTargetDev[0]) ? DM_TRUE : DM_FALSE;
  }

  {
    bf_push_presence_st stPres;
    memset(&stPres, 0, sizeof(stPres));
    if ((i64BotID <= 0) || (DM_OK != push_presence_get(i64BotID, &stPres)) ||
        (BF_BOT_ST_IDLE == stPres.eState) || ('\0' == stPres.acExecDeviceID[0]) ||
        (0 == strcmp(stPres.acExecDeviceID, "local")) ||
        (0 == strcmp(stPres.acExecDeviceID, stCl.acLocalDeviceID)))
    {
      return DM_FALSE;
    }
    bf_str_copy(pcTargetDev, uDevCap, stPres.acExecDeviceID);
    *pi64TurnOut = 0;
    bf_str_copy(pcTurnUidOut, uTurnCap,
                ((NULL != pcTurnUID) && ('\0' != pcTurnUID[0])) ? pcTurnUID
                                                                : stPres.acActiveTurnUID);
    if ((NULL != pcBotUID) && ('\0' != pcBotUID[0]))
    {
      bf_str_copy(pcBotUidOut, uBotCap, pcBotUID);
    }
    else if ('\0' != stPres.acBotUID[0])
    {
      bf_str_copy(pcBotUidOut, uBotCap, stPres.acBotUID);
    }
    else if (DM_OK != bf_chat_bot_get_uid_cached(i64BotID, pcBotUidOut, uBotCap))
    {
      return DM_FALSE;
    }
    return DM_TRUE;
  }
}

static char *bf__cl_rturn_build_cancel_json(dm_in int64 i64TurnID, dm_in const char *pcTurnUid,
                                            dm_in const char *pcBotUid, dm_out size_t *puLenOut)
{
  bf_cluster_status_st stCl;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  char *pcRaw = NULL;

  *puLenOut = 0u;
  memset(&stCl, 0, sizeof(stCl));
  (void)bf_cluster_status_get(&stCl);
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    return NULL;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "origin_device_id", stCl.acLocalDeviceID);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "origin_turn_id", i64TurnID);
  if ((NULL != pcTurnUid) && ('\0' != pcTurnUid[0]))
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "turn_uid", pcTurnUid);
  }
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "bot_uid", (NULL != pcBotUid) ? pcBotUid : "");
  pcRaw = dm_json_write(pstDoc, puLenOut);
  dm_json_mut_free(pstDoc);
  return pcRaw;
}

int bf__cl_rturn_send_cancel_rpc(dm_in const char *pcTargetDev, dm_in int64 i64TurnID,
                                 dm_in const char *pcTurnUid, dm_in const char *pcBotUid)
{
  char *pcRaw = NULL;
  size_t uLen = 0u;
  int iRc = DM_OK;

  if ((NULL == pcTargetDev) || ('\0' == pcTargetDev[0]))
  {
    return DM_INVALID;
  }
  pcRaw = bf__cl_rturn_build_cancel_json(i64TurnID, pcTurnUid, pcBotUid, &uLen);
  if (NULL == pcRaw)
  {
    return DM_ALLOC;
  }
  iRc = bf_svc_sync_rpc_call_peer_checked(pcTargetDev, BF_CL_RPC_DEV_TURN_CANCEL, 0u, pcRaw, uLen,
                                          BF_CL_RTURN_CANCEL_TIMEOUT_MS, NULL, NULL);
  dm_json_free(pcRaw);
  return (DM_NOT_FOUND == iRc) ? BF_CLUSTER_E_DEVICE_OFFLINE : iRc;
}

int bf_cluster_rturn_cancel(dm_in int64 i64TurnID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  char acTargetDev[BF_CLUSTER_DEV_ID_CAP];
  char acTurnUid[128];
  char acBotUid[64];
  int64 i64Turn = 0;
  int iRc = DM_OK;

  (void)pvUser;
  if (DM_FALSE == bf__cl_rturn_resolve_remote_target(
                      i64TurnID, i64BotID, NULL, NULL, DM_FALSE, acTargetDev, sizeof(acTargetDev),
                      &i64Turn, acTurnUid, sizeof(acTurnUid), acBotUid, sizeof(acBotUid)))
  {
    return DM_NOT_FOUND;
  }
  iRc = bf__cl_rturn_send_cancel_rpc(acTargetDev, i64Turn, acTurnUid, acBotUid);
  if ((DM_OK == iRc) && (i64Turn > 0))
  {
    bf__cl_out_rturn_st *pstOut = bf__cl_out_find(i64Turn, i64BotID);
    if (NULL != pstOut)
    {
      memset(pstOut, 0, sizeof(*pstOut));
      bf__cl_rturn_keepalive_sync();
    }
  }
  return iRc;
}

static void bf__cl_rturn_cancel_async_done(dm_in int iRc, dm_in const char *pcRespJson,
                                           dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__cl_rcancel_ctx_st *pstC = (bf__cl_rcancel_ctx_st *)pvUser;
  int iFinalRc = iRc;

  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK == iFinalRc) && (DM_TRUE == bf__cl_rturn_resp_is_error(pcRespJson, uRespLen)))
  {
    iFinalRc = DM_FAILD;
  }
  if ((DM_OK == iFinalRc) && (pstC->i64OutTurnID > 0))
  {
    bf__cl_out_rturn_st *pstOut = bf__cl_out_find(pstC->i64OutTurnID, pstC->i64OutBotID);
    if (NULL != pstOut)
    {
      memset(pstOut, 0, sizeof(*pstOut));
      bf__cl_rturn_keepalive_sync();
    }
  }
  if (NULL != pstC->pfDone)
  {
    pstC->pfDone(iFinalRc, pstC->pvDoneUser);
  }
  dm_free_tag(pstC);
}

int bf_cluster_rturn_cancel_async(dm_in const char *pcTurnUID, dm_in int64 i64TurnID,
                                  dm_in int64 i64BotID, dm_in const char *pcBotUID,
                                  dm_in bf_cluster_rturn_cancel_cb pfDone, dm_io void *pvDoneUser,
                                  dm_io void *pvUser)
{
  char acTargetDev[BF_CLUSTER_DEV_ID_CAP];
  char acTurnUid[128];
  char acBotUid[64];
  int64 i64Turn = 0;
  char *pcRaw = NULL;
  size_t uLen = 0u;
  bf__cl_rcancel_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  (void)pvUser;
  /* DM async contract: returning != DM_OK MUST NEVER invoke pfDone; keep out slot until ACK. */
  if (DM_FALSE == bf__cl_rturn_resolve_remote_target(i64TurnID, i64BotID, pcTurnUID, pcBotUID,
                                                     DM_FALSE, acTargetDev, sizeof(acTargetDev),
                                                     &i64Turn, acTurnUid, sizeof(acTurnUid),
                                                     acBotUid, sizeof(acBotUid)))
  {
    return DM_NOT_FOUND;
  }
  pcRaw = bf__cl_rturn_build_cancel_json(i64Turn, acTurnUid, acBotUid, &uLen);
  if (NULL == pcRaw)
  {
    return DM_ALLOC;
  }
  pstC = (bf__cl_rcancel_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    dm_json_free(pcRaw);
    return DM_ALLOC;
  }
  pstC->pfDone = pfDone;
  pstC->pvDoneUser = pvDoneUser;
  pstC->i64OutTurnID = i64Turn;
  pstC->i64OutBotID = i64BotID;
  iRc = bf_svc_sync_rpc_call_peer_checked(acTargetDev, BF_CL_RPC_DEV_TURN_CANCEL, 0u, pcRaw, uLen,
                                          BF_CL_RTURN_CANCEL_TIMEOUT_MS,
                                          bf__cl_rturn_cancel_async_done, pstC);
  dm_json_free(pcRaw);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstC);
  }
  return iRc;
}

int bf_cluster_rturn_steer(dm_in const char *pcTurnUID, dm_in int64 i64TurnID, dm_in int64 i64BotID,
                           dm_in const char *pcBotUID, dm_in const char *pcPrompt,
                           dm_in const char *pcAttachJson, dm_io void *pvUser)
{
  char acTargetDev[BF_CLUSTER_DEV_ID_CAP];
  char acTurnUid[128];
  char acBotUid[64];
  int64 i64Turn = 0;
  bf_cluster_status_st stCl;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  const char *pcP = (NULL != pcPrompt) ? pcPrompt : "";
  const char *pcA = ((NULL != pcAttachJson) && ('\0' != pcAttachJson[0])) ? pcAttachJson : "[]";
  size_t uPLen = strlen(pcP);
  size_t uALen = strlen(pcA);
  char *pcCleanP = NULL;
  char *pcCleanA = NULL;
  char *pcRaw = NULL;
  size_t uLen = 0u;
  int iRc = DM_OK;

  (void)pvUser;
  if (DM_FALSE == bf__cl_rturn_resolve_remote_target(i64TurnID, i64BotID, pcTurnUID, pcBotUID,
                                                     DM_FALSE, acTargetDev, sizeof(acTargetDev),
                                                     &i64Turn, acTurnUid, sizeof(acTurnUid),
                                                     acBotUid, sizeof(acBotUid)))
  {
    return DM_NOT_FOUND;
  }
  pcCleanP = (char *)dm_malloc_tag(uPLen + 1u, DM_MEM_TAG_SCENARIO);
  pcCleanA = (char *)dm_malloc_tag(uALen + 1u, DM_MEM_TAG_SCENARIO);
  if ((NULL == pcCleanP) || (NULL == pcCleanA))
  {
    if (NULL != pcCleanP)
      dm_free_tag(pcCleanP);
    if (NULL != pcCleanA)
      dm_free_tag(pcCleanA);
    return DM_ALLOC;
  }
  memcpy(pcCleanP, pcP, uPLen + 1u);
  memcpy(pcCleanA, pcA, uALen + 1u);
  bf__cl_rturn_sanitize_utf8_in_place(pcCleanP);
  bf__cl_rturn_sanitize_utf8_in_place(pcCleanA);
  memset(&stCl, 0, sizeof(stCl));
  (void)bf_cluster_status_get(&stCl);
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    dm_free_tag(pcCleanP);
    dm_free_tag(pcCleanA);
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  if (NULL == pstO)
  {
    dm_json_mut_free(pstDoc);
    dm_free_tag(pcCleanP);
    dm_free_tag(pcCleanA);
    return DM_ALLOC;
  }
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "origin_device_id", stCl.acLocalDeviceID);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "origin_turn_id", i64Turn);
  if ('\0' != acTurnUid[0])
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "turn_uid", acTurnUid);
  }
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "bot_uid", acBotUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "prompt", pcCleanP);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "attachments_json", pcCleanA);
  dm_free_tag(pcCleanP);
  dm_free_tag(pcCleanA);
  pcRaw = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcRaw)
  {
    return DM_ALLOC;
  }
  iRc = bf_svc_sync_rpc_call_peer_checked(acTargetDev, BF_CL_RPC_DEV_TURN_STEER, 0u, pcRaw, uLen,
                                          5000u, NULL, NULL);
  dm_json_free(pcRaw);
  return iRc;
}

void bf_cluster_rturn_on_peer_lost(dm_in const char *pcPeerID)
{
  uint32 u32I = 0u;
  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_CL_RTURN_TABLE_MAX; u32I++)
  {
    if ((DM_TRUE == g_astOutRTurns[u32I].bUsed) &&
        (0 == strcmp(g_astOutRTurns[u32I].acTargetDev, pcPeerID)))
    {
      bf__cl_out_rturn_st stCopy = g_astOutRTurns[u32I];
      memset(&g_astOutRTurns[u32I], 0, sizeof(g_astOutRTurns[u32I]));
      BF_DFX_WARN_RL(&g_stRTurnPeerLostRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u,
                     (&(bf_dfx_ctx_st){.pcOp = "RTURN_PEER_OFFLINE",
                                       .i64ConvID = stCopy.i64ConvID,
                                       .i64BotID = stCopy.i64BotID,
                                       .i64TurnID = stCopy.i64TurnID,
                                       .i32Rc = DM_NOT_FOUND}),
                     "dev=%s proj=%lld", stCopy.acTargetDev, (long long)stCopy.i64ProjID);
      bf__cl_rturn_fail_out_turn(stCopy.i64ProjID, stCopy.i64ConvID, stCopy.i64BotID,
                                 stCopy.i64TurnID, stCopy.acTargetDev, "PEER_OFFLINE", DM_NOT_FOUND,
                                 0u, stCopy.acVendor);
    }
  }
  bf__cl_rturn_keepalive_sync();
}
