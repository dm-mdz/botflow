/**
 ******************************************************************************
 * @file    test_bf836_account_isolation.c
 * @brief   BF-836 R1 Multi-Account Registry, v3.1.0 WAL-Truncate Migration,
 *          Crash Recovery, Cluster/Sync/Blob Isolation, Quiesce & Rollback
 *          (T-ISO-01 .. T-ISO-12).
 ******************************************************************************
 */

#include "biz/cluster/bf_biz_account_reg.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_common_util.h"
#include "svc/blob/bf_svc_blob.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

extern int gate_acct_vault_init(const char *pcRootDir);
extern void gate_acct_vault_fini(void);
extern int gate_acct_vault_unlock_kek(const uint8 au8Kek[32], uint16 u16Mode);
extern int gate_acct_vault_activate_or_provision(const char *pcAcct, const char *pcDirOpt);
extern int gate_acct_vault_get_active_group_ref(char *pcOut, size_t uCap);

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/sha256.h>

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

typedef struct iso_env
{
  int64 i64WallMs;
  uint64 u64MonoMs;
  uint32 u32MediaRxCnt;
  uint16 u16LastMediaSubOp;
  uint32 u32LastMediaLen;
  char acLastMediaPeer[64];
} iso_env_st;

static iso_env_st g_stEnv;

static uint64 iso__mono_ms(dm_io void *pvUser)
{
  (void)pvUser;
  return g_stEnv.u64MonoMs;
}

static int64 iso__wall_ms(dm_io void *pvUser)
{
  (void)pvUser;
  return g_stEnv.i64WallMs;
}

static void iso__hex_encode(const uint8 *pu8In, size_t uLen, char *pcOut)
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

static void iso__drain_loop(uint32 u32Rounds)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Rounds; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
}

static int iso__write_file(const char *pcPath, const void *pvData, size_t uLen)
{
  return dm_fs_write_atomic(pcPath, pvData, uLen, 0600);
}

static bool_t iso__file_exists(const char *pcPath)
{
  dm_fs_st stReq;
  int iRc = 0;
  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_fs_stat(NULL, &stReq, pcPath, NULL);
  dm_fs_req_cleanup(&stReq);
  return (0 == iRc) ? DM_TRUE : DM_FALSE;
}

static int iso__copy_file(const char *pcSrc, const char *pcDst)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  int iRc = dm_fs_read_file(pcSrc, 16u * 1024u * 1024u, &pcBuf, &uLen);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_fs_write_atomic(pcDst, pcBuf, uLen, 0600);
  dm_free(pcBuf);
  return iRc;
}

static int iso__stack_open(const char *pcAcctDir, const char *pcDevID)
{
  char acDb[512];
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_svc_blob_opt_st stBlobOpt;

  (void)dm_fs_mkdir_p(pcAcctDir, 0700);
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", pcAcctDir);

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  CHECK(DM_OK == bf_svc_push_init(NULL));

  memset(&stBlobOpt, 0, sizeof(stBlobOpt));
  stBlobOpt.pcDataDir = pcAcctDir;
  CHECK(DM_OK == bf_svc_blob_init(&stBlobOpt));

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
  stClOpt.pcLocalHarnessesJson = "[\"codex\"]";
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  stClOpt.pfNowMonoMs = iso__mono_ms;
  stClOpt.pfNowWallMs = iso__wall_ms;
  CHECK(DM_OK == bf_biz_cluster_init(&stClOpt));
  dm_set_init_phase(DM_FALSE);
  iso__drain_loop(10u);
  return 0;
}

static void iso__stack_close(void)
{
  iso__drain_loop(16u);
  bf_cluster_sync_transport_stop();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  bf_svc_blob_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  dm_db_close();
  iso__drain_loop(16u);
}

static int iso__enroll_login(const char *pcAcctName, const char *pcPassphrase)
{
  char acReq[256];
  bf_cluster_qr_st stQr;
  int iLen = 0;

  memset(&stQr, 0, sizeof(stQr));
  iLen = snprintf(acReq, sizeof(acReq),
                  "{\"action\":\"login\",\"account_name\":\"%s\",\"passphrase\":\"%s\"}",
                  pcAcctName, pcPassphrase);
  if ((iLen <= 0) || ((size_t)iLen >= sizeof(acReq)))
  {
    return DM_INVALID;
  }
  return bf_cluster_enroll_rpc(DM_FRAME_F_SENSITIVE, acReq, (size_t)iLen, &stQr);
}

static void iso__derive_group_tag(const char *pcAcctName, const char *pcPassphrase, char *pcTagOut,
                                  size_t uCap)
{
  dm_crypto_hkdf_opt_st stHkdf;
  uint8 au8Digest[DM_SHA256_DIGEST_SIZE];
  char acHashHex[DM_SHA256_HEX_SIZE];
  char acGroupRef[64];
  uint8 au8Tag[16];
  if (uCap <= 32u)
  {
    return;
  }
  memset(&stHkdf, 0, sizeof(stHkdf));
  stHkdf.pu8Ikm = (const uint8 *)pcPassphrase;
  stHkdf.uIkmLen = strlen(pcPassphrase);
  stHkdf.pu8Salt = (const uint8 *)pcAcctName;
  stHkdf.uSaltLen = strlen(pcAcctName);
  stHkdf.pu8Info = (const uint8 *)"botflow-qr-v1";
  stHkdf.uInfoLen = 13u;
  memset(au8Digest, 0, sizeof(au8Digest));
  if (DM_OK != dm_crypto_hkdf_sha256(&stHkdf, au8Digest, sizeof(au8Digest)))
  {
    return;
  }
  (void)dm_sha256_to_hex(au8Digest, acHashHex, sizeof(acHashHex));
  (void)snprintf(acGroupRef, sizeof(acGroupRef), "grp_%.24s", acHashHex);

  memset(&stHkdf, 0, sizeof(stHkdf));
  stHkdf.pu8Ikm = (const uint8 *)acGroupRef;
  stHkdf.uIkmLen = strlen(acGroupRef);
  stHkdf.pu8Salt = (const uint8 *)"bf_lan_v3";
  stHkdf.uSaltLen = 9u;
  stHkdf.pu8Info = (const uint8 *)"group_tag";
  stHkdf.uInfoLen = 9u;
  memset(au8Tag, 0, sizeof(au8Tag));
  if (DM_OK == dm_crypto_hkdf_sha256(&stHkdf, au8Tag, sizeof(au8Tag)))
  {
    iso__hex_encode(au8Tag, sizeof(au8Tag), pcTagOut);
  }
  dm_crypto_zero(au8Digest, sizeof(au8Digest));
  dm_crypto_zero(acHashHex, sizeof(acHashHex));
  dm_crypto_zero(acGroupRef, sizeof(acGroupRef));
  dm_crypto_zero(au8Tag, sizeof(au8Tag));
}

/* ========================================================================== */
/* Loopback TCP peer helper for real HELLO & AFAR_RELAY frame tests           */
/* ========================================================================== */

typedef struct iso_loop_peer
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  uint8 au8Priv[DM_CRYPTO_ED25519_PRIV_LEN];
  uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
  char acDevID[64];
  char acGroupTag[40];
  bool_t bSendAfarRelayAfterHello;
  bool_t bEofOrErr;
  bool_t bClosed;
  bool_t bGotHelloAck;
  char acScratch[4096];
} iso_loop_peer_st;

static void iso__peer_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  iso_loop_peer_st *pstP = (iso_loop_peer_st *)pstH->data;
  (void)uSug;
  pstB->base = pstP->acScratch;
  pstB->len = sizeof(pstP->acScratch);
}

static void iso__peer_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                           dm_in const dm_buf_st *pstB)
{
  iso_loop_peer_st *pstP = (iso_loop_peer_st *)pstS->data;
  (void)pstB;
  if (NULL == pstP)
  {
    return;
  }
  if (nRead < 0)
  {
    pstP->bEofOrErr = DM_TRUE;
    return;
  }
  if ((nRead > 0) && (DM_FALSE == pstP->bGotHelloAck))
  {
    pstP->bGotHelloAck = DM_TRUE;
  }
}

static void iso__peer_on_connect(dm_io dm_connect_st *pstReq, dm_in int iStatus)
{
  iso_loop_peer_st *pstP = (iso_loop_peer_st *)pstReq->data;
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
  char acPubHex[65];
  char acSigHex[129];
  char acMsg[128];
  char acHello[512];
  int iLen = 0;

  if ((NULL == pstP) || (iStatus < 0))
  {
    if (NULL != pstP)
    {
      pstP->bEofOrErr = DM_TRUE;
    }
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstP->stTcp, iso__peer_alloc, iso__peer_read);
  iso__hex_encode(pstP->au8Pub, sizeof(pstP->au8Pub), acPubHex);
  (void)snprintf(acMsg, sizeof(acMsg), "%s:nonce-iso-836", pstP->acDevID);
  (void)dm_crypto_ed25519_sign(pstP->au8Priv, (const uint8 *)acMsg, strlen(acMsg), au8Sig);
  iso__hex_encode(au8Sig, sizeof(au8Sig), acSigHex);
  iLen = snprintf(acHello, sizeof(acHello),
                  "{\"proto_ver\":3,\"device_id\":\"%s\",\"name\":\"%s\","
                  "\"os\":\"linux\",\"device_form_factor\":\"desktop\",\"role\":\"follower\","
                  "\"role_tier\":20,\"cluster_epoch\":1,\"primary_device_id\":\"dev_local\","
                  "\"group_tag\":\"%s\",\"ed25519_pub\":\"%s\","
                  "\"nonce\":\"nonce-iso-836\",\"sig_hex\":\"%s\",\"sync_port\":0}",
                  pstP->acDevID, pstP->acDevID, pstP->acGroupTag, acPubHex, acSigHex);
  (void)sync__tr_send_stream_framed(&pstP->stTcp, BF_CHAN_ID_CTRL, BF_SYNC_OP_HELLO, 1u, acHello,
                                    (uint32)iLen);
}

static void iso__peer_on_closed(dm_io dm_handle_st *pstH)
{
  iso_loop_peer_st *pstP = (iso_loop_peer_st *)pstH->data;
  if (NULL != pstP)
  {
    pstP->bClosed = DM_TRUE;
  }
}

static int iso__run_loop_peer(uint16 u16Port, const char *pcDevID, const char *pcGroupTag,
                              bool_t bSendAfarRelay, bool_t bExpectAuthed)
{
  iso_loop_peer_st stPeer;
  struct sockaddr_in stAddr;
  uint64 u64Deadline = 0u;
  bool_t bAuthed = DM_FALSE;

  memset(&stPeer, 0, sizeof(stPeer));
  bf_str_copy(stPeer.acDevID, sizeof(stPeer.acDevID), pcDevID);
  bf_str_copy(stPeer.acGroupTag, sizeof(stPeer.acGroupTag), pcGroupTag);
  stPeer.bSendAfarRelayAfterHello = bSendAfarRelay;
  CHECK(DM_OK == dm_crypto_ed25519_keygen(stPeer.au8Priv, stPeer.au8Pub));
  CHECK(0 == dm_tcp_init(dm_default_loop(), &stPeer.stTcp));
  stPeer.stTcp.data = &stPeer;
  stPeer.stConn.data = &stPeer;
  memset(&stAddr, 0, sizeof(stAddr));
  CHECK(0 == dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr));
  CHECK(0 == dm_tcp_connect(&stPeer.stConn, &stPeer.stTcp, (const struct sockaddr *)&stAddr,
                            iso__peer_on_connect));

  bool_t bSentRelay = DM_FALSE;
  u64Deadline = (uint64)bf_now_mono_ms() + 1500u;
  while ((uint64)bf_now_mono_ms() < u64Deadline)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    if (DM_TRUE == bExpectAuthed)
    {
      if (DM_TRUE == bf_svc_sync_is_direct_peer(pcDevID))
      {
        if ((DM_TRUE == bSendAfarRelay) && (DM_FALSE == bSentRelay))
        {
          const uint8 au8Payload[] = {'A', 'F', 'A', 'R', '_', 'P', 'K', 'T'};
          (void)sync__tr_send_stream_framed(&stPeer.stTcp, BF_CHAN_ID_BLOB_MEDIA,
                                            (uint16)BF_BLOB_SUB_AFAR_RELAY, 2u, au8Payload,
                                            (uint32)sizeof(au8Payload));
          bSentRelay = DM_TRUE;
        }
        if ((DM_FALSE == bSendAfarRelay) || (g_stEnv.u32MediaRxCnt > 0u))
        {
          bAuthed = DM_TRUE;
          break;
        }
      }
    }
    else if (DM_TRUE == stPeer.bEofOrErr)
    {
      break;
    }
    dm_sleep(5u);
  }
  if (DM_FALSE == bExpectAuthed)
  {
    bAuthed = bf_svc_sync_is_direct_peer(pcDevID);
  }

  dm_close((dm_handle_st *)&stPeer.stTcp, iso__peer_on_closed);
  u64Deadline = (uint64)bf_now_mono_ms() + 1000u;
  while ((DM_FALSE == stPeer.bClosed) && ((uint64)bf_now_mono_ms() < u64Deadline))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }

  CHECK(bAuthed == bExpectAuthed);
  return 0;
}

static void iso__on_media_rx(dm_in const char *pcSrcPeerID, dm_in uint8 u8ChanID,
                             dm_in uint16 u16SubOp, dm_in const uint8 *pu8Data, dm_in uint32 u32Len,
                             dm_io void *pvUser)
{
  (void)u8ChanID;
  (void)pu8Data;
  (void)pvUser;
  g_stEnv.u32MediaRxCnt++;
  g_stEnv.u16LastMediaSubOp = u16SubOp;
  g_stEnv.u32LastMediaLen = u32Len;
  bf_str_copy(g_stEnv.acLastMediaPeer, sizeof(g_stEnv.acLastMediaPeer),
              (NULL != pcSrcPeerID) ? pcSrcPeerID : "");
}

/* ========================================================================== */
/* T-ISO-01: v3.1.0 migration with dirty -wal, path rewrite & guest migration */
/* ========================================================================== */

static int t_iso_01_v310_migration_dirty_wal_and_guest(const char *pcBaseDir)
{
  char acSeedDir[512];
  char acRootDir[512];
  char acGuestDir[512];
  char acPath[512];
  char acPath2[512];
  char acSql[1024];
  bf_acct_boot_res_st stBoot;
  bf_acct_reg_snapshot_st stSnap;
  dm_stmt_st *pstStmt = NULL;
  const char *pcTxt = NULL;

  /* 1A: Seed a v3.1.0 flat DB with an authentic dirty -wal */
  (void)snprintf(acSeedDir, sizeof(acSeedDir), "%s/iso01_seed", pcBaseDir);
  (void)snprintf(acRootDir, sizeof(acRootDir), "%s/iso01_root", pcBaseDir);
  (void)dm_fs_mkdir_p(acSeedDir, 0700);
  (void)dm_fs_mkdir_p(acRootDir, 0700);

  (void)snprintf(acPath, sizeof(acPath), "%s/botflow.db", acSeedDir);
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acPath));
  CHECK(DM_OK == dm_db_exec(dm_db_init_handle(), "PRAGMA wal_autocheckpoint=0;"));
  CHECK(DM_OK == dm_db_exec(dm_db_init_handle(),
                            "CREATE TABLE dev_account_state ("
                            "  id INTEGER PRIMARY KEY, account_name TEXT, group_key_ref TEXT,"
                            "  avatar_json TEXT, enrolled INTEGER, enrolled_ms INTEGER,"
                            "  updated_ms INTEGER"
                            ");"
                            "CREATE TABLE dev_proj_workspace ("
                            "  id INTEGER PRIMARY KEY, local_work_dir TEXT"
                            ");"
                            "CREATE TABLE ws_bot_work_dir ("
                            "  id INTEGER PRIMARY KEY, local_work_dir TEXT"
                            ");"
                            "CREATE TABLE bot_extra_dir ("
                            "  id INTEGER PRIMARY KEY, dir_path TEXT"
                            ");"
                            "CREATE TABLE wal_marker (k TEXT PRIMARY KEY, v TEXT);"));
  CHECK(DM_OK ==
        dm_db_exec(dm_db_init_handle(),
                   "INSERT INTO dev_account_state VALUES "
                   "(1, 'alice@example.com', 'legacy-plaintext-key', '{}', 1, 1766600000000, "
                   "1766600000000);"));
  (void)snprintf(acSql, sizeof(acSql),
                 "INSERT INTO dev_proj_workspace VALUES (1, '%s/workspaces/proj1');"
                 "INSERT INTO dev_proj_workspace VALUES (2, 'D:/external/user_repo');"
                 "INSERT INTO ws_bot_work_dir VALUES (1, '%s/workspaces/bot1');"
                 "INSERT INTO bot_extra_dir VALUES (1, '%s/files/extra1');"
                 "INSERT INTO bot_extra_dir VALUES (2, '/opt/shared_repo');"
                 "INSERT INTO wal_marker VALUES ('dirty_wal', 'survived_100pct');",
                 acRootDir, acRootDir, acRootDir);
  CHECK(DM_OK == dm_db_exec(dm_db_init_handle(), acSql));

  /* Copy botflow.db + live dirty botflow.db-wal into acRootDir BEFORE dm_db_close() */
  (void)snprintf(acPath2, sizeof(acPath2), "%s/botflow.db", acRootDir);
  CHECK(DM_OK == iso__copy_file(acPath, acPath2));
  (void)snprintf(acPath, sizeof(acPath), "%s/botflow.db-wal", acSeedDir);
  (void)snprintf(acPath2, sizeof(acPath2), "%s/botflow.db-wal", acRootDir);
  CHECK(DM_TRUE == iso__file_exists(acPath));
  CHECK(DM_OK == iso__copy_file(acPath, acPath2));
  dm_db_close();
  dm_set_init_phase(DM_FALSE);

  /* Populate legacy root dirs & device-scoped files */
  (void)snprintf(acPath, sizeof(acPath), "%s/files/blobs/aa", acRootDir);
  (void)dm_fs_mkdir_p(acPath, 0700);
  (void)snprintf(acPath, sizeof(acPath), "%s/files/blobs/aa/bb.bin", acRootDir);
  CHECK(DM_OK == iso__write_file(acPath, "BLOBDATA", 8u));
  (void)snprintf(acPath, sizeof(acPath), "%s/isolated_secrets", acRootDir);
  (void)dm_fs_mkdir_p(acPath, 0700);
  (void)snprintf(acPath, sizeof(acPath), "%s/isolated_secrets/sec.bin", acRootDir);
  CHECK(DM_OK == iso__write_file(acPath, "SECDATA", 7u));
  (void)snprintf(acPath, sizeof(acPath), "%s/logs", acRootDir);
  (void)dm_fs_mkdir_p(acPath, 0700);
  (void)snprintf(acPath, sizeof(acPath), "%s/logs/core.log", acRootDir);
  CHECK(DM_OK == iso__write_file(acPath, "LOGLINE", 7u));
  (void)snprintf(acPath, sizeof(acPath), "%s/device_id", acRootDir);
  CHECK(DM_OK == iso__write_file(acPath, "dev-host-1", 10u));
  /* BF-858: Seed legacy voice_asr.json, plugin-config.json, plugins/ & harness_updater_state.json
   */
  (void)snprintf(acPath, sizeof(acPath), "%s/voice_asr.json", acRootDir);
  CHECK(DM_OK ==
        iso__write_file(acPath, "{\"enabled\":true,\"endpoint\":\"https://asr.bf/v1\"}", 46u));
  (void)snprintf(acPath, sizeof(acPath), "%s/plugin-config.json", acRootDir);
  CHECK(DM_OK == iso__write_file(acPath, "{\"plugins\":{\"p1\":{\"enabled\":true}}}", 35u));
  (void)snprintf(acPath, sizeof(acPath), "%s/plugins/p1", acRootDir);
  (void)dm_fs_mkdir_p(acPath, 0700);
  (void)snprintf(acPath, sizeof(acPath), "%s/plugins/p1/manifest.json", acRootDir);
  CHECK(DM_OK == iso__write_file(acPath, "{\"id\":\"p1\",\"version\":\"1.0.0\"}", 29u));
  (void)snprintf(acPath, sizeof(acPath), "%s/harness_updater_state.json", acRootDir);
  CHECK(DM_OK == iso__write_file(acPath, "{\"last_check_ms\":1766600000000}", 31u));

  /* Run boot_resolve -> triggers v3.1.0 migration */
  memset(&stBoot, 0, sizeof(stBoot));
  CHECK(DM_OK == bf_acct_reg_boot_resolve(acRootDir, &stBoot));
  CHECK(DM_TRUE == stBoot.bMigratedFromLegacy);
  CHECK(DM_TRUE == bf_acct_id_valid(stBoot.acActiveAccountID));
  CHECK(DM_TRUE == bf_acct_reg_has_active_root());

  /* Device-scoped files stay in root; account-scoped files (incl. BF-858 configs) moved */
  (void)snprintf(acPath, sizeof(acPath), "%s/device_id", acRootDir);
  CHECK(DM_TRUE == iso__file_exists(acPath));
  (void)snprintf(acPath, sizeof(acPath), "%s/logs/core.log", acRootDir);
  CHECK(DM_TRUE == iso__file_exists(acPath));
  (void)snprintf(acPath, sizeof(acPath), "%s/botflow.db", acRootDir);
  CHECK(DM_FALSE == iso__file_exists(acPath));
  (void)snprintf(acPath, sizeof(acPath), "%s/voice_asr.json", acRootDir);
  CHECK(DM_FALSE == iso__file_exists(acPath));
  (void)snprintf(acPath, sizeof(acPath), "%s/plugin-config.json", acRootDir);
  CHECK(DM_FALSE == iso__file_exists(acPath));
  (void)snprintf(acPath, sizeof(acPath), "%s/plugins/p1/manifest.json", acRootDir);
  CHECK(DM_FALSE == iso__file_exists(acPath));
  (void)snprintf(acPath, sizeof(acPath), "%s/harness_updater_state.json", acRootDir);
  CHECK(DM_FALSE == iso__file_exists(acPath));
  (void)snprintf(acPath, sizeof(acPath), "%s/voice_asr.json", stBoot.acAccountDataDir);
  CHECK(DM_TRUE == iso__file_exists(acPath));
  {
    char *pcCfg = NULL;
    size_t uCfgLen = 0u;
    CHECK(DM_OK == dm_fs_read_file(acPath, 4096u, &pcCfg, &uCfgLen));
    CHECK(NULL != strstr(pcCfg, "\"enabled\":true"));
    dm_free(pcCfg);
  }
  (void)snprintf(acPath, sizeof(acPath), "%s/plugin-config.json", stBoot.acAccountDataDir);
  CHECK(DM_TRUE == iso__file_exists(acPath));
  (void)snprintf(acPath, sizeof(acPath), "%s/plugins/p1/manifest.json", stBoot.acAccountDataDir);
  CHECK(DM_TRUE == iso__file_exists(acPath));
  {
    char *pcCfg = NULL;
    size_t uCfgLen = 0u;
    CHECK(DM_OK == dm_fs_read_file(acPath, 4096u, &pcCfg, &uCfgLen));
    CHECK(NULL != strstr(pcCfg, "\"id\":\"p1\""));
    dm_free(pcCfg);
  }
  (void)snprintf(acPath, sizeof(acPath), "%s/harness_updater_state.json", stBoot.acAccountDataDir);
  CHECK(DM_TRUE == iso__file_exists(acPath));
  {
    char *pcCfg = NULL;
    size_t uCfgLen = 0u;
    CHECK(DM_OK == dm_fs_read_file(acPath, 4096u, &pcCfg, &uCfgLen));
    CHECK(NULL != strstr(pcCfg, "1766600000000"));
    dm_free(pcCfg);
  }
  (void)snprintf(acPath, sizeof(acPath), "%s/files/blobs/aa/bb.bin", stBoot.acAccountDataDir);
  CHECK(DM_TRUE == iso__file_exists(acPath));
  (void)snprintf(acPath, sizeof(acPath), "%s/isolated_secrets/sec.bin", stBoot.acAccountDataDir);
  CHECK(DM_TRUE == iso__file_exists(acPath));

  /* Verify registry metadata */
  memset(&stSnap, 0, sizeof(stSnap));
  CHECK(DM_OK == bf_acct_reg_load(acRootDir, &stSnap));
  CHECK(1u == stSnap.u32AccountCount);
  CHECK(DM_TRUE == stSnap.astAccounts[0].bEnrolled);
  CHECK(0 == strcmp(stSnap.astAccounts[0].acAccountName, "alice@example.com"));
  CHECK(8u == strlen(stSnap.astAccounts[0].acGroupTagPrefix));

  /* BF-857: Before vault unlock, legacy group_key_ref survives migration in SQLite */
  (void)snprintf(acPath, sizeof(acPath), "%s/botflow.db", stBoot.acAccountDataDir);
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acPath));

  CHECK(DM_OK ==
        dm_db_prep(dm_db_init_handle(), "SELECT v FROM wal_marker WHERE k='dirty_wal'", &pstStmt));
  CHECK(DM_DB_ROW == dm_db_step(pstStmt));
  pcTxt = dm_db_col_text(pstStmt, 0);
  CHECK((NULL != pcTxt) && (0 == strcmp(pcTxt, "survived_100pct")));
  dm_db_finalize(pstStmt);

  CHECK(DM_OK == dm_db_prep(dm_db_init_handle(),
                            "SELECT group_key_ref FROM dev_account_state WHERE id=1", &pstStmt));
  CHECK(DM_DB_ROW == dm_db_step(pstStmt));
  pcTxt = dm_db_col_text(pstStmt, 0);
  CHECK((NULL != pcTxt) && (0 == strcmp(pcTxt, "legacy-plaintext-key")));
  dm_db_finalize(pstStmt);

  (void)snprintf(acPath2, sizeof(acPath2), "%s/workspaces/proj1", stBoot.acAccountDataDir);
  CHECK(DM_OK == dm_db_prep(dm_db_init_handle(),
                            "SELECT local_work_dir FROM dev_proj_workspace WHERE id=1", &pstStmt));
  CHECK(DM_DB_ROW == dm_db_step(pstStmt));
  pcTxt = dm_db_col_text(pstStmt, 0);
  CHECK((NULL != pcTxt) && (0 == strcmp(pcTxt, acPath2)));
  dm_db_finalize(pstStmt);

  CHECK(DM_OK == dm_db_prep(dm_db_init_handle(),
                            "SELECT local_work_dir FROM dev_proj_workspace WHERE id=2", &pstStmt));
  CHECK(DM_DB_ROW == dm_db_step(pstStmt));
  pcTxt = dm_db_col_text(pstStmt, 0);
  CHECK((NULL != pcTxt) && (0 == strcmp(pcTxt, "D:/external/user_repo")));
  dm_db_finalize(pstStmt);

  (void)snprintf(acPath2, sizeof(acPath2), "%s/workspaces/bot1", stBoot.acAccountDataDir);
  CHECK(DM_OK == dm_db_prep(dm_db_init_handle(),
                            "SELECT local_work_dir FROM ws_bot_work_dir WHERE id=1", &pstStmt));
  CHECK(DM_DB_ROW == dm_db_step(pstStmt));
  pcTxt = dm_db_col_text(pstStmt, 0);
  CHECK((NULL != pcTxt) && (0 == strcmp(pcTxt, acPath2)));
  dm_db_finalize(pstStmt);

  (void)snprintf(acPath2, sizeof(acPath2), "%s/files/extra1", stBoot.acAccountDataDir);
  CHECK(DM_OK ==
        dm_db_prep(dm_db_init_handle(), "SELECT dir_path FROM bot_extra_dir WHERE id=1", &pstStmt));
  CHECK(DM_DB_ROW == dm_db_step(pstStmt));
  pcTxt = dm_db_col_text(pstStmt, 0);
  CHECK((NULL != pcTxt) && (0 == strcmp(pcTxt, acPath2)));
  dm_db_finalize(pstStmt);

  CHECK(DM_OK ==
        dm_db_prep(dm_db_init_handle(), "SELECT dir_path FROM bot_extra_dir WHERE id=2", &pstStmt));
  CHECK(DM_DB_ROW == dm_db_step(pstStmt));
  pcTxt = dm_db_col_text(pstStmt, 0);
  CHECK((NULL != pcTxt) && (0 == strcmp(pcTxt, "/opt/shared_repo")));
  dm_db_finalize(pstStmt);

  dm_db_close();
  dm_set_init_phase(DM_FALSE);

  /* 1B: Unenrolled guest legacy DB */
  (void)snprintf(acGuestDir, sizeof(acGuestDir), "%s/iso01_guest", pcBaseDir);
  (void)dm_fs_mkdir_p(acGuestDir, 0700);
  (void)snprintf(acPath, sizeof(acPath), "%s/botflow.db", acGuestDir);
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acPath));
  CHECK(DM_OK == dm_db_exec(dm_db_init_handle(),
                            "CREATE TABLE dummy (x INTEGER); INSERT INTO dummy VALUES (7);"));
  dm_db_close();
  dm_set_init_phase(DM_FALSE);

  memset(&stBoot, 0, sizeof(stBoot));
  CHECK(DM_OK == bf_acct_reg_boot_resolve(acGuestDir, &stBoot));
  CHECK(DM_TRUE == stBoot.bMigratedFromLegacy);
  memset(&stSnap, 0, sizeof(stSnap));
  CHECK(DM_OK == bf_acct_reg_load(acGuestDir, &stSnap));
  CHECK(DM_FALSE == stSnap.astAccounts[0].bEnrolled);
  CHECK(DM_TRUE == stSnap.astAccounts[0].bIsLocalDefault);
  CHECK(0 == strcmp(stSnap.astAccounts[0].acAccountName, "default"));

  return 0;
}

/* ========================================================================== */
/* T-ISO-02: Crash recovery mid-migration (accounts_registry.migrating.json)  */
/* ========================================================================== */

static int t_iso_02_crash_recovery_mid_migration(const char *pcBaseDir)
{
  char acRootDir[512];
  char acAcctDir[512];
  char acPath[512];
  bf_acct_boot_res_st stBoot;
  const char *pcMarker =
      "{\"target_account_id\":\"acct_0123456789abcdef\",\"phase\":\"moving_files\"}";

  (void)snprintf(acRootDir, sizeof(acRootDir), "%s/iso02_crash", pcBaseDir);
  (void)snprintf(acAcctDir, sizeof(acAcctDir), "%s/accounts/acct_0123456789abcdef", acRootDir);
  (void)dm_fs_mkdir_p(acAcctDir, 0700);

  /* botflow.db already moved into target acct dir */
  (void)snprintf(acPath, sizeof(acPath), "%s/botflow.db", acAcctDir);
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acPath));
  CHECK(DM_OK ==
        dm_db_exec(dm_db_init_handle(), "CREATE TABLE k (v TEXT); INSERT INTO k VALUES ('ok');"));
  dm_db_close();
  dm_set_init_phase(DM_FALSE);

  /* files/blobs still left in root (simulated mid-move crash) */
  (void)snprintf(acPath, sizeof(acPath), "%s/files/blobs", acRootDir);
  (void)dm_fs_mkdir_p(acPath, 0700);
  (void)snprintf(acPath, sizeof(acPath), "%s/files/blobs/leftover.bin", acRootDir);
  CHECK(DM_OK == iso__write_file(acPath, "LEFTOVER", 8u));

  /* Write migrating marker */
  (void)snprintf(acPath, sizeof(acPath), "%s/accounts_registry.migrating.json", acRootDir);
  CHECK(DM_OK == iso__write_file(acPath, pcMarker, strlen(pcMarker)));

  memset(&stBoot, 0, sizeof(stBoot));
  CHECK(DM_OK == bf_acct_reg_boot_resolve(acRootDir, &stBoot));
  CHECK(DM_TRUE == stBoot.bRecoveredCrash);
  CHECK(0 == strcmp(stBoot.acActiveAccountID, "acct_0123456789abcdef"));

  /* Marker removed, registry committed, leftover.bin moved cleanly */
  (void)snprintf(acPath, sizeof(acPath), "%s/accounts_registry.migrating.json", acRootDir);
  CHECK(DM_FALSE == iso__file_exists(acPath));
  (void)snprintf(acPath, sizeof(acPath), "%s/accounts_registry.json", acRootDir);
  CHECK(DM_TRUE == iso__file_exists(acPath));
  (void)snprintf(acPath, sizeof(acPath), "%s/files/blobs/leftover.bin", acAcctDir);
  CHECK(DM_TRUE == iso__file_exists(acPath));

  return 0;
}

/* ========================================================================== */
/* T-ISO-03: Account A <-> B full DB + CAS blob isolation                     */
/* ========================================================================== */

static int t_iso_03_account_a_b_db_and_blob_isolation(const char *pcBaseDir)
{
  char acRootDir[512];
  char acDirA[512];
  char acDirB[512];
  char acFrom[BF_ACCT_ID_CAP];
  bf_acct_boot_res_st stBoot;
  bf_acct_reg_entry_st stEntB;
  bf_blob_cas_put_res_st stPutA;
  bf_blob_cas_put_res_st stPutB;
  uint8 *pu8Out = NULL;
  size_t uOutLen = 0u;
  dm_stmt_st *pstStmt = NULL;

  (void)snprintf(acRootDir, sizeof(acRootDir), "%s/iso03_ab", pcBaseDir);
  memset(&stBoot, 0, sizeof(stBoot));
  CHECK(DM_OK == bf_acct_reg_boot_resolve(acRootDir, &stBoot));
  bf_str_copy(acDirA, sizeof(acDirA), stBoot.acAccountDataDir);

  memset(&stEntB, 0, sizeof(stEntB));
  CHECK(DM_OK == bf_acct_reg_create(acRootDir, "bob@example.com", "bbbbbbbb", DM_TRUE, &stEntB));
  CHECK(DM_OK ==
        bf_acct_reg_resolve_account_dir(acRootDir, stEntB.acAccountID, acDirB, sizeof(acDirB)));

  /* Open A: write private DB row + CAS blob A */
  CHECK(0 == iso__stack_open(acDirA, "dev_a"));
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_exec(dm_db_init_handle(),
                            "CREATE TABLE priv_notes (k TEXT PRIMARY KEY, v TEXT);"
                            "INSERT INTO priv_notes VALUES ('owner', 'account_A');"));
  dm_set_init_phase(DM_FALSE);
  memset(&stPutA, 0, sizeof(stPutA));
  CHECK(DM_OK == blob_cas_put_buffer((const uint8 *)"secret-blob-A", 13u, &stPutA));
  iso__stack_close();

  /* Switch A -> B */
  CHECK(DM_OK == bf_acct_reg_prepare_switch(acRootDir, stEntB.acAccountID, acFrom, sizeof(acFrom)));
  CHECK(0 == strcmp(acFrom, stBoot.acActiveAccountID));
  CHECK(0 == iso__stack_open(acDirB, "dev_a"));
  CHECK(DM_OK == bf_acct_reg_commit_switch(acRootDir));

  /* Verify A's table/row & blob are completely invisible in B */
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK != dm_db_prep(dm_db_init_handle(), "SELECT v FROM priv_notes", &pstStmt));
  dm_set_init_phase(DM_FALSE);
  CHECK(DM_OK != blob_cas_get_buffer(stPutA.acSha256Hex, 1024u, &pu8Out, &uOutLen));

  /* Write B's blob */
  memset(&stPutB, 0, sizeof(stPutB));
  CHECK(DM_OK == blob_cas_put_buffer((const uint8 *)"secret-blob-B", 13u, &stPutB));
  iso__stack_close();

  /* Switch B -> A and verify A intact & B invisible */
  CHECK(DM_OK ==
        bf_acct_reg_prepare_switch(acRootDir, stBoot.acActiveAccountID, acFrom, sizeof(acFrom)));
  CHECK(0 == iso__stack_open(acDirA, "dev_a"));
  CHECK(DM_OK == bf_acct_reg_commit_switch(acRootDir));

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK ==
        dm_db_prep(dm_db_init_handle(), "SELECT v FROM priv_notes WHERE k='owner'", &pstStmt));
  CHECK(DM_DB_ROW == dm_db_step(pstStmt));
  CHECK(0 == strcmp(dm_db_col_text(pstStmt, 0), "account_A"));
  dm_db_finalize(pstStmt);
  dm_set_init_phase(DM_FALSE);

  CHECK(DM_OK == blob_cas_get_buffer(stPutA.acSha256Hex, 1024u, &pu8Out, &uOutLen));
  CHECK((13u == uOutLen) && (0 == memcmp(pu8Out, "secret-blob-A", 13u)));
  dm_free_tag(pu8Out);
  pu8Out = NULL;
  CHECK(DM_OK != blob_cas_get_buffer(stPutB.acSha256Hex, 1024u, &pu8Out, &uOutLen));
  iso__stack_close();

  return 0;
}

/* ========================================================================== */
/* T-ISO-04: 2-node real loopback TCP + LAN beacon 0 cross-group_tag sync     */
/* ========================================================================== */

static int t_iso_04_two_node_zero_cross_group_tag_sync(const char *pcBaseDir)
{
  char acRootDir[512];
  char acDirA[512];
  char acDirB[512];
  char acTagA[40];
  char acTagB[40];
  char acBeacon[256];
  char acFrom[BF_ACCT_ID_CAP];
  char acNonce[40];
  bool_t bWantReply = DM_FALSE;
  bf_acct_boot_res_st stBoot;
  bf_acct_reg_entry_st stEntB;
  bf_cluster_node_st stNode;
  uint16 u16Port = 0u;

  (void)snprintf(acRootDir, sizeof(acRootDir), "%s/iso04_sync", pcBaseDir);
  memset(&stBoot, 0, sizeof(stBoot));
  CHECK(DM_OK == bf_acct_reg_boot_resolve(acRootDir, &stBoot));
  bf_str_copy(acDirA, sizeof(acDirA), stBoot.acAccountDataDir);
  CHECK(DM_OK ==
        bf_acct_reg_create(acRootDir, "bob@example.com", "bbbbbbbbbbbb", DM_TRUE, &stEntB));
  CHECK(DM_OK ==
        bf_acct_reg_resolve_account_dir(acRootDir, stEntB.acAccountID, acDirB, sizeof(acDirB)));

  iso__derive_group_tag("alice@example.com", "secret-A-key-1234", acTagA, sizeof(acTagA));
  iso__derive_group_tag("bob@example.com", "secret-B-key-5678", acTagB, sizeof(acTagB));

  /* Open Account A, enroll A, start real sync transport */
  CHECK(0 == iso__stack_open(acDirA, "dev_local"));
  CHECK(DM_OK == iso__enroll_login("alice@example.com", "secret-A-key-1234"));
  CHECK(DM_OK == bf_cluster_sync_transport_start(0u, NULL, NULL));
  u16Port = bf_svc_sync_transport_port();
  CHECK(u16Port > 0u);

  /* LAN beacon from Account B MUST be rejected */
  (void)snprintf(acBeacon, sizeof(acBeacon),
                 "{\"kind\":\"bf_lan_beacon\",\"device_id\":\"peer_b\",\"group_tag\":\"%s\","
                 "\"sync_port\":41690,\"http_port\":8080,\"nonce\":\"n1\"}",
                 acTagB);
  CHECK(DM_PERM == bf_cluster_lan_handle_beacon_json(acBeacon, strlen(acBeacon), "127.0.0.1",
                                                     &bWantReply, acNonce, sizeof(acNonce)));

  /* Real TCP HELLO from peer_b (tag B) MUST be rejected; peer_a (tag A) MUST succeed */
  CHECK(0 == iso__run_loop_peer(u16Port, "peer_b", acTagB, DM_FALSE, DM_FALSE));
  CHECK(DM_OK != bf_cluster_node_get("peer_b", &stNode));
  CHECK(0 == iso__run_loop_peer(u16Port, "peer_a", acTagA, DM_FALSE, DM_TRUE));

  /* Quiesce & switch local node A -> B */
  bf_cluster_sync_quiesce_for_switch();
  iso__stack_close();
  CHECK(DM_OK == bf_acct_reg_prepare_switch(acRootDir, stEntB.acAccountID, acFrom, sizeof(acFrom)));
  CHECK(0 == iso__stack_open(acDirB, "dev_local"));
  CHECK(DM_OK == bf_acct_reg_commit_switch(acRootDir));
  CHECK(DM_OK == iso__enroll_login("bob@example.com", "secret-B-key-5678"));
  CHECK(DM_OK == bf_cluster_sync_transport_start(0u, NULL, NULL));
  u16Port = bf_svc_sync_transport_port();
  CHECK(u16Port > 0u);

  /* Now peer_a (tag A) MUST be rejected on both LAN beacon and TCP HELLO; 0 rows in B! */
  (void)snprintf(acBeacon, sizeof(acBeacon),
                 "{\"kind\":\"bf_lan_beacon\",\"device_id\":\"peer_a\",\"group_tag\":\"%s\","
                 "\"sync_port\":41690,\"http_port\":8080,\"nonce\":\"n2\"}",
                 acTagA);
  CHECK(DM_PERM == bf_cluster_lan_handle_beacon_json(acBeacon, strlen(acBeacon), "127.0.0.1",
                                                     &bWantReply, acNonce, sizeof(acNonce)));
  CHECK(0 == iso__run_loop_peer(u16Port, "peer_a", acTagA, DM_FALSE, DM_FALSE));
  CHECK(DM_OK != bf_cluster_node_get("peer_a", &stNode));

  iso__stack_close();
  return 0;
}

/* ========================================================================== */
/* T-ISO-05: Logout quiesce barrier + post-logout empty-group_tag HELLO deny  */
/* ========================================================================== */

static uint32 iso__count_dirty(void)
{
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  if ((DM_TRUE != g_stSync.bInited) || (NULL == g_stSync.pstDirty))
  {
    return 0u;
  }
  dm_mutex_lock(&g_stSync.stDirtyLock);
  for (u32I = 0u; u32I < g_stSync.u32DirtyCap; u32I++)
  {
    if (DM_TRUE == g_stSync.pstDirty[u32I].bUsed)
    {
      u32Cnt++;
    }
  }
  dm_mutex_unlock(&g_stSync.stDirtyLock);
  return u32Cnt;
}

static int t_iso_05_logout_quiesce_and_unenrolled_deny(const char *pcBaseDir)
{
  char acDir[512];
  char acReq[64];
  bf_cluster_node_st stKnown;
  bf_cluster_account_st stAcct;
  bf_cluster_qr_st stQr;
  uint16 u16Port = 0u;

  (void)snprintf(acDir, sizeof(acDir), "%s/iso05_logout", pcBaseDir);
  CHECK(0 == iso__stack_open(acDir, "dev_local"));
  CHECK(DM_OK == iso__enroll_login("alice@example.com", "secret-logout-key"));

  /* Pre-seed a known peer in dev_node & enqueue a dirty sync item */
  memset(&stKnown, 0, sizeof(stKnown));
  bf_str_copy(stKnown.acDeviceID, sizeof(stKnown.acDeviceID), "dev_known");
  bf_str_copy(stKnown.acName, sizeof(stKnown.acName), "KnownPeer");
  stKnown.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stKnown.bOnline = DM_TRUE;
  CHECK(DM_OK == bf_cluster_node_upsert(&stKnown));
  CHECK(DM_OK == sync_notify_change("dev_node", "dev_local", NULL));
  CHECK(iso__count_dirty() > 0u);
  CHECK(DM_OK == bf_cluster_sync_transport_start(0u, NULL, NULL));
  CHECK(bf_svc_sync_transport_port() > 0u);

  /* Logout -> stops transport, drops dirty queue, latches strict unenrolled deny */
  bf_str_copy(acReq, sizeof(acReq), "{\"action\":\"logout\"}");
  memset(&stQr, 0, sizeof(stQr));
  CHECK(DM_OK == bf_cluster_enroll_rpc(DM_FRAME_F_SENSITIVE, acReq, strlen(acReq), &stQr));
  CHECK(0u == bf_svc_sync_transport_port());
  CHECK(0u == iso__count_dirty());

  memset(&stAcct, 0, sizeof(stAcct));
  CHECK(DM_OK == bf_cluster_account_get(&stAcct));
  CHECK(DM_FALSE == stAcct.bEnrolled);
  CHECK('\0' == stAcct.acGroupKeyRef[0]);

  /* Even if transport restarts while unenrolled, empty-group_tag HELLO MUST be rejected! */
  CHECK(DM_OK == bf_cluster_sync_transport_start(0u, NULL, NULL));
  u16Port = bf_svc_sync_transport_port();
  CHECK(u16Port > 0u);
  CHECK(0 == iso__run_loop_peer(u16Port, "dev_known", "", DM_FALSE, DM_FALSE));

  iso__stack_close();
  return 0;
}

/* ========================================================================== */
/* T-ISO-06: In-place login overwrite guard (different account -> DM_EXISTS)  */
/* ========================================================================== */

static int t_iso_06_inplace_login_overwrite_guard(const char *pcBaseDir)
{
  char acDir[512];
  bf_cluster_account_st stAcct;

  (void)snprintf(acDir, sizeof(acDir), "%s/iso06_guard", pcBaseDir);
  CHECK(0 == iso__stack_open(acDir, "dev_local"));
  CHECK(DM_OK == iso__enroll_login("alice@example.com", "key-alice-1111"));

  /* Different account in-place login MUST return DM_EXISTS */
  CHECK(DM_EXISTS == iso__enroll_login("bob@example.com", "key-bob-2222"));

  memset(&stAcct, 0, sizeof(stAcct));
  CHECK(DM_OK == bf_cluster_account_get(&stAcct));
  CHECK(0 == strcmp(stAcct.acAccountName, "alice@example.com"));

  /* Re-login same account is allowed */
  CHECK(DM_OK == iso__enroll_login("alice@example.com", "key-alice-1111"));

  iso__stack_close();
  return 0;
}

/* ========================================================================== */
/* T-ISO-07: Target open failure exact ROLLBACK_A                             */
/* ========================================================================== */

static int t_iso_07_target_open_failure_exact_rollback(const char *pcBaseDir)
{
  char acRootDir[512];
  char acDirB[512];
  char acBadDb[512];
  char acFrom[BF_ACCT_ID_CAP];
  char acRestored[BF_ACCT_ID_CAP];
  bf_acct_boot_res_st stBoot;
  bf_acct_reg_entry_st stEntB;
  bf_acct_reg_snapshot_st stSnap;

  (void)snprintf(acRootDir, sizeof(acRootDir), "%s/iso07_rb", pcBaseDir);
  memset(&stBoot, 0, sizeof(stBoot));
  CHECK(DM_OK == bf_acct_reg_boot_resolve(acRootDir, &stBoot));
  CHECK(DM_OK ==
        bf_acct_reg_create(acRootDir, "bob@example.com", "bbbbbbbbbbbb", DM_TRUE, &stEntB));
  CHECK(DM_OK ==
        bf_acct_reg_resolve_account_dir(acRootDir, stEntB.acAccountID, acDirB, sizeof(acDirB)));

  /* Corrupt B's botflow.db -> prepare_switch MUST fail before switching */
  (void)snprintf(acBadDb, sizeof(acBadDb), "%s/botflow.db", acDirB);
  CHECK(DM_OK == iso__write_file(acBadDb, "NOT_A_SQLITE_HEADER_1234", 24u));
  CHECK(DM_OK != bf_acct_reg_prepare_switch(acRootDir, stEntB.acAccountID, acFrom, sizeof(acFrom)));
  memset(&stSnap, 0, sizeof(stSnap));
  CHECK(DM_OK == bf_acct_reg_load(acRootDir, &stSnap));
  CHECK(0 == strcmp(stSnap.acActiveAccountID, stBoot.acActiveAccountID));
  CHECK(BF_ACCT_TXN_COMMITTED == stSnap.eSwitchTxnState);

  /* Remove corrupt file -> prepare succeeds, then simulate boot open failure -> rollback to A */
  (void)remove(acBadDb);
  CHECK(DM_OK == bf_acct_reg_prepare_switch(acRootDir, stEntB.acAccountID, acFrom, sizeof(acFrom)));
  CHECK(0 == strcmp(acFrom, stBoot.acActiveAccountID));
  CHECK(DM_OK == bf_acct_reg_rollback_switch(acRootDir, -5, "db_open", "simulated_io_err",
                                             acRestored, sizeof(acRestored)));
  CHECK(0 == strcmp(acRestored, stBoot.acActiveAccountID));

  memset(&stSnap, 0, sizeof(stSnap));
  CHECK(DM_OK == bf_acct_reg_load(acRootDir, &stSnap));
  CHECK(0 == strcmp(stSnap.acActiveAccountID, stBoot.acActiveAccountID));
  CHECK(BF_ACCT_TXN_ROLLED_BACK == stSnap.eSwitchTxnState);
  CHECK(DM_TRUE == stSnap.stLastSwitchErr.bHasError);
  CHECK(0 == strcmp(stSnap.stLastSwitchErr.acTargetAccountID, stEntB.acAccountID));
  CHECK(-5 == stSnap.stLastSwitchErr.i32ErrCode);
  CHECK(0 == strcmp(stSnap.stLastSwitchErr.acStage, "db_open"));

  /* Verify Account A still opens cleanly */
  CHECK(0 == iso__stack_open(stBoot.acAccountDataDir, "dev_a"));
  iso__stack_close();
  return 0;
}

/* ========================================================================== */
/* T-ISO-08: DELETING tombstone wipe, boot resume, cleanup ack & last account */
/* ========================================================================== */

static int t_iso_08_deleting_tombstone_wipe_resume_and_last_account(const char *pcBaseDir)
{
  char acRootDir[512];
  char acDirB[512];
  char acPath[512];
  bf_acct_boot_res_st stBoot;
  bf_acct_boot_res_st stBoot2;
  bf_acct_reg_entry_st stEntB;
  bf_acct_reg_snapshot_st stSnap;

  (void)snprintf(acRootDir, sizeof(acRootDir), "%s/iso08_del", pcBaseDir);
  memset(&stBoot, 0, sizeof(stBoot));
  CHECK(DM_OK == bf_acct_reg_boot_resolve(acRootDir, &stBoot));
  CHECK(DM_OK ==
        bf_acct_reg_create(acRootDir, "bob@example.com", "bbbbbbbbbbbb", DM_TRUE, &stEntB));
  CHECK(DM_OK ==
        bf_acct_reg_resolve_account_dir(acRootDir, stEntB.acAccountID, acDirB, sizeof(acDirB)));

  /* Seed sensitive files inside B */
  (void)snprintf(acPath, sizeof(acPath), "%s/botflow.db", acDirB);
  CHECK(DM_OK == iso__write_file(acPath, "SQLite format 3\0DUMMYDATA", 25u));
  (void)snprintf(acPath, sizeof(acPath), "%s/isolated_secrets", acDirB);
  (void)dm_fs_mkdir_p(acPath, 0700);
  (void)snprintf(acPath, sizeof(acPath), "%s/isolated_secrets/token.bin", acDirB);
  CHECK(DM_OK == iso__write_file(acPath, "SECRETTOKEN", 11u));

  /* Wrong confirm_account_name MUST return DM_PERM */
  CHECK(DM_PERM == bf_acct_reg_mark_deleting(acRootDir, stEntB.acAccountID, "wrong@example.com"));
  /* Matching confirm_account_name marks DELETING */
  CHECK(DM_OK == bf_acct_reg_mark_deleting(acRootDir, stEntB.acAccountID, "bob@example.com"));

  /* Simulate crash before wipe -> boot_resolve resumes DELETING wipe */
  memset(&stBoot2, 0, sizeof(stBoot2));
  CHECK(DM_OK == bf_acct_reg_boot_resolve(acRootDir, &stBoot2));
  CHECK(1u == stBoot2.u32DeletingResumed);
  CHECK(DM_FALSE == iso__file_exists(acDirB));

  memset(&stSnap, 0, sizeof(stSnap));
  CHECK(DM_OK == bf_acct_reg_load(acRootDir, &stSnap));
  CHECK(1u == stSnap.u32AccountCount);
  CHECK(1u == stSnap.u32PendingCleanupCount);
  CHECK(0 == strcmp(stSnap.aacPendingCleanupIDs[0], stEntB.acAccountID));

  /* Ack cleanup clears pending_cleanup_account_ids[] */
  CHECK(DM_OK == bf_acct_reg_ack_cleanup(acRootDir, stEntB.acAccountID));
  CHECK(DM_OK == bf_acct_reg_load(acRootDir, &stSnap));
  CHECK(0u == stSnap.u32PendingCleanupCount);

  /* Deleting the LAST remaining account auto-creates a fresh default */
  CHECK(DM_OK == bf_acct_reg_mark_deleting(acRootDir, stBoot.acActiveAccountID, "default"));
  CHECK(DM_OK == bf_acct_reg_execute_deleting_wipe(acRootDir, stBoot.acActiveAccountID));
  CHECK(DM_OK == bf_acct_reg_load(acRootDir, &stSnap));
  CHECK(1u == stSnap.u32AccountCount);
  CHECK(0 != strcmp(stSnap.acActiveAccountID, stBoot.acActiveAccountID));
  CHECK(DM_TRUE == stSnap.astAccounts[0].bIsLocalDefault);

  return 0;
}

/* ========================================================================== */
/* T-ISO-09: blob_peer_reset_all() & BF_BLOB_SUB_AFAR_RELAY (0x21u) routing   */
/* ========================================================================== */

extern void bf_svc_sync_stream_set_afar_relay_cb(dm_in bf_sync_stream_rx_fn pfOnRx,
                                                 dm_io void *pvUser);

static int t_iso_09_blob_peer_reset_and_afar_relay_routing(const char *pcBaseDir)
{
  char acDir[512];
  char acTagA[40];
  uint16 u16Port = 0u;
  const char *pcInitJson =
      "{\"sha256\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
      "\"size\":128,\"mime\":\"application/octet-stream\"}";

  (void)snprintf(acDir, sizeof(acDir), "%s/iso09_blob", pcBaseDir);
  g_stEnv.u32MediaRxCnt = 0u;
  g_stEnv.u16LastMediaSubOp = 0u;
  g_stEnv.u32LastMediaLen = 0u;

  CHECK(0 == iso__stack_open(acDir, "dev_local"));
  CHECK(DM_OK == iso__enroll_login("alice@example.com", "relay-key-1234"));
  iso__derive_group_tag("alice@example.com", "relay-key-1234", acTagA, sizeof(acTagA));

  /* Wire AFAR relay RX callback & send real TCP BF_BLOB_SUB_AFAR_RELAY (0x21u) frame */
  bf_svc_sync_stream_set_afar_relay_cb(iso__on_media_rx, NULL);
  CHECK(DM_OK == bf_cluster_sync_transport_start(0u, NULL, NULL));
  u16Port = bf_svc_sync_transport_port();
  CHECK(u16Port > 0u);
  CHECK(0 == iso__run_loop_peer(u16Port, "peer_relay", acTagA, DM_TRUE, DM_TRUE));
  CHECK(g_stEnv.u32MediaRxCnt >= 1u);
  CHECK(BF_BLOB_SUB_AFAR_RELAY == g_stEnv.u16LastMediaSubOp);
  CHECK(8u == g_stEnv.u32LastMediaLen);
  CHECK(0 == strcmp(g_stEnv.acLastMediaPeer, "peer_relay"));
  bf_svc_sync_stream_set_afar_relay_cb(NULL, NULL);

  /* Populate g_astBlobPeerSess[] via UPLOAD_INIT frame, then verify fini resets cleanly */
  blob_peer_on_frame("peer_relay", BF_BLOB_FRAME_UPLOAD_INIT, (const uint8 *)pcInitJson,
                     (uint32)strlen(pcInitJson), NULL, NULL);
  blob_peer_reset_all();
  iso__stack_close();
  return 0;
}

/* ========================================================================== */
/* T-ISO-10: Multi-cycle A -> B -> C -> A switch + sync_quiesce_drop_pending  */
/* ========================================================================== */

static int t_iso_10_multi_cycle_switch_and_zero_leak(const char *pcBaseDir)
{
  char acRootDir[512];
  char acDir[512];
  char acFrom[BF_ACCT_ID_CAP];
  bf_acct_boot_res_st stBoot;
  bf_acct_reg_entry_st stB;
  bf_acct_reg_entry_st stC;
  const char *apcSeq[4];
  uint32 u32I = 0u;

  (void)snprintf(acRootDir, sizeof(acRootDir), "%s/iso10_cycle", pcBaseDir);
  memset(&stBoot, 0, sizeof(stBoot));
  CHECK(DM_OK == bf_acct_reg_boot_resolve(acRootDir, &stBoot));
  CHECK(DM_OK == bf_acct_reg_create(acRootDir, "b@test.io", "111111111111", DM_TRUE, &stB));
  CHECK(DM_OK == bf_acct_reg_create(acRootDir, "c@test.io", "222222222222", DM_TRUE, &stC));

  apcSeq[0] = stB.acAccountID;
  apcSeq[1] = stC.acAccountID;
  apcSeq[2] = stBoot.acActiveAccountID;
  apcSeq[3] = NULL;

  for (u32I = 0u; u32I < 3u; u32I++)
  {
    CHECK(DM_OK == bf_acct_reg_prepare_switch(acRootDir, apcSeq[u32I], acFrom, sizeof(acFrom)));
    CHECK(DM_OK == bf_acct_reg_resolve_account_dir(acRootDir, apcSeq[u32I], acDir, sizeof(acDir)));
    CHECK(0 == iso__stack_open(acDir, "dev_cycle"));
    CHECK(DM_OK == sync_notify_change("dev_node", "dev_cycle", NULL));
    sync_quiesce_drop_pending();
    CHECK(0u == iso__count_dirty());
    CHECK(DM_OK == bf_acct_reg_commit_switch(acRootDir));
    iso__stack_close();
  }

  return 0;
}

/* ========================================================================== */
/* T-ISO-11: Negative security tests (path traversal, 0x04 wipe, bad args)    */
/* ========================================================================== */

static int t_iso_11_negative_security_checks(const char *pcBaseDir)
{
  char acDir[512];
  char acOut[512];
  char acReq[128];
  bf_cluster_qr_st stQr;
  size_t uI = 0u;
  size_t uLen = 0u;

  CHECK(DM_FALSE == bf_acct_id_valid(NULL));
  CHECK(DM_FALSE == bf_acct_id_valid(""));
  CHECK(DM_FALSE == bf_acct_id_valid("../etc"));
  CHECK(DM_FALSE == bf_acct_id_valid("acct_1234"));
  CHECK(DM_FALSE == bf_acct_id_valid("acct_0123456789ABCDEF"));
  CHECK(DM_FALSE == bf_acct_id_valid("acct_0123456789abcdeg"));
  CHECK(DM_FALSE == bf_acct_id_valid("acct_0123456789abcdef/x"));
  CHECK(DM_TRUE == bf_acct_id_valid("acct_0123456789abcdef"));
  CHECK(DM_INVALID ==
        bf_acct_reg_resolve_account_dir(pcBaseDir, "../escape", acOut, sizeof(acOut)));

  /* Missing DM_FRAME_F_SENSITIVE (0x04) -> -202004 + buffer zeroed! */
  (void)snprintf(acDir, sizeof(acDir), "%s/iso11_sec", pcBaseDir);
  CHECK(0 == iso__stack_open(acDir, "dev_sec"));
  bf_str_copy(acReq, sizeof(acReq),
              "{\"action\":\"login\",\"account_name\":\"a@b.c\",\"group_key\":\"TOPSECRET\"}");
  uLen = strlen(acReq);
  memset(&stQr, 0, sizeof(stQr));
  CHECK(BF_SEC_E_SENSITIVE_REQUIRED == bf_cluster_enroll_rpc(0u, acReq, uLen, &stQr));
  for (uI = 0u; uI < uLen; uI++)
  {
    CHECK('\0' == acReq[uI]);
  }
  iso__stack_close();
  return 0;
}

/* ========================================================================== */
/* T-ISO-12: Zero plaintext group_key_ref persisted in SQLite                 */
/* ========================================================================== */

static int t_iso_12_zero_plaintext_group_key_ref_in_sqlite(const char *pcBaseDir)
{
  char acDir[512];
  char acDb[512];
  const char *pcAvatar = "{\"kind\":\"preset\",\"id\":\"cat\"}";
  dm_stmt_st *pstStmt = NULL;
  const char *pcAcct = NULL;
  const char *pcKeyRef = NULL;

  (void)snprintf(acDir, sizeof(acDir), "%s/iso12_nosec", pcBaseDir);
  CHECK(0 == iso__stack_open(acDir, "dev_nosec"));
  CHECK(DM_OK == iso__enroll_login("alice@example.com", "super-secret-passphrase-2026"));
  CHECK(DM_OK == bf_cluster_avatar_set(pcAvatar, strlen(pcAvatar)));
  iso__stack_close();

  /* Re-open raw SQLite and verify group_key_ref == "" */
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == dm_db_prep(dm_db_init_handle(),
                            "SELECT account_name, group_key_ref FROM dev_account_state WHERE id=1",
                            &pstStmt));
  CHECK(DM_DB_ROW == dm_db_step(pstStmt));
  pcAcct = dm_db_col_text(pstStmt, 0);
  pcKeyRef = dm_db_col_text(pstStmt, 1);
  CHECK((NULL != pcAcct) && (0 == strcmp(pcAcct, "alice@example.com")));
  CHECK((NULL != pcKeyRef) && ('\0' == pcKeyRef[0]));
  dm_db_finalize(pstStmt);
  dm_db_close();
  dm_set_init_phase(DM_FALSE);
  return 0;
}

/* ========================================================================== */
/* T-ISO-13 (BF-857): Legacy migration->unlock->reboot, 6421 enroll & logout  */
/* ========================================================================== */

static int iso__assert_sqlite_group_ref(const char *pcDbPath, const char *pcExpected)
{
  dm_stmt_st *pstS = NULL;
  const char *pcVal = NULL;
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  CHECK(DM_OK == dm_db_prep(dm_db_init_handle(),
                            "SELECT group_key_ref FROM dev_account_state WHERE id=1", &pstS));
  CHECK(DM_DB_ROW == dm_db_step(pstS));
  pcVal = dm_db_col_text(pstS, 0);
  CHECK((NULL != pcVal) && (0 == strcmp(pcVal, pcExpected)));
  dm_db_finalize(pstS);
  dm_db_close();
  dm_set_init_phase(DM_FALSE);
  return 0;
}

static int t_iso_13_bf857_keyring_migration_reboot_enroll_logout(const char *pcBaseDir)
{
  char acRoot[512], acDb[512], acDirB[512], acTag1[40], acTag2[40], acRef[128], acReq[64];
  uint8 au8Kek[32];
  bf_acct_boot_res_st stBoot;
  bf_acct_reg_entry_st stEntB;
  bf_cluster_account_st stAcct;
  bf_cluster_qr_st stQr;
  bf_svc_sec_hooks_st stSecH;

  /* 13a: v3.0->v3.1 legacy group_key_ref -> locked boot keeps SQLite -> unlock migrates -> reboot
   */
  (void)snprintf(acRoot, sizeof(acRoot), "%s/iso13_bf857", pcBaseDir);
  (void)dm_fs_mkdir_p(acRoot, 0700);
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acRoot);
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == dm_db_exec(dm_db_init_handle(),
                            "CREATE TABLE dev_account_state ("
                            " id INTEGER PRIMARY KEY, account_name TEXT, group_key_ref TEXT,"
                            " avatar_json TEXT, enrolled INTEGER, enrolled_ms INTEGER,"
                            " updated_ms INTEGER);"
                            "INSERT INTO dev_account_state VALUES "
                            "(1,'alice@bf857.io','grp_legacy_bf857_v30','{}',1,1766600000000,"
                            "1766600000000);"));
  dm_db_close();
  dm_set_init_phase(DM_FALSE);

  memset(&stBoot, 0, sizeof(stBoot));
  CHECK(DM_OK == bf_acct_reg_boot_resolve(acRoot, &stBoot));
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", stBoot.acAccountDataDir);
  CHECK(DM_OK == dm_crypto_random(au8Kek, sizeof(au8Kek)));

  /* Locked boot: vault locked -> SQLite NOT wiped yet; unlock -> vault saves + wipes SQLite */
  CHECK(DM_OK == gate_acct_vault_init(acRoot));
  memset(&stSecH, 0, sizeof(stSecH));
  stSecH.pcDataDir = stBoot.acAccountDataDir;
  CHECK(DM_OK == bf_svc_sec_init(&stSecH));
  CHECK(0 == iso__stack_open(stBoot.acAccountDataDir, "dev_bf857"));
  CHECK(BF_SEC_E_VAULT_LOCKED == bf_cluster_account_vault_sync_on_unlock());
  CHECK(DM_OK == gate_acct_vault_unlock_kek(au8Kek, 1u));
  CHECK(DM_OK ==
        gate_acct_vault_activate_or_provision(stBoot.acActiveAccountID, stBoot.acAccountDataDir));
  CHECK(DM_OK == bf_cluster_account_vault_sync_on_unlock());
  CHECK(DM_OK == bf_cluster_lan_group_tag_get(acTag1, sizeof(acTag1)));
  CHECK(32u == strlen(acTag1));
  iso__stack_close();
  bf_svc_sec_fini();
  gate_acct_vault_fini();
  CHECK(0 == iso__assert_sqlite_group_ref(acDb, ""));

  /* Reboot: bf_biz_cluster_init auto-restores acGroupKeyRef from encrypted BFVA2-CRED keyring */
  CHECK(DM_OK == gate_acct_vault_init(acRoot));
  CHECK(DM_OK == gate_acct_vault_unlock_kek(au8Kek, 1u));
  CHECK(DM_OK == bf_svc_sec_init(&stSecH));
  CHECK(DM_OK ==
        gate_acct_vault_activate_or_provision(stBoot.acActiveAccountID, stBoot.acAccountDataDir));
  CHECK(0 == iso__stack_open(stBoot.acAccountDataDir, "dev_bf857"));
  CHECK(DM_OK == bf_cluster_account_get(&stAcct));
  CHECK(0 == strcmp(stAcct.acGroupKeyRef, "grp_legacy_bf857_v30"));
  CHECK(DM_OK == bf_cluster_lan_group_tag_get(acTag2, sizeof(acTag2)));
  CHECK(0 == strcmp(acTag1, acTag2));

  /* 13b: 6421 logout clears BFVA2-CRED before revoke_all; fresh 6421 login persists across reboot
   */
  bf_str_copy(acReq, sizeof(acReq), "{\"action\":\"logout\"}");
  memset(&stQr, 0, sizeof(stQr));
  CHECK(DM_OK == bf_cluster_enroll_rpc(DM_FRAME_F_SENSITIVE, acReq, strlen(acReq), &stQr));
  CHECK(DM_OK ==
        gate_acct_vault_activate_or_provision(stBoot.acActiveAccountID, stBoot.acAccountDataDir));
  CHECK(DM_NOT_FOUND == gate_acct_vault_get_active_group_ref(acRef, sizeof(acRef)));

  CHECK(DM_OK == iso__enroll_login("bob@bf857.io", "new-passphrase-bf857"));
  CHECK(DM_OK == bf_cluster_lan_group_tag_get(acTag1, sizeof(acTag1)));
  CHECK(32u == strlen(acTag1));
  iso__stack_close();
  bf_svc_sec_fini();
  gate_acct_vault_fini();
  CHECK(0 == iso__assert_sqlite_group_ref(acDb, ""));

  /* Reboot + Account B switch isolation */
  CHECK(DM_OK == bf_acct_reg_create(acRoot, "other@bf857.io", "", DM_FALSE, &stEntB));
  CHECK(DM_OK ==
        bf_acct_reg_resolve_account_dir(acRoot, stEntB.acAccountID, acDirB, sizeof(acDirB)));
  CHECK(DM_OK == gate_acct_vault_init(acRoot));
  CHECK(DM_OK == gate_acct_vault_unlock_kek(au8Kek, 1u));
  CHECK(DM_OK == bf_svc_sec_init(&stSecH));
  CHECK(DM_OK == gate_acct_vault_activate_or_provision(stEntB.acAccountID, acDirB));
  CHECK(DM_NOT_FOUND == gate_acct_vault_get_active_group_ref(acRef, sizeof(acRef)));
  CHECK(DM_OK ==
        gate_acct_vault_activate_or_provision(stBoot.acActiveAccountID, stBoot.acAccountDataDir));
  CHECK(0 == iso__stack_open(stBoot.acAccountDataDir, "dev_bf857"));
  CHECK(DM_OK == bf_cluster_lan_group_tag_get(acTag2, sizeof(acTag2)));
  CHECK(0 == strcmp(acTag1, acTag2));
  iso__stack_close();
  bf_svc_sec_fini();
  gate_acct_vault_fini();
  dm_crypto_zero(au8Kek, sizeof(au8Kek));
  return 0;
}

int main(void)
{
  char acTmp[256];
  char acBaseDir[384];
  size_t uTmpLen = sizeof(acTmp);
  size_t uLeaked = 0u;
  int iRc = 0;

  dm_set_loop_thread();
  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.i64WallMs = 1766600000000LL;
  g_stEnv.u64MonoMs = 10000u;

  memset(acTmp, 0, sizeof(acTmp));
  if ((0 != dm_os_tmpdir(acTmp, &uTmpLen)) || ('\0' == acTmp[0]))
  {
    bf_str_copy(acTmp, sizeof(acTmp), "/tmp");
  }
  for (size_t uI = 0u; '\0' != acTmp[uI]; uI++)
  {
    if ('\\' == acTmp[uI])
    {
      acTmp[uI] = '/';
    }
  }
  (void)snprintf(acBaseDir, sizeof(acBaseDir), "%s/bf836_iso_%u_%llu", acTmp,
                 (unsigned)dm_os_getpid(), (unsigned long long)bf_now_mono_ms());
  (void)dm_fs_mkdir_p(acBaseDir, 0700);

  /* Strictly isolate HOME / USERPROFILE / BOTFLOW_DATA_DIR (0 host pollution) */
  (void)dm_os_setenv("HOME", acBaseDir);
  (void)dm_os_setenv("USERPROFILE", acBaseDir);
  (void)dm_os_setenv("BOTFLOW_DATA_DIR", acBaseDir);

  if (0 == iRc)
    iRc = t_iso_01_v310_migration_dirty_wal_and_guest(acBaseDir);
  if (0 == iRc)
    iRc = t_iso_02_crash_recovery_mid_migration(acBaseDir);
  if (0 == iRc)
    iRc = t_iso_03_account_a_b_db_and_blob_isolation(acBaseDir);
  if (0 == iRc)
    iRc = t_iso_04_two_node_zero_cross_group_tag_sync(acBaseDir);
  if (0 == iRc)
    iRc = t_iso_05_logout_quiesce_and_unenrolled_deny(acBaseDir);
  if (0 == iRc)
    iRc = t_iso_06_inplace_login_overwrite_guard(acBaseDir);
  if (0 == iRc)
    iRc = t_iso_07_target_open_failure_exact_rollback(acBaseDir);
  if (0 == iRc)
    iRc = t_iso_08_deleting_tombstone_wipe_resume_and_last_account(acBaseDir);
  if (0 == iRc)
    iRc = t_iso_09_blob_peer_reset_and_afar_relay_routing(acBaseDir);
  if (0 == iRc)
    iRc = t_iso_10_multi_cycle_switch_and_zero_leak(acBaseDir);
  if (0 == iRc)
    iRc = t_iso_11_negative_security_checks(acBaseDir);
  if (0 == iRc)
    iRc = t_iso_12_zero_plaintext_group_key_ref_in_sqlite(acBaseDir);
  if (0 == iRc)
    iRc = t_iso_13_bf857_keyring_migration_reboot_enroll_logout(acBaseDir);

  if (0 != iRc)
  {
    dm_db_close();
    (void)dm_fs_rm_rf(acBaseDir);
    return iRc;
  }
  (void)dm_fs_rm_rf(acBaseDir);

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
    printf("[PASS] test_bf836_account_isolation (13/13 cases, 0B leak)\n");
  }
  return iRc;
}
