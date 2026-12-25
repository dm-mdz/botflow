/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_task.c
 * @brief   L4 Local RPC 任务看板、并行批次、决策与定时日程（B3）分发器。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.task"

#include "bf_rpc_priv.h"
#include "biz/task/bf_biz_task.h"
#include "common/bf_dfx_log.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

static void bf__task_on_rc(dm_in int iRc, dm_io void *pvUser)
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

static void bf__task_append_item_json(dm_io bf_jbuf_st *pstB, dm_in const bf_task_item_st *pstT,
                                      dm_in bool_t bCompact)
{
  bf__jbuf_append(pstB, "{");
  bf__jbuf_kv_i64(pstB, DM_FALSE, "id", pstT->i64ID);
  bf__jbuf_kv_str(pstB, DM_TRUE, "task_uid", pstT->acTaskUID);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "proj_id", pstT->i64ProjID);
  if (DM_TRUE == bCompact)
  {
    if (0 != pstT->i64BatchID)
      bf__jbuf_kv_i64(pstB, DM_TRUE, "batch_id", pstT->i64BatchID);
    if (0 != pstT->i64UpstreamID)
      bf__jbuf_kv_i64(pstB, DM_TRUE, "upstream_id", pstT->i64UpstreamID);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "bot_id", pstT->i64AssigneeBotID);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "assignee_bot_id", pstT->i64AssigneeBotID);
    bf__jbuf_kv_str(pstB, DM_TRUE, "stage", pstT->acStage);
    bf__jbuf_kv_str(pstB, DM_TRUE, "title", pstT->acTitle);
    bf__jbuf_kv_str(pstB, DM_TRUE, "status", pstT->acStatus);
    if (0 != pstT->i32ProgressPct)
      bf__jbuf_kv_i64(pstB, DM_TRUE, "progress_pct", (int64)pstT->i32ProgressPct);
    if ('\0' != pstT->acRejectReason[0])
      bf__jbuf_kv_str(pstB, DM_TRUE, "reject_reason", pstT->acRejectReason);
    if (0 != pstT->i32RejectCount)
      bf__jbuf_kv_i64(pstB, DM_TRUE, "reject_count", (int64)pstT->i32RejectCount);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "created_ms", pstT->i64CreatedMs);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "updated_ms", pstT->i64UpdatedMs);
    bf__jbuf_kv_bool(pstB, DM_TRUE, "paused", pstT->bPaused);
    if ('\0' != pstT->acPauseReason[0])
      bf__jbuf_kv_str(pstB, DM_TRUE, "pause_reason", pstT->acPauseReason);
    bf__jbuf_append(pstB, "}");
    return;
  }
  bf__jbuf_kv_i64(pstB, DM_TRUE, "batch_id", pstT->i64BatchID);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "upstream_id", pstT->i64UpstreamID);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "bot_id", pstT->i64AssigneeBotID);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "assignee_bot_id", pstT->i64AssigneeBotID);
  bf__jbuf_kv_str(pstB, DM_TRUE, "stage", pstT->acStage);
  bf__jbuf_kv_str(pstB, DM_TRUE, "title", pstT->acTitle);
  bf__jbuf_kv_str(pstB, DM_TRUE, "desc", pstT->acDesc);
  bf__jbuf_kv_str(pstB, DM_TRUE, "accept_criteria", pstT->acAcceptCriteria);
  bf__jbuf_kv_str(pstB, DM_TRUE, "status", pstT->acStatus);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "progress_pct", (int64)pstT->i32ProgressPct);
  bf__jbuf_kv_str(pstB, DM_TRUE, "submit_note", pstT->acSubmitNote);
  bf__jbuf_kv_str(pstB, DM_TRUE, "reject_reason", pstT->acRejectReason);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "reject_count", (int64)pstT->i32RejectCount);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "created_ms", pstT->i64CreatedMs);
  bf__jbuf_kv_i64(pstB, DM_TRUE, "updated_ms", pstT->i64UpdatedMs);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "paused", pstT->bPaused);
  bf__jbuf_kv_str(pstB, DM_TRUE, "pause_reason", pstT->acPauseReason);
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
  bf__jbuf_kv_u64(&stB, DM_TRUE, "limit", (uint64)pstRes->u32Limit);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "offset", (uint64)pstRes->u32Offset);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "compact", pstRes->bCompact);
  bf__jbuf_append(&stB, ",\"counts_by_status\":{");
  bf__jbuf_kv_u64(&stB, DM_FALSE, "todo", (uint64)pstRes->u32TodoCount);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "doing", (uint64)pstRes->u32DoingCount);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "review", (uint64)pstRes->u32ReviewCount);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "blocked", (uint64)pstRes->u32BlockedCount);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "done", (uint64)pstRes->u32DoneTotalCount);
  bf__jbuf_append(&stB, "}}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__task_on_create(dm_in int iRc, dm_in const bf_task_create_res_st *pstRes,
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
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstT))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "id", pstT->i64ID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "task_uid", pstT->acTaskUID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "proj_id", pstT->i64ProjID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "batch_id", pstT->i64BatchID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "upstream_id", pstT->i64UpstreamID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "bot_id", pstT->i64AssigneeBotID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "assignee_bot_id", pstT->i64AssigneeBotID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "stage", pstT->acStage);
  bf__jbuf_kv_str(&stB, DM_TRUE, "title", pstT->acTitle);
  bf__jbuf_kv_str(&stB, DM_TRUE, "desc", pstT->acDesc);
  bf__jbuf_kv_str(&stB, DM_TRUE, "accept_criteria", pstT->acAcceptCriteria);
  bf__jbuf_kv_str(&stB, DM_TRUE, "status", pstT->acStatus);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "progress_pct", (int64)pstT->i32ProgressPct);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "updated_ms", pstT->i64UpdatedMs);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "paused", pstT->bPaused);
  bf__jbuf_kv_str(&stB, DM_TRUE, "pause_reason", pstT->acPauseReason);
  bf__jbuf_append(&stB, "}");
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
  {
    return;
  }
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
  {
    return;
  }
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
  bf__jbuf_kv_i64(&stB, DM_FALSE, "batch_id", pstR->i64BatchID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "batch_uid", pstR->acBatchUID);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "task_count", (uint64)pstR->u32TaskCount);
  bf__jbuf_append(&stB, "}");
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

static int bf__task_handle_batch_create(dm_in const dm_json_val_t *pstRoot,
                                        dm_io bf__rpc_async_wrap_st *pstW)
{
  bf_task_batch_create_req_st stReq;
  bf_task_batch_sub_req_st astSubs[BF_TASK_BATCH_ITEMS_MAX];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  char acPtr[48];

  memset(&stReq, 0, sizeof(stReq));
  memset(astSubs, 0, sizeof(astSubs));
  stReq.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  stReq.pcTitle = dm_json_str(pstRoot, "/title", "");
  stReq.pcMode = dm_json_str(pstRoot, "/mode", "ALL");
  stReq.i32QuorumCnt = (int32)dm_json_int(pstRoot, "/quorum_cnt", 0);
  stReq.i64WakeupBotID = dm_json_int(pstRoot, "/wakeup_bot_id", 0);
  stReq.u32TimeoutSec = (uint32)dm_json_u64(pstRoot, "/timeout_sec", 0u);
  for (u32I = 0u; u32I < BF_TASK_BATCH_ITEMS_MAX; u32I++)
  {
    const char *pcT = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/tasks/%u/title", (unsigned)u32I);
    pcT = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcT)
    {
      break;
    }
    astSubs[u32Cnt].pcTitle = pcT;
    (void)snprintf(acPtr, sizeof(acPtr), "/tasks/%u/bot_id", (unsigned)u32I);
    astSubs[u32Cnt].i64AssigneeBotID = dm_json_int(pstRoot, acPtr, 0);
    if (astSubs[u32Cnt].i64AssigneeBotID <= 0)
    {
      (void)snprintf(acPtr, sizeof(acPtr), "/tasks/%u/assignee_bot_id", (unsigned)u32I);
      astSubs[u32Cnt].i64AssigneeBotID = dm_json_int(pstRoot, acPtr, 0);
    }
    (void)snprintf(acPtr, sizeof(acPtr), "/tasks/%u/stage", (unsigned)u32I);
    astSubs[u32Cnt].pcStage = dm_json_str(pstRoot, acPtr, NULL);
    (void)snprintf(acPtr, sizeof(acPtr), "/tasks/%u/desc", (unsigned)u32I);
    astSubs[u32Cnt].pcDesc = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == astSubs[u32Cnt].pcDesc)
    {
      (void)snprintf(acPtr, sizeof(acPtr), "/tasks/%u/description", (unsigned)u32I);
      astSubs[u32Cnt].pcDesc = dm_json_str(pstRoot, acPtr, NULL);
    }
    (void)snprintf(acPtr, sizeof(acPtr), "/tasks/%u/accept_criteria", (unsigned)u32I);
    astSubs[u32Cnt].pcAcceptCriteria = dm_json_str(pstRoot, acPtr, NULL);
    u32Cnt++;
  }
  stReq.pstTasks = astSubs;
  stReq.u32TaskCount = u32Cnt;
  return bf_task_batch_create(&stReq, bf__task_on_batch_create, pstW);
}

static int bf__rpc_task_create_update(dm_in uint32 u32LinkID, dm_in const dm_json_val_t *pstRoot,
                                      dm_io bf__rpc_async_wrap_st *pstW)
{
  if (BF_RPC_TASK_CREATE == u32LinkID)
  {
    bf_task_create_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
    stReq.i64BatchID = dm_json_int(pstRoot, "/batch_id", 0);
    stReq.i64UpstreamID = dm_json_int(pstRoot, "/upstream_id", 0);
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
    return bf_task_create(&stReq, bf__task_on_create, pstW);
  }
  {
    bf_task_update_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.i64ID = dm_json_int(pstRoot, "/id", 0);
    if (DM_TRUE == bf__json_has_str(pstRoot, "/title"))
    {
      stReq.u32Mask |= BF_TASK_PATCH_TITLE;
      stReq.pcTitle = dm_json_str(pstRoot, "/title", "");
    }
    if (DM_TRUE == bf__json_has_str(pstRoot, "/desc"))
    {
      stReq.u32Mask |= BF_TASK_PATCH_DESC;
      stReq.pcDesc = dm_json_str(pstRoot, "/desc", "");
    }
    else if (DM_TRUE == bf__json_has_str(pstRoot, "/description"))
    {
      stReq.u32Mask |= BF_TASK_PATCH_DESC;
      stReq.pcDesc = dm_json_str(pstRoot, "/description", "");
    }
    if (DM_TRUE == bf__json_has_str(pstRoot, "/stage"))
    {
      stReq.u32Mask |= BF_TASK_PATCH_STAGE;
      stReq.pcStage = dm_json_str(pstRoot, "/stage", "");
    }
    if (DM_TRUE == bf__json_has_int(pstRoot, "/bot_id"))
    {
      stReq.u32Mask |= BF_TASK_PATCH_ASSIGNEE;
      stReq.i64AssigneeBotID = dm_json_int(pstRoot, "/bot_id", 0);
    }
    else if (DM_TRUE == bf__json_has_int(pstRoot, "/assignee_bot_id"))
    {
      stReq.u32Mask |= BF_TASK_PATCH_ASSIGNEE;
      stReq.i64AssigneeBotID = dm_json_int(pstRoot, "/assignee_bot_id", 0);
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
    return bf_task_update(&stReq, bf__task_on_item, pstW);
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
  {
    return DM_OK;
  }
  i64Val = dm_json_int(pstRoot, pcPtr, 0);
  if ((i64Val < 0) || ((DM_TRUE == bU32Cap) && (i64Val > (int64)UINT32_MAX)))
  {
    return DM_INVALID;
  }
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
  {
    u32DoneLim = (i64Val > (int64)BF_TASK_LIST_DONE_MAX) ? BF_TASK_LIST_DONE_MAX : (uint32)i64Val;
  }
  if (DM_OK != bf__rpc_parse_nonneg_i64(pstRoot, "/done_offset", DM_TRUE, &bHas, &i64Val))
    return DM_INVALID;
  u32DoneOff = (uint32)i64Val;
  if (DM_OK != bf__rpc_parse_nonneg_i64(pstRoot, "/limit", DM_FALSE, &bHas, &i64Val))
    return DM_INVALID;
  if (i64Val > 0)
  {
    u32Lim = (i64Val > (int64)BF_TASK_LIST_PAGE_MAX) ? BF_TASK_LIST_PAGE_MAX : (uint32)i64Val;
  }
  if (DM_OK != bf__rpc_parse_nonneg_i64(pstRoot, "/offset", DM_TRUE, &bHas, &i64Val))
    return DM_INVALID;
  u32Off = (uint32)i64Val;

  stOpts.pcStatusOpt = dm_json_str(pstRoot, "/status", NULL);
  bHasStatus =
      ((NULL != stOpts.pcStatusOpt) && ('\0' != stOpts.pcStatusOpt[0])) ? DM_TRUE : DM_FALSE;
  stOpts.bCompact = dm_json_bool(pstRoot, "/compact", DM_FALSE);
  if (stOpts.i64TaskID > 0)
  {
    stOpts.bBoardMode = DM_FALSE;
    stOpts.bIncludeDone = DM_TRUE;
  }
  else if ((DM_TRUE == bHasStatus) || (u32Lim > 0u) || (u32Off > 0u))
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
    bf__rpc_parse_task_ref(pstRoot, &stRef);
    iRc = bf_task_submit_ex(&stRef, dm_json_str(pstRoot, "/note", NULL), bf__task_on_rc, pstW);
    break;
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
    iRc = bf_task_schedule_delete(dm_json_int(pstRoot, "/id", 0), bf__task_on_rc, pstW);
    break;
  case BF_RPC_TASK_BATCH_CREATE:
    iRc = bf__task_handle_batch_create(pstRoot, pstW);
    break;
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
