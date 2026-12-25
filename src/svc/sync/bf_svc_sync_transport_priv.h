/**
 ******************************************************************************
 * @file    bf_svc_sync_transport_priv.h
 * @brief   M3 同步传输层内部共享状态与跨 TU 声明（仅限 bf_svc_sync_transport*.c 包含）。
 ******************************************************************************
 */
#ifndef BF_SVC_SYNC_TRANSPORT_PRIV_H
#define BF_SVC_SYNC_TRANSPORT_PRIV_H

#include "bf_svc_sync_priv.h"

#define BF_SYNC_TR_CONN_MAX 64u
#define BF_SYNC_TR_TICK_MS 1000u
#define BF_SYNC_TR_HB_MS 5000u
#define BF_SYNC_TR_HELLO_TIMEOUT_MS 5000u
#define BF_SYNC_TR_IDLE_TIMEOUT_MS 15000u
#define BF_SYNC_TR_GC_MS 86400000u
#define BF_SYNC_TR_BACKOFF_MIN_MS 1000u
#define BF_SYNC_TR_BACKOFF_MAX_MS 15000u
#define BF_SYNC_TR_PRIMARY_FAIL_LIMIT 2u
#define BF_SYNC_TR_FRAME_MAX (BF_CHAN_MAX_FRAME_RPC + DM_FRAME_HEAD + 1u)
#define BF_SYNC_TR_RX_BUF_MAX (BF_SYNC_TR_FRAME_MAX + 65536u)

typedef struct bf__sync_target
{
  bool_t bUsed;
  char acPeerID[BF_SYNC_DEV_CAP];
  char acHost[64];
  uint16 u16SyncPort;
  uint16 u16HttpPort;
  char acAltHost[64];
  uint16 u16AltSyncPort;
  uint16 u16AltHttpPort;
  uint32 u32PrimaryFailCnt;
  bool_t bUseAlt;
  uint64 u64NextDialMonoMs;
  uint32 u32BackoffMs;
  bool_t bDialing;
  bool_t bProbing;
} bf__sync_target_st;

typedef struct bf__sync_tr_state
{
  bool_t bRunning;
  uint16 u16ListenPort;
  uint32 u32ReconcileJobID;
  uint32 u32GcJobID;
  dm_tcp_st *pstListenTcp;
  dm_timer_st *pstTickTimer;
  bf_svc_sync_transport_hooks_st stHooks;
  bf__sync_conn_st *apstConns[BF_SYNC_TR_CONN_MAX];
  bf__sync_target_st astTargets[BF_SYNC_PEER_MAX];
} bf__sync_tr_state_st;

extern bf__sync_tr_state_st g_stTr;

/* 跨 TU 内部接口（bf_svc_sync_transport.c <-> bf_svc_sync_transport_rx.c） */
bf__sync_conn_st *sync__tr_find_authed_conn(dm_in const char *pcPeerID);
int sync__tr_send_framed_on_conn(dm_io bf__sync_conn_st *pstC, dm_in uint8 u8ChanID,
                                 dm_in uint16 u16OpID, dm_in uint32 u32Seq,
                                 dm_in const void *pvPayload, dm_in uint32 u32Len);
int sync__tr_peer_tx_cb(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                        dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser);
void sync__tr_close_conn(dm_io bf__sync_conn_st *pstC);

int sync__tr_send_hello(dm_io bf__sync_conn_st *pstC);
int sync__tr_send_hb_on_conn(dm_io bf__sync_conn_st *pstC, dm_in uint16 u16OpID,
                             dm_in uint64 u64NowMono);
void sync__tr_alloc_cb(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB);
void sync__tr_read_cb(dm_io dm_stream_st *pstS, dm_in ssize_t nRead, dm_in const dm_buf_st *pstB);

#endif /* BF_SVC_SYNC_TRANSPORT_PRIV_H */
