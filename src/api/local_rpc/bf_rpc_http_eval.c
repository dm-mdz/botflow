/**
 ******************************************************************************
 * @file    bf_rpc_http_eval.c
 * @brief   BF-868 POST /api/v1/ai/eval thin HTTP adapter.
 *          Zero sibling api/ includes: dispatches via BF_RPC_AGENT_SEMANTIC_JUDGE.
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.eval"

#include "api/local_rpc/bf_rpc_priv.h"

#include <dm/json.h>
#include <dm/mem.h>

#include <ctype.h>
#include <string.h>

#define BF_HTTP_EVAL_MAX_BODY 131072u
#define BF_HTTP_EVAL_RUBRIC_MAX 16384u
#define BF_HTTP_EVAL_EVIDENCE_MAX 98304u

typedef struct bf__http_eval_ctx
{
  dm_conn_id_t u64ConnID;
} bf__http_eval_ctx_st;

static void bf__eval_reply_err(dm_in dm_conn_id_t u64ConnID, dm_in int iStatus,
                               dm_in const char *pcCode, dm_in const char *pcDetail)
{
  bf_jbuf_st stB;
  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_str(&stB, DM_FALSE, "error", pcCode);
  bf__jbuf_kv_str(&stB, DM_TRUE, "detail", pcDetail);
  bf__jbuf_append(&stB, "}");
  if (DM_FALSE == stB.bOom)
    (void)dm_http_reply(u64ConnID, iStatus, "application/json", stB.pcBuf, (uint32)stB.uLen);
  bf__jbuf_fini(&stB);
}

static bool_t bf__eval_host_is_loopback(dm_in const char *pcHost)
{
  char acBuf[128];
  const char *pcCol = NULL;
  if ((NULL == pcHost) || ('\0' == pcHost[0]))
    return DM_TRUE;
  if (0 == strncmp(pcHost, "[::1]", 5u))
    return (('\0' == pcHost[5]) || (':' == pcHost[5])) ? DM_TRUE : DM_FALSE;
  bf_str_copy(acBuf, sizeof(acBuf), pcHost);
  pcCol = strchr(acBuf, ':');
  if ((NULL != pcCol) && (NULL == strchr(pcCol + 1, ':')))
    acBuf[pcCol - acBuf] = '\0';
  return bf__rpc_host_is_loopback(acBuf);
}

static bool_t bf__eval_check_bearer(dm_in const dm_http_req_st *pstReq)
{
  const char *pcAuth = (NULL != pstReq) ? pstReq->pcAuthHeader : NULL;
  if (DM_FALSE == g_stLocalRpc.bHasAuthToken)
    return DM_TRUE;
  if ((NULL == pcAuth) || (0 != strncmp(pcAuth, "Bearer ", 7u)) || ('\0' == pcAuth[7]))
    return DM_FALSE;
  return bf__rpc_verify_auth_token(pcAuth + 7u);
}

static bool_t bf__eval_validate_json(dm_in const dm_json_val_t *pstRoot,
                                     dm_out const char **ppcErrOut)
{
  const dm_json_val_t *pstRub = NULL;
  const dm_json_val_t *pstEv = NULL;
  const char *pcMode = NULL;
  size_t uLen = 0u;

  if ((NULL == pstRoot) || (DM_JSON_OBJ != dm_json_val_type(pstRoot)))
    return (*ppcErrOut = "request body must be a JSON object", DM_FALSE);
  pstRub = dm_json_obj_get(pstRoot, "rubric");
  if (NULL == pstRub)
    pstRub = dm_json_obj_get(pstRoot, "rubric_prompt");
  if ((NULL == pstRub) || (NULL == dm_json_val_str(pstRub, &uLen)) || (0u == uLen) ||
      (uLen > BF_HTTP_EVAL_RUBRIC_MAX))
    return (*ppcErrOut = "rubric must be 1..16384 bytes", DM_FALSE);
  pstEv = dm_json_obj_get(pstRoot, "evidence");
  if ((NULL != pstEv) &&
      ((NULL == dm_json_val_str(pstEv, &uLen)) || (uLen > BF_HTTP_EVAL_EVIDENCE_MAX)))
    return (*ppcErrOut = "evidence must be a string <=98304 bytes", DM_FALSE);
  pcMode = dm_json_str(pstRoot, "/mode", "binary");
  if (0 == strcmp(pcMode, "choice"))
  {
    const dm_json_val_t *pstArr = dm_json_obj_get(pstRoot, "choices");
    size_t uCnt = (NULL != pstArr) ? dm_json_arr_size(pstArr) : 0u;
    if ((uCnt < 2u) || (uCnt > 10u))
      return (*ppcErrOut = "choice mode requires 2..10 choices", DM_FALSE);
    for (size_t uI = 0u; uI < uCnt; uI++)
    {
      if ((NULL == dm_json_val_str(dm_json_arr_get(pstArr, uI), &uLen)) || (0u == uLen) ||
          (uLen >= 64u))
        return (*ppcErrOut = "each choice must be a non-empty string <64 bytes", DM_FALSE);
    }
  }
  else if (0 == strcmp(pcMode, "rubric"))
  {
    const dm_json_val_t *pstSc = dm_json_obj_get(pstRoot, "rubric_scale");
    int64 i64Min = 0, i64Max = 0;
    if ((NULL == pstSc) || (DM_FALSE == dm_json_val_int(dm_json_obj_get(pstSc, "min"), &i64Min)) ||
        (DM_FALSE == dm_json_val_int(dm_json_obj_get(pstSc, "max"), &i64Max)) || (i64Min >= i64Max))
      return (*ppcErrOut = "rubric mode requires rubric_scale with min < max", DM_FALSE);
  }
  else if (0 != strcmp(pcMode, "binary"))
  {
    return (*ppcErrOut = "mode must be binary|choice|rubric", DM_FALSE);
  }
  return DM_TRUE;
}

static void bf__eval_on_rpc_done(dm_in int iRc, dm_in const char *pcResp, dm_in size_t uLen,
                                 dm_io void *pvUser)
{
  bf__http_eval_ctx_st *pstC = (bf__http_eval_ctx_st *)pvUser;
  if (NULL == pstC)
    return;
  if ((DM_BUSY == iRc) ||
      ((NULL != pcResp) && (uLen > 0u) && (NULL != strstr(pcResp, "\"error_code\":\"BUSY\""))))
    bf__eval_reply_err(pstC->u64ConnID, 429, "too_many_requests", "concurrency limit reached");
  else if ((DM_INVALID == iRc) || (DM_RANGE == iRc))
    bf__eval_reply_err(pstC->u64ConnID, 400, "bad_request", "invalid evaluation parameters");
  else if ((DM_OK != iRc) || (NULL == pcResp) || (0u == uLen))
    bf__eval_reply_err(pstC->u64ConnID, 500, "internal_error", "evaluation dispatch failed");
  else
    (void)dm_http_reply(pstC->u64ConnID, 200, "application/json", pcResp, (uint32)uLen);
  dm_free_tag(pstC);
}

void bf__on_http_ai_eval(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser)
{
  const char *pcErr = NULL;
  bool_t bLan = DM_FALSE;
  dm_json_doc_t *pstDoc = NULL;
  bf__http_eval_ctx_st *pstCtx = NULL;
  const char *pcBody = NULL;
  size_t uBodyLen = 0u;
  char *pcNorm = NULL;
  int iErr = DM_OK, iRc = DM_OK;

  (void)pvUser;
  if (NULL == pstReq)
    return;
  if ((NULL == pstReq->pcMethod) || (0 != strcmp(pstReq->pcMethod, "POST")))
    return (void)bf__eval_reply_err(pstReq->u64ConnID, 405, "method_not_allowed", "POST required");
  bLan =
      (DM_FALSE == bf__rpc_host_is_loopback(g_stLocalRpc.stOpt.pcLocalHost)) ? DM_TRUE : DM_FALSE;
  if ((DM_FALSE == bf__eval_host_is_loopback(dm_http_req_header_get(pstReq, "Host"))) &&
      (DM_FALSE == bLan))
    return (void)bf__eval_reply_err(pstReq->u64ConnID, 403, "forbidden", "loopback host required");
  if (DM_FALSE == bf__eval_check_bearer(pstReq))
    return (void)bf__eval_reply_err(pstReq->u64ConnID, 401, "unauthorized",
                                    "valid Bearer token required");
  if ((pstReq->u32BodyLen > BF_HTTP_EVAL_MAX_BODY) ||
      ((DM_TRUE == pstReq->bHasContentLength) &&
       (pstReq->u64ContentLength > (uint64)BF_HTTP_EVAL_MAX_BODY)))
    return (void)bf__eval_reply_err(pstReq->u64ConnID, 413, "payload_too_large",
                                    "body exceeds 131072 bytes");
  if ((NULL == pstReq->pu8Body) || (0u == pstReq->u32BodyLen))
    return (void)bf__eval_reply_err(pstReq->u64ConnID, 400, "bad_request", "empty request body");
  pstDoc = dm_json_read((const char *)pstReq->pu8Body, (size_t)pstReq->u32BodyLen,
                        BF_HTTP_EVAL_MAX_BODY, &iErr);
  if ((NULL == pstDoc) || (DM_FALSE == bf__eval_validate_json(dm_json_doc_root(pstDoc), &pcErr)))
  {
    dm_json_doc_free(pstDoc);
    return (void)bf__eval_reply_err(pstReq->u64ConnID, 400, "bad_request",
                                    (NULL != pcErr) ? pcErr : "invalid JSON body");
  }
  pcBody = (const char *)pstReq->pu8Body;
  uBodyLen = (size_t)pstReq->u32BodyLen;
  if (NULL == dm_json_obj_get(dm_json_doc_root(pstDoc), "evidence"))
  {
    bf_jbuf_st stB;
    size_t uTrim = uBodyLen;
    while ((uTrim > 0u) && (0 != isspace((unsigned char)pcBody[uTrim - 1u])))
      uTrim--;
    if ((uTrim > 0u) && ('}' == pcBody[uTrim - 1u]))
    {
      bf__jbuf_init(&stB, uTrim + 24u);
      bf__jbuf_append_n(&stB, pcBody, uTrim - 1u);
      bf__jbuf_append(&stB, ",\"evidence\":\"\"}");
      if (DM_FALSE == stB.bOom)
      {
        pcNorm = stB.pcBuf;
        pcBody = pcNorm;
        uBodyLen = stB.uLen;
      }
      else
        bf__jbuf_fini(&stB);
    }
  }
  dm_json_doc_free(pstDoc);
  pstCtx = (bf__http_eval_ctx_st *)dm_calloc_tag(1u, sizeof(*pstCtx), BF_RPC_MEM_TAG);
  if (NULL == pstCtx)
    return (dm_free_tag(pcNorm),
            (void)bf__eval_reply_err(pstReq->u64ConnID, 500, "internal_error", "out of memory"));
  pstCtx->u64ConnID = pstReq->u64ConnID;
  iRc = bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_AGENT_SEMANTIC_JUDGE, pcBody,
                                        uBodyLen, bf__eval_on_rpc_done, pstCtx);
  dm_free_tag(pcNorm);
  if (DM_OK != iRc)
    bf__eval_on_rpc_done(iRc, NULL, 0u, pstCtx);
}
