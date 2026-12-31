/**
 ******************************************************************************
 * @file    bf_api_acp.h
 * @brief   L4 四厂商 AI CLI 统一 ACP stdio JSON-RPC 2.0 适配层公开契约。
 *          覆盖：claude / codex / gemini / agy / deepseek 命令行构建、
 *          BF-268 agy turbo 强制 --dangerously-skip-permissions 与槽位隔离、
 *          BF-255 cap_audio 10 MiB / MIME 校验降级 ACP_B_LINK、
 *          BF-256 轮中遥测事件解码（size==0 零 NaN）与 B2/M2/M6 回调、
 *          原生 /compact 能力探测与优雅降级 handoff_fallback。
 ******************************************************************************
 */
#ifndef BF_API_ACP_H
#define BF_API_ACP_H

#include "api/local_rpc/bf_rpc_gen.h"
#include "biz/chat/bf_biz_chat.h"
#include "svc/usage/bf_catalog_gen.h"
#include "svc/proc/bf_svc_proc.h"

#include <dm/errno.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ========================================================================== */
/* 容量与超时常量（对齐 05 册 §3.2）                                           */
/* ========================================================================== */

#define BF_ACP_PROC_MAX 64u
#define BF_ACP_SLOT_MAX 256u
#define BF_ACP_DEFAULT_MAX_SESSIONS 64u
#define BF_ACP_MAX_SESSIONS_LIMIT 256u
#define BF_ACP_DEFAULT_SOFT_MUX_CAP 7u
#define BF_ACP_MAX_SHARDS_PER_POOL 8u
#define BF_ACP_PROJ_POOL_MAX 64u
#define BF_ACP_POOL_PROMOTE_BOTS 5u
#define BF_ACP_POOL_DEMOTE_BOTS 2u
#define BF_ACP_POOL_SCALE_DOWN_ACTIVE_MAX 4u
#define BF_ACP_POOL_SCALE_DOWN_RECOVER_MIN 6u
#define BF_ACP_DEFAULT_SCALE_DOWN_SEC 1200u
#define BF_ACP_DEFAULT_MAX_LIVE_PROCS 10u
#define BF_ACP_DEFAULT_SHARED_STALL_MS 180000u
#define BF_ACP_WATERMARK_SYNC_PCT 70u
#define BF_ACP_WATERMARK_WARN_PCT 75u
#define BF_ACP_WATERMARK_HANDOFF_PCT 88u
#define BF_ACP_FALLBACK_SYNC_TOKENS 400000ULL
#define BF_ACP_MODE_B_ABS_TOKENS 520000ULL
#define BF_ACP_WATERMARK_RED_PCT 92u
#define BF_ACP_WATERMARK_WARN_TURNS 24u
#define BF_ACP_WATERMARK_HANDOFF_TURNS 40u
#define BF_ACP_COMPACT_YELLOW_CNT 3u
#define BF_ACP_COMPACT_RED_CNT 5u
#define BF_ACP_DEFAULT_SLOT_IDLE_SEC 600u
#define BF_ACP_DEFAULT_IDLE_SEC 1200u
#define BF_ACP_MAX_IDLE_SEC 86400u
#define BF_ACP_PRESENCE_KEEPALIVE_MS 15000u
#define BF_ACP_HANDSHAKE_TIMEOUT_MS 90000u
#define BF_ACP_STOP_GRACE_MS 5000u
#define BF_ACP_CANCEL_GRACE_MS 15000u
#define BF_ACP_RETIRE_TIMEOUT_MS 45000u
#define BF_ACP_AUDIO_MAX_BYTES (10u * 1024u * 1024u)
#define BF_ACP_IMAGE_MAX_BYTES (10u * 1024u * 1024u)
#define BF_ACP_IMAGE_TOTAL_B64_BUDGET (12u * 1024u * 1024u)
#define BF_ACP_ATTACH_MAX 32u
#define BF_ACP_EXTRA_DIRS_MAX 12u
#define BF_ACP_CMD_ARGS_MAX 32u
#define BF_ACP_UPDATE_CMD_MAX 32u
#define BF_ACP_TRACE_RING_MAX 64u
#define BF_ACP_STEER_INFLIGHT_MAX 8u

/* ========================================================================== */
/* 状态机与协议枚举                                                            */
/* ========================================================================== */

typedef enum bf_acp_slot_state
{
  BF_ACP_ST_FREE = 0,
  BF_ACP_ST_STARTING = 1,
  BF_ACP_ST_HANDSHAKING = 2,
  BF_ACP_ST_READY = 3,
  BF_ACP_ST_DRAINING = 4,
  BF_ACP_ST_STOPPING = 5,
  BF_ACP_ST_GONE = 6
} bf_acp_slot_state_et;

typedef enum bf_acp_steer_mode
{
  BF_ACP_STEER_NONE = 0,
  BF_ACP_STEER_CONCURRENT_PROMPT = 1,
  BF_ACP_STEER_RPC = 2
} bf_acp_steer_mode_et;

typedef enum bf_acp_block_kind
{
  BF_ACP_B_TEXT = 1,
  BF_ACP_B_AUDIO = 2,
  BF_ACP_B_LINK = 3,
  BF_ACP_B_IMAGE = 4
} bf_acp_block_kind_et;

typedef enum bf_acp_update_kind
{
  BF_ACP_U_UNKNOWN = 0,
  BF_ACP_U_TEXT_CHUNK = 1,
  BF_ACP_U_COMMANDS = 2,
  BF_ACP_U_MODE = 3,
  BF_ACP_U_CONFIG = 4,
  BF_ACP_U_USAGE = 5,
  BF_ACP_U_COMPACTION = 6,
  BF_ACP_U_COMPACTION_CHUNK = 7,
  BF_ACP_U_NOTICE = 8,
  BF_ACP_U_PLAN = 9,
  BF_ACP_U_TURN_DONE = 10,
  BF_ACP_U_THOUGHT_CHUNK = 11,
  BF_ACP_U_TOOL_CALL = 12
} bf_acp_update_kind_et;

/* ========================================================================== */
/* 能力、命令构建与会话参数结构                                                */
/* ========================================================================== */

typedef struct bf_acp_caps
{
  bool_t bCapAudio;
  bool_t bCapImage;
  bool_t bCapEmbeddedContext;
  bool_t bCapConfigOptions;
  bool_t bCapExtraDirs;
  bool_t bCapResume;
  bool_t bCapNativeCompact;
  bool_t bCapMux;
  bool_t bCapLoadSession;
  bool_t bCapSteer;
} bf_acp_caps_st;

typedef struct bf_acp_vendor_caps
{
  char acVendor[32];
  bool_t bSupportsMux;             /* 单进程多 sessionId 并发多路复用 */
  bool_t bSupportsSessionLoad;     /* 是否支持 session/load 或 thread/resume 切会话/恢复续聊 */
  bool_t bSupportsSessionClose;    /* 逻辑槽位释放时是否支持发送 session/close */
  uint32 u32MaxMuxSessions;        /* 厂商建议的单共享进程最大并发会话数 */
  bf_acp_steer_mode_et eSteerMode; /* BF-475: 原生轮中插队能力分类 */
  char acHardBoundaryNote[128];    /* 进程级硬边界说明 */
} bf_acp_vendor_caps_st;

typedef struct bf_acp_cmd_req
{
  const char *pcVendor;      /* "agy"|"claude"|"codex"|"gemini"|"deepseek" */
  const char *pcPermMode;    /* 空时取厂商默认档；agy+"turbo" 强加 --dangerously-skip-permissions */
  const char *pcModel;       /* 可为任意自定义模型 ID */
  const char *pcServiceTier; /* 仅 codex 有效：""|"default"|"fast"|"flex" */
} bf_acp_cmd_req_st;

typedef struct bf_acp_cmd_spec
{
  char acVendor[32];
  char acExe[512];
  char aacArgs[BF_ACP_CMD_ARGS_MAX][256];
  uint32 u32ArgCount;
  char acPermMode[32];
  char acModel[128];
  char acServiceTier[32];
  bool_t bSkipPerms;
  bool_t bHasDangerSkipFlag;
} bf_acp_cmd_spec_st;

typedef struct bf_acp_spawn_req
{
  const char *pcVendor;
  const char *pcPermMode;
  const char *pcModel;
  const char *pcEffort;
  const char *pcServiceTier;
  const char *pcEnvFp;
  const char *pcCwd;
  const char *const *ppcExtraDirs;
  uint32 u32ExtraDirCount;
  const char *const *ppcEnvAdd;
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  const char *pcDeviceID;
  const char *pcExtraFlags;   /* 可选：进程级额外启动参数（纳入硬边界指纹） */
  const char *pcResumeSessID; /* 可选：持久化 native_session_id，优先 session/load 恢复 */
  /* BF-548/BF-601: 多 Bot 主控禁用内置子体（仅对 codex/opencode 影响进程级启动参数；
   * agy/claude 走会话级 _meta 共享进程） */
  bool_t bRestrictSubagents;
  bool_t bIsManager;           /* W7.5: 仅用于五岗静默交接路由，不进 acLaunchFp */
  const char *pcRoleName;      /* W7.5: 岗位名称（仅用于五岗静默交接路由，不进 acLaunchFp） */
  const char *pcRolePrompt;    /* BF-552: 岗位规范正文（通道 1 / 非原生回退） */
  int64 i64RoleUpdatedMs;      /* BF-552: chat_role.updated_ms 基线 */
  int64 i64GlobalMemUpdatedMs; /* BF-552: chat_mem_global.updated_ms 基线 */
  int64 i64BotMemUpdatedMs;    /* BF-552: chat_mem_bot.updated_ms 基线 */
  const char *pcMcpProfileOpt; /* BF-578: 可选显式 MCP Profile("code"|"creative"|"minimal"|"all") */
  uint32 u32ProjActiveBotCount;  /* BF-644: 项目活跃 Bot 数，用于 >=5 独享 / <=4 拼车判定 */
  int64 i64RoleID;               /* T4-ISS-07: 角色 ID（用于声明式 MCP 绑定与切换卸载） */
  const char *pcMcpBindingsJson; /* T4-ISS-07: chat_role.mcp_bindings_json 声明式绑定 */
} bf_acp_spawn_req_st;

typedef struct bf_acp_audio_req
{
  bool_t bCapAudio;
  const char *pcMime;
  uint64 u64SizeBytes;
  const char *pcFilePath;
  const uint8 *pu8RawBytes; /* 可选：直发 ACP_B_AUDIO 时用于 Base64 编码 */
  size_t uRawLen;
} bf_acp_audio_req_st;

typedef struct bf_acp_audio_block
{
  bf_acp_block_kind_et eBlockKind;
  bool_t bDowngraded;
  char acReason[32]; /* "" | "size_exceeded" | "unsupported" */
  char *pcJsonBlock; /* 由 dm_malloc_tag 分配，调用 bf_acp_audio_block_free 释放 */
} bf_acp_audio_block_st;

#ifndef BF_LARGE_FILE_PATH_REF_BYTES
#define BF_LARGE_FILE_PATH_REF_BYTES (20u * 1024u * 1024u)
#endif

typedef struct bf_acp_attach_item
{
  char acAttachmentID[128];
  char acPath[1024];
  char acSha256[65];
  char acName[256];
  char acMimeType[128];
  char acDeliveryMode[24]; /* "" | "inline" | "path_ref" */
  uint64 u64SizeBytes;
} bf_acp_attach_item_st;

typedef struct bf_acp_prompt_req
{
  uint32 u32SlotID;
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TurnID;
  const char *pcText;
  const bf_acp_audio_req_st *pastAudios;
  uint32 u32AudioCount;
  const bf_acp_attach_item_st *pastAttachments;
  uint32 u32AttachmentCount;
  const char *pcGlobalMemOpt;     /* BF-552: 本轮全局记忆快照 */
  int64 i64GlobalMemUpdatedMs;    /* BF-552: chat_mem_global.updated_ms */
  const char *pcBotMemOpt;        /* BF-552: 本轮私有记忆快照 */
  int64 i64BotMemUpdatedMs;       /* BF-552: chat_mem_bot.updated_ms */
  const char *pcRolePromptOpt;    /* BF-552: 热会话 role_prompt 增量源 */
  int64 i64RoleUpdatedMs;         /* BF-552: chat_role.updated_ms */
  int64 i64MsgID;                 /* BF-623 S-1: 预建永久 msg_id（0 表示未预建） */
  const char *pcConvKindOpt;      /* BF-622 F-1a: dm_human | dm_bot | named_group */
  int64 i64PeerBotID;             /* BF-622 F-1a: dm_bot 对端 Bot ID */
  int64 i64LatestConvSeq;         /* BF-690: 当前对话最新 conv_seq（0 表示未提供） */
  int64 i64LastSeenConvSeq;       /* BF-690: 本会话上次已见 conv_seq */
  bool_t bBoundarySessionKnown;   /* BF-690: DM_TRUE=已查询 chat_session_ref */
  bool_t bBoundarySessionFound;   /* BF-690: chat_session_ref 是否命中既有会话 */
  bool_t bBoundaryWatermarkShift; /* BF-690: 是否因水位/压缩上限触发换班 */
  const char *pcStateCapsuleOpt;  /* BF-690: 预取的 [STATE_CAPSULE] (<=4096B) */
  const char *pcAwayDeltaOpt;     /* BF-690: 预取的 U>T>A 离席增量 (<=6144B) */
  const char *pcHandoffSheetOpt;  /* BF-690: 水位换班交接单 */
} bf_acp_prompt_req_st;

typedef struct bf_acp_prompt_res
{
  uint64 u64RpcReqID;
  uint32 u32AudioSentCount;
  uint32 u32AudioDowngradedCount;
  uint32 u32ImageSentCount;
  uint32 u32ResourceLinkCount;
  char acLastDowngradeReason[32];
} bf_acp_prompt_res_st;

/* ========================================================================== */
/* 轮中遥测事件、槽位视图、配置与脱敏追踪                                      */
/* ========================================================================== */

typedef struct bf_acp_update_ev
{
  bf_acp_update_kind_et eKind;
  uint32 u32SlotID;
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TurnID;
  int64 i64MsgID;
  int64 i64ConvSeq;
  char acVendor[32];
  char acSessionID[128];
  char acPermMode[32];
  char acModel[128];
  char acEffort[32];
  char acServiceTier[32];
  char acText[1024];
  char acLevel[16];
  char acCode[64];
  char acCompactionPhase[16]; /* "start" | "chunk" | "done" */
  char acCompactionMode[32];  /* "native" | "handoff_fallback" */
  uint64 u64BeforeTokens;
  uint64 u64AfterTokens;
  uint64 u64UsedTokens;
  uint64 u64ContextWindow;
  uint32 u32ContextPct; /* 0..100；size==0 强制为 0，绝无 NaN */
  bool_t bExplicitZeroWin;
  bool_t bContextKnown;
  char acContextSource[16]; /* "authoritative" | "estimated" | "compacted" | "" */
  uint64 u64InputTokens;
  uint64 u64OutputTokens;
  uint64 u64CacheReadTokens;
  uint64 u64CacheCreateTokens;
  uint64 u64ReasoningTokens;
  double dCostUsd;
  double dOutputTps;
  double dCacheHitRate;
  int64 i64TtftMs;
  int64 i64ElapsedMs;
  uint32 u32CmdCount;
  bf_slash_cmd_st astCmds[BF_ACP_UPDATE_CMD_MAX];
  char acPlanJson[2048];
  char acStopReason[32];
  char acToolID[128];
  char acToolName[512];
  char acToolStatus[32]; /* "running" | "done" | "error" */
  char acToolDetail[512];
} bf_acp_update_ev_st;

typedef struct bf_acp_slot_view
{
  uint32 u32SlotID;
  bf_acp_slot_state_et eState;
  bf_proc_h hProc;
  char acVendor[32];
  char acEnvFp[64];
  char acPermMode[32];
  char acModel[128];
  char acEffort[32];
  char acServiceTier[32];
  char acNativeSessID[128];
  char acCwd[512];
  bool_t bSkipPerms;
  bf_acp_caps_st stCaps;
  uint32 u32ActiveTurns;
  uint64 u64LastActiveMonoMs;
  uint32 u32ProcID;
  bool_t bSharedMux;
  uint32 u32TurnCount;
  uint32 u32WatermarkPct;
  uint32 u32WatermarkLevel;
  uint32 u32CompactCount;
  uint8 u8WatermarkZone;
  int64 i64OwnerProjID;   /* BF-644: 0=共享拼车池, >0=项目独享池 */
  bool_t bPendingMigrate; /* BF-644: 轮次边界待无损迁移标记 */
} bf_acp_slot_view_st;

typedef struct bf_acp_pool_cfg
{
  uint32 u32MaxSessions;          /* 0..256，默认 64 */
  uint32 u32IdleCloseSec;         /* 0..86400，默认 1200 (20m) */
  uint32 u32HandshakeTimeoutMs;   /* 0=默认 90000 */
  uint32 u32StopGraceMs;          /* 0=默认 5000 */
  uint32 u32CancelGraceMs;        /* 0=默认 15000 */
  uint32 u32TurnSilenceTimeoutMs; /* 0=默认 600000 (600s)；单测可覆盖如 150..500ms */
  uint32 u32WatchdogTickMs;       /* 0=默认 15000 (15s)；单测可覆盖如 50ms */
  uint32 u32SoftMuxCap;           /* BF-644: 0=默认 7 (BF_ACP_DEFAULT_SOFT_MUX_CAP) */
  uint32 u32SharedProcStallMs;    /* BF-646: 0=默认 180000 (180s) 共享进程群体静默熔断阈值 */
  uint32 u32ScaleDownSec;         /* BF-644 v2: 0=默认 1200 (20m) 多片低峰缩容窗口 */
  uint32 u32MaxLiveProcs;         /* BF-644 v2: 0=默认 10 (1..BF_ACP_PROC_MAX) 全机活进程硬顶 */
} bf_acp_pool_cfg_st;

typedef struct bf_acp_trace_item
{
  int64 i64TurnID;
  int64 i64TsMs;
  char acDir[8]; /* "tx" | "rx" */
  char acFrame[512];
} bf_acp_trace_item_st;

/* 回调钩子 */
typedef void (*bf_acp_ready_cb)(dm_in uint32 u32SlotID, dm_in int iRc,
                                dm_in const bf_acp_caps_st *pstCaps,
                                dm_in const char *pcNativeSessID, dm_io void *pvUser);
typedef void (*bf_acp_update_cb)(dm_in const bf_acp_update_ev_st *pstEv, dm_io void *pvUser);
typedef void (*bf_acp_exit_cb)(dm_in uint32 u32SlotID, dm_in int iExitCode, dm_in int iSig,
                               dm_io void *pvUser);
typedef bool_t (*bf_acp_proxy_env_fn)(dm_out char *pcProxyUrl, dm_in size_t uUrlCap,
                                      dm_out char *pcNoProxy, dm_in size_t uNoProxyCap,
                                      dm_io void *pvUser);
typedef bool_t (*bf_acp_api_relay_fn)(dm_in const char *pcVendor, dm_out char *pcBaseUrl,
                                      dm_in size_t uUrlCap, dm_out char *pcToken,
                                      dm_in size_t uTokCap, dm_io void *pvUser);
/* BF-794 GAP-B5: 动态合成 OpenCode 的 OPENCODE_CONFIG_CONTENT JSON（合并 permission.task 与
 * 代理池启用上游 provider，输出 <= 7680B，仅含本机 bfprx_ 令牌、0 真实上游 Key） */
typedef bool_t (*bf_acp_opencode_cfg_fn)(dm_in bool_t bRestrictSubagents, dm_out char *pcJsonOut,
                                         dm_in size_t uJsonCap, dm_io void *pvUser);
typedef void (*bf_acp_env_fp_fn)(dm_in const char *pcVendor, dm_out char *pcFpOut,
                                 dm_in size_t uCap, dm_io void *pvUser);
typedef uint16 (*bf_acp_mcp_port_fn)(dm_io void *pvUser);
typedef void (*bf_acp_bot_idle_cb)(dm_in int64 i64BotID, dm_io void *pvUser);
typedef bool_t (*bf_acp_remote_dispatch_fn)(dm_in const bf_chat_dispatch_out_st *pstDisp,
                                            dm_io void *pvUser);
struct bf_cluster_rturn_finish_in;
typedef void (*bf_acp_remote_finish_fn)(dm_in const struct bf_cluster_rturn_finish_in *pstIn,
                                        dm_io void *pvUser);
typedef void (*bf_acp_remote_stream_fn)(dm_in const char *pcOriginDev, dm_in int64 i64OriginTurnID,
                                        dm_in int64 i64OriginConvID, dm_in int64 i64OriginBotID,
                                        dm_in const char *pcTag, dm_in const char *pcPayloadJson,
                                        dm_in size_t uPayloadLen, dm_io void *pvUser);
typedef void (*bf_acp_remote_cancel_done_cb)(dm_in int iRc, dm_io void *pvUser);
typedef int (*bf_acp_remote_cancel_async_fn)(dm_in const char *pcTurnUID, dm_in int64 i64TurnID,
                                             dm_in int64 i64BotID, dm_in const char *pcBotUID,
                                             dm_in bf_acp_remote_cancel_done_cb pfDone,
                                             dm_io void *pvDoneUser, dm_io void *pvUser);
typedef int (*bf_acp_remote_cancel_fn)(dm_in int64 i64TurnID, dm_in int64 i64BotID,
                                       dm_io void *pvUser);
typedef int (*bf_acp_remote_steer_fn)(dm_in const char *pcTurnUID, dm_in int64 i64TurnID,
                                      dm_in int64 i64BotID, dm_in const char *pcBotUID,
                                      dm_in const char *pcPrompt, dm_in const char *pcAttachJson,
                                      dm_io void *pvUser);

typedef struct bf_acp_remote_turn_req
{
  bf_chat_dispatch_out_st stDisp;
  char acOriginDeviceID[64];
  int64 i64OriginTurnID;
  int64 i64OriginConvID;
  int64 i64OriginBotID;
} bf_acp_remote_turn_req_st;

typedef struct bf_acp_handoff_ev
{
  int64 i64BotID;
  int64 i64ConvID;
  uint32 u32SlotID;
  uint64 u64UsedTokens;
  uint64 u64ContextWindow;
  uint32 u32ContextPct;
  uint32 u32CompactCount;
  uint32 u32RedPctStreak;
  uint32 u32TurnCount;
  uint8 u8Zone; /* 0=GREEN, 1=YELLOW, 2=RED */
  bool_t bTriggerHandoff;
  char acReason[32];
  char acOldSessID[128];
} bf_acp_handoff_ev_st;

typedef void (*bf_acp_handoff_hook_fn)(dm_in const bf_acp_handoff_ev_st *pstEv, dm_io void *pvUser);

typedef struct bf_acp_turn_finish_req
{
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  const char *pcReplyText;
  const char *pcThinkingText;
  int64 i64ThinkingMs;
  const char *pcBlocksJson;
  const char *pcUsageJson;
  const char *pcStatus;
  const char *pcErrorCode;
  const char *pcErrorMessage;
} bf_acp_turn_finish_req_st;

typedef int (*bf_acp_turn_finish_fn)(dm_in const bf_acp_turn_finish_req_st *pstReq,
                                     dm_in bf_chat_id_cb pfDone, dm_io void *pvDoneUser,
                                     dm_io void *pvUser);

typedef struct bf_api_acp_hooks
{
  bf_acp_ready_cb pfOnReady;
  bf_acp_update_cb pfOnUpdate;
  bf_acp_exit_cb pfOnExit;
  bf_acp_proxy_env_fn pfGetOutboundProxy;
  bf_acp_api_relay_fn pfGetApiRelay;
  bf_acp_opencode_cfg_fn pfBuildOpenCodeConfig; /* BF-794 GAP-B5: OpenCode 动态合并配置钩子 */
  bf_acp_env_fp_fn pfGetEnvFp;
  bf_acp_mcp_port_fn pfGetMcpPort;
  bf_acp_bot_idle_cb pfOnBotTurnIdle;
  bf_acp_remote_dispatch_fn pfRemoteDispatch;
  bf_acp_remote_finish_fn pfRemoteFinish;
  bf_acp_remote_stream_fn pfRemoteStream;
  bf_acp_remote_cancel_fn pfRemoteCancel;
  bf_acp_remote_cancel_async_fn pfRemoteCancelAsync;
  bf_acp_remote_steer_fn pfRemoteSteer;
  bf_acp_handoff_hook_fn pfOnHandoffBoundary; /* BF-490: 水位上报与空闲边界换班钩子 */
  bf_acp_turn_finish_fn pfTurnFinish;         /* BF-497: 可选带 blocks_json 落库钩子 */
  bool_t bDispatchToBiz;                      /* DM_TRUE=自动回写 B2/M2 */
  bool_t bRecordUsageToM6;                    /* DM_TRUE=轮末向 M6 usage_record_turn 记账 */
  const char *pcDataDir;                      /* BF-578: 可选数据目录（隔离 MCP Profile 配置） */
  void *pvUser;
} bf_api_acp_hooks_st;

/* ========================================================================== */
/* 生命周期与进程池配置                                                        */
/* ========================================================================== */

int bf_api_acp_init(dm_in const bf_api_acp_hooks_st *pstHooks);
void bf_api_acp_fini(void);
void bf_acp_switch_quiesce(void);
void bf_acp_switch_resume(void);
uint32 bf_acp_switch_drain_and_cancel(dm_in uint32 u32GraceMs);
void bf_acp_agy_probe_cache_reset(void);
void bf_acp_extradirs_reset_cache(void);

int bf_acp_pool_config_set(dm_in const bf_acp_pool_cfg_st *pstCfg);
int bf_acp_pool_config_get(dm_out bf_acp_pool_cfg_st *pstOut);

/* ========================================================================== */
/* 四厂商命令构建、进程池槽位、收发与遥测解码                                  */
/* ========================================================================== */

int bf_acp_build_cmd(dm_in const bf_acp_cmd_req_st *pstReq, dm_out bf_acp_cmd_spec_st *pstOut);
int bf_acp_vendor_mux_caps_get(dm_in const char *pcVendor, dm_out bf_acp_vendor_caps_st *pstOut);

int bf_acp_acquire_slot(dm_in const bf_acp_spawn_req_st *pstReq, dm_out uint32 *pu32SlotIDOut);
int bf_acp_slot_get(dm_in uint32 u32SlotID, dm_out bf_acp_slot_view_st *pstOut);
int bf_acp_pool_list(dm_out bf_acp_slot_view_st *pastOut, dm_in uint32 u32Cap,
                     dm_out uint32 *pu32Count);
int bf_acp_pool_on_env_changed(dm_in const char *pcVendorOpt, dm_in const char *pcNewEnvFp);
uint32 bf_acp_pool_sweep_idle(dm_in uint64 u64NowMonoMs);
uint32 bf_acp_pool_drain_bot_cwd_mismatch(dm_in int64 i64BotID, dm_in const char *pcNewCwdNorm);

int bf_acp_send_prompt(dm_in const bf_acp_prompt_req_st *pstReq,
                       dm_out bf_acp_prompt_res_st *pstResOpt);
int bf_acp_send_steer(dm_in const bf_acp_prompt_req_st *pstReq,
                      dm_out bf_acp_prompt_res_st *pstResOpt);
int bf_acp_cancel_turn(dm_in uint32 u32SlotID, dm_in int64 i64TurnID);
int bf_acp_stop_slot(dm_in uint32 u32SlotID);
uint32 bf_acp_stop_bot_slots(dm_in int64 i64BotID);

/* 原生 /compact 能力探测与执行（不支持时返 DM_UNSUPPORTED 交由 B2 走 handoff_fallback） */
bool_t bf_acp_probe_native_compact(dm_in uint32 u32SlotID);

/* BF-255 音频能力校验与 ACP_B_AUDIO / ACP_B_LINK 块构建 */
int bf_acp_build_audio_block(dm_in const bf_acp_audio_req_st *pstReq,
                             dm_out bf_acp_audio_block_st *pstOut);
void bf_acp_audio_block_free(dm_io bf_acp_audio_block_st *pstBlock);

/* BF-256 单行 ACP JSON-RPC 2.0 通知/响应解码并联动 B2/M2/M6（亦可供单测直测） */
int bf_acp_decode_update_line(dm_in uint32 u32SlotID, dm_in const char *pcLine, dm_in size_t uLen,
                              dm_out bf_acp_update_ev_st *pstOut);

/* 脱敏 ACP 追踪帧查询（agent.acp.trace 5381） */
int bf_acp_trace_list(dm_in int64 i64TurnID, dm_out bf_acp_trace_item_st *pastOut,
                      dm_in uint32 u32Cap, dm_out uint32 *pu32Count);

/* L4 Local RPC 扩展分发回调（agent.vendor.list / pool.list / pool.config / turn.cancel /
 * acp.trace） */
typedef void (*bf_acp_rpc_done_cb)(dm_in int iRc, dm_in const char *pcRespJson,
                                   dm_in size_t uRespLen, dm_io void *pvUser);
int bf_acp_rpc_dispatch(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                        dm_in const char *pcReqJson, dm_in size_t uReqLen,
                        dm_in bf_acp_rpc_done_cb pfDone, dm_io void *pvDoneUser,
                        dm_io void *pvExtUser);

/* B2 对话派发回调（实时流式执行 ACP 并落库回复）、跨机远端执行入口与按 turn_id/bot_id 取消 */
void bf_acp_on_chat_dispatch(dm_in const bf_chat_dispatch_out_st *pstDisp, dm_io void *pvUser);
void bf_acp_on_remote_turn_exec(dm_in const bf_acp_remote_turn_req_st *pstReq);
uint32 bf_acp_list_active_turns(dm_out int64 *pi64TurnIDs, dm_in uint32 u32Cap, dm_io void *pvUser);
int bf_acp_cancel_turn_by_id(dm_in int64 i64TurnID, dm_in int64 i64BotID);
int bf_acp_cancel_remote_turn(dm_in const char *pcOriginDeviceID, dm_in int64 i64OriginTurnID,
                              dm_in const char *pcBotUid);
bool_t bf_acp_can_steer_bot(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                            dm_in const char *pcVendorOpt, dm_io void *pvUser);
void bf_acp_flush_partial_for_steer(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                    dm_io void *pvUser);
int bf_acp_on_chat_steer(dm_in const bf_chat_dispatch_out_st *pstDisp, dm_io void *pvUser);
int bf_acp_steer_remote_turn(dm_in const char *pcOriginDeviceID, dm_in const char *pcTurnUID,
                             dm_in int64 i64OriginTurnID, dm_in const char *pcBotUid,
                             dm_in const char *pcPrompt, dm_in const char *pcAttachJson,
                             dm_io void *pvUser);
void bf_acp_on_remote_stream_ev(dm_in int64 i64TurnID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                dm_in const char *pcTagOpt, dm_in const char *pcPayloadOpt,
                                dm_in size_t uPayloadLen, dm_io void *pvUser);
int bf_acp_arm_preempt_for_human(dm_in int64 i64OldTurnID, dm_in int64 i64BotID,
                                 dm_in int64 i64NewConvID, dm_in int64 i64NewMsgID,
                                 dm_in bool_t bResumeOldConv, dm_io void *pvUser);
void bf_acp_clear_preempt_resume(dm_in int64 i64BotID);
void bf_acp_reset_conv_context(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                               dm_in uint64 u64AfterTokens, dm_io void *pvUser);
/* BF-591: 轮末静默热切非中断排空（仅吊销旧会话令牌并排空旧槽位，永不取消活跃 runner） */
void bf_acp_drain_conv_for_handoff(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_io void *pvUser);

/* BF-P3-053: CLI 探针就绪后异步拉起一次性 ACP 进程采集各可用厂商实时 availableModels */
void bf_acp_probe_vendor_models_on_catalog_ready(dm_in int iRc, dm_io void *pvUser);
/* BF-588: 支持强制清缓存重探（pcVendorOpt 为 NULL/空串表示全部可用厂商） */
void bf_acp_probe_vendor_models_force(dm_in bool_t bForce, dm_in const char *pcVendorOpt,
                                      dm_io void *pvUser);

/* M4 审批待办结果回执（唤醒挂起的 session/request_permission 权限请求） */
void bf_acp_on_todo_reply(dm_in const char *pcTodoID, dm_in const char *pcAction,
                          dm_in const char *pcAnswerJson);

/* BF-497: 查询 ACP 活跃流式快照（i64ConvID > 0 返单条对象 JSON；<= 0 返全部活跃流 JSON 数组） */
int bf_acp_active_stream_snapshot(dm_in int64 i64ConvID, dm_in int64 i64BotIDOpt,
                                  dm_out char **ppcJsonOut, dm_out size_t *puLenOut,
                                  dm_io void *pvUser);

/* BF-576: 0-Token 只读活性探针，供 B3 task_batch 到期复核使用 */
bool_t bf_acp_is_bot_making_progress(dm_in int64 i64BotID);
/* BF-797: 查询指定 Bot 在本机 ACP runner/slot 上是否存在未结束的活跃轮次，及 6427 集群钩子 */
struct bf_cluster_bot_info;
bool_t bf_acp_has_active_turn_for_bot(dm_in int64 i64BotID);
int bf_acp_cluster_bot_get(dm_in int64 i64BotID, dm_out struct bf_cluster_bot_info *pstOut,
                           dm_io void *pvUser);
int bf_acp_cluster_turn_cancel(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                               dm_io void *pvUser);
/* T4-ISS-07: 角色或 MCP 绑定变更时热吊销令牌、排空空闲槽位或标记忙槽轮末重开 */
void bf_acp_invalidate_role_mcp(dm_in int64 i64ProjID, dm_in int64 i64BotIDOpt,
                                dm_in int64 i64RoleIDOpt, dm_in const char *pcReason);

#ifdef __cplusplus
}
#endif

#endif /* BF_API_ACP_H */
