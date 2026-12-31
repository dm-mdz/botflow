/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_core_sub.c
 * @brief   L4 Local RPC 核心子分发器：proc.* / sec.* / catalog.* / acct.*。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.core.sub"

#include "bf_rpc_priv.h"
#include "bf_rpc_proxy_catalog.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "svc/usage/bf_svc_catalog.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"

#include <string.h>

/* 统一异步 op 回调封装（M4/M6/L4 共享） */
void bf__rpc_on_simple_rc(dm_in int iRc, dm_io void *pvUser)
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

static void bf__on_provider_op_done(dm_in int iRc, dm_io void *pvUser)
{
  if (DM_OK == iRc)
  {
    bf_cluster_sync_local_harnesses();
  }
  bf__rpc_on_simple_rc(iRc, pvUser);
}

static void bf__on_asset_id_done(dm_in int iRc, dm_in int64 i64AssetID, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  if (NULL == pstW)
  {
    return;
  }
  if (DM_OK == iRc)
  {
    bf_jbuf_st stB;
    bf__jbuf_init(&stB, 96u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "id", i64AssetID);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  }
  else
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, iRc, NULL);
  }
  dm_free_tag(pstW);
}

static void bf__on_asset_list_done(dm_in int iRc, dm_in const bf_acct_asset_item_st *pastItems,
                                   dm_in uint32 u32Count, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  uint32 u32I = 0u;
  if (NULL == pstW)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, iRc, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{\"items\":[");
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    uint32 u32J = 0u;
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_i64(&stB, DM_FALSE, "id", pastItems[u32I].i64AssetID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "kind", pastItems[u32I].acKind);
    bf__jbuf_kv_str(&stB, DM_TRUE, "name", pastItems[u32I].acName);
    bf__jbuf_kv_str(&stB, DM_TRUE, "source", pastItems[u32I].acSource);
    bf__jbuf_kv_str(&stB, DM_TRUE, "spec_json", pastItems[u32I].acSpecJson);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "assigned", pastItems[u32I].bAssigned);
    bf__jbuf_append(&stB, ",\"assignments\":[");
    for (u32J = 0u; u32J < pastItems[u32I].u32AssignCount; u32J++)
    {
      if (u32J > 0u)
      {
        bf__jbuf_append_n(&stB, ",", 1u);
      }
      bf__jbuf_append(&stB, "{");
      bf__jbuf_kv_i64(&stB, DM_FALSE, "proj_id", pastItems[u32I].astAssigns[u32J].i64ProjID);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "bot_id", pastItems[u32I].astAssigns[u32J].i64BotID);
      bf__jbuf_kv_bool(&stB, DM_TRUE, "enabled", pastItems[u32I].astAssigns[u32J].bEnabled);
      bf__jbuf_append(&stB, "}");
    }
    bf__jbuf_append(&stB, "]}");
  }
  bf__jbuf_append(&stB, "]}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__on_provider_list_done(dm_in int iRc,
                                      dm_in const bf_acct_provider_item_st *pastItems,
                                      dm_in uint32 u32Count, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  uint32 u32I = 0u;
  if (NULL == pstW)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, iRc, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{\"providers\":[");
  for (u32I = 0u; (u32I < u32Count) && (NULL != pastItems); u32I++)
  {
    bool_t bHasSec = ('\0' != pastItems[u32I].acSecretRef[0]) ? DM_TRUE : DM_FALSE;
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_i64(&stB, DM_FALSE, "id", pastItems[u32I].i64ProviderID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "vendor", pastItems[u32I].acVendor);
    bf__jbuf_kv_str(&stB, DM_TRUE, "name", pastItems[u32I].acName);
    bf__jbuf_kv_str(&stB, DM_TRUE, "label", pastItems[u32I].acName);
    bf__jbuf_kv_str(&stB, DM_TRUE, "auth_kind", pastItems[u32I].acAuthKind);
    bf__jbuf_kv_str(&stB, DM_TRUE, "base_url", pastItems[u32I].acBaseUrl);
    bf__jbuf_kv_str(&stB, DM_TRUE, "default_model", pastItems[u32I].acDefaultModel);
    bf__jbuf_kv_str(&stB, DM_TRUE, "secret_ref", pastItems[u32I].acSecretRef);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "has_secret", bHasSec);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "is_active", pastItems[u32I].bIsActive);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "updated_ms", pastItems[u32I].i64UpdatedMs);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "]}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

/* ========================================================================== */
/* proc.* 与 sec.* 子分发                                                      */
/* ========================================================================== */

static int bf__rpc_handle_proc_ops(dm_in uint32 u32LinkID, dm_in const dm_json_val_t *pstRoot,
                                   dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_jbuf_st stB;
  int iRc = DM_OK;

  if (BF_RPC_PROC_LIST == u32LinkID)
  {
    bf_proc_info_st astP[BF_PROC_MAX];
    uint32 u32Cnt = 0u;
    uint32 u32I = 0u;
    (void)proc_list(astP, BF_PROC_MAX, &u32Cnt);
    bf__jbuf_init(&stB, 512u);
    bf__jbuf_append(&stB, "{\"procs\":[");
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      if (u32I > 0u)
      {
        bf__jbuf_append_n(&stB, ",", 1u);
      }
      bf__jbuf_append(&stB, "{");
      bf__jbuf_kv_u64(&stB, DM_FALSE, "handle", (uint64)astP[u32I].hProc);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "pid", (int64)astP[u32I].iPid);
      bf__jbuf_kv_str(&stB, DM_TRUE, "label", astP[u32I].acLabel);
      bf__jbuf_kv_u64(&stB, DM_TRUE, "state", (uint64)astP[u32I].u8State);
      bf__jbuf_kv_u64(&stB, DM_TRUE, "holds", (uint64)astP[u32I].u32Holds);
      bf__jbuf_append(&stB, "}");
    }
    bf__jbuf_append(&stB, "]}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  if (BF_RPC_PROC_STOP == u32LinkID)
  {
    bf_proc_h hProc = (bf_proc_h)dm_json_u64(pstRoot, "/handle", 0u);
    iRc = proc_stop(hProc);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bf__rpc_emit_ok(pfDone, pvUser);
    return DM_OK;
  }
  if (BF_RPC_PROC_REAP == u32LinkID)
  {
    uint32 u32Clean = 0u;
    uint32 u32Skip = 0u;
    iRc = bf_svc_proc_reap_orphans(&u32Clean, &u32Skip);
    bf__jbuf_init(&stB, 128u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", (DM_OK == iRc) ? DM_TRUE : DM_FALSE);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "cleaned", (uint64)u32Clean);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "skipped", (uint64)u32Skip);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  {
    const char *pcBin = dm_json_str(pstRoot, "/bin", "");
    char acPath[512];
    bool_t bFound = DM_FALSE;
    if ('\0' == pcBin[0])
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "bin required");
      return DM_INVALID;
    }
    memset(acPath, 0, sizeof(acPath));
    bFound = catalog_find_bin_in_path(pcBin, acPath, sizeof(acPath));
    bf__jbuf_init(&stB, 256u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_str(&stB, DM_FALSE, "bin", pcBin);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "found", bFound);
    bf__jbuf_kv_str(&stB, DM_TRUE, "path", (DM_TRUE == bFound) ? acPath : "");
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
}

static int bf__rpc_handle_sec_todo_vault_list(dm_in uint32 u32LinkID,
                                              dm_in const dm_json_val_t *pstRoot,
                                              dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_jbuf_st stB;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if (BF_RPC_SEC_TODO_LIST == u32LinkID)
  {
    bf_sec_todo_item_st *pastTodos =
        (bf_sec_todo_item_st *)dm_calloc_tag(128u, sizeof(*pastTodos), BF_RPC_MEM_TAG);
    const char *pcStatus = dm_json_str(pstRoot, "/status", NULL);
    if (NULL == pastTodos)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
    iRc = gate_todo_list(dm_json_int(pstRoot, "/proj_id", 0),
                         ((NULL != pcStatus) && ('\0' != pcStatus[0])) ? pcStatus : NULL, pastTodos,
                         128u, &u32Cnt);
    if (DM_OK != iRc)
    {
      dm_free_tag(pastTodos);
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bf__jbuf_init(&stB, 512u);
    bf__jbuf_append(&stB, "{\"items\":[");
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      if (u32I > 0u)
      {
        bf__jbuf_append_n(&stB, ",", 1u);
      }
      bf__jbuf_append(&stB, "{");
      bf__jbuf_kv_str(&stB, DM_FALSE, "todo_id", pastTodos[u32I].acTodoID);
      bf__jbuf_kv_str(&stB, DM_TRUE, "kind", pastTodos[u32I].acKind);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "proj_id", pastTodos[u32I].i64ProjID);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "bot_id", pastTodos[u32I].i64BotID);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "conv_id", pastTodos[u32I].i64ConvID);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "turn_id", pastTodos[u32I].i64TurnID);
      bf__jbuf_kv_str(&stB, DM_TRUE, "title", pastTodos[u32I].acTitle);
      bf__jbuf_kv_str(&stB, DM_TRUE, "detail_json", pastTodos[u32I].acDetailJson);
      bf__jbuf_kv_str(&stB, DM_TRUE, "status", pastTodos[u32I].acStatus);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "created_ms", pastTodos[u32I].i64CreatedMs);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "expire_ms", pastTodos[u32I].i64ExpireMs);
      bf__jbuf_append(&stB, "}");
    }
    bf__jbuf_append(&stB, "]}");
    dm_free_tag(pastTodos);
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  {
    bf_sec_vault_meta_st *pastMeta =
        (bf_sec_vault_meta_st *)dm_calloc_tag(128u, sizeof(*pastMeta), BF_RPC_MEM_TAG);
    if (NULL == pastMeta)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
    iRc = gate_vault_list_meta(dm_json_str(pstRoot, "/scope", NULL), pastMeta, 128u, &u32Cnt);
    if (DM_OK != iRc)
    {
      dm_free_tag(pastMeta);
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bf__jbuf_init(&stB, 512u);
    bf__jbuf_append(&stB, "{\"items\":[");
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      if (u32I > 0u)
      {
        bf__jbuf_append_n(&stB, ",", 1u);
      }
      bf__jbuf_append(&stB, "{");
      bf__jbuf_kv_str(&stB, DM_FALSE, "ref_id", pastMeta[u32I].acRefID);
      bf__jbuf_kv_str(&stB, DM_TRUE, "scope", pastMeta[u32I].acScope);
      bf__jbuf_kv_str(&stB, DM_TRUE, "username", pastMeta[u32I].acUsername);
      bf__jbuf_kv_str(&stB, DM_TRUE, "note", pastMeta[u32I].acNote);
      bf__jbuf_kv_str(&stB, DM_TRUE, "owner_device_id", pastMeta[u32I].acOwnerDeviceID);
      bf__jbuf_kv_str(&stB, DM_TRUE, "secret_kind", pastMeta[u32I].acSecretKind);
      bf__jbuf_kv_str(&stB, DM_TRUE, "meta_json", pastMeta[u32I].acMetaJson);
      bf__jbuf_kv_bool(&stB, DM_TRUE, "has_local_secret", pastMeta[u32I].bHasLocalSecret);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "updated_ms", pastMeta[u32I].i64UpdatedMs);
      bf__jbuf_append(&stB, "}");
    }
    bf__jbuf_append(&stB, "]}");
    dm_free_tag(pastMeta);
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
}

static int bf__rpc_handle_sec_grant_list(dm_in const dm_json_val_t *pstRoot,
                                         dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_sec_grant_item_st *pastGrants =
      (bf_sec_grant_item_st *)dm_calloc_tag(256u, sizeof(*pastGrants), BF_RPC_MEM_TAG);
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  bf_jbuf_st stB;
  int iRc = DM_OK;

  if (NULL == pastGrants)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  iRc = gate_grant_list(dm_json_int(pstRoot, "/proj_id", 0), dm_json_int(pstRoot, "/bot_id", 0),
                        pastGrants, 256u, &u32Cnt);
  if (DM_OK != iRc)
  {
    dm_free_tag(pastGrants);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{\"items\":[");
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_i64(&stB, DM_FALSE, "proj_id", pastGrants[u32I].i64ProjID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "bot_id", pastGrants[u32I].i64BotID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "tool", pastGrants[u32I].acTool);
    bf__jbuf_kv_str(&stB, DM_TRUE, "pattern", pastGrants[u32I].acPattern);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "]}");
  dm_free_tag(pastGrants);
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

static int bf__rpc_handle_sec_mutations(dm_in uint32 u32LinkID, dm_in const dm_json_val_t *pstRoot,
                                        dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_jbuf_st stB;
  int iRc = DM_OK;

  if (BF_RPC_SEC_VAULT_DELETE == u32LinkID)
  {
    const char *pcRef = dm_json_str(pstRoot, "/ref_id", "");
    if ('\0' == pcRef[0])
    {
      pcRef = dm_json_str(pstRoot, "/id", "");
    }
    iRc = gate_vault_delete(pcRef);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bf__rpc_emit_ok(pfDone, pvUser);
    return DM_OK;
  }
  if (BF_RPC_SEC_DELEGATE_SET == u32LinkID)
  {
    int64 i64Proj = dm_json_int(pstRoot, "/proj_id", 0);
    int64 i64Bot = dm_json_int(pstRoot, "/bot_id", 0);
    uint32 u32Mask = (uint32)dm_json_u64(pstRoot, "/scope_mask", 0u);
    bool_t bEn = dm_json_bool(pstRoot, "/enabled", DM_TRUE);
    bf__rpc_async_wrap_st *pstW =
        (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
    if (NULL == pstW)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
    pstW->pfDone = pfDone;
    pstW->pvUser = pvUser;
    iRc = gate_delegate_set(i64Proj, i64Bot, u32Mask, bEn, bf__rpc_on_simple_rc, pstW);
    if (DM_OK != iRc)
    {
      dm_free_tag(pstW);
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    return DM_OK;
  }
  if (BF_RPC_SEC_GRANT_REVOKE == u32LinkID)
  {
    int64 i64ID = dm_json_int(pstRoot, "/id", 0);
    int64 i64Proj = dm_json_int(pstRoot, "/proj_id", 0);
    int64 i64Bot = dm_json_int(pstRoot, "/bot_id", 0);
    const char *pcTool = dm_json_str(pstRoot, "/tool", "");
    const char *pcPat = dm_json_str(pstRoot, "/pattern", "");
    bf__rpc_async_wrap_st *pstW =
        (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
    if (NULL == pstW)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
    pstW->pfDone = pfDone;
    pstW->pvUser = pvUser;
    if ((i64ID > 0) && ('\0' == pcTool[0]))
    {
      iRc = gate_grant_revoke_by_id(i64ID, bf__rpc_on_simple_rc, pstW);
    }
    else
    {
      iRc = gate_grant_revoke(i64Proj, i64Bot, pcTool, pcPat, bf__rpc_on_simple_rc, pstW);
    }
    if (DM_OK != iRc)
    {
      dm_free_tag(pstW);
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    return DM_OK;
  }
  {
    int64 i64Proj = dm_json_int(pstRoot, "/proj_id", 0);
    int64 i64Bot = dm_json_int(pstRoot, "/bot_id", 0);
    const char *pcScope = dm_json_str(pstRoot, "/scope", "");
    bf_sec_ticket_out_st stT;
    memset(&stT, 0, sizeof(stT));
    iRc = gate_ticket_issue(i64Proj, i64Bot, pcScope, bf_now_utc_ms(), &stT);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bf__jbuf_init(&stB, 256u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_str(&stB, DM_FALSE, "ticket_id", stT.acTicketID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "todo_id", stT.acTicketID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "target_x25519_pub_hex", stT.acTargetPubHex);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "expires_ms", stT.i64ExpireMs);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
}

static int bf__rpc_handle_sec_vault_grant_set(dm_in const dm_json_val_t *pstRoot,
                                              dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_cluster_status_st stCl;
  bf_sec_vault_grant_req_st stReq;
  bf_jbuf_st stB;
  char acGrantID[65];
  int64 i64Now = bf_now_utc_ms();
  int64 i64MaxExp = i64Now + BF_VAULT_LEASE_TTL_MS;
  int64 i64TtlSec = 0;
  int64 i64RemMs = 0;
  int64 i64RespTtlSec = 0;
  int iRc = DM_OK;

  memset(&stCl, 0, sizeof(stCl));
  if ((DM_OK == bf_cluster_status_get(&stCl)) && (BF_CROLE_STANDALONE != stCl.eRole) &&
      (BF_CROLE_PRIMARY != stCl.eRole))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_SCHED_E_NOT_PRIMARY,
                     "sec.vault.grant.set requires primary");
    return BF_SCHED_E_NOT_PRIMARY;
  }
  memset(&stReq, 0, sizeof(stReq));
  acGrantID[0] = '\0';
  stReq.pcRefID = dm_json_str(pstRoot, "/ref_id", "");
  stReq.i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  stReq.pcCallerDeviceID = dm_json_str(pstRoot, "/caller_device_id", "*");
  stReq.pcTargetDeviceID = dm_json_str(pstRoot, "/target_device_id", "");
  stReq.pcUsageKind = dm_json_str(pstRoot, "/usage_kind", "*");
  stReq.pcScopePattern = dm_json_str(pstRoot, "/scope_pattern", "*");
  stReq.pcMode = dm_json_str(pstRoot, "/mode", "lease");
  stReq.i64ExpiresMs = dm_json_int(pstRoot, "/expires_ms", 0);
  i64TtlSec = dm_json_int(pstRoot, "/ttl_sec", 0);

  if (stReq.i64ExpiresMs <= 0)
  {
    int64 i64EffSec = ((i64TtlSec > 0) && (i64TtlSec < (int64)BF_VAULT_LEASE_TTL_SEC))
                          ? i64TtlSec
                          : (int64)BF_VAULT_LEASE_TTL_SEC;
    stReq.i64ExpiresMs = i64Now + i64EffSec * 1000LL;
  }
  else if (stReq.i64ExpiresMs > i64MaxExp)
  {
    stReq.i64ExpiresMs = i64MaxExp;
  }
  iRc = gate_vault_grant_set(&stReq, acGrantID, sizeof(acGrantID));
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  i64RemMs = (stReq.i64ExpiresMs > i64Now) ? (stReq.i64ExpiresMs - i64Now) : 0;
  i64RespTtlSec = (i64RemMs > 0) ? ((i64RemMs + 999LL) / 1000LL) : 0;
  if (i64RespTtlSec > (int64)BF_VAULT_LEASE_TTL_SEC)
    i64RespTtlSec = (int64)BF_VAULT_LEASE_TTL_SEC;
  bf__jbuf_init(&stB, 224u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "grant_id", acGrantID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "mode", (0 == strcmp(stReq.pcMode, "once")) ? "once" : "lease");
  bf__jbuf_kv_i64(&stB, DM_TRUE, "expires_ms", stReq.i64ExpiresMs);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "lease_ttl_sec", i64RespTtlSec);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

static int bf__rpc_handle_sec_vault_grants(dm_in uint32 u32LinkID,
                                           dm_in const dm_json_val_t *pstRoot,
                                           dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_jbuf_st stB;
  int iRc = DM_OK;

  if (BF_RPC_SEC_VAULT_GRANT_LIST == u32LinkID)
  {
    bf_sec_vault_grant_st *pastG =
        (bf_sec_vault_grant_st *)dm_calloc_tag(256u, sizeof(*pastG), BF_RPC_MEM_TAG);
    bool_t bIncRev = dm_json_bool(pstRoot, "/include_revoked", DM_FALSE);
    bool_t bIncExp = dm_json_bool(pstRoot, "/include_expired", bIncRev);
    int64 i64Now = bf_now_utc_ms();
    uint32 u32Cnt = 0u;
    uint32 u32Emitted = 0u;
    uint32 u32I = 0u;
    if (NULL == pastG)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
    iRc = gate_vault_grant_list(dm_json_str(pstRoot, "/ref_id", NULL),
                                dm_json_int(pstRoot, "/bot_id", 0), bIncRev, pastG, 256u, &u32Cnt);
    if (DM_OK != iRc)
    {
      dm_free_tag(pastG);
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bf__jbuf_init(&stB, 512u);
    bf__jbuf_append(
        &stB, "{\"ok\":true,\"role_agnostic\":true,\"default_lease_ttl_sec\":1800,\"grants\":[");
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      bool_t bExpired = ((pastG[u32I].i64ExpiresMs <= 0) || (i64Now >= pastG[u32I].i64ExpiresMs))
                            ? DM_TRUE
                            : DM_FALSE;
      int64 i64Rem = ((DM_FALSE == bExpired) && (pastG[u32I].i64ExpiresMs > i64Now))
                         ? (pastG[u32I].i64ExpiresMs - i64Now)
                         : 0;
      if ((DM_FALSE == bIncExp) && (DM_TRUE == bExpired))
        continue;
      if (u32Emitted > 0u)
        bf__jbuf_append_n(&stB, ",", 1u);
      u32Emitted++;
      bf__jbuf_append(&stB, "{");
      bf__jbuf_kv_str(&stB, DM_FALSE, "grant_id", pastG[u32I].acGrantID);
      bf__jbuf_kv_str(&stB, DM_TRUE, "ref_id", pastG[u32I].acRefID);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "bot_id", pastG[u32I].i64BotID);
      bf__jbuf_kv_str(&stB, DM_TRUE, "caller_device_id", pastG[u32I].acCallerDeviceID);
      bf__jbuf_kv_str(&stB, DM_TRUE, "target_device_id", pastG[u32I].acTargetDeviceID);
      bf__jbuf_kv_str(&stB, DM_TRUE, "usage_kind", pastG[u32I].acUsageKind);
      bf__jbuf_kv_str(&stB, DM_TRUE, "scope_pattern", pastG[u32I].acScopePattern);
      bf__jbuf_kv_str(&stB, DM_TRUE, "mode", pastG[u32I].acMode);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "expires_ms", pastG[u32I].i64ExpiresMs);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "remaining_ms", i64Rem);
      bf__jbuf_kv_bool(&stB, DM_TRUE, "expired", bExpired);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "created_ms", pastG[u32I].i64CreatedMs);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "revoked_ms", pastG[u32I].i64RevokedMs);
      bf__jbuf_append(&stB, "}");
    }
    bf__jbuf_append(&stB, "]}");
    dm_free_tag(pastG);
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  if (BF_RPC_SEC_VAULT_GRANT_SET == u32LinkID)
    return bf__rpc_handle_sec_vault_grant_set(pstRoot, pfDone, pvUser);
  {
    bf_cluster_status_st stCl;
    memset(&stCl, 0, sizeof(stCl));
    if ((DM_OK == bf_cluster_status_get(&stCl)) && (BF_CROLE_STANDALONE != stCl.eRole) &&
        (BF_CROLE_PRIMARY != stCl.eRole))
    {
      bf__rpc_emit_err(pfDone, pvUser, BF_SCHED_E_NOT_PRIMARY,
                       "sec.vault.grant.revoke requires primary");
      return BF_SCHED_E_NOT_PRIMARY;
    }
  }
  iRc = gate_vault_grant_revoke(dm_json_str(pstRoot, "/grant_id", ""));
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  bf__rpc_emit_ok(pfDone, pvUser);
  return DM_OK;
}

static void bf__on_sec_vault_run_done(dm_in int iRc, dm_io bf_vault_run_res_st *pstRes,
                                      dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;

  if (NULL == pstW)
    return;
  if ((DM_OK != iRc) && (DM_TIMEOUT != iRc))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, iRc, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", (DM_OK == iRc) ? DM_TRUE : DM_FALSE);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "exit_code", (NULL != pstRes) ? (int64)pstRes->iExitCode : 0);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "timed_out", (NULL != pstRes) ? pstRes->bTimedOut : DM_FALSE);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "redacted_hits",
                  (NULL != pstRes) ? (uint64)pstRes->u32RedactedHits : 0u);
  bf__jbuf_kv_str(&stB, DM_TRUE, "output",
                  ((NULL != pstRes) && (NULL != pstRes->pcOutput)) ? pstRes->pcOutput : "");
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static int bf__rpc_handle_sec_vault_run(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                                        dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_vault_run_inject_st astInj[BF_VAULT_RUN_INJECT_MAX];
  const char *apcArgs[BF_VAULT_RUN_ARGS_MAX];
  bf_vault_run_req_st stReq;
  bf__rpc_async_wrap_st *pstW = NULL;
  bool_t bIsPeerOnly = DM_FALSE;
  uint32 u32I = 0u;
  char acPtr[64];
  int iRc = DM_OK;

  memset(astInj, 0, sizeof(astInj));
  memset((void *)apcArgs, 0, sizeof(apcArgs));
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  stReq.i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  bIsPeerOnly = ((0u != (u32Role & DM_ROLE_PEER)) && (0u == (u32Role & (DM_ROLE_UI | DM_ROLE_CLI))))
                    ? DM_TRUE
                    : DM_FALSE;
  if (DM_TRUE == bIsPeerOnly)
  {
    if (stReq.i64BotID <= 0)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "peer sec.vault.run requires bot_id > 0");
      return DM_PERM;
    }
    stReq.bSkipGrantCheck = DM_FALSE;
  }
  else
  {
    stReq.bSkipGrantCheck = (stReq.i64BotID <= 0) ? DM_TRUE : DM_FALSE;
  }
  stReq.pcRefID = dm_json_str(pstRoot, "/ref_id", "");
  stReq.pcExe = dm_json_str(pstRoot, "/exe", "");
  stReq.pcCwd = dm_json_str(pstRoot, "/cwd", NULL);
  stReq.u32TimeoutMs = (uint32)dm_json_u64(pstRoot, "/timeout_ms", 30000u);

  for (u32I = 0u; u32I < BF_VAULT_RUN_INJECT_MAX; u32I++)
  {
    const char *pcEnv = NULL;
    const char *pcMode = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/injections/%u/env", (unsigned)u32I);
    pcEnv = dm_json_str(pstRoot, acPtr, NULL);
    if ((NULL == pcEnv) || ('\0' == pcEnv[0]))
      break;
    bf_str_copy(astInj[stReq.u32InjectCount].acEnvName,
                sizeof(astInj[stReq.u32InjectCount].acEnvName), pcEnv);
    (void)snprintf(acPtr, sizeof(acPtr), "/injections/%u/ref_id", (unsigned)u32I);
    bf_str_copy(astInj[stReq.u32InjectCount].acRefID, sizeof(astInj[stReq.u32InjectCount].acRefID),
                dm_json_str(pstRoot, acPtr, stReq.pcRefID));
    (void)snprintf(acPtr, sizeof(acPtr), "/injections/%u/mode", (unsigned)u32I);
    pcMode = dm_json_str(pstRoot, acPtr, "env");
    astInj[stReq.u32InjectCount].bAsFile =
        ((0 == strcmp(pcMode, "file")) || (0 == strncmp(pcMode, "@file", 5u))) ? DM_TRUE : DM_FALSE;
    stReq.u32InjectCount++;
  }
  for (u32I = 0u; u32I < BF_VAULT_RUN_ARGS_MAX; u32I++)
  {
    const char *pcArg = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/args/%u", (unsigned)u32I);
    pcArg = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcArg)
      break;
    apcArgs[stReq.u32ArgCount++] = pcArg;
  }
  stReq.pastInjects = astInj;
  stReq.ppcArgs = apcArgs;

  pstW = (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if (NULL == pstW)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;
  iRc = gate_vault_run_exec_async(&stReq, bf__on_sec_vault_run_done, pstW);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  return DM_OK;
}

int bf__rpc_handle_proc_sec(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                            dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                            dm_io void *pvUser)
{
  switch (u32LinkID)
  {
  case BF_RPC_PROC_LIST:
  case BF_RPC_PROC_STOP:
  case BF_RPC_PROC_REAP:
  case BF_RPC_PROC_FIND:
    return bf__rpc_handle_proc_ops(u32LinkID, pstRoot, pfDone, pvUser);
  case BF_RPC_SEC_TODO_LIST:
  case BF_RPC_SEC_VAULT_LIST:
    return bf__rpc_handle_sec_todo_vault_list(u32LinkID, pstRoot, pfDone, pvUser);
  case BF_RPC_SEC_GRANT_LIST:
    return bf__rpc_handle_sec_grant_list(pstRoot, pfDone, pvUser);
  case BF_RPC_SEC_TODO_ANSWER:
    return bf__rpc_h_sec_todo_answer(pstRoot, pfDone, pvUser);
  case BF_RPC_SEC_VAULT_DELETE:
  case BF_RPC_SEC_DELEGATE_SET:
  case BF_RPC_SEC_GRANT_REVOKE:
  case BF_RPC_SEC_VAULT_REQUEST_TICKET:
    return bf__rpc_handle_sec_mutations(u32LinkID, pstRoot, pfDone, pvUser);
  case BF_RPC_SEC_VAULT_GRANT_LIST:
  case BF_RPC_SEC_VAULT_GRANT_SET:
  case BF_RPC_SEC_VAULT_GRANT_REVOKE:
    return bf__rpc_handle_sec_vault_grants(u32LinkID, pstRoot, pfDone, pvUser);
  case BF_RPC_SEC_VAULT_RUN:
    return bf__rpc_handle_sec_vault_run(u32Role, pstRoot, pfDone, pvUser);
  default:
    bf__rpc_emit_err(pfDone, pvUser, DM_LINK_ERR_NOT_FOUND, NULL);
    return DM_LINK_ERR_NOT_FOUND;
  }
}

/* ========================================================================== */
/* catalog.* 与 acct.* 子分发                                                  */
/* ========================================================================== */

typedef struct bf__rpc_cat_proxy_ctx
{
  uint32 u32Role;
  uint8 u8Flags;
  uint32 u32LinkID;
  bool_t bForce;
  char acVendor[32];
  bf__rpc_catalog_local_fn pfFallbackLocal;
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__rpc_cat_proxy_ctx_st;

void bf__rpc_cat_fallback_opts_set(dm_in bool_t bForce, dm_in const char *pcVendorOpt);
bool_t bf__rpc_cat_fallback_opts_take(dm_out bool_t *pbForceOut, dm_out char *pcVendorOut,
                                      dm_in size_t uCap);

static bool_t bf__rpc_resp_has_nonempty_models(dm_in const char *pcRespJson, dm_in size_t uRespLen)
{
  static const char s_acPat[] = "\"models\":[{";
  const size_t uPatLen = sizeof(s_acPat) - 1u;
  size_t uI = 0u;

  if ((NULL == pcRespJson) || (uRespLen < uPatLen))
  {
    return DM_FALSE;
  }
  for (uI = 0u; (uI + uPatLen) <= uRespLen; uI++)
  {
    if (0 == memcmp(pcRespJson + uI, s_acPat, uPatLen))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bool_t bf__rpc_has_any_local_runtime_model(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_VENDOR_COUNT; u32I++)
  {
    uint32 u32Cnt = 0u;
    if ((DM_TRUE ==
         catalog_runtime_models_get(g_astBfVendors[u32I].pcID, NULL, 0u, NULL, 0u, &u32Cnt)) &&
        (u32Cnt > 0u))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void bf__rpc_on_catalog_proxy_done(dm_in int iRc, dm_in const char *pcRespJson,
                                          dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__rpc_cat_proxy_ctx_st *pstC = (bf__rpc_cat_proxy_ctx_st *)pvUser;
  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK == iRc) && (DM_TRUE == bf__rpc_resp_has_nonempty_models(pcRespJson, uRespLen)))
  {
    bf__rpc_emit_done(pstC->pfDone, pstC->pvUser, DM_OK, pcRespJson, uRespLen);
    dm_free_tag(pstC);
    return;
  }
  if (NULL != pstC->pfFallbackLocal)
  {
    bf__rpc_cat_fallback_opts_set(pstC->bForce, pstC->acVendor);
    (void)pstC->pfFallbackLocal(pstC->u32Role, pstC->u8Flags, pstC->u32LinkID, pstC->pfDone,
                                pstC->pvUser);
  }
  else
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, (DM_OK != iRc) ? iRc : DM_NOT_FOUND, NULL);
  }
  dm_free_tag(pstC);
}

bool_t bf__rpc_try_proxy_catalog_from_primary(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                              dm_in uint32 u32LinkID,
                                              dm_in const dm_json_val_t *pstRoot,
                                              dm_in bf__rpc_catalog_local_fn pfFallbackLocal,
                                              dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  char acPrimary[BF_CLUSTER_DEV_ID_CAP];
  bf__rpc_cat_proxy_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  if ((DM_TRUE == bf__rpc_has_any_local_runtime_model()) || (0u != (u32Role & DM_ROLE_PEER)) ||
      (DM_TRUE == dm_json_bool(pstRoot, "/_no_proxy", DM_FALSE)))
  {
    return DM_FALSE;
  }
  if (DM_FALSE == bf_svc_sync_rpc_resolve_primary(acPrimary, sizeof(acPrimary)))
  {
    return DM_FALSE;
  }
  pstC = (bf__rpc_cat_proxy_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    return DM_FALSE;
  }
  pstC->u32Role = u32Role;
  pstC->u8Flags = u8Flags;
  pstC->u32LinkID = u32LinkID;
  pstC->bForce = (NULL != pstRoot) ? dm_json_bool(pstRoot, "/force", DM_FALSE) : DM_FALSE;
  bf_str_copy(pstC->acVendor, sizeof(pstC->acVendor),
              (NULL != pstRoot) ? dm_json_str(pstRoot, "/vendor", "") : "");
  pstC->pfFallbackLocal = pfFallbackLocal;
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;
  {
    bf_jbuf_st stFwd;
    bf__jbuf_init(&stFwd, 96u);
    bf__jbuf_append(&stFwd, "{\"_no_proxy\":true");
    if (DM_TRUE == pstC->bForce)
    {
      bf__jbuf_kv_bool(&stFwd, DM_TRUE, "force", DM_TRUE);
    }
    if ('\0' != pstC->acVendor[0])
    {
      bf__jbuf_kv_str(&stFwd, DM_TRUE, "vendor", pstC->acVendor);
    }
    bf__jbuf_append_n(&stFwd, "}", 1u);
    iRc = bf_svc_sync_rpc_call_primary(
        u32LinkID, 0u, (NULL != stFwd.pcBuf) ? stFwd.pcBuf : "{\"_no_proxy\":true}",
        (NULL != stFwd.pcBuf) ? stFwd.uLen : 18u, 1500u, bf__rpc_on_catalog_proxy_done, pstC);
    bf__jbuf_fini(&stFwd);
  }
  if (DM_OK != iRc)
  {
    dm_free_tag(pstC);
    return DM_FALSE;
  }
  return DM_TRUE;
}

static void bf__rpc_cat_trigger_reprobe(dm_in bool_t bForce, dm_in const char *pcFilt,
                                        dm_in uint64 u64SnapGen, dm_out bool_t *pbTriggered,
                                        dm_out bool_t *pbProbing)
{
  *pbTriggered = DM_TRUE;
  *pbProbing = DM_TRUE;
  if (NULL != g_stLocalRpc.stOpt.pfOnModelReprobe)
  {
    g_stLocalRpc.stOpt.pfOnModelReprobe(bForce, pcFilt, g_stLocalRpc.stOpt.pvModelReprobeUser);
    return;
  }
  catalog_refresh_mark_done(pcFilt, u64SnapGen);
}

static bool_t bf__rpc_cat_any_vendor_stale(dm_in const char *pcFilt)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_VENDOR_COUNT; u32I++)
  {
    const char *pcVid = g_astBfVendors[u32I].pcID;
    if ((NULL != pcFilt) && (0 != strcmp(pcVid, pcFilt)))
    {
      continue;
    }
    if (DM_TRUE == catalog_runtime_vendor_is_stale(pcVid))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void bf__rpc_cat_maybe_refresh(dm_in bool_t bForce, dm_in const char *pcVendorOpt,
                                      dm_out bool_t *pbTriggered, dm_out bool_t *pbProbing,
                                      dm_out bool_t *pbThrottled, dm_out uint32 *pu32RetryAfterMs)
{
  bf_cat_admit_res_st stAdmit;
  const char *pcFilt = ((NULL != pcVendorOpt) && ('\0' != pcVendorOpt[0])) ? pcVendorOpt : NULL;

  *pbTriggered = DM_FALSE;
  *pbProbing = DM_FALSE;
  *pbThrottled = DM_FALSE;
  *pu32RetryAfterMs = 0u;
  memset(&stAdmit, 0, sizeof(stAdmit));

  if ((DM_FALSE == bForce) && (DM_FALSE == bf__rpc_cat_any_vendor_stale(pcFilt)))
  {
    return;
  }
  if (DM_OK != catalog_refresh_try_admit(pcFilt, bForce, DM_FALSE, &stAdmit))
  {
    return;
  }
  if (BF_CAT_ADMIT_RUN == stAdmit.eState)
  {
    bf__rpc_cat_trigger_reprobe(bForce, pcFilt, stAdmit.u64SnapGen, pbTriggered, pbProbing);
  }
  else if (BF_CAT_ADMIT_PROBING == stAdmit.eState)
  {
    *pbProbing = DM_TRUE;
  }
  else if (DM_TRUE == bForce)
  {
    *pbThrottled = DM_TRUE;
    *pu32RetryAfterMs = stAdmit.u32RetryAfterMs;
  }
}

static int bf__rpc_handle_catalog_list_local(dm_in bool_t bForce, dm_in const char *pcVendorOpt,
                                             dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_jbuf_st stB;
  uint32 u32I = 0u;
  uint32 u32MOut = 0u;
  bool_t bAnyLive = DM_FALSE;
  bool_t bTriggered = DM_FALSE;
  bool_t bTopProbing = DM_FALSE;
  bool_t bTopThrottled = DM_FALSE;
  uint32 u32TopRetryMs = 0u;
  bf_cat_runtime_model_st *pastRt = NULL;

  bf__rpc_cat_maybe_refresh(bForce, pcVendorOpt, &bTriggered, &bTopProbing, &bTopThrottled,
                            &u32TopRetryMs);
  bAnyLive = bf__rpc_has_any_local_runtime_model();
  pastRt = (bf_cat_runtime_model_st *)dm_calloc_tag(BF_CAT_RUNTIME_MODELS_MAX, sizeof(*pastRt),
                                                    BF_RPC_MEM_TAG);
  if (NULL == pastRt)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  bf__jbuf_init(&stB, 2048u);
  bf__jbuf_append(&stB, "{\"vendors\":[");
  for (u32I = 0u; u32I < BF_VENDOR_COUNT; u32I++)
  {
    const bf_cat_vendor_st *pstV = &g_astBfVendors[u32I];
    char acDef[128];
    uint32 u32RtCnt = 0u;
    bf_cat_runtime_thoughts_st stTh;
    bf_cat_vendor_meta_st stMeta;
    bool_t bHasTh = DM_FALSE;
    uint32 u32T = 0u;
    bool_t bLive =
        catalog_runtime_models_get(pstV->pcID, acDef, sizeof(acDef), NULL, 0u, &u32RtCnt);
    const char *pcDefOut =
        (DM_TRUE == bLive) ? acDef : ((DM_FALSE == bAnyLive) ? pstV->pcDefaultModel : "");
    memset(&stTh, 0, sizeof(stTh));
    bHasTh = catalog_runtime_thoughts_get(pstV->pcID, &stTh);
    catalog_runtime_vendor_meta_get(pstV->pcID, &stMeta);
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_str(&stB, DM_FALSE, "id", pstV->pcID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "label", pstV->pcLabel);
    bf__jbuf_kv_str(&stB, DM_TRUE, "default_model", pcDefOut);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "models_live", bLive);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "updated_ms", stMeta.i64UpdatedWallMs);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "stale", stMeta.bStale);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "probing", stMeta.bProbing);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "throttled", stMeta.bThrottled);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "retry_after_ms", (uint64)stMeta.u32RetryAfterMs);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "cap_extra_dirs", pstV->bCapExtraDirs);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "cap_audio", pstV->bCapAudio);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "cap_resume", pstV->bCapResume);
    bf__jbuf_kv_str(&stB, DM_TRUE, "current_thought_level",
                    (DM_TRUE == bHasTh) ? stTh.acCurrent : "");
    bf__jbuf_append(&stB, ",\"thought_levels\":[");
    for (u32T = 0u; (DM_TRUE == bHasTh) && (u32T < stTh.u32Count); u32T++)
    {
      if (u32T > 0u)
      {
        bf__jbuf_append_n(&stB, ",", 1u);
      }
      bf__jbuf_append_jstr(&stB, stTh.aacLevels[u32T]);
    }
    bf__jbuf_append(&stB, "]}");
  }
  bf__jbuf_append(&stB, "],\"models\":[");
  for (u32I = 0u; u32I < BF_VENDOR_COUNT; u32I++)
  {
    const bf_cat_vendor_st *pstV = &g_astBfVendors[u32I];
    uint32 u32RtCnt = 0u;
    uint32 u32K = 0u;
    if (DM_TRUE != catalog_runtime_models_get(pstV->pcID, NULL, 0u, pastRt,
                                              BF_CAT_RUNTIME_MODELS_MAX, &u32RtCnt))
    {
      continue;
    }
    for (u32K = 0u; u32K < u32RtCnt; u32K++)
    {
      if (u32MOut > 0u)
      {
        bf__jbuf_append_n(&stB, ",", 1u);
      }
      bf__jbuf_append(&stB, "{");
      bf__jbuf_kv_str(&stB, DM_FALSE, "vendor", pstV->pcID);
      bf__jbuf_kv_str(&stB, DM_TRUE, "id", pastRt[u32K].acModelID);
      bf__jbuf_kv_str(&stB, DM_TRUE, "display_name", pastRt[u32K].acDisplayName);
      bf__jbuf_kv_u64(&stB, DM_TRUE, "context_window", (uint64)pastRt[u32K].u32ContextWindow);
      bf__jbuf_append(&stB, "}");
      u32MOut++;
    }
  }
  if (0u == u32MOut)
  {
    for (u32I = 0u; u32I < BF_CATALOG_MODEL_COUNT; u32I++)
    {
      const bf_cat_model_st *pstM = &g_astBfModels[u32I];
      if (u32MOut > 0u)
      {
        bf__jbuf_append_n(&stB, ",", 1u);
      }
      bf__jbuf_append(&stB, "{");
      bf__jbuf_kv_str(&stB, DM_FALSE, "vendor", pstM->pcVendorID);
      bf__jbuf_kv_str(&stB, DM_TRUE, "id", pstM->pcModelID);
      bf__jbuf_kv_str(&stB, DM_TRUE, "display_name", pstM->pcDisplayName);
      bf__jbuf_kv_u64(&stB, DM_TRUE, "context_window", (uint64)pstM->u32ContextWindow);
      bf__jbuf_append(&stB, "}");
      u32MOut++;
    }
  }
  dm_free_tag(pastRt);
  bf__rpc_append_hidden_models_kv(&stB, "],", "");
  bf__rpc_catalog_stamp_local_fields(&stB, bAnyLive);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "refresh_triggered", bTriggered);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "probing", bTopProbing);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "throttled", bTopThrottled);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "retry_after_ms", (uint64)u32TopRetryMs);
  bf__jbuf_append_n(&stB, "}", 1u);
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

static int bf__rpc_catalog_list_local_cb(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                         dm_in uint32 u32LinkID, dm_in bf_api_rpc_done_cb pfDone,
                                         dm_io void *pvUser)
{
  bool_t bForce = DM_FALSE;
  char acVendor[32] = "";
  (void)u32Role;
  (void)u8Flags;
  (void)u32LinkID;
  (void)bf__rpc_cat_fallback_opts_take(&bForce, acVendor, sizeof(acVendor));
  return bf__rpc_handle_catalog_list_local(bForce, acVendor, pfDone, pvUser);
}

static int bf__rpc_handle_catalog_list(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                                       dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bool_t bForce = (NULL != pstRoot) ? dm_json_bool(pstRoot, "/force", DM_FALSE) : DM_FALSE;
  const char *pcVendor = (NULL != pstRoot) ? dm_json_str(pstRoot, "/vendor", "") : "";

  if (DM_TRUE == bf__rpc_try_proxy_catalog_for_device(u32Role, 0u, BF_RPC_CATALOG_LIST, pstRoot,
                                                      bf__rpc_catalog_list_local_cb, pfDone,
                                                      pvUser))
  {
    return DM_OK;
  }
  if (DM_TRUE == bf__rpc_try_proxy_catalog_from_primary(u32Role, 0u, BF_RPC_CATALOG_LIST, pstRoot,
                                                        bf__rpc_catalog_list_local_cb, pfDone,
                                                        pvUser))
  {
    return DM_OK;
  }
  return bf__rpc_handle_catalog_list_local(bForce, pcVendor, pfDone, pvUser);
}

static int bf__rpc_handle_acct_provider(dm_in uint32 u32LinkID, dm_in const dm_json_val_t *pstRoot,
                                        dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = NULL;
  int iRc = DM_OK;

  if (BF_RPC_ACCT_PROVIDER_LIST == u32LinkID)
  {
    const char *pcVendor = dm_json_str(pstRoot, "/vendor", NULL);
    pstW = (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
    if (NULL == pstW)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
    pstW->pfDone = pfDone;
    pstW->pvUser = pvUser;
    iRc = acct_provider_list(((NULL != pcVendor) && ('\0' != pcVendor[0])) ? pcVendor : NULL,
                             bf__on_provider_list_done, pstW);
  }
  else
  {
    int64 i64ID = dm_json_int(pstRoot, "/id", 0);
    if ((BF_RPC_ACCT_PROVIDER_ACTIVATE == u32LinkID) && (i64ID <= 0))
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "valid provider id required");
      return DM_INVALID;
    }
    pstW = (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
    if (NULL == pstW)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
    pstW->pfDone = pfDone;
    pstW->pvUser = pvUser;
    iRc = (BF_RPC_ACCT_PROVIDER_DELETE == u32LinkID)
              ? acct_provider_delete(i64ID, bf__on_provider_op_done, pstW)
              : acct_provider_activate(i64ID, bf__on_provider_op_done, pstW);
  }
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  return DM_OK;
}

static int bf__rpc_handle_acct_asset(dm_in uint32 u32LinkID, dm_in const dm_json_val_t *pstRoot,
                                     dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW =
      (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  int iRc = DM_OK;

  if (NULL == pstW)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;

  if (BF_RPC_ACCT_ASSET_LIST == u32LinkID)
  {
    iRc = acct_asset_list(dm_json_int(pstRoot, "/proj_id", 0), dm_json_int(pstRoot, "/bot_id", 0),
                          bf__on_asset_list_done, pstW);
  }
  else if (BF_RPC_ACCT_ASSET_UPSERT == u32LinkID)
  {
    bf_acct_asset_in_st stIn;
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64ID = dm_json_int(pstRoot, "/id", dm_json_int(pstRoot, "/asset_id", 0));
    stIn.pcKind = dm_json_str(pstRoot, "/kind", "mcp");
    stIn.pcName = dm_json_str(pstRoot, "/name", "");
    stIn.pcSource = dm_json_str(pstRoot, "/source", "custom");
    stIn.pcSpecJson = dm_json_str(pstRoot, "/spec_json", "{}");
    iRc = acct_asset_upsert(&stIn, bf__on_asset_id_done, pstW);
  }
  else if ((BF_RPC_ACCT_ASSET_ASSIGN == u32LinkID) || (BF_RPC_ACCT_ASSET_UNASSIGN == u32LinkID))
  {
    int64 i64Proj = dm_json_int(pstRoot, "/proj_id", 0);
    int64 i64Bot = dm_json_int(pstRoot, "/bot_id", 0);
    int64 i64Asset = dm_json_int(pstRoot, "/asset_id", 0);
    bool_t bEn = dm_json_bool(pstRoot, "/enabled", DM_TRUE);
    iRc = (BF_RPC_ACCT_ASSET_ASSIGN == u32LinkID)
              ? acct_asset_assign(i64Proj, i64Bot, i64Asset, bEn, bf__rpc_on_simple_rc, pstW)
              : acct_asset_unassign(i64Proj, i64Bot, i64Asset, bf__rpc_on_simple_rc, pstW);
  }
  else
  {
    int64 i64ID = dm_json_int(pstRoot, "/asset_id", dm_json_int(pstRoot, "/id", 0));
    iRc = acct_asset_delete(i64ID, bf__rpc_on_simple_rc, pstW);
  }

  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  return DM_OK;
}

static int bf__rpc_handle_acct_budget_proxy(dm_in uint32 u32LinkID,
                                            dm_in const dm_json_val_t *pstRoot,
                                            dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_jbuf_st stB;
  int iRc = DM_OK;

  if (BF_RPC_ACCT_BUDGET_GET == u32LinkID)
  {
    const char *pcScope = dm_json_str(pstRoot, "/scope_type", "global");
    int64 i64Sid = dm_json_int(pstRoot, "/scope_id", 0);
    const char *pcPeriod = dm_json_str(pstRoot, "/period", "daily");
    bf_usage_budget_cfg_st stCfg;
    double dSpent = 0.0;
    memset(&stCfg, 0, sizeof(stCfg));
    iRc = usage_budget_get(pcScope, i64Sid, pcPeriod, &stCfg, &dSpent);
    bf__jbuf_init(&stB, 256u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_str(&stB, DM_FALSE, "scope_type", pcScope);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "scope_id", i64Sid);
    bf__jbuf_kv_str(&stB, DM_TRUE, "period",
                    ((DM_OK == iRc) && (NULL != stCfg.pcPeriod)) ? stCfg.pcPeriod : pcPeriod);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "enabled", (DM_OK == iRc) ? stCfg.bEnabled : DM_FALSE);
    bf__jbuf_append(&stB, ",\"warn_usd\":");
    bf__jbuf_append_f64(&stB, stCfg.dWarnUsd);
    bf__jbuf_append(&stB, ",\"block_usd\":");
    bf__jbuf_append_f64(&stB, stCfg.dBlockUsd);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "warn_tokens", stCfg.i64WarnTokens);
    bf__jbuf_append(&stB, ",\"spent_usd\":");
    bf__jbuf_append_f64(&stB, dSpent);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  if (BF_RPC_ACCT_BUDGET_SET == u32LinkID)
  {
    bf_usage_budget_cfg_st stCfg;
    bf__rpc_async_wrap_st *pstW =
        (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
    if (NULL == pstW)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
    memset(&stCfg, 0, sizeof(stCfg));
    stCfg.pcScopeType = dm_json_str(pstRoot, "/scope_type", "global");
    stCfg.i64ScopeID = dm_json_int(pstRoot, "/scope_id", 0);
    stCfg.pcPeriod = dm_json_str(pstRoot, "/period", "daily");
    stCfg.dWarnUsd = dm_json_double(pstRoot, "/warn_usd", 0.0);
    stCfg.dBlockUsd = dm_json_double(pstRoot, "/block_usd", 0.0);
    stCfg.i64WarnTokens = dm_json_int(pstRoot, "/warn_tokens", 0);
    stCfg.bEnabled = dm_json_bool(pstRoot, "/enabled", DM_TRUE);
    pstW->pfDone = pfDone;
    pstW->pvUser = pvUser;
    iRc = usage_budget_set(&stCfg, bf__rpc_on_simple_rc, pstW);
    if (DM_OK != iRc)
    {
      dm_free_tag(pstW);
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    return DM_OK;
  }
  {
    if (NULL != g_stLocalRpc.stOpt.pfOutboundProxyGet)
    {
      bool_t bCfg = DM_FALSE;
      bool_t bHasPass = DM_FALSE;
      if (DM_OK ==
          g_stLocalRpc.stOpt.pfOutboundProxyGet(
              &bCfg, g_stLocalRpc.stOutboundProxy.acUrl, sizeof(g_stLocalRpc.stOutboundProxy.acUrl),
              g_stLocalRpc.stOutboundProxy.acUser, sizeof(g_stLocalRpc.stOutboundProxy.acUser),
              g_stLocalRpc.stOutboundProxy.acSecretRefID,
              sizeof(g_stLocalRpc.stOutboundProxy.acSecretRefID), &bHasPass,
              g_stLocalRpc.stOutboundProxy.acNoProxy,
              sizeof(g_stLocalRpc.stOutboundProxy.acNoProxy),
              g_stLocalRpc.stOpt.pvOutboundProxyUser))
      {
        g_stLocalRpc.stOutboundProxy.bConfigured = bCfg;
        g_stLocalRpc.stOutboundProxy.bHasPassword = bHasPass;
      }
    }
    bf__jbuf_init(&stB, 384u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "configured", g_stLocalRpc.stOutboundProxy.bConfigured);
    bf__jbuf_kv_str(&stB, DM_TRUE, "url", g_stLocalRpc.stOutboundProxy.acUrl);
    bf__jbuf_kv_str(&stB, DM_TRUE, "username", g_stLocalRpc.stOutboundProxy.acUser);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "has_password", g_stLocalRpc.stOutboundProxy.bHasPassword);
    bf__jbuf_kv_str(&stB, DM_TRUE, "secret_ref_id", g_stLocalRpc.stOutboundProxy.acSecretRefID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "no_proxy", g_stLocalRpc.stOutboundProxy.acNoProxy);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
}

int bf__rpc_handle_acct_catalog(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                                dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                                dm_io void *pvUser)
{
  switch (u32LinkID)
  {
  case BF_RPC_CATALOG_LIST:
    return bf__rpc_handle_catalog_list(u32Role, pstRoot, pfDone, pvUser);
  case BF_RPC_ACCT_PROVIDER_LIST:
  case BF_RPC_ACCT_PROVIDER_DELETE:
  case BF_RPC_ACCT_PROVIDER_ACTIVATE:
    return bf__rpc_handle_acct_provider(u32LinkID, pstRoot, pfDone, pvUser);
  case BF_RPC_ACCT_QUOTA_GET:
  case BF_RPC_ACCT_QUOTA_PROBE:
    return bf__rpc_handle_acct_quota(u32LinkID, pstRoot, pfDone, pvUser);
  case BF_RPC_ACCT_ENV_CHECK:
    return bf__rpc_handle_acct_env_check(pfDone, pvUser);
  case BF_RPC_ACCT_ASSET_LIST:
  case BF_RPC_ACCT_ASSET_UPSERT:
  case BF_RPC_ACCT_ASSET_ASSIGN:
  case BF_RPC_ACCT_ASSET_UNASSIGN:
  case BF_RPC_ACCT_ASSET_DELETE:
    return bf__rpc_handle_acct_asset(u32LinkID, pstRoot, pfDone, pvUser);
  case BF_RPC_ACCT_USAGE_QUERY:
    return bf__rpc_handle_acct_usage_query(pstRoot, pfDone, pvUser);
  case BF_RPC_ACCT_BUDGET_GET:
  case BF_RPC_ACCT_BUDGET_SET:
  case BF_RPC_ACCT_PROXY_GET:
    return bf__rpc_handle_acct_budget_proxy(u32LinkID, pstRoot, pfDone, pvUser);
  default:
    bf__rpc_emit_err(pfDone, pvUser, DM_LINK_ERR_NOT_FOUND, NULL);
    return DM_LINK_ERR_NOT_FOUND;
  }
}
