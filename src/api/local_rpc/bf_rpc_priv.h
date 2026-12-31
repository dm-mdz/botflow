/**
 ******************************************************************************
 * @file    bf_rpc_priv.h
 * @brief   L4 Local RPC 内部共享上下文、安全动态 JSON 缓冲与子分发器声明。
 ******************************************************************************
 */
#ifndef BF_RPC_PRIV_H
#define BF_RPC_PRIV_H

#include "api/local_rpc/bf_api_local_rpc.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_common_util.h"
#include "common/bf_jbuf.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/json.h>
#include <dm/link.h>
#include <dm/link_http.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <limits.h>
#include <stddef.h>
#include <stdint.h>

#define BF_RPC_MEM_TAG DM_MEM_TAG_SCENARIO
#define BF_RPC_LOG_RING_CAP 64u
#define BF_RPC_CONN_AUTH_CAP 128u
#define BF_RPC_WS_CONN_CAP 64u
#define BF_RPC_PEER_TERM_SUB_CONN_ID 0x7FFFF001ULL
#define BF_RPC_PEER_PUSH_SUB_CONN_ID 0x7FFFF002ULL
#ifndef BF_SEC_E_ACCOUNT_SWITCHING
#define BF_SEC_E_ACCOUNT_SWITCHING (-202019)
#endif

typedef enum bf__rpc_acct_switch_state
{
  BF_RPC_ACCT_READY = 0,
  BF_RPC_ACCT_SWITCHING = 1,
  BF_RPC_ACCT_LOCKED = 2
} bf__rpc_acct_switch_state_et;

typedef void (*bf_rpc_acct_exit_cb)(dm_in int iExitCode, dm_io void *pvUser);

typedef struct bf__rpc_log_ent
{
  int64 i64TsMs;
  char acLevel[16];
  char acMod[32];
  char acMsg[192];
} bf__rpc_log_ent_st;

typedef struct bf__rpc_outbound_proxy
{
  bool_t bConfigured;
  char acUrl[512];
  char acUser[128];
  char acSecretRefID[128];
  char acNoProxy[512];
  bool_t bHasPassword;
  int64 i64UpdatedMs;
} bf__rpc_outbound_proxy_st;

typedef enum bf__rpc_tok_kind
{
  BF_RPC_TOK_NONE = 0,
  BF_RPC_TOK_NOAUTH = 1,
  BF_RPC_TOK_LOCAL = 2,
  BF_RPC_TOK_MOBILE = 3
} bf__rpc_tok_kind_et;

typedef struct bf__rpc_conn_auth
{
  bool_t bUsed;
  dm_conn_id_t u64ConnID;
  bool_t bAuthed;
  uint32 u32BoundRole;
  uint64 u64AuthEpoch;
} bf__rpc_conn_auth_st;

/* 内部连接/HTTP/WS 请求回调原型 */
typedef void (*bf__rpc_http_reply_cb)(dm_in int iStatus, dm_in const char *pcBody,
                                      dm_in size_t uLen, dm_io void *pvUser);
typedef void (*bf__rpc_ws_send_cb)(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcFrame,
                                   dm_in size_t uLen, dm_in bool_t bClosed, dm_io void *pvUser);

typedef struct bf__rpc_ws_conn
{
  bool_t bUsed;
  dm_conn_id_t u64ConnID;
  bool_t bAuthed;
  bool_t bServerClosing;
  uint32 u32Role;
  uint64 u64AuthEpoch;
  char acMobileDevID[64];
  bf__rpc_ws_send_cb pfSend;
  void *pvSendUser;
} bf__rpc_ws_conn_st;

typedef struct bf__rpc_ctx
{
  bool_t bInited;
  bf_api_local_rpc_opt_st stOpt;
  char acLocalDeviceID[64];
  char acLogFilePath[512];
  char acDataDir[512];
  char acBootID[33];
  char acAuthToken[128];
  bool_t bHasAuthToken;
  bool_t bHttpRegistered;
  bool_t bIpcPublished;
  bf__rpc_outbound_proxy_st stOutboundProxy;
  bf__rpc_log_ent_st astLogRing[BF_RPC_LOG_RING_CAP];
  uint32 u32LogHead;
  uint32 u32LogCount;
  bf__rpc_conn_auth_st astConnAuth[BF_RPC_CONN_AUTH_CAP];
  bf__rpc_ws_conn_st astWsConns[BF_RPC_WS_CONN_CAP];
  uint64 u64WsPushSeq;
  bool_t bWsKaArmed;
  bool_t bSchedHeld;
  uint32 u32WsKaEpoch;
  uint64 u64WsPushSendFail;
  uint64 u64WsAbnormalClose;
  uint64 u64WsKeepaliveDrops;
  bf__rpc_acct_switch_state_et eAcctSwitchState;
  uint64 u64AuthEpoch;
  char acRootDataDir[512];
  bf_rpc_acct_exit_cb pfAcctExitHook;
  void *pvAcctExitUser;
} bf__rpc_ctx_st;

extern bf__rpc_ctx_st g_stLocalRpc;

/* 统一异步分发包装辅助 */
typedef struct bf__rpc_async_wrap
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
  int64 i64Aux1;
  int64 i64Aux2;
  char acAux[128];
} bf__rpc_async_wrap_st;

/* 安全的 DM 标签动态字符串缓冲（基于 common/bf_jbuf.h，零裸 malloc/free） */
void bf__jbuf_init(dm_out bf_jbuf_st *pstB, dm_in size_t uInitCap);
void bf__jbuf_fini(dm_io bf_jbuf_st *pstB);
void bf__jbuf_append_n(dm_io bf_jbuf_st *pstB, dm_in const char *pcData, dm_in size_t uLen);
void bf__jbuf_append(dm_io bf_jbuf_st *pstB, dm_in const char *pcStr);
void bf__jbuf_append_i64(dm_io bf_jbuf_st *pstB, dm_in int64 i64Val);
void bf__jbuf_append_u64(dm_io bf_jbuf_st *pstB, dm_in uint64 u64Val);
void bf__jbuf_append_f64(dm_io bf_jbuf_st *pstB, dm_in double dVal);
void bf__jbuf_append_bool(dm_io bf_jbuf_st *pstB, dm_in bool_t bVal);
void bf__jbuf_append_jstr(dm_io bf_jbuf_st *pstB, dm_in const char *pcStr);
void bf__jbuf_kv_str(dm_io bf_jbuf_st *pstB, dm_in bool_t bComma, dm_in const char *pcKey,
                     dm_in const char *pcVal);
void bf__jbuf_kv_i64(dm_io bf_jbuf_st *pstB, dm_in bool_t bComma, dm_in const char *pcKey,
                     dm_in int64 i64Val);
void bf__jbuf_kv_u64(dm_io bf_jbuf_st *pstB, dm_in bool_t bComma, dm_in const char *pcKey,
                     dm_in uint64 u64Val);
void bf__jbuf_kv_bool(dm_io bf_jbuf_st *pstB, dm_in bool_t bComma, dm_in const char *pcKey,
                      dm_in bool_t bVal);
void bf__jbuf_kv_raw(dm_io bf_jbuf_st *pstB, dm_in bool_t bComma, dm_in const char *pcKey,
                     dm_in const char *pcRawJson);

void bf__rpc_emit_done(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser, dm_in int iRc,
                       dm_in const char *pcJson, dm_in size_t uLen);
void bf__rpc_emit_jbuf(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser, dm_in int iRc,
                       dm_io bf_jbuf_st *pstB);
void bf__rpc_emit_ok(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
void bf__rpc_emit_err(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser, dm_in int iErr,
                      dm_in const char *pcMsgOpt);
void bf__rpc_log_append(dm_in const char *pcLevel, dm_in const char *pcMod,
                        dm_in const char *pcMsg);

/* 解析非敏感 JSON 请求（空串视为 "{}"） */
dm_json_doc_t *bf__rpc_parse_json(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                  dm_out int *piErr);

/* 基于已解析 JSON AST（RFC 6901 Pointer）的顶层字段存在性判定，杜绝裸字节子串误判 */
static inline bool_t bf__json_has_str(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr)
{
  return (NULL != dm_json_str(pstRoot, pcPtr, NULL)) ? DM_TRUE : DM_FALSE;
}

static inline bool_t bf__json_has_bool(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr)
{
  return (dm_json_bool(pstRoot, pcPtr, DM_FALSE) == dm_json_bool(pstRoot, pcPtr, DM_TRUE))
             ? DM_TRUE
             : DM_FALSE;
}

static inline bool_t bf__json_has_int(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr)
{
  return (dm_json_int(pstRoot, pcPtr, INT64_MIN) == dm_json_int(pstRoot, pcPtr, INT64_MAX))
             ? DM_TRUE
             : DM_FALSE;
}

static inline bool_t bf__json_has_u64(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr)
{
  return (dm_json_u64(pstRoot, pcPtr, 0u) == dm_json_u64(pstRoot, pcPtr, 1u)) ? DM_TRUE : DM_FALSE;
}

static inline bool_t bf__json_has_key(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr)
{
  if ((DM_TRUE == bf__json_has_str(pstRoot, pcPtr)) ||
      (DM_TRUE == bf__json_has_bool(pstRoot, pcPtr)) ||
      (DM_TRUE == bf__json_has_int(pstRoot, pcPtr)) ||
      (DM_TRUE == bf__json_has_u64(pstRoot, pcPtr)) ||
      (dm_json_double(pstRoot, pcPtr, 0.0) == dm_json_double(pstRoot, pcPtr, 1.0)))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

/* 单比特合法角色强校验（杜绝多角色位图伪造） */
static inline bool_t bf__rpc_role_is_valid_single(dm_in uint32 u32Role)
{
  const uint32 u32All =
      DM_ROLE_UI | DM_ROLE_SHELL | DM_ROLE_CLI | DM_ROLE_DIAG | DM_ROLE_PEER | DM_ROLE_MOBILE;
  if ((0u == u32Role) || (0u != (u32Role & ~u32All)) || (0u != (u32Role & (u32Role - 1u))))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

/* 内部连接/HTTP/WS 请求入口（支持正式传输层回调与单测直驱核验） */
int bf__rpc_ws_send_to_role(dm_in uint32 u32RoleMask, dm_in uint16 u16TopicID,
                            dm_in const void *pvJson, dm_in uint32 u32Len, dm_in bool_t bZeroBuf);

int bf__on_dm_link_req(void *pvArg);
void bf__on_http_rpc(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser);
void bf__on_http_rpc_sensitive(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser);
void bf__on_http_cluster_peer_info(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser);
void bf__on_ws_msg(dm_in dm_conn_id_t u64ConnID, dm_in bool_t bBinary, dm_in const uint8 *pu8Data,
                   dm_in uint32 u32Len, dm_io void *pvUser);
void bf__on_ws_close(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16Code, dm_io void *pvUser);
int bf__rpc_push_send_ws(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                         dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser);
void bf__on_dm_link_conn_ev(dm_in dm_link_conn_ev_et eEv, dm_in dm_conn_id_t u64ConnID,
                            dm_in int iErr, dm_io void *pvUser);
int bf__rpc_handle_link_msg(dm_io dm_link_msg_st *pstMsg, dm_in bf_api_rpc_done_cb pfTestReply,
                            dm_io void *pvTestUser);
void bf__rpc_handle_http_req(dm_in const dm_http_req_st *pstReq,
                             dm_in bf__rpc_http_reply_cb pfTestReply, dm_io void *pvTestUser);
void bf__rpc_handle_ws_msg(dm_in dm_conn_id_t u64ConnID, dm_in bool_t bBinary, dm_io uint8 *pu8Data,
                           dm_in uint32 u32Len, dm_in bf__rpc_ws_send_cb pfTestSend,
                           dm_io void *pvTestUser);
void bf__rpc_handle_ws_close(dm_in dm_conn_id_t u64ConnID);
void bf__rpc_ws_mark_closing(dm_in dm_conn_id_t u64ConnID);
void bf__rpc_ws_keepalive_sync(void);
void bf__rpc_ws_keepalive_fini(void);
int bf__ws_send_checked(dm_in const char *pcOp, dm_in dm_conn_id_t u64ConnID,
                        dm_in const char *pcData, dm_in size_t uLen);
bool_t bf__rpc_stream_enrich_array(dm_in const char *pcArr, dm_in size_t uLen,
                                   dm_io bf_jbuf_st *pstOut);
typedef void (*bf__rpc_stream_collect_cb)(dm_in const char *pcArrJson, dm_in size_t uArrLen,
                                          dm_io void *pvUser);
bool_t bf__rpc_stream_collect_all_async(dm_in const char *pcLocalSnap, dm_in size_t uLocalLen,
                                        dm_in bf__rpc_stream_collect_cb pfDone, dm_io void *pvUser);
void bf__rpc_conn_close_notify(dm_in dm_conn_id_t u64ConnID);
bf__rpc_conn_auth_st *bf__rpc_conn_find(dm_in dm_conn_id_t u64ConnID);
bool_t bf__rpc_conn_bind(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32Role);
uint32 bf__ws_parse_role(dm_in const char *pcRole);
const char *bf__rpc_role_name(dm_in uint32 u32Role);
bf__rpc_tok_kind_et bf__rpc_classify_auth_token(dm_in const char *pcCandidate);
bf__rpc_tok_kind_et bf__rpc_classify_auth_token_dev(dm_in const char *pcCandidate,
                                                    dm_out char *pcMobileDevOutOpt,
                                                    dm_in size_t uDevCap);
void bf__rpc_ws_mobile_track(dm_io bf__rpc_ws_conn_st *pstWs, dm_in const char *pcDevID);
void bf__rpc_ws_mobile_untrack(dm_io bf__rpc_ws_conn_st *pstWs);
bf__rpc_tok_kind_et bf__rpc_http_classify_req(dm_in const dm_http_req_st *pstReq,
                                              dm_out bool_t *pbHasAuthHdrOut);
int bf__rpc_resolve_hello_role(dm_in const char *pcTransport, dm_in dm_conn_id_t u64ConnID,
                               dm_in bf__rpc_tok_kind_et eTokKind, dm_in uint32 u32ClaimedRole,
                               dm_in bool_t bAllowLegacyUiClamp, dm_out uint32 *pu32BoundOut);
void bf__rpc_sec_deny_log(dm_in const char *pcOp, dm_in int iRc, dm_in const char *pcTransport,
                          dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                          dm_in dm_conn_id_t u64ConnID, dm_in const char *pcReason);
int bf__rpc_http_resolve_role(dm_in const dm_http_req_st *pstReq, dm_in uint32 u32LinkID,
                              dm_in bool_t bIsHello, dm_in bool_t bIsPing,
                              dm_in bf__rpc_tok_kind_et eHdrTok, dm_in bool_t bHasAuthHdr,
                              dm_in bf__rpc_tok_kind_et eBodyTok, dm_in uint32 u32ClaimedRole,
                              dm_in const bf__rpc_conn_auth_st *pstEnt, dm_out uint32 *pu32RoleOut,
                              dm_out int *piHttpStatusOut, dm_out const char **ppcErrMsgOut);
int bf__rpc_link_resolve_hello(dm_in const dm_link_msg_st *pstMsg, dm_in uint32 u32LinkID,
                               dm_in const bf__rpc_conn_auth_st *pstEnt, dm_out uint32 *pu32RoleOut,
                               dm_out const char **ppcErrMsgOut);
int bf__rpc_ws_resolve_hello(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32LinkID,
                             dm_in const bf__rpc_ws_conn_st *pstWs,
                             dm_in bf__rpc_tok_kind_et eHelloTok, dm_in uint32 u32ClaimedRole,
                             dm_out uint32 *pu32BoundRoleOut, dm_out const char **ppcErrJsonOut);
int bf__rpc_ipc_listen_and_publish(dm_in const char *pcIpcPath);
void bf__rpc_ipc_cleanup_files(void);
bool_t bf__rpc_host_is_loopback(dm_in const char *pcHost);
bool_t bf__rpc_http_origin_is_allowed(dm_in const char *pcOrigin);
#define BF_RPC_CORS_HDR_CAP 4u
uint32 bf__rpc_http_append_cors_hdrs(dm_in const char *pcOrigin, dm_out dm_http_hdr_kv_st *pastHdrs,
                                     dm_in uint32 u32Cap);
int bf__rpc_http_reply_cors(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcOrigin,
                            dm_in int iStatus, dm_in const char *pcBaseCt, dm_in const void *pvBody,
                            dm_in uint32 u32Len);
int bf__json_extract_top_obj_key(dm_in const char *pcJson, dm_in size_t uLen,
                                 dm_in const char *pcKey, dm_out const char **ppcOut,
                                 dm_out size_t *puOutLen, dm_out bool_t *pbFound);

/* 子分发器入口 */
int bf__rpc_dispatch_sensitive(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                               dm_in const char *pcReqJson, dm_in size_t uReqLen,
                               dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_dispatch_core(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                          dm_in const char *pcReqJson, dm_in size_t uReqLen,
                          dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_handle_acct_env_check(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_handle_proc_sec(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                            dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                            dm_io void *pvUser);
typedef int (*bf__rpc_catalog_local_fn)(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                        dm_in uint32 u32LinkID, dm_in bf_api_rpc_done_cb pfDone,
                                        dm_io void *pvUser);
bool_t bf__rpc_has_any_local_runtime_model(void);
bool_t bf__rpc_try_proxy_catalog_from_primary(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                              dm_in uint32 u32LinkID,
                                              dm_in const dm_json_val_t *pstRoot,
                                              dm_in bf__rpc_catalog_local_fn pfFallbackLocal,
                                              dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_handle_acct_catalog(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                                dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                                dm_io void *pvUser);
int bf__rpc_handle_cluster(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                           dm_in const char *pcReqJson, dm_in size_t uReqLen,
                           dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                           dm_io void *pvUser);
int bf__rpc_dispatch_biz(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                         dm_in const char *pcReqJson, dm_in size_t uReqLen,
                         dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_dispatch_task(dm_in uint32 u32LinkID, dm_in const char *pcReqJson, dm_in size_t uReqLen,
                          dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                          dm_io void *pvUser);
int bf__rpc_dispatch_task_decision(dm_in uint32 u32LinkID, dm_in const dm_json_val_t *pstRoot,
                                   dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_dispatch_chat_snapshot(dm_in const dm_json_val_t *pstRoot,
                                   dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_dispatch_tool_cluster(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                                  dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                  dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_dispatch_chat_stream(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                                 dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                 dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_dispatch_chat_sess(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                               dm_in const char *pcReqJson, dm_in size_t uReqLen,
                               dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_dispatch_voice(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                           dm_in const char *pcReqJson, dm_in size_t uReqLen,
                           dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
void bf__rpc_voice_fini(void);
int bf__rpc_handle_tool_diag_harness(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                                     dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_handle_dev_probe_vendor(dm_in const dm_json_val_t *pstRoot,
                                    dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_handle_dev_diag_topology(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_handle_dev_turn_cancel(dm_in const dm_json_val_t *pstRoot,
                                   dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_handle_dev_turn_steer(dm_in const dm_json_val_t *pstRoot,
                                  dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_handle_dev_sync_oplog_pull(dm_in const dm_json_val_t *pstRoot,
                                       dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_handle_dev_sec_todo_proxy_open(dm_in const dm_json_val_t *pstRoot,
                                           dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_handle_dev_sec_todo_proxy_answer(dm_in const dm_json_val_t *pstRoot,
                                             dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_handle_dev_turn_reconcile(dm_in const dm_json_val_t *pstRoot,
                                      dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_handle_acct_quota(dm_in uint32 u32LinkID, dm_in const dm_json_val_t *pstRoot,
                              dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_handle_acct_usage_query(dm_in const dm_json_val_t *pstRoot,
                                    dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_handle_dm_log_recent(dm_in const dm_json_val_t *pstRoot,
                                 dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_handle_tool_git(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                            dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                            dm_io void *pvUser);
int bf__rpc_handle_tool_preview_token(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                                      dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
void bf__rpc_emit_term_open_err(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser, dm_in int iRc,
                                dm_in int64 i64ProjID, dm_in const char *pcCwd);
void bf__rpc_append_display_session_json(dm_io bf_jbuf_st *pstB);
void bf__on_http_file_preview(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser);
int bf__json_extract_top_params(dm_in const char *pcJson, dm_in size_t uLen,
                                dm_out const char **ppcOut, dm_out size_t *puOutLen);
void bf__rpc_http_send_cors_json(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcCorsOrigin,
                                 dm_in bf__rpc_http_reply_cb pfTestReply, dm_io void *pvTestUser,
                                 dm_in int iStatus, dm_in const char *pcBody, dm_in size_t uLen);
void bf__rpc_http_reply_err_cors(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcCorsOrigin,
                                 dm_in bf__rpc_http_reply_cb pfTestReply, dm_io void *pvTestUser,
                                 dm_in int iStatus, dm_in int iErr, dm_in const char *pcMsg);
bool_t bf__rpc_http_handle_enroll_special(dm_in const dm_http_req_st *pstReq, dm_in bool_t bAuthed,
                                          dm_in int64 i64EnvID, dm_in const char *pcCorsOrigin,
                                          dm_in bf__rpc_http_reply_cb pfTestReply,
                                          dm_io void *pvTestUser);
bool_t bf__rpc_verify_auth_token(dm_in const char *pcCandidate);
bool_t bf__rpc_http_check_auth_req(dm_in const dm_http_req_st *pstReq);
bool_t bf__rpc_http_try_mobile_logout(dm_in const dm_http_req_st *pstReq,
                                      dm_in const char *pcBodyJson, dm_in size_t uBodyLen);
int bf__on_http_upload_head(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser,
                            dm_out void **ppvStreamCtx);
int bf__on_http_upload_chunk(dm_io void *pvStreamCtx, dm_in const uint8 *pu8Data,
                             dm_in uint32 u32Len);
void bf__on_http_upload_end(dm_io void *pvStreamCtx, dm_in int iRc);
void bf__rpc_blob_put_buffer_and_index(dm_in const uint8 *pu8Data, dm_in size_t uLen,
                                       dm_in const char *pcMime, dm_out bool_t *pbDedupOut);
void bf__rpc_attach_meta_submit(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                dm_in const char *pcFilePath, dm_in const char *pcSha256,
                                dm_in const char *pcMime, dm_in int64 i64SizeBytes);
void bf__rpc_index_msg_attachments(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                   dm_in const char *pcAttachmentsJson);

/* P0-13: CUA 按需录屏流 + 浏览器 CDP/Autofill 双向桥接 */
const char *bf__rpc_cua_capture_err_msg(dm_in const char *pcPlatform, dm_in int iRc);
char *bf__rpc_cua_encode_frame_data_url(dm_in const uint8 *pu8Raw, dm_in size_t uRawLen,
                                        dm_in const char *pcMimeOpt, dm_out uint32 *pu32WOut,
                                        dm_out uint32 *pu32HOut);
void bf__rpc_cua_stream_stop_internal(dm_in bool_t bEmitState);
bool_t bf__rpc_cua_has_local_sub(void);
void bf__rpc_cua_set_peer_caller(dm_in const char *pcSrcPeerID);
const char *bf__rpc_cua_get_peer_caller(void);
bool_t bf__rpc_handle_cua_stream_action(dm_in const dm_json_val_t *pstRoot,
                                        dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                        dm_out int *piRcOut);
int bf__rpc_handle_cua_action(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                              dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_handle_tool_browser_cdp(dm_in uint32 u32Role, dm_in const char *pcReqJson,
                                    dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                    dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_handle_tool_browser_act(dm_in uint32 u32Role, dm_in const char *pcReqJson,
                                    dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                    dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_handle_tool_browser_takeover_resolve(dm_in const dm_json_val_t *pstRoot,
                                                 dm_in bf_api_rpc_done_cb pfDone,
                                                 dm_io void *pvUser);
void bf__rpc_browser_mobile_reset(void);
bool_t bf__rpc_browser_cdp_method_allowed(dm_in const char *pcMethod);
int bf__rpc_browser_act_validate(dm_in const char *pcAction, dm_in const char *pcUrlOpt,
                                 dm_in const dm_json_val_t *pstRoot);
int bf__rpc_browser_mobile_guard(dm_in int64 i64ProjID, dm_in const char *pcOp,
                                 dm_in const char *pcUrlOpt, dm_in const dm_json_val_t *pstRoot,
                                 dm_in size_t uReqLen);
int bf__rpc_browser_mobile_reply_guard(dm_in bool_t bIsMobile, dm_in const dm_json_val_t *pstRoot,
                                       dm_in const char *pcResRaw, dm_in size_t uResLen);
bool_t bf__rpc_try_proxy_browser(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                                 dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                 dm_in const dm_json_val_t *pstRoot,
                                 dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                 dm_out int *piRcOut);
int bf__rpc_browser_autofill_bridge_emit(dm_in int64 i64ProjID, dm_in const char *pcExpOrigin,
                                         dm_in const char *pcSelectorOpt,
                                         dm_in const char *pcSecret, dm_in bool_t bAwaitBridge,
                                         dm_in uint32 u32TimeoutMs, dm_in bf_api_rpc_done_cb pfDone,
                                         dm_io void *pvUser);
void bf__rpc_browser_append_acl_rules(dm_io bf_jbuf_st *pstB, dm_in const void *pvRules,
                                      dm_in uint32 u32Count);
void bf__rpc_browser_acl_sync_push(dm_in int64 i64ProjID, dm_in const void *pvRules,
                                   dm_in uint32 u32Count);
void bf__rpc_cua_browser_fini(void);

/* BF-337 / BF-680: Channel 2 (BF_CHAN_ID_RPC) 跨机透明代理转发与 L4 通用转发模板 */
typedef struct bf_rpc_fwd_opt
{
  const char *pcTargetDevOpt; /* NULL/"" => route via bf_svc_sync_rpc_call_primary */
  uint32 u32LinkID;
  uint8 u8FrameFlags;    /* preserves DM_FRAME_F_SENSITIVE when needed */
  const char *pcReqJson; /* NULL => "{}" */
  size_t uReqLen;
  uint32 u32TimeoutMs;         /* 0 => BF_RPC_PEER_TIMEOUT_MS (12000ms) */
  const char *pcErrMsgOpt;     /* default "remote peer rpc failed" */
  const char *pcOfflineMsgOpt; /* optional message when iOfflineErrOpt triggers */
  int iOfflineErrOpt; /* 0=raw iRc; e.g. BF_CLUSTER_E_DEVICE_OFFLINE or BF_CHAT_E_EXEC_OFFLINE */
  int iAsyncTransportErrOpt; /* 0=raw iRc on async/non-offline sync err; !=0 maps both */
} bf_rpc_fwd_opt_st;

int bf__rpc_proxy_forward(dm_in const bf_rpc_fwd_opt_st *pstOpt, dm_in bf_api_rpc_done_cb pfDone,
                          dm_io void *pvUser);

bool_t bf__rpc_try_proxy_todo_answer(dm_in const dm_json_val_t *pstRoot,
                                     dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                     dm_out int *piRcOut);
bool_t bf__rpc_try_proxy_decision_answer(dm_in const dm_json_val_t *pstRoot,
                                         dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                         dm_out int *piRcOut);
bool_t bf__rpc_try_proxy_voice_asr(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                   dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                   dm_in size_t uReqLen, dm_in bf_api_rpc_done_cb pfDone,
                                   dm_io void *pvUser, dm_out int *piRcOut);
bool_t bf__rpc_try_proxy_tool_attach_save(dm_in uint32 u32Role, dm_in const char *pcReqJson,
                                          dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                          dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                          dm_out int *piRcOut);
bool_t bf__rpc_try_proxy_term(dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                              dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                              dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                              dm_out int *piRcOut);
bool_t bf__rpc_try_proxy_dev_tool_exec(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                       dm_in const dm_json_val_t *pstRoot,
                                       dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                       dm_out int *piRcOut);
bool_t bf__rpc_try_proxy_cua_action(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                    dm_in const dm_json_val_t *pstRoot,
                                    dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                    dm_out int *piRcOut);
bool_t bf__rpc_try_proxy_remote_policy(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                       dm_in const dm_json_val_t *pstRoot,
                                       dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                       dm_out int *piRcOut);
bool_t bf__rpc_try_proxy_remote_desk(dm_in uint32 u32Role, dm_in uint8 u8FrameFlags,
                                     dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                     dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                     dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                     dm_out int *piRcOut);
int bf__rpc_dispatch_remote_desk(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                                 dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                 dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
bool_t bf__rpc_try_proxy_cua_lease_release(dm_in uint32 u32Role, dm_in const char *pcReqJson,
                                           dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                           dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                           dm_out int *piRcOut);
bool_t bf__rpc_peer_proxy_find_proxy_term(dm_in const char *pcSrcPeerID,
                                          dm_in uint32 u32RemoteTermID,
                                          dm_out uint32 *pu32ProxyTermOut);
void bf__rpc_peer_proxy_remove_proxy_term(dm_in uint32 u32ProxyTermID);
void bf__rpc_peer_proxy_on_peer_lost(dm_in const char *pcPeerID);

/* BF-523: 跨机 CUA/PTY 推流隧道与断连清理 */
int bf__rpc_peer_stream_cua_sub_add(dm_in const char *pcPeerID);
void bf__rpc_peer_stream_cua_sub_remove(dm_in const char *pcPeerID);
uint32 bf__rpc_peer_stream_cua_sub_count(void);
uint64 bf__rpc_peer_stream_cua_dropped_count(void);
void bf__rpc_peer_stream_cua_flush_pending(void);
void bf__rpc_peer_stream_cua_broadcast(dm_in const uint8 *pu8Jpeg, dm_in size_t uLen,
                                       dm_in uint32 u32Seq, dm_in uint16 u16W, dm_in uint16 u16H,
                                       dm_in uint32 u32LatencyMs);
void bf__rpc_peer_stream_cua_state_broadcast(dm_in const char *pcStateJson, dm_in size_t uJsonLen);
void bf__rpc_peer_stream_term_sub_add(dm_in uint32 u32LocalTermID, dm_in const char *pcPeerID);
void bf__rpc_peer_stream_term_sub_remove_by_term(dm_in uint32 u32LocalTermID);
int bf__rpc_peer_stream_on_local_term_push(dm_in uint16 u16TopicID, dm_in const char *pcJson,
                                           dm_in uint32 u32Len);
void bf__rpc_peer_stream_on_sync_rx(dm_in const char *pcSrcPeerID, dm_in uint8 u8ChanID,
                                    dm_in uint16 u16SubOp, dm_in const uint8 *pu8Data,
                                    dm_in uint32 u32Len, dm_io void *pvUser);
void bf__rpc_peer_stream_on_peer_lost(dm_in const char *pcPeerID, dm_io void *pvUser);
void bf__rpc_peer_stream_fini(void);
void bf__rpc_peer_push_init(void);
void bf__rpc_peer_push_fini(void);
int bf__rpc_peer_push_on_local_emit(dm_in uint16 u16TopicID, dm_in const char *pcJson,
                                    dm_in uint32 u32Len);
void bf__rpc_peer_push_on_remote_rx(dm_in const char *pcSrcPeerID, dm_in uint16 u16TopicID,
                                    dm_in const char *pcJson, dm_in uint32 u32Len);
void bf__rpc_peer_push_on_peer_authed(dm_in const char *pcPeerID, dm_io void *pvUser);
void bf__rpc_peer_push_on_peer_lost(dm_in const char *pcPeerID);
int bf__rpc_handle_dev_turn_dispatch(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                     dm_in const dm_json_val_t *pstRoot,
                                     dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_handle_dev_node_update(dm_in const dm_json_val_t *pstRoot,
                                   dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
void bf__rpc_append_conv_telemetry(dm_io bf_jbuf_st *pstB, dm_in const void *pvTelemetry);
void bf__rpc_chat_on_msg_history_ex(dm_in int iRc, dm_in const void *pvMsgs, dm_in uint32 u32Count,
                                    dm_in bool_t bHasMore, dm_in const void *pvTelemetry,
                                    dm_io void *pvUser);
void bf__rpc_append_hidden_models_kv(dm_io bf_jbuf_st *pstB, dm_in const char *pcPrefix,
                                     dm_in const char *pcSuffix);
void bf__rpc_presence_enter_wait(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in int64 i64TurnID,
                                 dm_in const char *pcKind, dm_in const char *pcRefID);
void bf__rpc_presence_leave_wait(dm_in int64 i64BotID, dm_in const char *pcTodoID,
                                 dm_in const char *pcDecisionUID);
void bf__rpc_wake_todo_origin(dm_in const char *pcOriginDevOpt, dm_in const char *pcTodoID,
                              dm_in const char *pcAction, dm_in const char *pcAnswerJson,
                              dm_in const char *pcRefID, dm_in const char *pcNote,
                              dm_in bool_t bIsHuman, dm_in int64 i64ActorBotID);
int bf__rpc_h_sec_todo_answer(dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                              dm_io void *pvUser);
int bf__rpc_handle_dev_workspace_rpc(dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                     dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                     dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
void bf__rpc_peer_proxy_fini(void);
void bf__rpc_preview_proxy_reset_all(void);
void bf__rpc_preview_proxy_fini(void);
void bf__rpc_preview_proxy_on_peer_lost(dm_in const char *pcPeerID);
const char *bf__rpc_preview_extract_file_path(dm_in const dm_json_val_t *pstRoot);
bool_t bf__rpc_lb_proxy_is_loopback_req(dm_in const dm_json_val_t *pstRoot);
int bf__rpc_lb_proxy_mint_rpc(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                              dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_lb_proxy_handle_peer_rpc(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                                     dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
void bf__on_http_preview_proxy(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser);
void bf__rpc_lb_proxy_on_peer_lost(dm_in const char *pcPeerID);
void bf__rpc_lb_proxy_reset_all(void);
void bf__rpc_lb_proxy_fini(void);
bool_t bf__rpc_try_proxy_tool_preview_token(dm_in uint32 u32Role, dm_in const char *pcReqJson,
                                            dm_in size_t uReqLen,
                                            dm_in const dm_json_val_t *pstRoot,
                                            dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                            dm_out int *piRcOut);
bool_t bf__rpc_proxy_tool_preview_fallback(dm_in const char *pcTargetDevOpt,
                                           dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                           dm_in int64 i64ProjID, dm_in int64 i64TtlMsOpt,
                                           dm_in uint32 u32MaxUsesOpt,
                                           dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                           dm_out int *piRcOut);
void bf__rpc_on_blob_committed(dm_in const char *pcSha256Hex, dm_in const char *pcLocalPath,
                               dm_io void *pvUser);
void bf__prev_mint_local_and_emit(dm_in int64 i64ProjID, dm_in const char *pcPath,
                                  dm_in const char *pcSha, dm_in const char *pcMime,
                                  dm_in const char *pcName, dm_in int64 i64Size,
                                  dm_in int64 i64TtlMs, dm_in uint32 u32MaxUses,
                                  dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
struct bf_ws_proj_update_req;
void bf__rpc_parse_proj_update(dm_in const dm_json_val_t *pstRoot,
                               dm_out struct bf_ws_proj_update_req *pstReq);
struct bf_chat_bot;
void bf__chat_append_bot(dm_io bf_jbuf_st *pstB, dm_in const struct bf_chat_bot *pstBot);
int bf__rpc_dispatch_worker(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                            dm_in const char *pcReqJson, dm_in size_t uReqLen,
                            dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);

/* BF-693: 控制端插件 RPC/HTTP 反向代理 + 主设备真实 MCP/Skill 只读扫描 */
typedef struct bf__rpc_plugin_proxy_target
{
  char acPluginID[65];
  char acMode[16]; /* "static" | "loopback" */
  char acRootDir[512];
  char acEntry[256];
  uint16 u16Port;
  char acDaoToken[128];
} bf__rpc_plugin_proxy_target_st;

#define BF_PLUGIN_ENV_MAX 24u

typedef struct bf__rpc_plugin_env
{
  char *apcEntries[BF_PLUGIN_ENV_MAX];
  uint32 u32Count;
} bf__rpc_plugin_env_st;

void bf__rpc_plugin_init(void);
void bf__rpc_plugin_fini(void);
void bf__rpc_plugin_http_fini(void);
bool_t bf__rpc_plugin_resolve_exe(dm_in const char *pcCmd, dm_out char *pcOut, dm_in size_t uCap);
int bf__rpc_plugin_build_env(dm_in uint16 u16Port, dm_out bf__rpc_plugin_env_st *pstOut);
void bf__rpc_plugin_free_env(dm_io bf__rpc_plugin_env_st *pstEnv);
int bf__rpc_dispatch_plugin(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                            dm_in const char *pcReqJson, dm_in size_t uReqLen,
                            dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
bool_t bf__rpc_plugin_resolve_ticket(dm_in const char *pcTicket, dm_in const char *pcPluginID,
                                     dm_out bf__rpc_plugin_proxy_target_st *pstOut);
bool_t bf__rpc_plugin_resolve_direct(dm_in const char *pcPluginID,
                                     dm_out bf__rpc_plugin_proxy_target_st *pstOut);
void bf__on_http_plugin_proxy(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser);
int bf__rpc_dispatch_host_scan(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                               dm_in const char *pcReqJson, dm_in size_t uReqLen,
                               dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
int bf__rpc_host_scan_build_json(dm_in const char *pcHomeDir, dm_in const char *pcKind,
                                 dm_io bf_jbuf_st *pstOut);
int bf__rpc_dispatch_cua_mgr(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                             dm_in const char *pcReqJson, dm_in size_t uReqLen,
                             dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
bool_t bf__rpc_try_proxy_cua_mgr(dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                 dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                 dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                 dm_out int *piRcOut);

/* BF-836 T3-B2b: 会话隔离屏障、4624/6441..6444 编排与切换期清理钩子 */
void bf__rpc_session_iso_init(void);
void bf_rpc_session_set_root_dir(dm_in const char *pcRoot);
int bf__rpc_iso_mount_active_after_unlock(void);
void bf__rpc_iso_on_logout(void);
bool_t bf__rpc_session_is_switching(void);
uint64 bf__rpc_session_auth_epoch(void);
bool_t bf__rpc_session_stream_fenced(dm_in uint64 u64StartEpoch, dm_out int *piErrCodeOut,
                                     dm_out const char **ppcMsgOut);
void bf__rpc_conn_auth_clear_all(void);
uint32 bf__rpc_browser_abort_all_pending(void);
void bf__rpc_peer_browser_abort_all(void);
void bf__rpc_plugin_reset_all(void);
int bf__rpc_iso_account_list(dm_in uint32 u32Role, dm_in bf_api_rpc_done_cb pfDone,
                             dm_io void *pvUser);
int bf__rpc_iso_account_add(dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                            dm_io void *pvUser);
int bf__rpc_iso_account_switch(dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                               dm_io void *pvUser);
int bf__rpc_iso_account_remove(dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                               dm_io void *pvUser);
int bf__rpc_dispatch_account_sens(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                                  dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                  dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
void bf__rpc_append_acct_fields(dm_io bf_jbuf_st *pstB, dm_in bool_t bFull);

/* Train-3 W0: BF-870 bootstrap/dynamic/library/update dispatcher & BF-868 HTTP eval route */
int bf__rpc_dispatch_bootstrap(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                               dm_in const char *pcReqJson, dm_in size_t uReqLen,
                               dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);
void bf__on_http_ai_eval(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser);
void bf__rpc_on_simple_rc(dm_in int iRc, dm_io void *pvUser);

/* BF-1166: 文本/标记语言/SVG 预览响应头 UTF-8 charset 兜底与 CRLF 防注入 */
const char *bf__rpc_http_ensure_utf8_mime(dm_in const char *pcMime, dm_out char *pcOut,
                                          dm_in size_t uCap);

static inline void bf__rpc_local_dev_copy(dm_out char *pcOut, dm_in size_t uCap)
{
  bf_cluster_status_st stCl;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  pcOut[0] = '\0';
  memset(&stCl, 0, sizeof(stCl));
  if ((DM_OK == bf_cluster_status_get(&stCl)) && ('\0' != stCl.acLocalDeviceID[0]))
  {
    bf_str_copy(pcOut, uCap, stCl.acLocalDeviceID);
    return;
  }
  bf_str_copy(pcOut, uCap, g_stLocalRpc.acLocalDeviceID);
}

static inline bool_t bf__rpc_is_remote_dev(dm_in const char *pcDev)
{
  return ((NULL != pcDev) && ('\0' != pcDev[0]) && (0 != strcmp(pcDev, "local")) &&
          (0 != strcmp(pcDev, g_stLocalRpc.acLocalDeviceID)))
             ? DM_TRUE
             : DM_FALSE;
}

#endif /* BF_RPC_PRIV_H */
