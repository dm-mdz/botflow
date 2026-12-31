/**
 ******************************************************************************
 * @file    bf_svc_sec_priv.h
 * @brief   M4 审批与安全服务内部桥接声明（仅供 src/svc/sec/ 模块内部复用）。
 ******************************************************************************
 */
#ifndef BF_SVC_SEC_PRIV_H
#define BF_SVC_SEC_PRIV_H

#include "bf_svc_sec_ext.h"
#include "common/bf_common_util.h"
#include <dm/db.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_SEC_OPT_CAP 16384u
#define BF_SEC_ID_CAP 65u
#define BF_SEC_STR_CAP 512u

typedef enum bf_sec_todo_st
{
  BF_SEC_TODO_ST_EMPTY = 0,
  BF_SEC_TODO_ST_PENDING = 1,
  BF_SEC_TODO_ST_ANSWERED = 2,
  BF_SEC_TODO_ST_CANCELLED = 3,
  BF_SEC_TODO_ST_EXPIRED = 4
} bf_sec_todo_st_et;

typedef struct bf_sec_todo_slot
{
  bf_sec_todo_st_et eState;
  bf_sec_todo_kind_et eKind;
  char acKind[32];
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TurnID;
  char acTurnUID[128];
  uint32 u32ReplyLinkID;
  int64 i64CreatedMs;
  int64 i64ExpireMs;
  char acTodoID[BF_SEC_ID_CAP];
  char acTitle[192];
  char acDetailInline[512];
  char *pcDetailHeap;
  char acScopeRaw[BF_SEC_STR_CAP];
  char acOriginDeviceID[64];
  bf_sec_scope_norm_st stNorm;
} bf_sec_todo_slot_st;

typedef struct bf_sec_mgr
{
  bool_t bInited;
  bf_svc_sec_hooks_st stHooks;
  char acDataDir[512];
  char acLocalDeviceID[64];
  uint64 u64TodoSeq;
  bf_sec_todo_slot_st astTodos[BF_SEC_TODO_MAX];
} bf_sec_mgr_st;

extern bf_sec_mgr_st g_stSecMgr;

const char *sec__slot_kind_str(dm_in const bf_sec_todo_slot_st *pstT);
bf_sec_todo_kind_et sec__todo_kind_parse(dm_in const char *pcKind);
const char *sec__todo_state_str(dm_in bf_sec_todo_st_et eState);
bf_sec_todo_slot_st *sec__todo_find(dm_in const char *pcTodoID);

char *sec__dup_capped(dm_in const char *pcSrc, dm_in size_t uCap);
void sec__free_str(dm_io char **ppcStr);
void sec__slot_detail_set(dm_io char **ppcHeap, dm_out char *pcInline, dm_in size_t uInlineCap,
                          dm_in const char *pcSrc);
const char *sec__slot_detail_get(dm_in const char *pcHeap, dm_in const char *pcInline);
void sec__bytes_to_hex(dm_in const uint8 *pu8In, dm_in size_t uLen, dm_out char *pcOut);
bool_t sec__hex_to_bytes(dm_in const char *pcHex, dm_out uint8 *pu8Out, dm_in size_t uOutBytes);

const bf_svc_sec_hooks_st *sec__hooks_get(void);
bool_t sec__is_inited(void);
const char *sec__local_device_id(void);

/* 策略/授权/代审批/令牌子模块内部桥接（bf_svc_gate_policy.c） */
void sec__policy_init(void);
void sec__policy_fini(void);
void sec__grant_cache_upsert(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in const char *pcTool,
                             dm_in const char *pcPattern);
void sec__delegate_cache_upsert(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                dm_in uint32 u32ScopeMask, dm_in bool_t bEnabled);
bool_t sec__delegate_check_mask(dm_in uint32 u32ScopeMask, dm_in bool_t bEnabled,
                                dm_in bf_sec_todo_kind_et eKind, dm_in bool_t bIsAlways,
                                dm_out int *piErrOut);
bool_t sec__delegate_check(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                           dm_in bf_sec_todo_kind_et eKind, dm_in bool_t bIsAlways,
                           dm_out int *piErrOut);

/* 保险箱子模块内部桥接（bf_svc_gate_vault.c / grant / card） */
int sec__vault_init(dm_in const char *pcDataDir, dm_in bool_t bIsolated);
void sec__vault_fini(void);
void sec__vault_sync_meta_upsert_mem(dm_in const char *pcRefID, dm_in const char *pcScope,
                                     dm_in const char *pcUsername, dm_in const char *pcNote,
                                     dm_in const char *pcOwnerDev, dm_in const char *pcSecretKind,
                                     dm_in const char *pcMetaJson, dm_in int64 i64UpdatedMs);
void sec__vault_sync_meta_delete_mem(dm_in const char *pcRefID);
const char *sec__vault_data_dir(void);
int sec__vault_grant_init(dm_in dm_db_st *pstDb);
void sec__vault_grant_fini(void);
int sec__vault_scrub_add_secret(dm_io bf_vault_scrubber_st *pstS, dm_in const char *pcSecret,
                                dm_in size_t uSecretLen);
void sec__vault_card_init(void);
void sec__vault_card_fini(void);
void sec__vault_run_secure_wipe_file(dm_in const char *pcPath, dm_in size_t uLen);
int sec__vault_run_authorize_all(dm_in const bf_vault_run_req_st *pstReq,
                                 dm_in const char *pcExeBase);

/* 过期待办 DB 批量扫描子模块内部桥接（bf_svc_sec_expire.c） */
void sec__emit_todo_push(dm_in const char *pcEvent, dm_in const char *pcTodoID,
                         dm_in const char *pcKind, dm_in const char *pcStatus,
                         dm_in int64 i64ProjID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                         dm_in const char *pcTitle, dm_in const char *pcAction);
void sec__emit_todo_push_ex(dm_in const char *pcEvent, dm_in const char *pcTodoID,
                            dm_in const char *pcKind, dm_in const char *pcStatus,
                            dm_in int64 i64ProjID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                            dm_in const char *pcTitle, dm_in const char *pcAction,
                            dm_in bool_t bRemoteOrigin);
uint32 sec__mark_slot_expired_by_id(dm_in const char *pcTodoID);
uint32 sec__mark_slot_cancelled_by_id(dm_in const char *pcTodoID);
void sec__submit_expire_batch_db(dm_in int64 i64NowMs);
void sec__expire_reset(void);
int sec__todo_cancel_cas(dm_in const char *pcTodoID, dm_in const char *pcNote);

typedef struct bf_sec_todo_sync_ev
{
  char acTodoID[64];
  char acKind[32];
  char acStatus[24];
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TurnID;
  char acTurnUID[128];
  char acTitle[192];
  char acScopeRaw[256];
  char *pcOptionsJson;
  char acOriginDeviceID[64];
  char acAction[32];
  char *pcAnswerJson;
  int64 i64CreatedMs;
} bf_sec_todo_sync_ev_st;

void sec__todo_apply_synced_mem(dm_in const bf_sec_todo_sync_ev_st *pstEv);
void sec__vault_sync_notify(dm_in const char *pcRefID, dm_in bool_t bDelete);
void sec__sync_prune_orphan_nonpending_db(dm_in dm_db_st *pstDb);
void sec__sync_register(void);
void sec__sync_fini(void);

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_SEC_PRIV_H */
