/**
 ******************************************************************************
 * @file    bf_biz_cluster_priv.h
 * @brief   B5 集群模块内私有共享定义（仅限 src/biz/cluster/ 同模块 C 文件包含）。
 ******************************************************************************
 */
#ifndef BF_BIZ_CLUSTER_PRIV_H
#define BF_BIZ_CLUSTER_PRIV_H

#include "bf_biz_cluster.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#define BF__CLUSTER_NS_PER_MS 1000000ull
#define BF__CLUSTER_QR_SIGN_INFO "botflow-qr-v1"
#define BF__CLUSTER_NONCE_RING_MAX 256u

typedef struct bf__cluster_nonce_ent
{
  bool_t bUsed;
  char acOriginDeviceID[BF_CLUSTER_DEV_ID_CAP];
  char acNonce[64];
} bf__cluster_nonce_ent_st;

typedef struct bf__cluster_node_slot
{
  bool_t bUsed;
  int64 i64LastSavedMs;
  bf_cluster_node_st stNode;
} bf__cluster_node_slot_st;

typedef struct bf__cluster_allow_slot
{
  bool_t bUsed;
  uint32 u32ActiveConns;
  int64 i64LastActiveMs;
  bf_cluster_allow_ent_st stEnt;
} bf__cluster_allow_slot_st;

typedef struct bf__cluster_managed_slot
{
  bool_t bUsed;
  int64 i64BotID;
  char acTargetDeviceID[BF_CLUSTER_DEV_ID_CAP];
  uint32 u32ScopeMask;
  bool_t bEnabled;
  int64 i64UpdatedMs;
} bf__cluster_managed_slot_st;

typedef struct bf__cluster_sync_pol_slot
{
  bool_t bUsed;
  bf_proj_sync_policy_st stPol;
} bf__cluster_sync_pol_slot_st;

typedef struct bf__cluster_pending_sw_slot
{
  bool_t bUsed;
  bf_bot_exec_switch_req_st stReq;
} bf__cluster_pending_sw_slot_st;

typedef struct bf__cluster_ctx
{
  bool_t bInited;
  bf_biz_cluster_opt_st stOpt;
  bf_cluster_status_st stStatus;
  bool_t bAllowDesktopTakeoverExplicit;
  bf_cluster_account_st stAccount;
  char *pcAvatarJson;
  uint8 au8LocalEdPriv[DM_CRYPTO_ED25519_PRIV_LEN];
  uint8 au8LocalEdPub[DM_CRYPTO_ED25519_PUB_LEN];
  bool_t bHasLocalKey;

  /* 休眠/时钟跳变、切主超时与主设备失联跟踪 */
  bool_t bClockInit;
  int64 i64LastWallMs;
  uint64 u64LastMonoMs;
  uint64 u64HandoverStartMonoMs;
  uint64 u64HandoverGen;
  uint64 u64LeaseSuspectStartMonoMs;
  uint32 u32LeaseProbePending;
  bool_t bLeaseProbeAcked;
  bool_t bHandoverPendingIdle;
  char acPendingHandoverTarget[BF_CLUSTER_DEV_ID_CAP];
  uint64 u64PrimaryLostSinceMonoMs;
  bool_t bOutageBannerEmitted;
  uint32 u32ActiveRemoteSessions;
  uint32 u32WatchdogJobID;
  bool_t bWatchdogDbBusy;
  uint64 u64LastWdDbMonoMs;
  uint64 u64LastLocalNodePushMonoMs;

  /* 内存镜像表（DB 为持久化正本，主线程热路径 O(N) 零阻塞读，写经 dm_db_submit 落盘） */
  bf__cluster_node_slot_st astNodes[BF_CLUSTER_NODE_MAX];
  dm_mutex_t stAllowLock;
  bool_t bAllowLockInit;
  bf__cluster_allow_slot_st astAllow[BF_CLUSTER_ALLOW_MAX];
  bf__cluster_managed_slot_st astManaged[BF_CLUSTER_MANAGED_MAX];
  bf__cluster_sync_pol_slot_st astSyncPols[BF_CLUSTER_SYNC_POLICY_MAX];
  bf__cluster_pending_sw_slot_st astPendingSw[BF_CLUSTER_PENDING_SW_MAX];
  bf__cluster_nonce_ent_st astNonceRing[BF__CLUSTER_NONCE_RING_MAX];
  uint32 u32NonceRingHead;
} bf__cluster_ctx_st;

extern bf__cluster_ctx_st g_stCluster;

/* 公共内部辅助函数 */
uint64 bf__cluster_now_mono_ms(void);
int64 bf__cluster_now_wall_ms(void);
void bf__cluster_hex_encode(dm_in const uint8 *pu8In, dm_in size_t uLen, dm_out char *pcHexOut);
int bf__cluster_hex_decode(dm_in const char *pcHex, dm_out uint8 *pu8Out, dm_in size_t uOutLen);
void bf__cluster_emit_event(dm_in uint16 u16TopicID, dm_in const char *pcEvent,
                            dm_in const char *pcPayloadJson);
void bf__cluster_emit_mut_doc(dm_in uint16 u16TopicID, dm_in const char *pcEvent,
                              dm_io dm_json_mut_doc_t *pstDoc);
int bf__cluster_url_encode(dm_in const char *pcSrc, dm_out char *pcDst, dm_in size_t uCap);
bool_t bf__cluster_json_top_val_len(dm_in const char *pcJson, dm_in size_t uLen,
                                    dm_in const char *pcKey, dm_out size_t *puValLen);
bf__cluster_node_slot_st *bf__cluster_find_node(dm_in const char *pcDeviceID);
/* 仅限持有 g_stCluster.stAllowLock 时调用 */
bf__cluster_allow_slot_st *bf__cluster_find_allow(dm_in const char *pcDeviceID);
bool_t bf__cluster_copy_allow(dm_in const char *pcDeviceID, dm_out bf_cluster_allow_ent_st *pstOut);
bool_t bf__cluster_is_write_allowed(void);

/* 后台 DB 迁移、冷启动装载与异步持久化提交函数（均在后台 DB 线程安全执行） */
int bf__cluster_migrate_and_load_init(dm_in dm_db_st *pstDb);
int bf__cluster_exec_audit_migrate_init(dm_in dm_db_st *pstDb);
int bf__cluster_submit_save_state(void);
int bf__cluster_submit_save_node(dm_in const bf_cluster_node_st *pstNode);
int bf__cluster_submit_save_account(void);
int bf__cluster_submit_save_allow(dm_in const bf_cluster_allow_ent_st *pstEnt);
int bf__cluster_submit_save_managed(dm_in int64 i64BotID, dm_in const char *pcTargetDevID,
                                    dm_in uint32 u32ScopeMask, dm_in bool_t bEnabled,
                                    dm_in int64 i64UpdatedMs);
int bf__cluster_submit_save_sync_pol(dm_in const bf_proj_sync_policy_st *pstPol);
void bf__cluster_sync_register(void);
void bf__cluster_token_sync_register(void);
void bf__cluster_token_revoke_all(void);
void bf__cluster_load_allowlist_init(dm_in dm_db_st *pstDb);
void bf__cluster_append_allow_controls_view(dm_out bf_bot_managed_dev_view_st *pastOut,
                                            dm_in uint32 u32MaxOut, dm_io uint32 *pu32Cnt,
                                            dm_io uint32 *pu32Filled);
int bf__cluster_digest_sql_db(dm_in dm_db_st *pstDb, dm_in const char *pcType,
                              dm_in const char *pcSql, dm_out bf_sync_digest_st *pstOut);
void bf__cluster_notify_peer_discovered(dm_in const char *pcPeerID, dm_in const char *pcHost,
                                        dm_in uint16 u16SyncPort, dm_in uint16 u16HttpPort);
int bf__cluster_sync_load_online_db(dm_in dm_db_st *pstDb, dm_in const char *pcLocalDev,
                                    dm_out bf_cluster_node_st *pastOut, dm_in uint32 u32Cap,
                                    dm_out uint32 *pu32Cnt);
bf__cluster_node_slot_st *bf__cluster_alloc_or_find_node(dm_in const char *pcDeviceID);
bool_t bf__cluster_node_meta_changed(dm_in const bf_cluster_node_st *pstA,
                                     dm_in const bf_cluster_node_st *pstB);
void bf__cluster_emit_node_offline(dm_in const char *pcDeviceID);
uint32 bf__cluster_lan_ip_rank(dm_in const char *pcIp);
void bf__cluster_emit_role_changed(dm_in const char *pcRole, dm_in uint64 u64Epoch,
                                   dm_in const char *pcPrimary);
void bf__cluster_demote_to_follower(dm_in uint64 u64NewEpoch, dm_in const char *pcNewPrimary,
                                    dm_in const char *pcReason);
void bf_cluster_force_push_local_node(dm_in const char *pcReason, dm_in bool_t bBypassCooldown);
void bf__cluster_on_sleep_jump(dm_in uint64 u64NowMonoMs);
void bf__cluster_check_lease_unfreeze(dm_in uint64 u64NowMonoMs);
void bf__cluster_rollback_handover(dm_in const char *pcReason);
int bf__cluster_default_flush_sync(dm_in const char *pcTargetDevID, dm_io void *pvUser);
void bf__cluster_dedup_host_nodes(dm_in const bf_cluster_node_st *pstOnlineNode);
int bf__cluster_prune_ghosts_db(dm_in dm_db_st *pstDb, dm_in const char *pcLocalDev,
                                dm_in int64 i64CutoffMs,
                                dm_out char (*paacPruned)[BF_CLUSTER_DEV_ID_CAP],
                                dm_in uint32 u32Cap, dm_out uint32 *pu32Cnt);
void bf__cluster_evict_pruned_mem(dm_in const char (*paacPruned)[BF_CLUSTER_DEV_ID_CAP],
                                  dm_in uint32 u32Cnt);
void bf__cluster_on_sync_policy_changed(dm_in const char *pcProjUID, dm_in bool_t bOldEnabled,
                                        dm_in bool_t bNewEnabled);
void bf__cluster_wd_sweep_heartbeats(dm_in int64 i64NowWallMs);
void bf__cluster_wd_check_handover_timeout(dm_in uint64 u64NowMonoMs);
void bf__cluster_wd_check_primary_outage(dm_in uint64 u64NowMonoMs);
typedef struct bf__cluster_node_mem_op
{
  bool_t bDelete;
  bf_cluster_node_st stNode;
} bf__cluster_node_mem_op_st;

void bf__cluster_queue_node_mem_op(dm_in bool_t bDelete, dm_in const bf_cluster_node_st *pstNode);
void bf__cluster_drain_node_mem_ops(void);
void bf__cluster_queue_transport_remove_peer(dm_in const char *pcDevID);
void bf__cluster_drain_transport_remove_peers(void);
void bf__cluster_dfx_handover(dm_in bool_t bOk, dm_in int iRc, dm_in const char *pcMode,
                              dm_in const char *pcTargetDev, dm_in uint64 u64Epoch,
                              dm_in const char *pcReason);
int bf__cluster_compare_two_nodes(dm_in const char *pcDevA, dm_in const char *pcDevB);

void bf__cl_remote_bind_hooks(void);

#endif /* BF_BIZ_CLUSTER_PRIV_H */
