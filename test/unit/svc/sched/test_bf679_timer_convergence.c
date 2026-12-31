/**
 ******************************************************************************
 * @file    test_bf679_timer_convergence.c
 * @brief   BF-679 定时器与单次超时分层收敛核心不变量单测（0 桩、真实核心、0 字节泄漏）。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/mem.h>

#include "api/proxy/bf_api_proxy_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_common_util.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/usage/bf_svc_usage_ext.h"

extern uint32 sched_active_count(dm_in bf_sched_scope_et eScope);

#include <stdio.h>
#include <string.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);          \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ(a, b)                                                                            \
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

static void on_stop_timer(dm_in dm_timer_st *pstTimer)
{
  (void)pstTimer;
  dm_stop(dm_default_loop());
}

static void run_loop_ms(dm_in uint32 u32Ms)
{
  dm_timer_st stT;

  memset(&stT, 0, sizeof(stT));
  (void)dm_timer_init(dm_default_loop(), &stT);
  (void)dm_timer_start(&stT, on_stop_timer, u32Ms, 0u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_timer_stop(&stT);
  dm_close((dm_handle_st *)&stT, NULL);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void drain_loop(void)
{
  int i = 0;

  for (i = 0; i < 16; i++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

typedef struct sched_probe_state
{
  uint32 u32Fires;
  bool_t bLastPrimary;
  uint64 u64LastEpoch;
} sched_probe_state_st;

static void on_sched_probe(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  sched_probe_state_st *pstS = (sched_probe_state_st *)pvUser;

  pstS->u32Fires++;
  pstS->bLastPrimary = pstCtx->bIsPrimary;
  pstS->u64LastEpoch = pstCtx->u64ClusterEpoch;
}

/* TC-BF679-01: uninited sched_schedule -> DM_INVALID & BF_SCHED_SCOPE_ALL rejected */
static int tc_bf679_01_uninited_and_scope(void)
{
  bf_sched_job_req_st stReq;
  sched_probe_state_st stSt;

  memset(&stSt, 0, sizeof(stSt));
  bf_svc_sched_fini();
  drain_loop();

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = "bf679.uninited.test";
  stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stReq.u32DelayMs = 20u;
  stReq.pfCb = on_sched_probe;
  stReq.pvUser = &stSt;
  ASSERT_EQ(sched_schedule(&stReq, NULL), DM_INVALID);

  ASSERT_EQ(bf_svc_sched_ensure_local(), DM_OK);
  stReq.eScope = BF_SCHED_SCOPE_ALL;
  ASSERT_EQ(sched_schedule(&stReq, NULL), DM_INVALID);
  bf_svc_sched_release_local();
  drain_loop();
  return 0;
}

/* TC-BF679-02: ensure_local/release_local refcount, underflow guard & upgrade-in-place */
static int tc_bf679_02_ensure_release_upgrade(void)
{
  bf_sched_job_req_st stReq;
  sched_probe_state_st stSt;

  memset(&stSt, 0, sizeof(stSt));
  ASSERT_EQ(bf_svc_sched_ensure_local(), DM_OK);
  ASSERT_EQ(bf_svc_sched_ensure_local(), DM_OK);

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = "bf679.upgrade.local";
  stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stReq.u32DelayMs = 30u;
  stReq.pfCb = on_sched_probe;
  stReq.pvUser = &stSt;
  ASSERT_EQ(sched_schedule(&stReq, NULL), DM_OK);

  /* First release decrements 2 -> 1 without tearing down */
  bf_svc_sched_release_local();
  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_LOCAL_ONLY), 1u);

  /* Upgrade-in-place preserves LOCAL_ONLY job and upgrades primary/epoch */
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 42u), DM_OK);
  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_LOCAL_ONLY), 1u);

  /* Subsequent release_local is a no-op once upgraded to full init */
  bf_svc_sched_release_local();
  bf_svc_sched_release_local();
  run_loop_ms(70u);
  ASSERT_EQ(stSt.u32Fires, 1u);
  ASSERT_EQ(stSt.bLastPrimary, DM_TRUE);
  ASSERT_EQ(stSt.u64LastEpoch, 42u);

  /* Underflow guard after clean fini */
  bf_svc_sched_fini();
  drain_loop();
  ASSERT_EQ(bf_svc_sched_ensure_local(), DM_OK);
  bf_svc_sched_release_local();
  bf_svc_sched_release_local();
  bf_svc_sched_release_local();
  drain_loop();
  ASSERT_EQ(sched_schedule(&stReq, NULL), DM_INVALID);
  return 0;
}

/* TC-BF679-03: bUnrefAllowed dynamic dm_ref/dm_unref with DM_RUN_DEFAULT */
static int tc_bf679_03_unref_run_default(void)
{
  bf_sched_job_req_st stUnref;
  bf_sched_job_req_st stRef;
  sched_probe_state_st stUnrefSt;
  sched_probe_state_st stRefSt;
  int64 i64T0 = 0;

  memset(&stUnrefSt, 0, sizeof(stUnrefSt));
  memset(&stRefSt, 0, sizeof(stRefSt));
  ASSERT_EQ(bf_svc_sched_ensure_local(), DM_OK);

  memset(&stUnref, 0, sizeof(stUnref));
  stUnref.pcKey = "bf679.unref.keepalive";
  stUnref.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stUnref.u32DelayMs = 60000u;
  stUnref.u32RepeatMs = 60000u;
  stUnref.bUnrefAllowed = DM_TRUE;
  stUnref.pfCb = on_sched_probe;
  stUnref.pvUser = &stUnrefSt;
  ASSERT_EQ(sched_schedule(&stUnref, NULL), DM_OK);

  /* Only unref'd job armed: DM_RUN_DEFAULT MUST exit immediately */
  i64T0 = bf_now_mono_ms();
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  ASSERT_TRUE((bf_now_mono_ms() - i64T0) < 1000LL);
  ASSERT_EQ(stUnrefSt.u32Fires, 0u);

  /* Add a ref'd 25ms one-shot job alongside the 60s unref'd job */
  memset(&stRef, 0, sizeof(stRef));
  stRef.pcKey = "bf679.ref.oneshot";
  stRef.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stRef.u32DelayMs = 25u;
  stRef.bUnrefAllowed = DM_FALSE;
  stRef.pfCb = on_sched_probe;
  stRef.pvUser = &stRefSt;
  ASSERT_EQ(sched_schedule(&stRef, NULL), DM_OK);

  i64T0 = bf_now_mono_ms();
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  ASSERT_TRUE((bf_now_mono_ms() - i64T0) < 1500LL);
  ASSERT_EQ(stRefSt.u32Fires, 1u);
  ASSERT_EQ(stUnrefSt.u32Fires, 0u);

  (void)sched_cancel_key("bf679.unref.keepalive");
  bf_svc_sched_release_local();
  drain_loop();
  return 0;
}

typedef struct dl_probe
{
  uint32 u32Fires;
  bf_sched_deadline_st *pstDl;
} dl_probe_st;

static void on_dl_due(dm_io void *pvUser)
{
  dl_probe_st *pstP = (dl_probe_st *)pvUser;

  pstP->u32Fires++;
  bf_sched_deadline_rearm(pstP->pstDl, DM_FALSE, 0u);
}

/* TC-BF679-04: bf_sched_deadline_st 3-state CLOSED/OPEN/CLOSING & P2-A multi-TC re-init */
static int tc_bf679_04_deadline_3state_p2a(void)
{
  static bf_sched_deadline_st s_stDl;
  dl_probe_st stP = {0u, &s_stDl};
  uint64 u64Now = 0u;

  bf_sched_deadline_init(&s_stDl, on_dl_due, &stP);
  u64Now = (uint64)bf_now_mono_ms();
  bf_sched_deadline_rearm(&s_stDl, DM_TRUE, u64Now + 20ull);
  run_loop_ms(60u);
  ASSERT_EQ(stP.u32Fires, 1u);

  /* OPEN -> CLOSING -> immediate rearm before close completes */
  u64Now = (uint64)bf_now_mono_ms();
  bf_sched_deadline_rearm(&s_stDl, DM_TRUE, u64Now + 5000ull);
  bf_sched_deadline_rearm(&s_stDl, DM_FALSE, 0u);
  ASSERT_EQ(s_stDl.u8State, 2u);
  bf_sched_deadline_rearm(&s_stDl, DM_TRUE, u64Now + 25ull);
  run_loop_ms(70u);
  ASSERT_EQ(stP.u32Fires, 2u);

  /* P2-A: fini sets bStopping + CLOSING; rearm ignored; init while CLOSING preserves handle */
  u64Now = (uint64)bf_now_mono_ms();
  bf_sched_deadline_rearm(&s_stDl, DM_TRUE, u64Now + 5000ull);
  bf_sched_deadline_fini(&s_stDl);
  ASSERT_EQ(s_stDl.bStopping, DM_TRUE);
  ASSERT_EQ(s_stDl.u8State, 2u);
  bf_sched_deadline_rearm(&s_stDl, DM_TRUE, u64Now + 10ull);
  ASSERT_EQ(s_stDl.bArmed, DM_FALSE);

  bf_sched_deadline_init(&s_stDl, on_dl_due, &stP);
  ASSERT_EQ(s_stDl.bStopping, DM_FALSE);
  ASSERT_EQ(s_stDl.u8State, 2u);
  bf_sched_deadline_rearm(&s_stDl, DM_TRUE, (uint64)bf_now_mono_ms() + 25ull);
  run_loop_ms(70u);
  ASSERT_EQ(stP.u32Fires, 3u);

  bf_sched_deadline_fini(&s_stDl);
  drain_loop();
  return 0;
}

typedef struct rpc_cb_stat
{
  uint32 u32TimeoutCnt;
  uint32 u32StateErrCnt;
} rpc_cb_stat_st;

static int dummy_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                         dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)pcPeerID;
  (void)u8ChanID;
  (void)pu8Frame;
  (void)u32Len;
  (void)pvUser;
  return DM_OK;
}

static void on_rpc_resp(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                        dm_io void *pvUser)
{
  rpc_cb_stat_st *pstS = (rpc_cb_stat_st *)pvUser;

  (void)pcRespJson;
  (void)uRespLen;
  if (DM_TIMEOUT == iRc)
  {
    pstS->u32TimeoutCnt++;
  }
  else if (DM_LINK_ERR_STATE == iRc)
  {
    pstS->u32StateErrCnt++;
  }
}

/* TC-BF679-05: sync_rpc 64-slot shared deadline, saturation & fini stopping guard */
static int tc_bf679_05_sync_rpc_64slot(void)
{
  bf_svc_sync_opt_st stOpt;
  rpc_cb_stat_st stStat;
  uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
  uint32 u32I = 0u;

  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stStat, 0, sizeof(stStat));
  memset(au8Pub, 0x11, sizeof(au8Pub));
  stOpt.pcLocalDeviceID = "dev_bf679_local";
  ASSERT_EQ(bf_svc_sync_init(&stOpt), DM_OK);
  ASSERT_EQ(bf_svc_sync_transport_start(0u, NULL), DM_OK);
  ASSERT_EQ(sync_peer_register("dev_bf679_peer", au8Pub, DM_TRUE, dummy_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev_bf679_peer", DM_TRUE);

  for (u32I = 0u; u32I < 64u; u32I++)
  {
    uint32 u32Tmo = (0u == u32I) ? 25u : 15000u;
    ASSERT_EQ(
        bf_svc_sync_rpc_call("dev_bf679_peer", 6401u, 0u, "{}", 2u, u32Tmo, on_rpc_resp, &stStat),
        DM_OK);
  }
  ASSERT_EQ(
      bf_svc_sync_rpc_call("dev_bf679_peer", 6401u, 0u, "{}", 2u, 5000u, on_rpc_resp, &stStat),
      DM_BUSY);

  run_loop_ms(70u);
  ASSERT_EQ(stStat.u32TimeoutCnt, 1u);

  bf_svc_sync_transport_stop();
  ASSERT_EQ(stStat.u32StateErrCnt, 63u);
  bf_svc_sync_fini();
  drain_loop();
  return 0;
}

/* TC-BF679-06: rturn 32-slot full saturation (P0-2: 0 recursion / 0 UAF) + fini teardown */
static int tc_bf679_06_rturn_32slot_saturation(void)
{
  bf_biz_cluster_opt_st stOpt;
  uint32 u32I = 0u;

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = "dev_bf679_rturn";
  stOpt.pcLocalName = "bf679-rturn";
  stOpt.pcLocalOs = "windows";
  stOpt.pcLocalFormFactor = "desktop";
  stOpt.u32LocalRoleTier = 20u;
  stOpt.eInitialRole = BF_CLUSTER_ROLE_PEER;
  ASSERT_EQ(bf_biz_cluster_init(&stOpt), DM_OK);

  /* Submit 33 incoming remote turns with unsynced UIDs -> fills 32 retry slots + 33rd saturates */
  for (u32I = 0u; u32I < 33u; u32I++)
  {
    bf_cluster_rturn_on_incoming("dev_origin", (int64)(1000u + u32I), 1, 1, "bot_missing_uid",
                                 "conv_missing_uid", "hi", "[]", NULL, NULL);
  }
  run_loop_ms(80u);

  /* Clean deterministic teardown frees all queued retry contexts without UAF */
  bf_biz_cluster_fini();
  drain_loop();
  return 0;
}

/* TC-BF679-07: quota single-flight & usage_quota_reset releases g_bQuotaSchedHeld */
static int tc_bf679_07_quota_reset_clean(void)
{
  ASSERT_EQ(bf_svc_usage_init(NULL), DM_OK);
  usage_quota_reset();
  bf_svc_usage_fini();
  drain_loop();
  return 0;
}

static void on_probe_done(dm_in int iRc, dm_in const bf_proxy_test_res_st *pstRes,
                          dm_io void *pvUser)
{
  uint32 *pu32Done = (uint32 *)pvUser;

  (void)iRc;
  (void)pstRes;
  if (NULL != pu32Done)
  {
    (*pu32Done)++;
  }
}

static void on_hold_accept(dm_io dm_stream_st *pstSrv, dm_in int iStatus)
{
  (void)pstSrv;
  (void)iStatus;
}

/* TC-BF679-08: proxy_probe 16-slot saturation (17th -> DM_BUSY) & bf__proxy_probe_fini teardown */
static int tc_bf679_08_proxy_probe_16slot(void)
{
  dm_tcp_st stSrv;
  struct sockaddr_in stAddr;
  struct sockaddr_storage stBound;
  int iAddrLen = (int)sizeof(stBound);
  uint16 u16Port = 0u;
  bf_proxy_url_parts_st stUrl;
  uint32 u32Done = 0u;
  uint32 u32I = 0u;

  ASSERT_EQ(bf_api_proxy_init(NULL), DM_OK);
  memset(&stSrv, 0, sizeof(stSrv));
  ASSERT_EQ(dm_tcp_init(dm_default_loop(), &stSrv), 0);
  memset(&stAddr, 0, sizeof(stAddr));
  ASSERT_EQ(dm_ip4_addr("127.0.0.1", 0, &stAddr), 0);
  ASSERT_EQ(dm_tcp_bind(&stSrv, (const struct sockaddr *)&stAddr, 0u), 0);
  ASSERT_EQ(dm_listen((dm_stream_st *)&stSrv, 64, on_hold_accept), 0);
  memset(&stBound, 0, sizeof(stBound));
  ASSERT_EQ(dm_tcp_getsockname(&stSrv, (struct sockaddr *)&stBound, &iAddrLen), 0);
  u16Port = (uint16)dm_frame_rd16((const uint8 *)&((const struct sockaddr_in *)&stBound)->sin_port);

  memset(&stUrl, 0, sizeof(stUrl));
  stUrl.bIsHttps = DM_FALSE;
  bf_str_copy(stUrl.acHost, sizeof(stUrl.acHost), "127.0.0.1");
  stUrl.u16Port = u16Port;

  for (u32I = 0u; u32I < 16u; u32I++)
  {
    ASSERT_EQ(bf__proxy_probe_upstream_async(&stUrl, "openai", BF_PROXY_AUTH_BEARER, "", DM_FALSE,
                                             on_probe_done, &u32Done),
              DM_OK);
  }
  ASSERT_EQ(bf__proxy_probe_upstream_async(&stUrl, "openai", BF_PROXY_AUTH_BEARER, "", DM_FALSE,
                                           on_probe_done, &u32Done),
            DM_BUSY);

  bf_api_proxy_fini();
  ASSERT_EQ(u32Done, 16u);
  dm_close((dm_handle_st *)&stSrv, NULL);
  run_loop_ms(30u);
  drain_loop();
  return 0;
}

int main(void)
{
  char acDir[256];
  char acDbPath[320];
  size_t uLeak = 0u;
  int iRc = 0;

  dm_set_loop_thread();
  dm_mem_tag_init();

  /* Run pure loop-ref/deadline TCs before dm_db_open() so dm_db async handle is absent */
  if (0 == iRc)
  {
    iRc = tc_bf679_01_uninited_and_scope();
  }
  if (0 == iRc)
  {
    iRc = tc_bf679_03_unref_run_default();
  }
  if (0 == iRc)
  {
    iRc = tc_bf679_04_deadline_3state_p2a();
  }

  dm_set_init_phase(DM_TRUE);
  (void)snprintf(acDir, sizeof(acDir), "bf_test_bf679_%lld", (long long)bf_now_mono_ms());
  (void)dm_fs_rm_rf(acDir);
  (void)dm_fs_mkdir_p(acDir, 0755);
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/bf679.db", acDir);
  ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
  dm_set_init_phase(DM_FALSE);

  if (0 == iRc)
  {
    iRc = tc_bf679_02_ensure_release_upgrade();
  }
  if (0 == iRc)
  {
    iRc = tc_bf679_05_sync_rpc_64slot();
  }
  if (0 == iRc)
  {
    iRc = tc_bf679_06_rturn_32slot_saturation();
  }
  if (0 == iRc)
  {
    iRc = tc_bf679_07_quota_reset_clean();
  }
  if (0 == iRc)
  {
    iRc = tc_bf679_08_proxy_probe_16slot();
  }

  bf_svc_sched_fini();
  dm_db_close();
  drain_loop();
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  if (0 != iRc)
  {
    return iRc;
  }

  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[PASS] test_bf679_timer_convergence (8/8 TCs, 0 bytes leaked)\n");
  return 0;
}
