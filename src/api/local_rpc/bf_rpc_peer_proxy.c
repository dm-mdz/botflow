/**
 ******************************************************************************
 * @file    bf_rpc_peer_proxy.c
 * @brief   BF-337 跨设备 Channel 2 (BF_CHAN_ID_RPC) 透明代理转发层：
 *          审批 CAS 抢答、跨机终端/工具、跨机 Bot 轮次派发与跨机远程桌面。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.local_rpc.proxy"

#include "bf_rpc_priv.h"
#include "bf_rpc_proxy_voice.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_wire_gen.h"

#include <dm/crypto.h>
#include <dm/frame.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_RPC_REMOTE_TERM_MAX 32u
#define BF_RPC_REMOTE_TERM_BASE 65536u
#define BF_RPC_PEER_TIMEOUT_MS 12000u

typedef struct bf__rpc_remote_term
{
  bool_t bUsed;
  uint32 u32ProxyTermID;
  uint32 u32RemoteTermID;
  char acTargetDev[64];
} bf__rpc_remote_term_st;

typedef struct bf__rpc_peer_fwd_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
  bool_t bWrapTermOpen;
  int iAsyncTransportErrOpt;
  const char *pcErrMsg;
  char acTargetDev[64];
} bf__rpc_peer_fwd_ctx_st;

static bf__rpc_remote_term_st g_astRemoteTerms[BF_RPC_REMOTE_TERM_MAX];
static uint32 g_u32NextProxyTermID = BF_RPC_REMOTE_TERM_BASE;

static bf__rpc_remote_term_st *bf__px_find_term(dm_in uint32 u32ProxyID)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_RPC_REMOTE_TERM_MAX; u32I++)
  {
    if ((DM_TRUE == g_astRemoteTerms[u32I].bUsed) &&
        (g_astRemoteTerms[u32I].u32ProxyTermID == u32ProxyID))
    {
      return &g_astRemoteTerms[u32I];
    }
  }
  return NULL;
}

static uint32 bf__px_alloc_term(dm_in const char *pcTargetDev, dm_in uint32 u32RemoteID)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_RPC_REMOTE_TERM_MAX; u32I++)
  {
    if (DM_FALSE == g_astRemoteTerms[u32I].bUsed)
    {
      uint32 u32Pid = g_u32NextProxyTermID++;
      if (u32Pid < BF_RPC_REMOTE_TERM_BASE)
      {
        u32Pid = BF_RPC_REMOTE_TERM_BASE;
        g_u32NextProxyTermID = BF_RPC_REMOTE_TERM_BASE + 1u;
      }
      memset(&g_astRemoteTerms[u32I], 0, sizeof(g_astRemoteTerms[u32I]));
      g_astRemoteTerms[u32I].bUsed = DM_TRUE;
      g_astRemoteTerms[u32I].u32ProxyTermID = u32Pid;
      g_astRemoteTerms[u32I].u32RemoteTermID = u32RemoteID;
      bf_str_copy(g_astRemoteTerms[u32I].acTargetDev, sizeof(g_astRemoteTerms[u32I].acTargetDev),
                  pcTargetDev);
      return u32Pid;
    }
  }
  return 0u;
}

void bf__rpc_peer_proxy_fini(void)
{
  memset(g_astRemoteTerms, 0, sizeof(g_astRemoteTerms));
  bf__rpc_preview_proxy_fini();
  bf__rpc_proxy_voice_fini();
}

bool_t bf__rpc_peer_proxy_find_proxy_term(dm_in const char *pcSrcPeerID,
                                          dm_in uint32 u32RemoteTermID,
                                          dm_out uint32 *pu32ProxyTermOut)
{
  uint32 u32I = 0u;
  if ((NULL == pcSrcPeerID) || ('\0' == pcSrcPeerID[0]) || (0u == u32RemoteTermID) ||
      (NULL == pu32ProxyTermOut))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_RPC_REMOTE_TERM_MAX; u32I++)
  {
    if ((DM_TRUE == g_astRemoteTerms[u32I].bUsed) &&
        (g_astRemoteTerms[u32I].u32RemoteTermID == u32RemoteTermID) &&
        (0 == strcmp(g_astRemoteTerms[u32I].acTargetDev, pcSrcPeerID)))
    {
      *pu32ProxyTermOut = g_astRemoteTerms[u32I].u32ProxyTermID;
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

void bf__rpc_peer_proxy_remove_proxy_term(dm_in uint32 u32ProxyTermID)
{
  bf__rpc_remote_term_st *pstM = bf__px_find_term(u32ProxyTermID);
  if (NULL != pstM)
  {
    memset(pstM, 0, sizeof(*pstM));
  }
}

void bf__rpc_peer_proxy_on_peer_lost(dm_in const char *pcPeerID)
{
  uint32 u32I = 0u;
  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return;
  }
  bf__rpc_preview_proxy_on_peer_lost(pcPeerID);
  bf__rpc_proxy_voice_on_peer_lost(pcPeerID);
  for (u32I = 0u; u32I < BF_RPC_REMOTE_TERM_MAX; u32I++)
  {
    if ((DM_TRUE == g_astRemoteTerms[u32I].bUsed) &&
        (0 == strcmp(g_astRemoteTerms[u32I].acTargetDev, pcPeerID)))
    {
      char acExit[128];
      int iN = snprintf(acExit, sizeof(acExit), "{\"term_id\":%u,\"exited\":true,\"exit_code\":-1}",
                        (unsigned)g_astRemoteTerms[u32I].u32ProxyTermID);
      memset(&g_astRemoteTerms[u32I], 0, sizeof(g_astRemoteTerms[u32I]));
      if ((iN > 0) && ((size_t)iN < sizeof(acExit)))
      {
        (void)push_emit(BF_TOPIC_TERM_STREAM, "term.exit", acExit, (uint32)iN);
      }
    }
  }
}

static void bf__px_on_peer_resp(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                                dm_io void *pvUser)
{
  bf__rpc_peer_fwd_ctx_st *pstC = (bf__rpc_peer_fwd_ctx_st *)pvUser;
  if (NULL == pstC)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    if ((NULL != pcRespJson) && (uRespLen > 0u) && ('{' == pcRespJson[0]))
    {
      bf__rpc_emit_done(pstC->pfDone, pstC->pvUser, iRc, pcRespJson, uRespLen);
    }
    else
    {
      int iEffRc = (0 != pstC->iAsyncTransportErrOpt) ? pstC->iAsyncTransportErrOpt : iRc;
      const char *pcMsg = (NULL != pstC->pcErrMsg) ? pstC->pcErrMsg : "remote peer rpc failed";
      bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iEffRc, pcMsg);
    }
    dm_free_tag(pstC);
    return;
  }
  if ((DM_TRUE == pstC->bWrapTermOpen) && (NULL != pcRespJson) && (uRespLen > 0u))
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstD = dm_json_read(pcRespJson, uRespLen, 16384u, &iErr);
    if (NULL != pstD)
    {
      const dm_json_val_t *pstR = dm_json_doc_root(pstD);
      uint32 u32RemoteTid = (uint32)dm_json_u64(pstR, "/term_id", 0u);
      int64 i64Pid = dm_json_int(pstR, "/pid", 0);
      dm_json_doc_free(pstD);
      if (u32RemoteTid > 0u)
      {
        uint32 u32ProxyTid = bf__px_alloc_term(pstC->acTargetDev, u32RemoteTid);
        bf_jbuf_st stB;
        bf__jbuf_init(&stB, 192u);
        bf__jbuf_append(&stB, "{");
        bf__jbuf_kv_u64(&stB, DM_FALSE, "term_id", (uint64)u32ProxyTid);
        bf__jbuf_kv_u64(&stB, DM_TRUE, "remote_term_id", (uint64)u32RemoteTid);
        bf__jbuf_kv_i64(&stB, DM_TRUE, "pid", i64Pid);
        bf__jbuf_kv_str(&stB, DM_TRUE, "device_id", pstC->acTargetDev);
        bf__jbuf_append(&stB, "}");
        bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
        dm_free_tag(pstC);
        return;
      }
    }
  }
  bf__rpc_emit_done(pstC->pfDone, pstC->pvUser, DM_OK,
                    (NULL != pcRespJson) ? pcRespJson : "{\"ok\":true}",
                    (NULL != pcRespJson) ? uRespLen : 11u);
  dm_free_tag(pstC);
}

static bool_t bf__px_is_remote_dev(dm_in const char *pcDev);

static int bf__px_forward_impl(dm_in const bf_rpc_fwd_opt_st *pstOpt, dm_in bool_t bWrapTermOpen,
                               dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf__rpc_peer_fwd_ctx_st *pstC = NULL;
  const char *pcJson = NULL;
  size_t uLen = 0u;
  uint32 u32EffMs = 0u;
  const char *pcErrMsg = NULL;
  bool_t bUsePrimary = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstOpt) || (0u == pstOpt->u32LinkID))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "invalid forward opt");
    return DM_INVALID;
  }
  pstC = (bf__rpc_peer_fwd_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pcErrMsg = ((NULL != pstOpt->pcErrMsgOpt) && ('\0' != pstOpt->pcErrMsgOpt[0]))
                 ? pstOpt->pcErrMsgOpt
                 : "remote peer rpc failed";
  pcJson = (NULL != pstOpt->pcReqJson) ? pstOpt->pcReqJson : "{}";
  uLen = (NULL != pstOpt->pcReqJson) ? pstOpt->uReqLen : 2u;
  u32EffMs = (pstOpt->u32TimeoutMs > 0u) ? pstOpt->u32TimeoutMs : BF_RPC_PEER_TIMEOUT_MS;
  bUsePrimary = ((NULL == pstOpt->pcTargetDevOpt) || ('\0' == pstOpt->pcTargetDevOpt[0]))
                    ? DM_TRUE
                    : DM_FALSE;

  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;
  pstC->bWrapTermOpen = bWrapTermOpen;
  pstC->iAsyncTransportErrOpt = pstOpt->iAsyncTransportErrOpt;
  pstC->pcErrMsg = pcErrMsg;
  if (DM_FALSE == bUsePrimary)
  {
    bf_str_copy(pstC->acTargetDev, sizeof(pstC->acTargetDev), pstOpt->pcTargetDevOpt);
    iRc = bf_svc_sync_rpc_call_peer_checked(pstOpt->pcTargetDevOpt, pstOpt->u32LinkID,
                                            pstOpt->u8FrameFlags, pcJson, uLen, u32EffMs,
                                            bf__px_on_peer_resp, pstC);
  }
  else
  {
    iRc = bf_svc_sync_rpc_call_primary(pstOpt->u32LinkID, pstOpt->u8FrameFlags, pcJson, uLen,
                                       u32EffMs, bf__px_on_peer_resp, pstC);
  }
  if (DM_OK != iRc)
  {
    int iEffRc = iRc;
    const char *pcMsg = ((NULL != pstOpt->pcErrMsgOpt) && ('\0' != pstOpt->pcErrMsgOpt[0]))
                            ? pstOpt->pcErrMsgOpt
                            : "remote device unreachable";
    bool_t bOffline = DM_FALSE;
    dm_free_tag(pstC);
    if (DM_NOT_FOUND == iRc)
    {
      bOffline = DM_TRUE;
    }
    else if ((DM_INVALID == iRc) &&
             ((DM_TRUE == bUsePrimary) ||
              (DM_TRUE == bf__px_is_remote_dev(pstOpt->pcTargetDevOpt))) &&
             (DM_FALSE == bf_svc_sync_has_authed_peer(bUsePrimary ? NULL : pstOpt->pcTargetDevOpt)))
    {
      bOffline = DM_TRUE;
    }
    if ((DM_TRUE == bOffline) && (0 != pstOpt->iOfflineErrOpt))
    {
      iEffRc = pstOpt->iOfflineErrOpt;
      if ((NULL != pstOpt->pcOfflineMsgOpt) && ('\0' != pstOpt->pcOfflineMsgOpt[0]))
      {
        pcMsg = pstOpt->pcOfflineMsgOpt;
      }
    }
    else if ((DM_ALLOC != iRc) && (DM_UNSUPPORTED != iRc) && (0 != pstOpt->iAsyncTransportErrOpt))
    {
      iEffRc = pstOpt->iAsyncTransportErrOpt;
      pcMsg = pcErrMsg;
    }
    bf__rpc_emit_err(pfDone, pvUser, iEffRc, pcMsg);
    return iEffRc;
  }
  return DM_OK;
}

int bf__rpc_proxy_forward(dm_in const bf_rpc_fwd_opt_st *pstOpt, dm_in bf_api_rpc_done_cb pfDone,
                          dm_io void *pvUser)
{
  return bf__px_forward_impl(pstOpt, DM_FALSE, pfDone, pvUser);
}

static int bf__px_forward(dm_in const char *pcTargetDev, dm_in uint32 u32LinkID,
                          dm_in uint8 u8FrameFlags, dm_in const char *pcReqJson,
                          dm_in size_t uReqLen, dm_in bool_t bWrapTermOpen,
                          dm_in uint32 u32TimeoutMs, dm_in bf_api_rpc_done_cb pfDone,
                          dm_io void *pvUser)
{
  bf_rpc_fwd_opt_st stOpt;
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcTargetDevOpt = pcTargetDev;
  stOpt.u32LinkID = u32LinkID;
  stOpt.u8FrameFlags = u8FrameFlags;
  stOpt.pcReqJson = pcReqJson;
  stOpt.uReqLen = uReqLen;
  stOpt.u32TimeoutMs = u32TimeoutMs;
  return bf__px_forward_impl(&stOpt, bWrapTermOpen, pfDone, pvUser);
}

static bool_t bf__px_is_remote_dev(dm_in const char *pcDev)
{
  return ((NULL != pcDev) && ('\0' != pcDev[0]) && (0 != strcmp(pcDev, "local")) &&
          (0 != strcmp(pcDev, g_stLocalRpc.acLocalDeviceID)))
             ? DM_TRUE
             : DM_FALSE;
}

/* ======================== 1. 跨机审批 CAS 抢答代理 ======================== */

bool_t bf__rpc_try_proxy_todo_answer(dm_in const dm_json_val_t *pstRoot,
                                     dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                     dm_out int *piRcOut)
{
  bf_cluster_status_st stSt;
  const char *pcTodoID = dm_json_str(pstRoot, "/todo_id", "");

  if (('\0' == pcTodoID[0]) || (DM_OK != bf_cluster_status_get(&stSt)))
  {
    return DM_FALSE;
  }
  /* 从机始终转发到集群主设备（权威 CAS 裁判），确保跨多端并发抢答严格原子唯一赢者 */
  if ((BF_CROLE_PRIMARY != stSt.eRole) &&
      (DM_TRUE == bf__px_is_remote_dev(stSt.acPrimaryDeviceID)) &&
      (DM_TRUE == bf_svc_sync_has_authed_peer(stSt.acPrimaryDeviceID)))
  {
    bf_jbuf_st stB;
    int64 i64ActorBot = dm_json_int(pstRoot, "/actor_bot_id", 0);
    char acActorUid[64] = "";
    bf__jbuf_init(&stB, 256u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_str(&stB, DM_FALSE, "todo_id", pcTodoID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "action", dm_json_str(pstRoot, "/action", ""));
    bf__jbuf_kv_str(&stB, DM_TRUE, "answer_json", dm_json_str(pstRoot, "/answer_json", "{}"));
    bf__jbuf_kv_str(&stB, DM_TRUE, "ref_id", dm_json_str(pstRoot, "/ref_id", ""));
    bf__jbuf_kv_str(&stB, DM_TRUE, "note", dm_json_str(pstRoot, "/note", ""));
    bf__jbuf_kv_bool(&stB, DM_TRUE, "is_human", dm_json_bool(pstRoot, "/is_human", DM_TRUE));
    bf__jbuf_kv_i64(&stB, DM_TRUE, "actor_bot_id", i64ActorBot);
    if ((i64ActorBot > 0) &&
        (DM_OK == bf_chat_bot_get_uid_cached(i64ActorBot, acActorUid, sizeof(acActorUid))) &&
        ('\0' != acActorUid[0]))
    {
      bf__jbuf_kv_str(&stB, DM_TRUE, "actor_bot_uid", acActorUid);
    }
    bf__jbuf_append(&stB, "}");
    *piRcOut = bf__px_forward(stSt.acPrimaryDeviceID, BF_RPC_DEV_SEC_TODO_PROXY_ANSWER, 0u,
                              (NULL != stB.pcBuf) ? stB.pcBuf : "{}", stB.uLen, DM_FALSE,
                              BF_RPC_PEER_TIMEOUT_MS, pfDone, pvUser);
    bf__jbuf_fini(&stB);
    return DM_TRUE;
  }
  return DM_FALSE;
}

bool_t bf__rpc_try_proxy_decision_answer(dm_in const dm_json_val_t *pstRoot,
                                         dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                         dm_out int *piRcOut)
{
  bf_cluster_status_st stSt;
  const char *pcDecUid = NULL;
  bf_jbuf_st stB;

  *piRcOut = DM_OK;
  if ((NULL == pstRoot) || (DM_OK != bf_cluster_status_get(&stSt)))
  {
    return DM_FALSE;
  }
  if ((BF_CROLE_STANDALONE == stSt.eRole) || (BF_CROLE_PRIMARY == stSt.eRole))
  {
    return DM_FALSE;
  }
  pcDecUid = dm_json_str(pstRoot, "/decision_uid", "");
  if ('\0' == pcDecUid[0])
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "decision_uid required");
    *piRcOut = DM_INVALID;
    return DM_TRUE;
  }
  if ((DM_FALSE == bf__px_is_remote_dev(stSt.acPrimaryDeviceID)) ||
      (DM_FALSE == bf_svc_sync_has_authed_peer(stSt.acPrimaryDeviceID)))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_CLUSTER_E_DEVICE_OFFLINE, "primary device offline");
    *piRcOut = BF_CLUSTER_E_DEVICE_OFFLINE;
    return DM_TRUE;
  }
  bf__jbuf_init(&stB, 384u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_str(&stB, DM_FALSE, "decision_uid", pcDecUid);
  bf__jbuf_kv_str(&stB, DM_TRUE, "opt", dm_json_str(pstRoot, "/opt", ""));
  bf__jbuf_kv_str(&stB, DM_TRUE, "note", dm_json_str(pstRoot, "/note", ""));
  bf__jbuf_append(&stB, "}");
  *piRcOut = bf__px_forward(stSt.acPrimaryDeviceID, BF_RPC_TASK_DECISION_ANSWER, 0u,
                            (NULL != stB.pcBuf) ? stB.pcBuf : "{}", stB.uLen, DM_FALSE,
                            BF_RPC_PEER_TIMEOUT_MS, pfDone, pvUser);
  bf__jbuf_fini(&stB);
  return DM_TRUE;
}

bool_t bf__rpc_try_proxy_voice_asr(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                   dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                   dm_in size_t uReqLen, dm_in bf_api_rpc_done_cb pfDone,
                                   dm_io void *pvUser, dm_out int *piRcOut)
{
  return bf__rpc_proxy_voice_try(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pfDone, pvUser,
                                 piRcOut);
}

#define BF_PX_ATTACH_CHUNK_B64 (768u * 1024u)
#define BF_PX_ATTACH_TMO_MS 30000u
#define BF_PX_ATTACH_B64_MAX (22u * 1024u * 1024u)

typedef struct bf__px_attach_chunk_ctx
{
  char acTargetDev[BF_CLUSTER_DEV_ID_CAP];
  char acUploadID[33];
  char acFileName[256];
  char acMimeType[128];
  char acAttachID[128];
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  char *pcB64;
  size_t uB64Len;
  uint32 u32ChunkIdx;
  uint32 u32ChunkTotal;
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__px_attach_chunk_ctx_st;

static void bf__px_attach_chunk_free(dm_io bf__px_attach_chunk_ctx_st *pstC)
{
  if (NULL != pstC)
  {
    if (NULL != pstC->pcB64)
    {
      dm_free_tag(pstC->pcB64);
    }
    dm_free_tag(pstC);
  }
}

static void bf__px_attach_chunk_on_resp(dm_in int iRc, dm_in const char *pcRespJson,
                                        dm_in size_t uRespLen, dm_io void *pvUser);

static int bf__px_attach_send_chunk(dm_io bf__px_attach_chunk_ctx_st *pstC)
{
  size_t uOff = (size_t)pstC->u32ChunkIdx * BF_PX_ATTACH_CHUNK_B64;
  size_t uRem = (uOff < pstC->uB64Len) ? (pstC->uB64Len - uOff) : 0u;
  size_t uSlice = (uRem > BF_PX_ATTACH_CHUNK_B64) ? BF_PX_ATTACH_CHUNK_B64 : uRem;
  bf_jbuf_st stReq;
  int iRc = DM_OK;

  bf__jbuf_init(&stReq, uSlice + 512u);
  bf__jbuf_append(&stReq, "{");
  bf__jbuf_kv_str(&stReq, DM_FALSE, "upload_id", pstC->acUploadID);
  bf__jbuf_kv_u64(&stReq, DM_TRUE, "chunk_idx", (uint64)pstC->u32ChunkIdx);
  bf__jbuf_kv_u64(&stReq, DM_TRUE, "chunk_total", (uint64)pstC->u32ChunkTotal);
  bf__jbuf_kv_str(&stReq, DM_TRUE, "file_name", pstC->acFileName);
  bf__jbuf_kv_str(&stReq, DM_TRUE, "mime_type", pstC->acMimeType);
  bf__jbuf_kv_str(&stReq, DM_TRUE, "attachment_id", pstC->acAttachID);
  bf__jbuf_kv_i64(&stReq, DM_TRUE, "proj_id", pstC->i64ProjID);
  bf__jbuf_kv_i64(&stReq, DM_TRUE, "bot_id", pstC->i64BotID);
  bf__jbuf_kv_i64(&stReq, DM_TRUE, "conv_id", pstC->i64ConvID);
  bf__jbuf_append(&stReq, ",\"content_b64\":\"");
  bf__jbuf_append_n(&stReq, pstC->pcB64 + uOff, uSlice);
  bf__jbuf_append(&stReq, "\"}");
  if ((DM_TRUE == stReq.bOom) || (NULL == stReq.pcBuf))
  {
    bf__jbuf_fini(&stReq);
    return DM_ALLOC;
  }
  iRc = bf_svc_sync_rpc_call_peer_checked(pstC->acTargetDev, BF_RPC_TOOL_ATTACHMENT_SAVE, 0u,
                                          stReq.pcBuf, stReq.uLen, BF_PX_ATTACH_TMO_MS,
                                          bf__px_attach_chunk_on_resp, pstC);
  bf__jbuf_fini(&stReq);
  return iRc;
}

static void bf__px_attach_chunk_on_resp(dm_in int iRc, dm_in const char *pcRespJson,
                                        dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__px_attach_chunk_ctx_st *pstC = (bf__px_attach_chunk_ctx_st *)pvUser;
  int iErr = DM_OK;
  bool_t bOk = DM_FALSE;

  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pcRespJson) || (0u == uRespLen))
  {
    int iOutRc = (DM_NOT_FOUND == iRc) ? BF_CLUSTER_E_DEVICE_OFFLINE
                                       : ((DM_OK != iRc) ? iRc : BF_CLUSTER_E_DEVICE_OFFLINE);
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iOutRc, "remote attachment chunk failed");
    bf__px_attach_chunk_free(pstC);
    return;
  }
  {
    dm_json_doc_t *pstD = dm_json_read(pcRespJson, uRespLen, 65536u, &iErr);
    if (NULL != pstD)
    {
      bOk = dm_json_bool(dm_json_doc_root(pstD), "/ok", DM_FALSE);
      dm_json_doc_free(pstD);
    }
  }
  if (DM_FALSE == bOk)
  {
    bf__rpc_emit_done(pstC->pfDone, pstC->pvUser, DM_FAILD, pcRespJson, uRespLen);
    bf__px_attach_chunk_free(pstC);
    return;
  }
  if ((pstC->u32ChunkIdx + 1u) < pstC->u32ChunkTotal)
  {
    pstC->u32ChunkIdx++;
    iErr = bf__px_attach_send_chunk(pstC);
    if (DM_OK != iErr)
    {
      int iOutRc = (DM_NOT_FOUND == iErr) ? BF_CLUSTER_E_DEVICE_OFFLINE : iErr;
      bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iOutRc, "remote attachment chunk send failed");
      bf__px_attach_chunk_free(pstC);
    }
    return;
  }
  bf__rpc_emit_done(pstC->pfDone, pstC->pvUser, DM_OK, pcRespJson, uRespLen);
  bf__px_attach_chunk_free(pstC);
}

static bool_t bf__px_resolve_attach_target(dm_in const dm_json_val_t *pstRoot,
                                           dm_out char *pcTargetOut, dm_in size_t uTargetCap,
                                           dm_out bool_t *pbMustFailOfflineOut)
{
  const char *pcExplicit = dm_json_str(pstRoot, "/target_device_id", "");
  const char *pcBotUid = dm_json_str(pstRoot, "/bot_uid", "");
  int64 i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  bf_cluster_status_st stSt;

  pcTargetOut[0] = '\0';
  *pbMustFailOfflineOut = DM_FALSE;
  if ('\0' != pcExplicit[0])
  {
    if (DM_TRUE == bf__px_is_remote_dev(pcExplicit))
    {
      bf_str_copy(pcTargetOut, uTargetCap, pcExplicit);
      return DM_TRUE;
    }
    return DM_FALSE;
  }
  if ((i64BotID <= 0) && ('\0' != pcBotUid[0]))
  {
    i64BotID = bf_chat_bot_find_id_by_uid_cached(pcBotUid);
  }
  if (i64BotID > 0)
  {
    char acExec[BF_CLUSTER_DEV_ID_CAP] = "";
    int64 i64Epoch = 0;
    if ((DM_OK ==
         bf_chat_bot_get_exec_info(i64BotID, acExec, sizeof(acExec), &i64Epoch, NULL, 0u)) &&
        (DM_TRUE == bf__px_is_remote_dev(acExec)))
    {
      bf_str_copy(pcTargetOut, uTargetCap, acExec);
      return DM_TRUE;
    }
  }
  memset(&stSt, 0, sizeof(stSt));
  if ((DM_OK == bf_cluster_status_get(&stSt)) && (BF_CROLE_STANDALONE != stSt.eRole) &&
      (BF_CROLE_PRIMARY != stSt.eRole))
  {
    if (DM_TRUE == bf__px_is_remote_dev(stSt.acPrimaryDeviceID))
    {
      bf_str_copy(pcTargetOut, uTargetCap, stSt.acPrimaryDeviceID);
      return DM_TRUE;
    }
    *pbMustFailOfflineOut = DM_TRUE;
    return DM_TRUE;
  }
  return DM_FALSE;
}

static int bf__px_start_attach_chunked(dm_in const char *pcTargetDev,
                                       dm_in const dm_json_val_t *pstRoot,
                                       dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  const char *pcB64 = dm_json_str(pstRoot, "/content_b64", NULL);
  const char *pcName = dm_json_str(
      pstRoot, "/file_name", dm_json_str(pstRoot, "/name", dm_json_str(pstRoot, "/file_path", "")));
  const char *pcMime = dm_json_str(pstRoot, "/mime_type", dm_json_str(pstRoot, "/mime", ""));
  const char *pcAid =
      dm_json_str(pstRoot, "/attachment_id", dm_json_str(pstRoot, "/attach_id", ""));
  size_t uB64Len = (NULL != pcB64) ? strlen(pcB64) : 0u;
  bf__px_attach_chunk_ctx_st *pstC = NULL;
  uint8 au8Rand[16];
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((0u == uB64Len) || ('\0' == pcName[0]))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "file_name and non-empty content_b64 required");
    return DM_INVALID;
  }
  if (uB64Len > BF_PX_ATTACH_B64_MAX)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_OVERFLOW, "content_b64 exceeds 16MiB attachment limit");
    return DM_OVERFLOW;
  }
  pstC = (bf__px_attach_chunk_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstC->pcB64 = (char *)dm_malloc_tag(uB64Len + 1u, BF_RPC_MEM_TAG);
  if (NULL == pstC->pcB64)
  {
    dm_free_tag(pstC);
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  memcpy(pstC->pcB64, pcB64, uB64Len + 1u);
  pstC->uB64Len = uB64Len;
  pstC->u32ChunkIdx = 0u;
  pstC->u32ChunkTotal = (uint32)((uB64Len + BF_PX_ATTACH_CHUNK_B64 - 1u) / BF_PX_ATTACH_CHUNK_B64);
  bf_str_copy(pstC->acTargetDev, sizeof(pstC->acTargetDev), pcTargetDev);
  bf_str_copy(pstC->acFileName, sizeof(pstC->acFileName), pcName);
  bf_str_copy(pstC->acMimeType, sizeof(pstC->acMimeType), pcMime);
  bf_str_copy(pstC->acAttachID, sizeof(pstC->acAttachID), pcAid);
  pstC->i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  pstC->i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  pstC->i64ConvID = dm_json_int(pstRoot, "/conv_id", 0);
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;
  memset(au8Rand, 0, sizeof(au8Rand));
  (void)dm_crypto_random(au8Rand, sizeof(au8Rand));
  for (u32I = 0u; u32I < 16u; u32I++)
  {
    (void)snprintf(pstC->acUploadID + (u32I * 2u), 3u, "%02x", (unsigned)au8Rand[u32I]);
  }
  iRc = bf__px_attach_send_chunk(pstC);
  if (DM_OK != iRc)
  {
    int iOutRc = (DM_NOT_FOUND == iRc) ? BF_CLUSTER_E_DEVICE_OFFLINE : iRc;
    bf__px_attach_chunk_free(pstC);
    bf__rpc_emit_err(pfDone, pvUser, iOutRc, "remote attachment chunk send failed");
    return iOutRc;
  }
  return DM_OK;
}

bool_t bf__rpc_try_proxy_tool_attach_save(dm_in uint32 u32Role, dm_in const char *pcReqJson,
                                          dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                          dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                          dm_out int *piRcOut)
{
  char acTargetDev[BF_CLUSTER_DEV_ID_CAP] = "";
  bool_t bMustFailOffline = DM_FALSE;

  *piRcOut = DM_OK;
  if ((0u != (u32Role & DM_ROLE_PEER)) || (NULL == pstRoot))
  {
    return DM_FALSE;
  }
  if (DM_FALSE ==
      bf__px_resolve_attach_target(pstRoot, acTargetDev, sizeof(acTargetDev), &bMustFailOffline))
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == bMustFailOffline) || (DM_FALSE == bf_svc_sync_has_authed_peer(acTargetDev)))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_CLUSTER_E_DEVICE_OFFLINE, "remote target device offline");
    *piRcOut = BF_CLUSTER_E_DEVICE_OFFLINE;
    return DM_TRUE;
  }
  if ((uReqLen + 256u) <= (size_t)BF_CHAN_MAX_FRAME_RPC)
  {
    *piRcOut = bf__px_forward(
        acTargetDev, BF_RPC_TOOL_ATTACHMENT_SAVE, 0u, (NULL != pcReqJson) ? pcReqJson : "{}",
        (NULL != pcReqJson) ? uReqLen : 2u, DM_FALSE, BF_PX_ATTACH_TMO_MS, pfDone, pvUser);
    return DM_TRUE;
  }
  *piRcOut = bf__px_start_attach_chunked(acTargetDev, pstRoot, pfDone, pvUser);
  return DM_TRUE;
}

void bf__rpc_wake_todo_origin(dm_in const char *pcOriginDevOpt, dm_in const char *pcTodoID,
                              dm_in const char *pcAction, dm_in const char *pcAnswerJson,
                              dm_in const char *pcRefID, dm_in const char *pcNote,
                              dm_in bool_t bIsHuman, dm_in int64 i64ActorBotID)
{
  char acOrigin[64];
  char acActorUid[64] = "";
  bf_jbuf_st stWake;

  if ((NULL == pcTodoID) || ('\0' == pcTodoID[0]) || (NULL == pcAction) || ('\0' == pcAction[0]))
  {
    return;
  }
  memset(acOrigin, 0, sizeof(acOrigin));
  if ((NULL != pcOriginDevOpt) && ('\0' != pcOriginDevOpt[0]))
  {
    bf_str_copy(acOrigin, sizeof(acOrigin), pcOriginDevOpt);
  }
  else if (DM_FALSE == gate_todo_origin_get(pcTodoID, acOrigin, sizeof(acOrigin)))
  {
    return;
  }
  if ((DM_FALSE == bf__px_is_remote_dev(acOrigin)) ||
      (DM_FALSE == bf_svc_sync_has_authed_peer(acOrigin)))
  {
    return;
  }
  bf__jbuf_init(&stWake, 256u);
  bf__jbuf_append(&stWake, "{");
  bf__jbuf_kv_str(&stWake, DM_FALSE, "todo_id", pcTodoID);
  bf__jbuf_kv_str(&stWake, DM_TRUE, "action", pcAction);
  bf__jbuf_kv_str(&stWake, DM_TRUE, "answer_json",
                  ((NULL != pcAnswerJson) && ('\0' != pcAnswerJson[0])) ? pcAnswerJson : "{}");
  bf__jbuf_kv_str(&stWake, DM_TRUE, "ref_id", (NULL != pcRefID) ? pcRefID : "");
  bf__jbuf_kv_str(&stWake, DM_TRUE, "note", (NULL != pcNote) ? pcNote : "");
  bf__jbuf_kv_bool(&stWake, DM_TRUE, "is_human", bIsHuman);
  bf__jbuf_kv_i64(&stWake, DM_TRUE, "actor_bot_id", i64ActorBotID);
  if ((i64ActorBotID > 0) &&
      (DM_OK == bf_chat_bot_get_uid_cached(i64ActorBotID, acActorUid, sizeof(acActorUid))) &&
      ('\0' != acActorUid[0]))
  {
    bf__jbuf_kv_str(&stWake, DM_TRUE, "actor_bot_uid", acActorUid);
  }
  bf__jbuf_append(&stWake, "}");
  (void)bf_svc_sync_rpc_call_peer_checked(acOrigin, BF_RPC_DEV_SEC_TODO_PROXY_ANSWER, 0u,
                                          (NULL != stWake.pcBuf) ? stWake.pcBuf : "{}", stWake.uLen,
                                          5000u, NULL, NULL);
  bf__jbuf_fini(&stWake);
}

/* ======================== 2. 跨机终端 tool.term.* 代理 ======================== */

static int bf__px_rewrite_term_id_and_fwd(dm_in const bf__rpc_remote_term_st *pstMap,
                                          dm_in uint32 u32LinkID,
                                          dm_in const dm_json_val_t *pstRoot,
                                          dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_jbuf_st stB;
  int iRc = DM_OK;

  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_u64(&stB, DM_FALSE, "term_id", (uint64)pstMap->u32RemoteTermID);
  if (BF_RPC_TOOL_TERM_WRITE == u32LinkID)
  {
    bf__jbuf_kv_str(&stB, DM_TRUE, "data", dm_json_str(pstRoot, "/data", ""));
  }
  else if (BF_RPC_TOOL_TERM_RESIZE == u32LinkID)
  {
    bf__jbuf_kv_u64(&stB, DM_TRUE, "cols", dm_json_u64(pstRoot, "/cols", 100u));
    bf__jbuf_kv_u64(&stB, DM_TRUE, "rows", dm_json_u64(pstRoot, "/rows", 24u));
  }
  else if (BF_RPC_TOOL_TERM_HISTORY == u32LinkID)
  {
    bf__jbuf_kv_u64(&stB, DM_TRUE, "since_offset", dm_json_u64(pstRoot, "/since_offset", 0u));
  }
  bf__jbuf_append(&stB, "}");
  iRc = bf__px_forward(pstMap->acTargetDev, u32LinkID, 0u, (NULL != stB.pcBuf) ? stB.pcBuf : "{}",
                       stB.uLen, DM_FALSE, BF_RPC_PEER_TIMEOUT_MS, pfDone, pvUser);
  bf__jbuf_fini(&stB);
  return iRc;
}

bool_t bf__rpc_try_proxy_term(dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                              dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                              dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                              dm_out int *piRcOut)
{
  const char *pcDev =
      dm_json_str(pstRoot, "/device_id", dm_json_str(pstRoot, "/target_device_id", ""));
  if (BF_RPC_TOOL_TERM_OPEN == u32LinkID)
  {
    if (DM_TRUE == bf__px_is_remote_dev(pcDev))
    {
      *piRcOut = bf__px_forward(pcDev, BF_RPC_TOOL_TERM_OPEN, 0u, pcReqJson, uReqLen, DM_TRUE,
                                BF_RPC_PEER_TIMEOUT_MS, pfDone, pvUser);
      return DM_TRUE;
    }
    return DM_FALSE;
  }
  if ((BF_RPC_TOOL_TERM_WRITE == u32LinkID) || (BF_RPC_TOOL_TERM_RESIZE == u32LinkID) ||
      (BF_RPC_TOOL_TERM_CLOSE == u32LinkID) || (BF_RPC_TOOL_TERM_HISTORY == u32LinkID))
  {
    uint32 u32Tid = (uint32)dm_json_u64(pstRoot, "/term_id", 0u);
    bf__rpc_remote_term_st *pstMap = bf__px_find_term(u32Tid);
    if (NULL != pstMap)
    {
      bf__rpc_remote_term_st stCopy = *pstMap;
      if (BF_RPC_TOOL_TERM_CLOSE == u32LinkID)
      {
        memset(pstMap, 0, sizeof(*pstMap));
      }
      *piRcOut = bf__px_rewrite_term_id_and_fwd(&stCopy, u32LinkID, pstRoot, pfDone, pvUser);
      return DM_TRUE;
    }
    if (DM_TRUE == bf__px_is_remote_dev(pcDev))
    {
      *piRcOut = bf__px_forward(pcDev, u32LinkID, 0u, pcReqJson, uReqLen, DM_FALSE,
                                BF_RPC_PEER_TIMEOUT_MS, pfDone, pvUser);
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

/* ======================== 3. 跨机 dev.tool.exec / tool.cu.action / dev.turn.dispatch ============
 */

bool_t bf__rpc_try_proxy_dev_tool_exec(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                       dm_in const dm_json_val_t *pstRoot,
                                       dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                       dm_out int *piRcOut)
{
  const char *pcTarget =
      dm_json_str(pstRoot, "/target_device_id", dm_json_str(pstRoot, "/device_id", ""));
  if ((DM_TRUE == bf__px_is_remote_dev(pcTarget)) &&
      (DM_TRUE == bf_svc_sync_has_authed_peer(pcTarget)))
  {
    *piRcOut = bf__px_forward(pcTarget, BF_RPC_DEV_TOOL_EXEC, 0u, pcReqJson, uReqLen, DM_FALSE,
                              BF_RPC_PEER_TIMEOUT_MS, pfDone, pvUser);
    return DM_TRUE;
  }
  return DM_FALSE;
}

bool_t bf__rpc_try_proxy_cua_action(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                    dm_in const dm_json_val_t *pstRoot,
                                    dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                    dm_out int *piRcOut)
{
  const char *pcTarget = dm_json_str(
      pstRoot, "/device_id",
      dm_json_str(pstRoot, "/target_device_id", dm_json_str(pstRoot, "/remote_device_id", "")));
  if (DM_TRUE == bf__px_is_remote_dev(pcTarget))
  {
    *piRcOut = bf__px_forward(pcTarget, BF_RPC_TOOL_CU_ACTION, 0u, pcReqJson, uReqLen, DM_FALSE,
                              BF_RPC_PEER_TIMEOUT_MS, pfDone, pvUser);
    return DM_TRUE;
  }
  return DM_FALSE;
}

bool_t bf__rpc_try_proxy_remote_policy(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                       dm_in const dm_json_val_t *pstRoot,
                                       dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                       dm_out int *piRcOut)
{
  const char *pcTarget =
      dm_json_str(pstRoot, "/target_device_id", dm_json_str(pstRoot, "/device_id", ""));
  if (DM_TRUE == bf__px_is_remote_dev(pcTarget))
  {
    *piRcOut = bf__px_forward(pcTarget, BF_RPC_DEV_REMOTE_CONTROL_POLICY, 0u, pcReqJson, uReqLen,
                              DM_FALSE, BF_RPC_PEER_TIMEOUT_MS, pfDone, pvUser);
    return DM_TRUE;
  }
  return DM_FALSE;
}

bool_t bf__rpc_try_proxy_remote_desk(dm_in uint32 u32Role, dm_in uint8 u8FrameFlags,
                                     dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                     dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                     dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                     dm_out int *piRcOut)
{
  const char *pcTarget =
      dm_json_str(pstRoot, "/target_device_id", dm_json_str(pstRoot, "/device_id", ""));

  if ((BF_RPC_DEV_REMOTE_SESSION_CLOSE == u32LinkID) && (0u != (u32Role & DM_ROLE_MOBILE)))
  {
    const char *pcSid = dm_json_str(pstRoot, "/session_id", "");
    const char *pcViewer = dm_json_str(pstRoot, "/viewer_device_id", "");
    if (('\0' == pcSid[0]) && ('\0' == pcViewer[0]))
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_PERM,
                       "mobile close requires session_id or viewer_device_id");
      *piRcOut = DM_PERM;
      return DM_TRUE;
    }
  }
  if (DM_TRUE == bf__px_is_remote_dev(pcTarget))
  {
    uint8 u8FwdFlags = 0u;
    /* R-3: 严禁 DM_ROLE_PEER 再次跨机转发形成 re-proxy 环路 */
    if (0u != (u32Role & DM_ROLE_PEER))
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "peer re-proxy loop rejected");
      *piRcOut = DM_PERM;
      return DM_TRUE;
    }
    u8FwdFlags = (DM_TRUE == bf_rpc_is_sensitive(u32LinkID))
                     ? (uint8)(u8FrameFlags | (uint8)DM_FRAME_F_SENSITIVE)
                     : u8FrameFlags;
    *piRcOut = bf__px_forward(pcTarget, u32LinkID, u8FwdFlags, pcReqJson, uReqLen, DM_FALSE, 8000u,
                              pfDone, pvUser);
    return DM_TRUE;
  }
  return DM_FALSE;
}

bool_t bf__rpc_try_proxy_cua_lease_release(dm_in uint32 u32Role, dm_in const char *pcReqJson,
                                           dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                           dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                           dm_out int *piRcOut)
{
  const char *pcTarget =
      dm_json_str(pstRoot, "/target_device_id", dm_json_str(pstRoot, "/device_id", ""));
  /* AUD-15 硬红线：仅 R_UI / R_CL 允许代理 tool.cu.lease.release，R_MB 绝不可越权代理 */
  if ((0u != (u32Role & DM_ROLE_MOBILE)) || (0u == (u32Role & (DM_ROLE_UI | DM_ROLE_CLI))))
  {
    return DM_FALSE;
  }
  if (DM_TRUE == bf__px_is_remote_dev(pcTarget))
  {
    *piRcOut = bf__px_forward(pcTarget, BF_RPC_TOOL_CU_LEASE_RELEASE, 0u, pcReqJson, uReqLen,
                              DM_FALSE, BF_RPC_PEER_TIMEOUT_MS, pfDone, pvUser);
    return DM_TRUE;
  }
  return DM_FALSE;
}

bool_t bf__rpc_try_proxy_cua_mgr(dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                 dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                 dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                 dm_out int *piRcOut)
{
  const char *pcTarget =
      dm_json_str(pstRoot, "/target_device_id", dm_json_str(pstRoot, "/device_id", ""));
  if (DM_TRUE == bf__px_is_remote_dev(pcTarget))
  {
    *piRcOut = bf__px_forward(pcTarget, u32LinkID, 0u, pcReqJson, uReqLen, DM_FALSE,
                              BF_RPC_PEER_TIMEOUT_MS, pfDone, pvUser);
    return DM_TRUE;
  }
  return DM_FALSE;
}

int bf__rpc_handle_dev_turn_dispatch(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                     dm_in const dm_json_val_t *pstRoot,
                                     dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  const char *pcTarget =
      dm_json_str(pstRoot, "/exec_device_id", dm_json_str(pstRoot, "/target_device_id", ""));
  const char *pcOriginDev = dm_json_str(pstRoot, "/origin_device_id", "");
  int64 i64Bot = dm_json_int(pstRoot, "/bot_id", 0);
  int64 i64Epoch = dm_json_int(pstRoot, "/bind_epoch", 0);
  int64 i64Turn = dm_json_int(pstRoot, "/turn_id", 0);
  int64 i64Conv = dm_json_int(pstRoot, "/conv_id", 0);
  const char *pcBotUid = dm_json_str(pstRoot, "/bot_uid", "");
  const char *pcConvUid = dm_json_str(pstRoot, "/conv_uid", "");
  const char *pcPrompt = dm_json_str(pstRoot, "/prompt", "");
  const char *pcAttach = dm_json_str(pstRoot, "/attachments_json", "[]");
  bf_jbuf_st stB;
  int iRc = DM_OK;

  if ((DM_TRUE == bf__px_is_remote_dev(pcTarget)) &&
      (DM_TRUE == bf_svc_sync_has_authed_peer(pcTarget)))
  {
    return bf__px_forward(pcTarget, BF_RPC_DEV_TURN_DISPATCH, 0u, pcReqJson, uReqLen, DM_FALSE,
                          BF_RPC_PEER_TIMEOUT_MS, pfDone, pvUser);
  }
  if ((i64Bot > 0) && (i64Epoch > 0) && ('\0' == pcBotUid[0]))
  {
    iRc = bf_cluster_verify_bot_bind_epoch(i64Bot, i64Epoch);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
  }
  if (('\0' != pcOriginDev[0]) && (i64Turn > 0) &&
      (DM_TRUE == bf_cluster_rturn_is_in_flight(pcOriginDev, i64Turn)))
  {
    bf__jbuf_init(&stB, 192u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "accepted", DM_TRUE);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "dedup", DM_TRUE);
    bf__jbuf_kv_str(&stB, DM_TRUE, "executed_on", g_stLocalRpc.acLocalDeviceID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "bot_id", i64Bot);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "turn_id", i64Turn);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  if ((i64Turn > 0) && ((i64Bot > 0) || ('\0' != pcBotUid[0])))
  {
    if (NULL != g_stLocalRpc.stOpt.pfOnRemoteTurnDispatchEpoch)
    {
      iRc = g_stLocalRpc.stOpt.pfOnRemoteTurnDispatchEpoch(
          pcOriginDev, i64Turn, i64Conv, i64Bot, i64Epoch, pcBotUid, pcConvUid, pcPrompt, pcAttach,
          g_stLocalRpc.stOpt.pvRemoteTurnUser);
      if (DM_OK != iRc)
      {
        bf__rpc_emit_err(pfDone, pvUser, iRc, "remote turn inbound capacity full");
        return iRc;
      }
    }
    else if (NULL != g_stLocalRpc.stOpt.pfOnRemoteTurnDispatch)
    {
      g_stLocalRpc.stOpt.pfOnRemoteTurnDispatch(pcOriginDev, i64Turn, i64Conv, i64Bot, pcBotUid,
                                                pcConvUid, pcPrompt, pcAttach,
                                                g_stLocalRpc.stOpt.pvRemoteTurnUser);
    }
  }
  bf__jbuf_init(&stB, 192u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "accepted", DM_TRUE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "executed_on", g_stLocalRpc.acLocalDeviceID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "bot_id", i64Bot);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "turn_id", i64Turn);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

typedef struct bf__rpc_in_peer_ctx
{
  char acSrcPeer[BF_CLUSTER_DEV_ID_CAP];
  uint32 u32ReqID;
  uint32 u32LinkID;
  uint32 u32CloseTermID;
} bf__rpc_in_peer_ctx_st;

static void bf__px_in_peer_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                                dm_io void *pvUser)
{
  bf__rpc_in_peer_ctx_st *pstC = (bf__rpc_in_peer_ctx_st *)pvUser;
  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK == iRc) && (BF_RPC_TOOL_TERM_OPEN == pstC->u32LinkID) && (NULL != pcRespJson) &&
      (uRespLen > 0u))
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstD = dm_json_read(pcRespJson, uRespLen, 16384u, &iErr);
    if (NULL != pstD)
    {
      uint32 u32Tid = (uint32)dm_json_u64(dm_json_doc_root(pstD), "/term_id", 0u);
      dm_json_doc_free(pstD);
      if (u32Tid > 0u)
      {
        bf__rpc_peer_stream_term_sub_add(u32Tid, pstC->acSrcPeer);
      }
    }
  }
  else if ((DM_OK == iRc) && (BF_RPC_TOOL_TERM_CLOSE == pstC->u32LinkID) &&
           (pstC->u32CloseTermID > 0u))
  {
    bf__rpc_peer_stream_term_sub_remove_by_term(pstC->u32CloseTermID);
  }
  (void)bf_svc_sync_rpc_reply(pstC->acSrcPeer, pstC->u32ReqID, iRc, pcRespJson, uRespLen);
  dm_free_tag(pstC);
}

static bool_t bf__px_check_inbound_remote_control(dm_in const char *pcSrcPeerID,
                                                  dm_in uint32 u32ReqID, dm_in uint32 u32LinkID,
                                                  dm_in const char *pcReqJson, dm_in size_t uReqLen)
{
  static const char s_acDis[] = "{\"ok\":false,\"error\":{\"code\":-100008,\"name\":\"DM_PERM\","
                                "\"message\":\"allow_desktop_takeover policy is disabled\"}}";
  static const char s_acPaused[] = "{\"ok\":false,\"error\":{\"code\":-100008,\"name\":\"DM_PERM\","
                                   "\"message\":\"desktop takeover is paused by local user\"}}";
  bf_cluster_status_st stCst;

  if ((u32LinkID >= BF_RPC_TOOL_TERM_OPEN) && (u32LinkID <= BF_RPC_TOOL_TERM_HISTORY) &&
      (BF_RPC_TOOL_TERM_CLOSE != u32LinkID))
  {
    memset(&stCst, 0, sizeof(stCst));
    if ((DM_OK != bf_cluster_status_get(&stCst)) || (DM_FALSE == stCst.bAllowDesktopTakeover))
    {
      bf__rpc_sec_deny_log("MOBILE_POLICY_DENY", DM_PERM, "peer_proxy", DM_ROLE_PEER, u32LinkID,
                           DM_CONN_ID_INVALID, "peer_term_takeover_disabled");
      (void)bf_svc_sync_rpc_reply(pcSrcPeerID, u32ReqID, DM_PERM, s_acDis, sizeof(s_acDis) - 1u);
      return DM_FALSE;
    }
    return DM_TRUE;
  }
  if (BF_RPC_TOOL_CU_ACTION == u32LinkID)
  {
    char acAct[32] = "";
    bf_cua_lease_st stLease;
    if ((NULL != pcReqJson) && (uReqLen > 0u))
    {
      int iErr = DM_OK;
      dm_json_doc_t *pstD = dm_json_read(pcReqJson, uReqLen, 16384u, &iErr);
      if (NULL != pstD)
      {
        bf_str_copy(acAct, sizeof(acAct), dm_json_str(dm_json_doc_root(pstD), "/action", ""));
        dm_json_doc_free(pstD);
      }
    }
    if (0 == strcmp(acAct, "stream_stop"))
    {
      return DM_TRUE;
    }
    memset(&stCst, 0, sizeof(stCst));
    if ((DM_OK != bf_cluster_status_get(&stCst)) || (DM_FALSE == stCst.bAllowDesktopTakeover))
    {
      bf__rpc_sec_deny_log("MOBILE_POLICY_DENY", DM_PERM, "peer_proxy", DM_ROLE_PEER, u32LinkID,
                           DM_CONN_ID_INVALID, "peer_cua_takeover_disabled");
      (void)bf_svc_sync_rpc_reply(pcSrcPeerID, u32ReqID, DM_PERM, s_acDis, sizeof(s_acDis) - 1u);
      return DM_FALSE;
    }
    memset(&stLease, 0, sizeof(stLease));
    (void)bf_biz_tool_cua_lease_status(bf_now_utc_ms(), &stLease);
    if (DM_TRUE == stLease.bTakeoverPaused)
    {
      bf__rpc_sec_deny_log("MOBILE_POLICY_DENY", DM_PERM, "peer_proxy", DM_ROLE_PEER, u32LinkID,
                           DM_CONN_ID_INVALID, "peer_cua_takeover_paused_aud15");
      (void)bf_svc_sync_rpc_reply(pcSrcPeerID, u32ReqID, DM_PERM, s_acPaused,
                                  sizeof(s_acPaused) - 1u);
      return DM_FALSE;
    }
  }
  if ((u32LinkID >= 6436u) && (u32LinkID <= 6440u) &&
      (BF_RPC_DEV_REMOTE_SESSION_CLOSE != u32LinkID) && (BF_RPC_DEV_REMOTE_STATUS != u32LinkID))
  {
    bool_t bNeedGate = DM_TRUE;
    if ((BF_RPC_DEV_REMOTE_INPUT_POLICY == u32LinkID) && (NULL != pcReqJson) && (uReqLen > 0u))
    {
      int iErr = DM_OK;
      dm_json_doc_t *pstD = dm_json_read(pcReqJson, uReqLen, 4096u, &iErr);
      if (NULL != pstD)
      {
        if (0 == strcmp(dm_json_str(dm_json_doc_root(pstD), "/input_mode", ""), "view_only"))
        {
          bNeedGate = DM_FALSE;
        }
        dm_json_doc_free(pstD);
      }
    }
    if (DM_TRUE == bNeedGate)
    {
      memset(&stCst, 0, sizeof(stCst));
      if ((DM_OK != bf_cluster_status_get(&stCst)) || (DM_FALSE == stCst.bAllowDesktopTakeover))
      {
        bf__rpc_sec_deny_log("REMOTE_DESK_POLICY_DENY", DM_PERM, "peer_proxy", DM_ROLE_PEER,
                             u32LinkID, DM_CONN_ID_INVALID, "peer_remote_desk_disabled");
        (void)bf_svc_sync_rpc_reply(pcSrcPeerID, u32ReqID, DM_PERM, s_acDis, sizeof(s_acDis) - 1u);
        return DM_FALSE;
      }
    }
  }
  return DM_TRUE;
}

void bf_api_local_rpc_on_peer_req(dm_in const char *pcSrcPeerID, dm_in uint32 u32ReqID,
                                  dm_in uint32 u32LinkID, dm_in uint8 u8FrameFlags,
                                  dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                  dm_io void *pvUser)
{
  const bf_rpc_meta_st *pstMeta = bf_api_local_rpc_find(u32LinkID);
  uint32 u32Role = 0u;
  bf__rpc_in_peer_ctx_st *pstC = NULL;

  (void)pvUser;
  if (NULL == pstMeta)
  {
    static const char s_acNf[] = "{\"ok\":false,\"error\":{\"code\":-13,\"message\":\"rpc not "
                                 "found\"}}";
    (void)bf_svc_sync_rpc_reply(pcSrcPeerID, u32ReqID, DM_LINK_ERR_NOT_FOUND, s_acNf,
                                sizeof(s_acNf) - 1u);
    return;
  }
  if (0u != (pstMeta->u32RolesMask & (uint32)DM_ROLE_PEER))
  {
    u32Role = (uint32)DM_ROLE_PEER;
  }
  else if (0u != (pstMeta->u32RolesMask & (uint32)DM_ROLE_UI))
  {
    u32Role = (uint32)DM_ROLE_UI;
  }
  else
  {
    static const char s_acPm[] = "{\"ok\":false,\"error\":{\"code\":-9,\"message\":\"peer role "
                                 "denied\"}}";
    (void)bf_svc_sync_rpc_reply(pcSrcPeerID, u32ReqID, DM_PERM, s_acPm, sizeof(s_acPm) - 1u);
    return;
  }
  if (DM_FALSE ==
      bf__px_check_inbound_remote_control(pcSrcPeerID, u32ReqID, u32LinkID, pcReqJson, uReqLen))
  {
    return;
  }
  pstC = (bf__rpc_in_peer_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    (void)bf_svc_sync_rpc_reply(pcSrcPeerID, u32ReqID, DM_ALLOC, "{}", 2u);
    return;
  }
  bf_str_copy(pstC->acSrcPeer, sizeof(pstC->acSrcPeer), pcSrcPeerID);
  pstC->u32ReqID = u32ReqID;
  pstC->u32LinkID = u32LinkID;
  if ((BF_RPC_TOOL_TERM_CLOSE == u32LinkID) && (NULL != pcReqJson) && (uReqLen > 0u))
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstD = dm_json_read(pcReqJson, uReqLen, 8192u, &iErr);
    if (NULL != pstD)
    {
      pstC->u32CloseTermID = (uint32)dm_json_u64(dm_json_doc_root(pstD), "/term_id", 0u);
      dm_json_doc_free(pstD);
    }
  }
  if (BF_RPC_TOOL_CU_ACTION == u32LinkID)
  {
    bf__rpc_cua_set_peer_caller(pcSrcPeerID);
  }
  (void)bf_api_local_rpc_dispatch_async(u32Role, u8FrameFlags, u32LinkID, pcReqJson, uReqLen,
                                        bf__px_in_peer_done, pstC);
  if (BF_RPC_TOOL_CU_ACTION == u32LinkID)
  {
    bf__rpc_cua_set_peer_caller(NULL);
  }
}

/* ======================== 4. 跨机工作区/Bot独立目录代理（BF-530 / BF-539）
 * ======================== */

static void bf__px_on_dev_map(dm_in int iRc, dm_in const bf_ws_dev_map_st *pstM, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;

  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstM))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_str(&stB, DM_FALSE, "proj_uid", pstM->acProjUID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "device_id", pstM->acDeviceID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "local_work_dir", pstM->acLocalWorkDir);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "exists", pstM->bPathExists);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "path_exists", pstM->bPathExists);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "cleared", pstM->bCleared);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "updated_ms", pstM->i64UpdatedMs);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__px_on_bot_dir(dm_in int iRc, dm_in const bf_ws_bot_dir_st *pstD, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;

  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstD))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_str(&stB, DM_FALSE, "bot_uid", pstD->acBotUID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "device_id", pstD->acDeviceID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "local_work_dir", pstD->acLocalWorkDir);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "path_exists", pstD->bPathExists);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "exists", pstD->bPathExists);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "cleared", pstD->bCleared);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "updated_ms", pstD->i64UpdatedMs);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

int bf__rpc_handle_dev_workspace_rpc(dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                     dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                     dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  const char *pcDev = dm_json_str(pstRoot, "/device_id", "");
  const char *pcUseDev = NULL;
  bf__rpc_async_wrap_st *pstW = NULL;
  int iRc = DM_OK;

  if (DM_TRUE == bf__px_is_remote_dev(pcDev))
  {
    return bf__px_forward(pcDev, u32LinkID, 0u, pcReqJson, uReqLen, DM_FALSE,
                          BF_RPC_PEER_TIMEOUT_MS, pfDone, pvUser);
  }
  pcUseDev = ((NULL != pcDev) && ('\0' != pcDev[0]) && (0 != strcmp(pcDev, "local")))
                 ? pcDev
                 : g_stLocalRpc.acLocalDeviceID;
  pstW = (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if (NULL == pstW)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;

  if (BF_RPC_DEV_WORKSPACE_GET == u32LinkID)
  {
    iRc = bf_ws_dev_workspace_get(dm_json_str(pstRoot, "/proj_uid", ""), pcUseDev,
                                  bf__px_on_dev_map, pstW);
  }
  else if (BF_RPC_DEV_WORKSPACE_SET == u32LinkID)
  {
    iRc = bf_ws_dev_workspace_set(
        dm_json_str(pstRoot, "/proj_uid", ""), pcUseDev, dm_json_str(pstRoot, "/target_os", NULL),
        dm_json_str(pstRoot, "/local_work_dir", ""), dm_json_str(pstRoot, "/repo_remote_url", NULL),
        dm_json_str(pstRoot, "/sync_mode", NULL), bf__px_on_dev_map, pstW);
  }
  else if (BF_RPC_DEV_BOT_WORK_DIR_GET == u32LinkID)
  {
    iRc = bf_ws_bot_work_dir_get(dm_json_str(pstRoot, "/bot_uid", ""), pcUseDev, bf__px_on_bot_dir,
                                 pstW);
  }
  else if (BF_RPC_DEV_BOT_WORK_DIR_SET == u32LinkID)
  {
    const char *pcDir =
        dm_json_str(pstRoot, "/local_work_dir", dm_json_str(pstRoot, "/work_dir", ""));
    iRc = bf_ws_bot_work_dir_set(dm_json_str(pstRoot, "/bot_uid", ""), pcUseDev,
                                 dm_json_str(pstRoot, "/target_os", NULL), pcDir, bf__px_on_bot_dir,
                                 pstW);
  }
  else
  {
    iRc = DM_LINK_ERR_NOT_FOUND;
  }
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
  }
  return iRc;
}
