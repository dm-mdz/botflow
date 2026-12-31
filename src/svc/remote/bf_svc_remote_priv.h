/**
 ******************************************************************************
 * @file    bf_svc_remote_priv.h
 * @brief   BF-652 Afar_C 远程桌面 L2 服务内部状态机、挂起槽、防重放环与 IPC 原型。
 ******************************************************************************
 */
#ifndef BF_SVC_REMOTE_PRIV_H
#define BF_SVC_REMOTE_PRIV_H

#include "bf_svc_remote.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"
#include "common/bf_jbuf.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"

#include <dm/crypto.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/proc_ext.h>

#define BF_REMOTE_IPC_PEND_NONE 0u
#define BF_REMOTE_IPC_PEND_OPEN 1u
#define BF_REMOTE_IPC_PEND_CLOSE 2u
#define BF_REMOTE_IPC_PEND_DISPLAY 3u
#define BF_REMOTE_IPC_PEND_POLICY 4u
#define BF_REMOTE_IPC_PEND_STATUS 5u
#define BF_REMOTE_IPC_PEND_REQ_PERMS 6u

#define BF_REMOTE_ROLE_MOBILE_BIT (1u << 5u) /* 对齐 DM_ROLE_MOBILE = 32u */

typedef struct bf_remote_ipc_pend
{
  uint8 u8Kind;
  uint64 u64ReqID;
  bf_remote_open_cb pfOpen;
  bf_remote_close_cb pfClose;
  bf_remote_view_cb pfView;
  bf_remote_status_cb pfStatus;
  void *pvUser;
  bf_remote_open_res_st stOpenRes;
  bf_remote_display_req_st stPendingDisplay;
  bf_remote_input_policy_req_st stPendingPolicy;
  char acCloseSid[BF_REMOTE_SID_HEX_CAP];
  int64 i64CloseDurationMs;
  bool_t bPendingTakeoverLock;
} bf_remote_ipc_pend_st;

typedef struct bf_remote_mgr
{
  bool_t bInited;
  bf_remote_biz_hooks_st stHooks;
  bf_remote_sidecar_ops_st stOps;
  uint32 u32WatchdogJobID;
  uint64 u64NextIpcReqID;
  bf_remote_ipc_pend_st stPend;
  bf_remote_session_view_st stSess;
  bool_t bCuaLockedByRemote;
  int64 i64TicketExpiresAtMs;
  int64 i64LastStreamActivityMs;
  int64 i64SidecarIdleSinceMs;
  uint32 u32DisplayCount;
  bf_remote_display_st astDisplays[BF_REMOTE_DISPLAY_MAX];
  bf_remote_caps_st stCaps;
  char aacReplaySids[BF_REMOTE_REPLAY_RING_CAP][BF_REMOTE_SID_HEX_CAP];
  uint32 u32ReplayHead;
  uint32 u32ReplayCount;
  char aacStderrRing[BF_REMOTE_STDERR_RING_CAP][BF_REMOTE_STDERR_LINE_CAP];
  uint32 u32StderrHead;
  uint32 u32StderrCount;
  char acSidecarState[24];
  char acSidecarVer[32];
} bf_remote_mgr_st;

extern bf_remote_mgr_st g_stRemoteMgr;

/* sidecar.c */
int bf_remote__sidecar_start(dm_in bf_remote_sidecar_ev_cb pfEv, dm_io void *pvUser);
int bf_remote__sidecar_spawn_verified(dm_in const char *pcBin, dm_in const char *pcVer,
                                      dm_in bf_remote_sidecar_ev_cb pfEv, dm_io void *pvUser);
bool_t bf_remote__sidecar_resolve_default_ex(dm_out char *pcPathOut, dm_in size_t uCap,
                                             dm_out char *pcVerOut, dm_in size_t uVerCap,
                                             dm_out bool_t *pbManagedOut);
bool_t bf_remote__sidecar_is_default_ops(void);
bool_t bf_remote__sidecar_is_stopping(void);
bool_t bf_remote__sidecar_has_proc(void);
int bf_remote__sidecar_send(dm_in const char *pcLine, dm_in size_t uLen);
void bf_remote__sidecar_stop(dm_in bool_t bForceKill);
bool_t bf_remote__sidecar_is_running(void);
bool_t bf_remote__sidecar_resolve_bin(dm_out char *pcPathOut, dm_in size_t uCap,
                                      dm_out char *pcVerOut, dm_in size_t uVerCap);
void bf_remote__sidecar_register_default(void);
void bf_remote__sidecar_reset_default_state(void);
void bf_remote__sidecar_rx_feed(dm_in const uint8 *pu8Data, dm_in uint32 u32Len,
                                dm_in bf_remote_sidecar_ev_cb pfEv, dm_io void *pvUser);

/* env.c */
size_t bf_remote__env_build_safe(dm_out char **ppcOut, dm_in size_t uCap);
void bf_remote__env_free_safe(dm_io char **ppcEnv, dm_in size_t uCount);
void bf_remote__sidecar_drain_shutdown(dm_in uint32 u32TimeoutMs);

/* verify.c */
bool_t bf_remote__file_exists_reg(dm_in const char *pcPath);
bool_t bf_remote__verify_file_sha256(dm_in const char *pcPath, dm_in const char *pcExpectedHex,
                                     dm_out char *pcActualHexOpt, dm_in size_t uActualCap);
bool_t bf_remote__verify_sidecar_bin_worker(dm_in const char *pcBinPath, dm_in bool_t bIsManaged,
                                            dm_out char *pcErrOut, dm_in size_t uErrCap);
int bf_remote__verify_and_open_async(dm_in const bf_remote_open_req_st *pstNorm,
                                     dm_in const char *pcSidHex, dm_in const char *pcMasterB64,
                                     dm_in bf_remote_open_cb pfDone, dm_io void *pvUser);
int bf_remote__verify_and_req_perms_async(dm_in const char *pcPerm,
                                          dm_in bf_remote_status_cb pfDone, dm_io void *pvUser);
uint64 bf_remote__verify_gen_bump(void);
uint64 bf_remote__init_open_sess(dm_in const bf_remote_open_req_st *pstN,
                                 dm_in const char *pcSidHex, dm_in const char *pcMasterB64,
                                 dm_in bf_remote_open_cb pfDone, dm_io void *pvUser);
uint64 bf_remote__init_req_perms_pend(dm_in bf_remote_status_cb pfDone, dm_io void *pvUser);

/* ipc.c */
void bf_remote__encode_hex(dm_in const uint8 *pu8In, dm_in size_t uLen, dm_out char *pcHexOut);
void bf_remote__encode_b64(dm_in const uint8 *pu8In, dm_in size_t uLen, dm_out char *pcB64Out);
int bf_remote__ipc_send_open(dm_in uint64 u64ReqID, dm_in const char *pcSidHex,
                             dm_in const char *pcMasterB64,
                             dm_in const bf_remote_open_req_st *pstR);
int bf_remote__ipc_send_close(dm_in uint64 u64ReqID, dm_in const char *pcSidHex,
                              dm_in bool_t bSendBye, dm_in bool_t bReleaseMods,
                              dm_in const char *pcReason);
int bf_remote__ipc_send_display_set(dm_in uint64 u64ReqID,
                                    dm_in const bf_remote_display_req_st *pstReq);
int bf_remote__ipc_send_input_policy(dm_in uint64 u64ReqID,
                                     dm_in const bf_remote_input_policy_req_st *pstReq);
int bf_remote__ipc_send_enum_displays(dm_in uint64 u64ReqID);
int bf_remote__ipc_send_request_permissions(dm_in uint64 u64ReqID, dm_in const char *pcPerm);
void bf_remote__ipc_on_line(dm_in const char *pcLine, dm_in size_t uLen, dm_io void *pvUser);
void bf_remote__emit_state_event(dm_in const char *pcState, dm_in const char *pcReason);
void bf_remote__parse_displays_arr(dm_in const dm_json_val_t *pstArr,
                                   dm_out bf_remote_display_st *pastOut, dm_in uint32 u32Cap,
                                   dm_out uint32 *pu32CountOut);
void bf_remote__parse_caps(dm_in const dm_json_val_t *pstRoot, dm_io bf_remote_caps_st *pstCaps);
void bf_remote__diag_rl_reset(void);

/* mgr.c internal hooks */
int64 bf_remote__now_ms(void);
bool_t bf_remote__is_takeover_allowed(void);
void bf_remote__release_cua_lock_if_owned(void);
void bf_remote__clear_session(dm_in const char *pcPushState, dm_in const char *pcReason);
void bf_remote__reset_pend(void);
void bf_remote__complete_pend_err(dm_in int iRc);
void bf_remote__fill_status(dm_in bool_t bIncludeDisplays, dm_out bf_remote_status_st *pstSt);
void bf_remote__mgr_on_ipc_reply(dm_in uint64 u64ReqID, dm_in const dm_json_val_t *pstRoot);
void bf_remote__mgr_on_sidecar_ev(dm_in const char *pcEv, dm_in const dm_json_val_t *pstRoot);
void bf_remote__mgr_on_sidecar_exit(dm_in int iExitCode, dm_in int iSig);
void bf_remote__replay_add(dm_in const char *pcSidHex);

#endif /* BF_SVC_REMOTE_PRIV_H */
