/**
 ******************************************************************************
 * @file    bf_rpc_proxy_chat.c
 * @brief   BF-638 P0-8 / BF-639-D 独立 Follower->Primary Channel 2 聊天代理
 *          （5910 chat.msg.send & 5913 chat.msg.continue，零依赖 bf_rpc_peer_proxy.c）
 *          与 5911 chat.msg.history turn_uid/fed_turn_uid 序列化。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.chat_proxy"

#include "bf_rpc_proxy_chat.h"
#include "biz/chat/bf_biz_chat_uid.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <string.h>

#define BF_RPC_CHAT_PROXY_TIMEOUT_MS 15000u
#define BF_RPC_CHAT_PROXY_PING_CD_MS 5000u

static bf_dfx_rl_bucket_st s_stChatProxyFailRl;
static uint64 s_u64LastProxyPingMonoMs = 0u;

typedef struct bf__rpc_chat_px_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
  uint32 u32LinkID;
  char acPrimaryDev[BF_CLUSTER_DEV_ID_CAP];
} bf__rpc_chat_px_ctx_st;

static bool_t bf__rpc_chat_px_slice_has(dm_in const char *pcHay, dm_in size_t uHayLen,
                                        dm_in const char *pcNeedle)
{
  size_t uNLen = (NULL != pcNeedle) ? strlen(pcNeedle) : 0u;
  size_t uI = 0u;

  if ((NULL == pcHay) || (0u == uNLen) || (uHayLen < uNLen))
  {
    return DM_FALSE;
  }
  while (uI <= (uHayLen - uNLen))
  {
    const char *pcHit = (const char *)memchr(pcHay + uI, (int)(unsigned char)pcNeedle[0],
                                             (uHayLen - uNLen - uI) + 1u);
    if (NULL == pcHit)
    {
      return DM_FALSE;
    }
    uI = (size_t)(pcHit - pcHay);
    if (0 == memcmp(pcHit, pcNeedle, uNLen))
    {
      return DM_TRUE;
    }
    uI++;
  }
  return DM_FALSE;
}

static void bf__rpc_chat_px_log_fail(dm_in const char *pcPeer, dm_in uint32 u32LinkID,
                                     dm_in int iRc, dm_in const char *pcPhase)
{
  bf_dfx_ctx_st stCtx;

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.pcOp = "CHAT_PROXY_FAIL";
  stCtx.i32Rc = (int32)iRc;
  bf_dfx_log_emit_rl(DM_LOG_LEVEL_WARN, "RPC", __FILE__, __LINE__, &s_stChatProxyFailRl,
                     BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stCtx, "peer=%s link=%u phase=%s",
                     ((NULL != pcPeer) && ('\0' != pcPeer[0])) ? pcPeer : "none",
                     (unsigned)u32LinkID, (NULL != pcPhase) ? pcPhase : "transport");
}

static void bf__rpc_chat_px_maybe_ping(void)
{
  uint64 u64Now = (uint64)bf_now_mono_ms();

  if ((0u == s_u64LastProxyPingMonoMs) || (u64Now < s_u64LastProxyPingMonoMs) ||
      ((u64Now - s_u64LastProxyPingMonoMs) >= BF_RPC_CHAT_PROXY_PING_CD_MS))
  {
    s_u64LastProxyPingMonoMs = u64Now;
    (void)bf_svc_sync_transport_ping_all();
  }
}

static bool_t bf__rpc_chat_is_follower(dm_out char *pcPrimaryOut, dm_in size_t uPrimCap,
                                       dm_out char *pcLocalOut, dm_in size_t uLocCap)
{
  bf_cluster_status_st stCl;

  pcPrimaryOut[0] = '\0';
  pcLocalOut[0] = '\0';
  memset(&stCl, 0, sizeof(stCl));
  if (DM_OK != bf_cluster_status_get(&stCl))
  {
    return DM_FALSE;
  }
  bf_str_copy(pcLocalOut, uLocCap, stCl.acLocalDeviceID);
  if ((BF_CROLE_STANDALONE == stCl.eRole) || (BF_CROLE_PRIMARY == stCl.eRole))
  {
    return DM_FALSE;
  }
  if (('\0' != stCl.acPrimaryDeviceID[0]) &&
      (0 != strcmp(stCl.acPrimaryDeviceID, stCl.acLocalDeviceID)))
  {
    bf_str_copy(pcPrimaryOut, uPrimCap, stCl.acPrimaryDeviceID);
  }
  return DM_TRUE;
}

static void bf__rpc_chat_px_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                                 dm_io void *pvUser)
{
  bf__rpc_chat_px_ctx_st *pstC = (bf__rpc_chat_px_ctx_st *)pvUser;

  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK == iRc) && (NULL != pcRespJson) && (uRespLen > 0u))
  {
    if (NULL != pstC->pfDone)
    {
      pstC->pfDone(DM_OK, pcRespJson, uRespLen, pstC->pvUser);
    }
  }
  else if ((DM_OK != iRc) && (NULL != pcRespJson) && (uRespLen > 0u) && ('{' == pcRespJson[0]) &&
           (DM_FALSE == bf__rpc_chat_px_slice_has(pcRespJson, uRespLen, "target device offline")))
  {
    bf__rpc_chat_px_log_fail(pstC->acPrimaryDev, pstC->u32LinkID, iRc, "biz_err");
    if (NULL != pstC->pfDone)
    {
      pstC->pfDone(iRc, pcRespJson, uRespLen, pstC->pvUser);
    }
  }
  else
  {
    bf__rpc_chat_px_log_fail(pstC->acPrimaryDev, pstC->u32LinkID, iRc, "transport");
    bf__rpc_chat_px_maybe_ping();
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, BF_CLUSTER_E_DEVICE_OFFLINE,
                     "primary unreachable");
  }
  dm_free_tag(pstC);
}

static size_t bf__rpc_chat_skip_ws(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos)
{
  while ((uPos < uLen) &&
         ((' ' == pcS[uPos]) || ('\t' == pcS[uPos]) || ('\r' == pcS[uPos]) || ('\n' == pcS[uPos])))
  {
    uPos++;
  }
  return uPos;
}

static bool_t bf__rpc_chat_scan_str(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos,
                                    dm_out size_t *puEndOut)
{
  size_t uI = uPos;
  if ((uI >= uLen) || ('"' != pcS[uI]))
  {
    return DM_FALSE;
  }
  uI++;
  while (uI < uLen)
  {
    if ('\\' == pcS[uI])
    {
      uI += 2u;
      continue;
    }
    if ('"' == pcS[uI])
    {
      *puEndOut = uI + 1u;
      return DM_TRUE;
    }
    uI++;
  }
  return DM_FALSE;
}

static bool_t bf__rpc_chat_scan_val(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos,
                                    dm_out size_t *puEndOut)
{
  size_t uI = bf__rpc_chat_skip_ws(pcS, uLen, uPos);
  int iDepth = 0;

  if (uI >= uLen)
  {
    return DM_FALSE;
  }
  if ('"' == pcS[uI])
  {
    return bf__rpc_chat_scan_str(pcS, uLen, uI, puEndOut);
  }
  if (('{' == pcS[uI]) || ('[' == pcS[uI]))
  {
    while (uI < uLen)
    {
      if ('"' == pcS[uI])
      {
        if (DM_FALSE == bf__rpc_chat_scan_str(pcS, uLen, uI, &uI))
        {
          return DM_FALSE;
        }
        continue;
      }
      if (('{' == pcS[uI]) || ('[' == pcS[uI]))
      {
        iDepth++;
      }
      else if (('}' == pcS[uI]) || (']' == pcS[uI]))
      {
        iDepth--;
        if (0 == iDepth)
        {
          *puEndOut = uI + 1u;
          return DM_TRUE;
        }
      }
      uI++;
    }
    return DM_FALSE;
  }
  while ((uI < uLen) && (',' != pcS[uI]) && ('}' != pcS[uI]) && (']' != pcS[uI]) &&
         (' ' != pcS[uI]) && ('\t' != pcS[uI]) && ('\r' != pcS[uI]) && ('\n' != pcS[uI]))
  {
    uI++;
  }
  if (uI == uPos)
  {
    return DM_FALSE;
  }
  *puEndOut = uI;
  return DM_TRUE;
}

typedef struct bf__rpc_chat_uid_patch
{
  const char *pcConvUid;
  const char *pcBotUid;
  const char *pcSenderBotUid;
  const char *pcReplyMsgUid;
  const char *pcMsgUid;
  const char *pcOriginDev;
  int64 i64TargetTurnStartedMs;
  bool_t bDropId;
  bool_t bDropTargetStartedMs;
} bf__rpc_chat_uid_patch_st;

static bool_t bf__rpc_chat_key_eq(dm_in const char *pcKey, dm_in size_t uKeyLen,
                                  dm_in const char *pcName)
{
  size_t uNameLen = strlen(pcName);
  return ((uKeyLen == uNameLen) && (0 == memcmp(pcKey, pcName, uNameLen))) ? DM_TRUE : DM_FALSE;
}

static bool_t bf__rpc_chat_should_drop_key(dm_in const char *pcKey, dm_in size_t uKeyLen,
                                           dm_in const bf__rpc_chat_uid_patch_st *pstPatch)
{
  if ((DM_TRUE == pstPatch->bDropId) && (DM_TRUE == bf__rpc_chat_key_eq(pcKey, uKeyLen, "id")))
  {
    return DM_TRUE;
  }
  if ((DM_TRUE == bf__rpc_chat_key_eq(pcKey, uKeyLen, "conv_id")) ||
      (DM_TRUE == bf__rpc_chat_key_eq(pcKey, uKeyLen, "bot_id")) ||
      (DM_TRUE == bf__rpc_chat_key_eq(pcKey, uKeyLen, "sender_bot_id")) ||
      (DM_TRUE == bf__rpc_chat_key_eq(pcKey, uKeyLen, "reply_to_msg_id")) ||
      (DM_TRUE == bf__rpc_chat_key_eq(pcKey, uKeyLen, "reply_to")))
  {
    return DM_TRUE;
  }
  if ((NULL != pstPatch->pcConvUid) && ('\0' != pstPatch->pcConvUid[0]) &&
      (DM_TRUE == bf__rpc_chat_key_eq(pcKey, uKeyLen, "conv_uid")))
  {
    return DM_TRUE;
  }
  if ((NULL != pstPatch->pcBotUid) && ('\0' != pstPatch->pcBotUid[0]) &&
      (DM_TRUE == bf__rpc_chat_key_eq(pcKey, uKeyLen, "bot_uid")))
  {
    return DM_TRUE;
  }
  if ((NULL != pstPatch->pcSenderBotUid) && ('\0' != pstPatch->pcSenderBotUid[0]) &&
      (DM_TRUE == bf__rpc_chat_key_eq(pcKey, uKeyLen, "sender_bot_uid")))
  {
    return DM_TRUE;
  }
  if ((NULL != pstPatch->pcReplyMsgUid) && ('\0' != pstPatch->pcReplyMsgUid[0]) &&
      (DM_TRUE == bf__rpc_chat_key_eq(pcKey, uKeyLen, "reply_to_msg_uid")))
  {
    return DM_TRUE;
  }
  if ((NULL != pstPatch->pcMsgUid) && ('\0' != pstPatch->pcMsgUid[0]) &&
      ((DM_TRUE == bf__rpc_chat_key_eq(pcKey, uKeyLen, "msg_id")) ||
       (DM_TRUE == bf__rpc_chat_key_eq(pcKey, uKeyLen, "msg_uid"))))
  {
    return DM_TRUE;
  }
  if ((NULL != pstPatch->pcOriginDev) && ('\0' != pstPatch->pcOriginDev[0]) &&
      (DM_TRUE == bf__rpc_chat_key_eq(pcKey, uKeyLen, "origin_device_id")))
  {
    return DM_TRUE;
  }
  if (((DM_TRUE == pstPatch->bDropTargetStartedMs) || (pstPatch->i64TargetTurnStartedMs > 0)) &&
      (DM_TRUE == bf__rpc_chat_key_eq(pcKey, uKeyLen, "target_turn_started_ms")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf__rpc_chat_rewrite_proxy_json(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                              dm_in const bf__rpc_chat_uid_patch_st *pstPatch,
                                              dm_io bf_jbuf_st *pstOut)
{
  size_t uP = bf__rpc_chat_skip_ws(pcReqJson, uReqLen, 0u);
  bool_t bComma = DM_FALSE;

  if ((uP >= uReqLen) || ('{' != pcReqJson[uP]))
  {
    return DM_FALSE;
  }
  bf__jbuf_init(pstOut, uReqLen + 256u);
  bf__jbuf_append(pstOut, "{");
  uP = bf__rpc_chat_skip_ws(pcReqJson, uReqLen, uP + 1u);
  while ((uP < uReqLen) && ('}' != pcReqJson[uP]))
  {
    size_t uKeyEnd = 0u;
    size_t uValStart = 0u;
    size_t uValEnd = 0u;
    const char *pcKey = NULL;
    size_t uKeyLen = 0u;

    if (DM_FALSE == bf__rpc_chat_scan_str(pcReqJson, uReqLen, uP, &uKeyEnd))
    {
      bf__jbuf_fini(pstOut);
      return DM_FALSE;
    }
    pcKey = pcReqJson + uP + 1u;
    uKeyLen = (uKeyEnd - uP) - 2u;
    uP = bf__rpc_chat_skip_ws(pcReqJson, uReqLen, uKeyEnd);
    if ((uP >= uReqLen) || (':' != pcReqJson[uP]))
    {
      bf__jbuf_fini(pstOut);
      return DM_FALSE;
    }
    uValStart = bf__rpc_chat_skip_ws(pcReqJson, uReqLen, uP + 1u);
    if (DM_FALSE == bf__rpc_chat_scan_val(pcReqJson, uReqLen, uValStart, &uValEnd))
    {
      bf__jbuf_fini(pstOut);
      return DM_FALSE;
    }
    if (DM_FALSE == bf__rpc_chat_should_drop_key(pcKey, uKeyLen, pstPatch))
    {
      if (DM_TRUE == bComma)
      {
        bf__jbuf_append_n(pstOut, ",", 1u);
      }
      bf__jbuf_append_n(pstOut, pcReqJson + (uKeyEnd - uKeyLen - 2u), uKeyLen + 2u);
      bf__jbuf_append_n(pstOut, ":", 1u);
      bf__jbuf_append_n(pstOut, pcReqJson + uValStart, uValEnd - uValStart);
      bComma = DM_TRUE;
    }
    uP = bf__rpc_chat_skip_ws(pcReqJson, uReqLen, uValEnd);
    if ((uP < uReqLen) && (',' == pcReqJson[uP]))
    {
      uP = bf__rpc_chat_skip_ws(pcReqJson, uReqLen, uP + 1u);
    }
  }
  if ((uP >= uReqLen) || ('}' != pcReqJson[uP]))
  {
    bf__jbuf_fini(pstOut);
    return DM_FALSE;
  }
  if ((NULL != pstPatch->pcConvUid) && ('\0' != pstPatch->pcConvUid[0]))
  {
    bf__jbuf_kv_str(pstOut, bComma, "conv_uid", pstPatch->pcConvUid);
    bComma = DM_TRUE;
  }
  if ((NULL != pstPatch->pcBotUid) && ('\0' != pstPatch->pcBotUid[0]))
  {
    bf__jbuf_kv_str(pstOut, bComma, "bot_uid", pstPatch->pcBotUid);
    bComma = DM_TRUE;
  }
  if ((NULL != pstPatch->pcSenderBotUid) && ('\0' != pstPatch->pcSenderBotUid[0]))
  {
    bf__jbuf_kv_str(pstOut, bComma, "sender_bot_uid", pstPatch->pcSenderBotUid);
    bComma = DM_TRUE;
  }
  if ((NULL != pstPatch->pcReplyMsgUid) && ('\0' != pstPatch->pcReplyMsgUid[0]))
  {
    bf__jbuf_kv_str(pstOut, bComma, "reply_to_msg_uid", pstPatch->pcReplyMsgUid);
    bComma = DM_TRUE;
  }
  if ((NULL != pstPatch->pcMsgUid) && ('\0' != pstPatch->pcMsgUid[0]))
  {
    bf__jbuf_kv_str(pstOut, bComma, "msg_uid", pstPatch->pcMsgUid);
    bComma = DM_TRUE;
  }
  if ((NULL != pstPatch->pcOriginDev) && ('\0' != pstPatch->pcOriginDev[0]))
  {
    bf__jbuf_kv_str(pstOut, bComma, "origin_device_id", pstPatch->pcOriginDev);
    bComma = DM_TRUE;
  }
  if (pstPatch->i64TargetTurnStartedMs > 0)
  {
    bf__jbuf_kv_i64(pstOut, bComma, "target_turn_started_ms", pstPatch->i64TargetTurnStartedMs);
  }
  bf__jbuf_append(pstOut, "}");
  if ((DM_TRUE == pstOut->bOom) || (NULL == pstOut->pcBuf) || (0u == pstOut->uLen))
  {
    bf__jbuf_fini(pstOut);
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t bf__rpc_chat_forward_to_primary(dm_in uint32 u32LinkID, dm_in const char *pcPrimary,
                                              dm_in const char *pcFwdJson, dm_in size_t uFwdLen,
                                              dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                              dm_out int *piRcOut)
{
  bf__rpc_chat_px_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  if ((NULL == pcPrimary) || ('\0' == pcPrimary[0]))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_CLUSTER_E_DEVICE_OFFLINE, "primary offline");
    *piRcOut = BF_CLUSTER_E_DEVICE_OFFLINE;
    return DM_TRUE;
  }
  pstC = (bf__rpc_chat_px_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    *piRcOut = DM_ALLOC;
    return DM_TRUE;
  }
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;
  pstC->u32LinkID = u32LinkID;
  bf_str_copy(pstC->acPrimaryDev, sizeof(pstC->acPrimaryDev), pcPrimary);
  iRc = bf_svc_sync_rpc_call_primary(u32LinkID, 0u, pcFwdJson, uFwdLen,
                                     BF_RPC_CHAT_PROXY_TIMEOUT_MS, bf__rpc_chat_px_done, pstC);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstC);
    if (DM_UNSUPPORTED == iRc)
    {
      *piRcOut = DM_OK;
      return DM_FALSE;
    }
    if ((DM_BUSY == iRc) || (DM_ALLOC == iRc))
    {
      bf__rpc_chat_px_log_fail(pcPrimary, u32LinkID, iRc, "sync_busy");
      bf__rpc_emit_err(pfDone, pvUser, iRc, (DM_BUSY == iRc) ? "sync rpc queue busy" : "oom");
      *piRcOut = iRc;
      return DM_TRUE;
    }
    bf__rpc_chat_px_log_fail(pcPrimary, u32LinkID, iRc, "sync_send");
    bf__rpc_chat_px_maybe_ping();
    bf__rpc_emit_err(pfDone, pvUser, BF_CLUSTER_E_DEVICE_OFFLINE, "primary unreachable");
    *piRcOut = BF_CLUSTER_E_DEVICE_OFFLINE;
    return DM_TRUE;
  }
  *piRcOut = DM_OK;
  return DM_TRUE;
}

typedef struct bf__rpc_chat_reply_wait
{
  char acPrimary[BF_CLUSTER_DEV_ID_CAP];
  char acConvUid[BF_CHAT_UID_CAP];
  char acBotUid[BF_CHAT_UID_CAP];
  char acSenderBotUid[BF_CHAT_UID_CAP];
  char acOriginDev[BF_CLUSTER_DEV_ID_CAP];
  char *pcReqJson;
  size_t uReqLen;
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__rpc_chat_reply_wait_st;

static void bf__rpc_chat_on_reply_uid_done(dm_in int iRc, dm_in int64 i64ID,
                                           dm_in const char *pcUid, dm_io void *pvUser)
{
  bf__rpc_chat_reply_wait_st *pstW = (bf__rpc_chat_reply_wait_st *)pvUser;
  bf__rpc_chat_uid_patch_st stPatch;
  bf_jbuf_st stFwd;
  int iFwdRc = DM_OK;

  (void)i64ID;
  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pcUid) || ('\0' == pcUid[0]))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, DM_NOT_FOUND, "reply_to_msg_uid not found");
    dm_free_tag(pstW->pcReqJson);
    dm_free_tag(pstW);
    return;
  }
  memset(&stPatch, 0, sizeof(stPatch));
  stPatch.pcConvUid = pstW->acConvUid;
  stPatch.pcBotUid = pstW->acBotUid;
  stPatch.pcSenderBotUid = pstW->acSenderBotUid;
  stPatch.pcReplyMsgUid = pcUid;
  stPatch.pcOriginDev = pstW->acOriginDev;
  memset(&stFwd, 0, sizeof(stFwd));
  if (DM_FALSE == bf__rpc_chat_rewrite_proxy_json(pstW->pcReqJson, pstW->uReqLen, &stPatch, &stFwd))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, DM_INVALID, "invalid json");
  }
  else
  {
    if (DM_FALSE == bf__rpc_chat_forward_to_primary(BF_RPC_CHAT_MSG_SEND, pstW->acPrimary,
                                                    stFwd.pcBuf, stFwd.uLen, pstW->pfDone,
                                                    pstW->pvUser, &iFwdRc))
    {
      bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, BF_CLUSTER_E_STALE_EPOCH,
                       "cluster role changed during chat forward; retry");
    }
    bf__jbuf_fini(&stFwd);
  }
  dm_free_tag(pstW->pcReqJson);
  dm_free_tag(pstW);
}

static bool_t bf__rpc_chat_resolve_send_uids(dm_in const dm_json_val_t *pstRoot,
                                             dm_out char *pcConvUid, dm_in size_t uConvCap,
                                             dm_out char *pcBotUid, dm_in size_t uBotCap,
                                             dm_out char *pcSenderUid, dm_in size_t uSenderCap,
                                             dm_out char *pcReplyUid, dm_in size_t uReplyCap,
                                             dm_out int64 *pi64ReplyIDOut)
{
  const char *pcReqConvUid = dm_json_str(pstRoot, "/conv_uid", "");
  const char *pcReqBotUid = dm_json_str(pstRoot, "/bot_uid", "");
  const char *pcReqSenderUid = dm_json_str(pstRoot, "/sender_bot_uid", "");
  const char *pcReqReplyUid = dm_json_str(pstRoot, "/reply_to_msg_uid", "");
  int64 i64ConvID = dm_json_int(pstRoot, "/conv_id", 0);
  int64 i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  int64 i64SenderBotID = dm_json_int(pstRoot, "/sender_bot_id", 0);
  int64 i64ReplyID = dm_json_int(pstRoot, "/reply_to_msg_id", dm_json_int(pstRoot, "/reply_to", 0));

  bf_str_copy(pcConvUid, uConvCap, pcReqConvUid);
  bf_str_copy(pcBotUid, uBotCap, pcReqBotUid);
  bf_str_copy(pcSenderUid, uSenderCap, pcReqSenderUid);
  bf_str_copy(pcReplyUid, uReplyCap, pcReqReplyUid);
  *pi64ReplyIDOut = ('\0' == pcReplyUid[0]) ? i64ReplyID : 0;

  if (('\0' == pcConvUid[0]) && (i64ConvID > 0) &&
      (DM_OK != bf_chat_conv_get_uid_cached(i64ConvID, pcConvUid, uConvCap)))
  {
    return DM_FALSE;
  }
  if (('\0' == pcBotUid[0]) && (i64BotID > 0) &&
      (DM_OK != bf_chat_bot_get_uid_cached(i64BotID, pcBotUid, uBotCap)))
  {
    return DM_FALSE;
  }
  if (('\0' == pcSenderUid[0]) && (i64SenderBotID > 0) &&
      (DM_OK != bf_chat_bot_get_uid_cached(i64SenderBotID, pcSenderUid, uSenderCap)))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

bool_t bf__rpc_try_proxy_chat_msg_send(dm_in uint32 u32Role, dm_in const char *pcReqJson,
                                       dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                       dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                       dm_out int *piRcOut)
{
  char acPrimary[BF_CLUSTER_DEV_ID_CAP] = "";
  char acLocal[BF_CLUSTER_DEV_ID_CAP] = "";
  char acConvUid[BF_CHAT_UID_CAP] = "";
  char acBotUid[BF_CHAT_UID_CAP] = "";
  char acSenderBotUid[BF_CHAT_UID_CAP] = "";
  char acReplyUid[BF_CHAT_UID_CAP] = "";
  const char *pcReqOriginDev = NULL;
  const char *pcEffOriginDev = NULL;
  int64 i64ReplyID = 0;
  bf__rpc_chat_uid_patch_st stPatch;
  bf_jbuf_st stFwd;

  *piRcOut = DM_OK;
  if ((0u != (u32Role & DM_ROLE_PEER)) ||
      (DM_FALSE ==
       bf__rpc_chat_is_follower(acPrimary, sizeof(acPrimary), acLocal, sizeof(acLocal))))
  {
    return DM_FALSE;
  }
  if (DM_FALSE == bf__rpc_chat_resolve_send_uids(pstRoot, acConvUid, sizeof(acConvUid), acBotUid,
                                                 sizeof(acBotUid), acSenderBotUid,
                                                 sizeof(acSenderBotUid), acReplyUid,
                                                 sizeof(acReplyUid), &i64ReplyID))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_NOT_FOUND, "chat uid not found");
    *piRcOut = DM_NOT_FOUND;
    return DM_TRUE;
  }
  pcReqOriginDev = dm_json_str(pstRoot, "/origin_device_id", "");
  pcEffOriginDev =
      ('\0' != pcReqOriginDev[0]) ? pcReqOriginDev : (('\0' != acLocal[0]) ? acLocal : NULL);

  if (i64ReplyID > 0)
  {
    bf__rpc_chat_reply_wait_st *pstW =
        (bf__rpc_chat_reply_wait_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
    int iSubRc = DM_OK;
    if (NULL == pstW)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      *piRcOut = DM_ALLOC;
      return DM_TRUE;
    }
    pstW->pcReqJson = (char *)dm_malloc_tag(uReqLen + 1u, BF_RPC_MEM_TAG);
    if (NULL == pstW->pcReqJson)
    {
      dm_free_tag(pstW);
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      *piRcOut = DM_ALLOC;
      return DM_TRUE;
    }
    memcpy(pstW->pcReqJson, pcReqJson, uReqLen);
    pstW->pcReqJson[uReqLen] = '\0';
    pstW->uReqLen = uReqLen;
    bf_str_copy(pstW->acPrimary, sizeof(pstW->acPrimary), acPrimary);
    bf_str_copy(pstW->acConvUid, sizeof(pstW->acConvUid), acConvUid);
    bf_str_copy(pstW->acBotUid, sizeof(pstW->acBotUid), acBotUid);
    bf_str_copy(pstW->acSenderBotUid, sizeof(pstW->acSenderBotUid), acSenderBotUid);
    if (NULL != pcEffOriginDev)
    {
      bf_str_copy(pstW->acOriginDev, sizeof(pstW->acOriginDev), pcEffOriginDev);
    }
    pstW->pfDone = pfDone;
    pstW->pvUser = pvUser;
    iSubRc = bf_chat_msg_get_uid_async(i64ReplyID, bf__rpc_chat_on_reply_uid_done, pstW);
    if (DM_OK != iSubRc)
    {
      dm_free_tag(pstW->pcReqJson);
      dm_free_tag(pstW);
      bf__rpc_emit_err(pfDone, pvUser, iSubRc, "reply_to_msg_uid lookup failed");
    }
    *piRcOut = iSubRc;
    return DM_TRUE;
  }

  memset(&stPatch, 0, sizeof(stPatch));
  stPatch.pcConvUid = acConvUid;
  stPatch.pcBotUid = acBotUid;
  stPatch.pcSenderBotUid = acSenderBotUid;
  stPatch.pcReplyMsgUid = acReplyUid;
  stPatch.pcOriginDev = pcEffOriginDev;
  memset(&stFwd, 0, sizeof(stFwd));
  if (DM_FALSE == bf__rpc_chat_rewrite_proxy_json(pcReqJson, uReqLen, &stPatch, &stFwd))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "invalid json");
    *piRcOut = DM_INVALID;
    return DM_TRUE;
  }
  {
    bool_t bHandled = bf__rpc_chat_forward_to_primary(BF_RPC_CHAT_MSG_SEND, acPrimary, stFwd.pcBuf,
                                                      stFwd.uLen, pfDone, pvUser, piRcOut);
    bf__jbuf_fini(&stFwd);
    return bHandled;
  }
}

static bool_t bf__rpc_chat_is_canonical_turn_uid(dm_in const char *pcUid)
{
  const char *pcC1 = NULL;
  const char *pcC2 = NULL;
  const char *pcC3 = NULL;

  if ((NULL == pcUid) || ('\0' == pcUid[0]))
  {
    return DM_FALSE;
  }
  pcC1 = strchr(pcUid, ':');
  if ((NULL == pcC1) || (pcC1 == pcUid))
  {
    return DM_FALSE;
  }
  pcC2 = strchr(pcC1 + 1, ':');
  if ((NULL == pcC2) || (pcC2 == pcC1 + 1))
  {
    return DM_FALSE;
  }
  pcC3 = strchr(pcC2 + 1, ':');
  if ((NULL == pcC3) || (pcC3 == pcC2 + 1) || (36u != strlen(pcC3 + 1)))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

typedef struct bf__rpc_continue_wait
{
  char acPrimary[BF_CLUSTER_DEV_ID_CAP];
  char acConvUid[BF_CHAT_UID_CAP];
  char acBotUid[BF_CHAT_UID_CAP];
  char acOriginDev[BF_CLUSTER_DEV_ID_CAP];
  char *pcReqJson;
  size_t uReqLen;
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__rpc_continue_wait_st;

static void bf__rpc_chat_on_continue_ts_done(dm_in int iRc, dm_in int64 i64StartedMs,
                                             dm_in const char *pcUnused, dm_io void *pvUser)
{
  bf__rpc_continue_wait_st *pstW = (bf__rpc_continue_wait_st *)pvUser;
  bf__rpc_chat_uid_patch_st stPatch;
  bf_jbuf_st stFwd;
  int iFwdRc = DM_OK;

  (void)pcUnused;
  if (NULL == pstW)
  {
    return;
  }
  memset(&stPatch, 0, sizeof(stPatch));
  stPatch.pcConvUid = pstW->acConvUid;
  stPatch.pcBotUid = pstW->acBotUid;
  stPatch.pcOriginDev = ('\0' != pstW->acOriginDev[0]) ? pstW->acOriginDev : NULL;
  stPatch.bDropTargetStartedMs = DM_TRUE;
  if ((DM_OK == iRc) && (i64StartedMs > 0))
  {
    stPatch.i64TargetTurnStartedMs = i64StartedMs;
  }
  memset(&stFwd, 0, sizeof(stFwd));
  if (DM_FALSE == bf__rpc_chat_rewrite_proxy_json(pstW->pcReqJson, pstW->uReqLen, &stPatch, &stFwd))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, DM_INVALID, "invalid json");
  }
  else
  {
    if (DM_FALSE == bf__rpc_chat_forward_to_primary(BF_RPC_CHAT_MSG_CONTINUE, pstW->acPrimary,
                                                    stFwd.pcBuf, stFwd.uLen, pstW->pfDone,
                                                    pstW->pvUser, &iFwdRc))
    {
      bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, BF_CLUSTER_E_STALE_EPOCH,
                       "cluster role changed during chat forward; retry");
    }
    bf__jbuf_fini(&stFwd);
  }
  dm_free_tag(pstW->pcReqJson);
  dm_free_tag(pstW);
}

bool_t bf__rpc_try_proxy_chat_continue(dm_in uint32 u32Role, dm_in const char *pcReqJson,
                                       dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                       dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                       dm_out int *piRcOut)
{
  char acPrimary[BF_CLUSTER_DEV_ID_CAP] = "";
  char acLocal[BF_CLUSTER_DEV_ID_CAP] = "";
  char acConvUid[BF_CHAT_UID_CAP] = "";
  char acBotUid[BF_CHAT_UID_CAP] = "";
  const char *pcReqConvUid = NULL;
  const char *pcReqBotUid = NULL;
  const char *pcReqOriginDev = NULL;
  const char *pcTargetTurnUid = NULL;
  const char *pcEffOriginDev = NULL;
  int64 i64ConvID = 0;
  int64 i64BotID = 0;
  int64 i64LookupCid = 0;
  bf__rpc_chat_uid_patch_st stPatch;
  bf_jbuf_st stFwd;

  *piRcOut = DM_OK;
  if ((0u != (u32Role & DM_ROLE_PEER)) ||
      (DM_FALSE ==
       bf__rpc_chat_is_follower(acPrimary, sizeof(acPrimary), acLocal, sizeof(acLocal))))
  {
    return DM_FALSE;
  }
  pcReqConvUid = dm_json_str(pstRoot, "/conv_uid", "");
  pcReqBotUid = dm_json_str(pstRoot, "/bot_uid", "");
  pcReqOriginDev = dm_json_str(pstRoot, "/origin_device_id", "");
  pcTargetTurnUid = dm_json_str(pstRoot, "/target_turn_uid", "");
  i64ConvID = dm_json_int(pstRoot, "/conv_id", 0);
  i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  bf_str_copy(acConvUid, sizeof(acConvUid), pcReqConvUid);
  bf_str_copy(acBotUid, sizeof(acBotUid), pcReqBotUid);
  if (('\0' == acConvUid[0]) && (i64ConvID > 0) &&
      (DM_OK != bf_chat_conv_get_uid_cached(i64ConvID, acConvUid, sizeof(acConvUid))))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_NOT_FOUND, "conv_uid not found");
    *piRcOut = DM_NOT_FOUND;
    return DM_TRUE;
  }
  if (('\0' == acBotUid[0]) && (i64BotID > 0) &&
      (DM_OK != bf_chat_bot_get_uid_cached(i64BotID, acBotUid, sizeof(acBotUid))))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_NOT_FOUND, "bot_uid not found");
    *piRcOut = DM_NOT_FOUND;
    return DM_TRUE;
  }
  pcEffOriginDev =
      ('\0' != pcReqOriginDev[0]) ? pcReqOriginDev : (('\0' != acLocal[0]) ? acLocal : NULL);
  i64LookupCid = (i64ConvID > 0) ? i64ConvID : bf_chat_conv_find_id_by_uid_cached(acConvUid);
  if ((DM_TRUE == bf__rpc_chat_is_canonical_turn_uid(pcTargetTurnUid)) && (i64LookupCid > 0))
  {
    bf__rpc_continue_wait_st *pstW =
        (bf__rpc_continue_wait_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
    if (NULL != pstW)
    {
      pstW->pcReqJson = (char *)dm_malloc_tag(uReqLen + 1u, BF_RPC_MEM_TAG);
      if (NULL != pstW->pcReqJson)
      {
        memcpy(pstW->pcReqJson, pcReqJson, uReqLen);
        pstW->pcReqJson[uReqLen] = '\0';
        pstW->uReqLen = uReqLen;
        bf_str_copy(pstW->acPrimary, sizeof(pstW->acPrimary), acPrimary);
        bf_str_copy(pstW->acConvUid, sizeof(pstW->acConvUid), acConvUid);
        bf_str_copy(pstW->acBotUid, sizeof(pstW->acBotUid), acBotUid);
        if (NULL != pcEffOriginDev)
        {
          bf_str_copy(pstW->acOriginDev, sizeof(pstW->acOriginDev), pcEffOriginDev);
        }
        pstW->pfDone = pfDone;
        pstW->pvUser = pvUser;
        if (DM_OK == bf_chat_turn_get_started_ms_async(i64LookupCid, pcTargetTurnUid,
                                                       bf__rpc_chat_on_continue_ts_done, pstW))
        {
          *piRcOut = DM_OK;
          return DM_TRUE;
        }
        dm_free_tag(pstW->pcReqJson);
      }
      dm_free_tag(pstW);
    }
  }
  memset(&stPatch, 0, sizeof(stPatch));
  stPatch.pcConvUid = acConvUid;
  stPatch.pcBotUid = acBotUid;
  stPatch.pcOriginDev = pcEffOriginDev;
  stPatch.bDropTargetStartedMs = DM_TRUE;
  memset(&stFwd, 0, sizeof(stFwd));
  if (DM_FALSE == bf__rpc_chat_rewrite_proxy_json(pcReqJson, uReqLen, &stPatch, &stFwd))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "invalid json");
    *piRcOut = DM_INVALID;
    return DM_TRUE;
  }
  {
    bool_t bHandled = bf__rpc_chat_forward_to_primary(
        BF_RPC_CHAT_MSG_CONTINUE, acPrimary, stFwd.pcBuf, stFwd.uLen, pfDone, pvUser, piRcOut);
    bf__jbuf_fini(&stFwd);
    return bHandled;
  }
}

typedef struct bf__rpc_promote_wait
{
  char acPrimary[BF_CLUSTER_DEV_ID_CAP];
  char acConvUid[BF_CHAT_UID_CAP];
  char *pcReqJson;
  size_t uReqLen;
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__rpc_promote_wait_st;

static void bf__rpc_chat_on_promote_uid_done(dm_in int iRc, dm_in int64 i64ID,
                                             dm_in const char *pcUid, dm_io void *pvUser)
{
  bf__rpc_promote_wait_st *pstW = (bf__rpc_promote_wait_st *)pvUser;
  bf__rpc_chat_uid_patch_st stPatch;
  bf_jbuf_st stFwd;
  int iFwdRc = DM_OK;

  (void)i64ID;
  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pcUid) || ('\0' == pcUid[0]))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, DM_NOT_FOUND, "msg_uid not found");
  }
  else
  {
    memset(&stPatch, 0, sizeof(stPatch));
    stPatch.pcConvUid = pstW->acConvUid;
    stPatch.pcMsgUid = pcUid;
    memset(&stFwd, 0, sizeof(stFwd));
    if (DM_FALSE ==
        bf__rpc_chat_rewrite_proxy_json(pstW->pcReqJson, pstW->uReqLen, &stPatch, &stFwd))
    {
      bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, DM_INVALID, "invalid json");
    }
    else
    {
      if (DM_FALSE == bf__rpc_chat_forward_to_primary(BF_RPC_CHAT_MSG_PROMOTE, pstW->acPrimary,
                                                      stFwd.pcBuf, stFwd.uLen, pstW->pfDone,
                                                      pstW->pvUser, &iFwdRc))
      {
        bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, BF_CLUSTER_E_STALE_EPOCH,
                         "cluster role changed during chat forward; retry");
      }
      bf__jbuf_fini(&stFwd);
    }
  }
  dm_free_tag(pstW->pcReqJson);
  dm_free_tag(pstW);
}

bool_t bf__rpc_try_proxy_chat_promote(dm_in uint32 u32Role, dm_in const char *pcReqJson,
                                      dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                      dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                      dm_out int *piRcOut)
{
  char acPrimary[BF_CLUSTER_DEV_ID_CAP] = "";
  char acLocal[BF_CLUSTER_DEV_ID_CAP] = "";
  char acConvUid[BF_CHAT_UID_CAP] = "";
  char acMsgUid[BF_CHAT_UID_CAP] = "";
  int64 i64ConvID = 0;
  int64 i64MsgID = 0;
  bf__rpc_chat_uid_patch_st stPatch;
  bf_jbuf_st stFwd;

  *piRcOut = DM_OK;
  if ((0u != (u32Role & DM_ROLE_PEER)) ||
      (DM_FALSE ==
       bf__rpc_chat_is_follower(acPrimary, sizeof(acPrimary), acLocal, sizeof(acLocal))))
  {
    return DM_FALSE;
  }
  bf_str_copy(acConvUid, sizeof(acConvUid), dm_json_str(pstRoot, "/conv_uid", ""));
  bf_str_copy(acMsgUid, sizeof(acMsgUid), dm_json_str(pstRoot, "/msg_uid", ""));
  i64ConvID = dm_json_int(pstRoot, "/conv_id", 0);
  i64MsgID = dm_json_int(pstRoot, "/msg_id", 0);
  if (('\0' == acConvUid[0]) && (i64ConvID > 0) &&
      (DM_OK != bf_chat_conv_get_uid_cached(i64ConvID, acConvUid, sizeof(acConvUid))))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_NOT_FOUND, "conv_uid not found");
    *piRcOut = DM_NOT_FOUND;
    return DM_TRUE;
  }
  if (('\0' == acMsgUid[0]) && (i64MsgID > 0))
  {
    bf__rpc_promote_wait_st *pstW =
        (bf__rpc_promote_wait_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
    int iSubRc = DM_OK;
    if (NULL == pstW)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      *piRcOut = DM_ALLOC;
      return DM_TRUE;
    }
    pstW->pcReqJson = (char *)dm_malloc_tag(uReqLen + 1u, BF_RPC_MEM_TAG);
    if (NULL == pstW->pcReqJson)
    {
      dm_free_tag(pstW);
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      *piRcOut = DM_ALLOC;
      return DM_TRUE;
    }
    memcpy(pstW->pcReqJson, pcReqJson, uReqLen);
    pstW->pcReqJson[uReqLen] = '\0';
    pstW->uReqLen = uReqLen;
    bf_str_copy(pstW->acPrimary, sizeof(pstW->acPrimary), acPrimary);
    bf_str_copy(pstW->acConvUid, sizeof(pstW->acConvUid), acConvUid);
    pstW->pfDone = pfDone;
    pstW->pvUser = pvUser;
    iSubRc = bf_chat_msg_get_uid_async(i64MsgID, bf__rpc_chat_on_promote_uid_done, pstW);
    if (DM_OK != iSubRc)
    {
      dm_free_tag(pstW->pcReqJson);
      dm_free_tag(pstW);
      bf__rpc_emit_err(pfDone, pvUser, iSubRc, "msg_uid lookup failed");
    }
    *piRcOut = iSubRc;
    return DM_TRUE;
  }
  memset(&stPatch, 0, sizeof(stPatch));
  stPatch.pcConvUid = acConvUid;
  stPatch.pcMsgUid = acMsgUid;
  memset(&stFwd, 0, sizeof(stFwd));
  if (DM_FALSE == bf__rpc_chat_rewrite_proxy_json(pcReqJson, uReqLen, &stPatch, &stFwd))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "invalid json");
    *piRcOut = DM_INVALID;
    return DM_TRUE;
  }
  {
    bool_t bHandled = bf__rpc_chat_forward_to_primary(
        BF_RPC_CHAT_MSG_PROMOTE, acPrimary, stFwd.pcBuf, stFwd.uLen, pfDone, pvUser, piRcOut);
    bf__jbuf_fini(&stFwd);
    return bHandled;
  }
}

int bf__rpc_proxy_chat_parse_send_in(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                                     dm_out bf_chat_msg_send_in_st *pstIn,
                                     dm_out int64 *pi64IdxConvOut, dm_out int64 *pi64IdxBotOut)
{
  bool_t bIsPeer = (0u != (u32Role & DM_ROLE_PEER)) ? DM_TRUE : DM_FALSE;
  const char *pcDelivMode = dm_json_str(pstRoot, "/delivery_mode", "auto");
  const char *pcOriginDev = dm_json_str(pstRoot, "/origin_device_id", "");

  memset(pstIn, 0, sizeof(*pstIn));
  *pi64IdxConvOut = 0;
  *pi64IdxBotOut = 0;
  bf_str_copy(pstIn->acConvUID, sizeof(pstIn->acConvUID), dm_json_str(pstRoot, "/conv_uid", ""));
  bf_str_copy(pstIn->acBotUID, sizeof(pstIn->acBotUID), dm_json_str(pstRoot, "/bot_uid", ""));
  bf_str_copy(pstIn->acReplyToMsgUID, sizeof(pstIn->acReplyToMsgUID),
              dm_json_str(pstRoot, "/reply_to_msg_uid", ""));
  if (DM_TRUE == bIsPeer)
  {
    if ('\0' == pstIn->acConvUID[0])
    {
      return DM_NOT_FOUND;
    }
  }
  else
  {
    pstIn->i64ConvID = ('\0' != pstIn->acConvUID[0]) ? 0 : dm_json_int(pstRoot, "/conv_id", 0);
    pstIn->i64TargetBotID = ('\0' != pstIn->acBotUID[0]) ? 0 : dm_json_int(pstRoot, "/bot_id", 0);
    pstIn->i64ReplyToMsgID =
        ('\0' != pstIn->acReplyToMsgUID[0])
            ? 0
            : dm_json_int(pstRoot, "/reply_to_msg_id", dm_json_int(pstRoot, "/reply_to", 0));
  }
  pstIn->pcClientMsgID = dm_json_str(pstRoot, "/client_msg_id", NULL);
  pstIn->pcSenderType = dm_json_str(pstRoot, "/sender_type", "human");
  if ((0 != strcmp(pstIn->pcSenderType, "human")) && (0 != strcmp(pstIn->pcSenderType, "bot")))
  {
    return DM_INVALID;
  }
  if (0 == strcmp(pstIn->pcSenderType, "bot"))
  {
    const char *pcSB = dm_json_str(pstRoot, "/sender_bot_uid", "");
    if ('\0' != pcSB[0])
    {
      pstIn->i64SenderBotID = bf_chat_bot_find_id_by_uid_cached(pcSB);
      if (pstIn->i64SenderBotID <= 0)
      {
        return DM_NOT_FOUND;
      }
    }
    else if (DM_TRUE == bIsPeer)
    {
      return DM_NOT_FOUND;
    }
    else
    {
      pstIn->i64SenderBotID = dm_json_int(pstRoot, "/sender_bot_id", 0);
      if (pstIn->i64SenderBotID <= 0)
      {
        return DM_INVALID;
      }
    }
  }
  pstIn->pcBodyText = dm_json_str(pstRoot, "/text", dm_json_str(pstRoot, "/body_text", ""));
  pstIn->pcAttachmentsJson = dm_json_str(pstRoot, "/attachments_json", NULL);
  pstIn->pcOriginDeviceID = ('\0' != pcOriginDev[0]) ? pcOriginDev : g_stLocalRpc.acLocalDeviceID;
  if (0 == strcmp(pcDelivMode, "steer"))
  {
    pstIn->eDeliveryMode = BF_DELIVERY_STEER;
  }
  else if (0 == strcmp(pcDelivMode, "queue"))
  {
    pstIn->eDeliveryMode = BF_DELIVERY_QUEUE;
  }
  else if (0 == strcmp(pcDelivMode, "interrupt"))
  {
    pstIn->eDeliveryMode = BF_DELIVERY_INTERRUPT;
  }
  *pi64IdxConvOut = ('\0' != pstIn->acConvUID[0])
                        ? bf_chat_conv_find_id_by_uid_cached(pstIn->acConvUID)
                        : pstIn->i64ConvID;
  *pi64IdxBotOut = ('\0' != pstIn->acBotUID[0]) ? bf_chat_bot_find_id_by_uid_cached(pstIn->acBotUID)
                                                : pstIn->i64TargetBotID;
  return DM_OK;
}

int bf__rpc_proxy_chat_resolve_continue(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                                        dm_out int64 *pi64ConvOut, dm_out int64 *pi64BotOut,
                                        dm_out const char **ppcTargetTurnUidOut)
{
  bool_t bIsPeer = (0u != (u32Role & DM_ROLE_PEER)) ? DM_TRUE : DM_FALSE;
  const char *pcConvUid = dm_json_str(pstRoot, "/conv_uid", "");
  const char *pcBotUid = dm_json_str(pstRoot, "/bot_uid", "");
  int64 i64Cid = 0;
  int64 i64Bid = 0;

  *pi64ConvOut = 0;
  *pi64BotOut = 0;
  *ppcTargetTurnUidOut = dm_json_str(pstRoot, "/target_turn_uid", NULL);
  if ('\0' != pcConvUid[0])
  {
    i64Cid = bf_chat_conv_find_id_by_uid_cached(pcConvUid);
    if (i64Cid <= 0)
    {
      return DM_NOT_FOUND;
    }
  }
  else if (DM_TRUE == bIsPeer)
  {
    return DM_NOT_FOUND;
  }
  else
  {
    i64Cid = dm_json_int(pstRoot, "/conv_id", 0);
  }
  if ('\0' != pcBotUid[0])
  {
    i64Bid = bf_chat_bot_find_id_by_uid_cached(pcBotUid);
    if (i64Bid <= 0)
    {
      return DM_NOT_FOUND;
    }
  }
  else if (DM_FALSE == bIsPeer)
  {
    i64Bid = dm_json_int(pstRoot, "/bot_id", 0);
  }
  *pi64ConvOut = i64Cid;
  *pi64BotOut = i64Bid;
  return DM_OK;
}

typedef struct bf__rpc_bot_write_wait
{
  char acPrimary[BF_CLUSTER_DEV_ID_CAP];
  uint32 u32LinkID;
  char *pcReqJson;
  size_t uReqLen;
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__rpc_bot_write_wait_st;

static void bf__rpc_chat_on_bot_write_uid_done(dm_in int iRc, dm_in const char *pcUid,
                                               dm_io void *pvUser)
{
  bf__rpc_bot_write_wait_st *pstW = (bf__rpc_bot_write_wait_st *)pvUser;
  bf__rpc_chat_uid_patch_st stPatch;
  bf_jbuf_st stFwd;
  int iFwdRc = DM_OK;
  if (NULL == pstW)
    return;
  if ((DM_OK != iRc) || (NULL == pcUid) || ('\0' == pcUid[0]))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, DM_NOT_FOUND, "bot_uid not found");
    dm_free_tag(pstW->pcReqJson);
    dm_free_tag(pstW);
    return;
  }
  memset(&stPatch, 0, sizeof(stPatch));
  stPatch.pcBotUid = pcUid;
  stPatch.bDropId = DM_TRUE;
  memset(&stFwd, 0, sizeof(stFwd));
  if (DM_FALSE == bf__rpc_chat_rewrite_proxy_json(pstW->pcReqJson, pstW->uReqLen, &stPatch, &stFwd))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, DM_INVALID, "invalid json");
  }
  else
  {
    (void)bf__rpc_chat_forward_to_primary(pstW->u32LinkID, pstW->acPrimary, stFwd.pcBuf, stFwd.uLen,
                                          pstW->pfDone, pstW->pvUser, &iFwdRc);
    bf__jbuf_fini(&stFwd);
  }
  dm_free_tag(pstW->pcReqJson);
  dm_free_tag(pstW);
}

bool_t bf__rpc_try_proxy_chat_bot_write(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                                        dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                        dm_in const dm_json_val_t *pstRoot,
                                        dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                        dm_out int *piRcOut);

bool_t bf__rpc_try_proxy_chat_bot_write(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                                        dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                        dm_in const dm_json_val_t *pstRoot,
                                        dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                        dm_out int *piRcOut)
{
  char acPrimary[BF_CLUSTER_DEV_ID_CAP] = "";
  char acLocal[BF_CLUSTER_DEV_ID_CAP] = "";
  char acBotUid[BF_CHAT_UID_CAP] = "";
  const char *pcReqBotUid = NULL;
  int64 i64BotID = 0;
  bf__rpc_chat_uid_patch_st stPatch;
  bf_jbuf_st stFwd;

  *piRcOut = DM_OK;
  if ((0u != (u32Role & DM_ROLE_PEER)) ||
      (DM_FALSE ==
       bf__rpc_chat_is_follower(acPrimary, sizeof(acPrimary), acLocal, sizeof(acLocal))))
  {
    return DM_FALSE;
  }
  if (('\0' == acPrimary[0]) ||
      ((bf_svc_sync_transport_port() > 0u) && (DM_FALSE == bf_svc_sync_has_authed_peer(acPrimary))))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_CLUSTER_E_DEVICE_OFFLINE, "primary offline");
    *piRcOut = BF_CLUSTER_E_DEVICE_OFFLINE;
    return DM_TRUE;
  }
  pcReqBotUid = dm_json_str(pstRoot, "/bot_uid", "");
  i64BotID = dm_json_int(pstRoot, "/bot_id", dm_json_int(pstRoot, "/id", 0));
  bf_str_copy(acBotUid, sizeof(acBotUid), pcReqBotUid);
  if ('\0' == acBotUid[0])
  {
    if (i64BotID <= 0)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_NOT_FOUND, "bot_uid not found");
      *piRcOut = DM_NOT_FOUND;
      return DM_TRUE;
    }
    if (DM_OK != bf_chat_bot_get_uid_cached(i64BotID, acBotUid, sizeof(acBotUid)))
    {
      bf__rpc_bot_write_wait_st *pstW =
          (bf__rpc_bot_write_wait_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
      int iSubRc = DM_OK;
      if (NULL == pstW)
      {
        bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
        *piRcOut = DM_ALLOC;
        return DM_TRUE;
      }
      pstW->pcReqJson = (char *)dm_malloc_tag(uReqLen + 1u, BF_RPC_MEM_TAG);
      if (NULL == pstW->pcReqJson)
      {
        dm_free_tag(pstW);
        bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
        *piRcOut = DM_ALLOC;
        return DM_TRUE;
      }
      memcpy(pstW->pcReqJson, pcReqJson, uReqLen);
      pstW->pcReqJson[uReqLen] = '\0';
      pstW->uReqLen = uReqLen;
      pstW->u32LinkID = u32LinkID;
      bf_str_copy(pstW->acPrimary, sizeof(pstW->acPrimary), acPrimary);
      pstW->pfDone = pfDone;
      pstW->pvUser = pvUser;
      iSubRc = bf_chat_bot_get_uid_async(i64BotID, bf__rpc_chat_on_bot_write_uid_done, pstW);
      if (DM_OK != iSubRc)
      {
        dm_free_tag(pstW->pcReqJson);
        dm_free_tag(pstW);
        bf__rpc_emit_err(pfDone, pvUser, iSubRc, "bot_uid lookup failed");
      }
      *piRcOut = iSubRc;
      return DM_TRUE;
    }
  }
  memset(&stPatch, 0, sizeof(stPatch));
  stPatch.pcBotUid = acBotUid;
  stPatch.bDropId = DM_TRUE;
  memset(&stFwd, 0, sizeof(stFwd));
  if (DM_FALSE == bf__rpc_chat_rewrite_proxy_json(pcReqJson, uReqLen, &stPatch, &stFwd))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "invalid json");
    *piRcOut = DM_INVALID;
    return DM_TRUE;
  }
  {
    bool_t bHandled = bf__rpc_chat_forward_to_primary(u32LinkID, acPrimary, stFwd.pcBuf, stFwd.uLen,
                                                      pfDone, pvUser, piRcOut);
    bf__jbuf_fini(&stFwd);
    return bHandled;
  }
}

static void bf__rpc_on_pgrp_remap_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                                       dm_io void *pvUser)
{
  bf__rpc_chat_px_ctx_st *pstW = (bf__rpc_chat_px_ctx_st *)pvUser;
  if (NULL == pstW)
    return;
  if ((DM_OK == iRc) && (NULL != pcJson) && (uLen > 0u))
    bf__rpc_emit_done(pstW->pfDone, pstW->pvUser, DM_OK, pcJson, uLen);
  else
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
  dm_free_tag(pstW);
}

static void bf__rpc_on_pgrp_primary_done(dm_in int iRc, dm_in const char *pcRespJson,
                                         dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__rpc_chat_px_ctx_st *pstW = (bf__rpc_chat_px_ctx_st *)pvUser;
  if (NULL == pstW)
    return;
  if ((DM_OK != iRc) || (NULL == pcRespJson) || (0u == uRespLen))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  if (DM_OK !=
      bf_ws_proj_groups_remap_resp_async(pcRespJson, uRespLen, bf__rpc_on_pgrp_remap_done, pstW))
  {
    bf__rpc_emit_done(pstW->pfDone, pstW->pvUser, DM_OK, pcRespJson, uRespLen);
    dm_free_tag(pstW);
  }
}

static void bf__rpc_on_pgrp_rewrite_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                                         dm_io void *pvUser)
{
  bf__rpc_chat_px_ctx_st *pstW = (bf__rpc_chat_px_ctx_st *)pvUser;
  int iCallRc = DM_OK;
  if (NULL == pstW)
    return;
  if ((DM_OK != iRc) || (NULL == pcJson) || (0u == uLen))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_INVALID, NULL);
    dm_free_tag(pstW);
    return;
  }
  iCallRc = bf_svc_sync_rpc_call_primary(BF_RPC_WORKSPACE_PROJ_GROUPS_SET, 0u, pcJson, uLen,
                                         BF_RPC_CHAT_PROXY_TIMEOUT_MS, bf__rpc_on_pgrp_primary_done,
                                         pstW);
  if (DM_OK != iCallRc)
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser,
                     ((DM_BUSY == iCallRc) || (DM_ALLOC == iCallRc)) ? iCallRc
                                                                     : BF_CLUSTER_E_DEVICE_OFFLINE,
                     "primary unreachable");
    dm_free_tag(pstW);
  }
}

bool_t bf__rpc_try_proxy_proj_groups_set(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                                         dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                         dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                         dm_out int *piRcOut);
bool_t bf__rpc_try_proxy_proj_groups_set(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                                         dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                         dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                         dm_out int *piRcOut)
{
  char acPrimary[BF_CLUSTER_DEV_ID_CAP] = "";
  char acLocal[BF_CLUSTER_DEV_ID_CAP] = "";
  bf__rpc_chat_px_ctx_st *pstW = NULL;
  (void)u32LinkID;
  *piRcOut = DM_OK;
  if ((0u != (u32Role & DM_ROLE_PEER)) ||
      (DM_FALSE ==
       bf__rpc_chat_is_follower(acPrimary, sizeof(acPrimary), acLocal, sizeof(acLocal))))
    return DM_FALSE;
  if (('\0' == acPrimary[0]) ||
      ((bf_svc_sync_transport_port() > 0u) && (DM_FALSE == bf_svc_sync_has_authed_peer(acPrimary))))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_CLUSTER_E_DEVICE_OFFLINE, "primary offline");
    *piRcOut = BF_CLUSTER_E_DEVICE_OFFLINE;
    return DM_TRUE;
  }
  pstW = (bf__rpc_chat_px_ctx_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if (NULL == pstW)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    *piRcOut = DM_ALLOC;
    return DM_TRUE;
  }
  bf_str_copy(pstW->acPrimaryDev, sizeof(pstW->acPrimaryDev), acPrimary);
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;
  *piRcOut = bf_ws_proj_groups_rewrite_for_primary_async(pcReqJson, uReqLen,
                                                         bf__rpc_on_pgrp_rewrite_done, pstW);
  if (DM_OK != *piRcOut)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, *piRcOut, "proj_groups rewrite failed");
  }
  return DM_TRUE;
}

void bf__rpc_proxy_chat_emit_history_ex(dm_in const bf_chat_msg_st *pastMsgs, dm_in uint32 u32Count,
                                        dm_in bool_t bHasMore,
                                        dm_in const bf_chat_conv_telemetry_st *pstTelOpt,
                                        dm_io bf__rpc_async_wrap_st *pstW)
{
  bf_jbuf_st stB;
  uint32 u32I = 0u;

  if (NULL == pstW)
  {
    return;
  }
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "has_more", bHasMore);
  bf__jbuf_append(&stB, ",\"items\":[");
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_i64(&stB, DM_FALSE, "id", pastMsgs[u32I].i64ID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "msg_uid", pastMsgs[u32I].acMsgUID);
    if ('\0' != pastMsgs[u32I].acClientMsgID[0])
    {
      bf__jbuf_kv_str(&stB, DM_TRUE, "client_msg_id", pastMsgs[u32I].acClientMsgID);
    }
    bf__jbuf_kv_i64(&stB, DM_TRUE, "conv_id", pastMsgs[u32I].i64ConvID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "conv_seq", pastMsgs[u32I].i64ConvSeq);
    bf__jbuf_kv_str(&stB, DM_TRUE, "sender_type", pastMsgs[u32I].acSenderType);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "sender_bot_id", pastMsgs[u32I].i64SenderBotID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "msg_kind", pastMsgs[u32I].acMsgKind);
    bf__jbuf_kv_str(&stB, DM_TRUE, "body_text",
                    (NULL != pastMsgs[u32I].pcBodyText) ? pastMsgs[u32I].pcBodyText : "");
    bf__jbuf_kv_str(&stB, DM_TRUE, "thinking",
                    (NULL != pastMsgs[u32I].pcThinkingText) ? pastMsgs[u32I].pcThinkingText : "");
    bf__jbuf_kv_i64(&stB, DM_TRUE, "thinking_ms", pastMsgs[u32I].i64ThinkingMs);
    bf__jbuf_kv_str(&stB, DM_TRUE, "card_json",
                    (NULL != pastMsgs[u32I].pcCardJson) ? pastMsgs[u32I].pcCardJson : "{}");
    bf__jbuf_kv_str(&stB, DM_TRUE, "attachments_json",
                    (NULL != pastMsgs[u32I].pcAttachmentsJson) ? pastMsgs[u32I].pcAttachmentsJson
                                                               : "[]");
    bf__jbuf_kv_i64(&stB, DM_TRUE, "queue_state", (int64)pastMsgs[u32I].eQueueState);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "reply_to_msg_id", pastMsgs[u32I].i64ReplyToMsgID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "fed_turn_id", pastMsgs[u32I].i64FedTurnID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "fed_turn_uid", pastMsgs[u32I].acFedTurnUID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "turn_id", pastMsgs[u32I].i64TurnID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "turn_uid", pastMsgs[u32I].acTurnUID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "status", pastMsgs[u32I].acStatus);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "created_ms", pastMsgs[u32I].i64CreatedMs);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "updated_ms", pastMsgs[u32I].i64UpdatedMs);
    bf__jbuf_kv_str(&stB, DM_TRUE, "blocks_json",
                    (NULL != pastMsgs[u32I].pcBlocksJson) ? pastMsgs[u32I].pcBlocksJson : "[]");
    bf__jbuf_kv_i64(&stB, DM_TRUE, "finished_at_ms", pastMsgs[u32I].i64FinishedAtMs);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "]");
  if (NULL != pstTelOpt)
  {
    bf__jbuf_kv_str(&stB, DM_TRUE, "last_turn_status", pstTelOpt->acLastTurnStatus);
  }
  bf__rpc_append_conv_telemetry(&stB, pstTelOpt);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}
