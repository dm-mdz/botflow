/**
 ******************************************************************************
 * @file    bf_biz_task_wiring.c
 * @brief   B3 任务看板、并行批次、待定决策、定时日程与恢复态默认 L3 唤醒钩子装配
 *          （归位 biz/task，直连 B1 workspace 与 B2 chat，严守 BF-ARCH-01）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.task.wiring"

#include "bf_biz_task_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_wake_dedup.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct bf__task_wake_r2_meta
{
  int64 i64ProjID;
  int64 i64SenderBotID;
  int64 i64TaskID;
  char acTaskUID[BF_TASK_UID_CAP];
  uint32 u32TaskBodyLen;
} bf__task_wake_r2_meta_st;

typedef struct bf__task_bot_send_ctx
{
  int64 i64ProjID;
  int64 i64BotID;
  bool_t bFallbackDmHuman;
  char *pcPrompt;
  char acClientMsgID[128];
  bf__task_wake_r2_meta_st stR2;
} bf__task_bot_send_ctx_st;

static size_t bf__task_trimmed_len(dm_in const char *pcStr)
{
  size_t uL = 0u;
  size_t uR = 0u;
  if ((NULL == pcStr) || ('\0' == pcStr[0]))
    return 0u;
  uR = strlen(pcStr);
  while ((uL < uR) &&
         ((' ' == pcStr[uL]) || ('\t' == pcStr[uL]) || ('\r' == pcStr[uL]) || ('\n' == pcStr[uL])))
    uL++;
  while ((uR > uL) && ((' ' == pcStr[uR - 1u]) || ('\t' == pcStr[uR - 1u]) ||
                       ('\r' == pcStr[uR - 1u]) || ('\n' == pcStr[uR - 1u])))
    uR--;
  return uR - uL;
}

static void bf__task_bot_send_ctx_free(dm_io bf__task_bot_send_ctx_st *pstCtx)
{
  if (NULL == pstCtx)
    return;
  dm_free_tag(pstCtx->pcPrompt);
  pstCtx->pcPrompt = NULL;
  dm_free_tag(pstCtx);
}

static char *bf__task_dup_prompt(dm_in const char *pcPrompt)
{
  size_t uLen = (NULL != pcPrompt) ? strlen(pcPrompt) : 0u;
  char *pcCopy = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcCopy)
    return NULL;
  if (uLen > 0u)
    memcpy(pcCopy, pcPrompt, uLen);
  pcCopy[uLen] = '\0';
  return pcCopy;
}

static int64 bf__task_find_dm_conv_id(dm_in const bf_chat_conv_st *pastConvs, dm_in uint32 u32Count,
                                      dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  uint32 u32M = 0u;

  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    if ((DM_TRUE == pastConvs[u32I].bDissolved) ||
        (0 != strcmp(pastConvs[u32I].acKind, "dm_human")))
      continue;
    for (u32M = 0u; u32M < pastConvs[u32I].u32MemberCount; u32M++)
      if (pastConvs[u32I].ai64MemberBotIDs[u32M] == i64BotID)
        return pastConvs[u32I].i64ID;
  }
  return 0;
}

#define BF_TASK_WAKE_RETRY_MAX_SLOTS 16u
#define BF_TASK_WAKE_RETRY_MAX_ATTEMPTS 2u

typedef struct bf__task_wake_msg_ctx
{
  int64 i64ConvID;
  int64 i64BotID;
  uint8 u8RetryCnt;
  uint32 u32RetryJobID;
  char *pcPrompt;
  char acClientMsgID[128];
  bf__task_wake_r2_meta_st stR2;
} bf__task_wake_msg_ctx_st;

static bf__task_wake_msg_ctx_st *s_apstWakeRetry[BF_TASK_WAKE_RETRY_MAX_SLOTS];
static bf_dfx_rl_bucket_st s_stTaskWakeFailRlBkt;
static bf_dfx_rl_bucket_st s_stTaskWakeStaleRlBkt;

static void bf__task_send_system_msg_retry(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                           dm_in const char *pcPrompt,
                                           dm_in const char *pcClientMsgIDOpt,
                                           dm_in const bf__task_wake_r2_meta_st *pstR2Opt,
                                           dm_in uint8 u8RetryCnt);

static void bf__task_wake_msg_ctx_free(dm_io bf__task_wake_msg_ctx_st *pstW)
{
  if (NULL == pstW)
    return;
  dm_free_tag(pstW->pcPrompt);
  dm_free_tag(pstW);
}

static void bf__task_wake_retry_clear_all(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_TASK_WAKE_RETRY_MAX_SLOTS; u32I++)
  {
    if (NULL == s_apstWakeRetry[u32I])
      continue;
    if (0u != s_apstWakeRetry[u32I]->u32RetryJobID)
      (void)sched_cancel(s_apstWakeRetry[u32I]->u32RetryJobID);
    bf__task_wake_msg_ctx_free(s_apstWakeRetry[u32I]);
    s_apstWakeRetry[u32I] = NULL;
  }
}

typedef struct bf__task_wake_retry_chk
{
  int64 i64TaskID;
  bool_t bStale;
  char acStatus[24];
  bf__task_wake_msg_ctx_st *pstW;
} bf__task_wake_retry_chk_st;

static int bf__task_wake_retry_stale_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__task_wake_retry_chk_st *pstChk = (bf__task_wake_retry_chk_st *)pvUser;
  const char *pcPrompt = (NULL != pstChk->pstW) ? pstChk->pstW->pcPrompt : NULL;
  return bf_task__wake_check_live_stale_db(pstDb, pstChk->i64TaskID, pcPrompt, &pstChk->bStale,
                                           pstChk->acStatus, sizeof(pstChk->acStatus));
}

static void bf__task_wake_retry_stale_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__task_wake_retry_chk_st *pstChk = (bf__task_wake_retry_chk_st *)pvUser;
  bf__task_wake_msg_ctx_st *pstW = NULL;
  if (NULL == pstChk)
    return;
  pstW = pstChk->pstW;
  if ((NULL == pstW) || (DM_TRUE != g_stTaskMgr.bInited))
  {
    bf__task_wake_msg_ctx_free(pstW);
    dm_free_tag(pstChk);
    return;
  }
  if ((DM_OK == iRc) && (DM_TRUE == pstChk->bStale))
  {
    BF_DFX_INFO_RL(&s_stTaskWakeStaleRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u,
                   (&(bf_dfx_ctx_st){.pcOp = "TASK_WAKE_SUPPRESSED_STALE",
                                     .i64ConvID = pstW->i64ConvID,
                                     .i64BotID = pstW->i64BotID}),
                   "task_id=%lld status=%s retry=%u", (long long)pstChk->i64TaskID,
                   pstChk->acStatus, (unsigned)pstW->u8RetryCnt);
  }
  else
  {
    bf__task_send_system_msg_retry(
        pstW->i64ConvID, pstW->i64BotID, (NULL != pstW->pcPrompt) ? pstW->pcPrompt : "",
        pstW->acClientMsgID, (pstW->stR2.u32TaskBodyLen > 0u) ? &pstW->stR2 : NULL,
        pstW->u8RetryCnt);
  }
  bf__task_wake_msg_ctx_free(pstW);
  dm_free_tag(pstChk);
}

static void bf__task_on_wake_retry_timer(dm_in const bf_sched_fire_ctx_st *pstCtx,
                                         dm_io void *pvUser)
{
  uint32 u32S = (NULL != pstCtx) ? (uint32)pstCtx->u64Tag : BF_TASK_WAKE_RETRY_MAX_SLOTS;
  bf__task_wake_msg_ctx_st *pstW = NULL;
  int64 i64TaskID = 0;

  (void)pvUser;
  if ((u32S >= BF_TASK_WAKE_RETRY_MAX_SLOTS) || (NULL == s_apstWakeRetry[u32S]))
    return;
  pstW = s_apstWakeRetry[u32S];
  s_apstWakeRetry[u32S] = NULL;
  i64TaskID = (pstW->stR2.i64TaskID > 0) ? pstW->stR2.i64TaskID
                                         : bf_task__wake_extract_task_id(pstW->pcPrompt);
  if ((i64TaskID > 0) && (DM_FALSE == bf_task__wake_is_exempt_prompt(pstW->pcPrompt)))
  {
    bf__task_wake_retry_chk_st *pstChk =
        (bf__task_wake_retry_chk_st *)dm_calloc_tag(1u, sizeof(*pstChk), DM_MEM_TAG_SCENARIO);
    if (NULL != pstChk)
    {
      pstChk->i64TaskID = i64TaskID;
      pstChk->pstW = pstW;
      if (DM_OK ==
          dm_db_submit(bf__task_wake_retry_stale_db, bf__task_wake_retry_stale_done, pstChk))
        return;
      dm_free_tag(pstChk);
    }
  }
  bf__task_send_system_msg_retry(
      pstW->i64ConvID, pstW->i64BotID, (NULL != pstW->pcPrompt) ? pstW->pcPrompt : "",
      pstW->acClientMsgID, (pstW->stR2.u32TaskBodyLen > 0u) ? &pstW->stR2 : NULL, pstW->u8RetryCnt);
  bf__task_wake_msg_ctx_free(pstW);
}

static bool_t bf__task_schedule_wake_retry(dm_io bf__task_wake_msg_ctx_st *pstW)
{
  uint32 u32I = 0u;
  uint32 u32S = BF_TASK_WAKE_RETRY_MAX_SLOTS;
  uint32 u32JobID = 0u;
  bf_sched_job_req_st stReq;
  char acKey[BF_SCHED_KEY_CAP];

  if ((NULL == pstW) || (pstW->i64ConvID <= 0) || (pstW->i64BotID <= 0) ||
      (NULL == pstW->pcPrompt) || (pstW->u8RetryCnt >= BF_TASK_WAKE_RETRY_MAX_ATTEMPTS))
    return DM_FALSE;
  for (u32I = 0u; u32I < BF_TASK_WAKE_RETRY_MAX_SLOTS; u32I++)
  {
    if ((NULL != s_apstWakeRetry[u32I]) && (s_apstWakeRetry[u32I]->i64ConvID == pstW->i64ConvID) &&
        (s_apstWakeRetry[u32I]->i64BotID == pstW->i64BotID))
    {
      u32S = u32I;
      break;
    }
    if ((BF_TASK_WAKE_RETRY_MAX_SLOTS == u32S) && (NULL == s_apstWakeRetry[u32I]))
      u32S = u32I;
  }
  if (BF_TASK_WAKE_RETRY_MAX_SLOTS == u32S)
    return DM_FALSE;
  if (NULL != s_apstWakeRetry[u32S])
  {
    if (0u != s_apstWakeRetry[u32S]->u32RetryJobID)
      (void)sched_cancel(s_apstWakeRetry[u32S]->u32RetryJobID);
    bf__task_wake_msg_ctx_free(s_apstWakeRetry[u32S]);
    s_apstWakeRetry[u32S] = NULL;
  }
  memset(&stReq, 0, sizeof(stReq));
  (void)snprintf(acKey, sizeof(acKey), "task.wake.retry.%lld.%lld", (long long)pstW->i64ConvID,
                 (long long)pstW->i64BotID);
  stReq.pcKey = acKey;
  stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stReq.u32DelayMs = (0u == pstW->u8RetryCnt) ? 2000u : 5000u;
  stReq.u64Tag = (uint64)u32S;
  stReq.pfCb = bf__task_on_wake_retry_timer;
  if (DM_OK != sched_schedule(&stReq, &u32JobID))
    return DM_FALSE;
  pstW->u8RetryCnt++;
  pstW->u32RetryJobID = u32JobID;
  s_apstWakeRetry[u32S] = pstW;
  return DM_TRUE;
}

static void bf__task_on_wake_msg_done(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut,
                                      dm_io void *pvUser)
{
  bf__task_wake_msg_ctx_st *pstW = (bf__task_wake_msg_ctx_st *)pvUser;
  if ((DM_OK == iRc) && (NULL != pstOut) && (pstOut->i64MsgID > 0) && (NULL != pstW) &&
      (pstW->stR2.i64TaskID > 0) && (pstW->stR2.u32TaskBodyLen > 0u) &&
      (pstW->stR2.i64SenderBotID > 0) && (pstW->i64ConvID > 0) && (pstW->i64BotID > 0))
    bf_chat_wake_dedup_record_task_wake(
        pstW->stR2.i64ProjID, pstW->i64ConvID, pstW->stR2.i64SenderBotID, pstW->i64BotID,
        pstW->stR2.i64TaskID, pstW->stR2.acTaskUID, pstW->stR2.u32TaskBodyLen, bf_now_utc_ms());
  if ((DM_OK == iRc) && (NULL != pstW) && (pstW->u8RetryCnt > 0u))
    BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "TASK_WAKE_RETRY_OK",
                                  .i64ConvID = pstW->i64ConvID,
                                  .i64BotID = pstW->i64BotID}),
                "attempt=%u", (unsigned)pstW->u8RetryCnt);
  else if ((BF_CHAT_E_QUEUE_FULL == iRc) && (DM_TRUE == bf__task_schedule_wake_retry(pstW)))
  {
    BF_DFX_WARN_RL(&s_stTaskWakeFailRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "TASK_WAKE_RETRY_SCHEDULED",
                                     .i64ConvID = pstW->i64ConvID,
                                     .i64BotID = pstW->i64BotID,
                                     .i32Rc = iRc}),
                   "next=%u/%u", (unsigned)pstW->u8RetryCnt,
                   (unsigned)BF_TASK_WAKE_RETRY_MAX_ATTEMPTS);
    return;
  }
  else if (DM_OK != iRc)
  {
    const char *pcTag =
        (BF_CHAT_E_PINGPONG_LIMIT == iRc) ? "BF_CHAT_E_PINGPONG_LIMIT" : dm_errno_str(iRc);
    bf_dfx_ctx_st stDfx = {.pcOp = "TASK_WAKE_SEND_FAIL",
                           .i64ConvID = (NULL != pstW) ? pstW->i64ConvID : 0,
                           .i64BotID = (NULL != pstW) ? pstW->i64BotID : 0,
                           .i32Rc = iRc};
    BF_DFX_WARN_RL(&s_stTaskWakeFailRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                   "err=%s retries=%u", (NULL != pcTag) ? pcTag : "err",
                   (NULL != pstW) ? (unsigned)pstW->u8RetryCnt : 0u);
  }
  bf__task_wake_msg_ctx_free(pstW);
}

static void bf__task_send_system_msg_retry(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                           dm_in const char *pcPrompt,
                                           dm_in const char *pcClientMsgIDOpt,
                                           dm_in const bf__task_wake_r2_meta_st *pstR2Opt,
                                           dm_in uint8 u8RetryCnt)
{
  bf_chat_msg_send_in_st stIn;
  bf__task_wake_msg_ctx_st *pstW =
      (bf__task_wake_msg_ctx_st *)dm_calloc_tag(1u, sizeof(*pstW), DM_MEM_TAG_SCENARIO);
  int iRc = DM_OK;
  if (NULL != pstW)
  {
    pstW->i64ConvID = i64ConvID;
    pstW->i64BotID = i64BotID;
    pstW->u8RetryCnt = u8RetryCnt;
    pstW->pcPrompt = bf__task_dup_prompt(pcPrompt);
    if ((NULL != pcClientMsgIDOpt) && ('\0' != pcClientMsgIDOpt[0]))
      task__copy_str(pstW->acClientMsgID, sizeof(pstW->acClientMsgID), pcClientMsgIDOpt);
    if (NULL != pstR2Opt)
      pstW->stR2 = *pstR2Opt;
  }
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64ConvID = i64ConvID;
  stIn.i64TargetBotID = i64BotID;
  stIn.pcSenderType = "system";
  stIn.pcBodyText = pcPrompt;
  if ((NULL != pcClientMsgIDOpt) && ('\0' != pcClientMsgIDOpt[0]))
    stIn.pcClientMsgID = pcClientMsgIDOpt;
  iRc = bf_chat_msg_send(&stIn, bf__task_on_wake_msg_done, pstW);
  if (DM_OK != iRc)
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "TASK_WAKE_SUBMIT_FAIL",
                                  .i64ConvID = i64ConvID,
                                  .i64BotID = i64BotID,
                                  .i32Rc = iRc}),
                "err=%s", dm_errno_str(iRc));
    bf__task_wake_msg_ctx_free(pstW);
  }
}

static void bf__task_send_system_msg_ex(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                        dm_in const char *pcPrompt,
                                        dm_in const char *pcClientMsgIDOpt,
                                        dm_in const bf__task_wake_r2_meta_st *pstR2Opt)
{
  bf__task_send_system_msg_retry(i64ConvID, i64BotID, pcPrompt, pcClientMsgIDOpt, pstR2Opt, 0u);
}

static void bf__task_send_system_msg(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                     dm_in const char *pcPrompt)
{
  bf__task_send_system_msg_ex(i64ConvID, i64BotID, pcPrompt, NULL, NULL);
}

static void bf__task_on_dm_ensured_send(dm_in int iRc, dm_in int64 i64ConvID,
                                        dm_in const char *pcConvUID, dm_io void *pvUser)
{
  bf__task_bot_send_ctx_st *pstCtx = (bf__task_bot_send_ctx_st *)pvUser;
  (void)pcConvUID;
  if (NULL == pstCtx)
    return;
  if ((DM_OK == iRc) && (i64ConvID > 0))
    bf__task_send_system_msg_ex(
        i64ConvID, pstCtx->i64BotID, (NULL != pstCtx->pcPrompt) ? pstCtx->pcPrompt : "",
        pstCtx->acClientMsgID, (pstCtx->stR2.u32TaskBodyLen > 0u) ? &pstCtx->stR2 : NULL);
  else
  {
    BF_DFX_WARN(
        (&(bf_dfx_ctx_st){.pcOp = "TASK_WAKE_DM_FAIL", .i64BotID = pstCtx->i64BotID, .i32Rc = iRc}),
        NULL);
    if (DM_TRUE == pstCtx->bFallbackDmHuman)
    {
      int64 i64Pid = pstCtx->i64ProjID;
      int64 i64Bid = pstCtx->i64BotID;
      pstCtx->bFallbackDmHuman = DM_FALSE;
      pstCtx->stR2.u32TaskBodyLen = 0u;
      if (DM_OK ==
          bf_chat_conv_ensure_dm_human(i64Pid, i64Bid, bf__task_on_dm_ensured_send, pstCtx))
        return;
    }
  }
  bf__task_bot_send_ctx_free(pstCtx);
}

static void bf__task_on_conv_list_send_dm(dm_in int iRc, dm_in const bf_chat_conv_st *pastConvs,
                                          dm_in uint32 u32Count, dm_io void *pvUser)
{
  bf__task_bot_send_ctx_st *pstCtx = (bf__task_bot_send_ctx_st *)pvUser;
  int64 i64ConvID = 0;

  if (NULL == pstCtx)
    return;
  if ((DM_OK == iRc) && (NULL != pastConvs))
    i64ConvID = bf__task_find_dm_conv_id(pastConvs, u32Count, pstCtx->i64BotID);
  if (i64ConvID > 0)
  {
    bf__task_send_system_msg_ex(i64ConvID, pstCtx->i64BotID,
                                (NULL != pstCtx->pcPrompt) ? pstCtx->pcPrompt : "",
                                pstCtx->acClientMsgID, NULL);
    bf__task_bot_send_ctx_free(pstCtx);
    return;
  }
  if (DM_OK == bf_chat_conv_ensure_dm_human(pstCtx->i64ProjID, pstCtx->i64BotID,
                                            bf__task_on_dm_ensured_send, pstCtx))
    return;
  BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "TASK_WAKE_DM_HUMAN_SKIP", .i64BotID = pstCtx->i64BotID}),
              NULL);
  bf__task_bot_send_ctx_free(pstCtx);
}

void bf__task_wake_bot_dm_ex(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                             dm_in const char *pcPrompt, dm_in const char *pcClientMsgID)
{
  bf__task_bot_send_ctx_st *pstCtx = NULL;
  int iRc = DM_OK;

  if ((i64ProjID <= 0) || (i64BotID <= 0) || (NULL == pcPrompt) || ('\0' == pcPrompt[0]))
    return;
  pstCtx = (bf__task_bot_send_ctx_st *)dm_calloc_tag(1u, sizeof(*pstCtx), DM_MEM_TAG_SCENARIO);
  if (NULL == pstCtx)
    return;
  pstCtx->pcPrompt = bf__task_dup_prompt(pcPrompt);
  if (NULL == pstCtx->pcPrompt)
  {
    bf__task_bot_send_ctx_free(pstCtx);
    return;
  }
  pstCtx->i64ProjID = i64ProjID;
  pstCtx->i64BotID = i64BotID;
  if ((NULL != pcClientMsgID) && ('\0' != pcClientMsgID[0]))
    task__copy_str(pstCtx->acClientMsgID, sizeof(pstCtx->acClientMsgID), pcClientMsgID);
  iRc = bf_chat_conv_list(i64ProjID, DM_FALSE, bf__task_on_conv_list_send_dm, pstCtx);
  if (DM_OK != iRc)
    bf__task_bot_send_ctx_free(pstCtx);
}

static void bf__task_wake_bot_dm(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                 dm_in const char *pcPrompt)
{
  bf__task_wake_bot_dm_ex(i64ProjID, i64BotID, pcPrompt, NULL);
}

/* 优先路由至派发方（工头或一级项目管理），若为空/已删/降级则安全回退至项目一级项目管理 */
int64 bf__task_resolve_wakeup_bot(dm_in int64 i64ProjID, dm_in int64 i64PreferredBotID)
{
  int64 i64MgrBot = bf_ws_manager_bot_id(i64ProjID);

  if (i64PreferredBotID > 0)
  {
    if ((DM_TRUE == bf_ws_is_manager_bot(i64ProjID, i64PreferredBotID)) ||
        (DM_TRUE == bf_chat_bot_is_foreman_cached(i64ProjID, i64PreferredBotID)) ||
        (i64MgrBot <= 0))
      return i64PreferredBotID;
  }
  return i64MgrBot;
}

/* BF-571: 双 Bot 任务派发/驳回/提审路由至 (peerA, targetB) 的 dm_bot；单 Bot 或同 ID 兜底 dm_human
 */
static void bf__task_wake_bot_pair_or_dm_r2(dm_in int64 i64ProjID, dm_in int64 i64PeerBotA,
                                            dm_in int64 i64TargetBotB, dm_in const char *pcPrompt,
                                            dm_in const char *pcClientMsgIDOpt,
                                            dm_in const bf__task_wake_r2_meta_st *pstR2Opt)
{
  bf__task_bot_send_ctx_st *pstCtx = NULL;
  if ((i64ProjID <= 0) || (i64TargetBotB <= 0) || (NULL == pcPrompt) || ('\0' == pcPrompt[0]))
    return;
  if ((i64PeerBotA <= 0) || (i64PeerBotA == i64TargetBotB))
  {
    bf__task_wake_bot_dm_ex(i64ProjID, i64TargetBotB, pcPrompt, pcClientMsgIDOpt);
    return;
  }
  pstCtx = (bf__task_bot_send_ctx_st *)dm_calloc_tag(1u, sizeof(*pstCtx), DM_MEM_TAG_SCENARIO);
  if (NULL == pstCtx)
  {
    return;
  }
  pstCtx->pcPrompt = bf__task_dup_prompt(pcPrompt);
  if (NULL == pstCtx->pcPrompt)
  {
    bf__task_bot_send_ctx_free(pstCtx);
    return;
  }
  pstCtx->i64ProjID = i64ProjID;
  pstCtx->i64BotID = i64TargetBotB;
  pstCtx->bFallbackDmHuman = DM_TRUE;
  if ((NULL != pcClientMsgIDOpt) && ('\0' != pcClientMsgIDOpt[0]))
  {
    task__copy_str(pstCtx->acClientMsgID, sizeof(pstCtx->acClientMsgID), pcClientMsgIDOpt);
  }
  if (NULL != pstR2Opt)
  {
    pstCtx->stR2 = *pstR2Opt;
  }
  if (DM_OK != bf_chat_conv_ensure_dm_bot(i64ProjID, i64PeerBotA, i64TargetBotB,
                                          bf__task_on_dm_ensured_send, pstCtx))
  {
    bf__task_bot_send_ctx_free(pstCtx);
    bf__task_wake_bot_dm_ex(i64ProjID, i64TargetBotB, pcPrompt, pcClientMsgIDOpt);
  }
}

void bf__task_wake_bot_pair_or_dm_ex(dm_in int64 i64ProjID, dm_in int64 i64PeerBotA,
                                     dm_in int64 i64TargetBotB, dm_in const char *pcPrompt,
                                     dm_in const char *pcClientMsgID)
{
  bf__task_wake_bot_pair_or_dm_r2(i64ProjID, i64PeerBotA, i64TargetBotB, pcPrompt, pcClientMsgID,
                                  NULL);
}

void bf__task_wake_bot_pair_or_dm(dm_in int64 i64ProjID, dm_in int64 i64PeerBotA,
                                  dm_in int64 i64TargetBotB, dm_in const char *pcPrompt)
{
  bf__task_wake_bot_pair_or_dm_r2(i64ProjID, i64PeerBotA, i64TargetBotB, pcPrompt, NULL, NULL);
}

static void bf__task_on_dispatched(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                                   dm_in int64 i64AssigneeBotID, dm_in const char *pcTitle,
                                   dm_io void *pvUser)
{
  char acPrompt[512];
  char acUID[BF_TASK_UID_CAP];
  (void)pvUser;
  if (i64AssigneeBotID <= 0)
  {
    return;
  }
  if (DM_TRUE == task__uid_cache_get(i64TaskID, acUID, sizeof(acUID)))
  {
    (void)snprintf(acPrompt, sizeof(acPrompt), "[任务派发 #%lld uid=%s] %s", (long long)i64TaskID,
                   acUID, (NULL != pcTitle) ? pcTitle : "");
  }
  else
  {
    (void)snprintf(acPrompt, sizeof(acPrompt), "[任务派发 #%lld] %s", (long long)i64TaskID,
                   (NULL != pcTitle) ? pcTitle : "");
  }
  if (DM_TRUE == bf_task__wake_should_dedup_envelope(i64ProjID, i64TaskID, "TODO", i64AssigneeBotID,
                                                     acPrompt, bf_now_utc_ms()))
    return;
  bf__task_wake_bot_pair_or_dm(
      i64ProjID, bf__task_resolve_wakeup_bot(i64ProjID, g_stTaskMgr.i64CurTaskCreatorBotID),
      i64AssigneeBotID, acPrompt);
}

static void bf__task_on_dispatched_detail(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                                          dm_in int64 i64AssigneeBotID, dm_in const char *pcTitle,
                                          dm_in const char *pcDesc,
                                          dm_in const char *pcAcceptCriteria, dm_io void *pvUser)
{
  char *pcFull = NULL;
  char acUID[BF_TASK_UID_CAP] = "";
  bf__task_wake_r2_meta_st stR2;
  int64 i64SenderBot = 0;
  uint32 u32BodyTrimLen =
      (uint32)(bf__task_trimmed_len(pcDesc) + bf__task_trimmed_len(pcAcceptCriteria) +
               bf__task_trimmed_len(g_stTaskMgr.pcCurVerbatimIntent));

  (void)pvUser;
  if (i64AssigneeBotID <= 0)
  {
    return;
  }
  memset(&stR2, 0, sizeof(stR2));
  i64SenderBot = bf__task_resolve_wakeup_bot(i64ProjID, g_stTaskMgr.i64CurTaskCreatorBotID);
  (void)task__uid_cache_get(i64TaskID, acUID, sizeof(acUID));
  pcFull = task__handoff_build_dispatch_body(i64TaskID, acUID, pcTitle, pcDesc, pcAcceptCriteria,
                                             g_stTaskMgr.pcCurVerbatimIntent,
                                             g_stTaskMgr.pcCurRefFilesJson);
  if (NULL == pcFull)
  {
    bf__task_on_dispatched(i64TaskID, i64ProjID, i64AssigneeBotID, pcTitle, pvUser);
    return;
  }
  if (DM_TRUE == bf_task__wake_should_dedup_envelope(i64ProjID, i64TaskID, "TODO", i64AssigneeBotID,
                                                     pcFull, bf_now_utc_ms()))
  {
    dm_free_tag(pcFull);
    return;
  }
  if (u32BodyTrimLen > 0u)
  {
    stR2.i64ProjID = i64ProjID;
    stR2.i64SenderBotID = i64SenderBot;
    stR2.i64TaskID = i64TaskID;
    task__copy_str(stR2.acTaskUID, sizeof(stR2.acTaskUID), acUID);
    stR2.u32TaskBodyLen = u32BodyTrimLen;
  }
  bf__task_wake_bot_pair_or_dm_r2(i64ProjID, i64SenderBot, i64AssigneeBotID, pcFull, NULL,
                                  (u32BodyTrimLen > 0u) ? &stR2 : NULL);
  dm_free_tag(pcFull);
}

static void bf__task_on_submitted(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                                  dm_in int64 i64AssigneeBotID, dm_in const char *pcSubmitNote,
                                  dm_io void *pvUser)
{
  int64 i64WakeBot = bf__task_resolve_wakeup_bot(i64ProjID, g_stTaskMgr.i64CurTaskCreatorBotID);
  char *pcPrompt = NULL;
  char acUID[BF_TASK_UID_CAP] = "";
  bf__task_wake_r2_meta_st stR2;
  const char *pcSafe = (NULL != pcSubmitNote) ? pcSubmitNote : "";
  uint32 u32NoteTrimLen = (uint32)(bf__task_trimmed_len(pcSafe) +
                                   bf__task_trimmed_len(g_stTaskMgr.pcCurRawMetricsJson));

  (void)pvUser;
  bf_chat_wake_dedup_clear_task(i64ProjID, i64TaskID);
  BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "TASK_SUBMITTED", .i64BotID = i64AssigneeBotID}),
              "id=%lld proj=%lld wake=%lld note_len=%llu", (long long)i64TaskID,
              (long long)i64ProjID, (long long)i64WakeBot, (unsigned long long)strlen(pcSafe));
  if ((i64WakeBot <= 0) || (i64WakeBot == i64AssigneeBotID))
  {
    return;
  }
  memset(&stR2, 0, sizeof(stR2));
  (void)task__uid_cache_get(i64TaskID, acUID, sizeof(acUID));
  pcPrompt = task__handoff_build_submit_body(
      i64TaskID, acUID, pcSafe, g_stTaskMgr.pcCurRawMetricsJson, g_stTaskMgr.pcCurBlindspotsJson);
  if (NULL == pcPrompt)
  {
    return;
  }
  if (DM_TRUE == bf_task__wake_should_dedup_envelope(i64ProjID, i64TaskID, "REVIEW", i64WakeBot,
                                                     pcPrompt, bf_now_utc_ms()))
  {
    dm_free_tag(pcPrompt);
    return;
  }
  if (u32NoteTrimLen > 0u)
  {
    stR2.i64ProjID = i64ProjID;
    stR2.i64SenderBotID = i64AssigneeBotID;
    stR2.i64TaskID = i64TaskID;
    task__copy_str(stR2.acTaskUID, sizeof(stR2.acTaskUID), acUID);
    stR2.u32TaskBodyLen = u32NoteTrimLen;
  }
  bf__task_wake_bot_pair_or_dm_r2(i64ProjID, i64AssigneeBotID, i64WakeBot, pcPrompt, NULL,
                                  (u32NoteTrimLen > 0u) ? &stR2 : NULL);
  dm_free_tag(pcPrompt);
}

static void bf__task_on_rejected(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                                 dm_in int64 i64AssigneeBotID, dm_in const char *pcReason,
                                 dm_in int32 i32RejectCount, dm_io void *pvUser)
{
  char acPrompt[1280];
  char acUID[BF_TASK_UID_CAP];
  const char *pcSafe = (NULL != pcReason) ? pcReason : "";
  size_t uSafeLen = task__utf8_trunc_len(pcSafe, sizeof(acPrompt) - 144u);
  (void)pvUser;
  bf_chat_wake_dedup_clear_task(i64ProjID, i64TaskID);
  bf_chat_wake_dedup_clear_task_status(i64ProjID, i64TaskID);
  if (i64AssigneeBotID <= 0)
  {
    return;
  }
  if (DM_TRUE == task__uid_cache_get(i64TaskID, acUID, sizeof(acUID)))
  {
    (void)snprintf(acPrompt, sizeof(acPrompt), "[任务驳回 #%lld uid=%s (第 %d 次)] %.*s",
                   (long long)i64TaskID, acUID, (int)i32RejectCount, (int)uSafeLen, pcSafe);
  }
  else
  {
    (void)snprintf(acPrompt, sizeof(acPrompt), "[任务驳回 #%lld (第 %d 次)] %.*s",
                   (long long)i64TaskID, (int)i32RejectCount, (int)uSafeLen, pcSafe);
  }
  bf__task_wake_bot_pair_or_dm(
      i64ProjID, bf__task_resolve_wakeup_bot(i64ProjID, g_stTaskMgr.i64CurTaskCreatorBotID),
      i64AssigneeBotID, acPrompt);
}

static void bf__task_on_batch_done(dm_in int64 i64BatchID, dm_in int64 i64ProjID,
                                   dm_in int64 i64WakeupBotID, dm_in bool_t bTimedOut,
                                   dm_in int32 i32DoneCnt, dm_in int32 i32TotalCnt,
                                   dm_io void *pvUser)
{
  char acPrompt[512];
  int64 i64EffWakeBot = bf__task_resolve_wakeup_bot(i64ProjID, i64WakeupBotID);
  int64 i64EffAcceptor = (g_stTaskMgr.i64CurAcceptorBotID > 0) ? g_stTaskMgr.i64CurAcceptorBotID
                                                               : bf_ws_manager_bot_id(i64ProjID);
  (void)pvUser;
  if (i64EffWakeBot <= 0)
  {
    return;
  }
  if ((DM_FALSE == bTimedOut) && (i64EffAcceptor > 0) && (i64EffAcceptor == i64EffWakeBot))
  {
    return;
  }
  (void)snprintf(acPrompt, sizeof(acPrompt), "[并行批次 #%lld 完成] 进度 %d/%d%s",
                 (long long)i64BatchID, (int)i32DoneCnt, (int)i32TotalCnt,
                 (DM_TRUE == bTimedOut) ? "（部分超时）" : "");
  bf__task_wake_bot_dm(i64ProjID, i64EffWakeBot, acPrompt);
}

static void bf__task_on_batch_review_ready(dm_in int64 i64BatchID, dm_in int64 i64ProjID,
                                           dm_in int64 i64WakeupBotID, dm_in int32 i32ReviewCnt,
                                           dm_in int32 i32TotalCnt, dm_in const char *pcSummary,
                                           dm_io void *pvUser)
{
  int64 i64TargetBot = bf__task_resolve_wakeup_bot(i64ProjID, i64WakeupBotID);
  char acFallback[256];
  const char *pcBody = NULL;
  (void)pvUser;
  if (i64TargetBot <= 0)
    return;
  if ((NULL != pcSummary) && ('\0' != pcSummary[0]))
  {
    pcBody = pcSummary;
  }
  else
  {
    (void)snprintf(acFallback, sizeof(acFallback), "[批次提审汇总 #%lld] 进度 %d/%d",
                   (long long)i64BatchID, (int)i32ReviewCnt, (int)i32TotalCnt);
    pcBody = acFallback;
  }
  if (DM_TRUE == bf_task__wake_should_dedup_envelope(i64ProjID, i64BatchID, "BATCH_REVIEW",
                                                     i64TargetBot, pcBody, bf_now_utc_ms()))
    return;
  bf__task_wake_bot_dm(i64ProjID, i64TargetBot, pcBody);
}

static bool_t bf__task_is_bot_busy(dm_in int64 i64BotID, dm_io void *pvUser)
{
  bf_push_presence_st stPres;
  (void)pvUser;
  if ((i64BotID <= 0) || (DM_OK != push_presence_get(i64BotID, &stPres)))
  {
    return DM_FALSE;
  }
  switch (stPres.eState)
  {
  case BF_BOT_ST_QUEUED:
  case BF_BOT_ST_STARTING:
  case BF_BOT_ST_STREAMING:
  case BF_BOT_ST_CANCELLING:
  case BF_BOT_ST_THINKING:
  case BF_BOT_ST_TOOL_CALLING:
  case BF_BOT_ST_WAITING_USER:
    return DM_TRUE;
  default:
    return DM_FALSE;
  }
}

static void bf__task_on_decision_resolved(dm_in int64 i64DecisionID, dm_in int64 i64ProjID,
                                          dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                          dm_in const char *pcAnswerOpt,
                                          dm_in const char *pcAnswerNote, dm_in bool_t bExpired,
                                          dm_io void *pvUser)
{
  char acPrompt[768];
  (void)pvUser;
  (void)snprintf(acPrompt, sizeof(acPrompt), "[决策 #%lld %s] 选项: %s %s",
                 (long long)i64DecisionID, (DM_TRUE == bExpired) ? "已超时自动裁决" : "已人工裁决",
                 (NULL != pcAnswerOpt) ? pcAnswerOpt : "",
                 (NULL != pcAnswerNote) ? pcAnswerNote : "");
  if ((i64ConvID > 0) && (i64BotID > 0))
  {
    bf_chat_msg_send_in_st stIn;
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64ConvID = i64ConvID;
    stIn.i64TargetBotID = i64BotID;
    stIn.pcSenderType = "system";
    stIn.pcBodyText = acPrompt;
    (void)bf_chat_msg_send(&stIn, NULL, NULL);
    return;
  }
  if (i64BotID > 0)
  {
    bf__task_wake_bot_dm(i64ProjID, i64BotID, acPrompt);
  }
}

static void bf__task_on_schedule_fire_slot(dm_in int64 i64SchedID, dm_in int64 i64ProjID,
                                           dm_in int64 i64BotID, dm_in const char *pcPrompt,
                                           dm_in bool_t bRunNow, dm_in int64 i64SlotMs,
                                           dm_io void *pvUser)
{
  char acMsg[BF_TASK_PROMPT_CAP + 64u];
  char acClientMsgID[96];
  const char *pcSafe = (NULL != pcPrompt) ? pcPrompt : "";
  size_t uSafeLen = task__utf8_trunc_len(pcSafe, BF_TASK_PROMPT_CAP);
  (void)pvUser;
  if (i64BotID <= 0)
  {
    return;
  }
  if (DM_TRUE == bRunNow)
  {
    (void)snprintf(acClientMsgID, sizeof(acClientMsgID), "sched_now:%lld:%lld",
                   (long long)i64SchedID, (long long)bf_now_utc_ms());
  }
  else
  {
    int64 i64KeySlot = (i64SlotMs > 0) ? i64SlotMs : bf_now_utc_ms();
    (void)snprintf(acClientMsgID, sizeof(acClientMsgID), "sched:%lld:%lld", (long long)i64SchedID,
                   (long long)i64KeySlot);
  }
  (void)snprintf(acMsg, sizeof(acMsg), "[定时日程 #%lld%s]\n%.*s", (long long)i64SchedID,
                 (DM_TRUE == bRunNow) ? " · 立即运行" : "", (int)uSafeLen, pcSafe);
  bf__task_wake_bot_dm_ex(i64ProjID, i64BotID, acMsg, acClientMsgID);
}

static void bf__task_on_schedule_fire(dm_in int64 i64SchedID, dm_in int64 i64ProjID,
                                      dm_in int64 i64BotID, dm_in const char *pcPrompt,
                                      dm_in bool_t bRunNow, dm_io void *pvUser)
{
  bf__task_on_schedule_fire_slot(i64SchedID, i64ProjID, i64BotID, pcPrompt, bRunNow, 0, pvUser);
}

static void bf__task_on_resumed(dm_in const char *pcScopeType, dm_in const char *pcScopeID,
                                dm_in int64 i64ProjID, dm_io void *pvUser)
{
  (void)i64ProjID;
  (void)pvUser;
  if ((NULL != pcScopeType) && (0 == strcmp(pcScopeType, "bot")) && (NULL != pcScopeID) &&
      ('\0' != pcScopeID[0]))
  {
    int64 i64BotID = (int64)strtoll(pcScopeID, NULL, 10);
    if (i64BotID > 0)
    {
      (void)bf_chat_wake_dispatch_queued(0, i64BotID, NULL, NULL);
    }
  }
}

/* ======================== BF-664: Worker 持有未提审任务落 IDLE 单次唤醒 ========================
 */

#define BF_TASK_IDLE_PEND_MAX 64u
#define BF_TASK_IDLE_CHECK_DELAY_MS 1500u
#define BF_TASK_IDLE_SNIPPET_MAX 160u

typedef struct bf__task_idle_pend_slot
{
  bool_t bUsed;
  int64 i64BotID;
  int64 i64LastConvID;
  uint32 u32JobID;
} bf__task_idle_pend_slot_st;

typedef struct bf__task_idle_row
{
  int64 i64TaskID;
  char acTaskUID[BF_TASK_UID_CAP];
  int64 i64ProjID;
  int64 i64CreatorBotID;
  char acStatus[16];
  char acStage[64];
  int32 i32RejectCnt;
  int64 i64UpdatedMs;
  bool_t bHasNewerProjTask;
  char acTitle[160];
} bf__task_idle_row_st;

typedef struct bf__task_idle_query_job
{
  int64 i64WorkerBotID;
  int64 i64LastConvID;
  uint32 u32RowCnt;
  bf__task_idle_row_st astRows[4];
  char acLastSnippet[BF_TASK_IDLE_SNIPPET_MAX + 4u];
} bf__task_idle_query_job_st;

static bf__task_idle_pend_slot_st s_astIdlePend[BF_TASK_IDLE_PEND_MAX];
static bf_dfx_rl_bucket_st s_stIdleUnsubRl;

/* BF-650: 交接后自动续跑护栏（独立待发定时器表 + 30s 冷却 + 30min 3 次防风暴 + BF-664 互斥） */
#define BF_TASK_HANDOFF_RES_DELAY_MS 1000u
#define BF_TASK_HANDOFF_RES_CAP 3u

typedef struct bf__task_handoff_res_job
{
  int64 i64BotID;
  int64 i64LastConvID;
  uint32 u32UnreadCnt;
  uint32 u32RowCnt;
  bf__task_idle_row_st astRows[4];
} bf__task_handoff_res_job_st;

static bf__task_idle_pend_slot_st s_astHandoffResPend[BF_TASK_IDLE_PEND_MAX];
static bf_dfx_rl_bucket_st s_stHandoffResRl;
static bf_dfx_rl_bucket_st s_stHandoffResCapRl;

static int bf__task_idle_query_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__task_idle_query_job_st *pstJ = (bf__task_idle_query_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  iRc = dm_db_prep(
      pstDb,
      "SELECT t.id, t.task_uid, t.proj_id, t.creator_bot_id, t.status, t.stage, "
      "t.reject_count, t.updated_ms, t.title, "
      "EXISTS (SELECT 1 FROM task_item n "
      "        WHERE n.assignee_bot_id = t.assignee_bot_id "
      "          AND n.proj_id = t.proj_id AND n.id != t.id "
      "          AND n.updated_ms > t.updated_ms "
      "          AND n.status IN ('DOING', 'IN_PROGRESS', 'REVIEW', 'DONE', 'ACCEPTED')) "
      "FROM task_item t "
      "JOIN chat_bot b ON b.id = t.assignee_bot_id "
      "WHERE t.assignee_bot_id = ?1 "
      "  AND b.retired_ms = 0 "
      "  AND COALESCE(b.org_role, 'worker') = 'worker' "
      "  AND t.status IN ('TODO', 'DOING', 'IN_PROGRESS') "
      "  AND t.creator_bot_id > 0 "
      "  AND t.creator_bot_id != t.assignee_bot_id "
      "  AND (t.upstream_id <= 0 OR EXISTS ("
      "       SELECT 1 FROM task_item u WHERE u.id = t.upstream_id "
      "       AND u.status IN ('ACCEPTED', 'DONE'))) "
      "  AND NOT EXISTS ("
      "       SELECT 1 FROM task_decision d WHERE d.bot_id = t.assignee_bot_id "
      "       AND d.status = 'OPEN') "
      "ORDER BY t.updated_ms DESC LIMIT 4;",
      &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, pstJ->i64WorkerBotID);
  while ((pstJ->u32RowCnt < 4u) && (DM_DB_ROW == dm_db_step(pstS)))
  {
    bf__task_idle_row_st *pstR = &pstJ->astRows[pstJ->u32RowCnt++];
    pstR->i64TaskID = dm_db_col_int64(pstS, 0);
    task__copy_str(pstR->acTaskUID, sizeof(pstR->acTaskUID), dm_db_col_text(pstS, 1));
    pstR->i64ProjID = dm_db_col_int64(pstS, 2);
    pstR->i64CreatorBotID = dm_db_col_int64(pstS, 3);
    task__copy_str(pstR->acStatus, sizeof(pstR->acStatus), dm_db_col_text(pstS, 4));
    task__copy_str(pstR->acStage, sizeof(pstR->acStage), dm_db_col_text(pstS, 5));
    pstR->i32RejectCnt = dm_db_col_int(pstS, 6);
    pstR->i64UpdatedMs = dm_db_col_int64(pstS, 7);
    task__copy_str(pstR->acTitle, sizeof(pstR->acTitle), dm_db_col_text(pstS, 8));
    pstR->bHasNewerProjTask = (0 != dm_db_col_int(pstS, 9)) ? DM_TRUE : DM_FALSE;
  }
  dm_db_finalize(pstS);
  pstS = NULL;
  if ((pstJ->u32RowCnt > 0u) &&
      (DM_OK == dm_db_prep(pstDb,
                           "SELECT body_text FROM chat_msg "
                           "WHERE sender_type='bot' AND sender_bot_id=?1 AND body_text != '' "
                           "ORDER BY id DESC LIMIT 1;",
                           &pstS)))
  {
    (void)dm_db_bind_int64(pstS, 1, pstJ->i64WorkerBotID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcBody = dm_db_col_text(pstS, 0);
      if ((NULL != pcBody) && ('\0' != pcBody[0]))
      {
        size_t uSafe = task__utf8_trunc_len(pcBody, BF_TASK_IDLE_SNIPPET_MAX);
        memcpy(pstJ->acLastSnippet, pcBody, uSafe);
        pstJ->acLastSnippet[uSafe] = '\0';
      }
    }
    dm_db_finalize(pstS);
  }
  return DM_OK;
}

static bool_t bf__task_idle_is_worker_eligible(dm_in int64 i64BotID)
{
  if ((DM_TRUE != g_stTaskMgr.bInited) || (i64BotID <= 0))
    return DM_FALSE;
  if ((DM_TRUE == bf_ws_is_manager_bot(0, i64BotID)) ||
      (DM_TRUE == bf_chat_bot_is_foreman_cached(0, i64BotID)) ||
      (DM_TRUE == bf_chat_is_bot_handoff_busy(i64BotID)) ||
      (DM_TRUE == bf__task_is_bot_busy(i64BotID, NULL)) ||
      (DM_TRUE == bf_task_is_bot_paused(i64BotID, NULL, 0u)))
    return DM_FALSE;
  return DM_TRUE;
}

static void bf__task_idle_query_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__task_idle_query_job_st *pstJ = (bf__task_idle_query_job_st *)pvUser;
  int64 i64NowMs = bf_now_utc_ms();
  uint32 u32I = 0u;

  if (NULL == pstJ)
    return;
  if ((DM_OK != iRc) || (0u == pstJ->u32RowCnt) ||
      (DM_FALSE == bf__task_idle_is_worker_eligible(pstJ->i64WorkerBotID)))
  {
    dm_free_tag(pstJ);
    return;
  }
  for (u32I = 0u; u32I < pstJ->u32RowCnt; u32I++)
  {
    const bf__task_idle_row_st *pstR = &pstJ->astRows[u32I];
    char acMsg[640];
    bf_dfx_ctx_st stDfx;

    if ((DM_TRUE == bf_task__idle_row_is_suppressed(pstR->acStatus, pstR->i64UpdatedMs, i64NowMs,
                                                    pstR->bHasNewerProjTask)) ||
        (DM_TRUE == bf_task_is_proj_paused(pstR->i64ProjID, NULL, 0u)) ||
        (DM_TRUE == bf_task_is_task_paused(pstR->i64TaskID, NULL, 0u)) ||
        (('\0' != pstR->acStage[0]) &&
         (DM_TRUE == bf_task_is_stage_paused(pstR->i64ProjID, pstR->acStage, NULL, 0u))) ||
        (DM_TRUE == bf_task__idle_dedup_hit(pstR->i64TaskID, pstR->i32RejectCnt, pstR->i64UpdatedMs,
                                            pstR->acStatus)))
      continue;
    if (DM_TRUE ==
        bf_task__idle_pair_cd_check_mark(pstJ->i64WorkerBotID, pstR->i64CreatorBotID, i64NowMs))
      continue;
    bf_task__idle_dedup_mark(pstR->i64TaskID, pstR->i32RejectCnt, pstR->i64UpdatedMs,
                             pstR->acStatus, i64NowMs);
    if ('\0' != pstJ->acLastSnippet[0])
      (void)snprintf(acMsg, sizeof(acMsg),
                     "[任务未提审落IDLE提醒 #%lld uid=%s] Worker=#%lld 状态=%s 未调用 "
                     "botflow_task_submit 即落 IDLE（标题：%s）。最近回复摘录：%s",
                     (long long)pstR->i64TaskID, pstR->acTaskUID, (long long)pstJ->i64WorkerBotID,
                     pstR->acStatus, pstR->acTitle, pstJ->acLastSnippet);
    else
      (void)snprintf(acMsg, sizeof(acMsg),
                     "[任务未提审落IDLE提醒 #%lld uid=%s] Worker=#%lld 状态=%s 未调用 "
                     "botflow_task_submit 即落 IDLE（标题：%s）。",
                     (long long)pstR->i64TaskID, pstR->acTaskUID, (long long)pstJ->i64WorkerBotID,
                     pstR->acStatus, pstR->acTitle);
    if (DM_TRUE == bf_task__wake_should_dedup_envelope(pstR->i64ProjID, pstR->i64TaskID,
                                                       pstR->acStatus, pstR->i64CreatorBotID, acMsg,
                                                       i64NowMs))
      continue;
    bf__task_wake_bot_pair_or_dm(pstR->i64ProjID, pstJ->i64WorkerBotID, pstR->i64CreatorBotID,
                                 acMsg);
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "WORKER_IDLE_UNSUBMITTED";
    stDfx.i64ConvID = pstJ->i64LastConvID;
    stDfx.i64BotID = pstJ->i64WorkerBotID;
    bf_dfx_log_emit_rl(
        DM_LOG_LEVEL_WARN, "TASK", __FILE__, __LINE__, &s_stIdleUnsubRl, BF_DFX_RL_DEFAULT_WIN_MS,
        5u, &stDfx, "task_id=%lld worker=%lld creator=%lld status=%s", (long long)pstR->i64TaskID,
        (long long)pstJ->i64WorkerBotID, (long long)pstR->i64CreatorBotID, pstR->acStatus);
  }
  dm_free_tag(pstJ);
}

static void bf__task_idle_timer_cb(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  uint32 u32Idx = (NULL != pstCtx) ? (uint32)pstCtx->u64Tag : BF_TASK_IDLE_PEND_MAX;
  int64 i64BotID = 0;
  int64 i64LastConvID = 0;
  bf__task_idle_query_job_st *pstJ = NULL;

  (void)pvUser;
  if ((u32Idx >= BF_TASK_IDLE_PEND_MAX) || (DM_TRUE != s_astIdlePend[u32Idx].bUsed))
    return;
  i64BotID = s_astIdlePend[u32Idx].i64BotID;
  i64LastConvID = s_astIdlePend[u32Idx].i64LastConvID;
  memset(&s_astIdlePend[u32Idx], 0, sizeof(s_astIdlePend[u32Idx]));
  if (DM_FALSE == bf__task_idle_is_worker_eligible(i64BotID))
    return;
  pstJ = (bf__task_idle_query_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return;
  pstJ->i64WorkerBotID = i64BotID;
  pstJ->i64LastConvID = i64LastConvID;
  if (DM_OK != dm_db_submit(bf__task_idle_query_db, bf__task_idle_query_done, pstJ))
    dm_free_tag(pstJ);
}

static void bf__task_on_worker_settled_idle(dm_in int64 i64BotID, dm_in int64 i64LastConvID,
                                            dm_io void *pvUser)
{
  uint32 u32I = 0u;
  uint32 u32Slot = BF_TASK_IDLE_PEND_MAX;
  bf_sched_job_req_st stReq;
  char acKey[48];
  uint32 u32JobID = 0u;

  (void)pvUser;
  if (DM_FALSE == bf__task_idle_is_worker_eligible(i64BotID))
    return;
  for (u32I = 0u; u32I < BF_TASK_IDLE_PEND_MAX; u32I++)
  {
    if ((DM_TRUE == s_astIdlePend[u32I].bUsed) && (s_astIdlePend[u32I].i64BotID == i64BotID))
    {
      if (0u != s_astIdlePend[u32I].u32JobID)
        (void)sched_cancel(s_astIdlePend[u32I].u32JobID);
      u32Slot = u32I;
      break;
    }
    if ((BF_TASK_IDLE_PEND_MAX == u32Slot) && (DM_FALSE == s_astIdlePend[u32I].bUsed))
      u32Slot = u32I;
  }
  if (BF_TASK_IDLE_PEND_MAX == u32Slot)
    return;
  memset(&stReq, 0, sizeof(stReq));
  (void)snprintf(acKey, sizeof(acKey), "task.idle.unsub.%lld", (long long)i64BotID);
  stReq.pcKey = acKey;
  stReq.eScope = BF_SCHED_SCOPE_PRIMARY_ONLY;
  stReq.u32DelayMs = BF_TASK_IDLE_CHECK_DELAY_MS;
  stReq.u64Tag = (uint64)u32Slot;
  stReq.pfCb = bf__task_idle_timer_cb;
  if (DM_OK == sched_schedule(&stReq, &u32JobID))
  {
    s_astIdlePend[u32Slot].bUsed = DM_TRUE;
    s_astIdlePend[u32Slot].i64BotID = i64BotID;
    s_astIdlePend[u32Slot].i64LastConvID = i64LastConvID;
    s_astIdlePend[u32Slot].u32JobID = u32JobID;
  }
}

static void bf__task_idle_cancel_pending_for_bot(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_TASK_IDLE_PEND_MAX; u32I++)
  {
    if ((DM_TRUE == s_astIdlePend[u32I].bUsed) && (s_astIdlePend[u32I].i64BotID == i64BotID))
    {
      if (0u != s_astIdlePend[u32I].u32JobID)
        (void)sched_cancel(s_astIdlePend[u32I].u32JobID);
      memset(&s_astIdlePend[u32I], 0, sizeof(s_astIdlePend[u32I]));
    }
  }
}

static bool_t bf__task_handoff_resume_eligible(dm_in int64 i64BotID)
{
  if ((DM_TRUE != g_stTaskMgr.bInited) || (i64BotID <= 0))
    return DM_FALSE;
  if ((DM_TRUE == bf_chat_is_bot_handoff_busy(i64BotID)) ||
      (DM_TRUE == bf__task_is_bot_busy(i64BotID, NULL)) ||
      (DM_TRUE == bf_task_is_bot_paused(i64BotID, NULL, 0u)))
    return DM_FALSE;
  return DM_TRUE;
}

static int bf__task_handoff_resume_query_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__task_handoff_res_job_st *pstJ = (bf__task_handoff_res_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT COUNT(1) FROM chat_unread_pending "
                          "WHERE bot_id=?1 AND consumed_turn_id=0;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, pstJ->i64BotID);
    if (DM_DB_ROW == dm_db_step(pstS))
      pstJ->u32UnreadCnt = (uint32)dm_db_col_int(pstS, 0);
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (pstJ->u32UnreadCnt > 0u)
    return DM_OK;

  iRc = dm_db_prep(pstDb,
                   "SELECT t.id, t.task_uid, t.proj_id, t.creator_bot_id, t.status, t.stage, "
                   "t.reject_count, t.updated_ms, t.title "
                   "FROM task_item t "
                   "JOIN chat_bot b ON b.id = t.assignee_bot_id "
                   "WHERE t.assignee_bot_id = ?1 "
                   "  AND b.retired_ms = 0 "
                   "  AND t.status = 'DOING' "
                   "  AND (t.upstream_id <= 0 OR EXISTS ("
                   "       SELECT 1 FROM task_item u WHERE u.id = t.upstream_id "
                   "       AND u.status IN ('ACCEPTED', 'DONE'))) "
                   "  AND NOT EXISTS ("
                   "       SELECT 1 FROM task_decision d WHERE d.bot_id = t.assignee_bot_id "
                   "       AND d.status = 'OPEN') "
                   "ORDER BY t.updated_ms DESC LIMIT 4;",
                   &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, pstJ->i64BotID);
  while ((pstJ->u32RowCnt < 4u) && (DM_DB_ROW == dm_db_step(pstS)))
  {
    bf__task_idle_row_st *pstR = &pstJ->astRows[pstJ->u32RowCnt++];
    pstR->i64TaskID = dm_db_col_int64(pstS, 0);
    task__copy_str(pstR->acTaskUID, sizeof(pstR->acTaskUID), dm_db_col_text(pstS, 1));
    pstR->i64ProjID = dm_db_col_int64(pstS, 2);
    pstR->i64CreatorBotID = dm_db_col_int64(pstS, 3);
    task__copy_str(pstR->acStatus, sizeof(pstR->acStatus), dm_db_col_text(pstS, 4));
    task__copy_str(pstR->acStage, sizeof(pstR->acStage), dm_db_col_text(pstS, 5));
    pstR->i32RejectCnt = dm_db_col_int(pstS, 6);
    pstR->i64UpdatedMs = dm_db_col_int64(pstS, 7);
    task__copy_str(pstR->acTitle, sizeof(pstR->acTitle), dm_db_col_text(pstS, 8));
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static void bf__task_handoff_resume_query_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__task_handoff_res_job_st *pstJ = (bf__task_handoff_res_job_st *)pvUser;
  const bf__task_idle_row_st *apstActive[4];
  uint32 u32ActiveCnt = 0u;
  uint32 u32I = 0u;
  bool_t bCapHit = DM_FALSE;
  int64 i64NowMs = bf_now_utc_ms();
  char acList[256] = "";
  char acMsg[512];
  size_t uPos = 0u;
  bf_dfx_ctx_st stDfx;

  if ((NULL == pstJ) || (DM_TRUE != g_stTaskMgr.bInited))
  {
    if (NULL != pstJ)
      dm_free_tag(pstJ);
    return;
  }
  if ((DM_OK != iRc) || (pstJ->u32UnreadCnt > 0u) || (0u == pstJ->u32RowCnt) ||
      (DM_FALSE == bf__task_handoff_resume_eligible(pstJ->i64BotID)))
  {
    dm_free_tag(pstJ);
    return;
  }
  for (u32I = 0u; u32I < pstJ->u32RowCnt; u32I++)
  {
    const bf__task_idle_row_st *pstR = &pstJ->astRows[u32I];
    if ((DM_TRUE == bf_task_is_proj_paused(pstR->i64ProjID, NULL, 0u)) ||
        (DM_TRUE == bf_task_is_task_paused(pstR->i64TaskID, NULL, 0u)) ||
        (('\0' != pstR->acStage[0]) &&
         (DM_TRUE == bf_task_is_stage_paused(pstR->i64ProjID, pstR->acStage, NULL, 0u))))
      continue;
    apstActive[u32ActiveCnt++] = pstR;
  }
  if (0u == u32ActiveCnt)
  {
    dm_free_tag(pstJ);
    return;
  }
  bf__task_idle_cancel_pending_for_bot(pstJ->i64BotID);
  if (DM_TRUE == bf_task__handoff_resume_rate_check_mark(pstJ->i64BotID, i64NowMs, &bCapHit))
  {
    if (DM_TRUE == bCapHit)
    {
      memset(&stDfx, 0, sizeof(stDfx));
      stDfx.pcOp = "HANDOFF_AUTO_RESUME_CAP";
      stDfx.i64ConvID = pstJ->i64LastConvID;
      stDfx.i64BotID = pstJ->i64BotID;
      bf_dfx_log_emit_rl(DM_LOG_LEVEL_WARN, "TASK", __FILE__, __LINE__, &s_stHandoffResCapRl,
                         BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx, "bot=%lld active_doing=%u cap=%u",
                         (long long)pstJ->i64BotID, (unsigned)u32ActiveCnt,
                         (unsigned)BF_TASK_HANDOFF_RES_CAP);
    }
    dm_free_tag(pstJ);
    return;
  }
  for (u32I = 0u; u32I < u32ActiveCnt; u32I++)
  {
    int iN = snprintf(acList + uPos, sizeof(acList) - uPos, "%s#%lld", (u32I > 0u) ? "," : "",
                      (long long)apstActive[u32I]->i64TaskID);
    if ((iN <= 0) || ((size_t)iN >= (sizeof(acList) - uPos)))
      break;
    uPos += (size_t)iN;
  }
  (void)snprintf(acMsg, sizeof(acMsg),
                 "[HANDOFF_AUTO_RESUME] 上下文交接已完成，你仍有 %u 项在途 DOING 任务（%s）。"
                 "请按交接单「下一步第一动作」直接继续推进并在完工后提交。",
                 (unsigned)u32ActiveCnt, acList);
  if (pstJ->i64LastConvID > 0)
    bf__task_send_system_msg(pstJ->i64LastConvID, pstJ->i64BotID, acMsg);
  else
    bf__task_wake_bot_dm(apstActive[0]->i64ProjID, pstJ->i64BotID, acMsg);
  memset(&stDfx, 0, sizeof(stDfx));
  stDfx.pcOp = "HANDOFF_AUTO_RESUME";
  stDfx.i64ConvID = pstJ->i64LastConvID;
  stDfx.i64BotID = pstJ->i64BotID;
  bf_dfx_log_emit_rl(DM_LOG_LEVEL_WARN, "TASK", __FILE__, __LINE__, &s_stHandoffResRl,
                     BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx, "bot=%lld active_doing=%u tasks=%s",
                     (long long)pstJ->i64BotID, (unsigned)u32ActiveCnt, acList);
  dm_free_tag(pstJ);
}

static void bf__task_handoff_resume_timer_cb(dm_in const bf_sched_fire_ctx_st *pstCtx,
                                             dm_io void *pvUser)
{
  uint32 u32Idx = (NULL != pstCtx) ? (uint32)pstCtx->u64Tag : BF_TASK_IDLE_PEND_MAX;
  int64 i64BotID = 0;
  int64 i64LastConvID = 0;
  bf__task_handoff_res_job_st *pstJ = NULL;

  (void)pvUser;
  if ((u32Idx >= BF_TASK_IDLE_PEND_MAX) || (DM_TRUE != s_astHandoffResPend[u32Idx].bUsed))
    return;
  i64BotID = s_astHandoffResPend[u32Idx].i64BotID;
  i64LastConvID = s_astHandoffResPend[u32Idx].i64LastConvID;
  memset(&s_astHandoffResPend[u32Idx], 0, sizeof(s_astHandoffResPend[u32Idx]));
  if (DM_FALSE == bf__task_handoff_resume_eligible(i64BotID))
    return;
  pstJ = (bf__task_handoff_res_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return;
  pstJ->i64BotID = i64BotID;
  pstJ->i64LastConvID = i64LastConvID;
  if (DM_OK !=
      dm_db_submit(bf__task_handoff_resume_query_db, bf__task_handoff_resume_query_done, pstJ))
    dm_free_tag(pstJ);
}

static void bf__task_on_bot_handoff_idle(dm_in int64 i64BotID, dm_in int64 i64LastConvID,
                                         dm_io void *pvUser)
{
  uint32 u32I = 0u;
  uint32 u32Slot = BF_TASK_IDLE_PEND_MAX;
  bf_sched_job_req_st stReq;
  char acKey[48];
  uint32 u32JobID = 0u;

  (void)pvUser;
  bf__task_idle_cancel_pending_for_bot(i64BotID);
  if (DM_FALSE == bf__task_handoff_resume_eligible(i64BotID))
    return;
  for (u32I = 0u; u32I < BF_TASK_IDLE_PEND_MAX; u32I++)
  {
    if ((DM_TRUE == s_astHandoffResPend[u32I].bUsed) &&
        (s_astHandoffResPend[u32I].i64BotID == i64BotID))
    {
      if (0u != s_astHandoffResPend[u32I].u32JobID)
        (void)sched_cancel(s_astHandoffResPend[u32I].u32JobID);
      u32Slot = u32I;
      break;
    }
    if ((BF_TASK_IDLE_PEND_MAX == u32Slot) && (DM_FALSE == s_astHandoffResPend[u32I].bUsed))
      u32Slot = u32I;
  }
  if (BF_TASK_IDLE_PEND_MAX == u32Slot)
    return;
  memset(&stReq, 0, sizeof(stReq));
  (void)snprintf(acKey, sizeof(acKey), "task.handoff.resume.%lld", (long long)i64BotID);
  stReq.pcKey = acKey;
  stReq.eScope = BF_SCHED_SCOPE_PRIMARY_ONLY;
  stReq.u32DelayMs = BF_TASK_HANDOFF_RES_DELAY_MS;
  stReq.u64Tag = (uint64)u32Slot;
  stReq.pfCb = bf__task_handoff_resume_timer_cb;
  if (DM_OK == sched_schedule(&stReq, &u32JobID))
  {
    s_astHandoffResPend[u32Slot].bUsed = DM_TRUE;
    s_astHandoffResPend[u32Slot].i64BotID = i64BotID;
    s_astHandoffResPend[u32Slot].i64LastConvID = i64LastConvID;
    s_astHandoffResPend[u32Slot].u32JobID = u32JobID;
  }
}

void bf__task_idle_guard_fini(void)
{
  uint32 u32I = 0u;
  bf_svc_push_set_state_cb(NULL, NULL);
  bf_task_stall_fini();
  bf__task_err_esc_reset();
  bf__task_wake_retry_clear_all();
  bf_chat_set_settled_idle_hook(NULL, NULL);
  bf_chat_set_handoff_idle_hook(NULL, NULL);
  for (u32I = 0u; u32I < BF_TASK_IDLE_PEND_MAX; u32I++)
  {
    if ((DM_TRUE == s_astIdlePend[u32I].bUsed) && (0u != s_astIdlePend[u32I].u32JobID))
      (void)sched_cancel(s_astIdlePend[u32I].u32JobID);
    if ((DM_TRUE == s_astHandoffResPend[u32I].bUsed) && (0u != s_astHandoffResPend[u32I].u32JobID))
      (void)sched_cancel(s_astHandoffResPend[u32I].u32JobID);
  }
  memset(s_astIdlePend, 0, sizeof(s_astIdlePend));
  memset(&s_stTaskWakeStaleRlBkt, 0, sizeof(s_stTaskWakeStaleRlBkt));
  bf_task__wake_guard_reset();
  memset(s_astHandoffResPend, 0, sizeof(s_astHandoffResPend));
}

int bf_biz_task_init_with_defaults(dm_in bf_task_cancel_active_turn_fn pfCancelActiveTurn,
                                   dm_io void *pvUser)
{
  bf_biz_task_hooks_st stTask;
  int iRc = DM_OK;

  memset(&stTask, 0, sizeof(stTask));
  task__uid_cache_reset();
  stTask.pfOnTaskDispatched = bf__task_on_dispatched;
  stTask.pfOnTaskDispatchedDetail = bf__task_on_dispatched_detail;
  stTask.pfOnTaskSubmitted = bf__task_on_submitted;
  stTask.pfOnTaskRejected = bf__task_on_rejected;
  stTask.pfOnBatchDone = bf__task_on_batch_done;
  stTask.pfOnBatchReviewReady = bf__task_on_batch_review_ready;
  stTask.pfOnDecisionResolved = bf__task_on_decision_resolved;
  stTask.pfOnScheduleFire = bf__task_on_schedule_fire;
  stTask.pfOnScheduleFireSlot = bf__task_on_schedule_fire_slot;
  stTask.pfCancelActiveTurn = pfCancelActiveTurn;
  stTask.pfOnResumed = bf__task_on_resumed;
  stTask.pfIsBotBusy = bf__task_is_bot_busy;
  stTask.pvUser = pvUser;
  iRc = bf_biz_task_init(&stTask);
  if (DM_OK == iRc)
  {
    bf_svc_push_set_state_cb(bf_task_on_push_state_change, NULL);
    bf_task_stall_configure(0u, 0u);
    bf_task_stall_init();
    bf_chat_set_settled_idle_hook(bf__task_on_worker_settled_idle, NULL);
    bf_chat_set_handoff_idle_hook(bf__task_on_bot_handoff_idle, NULL);
    (void)bf_task_sched_reload_primary();
  }
  return iRc;
}
