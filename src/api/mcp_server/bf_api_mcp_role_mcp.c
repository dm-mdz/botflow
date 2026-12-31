/**
 ******************************************************************************
 * @file    bf_api_mcp_role_mcp.c
 * @brief   T4-ISS-07 角色->MCP 绑定 MCP 工具：botflow_role_mcp_list & botflow_role_mcp_set。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.mcp.rolemcp"

#include "bf_api_mcp_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <stdio.h>
#include <string.h>

typedef struct bf_mcp_role_ctx
{
  dm_conn_id_t u64ConnID;
  int64 i64ProjID, i64BotID, i64RoleID;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  bf_chat_role_st *pastRoles;
  uint32 u32RoleCnt;
  char acBindingsJson[BF_CHAT_MCP_BINDINGS_CAP];
  char acAssetSummary[256];
} bf_mcp_role_ctx_st;

static int bf_mcp__sb_kv_str(dm_io char **ppcB, dm_io size_t *puL, dm_io size_t *puC,
                             dm_in const char *pcPfx, dm_in const char *pcVal)
{
  int iRc = bf_mcp__sb_append_cstr(ppcB, puL, puC, pcPfx);
  return (DM_OK == iRc) ? bf_mcp__sb_append_json_str(ppcB, puL, puC, pcVal) : iRc;
}

static void bf_mcp__audit_mcp_op(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                 dm_in const char *pcAction, dm_in const char *pcSum,
                                 dm_in const char *pcNote)
{
  char acActor[40];
  (void)snprintf(acActor, sizeof(acActor), "bot:%lld", (long long)i64BotID);
  (void)gate_audit_record_ex(i64ProjID, i64BotID, 0, "mcp_mount", pcAction, "bot", acActor, pcSum,
                             pcNote);
}

static void bf_mcp__on_role_list_assets_done(dm_in int iRcIn,
                                             dm_in const bf_acct_asset_item_st *pastAssets,
                                             dm_in uint32 u32AssetCnt, dm_io void *pvUser)
{
  bf_mcp_role_ctx_st *pstC = (bf_mcp_role_ctx_st *)pvUser;
  bf_acct_asset_item_st astAct[32];
  uint32 u32ActCnt = 0u, u32I = 0u, u32Em = 0u;
  char *pcB = NULL;
  size_t uL = 0u, uC = 0u;
  char acTmp[96];
  int iRc = DM_OK;

  if (NULL == pstC)
    return;
  u32AssetCnt = (DM_OK == iRcIn) ? u32AssetCnt : 0u;
  u32ActCnt = catalog_mcp_assets_for_bot(pstC->i64ProjID, pstC->i64BotID, astAct, 32u);
  (void)snprintf(acTmp, sizeof(acTmp), "{\"ok\":true,\"proj_id\":%lld,\"roles\":[",
                 (long long)pstC->i64ProjID);
  iRc = bf_mcp__sb_append_cstr(&pcB, &uL, &uC, acTmp);
  for (u32I = 0u; (DM_OK == iRc) && (u32I < pstC->u32RoleCnt); u32I++)
  {
    const bf_chat_role_st *pstR = &pstC->pastRoles[u32I];
    const char *pcMcp = ('[' == pstR->acMcpBindingsJson[0]) ? pstR->acMcpBindingsJson : "[]";
    if ((pstC->i64RoleID > 0) && (pstR->i64ID != pstC->i64RoleID))
      continue;
    (void)snprintf(acTmp, sizeof(acTmp), "%s{\"id\":%lld,\"role_uid\":", (u32Em++ > 0u) ? "," : "",
                   (long long)pstR->i64ID);
    if ((DM_OK == (iRc = bf_mcp__sb_kv_str(&pcB, &uL, &uC, acTmp, pstR->acRoleUID))) &&
        (DM_OK == (iRc = bf_mcp__sb_kv_str(&pcB, &uL, &uC, ",\"name\":", pstR->acName))) &&
        (DM_OK == (iRc = bf_mcp__sb_append_cstr(&pcB, &uL, &uC, ",\"mcp_bindings\":"))) &&
        (DM_OK == (iRc = bf_mcp__sb_append_cstr(&pcB, &uL, &uC, pcMcp))))
      iRc = bf_mcp__sb_append_cstr(&pcB, &uL, &uC, "}");
  }
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcB, &uL, &uC, "],\"registered_mcp_assets\":[");
  for (u32I = 0u, u32Em = 0u; (DM_OK == iRc) && (u32I < u32AssetCnt); u32I++)
  {
    const bf_acct_asset_item_st *pstA = &pastAssets[u32I];
    if (0 != strcmp(pstA->acKind, "mcp"))
      continue;
    (void)snprintf(acTmp, sizeof(acTmp),
                   "%s{\"id\":%lld,\"enabled\":%s,\"name\":", (u32Em++ > 0u) ? "," : "",
                   (long long)pstA->i64AssetID,
                   catalog_mcp_asset_find_by_name(pstA->acName, NULL) ? "true" : "false");
    if ((DM_OK == (iRc = bf_mcp__sb_kv_str(&pcB, &uL, &uC, acTmp, pstA->acName))) &&
        (DM_OK == (iRc = bf_mcp__sb_kv_str(&pcB, &uL, &uC, ",\"source\":", pstA->acSource))))
      iRc = bf_mcp__sb_append_cstr(&pcB, &uL, &uC, "}");
  }
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcB, &uL, &uC, "],\"active_mounted_mcp_names\":[");
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32ActCnt); u32I++)
    iRc = bf_mcp__sb_kv_str(&pcB, &uL, &uC, (u32I > 0u) ? "," : "", astAct[u32I].acName);
  if ((DM_OK == iRc) && (DM_OK == bf_mcp__sb_append_cstr(&pcB, &uL, &uC, "]}")) && (NULL != pcB))
    bf_mcp__reply_tool_ok(pstC->u64ConnID, pstC->acRpcIDRaw, pcB);
  else
    bf_mcp__reply_rpc_err(pstC->u64ConnID, 500, pstC->acRpcIDRaw, DM_ALLOC, "oom");
  dm_free_tag(pcB);
  dm_free_tag(pstC->pastRoles);
  dm_free_tag(pstC);
}

static void bf_mcp__on_role_list_done(dm_in int iRc, dm_in const bf_chat_role_st *pastRoles,
                                      dm_in uint32 u32Count, dm_io void *pvUser)
{
  bf_mcp_role_ctx_st *pstC = (bf_mcp_role_ctx_st *)pvUser;
  if (NULL == pstC)
    return;
  if ((DM_OK == iRc) && (u32Count > 0u) && (NULL != pastRoles))
  {
    pstC->pastRoles =
        (bf_chat_role_st *)dm_calloc_tag(u32Count, sizeof(bf_chat_role_st), DM_MEM_TAG_SCENARIO);
    if (NULL == pstC->pastRoles)
      iRc = DM_ALLOC;
    else
    {
      memcpy(pstC->pastRoles, pastRoles, (size_t)u32Count * sizeof(bf_chat_role_st));
      pstC->u32RoleCnt = u32Count;
    }
  }
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iRc), pstC->acRpcIDRaw, iRc,
                          "role list failed");
    dm_free_tag(pstC);
    return;
  }
  if (DM_OK != acct_asset_list(pstC->i64ProjID, 0, bf_mcp__on_role_list_assets_done, pstC))
    bf_mcp__on_role_list_assets_done(DM_FAILD, NULL, 0u, pstC);
}

static void bf_mcp__on_role_mcp_set_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_mcp_role_ctx_st *pstC = (bf_mcp_role_ctx_st *)pvUser;
  char acNote[320], acHead[128];
  char *pcB = NULL;
  size_t uL = 0u, uC = 0u;

  if (NULL == pstC)
    return;
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iRc), pstC->acRpcIDRaw, iRc,
                          (DM_NOT_FOUND == iRc) ? "role not found" : "role mcp set failed");
    dm_free_tag(pstC);
    return;
  }
  (void)snprintf(acNote, sizeof(acNote), "role_id=%lld assets=%s", (long long)pstC->i64RoleID,
                 pstC->acAssetSummary);
  bf_mcp__audit_mcp_op(pstC->i64ProjID, pstC->i64BotID, "bind_set", "role_mcp_bindings_updated",
                       acNote);
  (void)snprintf(acHead, sizeof(acHead),
                 "{\"ok\":true,\"proj_id\":%lld,\"role_id\":%lld,\"mcp_bindings\":",
                 (long long)pstC->i64ProjID, (long long)pstC->i64RoleID);
  if ((DM_OK == bf_mcp__sb_append_cstr(&pcB, &uL, &uC, acHead)) &&
      (DM_OK == bf_mcp__sb_append_cstr(&pcB, &uL, &uC, pstC->acBindingsJson)) &&
      (DM_OK == bf_mcp__sb_append_cstr(&pcB, &uL, &uC, "}")))
    bf_mcp__reply_tool_ok(pstC->u64ConnID, pstC->acRpcIDRaw, pcB);
  else
    bf_mcp__reply_rpc_err(pstC->u64ConnID, 500, pstC->acRpcIDRaw, DM_ALLOC, "oom");
  dm_free_tag(pcB);
  dm_free_tag(pstC);
}

static int bf_mcp__role_mcp_validate_and_check(dm_in const dm_json_val_t *pstArr,
                                               dm_in const bf_mcp_call_ctx_st *pstCtx,
                                               dm_out bf_mcp_role_ctx_st *pstC, dm_out char *pcErr,
                                               dm_in size_t uErrCap)
{
  dm_json_mut_doc_t *pstMut = dm_json_mut_new(DM_FALSE);
  dm_json_mut_val_t *pstCp = (NULL != pstMut) ? dm_json_mut_copy(pstMut, pstArr) : NULL;
  char *pcRaw = NULL;
  size_t uRawLen = 0u, uCnt = dm_json_arr_size(pstArr), uI = 0u, uPos = 0u;
  int iRc = DM_ALLOC;

  if (NULL != pstCp)
  {
    dm_json_mut_set_root(pstMut, pstCp);
    pcRaw = dm_json_write(pstMut, &uRawLen);
  }
  dm_json_mut_free(pstMut);
  if (NULL == pcRaw)
    return DM_ALLOC;
  iRc = bf_chat_role_mcp_bindings_validate(pcRaw, pstC->acBindingsJson,
                                           sizeof(pstC->acBindingsJson), pcErr, uErrCap);
  dm_json_free(pcRaw);
  for (uI = 0u; (DM_OK == iRc) && (uI < uCnt); uI++)
  {
    const char *pcN =
        dm_json_val_str(dm_json_obj_get(dm_json_arr_get(pstArr, uI), "asset_name"), NULL);
    if ((NULL == pcN) || (DM_FALSE == catalog_mcp_asset_find_by_name(pcN, NULL)))
    {
      bf_mcp__audit_mcp_op(pstCtx->i64ProjID, pstCtx->i64BotID, "mount_denied",
                           (NULL != pcN) ? pcN : "invalid", "unregistered_or_disabled_mcp_asset");
      return BF_ACCT_E_ASSET_NOT_FOUND;
    }
    if ((uPos + 2u) < sizeof(pstC->acAssetSummary))
    {
      int iW = snprintf(pstC->acAssetSummary + uPos, sizeof(pstC->acAssetSummary) - uPos, "%s%s",
                        (uI > 0u) ? "," : "", pcN);
      if (iW > 0)
        uPos += ((size_t)iW < (sizeof(pstC->acAssetSummary) - uPos))
                    ? (size_t)iW
                    : (sizeof(pstC->acAssetSummary) - uPos - 1u);
    }
  }
  return iRc;
}

static bf_mcp_role_ctx_st *bf_mcp__alloc_role_ctx(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                                  dm_in int64 i64RoleID)
{
  bf_mcp_role_ctx_st *pstC =
      (bf_mcp_role_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL != pstC)
  {
    pstC->u64ConnID = pstCtx->u64ConnID;
    pstC->i64ProjID = pstCtx->i64ProjID;
    pstC->i64BotID = pstCtx->i64BotID;
    pstC->i64RoleID = i64RoleID;
    bf_str_copy(pstC->acRpcIDRaw, sizeof(pstC->acRpcIDRaw), pstCtx->acRpcIDRaw);
  }
  return pstC;
}

bool_t bf_mcp__dispatch_role_mcp(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                 dm_in const char *pcToolName, dm_in const dm_json_val_t *pstRoot)
{
  if (0 == strcmp(pcToolName, "botflow_role_mcp_list"))
  {
    bf_mcp_role_ctx_st *pstC =
        bf_mcp__alloc_role_ctx(pstCtx, dm_json_int(pstRoot, "/params/arguments/role_id", 0));
    int iRc = (NULL != pstC) ? bf_chat_role_list(pstCtx->i64ProjID, bf_mcp__on_role_list_done, pstC)
                             : DM_ALLOC;
    if (DM_OK != iRc)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                            iRc, "role list failed");
      dm_free_tag(pstC);
    }
    return DM_TRUE;
  }
  if (0 == strcmp(pcToolName, "botflow_role_mcp_set"))
  {
    const dm_json_val_t *pstArgs = dm_json_obj_get(dm_json_obj_get(pstRoot, "params"), "arguments");
    const dm_json_val_t *pstArr =
        (NULL != pstArgs) ? dm_json_obj_get(pstArgs, "mcp_bindings") : NULL;
    int64 i64RoleID = dm_json_int(pstRoot, "/params/arguments/role_id", 0);
    char acErr[160] = "invalid mcp_bindings";
    bf_mcp_role_ctx_st *pstC = NULL;
    int iRc = DM_ALLOC;

    if (DM_FALSE == bf_mcp__require_tier(pstCtx, BF_MCP_TIER_DIRECTOR, "director only"))
      return DM_TRUE;
    if ((i64RoleID <= 0) || (NULL == pstArr) || (DM_JSON_ARR != dm_json_val_type(pstArr)))
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                            "role_id (>0) and mcp_bindings array required");
      return DM_TRUE;
    }
    if (NULL != (pstC = bf_mcp__alloc_role_ctx(pstCtx, i64RoleID)))
      iRc = bf_mcp__role_mcp_validate_and_check(pstArr, pstCtx, pstC, acErr, sizeof(acErr));
    if (DM_OK == iRc)
      iRc = bf_chat_role_mcp_bindings_set(pstCtx->i64ProjID, i64RoleID, pstC->acBindingsJson,
                                          bf_mcp__on_role_mcp_set_done, pstC);
    if (DM_OK != iRc)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, (BF_ACCT_E_ASSET_NOT_FOUND == iRc) ? 404 : 400,
                            pstCtx->acRpcIDRaw, iRc,
                            (BF_ACCT_E_ASSET_NOT_FOUND == iRc) ? "mcp asset not found" : acErr);
      dm_free_tag(pstC);
    }
    return DM_TRUE;
  }
  return DM_FALSE;
}
