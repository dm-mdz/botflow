/**
 ******************************************************************************
 * @file    bf_api_mcp_task_fwd.c
 * @brief   ANOM-9: MCP botflow_task_submit/accept/reject 本地执行与从节点跨库
 *          task_uid 映射 + Channel 2 透明转发主控（6147/6148/6149）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.mcp.task_fwd"

#include "bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "biz/task/bf_biz_task.h"
#include "svc/sync/bf_svc_sync.h"

#include <stdio.h>
#include <string.h>

#define BF_MCP_TASK_FWD_TMO_MS 12000u

typedef struct bf_mcp_task_local_ctx
{
  dm_conn_id_t u64ConnID;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
} bf_mcp_task_local_ctx_st;

typedef struct bf_mcp_task_fwd_ctx
{
  dm_conn_id_t u64ConnID;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  uint32 u32LinkID;
  int64 i64TaskID;
  char acExplicitTaskUID[BF_TASK_UID_CAP];
  char *pcText;
} bf_mcp_task_fwd_ctx_st;

static void bf_mcp__task_fwd_free(dm_io bf_mcp_task_fwd_ctx_st *pstF)
{
  if (NULL == pstF)
  {
    return;
  }
  if (NULL != pstF->pcText)
  {
    dm_free_tag(pstF->pcText);
  }
  dm_free_tag(pstF);
}

static void bf_mcp__on_local_task_submit_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_mcp_task_local_ctx_st *pstA = (bf_mcp_task_local_ctx_st *)pvUser;

  if (NULL == pstA)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iRc), pstA->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
  }
  else
  {
    bf_mcp__reply_tool_ok(pstA->u64ConnID, pstA->acRpcIDRaw, "{\"ok\":true}");
  }
  dm_free_tag(pstA);
}

static void bf_mcp__on_local_task_accept_done(dm_in int iRc,
                                              dm_in const bf_task_accept_res_st *pstRes,
                                              dm_io void *pvUser)
{
  bf_mcp_task_local_ctx_st *pstA = (bf_mcp_task_local_ctx_st *)pvUser;
  char acResp[160];

  if (NULL == pstA)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iRc), pstA->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
  }
  else if (NULL != pstRes)
  {
    (void)snprintf(acResp, sizeof(acResp),
                   "{\"ok\":true,\"id\":%lld,\"unblocked_count\":%u,\"batch_done\":%s}",
                   (long long)pstRes->i64ID, pstRes->u32UnblockedCount,
                   (DM_TRUE == pstRes->bBatchDone) ? "true" : "false");
    bf_mcp__reply_tool_ok(pstA->u64ConnID, pstA->acRpcIDRaw, acResp);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, 500, pstA->acRpcIDRaw, DM_FAILD, "empty result");
  }
  dm_free_tag(pstA);
}

static void bf_mcp__on_local_task_reject_done(dm_in int iRc,
                                              dm_in const bf_task_reject_res_st *pstRes,
                                              dm_io void *pvUser)
{
  bf_mcp_task_local_ctx_st *pstA = (bf_mcp_task_local_ctx_st *)pvUser;
  char acResp[160];

  if (NULL == pstA)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iRc), pstA->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
  }
  else if (NULL != pstRes)
  {
    (void)snprintf(acResp, sizeof(acResp),
                   "{\"ok\":true,\"id\":%lld,\"reject_count\":%d,\"status\":\"%s\"}",
                   (long long)pstRes->i64ID, pstRes->i32RejectCount, pstRes->acStatus);
    bf_mcp__reply_tool_ok(pstA->u64ConnID, pstA->acRpcIDRaw, acResp);
  }
  else
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, 500, pstA->acRpcIDRaw, DM_FAILD, "empty result");
  }
  dm_free_tag(pstA);
}

static int bf_mcp__build_task_fwd_json(dm_in const bf_mcp_task_fwd_ctx_st *pstF,
                                       dm_in const char *pcTaskUIDOpt,
                                       dm_in const char *pcProjUIDOpt, dm_out char **ppcOut,
                                       dm_out size_t *puLenOut)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  int iRc = DM_OK;

  *ppcOut = NULL;
  *puLenOut = 0u;
  if ((NULL != pcTaskUIDOpt) && ('\0' != pcTaskUIDOpt[0]))
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"task_uid\":");
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcTaskUIDOpt);
    }
  }
  else
  {
    char acHead[64];
    (void)snprintf(acHead, sizeof(acHead), "{\"id\":%lld", (long long)pstF->i64TaskID);
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  }
  if ((DM_OK == iRc) && (NULL != pcProjUIDOpt) && ('\0' != pcProjUIDOpt[0]))
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"proj_uid\":");
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcProjUIDOpt);
    }
  }
  if ((DM_OK == iRc) && (BF_RPC_TASK_SUBMIT == pstF->u32LinkID))
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"note\":");
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap,
                                       (NULL != pstF->pcText) ? pstF->pcText : "");
    }
  }
  else if ((DM_OK == iRc) && (BF_RPC_TASK_REJECT == pstF->u32LinkID))
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"reason\":");
    if (DM_OK == iRc)
    {
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap,
                                       (NULL != pstF->pcText) ? pstF->pcText : "");
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
  }
  if ((DM_OK != iRc) || (NULL == pcBuf))
  {
    dm_free_tag(pcBuf);
    return (DM_OK != iRc) ? iRc : DM_ALLOC;
  }
  *ppcOut = pcBuf;
  *puLenOut = uLen;
  return DM_OK;
}

static void bf_mcp__on_task_fwd_rpc_done(dm_in int iRc, dm_in const char *pcRespJson,
                                         dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf_mcp_task_fwd_ctx_st *pstF = (bf_mcp_task_fwd_ctx_st *)pvUser;
  dm_json_doc_t *pstDoc = NULL;
  int iErr = DM_OK;

  if (NULL == pstF)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstF->u64ConnID, bf_mcp__http_status_for_err(iRc), pstF->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    bf_mcp__task_fwd_free(pstF);
    return;
  }
  if ((NULL != pcRespJson) && (uRespLen > 0u))
  {
    pstDoc = dm_json_read(pcRespJson, uRespLen, 8192u, &iErr);
  }
  if (BF_RPC_TASK_SUBMIT == pstF->u32LinkID)
  {
    bf_mcp__reply_tool_ok(pstF->u64ConnID, pstF->acRpcIDRaw, "{\"ok\":true}");
  }
  else if (BF_RPC_TASK_ACCEPT == pstF->u32LinkID)
  {
    char acResp[160];
    int64 i64ID = pstF->i64TaskID;
    bool_t bBatchDone = DM_FALSE;
    uint32 u32Unblocked = 0u;
    if (NULL != pstDoc)
    {
      const dm_json_val_t *pstR = dm_json_doc_root(pstDoc);
      i64ID = dm_json_int(pstR, "/id", i64ID);
      bBatchDone = dm_json_bool(pstR, "/batch_done", DM_FALSE);
      for (u32Unblocked = 0u; u32Unblocked < BF_TASK_UNBLOCKED_MAX; u32Unblocked++)
      {
        char acPtr[48];
        (void)snprintf(acPtr, sizeof(acPtr), "/unblocked_task_ids/%u", (unsigned)u32Unblocked);
        if (dm_json_int(pstR, acPtr, -1) < 0)
        {
          break;
        }
      }
    }
    (void)snprintf(acResp, sizeof(acResp),
                   "{\"ok\":true,\"id\":%lld,\"unblocked_count\":%u,\"batch_done\":%s}",
                   (long long)i64ID, (unsigned)u32Unblocked,
                   (DM_TRUE == bBatchDone) ? "true" : "false");
    bf_mcp__reply_tool_ok(pstF->u64ConnID, pstF->acRpcIDRaw, acResp);
  }
  else
  {
    char acResp[160];
    int64 i64ID = pstF->i64TaskID;
    int32 i32RejectCnt = 0;
    const char *pcStatus = "DOING";
    if (NULL != pstDoc)
    {
      const dm_json_val_t *pstR = dm_json_doc_root(pstDoc);
      i64ID = dm_json_int(pstR, "/id", i64ID);
      i32RejectCnt = (int32)dm_json_int(pstR, "/reject_count", 0);
      pcStatus = dm_json_str(pstR, "/status", "DOING");
    }
    (void)snprintf(acResp, sizeof(acResp),
                   "{\"ok\":true,\"id\":%lld,\"reject_count\":%d,\"status\":\"%s\"}",
                   (long long)i64ID, (int)i32RejectCnt, pcStatus);
    bf_mcp__reply_tool_ok(pstF->u64ConnID, pstF->acRpcIDRaw, acResp);
  }
  if (NULL != pstDoc)
  {
    dm_json_doc_free(pstDoc);
  }
  bf_mcp__task_fwd_free(pstF);
}

static void bf_mcp__task_fwd_send(dm_io bf_mcp_task_fwd_ctx_st *pstF,
                                  dm_in const char *pcTaskUIDOpt, dm_in const char *pcProjUIDOpt)
{
  char *pcReq = NULL;
  size_t uLen = 0u;
  int iRc = DM_OK;

  iRc = bf_mcp__build_task_fwd_json(pstF, pcTaskUIDOpt, pcProjUIDOpt, &pcReq, &uLen);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstF->u64ConnID, 500, pstF->acRpcIDRaw, iRc, "out of memory");
    bf_mcp__task_fwd_free(pstF);
    return;
  }
  iRc = bf_svc_sync_rpc_call_primary(pstF->u32LinkID, 0u, pcReq, uLen, BF_MCP_TASK_FWD_TMO_MS,
                                     bf_mcp__on_task_fwd_rpc_done, pstF);
  dm_free_tag(pcReq);
  if (DM_OK != iRc)
  {
    if ((DM_NOT_FOUND == iRc) ||
        ((DM_INVALID == iRc) && (DM_FALSE == bf_svc_sync_has_authed_peer(NULL))))
    {
      bf_mcp__reply_rpc_err(
          pstF->u64ConnID, bf_mcp__http_status_for_err(BF_CLUSTER_E_DEVICE_OFFLINE),
          pstF->acRpcIDRaw, BF_CLUSTER_E_DEVICE_OFFLINE, "primary device offline");
    }
    else
    {
      bf_mcp__reply_rpc_err(pstF->u64ConnID, bf_mcp__http_status_for_err(iRc), pstF->acRpcIDRaw,
                            iRc, bf_errno_name(iRc));
    }
    bf_mcp__task_fwd_free(pstF);
  }
}

static void bf_mcp__on_task_uid_lookup_done(dm_in int iRc, dm_in const char *pcLocalTaskUID,
                                            dm_in const char *pcProjUID, dm_io void *pvUser)
{
  bf_mcp_task_fwd_ctx_st *pstF = (bf_mcp_task_fwd_ctx_st *)pvUser;
  const char *pcFinalUID = NULL;

  if (NULL == pstF)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstF->u64ConnID, bf_mcp__http_status_for_err(iRc), pstF->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    bf_mcp__task_fwd_free(pstF);
    return;
  }
  if ('\0' != pstF->acExplicitTaskUID[0])
  {
    pcFinalUID = pstF->acExplicitTaskUID;
  }
  else if ((NULL != pcLocalTaskUID) && ('\0' != pcLocalTaskUID[0]))
  {
    pcFinalUID = pcLocalTaskUID;
  }
  bf_mcp__task_fwd_send(pstF, pcFinalUID, pcProjUID);
}

static void bf_mcp__task_run_local(dm_in const bf_mcp_call_ctx_st *pstCtx, dm_in uint32 u32LinkID,
                                   dm_in const bf_task_ref_st *pstRef, dm_in const char *pcText)
{
  bf_mcp_task_local_ctx_st *pstA =
      (bf_mcp_task_local_ctx_st *)dm_calloc_tag(1u, sizeof(*pstA), DM_MEM_TAG_SCENARIO);
  int iRc = DM_OK;

  bool_t bSimpleID =
      ((NULL == pstRef->pcTaskUID) && (NULL == pstRef->pcProjUIDOpt) && (pstRef->i64ProjIDOpt <= 0))
          ? DM_TRUE
          : DM_FALSE;

  if (NULL == pstA)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstA->u64ConnID = pstCtx->u64ConnID;
  bf_str_copy(pstA->acRpcIDRaw, sizeof(pstA->acRpcIDRaw), pstCtx->acRpcIDRaw);

  if (BF_RPC_TASK_SUBMIT == u32LinkID)
  {
    iRc = (DM_TRUE == bSimpleID)
              ? bf_task_submit(pstRef->i64TaskID, pcText, bf_mcp__on_local_task_submit_done, pstA)
              : bf_task_submit_ex(pstRef, pcText, bf_mcp__on_local_task_submit_done, pstA);
  }
  else if (BF_RPC_TASK_ACCEPT == u32LinkID)
  {
    iRc = bf_task_accept_by(pstRef, pstCtx->i64BotID, bf_mcp__on_local_task_accept_done, pstA);
  }
  else
  {
    iRc = (DM_TRUE == bSimpleID)
              ? bf_task_reject(pstRef->i64TaskID, pcText, bf_mcp__on_local_task_reject_done, pstA)
              : bf_task_reject_ex(pstRef, pcText, bf_mcp__on_local_task_reject_done, pstA);
  }
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    dm_free_tag(pstA);
  }
}

bool_t bf_mcp__dispatch_task_fwd(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                 dm_in const char *pcToolName, dm_in const dm_json_val_t *pstRoot)
{
  uint32 u32LinkID = 0u;
  int64 i64TaskID = 0;
  const char *pcTaskUID = NULL;
  const char *pcText = "";
  bool_t bHasUID = DM_FALSE;
  char acPrimaryDev[64];

  if (0 == strcmp(pcToolName, "botflow_task_submit"))
  {
    u32LinkID = BF_RPC_TASK_SUBMIT;
  }
  else if (0 == strcmp(pcToolName, "botflow_task_accept"))
  {
    u32LinkID = BF_RPC_TASK_ACCEPT;
  }
  else if (0 == strcmp(pcToolName, "botflow_task_reject"))
  {
    u32LinkID = BF_RPC_TASK_REJECT;
  }
  else
  {
    return DM_FALSE;
  }

  /* 1. 权限守卫前置（从节点转发前即本地拦截，禁无权穿透主控；工头/一级项目管理均允许） */
  if ((BF_RPC_TASK_ACCEPT == u32LinkID) &&
      (DM_TRUE != bf_mcp_tier_at_least(pstCtx, BF_MCP_TIER_FOREMAN)))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "botflow_task_accept requires foreman or director bot");
    return DM_TRUE;
  }
  if ((BF_RPC_TASK_REJECT == u32LinkID) &&
      (DM_TRUE != bf_mcp_tier_at_least(pstCtx, BF_MCP_TIER_FOREMAN)))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "botflow_task_reject requires foreman or director bot");
    return DM_TRUE;
  }

  /* 2. 参数提取与基本校验 */
  i64TaskID = dm_json_int(pstRoot, "/params/arguments/task_id", 0);
  pcTaskUID = dm_json_str(pstRoot, "/params/arguments/task_uid", NULL);
  bHasUID = ((NULL != pcTaskUID) && ('\0' != pcTaskUID[0])) ? DM_TRUE : DM_FALSE;
  if ((i64TaskID <= 0) && (DM_FALSE == bHasUID))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing task_id or task_uid");
    return DM_TRUE;
  }
  if (BF_RPC_TASK_SUBMIT == u32LinkID)
  {
    pcText = dm_json_str(pstRoot, "/params/arguments/note",
                         dm_json_str(pstRoot, "/params/arguments/submit_note", ""));
    if (DM_TRUE != bf_mcp__check_text_limit(pstCtx, "note", pcText, BF_TASK_NOTE_MAX_BYTES))
    {
      return DM_TRUE;
    }
  }
  else if (BF_RPC_TASK_REJECT == u32LinkID)
  {
    pcText = dm_json_str(pstRoot, "/params/arguments/reason", NULL);
    if ((NULL == pcText) || ('\0' == pcText[0]))
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                            "missing task_id or reason");
      return DM_TRUE;
    }
    if (DM_TRUE != bf_mcp__check_text_limit(pstCtx, "reason", pcText, BF_TASK_SHORT_NOTE_MAX_BYTES))
    {
      return DM_TRUE;
    }
  }

  /* 3. 主控/单机走本机 L3；从节点走本地 UID 映射 + Channel 2 透明转发主控 */
  if (DM_FALSE == bf_svc_sync_rpc_resolve_primary(acPrimaryDev, sizeof(acPrimaryDev)))
  {
    bf_task_ref_st stRef = {i64TaskID, (DM_TRUE == bHasUID) ? pcTaskUID : NULL, NULL,
                            pstCtx->i64ProjID};
    bf_mcp__task_run_local(pstCtx, u32LinkID, &stRef, pcText);
    return DM_TRUE;
  }

  if (DM_FALSE == bf_svc_sync_has_authed_peer(acPrimaryDev))
  {
    int iHttp = bf_mcp__http_status_for_err(BF_CLUSTER_E_DEVICE_OFFLINE);
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, iHttp, pstCtx->acRpcIDRaw, BF_CLUSTER_E_DEVICE_OFFLINE,
                          "primary device offline");
    return DM_TRUE;
  }

  {
    bf_mcp_task_fwd_ctx_st *pstF =
        (bf_mcp_task_fwd_ctx_st *)dm_calloc_tag(1u, sizeof(*pstF), DM_MEM_TAG_SCENARIO);
    int iRc = DM_OK;
    if (NULL == pstF)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
      return DM_TRUE;
    }
    pstF->u64ConnID = pstCtx->u64ConnID;
    bf_str_copy(pstF->acRpcIDRaw, sizeof(pstF->acRpcIDRaw), pstCtx->acRpcIDRaw);
    pstF->u32LinkID = u32LinkID;
    pstF->i64TaskID = i64TaskID;
    if (DM_TRUE == bHasUID)
    {
      bf_str_copy(pstF->acExplicitTaskUID, sizeof(pstF->acExplicitTaskUID), pcTaskUID);
    }
    if ((NULL != pcText) && ('\0' != pcText[0]))
    {
      size_t uTextLen = strlen(pcText);
      pstF->pcText = (char *)dm_malloc_tag(uTextLen + 1u, DM_MEM_TAG_SCENARIO);
      if (NULL == pstF->pcText)
      {
        bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC,
                              "out of memory");
        bf_mcp__task_fwd_free(pstF);
        return DM_TRUE;
      }
      memcpy(pstF->pcText, pcText, uTextLen + 1u);
    }

    if ((DM_TRUE == bHasUID) && (pstCtx->i64ProjID <= 0))
    {
      bf_mcp__task_fwd_send(pstF, pstF->acExplicitTaskUID, NULL);
      return DM_TRUE;
    }
    iRc = bf_task_lookup_uid_async((DM_TRUE == bHasUID) ? 0 : i64TaskID, pstCtx->i64ProjID,
                                   bf_mcp__on_task_uid_lookup_done, pstF);
    if (DM_OK != iRc)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                            iRc, bf_errno_name(iRc));
      bf_mcp__task_fwd_free(pstF);
    }
  }
  return DM_TRUE;
}
