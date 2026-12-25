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

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_SEC_EXT_H */
