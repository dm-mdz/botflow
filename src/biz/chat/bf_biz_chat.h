/**
 ******************************************************************************
 * @file    bf_biz_chat.h
 * @brief   B2 对话、Bot、记忆、排队撤回合并、高级输入与多 Bot 协作公开契约。
 *          严格遵循分层单向依赖（L3 biz 仅依赖 L1 DM 与 L2 svc，不反向依赖 L4 api）。
 ******************************************************************************
 */
#ifndef BF_BIZ_CHAT_H
#define BF_BIZ_CHAT_H

#include "common/bf_jbuf.h"

#include <dm/db.h>
#include <dm/errno.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ======================== 错误码常量（对齐 schema/rpc_api.json） ======================== */

#ifndef BF_MCP_E_FORBIDDEN
#define BF_MCP_E_FORBIDDEN (-204003)
#endif
#ifndef BF_CHAT_E_MEM_TOO_LONG
#define BF_CHAT_E_MEM_TOO_LONG (-207001)
#endif
#ifndef BF_CHAT_E_DISSOLVED
#define BF_CHAT_E_DISSOLVED (-207002)
#endif
#ifndef BF_CHAT_E_EXEC_OFFLINE
#define BF_CHAT_E_EXEC_OFFLINE (-207003)
#endif
#ifndef BF_CHAT_E_PAUSED
#define BF_CHAT_E_PAUSED (-207004)
#endif
#ifndef BF_CHAT_E_MANAGER_PROTECTED
#define BF_CHAT_E_MANAGER_PROTECTED (-207006)
#endif
#ifndef BF_CHAT_E_IMPORT_CORRUPT
#define BF_CHAT_E_IMPORT_CORRUPT (-207007)
#endif
#ifndef BF_CHAT_E_DEFAULT_GROUP
#define BF_CHAT_E_DEFAULT_GROUP (-207008)
#endif
#ifndef BF_CHAT_E_ALREADY_DISPATCHED
#define BF_CHAT_E_ALREADY_DISPATCHED (-207011)
#endif
#ifndef BF_CHAT_E_QUEUE_FULL
#define BF_CHAT_E_QUEUE_FULL (-207012)
#endif
#ifndef BF_CHAT_E_PINGPONG_LIMIT
#define BF_CHAT_E_PINGPONG_LIMIT (-207013)
#endif
#ifndef BF_CHAT_E_REDLINE_CONFLICT
#define BF_CHAT_E_REDLINE_CONFLICT (-207014)
#endif
#ifndef BF_CHAT_E_WORKER_QUOTA
#define BF_CHAT_E_WORKER_QUOTA (-207015)
#endif
#ifndef BF_CHAT_E_WORKER_DEPTH
#define BF_CHAT_E_WORKER_DEPTH (-207016)
#endif
#ifndef BF_CHAT_E_WORKER_BUSY
#define BF_CHAT_E_WORKER_BUSY (-207017)
#endif
#ifndef BF_CHAT_E_WORKER_RETIRED
#define BF_CHAT_E_WORKER_RETIRED (-207018)
#endif
#ifndef BF_CHAT_E_WORKER_NOT_EPHEMERAL
#define BF_CHAT_E_WORKER_NOT_EPHEMERAL (-207019)
#endif
#ifndef BF_CHAT_E_FOREMAN_INVALID
#define BF_CHAT_E_FOREMAN_INVALID (-207020)
#endif
#ifndef BF_CLUSTER_E_STALE_EPOCH
#define BF_CLUSTER_E_STALE_EPOCH (-209004)
#endif

/* ======================== 推送主题常量（与 M2 对齐） ======================== */

#define BF_CHAT_TOPIC_BOT 2u
#define BF_CHAT_TOPIC_CONV 3u
#define BF_CHAT_TOPIC_MSG 4u
#define BF_CHAT_TOPIC_TURN_STREAM 5u
#define BF_CHAT_TOPIC_TURN_METRIC 6u

/* ======================== 业务容量与硬限制常量 ======================== */

#define BF_CHAT_MEM_MAX_RUNES 4000u
#define BF_CHAT_CHAIN_DEPTH_MAX 4u
#define BF_CHAT_CHAIN_COUNT_MAX 8u
#define BF_CHAT_PAIR_PINGPONG_MAX 4u
#define BF_CHAT_PAIR_PINGPONG_TTL_MS 180000LL
#define BF_CHAT_TASK_CHAIN_DEPTH_MAX 12u
#define BF_CHAT_TASK_CHAIN_COUNT_MAX 32u
#define BF_CHAT_AUDIO_MAX_BYTES (10u * 1024u * 1024u)
#define BF_CHAT_EXPORT_MAX_BYTES (256u * 1024u * 1024u)
#define BF_CHAT_SLASH_CMD_MAX 128u
#define BF_CHAT_DEFAULT_QUEUE_MAX 32u
#define BF_CHAT_DEFAULT_AVATAR_JSON                                                                \
  "{\"kind\":\"plush\",\"plush\":{\"shape\":\"cloud\",\"color\":\"#4D8DFF\","                      \
  "\"eyes\":\"sparkle\",\"eyewear\":null,\"accessories\":[],\"accessoryColors\":{}}}"
#define BF_CHAT_HISTORY_LIMIT_MAX 200u
#define BF_CHAT_SEARCH_LIMIT_MAX 100u
#define BF_CHAT_CONV_MEMBER_MAX 64u
#define BF_CHAT_BATCH_MSG_MAX 64u
#define BF_CHAT_UID_CAP 64u
#define BF_CHAT_TURN_UID_CAP 128u
#define BF_CHAT_NAME_CAP 128u
#define BF_CHAT_SHORT_CAP 32u
#define BF_CHAT_DEV_CAP 64u
#define BF_CHAT_MODEL_CAP 128u
#define BF_CHAT_PATH_CAP 512u
#define BF_CHAT_ROLE_PROMPT_CAP 4096u
#define BF_CHAT_REDLINE_MAX_ITEMS 12u
#define BF_CHAT_REDLINE_ITEM_MAX_BYTES 160u
#define BF_CHAT_REDLINE_BLOCK_MAX_BYTES 1024u
#define BF_CHAT_POINTER_BLOCK_MAX_BYTES 768u
#define BF_CHAT_SNIPPET_CAP 256u
#define BF_CHAT_PRECOMPACT_DEFAULT_PCT 70u
#define BF_CHAT_RECOVERY_PREAMBLE_MAX 6144u
#define BF_CHAT_BLOCKS_MAX 128u
#define BF_CHAT_BLOCKS_JSON_MAX (512u * 1024u)
#define BF_CHAT_HANDOFF_SUMMARY_MAX 4096u
#define BF_CHAT_HANDOFF_PRE_SYNC_PCT 70u
#define BF_CHAT_HANDOFF_MODE_B_PCT 92u
#define BF_CHAT_HANDOFF_FALLBACK_SYNC_TOKENS 400000ULL
#define BF_CHAT_HANDOFF_MODE_B_ABS_TOKENS 520000ULL
#define BF_CHAT_HANDOFF_MODE_B_MIN_TOKENS 400000ULL
#define BF_CHAT_HANDOFF_MODE_B_MAX_TOKENS 2000000ULL
#define BF_CHAT_HANDOFF_BURST_PCT 92u
#define BF_CHAT_HANDOFF_COMPACT_YELLOW 3u
#define BF_CHAT_HANDOFF_COMPACT_RED 5u
#define BF_CHAT_HANDOFF_MIN_TURNS 2u
#define BF_CHAT_HANDOFF_COOLDOWN_MS 120000LL
#define BF_CHAT_HANDOFF_HOURLY_CAP 3u
#define BF_CHAT_HANDOFF_SAME_BLOCKER_CAP 2u
#define BF_CHAT_WORKER_MAX_ACTIVE_PER_PROJ 7u
#define BF_CHAT_WORKER_RETIRED_LIST_DEFAULT 50u
#define BF_CHAT_WORKER_RETIRED_LIST_MAX 100u
#define BF_CHAT_ORG_ROLE_CAP 16u
#define BF_CHAT_ORG_ROLE_WORKER "worker"
#define BF_CHAT_ORG_ROLE_FOREMAN "foreman"

/* ======================== 核心枚举与数据结构 ======================== */

typedef enum bf_queue_state
{
  BF_QSTATE_SENT = 0,
  BF_QSTATE_QUEUED = 1,
  BF_QSTATE_DISPATCHED = 2,
  BF_QSTATE_WITHDRAWN = 3
} bf_queue_state_en;

typedef enum bf_chat_delivery_mode
{
  BF_DELIVERY_AUTO = 0,     /* 默认：空闲直跑，同窗忙按引擎能力 Steer 或同窗安全让路，跨窗忙入队 */
  BF_DELIVERY_STEER = 1,    /* 同窗忙插队或安全让路，跨窗忙入队 */
  BF_DELIVERY_QUEUE = 2,    /* 显式入队（真 DB QUEUED，待当前轮自然结束后优先派发） */
  BF_DELIVERY_INTERRUPT = 3 /* 人类显式打断：跨窗忙也安全取消旧轮并立刻派发（BF-674 Opt A） */
} bf_chat_delivery_mode_en;

typedef enum bf_slash_layer
{
  BF_SLASH_L1_BUILTIN = 1,
  BF_SLASH_L2_ACP = 2,
  BF_SLASH_L3_SKILL = 3
} bf_slash_layer_en;

typedef enum bf_audio_block_kind
{
  BF_AUDIO_KIND_AUDIO = 1, /* ACP_B_AUDIO 直发 */
  BF_AUDIO_KIND_LINK = 2   /* 降级为 ACP_B_LINK 普通文件引用 */
} bf_audio_block_kind_en;

typedef struct bf_slash_cmd
{
  bf_slash_layer_en eLayer;
  char acName[64];
  char acDesc[256];
  char acArgHint[128];
  char acSource[64];
} bf_slash_cmd_st;

/* 掩码写 Bot 设备绑定参数（BF-268 防误覆盖核心结构） */
#define BF_BIND_MASK_VENDOR (1u << 0)
#define BF_BIND_MASK_MODEL (1u << 1)
#define BF_BIND_MASK_EFFORT (1u << 2)
#define BF_BIND_MASK_PERM_MODE (1u << 3)
#define BF_BIND_MASK_SERVICE_TIER (1u << 4)
#define BF_BIND_MASK_ENABLED (1u << 5)

typedef struct bf_bot_bind_patch
{
  uint32 u32Mask;
  int64 i64BotID;
  char acDeviceID[BF_CHAT_DEV_CAP];
  char acVendor[BF_CHAT_SHORT_CAP];
  char acModel[BF_CHAT_MODEL_CAP];
  char acEffort[BF_CHAT_SHORT_CAP];
  char acPermMode[BF_CHAT_SHORT_CAP];
  char acServiceTier[BF_CHAT_SHORT_CAP];
  bool_t bEnabled;
} bf_bot_bind_patch_st;

#define BF_CHAT_MCP_BINDINGS_CAP 4096u

typedef struct bf_chat_role
{
  int64 i64ID;
  char acRoleUID[BF_CHAT_UID_CAP];
  int64 i64ProjID;
  char acName[BF_CHAT_NAME_CAP];
  char acRolePrompt[BF_CHAT_ROLE_PROMPT_CAP];
  bool_t bKeepExistingPrompt;
  char acMcpBindingsJson[BF_CHAT_MCP_BINDINGS_CAP];
  bool_t bHasMcpBindings;
  int64 i64CreatedMs;
  int64 i64UpdatedMs;
} bf_chat_role_st;

typedef struct bf_chat_group
{
  int64 i64ID;
  char acGroupUID[BF_CHAT_UID_CAP];
  int64 i64ProjID;
  char acName[BF_CHAT_NAME_CAP];
  bool_t bCollapsed;
  int32 i32SortOrder;
  int64 i64CreatedMs;
  int64 i64UpdatedMs;
} bf_chat_group_st;

typedef struct bf_chat_bot
{
  int64 i64ID;
  char acBotUID[BF_CHAT_UID_CAP];
  int64 i64ProjID;
  int64 i64RoleID;
  int64 i64GroupID;
  char acName[BF_CHAT_NAME_CAP];
  char acRole[BF_CHAT_NAME_CAP];
  char acAvatarJson[512];
  bool_t bPinned;
  bool_t bHidden;
  int32 i32SortOrder;
  bool_t bHandoffSummary;
  char acExecDeviceID[BF_CHAT_DEV_CAP];
  int64 i64BindEpoch;
  /* 当前执行设备绑定摘要 */
  char acVendor[BF_CHAT_SHORT_CAP];
  char acModel[BF_CHAT_MODEL_CAP];
  char acEffort[BF_CHAT_SHORT_CAP];
  char acPermMode[BF_CHAT_SHORT_CAP];
  char acServiceTier[BF_CHAT_SHORT_CAP];
  bool_t bSkipPerms;
  bool_t bPaused;
  int64 i64DmConvID;
  int64 i64CreatedMs;
  int64 i64UpdatedMs;
  char acRolePrompt[BF_CHAT_ROLE_PROMPT_CAP];
  uint32 u32ProjActiveBotCount;
  int64 i64RoleUpdatedMs;
  int64 i64LastCompletedAtMs;
  int64 i64ParentBotID;                 /* 由 parent_bot_uid LEFT JOIN 派生的本地母岗 ID，无则 0 */
  char acParentBotUID[BF_CHAT_UID_CAP]; /* 跨机/导库唯一母岗锚点，常驻岗为空串 */
  bool_t bEphemeral;                    /* DM_TRUE = 临时分身，DM_FALSE = 常驻岗 */
  int64 i64RetiredMs;                   /* >0 = 已收缩归档时间戳（UTC ms），0 = 活跃 */
  char acOrgRole[BF_CHAT_ORG_ROLE_CAP]; /* "worker" | "foreman"（一级由 manager_bot_id 标识） */
  uint32 u32VaultFillMask;              /* BF-715: 0=none, 1=term, 2=browser, 3=all */
  char acMcpBindingsJson[BF_CHAT_MCP_BINDINGS_CAP]; /* T4-ISS-07: declarative role->MCP JSON */
} bf_chat_bot_st;

#define BF_VAULT_FILL_NONE 0u
#define BF_VAULT_FILL_TERM (1u << 0u)
#define BF_VAULT_FILL_BROWSER (1u << 1u)
#define BF_VAULT_FILL_ALL (BF_VAULT_FILL_TERM | BF_VAULT_FILL_BROWSER)

typedef struct bf_chat_bot_create_in
{
  int64 i64ProjID;
  const char *pcName;
  const char *pcRole;
  int64 i64RoleID;
  int64 i64GroupID;
  const char *pcVendor;
  const char *pcModel;
  const char *pcEffort;
  const char *pcPermMode;
  const char *pcServiceTier;
  const char *pcAvatarJson;
  bool_t bPinned;
  bool_t bHandoffSummary;
  const char *pcExecDeviceID;
  int64 i64ForkFromBotID;
  const char *pcOrgRole;   /* 可选："worker"（默认）| "foreman" */
  uint32 u32VaultFillMask; /* BF-715: 可选 0..3，默认 0（fail-closed） */
} bf_chat_bot_create_in_st;

typedef struct bf_chat_bot_create_out
{
  int64 i64BotID;
  char acBotUID[BF_CHAT_UID_CAP];
  int64 i64RoleID;
  int64 i64DmConvID;
  char acExecDeviceID[BF_CHAT_DEV_CAP];
  int64 i64BindEpoch;
} bf_chat_bot_create_out_st;

/* Bot 掩码更新（未置位字段保持原值绝不覆写） */
#define BF_BOT_UPD_NAME (1u << 0)
#define BF_BOT_UPD_GROUP (1u << 1)
#define BF_BOT_UPD_ROLE (1u << 2)
#define BF_BOT_UPD_AVATAR (1u << 3)
#define BF_BOT_UPD_PINNED (1u << 4)
#define BF_BOT_UPD_HIDDEN (1u << 5)
#define BF_BOT_UPD_SORT (1u << 6)
#define BF_BOT_UPD_HANDOFF (1u << 7)
#define BF_BOT_UPD_ROLE_NAME (1u << 8)
#define BF_BOT_UPD_ORG_ROLE (1u << 9)
#define BF_BOT_UPD_PARENT_BOT_UID (1u << 10)
#define BF_BOT_UPD_VAULT_FILL_MASK (1u << 11)
#define BF_BOT_UPD_VAULT_FILL_TERM (1u << 12)
#define BF_BOT_UPD_VAULT_FILL_BROWSER (1u << 13)

typedef struct bf_chat_bot_update_in
{
  int64 i64BotID;
  uint32 u32BotMask;
  const char *pcName;
  const char *pcRole;
  int64 i64GroupID;
  int64 i64RoleID;
  const char *pcAvatarJson;
  bool_t bPinned;
  bool_t bHidden;
  int32 i32SortOrder;
  bool_t bHandoffSummary;
  bf_bot_bind_patch_st stBindPatch; /* u32Mask == 0 时完全不触碰绑定表 */
  const char *pcOrgRole;            /* BF_BOT_UPD_ORG_ROLE: "worker" | "foreman" */
  bool_t bSetParentBotUID;          /* 兼容标志：置 DM_TRUE 等价置 BF_BOT_UPD_PARENT_BOT_UID */
  const char *pcParentBotUID;       /* 常驻 worker 归属同项目二级工头 UID，空串表示解除 */
  bool_t bHasVaultFillMask;         /* 置 DM_TRUE 等价置 BF_BOT_UPD_VAULT_FILL_MASK */
  uint32 u32VaultFillMask;          /* BF-715: 精确掩码 0..3 */
  bool_t bHasVaultFillTerm;         /* 置 DM_TRUE 等价置 BF_BOT_UPD_VAULT_FILL_TERM */
  bool_t bVaultFillTerm;            /* BF-715: 独立切换终端代填位（保留浏览器位） */
  bool_t bHasVaultFillBrowser;      /* 置 DM_TRUE 等价置 BF_BOT_UPD_VAULT_FILL_BROWSER */
  bool_t bVaultFillBrowser;         /* BF-715: 独立切换浏览器代填位（保留终端位） */
} bf_chat_bot_update_in_st;

#define BF_CHAT_CONV_MEMBER_META_MAX 8u

typedef struct bf_chat_conv_member_info
{
  int64 i64BotID;
  int64 i64ProjID;
  bool_t bCrossProject;
  char acName[64];
  char acRoleName[64];
  char acProjName[64];
} bf_chat_conv_member_info_st;

typedef struct bf_chat_conv
{
  int64 i64ID;
  char acConvUID[BF_CHAT_UID_CAP];
  int64 i64ProjID;
  char acKind[BF_CHAT_SHORT_CAP]; /* dm_human | named_group */
  char acTitle[BF_CHAT_NAME_CAP];
  int64 i64GroupID;
  bool_t bPinned;
  bool_t bDissolved;
  bool_t bCrossProject;
  int64 i64LastSeq;
  int64 i64LastReadSeq;
  int64 i64UnreadCount;
  int64 i64LastMsgMs;
  uint32 u32MemberCount;
  int64 ai64MemberBotIDs[BF_CHAT_CONV_MEMBER_MAX];
  uint32 u32MemberInfoCount;
  bf_chat_conv_member_info_st astMembers[BF_CHAT_CONV_MEMBER_META_MAX];
} bf_chat_conv_st;

typedef struct bf_chat_conv_create_in
{
  int64 i64ProjID;
  const char *pcKind;
  const char *pcTitle;
  int64 i64GroupID;
  const int64 *pi64MemberBotIDs;
  uint32 u32MemberCount;
} bf_chat_conv_create_in_st;

#define BF_CONV_UPD_TITLE (1u << 0)
#define BF_CONV_UPD_PINNED (1u << 1)
#define BF_CONV_UPD_GROUP (1u << 2)
#define BF_CONV_UPD_MARK_READ (1u << 3)
#define BF_CONV_UPD_MEMBERS (1u << 4)

typedef struct bf_chat_conv_update_in
{
  int64 i64ConvID;
  uint32 u32Mask;
  const char *pcTitle;
  bool_t bPinned;
  int64 i64GroupID;
  int64 i64MarkReadSeq;
  const int64 *pi64MemberBotIDs;
  uint32 u32MemberCount;
} bf_chat_conv_update_in_st;

typedef struct bf_chat_msg
{
  int64 i64ID;
  char acMsgUID[BF_CHAT_UID_CAP];
  int64 i64ConvID;
  int64 i64ConvSeq;
  char acClientMsgID[BF_CHAT_UID_CAP];
  char acSenderType[16]; /* human | bot | system */
  int64 i64SenderBotID;
  char acMsgKind[16]; /* text | compaction | notice | card | system */
  char *pcBodyText;   /* 由 dm_malloc_tag 分配，调用 bf_chat_msg_free_fields 释放 */
  char *pcCardJson;
  char *pcAttachmentsJson;
  char *pcThinkingText;  /* BF-385: 思考过程正文（持久化 + 集群同步），同上释放 */
  int64 i64ThinkingMs;   /* BF-385: 思考耗时（毫秒） */
  char *pcBlocksJson;    /* BF-497: 单轮穿插时间线 blocks_json，同上释放 */
  int64 i64FinishedAtMs; /* BF-497: 精确完成时间戳（毫秒），旧消息为 0 */
  bf_queue_state_en eQueueState;
  int64 i64ReplyToMsgID;
  int64 i64FedTurnID;
  int64 i64TurnID;
  char acTurnUID[BF_CHAT_TURN_UID_CAP];
  char acFedTurnUID[BF_CHAT_TURN_UID_CAP];
  char acStatus[16]; /* streaming | done | aborted | error */
  char acOriginDeviceID[BF_CHAT_DEV_CAP];
  int64 i64CreatedMs;
  int64 i64UpdatedMs;
} bf_chat_msg_st;

typedef struct bf_chat_msg_send_in
{
  int64 i64ConvID;
  int64 i64TargetBotID; /* 可选：单聊自动推导；群聊可指定 */
  char acConvUID[BF_CHAT_UID_CAP];
  char acBotUID[BF_CHAT_UID_CAP];
  char acReplyToMsgUID[BF_CHAT_UID_CAP];
  const char *pcClientMsgID;
  const char *pcSenderType; /* 默认 "human" */
  int64 i64SenderBotID;
  const char *pcBodyText;
  const char *pcAttachmentsJson; /* NULL 或 "[]" */
  int64 i64ReplyToMsgID;
  const char *pcOriginDeviceID;
  bf_chat_delivery_mode_en eDeliveryMode; /* auto=0 / steer=1 / queue=2 / interrupt=3 */
} bf_chat_msg_send_in_st;

typedef struct bf_chat_msg_send_out
{
  int64 i64MsgID;
  char acMsgUID[BF_CHAT_UID_CAP];
  char acClientMsgID[BF_CHAT_UID_CAP];
  int64 i64ConvSeq;
  bf_queue_state_en eQueueState;
  int64 i64TurnID;
  char acTurnUID[BF_CHAT_TURN_UID_CAP];
  bool_t bDedupHit;
  bool_t bExecDeviceOffline;
  char acActualDeliveryMode[32]; /* "immediate" | "steered" | "queued" | "withdrawn" */
} bf_chat_msg_send_out_st;

typedef struct bf_chat_withdraw_out
{
  int64 i64MsgID;
  int64 i64ConvID;
  char *pcBodyText;        /* 须调用 bf_chat_withdraw_out_free 释放 */
  char *pcAttachmentsJson; /* 须调用 bf_chat_withdraw_out_free 释放 */
} bf_chat_withdraw_out_st;

typedef struct bf_chat_dispatch_out
{
  int64 i64TurnID;
  char acTurnUID[BF_CHAT_TURN_UID_CAP];
  int64 i64ConvID;
  int64 i64BotID;
  char acBotUID[BF_CHAT_UID_CAP];
  char acConvUID[BF_CHAT_UID_CAP];
  char acExecDeviceID[BF_CHAT_DEV_CAP];
  int64 i64BindEpoch;
  uint32 u32FedCount;
  int64 ai64FedMsgIDs[BF_CHAT_BATCH_MSG_MAX];
  int64 i64FirstMsgID;
  int64 i64LastMsgID;
  char *pcFedMsgIdsJson;   /* 须调用 bf_chat_dispatch_out_free 释放 */
  char *pcMergedPrompt;    /* 须调用 bf_chat_dispatch_out_free 释放 */
  char *pcDedupAttachJson; /* 须调用 bf_chat_dispatch_out_free 释放 */
  uint32 u32UniqueAttachCount;
  uint32 u32DedupSkippedCount;
  char acConvKind[BF_CHAT_SHORT_CAP]; /* dm_human | dm_bot | named_group */
  int64 i64PeerBotID;                 /* dm_bot 对端 Bot ID（非 dm_bot 为 0） */
} bf_chat_dispatch_out_st;

typedef struct bf_chat_search_item
{
  int64 i64MsgID;
  int64 i64ConvID;
  int64 i64ConvSeq;
  char acSnippet[BF_CHAT_SNIPPET_CAP];
  int64 i64CreatedMs;
} bf_chat_search_item_st;

typedef struct bf_chat_mem
{
  char acScope[16]; /* global | bot */
  int64 i64BotID;
  char *pcContent; /* 须调用 bf_chat_mem_free 释放 */
  uint32 u32RuneCount;
  int64 i64UpdatedMs;
} bf_chat_mem_st;

typedef struct bf_chat_session_ref
{
  int64 i64ID;
  int64 i64BotID;
  int64 i64ConvID;
  char acDeviceID[BF_CHAT_DEV_CAP];
  char acVendor[BF_CHAT_SHORT_CAP];
  char acNativeSessID[128];
  char acCwdNorm[BF_CHAT_PATH_CAP];
  bool_t bSkipPerms;
  int64 i64LastSeenConvSeq;
  int64 i64CreatedMs;
  int64 i64UpdatedMs;
} bf_chat_session_ref_st;

typedef struct bf_chat_slash_exec_out
{
  char acMode[32]; /* "native" | "handoff_fallback" | "builtin" */
  int64 i64TurnID;
  int64 i64CompactionMsgID;
  bool_t bSessionReset;
  char acOutput[2048];
} bf_chat_slash_exec_out_st;

typedef struct bf_chat_audio_in
{
  bool_t bCapAudio;
  const char *pcMime;
  uint64 u64SizeBytes;
  const char *pcFilePath;
} bf_chat_audio_in_st;

typedef struct bf_chat_audio_res
{
  bf_audio_block_kind_en eBlockKind;
  bool_t bDowngraded;
  char acReason[32]; /* "" | "size_exceeded" | "unsupported" */
} bf_chat_audio_res_st;

typedef struct bf_chat_usage_ev
{
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64TurnID;
  int64 i64BotID;
  const char *pcVendor;
  const char *pcModel;
  uint64 u64UsedTokens;
  uint64 u64ContextWindow; /* 0 时按目录兜底；显式 size==0 测例经 bZeroWindowExplicit 置 pct=0 */
  bool_t bZeroWindowExplicit;
  bool_t bContextKnown;
  const char *pcContextSource; /* "authoritative" | "estimated" | "compacted" | "none" */
  uint64 u64InTokens;
  uint64 u64OutTokens;
  uint64 u64CachedInputTokens;
  double dOutputTps;
  double dCacheHitRate;
  int64 i64TtftMs;
  int64 i64ElapsedMs;
} bf_chat_usage_ev_st;

typedef struct bf_chat_conv_telemetry
{
  bool_t bPresent;
  bool_t bContextKnown;
  int64 i64TurnID;
  int64 i64BotID;
  uint64 u64UsedTokens;
  uint64 u64ContextWindow;
  char acContextSource[16]; /* "authoritative" | "estimated" | "compacted" | "none" */
  int64 i64TtftMs;
  int64 i64ElapsedMs;
  double dOutputTps;
  double dCacheHitRate;
  uint64 u64InputTokens;
  uint64 u64OutputTokens;
  uint64 u64CachedInputTokens;
  char acLastTurnStatus[24]; /* "done" | "aborted" | "error" | "interrupted" | "" */
} bf_chat_conv_telemetry_st;

typedef struct bf_chat_metric_out
{
  uint64 u64UsedTokens;
  uint64 u64ContextWindow;
  uint32 u32Pct; /* 0..100，严禁 NaN/除零 */
  double dOutputTps;
  double dCacheHitRate;
  int64 i64TtftMs;
  bool_t bPreCompactTriggered;
} bf_chat_metric_out_st;

typedef void (*bf_chat_precompact_cb)(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                      dm_in uint32 u32ContextPct, dm_in uint32 u32ThresholdPct,
                                      dm_io void *pvUser);

typedef struct bf_chat_compact_hook_cfg
{
  uint32 u32PreCompactPct; /* 默认 75，0=禁用 */
  char acStateFile[BF_CHAT_PATH_CAP];
  char acRosterFile[BF_CHAT_PATH_CAP];
  bf_chat_precompact_cb pfOnPreCompact;
  void *pvUser;
} bf_chat_compact_hook_cfg_st;

typedef struct bf_chat_compaction_ev
{
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TurnID;
  int64 i64MsgID; /* chunk/done 时传入 start 返回的 msg_id */
  uint64 u64BeforeTokens;
  uint64 u64AfterTokens;
  const char *pcMode; /* "native" | "handoff_fallback" */
  const char *pcDeltaSummary;
} bf_chat_compaction_ev_st;

typedef struct bf_chat_notice_ev
{
  int64 i64ConvID;
  int64 i64BotID;
  const char *pcLevel; /* "info" | "warn" | "error" */
  const char *pcCode;
  const char *pcMessage;
} bf_chat_notice_ev_st;

typedef struct bf_chat_wake_req
{
  int64 i64ConvID;
  int64 i64SenderBotID; /* 0 表示人类 */
  const char *pcSenderType;
  const char *pcBodyText;
  const char *pcClientMsgID;     /* BF-696: 可选幂等键（经 idx_chat_msg_client_dedup 去重） */
  const char *pcAttachmentsJson; /* BF-714: 可选附件 JSON 数组（NULL/"" 默认 "[]"） */
  bool_t bTriggerWake;           /* 显式唤醒开关（dm_bot 默认 DM_FALSE，需显式 wake=true） */
  bool_t bUseDefaultDmBotNoWake; /* 仅当未显式传 wake/trigger_wake 时置 DM_TRUE */
  uint32 u32CurChainDepth;
  uint32 u32CurChainCount;
} bf_chat_wake_req_st;

typedef struct bf_chat_wake_res
{
  int64 i64MsgID;
  int64 i64ConvSeq;
  uint32 u32WokenCount;
  int64 ai64WokenBotIDs[BF_CHAT_CONV_MEMBER_MAX];
  uint32 au32WantWake[BF_CHAT_CONV_MEMBER_MAX]; /* 1=普通唤醒, 3=task_chain */
  bool_t bSuppressedByMarker;
  bool_t bPingPongLimited;
  int64 i64SystemNoticeMsgID;
} bf_chat_wake_res_st;

typedef struct bf_chat_unread_item
{
  int64 i64ID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64MsgID;
  int64 i64ConvSeq;
  uint32 u32WantWake;
  uint32 u32ChainDepth;
  uint32 u32ChainCount;
  int64 i64ConsumedTurnID;
} bf_chat_unread_item_st;

/* ======================== 依赖注入钩子与异步回调 ======================== */

typedef bool_t (*bf_chat_dev_online_fn)(dm_in const char *pcDeviceID, dm_io void *pvUser);
typedef bool_t (*bf_chat_bot_paused_fn)(dm_in int64 i64BotID, dm_out char *pcReason,
                                        dm_in size_t uCap, dm_io void *pvUser);
typedef bool_t (*bf_chat_is_mgr_bot_fn)(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                        dm_io void *pvUser);
typedef int (*bf_chat_push_emit_fn)(dm_in uint16 u16TopicID, dm_in const char *pcKey,
                                    dm_in const char *pcJson, dm_in uint32 u32Len,
                                    dm_io void *pvUser);
typedef int (*bf_chat_sync_change_fn)(dm_in const char *pcEntityType, dm_in const char *pcUid,
                                      dm_in const char *pcJsonOpt, dm_io void *pvUser);
typedef int (*bf_chat_sync_delete_fn)(dm_in const char *pcEntityType, dm_in const char *pcUid,
                                      dm_io void *pvUser);
typedef int (*bf_chat_list_skills_fn)(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                      dm_out bf_slash_cmd_st *pastOut, dm_in uint32 u32Cap,
                                      dm_out uint32 *pu32Count, dm_io void *pvUser);
typedef void (*bf_chat_on_dispatch_fn)(dm_in const bf_chat_dispatch_out_st *pstDisp,
                                       dm_io void *pvUser);
typedef int (*bf_chat_pause_bot_fn)(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                    dm_in const char *pcReason, dm_io void *pvUser);
typedef uint32 (*bf_chat_list_live_turns_fn)(dm_out int64 *pi64TurnIDs, dm_in uint32 u32Cap,
                                             dm_io void *pvUser);
typedef void (*bf_chat_on_session_reset_fn)(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                            dm_in uint64 u64AfterTokens, dm_io void *pvUser);
typedef void (*bf_chat_on_handoff_reset_fn)(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                            dm_io void *pvUser);
typedef bool_t (*bf_chat_can_steer_fn)(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                       dm_in const char *pcVendorOpt, dm_io void *pvUser);
typedef void (*bf_chat_flush_partial_fn)(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                         dm_io void *pvUser);
typedef int (*bf_chat_on_steer_fn)(dm_in const bf_chat_dispatch_out_st *pstDisp,
                                   dm_io void *pvUser);
typedef int (*bf_chat_interrupt_send_fn)(dm_in int64 i64TurnID, dm_in int64 i64BotID,
                                         dm_in int64 i64ConvID, dm_in int64 i64MsgID,
                                         dm_in bool_t bResumeOldConv, dm_io void *pvUser);
typedef uint32 (*bf_chat_worker_retire_stop_fn)(dm_in int64 i64BotID, dm_io void *pvUser);
typedef int64 (*bf_chat_worker_force_cancel_fn)(dm_in int64 i64BotID, dm_io void *pvUser);
typedef bool_t (*bf_chat_exec_dev_allowed_fn)(dm_in const char *pcDeviceID, dm_io void *pvUser);
typedef void (*bf_chat_role_mcp_changed_fn)(dm_in int64 i64ProjID, dm_in int64 i64BotIDOpt,
                                            dm_in int64 i64RoleIDOpt, dm_in const char *pcReason);

typedef struct bf_biz_chat_hooks
{
  const char *pcLocalDeviceID;
  uint32 u32QueueMaxPerConv;
  bf_chat_dev_online_fn pfIsDeviceOnline;
  bf_chat_bot_paused_fn pfIsBotPaused;
  bf_chat_is_mgr_bot_fn pfIsManagerBot;
  bf_chat_push_emit_fn pfPushEmit;
  bf_chat_sync_change_fn pfSyncChange;
  bf_chat_sync_delete_fn pfSyncDelete;
  bf_chat_list_skills_fn pfListSkills;
  bf_chat_on_dispatch_fn pfOnDispatch;
  bf_chat_pause_bot_fn pfOnPauseBot;
  bf_chat_list_live_turns_fn pfListLiveTurns;
  bf_chat_list_live_turns_fn pfListRemoteLiveTurns;
  bf_chat_on_session_reset_fn pfOnSessionReset;
  bf_chat_on_handoff_reset_fn pfOnHandoffReset;
  bf_chat_can_steer_fn pfCanSteer;
  bf_chat_flush_partial_fn pfFlushPartial;
  bf_chat_on_steer_fn pfOnSteer;
  bf_chat_interrupt_send_fn pfOnInterruptAndSend;
  bf_chat_worker_retire_stop_fn pfOnWorkerRetireStop;
  bf_chat_worker_force_cancel_fn pfOnWorkerForceCancelTurn;
  bf_chat_exec_dev_allowed_fn pfIsExecDeviceAllowed;
  bf_chat_role_mcp_changed_fn pfOnRoleMcpChanged;
  void *pvUser;
} bf_biz_chat_hooks_st;

typedef void (*bf_chat_rc_cb)(dm_in int iRc, dm_io void *pvUser);
typedef void (*bf_chat_id_cb)(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid,
                              dm_io void *pvUser);
typedef void (*bf_chat_role_list_cb)(dm_in int iRc, dm_in const bf_chat_role_st *pastRoles,
                                     dm_in uint32 u32Count, dm_io void *pvUser);
typedef void (*bf_chat_group_list_cb)(dm_in int iRc, dm_in const bf_chat_group_st *pastGroups,
                                      dm_in uint32 u32Count, dm_io void *pvUser);
typedef void (*bf_chat_bot_create_cb)(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                                      dm_io void *pvUser);
typedef void (*bf_chat_bot_get_cb)(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot,
                                   dm_io void *pvUser);
typedef void (*bf_chat_bot_list_cb)(dm_in int iRc, dm_in const bf_chat_bot_st *pastBots,
                                    dm_in uint32 u32Count, dm_io void *pvUser);
typedef void (*bf_chat_conv_list_cb)(dm_in int iRc, dm_in const bf_chat_conv_st *pastConvs,
                                     dm_in uint32 u32Count, dm_io void *pvUser);
typedef void (*bf_chat_msg_send_cb)(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut,
                                    dm_io void *pvUser);
typedef void (*bf_chat_withdraw_cb)(dm_in int iRc, dm_in const bf_chat_withdraw_out_st *pstOut,
                                    dm_io void *pvUser);
typedef void (*bf_chat_dispatch_cb)(dm_in int iRc, dm_in const bf_chat_dispatch_out_st *pstOut,
                                    dm_io void *pvUser);
typedef struct bf_chat_async_turn_open_out
{
  int64 i64ConvID;
  int64 i64TurnID;
  int64 i64MsgID;
  int64 i64ConvSeq;
  char acMsgUID[BF_CHAT_UID_CAP];
} bf_chat_async_turn_open_out_st;
typedef void (*bf_chat_async_turn_open_cb)(dm_in int iRc,
                                           dm_in const bf_chat_async_turn_open_out_st *pstOut,
                                           dm_io void *pvUser);
typedef void (*bf_chat_msg_list_cb)(dm_in int iRc, dm_in const bf_chat_msg_st *pastMsgs,
                                    dm_in uint32 u32Count, dm_in bool_t bHasMore,
                                    dm_io void *pvUser);
typedef void (*bf_chat_msg_history_ex_cb)(dm_in int iRc, dm_in const bf_chat_msg_st *pastMsgs,
                                          dm_in uint32 u32Count, dm_in bool_t bHasMore,
                                          dm_in const bf_chat_conv_telemetry_st *pstTelOpt,
                                          dm_io void *pvUser);
typedef void (*bf_chat_search_cb)(dm_in int iRc, dm_in const bf_chat_search_item_st *pastItems,
                                  dm_in uint32 u32Count, dm_in int64 i64Total, dm_io void *pvUser);
typedef void (*bf_chat_mem_cb)(dm_in int iRc, dm_in const bf_chat_mem_st *pstMem,
                               dm_io void *pvUser);
typedef void (*bf_chat_sess_list_cb)(dm_in int iRc, dm_in const bf_chat_session_ref_st *pastSess,
                                     dm_in uint32 u32Count, dm_io void *pvUser);
typedef void (*bf_chat_sess_find_cb)(dm_in int iRc, dm_in bool_t bFound,
                                     dm_in const bf_chat_session_ref_st *pstSess,
                                     dm_io void *pvUser);
typedef void (*bf_chat_recovery_ctx_cb)(dm_in int iRc, dm_in const char *pcContext,
                                        dm_in size_t uLen, dm_io void *pvUser);
typedef void (*bf_chat_epoch_cb)(dm_in int iRc, dm_in int64 i64NewEpoch, dm_io void *pvUser);
typedef void (*bf_chat_slash_exec_cb)(dm_in int iRc, dm_in const bf_chat_slash_exec_out_st *pstOut,
                                      dm_io void *pvUser);
typedef void (*bf_chat_wake_cb)(dm_in int iRc, dm_in const bf_chat_wake_res_st *pstRes,
                                dm_io void *pvUser);
typedef struct bf_chat_turn_finish_in
{
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  const char *pcReplyText;
  const char *pcThinkingText;
  int64 i64ThinkingMs;
  const char *pcBlocksJson; /* BF-497: 可选，NULL/空自动规整为 "[]" */
  const char *pcUsageJson;
  const char *pcStatus;
} bf_chat_turn_finish_in_st;

/* ======================== BF-490: dao 双表水位无感换班 ======================== */

typedef enum bf_chat_watermark_zone
{
  BF_WM_ZONE_GREEN = 0,
  BF_WM_ZONE_YELLOW = 1,
  BF_WM_ZONE_RED = 2
} bf_chat_watermark_zone_en;

typedef enum bf_chat_handoff_action
{
  BF_HANDOFF_ACT_NONE = 0,
  BF_HANDOFF_ACT_PRE_COMPACT_SYNC_ADVISED = 1,
  BF_HANDOFF_ACT_YELLOW_BOUNDARY_ONLY = 2,
  BF_HANDOFF_ACT_AUTO_HANDOFF = 3,
  BF_HANDOFF_ACT_BLOCKED_GUARD = 4,
  BF_HANDOFF_ACT_CIRCUIT_OPEN = 5
} bf_chat_handoff_action_en;

typedef struct bf_chat_handoff_eval_in
{
  int64 i64BotID;
  int64 i64ConvID;
  uint32 u32ContextPct;
  uint32 u32CompactCount;
  uint64 u64UsedTokens;
  uint64 u64ContextWindow;
  bool_t bIsIdleBoundary;
  bool_t bHasPendingApproval;
  bool_t bTaskBoundary;
  bool_t bManualTrigger;
  bool_t bCrashRecovery;
  bool_t bIsManager;
  int64 i64NowMs;
  const char *pcBlockerFpOpt;
} bf_chat_handoff_eval_in_st;

typedef struct bf_chat_handoff_eval_out
{
  bf_chat_watermark_zone_en eTableAZone;
  bf_chat_watermark_zone_en eTableBZone;
  bf_chat_watermark_zone_en eOverallZone;
  bf_chat_handoff_action_en eAction;
  char acReason[48];
  char acGuardCode[16];
  uint32 u32HighPctStreak;
  uint32 u32TurnsSinceHandoff;
  uint32 u32HourlyCount;
  uint32 u32SameBlockerStreak;
} bf_chat_handoff_eval_out_st;

typedef struct bf_chat_redline_set_in
{
  int64 i64BotID;
  int64 i64ConvID;
  uint64 u64ExpectedRev;
  bool_t bForceReplace;
  bool_t bSupersedeOldSummary;
  const char *pcSourceOpt;
  const char *const *ppcItems;
  uint32 u32ItemCount;
  const char *pcStateFileOpt;
  const char *pcHandoffFileOpt;
  const char *pcWorkDirOpt;
} bf_chat_redline_set_in_st;

typedef struct bf_chat_redline_state
{
  int64 i64BotID;
  int64 i64ConvID;
  uint64 u64Rev;
  int64 i64UpdatedMs;
  char acSource[32];
  uint32 u32ItemCount;
  char aacItems[BF_CHAT_REDLINE_MAX_ITEMS][BF_CHAT_REDLINE_ITEM_MAX_BYTES + 1u];
  char acStateFile[BF_CHAT_PATH_CAP];
  char acHandoffFile[BF_CHAT_PATH_CAP];
  char acWorkDir[BF_CHAT_PATH_CAP];
} bf_chat_redline_state_st;

typedef void (*bf_chat_redline_cb)(dm_in int iRc, dm_in const bf_chat_redline_state_st *pstState,
                                   dm_io void *pvUser);
typedef void (*bf_chat_preamble_invalidate_fn)(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                               dm_io void *pvUser);

typedef struct bf_chat_memory_snapshot
{
  char *pcGlobalContent;
  int64 i64GlobalUpdatedMs;
  char *pcBotContent;
  int64 i64BotUpdatedMs;
} bf_chat_memory_snapshot_st;

typedef void (*bf_chat_memory_snapshot_cb)(dm_in int iRc,
                                           dm_in const bf_chat_memory_snapshot_st *pstSnap,
                                           dm_io void *pvUser);

typedef struct bf_chat_handoff_status
{
  int64 i64BotID;
  int64 i64ConvID;
  char acWatermarkZone[16];
  uint32 u32CompactCount;
  uint32 u32HandoffCount;
  int64 i64LastHandoffMs;
  int64 i64LastCompactMs;
  uint32 u32LastContextPct;
  uint32 u32HighPctStreak;
  uint32 u32TurnsSinceHandoff;
  uint32 u32HourlyCount;
  uint32 u32SameBlockerStreak;
  bool_t bCircuitOpen;
  bool_t bPendingAfterTurn;
  char acOldSessID[128];
  char acSummary[BF_CHAT_HANDOFF_SUMMARY_MAX + 1u];
  bf_chat_redline_state_st stRedline;
} bf_chat_handoff_status_st;

typedef enum bf_chat_handoff_mode
{
  BF_CHAT_HANDOFF_MODE_HANDOFF = 0,
  BF_CHAT_HANDOFF_MODE_CLEAN = 1
} bf_chat_handoff_mode_en;

typedef struct bf_chat_handoff_trigger_in
{
  int64 i64BotID;
  int64 i64ConvID;
  const char *pcReasonOpt;
  const char *pcModeOpt;
  const char *pcSelfSummaryOpt;
  const char *pcOldSessOpt;
  const char *pcNewSessOpt;
  const char *pcBlockerFpOpt;
  uint64 u64BeforeTokens;
  uint64 u64ContextWindow;
  bool_t bManual;
  bool_t bForceFallback;
  bool_t bDeferAfterTurn;
  bool_t bSkipSummary; /* W7.5: QA 冷盲质检跳过历史摘要，仅重置会话与落审计锚点 */
  const char *pcHandoffFileOpt;
  const char *pcStateFileOpt;
  const char *pcMustReadJsonOpt;
  bf_chat_handoff_mode_en eMode; /* 0=交接更换（默认），1=干净创建 */
  bool_t bClearRedlines;         /* DM_TRUE=清空置顶红线与 handoff_meta_json */
  bool_t bForceCancel;           /* DM_TRUE=忙态先安全取消活跃轮次再重置 */
  const char *pcActionIdOpt;     /* BF-696: 可选不可变动作/事件幂等键（session.new 生产链贯通） */
} bf_chat_handoff_trigger_in_st;

typedef struct bf_chat_handoff_trigger_out
{
  bool_t bOk;
  int64 i64MsgID;
  int64 i64ConvSeq;
  uint32 u32HandoffSeq;
  char acMode[32];
  char acReason[48];
  char acOldSess[128];
  char acNewSess[128];
  char acGuardCode[16];
  char acSummary[BF_CHAT_HANDOFF_SUMMARY_MAX + 1u];
  bool_t bDeferred;
} bf_chat_handoff_trigger_out_st;

typedef void (*bf_chat_handoff_status_cb)(dm_in int iRc,
                                          dm_in const bf_chat_handoff_status_st *pstStatus,
                                          dm_io void *pvUser);
typedef void (*bf_chat_handoff_trigger_cb)(dm_in int iRc,
                                           dm_in const bf_chat_handoff_trigger_out_st *pstOut,
                                           dm_io void *pvUser);
typedef void (*bf_chat_handoff_peek_cb)(dm_in int iRc, dm_in bool_t bPending,
                                        dm_in const char *pcPreamble, dm_in size_t uLen,
                                        dm_io void *pvUser);

typedef void (*bf_chat_unread_cb)(dm_in int iRc, dm_in const bf_chat_unread_item_st *pastItems,
                                  dm_in uint32 u32Count, dm_io void *pvUser);

/* ======================== 生命周期与工具函数 ======================== */

int bf_biz_chat_init(dm_in const bf_biz_chat_hooks_st *pstHooks);
void bf_biz_chat_fini(void);

/* UTF-8 合法性与 Unicode 码点计数（含 NUL 或非法 UTF-8 返 DM_INVALID） */
int bf_chat_utf8_count_runes(dm_in const char *pcStr, dm_in size_t uByteLen,
                             dm_out uint32 *pu32Runes);

/* 释放输出结构体中动态分配的字段 */
void bf_chat_msg_free_fields(dm_io bf_chat_msg_st *pstMsg);
void bf_chat_withdraw_out_free(dm_io bf_chat_withdraw_out_st *pstOut);
void bf_chat_dispatch_out_free(dm_io bf_chat_dispatch_out_st *pstOut);
void bf_chat_mem_free(dm_io bf_chat_mem_st *pstMem);

/* ======================== 角色 / 分组 / Bot / 绑定 / 会话 CRUD ======================== */

int bf_chat_role_upsert(dm_in const bf_chat_role_st *pstIn, dm_in bf_chat_id_cb pfDone,
                        dm_io void *pvUser);
int bf_chat_role_list(dm_in int64 i64ProjID, dm_in bf_chat_role_list_cb pfDone, dm_io void *pvUser);

int bf_chat_group_upsert(dm_in const bf_chat_group_st *pstIn, dm_in bf_chat_id_cb pfDone,
                         dm_io void *pvUser);
int bf_chat_group_list(dm_in int64 i64ProjID, dm_in bf_chat_group_list_cb pfDone,
                       dm_io void *pvUser);
int bf_chat_group_delete(dm_in int64 i64GroupID, dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser);

int bf_chat_bot_create(dm_in const bf_chat_bot_create_in_st *pstIn,
                       dm_in bf_chat_bot_create_cb pfDone, dm_io void *pvUser);
int bf_chat_bot_update(dm_in const bf_chat_bot_update_in_st *pstIn, dm_in bf_chat_bot_get_cb pfDone,
                       dm_io void *pvUser);
int bf_chat_bot_delete(dm_in int64 i64BotID, dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser);
int bf_chat_bot_get(dm_in int64 i64BotID, dm_in bf_chat_bot_get_cb pfDone, dm_io void *pvUser);
int bf_chat_bot_list(dm_in int64 i64ProjID, dm_in bool_t bIncludeHidden,
                     dm_in bf_chat_bot_list_cb pfDone, dm_io void *pvUser);
int bf_chat_bot_bind_device(dm_in const bf_bot_bind_patch_st *pstPatch, dm_in bf_chat_rc_cb pfDone,
                            dm_io void *pvUser);

/* 跨模块公开接口（04 册 §2.3，供 B5 集群切换与 B3 任务派发调用） */
int bf_chat_bot_get_exec_info(dm_in int64 i64BotID, dm_out char *pcExecDev, dm_in size_t uCap,
                              dm_out int64 *pi64BindEpoch, dm_out char *pcVendor,
                              dm_in size_t uVCap);
typedef void (*bf_chat_bot_uid_cb)(dm_in int iRc, dm_in const char *pcBotUID, dm_io void *pvUser);
int bf_chat_bot_get_uid_cached(dm_in int64 i64BotID, dm_out char *pcUidOut, dm_in size_t uCap);
int bf_chat_bot_get_uid_async(dm_in int64 i64BotID, dm_in bf_chat_bot_uid_cb pfDone,
                              dm_io void *pvUser);
int64 bf_chat_bot_find_id_by_uid_cached(dm_in const char *pcBotUid);
bool_t bf_chat_bot_get_vendor_cached(dm_in int64 i64BotID, dm_out char *pcVendorOut,
                                     dm_in size_t uCap);
bool_t bf_chat_bot_is_foreman_cached(dm_in int64 i64ProjIDOpt, dm_in int64 i64BotID);
uint32 bf_chat_bot_get_vault_mask_cached(dm_in int64 i64BotID);
int bf_chat_conv_get_uid_cached(dm_in int64 i64ConvID, dm_out char *pcUidOut, dm_in size_t uCap);
int64 bf_chat_conv_find_id_by_uid_cached(dm_in const char *pcConvUid);
int bf_chat_bot_commit_exec_switch(dm_in int64 i64BotID, dm_in const char *pcNewDeviceID,
                                   dm_in int64 i64ExpectedEpoch, dm_in bf_chat_epoch_cb pfDone,
                                   dm_io void *pvUser);
int bf_chat_wake_dispatch_queued(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                 dm_in bf_chat_dispatch_cb pfDone, dm_io void *pvUser);

int bf_chat_conv_create(dm_in const bf_chat_conv_create_in_st *pstIn, dm_in bf_chat_id_cb pfDone,
                        dm_io void *pvUser);
int bf_chat_conv_ensure_dm_human(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                 dm_in bf_chat_id_cb pfDone, dm_io void *pvUser);
int bf_chat_conv_ensure_dm_bot(dm_in int64 i64ProjID, dm_in int64 i64BotA, dm_in int64 i64BotB,
                               dm_in bf_chat_id_cb pfDone, dm_io void *pvUser);
int bf_chat_conv_update(dm_in const bf_chat_conv_update_in_st *pstIn, dm_in bf_chat_rc_cb pfDone,
                        dm_io void *pvUser);
int bf_chat_conv_list(dm_in int64 i64ProjID, dm_in bool_t bIncludeDissolved,
                      dm_in bf_chat_conv_list_cb pfDone, dm_io void *pvUser);
int bf_chat_conv_list_ex(dm_in int64 i64ProjID, dm_in bool_t bIncludeDissolved,
                         dm_in bool_t bIncludeRetired, dm_in bf_chat_conv_list_cb pfDone,
                         dm_io void *pvUser);
int bf_chat_conv_dissolve(dm_in int64 i64ConvID, dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser);

/* 双层记忆（4,000 Unicode 码点硬上限，防 NUL/非法 UTF-8，MCP global 限管理 Bot） */
int bf_chat_mem_get(dm_in const char *pcScope, dm_in int64 i64BotID, dm_in bf_chat_mem_cb pfDone,
                    dm_io void *pvUser);
int bf_chat_mem_set(dm_in const char *pcScope, dm_in int64 i64BotID, dm_in const char *pcContent,
                    dm_in size_t uByteLen, dm_in bool_t bFromMcp, dm_in int64 i64ProjID,
                    dm_in int64 i64CallerBotID, dm_in bf_chat_mem_cb pfDone, dm_io void *pvUser);
int bf_chat_memory_snapshot_get(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                dm_in bf_chat_memory_snapshot_cb pfDone, dm_io void *pvUser);
void bf_chat_set_preamble_invalidate_hook(dm_in bf_chat_preamble_invalidate_fn pfFn,
                                          dm_io void *pvUser);
int bf_chat_redline_set(dm_in const bf_chat_redline_set_in_st *pstIn,
                        dm_in bf_chat_redline_cb pfDone, dm_io void *pvUser);
int bf_chat_redline_get(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                        dm_in bf_chat_redline_cb pfDone, dm_io void *pvUser);

/* 原生会话引用（按设备+厂商+skip_perms 隔离） */
int bf_chat_session_upsert(dm_in const bf_chat_session_ref_st *pstIn, dm_in bf_chat_rc_cb pfDone,
                           dm_io void *pvUser);
int bf_chat_session_list(dm_in int64 i64BotID, dm_in bf_chat_sess_list_cb pfDone,
                         dm_io void *pvUser);
int bf_chat_session_rebind(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                           dm_in const char *pcNativeSessID, dm_in bf_chat_rc_cb pfDone,
                           dm_io void *pvUser);
int bf_chat_session_new(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in bool_t bWriteHandoff,
                        dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser);
int bf_chat_session_find(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in const char *pcDeviceID,
                         dm_in const char *pcVendor, dm_in bf_chat_sess_find_cb pfDone,
                         dm_io void *pvUser);
int bf_chat_session_update_seen_seq(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                                    dm_in const char *pcVendor, dm_in int64 i64LastSeenConvSeq,
                                    dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser);
int bf_chat_build_recovery_context(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                   dm_in uint32 u32MaxMsgs, dm_in size_t uMaxBytes,
                                   dm_in bf_chat_recovery_ctx_cb pfDone, dm_io void *pvUser);
int bf_chat_handoff_persist(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in uint64 u64UsedTokens,
                            dm_in uint64 u64ContextWindow, dm_in const char *pcSummaryOpt,
                            dm_in bf_chat_id_cb pfDone, dm_io void *pvUser);

/* ======================== 高并发队列、原子撤回、合并与历史检索 ======================== */

int bf_chat_msg_send(dm_in const bf_chat_msg_send_in_st *pstIn, dm_in bf_chat_msg_send_cb pfDone,
                     dm_io void *pvUser);
int bf_chat_msg_withdraw(dm_in int64 i64ConvID, dm_in int64 i64MsgID,
                         dm_in bf_chat_withdraw_cb pfDone, dm_io void *pvUser);
int bf_chat_dispatch_single_msg(dm_in int64 i64ConvID, dm_in int64 i64BotID, dm_in int64 i64MsgID,
                                dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser);
int bf_chat_async_turn_open(dm_in int64 i64BotID, dm_in int64 i64OriginConvIDOpt,
                            dm_in const char *pcLocalDeviceID,
                            dm_in bf_chat_async_turn_open_cb pfDone, dm_io void *pvUser);
int bf_chat_turn_flush_segment(dm_in int64 i64TurnID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                               dm_in const char *pcReplyText, dm_in const char *pcThinkingText,
                               dm_in int64 i64ThinkingMs, dm_in const char *pcBlocksJsonOpt,
                               dm_in bf_chat_id_cb pfDone, dm_io void *pvUser);
int bf_chat_turn_flush_segment_ex(dm_in int64 i64TurnID, dm_in int64 i64ConvID,
                                  dm_in int64 i64BotID, dm_in const char *pcMsgKindOpt,
                                  dm_in const char *pcReplyText, dm_in const char *pcThinkingText,
                                  dm_in int64 i64ThinkingMs, dm_in const char *pcBlocksJsonOpt,
                                  dm_in uint32 u32StepCount, dm_in bf_chat_id_cb pfDone,
                                  dm_io void *pvUser);
int bf_chat_turn_flush_segment_v2(dm_in int64 i64TurnID, dm_in int64 i64ConvID,
                                  dm_in int64 i64BotID, dm_in const char *pcMsgKindOpt,
                                  dm_in const char *pcReplyText, dm_in const char *pcThinkingText,
                                  dm_in int64 i64ThinkingMs, dm_in const char *pcBlocksJsonOpt,
                                  dm_in uint32 u32StepCount, dm_in bool_t bSuppressResetPush,
                                  dm_in bf_chat_id_cb pfDone, dm_io void *pvUser);
int bf_chat_dispatch_queued(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                            dm_in const char *pcTriggerBy, dm_in bf_chat_dispatch_cb pfDone,
                            dm_io void *pvUser);
int bf_chat_requeue_busy_dispatch(dm_in const bf_chat_dispatch_out_st *pstDisp,
                                  dm_in int64 i64ActiveTurnID, dm_in const char *pcActiveTurnUID,
                                  dm_in int64 i64ActiveConvID, dm_in const char *pcActiveDev);
typedef struct bf_chat_requeue_busy_in
{
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64ActiveTurnID;
  int64 i64ActiveConvID;
  char acActiveTurnUID[128];
  char acActiveBotUID[BF_CHAT_UID_CAP];
  char acActiveExecDev[BF_CHAT_DEV_CAP];
} bf_chat_requeue_busy_in_st;
int bf_chat_requeue_busy_turn_by_id(dm_in const bf_chat_requeue_busy_in_st *pstIn,
                                    dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser);
void bf_chat_requeue_busy_reset(dm_in int64 i64BotID, dm_in int64 i64ConvID);
int bf_chat_msg_history(dm_in int64 i64ConvID, dm_in int64 i64BeforeSeq, dm_in uint32 u32Limit,
                        dm_in bf_chat_msg_list_cb pfDone, dm_io void *pvUser);
int bf_chat_msg_history_ex(dm_in int64 i64ConvID, dm_in int64 i64BeforeSeq, dm_in uint32 u32Limit,
                           dm_in bf_chat_msg_history_ex_cb pfDone, dm_io void *pvUser);
int bf_chat_msg_search(dm_in int64 i64ProjID, dm_in int64 i64ConvID, dm_in const char *pcQuery,
                       dm_in uint32 u32Limit, dm_in uint32 u32Offset,
                       dm_in bf_chat_search_cb pfDone, dm_io void *pvUser);
int bf_chat_msg_continue(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                         dm_in bf_chat_dispatch_cb pfDone, dm_io void *pvUser);
int bf_chat_turn_finish(dm_in int64 i64TurnID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                        dm_in const char *pcReplyText, dm_in const char *pcUsageJson,
                        dm_in const char *pcStatus, dm_in bf_chat_id_cb pfDone, dm_io void *pvUser);
int bf_chat_turn_finish_ex(dm_in int64 i64TurnID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                           dm_in const char *pcReplyText, dm_in const char *pcThinkingText,
                           dm_in int64 i64ThinkingMs, dm_in const char *pcUsageJson,
                           dm_in const char *pcStatus, dm_in bf_chat_id_cb pfDone,
                           dm_io void *pvUser);
int bf_chat_turn_finish_v2(dm_in const bf_chat_turn_finish_in_st *pstIn, dm_in bf_chat_id_cb pfDone,
                           dm_io void *pvUser);
int bf_chat_timeline_normalize_blocks(dm_in const char *pcRawJson, dm_out char **ppcOutJson);
int bf_chat_handoff_evaluate(dm_in const bf_chat_handoff_eval_in_st *pstIn,
                             dm_out bf_chat_handoff_eval_out_st *pstOut);
int bf_chat_handoff_status_get(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                               dm_in bf_chat_handoff_status_cb pfDone, dm_io void *pvUser);
int bf_chat_handoff_trigger(dm_in const bf_chat_handoff_trigger_in_st *pstIn,
                            dm_in bf_chat_handoff_trigger_cb pfDone, dm_io void *pvUser);
int bf_chat_handoff_compact_sync(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                 dm_in uint32 u32CompactCount);
int bf_chat_handoff_zone_sync(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                              dm_in const char *pcZone);
int bf_chat_handoff_on_turn_idle(dm_in int64 i64BotID, dm_in int64 i64ConvID);
int bf_chat_handoff_peek_persisted(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                   dm_in bf_chat_handoff_peek_cb pfDone, dm_io void *pvUser);
int bf_chat_handoff_mark_injected(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                  dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser);
int bf_chat_turn_cancel(dm_in int64 i64TurnID, dm_in int64 i64BotID, dm_in bf_chat_rc_cb pfDone,
                        dm_io void *pvUser);

/* ======================== 高级输入：三层 /、音频、遥测、压缩、告警 ======================== */

int bf_chat_slash_update_acp(dm_in int64 i64BotID, dm_in const char *pcSessID,
                             dm_in const bf_slash_cmd_st *pastCmds, dm_in uint32 u32Count);
int bf_chat_slash_list(dm_in int64 i64ProjID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                       dm_out bf_slash_cmd_st *pastOut, dm_in uint32 u32Cap,
                       dm_out uint32 *pu32Count);
int bf_chat_slash_exec(dm_in int64 i64ProjID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                       dm_in const char *pcCmd, dm_in const char *pcArgs,
                       dm_in bf_chat_slash_exec_cb pfDone, dm_io void *pvUser);

int bf_chat_acp_mode_update(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                            dm_in const char *pcPermMode, dm_in bf_chat_rc_cb pfDone,
                            dm_io void *pvUser);
int bf_chat_acp_config_update(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                              dm_in const char *pcModelOpt, dm_in const char *pcEffortOpt,
                              dm_in const char *pcServiceTierOpt, dm_in bf_chat_rc_cb pfDone,
                              dm_io void *pvUser);

int bf_chat_audio_decide(dm_in const bf_chat_audio_in_st *pstIn,
                         dm_out bf_chat_audio_res_st *pstOut);

int bf_chat_on_usage(dm_in const bf_chat_usage_ev_st *pstEv, dm_out bf_chat_metric_out_st *pstOut);
int bf_chat_take_postcompact_preamble(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                      dm_out char *pcOut, dm_in size_t uCap,
                                      dm_out size_t *puOutLen);
int bf_chat_on_compaction_start(dm_in const bf_chat_compaction_ev_st *pstEv,
                                dm_in bf_chat_id_cb pfDone, dm_io void *pvUser);
int bf_chat_on_compaction_chunk(dm_in const bf_chat_compaction_ev_st *pstEv,
                                dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser);
int bf_chat_on_compaction_done(dm_in const bf_chat_compaction_ev_st *pstEv,
                               dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser);
int bf_chat_on_notice(dm_in const bf_chat_notice_ev_st *pstEv);
int bf_chat_on_plan(dm_in int64 i64TurnID, dm_in const char *pcPlanItemsJson,
                    dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser);

/* ======================== 多 Bot 协作与防乒乓唤醒（BF-269） ======================== */

bool_t bf_chat_has_nowake_marker(dm_in const char *pcText);
int bf_chat_bot_send_and_wake(dm_in const bf_chat_wake_req_st *pstReq, dm_in bf_chat_wake_cb pfDone,
                              dm_io void *pvUser);
void bf_chat_mark_bot_task_submitted(dm_in int64 i64BotID);
void bf_chat_reset_proj_pingpong(dm_in int64 i64ProjID, dm_in bool_t bResetChain);

/* ======================== 全库导出与旧版/快照幂等导入（DB 线程回调） ======================== */

typedef struct bf_chat_import_counts
{
  uint32 u32Roles;
  uint32 u32Groups;
  uint32 u32Bots;
  uint32 u32Convs;
  uint32 u32Msgs;
  uint32 u32Mems;
  uint32 u32SkippedDups;
} bf_chat_import_counts_st;

int bf_chat_export_extra_filtered_db(dm_in dm_db_st *pstDb, dm_in bool_t bIncludeArchived,
                                     dm_in int64 i64ProjID, dm_in bool_t bIncludeMessages,
                                     dm_out char **ppcExtraJsonOut,
                                     dm_out char **ppcRedactedJsonOut);
int bf_chat_export_extra_db(dm_in dm_db_st *pstDb, dm_in bool_t bIncludeArchived,
                            dm_out char **ppcExtraJsonOut, dm_out char **ppcRedactedJsonOut);
int bf_chat_import_extra_db(dm_in dm_db_st *pstDb, dm_in const char *pcSourceTag,
                            dm_in const char *pcPayloadJson, dm_in size_t uPayloadLen,
                            dm_in const char *pcBackupPathOpt,
                            dm_out bf_chat_import_counts_st *pstOut);
int64 bf_chat_legacy_map_get_db(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                dm_in const char *pcType, dm_in const char *pcKey);

/* ======================== 项目团队单事务原子复制（B1 钩子回调） ======================== */

typedef struct bf_chat_id_pair
{
  int64 i64OldID;
  int64 i64NewID;
} bf_chat_id_pair_st;

int bf_chat_copy_project_team_db(dm_in dm_db_st *pstDb, dm_in int64 i64SrcProjID,
                                 dm_in int64 i64DstProjID, dm_in const char *pcDstProjUID,
                                 dm_in int64 i64SrcManagerBotID, dm_in bool_t bDeepCopy,
                                 dm_in bool_t bCopyMemory, dm_in bool_t bExcludeSessionRef,
                                 dm_out int64 *pi64NewManagerBotID, dm_out int64 *pi64DmConvID,
                                 dm_out bf_chat_id_pair_st *pastBotPairs,
                                 dm_in uint32 u32BotPairCap, dm_out uint32 *pu32BotPairCount);
void bf_chat_reload_proj_cache_async(dm_in int64 i64ProjID);

/* ======================== 跨模块只读查询、缺失附件拉取与默认 L3 钩子 ======================== */

int bf_chat_bot_get_uid_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID, dm_out char *pcUidOut,
                           dm_in size_t uCap);
int bf_chat_conv_get_uid_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID, dm_out char *pcUidOut,
                            dm_in size_t uCap);
int bf_chat_bot_get_rturn_meta_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                  dm_out int64 *pi64ProjIDOut, dm_out char *pcUidOut,
                                  dm_in size_t uUidCap, dm_out char *pcVendorOut,
                                  dm_in size_t uVendorCap);
int64 bf_chat_bot_find_id_by_uid_db(dm_in dm_db_st *pstDb, dm_in const char *pcBotUid);
int64 bf_chat_conv_find_id_by_uid_db(dm_in dm_db_st *pstDb, dm_in const char *pcConvUid);
int64 bf_chat_conv_get_proj_id_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID);
void bf_chat_trigger_missing_blob_pull(void);
void bf_chat_wire_default_hooks(dm_io bf_biz_chat_hooks_st *pstHooks);

/* BF-570: 重启/关闭再打开后 30 分钟内意外中断本地对话自动错峰续跑 */
void bf_chat_boot_resume_schedule(void);
void bf_chat_boot_resume_cancel(void);

/* ======================== BF-613: 动态扩缩容临时分身（Elastic Worker） ======================== */

typedef struct bf_chat_worker_spawn_in
{
  int64 i64CallerBotID;  /* 0=UI/CLI；>0=MCP 调用方 BotID（L3 事务内验非分身且同项目） */
  int64 i64CallerProjID; /* 0=不限；>0=调用方项目 ID（禁止跨项目派生） */
  int64 i64ParentBotID;
  const char *pcParentBotUID;
  const char *pcLabel;
  const char *pcWorkDir;
  const char *pcExecDeviceID;
  const char *pcVendor;
  const char *pcModel;
  const char *pcEffort;
  const char *pcPermMode;
  bool_t bAllowCooledDown;
  uint32 u32VaultFillMask; /* BF-715: 默认 0，非 0 时与父 Bot vault_fill_mask 严格求交 */
} bf_chat_worker_spawn_in_st;

typedef struct bf_chat_worker_spawn_out
{
  bf_chat_bot_st stBot;
  char acWorkDir[BF_CHAT_PATH_CAP];
  bool_t bNeedRemoteWorkDir; /* DM_TRUE=非空 work_dir 且执行机非本机，由 L4 下发远端 RPC */
  bool_t bRemoteExec;        /* DM_TRUE=执行机非本机（供 L4 隐式继承远端父 work_dir） */
  bool_t bWorkDirInherited;  /* DM_TRUE=work_dir 自动继承自父 Bot */
  uint32 u32ActiveWorkerCount;
  uint32 u32QuotaMax;
  bool_t bCooldownWarning;
  char acCooldownReason[192];
  uint32 u32CooldownRemainingSec;
  int64 i64CooldownResetAtMs;
} bf_chat_worker_spawn_out_st;

typedef struct bf_chat_worker_retire_precheck_in
{
  int64 i64CallerBotID;
  int64 i64CallerProjID;
  int64 i64BotID;
  const char *pcBotUID;
  bool_t bForceStopBusy;
} bf_chat_worker_retire_precheck_in_st;

typedef struct bf_chat_worker_retire_precheck_out
{
  int64 i64BotID;
  int64 i64ProjID;
  char acBotUID[BF_CHAT_UID_CAP];
  char acParentBotUID[BF_CHAT_UID_CAP];
  char acExecDeviceID[BF_CHAT_DEV_CAP];
  bool_t bIsLocalExec;
  bool_t bAlreadyRetired;
  int64 i64RetiredMs;
} bf_chat_worker_retire_precheck_out_st;

typedef struct bf_chat_worker_host_stop_out
{
  int64 i64BotID;
  char acBotUID[BF_CHAT_UID_CAP];
  uint32 u32StoppedSlots;
  uint32 u32RevokedTokens;
  uint32 u32CancelledTodos;
} bf_chat_worker_host_stop_out_st;

typedef struct bf_chat_worker_retire_in
{
  int64 i64CallerBotID;
  int64 i64CallerProjID;
  int64 i64BotID;
  const char *pcBotUID;
  const char *pcReason;
  bool_t bForceOfflineRetire;
  bool_t bRemoteHostStopped;
  uint32 u32RemoteStoppedSlots;
  uint32 u32RemoteRevokedTokens;
  uint32 u32RemoteCancelledTodos;
  bool_t bForceStopBusy;
} bf_chat_worker_retire_in_st;

typedef struct bf_chat_worker_retire_out
{
  int64 i64BotID;
  char acBotUID[BF_CHAT_UID_CAP];
  char acParentBotUID[BF_CHAT_UID_CAP];
  int64 i64RetiredMs;
  bool_t bAlreadyRetired;
  uint32 u32StoppedSlots;
  uint32 u32RevokedTokens;
  uint32 u32CancelledTodos;
  bool_t bRemoteHostStopped;
  bool_t bForceStoppedBusy;
  uint32 u32AbortedTurns;
} bf_chat_worker_retire_out_st;

typedef struct bf_chat_worker_wake_out
{
  bf_chat_bot_st stBot;
  uint32 u32ActiveWorkerCount;
  uint32 u32QuotaMax;
} bf_chat_worker_wake_out_st;

typedef struct bf_chat_worker_list_retired_in
{
  int64 i64ProjID;
  int64 i64ParentBotID;
  const char *pcParentBotUID;
  uint32 u32Limit;
  uint32 u32Offset;
} bf_chat_worker_list_retired_in_st;

typedef void (*bf_chat_worker_spawn_cb)(dm_in int iRc,
                                        dm_in const bf_chat_worker_spawn_out_st *pstOut,
                                        dm_io void *pvUser);
typedef void (*bf_chat_worker_precheck_cb)(
    dm_in int iRc, dm_in const bf_chat_worker_retire_precheck_out_st *pstOut, dm_io void *pvUser);
typedef void (*bf_chat_worker_host_stop_cb)(dm_in int iRc,
                                            dm_in const bf_chat_worker_host_stop_out_st *pstOut,
                                            dm_io void *pvUser);
typedef void (*bf_chat_worker_retire_cb)(dm_in int iRc,
                                         dm_in const bf_chat_worker_retire_out_st *pstOut,
                                         dm_io void *pvUser);
typedef void (*bf_chat_worker_wake_cb)(dm_in int iRc,
                                       dm_in const bf_chat_worker_wake_out_st *pstOut,
                                       dm_io void *pvUser);
typedef void (*bf_chat_worker_list_retired_cb)(dm_in int iRc, dm_in const bf_chat_bot_st *pastBots,
                                               dm_in uint32 u32Count, dm_in uint32 u32Total,
                                               dm_in bool_t bHasMore, dm_io void *pvUser);

int bf_chat_worker_spawn(dm_in const bf_chat_worker_spawn_in_st *pstIn,
                         dm_in bf_chat_worker_spawn_cb pfDone, dm_io void *pvUser);
int bf_chat_worker_precheck_retire(dm_in const bf_chat_worker_retire_precheck_in_st *pstIn,
                                   dm_in bf_chat_worker_precheck_cb pfDone, dm_io void *pvUser);
int bf_chat_worker_host_stop(dm_in int64 i64BotID, dm_in const char *pcBotUID,
                             dm_in const char *pcReasonOpt,
                             dm_in bf_chat_worker_host_stop_cb pfDone, dm_io void *pvUser);
int bf_chat_worker_host_stop_ex(dm_in int64 i64BotID, dm_in const char *pcBotUID,
                                dm_in const char *pcReasonOpt, dm_in bool_t bForceStopBusy,
                                dm_in bf_chat_worker_host_stop_cb pfDone, dm_io void *pvUser);
int bf_chat_worker_retire(dm_in const bf_chat_worker_retire_in_st *pstIn,
                          dm_in bf_chat_worker_retire_cb pfDone, dm_io void *pvUser);
int bf_chat_worker_wake(dm_in int64 i64BotID, dm_in const char *pcBotUID,
                        dm_in bf_chat_worker_wake_cb pfDone, dm_io void *pvUser);
int bf_chat_worker_list_retired(dm_in const bf_chat_worker_list_retired_in_st *pstIn,
                                dm_in bf_chat_worker_list_retired_cb pfDone, dm_io void *pvUser);

/* BF-660/BF-725: 注册 Bot 静默退场态查询/枚举钩子与异常退场排空通知（0 改 src/main*.c） */
typedef bool_t (*bf_chat_bot_retiring_fn)(dm_in int64 i64BotID);
typedef uint32 (*bf_chat_bot_retiring_list_fn)(dm_out int64 *pai64Out, dm_in uint32 u32Cap);
void bf_chat_set_bot_retiring_hook(dm_in bf_chat_bot_retiring_fn pfFn);
void bf_chat_set_bot_retiring_list_hook(dm_in bf_chat_bot_retiring_list_fn pfFn);
void bf_chat_notify_retire_aborted(dm_in int64 i64ConvID, dm_in int64 i64BotID);

/* BF-664/BF-650: 排空落 IDLE 钩子（常规轮次结束 + 交接后自动续跑）与交接忙态谓词 */
typedef void (*bf_chat_on_bot_settled_idle_fn)(dm_in int64 i64BotID, dm_in int64 i64LastConvID,
                                               dm_io void *pvUser);
void bf_chat_set_settled_idle_hook(dm_in bf_chat_on_bot_settled_idle_fn pfFn, dm_io void *pvUser);
void bf_chat_set_handoff_idle_hook(dm_in bf_chat_on_bot_settled_idle_fn pfFn, dm_io void *pvUser);
bool_t bf_chat_is_bot_handoff_busy(dm_in int64 i64BotID);
bool_t bf_chat_bot_has_active_turn(dm_in int64 i64BotID);
void bf_chat_mailbox_clear_preempt(dm_in int64 i64BotID, dm_in int64 i64ExpectedConvID);
void bf_chat_mailbox_arm_preempt_msg(dm_in int64 i64BotID, dm_in int64 i64TurnID,
                                     dm_in int64 i64ConvID, dm_in int64 i64MsgID);
bool_t bf_chat_mailbox_is_preempt_armed_msg(dm_in int64 i64ConvID, dm_in int64 i64MsgID);
const char *bf_chat_project_effective_qstate(dm_in bf_queue_state_en eDbState,
                                             dm_in int64 i64ConvID, dm_in int64 i64MsgID,
                                             dm_in const char *pcMsgStatusOpt,
                                             dm_in bool_t bExecOffline,
                                             dm_out bool_t *pbCanWithdrawOut,
                                             dm_out bool_t *pbCanPromoteOut);

/* BF-869: 16-Enum Step Classifier (FE Q8 ActivityCategory) & Notice Classifier */
typedef struct bf_chat_step_class
{
  char acCategory[24];
  char acMcpServer[48];
  char acImagePath[512];
} bf_chat_step_class_st;

const char *bf_chat_classify_step_kind(dm_in const char *pcBlockKind, dm_in const char *pcToolName,
                                       dm_out bf_chat_step_class_st *pstOutOpt);

#define BF_CHAT_BATCH_REVIEW_ITEMS_MAX 16u

typedef struct bf_chat_batch_review_item
{
  int64 i64TaskID;
  int64 i64BotID;
  char acTitle[128];
  char acStatus[32];
  char acDetail[256];
} bf_chat_batch_review_item_st;

typedef struct bf_chat_batch_review_meta
{
  bool_t bPresent;
  int64 i64BatchID;
  uint32 u32DoneCount;
  uint32 u32TotalCount;
  char acStatusNote[64];
  bool_t bTruncated;
  uint32 u32ItemCount;
  bf_chat_batch_review_item_st astItems[BF_CHAT_BATCH_REVIEW_ITEMS_MAX];
} bf_chat_batch_review_meta_st;

typedef struct bf_chat_notice_class
{
  char acNoticeKind[24];
  bool_t bIsCritical;
  char acCollapsedSummary[256];
  bf_chat_batch_review_meta_st stBatchReview;
} bf_chat_notice_class_st;

const char *bf_chat_classify_notice_kind(dm_in const char *pcSenderType,
                                         dm_in const char *pcMsgKind, dm_in const char *pcBodyText,
                                         dm_in const char *pcCardJson,
                                         dm_out bf_chat_notice_class_st *pstOutOpt);

void bf_chat_timeline_append_notice_fields(dm_io bf_jbuf_st *pstB,
                                           dm_in const bf_chat_notice_class_st *pstCls);
int bf_chat_timeline_append_blocks_json(dm_io bf_jbuf_st *pstB, dm_in const char *pcBlocksJson);
void bf_chat_timeline_emit_msg_created_push_ex(
    dm_in const bf_chat_msg_send_out_st *pstOut, dm_in int64 i64ConvID, dm_in int64 i64ReplyToMsgID,
    dm_in int64 i64CreatedMs, dm_in const char *pcSenderType, dm_in const char *pcClientMsgID,
    dm_in const char *pcBodyText, dm_in const char *pcAttachmentsJson,
    dm_in const char *pcCardJsonOpt);
int bf_chat_history_serialize_json(dm_in const bf_chat_msg_st *pastMsgs, dm_in uint32 u32Count,
                                   dm_in bool_t bHasMore,
                                   dm_in const bf_chat_conv_telemetry_st *pstTelOpt,
                                   dm_io bf_jbuf_st *pstOut);

/* BF-869: 5938 chat.bot_timeline.list */
#define BF_CHAT_TL_KIND_DM_HUMAN (1u << 0)
#define BF_CHAT_TL_KIND_DM_BOT (1u << 1)
#define BF_CHAT_TL_KIND_GROUP (1u << 2)

typedef struct bf_chat_bot_timeline_in
{
  int64 i64ProjID;
  int64 i64BotID;
  uint32 u32KindMask; /* 0 = all */
  int64 i64BeforeTsMs;
  int64 i64BeforeMsgID;
  uint32 u32Limit; /* 1..100, default 50 */
} bf_chat_bot_timeline_in_st;

typedef void (*bf_chat_raw_json_cb)(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                                    dm_io void *pvUser);
int bf_chat_bot_timeline_list_json(dm_in const bf_chat_bot_timeline_in_st *pstIn,
                                   dm_in bf_chat_raw_json_cb pfDone, dm_io void *pvUser);
int bf_chat_bot_timeline_list_from_json(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                        dm_in bf_chat_raw_json_cb pfDone, dm_io void *pvUser);

/* BF-870: 5939 bootstrap_snapshot, 5940 bot.dynamic.list, 5941 bot.library.list, 5911 media */
typedef struct bf_chat_bootstrap_in
{
  int64 i64ProjID;
  bool_t bIncludeArchived;
} bf_chat_bootstrap_in_st;

typedef struct bf_chat_dynamic_in
{
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64BeforeTsMs;
  int64 i64BeforeID;
  uint32 u32Limit;
} bf_chat_dynamic_in_st;

typedef struct bf_chat_library_in
{
  int64 i64ProjID;
  int64 i64BotID;
  char acCategory[16];
  int64 i64BeforeID;
  uint32 u32Limit;
} bf_chat_library_in_st;

int bf_chat_bootstrap_snapshot_json(dm_in const bf_chat_bootstrap_in_st *pstIn,
                                    dm_in bf_chat_raw_json_cb pfDone, dm_io void *pvUser);
int bf_chat_bot_dynamic_list_json(dm_in const bf_chat_dynamic_in_st *pstIn,
                                  dm_in bf_chat_raw_json_cb pfDone, dm_io void *pvUser);
int bf_chat_bot_library_list_json(dm_in const bf_chat_library_in_st *pstIn,
                                  dm_in bf_chat_raw_json_cb pfDone, dm_io void *pvUser);
int bf_chat_append_enriched_attachments_json(dm_io bf_jbuf_st *pstOut,
                                             dm_in const char *pcAttachmentsJson,
                                             dm_in const char *pcLocalDeviceIDOpt);

/* T4-ISS-06 / BF-1084: Authoritative C11 Task-Board Dual-Utilization & Throughput SSOT */
#define BF_UTIL_EXCL_ROLES_MAX 32u
#define BF_UTIL_EXCL_ROLE_CAP 64u
#define BF_UTIL_EXCL_BOTS_MAX 64u

typedef struct bf_proj_throughput_win
{
  uint32 u32Accepted;
  uint32 u32TopLevel;
  uint32 u32Subtask;
  uint32 u32FirstPassPct; /* 0..100 rounded */
  double dRatePerHour;
  int64 i64AvgLeadMs;
} bf_proj_throughput_win_st;

typedef struct bf_proj_throughput
{
  bf_proj_throughput_win_st stW1h;
  bf_proj_throughput_win_st stToday;
  bf_proj_throughput_win_st stW24h;
  bf_proj_throughput_win_st stW7d;
  int64 i64ComputedAtMs;
} bf_proj_throughput_st;

typedef struct bf_proj_utilization
{
  uint32 u32EffectiveBusy;
  uint32 u32EffectiveTotal;
  uint32 u32EffectivePct;
  uint32 u32TotalBusy;
  uint32 u32TotalBots;
  uint32 u32TotalPct;
  char aacExcludedRoles[BF_UTIL_EXCL_ROLES_MAX][BF_UTIL_EXCL_ROLE_CAP];
  uint32 u32ExcludedRoleCount;
  int64 ai64ExcludedBotIDs[BF_UTIL_EXCL_BOTS_MAX];
  uint32 u32ExcludedBotCount;
  int64 i64UpdatedAtMs;
  bf_proj_throughput_st stThroughput;
} bf_proj_utilization_st;

int bf_chat_proj_utilization_compute_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                        dm_out bf_proj_utilization_st *pstOut);
int bf_chat_append_utilization_json(dm_in const bf_proj_utilization_st *pstUtil,
                                    dm_io bf_jbuf_st *pstOut);
void bf_chat_proj_utilization_on_bot_state_edge(dm_in int64 i64BotID);
int bf_chat_proj_utilization_emit_async(dm_in int64 i64ProjID, dm_in bool_t bForceEmit,
                                        dm_in bf_chat_raw_json_cb pfDoneOpt, dm_io void *pvUserOpt);
void bf_chat_util_reset_state(void);

/* BF-675: 原子插队单条 QUEUED 消息（5937 chat.msg.promote）与精准单条派发 */
typedef struct bf_chat_promote_out
{
  int64 i64ConvID;
  int64 i64MsgID;
  char acMsgUID[BF_CHAT_UID_CAP];
  char acAction[16];
  int64 i64TurnID;
  char acTurnUID[BF_CHAT_TURN_UID_CAP];
  bf_queue_state_en eQueueState;
} bf_chat_promote_out_st;
typedef void (*bf_chat_promote_cb)(dm_in int iRc, dm_in const bf_chat_promote_out_st *pstOut,
                                   dm_io void *pvUser);
int bf_chat_msg_promote(dm_in int64 i64ConvID, dm_in int64 i64MsgID, dm_in const char *pcConvUidOpt,
                        dm_in const char *pcMsgUidOpt, dm_in bf_chat_promote_cb pfDone,
                        dm_io void *pvUser);
int bf_chat_dispatch_single_msg_ex(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                   dm_in int64 i64MsgID, dm_in bool_t bExactSingleOnly,
                                   dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser);
bool_t bf_chat_promote_consume_exact_single(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                            dm_in int64 i64MsgID);

#include "bf_biz_chat_ext.h"

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_CHAT_H */
