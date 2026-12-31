/**
 ******************************************************************************
 * @file    bf_svc_sec_ext.h
 * @brief   M4 审批与安全服务扩展公开契约（异步 CAS 竞态、代审批规则、
 *          一次性 X25519 凭据信封、0x04 敏感帧门禁与隔离密钥库切换）。
 *          不改动冻结头 bf_svc_sec.h，仅供同模块与上层业务/测试按需引入。
 ******************************************************************************
 */
#ifndef BF_SVC_SEC_EXT_H
#define BF_SVC_SEC_EXT_H

#include "bf_svc_sec.h"
#include "common/bf_jbuf.h"
#include "common/bf_common_util.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* M4 错误码常量（与 schema/rpc_api.json 及 03 册 §1 对齐，不反向依赖 L4 头） */
#ifndef BF_SEC_E_BAD_TOKEN
#define BF_SEC_E_BAD_TOKEN (-202001)
#endif
#ifndef BF_SEC_E_TICKET_USED
#define BF_SEC_E_TICKET_USED (-202002)
#endif
#ifndef BF_SEC_E_TODO_GONE
#define BF_SEC_E_TODO_GONE (-202003)
#endif
#ifndef BF_SEC_E_SENSITIVE_REQUIRED
#define BF_SEC_E_SENSITIVE_REQUIRED (-202004)
#endif
#ifndef BF_SEC_E_DANGEROUS_ALWAYS
#define BF_SEC_E_DANGEROUS_ALWAYS (-202005)
#endif
#ifndef BF_SEC_E_VAULT_LOCKED
#define BF_SEC_E_VAULT_LOCKED (-202006)
#endif
#ifndef BF_SEC_E_FORBIDDEN_CMD
#define BF_SEC_E_FORBIDDEN_CMD (-202007)
#endif

typedef enum bf_sec_vault_backend
{
  BF_SEC_VAULT_BACKEND_HOST = 0,
  BF_SEC_VAULT_BACKEND_ISOLATED = 1
} bf_sec_vault_backend_et;

typedef struct bf_sec_ticket_out
{
  char acTicketID[65];
  char acTargetPubHex[65];
  int64 i64ExpireMs;
} bf_sec_ticket_out_st;

typedef void (*bf_sec_cas_done_cb)(dm_in int iRc, dm_in const char *pcTodoID, dm_io void *pvUser);
typedef void (*bf_sec_op_done_cb)(dm_in int iRc, dm_io void *pvUser);

/* 异步直投 DB 线程执行 CAS 抢答（供多端同毫秒并发抢答真实 DB 仲裁） */
int gate_todo_answer_cas_async(dm_in const bf_sec_todo_cas_ans_st *pstAns,
                               dm_in bf_sec_cas_done_cb pfDone, dm_io void *pvUser);

/* 取消待办 / 按轮次批量取消挂起待办 / 扫描超时票据待办 */
int gate_todo_cancel(dm_in const char *pcTodoID, dm_in const char *pcNote);
uint32 gate_todo_cancel_by_turn(dm_in int64 i64TurnID, dm_in int64 i64BotID,
                                dm_in const char *pcNote);
uint32 gate_todo_expire_sweep(dm_in int64 i64NowMs);

/* 代审批规则配置与「总是允许」规则撤销 */
int gate_delegate_set(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in uint32 u32ScopeMask,
                      dm_in bool_t bEnabled, dm_in bf_sec_op_done_cb pfDone, dm_io void *pvUser);
int gate_grant_revoke(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in const char *pcTool,
                      dm_in const char *pcPattern, dm_in bf_sec_op_done_cb pfDone,
                      dm_io void *pvUser);
int gate_grant_revoke_by_id(dm_in int64 i64GrantID, dm_in bf_sec_op_done_cb pfDone,
                            dm_io void *pvUser);

/* 撤销内存 Bot 令牌 */
int gate_token_revoke(dm_in const char *pcTok);

/* BF-613: 按 BotID 零宽限期立即硬吊销该 Bot 全部内存令牌，返回吊销数量 */
uint32 gate_token_revoke_by_bot(dm_in int64 i64BotID);

/* 校验内存令牌当前是否活跃有效（未吊销、未进入宽限期且绑定匹配 proj/bot） */
bool_t gate_token_is_active(dm_in const char *pcTok, dm_in int64 i64ProjID, dm_in int64 i64BotID);

/* 一次性凭据票据（5 分钟 TTL + 临时 X25519 密钥对，私钥仅存内存） */
int gate_ticket_issue(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in const char *pcScope,
                      dm_in int64 i64NowMs, dm_out bf_sec_ticket_out_st *pstOut);

/* 构造跨设备 X25519 + HKDF-SHA256 + AES-256-GCM 加密信封 JSON（发送端辅助） */

/*
 * 敏感帧入口（sec.vault.submit / sec.vault.upsert）：
 *   - 第一行强检 DM_FRAME_F_SENSITIVE(0x04)，缺失时先立即 dm_crypto_zero 擦零入站缓冲
 *     再返 BF_SEC_E_SENSITIVE_REQUIRED(-202004)；
 *   - 校验通过后全程 dm_json_read_sensitive 解析，明文只入加密钥匙串/隔离密文库，
 *     SQLite sec_vault_item 仅落元数据，零明文落盘。
 */
int gate_vault_submit_frame(dm_in uint8 u8FrameFlag, dm_io uint8 *pu8Payload,
                            dm_in size_t uPayloadLen, dm_in int64 i64NowMs, dm_out char *pcRefIDOut,
                            dm_in size_t uRefCap);

int gate_vault_upsert_frame(dm_in uint8 u8FrameFlag, dm_io uint8 *pu8Payload,
                            dm_in size_t uPayloadLen, dm_out char *pcRefIDOut,
                            dm_in size_t uRefCap);

typedef struct bf_sec_vault_meta
{
  char acRefID[65];
  char acScope[128];
  char acUsername[128];
  char acNote[256];
  char acOwnerDeviceID[64];
  char acSecretKind[32];
  char acMetaJson[512];
  bool_t bHasLocalSecret;
  int64 i64UpdatedMs;
} bf_sec_vault_meta_st;

typedef struct bf_sec_grant_item
{
  int64 i64ProjID;
  int64 i64BotID;
  char acTool[128];
  char acPattern[128];
} bf_sec_grant_item_st;

#define BF_SEC_DETAIL_CAP 16384u

typedef struct bf_sec_todo_item
{
  char acTodoID[65];
  char acKind[32];
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  int64 i64TurnID;
  char acTurnUID[128];
  char acTitle[192];
  char acDetailJson[BF_SEC_DETAIL_CAP];
  char acStatus[32];
  int64 i64CreatedMs;
  int64 i64ExpireMs;
} bf_sec_todo_item_st;

int gate_vault_delete(dm_in const char *pcRefID);
int gate_vault_list_meta(dm_in const char *pcScopeOpt, dm_out bf_sec_vault_meta_st *pastOut,
                         dm_in uint32 u32Cap, dm_out uint32 *pu32CountOut);
int gate_grant_list(dm_in int64 i64ProjIDOpt, dm_in int64 i64BotIDOpt,
                    dm_out bf_sec_grant_item_st *pastOut, dm_in uint32 u32Cap,
                    dm_out uint32 *pu32CountOut);
int gate_todo_list(dm_in int64 i64ProjIDOpt, dm_in const char *pcStatusOpt,
                   dm_out bf_sec_todo_item_st *pastOut, dm_in uint32 u32Cap,
                   dm_out uint32 *pu32CountOut);

/* BF-618: 注入本机真实设备 ID，确保跨机同步待办携带可路由 origin_device_id */
void bf_svc_sec_set_local_device_id(dm_in const char *pcLocalDeviceID);

/* BF-715: 异步写入 M4 独占审计表 sec_audit_log（零主线程阻塞，统一封装表写入） */
int gate_audit_record_ex(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in int64 i64TurnID,
                         dm_in const char *pcKind, dm_in const char *pcAction,
                         dm_in const char *pcActorType, dm_in const char *pcActorID,
                         dm_in const char *pcSummary, dm_in const char *pcNote);

/* 查询当前密钥库模式与隔离密钥文件路径（供 BF-166 / TC-SVC-032 验收） */
int gate_vault_fetch_meta(dm_in const char *pcRefID, dm_out bf_sec_vault_meta_st *pstOut);
bool_t gate_vault_scope_matches_origin(dm_in const char *pcItemScope,
                                       dm_in const char *pcTargetOrigin);
int gate_vault_fetch_for_origin(dm_in const char *pcRefID, dm_in const char *pcOrigin,
                                dm_out char *pcSecret, dm_in size_t uCap, dm_out size_t *puLen);
int gate_vault_open_ephemeral_ticket(dm_in uint8 u8FrameFlag, dm_io uint8 *pu8EnvPayload,
                                     dm_in size_t uPayloadLen, dm_in int64 i64NowMs,
                                     dm_out char *pcSecretOut, dm_in size_t uSecretCap,
                                     dm_out size_t *puSecretLenOut);

/* ======================== BF-660 / S1226-200321: 密码箱 30 分钟无角色租约与跨机路由
 * ======================== */

#define BF_VAULT_LEASE_TTL_SEC 1800u
#define BF_VAULT_LEASE_TTL_MS (1800LL * 1000LL)

typedef enum bf_sec_vault_route
{
  BF_VAULT_ROUTE_DENIED = 0,
  BF_VAULT_ROUTE_LOCAL = 1,
  BF_VAULT_ROUTE_PEER_EXEC = 2,
  BF_VAULT_ROUTE_SENSITIVE_TICKET = 3
} bf_sec_vault_route_et;

typedef struct bf_sec_vault_grant
{
  char acGrantID[65];
  char acRefID[65];
  int64 i64BotID;
  char acCallerDeviceID[64];
  char acTargetDeviceID[64];
  char acUsageKind[32]; /* "*" | "browser_autofill" | "term_secret" | "vault_run" */
  char acScopePattern[256];
  char acMode[16]; /* "lease" | "once" | "always" */
  int64 i64ExpiresMs;
  int64 i64CreatedMs;
  int64 i64RevokedMs;
} bf_sec_vault_grant_st;

typedef struct bf_sec_vault_grant_req
{
  const char *pcRefID;
  int64 i64BotID;
  const char *pcCallerDeviceID;
  const char *pcTargetDeviceID;
  const char *pcUsageKind;
  const char *pcScopePattern;
  const char *pcMode;
  int64 i64ExpiresMs;
} bf_sec_vault_grant_req_st;

int gate_vault_grant_list(dm_in const char *pcRefIDOpt, dm_in int64 i64BotIDOpt,
                          dm_in bool_t bIncludeRevoked, dm_out bf_sec_vault_grant_st *pastOut,
                          dm_in uint32 u32Cap, dm_out uint32 *pu32CountOut);
int gate_vault_grant_set(dm_in const bf_sec_vault_grant_req_st *pstReq, dm_out char *pcGrantIDOut,
                         dm_in size_t uCap);
int gate_vault_grant_revoke(dm_in const char *pcGrantID);
bool_t gate_vault_grant_check_consume(dm_in const char *pcRefID, dm_in int64 i64BotID,
                                      dm_in const char *pcCallerDev, dm_in const char *pcTargetDev,
                                      dm_in const char *pcUsageKind, dm_in const char *pcScope,
                                      dm_in int64 i64NowMs, dm_out char *pcGrantIDOut,
                                      dm_in size_t uGrantCap);
bool_t gate_vault_grant_peek_lease(dm_in const char *pcRefID, dm_in int64 i64BotID,
                                   dm_in const char *pcCallerDev, dm_in const char *pcTargetDev,
                                   dm_in const char *pcUsageKind, dm_in const char *pcScope,
                                   dm_in int64 i64NowMs, dm_out bf_sec_vault_grant_st *pstOut);
bf_sec_vault_route_et gate_vault_grant_decide_route(
    dm_in const char *pcRefID, dm_in int64 i64BotID, dm_in const char *pcCallerDev,
    dm_in const char *pcTargetDev, dm_in const char *pcUsageKind, dm_in const char *pcScope,
    dm_in int64 i64NowMs, dm_out char *pcOwnerDevOut, dm_in size_t uOwnerCap);

/* ======================== BF-683: 流式多编码擦除器与 4623 sec.vault.run ========================
 */

#define BF_VAULT_SCRUB_TOKEN "[REDACTED_VAULT_SECRET]"
#define BF_VAULT_RUN_INJECT_MAX 16u
#define BF_VAULT_RUN_ARGS_MAX 64u

typedef struct bf_vault_scrub_needle
{
  char *pcPat;
  size_t uPatLen;
  bool_t bUrlCaseInsensitive;
} bf_vault_scrub_needle_st;

typedef struct bf_vault_scrubber
{
  bf_vault_scrub_needle_st *pstNeedles;
  uint32 u32NeedleCount;
  uint32 u32NeedleCap;
  size_t uMaxNeedleLen;
  char *pcTail;
  size_t uTailCap;
  size_t uTailLen;
  uint32 u32HitCount;
} bf_vault_scrubber_st;

int bf_vault_scrubber_init(dm_out bf_vault_scrubber_st *pstS, dm_in const char *pcSecret,
                           dm_in size_t uSecretLen);
int bf_vault_scrubber_add(dm_io bf_vault_scrubber_st *pstS, dm_in const char *pcSecret,
                          dm_in size_t uSecretLen);
int bf_vault_scrubber_feed(dm_io bf_vault_scrubber_st *pstS, dm_in const char *pcChunk,
                           dm_in size_t uChunkLen, dm_io bf_jbuf_st *pstOut);
int bf_vault_scrubber_feed_prefix_hold(dm_io bf_vault_scrubber_st *pstS, dm_in const char *pcChunk,
                                       dm_in size_t uChunkLen, dm_io bf_jbuf_st *pstOut);
int bf_vault_scrubber_flush(dm_io bf_vault_scrubber_st *pstS, dm_io bf_jbuf_st *pstOut);
void bf_vault_scrubber_fini(dm_io bf_vault_scrubber_st *pstS);

typedef struct bf_vault_run_inject
{
  char acEnvName[64];
  char acRefID[65];
  bool_t bAsFile; /* DM_TRUE=@file(:0600), DM_FALSE=@env */
} bf_vault_run_inject_st;

typedef struct bf_vault_run_req
{
  int64 i64ProjID;
  int64 i64BotID;
  bool_t bSkipGrantCheck; /* 人类 UI/CLI 直调或卡片已放行后置 DM_TRUE */
  const char *pcRefID;
  const bf_vault_run_inject_st *pastInjects;
  uint32 u32InjectCount;
  const char *pcExe;
  const char *const *ppcArgs;
  uint32 u32ArgCount;
  const char *pcCwd;
  uint32 u32TimeoutMs;
  /* BF-660 Path-2 可选 0x04 一次性跨机密文信封（内存解密，0 本地持久落盘） */
  uint8 u8TicketFrameFlag;
  uint8 *pu8TicketEnv;
  size_t uTicketEnvLen;
} bf_vault_run_req_st;

typedef struct bf_vault_run_res
{
  int iExitCode;
  bool_t bTimedOut;
  uint32 u32RedactedHits;
  char *pcOutput;
  size_t uOutputLen;
} bf_vault_run_res_st;

typedef void (*bf_vault_run_done_cb)(dm_in int iRc, dm_io bf_vault_run_res_st *pstRes,
                                     dm_io void *pvUser);

void gate_vault_run_exe_basename_lower(dm_in const char *pcExe, dm_out char *pcOut,
                                       dm_in size_t uCap);
bool_t gate_vault_run_cmd_allowed(dm_in const char *pcExe, dm_in const char *const *ppcArgs,
                                  dm_in uint32 u32ArgCount);
int gate_vault_run_exec_async(dm_in const bf_vault_run_req_st *pstReq,
                              dm_in bf_vault_run_done_cb pfDone, dm_io void *pvUser);
uint32 gate_vault_run_sweep_orphan_tmp(dm_in const char *pcDataDirOpt);

/* ======================== BF-750: 运行期交互密码箱授权卡状态机 ======================== */

#define BF_VAULT_APPROVAL_WAIT_MAX 32u
#define BF_VAULT_APPROVAL_TIMEOUT_MS 120000u

typedef enum bf_vault_card_decision
{
  BF_VAULT_DEC_DENY = 0,
  BF_VAULT_DEC_ALLOW_ONCE = 1,
  BF_VAULT_DEC_ALLOW_BOT = 2
} bf_vault_card_decision_et;

#define BF_VAULT_DEC_ALLOW_30M BF_VAULT_DEC_ALLOW_BOT

typedef void (*bf_vault_wait_resume_cb)(dm_in int iRc, dm_in bf_vault_card_decision_et eDecision,
                                        dm_in const char *pcGrantIDOpt, dm_io void *pvUser);

typedef struct bf_vault_card_req
{
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  const char *pcBotName;
  const char *pcRefID;
  const char *pcUsageKind;
  const char *pcScopePattern;
  const char *pcTargetDevID;
  uint64 u64McpConnID;
  int64 i64NowMs;
  bool_t bPreRequest;
  const char *pcReason;
} bf_vault_card_req_st;

int gate_vault_card_request(dm_in const bf_vault_card_req_st *pstReq,
                            dm_in bf_vault_wait_resume_cb pfResume, dm_io void *pvUser,
                            dm_out char *pcTodoIDOut, dm_in size_t uTodoCap);
void gate_vault_card_on_answered(dm_in const char *pcTodoID, dm_in const char *pcAction);
void gate_vault_card_cancel_conn(dm_in uint64 u64McpConnID);
void gate_vault_card_cancel_all(void);
uint32 gate_vault_card_sweep_timeouts(dm_in int64 i64NowMs);
uint32 gate_vault_card_active_count(void);

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_SEC_EXT_H */
