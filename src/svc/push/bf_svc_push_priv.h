/**
 ******************************************************************************
 * @file    bf_svc_push_priv.h
 * @brief   M2 推送服务内部私有头（连接/环形重放与在席状态机拆分共享契约）。
 ******************************************************************************
 */
#ifndef BF_SVC_PUSH_PRIV_H
#define BF_SVC_PUSH_PRIV_H

#include "bf_svc_push.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* M2 错误码与主题号常量（L2 严禁包含 api/bf_rpc_gen.h，本地对齐 schema/rpc_api.json） */
#define BF_PUSH__E_REPLAY_GAP (-202101)
#define BF_PUSH__E_BACKPRESSURE (-202102)

#define BF_PUSH__TOPIC_BOT 2u
#define BF_PUSH__TOPIC_TURN_STREAM 5u
#define BF_PUSH__TOPIC_TERM_STREAM 10u
#define BF_PUSH__TOPIC_VOICE 15u

#define BF_PUSH__SUB_MAX 128u
#define BF_PUSH__STREAM_HWM_BYTES (512u * 1024u)
#define BF_PUSH__RELIABLE_STALL_MS 30000u
#define BF_PUSH__RELIABLE_Q_CAP 256u

typedef struct bf__push_bot_slot
{
  bool_t bUsed;
  bf_push_presence_st stData;
  int64 i64LastDoneTurnID;
  uint64 u64LastTouchMonoMs;
  bool_t bRemoteOrigin;
  char acSourcePeerID[64];
  uint64 u64RemoteBootEpoch;
  uint64 u64RemotePresenceSeq;
} bf__push_bot_slot_st;

typedef struct bf__push_reliable_item
{
  uint64 u64GlobalSeq;
  uint16 u16TopicID;
  uint32 u32Len;
  uint8 *pu8Json;
} bf__push_reliable_item_st;

typedef struct bf__push_sub
{
  bool_t bUsed;
  bool_t bLocalOnly;
  dm_conn_id_t u64ConnID;
  uint32 u32TopicMask; /* 0 表示订阅全部主题 */
  uint32 u32TxQueuedBytes;
  uint64 u64StallSinceMs;
  bf__push_reliable_item_st astRelQ[BF_PUSH__RELIABLE_Q_CAP];
  uint32 u32RelHead;
  uint32 u32RelTail;
  uint32 u32RelCnt;
} bf__push_sub_st;

typedef struct bf_svc_push_stats
{
  uint64 u64GlobalSeq;
  uint64 u64PresenceSeq;
  uint64 u64EmitCount;
  uint64 u64PresenceEmitCount;
  uint64 u64StreamSentCount;
  uint64 u64BackpressureDrops;
  uint64 u64StaleTurnRejected;
  uint64 u64LeaseSweptCount;
} bf_svc_push_stats_st;

typedef void (*bf_svc_push_disconnect_fn)(dm_in dm_conn_id_t u64ConnID, dm_io void *pvUser);

typedef struct bf__push_mgr
{
  bool_t bInit;
  bf_svc_push_hooks_st stHooks;
  bf_svc_push_disconnect_fn pfDisconnect;
  void *pvDisconnectUser;
  bf_svc_push_state_cb pfStateCb;
  void *pvStateUser;
  uint64 u64OverrideMonoMs;
  uint64 u64BootEpoch;
  uint64 u64GlobalSeq;
  uint64 u64CurrentEmitSeq;
  uint64 u64GlobalPresenceSeq;
  uint32 u32SweepJobID;
  bf__push_bot_slot_st astBots[BF_PUSH_BOT_MAX];
  bf_push_ring_ent_st astRing[BF_PUSH_RING_CAP];
  bf__push_sub_st astSubs[BF_PUSH__SUB_MAX];
  bf_svc_push_stats_st stStats;
} bf__push_mgr_st;

extern bf__push_mgr_st g_stPush;

uint64 bf__push_now_mono_ms(void);
int bf__push_emit_internal(dm_in uint16 u16TopicID, dm_in const char *pcKey,
                           dm_in const void *pvJson, dm_in uint32 u32Len,
                           dm_in bool_t bRemoteOrigin);

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_PUSH_PRIV_H */
