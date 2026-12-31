/**
 ******************************************************************************
 * @file    bf_svc_push.h
 * @brief   M2 消息与状态推送服务公开契约（权威在席状态表、60s 租约、2048 槽环形重放）。
 ******************************************************************************
 */
#ifndef BF_SVC_PUSH_H
#define BF_SVC_PUSH_H

#include <dm/errno.h>
#include <dm/link.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_PUSH_BOT_MAX 512u
#define BF_PUSH_RING_CAP 2048u
#define BF_PUSH_ITEM_MAX_BYTES (512u * 1024u)
#define BF_PUSH_LEASE_MS 60000u
#define BF_PUSH_SWEEP_MS 3000u

/* 1:1 aligned with schema/wire_proto.json bot_presence_state (BF_WIRE_PRES_*, verified by
 * _Static_assert in L4 bf_rpc_peer_push.c to keep L2 svc/push DAG strictly push->sched). */
typedef enum bf_bot_presence_state
{
  BF_BOT_ST_IDLE = 0,
  BF_BOT_ST_QUEUED = 1,
  BF_BOT_ST_STARTING = 2,
  BF_BOT_ST_STREAMING = 3,
  BF_BOT_ST_CANCELLING = 4,
  BF_BOT_ST_THINKING = 5,
  BF_BOT_ST_TOOL_CALLING = 6,
  BF_BOT_ST_WAITING_USER = 7,
  BF_BOT_ST_PAUSED = 8,
  BF_BOT_ST_ERROR = 9,
  BF_BOT_ST_OFFLINE = 10
} bf_bot_presence_state_et;

typedef struct bf_push_presence
{
  int64 i64BotID;
  bf_bot_presence_state_et eState;
  uint64 u64BootEpoch;
  uint64 u64PresenceSeq;
  int64 i64ActiveTurnID;
  int64 i64ActiveConvID;
  char acBotUID[64];
  char acActiveTurnUID[128];
  char acActiveConvUID[64];
  char acExecDeviceID[64];
  bool_t bCanStop;
  uint64 u64LeaseExpireMs;
  uint64 u64LastHbMonoMs;
  uint64 u64StateChangedMonoMs;
  char acWaitKind[24];
  char acWaitRefID[64];
  char acErrorSummary[160];
  int64 i64LastCompletedAtMs;
  int64 i64TurnStartedMs;
} bf_push_presence_st;

typedef struct bf_push_presence_set
{
  int64 i64BotID;
  bf_bot_presence_state_et eState;
  int64 i64ActiveTurnID;
  int64 i64ActiveConvID;
  const char *pcBotUID;
  const char *pcActiveTurnUID;
  const char *pcActiveConvUID;
  const char *pcExecDeviceID;
  const char *pcWaitKind;
  const char *pcWaitRefID;
  const char *pcErrorSummary;
  int64 i64LastCompletedAtMs;
  int64 i64TurnStartedMs;
} bf_push_presence_set_st;

typedef struct bf_push_ring_ent
{
  uint64 u64GlobalSeq;
  uint16 u16TopicID;
  uint32 u32PayloadLen;
  uint8 *pu8Payload;
} bf_push_ring_ent_st;

typedef int (*bf_svc_push_send_fn)(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                                   dm_in const void *pvJson, dm_in uint32 u32Len,
                                   dm_io void *pvUser);
typedef void (*bf_svc_push_state_cb)(dm_in int64 i64BotID, dm_in bf_bot_presence_state_et eOldState,
                                     dm_in bf_bot_presence_state_et eNewState,
                                     dm_in const char *pcErrorSummary, dm_io void *pvUser);

typedef struct bf_svc_push_hooks
{
  bf_svc_push_send_fn pfSend;
  void *pvUser;
} bf_svc_push_hooks_st;

int bf_svc_push_init(dm_in const bf_svc_push_hooks_st *pstHooks);
void bf_svc_push_fini(void);
void bf_svc_push_reset_account_session(void);
int bf_svc_push_register_hooks(dm_in const bf_svc_push_hooks_st *pstHooks);
void bf_svc_push_set_state_cb(dm_in bf_svc_push_state_cb pfStateCb, dm_io void *pvUser);

uint64 push_get_boot_epoch(void);
uint64 push_get_global_seq(void);
uint64 push_get_current_emit_seq(void);
int push_check_replay_range(dm_in uint64 u64LastSeq, dm_out bool_t *pbNeedSnapshotOut,
                            dm_out uint32 *pu32PendingCountOut);
int push_presence_set(dm_in const bf_push_presence_set_st *pstSet);
int push_presence_set_remote(dm_in const char *pcSrcPeerID, dm_in uint64 u64RemoteBootEpoch,
                             dm_in uint64 u64RemoteSeq,
                             dm_in const bf_push_presence_set_st *pstSet);
int push_presence_get(dm_in int64 i64BotID, dm_out bf_push_presence_st *pstOut);
const char *push_presence_state_name(dm_in bf_bot_presence_state_et eState);
uint32 push_presence_list_all(dm_out bf_push_presence_st *pastOut, dm_in uint32 u32Cap);
uint32 push_presence_list_local_active(dm_out bf_push_presence_st *pastOut, dm_in uint32 u32Cap);
int push_presence_heartbeat(dm_in int64 i64BotID, dm_in int64 i64TurnID);
int push_presence_heartbeat_remote(dm_in const char *pcSrcPeerID, dm_in int64 i64BotID);
uint32 push_presence_clear_peer(dm_in const char *pcPeerID);
uint32 push_presence_sweep(dm_in uint64 u64NowMonoMs);
int bf_svc_push_sub_add_local_only(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32TopicMask);
int push_emit(dm_in uint16 u16TopicID, dm_in const char *pcKey, dm_in const void *pvJson,
              dm_in uint32 u32Len);
int push_emit_remote(dm_in uint16 u16TopicID, dm_in const char *pcKey, dm_in const void *pvJson,
                     dm_in uint32 u32Len);
int push_replay_since(dm_in dm_conn_id_t u64ConnID, dm_in uint64 u64LastSeq,
                      dm_out uint32 *pu32Replayed);

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_PUSH_H */
