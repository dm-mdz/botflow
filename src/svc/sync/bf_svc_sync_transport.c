/**
 ******************************************************************************
 * @file    bf_svc_sync_transport.c
 * @brief   M3 跨设备 4 通道 TCP 传输、Ed25519 HELLO 互认、10s 心跳（D4）、
 *          delta 接收/星型中继、60s 摘要对账、24h 墓碑 GC 与断线 oplog_pull 补齐。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.sync.tr"

#include "bf_svc_sync_transport_priv.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"
#include "svc/sched/bf_svc_sched.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bf__sync_tr_state_st g_stTr;
static uint32 g_u32SyncTrClosing = 0u;
static uint64 g_u64TrGen = 0u;
static bool_t g_bTrTickArmed = DM_FALSE;
static bool_t g_bTrSchedHeld = DM_FALSE;
static bf_dfx_rl_bucket_st g_stSyncSwitchAltRlBkt;
static bf_dfx_rl_bucket_st g_stSyncProbeMisRlBkt;

static void sync__tr_dial_target(dm_io bf__sync_target_st *pstT);
static void sync__tr_kick_target(dm_io bf__sync_target_st *pstT);

uint64 sync__tr_gen(void)
{
  return g_u64TrGen;
}

void sync__tr_closing_inc(void)
{
  g_u32SyncTrClosing++;
}

void sync__tr_closing_dec(void)
{
  if (g_u32SyncTrClosing > 0u)
  {
    g_u32SyncTrClosing--;
  }
}

static bf__sync_target_st *sync__tr_find_target(dm_in const char *pcPeerID)
{
  uint32 u32I = 0u;
  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
  {
    if ((DM_TRUE == g_stTr.astTargets[u32I].bUsed) &&
        (0 == strcmp(g_stTr.astTargets[u32I].acPeerID, pcPeerID)))
    {
      return &g_stTr.astTargets[u32I];
    }
  }
  return NULL;
}

static bf__sync_target_st *sync__tr_get_or_alloc_target(dm_in const char *pcPeerID)
{
  bf__sync_target_st *pstT = sync__tr_find_target(pcPeerID);
  uint32 u32I = 0u;
  if (NULL != pstT)
  {
    return pstT;
  }
  for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
  {
    if (DM_FALSE == g_stTr.astTargets[u32I].bUsed)
    {
      pstT = &g_stTr.astTargets[u32I];
      memset(pstT, 0, sizeof(*pstT));
      pstT->bUsed = DM_TRUE;
      bf_str_copy(pstT->acPeerID, sizeof(pstT->acPeerID), pcPeerID);
      pstT->u32BackoffMs = BF_SYNC_TR_BACKOFF_MIN_MS;
      return pstT;
    }
  }
  return NULL;
}

static void sync__tr_target_active_addr(dm_in const bf__sync_target_st *pstT,
                                        dm_out const char **ppcHost, dm_out uint16 *pu16SyncPort,
                                        dm_out uint16 *pu16HttpPort, dm_out bool_t *pbUsedAlt)
{
  bool_t bUseAlt = DM_FALSE;
  if ((DM_TRUE == pstT->bUseAlt) && ('\0' != pstT->acAltHost[0]))
  {
    bUseAlt = DM_TRUE;
  }
  else if (('\0' == pstT->acHost[0]) && ('\0' != pstT->acAltHost[0]))
  {
    bUseAlt = DM_TRUE;
  }
  if (DM_TRUE == bUseAlt)
  {
    *ppcHost = pstT->acAltHost;
    *pu16SyncPort = pstT->u16AltSyncPort;
    *pu16HttpPort = pstT->u16AltHttpPort;
    *pbUsedAlt = DM_TRUE;
    return;
  }
  *ppcHost = pstT->acHost;
  *pu16SyncPort = pstT->u16SyncPort;
  *pu16HttpPort = pstT->u16HttpPort;
  *pbUsedAlt = DM_FALSE;
}

static bool_t sync__tr_note_dial_fail(dm_io bf__sync_target_st *pstT, dm_in bool_t bUsedAlt)
{
  uint64 u64Now = (uint64)bf_now_mono_ms();
  if (NULL == pstT)
  {
    return DM_FALSE;
  }
  pstT->u32BackoffMs = (pstT->u32BackoffMs < BF_SYNC_TR_BACKOFF_MAX_MS) ? (pstT->u32BackoffMs * 2u)
                                                                        : BF_SYNC_TR_BACKOFF_MAX_MS;
  pstT->u64NextDialMonoMs = u64Now + (uint64)pstT->u32BackoffMs;
  if (DM_FALSE == bUsedAlt)
  {
    if (pstT->u16HttpPort > 0u)
    {
      pstT->u16SyncPort = 0u;
    }
    pstT->u32PrimaryFailCnt++;
    if ((pstT->u32PrimaryFailCnt >= BF_SYNC_TR_PRIMARY_FAIL_LIMIT) && ('\0' != pstT->acAltHost[0]))
    {
      pstT->bUseAlt = DM_TRUE;
      pstT->u32BackoffMs = BF_SYNC_TR_BACKOFF_MIN_MS;
      pstT->u64NextDialMonoMs = u64Now;
      BF_DFX_INFO_RL(&g_stSyncSwitchAltRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                     (&(bf_dfx_ctx_st){.pcOp = "SYNC_PEER_SWITCH_ALT"}), "peer=%s fails=%u alt=%s",
                     pstT->acPeerID, (unsigned)pstT->u32PrimaryFailCnt, pstT->acAltHost);
      return DM_TRUE;
    }
    return DM_FALSE;
  }
  if (pstT->u16AltHttpPort > 0u)
  {
    pstT->u16AltSyncPort = 0u;
  }
  if ('\0' != pstT->acHost[0])
  {
    pstT->bUseAlt = DM_FALSE;
    pstT->u32PrimaryFailCnt = 0u;
  }
  return DM_FALSE;
}

bf__sync_conn_st *sync__tr_find_authed_conn(dm_in const char *pcPeerID)
{
  uint32 u32I = 0u;
  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_SYNC_TR_CONN_MAX; u32I++)
  {
    bf__sync_conn_st *pstC = g_stTr.apstConns[u32I];
    if ((NULL != pstC) && (DM_FALSE == pstC->bClosing) && (DM_TRUE == pstC->bAuthed) &&
        (0 == strcmp(pstC->acPeerID, pcPeerID)))
    {
      return pstC;
    }
  }
  return NULL;
}

static bf__sync_conn_st *sync__tr_alloc_conn(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_SYNC_TR_CONN_MAX; u32I++)
  {
    if (NULL == g_stTr.apstConns[u32I])
    {
      bf__sync_conn_st *pstC =
          (bf__sync_conn_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_UV_TCP);
      if (NULL == pstC)
      {
        return NULL;
      }
      pstC->u32Slot = u32I;
      pstC->u64Gen = g_u64TrGen;
      g_stTr.apstConns[u32I] = pstC;
      return pstC;
    }
  }
  return NULL;
}

static int sync__tr_write_chan_frame(dm_io bf__sync_conn_st *pstC, dm_in uint8 u8ChanID,
                                     dm_in const uint8 *pu8DmFrame, dm_in uint32 u32DmFrameLen)
{
  if ((NULL == pstC) || (DM_TRUE == pstC->bClosing) || (DM_FALSE == pstC->bConnected))
  {
    return DM_LINK_ERR_STATE;
  }
  return sync__tr_write_stream_chan(&pstC->stTcp, u8ChanID, pu8DmFrame, u32DmFrameLen);
}

int sync__tr_send_framed_on_conn(dm_io bf__sync_conn_st *pstC, dm_in uint8 u8ChanID,
                                 dm_in uint16 u16OpID, dm_in uint32 u32Seq,
                                 dm_in const void *pvPayload, dm_in uint32 u32Len)
{
  if ((NULL == pstC) || (DM_TRUE == pstC->bClosing) || (DM_FALSE == pstC->bConnected))
  {
    return DM_LINK_ERR_STATE;
  }
  return sync__tr_send_stream_framed(&pstC->stTcp, u8ChanID, u16OpID, u32Seq, pvPayload, u32Len);
}

int sync__tr_peer_tx_cb(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                        dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  bf__sync_conn_st *pstC = (bf__sync_conn_st *)pvUser;
  if ((NULL == pstC) || (pstC->u64Gen != g_u64TrGen) || (DM_TRUE == pstC->bClosing) ||
      (0 != strcmp(pstC->acPeerID, pcPeerID)))
  {
    pstC = sync__tr_find_authed_conn(pcPeerID);
  }
  if (NULL == pstC)
  {
    return DM_LINK_ERR_STATE;
  }
  return sync__tr_write_chan_frame(pstC, u8ChanID, pu8Frame, u32Len);
}

static void sync__tr_on_conn_closed(dm_io dm_handle_st *pstHandle)
{
  bf__sync_conn_st *pstC = (bf__sync_conn_st *)pstHandle->data;
  char acPeer[BF_SYNC_DEV_CAP];
  bool_t bNotifyLost = DM_FALSE;
  bool_t bTimedOut = DM_FALSE;
  bool_t bSameGen = DM_FALSE;

  if (NULL == pstC)
  {
    sync__tr_closing_dec();
    return;
  }
  bf_str_copy(acPeer, sizeof(acPeer), pstC->acPeerID);
  bTimedOut = pstC->bTimedOut;
  bSameGen = (pstC->u64Gen == g_u64TrGen) ? DM_TRUE : DM_FALSE;
  if (('\0' != acPeer[0]) && (NULL == sync__tr_find_authed_conn(acPeer)))
  {
    if (DM_TRUE == g_stSync.bInited)
    {
      sync__page_catchup_cancel_peer(acPeer);
      sync_peer_disconnect(acPeer);
    }
    if (DM_TRUE == bSameGen)
    {
      bf__sync_target_st *pstT = sync__tr_find_target(acPeer);
      if (NULL != pstT)
      {
        pstT->bDialing = DM_FALSE;
        if ((DM_TRUE == bTimedOut) || (DM_TRUE == pstC->bWasAuthed))
        {
          pstT->u32BackoffMs = (pstT->u32BackoffMs < BF_SYNC_TR_BACKOFF_MAX_MS)
                                   ? (pstT->u32BackoffMs * 2u)
                                   : BF_SYNC_TR_BACKOFF_MAX_MS;
          pstT->u64NextDialMonoMs = (uint64)bf_now_mono_ms() + (uint64)pstT->u32BackoffMs;
        }
      }
      if ((DM_TRUE == pstC->bWasAuthed) || (DM_TRUE == bTimedOut))
      {
        bNotifyLost = DM_TRUE;
      }
    }
  }
  else if (DM_TRUE == bSameGen)
  {
    bf__sync_target_st *pstT = sync__tr_find_target(acPeer);
    if (NULL != pstT)
    {
      pstT->bDialing = DM_FALSE;
    }
  }
  if (NULL != pstC->pu8Rx)
  {
    dm_free_tag(pstC->pu8Rx);
    pstC->pu8Rx = NULL;
  }
  dm_free_tag(pstC);
  sync__tr_closing_dec();

  if ((DM_TRUE == bNotifyLost) && (DM_TRUE == g_stTr.bRunning) &&
      (NULL != g_stTr.stHooks.pfOnPeerLost))
  {
    g_stTr.stHooks.pfOnPeerLost(acPeer, (DM_TRUE == bTimedOut) ? "timeout" : "closed",
                                g_stTr.stHooks.pvUser);
  }
}

void sync__tr_close_conn(dm_io bf__sync_conn_st *pstC)
{
  if ((NULL == pstC) || (DM_TRUE == pstC->bClosing))
  {
    return;
  }
  pstC->bClosing = DM_TRUE;
  pstC->bConnected = DM_FALSE;
  pstC->bAuthed = DM_FALSE;
  if ((pstC->u64Gen == g_u64TrGen) && (pstC->u32Slot < BF_SYNC_TR_CONN_MAX) &&
      (g_stTr.apstConns[pstC->u32Slot] == pstC))
  {
    g_stTr.apstConns[pstC->u32Slot] = NULL;
    sync__tr_tick_sync();
  }
  if (DM_TRUE == pstC->bTcpInited)
  {
    if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
    {
      (void)dm_read_stop((dm_stream_st *)&pstC->stTcp);
      sync__tr_closing_inc();
      dm_close((dm_handle_st *)&pstC->stTcp, sync__tr_on_conn_closed);
    }
  }
  else
  {
    if (NULL != pstC->pu8Rx)
    {
      dm_free_tag(pstC->pu8Rx);
    }
    dm_free_tag(pstC);
  }
}

bool_t sync__tr_is_running(void)
{
  return g_stTr.bRunning;
}

void sync__tr_rx_backpressure_set(dm_in const char *pcPeerIDOpt, dm_in bool_t bPause)
{
  uint32 u32I = 0u;
  uint64 u64NowMono = 0u;

  if (DM_FALSE == g_stTr.bRunning)
  {
    return;
  }
  if (DM_FALSE == bPause)
  {
    u64NowMono = (uint64)bf_now_mono_ms();
  }
  for (u32I = 0u; u32I < BF_SYNC_TR_CONN_MAX; u32I++)
  {
    bf__sync_conn_st *pstC = g_stTr.apstConns[u32I];
    if ((NULL == pstC) || (DM_TRUE == pstC->bClosing) || (DM_FALSE == pstC->bConnected) ||
        (DM_FALSE == pstC->bAuthed))
    {
      continue;
    }
    if ((NULL != pcPeerIDOpt) && ('\0' != pcPeerIDOpt[0]) &&
        (0 != strcmp(pstC->acPeerID, pcPeerIDOpt)))
    {
      continue;
    }
    if ((DM_TRUE == bPause) && (DM_FALSE == pstC->bReadPaused))
    {
      (void)dm_read_stop((dm_stream_st *)&pstC->stTcp);
      pstC->bReadPaused = DM_TRUE;
    }
    else if ((DM_FALSE == bPause) && (DM_TRUE == pstC->bReadPaused))
    {
      pstC->bReadPaused = DM_FALSE;
      pstC->u64LastRxMonoMs = u64NowMono;
      if (0 != dm_read_start((dm_stream_st *)&pstC->stTcp, sync__tr_alloc_cb, sync__tr_read_cb))
      {
        sync__tr_close_conn(pstC);
      }
    }
  }
}

bool_t sync__tr_is_proj_enabled(dm_in const char *pcProjUID)
{
  if (NULL != g_stTr.stHooks.pfIsProjSyncEnabled)
  {
    return g_stTr.stHooks.pfIsProjSyncEnabled(pcProjUID, g_stTr.stHooks.pvUser);
  }
  return DM_TRUE;
}

static void sync__tr_on_accept(dm_io dm_stream_st *pstSrv, dm_in int iStatus)
{
  bf__sync_conn_st *pstC = NULL;
  struct sockaddr_storage stPeerAddr;
  int iAddrLen = (int)sizeof(stPeerAddr);

  if ((iStatus < 0) || (DM_FALSE == g_stTr.bRunning))
  {
    return;
  }
  pstC = sync__tr_alloc_conn();
  if (NULL == pstC)
  {
    return;
  }
  pstC->bInbound = DM_TRUE;
  if (0 != dm_tcp_init(dm_default_loop(), &pstC->stTcp))
  {
    sync__tr_close_conn(pstC);
    return;
  }
  pstC->bTcpInited = DM_TRUE;
  pstC->stTcp.data = pstC;
  if (0 != dm_accept(pstSrv, (dm_stream_st *)&pstC->stTcp))
  {
    sync__tr_close_conn(pstC);
    return;
  }
  (void)dm_tcp_nodelay(&pstC->stTcp, 1);
  memset(&stPeerAddr, 0, sizeof(stPeerAddr));
  if (0 == dm_tcp_getpeername(&pstC->stTcp, (struct sockaddr *)&stPeerAddr, &iAddrLen))
  {
    (void)dm_ip4_name((const struct sockaddr_in *)&stPeerAddr, pstC->acRemoteIp,
                      sizeof(pstC->acRemoteIp));
  }
  pstC->bConnected = DM_TRUE;
  pstC->u64ConnectMonoMs = (uint64)bf_now_mono_ms();
  pstC->u64LastRxMonoMs = pstC->u64ConnectMonoMs;
  if (0 != dm_read_start((dm_stream_st *)&pstC->stTcp, sync__tr_alloc_cb, sync__tr_read_cb))
  {
    sync__tr_close_conn(pstC);
  }
  else
  {
    sync__tr_tick_sync();
  }
}

static void sync__tr_on_connect(dm_io dm_connect_st *pstReq, dm_in int iStatus)
{
  bf__sync_conn_st *pstC = (bf__sync_conn_st *)pstReq->data;
  bf__sync_target_st *pstT = NULL;

  if ((NULL == pstC) || (DM_TRUE == pstC->bClosing))
  {
    return;
  }
  if (pstC->u64Gen == g_u64TrGen)
  {
    pstT = sync__tr_find_target(pstC->acPeerID);
  }
  if (NULL != pstT)
  {
    pstT->bDialing = DM_FALSE;
  }
  if ((iStatus < 0) || (DM_FALSE == g_stTr.bRunning))
  {
    bool_t bSwitchedAlt = sync__tr_note_dial_fail(pstT, pstC->bUsedAlt);
    sync__tr_close_conn(pstC);
    if ((DM_TRUE == bSwitchedAlt) && (DM_TRUE == g_stTr.bRunning) && (NULL != pstT))
    {
      sync__tr_kick_target(pstT);
    }
    return;
  }
  (void)dm_tcp_nodelay(&pstC->stTcp, 1);
  pstC->bConnected = DM_TRUE;
  pstC->u64ConnectMonoMs = (uint64)bf_now_mono_ms();
  pstC->u64LastRxMonoMs = pstC->u64ConnectMonoMs;
  if (0 != dm_read_start((dm_stream_st *)&pstC->stTcp, sync__tr_alloc_cb, sync__tr_read_cb))
  {
    sync__tr_close_conn(pstC);
    return;
  }
  if (DM_OK != sync__tr_send_hello(pstC))
  {
    sync__tr_close_conn(pstC);
  }
}

static void sync__tr_dial_tcp(dm_io bf__sync_target_st *pstT, dm_in const char *pcDialIp,
                              dm_in uint16 u16DialPort, dm_in const char *pcLogRemoteIp,
                              dm_in uint16 u16LogRemotePort, dm_in bool_t bUsedAlt)
{
  bf__sync_conn_st *pstC = NULL;
  struct sockaddr_in stAddr;

  if ((DM_FALSE == g_stTr.bRunning) || (NULL == pstT) ||
      (NULL != sync__tr_find_authed_conn(pstT->acPeerID)))
  {
    if (NULL != pstT)
    {
      pstT->bDialing = DM_FALSE;
    }
    return;
  }
  memset(&stAddr, 0, sizeof(stAddr));
  if (0 != dm_ip4_addr(pcDialIp, (int)u16DialPort, &stAddr))
  {
    pstT->bDialing = DM_FALSE;
    if (DM_TRUE == sync__tr_note_dial_fail(pstT, bUsedAlt))
    {
      sync__tr_kick_target(pstT);
    }
    return;
  }
  pstC = sync__tr_alloc_conn();
  if (NULL == pstC)
  {
    pstT->bDialing = DM_FALSE;
    return;
  }
  pstC->bUsedAlt = bUsedAlt;
  bf_str_copy(pstC->acPeerID, sizeof(pstC->acPeerID), pstT->acPeerID);
  bf_str_copy(pstC->acRemoteIp, sizeof(pstC->acRemoteIp), pcLogRemoteIp);
  pstC->u16RemoteSyncPort = u16LogRemotePort;
  if (0 != dm_tcp_init(dm_default_loop(), &pstC->stTcp))
  {
    pstT->bDialing = DM_FALSE;
    sync__tr_close_conn(pstC);
    return;
  }
  pstC->bTcpInited = DM_TRUE;
  pstC->stTcp.data = pstC;
  pstC->stConnReq.data = pstC;
  pstC->u64ConnectMonoMs = (uint64)bf_now_mono_ms();
  pstC->u64LastRxMonoMs = pstC->u64ConnectMonoMs;
  pstT->bDialing = DM_TRUE;
  if (0 != dm_tcp_connect(&pstC->stConnReq, &pstC->stTcp, (const struct sockaddr *)&stAddr,
                          sync__tr_on_connect))
  {
    bool_t bSwitchedAlt = sync__tr_note_dial_fail(pstT, bUsedAlt);
    pstT->bDialing = DM_FALSE;
    sync__tr_close_conn(pstC);
    if (DM_TRUE == bSwitchedAlt)
    {
      sync__tr_kick_target(pstT);
    }
  }
}

static void sync__tr_dial_target(dm_io bf__sync_target_st *pstT)
{
  const char *pcHost = NULL;
  uint16 u16SyncPort = 0u;
  uint16 u16HttpPort = 0u;
  bool_t bUsedAlt = DM_FALSE;

  if ((DM_FALSE == g_stTr.bRunning) || (NULL == pstT) || (DM_TRUE == pstT->bDialing) ||
      (NULL != sync__tr_find_authed_conn(pstT->acPeerID)))
  {
    return;
  }
  sync__tr_target_active_addr(pstT, &pcHost, &u16SyncPort, &u16HttpPort, &bUsedAlt);
  if ((0u == u16SyncPort) || (NULL == pcHost) || ('\0' == pcHost[0]))
  {
    return;
  }
  sync__tr_dial_tcp(pstT, pcHost, u16SyncPort, pcHost, u16SyncPort, bUsedAlt);
}

static void sync__tr_kick_target(dm_io bf__sync_target_st *pstT)
{
  const char *pcHost = NULL;
  uint16 u16SyncPort = 0u;
  uint16 u16HttpPort = 0u;
  bool_t bUsedAlt = DM_FALSE;

  if ((DM_FALSE == g_stTr.bRunning) || (NULL == pstT) ||
      (NULL != sync__tr_find_authed_conn(pstT->acPeerID)))
  {
    return;
  }
  sync__tr_target_active_addr(pstT, &pcHost, &u16SyncPort, &u16HttpPort, &bUsedAlt);
  if ((NULL == pcHost) || ('\0' == pcHost[0]))
  {
    return;
  }
  sync__tr_tick_sync();
  if (u16SyncPort > 0u)
  {
    sync__tr_dial_target(pstT);
  }
  else if ((u16HttpPort > 0u) && (DM_FALSE == pstT->bProbing))
  {
    pstT->u64NextDialMonoMs = (uint64)bf_now_mono_ms() + 2000u;
    pstT->bProbing = DM_TRUE;
    sync__tr_start_http_probe(pstT->acPeerID, pcHost, u16HttpPort, bUsedAlt);
  }
}

void sync__tr_on_probe_done(dm_in const char *pcPeerID, dm_in const char *pcRealIDOpt,
                            dm_in uint16 u16SyncPort, dm_in bool_t bUsedAlt, dm_in bool_t bOk)
{
  bf__sync_target_st *pstT = sync__tr_find_target(pcPeerID);
  if (NULL == pstT)
  {
    return;
  }
  pstT->bProbing = DM_FALSE;
  if ((DM_TRUE == bOk) && (u16SyncPort > 0u))
  {
    if ((0 != strncmp(pstT->acPeerID, "seed_", 5u)) && (NULL != pcRealIDOpt) &&
        ('\0' != pcRealIDOpt[0]) && (0 != strcmp(pcRealIDOpt, pstT->acPeerID)))
    {
      BF_DFX_INFO_RL(&g_stSyncProbeMisRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                     (&(bf_dfx_ctx_st){.pcOp = "SYNC_PROBE_ID_MISMATCH"}), "target=%s got=%s",
                     pstT->acPeerID, pcRealIDOpt);
      pstT->u16SyncPort = 0u;
      pstT->u16AltSyncPort = 0u;
      pstT->u32BackoffMs = BF_SYNC_TR_BACKOFF_MAX_MS;
      pstT->u64NextDialMonoMs = (uint64)bf_now_mono_ms() + (uint64)BF_SYNC_TR_BACKOFF_MAX_MS;
      return;
    }
    if ((0 == strncmp(pstT->acPeerID, "seed_", 5u)) && (NULL != pcRealIDOpt) &&
        ('\0' != pcRealIDOpt[0]) && (0 != strcmp(pcRealIDOpt, g_stSync.acLocalDevID)))
    {
      bf_str_copy(pstT->acPeerID, sizeof(pstT->acPeerID), pcRealIDOpt);
    }
    if (DM_TRUE == bUsedAlt)
    {
      pstT->u16AltSyncPort = u16SyncPort;
    }
    else
    {
      pstT->u16SyncPort = u16SyncPort;
    }
    sync__tr_dial_target(pstT);
    return;
  }
  if (DM_TRUE == sync__tr_note_dial_fail(pstT, bUsedAlt))
  {
    sync__tr_kick_target(pstT);
  }
  sync__tr_tick_sync();
}

/* ========================================================================== */
/* 周期维护：重连退避、10s CTRL 心跳（D4）、M5 60s 对账与 24h 墓碑 GC          */
/* ========================================================================== */

static void sync__tr_on_tick(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  uint64 u64NowMono = (uint64)bf_now_mono_ms();
  uint32 u32I = 0u;

  (void)pstCtx;
  (void)pvUser;
  if (DM_FALSE == g_stTr.bRunning)
  {
    return;
  }
  for (u32I = 0u; u32I < BF_SYNC_TR_CONN_MAX; u32I++)
  {
    bf__sync_conn_st *pstC = g_stTr.apstConns[u32I];
    if ((NULL == pstC) || (DM_TRUE == pstC->bClosing))
    {
      continue;
    }
    if ((DM_FALSE == pstC->bAuthed) && (u64NowMono >= pstC->u64ConnectMonoMs) &&
        ((u64NowMono - pstC->u64ConnectMonoMs) >= (uint64)BF_SYNC_TR_HELLO_TIMEOUT_MS))
    {
      sync__tr_dfx_conn_ev(BF_SYNC_DFX_HELLO_TIMEOUT, pstC->acPeerID, pstC->acRemoteIp,
                           (int64)(u64NowMono - pstC->u64ConnectMonoMs), DM_TIMEOUT);
      pstC->bTimedOut = DM_TRUE;
      sync__tr_close_conn(pstC);
      continue;
    }
    if ((DM_TRUE == pstC->bAuthed) && (DM_FALSE == pstC->bReadPaused) &&
        (u64NowMono >= pstC->u64LastRxMonoMs) &&
        ((u64NowMono - pstC->u64LastRxMonoMs) >= (uint64)BF_SYNC_TR_IDLE_TIMEOUT_MS))
    {
      sync__tr_dfx_conn_ev(BF_SYNC_DFX_KEEPALIVE_TIMEOUT, pstC->acPeerID, pstC->acRemoteIp,
                           (int64)(u64NowMono - pstC->u64LastRxMonoMs), DM_TIMEOUT);
      pstC->bTimedOut = DM_TRUE;
      sync__tr_close_conn(pstC);
      continue;
    }
    if ((DM_TRUE == pstC->bAuthed) && (u64NowMono >= pstC->u64ConnectMonoMs) &&
        ((u64NowMono - pstC->u64ConnectMonoMs) >= (uint64)BF_SYNC_TR_HB_MS))
    {
      bf__sync_target_st *pstT = sync__tr_find_target(pstC->acPeerID);
      if (NULL != pstT)
      {
        pstT->u32BackoffMs = BF_SYNC_TR_BACKOFF_MIN_MS;
        pstT->u32PrimaryFailCnt = 0u;
      }
    }
    if ((DM_TRUE == pstC->bAuthed) &&
        ((u64NowMono - pstC->u64LastHbTxMonoMs) >= (uint64)BF_SYNC_TR_HB_MS))
    {
      (void)sync__tr_send_hb_on_conn(pstC, BF_SYNC_OP_HB, u64NowMono);
    }
  }
  sync__tr_probes_tick(u64NowMono);
  for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
  {
    bf__sync_target_st *pstT = &g_stTr.astTargets[u32I];
    if ((DM_FALSE == pstT->bUsed) || (NULL != sync__tr_find_authed_conn(pstT->acPeerID)))
    {
      continue;
    }
    if (u64NowMono < pstT->u64NextDialMonoMs)
    {
      continue;
    }
    sync__tr_kick_target(pstT);
  }
  sync__tr_tick_sync();
}

static void sync__tr_on_reconcile_fire(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  (void)pstCtx;
  (void)pvUser;
  if (DM_TRUE == g_stTr.bRunning)
  {
    (void)sync_trigger_reconcile("periodic_60s");
  }
}

static void sync__tr_on_gc_fire(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  (void)pstCtx;
  (void)pvUser;
  if (DM_TRUE == g_stTr.bRunning)
  {
    (void)dm_db_submit(sync__tr_gc_db_job, NULL, NULL);
  }
}

static void sync__tr_on_listen_closed(dm_io dm_handle_st *pstH)
{
  dm_free_tag(pstH);
  sync__tr_closing_dec();
}

static bool_t sync__tr_has_tick_work(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_SYNC_TR_CONN_MAX; u32I++)
  {
    if (NULL != g_stTr.apstConns[u32I])
    {
      return DM_TRUE;
    }
  }
  for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
  {
    if (DM_TRUE == g_stTr.astTargets[u32I].bUsed)
    {
      return DM_TRUE;
    }
  }
  return sync__tr_has_active_probes();
}

void sync__tr_tick_sync(void)
{
  bool_t bNeed =
      ((DM_TRUE == g_stTr.bRunning) && (DM_TRUE == sync__tr_has_tick_work())) ? DM_TRUE : DM_FALSE;

  if (DM_FALSE == bNeed)
  {
    if (DM_TRUE == g_bTrTickArmed)
    {
      g_bTrTickArmed = DM_FALSE;
      (void)sched_cancel_key("sync.transport.tick");
    }
    return;
  }
  if (DM_TRUE == g_bTrTickArmed)
  {
    return;
  }
  {
    bf_sched_job_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.pcKey = "sync.transport.tick";
    stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
    stReq.u32DelayMs = BF_SYNC_TR_TICK_MS;
    stReq.u32RepeatMs = BF_SYNC_TR_TICK_MS;
    stReq.bUnrefAllowed = DM_TRUE;
    stReq.pfCb = sync__tr_on_tick;
    if (DM_OK == sched_schedule(&stReq, NULL))
    {
      g_bTrTickArmed = DM_TRUE;
    }
  }
}

bool_t bf_svc_sync_transport_tick_armed(void)
{
  return g_bTrTickArmed;
}

static bool_t sync__tr_env_eq(dm_in const char *pcName, dm_in const char *pcExpect)
{
  char acVal[64];
  size_t uSz = sizeof(acVal);

  if ((0 == dm_os_getenv(pcName, acVal, &uSz)) && (0 == strcmp(acVal, pcExpect)))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static const char *sync__tr_bind_host(void)
{
  if ((DM_TRUE == sync__tr_env_eq("BOTFLOW_BIND_LOOPBACK", "1")) ||
      (DM_TRUE == sync__tr_env_eq("BOTFLOW_SYNC_BIND_HOST", "127.0.0.1")))
  {
    return "127.0.0.1";
  }
  return "0.0.0.0";
}

static dm_tcp_st *sync__tr_open_listener(dm_in uint16 u16Port)
{
  dm_tcp_st *pstTcp = (dm_tcp_st *)dm_calloc_tag(1u, sizeof(dm_tcp_st), DM_MEM_TAG_UV_TCP);
  struct sockaddr_in stAddr;

  if (NULL == pstTcp)
  {
    return NULL;
  }
  if (0 != dm_tcp_init(dm_default_loop(), pstTcp))
  {
    dm_free_tag(pstTcp);
    return NULL;
  }
  memset(&stAddr, 0, sizeof(stAddr));
  (void)dm_ip4_addr(sync__tr_bind_host(), (int)u16Port, &stAddr);
  if ((0 != dm_tcp_bind(pstTcp, (const struct sockaddr *)&stAddr, 0u)) ||
      (0 != dm_listen((dm_stream_st *)pstTcp, 32, sync__tr_on_accept)))
  {
    sync__tr_closing_inc();
    dm_close((dm_handle_st *)pstTcp, sync__tr_on_listen_closed);
    return NULL;
  }
  return pstTcp;
}

/* ========================================================================== */
/* 公开传输生命周期 API                                                       */
/* ========================================================================== */

int bf_svc_sync_transport_start(dm_in uint16 u16Port,
                                dm_in const bf_svc_sync_transport_hooks_st *pstHooks)
{
  struct sockaddr_storage stBound;
  int iAddrLen = (int)sizeof(stBound);
  uint16 u16EffPort = u16Port;
  char acEnv[32];
  bf_sched_job_req_st stReq;

  if (DM_TRUE != g_stSync.bInited)
  {
    return DM_LINK_ERR_STATE;
  }
  if (DM_TRUE == g_stTr.bRunning)
  {
    return DM_OK;
  }
  memset(&g_stTr, 0, sizeof(g_stTr));
  g_u64TrGen++;
  if (DM_FALSE == g_bTrSchedHeld)
  {
    if (DM_OK == bf_svc_sched_ensure_local())
    {
      g_bTrSchedHeld = DM_TRUE;
    }
  }
  if (NULL != pstHooks)
  {
    g_stTr.stHooks = *pstHooks;
  }
  sync__rpc_init(g_stTr.stHooks.pfOnRpcReq, g_stTr.stHooks.pvUser);
  if ((0u == u16EffPort) && (DM_TRUE == bf_env_get("BOTFLOW_SYNC_PORT", acEnv, sizeof(acEnv))))
  {
    long lP = strtol(acEnv, NULL, 10);
    if ((lP >= 0L) && (lP <= 65535L))
    {
      u16EffPort = (uint16)lP;
    }
  }
  else if (0u == u16EffPort)
  {
    u16EffPort = (uint16)BF_CHAN_PORT_SYNC;
  }

  g_stTr.pstListenTcp = sync__tr_open_listener(u16EffPort);
  if (NULL == g_stTr.pstListenTcp)
  {
    g_stTr.pstListenTcp = sync__tr_open_listener(0u);
    if (NULL == g_stTr.pstListenTcp)
    {
      bf_svc_sync_transport_stop();
      return DM_IO;
    }
  }
  memset(&stBound, 0, sizeof(stBound));
  if (0 == dm_tcp_getsockname(g_stTr.pstListenTcp, (struct sockaddr *)&stBound, &iAddrLen))
  {
    const struct sockaddr_in *pstIn = (const struct sockaddr_in *)&stBound;
    g_stTr.u16ListenPort = (uint16)dm_frame_rd16((const uint8 *)&pstIn->sin_port);
  }
  else
  {
    g_stTr.u16ListenPort = u16EffPort;
  }
  dm_unref((dm_handle_st *)g_stTr.pstListenTcp);

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = "sync.reconcile";
  stReq.eScope = BF_SCHED_SCOPE_PRIMARY_ONLY;
  stReq.u32DelayMs = BF_SYNC_RECONCILE_MS;
  stReq.u32RepeatMs = BF_SYNC_RECONCILE_MS;
  stReq.pfCb = sync__tr_on_reconcile_fire;
  (void)sched_schedule(&stReq, &g_stTr.u32ReconcileJobID);

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = "sync.tombstone.gc";
  stReq.eScope = BF_SCHED_SCOPE_PRIMARY_ONLY;
  stReq.u32DelayMs = BF_SYNC_TR_GC_MS;
  stReq.u32RepeatMs = BF_SYNC_TR_GC_MS;
  stReq.pfCb = sync__tr_on_gc_fire;
  (void)sched_schedule(&stReq, &g_stTr.u32GcJobID);

  g_stTr.bRunning = DM_TRUE;
  sync__tr_tick_sync();
  BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "SYNC_TR_LISTEN"}), "port=%u bind=%s",
              (unsigned)g_stTr.u16ListenPort, sync__tr_bind_host());
  return DM_OK;
}

void bf_svc_sync_transport_stop(void)
{
  uint32 u32I = 0u;
  uint32 u32Drain = 0u;

  g_stTr.bRunning = DM_FALSE;
  sync__rpc_fini();
  if (0u != g_stTr.u32ReconcileJobID)
  {
    (void)sched_cancel(g_stTr.u32ReconcileJobID);
    g_stTr.u32ReconcileJobID = 0u;
  }
  if (0u != g_stTr.u32GcJobID)
  {
    (void)sched_cancel(g_stTr.u32GcJobID);
    g_stTr.u32GcJobID = 0u;
  }
  sync__tr_tick_sync();
  if (DM_TRUE == g_bTrSchedHeld)
  {
    g_bTrSchedHeld = DM_FALSE;
    bf_svc_sched_release_local();
  }
  if (NULL != g_stTr.pstListenTcp)
  {
    dm_tcp_st *pstL = g_stTr.pstListenTcp;
    g_stTr.pstListenTcp = NULL;
    if (!dm_is_closing((dm_handle_st *)pstL))
    {
      sync__tr_closing_inc();
      dm_close((dm_handle_st *)pstL, sync__tr_on_listen_closed);
    }
  }
  for (u32I = 0u; u32I < BF_SYNC_TR_CONN_MAX; u32I++)
  {
    if (NULL != g_stTr.apstConns[u32I])
    {
      sync__tr_close_conn(g_stTr.apstConns[u32I]);
    }
  }
  sync__tr_probes_stop_all();
  sync__tr_catchup_reset();
  g_u64TrGen++;

  /* 严格排空全部堆句柄关闭回调：绝不在句柄关闭前踩踏其内存 */
  while ((g_u32SyncTrClosing > 0u) && (u32Drain < 256u))
  {
    u32Drain++;
    if (0 == dm_run(dm_default_loop(), DM_RUN_NOWAIT))
    {
      break;
    }
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  memset(&g_stTr, 0, sizeof(g_stTr));
}

uint16 bf_svc_sync_transport_port(void)
{
  return g_stTr.u16ListenPort;
}

uint32 bf_svc_sync_transport_ping_all(void)
{
  uint64 u64NowMono = (uint64)bf_now_mono_ms();
  uint32 u32I = 0u;
  uint32 u32Sent = 0u;

  if (DM_FALSE == g_stTr.bRunning)
  {
    return 0u;
  }
  for (u32I = 0u; u32I < BF_SYNC_TR_CONN_MAX; u32I++)
  {
    bf__sync_conn_st *pstC = g_stTr.apstConns[u32I];
    if ((NULL == pstC) || (DM_TRUE == pstC->bClosing) || (DM_FALSE == pstC->bAuthed))
    {
      continue;
    }
    if (DM_OK == sync__tr_send_hb_on_conn(pstC, BF_SYNC_OP_HB, u64NowMono))
    {
      u32Sent++;
    }
  }
  return u32Sent;
}

int bf_svc_sync_transport_ensure_peer(dm_in const char *pcPeerID, dm_in const char *pcHost,
                                      dm_in uint16 u16SyncPort, dm_in uint16 u16HttpPort)
{
  bf__sync_target_st *pstT = NULL;
  bool_t bIsNew = DM_FALSE;
  bool_t bHostChanged = DM_FALSE;
  bool_t bPortChanged = DM_FALSE;

  if ((DM_FALSE == g_stTr.bRunning) || (NULL == pcPeerID) || ('\0' == pcPeerID[0]) ||
      (NULL == pcHost) || ('\0' == pcHost[0]))
  {
    return DM_INVALID;
  }
  if (0 == strcmp(pcPeerID, g_stSync.acLocalDevID))
  {
    return DM_OK;
  }
  bIsNew = (NULL == sync__tr_find_target(pcPeerID)) ? DM_TRUE : DM_FALSE;
  pstT = sync__tr_get_or_alloc_target(pcPeerID);
  if (NULL == pstT)
  {
    return DM_BUSY;
  }
  sync__tr_tick_sync();
  if (0 != strcmp(pstT->acHost, pcHost))
  {
    bHostChanged = DM_TRUE;
  }
  bf_str_copy(pstT->acHost, sizeof(pstT->acHost), pcHost);
  if ((u16SyncPort > 0u) && (pstT->u16SyncPort != u16SyncPort))
  {
    pstT->u16SyncPort = u16SyncPort;
    bPortChanged = DM_TRUE;
  }
  if ((u16HttpPort > 0u) && (pstT->u16HttpPort != u16HttpPort))
  {
    pstT->u16HttpPort = u16HttpPort;
    bPortChanged = DM_TRUE;
  }
  if (DM_TRUE == bHostChanged)
  {
    pstT->u32PrimaryFailCnt = 0u;
    pstT->bUseAlt = DM_FALSE;
  }
  if (NULL != sync__tr_find_authed_conn(pcPeerID))
  {
    return DM_OK;
  }
  if ((DM_FALSE == bIsNew) && (DM_FALSE == bHostChanged) && (DM_FALSE == bPortChanged) &&
      ((uint64)bf_now_mono_ms() < pstT->u64NextDialMonoMs))
  {
    return DM_OK;
  }
  pstT->u64NextDialMonoMs = 0u;
  sync__tr_kick_target(pstT);
  return DM_OK;
}

void bf_svc_sync_transport_remove_peer(dm_in const char *pcPeerID)
{
  bool_t bRemoved = DM_FALSE;
  uint32 u32I = 0u;

  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return;
  }
  if (DM_TRUE == g_stTr.bRunning)
  {
    bf__sync_target_st *pstT = sync__tr_find_target(pcPeerID);
    if (NULL != pstT)
    {
      memset(pstT, 0, sizeof(*pstT));
      bRemoved = DM_TRUE;
    }
    sync__tr_probes_cancel_peer(pcPeerID);
    for (u32I = 0u; u32I < BF_SYNC_TR_CONN_MAX; u32I++)
    {
      bf__sync_conn_st *pstC = g_stTr.apstConns[u32I];
      if ((NULL != pstC) && (DM_FALSE == pstC->bClosing) && (0 == strcmp(pstC->acPeerID, pcPeerID)))
      {
        pstC->bWasAuthed = DM_FALSE;
        pstC->bTimedOut = DM_FALSE;
        sync__tr_close_conn(pstC);
        bRemoved = DM_TRUE;
      }
    }
    sync__tr_tick_sync();
  }
  if ((DM_TRUE == g_stSync.bInited) && (NULL != sync__find_peer(pcPeerID)))
  {
    sync_peer_remove(pcPeerID);
    bRemoved = DM_TRUE;
  }
  if (DM_TRUE == bRemoved)
  {
    BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "SYNC_TR_PEER_REMOVED"}), "peer=%s", pcPeerID);
  }
}
