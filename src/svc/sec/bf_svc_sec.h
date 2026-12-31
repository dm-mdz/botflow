/**
 ******************************************************************************
 * @file    bf_svc_sec.h
 * @brief   M4 审批与安全服务公开契约（统一待办总线、CAS 单赢者、高危黑名单与钥匙串零落盘）。
 ******************************************************************************
 */
#ifndef BF_SVC_SEC_H
#define BF_SVC_SEC_H

#include <dm/errno.h>
#include <dm/type.h>

#include "common/bf_sync_ref_resolver.h"

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_SEC_TOKEN_LEN 64u
#define BF_SEC_SECRET_MAX 4096u
#define BF_SEC_SECRET_LARGE_MAX 49152u
#define BF_SEC_TODO_MAX 256u
#define BF_SEC_TICKET_TTL_MS (5LL * 60LL * 1000LL)
#define BF_SEC_GENERAL_TODO_TTL_MS (10LL * 60LL * 1000LL)
#define BF_SEC_EXPIRE_SWEEP_MS 5000u
#define BF_SEC_TOKEN_GRACE_MS 60000ULL

#define BF_SEC_REPLY_LINK_ACP_PERM 1001u
#define BF_SEC_REPLY_LINK_MCP_TERM_WRITE 1002u
#define BF_SEC_REPLY_LINK_MCP_INTERACTION 1003u
#define BF_SEC_REPLY_LINK_MCP_ADMIN_OP 1004u
#define BF_SEC_REPLY_LINK_MCP_VAULT_CARD 1005u

#define BF_SEC_DELEGATE_ACP (1u << 0u)
#define BF_SEC_DELEGATE_MCP (1u << 1u)
#define BF_SEC_DELEGATE_NO_ALWAYS (1u << 2u)

typedef enum bf_sec_todo_kind
{
  BF_SEC_TODO_ACP_PERM = 1,
  BF_SEC_TODO_MCP_TOOL = 2,
  BF_SEC_TODO_ELICITATION = 3,
  BF_SEC_TODO_TAKEOVER = 4,
  BF_SEC_TODO_SECURE_INPUT = 5,
  BF_SEC_TODO_TASK_DECISION = 6,
  BF_SEC_TODO_VAULT_GRANT = 7
} bf_sec_todo_kind_et;

typedef struct bf_sec_scope_norm
{
  char acTool[128];
  char acPattern[128];
  bool_t bDangerous;
} bf_sec_scope_norm_st;

typedef struct bf_sec_todo_req
{
  bf_sec_todo_kind_et eKind;
  const char *pcKindStr; /* BF-402: 可选开放字符串 kind（非空时原样透传落表、推送与跨端同步） */
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TurnID;
  const char *pcTurnUID;
  const char *pcTitle;
  const char *pcScopePattern;
  const char *pcOptionsJson;
  const char *pcOriginDeviceID;
  void *pvOpaque;
  uint32 u32ReplyLinkID;
} bf_sec_todo_req_st;

typedef struct bf_sec_todo_cas_ans
{
  const char *pcTodoID;
  const char *pcAction;
  const char *pcAnswerJson;
  const char *pcRefID;
  const char *pcNote;
  bool_t bIsHuman;
  int64 i64ActorBotID;
} bf_sec_todo_cas_ans_st;

typedef struct bf_sec_token_info
{
  int64 i64ProjID;
  int64 i64BotID;
  uint64 u64IssuedMs;
} bf_sec_token_info_st;

typedef int (*bf_svc_sec_sync_cb)(dm_in const char *pcEntityType, dm_in const char *pcUid,
                                  dm_in const char *pcJsonOpt, dm_io void *pvUser);
typedef void (*bf_svc_sec_todo_reply_cb)(dm_in uint32 u32ReplyLinkID, dm_in const char *pcTodoID,
                                         dm_in const char *pcAction, dm_in const char *pcAnswerJson,
                                         dm_io void *pvUser);

typedef struct bf_svc_sec_hooks
{
  const char *pcDataDir;
  bool_t bIsolatedSecrets;
  bf_svc_sec_sync_cb pfSyncNotify;
  bf_svc_sec_todo_reply_cb pfTodoReply;
  void *pvUser;
} bf_svc_sec_hooks_st;

int bf_svc_sec_init(dm_in const bf_svc_sec_hooks_st *pstHooks);
void bf_svc_sec_fini(void);
void bf_svc_sec_set_ref_resolver(dm_in const bf_sync_ref_resolver_vtbl_st *pstVtbl);

int gate_todo_open(dm_in const bf_sec_todo_req_st *pstReq, dm_out char *pcTodoID,
                   dm_in size_t uCap);
int gate_todo_answer_cas(dm_in const bf_sec_todo_cas_ans_st *pstAns);
bool_t gate_todo_origin_get(dm_in const char *pcTodoID, dm_out char *pcOriginOut,
                            dm_in size_t uCap);
void bf_svc_sec_flush_synced_events(void);
bool_t gate_scope_normalize(dm_in const char *pcRaw, dm_out bf_sec_scope_norm_st *pstOut);
bool_t gate_grant_match(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in const char *pcRawCmd);
int gate_token_issue(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_out char *pcTok,
                     dm_in size_t uCap);
int gate_token_verify(dm_in const char *pcTok, dm_out bf_sec_token_info_st *pstOut);
int gate_vault_fetch_for_fill(dm_in const char *pcRefID, dm_out char *pcSecret, dm_in size_t uCap,
                              dm_out size_t *puLen);

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_SEC_H */
