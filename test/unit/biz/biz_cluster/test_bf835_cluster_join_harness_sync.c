/**
 ******************************************************************************
 * @file    test_bf835_cluster_join_harness_sync.c
 * @brief   BF-835 (recurrence of BF-767) real-core L1 CTest (6 cases, 0 fake stubs, 0B leak):
 *          1. case_standalone_preprobe_then_demote_bypasses_hash_dedup
 *          2. case_peer_authed_pushes_persisted_follower (real loopback TCP HELLO)
 *          3. case_peer_apply_flips_managed_only_to_harness_ready_and_relays (3rd peer)
 *          4. case_peer_authed_cooldown_prevents_storm (2000ms cooldown + demote bypass)
 *          5. case_empty_local_harness_refreshes_from_probe_cache (BF-767 + PATH isolation)
 *          6. case_star_relay_refreshes_last_seen_ms_and_blocks_stale_revival (S5A-1C-02)
 ******************************************************************************
 */

#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_priv.h"
#include "svc/usage/bf_catalog_gen.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/sync/bf_svc_sync_transport_priv.h"
#include "svc/usage/bf_svc_usage.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void cat__probe_reset(void);

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define BF835_FULL_HARNESSES                                                                       \
  "[{\"vendor\":\"claude\",\"enabled\":true,\"status\":\"ok\",\"version\":\"1.0.0\","              \
  "\"bin\":\"claude\"},{\"vendor\":\"codex\",\"enabled\":true,\"status\":\"ok\","                  \
  "\"version\":\"0.50.0\",\"bin\":\"codex\"},{\"vendor\":\"gemini\",\"enabled\":true,"             \
  "\"status\":\"ok\",\"version\":\"0.10.0\",\"bin\":\"gemini\"},"                                  \
  "{\"vendor\":\"deepseek\",\"enabled\":true,\"status\":\"ok\",\"version\":\"api_key\","           \
  "\"bin\":\"\"},{\"vendor\":\"opencode\",\"enabled\":true,\"status\":\"ok\","                     \
  "\"version\":\"0.5.0\",\"bin\":\"opencode\"},{\"vendor\":\"qwen\",\"enabled\":true,"             \
  "\"status\":\"ok\",\"version\":\"0.4.0\",\"bin\":\"qwen\"}]"

typedef struct bf835_env
{
  int64 i64WallMs;
  uint64 u64MonoMs;
} bf835_env_st;

typedef struct bf835_tx_cap
{
  uint32 u32DeltaCount;
  char acLocalUid[64];
  char acPeerRelayUid[64];
  uint32 u32LocalNodeDeltaCount;
  uint32 u32PeerRelayDeltaCount;
  char acLastPeer[64];
  char acLastPayload[8192];
  uint32 u32LastLen;
} bf835_tx_cap_st;

typedef struct bf835_wait
{
  volatile int iPending;
  int iRc;
  bool_t bHeapOwned;
  bool_t bOrphaned;
} bf835_wait_st;

typedef struct bf835_loop_peer
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  uint8 au8Priv[DM_CRYPTO_ED25519_PRIV_LEN];
  uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
  char acGroupTag[40];
  uint8 au8Rx[32768];
  size_t uRxLen;
  char acScratch[4096];
  bool_t bGotDelta;
  bool_t bClosed;
  char acDeltaJson[8192];
} bf835_loop_peer_st;

static bf835_env_st g_stEnv;
static char g_acRealDeltaFromC1[8192];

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

static void test__on_wait_done(dm_in int iRc, dm_io void *pvUser)
{
  bf835_wait_st *pstW = (bf835_wait_st *)pvUser;
  if (NULL != pstW)
  {
    pstW->iRc = iRc;
    pstW->iPending = 0;
    if ((DM_TRUE == pstW->bHeapOwned) && (DM_TRUE == pstW->bOrphaned))
    {
      dm_free_tag(pstW);
    }
  }
}

static void test__drain_loop(uint32 u32Iters)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Iters; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
}

static void test__wait_until(dm_in volatile int *piPending, uint32 u32MaxMs)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32MaxMs;
  while ((0 != *piPending) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static int test__flush_sync_blocking(void)
{
  bf835_wait_st *pstW = (bf835_wait_st *)dm_calloc_tag(1u, sizeof(*pstW), DM_MEM_TAG_SCENARIO);
  int iRc = DM_OK;
  if (NULL == pstW)
  {
    return DM_ALLOC;
  }
  pstW->iPending = 1;
  pstW->iRc = DM_TIMEOUT;
  pstW->bHeapOwned = DM_TRUE;
  pstW->bOrphaned = DM_FALSE;
  iRc = sync_flush_async(NULL, test__on_wait_done, pstW);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    return iRc;
  }
  test__wait_until(&pstW->iPending, 3000u);
  sync_drain_main_pending();
  test__drain_loop(8u);
  if (0 != pstW->iPending)
  {
    pstW->bOrphaned = DM_TRUE;
    return DM_TIMEOUT;
  }
  iRc = pstW->iRc;
  dm_free_tag(pstW);
  return iRc;
}

static void test__remove_db_files(const char *pcDbPath)
{
  char acWal[320];
  char acShm[320];
  (void)remove(pcDbPath);
  (void)snprintf(acWal, sizeof(acWal), "%s-wal", pcDbPath);
  (void)snprintf(acShm, sizeof(acShm), "%s-shm", pcDbPath);
  (void)remove(acWal);
  (void)remove(acShm);
}

static int test__cap_tx_cb(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                           dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  bf835_tx_cap_st *pstC = (bf835_tx_cap_st *)pvUser;
  dm_frame_head_st stHead;
  uint32 u32HdrBytes = 0u;

  if ((NULL == pstC) || (NULL == pu8Frame) || (u32Len < DM_FRAME_HEAD))
  {
    return DM_OK;
  }
  memset(&stHead, 0, sizeof(stHead));
  if ((BF_CHAN_ID_SYNC != u8ChanID) || (0 != dm_frame_get(pu8Frame, &stHead)))
  {
    return DM_OK;
  }
  u32HdrBytes = (uint32)stHead.u8Hlen * 4u;
  if ((BF_SYNC_OP_DELTA == stHead.u.stNotify.u16TopicID) &&
      (u32Len >= (u32HdrBytes + stHead.u32Len)))
  {
    uint32 u32Copy = (stHead.u32Len < (sizeof(pstC->acLastPayload) - 1u))
                         ? stHead.u32Len
                         : (uint32)(sizeof(pstC->acLastPayload) - 1u);
    pstC->u32DeltaCount++;
    bf_str_copy(pstC->acLastPeer, sizeof(pstC->acLastPeer), (NULL != pcPeerID) ? pcPeerID : "");
    memcpy(pstC->acLastPayload, pu8Frame + u32HdrBytes, u32Copy);
    pstC->acLastPayload[u32Copy] = '\0';
    pstC->u32LastLen = u32Copy;
    if (('\0' != pstC->acLocalUid[0]) || ('\0' != pstC->acPeerRelayUid[0]))
    {
      dm_json_doc_t *pstDoc = dm_json_read(pstC->acLastPayload, u32Copy, 0u, NULL);
      if (NULL != pstDoc)
      {
        const dm_json_val_t *pstRoot = dm_json_doc_root(pstDoc);
        uint32 u32Idx = 0u;
        for (u32Idx = 0u; u32Idx < 64u; u32Idx++)
        {
          char acPtrType[48];
          char acPtrUid[48];
          const char *pcType = NULL;
          const char *pcUid = NULL;
          (void)snprintf(acPtrType, sizeof(acPtrType), "/items/%u/entity_type", (unsigned)u32Idx);
          pcType = dm_json_str(pstRoot, acPtrType, "");
          if ('\0' == pcType[0])
          {
            break;
          }
          if (0 != strcmp(pcType, "dev_node"))
          {
            continue;
          }
          (void)snprintf(acPtrUid, sizeof(acPtrUid), "/items/%u/uid", (unsigned)u32Idx);
          pcUid = dm_json_str(pstRoot, acPtrUid, "");
          if (('\0' != pstC->acLocalUid[0]) && (0 == strcmp(pcUid, pstC->acLocalUid)))
          {
            pstC->u32LocalNodeDeltaCount++;
          }
          else if (('\0' != pstC->acPeerRelayUid[0]) && (0 == strcmp(pcUid, pstC->acPeerRelayUid)))
          {
            pstC->u32PeerRelayDeltaCount++;
          }
        }
        dm_json_doc_free(pstDoc);
      }
    }
  }
  return DM_OK;
}

static int test__stack_open(const char *pcDbPath, const char *pcDevID, bf_cluster_role_et eRole,
                            const char *pcHarnesses, bool_t bWithUsage)
{
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_cluster_opt_st stClOpt;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  CHECK(DM_OK == bf_svc_push_init(NULL));
  if (DM_TRUE == bWithUsage)
  {
    CHECK(DM_OK == bf_svc_usage_init(NULL));
  }
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = pcDevID;
  stSyncOpt.u32DebounceMs = 50u;
  stSyncOpt.pfOnApplied = bf_cluster_on_sync_applied;
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = pcDevID;
  stClOpt.pcLocalName = pcDevID;
  stClOpt.pcLocalOs = "linux";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stClOpt.pcLocalHarnessesJson = pcHarnesses;
  stClOpt.eInitialRole = eRole;
  stClOpt.pfNowMonoMs = test__mono_ms;
  stClOpt.pfNowWallMs = test__wall_ms;
  CHECK(DM_OK == bf_biz_cluster_init(&stClOpt));
  dm_set_init_phase(DM_FALSE);
  test__drain_loop(10u);
  return 0;
}

static void test__stack_close(bool_t bWithUsage)
{
  test__drain_loop(16u);
  bf_cluster_sync_transport_stop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  if (DM_TRUE == bWithUsage)
  {
    bf_svc_usage_fini();
  }
  bf_svc_sched_fini();
  bf_svc_push_fini();
  dm_db_close();
  test__drain_loop(16u);
}

static void test__loop_peer_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug,
                                  dm_out dm_buf_st *pstB)
{
  bf835_loop_peer_st *pstP = (bf835_loop_peer_st *)pstH->data;
  (void)uSug;
  pstB->base = pstP->acScratch;
  pstB->len = sizeof(pstP->acScratch);
}

static void test__loop_peer_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                                 dm_in const dm_buf_st *pstB)
{
  bf835_loop_peer_st *pstP = (bf835_loop_peer_st *)pstS->data;
  if ((NULL == pstP) || (nRead <= 0))
  {
    return;
  }
  if ((pstP->uRxLen + (size_t)nRead) <= sizeof(pstP->au8Rx))
  {
    memcpy(pstP->au8Rx + pstP->uRxLen, pstB->base, (size_t)nRead);
    pstP->uRxLen += (size_t)nRead;
  }
  while (pstP->uRxLen >= (1u + DM_FRAME_HEAD))
  {
    dm_frame_head_st stHead;
    size_t uFrameLen = 0u;
    size_t uHdrLen = 0u;
    memset(&stHead, 0, sizeof(stHead));
    if (0 != dm_frame_get(pstP->au8Rx + 1u, &stHead))
    {
      break;
    }
    uHdrLen = (size_t)stHead.u8Hlen * 4u;
    uFrameLen = uHdrLen + (size_t)stHead.u32Len;
    if (pstP->uRxLen < (1u + uFrameLen))
    {
      break;
    }
    if ((BF_CHAN_ID_SYNC == pstP->au8Rx[0]) && (BF_SYNC_OP_DELTA == stHead.u.stNotify.u16TopicID))
    {
      size_t uCopy = (stHead.u32Len < (sizeof(pstP->acDeltaJson) - 1u))
                         ? (size_t)stHead.u32Len
                         : (sizeof(pstP->acDeltaJson) - 1u);
      memcpy(pstP->acDeltaJson, pstP->au8Rx + 1u + uHdrLen, uCopy);
      pstP->acDeltaJson[uCopy] = '\0';
      pstP->bGotDelta = DM_TRUE;
    }
    memmove(pstP->au8Rx, pstP->au8Rx + 1u + uFrameLen, pstP->uRxLen - (1u + uFrameLen));
    pstP->uRxLen -= (1u + uFrameLen);
  }
}

static void test__loop_peer_on_connect(dm_io dm_connect_st *pstReq, dm_in int iStatus)
{
  bf835_loop_peer_st *pstP = (bf835_loop_peer_st *)pstReq->data;
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
  char acPubHex[DM_CRYPTO_ED25519_PUB_LEN * 2u + 1u];
  char acSigHex[DM_CRYPTO_ED25519_SIG_LEN * 2u + 1u];
  char acHello[512];
  const char *pcMsg = "dev_p:nonce-bf835-c2";
  int iLen = 0;

  if ((NULL == pstP) || (iStatus < 0))
  {
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstP->stTcp, test__loop_peer_alloc, test__loop_peer_read);
  bf__cluster_hex_encode(pstP->au8Pub, sizeof(pstP->au8Pub), acPubHex);
  (void)dm_crypto_ed25519_sign(pstP->au8Priv, (const uint8 *)pcMsg, strlen(pcMsg), au8Sig);
  bf__cluster_hex_encode(au8Sig, sizeof(au8Sig), acSigHex);
  iLen = snprintf(acHello, sizeof(acHello),
                  "{\"proto_ver\":3,\"device_id\":\"dev_p\",\"name\":\"PrimaryP\","
                  "\"os\":\"macos\",\"device_form_factor\":\"desktop\",\"role\":\"primary\","
                  "\"role_tier\":30,\"cluster_epoch\":3,\"primary_device_id\":\"dev_p\","
                  "\"group_tag\":\"%s\",\"ed25519_pub\":\"%s\",\"nonce\":\"nonce-bf835-c2\","
                  "\"sig_hex\":\"%s\",\"sync_port\":0}",
                  pstP->acGroupTag, acPubHex, acSigHex);
  (void)sync__tr_send_stream_framed(&pstP->stTcp, BF_CHAN_ID_CTRL, BF_SYNC_OP_HELLO, 1u, acHello,
                                    (uint32)iLen);
}

static void test__loop_peer_on_closed(dm_io dm_handle_st *pstH)
{
  bf835_loop_peer_st *pstP = (bf835_loop_peer_st *)pstH->data;
  if (NULL != pstP)
  {
    pstP->bClosed = DM_TRUE;
  }
}

/* ========================================================================== */
/* Case 1: Standalone pre-probe caches sync_entity_hash (0 peers) -> demote   */
/*         to FOLLOWER_SYNCED bumps updated_ms monotonically & bypasses dedup */
/* ========================================================================== */
static int case_standalone_preprobe_then_demote_bypasses_hash_dedup(const char *pcDir)
{
  char acDb[256];
  bf_cluster_node_st stBefore;
  bf_cluster_node_st stAfter;
  bf835_tx_cap_st stCap;
  uint64 u64SkipBefore = 0u;

  (void)snprintf(acDb, sizeof(acDb), "%s/bf835_c1.db", pcDir);
  test__remove_db_files(acDb);
  g_stEnv.i64WallMs = 1766600000000LL;
  g_stEnv.u64MonoMs = 10000u;

  CHECK(0 == test__stack_open(acDb, "dev_f", BF_CROLE_STANDALONE, BF835_FULL_HARNESSES, DM_FALSE));
  /* Standalone flush with 0 peers populates sync_entity_hash */
  CHECK(DM_OK == sync_notify_change("dev_node", "dev_f", NULL));
  CHECK(DM_OK == test__flush_sync_blocking());

  memset(&stBefore, 0, sizeof(stBefore));
  CHECK(DM_OK == bf_cluster_node_get("dev_f", &stBefore));
  u64SkipBefore = g_stSync.stStats.u64HashSkipped;

  /* Same-wall-clock demotion to FOLLOWER_SYNCED must bump updated_ms & bypass hash dedup */
  memset(&stCap, 0, sizeof(stCap));
  CHECK(DM_OK == sync_peer_register("dev_p", NULL, DM_TRUE, test__cap_tx_cb, &stCap));
  sync_peer_set_authed("dev_p", DM_TRUE);
  CHECK(DM_OK == bf_cluster_sync_remote_epoch_from("dev_p", 2u, "dev_p"));
  CHECK(DM_OK == test__flush_sync_blocking());

  memset(&stAfter, 0, sizeof(stAfter));
  CHECK(DM_OK == bf_cluster_node_get("dev_f", &stAfter));
  CHECK(stAfter.i64UpdatedMs > stBefore.i64UpdatedMs);
  CHECK(g_stSync.stStats.u64HashSkipped == u64SkipBefore);
  CHECK(stCap.u32DeltaCount >= 1u);
  CHECK(NULL != strstr(stCap.acLastPayload, "\"dev_node\""));
  CHECK(NULL != strstr(stCap.acLastPayload, "dev_f"));
  CHECK(NULL != strstr(stCap.acLastPayload, "claude"));
  CHECK(NULL != strstr(stCap.acLastPayload, "codex"));
  CHECK(NULL != strstr(stCap.acLastPayload, "qwen"));
  bf_str_copy(g_acRealDeltaFromC1, sizeof(g_acRealDeltaFromC1), stCap.acLastPayload);

  test__stack_close(DM_FALSE);
  test__remove_db_files(acDb);
  return 0;
}

static int test__enroll_test_account(char *pcTagOut, size_t uTagCap)
{
  char acEnroll[] = "{\"action\":\"login\",\"account_name\":\"bf835@example.com\","
                    "\"passphrase\":\"bf835-pass-1234\"}";
  char acTag[40];

  CHECK(DM_OK == bf_cluster_enroll_rpc(DM_FRAME_F_SENSITIVE, acEnroll, strlen(acEnroll), NULL));
  memset(acTag, 0, sizeof(acTag));
  CHECK(DM_OK == bf_cluster_lan_group_tag_get(acTag, sizeof(acTag)));
  CHECK(32u == strlen(acTag));
  if ((NULL != pcTagOut) && (uTagCap > 0u))
  {
    bf_str_copy(pcTagOut, uTagCap, acTag);
  }
  return 0;
}

/* ========================================================================== */
/* Case 2: Cold restart as persisted FOLLOWER_SYNCED -> real TCP HELLO fires  */
/*         pfOnPeerAuthed and pushes local dev_node delta with harnesses_json */
/* ========================================================================== */
static int case_peer_authed_pushes_persisted_follower(const char *pcDir)
{
  char acDb[256];
  bf_cluster_node_st stPeer;
  bf_cluster_status_st stSt;
  bf835_loop_peer_st stLoopPeer;
  struct sockaddr_in stAddr;
  uint16 u16Port = 0u;
  uint64 u64Deadline = 0u;

  (void)snprintf(acDb, sizeof(acDb), "%s/bf835_c2.db", pcDir);
  test__remove_db_files(acDb);
  g_stEnv.i64WallMs = 1766600100000LL;
  g_stEnv.u64MonoMs = 20000u;

  /* 1) Persist FOLLOWER_SYNCED state + known peer dev_p + local harnesses into SQLite */
  CHECK(0 == test__stack_open(acDb, "dev_f", BF_CROLE_STANDALONE, BF835_FULL_HARNESSES, DM_FALSE));
  memset(&stPeer, 0, sizeof(stPeer));
  bf_str_copy(stPeer.acDeviceID, sizeof(stPeer.acDeviceID), "dev_p");
  bf_str_copy(stPeer.acName, sizeof(stPeer.acName), "PrimaryP");
  bf_str_copy(stPeer.acOs, sizeof(stPeer.acOs), "macos");
  bf_str_copy(stPeer.acFormFactor, sizeof(stPeer.acFormFactor), "desktop");
  stPeer.u32RoleTier = BF_ROLE_TIER_ALWAYS_ON_SERVER;
  stPeer.bOnline = DM_TRUE;
  bf_str_copy(stPeer.acHarnessesJson, sizeof(stPeer.acHarnessesJson), "[]");
  stPeer.i64LastSeenMs = g_stEnv.i64WallMs;
  stPeer.i64UpdatedMs = g_stEnv.i64WallMs;
  CHECK(DM_OK == bf_cluster_node_upsert(&stPeer));
  CHECK(DM_OK == bf_cluster_sync_remote_epoch_from("dev_p", 3u, "dev_p"));
  CHECK(DM_OK == test__flush_sync_blocking());
  test__stack_close(DM_FALSE);

  /* 2) Cold restart as persisted FOLLOWER_SYNCED & open real sync transport */
  g_stEnv.u64MonoMs = 30000u;
  CHECK(0 == test__stack_open(acDb, "dev_f", BF_CROLE_STANDALONE, "[]", DM_FALSE));
  memset(&stSt, 0, sizeof(stSt));
  CHECK(DM_OK == bf_cluster_status_get(&stSt));
  CHECK(BF_CROLE_FOLLOWER_SYNCED == stSt.eRole);
  CHECK(3u == stSt.u64ClusterEpoch);
  memset(&stLoopPeer, 0, sizeof(stLoopPeer));
  CHECK(0 == test__enroll_test_account(stLoopPeer.acGroupTag, sizeof(stLoopPeer.acGroupTag)));
  CHECK(DM_OK == bf_cluster_sync_transport_start(0u, NULL, NULL));
  u16Port = bf_svc_sync_transport_port();
  CHECK(u16Port > 0u);

  /* 3) Real loopback TCP peer connects & completes signed HELLO -> triggers pfOnPeerAuthed */
  CHECK(DM_OK == dm_crypto_ed25519_keygen(stLoopPeer.au8Priv, stLoopPeer.au8Pub));
  CHECK(0 == dm_tcp_init(dm_default_loop(), &stLoopPeer.stTcp));
  stLoopPeer.stTcp.data = &stLoopPeer;
  stLoopPeer.stConn.data = &stLoopPeer;
  CHECK(0 == dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr));
  CHECK(0 == dm_tcp_connect(&stLoopPeer.stConn, &stLoopPeer.stTcp, (const struct sockaddr *)&stAddr,
                            test__loop_peer_on_connect));

  u64Deadline = (uint64)bf_now_mono_ms() + 3000u;
  while ((DM_FALSE == stLoopPeer.bGotDelta) && ((uint64)bf_now_mono_ms() < u64Deadline))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(5u);
  }
  CHECK(DM_TRUE == stLoopPeer.bGotDelta);
  CHECK(NULL != strstr(stLoopPeer.acDeltaJson, "\"dev_node\""));
  CHECK(NULL != strstr(stLoopPeer.acDeltaJson, "dev_f"));
  CHECK(NULL != strstr(stLoopPeer.acDeltaJson, "claude"));

  dm_close((dm_handle_st *)&stLoopPeer.stTcp, test__loop_peer_on_closed);
  u64Deadline = (uint64)bf_now_mono_ms() + 1000u;
  while ((DM_FALSE == stLoopPeer.bClosed) && ((uint64)bf_now_mono_ms() < u64Deadline))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  test__stack_close(DM_FALSE);
  test__remove_db_files(acDb);
  return 0;
}

/* ========================================================================== */
/* Case 3: Primary skeleton dev_node ("[]") receives peer delta -> flips DB + */
/*         RAM to can_run_bot=true, bot_cap=HARNESS_READY & relays to 3rd peer*/
/* ========================================================================== */
static int case_peer_apply_flips_managed_only_to_harness_ready_and_relays(const char *pcDir)
{
  char acDb[256];
  bf_cluster_node_st stSkel;
  bf_cluster_node_st stNode;
  bf_bot_managed_dev_view_st astViews[8];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  bool_t bFoundBefore = DM_FALSE;
  bool_t bFoundAfter = DM_FALSE;
  bf835_tx_cap_st stSrcCap;
  bf835_tx_cap_st stObsCap;

  (void)snprintf(acDb, sizeof(acDb), "%s/bf835_c3.db", pcDir);
  test__remove_db_files(acDb);
  g_stEnv.i64WallMs = 1766600200000LL;
  g_stEnv.u64MonoMs = 40000u;

  CHECK(0 == test__stack_open(acDb, "dev_p", BF_CROLE_PRIMARY, BF835_FULL_HARNESSES, DM_FALSE));
  memset(&stSkel, 0, sizeof(stSkel));
  bf_str_copy(stSkel.acDeviceID, sizeof(stSkel.acDeviceID), "dev_f");
  bf_str_copy(stSkel.acName, sizeof(stSkel.acName), "FollowerF");
  bf_str_copy(stSkel.acOs, sizeof(stSkel.acOs), "windows");
  bf_str_copy(stSkel.acFormFactor, sizeof(stSkel.acFormFactor), "desktop");
  stSkel.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stSkel.bOnline = DM_TRUE;
  bf_str_copy(stSkel.acHarnessesJson, sizeof(stSkel.acHarnessesJson), "[]");
  stSkel.i64LastSeenMs = g_stEnv.i64WallMs;
  stSkel.i64UpdatedMs = g_stEnv.i64WallMs;
  CHECK(DM_OK == bf_cluster_node_upsert(&stSkel));
  test__drain_loop(10u);

  CHECK(DM_OK == bf_cluster_node_list(0, astViews, 8u, &u32Cnt));
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(astViews[u32I].acDeviceID, "dev_f"))
    {
      bFoundBefore = DM_TRUE;
      CHECK(DM_FALSE == astViews[u32I].bCanRunBot);
      CHECK(BF_BOT_DEV_MANAGED_ONLY == astViews[u32I].eBotCap);
    }
  }
  CHECK(DM_TRUE == bFoundBefore);

  memset(&stSrcCap, 0, sizeof(stSrcCap));
  memset(&stObsCap, 0, sizeof(stObsCap));
  CHECK(DM_OK == sync_peer_register("dev_f", NULL, DM_TRUE, test__cap_tx_cb, &stSrcCap));
  sync_peer_set_authed("dev_f", DM_TRUE);
  CHECK(DM_OK == sync_peer_register("dev_obs_3", NULL, DM_TRUE, test__cap_tx_cb, &stObsCap));
  sync_peer_set_authed("dev_obs_3", DM_TRUE);

  CHECK('\0' != g_acRealDeltaFromC1[0]);
  sync__tr_submit_delta_rx("dev_f", g_acRealDeltaFromC1, (uint32)strlen(g_acRealDeltaFromC1));
  {
    uint64 u64End = (uint64)bf_now_mono_ms() + 3000u;
    while ((0u == stObsCap.u32DeltaCount) && ((uint64)bf_now_mono_ms() < u64End))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      dm_sleep(5u);
    }
    test__drain_loop(20u);
  }

  memset(&stNode, 0, sizeof(stNode));
  CHECK(DM_OK == bf_cluster_node_get("dev_f", &stNode));
  CHECK(NULL != strstr(stNode.acHarnessesJson, "claude"));

  CHECK(DM_OK == bf_cluster_node_list(0, astViews, 8u, &u32Cnt));
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(astViews[u32I].acDeviceID, "dev_f"))
    {
      bFoundAfter = DM_TRUE;
      CHECK(DM_TRUE == astViews[u32I].bCanRunBot);
      CHECK(BF_BOT_DEV_HARNESS_READY == astViews[u32I].eBotCap);
    }
  }
  CHECK(DM_TRUE == bFoundAfter);
  CHECK(stObsCap.u32DeltaCount >= 1u);
  CHECK(0 == strcmp(stObsCap.acLastPeer, "dev_obs_3"));
  CHECK(NULL != strstr(stObsCap.acLastPayload, "claude"));
  CHECK(0u == stSrcCap.u32DeltaCount);

  test__stack_close(DM_FALSE);
  test__remove_db_files(acDb);
  return 0;
}

/* ========================================================================== */
/* Case 4: Wired pfOnPeerAuthed 2000ms cooldown coalesces 2x/4x bursts in     */
/*         Follower & Primary stable roles; demotion bypasses cooldown        */
/* ========================================================================== */
static int case_peer_authed_cooldown_prevents_storm(const char *pcDir)
{
  char acDbF[256];
  char acDbP[256];
  bf835_tx_cap_st stCapF;
  bf835_tx_cap_st stCapP;
  bf_cluster_node_st stN1;
  bf_cluster_node_st stN2;
  bf_cluster_node_st stN3;
  bf_cluster_node_st stPeerNode;
  uint32 u32F2xLocal = 0u;
  uint32 u32F4xLocal = 0u;
  uint32 u32P2xLocal = 0u;
  uint32 u32P2xRelay = 0u;
  uint32 u32P4xLocal = 0u;
  uint32 u32P4xRelay = 0u;
  uint32 u32BaseLocal = 0u;
  uint32 u32BaseRelay = 0u;

  /* (A) Follower stable role: wired pfOnPeerAuthed 2x burst + demote bypass + 4x burst */
  (void)snprintf(acDbF, sizeof(acDbF), "%s/bf835_c4_f.db", pcDir);
  test__remove_db_files(acDbF);
  g_stEnv.i64WallMs = 1766600300000LL;
  g_stEnv.u64MonoMs = 10000u;

  CHECK(0 ==
        test__stack_open(acDbF, "dev_f", BF_CROLE_FOLLOWER_SYNCED, BF835_FULL_HARNESSES, DM_FALSE));
  CHECK(0 == test__enroll_test_account(NULL, 0u));
  CHECK(DM_OK == bf_cluster_sync_transport_start(0u, NULL, NULL));
  CHECK(NULL != g_stTr.stHooks.pfOnPeerAuthed);
  memset(&stCapF, 0, sizeof(stCapF));
  bf_str_copy(stCapF.acLocalUid, sizeof(stCapF.acLocalUid), "dev_f");
  bf_str_copy(stCapF.acPeerRelayUid, sizeof(stCapF.acPeerRelayUid), "dev_p");
  CHECK(DM_OK == sync_peer_register("dev_p", NULL, DM_TRUE, test__cap_tx_cb, &stCapF));
  sync_peer_set_authed("dev_p", DM_TRUE);

  /* 2x wired pfOnPeerAuthed burst within <2s (t=10000, t=10500) -> exact 1 local dev_node delta */
  g_stTr.stHooks.pfOnPeerAuthed("dev_p", g_stTr.stHooks.pvUser);
  CHECK(DM_OK == test__flush_sync_blocking());
  CHECK(1u == stCapF.u32LocalNodeDeltaCount);
  CHECK(0u == stCapF.u32PeerRelayDeltaCount);
  CHECK(DM_OK == bf_cluster_node_get("dev_f", &stN1));

  g_stEnv.u64MonoMs = 10500u;
  g_stTr.stHooks.pfOnPeerAuthed("dev_p", g_stTr.stHooks.pvUser);
  CHECK(DM_OK == test__flush_sync_blocking());
  CHECK(1u == stCapF.u32LocalNodeDeltaCount);
  CHECK(0u == stCapF.u32PeerRelayDeltaCount);
  CHECK(DM_OK == bf_cluster_node_get("dev_f", &stN2));
  CHECK(stN2.i64UpdatedMs == stN1.i64UpdatedMs);
  u32F2xLocal = stCapF.u32LocalNodeDeltaCount;

  /* Immediate demotion inside cooldown (t=10600, bBypassCooldown=DM_TRUE) -> pushes (+1) */
  g_stEnv.u64MonoMs = 10600u;
  bf__cluster_demote_to_follower(4u, "dev_p", "test_bypass");
  CHECK(DM_OK == test__flush_sync_blocking());
  CHECK(2u == stCapF.u32LocalNodeDeltaCount);
  CHECK(DM_OK == bf_cluster_node_get("dev_f", &stN3));
  CHECK(stN3.i64UpdatedMs > stN2.i64UpdatedMs);

  /* Advance >=2s (t=13000) for cooldown expiry, then 4x wired pfOnPeerAuthed burst within <2s */
  u32BaseLocal = stCapF.u32LocalNodeDeltaCount;
  {
    static const uint64 s_au64Times[4] = {13000u, 13400u, 13800u, 14200u};
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < 4u; u32I++)
    {
      g_stEnv.u64MonoMs = s_au64Times[u32I];
      g_stTr.stHooks.pfOnPeerAuthed("dev_p", g_stTr.stHooks.pvUser);
      CHECK(DM_OK == test__flush_sync_blocking());
    }
  }
  u32F4xLocal = stCapF.u32LocalNodeDeltaCount - u32BaseLocal;
  CHECK(1u == u32F4xLocal);
  CHECK(0u == stCapF.u32PeerRelayDeltaCount);

  test__stack_close(DM_FALSE);
  test__remove_db_files(acDbF);

  /* (B) Primary stable role with registered peer "dev_peer": separate local vs peer-row relay */
  (void)snprintf(acDbP, sizeof(acDbP), "%s/bf835_c4_p.db", pcDir);
  test__remove_db_files(acDbP);
  g_stEnv.i64WallMs = 1766600350000LL;
  g_stEnv.u64MonoMs = 20000u;

  CHECK(0 == test__stack_open(acDbP, "dev_p", BF_CROLE_PRIMARY, BF835_FULL_HARNESSES, DM_FALSE));
  memset(&stPeerNode, 0, sizeof(stPeerNode));
  bf_str_copy(stPeerNode.acDeviceID, sizeof(stPeerNode.acDeviceID), "dev_peer");
  bf_str_copy(stPeerNode.acName, sizeof(stPeerNode.acName), "PeerNode");
  bf_str_copy(stPeerNode.acOs, sizeof(stPeerNode.acOs), "linux");
  bf_str_copy(stPeerNode.acFormFactor, sizeof(stPeerNode.acFormFactor), "desktop");
  stPeerNode.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stPeerNode.bOnline = DM_TRUE;
  bf_str_copy(stPeerNode.acHarnessesJson, sizeof(stPeerNode.acHarnessesJson), "[]");
  stPeerNode.i64LastSeenMs = g_stEnv.i64WallMs;
  stPeerNode.i64UpdatedMs = g_stEnv.i64WallMs;
  CHECK(DM_OK == bf_cluster_node_upsert(&stPeerNode));
  test__drain_loop(10u);

  CHECK(0 == test__enroll_test_account(NULL, 0u));
  CHECK(DM_OK == bf_cluster_sync_transport_start(0u, NULL, NULL));
  CHECK(NULL != g_stTr.stHooks.pfOnPeerAuthed);
  memset(&stCapP, 0, sizeof(stCapP));
  bf_str_copy(stCapP.acLocalUid, sizeof(stCapP.acLocalUid), "dev_p");
  bf_str_copy(stCapP.acPeerRelayUid, sizeof(stCapP.acPeerRelayUid), "dev_peer");
  CHECK(DM_OK == sync_peer_register("dev_peer", NULL, DM_TRUE, test__cap_tx_cb, &stCapP));
  sync_peer_set_authed("dev_peer", DM_TRUE);
  /* Flush pre-existing upsert dirty entries before measuring bursts */
  CHECK(DM_OK == test__flush_sync_blocking());
  stCapP.u32DeltaCount = 0u;
  stCapP.u32LocalNodeDeltaCount = 0u;
  stCapP.u32PeerRelayDeltaCount = 0u;

  /* Primary 2x burst within <2s (t=20000, t=20500) -> exact 1 local dev_p push, peer_relay >=1 */
  g_stEnv.u64MonoMs = 20000u;
  g_stTr.stHooks.pfOnPeerAuthed("dev_peer", g_stTr.stHooks.pvUser);
  CHECK(DM_OK == test__flush_sync_blocking());
  g_stEnv.u64MonoMs = 20500u;
  g_stTr.stHooks.pfOnPeerAuthed("dev_peer", g_stTr.stHooks.pvUser);
  CHECK(DM_OK == test__flush_sync_blocking());
  u32P2xLocal = stCapP.u32LocalNodeDeltaCount;
  u32P2xRelay = stCapP.u32PeerRelayDeltaCount;
  CHECK(1u == u32P2xLocal);
  CHECK(u32P2xRelay >= 1u);

  /* Advance >=2s (t=23000) for cooldown expiry, then 4x burst within <2s */
  u32BaseLocal = stCapP.u32LocalNodeDeltaCount;
  u32BaseRelay = stCapP.u32PeerRelayDeltaCount;
  {
    static const uint64 s_au64Times[4] = {23000u, 23400u, 23800u, 24200u};
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < 4u; u32I++)
    {
      g_stEnv.u64MonoMs = s_au64Times[u32I];
      g_stTr.stHooks.pfOnPeerAuthed("dev_peer", g_stTr.stHooks.pvUser);
      CHECK(DM_OK == test__flush_sync_blocking());
    }
  }
  u32P4xLocal = stCapP.u32LocalNodeDeltaCount - u32BaseLocal;
  u32P4xRelay = stCapP.u32PeerRelayDeltaCount - u32BaseRelay;
  CHECK(1u == u32P4xLocal);
  CHECK(u32P4xRelay >= 1u);

  printf("[Case 4] follower: 2x_local=%u demote_bypass=+1 4x_local=%u peer_relay=%u | "
         "primary: 2x_local=%u 2x_peer_relay=%u 4x_local=%u 4x_peer_relay=%u\n",
         (unsigned)u32F2xLocal, (unsigned)u32F4xLocal, (unsigned)stCapF.u32PeerRelayDeltaCount,
         (unsigned)u32P2xLocal, (unsigned)u32P2xRelay, (unsigned)u32P4xLocal,
         (unsigned)u32P4xRelay);

  test__stack_close(DM_FALSE);
  test__remove_db_files(acDbP);
  return 0;
}

/* ========================================================================== */
/* Case 5: BF-767 empty local harness refreshes from real catalog_probe cache */
/*         + negative zero-harness case stays managed_only                    */
/* ========================================================================== */
static int test__write_probe_cli_script(const char *pcDir, char *pcPathOut, size_t uCap)
{
  bool_t bWin = (0 == strcmp(dm_os_platform_tag(), "windows")) ? DM_TRUE : DM_FALSE;
  const char *pcBody =
      (DM_TRUE == bWin) ? "@echo off\r\necho codex 0.99.0\r\n" : "#!/bin/sh\necho 'codex 0.99.0'\n";
  dm_fs_st stFs;

  (void)snprintf(pcPathOut, uCap, "%s/bf835_codex.%s", pcDir, (DM_TRUE == bWin) ? "cmd" : "sh");
  CHECK(DM_OK ==
        dm_fs_write_atomic(pcPathOut, pcBody, strlen(pcBody), (DM_TRUE == bWin) ? 0644 : 0755));
  (void)stFs;
  return 0;
}

#define CHECK_GOTO(cond, rc_var, lbl)                                                              \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      (rc_var) = 1;                                                                                \
      goto lbl;                                                                                    \
    }                                                                                              \
  } while (0)

static int case_empty_local_harness_refreshes_from_probe_cache(const char *pcDir)
{
  char acDb[256];
  char acDbZero[256];
  char acCliPath[320];
  char *pcSavedPath = NULL;
  size_t uPathLen = 65536u;
  bool_t bHadPath = DM_FALSE;
  bool_t bPathReplaced = DM_FALSE;
  char acSavedOvOnly[32];
  size_t uOvOnlyLen = sizeof(acSavedOvOnly);
  bool_t bHadOvOnly = DM_FALSE;
  bool_t bOvOnlyReplaced = DM_FALSE;
  bool_t bStackAOpen = DM_FALSE;
  bool_t bStackBOpen = DM_FALSE;
  bf835_wait_st stW;
  bf835_tx_cap_st stCap;
  bf_cluster_node_st stNode;
  int iRc = 0;

  (void)snprintf(acDb, sizeof(acDb), "%s/bf835_c5.db", pcDir);
  (void)snprintf(acDbZero, sizeof(acDbZero), "%s/bf835_c5_zero.db", pcDir);
  acCliPath[0] = '\0';
  test__remove_db_files(acDb);
  test__remove_db_files(acDbZero);

  /* S5A-1C-01: isolate PATH to pcDir so catalog_probe_local_clis_ex never scans full host PATH */
  pcSavedPath = (char *)dm_calloc_tag(1u, uPathLen, DM_MEM_TAG_SCENARIO);
  CHECK_GOTO(NULL != pcSavedPath, iRc, cleanup);
  if (0 == dm_os_getenv("PATH", pcSavedPath, &uPathLen))
  {
    bHadPath = DM_TRUE;
  }
  CHECK_GOTO(0 == dm_os_setenv("PATH", pcDir), iRc, cleanup);
  bPathReplaced = DM_TRUE;

  CHECK_GOTO(0 == test__write_probe_cli_script(pcDir, acCliPath, sizeof(acCliPath)), iRc, cleanup);

  /* Part A: Populate real catalog_probe cache, start cluster with empty "[]" -> force-push heals */
  g_stEnv.i64WallMs = 1766600400000LL;
  g_stEnv.u64MonoMs = 50000u;
  cat__probe_reset();
  CHECK_GOTO(0 == test__stack_open(acDb, "dev_f", BF_CROLE_FOLLOWER_SYNCED, "[]", DM_TRUE), iRc,
             cleanup);
  bStackAOpen = DM_TRUE;

  stW.iPending = 1;
  stW.iRc = DM_OK;
  CHECK_GOTO(DM_OK == catalog_cli_override_set("codex", acCliPath, test__on_wait_done, &stW), iRc,
             cleanup);
  test__wait_until(&stW.iPending, 5000u);
  CHECK_GOTO(0 == stW.iPending, iRc, cleanup);
  CHECK_GOTO(DM_OK == stW.iRc, iRc, cleanup);

  stW.iPending = 1;
  stW.iRc = DM_OK;
  CHECK_GOTO(DM_OK == catalog_probe_local_clis_ex(DM_TRUE, test__on_wait_done, &stW), iRc, cleanup);
  test__wait_until(&stW.iPending, 15000u);
  CHECK_GOTO(0 == stW.iPending, iRc, cleanup);
  CHECK_GOTO(DM_OK == stW.iRc, iRc, cleanup);

  /* Confirm local slot is still "[]" before force-push, then verify BF-767 refresh heals it */
  memset(&stNode, 0, sizeof(stNode));
  CHECK_GOTO(DM_OK == bf_cluster_node_get("dev_f", &stNode), iRc, cleanup);
  CHECK_GOTO(0 == strcmp(stNode.acHarnessesJson, "[]"), iRc, cleanup);

  memset(&stCap, 0, sizeof(stCap));
  CHECK_GOTO(DM_OK == sync_peer_register("dev_p", NULL, DM_TRUE, test__cap_tx_cb, &stCap), iRc,
             cleanup);
  sync_peer_set_authed("dev_p", DM_TRUE);
  bf_cluster_force_push_local_node("reconcile_follower", DM_TRUE);
  CHECK_GOTO(DM_OK == test__flush_sync_blocking(), iRc, cleanup);

  memset(&stNode, 0, sizeof(stNode));
  CHECK_GOTO(DM_OK == bf_cluster_node_get("dev_f", &stNode), iRc, cleanup);
  CHECK_GOTO(NULL != strstr(stNode.acHarnessesJson, "codex"), iRc, cleanup);
  CHECK_GOTO(BF_BOT_DEV_HARNESS_READY == bf_cluster_eval_bot_dev_cap(&stNode, "codex"), iRc,
             cleanup);
  CHECK_GOTO(stCap.u32DeltaCount >= 1u, iRc, cleanup);
  CHECK_GOTO(NULL != strstr(stCap.acLastPayload, "codex"), iRc, cleanup);

  test__stack_close(DM_TRUE);
  bStackAOpen = DM_FALSE;
  /* BF-836 GAP-CAT-1: clear host PATH probe cache for simulated separate zero-harness device */
  memset(acSavedOvOnly, 0, sizeof(acSavedOvOnly));
  if (0 == dm_os_getenv("BOTFLOW_E2E_NO_VENDOR_CLI", acSavedOvOnly, &uOvOnlyLen))
  {
    bHadOvOnly = DM_TRUE;
  }
  CHECK_GOTO(0 == dm_os_setenv("BOTFLOW_E2E_NO_VENDOR_CLI", "1"), iRc, cleanup);
  bOvOnlyReplaced = DM_TRUE;
  cat__probe_reset();

  /* Part B: Negative zero-harness node stays BF_BOT_DEV_MANAGED_ONLY cleanly */
  g_stEnv.u64MonoMs = 60000u;
  CHECK_GOTO(0 == test__stack_open(acDbZero, "dev_zero", BF_CROLE_FOLLOWER_SYNCED, "[]", DM_FALSE),
             iRc, cleanup);
  bStackBOpen = DM_TRUE;
  bf_cluster_force_push_local_node("reconcile_follower", DM_TRUE);
  CHECK_GOTO(DM_OK == test__flush_sync_blocking(), iRc, cleanup);
  memset(&stNode, 0, sizeof(stNode));
  CHECK_GOTO(DM_OK == bf_cluster_node_get("dev_zero", &stNode), iRc, cleanup);
  CHECK_GOTO(BF_BOT_DEV_MANAGED_ONLY == bf_cluster_eval_bot_dev_cap(&stNode, NULL), iRc, cleanup);

cleanup:
  if (DM_TRUE == bStackAOpen)
  {
    test__stack_close(DM_TRUE);
    cat__probe_reset();
  }
  if (DM_TRUE == bStackBOpen)
  {
    test__stack_close(DM_FALSE);
  }
  if (DM_TRUE == bPathReplaced)
  {
    if (DM_TRUE == bHadPath)
    {
      (void)dm_os_setenv("PATH", pcSavedPath);
    }
    else
    {
      (void)dm_os_unsetenv("PATH");
    }
  }
  if (DM_TRUE == bOvOnlyReplaced)
  {
    if (DM_TRUE == bHadOvOnly)
    {
      (void)dm_os_setenv("BOTFLOW_E2E_NO_VENDOR_CLI", acSavedOvOnly);
    }
    else
    {
      (void)dm_os_unsetenv("BOTFLOW_E2E_NO_VENDOR_CLI");
    }
  }
  if (NULL != pcSavedPath)
  {
    dm_free_tag(pcSavedPath);
  }
  if ('\0' != acCliPath[0])
  {
    (void)remove(acCliPath);
  }
  test__remove_db_files(acDb);
  test__remove_db_files(acDbZero);
  return iRc;
}

typedef struct bf835_db_node_q
{
  const char *pcDevID;
  volatile int iPending;
  int iRc;
  bool_t bFound;
  int iOnline;
  int64 i64LastSeenMs;
  int64 i64UpdatedMs;
} bf835_db_node_q_st;

static int test__query_dev_node_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf835_db_node_q_st *pstQ = (bf835_db_node_q_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(
      pstDb, "SELECT online, last_seen_ms, updated_ms FROM dev_node WHERE device_id=?1;", &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pstQ->pcDevID, -1);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    pstQ->bFound = DM_TRUE;
    pstQ->iOnline = dm_db_col_int(pstS, 0);
    pstQ->i64LastSeenMs = dm_db_col_int64(pstS, 1);
    pstQ->i64UpdatedMs = dm_db_col_int64(pstS, 2);
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static void test__on_node_q_done(dm_in int iRc, dm_io void *pvUser)
{
  bf835_db_node_q_st *pstQ = (bf835_db_node_q_st *)pvUser;
  pstQ->iRc = iRc;
  pstQ->iPending = 0;
}

static int test__query_dev_node_db(const char *pcDevID, bf835_db_node_q_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->pcDevID = pcDevID;
  pstOut->iPending = 1;
  CHECK(DM_OK == dm_db_submit(test__query_dev_node_db_job, test__on_node_q_done, pstOut));
  test__wait_until(&pstOut->iPending, 3000u);
  CHECK(0 == pstOut->iPending);
  CHECK(DM_OK == pstOut->iRc);
  return 0;
}

static int test__build_dev_node_delta(char *pcOut, size_t uCap, const char *pcOriginDev,
                                      uint64 u64Epoch, uint64 u64Seq, const char *pcDevID,
                                      int iOnline, const char *pcHarnessesEsc, int64 i64LastSeenMs,
                                      int64 i64UpdatedMs)
{
  char acSeen[64];
  int iN = 0;
  acSeen[0] = '\0';
  if (i64LastSeenMs >= 0)
  {
    (void)snprintf(acSeen, sizeof(acSeen), "\"last_seen_ms\":%lld,", (long long)i64LastSeenMs);
  }
  iN = snprintf(
      pcOut, uCap,
      "{\"type\":\"delta\",\"epoch\":%llu,\"seq\":%llu,\"origin_dev\":\"%s\","
      "\"frame_id\":\"%s:%llu:%llu\",\"items\":[{\"entity_type\":\"dev_node\",\"uid\":\"%s\","
      "\"op\":\"put\",\"payload\":{\"device_id\":\"%s\",\"name\":\"%s\",\"os\":\"linux\","
      "\"device_form_factor\":\"desktop\",\"role_tier\":20,\"is_metered\":0,"
      "\"online\":%d,\"harnesses_json\":\"%s\",\"last_sync_seq\":0,"
      "%s\"updated_ms\":%lld}}]}",
      (unsigned long long)u64Epoch, (unsigned long long)u64Seq, pcOriginDev, pcOriginDev,
      (unsigned long long)u64Epoch, (unsigned long long)u64Seq, pcDevID, pcDevID, pcDevID, iOnline,
      pcHarnessesEsc, acSeen, (long long)i64UpdatedMs);
  return ((iN > 0) && ((size_t)iN < uCap)) ? iN : -1;
}

/* ========================================================================== */
/* Case 6 (S5A-1C-02): 3-node star-relay refreshes last_seen_ms + online=true */
/*         on Primary A (u32Changed>0 -> relay) & Observer C (>45s partition  */
/*         & persisted restart), while stale/offline deltas NEVER revive      */
/* ========================================================================== */
static int case_star_relay_refreshes_last_seen_ms_and_blocks_stale_revival(const char *pcDir)
{
  const char *pcSameH = "[{\"vendor\":\"claude\",\"enabled\":true,\"status\":\"ok\"}]";
  const char *pcSameHEsc = "[{\\\"vendor\\\":\\\"claude\\\",\\\"enabled\\\":true,"
                           "\\\"status\\\":\\\"ok\\\"}]";
  char acDbP[256];
  char acDbC[256];
  char acDelta[1536];
  char acRelayed[8192];
  bf_cluster_node_st stSeed;
  bf_cluster_node_st stRam;
  bf835_db_node_q_st stDbQ;
  bf835_tx_cap_st stSrcCap;
  bf835_tx_cap_st stObsCap;
  int64 i64T0 = 1766600500000LL;
  int64 i64T1 = 1766600510000LL;
  int64 i64T2 = 1766600600000LL;
  bool_t bStackOpen = DM_FALSE;
  int iLen = 0;
  int iRc = 0;

  (void)snprintf(acDbP, sizeof(acDbP), "%s/bf835_c6_p.db", pcDir);
  (void)snprintf(acDbC, sizeof(acDbC), "%s/bf835_c6_c.db", pcDir);
  test__remove_db_files(acDbP);
  test__remove_db_files(acDbC);

  /* 6a) Primary A already has dev_f online=true with identical harnesses; fresher online=1 delta */
  /*     must refresh last_seen_ms, trigger sqlite3_changes()>0, and star-relay to Observer C     */
  g_stEnv.i64WallMs = i64T0;
  g_stEnv.u64MonoMs = 70000u;
  CHECK_GOTO(0 ==
                 test__stack_open(acDbP, "dev_p", BF_CROLE_PRIMARY, BF835_FULL_HARNESSES, DM_FALSE),
             iRc, cleanup);
  bStackOpen = DM_TRUE;
  memset(&stSeed, 0, sizeof(stSeed));
  bf_str_copy(stSeed.acDeviceID, sizeof(stSeed.acDeviceID), "dev_f");
  bf_str_copy(stSeed.acName, sizeof(stSeed.acName), "dev_f");
  bf_str_copy(stSeed.acOs, sizeof(stSeed.acOs), "linux");
  bf_str_copy(stSeed.acFormFactor, sizeof(stSeed.acFormFactor), "desktop");
  stSeed.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stSeed.bOnline = DM_TRUE;
  bf_str_copy(stSeed.acHarnessesJson, sizeof(stSeed.acHarnessesJson), pcSameH);
  stSeed.i64LastSeenMs = i64T0 - 60000LL;
  stSeed.i64UpdatedMs = i64T0 - 60000LL;
  CHECK_GOTO(DM_OK == bf_cluster_node_upsert(&stSeed), iRc, cleanup);
  test__drain_loop(10u);

  memset(&stSrcCap, 0, sizeof(stSrcCap));
  memset(&stObsCap, 0, sizeof(stObsCap));
  CHECK_GOTO(DM_OK == sync_peer_register("dev_f", NULL, DM_TRUE, test__cap_tx_cb, &stSrcCap), iRc,
             cleanup);
  sync_peer_set_authed("dev_f", DM_TRUE);
  CHECK_GOTO(DM_OK == sync_peer_register("dev_obs_3", NULL, DM_TRUE, test__cap_tx_cb, &stObsCap),
             iRc, cleanup);
  sync_peer_set_authed("dev_obs_3", DM_TRUE);

  g_stEnv.i64WallMs = i64T1;
  iLen = test__build_dev_node_delta(acDelta, sizeof(acDelta), "dev_f", g_stSync.u64ClusterEpoch,
                                    101u, "dev_f", 1, pcSameHEsc, -1LL, i64T1);
  CHECK_GOTO(iLen > 0, iRc, cleanup);
  sync__tr_submit_delta_rx("dev_f", acDelta, (uint32)iLen);
  {
    uint64 u64End = (uint64)bf_now_mono_ms() + 3000u;
    while ((0u == stObsCap.u32DeltaCount) && ((uint64)bf_now_mono_ms() < u64End))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      dm_sleep(5u);
    }
    test__drain_loop(16u);
  }
  CHECK_GOTO(0 == test__query_dev_node_db("dev_f", &stDbQ), iRc, cleanup);
  CHECK_GOTO(DM_TRUE == stDbQ.bFound, iRc, cleanup);
  CHECK_GOTO(1 == stDbQ.iOnline, iRc, cleanup);
  CHECK_GOTO(i64T1 == stDbQ.i64LastSeenMs, iRc, cleanup);
  CHECK_GOTO(i64T1 == stDbQ.i64UpdatedMs, iRc, cleanup);
  CHECK_GOTO(stObsCap.u32DeltaCount >= 1u, iRc, cleanup);
  CHECK_GOTO(0 == strcmp(stObsCap.acLastPeer, "dev_obs_3"), iRc, cleanup);
  CHECK_GOTO(NULL != strstr(stObsCap.acLastPayload, "\"updated_ms\""), iRc, cleanup);
  CHECK_GOTO(NULL == strstr(stObsCap.acLastPayload, "\"last_seen_ms\""), iRc, cleanup);
  bf_str_copy(acRelayed, sizeof(acRelayed), stObsCap.acLastPayload);
  test__stack_close(DM_FALSE);
  bStackOpen = DM_FALSE;

  /* 6b) Observer C (not direct peer of dev_f/dev_f2/dev_off): test >45s partition offline + */
  /*     persisted restart online=true + negative stale/offline non-revival                  */
  g_stEnv.i64WallMs = i64T2;
  g_stEnv.u64MonoMs = 80000u;
  CHECK_GOTO(0 == test__stack_open(acDbC, "dev_obs_3", BF_CROLE_FOLLOWER_SYNCED, "[]", DM_FALSE),
             iRc, cleanup);
  bStackOpen = DM_TRUE;

  /* Peer 1: dev_f offline after >45s watchdog (stale last_seen_ms = T2 - 55s) */
  memset(&stSeed, 0, sizeof(stSeed));
  bf_str_copy(stSeed.acDeviceID, sizeof(stSeed.acDeviceID), "dev_f");
  bf_str_copy(stSeed.acName, sizeof(stSeed.acName), "dev_f");
  bf_str_copy(stSeed.acOs, sizeof(stSeed.acOs), "linux");
  bf_str_copy(stSeed.acFormFactor, sizeof(stSeed.acFormFactor), "desktop");
  stSeed.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stSeed.bOnline = DM_FALSE;
  bf_str_copy(stSeed.acHarnessesJson, sizeof(stSeed.acHarnessesJson), pcSameH);
  stSeed.i64LastSeenMs = i64T2 - 55000LL;
  stSeed.i64UpdatedMs = i64T1 - 1000LL;
  CHECK_GOTO(DM_OK == bf_cluster_node_upsert(&stSeed), iRc, cleanup);

  /* Peer 2: dev_f2 persisted restart (online=true, stale last_seen_ms = T2 - 55s) */
  bf_str_copy(stSeed.acDeviceID, sizeof(stSeed.acDeviceID), "dev_f2");
  bf_str_copy(stSeed.acName, sizeof(stSeed.acName), "dev_f2");
  stSeed.bOnline = DM_TRUE;
  stSeed.i64LastSeenMs = i64T2 - 55000LL;
  stSeed.i64UpdatedMs = i64T2 - 55000LL;
  CHECK_GOTO(DM_OK == bf_cluster_node_upsert(&stSeed), iRc, cleanup);

  /* Peer 3: dev_off offline (last_seen_ms = T2 - 60s, updated_ms = T2 - 30s) */
  bf_str_copy(stSeed.acDeviceID, sizeof(stSeed.acDeviceID), "dev_off");
  bf_str_copy(stSeed.acName, sizeof(stSeed.acName), "dev_off");
  stSeed.bOnline = DM_FALSE;
  stSeed.i64LastSeenMs = i64T2 - 60000LL;
  stSeed.i64UpdatedMs = i64T2 - 30000LL;
  CHECK_GOTO(DM_OK == bf_cluster_node_upsert(&stSeed), iRc, cleanup);
  test__drain_loop(16u);

  /* Apply star-relayed delta from Primary A for dev_f -> revives & refreshes last_seen_ms=T2 */
  sync__tr_submit_delta_rx("dev_p", acRelayed, (uint32)strlen(acRelayed));
  test__drain_loop(24u);
  CHECK_GOTO(0 == test__query_dev_node_db("dev_f", &stDbQ), iRc, cleanup);
  CHECK_GOTO(1 == stDbQ.iOnline, iRc, cleanup);
  CHECK_GOTO(i64T2 == stDbQ.i64LastSeenMs, iRc, cleanup);
  CHECK_GOTO(i64T1 == stDbQ.i64UpdatedMs, iRc, cleanup);
  memset(&stRam, 0, sizeof(stRam));
  CHECK_GOTO(DM_OK == bf_cluster_node_get("dev_f", &stRam), iRc, cleanup);
  CHECK_GOTO(DM_TRUE == stRam.bOnline, iRc, cleanup);
  CHECK_GOTO(i64T2 == stRam.i64LastSeenMs, iRc, cleanup);

  /* Apply fresher online delta for dev_f2 -> refreshes stale last_seen_ms to T2 */
  iLen = test__build_dev_node_delta(acDelta, sizeof(acDelta), "dev_f2", g_stSync.u64ClusterEpoch,
                                    102u, "dev_f2", 1, pcSameHEsc, -1LL, i64T2 + 1000LL);
  CHECK_GOTO(iLen > 0, iRc, cleanup);
  sync__tr_submit_delta_rx("dev_p", acDelta, (uint32)iLen);
  test__drain_loop(24u);
  CHECK_GOTO(0 == test__query_dev_node_db("dev_f2", &stDbQ), iRc, cleanup);
  CHECK_GOTO(1 == stDbQ.iOnline, iRc, cleanup);
  CHECK_GOTO(i64T2 == stDbQ.i64LastSeenMs, iRc, cleanup);
  memset(&stRam, 0, sizeof(stRam));
  CHECK_GOTO(DM_OK == bf_cluster_node_get("dev_f2", &stRam), iRc, cleanup);
  CHECK_GOTO(DM_TRUE == stRam.bOnline, iRc, cleanup);
  CHECK_GOTO(i64T2 == stRam.i64LastSeenMs, iRc, cleanup);

  /* Negative: stale online=1 (updated_ms == old & < old) + offline online=0 NEVER revive/bump */
  iLen = test__build_dev_node_delta(acDelta, sizeof(acDelta), "dev_off", g_stSync.u64ClusterEpoch,
                                    103u, "dev_off", 1, pcSameHEsc, i64T2, i64T2 - 30000LL);
  CHECK_GOTO(iLen > 0, iRc, cleanup);
  sync__tr_submit_delta_rx("dev_p", acDelta, (uint32)iLen);
  iLen = test__build_dev_node_delta(acDelta, sizeof(acDelta), "dev_off", g_stSync.u64ClusterEpoch,
                                    104u, "dev_off", 1, pcSameHEsc, i64T2, i64T2 - 40000LL);
  CHECK_GOTO(iLen > 0, iRc, cleanup);
  sync__tr_submit_delta_rx("dev_p", acDelta, (uint32)iLen);
  iLen = test__build_dev_node_delta(acDelta, sizeof(acDelta), "dev_off", g_stSync.u64ClusterEpoch,
                                    105u, "dev_off", 0, pcSameHEsc, i64T2, i64T2 - 10000LL);
  CHECK_GOTO(iLen > 0, iRc, cleanup);
  sync__tr_submit_delta_rx("dev_p", acDelta, (uint32)iLen);
  test__drain_loop(24u);

  CHECK_GOTO(0 == test__query_dev_node_db("dev_off", &stDbQ), iRc, cleanup);
  CHECK_GOTO(0 == stDbQ.iOnline, iRc, cleanup);
  CHECK_GOTO((i64T2 - 60000LL) == stDbQ.i64LastSeenMs, iRc, cleanup);
  memset(&stRam, 0, sizeof(stRam));
  CHECK_GOTO(DM_OK == bf_cluster_node_get("dev_off", &stRam), iRc, cleanup);
  CHECK_GOTO(DM_FALSE == stRam.bOnline, iRc, cleanup);
  CHECK_GOTO((i64T2 - 60000LL) == stRam.i64LastSeenMs, iRc, cleanup);

cleanup:
  if (DM_TRUE == bStackOpen)
  {
    test__stack_close(DM_FALSE);
  }
  test__remove_db_files(acDbP);
  test__remove_db_files(acDbC);
  return iRc;
}

int main(void)
{
  char acTmp[192];
  char acDir[256];
  size_t uTmpLen = sizeof(acTmp);
  dm_fs_st stFs;
  size_t uLeaked = 0u;
  int iRc = 0;

  dm_set_loop_thread();
  memset(acTmp, 0, sizeof(acTmp));
  if ((0 != dm_os_tmpdir(acTmp, &uTmpLen)) || ('\0' == acTmp[0]))
  {
    bf_str_copy(acTmp, sizeof(acTmp), "/tmp");
  }
  (void)snprintf(acDir, sizeof(acDir), "%s/bf835_l1_%llu", acTmp,
                 (unsigned long long)bf_now_mono_ms());
  memset(&stFs, 0, sizeof(stFs));
  (void)dm_fs_mkdir(NULL, &stFs, acDir, 0700, NULL);
  dm_fs_req_cleanup(&stFs);

  iRc = case_standalone_preprobe_then_demote_bypasses_hash_dedup(acDir);
  if (0 == iRc)
    iRc = case_peer_authed_pushes_persisted_follower(acDir);
  if (0 == iRc)
    iRc = case_peer_apply_flips_managed_only_to_harness_ready_and_relays(acDir);
  if (0 == iRc)
    iRc = case_peer_authed_cooldown_prevents_storm(acDir);
  if (0 == iRc)
    iRc = case_empty_local_harness_refreshes_from_probe_cache(acDir);
  if (0 == iRc)
    iRc = case_star_relay_refreshes_last_seen_ms_and_blocks_stale_revival(acDir);

  memset(&stFs, 0, sizeof(stFs));
  (void)dm_fs_rmdir(NULL, &stFs, acDir, NULL);
  dm_fs_req_cleanup(&stFs);
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  (void)dm_loop_close(dm_default_loop());

  uLeaked = dm_mem_leaked_bytes();
  if ((0 == iRc) && (0u != uLeaked))
  {
    fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", uLeaked);
    iRc = 1;
  }
  if (0 == iRc)
  {
    printf("[PASS] test_bf835_cluster_join_harness_sync (6/6 cases, 0B leak)\n");
  }
  return iRc;
}
