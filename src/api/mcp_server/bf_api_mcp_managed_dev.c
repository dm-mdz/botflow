/**
 ******************************************************************************
 * @file    bf_api_mcp_managed_dev.c
 * @brief   Director MCP botflow_bot_set_managed_devices (6429):
 *          - Director-only + strict same-project target bot_id check (DM_PERM/403);
 *          - Supports declarative device_ids[] (empty revokes all), grant_all
 *            (true=all desktop role_tier>=10 nodes, false=revoke all), and
 *            backward-compatible items[] + ANOM-1 follower forwarding;
 *          - Reuses 6429 bf_cluster_bot_managed_devices_set validation and
 *            emits structured DFX + sec_audit_log entries.
 ******************************************************************************
 */

#define DM_LOG_MOD "api.mcp.managed_dev"

#include "bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_dfx_log.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <stdio.h>
#include <string.h>

#define BF_MCP_MDEV_MAX_ITEMS 32u

typedef enum bf_mcp_mdev_mode
{
  BF_MCP_MDEV_ITEMS = 0,
  BF_MCP_MDEV_DEVICE_IDS = 1,
  BF_MCP_MDEV_GRANT_ALL = 2
} bf_mcp_mdev_mode_et;

typedef struct bf_mcp_mdev_req
{
  bf_mcp_call_ctx_st stCtx;
  int64 i64TargetBotID;
  char acBotUidOpt[BF_CHAT_UID_CAP];
  bf_mcp_mdev_mode_et eMode;
  bool_t bGrantAll;
  uint32 u32DefaultScope;
  bf_bot_managed_item_st astItems[BF_MCP_MDEV_MAX_ITEMS];
  uint32 u32ItemCnt;
  char aacDeviceIDs[BF_MCP_MDEV_MAX_ITEMS][BF_CLUSTER_DEV_ID_CAP];
  uint32 u32DeviceCnt;
} bf_mcp_mdev_req_st;

static const char *bf_mcp__mdev_mode_str(dm_in bf_mcp_mdev_mode_et eMode, dm_in bool_t bGrantAll)
{
  if (BF_MCP_MDEV_ITEMS == eMode)
    return "items";
  if (BF_MCP_MDEV_DEVICE_IDS == eMode)
    return "device_ids";
  return (DM_TRUE == bGrantAll) ? "grant_all" : "revoke_all";
}

static void bf_mcp__mdev_audit(dm_in const bf_mcp_call_ctx_st *pstCtx, dm_in int64 i64TargetBotID,
                               dm_in const char *pcAction, dm_in const char *pcMode,
                               dm_in uint32 u32Count, dm_in int iRc, dm_in const char *pcNote)
{
  bf_dfx_ctx_st stDfx;
  char acActor[32];
  char acSummary[160];

  memset(&stDfx, 0, sizeof(stDfx));
  stDfx.i64BotID = pstCtx->i64BotID;
  stDfx.i32Rc = (int32)iRc;
  stDfx.pcOp = (DM_OK == iRc) ? "MCP_MANAGED_DEV_SET" : "MCP_MANAGED_DEV_DENY";
  if (DM_OK == iRc)
  {
    BF_DFX_INFO(&stDfx, "proj=%lld target_bot=%lld mode=%s managed_count=%u action=%s",
                (long long)pstCtx->i64ProjID, (long long)i64TargetBotID, pcMode, (unsigned)u32Count,
                pcAction);
  }
  else
  {
    BF_DFX_WARN(&stDfx, "proj=%lld target_bot=%lld mode=%s action=%s note=%s",
                (long long)pstCtx->i64ProjID, (long long)i64TargetBotID, pcMode, pcAction,
                (NULL != pcNote) ? pcNote : "");
  }
  (void)snprintf(acActor, sizeof(acActor), "%lld", (long long)pstCtx->i64BotID);
  (void)snprintf(acSummary, sizeof(acSummary), "target_bot=%lld mode=%s count=%u",
                 (long long)i64TargetBotID, pcMode, (unsigned)u32Count);
  (void)gate_audit_record_ex(pstCtx->i64ProjID, pstCtx->i64BotID, 0, "managed_devices", pcAction,
                             "bot", acActor, acSummary, (NULL != pcNote) ? pcNote : "");
}

static bool_t bf_mcp__mdev_id_in_list(dm_in const char (*paacIDs)[BF_CLUSTER_DEV_ID_CAP],
                                      dm_in uint32 u32Cnt, dm_in const char *pcDev)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(paacIDs[u32I], pcDev))
      return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf_mcp__mdev_has_non_str_elem(dm_in const dm_json_val_t *pstRoot,
                                            dm_in const char *pcPtr)
{
  if (dm_json_bool(pstRoot, pcPtr, DM_FALSE) == dm_json_bool(pstRoot, pcPtr, DM_TRUE))
    return DM_TRUE;
  if (dm_json_int(pstRoot, pcPtr, -1234567) == dm_json_int(pstRoot, pcPtr, 7654321))
    return DM_TRUE;
  if (dm_json_double(pstRoot, pcPtr, -1.5) == dm_json_double(pstRoot, pcPtr, 2.5))
    return DM_TRUE;
  return DM_FALSE;
}

static int bf_mcp__mdev_parse_items(dm_in const dm_json_val_t *pstRoot,
                                    dm_io bf_mcp_mdev_req_st *pstReq, dm_out const char **ppcErrMsg)
{
  uint32 u32I = 0u;
  char acPtr[96];

  for (u32I = 0u; u32I <= BF_MCP_MDEV_MAX_ITEMS; u32I++)
  {
    const char *pcDev = NULL;
    uint32 u32Mask = 0u;

    (void)snprintf(acPtr, sizeof(acPtr), "/params/arguments/items/%u/target_device_id",
                   (unsigned)u32I);
    pcDev = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcDev)
    {
      (void)snprintf(acPtr, sizeof(acPtr), "/params/arguments/items/%u/enabled", (unsigned)u32I);
      if (DM_TRUE == bf_mcp__mdev_has_non_str_elem(pstRoot, acPtr))
      {
        *ppcErrMsg = "items entry missing target_device_id";
        return BF_MCP_E_BAD_REQ;
      }
      break;
    }
    if ('\0' == pcDev[0])
    {
      *ppcErrMsg = "items entry has empty target_device_id";
      return BF_MCP_E_BAD_REQ;
    }
    if (u32I >= BF_MCP_MDEV_MAX_ITEMS)
    {
      *ppcErrMsg = "too many items (max 32)";
      return BF_MCP_E_BAD_REQ;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "/params/arguments/items/%u/scope_mask", (unsigned)u32I);
    {
      int64 i64Mask = dm_json_int(pstRoot, acPtr, (int64)BF_MANAGED_SCOPE_ALL);
      if ((i64Mask < 1) || (i64Mask > (int64)BF_MANAGED_SCOPE_ALL))
      {
        *ppcErrMsg = "invalid item scope_mask";
        return BF_MCP_E_BAD_REQ;
      }
      u32Mask = (uint32)i64Mask;
    }
    bf_str_copy(pstReq->astItems[pstReq->u32ItemCnt].acTargetDeviceID,
                sizeof(pstReq->astItems[pstReq->u32ItemCnt].acTargetDeviceID), pcDev);
    (void)snprintf(acPtr, sizeof(acPtr), "/params/arguments/items/%u/enabled", (unsigned)u32I);
    pstReq->astItems[pstReq->u32ItemCnt].bEnabled = dm_json_bool(pstRoot, acPtr, DM_TRUE);
    pstReq->astItems[pstReq->u32ItemCnt].u32ScopeMask = u32Mask;
    pstReq->u32ItemCnt++;
  }
  return DM_OK;
}

static int bf_mcp__mdev_parse_device_ids(dm_in const dm_json_val_t *pstRoot,
                                         dm_io bf_mcp_mdev_req_st *pstReq,
                                         dm_out const char **ppcErrMsg)
{
  uint32 u32I = 0u;
  char acPtr[96];

  for (u32I = 0u; u32I <= BF_MCP_MDEV_MAX_ITEMS; u32I++)
  {
    const char *pcDev = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/params/arguments/device_ids/%u", (unsigned)u32I);
    pcDev = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcDev)
    {
      if (DM_TRUE == bf_mcp__mdev_has_non_str_elem(pstRoot, acPtr))
      {
        *ppcErrMsg = "device_ids elements must be non-empty strings";
        return BF_MCP_E_BAD_REQ;
      }
      break;
    }
    if ('\0' == pcDev[0])
    {
      *ppcErrMsg = "device_ids contains empty string";
      return BF_MCP_E_BAD_REQ;
    }
    if (DM_TRUE == bf_mcp__mdev_id_in_list(pstReq->aacDeviceIDs, pstReq->u32DeviceCnt, pcDev))
      continue;
    if (pstReq->u32DeviceCnt >= BF_MCP_MDEV_MAX_ITEMS)
    {
      *ppcErrMsg = "too many device_ids (max 32)";
      return BF_MCP_E_BAD_REQ;
    }
    bf_str_copy(pstReq->aacDeviceIDs[pstReq->u32DeviceCnt],
                sizeof(pstReq->aacDeviceIDs[pstReq->u32DeviceCnt]), pcDev);
    pstReq->u32DeviceCnt++;
  }
  return DM_OK;
}

static uint32 bf_mcp__mdev_build_final_items(dm_in const bf_mcp_mdev_req_st *pstReq,
                                             dm_out bf_bot_managed_item_st astOut[32])
{
  bf_bot_managed_dev_view_st astViews[BF_CLUSTER_NODE_MAX];
  uint32 u32NodeCnt = 0u;
  uint32 u32OutCnt = 0u;
  uint32 u32I = 0u;

  memset(astOut, 0, sizeof(astOut[0]) * BF_MCP_MDEV_MAX_ITEMS);
  if (BF_MCP_MDEV_ITEMS == pstReq->eMode)
  {
    if (pstReq->u32ItemCnt > 0u)
      memcpy(astOut, pstReq->astItems, sizeof(astOut[0]) * pstReq->u32ItemCnt);
    return pstReq->u32ItemCnt;
  }

  memset(astViews, 0, sizeof(astViews));
  (void)bf_cluster_node_list(pstReq->i64TargetBotID, astViews, (uint32)ARRAY_SIZE(astViews),
                             &u32NodeCnt);
  if (u32NodeCnt > (uint32)ARRAY_SIZE(astViews))
    u32NodeCnt = (uint32)ARRAY_SIZE(astViews);

  if (BF_MCP_MDEV_DEVICE_IDS == pstReq->eMode)
  {
    for (u32I = 0u; (u32I < pstReq->u32DeviceCnt) && (u32OutCnt < BF_MCP_MDEV_MAX_ITEMS); u32I++)
    {
      bf_str_copy(astOut[u32OutCnt].acTargetDeviceID, sizeof(astOut[u32OutCnt].acTargetDeviceID),
                  pstReq->aacDeviceIDs[u32I]);
      astOut[u32OutCnt].bEnabled = DM_TRUE;
      astOut[u32OutCnt].u32ScopeMask = pstReq->u32DefaultScope;
      u32OutCnt++;
    }
    for (u32I = 0u; (u32I < u32NodeCnt) && (u32OutCnt < BF_MCP_MDEV_MAX_ITEMS); u32I++)
    {
      if ((DM_TRUE != astViews[u32I].bManagedEnabled) ||
          (astViews[u32I].u32RoleTier < BF_ROLE_TIER_LAPTOP))
        continue;
      if (DM_TRUE == bf_mcp__mdev_id_in_list(pstReq->aacDeviceIDs, pstReq->u32DeviceCnt,
                                             astViews[u32I].acDeviceID))
        continue;
      bf_str_copy(astOut[u32OutCnt].acTargetDeviceID, sizeof(astOut[u32OutCnt].acTargetDeviceID),
                  astViews[u32I].acDeviceID);
      astOut[u32OutCnt].bEnabled = DM_FALSE;
      astOut[u32OutCnt].u32ScopeMask =
          (0u != astViews[u32I].u32ScopeMask) ? astViews[u32I].u32ScopeMask : BF_MANAGED_SCOPE_ALL;
      u32OutCnt++;
    }
    return u32OutCnt;
  }

  /* BF_MCP_MDEV_GRANT_ALL: true grants all desktop nodes (role_tier>=10); false revokes all */
  for (u32I = 0u; (u32I < u32NodeCnt) && (u32OutCnt < BF_MCP_MDEV_MAX_ITEMS); u32I++)
  {
    if (astViews[u32I].u32RoleTier < BF_ROLE_TIER_LAPTOP)
      continue;
    if ((DM_FALSE == pstReq->bGrantAll) && (DM_TRUE != astViews[u32I].bManagedEnabled))
      continue;
    bf_str_copy(astOut[u32OutCnt].acTargetDeviceID, sizeof(astOut[u32OutCnt].acTargetDeviceID),
                astViews[u32I].acDeviceID);
    astOut[u32OutCnt].bEnabled = pstReq->bGrantAll;
    astOut[u32OutCnt].u32ScopeMask =
        (DM_TRUE == pstReq->bGrantAll)
            ? pstReq->u32DefaultScope
            : ((0u != astViews[u32I].u32ScopeMask) ? astViews[u32I].u32ScopeMask
                                                   : BF_MANAGED_SCOPE_ALL);
    u32OutCnt++;
  }
  return u32OutCnt;
}

static void bf_mcp__mdev_reply_ok(dm_in const bf_mcp_mdev_req_st *pstReq, dm_in uint32 u32Managed)
{
  bf_bot_managed_dev_view_st astViews[BF_CLUSTER_NODE_MAX];
  uint32 u32NodeCnt = 0u;
  uint32 u32I = 0u;
  uint32 u32Emitted = 0u;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[128];
  int iRc = DM_OK;

  memset(astViews, 0, sizeof(astViews));
  (void)bf_cluster_node_list(pstReq->i64TargetBotID, astViews, (uint32)ARRAY_SIZE(astViews),
                             &u32NodeCnt);
  if (u32NodeCnt > (uint32)ARRAY_SIZE(astViews))
    u32NodeCnt = (uint32)ARRAY_SIZE(astViews);

  (void)snprintf(acHead, sizeof(acHead),
                 "{\"ok\":true,\"bot_id\":%lld,\"managed_count\":%u,\"device_ids\":[",
                 (long long)pstReq->i64TargetBotID, (unsigned)u32Managed);
  iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32NodeCnt); u32I++)
  {
    if (DM_TRUE != astViews[u32I].bManagedEnabled)
      continue;
    if (u32Emitted > 0u)
      iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, astViews[u32I].acDeviceID);
    u32Emitted++;
  }
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]}");
  if ((DM_OK == iRc) && (NULL != pcBuf))
    bf_mcp__reply_tool_ok(pstReq->stCtx.u64ConnID, pstReq->stCtx.acRpcIDRaw, pcBuf);
  else
    bf_mcp__reply_rpc_err(pstReq->stCtx.u64ConnID, 500, pstReq->stCtx.acRpcIDRaw, DM_ALLOC,
                          "out of memory");
  dm_free_tag(pcBuf);
}

static void bf_mcp__on_mdev_target_bot_got(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot,
                                           dm_io void *pvUser)
{
  bf_mcp_mdev_req_st *pstReq = (bf_mcp_mdev_req_st *)pvUser;
  bf_bot_managed_item_st astFinal[BF_MCP_MDEV_MAX_ITEMS];
  uint32 u32FinalCnt = 0u;
  uint32 u32Managed = 0u;
  const char *pcMode = NULL;
  int iSetRc = DM_OK;

  if (NULL == pstReq)
    return;
  if (DM_TRUE != g_stMcpSrv.bRunning)
  {
    dm_free_tag(pstReq);
    return;
  }
  pcMode = bf_mcp__mdev_mode_str(pstReq->eMode, pstReq->bGrantAll);
  if ((DM_OK != iRc) || (NULL == pstBot))
  {
    int iCode = (DM_OK != iRc) ? iRc : DM_NOT_FOUND;
    bf_mcp__mdev_audit(&pstReq->stCtx, pstReq->i64TargetBotID, "set_not_found", pcMode, 0u, iCode,
                       "target bot not found");
    bf_mcp__reply_rpc_err(pstReq->stCtx.u64ConnID, bf_mcp__http_status_for_err(iCode),
                          pstReq->stCtx.acRpcIDRaw, iCode, "target bot not found");
    dm_free_tag(pstReq);
    return;
  }
  if (pstBot->i64ProjID != pstReq->stCtx.i64ProjID)
  {
    bf_mcp__mdev_audit(&pstReq->stCtx, pstReq->i64TargetBotID, "set_denied_cross_project", pcMode,
                       0u, DM_PERM, "cross-project target bot_id forbidden");
    bf_mcp__reply_rpc_err(pstReq->stCtx.u64ConnID, 403, pstReq->stCtx.acRpcIDRaw, DM_PERM,
                          "cross-project target bot_id forbidden");
    dm_free_tag(pstReq);
    return;
  }
  if (('\0' == pstReq->acBotUidOpt[0]) && ('\0' != pstBot->acBotUID[0]))
    bf_str_copy(pstReq->acBotUidOpt, sizeof(pstReq->acBotUidOpt), pstBot->acBotUID);

  u32FinalCnt = bf_mcp__mdev_build_final_items(pstReq, astFinal);
  if (DM_TRUE == bf_mcp__try_fwd_set_managed_devices(
                     &pstReq->stCtx, pstReq->i64TargetBotID, astFinal, u32FinalCnt,
                     ('\0' != pstReq->acBotUidOpt[0]) ? pstReq->acBotUidOpt : NULL))
  {
    bf_mcp__mdev_audit(&pstReq->stCtx, pstReq->i64TargetBotID, "set_forwarded", pcMode, u32FinalCnt,
                       DM_OK, "forwarded to primary");
    dm_free_tag(pstReq);
    return;
  }

  iSetRc = bf_cluster_bot_managed_devices_set(pstReq->i64TargetBotID, astFinal, u32FinalCnt,
                                              &u32Managed);
  if (DM_OK != iSetRc)
  {
    bf_mcp__mdev_audit(&pstReq->stCtx, pstReq->i64TargetBotID, "set_failed", pcMode, u32FinalCnt,
                       iSetRc, bf_errno_name(iSetRc));
    bf_mcp__reply_rpc_err(pstReq->stCtx.u64ConnID, bf_mcp__http_status_for_err(iSetRc),
                          pstReq->stCtx.acRpcIDRaw, iSetRc, bf_errno_name(iSetRc));
    dm_free_tag(pstReq);
    return;
  }

  bf_mcp__mdev_audit(&pstReq->stCtx, pstReq->i64TargetBotID, "set_ok", pcMode, u32Managed, DM_OK,
                     "managed devices updated");
  bf_mcp__mdev_reply_ok(pstReq, u32Managed);
  dm_free_tag(pstReq);
}

static int bf_mcp__mdev_parse_args(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                   dm_in const dm_json_val_t *pstRoot,
                                   dm_io bf_mcp_mdev_req_st *pstReq, dm_out const char **ppcErrMsg)
{
  char cItems = '\0';
  char cDevs = '\0';
  char cGrant = '\0';
  char cScope = '\0';
  bool_t bHasItems = bf_mcp__args_key_val_char(pstCtx, "items", &cItems);
  bool_t bHasDevs = bf_mcp__args_key_val_char(pstCtx, "device_ids", &cDevs);
  bool_t bHasGrant = bf_mcp__args_key_val_char(pstCtx, "grant_all", &cGrant);
  bool_t bHasScope = bf_mcp__args_key_val_char(pstCtx, "scope_mask", &cScope);
  int64 i64Scope = (DM_TRUE == bHasScope) ? dm_json_int(pstRoot, "/params/arguments/scope_mask", -1)
                                          : (int64)BF_MANAGED_SCOPE_ALL;

  (void)cScope;
  if ((i64Scope < 1) || (i64Scope > (int64)BF_MANAGED_SCOPE_ALL))
  {
    *ppcErrMsg = "invalid scope_mask (expected 1..7)";
    return BF_MCP_E_BAD_REQ;
  }
  pstReq->u32DefaultScope = (uint32)i64Scope;

  if ((DM_FALSE == bHasItems) && (DM_FALSE == bHasDevs) && (DM_FALSE == bHasGrant))
  {
    *ppcErrMsg = "missing device_ids, grant_all, or items";
    return BF_MCP_E_BAD_REQ;
  }
  if ((DM_TRUE == bHasItems) && ('[' != cItems))
  {
    *ppcErrMsg = "invalid items (expected array)";
    return BF_MCP_E_BAD_REQ;
  }
  if ((DM_TRUE == bHasDevs) && ('[' != cDevs))
  {
    *ppcErrMsg = "invalid device_ids (expected string array)";
    return BF_MCP_E_BAD_REQ;
  }
  if ((DM_TRUE == bHasGrant) && ('t' != cGrant) && ('f' != cGrant))
  {
    *ppcErrMsg = "invalid grant_all (expected boolean)";
    return BF_MCP_E_BAD_REQ;
  }
  if ((DM_TRUE == bHasItems) && ((DM_TRUE == bHasDevs) || (DM_TRUE == bHasGrant)))
  {
    *ppcErrMsg = "conflicting arguments: items cannot be combined with device_ids or grant_all";
    return BF_MCP_E_BAD_REQ;
  }

  if (DM_TRUE == bHasItems)
  {
    pstReq->eMode = BF_MCP_MDEV_ITEMS;
    return bf_mcp__mdev_parse_items(pstRoot, pstReq, ppcErrMsg);
  }
  if (DM_TRUE == bHasDevs)
  {
    int iRc = bf_mcp__mdev_parse_device_ids(pstRoot, pstReq, ppcErrMsg);
    if (DM_OK != iRc)
      return iRc;
    if (DM_TRUE == bHasGrant)
    {
      bool_t bGrant = dm_json_bool(pstRoot, "/params/arguments/grant_all", DM_FALSE);
      if ((DM_TRUE == bGrant) || (pstReq->u32DeviceCnt > 0u))
      {
        *ppcErrMsg = "conflicting arguments: grant_all cannot be combined with device_ids";
        return BF_MCP_E_BAD_REQ;
      }
    }
    pstReq->eMode = BF_MCP_MDEV_DEVICE_IDS;
    return DM_OK;
  }

  pstReq->eMode = BF_MCP_MDEV_GRANT_ALL;
  pstReq->bGrantAll = dm_json_bool(pstRoot, "/params/arguments/grant_all", DM_FALSE);
  return DM_OK;
}

void bf_mcp__tool_set_managed_devices(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                      dm_in const dm_json_val_t *pstRoot)
{
  bf_mcp_mdev_req_st *pstReq = NULL;
  const char *pcErrMsg = "invalid arguments";
  int64 i64BotID = 0;
  int iRc = DM_OK;

  if (DM_TRUE != bf_mcp__require_tier(pstCtx, BF_MCP_TIER_DIRECTOR,
                                      "botflow_bot_set_managed_devices requires director bot"))
  {
    bf_mcp__mdev_audit(pstCtx, dm_json_int(pstRoot, "/params/arguments/bot_id", 0),
                       "set_denied_role", "denied", 0u, BF_MCP_E_FORBIDDEN,
                       "non-director caller denied");
    return;
  }
  i64BotID = dm_json_int(pstRoot, "/params/arguments/bot_id", 0);
  if (i64BotID <= 0)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing bot_id");
    return;
  }

  pstReq = (bf_mcp_mdev_req_st *)dm_calloc_tag(1u, sizeof(*pstReq), BF_MEM_TAG_HTTP);
  if (NULL == pstReq)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstReq->stCtx = *pstCtx;
  pstReq->stCtx.pcRawBody = NULL;
  pstReq->stCtx.uRawBodyLen = 0u;
  pstReq->i64TargetBotID = i64BotID;
  bf_str_copy(pstReq->acBotUidOpt, sizeof(pstReq->acBotUidOpt),
              dm_json_str(pstRoot, "/params/arguments/bot_uid", ""));

  iRc = bf_mcp__mdev_parse_args(pstCtx, pstRoot, pstReq, &pcErrMsg);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, iRc, pcErrMsg);
    dm_free_tag(pstReq);
    return;
  }

  iRc = bf_chat_bot_get(i64BotID, bf_mcp__on_mdev_target_bot_got, pstReq);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    dm_free_tag(pstReq);
  }
}
