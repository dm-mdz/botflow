/**
 ******************************************************************************
 * @file    bf_api_acp_dispatch_guard.c
 * @brief   BF-742 ACP 派发忙态竞态闭环守卫（<=320L）：
 *          规范 turn_uid 绑定 + DRAINING_FINISH 1-deep 挂起排空 + 人类优先软重入队。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.guard"

#include "bf_api_acp_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"

#include <dm/json.h>

#include <stdio.h>
#include <string.h>

typedef struct bf_acp_drain_slot
{
  bool_t bDraining;
  int64 i64BotID;
  int64 i64TurnID;
  char acTurnUID[128];
  bool_t bHasPending;
  bf_chat_dispatch_out_st stPendingDisp;
  char acOriginDev[64];
  int64 i64OriginTurnID;
  int64 i64OriginConvID;
  int64 i64OriginBotID;
} bf_acp_drain_slot_st;

static bf_acp_drain_slot_st g_astDrainSlots[BF_ACP_SLOT_MAX];

static char *bf_acp__guard_dup_str(dm_in const char *pcSrc)
{
  size_t uLen = ((NULL != pcSrc) && ('\0' != pcSrc[0])) ? strlen(pcSrc) : 0u;
  char *pcOut = (uLen > 0u) ? (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO) : NULL;
  if (NULL != pcOut)
    memcpy(pcOut, pcSrc, uLen + 1u);
  return pcOut;
}

static bf_acp_drain_slot_st *bf_acp__guard_find_drain(dm_in int64 i64BotID, dm_in bool_t bAlloc)
{
  uint32 u32I = 0u;
  bf_acp_drain_slot_st *pstFree = NULL;
  if (i64BotID <= 0)
    return NULL;
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_drain_slot_st *pstD = &g_astDrainSlots[u32I];
    if (((DM_TRUE == pstD->bDraining) || (DM_TRUE == pstD->bHasPending)) &&
        (pstD->i64BotID == i64BotID))
      return pstD;
    if ((NULL == pstFree) && (DM_FALSE == pstD->bDraining) && (DM_FALSE == pstD->bHasPending))
      pstFree = pstD;
  }
  if ((DM_TRUE == bAlloc) && (NULL != pstFree))
  {
    memset(pstFree, 0, sizeof(*pstFree));
    pstFree->i64BotID = i64BotID;
    return pstFree;
  }
  return NULL;
}

static bool_t bf_acp__guard_dup_ok(dm_in const char *pcSrc, dm_in const char *pcDst)
{
  return ((NULL == pcSrc) || ('\0' == pcSrc[0]) || (NULL != pcDst)) ? DM_TRUE : DM_FALSE;
}

static int bf_acp__guard_copy_disp(dm_out bf_chat_dispatch_out_st *pstDst,
                                   dm_in const bf_chat_dispatch_out_st *pstSrc)
{
  *pstDst = *pstSrc;
  pstDst->pcFedMsgIdsJson = bf_acp__guard_dup_str(pstSrc->pcFedMsgIdsJson);
  pstDst->pcMergedPrompt = bf_acp__guard_dup_str(pstSrc->pcMergedPrompt);
  pstDst->pcDedupAttachJson = bf_acp__guard_dup_str(pstSrc->pcDedupAttachJson);
  if ((DM_FALSE == bf_acp__guard_dup_ok(pstSrc->pcFedMsgIdsJson, pstDst->pcFedMsgIdsJson)) ||
      (DM_FALSE == bf_acp__guard_dup_ok(pstSrc->pcMergedPrompt, pstDst->pcMergedPrompt)) ||
      (DM_FALSE == bf_acp__guard_dup_ok(pstSrc->pcDedupAttachJson, pstDst->pcDedupAttachJson)))
  {
    bf_chat_dispatch_out_free(pstDst);
    return DM_ALLOC;
  }
  return DM_OK;
}

void bf_acp__guard_reset_all(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    if (DM_TRUE == g_astDrainSlots[u32I].bHasPending)
      bf_chat_dispatch_out_free(&g_astDrainSlots[u32I].stPendingDisp);
    memset(&g_astDrainSlots[u32I], 0, sizeof(g_astDrainSlots[u32I]));
  }
}

void bf_acp__guard_ensure_turn_uid(dm_io bf_acp_turn_runner_st *pstRun)
{
  const char *pcDev = NULL;
  if ((NULL == pstRun) || ('\0' != pstRun->acTurnUID[0]))
    return;
  pcDev = ('\0' != pstRun->acDeviceID[0]) ? pstRun->acDeviceID : "local";
  if (pstRun->i64TurnID > 0)
    (void)snprintf(pstRun->acTurnUID, sizeof(pstRun->acTurnUID), "turn_%s_%lld", pcDev,
                   (long long)pstRun->i64TurnID);
  else
    (void)snprintf(pstRun->acTurnUID, sizeof(pstRun->acTurnUID), "turn_async_%lld_%llu",
                   (long long)pstRun->i64BotID, (unsigned long long)pstRun->u64RunSeq);
}

void bf_acp__guard_mark_draining(dm_in int64 i64BotID, dm_in int64 i64TurnID,
                                 dm_in const char *pcTurnUID)
{
  bf_acp_drain_slot_st *pstD = bf_acp__guard_find_drain(i64BotID, DM_TRUE);
  if (NULL == pstD)
    return;
  pstD->bDraining = DM_TRUE;
  pstD->i64BotID = i64BotID;
  pstD->i64TurnID = i64TurnID;
  bf_acp__copy_str(pstD->acTurnUID, sizeof(pstD->acTurnUID), (NULL != pcTurnUID) ? pcTurnUID : "");
}

bool_t bf_acp__guard_is_draining(dm_in int64 i64BotID)
{
  bf_acp_drain_slot_st *pstD = bf_acp__guard_find_drain(i64BotID, DM_FALSE);
  uint32 u32I = 0u;
  if ((NULL != pstD) && (DM_TRUE == pstD->bDraining))
    return DM_TRUE;
  for (u32I = 0u; (i64BotID > 0) && (u32I < BF_ACP_SLOT_MAX); u32I++)
  {
    const bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    if ((DM_TRUE == pstR->bUsed) && (pstR->i64BotID == i64BotID) &&
        (BF_ACP_RPHASE_DRAINING_FINISH == pstR->ePhase))
      return DM_TRUE;
  }
  return DM_FALSE;
}

bool_t bf_acp__guard_try_park_draining(dm_in const bf_chat_dispatch_out_st *pstDisp,
                                       dm_in const char *pcOriginDev, dm_in int64 i64OriginTurnID,
                                       dm_in int64 i64OriginConvID, dm_in int64 i64OriginBotID)
{
  bf_acp_drain_slot_st *pstD = NULL;
  if ((NULL == pstDisp) || (DM_FALSE == bf_acp__guard_is_draining(pstDisp->i64BotID)))
    return DM_FALSE;
  pstD = bf_acp__guard_find_drain(pstDisp->i64BotID, DM_TRUE);
  if (NULL == pstD)
    return DM_FALSE;
  if ((DM_FALSE == pstD->bHasPending) &&
      (DM_OK == bf_acp__guard_copy_disp(&pstD->stPendingDisp, pstDisp)))
  {
    pstD->bHasPending = DM_TRUE;
    bf_acp__copy_str(pstD->acOriginDev, sizeof(pstD->acOriginDev),
                     (NULL != pcOriginDev) ? pcOriginDev : "");
    pstD->i64OriginTurnID = i64OriginTurnID;
    pstD->i64OriginConvID = i64OriginConvID;
    pstD->i64OriginBotID = i64OriginBotID;
    return DM_TRUE;
  }
  if (((NULL == pcOriginDev) || ('\0' == pcOriginDev[0])) &&
      (DM_OK == bf_chat_requeue_busy_dispatch(pstDisp, 0, NULL, 0, NULL)))
    return DM_TRUE;
  return DM_FALSE;
}

void bf_acp__guard_clear_and_drain(dm_in int64 i64BotID)
{
  bf_acp_drain_slot_st *pstD = bf_acp__guard_find_drain(i64BotID, DM_FALSE);
  bf_acp_drain_slot_st stSaved;
  if (NULL == pstD)
    return;
  stSaved = *pstD;
  memset(pstD, 0, sizeof(*pstD));
  if (DM_TRUE == stSaved.bHasPending)
  {
    bf_acp__dispatch_start_runner(
        &stSaved.stPendingDisp, ('\0' != stSaved.acOriginDev[0]) ? stSaved.acOriginDev : NULL,
        stSaved.i64OriginTurnID, stSaved.i64OriginConvID, stSaved.i64OriginBotID);
    bf_chat_dispatch_out_free(&stSaved.stPendingDisp);
  }
}

void bf_acp__guard_evict_speculative_async(dm_in int64 i64BotID, dm_in const char *pcBotUID,
                                           dm_in int64 i64NewTurnID)
{
  bool_t bHasUid = ((NULL != pcBotUID) && ('\0' != pcBotUID[0])) ? DM_TRUE : DM_FALSE;
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    bf_acp_slot_st *pstS = NULL;
    if ((DM_TRUE != pstR->bUsed) || (DM_TRUE == pstR->bFinished) ||
        (DM_TRUE != pstR->bIsImplicitAsync) || (pstR->i64TurnID > 0))
      continue;
    if (((i64BotID <= 0) || (pstR->i64BotID != i64BotID)) &&
        ((DM_FALSE == bHasUid) || (0 != strcmp(pstR->acBotUID, pcBotUID))))
      continue;
    pstS = (pstR->u32SlotID > 0u) ? bf_acp__slot_by_id(pstR->u32SlotID) : NULL;
    if (NULL != pstS)
    {
      pstS->bAsyncStreamActive = DM_FALSE;
      pstS->i64AsyncTurnID = 0;
      pstS->i64AsyncMsgID = 0;
      pstS->bAsyncFenced = DM_TRUE;
    }
    BF_DFX_WARN((&(bf_dfx_ctx_st){"ACP_EVICT_SPEC_ASYNC", pstR->i64ConvID, pstR->i64BotID,
                                  pstR->i64TurnID, pstR->u32SlotID, 0, 0}),
                "precreate=%d new_turn=%lld", (int)pstR->bPrecreateInFlight,
                (long long)i64NewTurnID);
    bf_acp__runner_clear(pstR);
  }
}

bf_acp_turn_runner_st *bf_acp__guard_find_active_by_bot(dm_in int64 i64BotID,
                                                        dm_in const char *pcBotUID)
{
  uint32 u32I = 0u;
  bool_t bHasUid = ((NULL != pcBotUID) && ('\0' != pcBotUID[0])) ? DM_TRUE : DM_FALSE;
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32I];
    if ((DM_TRUE != pstR->bUsed) || (DM_TRUE == pstR->bFinished) ||
        ((DM_TRUE == pstR->bIsImplicitAsync) && (pstR->i64TurnID <= 0)))
      continue;
    if (((i64BotID > 0) && (pstR->i64BotID == i64BotID)) ||
        ((DM_TRUE == bHasUid) && (0 == strcmp(pstR->acBotUID, pcBotUID))))
      return pstR;
  }
  return NULL;
}

static bool_t bf_acp__guard_pres_is_busy(dm_in const bf_push_presence_st *pstPres)
{
  if (NULL == pstPres)
    return DM_FALSE;
  return ((BF_BOT_ST_IDLE != pstPres->eState) && (BF_BOT_ST_ERROR != pstPres->eState) &&
          (BF_BOT_ST_OFFLINE != pstPres->eState))
             ? DM_TRUE
             : DM_FALSE;
}

static void bf_acp__guard_format_busy_meta(dm_in const bf_chat_dispatch_out_st *pstDisp,
                                           dm_in const bf_acp_turn_runner_st *pstBusy,
                                           dm_in bool_t bRemote, dm_in bool_t bRequeueBusy,
                                           dm_out char *pcOut, dm_in size_t uCap)
{
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  int64 i64ActTurn = 0;
  int64 i64ActConv = 0;
  const char *pcActTurnUid = "";
  const char *pcActBotUid = "";
  const char *pcActDev = "";
  bf_push_presence_st stPres;

  bf_acp__copy_str(pcOut, uCap, "{}");
  if (NULL != pstBusy)
  {
    if (DM_TRUE == bRemote)
    {
      i64ActTurn = (pstBusy->i64OriginTurnID > 0) ? pstBusy->i64OriginTurnID : 0;
      i64ActConv = (pstBusy->i64OriginConvID > 0) ? pstBusy->i64OriginConvID : 0;
    }
    else
    {
      i64ActTurn = pstBusy->i64TurnID;
      i64ActConv = pstBusy->i64ConvID;
    }
    pcActTurnUid = pstBusy->acTurnUID;
    pcActBotUid = pstBusy->acBotUID;
    pcActDev = pstBusy->acDeviceID;
  }
  else if ((NULL != pstDisp) && (pstDisp->i64BotID > 0))
  {
    memset(&stPres, 0, sizeof(stPres));
    if ((DM_OK == push_presence_get(pstDisp->i64BotID, &stPres)) &&
        (DM_TRUE == bf_acp__guard_pres_is_busy(&stPres)))
    {
      i64ActTurn = (DM_TRUE == bRemote) ? 0 : stPres.i64ActiveTurnID;
      i64ActConv = (DM_TRUE == bRemote) ? 0 : stPres.i64ActiveConvID;
      pcActTurnUid = stPres.acActiveTurnUID;
      pcActBotUid = ('\0' != stPres.acBotUID[0]) ? stPres.acBotUID : pstDisp->acBotUID;
      pcActDev = stPres.acExecDeviceID;
    }
  }
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
    return;
  pstO = dm_json_mut_obj(pstDoc);
  if (NULL != pstO)
  {
    char *pcRaw = NULL;
    size_t uLen = 0u;
    dm_json_mut_set_root(pstDoc, pstO);
    (void)dm_json_mut_obj_add_bool(pstDoc, pstO, "reject_busy", DM_TRUE);
    if (DM_TRUE == bRequeueBusy)
      (void)dm_json_mut_obj_add_bool(pstDoc, pstO, "requeue_busy", DM_TRUE);
    (void)dm_json_mut_obj_add_int(pstDoc, pstO, "active_turn_id", i64ActTurn);
    (void)dm_json_mut_obj_add_int(pstDoc, pstO, "active_conv_id", i64ActConv);
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "active_turn_uid", pcActTurnUid);
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "active_bot_uid", pcActBotUid);
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "active_exec_dev", pcActDev);
    pcRaw = dm_json_write(pstDoc, &uLen);
    if ((NULL != pcRaw) && (uLen < uCap))
      bf_acp__copy_str(pcOut, uCap, pcRaw);
    if (NULL != pcRaw)
      dm_json_free(pcRaw);
  }
  dm_json_mut_free(pstDoc);
}

void bf_acp__guard_dispatch_reject(dm_in const bf_chat_dispatch_out_st *pstDisp,
                                   dm_in const bf_acp_turn_runner_st *pstBusy,
                                   dm_in const char *pcOriginDev, dm_in int64 i64OriginTurnID,
                                   dm_in int64 i64OriginConvID, dm_in int64 i64OriginBotID,
                                   dm_in const char *pcErrCode, dm_in const char *pcReplyText)
{
  char acBusyMeta[512];
  bool_t bIsBusyCode =
      ((NULL != pcErrCode) && (0 == strcmp(pcErrCode, "BOT_BUSY"))) ? DM_TRUE : DM_FALSE;

  if ((NULL != pcOriginDev) && ('\0' != pcOriginDev[0]))
  {
    if (NULL != g_stAcpMgr.stHooks.pfRemoteFinish)
    {
      bf_cluster_rturn_finish_in_st stRf;
      memset(&stRf, 0, sizeof(stRf));
      stRf.pcOriginDeviceID = pcOriginDev;
      stRf.i64OriginTurnID = i64OriginTurnID;
      stRf.i64OriginConvID = i64OriginConvID;
      stRf.i64OriginBotID = i64OriginBotID;
      stRf.pcStatus = "error";
      stRf.pcReplyText = pcReplyText;
      stRf.pcThinkingText = "";
      if (DM_TRUE == bIsBusyCode)
      {
        bf_acp__guard_format_busy_meta(pstDisp, pstBusy, DM_TRUE, DM_TRUE, acBusyMeta,
                                       sizeof(acBusyMeta));
        stRf.pcUsageJson = acBusyMeta;
      }
      else
      {
        stRf.pcUsageJson = "{}";
      }
      stRf.pcErrCode = pcErrCode;
      g_stAcpMgr.stHooks.pfRemoteFinish(&stRf, g_stAcpMgr.stHooks.pvUser);
    }
    return;
  }
  if ((NULL == pstDisp) || (pstDisp->i64TurnID <= 0))
    return;
  if ((NULL != pstBusy) && (pstDisp->i64TurnID != pstBusy->i64TurnID))
  {
    bf_acp__guard_format_busy_meta(pstDisp, pstBusy, DM_FALSE, DM_FALSE, acBusyMeta,
                                   sizeof(acBusyMeta));
    (void)bf_chat_turn_finish(pstDisp->i64TurnID, pstDisp->i64ConvID, pstDisp->i64BotID,
                              pcReplyText, acBusyMeta, "error", NULL, NULL);
    return;
  }
  if (NULL == pstBusy)
    (void)bf_chat_turn_finish(pstDisp->i64TurnID, pstDisp->i64ConvID, pstDisp->i64BotID,
                              pcReplyText, "{}", "error", NULL, NULL);
}

typedef struct bf_acp_pres_rq_ctx
{
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  char acBotUID[64];
  char acTurnUID[128];
} bf_acp_pres_rq_ctx_st;

static void bf_acp__guard_on_pres_requeue_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_acp_pres_rq_ctx_st *pstC = (bf_acp_pres_rq_ctx_st *)pvUser;
  if (NULL == pstC)
    return;
  if (DM_OK != iRc)
  {
    bf_chat_dispatch_out_st stMin;
    memset(&stMin, 0, sizeof(stMin));
    stMin.i64TurnID = pstC->i64TurnID;
    stMin.i64ConvID = pstC->i64ConvID;
    stMin.i64BotID = pstC->i64BotID;
    bf_acp__copy_str(stMin.acBotUID, sizeof(stMin.acBotUID), pstC->acBotUID);
    bf_acp__copy_str(stMin.acTurnUID, sizeof(stMin.acTurnUID), pstC->acTurnUID);
    BF_DFX_ERROR((&(bf_dfx_ctx_st){"DISPATCH_REJECT_PRESENCE", 0, pstC->i64BotID, pstC->i64TurnID,
                                   0, iRc, 0}),
                 "bot_uid=%s turn_uid=%s", pstC->acBotUID, pstC->acTurnUID);
    bf_acp__guard_dispatch_reject(&stMin, NULL, NULL, 0, 0, 0, "BOT_BUSY",
                                  "[ACP Error] bot presence busy");
  }
  dm_free_tag(pstC);
}

static bool_t bf_acp__guard_requeue_local_presence(dm_in const bf_chat_dispatch_out_st *pstDisp,
                                                   dm_in const bf_push_presence_st *pstPres)
{
  bf_chat_requeue_busy_in_st stReq;
  bf_acp_pres_rq_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDisp) || (pstDisp->i64TurnID <= 0) || (pstDisp->i64ConvID <= 0) ||
      (pstDisp->i64BotID <= 0))
    return DM_FALSE;
  pstC = (bf_acp_pres_rq_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
    return DM_FALSE;
  pstC->i64TurnID = pstDisp->i64TurnID;
  pstC->i64ConvID = pstDisp->i64ConvID;
  pstC->i64BotID = pstDisp->i64BotID;
  bf_acp__copy_str(pstC->acBotUID, sizeof(pstC->acBotUID), pstDisp->acBotUID);
  bf_acp__copy_str(pstC->acTurnUID, sizeof(pstC->acTurnUID), pstDisp->acTurnUID);

  memset(&stReq, 0, sizeof(stReq));
  stReq.i64TurnID = pstDisp->i64TurnID;
  stReq.i64ConvID = pstDisp->i64ConvID;
  stReq.i64BotID = pstDisp->i64BotID;
  stReq.i64ActiveTurnID = pstPres->i64ActiveTurnID;
  stReq.i64ActiveConvID = pstPres->i64ActiveConvID;
  bf_acp__copy_str(stReq.acActiveTurnUID, sizeof(stReq.acActiveTurnUID), pstPres->acActiveTurnUID);
  bf_acp__copy_str(stReq.acActiveBotUID, sizeof(stReq.acActiveBotUID),
                   ('\0' != pstPres->acBotUID[0]) ? pstPres->acBotUID : pstDisp->acBotUID);
  bf_acp__copy_str(stReq.acActiveExecDev, sizeof(stReq.acActiveExecDev), pstPres->acExecDeviceID);

  iRc = bf_chat_requeue_busy_turn_by_id(&stReq, bf_acp__guard_on_pres_requeue_done, pstC);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstC);
    return DM_FALSE;
  }
  return DM_TRUE;
}

bool_t bf_acp__guard_handle_busy(dm_in const bf_chat_dispatch_out_st *pstDisp,
                                 dm_io bf_acp_turn_runner_st *pstBusy,
                                 dm_in const char *pcOriginDev, dm_in int64 i64OriginTurnID,
                                 dm_in int64 i64OriginConvID, dm_in int64 i64OriginBotID)
{
  bool_t bIsLocal = ((NULL == pcOriginDev) || ('\0' == pcOriginDev[0])) ? DM_TRUE : DM_FALSE;

  if (NULL == pstBusy)
  {
    bf_push_presence_st stPres;
    memset(&stPres, 0, sizeof(stPres));
    if ((DM_TRUE == bIsLocal) && (DM_OK == push_presence_get(pstDisp->i64BotID, &stPres)) &&
        (DM_TRUE == bf_acp__guard_pres_is_busy(&stPres)) &&
        (DM_TRUE == bf_acp__guard_requeue_local_presence(pstDisp, &stPres)))
      return DM_TRUE;
    BF_DFX_ERROR((&(bf_dfx_ctx_st){"DISPATCH_REJECT_PRESENCE", 0, pstDisp->i64BotID,
                                   pstDisp->i64TurnID, 0, DM_BUSY, 0}),
                 "bot_uid=%s turn_uid=%s", pstDisp->acBotUID, pstDisp->acTurnUID);
    bf_acp__guard_dispatch_reject(pstDisp, NULL, pcOriginDev, i64OriginTurnID, i64OriginConvID,
                                  i64OriginBotID, "BOT_BUSY", "[ACP Error] bot presence busy");
    return DM_TRUE;
  }

  if ((pstDisp->i64TurnID == pstBusy->i64TurnID) ||
      (('\0' != pstDisp->acTurnUID[0]) && ('\0' != pstBusy->acTurnUID[0]) &&
       (0 == strcmp(pstDisp->acTurnUID, pstBusy->acTurnUID))))
    return DM_TRUE;
  if (BF_ACP_RPHASE_DRAINING_FINISH == pstBusy->ePhase)
  {
    bf_acp__guard_mark_draining(pstBusy->i64BotID, pstBusy->i64TurnID, pstBusy->acTurnUID);
    if (DM_TRUE == bf_acp__guard_try_park_draining(pstDisp, pcOriginDev, i64OriginTurnID,
                                                   i64OriginConvID, i64OriginBotID))
      return DM_TRUE;
  }
  if ('\0' == pstBusy->acTurnUID[0])
    bf_acp__guard_ensure_turn_uid(pstBusy);
  if ((DM_TRUE == bIsLocal) &&
      (DM_OK == bf_chat_requeue_busy_dispatch(pstDisp, pstBusy->i64TurnID, pstBusy->acTurnUID,
                                              pstBusy->i64ConvID, pstBusy->acDeviceID)))
    return DM_TRUE;
  BF_DFX_ERROR((&(bf_dfx_ctx_st){"DISPATCH_REJECT_BUSY", 0, pstDisp->i64BotID, pstDisp->i64TurnID,
                                 0, DM_BUSY, 0}),
               "bot_uid=%s active_turn=%lld active_turn_uid=%s turn_uid=%s", pstDisp->acBotUID,
               (long long)pstBusy->i64TurnID, pstBusy->acTurnUID, pstDisp->acTurnUID);
  bf_acp__guard_dispatch_reject(pstDisp, pstBusy, pcOriginDev, i64OriginTurnID, i64OriginConvID,
                                i64OriginBotID, "BOT_BUSY",
                                "[ACP Error] bot busy with active turn");
  return DM_TRUE;
}
