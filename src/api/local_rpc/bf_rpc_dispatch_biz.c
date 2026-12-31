/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_biz.c
 * @brief   L4 Local RPC 业务层分发器（B1 工作区 / B2 对话与排队 / B3 任务与日程）。
 *          严格只调用 B1~B3 公开 C API，零直接 SQL 写表、零裸分配。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.biz"

#include "bf_rpc_priv.h"
#include "bf_rpc_proxy_chat.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_uid.h"
#include "biz/workspace/bf_biz_workspace.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void bf__ws_append_proj(dm_io bf_jbuf_st *pstB, dm_in const bf_proj_st *pstP,
                               dm_in bool_t bIncludeRawStages);
extern bool_t bf__rpc_try_proxy_chat_promote(dm_in uint32 u32Role, dm_in const char *pcReqJson,
                                             dm_in size_t uReqLen,
                                             dm_in const dm_json_val_t *pstRoot,
                                             dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                             dm_out int *piRcOut);
extern bool_t bf__rpc_try_proxy_chat_bot_write(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                                               dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                               dm_in const dm_json_val_t *pstRoot,
                                               dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                               dm_out int *piRcOut);

/* 公共简单 op 回调 */
static void bf__biz_on_rc(dm_in int iRc, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  if (NULL == pstW)
    return;
  if (DM_OK == iRc)
    bf__rpc_emit_ok(pstW->pfDone, pstW->pvUser);
  else
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, iRc, NULL);
  dm_free_tag(pstW);
}

static bf__rpc_async_wrap_st *bf__biz_alloc_wrap(dm_in bf_api_rpc_done_cb pfDone,
                                                 dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW =
      (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if (NULL != pstW)
  {
    pstW->pfDone = pfDone;
    pstW->pvUser = pvUser;
  }
  return pstW;
}

/* ========================================================================== */
/* B1 Workspace 异步回调与路由                                                 */
/* ========================================================================== */

static void bf__ws_on_proj_list(dm_in int iRc, dm_in const bf_ws_proj_list_res_st *pstRes,
                                dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  uint32 u32I = 0u;
  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstRes))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{\"items\":[");
  for (u32I = 0u; u32I < pstRes->u32Count; u32I++)
  {
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__ws_append_proj(&stB, &pstRes->pstItems[u32I], DM_FALSE);
  }
  bf__jbuf_append(&stB, "]}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__ws_on_proj_create(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstRes,
                                  dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstRes))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "id", pstRes->i64ID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "proj_uid", pstRes->acProjUID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "manager_bot_id", pstRes->i64ManagerBotID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "dm_conv_id", pstRes->i64DmConvID);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "path_exists", pstRes->bPathExists);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__ws_on_proj_get(dm_in int iRc, dm_in const bf_proj_st *pstP, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstP))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 512u);
  bf__ws_append_proj(&stB, pstP, DM_TRUE);
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__ws_on_extra_dirs(dm_in int iRc, dm_in const bf_ws_extra_dir_res_st *pstR,
                                 dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  uint32 u32I = 0u;
  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstR))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "bot_id", pstR->i64BotID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "device_id", pstR->acDeviceID);
  bf__jbuf_append(&stB, ",\"dirs\":[");
  for (u32I = 0u; u32I < pstR->u32Count; u32I++)
  {
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__jbuf_append_jstr(&stB, pstR->astDirs[u32I].acDirPath);
  }
  bf__jbuf_append(&stB, "]}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__ws_on_export(dm_in int iRc, dm_in const bf_ws_export_res_st *pstR,
                             dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstR))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "version", (uint64)pstR->u32Version);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "exported_ms", pstR->i64ExportedMs);
  bf__jbuf_kv_str(&stB, DM_TRUE, "dst_path", pstR->acDstPath);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "payload_bytes", pstR->u64PayloadBytes);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "spilled_to_file", pstR->bSpilledToFile);
  bf__jbuf_kv_str(&stB, DM_TRUE, "payload_json",
                  (DM_TRUE == pstR->bSpilledToFile)
                      ? ""
                      : ((NULL != pstR->pcPayloadJson) ? pstR->pcPayloadJson : "{}"));
  bf__jbuf_kv_raw(&stB, DM_TRUE, "redacted_secrets",
                  (NULL != pstR->pcRedactedSecretsJson) ? pstR->pcRedactedSecretsJson : "[]");
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__ws_on_import(dm_in int iRc, dm_in const bf_ws_import_res_st *pstR,
                             dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  uint32 u32SkipTotal = 0u;
  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstR))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  u32SkipTotal = (pstR->u32SkippedDups > pstR->u32SkippedProjs)
                     ? pstR->u32SkippedDups
                     : (pstR->u32SkippedProjs + pstR->u32SkippedExtra);
  bf__jbuf_init(&stB, 384u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "backup_path", pstR->acBackupPath);
  bf__jbuf_append(&stB, ",\"imported\":{");
  bf__jbuf_kv_u64(&stB, DM_FALSE, "projects", (uint64)pstR->u32ImportedProjs);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "bots", (uint64)pstR->u32ImportedBots);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "convs", (uint64)pstR->u32ImportedConvs);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "msgs", (uint64)pstR->u32ImportedMsgs);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "roles", (uint64)pstR->u32ImportedRoles);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "groups", (uint64)pstR->u32ImportedGroups);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "mems", (uint64)pstR->u32ImportedMems);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "tasks", (uint64)pstR->u32ImportedTasks);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "task_batches", (uint64)pstR->u32ImportedTaskBatches);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "task_decisions", (uint64)pstR->u32ImportedTaskDecisions);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "schedules", (uint64)pstR->u32ImportedSchedules);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "attachments", (uint64)pstR->u32ImportedAttachments);
  bf__jbuf_append(&stB, "}");
  bf__jbuf_kv_u64(&stB, DM_TRUE, "skipped_duplicates", (uint64)u32SkipTotal);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "imported_projs", (uint64)pstR->u32ImportedProjs);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "skipped_projs", (uint64)pstR->u32SkippedProjs);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static const char *bf__rpc_work_dir_param(dm_in const dm_json_val_t *pstRoot)
{
  return dm_json_str(pstRoot, "/work_dir", dm_json_str(pstRoot, "/workspace_path", NULL));
}

static int bf__rpc_handle_chat_export(dm_in const dm_json_val_t *pstRoot,
                                      dm_io bf__rpc_async_wrap_st *pstW)
{
  bf_ws_export_opt_st stOpt;
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.bIncludeArchived = dm_json_bool(pstRoot, "/include_archived", DM_TRUE);
  stOpt.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  stOpt.bIncludeMessages = dm_json_bool(pstRoot, "/include_messages", DM_TRUE);
  stOpt.pcDstPath = dm_json_str(pstRoot, "/dst_path", NULL);
  if ((0 == stOpt.i64ProjID) && (DM_TRUE == stOpt.bIncludeMessages))
  {
    return bf_ws_export_snapshot(stOpt.bIncludeArchived, stOpt.pcDstPath, bf__ws_on_export, pstW);
  }
  return bf_ws_export_snapshot_ex(&stOpt, bf__ws_on_export, pstW);
}

static int bf__rpc_handle_proj_copy(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                                    dm_in const dm_json_val_t *pstRoot,
                                    dm_io bf__rpc_async_wrap_st *pstW)
{
  bf_ws_proj_copy_req_st stReq;
  const char *pcWorkDir = bf__rpc_work_dir_param(pstRoot);

  if ((0u != (u32Role & DM_ROLE_MOBILE)) && (NULL != pcWorkDir) && ('\0' != pcWorkDir[0]))
  {
    bf__rpc_sec_deny_log("MOBILE_POLICY_DENY", DM_PERM, "rpc", u32Role, u32LinkID,
                         DM_CONN_ID_INVALID, "proj_copy_workdir_forbidden");
    return DM_PERM;
  }
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64SrcProjID = dm_json_int(pstRoot, "/src_id", 0);
  stReq.pcName = dm_json_str(pstRoot, "/name", "");
  stReq.pcWorkDir = pcWorkDir;
  stReq.pcDeviceID = dm_json_str(pstRoot, "/device_id", g_stLocalRpc.acLocalDeviceID);
  stReq.bDeepCopy = (BF_RPC_CHAT_PROJ_DEEP_COPY == u32LinkID) ? DM_TRUE : DM_FALSE;
  stReq.bCopyMemory = dm_json_bool(pstRoot, "/copy_memory", stReq.bDeepCopy);
  return bf_ws_proj_copy(&stReq, bf__ws_on_proj_create, pstW);
}

static int bf__rpc_handle_workspace(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                                    dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                    dm_in const dm_json_val_t *pstRoot,
                                    dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = bf__biz_alloc_wrap(pfDone, pvUser);
  int iRc = DM_OK;
  (void)pcReqJson;
  (void)uReqLen;
  if (NULL == pstW)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }

  switch (u32LinkID)
  {
  case BF_RPC_CHAT_PROJ_LIST:
    iRc = bf_ws_proj_list(dm_json_bool(pstRoot, "/include_archived", DM_FALSE),
                          dm_json_str(pstRoot, "/device_id", g_stLocalRpc.acLocalDeviceID),
                          bf__ws_on_proj_list, pstW);
    break;
  case BF_RPC_CHAT_PROJ_CREATE:
  {
    bf_ws_proj_create_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.pcName = dm_json_str(pstRoot, "/name", "");
    stReq.pcWorkDir = bf__rpc_work_dir_param(pstRoot);
    stReq.pcStage = dm_json_str(pstRoot, "/stage", NULL);
    stReq.pcDesc = dm_json_str(pstRoot, "/desc", dm_json_str(pstRoot, "/description", NULL));
    stReq.pcVendor = dm_json_str(pstRoot, "/vendor", NULL);
    stReq.pcDeviceID = dm_json_str(pstRoot, "/device_id", g_stLocalRpc.acLocalDeviceID);
    iRc = bf_ws_proj_create(&stReq, bf__ws_on_proj_create, pstW);
    break;
  }
  case BF_RPC_CHAT_PROJ_UPDATE:
  {
    bf_ws_proj_update_req_st stReq;
    bf__rpc_parse_proj_update(pstRoot, &stReq);
    iRc = bf_ws_proj_update(&stReq, bf__ws_on_proj_get, pstW);
    break;
  }
  case BF_RPC_CHAT_PROJ_ARCHIVE:
    iRc = bf_ws_proj_archive(dm_json_int(pstRoot, "/id", 0),
                             dm_json_bool(pstRoot, "/archived", DM_TRUE), bf__biz_on_rc, pstW);
    break;
  case BF_RPC_CHAT_PROJ_DELETE:
    iRc = bf_ws_proj_delete(dm_json_int(pstRoot, "/id", 0),
                            dm_json_bool(pstRoot, "/force", DM_FALSE), bf__biz_on_rc, pstW);
    break;
  case BF_RPC_CHAT_PROJ_COPY_TEAM:
  case BF_RPC_CHAT_PROJ_DEEP_COPY:
    iRc = bf__rpc_handle_proj_copy(u32Role, u32LinkID, pstRoot, pstW);
    break;
  case BF_RPC_CHAT_EXPORT:
    iRc = bf__rpc_handle_chat_export(pstRoot, pstW);
    break;
  case BF_RPC_CHAT_IMPORT:
  {
    const char *pcTag = dm_json_str(pstRoot, "/source_tag", NULL);
    const char *pcSrcPath = dm_json_str(pstRoot, "/src_path", NULL);
    const char *pcPay = dm_json_str(pstRoot, "/payload_json", NULL);
    size_t uPayLen = 0u;
    if ((NULL == pcTag) || ('\0' == pcTag[0]))
      pcTag = dm_json_str(pstRoot, "/source_key", "cli");
    if ((NULL == pcTag) || ('\0' == pcTag[0]))
      pcTag = "cli";
    if ((NULL != pcSrcPath) && ('\0' != pcSrcPath[0]))
    {
      iRc = bf_ws_import_snapshot_file(pcTag, pcSrcPath, bf__ws_on_import, pstW);
      break;
    }
    if ((NULL != pcPay) && ('\0' != pcPay[0]))
    {
      uPayLen = strlen(pcPay);
    }
    else
    {
      const char *pcDataObj = NULL;
      size_t uDataLen = 0u;
      bool_t bHasData = DM_FALSE;
      if ((DM_OK == bf__json_extract_top_obj_key(pcReqJson, uReqLen, "data", &pcDataObj, &uDataLen,
                                                 &bHasData)) &&
          (DM_TRUE == bHasData) && (NULL != pcDataObj) && (uDataLen > 0u))
      {
        pcPay = pcDataObj;
        uPayLen = uDataLen;
      }
      else
      {
        pcPay = "";
        uPayLen = 0u;
      }
    }
    iRc = bf_ws_import_snapshot(pcTag, pcPay, uPayLen, bf__ws_on_import, pstW);
    break;
  }
  case BF_RPC_CHAT_BOT_EXTRA_DIRS_SET:
  {
    const char *apcDirs[BF_WS_EXTRA_DIR_MAX + 2u];
    size_t auLens[BF_WS_EXTRA_DIR_MAX + 2u];
    char acPtr[24];
    uint32 u32Cnt = 0u;
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < (BF_WS_EXTRA_DIR_MAX + 2u); u32I++)
    {
      const char *pcD = NULL;
      (void)snprintf(acPtr, sizeof(acPtr), "/dirs/%u", (unsigned)u32I);
      pcD = dm_json_str(pstRoot, acPtr, NULL);
      if (NULL == pcD)
      {
        break;
      }
      apcDirs[u32Cnt] = pcD;
      auLens[u32Cnt] = strlen(pcD);
      u32Cnt++;
    }
    iRc = bf_ws_extra_dirs_set(dm_json_int(pstRoot, "/bot_id", 0),
                               dm_json_str(pstRoot, "/device_id", g_stLocalRpc.acLocalDeviceID),
                               dm_json_str(pstRoot, "/target_os", NULL),
                               (0u != (u32Role & DM_ROLE_MOBILE)) ? DM_TRUE : DM_FALSE, apcDirs,
                               auLens, u32Cnt, bf__ws_on_extra_dirs, pstW);
    break;
  }
  default:
    iRc = DM_LINK_ERR_NOT_FOUND;
    break;
  }

  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
  }
  return iRc;
}

/* ========================================================================== */
/* B2 Chat 异步回调与路由                                                      */
/* ========================================================================== */

static void bf__chat_on_id(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid,
                           dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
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
  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "id", i64ID);
  if (NULL != pcUid)
  {
    bf__jbuf_kv_str(&stB, DM_TRUE, "uid", pcUid);
  }
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__chat_on_bot_create(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                                   dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstOut))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "id", pstOut->i64BotID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "bot_uid", pstOut->acBotUID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "role_id", pstOut->i64RoleID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "dm_conv_id", pstOut->i64DmConvID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "exec_device_id", pstOut->acExecDeviceID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "bind_epoch", pstOut->i64BindEpoch);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

void bf__chat_append_bot(dm_io bf_jbuf_st *pstB, dm_in const bf_chat_bot_st *pstBot)
{
  bf__jbuf_append(pstB, "{");
  bf__jbuf_kv_i64(pstB, DM_FALSE, "id", pstBot->i64ID);
  bf__jbuf_kv_str(pstB, DM_TRUE, "bot_uid", pstBot->acBotUID);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "proj_id", pstBot->i64ProjID);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "role_id", pstBot->i64RoleID);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "group_id", pstBot->i64GroupID);
  bf__jbuf_kv_str(pstB, DM_TRUE, "name", pstBot->acName);
  bf__jbuf_kv_str(pstB, DM_TRUE, "role", pstBot->acRole);
  bf__jbuf_kv_str(pstB, DM_TRUE, "avatar_json", pstBot->acAvatarJson);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "sort_order", (int64)pstBot->i32SortOrder);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "dm_conv_id", pstBot->i64DmConvID);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "pinned", pstBot->bPinned);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "hidden", pstBot->bHidden);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "handoff_summary", pstBot->bHandoffSummary);
  bf__jbuf_kv_str(pstB, DM_TRUE, "exec_device_id", pstBot->acExecDeviceID);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "bind_epoch", pstBot->i64BindEpoch);
  bf__jbuf_kv_str(pstB, DM_TRUE, "vendor", pstBot->acVendor);
  bf__jbuf_kv_str(pstB, DM_TRUE, "model", pstBot->acModel);
  bf__jbuf_kv_str(pstB, DM_TRUE, "effort", pstBot->acEffort);
  bf__jbuf_kv_str(pstB, DM_TRUE, "perm_mode", pstBot->acPermMode);
  bf__jbuf_kv_str(pstB, DM_TRUE, "service_tier", pstBot->acServiceTier);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "skip_perms", pstBot->bSkipPerms);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "last_completed_at_ms", pstBot->i64LastCompletedAtMs);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "parent_bot_id", pstBot->i64ParentBotID);
  bf__jbuf_kv_str(pstB, DM_TRUE, "parent_bot_uid", pstBot->acParentBotUID);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "ephemeral", pstBot->bEphemeral);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "retired_ms", pstBot->i64RetiredMs);
  bf__jbuf_kv_str(pstB, DM_TRUE, "org_role",
                  ('\0' != pstBot->acOrgRole[0]) ? pstBot->acOrgRole : BF_CHAT_ORG_ROLE_WORKER);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "vault_fill_mask",
                  (int64)(pstBot->u32VaultFillMask & BF_VAULT_FILL_ALL));
  bf__jbuf_kv_bool(pstB, DM_TRUE, "vault_fill_term",
                   (0u != (pstBot->u32VaultFillMask & BF_VAULT_FILL_TERM)) ? DM_TRUE : DM_FALSE);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "vault_fill_browser",
                   (0u != (pstBot->u32VaultFillMask & BF_VAULT_FILL_BROWSER)) ? DM_TRUE : DM_FALSE);
  bf__jbuf_append(pstB, "}");
}

static void bf__chat_on_bot_get(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot,
                                dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstBot))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 384u);
  bf__chat_append_bot(&stB, pstBot);
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__chat_on_bot_list(dm_in int iRc, dm_in const bf_chat_bot_st *pastBots,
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
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__chat_append_bot(&stB, &pastBots[u32I]);
  }
  bf__jbuf_append(&stB, "]}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__chat_on_group_list(dm_in int iRc, dm_in const bf_chat_group_st *pastGroups,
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
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{\"items\":[");
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_i64(&stB, DM_FALSE, "id", pastGroups[u32I].i64ID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "group_uid", pastGroups[u32I].acGroupUID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "name", pastGroups[u32I].acName);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "]}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__chat_append_conv_members(dm_io bf_jbuf_st *pstB, dm_in const bf_chat_conv_st *pstC)
{
  uint32 u32M = 0u;

  bf__jbuf_append(pstB, ",\"member_bot_ids\":[");
  for (u32M = 0u; u32M < pstC->u32MemberCount; u32M++)
  {
    if (u32M > 0u)
      bf__jbuf_append_n(pstB, ",", 1u);
    bf__jbuf_append_i64(pstB, pstC->ai64MemberBotIDs[u32M]);
  }
  bf__jbuf_append(pstB, "],\"members\":[");
  for (u32M = 0u; u32M < pstC->u32MemberInfoCount; u32M++)
  {
    const bf_chat_conv_member_info_st *pstMi = &pstC->astMembers[u32M];
    if (u32M > 0u)
      bf__jbuf_append_n(pstB, ",", 1u);
    bf__jbuf_append(pstB, "{");
    bf__jbuf_kv_i64(pstB, DM_FALSE, "bot_id", pstMi->i64BotID);
    bf__jbuf_kv_str(pstB, DM_TRUE, "name", pstMi->acName);
    bf__jbuf_kv_str(pstB, DM_TRUE, "role_name", pstMi->acRoleName);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "proj_id", pstMi->i64ProjID);
    bf__jbuf_kv_str(pstB, DM_TRUE, "proj_name", pstMi->acProjName);
    bf__jbuf_kv_bool(pstB, DM_TRUE, "cross_project", pstMi->bCrossProject);
    bf__jbuf_append(pstB, "}");
  }
  bf__jbuf_append(pstB, "]");
}

static void bf__chat_on_conv_list(dm_in int iRc, dm_in const bf_chat_conv_st *pastConvs,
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
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_i64(&stB, DM_FALSE, "id", pastConvs[u32I].i64ID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "proj_id", pastConvs[u32I].i64ProjID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "kind", pastConvs[u32I].acKind);
    bf__jbuf_kv_str(&stB, DM_TRUE, "title", pastConvs[u32I].acTitle);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "pinned", pastConvs[u32I].bPinned);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "dissolved", pastConvs[u32I].bDissolved);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "cross_project", pastConvs[u32I].bCrossProject);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "last_seq", pastConvs[u32I].i64LastSeq);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "last_msg_ms", pastConvs[u32I].i64LastMsgMs);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "unread_count", pastConvs[u32I].i64UnreadCount);
    bf__chat_append_conv_members(&stB, &pastConvs[u32I]);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "]}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__chat_on_msg_send(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut,
                                 dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  bool_t bCanW = DM_FALSE;
  bool_t bCanP = DM_FALSE;
  const char *pcEff = NULL;
  if (NULL == pstW)
    return;
  if ((DM_OK != iRc) || (NULL == pstOut))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  pcEff = bf_chat_project_effective_qstate(pstOut->eQueueState, 0, 0, NULL,
                                           pstOut->bExecDeviceOffline, &bCanW, &bCanP);
  bf__jbuf_init(&stB, 320u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "msg_id", pstOut->i64MsgID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "msg_uid", pstOut->acMsgUID);
  if ('\0' != pstOut->acClientMsgID[0])
    bf__jbuf_kv_str(&stB, DM_TRUE, "client_msg_id", pstOut->acClientMsgID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "conv_seq", pstOut->i64ConvSeq);
  bf__jbuf_kv_str(&stB, DM_TRUE, "queue_state", pcEff);
  bf__jbuf_kv_str(&stB, DM_TRUE, "effective_queue_state", pcEff);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "can_withdraw", bCanW);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "can_promote", bCanP);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "turn_id", pstOut->i64TurnID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "turn_uid", pstOut->acTurnUID);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "dedup_hit", pstOut->bDedupHit);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "exec_device_offline", pstOut->bExecDeviceOffline);
  bf__jbuf_kv_str(&stB, DM_TRUE, "actual_delivery_mode",
                  ('\0' != pstOut->acActualDeliveryMode[0]) ? pstOut->acActualDeliveryMode
                                                            : "immediate");
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__chat_on_raw_json(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                                 dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  if (NULL == pstW)
    return;
  if ((DM_OK != iRc) || (NULL == pcJson))
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
  else if (NULL != pstW->pfDone)
    pstW->pfDone(DM_OK, pcJson, uLen, pstW->pvUser);
  dm_free_tag(pstW);
}

static void bf__chat_on_msg_history_ex(dm_in int iRc, dm_in const bf_chat_msg_st *pastMsgs,
                                       dm_in uint32 u32Count, dm_in bool_t bHasMore,
                                       dm_in const bf_chat_conv_telemetry_st *pstTelOpt,
                                       dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  if (DM_OK != iRc)
  {
    bf__rpc_chat_on_msg_history_ex(iRc, pastMsgs, u32Count, bHasMore, pstTelOpt, pvUser);
    return;
  }
  if (NULL == pstW)
    return;
  bf__jbuf_init(&stB, 512u);
  if (DM_OK != bf_chat_history_serialize_json(pastMsgs, u32Count, bHasMore, pstTelOpt, &stB))
  {
    bf__jbuf_fini(&stB);
    bf__rpc_proxy_chat_emit_history_ex(pastMsgs, u32Count, bHasMore, pstTelOpt, pstW);
    return;
  }
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__chat_on_msg_list(dm_in int iRc, dm_in const bf_chat_msg_st *pastMsgs,
                                 dm_in uint32 u32Count, dm_in bool_t bHasMore, dm_io void *pvUser)
{
  bf__chat_on_msg_history_ex(iRc, pastMsgs, u32Count, bHasMore, NULL, pvUser);
}

static void bf__chat_on_search(dm_in int iRc, dm_in const bf_chat_search_item_st *pastItems,
                               dm_in uint32 u32Count, dm_in int64 i64Total, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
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
  bf__jbuf_init(&stB, 384u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "total", i64Total);
  bf__jbuf_append(&stB, ",\"items\":[");
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    if (u32I > 0u)
      bf__jbuf_append_n(&stB, ",", 1u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_i64(&stB, DM_FALSE, "msg_id", pastItems[u32I].i64MsgID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "conv_id", pastItems[u32I].i64ConvID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "conv_seq", pastItems[u32I].i64ConvSeq);
    bf__jbuf_kv_str(&stB, DM_TRUE, "snippet", pastItems[u32I].acSnippet);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "]}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__chat_on_withdraw(dm_in int iRc, dm_in const bf_chat_withdraw_out_st *pstOut,
                                 dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstOut))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "msg_id", pstOut->i64MsgID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "body_text",
                  (NULL != pstOut->pcBodyText) ? pstOut->pcBodyText : "");
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__chat_on_promote(dm_in int iRc, dm_in const bf_chat_promote_out_st *pstOut,
                                dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstW)
    return;
  if ((DM_OK != iRc) || (NULL == pstOut))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "conv_id", pstOut->i64ConvID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "msg_id", pstOut->i64MsgID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "msg_uid", pstOut->acMsgUID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "action", pstOut->acAction);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "turn_id", pstOut->i64TurnID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "turn_uid", pstOut->acTurnUID);
  bf__jbuf_kv_str(
      &stB, DM_TRUE, "queue_state",
      bf_chat_project_effective_qstate(pstOut->eQueueState, 0, 0, NULL, DM_FALSE, NULL, NULL));
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__chat_on_dispatch(dm_in int iRc, dm_in const bf_chat_dispatch_out_st *pstOut,
                                 dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstOut))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "turn_id", pstOut->i64TurnID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "turn_uid", pstOut->acTurnUID);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "fed_count", (uint64)pstOut->u32FedCount);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__chat_on_mem(dm_in int iRc, dm_in const bf_chat_mem_st *pstMem, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstMem))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_str(&stB, DM_FALSE, "scope", pstMem->acScope);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "bot_id", pstMem->i64BotID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "content", (NULL != pstMem->pcContent) ? pstMem->pcContent : "");
  bf__jbuf_kv_u64(&stB, DM_TRUE, "rune_count", (uint64)pstMem->u32RuneCount);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__chat_on_sess_list(dm_in int iRc, dm_in const bf_chat_session_ref_st *pastSess,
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
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{\"items\":[");
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_i64(&stB, DM_FALSE, "id", pastSess[u32I].i64ID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "bot_id", pastSess[u32I].i64BotID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "conv_id", pastSess[u32I].i64ConvID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "native_sess_id", pastSess[u32I].acNativeSessID);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "skip_perms", pastSess[u32I].bSkipPerms);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "]}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__chat_on_slash_exec(dm_in int iRc, dm_in const bf_chat_slash_exec_out_st *pstOut,
                                   dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstW)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstOut))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_str(&stB, DM_FALSE, "mode", pstOut->acMode);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "turn_id", pstOut->i64TurnID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "compaction_msg_id", pstOut->i64CompactionMsgID);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "session_reset", pstOut->bSessionReset);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static int bf__rpc_parse_bot_update(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                                    dm_out bf_chat_bot_update_in_st *pstIn)
{
  const char *pcUid = dm_json_str(pstRoot, "/bot_uid", "");
  memset(pstIn, 0, sizeof(*pstIn));
  pstIn->i64BotID = dm_json_int(pstRoot, "/id", dm_json_int(pstRoot, "/bot_id", 0));
  if (('\0' != pcUid[0]) && ((pstIn->i64BotID <= 0) || (0u != (u32Role & DM_ROLE_PEER))))
  {
    pstIn->i64BotID = bf_chat_bot_find_id_by_uid_cached(pcUid);
    if (pstIn->i64BotID <= 0)
      return DM_NOT_FOUND;
  }
  else if (0u != (u32Role & DM_ROLE_PEER))
    return DM_NOT_FOUND;
  if (DM_TRUE == bf__json_has_str(pstRoot, "/name"))
  {
    pstIn->u32BotMask |= BF_BOT_UPD_NAME;
    pstIn->pcName = dm_json_str(pstRoot, "/name", "");
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/role"))
  {
    pstIn->u32BotMask |= BF_BOT_UPD_ROLE_NAME;
    pstIn->pcRole = dm_json_str(pstRoot, "/role", "");
  }
  else if (DM_TRUE == bf__json_has_str(pstRoot, "/role_name"))
  {
    pstIn->u32BotMask |= BF_BOT_UPD_ROLE_NAME;
    pstIn->pcRole = dm_json_str(pstRoot, "/role_name", "");
  }
  if (DM_TRUE == bf__json_has_int(pstRoot, "/group_id"))
  {
    pstIn->u32BotMask |= BF_BOT_UPD_GROUP;
    pstIn->i64GroupID = dm_json_int(pstRoot, "/group_id", 0);
  }
  if (DM_TRUE == bf__json_has_int(pstRoot, "/role_id"))
  {
    pstIn->u32BotMask |= BF_BOT_UPD_ROLE;
    pstIn->i64RoleID = dm_json_int(pstRoot, "/role_id", 0);
  }
  if (DM_TRUE == bf__json_has_bool(pstRoot, "/pinned"))
  {
    pstIn->u32BotMask |= BF_BOT_UPD_PINNED;
    pstIn->bPinned = dm_json_bool(pstRoot, "/pinned", DM_FALSE);
  }
  if (DM_TRUE == bf__json_has_bool(pstRoot, "/hidden"))
  {
    pstIn->u32BotMask |= BF_BOT_UPD_HIDDEN;
    pstIn->bHidden = dm_json_bool(pstRoot, "/hidden", DM_FALSE);
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/avatar_json"))
  {
    pstIn->u32BotMask |= BF_BOT_UPD_AVATAR;
    pstIn->pcAvatarJson = dm_json_str(pstRoot, "/avatar_json", "{}");
  }
  if (DM_TRUE == bf__json_has_int(pstRoot, "/sort_order"))
  {
    pstIn->u32BotMask |= BF_BOT_UPD_SORT;
    pstIn->i32SortOrder = (int32)dm_json_int(pstRoot, "/sort_order", 0);
  }
  if (DM_TRUE == bf__json_has_bool(pstRoot, "/handoff_summary"))
  {
    pstIn->u32BotMask |= BF_BOT_UPD_HANDOFF;
    pstIn->bHandoffSummary = dm_json_bool(pstRoot, "/handoff_summary", DM_TRUE);
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/org_role"))
  {
    pstIn->u32BotMask |= BF_BOT_UPD_ORG_ROLE;
    pstIn->pcOrgRole = dm_json_str(pstRoot, "/org_role", "");
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/parent_bot_uid"))
  {
    pstIn->u32BotMask |= BF_BOT_UPD_PARENT_BOT_UID;
    pstIn->bSetParentBotUID = DM_TRUE;
    pstIn->pcParentBotUID = dm_json_str(pstRoot, "/parent_bot_uid", "");
  }
  if (DM_TRUE == bf__json_has_int(pstRoot, "/vault_fill_mask"))
  {
    int64 i64Mask = dm_json_int(pstRoot, "/vault_fill_mask", -1);
    if ((i64Mask < 0) || (i64Mask > (int64)BF_VAULT_FILL_ALL))
    {
      return DM_INVALID;
    }
    pstIn->u32BotMask |= BF_BOT_UPD_VAULT_FILL_MASK;
    pstIn->bHasVaultFillMask = DM_TRUE;
    pstIn->u32VaultFillMask = (uint32)i64Mask;
  }
  else if (DM_TRUE == bf__json_has_key(pstRoot, "/vault_fill_mask"))
  {
    return DM_INVALID;
  }
  else
  {
    if (DM_TRUE == bf__json_has_bool(pstRoot, "/vault_fill_term"))
    {
      pstIn->u32BotMask |= BF_BOT_UPD_VAULT_FILL_TERM;
      pstIn->bHasVaultFillTerm = DM_TRUE;
      pstIn->bVaultFillTerm = dm_json_bool(pstRoot, "/vault_fill_term", DM_FALSE);
    }
    if (DM_TRUE == bf__json_has_bool(pstRoot, "/vault_fill_browser"))
    {
      pstIn->u32BotMask |= BF_BOT_UPD_VAULT_FILL_BROWSER;
      pstIn->bHasVaultFillBrowser = DM_TRUE;
      pstIn->bVaultFillBrowser = dm_json_bool(pstRoot, "/vault_fill_browser", DM_FALSE);
    }
  }
  pstIn->stBindPatch.i64BotID = pstIn->i64BotID;
  if (DM_TRUE == bf__json_has_str(pstRoot, "/device_id"))
  {
    bf_str_copy(pstIn->stBindPatch.acDeviceID, sizeof(pstIn->stBindPatch.acDeviceID),
                dm_json_str(pstRoot, "/device_id", ""));
  }
  else if (DM_TRUE == bf__json_has_str(pstRoot, "/exec_device_id"))
  {
    bf_str_copy(pstIn->stBindPatch.acDeviceID, sizeof(pstIn->stBindPatch.acDeviceID),
                dm_json_str(pstRoot, "/exec_device_id", ""));
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/vendor"))
  {
    pstIn->stBindPatch.u32Mask |= BF_BIND_MASK_VENDOR;
    bf_str_copy(pstIn->stBindPatch.acVendor, sizeof(pstIn->stBindPatch.acVendor),
                dm_json_str(pstRoot, "/vendor", ""));
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/model"))
  {
    pstIn->stBindPatch.u32Mask |= BF_BIND_MASK_MODEL;
    bf_str_copy(pstIn->stBindPatch.acModel, sizeof(pstIn->stBindPatch.acModel),
                dm_json_str(pstRoot, "/model", ""));
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/effort"))
  {
    pstIn->stBindPatch.u32Mask |= BF_BIND_MASK_EFFORT;
    bf_str_copy(pstIn->stBindPatch.acEffort, sizeof(pstIn->stBindPatch.acEffort),
                dm_json_str(pstRoot, "/effort", ""));
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/perm_mode"))
  {
    pstIn->stBindPatch.u32Mask |= BF_BIND_MASK_PERM_MODE;
    bf_str_copy(pstIn->stBindPatch.acPermMode, sizeof(pstIn->stBindPatch.acPermMode),
                dm_json_str(pstRoot, "/perm_mode", ""));
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/service_tier"))
  {
    pstIn->stBindPatch.u32Mask |= BF_BIND_MASK_SERVICE_TIER;
    bf_str_copy(pstIn->stBindPatch.acServiceTier, sizeof(pstIn->stBindPatch.acServiceTier),
                dm_json_str(pstRoot, "/service_tier", ""));
  }
  return DM_OK;
}

static int bf__rpc_chat_slash_list(dm_in const dm_json_val_t *pstRoot,
                                   dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_slash_cmd_st astCmds[BF_CHAT_SLASH_CMD_MAX];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  bf_jbuf_st stB;
  int iRc = bf_chat_slash_list(
      dm_json_int(pstRoot, "/proj_id", 0), dm_json_int(pstRoot, "/conv_id", 0),
      dm_json_int(pstRoot, "/bot_id", 0), astCmds, BF_CHAT_SLASH_CMD_MAX, &u32Cnt);
  if (DM_OK != iRc)
  {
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
    bf__jbuf_kv_i64(&stB, DM_FALSE, "layer", (int64)astCmds[u32I].eLayer);
    bf__jbuf_kv_str(&stB, DM_TRUE, "name", astCmds[u32I].acName);
    bf__jbuf_kv_str(&stB, DM_TRUE, "description", astCmds[u32I].acDesc);
    bf__jbuf_kv_str(&stB, DM_TRUE, "arg_hint", astCmds[u32I].acArgHint);
    bf__jbuf_kv_str(&stB, DM_TRUE, "source", astCmds[u32I].acSource);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "]}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

static int bf__rpc_parse_bot_create_vault(dm_in const dm_json_val_t *pstRoot,
                                          dm_out uint32 *pu32MaskOut)
{
  uint32 u32Mask = BF_VAULT_FILL_NONE;

  if (DM_TRUE == bf__json_has_int(pstRoot, "/vault_fill_mask"))
  {
    int64 i64Mask = dm_json_int(pstRoot, "/vault_fill_mask", -1);
    if ((i64Mask < 0) || (i64Mask > (int64)BF_VAULT_FILL_ALL))
    {
      return DM_INVALID;
    }
    *pu32MaskOut = (uint32)i64Mask;
    return DM_OK;
  }
  if (DM_TRUE == bf__json_has_key(pstRoot, "/vault_fill_mask"))
  {
    return DM_INVALID;
  }
  if (DM_TRUE == dm_json_bool(pstRoot, "/vault_fill_term", DM_FALSE))
  {
    u32Mask |= BF_VAULT_FILL_TERM;
  }
  if (DM_TRUE == dm_json_bool(pstRoot, "/vault_fill_browser", DM_FALSE))
  {
    u32Mask |= BF_VAULT_FILL_BROWSER;
  }
  *pu32MaskOut = u32Mask;
  return DM_OK;
}

static int bf__rpc_chat_org_bot(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                                dm_in const dm_json_val_t *pstRoot,
                                dm_io bf__rpc_async_wrap_st *pstW)
{
  int iRc = DM_LINK_ERR_NOT_FOUND;
  switch (u32LinkID)
  {
  case BF_RPC_CHAT_BOT_LIST:
    iRc = bf_chat_bot_list(dm_json_int(pstRoot, "/proj_id", 0),
                           dm_json_bool(pstRoot, "/include_hidden", DM_FALSE), bf__chat_on_bot_list,
                           pstW);
    break;
  case BF_RPC_CHAT_BOT_CREATE:
  {
    bf_chat_bot_create_in_st stIn;
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
    stIn.pcName = dm_json_str(pstRoot, "/name", "");
    stIn.pcRole = dm_json_str(pstRoot, "/role", dm_json_str(pstRoot, "/role_name", NULL));
    stIn.i64RoleID = dm_json_int(pstRoot, "/role_id", 0);
    stIn.i64GroupID = dm_json_int(pstRoot, "/group_id", 0);
    stIn.pcVendor = dm_json_str(pstRoot, "/vendor", "agy");
    stIn.pcModel = dm_json_str(pstRoot, "/model", NULL);
    stIn.pcEffort = dm_json_str(pstRoot, "/effort", NULL);
    stIn.pcPermMode = dm_json_str(pstRoot, "/perm_mode", NULL);
    stIn.pcServiceTier = dm_json_str(pstRoot, "/service_tier", NULL);
    stIn.pcAvatarJson = dm_json_str(pstRoot, "/avatar_json", NULL);
    stIn.bPinned = dm_json_bool(pstRoot, "/pinned", DM_FALSE);
    stIn.bHandoffSummary = dm_json_bool(pstRoot, "/handoff_summary", DM_TRUE);
    stIn.pcExecDeviceID = dm_json_str(pstRoot, "/exec_device_id", g_stLocalRpc.acLocalDeviceID);
    stIn.i64ForkFromBotID = dm_json_int(pstRoot, "/fork_from_bot_id", 0);
    stIn.pcOrgRole = dm_json_str(pstRoot, "/org_role", NULL);
    iRc = bf__rpc_parse_bot_create_vault(pstRoot, &stIn.u32VaultFillMask);
    if (DM_OK == iRc)
    {
      iRc = bf_chat_bot_create(&stIn, bf__chat_on_bot_create, pstW);
    }
    break;
  }
  case BF_RPC_CHAT_BOT_UPDATE:
  {
    bf_chat_bot_update_in_st stIn;
    iRc = bf__rpc_parse_bot_update(u32Role, pstRoot, &stIn);
    if (DM_OK == iRc)
      iRc = bf_chat_bot_update(&stIn, bf__chat_on_bot_get, pstW);
    break;
  }
  case BF_RPC_CHAT_BOT_DELETE:
    iRc = bf_chat_bot_delete(dm_json_int(pstRoot, "/id", dm_json_int(pstRoot, "/bot_id", 0)),
                             bf__biz_on_rc, pstW);
    break;
  case BF_RPC_CHAT_BOT_BIND_DEVICE:
  {
    bf_bot_bind_patch_st stP;
    const char *pcUid = dm_json_str(pstRoot, "/bot_uid", "");
    memset(&stP, 0, sizeof(stP));
    stP.i64BotID = dm_json_int(pstRoot, "/bot_id", dm_json_int(pstRoot, "/id", 0));
    if (('\0' != pcUid[0]) && ((stP.i64BotID <= 0) || (0u != (u32Role & DM_ROLE_PEER))))
      stP.i64BotID = bf_chat_bot_find_id_by_uid_cached(pcUid);
    else if (0u != (u32Role & DM_ROLE_PEER))
      stP.i64BotID = 0;
    if (stP.i64BotID <= 0)
    {
      iRc = DM_NOT_FOUND;
      break;
    }
    bf_str_copy(stP.acDeviceID, sizeof(stP.acDeviceID),
                dm_json_str(pstRoot, "/device_id", g_stLocalRpc.acLocalDeviceID));
    if (DM_TRUE == bf__json_has_str(pstRoot, "/vendor"))
    {
      stP.u32Mask |= BF_BIND_MASK_VENDOR;
      bf_str_copy(stP.acVendor, sizeof(stP.acVendor), dm_json_str(pstRoot, "/vendor", ""));
    }
    if (DM_TRUE == bf__json_has_str(pstRoot, "/model"))
    {
      stP.u32Mask |= BF_BIND_MASK_MODEL;
      bf_str_copy(stP.acModel, sizeof(stP.acModel), dm_json_str(pstRoot, "/model", ""));
    }
    if (DM_TRUE == bf__json_has_str(pstRoot, "/perm_mode"))
    {
      stP.u32Mask |= BF_BIND_MASK_PERM_MODE;
      bf_str_copy(stP.acPermMode, sizeof(stP.acPermMode), dm_json_str(pstRoot, "/perm_mode", ""));
    }
    iRc = bf_chat_bot_bind_device(&stP, bf__biz_on_rc, pstW);
    break;
  }
  case BF_RPC_CHAT_GROUP_LIST:
    iRc = bf_chat_group_list(dm_json_int(pstRoot, "/proj_id", 0), bf__chat_on_group_list, pstW);
    break;
  case BF_RPC_CHAT_GROUP_UPSERT:
  {
    bf_chat_group_st stG;
    memset(&stG, 0, sizeof(stG));
    stG.i64ID = dm_json_int(pstRoot, "/id", 0);
    stG.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
    bf_str_copy(stG.acName, sizeof(stG.acName), dm_json_str(pstRoot, "/name", ""));
    iRc = bf_chat_group_upsert(&stG, bf__chat_on_id, pstW);
    break;
  }
  case BF_RPC_CHAT_GROUP_DELETE:
    iRc = bf_chat_group_delete(dm_json_int(pstRoot, "/id", 0), bf__biz_on_rc, pstW);
    break;
  default:
    break;
  }
  return iRc;
}

static int bf__rpc_chat_conv(dm_in uint32 u32LinkID, dm_in const dm_json_val_t *pstRoot,
                             dm_io bf__rpc_async_wrap_st *pstW)
{
  int iRc = DM_LINK_ERR_NOT_FOUND;
  switch (u32LinkID)
  {
  case BF_RPC_CHAT_CONV_LIST:
    iRc = bf_chat_conv_list(dm_json_int(pstRoot, "/proj_id", 0),
                            dm_json_bool(pstRoot, "/include_dissolved", DM_FALSE),
                            bf__chat_on_conv_list, pstW);
    break;
  case BF_RPC_CHAT_CONV_CREATE:
  {
    bf_chat_conv_create_in_st stIn;
    int64 ai64Bots[BF_CHAT_CONV_MEMBER_MAX];
    uint32 u32Cnt = 0u;
    uint32 u32I = 0u;
    const char *pcArrKey = "bots";
    char acPtr[40];
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
    stIn.pcKind = dm_json_str(pstRoot, "/kind", "named_group");
    stIn.pcTitle = dm_json_str(pstRoot, "/title", "");
    if ((DM_FALSE == bf__json_has_int(pstRoot, "/bots/0")) &&
        (DM_TRUE == bf__json_has_int(pstRoot, "/member_bot_ids/0")))
    {
      pcArrKey = "member_bot_ids";
    }
    for (u32I = 0u; u32I < BF_CHAT_CONV_MEMBER_MAX; u32I++)
    {
      int64 i64Bid = 0;
      int iN = snprintf(acPtr, sizeof(acPtr), "/%s/%u", pcArrKey, (unsigned)u32I);
      if ((iN <= 0) || ((size_t)iN >= sizeof(acPtr)))
      {
        break;
      }
      i64Bid = dm_json_int(pstRoot, acPtr, 0);
      if (i64Bid <= 0)
      {
        break;
      }
      ai64Bots[u32Cnt++] = i64Bid;
    }
    stIn.pi64MemberBotIDs = ai64Bots;
    stIn.u32MemberCount = u32Cnt;
    iRc = bf_chat_conv_create(&stIn, bf__chat_on_id, pstW);
    break;
  }
  case BF_RPC_CHAT_CONV_UPDATE:
  {
    bf_chat_conv_update_in_st stIn;
    int64 ai64Bots[BF_CHAT_CONV_MEMBER_MAX];
    uint32 u32Cnt = 0u;
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64ConvID = dm_json_int(pstRoot, "/id", dm_json_int(pstRoot, "/conv_id", 0));
    if (DM_TRUE == bf__json_has_str(pstRoot, "/title"))
    {
      stIn.u32Mask |= BF_CONV_UPD_TITLE;
      stIn.pcTitle = dm_json_str(pstRoot, "/title", "");
    }
    if (DM_TRUE == bf__json_has_bool(pstRoot, "/pinned"))
    {
      stIn.u32Mask |= BF_CONV_UPD_PINNED;
      stIn.bPinned = dm_json_bool(pstRoot, "/pinned", DM_FALSE);
    }
    if (DM_TRUE == bf__json_has_int(pstRoot, "/mark_read_seq"))
    {
      stIn.u32Mask |= BF_CONV_UPD_MARK_READ;
      stIn.i64MarkReadSeq = dm_json_int(pstRoot, "/mark_read_seq", 0);
    }
    if ((DM_TRUE == bf__json_has_int(pstRoot, "/bots/0")) ||
        (DM_TRUE == bf__json_has_int(pstRoot, "/member_bot_ids/0")))
    {
      const char *pcArrKey =
          (DM_TRUE == bf__json_has_int(pstRoot, "/bots/0")) ? "bots" : "member_bot_ids";
      uint32 u32I = 0u;
      char acPtr[40];
      for (u32I = 0u; u32I < BF_CHAT_CONV_MEMBER_MAX; u32I++)
      {
        int64 i64Bid = 0;
        int iN = snprintf(acPtr, sizeof(acPtr), "/%s/%u", pcArrKey, (unsigned)u32I);
        if ((iN <= 0) || ((size_t)iN >= sizeof(acPtr)))
        {
          break;
        }
        i64Bid = dm_json_int(pstRoot, acPtr, 0);
        if (i64Bid <= 0)
        {
          break;
        }
        ai64Bots[u32Cnt++] = i64Bid;
      }
      stIn.u32Mask |= BF_CONV_UPD_MEMBERS;
      stIn.pi64MemberBotIDs = ai64Bots;
      stIn.u32MemberCount = u32Cnt;
    }
    iRc = bf_chat_conv_update(&stIn, bf__biz_on_rc, pstW);
    break;
  }
  case BF_RPC_CHAT_CONV_DISSOLVE:
    iRc = bf_chat_conv_dissolve(dm_json_int(pstRoot, "/id", dm_json_int(pstRoot, "/conv_id", 0)),
                                bf__biz_on_rc, pstW);
    break;
  default:
    break;
  }
  return iRc;
}

static int bf__rpc_chat_msg_sess(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                                 dm_in const dm_json_val_t *pstRoot,
                                 dm_io bf__rpc_async_wrap_st *pstW)
{
  int iRc = DM_LINK_ERR_NOT_FOUND;
  switch (u32LinkID)
  {
  case BF_RPC_CHAT_MSG_SEND:
  {
    bf_chat_msg_send_in_st stIn;
    int64 i64IdxConv = 0;
    int64 i64IdxBot = 0;
    iRc = bf__rpc_proxy_chat_parse_send_in(u32Role, pstRoot, &stIn, &i64IdxConv, &i64IdxBot);
    if (DM_OK != iRc)
    {
      break;
    }
    bf__rpc_index_msg_attachments(i64IdxConv, i64IdxBot, stIn.pcAttachmentsJson);
    iRc = bf_chat_msg_send(&stIn, bf__chat_on_msg_send, pstW);
    break;
  }
  case BF_RPC_CHAT_MSG_HISTORY:
    if (dm_json_int(pstRoot, "/before_seq", 0) > 0)
      iRc = bf_chat_msg_history(
          dm_json_int(pstRoot, "/conv_id", 0), dm_json_int(pstRoot, "/before_seq", 0),
          (uint32)dm_json_u64(pstRoot, "/limit", 50u), bf__chat_on_msg_list, pstW);
    else
      iRc = bf_chat_msg_history_ex(dm_json_int(pstRoot, "/conv_id", 0), 0,
                                   (uint32)dm_json_u64(pstRoot, "/limit", 50u),
                                   bf__chat_on_msg_history_ex, pstW);
    break;
  case BF_RPC_CHAT_MSG_SEARCH:
    iRc = bf_chat_msg_search(
        dm_json_int(pstRoot, "/proj_id", 0), dm_json_int(pstRoot, "/conv_id", 0),
        dm_json_str(pstRoot, "/query", ""), (uint32)dm_json_u64(pstRoot, "/limit", 20u),
        (uint32)dm_json_u64(pstRoot, "/offset", 0u), bf__chat_on_search, pstW);
    break;
  case BF_RPC_CHAT_MSG_CONTINUE:
  {
    int64 i64Cid = 0;
    int64 i64Bid = 0;
    int64 i64TargetStartedMs = 0;
    const char *pcTargetTurnUid = NULL;
    iRc = bf__rpc_proxy_chat_resolve_continue(u32Role, pstRoot, &i64Cid, &i64Bid, &pcTargetTurnUid);
    if (DM_OK != iRc)
      break;
    if ((0u != (u32Role & DM_ROLE_PEER)) && (NULL != pcTargetTurnUid) &&
        ('\0' != pcTargetTurnUid[0]))
      i64TargetStartedMs = dm_json_int(pstRoot, "/target_turn_started_ms", 0);
    if (i64TargetStartedMs > 0)
      iRc = bf_chat_msg_continue_with_ts(i64Cid, i64Bid, pcTargetTurnUid, i64TargetStartedMs,
                                         bf__chat_on_dispatch, pstW);
    else if ((NULL != pcTargetTurnUid) && ('\0' != pcTargetTurnUid[0]))
      iRc = bf_chat_msg_continue_ex(i64Cid, i64Bid, pcTargetTurnUid, bf__chat_on_dispatch, pstW);
    else
      iRc = bf_chat_msg_continue(i64Cid, i64Bid, bf__chat_on_dispatch, pstW);
    break;
  }
  case BF_RPC_CHAT_MEM_GET:
    iRc = bf_chat_mem_get(dm_json_str(pstRoot, "/scope", "global"),
                          dm_json_int(pstRoot, "/bot_id", 0), bf__chat_on_mem, pstW);
    break;
  case BF_RPC_CHAT_MEM_SET:
  {
    const char *pcC = dm_json_str(pstRoot, "/content", "");
    iRc = bf_chat_mem_set(dm_json_str(pstRoot, "/scope", "global"),
                          dm_json_int(pstRoot, "/bot_id", 0), pcC, strlen(pcC), DM_FALSE,
                          dm_json_int(pstRoot, "/proj_id", 0), 0, bf__chat_on_mem, pstW);
    break;
  }
  case BF_RPC_CHAT_SESSION_LIST:
    iRc = bf_chat_session_list(dm_json_int(pstRoot, "/bot_id", 0), bf__chat_on_sess_list, pstW);
    break;
  case BF_RPC_CHAT_SESSION_REBIND:
    iRc = bf_chat_session_rebind(dm_json_int(pstRoot, "/bot_id", 0),
                                 dm_json_int(pstRoot, "/conv_id", 0),
                                 dm_json_str(pstRoot, "/native_sess_id", ""), bf__biz_on_rc, pstW);
    break;
  case BF_RPC_CHAT_SESSION_NEW:
  {
    const char *pcAct = dm_json_str(pstRoot, "/client_msg_id", NULL);
    if ((NULL == pcAct) || ('\0' == pcAct[0]))
      pcAct = dm_json_str(pstRoot, "/action_id", NULL);
    if ((NULL != pcAct) && ('\0' != pcAct[0]))
      iRc = bf_chat_session_new_ex(
          dm_json_int(pstRoot, "/bot_id", 0), dm_json_int(pstRoot, "/conv_id", 0),
          dm_json_bool(pstRoot, "/write_handoff", DM_FALSE), pcAct, bf__biz_on_rc, pstW);
    else
      iRc = bf_chat_session_new(
          dm_json_int(pstRoot, "/bot_id", 0), dm_json_int(pstRoot, "/conv_id", 0),
          dm_json_bool(pstRoot, "/write_handoff", DM_FALSE), bf__biz_on_rc, pstW);
    break;
  }
  case BF_RPC_CHAT_MSG_WITHDRAW:
    iRc = bf_chat_msg_withdraw(dm_json_int(pstRoot, "/conv_id", 0),
                               dm_json_int(pstRoot, "/msg_id", 0), bf__chat_on_withdraw, pstW);
    break;
  case BF_RPC_CHAT_MSG_PROMOTE:
    iRc =
        bf_chat_msg_promote(dm_json_int(pstRoot, "/conv_id", 0), dm_json_int(pstRoot, "/msg_id", 0),
                            dm_json_str(pstRoot, "/conv_uid", ""),
                            dm_json_str(pstRoot, "/msg_uid", ""), bf__chat_on_promote, pstW);
    break;
  case BF_RPC_CHAT_SLASH_EXEC:
  {
    const char *pcAct = dm_json_str(pstRoot, "/client_msg_id", NULL);
    if ((NULL == pcAct) || ('\0' == pcAct[0]))
      pcAct = dm_json_str(pstRoot, "/action_id", NULL);
    if ((NULL != pcAct) && ('\0' != pcAct[0]))
      iRc = bf_chat_slash_exec_ex(
          dm_json_int(pstRoot, "/proj_id", 0), dm_json_int(pstRoot, "/conv_id", 0),
          dm_json_int(pstRoot, "/bot_id", 0), dm_json_str(pstRoot, "/cmd", ""),
          dm_json_str(pstRoot, "/args", ""), pcAct, bf__chat_on_slash_exec, pstW);
    else
      iRc = bf_chat_slash_exec(dm_json_int(pstRoot, "/proj_id", 0),
                               dm_json_int(pstRoot, "/conv_id", 0),
                               dm_json_int(pstRoot, "/bot_id", 0), dm_json_str(pstRoot, "/cmd", ""),
                               dm_json_str(pstRoot, "/args", ""), bf__chat_on_slash_exec, pstW);
    break;
  }
  default:
    break;
  }
  return iRc;
}

static int bf__rpc_handle_chat(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                               dm_in const char *pcReqJson, dm_in size_t uReqLen,
                               dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                               dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = NULL;
  int iRc = DM_OK;

  if (BF_RPC_CHAT_SLASH_LIST == u32LinkID)
    return bf__rpc_chat_slash_list(pstRoot, pfDone, pvUser);
  if ((BF_RPC_CHAT_ROLE_LIST == u32LinkID) || (BF_RPC_CHAT_ROLE_UPSERT == u32LinkID))
    return bf__rpc_dispatch_bootstrap(u32Role, 0u, u32LinkID, pcReqJson, uReqLen, pfDone, pvUser);
  if (BF_RPC_CHAT_SNAPSHOT == u32LinkID)
    return bf__rpc_dispatch_chat_snapshot(pstRoot, pfDone, pvUser);
  if ((BF_RPC_CHAT_MSG_SEND == u32LinkID) &&
      (DM_TRUE ==
       bf__rpc_try_proxy_chat_msg_send(u32Role, pcReqJson, uReqLen, pstRoot, pfDone, pvUser, &iRc)))
    return iRc;
  if ((BF_RPC_CHAT_MSG_CONTINUE == u32LinkID) &&
      (DM_TRUE ==
       bf__rpc_try_proxy_chat_continue(u32Role, pcReqJson, uReqLen, pstRoot, pfDone, pvUser, &iRc)))
    return iRc;
  if ((BF_RPC_CHAT_MSG_PROMOTE == u32LinkID) &&
      (DM_TRUE ==
       bf__rpc_try_proxy_chat_promote(u32Role, pcReqJson, uReqLen, pstRoot, pfDone, pvUser, &iRc)))
    return iRc;
  if (((BF_RPC_CHAT_BOT_UPDATE == u32LinkID) || (BF_RPC_CHAT_BOT_BIND_DEVICE == u32LinkID)) &&
      (DM_TRUE == bf__rpc_try_proxy_chat_bot_write(u32Role, u32LinkID, pcReqJson, uReqLen, pstRoot,
                                                   pfDone, pvUser, &iRc)))
    return iRc;

  pstW = bf__biz_alloc_wrap(pfDone, pvUser);
  if (NULL == pstW)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }

  if (BF_RPC_CHAT_BOT_TIMELINE_LIST == u32LinkID)
    iRc = bf_chat_bot_timeline_list_from_json(pcReqJson, uReqLen, bf__chat_on_raw_json, pstW);
  else
  {
    iRc = bf__rpc_chat_org_bot(u32Role, u32LinkID, pstRoot, pstW);
    if (DM_LINK_ERR_NOT_FOUND == iRc)
      iRc = bf__rpc_chat_conv(u32LinkID, pstRoot, pstW);
    if (DM_LINK_ERR_NOT_FOUND == iRc)
      iRc = bf__rpc_chat_msg_sess(u32Role, u32LinkID, pstRoot, pstW);
  }
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
  }
  return iRc;
}

int bf__rpc_dispatch_biz(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                         dm_in const char *pcReqJson, dm_in size_t uReqLen,
                         dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = bf__rpc_parse_json(pcReqJson, uReqLen, &iErr);
  const dm_json_val_t *pstRoot = NULL;
  int iRc = DM_OK;

  (void)u8Flags;
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid json");
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  if ((BF_RPC_DEV_WORKSPACE_GET == u32LinkID) || (BF_RPC_DEV_WORKSPACE_SET == u32LinkID) ||
      (BF_RPC_DEV_BOT_WORK_DIR_GET == u32LinkID) || (BF_RPC_DEV_BOT_WORK_DIR_SET == u32LinkID))
  {
    iRc = bf__rpc_handle_dev_workspace_rpc(u32LinkID, pcReqJson, uReqLen, pstRoot, pfDone, pvUser);
  }
  else if (((u32LinkID >= BF_RPC_CHAT_PROJ_LIST) && (u32LinkID <= BF_RPC_CHAT_PROJ_DEEP_COPY)) ||
           (BF_RPC_CHAT_IMPORT == u32LinkID) || (BF_RPC_CHAT_EXPORT == u32LinkID) ||
           (BF_RPC_CHAT_BOT_EXTRA_DIRS_SET == u32LinkID))
  {
    iRc = bf__rpc_handle_workspace(u32Role, u32LinkID, pcReqJson, uReqLen, pstRoot, pfDone, pvUser);
  }
  else if ((u32LinkID >= BF_RPC_TASK_LIST) && (u32LinkID <= BF_RPC_TASK_CANCEL))
  {
    iRc = bf__rpc_dispatch_task(u32LinkID, pcReqJson, uReqLen, pstRoot, pfDone, pvUser);
  }
  else
  {
    iRc = bf__rpc_handle_chat(u32Role, u32LinkID, pcReqJson, uReqLen, pstRoot, pfDone, pvUser);
  }

  dm_json_doc_free(pstDoc);
  return iRc;
}
