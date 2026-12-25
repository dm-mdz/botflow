/**
 ******************************************************************************
 * @file    bf_biz_cluster_rturn_ctrl.c
 * @brief   跨设备 Bot 轮次控制面：ack-gated 异步取消（cancel_async 5000ms）、
 *          对称插队（steer 带 turn_uid/bot_uid）与对端断线收口（on_peer_lost）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.cluster.rturn"

#include "bf_biz_cluster_rturn_priv.h"

#include <stdio.h>
#include <string.h>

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
  return iRc;
}

int bf_cluster_rturn_cancel(dm_in int64 i64TurnID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  char acTargetDev[BF_CLUSTER_DEV_ID_CAP];
  char acTurnUid[128];
  char acBotUid[64];
  int64 i64Turn = 0;

  (void)pvUser;
  if (DM_FALSE == bf__cl_rturn_resolve_remote_target(
                      i64TurnID, i64BotID, NULL, NULL, DM_TRUE, acTargetDev, sizeof(acTargetDev),
                      &i64Turn, acTurnUid, sizeof(acTurnUid), acBotUid, sizeof(acBotUid)))
  {
    return DM_NOT_FOUND;
  }
  return bf__cl_rturn_send_cancel_rpc(acTargetDev, i64Turn, acTurnUid, acBotUid);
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
  memset(&stCl, 0, sizeof(stCl));
  (void)bf_cluster_status_get(&stCl);
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "origin_device_id", stCl.acLocalDeviceID);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "origin_turn_id", i64Turn);
  if ('\0' != acTurnUid[0])
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "turn_uid", acTurnUid);
  }
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "bot_uid", acBotUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "prompt", (NULL != pcPrompt) ? pcPrompt : "");
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "attachments_json",
                                ((NULL != pcAttachJson) && ('\0' != pcAttachJson[0])) ? pcAttachJson
                                                                                      : "[]");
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
      char acErr[192];
      memset(&g_astOutRTurns[u32I], 0, sizeof(g_astOutRTurns[u32I]));
      (void)snprintf(acErr, sizeof(acErr), "[Remote Device Error] exec device '%s' went offline",
                     stCopy.acTargetDev);
      (void)bf_chat_turn_finish(stCopy.i64TurnID, stCopy.i64ConvID, stCopy.i64BotID, acErr, "{}",
                                "error", NULL, NULL);
      bf__cl_rturn_emit_err_terminal(stCopy.i64ConvID, stCopy.i64BotID, stCopy.i64TurnID,
                                     "PEER_OFFLINE", acErr);
    }
  }
  bf__cl_rturn_keepalive_sync();
}
