/**
 ******************************************************************************
 * @file    bf_biz_task.h
 * @brief   B3 任务看板、并行批次、待定决策、定时日程与暂停态模块公开契约
 *          （独占 task_item / task_batch / task_decision / task_schedule / task_pause 五表）。
 ******************************************************************************
 */
#ifndef BF_BIZ_TASK_H
#define BF_BIZ_TASK_H

#include "svc/push/bf_svc_push.h"

#include <dm/db.h>
#include <dm/errno.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* B3 错误码常量（与 schema/rpc_api.json 及 04 册 §4 对齐，严禁反向依赖 L4 头） */
#ifndef BF_TASK_E_NOT_FOUND
#define BF_TASK_E_NOT_FOUND (-208001)
#endif
#ifndef BF_TASK_E_BAD_STATE
#define BF_TASK_E_BAD_STATE (-208002)
#endif
#ifndef BF_TASK_E_CYCLE
#define BF_TASK_E_CYCLE (-208003)
#endif
#ifndef BF_TASK_E_UPSTREAM_OPEN
#define BF_TASK_E_UPSTREAM_OPEN (-208004)
#endif
#ifndef BF_TASK_E_BATCH_CLOSED
#define BF_TASK_E_BATCH_CLOSED (-208005)
#endif
#ifndef BF_TASK_E_DECISION_CLOSED
#define BF_TASK_E_DECISION_CLOSED (-208006)
#endif
#ifndef BF_TASK_E_INTENT_IMMUTABLE
#define BF_TASK_E_INTENT_IMMUTABLE (-208007)
#endif

/* 业务硬边界常量（04 册 §3.3；BF-639 P0-14 存写上限与栈安全读预览上限解耦） */
#define BF_TASK_NOTE_MAX_BYTES 16384u
#define BF_TASK_DESC_MAX 16384u
#define BF_TASK_CRITERIA_MAX 4096u
#define BF_TASK_SHORT_NOTE_MAX_BYTES 4096u
#define BF_TASK_PAUSE_REASON_MAX 1024u
#define BF_TASK_TITLE_MAX 256u
#define BF_TASK_DAG_MAX_HOPS 64u
#define BF_TASK_SCHED_MIN_SEC 60u
#define BF_TASK_SCHED_MAX_SEC 31536000u
#define BF_TASK_BATCH_ITEMS_MAX 64u
#define BF_TASK_UNBLOCKED_MAX 128u
#define BF_TASK_UID_CAP 64u
#define BF_TASK_OPTS_JSON_CAP 8192u
#define BF_TASK_PROMPT_CAP 8192u
#define BF_TASK_WAKEUP_BODY_CAP 16384u
#define BF_TASK_VERBATIM_INTENT_MAX 8192u
#define BF_TASK_REF_FILES_MAX_ITEMS 8u
#define BF_TASK_REF_FILE_MAX_BYTES 256u
#define BF_TASK_REF_FILES_JSON_MAX 2048u
#define BF_TASK_RAW_METRICS_MAX 4096u
#define BF_TASK_BLINDSPOTS_MAX 4096u
#define BF_TASK_BATCH_ROLLUP_CAP 12288u

/* 读结构体栈安全预览上限（严禁作为写回 DB 的来源，确保 sizeof(bf_task_item_st) <= 12.5KB） */
#define BF_TASK_ITEM_PREVIEW_DESC_CAP 4096u
#define BF_TASK_ITEM_PREVIEW_CRITERIA_CAP 2048u
#define BF_TASK_ITEM_PREVIEW_NOTE_CAP 4096u
#define BF_TASK_ITEM_PREVIEW_SHORT_CAP 1024u
#define BF_TASK_ITEM_PREVIEW_PAUSE_CAP 512u

/* BF-684 任务列表分页与紧凑裁剪硬边界 */
#define BF_TASK_LIST_DONE_DEFAULT 20u
#define BF_TASK_LIST_DONE_MAX 200u
#define BF_TASK_LIST_ACTIVE_MAX 500u
#define BF_TASK_LIST_PAGE_DEFAULT 50u
#define BF_TASK_LIST_PAGE_MAX 200u
#define BF_TASK_COMPACT_REASON_MAX 256u

#define BF_TASK_DEFAULT_DECISION_OPTS                                                              \
  "[{\"key\":\"approve\",\"label\":\"同意\",\"recommended\":true},"                                \
  "{\"key\":\"reject\",\"label\":\"拒绝\",\"recommended\":false}]"

/* 任务更新掩码 */
#define BF_TASK_PATCH_TITLE (1u << 0u)
#define BF_TASK_PATCH_STAGE (1u << 1u)
#define BF_TASK_PATCH_ASSIGNEE (1u << 2u)
#define BF_TASK_PATCH_UPSTREAM (1u << 3u)
#define BF_TASK_PATCH_STATUS (1u << 4u)
#define BF_TASK_PATCH_PROGRESS (1u << 5u)
#define BF_TASK_PATCH_DESC (1u << 6u)
#define BF_TASK_PATCH_CRITERIA (1u << 7u)
#define BF_TASK_PATCH_PARENT (1u << 8u)
#define BF_TASK_PATCH_VERBATIM_INTENT (1u << 9u)
#define BF_TASK_PATCH_REF_FILES (1u << 10u)

typedef enum bf_task_status
{
  BF_TASK_TODO = 0,
  BF_TASK_DOING = 1,
  BF_TASK_REVIEW = 2,
  BF_TASK_ACCEPTED = 3,
  BF_TASK_BLOCKED = 4,
  BF_TASK_CANCELLED = 5
} bf_task_status_et;

typedef struct bf_task_item
{
  int64 i64ID;
  char acTaskUID[BF_TASK_UID_CAP];
  int64 i64ProjID;
  int64 i64BatchID;
  int64 i64UpstreamID;
  int64 i64AssigneeBotID;
  char acStage[128];
  char acTitle[256];
  char acDesc[BF_TASK_ITEM_PREVIEW_DESC_CAP + 1u];
  char acAcceptCriteria[BF_TASK_ITEM_PREVIEW_CRITERIA_CAP];
  char acStatus[16];
  int32 i32ProgressPct;
  char acSubmitNote[BF_TASK_ITEM_PREVIEW_NOTE_CAP];
  char acRejectReason[BF_TASK_ITEM_PREVIEW_SHORT_CAP];
  int32 i32RejectCount;
  int64 i64CreatedMs;
  int64 i64UpdatedMs;
  /* 联查 task_pause 返回的真实持久化暂停状态 */
  bool_t bPaused;
  char acPauseReason[BF_TASK_ITEM_PREVIEW_PAUSE_CAP];
  int64 i64CreatorBotID; /* 派发方 Bot ID（0 = 历史数据/人类，回退 manager_bot_id） */
  int64 i64ParentTaskID; /* 结构化父任务 ID（正交于 DAG upstream_id） */
  /* BF-921 按需堆字段（仅非空时分配，保持 sizeof(bf_task_item_st) <= 12.5KB） */
  char *pcVerbatimIntent;
  char *pcRefFilesJson;
  char *pcRawMetricsJson;
  char *pcBlindspotsJson;
} bf_task_item_st;

typedef struct bf_task_batch
{
  int64 i64ID;
  char acBatchUID[BF_TASK_UID_CAP];
  int64 i64ProjID;
  char acTitle[256];
  char acMode[16]; /* "ALL" | "QUORUM" */
  int32 i32QuorumCnt;
  int32 i32TotalCnt;
  int32 i32DoneCnt;
  int64 i64WakeupBotID;
  int64 i64TimeoutMs;
  char acStatus[16]; /* "OPEN" | "DONE" | "TIMED_OUT" */
  int64 i64CreatedMs;
  int64 i64UpdatedMs;
} bf_task_batch_st;

typedef struct bf_task_decision
{
  int64 i64ID;
  char acDecisionUID[BF_TASK_UID_CAP];
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  char acTitle[256];
  char acContextText[2048];
  char acOptionsJson[BF_TASK_OPTS_JSON_CAP];
  bool_t bRequired;
  char acStatus[16]; /* "OPEN" | "ANSWERED" | "EXPIRED" */
  char acAnswerOpt[128];
  char acAnswerNote[BF_TASK_ITEM_PREVIEW_SHORT_CAP];
  char acM4TodoID[65];
  int64 i64ExpireMs;
  int64 i64CreatedMs;
  int64 i64UpdatedMs;
} bf_task_decision_st;

typedef struct bf_task_schedule
{
  int64 i64ID;
  char acSchedUID[BF_TASK_UID_CAP];
  int64 i64ProjID;
  int64 i64BotID;
  char acExpr[128];
  char acPrompt[BF_TASK_PROMPT_CAP];
  bool_t bEnabled;
  int64 i64LastRunMs;
  int64 i64NextRunMs;
  int64 i64CreatedMs;
  int64 i64UpdatedMs;
  char acTimezone[64];
  char acLastStatus[32];
  char acLastError[256];
  uint32 u32RunCount;
  uint32 u32SkipCount;
} bf_task_schedule_st;

/* 跨模块解耦回调钩子（供 B2/L4 注入，绝不直接跨层/平级写表） */
typedef void (*bf_task_on_dispatched_fn)(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                                         dm_in int64 i64AssigneeBotID, dm_in const char *pcTitle,
                                         dm_io void *pvUser);
typedef void (*bf_task_on_submitted_fn)(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                                        dm_in int64 i64AssigneeBotID,
                                        dm_in const char *pcSubmitNote, dm_io void *pvUser);
typedef void (*bf_task_on_rejected_fn)(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                                       dm_in int64 i64AssigneeBotID, dm_in const char *pcReason,
                                       dm_in int32 i32RejectCount, dm_io void *pvUser);
typedef void (*bf_task_on_batch_done_fn)(dm_in int64 i64BatchID, dm_in int64 i64ProjID,
                                         dm_in int64 i64WakeupBotID, dm_in bool_t bTimedOut,
                                         dm_in int32 i32DoneCnt, dm_in int32 i32TotalCnt,
                                         dm_io void *pvUser);
typedef void (*bf_task_on_decision_resolved_fn)(dm_in int64 i64DecisionID, dm_in int64 i64ProjID,
                                                dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                                dm_in const char *pcAnswerOpt,
                                                dm_in const char *pcAnswerNote,
                                                dm_in bool_t bExpired, dm_io void *pvUser);
typedef void (*bf_task_on_schedule_fire_fn)(dm_in int64 i64SchedID, dm_in int64 i64ProjID,
                                            dm_in int64 i64BotID, dm_in const char *pcPrompt,
                                            dm_in bool_t bRunNow, dm_io void *pvUser);
typedef void (*bf_task_on_schedule_fire_slot_fn)(dm_in int64 i64SchedID, dm_in int64 i64ProjID,
                                                 dm_in int64 i64BotID, dm_in const char *pcPrompt,
                                                 dm_in bool_t bRunNow, dm_in int64 i64SlotMs,
                                                 dm_io void *pvUser);
typedef int64 (*bf_task_cancel_active_turn_fn)(dm_in int64 i64BotID, dm_io void *pvUser);
typedef void (*bf_task_on_resumed_fn)(dm_in const char *pcScopeType, dm_in const char *pcScopeID,
                                      dm_in int64 i64ProjID, dm_io void *pvUser);
typedef void (*bf_task_on_dispatched_detail_fn)(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                                                dm_in int64 i64AssigneeBotID,
                                                dm_in const char *pcTitle, dm_in const char *pcDesc,
                                                dm_in const char *pcAcceptCriteria,
                                                dm_io void *pvUser);
typedef void (*bf_task_on_batch_review_ready_fn)(dm_in int64 i64BatchID, dm_in int64 i64ProjID,
                                                 dm_in int64 i64WakeupBotID,
                                                 dm_in int32 i32ReviewCnt, dm_in int32 i32TotalCnt,
                                                 dm_in const char *pcSummary, dm_io void *pvUser);
typedef bool_t (*bf_task_is_bot_busy_fn)(dm_in int64 i64BotID, dm_io void *pvUser);
typedef bool_t (*bf_task_is_bot_making_progress_fn)(dm_in int64 i64BotID, dm_io void *pvUser);

typedef struct bf_biz_task_hooks
{
  bf_task_on_dispatched_fn pfOnTaskDispatched;
  bf_task_on_submitted_fn pfOnTaskSubmitted;
  bf_task_on_rejected_fn pfOnTaskRejected;
  bf_task_on_batch_done_fn pfOnBatchDone;
  bf_task_on_decision_resolved_fn pfOnDecisionResolved;
  bf_task_on_schedule_fire_fn pfOnScheduleFire;
  bf_task_cancel_active_turn_fn pfCancelActiveTurn;
  bf_task_on_resumed_fn pfOnResumed;
  void *pvUser;
  bf_task_on_dispatched_detail_fn pfOnTaskDispatchedDetail;
  bf_task_on_batch_review_ready_fn pfOnBatchReviewReady;
  bf_task_is_bot_busy_fn pfIsBotBusy;
  bf_task_is_bot_making_progress_fn pfIsBotMakingProgress;
  bf_task_on_schedule_fire_slot_fn pfOnScheduleFireSlot;
} bf_biz_task_hooks_st;

/* 请求与响应结构体 */
typedef struct bf_task_list_filter
{
  int64 i64ProjID;
  const char *pcStatus;
  int64 i64AssigneeBotID;
  int64 i64BatchID;
} bf_task_list_filter_st;

typedef struct bf_task_list_opts
{
  int64 i64ProjID;
  const char *pcStatusOpt;
  const char *pcStatusGroupOpt; /* BF-663: "" | "active" | "archived" | "all" */
  int64 i64AssigneeBotID;
  int64 i64BatchID;
  bool_t bIncludeDone;
  uint32 u32Limit;
  uint32 u32Offset;
  int64 i64TaskID;
  bool_t bBoardMode;
  bool_t bCompact;
  bool_t bUnpaginated;
  uint32 u32DoneLimit;
  uint32 u32DoneOffset;
  int64 i64UpdatedAfterMs;   /* BF-663: >0 filters updated_ms > cursor */
  bool_t bHasUpdatedAfterMs; /* BF-663: explicit cursor pagination mode */
} bf_task_list_opts_st;

typedef struct bf_task_pause_scope
{
  char acScopeType[16];
  char acScopeID[128];
  char acScopeUID[128];
  char acProjUID[64];
  int64 i64ProjID;
  char acReason[512];
  int64 i64PausedMs;
} bf_task_pause_scope_st;

typedef struct bf_task_list_res
{
  bf_task_item_st *pstItems;
  uint32 u32Count;
  uint32 u32TotalCount;
  uint32 u32Limit;
  uint32 u32Offset;
  bool_t bHasMore;
  bf_task_pause_scope_st *pstPausedScopes;
  uint32 u32PausedScopeCount;
  uint32 u32ActiveCount;
  uint32 u32DoneTotalCount;
  uint32 u32DoneReturned;
  uint32 u32DoneLimit;
  uint32 u32DoneOffset;
  bool_t bHasMoreDone;
  bool_t bCompact;
  uint32 u32TodoCount;
  uint32 u32DoingCount;
  uint32 u32ReviewCount;
  uint32 u32BlockedCount;
  uint32 u32CancelledCount;
  int64 i64NextCursorMs; /* BF-663: next updated_after_ms cursor when has_more is true */
  bool_t bHasUtilization;
  char acUtilizationJson[8192];
} bf_task_list_res_st;

typedef struct bf_task_cancel_res
{
  int64 i64ID;
  char acTaskUID[BF_TASK_UID_CAP];
  bool_t bBatchDone;
  bool_t bAlreadyCancelled;
} bf_task_cancel_res_st;

typedef void (*bf_task_cancel_cb)(dm_in int iRc, dm_in const bf_task_cancel_res_st *pstRes,
                                  dm_io void *pvUser);

typedef struct bf_task_create_req
{
  int64 i64ProjID;
  int64 i64BatchID;
  int64 i64UpstreamID;
  int64 i64AssigneeBotID;
  const char *pcStage;
  const char *pcTitle;
  const char *pcDesc;
  const char *pcAcceptCriteria;
  int64 i64CreatorBotID; /* 可选：派发方 Bot ID（工头或一级项目管理），0 表示未指定 */
  int64 i64ParentTaskID;
  const char *pcParentTaskUIDOpt;
  const char *pcVerbatimIntent;
  const char *pcRefFilesJson;
} bf_task_create_req_st;

typedef struct bf_task_create_res
{
  int64 i64ID;
  char acTaskUID[BF_TASK_UID_CAP];
  char acStatus[16];
} bf_task_create_res_st;

typedef struct bf_task_update_req
{
  uint32 u32Mask;
  int64 i64ID;
  const char *pcTitle;
  const char *pcStage;
  int64 i64AssigneeBotID;
  int64 i64UpstreamID;
  const char *pcStatus;
  int32 i32ProgressPct;
  const char *pcDesc;
  const char *pcAcceptCriteria;
  int64 i64ParentTaskID;
  const char *pcParentTaskUIDOpt;
  const char *pcVerbatimIntent;
  const char *pcRefFilesJson;
} bf_task_update_req_st;

typedef struct bf_task_accept_res
{
  int64 i64ID;
  uint32 u32UnblockedCount;
  int64 ai64UnblockedIDs[BF_TASK_UNBLOCKED_MAX];
  bool_t bBatchDone;
  int64 i64BatchID;
} bf_task_accept_res_st;

typedef struct bf_task_reject_res
{
  int64 i64ID;
  int32 i32RejectCount;
  char acStatus[16];
} bf_task_reject_res_st;

typedef struct bf_task_batch_sub_req
{
  const char *pcTitle;
  int64 i64AssigneeBotID;
  const char *pcStage;
  const char *pcDesc;
  const char *pcAcceptCriteria;
  const char *pcAssigneeBotUIDOpt;
} bf_task_batch_sub_req_st;

typedef struct bf_task_batch_create_req
{
  int64 i64ProjID;
  const char *pcTitle;
  const char *pcMode; /* "ALL" | "QUORUM" */
  int32 i32QuorumCnt;
  int64 i64WakeupBotID;
  uint32 u32TimeoutSec;
  const bf_task_batch_sub_req_st *pstTasks;
  uint32 u32TaskCount;
  int64 i64CreatorBotID; /* 可选：批次派发方 Bot ID（0 表示沿用 wakeup_bot_id / manager） */
  const char *pcProjUIDOpt;
  const char *pcWakeupBotUIDOpt;
  const char *pcCreatorBotUIDOpt;
  int64 i64ParentTaskID;
  const char *pcParentTaskUIDOpt;
  const char *pcVerbatimIntent;
  const char *pcRefFilesJson;
} bf_task_batch_create_req_st;

typedef struct bf_task_batch_create_res
{
  int64 i64BatchID;
  char acBatchUID[BF_TASK_UID_CAP];
  uint32 u32TaskCount;
  int64 ai64TaskIDs[BF_TASK_BATCH_ITEMS_MAX];
  char aacTaskUIDs[BF_TASK_BATCH_ITEMS_MAX][BF_TASK_UID_CAP];
} bf_task_batch_create_res_st;

typedef struct bf_task_decision_create_req
{
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  const char *pcTitle;
  const char *pcContextText;
  const char *pcOptionsJson;
  bool_t bRequired;
  uint32 u32ExpireSec;
} bf_task_decision_create_req_st;

typedef struct bf_task_decision_create_res
{
  int64 i64ID;
  char acDecisionUID[BF_TASK_UID_CAP];
  char acM4TodoID[65];
  int64 i64ExpireMs;
} bf_task_decision_create_res_st;

typedef struct bf_task_decision_list_res
{
  bf_task_decision_st *pstItems;
  uint32 u32Count;
} bf_task_decision_list_res_st;

typedef struct bf_task_schedule_upsert_req
{
  int64 i64ID; /* 0=新建，>0=更新 */
  int64 i64ProjID;
  int64 i64BotID;
  const char *pcExpr;
  const char *pcPrompt;
  bool_t bEnabled;
  bool_t bRunNow;
  const char *pcTimezone;
} bf_task_schedule_upsert_req_st;

typedef struct bf_task_schedule_upsert_res
{
  int64 i64ID;
  char acSchedUID[BF_TASK_UID_CAP];
  int64 i64NextRunMs;
  bool_t bTriggeredNow;
} bf_task_schedule_upsert_res_st;

typedef struct bf_task_schedule_list_res
{
  bf_task_schedule_st *pstItems;
  uint32 u32Count;
} bf_task_schedule_list_res_st;

typedef struct bf_task_ref
{
  int64 i64TaskID;          /* 可选：行号（本地或主库）；pcTaskUID 非空时优先用 UID */
  const char *pcTaskUID;    /* 可选（跨机权威主键）：全局唯一 task_uid */
  const char *pcProjUIDOpt; /* 可选（跨机强校验）：非空时强校验归属项目 proj_uid */
  int64 i64ProjIDOpt;       /* 可选（本机强校验）：>0 时强校验归属 proj_id */
} bf_task_ref_st;

typedef void (*bf_task_uid_lookup_cb)(dm_in int iRc, dm_in const char *pcTaskUID,
                                      dm_in const char *pcProjUID, dm_io void *pvUser);
typedef void (*bf_task_sched_uid_lookup_cb)(dm_in int iRc, dm_in int64 i64SchedID,
                                            dm_in const char *pcSchedUID, dm_in int64 i64ProjID,
                                            dm_in const char *pcProjUID, dm_io void *pvUser);

typedef struct bf_task_pause_res
{
  int64 i64CancelledTurnID;
} bf_task_pause_res_st;

/* 异步回调类型 */
typedef void (*bf_task_op_cb)(dm_in int iRc, dm_io void *pvUser);
typedef void (*bf_task_list_cb)(dm_in int iRc, dm_in const bf_task_list_res_st *pstRes,
                                dm_io void *pvUser);
typedef void (*bf_task_create_cb)(dm_in int iRc, dm_in const bf_task_create_res_st *pstRes,
                                  dm_io void *pvUser);
typedef void (*bf_task_item_cb)(dm_in int iRc, dm_in const bf_task_item_st *pstTask,
                                dm_io void *pvUser);
typedef void (*bf_task_accept_cb)(dm_in int iRc, dm_in const bf_task_accept_res_st *pstRes,
                                  dm_io void *pvUser);
typedef void (*bf_task_reject_cb)(dm_in int iRc, dm_in const bf_task_reject_res_st *pstRes,
                                  dm_io void *pvUser);
typedef void (*bf_task_batch_create_cb)(dm_in int iRc,
                                        dm_in const bf_task_batch_create_res_st *pstRes,
                                        dm_io void *pvUser);
typedef void (*bf_task_batch_get_cb)(dm_in int iRc, dm_in const bf_task_batch_st *pstBatch,
                                     dm_io void *pvUser);
typedef void (*bf_task_decision_create_cb)(dm_in int iRc,
                                           dm_in const bf_task_decision_create_res_st *pstRes,
                                           dm_io void *pvUser);
typedef void (*bf_task_decision_list_cb)(dm_in int iRc,
                                         dm_in const bf_task_decision_list_res_st *pstRes,
                                         dm_io void *pvUser);
typedef void (*bf_task_schedule_upsert_cb)(dm_in int iRc,
                                           dm_in const bf_task_schedule_upsert_res_st *pstRes,
                                           dm_io void *pvUser);
typedef void (*bf_task_schedule_list_cb)(dm_in int iRc,
                                         dm_in const bf_task_schedule_list_res_st *pstRes,
                                         dm_io void *pvUser);
typedef void (*bf_task_pause_cb)(dm_in int iRc, dm_in const bf_task_pause_res_st *pstRes,
                                 dm_io void *pvUser);

/* ======================== 生命周期管理 ======================== */

int bf_biz_task_init(dm_in const bf_biz_task_hooks_st *pstHooks);
void bf_task_set_bot_progress_hook(dm_in bf_task_is_bot_making_progress_fn pfFn,
                                   dm_io void *pvUser);
int bf_biz_task_init_with_defaults(dm_in bf_task_cancel_active_turn_fn pfCancelActiveTurn,
                                   dm_io void *pvUser);
void bf_biz_task_fini(void);

/* ======================== 同步公开 C 接口（04 册 §3.3，主线程 0 DB 阻塞） ========================
 */

bool_t bf_task_is_bot_paused(dm_in int64 i64BotID, dm_out char *pcReason, dm_in size_t uCap);
bool_t bf_task_is_task_paused(dm_in int64 i64TaskID, dm_out char *pcReason, dm_in size_t uCap);
bool_t bf_task_is_stage_paused(dm_in int64 i64ProjID, dm_in const char *pcStage,
                               dm_out char *pcReason, dm_in size_t uCap);
bool_t bf_task_is_proj_paused(dm_in int64 i64ProjID, dm_out char *pcReason, dm_in size_t uCap);
int bf_task_sched_reload_primary(void);
void bf_task_sched_on_proj_archived(dm_in int64 i64ProjID);

/* 5 段 Cron / every:<N>s 表达式校验与下次触发 UTC 毫秒计算（纯内存跨平台） */
int bf_task_sched_validate_expr(dm_in const char *pcExpr, dm_in int64 i64NowMs,
                                dm_out int64 *pi64NextRunMs, dm_out uint32 *pu32IntervalSec);
int bf_task_sched_validate_expr_tz(dm_in const char *pcExpr, dm_in const char *pcTimezone,
                                   dm_in int64 i64NowMs, dm_out int64 *pi64NextRunMs,
                                   dm_out uint32 *pu32IntervalSec);

/* ======================== 异步任务与并行批次 API ======================== */

int bf_task_list_ex(dm_in const bf_task_list_opts_st *pstOpts, dm_in bf_task_list_cb pfDone,
                    dm_io void *pvUser);
static inline int bf_task_list(dm_in const bf_task_list_filter_st *pstFilter,
                               dm_in bf_task_list_cb pfDone, dm_io void *pvUser)
{
  bf_task_list_opts_st stOpts = {0};
  stOpts.bIncludeDone = DM_TRUE;
  stOpts.bUnpaginated = DM_TRUE;
  if (NULL != pstFilter)
  {
    stOpts.i64ProjID = pstFilter->i64ProjID;
    stOpts.pcStatusOpt = pstFilter->pcStatus;
    stOpts.i64AssigneeBotID = pstFilter->i64AssigneeBotID;
    stOpts.i64BatchID = pstFilter->i64BatchID;
  }
  return bf_task_list_ex(&stOpts, pfDone, pvUser);
}
int bf_task_create(dm_in const bf_task_create_req_st *pstReq, dm_in bf_task_create_cb pfDone,
                   dm_io void *pvUser);
int bf_task_update(dm_in const bf_task_update_req_st *pstReq, dm_in bf_task_item_cb pfDone,
                   dm_io void *pvUser);
int bf_task_submit(dm_in int64 i64TaskID, dm_in const char *pcSubmitNote,
                   dm_in bf_task_op_cb pfDone, dm_io void *pvUser);
int bf_task_reject(dm_in int64 i64TaskID, dm_in const char *pcReason,
                   dm_in bf_task_reject_cb pfDone, dm_io void *pvUser);
int bf_task_submit_ex(dm_in const bf_task_ref_st *pstRef, dm_in const char *pcSubmitNote,
                      dm_in bf_task_op_cb pfDone, dm_io void *pvUser);
int bf_task_submit_structured(dm_in const bf_task_ref_st *pstRef, dm_in const char *pcSubmitNote,
                              dm_in const char *pcRawMetricsJson,
                              dm_in const char *pcBlindspotsJson, dm_in bf_task_op_cb pfDone,
                              dm_io void *pvUser);
void bf_task_item_fini_ext(dm_io bf_task_item_st *pstItem);
int bf_task_accept_ex(dm_in const bf_task_ref_st *pstRef, dm_in bf_task_accept_cb pfDone,
                      dm_io void *pvUser);
int bf_task_accept_by(dm_in const bf_task_ref_st *pstRef, dm_in int64 i64AcceptorBotID,
                      dm_in bf_task_accept_cb pfDone, dm_io void *pvUser);
static inline int bf_task_accept(dm_in int64 i64TaskID, dm_in bf_task_accept_cb pfDone,
                                 dm_io void *pvUser)
{
  bf_task_ref_st stRef = {i64TaskID, NULL, NULL, 0};
  return bf_task_accept_ex(&stRef, pfDone, pvUser);
}
int bf_task_reject_ex(dm_in const bf_task_ref_st *pstRef, dm_in const char *pcReason,
                      dm_in bf_task_reject_cb pfDone, dm_io void *pvUser);
int bf_task_cancel_ex(dm_in const bf_task_ref_st *pstRef, dm_in const char *pcReason,
                      dm_in bf_task_cancel_cb pfDone, dm_io void *pvUser);
static inline int bf_task_cancel(dm_in int64 i64TaskID, dm_in const char *pcReason,
                                 dm_in bf_task_cancel_cb pfDone, dm_io void *pvUser)
{
  bf_task_ref_st stRef = {i64TaskID, NULL, NULL, 0};
  return bf_task_cancel_ex(&stRef, pcReason, pfDone, pvUser);
}
int bf_task_lookup_uid_async(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                             dm_in bf_task_uid_lookup_cb pfDone, dm_io void *pvUser);
int bf_task_on_bot_turn_failed(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in int64 i64TurnID,
                               dm_in const char *pcErrCode, dm_in const char *pcReason);
void bf_task_on_push_state_change(dm_in int64 i64BotID, dm_in bf_bot_presence_state_et eOldState,
                                  dm_in bf_bot_presence_state_et eNewState,
                                  dm_in const char *pcErrorSummary, dm_io void *pvUser);
void bf_task_stall_configure(dm_in uint64 u64IdleMinMs, dm_in uint64 u64DedupMs);
int bf_task_stall_ensure_armed(void);
int bf_task_recover_boot_orphans(dm_in const int64 *pi64ResumedBots, dm_in uint32 u32ResumedCount);

int bf_task_batch_create(dm_in const bf_task_batch_create_req_st *pstReq,
                         dm_in bf_task_batch_create_cb pfDone, dm_io void *pvUser);
int bf_task_batch_sweep_timeouts(dm_in int64 i64NowMs, dm_in bf_task_op_cb pfDone,
                                 dm_io void *pvUser);

/* ======================== 异步决策、定时日程与暂停态 API ======================== */

int bf_task_decision_list(dm_in int64 i64ProjID, dm_in const char *pcStatus,
                          dm_in bf_task_decision_list_cb pfDone, dm_io void *pvUser);
int bf_task_decision_create(dm_in const bf_task_decision_create_req_st *pstReq,
                            dm_in bf_task_decision_create_cb pfDone, dm_io void *pvUser);
int bf_task_decision_answer(dm_in const char *pcDecisionUID, dm_in const char *pcAnswerOpt,
                            dm_in const char *pcAnswerNote, dm_in bf_task_op_cb pfDone,
                            dm_io void *pvUser);
int bf_task_decision_answer_from_m4(dm_in int64 i64DecisionIDOpt, dm_in const char *pcTodoIDOpt,
                                    dm_in const char *pcDecisionUIDOpt,
                                    dm_in const char *pcAnswerOpt, dm_in const char *pcAnswerNote,
                                    dm_in bf_task_op_cb pfDone, dm_io void *pvUser);
int bf_task_decision_sweep_expired(dm_in int64 i64NowMs, dm_in bf_task_op_cb pfDone,
                                   dm_io void *pvUser);

int bf_task_schedule_list(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                          dm_in bf_task_schedule_list_cb pfDone, dm_io void *pvUser);
int bf_task_schedule_upsert(dm_in const bf_task_schedule_upsert_req_st *pstReq,
                            dm_in bf_task_schedule_upsert_cb pfDone, dm_io void *pvUser);
int bf_task_schedule_delete_ex(dm_in int64 i64SchedID, dm_in const char *pcSchedUID,
                               dm_in int64 i64ExpectedProjID, dm_in const char *pcExpectedProjUID,
                               dm_in bf_task_op_cb pfDone, dm_io void *pvUser);
static inline int bf_task_schedule_delete_scoped(dm_in int64 i64SchedID,
                                                 dm_in int64 i64ExpectedProjID,
                                                 dm_in bf_task_op_cb pfDone, dm_io void *pvUser)
{
  return bf_task_schedule_delete_ex(i64SchedID, NULL, i64ExpectedProjID, NULL, pfDone, pvUser);
}
static inline int bf_task_schedule_delete(dm_in int64 i64SchedID, dm_in bf_task_op_cb pfDone,
                                          dm_io void *pvUser)
{
  return bf_task_schedule_delete_ex(i64SchedID, NULL, 0, NULL, pfDone, pvUser);
}
int bf_task_sched_lookup_uid_async(dm_in int64 i64SchedID, dm_in const char *pcSchedUID,
                                   dm_in int64 i64ExpectedProjID,
                                   dm_in bf_task_sched_uid_lookup_cb pfDone, dm_io void *pvUser);

int bf_task_pause(dm_in const char *pcScopeType, dm_in const char *pcScopeID, dm_in int64 i64ProjID,
                  dm_in const char *pcReason, dm_in bool_t bCancelActiveTurn,
                  dm_in bf_task_pause_cb pfDone, dm_io void *pvUser);
int bf_task_resume(dm_in const char *pcScopeType, dm_in const char *pcScopeID,
                   dm_in int64 i64ProjID, dm_in bf_task_op_cb pfDone, dm_io void *pvUser);

/* ======================== 全库备份导出与幂等导入（DB 线程回调） ======================== */

typedef struct bf_task_import_counts
{
  uint32 u32TaskBatches;
  uint32 u32Tasks;
  uint32 u32TaskDecisions;
  uint32 u32Schedules;
  uint32 u32TaskPauses;
  uint32 u32SkippedDups;
} bf_task_import_counts_st;

int bf_task_export_extra_db(dm_in dm_db_st *pstDb, dm_in bool_t bIncludeArchived,
                            dm_out char **ppcJsonFragOut);
int bf_task_import_extra_db(dm_in dm_db_st *pstDb, dm_in const char *pcSourceTag,
                            dm_in const char *pcPayloadJson, dm_in size_t uPayloadLen,
                            dm_out bf_task_import_counts_st *pstOut);
void bf_task_sched_rearm_async(void);

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_TASK_H */
