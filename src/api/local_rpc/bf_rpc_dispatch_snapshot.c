/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_snapshot.c
 * @brief   L4 Local RPC 工作区项目序列化辅助与全量聊天快照（chat.snapshot）分发器。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.snap"

#include "bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_svc_push.h"

#include <string.h>

typedef struct bf__chat_snap_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
  int64 i64FilterProjID;
  bf_jbuf_st stProjects;
  bf_jbuf_st stRoles;
  bf_jbuf_st stGroups;
  bf_jbuf_st stBots;
  uint32 u32RoleCount;
  uint32 u32GroupCount;
  uint32 u32BotCount;
  uint32 u32PendingOps;
} bf__chat_snap_ctx_st;

void bf__rpc_parse_proj_update(dm_in const dm_json_val_t *pstRoot,
                               dm_out bf_ws_proj_update_req_st *pstReq)
{
  memset(pstReq, 0, sizeof(*pstReq));
  pstReq->i64ID = dm_json_int(pstRoot, "/id", 0);
  if (DM_TRUE == bf__json_has_str(pstRoot, "/name"))
  {
    pstReq->u32Mask |= BF_PROJ_PATCH_NAME;
    pstReq->pcName = dm_json_str(pstRoot, "/name", "");
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/stage"))
  {
    pstReq->u32Mask |= BF_PROJ_PATCH_STAGE;
    pstReq->pcStage = dm_json_str(pstRoot, "/stage", "");
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/desc"))
  {
    pstReq->u32Mask |= BF_PROJ_PATCH_DESC;
    pstReq->pcDesc = dm_json_str(pstRoot, "/desc", "");
  }
  else if (DM_TRUE == bf__json_has_str(pstRoot, "/description"))
  {
    pstReq->u32Mask |= BF_PROJ_PATCH_DESC;
    pstReq->pcDesc = dm_json_str(pstRoot, "/description", "");
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/stages_json"))
  {
    pstReq->u32Mask |= BF_PROJ_PATCH_STAGES_JSON;
    pstReq->pcStagesJson = dm_json_str(pstRoot, "/stages_json", "[]");
  }
  if (DM_TRUE == bf__json_has_int(pstRoot, "/manager_bot_id"))
  {
    pstReq->u32Mask |= BF_PROJ_PATCH_MANAGER_BOT;
    pstReq->i64ManagerBotID = dm_json_int(pstRoot, "/manager_bot_id", 0);
  }
  if (DM_TRUE == bf__json_has_bool(pstRoot, "/ext_director"))
  {
    pstReq->u32Mask |= BF_PROJ_PATCH_EXT_DIRECTOR;
    pstReq->bExtDirector = dm_json_bool(pstRoot, "/ext_director", DM_FALSE);
  }
  else if (DM_TRUE == bf__json_has_bool(pstRoot, "/external_director"))
  {
    pstReq->u32Mask |= BF_PROJ_PATCH_EXT_DIRECTOR;
    pstReq->bExtDirector = dm_json_bool(pstRoot, "/external_director", DM_FALSE);
  }
  if (DM_TRUE == bf__json_has_int(pstRoot, "/sort_order"))
  {
    pstReq->u32Mask |= BF_PROJ_PATCH_SORT_ORDER;
    pstReq->i32SortOrder = (int32)dm_json_int(pstRoot, "/sort_order", 0);
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/work_dir"))
  {
    pstReq->u32Mask |= BF_PROJ_PATCH_WORK_DIR;
    pstReq->pcWorkDir = dm_json_str(pstRoot, "/work_dir", "");
    pstReq->pcDeviceID = dm_json_str(pstRoot, "/device_id", g_stLocalRpc.acLocalDeviceID);
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/home_modules_json"))
  {
    pstReq->u32Mask |= BF_PROJ_PATCH_HOME_MODULES;
    pstReq->pcHomeModulesJson = dm_json_str(pstRoot, "/home_modules_json", "");
  }
}

void bf__ws_append_proj(dm_io bf_jbuf_st *pstB, dm_in const bf_proj_st *pstP,
                        dm_in bool_t bIncludeRawStages)
{
  const char *pcStages = ('\0' != pstP->acStagesJson[0]) ? pstP->acStagesJson : "[]";
  const char *pcHome =
      ('\0' != pstP->acHomeModulesJson[0]) ? pstP->acHomeModulesJson : BF_WS_DEFAULT_HOME_MODULES;

  bf__jbuf_append(pstB, "{");
  bf__jbuf_kv_i64(pstB, DM_FALSE, "id", pstP->i64ID);
  bf__jbuf_kv_str(pstB, DM_TRUE, "proj_uid", pstP->acProjUID);
  bf__jbuf_kv_str(pstB, DM_TRUE, "name", pstP->acName);
  bf__jbuf_kv_str(pstB, DM_TRUE, "stage", pstP->acStage);
  bf__jbuf_kv_str(pstB, DM_TRUE, "desc", pstP->acDesc);
  bf__jbuf_kv_str(pstB, DM_TRUE, "description", pstP->acDesc);
  bf__jbuf_kv_str(pstB, DM_TRUE, "stages_json", pcStages);
  bf__jbuf_kv_str(pstB, DM_TRUE, "home_modules_json", pcHome);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "manager_bot_id", pstP->i64ManagerBotID);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "ext_director", pstP->bExtDirector);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "archived", pstP->bArchived);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "sort_order", (int64)pstP->i32SortOrder);
  bf__jbuf_kv_str(pstB, DM_TRUE, "local_work_dir", pstP->acLocalWorkDir);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "path_exists", pstP->bPathExists);
  if (DM_TRUE == bIncludeRawStages)
  {
    bf__jbuf_kv_raw(pstB, DM_TRUE, "stages", pcStages);
  }
  bf__jbuf_append(pstB, "}");
}

static void bf__snap_append_presences(dm_io bf_jbuf_st *pstOut)
{
  bf_push_presence_st *pastPres = (bf_push_presence_st *)dm_calloc_tag(
      BF_PUSH_BOT_MAX, sizeof(bf_push_presence_st), BF_RPC_MEM_TAG);
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  bf__jbuf_append(pstOut, ",\"presences\":[");
  if (NULL != pastPres)
  {
    u32Cnt = push_presence_list_all(pastPres, BF_PUSH_BOT_MAX);
    uint32 u32Emitted = 0u;
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      const bf_push_presence_st *pstP = &pastPres[u32I];
      if ((BF_BOT_ST_IDLE == pstP->eState) && ('\0' == pstP->acBotUID[0]))
      {
        continue;
      }
      if (u32Emitted > 0u)
      {
        bf__jbuf_append_n(pstOut, ",", 1u);
      }
      u32Emitted++;
      bf__jbuf_append(pstOut, "{");
      bf__jbuf_kv_i64(pstOut, DM_FALSE, "bot_id", pstP->i64BotID);
      bf__jbuf_kv_str(pstOut, DM_TRUE, "bot_uid", pstP->acBotUID);
      bf__jbuf_kv_i64(pstOut, DM_TRUE, "state", (int64)pstP->eState);
      bf__jbuf_kv_str(pstOut, DM_TRUE, "state_name", push_presence_state_name(pstP->eState));
      bf__jbuf_kv_u64(pstOut, DM_TRUE, "boot_epoch",
                      (0u != pstP->u64BootEpoch) ? pstP->u64BootEpoch : push_get_boot_epoch());
      bf__jbuf_kv_u64(pstOut, DM_TRUE, "presence_seq", pstP->u64PresenceSeq);
      bf__jbuf_kv_i64(pstOut, DM_TRUE, "turn_id", pstP->i64ActiveTurnID);
      bf__jbuf_kv_str(pstOut, DM_TRUE, "turn_uid", pstP->acActiveTurnUID);
      bf__jbuf_kv_i64(pstOut, DM_TRUE, "conv_id", pstP->i64ActiveConvID);
      bf__jbuf_kv_str(pstOut, DM_TRUE, "conv_uid", pstP->acActiveConvUID);
      bf__jbuf_kv_str(pstOut, DM_TRUE, "exec_device_id", pstP->acExecDeviceID);
      bf__jbuf_kv_bool(pstOut, DM_TRUE, "can_stop", pstP->bCanStop);
      bf__jbuf_kv_str(pstOut, DM_TRUE, "wait_kind", pstP->acWaitKind);
      bf__jbuf_kv_str(pstOut, DM_TRUE, "wait_ref_id", pstP->acWaitRefID);
      bf__jbuf_kv_str(pstOut, DM_TRUE, "error_summary", pstP->acErrorSummary);
      if (pstP->i64TurnStartedMs > 0)
      {
        bf__jbuf_kv_i64(pstOut, DM_TRUE, "turn_started_ms", pstP->i64TurnStartedMs);
      }
      if (pstP->i64LastCompletedAtMs > 0)
      {
        bf__jbuf_kv_i64(pstOut, DM_TRUE, "last_completed_at_ms", pstP->i64LastCompletedAtMs);
      }
      bf__jbuf_append(pstOut, "}");
    }
    dm_free_tag(pastPres);
  }
  bf__jbuf_append(pstOut, "]");
}

static void bf__snap_emit_final(dm_io bf__chat_snap_ctx_st *pstS, dm_in const char *pcStreamsArr,
                                dm_in size_t uStreamsLen)
{
  bf_jbuf_st stOut;
  bf__jbuf_init(&stOut, pstS->stProjects.uLen + pstS->stRoles.uLen + pstS->stGroups.uLen +
                            pstS->stBots.uLen + uStreamsLen + 512u);
  bf__jbuf_append(&stOut, "{");
  bf__jbuf_kv_bool(&stOut, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stOut, DM_TRUE, "boot_id", g_stLocalRpc.acBootID);
  bf__jbuf_kv_u64(&stOut, DM_TRUE, "push_seq", g_stLocalRpc.u64WsPushSeq);
  bf__jbuf_kv_i64(&stOut, DM_TRUE, "server_now_ms", bf_now_utc_ms());
  bf__jbuf_append(&stOut, ",\"projects\":[");
  if ((NULL != pstS->stProjects.pcBuf) && (pstS->stProjects.uLen > 0u))
  {
    bf__jbuf_append_n(&stOut, pstS->stProjects.pcBuf, pstS->stProjects.uLen);
  }
  bf__jbuf_append(&stOut, "],\"roles\":[");
  if ((NULL != pstS->stRoles.pcBuf) && (pstS->stRoles.uLen > 0u))
  {
    bf__jbuf_append_n(&stOut, pstS->stRoles.pcBuf, pstS->stRoles.uLen);
  }
  bf__jbuf_append(&stOut, "],\"groups\":[");
  if ((NULL != pstS->stGroups.pcBuf) && (pstS->stGroups.uLen > 0u))
  {
    bf__jbuf_append_n(&stOut, pstS->stGroups.pcBuf, pstS->stGroups.uLen);
  }
  bf__jbuf_append(&stOut, "],\"bots\":[");
  if ((NULL != pstS->stBots.pcBuf) && (pstS->stBots.uLen > 0u))
  {
    bf__jbuf_append_n(&stOut, pstS->stBots.pcBuf, pstS->stBots.uLen);
  }
  bf__jbuf_append(&stOut, "]");
  bf__snap_append_presences(&stOut);
  bf__jbuf_append(&stOut, ",\"active_streams\":");
  if ((NULL != pcStreamsArr) && (uStreamsLen > 0u) && ('[' == pcStreamsArr[0]))
  {
    bf__jbuf_append_n(&stOut, pcStreamsArr, uStreamsLen);
  }
  else
  {
    bf__jbuf_append(&stOut, "[]");
  }
  bf__jbuf_append(&stOut, "}");
  bf__rpc_emit_jbuf(pstS->pfDone, pstS->pvUser, DM_OK, &stOut);
  bf__jbuf_fini(&pstS->stProjects);
  bf__jbuf_fini(&pstS->stRoles);
  bf__jbuf_fini(&pstS->stGroups);
  bf__jbuf_fini(&pstS->stBots);
  dm_free_tag(pstS);
}

static void bf__snap_on_streams_done(dm_in const char *pcArrJson, dm_in size_t uArrLen,
                                     dm_io void *pvUser)
{
  bf__chat_snap_ctx_st *pstS = (bf__chat_snap_ctx_st *)pvUser;
  if (NULL == pstS)
  {
    return;
  }
  bf__snap_emit_final(pstS, pcArrJson, uArrLen);
}

static void bf__snap_finish(dm_io bf__chat_snap_ctx_st *pstS)
{
  char *pcLocal = NULL;
  size_t uLocalLen = 0u;
  int iRc = DM_NOT_FOUND;
  const char *pcLocalArr = NULL;
  size_t uLocalArrLen = 0u;

  if (NULL != g_stLocalRpc.stOpt.pfGetActiveStream)
  {
    iRc = g_stLocalRpc.stOpt.pfGetActiveStream(0, 0, &pcLocal, &uLocalLen,
                                               g_stLocalRpc.stOpt.pvActiveStreamUser);
  }
  if ((DM_OK == iRc) && (NULL != pcLocal) && (uLocalLen > 0u) && ('[' == pcLocal[0]))
  {
    pcLocalArr = pcLocal;
    uLocalArrLen = uLocalLen;
  }
  if (DM_TRUE ==
      bf__rpc_stream_collect_all_async(pcLocalArr, uLocalArrLen, bf__snap_on_streams_done, pstS))
  {
    if (NULL != pcLocal)
    {
      dm_free_tag(pcLocal);
    }
    return;
  }
  if (NULL != pcLocalArr)
  {
    bf_jbuf_st stEnr;
    memset(&stEnr, 0, sizeof(stEnr));
    if (DM_TRUE == bf__rpc_stream_enrich_array(pcLocalArr, uLocalArrLen, &stEnr))
    {
      bf__snap_emit_final(pstS, stEnr.pcBuf, stEnr.uLen);
      bf__jbuf_fini(&stEnr);
    }
    else
    {
      bf__snap_emit_final(pstS, pcLocalArr, uLocalArrLen);
    }
  }
  else
  {
    bf__snap_emit_final(pstS, NULL, 0u);
  }
  if (NULL != pcLocal)
  {
    dm_free_tag(pcLocal);
  }
}

static void bf__snap_on_role_list(dm_in int iRc, dm_in const bf_chat_role_st *pastRoles,
                                  dm_in uint32 u32Count, dm_io void *pvUser)
{
  bf__chat_snap_ctx_st *pstS = (bf__chat_snap_ctx_st *)pvUser;
  uint32 u32I = 0u;
  if (NULL == pstS)
  {
    return;
  }
  if ((DM_OK == iRc) && (NULL != pastRoles))
  {
    for (u32I = 0u; u32I < u32Count; u32I++)
    {
      if (pstS->u32RoleCount > 0u)
      {
        bf__jbuf_append_n(&pstS->stRoles, ",", 1u);
      }
      bf__jbuf_append(&pstS->stRoles, "{");
      bf__jbuf_kv_i64(&pstS->stRoles, DM_FALSE, "id", pastRoles[u32I].i64ID);
      bf__jbuf_kv_i64(&pstS->stRoles, DM_TRUE, "proj_id", pastRoles[u32I].i64ProjID);
      bf__jbuf_kv_str(&pstS->stRoles, DM_TRUE, "name", pastRoles[u32I].acName);
      bf__jbuf_kv_str(&pstS->stRoles, DM_TRUE, "role_prompt", pastRoles[u32I].acRolePrompt);
      bf__jbuf_append(&pstS->stRoles, "}");
      pstS->u32RoleCount++;
    }
  }
  if ((pstS->u32PendingOps > 0u) && (0u == --pstS->u32PendingOps))
  {
    bf__snap_finish(pstS);
  }
}

static void bf__snap_on_group_list(dm_in int iRc, dm_in const bf_chat_group_st *pastGroups,
                                   dm_in uint32 u32Count, dm_io void *pvUser)
{
  bf__chat_snap_ctx_st *pstS = (bf__chat_snap_ctx_st *)pvUser;
  uint32 u32I = 0u;
  if (NULL == pstS)
  {
    return;
  }
  if ((DM_OK == iRc) && (NULL != pastGroups))
  {
    for (u32I = 0u; u32I < u32Count; u32I++)
    {
      if (pstS->u32GroupCount > 0u)
      {
        bf__jbuf_append_n(&pstS->stGroups, ",", 1u);
      }
      bf__jbuf_append(&pstS->stGroups, "{");
      bf__jbuf_kv_i64(&pstS->stGroups, DM_FALSE, "id", pastGroups[u32I].i64ID);
      bf__jbuf_kv_i64(&pstS->stGroups, DM_TRUE, "proj_id", pastGroups[u32I].i64ProjID);
      bf__jbuf_kv_str(&pstS->stGroups, DM_TRUE, "group_uid", pastGroups[u32I].acGroupUID);
      bf__jbuf_kv_str(&pstS->stGroups, DM_TRUE, "name", pastGroups[u32I].acName);
      bf__jbuf_kv_i64(&pstS->stGroups, DM_TRUE, "sort_order", (int64)pastGroups[u32I].i32SortOrder);
      bf__jbuf_append(&pstS->stGroups, "}");
      pstS->u32GroupCount++;
    }
  }
  if ((pstS->u32PendingOps > 0u) && (0u == --pstS->u32PendingOps))
  {
    bf__snap_finish(pstS);
  }
}

static void bf__snap_on_bot_list(dm_in int iRc, dm_in const bf_chat_bot_st *pastBots,
                                 dm_in uint32 u32Count, dm_io void *pvUser)
{
  bf__chat_snap_ctx_st *pstS = (bf__chat_snap_ctx_st *)pvUser;
  uint32 u32I = 0u;
  if (NULL == pstS)
  {
    return;
  }
  if ((DM_OK == iRc) && (NULL != pastBots))
  {
    for (u32I = 0u; u32I < u32Count; u32I++)
    {
      if (pstS->u32BotCount > 0u)
      {
        bf__jbuf_append_n(&pstS->stBots, ",", 1u);
      }
      bf__chat_append_bot(&pstS->stBots, &pastBots[u32I]);
      pstS->u32BotCount++;
    }
  }
  if ((pstS->u32PendingOps > 0u) && (0u == --pstS->u32PendingOps))
  {
    bf__snap_finish(pstS);
  }
}

static void bf__snap_on_proj_list(dm_in int iRc, dm_in const bf_ws_proj_list_res_st *pstRes,
                                  dm_io void *pvUser)
{
  bf__chat_snap_ctx_st *pstS = (bf__chat_snap_ctx_st *)pvUser;
  int64 *pi64Pids = NULL;
  uint32 u32PidCnt = 0u;
  uint32 u32I = 0u;
  if (NULL == pstS)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstRes) || (0u == pstRes->u32Count))
  {
    bf__snap_finish(pstS);
    return;
  }
  pi64Pids = (int64 *)dm_calloc_tag(pstRes->u32Count, sizeof(int64), BF_RPC_MEM_TAG);
  if (NULL == pi64Pids)
  {
    bf__snap_finish(pstS);
    return;
  }
  for (u32I = 0u; u32I < pstRes->u32Count; u32I++)
  {
    const bf_proj_st *pstP = &pstRes->pstItems[u32I];
    if ((pstS->i64FilterProjID > 0) && (pstP->i64ID != pstS->i64FilterProjID))
    {
      continue;
    }
    if (u32PidCnt > 0u)
    {
      bf__jbuf_append_n(&pstS->stProjects, ",", 1u);
    }
    bf__ws_append_proj(&pstS->stProjects, pstP, DM_FALSE);
    pi64Pids[u32PidCnt++] = pstP->i64ID;
  }
  if (0u == u32PidCnt)
  {
    dm_free_tag(pi64Pids);
    bf__snap_finish(pstS);
    return;
  }
  pstS->u32PendingOps = u32PidCnt * 3u;
  for (u32I = 0u; u32I < u32PidCnt; u32I++)
  {
    if (DM_OK != bf_chat_role_list(pi64Pids[u32I], bf__snap_on_role_list, pstS))
    {
      pstS->u32PendingOps--;
    }
    if (DM_OK != bf_chat_group_list(pi64Pids[u32I], bf__snap_on_group_list, pstS))
    {
      pstS->u32PendingOps--;
    }
    if (DM_OK != bf_chat_bot_list(pi64Pids[u32I], DM_TRUE, bf__snap_on_bot_list, pstS))
    {
      pstS->u32PendingOps--;
    }
  }
  dm_free_tag(pi64Pids);
  if (0u == pstS->u32PendingOps)
  {
    bf__snap_finish(pstS);
  }
}

int bf__rpc_dispatch_chat_snapshot(dm_in const dm_json_val_t *pstRoot,
                                   dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf__chat_snap_ctx_st *pstS =
      (bf__chat_snap_ctx_st *)dm_calloc_tag(1u, sizeof(*pstS), BF_RPC_MEM_TAG);
  int iRc = DM_OK;
  if (NULL == pstS)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstS->pfDone = pfDone;
  pstS->pvUser = pvUser;
  pstS->i64FilterProjID = dm_json_int(pstRoot, "/proj_id", 0);
  bf__jbuf_init(&pstS->stProjects, 256u);
  bf__jbuf_init(&pstS->stRoles, 256u);
  bf__jbuf_init(&pstS->stGroups, 256u);
  bf__jbuf_init(&pstS->stBots, 256u);
  iRc = bf_ws_proj_list(dm_json_bool(pstRoot, "/include_archived", DM_FALSE),
                        g_stLocalRpc.acLocalDeviceID, bf__snap_on_proj_list, pstS);
  if (DM_OK != iRc)
  {
    bf__jbuf_fini(&pstS->stProjects);
    bf__jbuf_fini(&pstS->stRoles);
    bf__jbuf_fini(&pstS->stGroups);
    bf__jbuf_fini(&pstS->stBots);
    dm_free_tag(pstS);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  return DM_OK;
}
