/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_chat_stream.c
 * @brief   L4 Local RPC 分发器：chat.stream.resume(5929 含跨机远端代理与扇出)、
 *          chat.handoff.status(5930) 与 chat.redline.set(5932)。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.stream"

#include "bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_STREAM_RESUME_TIMEOUT_MS 8000u
#define BF_STREAM_FANOUT_TIMEOUT_MS 1200u
#define BF_STREAM_RESUME_MAX_PEERS 16u

static bf_dfx_rl_bucket_st g_stStreamResumeMissRlBkt;

typedef struct bf__rpc_stream_fwd_ctx
{
  int64 i64LocalConvID;
  int64 i64LocalBotID;
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__rpc_stream_fwd_ctx_st;

typedef struct bf__rpc_stream_fanout_ctx
{
  uint32 u32Pending;
  bf_jbuf_st stArr;
  bool_t bHasItem;
  int64 i64RespNowMs;
  bf_api_rpc_done_cb pfDone;
  bf__rpc_stream_collect_cb pfArrDone;
  void *pvUser;
} bf__rpc_stream_fanout_ctx_st;

static bool_t bf__rpc_stream_is_remote_dev(dm_in const char *pcDev, dm_in const char *pcLocal)
{
  if ((NULL == pcDev) || ('\0' == pcDev[0]) || (0 == strcmp(pcDev, "local")) ||
      (0 == strcmp(pcDev, pcLocal)))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t bf__rpc_stream_scan_val(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uStart,
                                      dm_out size_t *puEnd)
{
  size_t uP = bf_json_scan_skip_ws(pcS, uLen, uStart);
  size_t uValStart = uP;
  uint32 u32Depth = 0u;

  if (uP >= uLen)
  {
    return DM_FALSE;
  }
  if ('"' == pcS[uP])
  {
    return bf_json_scan_str(pcS, uLen, uP, puEnd);
  }
  if (('{' == pcS[uP]) || ('[' == pcS[uP]))
  {
    while (uP < uLen)
    {
      if ('"' == pcS[uP])
      {
        if (DM_FALSE == bf_json_scan_str(pcS, uLen, uP, &uP))
        {
          return DM_FALSE;
        }
        continue;
      }
      if (('{' == pcS[uP]) || ('[' == pcS[uP]))
      {
        u32Depth++;
      }
      else if (('}' == pcS[uP]) || (']' == pcS[uP]))
      {
        if (0u == u32Depth)
        {
          return DM_FALSE;
        }
        u32Depth--;
        if (0u == u32Depth)
        {
          *puEnd = uP + 1u;
          return DM_TRUE;
        }
      }
      uP++;
    }
    return DM_FALSE;
  }
  while ((uP < uLen) && (',' != pcS[uP]) && ('}' != pcS[uP]) && (']' != pcS[uP]) &&
         (' ' != pcS[uP]) && ('\t' != pcS[uP]) && ('\r' != pcS[uP]) && ('\n' != pcS[uP]))
  {
    uP++;
  }
  if (uP == uValStart)
  {
    return DM_FALSE;
  }
  *puEnd = uP;
  return DM_TRUE;
}

static bool_t bf__rpc_stream_find_top_val(dm_in const char *pcJson, dm_in size_t uLen,
                                          dm_in const char *pcTargetKey, dm_out size_t *puValStart,
                                          dm_out size_t *puValEnd)
{
  size_t uP = bf_json_scan_skip_ws(pcJson, uLen, 0u);
  size_t uTargetLen = strlen(pcTargetKey);

  if ((uP >= uLen) || ('{' != pcJson[uP]))
  {
    return DM_FALSE;
  }
  uP = bf_json_scan_skip_ws(pcJson, uLen, uP + 1u);
  while ((uP < uLen) && ('}' != pcJson[uP]))
  {
    size_t uKeyEnd = 0u;
    size_t uValStart = 0u;
    size_t uValEnd = 0u;
    size_t uKeyLen = 0u;

    if (DM_FALSE == bf_json_scan_str(pcJson, uLen, uP, &uKeyEnd))
    {
      return DM_FALSE;
    }
    uKeyLen = (uKeyEnd - uP) - 2u;
    uP = bf_json_scan_skip_ws(pcJson, uLen, uKeyEnd);
    if ((uP >= uLen) || (':' != pcJson[uP]))
    {
      return DM_FALSE;
    }
    uValStart = bf_json_scan_skip_ws(pcJson, uLen, uP + 1u);
    if (DM_FALSE == bf__rpc_stream_scan_val(pcJson, uLen, uValStart, &uValEnd))
    {
      return DM_FALSE;
    }
    if ((uKeyLen == uTargetLen) &&
        (0 == memcmp(pcJson + (uKeyEnd - uKeyLen - 1u), pcTargetKey, uTargetLen)))
    {
      *puValStart = uValStart;
      *puValEnd = uValEnd;
      return DM_TRUE;
    }
    uP = bf_json_scan_skip_ws(pcJson, uLen, uValEnd);
    if ((uP < uLen) && (',' == pcJson[uP]))
    {
      uP = bf_json_scan_skip_ws(pcJson, uLen, uP + 1u);
    }
  }
  return DM_FALSE;
}

static int64 bf__rpc_stream_extract_top_i64(dm_in const char *pcJson, dm_in size_t uLen,
                                            dm_in const char *pcKey)
{
  size_t uVs = 0u;
  size_t uVe = 0u;
  size_t uN = 0u;
  char acNum[32];
  char *pcEnd = NULL;
  long long llVal = 0;

  if ((NULL == pcJson) || (0u == uLen) || (NULL == pcKey))
  {
    return 0;
  }
  if (DM_FALSE == bf__rpc_stream_find_top_val(pcJson, uLen, pcKey, &uVs, &uVe))
  {
    return 0;
  }
  if ((uVe <= uVs) || ((uVe - uVs) >= sizeof(acNum)))
  {
    return 0;
  }
  uN = uVe - uVs;
  memcpy(acNum, pcJson + uVs, uN);
  acNum[uN] = '\0';
  llVal = strtoll(acNum, &pcEnd, 10);
  if ((pcEnd == acNum) || ('\0' != *pcEnd) || (llVal <= 0))
  {
    return 0;
  }
  return (int64)llVal;
}

static int64 bf__rpc_stream_calc_rebased_start(dm_in const dm_json_val_t *pstR,
                                               dm_in int64 i64PeerNowMs, dm_in int64 i64LocalNowMs)
{
  int64 i64ItemPeerNow = 0;
  int64 i64EffPeerNow = 0;
  int64 i64PeerStart = 0;
  int64 i64PeerElapsed = 0;

  if ((NULL == pstR) || (i64LocalNowMs <= 0))
  {
    return 0;
  }
  i64ItemPeerNow = dm_json_int(pstR, "/server_now_ms", 0);
  i64EffPeerNow = (i64ItemPeerNow > 0) ? i64ItemPeerNow : i64PeerNowMs;
  i64PeerStart = dm_json_int(pstR, "/turn_started_ms", 0);
  if (i64PeerStart <= 0)
  {
    i64PeerStart = dm_json_int(pstR, "/started_at_ms", 0);
  }
  i64PeerElapsed = dm_json_int(pstR, "/elapsed_ms", 0);
  if ((i64EffPeerNow > 0) && (i64PeerStart > 0))
  {
    int64 i64Delta = (i64EffPeerNow >= i64PeerStart) ? (i64EffPeerNow - i64PeerStart) : 0;
    return (i64LocalNowMs > i64Delta) ? (i64LocalNowMs - i64Delta) : 0;
  }
  if (i64PeerElapsed > 0)
  {
    return (i64LocalNowMs > i64PeerElapsed) ? (i64LocalNowMs - i64PeerElapsed) : 0;
  }
  return 0;
}

static bool_t bf__rpc_stream_remap_obj(dm_in const char *pcObj, dm_in size_t uLen,
                                       dm_in int64 i64HintConv, dm_in int64 i64HintBot,
                                       dm_in int64 i64PeerNowMs, dm_in int64 i64LocalNowMs,
                                       dm_io bf_jbuf_st *pstOut)
{
  dm_json_doc_t *pstDoc = NULL;
  int64 i64LocalConv = i64HintConv;
  int64 i64LocalBot = i64HintBot;
  int64 i64RebasedStart = 0;
  size_t uP = 0u;
  bool_t bNeedComma = DM_FALSE;
  bool_t bSawTurnStarted = DM_FALSE;
  bool_t bSawServerNow = DM_FALSE;
  int iErr = DM_OK;

  if ((NULL == pcObj) || (uLen < 2u) || ('{' != pcObj[0]))
  {
    return DM_FALSE;
  }
  pstDoc = dm_json_read(pcObj, uLen, 524288u, &iErr);
  if (NULL != pstDoc)
  {
    const dm_json_val_t *pstR = dm_json_doc_root(pstDoc);
    const char *pcConvUid = dm_json_str(pstR, "/conv_uid", "");
    const char *pcBotUid = dm_json_str(pstR, "/bot_uid", "");
    if ('\0' != pcConvUid[0])
    {
      i64LocalConv = bf_chat_conv_find_id_by_uid_cached(pcConvUid);
    }
    if ('\0' != pcBotUid[0])
    {
      i64LocalBot = bf_chat_bot_find_id_by_uid_cached(pcBotUid);
    }
    i64RebasedStart = bf__rpc_stream_calc_rebased_start(pstR, i64PeerNowMs, i64LocalNowMs);
    dm_json_doc_free(pstDoc);
  }
  /* P1-B: 严禁把未映射的远端 conv_id / bot_id 原样泄入本机 UI */
  if ((i64LocalConv <= 0) || (i64LocalBot <= 0))
  {
    return DM_FALSE;
  }

  bf__jbuf_init(pstOut, uLen + 128u);
  bf__jbuf_append(pstOut, "{");
  uP = bf_json_scan_skip_ws(pcObj, uLen, 1u);
  while ((uP < uLen) && ('}' != pcObj[uP]))
  {
    size_t uKeyEnd = 0u;
    size_t uValStart = 0u;
    size_t uValEnd = 0u;
    const char *pcKey = NULL;
    size_t uKeyLen = 0u;

    if (DM_FALSE == bf_json_scan_str(pcObj, uLen, uP, &uKeyEnd))
    {
      bf__jbuf_fini(pstOut);
      return DM_FALSE;
    }
    pcKey = pcObj + uP + 1u;
    uKeyLen = (uKeyEnd - uP) - 2u;
    uP = bf_json_scan_skip_ws(pcObj, uLen, uKeyEnd);
    if ((uP >= uLen) || (':' != pcObj[uP]))
    {
      bf__jbuf_fini(pstOut);
      return DM_FALSE;
    }
    uValStart = bf_json_scan_skip_ws(pcObj, uLen, uP + 1u);
    if (DM_FALSE == bf__rpc_stream_scan_val(pcObj, uLen, uValStart, &uValEnd))
    {
      bf__jbuf_fini(pstOut);
      return DM_FALSE;
    }
    if ((i64LocalConv > 0) && (7u == uKeyLen) && (0 == memcmp(pcKey, "conv_id", 7u)))
    {
      bf__jbuf_kv_i64(pstOut, bNeedComma, "conv_id", i64LocalConv);
    }
    else if ((i64LocalBot > 0) && (6u == uKeyLen) && (0 == memcmp(pcKey, "bot_id", 6u)))
    {
      bf__jbuf_kv_i64(pstOut, bNeedComma, "bot_id", i64LocalBot);
    }
    else if ((6u == uKeyLen) && (0 == memcmp(pcKey, "msg_id", 6u)))
    {
      bf__jbuf_kv_i64(pstOut, bNeedComma, "msg_id", 0);
    }
    else if ((i64RebasedStart > 0) && (15u == uKeyLen) &&
             (0 == memcmp(pcKey, "turn_started_ms", 15u)))
    {
      bf__jbuf_kv_i64(pstOut, bNeedComma, "turn_started_ms", i64RebasedStart);
      bSawTurnStarted = DM_TRUE;
    }
    else if ((i64RebasedStart > 0) && (13u == uKeyLen) &&
             (0 == memcmp(pcKey, "started_at_ms", 13u)))
    {
      bf__jbuf_kv_i64(pstOut, bNeedComma, "started_at_ms", i64RebasedStart);
    }
    else if ((i64LocalNowMs > 0) && (13u == uKeyLen) && (0 == memcmp(pcKey, "server_now_ms", 13u)))
    {
      bf__jbuf_kv_i64(pstOut, bNeedComma, "server_now_ms", i64LocalNowMs);
      bSawServerNow = DM_TRUE;
    }
    else
    {
      if (DM_TRUE == bNeedComma)
      {
        bf__jbuf_append_n(pstOut, ",", 1u);
      }
      bf__jbuf_append_n(pstOut, pcObj + (uKeyEnd - uKeyLen - 2u), uKeyLen + 2u);
      bf__jbuf_append_n(pstOut, ":", 1u);
      bf__jbuf_append_n(pstOut, pcObj + uValStart, uValEnd - uValStart);
    }
    bNeedComma = DM_TRUE;
    uP = bf_json_scan_skip_ws(pcObj, uLen, uValEnd);
    if ((uP < uLen) && (',' == pcObj[uP]))
    {
      uP = bf_json_scan_skip_ws(pcObj, uLen, uP + 1u);
    }
  }
  if ((i64RebasedStart > 0) && (DM_FALSE == bSawTurnStarted))
  {
    bf__jbuf_kv_i64(pstOut, bNeedComma, "turn_started_ms", i64RebasedStart);
    bNeedComma = DM_TRUE;
  }
  if ((i64LocalNowMs > 0) && (DM_FALSE == bSawServerNow))
  {
    bf__jbuf_kv_i64(pstOut, bNeedComma, "server_now_ms", i64LocalNowMs);
  }
  bf__jbuf_append(pstOut, "}");
  if ((DM_TRUE == pstOut->bOom) || (NULL == pstOut->pcBuf) || (0u == pstOut->uLen))
  {
    bf__jbuf_fini(pstOut);
    return DM_FALSE;
  }
  return DM_TRUE;
}

static void bf__rpc_stream_single_remote_done(dm_in int iRc, dm_in const char *pcRespJson,
                                              dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__rpc_stream_fwd_ctx_st *pstC = (bf__rpc_stream_fwd_ctx_st *)pvUser;
  bf_jbuf_st stRemap;
  bf_jbuf_st stB;
  int64 i64LocalNow = bf_now_utc_ms();
  size_t uVs = 0u;
  size_t uVe = 0u;
  bool_t bOk = DM_FALSE;

  if (NULL == pstC)
  {
    return;
  }
  memset(&stRemap, 0, sizeof(stRemap));
  if ((DM_OK == iRc) && (NULL != pcRespJson) && (uRespLen > 0u) &&
      (DM_TRUE == bf__rpc_stream_find_top_val(pcRespJson, uRespLen, "active_stream", &uVs, &uVe)) &&
      (uVe > uVs) && ('{' == pcRespJson[uVs]))
  {
    int64 i64PeerNow = bf__rpc_stream_extract_top_i64(pcRespJson, uRespLen, "server_now_ms");
    bOk = bf__rpc_stream_remap_obj(pcRespJson + uVs, uVe - uVs, pstC->i64LocalConvID,
                                   pstC->i64LocalBotID, i64PeerNow, i64LocalNow, &stRemap);
  }
  bf__jbuf_init(&stB, (DM_TRUE == bOk) ? (stRemap.uLen + 96u) : 96u);
  if (DM_TRUE == bOk)
  {
    bf__jbuf_append(&stB, "{\"active\":true,\"active_stream\":");
    bf__jbuf_append_n(&stB, stRemap.pcBuf, stRemap.uLen);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "server_now_ms", i64LocalNow);
    bf__jbuf_append(&stB, "}");
    bf__jbuf_fini(&stRemap);
  }
  else
  {
    bf__jbuf_append(&stB, "{\"active\":false,\"active_stream\":null");
    bf__jbuf_kv_i64(&stB, DM_TRUE, "server_now_ms", i64LocalNow);
    bf__jbuf_append(&stB, "}");
  }
  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
  dm_free_tag(pstC);
}

static bool_t bf__rpc_stream_find_remote_exec(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                              dm_out char *pcExecOut, dm_in size_t uExecCap,
                                              dm_out int64 *pi64BotOut, dm_out char *pcTurnUidOut,
                                              dm_in size_t uTurnCap)
{
  bf_push_presence_st *pastAll = NULL;
  char acLocal[64];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  bool_t bFound = DM_FALSE;

  pcExecOut[0] = '\0';
  pcTurnUidOut[0] = '\0';
  *pi64BotOut = i64BotID;
  pastAll = (bf_push_presence_st *)dm_calloc_tag(BF_PUSH_BOT_MAX, sizeof(*pastAll), BF_RPC_MEM_TAG);
  if (NULL == pastAll)
  {
    return DM_FALSE;
  }
  bf__rpc_local_dev_copy(acLocal, sizeof(acLocal));
  u32Cnt = push_presence_list_all(pastAll, BF_PUSH_BOT_MAX);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    const bf_push_presence_st *pstP = &pastAll[u32I];
    bool_t bMatch = DM_FALSE;

    if ((BF_BOT_ST_IDLE == pstP->eState) ||
        (DM_FALSE == bf__rpc_stream_is_remote_dev(pstP->acExecDeviceID, acLocal)))
    {
      continue;
    }
    if ((i64BotID > 0) && (pstP->i64BotID == i64BotID))
    {
      bMatch = DM_TRUE;
    }
    else if ((i64ConvID > 0) && (pstP->i64ActiveConvID == i64ConvID))
    {
      bMatch = DM_TRUE;
    }
    if (DM_TRUE == bMatch)
    {
      bf_str_copy(pcExecOut, uExecCap, pstP->acExecDeviceID);
      *pi64BotOut = pstP->i64BotID;
      bf_str_copy(pcTurnUidOut, uTurnCap, pstP->acActiveTurnUID);
      bFound = DM_TRUE;
      break;
    }
  }
  dm_free_tag(pastAll);
  return bFound;
}

static bool_t bf__rpc_stream_try_proxy_single(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                              dm_in const char *pcTurnUidOpt,
                                              dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  char acExecDev[64] = "";
  char acConvUid[64] = "";
  char acBotUid[64] = "";
  char acTurnUid[128] = "";
  int64 i64MatchedBot = i64BotID;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstObj = NULL;
  char *pcReq = NULL;
  size_t uReqLen = 0u;
  bf__rpc_stream_fwd_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  if (DM_FALSE == bf__rpc_stream_find_remote_exec(i64ConvID, i64BotID, acExecDev, sizeof(acExecDev),
                                                  &i64MatchedBot, acTurnUid, sizeof(acTurnUid)))
  {
    return DM_FALSE;
  }
  if (DM_OK != bf_chat_conv_get_uid_cached(i64ConvID, acConvUid, sizeof(acConvUid)))
  {
    bf_dfx_ctx_st stDfx;
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "STREAM_RESUME_MISS";
    stDfx.i64ConvID = i64ConvID;
    stDfx.i64BotID = i64MatchedBot;
    BF_DFX_WARN_RL(&g_stStreamResumeMissRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                   "reason=conv_uid_miss exec=%s", acExecDev);
    return DM_FALSE;
  }
  if (i64MatchedBot > 0)
  {
    (void)bf_chat_bot_get_uid_cached(i64MatchedBot, acBotUid, sizeof(acBotUid));
  }
  if ((NULL != pcTurnUidOpt) && ('\0' != pcTurnUidOpt[0]))
  {
    bf_str_copy(acTurnUid, sizeof(acTurnUid), pcTurnUidOpt);
  }
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    return DM_FALSE;
  }
  pstObj = dm_json_mut_obj(pstDoc);
  if (NULL == pstObj)
  {
    dm_json_mut_free(pstDoc);
    return DM_FALSE;
  }
  dm_json_mut_set_root(pstDoc, pstObj);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "conv_uid", acConvUid);
  if ('\0' != acBotUid[0])
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "bot_uid", acBotUid);
  }
  if ('\0' != acTurnUid[0])
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "turn_uid", acTurnUid);
  }
  pcReq = dm_json_write(pstDoc, &uReqLen);
  dm_json_mut_free(pstDoc);
  if ((NULL == pcReq) || (0u == uReqLen))
  {
    if (NULL != pcReq)
    {
      dm_json_free(pcReq);
    }
    return DM_FALSE;
  }
  pstC = (bf__rpc_stream_fwd_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    dm_json_free(pcReq);
    return DM_FALSE;
  }
  pstC->i64LocalConvID = i64ConvID;
  pstC->i64LocalBotID = i64MatchedBot;
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;
  iRc = bf_svc_sync_rpc_call_peer_checked(acExecDev, BF_RPC_CHAT_STREAM_RESUME, 0u, pcReq, uReqLen,
                                          BF_STREAM_RESUME_TIMEOUT_MS,
                                          bf__rpc_stream_single_remote_done, pstC);
  dm_json_free(pcReq);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstC);
    return DM_FALSE;
  }
  return DM_TRUE;
}

static void bf__rpc_stream_fanout_merge_json(dm_io bf__rpc_stream_fanout_ctx_st *pstF,
                                             dm_in const char *pcRespJson, dm_in size_t uRespLen)
{
  int64 i64LocalNow = bf_now_utc_ms();
  int64 i64PeerNow = 0;
  size_t uVs = 0u;
  size_t uVe = 0u;
  size_t uP = 0u;

  if ((NULL == pcRespJson) || (0u == uRespLen))
  {
    return;
  }
  if ((DM_FALSE ==
       bf__rpc_stream_find_top_val(pcRespJson, uRespLen, "active_streams", &uVs, &uVe)) ||
      (uVe <= (uVs + 1u)) || ('[' != pcRespJson[uVs]))
  {
    return;
  }
  i64PeerNow = bf__rpc_stream_extract_top_i64(pcRespJson, uRespLen, "server_now_ms");
  pstF->i64RespNowMs = i64LocalNow;
  uP = bf_json_scan_skip_ws(pcRespJson, uVe - 1u, uVs + 1u);
  while (uP < (uVe - 1u))
  {
    size_t uItemEnd = 0u;
    bf_jbuf_st stRemap;
    if (DM_FALSE == bf__rpc_stream_scan_val(pcRespJson, uVe - 1u, uP, &uItemEnd))
    {
      break;
    }
    memset(&stRemap, 0, sizeof(stRemap));
    if (DM_TRUE == bf__rpc_stream_remap_obj(pcRespJson + uP, uItemEnd - uP, 0, 0, i64PeerNow,
                                            i64LocalNow, &stRemap))
    {
      if (DM_TRUE == pstF->bHasItem)
      {
        bf__jbuf_append_n(&pstF->stArr, ",", 1u);
      }
      bf__jbuf_append_n(&pstF->stArr, stRemap.pcBuf, stRemap.uLen);
      pstF->bHasItem = DM_TRUE;
      bf__jbuf_fini(&stRemap);
    }
    uP = bf_json_scan_skip_ws(pcRespJson, uVe - 1u, uItemEnd);
    if ((uP < (uVe - 1u)) && (',' == pcRespJson[uP]))
    {
      uP = bf_json_scan_skip_ws(pcRespJson, uVe - 1u, uP + 1u);
    }
  }
}

static void bf__rpc_stream_fanout_one_done(dm_in int iRc, dm_in const char *pcRespJson,
                                           dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__rpc_stream_fanout_ctx_st *pstF = (bf__rpc_stream_fanout_ctx_st *)pvUser;

  if (NULL == pstF)
  {
    return;
  }
  if (DM_OK == iRc)
  {
    bf__rpc_stream_fanout_merge_json(pstF, pcRespJson, uRespLen);
  }
  if (pstF->u32Pending > 0u)
  {
    pstF->u32Pending--;
  }
  if (0u == pstF->u32Pending)
  {
    bf_jbuf_st stEnr;
    const char *pcFinalArr = "[]";
    size_t uFinalLen = 2u;

    memset(&stEnr, 0, sizeof(stEnr));
    bf__jbuf_append(&pstF->stArr, "]");
    if ((NULL != pstF->stArr.pcBuf) && (pstF->stArr.uLen > 0u))
    {
      if (DM_TRUE == bf__rpc_stream_enrich_array(pstF->stArr.pcBuf, pstF->stArr.uLen, &stEnr))
      {
        pcFinalArr = stEnr.pcBuf;
        uFinalLen = stEnr.uLen;
      }
      else
      {
        pcFinalArr = pstF->stArr.pcBuf;
        uFinalLen = pstF->stArr.uLen;
      }
    }
    if (NULL != pstF->pfArrDone)
    {
      pstF->pfArrDone(pcFinalArr, uFinalLen, pstF->pvUser);
    }
    else if (NULL != pstF->pfDone)
    {
      bf_jbuf_st stWrap;
      int64 i64TopNow = (pstF->i64RespNowMs > 0) ? pstF->i64RespNowMs : bf_now_utc_ms();
      bf__jbuf_init(&stWrap, uFinalLen + 96u);
      bf__jbuf_append(&stWrap, "{\"active_streams\":");
      bf__jbuf_append_n(&stWrap, pcFinalArr, uFinalLen);
      bf__jbuf_kv_i64(&stWrap, DM_TRUE, "server_now_ms", i64TopNow);
      bf__jbuf_append(&stWrap, "}");
      bf__rpc_emit_jbuf(pstF->pfDone, pstF->pvUser, DM_OK, &stWrap);
    }
    bf__jbuf_fini(&stEnr);
    bf__jbuf_fini(&pstF->stArr);
    dm_free_tag(pstF);
  }
}

static uint32 bf__rpc_stream_collect_busy_peers(dm_out char aacPeers[][64], dm_in uint32 u32Cap)
{
  bf_push_presence_st *pastAll = NULL;
  char acLocal[64];
  uint32 u32Cnt = 0u;
  uint32 u32Out = 0u;
  uint32 u32I = 0u;

  pastAll = (bf_push_presence_st *)dm_calloc_tag(BF_PUSH_BOT_MAX, sizeof(*pastAll), BF_RPC_MEM_TAG);
  if (NULL == pastAll)
  {
    return 0u;
  }
  bf__rpc_local_dev_copy(acLocal, sizeof(acLocal));
  u32Cnt = push_presence_list_all(pastAll, BF_PUSH_BOT_MAX);
  for (u32I = 0u; (u32I < u32Cnt) && (u32Out < u32Cap); u32I++)
  {
    const bf_push_presence_st *pstP = &pastAll[u32I];
    uint32 u32J = 0u;
    bool_t bDup = DM_FALSE;

    if ((BF_BOT_ST_IDLE == pstP->eState) ||
        (DM_FALSE == bf__rpc_stream_is_remote_dev(pstP->acExecDeviceID, acLocal)))
    {
      continue;
    }
    for (u32J = 0u; u32J < u32Out; u32J++)
    {
      if (0 == strcmp(aacPeers[u32J], pstP->acExecDeviceID))
      {
        bDup = DM_TRUE;
        break;
      }
    }
    if (DM_FALSE == bDup)
    {
      bf_str_copy(aacPeers[u32Out], 64u, pstP->acExecDeviceID);
      u32Out++;
    }
  }
  dm_free_tag(pastAll);
  return u32Out;
}

static bool_t bf__rpc_stream_fanout_start(dm_in const char *pcLocalSnap, dm_in size_t uLocalLen,
                                          dm_in bf_api_rpc_done_cb pfDone,
                                          dm_in bf__rpc_stream_collect_cb pfArrDone,
                                          dm_io void *pvUser)
{
  char aacPeers[BF_STREAM_RESUME_MAX_PEERS][64];
  uint32 u32PeerCnt = 0u;
  uint32 u32I = 0u;
  bf__rpc_stream_fanout_ctx_st *pstF = NULL;

  u32PeerCnt = bf__rpc_stream_collect_busy_peers(aacPeers, BF_STREAM_RESUME_MAX_PEERS);
  if (0u == u32PeerCnt)
  {
    return DM_FALSE;
  }
  pstF = (bf__rpc_stream_fanout_ctx_st *)dm_calloc_tag(1u, sizeof(*pstF), BF_RPC_MEM_TAG);
  if (NULL == pstF)
  {
    return DM_FALSE;
  }
  pstF->pfDone = pfDone;
  pstF->pfArrDone = pfArrDone;
  pstF->pvUser = pvUser;
  bf__jbuf_init(&pstF->stArr, uLocalLen + 512u);
  bf__jbuf_append(&pstF->stArr, "[");
  if ((NULL != pcLocalSnap) && (uLocalLen > 2u) && ('[' == pcLocalSnap[0]) &&
      (']' == pcLocalSnap[uLocalLen - 1u]))
  {
    bf__jbuf_append_n(&pstF->stArr, pcLocalSnap + 1u, uLocalLen - 2u);
    pstF->bHasItem = DM_TRUE;
  }
  pstF->u32Pending = u32PeerCnt + 1u;
  for (u32I = 0u; u32I < u32PeerCnt; u32I++)
  {
    int iRc = bf_svc_sync_rpc_call_peer_checked(aacPeers[u32I], BF_RPC_CHAT_STREAM_RESUME, 0u, "{}",
                                                2u, BF_STREAM_FANOUT_TIMEOUT_MS,
                                                bf__rpc_stream_fanout_one_done, pstF);
    if (DM_OK != iRc)
    {
      pstF->u32Pending--;
    }
  }
  bf__rpc_stream_fanout_one_done(DM_FAILD, NULL, 0u, pstF);
  return DM_TRUE;
}

bool_t bf__rpc_stream_collect_all_async(dm_in const char *pcLocalSnap, dm_in size_t uLocalLen,
                                        dm_in bf__rpc_stream_collect_cb pfDone, dm_io void *pvUser)
{
  if (NULL == pfDone)
  {
    return DM_FALSE;
  }
  return bf__rpc_stream_fanout_start(pcLocalSnap, uLocalLen, NULL, pfDone, pvUser);
}

static bool_t bf__rpc_stream_try_fanout(dm_in const char *pcLocalSnap, dm_in size_t uLocalLen,
                                        dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  return bf__rpc_stream_fanout_start(pcLocalSnap, uLocalLen, pfDone, NULL, pvUser);
}

static bool_t bf__rpc_stream_enrich_obj(dm_in const char *pcObj, dm_in size_t uLen,
                                        dm_io bf_jbuf_st *pstOut)
{
  dm_json_doc_t *pstDoc = NULL;
  char acConvUid[BF_CHAT_UID_CAP] = "";
  char acBotUid[BF_CHAT_UID_CAP] = "";
  bool_t bAddEv = DM_FALSE;
  bool_t bAddReason = DM_FALSE;
  bool_t bAddActive = DM_FALSE;
  bool_t bAddPlan = DM_FALSE;
  bool_t bAddAbort = DM_FALSE;
  bool_t bAddCont = DM_FALSE;
  size_t uEnd = uLen;
  bool_t bComma = DM_TRUE;
  int iErr = DM_OK;

  if ((NULL == pcObj) || (uLen < 2u) || ('{' != pcObj[0]))
    return DM_FALSE;
  while ((uEnd > 0u) && ((' ' == pcObj[uEnd - 1u]) || ('\t' == pcObj[uEnd - 1u]) ||
                         ('\r' == pcObj[uEnd - 1u]) || ('\n' == pcObj[uEnd - 1u])))
    uEnd--;
  if ((uEnd < 2u) || ('}' != pcObj[uEnd - 1u]))
    return DM_FALSE;
  pstDoc = dm_json_read(pcObj, uEnd, 524288u, &iErr);
  if (NULL != pstDoc)
  {
    const dm_json_val_t *pstR = dm_json_doc_root(pstDoc);
    const char *pcCurConv = dm_json_str(pstR, "/conv_uid", "");
    const char *pcCurBot = dm_json_str(pstR, "/bot_uid", "");
    int64 i64Cid = dm_json_int(pstR, "/conv_id", 0);
    int64 i64Bid = dm_json_int(pstR, "/bot_id", 0);
    if (('\0' == pcCurConv[0]) && (i64Cid > 0))
      (void)bf_chat_conv_get_uid_cached(i64Cid, acConvUid, sizeof(acConvUid));
    if (('\0' == pcCurBot[0]) && (i64Bid > 0))
      (void)bf_chat_bot_get_uid_cached(i64Bid, acBotUid, sizeof(acBotUid));
    bAddEv = (NULL == dm_json_obj_get(pstR, "event")) ? DM_TRUE : DM_FALSE;
    bAddReason = (NULL == dm_json_obj_get(pstR, "reason")) ? DM_TRUE : DM_FALSE;
    bAddActive = (NULL == dm_json_obj_get(pstR, "active")) ? DM_TRUE : DM_FALSE;
    bAddPlan = (NULL == dm_json_obj_get(pstR, "plan")) ? DM_TRUE : DM_FALSE;
    bAddAbort = (NULL == dm_json_obj_get(pstR, "abort_reason")) ? DM_TRUE : DM_FALSE;
    bAddCont = (NULL == dm_json_obj_get(pstR, "can_continue")) ? DM_TRUE : DM_FALSE;
    dm_json_doc_free(pstDoc);
  }
  bf__jbuf_init(pstOut, uEnd + 256u);
  if (('\0' == acConvUid[0]) && ('\0' == acBotUid[0]) && (DM_FALSE == bAddEv) &&
      (DM_FALSE == bAddReason) && (DM_FALSE == bAddActive) && (DM_FALSE == bAddPlan) &&
      (DM_FALSE == bAddAbort) && (DM_FALSE == bAddCont))
  {
    bf__jbuf_append_n(pstOut, pcObj, uEnd);
    return (DM_FALSE == pstOut->bOom) ? DM_TRUE : DM_FALSE;
  }
  if ((2u == uEnd) || ('{' == pcObj[uEnd - 2u]))
    bComma = DM_FALSE;
  bf__jbuf_append_n(pstOut, pcObj, uEnd - 1u);
  if ('\0' != acConvUid[0])
    (bf__jbuf_kv_str(pstOut, bComma, "conv_uid", acConvUid), bComma = DM_TRUE);
  if ('\0' != acBotUid[0])
    (bf__jbuf_kv_str(pstOut, bComma, "bot_uid", acBotUid), bComma = DM_TRUE);
  if (DM_TRUE == bAddEv)
    (bf__jbuf_kv_str(pstOut, bComma, "event", "turn_snapshot"), bComma = DM_TRUE);
  if (DM_TRUE == bAddReason)
    (bf__jbuf_kv_str(pstOut, bComma, "reason", "resume"), bComma = DM_TRUE);
  if (DM_TRUE == bAddActive)
    (bf__jbuf_kv_bool(pstOut, bComma, "active", DM_TRUE), bComma = DM_TRUE);
  if (DM_TRUE == bAddAbort)
    (bf__jbuf_kv_str(pstOut, bComma, "abort_reason", ""), bComma = DM_TRUE);
  if (DM_TRUE == bAddCont)
    (bf__jbuf_kv_bool(pstOut, bComma, "can_continue", DM_FALSE), bComma = DM_TRUE);
  if (DM_TRUE == bAddPlan)
  {
    if (DM_TRUE == bComma)
      bf__jbuf_append_n(pstOut, ",", 1u);
    bf__jbuf_append(pstOut, "\"plan\":[]");
  }
  bf__jbuf_append(pstOut, "}");
  if ((DM_TRUE == pstOut->bOom) || (NULL == pstOut->pcBuf) || (0u == pstOut->uLen))
  {
    bf__jbuf_fini(pstOut);
    return DM_FALSE;
  }
  return DM_TRUE;
}

bool_t bf__rpc_stream_enrich_array(dm_in const char *pcArr, dm_in size_t uLen,
                                   dm_io bf_jbuf_st *pstOut)
{
  size_t uP = bf_json_scan_skip_ws(pcArr, uLen, 0u);
  bool_t bComma = DM_FALSE;

  if ((NULL == pcArr) || (uP >= uLen) || ('[' != pcArr[uP]))
  {
    return DM_FALSE;
  }
  bf__jbuf_init(pstOut, uLen + 256u);
  bf__jbuf_append(pstOut, "[");
  uP = bf_json_scan_skip_ws(pcArr, uLen, uP + 1u);
  while ((uP < uLen) && (']' != pcArr[uP]))
  {
    size_t uEnd = 0u;
    if (DM_FALSE == bf__rpc_stream_scan_val(pcArr, uLen, uP, &uEnd))
    {
      bf__jbuf_fini(pstOut);
      return DM_FALSE;
    }
    if ('{' == pcArr[uP])
    {
      bf_jbuf_st stItem;
      memset(&stItem, 0, sizeof(stItem));
      if (DM_TRUE == bf__rpc_stream_enrich_obj(pcArr + uP, uEnd - uP, &stItem))
      {
        if (DM_TRUE == bComma)
        {
          bf__jbuf_append_n(pstOut, ",", 1u);
        }
        bf__jbuf_append_n(pstOut, stItem.pcBuf, stItem.uLen);
        bf__jbuf_fini(&stItem);
        bComma = DM_TRUE;
      }
    }
    uP = bf_json_scan_skip_ws(pcArr, uLen, uEnd);
    if ((uP < uLen) && (',' == pcArr[uP]))
    {
      uP = bf_json_scan_skip_ws(pcArr, uLen, uP + 1u);
    }
  }
  bf__jbuf_append(pstOut, "]");
  if ((DM_TRUE == pstOut->bOom) || (NULL == pstOut->pcBuf))
  {
    bf__jbuf_fini(pstOut);
    return DM_FALSE;
  }
  return DM_TRUE;
}

static int bf__rpc_h_chat_stream_resume(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                                        dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bool_t bIsPeer = (0u != (u32Role & DM_ROLE_PEER)) ? DM_TRUE : DM_FALSE;
  const char *pcConvUid = dm_json_str(pstRoot, "/conv_uid", "");
  const char *pcBotUid = dm_json_str(pstRoot, "/bot_uid", "");
  const char *pcTurnUid = dm_json_str(pstRoot, "/turn_uid", "");
  int64 i64ConvID = 0;
  int64 i64BotID = 0;
  char *pcSnap = NULL;
  size_t uSnapLen = 0u;
  int iRc = DM_NOT_FOUND;
  bf_jbuf_st stB;

  if ('\0' != pcConvUid[0])
  {
    i64ConvID = bf_chat_conv_find_id_by_uid_cached(pcConvUid);
    if (i64ConvID <= 0)
    {
      bf__jbuf_init(&stB, 96u);
      bf__jbuf_append(&stB, "{\"active\":false,\"active_stream\":null");
      bf__jbuf_kv_i64(&stB, DM_TRUE, "server_now_ms", bf_now_utc_ms());
      bf__jbuf_append(&stB, "}");
      bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
      return DM_OK;
    }
  }
  else if (DM_FALSE == bIsPeer)
  {
    i64ConvID = dm_json_int(pstRoot, "/conv_id", 0);
  }
  if ('\0' != pcBotUid[0])
  {
    i64BotID = bf_chat_bot_find_id_by_uid_cached(pcBotUid);
  }
  else if (DM_FALSE == bIsPeer)
  {
    i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  }

  if (NULL != g_stLocalRpc.stOpt.pfGetActiveStream)
  {
    iRc = g_stLocalRpc.stOpt.pfGetActiveStream(i64ConvID, i64BotID, &pcSnap, &uSnapLen,
                                               g_stLocalRpc.stOpt.pvActiveStreamUser);
  }
  if (i64ConvID > 0)
  {
    if ((DM_OK == iRc) && (NULL != pcSnap) && (uSnapLen > 0u) && ('{' == pcSnap[0]))
    {
      bf_jbuf_st stEnr;
      memset(&stEnr, 0, sizeof(stEnr));
      bf__jbuf_init(&stB, uSnapLen + 256u);
      bf__jbuf_append(&stB, "{\"active\":true,\"active_stream\":");
      if (DM_TRUE == bf__rpc_stream_enrich_obj(pcSnap, uSnapLen, &stEnr))
      {
        bf__jbuf_append_n(&stB, stEnr.pcBuf, stEnr.uLen);
        bf__jbuf_fini(&stEnr);
      }
      else
      {
        bf__jbuf_append_n(&stB, pcSnap, uSnapLen);
      }
      bf__jbuf_kv_i64(&stB, DM_TRUE, "server_now_ms", bf_now_utc_ms());
      bf__jbuf_append(&stB, "}");
      dm_free_tag(pcSnap);
      bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
      return DM_OK;
    }
    if (NULL != pcSnap)
    {
      dm_free_tag(pcSnap);
      pcSnap = NULL;
    }
    if ((DM_FALSE == bIsPeer) && (DM_TRUE == bf__rpc_stream_try_proxy_single(
                                                 i64ConvID, i64BotID, pcTurnUid, pfDone, pvUser)))
    {
      return DM_OK;
    }
    bf__jbuf_init(&stB, 96u);
    bf__jbuf_append(&stB, "{\"active\":false,\"active_stream\":null");
    bf__jbuf_kv_i64(&stB, DM_TRUE, "server_now_ms", bf_now_utc_ms());
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }

  {
    bf_jbuf_st stEnrArr;
    const char *pcLocalArr = NULL;
    size_t uLocalArrLen = 0u;
    memset(&stEnrArr, 0, sizeof(stEnrArr));
    if ((DM_OK == iRc) && (NULL != pcSnap) && (uSnapLen > 0u) && ('[' == pcSnap[0]))
    {
      if (DM_TRUE == bf__rpc_stream_enrich_array(pcSnap, uSnapLen, &stEnrArr))
      {
        pcLocalArr = stEnrArr.pcBuf;
        uLocalArrLen = stEnrArr.uLen;
      }
      else
      {
        pcLocalArr = pcSnap;
        uLocalArrLen = uSnapLen;
      }
    }
    if ((DM_FALSE == bIsPeer) &&
        (DM_TRUE == bf__rpc_stream_try_fanout(pcLocalArr, uLocalArrLen, pfDone, pvUser)))
    {
      bf__jbuf_fini(&stEnrArr);
      if (NULL != pcSnap)
      {
        dm_free_tag(pcSnap);
      }
      return DM_OK;
    }
    bf__jbuf_init(&stB, uLocalArrLen + 128u);
    bf__jbuf_append(&stB, "{\"active_streams\":");
    if ((NULL != pcLocalArr) && (uLocalArrLen > 0u))
    {
      bf__jbuf_append_n(&stB, pcLocalArr, uLocalArrLen);
    }
    else
    {
      bf__jbuf_append(&stB, "[]");
    }
    bf__jbuf_kv_i64(&stB, DM_TRUE, "server_now_ms", bf_now_utc_ms());
    bf__jbuf_append(&stB, "}");
    bf__jbuf_fini(&stEnrArr);
    if (NULL != pcSnap)
    {
      dm_free_tag(pcSnap);
    }
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
}

static void bf__rpc_on_handoff_status(dm_in int iRc, dm_in const bf_chat_handoff_status_st *pstSt,
                                      dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;

  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstSt))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "bot_id", pstSt->i64BotID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "conv_id", pstSt->i64ConvID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "watermark_zone",
                  ('\0' != pstSt->acWatermarkZone[0]) ? pstSt->acWatermarkZone : "GREEN");
  bf__jbuf_kv_u64(&stB, DM_TRUE, "compact_count", pstSt->u32CompactCount);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "handoff_count", pstSt->u32HandoffCount);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "last_handoff_ms", pstSt->i64LastHandoffMs);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "last_compact_ms", pstSt->i64LastCompactMs);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "last_context_pct", pstSt->u32LastContextPct);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "high_pct_streak", pstSt->u32HighPctStreak);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "turns_since_handoff", pstSt->u32TurnsSinceHandoff);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "hourly_count", pstSt->u32HourlyCount);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "same_blocker_streak", pstSt->u32SameBlockerStreak);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "circuit_open", pstSt->bCircuitOpen);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "pending_after_turn", pstSt->bPendingAfterTurn);
  bf__jbuf_kv_str(&stB, DM_TRUE, "old_sess", pstSt->acOldSessID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "summary", pstSt->acSummary);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "redline_rev", pstSt->stRedline.u64Rev);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "redline_updated_ms", pstSt->stRedline.i64UpdatedMs);
  bf__jbuf_kv_str(&stB, DM_TRUE, "redline_source", pstSt->stRedline.acSource);
  bf__jbuf_append(&stB, ",\"redlines\":[");
  {
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < pstSt->stRedline.u32ItemCount; u32I++)
    {
      if (u32I > 0u)
      {
        bf__jbuf_append_n(&stB, ",", 1u);
      }
      bf__jbuf_append_jstr(&stB, pstSt->stRedline.aacItems[u32I]);
    }
  }
  bf__jbuf_append(&stB, "]}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static int bf__rpc_h_chat_handoff_status(dm_in const dm_json_val_t *pstRoot,
                                         dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = NULL;
  int64 i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  int64 i64ConvID = dm_json_int(pstRoot, "/conv_id", 0);
  int iRc = DM_OK;

  pstW = (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if (NULL == pstW)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "out of memory");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;
  iRc = bf_chat_handoff_status_get(i64BotID, i64ConvID, bf__rpc_on_handoff_status, pstW);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
  }
  return iRc;
}

static void bf__rpc_on_redline_set(dm_in int iRc, dm_in const bf_chat_redline_state_st *pstState,
                                   dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  uint32 u32I = 0u;

  if (NULL == pstW)
  {
    return;
  }
  if (BF_CHAT_E_REDLINE_CONFLICT == iRc)
  {
    char acMsg[128];
    uint64 u64CurRev = (NULL != pstState) ? pstState->u64Rev : 0u;
    (void)snprintf(acMsg, sizeof(acMsg), "redline version conflict: current_rev=%llu",
                   (unsigned long long)u64CurRev);
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, BF_CHAT_E_REDLINE_CONFLICT, acMsg);
    dm_free_tag(pstW);
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstState))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "bot_id", pstState->i64BotID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "conv_id", pstState->i64ConvID);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "redline_rev", pstState->u64Rev);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "redline_updated_ms", pstState->i64UpdatedMs);
  bf__jbuf_kv_str(&stB, DM_TRUE, "redline_source", pstState->acSource);
  bf__jbuf_append(&stB, ",\"redlines\":[");
  for (u32I = 0u; u32I < pstState->u32ItemCount; u32I++)
  {
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__jbuf_append_jstr(&stB, pstState->aacItems[u32I]);
  }
  bf__jbuf_append(&stB, "]}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static int bf__rpc_h_chat_redline_set(dm_in const dm_json_val_t *pstRoot,
                                      dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = NULL;
  bf_chat_redline_set_in_st stIn;
  const char *apcItems[BF_CHAT_REDLINE_MAX_ITEMS];
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  stIn.i64ConvID = dm_json_int(pstRoot, "/conv_id", 0);
  if ((stIn.i64BotID <= 0) || (stIn.i64ConvID <= 0))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "bot_id and conv_id are required");
    return DM_INVALID;
  }
  for (u32I = 0u; u32I <= BF_CHAT_REDLINE_MAX_ITEMS; u32I++)
  {
    char acPtr[32];
    const char *pcItem = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/redlines/%u", (unsigned)u32I);
    pcItem = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcItem)
    {
      break;
    }
    if (u32I >= BF_CHAT_REDLINE_MAX_ITEMS)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_RANGE, "redlines exceeds max 16 items");
      return DM_RANGE;
    }
    apcItems[u32Cnt++] = pcItem;
  }
  stIn.u64ExpectedRev = dm_json_u64(pstRoot, "/expected_rev", 0u);
  stIn.bForceReplace = dm_json_bool(pstRoot, "/force_replace", DM_TRUE);
  stIn.bSupersedeOldSummary = dm_json_bool(pstRoot, "/supersede_old_summary", DM_FALSE);
  stIn.pcSourceOpt = dm_json_str(pstRoot, "/source", "rpc");
  stIn.ppcItems = (u32Cnt > 0u) ? apcItems : NULL;
  stIn.u32ItemCount = u32Cnt;
  stIn.pcStateFileOpt = dm_json_str(pstRoot, "/state_file", NULL);
  stIn.pcHandoffFileOpt = dm_json_str(pstRoot, "/handoff_file", NULL);
  stIn.pcWorkDirOpt = dm_json_str(pstRoot, "/work_dir", NULL);

  pstW = (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if (NULL == pstW)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "out of memory");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;
  iRc = bf_chat_redline_set(&stIn, bf__rpc_on_redline_set, pstW);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
  }
  return iRc;
}

int bf__rpc_dispatch_chat_stream(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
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
  case BF_RPC_CHAT_STREAM_RESUME:
    iRc = bf__rpc_h_chat_stream_resume(u32Role, pstRoot, pfDone, pvUser);
    break;
  case BF_RPC_CHAT_HANDOFF_STATUS:
    iRc = bf__rpc_h_chat_handoff_status(pstRoot, pfDone, pvUser);
    break;
  case BF_RPC_CHAT_REDLINE_SET:
    iRc = bf__rpc_h_chat_redline_set(pstRoot, pfDone, pvUser);
    break;
  default:
    bf__rpc_emit_err(pfDone, pvUser, DM_LINK_ERR_NOT_FOUND, "chat stream rpc not found");
    iRc = DM_LINK_ERR_NOT_FOUND;
    break;
  }

  dm_json_doc_free(pstDoc);
  return iRc;
}
