/**
 ******************************************************************************
 * @file    test_bf823_afar_host_meta_relay.c
 * @brief   BF-823 Wave 1a CTest covering:
 *          1) GAP-02: host_addrs :port stripping, loopback exclusion & bare IP ranking (<=8);
 *          2) GAP-04: 6436/6438/6439/6440 view_profile (mini->full same-session),
 *             clipboard_sync, extended displays[] (origin/dpi/refresh_hz/rotation),
 *             transport_mode/relay metadata & 0x04 sensitive gate;
 *          3) GAP-03: Channel-4 (0x21u) relay mux <-> real 127.0.0.1 UDP sockets,
 *             4000 kbps token-bucket cap & non-IDR drop (0 live firewall edits);
 *          4) GAP-05/06 & S1227-040440: 3-OS sidecar path resolution, fail-closed SHA-256
 *             on all 3 OSes, 0.6.4 default version & zero-idle watchdog disarm (0B leak).
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_priv.h"
#include "biz/tool/bf_biz_tool.h"
#include "svc/push/bf_svc_push.h"
#include "svc/remote/bf_svc_remote.h"
#include "svc/remote/bf_svc_remote_priv.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_wire_gen.h"

#include <stdio.h>
#include <string.h>

extern void bf_svc_sync_stream_set_afar_relay_cb(dm_in bf_sync_stream_rx_fn pfOnRx,
                                                 dm_io void *pvUser);

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define CHECK_EQ(a, b)                                                                             \
  do                                                                                               \
  {                                                                                                \
    long long _va = (long long)(a);                                                                \
    long long _vb = (long long)(b);                                                                \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, #b,   \
              _vb);                                                                                \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct bf823_env
{
  bool_t bAllowTakeover;
  bool_t bSidecarRunning;
  bool_t bHasSyncPeer;
  int64 i64NowMs;
  bf_remote_sidecar_ev_cb pfEv;
  void *pvEvUser;
  char acLastCmd[1024];
  uint32 u32RelayTxCount;
  uint8 au8LastRelayTx[2048];
  uint32 u32LastRelayTxLen;
  char acLastRelayPeer[64];
} bf823_env_st;

static bf823_env_st g_stEnv;

static bool_t mock_is_allowed(void)
{
  return g_stEnv.bAllowTakeover;
}

static bool_t mock_has_sync_peer(dm_in const char *pcPeerIDOpt)
{
  (void)pcPeerIDOpt;
  return g_stEnv.bHasSyncPeer;
}

static int mock_send_relay_frame(dm_in const char *pcPeerID, dm_in const uint8 *pu8Payload,
                                 dm_in uint32 u32Len)
{
  size_t uCopy =
      (u32Len <= sizeof(g_stEnv.au8LastRelayTx)) ? (size_t)u32Len : sizeof(g_stEnv.au8LastRelayTx);
  bf_str_copy(g_stEnv.acLastRelayPeer, sizeof(g_stEnv.acLastRelayPeer),
              (NULL != pcPeerID) ? pcPeerID : "");
  if (uCopy > 0u)
    memcpy(g_stEnv.au8LastRelayTx, pu8Payload, uCopy);
  g_stEnv.u32LastRelayTxLen = (uint32)uCopy;
  g_stEnv.u32RelayTxCount++;
  return DM_OK;
}

static void mock_get_host_meta(dm_out char *pcDev, dm_in size_t uDevCap, dm_out char *pcOs,
                               dm_in size_t uOsCap,
                               dm_out char aacAddrs[BF_REMOTE_HOST_ADDR_MAX][64],
                               dm_out uint32 *pu32Cnt)
{
  bf_str_copy(pcDev, uDevCap, "host-dev-bf823");
  bf_str_copy(pcOs, uOsCap, "macos");
  bf_str_copy(aacAddrs[0], 64u, "192.168.50.7");
  *pu32Cnt = 1u;
}

static int mock_sc_start(dm_in bf_remote_sidecar_ev_cb pfEv, dm_io void *pvUser)
{
  g_stEnv.pfEv = pfEv;
  g_stEnv.pvEvUser = pvUser;
  g_stEnv.bSidecarRunning = DM_TRUE;
  return DM_OK;
}

static int mock_sc_send(dm_in const char *pcLine, dm_in size_t uLen)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstD = NULL;
  const dm_json_val_t *pstR = NULL;
  uint64 u64ID = 0u;
  const char *pcOp = "";
  char acResp[1024];
  int iN = 0;
  size_t uCopy =
      (uLen < (sizeof(g_stEnv.acLastCmd) - 1u)) ? uLen : (sizeof(g_stEnv.acLastCmd) - 1u);

  memcpy(g_stEnv.acLastCmd, pcLine, uCopy);
  g_stEnv.acLastCmd[uCopy] = '\0';
  pstD = dm_json_read(pcLine, uLen, 4096u, &iErr);
  if (NULL == pstD)
    return DM_OK;
  pstR = dm_json_doc_root(pstD);
  u64ID = dm_json_u64(pstR, "/id", 0u);
  pcOp = dm_json_str(pstR, "/op", "");
  if (u64ID > 0u)
  {
    if (0 == strcmp(pcOp, "open"))
    {
      iN = snprintf(
          acResp, sizeof(acResp),
          "{\"id\":%llu,\"ok\":true,\"video_port\":0,\"input_port\":0,\"audio_port\":0,"
          "\"audio_down\":%s,\"audio_up_available\":false,\"display_id\":1,"
          "\"width\":%u,\"height\":%u,\"fps\":%u,"
          "\"displays\":[{\"display_id\":1,\"name\":\"Studio\",\"width\":2560,\"height\":1440,"
          "\"scale\":2.0,\"is_primary\":true,\"origin_x\":0,\"origin_y\":0,\"dpi\":192,"
          "\"refresh_hz\":120,\"rotation\":0},{\"display_id\":2,\"name\":\"Side\","
          "\"width\":1080,\"height\":1920,\"scale\":1.5,\"is_primary\":false,"
          "\"origin_x\":-1080,\"origin_y\":120,\"dpi\":144,\"refresh_hz\":60,\"rotation\":90}]}",
          (unsigned long long)u64ID,
          (DM_TRUE == dm_json_bool(pstR, "/audio_down", DM_FALSE)) ? "true" : "false",
          (unsigned)dm_json_u64(pstR, "/max_w", 1280u), (unsigned)dm_json_u64(pstR, "/max_h", 720u),
          (unsigned)dm_json_u64(pstR, "/fps", 30u));
    }
    else if (0 == strcmp(pcOp, "display_set"))
    {
      iN = snprintf(acResp, sizeof(acResp),
                    "{\"id\":%llu,\"ok\":true,\"display_id\":%u,\"width\":%u,\"height\":%u,"
                    "\"fps\":%u}",
                    (unsigned long long)u64ID, (unsigned)dm_json_u64(pstR, "/display_id", 1u),
                    (unsigned)dm_json_u64(pstR, "/max_w", 1920u),
                    (unsigned)dm_json_u64(pstR, "/max_h", 1080u),
                    (unsigned)dm_json_u64(pstR, "/fps", 60u));
    }
    else
    {
      iN = snprintf(acResp, sizeof(acResp), "{\"id\":%llu,\"ok\":true}", (unsigned long long)u64ID);
    }
    if ((iN > 0) && (NULL != g_stEnv.pfEv))
      g_stEnv.pfEv(acResp, (size_t)iN, g_stEnv.pvEvUser);
  }
  dm_json_doc_free(pstD);
  return DM_OK;
}

static void mock_sc_stop(dm_in bool_t bForceKill)
{
  (void)bForceKill;
  g_stEnv.bSidecarRunning = DM_FALSE;
}

static bool_t mock_sc_running(void)
{
  return g_stEnv.bSidecarRunning;
}

static bool_t mock_sc_resolve(dm_out char *pcPath, dm_in size_t uCap, dm_out char *pcVer,
                              dm_in size_t uVerCap)
{
  bf_str_copy(pcPath, uCap, "/opt/afar-host");
  bf_str_copy(pcVer, uVerCap, BF_REMOTE_SIDECAR_DEFAULT_VER);
  return DM_TRUE;
}

static int64 mock_now_ms(void)
{
  return g_stEnv.i64NowMs;
}

typedef struct rpc_cap
{
  bool_t bCalled;
  int iRc;
  char acBody[4096];
} rpc_cap_st;

static void on_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                        dm_io void *pvUser)
{
  rpc_cap_st *pstC = (rpc_cap_st *)pvUser;
  size_t uCopy = (uLen < (sizeof(pstC->acBody) - 1u)) ? uLen : (sizeof(pstC->acBody) - 1u);
  pstC->bCalled = DM_TRUE;
  pstC->iRc = iRc;
  if (NULL != pcJson)
    memcpy(pstC->acBody, pcJson, uCopy);
  pstC->acBody[uCopy] = '\0';
}

/* ========================================================================= */
/* Case 1 (GAP-02): host_addrs strips :port, excludes loopback, ranks <= 8   */
/* ========================================================================= */
static int test_gap02_host_addrs_bare_ip_ranking(void)
{
  bf_biz_cluster_opt_st stOpt;
  bf__cluster_node_slot_st *pstLocal = NULL;
  char acDev[64];
  char acOs[24];
  char aacAddrs[BF_REMOTE_HOST_ADDR_MAX][64];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = "dev-gap02-host";
  stOpt.pcLocalName = "Gap02 Host";
  stOpt.pcLocalOs = "windows";
  stOpt.pcLocalFormFactor = "desktop";
  stOpt.u32LocalRoleTier = BF_ROLE_TIER_ALWAYS_ON_SERVER;
  CHECK_EQ(bf_biz_cluster_init(&stOpt), DM_OK);

  /* Inject raw <ip>:<port> into local node slot (the exact GAP-02 production bug) */
  pstLocal = bf__cluster_find_node("dev-gap02-host");
  CHECK(NULL != pstLocal);
  bf_str_copy(pstLocal->stNode.acAddrLan, sizeof(pstLocal->stNode.acAddrLan), "192.168.50.7:41690");

  CHECK(NULL != g_stRemoteMgr.stHooks.pfGetHostMeta);
  memset(aacAddrs, 0, sizeof(aacAddrs));
  g_stRemoteMgr.stHooks.pfGetHostMeta(acDev, sizeof(acDev), acOs, sizeof(acOs), aacAddrs, &u32Cnt);
  CHECK_EQ(strcmp(acDev, "dev-gap02-host"), 0);
  CHECK(u32Cnt >= 1u);
  CHECK(u32Cnt <= BF_REMOTE_HOST_ADDR_MAX);
  CHECK_EQ(strcmp(aacAddrs[0], "192.168.50.7"), 0);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    CHECK(NULL == strchr(aacAddrs[u32I], ':'));
    CHECK(0 != strncmp(aacAddrs[u32I], "127.", 4u));
    CHECK(0 != strcmp(aacAddrs[u32I], "localhost"));
  }

  /* Loopback <ip>:<port> must be stripped completely */
  bf_str_copy(pstLocal->stNode.acAddrLan, sizeof(pstLocal->stNode.acAddrLan), "127.0.0.1:41690");
  memset(aacAddrs, 0, sizeof(aacAddrs));
  u32Cnt = 0u;
  g_stRemoteMgr.stHooks.pfGetHostMeta(acDev, sizeof(acDev), acOs, sizeof(acOs), aacAddrs, &u32Cnt);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    CHECK(NULL == strchr(aacAddrs[u32I], ':'));
    CHECK(0 != strncmp(aacAddrs[u32I], "127.", 4u));
  }

  bf_biz_cluster_fini();
  return 0;
}

/* ========================================================================= */
/* Case 2 (GAP-04): 6436/6438/6439/6440 mini->full, displays[], clipboard    */
/* ========================================================================= */
static int test_gap04_rpc_profile_displays_clipboard(void)
{
  bf_remote_biz_hooks_st stH;
  bf_remote_sidecar_ops_st stO;
  rpc_cap_st stCap;
  char acSid[BF_REMOTE_SID_HEX_CAP];
  char acReq[512];
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  int iErr = DM_OK;

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.bAllowTakeover = DM_TRUE;
  g_stEnv.bHasSyncPeer = DM_TRUE;
  g_stEnv.i64NowMs = 1798200000000LL;

  CHECK_EQ(bf_svc_remote_init(), DM_OK);
  CHECK_EQ(strcmp(g_stRemoteMgr.acSidecarVer, "0.6.4"), 0);
  memset(&stH, 0, sizeof(stH));
  stH.pfIsTakeoverAllowed = mock_is_allowed;
  stH.pfGetHostMeta = mock_get_host_meta;
  stH.pfSendRelayFrame = mock_send_relay_frame;
  stH.pfHasSyncPeer = mock_has_sync_peer;
  bf_svc_remote_set_hooks(&stH);

  memset(&stO, 0, sizeof(stO));
  stO.pfStart = mock_sc_start;
  stO.pfSendCmd = mock_sc_send;
  stO.pfStop = mock_sc_stop;
  stO.pfIsRunning = mock_sc_running;
  stO.pfResolveBin = mock_sc_resolve;
  stO.pfNowMs = mock_now_ms;
  bf_svc_remote_set_ops(&stO);

  /* 0x04 sensitive gate preserved on 6436 */
  memset(&stCap, 0, sizeof(stCap));
  CHECK_EQ(bf__rpc_dispatch_remote_desk(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_SESSION_OPEN,
                                        "{\"viewer_device_id\":\"desk-1\"}", 29u, on_rpc_done,
                                        &stCap),
           BF_SEC_E_SENSITIVE_REQUIRED);

  /* Invalid view_profile rejected with DM_INVALID */
  memset(&stCap, 0, sizeof(stCap));
  CHECK_EQ(bf__rpc_dispatch_remote_desk(
               DM_ROLE_UI, (uint8)DM_FRAME_F_SENSITIVE, BF_RPC_DEV_REMOTE_SESSION_OPEN,
               "{\"viewer_device_id\":\"desk-1\",\"view_profile\":\"bogus\"}", 52u, on_rpc_done,
               &stCap),
           DM_INVALID);

  /* 6436 open mini-window: defaults 1280x720@30, audio_down=false, clipboard_sync=false, hybrid */
  {
    const char *pcMini = "{\"viewer_device_id\":\"desk-viewer-1\",\"view_profile\":\"mini\","
                         "\"clipboard_sync\":false}";
    memset(&stCap, 0, sizeof(stCap));
    CHECK_EQ(bf__rpc_dispatch_remote_desk(DM_ROLE_UI, (uint8)DM_FRAME_F_SENSITIVE,
                                          BF_RPC_DEV_REMOTE_SESSION_OPEN, pcMini, strlen(pcMini),
                                          on_rpc_done, &stCap),
             DM_OK);
    CHECK_EQ(stCap.bCalled, DM_TRUE);
    CHECK_EQ(stCap.iRc, DM_OK);
    pstDoc = dm_json_read(stCap.acBody, strlen(stCap.acBody), 8192u, &iErr);
    CHECK(NULL != pstDoc);
    pstR = dm_json_doc_root(pstDoc);
    bf_str_copy(acSid, sizeof(acSid), dm_json_str(pstR, "/session_id", ""));
    CHECK_EQ(strlen(acSid), 16u);
    CHECK_EQ(strcmp(dm_json_str(pstR, "/view_profile", ""), "mini"), 0);
    CHECK_EQ(dm_json_u64(pstR, "/width", 0u), 1280u);
    CHECK_EQ(dm_json_u64(pstR, "/height", 0u), 720u);
    CHECK_EQ(dm_json_u64(pstR, "/fps", 0u), 30u);
    CHECK_EQ(dm_json_bool(pstR, "/audio_down", DM_TRUE), DM_FALSE);
    CHECK_EQ(dm_json_bool(pstR, "/clipboard_sync", DM_TRUE), DM_FALSE);
    CHECK_EQ(strcmp(dm_json_str(pstR, "/transport_mode", ""), "hybrid"), 0);
    CHECK_EQ(strcmp(dm_json_str(pstR, "/relay/kind", ""), "sync_chan4"), 0);
    CHECK_EQ(strcmp(dm_json_str(pstR, "/relay/peer_id", ""), "host-dev-bf823"), 0);
    CHECK_EQ(dm_json_u64(pstR, "/relay/max_kbps", 0u), 4000u);
    CHECK_EQ(dm_json_int(pstR, "/displays/1/origin_x", 0), -1080);
    CHECK_EQ(dm_json_int(pstR, "/displays/1/origin_y", 0), 120);
    CHECK_EQ(dm_json_u64(pstR, "/displays/1/dpi", 0u), 144u);
    CHECK_EQ(dm_json_u64(pstR, "/displays/0/refresh_hz", 0u), 120u);
    CHECK_EQ(dm_json_u64(pstR, "/displays/1/rotation", 0u), 90u);
    dm_json_doc_free(pstDoc);
  }

  /* 6438 expand mini -> full with SAME session_id, zero reconnect */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"session_id\":\"%s\",\"display_id\":1,\"view_profile\":\"full\","
                 "\"max_width\":2560,\"max_height\":1440,\"fps\":60,\"force_idr\":true}",
                 acSid);
  memset(&stCap, 0, sizeof(stCap));
  CHECK_EQ(bf__rpc_dispatch_remote_desk(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_DISPLAY_SET, acReq,
                                        strlen(acReq), on_rpc_done, &stCap),
           DM_OK);
  CHECK(NULL != strstr(stCap.acBody, "\"view_profile\":\"full\""));
  CHECK(NULL != strstr(stCap.acBody, "\"revision\":1"));
  CHECK_EQ(strcmp(g_stRemoteMgr.stSess.acSessionHex, acSid), 0);
  CHECK_EQ(g_stRemoteMgr.stSess.eViewProfile, BF_REMOTE_PROFILE_FULL);

  /* 6439 enable clipboard_sync + human_exclusive & verify 6440 status reflects delta */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"session_id\":\"%s\",\"input_mode\":\"human_exclusive\","
                 "\"audio_down\":true,\"clipboard_sync\":true}",
                 acSid);
  memset(&stCap, 0, sizeof(stCap));
  CHECK_EQ(bf__rpc_dispatch_remote_desk(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_INPUT_POLICY, acReq,
                                        strlen(acReq), on_rpc_done, &stCap),
           DM_OK);
  CHECK(NULL != strstr(stCap.acBody, "\"clipboard_sync\":true"));
  CHECK(NULL != strstr(g_stEnv.acLastCmd, "\"clipboard_sync\":true"));

  memset(&stCap, 0, sizeof(stCap));
  CHECK_EQ(bf__rpc_dispatch_remote_desk(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_STATUS,
                                        "{\"include_displays\":true}", 25u, on_rpc_done, &stCap),
           DM_OK);
  CHECK(NULL != strstr(stCap.acBody, "\"view_profile\":\"full\""));
  CHECK(NULL != strstr(stCap.acBody, "\"clipboard_sync\":true"));
  CHECK(NULL != strstr(stCap.acBody, "\"transport_mode\":\"hybrid\""));
  CHECK(NULL != strstr(stCap.acBody, "\"origin_x\":-1080"));
  CHECK(NULL != strstr(stCap.acBody, "\"rotation\":90"));

  /* Close & verify zero-idle watchdog disarm after sidecar stops */
  (void)snprintf(acReq, sizeof(acReq), "{\"session_id\":\"%s\"}", acSid);
  memset(&stCap, 0, sizeof(stCap));
  CHECK_EQ(bf__rpc_dispatch_remote_desk(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_SESSION_CLOSE, acReq,
                                        strlen(acReq), on_rpc_done, &stCap),
           DM_OK);
  CHECK_EQ(bf_svc_remote_relay_is_active(), DM_FALSE);
  g_stEnv.i64NowMs += BF_REMOTE_SIDECAR_KEEPALIVE_MS + 100LL;
  bf_svc_remote_on_tick(g_stEnv.i64NowMs);
  CHECK_EQ(g_stEnv.bSidecarRunning, DM_FALSE);
  CHECK_EQ(g_stRemoteMgr.u32WatchdogJobID, 0u);

  bf_svc_remote_shutdown();
  return 0;
}

/* ========================================================================= */
/* Case 3 (GAP-03): 0x21u relay mux <-> 127.0.0.1 UDP + 4000 kbps cap        */
/* ========================================================================= */
typedef struct udp_sink
{
  bool_t bGot;
  uint8 au8Buf[256];
  size_t uLen;
  char acScratch[256];
} udp_sink_st;

static void on_sink_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  udp_sink_st *pstS = (udp_sink_st *)pstH->data;
  (void)uSug;
  pstB->base = pstS->acScratch;
  pstB->len = sizeof(pstS->acScratch);
}

static void on_sink_recv(dm_io dm_udp_st *pstH, dm_in ssize_t nRead, dm_in const dm_buf_st *pstB,
                         dm_in const struct sockaddr *pstAddr, dm_in unsigned uFlags)
{
  udp_sink_st *pstS = (udp_sink_st *)pstH->data;
  (void)pstAddr;
  (void)uFlags;
  if ((NULL != pstS) && (nRead > 0) && ((size_t)nRead <= sizeof(pstS->au8Buf)))
  {
    memcpy(pstS->au8Buf, pstB->base, (size_t)nRead);
    pstS->uLen = (size_t)nRead;
    pstS->bGot = DM_TRUE;
  }
}

static void on_relay_sync_rx(dm_in const char *pcSrcPeerID, dm_in uint8 u8ChanID,
                             dm_in uint16 u16SubOp, dm_in const uint8 *pu8Data, dm_in uint32 u32Len,
                             dm_io void *pvUser)
{
  (void)u8ChanID;
  (void)pvUser;
  if (BF_BLOB_SUB_AFAR_RELAY == u16SubOp)
    (void)bf_svc_remote_relay_on_chan4_frame(pcSrcPeerID, pu8Data, u32Len);
}

static void on_sink_closed(dm_io dm_handle_st *pstH)
{
  dm_free_tag(pstH);
}

static int test_gap03_chan4_relay_mux_and_bw_cap(void)
{
  bf_remote_biz_hooks_st stH;
  dm_udp_st *pstMockHostIn = NULL;
  udp_sink_st stSink;
  struct sockaddr_in stBind;
  struct sockaddr_storage stName;
  int iNameLen = (int)sizeof(stName);
  uint16 u16InPort = 0u;
  uint8 au8Frame[4u + 16u];
  static const uint8 s_auCipher[16] = {0xAF, 0x06, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66,
                                       0x77, 0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE};
  uint8 au8VideoChunk[1200];
  bf_remote_relay_stats_st stStats;
  int64 i64T = 10000LL;
  uint32 u32Drops = 0u;
  uint32 u32I = 0u;

  CHECK_EQ((uint32)BF_BLOB_SUB_AFAR_RELAY, 0x21u);
  memset(&g_stEnv, 0, sizeof(g_stEnv));
  memset(&stSink, 0, sizeof(stSink));
  g_stEnv.i64NowMs = i64T;

  CHECK_EQ(bf_svc_remote_init(), DM_OK);
  memset(&stH, 0, sizeof(stH));
  stH.pfSendRelayFrame = mock_send_relay_frame;
  bf_svc_remote_set_hooks(&stH);
  bf_svc_sync_stream_set_afar_relay_cb(on_relay_sync_rx, NULL);

  /* Controlled isolated transport: real local 127.0.0.1:0 UDP sink (0 firewall edits) */
  pstMockHostIn = (dm_udp_st *)dm_calloc_tag(1u, sizeof(*pstMockHostIn), DM_MEM_TAG_SCENARIO);
  CHECK(NULL != pstMockHostIn);
  CHECK_EQ(dm_udp_init(dm_default_loop(), pstMockHostIn), 0);
  pstMockHostIn->data = &stSink;
  CHECK_EQ(dm_ip4_addr("127.0.0.1", 0, &stBind), 0);
  CHECK_EQ(dm_udp_bind(pstMockHostIn, (const struct sockaddr *)&stBind, 0u), 0);
  CHECK_EQ(dm_udp_getsockname(pstMockHostIn, (struct sockaddr *)&stName, &iNameLen), 0);
  u16InPort = ntohs(((struct sockaddr_in *)&stName)->sin_port);
  CHECK(u16InPort > 0u);
  CHECK_EQ(dm_udp_recv_start(pstMockHostIn, on_sink_alloc, on_sink_recv), 0);

  CHECK_EQ(bf_svc_remote_relay_start("viewer-peer-1", 0u, u16InPort, 0u, 4000u), DM_OK);
  CHECK_EQ(bf_svc_remote_relay_is_active(), DM_TRUE);

  /* Inbound 0x21u frame -> routed via bf_svc_sync_stream_on_media_frame -> 127.0.0.1 UDP intact */
  au8Frame[0] = BF_REMOTE_RELAY_CH_INPUT;
  au8Frame[1] = 0u;
  au8Frame[2] = 0u;
  au8Frame[3] = (uint8)sizeof(s_auCipher);
  memcpy(au8Frame + 4u, s_auCipher, sizeof(s_auCipher));
  bf_svc_sync_stream_on_media_frame("viewer-peer-1", BF_BLOB_SUB_AFAR_RELAY, au8Frame,
                                    (uint32)sizeof(au8Frame));
  for (u32I = 0u; (u32I < 32u) && (DM_FALSE == stSink.bGot); u32I++)
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  CHECK_EQ(stSink.bGot, DM_TRUE);
  CHECK_EQ(stSink.uLen, sizeof(s_auCipher));
  CHECK_EQ(memcmp(stSink.au8Buf, s_auCipher, sizeof(s_auCipher)), 0);

  /* Malformed frames rejected cleanly */
  CHECK_EQ(bf_svc_remote_relay_on_chan4_frame("viewer-peer-1", au8Frame, 2u), DM_INVALID);
  au8Frame[0] = 9u;
  CHECK_EQ(bf_svc_remote_relay_on_chan4_frame("viewer-peer-1", au8Frame, (uint32)sizeof(au8Frame)),
           DM_INVALID);

  /* 4000 kbps cap: burst non-IDR drops on saturation, IDR + input still pass */
  memset(au8VideoChunk, 0x5A, sizeof(au8VideoChunk));
  for (u32I = 0u; u32I < 80u; u32I++)
  {
    int iRc = bf_svc_remote_relay_send_datagram(BF_REMOTE_RELAY_CH_VIDEO, 0u, au8VideoChunk,
                                                (uint16)sizeof(au8VideoChunk), i64T);
    if (DM_BUSY == iRc)
      u32Drops++;
    else
      CHECK_EQ(iRc, DM_OK);
  }
  CHECK(u32Drops > 0u);
  /* IDR keyframe & input bypass non-IDR drop */
  CHECK_EQ(bf_svc_remote_relay_send_datagram(
               BF_REMOTE_RELAY_CH_VIDEO, BF_REMOTE_RELAY_FLAG_KEYFRAME, au8VideoChunk, 1000u, i64T),
           DM_OK);
  CHECK_EQ(bf_svc_remote_relay_send_datagram(BF_REMOTE_RELAY_CH_INPUT, 0u, s_auCipher,
                                             (uint16)sizeof(s_auCipher), i64T),
           DM_OK);
  CHECK_EQ(g_stEnv.au8LastRelayTx[0], BF_REMOTE_RELAY_CH_INPUT);
  CHECK_EQ(g_stEnv.u32LastRelayTxLen, 4u + (uint32)sizeof(s_auCipher));

  /* Refill after 250ms allows non-IDR again */
  CHECK_EQ(bf_svc_remote_relay_send_datagram(BF_REMOTE_RELAY_CH_VIDEO, 0u, au8VideoChunk,
                                             (uint16)sizeof(au8VideoChunk), i64T + 250LL),
           DM_OK);

  bf_svc_remote_relay_get_stats(&stStats);
  CHECK_EQ(stStats.u32BwLimitKbps, 4000u);
  CHECK(stStats.u64RxFrames >= 1u);
  CHECK(stStats.u64TxFrames > 0u);
  CHECK(stStats.u64DroppedNonIdr == (uint64)u32Drops);
  CHECK_EQ(stStats.u64DroppedMalformed, 2u);

  bf_svc_sync_stream_set_afar_relay_cb(NULL, NULL);
  bf_svc_remote_relay_stop();
  (void)dm_udp_recv_stop(pstMockHostIn);
  dm_close((dm_handle_st *)pstMockHostIn, on_sink_closed);
  for (u32I = 0u; u32I < 16u; u32I++)
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  bf_svc_remote_shutdown();
  return 0;
}

/* ========================================================================= */
/* Case 4 (GAP-05/06): 3-OS sidecar paths & fail-closed SHA-256 on ALL 3 OS  */
/* ========================================================================= */
static int test_gap05_06_sidecar_paths_and_fail_closed_sha256(void)
{
  char acRoot[256];
  char acDir[384];
  char acBin[448];
  char acExe[448];
  char acShaPath[448];
  char acResolved[512];
  char acErr[128];
  uint8 auDig[DM_SHA256_DIGEST_SIZE];
  char acHex[DM_SHA256_HEX_SIZE];
  char acShaLine[160];
  char acTmpDir[192];
  size_t uTmpSz = sizeof(acTmpDir);
  const char *pcFake = "BF823-AFAR-HOST-TEST-BINARY";

  CHECK_EQ(dm_os_tmpdir(acTmpDir, &uTmpSz), 0);
  (void)snprintf(acRoot, sizeof(acRoot), "%s/bf823_gap05_06_%llu", acTmpDir,
                 (unsigned long long)dm_os_getpid());
  (void)dm_fs_rm_rf(acRoot);

  /* GAP-05a: macOS Contents/Resources/bin/botflow-core -> Contents/Helpers/afar-host */
  (void)snprintf(acDir, sizeof(acDir), "%s/BotFlow.app/Contents/Helpers", acRoot);
  CHECK_EQ(dm_fs_mkdir_p(acDir, 0755), DM_OK);
  (void)snprintf(acBin, sizeof(acBin), "%s/afar-host", acDir);
  CHECK_EQ(dm_fs_write_atomic(acBin, pcFake, strlen(pcFake), 0755), DM_OK);
  (void)snprintf(acExe, sizeof(acExe), "%s/BotFlow.app/Contents/Resources/bin/botflow-core",
                 acRoot);
  CHECK_EQ(bf_svc_remote_sidecar_resolve_for_exe(acExe, "macos", acResolved, sizeof(acResolved)),
           DM_TRUE);
  CHECK(NULL != strstr(acResolved, "Contents/Helpers/afar-host"));

  /* GAP-05b: Windows resources/bin/afar-host.exe */
  (void)snprintf(acDir, sizeof(acDir), "%s/win/resources/bin", acRoot);
  CHECK_EQ(dm_fs_mkdir_p(acDir, 0755), DM_OK);
  (void)snprintf(acBin, sizeof(acBin), "%s/afar-host.exe", acDir);
  CHECK_EQ(dm_fs_write_atomic(acBin, pcFake, strlen(pcFake), 0755), DM_OK);
  (void)snprintf(acExe, sizeof(acExe), "%s/win/botflow-core.exe", acRoot);
  CHECK_EQ(bf_svc_remote_sidecar_resolve_for_exe(acExe, "windows", acResolved, sizeof(acResolved)),
           DM_TRUE);
  CHECK(NULL != strstr(acResolved, "resources/bin/afar-host.exe"));

  /* GAP-05c: Linux resources/bin/afar-host */
  (void)snprintf(acDir, sizeof(acDir), "%s/linux/resources/bin", acRoot);
  CHECK_EQ(dm_fs_mkdir_p(acDir, 0755), DM_OK);
  (void)snprintf(acBin, sizeof(acBin), "%s/afar-host", acDir);
  CHECK_EQ(dm_fs_write_atomic(acBin, pcFake, strlen(pcFake), 0755), DM_OK);
  (void)snprintf(acExe, sizeof(acExe), "%s/linux/botflow-core", acRoot);
  CHECK_EQ(bf_svc_remote_sidecar_resolve_for_exe(acExe, "linux", acResolved, sizeof(acResolved)),
           DM_TRUE);
  CHECK(NULL != strstr(acResolved, "resources/bin/afar-host"));

  /* GAP-06: Fail-closed SHA-256 on bundled binary (bIsManaged=DM_FALSE) when .sha256 missing */
  (void)dm_os_unsetenv("BOTFLOW_AFAR_EXPECTED_SHA256");
  (void)dm_os_unsetenv("BOTFLOW_AFAR_LOCK_FILE");
  CHECK_EQ(bf_remote__verify_sidecar_bin_worker(acBin, DM_FALSE, acErr, sizeof(acErr)), DM_FALSE);

  /* Tampered / zero-placeholder .sha256 -> MUST fail-closed */
  (void)snprintf(acShaPath, sizeof(acShaPath), "%s.sha256", acBin);
  CHECK_EQ(dm_fs_write_atomic(acShaPath,
                              "0000000000000000000000000000000000000000000000000000000000000000",
                              64u, 0644),
           DM_OK);
  CHECK_EQ(bf_remote__verify_sidecar_bin_worker(acBin, DM_FALSE, acErr, sizeof(acErr)), DM_FALSE);

  /* Valid sha256sum-formatted .sha256 ("<64hex>  afar-host") passes SHA-256 check */
  CHECK_EQ(dm_sha256_file(acBin, auDig), DM_OK);
  CHECK_EQ(dm_sha256_to_hex(auDig, acHex, sizeof(acHex)), DM_OK);
  (void)snprintf(acShaLine, sizeof(acShaLine), "%s  afar-host\n", acHex);
  CHECK_EQ(dm_fs_write_atomic(acShaPath, acShaLine, strlen(acShaLine), 0644), DM_OK);
  if (0 == strcmp(dm_os_platform_tag(), "macos"))
  {
    /* On macOS, SHA-256 passes and unsigned binary still fails closed at codesign */
    CHECK_EQ(bf_remote__verify_sidecar_bin_worker(acBin, DM_FALSE, acErr, sizeof(acErr)), DM_FALSE);
  }
  else
  {
    CHECK_EQ(bf_remote__verify_sidecar_bin_worker(acBin, DM_FALSE, acErr, sizeof(acErr)), DM_TRUE);
  }

  (void)dm_fs_rm_rf(acRoot);
  return 0;
}

int main(void)
{
  size_t uLeaked = 0u;
  int iRc = 0;

  dm_mem_tag_init();
  dm_set_loop_thread();
  (void)bf_svc_sched_init(DM_TRUE, 1u);
  (void)bf_svc_push_init(NULL);
  (void)bf_biz_tool_init(NULL);

  iRc = test_gap02_host_addrs_bare_ip_ranking();
  if (0 == iRc)
    iRc = test_gap04_rpc_profile_displays_clipboard();
  if (0 == iRc)
    iRc = test_gap03_chan4_relay_mux_and_bw_cap();
  if (0 == iRc)
    iRc = test_gap05_06_sidecar_paths_and_fail_closed_sha256();

  bf_biz_tool_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  for (uint32 u32D = 0u; (u32D < 64u) && (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT)); u32D++)
  {
  }
  (void)dm_loop_close(dm_default_loop());

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", uLeaked);
    return 1;
  }
  if (0 == iRc)
  {
    printf("[PASS] test_bf823_afar_host_meta_relay (4/4 cases PASS, 0B leaked)\n");
  }
  return iRc;
}
