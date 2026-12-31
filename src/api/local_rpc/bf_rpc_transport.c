/**
 ******************************************************************************
 * @file    bf_rpc_transport.c
 * @brief   L4 Local RPC 传输桥接层（DM Frame IPC/TCP 与 HTTP/WS 入口、每连接鉴权与
 *          角色锁定、RFC 8259 顶层 /params 切片提取及敏感载荷入站/收尾强制擦零）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.transport"

#include "bf_rpc_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/tool/bf_biz_tool.h"
#include "common/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm/fs_util.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>

/* M2 推送订阅扩展接口（定义于 src/svc/push/bf_svc_push.c） */
extern int bf_svc_push_sub_add(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32TopicMask);
extern void bf_svc_push_sub_remove(dm_in dm_conn_id_t u64ConnID);

static bf_dfx_rl_bucket_st s_stWsUtf8WarnRl;
static bf_dfx_rl_bucket_st s_stWsSendWarnRl;
static bf_dfx_rl_bucket_st s_stWsCloseWarnRl;
static bf_dfx_rl_bucket_st s_stWsHelloFailRl;
static bf_dfx_rl_bucket_st s_stWsUnauthKickRl;

static void bf__rpc_wipe_inbound(dm_in const void *pvData, dm_in size_t uLen)
{
  if ((NULL != pvData) && (uLen > 0u))
  {
    dm_crypto_zero((void *)(uintptr_t)pvData, uLen);
  }
}

/* 仅允许专用敏感路由 /rpc/sensitive 由传输层授予 DM_FRAME_F_SENSITIVE(0x04)，普通 /rpc 严禁提权 */
static bool_t bf__http_has_sensitive_transport_flag(dm_in const dm_http_req_st *pstReq)
{
  if ((NULL == pstReq) || (NULL == pstReq->pcPath))
  {
    return DM_FALSE;
  }
  return (0 == strcmp(pstReq->pcPath, "/rpc/sensitive")) ? DM_TRUE : DM_FALSE;
}

/* RFC 8259 顶层对象跳过任意 JSON 值（返回跳过后的下标，失败返 uLen + 1） */
static size_t bf__json_skip_val(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos)
{
  size_t uDepth = 0u;
  bool_t bInStr = DM_FALSE;

  while ((uPos < uLen) && (0 != isspace((unsigned char)pcS[uPos])))
  {
    uPos++;
  }
  if (uPos >= uLen)
  {
    return uLen + 1u;
  }
  if ('"' == pcS[uPos])
  {
    uPos++;
    while (uPos < uLen)
    {
      if ('\\' == pcS[uPos])
      {
        uPos += 2u;
        continue;
      }
      if ('"' == pcS[uPos])
      {
        return uPos + 1u;
      }
      uPos++;
    }
    return uLen + 1u;
  }
  if (('{' == pcS[uPos]) || ('[' == pcS[uPos]))
  {
    uDepth = 1u;
    uPos++;
    while ((uPos < uLen) && (uDepth > 0u))
    {
      char c = pcS[uPos];
      if (DM_TRUE == bInStr)
      {
        if ('\\' == c)
        {
          uPos += 2u;
          continue;
        }
        if ('"' == c)
        {
          bInStr = DM_FALSE;
        }
      }
      else
      {
        if ('"' == c)
        {
          bInStr = DM_TRUE;
        }
        else if (('{' == c) || ('[' == c))
        {
          uDepth++;
        }
        else if (('}' == c) || (']' == c))
        {
          uDepth--;
        }
      }
      uPos++;
    }
    return (0u == uDepth) ? uPos : (uLen + 1u);
  }
  while ((uPos < uLen) && (',' != pcS[uPos]) && ('}' != pcS[uPos]) && (']' != pcS[uPos]) &&
         (0 == isspace((unsigned char)pcS[uPos])))
  {
    uPos++;
  }
  return uPos;
}

/* 从 JSON 顶层对象提取指定键的对象切片（用于 /params 切片、/data 切片与 /error 拆包防双层嵌套） */
int bf__json_extract_top_obj_key(dm_in const char *pcJson, dm_in size_t uLen,
                                 dm_in const char *pcKey, dm_out const char **ppcOut,
                                 dm_out size_t *puOutLen, dm_out bool_t *pbFound)
{
  size_t uPos = 0u;
  size_t uKeyWantLen = strlen(pcKey);
  *ppcOut = "{}";
  *puOutLen = 2u;
  if (NULL != pbFound)
  {
    *pbFound = DM_FALSE;
  }
  if ((NULL == pcJson) || (0u == uLen))
  {
    return DM_OK;
  }
  while ((uPos < uLen) && (0 != isspace((unsigned char)pcJson[uPos])))
  {
    uPos++;
  }
  if ((uPos >= uLen) || ('{' != pcJson[uPos]))
  {
    return DM_JSON_SYNTAX;
  }
  uPos++;
  while (uPos < uLen)
  {
    size_t uKeyStart = 0u;
    size_t uKeyEnd = 0u;
    size_t uValStart = 0u;
    size_t uValEnd = 0u;
    bool_t bMatch = DM_FALSE;

    while ((uPos < uLen) && ((0 != isspace((unsigned char)pcJson[uPos])) || (',' == pcJson[uPos])))
    {
      uPos++;
    }
    if (uPos >= uLen)
    {
      return DM_JSON_SYNTAX;
    }
    if ('}' == pcJson[uPos])
    {
      return DM_OK;
    }
    if ('"' != pcJson[uPos])
    {
      return DM_JSON_SYNTAX;
    }
    uKeyStart = uPos + 1u;
    uKeyEnd = bf__json_skip_val(pcJson, uLen, uPos);
    if (uKeyEnd > uLen)
    {
      return DM_JSON_SYNTAX;
    }
    if (((uKeyEnd - 1u - uKeyStart) == uKeyWantLen) &&
        (0 == memcmp(pcJson + uKeyStart, pcKey, uKeyWantLen)))
    {
      bMatch = DM_TRUE;
    }
    uPos = uKeyEnd;
    while ((uPos < uLen) && (0 != isspace((unsigned char)pcJson[uPos])))
    {
      uPos++;
    }
    if ((uPos >= uLen) || (':' != pcJson[uPos]))
    {
      return DM_JSON_SYNTAX;
    }
    uPos++;
    while ((uPos < uLen) && (0 != isspace((unsigned char)pcJson[uPos])))
    {
      uPos++;
    }
    if (uPos >= uLen)
    {
      return DM_JSON_SYNTAX;
    }
    uValStart = uPos;
    uValEnd = bf__json_skip_val(pcJson, uLen, uValStart);
    if (uValEnd > uLen)
    {
      return DM_JSON_SYNTAX;
    }
    if (DM_TRUE == bMatch)
    {
      if (NULL != pbFound)
      {
        *pbFound = DM_TRUE;
      }
      if ('{' == pcJson[uValStart])
      {
        *ppcOut = pcJson + uValStart;
        *puOutLen = uValEnd - uValStart;
        return DM_OK;
      }
      if (((uValEnd - uValStart) == 4u) && (0 == memcmp(pcJson + uValStart, "null", 4u)))
      {
        *ppcOut = "{}";
        *puOutLen = 2u;
        return DM_OK;
      }
      return DM_INVALID;
    }
    uPos = uValEnd;
  }
  return DM_OK;
}

int bf__json_extract_top_params(dm_in const char *pcJson, dm_in size_t uLen,
                                dm_out const char **ppcOut, dm_out size_t *puOutLen)
{
  return bf__json_extract_top_obj_key(pcJson, uLen, "params", ppcOut, puOutLen, NULL);
}

/* 写入单层 "error":{code,name,message}：若下游已输出 {"ok":false,"error":{...}} 则拆包防双层嵌套 */
static void bf__rpc_append_err_field(dm_io bf_jbuf_st *pstEnv, dm_in int iRc,
                                     dm_in const char *pcRespJson, dm_in size_t uRespLen)
{
  const char *pcInner = NULL;
  size_t uInnerLen = 0u;
  bool_t bFound = DM_FALSE;

  if ((NULL != pcRespJson) && (uRespLen > 0u) &&
      (DM_OK == bf__json_extract_top_obj_key(pcRespJson, uRespLen, "error", &pcInner, &uInnerLen,
                                             &bFound)) &&
      (DM_TRUE == bFound) && (uInnerLen > 0u))
  {
    bf__jbuf_append(pstEnv, ",\"error\":");
    bf__jbuf_append_n(pstEnv, pcInner, uInnerLen);
    return;
  }
  if ((NULL != pcRespJson) && (uRespLen > 0u) && ('{' == pcRespJson[0]) &&
      (NULL != strstr(pcRespJson, "\"code\"")))
  {
    bf__jbuf_append(pstEnv, ",\"error\":");
    bf__jbuf_append_n(pstEnv, pcRespJson, uRespLen);
    return;
  }
  {
    const char *pcName = bf_errno_name(iRc);
    if ((NULL == pcName) || (0 == strcmp(pcName, "UNKNOWN")))
    {
      pcName = ((iRc <= DM_ERRNO_BASE) && (iRc >= (DM_ERRNO_BASE - 64))) ? dm_errno_str(iRc)
                                                                         : "DM_ERROR";
    }
    bf__jbuf_append(pstEnv, ",\"error\":{");
    bf__jbuf_kv_i64(pstEnv, DM_FALSE, "code", (int64)iRc);
    bf__jbuf_kv_str(pstEnv, DM_TRUE, "name", (NULL != pcName) ? pcName : "ERROR");
    bf__jbuf_kv_str(pstEnv, DM_TRUE, "message", (NULL != pcName) ? pcName : "error");
    bf__jbuf_append(pstEnv, "}");
  }
}

typedef struct bf__link_reply_ctx
{
  dm_conn_id_t u64ConnID;
  uint32 u32ReqID;
  bool_t bIsHttp;
  bool_t bIsWs;
  int64 i64EnvelopeID;
  bool_t bBindOnOk;
  uint32 u32BindRole;
  char acCorsOrigin[132];
  bf_api_rpc_done_cb pfTestLinkReply;
  bf__rpc_http_reply_cb pfTestHttpReply;
  void *pvTestUser;
} bf__link_reply_ctx_st;

static void bf__on_link_dispatch_done(dm_in int iRc, dm_in const char *pcRespJson,
                                      dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__link_reply_ctx_st *pstC = (bf__link_reply_ctx_st *)pvUser;
  if (NULL == pstC)
  {
    return;
  }
  if ((DM_TRUE == pstC->bBindOnOk) && (DM_OK == iRc) && (DM_CONN_ID_INVALID != pstC->u64ConnID))
  {
    (void)bf__rpc_conn_bind(pstC->u64ConnID, pstC->u32BindRole);
  }
  if (DM_TRUE == pstC->bIsHttp)
  {
    bf_jbuf_st stEnv;
    const char *pcOut = NULL;
    bf__jbuf_init(&stEnv, uRespLen + 128u);
    bf__jbuf_append(&stEnv, "{");
    bf__jbuf_kv_i64(&stEnv, DM_FALSE, "id", pstC->i64EnvelopeID);
    bf__jbuf_kv_bool(&stEnv, DM_TRUE, "ok", (DM_OK == iRc) ? DM_TRUE : DM_FALSE);
    if (DM_OK == iRc)
    {
      bf__jbuf_kv_raw(&stEnv, DM_TRUE, "result",
                      ((NULL != pcRespJson) && (uRespLen > 0u)) ? pcRespJson : "{}");
    }
    else
    {
      bf__rpc_append_err_field(&stEnv, iRc, pcRespJson, uRespLen);
    }
    bf__jbuf_append(&stEnv, "}");
    pcOut = (NULL != stEnv.pcBuf) ? stEnv.pcBuf : "{}";
    if (NULL != pstC->pfTestHttpReply)
    {
      pstC->pfTestHttpReply(200, pcOut, stEnv.uLen, pstC->pvTestUser);
    }
    else
    {
      (void)bf__rpc_http_reply_cors(pstC->u64ConnID, pstC->acCorsOrigin, 200, "application/json",
                                    pcOut, (uint32)stEnv.uLen);
    }
    bf__jbuf_fini(&stEnv);
  }
  else if (DM_TRUE == pstC->bIsWs)
  {
    (void)bf__ws_send_checked("dispatch_reply", pstC->u64ConnID, pcRespJson, uRespLen);
  }
  else if (NULL != pstC->pfTestLinkReply)
  {
    pstC->pfTestLinkReply(iRc, pcRespJson, uRespLen, pstC->pvTestUser);
  }
  else
  {
    (void)dm_link_response(pstC->u64ConnID, pstC->u32ReqID, iRc, pcRespJson, (uint32)uRespLen);
  }
  dm_free_tag(pstC);
}

static void bf__rpc_link_reply_imm(dm_in const dm_link_msg_st *pstMsg,
                                   dm_in bf_api_rpc_done_cb pfTestReply, dm_io void *pvTestUser,
                                   dm_in int iErr, dm_in const char *pcMsg)
{
  bf_jbuf_st stB;
  const char *pcName = bf_errno_name(iErr);
  if ((NULL == pcName) || (0 == strcmp(pcName, "UNKNOWN")))
  {
    pcName = (DM_PERM == iErr) ? "DM_PERM" : "DM_ERROR";
  }
  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "code", (int64)iErr);
  bf__jbuf_kv_str(&stB, DM_TRUE, "name", pcName);
  bf__jbuf_kv_str(&stB, DM_TRUE, "message", (NULL != pcMsg) ? pcMsg : pcName);
  bf__jbuf_append(&stB, "}");
  if (NULL != pfTestReply)
  {
    pfTestReply(iErr, (NULL != stB.pcBuf) ? stB.pcBuf : "{}", stB.uLen, pvTestUser);
  }
  else if (NULL != pstMsg)
  {
    (void)dm_link_response(pstMsg->u64ConnID, pstMsg->u32Seq, iErr,
                           (NULL != stB.pcBuf) ? stB.pcBuf : "{}", (uint32)stB.uLen);
  }
  bf__jbuf_fini(&stB);
}

static void bf__rpc_http_reply_imm_cors(dm_in dm_conn_id_t u64ConnID,
                                        dm_in const char *pcCorsOrigin,
                                        dm_in bf__rpc_http_reply_cb pfTestReply,
                                        dm_io void *pvTestUser, dm_in int iStatus, dm_in int iErr,
                                        dm_in const char *pcMsg)
{
  bf_jbuf_st stB;
  const char *pcName = bf_errno_name(iErr);
  if ((NULL == pcName) || (0 == strcmp(pcName, "UNKNOWN")))
  {
    pcName = (DM_PERM == iErr) ? "DM_PERM" : ((DM_INVALID == iErr) ? "DM_INVALID" : "DM_ERROR");
  }
  bf__jbuf_init(&stB, 192u);
  bf__jbuf_append(&stB, "{\"ok\":false,\"error\":{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "code", (int64)iErr);
  bf__jbuf_kv_str(&stB, DM_TRUE, "name", pcName);
  bf__jbuf_kv_str(&stB, DM_TRUE, "message", (NULL != pcMsg) ? pcMsg : pcName);
  bf__jbuf_append(&stB, "}}");
  if (NULL != pfTestReply)
  {
    pfTestReply(iStatus, (NULL != stB.pcBuf) ? stB.pcBuf : "{}", stB.uLen, pvTestUser);
  }
  else
  {
    (void)bf__rpc_http_reply_cors(u64ConnID, pcCorsOrigin, iStatus, "application/json",
                                  (NULL != stB.pcBuf) ? stB.pcBuf : "{}", (uint32)stB.uLen);
  }
  bf__jbuf_fini(&stB);
}

void bf__rpc_http_send_cors_json(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcCorsOrigin,
                                 dm_in bf__rpc_http_reply_cb pfTestReply, dm_io void *pvTestUser,
                                 dm_in int iStatus, dm_in const char *pcBody, dm_in size_t uLen)
{
  const char *pcUse = (NULL != pcBody) ? pcBody : "{}";
  if (NULL != pfTestReply)
  {
    pfTestReply(iStatus, pcUse, uLen, pvTestUser);
    return;
  }
  (void)bf__rpc_http_reply_cors(u64ConnID, pcCorsOrigin, iStatus, "application/json", pcUse,
                                (uint32)uLen);
}

void bf__rpc_http_reply_err_cors(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcCorsOrigin,
                                 dm_in bf__rpc_http_reply_cb pfTestReply, dm_io void *pvTestUser,
                                 dm_in int iStatus, dm_in int iErr, dm_in const char *pcMsg)
{
  bf__rpc_http_reply_imm_cors(u64ConnID, pcCorsOrigin, pfTestReply, pvTestUser, iStatus, iErr,
                              pcMsg);
}

static void bf__rpc_http_reply_imm(dm_in dm_conn_id_t u64ConnID,
                                   dm_in bf__rpc_http_reply_cb pfTestReply, dm_io void *pvTestUser,
                                   dm_in int iStatus, dm_in int iErr, dm_in const char *pcMsg)
{
  bf__rpc_http_reply_imm_cors(u64ConnID, NULL, pfTestReply, pvTestUser, iStatus, iErr, pcMsg);
}

int bf__rpc_handle_link_msg(dm_io dm_link_msg_st *pstMsg, dm_in bf_api_rpc_done_cb pfTestReply,
                            dm_io void *pvTestUser)
{
  bf__link_reply_ctx_st *pstC = NULL;
  bf__rpc_conn_auth_st *pstEnt = NULL;
  uint32 u32LinkID = 0u;
  uint32 u32Role = DM_ROLE_CLI;
  bool_t bSens = DM_FALSE;

  if (NULL == pstMsg)
  {
    return DM_INVALID;
  }
  if (DM_FALSE == g_stLocalRpc.bInited)
  {
    bool_t bSw = bf__rpc_session_is_switching();
    bf__rpc_wipe_inbound(pstMsg->pu8Data, (size_t)pstMsg->u32Len);
    bf__rpc_link_reply_imm(pstMsg, pfTestReply, pvTestUser,
                           bSw ? BF_SEC_E_ACCOUNT_SWITCHING : DM_LINK_ERR_STATE,
                           bSw ? "account switch in progress" : "rpc server not initialized");
    return DM_OK;
  }
  u32LinkID = (uint32)pstMsg->u16ID;
  bSens = bf_rpc_is_sensitive(u32LinkID);

  /* TC-SVC-017：10 项敏感 RPC 缺 DM_FRAME_F_SENSITIVE(0x04) 先擦零入站明文缓冲再拒收 */
  if ((DM_TRUE == bSens) && (0u == (pstMsg->u8Flag & (uint8)DM_FRAME_F_SENSITIVE)))
  {
    int iSensErr = (BF_RPC_PROXY_UPSTREAM_UPSERT == u32LinkID) ? BF_PROXY_E_SENSITIVE_REQUIRED
                                                               : BF_SEC_E_SENSITIVE_REQUIRED;
    bf__rpc_wipe_inbound(pstMsg->pu8Data, (size_t)pstMsg->u32Len);
    bf__rpc_link_reply_imm(pstMsg, pfTestReply, pvTestUser, iSensErr,
                           "DM_FRAME_F_SENSITIVE (0x04) required");
    return DM_OK;
  }

  pstEnt = bf__rpc_conn_find(pstMsg->u64ConnID);
  if (BF_RPC_DM_HELLO == u32LinkID)
  {
    const char *pcHelloErr = NULL;
    int iHelloRc = bf__rpc_link_resolve_hello(pstMsg, u32LinkID, pstEnt, &u32Role, &pcHelloErr);
    if (DM_OK != iHelloRc)
    {
      bf__rpc_wipe_inbound(pstMsg->pu8Data, (size_t)pstMsg->u32Len);
      bf__rpc_link_reply_imm(pstMsg, pfTestReply, pvTestUser, iHelloRc, pcHelloErr);
      return DM_OK;
    }
  }
  else if (BF_RPC_DM_PING == u32LinkID)
  {
    u32Role =
        ((NULL != pstEnt) && (0u != pstEnt->u32BoundRole)) ? pstEnt->u32BoundRole : DM_ROLE_CLI;
  }
  else
  {
    if ((DM_TRUE == g_stLocalRpc.bHasAuthToken) &&
        ((NULL == pstEnt) || (DM_FALSE == pstEnt->bAuthed)))
    {
      if (DM_TRUE == bSens)
      {
        bf__rpc_wipe_inbound(pstMsg->pu8Data, (size_t)pstMsg->u32Len);
      }
      bf__rpc_link_reply_imm(pstMsg, pfTestReply, pvTestUser, DM_PERM,
                             "authentication required before rpc");
      return DM_OK;
    }
    if ((NULL != pstEnt) && (0u != pstEnt->u32BoundRole))
    {
      if ((0u != pstMsg->u16SubID) && ((uint32)pstMsg->u16SubID != pstEnt->u32BoundRole))
      {
        if (DM_TRUE == bSens)
        {
          bf__rpc_wipe_inbound(pstMsg->pu8Data, (size_t)pstMsg->u32Len);
        }
        bf__rpc_link_reply_imm(pstMsg, pfTestReply, pvTestUser, DM_PERM,
                               "frame role mismatches bound hello role");
        return DM_OK;
      }
      u32Role = pstEnt->u32BoundRole;
    }
    else
    {
      u32Role = (0u != pstMsg->u16SubID) ? (uint32)pstMsg->u16SubID : DM_ROLE_CLI;
      if (DM_FALSE == bf__rpc_role_is_valid_single(u32Role))
      {
        if (DM_TRUE == bSens)
        {
          bf__rpc_wipe_inbound(pstMsg->pu8Data, (size_t)pstMsg->u32Len);
        }
        bf__rpc_link_reply_imm(pstMsg, pfTestReply, pvTestUser, DM_PERM, "invalid frame role");
        return DM_OK;
      }
    }
  }

  pstC = (bf__link_reply_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    if (DM_TRUE == bSens)
    {
      bf__rpc_wipe_inbound(pstMsg->pu8Data, (size_t)pstMsg->u32Len);
    }
    bf__rpc_link_reply_imm(pstMsg, pfTestReply, pvTestUser, DM_ALLOC, "oom");
    return DM_OK;
  }
  pstC->u64ConnID = pstMsg->u64ConnID;
  pstC->u32ReqID = pstMsg->u32Seq;
  pstC->bBindOnOk = (BF_RPC_DM_HELLO == u32LinkID) ? DM_TRUE : DM_FALSE;
  pstC->u32BindRole = u32Role;
  pstC->pfTestLinkReply = pfTestReply;
  pstC->pvTestUser = pvTestUser;

  (void)bf_api_local_rpc_dispatch_async(u32Role, pstMsg->u8Flag, u32LinkID,
                                        (const char *)pstMsg->pu8Data, (size_t)pstMsg->u32Len,
                                        bf__on_link_dispatch_done, pstC);
  if ((DM_TRUE == bSens) || (0u != (pstMsg->u8Flag & (uint8)DM_FRAME_F_SENSITIVE)))
  {
    bf__rpc_wipe_inbound(pstMsg->pu8Data, (size_t)pstMsg->u32Len);
  }
  return DM_OK;
}

int bf__on_dm_link_req(void *pvArg)
{
  return bf__rpc_handle_link_msg((dm_link_msg_st *)pvArg, NULL, NULL);
}

static bool_t bf__rpc_http_preflight(dm_in const dm_http_req_st *pstReq,
                                     dm_in bf__rpc_http_reply_cb pfTestReply,
                                     dm_io void *pvTestUser, dm_out const char **ppcCorsOut)
{
  const char *pcCorsOrigin = NULL;

  *ppcCorsOut = NULL;
  /* 严格 Origin 核验：仅放行安全本地/Electron 源，拦截公网跨站 Origin（绝不返回 *） */
  if ((NULL != pstReq->pcOrigin) && ('\0' != pstReq->pcOrigin[0]))
  {
    if (DM_FALSE == bf__rpc_http_origin_is_allowed(pstReq->pcOrigin))
    {
      bf__rpc_wipe_inbound(pstReq->pu8Body, (size_t)pstReq->u32BodyLen);
      bf__rpc_http_reply_imm(pstReq->u64ConnID, pfTestReply, pvTestUser, 403, DM_PERM,
                             "origin not allowed");
      return DM_FALSE;
    }
    pcCorsOrigin = pstReq->pcOrigin;
  }
  *ppcCorsOut = pcCorsOrigin;
  /* CORS OPTIONS 预检：无需 Authorization 即可返回 204 No Content + 合法 Origin CORS 头 */
  if ((NULL != pstReq->pcMethod) && (0 == strcmp(pstReq->pcMethod, "OPTIONS")))
  {
    if (NULL != pfTestReply)
    {
      pfTestReply(204, "", 0u, pvTestUser);
    }
    else
    {
      (void)bf__rpc_http_reply_cors(pstReq->u64ConnID, pcCorsOrigin, 204, "text/plain", NULL, 0u);
    }
    return DM_FALSE;
  }
  if ((NULL == pstReq->pu8Body) || (0u == pstReq->u32BodyLen))
  {
    bf__rpc_http_reply_imm_cors(pstReq->u64ConnID, pcCorsOrigin, pfTestReply, pvTestUser, 400,
                                DM_INVALID, "empty http rpc body");
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t bf__rpc_http_parse_and_auth(dm_in const dm_http_req_st *pstReq,
                                          dm_in const char *pcCorsOrigin,
                                          dm_in bf__rpc_http_reply_cb pfTestReply,
                                          dm_io void *pvTestUser, dm_out int64 *pi64EnvIDOut,
                                          dm_out uint32 *pu32LinkIDOut, dm_out uint32 *pu32RoleOut,
                                          dm_out uint8 *pu8FlagsOut, dm_out bool_t *pbSensOut,
                                          dm_out bool_t *pbBindOnOkOut)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  uint32 u32LinkID = 0u;
  uint32 u32ClaimedRole = DM_ROLE_UI;
  uint32 u32Role = 0u;
  uint8 u8Flags = 0u;
  int64 i64EnvID = 0;
  bool_t bSens = DM_FALSE;
  bool_t bAuthed = DM_FALSE;
  bool_t bHasAuthHdr = DM_FALSE;
  bf__rpc_tok_kind_et eHdrTok = BF_RPC_TOK_NONE;
  bf__rpc_tok_kind_et eBodyTok = BF_RPC_TOK_NONE;
  bf__rpc_conn_auth_st *pstEnt = NULL;
  int iHttpStatus = 200;
  const char *pcErrMsg = NULL;
  int iRoleRc = DM_OK;

  /* 全程使用 dm_json_read_sensitive 解析 HTTP 请求体，杜绝敏感字段在堆上留下未擦零副本 */
  pstDoc = dm_json_read_sensitive((const char *)pstReq->pu8Body, (size_t)pstReq->u32BodyLen,
                                  26u * 1024u * 1024u, &iErr);
  if (NULL == pstDoc)
  {
    bf__rpc_wipe_inbound(pstReq->pu8Body, (size_t)pstReq->u32BodyLen);
    bf__rpc_http_reply_imm_cors(pstReq->u64ConnID, pcCorsOrigin, pfTestReply, pvTestUser, 400,
                                (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid json envelope");
    return DM_FALSE;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  i64EnvID = dm_json_int(pstRoot, "/id", 0);
  u32LinkID = (uint32)dm_json_u64(pstRoot, "/linkId", 0u);
  if (0u == u32LinkID)
  {
    const char *pcMethod = dm_json_str(pstRoot, "/method", NULL);
    if (NULL != pcMethod)
    {
      const bf_rpc_meta_st *pstM = bf_api_local_rpc_find_by_name(pcMethod);
      if (NULL != pstM)
      {
        u32LinkID = pstM->u32LinkID;
      }
    }
  }
  if (BF_RPC_DM_HELLO == u32LinkID)
  {
    u32ClaimedRole = bf__ws_parse_role(
        dm_json_str(pstRoot, "/params/role", dm_json_str(pstRoot, "/role", NULL)));
    eBodyTok = bf__rpc_classify_auth_token(dm_json_str(pstRoot, "/params/token", ""));
  }
  dm_json_doc_free(pstDoc);

  bSens = bf_rpc_is_sensitive(u32LinkID);
  pstEnt = bf__rpc_conn_find(pstReq->u64ConnID);
  eHdrTok = bf__rpc_http_classify_req(pstReq, &bHasAuthHdr);
  if ((DM_TRUE == g_stLocalRpc.bHasAuthToken) && (DM_TRUE == bHasAuthHdr) &&
      (BF_RPC_TOK_NONE == eHdrTok))
  {
    bf__rpc_wipe_inbound(pstReq->pu8Body, (size_t)pstReq->u32BodyLen);
    bf__rpc_http_reply_imm_cors(pstReq->u64ConnID, pcCorsOrigin, pfTestReply, pvTestUser, 401,
                                DM_PERM, "unauthorized: invalid or conflicting auth header");
    return DM_FALSE;
  }
  bAuthed = ((BF_RPC_TOK_NONE != eHdrTok) || ((NULL != pstEnt) && (DM_TRUE == pstEnt->bAuthed)))
                ? DM_TRUE
                : DM_FALSE;
  if ((DM_TRUE == g_stLocalRpc.bHasAuthToken) && (BF_RPC_DEV_CLUSTER_ENROLL == u32LinkID) &&
      (DM_TRUE == bf__http_has_sensitive_transport_flag(pstReq)) &&
      (DM_TRUE == bf__rpc_http_handle_enroll_special(pstReq, bAuthed, i64EnvID, pcCorsOrigin,
                                                     pfTestReply, pvTestUser)))
  {
    return DM_FALSE;
  }
  iRoleRc = bf__rpc_http_resolve_role(
      pstReq, u32LinkID, (BF_RPC_DM_HELLO == u32LinkID) ? DM_TRUE : DM_FALSE,
      (BF_RPC_DM_PING == u32LinkID) ? DM_TRUE : DM_FALSE, eHdrTok, bHasAuthHdr, eBodyTok,
      u32ClaimedRole, pstEnt, &u32Role, &iHttpStatus, &pcErrMsg);
  if (DM_OK != iRoleRc)
  {
    if ((DM_TRUE == bSens) || (DM_TRUE == bf__http_has_sensitive_transport_flag(pstReq)))
    {
      bf__rpc_wipe_inbound(pstReq->pu8Body, (size_t)pstReq->u32BodyLen);
    }
    bf__rpc_http_reply_imm_cors(pstReq->u64ConnID, pcCorsOrigin, pfTestReply, pvTestUser,
                                iHttpStatus, iRoleRc, pcErrMsg);
    return DM_FALSE;
  }

  /* HTTP 敏感标志仅在鉴权通过且请求来自 /rpc/sensitive 路由时由传输层授予，普通 /rpc 严禁提权 */
  if ((DM_TRUE == bf__http_has_sensitive_transport_flag(pstReq)) &&
      ((DM_TRUE == bAuthed) || (BF_RPC_DM_HELLO == u32LinkID)))
  {
    u8Flags |= (uint8)DM_FRAME_F_SENSITIVE;
  }
  if ((DM_TRUE == bSens) && (0u == (u8Flags & (uint8)DM_FRAME_F_SENSITIVE)))
  {
    int iSensErr = (BF_RPC_PROXY_UPSTREAM_UPSERT == u32LinkID) ? BF_PROXY_E_SENSITIVE_REQUIRED
                                                               : BF_SEC_E_SENSITIVE_REQUIRED;
    bf__rpc_wipe_inbound(pstReq->pu8Body, (size_t)pstReq->u32BodyLen);
    bf__rpc_http_reply_imm_cors(pstReq->u64ConnID, pcCorsOrigin, pfTestReply, pvTestUser, 400,
                                iSensErr, "DM_FRAME_F_SENSITIVE (0x04) required");
    return DM_FALSE;
  }
  *pi64EnvIDOut = i64EnvID;
  *pu32LinkIDOut = u32LinkID;
  *pu32RoleOut = u32Role;
  *pu8FlagsOut = u8Flags;
  *pbSensOut = bSens;
  *pbBindOnOkOut = (BF_RPC_DM_HELLO == u32LinkID) ? DM_TRUE : DM_FALSE;
  return DM_TRUE;
}

void bf__rpc_handle_http_req(dm_in const dm_http_req_st *pstReq,
                             dm_in bf__rpc_http_reply_cb pfTestReply, dm_io void *pvTestUser)
{
  uint32 u32LinkID = 0u;
  uint32 u32Role = 0u;
  uint8 u8Flags = 0u;
  int64 i64EnvID = 0;
  const char *pcParams = "{}";
  size_t uParamsLen = 2u;
  bool_t bSens = DM_FALSE;
  bool_t bBindOnOk = DM_FALSE;
  const char *pcCorsOrigin = NULL;
  bf__link_reply_ctx_st *pstC = NULL;

  if (NULL == pstReq)
  {
    return;
  }
  if (DM_FALSE == g_stLocalRpc.bInited)
  {
    bool_t bSw = bf__rpc_session_is_switching();
    const char *pcOrig = ((NULL != pstReq->pcOrigin) && ('\0' != pstReq->pcOrigin[0]) &&
                          bf__rpc_http_origin_is_allowed(pstReq->pcOrigin))
                             ? pstReq->pcOrigin
                             : NULL;
    bf__rpc_wipe_inbound(pstReq->pu8Body, (size_t)pstReq->u32BodyLen);
    bf__rpc_http_reply_imm_cors(pstReq->u64ConnID, pcOrig, pfTestReply, pvTestUser, 503,
                                bSw ? BF_SEC_E_ACCOUNT_SWITCHING : DM_LINK_ERR_STATE,
                                bSw ? "account switch in progress" : "rpc server not initialized");
    return;
  }
  if ((DM_FALSE == bf__rpc_http_preflight(pstReq, pfTestReply, pvTestUser, &pcCorsOrigin)) ||
      (DM_FALSE == bf__rpc_http_parse_and_auth(pstReq, pcCorsOrigin, pfTestReply, pvTestUser,
                                               &i64EnvID, &u32LinkID, &u32Role, &u8Flags, &bSens,
                                               &bBindOnOk)))
  {
    return;
  }
  if (DM_OK != bf__json_extract_top_params((const char *)pstReq->pu8Body,
                                           (size_t)pstReq->u32BodyLen, &pcParams, &uParamsLen))
  {
    if ((DM_TRUE == bSens) || (0u != (u8Flags & (uint8)DM_FRAME_F_SENSITIVE)))
    {
      bf__rpc_wipe_inbound(pstReq->pu8Body, (size_t)pstReq->u32BodyLen);
    }
    bf__rpc_http_reply_imm_cors(pstReq->u64ConnID, pcCorsOrigin, pfTestReply, pvTestUser, 400,
                                DM_INVALID, "invalid /params object");
    return;
  }
  pstC = (bf__link_reply_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    if ((DM_TRUE == bSens) || (0u != (u8Flags & (uint8)DM_FRAME_F_SENSITIVE)))
    {
      bf__rpc_wipe_inbound(pstReq->pu8Body, (size_t)pstReq->u32BodyLen);
    }
    bf__rpc_http_reply_imm_cors(pstReq->u64ConnID, pcCorsOrigin, pfTestReply, pvTestUser, 500,
                                DM_ALLOC, "oom");
    return;
  }
  pstC->u64ConnID = pstReq->u64ConnID;
  pstC->bIsHttp = DM_TRUE;
  pstC->i64EnvelopeID = i64EnvID;
  pstC->bBindOnOk = bBindOnOk;
  pstC->u32BindRole = u32Role;
  if (NULL != pcCorsOrigin)
  {
    bf_str_copy(pstC->acCorsOrigin, sizeof(pstC->acCorsOrigin), pcCorsOrigin);
  }
  pstC->pfTestHttpReply = pfTestReply;
  pstC->pvTestUser = pvTestUser;

  (void)bf_api_local_rpc_dispatch_async(u32Role, u8Flags, u32LinkID, pcParams, uParamsLen,
                                        bf__on_link_dispatch_done, pstC);
  if ((DM_TRUE == bSens) || (0u != (u8Flags & (uint8)DM_FRAME_F_SENSITIVE)))
  {
    bf__rpc_wipe_inbound(pstReq->pu8Body, (size_t)pstReq->u32BodyLen);
  }
}

void bf__on_http_rpc(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser)
{
  (void)pvUser;
  bf__rpc_handle_http_req(pstReq, NULL, NULL);
}

void bf__on_http_rpc_sensitive(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser)
{
  (void)pvUser;
  bf__rpc_handle_http_req(pstReq, NULL, NULL);
}

void bf__on_http_cluster_peer_info(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser)
{
  bf_cluster_status_st stSt;
  bf_jbuf_st stB;
  char acTag[40];
  char acPub[65];

  (void)pvUser;
  if (NULL == pstReq)
  {
    return;
  }
  if (DM_FALSE == g_stLocalRpc.bInited)
  {
    bool_t bSw = bf__rpc_session_is_switching();
    bf__rpc_http_reply_imm(pstReq->u64ConnID, NULL, NULL, 503,
                           bSw ? BF_SEC_E_ACCOUNT_SWITCHING : DM_LINK_ERR_STATE,
                           bSw ? "account switch in progress" : "rpc server not initialized");
    return;
  }
  memset(&stSt, 0, sizeof(stSt));
  memset(acTag, 0, sizeof(acTag));
  memset(acPub, 0, sizeof(acPub));
  (void)bf_cluster_status_get(&stSt);
  if (DM_FALSE == bf__rpc_session_is_switching())
    (void)bf_cluster_lan_group_tag_get(acTag, sizeof(acTag));
  (void)bf_cluster_get_local_ed25519_pub_hex(acPub, sizeof(acPub));

  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_str(&stB, DM_FALSE, "device_id", stSt.acLocalDeviceID);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "sync_port", (uint64)bf_svc_sync_transport_port());
  bf__jbuf_kv_str(&stB, DM_TRUE, "role", (BF_CROLE_PRIMARY == stSt.eRole) ? "primary" : "follower");
  bf__jbuf_kv_u64(&stB, DM_TRUE, "cluster_epoch", stSt.u64ClusterEpoch);
  bf__jbuf_kv_str(&stB, DM_TRUE, "primary_device_id", stSt.acPrimaryDeviceID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "group_tag", acTag);
  bf__jbuf_kv_str(&stB, DM_TRUE, "ed25519_pub", acPub);
  bf__jbuf_append(&stB, "}");
  (void)dm_http_reply(pstReq->u64ConnID, 200, "application/json",
                      (NULL != stB.pcBuf) ? stB.pcBuf : "{}", (uint32)stB.uLen);
  bf__jbuf_fini(&stB);
}

/* ======================== /ws WebSocket 首帧 dm.hello 鉴权与 M2 推送 ======================== */

static bf__rpc_ws_conn_st *bf__ws_conn_find(dm_in dm_conn_id_t u64ConnID)
{
  uint32 u32I = 0u;
  if (DM_CONN_ID_INVALID == u64ConnID)
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_RPC_WS_CONN_CAP; u32I++)
  {
    if ((DM_TRUE == g_stLocalRpc.astWsConns[u32I].bUsed) &&
        (u64ConnID == g_stLocalRpc.astWsConns[u32I].u64ConnID))
    {
      return &g_stLocalRpc.astWsConns[u32I];
    }
  }
  return NULL;
}

static bf__rpc_ws_conn_st *bf__ws_conn_register(dm_in dm_conn_id_t u64ConnID, dm_in bool_t bAuthed,
                                                dm_in uint32 u32Role,
                                                dm_in bf__rpc_ws_send_cb pfSend,
                                                dm_io void *pvSendUser)
{
  bf__rpc_ws_conn_st *pstW = bf__ws_conn_find(u64ConnID);
  uint32 u32I = 0u;
  if ((DM_CONN_ID_INVALID == u64ConnID) || (DM_FALSE == bf__rpc_role_is_valid_single(u32Role)))
  {
    return NULL;
  }
  if (NULL == pstW)
  {
    for (u32I = 0u; u32I < BF_RPC_WS_CONN_CAP; u32I++)
    {
      if (DM_FALSE == g_stLocalRpc.astWsConns[u32I].bUsed)
      {
        pstW = &g_stLocalRpc.astWsConns[u32I];
        break;
      }
    }
  }
  if (NULL == pstW)
  {
    return NULL;
  }
  pstW->bUsed = DM_TRUE;
  pstW->u64ConnID = u64ConnID;
  pstW->bAuthed = bAuthed;
  pstW->u32Role = u32Role;
  pstW->u64AuthEpoch = bf__rpc_session_auth_epoch();
  pstW->pfSend = pfSend;
  pstW->pvSendUser = pvSendUser;
  if (DM_TRUE == bAuthed)
  {
    (void)bf_svc_push_sub_add(u64ConnID, 0u);
    if (NULL == pfSend)
    {
      bf__rpc_ws_keepalive_sync();
    }
  }
  return pstW;
}

static size_t bf__utf8_seq_len(dm_in const uint8 *pu8, dm_in size_t uRem)
{
  uint8 c = pu8[0];
  if (c < 0x80u)
    return 1u;
  if ((c >= 0xC2u) && (c <= 0xDFu) && (uRem >= 2u) && (0x80u == (pu8[1] & 0xC0u)))
    return 2u;
  if ((c >= 0xE0u) && (c <= 0xEFu) && (uRem >= 3u) && (0x80u == (pu8[1] & 0xC0u)) &&
      (0x80u == (pu8[2] & 0xC0u)) && !((0xE0u == c) && (pu8[1] < 0xA0u)) &&
      !((0xEDu == c) && (pu8[1] >= 0xA0u)))
    return 3u;
  if ((c >= 0xF0u) && (c <= 0xF4u) && (uRem >= 4u) && (0x80u == (pu8[1] & 0xC0u)) &&
      (0x80u == (pu8[2] & 0xC0u)) && (0x80u == (pu8[3] & 0xC0u)) &&
      !((0xF0u == c) && (pu8[1] < 0x90u)) && !((0xF4u == c) && (pu8[1] > 0x8Fu)))
    return 4u;
  return 0u;
}

int bf__ws_send_checked(dm_in const char *pcOp, dm_in dm_conn_id_t u64ConnID,
                        dm_in const char *pcData, dm_in size_t uLen)
{
  int iRc = DM_OK;
  const char *pcUse = pcData;
  char *pcSan = NULL;
  size_t uI = 0u;
  bool_t bBadUtf8 = DM_FALSE;

  /* RFC 6455 §8.1: TEXT 帧必须为合法 UTF-8；发现非法字节时原地替换 '?' 防浏览器断链 */
  while ((NULL != pcData) && (uI < uLen))
  {
    size_t uStep = bf__utf8_seq_len((const uint8 *)pcData + uI, uLen - uI);
    if (0u == uStep)
    {
      bBadUtf8 = DM_TRUE;
      break;
    }
    uI += uStep;
  }
  if (DM_TRUE == bBadUtf8)
  {
    pcSan = (char *)dm_malloc_tag(uLen, BF_RPC_MEM_TAG);
    if (NULL != pcSan)
    {
      for (uI = 0u; uI < uLen;)
      {
        size_t uStep = bf__utf8_seq_len((const uint8 *)pcData + uI, uLen - uI);
        if (uStep > 0u)
        {
          memcpy(pcSan + uI, pcData + uI, uStep);
          uI += uStep;
        }
        else
          pcSan[uI++] = '?';
      }
      pcUse = pcSan;
      {
        bf_dfx_ctx_st stDfx = {.pcOp = "WS_UTF8_SANITIZE"};
        BF_DFX_WARN_RL(&s_stWsUtf8WarnRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                       "op=%s conn=%llu len=%llu", pcOp, (unsigned long long)u64ConnID,
                       (unsigned long long)uLen);
      }
    }
  }
  iRc = dm_ws_send(u64ConnID, DM_FALSE, pcUse, (uint32)uLen);
  if (NULL != pcSan)
    dm_free_tag(pcSan);
  if (DM_OK != iRc)
  {
    bf_dfx_ctx_st stDfx = {.pcOp = "WS_SEND_FAIL", .i32Rc = iRc};
    g_stLocalRpc.u64WsPushSendFail++;
    BF_DFX_WARN_RL(&s_stWsSendWarnRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                   "op=%s conn=%llu err=%s len=%llu total_fail=%llu", pcOp,
                   (unsigned long long)u64ConnID, bf_errno_name(iRc), (unsigned long long)uLen,
                   (unsigned long long)g_stLocalRpc.u64WsPushSendFail);
  }
  return iRc;
}

static void bf__ws_emit(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcData, dm_in size_t uLen,
                        dm_in bool_t bCloseAfter, dm_in bf__rpc_ws_send_cb pfTestSend,
                        dm_io void *pvTestUser)
{
  if (NULL != pfTestSend)
  {
    if (DM_TRUE == bCloseAfter)
    {
      bf__rpc_ws_mark_closing(u64ConnID);
      bf__rpc_handle_ws_close(u64ConnID);
    }
    pfTestSend(u64ConnID, (NULL != pcData) ? pcData : "{}", uLen, bCloseAfter, pvTestUser);
    return;
  }
  if ((NULL != pcData) && (uLen > 0u))
  {
    (void)bf__ws_send_checked("emit", u64ConnID, pcData, uLen);
  }
  if (DM_TRUE == bCloseAfter)
  {
    int iCloseRc = DM_OK;
    bf__rpc_ws_mark_closing(u64ConnID);
    bf__rpc_handle_ws_close(u64ConnID);
    iCloseRc = dm_link_close(u64ConnID);
    if (DM_OK != iCloseRc)
    {
      bf_dfx_ctx_st stDfx = {.pcOp = "WS_CLOSE_FAIL", .i32Rc = iCloseRc};
      BF_DFX_WARN_RL(&s_stWsCloseWarnRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx, "conn=%llu err=%s",
                     (unsigned long long)u64ConnID, bf_errno_name(iCloseRc));
    }
  }
}

static void bf__ws_emit_str(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcJson,
                            dm_in bool_t bCloseAfter, dm_in bf__rpc_ws_send_cb pfTestSend,
                            dm_io void *pvTestUser)
{
  const char *pcOut = (NULL != pcJson) ? pcJson : "{}";
  bf__ws_emit(u64ConnID, pcOut, strlen(pcOut), bCloseAfter, pfTestSend, pvTestUser);
}

typedef struct bf__ws_reply_ctx
{
  dm_conn_id_t u64ConnID;
  uint32 u32LinkID;
  uint32 u32HelloRole;
  int64 i64EnvID;
  bool_t bIsHello;
  bool_t bHelloSameBoot;
  uint64 u64HelloLastPushSeq;
  char acHelloMobileDev[64];
  bf__rpc_ws_send_cb pfTestSend;
  void *pvTestUser;
} bf__ws_reply_ctx_st;

static void bf__rpc_ws_post_hello_replay(dm_in const bf__ws_reply_ctx_st *pstC,
                                         dm_in const char *pcRespJson, dm_in size_t uRespLen)
{
  bool_t bNeedSnap = DM_TRUE;
  uint32 u32Pending = 0u, u32Sent = 0u;
  dm_json_doc_t *pstD =
      ((DM_TRUE == pstC->bHelloSameBoot) && (NULL != pcRespJson) && (uRespLen > 0u))
          ? dm_json_read(pcRespJson, uRespLen, 4096u, NULL)
          : NULL;
  if (NULL != pstD)
  {
    const dm_json_val_t *pstR = dm_json_doc_root(pstD);
    bNeedSnap = dm_json_bool(pstR, "/need_snapshot", DM_TRUE);
    u32Pending = (uint32)dm_json_u64(pstR, "/replayed", 0u);
    dm_json_doc_free(pstD);
  }
  if ((DM_TRUE == pstC->bHelloSameBoot) && (DM_FALSE == bNeedSnap) && (u32Pending > 0u) &&
      (BF_PUSH_E_REPLAY_GAP ==
       push_replay_since(pstC->u64ConnID, pstC->u64HelloLastPushSeq, &u32Sent)))
  {
    char acGap[256];
    int iN = snprintf(acGap, sizeof(acGap),
                      "{\"topic\":%u,\"seq\":0,\"gap\":true,\"event\":\"REPLAY_GAP\","
                      "\"errorCode\":%d,\"payload\":{\"event\":\"REPLAY_GAP\","
                      "\"reason\":\"post_ack_replay_gap\",\"need_snapshot\":true,"
                      "\"server_push_seq\":%llu}}",
                      (unsigned)BF_TOPIC_BOT, BF_PUSH_E_REPLAY_GAP,
                      (unsigned long long)push_get_global_seq());
    if ((iN > 0) && ((size_t)iN < sizeof(acGap)))
      bf__ws_emit(pstC->u64ConnID, acGap, (size_t)iN, DM_FALSE, pstC->pfTestSend, pstC->pvTestUser);
  }
}

static void bf__on_ws_dispatch_done(dm_in int iRc, dm_in const char *pcRespJson,
                                    dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__ws_reply_ctx_st *pstC = (bf__ws_reply_ctx_st *)pvUser;
  bf_jbuf_st stEnv;
  bool_t bClose = DM_FALSE;

  if (NULL == pstC)
    return;
  if (DM_TRUE == pstC->bIsHello)
  {
    bf__rpc_ws_conn_st *pstReg = NULL;
    if ((DM_OK == iRc) &&
        ((DM_FALSE == bf__rpc_role_is_valid_single(pstC->u32HelloRole)) ||
         (NULL == (pstReg = bf__ws_conn_register(pstC->u64ConnID, DM_TRUE, pstC->u32HelloRole,
                                                 pstC->pfTestSend, pstC->pvTestUser))) ||
         (DM_FALSE == bf__rpc_conn_bind(pstC->u64ConnID, pstC->u32HelloRole))))
    {
      iRc = DM_PERM;
      pcRespJson = NULL;
      uRespLen = 0u;
    }
    else if ((DM_OK == iRc) && (NULL != pstReg) && ('\0' != pstC->acHelloMobileDev[0]))
    {
      bf__rpc_ws_mobile_track(pstReg, pstC->acHelloMobileDev);
    }
    if (DM_OK != iRc)
    {
      bf_dfx_ctx_st stDfx = {.pcOp = "WS_HELLO_AUTH_FAIL", .i32Rc = iRc};
      BF_DFX_WARN_RL(&s_stWsHelloFailRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                     "conn=%llu role=%u err=%s", (unsigned long long)pstC->u64ConnID,
                     (unsigned)pstC->u32HelloRole, bf_errno_name(iRc));
      bClose = DM_TRUE;
    }
  }
  bf__jbuf_init(&stEnv, uRespLen + 128u);
  bf__jbuf_append(&stEnv, "{");
  bf__jbuf_kv_i64(&stEnv, DM_FALSE, "id", pstC->i64EnvID);
  bf__jbuf_kv_u64(&stEnv, DM_TRUE, "link_id", (uint64)pstC->u32LinkID);
  bf__jbuf_kv_bool(&stEnv, DM_TRUE, "ok", (DM_OK == iRc) ? DM_TRUE : DM_FALSE);
  if (DM_OK == iRc)
    bf__jbuf_kv_raw(&stEnv, DM_TRUE, "result",
                    ((NULL != pcRespJson) && (uRespLen > 0u)) ? pcRespJson : "{}");
  else
    bf__rpc_append_err_field(&stEnv, iRc, pcRespJson, uRespLen);
  bf__jbuf_append(&stEnv, "}");
  bf__ws_emit(pstC->u64ConnID, (NULL != stEnv.pcBuf) ? stEnv.pcBuf : "{}", stEnv.uLen, bClose,
              pstC->pfTestSend, pstC->pvTestUser);
  bf__jbuf_fini(&stEnv);
  if ((DM_TRUE == pstC->bIsHello) && (DM_OK == iRc))
    bf__rpc_ws_post_hello_replay(pstC, pcRespJson, uRespLen);
  dm_free_tag(pstC);
}

static bool_t bf__ws_resolve_active_role(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32LinkID,
                                         dm_io bf__rpc_ws_conn_st *pstWs,
                                         dm_in bf__rpc_ws_send_cb pfTestSend,
                                         dm_io void *pvTestUser, dm_out uint32 *pu32RoleOut)
{
  if ((DM_TRUE == g_stLocalRpc.bHasAuthToken) &&
      ((NULL == pstWs) || (DM_FALSE == pstWs->bAuthed) ||
       (pstWs->u64AuthEpoch != bf__rpc_session_auth_epoch())))
  {
    bf_dfx_ctx_st stDfx = {.pcOp = "WS_UNAUTH_FRAME_KICK", .i32Rc = DM_PERM};
    BF_DFX_WARN_RL(&s_stWsUnauthKickRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                   "conn=%llu link_id=%u", (unsigned long long)u64ConnID, (unsigned)u32LinkID);
    bf__ws_emit_str(u64ConnID,
                    "{\"ok\":false,\"error\":{\"code\":-100008,\"name\":\"DM_PERM\",\"message\":"
                    "\"ws dm.hello auth required\"}}",
                    DM_TRUE, pfTestSend, pvTestUser);
    return DM_FALSE;
  }
  if ((DM_FALSE == g_stLocalRpc.bHasAuthToken) && (NULL == pstWs))
  {
    pstWs = bf__ws_conn_register(u64ConnID, DM_TRUE, DM_ROLE_UI, pfTestSend, pvTestUser);
  }
  if ((NULL == pstWs) || (DM_FALSE == pstWs->bAuthed) ||
      (DM_FALSE == bf__rpc_role_is_valid_single(pstWs->u32Role)))
  {
    bf__ws_emit_str(u64ConnID,
                    "{\"ok\":false,\"error\":{\"code\":-100008,\"name\":\"DM_PERM\",\"message\":"
                    "\"invalid or unbound ws role\"}}",
                    DM_TRUE, pfTestSend, pvTestUser);
    return DM_FALSE;
  }
  *pu32RoleOut = pstWs->u32Role;
  return DM_TRUE;
}

static void bf__ws_reject_not_inited(dm_in dm_conn_id_t u64ConnID, dm_io uint8 *pu8Data,
                                     dm_in uint32 u32Len, dm_in bf__rpc_ws_send_cb pfTestSend,
                                     dm_io void *pvTestUser)
{
  bool_t bSw = bf__rpc_session_is_switching();
  if ((NULL != pu8Data) && (u32Len > 0u))
  {
    bf__rpc_wipe_inbound(pu8Data, (size_t)u32Len);
  }
  bf__ws_emit_str(u64ConnID,
                  bSw ? "{\"ok\":false,\"error\":{\"code\":-202019,"
                        "\"name\":\"BF_SEC_E_ACCOUNT_SWITCHING\","
                        "\"message\":\"account switch in progress\"}}"
                      : "{\"ok\":false,\"error\":{\"code\":-100012,"
                        "\"name\":\"DM_LINK_ERR_STATE\","
                        "\"message\":\"rpc server not initialized\"}}",
                  DM_TRUE, pfTestSend, pvTestUser);
}

void bf__rpc_handle_ws_msg(dm_in dm_conn_id_t u64ConnID, dm_in bool_t bBinary, dm_io uint8 *pu8Data,
                           dm_in uint32 u32Len, dm_in bf__rpc_ws_send_cb pfTestSend,
                           dm_io void *pvTestUser)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  uint32 u32LinkID = 0u;
  uint32 u32ClaimedRole = 0u;
  uint32 u32BoundRole = 0u;
  uint32 u32DispatchRole = 0u;
  bf__rpc_tok_kind_et eHelloTok = BF_RPC_TOK_NONE;
  int64 i64EnvID = 0;
  bool_t bIsBridgeReply = DM_FALSE, bHelloSameBoot = DM_FALSE;
  uint64 u64HelloLastSeq = 0u;
  const char *pcMethod = NULL;
  const char *pcParams = "{}";
  size_t uParamsLen = 2u;
  bf__rpc_ws_conn_st *pstWs = NULL;
  bf__ws_reply_ctx_st *pstC = NULL;
  char acHelloMobileDev[64] = "";
  uint8 u8Flags = 0u;

  (void)bBinary;
  if (DM_FALSE == g_stLocalRpc.bInited)
  {
    bf__ws_reject_not_inited(u64ConnID, pu8Data, u32Len, pfTestSend, pvTestUser);
    return;
  }
  if ((NULL == pu8Data) || (0u == u32Len))
  {
    bf__ws_emit_str(u64ConnID,
                    "{\"ok\":false,\"error\":{\"code\":-100001,\"name\":\"DM_INVALID\",\"message\":"
                    "\"empty ws frame\"}}",
                    DM_FALSE, pfTestSend, pvTestUser);
    return;
  }

  /* 全程使用 dm_json_read_sensitive 解析入站 WS 帧，严禁从 URL query 读 token */
  pstDoc =
      dm_json_read_sensitive((const char *)pu8Data, (size_t)u32Len, 26u * 1024u * 1024u, &iErr);
  if (NULL == pstDoc)
  {
    char acErr[128];
    bf__rpc_wipe_inbound(pu8Data, (size_t)u32Len);
    (void)snprintf(acErr, sizeof(acErr),
                   "{\"ok\":false,\"error\":{\"code\":%d,\"name\":\"DM_JSON_SYNTAX\",\"message\":"
                   "\"invalid ws json\"}}",
                   DM_JSON_SYNTAX);
    bf__ws_emit_str(u64ConnID, acErr, DM_FALSE, pfTestSend, pvTestUser);
    return;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  i64EnvID = dm_json_int(pstRoot, "/id", 0);
  u32LinkID = (uint32)dm_json_u64(pstRoot, "/link_id", dm_json_u64(pstRoot, "/linkId", 0u));
  if (0u == u32LinkID)
  {
    pcMethod = dm_json_str(pstRoot, "/method", NULL);
    if (NULL != pcMethod)
    {
      const bf_rpc_meta_st *pstM = bf_api_local_rpc_find_by_name(pcMethod);
      if (NULL != pstM)
      {
        u32LinkID = pstM->u32LinkID;
      }
    }
  }
  u32ClaimedRole =
      bf__ws_parse_role(dm_json_str(pstRoot, "/params/role", dm_json_str(pstRoot, "/role", NULL)));
  if (BF_RPC_DM_HELLO == u32LinkID)
  {
    const char *pcBoot =
        dm_json_str(pstRoot, "/params/boot_id", dm_json_str(pstRoot, "/boot_id", ""));
    eHelloTok = bf__rpc_classify_auth_token_dev(
        dm_json_str(pstRoot, "/params/token", dm_json_str(pstRoot, "/token", "")), acHelloMobileDev,
        sizeof(acHelloMobileDev));
    bHelloSameBoot =
        (('\0' != pcBoot[0]) && (0 == strcmp(pcBoot, g_stLocalRpc.acBootID))) ? DM_TRUE : DM_FALSE;
    u64HelloLastSeq =
        dm_json_u64(pstRoot, "/params/last_push_seq", dm_json_u64(pstRoot, "/last_push_seq", 0u));
  }
  bIsBridgeReply = dm_json_bool(pstRoot, "/params/bridge_reply",
                                dm_json_bool(pstRoot, "/bridge_reply", DM_FALSE));
  dm_json_doc_free(pstDoc);

  pstWs = bf__ws_conn_find(u64ConnID);
  if (BF_RPC_DM_HELLO == u32LinkID)
  {
    const char *pcHelloErrJson = NULL;
    if (DM_OK != bf__rpc_ws_resolve_hello(u64ConnID, u32LinkID, pstWs, eHelloTok, u32ClaimedRole,
                                          &u32BoundRole, &pcHelloErrJson))
    {
      bf__rpc_wipe_inbound(pu8Data, (size_t)u32Len);
      bf__ws_emit_str(u64ConnID, pcHelloErrJson, DM_TRUE, pfTestSend, pvTestUser);
      return;
    }
    u32DispatchRole = u32BoundRole;
    u8Flags = (uint8)DM_FRAME_F_SENSITIVE;
  }
  else
  {
    if (DM_FALSE == bf__ws_resolve_active_role(u64ConnID, u32LinkID, pstWs, pfTestSend, pvTestUser,
                                               &u32DispatchRole))
    {
      bf__rpc_wipe_inbound(pu8Data, (size_t)u32Len);
      return;
    }
    if ((BF_RPC_TOOL_BROWSER_AUTOFILL == u32LinkID) && (DM_ROLE_SHELL == u32DispatchRole) &&
        (DM_TRUE == bIsBridgeReply))
    {
      u8Flags = (uint8)DM_FRAME_F_SENSITIVE;
    }
  }

  if (DM_OK !=
      bf__json_extract_top_params((const char *)pu8Data, (size_t)u32Len, &pcParams, &uParamsLen))
  {
    bf__rpc_wipe_inbound(pu8Data, (size_t)u32Len);
    bf__ws_emit_str(u64ConnID,
                    "{\"ok\":false,\"error\":{\"code\":-100001,\"name\":\"DM_INVALID\",\"message\":"
                    "\"invalid ws params\"}}",
                    DM_FALSE, pfTestSend, pvTestUser);
    return;
  }

  pstC = (bf__ws_reply_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    bf__rpc_wipe_inbound(pu8Data, (size_t)u32Len);
    return;
  }
  pstC->u64ConnID = u64ConnID;
  pstC->u32LinkID = u32LinkID;
  pstC->u32HelloRole = u32BoundRole;
  pstC->i64EnvID = i64EnvID;
  pstC->bIsHello = (BF_RPC_DM_HELLO == u32LinkID) ? DM_TRUE : DM_FALSE;
  pstC->bHelloSameBoot = bHelloSameBoot;
  pstC->u64HelloLastPushSeq = u64HelloLastSeq;
  bf_str_copy(pstC->acHelloMobileDev, sizeof(pstC->acHelloMobileDev), acHelloMobileDev);
  pstC->pfTestSend = pfTestSend;
  pstC->pvTestUser = pvTestUser;

  (void)bf_api_local_rpc_dispatch_async(u32DispatchRole, u8Flags, u32LinkID, pcParams, uParamsLen,
                                        bf__on_ws_dispatch_done, pstC);
  bf__rpc_wipe_inbound(pu8Data, (size_t)u32Len);
}

void bf__rpc_ws_mark_closing(dm_in dm_conn_id_t u64ConnID)
{
  bf__rpc_ws_conn_st *pstWs = bf__ws_conn_find(u64ConnID);
  if (NULL != pstWs)
  {
    pstWs->bServerClosing = DM_TRUE;
  }
}

void bf__rpc_handle_ws_close(dm_in dm_conn_id_t u64ConnID)
{
  bf__rpc_ws_conn_st *pstWs = bf__ws_conn_find(u64ConnID);
  if (NULL != pstWs)
  {
    bf__rpc_ws_mobile_untrack(pstWs);
    bf_svc_push_sub_remove(u64ConnID);
    memset(pstWs, 0, sizeof(*pstWs));
    bf__rpc_ws_keepalive_sync();
  }
  bf__rpc_conn_close_notify(u64ConnID);
}

void bf__on_ws_msg(dm_in dm_conn_id_t u64ConnID, dm_in bool_t bBinary, dm_in const uint8 *pu8Data,
                   dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)pvUser;
  bf__rpc_handle_ws_msg(u64ConnID, bBinary, (uint8 *)(uintptr_t)pu8Data, u32Len, NULL, NULL);
}

static const char *bf__ws_close_code_hint(dm_in uint16 u16Code)
{
  if (1000u == u16Code)
    return "normal";
  if (1001u == u16Code)
    return "going_away";
  if (1002u == u16Code)
    return "protocol_error";
  if (1005u == u16Code)
    return "no_status";
  if (1006u == u16Code)
    return "abnormal";
  if (1007u == u16Code)
    return "invalid_utf8";
  if (1009u == u16Code)
    return "frame_too_big";
  return "other";
}

static bf_dfx_rl_bucket_st g_stWsAbnormalRlBkt;

void bf__on_ws_close(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16Code, dm_io void *pvUser)
{
  const bf__rpc_ws_conn_st *pstWs = bf__ws_conn_find(u64ConnID);
  (void)pvUser;
  if ((1000u != u16Code) && (1001u != u16Code) && (1005u != u16Code) && (NULL != pstWs) &&
      (DM_TRUE == pstWs->bAuthed) && (DM_FALSE == pstWs->bServerClosing))
  {
    bf_dfx_ctx_st stDfx = {.pcOp = "WS_CONN_ABNORMAL", .i32Rc = (int32)u16Code};
    g_stLocalRpc.u64WsAbnormalClose++;
    BF_DFX_WARN_RL(&g_stWsAbnormalRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                   "conn=%llu code=%u hint=%s role=%u authed=%u total_abnormal=%llu",
                   (unsigned long long)u64ConnID, (unsigned)u16Code,
                   bf__ws_close_code_hint(u16Code), (unsigned)pstWs->u32Role,
                   (unsigned)pstWs->bAuthed, (unsigned long long)g_stLocalRpc.u64WsAbnormalClose);
  }
  bf__rpc_handle_ws_close(u64ConnID);
}

/* 点对角色定向直发 WS 帧（完全绕过 push_emit 2048 槽重放环；bZeroBuf=true 发完立即擦零） */
int bf__rpc_ws_send_to_role(dm_in uint32 u32RoleMask, dm_in uint16 u16TopicID,
                            dm_in const void *pvJson, dm_in uint32 u32Len, dm_in bool_t bZeroBuf)
{
  bf_jbuf_st stF;
  uint32 u32I = 0u;
  int iSent = 0;

  if (0u == u32RoleMask)
  {
    return 0;
  }
  bf__jbuf_init(&stF, (size_t)u32Len + 96u);
  bf__jbuf_append(&stF, "{");
  bf__jbuf_kv_u64(&stF, DM_FALSE, "topic", (uint64)u16TopicID);
  bf__jbuf_kv_u64(&stF, DM_TRUE, "seq", 0u);
  bf__jbuf_append(&stF, ",\"payload\":");
  if ((NULL != pvJson) && (u32Len > 0u))
  {
    bf__jbuf_append_n(&stF, (const char *)pvJson, (size_t)u32Len);
  }
  else
  {
    bf__jbuf_append_n(&stF, "{}", 2u);
  }
  bf__jbuf_append_n(&stF, "}", 1u);

  if ((DM_FALSE == stF.bOom) && (NULL != stF.pcBuf))
  {
    for (u32I = 0u; u32I < BF_RPC_WS_CONN_CAP; u32I++)
    {
      bf__rpc_ws_conn_st *pstWs = &g_stLocalRpc.astWsConns[u32I];
      if ((DM_FALSE == pstWs->bUsed) || (DM_FALSE == pstWs->bAuthed) ||
          (0u == (pstWs->u32Role & u32RoleMask)))
        continue;
      if (NULL != pstWs->pfSend)
      {
        pstWs->pfSend(pstWs->u64ConnID, stF.pcBuf, stF.uLen, DM_FALSE, pstWs->pvSendUser);
        iSent++;
      }
      else if (DM_OK == bf__ws_send_checked("send_to_role", pstWs->u64ConnID, stF.pcBuf, stF.uLen))
        iSent++;
    }
  }
  if ((DM_TRUE == bZeroBuf) && (NULL != stF.pcBuf) && (stF.uCap > 0u))
  {
    dm_crypto_zero(stF.pcBuf, stF.uCap);
  }
  bf__jbuf_fini(&stF);
  return iSent;
}

int bf__rpc_push_send_ws(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                         dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  bf__rpc_ws_conn_st *pstWs = bf__ws_conn_find(u64ConnID);
  bf_jbuf_st stF;
  int iRc = DM_OK;

  (void)pvUser;
  if ((NULL == pstWs) || (DM_FALSE == pstWs->bAuthed))
    return DM_PERM;
  g_stLocalRpc.u64WsPushSeq++;
  bf__jbuf_init(&stF, (size_t)u32Len + 96u);
  bf__jbuf_append(&stF, "{");
  bf__jbuf_kv_u64(&stF, DM_FALSE, "topic", (uint64)u16TopicID);
  bf__jbuf_kv_u64(&stF, DM_TRUE, "seq", push_get_current_emit_seq());
  bf__jbuf_append(&stF, ",\"payload\":");
  if ((NULL != pvJson) && (u32Len > 0u))
    bf__jbuf_append_n(&stF, (const char *)pvJson, (size_t)u32Len);
  else
    bf__jbuf_append_n(&stF, "{}", 2u);
  bf__jbuf_append_n(&stF, "}", 1u);

  if ((DM_TRUE == stF.bOom) || (NULL == stF.pcBuf))
  {
    bf__jbuf_fini(&stF);
    return DM_ALLOC;
  }
  if (NULL != pstWs->pfSend)
    pstWs->pfSend(u64ConnID, stF.pcBuf, stF.uLen, DM_FALSE, pstWs->pvSendUser);
  else
    iRc = bf__ws_send_checked("push_send", u64ConnID, stF.pcBuf, stF.uLen);
  bf__jbuf_fini(&stF);
  return iRc;
}
