/**
 ******************************************************************************
 * @file    test_bf836_vault_kdf_sec.c
 * @brief   BF-836 T3-B2a Zero-Plaintext KDF / BFVA v2 Keyring / 0s-Grace Revocation /
 *          Push Session Reset Real-Core CTest (8 suites, 0 fake stubs, 0B leak).
 *          Redirects HOME / USERPROFILE / BOTFLOW_DATA_DIR into isolated temp dir.
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <stdio.h>
#include <string.h>

/* T3-B2a exports (bf_svc_gate_kdf.c / bf_svc_gate_acct_vault.c / vault / grant / policy / pending)
 */
extern int gate_kdf_pbkdf2_sha256(dm_in const uint8 *pu8Pass, dm_in size_t uPassLen,
                                  dm_in const uint8 *pu8Salt, dm_in size_t uSaltLen,
                                  dm_in uint32 u32Iters, dm_out uint8 *pu8Out,
                                  dm_in size_t uOutLen);
extern int gate_kdf_derive_root_kek(dm_in const char *pcPassphrase, dm_in const uint8 au8Salt[32],
                                    dm_in uint32 u32Iters,
                                    dm_out uint8 au8KekOut[DM_CRYPTO_AES256_KEY_LEN]);
extern bool_t gate_kdf_verify_passphrase(dm_in const char *pcPassphrase,
                                         dm_in const uint8 au8Salt[16], dm_in uint32 u32Iters,
                                         dm_in const uint8 au8Expected[DM_SHA256_DIGEST_SIZE]);

extern int gate_acct_vault_init(dm_in const char *pcRootDataDir);
extern void gate_acct_vault_fini(void);
extern int gate_acct_vault_unlock_kek(dm_in const uint8 au8Kek[DM_CRYPTO_AES256_KEY_LEN],
                                      dm_in uint16 u16Mode);
extern int gate_acct_vault_unlock_passphrase(dm_in const char *pcPassphrase, dm_in uint32 u32Iters);
extern void gate_acct_vault_lock(void);
extern bool_t gate_acct_vault_is_unlocked(void);
extern int gate_acct_vault_unlock_kek_encoded(dm_in const char *pcEncoded, dm_in uint16 u16Mode);
extern int gate_acct_vault_add(dm_in const char *pcAccountID, dm_in const uint8 au8GroupKey[32],
                               dm_in const char *pcRefreshKeyOpt,
                               dm_in const char *pcPassphraseOpt);
extern int gate_acct_vault_activate(dm_in const char *pcAccountID, dm_in const char *pcAcctDirOpt,
                                    dm_out uint8 au8GroupKeyOut[32], dm_out char *pcRefreshOut,
                                    dm_in size_t uRefreshCap);
extern int gate_acct_vault_activate_or_provision(dm_in const char *pcAccountID,
                                                 dm_in const char *pcAcctDirOpt);
typedef int (*gate_acct_vault_keep_fn)(const char *pcAcctID, void *pvUser);
extern int gate_acct_vault_begin_remove(dm_in const char *pcAccountID);
extern int gate_acct_vault_abort_remove(dm_in const char *pcAccountID);
extern int gate_acct_vault_finalize_remove(dm_in const char *pcAccountID,
                                           dm_in const char *pcAcctDirOpt);
extern int gate_acct_vault_remove(dm_in const char *pcAccountID, dm_in const char *pcAcctDirOpt);
extern int gate_acct_vault_reconcile_deleting_ex(gate_acct_vault_keep_fn pfShouldKeep, void *pvUser,
                                                 uint32 *pu32DoneOpt);
extern uint32 gate_acct_vault_reconcile_deleting(gate_acct_vault_keep_fn pfShouldKeep,
                                                 void *pvUser);
extern uint32 gate_acct_vault_sweep_deleting(void);
extern int gate_acct_vault_get_active_dek(dm_out char *pcAcctIDOut, dm_in size_t uAcctCap,
                                          dm_out uint8 au8DekOut[DM_CRYPTO_AES256_KEY_LEN]);
extern int gate_acct_vault_set_active_group_ref(dm_in const char *pcGroupRef);
extern int gate_acct_vault_get_active_group_ref(dm_out char *pcOut, dm_in size_t uCap);
extern uint32 gate_acct_vault_count(void);
extern void gate_acct_vault_revoke_all_on_switch(dm_in const char *pcReason);
extern uint32 gate_vault_tickets_purge_all(void);
extern uint32 gate_vault_grant_revoke_all(dm_in const char *pcReason);
extern uint32 gate_token_revoke_all_immediate(void);
extern uint32 gate_todo_cancel_all(dm_in const char *pcNote);

#define BF_PUSH_E_REPLAY_GAP_VAL (-202101)
#define BF_ACCT_HDR_LEN 96u
#define BF_ACCT_REC_FIXED 152u

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct env_guard
{
  bool_t bHadHome;
  bool_t bHadUserProfile;
  bool_t bHadDataDir;
  char acHome[512];
  char acUserProfile[512];
  char acDataDir[512];
} env_guard_st;

static void env_guard_enter(dm_out env_guard_st *pstG, dm_in const char *pcIsoRoot)
{
  size_t uLen = 0u;
  memset(pstG, 0, sizeof(*pstG));

  uLen = sizeof(pstG->acHome);
  if (0 == dm_os_getenv("HOME", pstG->acHome, &uLen))
    pstG->bHadHome = DM_TRUE;
  uLen = sizeof(pstG->acUserProfile);
  if (0 == dm_os_getenv("USERPROFILE", pstG->acUserProfile, &uLen))
    pstG->bHadUserProfile = DM_TRUE;
  uLen = sizeof(pstG->acDataDir);
  if (0 == dm_os_getenv("BOTFLOW_DATA_DIR", pstG->acDataDir, &uLen))
    pstG->bHadDataDir = DM_TRUE;

  (void)dm_os_setenv("HOME", pcIsoRoot);
  (void)dm_os_setenv("USERPROFILE", pcIsoRoot);
  (void)dm_os_setenv("BOTFLOW_DATA_DIR", pcIsoRoot);
}

static void env_guard_leave(dm_in const env_guard_st *pstG)
{
  if (DM_TRUE == pstG->bHadHome)
    (void)dm_os_setenv("HOME", pstG->acHome);
  else
    (void)dm_os_unsetenv("HOME");
  if (DM_TRUE == pstG->bHadUserProfile)
    (void)dm_os_setenv("USERPROFILE", pstG->acUserProfile);
  else
    (void)dm_os_unsetenv("USERPROFILE");
  if (DM_TRUE == pstG->bHadDataDir)
    (void)dm_os_setenv("BOTFLOW_DATA_DIR", pstG->acDataDir);
  else
    (void)dm_os_unsetenv("BOTFLOW_DATA_DIR");
}

static void drain_loop(void)
{
  int i = 0;
  for (i = 0; i < 32; i++)
  {
    if (0 == dm_run(dm_default_loop(), DM_RUN_NOWAIT))
      break;
  }
}

static bool_t file_exists(dm_in const char *pcPath)
{
  dm_fs_st stFs;
  bool_t bOk = DM_FALSE;
  memset(&stFs, 0, sizeof(stFs));
  if (0 == dm_fs_stat(NULL, &stFs, pcPath, NULL))
    bOk = DM_TRUE;
  dm_fs_req_cleanup(&stFs);
  return bOk;
}

static bool_t file_contains_bytes(dm_in const char *pcPath, dm_in const uint8 *pu8Needle,
                                  dm_in size_t uNeedleLen)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uI = 0u;
  bool_t bFound = DM_FALSE;

  if ((NULL == pcPath) || (NULL == pu8Needle) || (0u == uNeedleLen))
    return DM_FALSE;
  if (DM_OK != dm_fs_read_file(pcPath, 0u, &pcBuf, &uLen))
    return DM_FALSE;
  if (uLen >= uNeedleLen)
  {
    for (uI = 0u; uI <= (uLen - uNeedleLen); uI++)
    {
      if (0 == memcmp(pcBuf + uI, pu8Needle, uNeedleLen))
      {
        bFound = DM_TRUE;
        break;
      }
    }
  }
  dm_free(pcBuf);
  return bFound;
}

/* Suite 1: RFC 6070 PBKDF2-HMAC-SHA256 vectors + 600,000 iteration root KEK enforcement */
static int case_1_pbkdf2_rfc6070_and_600k_iters(void)
{
  static const uint8 s_au8ExpC1[32] = {0x12, 0x0f, 0xb6, 0xcf, 0xfc, 0xf8, 0xb3, 0x2c,
                                       0x43, 0xe7, 0x22, 0x52, 0x56, 0xc4, 0xf8, 0x37,
                                       0xa8, 0x65, 0x48, 0xc9, 0x2c, 0xcc, 0x35, 0x48,
                                       0x08, 0x05, 0x98, 0x7c, 0xb7, 0x0b, 0xe1, 0x7b};
  static const uint8 s_au8ExpC2[32] = {0xae, 0x4d, 0x0c, 0x95, 0xaf, 0x6b, 0x46, 0xd3,
                                       0x2d, 0x0a, 0xdf, 0xf9, 0x28, 0xf0, 0x6d, 0xd0,
                                       0x2a, 0x30, 0x3f, 0x8e, 0xf3, 0xc2, 0x51, 0xdf,
                                       0xd6, 0xe2, 0xd8, 0x5a, 0x95, 0x47, 0x4c, 0x43};
  static const uint8 s_au8ExpC4096[32] = {0xc5, 0xe4, 0x78, 0xd5, 0x92, 0x88, 0xc8, 0x41,
                                          0xaa, 0x53, 0x0d, 0xb6, 0x84, 0x5c, 0x4c, 0x8d,
                                          0x96, 0x28, 0x93, 0xa0, 0x01, 0xce, 0x4e, 0x11,
                                          0xa4, 0x96, 0x38, 0x73, 0xaa, 0x98, 0x13, 0x4a};
  uint8 au8Out[32];
  uint8 au8Salt32[32];
  uint8 au8Kek1[32];
  uint8 au8Kek2[32];

  CHECK(DM_OK == gate_kdf_pbkdf2_sha256((const uint8 *)"password", 8u, (const uint8 *)"salt", 4u,
                                        1u, au8Out, 32u));
  CHECK(DM_TRUE == dm_crypto_const_eq(au8Out, s_au8ExpC1, 32u));

  CHECK(DM_OK == gate_kdf_pbkdf2_sha256((const uint8 *)"password", 8u, (const uint8 *)"salt", 4u,
                                        2u, au8Out, 32u));
  CHECK(DM_TRUE == dm_crypto_const_eq(au8Out, s_au8ExpC2, 32u));

  CHECK(DM_OK == gate_kdf_pbkdf2_sha256((const uint8 *)"password", 8u, (const uint8 *)"salt", 4u,
                                        4096u, au8Out, 32u));
  CHECK(DM_TRUE == dm_crypto_const_eq(au8Out, s_au8ExpC4096, 32u));

  /* Production Root KEK enforces >= 600,000 iterations */
  memset(au8Salt32, 0xA5, sizeof(au8Salt32));
  CHECK(DM_INVALID == gate_kdf_derive_root_kek("StrongPass!836", au8Salt32, 599999u, au8Kek1));
  CHECK(DM_OK == gate_kdf_derive_root_kek("StrongPass!836", au8Salt32, 600000u, au8Kek1));
  CHECK(DM_OK == gate_kdf_derive_root_kek("StrongPass!836", au8Salt32, 600000u, au8Kek2));
  CHECK(DM_TRUE == dm_crypto_const_eq(au8Kek1, au8Kek2, 32u));

  /* Passphrase verification constant-time positive & negative */
  CHECK(DM_OK == gate_kdf_pbkdf2_sha256((const uint8 *)"VerifyMe#836", 12u, au8Salt32, 16u, 1000u,
                                        au8Out, 32u));
  CHECK(DM_TRUE == gate_kdf_verify_passphrase("VerifyMe#836", au8Salt32, 1000u, au8Out));
  CHECK(DM_FALSE == gate_kdf_verify_passphrase("WrongPass#836", au8Salt32, 1000u, au8Out));

  dm_crypto_zero(au8Out, sizeof(au8Out));
  dm_crypto_zero(au8Kek1, sizeof(au8Kek1));
  dm_crypto_zero(au8Kek2, sizeof(au8Kek2));
  printf("  [PASS] Case 1: PBKDF2-HMAC-SHA256 RFC6070 vectors + >=600k iters enforcement\n");
  return 0;
}

/* Suite 2-5: Zero-plaintext BFVA v2 + BFVS v2, wrong Root KEK, AAD DEK-swap, single-active-DEK */
static int case_2_to_5_bfva_zero_plaintext_aad_and_switch(dm_in const char *pcRoot)
{
  char acAcctADir[576], acAcctBDir[576], acDbA[600];
  char acKeyring[600], acVaultA[600], acVaultB[600], acLegacyKey[600], acLegacyIso[600];
  uint8 au8RootKek[32], au8WrongKek[32], au8GrpA[32], au8GrpB[32], au8GotGrp[32], au8Dek[32];
  char acGotRef[128], acActiveID[40], acRefA[65], acRefB[65], acFetched[128];
  uint8 au8Pay[256];
  size_t uLen = 0u;
  bf_svc_sec_hooks_st stHooks;
  const char *pcSecA = "{\"secret\":\"SuperSecretAcctA#9001\",\"scope\":\"acctA.api\"}";
  const char *pcSecB = "{\"secret\":\"SuperSecretAcctB#7002\",\"scope\":\"acctB.api\"}";

  (void)snprintf(acAcctADir, sizeof(acAcctADir), "%s/accounts/acct_aaaaaaaaaaaaaaaa", pcRoot);
  (void)snprintf(acAcctBDir, sizeof(acAcctBDir), "%s/accounts/acct_bbbbbbbbbbbbbbbb", pcRoot);
  (void)snprintf(acDbA, sizeof(acDbA), "%s/botflow.db", acAcctADir);
  (void)snprintf(acKeyring, sizeof(acKeyring), "%s/accounts/keyring.bfva", pcRoot);
  (void)snprintf(acVaultA, sizeof(acVaultA), "%s/vault.bfvs", acAcctADir);
  (void)snprintf(acVaultB, sizeof(acVaultB), "%s/vault.bfvs", acAcctBDir);
  (void)snprintf(acLegacyKey, sizeof(acLegacyKey), "%s/.vault_master.key", acAcctADir);
  (void)snprintf(acLegacyIso, sizeof(acLegacyIso), "%s/isolated_secrets", acAcctADir);
  CHECK(DM_OK == dm_fs_mkdir_p(acAcctADir, 0700));
  CHECK(DM_OK == dm_fs_mkdir_p(acAcctBDir, 0700));

  CHECK(DM_OK == dm_crypto_random(au8RootKek, 32u));
  CHECK(DM_OK == dm_crypto_random(au8WrongKek, 32u));
  memcpy(au8GrpA, "GROUP_KEY_ACCOUNT_A_PLAIN_32BYTE", 32u);
  memcpy(au8GrpB, "GROUP_KEY_ACCOUNT_B_PLAIN_32BYTE", 32u);

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDbA));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  CHECK(DM_OK == bf_svc_push_init(NULL));
  CHECK(DM_OK == gate_acct_vault_init(pcRoot));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acAcctADir;
  stHooks.bIsolatedSecrets = DM_TRUE;
  CHECK(DM_OK == bf_svc_sec_init(&stHooks));
  dm_set_init_phase(DM_FALSE);

  /* Case 3a: Before unlocking Root KEK, vault write MUST fail closed (no acDataDir fallback!) */
  memcpy(au8Pay, pcSecA, strlen(pcSecA));
  CHECK(BF_SEC_E_VAULT_LOCKED == gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, au8Pay,
                                                         strlen(pcSecA), acRefA, sizeof(acRefA)));
  CHECK(DM_FALSE == file_exists(acLegacyKey));
  CHECK(DM_FALSE == file_exists(acLegacyIso));

  /* Unlock Mode A Root KEK, add Account A & B, mount A and write Secret A */
  CHECK(DM_OK == gate_acct_vault_unlock_kek(au8RootKek, 1u));
  CHECK(DM_OK == gate_acct_vault_add("acct_aaaaaaaaaaaaaaaa", au8GrpA, "REFRESH_TOKEN_A_9988",
                                     "PassphraseAcctA!"));
  CHECK(DM_OK == gate_acct_vault_add("acct_bbbbbbbbbbbbbbbb", au8GrpB, "REFRESH_TOKEN_B_7766",
                                     "PassphraseAcctB!"));
  CHECK(2u == gate_acct_vault_count());

  CHECK(DM_OK == gate_acct_vault_activate("acct_aaaaaaaaaaaaaaaa", acAcctADir, au8GotGrp, acGotRef,
                                          sizeof(acGotRef)));
  CHECK(DM_TRUE == dm_crypto_const_eq(au8GotGrp, au8GrpA, 32u));
  CHECK(0 == strcmp(acGotRef, "REFRESH_TOKEN_A_9988"));
  memcpy(au8Pay, pcSecA, strlen(pcSecA));
  CHECK(DM_OK == gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, au8Pay, strlen(pcSecA), acRefA,
                                         sizeof(acRefA)));

  /* Single-active-DEK switch A -> B: A unloaded/zeroed, B mounted & written */
  CHECK(DM_OK == gate_acct_vault_activate("acct_bbbbbbbbbbbbbbbb", acAcctBDir, au8GotGrp, acGotRef,
                                          sizeof(acGotRef)));
  CHECK(DM_TRUE == dm_crypto_const_eq(au8GotGrp, au8GrpB, 32u));
  CHECK(0 == strcmp(acGotRef, "REFRESH_TOKEN_B_7766"));
  CHECK(DM_OK == gate_acct_vault_get_active_dek(acActiveID, sizeof(acActiveID), au8Dek));
  CHECK(0 == strcmp(acActiveID, "acct_bbbbbbbbbbbbbbbb"));
  CHECK(DM_NOT_FOUND == gate_vault_fetch_for_fill(acRefA, acFetched, sizeof(acFetched), &uLen));

  memcpy(au8Pay, pcSecB, strlen(pcSecB));
  CHECK(DM_OK == gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, au8Pay, strlen(pcSecB), acRefB,
                                         sizeof(acRefB)));
  CHECK(DM_OK == gate_vault_fetch_for_fill(acRefB, acFetched, sizeof(acFetched), &uLen));
  CHECK(0 == strcmp(acFetched, "SuperSecretAcctB#7002"));
  dm_crypto_zero(acFetched, sizeof(acFetched));

  /* Switch back B -> A: A reloads from encrypted vault.bfvs, B absent */
  CHECK(DM_OK == gate_acct_vault_activate("acct_aaaaaaaaaaaaaaaa", acAcctADir, NULL, NULL, 0u));
  CHECK(DM_OK == gate_vault_fetch_for_fill(acRefA, acFetched, sizeof(acFetched), &uLen));
  CHECK(0 == strcmp(acFetched, "SuperSecretAcctA#9001"));
  CHECK(DM_NOT_FOUND == gate_vault_fetch_for_fill(acRefB, acFetched, sizeof(acFetched), &uLen));
  dm_crypto_zero(acFetched, sizeof(acFetched));

  /* Case 2: Raw disk byte scan — ZERO plaintext anywhere on disk + NO legacy key files */
  CHECK(DM_TRUE == file_exists(acKeyring));
  CHECK(DM_TRUE == file_exists(acVaultA));
  CHECK(DM_TRUE == file_exists(acVaultB));
  CHECK(DM_FALSE == file_exists(acLegacyKey));
  CHECK(DM_FALSE == file_exists(acLegacyIso));
  CHECK(DM_FALSE == file_contains_bytes(acKeyring, au8GrpA, 32u));
  CHECK(DM_FALSE == file_contains_bytes(acKeyring, au8GrpB, 32u));
  CHECK(DM_FALSE == file_contains_bytes(acKeyring, (const uint8 *)"REFRESH_TOKEN_A_9988", 20u));
  CHECK(DM_FALSE == file_contains_bytes(acKeyring, (const uint8 *)"PassphraseAcctA!", 16u));
  CHECK(DM_FALSE == file_contains_bytes(acVaultA, (const uint8 *)"SuperSecretAcctA#9001", 21u));
  CHECK(DM_FALSE == file_contains_bytes(acVaultB, (const uint8 *)"SuperSecretAcctB#7002", 21u));
  CHECK(DM_FALSE == file_contains_bytes(acDbA, (const uint8 *)"SuperSecretAcctA#9001", 21u));

  /* Case 3b: Wrong Root KEK rejected immediately with BF_SEC_E_VAULT_LOCKED */
  gate_acct_vault_lock();
  CHECK(DM_FALSE == gate_acct_vault_is_unlocked());
  CHECK(BF_SEC_E_VAULT_LOCKED == gate_acct_vault_unlock_kek(au8WrongKek, 1u));
  CHECK(DM_FALSE == gate_acct_vault_is_unlocked());
  CHECK(DM_OK == gate_acct_vault_unlock_kek(au8RootKek, 1u));

  /* Case 4: AAD DEK-swap tamper test — swap A's DEK ciphertext/tag into B's record */
  {
    char *pcRaw = NULL;
    size_t uRawLen = 0u;
    size_t uRecA = BF_ACCT_HDR_LEN;
    size_t uCredALen = 0u;
    size_t uRecB = 0u;
    uint8 au8SavedDekB[12u + 32u + 16u];

    CHECK(DM_OK == dm_fs_read_file(acKeyring, 0u, &pcRaw, &uRawLen));
    uCredALen =
        dm_frame_rd32((const uint8 *)pcRaw + uRecA + 36u + 4u + 16u + 12u + 32u + 16u + 12u);
    uRecB = uRecA + BF_ACCT_REC_FIXED + uCredALen;
    CHECK((uRecB + BF_ACCT_REC_FIXED) <= uRawLen);

    /* Copy A's (dek_nonce|dek_ct|dek_tag) over B's slot -> AAD mismatch MUST fail */
    memcpy(au8SavedDekB, pcRaw + uRecB + 56u, sizeof(au8SavedDekB));
    memcpy(pcRaw + uRecB + 56u, pcRaw + uRecA + 56u, sizeof(au8SavedDekB));
    CHECK(DM_OK == dm_fs_write_atomic(acKeyring, pcRaw, uRawLen, 0600));

    gate_acct_vault_fini();
    CHECK(DM_OK == gate_acct_vault_init(pcRoot));
    CHECK(DM_OK == gate_acct_vault_unlock_kek(au8RootKek, 1u));
    CHECK(DM_CRYPTO_AUTH ==
          gate_acct_vault_activate("acct_bbbbbbbbbbbbbbbb", acAcctBDir, NULL, NULL, 0u));

    /* Restore untampered keyring for subsequent suites */
    memcpy(pcRaw + uRecB + 56u, au8SavedDekB, sizeof(au8SavedDekB));
    CHECK(DM_OK == dm_fs_write_atomic(acKeyring, pcRaw, uRawLen, 0600));
    dm_free(pcRaw);
  }

  bf_svc_sec_fini();
  gate_acct_vault_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  drain_loop();
  dm_crypto_zero(au8RootKek, sizeof(au8RootKek));
  dm_crypto_zero(au8WrongKek, sizeof(au8WrongKek));
  dm_crypto_zero(au8Dek, sizeof(au8Dek));
  printf("  [PASS] Cases 2-5: BFVA v2 + BFVS v2 0-plaintext, locked fail-closed, AAD DEK-swap, "
         "single-DEK switch\n");
  return 0;
}

typedef struct todo_reply_cap
{
  uint32 u32CancelCount;
} todo_reply_cap_st;

static void on_todo_reply_cap(dm_in uint32 u32ReplyLinkID, dm_in const char *pcTodoID,
                              dm_in const char *pcAction, dm_in const char *pcAnswerJson,
                              dm_io void *pvUser)
{
  todo_reply_cap_st *pstC = (todo_reply_cap_st *)pvUser;
  (void)u32ReplyLinkID;
  (void)pcTodoID;
  (void)pcAnswerJson;
  if ((NULL != pstC) && (NULL != pcAction) && (0 == strcmp(pcAction, "cancelled")))
    pstC->u32CancelCount++;
}

/* Suite 6 & 7: 0s-grace revocation (grants/todos/tickets/tokens) + push reset REPLAY_GAP */
static int case_6_and_7_zero_grace_revocation_and_push_reset(dm_in const char *pcRoot)
{
  char acDir[576], acDb[600], acRefID[65], acGrantID[65], acTodoID[65],
      acTok[BF_SEC_TOKEN_LEN + 1u];
  uint8 au8Kek[32], au8Grp[32], au8Pay[256];
  bf_svc_sec_hooks_st stHooks;
  bf_sec_vault_grant_req_st stGReq;
  bf_sec_todo_req_st stTReq;
  bf_sec_todo_item_st astTodos[8];
  bf_sec_ticket_out_st stTkt;
  bf_sec_token_info_st stTokInfo;
  todo_reply_cap_st stReplyCap;
  uint32 u32Cnt = 0u, u32Pending = 0u, u32Replayed = 0u;
  uint64 u64OldEpoch = 0u, u64OldSeq = 0u;
  bool_t bNeedSnap = DM_FALSE;
  const char *pcSec = "{\"secret\":\"LeaseSecret#4620\",\"scope\":\"lease.test\"}";

  (void)snprintf(acDir, sizeof(acDir), "%s/accounts/acct_cccccccccccccccc", pcRoot);
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);
  CHECK(DM_OK == dm_fs_mkdir_p(acDir, 0700));
  CHECK(DM_OK == dm_crypto_random(au8Kek, 32u));
  CHECK(DM_OK == dm_crypto_random(au8Grp, 32u));

  memset(&stReplyCap, 0, sizeof(stReplyCap));
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  CHECK(DM_OK == bf_svc_push_init(NULL));
  CHECK(DM_OK == gate_acct_vault_init(pcRoot));
  CHECK(DM_OK == gate_acct_vault_unlock_kek(au8Kek, 3u));
  CHECK(DM_OK == gate_acct_vault_add("acct_cccccccccccccccc", au8Grp, NULL, NULL));

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acDir;
  stHooks.bIsolatedSecrets = DM_FALSE;
  stHooks.pfTodoReply = on_todo_reply_cap;
  stHooks.pvUser = &stReplyCap;
  CHECK(DM_OK == bf_svc_sec_init(&stHooks));
  CHECK(DM_OK == gate_acct_vault_activate("acct_cccccccccccccccc", acDir, NULL, NULL, 0u));
  dm_set_init_phase(DM_FALSE);

  /* Seed secret, 30m vault lease (4620), pending todo (4609), X25519 ticket (4618), MCP token */
  memcpy(au8Pay, pcSec, strlen(pcSec));
  CHECK(DM_OK == gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, au8Pay, strlen(pcSec), acRefID,
                                         sizeof(acRefID)));

  memset(&stGReq, 0, sizeof(stGReq));
  stGReq.pcRefID = acRefID;
  stGReq.i64BotID = 101;
  stGReq.pcUsageKind = "vault_run";
  stGReq.pcScopePattern = "*";
  stGReq.pcMode = "lease";
  CHECK(DM_OK == gate_vault_grant_set(&stGReq, acGrantID, sizeof(acGrantID)));
  CHECK(BF_VAULT_ROUTE_LOCAL ==
        gate_vault_grant_decide_route(acRefID, 101, NULL, NULL, "vault_run", "git", 0, NULL, 0u));

  memset(&stTReq, 0, sizeof(stTReq));
  stTReq.eKind = BF_SEC_TODO_MCP_TOOL;
  stTReq.i64ProjID = 1;
  stTReq.i64BotID = 101;
  stTReq.pcTitle = "Approve tool";
  stTReq.u32ReplyLinkID = BF_SEC_REPLY_LINK_MCP_INTERACTION;
  CHECK(DM_OK == gate_todo_open(&stTReq, acTodoID, sizeof(acTodoID)));

  CHECK(DM_OK == gate_ticket_issue(1, 101, "sec.fill", 1000000LL, &stTkt));
  CHECK(DM_OK == gate_token_issue(1, 101, acTok, sizeof(acTok)));
  CHECK(DM_OK == gate_token_verify(acTok, &stTokInfo));

  /* Push 3 reliable events under Account C */
  CHECK(DM_OK == push_emit(2u, "k1", "{\"ev\":1}", 8u));
  CHECK(DM_OK == push_emit(2u, "k2", "{\"ev\":2}", 8u));
  CHECK(DM_OK == push_emit(2u, "k3", "{\"ev\":3}", 8u));
  u64OldEpoch = push_get_boot_epoch();
  u64OldSeq = push_get_global_seq();
  CHECK(3u == u64OldSeq);

  /* Trigger 0s-grace switch revocation + push session reset */
  gate_acct_vault_revoke_all_on_switch("account_switch");
  bf_svc_push_reset_account_session();
  drain_loop();

  /* Verify 0s-grace revocation across ALL 5 security surfaces */
  CHECK(BF_VAULT_ROUTE_DENIED ==
        gate_vault_grant_decide_route(acRefID, 101, NULL, NULL, "vault_run", "git", 0, NULL, 0u));
  CHECK(DM_OK == gate_todo_list(0, "pending", astTodos, 8u, &u32Cnt));
  CHECK(0u == u32Cnt);
  CHECK(stReplyCap.u32CancelCount >= 1u);
  CHECK(0u == gate_vault_tickets_purge_all());
  CHECK(BF_SEC_E_BAD_TOKEN == gate_token_verify(acTok, &stTokInfo));

  /* Verify Push session reset forces REPLAY_GAP & boot_epoch advance */
  CHECK(push_get_boot_epoch() > u64OldEpoch);
  CHECK(push_get_global_seq() >= (u64OldSeq + 4096u));
  CHECK(DM_OK == push_check_replay_range(u64OldSeq, &bNeedSnap, &u32Pending));
  CHECK(DM_TRUE == bNeedSnap);
  CHECK(0u == u32Pending);
  CHECK(BF_PUSH_E_REPLAY_GAP_VAL == push_replay_since(10u, u64OldSeq, &u32Replayed));
  CHECK(0u == u32Replayed);

  bf_svc_sec_fini();
  gate_acct_vault_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  drain_loop();
  dm_crypto_zero(au8Kek, sizeof(au8Kek));
  dm_crypto_zero(au8Grp, sizeof(au8Grp));
  printf(
      "  [PASS] Cases 6-7: 0s-grace grant/todo/ticket/token revocation + push reset REPLAY_GAP\n");
  return 0;
}

/* Suite 8: Mode B PBKDF2 unlock + DEK crypto-erasure + 0x00 fsync wipe + DELETING boot sweep */
static int case_8_crypto_erasure_and_deleting_tombstone_recovery(dm_in const char *pcRoot)
{
  char acDirA[576], acDirB[576], acVaultA[600], acVaultB[600], acRef[65];
  uint8 au8GrpA[32], au8GrpB[32], au8Pay[128];
  bf_svc_sec_hooks_st stHooks;
  const char *pcSec = "{\"secret\":\"EraseMeNow#999\",\"scope\":\"wipe.test\"}";

  (void)snprintf(acDirA, sizeof(acDirA), "%s/accounts/acct_1111111111111111", pcRoot);
  (void)snprintf(acDirB, sizeof(acDirB), "%s/accounts/acct_2222222222222222", pcRoot);
  (void)snprintf(acVaultA, sizeof(acVaultA), "%s/vault.bfvs", acDirA);
  (void)snprintf(acVaultB, sizeof(acVaultB), "%s/vault.bfvs", acDirB);
  CHECK(DM_OK == dm_fs_mkdir_p(acDirA, 0700));
  CHECK(DM_OK == dm_fs_mkdir_p(acDirB, 0700));
  CHECK(DM_OK == dm_crypto_random(au8GrpA, 32u));
  CHECK(DM_OK == dm_crypto_random(au8GrpB, 32u));

  CHECK(DM_OK == gate_acct_vault_init(pcRoot));
  CHECK(DM_OK == gate_acct_vault_unlock_passphrase("HeadlessMaster#836", 600000u));
  CHECK(DM_OK == gate_acct_vault_add("acct_1111111111111111", au8GrpA, NULL, NULL));
  CHECK(DM_OK == gate_acct_vault_add("acct_2222222222222222", au8GrpB, NULL, NULL));

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acDirA;
  CHECK(DM_OK == bf_svc_sec_init(&stHooks));
  CHECK(DM_OK == gate_acct_vault_activate("acct_1111111111111111", acDirA, NULL, NULL, 0u));
  memcpy(au8Pay, pcSec, strlen(pcSec));
  CHECK(DM_OK ==
        gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, au8Pay, strlen(pcSec), acRef, sizeof(acRef)));
  CHECK(DM_TRUE == file_exists(acVaultA));

  CHECK(DM_OK == gate_acct_vault_activate("acct_2222222222222222", acDirB, NULL, NULL, 0u));
  memcpy(au8Pay, pcSec, strlen(pcSec));
  CHECK(DM_OK ==
        gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, au8Pay, strlen(pcSec), acRef, sizeof(acRef)));
  CHECK(DM_TRUE == file_exists(acVaultB));

  /* Full remove of Account 1: crypto-erasure + 0x00 fsync unlink of vault.bfvs */
  CHECK(DM_OK == gate_acct_vault_remove("acct_1111111111111111", acDirA));
  CHECK(DM_FALSE == file_exists(acVaultA));
  CHECK(1u == gate_acct_vault_count());
  CHECK(DM_NOT_FOUND == gate_acct_vault_activate("acct_1111111111111111", acDirA, NULL, NULL, 0u));

  /* Simulate power loss right after Phase 1 DELETING tombstone on Account 2 */
  CHECK(DM_OK == gate_acct_vault_begin_remove("acct_2222222222222222"));
  CHECK(DM_NOT_FOUND == gate_acct_vault_activate("acct_2222222222222222", acDirB, NULL, NULL, 0u));
  bf_svc_sec_fini();
  gate_acct_vault_fini();

  /* Next boot: wrong passphrase rejected, right passphrase unlocks & sweeps DELETING tombstone */
  CHECK(DM_OK == gate_acct_vault_init(pcRoot));
  CHECK(BF_SEC_E_VAULT_LOCKED == gate_acct_vault_unlock_passphrase("WrongMaster#836", 600000u));
  CHECK(DM_OK == gate_acct_vault_unlock_passphrase("HeadlessMaster#836", 600000u));
  CHECK(1u == gate_acct_vault_sweep_deleting());
  CHECK(0u == gate_acct_vault_count());
  CHECK(DM_FALSE == file_exists(acVaultB));

  gate_acct_vault_fini();
  dm_crypto_zero(au8GrpA, sizeof(au8GrpA));
  dm_crypto_zero(au8GrpB, sizeof(au8GrpB));
  printf("  [PASS] Case 8: Mode B PBKDF2 600k + crypto-erasure + DELETING tombstone recovery\n");
  return 0;
}

static int test__keep_matching_cb(const char *pcAcctID, void *pvUser)
{
  const char *pcWant = (const char *)pvUser;
  return ((NULL != pcAcctID) && (NULL != pcWant) && (0 == strcmp(pcAcctID, pcWant))) ? 1 : 0;
}

static int test__unavailable_cb(const char *pcAcctID, void *pvUser)
{
  ((void)pcAcctID, (void)pvUser);
  return DM_IO;
}

/* Suite 9 (R2-D): two-phase begin/abort/finalize + 2nd-write failure + reconcile rollback/wipe */
static int case_9_two_phase_vault_prepare_abort_finalize_reconcile(dm_in const char *pcRoot)
{
  char acDirC[576], acDirD[576], acVaultC[600], acVaultD[600];
  char acKr[600], acBlocker[640], acRefC[65], acRefD[65], acAct[40], acPlain[256];
  char *pcSavedKr = NULL;
  size_t uSavedLen = 0u, uPlainLen = 0u;
  uint8 au8Kek[32], au8GrpC[32], au8GrpD[32], au8Pay[128];
  bf_svc_sec_hooks_st stHooks;
  const char *pcSecC = "{\"secret\":\"KeepSecretC#836\",\"scope\":\"r2d.c\"}";
  const char *pcSecD = "{\"secret\":\"WipeSecretD#836\",\"scope\":\"r2d.d\"}";
  int iRc = DM_OK;

  (void)snprintf(acDirC, sizeof(acDirC), "%s/accounts/acct_3333333333333333", pcRoot);
  (void)snprintf(acDirD, sizeof(acDirD), "%s/accounts/acct_4444444444444444", pcRoot);
  (void)snprintf(acVaultC, sizeof(acVaultC), "%s/vault.bfvs", acDirC);
  (void)snprintf(acVaultD, sizeof(acVaultD), "%s/vault.bfvs", acDirD);
  (void)snprintf(acKr, sizeof(acKr), "%s/accounts/keyring.bfva", pcRoot);
  (void)snprintf(acBlocker, sizeof(acBlocker), "%s/blocker", acKr);
  CHECK(DM_OK == dm_fs_mkdir_p(acDirC, 0700));
  CHECK(DM_OK == dm_fs_mkdir_p(acDirD, 0700));
  CHECK(DM_OK == dm_crypto_random(au8Kek, 32u));
  CHECK(DM_OK == dm_crypto_random(au8GrpC, 32u));
  CHECK(DM_OK == dm_crypto_random(au8GrpD, 32u));

  CHECK(DM_OK == gate_acct_vault_init(pcRoot));
  CHECK(DM_OK == gate_acct_vault_unlock_kek(au8Kek, 1u));
  CHECK(DM_OK == gate_acct_vault_add("acct_3333333333333333", au8GrpC, NULL, NULL));
  CHECK(DM_OK == gate_acct_vault_add("acct_4444444444444444", au8GrpD, NULL, NULL));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acDirC;
  CHECK(DM_OK == bf_svc_sec_init(&stHooks));
  CHECK(DM_OK == gate_acct_vault_activate("acct_4444444444444444", acDirD, NULL, NULL, 0u));
  memcpy(au8Pay, pcSecD, strlen(pcSecD));
  CHECK(DM_OK == gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, au8Pay, strlen(pcSecD), acRefD,
                                         sizeof(acRefD)));
  CHECK(DM_OK == gate_acct_vault_activate("acct_3333333333333333", acDirC, NULL, NULL, 0u));
  memcpy(au8Pay, pcSecC, strlen(pcSecC));
  CHECK(DM_OK == gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, au8Pay, strlen(pcSecC), acRefC,
                                         sizeof(acRefC)));

  /* 9a: begin_remove persists DELETING ONLY (active DEK & vault.bfvs intact; idempotent + abort) */
  CHECK(DM_OK == gate_acct_vault_begin_remove("acct_3333333333333333"));
  CHECK(DM_OK == gate_acct_vault_begin_remove("acct_3333333333333333"));
  CHECK(DM_OK == gate_acct_vault_get_active_dek(acAct, sizeof(acAct), NULL));
  CHECK(0 == strcmp(acAct, "acct_3333333333333333"));
  CHECK(DM_TRUE == file_exists(acVaultC));
  CHECK(DM_OK == gate_vault_fetch_for_fill(acRefC, acPlain, sizeof(acPlain), &uPlainLen));
  CHECK(0 == strcmp(acPlain, "KeepSecretC#836"));
  CHECK(DM_OK == gate_acct_vault_abort_remove("acct_3333333333333333"));

  /* 9b: Pre-commit crash (DELETING in keyring, keep_cb=DM_TRUE) -> reconcile restores ACTIVE */
  CHECK(DM_OK == gate_acct_vault_begin_remove("acct_3333333333333333"));
  bf_svc_sec_fini();
  gate_acct_vault_fini();
  CHECK(DM_OK == gate_acct_vault_init(pcRoot));
  CHECK(DM_OK == gate_acct_vault_unlock_kek(au8Kek, 1u));
  CHECK(0u == gate_acct_vault_reconcile_deleting(test__keep_matching_cb, "acct_3333333333333333"));
  CHECK(DM_TRUE == file_exists(acVaultC));
  gate_acct_vault_fini();
  CHECK(DM_OK == gate_acct_vault_init(pcRoot));
  CHECK(DM_OK == gate_acct_vault_unlock_kek(au8Kek, 1u));
  CHECK(DM_OK == bf_svc_sec_init(&stHooks));
  CHECK(DM_OK == gate_acct_vault_activate("acct_3333333333333333", acDirC, NULL, NULL, 0u));
  CHECK(DM_OK == gate_vault_fetch_for_fill(acRefC, acPlain, sizeof(acPlain), &uPlainLen));
  CHECK(0 == strcmp(acPlain, "KeepSecretC#836"));

  /* 9b-2 (QA R4): UNAVAILABLE preserves DELETING + vault file & blocks activate_or_provision */
  CHECK(DM_OK == gate_acct_vault_begin_remove("acct_3333333333333333"));
  bf_svc_sec_fini();
  gate_acct_vault_fini();
  CHECK(DM_OK == gate_acct_vault_init(pcRoot));
  CHECK(DM_OK == gate_acct_vault_unlock_kek(au8Kek, 1u));
  {
    uint32 u32Done = 99u;
    CHECK(DM_IO == gate_acct_vault_reconcile_deleting_ex(test__unavailable_cb, NULL, &u32Done));
    CHECK(0u == u32Done);
    CHECK(DM_TRUE == file_exists(acVaultC));
    CHECK(2u == gate_acct_vault_count());
    CHECK(DM_BUSY == gate_acct_vault_activate_or_provision("acct_3333333333333333", acDirC));
    CHECK(DM_TRUE == file_exists(acVaultC));
    /* Once registry becomes readable and decides KEEP (>0), original DEK/secret recover intact */
    CHECK(DM_OK == gate_acct_vault_reconcile_deleting_ex(test__keep_matching_cb,
                                                         "acct_3333333333333333", &u32Done));
    CHECK(0u == u32Done);
  }
  CHECK(DM_OK == bf_svc_sec_init(&stHooks));
  CHECK(DM_OK == gate_acct_vault_activate_or_provision("acct_3333333333333333", acDirC));
  CHECK(DM_OK == gate_vault_fetch_for_fill(acRefC, acPlain, sizeof(acPlain), &uPlainLen));
  CHECK(0 == strcmp(acPlain, "KeepSecretC#836"));

  /* 9c: 2nd keyring write failure in finalize_remove keeps DELETING w/o unmount/wipe */
  CHECK(DM_OK == gate_acct_vault_begin_remove("acct_3333333333333333"));
  CHECK(DM_OK == gate_acct_vault_begin_remove("acct_4444444444444444"));
  CHECK(DM_OK == dm_fs_read_file(acKr, 0u, &pcSavedKr, &uSavedLen));
  CHECK(DM_OK == dm_fs_rm_rf(acKr));
  CHECK(DM_OK == dm_fs_mkdir_p(acBlocker, 0700));
  iRc = gate_acct_vault_finalize_remove("acct_3333333333333333", acDirC);
  CHECK((DM_IO == iRc) || (DM_PERM == iRc));
  CHECK(DM_OK == gate_acct_vault_get_active_dek(acAct, sizeof(acAct), NULL));
  CHECK(0 == strcmp(acAct, "acct_3333333333333333"));
  CHECK(DM_TRUE == file_exists(acVaultC));
  CHECK(2u == gate_acct_vault_count());

  /* Restore post-Step-1 keyring: direct retry finalizes C; reboot reconcile finalizes D once */
  CHECK(DM_OK == dm_fs_rm_rf(acKr));
  CHECK(DM_OK == dm_fs_write_atomic(acKr, pcSavedKr, uSavedLen, 0600));
  dm_free(pcSavedKr);
  CHECK(DM_OK == gate_acct_vault_finalize_remove("acct_3333333333333333", acDirC));
  CHECK(BF_SEC_E_VAULT_LOCKED == gate_acct_vault_get_active_dek(acAct, sizeof(acAct), NULL));
  CHECK(DM_FALSE == file_exists(acVaultC));
  CHECK(1u == gate_acct_vault_count());

  bf_svc_sec_fini();
  gate_acct_vault_fini();
  CHECK(DM_OK == gate_acct_vault_init(pcRoot));
  CHECK(DM_OK == gate_acct_vault_unlock_kek(au8Kek, 1u));
  CHECK(1u == gate_acct_vault_reconcile_deleting(test__keep_matching_cb, "acct_none"));
  CHECK(DM_FALSE == file_exists(acVaultD));
  CHECK(0u == gate_acct_vault_count());
  CHECK(0u == gate_acct_vault_reconcile_deleting(test__keep_matching_cb, "acct_none"));

  gate_acct_vault_fini();
  dm_crypto_zero(au8Kek, sizeof(au8Kek));
  dm_crypto_zero(au8GrpC, sizeof(au8GrpC));
  dm_crypto_zero(au8GrpD, sizeof(au8GrpD));
  printf("  [PASS] Case 9 (R2-D): two-phase begin/abort/finalize, 2nd-write fail & reconcile\n");
  return 0;
}

static int case_10_bf881_hex_and_base64_kek_unlock(dm_in const char *pcRoot)
{
  const char *pcHex = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  const char *pcB64 = "ASNFZ4mrze8BI0VniavN7wEjRWeJq83vASNFZ4mrze8=";
  const char *pcWrongB64 = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=";
  bf_svc_sec_hooks_st stHooks;
  uint8 au8Grp[32], au8Out[32];
  char acDir[576];

  (void)snprintf(acDir, sizeof(acDir), "%s/accounts/acct_8811111111111111", pcRoot);
  CHECK(DM_OK == dm_fs_mkdir_p(acDir, 0700));
  memcpy(au8Grp, "BF881_KEK_B64_HEX_EQUIV_32BYTES!", 32u);

  CHECK(DM_OK == gate_acct_vault_init(pcRoot));
  CHECK(DM_INVALID == gate_acct_vault_unlock_kek_encoded(NULL, 1u));
  CHECK(DM_INVALID == gate_acct_vault_unlock_kek_encoded("short", 1u));
  CHECK(DM_INVALID ==
        gate_acct_vault_unlock_kek_encoded("ASNFZ4mrze8BI0VniavN7wEjRWeJq83vASNFZ4mrze9=", 1u));
  CHECK(DM_OK == gate_acct_vault_unlock_kek_encoded(pcHex, 1u));
  CHECK(DM_OK == gate_acct_vault_add("acct_8811111111111111", au8Grp, NULL, NULL));
  gate_acct_vault_fini();

  /* Reopen & unlock with Base64 encoding of the exact same 32B KEK */
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acDir;
  CHECK(DM_OK == bf_svc_sec_init(&stHooks));
  CHECK(DM_OK == gate_acct_vault_init(pcRoot));
  CHECK(BF_SEC_E_VAULT_LOCKED == gate_acct_vault_unlock_kek_encoded(pcWrongB64, 1u));
  CHECK(DM_OK == gate_acct_vault_unlock_kek_encoded(pcB64, 1u));
  CHECK(DM_OK == gate_acct_vault_activate("acct_8811111111111111", acDir, au8Out, NULL, 0u));
  CHECK(DM_TRUE == dm_crypto_const_eq(au8Out, au8Grp, 32u));
  bf_svc_sec_fini();
  gate_acct_vault_fini();
  dm_crypto_zero(au8Grp, sizeof(au8Grp));
  dm_crypto_zero(au8Out, sizeof(au8Out));
  printf("  [PASS] Case 10 (BF-881): hex & Base64 KEK encoded unlock equivalence & validation\n");
  return 0;
}

/* Suite 11 (BF-857): Encrypted BFVA2-CRED group_key_ref set/get, nonce freshness, rollback & iso */
static int case_11_bf857_encrypted_group_ref_keyring(dm_in const char *pcRoot)
{
  char acDirA[576], acDirB[576], acKr[600], acBlocker[640], acOut[128];
  char *pcRaw1 = NULL, *pcRaw2 = NULL, *pcSaved = NULL;
  size_t uLen1 = 0u, uLen2 = 0u, uSavedLen = 0u;
  uint8 au8Kek[32], au8GrpA[32], au8GrpB[32], au8GotGrp[32];
  bf_svc_sec_hooks_st stHooks;
  bf_sec_vault_meta_st astMeta[4];
  uint32 u32MetaCnt = 99u;
  int iRc = DM_OK;

  (void)snprintf(acDirA, sizeof(acDirA), "%s/accounts/acct_5555555555555555", pcRoot);
  (void)snprintf(acDirB, sizeof(acDirB), "%s/accounts/acct_6666666666666666", pcRoot);
  (void)snprintf(acKr, sizeof(acKr), "%s/accounts/keyring.bfva", pcRoot);
  (void)snprintf(acBlocker, sizeof(acBlocker), "%s/blocker", acKr);
  CHECK(DM_OK == dm_fs_mkdir_p(acDirA, 0700));
  CHECK(DM_OK == dm_fs_mkdir_p(acDirB, 0700));
  CHECK(DM_OK == dm_crypto_random(au8Kek, 32u));
  memcpy(au8GrpA, "BF857_PRESERVED_GRP_A_32BYTES_01", 32u);
  memcpy(au8GrpB, "BF857_PRESERVED_GRP_B_32BYTES_02", 32u);

  CHECK(DM_OK == gate_acct_vault_init(pcRoot));
  CHECK(BF_SEC_E_VAULT_LOCKED == gate_acct_vault_set_active_group_ref("grp_locked"));
  CHECK(BF_SEC_E_VAULT_LOCKED == gate_acct_vault_get_active_group_ref(acOut, sizeof(acOut)));

  CHECK(DM_OK == gate_acct_vault_unlock_kek(au8Kek, 1u));
  CHECK(DM_OK == gate_acct_vault_add("acct_5555555555555555", au8GrpA, NULL, NULL));
  CHECK(DM_OK == gate_acct_vault_add("acct_6666666666666666", au8GrpB, NULL, NULL));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acDirA;
  CHECK(DM_OK == bf_svc_sec_init(&stHooks));
  CHECK(DM_OK == gate_acct_vault_activate("acct_5555555555555555", acDirA, NULL, NULL, 0u));

  /* Empty initially -> DM_NOT_FOUND; set -> persists encrypted w/ fresh nonce & 0 vault.list leak
   */
  CHECK(DM_NOT_FOUND == gate_acct_vault_get_active_group_ref(acOut, sizeof(acOut)));
  CHECK(DM_OK == gate_acct_vault_set_active_group_ref("grp_bf857_acctA_secret"));
  CHECK(DM_OK == gate_acct_vault_get_active_group_ref(acOut, sizeof(acOut)));
  CHECK(0 == strcmp(acOut, "grp_bf857_acctA_secret"));
  CHECK(DM_FALSE == file_contains_bytes(acKr, (const uint8 *)"grp_bf857_acctA_secret", 22u));
  CHECK(DM_OK == gate_vault_list_meta(NULL, astMeta, 4u, &u32MetaCnt));
  CHECK(0u == u32MetaCnt);

  /* Fresh 12B nonce on re-write produces distinct ciphertext bytes */
  CHECK(DM_OK == dm_fs_read_file(acKr, 0u, &pcRaw1, &uLen1));
  CHECK(DM_OK == gate_acct_vault_set_active_group_ref("grp_bf857_acctA_secret"));
  CHECK(DM_OK == dm_fs_read_file(acKr, 0u, &pcRaw2, &uLen2));
  CHECK((uLen1 == uLen2) && (0 != memcmp(pcRaw1, pcRaw2, uLen1)));
  dm_free(pcRaw1);
  dm_free(pcRaw2);

  /* Persist failure rolls back in-memory record cleanly */
  CHECK(DM_OK == dm_fs_read_file(acKr, 0u, &pcSaved, &uSavedLen));
  CHECK(DM_OK == dm_fs_rm_rf(acKr));
  CHECK(DM_OK == dm_fs_mkdir_p(acBlocker, 0700));
  iRc = gate_acct_vault_set_active_group_ref("grp_should_rollback");
  CHECK((DM_IO == iRc) || (DM_PERM == iRc));
  CHECK(DM_OK == gate_acct_vault_get_active_group_ref(acOut, sizeof(acOut)));
  CHECK(0 == strcmp(acOut, "grp_bf857_acctA_secret"));
  CHECK(DM_OK == dm_fs_rm_rf(acKr));
  CHECK(DM_OK == dm_fs_write_atomic(acKr, pcSaved, uSavedLen, 0600));
  dm_free(pcSaved);

  /* Account B isolation + au8Plain[0..31] preservation across reload + clear("") */
  CHECK(DM_OK == gate_acct_vault_activate("acct_6666666666666666", acDirB, NULL, NULL, 0u));
  CHECK(DM_NOT_FOUND == gate_acct_vault_get_active_group_ref(acOut, sizeof(acOut)));
  CHECK(DM_OK == gate_acct_vault_set_active_group_ref("grp_bf857_acctB_only"));

  bf_svc_sec_fini();
  gate_acct_vault_fini();
  CHECK(DM_OK == gate_acct_vault_init(pcRoot));
  CHECK(DM_OK == gate_acct_vault_unlock_kek(au8Kek, 1u));
  CHECK(DM_OK == bf_svc_sec_init(&stHooks));
  CHECK(DM_OK == gate_acct_vault_activate("acct_5555555555555555", acDirA, au8GotGrp, NULL, 0u));
  CHECK(DM_TRUE == dm_crypto_const_eq(au8GotGrp, au8GrpA, 32u));
  CHECK(DM_OK == gate_acct_vault_get_active_group_ref(acOut, sizeof(acOut)));
  CHECK(0 == strcmp(acOut, "grp_bf857_acctA_secret"));
  CHECK(DM_OK == gate_acct_vault_set_active_group_ref(""));
  CHECK(DM_NOT_FOUND == gate_acct_vault_get_active_group_ref(acOut, sizeof(acOut)));
  CHECK(DM_OK == gate_acct_vault_activate("acct_6666666666666666", acDirB, au8GotGrp, NULL, 0u));
  CHECK(DM_TRUE == dm_crypto_const_eq(au8GotGrp, au8GrpB, 32u));
  CHECK(DM_OK == gate_acct_vault_get_active_group_ref(acOut, sizeof(acOut)));
  CHECK(0 == strcmp(acOut, "grp_bf857_acctB_only"));

  bf_svc_sec_fini();
  gate_acct_vault_fini();
  dm_crypto_zero(au8Kek, sizeof(au8Kek));
  dm_crypto_zero(au8GrpA, sizeof(au8GrpA));
  dm_crypto_zero(au8GrpB, sizeof(au8GrpB));
  dm_crypto_zero(au8GotGrp, sizeof(au8GotGrp));
  printf(
      "  [PASS] Case 11 (BF-857): encrypted BFVA2-CRED group_ref set/get, nonce, rollback & iso\n");
  return 0;
}

int main(void)
{
  char acTmp[256], acRoot1[384], acRoot2[384], acRoot3[384], acRoot4[384], acRoot5[384],
      acRoot6[384];
  size_t uTmpLen = sizeof(acTmp);
  uint8 au8Rand[4];
  env_guard_st stEnv;
  size_t uLeak = 0u;
  int iRc = 0;

  dm_mem_tag_init();
  dm_set_loop_thread();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  memset(acTmp, 0, sizeof(acTmp));
  if ((0 != dm_os_tmpdir(acTmp, &uTmpLen)) || ('\0' == acTmp[0]))
    bf_str_copy(acTmp, sizeof(acTmp), "/tmp");
  memset(au8Rand, 0, sizeof(au8Rand));
  (void)dm_crypto_random(au8Rand, sizeof(au8Rand));
  (void)snprintf(acRoot1, sizeof(acRoot1), "%s/bf836_b2a_r1_%u_%02x%02x%02x%02x", acTmp,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  (void)snprintf(acRoot2, sizeof(acRoot2), "%s_r2", acRoot1);
  (void)snprintf(acRoot3, sizeof(acRoot3), "%s_r3", acRoot1);
  (void)snprintf(acRoot4, sizeof(acRoot4), "%s_r4", acRoot1);
  (void)snprintf(acRoot5, sizeof(acRoot5), "%s_r5", acRoot1);
  (void)snprintf(acRoot6, sizeof(acRoot6), "%s_r6", acRoot1);
  (void)dm_fs_mkdir_p(acRoot1, 0700);
  (void)dm_fs_mkdir_p(acRoot2, 0700);
  (void)dm_fs_mkdir_p(acRoot3, 0700);
  (void)dm_fs_mkdir_p(acRoot4, 0700);
  (void)dm_fs_mkdir_p(acRoot5, 0700);
  (void)dm_fs_mkdir_p(acRoot6, 0700);
  env_guard_enter(&stEnv, acRoot1);

  printf("[test_bf836_vault_kdf_sec] starting 11 security suites...\n");
  if (0 == iRc)
    iRc = case_1_pbkdf2_rfc6070_and_600k_iters();
  if (0 == iRc)
    iRc = case_2_to_5_bfva_zero_plaintext_aad_and_switch(acRoot1);
  if (0 == iRc)
    iRc = case_6_and_7_zero_grace_revocation_and_push_reset(acRoot2);
  if (0 == iRc)
    iRc = case_8_crypto_erasure_and_deleting_tombstone_recovery(acRoot3);
  if (0 == iRc)
    iRc = case_9_two_phase_vault_prepare_abort_finalize_reconcile(acRoot4);
  if (0 == iRc)
    iRc = case_10_bf881_hex_and_base64_kek_unlock(acRoot5);
  if (0 == iRc)
    iRc = case_11_bf857_encrypted_group_ref_keyring(acRoot6);

  env_guard_leave(&stEnv);
  (void)dm_fs_rm_rf(acRoot1);
  (void)dm_fs_rm_rf(acRoot2);
  (void)dm_fs_rm_rf(acRoot3);
  (void)dm_fs_rm_rf(acRoot4);
  (void)dm_fs_rm_rf(acRoot5);
  (void)dm_fs_rm_rf(acRoot6);

  drain_loop();
  (void)dm_loop_close(dm_default_loop());
  uLeak = dm_mem_leaked_bytes();
  if ((0 == iRc) && (0u != uLeak))
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak: %zu bytes\n", uLeak);
    iRc = 1;
  }
  if (0 == iRc)
    printf("[PASS] test_bf836_vault_kdf_sec (11/11 suites, leaked_bytes=0)\n");
  return iRc;
}
