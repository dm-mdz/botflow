/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_task.c
 * @brief   L4 Local RPC 任务看板、并行批次、决策与定时日程（B3）分发器。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.task"

#include "bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_dfx_log.h"
#include "svc/sync/bf_svc_sync.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

static void bf__task_on_rc(dm_in int iRc, dm_io void *pvUser)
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

static bf__rpc_async_wrap_st *bf__task_alloc_wrap(dm_in bf_api_rpc_done_cb pfDone,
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
/* B3 Task 异步回调与路由                                                      */
/* ========================================================================== */

static int bf__rpc_dup_subjson(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcKey,
                               dm_in size_t uMaxBytes, dm_in dm_json_type_et eExpect,
                               dm_out bool_t *pbPresent, dm_out char **ppcOut)
{
  const dm_json_val_t *pstV = dm_json_obj_get(pstRoot, pcKey);
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstCopy = NULL;
  char *pcRaw = NULL;
  size_t uLen = 0u;

  *pbPresent = DM_FALSE;
  *ppcOut = NULL;
  if (NULL == pstV)
    return DM_OK;
  *pbPresent = DM_TRUE;
  if (dm_json_val_type(pstV) != eExpect)
    return DM_INVALID;
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
    return DM_ALLOC;
  pstCopy = dm_json_mut_copy(pstDoc, pstV);
  if (NULL == pstCopy)
  {
    dm_json_mut_free(pstDoc);
    return DM_ALLOC;
  }
  dm_json_mut_set_root(pstDoc, pstCopy);
  pcRaw = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcRaw)
    return DM_ALLOC;
  if (uLen > uMaxBytes)
  {
    dm_json_free(pcRaw);
    return DM_RANGE;
  }
  *ppcOut = pcRaw;
  return DM_OK;
}

static void bf__task_append_handoff_json(dm_io bf_jbuf_st *pstB, dm_in const bf_task_item_st *pstT)
{
  bf__jbuf_kv_i64(pstB, DM_TRUE, "parent_task_id", pstT->i64ParentTaskID);
  bf__jbuf_kv_str(pstB, DM_TRUE, "verbatim_intent",
                  (NULL != pstT->pcVerbatimIntent) ? pstT->pcVerbatimIntent : "");
  bf__jbuf_kv_raw(pstB, DM_TRUE, "ref_files",
                  (NULL != pstT->pcRefFilesJson) ? pstT->pcRefFilesJson : "[]");
  bf__jbuf_kv_raw(pstB, DM_TRUE, "raw_metrics",
                  (NULL != pstT->pcRawMetricsJson) ? pstT->pcRawMetricsJson : "null");
  bf__jbuf_kv_raw(pstB, DM_TRUE, "blindspots",
                  (NULL != pstT->pcBlindspotsJson) ? pstT->pcBlindspotsJson : "[]");
}

static void bf__task_append_item_json(dm_io bf_jbuf_st *pstB, dm_in const bf_task_item_st *pstT,
                                      dm_in bool_t bCompact)
{
  bf__jbuf_append(pstB, "{");
  bf__jbuf_kv_i64(pstB, DM_FALSE, "id", pstT->i64ID);
  bf__jbuf_kv_str(pstB, DM_TRUE, "task_uid", pstT->acTaskUID);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "proj_id", pstT->i64ProjID);
  if ((DM_FALSE == bCompact) || (0 != pstT->i64BatchID))
    bf__jbuf_kv_i64(pstB, DM_TRUE, "batch_id", pstT->i64BatchID);
  if ((DM_FALSE == bCompact) || (0 != pstT->i64UpstreamID))
    bf__jbuf_kv_i64(pstB, DM_TRUE, "upstream_id", pstT->i64UpstreamID);
  if ((DM_TRUE == bCompact) && (0 != pstT->i64ParentTaskID))
    bf__jbuf_kv_i64(pstB, DM_TRUE, "parent_task_id", pstT->i64ParentTaskID);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "bot_id", pstT->i64AssigneeBotID);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "assignee_bot_id", pstT->i64AssigneeBotID);
  bf__jbuf_kv_str(pstB, DM_TRUE, "stage", pstT->acStage);
  bf__jbuf_kv_str(pstB, DM_TRUE, "title", pstT->acTitle);
  if (DM_FALSE == bCompact)
  {
    bf__jbuf_kv_str(pstB, DM_TRUE, "desc", pstT->acDesc);
    bf__jbuf_kv_str(pstB, DM_TRUE, "accept_criteria", pstT->acAcceptCriteria);
  }
  bf__jbuf_kv_str(pstB, DM_TRUE, "status", pstT->acStatus);
  if ((DM_FALSE == bCompact) || (0 != pstT->i32ProgressPct))
    bf__jbuf_kv_i64(pstB, DM_TRUE, "progress_pct", (int64)pstT->i32ProgressPct);
  if (DM_FALSE == bCompact)
    bf__jbuf_kv_str(pstB, DM_TRUE, "submit_note", pstT->acSubmitNote);
  if ((DM_FALSE == bCompact) || ('\0' != pstT->acRejectReason[0]))
    bf__jbuf_kv_str(pstB, DM_TRUE, "reject_reason", pstT->acRejectReason);
  if ((DM_FALSE == bCompact) || (0 != pstT->i32RejectCount))
    bf__jbuf_kv_i64(pstB, DM_TRUE, "reject_count", (int64)pstT->i32RejectCount);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "created_ms", pstT->i64CreatedMs);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "updated_ms", pstT->i64UpdatedMs);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "paused", pstT->bPaused);
  if ((DM_FALSE == bCompact) || ('\0' != pstT->acPauseReason[0]))
    bf__jbuf_kv_str(pstB, DM_TRUE, "pause_reason", pstT->acPauseReason);
  if (DM_FALSE == bCompact)
    bf__task_append_handoff_json(pstB, pstT);
  bf__jbuf_append(pstB, "}");
}

static void bf__task_on_list(dm_in int iRc, dm_in const bf_task_list_res_st *pstRes,
                             dm_io void *pvUser)
{
  static bf_dfx_rl_bucket_st s_stTaskActiveCapRlBkt;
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
  if (pstRes->u32ActiveCount > BF_TASK_LIST_ACTIVE_MAX)
  {
    bf_dfx_ctx_st stDfx;
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "TASK_LIST_ACTIVE_TRUNC";
    BF_DFX_WARN_RL(&s_stTaskActiveCapRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                   "proj_id=%lld active_count=%u cap=%u", (long long)pstW->i64Aux1,
                   (unsigned)pstRes->u32ActiveCount, (unsigned)BF_TASK_LIST_ACTIVE_MAX);
  }
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{\"items\":[");
  for (u32I = 0u; u32I < pstRes->u32Count; u32I++)
  {
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__task_append_item_json(&stB, &pstRes->pstItems[u32I], pstRes->bCompact);
  }
  bf__jbuf_append(&stB, "],\"paused_scopes\":[");
  for (u32I = 0u; (u32I < pstRes->u32PausedScopeCount) && (NULL != pstRes->pstPausedScopes); u32I++)
  {
    const bf_task_pause_scope_st *pstP = &pstRes->pstPausedScopes[u32I];
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_str(&stB, DM_FALSE, "scope_type", pstP->acScopeType);
    bf__jbuf_kv_str(&stB, DM_TRUE, "scope_id", pstP->acScopeID);
    if ('\0' != pstP->acScopeUID[0])
    {
      bf__jbuf_kv_str(&stB, DM_TRUE, "scope_uid", pstP->acScopeUID);
    }
    if ('\0' != pstP->acProjUID[0])
    {
      bf__jbuf_kv_str(&stB, DM_TRUE, "proj_uid", pstP->acProjUID);
    }
    bf__jbuf_kv_i64(&stB, DM_TRUE, "proj_id", pstP->i64ProjID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "reason", pstP->acReason);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "paused_ms", pstP->i64PausedMs);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "]");
  bf__jbuf_kv_u64(&stB, DM_TRUE, "total_count", (uint64)pstRes->u32TotalCount);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "active_count", (uint64)pstRes->u32ActiveCount);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "done_total_count", (uint64)pstRes->u32DoneTotalCount);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "done_returned", (uint64)pstRes->u32DoneReturned);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "done_limit", (uint64)pstRes->u32DoneLimit);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "done_offset", (uint64)pstRes->u32DoneOffset);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "has_more_done", pstRes->bHasMoreDone);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "has_more", pstRes->bHasMore);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "next_cursor_ms", pstRes->i64NextCursorMs);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "limit", (uint64)pstRes->u32Limit);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "offset", (uint64)pstRes->u32Offset);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "compact", pstRes->bCompact);
  bf__jbuf_append(&stB, ",\"counts_by_status\":{");
  bf__jbuf_kv_u64(&stB, DM_FALSE, "todo", (uint64)pstRes->u32TodoCount);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "doing", (uint64)pstRes->u32DoingCount);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "review", (uint64)pstRes->u32ReviewCount);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "blocked", (uint64)pstRes->u32BlockedCount);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "done", (uint64)pstRes->u32DoneTotalCount);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "cancelled", (uint64)pstRes->u32CancelledCount);
  bf__jbuf_append(&stB, "}");
  if ((DM_TRUE == pstRes->bHasUtilization) && ('\0' != pstRes->acUtilizationJson[0]))
  {
    bf__jbuf_append(&stB, ",\"utilization\":");
    bf__jbuf_append(&stB, pstRes->acUtilizationJson);
  }
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__task_on_create(dm_in int iRc, dm_in const bf_task_create_res_st *pstRes,
                               dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstW)
    return;
  if ((DM_OK != iRc) || (NULL == pstRes))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "id", pstRes->i64ID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "task_uid", pstRes->acTaskUID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "status", pstRes->acStatus);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__task_on_item(dm_in int iRc, dm_in const bf_task_item_st *pstT, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstW)
    return;
  if ((DM_OK != iRc) || (NULL == pstT))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 512u);
  bf__task_append_item_json(&stB, pstT, DM_FALSE);
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__task_on_accept(dm_in int iRc, dm_in const bf_task_accept_res_st *pstR,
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
  bf__jbuf_kv_i64(&stB, DM_TRUE, "id", pstR->i64ID);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "batch_done", pstR->bBatchDone);
  bf__jbuf_append(&stB, ",\"unblocked_task_ids\":[");
  for (u32I = 0u; u32I < pstR->u32UnblockedCount; u32I++)
  {
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__jbuf_append_i64(&stB, pstR->ai64UnblockedIDs[u32I]);
  }
  bf__jbuf_append(&stB, "]}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__task_on_reject(dm_in int iRc, dm_in const bf_task_reject_res_st *pstR,
                               dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstW)
    return;
  if ((DM_OK != iRc) || (NULL == pstR))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "id", pstR->i64ID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "reject_count", (int64)pstR->i32RejectCount);
  bf__jbuf_kv_str(&stB, DM_TRUE, "status", pstR->acStatus);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__task_on_pause(dm_in int iRc, dm_in const bf_task_pause_res_st *pstR,
                              dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstW)
    return;
  if ((DM_OK != iRc) || (NULL == pstR))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 128u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "cancelled_turn_id", pstR->i64CancelledTurnID);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__task_on_sched_list(dm_in int iRc, dm_in const bf_task_schedule_list_res_st *pstR,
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
  bf__jbuf_init(&stB, 384u);
  bf__jbuf_append(&stB, "{\"items\":[");
  for (u32I = 0u; u32I < pstR->u32Count; u32I++)
  {
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_i64(&stB, DM_FALSE, "id", pstR->pstItems[u32I].i64ID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "sched_uid", pstR->pstItems[u32I].acSchedUID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "proj_id", pstR->pstItems[u32I].i64ProjID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "bot_id", pstR->pstItems[u32I].i64BotID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "expr", pstR->pstItems[u32I].acExpr);
    bf__jbuf_kv_str(&stB, DM_TRUE, "prompt", pstR->pstItems[u32I].acPrompt);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "enabled", pstR->pstItems[u32I].bEnabled);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "last_run_ms", pstR->pstItems[u32I].i64LastRunMs);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "next_run_ms", pstR->pstItems[u32I].i64NextRunMs);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "created_ms", pstR->pstItems[u32I].i64CreatedMs);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "updated_ms", pstR->pstItems[u32I].i64UpdatedMs);
    bf__jbuf_kv_str(&stB, DM_TRUE, "timezone", pstR->pstItems[u32I].acTimezone);
    bf__jbuf_kv_str(&stB, DM_TRUE, "last_status", pstR->pstItems[u32I].acLastStatus);
    bf__jbuf_kv_str(&stB, DM_TRUE, "last_error", pstR->pstItems[u32I].acLastError);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "run_count", (uint64)pstR->pstItems[u32I].u32RunCount);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "skip_count", (uint64)pstR->pstItems[u32I].u32SkipCount);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "]}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__task_on_sched_upsert(dm_in int iRc,
                                     dm_in const bf_task_schedule_upsert_res_st *pstR,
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
  bf__jbuf_init(&stB, 192u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "id", pstR->i64ID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "sched_uid", pstR->acSchedUID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "next_run_ms", pstR->i64NextRunMs);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "triggered_now", pstR->bTriggeredNow);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__task_on_batch_create(dm_in int iRc, dm_in const bf_task_batch_create_res_st *pstR,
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
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{\"ok\":true");
  bf__jbuf_kv_i64(&stB, DM_TRUE, "batch_id", pstR->i64BatchID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "batch_uid", pstR->acBatchUID);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "task_count", (uint64)pstR->u32TaskCount);
  bf__jbuf_append(&stB, ",\"task_ids\":[");
  for (u32I = 0u; (u32I < pstR->u32TaskCount) && (u32I < BF_TASK_BATCH_ITEMS_MAX); u32I++)
  {
    if (u32I > 0u)
      bf__jbuf_append_n(&stB, ",", 1u);
    bf__jbuf_append_i64(&stB, pstR->ai64TaskIDs[u32I]);
  }
  bf__jbuf_append(&stB, "],\"task_uids\":[");
  for (u32I = 0u; (u32I < pstR->u32TaskCount) && (u32I < BF_TASK_BATCH_ITEMS_MAX); u32I++)
  {
    if (u32I > 0u)
      bf__jbuf_append_n(&stB, ",", 1u);
    bf__jbuf_append_jstr(&stB, pstR->aacTaskUIDs[u32I]);
  }
  bf__jbuf_append(&stB, "]}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static int bf__task_handle_sched_upsert(dm_in const dm_json_val_t *pstRoot,
                                        dm_io bf__rpc_async_wrap_st *pstW)
{
  bf_task_schedule_upsert_req_st stReq;

  memset(&stReq, 0, sizeof(stReq));
  stReq.i64ID = dm_json_int(pstRoot, "/id", 0);
  stReq.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  stReq.i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  stReq.pcExpr = dm_json_str(pstRoot, "/expr", "");
  stReq.pcPrompt = dm_json_str(pstRoot, "/prompt", "");
  stReq.bEnabled = dm_json_bool(pstRoot, "/enabled", DM_TRUE);
  stReq.bRunNow = dm_json_bool(pstRoot, "/run_now", DM_FALSE);
  stReq.pcTimezone = dm_json_str(pstRoot, "/timezone", NULL);
  return bf_task_schedule_upsert(&stReq, bf__task_on_sched_upsert, pstW);
}

#define BF_RPC_TASK_BATCH_FWD_TMO_MS 12000u

typedef struct bf__task_batch_fwd_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
  int64 i64ProjID;
  int64 i64WakeupBotID;
  int64 i64CreatorBotID;
  int64 i64ParentTaskID;
  int32 i32QuorumCnt;
  uint32 u32TimeoutSec;
  uint32 u32TaskCount;
  char acProjUID[BF_WS_UID_CAP];
  char acWakeupBotUID[BF_CHAT_UID_CAP];
  char acCreatorBotUID[BF_CHAT_UID_CAP];
  char acParentTaskUID[BF_TASK_UID_CAP];
  char acTitle[BF_TASK_TITLE_MAX + 1u];
  char acMode[16];
  char *pcVerbatimIntent;
  char *pcRefFilesJson;
  int64 ai64AssigneeIDs[BF_TASK_BATCH_ITEMS_MAX];
  char aacAssigneeUIDs[BF_TASK_BATCH_ITEMS_MAX][BF_CHAT_UID_CAP];
  char *apcTaskRest[BF_TASK_BATCH_ITEMS_MAX];
} bf__task_batch_fwd_ctx_st;

static void bf__task_bfwd_free(dm_io bf__task_batch_fwd_ctx_st *pstF)
{
  uint32 u32I = 0u;
  if (NULL == pstF)
    return;
  dm_free_tag(pstF->pcVerbatimIntent);
  dm_free_tag(pstF->pcRefFilesJson);
  for (u32I = 0u; u32I < pstF->u32TaskCount; u32I++)
    dm_free_tag(pstF->apcTaskRest[u32I]);
  dm_free_tag(pstF);
}

static void bf__task_bfwd_end_err(dm_io bf__task_batch_fwd_ctx_st *pstF, dm_in int iRc,
                                  dm_in const char *pcMsgOpt)
{
  if (NULL == pstF)
    return;
  bf__rpc_emit_err(pstF->pfDone, pstF->pvUser, iRc, pcMsgOpt);
  bf__task_bfwd_free(pstF);
}

static bool_t bf__task_bfwd_needs_bots(dm_in const bf__task_batch_fwd_ctx_st *pstF)
{
  uint32 u32I = 0u;
  if (((pstF->i64WakeupBotID > 0) && ('\0' == pstF->acWakeupBotUID[0])) ||
      ((pstF->i64CreatorBotID > 0) && ('\0' == pstF->acCreatorBotUID[0])))
    return DM_TRUE;
  for (u32I = 0u; u32I < pstF->u32TaskCount; u32I++)
    if ((pstF->ai64AssigneeIDs[u32I] > 0) && ('\0' == pstF->aacAssigneeUIDs[u32I][0]))
      return DM_TRUE;
  return DM_FALSE;
}

static bool_t bf__task_bfwd_fill_bot(dm_in const bf_chat_bot_st *pastBots, dm_in uint32 u32Cnt,
                                     dm_in int64 i64BotID, dm_io char *pcOut, dm_in size_t uCap)
{
  uint32 u32I = 0u;
  if ('\0' != pcOut[0])
    return DM_TRUE;
  if (i64BotID <= 0)
    return DM_TRUE;
  if ((DM_OK == bf_chat_bot_get_uid_cached(i64BotID, pcOut, uCap)) && ('\0' != pcOut[0]))
    return DM_TRUE;
  for (u32I = 0u; (NULL != pastBots) && (u32I < u32Cnt); u32I++)
  {
    if ((pastBots[u32I].i64ID == i64BotID) && ('\0' != pastBots[u32I].acBotUID[0]))
    {
      bf_str_copy(pcOut, uCap, pastBots[u32I].acBotUID);
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void bf__task_bfwd_on_resp(dm_in int iRc, dm_in const char *pcResp, dm_in size_t uLen,
                                  dm_io void *pvUser)
{
  bf__task_batch_fwd_ctx_st *pstF = (bf__task_batch_fwd_ctx_st *)pvUser;
  if (NULL == pstF)
    return;
  if ((NULL != pcResp) && (uLen > 0u))
    bf__rpc_emit_done(pstF->pfDone, pstF->pvUser, iRc, pcResp, uLen);
  else
    bf__rpc_emit_err(pstF->pfDone, pstF->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
  bf__task_bfwd_free(pstF);
}

static void bf__task_bfwd_send(dm_io bf__task_batch_fwd_ctx_st *pstF)
{
  bf_jbuf_st stB;
  uint32 u32I = 0u;
  bool_t bComma = DM_FALSE;
  int iRc = DM_OK;

  if (((pstF->i64ProjID > 0) && ('\0' == pstF->acProjUID[0])) ||
      ((pstF->i64WakeupBotID > 0) && ('\0' == pstF->acWakeupBotUID[0])) ||
      ((pstF->i64CreatorBotID > 0) && ('\0' == pstF->acCreatorBotUID[0])))
  {
    bf__task_bfwd_end_err(pstF, DM_NOT_FOUND, NULL);
    return;
  }
  for (u32I = 0u; u32I < pstF->u32TaskCount; u32I++)
  {
    if ((pstF->ai64AssigneeIDs[u32I] > 0) && ('\0' == pstF->aacAssigneeUIDs[u32I][0]))
    {
      bf__task_bfwd_end_err(pstF, DM_NOT_FOUND, NULL);
      return;
    }
  }

  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{");
  if ('\0' != pstF->acProjUID[0])
  {
    bf__jbuf_kv_str(&stB, bComma, "proj_uid", pstF->acProjUID);
    bComma = DM_TRUE;
  }
  if ('\0' != pstF->acWakeupBotUID[0])
  {
    bf__jbuf_kv_str(&stB, bComma, "wakeup_bot_uid", pstF->acWakeupBotUID);
    bComma = DM_TRUE;
  }
  if ('\0' != pstF->acCreatorBotUID[0])
  {
    bf__jbuf_kv_str(&stB, bComma, "creator_bot_uid", pstF->acCreatorBotUID);
    bComma = DM_TRUE;
  }
  bf__jbuf_kv_str(&stB, bComma, "title", pstF->acTitle);
  bf__jbuf_kv_str(&stB, DM_TRUE, "mode", ('\0' != pstF->acMode[0]) ? pstF->acMode : "ALL");
  bf__jbuf_kv_i64(&stB, DM_TRUE, "quorum_cnt", (int64)pstF->i32QuorumCnt);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "timeout_sec", (uint64)pstF->u32TimeoutSec);
  if (pstF->i64ParentTaskID > 0)
    bf__jbuf_kv_i64(&stB, DM_TRUE, "parent_task_id", pstF->i64ParentTaskID);
  if ('\0' != pstF->acParentTaskUID[0])
    bf__jbuf_kv_str(&stB, DM_TRUE, "parent_task_uid", pstF->acParentTaskUID);
  if ((NULL != pstF->pcVerbatimIntent) && ('\0' != pstF->pcVerbatimIntent[0]))
    bf__jbuf_kv_str(&stB, DM_TRUE, "verbatim_intent", pstF->pcVerbatimIntent);
  if ((NULL != pstF->pcRefFilesJson) && ('\0' != pstF->pcRefFilesJson[0]))
    bf__jbuf_kv_raw(&stB, DM_TRUE, "ref_files", pstF->pcRefFilesJson);
  bf__jbuf_append(&stB, ",\"tasks\":[");
  for (u32I = 0u; u32I < pstF->u32TaskCount; u32I++)
  {
    if (u32I > 0u)
      bf__jbuf_append_n(&stB, ",", 1u);
    bf__jbuf_append(&stB, "{");
    if ('\0' != pstF->aacAssigneeUIDs[u32I][0])
      bf__jbuf_kv_str(&stB, DM_FALSE, "assignee_bot_uid", pstF->aacAssigneeUIDs[u32I]);
    if (NULL != pstF->apcTaskRest[u32I])
    {
      const char *pcRest = pstF->apcTaskRest[u32I];
      if (('\0' == pstF->aacAssigneeUIDs[u32I][0]) && (',' == pcRest[0]))
        pcRest++;
      bf__jbuf_append(&stB, pcRest);
    }
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "]}");

  if ((DM_TRUE == stB.bOom) || (NULL == stB.pcBuf))
  {
    bf__jbuf_fini(&stB);
    bf__task_bfwd_end_err(pstF, DM_ALLOC, "oom");
    return;
  }
  iRc = bf_svc_sync_rpc_call_primary(BF_RPC_TASK_BATCH_CREATE, 0u, stB.pcBuf, stB.uLen,
                                     BF_RPC_TASK_BATCH_FWD_TMO_MS, bf__task_bfwd_on_resp, pstF);
  bf__jbuf_fini(&stB);
  if (DM_OK != iRc)
  {
    bool_t bOff =
        ((DM_NOT_FOUND == iRc) || ((DM_INVALID == iRc) && !bf_svc_sync_has_authed_peer(NULL)))
            ? DM_TRUE
            : DM_FALSE;
    bf__task_bfwd_end_err(pstF, bOff ? BF_CLUSTER_E_DEVICE_OFFLINE : iRc,
                          bOff ? "primary device offline" : NULL);
  }
}

static void bf__task_bfwd_on_bots(dm_in int iRc, dm_in const bf_chat_bot_st *pastBots,
                                  dm_in uint32 u32Cnt, dm_io void *pvUser)
{
  bf__task_batch_fwd_ctx_st *pstF = (bf__task_batch_fwd_ctx_st *)pvUser;
  uint32 u32I = 0u;
  if (NULL == pstF)
    return;
  if ((DM_OK != iRc) ||
      !bf__task_bfwd_fill_bot(pastBots, u32Cnt, pstF->i64WakeupBotID, pstF->acWakeupBotUID,
                              sizeof(pstF->acWakeupBotUID)) ||
      !bf__task_bfwd_fill_bot(pastBots, u32Cnt, pstF->i64CreatorBotID, pstF->acCreatorBotUID,
                              sizeof(pstF->acCreatorBotUID)))
  {
    bf__task_bfwd_end_err(pstF, (DM_OK != iRc) ? iRc : DM_NOT_FOUND, NULL);
    return;
  }
  for (u32I = 0u; u32I < pstF->u32TaskCount; u32I++)
  {
    if (!bf__task_bfwd_fill_bot(pastBots, u32Cnt, pstF->ai64AssigneeIDs[u32I],
                                pstF->aacAssigneeUIDs[u32I], BF_CHAT_UID_CAP))
    {
      bf__task_bfwd_end_err(pstF, DM_NOT_FOUND, NULL);
      return;
    }
  }
  bf__task_bfwd_send(pstF);
}

static void bf__task_bfwd_on_proj_uid(dm_in int iRc, dm_in const char *pcTU, dm_in const char *pcPU,
                                      dm_io void *pvUser)
{
  bf__task_batch_fwd_ctx_st *pstF = (bf__task_batch_fwd_ctx_st *)pvUser;
  (void)pcTU;
  if (NULL == pstF)
    return;
  if ((DM_OK != iRc) || (NULL == pcPU) || ('\0' == pcPU[0]))
  {
    bf__task_bfwd_end_err(pstF, (DM_OK != iRc) ? iRc : DM_NOT_FOUND, NULL);
    return;
  }
  bf_str_copy(pstF->acProjUID, sizeof(pstF->acProjUID), pcPU);
  if ((DM_TRUE == bf__task_bfwd_needs_bots(pstF)) && (pstF->i64ProjID > 0))
  {
    if (DM_OK != (iRc = bf_chat_bot_list(pstF->i64ProjID, DM_TRUE, bf__task_bfwd_on_bots, pstF)))
      bf__task_bfwd_end_err(pstF, iRc, NULL);
    return;
  }
  bf__task_bfwd_send(pstF);
}

static char *bf__rpc_dup_opt_str(dm_in const char *pcSrc)
{
  size_t uL = 0u;
  char *pcOut = NULL;
  if ((NULL == pcSrc) || ('\0' == pcSrc[0]))
    return NULL;
  uL = strlen(pcSrc);
  pcOut = (char *)dm_malloc_tag(uL + 1u, BF_RPC_MEM_TAG);
  if (NULL != pcOut)
    memcpy(pcOut, pcSrc, uL + 1u);
  return pcOut;
}

static int bf__task_batch_fwd_start(dm_in const bf_task_batch_create_req_st *pstReq,
                                    dm_io bf__rpc_async_wrap_st *pstW)
{
  bf__task_batch_fwd_ctx_st *pstF = NULL;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  pstF = (bf__task_batch_fwd_ctx_st *)dm_calloc_tag(1u, sizeof(*pstF), BF_RPC_MEM_TAG);
  if (NULL == pstF)
    return DM_ALLOC;
  pstF->pfDone = pstW->pfDone;
  pstF->pvUser = pstW->pvUser;
  pstF->i64ProjID = pstReq->i64ProjID;
  pstF->i64WakeupBotID = pstReq->i64WakeupBotID;
  pstF->i64CreatorBotID = pstReq->i64CreatorBotID;
  pstF->i64ParentTaskID = pstReq->i64ParentTaskID;
  pstF->i32QuorumCnt = pstReq->i32QuorumCnt;
  pstF->u32TimeoutSec = pstReq->u32TimeoutSec;
  pstF->u32TaskCount = pstReq->u32TaskCount;
  if ((NULL != pstReq->pcParentTaskUIDOpt) && ('\0' != pstReq->pcParentTaskUIDOpt[0]))
    bf_str_copy(pstF->acParentTaskUID, sizeof(pstF->acParentTaskUID), pstReq->pcParentTaskUIDOpt);
  if ((NULL != pstReq->pcVerbatimIntent) && ('\0' != pstReq->pcVerbatimIntent[0]) &&
      (NULL == (pstF->pcVerbatimIntent = bf__rpc_dup_opt_str(pstReq->pcVerbatimIntent))))
  {
    bf__task_bfwd_free(pstF);
    return DM_ALLOC;
  }
  if ((NULL != pstReq->pcRefFilesJson) && ('\0' != pstReq->pcRefFilesJson[0]) &&
      (NULL == (pstF->pcRefFilesJson = bf__rpc_dup_opt_str(pstReq->pcRefFilesJson))))
  {
    bf__task_bfwd_free(pstF);
    return DM_ALLOC;
  }
  bf_str_copy(pstF->acTitle, sizeof(pstF->acTitle),
              (NULL != pstReq->pcTitle) ? pstReq->pcTitle : "");
  bf_str_copy(pstF->acMode, sizeof(pstF->acMode),
              ((NULL != pstReq->pcMode) && ('\0' != pstReq->pcMode[0])) ? pstReq->pcMode : "ALL");
  if ((NULL != pstReq->pcProjUIDOpt) && ('\0' != pstReq->pcProjUIDOpt[0]))
    bf_str_copy(pstF->acProjUID, sizeof(pstF->acProjUID), pstReq->pcProjUIDOpt);
  else if (pstF->i64ProjID > 0)
    (void)bf_ws_proj_get_uid_cached(pstF->i64ProjID, pstF->acProjUID, sizeof(pstF->acProjUID));
  if ((NULL != pstReq->pcWakeupBotUIDOpt) && ('\0' != pstReq->pcWakeupBotUIDOpt[0]))
    bf_str_copy(pstF->acWakeupBotUID, sizeof(pstF->acWakeupBotUID), pstReq->pcWakeupBotUIDOpt);
  else if (pstF->i64WakeupBotID > 0)
    (void)bf_chat_bot_get_uid_cached(pstF->i64WakeupBotID, pstF->acWakeupBotUID,
                                     sizeof(pstF->acWakeupBotUID));
  if ((NULL != pstReq->pcCreatorBotUIDOpt) && ('\0' != pstReq->pcCreatorBotUIDOpt[0]))
    bf_str_copy(pstF->acCreatorBotUID, sizeof(pstF->acCreatorBotUID), pstReq->pcCreatorBotUIDOpt);
  else if (pstF->i64CreatorBotID > 0)
    (void)bf_chat_bot_get_uid_cached(pstF->i64CreatorBotID, pstF->acCreatorBotUID,
                                     sizeof(pstF->acCreatorBotUID));

  for (u32I = 0u; u32I < pstReq->u32TaskCount; u32I++)
  {
    const bf_task_batch_sub_req_st *pstIn = &pstReq->pstTasks[u32I];
    bf_jbuf_st stT;
    pstF->ai64AssigneeIDs[u32I] = pstIn->i64AssigneeBotID;
    if ((NULL != pstIn->pcAssigneeBotUIDOpt) && ('\0' != pstIn->pcAssigneeBotUIDOpt[0]))
      bf_str_copy(pstF->aacAssigneeUIDs[u32I], BF_CHAT_UID_CAP, pstIn->pcAssigneeBotUIDOpt);
    else if (pstIn->i64AssigneeBotID > 0)
      (void)bf_chat_bot_get_uid_cached(pstIn->i64AssigneeBotID, pstF->aacAssigneeUIDs[u32I],
                                       BF_CHAT_UID_CAP);
    bf__jbuf_init(&stT, 192u);
    bf__jbuf_kv_str(&stT, DM_TRUE, "title", (NULL != pstIn->pcTitle) ? pstIn->pcTitle : "");
    if ((NULL != pstIn->pcStage) && ('\0' != pstIn->pcStage[0]))
      bf__jbuf_kv_str(&stT, DM_TRUE, "stage", pstIn->pcStage);
    if ((NULL != pstIn->pcDesc) && ('\0' != pstIn->pcDesc[0]))
      bf__jbuf_kv_str(&stT, DM_TRUE, "desc", pstIn->pcDesc);
    if ((NULL != pstIn->pcAcceptCriteria) && ('\0' != pstIn->pcAcceptCriteria[0]))
      bf__jbuf_kv_str(&stT, DM_TRUE, "accept_criteria", pstIn->pcAcceptCriteria);
    if ((DM_TRUE == stT.bOom) || (NULL == stT.pcBuf))
    {
      bf__jbuf_fini(&stT);
      bf__task_bfwd_free(pstF);
      return DM_ALLOC;
    }
    pstF->apcTaskRest[u32I] = stT.pcBuf;
  }

  dm_free_tag(pstW);
  if (('\0' == pstF->acProjUID[0]) && (pstF->i64ProjID > 0))
  {
    iRc = bf_task_lookup_uid_async(0, pstF->i64ProjID, bf__task_bfwd_on_proj_uid, pstF);
    if (DM_OK != iRc)
      bf__task_bfwd_end_err(pstF, iRc, NULL);
    return DM_OK;
  }
  if ((DM_TRUE == bf__task_bfwd_needs_bots(pstF)) && (pstF->i64ProjID > 0))
  {
    iRc = bf_chat_bot_list(pstF->i64ProjID, DM_TRUE, bf__task_bfwd_on_bots, pstF);
    if (DM_OK != iRc)
      bf__task_bfwd_end_err(pstF, iRc, NULL);
    return DM_OK;
  }
  bf__task_bfwd_send(pstF);
  return DM_OK;
}

static const char *bf__task_sub_str(dm_in const dm_json_val_t *pstR, dm_in uint32 u32I,
                                    dm_in const char *pcK)
{
  char acPtr[48];
  (void)snprintf(acPtr, sizeof(acPtr), "/tasks/%u/%s", (unsigned)u32I, pcK);
  return dm_json_str(pstR, acPtr, NULL);
}

static int64 bf__task_sub_i64(dm_in const dm_json_val_t *pstR, dm_in uint32 u32I,
                              dm_in const char *pcK)
{
  char acPtr[48];
  (void)snprintf(acPtr, sizeof(acPtr), "/tasks/%u/%s", (unsigned)u32I, pcK);
  return dm_json_int(pstR, acPtr, 0);
}

static int bf__task_handle_batch_create(dm_in const dm_json_val_t *pstRoot,
                                        dm_io bf__rpc_async_wrap_st *pstW)
{
  bf_task_batch_create_req_st stReq;
  bf_task_batch_sub_req_st astSubs[BF_TASK_BATCH_ITEMS_MAX];
  bf_cluster_status_st stCl;
  char *pcRefJson = NULL;
  bool_t bHasRef = DM_FALSE;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  memset(&stReq, 0, sizeof(stReq));
  memset(astSubs, 0, sizeof(astSubs));
  if ((NULL != dm_json_obj_get(pstRoot, "verbatim_intent")) &&
      (DM_JSON_STR != dm_json_val_type(dm_json_obj_get(pstRoot, "verbatim_intent"))))
    return DM_INVALID;
  iRc = bf__rpc_dup_subjson(pstRoot, "ref_files", BF_TASK_REF_FILES_JSON_MAX, DM_JSON_ARR, &bHasRef,
                            &pcRefJson);
  if (DM_OK != iRc)
    return iRc;
  stReq.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  stReq.pcProjUIDOpt = dm_json_str(pstRoot, "/proj_uid", NULL);
  stReq.pcTitle = dm_json_str(pstRoot, "/title", "");
  stReq.pcMode = dm_json_str(pstRoot, "/mode", "ALL");
  stReq.i32QuorumCnt = (int32)dm_json_int(pstRoot, "/quorum_cnt", 0);
  stReq.i64WakeupBotID = dm_json_int(pstRoot, "/wakeup_bot_id", 0);
  stReq.pcWakeupBotUIDOpt = dm_json_str(pstRoot, "/wakeup_bot_uid", NULL);
  stReq.i64CreatorBotID = dm_json_int(pstRoot, "/creator_bot_id", 0);
  stReq.pcCreatorBotUIDOpt = dm_json_str(pstRoot, "/creator_bot_uid", NULL);
  stReq.u32TimeoutSec = (uint32)dm_json_u64(pstRoot, "/timeout_sec", 0u);
  stReq.i64ParentTaskID = dm_json_int(pstRoot, "/parent_task_id", 0);
  stReq.pcParentTaskUIDOpt = dm_json_str(pstRoot, "/parent_task_uid", NULL);
  stReq.pcVerbatimIntent = dm_json_str(pstRoot, "/verbatim_intent", NULL);
  stReq.pcRefFilesJson = pcRefJson;
  for (u32I = 0u; u32I < BF_TASK_BATCH_ITEMS_MAX; u32I++)
  {
    const char *pcT = bf__task_sub_str(pstRoot, u32I, "title");
    if (NULL == pcT)
      break;
    astSubs[u32Cnt].pcTitle = pcT;
    astSubs[u32Cnt].i64AssigneeBotID = bf__task_sub_i64(pstRoot, u32I, "bot_id");
    if (astSubs[u32Cnt].i64AssigneeBotID <= 0)
      astSubs[u32Cnt].i64AssigneeBotID = bf__task_sub_i64(pstRoot, u32I, "assignee_bot_id");
    astSubs[u32Cnt].pcAssigneeBotUIDOpt = bf__task_sub_str(pstRoot, u32I, "assignee_bot_uid");
    astSubs[u32Cnt].pcStage = bf__task_sub_str(pstRoot, u32I, "stage");
    astSubs[u32Cnt].pcDesc = bf__task_sub_str(pstRoot, u32I, "desc");
    if (NULL == astSubs[u32Cnt].pcDesc)
      astSubs[u32Cnt].pcDesc = bf__task_sub_str(pstRoot, u32I, "description");
    astSubs[u32Cnt].pcAcceptCriteria = bf__task_sub_str(pstRoot, u32I, "accept_criteria");
    u32Cnt++;
  }
  stReq.pstTasks = astSubs;
  stReq.u32TaskCount = u32Cnt;
  memset(&stCl, 0, sizeof(stCl));
  if ((DM_OK == bf_cluster_status_get(&stCl)) && (BF_CROLE_STANDALONE != stCl.eRole) &&
      (BF_CROLE_PRIMARY != stCl.eRole))
  {
    char acPrimaryDev[BF_CLUSTER_DEV_ID_CAP];
    if ((DM_FALSE == bf_svc_sync_rpc_resolve_primary(acPrimaryDev, sizeof(acPrimaryDev))) ||
        (DM_FALSE == bf_svc_sync_has_authed_peer(acPrimaryDev)))
    {
      dm_json_free(pcRefJson);
      return BF_CLUSTER_E_DEVICE_OFFLINE;
    }
    iRc = bf__task_batch_fwd_start(&stReq, pstW);
    dm_json_free(pcRefJson);
    return iRc;
  }
  iRc = bf_task_batch_create(&stReq, bf__task_on_batch_create, pstW);
  dm_json_free(pcRefJson);
  return iRc;
}

static int bf__rpc_task_create_update(dm_in uint32 u32LinkID, dm_in const dm_json_val_t *pstRoot,
                                      dm_io bf__rpc_async_wrap_st *pstW)
{
  char *pcRefJson = NULL;
  bool_t bHasRef = DM_FALSE;
  int iRc = DM_OK;

  if (BF_RPC_TASK_CREATE == u32LinkID)
  {
    bf_task_create_req_st stReq;
    const dm_json_val_t *pstV = dm_json_obj_get(pstRoot, "verbatim_intent");
    if ((NULL != pstV) && (DM_JSON_STR != dm_json_val_type(pstV)))
      return DM_INVALID;
    iRc = bf__rpc_dup_subjson(pstRoot, "ref_files", BF_TASK_REF_FILES_JSON_MAX, DM_JSON_ARR,
                              &bHasRef, &pcRefJson);
    if (DM_OK != iRc)
      return iRc;
    memset(&stReq, 0, sizeof(stReq));
    stReq.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
    stReq.i64BatchID = dm_json_int(pstRoot, "/batch_id", 0);
    stReq.i64UpstreamID = dm_json_int(pstRoot, "/upstream_id", 0);
    stReq.i64ParentTaskID = dm_json_int(pstRoot, "/parent_task_id", 0);
    stReq.pcParentTaskUIDOpt = dm_json_str(pstRoot, "/parent_task_uid", NULL);
    stReq.i64AssigneeBotID = dm_json_int(pstRoot, "/bot_id", 0);
    if (stReq.i64AssigneeBotID <= 0)
    {
      stReq.i64AssigneeBotID = dm_json_int(pstRoot, "/assignee_bot_id", 0);
    }
    stReq.pcStage = dm_json_str(pstRoot, "/stage", NULL);
    stReq.pcTitle = dm_json_str(pstRoot, "/title", "");
    stReq.pcDesc = dm_json_str(pstRoot, "/desc", NULL);
    if (NULL == stReq.pcDesc)
    {
      stReq.pcDesc = dm_json_str(pstRoot, "/description", NULL);
    }
    stReq.pcAcceptCriteria = dm_json_str(pstRoot, "/accept_criteria", NULL);
    stReq.pcVerbatimIntent = dm_json_str(pstRoot, "/verbatim_intent", NULL);
    stReq.pcRefFilesJson = pcRefJson;
    iRc = bf_task_create(&stReq, bf__task_on_create, pstW);
    dm_json_free(pcRefJson);
    return iRc;
  }
  {
    bf_task_update_req_st stReq;
    const dm_json_val_t *pstV = dm_json_obj_get(pstRoot, "verbatim_intent");
    memset(&stReq, 0, sizeof(stReq));
    stReq.i64ID = dm_json_int(pstRoot, "/id", 0);
    if (DM_TRUE == bf__json_has_str(pstRoot, "/title"))
    {
      stReq.u32Mask |= BF_TASK_PATCH_TITLE;
      stReq.pcTitle = dm_json_str(pstRoot, "/title", "");
    }
    if ((DM_TRUE == bf__json_has_str(pstRoot, "/desc")) ||
        (DM_TRUE == bf__json_has_str(pstRoot, "/description")))
    {
      stReq.u32Mask |= BF_TASK_PATCH_DESC;
      stReq.pcDesc = dm_json_str(pstRoot, "/desc", dm_json_str(pstRoot, "/description", ""));
    }
    if (DM_TRUE == bf__json_has_str(pstRoot, "/stage"))
    {
      stReq.u32Mask |= BF_TASK_PATCH_STAGE;
      stReq.pcStage = dm_json_str(pstRoot, "/stage", "");
    }
    if ((DM_TRUE == bf__json_has_int(pstRoot, "/bot_id")) ||
        (DM_TRUE == bf__json_has_int(pstRoot, "/assignee_bot_id")))
    {
      stReq.u32Mask |= BF_TASK_PATCH_ASSIGNEE;
      stReq.i64AssigneeBotID =
          dm_json_int(pstRoot, "/bot_id", dm_json_int(pstRoot, "/assignee_bot_id", 0));
    }
    if (DM_TRUE == bf__json_has_str(pstRoot, "/status"))
    {
      stReq.u32Mask |= BF_TASK_PATCH_STATUS;
      stReq.pcStatus = dm_json_str(pstRoot, "/status", "");
    }
    if (DM_TRUE == bf__json_has_int(pstRoot, "/upstream_id"))
    {
      stReq.u32Mask |= BF_TASK_PATCH_UPSTREAM;
      stReq.i64UpstreamID = dm_json_int(pstRoot, "/upstream_id", 0);
    }
    if (DM_TRUE == bf__json_has_int(pstRoot, "/progress_pct"))
    {
      stReq.u32Mask |= BF_TASK_PATCH_PROGRESS;
      stReq.i32ProgressPct = (int32)dm_json_int(pstRoot, "/progress_pct", 0);
    }
    if (DM_TRUE == bf__json_has_str(pstRoot, "/accept_criteria"))
    {
      stReq.u32Mask |= BF_TASK_PATCH_CRITERIA;
      stReq.pcAcceptCriteria = dm_json_str(pstRoot, "/accept_criteria", "");
    }
    if ((NULL != dm_json_obj_get(pstRoot, "parent_task_id")) ||
        (NULL != dm_json_obj_get(pstRoot, "parent_task_uid")))
    {
      stReq.u32Mask |= BF_TASK_PATCH_PARENT;
      stReq.i64ParentTaskID = dm_json_int(pstRoot, "/parent_task_id", 0);
      stReq.pcParentTaskUIDOpt = dm_json_str(pstRoot, "/parent_task_uid", NULL);
    }
    if (NULL != pstV)
    {
      dm_json_type_et eT = dm_json_val_type(pstV);
      if ((DM_JSON_STR != eT) && (DM_JSON_NULL != eT))
        return DM_INVALID;
      stReq.u32Mask |= BF_TASK_PATCH_VERBATIM_INTENT;
      stReq.pcVerbatimIntent =
          (DM_JSON_STR == eT) ? dm_json_str(pstRoot, "/verbatim_intent", "") : "";
    }
    iRc = bf__rpc_dup_subjson(pstRoot, "ref_files", BF_TASK_REF_FILES_JSON_MAX, DM_JSON_ARR,
                              &bHasRef, &pcRefJson);
    if (DM_OK != iRc)
      return iRc;
    if (DM_TRUE == bHasRef)
    {
      stReq.u32Mask |= BF_TASK_PATCH_REF_FILES;
      stReq.pcRefFilesJson = pcRefJson;
    }
    iRc = bf_task_update(&stReq, bf__task_on_item, pstW);
    dm_json_free(pcRefJson);
    return iRc;
  }
}

static int bf__rpc_parse_nonneg_i64(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr,
                                    dm_in bool_t bU32Cap, dm_out bool_t *pbPresent,
                                    dm_out int64 *pi64Out)
{
  int64 i64Val = 0;

  *pbPresent = DM_FALSE;
  *pi64Out = 0;
  if (DM_FALSE == bf__json_has_int(pstRoot, pcPtr))
    return DM_OK;
  i64Val = dm_json_int(pstRoot, pcPtr, 0);
  if ((i64Val < 0) || ((DM_TRUE == bU32Cap) && (i64Val > (int64)UINT32_MAX)))
    return DM_INVALID;
  *pbPresent = DM_TRUE;
  *pi64Out = i64Val;
  return DM_OK;
}

static int bf__rpc_task_list(dm_in const dm_json_val_t *pstRoot, dm_io bf__rpc_async_wrap_st *pstW)
{
  bf_task_list_opts_st stOpts;
  bool_t bHas = DM_FALSE;
  bool_t bHasDoneLim = DM_FALSE;
  bool_t bHasStatus = DM_FALSE;
  bool_t bHasStatusGroup = DM_FALSE;
  bool_t bHasUpdatedAfter = DM_FALSE;
  bool_t bIncludeDone = dm_json_bool(pstRoot, "/include_done", DM_TRUE);
  int64 i64Val = 0;
  uint32 u32DoneLim = BF_TASK_LIST_DONE_DEFAULT;
  uint32 u32DoneOff = 0u;
  uint32 u32Lim = 0u;
  uint32 u32Off = 0u;

  memset(&stOpts, 0, sizeof(stOpts));
  if (DM_OK != bf__rpc_parse_nonneg_i64(pstRoot, "/proj_id", DM_FALSE, &bHas, &stOpts.i64ProjID))
    return DM_INVALID;
  if (DM_OK != bf__rpc_parse_nonneg_i64(pstRoot, "/bot_id", DM_FALSE, &bHas, &i64Val))
    return DM_INVALID;
  if ((DM_TRUE == bHas) && (i64Val > 0))
  {
    stOpts.i64AssigneeBotID = i64Val;
  }
  else
  {
    if (DM_OK != bf__rpc_parse_nonneg_i64(pstRoot, "/assignee_bot_id", DM_FALSE, &bHas, &i64Val))
      return DM_INVALID;
    stOpts.i64AssigneeBotID = i64Val;
  }
  if (DM_OK != bf__rpc_parse_nonneg_i64(pstRoot, "/batch_id", DM_FALSE, &bHas, &stOpts.i64BatchID))
    return DM_INVALID;
  if (DM_OK != bf__rpc_parse_nonneg_i64(pstRoot, "/task_id", DM_FALSE, &bHas, &stOpts.i64TaskID))
    return DM_INVALID;
  if (DM_OK != bf__rpc_parse_nonneg_i64(pstRoot, "/done_limit", DM_FALSE, &bHasDoneLim, &i64Val))
    return DM_INVALID;
  if (DM_TRUE == bHasDoneLim)
    u32DoneLim = (i64Val > (int64)BF_TASK_LIST_DONE_MAX) ? BF_TASK_LIST_DONE_MAX : (uint32)i64Val;
  if (DM_OK != bf__rpc_parse_nonneg_i64(pstRoot, "/done_offset", DM_TRUE, &bHas, &i64Val))
    return DM_INVALID;
  u32DoneOff = (uint32)i64Val;
  if (DM_OK != bf__rpc_parse_nonneg_i64(pstRoot, "/limit", DM_FALSE, &bHas, &i64Val))
    return DM_INVALID;
  if (i64Val > 0)
    u32Lim = (i64Val > (int64)BF_TASK_LIST_PAGE_MAX) ? BF_TASK_LIST_PAGE_MAX : (uint32)i64Val;
  if (DM_OK != bf__rpc_parse_nonneg_i64(pstRoot, "/offset", DM_TRUE, &bHas, &i64Val))
    return DM_INVALID;
  u32Off = (uint32)i64Val;
  if (DM_OK !=
      bf__rpc_parse_nonneg_i64(pstRoot, "/updated_after_ms", DM_FALSE, &bHasUpdatedAfter, &i64Val))
    return DM_INVALID;
  stOpts.bHasUpdatedAfterMs = bHasUpdatedAfter;
  stOpts.i64UpdatedAfterMs = i64Val;

  stOpts.pcStatusOpt = dm_json_str(pstRoot, "/status", NULL);
  bHasStatus =
      ((NULL != stOpts.pcStatusOpt) && ('\0' != stOpts.pcStatusOpt[0])) ? DM_TRUE : DM_FALSE;
  stOpts.pcStatusGroupOpt = dm_json_str(pstRoot, "/status_group", NULL);
  bHasStatusGroup = ((NULL != stOpts.pcStatusGroupOpt) && ('\0' != stOpts.pcStatusGroupOpt[0]))
                        ? DM_TRUE
                        : DM_FALSE;
  stOpts.bCompact = dm_json_bool(pstRoot, "/compact", DM_FALSE);
  if (stOpts.i64TaskID > 0)
  {
    stOpts.bBoardMode = DM_FALSE;
    stOpts.bIncludeDone = DM_TRUE;
  }
  else if ((DM_TRUE == bHasStatus) || (DM_TRUE == bHasStatusGroup) ||
           (DM_TRUE == bHasUpdatedAfter) || (u32Lim > 0u) || (u32Off > 0u))
  {
    stOpts.bBoardMode = DM_FALSE;
    stOpts.bIncludeDone = bIncludeDone;
    stOpts.u32Limit = (u32Lim > 0u) ? u32Lim : BF_TASK_LIST_PAGE_DEFAULT;
    stOpts.u32Offset = u32Off;
  }
  else
  {
    stOpts.bBoardMode = DM_TRUE;
    stOpts.bIncludeDone = bIncludeDone;
    stOpts.u32DoneLimit = (DM_TRUE == bIncludeDone) ? u32DoneLim : 0u;
    stOpts.u32DoneOffset = (DM_TRUE == bIncludeDone) ? u32DoneOff : 0u;
  }
  pstW->i64Aux1 = stOpts.i64ProjID;
  return bf_task_list_ex(&stOpts, bf__task_on_list, pstW);
}

int bf__task_submit_try_fwd_primary(dm_in const bf_task_ref_st *pstRef, dm_in const char *pcNote,
                                    dm_in const char *pcMetrics, dm_in const char *pcBlind,
                                    dm_io bf__rpc_async_wrap_st *pstW, dm_out bool_t *pbHandledOut);
int bf__task_handle_sched_delete_fwd(dm_in const dm_json_val_t *pstRoot,
                                     dm_io bf__rpc_async_wrap_st *pstW,
                                     dm_in bf_task_op_cb pfLocalRc);

static void bf__rpc_parse_task_ref(dm_in const dm_json_val_t *pstRoot,
                                   dm_out bf_task_ref_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->i64TaskID = dm_json_int(pstRoot, "/id", dm_json_int(pstRoot, "/task_id", 0));
  pstOut->pcTaskUID = dm_json_str(pstRoot, "/task_uid", NULL);
  pstOut->pcProjUIDOpt = dm_json_str(pstRoot, "/proj_uid", NULL);
}

int bf__rpc_dispatch_task(dm_in uint32 u32LinkID, dm_in const char *pcReqJson, dm_in size_t uReqLen,
                          dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                          dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = NULL;
  bf_task_ref_st stRef;
  int iRc = DM_OK;
  (void)pcReqJson;
  (void)uReqLen;
  if ((BF_RPC_TASK_DECISION_LIST == u32LinkID) || (BF_RPC_TASK_DECISION_CREATE == u32LinkID) ||
      (BF_RPC_TASK_DECISION_ANSWER == u32LinkID))
  {
    return bf__rpc_dispatch_task_decision(u32LinkID, pstRoot, pfDone, pvUser);
  }
  pstW = bf__task_alloc_wrap(pfDone, pvUser);
  if (NULL == pstW)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }

  switch (u32LinkID)
  {
  case BF_RPC_TASK_LIST:
    iRc = bf__rpc_task_list(pstRoot, pstW);
    break;
  case BF_RPC_TASK_CREATE:
  case BF_RPC_TASK_UPDATE:
    iRc = bf__rpc_task_create_update(u32LinkID, pstRoot, pstW);
    break;
  case BF_RPC_TASK_SUBMIT:
  {
    char *pcMetrics = NULL;
    char *pcBlind = NULL;
    bool_t bHasM = DM_FALSE;
    bool_t bHasB = DM_FALSE;
    bf__rpc_parse_task_ref(pstRoot, &stRef);
    iRc = bf__rpc_dup_subjson(pstRoot, "raw_metrics", BF_TASK_RAW_METRICS_MAX, DM_JSON_OBJ, &bHasM,
                              &pcMetrics);
    if (DM_OK == iRc)
    {
      iRc = bf__rpc_dup_subjson(pstRoot, "blindspots", BF_TASK_BLINDSPOTS_MAX, DM_JSON_ARR, &bHasB,
                                &pcBlind);
    }
    if (DM_OK == iRc)
    {
      const char *pcNote =
          dm_json_str(pstRoot, "/note", dm_json_str(pstRoot, "/submit_note", NULL));
      bool_t bFwdHandled = DM_FALSE;
      iRc = bf__task_submit_try_fwd_primary(&stRef, pcNote, pcMetrics, pcBlind, pstW, &bFwdHandled);
      if (DM_FALSE == bFwdHandled)
        iRc = bf_task_submit_structured(&stRef, pcNote, pcMetrics, pcBlind, bf__task_on_rc, pstW);
    }
    dm_json_free(pcMetrics);
    dm_json_free(pcBlind);
    break;
  }
  case BF_RPC_TASK_ACCEPT:
    bf__rpc_parse_task_ref(pstRoot, &stRef);
    iRc = bf_task_accept_ex(&stRef, bf__task_on_accept, pstW);
    break;
  case BF_RPC_TASK_REJECT:
    bf__rpc_parse_task_ref(pstRoot, &stRef);
    iRc = bf_task_reject_ex(&stRef, dm_json_str(pstRoot, "/reason", ""), bf__task_on_reject, pstW);
    break;
  case BF_RPC_TASK_PAUSE:
    iRc = bf_task_pause(dm_json_str(pstRoot, "/scope", dm_json_str(pstRoot, "/scope_type", "")),
                        dm_json_str(pstRoot, "/scope_id", ""), dm_json_int(pstRoot, "/proj_id", 0),
                        dm_json_str(pstRoot, "/reason", NULL),
                        dm_json_bool(pstRoot, "/cancel_active_turn", DM_TRUE), bf__task_on_pause,
                        pstW);
    break;
  case BF_RPC_TASK_RESUME:
    iRc = bf_task_resume(dm_json_str(pstRoot, "/scope", dm_json_str(pstRoot, "/scope_type", "")),
                         dm_json_str(pstRoot, "/scope_id", ""), dm_json_int(pstRoot, "/proj_id", 0),
                         bf__task_on_rc, pstW);
    break;
  case BF_RPC_TASK_SCHEDULE_LIST:
    iRc = bf_task_schedule_list(dm_json_int(pstRoot, "/proj_id", 0),
                                dm_json_int(pstRoot, "/bot_id", 0), bf__task_on_sched_list, pstW);
    break;
  case BF_RPC_TASK_SCHEDULE_UPSERT:
    iRc = bf__task_handle_sched_upsert(pstRoot, pstW);
    break;
  case BF_RPC_TASK_SCHEDULE_DELETE:
    iRc = bf__task_handle_sched_delete_fwd(pstRoot, pstW, bf__task_on_rc);
    break;
  case BF_RPC_TASK_BATCH_CREATE:
    iRc = bf__task_handle_batch_create(pstRoot, pstW);
    break;
  case BF_RPC_TASK_UTILIZATION_WHITELIST_SET:
  {
    extern int bf__rpc_dispatch_task_util_wl_set(dm_in const dm_json_val_t *pstRootArg,
                                                 dm_io bf__rpc_async_wrap_st *pstWrap);
    iRc = bf__rpc_dispatch_task_util_wl_set(pstRoot, pstW);
    break;
  }
  case BF_RPC_TASK_CANCEL:
  {
    extern int bf__rpc_dispatch_task_cancel(dm_in const dm_json_val_t *pstRootArg,
                                            dm_io bf__rpc_async_wrap_st *pstWrap);
    iRc = bf__rpc_dispatch_task_cancel(pstRoot, pstW);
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
