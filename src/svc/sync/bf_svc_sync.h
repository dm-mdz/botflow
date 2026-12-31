/**
 ******************************************************************************
 * @file    bf_svc_sync.h
 * @brief   M3 跨设备通信与同步服务公开契约（4 通道隔离、100ms 防抖、30 天墓碑与 60s 摘要对账）。
 ******************************************************************************
 */
#ifndef BF_SVC_SYNC_H
#define BF_SVC_SYNC_H

#include <dm/db.h>
#include <dm/errno.h>
#include <dm/type.h>
#include "bf_wire_gen.h"

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_SYNC_DEBOUNCE_MIN_MS 50u
#define BF_SYNC_DEBOUNCE_DEFAULT_MS 100u
#define BF_SYNC_DEBOUNCE_MAX_MS 150u
#define BF_SYNC_DIRTY_MAX 512u
#define BF_SYNC_TOMBSTONE_KEEP_MS (30LL * 24LL * 3600LL * 1000LL)
#define BF_SYNC_RECONCILE_MS 60000u
#define BF_SYNC_FRAME_MAX (256u * 1024u)

typedef struct bf_sync_digest
{
  char acEntityType[32];
  char acSha256Hex[65];
  uint32 u32LiveCount;
  bool_t bTruncated;
  uint64 u64Epoch;
  char *pcLiveUidsJson;
} bf_sync_digest_st;

typedef int (*bf_sync_serialize_fn)(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                    dm_out char **ppcJsonOut, dm_io void *pvCtx);
typedef int (*bf_sync_apply_fn)(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                dm_in const char *pcJson, dm_io void *pvCtx);
typedef int (*bf_sync_delete_fn)(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_io void *pvCtx);
typedef int (*bf_sync_digest_fn)(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                 dm_io void *pvCtx);
typedef void (*bf_sync_after_commit_fn)(dm_in uint32 u32AppliedCount, dm_io void *pvCtx);
typedef bool_t (*bf_sync_resolve_proj_uid_fn)(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                              dm_in const char *pcJsonOpt,
                                              dm_out char *pcProjUidOut, dm_in size_t uCap,
                                              dm_io void *pvCtx);
typedef int (*bf_sync_list_page_fn)(dm_in dm_db_st *pstDb, dm_in int64 i64AfterMs,
                                    dm_in const char *pcAfterUid, dm_in uint32 u32Limit,
                                    dm_out char **ppcUidsJsonOut, dm_out uint32 *pu32CountOut,
                                    dm_out int64 *pi64NextMsOut, dm_out char *pcNextUidOut,
                                    dm_in size_t uNextUidCap, dm_out bool_t *pbHasMoreOut,
                                    dm_io void *pvCtx);

typedef struct bf_sync_entity_reg
{
  const char *pcEntityType;
  uint32 u32SchemaVer;
  bool_t bPrimaryAuthoritative;
  bf_sync_serialize_fn pfSerialize;
  bf_sync_apply_fn pfApply;
  bf_sync_delete_fn pfDelete;
  bf_sync_digest_fn pfDigest;
  bf_sync_after_commit_fn pfAfterCommit;
  void *pvCtx;
  bool_t bProjectScoped;
  bf_sync_resolve_proj_uid_fn pfResolveProjUid;
  bf_sync_list_page_fn pfListPage;
} bf_sync_entity_reg_st;

typedef void (*bf_svc_sync_applied_cb)(dm_in const char *pcEntityType, dm_in uint32 u32Count,
                                       dm_io void *pvUser);

typedef struct bf_svc_sync_opt
{
  const char *pcLocalDeviceID;
  uint32 u32DebounceMs;
  bf_svc_sync_applied_cb pfOnApplied;
  void *pvUser;
} bf_svc_sync_opt_st;

typedef struct bf_sync_hello_info
{
  char acDeviceID[64];
  char acName[128];
  char acOs[32];
  char acFormFactor[32];
  char acRole[16];
  uint32 u32RoleTier;
  uint64 u64ClusterEpoch;
  char acPrimaryDeviceID[64];
  char acGroupTag[40];
  char acEd25519PubHex[65];
  char acNonce[40];
  char acSigHex[129];
} bf_sync_hello_info_st;

typedef int (*bf_sync_build_hello_fn)(dm_in const char *pcNonce,
                                      dm_out bf_sync_hello_info_st *pstOut, dm_io void *pvUser);
typedef int (*bf_sync_verify_peer_fn)(dm_in const bf_sync_hello_info_st *pstPeer,
                                      dm_in const char *pcRemoteIp, dm_in uint16 u16SyncPort,
                                      dm_io void *pvUser);
typedef void (*bf_sync_heartbeat_rx_fn)(dm_in const char *pcPeerID, dm_in uint32 u32RttMs,
                                        dm_in uint64 u64RemoteEpoch,
                                        dm_in const char *pcRemotePrimary, dm_io void *pvUser);
typedef void (*bf_sync_peer_lost_fn)(dm_in const char *pcPeerID, dm_in const char *pcReason,
                                     dm_io void *pvUser);
typedef void (*bf_sync_peer_authed_fn)(dm_in const char *pcPeerID, dm_io void *pvUser);
typedef bool_t (*bf_sync_proj_allowed_fn)(dm_in const char *pcProjUID, dm_io void *pvUser);
typedef void (*bf_sync_blob_rx_fn)(dm_in const char *pcPeerID, dm_in uint16 u16SubOp,
                                   dm_in const uint8 *pu8Data, dm_in uint32 u32Len,
                                   dm_io void *pvUser);
typedef void (*bf_sync_rpc_resp_cb)(dm_in int iRc, dm_in const char *pcRespJson,
                                    dm_in size_t uRespLen, dm_io void *pvUser);
typedef void (*bf_sync_rpc_req_rx_fn)(dm_in const char *pcSrcPeerID, dm_in uint32 u32ReqID,
                                      dm_in uint32 u32LinkID, dm_in uint8 u8FrameFlags,
                                      dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                      dm_io void *pvUser);
typedef void (*bf_sync_stream_rx_fn)(dm_in const char *pcSrcPeerID, dm_in uint8 u8ChanID,
                                     dm_in uint16 u16SubOp, dm_in const uint8 *pu8Data,
                                     dm_in uint32 u32Len, dm_io void *pvUser);
typedef void (*bf_sync_stream_peer_lost_fn)(dm_in const char *pcPeerID, dm_io void *pvUser);
typedef void (*bf_sync_stream_peer_authed_fn)(dm_in const char *pcPeerID, dm_io void *pvUser);
typedef void (*bf_sync_flush_done_cb)(dm_in int iRc, dm_io void *pvUser);

typedef struct bf_svc_sync_transport_hooks
{
  bf_sync_build_hello_fn pfBuildHello;
  bf_sync_verify_peer_fn pfVerifyPeer;
  bf_sync_heartbeat_rx_fn pfOnHeartbeat;
  bf_sync_peer_lost_fn pfOnPeerLost;
  bf_sync_peer_authed_fn pfOnPeerAuthed;
  bf_sync_proj_allowed_fn pfIsProjSyncEnabled;
  bf_sync_blob_rx_fn pfOnBlobFrame;
  bf_sync_rpc_req_rx_fn pfOnRpcReq;
  void *pvUser;
} bf_svc_sync_transport_hooks_st;

int bf_svc_sync_init(dm_in const bf_svc_sync_opt_st *pstOpt);
void bf_svc_sync_fini(void);
void bf_svc_sync_set_epoch(dm_in uint64 u64ClusterEpoch, dm_in bool_t bIsPrimary);
void bf_svc_sync_set_primary(dm_in const char *pcPrimaryDevID);
bool_t bf_svc_sync_is_direct_peer(dm_in const char *pcPeerID);

int bf_svc_sync_transport_start(dm_in uint16 u16Port,
                                dm_in const bf_svc_sync_transport_hooks_st *pstHooks);
void bf_svc_sync_transport_stop(void);
uint16 bf_svc_sync_transport_port(void);
uint32 bf_svc_sync_transport_ping_all(void);
int bf_svc_sync_transport_ensure_peer(dm_in const char *pcPeerID, dm_in const char *pcHost,
                                      dm_in uint16 u16SyncPort, dm_in uint16 u16HttpPort);
void bf_svc_sync_transport_remove_peer(dm_in const char *pcPeerID);
int bf_svc_sync_request_catchup(dm_in const char *pcPeerIDOpt);
int bf_svc_sync_send_blob(dm_in const char *pcPeerID, dm_in uint16 u16SubOp,
                          dm_in const void *pvPayload, dm_in uint32 u32Len);
int bf_svc_sync_rpc_call(dm_in const char *pcTargetPeerID, dm_in uint32 u32LinkID,
                         dm_in uint8 u8FrameFlags, dm_in const char *pcReqJson,
                         dm_in size_t uReqLen, dm_in uint32 u32TimeoutMs,
                         dm_in bf_sync_rpc_resp_cb pfCb, dm_io void *pvUser);
bool_t bf_svc_sync_rpc_resolve_primary(dm_out char *pcPrimaryOut, dm_in size_t uCap);
int bf_svc_sync_rpc_call_peer_checked(dm_in const char *pcTargetPeerID, dm_in uint32 u32LinkID,
                                      dm_in uint8 u8FrameFlags, dm_in const char *pcReqJson,
                                      dm_in size_t uReqLen, dm_in uint32 u32TimeoutMs,
                                      dm_in bf_sync_rpc_resp_cb pfCb, dm_io void *pvUser);
int bf_svc_sync_rpc_call_primary(dm_in uint32 u32LinkID, dm_in uint8 u8FrameFlags,
                                 dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                 dm_in uint32 u32TimeoutMs, dm_in bf_sync_rpc_resp_cb pfCb,
                                 dm_io void *pvUser);
int bf_svc_sync_rpc_reply(dm_in const char *pcDstPeerID, dm_in uint32 u32ReqID, dm_in int iRc,
                          dm_in const char *pcRespJson, dm_in size_t uRespLen);
bool_t bf_svc_sync_has_authed_peer(dm_in const char *pcPeerIDOpt);
uint32 bf_svc_sync_list_authed_peers(dm_out char aacPeerIDs[][64], dm_in uint32 u32Cap);

int sync_register_entity(dm_in const bf_sync_entity_reg_st *pstReg);
int sync_notify_change(dm_in const char *pcEntityType, dm_in const char *pcUid,
                       dm_in const char *pcJsonOpt);
int sync_notify_delete(dm_in const char *pcEntityType, dm_in const char *pcUid);
int sync_record_delete_tombstone_db(dm_in dm_db_st *pstDb, dm_in const char *pcEntityType,
                                    dm_in const char *pcUid);
int sync_flush_now(dm_in dm_db_st *pstDb, dm_in const char *pcTargetPeerID);
int sync_flush_async(dm_in const char *pcTargetPeerID, dm_in bf_sync_flush_done_cb pfDone,
                     dm_io void *pvUser);
void sync_quiesce_drop_pending(void);
int sync_trigger_reconcile(dm_in const char *pcReason);
typedef void (*bf_sync_oplog_pull_done_cb)(dm_in int iRc, dm_in const char *pcRawRespJsonOpt,
                                           dm_io void *pvUser);

int sync_oplog_pull_db(dm_in dm_db_st *pstDb, dm_in const char *pcPeerID, dm_in int64 i64SinceMs,
                       dm_in int64 i64NowMs, dm_out char **ppcRespJson);
int sync_oplog_pull_async(dm_in const char *pcPeerID, dm_in int64 i64SinceMs, dm_in int64 i64NowMs,
                          dm_in bf_sync_oplog_pull_done_cb pfDone, dm_io void *pvUser);
int peer_send_chan(dm_in const char *pcPeerID, dm_in uint8 u8ChanID, dm_in const void *pvData,
                   dm_in uint32 u32Len);

/* BF-523: Channel 2 PTY 推流 + Channel 4 CUA 画面媒体推流与 L4 回调登记 */
void bf_svc_sync_stream_set_rx_cb(dm_in bf_sync_stream_rx_fn pfOnRx, dm_io void *pvUser);
void bf_svc_sync_stream_set_peer_lost_cb(dm_in bf_sync_stream_peer_lost_fn pfOnLost,
                                         dm_io void *pvUser);
void bf_svc_sync_stream_set_peer_authed_cb(dm_in bf_sync_stream_peer_authed_fn pfOnAuthed,
                                           dm_io void *pvUser);
int bf_svc_sync_stream_push_pty(dm_in const char *pcDstPeerID, dm_in uint16 u16TopicID,
                                dm_in const void *pvJson, dm_in uint32 u32Len);
int bf_svc_sync_stream_push_media(dm_in const char *pcDstPeerID, dm_in uint16 u16SubOp,
                                  dm_in const void *pvPayload, dm_in uint32 u32Len);
void bf_svc_sync_stream_on_media_frame(dm_in const char *pcSrcPeerID, dm_in uint16 u16SubOp,
                                       dm_in const uint8 *pu8Data, dm_in uint32 u32Len);
void bf_svc_sync_stream_on_peer_lost(dm_in const char *pcPeerID);
void bf_svc_sync_stream_on_peer_authed(dm_in const char *pcPeerID);

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_SYNC_H */
