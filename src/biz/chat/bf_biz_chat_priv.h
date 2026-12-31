/**
 ******************************************************************************
 * @file    bf_biz_chat_priv.h
 * @brief   B2 对话编排模块内部共享状态、工具函数与 DB 线程辅助接口（仅供 src/biz/chat/ 内部包含）。
 ******************************************************************************
 */
#ifndef BF_BIZ_CHAT_PRIV_H
#define BF_BIZ_CHAT_PRIV_H

#include "bf_biz_chat.h"
#include "common/bf_common_util.h"
#include "common/bf_jbuf.h"

#include <dm/db.h>
#include <dm/mem.h>

#define BF_CHAT_BOT_CACHE_MAX 256u
#define BF_CHAT_DEV_SNAP_MAX 64u
#define BF_CHAT_ACP_SLASH_SLOTS 64u
#define BF_CHAT_ACP_SLASH_PER_BOT 64u
#define BF_CHAT_COMPACT_SLOTS 64u
#define BF_CHAT_QUEUE_LIMIT_HARD_MAX 1024u

/* 主线程提交 DB job 前采样的只读运行态快照（严禁后台 DB 线程直调无锁钩子或读全局可变状态） */
typedef struct bf_chat_bot_snap_ent
{
  int64 i64BotID;
  int64 i64ProjID;
  bool_t bPaused;
  bool_t bIsManager;
  bool_t bSteerCapChecked;
  bool_t bSupportsSteer;
  bool_t bMailboxBusy;
  bool_t bBotRetiring;
  int64 i64MailboxTurnID;
  int64 i64MailboxConvID;
  int64 i64MailboxPreemptConvID;
} bf_chat_bot_snap_ent_st;

typedef struct bf_chat_dev_snap_ent
{
  char acDeviceID[BF_CHAT_DEV_CAP];
  bool_t bOnline;
} bf_chat_dev_snap_ent_st;

typedef struct bf_chat_rt_snap
{
  char acLocalDeviceID[BF_CHAT_DEV_CAP];
  bool_t bLocalDevOnline;
  uint32 u32QueueMaxPerConv;
  uint32 u32BotCount;
  bool_t bActiveSnapTruncated;
  bool_t bDevSnapTruncated;
  uint32 u32DevCount;
  bool_t bHasLiveTurnSnap;
  bool_t bHasRemoteLiveSnap;
  bool_t bRemoteLiveSnapTruncated;
  bool_t bHasSteerHook;
  bool_t bHasInterruptHook;
  uint32 u32LiveTurnCount;
  uint32 u32RemoteLiveTurnCount;
  int64 ai64LiveTurnIDs[32];
  int64 ai64RemoteLiveTurnIDs[32];
  int64 i64TargetTurnStartedMs;
  bf_chat_bot_snap_ent_st astBots[BF_CHAT_BOT_CACHE_MAX];
  bf_chat_dev_snap_ent_st astDevs[BF_CHAT_DEV_SNAP_MAX];
} bf_chat_rt_snap_st;

typedef struct bf_chat_bot_exec_cache
{
  bool_t bUsed;
  int64 i64BotID;
  char acBotUID[BF_CHAT_UID_CAP];
  int64 i64ProjID;
  char acExecDeviceID[BF_CHAT_DEV_CAP];
  int64 i64BindEpoch;
  char acVendor[BF_CHAT_SHORT_CAP];
  char acOrgRole[BF_CHAT_ORG_ROLE_CAP];
  uint32 u32VaultFillMask;
  int64 i64ActiveTurnID;
  int64 i64ActiveConvID;
} bf_chat_bot_exec_cache_st;

typedef struct bf_chat_acp_slash_slot
{
  bool_t bUsed;
  int64 i64BotID;
  char acSessID[128];
  uint32 u32Count;
  bf_slash_cmd_st astCmds[BF_CHAT_ACP_SLASH_PER_BOT];
} bf_chat_acp_slash_slot_st;

typedef struct bf_chat_compact_slot
{
  bool_t bUsed;
  int64 i64BotID;
  int64 i64ConvID;
  bool_t bPreCompactFired;
  bool_t bPreambleIsHandoff;
  char *pcPreamble;
  size_t uPreambleLen;
  char *pcLastSummary;
  char *pcLastMetaJson;
  bf_chat_redline_state_st stRedline;
} bf_chat_compact_slot_st;

#define BF_CHAT_CONV_CACHE_MAX 4096u
#define BF_CHAT_BOT_UID_CACHE_MAX 1024u

typedef struct bf_chat_conv_uid_cache
{
  bool_t bUsed;
  int64 i64ConvID;
  char acConvUID[BF_CHAT_UID_CAP];
} bf_chat_conv_uid_cache_st;

typedef struct bf_chat_bot_uid_cache
{
  bool_t bUsed;
  int64 i64BotID;
  char acBotUID[BF_CHAT_UID_CAP];
} bf_chat_bot_uid_cache_st;

typedef struct bf_chat_mgr
{
  bool_t bInited;
  bool_t bConvCacheMuInited;
  dm_mutex_t stConvCacheMu;
  bf_biz_chat_hooks_st stHooks;
  char acLocalDeviceID[BF_CHAT_DEV_CAP];
  uint32 u32QueueMaxPerConv;
  bool_t bCompactCfgExplicit;
  bf_chat_compact_hook_cfg_st stCompactCfg;
  bf_chat_preamble_invalidate_fn pfPreambleInvalidate;
  void *pvPreambleInvalidateUser;
  uint32 u32ConvCacheEvictCursor;
  uint32 u32BotUidEvictCursor;
  bf_chat_bot_exec_cache_st astExecCache[BF_CHAT_BOT_CACHE_MAX];
  bf_chat_conv_uid_cache_st astConvUidCache[BF_CHAT_CONV_CACHE_MAX];
  bf_chat_bot_uid_cache_st astBotUidCache[BF_CHAT_BOT_UID_CACHE_MAX];
  bf_chat_acp_slash_slot_st astAcpSlash[BF_CHAT_ACP_SLASH_SLOTS];
  bf_chat_compact_slot_st astCompactSlots[BF_CHAT_COMPACT_SLOTS];
} bf_chat_mgr_st;

extern bf_chat_mgr_st g_stBfChatMgr;

/* ======================== 通用辅助（主线程 & DB 线程安全） ======================== */

void bf_chat__copy_str(dm_out char *pcDst, dm_in size_t uCap, dm_in const char *pcSrc);
char *bf_chat__strdup(dm_in const char *pcSrc);
void bf_chat__gen_uuid(dm_out char *pcOut, dm_in size_t uCap);
void bf_chat__utf8_prefix(dm_in const char *pcSrc, dm_in uint32 u32MaxRunes, dm_out char *pcDst,
                          dm_in size_t uDstCap);
bool_t bf_chat__attachments_nonempty(dm_in const char *pcAttachJson);
bool_t bf_chat__str_blank(dm_in const char *pcStr);
const char *bf_chat__normalize_avatar_json(dm_in const char *pcRaw);
bool_t bf_chat__org_role_valid(dm_in const char *pcRole);
const char *bf_chat__normalize_org_role(dm_in const char *pcRaw);
typedef struct bf_chat_avatar_backfill_uid
{
  char acBotUID[BF_CHAT_UID_CAP];
} bf_chat_avatar_backfill_uid_st;
int bf_chat__backfill_default_avatar_init(dm_in dm_db_st *pstDb,
                                          dm_out bf_chat_avatar_backfill_uid_st **ppastOut,
                                          dm_out uint32 *pu32CountOut);
const char *bf_chat__qstate_str(dm_in bf_queue_state_en eState);
bf_queue_state_en bf_chat__qstate_parse(dm_in const char *pcStr);

/* 目录与权限档位/service_tier/effort 校验（基于 bf_catalog_gen.h） */
int bf_chat__validate_vendor_cfg(dm_in const char *pcVendor, dm_in const char *pcEffortOpt,
                                 dm_in const char *pcPermModeOpt,
                                 dm_in const char *pcServiceTierOpt, dm_out bool_t *pbSkipPerms);

/* 钩子调用封装（仅限主线程调用，严禁 DB 线程调用） */
bool_t bf_chat__is_device_online(dm_in const char *pcDeviceID);
bool_t bf_chat__is_bot_paused(dm_in int64 i64BotID);
bool_t bf_chat__is_manager_bot(dm_in int64 i64ProjID, dm_in int64 i64BotID);
void bf_chat__emit_push(dm_in uint16 u16TopicID, dm_in const char *pcKey, dm_in const char *pcJson);
void bf_chat__notify_sync_change(dm_in const char *pcEntityType, dm_in const char *pcUid,
                                 dm_in const char *pcJsonOpt);
void bf_chat__notify_sync_delete(dm_in const char *pcEntityType, dm_in const char *pcUid);

/* 主线程执行信息缓存更新 */
void bf_chat__cache_upsert(dm_in int64 i64BotID, dm_in const char *pcBotUid, dm_in int64 i64ProjID,
                           dm_in const char *pcExecDev, dm_in int64 i64BindEpoch,
                           dm_in const char *pcVendor);
void bf_chat__cache_set_org_role(dm_in int64 i64BotID, dm_in const char *pcOrgRole);
void bf_chat__cache_set_vault_fill_mask(dm_in int64 i64BotID, dm_in uint32 u32Mask);
void bf_chat__cache_set_active_turn(dm_in int64 i64BotID, dm_in int64 i64TurnID,
                                    dm_in int64 i64ConvID);
bool_t bf_chat__cache_bot_has_active_turn(dm_in int64 i64BotID, dm_out int64 *pi64ConvIDOut);
void bf_chat__cache_remove(dm_in int64 i64BotID);
void bf_chat__conv_cache_upsert(dm_in int64 i64ConvID, dm_in const char *pcConvUid);
void bf_chat__conv_cache_remove_uid(dm_in const char *pcConvUid);
void bf_chat__bot_uid_cache_upsert(dm_in int64 i64BotID, dm_in const char *pcBotUid);

/* 主线程采样快照 & DB 线程纯只读快照查询 */
void bf_chat__snap_capture(dm_out bf_chat_rt_snap_st *pstSnap, dm_in int64 i64ExtraBotID);
bool_t bf_chat__snap_bot_paused(dm_in const bf_chat_rt_snap_st *pstSnap, dm_in int64 i64BotID);
bool_t bf_chat__snap_dev_online(dm_in const bf_chat_rt_snap_st *pstSnap,
                                dm_in const char *pcDeviceID);
bool_t bf_chat__snap_dev_online_ex(dm_in const bf_chat_rt_snap_st *pstSnap,
                                   dm_in const char *pcDeviceID, dm_out bool_t *pbFoundOut);
bool_t bf_chat__snap_is_manager(dm_in const bf_chat_rt_snap_st *pstSnap, dm_in int64 i64BotID);

/* ======================== 仅限 DB 线程调用（函数名均含 _db_） ======================== */

int bf_chat__db_upsert_bind_masked(dm_in dm_db_st *pstDb,
                                   dm_in const bf_bot_bind_patch_st *pstPatch,
                                   dm_in int64 i64NowMs);
int bf_chat__db_load_bot(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                         dm_out bf_chat_bot_st *pstOut);
int bf_chat__db_alloc_conv_seq(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                               dm_out int64 *pi64NextSeq);
int bf_chat__db_is_conv_dissolved(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                  dm_out bool_t *pbDissolved, dm_out int64 *pi64ProjID,
                                  dm_out char *pcKind, dm_in size_t uKindCap);
int bf_chat__db_find_dm_member(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                               dm_out int64 *pi64BotID);
void bf_chat__recover_zombies_init(dm_in dm_db_st *pstDb, dm_in const char *pcLocalDeviceID);
void bf_chat__resume_collect_candidates_db(dm_in dm_db_st *pstDb, dm_in const char *pcLocalDeviceID,
                                           dm_in int64 i64NowMs);
int bf_chat__db_has_active_turn_reap(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                     dm_in const bf_chat_rt_snap_st *pstSnap, dm_in int64 i64NowMs,
                                     dm_out int64 *pi64ActiveTurnID);
void bf_chat__db_settle_reaped_turn_stream(dm_in dm_db_st *pstDb, dm_in int64 i64TurnID,
                                           dm_in const char *pcStatus, dm_in int64 i64NowMs);
int bf_chat__db_resolve_group_targets(dm_in dm_db_st *pstDb, dm_in const char *pcKind,
                                      dm_in int64 i64ConvID, dm_in int64 i64SenderBotID,
                                      dm_in const char *pcBodyText,
                                      dm_in const bf_chat_rt_snap_st *pstSnap,
                                      dm_out int64 *pi64PrimaryBotOut, dm_out int64 *pai64ExtraOut,
                                      dm_in uint32 u32ExtraCap, dm_out uint32 *pu32ExtraCntOut);

#define BF_CHAT_TURN_WAKE_MAX 16u

typedef struct bf_chat_wake_target
{
  int64 i64ConvID;
  int64 i64BotID;
} bf_chat_wake_target_st;

typedef struct bf_fed_msg_row
{
  int64 i64ID;
  char acMsgUID[BF_CHAT_UID_CAP];
  int64 i64ConvSeq;
  int64 i64ReplyToMsgID;
  int64 i64RefSeq;
  char acRefSender[64];
  char acRefPreview[768];
  char *pcBodyText;
  char *pcAttachmentsJson;
} bf_fed_msg_row_st;

bool_t bf_chat__text_mentions_bot(dm_in const char *pcText, dm_in const char *pcBotName);
int bf_chat__db_claim_fed_rows(dm_in dm_db_st *pstDb, dm_in bool_t bUnreadWake,
                               dm_in int64 i64ConvID, dm_in int64 i64BotID, dm_in int64 i64TurnID,
                               dm_in int64 i64Now, dm_in const bf_chat_rt_snap_st *pstSnap,
                               dm_out bf_fed_msg_row_st *pastRows, dm_out int64 *pai64FedMsgIDs,
                               dm_out uint32 *pu32RowCntOut);
int bf_chat__db_plan_turn_finish_wake(dm_in dm_db_st *pstDb, dm_in int64 i64TurnID,
                                      dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                      dm_in int64 i64ReplyMsgID, dm_in int64 i64ReplySeq,
                                      dm_in uint32 u32CurDepth, dm_in uint32 u32CurCount,
                                      dm_in const char *pcReplyText, dm_in const char *pcLocalDevID,
                                      dm_in int64 i64Now, dm_in const bf_chat_rt_snap_st *pstSnap,
                                      dm_out bf_chat_wake_target_st *pastWakesOut,
                                      dm_in uint32 u32WakeCap, dm_out uint32 *pu32WakeCntOut,
                                      dm_out int64 *pi64SysNoticeMsgIDOut);
int bf_chat__db_pick_unread_wake(dm_in dm_db_st *pstDb, dm_io int64 *pi64ConvID,
                                 dm_in int64 i64BotID, dm_in bool_t bAllowAnyConv,
                                 dm_out bool_t *pbFoundOut, dm_out uint32 *pu32WantWakeOut,
                                 dm_out uint32 *pu32DepthOut, dm_out uint32 *pu32CountOut,
                                 dm_out int64 *pi64ProjIDOut);

/* 统一有序消息管道与排队合并（bf_biz_chat_msg_pipe.c / bf_biz_chat_timeline.c） */
int bf_chat__db_load_reply_ref(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                               dm_in int64 i64ReplyToID, dm_out int64 *pi64RefSeq,
                               dm_out char *pcSender, dm_in size_t uSenderCap,
                               dm_out char *pcPreview, dm_in size_t uPreviewCap);
void bf_chat__timeline_fill_msg_cols(dm_in dm_stmt_st *pstStmt, dm_in int iBlocksCol,
                                     dm_in int iFinishedCol, dm_io bf_chat_msg_st *pstMsg);
typedef struct bf_chat_finish_push_meta
{
  int64 i64ReplyMsgID;
  int64 i64ConvID;
  int64 i64ReplySeq;
  int64 i64BotID;
  int64 i64ReplyToMsgID;
  int64 i64ReplacedMsgID;
  int64 i64TurnID;
  const char *pcTurnUid;
  int64 i64CreatedMs;
  int64 i64FinishedAtMs;
  int64 i64ThinkingMs;
  int64 i64ElapsedMs;
  const char *pcReplyUid;
  const char *pcStatus;
  const char *pcReplyText;
  const char *pcThinkingText;
  const char *pcBlocksJson;
  const char *pcCardJson;
} bf_chat_finish_push_meta_st;
typedef struct bf_chat_finish_usage_parsed
{
  int64 i64OutElapsed;
  int64 i64Ttft;
  int64 i64InTok;
  int64 i64OutTok;
  int64 i64CachedInTok;
  int64 i64UsedTok;
  uint64 u64CtxWin;
  char acCtxSrc[16];
  char acAbortReason[32];
  bool_t bCtxKnown;
  double dOutTps;
  double dCacheHit;
} bf_chat_finish_usage_parsed_st;
void bf_chat__timeline_parse_finish_usage(dm_in const char *pcUsageJson, dm_in int64 i64DefElapsed,
                                          dm_out bf_chat_finish_usage_parsed_st *pstOut);
void bf_chat__timeline_extract_err(dm_in const char *pcStatus, dm_in const char *pcReplyText,
                                   dm_out const char **ppcErrCodeOut,
                                   dm_out const char **ppcErrMsgOut);
void bf_chat__timeline_emit_turn_finish_stream(
    dm_in int64 i64ConvID, dm_in int64 i64BotID, dm_in int64 i64TurnID,
    dm_in const char *pcTurnUidOpt, dm_in int64 i64ReplyMsgID, dm_in int64 i64ReplySeq,
    dm_in int64 i64ReplacedMsgID, dm_in int64 i64FinishedAtMs, dm_in int64 i64ThinkingMs,
    dm_in const char *pcStatus, dm_in const char *pcReplyText,
    dm_in const bf_chat_finish_usage_parsed_st *pstU);

/* BF-639 P0-12: Primary Per-Bot Actor Mailbox（全集群单 Bot 串行入站与唤醒队列合并） */
typedef enum bf_chat_mb_intent
{
  BF_MB_INTENT_HUMAN_SEND = 0,
  BF_MB_INTENT_SYSTEM_WAKEUP = 1,
  BF_MB_INTENT_DISPATCH_QUEUED = 2,
  BF_MB_INTENT_DISPATCH_SINGLE = 3,
  BF_MB_INTENT_CONTINUE = 4,
  BF_MB_INTENT_BOOT_RESUME = 5
} bf_chat_mb_intent_en;

typedef enum bf_chat_mb_action
{
  BF_MB_ACT_LAUNCH = 0,
  BF_MB_ACT_COALESCE_UNREAD = 1,
  BF_MB_ACT_BUSY_ACTIVE = 2,
  BF_MB_ACT_REJECT_BUSY = 3
} bf_chat_mb_action_en;

typedef struct bf_chat_mb_admit_out
{
  bf_chat_mb_action_en eAction;
  int64 i64ActiveTurnID;
  int64 i64ActiveConvID;
} bf_chat_mb_admit_out_st;

void bf_chat_mailbox_reset(void);
uint32 bf_chat_mailbox_gen(void);
void bf_chat_mailbox_snap_force_dev(dm_io bf_chat_rt_snap_st *pstSnap, dm_in const char *pcDev,
                                    dm_in bool_t bOnline);
void bf_chat_mailbox_fill_snap(dm_io bf_chat_rt_snap_st *pstSnap, dm_in int64 i64ExtraBotID);
bool_t bf_chat_mailbox_is_bot_busy(dm_in int64 i64BotID, dm_out int64 *pi64TurnIDOut,
                                   dm_out int64 *pi64ConvIDOut);
bool_t bf_chat_mailbox_reserve_launch(dm_in int64 i64BotID, dm_in int64 i64ConvID);
void bf_chat_mailbox_release_launch(dm_in int64 i64BotID, dm_in int64 i64ConvID);
bool_t bf_chat_mailbox_is_launch_reserved(dm_in int64 i64BotID);
void bf_chat_mailbox_mark_active(dm_in int64 i64BotID, dm_in const char *pcBotUID,
                                 dm_in int64 i64TurnID, dm_in const char *pcTurnUID,
                                 dm_in int64 i64ConvID, dm_in const char *pcExecDev);
void bf_chat_mailbox_mark_cancelling(dm_in int64 i64BotID, dm_in int64 i64TurnID);
void bf_chat_mailbox_mark_idle(dm_in int64 i64BotID, dm_in int64 i64TurnID);
bool_t bf_chat__snap_mailbox_busy(dm_in const bf_chat_rt_snap_st *pstSnap, dm_in int64 i64BotID,
                                  dm_out int64 *pi64TurnIDOut, dm_out int64 *pi64ConvIDOut);
bool_t bf_chat__is_bot_retiring(dm_in int64 i64BotID);
bool_t bf_chat__is_bot_retiring_or_handoff(dm_in int64 i64BotID);
bool_t bf_chat__snap_bot_retiring(dm_in const bf_chat_rt_snap_st *pstSnap, dm_in int64 i64BotID);
void bf_chat__retire_exit_drain(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                dm_in const char *pcTriggerBy);
uint32 bf_chat__handoff_list_busy_bots(dm_out int64 *pai64Out, dm_in uint32 u32Cap);
bool_t bf_chat__db_queue_promote_ready(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                       dm_in int64 i64MsgID, dm_in int64 i64ConvSeq,
                                       dm_in int64 i64BotID,
                                       dm_in const bf_chat_rt_snap_st *pstSnap, dm_in int64 i64Now,
                                       dm_io bf_queue_state_en *peStateIO,
                                       dm_out bool_t *pbAheadOut);
int bf_chat__db_queue_mark_dispatched(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                      dm_in int64 i64MsgID, dm_in int64 i64TurnID,
                                      dm_in const char *pcTurnUid, dm_in int64 i64Now);
int bf_chat_mailbox_admit_db(dm_in dm_db_st *pstDb, dm_in const bf_chat_rt_snap_st *pstSnap,
                             dm_in int64 i64BotID, dm_in int64 i64ConvID,
                             dm_in bf_chat_mb_intent_en eIntent,
                             dm_in const char *pcTargetTurnUidOpt, dm_in int64 i64NowMs,
                             dm_out bf_chat_mb_admit_out_st *pstOut);
bool_t bf_chat__db_target_turn_superseded(dm_in dm_db_st *pstDb,
                                          dm_in const bf_chat_rt_snap_st *pstSnap,
                                          dm_in int64 i64ConvID, dm_in const char *pcTargetTurnUid);
int bf_chat_msg_continue_ex(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                            dm_in const char *pcTargetTurnUidOpt, dm_in bf_chat_dispatch_cb pfDone,
                            dm_io void *pvUser);
void bf_chat__timeline_emit_finish_msg_push(dm_in const bf_chat_finish_push_meta_st *pstMeta);
void bf_chat__timeline_emit_turn_cancel_stream(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                               dm_in int64 i64TurnID, dm_in const char *pcTurnUid,
                                               dm_in int64 i64MsgID, dm_in int64 i64ElapsedMs);
size_t bf_chat__utf8_safe_len(dm_in const char *pcStr, dm_in size_t uLen, dm_in size_t uMaxBytes);
int bf_chat__build_merged_prompt(dm_in const bf_fed_msg_row_st *pastRows, dm_in uint32 u32Count,
                                 dm_out bf_chat_dispatch_out_st *pstOut);
void bf_chat__db_fill_dispatch_channel(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                       dm_in int64 i64BotID, dm_in const char *pcKind,
                                       dm_io bf_chat_dispatch_out_st *pstOut);
int bf_chat__migrate_session_ref_v9_init(dm_in dm_db_st *pstDb);
int bf_chat__migrate_msg_turn_uid_v11_init(dm_in dm_db_st *pstDb);
int bf_chat__migrate_vault_fill_v13_init(dm_in dm_db_st *pstDb);
bool_t bf_chat__legacy_role_prompt_had_vault_tag(dm_in const char *pcRolePrompt);
void bf_chat__emit_msg_created_push(dm_in const bf_chat_msg_send_out_st *pstOut,
                                    dm_in int64 i64ConvID, dm_in int64 i64ReplyToMsgID,
                                    dm_in int64 i64CreatedMs, dm_in const char *pcSenderType,
                                    dm_in const char *pcClientMsgID, dm_in const char *pcBodyText,
                                    dm_in const char *pcAttachmentsJson,
                                    dm_in const char *pcCardJsonOpt);
void bf_chat__emit_msg_dispatched_push(dm_in const bf_chat_dispatch_out_st *pstDisp);
void bf_chat__emit_msg_requeued_push(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                     dm_in const int64 *pi64MsgIDs, dm_in uint32 u32Count);
bool_t bf_chat__db_queued_conv_matches_bot(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                           dm_in const char *pcKind, dm_in int64 i64BotID,
                                           dm_in const bf_chat_rt_snap_st *pstSnap);
int bf_chat__db_find_bot_queued_conv_for_bot(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                             dm_in const bf_chat_rt_snap_st *pstSnap,
                                             dm_in int64 i64ExcludeConvID,
                                             dm_in bool_t bIncludeUnread,
                                             dm_out int64 *pi64ConvIDOut,
                                             dm_out int64 *pi64ProjIDOut);
bool_t bf_chat__db_find_dm_human_queued_conv(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                             dm_out int64 *pi64ConvIDOut,
                                             dm_out int64 *pi64ProjIDOut);
int bf_chat__db_count_conv_queued(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                  dm_out int64 *pi64CntOut);

/* 内部动态缓冲区（复用 common/bf_jbuf.h DM SLUB 账本） */
typedef bf_jbuf_st bf_chat_strbuf_st;

void bf_chat__sb_init(dm_out bf_chat_strbuf_st *pstSb);
void bf_chat__sb_free(dm_io bf_chat_strbuf_st *pstSb);
int bf_chat__sb_append(dm_io bf_chat_strbuf_st *pstSb, dm_in const char *pcStr, dm_in size_t uLen);
int bf_chat__sb_append_cstr(dm_io bf_chat_strbuf_st *pstSb, dm_in const char *pcStr);
int bf_chat__sb_append_json_escaped(dm_io bf_chat_strbuf_st *pstSb, dm_in const char *pcStr);

/* 跨文件初始化清理与 PreCompact/PostCompact/Handoff 内部助手 */
void bf_chat__adv_reset_state(void);
void bf_chat__compact_reset_state(void);
void bf_chat__handoff_reset_state(void);
void bf_chat__collab_init_state(void);
void bf_chat__collab_reset_state(void);
bool_t bf_chat__is_task_chain_msg(dm_in const char *pcSenderType, dm_in const char *pcBodyText);
int bf_chat__collab_step_task_chain(dm_in int64 i64ProjID, dm_in int64 i64NowMs,
                                    dm_out uint32 *pu32DepthOut, dm_out uint32 *pu32CountOut);
void bf_chat__collab_on_human_activity(dm_in int64 i64ProjID);
bool_t bf_chat__collab_pair_exceeded(dm_in int64 i64ProjID, dm_in int64 i64BotA,
                                     dm_in int64 i64BotB);
bool_t bf_chat__collab_pair_exceeded_at(dm_in int64 i64ProjID, dm_in int64 i64BotA,
                                        dm_in int64 i64BotB, dm_in int64 i64NowMs);
void bf_chat__collab_pair_bump(dm_in int64 i64ProjID, dm_in int64 i64BotA, dm_in int64 i64BotB,
                               dm_in int64 i64NowMs);
void bf_chat__clear_bot_task_submitted(dm_in int64 i64BotID);
bool_t bf_chat__consume_bot_task_submitted(dm_in int64 i64BotID);
void bf_chat__mark_bot_conv_sent(dm_in int64 i64BotID, dm_in int64 i64ConvID);
void bf_chat__clear_bot_conv_sent(dm_in int64 i64BotID);
bool_t bf_chat__consume_bot_conv_sent(dm_in int64 i64BotID, dm_in int64 i64ConvID);
int64 bf_chat__db_find_post_cancel_unread_conv(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                               dm_in int64 i64PriorFinMs, dm_in int64 i64StartedMs);
int bf_chat__append_bot_assets_preamble(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                        dm_io char **ppcBuf, dm_io size_t *puLen,
                                        dm_io size_t *puCap);
void bf_chat__prepend_bot_assets_preamble(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                          dm_io char **ppcMergedPrompt);
bool_t bf_chat__sync_resolve_role_proj(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                       dm_in const char *pcJsonOpt, dm_out char *pcOut,
                                       dm_in size_t uCap, dm_io void *pvCtx);
bool_t bf_chat__sync_resolve_group_proj(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                        dm_in const char *pcJsonOpt, dm_out char *pcOut,
                                        dm_in size_t uCap, dm_io void *pvCtx);
bool_t bf_chat__sync_resolve_bot_proj(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                      dm_in const char *pcJsonOpt, dm_out char *pcOut,
                                      dm_in size_t uCap, dm_io void *pvCtx);
bool_t bf_chat__sync_resolve_conv_proj(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                       dm_in const char *pcJsonOpt, dm_out char *pcOut,
                                       dm_in size_t uCap, dm_io void *pvCtx);
bool_t bf_chat__sync_resolve_msg_proj(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                      dm_in const char *pcJsonOpt, dm_out char *pcOut,
                                      dm_in size_t uCap, dm_io void *pvCtx);
bool_t bf_chat__sync_resolve_mem_bot_proj_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                             dm_in const char *pcJsonOpt, dm_out char *pcOut,
                                             dm_in size_t uCap, dm_io void *pvCtx);
void bf_chat__handoff_on_usage_pct(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                   dm_in uint32 u32Pct);
void bf_chat__handoff_on_compaction_done_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                            dm_in int64 i64ConvID, dm_in int64 i64NowMs,
                                            dm_out uint32 *pu32CompactCntOut);
void bf_chat__handoff_on_compaction_done_mem(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                             dm_in uint32 u32CompactCnt, dm_in int64 i64NowMs);
void bf_chat__handoff_on_turn_finished(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                       dm_in uint64 u64UsedTokens, dm_in uint64 u64ContextWindow);

typedef struct bf_chat_handoff_trigger_job
{
  int64 i64BotID;
  int64 i64ConvID;
  uint64 u64BeforeTokens;
  uint64 u64ContextWindow;
  uint32 u32CompactCount;
  bool_t bManual;
  bool_t bForceFallback;
  bool_t bSkipSummary;
  bf_chat_handoff_mode_en eMode;
  bool_t bClearRedlines;
  bool_t bForceCancel;
  char acLocalDeviceID[BF_CHAT_DEV_CAP];
  char acStateFile[BF_CHAT_PATH_CAP];
  char acHandoffFile[BF_CHAT_PATH_CAP];
  char acWorkDir[BF_CHAT_PATH_CAP];
  char acZone[16];
  char acBlockerFp[128];
  char *pcSelfSummary;
  char *pcMustReadJson;
  char *pcMetaJson;
  char *pcCardJson;
  char acMsgUid[BF_CHAT_UID_CAP];
  int64 i64NowMs;
  bf_chat_handoff_trigger_out_st stOut;
  bf_chat_handoff_trigger_cb pfDone;
  void *pvUser;
} bf_chat_handoff_trigger_job_st;

void bf_handoff__build_fallback_db(dm_in dm_db_st *pstDb,
                                   dm_io bf_chat_handoff_trigger_job_st *pstJ);
void bf_handoff__inherit_prev_meta_db(dm_in dm_db_st *pstDb, dm_in const char *pcPrevMetaOpt,
                                      dm_io bf_chat_handoff_trigger_job_st *pstJ);
size_t bf_handoff__safe_trim_boundary(dm_in const char *pcText, dm_in size_t uLen,
                                      dm_in size_t uMaxBytes);
int bf_handoff__build_card_json(dm_io bf_chat_handoff_trigger_job_st *pstJ);
int bf_handoff__build_meta_json(dm_io bf_chat_handoff_trigger_job_st *pstJ);
int bf_handoff__insert_msg_db(dm_in dm_db_st *pstDb, dm_io bf_chat_handoff_trigger_job_st *pstJ);
void bf_handoff__emit_push(dm_in const bf_chat_handoff_trigger_job_st *pstJ);

#define BF_CHAT_HANDOFF_SLOTS 64u

typedef struct bf_handoff_deferred_req
{
  int64 i64BotID;
  int64 i64ConvID;
  uint64 u64BeforeTokens;
  uint64 u64ContextWindow;
  bool_t bManual;
  bool_t bForceFallback;
  bool_t bSkipSummary;
  bf_chat_handoff_mode_en eMode;
  bool_t bClearRedlines;
  char acReason[48];
  char acMode[32];
  char acOldSess[128];
  char acNewSess[128];
  char acBlockerFp[128];
  char acHandoffFile[BF_CHAT_PATH_CAP];
  char acStateFile[BF_CHAT_PATH_CAP];
  char *pcSelfSummary;
  char *pcMustReadJson;
} bf_handoff_deferred_req_st;

typedef struct bf_handoff_slot
{
  bool_t bUsed;
  int64 i64BotID;
  int64 i64ConvID;
  uint32 u32LastContextPct;
  uint32 u32HighPctStreak;
  uint32 u32CompactCount;
  uint32 u32HandoffCount;
  uint32 u32TurnsSinceHandoff;
  int64 i64LastHandoffMs;
  int64 i64LastCompactMs;
  int64 ai64HourlyTsMs[8];
  uint32 u32HourlyTsCnt;
  char acLastBlockerFp[128];
  uint32 u32SameBlockerStreak;
  bool_t bCircuitOpen;
  bool_t bHandoffInFlight;
  bool_t bPendingAfterTurn;
  bool_t bPreSyncEmitted;
  char acWatermarkZone[16];
  char acLastSummary[BF_CHAT_HANDOFF_SUMMARY_MAX + 1u];
  bf_handoff_deferred_req_st *pstDeferred;
} bf_handoff_slot_st;

extern bf_handoff_slot_st g_astHandoffSlots[BF_CHAT_HANDOFF_SLOTS];
bool_t bf_chat__compact_check_usage(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                    dm_in uint32 u32Pct);
typedef int (*bf_chat_manual_retire_fn)(dm_in const bf_chat_handoff_trigger_in_st *pstIn,
                                        dm_in bf_chat_handoff_trigger_cb pfDone,
                                        dm_io void *pvUser);
void bf_chat_handoff_set_manual_retire_hook(dm_in bf_chat_manual_retire_fn pfFn);

typedef struct bf_chat_soft_reset_in
{
  int64 i64BotID;
  int64 i64ConvID;
  const char *pcNewSessOpt;
  bool_t bPendingInject;
  bool_t bClearRedlines;
  const char *pcSummaryOpt;
  const char *pcMetaJsonOpt;
  uint32 u32HandoffSeqOpt;
  int64 i64NowMs;
} bf_chat_soft_reset_in_st;

int bf_chat__session_soft_reset_db(dm_in dm_db_st *pstDb,
                                   dm_in const bf_chat_soft_reset_in_st *pstIn);
int bf_chat__db_build_history_summary(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                      dm_in uint32 u32MaxMsgs, dm_in size_t uMaxBytes,
                                      dm_in const char *pcHeader, dm_out char **ppcOut,
                                      dm_out size_t *puLenOut);
int bf_chat__db_slash_reset_session(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                    dm_in int64 i64ConvID, dm_in bool_t bBuildSummary,
                                    dm_in const char *pcHdr, dm_in const char *pcFallback,
                                    dm_in int64 i64NowMs, dm_out char **ppcSummaryOut);
size_t bf_chat__compact_format_handoff_capsule(dm_in const char *pcSummary,
                                               dm_in const char *pcMetaJson,
                                               dm_in const char *pcFallbackStateFile,
                                               dm_out char *pcOut, dm_in size_t uCap);
void bf_chat__compact_store_handoff_preamble(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                             dm_in const char *pcSummary,
                                             dm_in const char *pcMetaJson);
void bf_chat__compact_store_preamble(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                     dm_in const char *pcSummary);
void bf_chat__compact_store_preamble_ex(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                        dm_in const char *pcSummary,
                                        dm_in const char *pcMetaJsonOpt);
bf_chat_compact_slot_st *bf_chat__compact_slot_find(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                                    dm_in bool_t bAlloc);
size_t bf_chat__compact_format_tiered_preamble(dm_in bool_t bIsHandoff,
                                               dm_in const bf_chat_redline_state_st *pstRedlineOpt,
                                               dm_in const char *pcSummary,
                                               dm_in const char *pcMetaJson,
                                               dm_in const char *pcFallbackStateFile,
                                               dm_in const char *pcFallbackRosterFile,
                                               dm_out char *pcOut, dm_in size_t uCap);
void bf_chat__redline_parse_meta(dm_in const char *pcMetaJson,
                                 dm_out bf_chat_redline_state_st *pstOut);
int bf_chat__redline_merge_meta_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                   dm_in int64 i64ConvID, dm_in const char *pcInMetaJson,
                                   dm_out char **ppcMergedOut);
int bf_chat__redline_load_meta_json_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                       dm_in int64 i64ConvID, dm_out char **ppcMetaOut);
void bf_chat__redline_fill_status_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                     dm_in int64 i64ConvID,
                                     dm_out bf_chat_redline_state_st *pstOut);
void bf_chat__redline_clear_mem(dm_in int64 i64BotID, dm_in int64 i64ConvID);
const char *bf_chat__norm_sess_device_id(dm_in const char *pcDev);
int bf_chat__session_ref_dedup_aliases_db(dm_in dm_db_st *pstDb);
void bf_chat__db_load_conv_telemetry(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                     dm_out bf_chat_conv_telemetry_st *pstOut);
struct bf_sync_digest;
struct dm_json_mut_doc;
int64 bf_chat__sync_id_by_uid_db(dm_in dm_db_st *pstDb, dm_in const char *pcSql,
                                 dm_in const char *pcUid);
void bf_chat__sync_uid_by_id_db(dm_in dm_db_st *pstDb, dm_in const char *pcSql, dm_in int64 i64ID,
                                dm_out char *pcOut, dm_in size_t uCap);
int bf_chat__sync_write_mut_doc(dm_io struct dm_json_mut_doc *pstDoc, dm_out char **ppcOut);
int bf_chat__sync_digest_sql_db(dm_in dm_db_st *pstDb, dm_in const char *pcType,
                                dm_in const char *pcSql, dm_out struct bf_sync_digest *pstOut);
void bf_chat__sync_after_commit(dm_in uint32 u32Cnt, dm_io void *pvCtx);
void bf_chat__sync_bot_init_state(void);
void bf_chat__sync_bot_reset_state(void);
void bf_chat__sync_register_org_head(void);
void bf_chat__sync_register_org_mem(void);
void bf_chat__sync_register(void);
void bf_chat__sync_fallback_notify(dm_in const char *pcEntityType, dm_in const char *pcUid,
                                   dm_in const char *pcJsonOpt, dm_in bool_t bDelete);

/* BF-613: 导库两遍母岗 UID 重映射（bf_biz_chat_worker.c） */
int bf_chat__worker_import_remap_parents_db(dm_in dm_db_st *pstDb, dm_in const char *pcTag);

/* BF-620: 强退分身 SQL 与主线程冷却快照（bf_biz_chat_worker_force.c） */
#define BF_WORKER_CD_SNAP_MAX 64u
#define BF_WORKER_FORCE_SYNC_MSG_MAX 16u

typedef struct bf_worker_cd_ent
{
  char acDeviceID[BF_CHAT_DEV_CAP];
  char acVendor[32];
  char acErrCode[32];
  char acDetail[192];
  uint32 u32RemainingSec;
  int64 i64ResetAtUtcMs;
} bf_worker_cd_ent_st;

typedef struct bf_worker_cd_snap
{
  uint32 u32Count;
  bf_worker_cd_ent_st astItems[BF_WORKER_CD_SNAP_MAX];
} bf_worker_cd_snap_st;

void bf_worker__cd_snap_capture(dm_out bf_worker_cd_snap_st *pstSnap);
bool_t bf_worker__cd_snap_find(dm_in const bf_worker_cd_snap_st *pstSnap, dm_in const char *pcDev,
                               dm_in const char *pcVendor, dm_out bf_worker_cd_ent_st *pstOut);
int bf_worker__force_clear_busy_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                   dm_in int64 i64NowMs, dm_in const char *pcReasonOpt,
                                   dm_out uint32 *pu32AbortedTurnsOut,
                                   dm_out char (*paacAbortedMsgUids)[BF_CHAT_UID_CAP],
                                   dm_in uint32 u32MsgUidCap, dm_out uint32 *pu32AbortedMsgCntOut);
void bf_worker__force_post_commit(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                  dm_in const char *pcReasonOpt,
                                  dm_in const char (*paacAbortedMsgUids)[BF_CHAT_UID_CAP],
                                  dm_in uint32 u32AbortedMsgCnt);

/* BF-475: 轮中插队、安全队列手动派发、原地编辑与分段落盘内部助手（bf_biz_chat_steer.c） */
void bf_chat__snap_capture_steer(dm_io bf_chat_rt_snap_st *pstSnap, dm_in int64 i64ConvID);
bool_t bf_chat__snap_bot_can_steer(dm_in const bf_chat_rt_snap_st *pstSnap, dm_in int64 i64BotID,
                                   dm_in const char *pcVendor);
bool_t bf_chat__can_pre_flush_steer(dm_in const bf_chat_rt_snap_st *pstSnap, dm_in int64 i64ConvID,
                                    dm_in int64 i64BotID, dm_out int64 *pi64ResolvedBotOut);
int bf_chat__db_slice_turn_fed_msgs(dm_in dm_db_st *pstDb, dm_in int64 i64TurnID,
                                    dm_in int64 i64ConvID, dm_out int64 *pai64Out,
                                    dm_in uint32 u32Cap, dm_out uint32 *pu32OutCnt);
void bf_chat__format_fed_card_json(dm_in bool_t bSegment, dm_in const int64 *pai64Ids,
                                   dm_in uint32 u32Cnt, dm_out char *pcOut, dm_in size_t uCap);
void bf_chat__inject_card_abort_reason(dm_in const char *pcStatus, dm_in const char *pcUsageJson,
                                       dm_in const char *pcReplyText, dm_io char *pcCard,
                                       dm_in size_t uCap);
int bf_chat__db_active_turn_info(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                 dm_in const bf_chat_rt_snap_st *pstSnap, dm_in int64 i64NowMs,
                                 dm_out int64 *pi64TurnIDOut, dm_out int64 *pi64ConvIDOut);
int bf_chat__db_append_fed_msg_ids(dm_in dm_db_st *pstDb, dm_in int64 i64TurnID,
                                   dm_in const int64 *pi64AddIDs, dm_in uint32 u32AddCount);
bool_t bf_chat__db_turn_is_steerable(dm_in dm_db_st *pstDb, dm_in int64 i64TurnID,
                                     dm_in int64 i64BotBindEpoch);
void bf_chat__requeue_failed_steer(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                   dm_in int64 i64SteerTurnID, dm_in int iSteerRc,
                                   dm_in const int64 *pi64MsgIDs, dm_in uint32 u32Count);
void bf_chat__handle_interrupt_send_fail(dm_in int iIntRc, dm_in int64 i64TurnID,
                                         dm_in int64 i64BotID, dm_in int64 i64ConvID);

/* 派发共享 DB 助手（bf_biz_chat_dispatch.c，供 queue.c 与 dispatch.c 共用） */
bool_t bf_chat__db_is_first_session_turn(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                         dm_in int64 i64ConvID, dm_in int64 i64TurnID);
int bf_chat__db_load_active_bot(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                dm_out bf_chat_bot_st *pstBot);
int bf_chat__db_insert_turn_row(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID, dm_in int64 i64ConvID,
                                dm_in const bf_chat_bot_st *pstBot, dm_in const char *pcTriggerBy,
                                dm_in uint32 u32ChainDepth, dm_in uint32 u32ChainCount,
                                dm_in int64 i64Now, dm_out char *pcTurnUidOut,
                                dm_in size_t uTurnUidCap, dm_out int64 *pi64TurnIDOut);
int bf_chat__db_set_turn_fed_ids(dm_in dm_db_st *pstDb, dm_in int64 i64TurnID,
                                 dm_in const char *pcFedMsgIdsJson);

#define BF_CHAT_DETACH_NOTIFY_MAX 64u

typedef struct bf_chat_detached_bot
{
  int64 i64BotID;
  char acBotUID[BF_CHAT_UID_CAP];
} bf_chat_detached_bot_st;

bool_t bf_chat__db_is_proj_manager_bot(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                       dm_in int64 i64BotID, dm_in bool_t bSnapIsMgr);
int bf_chat__db_validate_parent_foreman(dm_in dm_db_st *pstDb, dm_in const bf_chat_bot_st *pstCur,
                                        dm_in bool_t bCurIsMgr, dm_in bool_t bWillBeForeman,
                                        dm_in const char *pcParentBotUID);
int bf_chat__db_clear_foreman_children(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                       dm_in const char *pcForemanUid, dm_in int64 i64NowMs,
                                       dm_out bf_chat_detached_bot_st *pastOut, dm_in uint32 u32Cap,
                                       dm_out uint32 *pu32CountOut);
void bf_chat__emit_bot_updated_push(dm_in const bf_chat_bot_st *pstBot);
void bf_chat__emit_detached_children(dm_in int64 i64ProjID,
                                     dm_in const bf_chat_detached_bot_st *pastDetached,
                                     dm_in uint32 u32Count);

/* BF-676: Mailbox 人类抢占预留内部助手（bf_biz_chat_mailbox.c） */
void bf_chat_mailbox_mark_cancelling_preempt(dm_in int64 i64BotID, dm_in int64 i64TurnID,
                                             dm_in int64 i64PreemptConvID);
int64 bf_chat_mailbox_preempt_conv(dm_in int64 i64BotID);
int64 bf_chat__snap_mailbox_preempt_conv(dm_in const bf_chat_rt_snap_st *pstSnap,
                                         dm_in int64 i64BotID);

/* 协作唤醒共享助手（bf_biz_chat_collab_finish.c） */
bool_t bf_chat__is_turn_fault_wake_msg(dm_in const char *pcText);

/* S5B-F01: 默认集群节点在线态查询钩子（bf_biz_chat.c，供 bf_chat_wire_default_hooks 接线） */
bool_t bf_chat__hook_is_device_online(dm_in const char *pcDeviceID, dm_io void *pvUser);

/* BF-696: 统一幂等系统消息入库原语（client_msg_id 去重 + 返回真实 msg_uid + 去重命中标记） */
typedef struct bf_chat_sys_msg_in
{
  int64 i64ConvID;
  int64 i64SenderBotID;
  int64 i64TurnID;
  const char *pcClientMsgID;
  const char *pcMsgKind;
  const char *pcStatus;
  const char *pcBodyText;
  const char *pcCardJson;
  const char *pcOriginDeviceID;
  int64 i64NowMs;
} bf_chat_sys_msg_in_st;

typedef struct bf_chat_sys_msg_out
{
  int64 i64MsgID;
  int64 i64ConvSeq;
  char acMsgUID[BF_CHAT_UID_CAP];
  bool_t bDedupHit;
} bf_chat_sys_msg_out_st;

int bf_chat__db_insert_system_msg_ex(dm_in dm_db_st *pstDb,
                                     dm_in const bf_chat_sys_msg_in_st *pstIn,
                                     dm_out bf_chat_sys_msg_out_st *pstOut);

/* BF-714: 事务内严格检错附件索引（blob_index_upsert + bf_biz_tool_attach_upsert_meta_db） */
int bf_chat__index_attach_json_checked_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                          dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                          dm_in const char *pcAttachmentsJson);

/* BF-846: 会话消息序号时序受约束解析、原子双遍平移与启动幂等自愈（bf_biz_chat_seq.c） */
int bf_chat__sync_resolve_msg_seq_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                     dm_in const char *pcUid, dm_in int64 i64WantSeq,
                                     dm_in int64 i64CreatedMs, dm_out int64 *pi64SeqOut,
                                     dm_out bool_t *pbShiftedOut);
int bf_chat__repair_inverted_conv_seq_init(dm_in dm_db_st *pstDb);

/* BF-1104 / BF-1106: 重启唤醒持久化续跑与空闲边界无感自动换班（bf_biz_chat_wake_replay.c） */
#define BF_WAKE_REPLAY_MAX_BOOT 16u
#define BF_WAKE_INTENT_TTL_MS 1800000LL
#define BF_WAKE_INTENT_MAX_RETRIES 2u

typedef struct bf_chat_wake_intent_in
{
  const char *pcIntentUidOpt;
  int64 i64ConvID;
  int64 i64BotID;
  const char *pcKind;
  const char *pcPayloadHashOpt;
  int64 i64TaskID;
  int64 i64NowMs;
  int64 i64TtlMsOpt;
  uint32 u32MaxRetriesOpt;
} bf_chat_wake_intent_in_st;

typedef struct bf_chat_wake_replay_cand
{
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TaskID;
  int64 i64MsgID;
  char acIntentUid[96];
  char acBotUID[BF_CHAT_UID_CAP];
  char acConvUID[BF_CHAT_UID_CAP];
  char acExecDeviceID[BF_CHAT_DEV_CAP];
  char acKind[32];
  char acFedIdsJson[256];
} bf_chat_wake_replay_cand_st;

typedef struct bf_chat_handoff_idle_ev
{
  int64 i64BotID;
  int64 i64ConvID;
  uint32 u32ContextPct;
  uint32 u32CompactCount;
  uint64 u64UsedTokens;
  uint64 u64ContextWindow;
  uint32 u32RedPctStreak;
  bool_t bForceEval;
  char acReason[48];
  char acOldSessID[128];
} bf_chat_handoff_idle_ev_st;

void bf_chat__wake_replay_reset_mem(void);
int bf_chat__wake_intent_ensure_table_db(dm_in dm_db_st *pstDb);
int bf_chat__wake_intent_record_db(dm_in dm_db_st *pstDb,
                                   dm_in const bf_chat_wake_intent_in_st *pstIn);
void bf_chat__wake_intent_ack_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                 dm_in int64 i64BotID);
void bf_chat__wake_intent_on_admit_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                      dm_in int64 i64BotID, dm_in bf_chat_mb_intent_en eIntent,
                                      dm_in bf_chat_mb_action_en eAct);
bool_t bf_chat__wake_replay_task_is_terminal_db(dm_in dm_db_st *pstDb, dm_in int64 i64TaskID);
uint32 bf_chat__wake_replay_collect_db(dm_in dm_db_st *pstDb, dm_in int64 i64NowMs,
                                       dm_out bf_chat_wake_replay_cand_st *pastOut,
                                       dm_in uint32 u32Cap);
bool_t bf_chat__wake_replay_claim_db(dm_in dm_db_st *pstDb, dm_in const char *pcIntentUid,
                                     dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                     dm_in int64 i64NowMs);
bool_t bf_chat__handoff_db_can_auto_idle(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                         dm_in int64 i64ConvID);
void bf_chat__handoff_on_idle_settled(dm_in int64 i64BotID, dm_in int64 i64ConvID);
void bf_chat__handoff_on_boundary_ev(dm_in const bf_chat_handoff_idle_ev_st *pstEv);
void bf_chat__handoff_sync_metrics(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in uint32 u32Pct,
                                   dm_in uint32 u32CompactCnt, dm_in uint32 u32RedStreak);
void bf_chat__handoff_trigger_idle_eval(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                        dm_in uint64 u64UsedTok, dm_in uint64 u64CtxWin,
                                        dm_in const char *pcReasonOpt);

/* BF-1170 Option A: 瞬态错误后有界跨会话唤醒重放（<=2次, 5s/15s 单次 sched 定时器） */
typedef struct bf_chat_wake_err_retry_req
{
  int64 i64BotID;
  int64 i64ConvID;
  int64 i64ErroredConvID;
  uint32 u32Attempt;
  char acIntentUid[96];
} bf_chat_wake_err_retry_req_st;

bool_t bf_chat__is_transient_turn_error(dm_in const char *pcErrText);
bool_t bf_chat__wake_err_find_pending_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                         dm_in int64 i64ErroredConvID, dm_in int64 i64NowMs,
                                         dm_out bf_chat_wake_err_retry_req_st *pstOut);
void bf_chat__wake_err_retry_arm(dm_in const bf_chat_wake_err_retry_req_st *pstReq);
void bf_chat__wake_err_retry_cancel(dm_in int64 i64BotID);
void bf_chat__wake_err_retry_reset_bot(dm_in int64 i64BotID);
void bf_chat__wake_err_retry_cancel_all(void);
void bf_chat__wake_err_retry_set_backoff_ms(dm_in uint32 u32FirstMs, dm_in uint32 u32SecondMs);

#endif /* BF_BIZ_CHAT_PRIV_H */
