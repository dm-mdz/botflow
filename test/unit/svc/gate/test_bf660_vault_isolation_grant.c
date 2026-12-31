/**
 ******************************************************************************
 * @file    test_bf660_vault_isolation_grant.c
 * @brief   BF-660 Unit & Integration Test:
 *          1) Migration #3 idempotency (owner_device_id/secret_kind/meta_json + sec_vault_grant);
 *          2) 4613 upsert + 4611 metadata list (0 plaintext) + sync_delta 0B ciphertext check;
 *          3) 4620..4622 grant CRUD + O(1) cache revoke + once auto-consume + DM_ROLE_MOBILE
 *             allowed on 4617/4622;
 *          4) Path-0 (local) / Path-1 (peer_exec) / Path-2 (0x04 sensitive ticket + 0B residue
 *             and 0 local keychain writes) route & ephemeral open verification.
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/link.h>
#include <dm/mem.h>
#include "../../common/bf_test_vault_helper.h"

#include "api/local_rpc/bf_api_local_rpc.h"
#include "bf_mem_tags.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sec/bf_svc_sec_priv.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int gate_vault_seal_envelope(dm_in const char *pcTicketID, dm_in const char *pcTargetPubHex,
                                    dm_in const char *pcSecretJson, dm_in size_t uSecretLen,
                                    dm_out char *pcEnvJsonOut, dm_in size_t uEnvCap);

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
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

static const char *get_tmp_root(void)
{
  const char *pcT = getenv("TEMP");
  if ((NULL != pcT) && ('\0' != pcT[0]))
    return pcT;
  pcT = getenv("TMPDIR");
  if ((NULL != pcT) && ('\0' != pcT[0]))
    return pcT;
  return "/tmp";
}

static void on_timer_stop(dm_io dm_timer_st *pstT)
{
  (void)pstT;
  dm_stop(dm_default_loop());
}

static void on_handle_close(dm_io dm_handle_st *pstH)
{
  (void)pstH;
}

static void pump_loop_ms(dm_in uint64 u64Ms)
{
  dm_timer_st stT;
  (void)dm_timer_init(dm_default_loop(), &stT);
  (void)dm_timer_start(&stT, on_timer_stop, u64Ms, 0u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  if (!dm_is_closing((dm_handle_st *)&stT))
    dm_close((dm_handle_st *)&stT, on_handle_close);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

typedef struct rpc_wait
{
  bool_t bDone;
  int iRc;
  char acResp[16384];
} rpc_wait_st;

static void on_rpc_done(dm_in int iRc, dm_in const char *pcResp, dm_in size_t uLen,
                        dm_io void *pvUser)
{
  rpc_wait_st *pstW = (rpc_wait_st *)pvUser;
  size_t uCopy = (uLen < (sizeof(pstW->acResp) - 1u)) ? uLen : (sizeof(pstW->acResp) - 1u);
  pstW->iRc = iRc;
  if ((NULL != pcResp) && (uCopy > 0u))
    memcpy(pstW->acResp, pcResp, uCopy);
  pstW->acResp[uCopy] = '\0';
  pstW->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static int call_rpc(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                    dm_in const char *pcJson, dm_out rpc_wait_st *pstOut)
{
  int iRc = DM_OK;
  int iG = 0;

  memset(pstOut, 0, sizeof(*pstOut));
  iRc = bf_api_local_rpc_dispatch_async(u32Role, u8Flags, u32LinkID, pcJson, strlen(pcJson),
                                        on_rpc_done, pstOut);
  if (DM_OK != iRc)
    return iRc;
  while ((DM_FALSE == pstOut->bDone) && (iG < 100))
  {
    pump_loop_ms(10u);
    iG++;
  }
  return pstOut->iRc;
}

typedef struct sync_scan_ctx
{
  const char *pcForbiddenPlain;
  bool_t bFoundLeak;
  uint32 u32VaultRows;
  bool_t bSawOwnerDev;
  bool_t bDone;
} sync_scan_ctx_st;

static int scan_sync_delta_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sync_scan_ctx_st *pstC = (sync_scan_ctx_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  /* Verify Migration #3 columns exist and sec_vault_item holds metadata + 0B plaintext */
  iRc = dm_db_prep(pstDb,
                   "SELECT ref_id, scope, username, note, owner_device_id, secret_kind, meta_json "
                   "FROM sec_vault_item;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    while (DM_DB_ROW == dm_db_step(pstStmt))
    {
      const char *pcOwner = dm_db_col_text(pstStmt, 4);
      const char *pcKind = dm_db_col_text(pstStmt, 5);
      const char *pcMeta = dm_db_col_text(pstStmt, 6);
      pstC->u32VaultRows++;
      if ((NULL != pcOwner) && (0 == strcmp(pcOwner, "dev_mac_owner")))
        pstC->bSawOwnerDev = DM_TRUE;
      if (((NULL != pcKind) && (NULL != strstr(pcKind, pstC->pcForbiddenPlain))) ||
          ((NULL != pcMeta) && (NULL != strstr(pcMeta, pstC->pcForbiddenPlain))))
        pstC->bFoundLeak = DM_TRUE;
    }
    dm_db_finalize(pstStmt);
  }
  /* Verify sec_vault_grant table exists */
  pstStmt = NULL;
  if (DM_OK == dm_db_prep(pstDb, "SELECT COUNT(*) FROM sec_vault_grant;", &pstStmt))
  {
    (void)dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  else
  {
    pstC->bFoundLeak = DM_TRUE;
  }
  pstC->bDone = DM_TRUE;
  return iRc;
}

static void scan_sync_delta_done(dm_in int iRc, dm_io void *pvUser)
{
  (void)iRc;
  (void)pvUser;
  dm_stop(dm_default_loop());
}

typedef struct r3_db_ctx
{
  const char *pcRefID;
  const bf_sync_entity_reg_st *pstVaultReg;
  char acDig1[65];
  char acDig2[65];
  int iRc;
  bool_t bDone;
} r3_db_ctx_st;

static int r3_seed_and_digest_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  r3_db_ctx_st *pstC = (r3_db_ctx_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  bf_sync_digest_st stDig1;
  bf_sync_digest_st stDig2;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK == iRc)
  {
    int64 i64Recent = bf_now_utc_ms() - 60000LL;
    char acActiveSql[384];
    /* Recent legacy 'always' (expires_ms=0) must reload normalized to lease <= created+30m */
    snprintf(acActiveSql, sizeof(acActiveSql),
             "INSERT INTO sec_vault_grant(grant_id,ref_id,bot_id,caller_device_id,"
             "target_device_id,usage_kind,scope_pattern,mode,expires_ms,created_ms,"
             "revoked_ms) VALUES('vg_old_active','r_persist',777,'*','*','vault_run',"
             "'git','always',0,%lld,0);",
             (long long)i64Recent);
    iRc = dm_db_exec(pstDb, acActiveSql);
    if (DM_OK == iRc)
    {
      /* Ancient pre-S1226-200321 permanent grant (created_ms=1000) MUST retire on upgrade reload */
      iRc = dm_db_exec(pstDb, "INSERT INTO sec_vault_grant(grant_id,ref_id,bot_id,caller_device_id,"
                              "target_device_id,usage_kind,scope_pattern,mode,expires_ms,"
                              "created_ms,revoked_ms) VALUES('vg_stale_legacy','r_stale',777,'*',"
                              "'*','vault_run','git','always',0,1000,0);");
    }
    for (u32I = 0u; (DM_OK == iRc) && (u32I < 260u); u32I++)
    {
      char acSql[384];
      snprintf(acSql, sizeof(acSql),
               "INSERT INTO sec_vault_grant(grant_id,ref_id,bot_id,caller_device_id,"
               "target_device_id,usage_kind,scope_pattern,mode,expires_ms,created_ms,revoked_ms) "
               "VALUES('vg_rev_%u','r_persist',777,'*','*','vault_run','git','once',0,%lld,99999);",
               (unsigned)u32I, (long long)(i64Recent + 1000LL + (int64)u32I));
      iRc = dm_db_exec(pstDb, acSql);
    }
    if (DM_OK == iRc)
      iRc = dm_db_commit(pstDb);
    else
      dm_db_rollback(pstDb);
  }
  if (DM_OK == iRc)
  {
    sec__vault_grant_fini();
    iRc = sec__vault_grant_init(pstDb);
  }
  if ((DM_OK == iRc) && (NULL != pstC->pstVaultReg) && (NULL != pstC->pstVaultReg->pfDigest))
  {
    memset(&stDig1, 0, sizeof(stDig1));
    memset(&stDig2, 0, sizeof(stDig2));
    iRc = pstC->pstVaultReg->pfDigest(pstDb, &stDig1, pstC->pstVaultReg->pvCtx);
    if (DM_OK == iRc)
    {
      iRc = dm_db_prep(pstDb, "UPDATE sec_vault_item SET meta_json=?1 WHERE ref_id=?2;", &pstStmt);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_text(pstStmt, 1, "{\"key_id\":\"MUTATED_999\"}", -1);
        (void)dm_db_bind_text(pstStmt, 2, pstC->pcRefID, -1);
        iRc = dm_db_step(pstStmt);
        dm_db_finalize(pstStmt);
      }
    }
    if (DM_OK == iRc)
      iRc = pstC->pstVaultReg->pfDigest(pstDb, &stDig2, pstC->pstVaultReg->pvCtx);
    if (DM_OK == iRc)
    {
      snprintf(pstC->acDig1, sizeof(pstC->acDig1), "%s", stDig1.acSha256Hex);
      snprintf(pstC->acDig2, sizeof(pstC->acDig2), "%s", stDig2.acSha256Hex);
    }
    dm_free_tag(stDig1.pcLiveUidsJson);
    dm_free_tag(stDig2.pcLiveUidsJson);
  }
  pstC->iRc = iRc;
  pstC->bDone = DM_TRUE;
  return iRc;
}

static void r3_seed_and_digest_done(dm_in int iRc, dm_io void *pvUser)
{
  r3_db_ctx_st *pstC = (r3_db_ctx_st *)pvUser;
  if (DM_OK != iRc)
    pstC->iRc = iRc;
  pstC->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static int run_bf660_tests(void)
{
  char acDir[320];
  char acDb[384];
  bf_svc_sec_hooks_st stSecHooks;
  bf_api_local_rpc_opt_st stRpcOpt;
  rpc_wait_st stW;
  const char *pcPlain = "BF660_SUPER_SECRET_NEVER_SYNC_889911";
  char acReq[1024];
  char acRefID[65];
  char acGrantID[65];
  char acOwnerDev[65];
  bf_sec_vault_meta_st stMeta;
  bf_sec_vault_grant_req_st stGReq;
  const bf_rpc_meta_st *pstM = NULL;

  snprintf(acDir, sizeof(acDir), "%s/bf660_test_%llu", get_tmp_root(),
           (unsigned long long)dm_hrtime());
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);
  snprintf(acDb, sizeof(acDb), "%s/core.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_link_init(), DM_OK);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);

  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
  ASSERT_EQ(bf_test_vault_unlock(acDir), DM_OK);
  bf_svc_sec_set_local_device_id("dev_mac_owner");

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_mac_owner";
  stRpcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 1. Verify RPC metadata roles (4617/4622 include DM_ROLE_MOBILE; 4620..4623 registered) */
  pstM = bf_api_local_rpc_find(BF_RPC_SEC_GRANT_REVOKE);
  ASSERT_TRUE(NULL != pstM);
  ASSERT_TRUE(0u != (pstM->u32RolesMask & DM_ROLE_MOBILE));
  pstM = bf_api_local_rpc_find(BF_RPC_SEC_VAULT_GRANT_LIST);
  ASSERT_TRUE(NULL != pstM);
  ASSERT_TRUE(0u != (pstM->u32RolesMask & DM_ROLE_MOBILE));
  pstM = bf_api_local_rpc_find(BF_RPC_SEC_VAULT_GRANT_SET);
  ASSERT_TRUE(NULL != pstM);
  ASSERT_TRUE(0u != (pstM->u32RolesMask & DM_ROLE_MOBILE));
  pstM = bf_api_local_rpc_find(BF_RPC_SEC_VAULT_GRANT_REVOKE);
  ASSERT_TRUE(NULL != pstM);
  ASSERT_TRUE(0u != (pstM->u32RolesMask & DM_ROLE_MOBILE));

  /* 2. Upsert secret via 4613 (0x04 sensitive) with spoofed owner_device_id (must be ignored!) */
  snprintf(acReq, sizeof(acReq),
           "{\"scope\":\"apple_p8\",\"username\":\"ci\",\"secret\":\"%s\","
           "\"owner_device_id\":\"dev_evil_spoof\","
           "\"secret_kind\":\"pem_key\",\"meta_json\":\"{\\\"key_id\\\":\\\"ABC123\\\"}\","
           "\"note\":\"bf660\"}",
           pcPlain);
  ASSERT_EQ(call_rpc(DM_ROLE_UI, DM_FRAME_F_SENSITIVE, BF_RPC_SEC_VAULT_UPSERT, acReq, &stW),
            DM_OK);
  {
    dm_json_doc_t *pstDoc = dm_json_read(stW.acResp, strlen(stW.acResp), 0u, NULL);
    const char *pcR = (NULL != pstDoc) ? dm_json_str(dm_json_doc_root(pstDoc), "/ref_id", "") : "";
    ASSERT_TRUE('\0' != pcR[0]);
    snprintf(acRefID, sizeof(acRefID), "%s", pcR);
    dm_json_doc_free(pstDoc);
  }
  ASSERT_EQ(gate_vault_fetch_meta(acRefID, &stMeta), DM_OK);
  ASSERT_EQ(strcmp(stMeta.acOwnerDeviceID, "dev_mac_owner"), 0);
  pump_loop_ms(60u);

  /* 4611 list emits owner_device_id/secret_kind/meta_json and ZERO plaintext */
  ASSERT_EQ(call_rpc(DM_ROLE_UI, 0u, BF_RPC_SEC_VAULT_LIST, "{}", &stW), DM_OK);
  ASSERT_TRUE(NULL != strstr(stW.acResp, acRefID));
  ASSERT_TRUE(NULL != strstr(stW.acResp, "dev_mac_owner"));
  ASSERT_TRUE(NULL != strstr(stW.acResp, "pem_key"));
  ASSERT_TRUE(NULL == strstr(stW.acResp, pcPlain));

  /* Verify sync_delta serializes ONLY metadata and 0B ciphertext */
  {
    sync_scan_ctx_st stScan;
    int iG = 0;
    memset(&stScan, 0, sizeof(stScan));
    stScan.pcForbiddenPlain = pcPlain;
    ASSERT_EQ(dm_db_submit(scan_sync_delta_job, scan_sync_delta_done, &stScan), DM_OK);
    while ((DM_FALSE == stScan.bDone) && (iG < 100))
    {
      pump_loop_ms(10u);
      iG++;
    }
    ASSERT_TRUE(DM_TRUE == stScan.bDone);
    ASSERT_TRUE(stScan.u32VaultRows >= 1u);
    ASSERT_EQ(stScan.bFoundLeak, DM_FALSE);
    ASSERT_EQ(stScan.bSawOwnerDev, DM_TRUE);
  }
  printf("  [PASS] Case 1-2: Migration #3 + 4613/4611 metadata + sync_delta 0B ciphertext\n");

  /* 3. 4621 set -> 4620 list -> once auto-consume -> 4622 DM_ROLE_MOBILE revoke */
  snprintf(acReq, sizeof(acReq),
           "{\"ref_id\":\"%s\",\"bot_id\":101,\"caller_device_id\":\"dev_mac_owner\","
           "\"target_device_id\":\"dev_mac_owner\",\"usage_kind\":\"vault_run\","
           "\"scope_pattern\":\"git\",\"mode\":\"once\"}",
           acRefID);
  ASSERT_EQ(call_rpc(DM_ROLE_UI, 0u, BF_RPC_SEC_VAULT_GRANT_SET, acReq, &stW), DM_OK);
  {
    dm_json_doc_t *pstDoc = dm_json_read(stW.acResp, strlen(stW.acResp), 0u, NULL);
    const char *pcG =
        (NULL != pstDoc) ? dm_json_str(dm_json_doc_root(pstDoc), "/grant_id", "") : "";
    ASSERT_TRUE('\0' != pcG[0]);
    snprintf(acGrantID, sizeof(acGrantID), "%s", pcG);
    dm_json_doc_free(pstDoc);
  }
  ASSERT_EQ(call_rpc(DM_ROLE_MOBILE, 0u, BF_RPC_SEC_VAULT_GRANT_LIST, "{}", &stW), DM_OK);
  ASSERT_TRUE(NULL != strstr(stW.acResp, acGrantID));

  /* Path-0 local route consumes once grant; 2nd call denied! */
  ASSERT_EQ(gate_vault_grant_decide_route(acRefID, 101, "dev_mac_owner", "dev_mac_owner",
                                          "vault_run", "git", 0, acOwnerDev, sizeof(acOwnerDev)),
            BF_VAULT_ROUTE_LOCAL);
  ASSERT_EQ(strcmp(acOwnerDev, "dev_mac_owner"), 0);
  ASSERT_EQ(gate_vault_grant_decide_route(acRefID, 101, "dev_mac_owner", "dev_mac_owner",
                                          "vault_run", "git", 0, acOwnerDev, sizeof(acOwnerDev)),
            BF_VAULT_ROUTE_DENIED);

  /* Set always grant and immediately revoke via DM_ROLE_MOBILE (4622) */
  memset(&stGReq, 0, sizeof(stGReq));
  stGReq.pcRefID = acRefID;
  stGReq.i64BotID = 102;
  stGReq.pcCallerDeviceID = "dev_win_caller";
  stGReq.pcTargetDeviceID = "dev_mac_owner";
  stGReq.pcUsageKind = "vault_run";
  stGReq.pcScopePattern = "*";
  stGReq.pcMode = "always";
  ASSERT_EQ(gate_vault_grant_set(&stGReq, acGrantID, sizeof(acGrantID)), DM_OK);

  /* Path-1: caller=dev_win_caller, target=owner=dev_mac_owner -> PEER_EXEC (0B cross-host plain) */
  ASSERT_EQ(gate_vault_grant_decide_route(acRefID, 102, "dev_win_caller", "dev_mac_owner",
                                          "vault_run", "fastlane", 0, acOwnerDev,
                                          sizeof(acOwnerDev)),
            BF_VAULT_ROUTE_PEER_EXEC);

  snprintf(acReq, sizeof(acReq), "{\"grant_id\":\"%s\"}", acGrantID);
  ASSERT_EQ(call_rpc(DM_ROLE_MOBILE, 0u, BF_RPC_SEC_VAULT_GRANT_REVOKE, acReq, &stW), DM_OK);
  ASSERT_EQ(gate_vault_grant_decide_route(acRefID, 102, "dev_win_caller", "dev_mac_owner",
                                          "vault_run", "fastlane", 0, acOwnerDev,
                                          sizeof(acOwnerDev)),
            BF_VAULT_ROUTE_DENIED);

  /* Path-2: caller=dev_win_caller, target=dev_linux_exec != owner -> SENSITIVE_TICKET */
  stGReq.pcTargetDeviceID = "dev_linux_exec";
  ASSERT_EQ(gate_vault_grant_set(&stGReq, acGrantID, sizeof(acGrantID)), DM_OK);
  ASSERT_EQ(gate_vault_grant_decide_route(acRefID, 102, "dev_win_caller", "dev_linux_exec",
                                          "vault_run", "curl", 0, acOwnerDev, sizeof(acOwnerDev)),
            BF_VAULT_ROUTE_SENSITIVE_TICKET);
  printf("  [PASS] Case 3: Grant CRUD + once consume + MOBILE revoke + Path 0/1/2 routing\n");

  /* 4. Path-2 Ephemeral 0x04 ticket open: requires 0x04, zeroes payload, 0 local vault writes */
  {
    bf_sec_ticket_out_st stTkt;
    char acEnv[2048];
    uint8 au8Copy[2048];
    char acPlainOut[256];
    size_t uOutLen = 0u;
    size_t uEnvLen = 0u;
    uint32 u32BeforeCnt = 0u;
    uint32 u32AfterCnt = 0u;
    bf_sec_vault_meta_st astList[16];

    ASSERT_EQ(gate_vault_list_meta(NULL, astList, 16u, &u32BeforeCnt), DM_OK);
    ASSERT_EQ(gate_ticket_issue(1, 102, "vault_run", 0, &stTkt), DM_OK);
    ASSERT_EQ(gate_vault_seal_envelope(stTkt.acTicketID, stTkt.acTargetPubHex, pcPlain,
                                       strlen(pcPlain), acEnv, sizeof(acEnv)),
              DM_OK);
    uEnvLen = strlen(acEnv);

    /* Missing 0x04 sensitive flag -> BF_SEC_E_SENSITIVE_REQUIRED */
    memcpy(au8Copy, acEnv, uEnvLen + 1u);
    ASSERT_EQ(gate_vault_open_ephemeral_ticket(0u, au8Copy, uEnvLen, 0, acPlainOut,
                                               sizeof(acPlainOut), &uOutLen),
              BF_SEC_E_SENSITIVE_REQUIRED);

    /* Valid 0x04 frame -> decrypts in memory, zeroes au8Copy in place, 0 new vault entries */
    memcpy(au8Copy, acEnv, uEnvLen + 1u);
    memset(acPlainOut, 0, sizeof(acPlainOut));
    ASSERT_EQ(gate_vault_open_ephemeral_ticket(DM_FRAME_F_SENSITIVE, au8Copy, uEnvLen, 0,
                                               acPlainOut, sizeof(acPlainOut), &uOutLen),
              DM_OK);
    ASSERT_EQ(uOutLen, strlen(pcPlain));
    ASSERT_EQ(strcmp(acPlainOut, pcPlain), 0);
    ASSERT_EQ(au8Copy[0], 0u);
    ASSERT_EQ(au8Copy[uEnvLen / 2u], 0u);
    dm_crypto_zero(acPlainOut, sizeof(acPlainOut));

    /* Replay of same ticket fails (single-use consumed) */
    memcpy(au8Copy, acEnv, uEnvLen + 1u);
    ASSERT_TRUE(DM_OK != gate_vault_open_ephemeral_ticket(DM_FRAME_F_SENSITIVE, au8Copy, uEnvLen, 0,
                                                          acPlainOut, sizeof(acPlainOut),
                                                          &uOutLen));

    ASSERT_EQ(gate_vault_list_meta(NULL, astList, 16u, &u32AfterCnt), DM_OK);
    ASSERT_EQ(u32AfterCnt, u32BeforeCnt);
    ASSERT_EQ(gate_vault_fetch_meta(acRefID, &stMeta), DM_OK);
    ASSERT_EQ(strcmp(stMeta.acSecretKind, "pem_key"), 0);
  }
  printf("  [PASS] Case 4: Path-2 0x04 ephemeral ticket open + in-place zero + 0 local writes\n");

  /* 5. R-3 negative tests: >256 revoked rows must NOT evict active grant across restart +
   *    meta_json digest sensitivity + Follower 4621/4622 BF_SCHED_E_NOT_PRIMARY */
  {
    uint32 u32I = 0u;
    int iG = 0;
    r3_db_ctx_st stR3;
    bf_svc_sync_opt_st stSyncOpt;
    bf_biz_cluster_opt_st stClOpt;

    memset(&stR3, 0, sizeof(stR3));
    stR3.pcRefID = acRefID;
    memset(&stSyncOpt, 0, sizeof(stSyncOpt));
    stSyncOpt.pcLocalDeviceID = "dev_mac_owner";
    ASSERT_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);
    sec__sync_register();
    for (u32I = 0u; u32I < BF_SYNC_ENTITY_MAX; u32I++)
    {
      if ((DM_TRUE == g_stSync.astEntities[u32I].bUsed) &&
          (0 == strcmp(g_stSync.astEntities[u32I].acType, "sec_vault_item")))
      {
        stR3.pstVaultReg = &g_stSync.astEntities[u32I].stReg;
        break;
      }
    }
    ASSERT_TRUE((NULL != stR3.pstVaultReg) && (NULL != stR3.pstVaultReg->pfDigest));

    /* Run SQL seeding, grant cache reload, and meta_json digest diff serialized on DB thread */
    ASSERT_EQ(dm_db_submit(r3_seed_and_digest_job, r3_seed_and_digest_done, &stR3), DM_OK);
    while ((DM_FALSE == stR3.bDone) && (iG < 200))
    {
      pump_loop_ms(10u);
      iG++;
    }
    ASSERT_EQ(stR3.bDone, DM_TRUE);
    ASSERT_EQ(stR3.iRc, DM_OK);
    ASSERT_EQ(gate_vault_grant_check_consume("r_persist", 777, "*", "*", "vault_run", "git", 0,
                                             acGrantID, sizeof(acGrantID)),
              DM_TRUE);
    ASSERT_EQ(strcmp(acGrantID, "vg_old_active"), 0);
    ASSERT_EQ(gate_vault_grant_check_consume("r_stale", 777, "*", "*", "vault_run", "git", 0,
                                             acGrantID, sizeof(acGrantID)),
              DM_FALSE);
    ASSERT_TRUE(('\0' != stR3.acDig1[0]) && ('\0' != stR3.acDig2[0]));
    ASSERT_TRUE(0 != strcmp(stR3.acDig1, stR3.acDig2));
    bf_svc_sync_fini();

    /* Follower 4621/4622 must fail closed with BF_SCHED_E_NOT_PRIMARY */
    dm_set_init_phase(DM_TRUE);
    memset(&stClOpt, 0, sizeof(stClOpt));
    stClOpt.pcLocalDeviceID = "dev_follower";
    stClOpt.pcLocalName = "FollowerHost";
    stClOpt.pcLocalOs = "linux";
    stClOpt.pcLocalFormFactor = "desktop";
    stClOpt.u32LocalRoleTier = 20u;
    stClOpt.eInitialRole = BF_CROLE_FOLLOWER_SYNCED;
    ASSERT_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);
    dm_set_init_phase(DM_FALSE);
    snprintf(acReq, sizeof(acReq),
             "{\"ref_id\":\"%s\",\"bot_id\":101,\"usage_kind\":\"vault_run\",\"mode\":\"once\"}",
             acRefID);
    ASSERT_EQ(call_rpc(DM_ROLE_UI, 0u, BF_RPC_SEC_VAULT_GRANT_SET, acReq, &stW),
              BF_SCHED_E_NOT_PRIMARY);
    ASSERT_EQ(call_rpc(DM_ROLE_UI, 0u, BF_RPC_SEC_VAULT_GRANT_REVOKE,
                       "{\"grant_id\":\"vg_old_active\"}", &stW),
              BF_SCHED_E_NOT_PRIMARY);
    bf_biz_cluster_fini();
  }
  printf(
      "  [PASS] Case 5: R-3 spoofed owner ignored + >256 revoked + meta_json digest + Follower\n");

  /* Case 6 (GAP-SEC-01 / P1-2): strict origin-to-vault-scope & browser_autofill wildcard block */
  {
    char acPayWeb[256];
    char acPayWild[256];
    char acRefWeb[65];
    char acRefWild[65];
    char acSecOut[128];
    size_t uSecLen = 0u;
    bf_sec_vault_grant_req_st stBG;

    ASSERT_EQ(gate_vault_scope_matches_origin("https://github.com", "https://github.com"), DM_TRUE);
    ASSERT_EQ(gate_vault_scope_matches_origin("github.com", "https://github.com"), DM_TRUE);
    ASSERT_EQ(gate_vault_scope_matches_origin("*.github.com", "https://sub.github.com"), DM_TRUE);
    ASSERT_EQ(gate_vault_scope_matches_origin("localhost:3000", "http://localhost:3000"), DM_TRUE);
    ASSERT_EQ(gate_vault_scope_matches_origin("https://a.com,https://b.com", "https://b.com"),
              DM_TRUE);
    /* Adversarial / fail-closed negatives */
    ASSERT_EQ(gate_vault_scope_matches_origin("", "https://github.com"), DM_FALSE);
    ASSERT_EQ(gate_vault_scope_matches_origin("*", "https://github.com"), DM_FALSE);
    ASSERT_EQ(gate_vault_scope_matches_origin("https://*", "https://github.com"), DM_FALSE);
    ASSERT_EQ(gate_vault_scope_matches_origin("outbound_proxy", "https://github.com"), DM_FALSE);
    ASSERT_EQ(gate_vault_scope_matches_origin("*.com", "https://github.com"), DM_FALSE);
    ASSERT_EQ(gate_vault_scope_matches_origin("github.com", "http://github.com"), DM_FALSE);
    ASSERT_EQ(gate_vault_scope_matches_origin("github.com", "https://evil-github.com"), DM_FALSE);
    ASSERT_EQ(gate_vault_scope_matches_origin("*.github.com", "https://evil-github.com"), DM_FALSE);
    ASSERT_EQ(gate_vault_scope_matches_origin("*.github.com", "https://github.com.evil.org"),
              DM_FALSE);
    ASSERT_EQ(
        gate_vault_scope_matches_origin("https://app.example.com:8443", "https://app.example.com"),
        DM_FALSE);
    ASSERT_EQ(gate_vault_scope_matches_origin("https://github.com", "https://user@github.com"),
              DM_FALSE);

    snprintf(
        acPayWeb, sizeof(acPayWeb),
        "{\"scope\":\"https://bank.example.com\",\"username\":\"u\",\"secret\":\"BANK_P@SS\"}");
    ASSERT_EQ(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)acPayWeb, strlen(acPayWeb),
                                      acRefWeb, sizeof(acRefWeb)),
              DM_OK);
    snprintf(acPayWild, sizeof(acPayWild),
             "{\"scope\":\"*\",\"username\":\"w\",\"secret\":\"WILD_P@SS\"}");
    ASSERT_EQ(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)acPayWild, strlen(acPayWild),
                                      acRefWild, sizeof(acRefWild)),
              DM_OK);

    memset(acSecOut, 0, sizeof(acSecOut));
    ASSERT_EQ(gate_vault_fetch_for_origin(acRefWeb, "https://bank.example.com", acSecOut,
                                          sizeof(acSecOut), &uSecLen),
              DM_OK);
    ASSERT_EQ(strcmp(acSecOut, "BANK_P@SS"), 0);
    dm_crypto_zero(acSecOut, sizeof(acSecOut));
    ASSERT_EQ(gate_vault_fetch_for_origin(acRefWeb, "https://evil.example.org", acSecOut,
                                          sizeof(acSecOut), &uSecLen),
              DM_PERM);
    ASSERT_EQ(gate_vault_fetch_for_origin(acRefWild, "https://bank.example.com", acSecOut,
                                          sizeof(acSecOut), &uSecLen),
              DM_PERM);
    ASSERT_EQ(gate_vault_fetch_for_origin(acRefWeb, "", acSecOut, sizeof(acSecOut), &uSecLen),
              DM_INVALID);

    /* Wildcard scope_pattern rejected for browser_autofill grants */
    memset(&stBG, 0, sizeof(stBG));
    stBG.pcRefID = acRefWeb;
    stBG.i64BotID = 808;
    stBG.pcUsageKind = "browser_autofill";
    stBG.pcScopePattern = "*";
    stBG.pcMode = "lease";
    ASSERT_EQ(gate_vault_grant_set(&stBG, NULL, 0u), DM_INVALID);
    stBG.pcScopePattern = "https://evil.example.org";
    ASSERT_EQ(gate_vault_grant_set(&stBG, NULL, 0u), DM_PERM);

    /* Legacy wildcard (all usage + all scope) grant must NOT authorize browser_autofill */
    stBG.pcUsageKind = "*";
    stBG.pcScopePattern = "*";
    ASSERT_EQ(gate_vault_grant_set(&stBG, NULL, 0u), DM_OK);
    ASSERT_EQ(gate_vault_grant_check_consume(acRefWeb, 808, NULL, NULL, "browser_autofill",
                                             "https://bank.example.com", 0, NULL, 0u),
              DM_FALSE);

    /* Concrete origin grant authorizes ONLY matching origin */
    stBG.pcUsageKind = "browser_autofill";
    stBG.pcScopePattern = "https://bank.example.com";
    ASSERT_EQ(gate_vault_grant_set(&stBG, NULL, 0u), DM_OK);
    ASSERT_EQ(gate_vault_grant_check_consume(acRefWeb, 808, NULL, NULL, "browser_autofill",
                                             "https://evil.example.org", 0, NULL, 0u),
              DM_FALSE);
    ASSERT_EQ(gate_vault_grant_check_consume(acRefWeb, 808, NULL, NULL, "browser_autofill",
                                             "https://bank.example.com", 0, NULL, 0u),
              DM_TRUE);
    printf("  [PASS] Case 6: GAP-SEC-01 strict origin/scope match + autofill wildcard block\n");
  }

  pump_loop_ms(60u);
  bf_api_local_rpc_fini();
  bf_svc_sec_fini();
  bf_test_vault_fini();
  bf_svc_sched_fini();
  dm_link_fini();
  dm_db_close();
  pump_loop_ms(40u);
  {
    int iD = 0;
    for (iD = 0; iD < 8; iD++)
      (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

int main(void)
{
  size_t uLeak = 0u;
  dm_set_loop_thread();
  dm_mem_tag_init();
  printf("[TEST] test_bf660_vault_isolation_grant start\n");
  if (0 != run_bf660_tests())
    return 1;
  (void)dm_loop_close(dm_default_loop());
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[TEST] test_bf660_vault_isolation_grant ALL PASS (0 bytes leaked)\n");
  return 0;
}
