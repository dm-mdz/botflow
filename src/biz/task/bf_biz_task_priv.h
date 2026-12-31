/**
 ******************************************************************************
 * @file    bf_biz_task_priv.h
 * @brief   B3 任务看板、决策、定时与暂停模块内部私有声明。
 ******************************************************************************
 */
#ifndef BF_BIZ_TASK_PRIV_H
#define BF_BIZ_TASK_PRIV_H

#include "bf_biz_task.h"
#include "common/bf_common_util.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#define BF_TASK__TOPIC_TASK 7u
#define BF_TASK__TOPIC_TODO 8u
#define BF_TASK__TOPIC_BOT 2u

#define BF_TASK__PAUSE_CACHE_MAX 512u
#define BF_TASK__SCHED_CACHE_MAX 256u
#define BF_TASK__TIMEOUT_CACHE_MAX 256u

typedef struct bf__task_pause_ent
{
  bool_t bUsed;
  char acScopeType[16];
  char acScopeID[128];
  char acScopeUID[128];
  char acProjUID[64];
  int64 i64ProjID;
  int64 i64LocalTargetID;
  char acReason[BF_TASK_PAUSE_REASON_MAX + 1u];
  int64 i64PausedMs;
} bf__task_pause_ent_st;

typedef struct bf__task_sched_ent
{
  bool_t bUsed;
  int64 i64ID;
  char acSchedUID[BF_TASK_UID_CAP];
  int64 i64ProjID;
  int64 i64BotID;
  char acExpr[128];
  char acTimezone[64];
  char acPrompt[BF_TASK_PROMPT_CAP];
  bool_t bEnabled;
  int64 i64NextRunMs;
  int64 i64LastFiredSlotMs;
} bf__task_sched_ent_st;

typedef struct bf__task_timeout_ent
{
  bool_t bUsed;
  int64 i64ID;
  int64 i64ExpireMs;
  bool_t bExtendedOnce;
} bf__task_timeout_ent_st;

typedef struct bf__task_mgr
{
  bool_t bInited;
  bf_biz_task_hooks_st stHooks;
  void *pvProgressUser;
  int64 i64CurTaskCreatorBotID;
  int64 i64CurAcceptorBotID;
  const char *pcCurVerbatimIntent;
  const char *pcCurRefFilesJson;
  const char *pcCurRawMetricsJson;
  const char *pcCurBlindspotsJson;
  bf__task_pause_ent_st astPauses[BF_TASK__PAUSE_CACHE_MAX];
  bf__task_sched_ent_st astScheds[BF_TASK__SCHED_CACHE_MAX];
  bf__task_timeout_ent_st astDecTimeouts[BF_TASK__TIMEOUT_CACHE_MAX];
  bf__task_timeout_ent_st astBatchTimeouts[BF_TASK__TIMEOUT_CACHE_MAX];
} bf__task_mgr_st;

extern bf__task_mgr_st g_stTaskMgr;

/* 共享基础工具（bf_biz_task.c） */
void task__copy_str(dm_out char *pcDst, dm_in size_t uCap, dm_in const char *pcSrc);
size_t task__trim_copy(dm_out char *pcDst, dm_in size_t uCap, dm_in const char *pcSrc);
size_t task__utf8_trunc_len(dm_in const char *pcStr, dm_in size_t uMaxBytes);
bool_t task__utf8_valid(dm_in const char *pcStr, dm_in size_t uLen);
void task__gen_uid(dm_in const char *pcPrefix, dm_out char *pcOut, dm_in size_t uCap);
void task__emit_event(dm_in uint16 u16TopicID, dm_in const char *pcEvent, dm_in int64 i64ID,
                      dm_in int64 i64ProjID);
void task__dispatch_notify_hook(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                                dm_in int64 i64AssigneeBotID, dm_in int64 i64CreatorBotID,
                                dm_in const char *pcStage, dm_in const char *pcTitle,
                                dm_in const char *pcDesc, dm_in const char *pcAcceptCriteria);
void task__dispatch_notify_handoff(dm_in int64 i64TaskID, dm_in int64 i64ProjID,
                                   dm_in int64 i64AssigneeBotID, dm_in int64 i64CreatorBotID,
                                   dm_in const char *pcStage, dm_in const char *pcTitle,
                                   dm_in const char *pcDesc, dm_in const char *pcAcceptCriteria,
                                   dm_in const char *pcVerbatimIntent,
                                   dm_in const char *pcRefFilesJson);
void task__ensure_w2_columns_init(dm_in dm_db_st *pstDb);
int task__read_one_db(dm_in dm_db_st *pstDb, dm_in int64 i64TaskID, dm_out bf_task_item_st *pstOut);
int task__read_one_ext_db(dm_in dm_db_st *pstDb, dm_in int64 i64TaskID,
                          dm_out bf_task_item_st *pstOut);
int task__check_upstream_accepted_db(dm_in dm_db_st *pstDb, dm_in int64 i64UpstreamID);
const char *task__norm_status(dm_in const char *pcRaw);
bool_t task__status_valid(dm_in const char *pcStatus);
void task__fill_item_from_stmt_db(dm_in dm_stmt_st *pstStmt, dm_out bf_task_item_st *pstOut);
char *task__dup_nonempty(dm_in const char *pcSrc, dm_in bool_t bSkipEmptyArr);
void task__fill_item_ext_cols_db(dm_in dm_stmt_st *pstStmt, dm_io bf_task_item_st *pstOut);
void task__attach_pause_info_db(dm_in dm_db_st *pstDb, dm_io bf_task_item_st *pstItem);
int task__handoff_validate_intent(dm_in const char *pcIntent);
int task__handoff_validate_ref_files(dm_in const char *pcJson, dm_out char **ppcCanonOut);
int task__handoff_validate_metrics(dm_in const char *pcJson, dm_out char **ppcCanonOut);
int task__handoff_validate_blindspots(dm_in const char *pcJson, dm_out char **ppcCanonOut);
int task__handoff_resolve_parent_db(dm_in dm_db_st *pstDb, dm_in int64 i64SelfID,
                                    dm_in int64 i64ProjID, dm_in int64 i64ParentID,
                                    dm_in const char *pcParentUID, dm_in const char *pcChildIntent,
                                    dm_in const char *pcChildRefJson,
                                    dm_out int64 *pi64ResolvedParentIDOut,
                                    dm_out char **ppcEffIntentOut, dm_out char **ppcEffRefJsonOut);
int task__handoff_check_update_db(dm_in dm_db_st *pstDb, dm_in int64 i64TaskID,
                                  dm_in uint32 u32Mask, dm_in int64 i64NewParentID,
                                  dm_in const char *pcNewParentUID, dm_in const char *pcNewIntent,
                                  dm_in const char *pcNewRefJson, dm_out char **ppcFinalRefJsonOut);
char *task__handoff_build_dispatch_body(dm_in int64 i64TaskID, dm_in const char *pcUID,
                                        dm_in const char *pcTitle, dm_in const char *pcDesc,
                                        dm_in const char *pcAcceptCriteria,
                                        dm_in const char *pcVerbatimIntent,
                                        dm_in const char *pcRefFilesJson);
char *task__handoff_build_submit_body(dm_in int64 i64TaskID, dm_in const char *pcUID,
                                      dm_in const char *pcSubmitNote,
                                      dm_in const char *pcRawMetricsJson,
                                      dm_in const char *pcBlindspotsJson);
void task__sync_add_handoff_fields_db(dm_in dm_db_st *pstDb, dm_io dm_json_mut_doc_t *pstDoc,
                                      dm_io dm_json_mut_val_t *pstObj, dm_in int64 i64ParentID,
                                      dm_in const char *pcIntent, dm_in const char *pcRefJson,
                                      dm_in const char *pcMetricsJson,
                                      dm_in const char *pcBlindJson);
int task__sync_apply_handoff_db(dm_in dm_db_st *pstDb, dm_in const char *pcTable,
                                dm_in const char *pcUidCol, dm_in const char *pcUid,
                                dm_in const dm_json_val_t *pstRoot, dm_in bool_t bWithUpward);
bool_t task__parse_uint(dm_in const char *pcStr, dm_in size_t uLen, dm_out uint32 *pu32Out);
typedef struct bf__task_cron_spec
{
  bool_t bIsEvery;
  uint32 u32EverySec;
  uint64 u64MinMask;
  uint32 u32HourMask;
  uint32 u32DomMask;
  uint32 u32MonMask;
  uint32 u32DowMask;
  bool_t bDomWild;
  bool_t bDowWild;
} bf__task_cron_spec_st;

void task_tz__init(void);
void task_tz__fini(void);
int task_tz__cron_parse(dm_in const char *pcExpr, dm_out bf__task_cron_spec_st *pstSpec);
bool_t task_tz__cron_day_match(dm_in const bf__task_cron_spec_st *pstSpec, dm_in int iMonth,
                               dm_in int iDay, dm_in int iDow);
void task_tz__civil_from_days(dm_in int64 i64Days, dm_out int *piYear, dm_out int *piMonth,
                              dm_out int *piDay, dm_out int *piDow);
int64 task_tz__floor_div(dm_in int64 i64Num, dm_in int64 i64Den);
int32 task_tz__host_offset_min_at_utc(dm_in int64 i64UtcSec);
int64 task_tz__host_wall_to_utc_ms(dm_in int64 i64Days, dm_in int iH, dm_in int iM,
                                   dm_in int32 i32HintOffMin);

/* 内存镜像操作（bf_biz_task_pause.c / bf_biz_task_sched.c） */
void task__pause_cache_upsert(dm_in const char *pcScopeType, dm_in const char *pcScopeID,
                              dm_in int64 i64ProjID, dm_in const char *pcReason,
                              dm_in int64 i64PausedMs);
void task__pause_cache_upsert_uid(dm_in const char *pcScopeType, dm_in const char *pcScopeID,
                                  dm_in const char *pcScopeUID, dm_in const char *pcProjUID,
                                  dm_in int64 i64ProjID, dm_in int64 i64LocalTargetID,
                                  dm_in const char *pcReason, dm_in int64 i64PausedMs);
void task__pause_cache_remove_uid(dm_in const char *pcScopeType, dm_in const char *pcScopeID,
                                  dm_in const char *pcScopeUID);
void task__pause_preload_uid_init(dm_in dm_db_st *pstDb);
void task__sched_cache_upsert(dm_in const bf_task_schedule_st *pstS);
void task__sched_cache_remove(dm_in int64 i64SchedID);
void task__sched_cache_remove_by_uid(dm_in const char *pcSchedUID);
void task__sched_arm_one(dm_in const bf__task_sched_ent_st *pstS);
void task__sched_disarm_one(dm_in int64 i64SchedID);
void task__sched_sync_wake_init(void);
void task__sched_sync_wake_fini(void);
void task__sched_sync_push_del(dm_in int64 i64SchedID, dm_in const char *pcSchedUID);
void task__sched_sync_push_upsert(dm_in const bf_task_schedule_st *pstSched);
void task__sched_sync_after_commit(dm_in uint32 u32Cnt, dm_io void *pvCtx);
void task__dec_timeout_arm(dm_in int64 i64DecisionID, dm_in int64 i64ExpireMs);
void task__dec_timeout_disarm(dm_in int64 i64DecisionID);
void task__batch_timeout_arm(dm_in int64 i64BatchID, dm_in int64 i64TimeoutMs);
void task__batch_timeout_disarm(dm_in int64 i64BatchID);
bool_t task__batch_timeout_mark_extended(dm_in int64 i64BatchID, dm_in int64 i64NewExpireMs);
void task__batch_sync_wake_init(void);
void task__batch_sync_wake_fini(void);
void task__batch_sync_timer_op(dm_in uint8 u8Op, dm_in int64 i64BatchID, dm_in int64 i64TimeoutMs);
void task__dec_sync_init(void);
void task__dec_sync_fini(void);
void task__dec_sync_q_push(dm_in const char *pcDecisionUID, dm_in int64 i64ProjID,
                           dm_in int64 i64ConvID, dm_in int64 i64BotID, dm_in const char *pcTitle,
                           dm_in const char *pcStatus, dm_in const char *pcTodoID,
                           dm_in const char *pcAnswerOpt);
void task__dec_sync_after_commit(dm_in uint32 u32Cnt, dm_io void *pvCtx);
int task__preload_sched_and_pause_init(dm_in dm_db_st *pstDb);
void task__sync_register(void);
int bf_task__sync_item_list_page_db(dm_in dm_db_st *pstDb, dm_in int64 i64AfterMs,
                                    dm_in const char *pcAfterUid, dm_in uint32 u32Limit,
                                    dm_out char **ppcUidsJsonOut, dm_out uint32 *pu32CountOut,
                                    dm_out int64 *pi64NextMsOut, dm_out char *pcNextUidOut,
                                    dm_in size_t uNextUidCap, dm_out bool_t *pbHasMoreOut,
                                    dm_io void *pvCtx);

void task__list_load_paused_scopes_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                      dm_io bf_task_list_res_st *pstRes);

/* BF-620: 双 Bot 唤醒路由（bf_biz_task_wiring.c） */
int64 bf__task_resolve_wakeup_bot(dm_in int64 i64ProjID, dm_in int64 i64PreferredBotID);
void bf__task_wake_bot_dm_ex(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                             dm_in const char *pcPrompt, dm_in const char *pcClientMsgID);
void bf__task_wake_bot_pair_or_dm(dm_in int64 i64ProjID, dm_in int64 i64PeerBotA,
                                  dm_in int64 i64TargetBotB, dm_in const char *pcPrompt);
void bf__task_wake_bot_pair_or_dm_ex(dm_in int64 i64ProjID, dm_in int64 i64PeerBotA,
                                     dm_in int64 i64TargetBotB, dm_in const char *pcPrompt,
                                     dm_in const char *pcClientMsgID);
void bf__task_idle_guard_fini(void);
void bf__task_err_esc_reset(void);
int bf_task_on_bot_error_state(dm_in int64 i64BotID, dm_in const char *pcErrorSummary);
void bf_task_stall_init(void);
void bf_task_stall_fini(void);
int bf_task_stall_sweep_now(void);

/* BF-1105: 过期/重复任务唤醒抑制、僵尸未提审过滤与精简派单头去重（bf_biz_task_wake_guard.c） */
#define BF_TASK_IDLE_ZOMBIE_AGE_MS (24LL * 60LL * 60LL * 1000LL)

bool_t bf_task__wake_is_stale_status(dm_in const char *pcStatus);
bool_t bf_task__wake_is_stale_for_prompt(dm_in const char *pcStatus, dm_in const char *pcPrompt);
bool_t bf_task__wake_is_exempt_prompt(dm_in const char *pcPrompt);
int64 bf_task__wake_extract_task_id(dm_in const char *pcPrompt);
bool_t bf_task__wake_should_dedup_envelope(dm_in int64 i64ProjID, dm_in int64 i64TaskID,
                                           dm_in const char *pcStatus, dm_in int64 i64TargetBotID,
                                           dm_in const char *pcPrompt, dm_in int64 i64NowMs);
int bf_task__wake_check_live_stale_db(dm_in dm_db_st *pstDb, dm_in int64 i64TaskID,
                                      dm_in const char *pcPromptOpt, dm_out bool_t *pbStaleOut,
                                      dm_out char *pcStatusOut, dm_in size_t uStatusCap);
bool_t bf_task__idle_row_is_suppressed(dm_in const char *pcStatus, dm_in int64 i64UpdatedMs,
                                       dm_in int64 i64NowMs, dm_in bool_t bHasNewerProjTask);
bool_t bf_task__idle_dedup_hit(dm_in int64 i64TaskID, dm_in int32 i32RejectCnt,
                               dm_in int64 i64UpdatedMs, dm_in const char *pcStatus);
void bf_task__idle_dedup_mark(dm_in int64 i64TaskID, dm_in int32 i32RejectCnt,
                              dm_in int64 i64UpdatedMs, dm_in const char *pcStatus,
                              dm_in int64 i64NowMs);
bool_t bf_task__idle_pair_cd_check_mark(dm_in int64 i64Worker, dm_in int64 i64Creator,
                                        dm_in int64 i64NowMs);
bool_t bf_task__handoff_resume_rate_check_mark(dm_in int64 i64BotID, dm_in int64 i64NowMs,
                                               dm_out bool_t *pbCapHit);
void bf_task__wake_guard_reset(void);
char *bf_task__lean_dedupe_dispatch_desc(dm_in const char *pcDesc,
                                         dm_in const char *pcVerbatimIntent,
                                         dm_in const char *pcRefFilesJson);

/* ANOM-9: 跨库 UID 寻址与轻量环形缓存（bf_biz_task_uid.c） */
int task__resolve_ref_db(dm_in dm_db_st *pstDb, dm_in int64 i64ID, dm_in const char *pcTaskUID,
                         dm_in const char *pcProjUID, dm_in int64 i64ProjIDOpt,
                         dm_out int64 *pi64ResolvedIDOut);
void task__uid_cache_put(dm_in int64 i64TaskID, dm_in const char *pcTaskUID);
bool_t task__uid_cache_get(dm_in int64 i64TaskID, dm_out char *pcOut, dm_in size_t uCap);
void task__uid_cache_reset(void);

/* 并行任务批次内部编排（bf_biz_task_batch.c） */
typedef struct bf__task_batch_review_out
{
  bool_t bReady;
  int64 i64WakeupBotID;
  int32 i32ReviewCnt;
  int32 i32TotalCnt;
  char acSummary[BF_TASK_BATCH_ROLLUP_CAP + 1u];
} bf__task_batch_review_out_st;

typedef struct bf__task_batch_accept_out
{
  bool_t bDone;
  int64 i64WakeupBotID;
  int32 i32DoneCnt;
  int32 i32TotalCnt;
  char acBatchUID[BF_TASK_UID_CAP];
} bf__task_batch_accept_out_st;

int task__batch_check_review_db(dm_in dm_db_st *pstDb, dm_in int64 i64BatchID, dm_in int64 i64NowMs,
                                dm_out bf__task_batch_review_out_st *pstOut);
int task__batch_reset_review_woken_db(dm_in dm_db_st *pstDb, dm_in int64 i64BatchID,
                                      dm_in int64 i64NowMs);
int task__batch_advance_accept_db(dm_in dm_db_st *pstDb, dm_in int64 i64BatchID,
                                  dm_in int64 i64NowMs,
                                  dm_out bf__task_batch_accept_out_st *pstOut);

#endif /* BF_BIZ_TASK_PRIV_H */
