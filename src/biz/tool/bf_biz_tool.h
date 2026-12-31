/**
 ******************************************************************************
 * @file    bf_biz_tool.h
 * @brief   B4 工作区工具业务模块公开契约（PTY 终端、隔离浏览器 ACL/BF-242 双锁/
 *          密码框脱敏与 DoS 防护、无 Shell 15s Git 与代码批注、资料附件策略与
 *          3 次预览令牌、受控桌面 CUA 2s 人工让权/15s 租约/AUD-15 硬隔离）。
 ******************************************************************************
 */
#ifndef BF_BIZ_TOOL_H
#define BF_BIZ_TOOL_H

#include <dm/db.h>
#include <dm/errno.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* B4 模块错误码（与 schema/rpc_api.json 及 05 册 §1 对齐，不反向包含 L4 头） */
#ifndef BF_TOOL_E_ACL_DENIED
#define BF_TOOL_E_ACL_DENIED (-206001)
#endif
#ifndef BF_TOOL_E_PATH_ESCAPE
#define BF_TOOL_E_PATH_ESCAPE (-206002)
#endif
#ifndef BF_TOOL_E_BROWSER_LOCKED
#define BF_TOOL_E_BROWSER_LOCKED (-206003)
#endif
#ifndef BF_TOOL_E_TAKEOVER_ACTIVE
#define BF_TOOL_E_TAKEOVER_ACTIVE (-206004)
#endif
#ifndef BF_TOOL_E_SCRIPT_TIMEOUT
#define BF_TOOL_E_SCRIPT_TIMEOUT (-206005)
#endif
#ifndef BF_TOOL_E_HUMAN_PREEMPTED_EXIT
#define BF_TOOL_E_HUMAN_PREEMPTED_EXIT (-206006)
#endif
#ifndef BF_PROC_E_FULL
#define BF_PROC_E_FULL (-201005)
#endif
#ifndef BF_PROC_E_BAD_CWD
#define BF_PROC_E_BAD_CWD (-201006)
#endif

/* 角色位图常量（与 schema/rpc_api.json 对齐，供 AUD-15 强校验） */
#ifndef DM_ROLE_UI
#define DM_ROLE_UI 1u
#define DM_ROLE_SHELL 2u
#define DM_ROLE_CLI 4u
#define DM_ROLE_DIAG 8u
#define DM_ROLE_PEER 16u
#define DM_ROLE_MOBILE 32u
#endif

/* B4 核心常量与安全边界（05 册 §1.4） */
#define BF_TERM_MAX 64u
#define BF_TERM_RAW_RING_BYTES (256u * 1024u)
#define BF_TERM_CLEAN_CMD_SLOTS 32u
#define BF_TERM_CLEAN_CMD_CAP 512u

#define BF_PREVIEW_TOKEN_MAX 256u
#define BF_PREVIEW_TOKEN_TTL_MS 120000LL
#define BF_PREVIEW_TOKEN_MAX_USES 3u

#define BF_CUA_IDLE_YIELD_MS 2000u
#define BF_CUA_HUMAN_QUIET_MS 1500u
#define BF_CUA_RETRY_BASE_SEC_DEFAULT 3u
#define BF_CUA_MAX_PREEMPT_RETRIES 3u
#define BF_CUA_LEASE_TTL_MS 15000LL
#define BF_CUA_AUDIT_LIMIT_DEFAULT 100u
#define BF_CUA_AUDIT_LIMIT_MAX 200u

#define BF_BROWSER_ACL_MAX 128u
#define BF_BROWSER_PATTERN_MAX 512u
#define BF_BROWSER_DOM_MAX_DEPTH 256u
#define BF_BROWSER_DOM_MAX_BYTES (4u * 1024u * 1024u)

#define BF_GIT_TIMEOUT_MS 15000u
#define BF_GIT_MAX_OUT_BYTES (256u * 1024u)
#define BF_GIT_LOG_LIMIT_DEFAULT 30u
#define BF_GIT_LOG_LIMIT_MAX 100u
#define BF_GIT_REVIEW_BODY_MAX 4000u

#define BF_ATTACH_RETENTION_MIN 0
#define BF_ATTACH_RETENTION_MAX 3650
#define BF_ATTACH_RETENTION_DEFAULT 30
#define BF_ATTACH_GRACE_MS (5LL * 60LL * 1000LL)
#define BF_ATTACH_CLEANUP_IDS_MAX 512u
#define BF_ATTACH_SAVE_MAX_BYTES (16u * 1024u * 1024u)
#define BF_ATTACH_SAVE_B64_MAX_BYTES (24u * 1024u * 1024u)
#ifndef BF_LARGE_FILE_PATH_REF_BYTES
#define BF_LARGE_FILE_PATH_REF_BYTES (20u * 1024u * 1024u)
#endif

typedef struct bf_tool_attach_save_req
{
  const char *pcAttachmentID; /* 可选：为空自动生成 att_<sha256_prefix> */
  const char *pcFileName;     /* 原始文件名（严禁路径穿越） */
  const char *pcMimeType;     /* 可选：为空默认 application/octet-stream */
  const uint8 *pu8Raw;
  size_t uRawLen;
} bf_tool_attach_save_req_st;

typedef struct bf_tool_attach_save_res
{
  char acAttachmentID[128];
  char acPath[1024];
  char acSha256[65];
  char acName[256];
  char acMimeType[128];
  uint64 u64SizeBytes;
} bf_tool_attach_save_res_st;

/* ---------------------------- 回调与初始化选项 ---------------------------- */

typedef struct bf_tool_cua_action_req bf_tool_cua_action_req_st;

typedef uint64 (*bf_tool_human_idle_ms_fn)(dm_io void *pvUser);
typedef int (*bf_tool_cua_exec_fn)(dm_in const bf_tool_cua_action_req_st *pstReq,
                                   dm_io void *pvUser);

typedef struct bf_biz_tool_opt
{
  const char *pcDataDir;
  bf_tool_human_idle_ms_fn pfGetHumanIdleMs;
  bf_tool_cua_exec_fn pfExecCua;
  void *pvUser;
} bf_biz_tool_opt_st;

/* ---------------------------- PTY 终端结构 ---------------------------- */

typedef struct bf_tool_term_open_req
{
  int64 i64ProjID;
  const char *pcProgram; /* "@shell" 或 NULL 拉起登录 Shell */
  const char *pcCwd;
  uint16 u16Cols;
  uint16 u16Rows;
  bool_t bPty;
} bf_tool_term_open_req_st;

typedef struct bf_tool_term_info
{
  uint32 u32TermID;
  int iPid;
} bf_tool_term_info_st;

typedef struct bf_tool_term_history
{
  char *pcRawRing;
  size_t uRawLen;
  uint64 u64ByteOffset;
  uint32 u32CleanCmdCount;
  char aacCleanCmds[BF_TERM_CLEAN_CMD_SLOTS][BF_TERM_CLEAN_CMD_CAP];
  bool_t bHasExitCode;
  int32 i32LastExitCode;
  bool_t bLastCmdIsDiff;
} bf_tool_term_history_st;

/* ---------------------------- 浏览器 ACL 与 BF-242 双锁 ---------------------------- */

typedef enum bf_tool_lock_kind
{
  BF_TOOL_LOCK_AUTOFILL = 1,
  BF_TOOL_LOCK_TAKEOVER = 2
} bf_tool_lock_kind_et;

typedef enum bf_tool_browser_op
{
  BF_TOOL_BOP_READ_DOM = 1,
  BF_TOOL_BOP_SCREENSHOT = 2,
  BF_TOOL_BOP_CDP = 3
} bf_tool_browser_op_et;

typedef struct bf_browser_lock_state
{
  int64 i64ProjID;
  bool_t bAutofillLocked;
  uint32 u32TakeoverCount;
  char acLockedOrigin[256];
} bf_browser_lock_state_st;

typedef struct bf_tool_acl_rule
{
  int64 i64ID;
  int64 i64ProjID;
  char acMode[16]; /* "blacklist" | "whitelist" */
  char acPattern[BF_BROWSER_PATTERN_MAX + 1u];
  bool_t bEnabled;
  int64 i64CreatedMs;
  int64 i64UpdatedMs;
} bf_tool_acl_rule_st;

/* ---------------------------- Git 与代码审查批注 ---------------------------- */

typedef struct bf_tool_git_status_entry
{
  char acXY[4];
  char acPath[512];
} bf_tool_git_status_entry_st;

typedef struct bf_tool_git_status
{
  bool_t bIsRepo;
  uint32 u32FileCount;
  bf_tool_git_status_entry_st *pastFiles; /* 由 bf_biz_tool_git_status_free 释放 */
} bf_tool_git_status_st;

typedef struct bf_tool_git_commit
{
  char acShortHash[24];
  char acAuthor[128];
  int64 i64DateMs;
  char acSubject[256];
} bf_tool_git_commit_st;

typedef struct bf_tool_review_add
{
  int64 i64ProjID;
  const char *pcFilePath;
  int32 i32LineNo;
  const char *pcBody;
} bf_tool_review_add_st;

typedef struct bf_tool_review_item
{
  int64 i64ID;
  int64 i64ProjID;
  char acFilePath[512];
  int32 i32LineNo;
  char acBody[512];
  char acStatus[16];
  char acReplyNote[512];
  int64 i64CreatedMs;
  int64 i64UpdatedMs;
} bf_tool_review_item_st;

/* ---------------------------- 资料附件、策略与预览令牌 ---------------------------- */

typedef struct bf_tool_attach_add
{
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  const char *pcFilePath;
  const char *pcMimeType;
  const char *pcStorageMode; /* "inplace" | "hardlink" | "copy" | "ref" */
} bf_tool_attach_add_st;

typedef struct bf_tool_attach_item
{
  int64 i64ID;
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  char acFilePath[512];
  char acSha256[65];
  char acMimeType[96];
  int64 i64SizeBytes;
  char acStorageMode[16];
  int64 i64CreatedMs;
} bf_tool_attach_item_st;

typedef struct bf_tool_attach_policy
{
  int32 i32RetentionDays;
  int64 i64UpdatedMs;
} bf_tool_attach_policy_st;

typedef struct bf_tool_cleanup_req
{
  int64 i64ProjID;
  const int64 *pi64Ids;
  uint32 u32IdCount;
  bool_t bClearAll;
  bool_t bDryRun;
  int32 i32Days;
  int64 i64NowMs; /* 0 = 使用当前系统 UTC 毫秒 */
} bf_tool_cleanup_req_st;

typedef struct bf_tool_cleanup_res
{
  uint32 u32RemovedCount;
  uint64 u64FreedBytes;
} bf_tool_cleanup_res_st;

typedef struct bf_tool_preview_token
{
  char acToken[65];
  char acUrl[80];
  int64 i64TtlMs;
  uint32 u32MaxUses;
} bf_tool_preview_token_st;

/* ---------------------------- 桌面 CUA 独占租约与审计 ---------------------------- */

typedef struct bf_cua_lease
{
  bool_t bHeld;
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64TurnID;
  char acHolderDev[64];
  int64 i64ExpireMs;
  bool_t bTakeoverPaused;
  char acControlMode[16]; /* "foreground" | "background" */
  char acBorderState[16]; /* "active" | "paused_human" | "none" */
  uint32 u32PreemptCount;
  uint32 u32RetryBaseSec;
  int64 i64NextRetryAtMs;
  bool_t bAutoExited;
} bf_cua_lease_st;

struct bf_tool_cua_action_req
{
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64TurnID;
  const char *pcAction;
  const char *pcTargetDesc;
  const char *pcScreenshotPath;
  const char *pcRemoteDeviceID;
  const char *pcChannelKind; /* "local" | "peer_exec" | "mobile_takeover" | "human_takeover" */
  const char *pcControlMode; /* "foreground" (default) | "background" */
  uint32 u32RetryBaseSecOpt; /* >0 时覆盖基础退避秒数（默认 3s -> 3s/6s/12s） */
  int32 i32X;
  int32 i32Y;
  bool_t bNormCoord; /* 是否使用 [0,1] 归一化浮点坐标 */
  double dNormX;
  double dNormY;
  double dNormToX;
  double dNormToY;
  int32 i32ToX;
  int32 i32ToY;
  int32 i32DeltaX;
  int32 i32DeltaY;
  uint32 u32Modifiers;  /* DM_SCR_MOD_* 位掩码 */
  const char *pcKey;    /* 按键名 / 组合键 */
  const char *pcText;   /* 输入文本 */
  int64 i64NowMs;       /* 0 = 当前 UTC 毫秒 */
  int64 i64HumanIdleMs; /* >=0 覆盖空闲；<0 走钩子 */
};

typedef struct bf_tool_cu_audit_item
{
  int64 i64ID;
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64TurnID;
  char acAction[24];
  char acTargetDesc[256];
  char acStatus[24];
  char acScreenshotPath[256];
  char acRemoteDeviceID[64];
  char acChannelKind[24];
  int64 i64CreatedMs;
} bf_tool_cu_audit_item_st;

/* ---------------------------- 诊断快照 ---------------------------- */

typedef struct bf_tool_diag_snapshot
{
  uint32 u32ActiveTerms;
  uint32 u32ActivePreviewTokens;
  uint32 u32AclRuleCount;
  bool_t bCuaHeld;
  int64 i64CuaBotID;
  int32 i32RetentionDays;
} bf_tool_diag_snapshot_st;

/* ======================== 1. 生命周期与 6 表幂等迁移 ======================== */

int bf_biz_tool_init(dm_in const bf_biz_tool_opt_st *pstOpt);
void bf_biz_tool_fini(void);
int bf_biz_tool_migrate_db(dm_in dm_db_st *pstDb);
void bf_biz_tool_free_buf(dm_io void *pvBuf);

/* ======================== 2. PTY 终端（BF-260） ======================== */

int bf_biz_tool_term_open(dm_in const bf_tool_term_open_req_st *pstReq,
                          dm_out bf_tool_term_info_st *pstOut);
int bf_biz_tool_term_owner_proj(dm_in uint32 u32TermID, dm_out int64 *pi64ProjIDOut);
int bf_biz_tool_term_write(dm_in uint32 u32TermID, dm_in const void *pvData, dm_in uint32 u32Len);
int bf_biz_tool_term_register_secret(dm_in uint32 u32TermID, dm_in const char *pcSecret,
                                     dm_in size_t uSecretLen);
int bf_biz_tool_term_set_diff_hint(dm_in uint32 u32TermID, dm_in bool_t bIsDiff);
int bf_biz_tool_term_resize(dm_in uint32 u32TermID, dm_in uint16 u16Cols, dm_in uint16 u16Rows);
int bf_biz_tool_term_close(dm_in uint32 u32TermID);
int bf_biz_tool_term_feed_output(dm_in uint32 u32TermID, dm_in const uint8 *pu8Data,
                                 dm_in uint32 u32Len);
int bf_biz_tool_term_history(dm_in uint32 u32TermID, dm_in uint64 u64SinceOffset,
                             dm_out bf_tool_term_history_st *pstOut);
void bf_biz_tool_term_history_free(dm_io bf_tool_term_history_st *pstHist);

/* ======================== 3. 内置浏览器 ACL / BF-242 / 脱敏 ======================== */

int bf_biz_tool_browser_acl_set_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                   dm_in const char *pcMode, dm_in const char *pcPattern,
                                   dm_in bool_t bEnabled, dm_out int64 *pi64IdOut);
int bf_biz_tool_browser_acl_update_db(dm_in dm_db_st *pstDb, dm_in int64 i64ID,
                                      dm_in int64 i64ProjID, dm_in const char *pcMode,
                                      dm_in const char *pcPattern, dm_in bool_t bEnabled);
int bf_biz_tool_browser_acl_delete_db(dm_in dm_db_st *pstDb, dm_in int64 i64ID,
                                      dm_in int64 i64ProjID);
int bf_biz_tool_browser_acl_list_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                    dm_out bf_tool_acl_rule_st *pastOut, dm_in uint32 u32Cap,
                                    dm_out uint32 *pu32Count);
int bf_biz_tool_browser_acl_check(dm_in int64 i64ProjID, dm_in const char *pcUrl);

int bf_biz_tool_browser_lock(dm_in int64 i64ProjID, dm_in bf_tool_lock_kind_et eKind,
                             dm_in bool_t bActive, dm_in const char *pcOrigin,
                             dm_out bf_browser_lock_state_st *pstOut);
int bf_biz_tool_browser_lock_get(dm_in int64 i64ProjID, dm_out bf_browser_lock_state_st *pstOut);
int bf_biz_tool_browser_check_ai_access(dm_in int64 i64ProjID, dm_in bf_tool_browser_op_et eOp);

int bf_biz_tool_browser_cdp_check(dm_in int64 i64ProjID, dm_in const char *pcMethod,
                                  dm_in const char *pcUrlOpt, dm_in uint32 u32ElapsedMs,
                                  dm_in uint32 u32TimeoutMs);
int bf_biz_tool_browser_redact_html(dm_in const char *pcHtml, dm_in size_t uHtmlLen,
                                    dm_out char **ppcOut, dm_out size_t *puOutLen);
int bf_biz_tool_browser_extract(dm_in int64 i64ProjID, dm_in const char *pcRawHtml,
                                dm_in size_t uRawLen, dm_out char **ppcOut,
                                dm_out size_t *puOutLen);

/* ---------------------------- Git 异步回调类型 ---------------------------- */

typedef void (*bf_tool_git_status_cb)(dm_in int iRc, dm_in const bf_tool_git_status_st *pstStatus,
                                      dm_io void *pvUser);
typedef void (*bf_tool_git_diff_cb)(dm_in int iRc, dm_in const char *pcDiff, dm_in size_t uDiffLen,
                                    dm_io void *pvUser);
typedef void (*bf_tool_git_log_cb)(dm_in int iRc, dm_in const bf_tool_git_commit_st *pastCommits,
                                   dm_in uint32 u32Count, dm_io void *pvUser);
typedef void (*bf_tool_op_done_cb)(dm_in int iRc, dm_io void *pvUser);
typedef void (*bf_tool_cua_done_cb)(dm_in int iRc, dm_in int64 i64AuditID, dm_io void *pvUser);

/* ======================== 4. Git 无 Shell 15s 执行与代码批注 ======================== */

int bf_tool_git_validate_relpath(dm_in const char *pcRelPath);
int bf_tool_git_validate_relpath_len(dm_in const char *pcRelPath, dm_in size_t uLen);

/* 同步 Git 接口（仅限后台工作线程调用；在主循环线程调用直接拒返 DM_PERM） */
int bf_biz_tool_git_status(dm_in const char *pcWorkDir, dm_out bf_tool_git_status_st *pstOut);
void bf_biz_tool_git_status_free(dm_io bf_tool_git_status_st *pstSt);
int bf_biz_tool_git_diff_ex(dm_in const char *pcWorkDir, dm_in const char *pcRelPathOpt,
                            dm_in bool_t bCached, dm_out char **ppcDiffOut,
                            dm_out size_t *puLenOut);
int bf_biz_tool_git_log(dm_in const char *pcWorkDir, dm_in uint32 u32Limit,
                        dm_out bf_tool_git_commit_st *pastOut, dm_in uint32 u32Cap,
                        dm_out uint32 *pu32Count);
int bf_biz_tool_git_stage_hunk(dm_in const char *pcWorkDir, dm_in const char *pcPatch,
                               dm_in size_t uPatchLen);
int bf_biz_tool_git_stage_file(dm_in const char *pcWorkDir, dm_in const char *pcRelPath);

/* 异步 Git 接口（经 dm_queue_work 投递工作线程，完成后在主循环触发回调，零主线程阻塞） */
int bf_biz_tool_git_status_async(dm_in const char *pcWorkDir, dm_in bf_tool_git_status_cb pfDone,
                                 dm_io void *pvUser);
int bf_biz_tool_git_diff_ex_async(dm_in const char *pcWorkDir, dm_in const char *pcRelPathOpt,
                                  dm_in bool_t bCached, dm_in bf_tool_git_diff_cb pfDone,
                                  dm_io void *pvUser);
int bf_biz_tool_git_log_async(dm_in const char *pcWorkDir, dm_in uint32 u32Limit,
                              dm_in bf_tool_git_log_cb pfDone, dm_io void *pvUser);
int bf_biz_tool_git_stage_hunk_async(dm_in const char *pcWorkDir, dm_in const char *pcPatch,
                                     dm_in size_t uPatchLen, dm_in bf_tool_op_done_cb pfDone,
                                     dm_io void *pvUser);
int bf_biz_tool_git_stage_file_async(dm_in const char *pcWorkDir, dm_in const char *pcRelPath,
                                     dm_in bf_tool_op_done_cb pfDone, dm_io void *pvUser);

int bf_biz_tool_git_review_add_db(dm_in dm_db_st *pstDb, dm_in const bf_tool_review_add_st *pstReq,
                                  dm_out int64 *pi64IdOut);
int bf_biz_tool_git_review_list_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                   dm_in const char *pcStatusOpt,
                                   dm_out bf_tool_review_item_st *pastOut, dm_in uint32 u32Cap,
                                   dm_out uint32 *pu32Count);
int bf_biz_tool_git_review_resolve_db(dm_in dm_db_st *pstDb, dm_in int64 i64CommentID,
                                      dm_in const char *pcReplyNote);

/* ======================== 5. 资料附件、保留策略与 3 次预览令牌 ======================== */

int bf_biz_tool_check_workspace_path(dm_in const char *pcWorkDir, dm_in const char *pcTargetPath,
                                     dm_out char *pcResolvedOut, dm_in size_t uCap);

int bf_biz_tool_attach_add_db(dm_in dm_db_st *pstDb, dm_in const char *pcWorkDir,
                              dm_in const bf_tool_attach_add_st *pstReq, dm_out int64 *pi64IdOut);
int bf_biz_tool_attach_upsert_meta_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                      dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                      dm_in const char *pcFilePath, dm_in const char *pcSha256,
                                      dm_in const char *pcMimeType, dm_in int64 i64SizeBytes,
                                      dm_in const char *pcStorageMode, dm_out int64 *pi64IdOut);
int bf_biz_tool_attach_list_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                               dm_in int64 i64BotIDOpt, dm_out bf_tool_attach_item_st *pastOut,
                               dm_in uint32 u32Cap, dm_out uint32 *pu32Count);
int bf_biz_tool_attach_get_by_id_db(dm_in dm_db_st *pstDb, dm_in int64 i64AttachID,
                                    dm_out bf_tool_attach_item_st *pstOut);
int bf_biz_tool_attach_find_sha_by_path_db(dm_in dm_db_st *pstDb, dm_in const char *pcFilePath,
                                           dm_out char *pcShaOut, dm_in size_t uShaCap);

int bf_biz_tool_attach_policy_set_db(dm_in dm_db_st *pstDb, dm_in int32 i32RetentionDays,
                                     dm_out int64 *pi64UpdatedMsOut);
int bf_biz_tool_attach_policy_get_db(dm_in dm_db_st *pstDb,
                                     dm_out bf_tool_attach_policy_st *pstOut);
int bf_biz_tool_attach_cleanup_db(dm_in dm_db_st *pstDb, dm_in const char *pcWorkDir,
                                  dm_in const bf_tool_cleanup_req_st *pstReq,
                                  dm_out bf_tool_cleanup_res_st *pstOut);

typedef struct bf_tool_preview_issue_opt
{
  int64 i64ProjID;
  const char *const *ppcAuthRoots;
  uint32 u32RootCount;
  const char *pcFilePath;
  const char *pcMimeHintOpt;
  const char *pcFileNameOpt;
  int64 i64TtlMsOpt;
  uint32 u32MaxUsesOpt;
  int64 i64NowMs;
} bf_tool_preview_issue_opt_st;

int bf_biz_tool_file_preview_token_issue(dm_in const char *pcWorkDir, dm_in int64 i64ProjID,
                                         dm_in const char *pcFilePath, dm_in int64 i64NowMs,
                                         dm_out bf_tool_preview_token_st *pstOut);
int bf_biz_tool_file_preview_token_issue_roots(dm_in const bf_tool_preview_issue_opt_st *pstOpt,
                                               dm_out bf_tool_preview_token_st *pstOut,
                                               dm_out char *pcResolvedOutOpt,
                                               dm_in size_t uResolvedCap);
int bf_biz_tool_file_preview_token_issue_direct(dm_in int64 i64ProjID,
                                                dm_in const char *pcResolvedPath,
                                                dm_in int64 i64NowMs,
                                                dm_out bf_tool_preview_token_st *pstOut);
int bf_biz_tool_file_preview_token_issue_registered(dm_in const bf_tool_attach_item_st *pstAttach,
                                                    dm_in int64 i64NowMs,
                                                    dm_out bf_tool_preview_token_st *pstOut);
int bf_biz_tool_file_preview_token_consume(dm_in const char *pcToken, dm_in int64 i64NowMs,
                                           dm_out char *pcResolvedPathOut, dm_in size_t uPathCap,
                                           dm_out uint32 *pu32RemainingUses);
int bf_biz_tool_file_preview_token_consume_ex(dm_in const char *pcToken, dm_in int64 i64NowMs,
                                              dm_out char *pcResolvedPathOut, dm_in size_t uPathCap,
                                              dm_out char *pcMimeOutOpt, dm_in size_t uMimeCap,
                                              dm_out char *pcFileNameOutOpt,
                                              dm_in size_t uFileNameCap,
                                              dm_out uint32 *pu32RemainingUses);
int bf_biz_tool_file_preview_token_peek_ex(dm_in const char *pcToken, dm_in int64 i64NowMs,
                                           dm_out char *pcResolvedPathOut, dm_in size_t uPathCap,
                                           dm_out char *pcMimeOutOpt, dm_in size_t uMimeCap,
                                           dm_out char *pcFileNameOutOpt, dm_in size_t uFileNameCap,
                                           dm_out uint32 *pu32RemainingUses);
int bf_biz_tool_save_attachment_blob(dm_in const bf_tool_attach_save_req_st *pstReq,
                                     dm_out bf_tool_attach_save_res_st *pstOut);
bool_t bf_biz_tool_get_managed_attach_dir(dm_out char *pcOut, dm_in size_t uCap);

/* BF-870: 权威媒体元数据与 jailed file:// URI 归一化 */
typedef struct bf_tool_media_meta
{
  char acPreviewUrl[128];
  char acThumbUrl[144];
  char acMimeType[96];
  char acFileExt[16];
  char acSourceDeviceID[64];
  bool_t bIsLocal;
  bool_t bCanInlinePreview;
} bf_tool_media_meta_st;

int bf_biz_tool_normalize_file_uri(dm_in const char *pcIn, dm_out char *pcOut, dm_in size_t uCap);
void bf_biz_tool_fill_media_meta(dm_in const char *pcNameOrPath, dm_in const char *pcMimeOpt,
                                 dm_in const char *pcTokenOpt, dm_in const char *pcLocalDeviceID,
                                 dm_in const char *pcSourceDeviceOpt, dm_in bool_t bFileIsLocal,
                                 dm_out bf_tool_media_meta_st *pstOut);

/* Train-3 Option A: L3 剥离至 biz/tool 的异步 DB 作业接口 */
#define BF_TOOL_PREV_SCOPE_BOTS_MAX 32u

typedef enum bf_tool_db_op
{
  BF_TOOL_DB_OP_BROWSER_ACL_SET = 1,
  BF_TOOL_DB_OP_BROWSER_ACL_DELETE = 2,
  BF_TOOL_DB_OP_BROWSER_ACL_LIST = 3,
  BF_TOOL_DB_OP_CU_ACTION = 4,
  BF_TOOL_DB_OP_CU_AUDIT_LIST = 5,
  BF_TOOL_DB_OP_GIT_REVIEW_ADD = 6,
  BF_TOOL_DB_OP_GIT_REVIEW_LIST = 7,
  BF_TOOL_DB_OP_GIT_REVIEW_RESOLVE = 8,
  BF_TOOL_DB_OP_FILE_ATTACH_ADD = 9,
  BF_TOOL_DB_OP_FILE_ATTACH_LIST = 10,
  BF_TOOL_DB_OP_ATTACH_POLICY_SET = 11,
  BF_TOOL_DB_OP_ATTACH_POLICY_GET = 12,
  BF_TOOL_DB_OP_ATTACH_CLEANUP = 13
} bf_tool_db_op_et;

typedef struct bf_tool_db_job
{
  bf_tool_db_op_et eOp;
  int iRc;
  int64 i64ID;
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  int64 i64TurnID;
  int32 i32Int1;
  int32 i32Int2;
  uint32 u32Limit;
  bool_t bFlag1;
  bool_t bFlag2;
  char acStr1[512];
  char acStr2[512];
  char acStr3[128];
  char acStr4[128];
  int64 *pi64Ids;
  uint32 u32IdCount;
  /* 输出暂存 */
  int64 i64OutID;
  bf_tool_attach_policy_st stPolOut;
  bf_tool_cleanup_res_st stCleanOut;
  uint32 u32CountOut;
  bf_tool_acl_rule_st astAclOut[BF_BROWSER_ACL_MAX];
  bf_tool_review_item_st astRevOut[64];
  bf_tool_attach_item_st astAttOut[64];
  bf_tool_cu_audit_item_st *pastAudOut;
  uint32 u32AudCap;
} bf_tool_db_job_st;

typedef void (*bf_tool_db_done_cb)(dm_in int iRc, dm_io bf_tool_db_job_st *pstJob,
                                   dm_io void *pvUser);

int bf_biz_tool_run_db_async(dm_io bf_tool_db_job_st *pstJob, dm_in bf_tool_db_done_cb pfDone,
                             dm_io void *pvUser);

typedef struct bf_tool_preview_resolve_req
{
  bool_t bStageBlob;
  int64 i64AttachID;
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  char acFilePath[1024];
  char acSha256[65];
  char acMimeHint[96];
  char acFileName[160];
  char acProjUid[64];
  char acBotUid[64];
} bf_tool_preview_resolve_req_st;

typedef struct bf_tool_preview_resolve_res
{
  int64 i64ProjID;
  int64 i64BotID;
  char acFilePath[1024];
  char acSha256[65];
  char acBlobFallbackPath[1024];
  char acMimeHint[96];
  char acFileName[160];
  char acBotUid[64];
  int64 ai64ScopeBots[BF_TOOL_PREV_SCOPE_BOTS_MAX];
  char aacScopeBotUids[BF_TOOL_PREV_SCOPE_BOTS_MAX][64];
  uint32 u32ScopeBotCnt;
  bf_tool_attach_item_st stAttach;
} bf_tool_preview_resolve_res_st;

typedef void (*bf_tool_preview_stage_done_cb)(dm_in int iRc, dm_in const char *pcSha256Hex,
                                              dm_io void *pvUser);
typedef void (*bf_tool_preview_resolve_done_cb)(dm_in int iRc,
                                                dm_in const bf_tool_preview_resolve_res_st *pstRes,
                                                dm_io void *pvUser);

int bf_biz_tool_preview_stage_blob_async(dm_in const char *pcResolvedPath,
                                         dm_in const char *pcShaOpt, dm_in const char *pcMimeHint,
                                         dm_in const char *pcLocalDeviceID,
                                         dm_in bf_tool_preview_stage_done_cb pfDone,
                                         dm_io void *pvUser);
int bf_biz_tool_preview_resolve_attach_async(dm_in const bf_tool_preview_resolve_req_st *pstReq,
                                             dm_in bf_tool_preview_resolve_done_cb pfDone,
                                             dm_io void *pvUser);

/* ======================== 6. CUA 15s 独占租约、2s 让权与 AUD-15 ======================== */

/* 非 DB 线程入口：执行让权/租约校验与可选平台动作钩子，并异步投递审计至 DB 线程 */
int bf_biz_tool_cua_execute(dm_in const bf_tool_cua_action_req_st *pstReq,
                            dm_in bf_tool_cua_done_cb pfDone, dm_io void *pvUser);
int bf_biz_tool_cua_audit_async(dm_in const bf_tool_cua_action_req_st *pstReq,
                                dm_in const char *pcStatus);
/* DB 线程纯校验+落库入口（严禁在 DB 线程调用阻塞平台执行钩子） */
int bf_biz_tool_cua_action_db(dm_in dm_db_st *pstDb, dm_in const bf_tool_cua_action_req_st *pstReq,
                              dm_out int64 *pi64AuditIdOut);
int bf_biz_tool_cua_lease_status(dm_in int64 i64NowMs, dm_out bf_cua_lease_st *pstOut);
void bf_biz_tool_cua_set_takeover_paused(dm_in bool_t bPaused);
void bf_biz_tool_cua_set_retry_base_sec(dm_in uint32 u32BaseSec);
int bf_biz_tool_cua_on_human_input(dm_in int64 i64NowMs, dm_in const char *pcReason);
int bf_biz_tool_cua_lease_release(dm_in uint32 u32CallerRole, dm_in bool_t bForce,
                                  dm_in int64 i64BotIDOpt);
int bf_biz_tool_cua_audit_list_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjIDOpt,
                                  dm_in uint32 u32Limit, dm_out bf_tool_cu_audit_item_st *pastOut,
                                  dm_in uint32 u32Cap, dm_out uint32 *pu32Count);
uint64 bf_biz_tool_cua_default_idle_ms(dm_io void *pvUser);
int bf_biz_tool_cua_default_exec(dm_in const bf_tool_cua_action_req_st *pstReq, dm_io void *pvUser);

/* ======================== 7. 诊断快照与全库导出导入 ======================== */

typedef struct bf_tool_import_counts
{
  uint32 u32Attachments;
  uint32 u32AttachDirs;
  uint32 u32SkippedDups;
} bf_tool_import_counts_st;

int bf_tool_export_extra_db(dm_in dm_db_st *pstDb, dm_in bool_t bIncludeArchived,
                            dm_out char **ppcJsonFragOut);
int bf_tool_import_extra_db(dm_in dm_db_st *pstDb, dm_in const char *pcSourceTag,
                            dm_in const char *pcPayloadJson, dm_in size_t uPayloadLen,
                            dm_out bf_tool_import_counts_st *pstOut);

int bf_biz_tool_diag_snapshot(dm_in int64 i64NowMs, dm_out bf_tool_diag_snapshot_st *pstOut);

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_TOOL_H */
