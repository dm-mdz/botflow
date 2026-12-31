/**
 ******************************************************************************
 * @file    bf_svc_remote_relay.c
 * @brief   BF-823 GAP-03: Channel-4 (BF_BLOB_SUB_AFAR_RELAY=0x21u) E2E-encrypted
 *          AFV6 datagram mux ([u8 ch|u8 flags|u16 len_be]) <-> 127.0.0.1
 *          afar-host UDP ports with 4000 kbps cap & non-IDR drop on saturation.
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.remote.rly"

#include "bf_svc_remote_priv.h"

#include <dm.h>
#include <dm/mem.h>

#include <string.h>

#define BF_REMOTE_RELAY_MAX_DGRAM 65507u
#define BF_REMOTE_RELAY_CHAN_CNT 3u
#define BF_REMOTE_RELAY_BURST_MS 100u
#define BF_REMOTE_RELAY_MIN_BURST_BYTES 16384LL

typedef struct bf_remote_relay_sock
{
  uint8 u8Ch;
  uint16 u16TargetPort;
  struct sockaddr_in stTargetAddr;
  dm_udp_st *pstUdp;
  char acRxScratch[2048];
} bf_remote_relay_sock_st;

typedef struct bf_remote_relay_ctx
{
  bool_t bActive;
  char acPeerID[64];
  uint32 u32BwLimitKbps;
  int64 i64TokensBytes;
  int64 i64BurstCapBytes;
  int64 i64LastRefillMs;
  bf_remote_relay_sock_st astSocks[BF_REMOTE_RELAY_CHAN_CNT];
  bf_remote_relay_stats_st stStats;
} bf_remote_relay_ctx_st;

static bf_remote_relay_ctx_st g_stRelay;

static bf_remote_relay_sock_st *bf_relay__sock_for_ch(dm_in uint8 u8Ch)
{
  if ((u8Ch < BF_REMOTE_RELAY_CH_VIDEO) || (u8Ch > BF_REMOTE_RELAY_CH_AUDIO))
    return NULL;
  return &g_stRelay.astSocks[u8Ch - 1u];
}

static void bf_relay__on_udp_closed(dm_io dm_handle_st *pstH)
{
  if (NULL != pstH)
    dm_free_tag(pstH);
}

static void bf_relay__close_sock(dm_io bf_remote_relay_sock_st *pstS)
{
  if (NULL == pstS->pstUdp)
    return;
  pstS->pstUdp->data = NULL;
  (void)dm_udp_recv_stop(pstS->pstUdp);
  dm_close((dm_handle_st *)pstS->pstUdp, bf_relay__on_udp_closed);
  pstS->pstUdp = NULL;
  pstS->u16TargetPort = 0u;
}

static void bf_relay__refill_tokens(dm_in int64 i64NowMs)
{
  int64 i64Dt = 0;
  int64 i64Add = 0;
  int64 i64BytesPerSec = ((int64)g_stRelay.u32BwLimitKbps * 1000LL) / 8LL;

  if (0 == g_stRelay.i64LastRefillMs)
  {
    g_stRelay.i64LastRefillMs = i64NowMs;
    return;
  }
  i64Dt = i64NowMs - g_stRelay.i64LastRefillMs;
  if (i64Dt <= 0)
    return;
  if (i64Dt > 1000LL)
    i64Dt = 1000LL;
  g_stRelay.i64LastRefillMs = i64NowMs;
  i64Add = (i64BytesPerSec * i64Dt) / 1000LL;
  g_stRelay.i64TokensBytes += i64Add;
  if (g_stRelay.i64TokensBytes > g_stRelay.i64BurstCapBytes)
    g_stRelay.i64TokensBytes = g_stRelay.i64BurstCapBytes;
}

static void bf_relay__on_udp_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug,
                                   dm_out dm_buf_st *pstB)
{
  bf_remote_relay_sock_st *pstS = (NULL != pstH) ? (bf_remote_relay_sock_st *)pstH->data : NULL;
  (void)uSug;
  if (NULL != pstS)
  {
    pstB->base = pstS->acRxScratch;
    pstB->len = sizeof(pstS->acRxScratch);
  }
  else
  {
    pstB->base = NULL;
    pstB->len = 0u;
  }
}

static void bf_relay__on_udp_recv(dm_io dm_udp_st *pstH, dm_in ssize_t nRead,
                                  dm_in const dm_buf_st *pstB, dm_in const struct sockaddr *pstAddr,
                                  dm_in unsigned uFlags)
{
  bf_remote_relay_sock_st *pstS = (NULL != pstH) ? (bf_remote_relay_sock_st *)pstH->data : NULL;
  uint8 u8FrameFlags = 0u;

  (void)pstAddr;
  (void)uFlags;
  if ((NULL == pstS) || (DM_TRUE != g_stRelay.bActive) || (nRead <= 0) || (NULL == pstB) ||
      (NULL == pstB->base) || ((size_t)nRead > BF_REMOTE_RELAY_MAX_DGRAM))
    return;
  if ((BF_REMOTE_RELAY_CH_VIDEO == pstS->u8Ch) && (nRead <= 128))
    u8FrameFlags = BF_REMOTE_RELAY_FLAG_CONFIG;
  (void)bf_svc_remote_relay_send_datagram(pstS->u8Ch, u8FrameFlags, (const uint8 *)pstB->base,
                                          (uint16)nRead, bf_remote__now_ms());
}

static int bf_relay__open_sock(dm_io bf_remote_relay_sock_st *pstS, dm_in uint8 u8Ch,
                               dm_in uint16 u16TargetPort)
{
  struct sockaddr_in stBind;
  dm_udp_st *pstUdp = NULL;
  int iRc = 0;

  pstS->u8Ch = u8Ch;
  pstS->u16TargetPort = u16TargetPort;
  if (0u == u16TargetPort)
    return DM_OK;
  if (0 != dm_ip4_addr("127.0.0.1", (int)u16TargetPort, &pstS->stTargetAddr))
    return DM_INVALID;
  if (0 != dm_ip4_addr("127.0.0.1", 0, &stBind))
    return DM_INVALID;
  pstUdp = (dm_udp_st *)dm_calloc_tag(1u, sizeof(*pstUdp), DM_MEM_TAG_SCENARIO);
  if (NULL == pstUdp)
    return DM_ALLOC;
  iRc = dm_udp_init(dm_default_loop(), pstUdp);
  if (0 != iRc)
  {
    dm_free_tag(pstUdp);
    return DM_IO;
  }
  pstUdp->data = pstS;
  iRc = dm_udp_bind(pstUdp, (const struct sockaddr *)&stBind, 0u);
  if (0 == iRc)
    iRc = dm_udp_recv_start(pstUdp, bf_relay__on_udp_alloc, bf_relay__on_udp_recv);
  if (0 != iRc)
  {
    pstUdp->data = NULL;
    dm_close((dm_handle_st *)pstUdp, bf_relay__on_udp_closed);
    return DM_IO;
  }
  pstS->pstUdp = pstUdp;
  return DM_OK;
}

int bf_svc_remote_relay_start(dm_in const char *pcPeerID, dm_in uint16 u16VideoPort,
                              dm_in uint16 u16InputPort, dm_in uint16 u16AudioPort,
                              dm_in uint32 u32BwLimitKbps)
{
  uint32 u32Lim = (0u != u32BwLimitKbps) ? u32BwLimitKbps : BF_REMOTE_RELAY_BW_LIMIT_KBPS;
  int64 i64Burst = 0;
  int iRc = DM_OK;

  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
    return DM_INVALID;
  bf_svc_remote_relay_stop();
  memset(&g_stRelay, 0, sizeof(g_stRelay));
  bf_str_copy(g_stRelay.acPeerID, sizeof(g_stRelay.acPeerID), pcPeerID);
  g_stRelay.u32BwLimitKbps = u32Lim;
  i64Burst = (((int64)u32Lim * 1000LL) / 8LL) * (int64)BF_REMOTE_RELAY_BURST_MS / 1000LL;
  if (i64Burst < BF_REMOTE_RELAY_MIN_BURST_BYTES)
    i64Burst = BF_REMOTE_RELAY_MIN_BURST_BYTES;
  g_stRelay.i64BurstCapBytes = i64Burst;
  g_stRelay.i64TokensBytes = i64Burst;
  g_stRelay.i64LastRefillMs = 0;
  g_stRelay.stStats.u32BwLimitKbps = u32Lim;

  iRc = bf_relay__open_sock(&g_stRelay.astSocks[0], BF_REMOTE_RELAY_CH_VIDEO, u16VideoPort);
  if (DM_OK == iRc)
    iRc = bf_relay__open_sock(&g_stRelay.astSocks[1], BF_REMOTE_RELAY_CH_INPUT, u16InputPort);
  if (DM_OK == iRc)
    iRc = bf_relay__open_sock(&g_stRelay.astSocks[2], BF_REMOTE_RELAY_CH_AUDIO, u16AudioPort);
  if (DM_OK != iRc)
  {
    bf_svc_remote_relay_stop();
    return iRc;
  }
  g_stRelay.bActive = DM_TRUE;
  g_stRelay.stStats.bActive = DM_TRUE;
  return DM_OK;
}

void bf_svc_remote_relay_stop(void)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_REMOTE_RELAY_CHAN_CNT; u32I++)
    bf_relay__close_sock(&g_stRelay.astSocks[u32I]);
  g_stRelay.bActive = DM_FALSE;
  g_stRelay.stStats.bActive = DM_FALSE;
  g_stRelay.acPeerID[0] = '\0';
}

int bf_svc_remote_relay_on_chan4_frame(dm_in const char *pcSrcPeerID, dm_in const uint8 *pu8Data,
                                       dm_in uint32 u32Len)
{
  uint8 u8Ch = 0u;
  uint16 u16PayLen = 0u;
  bf_remote_relay_sock_st *pstS = NULL;
  dm_buf_st stBuf;
  int iSent = 0;

  if ((DM_TRUE != g_stRelay.bActive) || (NULL == pcSrcPeerID) ||
      (0 != strcmp(pcSrcPeerID, g_stRelay.acPeerID)))
    return DM_NOT_FOUND;
  if ((NULL == pu8Data) || (u32Len < BF_REMOTE_RELAY_HDR_BYTES))
  {
    g_stRelay.stStats.u64DroppedMalformed++;
    return DM_INVALID;
  }
  u8Ch = pu8Data[0];
  u16PayLen = (uint16)(((uint16)pu8Data[2] << 8u) | (uint16)pu8Data[3]);
  pstS = bf_relay__sock_for_ch(u8Ch);
  if ((NULL == pstS) || (0u == u16PayLen) ||
      (((uint32)BF_REMOTE_RELAY_HDR_BYTES + (uint32)u16PayLen) != u32Len))
  {
    g_stRelay.stStats.u64DroppedMalformed++;
    return DM_INVALID;
  }
  if ((NULL == pstS->pstUdp) || (0u == pstS->u16TargetPort))
    return DM_NOT_FOUND;
  stBuf.base = (char *)(pu8Data + BF_REMOTE_RELAY_HDR_BYTES);
  stBuf.len = (size_t)u16PayLen;
  iSent = dm_udp_try_send(pstS->pstUdp, &stBuf, 1u, (const struct sockaddr *)&pstS->stTargetAddr);
  if (iSent < 0)
    return DM_IO;
  g_stRelay.stStats.u64RxFrames++;
  g_stRelay.stStats.u64RxBytes += (uint64)u16PayLen;
  return DM_OK;
}

int bf_svc_remote_relay_send_datagram(dm_in uint8 u8Ch, dm_in uint8 u8Flags,
                                      dm_in const uint8 *pu8Datagram, dm_in uint16 u16Len,
                                      dm_in int64 i64NowMs)
{
  uint8 *pu8Frame = NULL;
  uint32 u32Total = (uint32)BF_REMOTE_RELAY_HDR_BYTES + (uint32)u16Len;
  bool_t bNonIdrVideo =
      ((BF_REMOTE_RELAY_CH_VIDEO == u8Ch) &&
       (0u == (u8Flags & (BF_REMOTE_RELAY_FLAG_KEYFRAME | BF_REMOTE_RELAY_FLAG_CONFIG))))
          ? DM_TRUE
          : DM_FALSE;
  int iRc = DM_OK;

  if ((DM_TRUE != g_stRelay.bActive) || (NULL == pu8Datagram) || (0u == u16Len) ||
      (NULL == bf_relay__sock_for_ch(u8Ch)))
    return DM_INVALID;
  if (NULL == g_stRemoteMgr.stHooks.pfSendRelayFrame)
    return DM_NOT_FOUND;

  bf_relay__refill_tokens(i64NowMs);
  if ((DM_TRUE == bNonIdrVideo) && (g_stRelay.i64TokensBytes < (int64)u32Total))
  {
    g_stRelay.stStats.u64DroppedNonIdr++;
    return DM_BUSY;
  }
  g_stRelay.i64TokensBytes -= (int64)u32Total;
  if (g_stRelay.i64TokensBytes < -g_stRelay.i64BurstCapBytes)
    g_stRelay.i64TokensBytes = -g_stRelay.i64BurstCapBytes;

  pu8Frame = (uint8 *)dm_malloc_tag(u32Total, DM_MEM_TAG_SCENARIO);
  if (NULL == pu8Frame)
    return DM_ALLOC;
  pu8Frame[0] = u8Ch;
  pu8Frame[1] = u8Flags;
  pu8Frame[2] = (uint8)((u16Len >> 8u) & 0xFFu);
  pu8Frame[3] = (uint8)(u16Len & 0xFFu);
  memcpy(pu8Frame + BF_REMOTE_RELAY_HDR_BYTES, pu8Datagram, u16Len);
  iRc = g_stRemoteMgr.stHooks.pfSendRelayFrame(g_stRelay.acPeerID, pu8Frame, u32Total);
  dm_free_tag(pu8Frame);
  if (DM_OK != iRc)
  {
    if ((DM_TRUE == bNonIdrVideo) && ((DM_BUSY == iRc) || (DM_OVERFLOW == iRc)))
      g_stRelay.stStats.u64DroppedNonIdr++;
    return iRc;
  }
  g_stRelay.stStats.u64TxFrames++;
  g_stRelay.stStats.u64TxBytes += (uint64)u32Total;
  return DM_OK;
}

void bf_svc_remote_relay_get_stats(dm_out bf_remote_relay_stats_st *pstOut)
{
  if (NULL != pstOut)
    *pstOut = g_stRelay.stStats;
}

bool_t bf_svc_remote_relay_is_active(void)
{
  return g_stRelay.bActive;
}
