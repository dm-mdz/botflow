/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_chat_sess.c
 * @brief   L4 Local RPC 双模式手动会话切换分发器：chat.handoff.trigger(5931)
 *          跨机转发与 chat.session.new。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.chatsess"

#include "bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "svc/sync/bf_svc_sync.h"

#include <stdio.h>
#include <string.h>

#define BF_RPC_HANDOFF_PEER_CLEAN_TMO_MS 12000u
#define BF_RPC_HANDOFF_PEER_RETIRE_TMO_MS 50000u

static void bf__rpc_on_handoff_trigger(dm_in int iRc,
                                       dm_in const bf_chat_handoff_trigger_out_st *pstOut,
                                       dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;

  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstOut))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", pstOut->bOk);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "deferred", pstOut->bDeferred);
  bf__jbuf_kv_str(&stB, DM_TRUE, "mode", pstOut->acMode);
  bf__jbuf_kv_str(&stB, DM_TRUE, "old_sess", pstOut->acOldSess);
  bf__jbuf_kv_str(&stB, DM_TRUE, "new_sess", pstOut->acNewSess);
  bf__jbuf_kv_str(&stB, DM_TRUE, "reason", pstOut->acReason);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "msg_id", pstOut->i64MsgID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "conv_seq", pstOut->i64ConvSeq);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "handoff_seq", pstOut->u32HandoffSeq);
  bf__jbuf_kv_str(&stB, DM_TRUE, "summary", pstOut->acSummary);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static char *bf__rpc_extract_must_read_json(dm_in const dm_json_val_t *pstRoot)
{
  const char *pcRaw = dm_json_str(pstRoot, "/must_read", NULL);
  bf_jbuf_st stArr;
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;

  if ((NULL != pcRaw) && ('\0' != pcRaw[0]))
  {
    size_t uLen = strlen(pcRaw);
    char *pcCopy = (char *)dm_malloc_tag(uLen + 1u, BF_RPC_MEM_TAG);
    if (NULL != pcCopy)
    {
      memcpy(pcCopy, pcRaw, uLen + 1u);
    }
    return pcCopy;
  }
  bf__jbuf_init(&stArr, 128u);
  for (u32I = 0u; u32I < 32u; u32I++)
  {
    char acPtr[32];
    const char *pcItem = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/must_read/%u", (unsigned)u32I);
    pcItem = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcItem)
    {
      break;
    }
    bf__jbuf_append_n(&stArr, (0u == u32Cnt) ? "[" : ",", 1u);
    bf__jbuf_append_jstr(&stArr, pcItem);
    u32Cnt++;
  }
  if (0u == u32Cnt)
  {
    bf__jbuf_fini(&stArr);
    return NULL;
  }
  bf__jbuf_append_n(&stArr, "]", 1u);
  return stArr.pcBuf;
}

static bool_t bf__rpc_sess_is_remote_dev(dm_in const char *pcDev)
{
  return ((NULL != pcDev) && ('\0' != pcDev[0]) && (0 != strcmp(pcDev, "local")) &&
          (0 != strcmp(pcDev, g_stLocalRpc.acLocalDeviceID)))
             ? DM_TRUE
             : DM_FALSE;
}

static int bf__rpc_fwd_handoff_remote(dm_in const char *pcExecDev,
                                      dm_in const bf_chat_handoff_trigger_in_st *pstIn,
                                      dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_rpc_fwd_opt_st stOpt;
  bf_jbuf_st stReq;
  char acBotUid[BF_CHAT_UID_CAP];
  char acConvUid[BF_CHAT_UID_CAP];
  uint32 u32TmoMs = (BF_CHAT_HANDOFF_MODE_CLEAN == pstIn->eMode)
                        ? BF_RPC_HANDOFF_PEER_CLEAN_TMO_MS
                        : BF_RPC_HANDOFF_PEER_RETIRE_TMO_MS;
  int iRc = DM_OK;

  if ((DM_TRUE == pstIn->bForceCancel) && (DM_TRUE == bf_svc_sync_has_authed_peer(pcExecDev)))
  {
    (void)bf_cluster_rturn_cancel(0, pstIn->i64BotID, NULL);
  }

  acBotUid[0] = '\0';
  acConvUid[0] = '\0';
  (void)bf_chat_bot_get_uid_cached(pstIn->i64BotID, acBotUid, sizeof(acBotUid));
  (void)bf_chat_conv_get_uid_cached(pstIn->i64ConvID, acConvUid, sizeof(acConvUid));

  bf__jbuf_init(&stReq, 512u);
  bf__jbuf_append(&stReq, "{");
  bf__jbuf_kv_i64(&stReq, DM_FALSE, "bot_id", pstIn->i64BotID);
  bf__jbuf_kv_i64(&stReq, DM_TRUE, "conv_id", pstIn->i64ConvID);
  if ('\0' != acBotUid[0])
    bf__jbuf_kv_str(&stReq, DM_TRUE, "bot_uid", acBotUid);
  if ('\0' != acConvUid[0])
    bf__jbuf_kv_str(&stReq, DM_TRUE, "conv_uid", acConvUid);
  bf__jbuf_kv_str(&stReq, DM_TRUE, "mode",
                  (BF_CHAT_HANDOFF_MODE_CLEAN == pstIn->eMode)
                      ? "clean"
                      : (((NULL != pstIn->pcModeOpt) && ('\0' != pstIn->pcModeOpt[0]))
                             ? pstIn->pcModeOpt
                             : "handoff"));
  bf__jbuf_kv_bool(&stReq, DM_TRUE, "skip_summary", pstIn->bSkipSummary);
  bf__jbuf_kv_bool(&stReq, DM_TRUE, "clear_redlines", pstIn->bClearRedlines);
  bf__jbuf_kv_bool(&stReq, DM_TRUE, "force_cancel", pstIn->bForceCancel);
  bf__jbuf_kv_bool(&stReq, DM_TRUE, "defer_after_turn", pstIn->bDeferAfterTurn);
  bf__jbuf_kv_bool(&stReq, DM_TRUE, "manual", pstIn->bManual);
  bf__jbuf_kv_bool(&stReq, DM_TRUE, "force_fallback", pstIn->bForceFallback);
  if ((NULL != pstIn->pcReasonOpt) && ('\0' != pstIn->pcReasonOpt[0]))
    bf__jbuf_kv_str(&stReq, DM_TRUE, "reason", pstIn->pcReasonOpt);
  if ((NULL != pstIn->pcSelfSummaryOpt) && ('\0' != pstIn->pcSelfSummaryOpt[0]))
    bf__jbuf_kv_str(&stReq, DM_TRUE, "summary", pstIn->pcSelfSummaryOpt);
  if ((NULL != pstIn->pcHandoffFileOpt) && ('\0' != pstIn->pcHandoffFileOpt[0]))
    bf__jbuf_kv_str(&stReq, DM_TRUE, "handoff_file", pstIn->pcHandoffFileOpt);
  if ((NULL != pstIn->pcStateFileOpt) && ('\0' != pstIn->pcStateFileOpt[0]))
    bf__jbuf_kv_str(&stReq, DM_TRUE, "state_file", pstIn->pcStateFileOpt);
  if ((NULL != pstIn->pcMustReadJsonOpt) && ('\0' != pstIn->pcMustReadJsonOpt[0]))
    bf__jbuf_kv_str(&stReq, DM_TRUE, "must_read", pstIn->pcMustReadJsonOpt);
  if ((NULL != pstIn->pcOldSessOpt) && ('\0' != pstIn->pcOldSessOpt[0]))
    bf__jbuf_kv_str(&stReq, DM_TRUE, "old_sess", pstIn->pcOldSessOpt);
  if ((NULL != pstIn->pcNewSessOpt) && ('\0' != pstIn->pcNewSessOpt[0]))
    bf__jbuf_kv_str(&stReq, DM_TRUE, "new_sess", pstIn->pcNewSessOpt);
  if ((NULL != pstIn->pcBlockerFpOpt) && ('\0' != pstIn->pcBlockerFpOpt[0]))
    bf__jbuf_kv_str(&stReq, DM_TRUE, "blocker_fp", pstIn->pcBlockerFpOpt);
  if ((NULL != pstIn->pcActionIdOpt) && ('\0' != pstIn->pcActionIdOpt[0]))
    bf__jbuf_kv_str(&stReq, DM_TRUE, "client_msg_id", pstIn->pcActionIdOpt);
  if (pstIn->u64BeforeTokens > 0u)
    bf__jbuf_kv_u64(&stReq, DM_TRUE, "before_tokens", pstIn->u64BeforeTokens);
  if (pstIn->u64ContextWindow > 0u)
    bf__jbuf_kv_u64(&stReq, DM_TRUE, "context_window", pstIn->u64ContextWindow);
  bf__jbuf_append(&stReq, "}");

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcTargetDevOpt = pcExecDev;
  stOpt.u32LinkID = BF_RPC_CHAT_HANDOFF_TRIGGER;
  stOpt.pcReqJson = (NULL != stReq.pcBuf) ? stReq.pcBuf : "{}";
  stOpt.uReqLen = stReq.uLen;
  stOpt.u32TimeoutMs = u32TmoMs;
  stOpt.iOfflineErrOpt = BF_CHAT_E_EXEC_OFFLINE;
  stOpt.iAsyncTransportErrOpt = BF_CHAT_E_EXEC_OFFLINE;
  stOpt.pcOfflineMsgOpt = "remote exec device offline";
  stOpt.pcErrMsgOpt = "remote exec device unreachable";
  iRc = bf__rpc_proxy_forward(&stOpt, pfDone, pvUser);
  bf__jbuf_fini(&stReq);
  return iRc;
}

static void bf__rpc_parse_handoff_mode(dm_in const dm_json_val_t *pstRoot,
                                       dm_io bf_chat_handoff_trigger_in_st *pstIn)
{
  const char *pcMode = dm_json_str(pstRoot, "/mode", NULL);
  bool_t bIsClean = ((NULL != pcMode) && (0 == strcmp(pcMode, "clean"))) ? DM_TRUE : DM_FALSE;
  bool_t bIsColdBlind =
      ((NULL != pcMode) && (0 == strcmp(pcMode, "cold_blind"))) ? DM_TRUE : DM_FALSE;

  if (DM_TRUE == bIsClean)
  {
    pstIn->eMode = BF_CHAT_HANDOFF_MODE_CLEAN;
    pstIn->pcModeOpt = "clean";
    pstIn->bSkipSummary = DM_TRUE;
    pstIn->bClearRedlines = dm_json_bool(pstRoot, "/clear_redlines", DM_TRUE);
  }
  else
  {
    pstIn->eMode = BF_CHAT_HANDOFF_MODE_HANDOFF;
    pstIn->pcModeOpt = pcMode;
    pstIn->bSkipSummary = dm_json_bool(pstRoot, "/skip_summary", bIsColdBlind);
    pstIn->bClearRedlines = dm_json_bool(pstRoot, "/clear_redlines", DM_FALSE);
  }
  pstIn->bForceCancel = dm_json_bool(pstRoot, "/force_cancel", DM_FALSE);
  pstIn->bDeferAfterTurn = (DM_TRUE == pstIn->bForceCancel)
                               ? DM_FALSE
                               : dm_json_bool(pstRoot, "/defer_after_turn", DM_TRUE);
}

static int bf__rpc_h_chat_handoff_trigger(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                                          dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = NULL;
  bf_chat_handoff_trigger_in_st stIn;
  char *pcMustReadJson = NULL;
  char acExecDev[BF_CHAT_DEV_CAP];
  int iRc = DM_OK;

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  stIn.i64ConvID = dm_json_int(pstRoot, "/conv_id", 0);
  if (DM_ROLE_PEER == u32Role)
  {
    const char *pcBotUid = dm_json_str(pstRoot, "/bot_uid", NULL);
    const char *pcConvUid = dm_json_str(pstRoot, "/conv_uid", NULL);
    if ((NULL != pcBotUid) && ('\0' != pcBotUid[0]))
    {
      int64 i64Mapped = bf_chat_bot_find_id_by_uid_cached(pcBotUid);
      if (i64Mapped > 0)
        stIn.i64BotID = i64Mapped;
    }
    if ((NULL != pcConvUid) && ('\0' != pcConvUid[0]))
    {
      int64 i64Mapped = bf_chat_conv_find_id_by_uid_cached(pcConvUid);
      if (i64Mapped > 0)
        stIn.i64ConvID = i64Mapped;
    }
  }
  if ((stIn.i64BotID <= 0) || (stIn.i64ConvID <= 0))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "bot_id and conv_id are required");
    return DM_INVALID;
  }
  pcMustReadJson = bf__rpc_extract_must_read_json(pstRoot);
  stIn.pcReasonOpt = dm_json_str(pstRoot, "/reason", "manual");
  stIn.pcSelfSummaryOpt = dm_json_str(pstRoot, "/summary", NULL);
  stIn.pcOldSessOpt = dm_json_str(pstRoot, "/old_sess", NULL);
  stIn.pcNewSessOpt = dm_json_str(pstRoot, "/new_sess", NULL);
  stIn.pcBlockerFpOpt = dm_json_str(pstRoot, "/blocker_fp", NULL);
  stIn.pcHandoffFileOpt = dm_json_str(pstRoot, "/handoff_file", NULL);
  stIn.pcStateFileOpt = dm_json_str(pstRoot, "/state_file", NULL);
  stIn.pcMustReadJsonOpt = pcMustReadJson;
  stIn.pcActionIdOpt = dm_json_str(pstRoot, "/client_msg_id", NULL);
  if ((NULL == stIn.pcActionIdOpt) || ('\0' == stIn.pcActionIdOpt[0]))
  {
    stIn.pcActionIdOpt = dm_json_str(pstRoot, "/action_id", NULL);
  }
  stIn.u64BeforeTokens = dm_json_u64(pstRoot, "/before_tokens", 0u);
  stIn.u64ContextWindow = dm_json_u64(pstRoot, "/context_window", 0u);
  stIn.bManual = dm_json_bool(pstRoot, "/manual", DM_TRUE);
  stIn.bForceFallback = dm_json_bool(pstRoot, "/force_fallback", DM_FALSE);
  bf__rpc_parse_handoff_mode(pstRoot, &stIn);

  if (DM_ROLE_PEER != u32Role)
  {
    acExecDev[0] = '\0';
    if (DM_OK !=
        bf_chat_bot_get_exec_info(stIn.i64BotID, acExecDev, sizeof(acExecDev), NULL, NULL, 0u))
    {
      bf_str_copy(acExecDev, sizeof(acExecDev), dm_json_str(pstRoot, "/exec_device_id", ""));
    }
    if (DM_TRUE == bf__rpc_sess_is_remote_dev(acExecDev))
    {
      iRc = bf__rpc_fwd_handoff_remote(acExecDev, &stIn, pfDone, pvUser);
      if (NULL != pcMustReadJson)
      {
        dm_free_tag(pcMustReadJson);
      }
      return iRc;
    }
  }

  pstW = (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if (NULL == pstW)
  {
    if (NULL != pcMustReadJson)
    {
      dm_free_tag(pcMustReadJson);
    }
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "out of memory");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;
  iRc = bf_chat_handoff_trigger(&stIn, bf__rpc_on_handoff_trigger, pstW);
  if (NULL != pcMustReadJson)
  {
    dm_free_tag(pcMustReadJson);
  }
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
  }
  return iRc;
}

static void bf__rpc_on_session_new_rc(dm_in int iRc, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  if (NULL == pstW)
  {
    return;
  }
  if (DM_OK == iRc)
  {
    bf__rpc_emit_ok(pstW->pfDone, pstW->pvUser);
  }
  else
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, iRc, NULL);
  }
  dm_free_tag(pstW);
}

static void bf__rpc_on_session_new_trigger(dm_in int iRc,
                                           dm_in const bf_chat_handoff_trigger_out_st *pstOut,
                                           dm_io void *pvUser)
{
  (void)pstOut;
  bf__rpc_on_session_new_rc(iRc, pvUser);
}

static int bf__rpc_h_chat_session_new(dm_in const dm_json_val_t *pstRoot,
                                      dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = NULL;
  int64 i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  int64 i64ConvID = dm_json_int(pstRoot, "/conv_id", 0);
  bool_t bWriteHandoff = dm_json_bool(pstRoot, "/write_handoff", DM_FALSE);
  const char *pcActionId = dm_json_str(pstRoot, "/client_msg_id", NULL);
  int iRc = DM_OK;

  if ((NULL == pcActionId) || ('\0' == pcActionId[0]))
  {
    pcActionId = dm_json_str(pstRoot, "/action_id", NULL);
  }
  if (i64BotID <= 0)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "bot_id is required");
    return DM_INVALID;
  }
  pstW = (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if (NULL == pstW)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "out of memory");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;
  if (i64ConvID > 0)
  {
    bf_chat_handoff_trigger_in_st stIn;
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64BotID = i64BotID;
    stIn.i64ConvID = i64ConvID;
    stIn.pcReasonOpt = "session_new";
    stIn.pcActionIdOpt = pcActionId;
    stIn.bManual = DM_TRUE;
    stIn.bForceCancel = dm_json_bool(pstRoot, "/force_cancel", DM_FALSE);
    stIn.bDeferAfterTurn = DM_FALSE;
    if (DM_TRUE == bWriteHandoff)
    {
      stIn.eMode = BF_CHAT_HANDOFF_MODE_HANDOFF;
      stIn.pcModeOpt = "handoff";
      stIn.bSkipSummary = DM_FALSE;
      stIn.bClearRedlines = DM_FALSE;
    }
    else
    {
      stIn.eMode = BF_CHAT_HANDOFF_MODE_CLEAN;
      stIn.pcModeOpt = "clean";
      stIn.bSkipSummary = DM_TRUE;
      stIn.bClearRedlines = DM_TRUE;
    }
    iRc = bf_chat_handoff_trigger(&stIn, bf__rpc_on_session_new_trigger, pstW);
  }
  else if ((NULL != pcActionId) && ('\0' != pcActionId[0]))
  {
    iRc = bf_chat_session_new_ex(i64BotID, 0, bWriteHandoff, pcActionId, bf__rpc_on_session_new_rc,
                                 pstW);
  }
  else
  {
    iRc = bf_chat_session_new(i64BotID, 0, bWriteHandoff, bf__rpc_on_session_new_rc, pstW);
  }
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
  }
  return iRc;
}

int bf__rpc_dispatch_chat_sess(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                               dm_in const char *pcReqJson, dm_in size_t uReqLen,
                               dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iRc = DM_UNSUPPORTED;

  (void)u8Flags;
  pstDoc = bf__rpc_parse_json(pcReqJson, uReqLen, &iErr);
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid json");
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  switch (u32LinkID)
  {
  case BF_RPC_CHAT_HANDOFF_TRIGGER:
    iRc = bf__rpc_h_chat_handoff_trigger(u32Role, pstRoot, pfDone, pvUser);
    break;
  case BF_RPC_CHAT_SESSION_NEW:
    iRc = bf__rpc_h_chat_session_new(pstRoot, pfDone, pvUser);
    break;
  default:
    bf__rpc_emit_err(pfDone, pvUser, DM_LINK_ERR_NOT_FOUND, "chat session rpc not found");
    iRc = DM_LINK_ERR_NOT_FOUND;
    break;
  }

  dm_json_doc_free(pstDoc);
  return iRc;
}
