/**
 ******************************************************************************
 * @file    test_bf712_cluster_epoch.c
 * @brief   BF-712 + S1223-152205 集群选主/纪元防脑裂回归单测：
 *          - TC-BF712-01: #40343 复现（Invariant 1: epoch>1 禁同纪元翻盘 + manual_only +
 * bootstrap）
 *          - TC-BF712-02: P1-2 冷启动持久化 Follower 对齐（init 返回前 sched_set_primary(false)）
 *          - TC-BF712-03: P1-3 负向 hearsay 忽略 + 真实环回 HB 伪造 device_id 拦截 +
 *                         正向 direct self-claim 严格二元仲裁（不引入第三从节点 C）
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct bf712_env
{
  int64 i64WallMs;
  uint64 u64MonoMs;
  uint32 u32PrimaryPromotedCalls;
} bf712_env_st;

static bf712_env_st g_stEnv;

static uint64 test__mono_ms(dm_io void *pvUser)
{
  (void)pvUser;
  return g_stEnv.u64MonoMs;
}

static int64 test__wall_ms(dm_io void *pvUser)
{
  (void)pvUser;
  return g_stEnv.i64WallMs;
}

static void test__on_primary_promoted(dm_in uint64 u64Epoch, dm_io void *pvUser)
{
  (void)u64Epoch;
  (void)pvUser;
  g_stEnv.u32PrimaryPromotedCalls++;
}

static int test__flush_sync(dm_in const char *pcTargetDevID, dm_io void *pvUser)
{
  (void)pcTargetDevID;
  (void)pvUser;
  return DM_OK;
}

static int test__probe_timeout(dm_out uint64 *pu64RemoteEpoch, dm_out char *pcRemotePrimary,
                               dm_in size_t uCap, dm_io void *pvUser)
{
  (void)pu64RemoteEpoch;
  (void)pcRemotePrimary;
  (void)uCap;
  (void)pvUser;
  return DM_TIMEOUT;
}

static void test__dummy_sched_cb(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  (void)pstCtx;
  (void)pvUser;
}

static void test__drain_loop(void)
{
  int iI = 0;
  for (iI = 0; iI < 24; iI++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(5u);
  }
}

static void test__hex_encode(const uint8 *pu8In, size_t uLen, char *pcOut)
{
  static const char s_acHex[] = "0123456789abcdef";
  size_t uI = 0u;
  for (uI = 0u; uI < uLen; uI++)
  {
    pcOut[uI * 2u] = s_acHex[(pu8In[uI] >> 4u) & 0x0Fu];
    pcOut[uI * 2u + 1u] = s_acHex[pu8In[uI] & 0x0Fu];
  }
  pcOut[uLen * 2u] = '\0';
}

static void test__make_opt(bf_biz_cluster_opt_st *pstOpt, const char *pcDevID, uint32 u32Tier,
                           bf_cluster_role_et eRole)
{
  memset(pstOpt, 0, sizeof(*pstOpt));
  pstOpt->pcLocalDeviceID = pcDevID;
  pstOpt->pcLocalName = pcDevID;
  pstOpt->pcLocalOs = "macos";
  pstOpt->pcLocalFormFactor = "desktop";
  pstOpt->u32LocalRoleTier = u32Tier;
  pstOpt->pcLocalHarnessesJson = "[{\"vendor\":\"claude\",\"enabled\":true,\"status\":\"ok\"}]";
  pstOpt->eInitialRole = eRole;
  pstOpt->pfFlushSync = test__flush_sync;
  pstOpt->pfProbeRemoteEpoch = test__probe_timeout;
  pstOpt->pfOnPrimaryPromoted = test__on_primary_promoted;
  pstOpt->pfNowMonoMs = test__mono_ms;
  pstOpt->pfNowWallMs = test__wall_ms;
}

static void test__make_node(bf_cluster_node_st *pstN, const char *pcID, uint32 u32Tier,
                            bool_t bOnline, uint64 u64Seq)
{
  memset(pstN, 0, sizeof(*pstN));
  snprintf(pstN->acDeviceID, sizeof(pstN->acDeviceID), "%s", pcID);
  snprintf(pstN->acName, sizeof(pstN->acName), "%s", pcID);
  snprintf(pstN->acOs, sizeof(pstN->acOs), "macos");
  snprintf(pstN->acFormFactor, sizeof(pstN->acFormFactor), "desktop");
  pstN->u32RoleTier = u32Tier;
  pstN->bOnline = bOnline;
  pstN->bIsMetered = DM_FALSE;
  pstN->u64LastSyncSeq = u64Seq;
  snprintf(pstN->acHarnessesJson, sizeof(pstN->acHarnessesJson), "[]");
  pstN->i64LastSeenMs = g_stEnv.i64WallMs;
  pstN->i64UpdatedMs = g_stEnv.i64WallMs;
}

static void test__remove_db_files(const char *pcDbPath)
{
  char acWal[320];
  char acShm[320];
  (void)remove(pcDbPath);
  snprintf(acWal, sizeof(acWal), "%s-wal", pcDbPath);
  snprintf(acShm, sizeof(acShm), "%s-shm", pcDbPath);
  (void)remove(acWal);
  (void)remove(acShm);
}

static int test__init_sync_local(const char *pcLocalDev)
{
  bf_svc_sync_opt_st stSyncOpt;
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = pcLocalDev;
  return bf_svc_sync_init(&stSyncOpt);
}

/* ========================================================================== */
/* TC-BF712-01: #40343 复现 — epoch>1 禁同纪元翻盘 + manual_only + bootstrap  */
/* ========================================================================== */
static int tc_bf712_01_no_same_epoch_flip_repro(const char *pcDir)
{
  char acDbA[256];
  char acDbB[256];
  char acDbMan[256];
  bf_biz_cluster_opt_st stOpt;
  bf_cluster_node_st stPeer;
  bf_cluster_status_st stSt;
  bf_cluster_policy_st stPol;
  uint64 u64Ep = 0u;

  snprintf(acDbA, sizeof(acDbA), "%s/bf712_01_a.db", pcDir);
  snprintf(acDbB, sizeof(acDbB), "%s/bf712_01_b.db", pcDir);
  snprintf(acDbMan, sizeof(acDbMan), "%s/bf712_01_man.db", pcDir);
  test__remove_db_files(acDbA);
  test__remove_db_files(acDbB);
  test__remove_db_files(acDbMan);

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.i64WallMs = 1766500000000LL;
  g_stEnv.u64MonoMs = 10000u;

  /* 1) Node A (dev_a < dev_b): epoch 3 primary=dev_a -> B promotes epoch 4 primary=dev_b */
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDbA));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  CHECK(DM_OK == test__init_sync_local("dev_a"));
  test__make_opt(&stOpt, "dev_a", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  test__make_node(&stPeer, "dev_b", BF_ROLE_TIER_DESKTOP, DM_TRUE, 10u);
  CHECK(DM_OK == bf_cluster_node_upsert(&stPeer));
  CHECK(DM_OK == bf_cluster_primary_promote_at("dev_a", 3u, &u64Ep));
  CHECK(3u == u64Ep);

  /* A reconnects and learns epoch=4, primary=dev_b; reconcile MUST NOT flip back to dev_a */
  CHECK(DM_OK == bf_cluster_sync_remote_epoch_from("dev_b", 4u, "dev_b"));
  CHECK(DM_OK == bf_cluster_reconcile_role());
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_FOLLOWER_SYNCED == stSt.eRole);
  CHECK(4u == stSt.u64ClusterEpoch);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_b"));

  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  test__drain_loop();

  /* 2) Node B (dev_b): epoch 4 primary=dev_b receives stale (3, dev_a) + reconcile -> stays PRIMARY
   */
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDbB));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  CHECK(DM_OK == test__init_sync_local("dev_b"));
  test__make_opt(&stOpt, "dev_b", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  test__make_node(&stPeer, "dev_a", BF_ROLE_TIER_DESKTOP, DM_TRUE, 10u);
  CHECK(DM_OK == bf_cluster_node_upsert(&stPeer));
  CHECK(DM_OK == bf_cluster_primary_promote_at("dev_b", 4u, &u64Ep));
  CHECK(4u == u64Ep);

  CHECK(DM_OK == bf_cluster_sync_remote_epoch_from("dev_a", 3u, "dev_a"));
  CHECK(DM_OK == bf_cluster_reconcile_role());
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_PRIMARY == stSt.eRole);
  CHECK(4u == stSt.u64ClusterEpoch);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_b"));

  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  test__drain_loop();

  /* 3) manual_only at epoch=1 refuses auto_priority override; auto_priority at epoch=1 converges */
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDbMan));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  CHECK(DM_OK == test__init_sync_local("dev_b"));
  test__make_opt(&stOpt, "dev_b", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  test__make_node(&stPeer, "dev_a", BF_ROLE_TIER_SERVER, DM_TRUE, 20u);
  CHECK(DM_OK == bf_cluster_node_upsert(&stPeer));

  memset(&stPol, 0, sizeof(stPol));
  snprintf(stPol.acPolicyMode, sizeof(stPol.acPolicyMode), "manual_only");
  stPol.u32OutageTimeoutSec = BF_CLUSTER_DEFAULT_OUTAGE_S;
  CHECK(DM_OK == bf_cluster_policy_set(&stPol));

  CHECK(DM_OK == bf_cluster_reconcile_role());
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_PRIMARY == stSt.eRole);
  CHECK(1u == stSt.u64ClusterEpoch);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_b"));

  /* Switch back to auto_priority at bootstrap epoch=1 -> converges to higher-tier dev_a */
  snprintf(stPol.acPolicyMode, sizeof(stPol.acPolicyMode), "auto_priority");
  CHECK(DM_OK == bf_cluster_policy_set(&stPol));
  CHECK(DM_OK == bf_cluster_reconcile_role());
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_FOLLOWER_SYNCED == stSt.eRole);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_a"));

  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  test__drain_loop();

  printf("[PASS] TC-BF712-01 no_same_epoch_flip_and_bootstrap\n");
  return 0;
}

/* ========================================================================== */
/* TC-BF712-02: P1-2 冷启动持久化 Follower 对齐（init 返回前已关主定时）       */
/* ========================================================================== */
static int tc_bf712_02_cold_boot_follower_alignment(const char *pcDir)
{
  char acDb[256];
  bf_biz_cluster_opt_st stOpt;
  bf_cluster_node_st stPeer;
  bf_cluster_status_st stSt;
  uint32 u32JobID = 0u;

  snprintf(acDb, sizeof(acDb), "%s/bf712_02_cold.db", pcDir);
  test__remove_db_files(acDb);

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.i64WallMs = 1766500100000LL;
  g_stEnv.u64MonoMs = 20000u;

  /* First boot: persist epoch=4, primary=dev_b in dev_cluster_state */
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  CHECK(DM_OK == test__init_sync_local("dev_a"));
  test__make_opt(&stOpt, "dev_a", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  test__make_node(&stPeer, "dev_b", BF_ROLE_TIER_DESKTOP, DM_TRUE, 15u);
  CHECK(DM_OK == bf_cluster_node_upsert(&stPeer));
  CHECK(DM_OK == bf_cluster_sync_remote_epoch_from("dev_b", 4u, "dev_b"));
  test__drain_loop();

  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  test__drain_loop();

  /* Second cold boot: arm a PRIMARY_ONLY job before cluster init, pass eInitialRole=PRIMARY */
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  sched_set_primary(DM_TRUE, 1u);
  {
    bf_sched_job_req_st stJobReq;
    memset(&stJobReq, 0, sizeof(stJobReq));
    stJobReq.pcKey = "bf712.primary_only_probe";
    stJobReq.eScope = BF_SCHED_SCOPE_PRIMARY_ONLY;
    stJobReq.u32DelayMs = 60000u;
    stJobReq.pfCb = test__dummy_sched_cb;
    CHECK(DM_OK == sched_schedule(&stJobReq, &u32JobID));
  }
  CHECK(u32JobID > 0u);
  CHECK(DM_OK == test__init_sync_local("dev_a"));
  test__make_opt(&stOpt, "dev_a", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  /* Immediately on return from bf_biz_cluster_init: Follower role + PRIMARY_ONLY jobs canceled */
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_FOLLOWER_SYNCED == stSt.eRole);
  CHECK(4u == stSt.u64ClusterEpoch);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_b"));
  CHECK(0u == sched_cancel_primary_all());

  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  test__drain_loop();

  printf("[PASS] TC-BF712-02 cold_boot_follower_alignment\n");
  return 0;
}

/* ========================================================================== */
/* TC-BF712-03(c) 真实环回 HB /device_id 伪造拦截夹具                          */
/* ========================================================================== */
typedef struct bf712_spoof_peer_ctx
{
  uint8 au8SrvPriv[DM_CRYPTO_ED25519_PRIV_LEN];
  uint8 au8SrvPub[DM_CRYPTO_ED25519_PUB_LEN];
  uint8 au8CliPriv[DM_CRYPTO_ED25519_PRIV_LEN];
  uint8 au8CliPub[DM_CRYPTO_ED25519_PUB_LEN];
  uint32 u32HbCount;
  char acLastPeerID[64];
  char acLastRemotePrimary[64];
  uint64 u64LastRemoteEpoch;
  bool_t bGotHbAck;
  bool_t bClosed;
  dm_tcp_st stCliTcp;
  dm_connect_st stConn;
  uint8 au8Rx[4096];
  size_t uRxLen;
  char acScratch[2048];
} bf712_spoof_peer_ctx_st;

static int test__spoof_srv_build_hello(dm_in const char *pcNonce,
                                       dm_out bf_sync_hello_info_st *pstOut, dm_io void *pvUser)
{
  bf712_spoof_peer_ctx_st *pstM = (bf712_spoof_peer_ctx_st *)pvUser;
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
  char acMsg[128];
  int iML = 0;

  memset(pstOut, 0, sizeof(*pstOut));
  snprintf(pstOut->acDeviceID, sizeof(pstOut->acDeviceID), "dev_a");
  snprintf(pstOut->acName, sizeof(pstOut->acName), "dev_a");
  snprintf(pstOut->acOs, sizeof(pstOut->acOs), "macos");
  snprintf(pstOut->acFormFactor, sizeof(pstOut->acFormFactor), "desktop");
  snprintf(pstOut->acRole, sizeof(pstOut->acRole), "primary");
  pstOut->u32RoleTier = BF_ROLE_TIER_DESKTOP;
  pstOut->u64ClusterEpoch = 4u;
  snprintf(pstOut->acPrimaryDeviceID, sizeof(pstOut->acPrimaryDeviceID), "dev_a");
  snprintf(pstOut->acNonce, sizeof(pstOut->acNonce), "%s", pcNonce);
  test__hex_encode(pstM->au8SrvPub, sizeof(pstM->au8SrvPub), pstOut->acEd25519PubHex);
  iML = snprintf(acMsg, sizeof(acMsg), "%s:%s", pstOut->acDeviceID, pcNonce);
  (void)dm_crypto_ed25519_sign(pstM->au8SrvPriv, (const uint8 *)acMsg, (size_t)iML, au8Sig);
  test__hex_encode(au8Sig, sizeof(au8Sig), pstOut->acSigHex);
  return DM_OK;
}

static int test__spoof_srv_verify_peer(dm_in const bf_sync_hello_info_st *pstPeer,
                                       dm_in const char *pcRemoteIp, dm_in uint16 u16SyncPort,
                                       dm_io void *pvUser)
{
  (void)pstPeer;
  (void)pcRemoteIp;
  (void)u16SyncPort;
  (void)pvUser;
  return DM_OK;
}

static void test__spoof_srv_on_hb(dm_in const char *pcPeerID, dm_in uint32 u32RttMs,
                                  dm_in uint64 u64RemoteEpoch, dm_in const char *pcRemotePrimary,
                                  dm_io void *pvUser)
{
  bf712_spoof_peer_ctx_st *pstM = (bf712_spoof_peer_ctx_st *)pvUser;
  (void)u32RttMs;
  pstM->u32HbCount++;
  pstM->u64LastRemoteEpoch = u64RemoteEpoch;
  snprintf(pstM->acLastPeerID, sizeof(pstM->acLastPeerID), "%s",
           (NULL != pcPeerID) ? pcPeerID : "");
  snprintf(pstM->acLastRemotePrimary, sizeof(pstM->acLastRemotePrimary), "%s",
           (NULL != pcRemotePrimary) ? pcRemotePrimary : "");
}

static void test__spoof_cli_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug,
                                  dm_out dm_buf_st *pstB)
{
  bf712_spoof_peer_ctx_st *pstM = (bf712_spoof_peer_ctx_st *)pstH->data;
  (void)uSug;
  pstB->base = pstM->acScratch;
  pstB->len = sizeof(pstM->acScratch);
}

static void test__spoof_cli_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                                 dm_in const dm_buf_st *pstB)
{
  bf712_spoof_peer_ctx_st *pstM = (bf712_spoof_peer_ctx_st *)pstS->data;
  if ((NULL == pstM) || (nRead <= 0))
  {
    return;
  }
  if ((pstM->uRxLen + (size_t)nRead) <= sizeof(pstM->au8Rx))
  {
    memcpy(pstM->au8Rx + pstM->uRxLen, pstB->base, (size_t)nRead);
    pstM->uRxLen += (size_t)nRead;
  }
  while (pstM->uRxLen >= (1u + DM_FRAME_HEAD))
  {
    dm_frame_head_st stHead;
    size_t uFrameLen = 0u;
    memset(&stHead, 0, sizeof(stHead));
    if (0 != dm_frame_get(pstM->au8Rx + 1u, &stHead))
    {
      break;
    }
    uFrameLen = (size_t)stHead.u8Hlen * 4u + (size_t)stHead.u32Len;
    if (pstM->uRxLen < (1u + uFrameLen))
    {
      break;
    }
    if ((BF_CHAN_ID_CTRL == pstM->au8Rx[0]) && (BF_SYNC_OP_HB_ACK == stHead.u.stNotify.u16TopicID))
    {
      pstM->bGotHbAck = DM_TRUE;
    }
    memmove(pstM->au8Rx, pstM->au8Rx + 1u + uFrameLen, pstM->uRxLen - (1u + uFrameLen));
    pstM->uRxLen -= (1u + uFrameLen);
  }
}

static void test__spoof_cli_on_connect(dm_io dm_connect_st *pstReq, dm_in int iStatus)
{
  bf712_spoof_peer_ctx_st *pstM = (bf712_spoof_peer_ctx_st *)pstReq->data;
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
  char acPubHex[DM_CRYPTO_ED25519_PUB_LEN * 2u + 1u];
  char acSigHex[DM_CRYPTO_ED25519_SIG_LEN * 2u + 1u];
  char acHello[512];
  const char *pcMsg = "dev_c:nonce-bf712-spoof";
  int iLen = 0;

  if ((NULL == pstM) || (iStatus < 0))
  {
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstM->stCliTcp, test__spoof_cli_alloc, test__spoof_cli_read);
  test__hex_encode(pstM->au8CliPub, sizeof(pstM->au8CliPub), acPubHex);
  (void)dm_crypto_ed25519_sign(pstM->au8CliPriv, (const uint8 *)pcMsg, strlen(pcMsg), au8Sig);
  test__hex_encode(au8Sig, sizeof(au8Sig), acSigHex);
  iLen = snprintf(acHello, sizeof(acHello),
                  "{\"proto_ver\":3,\"device_id\":\"dev_c\",\"name\":\"FollowerC\","
                  "\"os\":\"macos\",\"device_form_factor\":\"desktop\",\"role\":\"follower\","
                  "\"role_tier\":30,\"cluster_epoch\":4,\"primary_device_id\":\"dev_b\","
                  "\"ed25519_pub\":\"%s\",\"nonce\":\"nonce-bf712-spoof\",\"sig_hex\":\"%s\","
                  "\"sync_port\":0}",
                  acPubHex, acSigHex);
  (void)sync__tr_send_stream_framed(&pstM->stCliTcp, BF_CHAN_ID_CTRL, BF_SYNC_OP_HELLO, 1u, acHello,
                                    (uint32)iLen);
}

static void test__spoof_cli_on_closed(dm_io dm_handle_st *pstH)
{
  bf712_spoof_peer_ctx_st *pstM = (bf712_spoof_peer_ctx_st *)pstH->data;
  if (NULL != pstM)
  {
    pstM->bClosed = DM_TRUE;
  }
}

static int tc_bf712_03c_spoofed_hb_device_id_dropped(const char *pcDir)
{
  char acDb[256];
  bf712_spoof_peer_ctx_st stMock;
  bf_svc_sync_transport_hooks_st stHooks;
  struct sockaddr_in stAddr;
  uint16 u16Port = 0u;
  uint32 u32Guard = 0u;
  const char *pcSpoofHb = "{\"device_id\":\"dev_b\",\"cluster_epoch\":4,"
                          "\"primary_device_id\":\"dev_b\",\"ts_ms\":1000}";
  const char *pcValidHb = "{\"device_id\":\"dev_c\",\"cluster_epoch\":4,"
                          "\"primary_device_id\":\"dev_b\",\"ts_ms\":1001}";

  snprintf(acDb, sizeof(acDb), "%s/bf712_03c_spoof.db", pcDir);
  test__remove_db_files(acDb);
  memset(&stMock, 0, sizeof(stMock));
  memset(&stHooks, 0, sizeof(stHooks));

  CHECK(DM_OK == dm_crypto_ed25519_keygen(stMock.au8SrvPriv, stMock.au8SrvPub));
  CHECK(DM_OK == dm_crypto_ed25519_keygen(stMock.au8CliPriv, stMock.au8CliPub));

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  CHECK(DM_OK == test__init_sync_local("dev_a"));
  dm_set_init_phase(DM_FALSE);

  bf_svc_sync_set_epoch(4u, DM_TRUE);
  bf_svc_sync_set_primary("dev_a");
  stHooks.pfBuildHello = test__spoof_srv_build_hello;
  stHooks.pfVerifyPeer = test__spoof_srv_verify_peer;
  stHooks.pfOnHeartbeat = test__spoof_srv_on_hb;
  stHooks.pvUser = &stMock;
  CHECK(DM_OK == bf_svc_sync_transport_start(0u, &stHooks));
  u16Port = bf_svc_sync_transport_port();
  CHECK(u16Port > 0u);

  CHECK(0 == dm_tcp_init(dm_default_loop(), &stMock.stCliTcp));
  stMock.stCliTcp.data = &stMock;
  stMock.stConn.data = &stMock;
  memset(&stAddr, 0, sizeof(stAddr));
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  CHECK(0 == dm_tcp_connect(&stMock.stConn, &stMock.stCliTcp, (const struct sockaddr *)&stAddr,
                            test__spoof_cli_on_connect));
  while ((DM_FALSE == bf_svc_sync_is_direct_peer("dev_c")) && (u32Guard++ < 300u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  CHECK(DM_TRUE == bf_svc_sync_is_direct_peer("dev_c"));
  /* HELLO callback fires once with authenticated dev_c */
  CHECK(1u == stMock.u32HbCount);
  CHECK(0 == strcmp(stMock.acLastPeerID, "dev_c"));

  /* Reset counter and inject SPOOFED HB claiming device_id="dev_b" on dev_c's socket */
  stMock.u32HbCount = 0u;
  stMock.bGotHbAck = DM_FALSE;
  CHECK(DM_OK == sync__tr_send_stream_framed(&stMock.stCliTcp, BF_CHAN_ID_CTRL, BF_SYNC_OP_HB, 0u,
                                             pcSpoofHb, (uint32)strlen(pcSpoofHb)));
  for (u32Guard = 0u; u32Guard < 20u; u32Guard++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(5u);
  }
  /* Spoofed HB MUST be dropped: 0 pfOnHeartbeat callbacks and 0 HB_ACK */
  CHECK(0u == stMock.u32HbCount);
  CHECK(DM_FALSE == stMock.bGotHbAck);

  /* Now send honest HB from dev_c -> pfOnHeartbeat fires with authenticated peer="dev_c" */
  CHECK(DM_OK == sync__tr_send_stream_framed(&stMock.stCliTcp, BF_CHAN_ID_CTRL, BF_SYNC_OP_HB, 0u,
                                             pcValidHb, (uint32)strlen(pcValidHb)));
  u32Guard = 0u;
  while (((0u == stMock.u32HbCount) || (DM_FALSE == stMock.bGotHbAck)) && (u32Guard++ < 300u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  CHECK(1u == stMock.u32HbCount);
  CHECK(DM_TRUE == stMock.bGotHbAck);
  CHECK(0 == strcmp(stMock.acLastPeerID, "dev_c"));
  CHECK(0 == strcmp(stMock.acLastRemotePrimary, "dev_b"));

  dm_close((dm_handle_st *)&stMock.stCliTcp, test__spoof_cli_on_closed);
  u32Guard = 0u;
  while ((DM_FALSE == stMock.bClosed) && (u32Guard++ < 300u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  bf_svc_sync_transport_stop();
  test__drain_loop();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  test__drain_loop();

  printf("[PASS] TC-BF712-03c spoofed_hb_device_id_dropped\n");
  return 0;
}

/* ========================================================================== */
/* TC-BF712-03(a/b/d): hearsay 忽略 + direct self-claim 严格二元仲裁 + 状态机  */
/* ========================================================================== */
static int tc_bf712_03_hearsay_and_direct_split_brain(const char *pcDir)
{
  char acDbA[256];
  char acDbB[256];
  bf_biz_cluster_opt_st stOpt;
  bf_cluster_node_st stPeerB;
  bf_cluster_node_st stPeerC;
  bf_cluster_node_st stPeerA;
  bf_cluster_status_st stSt;
  bf_cluster_policy_st stPol;
  bf_cluster_handover_resp_st stHo;
  uint64 u64Ep = 0u;

  snprintf(acDbA, sizeof(acDbA), "%s/bf712_03_a.db", pcDir);
  snprintf(acDbB, sizeof(acDbB), "%s/bf712_03_b.db", pcDir);
  test__remove_db_files(acDbA);
  test__remove_db_files(acDbB);

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.i64WallMs = 1766500200000LL;
  g_stEnv.u64MonoMs = 30000u;

  /* Setup Primary dev_a (DESKTOP) @ epoch=4 with dev_b (DESKTOP) + higher-tier dev_c (SERVER) */
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDbA));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  CHECK(DM_OK == test__init_sync_local("dev_a"));
  test__make_opt(&stOpt, "dev_a", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  test__make_node(&stPeerB, "dev_b", BF_ROLE_TIER_DESKTOP, DM_TRUE, 0u);
  test__make_node(&stPeerC, "dev_c", BF_ROLE_TIER_SERVER, DM_TRUE, 99u);
  CHECK(DM_OK == bf_cluster_node_upsert(&stPeerB));
  CHECK(DM_OK == bf_cluster_node_upsert(&stPeerC));
  CHECK(DM_OK == bf_cluster_primary_promote_at("dev_a", 4u, &u64Ep));
  CHECK(4u == u64Ep);

  /* (a) Negative hearsay in auto_priority: Follower C reports primary=dev_b @ epoch=4 -> IGNORED */
  CHECK(DM_OK == bf_cluster_sync_remote_epoch_from("dev_c", 4u, "dev_b"));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_PRIMARY == stSt.eRole);
  CHECK(4u == stSt.u64ClusterEpoch);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_a"));
  CHECK(DM_FALSE == stSt.bWriteFrozen);

  /* (b) Negative hearsay in manual_only -> STILL IGNORED */
  memset(&stPol, 0, sizeof(stPol));
  snprintf(stPol.acPolicyMode, sizeof(stPol.acPolicyMode), "manual_only");
  stPol.u32OutageTimeoutSec = BF_CLUSTER_DEFAULT_OUTAGE_S;
  CHECK(DM_OK == bf_cluster_policy_set(&stPol));

  CHECK(DM_OK == bf_cluster_sync_remote_epoch_from("dev_c", 4u, "dev_b"));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_PRIMARY == stSt.eRole);
  CHECK(4u == stSt.u64ClusterEpoch);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_a"));
  CHECK(DM_FALSE == stSt.bWriteFrozen);

  /* Switch back to auto_priority */
  snprintf(stPol.acPolicyMode, sizeof(stPol.acPolicyMode), "auto_priority");
  CHECK(DM_OK == bf_cluster_policy_set(&stPol));

  /* (d1) Positive direct self-claim from dev_b @ epoch=4 with higher-tier dev_c SERVER online:
   *      Strict 2-claimant comparator {dev_a, dev_b}: dev_a beats dev_b -> bumps epoch=5,
   *      primary=dev_a; 3rd Follower dev_c is NEVER elected! */
  CHECK(DM_OK == bf_cluster_sync_remote_epoch_from("dev_b", 4u, "dev_b"));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_PRIMARY == stSt.eRole);
  CHECK(5u == stSt.u64ClusterEpoch);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_a"));
  CHECK(DM_FALSE == stSt.bWriteFrozen);

  /* HANDOVER_FREEZING must ignore equal-epoch split-brain */
  memset(&stHo, 0, sizeof(stHo));
  CHECK(DM_OK == bf_cluster_primary_handover("dev_b", DM_FALSE, &stHo));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_HANDOVER_FREEZING == stSt.eRole);
  CHECK(DM_OK == bf_cluster_sync_remote_epoch_from("dev_b", 5u, "dev_b"));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_HANDOVER_FREEZING == stSt.eRole);
  CHECK(5u == stSt.u64ClusterEpoch);

  /* LEASE_SUSPECT: simulate sleep jump on a fresh PRIMARY state -> equal-epoch diff primary demotes
   */
  CHECK(DM_OK == bf_cluster_primary_promote_at("dev_a", 6u, &u64Ep));
  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
  g_stEnv.i64WallMs += 10000LL;
  g_stEnv.u64MonoMs += 10000u;
  CHECK(DM_OK == bf_cluster_watchdog_tick(g_stEnv.i64WallMs, g_stEnv.u64MonoMs));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_LEASE_SUSPECT == stSt.eRole);
  CHECK(DM_OK == bf_cluster_sync_remote_epoch_from("dev_b", 6u, "dev_b"));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_FOLLOWER_SYNCED == stSt.eRole);
  CHECK(6u == stSt.u64ClusterEpoch);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_b"));

  /* FOLLOWER_SYNCED receiving equal-epoch divergent HB does NOT promote or bump epoch */
  CHECK(DM_OK == bf_cluster_sync_remote_epoch_from("dev_c", 6u, "dev_c"));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_FOLLOWER_SYNCED == stSt.eRole);
  CHECK(6u == stSt.u64ClusterEpoch);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_b"));

  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  test__drain_loop();

  /* (d2) Reverse direct self-claim: Primary dev_b (DESKTOP) loses to direct self-claim dev_a
   *      (DESKTOP, dev_a < dev_b) even with higher-tier dev_c (SERVER) online -> demotes to dev_a!
   */
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDbB));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  CHECK(DM_OK == test__init_sync_local("dev_b"));
  test__make_opt(&stOpt, "dev_b", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  test__make_node(&stPeerA, "dev_a", BF_ROLE_TIER_DESKTOP, DM_TRUE, 0u);
  test__make_node(&stPeerC, "dev_c", BF_ROLE_TIER_SERVER, DM_TRUE, 99u);
  CHECK(DM_OK == bf_cluster_node_upsert(&stPeerA));
  CHECK(DM_OK == bf_cluster_node_upsert(&stPeerC));
  CHECK(DM_OK == bf_cluster_primary_promote_at("dev_b", 4u, &u64Ep));
  CHECK(4u == u64Ep);

  CHECK(DM_OK == bf_cluster_sync_remote_epoch_from("dev_a", 4u, "dev_a"));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_FOLLOWER_SYNCED == stSt.eRole);
  CHECK(4u == stSt.u64ClusterEpoch);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_a"));

  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  test__drain_loop();

  printf("[PASS] TC-BF712-03 hearsay_and_direct_split_brain\n");
  return 0;
}

/* ========================================================================== */
/* TC-BF712-04 (S1223-152205): 严禁在 Ed25519 验签前 (pfVerifyPeer) 改纪元/主从 */
/* ========================================================================== */
typedef struct bf712_preauth_cli_ctx
{
  uint8 au8CliPriv[DM_CRYPTO_ED25519_PRIV_LEN];
  uint8 au8CliPub[DM_CRYPTO_ED25519_PUB_LEN];
  char acGroupTag[40];
  bool_t bForgeBadSig;
  uint64 u64ClaimEpoch;
  bool_t bEofOrErr;
  bool_t bClosed;
  dm_tcp_st stCliTcp;
  dm_connect_st stConn;
  char acScratch[1024];
} bf712_preauth_cli_ctx_st;

static void test__preauth_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  bf712_preauth_cli_ctx_st *pstM = (bf712_preauth_cli_ctx_st *)pstH->data;
  (void)uSug;
  pstB->base = pstM->acScratch;
  pstB->len = sizeof(pstM->acScratch);
}

static void test__preauth_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                               dm_in const dm_buf_st *pstB)
{
  bf712_preauth_cli_ctx_st *pstM = (bf712_preauth_cli_ctx_st *)pstS->data;
  (void)pstB;
  if ((NULL != pstM) && (nRead < 0))
  {
    pstM->bEofOrErr = DM_TRUE;
  }
}

static void test__preauth_on_connect(dm_io dm_connect_st *pstReq, dm_in int iStatus)
{
  bf712_preauth_cli_ctx_st *pstM = (bf712_preauth_cli_ctx_st *)pstReq->data;
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
  char acPubHex[DM_CRYPTO_ED25519_PUB_LEN * 2u + 1u];
  char acSigHex[DM_CRYPTO_ED25519_SIG_LEN * 2u + 1u];
  char acHello[512];
  const char *pcMsg = "dev_b:nonce-preauth-712";
  int iLen = 0;

  if ((NULL == pstM) || (iStatus < 0))
  {
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstM->stCliTcp, test__preauth_alloc, test__preauth_read);
  test__hex_encode(pstM->au8CliPub, sizeof(pstM->au8CliPub), acPubHex);
  if (DM_TRUE == pstM->bForgeBadSig)
  {
    memset(au8Sig, 0x5A, sizeof(au8Sig));
  }
  else
  {
    (void)dm_crypto_ed25519_sign(pstM->au8CliPriv, (const uint8 *)pcMsg, strlen(pcMsg), au8Sig);
  }
  test__hex_encode(au8Sig, sizeof(au8Sig), acSigHex);
  iLen = snprintf(acHello, sizeof(acHello),
                  "{\"proto_ver\":3,\"device_id\":\"dev_b\",\"name\":\"NodeB\","
                  "\"os\":\"macos\",\"device_form_factor\":\"desktop\",\"role\":\"primary\","
                  "\"role_tier\":20,\"cluster_epoch\":%llu,\"primary_device_id\":\"dev_b\","
                  "\"group_tag\":\"%s\",\"ed25519_pub\":\"%s\","
                  "\"nonce\":\"nonce-preauth-712\",\"sig_hex\":\"%s\",\"sync_port\":0}",
                  (unsigned long long)pstM->u64ClaimEpoch, pstM->acGroupTag, acPubHex, acSigHex);
  (void)sync__tr_send_stream_framed(&pstM->stCliTcp, BF_CHAN_ID_CTRL, BF_SYNC_OP_HELLO, 1u, acHello,
                                    (uint32)iLen);
}

static void test__preauth_on_closed(dm_io dm_handle_st *pstH)
{
  bf712_preauth_cli_ctx_st *pstM = (bf712_preauth_cli_ctx_st *)pstH->data;
  if (NULL != pstM)
  {
    pstM->bClosed = DM_TRUE;
  }
}

static int tc_bf712_04_zero_mutation_before_ed25519_verify(const char *pcDir)
{
  char acDb[256];
  bf_biz_cluster_opt_st stOpt;
  bf_cluster_node_st stPeerB;
  bf_cluster_status_st stSt;
  bf712_preauth_cli_ctx_st stBadCli;
  bf712_preauth_cli_ctx_st stGoodCli;
  struct sockaddr_in stAddr;
  char acEnroll[] = "{\"action\":\"login\",\"account_name\":\"bf712@example.com\","
                    "\"passphrase\":\"bf712-pass-1234\"}";
  char acGroupTag[40];
  uint64 u64Ep = 0u;
  uint16 u16Port = 0u;
  uint32 u32Guard = 0u;

  snprintf(acDb, sizeof(acDb), "%s/bf712_04_preauth.db", pcDir);
  test__remove_db_files(acDb);
  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.i64WallMs = 1766500300000LL;
  g_stEnv.u64MonoMs = 40000u;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  CHECK(DM_OK == test__init_sync_local("dev_a"));
  test__make_opt(&stOpt, "dev_a", BF_ROLE_TIER_DESKTOP, BF_CROLE_PRIMARY);
  CHECK(DM_OK == bf_biz_cluster_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  test__make_node(&stPeerB, "dev_b", BF_ROLE_TIER_DESKTOP, DM_TRUE, 0u);
  CHECK(DM_OK == bf_cluster_node_upsert(&stPeerB));
  CHECK(DM_OK == bf_cluster_primary_promote_at("dev_a", 4u, &u64Ep));
  CHECK(4u == u64Ep);

  /* Enroll local node so strict unenrolled DM_PERM accepts matching 32-hex group_tag */
  CHECK(DM_OK == bf_cluster_enroll_rpc(DM_FRAME_F_SENSITIVE, acEnroll, strlen(acEnroll), NULL));
  memset(acGroupTag, 0, sizeof(acGroupTag));
  CHECK(DM_OK == bf_cluster_lan_group_tag_get(acGroupTag, sizeof(acGroupTag)));
  CHECK(32u == strlen(acGroupTag));

  /* Start REAL cluster sync transport (uses real bf__clt_sync_verify_peer & bf__clt_sync_on_hb) */
  CHECK(DM_OK == bf_cluster_sync_transport_start(0u, NULL, NULL));
  u16Port = bf_svc_sync_transport_port();
  CHECK(u16Port > 0u);

  /* 1) Attacker sends HELLO claiming dev_b @ epoch=99 with BAD Ed25519 signature:
   *    pfVerifyPeer passes (dev_b is a known node) -> preverify MUST reject ->
   *    0 role / epoch / primary / freeze mutation! */
  memset(&stBadCli, 0, sizeof(stBadCli));
  CHECK(DM_OK == dm_crypto_ed25519_keygen(stBadCli.au8CliPriv, stBadCli.au8CliPub));
  snprintf(stBadCli.acGroupTag, sizeof(stBadCli.acGroupTag), "%s", acGroupTag);
  stBadCli.bForgeBadSig = DM_TRUE;
  stBadCli.u64ClaimEpoch = 99u;
  CHECK(0 == dm_tcp_init(dm_default_loop(), &stBadCli.stCliTcp));
  stBadCli.stCliTcp.data = &stBadCli;
  stBadCli.stConn.data = &stBadCli;
  memset(&stAddr, 0, sizeof(stAddr));
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  CHECK(0 == dm_tcp_connect(&stBadCli.stConn, &stBadCli.stCliTcp, (const struct sockaddr *)&stAddr,
                            test__preauth_on_connect));
  while ((DM_FALSE == stBadCli.bEofOrErr) && (u32Guard++ < 300u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  CHECK(DM_TRUE == stBadCli.bEofOrErr);
  CHECK(DM_FALSE == bf_svc_sync_is_direct_peer("dev_b"));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_PRIMARY == stSt.eRole);
  CHECK(4u == stSt.u64ClusterEpoch);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_a"));
  CHECK(DM_FALSE == stSt.bWriteFrozen);

  dm_close((dm_handle_st *)&stBadCli.stCliTcp, test__preauth_on_closed);
  u32Guard = 0u;
  while ((DM_FALSE == stBadCli.bClosed) && (u32Guard++ < 300u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }

  /* 2) Legitimate Ed25519-signed HELLO from dev_b @ epoch=5 -> accepted strictly AFTER verify */
  memset(&stGoodCli, 0, sizeof(stGoodCli));
  memcpy(stGoodCli.au8CliPriv, stBadCli.au8CliPriv, sizeof(stGoodCli.au8CliPriv));
  memcpy(stGoodCli.au8CliPub, stBadCli.au8CliPub, sizeof(stGoodCli.au8CliPub));
  snprintf(stGoodCli.acGroupTag, sizeof(stGoodCli.acGroupTag), "%s", acGroupTag);
  stGoodCli.bForgeBadSig = DM_FALSE;
  stGoodCli.u64ClaimEpoch = 5u;
  CHECK(0 == dm_tcp_init(dm_default_loop(), &stGoodCli.stCliTcp));
  stGoodCli.stCliTcp.data = &stGoodCli;
  stGoodCli.stConn.data = &stGoodCli;
  CHECK(0 == dm_tcp_connect(&stGoodCli.stConn, &stGoodCli.stCliTcp,
                            (const struct sockaddr *)&stAddr, test__preauth_on_connect));
  u32Guard = 0u;
  while ((DM_FALSE == bf_svc_sync_is_direct_peer("dev_b")) && (u32Guard++ < 300u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  CHECK(DM_TRUE == bf_svc_sync_is_direct_peer("dev_b"));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_FOLLOWER_SYNCED == stSt.eRole);
  CHECK(5u == stSt.u64ClusterEpoch);
  CHECK(0 == strcmp(stSt.acPrimaryDeviceID, "dev_b"));

  dm_close((dm_handle_st *)&stGoodCli.stCliTcp, test__preauth_on_closed);
  u32Guard = 0u;
  while ((DM_FALSE == stGoodCli.bClosed) && (u32Guard++ < 300u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  bf_cluster_sync_transport_stop();
  test__drain_loop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  test__drain_loop();

  printf("[PASS] TC-BF712-04 zero_mutation_before_ed25519_verify\n");
  return 0;
}

int main(void)
{
  char acTmpDir[BF_TEST_DB_PATH_CAP];
  size_t uLeaked = 0u;

  dm_mem_tag_init();
  if (DM_OK != bf_test_db_fixture_make_dir("bf712", acTmpDir, sizeof(acTmpDir)))
  {
    fprintf(stderr, "[FAIL] bf_test_db_fixture_make_dir(bf712)\n");
    return 1;
  }

  if (0 != tc_bf712_01_no_same_epoch_flip_repro(acTmpDir))
  {
    (void)dm_fs_rm_rf(acTmpDir);
    return 1;
  }
  if (0 != tc_bf712_02_cold_boot_follower_alignment(acTmpDir))
  {
    (void)dm_fs_rm_rf(acTmpDir);
    return 1;
  }
  if (0 != tc_bf712_03c_spoofed_hb_device_id_dropped(acTmpDir))
  {
    (void)dm_fs_rm_rf(acTmpDir);
    return 1;
  }
  if (0 != tc_bf712_03_hearsay_and_direct_split_brain(acTmpDir))
  {
    (void)dm_fs_rm_rf(acTmpDir);
    return 1;
  }
  if (0 != tc_bf712_04_zero_mutation_before_ed25519_verify(acTmpDir))
  {
    (void)dm_fs_rm_rf(acTmpDir);
    return 1;
  }

  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acTmpDir);
  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] test_bf712_cluster_epoch leaked %zu bytes\n", uLeaked);
    return 1;
  }
  printf("[PASS] ALL test_bf712_cluster_epoch cases passed (leaked_bytes=0)\n");
  return 0;
}
