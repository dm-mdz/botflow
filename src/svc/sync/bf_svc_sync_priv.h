/**
 ******************************************************************************
 * @file    bf_svc_sync_priv.h
 * @brief   M3 同步服务模块内私有共享定义（仅限本目录同模块 C 源文件包含）。
 ******************************************************************************
 */
#ifndef BF_SVC_SYNC_PRIV_H
#define BF_SVC_SYNC_PRIV_H

#include "bf_svc_sync.h"
#include "common/bf_common_util.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/sha256.h>

/* 模块错误码（与 schema/rpc_api.json 正本对齐，不引入 L4 api 头） */
#ifndef BF_CLUSTER_E_STALE_EPOCH
#define BF_CLUSTER_E_STALE_EPOCH (-209004)
#endif
#ifndef BF_CLUSTER_E_METERED_CAP
#define BF_CLUSTER_E_METERED_CAP (-209009)
#endif
#ifndef BF_SYNC_E_ENTITY_UNREG
#define BF_SYNC_E_ENTITY_UNREG (-212001)
#endif
#ifndef BF_SYNC_E_SNAPSHOT_REQUIRED
#define BF_SYNC_E_SNAPSHOT_REQUIRED (-212002)
#endif

#define BF_SYNC_ENTITY_MAX 32u
#define BF_SYNC_PEER_MAX 32u
#define BF_SYNC_CHAN_COUNT 4u
#define BF_SYNC_TYPE_CAP 32u
#define BF_SYNC_UID_CAP 96u
#define BF_SYNC_DEV_CAP 64u
#define BF_SYNC_DIRTY_HARD_MAX 8192u
#define BF_SYNC_SEEN_FRAME_MAX 256u
#define BF_SYNC_BF258_GUARD_MS (120LL * 1000LL)
#define BF_SYNC_CURSOR_SKEW_MS (120LL * 1000LL)
#define BF_SYNC_OP_DELTA 0x3001u
#define BF_SYNC_OP_DIGEST 0x3002u
#define BF_SYNC_OP_OPLOG_REQ 0x3003u
#define BF_SYNC_OP_OPLOG_RESP 0x3004u
#define BF_SYNC_OP_HELLO 0x3010u
#define BF_SYNC_OP_HB 0x3011u
#define BF_SYNC_OP_HB_ACK 0x3012u
#define BF_SYNC_RPC_OP_REQ 0x3020u
#define BF_SYNC_RPC_OP_RESP 0x3021u
#define BF_SYNC_RPC_OP_STREAM_PUSH 0x3022u

typedef int (*bf_sync_peer_tx_fn)(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                                  dm_in const uint8 *pu8Frame, dm_in uint32 u32Len,
                                  dm_io void *pvUser);

typedef int64 (*bf_sync_created_ms_fn)(dm_in dm_db_st *pstDb, dm_in const char *pcEntityType,
                                       dm_in const char *pcUid, dm_io void *pvUser);

typedef uint32 (*bf_sync_children_fn)(dm_in dm_db_st *pstDb, dm_in const char *pcEntityType,
                                      dm_in const char *pcUid, dm_out char aacChildUids[][96],
                                      dm_in uint32 u32MaxChildren, dm_io void *pvUser);

typedef struct bf_sync_chan_stat
{
  uint64 u64TxBytes;
  uint64 u64RxBytes;
  uint64 u64TxFrames;
  uint64 u64RxFrames;
  uint64 u64DroppedFrames;
} bf_sync_chan_stat_st;

typedef struct bf_sync_stats
{
  uint64 u64Coalesced;
  uint64 u64HashSkipped;
  uint64 u64EchoSuppressed;
  uint64 u64DeltaFramesSent;
  uint64 u64DeltaFramesApplied;
  uint64 u64StaleEpochRejected;
  uint64 u64BadFlagRejected;
  uint64 u64TombstonesPurged;
  uint64 u64Bf258Protected;
  uint64 u64Bf258CascadeCleaned;
  uint64 u64DigestRejected;
  uint64 u64EmptyDigestBlocked;
  bf_sync_chan_stat_st astChans[BF_SYNC_CHAN_COUNT];
} bf_sync_stats_st;

typedef struct bf__sync_entity
{
  bool_t bUsed;
  char acType[BF_SYNC_TYPE_CAP];
  bf_sync_entity_reg_st stReg;
} bf__sync_entity_st;

typedef struct bf__sync_dirty
{
  bool_t bUsed;
  bool_t bDelete;
  char acType[BF_SYNC_TYPE_CAP];
  char acUid[BF_SYNC_UID_CAP];
  char *pcJsonOpt;
} bf__sync_dirty_st;

typedef struct bf__sync_tx_frame
{
  struct bf__sync_tx_frame *pstNext;
  char acTargetPeer[BF_SYNC_DEV_CAP];
  bool_t bHasTarget;
  bool_t bCountAsDelta;
  uint16 u16OpID;
  uint32 u32Seq;
  char *pcPayload;
  uint32 u32Len;
} bf__sync_tx_frame_st;

typedef struct bf__sync_conn
{
  uint32 u32Slot;
  uint64 u64Gen;
  bool_t bTcpInited;
  bool_t bInbound;
  bool_t bUsedAlt;
  bool_t bClosing;
  bool_t bConnected;
  bool_t bAuthed;
  bool_t bWasAuthed;
  bool_t bTimedOut;
  bool_t bHelloSent;
  bool_t bReadPaused;
  dm_tcp_st stTcp;
  dm_connect_st stConnReq;
  char acPeerID[BF_SYNC_DEV_CAP];
  char acRemoteIp[64];
  uint16 u16RemoteSyncPort;
  uint64 u64ConnectMonoMs;
  uint64 u64LastRxMonoMs;
  uint64 u64LastHbTxMonoMs;
  uint64 u64LastClusterHbMonoMs;
  int64 i64LastHbSentWallMs;
  uint8 *pu8Rx;
  size_t uRxLen;
  size_t uRxCap;
  char acScratch[8192];
} bf__sync_conn_st;

typedef struct bf__sync_peer
{
  bool_t bUsed;
  bool_t bAllowlisted;
  bool_t bAuthed;
  bool_t bConnected;
  bool_t bOplogInFlight;
  bool_t bDeltaOverflowed;
  char acPeerID[BF_SYNC_DEV_CAP];
  uint8 au8Ed25519Pub[DM_CRYPTO_ED25519_PUB_LEN];
  bool_t bHasPub;
  bf_sync_peer_tx_fn pfTx;
  void *pvTxUser;
  uint64 u64LastSeq;
  uint64 u64OverflowDropCnt;
  uint64 u64LastOverflowResyncMonoMs;
  int64 i64LastReconcileMs;
  bf_sync_chan_stat_st astChans[BF_SYNC_CHAN_COUNT];
} bf__sync_peer_st;

typedef struct sync__delta_rx_job
{
  struct sync__delta_rx_job *pstNext;
  uint64 u64PaceGen;
  char acPeerID[BF_SYNC_DEV_CAP];
  char acOriginDev[BF_SYNC_DEV_CAP];
  char *pcPayload;
  uint32 u32Len;
  uint32 u32Applied;
  uint32 u32Changed;
  uint64 u64StartMonoMs;
} sync__delta_rx_job_st;

typedef struct sync__digest_rx_job
{
  struct sync__digest_rx_job *pstNext;
  uint64 u64PaceGen;
  char acPeerID[BF_SYNC_DEV_CAP];
  bf_sync_digest_st stDigest;
  uint32 u32Missing;
  uint32 u32Deleted;
  uint32 u32Protected;
  uint64 u64StartMonoMs;
  int64 i64PrevReconcileMs;
} sync__digest_rx_job_st;

typedef struct bf__sync_state
{
  bool_t bInited;
  bool_t bIsPrimary;
  bool_t bLockInited;
  dm_mutex_t stDirtyLock;
  bool_t bTxLockInited;
  dm_mutex_t stTxLock;
  bool_t bNeedArmTimer;
  bool_t bNeedImmediateFlush;
  uint64 u64ClusterEpoch;
  uint64 u64LocalSeq;
  uint32 u32DebounceMs;
  int64 i64ClockOffsetMs;
  char acLocalDevID[BF_SYNC_DEV_CAP];
  char acPrimaryDevID[BF_SYNC_DEV_CAP];
  bf_svc_sync_applied_cb pfOnApplied;
  void *pvUser;
  bf_sync_created_ms_fn pfCreatedMs;
  bf_sync_children_fn pfChildren;
  void *pvGuardUser;
  bool_t bSchedHeld;
  bool_t bDebounceArmed;
  bool_t bWakeInited;
  bool_t bWakeClosed;
  dm_async_st stMainWake;
  bf__sync_entity_st astEntities[BF_SYNC_ENTITY_MAX];
  bf__sync_dirty_st *pstDirty;
  uint32 u32DirtyCap;
  uint32 u32DirtyCnt;
  bf__sync_tx_frame_st *pstTxHead;
  bf__sync_tx_frame_st *pstTxTail;
  bf__sync_peer_st astPeers[BF_SYNC_PEER_MAX];
  bf_sync_stats_st stStats;
  uint32 u32LastDeltaApplied;
  uint32 u32LastDeltaChanged;
  uint32 au32PendingAfterCommit[BF_SYNC_ENTITY_MAX];
  uint32 u32PendingAppliedTotal;
  char aacSeenFrameKeys[BF_SYNC_SEEN_FRAME_MAX][DM_SHA256_HEX_SIZE];
  uint32 u32SeenFrameHead;
  uint32 u32SeenFrameCnt;
} bf__sync_state_st;

extern bf__sync_state_st g_stSync;

/* 线程局部远端回放标记（绝不吞掉主线程并发真实编辑） */
bool_t sync__is_applying_remote(void);
void sync__set_applying_remote(dm_in bool_t bApplying);

/* 主线程安全派发/队列辅助（定义于 bf_svc_sync.c） */
int sync__dirty_enqueue_from_db(dm_in const char *pcEntityType, dm_in const char *pcUid,
                                dm_in bool_t bDelete, dm_in const char *pcJsonOpt);
bf__sync_tx_frame_st *sync__tx_frame_new(dm_in const char *pcTargetPeerID, dm_in uint16 u16OpID,
                                         dm_in uint32 u32Seq, dm_in const char *pcPayload,
                                         dm_in uint32 u32Len, dm_in bool_t bCountAsDelta);
void sync__tx_frame_list_free(dm_io bf__sync_tx_frame_st *pstHead);
void sync__tx_queue_append_and_wake(dm_io bf__sync_tx_frame_st *pstHead,
                                    dm_io bf__sync_tx_frame_st *pstTail);
void sync__wake_main_loop(void);
void sync_drain_main_pending(void);
void sync__queue_or_dispatch_after_commit(dm_in const uint32 au32EntApplied[BF_SYNC_ENTITY_MAX],
                                          dm_in uint32 u32Applied);
void sync__drain_pending_after_commit_main(void);

/* 内部辅助（定义于 bf_svc_sync_wire.c） */
int64 sync__now_ms(void);
char *sync__dup_str(dm_in const char *pcSrc);
bf__sync_entity_st *sync__find_entity(dm_in const char *pcType);
bf__sync_peer_st *sync__find_peer(dm_in const char *pcPeerID);
uint32 sync__chan_max_bytes(dm_in uint8 u8ChanID);

size_t sync__skip_ws(dm_in const char *pcS, dm_in size_t uPos, dm_in size_t uLen);
bool_t sync__scan_json_str(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uStart,
                           dm_out size_t *puEnd);
bool_t sync__scan_json_val(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uStart,
                           dm_out size_t *puEnd);
bool_t sync__buf_append(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                        dm_in const char *pcSrc, dm_in size_t uSrcLen);
bool_t sync__append_json_escaped(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                 dm_in const char *pcStr);

int sync__db_total_changes(dm_in dm_db_st *pstDb);
int sync__schema_migrate(dm_in dm_db_st *pstDb);
int sync__hash_get_db(dm_in dm_db_st *pstDb, dm_in const char *pcType, dm_in const char *pcUid,
                      dm_out char acShaHex[DM_SHA256_HEX_SIZE], dm_out bool_t *pbFound);
int sync__hash_upsert_db(dm_in dm_db_st *pstDb, dm_in const char *pcType, dm_in const char *pcUid,
                         dm_in const char *pcShaHex, dm_in int64 i64NowMs);
int sync__hash_delete_db(dm_in dm_db_st *pstDb, dm_in const char *pcType, dm_in const char *pcUid);
int sync__tombstone_upsert_db(dm_in dm_db_st *pstDb, dm_in const char *pcType,
                              dm_in const char *pcUid, dm_in int64 i64DeletedMs,
                              dm_in uint64 u64Epoch);
int sync__tombstone_exists_db(dm_in dm_db_st *pstDb, dm_in const char *pcType,
                              dm_in const char *pcUid, dm_out bool_t *pbExists);
int sync__cursor_upsert_db(dm_in dm_db_st *pstDb, dm_in const char *pcPeerID, dm_in uint64 u64Seq,
                           dm_in int64 i64ReconcileMs, dm_in int64 i64NowMs);
int sync__cursor_get_db(dm_in dm_db_st *pstDb, dm_in const char *pcPeerID,
                        dm_out int64 *pi64LastReconcileMsOut, dm_out int64 *pi64UpdatedMsOut);
int64 sync__cursor_since_ms(dm_in int64 i64CursorMs, dm_in int64 i64NowMs);
int sync__send_framed_chan3(dm_in const char *pcTargetPeerID, dm_in uint16 u16OpID,
                            dm_in uint32 u32Seq, dm_in const char *pcPayload, dm_in uint32 u32Len);
int sync__reconcile_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser);
bool_t sync__hex_decode(dm_in const char *pcHex, dm_out uint8 *pu8Out, dm_in size_t uOutLen);
void sync__tr_submit_delta_rx(dm_in const char *pcPeerID, dm_in const char *pcPayload,
                              dm_in uint32 u32Len);
void sync__tr_submit_digest_rx(dm_in const char *pcPeerID, dm_in const char *pcPayload,
                               dm_in uint32 u32Len);
void sync__tr_submit_oplog_req(dm_in const char *pcPeerID, dm_in const char *pcPayload,
                               dm_in uint32 u32Len);
void sync__tr_handle_sync_op(dm_in const char *pcPeerID, dm_in uint16 u16OpID,
                             dm_in const char *pcPayload, dm_in uint32 u32Len);
void sync__tr_send_oplog_req(dm_in const char *pcPeerID, dm_in int64 i64SinceMs);
void sync__tr_send_oplog_req_from_cursor(dm_in const char *pcPeerID);
void sync__tr_rx_backpressure_set(dm_in const char *pcPeerIDOpt, dm_in bool_t bPause);
int sync__tr_gc_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser);
bool_t sync__tr_is_proj_enabled(dm_in const char *pcProjUID);
bool_t sync__tr_is_running(void);
uint64 sync__tr_gen(void);
void sync__tr_closing_inc(void);
void sync__tr_closing_dec(void);
int sync__tr_write_stream_chan(dm_io dm_tcp_st *pstTcp, dm_in uint8 u8ChanID,
                               dm_in const uint8 *pu8DmFrame, dm_in uint32 u32DmFrameLen);
int sync__tr_send_stream_framed(dm_io dm_tcp_st *pstTcp, dm_in uint8 u8ChanID, dm_in uint16 u16OpID,
                                dm_in uint32 u32Seq, dm_in const void *pvPayload,
                                dm_in uint32 u32Len);
int sync__tr_hello_build_json(dm_in const bf_sync_hello_info_st *pstInfo,
                              dm_in uint16 u16ListenPort, dm_out char **ppcJsonOut,
                              dm_out size_t *puLenOut);
bool_t sync__tr_hello_parse_json(dm_in const char *pcJson, dm_in uint32 u32Len,
                                 dm_out bf_sync_hello_info_st *pstInfo,
                                 dm_out uint16 *pu16SyncPort);
void sync__tr_hex_encode(dm_in const uint8 *pu8In, dm_in size_t uLen, dm_out char *pcOut);
void sync__tr_on_probe_done(dm_in const char *pcPeerID, dm_in const char *pcRealIDOpt,
                            dm_in uint16 u16SyncPort, dm_in bool_t bUsedAlt, dm_in bool_t bOk);
void sync__tr_probes_tick(dm_in uint64 u64NowMono);
void sync__tr_probes_cancel_peer(dm_in const char *pcPeerID);
void sync__tr_probes_stop_all(void);
bool_t sync__tr_has_active_probes(void);
void sync__tr_tick_sync(void);
bool_t bf_svc_sync_transport_tick_armed(void);
void sync__tr_catchup_reset(void);
int sync__tr_stage_chunk(dm_in const char *pcPeerID, dm_in const char *pcItems,
                         dm_in size_t uItemsLen, dm_io bf__sync_tx_frame_st **ppstHead,
                         dm_io bf__sync_tx_frame_st **ppstTail);
void sync__tr_append_live_uid_db(dm_in dm_db_st *pstDb, dm_in const char *pcPeerID,
                                 dm_in const bf__sync_entity_st *pstEnt, dm_in const char *pcUid,
                                 dm_io char **ppcItems, dm_io size_t *puItemsLen,
                                 dm_io size_t *puItemsCap, dm_io uint32 *pu32ChunkItems,
                                 dm_io bf__sync_tx_frame_st **ppstH,
                                 dm_io bf__sync_tx_frame_st **ppstT);
void sync__page_catchup_start(dm_in const char *pcPeerID, dm_in int64 i64SinceMs);
void sync__page_catchup_cancel_peer(dm_in const char *pcPeerID);
void sync__page_catchup_reset(void);
int sync__pace_init(void);
void sync__pace_fini(void);
uint32 sync__pace_delay_ms(dm_out uint32 *pu32QCurOut);
void sync__pace_arm_timer(dm_in uint32 u32DelayMs);
void sync__pace_log_slow(dm_in const char *pcOp, dm_in const char *pcEntity, dm_in uint32 u32Rows,
                         dm_in int64 i64ElapsedMs);
void sync__rx_pace_enqueue_delta(dm_io sync__delta_rx_job_st *pstJ);
void sync__rx_pace_on_delta_done(dm_in uint64 u64Gen);
void sync__rx_pace_enqueue_digest(dm_io sync__digest_rx_job_st *pstJ);
void sync__rx_pace_on_digest_done(dm_in uint64 u64Gen);
void sync__rx_pace_reset(void);
void sync__reconcile_pace_on_timer(void);
void sync__reconcile_pace_reset(void);
int sync__tr_delta_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser);
void sync__tr_delta_db_done(dm_in int iRc, dm_io void *pvUser);
void sync__tr_delta_job_free(dm_io sync__delta_rx_job_st *pstJ);
int sync__tr_digest_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser);
void sync__tr_digest_db_done(dm_in int iRc, dm_io void *pvUser);
void sync__tr_digest_job_free(dm_io sync__digest_rx_job_st *pstJ);
bool_t sync__tr_digest_pull_allow_at(dm_in const char *pcPeerID, dm_in uint64 u64Now);
bool_t sync__tr_digest_pull_allow(dm_in const char *pcPeerID);
void sync__tr_digest_pull_on_delta_done(dm_in const char *pcPeerID, dm_in uint32 u32Changed);
void sync__tr_digest_pull_on_converged(dm_in const char *pcPeerID);
void sync__tr_digest_pull_mark_entity_missing(dm_in const char *pcPeerID,
                                              dm_in const char *pcEntityType);
void sync__tr_digest_pull_on_entity_converged_at(dm_in const char *pcPeerID,
                                                 dm_in const char *pcEntityType,
                                                 dm_in uint64 u64Now);
void sync__tr_digest_pull_on_entity_converged(dm_in const char *pcPeerID,
                                              dm_in const char *pcEntityType);
#define BF_SYNC_DFX_PEER_AUTH 0u
#define BF_SYNC_DFX_LINK_EOF 1u
#define BF_SYNC_DFX_HELLO_TIMEOUT 2u
#define BF_SYNC_DFX_KEEPALIVE_TIMEOUT 3u
void sync__tr_dfx_conn_ev(dm_in uint32 u32Kind, dm_in const char *pcPeerID,
                          dm_in const char *pcRemoteIp, dm_in int64 i64Val, dm_in int32 i32Rc);
void sync__tr_start_http_probe(dm_in const char *pcPeerID, dm_in const char *pcHost,
                               dm_in uint16 u16HttpPort, dm_in bool_t bUsedAlt);
bool_t sync__extract_field_raw(dm_in const char *pcObj, dm_in size_t uLen, dm_in const char *pcKey,
                               dm_out size_t *puVS, dm_out size_t *puVE);
bool_t sync__json_unescape_str(dm_in const char *pcRaw, dm_in size_t uRawLen, dm_out char *pcOut,
                               dm_in size_t uCap, dm_out size_t *puOutLen);
void sync__rpc_init(dm_in bf_sync_rpc_req_rx_fn pfOnReq, dm_io void *pvUser);
void sync__rpc_fini(void);
void sync__rpc_on_frame(dm_in const char *pcFromPeerID, dm_in uint16 u16OpID,
                        dm_in uint8 u8FrameFlags, dm_in const uint8 *pu8Payload,
                        dm_in uint32 u32Len);
const char *sync__rpc_pick_hop_peer(dm_in const char *pcDstPeer);
int sync__rpc_send_framed(dm_in const char *pcHopPeer, dm_in uint16 u16OpID, dm_in uint32 u32ReqID,
                          dm_in uint32 u32Field2, dm_in const char *pcSrcDev,
                          dm_in const char *pcDstDev, dm_in const char *pcJson,
                          dm_in size_t uJsonLen);
void sync__stream_on_pty_frame(dm_in const char *pcSrcPeerID, dm_in uint16 u16TopicID,
                               dm_in const uint8 *pu8Data, dm_in uint32 u32Len);

/* BF-531: 22 实体同步隐私三闸门（定义于 bf_svc_sync_privacy.c） */
void sync__privacy_reset(void);
bool_t sync__entity_is_project_scoped(dm_in const bf__sync_entity_st *pstEnt);
bool_t sync__resolve_entity_proj_uid_db(dm_in dm_db_st *pstDb,
                                        dm_in const bf__sync_entity_st *pstEnt,
                                        dm_in const char *pcUid, dm_in const char *pcJsonOpt,
                                        dm_out char *pcProjUidOut, dm_in size_t uCap);
bool_t sync__proj_gate_allow_db(dm_in dm_db_st *pstDb, dm_in const bf__sync_entity_st *pstEnt,
                                dm_in const char *pcUid, dm_in const char *pcJsonOpt);

/* 导出辅助 API */
int sync_strip_local_paths_json(dm_in const char *pcJsonIn, dm_out char **ppcJsonOut);
int sync_apply_delta_frame(dm_in dm_db_st *pstDb, dm_in const char *pcFromPeerID,
                           dm_in const char *pcDeltaJson, dm_in size_t uJsonLen);
int sync_tombstone_gc_db(dm_in dm_db_st *pstDb, dm_in int64 i64NowMs, dm_out uint32 *pu32Purged);
int sync_oplog_pull_db(dm_in dm_db_st *pstDb, dm_in const char *pcPeerID, dm_in int64 i64SinceMs,
                       dm_in int64 i64NowMs, dm_out char **ppcRespJson);
int sync_reconcile_apply_digest_db(dm_in dm_db_st *pstDb, dm_in const char *pcPeerID,
                                   dm_in const bf_sync_digest_st *pstPrimaryDigest,
                                   dm_out uint32 *pu32MissingCnt, dm_out uint32 *pu32DeletedCnt,
                                   dm_out uint32 *pu32ProtectedCnt);
uint32 sync_dirty_count(void);
int sync_peer_register(dm_in const char *pcPeerID, dm_in const uint8 *pu8Ed25519Pub,
                       dm_in bool_t bAllowlisted, dm_in bf_sync_peer_tx_fn pfTx,
                       dm_io void *pvTxUser);
void sync_peer_set_authed(dm_in const char *pcPeerID, dm_in bool_t bAuthed);
void sync_peer_disconnect(dm_in const char *pcPeerID);
void sync_peer_remove(dm_in const char *pcPeerID);
bool_t sync_peer_is_connected(dm_in const char *pcPeerID);
bool_t sync_peer_is_authed(dm_in const char *pcPeerID);
int sync_peer_preverify_hello(dm_in const char *pcPeerID, dm_in const uint8 *pu8PubOpt,
                              dm_in const char *pcHelloJson, dm_in size_t uJsonLen);
int sync_peer_verify_hello(dm_in const char *pcPeerID, dm_in const char *pcHelloJson,
                           dm_in size_t uJsonLen);
int sync_peer_on_frame_bytes(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                             dm_in const uint8 *pu8Raw, dm_in uint32 u32RawLen,
                             dm_out dm_frame_head_st *pstHeadOut);

#endif /* BF_SVC_SYNC_PRIV_H */
