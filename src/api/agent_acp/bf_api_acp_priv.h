/**
 ******************************************************************************
 * @file    bf_api_acp_priv.h
 * @brief   agent_acp 模块内部数据结构与跨文件辅助声明（严禁跨模块引用）。
 ******************************************************************************
 */
#ifndef BF_API_ACP_PRIV_H
#define BF_API_ACP_PRIV_H

#include "bf_api_acp.h"
#include "common/bf_common_util.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#define BF_ACP_RX_LINE_MAX (2u * 1024u * 1024u)
#define BF_ACP_MAX_CRASH_RECOVERIES 1u
#define BF_ACP_STREAM_BLOCKS_MAX 128u
#define BF_ACP_STREAM_BLOCKS_JSON_MAX (512u * 1024u)
#define BF_ACP_EXT_MCP_MAX 16u
#define BF_ACP_EXT_MCP_ARR_MAX 32u
#define BF_ACP_STALE_REQ_GRACE_MS 15000ULL
#define BF_ACP_STEER_RESP_TIMEOUT_MS 30000ULL
#define BF_ACP_TURN_MAX_STEER_CHAIN 8u
#define BF_ACP_PERSIST_FLUSH_INTERVAL_MS 3000ULL
#define BF_ACP_PERSIST_FLUSH_MIN_MS 1000ULL
#define BF_ACP_PERSIST_FLUSH_DELTA_BYTES 1024u
#define BF_ACP_ASYNC_SEG_SEAL_MS 15000ULL
#define BF_ACP_ASYNC_QUIET_SEAL_MS 12000ULL
#define BF_ACP_ASYNC_ARMED_MAX_IDLE_MS 1800000ULL
#define BF_ACP_ASYNC_POLL_INTERVAL_MS 5000ULL
#define BF_ACP_PREEMPT_RESUME_EXPIRE_MS 900000ULL
#define BF_ACP_TEL_ACTIVE_TOOLS_MAX 32u
#define BF_ACP_TEL_TOOL_ID_CAP 64u

typedef struct bf_acp_prompt_route
{
  uint64 u64ReqID;
  int64 i64ConvID;
  int64 i64TurnID;
  int64 i64MsgID;
  int64 i64ConvSeq;
  uint64 u64SentMonoMs;
  bool_t bPreempted;
} bf_acp_prompt_route_st;

typedef struct bf_acp_preempt_resume
{
  bool_t bPending;
  int64 i64ConvID;
  int64 i64PrevTurnID;
  int64 i64PrevMsgID;
  char acConvKind[24];
  uint64 u64PreemptedMonoMs;
} bf_acp_preempt_resume_st;

typedef struct bf_acp_tel_tool_ent
{
  bool_t bUsed;
  char acToolID[BF_ACP_TEL_TOOL_ID_CAP];
} bf_acp_tel_tool_ent_st;

/* BF-689: 窗口快照（last）与多调用累计计费账本（total diff）严格分离 */
typedef struct bf_acp_billing_counters
{
  uint64 u64In;
  uint64 u64CacheRead;
  uint64 u64CacheCreate;
  uint64 u64Out;
  uint64 u64Reasoning;
  uint64 u64Total;
} bf_acp_billing_counters_st;

typedef struct bf_acp_billing_state
{
  bool_t bHasThreadBase;
  char acThreadID[128];
  bf_acp_billing_counters_st stPrevTotal;
  bool_t bHasTurnDelta;
  uint32 u32TurnBillEvents;
  bf_acp_billing_counters_st stTurnDelta;
} bf_acp_billing_state_st;

typedef struct bf_acp_ext_mcp_kv
{
  char acKey[128];
  char acVal[512];
} bf_acp_ext_mcp_kv_st;

typedef struct bf_acp_ext_mcp_spec
{
  char acName[128];
  char acTransport[16];
  bool_t bIsHttp;
  char acUrl[512];
  char acCommand[256];
  char aacArgs[BF_ACP_EXT_MCP_ARR_MAX][256];
  uint32 u32ArgCount;
  bf_acp_ext_mcp_kv_st astHeaders[BF_ACP_EXT_MCP_ARR_MAX];
  uint32 u32HeaderCount;
  bf_acp_ext_mcp_kv_st astEnv[BF_ACP_EXT_MCP_ARR_MAX];
  uint32 u32EnvCount;
} bf_acp_ext_mcp_spec_st;

typedef struct bf_acp_proc bf_acp_proc_st;
typedef struct bf_acp_slot bf_acp_slot_st;

typedef enum bf_acp_sblk_kind
{
  BF_ACP_SBLK_THINKING = 1,
  BF_ACP_SBLK_TOOL = 2,
  BF_ACP_SBLK_TEXT = 3
} bf_acp_sblk_kind_et;

typedef struct bf_acp_stream_block
{
  uint32 u32Seq;
  bf_acp_sblk_kind_et eKind;
  char *pcText;
  size_t uTextLen;
  size_t uTextCap;
  int64 i64DurationMs;
  int64 i64StartMonoMs;
  char acToolID[128];
  char acToolName[512];
  char acToolStatus[24];
  char acToolDetail[512];
} bf_acp_stream_block_st;

typedef struct bf_acp_timer_box
{
  dm_timer_st stTimer;
  bf_acp_proc_st *pstProc;
  bf_acp_slot_st *pstSlot;
  uint8 u8Kind; /* 1=proc_handshake, 2=slot_cancel, 3=proc_stop, 4=slot_open */
  bool_t bCancelled;
} bf_acp_timer_box_st;

struct bf_acp_proc
{
  bool_t bUsed;
  uint32 u32ProcID;
  uint32 u32Gen;
  bf_acp_slot_state_et eState;
  bf_proc_h hProc;
  char acVendor[32];
  char acEnvFp[64];
  char acLaunchFp[65];
  bool_t bSkipPerms;
  bool_t bSharedMux;
  bool_t bViaApiRelay;
  bool_t bCleanStopRequested;
  bool_t bRealProc;
  bf_acp_caps_st stCaps;
  uint64 u64InitReqID;
  uint32 u32AttachedSlots;
  uint32 u32ActiveTurns;
  uint64 u64LastActiveMonoMs;
  uint64 u64LastRxMonoMs;
  uint32 u32WriteBusyStreak;
  int64 i64OwnerProjID;      /* BF-644: 0=共享拼车池, >0=项目独享池 */
  bool_t bWriteCongested;    /* BF-646: 共享进程写阻塞拥塞标，暂停新槽路由 */
  bool_t bDraining;          /* BF-644 v2: 低峰缩容只出不进，自然排空后优雅退出 */
  uint64 u64DrainingSinceMs; /* BF-644 v2: 进入 bDraining 的单调时钟 */
  char acMcpProfile[24];

  /* stdout 行重组缓冲（归属单 OS 进程，零跨会话撕裂；uRxOff 游标避免每行 memmove） */
  char *pcRxBuf;
  size_t uRxOff;
  size_t uRxLen;
  size_t uRxCap;
  bool_t bRxDiscardUntilNl;

  /* 进程级握手/优雅停定时器盒 */
  bf_acp_timer_box_st *pstTimerBox;
};

struct bf_acp_slot
{
  bool_t bUsed;
  uint32 u32SlotID;
  uint32 u32Gen;
  uint32 u32ProcID;
  uint32 u32ProcGen;
  bf_acp_slot_state_et eState;
  bf_proc_h hProc;
  char acVendor[32];
  char acEnvFp[64];
  char acLaunchFp[65];
  char acPermMode[32];
  char acModel[128];
  char acEffort[32];
  char acServiceTier[32];
  char acReqPermMode[32];
  char acReqModel[128];
  char acReqEffort[32];
  char acReqServiceTier[32];
  char acCwd[512];
  char acDeviceID[64];
  char acNativeSessID[128];
  char acWantedResumeSessID[128];
  char acMcpToken[128];
  char aacExtraDirs[BF_ACP_EXTRA_DIRS_MAX][512];
  uint32 u32ExtraDirCount;
  bool_t bSkipPerms;
  bool_t bSharedMux;
  bool_t bViaApiRelay; /* D8: DM_TRUE=已注入本地中转池 BASE_URL，由代理池唯一记账 */
  bool_t bTriedSessionLoad;
  bool_t bSessionLoading;
  bool_t bSessionLoaded;
  bool_t bNeedsHistoryFallback;
  bool_t bForceRevokeTokenOnStop;
  bool_t bPendingMigrate;       /* BF-644: 拼车->独享轮次边界无损迁槽标记 */
  bool_t bForceReopenAfterTurn; /* T4-ISS-07: 角色/MCP 绑定变更后忙槽轮末强制重开 */
  bool_t bRestrictSubagents;
  bool_t bIsManager;
  int64 i64RoleID;
  char acRoleName[BF_CHAT_NAME_CAP];
  char acMcpProfile[24];
  char acMcpBindingsJson[BF_CHAT_MCP_BINDINGS_CAP];
  char acMcpBindFp[32];
  uint64 u64LastRxMonoMs;
  char acRolePrompt[BF_CHAT_ROLE_PROMPT_CAP];
  int64 i64CurRoleMs;
  int64 i64CurGlobalMs;
  int64 i64CurBotMs;
  int64 i64InjectedRoleMs;
  int64 i64InjectedGlobalMs;
  int64 i64InjectedBotMs;
  uint64 u64InjectedRoleHash;
  uint64 u64InjectedGlobalHash;
  uint64 u64InjectedBotHash;
  bool_t bL1MemInjected;
  bool_t bFallbackL1Pending;
  size_t uL0MetaBytes;
  bf_acp_caps_st stCaps;
  bool_t bHasModelConfigOpt;
  bool_t bHasThoughtConfigOpt;
  bool_t bHasModeConfigOpt;
  char acConfigModelOptID[64];
  char acConfigThoughtOptID[64];
  char acConfigModeOptID[64];

  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  int64 i64LastChannelConvID;
  char acLastChannelKind[16];
  char acLastBoundarySessKey[256];
  int64 i64LastCommittedConvSeq;
  int64 i64ActiveTurnID;
  char acTurnUID[128];
  int64 i64TurnStartMs;
  int64 i64FirstChunkMs;
  int64 i64PromptStartMs;
  int64 i64FirstChunkMonoMs;
  uint64 u64StreamOutBytes;
  uint64 u64LastUsedTokens;
  uint64 u64LastContextWindow;
  uint64 u64NativeContextWindow; /* BF-689: 厂商原生上报窗口，绝不被目录估算覆写 */
  bool_t bHasContextThisTurn;
  uint32 u32ToolCallsThisTurn;
  bool_t bHasFirstOutput;
  bool_t bGenActive;
  int64 i64GenSegStartMonoMs;
  int64 i64ActiveGenMs;
  int64 i64ToolWaitStartMonoMs;
  int64 i64ToolExecMs;
  int64 i64LastToolDoneMonoMs;
  int64 i64TurnDoneMonoMs;
  uint32 u32RunningToolCount;
  bf_acp_tel_tool_ent_st astRunningTools[BF_ACP_TEL_ACTIVE_TOOLS_MAX];
  char acLastContextSource[16];
  int64 i64LastTtftMs;
  int64 i64LastElapsedMs;
  double dLastOutputTps;
  double dLastCacheHitRate;
  uint64 u64LastTelemetryEmitMs;
  uint32 u32ActiveTurns;
  uint64 u64LastActiveMonoMs;

  /* 上下文黄金水位治理（每会话独立统计，BF-490 含双表水位与空闲边界换班标记） */
  uint32 u32TurnCount;
  uint64 u64CumTokens;
  uint32 u32WatermarkPct;
  uint32 u32WatermarkLevel; /* 0=normal, 1=warn, 2=handoff */
  uint32 u32CompactCount;
  uint32 u32RedPctStreak;
  uint8 u8WatermarkZone; /* 0=GREEN, 1=YELLOW, 2=RED */
  bool_t bPreCompactSynced;
  bool_t bWatermarkWarned;
  bool_t bWatermarkHandoffPending;
  bool_t bWatermarkHandoffDone;
  bool_t bHandoffPendingIdle;
  bool_t bHandoffInFlight;
  char acHandoffReason[32];
  bool_t bSilentRetireTurn;
  bool_t bRetireTimerArmed;
  uint32 u32RetireJobID;
  char *pcRetireBuf;
  size_t uRetireLen;
  size_t uRetireCap;
  char acRetireReason[48];
  char acRetireActionId[96];
  bool_t bManualRetire;
  int64 i64RetireConvID;
  char acRetireStateFile[BF_CHAT_PATH_CAP];
  char *pcRetireMustReadJson;
  bf_chat_handoff_trigger_cb pfRetireDone;
  void *pvRetireDoneUser;

  /* JSON-RPC 2.0 握手与请求关联（BF-622 F-1a FIFO 路由队与跨窗抢话续跑） */
  uint64 u64InitReqID;
  uint64 u64SessNewReqID;
  uint64 u64PromptReqID;
  bf_acp_prompt_route_st astPromptRoutes[BF_ACP_STEER_INFLIGHT_MAX];
  uint32 u32PromptRouteCount;
  bf_acp_preempt_resume_st stPreemptResume;
  bool_t bLastCancelWasPreempt;
  uint64 u64SteerReqID;
  uint64 u64SteerReqSentMonoMs;
  uint32 u32SteerChainCount;
  uint8 u8SteerPendingKind; /* 0=none, 1=codex_turn_steer, 2=opencode_steering */
  bool_t bSteerDeferredTurnDone;
  bool_t bSteerDeferredErr;
  char acSteerDeferredStopReason[32];
  char acSteerDeferredErr[128];
  char *pcPendingSteerText;
  char *pcPendingSteerAttachJson;
  int64 i64PendingSteerTurnID;
  uint64 u64CompactReqID;
  bool_t bHandshakeDone;
  bool_t bCancellingTurn;
  char acActiveCodexTurnID[96]; /* Codex app-server 活跃 turnId（供 turn/interrupt & turn/steer） */

  /* 当前轮次累计用量（用于轮末 M6 唯一记账口，含并发 prompt handoff 累加） */
  uint64 u64LastRawIn;
  uint64 u64LastRawOut;
  uint64 u64LastRawCacheRead;
  uint64 u64LastRawCacheCreate;
  uint64 u64LastRawReasoning;
  double dLastCostUsd;
  uint64 u64HandoffRawIn;
  uint64 u64HandoffRawOut;
  uint64 u64HandoffRawCacheRead;
  uint64 u64HandoffRawCacheCreate;
  uint64 u64HandoffRawReasoning;
  double dHandoffCostUsd;
  bool_t bHasUsageThisTurn;
  bf_acp_billing_state_st stBilling; /* BF-689: 线程级累计计费基线与本轮差分账本 */
  int64 i64CompactionMsgID;
  bool_t bCompactionDoneInTurn;

  /* 兼容直调解码时的行缓冲 */
  char *pcRxBuf;
  size_t uRxLen;
  size_t uRxCap;

  /* BF-385: 本轮去重累计思考正文与思考耗时（毫秒） */
  char *pcThinkingBuf;
  size_t uThinkingLen;
  size_t uThinkingCap;
  int64 i64ThinkStartMonoMs;
  int64 i64ThinkingMs;
  bool_t bThinkStopped;

  /* 槽位级会话打开/取消超时定时器盒（独立生命周期防 UAF） */
  bf_acp_timer_box_st *pstTimerBox;

  /* ANOM-15：异步子体唤醒单轨（ACP 主轨）捕获状态 */
  uint64 u64HeldAsyncPromptReqID;
  int64 i64LastAsyncOriginConvID;
  bool_t bAsyncSubagentArmed;
  bool_t bAsyncStreamActive;
  bool_t bAsyncFenced;
  uint64 u64AsyncArmedMonoMs;
  uint64 u64AsyncLastEventMonoMs;
  int64 i64AsyncTurnID;
  int64 i64AsyncMsgID;
  bool_t bAsyncTimerArmed;
};

typedef struct bf_acp_mgr
{
  bool_t bInited;
  bool_t bSchedHeld;
  bool_t bAsyncPollArmed;
  bool_t bPresenceArmed;
  uint32 u32MgrEpoch;
  bf_api_acp_hooks_st stHooks;
  char acDataDir[512];
  bf_acp_pool_cfg_st stCfg;
  uint64 u64NextRpcID;
  uint32 u32NextProcGen;
  uint32 u32NextSlotGen;
  uint32 u32IdleSweepJobID;
  bf_acp_proc_st astProcs[BF_ACP_PROC_MAX];
  bf_acp_slot_st astSlots[BF_ACP_SLOT_MAX];
  bf_acp_trace_item_st astTrace[BF_ACP_TRACE_RING_MAX];
  uint32 u32TraceHead;
  uint32 u32TraceCount;
} bf_acp_mgr_st;

typedef struct bf_acp_rstream_timer
{
  dm_timer_st stTimer;
  uint32 u32MgrEpoch;
  uint32 u32RunnerIdx;
  uint64 u64RunSeq;
  bool_t bCancelled;
} bf_acp_rstream_timer_st;

typedef struct bf_acp_persist_timer
{
  dm_timer_st stTimer;
  uint32 u32MgrEpoch;
  uint32 u32RunnerIdx;
  uint64 u64RunSeq;
  bool_t bCancelled;
} bf_acp_persist_timer_st;

typedef struct bf_acp_pre_steer_flush_ctx bf_acp_pre_steer_flush_ctx_st;

/* BF-742: 显式 runner 生命周期状态机（区分 DRAINING_FINISH 异步落库窗口） */
typedef enum bf_acp_runner_phase
{
  BF_ACP_RPHASE_INIT = 0,
  BF_ACP_RPHASE_STARTING = 1,
  BF_ACP_RPHASE_STREAMING = 2,
  BF_ACP_RPHASE_DRAINING_FINISH = 3
} bf_acp_runner_phase_et;

typedef struct bf_acp_turn_runner
{
  bool_t bUsed;
  bf_acp_runner_phase_et ePhase;
  uint64 u64RunSeq;
  uint32 u32SlotID;
  uint32 u32SlotGen;
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64ProjID;
  char acTurnUID[128];
  char acBotUID[64];
  char acConvUID[64];
  char acMsgUID[64];
  char acOriginDeviceID[64];
  int64 i64OriginTurnID;
  int64 i64OriginConvID;
  int64 i64OriginBotID;
  char acDeviceID[64];
  char acVendor[32];
  char acModel[128];
  char acPermMode[32];
  char acEffort[32];
  char acServiceTier[32];
  char acCwd[512];
  char acResumeSessID[128];
  bool_t bSkipPerms;
  bool_t bIsManager;
  uint32 u32ProjActiveBotCount;
  bool_t bRestrictSubagents;
  int64 i64RoleID;
  char acRoleName[BF_CHAT_NAME_CAP];
  char acRolePrompt[BF_CHAT_ROLE_PROMPT_CAP];
  char acMcpBindingsJson[BF_CHAT_MCP_BINDINGS_CAP];
  int64 i64RoleUpdatedMs;
  char *pcGlobalMem;
  int64 i64GlobalMemUpdatedMs;
  char *pcBotMem;
  int64 i64BotMemUpdatedMs;
  bool_t bMemSnapFetched;
  bool_t bBoundarySessionKnown;
  bool_t bBoundarySessionFound;
  int64 i64SessionLastSeenConvSeq;
  uint8 u8RecoveryAttempts;
  bool_t bRecoveryCtxFetched;
  bool_t bPersistedHandoffChecked;
  char *pcRecoveryCtx;
  size_t uRecoveryCtxLen;
  char *pcPrompt;
  size_t uPromptLen;
  size_t uPromptCap;
  char *pcDedupAttachJson;
  size_t uDedupAttachLen;
  size_t uDedupAttachCap;
  char *pcReplyBuf;
  size_t uReplyLen;
  size_t uReplyCap;
  char *pcStreamBuf;
  size_t uStreamLen;
  size_t uStreamCap;
  uint8 u8StreamKind; /* 0=none, 1=delta, 2=thinking */
  bf_acp_rstream_timer_st *pstStreamTimer;
  int64 i64StartedAtMs;
  bf_acp_stream_block_st *pastBlocks;
  uint32 u32BlockCount;
  uint32 u32BlockCap;
  uint32 u32LastBlockSeq;
  char acCurPhase[24];
  bool_t bEmittedStreaming;
  bool_t bPromptSent;
  bool_t bWaitCancelSettle;
  bool_t bHasFlushedSegment;
  bool_t bFinished;
  int64 i64BusyDeferSinceMonoMs;
  uint8 u8BusyDeferRetries;
  uint64 u64LastProgressMonoMs;
  uint64 u64LastLivenessEmitMonoMs;
  uint64 u64LastTranscriptSize;
  int64 i64LastTranscriptMtimeMs;
  char acConvKind[24];
  int64 i64PeerBotID;
  int64 i64StreamingMsgID;
  int64 i64StreamingConvSeq;
  uint32 u32StreamSegGen;
  bool_t bSegPrecreateInFlight;
  uint32 u32SteerSplitBudget;
  bool_t bIsImplicitAsync;
  bool_t bPrecreateInFlight;
  bool_t bSealPendingAfterOpen;
  bool_t bDisarmAfterOpenSeal;
  char acPendingSealReason[32];
  size_t uPersistFlushedReplyLen;
  size_t uPersistFlushedThinkLen;
  uint32 u32PersistFlushedBlocks;
  uint32 u32PersistSegSeq;
  uint64 u64LastPersistMonoMs;
  bool_t bPersistDirty;
  bool_t bPersistInFlight;
  bf_acp_persist_timer_st *pstPersistTimer;
  bool_t bWatchdogTripped;
  bool_t bWaitUpdaterSettle;
  int64 i64LastPreSteerTextMsgID;
  uint32 u32PreSteerTailGen;
  bool_t bPreSteerFlushInFlight;
  bool_t bTailAbsorbArmed;
  uint64 u64TailAbsorbArmedMonoMs;
  char *pcPendingTailBuf;
  size_t uPendingTailLen;
  size_t uPendingTailCap;
  bf_acp_pre_steer_flush_ctx_st *pstPreSteerFlushCtx; /* 弱引用，由在途 DB 回调独占释放 */
} bf_acp_turn_runner_st;

extern bf_acp_mgr_st g_stAcpMgr;
extern bf_acp_turn_runner_st g_astAcpRunners[BF_ACP_SLOT_MAX];

/* 字符串与缓冲区辅助（bf_api_acp_proto.c） */
void bf_acp__copy_str(dm_out char *pcDst, dm_in size_t uCap, dm_in const char *pcSrc);
int bf_acp__sb_append(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                      dm_in const char *pcData, dm_in size_t uDataLen);
int bf_acp__sb_append_cstr(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                           dm_in const char *pcStr);
int bf_acp__sb_append_json_str(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                               dm_in const char *pcStr);
void bf_acp__trace_record(dm_in int64 i64TurnID, dm_in const char *pcDir, dm_in const char *pcRaw,
                          dm_in size_t uLen);

/* 共享进程池与多路复用路由器（bf_api_acp_mux.c） */
bf_acp_proc_st *bf_acp__proc_by_id(dm_in uint32 u32ProcID);
bf_acp_proc_st *bf_acp__slot_proc(dm_in const bf_acp_slot_st *pstSlot);
bf_acp_slot_st *bf_acp__slot_by_id(dm_in uint32 u32SlotID);
void bf_acp__proc_stop_timer(dm_io bf_acp_proc_st *pstProc);
void bf_acp__proc_start_timer(dm_io bf_acp_proc_st *pstProc, dm_in uint8 u8Kind,
                              dm_in uint32 u32Ms);
void bf_acp__compute_launch_fp_ex(dm_in const bf_acp_cmd_spec_st *pstCmd,
                                  dm_in const char *pcResolvedExe, dm_in const char *pcExtraFlags,
                                  dm_in bool_t bRestrictSubagents, dm_in const char *pcMcpProfile,
                                  dm_out char acOut[65]);
static inline void bf_acp__compute_launch_fp(dm_in const bf_acp_cmd_spec_st *pstCmd,
                                             dm_in const char *pcResolvedExe,
                                             dm_in const char *pcExtraFlags,
                                             dm_in bool_t bRestrictSubagents, dm_out char acOut[65])
{
  bf_acp__compute_launch_fp_ex(pstCmd, pcResolvedExe, pcExtraFlags, bRestrictSubagents, "code",
                               acOut);
}
int bf_acp__proc_acquire(dm_in const bf_acp_cmd_spec_st *pstCmd,
                         dm_in const bf_acp_spawn_req_st *pstReq, dm_in const char *pcResolvedExe,
                         dm_in const char *pcLaunchFp, dm_out bf_acp_proc_st **ppstOut);
int bf_acp__proc_send_line(dm_io bf_acp_proc_st *pstProc, dm_in int64 i64TraceTurnID,
                           dm_in const char *pcJson, dm_in size_t uLen);
int bf_acp__proc_stop(dm_io bf_acp_proc_st *pstProc);
bool_t bf_acp__proc_has_other_slot_with_sess(dm_in const bf_acp_slot_st *pstSlot);
void bf_acp__proc_detach_slot(dm_io bf_acp_slot_st *pstSlot, dm_in bool_t bSendClose);
void bf_acp__procs_fini(void);
int bf_acp__procs_on_env_changed(dm_in const char *pcVendorOpt, dm_in const char *pcNewEnvFp);
uint32 bf_acp__procs_sweep_idle(dm_in uint64 u64NowMonoMs);
void bf_acp__emit_acp_notice(dm_in int64 i64ConvID, dm_in int64 i64BotID, dm_in const char *pcLevel,
                             dm_in const char *pcCode, dm_in const char *pcMsg);
int bf_acp__proc_decode_line(dm_io bf_acp_proc_st *pstProc, dm_in const char *pcLine,
                             dm_in size_t uLen);
bool_t bf_acp__proc_rx_prepare_chunk(dm_io bf_acp_proc_st *pstProc, dm_io const uint8 **ppu8Data,
                                     dm_io uint32 *pu32Len);
void bf_acp__slot_release_resources_ex(dm_io bf_acp_slot_st *pstSlot,
                                       dm_in bool_t bRevokeSessToken);
void bf_acp__sweep_timer_sync(void);
bool_t bf_acp__has_matching_bot_slot(dm_in const bf_acp_spawn_req_st *pstReq);
bool_t bf_acp__has_cancelling_slot(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                   dm_in const char *pcSessIDOpt);
bool_t bf_acp__proc_handle_dead_pipe_slot(dm_in uint32 u32SlotID, dm_out char *pcSavedSessOut,
                                          dm_in size_t uSavedCap);

/* 会话打开（session/load 优先 + 降级）、崩溃自愈与黄金水位（bf_api_acp_recovery.c） */
int bf_acp__slot_open_session(dm_io bf_acp_slot_st *pstSlot);
void bf_acp__handle_sess_open_resp(dm_io bf_acp_slot_st *pstSlot,
                                   dm_in const dm_json_val_t *pstRoot, dm_in bool_t bHasErr,
                                   dm_in const char *pcErrMsg);
void bf_acp__persist_session_ref(dm_in const bf_acp_slot_st *pstSlot);
typedef struct bf_acp_econ_caps
{
  uint64 u64YellowTokens;
  uint64 u64HandoffTokens;
  uint64 u64RedTokens;
} bf_acp_econ_caps_st;

void bf_acp__watermark_resolve_caps(dm_in const bf_acp_slot_st *pstSlot,
                                    dm_in uint64 u64ContextWindow,
                                    dm_out bf_acp_econ_caps_st *pstOut);
void bf_acp__watermark_reset_slot(dm_io bf_acp_slot_st *pstSlot);
uint8 bf_acp__watermark_calc_zone(dm_in const bf_acp_slot_st *pstSlot);
void bf_acp__watermark_on_usage(dm_io bf_acp_slot_st *pstSlot, dm_in uint64 u64UsedTokens,
                                dm_in uint64 u64ContextWindow, dm_in uint32 u32Pct);
void bf_acp__watermark_on_compaction_done(dm_io bf_acp_slot_st *pstSlot,
                                          dm_in uint64 u64AfterTokens);
void bf_acp__watermark_on_turn_done(dm_io bf_acp_slot_st *pstSlot, dm_in uint64 u64InTokens,
                                    dm_in uint64 u64OutTokens);
void bf_acp__send_session_close(dm_io bf_acp_proc_st *pstProc, dm_in const char *pcSessID);
void bf_acp__send_slot_close(dm_io bf_acp_proc_st *pstProc, dm_in const char *pcSessID);
bool_t bf_acp__proc_requires_skip_isolation(dm_in const bf_acp_cmd_spec_st *pstCmd);
bool_t bf_acp__slot_has_active_runner(dm_in uint32 u32SlotID);
uint32
bf_acp__collect_runner_extra_dirs(dm_in const bf_acp_turn_runner_st *pstRun,
                                  dm_out char aacExtra[BF_ACP_EXTRA_DIRS_MAX][BF_WS_PATH_CAP],
                                  dm_out const char *apcPtrs[BF_ACP_EXTRA_DIRS_MAX]);
void bf_acp__runner_fill_spawn_req(dm_in const bf_acp_turn_runner_st *pstRun,
                                   dm_out char aacExtra[BF_ACP_EXTRA_DIRS_MAX][BF_WS_PATH_CAP],
                                   dm_out const char *apcExtraPtrs[BF_ACP_EXTRA_DIRS_MAX],
                                   dm_out char acEnvFp[64], dm_out bf_acp_spawn_req_st *pstOut);
bool_t bf_acp__has_live_bot_slot(dm_in const bf_acp_turn_runner_st *pstRun);
bool_t bf_acp__has_live_skip_mismatch_slot(dm_in const bf_acp_turn_runner_st *pstRun);
bool_t bf_acp__cwd_matches(dm_in const char *pcA, dm_in const char *pcB);

/* 双级 LRU、主进程常驻判定、路径子集匹配与独立会话令牌表（bf_api_acp_pool_lru.c） */
void bf_acp__sess_tokens_init(void);
void bf_acp__sess_tokens_fini(void);
bool_t bf_acp__sess_token_lookup(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                 dm_in const char *pcNativeSessID, dm_out char *pcTokOut,
                                 dm_in size_t uTokCap);
void bf_acp__sess_token_upsert(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in int64 i64ConvID,
                               dm_in const char *pcNativeSessID, dm_in const char *pcToken);
void bf_acp__sess_token_revoke_by_sess(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                       dm_in const char *pcNativeSessID);
void bf_acp__sess_token_revoke_by_conv(dm_in int64 i64BotID, dm_in int64 i64ConvID);
void bf_acp__sess_token_revoke_by_bot(dm_in int64 i64BotID);
void bf_acp__sess_token_revoke_unattached_by_bot(dm_in int64 i64BotID);
bool_t bf_acp__sess_token_is_tracked(dm_in const char *pcToken);
bool_t bf_acp__path_has_dotdot_segment(dm_in const char *pcPath);
size_t bf_acp__path_norm_len(dm_in const char *pcPath);
bool_t bf_acp__path_prefix_eq(dm_in const char *pcA, dm_in const char *pcB, dm_in size_t uLen);
bool_t bf_acp__path_is_same_or_under(dm_in const char *pcRoot, dm_in const char *pcCand);
void bf_acp__append_managed_attach_roots(dm_in const char *pcCwd, dm_io char aacDirs[][512],
                                         dm_io uint32 *pu32Cnt, dm_in uint32 u32Cap);
void bf_acp__slot_append_req_extra_dirs(dm_io bf_acp_slot_st *pstSlot,
                                        dm_in const bf_acp_spawn_req_st *pstReq);
bool_t bf_acp__path_is_under_managed_roots(dm_in const char *pcPath);
bool_t bf_acp__extra_dirs_contained(dm_in const bf_acp_slot_st *pstSlot,
                                    dm_in const char *const *ppcReqDirs, dm_in uint32 u32ReqCnt);
bool_t bf_acp__slot_matches_key(dm_in const bf_acp_slot_st *pstSlot,
                                dm_in const bf_acp_cmd_spec_st *pstCmd,
                                dm_in const bf_acp_spawn_req_st *pstReq,
                                dm_in const char *pcLaunchFp);
bool_t bf_acp__proc_is_primary(dm_in const bf_acp_proc_st *pstProc);
bool_t bf_acp__has_reclaimable_proc(void);
bool_t bf_acp__proc_has_cancelling_slot(dm_in const bf_acp_proc_st *pstProc);
bool_t bf_acp__has_other_slot_with_sess(dm_in const bf_acp_slot_st *pstSlot);
bf_acp_slot_st *bf_acp__pool_evict_lru_idle_slot(void);
bf_acp_proc_st *bf_acp__proc_acquire_via_lru(dm_in const char *pcVendor, dm_in const char *pcEnvFp,
                                             dm_in bool_t bProcSkip, dm_in const char *pcLaunchFp,
                                             dm_in int64 i64OwnerProjID, dm_in uint32 u32MuxLim);

/* BF-644: 混合项目亲和分池、最少负载路由、弹性缩容与轮次边界无损迁槽（bf_api_acp_shard.c） */
void bf_acp__shard_reset(void);
int64 bf_acp__shard_resolve_owner_proj(dm_in int64 i64ProjID, dm_in uint32 u32ProjActiveBotCount,
                                       dm_out bool_t *pbPromotedOut);
uint32 bf_acp__shard_proc_active_turns(dm_in const bf_acp_proc_st *pstProc);
uint32 bf_acp__shard_live_proc_count(void);
bool_t bf_acp__shard_has_spawn_budget(void);
bool_t bf_acp__shard_reclaim_one_empty_proc(void);
bf_acp_proc_st *bf_acp__shard_alloc_proc_slot(void);
bool_t bf_acp__shard_has_multi_shard_pool(void);
uint32 bf_acp__shard_sweep_scale_down(dm_in uint64 u64NowMonoMs);
bool_t bf_acp__shard_try_reap_drained_proc(dm_io bf_acp_proc_st *pstProc);
bf_acp_proc_st *
bf_acp__shard_try_acquire_proc(dm_in const bf_acp_cmd_spec_st *pstCmd,
                               dm_in const bf_acp_spawn_req_st *pstReq, dm_in const char *pcUseEnv,
                               dm_in const char *pcLaunchFp, dm_in int64 i64TargetOwnerProjID,
                               dm_in uint32 u32HardCap, dm_out bool_t *pbCapBlockedOut);
void bf_acp__shard_mark_proj_slots_migrate(dm_in int64 i64ProjID);
bool_t bf_acp__shard_slot_can_drain_now(dm_in const bf_acp_slot_st *pstSlot);
void bf_acp__shard_drain_migrating_slot(dm_io bf_acp_slot_st *pstSlot);

/* 外部 MCP 统一解析器、跨引擎注入与中转池环境变量（bf_api_acp_mcp_ext.c） */
bool_t bf_acp__parse_ext_mcp_spec(dm_in const bf_acct_asset_item_st *pstAsset,
                                  dm_out bf_acp_ext_mcp_spec_st *pstOut);
int bf_acp__append_ext_mcp_acp(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                               dm_in const bf_acp_slot_st *pstSlot, dm_io uint32 *pu32Emitted);
int bf_acp__append_ext_mcp_codex(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                 dm_in const bf_acp_slot_st *pstSlot, dm_io uint32 *pu32Emitted);

/* T4-ISS-07: 声明式角色 MCP 绑定、Vault JIT 注入与卸载审计（bf_api_acp_mcp_bind.c） */
void bf_acp__mcp_bind_init_slot(dm_io bf_acp_slot_st *pstSlot,
                                dm_in const bf_acp_spawn_req_st *pstReq);
bool_t bf_acp__mcp_bind_slot_stale(dm_in const bf_acp_slot_st *pstSlot,
                                   dm_in const bf_acp_spawn_req_st *pstReq);
bool_t bf_acp__mcp_bind_has_declarative(dm_in const bf_acp_slot_st *pstSlot);
bool_t bf_acp__mcp_bind_allows_name(dm_in const bf_acp_slot_st *pstSlot, dm_in const char *pcName);
int bf_acp__mcp_bind_resolve_ext_specs(dm_in const bf_acp_slot_st *pstSlot,
                                       dm_out bf_acp_ext_mcp_spec_st *pastOut, dm_in uint32 u32Cap,
                                       dm_out uint32 *pu32CountOut);
void bf_acp__mcp_bind_on_retire(dm_io bf_acp_slot_st *pstSlot);
#define BF_ACP_OPENCODE_ENV_MAX 7680u
#define BF_ACP_RELAY_ENV_MAX 10u

struct bf_acp_spawn_cmd;

void bf_acp__append_proxy_env(dm_in const char *pcProxyUrl, dm_in const char *pcNoProxy,
                              dm_io char aacProxyEnv[8][800], dm_io const char **ppcEnv,
                              dm_io uint32 *pu32Cnt);
void bf_acp__append_relay_env(dm_in const char *pcVendor, dm_in const char *pcModelOpt,
                              dm_in const char *pcBaseUrl, dm_in const char *pcTok,
                              dm_io char aacBufs[BF_ACP_RELAY_ENV_MAX][640],
                              dm_io const char **ppcEnv, dm_io uint32 *pu32Cnt);
void bf_acp__append_relay_spawn_args(dm_in const char *pcVendor, dm_in bool_t bHasRelay,
                                     dm_io struct bf_acp_spawn_cmd *pstSpawnCmd);
char *bf_acp__build_opencode_cfg_env(dm_in const char *pcVendor, dm_in bool_t bRestrictSubagents,
                                     dm_in bf_acp_opencode_cfg_fn pfBuilder, dm_io void *pvUser,
                                     dm_out size_t *puBufCapOut);
void bf_acp__free_opencode_cfg_env(dm_io char **ppcEnvBuf, dm_in size_t uBufCap);
bool_t bf_acp__updater_resolve_cmd(dm_in const char *pcVendor,
                                   dm_in const bf_cat_probe_item_st *pstProbe,
                                   dm_out char *pcExeOut, dm_in size_t uExeCap,
                                   dm_out const char *apcArgsOut[4], dm_out uint32 *pu32ArgCntOut);

/* BF-476/BF-497: 按需 15s presence 保活、运行期穿插块 blocks[] 与快照（bf_api_acp_stream_state.c）
 */
void bf_acp__presence_timer_sync(void);
void bf_acp__presence_timer_stop(void);
void bf_acp__presence_keepalive_tick(void);
void bf_acp__stream_state_on_runner_start(dm_io bf_acp_turn_runner_st *pstRun);
void bf_acp__stream_state_on_runner_clear(dm_io bf_acp_turn_runner_st *pstRun);
void bf_acp__stream_state_reset_blocks(dm_io bf_acp_turn_runner_st *pstRun);
void bf_acp__stream_state_set_phase(dm_io bf_acp_turn_runner_st *pstRun, dm_in const char *pcPhase);
void bf_acp__stream_state_ingest_ev(dm_in const bf_acp_slot_st *pstSlot,
                                    dm_in const bf_acp_update_ev_st *pstEv);
uint32 bf_acp__stream_state_last_seq(dm_in const bf_acp_slot_st *pstSlot);
void bf_acp__stream_state_emit_tool_push(dm_in const bf_acp_slot_st *pstSlot,
                                         dm_in const bf_acp_update_ev_st *pstEv);
void bf_acp__stream_state_emit_remote_tool(dm_io bf_acp_turn_runner_st *pstRun,
                                           dm_in const bf_acp_update_ev_st *pstEv);
int bf_acp__stream_state_submit_finish(dm_in const bf_acp_turn_finish_req_st *pstReq,
                                       dm_in bf_chat_id_cb pfDone, dm_io void *pvDoneUser);
int bf_acp__stream_state_format_blocks_json(dm_in const bf_acp_turn_runner_st *pstRun,
                                            dm_out char **ppcJsonOut, dm_out size_t *puLenOut);

/* 协议发包与行处理（bf_api_acp_proto.c） */
int bf_acp__send_line(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcJson, dm_in size_t uLen);
int bf_acp__send_initialize_proc(dm_io bf_acp_proc_st *pstProc);
int bf_acp__send_session_new(dm_io bf_acp_slot_st *pstSlot);
int bf_acp__send_session_load(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcResumeSessID);
void bf_acp__handle_slot_rpc_response(dm_io bf_acp_slot_st *pstSlot,
                                      dm_in const dm_json_val_t *pstRoot, dm_in uint64 u64ID,
                                      dm_out bf_acp_update_ev_st *pstOut);
int bf_acp__decode_parsed_update(dm_io bf_acp_slot_st *pstSlot, dm_in const dm_json_val_t *pstRoot,
                                 dm_out bf_acp_update_ev_st *pstOut);
void bf_acp__slot_stop_timer(dm_io bf_acp_slot_st *pstSlot);
void bf_acp__slot_start_timer(dm_io bf_acp_slot_st *pstSlot, dm_in uint8 u8Kind,
                              dm_in uint32 u32Ms);
void bf_acp__slot_revoke_mcp_token(dm_io bf_acp_slot_st *pstSlot);
uint16 bf_acp__prepare_builtin_mcp(dm_io bf_acp_slot_st *pstSlot);
int bf_acp__append_mcp_servers(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                               dm_in const bf_acp_slot_st *pstSlot, dm_in uint16 u16McpPort);
void bf_acp__handle_perm_request(dm_io bf_acp_slot_st *pstSlot, dm_in const dm_json_val_t *pstRoot,
                                 dm_in int64 i64ReqID, dm_in const char *pcStrID);
void bf_acp__perm_waits_clear_slot(dm_in uint32 u32SlotID);
void bf_acp__perm_waits_cancel_slot(dm_in uint32 u32SlotID, dm_in const char *pcReason);
bool_t bf_acp__perm_waits_has_slot(dm_in uint32 u32SlotID);
void bf_acp__finish_turn_if_draining(dm_io bf_acp_slot_st *pstSlot);
void bf_acp__slot_on_timer_timeout(dm_io bf_acp_slot_st *pstSlot, dm_in uint8 u8Kind);

/* 对话轮次执行器内部钩子（bf_api_acp_rpc.c） */
void bf_acp__runners_init(void);
void bf_acp__runners_fini(void);
void bf_acp__runner_bind_slot(dm_io bf_acp_turn_runner_st *pstRun, dm_in uint32 u32SlotID);
bf_acp_turn_runner_st *bf_acp__runner_find_by_slot_checked(dm_in uint32 u32SlotID,
                                                           dm_in uint32 u32SlotGen,
                                                           dm_in int64 i64BotID,
                                                           dm_in int64 i64ActiveTurnID);
void bf_acp__runner_on_slot_phase(dm_in uint32 u32SlotID, dm_in const char *pcPhase);
void bf_acp__runner_on_slot_ready(dm_in uint32 u32SlotID);
void bf_acp__runner_on_slot_failed_checked(dm_in uint32 u32SlotID, dm_in uint32 u32SlotGen,
                                           dm_in int64 i64BotID, dm_in int64 i64ActiveTurnID,
                                           dm_in const char *pcReason);
void bf_acp__runner_on_proc_crashed_checked(dm_in uint32 u32SlotID, dm_in uint32 u32SlotGen,
                                            dm_in int64 i64BotID, dm_in int64 i64ActiveTurnID,
                                            dm_in const char *pcSavedSessID,
                                            dm_in const char *pcReason);
void bf_acp__runner_on_slot_failed(dm_in uint32 u32SlotID, dm_in const char *pcReason);
void bf_acp__runner_on_proc_crashed(dm_in uint32 u32SlotID, dm_in const char *pcSavedSessID,
                                    dm_in const char *pcReason);
void bf_acp__recovery_log_slot_recover(dm_in const bf_acp_turn_runner_st *pstRun,
                                       dm_in uint32 u32SlotID, dm_in bool_t bFailed,
                                       dm_in const char *pcReason);
void bf_acp__runner_on_text_chunk(dm_in const bf_acp_slot_st *pstSlot, dm_in const char *pcText);
void bf_acp__runner_on_thought_chunk(dm_in const bf_acp_slot_st *pstSlot, dm_in const char *pcText);
void bf_acp__runner_on_tool_call(dm_in const bf_acp_slot_st *pstSlot,
                                 dm_in const bf_acp_update_ev_st *pstEv);
void bf_acp__runner_on_turn_done(dm_in const bf_acp_slot_st *pstSlot,
                                 dm_in const bf_acp_update_ev_st *pstEv, dm_in bool_t bIsError,
                                 dm_in const char *pcErrMsg);
void bf_acp__runner_on_cancel_settled(dm_in int64 i64BotID, dm_in int64 i64ConvID);
bool_t bf_acp__is_dead_pipe_rc(dm_in int iRc);
void bf_acp__dispatch_start_runner(dm_in const bf_chat_dispatch_out_st *pstDisp,
                                   dm_in const char *pcOriginDev, dm_in int64 i64OriginTurnID,
                                   dm_in int64 i64OriginConvID, dm_in int64 i64OriginBotID);

/* BF-742: 空窗态并发派发保护、规范 turn_uid 绑定与 DRAINING_FINISH 挂起排空 */
void bf_acp__guard_reset_all(void);
void bf_acp__guard_ensure_turn_uid(dm_io bf_acp_turn_runner_st *pstRun);
void bf_acp__guard_mark_draining(dm_in int64 i64BotID, dm_in int64 i64TurnID,
                                 dm_in const char *pcTurnUID);
bool_t bf_acp__guard_is_draining(dm_in int64 i64BotID);
void bf_acp__guard_clear_and_drain(dm_in int64 i64BotID);
bool_t bf_acp__guard_try_park_draining(dm_in const bf_chat_dispatch_out_st *pstDisp,
                                       dm_in const char *pcOriginDev, dm_in int64 i64OriginTurnID,
                                       dm_in int64 i64OriginConvID, dm_in int64 i64OriginBotID);
void bf_acp__guard_evict_speculative_async(dm_in int64 i64BotID, dm_in const char *pcBotUID,
                                           dm_in int64 i64NewTurnID);
bf_acp_turn_runner_st *bf_acp__guard_find_active_by_bot(dm_in int64 i64BotID,
                                                        dm_in const char *pcBotUID);
void bf_acp__guard_dispatch_reject(dm_in const bf_chat_dispatch_out_st *pstDisp,
                                   dm_in const bf_acp_turn_runner_st *pstBusy,
                                   dm_in const char *pcOriginDev, dm_in int64 i64OriginTurnID,
                                   dm_in int64 i64OriginConvID, dm_in int64 i64OriginBotID,
                                   dm_in const char *pcErrCode, dm_in const char *pcReplyText);
bool_t bf_acp__guard_handle_busy(dm_in const bf_chat_dispatch_out_st *pstDisp,
                                 dm_io bf_acp_turn_runner_st *pstBusy,
                                 dm_in const char *pcOriginDev, dm_in int64 i64OriginTurnID,
                                 dm_in int64 i64OriginConvID, dm_in int64 i64OriginBotID);

/* 运行时 ACP 模型探测、configOptions、vendor mode 映射与跨平台批处理启动（bf_api_acp_probe.c） */
typedef struct bf_acp_spawn_cmd
{
  const char *pcProgram;
  const char *apcArgs[BF_ACP_CMD_ARGS_MAX + 4u];
  uint32 u32ArgCount;
  char acCmdExe[512];
} bf_acp_spawn_cmd_st;

void bf_acp__prepare_spawn_cmd(dm_in const char *pcExe, dm_in const char *const *ppcOrigArgs,
                               dm_in uint32 u32OrigCount, dm_out bf_acp_spawn_cmd_st *pstOut);
const char *bf_acp__map_perm_mode_to_acp(dm_in const char *pcVendor, dm_in const char *pcPermMode);
const char *bf_acp__map_perm_mode_from_acp(dm_in const char *pcVendor, dm_in const char *pcAcpMode);
bool_t bf_acp__ingest_session_models(dm_in const char *pcVendor,
                                     dm_in const dm_json_val_t *pstRoot);
void bf_acp__apply_slot_config(dm_io bf_acp_slot_st *pstSlot, dm_in const dm_json_val_t *pstRoot);
int bf_acp__send_session_set_model(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcModelID);
int bf_acp__send_session_set_config_option(dm_io bf_acp_slot_st *pstSlot,
                                           dm_in const char *pcConfigID, dm_in const char *pcValue);
int bf_acp__send_session_set_mode(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcModeID);
void bf_acp__handle_agent_request(dm_io bf_acp_slot_st *pstSlot, dm_in const dm_json_val_t *pstRoot,
                                  dm_in int64 i64ReqID, dm_in const char *pcStrID,
                                  dm_in const char *pcMethod);
void bf_acp__model_probes_fini(void);
bool_t bf_acp__is_excluded_gemini_api(dm_in const char *pcBinOrPath);

/* 附件去重解析/序列化、Base64 编码、file:// URI 与多模态块组装（bf_api_acp_attach.c） */
int bf_acp__base64_encode_buf(dm_in const uint8 *pu8In, dm_in size_t uInLen, dm_out char **ppcOut);
int bf_acp__append_attachment_blocks(dm_in const bf_acp_slot_st *pstSlot,
                                     dm_in const bf_acp_attach_item_st *pastAtts,
                                     dm_in uint32 u32AttCount, dm_in bool_t bNeedLeadingComma,
                                     dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                     dm_out uint32 *pu32ImgSent, dm_out uint32 *pu32LinkSent);
uint32 bf_acp__parse_dedup_attachments(dm_in const char *pcJson,
                                       dm_out bf_acp_attach_item_st *pastOut, dm_in uint32 u32Cap);
char *bf_acp__serialize_att_items(dm_in const bf_acp_attach_item_st *pastAtts, dm_in uint32 u32Cnt);
bool_t bf_acp__extract_parent_dir(dm_in const char *pcPath, dm_out char *pcDirOut,
                                  dm_in size_t uCap);

/* 实时遥测打点与流式/轮末指标贯通（bf_api_acp_telemetry.c） */
void bf_acp__telemetry_on_prompt_start(dm_io bf_acp_slot_st *pstSlot);
bool_t bf_acp__telemetry_ingest_thought(dm_io bf_acp_slot_st *pstSlot, dm_io char *pcChunkInOut,
                                        dm_in size_t uCap);
void bf_acp__telemetry_stop_thinking(dm_io bf_acp_slot_st *pstSlot);
void bf_acp__telemetry_free_thought(dm_io bf_acp_slot_st *pstSlot);
void bf_acp__telemetry_on_stream_chunk(dm_io bf_acp_slot_st *pstSlot,
                                       dm_io bf_acp_update_ev_st *pstEv, dm_in const char *pcText,
                                       dm_in bool_t bIsThought);
void bf_acp__telemetry_on_tool_call(dm_io bf_acp_slot_st *pstSlot,
                                    dm_io bf_acp_update_ev_st *pstEv);
void bf_acp__telemetry_on_usage_update(dm_io bf_acp_slot_st *pstSlot,
                                       dm_io bf_acp_update_ev_st *pstEv,
                                       dm_in bool_t bExplicitZeroWin);
void bf_acp__telemetry_on_turn_done(dm_io bf_acp_slot_st *pstSlot,
                                    dm_io bf_acp_update_ev_st *pstEv);
void bf_acp__telemetry_on_compaction_done(dm_io bf_acp_slot_st *pstSlot,
                                          dm_in uint64 u64AfterTokens);
void bf_acp__telemetry_on_handshake_usage(dm_io bf_acp_slot_st *pstSlot,
                                          dm_in const dm_json_val_t *pstRoot);
void bf_acp__parse_usage_update(dm_io bf_acp_slot_st *pstSlot, dm_in const dm_json_val_t *pstRoot,
                                dm_io bf_acp_update_ev_st *pstOut);
void bf_acp__runner_on_usage_metric(dm_in const bf_acp_slot_st *pstSlot,
                                    dm_in const bf_acp_update_ev_st *pstEv);
bool_t bf_acp__runner_get_remote_origin(dm_in uint32 u32SlotID, dm_out char *pcOriginDev,
                                        dm_in size_t uDevCap, dm_out int64 *pi64TurnID,
                                        dm_out int64 *pi64ConvID, dm_out int64 *pi64BotID);
void bf_acp__telemetry_emit_chunk_push(dm_in const bf_acp_slot_st *pstSlot,
                                       dm_in const bf_acp_update_ev_st *pstEv,
                                       dm_in bool_t bIsThought);
void bf_acp__telemetry_emit_turn_metric(dm_in const bf_acp_slot_st *pstSlot,
                                        dm_in const bf_acp_update_ev_st *pstEv,
                                        dm_in bool_t bExplicitZeroWin);
void bf_acp__telemetry_format_usage_json(dm_in const bf_acp_slot_st *pstSlot,
                                         dm_in const bf_acp_update_ev_st *pstEv, dm_out char *pcOut,
                                         dm_in size_t uCap);

/* BF-689: Codex 多调用累计计费与窗口快照分离（bf_api_acp_billing.c） */
void bf_acp__billing_reset_thread(dm_io bf_acp_slot_st *pstSlot);
void bf_acp__billing_on_turn_start(dm_io bf_acp_slot_st *pstSlot);
void bf_acp__billing_ingest_total(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcThreadID,
                                  dm_in const bf_acp_billing_counters_st *pstCurTotal);
bool_t bf_acp__billing_resolve_turn(dm_in const bf_acp_slot_st *pstSlot,
                                    dm_out bf_acp_billing_counters_st *pstOut);
void bf_acp__billing_apply_to_usage_rec(dm_in const bf_acp_slot_st *pstSlot,
                                        dm_io bf_usage_turn_in_st *pstRec);
void bf_acp__billing_apply_to_turn_ev(dm_in const bf_acp_slot_st *pstSlot,
                                      dm_io bf_acp_update_ev_st *pstEv);
void bf_acp__billing_append_summary_json(dm_in const bf_acp_slot_st *pstSlot,
                                         dm_in uint64 u64UsedTokens, dm_in uint64 u64ContextWindow,
                                         dm_in uint64 u64BillIn, dm_in uint64 u64BillOut,
                                         dm_in uint64 u64BillCacheRead,
                                         dm_in uint64 u64BillCacheCreate, dm_io char *pcOut,
                                         dm_in size_t uCap);
int64 bf_acp__runner_active_turn_for_bot(dm_in int64 i64BotID);

void bf_acp__fill_ev_slot_ctx(dm_in const bf_acp_slot_st *pstSlot,
                              dm_out bf_acp_update_ev_st *pstOut);
void bf_acp__dispatch_update_to_biz(dm_io bf_acp_slot_st *pstSlot,
                                    dm_in const bf_acp_update_ev_st *pstEv);
void bf_acp__handle_prompt_resp(dm_io bf_acp_slot_st *pstSlot, dm_in const dm_json_val_t *pstRoot,
                                dm_in bool_t bHasErr, dm_in const char *pcErrMsg,
                                dm_io bf_acp_update_ev_st *pstOut);
void bf_acp__handle_prompt_resp_id(dm_io bf_acp_slot_st *pstSlot, dm_in uint64 u64ID,
                                   dm_in const dm_json_val_t *pstRoot, dm_in bool_t bHasErr,
                                   dm_in const char *pcErrMsg, dm_io bf_acp_update_ev_st *pstOut);
int bf_acp__build_prompt_text_block(dm_io bf_acp_slot_st *pstSlotOpt,
                                    dm_in const bf_acp_prompt_req_st *pstReq, dm_in int64 i64BotID,
                                    dm_in int64 i64ConvID, dm_io char **ppcBuf, dm_io size_t *puLen,
                                    dm_io size_t *puCap, dm_out bool_t *pbHasText);
int bf_acp__append_prompt_audios(dm_in const bf_acp_slot_st *pstSlot,
                                 dm_in const bf_acp_prompt_req_st *pstReq,
                                 dm_in bool_t bHasTextBlock, dm_io char **ppcBuf,
                                 dm_io size_t *puLen, dm_io size_t *puCap,
                                 dm_out bf_acp_prompt_res_st *pstRes);
void bf_acp__rstream_stop_timer(dm_io bf_acp_turn_runner_st *pstRun);
void bf_acp__rstream_flush(dm_io bf_acp_turn_runner_st *pstRun);
void bf_acp__rstream_append(dm_io bf_acp_turn_runner_st *pstRun, dm_in uint8 u8Kind,
                            dm_in const char *pcText);

/* BF-475 / BF-622: 轮中插队、FIFO 路由队、回执降级与跨窗抢话（bf_api_acp_steer.c） */
bool_t bf_acp__slot_push_prompt_route(dm_io bf_acp_slot_st *pstSlot, dm_in uint64 u64ID,
                                      dm_in int64 i64ConvID, dm_in int64 i64TurnID,
                                      dm_in int64 i64MsgID, dm_in int64 i64ConvSeq);
void bf_acp__slot_bind_route_msg(dm_io bf_acp_slot_st *pstSlot, dm_in int64 i64TurnID,
                                 dm_in int64 i64MsgID, dm_in int64 i64ConvSeq);
void bf_acp__slot_clear_route_msg(dm_io bf_acp_slot_st *pstSlot, dm_in int64 i64TurnID);
void bf_acp__steer_start_initial_precreate(dm_io bf_acp_turn_runner_st *pstRun,
                                           dm_in int64 i64ReplyToMsgID);
void bf_acp__steer_precreate_next_seg(dm_io bf_acp_turn_runner_st *pstRun);
void bf_acp__steer_maybe_split_before_thought(dm_io bf_acp_slot_st *pstSlot,
                                              dm_io bf_acp_update_ev_st *pstOut);
bool_t bf_acp__slot_has_prompt_req(dm_in const bf_acp_slot_st *pstSlot, dm_in uint64 u64ID);
bool_t bf_acp__slot_remove_prompt_req(dm_io bf_acp_slot_st *pstSlot, dm_in uint64 u64ID);
uint32 bf_acp__slot_reap_stale_prompt_reqs_before(dm_io bf_acp_slot_st *pstSlot, dm_in uint64 u64ID,
                                                  dm_in uint64 u64NowMonoMs);
void bf_acp__slot_clear_prompt_reqs(dm_io bf_acp_slot_st *pstSlot);
void bf_acp__merge_handoff_usage(dm_io bf_acp_slot_st *pstSlot, dm_io bf_acp_update_ev_st *pstOut,
                                 dm_in bool_t bIsHandoff);
void bf_acp__handle_steer_resp(dm_io bf_acp_slot_st *pstSlot, dm_in const dm_json_val_t *pstRoot,
                               dm_in bool_t bHasErr, dm_in const char *pcErrMsg,
                               dm_io bf_acp_update_ev_st *pstOut);
void bf_acp__codex_flush_pending_steer(dm_io bf_acp_slot_st *pstSlot);
void bf_acp__flush_segment_on_prompt_done(dm_io bf_acp_slot_st *pstSlot);
void bf_acp__handle_codex_approval_req(dm_io bf_acp_slot_st *pstSlot,
                                       dm_in const dm_json_val_t *pstRoot, dm_in int64 i64ReqID,
                                       dm_in const char *pcStrID, dm_in const char *pcMethod);

/* BF-622 F-1a: 跨窗抢话中断栅栏与人类轮后自动续跑（bf_api_acp_preempt.c） */
void bf_acp__steer_reset_all(void);
bool_t bf_acp__has_pending_human_preempt(dm_in int64 i64BotID);
bool_t bf_acp__steer_on_cancel_settled(dm_in int64 i64BotID, dm_in int64 i64ConvID);
void bf_acp__preempt_on_remote_cancel_ack(dm_in int64 i64BotID, dm_in int iRc);
void bf_acp__preempt_mark_pending(dm_io bf_acp_slot_st *pstSlot,
                                  dm_in const bf_acp_turn_runner_st *pstRun);
void bf_acp__preempt_maybe_resume_after_human(dm_in int64 i64BotID, dm_in int64 i64FinishedConvID,
                                              dm_in const char *pcFinishedStatus);

/* Codex 原生 app-server JSON-RPC v2 适配器（bf_api_acp_codex.c） */
bool_t bf_acp__is_codex_vendor(dm_in const char *pcVendor);
bool_t bf_acp__codex_is_approval_method(dm_in const char *pcMethod);
int bf_acp__codex_send_initialize(dm_io bf_acp_proc_st *pstProc);
void bf_acp__codex_send_initialized(dm_io bf_acp_proc_st *pstProc);
int bf_acp__codex_send_thread_start(dm_io bf_acp_slot_st *pstSlot);
int bf_acp__codex_send_thread_resume(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcThreadID);
int bf_acp__codex_send_thread_unsubscribe(dm_io bf_acp_proc_st *pstProc,
                                          dm_in const char *pcThreadID);
int bf_acp__codex_append_input_images(dm_in const bf_acp_attach_item_st *pastAtts,
                                      dm_in uint32 u32AttCount, dm_in bool_t bNeedLeadingComma,
                                      dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                      dm_out uint32 *pu32ImgSent);
int bf_acp__codex_append_turn_tail(dm_in const bf_acp_slot_st *pstSlot, dm_io char **ppcBuf,
                                   dm_io size_t *puLen, dm_io size_t *puCap);
int bf_acp__codex_send_turn_interrupt(dm_io bf_acp_slot_st *pstSlot);
void bf_acp__codex_handle_turn_start_resp(dm_io bf_acp_slot_st *pstSlot,
                                          dm_in const dm_json_val_t *pstRoot, dm_in bool_t bHasErr,
                                          dm_in const char *pcErrMsg,
                                          dm_io bf_acp_update_ev_st *pstOut);
bool_t bf_acp__codex_ingest_model_list(dm_in const dm_json_val_t *pstRoot);
bool_t bf_acp__codex_handle_notification(dm_io bf_acp_slot_st *pstSlot,
                                         dm_in const dm_json_val_t *pstRoot,
                                         dm_in const char *pcMethod,
                                         dm_out bf_acp_update_ev_st *pstOut);

/* BF-533/BF-532: 真实压缩水位探针（bf_api_acp_agy_probe.c）与 45s
 * 静默退场/持久化前导（bf_api_acp_handoff_retire.c） */
typedef enum bf_acp_retire_role
{
  BF_ACP_RETIRE_ROLE_GENERIC = 0,
  BF_ACP_RETIRE_ROLE_MANAGER = 1,
  BF_ACP_RETIRE_ROLE_ARCHITECT = 2,
  BF_ACP_RETIRE_ROLE_DEV = 3,
  BF_ACP_RETIRE_ROLE_QC = 4,
  BF_ACP_RETIRE_ROLE_QA = 5
} bf_acp_retire_role_et;

uint32 bf_acp_probe_agy_compacts(dm_in const char *pcVendor, dm_in const char *pcNativeSessID);
void bf_acp_probe_slot_compacts(dm_io bf_acp_slot_st *pstSlot);
uint64 bf_acp__mode_b_token_threshold(dm_in uint64 u64ContextWindow);
bf_acp_retire_role_et bf_acp__retire_classify_role(dm_in const bf_acp_slot_st *pstSlot);
const char *bf_acp__retire_pick_prompt(dm_in bf_acp_retire_role_et eRole);
typedef int (*bf_acp_manual_retire_hook_fn)(dm_in const bf_chat_handoff_trigger_in_st *pstIn,
                                            dm_in bf_chat_handoff_trigger_cb pfDone,
                                            dm_io void *pvUser);
void bf_chat_handoff_set_manual_retire_hook(dm_in bf_acp_manual_retire_hook_fn pfFn);
bool_t bf_acp_handoff_try_retire_or_fallback(dm_io bf_acp_slot_st *pstSlot,
                                             dm_in const char *pcReason, dm_in uint32 u32TimeoutMs);
int bf_acp_handoff_try_manual_retire_slot(dm_io bf_acp_slot_st *pstSlot,
                                          dm_in const bf_chat_handoff_trigger_in_st *pstIn,
                                          dm_in uint32 u32TimeoutMs,
                                          dm_in bf_chat_handoff_trigger_cb pfDone,
                                          dm_io void *pvUser);
int bf_acp_handoff_manual_retire(dm_in const bf_chat_handoff_trigger_in_st *pstIn,
                                 dm_in bf_chat_handoff_trigger_cb pfDone, dm_io void *pvUser);
void bf_acp_handoff_on_retire_chunk(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcText);
void bf_acp_handoff_on_retire_done(dm_io bf_acp_slot_st *pstSlot, dm_in bool_t bIsError);
bool_t bf_acp_bot_is_retiring(dm_in int64 i64BotID);
uint32 bf_acp_list_retiring_bots(dm_out int64 *pai64Out, dm_in uint32 u32Cap);
void bf_acp_handoff_on_runner_start(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                    dm_in const char *pcConvKind);
void bf_acp_handoff_slot_cleanup(dm_io bf_acp_slot_st *pstSlot);
int bf_acp_handoff_prefetch_for_runner(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                       dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser);
int bf_acp_handoff_take_preamble(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_out char *pcOut,
                                 dm_in size_t uCap, dm_out size_t *puOutLen);
void bf_acp_handoff_on_prompt_result(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in int iRc);
void bf_acp_handoff_invalidate_cached_pre(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                          dm_io void *pvUser);
void bf_acp_handoff_reset_all(void);
void bf_acp__presence_set(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in int64 i64TurnID,
                          dm_in const char *pcDevID, dm_in uint32 u32TargetState);
void bf_acp__presence_set_error(dm_in int64 i64BotID, dm_in const char *pcErrMsg);
void bf_acp__emit_terminal_ev(dm_in int64 i64ConvID, dm_in int64 i64BotID, dm_in int64 i64TurnID,
                              dm_in int64 i64MsgID, dm_in int64 i64ConvSeq,
                              dm_in const char *pcKind, dm_in int64 i64ElapsedMs,
                              dm_in const char *pcErrCode, dm_in const char *pcErrMsg);
void bf_acp__runner_cancel_by_conv(dm_in int64 i64BotID, dm_in int64 i64ConvID);
int bf_acp__cancel_turn_by_id_ex(dm_in int64 i64TurnID, dm_in int64 i64BotID,
                                 dm_in bool_t bIsPreempt, dm_in bool_t bResumeOldConv);
bool_t bf_acp__runner_has_active_for_conv(dm_in int64 i64BotID, dm_in int64 i64ConvID);
void bf_acp__complete_turn_done_ok(dm_io bf_acp_slot_st *pstSlot, dm_io bf_acp_update_ev_st *pstEv,
                                   dm_in const char *pcStopReason);
void bf_acp__runner_clear(dm_io bf_acp_turn_runner_st *pstRun);
void bf_acp__runner_prepare_session(dm_io bf_acp_turn_runner_st *pstRun);
bf_acp_turn_runner_st *bf_acp__runner_find_by_slot(dm_in uint32 u32SlotID);
bf_acp_turn_runner_st *bf_acp__runner_alloc_implicit_async(dm_io bf_acp_slot_st *pstSlot);
void bf_acp__runner_finish_ex(dm_io bf_acp_turn_runner_st *pstRun, dm_in bool_t bIsError,
                              dm_in bool_t bIsCancelled, dm_in const char *pcErrMsg,
                              dm_in const char *pcUsageJson);
void bf_acp__runner_finish(dm_io bf_acp_turn_runner_st *pstRun, dm_in bool_t bIsError,
                           dm_in const char *pcErrMsg, dm_in const char *pcUsageJson);
void bf_acp__runner_finish_silent_compact(dm_io bf_acp_turn_runner_st *pstRun);
bool_t bf_acp__proc_handle_is_alive(dm_in bf_proc_h hProc);
void bf_acp__proc_teardown_and_notify(dm_io bf_acp_proc_st *pstProc, dm_in int iExitCode,
                                      dm_in int iSig, dm_in bool_t bAllowCrashRecover,
                                      dm_in uint32 u32SkipRunnerSlotID, dm_in const char *pcReason);
void bf_acp__proc_on_write_result(dm_io bf_acp_proc_st *pstProc, dm_in int iRc);
bool_t bf_acp__probe_resolve_path(dm_in const char *pcVendor, dm_in const char *pcSessID,
                                  dm_out char *pcPath, dm_in size_t uCap);
void bf_acp__runner_emit_phase(dm_io bf_acp_turn_runner_st *pstRun, dm_in const char *pcPhase);
void bf_acp__runner_emit_phase_labeled(dm_io bf_acp_turn_runner_st *pstRun,
                                       dm_in const char *pcPhase, dm_in const char *pcLabel);
char *bf_acp__runner_build_reply_text(dm_in const bf_acp_turn_runner_st *pstRun,
                                      dm_in bool_t bIsError, dm_in bool_t bIsCancelled,
                                      dm_in const char *pcErrMsg, dm_in const char *pcOrigin,
                                      dm_out char acErrCode[64]);
bool_t bf_acp__probe_transcript_progress(dm_in const bf_acp_slot_st *pstSlot,
                                         dm_io uint64 *pu64SizeIo, dm_io int64 *pi64MtimeIo);
bool_t bf_acp__runner_is_making_progress(dm_io bf_acp_turn_runner_st *pstRun,
                                         dm_in uint64 u64NowMonoMs, dm_out char *pcHintOut,
                                         dm_in size_t uHintCap);
uint8 bf_acp__runner_tick_liveness(dm_io bf_acp_turn_runner_st *pstRun, dm_in uint64 u64NowMonoMs);

/* BF-548 + BF-552 + BF-549 物理双通道统一上下文拼装与多 Bot 防绕开（bf_api_acp_guard.c） */
bool_t bf_acp__guard_has_native_sys_channel(dm_in const char *pcVendor);
void bf_acp__guard_resolve_launch(dm_in const char *pcVendor, dm_in bool_t bRestrictSubagents,
                                  dm_in const char *pcExtraFlagsIn, dm_out char *pcExtraOut,
                                  dm_in size_t uExtraCap, dm_out char *pcEnvEntryOut,
                                  dm_in size_t uEnvCap);
int bf_acp__guard_append_session_meta(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                      dm_io bf_acp_slot_st *pstSlot);
int bf_acp__guard_append_codex_dev_instructions(dm_io char **ppcBuf, dm_io size_t *puLen,
                                                dm_io size_t *puCap, dm_io bf_acp_slot_st *pstSlot);
bool_t bf_acp__guard_is_blocked_subagent_tool(dm_in const char *pcToolName);
void bf_acp__guard_send_perm_reject(dm_io bf_acp_slot_st *pstSlot, dm_in int64 i64ReqID,
                                    dm_in const char *pcStrID, dm_in const char *pcRejectOpt,
                                    dm_in const char *pcToolName);
void bf_acp__guard_on_session_loaded(dm_io bf_acp_slot_st *pstSlot);
int bf_acp__guard_build_prompt_zones(dm_io bf_acp_slot_st *pstSlot,
                                     dm_in const bf_acp_prompt_req_st *pstReq, dm_in int64 i64BotID,
                                     dm_in int64 i64ConvID, dm_io char **ppcFullText,
                                     dm_io size_t *puFullLen, dm_io size_t *puFullCap);

/* BF-578: MCP 白名单 Profile 派生与双层隔离（bf_api_acp_mcp_profile.c） */
void bf_acp__mcp_profile_reset_cache(void);
void bf_acp__mcp_profile_cache_set(dm_in int64 i64ProjID, dm_in const char *pcProjUID,
                                   dm_in const char *pcProfile);
void bf_acp__mcp_profile_prefetch_proj(dm_in int64 i64ProjID, dm_in const char *pcProjUID);
void bf_acp__mcp_profile_resolve(dm_in int64 i64ProjID, dm_in const char *pcRolePrompt,
                                 dm_in const char *pcExplicitOpt, dm_out char *pcOut,
                                 dm_in size_t uCap);
bool_t bf_acp__mcp_profile_allows_asset(dm_in const bf_acp_slot_st *pstSlot,
                                        dm_in const bf_acct_asset_item_st *pstAsset,
                                        dm_in const char *pcMcpName);
uint32 bf_acp__mcp_profile_append_launch_args(dm_in const char *pcVendor,
                                              dm_in const char *pcProfile,
                                              dm_in const char *pcDataDirOpt,
                                              dm_io char aacArgs[BF_ACP_CMD_ARGS_MAX][256],
                                              dm_in uint32 u32CurCnt);
int bf_acp__mcp_profile_append_codex_thread_disables(dm_io char **ppcBuf, dm_io size_t *puLen,
                                                     dm_io size_t *puCap,
                                                     dm_in const bf_acp_slot_st *pstSlot,
                                                     dm_io uint32 *pu32Emitted);

/* BF-623 S-1 & BF-594: 优雅退出冲刷、预建 msg_id 周期 Checkpoint 与远端流缓存
 * （bf_api_acp_stream_persist.c） */
void bf_acp__runners_flush_for_shutdown(void);
void bf_acp__stream_persist_reset_runner(dm_io bf_acp_turn_runner_st *pstRun);
void bf_acp__stream_persist_mark_dirty(dm_io bf_acp_turn_runner_st *pstRun,
                                       dm_in const bf_acp_slot_st *pstSlotOpt);
bool_t bf_acp__stream_persist_tick_runner(dm_io bf_acp_turn_runner_st *pstRun,
                                          dm_in uint64 u64NowMonoMs);
void bf_acp__rstream_cache_reset_all(void);
void bf_acp__rstream_cache_flush_for_steer(dm_in int64 i64ConvID, dm_in int64 i64BotID);
void bf_acp__steer_ensure_lazy_seg_precreate(dm_io bf_acp_turn_runner_st *pstRun);
void *bf_acp__steer_begin_pre_steer_text_flush(dm_io bf_acp_turn_runner_st *pstRun,
                                               dm_in int64 i64InitialMsgID);
void bf_acp__steer_abort_pre_steer_text_flush(dm_io bf_acp_turn_runner_st *pstRun,
                                              dm_io void *pvCtx);
void bf_acp__on_pre_steer_text_flush_done(dm_in int iRc, dm_in int64 i64MsgID,
                                          dm_in const char *pcUid, dm_io void *pvUser);
bool_t bf_acp__steer_try_absorb_tail_chunk(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcText);
bool_t bf_acp__steer_disarm_tail_absorb(dm_io bf_acp_slot_st *pstSlot);
void bf_acp__steer_flush_and_clear_tail(dm_io bf_acp_turn_runner_st *pstRun);

/* ANOM-15 异步唤醒单轨捕获（bf_api_acp_async_wake.c） */
void bf_acp__async_on_tool_observe(dm_io bf_acp_slot_st *pstSlot, dm_in int64 i64OriginConvID,
                                   dm_in const char *pcToolName);
bool_t bf_acp__async_try_seal_opening_segment(dm_io bf_acp_turn_runner_st *pstRun,
                                              dm_io bf_acp_slot_st *pstSlot,
                                              dm_in uint64 u64NowMonoMs);
bool_t bf_acp__async_on_unsolicited_ev(dm_io bf_acp_slot_st *pstSlot,
                                       dm_in const bf_acp_update_ev_st *pstEv);
void bf_acp__async_on_turn_opened(dm_in int iRc, dm_in const bf_chat_async_turn_open_out_st *pstOut,
                                  dm_io void *pvUser);
bool_t bf_acp__async_try_consume_held_resp(dm_io bf_acp_slot_st *pstSlot, dm_in uint64 u64RespID,
                                           dm_in bool_t bHasErr, dm_in const char *pcStopReason);
void bf_acp__async_seal_active(dm_io bf_acp_slot_st *pstSlot, dm_in bool_t bDisarmSlot,
                               dm_in const char *pcReason);
bool_t bf_acp__async_tick_slot(dm_io bf_acp_slot_st *pstSlot, dm_in uint64 u64NowMonoMs);
void bf_acp__async_reset_slot(dm_io bf_acp_slot_st *pstSlot);
void bf_acp__async_fence_bot_other_slots(dm_in int64 i64BotID, dm_in uint32 u32KeepSlotID,
                                         dm_in const char *pcReason);

/* BF-620: 静默看门狗与配额/限流/鉴权快败分类（bf_api_acp_watchdog.c） */
typedef struct bf_acp_fatal_err
{
  bool_t bFatal;
  bool_t bMarkCooldown;
  /* QUOTA_EXHAUSTED | RATE_LIMIT_HARD | AUTH_REQUIRED | TURN_SILENCE_TIMEOUT */
  char acErrCode[32];
  uint32 u32CooldownSec; /* 严格有限，受 [min, max_ttl_sec] 钳制 */
  int64 i64ResetAtUtcMs; /* >0 表示解析到厂商显式重置 UTC 时间戳 */
  char acTtlSource[16];  /* "reset_at" | "retry_after" | "default_ttl" */
} bf_acp_fatal_err_st;

const char *bf_acp__classify_err_code(dm_in const char *pcErrMsg);
bool_t bf_acp__watchdog_classify_fatal(dm_in const char *pcErrMsg, dm_in int64 i64NowUtcMs,
                                       dm_out bf_acp_fatal_err_st *pstOut);
bool_t bf_acp__watchdog_tick_runner(dm_io bf_acp_turn_runner_st *pstRun, dm_in uint64 u64NowMonoMs);
void bf_acp__watchdog_tick_shared_procs(dm_in uint64 u64NowMonoMs);
void bf_acp__watchdog_emit_remote_finish(dm_in const char *pcOriginDev, dm_in int64 i64OriginTurnID,
                                         dm_in int64 i64OriginConvID, dm_in int64 i64OriginBotID,
                                         dm_in const char *pcExecDev, dm_in const char *pcVendor,
                                         dm_in const char *pcStatus, dm_in const char *pcReply,
                                         dm_in const char *pcThinking, dm_in int64 i64ThinkingMs,
                                         dm_in const char *pcUsageJson,
                                         dm_in const char *pcErrMsgOpt);
void bf_acp__watchdog_on_turn_finished(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                       dm_in int64 i64TurnID, dm_in const char *pcExecDev,
                                       dm_in const char *pcVendor, dm_in bool_t bIsError,
                                       dm_in bool_t bIsCancelled, dm_in const char *pcErrMsgOpt);
void bf_acp__watchdog_on_slot_notice(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcCode,
                                     dm_in const char *pcText);
void bf_acp__watchdog_on_proc_non_json(dm_io bf_acp_proc_st *pstProc, dm_in const char *pcLine);

/* ANOM-12: 底层 Harness 0 活跃轮次空闲期静默自动更新器（bf_api_acp_updater.c） */
typedef void (*bf_acp_updater_settled_cb)(dm_in const char *pcVendor);
typedef int (*bf_acp_updater_spawn_hook_fn)(dm_in const char *pcVendor, dm_in const char *pcExe,
                                            dm_in const char *const *ppcArgs,
                                            dm_in uint32 u32ArgCnt, dm_out int *piExitCodeOut,
                                            dm_out char *pcTailOut, dm_in size_t uTailCap,
                                            dm_io void *pvUser);

typedef struct bf_acp_updater_test_opt
{
  bool_t bEnabled;
  uint64 u64IdleGraceMs;        /* 0=默认 300000ms (5m) */
  uint32 u32SuccessIntervalSec; /* 0=默认 86400s (24h) */
  uint32 u32Backoff1Sec;        /* 0=默认 3600s (1h) */
  uint32 u32Backoff2Sec;        /* 0=默认 21600s (6h) */
  uint32 u32BackoffMaxSec;      /* 0=默认 86400s (24h) */
  const char *pcStatePathOpt;   /* 可选状态文件覆写路径 */
  bf_acp_updater_spawn_hook_fn pfSpawnHook;
  void *pvUser;
} bf_acp_updater_test_opt_st;

void bf_acp__updater_init(void);
void bf_acp__updater_fini(void);
bool_t bf_acp__updater_is_vendor_busy(dm_in const char *pcVendor);
void bf_acp__updater_set_on_settled(dm_in bf_acp_updater_settled_cb pfCb);
void bf_acp__updater_set_test_hooks(dm_in const bf_acp_updater_test_opt_st *pstOpt);
uint32 bf_acp__updater_tick_now(dm_in uint64 u64NowMonoMs, dm_in int64 i64NowUtcMs);
void bf_acp__runner_on_updater_settled(dm_in const char *pcVendor);

#endif /* BF_API_ACP_PRIV_H */
