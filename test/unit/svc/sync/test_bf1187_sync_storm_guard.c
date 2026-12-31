/**
 ******************************************************************************
 * @file    test_bf1187_sync_storm_guard.c
 * @brief   P0 BF-1187 M3 sync storm regression tests:
 *          1. Cursor math boundaries (0 / negative / >30d / small positive / recent)
 *             and HELLO reconnect sends persisted since_ms > 0 (and 0 for brand-new peer);
 *          2. Truncated digest miss with existing cursor sends since_ms > 0 (NOT 0),
 *             and Primary paged catchup respects since_ms > 0 (vs 0 full bootstrap);
 *          3. Replaying already-tombstoned UIDs skips pfDelete/orphan disarm while
 *             genuine first-time delete and zombie-row cleanup still run;
 *          4. Zero DM SLUB memory leak.
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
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
#include <dm/json.h>
#include <dm/log.h>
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

typedef struct bf1187_db_wrap
{
  int iPending;
  int iRc;
  dm_db_job_fn pfInner;
  void *pvArg;
} bf1187_db_wrap_st;

static int bf1187__wrap_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf1187_db_wrap_st *pstW = (bf1187_db_wrap_st *)pvUser;
  return pstW->pfInner(pstDb, pstW->pvArg);
}

static void bf1187__wrap_done(dm_in int iRc, dm_io void *pvUser)
{
  bf1187_db_wrap_st *pstW = (bf1187_db_wrap_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

static int bf1187__run_db(dm_in dm_db_job_fn pfJob, dm_io void *pvArg)
{
  bf1187_db_wrap_st stW = {1, DM_OK, pfJob, pvArg};
  uint64 u64End = (uint64)bf_now_mono_ms() + 5000u;

  if (DM_OK != dm_db_submit(bf1187__wrap_job, bf1187__wrap_done, &stW))
  {
    return DM_FAILD;
  }
  while ((0 != stW.iPending) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    if (0 != stW.iPending)
    {
      dm_sleep(1u);
    }
  }
  return (0 == stW.iPending) ? stW.iRc : DM_TIMEOUT;
}

static void bf1187__drain_loop(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(1u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

typedef struct bf1187_cursor_seed
{
  const char *pcPeer;
  int64 i64ReconcileMs;
  int64 i64NowMs;
} bf1187_cursor_seed_st;

static int bf1187__job_seed_cursor(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  const bf1187_cursor_seed_st *pstS = (const bf1187_cursor_seed_st *)pvUser;
  return sync__cursor_upsert_db(pstDb, pstS->pcPeer, 42u, pstS->i64ReconcileMs, pstS->i64NowMs);
}

/* =========================== TC-1: Reconnect cursor =========================== */

typedef struct bf1187_hello_cli
{
  uint8 au8SrvPriv[DM_CRYPTO_ED25519_PRIV_LEN];
  uint8 au8SrvPub[DM_CRYPTO_ED25519_PUB_LEN];
  uint8 au8CliPriv[DM_CRYPTO_ED25519_PRIV_LEN];
  uint8 au8CliPub[DM_CRYPTO_ED25519_PUB_LEN];
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  char acScratch[4096];
  uint8 au8Rx[16384];
  size_t uRxLen;
  uint32 u32OplogCnt;
  int64 i64LastSinceMs;
  bool_t bClosed;
} bf1187_hello_cli_st;

static int bf1187__srv_build_hello(dm_in const char *pcNonce, dm_out bf_sync_hello_info_st *pstOut,
                                   dm_io void *pvUser)
{
  bf1187_hello_cli_st *pstC = (bf1187_hello_cli_st *)pvUser;
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
  char acMsg[128];
  int iML = 0;

  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acDeviceID, sizeof(pstOut->acDeviceID), "dev_fol_1187");
  bf_str_copy(pstOut->acName, sizeof(pstOut->acName), "Fol1187");
  bf_str_copy(pstOut->acOs, sizeof(pstOut->acOs), "macos");
  bf_str_copy(pstOut->acFormFactor, sizeof(pstOut->acFormFactor), "desktop");
  bf_str_copy(pstOut->acRole, sizeof(pstOut->acRole), "follower");
  pstOut->u32RoleTier = 20u;
  pstOut->u64ClusterEpoch = 5u;
  bf_str_copy(pstOut->acPrimaryDeviceID, sizeof(pstOut->acPrimaryDeviceID), "dev_pri_1187");
  bf_str_copy(pstOut->acNonce, sizeof(pstOut->acNonce), (NULL != pcNonce) ? pcNonce : "");
  (void)dm_hex_encode(pstC->au8SrvPub, sizeof(pstC->au8SrvPub), pstOut->acEd25519PubHex,
                      sizeof(pstOut->acEd25519PubHex), 0u);
  iML = snprintf(acMsg, sizeof(acMsg), "%s:%s", pstOut->acDeviceID, pstOut->acNonce);
  (void)dm_crypto_ed25519_sign(pstC->au8SrvPriv, (const uint8 *)acMsg, (size_t)iML, au8Sig);
  (void)dm_hex_encode(au8Sig, sizeof(au8Sig), pstOut->acSigHex, sizeof(pstOut->acSigHex), 0u);
  return DM_OK;
}

static int bf1187__srv_verify_peer(dm_in const bf_sync_hello_info_st *pstPeer,
                                   dm_in const char *pcRemoteIp, dm_in uint16 u16SyncPort,
                                   dm_io void *pvUser)
{
  (void)pstPeer;
  (void)pcRemoteIp;
  (void)u16SyncPort;
  (void)pvUser;
  return DM_OK;
}

static void bf1187__cli_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  bf1187_hello_cli_st *pstC = (bf1187_hello_cli_st *)pstH->data;
  (void)uSug;
  pstB->base = pstC->acScratch;
  pstB->len = sizeof(pstC->acScratch);
}

static void bf1187__cli_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                             dm_in const dm_buf_st *pstB)
{
  bf1187_hello_cli_st *pstC = (bf1187_hello_cli_st *)pstS->data;
  if ((NULL == pstC) || (nRead <= 0))
  {
    return;
  }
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
    {
      break;
    }
    uFLen = (size_t)stH.u8Hlen * 4u + (size_t)stH.u32Len;
    if (pstC->uRxLen < (1u + uFLen))
    {
      break;
    }
    if ((BF_CHAN_ID_SYNC == pstC->au8Rx[0]) && (BF_SYNC_OP_OPLOG_REQ == stH.u.stNotify.u16TopicID))
    {
      const char *pcPay = (const char *)(pstC->au8Rx + 1u + (size_t)stH.u8Hlen * 4u);
      int iErr = DM_OK;
      dm_json_doc_t *pstDoc = dm_json_read(pcPay, (size_t)stH.u32Len, 4096u, &iErr);
      if (NULL != pstDoc)
      {
        pstC->i64LastSinceMs = dm_json_int(dm_json_doc_root(pstDoc), "/since_ms", -1);
        dm_json_doc_free(pstDoc);
      }
      pstC->u32OplogCnt++;
    }
    memmove(pstC->au8Rx, pstC->au8Rx + 1u + uFLen, pstC->uRxLen - (1u + uFLen));
    pstC->uRxLen -= (1u + uFLen);
  }
}

static void bf1187__cli_on_connect(dm_io dm_connect_st *pstReq, dm_in int iStatus)
{
  bf1187_hello_cli_st *pstC = (bf1187_hello_cli_st *)pstReq->data;
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
  char acPub[DM_CRYPTO_ED25519_PUB_LEN * 2u + 1u];
  char acSig[DM_CRYPTO_ED25519_SIG_LEN * 2u + 1u];
  char acHello[512];
  const char *pcMsg = "dev_pri_1187:nonce-1187";
  int iN = 0;

  if ((NULL == pstC) || (iStatus < 0))
  {
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, bf1187__cli_alloc, bf1187__cli_read);
  (void)dm_hex_encode(pstC->au8CliPub, sizeof(pstC->au8CliPub), acPub, sizeof(acPub), 0u);
  (void)dm_crypto_ed25519_sign(pstC->au8CliPriv, (const uint8 *)pcMsg, strlen(pcMsg), au8Sig);
  (void)dm_hex_encode(au8Sig, sizeof(au8Sig), acSig, sizeof(acSig), 0u);
  iN = snprintf(acHello, sizeof(acHello),
                "{\"proto_ver\":3,\"device_id\":\"dev_pri_1187\",\"name\":\"Pri1187\","
                "\"os\":\"macos\",\"device_form_factor\":\"desktop\",\"role\":\"primary\","
                "\"role_tier\":30,\"cluster_epoch\":5,\"primary_device_id\":\"dev_pri_1187\","
                "\"ed25519_pub\":\"%s\",\"nonce\":\"nonce-1187\",\"sig_hex\":\"%s\","
                "\"sync_port\":0}",
                acPub, acSig);
  (void)sync__tr_send_stream_framed(&pstC->stTcp, BF_CHAN_ID_CTRL, BF_SYNC_OP_HELLO, 1u, acHello,
                                    (uint32)iN);
}

static void bf1187__cli_on_closed(dm_io dm_handle_st *pstH)
{
  bf1187_hello_cli_st *pstC = (bf1187_hello_cli_st *)pstH->data;
  if (NULL != pstC)
  {
    pstC->bClosed = DM_TRUE;
  }
}

static int bf1187__run_hello_once(dm_in uint16 u16Port, dm_io bf1187_hello_cli_st *pstCli)
{
  struct sockaddr_in stAddr;
  uint64 u64End = 0u;

  pstCli->uRxLen = 0u;
  pstCli->u32OplogCnt = 0u;
  pstCli->i64LastSinceMs = -1;
  pstCli->bClosed = DM_FALSE;
  CHECK(0 == dm_tcp_init(dm_default_loop(), &pstCli->stTcp));
  pstCli->stTcp.data = pstCli;
  pstCli->stConn.data = pstCli;
  CHECK(0 == dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr));
  CHECK(0 == dm_tcp_connect(&pstCli->stConn, &pstCli->stTcp, (const struct sockaddr *)&stAddr,
                            bf1187__cli_on_connect));
  u64End = (uint64)bf_now_mono_ms() + 3000u;
  while ((0u == pstCli->u32OplogCnt) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(1u);
  }
  dm_close((dm_handle_st *)&pstCli->stTcp, bf1187__cli_on_closed);
  u64End = (uint64)bf_now_mono_ms() + 1500u;
  while ((DM_FALSE == pstCli->bClosed) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(1u);
  }
  bf1187__drain_loop(30u);
  return 0;
}

static int tc_01_cursor_bounds_and_hello_reconnect(dm_in const char *pcDir)
{
  char acDb[512];
  bf_svc_sync_opt_st stOpt;
  bf_svc_sync_transport_hooks_st stHooks;
  bf1187_hello_cli_st stCli;
  int64 i64Now = bf_now_utc_ms();
  int64 i64SeedCursor = i64Now - 60000LL;
  uint16 u16Port = 0u;

  /* Negative & boundary checks for sync__cursor_since_ms */
  CHECK(0 == sync__cursor_since_ms(0, i64Now));
  CHECK(0 == sync__cursor_since_ms(-100, i64Now));
  CHECK(0 == sync__cursor_since_ms(i64Now - BF_SYNC_TOMBSTONE_KEEP_MS - 1000LL, i64Now));
  CHECK(1 == sync__cursor_since_ms(5000LL, 10000LL));
  CHECK((i64SeedCursor - BF_SYNC_CURSOR_SKEW_MS) == sync__cursor_since_ms(i64SeedCursor, i64Now));

  (void)snprintf(acDb, sizeof(acDb), "%s/tc01_hello.db", pcDir);
  memset(&stCli, 0, sizeof(stCli));
  CHECK(DM_OK == dm_crypto_ed25519_keygen(stCli.au8SrvPriv, stCli.au8SrvPub));
  CHECK(DM_OK == dm_crypto_ed25519_keygen(stCli.au8CliPriv, stCli.au8CliPub));

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = "dev_fol_1187";
  stOpt.u32DebounceMs = 50u;
  CHECK(DM_OK == bf_svc_sync_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  bf_svc_sync_set_epoch(5u, DM_FALSE);
  bf_svc_sync_set_primary("dev_pri_1187");
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfBuildHello = bf1187__srv_build_hello;
  stHooks.pfVerifyPeer = bf1187__srv_verify_peer;
  stHooks.pvUser = &stCli;
  CHECK(DM_OK == bf_svc_sync_transport_start(0u, &stHooks));
  u16Port = bf_svc_sync_transport_port();
  CHECK(u16Port > 0u);

  /* Negative: brand-new peer with cursor 0 MUST send since_ms == 0 */
  CHECK(0 == bf1187__run_hello_once(u16Port, &stCli));
  CHECK(1u == stCli.u32OplogCnt);
  CHECK(0 == stCli.i64LastSinceMs);

  /* Positive: persisted sync_peer_cursor.last_reconcile_ms > 0 MUST send since_ms > 0 */
  {
    bf1187_cursor_seed_st stSeed = {"dev_pri_1187", i64SeedCursor, i64Now};
    CHECK(DM_OK == bf1187__run_db(bf1187__job_seed_cursor, &stSeed));
  }
  CHECK(0 == bf1187__run_hello_once(u16Port, &stCli));
  CHECK(1u == stCli.u32OplogCnt);
  CHECK(stCli.i64LastSinceMs > 0);
  CHECK((i64SeedCursor - BF_SYNC_CURSOR_SKEW_MS) == stCli.i64LastSinceMs);

  bf_svc_sync_transport_stop();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  bf1187__drain_loop(30u);
  printf("[PASS] TC-01 cursor bounds & HELLO reconnect since_ms>0 (brand-new=0)\n");
  return 0;
}

/* ==================== TC-2: Truncated digest miss + Primary paged since_ms ==================== */

typedef struct bf1187_tx_cap
{
  uint32 u32OplogCnt;
  int64 i64LastSinceMs;
  uint32 u32DeltaFrames;
  uint32 u32PutItems;
} bf1187_tx_cap_st;

static int bf1187__peer_tx_cap(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                               dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  bf1187_tx_cap_st *pstCap = (bf1187_tx_cap_st *)pvUser;
  dm_frame_head_st stH;
  const char *pcPay = NULL;

  (void)pcPeerID;
  (void)u8ChanID;
  if ((NULL == pstCap) || (NULL == pu8Frame) || (u32Len < DM_FRAME_HEAD))
  {
    return DM_OK;
  }
  memset(&stH, 0, sizeof(stH));
  if (0 != dm_frame_get(pu8Frame, &stH))
  {
    return DM_OK;
  }
  pcPay = (const char *)(pu8Frame + ((size_t)stH.u8Hlen * 4u));
  if (BF_SYNC_OP_OPLOG_REQ == stH.u.stNotify.u16TopicID)
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstDoc = dm_json_read(pcPay, (size_t)stH.u32Len, 4096u, &iErr);
    if (NULL != pstDoc)
    {
      pstCap->i64LastSinceMs = dm_json_int(dm_json_doc_root(pstDoc), "/since_ms", -1);
      dm_json_doc_free(pstDoc);
    }
    pstCap->u32OplogCnt++;
  }
  else if (BF_SYNC_OP_DELTA == stH.u.stNotify.u16TopicID)
  {
    const char *pcScan = pcPay;
    const char *pcEnd = pcPay + stH.u32Len;
    pstCap->u32DeltaFrames++;
    while (pcScan < pcEnd)
    {
      const char *pcHit = strstr(pcScan, "\"op\":\"put\"");
      if ((NULL == pcHit) || (pcHit >= pcEnd))
      {
        break;
      }
      pstCap->u32PutItems++;
      pcScan = pcHit + 10;
    }
  }
  return DM_OK;
}

typedef struct bf1187_paged_ctx
{
  int64 i64OldMs;
  int64 i64RecentMs;
  int64 i64FirstAfterMs;
  uint32 u32ListCalls;
} bf1187_paged_ctx_st;

static int bf1187__paged_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                dm_io void *pvCtx)
{
  (void)pstDb;
  (void)pvCtx;
  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acEntityType, sizeof(pstOut->acEntityType), "msg");
  bf_str_copy(pstOut->acSha256Hex, sizeof(pstOut->acSha256Hex),
              "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
  pstOut->u32LiveCount = 2u;
  pstOut->bTruncated = DM_TRUE;
  pstOut->pcLiveUidsJson = sync__dup_str("[]");
  return (NULL != pstOut->pcLiveUidsJson) ? DM_OK : DM_ALLOC;
}

static int bf1187__paged_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                dm_out char **ppcOut, dm_io void *pvCtx)
{
  char acBuf[128];
  (void)pstDb;
  (void)pvCtx;
  (void)snprintf(acBuf, sizeof(acBuf), "{\"msg_uid\":\"%s\",\"body_text\":\"hi\"}", pcUid);
  *ppcOut = sync__dup_str(acBuf);
  return (NULL != *ppcOut) ? DM_OK : DM_ALLOC;
}

static int bf1187__paged_list_db(dm_in dm_db_st *pstDb, dm_in int64 i64AfterMs,
                                 dm_in const char *pcAfterUid, dm_in uint32 u32Limit,
                                 dm_out char **ppcUidsJsonOut, dm_out uint32 *pu32CountOut,
                                 dm_out int64 *pi64NextMsOut, dm_out char *pcNextUidOut,
                                 dm_in size_t uNextUidCap, dm_out bool_t *pbHasMoreOut,
                                 dm_io void *pvCtx)
{
  bf1187_paged_ctx_st *pstC = (bf1187_paged_ctx_st *)pvCtx;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 1024u;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  (void)pstDb;
  (void)pcAfterUid;
  (void)u32Limit;
  if (0u == pstC->u32ListCalls)
  {
    pstC->i64FirstAfterMs = i64AfterMs;
  }
  pstC->u32ListCalls++;
  *pbHasMoreOut = DM_FALSE;
  pcNextUidOut[0] = '\0';
  *pi64NextMsOut = 0;

  pcBuf = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pcBuf)
  {
    return DM_ALLOC;
  }
  pcBuf[0] = '\0';
  (void)sync__buf_append(&pcBuf, &uLen, &uCap, "[", 1u);
  if (i64AfterMs < pstC->i64OldMs)
  {
    for (u32I = 0u; u32I < 10u; u32I++)
    {
      char acU[32];
      (void)snprintf(acU, sizeof(acU), "msg_old_%02u", (unsigned)u32I);
      if (u32Cnt > 0u)
      {
        (void)sync__buf_append(&pcBuf, &uLen, &uCap, ",", 1u);
      }
      (void)sync__append_json_escaped(&pcBuf, &uLen, &uCap, acU);
      *pi64NextMsOut = pstC->i64OldMs;
      bf_str_copy(pcNextUidOut, uNextUidCap, acU);
      u32Cnt++;
    }
  }
  if (i64AfterMs < pstC->i64RecentMs)
  {
    for (u32I = 0u; u32I < 2u; u32I++)
    {
      char acU[32];
      (void)snprintf(acU, sizeof(acU), "msg_new_%02u", (unsigned)u32I);
      if (u32Cnt > 0u)
      {
        (void)sync__buf_append(&pcBuf, &uLen, &uCap, ",", 1u);
      }
      (void)sync__append_json_escaped(&pcBuf, &uLen, &uCap, acU);
      *pi64NextMsOut = pstC->i64RecentMs;
      bf_str_copy(pcNextUidOut, uNextUidCap, acU);
      u32Cnt++;
    }
  }
  (void)sync__buf_append(&pcBuf, &uLen, &uCap, "]", 1u);
  *ppcUidsJsonOut = pcBuf;
  *pu32CountOut = u32Cnt;
  return DM_OK;
}

static int tc_02_truncated_digest_and_primary_paged_since(dm_in const char *pcDir)
{
  char acDb[512];
  bf_svc_sync_opt_st stOpt;
  bf_svc_sync_transport_hooks_st stHooks;
  bf_sync_entity_reg_st stReg;
  bf1187_tx_cap_st stCap;
  bf1187_paged_ctx_st stPg;
  int64 i64Now = bf_now_utc_ms();
  int64 i64Cursor = i64Now - 60000LL;
  uint64 u64End = 0u;
  const char *pcTruncDigest =
      "{\"type\":\"digest\",\"epoch\":5,\"entity_type\":\"msg\","
      "\"sha256_hex\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\","
      "\"live_count\":75084,\"truncated\":true,\"live_uids\":[]}";

  (void)snprintf(acDb, sizeof(acDb), "%s/tc02_digest.db", pcDir);
  memset(&stCap, 0, sizeof(stCap));
  memset(&stPg, 0, sizeof(stPg));
  stPg.i64OldMs = i64Now - (10LL * 24LL * 3600LL * 1000LL);
  stPg.i64RecentMs = i64Now - 10000LL;

  /* Part A: Follower receives truncated digest miss with persisted cursor -> sends since_ms > 0 */
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = "dev_fol_tc02";
  stOpt.u32DebounceMs = 50u;
  CHECK(DM_OK == bf_svc_sync_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  bf_svc_sync_set_epoch(5u, DM_FALSE);
  bf_svc_sync_set_primary("dev_pri_tc02");
  memset(&stReg, 0, sizeof(stReg));
  stReg.pcEntityType = "msg";
  stReg.u32SchemaVer = 1u;
  stReg.pfSerialize = bf1187__paged_ser_db;
  stReg.pfDigest = bf1187__paged_dig_db;
  stReg.pfListPage = bf1187__paged_list_db;
  stReg.pvCtx = &stPg;
  CHECK(DM_OK == sync_register_entity(&stReg));

  memset(&stHooks, 0, sizeof(stHooks));
  CHECK(DM_OK == bf_svc_sync_transport_start(0u, &stHooks));
  CHECK(DM_OK == sync_peer_register("dev_pri_tc02", NULL, DM_TRUE, bf1187__peer_tx_cap, &stCap));
  sync_peer_set_authed("dev_pri_tc02", DM_TRUE);
  {
    bf1187_cursor_seed_st stSeed = {"dev_pri_tc02", i64Cursor, i64Now};
    CHECK(DM_OK == bf1187__run_db(bf1187__job_seed_cursor, &stSeed));
  }

  stCap.i64LastSinceMs = -1;
  sync__tr_submit_digest_rx("dev_pri_tc02", pcTruncDigest, (uint32)strlen(pcTruncDigest));
  u64End = (uint64)bf_now_mono_ms() + 3000u;
  while ((0u == stCap.u32OplogCnt) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(1u);
  }
  CHECK(1u == stCap.u32OplogCnt);
  CHECK(stCap.i64LastSinceMs > 0);
  CHECK((i64Cursor - BF_SYNC_CURSOR_SKEW_MS) == stCap.i64LastSinceMs);

  /* Part B: Primary paged catchup honors since_ms > 0 (sends ONLY 2 recent rows, NOT 10 old) */
  bf_svc_sync_set_epoch(5u, DM_TRUE);
  bf_svc_sync_set_primary("dev_fol_tc02");
  memset(&stCap, 0, sizeof(stCap));
  stPg.u32ListCalls = 0u;
  stPg.i64FirstAfterMs = -1;
  {
    char acReq[160];
    int64 i64ReqSince = i64Now - 180000LL;
    int iN = snprintf(acReq, sizeof(acReq), "{\"since_ms\":%lld,\"need_snapshot\":true}",
                      (long long)i64ReqSince);
    CHECK(iN > 0);
    sync__tr_submit_oplog_req("dev_pri_tc02", acReq, (uint32)iN);
    u64End = (uint64)bf_now_mono_ms() + 3000u;
    while ((0u == stCap.u32DeltaFrames) && ((uint64)bf_now_mono_ms() < u64End))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      dm_sleep(1u);
    }
    CHECK(1u == stPg.u32ListCalls);
    CHECK(i64ReqSince == stPg.i64FirstAfterMs);
    CHECK(2u == stCap.u32PutItems);
  }

  /* Negative Part C: Primary paged catchup with since_ms == 0 still sends all 12 rows */
  memset(&stCap, 0, sizeof(stCap));
  stPg.u32ListCalls = 0u;
  stPg.i64FirstAfterMs = -1;
  {
    static const char s_acFullReq[] = "{\"since_ms\":0,\"need_snapshot\":true}";
    sync__tr_submit_oplog_req("dev_pri_tc02", s_acFullReq, (uint32)(sizeof(s_acFullReq) - 1u));
    u64End = (uint64)bf_now_mono_ms() + 3000u;
    while ((0u == stCap.u32DeltaFrames) && ((uint64)bf_now_mono_ms() < u64End))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      dm_sleep(1u);
    }
    CHECK(1u == stPg.u32ListCalls);
    CHECK(0 == stPg.i64FirstAfterMs);
    CHECK(12u == stCap.u32PutItems);
  }

  bf_svc_sync_transport_stop();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  bf1187__drain_loop(30u);
  printf("[PASS] TC-02 truncated digest miss uses cursor & Primary paged respects since_ms\n");
  return 0;
}

/* ==================== TC-3: Idempotent tombstone replay guard ==================== */

typedef struct bf1187_del_spy
{
  bool_t bRowPresent;
  uint32 u32DelCalls;
} bf1187_del_spy_st;

static int bf1187__spy_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_out char **ppcOut,
                              dm_io void *pvCtx)
{
  bf1187_del_spy_st *pstSpy = (bf1187_del_spy_st *)pvCtx;
  (void)pstDb;
  (void)pcUid;
  if (DM_FALSE == pstSpy->bRowPresent)
  {
    return DM_NOT_FOUND;
  }
  *ppcOut = sync__dup_str("{\"sched_uid\":\"sched_spy_1\"}");
  return (NULL != *ppcOut) ? DM_OK : DM_ALLOC;
}

static int bf1187__spy_del_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_io void *pvCtx)
{
  bf1187_del_spy_st *pstSpy = (bf1187_del_spy_st *)pvCtx;
  (void)pstDb;
  (void)pcUid;
  pstSpy->u32DelCalls++;
  pstSpy->bRowPresent = DM_FALSE;
  return DM_OK;
}

typedef struct bf1187_apply_arg
{
  const char *pcDelta;
  uint32 u32Changed;
} bf1187_apply_arg_st;

static int bf1187__job_apply_delta(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf1187_apply_arg_st *pstA = (bf1187_apply_arg_st *)pvUser;
  int iRc = sync_apply_delta_frame(pstDb, "dev_pri_tc03", pstA->pcDelta, strlen(pstA->pcDelta));
  if (DM_OK == iRc)
  {
    pstA->u32Changed = g_stSync.u32LastDeltaChanged;
  }
  return iRc;
}

static int bf1187__job_check_tomb(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bool_t *pbExists = (bool_t *)pvUser;
  return sync__tombstone_exists_db(pstDb, "task_schedule", "sched_spy_1", pbExists);
}

static int bf1187__job_seed_real_sched(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  (void)pvUser;
  return dm_db_exec(
      pstDb,
      "INSERT INTO chat_proj (id, proj_uid, name, stage, description, stages_json, created_ms, "
      "updated_ms) VALUES (1, 'proj_1187', 'P1187', 'S4', '', '[]', 1000, 1000);"
      "INSERT INTO task_schedule (id, sched_uid, proj_id, bot_id, expr, prompt, enabled, "
      "last_run_ms, next_run_ms, created_ms, updated_ms, timezone, last_status, last_error, "
      "run_count, skip_count) VALUES (1, 'sched_live_1', 1, 0, '0 * * * *', 'hi', 1, 0, 0, "
      "1000, 1000, '', '', '', 0, 0);");
}

static int bf1187__job_count_sched(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  int64 *pi64Cnt = (int64 *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, "SELECT COUNT(*) FROM task_schedule;", &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    *pi64Cnt = dm_db_col_int64(pstS, 0);
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static int tc_03_tombstone_replay_no_orphan_disarm(dm_in const char *pcDir)
{
  char acDb[512];
  bf_svc_sync_opt_st stOpt;
  bf_sync_entity_reg_st stReg;
  bf1187_del_spy_st stSpy;
  bf1187_apply_arg_st stArg;
  bool_t bTomb = DM_FALSE;
  uint32 u32I = 0u;
  static const char s_acSpyDel[] =
      "{\"type\":\"delta\",\"epoch\":5,\"seq\":10,\"items\":["
      "{\"entity_type\":\"task_schedule\",\"uid\":\"sched_spy_1\",\"op\":\"del\","
      "\"deleted_ms\":1798694208129}]}";

  /* Part A: Spy entity verifies exact pfDelete call count on first-delete / 5x replay / zombie */
  (void)snprintf(acDb, sizeof(acDb), "%s/tc03_spy.db", pcDir);
  memset(&stSpy, 0, sizeof(stSpy));
  stSpy.bRowPresent = DM_TRUE;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = "dev_fol_tc03";
  stOpt.u32DebounceMs = 50u;
  CHECK(DM_OK == bf_svc_sync_init(&stOpt));
  dm_set_init_phase(DM_FALSE);
  bf_svc_sync_set_epoch(5u, DM_FALSE);

  memset(&stReg, 0, sizeof(stReg));
  stReg.pcEntityType = "task_schedule";
  stReg.u32SchemaVer = 1u;
  stReg.pfSerialize = bf1187__spy_ser_db;
  stReg.pfDelete = bf1187__spy_del_db;
  stReg.pvCtx = &stSpy;
  CHECK(DM_OK == sync_register_entity(&stReg));

  /* Genuine first-time delete: MUST call pfDelete once, write tombstone, changed == 1 */
  stArg.pcDelta = s_acSpyDel;
  stArg.u32Changed = 0u;
  CHECK(DM_OK == bf1187__run_db(bf1187__job_apply_delta, &stArg));
  CHECK(1u == stSpy.u32DelCalls);
  CHECK(DM_FALSE == stSpy.bRowPresent);
  CHECK(1u == stArg.u32Changed);
  CHECK(DM_OK == bf1187__run_db(bf1187__job_check_tomb, &bTomb));
  CHECK(DM_TRUE == bTomb);

  /* Replay 5 times when bHadTomb == DM_TRUE & row absent: 0 extra pfDelete calls, changed == 0 */
  for (u32I = 0u; u32I < 5u; u32I++)
  {
    stArg.u32Changed = 99u;
    CHECK(DM_OK == bf1187__run_db(bf1187__job_apply_delta, &stArg));
    CHECK(1u == stSpy.u32DelCalls);
    CHECK(0u == stArg.u32Changed);
  }

  /* Defense-in-depth: if a zombie row still exists alongside tombstone, pfDelete MUST run */
  stSpy.bRowPresent = DM_TRUE;
  stArg.u32Changed = 0u;
  CHECK(DM_OK == bf1187__run_db(bf1187__job_apply_delta, &stArg));
  CHECK(2u == stSpy.u32DelCalls);
  CHECK(DM_FALSE == stSpy.bRowPresent);
  CHECK(1u == stArg.u32Changed);

  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
  bf1187__drain_loop(30u);

  /* Part B: Real bf_biz_task_sync task_schedule delete + orphan first-time + replay */
  (void)snprintf(acDb, sizeof(acDb), "%s/tc03_real.db", pcDir);
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  CHECK(DM_OK == bf_svc_sync_init(&stOpt));
  CHECK(DM_OK == bf_biz_workspace_init(NULL));
  CHECK(DM_OK == bf_biz_chat_init(NULL));
  CHECK(DM_OK == bf_biz_task_init(NULL));
  dm_set_init_phase(DM_FALSE);
  bf_svc_sync_set_epoch(5u, DM_FALSE);
  CHECK(DM_OK == bf1187__run_db(bf1187__job_seed_real_sched, NULL));

  {
    static const char s_acLiveDel[] =
        "{\"type\":\"delta\",\"epoch\":5,\"seq\":20,\"items\":["
        "{\"entity_type\":\"task_schedule\",\"uid\":\"sched_live_1\",\"op\":\"del\","
        "\"deleted_ms\":1798694208129}]}";
    static const char s_acOrphanDel[] =
        "{\"type\":\"delta\",\"epoch\":5,\"seq\":21,\"items\":["
        "{\"entity_type\":\"task_schedule\",\"uid\":\"sched_orphan_1\",\"op\":\"del\","
        "\"deleted_ms\":1798694208130}]}";
    int64 i64Cnt = -1;

    /* Live row delete */
    stArg.pcDelta = s_acLiveDel;
    stArg.u32Changed = 0u;
    CHECK(DM_OK == bf1187__run_db(bf1187__job_apply_delta, &stArg));
    CHECK(1u == stArg.u32Changed);
    CHECK(DM_OK == bf1187__run_db(bf1187__job_count_sched, &i64Cnt));
    CHECK(0 == i64Cnt);

    /* Replay live delete -> 0 changes */
    stArg.u32Changed = 99u;
    CHECK(DM_OK == bf1187__run_db(bf1187__job_apply_delta, &stArg));
    CHECK(0u == stArg.u32Changed);

    /* First-time orphan tombstone -> disarms once (changed=1), replay -> 0 changes */
    stArg.pcDelta = s_acOrphanDel;
    stArg.u32Changed = 0u;
    CHECK(DM_OK == bf1187__run_db(bf1187__job_apply_delta, &stArg));
    CHECK(1u == stArg.u32Changed);
    stArg.u32Changed = 99u;
    CHECK(DM_OK == bf1187__run_db(bf1187__job_apply_delta, &stArg));
    CHECK(0u == stArg.u32Changed);
  }

  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf1187__drain_loop(30u);
  dm_db_close();
  printf("[PASS] TC-03 tombstone replay guard (0 orphan disarm replays, live+zombie intact)\n");
  return 0;
}

int main(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  size_t uLeak = 0u;
  int iRc = 0;

  dm_mem_tag_init();
  dm_set_loop_thread();
  dm_log_set_console(0);
  if (DM_OK != bf_test_db_fixture_make_dir("bf1187_sync", acDir, sizeof(acDir)))
  {
    (void)fprintf(stderr, "[FAIL] bf_test_db_fixture_make_dir\n");
    return 1;
  }

  iRc = tc_01_cursor_bounds_and_hello_reconnect(acDir);
  if (0 == iRc)
  {
    iRc = tc_02_truncated_digest_and_primary_paged_since(acDir);
  }
  if (0 == iRc)
  {
    iRc = tc_03_tombstone_replay_no_orphan_disarm(acDir);
  }

  (void)dm_fs_rm_rf(acDir);
  (void)dm_loop_close(dm_default_loop());
  if (0 != iRc)
  {
    return iRc;
  }
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    (void)fprintf(stderr, "[FAIL] memory leaked: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[PASS] test_bf1187_sync_storm_guard (3/3, 0B leak)\n");
  return 0;
}
