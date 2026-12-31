/**
 ******************************************************************************
 * @file    bf_biz_cluster.h
 * @brief   B5 跨设备集群、选主切主（BF-187）、按 Bot 切换唯一主运行电脑（6427）
 *          与纳管电脑 4 道安全关（6417/6428/6429）公开契约。
 ******************************************************************************
 */
#ifndef BF_BIZ_CLUSTER_H
#define BF_BIZ_CLUSTER_H

#include <dm/db.h>
#include <dm/errno.h>
#include <dm/type.h>
#include "svc/sync/bf_wire_gen.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* ========================================================================== */
/* B5 专属错误码（与 schema/rpc_api.json 正本数值一致，不引入 L4 api 头）      */
/* ========================================================================== */
#ifndef BF_SEC_E_BAD_TOKEN
#define BF_SEC_E_BAD_TOKEN (-202001)
#endif
#ifndef BF_SEC_E_SENSITIVE_REQUIRED
#define BF_SEC_E_SENSITIVE_REQUIRED (-202004)
#endif
#ifndef BF_TOOL_E_PATH_ESCAPE
#define BF_TOOL_E_PATH_ESCAPE (-206002)
#endif
#ifndef BF_TOOL_E_TAKEOVER_ACTIVE
#define BF_TOOL_E_TAKEOVER_ACTIVE (-206004)
#endif
#ifndef BF_CLUSTER_E_STALE_EPOCH
#define BF_CLUSTER_E_STALE_EPOCH (-209004)
#endif
#ifndef BF_CLUSTER_E_DEVICE_OFFLINE
#define BF_CLUSTER_E_DEVICE_OFFLINE (-209007)
#endif
#ifndef BF_CLUSTER_E_CAP_UNSUPPORTED
#define BF_CLUSTER_E_CAP_UNSUPPORTED (-209008)
#endif
#ifndef BF_CLUSTER_E_METERED_CAP
#define BF_CLUSTER_E_METERED_CAP (-209009)
#endif
#ifndef BF_CLUSTER_E_REMOTE_EXEC_DENIED
#define BF_CLUSTER_E_REMOTE_EXEC_DENIED (-209010)
#endif
#ifndef BF_CLUSTER_E_REVOKE_PENDING
#define BF_CLUSTER_E_REVOKE_PENDING (-209013)
#endif
#ifndef BF_CLUSTER_E_HARNESS_NOT_ENABLED
#define BF_CLUSTER_E_HARNESS_NOT_ENABLED (-209021)
#endif
#ifndef BF_CLUSTER_E_BOT_BUSY
#define BF_CLUSTER_E_BOT_BUSY (-209022)
#endif
#ifndef BF_CLUSTER_E_NOT_MANAGED
#define BF_CLUSTER_E_NOT_MANAGED (-209023)
#endif
#ifndef BF_CLUSTER_E_VENDOR_COOLDOWN
#define BF_CLUSTER_E_VENDOR_COOLDOWN (-209024)
#endif

/* 角色位图与推送主题常量（与 schema/rpc_api.json 对齐，不引入 L4 头） */
#ifndef BF_CLUSTER_ROLE_UI
#define BF_CLUSTER_ROLE_UI 1u
#define BF_CLUSTER_ROLE_SHELL 2u
#define BF_CLUSTER_ROLE_CLI 4u
#define BF_CLUSTER_ROLE_DIAG 8u
#define BF_CLUSTER_ROLE_PEER 16u
#define BF_CLUSTER_ROLE_MOBILE 32u
#endif

#ifndef BF_CLUSTER_TOPIC_BOT
#define BF_CLUSTER_TOPIC_BOT 2u
#define BF_CLUSTER_TOPIC_DEV 13u
#endif

/* ========================================================================== */
/* B5 核心常量与限额                                                          */
/* ========================================================================== */
#define BF_ROLE_TIER_CONTROL_ONLY 1u /* 手机/平板：永不选主、永不跑 Bot、不可纳管 */
#define BF_ROLE_TIER_DESKTOP 20u     /* 台式工作站/常开电脑（与详设 §2.2 一致） */
#define BF_ROLE_TIER_SERVER 30u      /* 无界面常开服务器 */

#define BF_CLUSTER_WATCHDOG_MS 1000u       /* 休眠/租约看门狗 1 秒巡检 */
#define BF_CLUSTER_SLEEP_JUMP_MS 5000u     /* 正向跳变或单调钟卡顿 >5s 进 LEASE_SUSPECT */
#define BF_CLUSTER_LEASE_UNFREEZE_MS 3000u /* BF-447 休眠 LEASE_SUSPECT 3s 异步探测解冻窗口 */
#define BF_CLUSTER_OFFLINE_MS 45000u       /* >45 秒无心跳判离线 */
#define BF_CLUSTER_BANNER_DELAY_MS 30000u  /* 主设备失联满 30s 推黄条倒计时 */
#define BF_CLUSTER_HANDOVER_TMO_MS 10000u  /* BF-187 移交冻结冲刷超时 10 秒 */
#define BF_CLUSTER_GHOST_PRUNE_MS                                                                  \
  (24LL * 3600LL * 1000LL)                    /* BF-354 离线幽灵节点 24h 自动清理阈值 */
#define BF_CLUSTER_DEFAULT_OUTAGE_S 300u      /* 自动接管默认等待 300 秒 */
#define BF_CLUSTER_MIN_OUTAGE_S 60u           /* 故障接管最小等待 60 秒 */
#define BF_CLUSTER_MAX_OUTAGE_S 1800u         /* 故障接管最大等待 1800 秒 */
#define BF_CLUSTER_QR_TTL_MS (300LL * 1000LL) /* 配对二维码 TTL 300 秒 */

#define BF_CLUSTER_AVATAR_B64_MAX (128u * 1024u)  /* 头像 base64 上限 128 KB */
#define BF_CLUSTER_AVATAR_JSON_MAX (144u * 1024u) /* 头像 JSON 整段上限 144 KB */
#define BF_CLUSTER_AVATAR_PLUSH_MAX (4u * 1024u)  /* 毛绒造型上限 4 KB */

#define BF_MANAGED_SCOPE_READ (1u << 0u)            /* bit0: 读文件 / Git 只读 */
#define BF_MANAGED_SCOPE_WRITE_CMD (1u << 1u)       /* bit1: 写文件 / 跑命令（需 M4 审批） */
#define BF_MANAGED_SCOPE_DESKTOP_BROWSER (1u << 2u) /* bit2: 桌面/浏览器操作（需 M4 + 开关） */
#define BF_MANAGED_SCOPE_ALL                                                                       \
  (BF_MANAGED_SCOPE_READ | BF_MANAGED_SCOPE_WRITE_CMD | BF_MANAGED_SCOPE_DESKTOP_BROWSER)

#define BF_CLUSTER_NODE_MAX 64u
#define BF_CLUSTER_ALLOW_MAX 64u
#define BF_CLUSTER_MANAGED_MAX 256u
#define BF_CLUSTER_SYNC_POLICY_MAX 128u
#define BF_CLUSTER_PENDING_SW_MAX 64u
#define BF_CLUSTER_DEV_ID_CAP 64u
#define BF_CLUSTER_HARNESS_CAP 2048u

/* 白名单撤销状态 */
#define BF_ALLOW_ST_ACTIVE 0
#define BF_ALLOW_ST_REVOKED 1
#define BF_ALLOW_ST_REVOKE_PENDING 2

/* ========================================================================== */
/* 枚举与结构体                                                               */
/* ========================================================================== */

typedef enum bf_cluster_role
{
  BF_CROLE_STANDALONE = 0,
  BF_CROLE_PRIMARY = 1,
  BF_CROLE_LEASE_SUSPECT = 2,
  BF_CROLE_HANDOVER_FREEZING = 3,
  BF_CROLE_FOLLOWER_SYNCED = 4,
  BF_CROLE_PREVOTE = 5,
  BF_CROLE_CANDIDATE = 6
} bf_cluster_role_et;

typedef enum bf_bot_dev_cap
{
  BF_BOT_DEV_CONTROL_ONLY = 0, /* 手机/平板（role_tier=1）：不可选主运行、不可纳管 */
  BF_BOT_DEV_MANAGED_ONLY = 1, /* 蓝灰「无/未启 harness（仅可纳管）」 */
  BF_BOT_DEV_HARNESS_READY = 2 /* 绿标「已启用对应 harness」：可切主运行，也可纳管 */
} bf_bot_dev_cap_et;

typedef enum bf_exec_switch_mode
{
  BF_SWITCH_MODE_REJECT = 0,    /* 默认：运行中拒绝返 BF_CLUSTER_E_BOT_BUSY */
  BF_SWITCH_MODE_WAIT_IDLE = 1, /* 挂起等待当前轮结束自动原子切绑 */
  BF_SWITCH_MODE_STOP_NOW = 2   /* 先触发取消旧槽回调，随后立即切绑 */
} bf_exec_switch_mode_et;

typedef struct bf_cluster_node
{
  char acDeviceID[BF_CLUSTER_DEV_ID_CAP];
  char acName[128];
  char acOs[32];
  char acFormFactor[32]; /* "desktop" | "tablet" | "phone" */
  uint32 u32RoleTier;    /* 1 | 10 | 20 | 30 */
  bool_t bIsMetered;
  bool_t bOnline;
  uint32 u32RttMs;
  char acAddrLan[128];
  char acHarnessesJson[BF_CLUSTER_HARNESS_CAP];
  uint64 u64LastSyncSeq;
  int64 i64LastSeenMs;
  int64 i64UpdatedMs;
} bf_cluster_node_st;

typedef struct bf_cluster_status
{
  bf_cluster_role_et eRole;
  uint64 u64ClusterEpoch;
  uint64 u64VotedEpoch;
  char acVotedFor[BF_CLUSTER_DEV_ID_CAP];
  char acLocalDeviceID[BF_CLUSTER_DEV_ID_CAP];
  char acPrimaryDeviceID[BF_CLUSTER_DEV_ID_CAP];
  char acPolicyMode[32]; /* "auto_priority" | "preferred_primary" | "manual_only" */
  char acPreferredPrimaryID[BF_CLUSTER_DEV_ID_CAP];
  uint32 u32OutageTimeoutSec;
  uint32 u32RelayBwLimitKbps;
  bool_t bAllowDesktopTakeover;
  char acHandoverState[16]; /* "idle" | "freezing" | "pending" */
  char acHandoverTarget[BF_CLUSTER_DEV_ID_CAP];
  bool_t bWriteFrozen;
} bf_cluster_status_st;

typedef struct bf_cluster_policy
{
  char acPolicyMode[32];
  char acPreferredPrimaryID[BF_CLUSTER_DEV_ID_CAP];
  uint32 u32OutageTimeoutSec;
  uint32 u32RelayBwLimitKbps;
} bf_cluster_policy_st;

typedef struct bf_cluster_allow_ent
{
  char acDeviceID[BF_CLUSTER_DEV_ID_CAP];
  char acDeviceName[128];
  uint32 u32RoleTier;
  char acEd25519PubHex[65];
  char acX25519PubHex[65];
  char acSessionTokenHash[65]; /* BF-384: 仅存 SHA-256 哈希，严禁存明文 token */
  int iRevoked;                /* 0=active, 1=revoked, 2=revoke_pending */
  int64 i64EnrolledMs;
  int64 i64UpdatedMs;
} bf_cluster_allow_ent_st;

typedef struct bf_cluster_account
{
  char acAccountName[128];
  char acGroupKeyRef[128];
  bool_t bEnrolled;
  int64 i64EnrolledMs;
  int64 i64UpdatedMs;
  uint32 u32AvatarJsonLen;
} bf_cluster_account_st;

typedef struct bf_cluster_qr
{
  char acQrUri[512];
  char acTokenHex[65];
  int64 i64IssuedMs;
  int64 i64ExpiresMs;
} bf_cluster_qr_st;

typedef struct bf_cluster_remote_ctrl_resp
{
  bool_t bAllowDesktopTakeover;
  uint32 u32ActiveSessions;
  uint32 u32Disconnected;
} bf_cluster_remote_ctrl_resp_st;

typedef struct bf_cluster_handover_resp
{
  bool_t bOk;
  char acState[16]; /* "committed" | "freezing" | "pending" | "forwarded" */
  uint64 u64ClusterEpoch;
} bf_cluster_handover_resp_st;

typedef struct bf_proj_sync_policy
{
  char acProjUID[64];
  bool_t bSyncEnabled;
  int64 i64UpdatedMs;
} bf_proj_sync_policy_st;

/* 跨模块 Bot 信息视图（通过 B2 钩子查询，B5 不直接跨表写 chat_bot） */
typedef struct bf_cluster_bot_info
{
  int64 i64BotID;
  char acVendor[32];
  char acExecDeviceID[BF_CLUSTER_DEV_ID_CAP];
  int64 i64BindEpoch;
  bool_t bTurnRunning;
  uint32 u32QueuedCount;
} bf_cluster_bot_info_st;

/* 6427 bot.exec_device.switch 统一入参/出参 */
typedef struct bf_bot_exec_switch_req
{
  int64 i64BotID;
  char acTargetDeviceID[BF_CLUSTER_DEV_ID_CAP];
  bool_t bHasExpectedBindEpoch;
  int64 i64ExpectedBindEpoch;
  bf_exec_switch_mode_et eMode;
} bf_bot_exec_switch_req_st;

typedef struct bf_bot_exec_switch_resp
{
  bool_t bOk;
  int64 i64BotID;
  char acExecDeviceID[BF_CLUSTER_DEV_ID_CAP];
  int64 i64BindEpoch;
  char acState[16]; /* "committed" | "pending" */
  uint32 u32DispatchedQueued;
} bf_bot_exec_switch_resp_st;

/* 6428 / 6429 按 Bot 纳管电脑清单 */
typedef struct bf_bot_managed_item
{
  char acTargetDeviceID[BF_CLUSTER_DEV_ID_CAP];
  bool_t bEnabled;
  uint32 u32ScopeMask;
} bf_bot_managed_item_st;

typedef struct bf_bot_managed_dev_view
{
  char acDeviceID[BF_CLUSTER_DEV_ID_CAP];
  char acName[128];
  char acOs[32];
  char acFormFactor[32];
  uint32 u32RoleTier;
  bool_t bOnline;
  bool_t bIsMetered;
  uint32 u32RttMs;
  bool_t bCanRunBot;
  bool_t bVendorReady;
  bool_t bIsLocal;
  bool_t bIsPrimary;
  bf_bot_dev_cap_et eBotCap;
  bool_t bIsExecDevice;
  bool_t bManagedEnabled;
  uint32 u32ScopeMask;
} bf_bot_managed_dev_view_st;

/* 6417 dev.tool.exec 4 道安全关入参/出参 */
typedef struct bf_tool_exec_req
{
  int64 i64BotID;
  int64 i64ProjID;
  uint64 u64ClusterEpoch;
  int64 i64BindEpoch;
  char acProjUID[64];
  char acOriginDeviceID[BF_CLUSTER_DEV_ID_CAP];
  char acTargetDeviceID[BF_CLUSTER_DEV_ID_CAP];
  char acOp[32]; /* "file.read"|"file.write"|"cmd.run"|"git.op"|"cua.action" */
  char acTargetPath[1024];
  char acPayloadSha256[65];
  char acNonce[64];
  uint8 au8Sig[64];
  bool_t bHasSig;
} bf_tool_exec_req_st;

typedef struct bf_tool_exec_resp
{
  bool_t bAllowed;
  bool_t bPendingApproval;
  char acTodoID[64];
} bf_tool_exec_resp_st;

/* ========================================================================== */
/* 依赖解耦回调钩子（对接 B1/B2/B4/M3/M4 与测试可控时钟）                      */
/* ========================================================================== */

typedef int (*bf_cluster_bot_get_fn)(dm_in int64 i64BotID, dm_out bf_cluster_bot_info_st *pstOut,
                                     dm_io void *pvUser);
typedef int (*bf_cluster_bot_commit_switch_fn)(dm_in int64 i64BotID,
                                               dm_in const char *pcTargetDevID,
                                               dm_in bool_t bHasExpectedEpoch,
                                               dm_in int64 i64ExpectedEpoch,
                                               dm_out int64 *pi64NewEpoch, dm_io void *pvUser);
typedef void (*bf_cluster_bot_commit_done_fn)(dm_in int iRc, dm_in int64 i64NewEpoch,
                                              dm_io void *pvUser);
typedef int (*bf_cluster_bot_commit_switch_async_fn)(dm_in int64 i64BotID,
                                                     dm_in const char *pcTargetDevID,
                                                     dm_in bool_t bHasExpectedEpoch,
                                                     dm_in int64 i64ExpectedEpoch,
                                                     dm_in bf_cluster_bot_commit_done_fn pfDone,
                                                     dm_io void *pvDoneUser, dm_io void *pvUser);
typedef int (*bf_cluster_bot_mirror_commit_fn)(dm_in int64 i64BotID,
                                               dm_in const char *pcTargetDevID,
                                               dm_in int64 i64BindEpoch,
                                               dm_in bf_cluster_bot_commit_done_fn pfDone,
                                               dm_io void *pvDoneUser, dm_io void *pvUser);
typedef void (*bf_cluster_sync_flush_done_fn)(dm_in int iRc, dm_io void *pvUser);
typedef int (*bf_cluster_sync_flush_all_fn)(dm_in bf_cluster_sync_flush_done_fn pfDone,
                                            dm_io void *pvDoneUser, dm_io void *pvUser);
typedef int (*bf_cluster_bot_wake_queued_fn)(dm_in int64 i64BotID, dm_out uint32 *pu32Dispatched,
                                             dm_io void *pvUser);
typedef int (*bf_cluster_turn_cancel_fn)(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                                         dm_io void *pvUser);
typedef void (*bf_cluster_discard_slot_fn)(dm_in int64 i64BotID, dm_in const char *pcOldDeviceID,
                                           dm_in int64 i64NewBindEpoch, dm_io void *pvUser);
typedef bool_t (*bf_cluster_has_active_turn_fn)(dm_io void *pvUser);
typedef int (*bf_cluster_check_ws_path_fn)(dm_in int64 i64ProjID, dm_in const char *pcProjUID,
                                           dm_in int64 i64BotID, dm_in const char *pcTargetDevID,
                                           dm_in const char *pcTargetPath, dm_io void *pvUser);
typedef bool_t (*bf_cluster_user_active_fn)(dm_io void *pvUser);
typedef uint32 (*bf_cluster_disconnect_rc_fn)(dm_io void *pvUser);
typedef int (*bf_cluster_flush_sync_fn)(dm_in const char *pcTargetDevID, dm_io void *pvUser);
typedef int (*bf_cluster_probe_epoch_fn)(dm_out uint64 *pu64RemoteEpoch,
                                         dm_out char *pcRemotePrimary, dm_in size_t uCap,
                                         dm_io void *pvUser);
typedef int (*bf_cluster_forward_handover_fn)(dm_in const char *pcPrimaryDevID,
                                              dm_in const char *pcTargetDevID,
                                              dm_in bool_t bWaitIdle, dm_io void *pvUser);
typedef void (*bf_cluster_event_cb)(dm_in const char *pcEvent, dm_in const char *pcPayloadJson,
                                    dm_io void *pvUser);
typedef void (*bf_cluster_on_primary_fn)(dm_in uint64 u64Epoch, dm_io void *pvUser);
typedef uint64 (*bf_cluster_mono_ms_fn)(dm_io void *pvUser);
typedef int64 (*bf_cluster_wall_ms_fn)(dm_io void *pvUser);

typedef struct bf_biz_cluster_opt
{
  const char *pcLocalDeviceID;
  const char *pcLocalName;
  const char *pcLocalOs;
  const char *pcLocalFormFactor; /* "desktop" | "tablet" | "phone" */
  uint32 u32LocalRoleTier;       /* 1 | 10 | 20 | 30 */
  const char *pcLocalHarnessesJson;
  bf_cluster_role_et eInitialRole;
  bf_cluster_bot_get_fn pfBotGetInfo;
  bf_cluster_bot_commit_switch_fn pfBotCommitSwitch;
  bf_cluster_bot_commit_switch_async_fn pfBotCommitSwitchAsync;
  bf_cluster_bot_mirror_commit_fn pfBotMirrorCommit;
  bf_cluster_sync_flush_all_fn pfFlushSyncAll;
  bf_cluster_bot_wake_queued_fn pfBotWakeQueued;
  bf_cluster_turn_cancel_fn pfTurnCancel;
  bf_cluster_discard_slot_fn pfDiscardSlot;
  bf_cluster_has_active_turn_fn pfHasAnyActiveTurn;
  bf_cluster_check_ws_path_fn pfCheckWorkspacePath;
  bf_cluster_user_active_fn pfIsLocalUserActive;
  bf_cluster_disconnect_rc_fn pfDisconnectRemoteCtrl;
  bf_cluster_flush_sync_fn pfFlushSync;
  bf_cluster_probe_epoch_fn pfProbeRemoteEpoch;
  bf_cluster_forward_handover_fn pfForwardHandover;
  bf_cluster_event_cb pfOnEvent;
  bf_cluster_on_primary_fn pfOnPrimaryPromoted;
  bf_cluster_mono_ms_fn pfNowMonoMs;
  bf_cluster_wall_ms_fn pfNowWallMs;
  void *pvUser;
} bf_biz_cluster_opt_st;

/* ========================================================================== */
/* 生命周期、6 表迁移与看门狗                                                  */
/* ========================================================================== */

int bf_biz_cluster_init(dm_in const bf_biz_cluster_opt_st *pstOpt);
void bf_biz_cluster_fini(void);

/* 休眠唤醒/时钟跳变、心跳超时、切主 10s 回滚、失联选主看门狗（1s 巡检或单测驱动） */
int bf_cluster_watchdog_tick(dm_in int64 i64NowWallMs, dm_in uint64 u64NowMonoMs);

/* 写入 epoch 围栏检查（旧 epoch 或写冻结态拒返 BF_CLUSTER_E_STALE_EPOCH） */
int bf_cluster_check_write_epoch(dm_in uint64 u64ReqEpoch);

/* ========================================================================== */
/* 设备节点与集群状态/策略/选主/BF-187 平滑切主                                */
/* ========================================================================== */

int bf_cluster_node_upsert(dm_in const bf_cluster_node_st *pstNode);
int bf_cluster_node_heartbeat(dm_in const char *pcDeviceID, dm_in uint32 u32RttMs,
                              dm_in uint64 u64LastSyncSeq);
int bf_cluster_node_mark_offline(dm_in const char *pcDeviceID);
int bf_cluster_node_update(dm_in const char *pcDeviceID, dm_in const char *pcNameOpt,
                           dm_in uint32 u32RoleTierOpt, dm_in int iIsMeteredOpt);
int bf_cluster_node_remove(dm_in const char *pcDeviceID);
int bf_cluster_node_prune_offline(dm_in int64 i64NowWallMs, dm_in int64 i64MaxAgeMs,
                                  dm_out uint32 *pu32RemovedOut);
int bf_cluster_local_harnesses_update(dm_in const char *pcHarnessesJson);
int bf_cluster_node_get(dm_in const char *pcDeviceID, dm_out bf_cluster_node_st *pstOut);
int bf_cluster_node_list(dm_in int64 i64BotIDOpt, dm_out bf_bot_managed_dev_view_st *pastOut,
                         dm_in uint32 u32MaxOut, dm_out uint32 *pu32OutCount);
struct bf_jbuf;
int bf_cluster_node_list_json_append(dm_in int64 i64BotIDOpt, dm_in bool_t bWithEnvelope,
                                     dm_io struct bf_jbuf *pstOut);
int bf_cluster_app_update_check_json(dm_in bool_t bForce, dm_io struct bf_jbuf *pstOut);

int bf_cluster_status_get(dm_out bf_cluster_status_st *pstOut);
int bf_cluster_policy_set(dm_in const bf_cluster_policy_st *pstPolicy);

/* 纯选主硬排序计算（30 > 20 > 10，禁 tier=1；非计费优先；sync_seq 优先；device_id 字典序） */
int bf_cluster_elect_winner(dm_out char *pcWinnerDevID, dm_in size_t uCap);
int bf_cluster_primary_promote(dm_in const char *pcTargetDevID, dm_in bool_t bForce,
                               dm_out uint64 *pu64NewEpoch);
int bf_cluster_primary_promote_at(dm_in const char *pcTargetDevID, dm_in uint64 u64TargetEpoch,
                                  dm_out uint64 *pu64NewEpoch);
int bf_cluster_primary_handover(dm_in const char *pcTargetDevID, dm_in bool_t bWaitIdle,
                                dm_out bf_cluster_handover_resp_st *pstResp);
int bf_cluster_primary_handover_accept(dm_in const char *pcTargetDevID,
                                       dm_in uint64 u64ExpectedEpoch,
                                       dm_out bf_cluster_handover_resp_st *pstResp);
int bf_cluster_handover_ack(dm_in const char *pcTargetDevID, dm_in uint64 u64NewEpoch);
int bf_cluster_on_all_turns_idle(void);

/* ========================================================================== */
/* 账号入组、二维码、头像校验、白名单撤销、远控开关、项目同步策略              */
/* ========================================================================== */

/* 6421 dev.cluster.enroll（强制校验 DM_FRAME_F_SENSITIVE 并全路径擦零 pcReqJson） */
int bf_cluster_enroll_rpc(dm_in uint8 u8FrameFlags, dm_io char *pcReqJson, dm_in size_t uLen,
                          dm_out bf_cluster_qr_st *pstQrOut);
/* 未鉴权便携端凭证交换（仅允许 login 严校验与 join_qr 真 Ed25519 验签+一次性消费） */
int bf_cluster_enroll_verify_client(dm_in uint8 u8FrameFlags, dm_io char *pcReqJson,
                                    dm_in size_t uLen, dm_out char *pcAccountOut,
                                    dm_in size_t uAcctCap, dm_out char *pcPubHexOut,
                                    dm_in size_t uPubCap);
int bf_cluster_get_local_ed25519_pub_hex(dm_out char *pcHexOut, dm_in size_t uCap);
int bf_cluster_account_get(dm_out bf_cluster_account_st *pstOut);
int bf_cluster_account_vault_sync_on_unlock(void);
int bf_cluster_issue_qr(dm_out bf_cluster_qr_st *pstOut);
int bf_cluster_verify_qr(dm_in const char *pcQrUri, dm_in int64 i64NowMs);
int bf_cluster_avatar_set(dm_in const char *pcAvatarJson, dm_in size_t uLen);
const char *bf_cluster_avatar_get(void);

int bf_cluster_allowlist_add(dm_in const bf_cluster_allow_ent_st *pstEnt);
int bf_cluster_allowlist_revoke(dm_in const char *pcDeviceID);
int bf_cluster_allowlist_list(dm_out bf_cluster_allow_ent_st *pastOut, dm_in uint32 u32MaxOut,
                              dm_out uint32 *pu32OutCount);
/* BF-384: 便携端持久化可吊销设备会话令牌（32B CSPRNG，仅存 SHA-256，跨重启/切主免登） */
int bf_cluster_session_token_issue(dm_in const char *pcDeviceIDOpt,
                                   dm_in const char *pcDeviceNameOpt, dm_in uint32 u32RoleTier,
                                   dm_out char *pcTokenOut, dm_in size_t uTokenCap,
                                   dm_out char *pcDevIdOutOpt, dm_in size_t uDevIdCap);
bool_t bf_cluster_session_token_verify(dm_in const char *pcToken);
bool_t bf_cluster_session_token_verify_dev(dm_in const char *pcToken, dm_out char *pcDevIdOutOpt,
                                           dm_in size_t uDevIdCap);
void bf_cluster_mobile_session_set(dm_in const char *pcDeviceID, dm_in bool_t bConnected);
int bf_cluster_session_token_revoke_by_token(dm_in const char *pcToken);

/* 6412 dev.remote_control.policy（MOBILE 调 set 硬拦返 DM_PERM） */
int bf_cluster_remote_control_policy(dm_in uint32 u32CallerRole, dm_in const char *pcAction,
                                     dm_in bool_t bAllowDesktopTakeover,
                                     dm_out bf_cluster_remote_ctrl_resp_st *pstOut);

/* 6430 / 6431 dev.sync.policy_get/set */
int bf_cluster_sync_policy_set(dm_in const char *pcProjUID, dm_in bool_t bSyncEnabled);
int bf_cluster_sync_policy_get(dm_in const char *pcProjUID, dm_out bool_t *pbSyncEnabled);
int bf_cluster_sync_policy_list(dm_out bf_proj_sync_policy_st *pastOut, dm_in uint32 u32MaxOut,
                                dm_out uint32 *pu32OutCount);

/* ========================================================================== */
/* 按 Bot 切换唯一主运行电脑（6427）、纳管清单（6428/6429）与 4 道安全关（6417）*/
/* ========================================================================== */

bool_t bf_cluster_node_has_harness(dm_in const bf_cluster_node_st *pstNode,
                                   dm_in const char *pcVendor);
bf_bot_dev_cap_et bf_cluster_eval_bot_dev_cap(dm_in const bf_cluster_node_st *pstNode,
                                              dm_in const char *pcBotVendor);

/* 6427 bot.exec_device.switch（同步兼容 + 异步原子提交 + F2 wait_idle 唤醒门控） */
typedef void (*bf_cluster_bot_exec_switch_done_cb)(dm_in int iRc,
                                                   dm_in const bf_bot_exec_switch_resp_st *pstResp,
                                                   dm_io void *pvUser);
typedef void (*bf_cluster_bot_idle_done_fn)(dm_in int iRc, dm_in bool_t bSwitchedAndWoke,
                                            dm_io void *pvUser);
int bf_cluster_bot_exec_device_switch(dm_in const bf_bot_exec_switch_req_st *pstReq,
                                      dm_out bf_bot_exec_switch_resp_st *pstResp);
int bf_cluster_bot_exec_device_switch_async(dm_in const bf_bot_exec_switch_req_st *pstReq,
                                            dm_in bf_cluster_bot_exec_switch_done_cb pfDone,
                                            dm_io void *pvUser);
int bf_cluster_on_bot_turn_idle(dm_in int64 i64BotID,
                                dm_out bf_bot_exec_switch_resp_st *pstRespOpt);
int bf_cluster_on_bot_turn_idle_async(dm_in int64 i64BotID, dm_in bool_t bAllowAutoDispatch,
                                      dm_in bf_cluster_bot_idle_done_fn pfDone, dm_io void *pvUser);
int bf_cluster_bot_apply_remote_commit(dm_in int64 i64BotID, dm_in const char *pcExecDeviceID,
                                       dm_in int64 i64BindEpoch,
                                       dm_in bf_cluster_bot_commit_done_fn pfDone,
                                       dm_io void *pvUser);
int bf_cluster_verify_bot_bind_epoch(dm_in int64 i64BotID, dm_in int64 i64FrameBindEpoch);

/* 6428 / 6429 bot.managed_devices.list/set */
int bf_cluster_bot_managed_devices_set(dm_in int64 i64BotID,
                                       dm_in const bf_bot_managed_item_st *pastItems,
                                       dm_in uint32 u32Count, dm_out uint32 *pu32ManagedCount);
int bf_cluster_bot_managed_devices_list(dm_in int64 i64BotID, dm_out char *pcExecDevOut,
                                        dm_in size_t uExecDevCap,
                                        dm_out bf_bot_managed_dev_view_st *pastOut,
                                        dm_in uint32 u32MaxOut, dm_out uint32 *pu32OutCount);

/* 6417 dev.tool.exec 4 道安全关 */
int bf_cluster_dev_tool_exec(dm_in const bf_tool_exec_req_st *pstReq,
                             dm_out bf_tool_exec_resp_st *pstResp);

/* 局域网 dm_udp 信标自动发现（10s 低频心跳 + 事件驱动收包，0 空转 CPU） */
typedef void (*bf_cluster_peer_disc_fn)(dm_in const char *pcPeerID, dm_in const char *pcHost,
                                        dm_in uint16 u16SyncPort, dm_in uint16 u16HttpPort,
                                        dm_io void *pvUser);
void bf_cluster_lan_set_http_port(dm_in uint16 u16HttpPort);
void bf_cluster_lan_set_sync_port(dm_in uint16 u16SyncPort);
int bf_cluster_lan_group_tag_get(dm_out char *pcTagOut, dm_in size_t uCap);
void bf_cluster_lan_beacon_poke(void);
int bf_cluster_lan_beacon_start(dm_in uint16 u16Port);
void bf_cluster_lan_beacon_stop(void);
int bf_cluster_lan_handle_beacon_json(dm_in const char *pcJson, dm_in size_t uLen,
                                      dm_in const char *pcSrcIp, dm_out bool_t *pbWantReply,
                                      dm_out char *pcNonceOut, dm_in size_t uNonceCap);
void bf_cluster_set_peer_discovered_cb(dm_in bf_cluster_peer_disc_fn pfCb, dm_io void *pvUser);
void bf_cluster_scan_known_peers(void);
int bf_cluster_sign_ed25519(dm_in const uint8 *pu8Msg, dm_in size_t uMsgLen,
                            dm_out uint8 au8SigOut[64]);
int bf_cluster_reconcile_role(void);
int bf_cluster_sync_remote_epoch(dm_in uint64 u64RemoteEpoch, dm_in const char *pcRemotePrimary);

/* ========================================================================== */
/* 集群设备身份解析、M3/M6/M7 传输装配与跨设备 Bot 轮次派发（归位 biz/cluster）*/
/* ========================================================================== */

struct bf_chat_dispatch_out;

typedef void (*bf_cluster_sync_rpc_req_fn)(dm_in const char *pcSrcPeerID, dm_in uint32 u32ReqID,
                                           dm_in uint32 u32LinkID, dm_in uint8 u8FrameFlags,
                                           dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                           dm_io void *pvUser);

typedef struct bf_cluster_rturn_exec
{
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  char acExecDeviceID[BF_CLUSTER_DEV_ID_CAP];
  char *pcPrompt;
  char *pcAttachJson;
  char acOriginDeviceID[BF_CLUSTER_DEV_ID_CAP];
  int64 i64OriginTurnID;
  int64 i64OriginConvID;
  int64 i64OriginBotID;
} bf_cluster_rturn_exec_st;

typedef void (*bf_cluster_rturn_local_exec_fn)(dm_in const bf_cluster_rturn_exec_st *pstReq,
                                               dm_io void *pvUser);

void bf_cluster_resolve_device_identity(dm_in const char *pcDataDir,
                                        dm_in const char *pcCliDeviceID, dm_out char *pcDevIdOut,
                                        dm_in size_t uDevIdCap, dm_out char *pcNameOut,
                                        dm_in size_t uNameCap);
void bf_cluster_wire_default_opt(dm_io bf_biz_cluster_opt_st *pstOpt);
void bf_cluster_sync_local_harnesses(void);
void bf_cluster_wire_usage_sync(void);
void bf_cluster_on_sync_applied(dm_in const char *pcEntityType, dm_in uint32 u32Count,
                                dm_io void *pvUser);
int bf_cluster_sync_transport_start(dm_in uint16 u16HttpPort,
                                    dm_in bf_cluster_sync_rpc_req_fn pfOnRpcReq,
                                    dm_io void *pvRpcUser);
void bf_cluster_sync_transport_stop(void);

#define BF_CL_RTURN_SILENCE_DEFAULT_MS 660000u /* 本地 600s + 60s 宽限，执行机先触发 */

typedef struct bf_cluster_rturn_finish_in
{
  const char *pcOriginDeviceID;
  int64 i64OriginTurnID;
  int64 i64OriginConvID;
  int64 i64OriginBotID;
  int64 i64BindEpoch;   /* F1: >0 显式原始 6409 bind_epoch；0=从入站槽读取 */
  const char *pcStatus; /* "done" | "error" | "aborted" */
  const char *pcReplyText;
  const char *pcThinkingText;
  int64 i64ThinkingMs;
  const char *pcUsageJson;
  /* BF-620 故障与可恢复定时冷却经 DEV_TURN_RECONCILE (6410) 回传主节点 */
  /* 可选：QUOTA_EXHAUSTED / RATE_LIMIT_HARD / AUTH_REQUIRED / TURN_SILENCE_TIMEOUT */
  const char *pcErrCode;
  const char *pcVendor;       /* 可选：厂商 ID */
  const char *pcExecDeviceID; /* 可选：执行机 device_id（缺省回退本机） */
  uint32 u32CooldownSec;      /* 可选：>0 标记主节点可恢复定时冷却 */
  int64 i64CooldownResetAtMs; /* 可选：>0 解析自厂商重置提示的 UTC 毫秒时间戳 */
  const char *pcTtlSource;    /* 可选："reset_at" | "retry_after" | "default_ttl" */
} bf_cluster_rturn_finish_in_st;

typedef struct bf_cluster_rturn_out_meta
{
  int64 i64ProjID;
  char acTargetDev[BF_CLUSTER_DEV_ID_CAP];
  char acVendor[32];
} bf_cluster_rturn_out_meta_st;

typedef struct bf_cluster_cooldown_cfg
{
  uint32 u32QuotaTtlSec;     /* 0=保留/默认 1800s (30m) */
  uint32 u32RateLimitTtlSec; /* 0=保留/默认 300s (5m) */
  uint32 u32AuthTtlSec;      /* 0=保留/默认 1800s (30m) */
  uint32 u32MaxTtlSec;       /* 0=保留/默认 86400s (24h 硬顶，严禁永久封禁) */
  uint32 u32MinTtlMs;        /* 0=默认 10000ms；单测可设如 50ms */
} bf_cluster_cooldown_cfg_st;

typedef struct bf_cluster_cooldown_info
{
  char acDeviceID[BF_CLUSTER_DEV_ID_CAP];
  char acVendor[32];
  char acErrCode[32];
  char acDetail[192];
  char acTtlSource[16]; /* "reset_at" | "retry_after" | "default_ttl" */
  uint64 u64MarkedMonoMs;
  uint64 u64ExpireMonoMs; /* 权威单调钟截止时间 */
  int64 i64ResetAtUtcMs;  /* 面向人/UI 的恢复 UTC 时间戳 */
  uint32 u32RemainingSec; /* check/list 实时计算的剩余秒数 */
} bf_cluster_cooldown_info_st;

bool_t bf_cluster_rturn_dispatch(dm_in const struct bf_chat_dispatch_out *pstDisp,
                                 dm_io void *pvUser);
void bf_cluster_rturn_finish(dm_in const bf_cluster_rturn_finish_in_st *pstIn, dm_io void *pvUser);
void bf_cluster_rturn_set_watchdog_cfg(dm_in uint32 u32SilenceTimeoutMs, dm_in uint32 u32TickMs);
void bf_cluster_rturn_note_stream_activity(dm_in int64 i64TurnID, dm_in const char *pcTag,
                                           dm_in const char *pcPayloadJsonOpt);
bool_t bf_cluster_rturn_take_out_meta(dm_in int64 i64TurnID,
                                      dm_out bf_cluster_rturn_out_meta_st *pstOutOpt);
uint32 bf_cluster_rturn_list_out_turns(dm_out int64 *pi64TurnIDs, dm_in uint32 u32Cap,
                                       dm_io void *pvUser);

void bf_cluster_cooldown_set_cfg(dm_in const bf_cluster_cooldown_cfg_st *pstCfg);
void bf_cluster_cooldown_get_cfg(dm_out bf_cluster_cooldown_cfg_st *pstOut);
void bf_cluster_cooldown_mark(dm_in const char *pcDeviceID, dm_in const char *pcVendor,
                              dm_in const char *pcErrCode, dm_in const char *pcDetailOpt,
                              dm_in uint32 u32TtlMs, dm_in int64 i64ResetAtUtcMsOpt,
                              dm_in const char *pcTtlSourceOpt);
bool_t bf_cluster_cooldown_check(dm_in const char *pcDeviceID, dm_in const char *pcVendor,
                                 dm_out bf_cluster_cooldown_info_st *pstOutOpt);
uint32 bf_cluster_cooldown_clear(dm_in const char *pcDeviceID, dm_in const char *pcVendorOpt);
uint32 bf_cluster_cooldown_list(dm_out bf_cluster_cooldown_info_st *pastOut, dm_in uint32 u32Cap);
void bf_cluster_cooldown_reset_all(void);
int bf_cluster_rturn_on_incoming_epoch(dm_in const char *pcOriginDeviceID, dm_in int64 i64TurnID,
                                       dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                       dm_in int64 i64BindEpoch, dm_in const char *pcBotUid,
                                       dm_in const char *pcConvUid, dm_in const char *pcPrompt,
                                       dm_in const char *pcAttachJson,
                                       dm_in bf_cluster_rturn_local_exec_fn pfExec,
                                       dm_io void *pvUser);
static inline void
bf_cluster_rturn_on_incoming(dm_in const char *pcOriginDeviceID, dm_in int64 i64TurnID,
                             dm_in int64 i64ConvID, dm_in int64 i64BotID,
                             dm_in const char *pcBotUid, dm_in const char *pcConvUid,
                             dm_in const char *pcPrompt, dm_in const char *pcAttachJson,
                             dm_in bf_cluster_rturn_local_exec_fn pfExec, dm_io void *pvUser)
{
  (void)bf_cluster_rturn_on_incoming_epoch(pcOriginDeviceID, i64TurnID, i64ConvID, i64BotID, 0,
                                           pcBotUid, pcConvUid, pcPrompt, pcAttachJson, pfExec,
                                           pvUser);
}
typedef void (*bf_cluster_rturn_reconcile_done_cb)(dm_in int iRc, dm_in bool_t bAlreadyTerminal,
                                                   dm_io void *pvUser);
typedef struct bf_cluster_rturn_reconcile_in
{
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  const char *pcStatus;
  const char *pcReplyText;
  const char *pcThinkingText;
  int64 i64ThinkingMs;
  const char *pcUsageJson;
  const char *pcExecDev;
  const char *pcVendor;
  const char *pcErrCode;
  uint32 u32CooldownSec;
  int64 i64CooldownResetAtMs;
  const char *pcTtlSource;
} bf_cluster_rturn_reconcile_in_st;
int bf_cluster_rturn_reconcile_finish_async(dm_in const bf_cluster_rturn_reconcile_in_st *pstIn,
                                            dm_in bf_cluster_rturn_reconcile_done_cb pfDone,
                                            dm_io void *pvUser);
bool_t bf_cluster_rturn_is_faulted(dm_in int64 i64TurnID);
bool_t bf_cluster_rturn_claim_fault_once(dm_in int64 i64TurnID);
void bf_cluster_rturn_format_user_err_zh(dm_in int iRc, dm_in const char *pcErrCode,
                                         dm_in uint32 u32ExtraSec, dm_out char *pcOut,
                                         dm_in size_t uCap);
void bf_cluster_rturn_stream(dm_in const char *pcOriginDev, dm_in int64 i64OriginTurnID,
                             dm_in int64 i64OriginConvID, dm_in int64 i64OriginBotID,
                             dm_in const char *pcTag, dm_in const char *pcPayloadJson,
                             dm_in size_t uPayloadLen, dm_io void *pvUser);
typedef void (*bf_cluster_rturn_cancel_cb)(dm_in int iRc, dm_io void *pvUser);
int bf_cluster_rturn_cancel(dm_in int64 i64TurnID, dm_in int64 i64BotID, dm_io void *pvUser);
int bf_cluster_rturn_cancel_async(dm_in const char *pcTurnUID, dm_in int64 i64TurnID,
                                  dm_in int64 i64BotID, dm_in const char *pcBotUID,
                                  dm_in bf_cluster_rturn_cancel_cb pfDone, dm_io void *pvDoneUser,
                                  dm_io void *pvUser);
int bf_cluster_rturn_steer(dm_in const char *pcTurnUID, dm_in int64 i64TurnID, dm_in int64 i64BotID,
                           dm_in const char *pcBotUID, dm_in const char *pcPrompt,
                           dm_in const char *pcAttachJson, dm_io void *pvUser);
bool_t bf_cluster_rturn_has_active(void);
void bf_cluster_rturn_on_peer_lost(dm_in const char *pcPeerID);
void bf_cluster_rturn_on_reconciled(dm_in int64 i64TurnID);
bool_t bf_cluster_rturn_is_in_flight(dm_in const char *pcOriginDeviceID,
                                     dm_in int64 i64OriginTurnID);
void bf_cluster_rturn_in_release(dm_in const char *pcOriginDeviceID, dm_in int64 i64OriginTurnID);
bool_t bf_cluster_rturn_in_origin_for_bot(dm_in int64 i64LocalBotID, dm_in int64 i64TurnID,
                                          dm_out char *pcOriginOut, dm_in size_t uCap);
int64 bf_cluster_rturn_out_turn_for_bot(dm_in int64 i64LocalBotID, dm_in const char *pcTargetDev);
bool_t bf_cluster_rturn_out_target_for_turn(dm_in int64 i64TurnID, dm_out char *pcTargetOut,
                                            dm_in size_t uCap);

/* BF-661: 计算节点主设备资格统一谓词（禁手机/平板/iOS/Android）与跨机离线强制升主接收 */
bool_t bf_cluster_node_is_compute(dm_in const bf_cluster_node_st *pstNode);
int bf_cluster_primary_force_promote_accept(dm_in const char *pcTargetDevID,
                                            dm_in uint64 u64MinEpoch,
                                            dm_out bf_cluster_handover_resp_st *pstResp);
int bf_cluster_sync_remote_epoch_from(dm_in const char *pcSenderDevID, dm_in uint64 u64RemoteEpoch,
                                      dm_in const char *pcRemotePrimary);

/* BF-701: 6417 跨机受控工具执行审计落库与 6435 dev.tool.exec.audit.list 游标分页查询 */
typedef struct bf_exec_audit_item
{
  int64 i64AuditID;
  int64 i64TsMs;
  int64 i64BotID;
  int64 i64ProjID;
  char acCallerDeviceID[BF_CLUSTER_DEV_ID_CAP];
  char acTargetDeviceID[BF_CLUSTER_DEV_ID_CAP];
  char acOp[32];
  char acCmdSummary[257];
  int32 i32ExitCode;
  int64 i64DurationMs;
  char acStatus[24];
  int32 i32ErrorCode;
  char acTodoID[65];
} bf_exec_audit_item_st;

typedef struct bf_exec_audit_filter
{
  int64 i64BotID;
  char acTargetDeviceID[BF_CLUSTER_DEV_ID_CAP];
  char acStatus[24];
  int64 i64SinceMs;
  int64 i64BeforeAuditID;
  uint32 u32Limit;
} bf_exec_audit_filter_st;

typedef struct bf_exec_audit_list_res
{
  bf_exec_audit_item_st *pstItems;
  uint32 u32Count;
  int64 i64NextBeforeAuditID;
  bool_t bHasMore;
} bf_exec_audit_list_res_st;

typedef void (*bf_exec_audit_list_cb)(dm_in int iRc, dm_in const bf_exec_audit_list_res_st *pstRes,
                                      dm_io void *pvUser);

int bf_cluster_exec_audit_record(dm_in const bf_exec_audit_item_st *pstRec);
int bf_cluster_exec_audit_list(dm_in const bf_exec_audit_filter_st *pstFilter,
                               dm_in bf_exec_audit_list_cb pfDone, dm_io void *pvUser);

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_CLUSTER_H */
