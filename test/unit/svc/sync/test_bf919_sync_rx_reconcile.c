/**
 ******************************************************************************
 * @file    test_bf919_sync_rx_reconcile.c
 * @brief   BF-919 / BF-882 (V-T4-BE-14) 同步 RX 队列溢出恢复与背压门限回归单测：
 *          1. 验证高水位背压门限 BF_SYNC_RX_BP_HIGH_WM == 256u 与 >512 突发零丢帧；
 *          2. 验证 digest 队列 >2048 溢出设置 bDeltaOverflowed + RX 背压并触发恢复；
 *          3. 验证 delta 队列 >2048 溢出设置 bDeltaOverflowed + RX 背压并触发恢复；
 *          4. 验证全路径 0B 内存泄漏与零临时目录残留。
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "common/bf_common_util.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/sync/bf_svc_sync_transport_priv.h"

#include <dm.h>
#include <dm/codec.h>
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
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct bf919_barrier
{
  dm_mutex_t stLock;
  bool_t bEntered;
  bool_t bRelease;
  int iDone;
} bf919_barrier_st;

typedef struct bf919_cli
{
  uint8 au8SrvPriv[DM_CRYPTO_ED25519_PRIV_LEN];
  uint8 au8SrvPub[DM_CRYPTO_ED25519_PUB_LEN];
  uint8 au8CliPriv[DM_CRYPTO_ED25519_PRIV_LEN];
  uint8 au8CliPub[DM_CRYPTO_ED25519_PUB_LEN];
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  char acScratch[4096];
  uint8 au8Rx[32768];
  size_t uRxLen;
  uint32 u32OplogReqCnt;
  bool_t bClosed;
} bf919_cli_st;

static int bf919__barrier_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf919_barrier_st *pstB = (bf919_barrier_st *)pvUser;
  uint32 u32Guard = 0u;
  (void)pstDb;
  dm_mutex_lock(&pstB->stLock);
  pstB->bEntered = DM_TRUE;
  dm_mutex_unlock(&pstB->stLock);
  while (u32Guard++ < 4000u)
  {
    bool_t bRel = DM_FALSE;
    dm_mutex_lock(&pstB->stLock);
    bRel = pstB->bRelease;
    dm_mutex_unlock(&pstB->stLock);
    if (DM_TRUE == bRel)
      break;
    dm_sleep(1u);
  }
  return DM_OK;
}

static void bf919__barrier_db_done(dm_in int iRc, dm_io void *pvUser)
{
  bf919_barrier_st *pstB = (bf919_barrier_st *)pvUser;
  (void)iRc;
  pstB->iDone = 1;
}

static int bf919__barrier_arm(dm_io bf919_barrier_st *pstB)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + 3000u;
  dm_mutex_lock(&pstB->stLock);
  pstB->bEntered = DM_FALSE;
  pstB->bRelease = DM_FALSE;
  dm_mutex_unlock(&pstB->stLock);
  pstB->iDone = 0;
  CHECK(DM_OK == dm_db_submit(bf919__barrier_db_job, bf919__barrier_db_done, pstB));
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    bool_t bIn = DM_FALSE;
    dm_mutex_lock(&pstB->stLock);
    bIn = pstB->bEntered;
    dm_mutex_unlock(&pstB->stLock);
    if (DM_TRUE == bIn)
      return 0;
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(1u);
  }
  return 1;
}

static void bf919__barrier_release(dm_io bf919_barrier_st *pstB)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + 5000u;
  dm_mutex_lock(&pstB->stLock);
  pstB->bRelease = DM_TRUE;
  dm_mutex_unlock(&pstB->stLock);
  while ((0 == pstB->iDone) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(1u);
  }
}

static int bf919__srv_build_hello(dm_in const char *pcNonce, dm_out bf_sync_hello_info_st *pstOut,
                                  dm_io void *pvUser)
{
  bf919_cli_st *pstC = (bf919_cli_st *)pvUser;
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
  char acMsg[128];
  int iML = 0;

  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acDeviceID, sizeof(pstOut->acDeviceID), "dev_f919");
  bf_str_copy(pstOut->acName, sizeof(pstOut->acName), "Follower919");
  bf_str_copy(pstOut->acOs, sizeof(pstOut->acOs), "macos");
  bf_str_copy(pstOut->acFormFactor, sizeof(pstOut->acFormFactor), "desktop");
  bf_str_copy(pstOut->acRole, sizeof(pstOut->acRole), "follower");
  pstOut->u32RoleTier = 20u;
  pstOut->u64ClusterEpoch = 2u;
  bf_str_copy(pstOut->acPrimaryDeviceID, sizeof(pstOut->acPrimaryDeviceID), "dev_p919");
  bf_str_copy(pstOut->acNonce, sizeof(pstOut->acNonce), (NULL != pcNonce) ? pcNonce : "");
  (void)dm_hex_encode(pstC->au8SrvPub, sizeof(pstC->au8SrvPub), pstOut->acEd25519PubHex,
                      sizeof(pstOut->acEd25519PubHex), 0u);
  iML = snprintf(acMsg, sizeof(acMsg), "%s:%s", pstOut->acDeviceID, pstOut->acNonce);
  (void)dm_crypto_ed25519_sign(pstC->au8SrvPriv, (const uint8 *)acMsg, (size_t)iML, au8Sig);
  (void)dm_hex_encode(au8Sig, sizeof(au8Sig), pstOut->acSigHex, sizeof(pstOut->acSigHex), 0u);
  return DM_OK;
}

static int bf919__srv_verify_peer(dm_in const bf_sync_hello_info_st *pstPeer,
                                  dm_in const char *pcRemoteIp, dm_in uint16 u16SyncPort,
                                  dm_io void *pvUser)
{
  (void)pstPeer;
  (void)pcRemoteIp;
  (void)u16SyncPort;
  (void)pvUser;
  return DM_OK;
}

static void bf919__cli_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  bf919_cli_st *pstC = (bf919_cli_st *)pstH->data;
  (void)uSug;
  pstB->base = pstC->acScratch;
  pstB->len = sizeof(pstC->acScratch);
}

static void bf919__cli_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                            dm_in const dm_buf_st *pstB)
{
  bf919_cli_st *pstC = (bf919_cli_st *)pstS->data;
  if ((NULL == pstC) || (nRead <= 0))
    return;
  if ((pstC->uRxLen + (size_t)nRead) <= sizeof(pstC->au8Rx))
  {
    memcpy(pstC->au8Rx + pstC->uRxLen, pstB->base, (size_t)nRead);
    pstC->uRxLen += (size_t)nRead;
  }
  while (pstC->uRxLen >= (1u + DM_FRAME_HEAD))
  {
    dm_frame_head_st stH;
    size_t uFLen = 0u;
    memset(&stH, 0, sizeof(stH));
    if (0 != dm_frame_get(pstC->au8Rx + 1u, &stH))
      break;
    uFLen = (size_t)stH.u8Hlen * 4u + (size_t)stH.u32Len;
    if (pstC->uRxLen < (1u + uFLen))
      break;
    if ((BF_CHAN_ID_SYNC == pstC->au8Rx[0]) && (BF_SYNC_OP_OPLOG_REQ == stH.u.stNotify.u16TopicID))
      pstC->u32OplogReqCnt++;
    memmove(pstC->au8Rx, pstC->au8Rx + 1u + uFLen, pstC->uRxLen - (1u + uFLen));
    pstC->uRxLen -= (1u + uFLen);
  }
}

static void bf919__cli_on_connect(dm_io dm_connect_st *pstReq, dm_in int iStatus)
{
  bf919_cli_st *pstC = (bf919_cli_st *)pstReq->data;
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
  char acPub[DM_CRYPTO_ED25519_PUB_LEN * 2u + 1u];
  char acSig[DM_CRYPTO_ED25519_SIG_LEN * 2u + 1u];
  char acHello[512];
  const char *pcMsg = "dev_p919:nonce-cli-919";
  int iN = 0;
  if ((NULL == pstC) || (iStatus < 0))
    return;
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, bf919__cli_alloc, bf919__cli_read);
  (void)dm_hex_encode(pstC->au8CliPub, sizeof(pstC->au8CliPub), acPub, sizeof(acPub), 0u);
  (void)dm_crypto_ed25519_sign(pstC->au8CliPriv, (const uint8 *)pcMsg, strlen(pcMsg), au8Sig);
  (void)dm_hex_encode(au8Sig, sizeof(au8Sig), acSig, sizeof(acSig), 0u);
  iN = snprintf(acHello, sizeof(acHello),
                "{\"proto_ver\":3,\"device_id\":\"dev_p919\",\"name\":\"Primary919\","
                "\"os\":\"macos\",\"device_form_factor\":\"desktop\",\"role\":\"primary\","
                "\"role_tier\":30,\"cluster_epoch\":2,\"primary_device_id\":\"dev_p919\","
                "\"ed25519_pub\":\"%s\",\"nonce\":\"nonce-cli-919\",\"sig_hex\":\"%s\","
                "\"sync_port\":0}",
                acPub, acSig);
  (void)sync__tr_send_stream_framed(&pstC->stTcp, BF_CHAN_ID_CTRL, BF_SYNC_OP_HELLO, 1u, acHello,
                                    (uint32)iN);
}

static void bf919__cli_on_closed(dm_io dm_handle_st *pstH)
{
  bf919_cli_st *pstC = (bf919_cli_st *)pstH->data;
  if (NULL != pstC)
    pstC->bClosed = DM_TRUE;
}

static bf__sync_conn_st *bf919__find_srv_conn(const char *pcPeerID)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_SYNC_TR_CONN_MAX; u32I++)
  {
    bf__sync_conn_st *pstC = g_stTr.apstConns[u32I];
    if ((NULL != pstC) && (DM_TRUE == pstC->bConnected) && (DM_TRUE == pstC->bAuthed) &&
        (0 == strcmp(pstC->acPeerID, pcPeerID)))
      return pstC;
  }
  return NULL;
}

static void bf919__pump_drain(uint32 u32MaxMs, const bf__sync_peer_st *pstPeer,
                              const bf__sync_conn_st *pstConn, const bf919_cli_st *pstCli,
                              uint32 u32WantOplog)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32MaxMs;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    uint32 u32K = 0u;
    for (u32K = 0u; u32K < 64u; u32K++)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      if ((DM_FALSE == pstConn->bReadPaused) && (DM_FALSE == pstPeer->bDeltaOverflowed) &&
          (pstCli->u32OplogReqCnt >= u32WantOplog))
        return;
    }
    dm_sleep(1u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void bf919__submit_unique_delta(const char *pcPeer, uint32 *pu32Seq)
{
  char acBuf[128];
  int iN = snprintf(acBuf, sizeof(acBuf), "{\"origin_device_id\":\"%s\",\"seq\":%u,\"items\":[]}",
                    pcPeer, (unsigned)(++(*pu32Seq)));
  if (iN > 0)
    sync__tr_submit_delta_rx(pcPeer, acBuf, (uint32)iN);
}

static int run_bf919_suite(const char *pcDir)
{
  char acDb[512];
  bf_svc_sync_opt_st stOpt;
  bf_svc_sync_transport_hooks_st stHooks;
  bf919_cli_st stCli;
  bf919_barrier_st stBar;
  struct sockaddr_in stAddr;
  bf__sync_peer_st *pstPeer = NULL;
  bf__sync_conn_st *pstConn = NULL;
  const char *pcValidDigest =
      "{\"epoch\":2,\"entity_type\":\"chat_msg\","
      "\"sha256_hex\":\"0000000000000000000000000000000000000000000000000000000000000000\","
      "\"live_count\":0,\"live_uids\":[]}";
  uint16 u16Port = 0u;
  uint32 u32I = 0u;
  uint32 u32Seq = 0u;
  uint64 u64End = 0u;

  (void)snprintf(acDb, sizeof(acDb), "%s/bf919_rx.db", pcDir);
  memset(&stCli, 0, sizeof(stCli));
  memset(&stBar, 0, sizeof(stBar));
  CHECK(DM_OK == dm_mutex_init(&stBar.stLock));
  CHECK(DM_OK == dm_crypto_ed25519_keygen(stCli.au8SrvPriv, stCli.au8SrvPub));
  CHECK(DM_OK == dm_crypto_ed25519_keygen(stCli.au8CliPriv, stCli.au8CliPub));

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = "dev_f919";
  stOpt.u32DebounceMs = 50u;
  CHECK(DM_OK == bf_svc_sync_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  bf_svc_sync_set_epoch(2u, DM_FALSE);
  bf_svc_sync_set_primary("dev_p919");
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfBuildHello = bf919__srv_build_hello;
  stHooks.pfVerifyPeer = bf919__srv_verify_peer;
  stHooks.pvUser = &stCli;
  CHECK(DM_OK == bf_svc_sync_transport_start(0u, &stHooks));
  u16Port = bf_svc_sync_transport_port();
  CHECK(u16Port > 0u);

  CHECK(0 == dm_tcp_init(dm_default_loop(), &stCli.stTcp));
  stCli.stTcp.data = &stCli;
  stCli.stConn.data = &stCli;
  CHECK(0 == dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr));
  CHECK(0 == dm_tcp_connect(&stCli.stConn, &stCli.stTcp, (const struct sockaddr *)&stAddr,
                            bf919__cli_on_connect));
  u64End = (uint64)bf_now_mono_ms() + 3000u;
  while ((DM_FALSE == bf_svc_sync_is_direct_peer("dev_p919")) &&
         ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  CHECK(DM_TRUE == bf_svc_sync_is_direct_peer("dev_p919"));
  pstPeer = sync__find_peer("dev_p919");
  pstConn = bf919__find_srv_conn("dev_p919");
  CHECK((NULL != pstPeer) && (NULL != pstConn));
  CHECK(DM_FALSE == pstConn->bReadPaused);

  /* Case 1: BP_HIGH_WM == 256u (2 in-flight + 255 queued = 257 not paused; +1 -> 256 paused)
   *         and >512 delta burst absorbed with 0 drops */
  CHECK(0 == bf919__barrier_arm(&stBar));
  for (u32I = 0u; u32I < 257u; u32I++)
    bf919__submit_unique_delta("dev_p919", &u32Seq);
  CHECK(DM_FALSE == pstConn->bReadPaused);
  bf919__submit_unique_delta("dev_p919", &u32Seq);
  CHECK(DM_TRUE == pstConn->bReadPaused);
  for (u32I = 0u; u32I < 400u; u32I++)
    bf919__submit_unique_delta("dev_p919", &u32Seq);
  CHECK(0u == pstPeer->u64OverflowDropCnt);
  CHECK(DM_FALSE == pstPeer->bDeltaOverflowed);
  bf919__barrier_release(&stBar);
  bf919__pump_drain(30000u, pstPeer, pstConn, &stCli, 0u);
  CHECK(DM_FALSE == pstConn->bReadPaused);
  CHECK(0u == pstPeer->u64OverflowDropCnt);

  /* Case 2: Digest BP at 256 (1 in-flight + 255 queued = 256 not paused; +1 -> 256 paused),
   *         >512 absorbed, >2048 overflow (1 in-flight + 2048 queued + 8 drops = 2057) -> resync */
  stCli.u32OplogReqCnt = 0u;
  pstPeer->u64LastOverflowResyncMonoMs = 0u;
  CHECK(0 == bf919__barrier_arm(&stBar));
  for (u32I = 0u; u32I < 256u; u32I++)
    sync__tr_submit_digest_rx("dev_p919", pcValidDigest, (uint32)strlen(pcValidDigest));
  CHECK(DM_FALSE == pstConn->bReadPaused);
  sync__tr_submit_digest_rx("dev_p919", pcValidDigest, (uint32)strlen(pcValidDigest));
  CHECK(DM_TRUE == pstConn->bReadPaused);
  for (u32I = 0u; u32I < 400u; u32I++)
    sync__tr_submit_digest_rx("dev_p919", pcValidDigest, (uint32)strlen(pcValidDigest));
  CHECK(0u == pstPeer->u64OverflowDropCnt);
  CHECK(DM_FALSE == pstPeer->bDeltaOverflowed);
  for (u32I = 0u; u32I < 1400u; u32I++)
    sync__tr_submit_digest_rx("dev_p919", pcValidDigest, (uint32)strlen(pcValidDigest));
  CHECK(DM_TRUE == pstPeer->bDeltaOverflowed);
  CHECK(8u == pstPeer->u64OverflowDropCnt);
  CHECK(DM_TRUE == pstConn->bReadPaused);
  bf919__barrier_release(&stBar);
  bf919__pump_drain(30000u, pstPeer, pstConn, &stCli, 1u);
  CHECK(DM_FALSE == pstConn->bReadPaused);
  CHECK(DM_FALSE == pstPeer->bDeltaOverflowed);
  CHECK(pstPeer->u64LastOverflowResyncMonoMs > 0u);
  CHECK(stCli.u32OplogReqCnt >= 1u);

  /* Case 3: Delta overflow >2048 (2 in-flight + 2048 queued + 8 drops = 2058) -> resync on drain */
  stCli.u32OplogReqCnt = 0u;
  pstPeer->u64LastOverflowResyncMonoMs = 0u;
  pstPeer->u64OverflowDropCnt = 0u;
  CHECK(0 == bf919__barrier_arm(&stBar));
  for (u32I = 0u; u32I < 2058u; u32I++)
    bf919__submit_unique_delta("dev_p919", &u32Seq);
  CHECK(DM_TRUE == pstPeer->bDeltaOverflowed);
  CHECK(8u == pstPeer->u64OverflowDropCnt);
  CHECK(DM_TRUE == pstConn->bReadPaused);
  bf919__barrier_release(&stBar);
  bf919__pump_drain(30000u, pstPeer, pstConn, &stCli, 1u);
  CHECK(DM_FALSE == pstConn->bReadPaused);
  CHECK(DM_FALSE == pstPeer->bDeltaOverflowed);
  CHECK(pstPeer->u64LastOverflowResyncMonoMs > 0u);
  CHECK(stCli.u32OplogReqCnt >= 1u);

  dm_close((dm_handle_st *)&stCli.stTcp, bf919__cli_on_closed);
  u64End = (uint64)bf_now_mono_ms() + 1500u;
  while ((DM_FALSE == stCli.bClosed) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  bf_svc_sync_transport_stop();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  for (u32I = 0u; u32I < 32u; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  dm_mutex_destroy(&stBar.stLock);
  printf("[PASS] test_bf919_sync_rx_reconcile (V-T4-BE-14)\n");
  return 0;
}

int main(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  size_t uLeak = 0u;
  int iRc = 0;

  dm_mem_tag_init();
  dm_set_loop_thread();
  if (DM_OK != bf_test_db_fixture_make_dir("bf919_sync", acDir, sizeof(acDir)))
  {
    (void)fprintf(stderr, "[FAIL] bf_test_db_fixture_make_dir\n");
    return 1;
  }
  iRc = run_bf919_suite(acDir);
  (void)dm_fs_rm_rf(acDir);
  (void)dm_loop_close(dm_default_loop());
  if (0 != iRc)
    return iRc;
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    (void)fprintf(stderr, "[FAIL] memory leaked: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[PASS] test_bf919_sync_rx_reconcile (0B leak)\n");
  return 0;
}
