/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_bootstrap.c
 * @brief   Train-3 BF-870 thin RPC dispatcher (5939 workspace.bootstrap_snapshot,
 *          5940 bot.dynamic.list, 5941 bot.library.list, 6445 app.update.check).
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.bootstrap"

#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/usage/bf_svc_usage_ext.h"

extern bool_t bf__rpc_try_proxy_proj_groups_set(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                                                dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                                dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                                dm_out int *piRcOut);

#include <dm/json.h>
#include <dm/mem.h>

#include <string.h>

typedef struct bf__boot_wrap
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__boot_wrap_st;

static void bf__boot_on_raw_json(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                                 dm_io void *pvUser)
{
  bf__boot_wrap_st *pstW = (bf__boot_wrap_st *)pvUser;
  if (NULL == pstW)
    return;
  if ((DM_OK == iRc) && (NULL != pcJson) && (uLen > 0u))
    bf__rpc_emit_done(pstW->pfDone, pstW->pvUser, DM_OK, pcJson, uLen);
  else
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
  dm_free_tag(pstW);
}

static void bf__boot_on_role_list(dm_in int iRc, dm_in const bf_chat_role_st *pastRoles,
                                  dm_in uint32 u32Count, dm_io void *pvUser)
{
  bf__boot_wrap_st *pstW = (bf__boot_wrap_st *)pvUser;
  bf_jbuf_st stB;
  uint32 u32I = 0u;
  if (NULL == pstW)
    return;
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, iRc, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{\"items\":[");
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    const char *pcMcp =
        ('[' == pastRoles[u32I].acMcpBindingsJson[0]) ? pastRoles[u32I].acMcpBindingsJson : "[]";
    if (u32I > 0u)
      bf__jbuf_append_n(&stB, ",", 1u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_i64(&stB, DM_FALSE, "id", pastRoles[u32I].i64ID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "proj_id", pastRoles[u32I].i64ProjID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "name", pastRoles[u32I].acName);
    bf__jbuf_kv_str(&stB, DM_TRUE, "role_prompt", pastRoles[u32I].acRolePrompt);
    bf__jbuf_kv_raw(&stB, DM_TRUE, "mcp_bindings", pcMcp);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "]}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__boot_on_role_id(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid,
                                dm_io void *pvUser)
{
  bf__boot_wrap_st *pstW = (bf__boot_wrap_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstW)
    return;
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, iRc, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 128u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "id", i64ID);
  if ((NULL != pcUid) && ('\0' != pcUid[0]))
    bf__jbuf_kv_str(&stB, DM_TRUE, "uid", pcUid);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static int bf__boot_parse_role_mcp(dm_in const dm_json_val_t *pstArr, dm_out char *pcOut,
                                   dm_in size_t uCap)
{
  dm_json_mut_doc_t *pstMut = NULL;
  dm_json_mut_val_t *pstCopy = NULL;
  char *pcRaw = NULL;
  size_t uRawLen = 0u;
  size_t uCnt = 0u;
  size_t uI = 0u;
  int iRc = DM_OK;

  if (DM_JSON_ARR != dm_json_val_type(pstArr))
    return DM_INVALID;
  pstMut = dm_json_mut_new(DM_FALSE);
  if (NULL == pstMut)
    return DM_ALLOC;
  pstCopy = dm_json_mut_copy(pstMut, pstArr);
  if (NULL == pstCopy)
  {
    dm_json_mut_free(pstMut);
    return DM_ALLOC;
  }
  dm_json_mut_set_root(pstMut, pstCopy);
  pcRaw = dm_json_write(pstMut, &uRawLen);
  dm_json_mut_free(pstMut);
  if (NULL == pcRaw)
    return DM_ALLOC;
  iRc = bf_chat_role_mcp_bindings_validate(pcRaw, pcOut, uCap, NULL, 0u);
  dm_json_free(pcRaw);
  if (DM_OK != iRc)
    return iRc;
  uCnt = dm_json_arr_size(pstArr);
  for (uI = 0u; uI < uCnt; uI++)
  {
    const char *pcName =
        dm_json_val_str(dm_json_obj_get(dm_json_arr_get(pstArr, uI), "asset_name"), NULL);
    if ((NULL == pcName) || (DM_FALSE == catalog_mcp_asset_find_by_name(pcName, NULL)))
      return BF_ACCT_E_ASSET_NOT_FOUND;
  }
  return DM_OK;
}

static int bf__boot_dispatch_role_upsert(dm_in const dm_json_val_t *pstRoot,
                                         dm_io bf__boot_wrap_st *pstW)
{
  bf_chat_role_st stR;
  const dm_json_val_t *pstMcp = NULL;
  const dm_json_val_t *pstPrompt = NULL;
  int iRc = DM_OK;

  if (NULL == pstRoot)
    return DM_INVALID;
  memset(&stR, 0, sizeof(stR));
  stR.i64ID = dm_json_int(pstRoot, "/id", 0);
  stR.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  bf_str_copy(stR.acName, sizeof(stR.acName), dm_json_str(pstRoot, "/name", ""));
  pstPrompt = dm_json_obj_get(pstRoot, "role_prompt");
  if ((NULL != pstPrompt) && (DM_JSON_STR == dm_json_val_type(pstPrompt)))
    bf_str_copy(stR.acRolePrompt, sizeof(stR.acRolePrompt), dm_json_val_str(pstPrompt, NULL));
  else if (stR.i64ID > 0)
    stR.bKeepExistingPrompt = DM_TRUE;

  pstMcp = dm_json_obj_get(pstRoot, "mcp_bindings");
  if (NULL != pstMcp)
  {
    iRc = bf__boot_parse_role_mcp(pstMcp, stR.acMcpBindingsJson, sizeof(stR.acMcpBindingsJson));
    if (DM_OK != iRc)
      return iRc;
    stR.bHasMcpBindings = DM_TRUE;
  }
  return bf_chat_role_upsert(&stR, bf__boot_on_role_id, pstW);
}

static int bf__boot_dispatch_proj_groups(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                                         dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                         dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf__boot_wrap_st *pstW = NULL;
  int iRc = DM_OK;

  if (BF_RPC_WORKSPACE_PROJ_GROUPS_SET == u32LinkID)
  {
    int iPxRc = DM_OK;
    if (DM_TRUE == bf__rpc_try_proxy_proj_groups_set(u32Role, u32LinkID, pcReqJson, uReqLen, pfDone,
                                                     pvUser, &iPxRc))
    {
      return iPxRc;
    }
  }
  pstW = (bf__boot_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if (NULL == pstW)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;
  if (BF_RPC_WORKSPACE_PROJ_GROUPS_SET == u32LinkID)
  {
    iRc = bf_ws_proj_groups_set_json(pcReqJson, uReqLen, bf__boot_on_raw_json, pstW);
  }
  else
  {
    iRc = bf_ws_proj_groups_get_json(bf__boot_on_raw_json, pstW);
  }
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
  }
  return iRc;
}

int bf__rpc_dispatch_bootstrap(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                               dm_in const char *pcReqJson, dm_in size_t uReqLen,
                               dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  bf__boot_wrap_st *pstW = NULL;
  int iRc = DM_OK;

  (void)u32Role;
  (void)u8Flags;
  if ((BF_RPC_WORKSPACE_PROJ_GROUPS_GET == u32LinkID) ||
      (BF_RPC_WORKSPACE_PROJ_GROUPS_SET == u32LinkID))
  {
    return bf__boot_dispatch_proj_groups(u32Role, u32LinkID, pcReqJson, uReqLen, pfDone, pvUser);
  }

  if ((NULL != pcReqJson) && (uReqLen > 0u))
  {
    int iErr = DM_OK;
    pstDoc = dm_json_read(pcReqJson, uReqLen, 32768u, &iErr);
    if (NULL == pstDoc)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "invalid json");
      return DM_INVALID;
    }
    pstRoot = dm_json_doc_root(pstDoc);
  }

  if (BF_RPC_APP_UPDATE_CHECK == u32LinkID)
  {
    bf_jbuf_st stB;
    bool_t bForce = (NULL != pstRoot) ? dm_json_bool(pstRoot, "/force", DM_FALSE) : DM_FALSE;
    if (NULL != pstDoc)
      dm_json_doc_free(pstDoc);
    bf__jbuf_init(&stB, 384u);
    iRc = bf_cluster_app_update_check_json(bForce, &stB);
    if (DM_OK != iRc)
    {
      bf__jbuf_fini(&stB);
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }

  pstW = (bf__boot_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if (NULL == pstW)
  {
    if (NULL != pstDoc)
      dm_json_doc_free(pstDoc);
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;

  if (BF_RPC_WORKSPACE_BOOTSTRAP_SNAPSHOT == u32LinkID)
  {
    bf_chat_bootstrap_in_st stIn;
    memset(&stIn, 0, sizeof(stIn));
    if (NULL != pstRoot)
    {
      stIn.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
      stIn.bIncludeArchived = dm_json_bool(pstRoot, "/include_archived", DM_FALSE);
    }
    iRc = bf_chat_bootstrap_snapshot_json(&stIn, bf__boot_on_raw_json, pstW);
  }
  else if (BF_RPC_BOT_DYNAMIC_LIST == u32LinkID)
  {
    bf_chat_dynamic_in_st stIn;
    memset(&stIn, 0, sizeof(stIn));
    if (NULL != pstRoot)
    {
      stIn.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
      stIn.i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
      stIn.i64BeforeTsMs = dm_json_int(pstRoot, "/before_ts_ms", 0);
      stIn.i64BeforeID = dm_json_int(pstRoot, "/before_id", 0);
      stIn.u32Limit = (uint32)dm_json_u64(pstRoot, "/limit", 30u);
    }
    iRc = bf_chat_bot_dynamic_list_json(&stIn, bf__boot_on_raw_json, pstW);
  }
  else if (BF_RPC_BOT_LIBRARY_LIST == u32LinkID)
  {
    bf_chat_library_in_st stIn;
    memset(&stIn, 0, sizeof(stIn));
    if (NULL != pstRoot)
    {
      stIn.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
      stIn.i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
      bf_str_copy(stIn.acCategory, sizeof(stIn.acCategory),
                  dm_json_str(pstRoot, "/category", "all"));
      stIn.i64BeforeID = dm_json_int(pstRoot, "/before_id", 0);
      stIn.u32Limit = (uint32)dm_json_u64(pstRoot, "/limit", 40u);
    }
    iRc = bf_chat_bot_library_list_json(&stIn, bf__boot_on_raw_json, pstW);
  }
  else if (BF_RPC_CHAT_ROLE_LIST == u32LinkID)
  {
    int64 i64ProjID = (NULL != pstRoot) ? dm_json_int(pstRoot, "/proj_id", 0) : 0;
    iRc = bf_chat_role_list(i64ProjID, bf__boot_on_role_list, pstW);
  }
  else if (BF_RPC_CHAT_ROLE_UPSERT == u32LinkID)
  {
    iRc = bf__boot_dispatch_role_upsert(pstRoot, pstW);
  }
  else
  {
    iRc = DM_LINK_ERR_NOT_FOUND;
  }

  if (NULL != pstDoc)
    dm_json_doc_free(pstDoc);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
  }
  return iRc;
}
