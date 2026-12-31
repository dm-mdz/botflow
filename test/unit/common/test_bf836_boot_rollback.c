/**
 ******************************************************************************
 * @file    test_bf836_boot_rollback.c
 * @brief   BF-836 T3-B0b L1 CTest: --vault-kek-env scrub & unlock, legacy
 *          v3.1.0 WAL-truncate migration boot resolve, corrupt-B ROLLBACK_A
 *          preserving untouched Account A, DELETING tombstone resume + switch
 *          commit, and BF_CLI_EXIT_ACCOUNT_SWITCH (42) exit code path.
 ******************************************************************************
 */

#include "bf_mem_tags.h"
#include "biz/cluster/bf_biz_account_reg.h"
#include "common/bf_common_util.h"
#include "main_hooks.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/link.h>
#include <dm/mem.h>
#include <sqlite3.h>

extern int bf_api_local_rpc_dispatch(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                     dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                     dm_in size_t uReqLen, dm_out bf_api_rpc_resp_st *pstRespOut);
extern void bf_api_local_rpc_resp_free(dm_io bf_api_rpc_resp_st *pstResp);
extern int gate_acct_vault_begin_remove(const char *pcAcct);
extern int gate_acct_vault_remove(const char *pcAcct, const char *pcDirOpt);

#include <stdio.h>
#include <stdlib.h>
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

#define ASSERT_EQ_INT(a, b)                                                                        \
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

#define ASSERT_EQ_STR(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    const char *_sa = (a);                                                                         \
    const char *_sb = (b);                                                                         \
    if ((NULL == _sa) || (NULL == _sb) || (0 != strcmp(_sa, _sb)))                                 \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: '%s' != '%s'\n", __FILE__, __LINE__,                          \
              (NULL != _sa) ? _sa : "(null)", (NULL != _sb) ? _sb : "(null)");                     \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define TEST_TMP_DIR_MAX 16u
#define TEST_TMP_DIR_CAP 384u

static char s_aacTmpDirs[TEST_TMP_DIR_MAX][TEST_TMP_DIR_CAP];
static size_t s_uTmpDirCount = 0u;
static bool_t s_bTmpCleanupRegistered = DM_FALSE;

static void test__cleanup_all_tmp_dirs(void)
{
  size_t uIdx = 0u;

  for (uIdx = 0u; uIdx < s_uTmpDirCount; uIdx++)
  {
    if (('\0' != s_aacTmpDirs[uIdx][0]) && (NULL != strstr(s_aacTmpDirs[uIdx], "bf836_b0b_")))
    {
      (void)dm_fs_rm_rf(s_aacTmpDirs[uIdx]);
    }
  }
}

static void test__make_tmp_dir(const char *pcTag, char *pcOut, size_t uCap)
{
  static const char *const s_apcEnvKeys[] = {"BF_TEST_SANDBOX_DIR", "TMPDIR", "TEMP"};
  char acBase[256] = {0};
  size_t uK = 0u;
  size_t uBaseLen = 0u;
  uint8 au8Rnd[4] = {0};

  (void)dm_crypto_random(au8Rnd, sizeof(au8Rnd));
  for (uK = 0u; uK < (sizeof(s_apcEnvKeys) / sizeof(s_apcEnvKeys[0])); uK++)
  {
    size_t uLen = sizeof(acBase);
    acBase[0] = '\0';
    if ((0 == dm_os_getenv(s_apcEnvKeys[uK], acBase, &uLen)) && ('\0' != acBase[0]))
    {
      break;
    }
    acBase[0] = '\0';
  }
  if ('\0' == acBase[0])
  {
    bf_str_copy(acBase, sizeof(acBase), "/tmp");
  }
  uBaseLen = strlen(acBase);
  while ((uBaseLen > 1u) && (('/' == acBase[uBaseLen - 1u]) || ('\\' == acBase[uBaseLen - 1u])))
  {
    acBase[--uBaseLen] = '\0';
  }
  (void)snprintf(pcOut, uCap, "%s/bf836_b0b_%s_%02x%02x%02x%02x", acBase, pcTag,
                 (unsigned)au8Rnd[0], (unsigned)au8Rnd[1], (unsigned)au8Rnd[2],
                 (unsigned)au8Rnd[3]);
  (void)dm_fs_mkdir_p(pcOut, 0700);
  if (s_uTmpDirCount < TEST_TMP_DIR_MAX)
  {
    bf_str_copy(s_aacTmpDirs[s_uTmpDirCount], sizeof(s_aacTmpDirs[0]), pcOut);
    s_uTmpDirCount++;
  }
  if (DM_FALSE == s_bTmpCleanupRegistered)
  {
    (void)atexit(test__cleanup_all_tmp_dirs);
    s_bTmpCleanupRegistered = DM_TRUE;
  }
}

static void test__drain_loop(void)
{
  for (uint32 u32D = 0u; (u32D < 64u) && (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT)); u32D++)
    continue;
}

static void test__teardown_cycle(void)
{
  bf_main_modules_fini();
  dm_db_close();
  gate_acct_vault_fini();
  dm_link_fini();
  test__drain_loop();
}

static bool_t test__path_exists(const char *pcPath)
{
  dm_fs_st stFs;
  memset(&stFs, 0, sizeof(stFs));
  bool_t bOk = (0 == dm_fs_stat(NULL, &stFs, pcPath, NULL)) ? DM_TRUE : DM_FALSE;
  dm_fs_req_cleanup(&stFs);
  return bOk;
}

static int test__create_marker_db(const char *pcDbPath, const char *pcMarkerVal)
{
  sqlite3 *pstConn = NULL;
  char acSql[256];
  if (SQLITE_OK != sqlite3_open(pcDbPath, &pstConn))
    return -1;
  (void)sqlite3_exec(pstConn, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL);
  (void)sqlite3_exec(pstConn, "CREATE TABLE IF NOT EXISTS bf836_marker(v TEXT);", NULL, NULL, NULL);
  (void)snprintf(acSql, sizeof(acSql), "INSERT INTO bf836_marker(v) VALUES('%s');", pcMarkerVal);
  int iRc = sqlite3_exec(pstConn, acSql, NULL, NULL, NULL);
  (void)sqlite3_close(pstConn);
  return (SQLITE_OK == iRc) ? 0 : -1;
}

static int test__read_marker_db(const char *pcDbPath, char *pcOut, size_t uCap)
{
  sqlite3 *pstConn = NULL;
  sqlite3_stmt *pstStmt = NULL;
  pcOut[0] = '\0';
  if (SQLITE_OK != sqlite3_open_v2(pcDbPath, &pstConn, SQLITE_OPEN_READONLY, NULL))
    return -1;
  if (SQLITE_OK !=
      sqlite3_prepare_v2(pstConn, "SELECT v FROM bf836_marker LIMIT 1;", -1, &pstStmt, NULL))
  {
    (void)sqlite3_close(pstConn);
    return -1;
  }
  int iFound = -1;
  if (SQLITE_ROW == sqlite3_step(pstStmt))
  {
    const unsigned char *pcVal = sqlite3_column_text(pstStmt, 0);
    if (NULL != pcVal)
    {
      bf_str_copy(pcOut, uCap, (const char *)pcVal);
      iFound = 0;
    }
  }
  sqlite3_finalize(pstStmt);
  (void)sqlite3_close(pstConn);
  return iFound;
}

static int test__case1_vault_kek_env_scrub_and_modes(void)
{
  char acRoot[384], acCheck[128];
  size_t uLen = sizeof(acCheck);
  const char *pcEnvName = "BF836_TEST_VAULT_KEK_HEX";
  const char *pcValidHex = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  bf_main_cfg_st stCfg;

  test__make_tmp_dir("kek", acRoot, sizeof(acRoot));

  /* 1a) Mode A: valid 64-hex KEK -> unlocks AND scrubs env to "" immediately */
  ASSERT_EQ_INT(dm_os_setenv(pcEnvName, pcValidHex), 0);
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.pcRootDataDir = acRoot;
  stCfg.pcDataDir = acRoot;
  stCfg.pcVaultKekEnv = pcEnvName;
  ASSERT_EQ_INT(bf_main_vault_kek_boot_init(&stCfg), DM_OK);
  ASSERT_TRUE(DM_TRUE == gate_acct_vault_is_unlocked());
  uLen = sizeof(acCheck);
  memset(acCheck, 'Z', sizeof(acCheck));
  (void)dm_os_getenv(pcEnvName, acCheck, &uLen);
  ASSERT_EQ_STR(acCheck, "");
  gate_acct_vault_fini();

  /* 1b) Malformed KEK -> fail-closed AND still scrubs env var */
  ASSERT_EQ_INT(dm_os_setenv(pcEnvName, "not_valid_hex"), 0);
  ASSERT_TRUE(DM_OK != bf_main_vault_kek_boot_init(&stCfg));
  ASSERT_TRUE(DM_FALSE == gate_acct_vault_is_unlocked());
  uLen = sizeof(acCheck);
  memset(acCheck, 'Z', sizeof(acCheck));
  (void)dm_os_getenv(pcEnvName, acCheck, &uLen);
  ASSERT_EQ_STR(acCheck, "");

  /* 1c) Mode C: --test-ephemeral-kek unlocks cleanly */
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.pcRootDataDir = acRoot;
  stCfg.pcDataDir = acRoot;
  stCfg.bTestEphemeralKek = DM_TRUE;
  ASSERT_EQ_INT(bf_main_vault_kek_boot_init(&stCfg), DM_OK);
  ASSERT_TRUE(DM_TRUE == gate_acct_vault_is_unlocked());
  gate_acct_vault_fini();

  /* 1d) Production default (no flags): initialized & LOCKED (no plaintext fallback) */
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.pcRootDataDir = acRoot;
  stCfg.pcDataDir = acRoot;
  ASSERT_EQ_INT(bf_main_vault_kek_boot_init(&stCfg), DM_OK);
  ASSERT_TRUE(DM_FALSE == gate_acct_vault_is_unlocked());
  gate_acct_vault_fini();

  /* 1e) BF-881: 44-char Base64 KEK (BOTFLOW_VAULT_KEK_B64) unlocks & matches 64-char hex KEK */
  {
    const char *pcB64Env = "BOTFLOW_VAULT_KEK_B64";
    const char *pcSameB64 = "ASNFZ4mrze8BI0VniavN7wEjRWeJq83vASNFZ4mrze8=";
    const char *pcBadB64 = "ASNFZ4mrze8BI0VniavN7wEjRWeJq83vASNFZ4mrze9=";
    uint8 au8Grp[32];
    memset(au8Grp, 0x5A, sizeof(au8Grp));
    /* Create keyring with 64-char hex KEK -> reopen & unlock with identical 44-char Base64 KEK */
    ASSERT_EQ_INT(dm_os_setenv(pcEnvName, pcValidHex), 0);
    memset(&stCfg, 0, sizeof(stCfg));
    stCfg.pcRootDataDir = acRoot;
    stCfg.pcDataDir = acRoot;
    stCfg.pcVaultKekEnv = pcEnvName;
    ASSERT_EQ_INT(bf_main_vault_kek_boot_init(&stCfg), DM_OK);
    ASSERT_EQ_INT(gate_acct_vault_add("acct_8810000000000001", au8Grp, NULL, NULL), DM_OK);
    gate_acct_vault_fini();

    ASSERT_EQ_INT(dm_os_setenv(pcB64Env, pcSameB64), 0);
    stCfg.pcVaultKekEnv = pcB64Env;
    ASSERT_EQ_INT(bf_main_vault_kek_boot_init(&stCfg), DM_OK);
    ASSERT_TRUE(DM_TRUE == gate_acct_vault_is_unlocked());
    uLen = sizeof(acCheck);
    memset(acCheck, 'Z', sizeof(acCheck));
    (void)dm_os_getenv(pcB64Env, acCheck, &uLen);
    ASSERT_EQ_STR(acCheck, "");
    gate_acct_vault_fini();

    /* Non-canonical/invalid Base64 trailing bits rejected fail-closed & env scrubbed */
    ASSERT_EQ_INT(dm_os_setenv(pcB64Env, pcBadB64), 0);
    ASSERT_TRUE(DM_OK != bf_main_vault_kek_boot_init(&stCfg));
    ASSERT_TRUE(DM_FALSE == gate_acct_vault_is_unlocked());
    uLen = sizeof(acCheck);
    memset(acCheck, 'Z', sizeof(acCheck));
    (void)dm_os_getenv(pcB64Env, acCheck, &uLen);
    ASSERT_EQ_STR(acCheck, "");
  }

  (void)dm_fs_rm_rf(acRoot);
  return 0;
}

static int test__case2_legacy_v310_migration_boot(void)
{
  char acRoot[384], acLegacyDb[448], acMigratedDb[576], acMarker[64];
  bf_main_cfg_st stCfg;
  bf_acct_boot_res_st stBoot;
  bool_t bRolledBack = DM_FALSE;

  test__make_tmp_dir("mig", acRoot, sizeof(acRoot));
  (void)snprintf(acLegacyDb, sizeof(acLegacyDb), "%s/botflow.db", acRoot);
  ASSERT_EQ_INT(test__create_marker_db(acLegacyDb, "legacy_v310_data"), 0);

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_link_init(), DM_OK);
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.pcBindHost = "127.0.0.1";
  stCfg.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stCfg.pcRootDataDir = acRoot;
  stCfg.pcDataDir = acRoot;
  stCfg.bTestEphemeralKek = DM_TRUE;

  ASSERT_EQ_INT(bf_main_vault_kek_boot_init(&stCfg), DM_OK);
  ASSERT_EQ_INT(bf_main_boot_open_account(&stCfg, acRoot, &stBoot, &bRolledBack), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_TRUE(DM_TRUE == stBoot.bMigratedFromLegacy);
  ASSERT_TRUE(DM_FALSE == bRolledBack);
  ASSERT_TRUE(DM_TRUE == bf_acct_id_valid(stBoot.acActiveAccountID));
  ASSERT_TRUE(DM_FALSE == test__path_exists(acLegacyDb));
  (void)snprintf(acMigratedDb, sizeof(acMigratedDb), "%s/botflow.db", stBoot.acAccountDataDir);
  ASSERT_TRUE(DM_TRUE == test__path_exists(acMigratedDb));

  test__teardown_cycle();

  ASSERT_EQ_INT(test__read_marker_db(acMigratedDb, acMarker, sizeof(acMarker)), 0);
  ASSERT_EQ_STR(acMarker, "legacy_v310_data");
  (void)dm_fs_rm_rf(acRoot);
  return 0;
}

static int test__case3_corrupt_b_rollback_a_preserves_a(void)
{
  char acRoot[384], acDbA[576], acDirB[512], acDbB[576], acFrom[BF_ACCT_ID_CAP], acMarker[64];
  bf_main_cfg_st stCfg;
  bf_acct_boot_res_st stBoot1, stBoot2;
  bf_acct_reg_entry_st stEntB;
  bf_acct_reg_snapshot_st stSnap;
  bool_t bRolledBack = DM_FALSE;
  const char *pcGarbage = "CORRUPT_NOT_SQLITE_BYTES_0123456789ABCDEF";
  const char *pcEnvName = "BF836_TEST_RB_KEK";
  const char *pcKekHex = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";

  test__make_tmp_dir("rb", acRoot, sizeof(acRoot));

  /* Boot 1: initialize fresh Account A */
  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_link_init(), DM_OK);
  ASSERT_EQ_INT(dm_os_setenv(pcEnvName, pcKekHex), 0);
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.pcBindHost = "127.0.0.1";
  stCfg.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stCfg.pcRootDataDir = acRoot;
  stCfg.pcDataDir = acRoot;
  stCfg.pcVaultKekEnv = pcEnvName;
  ASSERT_EQ_INT(bf_main_vault_kek_boot_init(&stCfg), DM_OK);
  ASSERT_EQ_INT(bf_main_boot_open_account(&stCfg, acRoot, &stBoot1, &bRolledBack), DM_OK);
  dm_set_init_phase(DM_FALSE);
  test__teardown_cycle();

  /* Write marker row into Account A's DB */
  (void)snprintf(acDbA, sizeof(acDbA), "%s/botflow.db", stBoot1.acAccountDataDir);
  ASSERT_EQ_INT(test__create_marker_db(acDbA, "account_a_untouched"), 0);

  /* Create Account B, prepare switch (A -> B), then corrupt B's botflow.db on disk */
  ASSERT_EQ_INT(bf_acct_reg_create(acRoot, "AccountB", "grpB", DM_TRUE, &stEntB), DM_OK);
  ASSERT_EQ_INT(bf_acct_reg_prepare_switch(acRoot, stEntB.acAccountID, acFrom, sizeof(acFrom)),
                DM_OK);
  ASSERT_EQ_STR(acFrom, stBoot1.acActiveAccountID);
  ASSERT_EQ_INT(bf_acct_reg_resolve_account_dir(acRoot, stEntB.acAccountID, acDirB, sizeof(acDirB)),
                DM_OK);
  (void)snprintf(acDbB, sizeof(acDbB), "%s/botflow.db", acDirB);
  ASSERT_EQ_INT(dm_fs_write_atomic(acDbB, pcGarbage, strlen(pcGarbage), 0600), DM_OK);

  /* Boot 2: switch_txn_state == "switching" fails opening corrupt B -> exact ROLLBACK_A */
  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_link_init(), DM_OK);
  ASSERT_EQ_INT(dm_os_setenv(pcEnvName, pcKekHex), 0);
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.pcBindHost = "127.0.0.1";
  stCfg.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stCfg.pcRootDataDir = acRoot;
  stCfg.pcDataDir = acRoot;
  stCfg.pcVaultKekEnv = pcEnvName;
  ASSERT_EQ_INT(bf_main_vault_kek_boot_init(&stCfg), DM_OK);
  ASSERT_EQ_INT(bf_main_boot_open_account(&stCfg, acRoot, &stBoot2, &bRolledBack), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_TRUE(DM_TRUE == bRolledBack);
  ASSERT_EQ_STR(stBoot2.acActiveAccountID, stBoot1.acActiveAccountID);
  ASSERT_EQ_INT(bf_acct_reg_load(acRoot, &stSnap), DM_OK);
  ASSERT_EQ_INT(stSnap.eSwitchTxnState, BF_ACCT_TXN_ROLLED_BACK);
  ASSERT_EQ_STR(stSnap.acActiveAccountID, stBoot1.acActiveAccountID);
  ASSERT_TRUE(DM_TRUE == stSnap.stLastSwitchErr.bHasError);
  ASSERT_EQ_STR(stSnap.stLastSwitchErr.acTargetAccountID, stEntB.acAccountID);
  /* Corrupt B file must NOT be truncated or deleted by rollback */
  ASSERT_TRUE(DM_TRUE == test__path_exists(acDbB));

  test__teardown_cycle();

  /* Account A's DB row remains 100% intact */
  ASSERT_EQ_INT(test__read_marker_db(acDbA, acMarker, sizeof(acMarker)), 0);
  ASSERT_EQ_STR(acMarker, "account_a_untouched");
  (void)dm_fs_rm_rf(acRoot);
  return 0;
}

static int test__case4_deleting_tombstone_and_switch_commit_and_exit42(void)
{
  char acRoot[384], acDirC[512], acLeftover[576], acFrom[BF_ACCT_ID_CAP];
  bf_main_cfg_st stCfg;
  bf_acct_boot_res_st stBoot1, stBoot2;
  bf_acct_reg_entry_st stEntC, stEntD;
  bf_acct_reg_snapshot_st stSnap;
  bool_t bRolledBack = DM_FALSE;
  const char *pcEnvName = "BF836_TEST_DEL_KEK";
  const char *pcKekHex = "112233445566778899aabbccddeeff00112233445566778899aabbccddeeff00";

  ASSERT_EQ_INT(BF_CLI_EXIT_ACCOUNT_SWITCH, 42);
  test__make_tmp_dir("del", acRoot, sizeof(acRoot));

  /* Boot 1: create default account with persisted Mode-A Root KEK */
  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_link_init(), DM_OK);
  ASSERT_EQ_INT(dm_os_setenv(pcEnvName, pcKekHex), 0);
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.pcBindHost = "127.0.0.1";
  stCfg.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stCfg.pcRootDataDir = acRoot;
  stCfg.pcDataDir = acRoot;
  stCfg.pcVaultKekEnv = pcEnvName;
  ASSERT_EQ_INT(bf_main_vault_kek_boot_init(&stCfg), DM_OK);
  ASSERT_EQ_INT(bf_main_boot_open_account(&stCfg, acRoot, &stBoot1, &bRolledBack), DM_OK);
  dm_set_init_phase(DM_FALSE);
  ASSERT_EQ_INT(bf_main_exit_code_get(acRoot, DM_OK), BF_CLI_EXIT_OK);
  test__teardown_cycle();

  /* Create Account C + leftover file, mark DELETING; create Account D + prepare switch */
  ASSERT_EQ_INT(bf_acct_reg_create(acRoot, "AccountC", "grpC", DM_TRUE, &stEntC), DM_OK);
  ASSERT_EQ_INT(bf_acct_reg_resolve_account_dir(acRoot, stEntC.acAccountID, acDirC, sizeof(acDirC)),
                DM_OK);
  (void)snprintf(acLeftover, sizeof(acLeftover), "%s/leftover.txt", acDirC);
  ASSERT_EQ_INT(dm_fs_write_atomic(acLeftover, "wipeme", 6u, 0600), DM_OK);
  ASSERT_EQ_INT(bf_acct_reg_mark_deleting(acRoot, stEntC.acAccountID, "AccountC"), DM_OK);

  ASSERT_EQ_INT(bf_acct_reg_create(acRoot, "AccountD", "grpD", DM_TRUE, &stEntD), DM_OK);
  ASSERT_EQ_INT(bf_acct_reg_prepare_switch(acRoot, stEntD.acAccountID, acFrom, sizeof(acFrom)),
                DM_OK);

  /* While switch_txn_state == SWITCHING, clean exit returns BF_CLI_EXIT_ACCOUNT_SWITCH (42) */
  ASSERT_EQ_INT(bf_main_exit_code_get(acRoot, DM_OK), BF_CLI_EXIT_ACCOUNT_SWITCH);
  ASSERT_TRUE(BF_CLI_EXIT_ACCOUNT_SWITCH != bf_main_exit_code_get(acRoot, DM_IO));

  /* Boot 2: resumes DELETING tombstone for C AND commits switch to D */
  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_link_init(), DM_OK);
  ASSERT_EQ_INT(dm_os_setenv(pcEnvName, pcKekHex), 0);
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.pcBindHost = "127.0.0.1";
  stCfg.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stCfg.pcRootDataDir = acRoot;
  stCfg.pcDataDir = acRoot;
  stCfg.pcVaultKekEnv = pcEnvName;
  ASSERT_EQ_INT(bf_main_vault_kek_boot_init(&stCfg), DM_OK);
  ASSERT_EQ_INT(bf_main_boot_open_account(&stCfg, acRoot, &stBoot2, &bRolledBack), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_TRUE(DM_FALSE == bRolledBack);
  ASSERT_TRUE(stBoot2.u32DeletingResumed >= 1u);
  ASSERT_TRUE(DM_FALSE == test__path_exists(acLeftover));
  ASSERT_EQ_STR(stBoot2.acActiveAccountID, stEntD.acAccountID);
  ASSERT_EQ_INT(bf_acct_reg_load(acRoot, &stSnap), DM_OK);
  ASSERT_EQ_INT(stSnap.eSwitchTxnState, BF_ACCT_TXN_COMMITTED);
  ASSERT_EQ_INT(bf_main_exit_code_get(acRoot, DM_OK), BF_CLI_EXIT_OK);

  test__teardown_cycle();
  (void)dm_fs_rm_rf(acRoot);
  return 0;
}

static void test__rebind_teardown_keep_vault(void)
{
  bf_main_modules_fini();
  dm_db_close();
  dm_link_fini();
  test__drain_loop();
}

static int test__case5_same_pid_rebind_3x_and_corrupt_vault_rollback(void)
{
  char acRoot[384], acAcctA[BF_ACCT_ID_CAP] = {0}, acAcctB[BF_ACCT_ID_CAP] = {0};
  char acDirB[512], acVaultB[576], acReq[512], acFrom[BF_ACCT_ID_CAP];
  bf_main_cfg_st stCfg;
  bf_acct_boot_res_st stBoot;
  bf_acct_reg_snapshot_st stSnap;
  bf_api_rpc_resp_st stResp;
  bool_t bRolledBack = DM_FALSE;
  const char *pcEnvName = "BF836_TEST_REBIND_KEK";
  const char *pcKekHex = "aabbccddeeff00112233445566778899aabbccddeeff00112233445566778899";

  test__make_tmp_dir("rebind", acRoot, sizeof(acRoot));
  dm_set_loop_thread();
  ASSERT_EQ_INT(dm_os_setenv(pcEnvName, pcKekHex), 0);
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.pcBindHost = "127.0.0.1";
  stCfg.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stCfg.pcRootDataDir = acRoot;
  stCfg.pcDataDir = acRoot;
  stCfg.pcVaultKekEnv = pcEnvName;
  ASSERT_EQ_INT(bf_main_vault_kek_boot_init(&stCfg), DM_OK);

  /* Open Account A, create unique project + secret, add Account B via 6442 */
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_link_init(), DM_OK);
  ASSERT_EQ_INT(bf_main_boot_open_account(&stCfg, acRoot, &stBoot, &bRolledBack), DM_OK);
  dm_set_init_phase(DM_FALSE);
  bf_str_copy(acAcctA, sizeof(acAcctA), stBoot.acActiveAccountID);

  {
    static const char s_acProjA[] = "{\"name\":\"Proj_A_Only\"}";
    static const char s_acSecA[] =
        "{\"scope\":\"https://a.test\",\"username\":\"ua\",\"secret\":\"SecA_123\"}";
    static const char s_acAddB[] = "{\"account_name\":\"Beta\"}";
    ASSERT_EQ_INT(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_CREATE, s_acProjA,
                                            strlen(s_acProjA), &stResp),
                  DM_OK);
    bf_api_local_rpc_resp_free(&stResp);
    ASSERT_EQ_INT(bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                            BF_RPC_SEC_VAULT_UPSERT, s_acSecA, strlen(s_acSecA),
                                            &stResp),
                  DM_OK);
    bf_api_local_rpc_resp_free(&stResp);
    ASSERT_EQ_INT(bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                            BF_RPC_DEV_ACCOUNT_ADD, s_acAddB, strlen(s_acAddB),
                                            &stResp),
                  DM_OK);
  }
  {
    dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, stResp.uLen, 8192u, NULL);
    ASSERT_TRUE(NULL != pstD);
    bf_str_copy(acAcctB, sizeof(acAcctB), dm_json_str(dm_json_doc_root(pstD), "/account_id", ""));
    dm_json_doc_free(pstD);
  }
  bf_api_local_rpc_resp_free(&stResp);
  ASSERT_TRUE(DM_TRUE == bf_acct_id_valid(acAcctB));

  /* 3 consecutive A -> B -> A same-PID rebinds keeping vault KEK unlocked */
  for (int iCyc = 0; iCyc < 3; iCyc++)
  {
    /* Switch A -> B */
    ASSERT_EQ_INT(bf_acct_reg_prepare_switch(acRoot, acAcctB, acFrom, sizeof(acFrom)), DM_OK);
    test__rebind_teardown_keep_vault();
    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ_INT(dm_link_init(), DM_OK);
    ASSERT_EQ_INT(bf_main_boot_open_account(&stCfg, acRoot, &stBoot, &bRolledBack), DM_OK);
    dm_set_init_phase(DM_FALSE);
    ASSERT_TRUE(DM_FALSE == bRolledBack);
    ASSERT_EQ_STR(stBoot.acActiveAccountID, acAcctB);

    if (0 == iCyc)
    {
      static const char s_acProjB[] = "{\"name\":\"Proj_B_Only\"}";
      ASSERT_EQ_INT(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_CREATE, s_acProjB,
                                              strlen(s_acProjB), &stResp),
                    DM_OK);
      bf_api_local_rpc_resp_free(&stResp);
    }
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"scope\":\"https://b%d.test\",\"username\":\"ub\",\"secret\":\"SecB_%d\"}",
                   iCyc, iCyc);
    ASSERT_EQ_INT(bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                            BF_RPC_SEC_VAULT_UPSERT, acReq, strlen(acReq), &stResp),
                  DM_OK);
    bf_api_local_rpc_resp_free(&stResp);
    ASSERT_EQ_INT(
        bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_LIST, "{}", 2u, &stResp), DM_OK);
    ASSERT_TRUE((NULL != strstr(stResp.pcJson, "Proj_B_Only")) &&
                (NULL == strstr(stResp.pcJson, "Proj_A_Only")));
    bf_api_local_rpc_resp_free(&stResp);
    ASSERT_EQ_INT(
        bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_AGENT_POOL_LIST, "{}", 2u, &stResp),
        DM_OK);
    bf_api_local_rpc_resp_free(&stResp);

    /* Switch B -> A */
    ASSERT_EQ_INT(bf_acct_reg_prepare_switch(acRoot, acAcctA, acFrom, sizeof(acFrom)), DM_OK);
    test__rebind_teardown_keep_vault();
    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ_INT(dm_link_init(), DM_OK);
    ASSERT_EQ_INT(bf_main_boot_open_account(&stCfg, acRoot, &stBoot, &bRolledBack), DM_OK);
    dm_set_init_phase(DM_FALSE);
    ASSERT_TRUE(DM_FALSE == bRolledBack);
    ASSERT_EQ_STR(stBoot.acActiveAccountID, acAcctA);
    ASSERT_EQ_INT(
        bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_LIST, "{}", 2u, &stResp), DM_OK);
    ASSERT_TRUE((NULL != strstr(stResp.pcJson, "Proj_A_Only")) &&
                (NULL == strstr(stResp.pcJson, "Proj_B_Only")));
    bf_api_local_rpc_resp_free(&stResp);
    ASSERT_EQ_INT(
        bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_AGENT_POOL_LIST, "{}", 2u, &stResp),
        DM_OK);
    bf_api_local_rpc_resp_free(&stResp);
  }

  /* Corrupt B's vault.bfvs on disk -> same-PID rebind to B rolls back cleanly to A! */
  ASSERT_EQ_INT(bf_acct_reg_resolve_account_dir(acRoot, acAcctB, acDirB, sizeof(acDirB)), DM_OK);
  (void)snprintf(acVaultB, sizeof(acVaultB), "%s/vault.bfvs", acDirB);
  ASSERT_EQ_INT(dm_fs_write_atomic(acVaultB, "CORRUPT_VAULT_BYTES_1234567890", 30u, 0600), DM_OK);
  ASSERT_EQ_INT(bf_acct_reg_prepare_switch(acRoot, acAcctB, acFrom, sizeof(acFrom)), DM_OK);
  test__rebind_teardown_keep_vault();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_link_init(), DM_OK);
  ASSERT_EQ_INT(bf_main_boot_open_account(&stCfg, acRoot, &stBoot, &bRolledBack), DM_OK);
  dm_set_init_phase(DM_FALSE);
  ASSERT_TRUE(DM_TRUE == bRolledBack);
  ASSERT_EQ_STR(stBoot.acActiveAccountID, acAcctA);
  ASSERT_EQ_INT(bf_acct_reg_load(acRoot, &stSnap), DM_OK);
  ASSERT_EQ_INT(stSnap.eSwitchTxnState, BF_ACCT_TXN_ROLLED_BACK);
  ASSERT_TRUE(DM_TRUE == stSnap.stLastSwitchErr.bHasError);
  ASSERT_EQ_STR(stSnap.stLastSwitchErr.acTargetAccountID, acAcctB);
  ASSERT_EQ_INT(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_LIST, "{}", 2u, &stResp),
                DM_OK);
  ASSERT_TRUE((NULL != strstr(stResp.pcJson, "Proj_A_Only")) &&
              (NULL == strstr(stResp.pcJson, "Proj_B_Only")));
  bf_api_local_rpc_resp_free(&stResp);

  test__teardown_cycle();
  (void)dm_fs_rm_rf(acRoot);
  return 0;
}

static int test__case6_last_account_removal_fresh_default_profile(void)
{
  char acRoot[384], acOldID[BF_ACCT_ID_CAP] = {0}, acOldDir[512] = {0}, acReq[256];
  bf_main_cfg_st stCfg;
  bf_acct_boot_res_st stBoot1, stBoot2;
  bf_api_rpc_resp_st stResp;
  bool_t bRolledBack = DM_FALSE;
  const char *pcEnvName = "BF836_TEST_LASTDEL_KEK";
  const char *pcKekHex = "223344556677889900aabbccddeeff11223344556677889900aabbccddeeff11";

  test__make_tmp_dir("lastdel", acRoot, sizeof(acRoot));
  dm_set_loop_thread();
  ASSERT_EQ_INT(dm_os_setenv(pcEnvName, pcKekHex), 0);
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.pcBindHost = "127.0.0.1";
  stCfg.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stCfg.pcRootDataDir = acRoot;
  stCfg.pcDataDir = acRoot;
  stCfg.pcVaultKekEnv = pcEnvName;
  ASSERT_EQ_INT(bf_main_vault_kek_boot_init(&stCfg), DM_OK);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_link_init(), DM_OK);
  ASSERT_EQ_INT(bf_main_boot_open_account(&stCfg, acRoot, &stBoot1, &bRolledBack), DM_OK);
  dm_set_init_phase(DM_FALSE);
  bf_str_copy(acOldID, sizeof(acOldID), stBoot1.acActiveAccountID);
  bf_str_copy(acOldDir, sizeof(acOldDir), stBoot1.acAccountDataDir);

  {
    static const char s_acProjOld[] = "{\"name\":\"Proj_Old_Deleted\"}";
    ASSERT_EQ_INT(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_CREATE, s_acProjOld,
                                            strlen(s_acProjOld), &stResp),
                  DM_OK);
    bf_api_local_rpc_resp_free(&stResp);
  }

  /* Mark last active account DELETING, crypto-erase DEK, close DB, sweep, rebind to fresh default
   */
  ASSERT_EQ_INT(bf_acct_reg_mark_deleting_ex(acRoot, acOldID, "default", NULL), DM_OK);
  (void)gate_acct_vault_remove(acOldID, acOldDir);
  test__rebind_teardown_keep_vault();
  ASSERT_EQ_INT(bf_acct_reg_sweep_deleting(acRoot), 1);
  ASSERT_TRUE(DM_FALSE == test__path_exists(acOldDir));

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_link_init(), DM_OK);
  ASSERT_EQ_INT(bf_main_boot_open_account(&stCfg, acRoot, &stBoot2, &bRolledBack), DM_OK);
  dm_set_init_phase(DM_FALSE);
  ASSERT_TRUE(0 != strcmp(stBoot2.acActiveAccountID, acOldID));

  /* Fresh default profile has 0 old projects, writable vault DEK, and pending_cleanup_account_ids
   */
  ASSERT_EQ_INT(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_LIST, "{}", 2u, &stResp),
                DM_OK);
  ASSERT_TRUE(NULL == strstr(stResp.pcJson, "Proj_Old_Deleted"));
  bf_api_local_rpc_resp_free(&stResp);
  {
    static const char s_acSecF[] =
        "{\"scope\":\"https://fresh.test\",\"username\":\"uf\",\"secret\":\"SecFresh\"}";
    ASSERT_EQ_INT(bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                            BF_RPC_SEC_VAULT_UPSERT, s_acSecF, strlen(s_acSecF),
                                            &stResp),
                  DM_OK);
    bf_api_local_rpc_resp_free(&stResp);
  }
  ASSERT_EQ_INT(
      bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_DEV_ACCOUNT_LIST, "{}", 2u, &stResp), DM_OK);
  ASSERT_TRUE(NULL != strstr(stResp.pcJson, acOldID));
  bf_api_local_rpc_resp_free(&stResp);
  (void)snprintf(acReq, sizeof(acReq), "{\"action\":\"ack_cleanup\",\"account_id\":\"%s\"}",
                 acOldID);
  ASSERT_EQ_INT(bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                          BF_RPC_DEV_ACCOUNT_REMOVE, acReq, strlen(acReq), &stResp),
                DM_OK);
  ASSERT_TRUE(NULL != strstr(stResp.pcJson, "\"pending_cleanup_account_ids\":[]"));
  bf_api_local_rpc_resp_free(&stResp);

  test__teardown_cycle();
  (void)dm_fs_rm_rf(acRoot);
  return 0;
}

static int test__boot_cycle(dm_io bf_main_cfg_st *pstCfg, const char *pcRoot, const char *pcEnvName,
                            const char *pcKekHex, dm_out bf_acct_boot_res_st *pstBoot)
{
  bool_t bRolledBack = DM_FALSE;
  ASSERT_EQ_INT(dm_os_setenv(pcEnvName, pcKekHex), 0);
  ASSERT_EQ_INT(bf_main_vault_kek_boot_init(pstCfg), DM_OK);
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_link_init(), DM_OK);
  ASSERT_EQ_INT(bf_main_boot_open_account(pstCfg, pcRoot, pstBoot, &bRolledBack), DM_OK);
  dm_set_init_phase(DM_FALSE);
  return 0;
}

static int test__case7_pre_commit_crash_boot_reconcile_restores_usable_account(void)
{
  char acRoot[384], acAcctA[BF_ACCT_ID_CAP] = {0}, acVaultA[576], acRef[65] = {0}, acPlain[256];
  uint8 au8Pay[128];
  size_t uPlainLen = 0u;
  bf_main_cfg_st stCfg;
  bf_acct_boot_res_st stBoot1, stBoot2;
  bf_api_rpc_resp_st stResp;
  const char *pcEnvName = "BF836_TEST_PRECOMMIT_KEK";
  const char *pcKekHex = "3344556677889900aabbccddeeff11223344556677889900aabbccddeeff1122";
  const char *pcSecA = "{\"secret\":\"PreCommitKeep#836\",\"scope\":\"r2d.boot.keep\"}";

  test__make_tmp_dir("precommit", acRoot, sizeof(acRoot));
  dm_set_loop_thread();
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.pcBindHost = "127.0.0.1";
  stCfg.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stCfg.pcRootDataDir = acRoot;
  stCfg.pcDataDir = acRoot;
  stCfg.pcVaultKekEnv = pcEnvName;
  ASSERT_EQ_INT(test__boot_cycle(&stCfg, acRoot, pcEnvName, pcKekHex, &stBoot1), 0);
  bf_str_copy(acAcctA, sizeof(acAcctA), stBoot1.acActiveAccountID);
  (void)snprintf(acVaultA, sizeof(acVaultA), "%s/vault.bfvs", stBoot1.acAccountDataDir);
  {
    static const char s_acProj[] = "{\"name\":\"Proj_PreCommit_Keep\"}";
    ASSERT_EQ_INT(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_CREATE, s_acProj,
                                            strlen(s_acProj), &stResp),
                  DM_OK);
    bf_api_local_rpc_resp_free(&stResp);
  }
  memcpy(au8Pay, pcSecA, strlen(pcSecA));
  ASSERT_EQ_INT(
      gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, au8Pay, strlen(pcSecA), acRef, sizeof(acRef)),
      DM_OK);
  ASSERT_TRUE(DM_TRUE == test__path_exists(acVaultA));

  /* Simulate crash right after Step 1 (keyring DELETING, registry still ACTIVE) */
  ASSERT_EQ_INT(gate_acct_vault_begin_remove(acAcctA), DM_OK);
  test__teardown_cycle();

  /* Reboot: bf_main_vault_kek_boot_init reconciles DELETING->ACTIVE w/ 0 wipe; secret decrypts */
  ASSERT_EQ_INT(test__boot_cycle(&stCfg, acRoot, pcEnvName, pcKekHex, &stBoot2), 0);
  ASSERT_EQ_STR(stBoot2.acActiveAccountID, acAcctA);
  ASSERT_EQ_INT((int)stBoot2.u32DeletingResumed, 0);
  ASSERT_TRUE(DM_TRUE == test__path_exists(acVaultA));
  ASSERT_EQ_INT(gate_vault_fetch_for_fill(acRef, acPlain, sizeof(acPlain), &uPlainLen), DM_OK);
  ASSERT_EQ_STR(acPlain, "PreCommitKeep#836");
  ASSERT_EQ_INT(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_LIST, "{}", 2u, &stResp),
                DM_OK);
  ASSERT_TRUE(NULL != strstr(stResp.pcJson, "Proj_PreCommit_Keep"));
  bf_api_local_rpc_resp_free(&stResp);

  test__teardown_cycle();
  (void)dm_fs_rm_rf(acRoot);
  return 0;
}

static int test__case8_post_commit_restart_all_topologies_idempotent(void)
{
  char acRoot[384], acAcctA[BF_ACCT_ID_CAP] = {0}, acDirA[512] = {0}, acRefA[65] = {0};
  char acDirB[512] = {0}, acDirC[512] = {0}, acDirD[512] = {0}, acFreshID[BF_ACCT_ID_CAP] = {0};
  char acPlain[256], acReq[256];
  uint8 au8Pay[128], au8Grp[32];
  size_t uPlainLen = 0u;
  bf_main_cfg_st stCfg;
  bf_acct_boot_res_st stBoot, stBoot2;
  bf_acct_reg_entry_st stEntB, stEntC, stEntD;
  bf_acct_reg_snapshot_st stSnap;
  bf_api_rpc_resp_st stResp;
  const char *pcEnvName = "BF836_TEST_POSTCOMMIT_KEK";
  const char *pcKekHex = "44556677889900aabbccddeeff11223344556677889900aabbccddeeff112233";
  const char *pcSecA = "{\"secret\":\"SurviveA#836\",\"scope\":\"r2d.survive\"}";

  test__make_tmp_dir("postcommit", acRoot, sizeof(acRoot));
  dm_set_loop_thread();
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.pcBindHost = "127.0.0.1";
  stCfg.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stCfg.pcRootDataDir = acRoot;
  stCfg.pcDataDir = acRoot;
  stCfg.pcVaultKekEnv = pcEnvName;
  ASSERT_EQ_INT(test__boot_cycle(&stCfg, acRoot, pcEnvName, pcKekHex, &stBoot), 0);
  bf_str_copy(acAcctA, sizeof(acAcctA), stBoot.acActiveAccountID);
  bf_str_copy(acDirA, sizeof(acDirA), stBoot.acAccountDataDir);
  {
    static const char s_acProjA[] = "{\"name\":\"Proj_A_Survive\"}";
    ASSERT_EQ_INT(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_CREATE, s_acProjA,
                                            strlen(s_acProjA), &stResp),
                  DM_OK);
    bf_api_local_rpc_resp_free(&stResp);
  }
  memcpy(au8Pay, pcSecA, strlen(pcSecA));
  ASSERT_EQ_INT(
      gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, au8Pay, strlen(pcSecA), acRefA, sizeof(acRefA)),
      DM_OK);

  /* 8a: Inactive B post-commit crash (both stores DELETING, BEFORE finalize/wipe) */
  ASSERT_EQ_INT(bf_acct_reg_create(acRoot, "InactiveB", "bbbb", DM_TRUE, &stEntB), DM_OK);
  ASSERT_EQ_INT(bf_acct_reg_resolve_account_dir(acRoot, stEntB.acAccountID, acDirB, sizeof(acDirB)),
                DM_OK);
  ASSERT_EQ_INT(dm_crypto_random(au8Grp, sizeof(au8Grp)), DM_OK);
  ASSERT_EQ_INT(gate_acct_vault_add(stEntB.acAccountID, au8Grp, NULL, NULL), DM_OK);
  ASSERT_EQ_INT(gate_acct_vault_begin_remove(stEntB.acAccountID), DM_OK);
  ASSERT_EQ_INT(bf_acct_reg_mark_deleting(acRoot, stEntB.acAccountID, "InactiveB"), DM_OK);
  test__teardown_cycle();

  /* Reboot #1 finishes B cleanup once; Reboot #2 is idempotent & preserves Shell handoff */
  ASSERT_EQ_INT(test__boot_cycle(&stCfg, acRoot, pcEnvName, pcKekHex, &stBoot), 0);
  ASSERT_EQ_INT((int)stBoot.u32DeletingResumed, 1);
  ASSERT_EQ_STR(stBoot.acActiveAccountID, acAcctA);
  ASSERT_TRUE(DM_FALSE == test__path_exists(acDirB));
  ASSERT_EQ_INT(gate_acct_vault_activate(stEntB.acAccountID, acDirB, NULL, NULL, 0u), DM_NOT_FOUND);
  ASSERT_EQ_INT(gate_acct_vault_activate(acAcctA, acDirA, NULL, NULL, 0u), DM_OK);
  ASSERT_EQ_INT(gate_vault_fetch_for_fill(acRefA, acPlain, sizeof(acPlain), &uPlainLen), DM_OK);
  ASSERT_EQ_STR(acPlain, "SurviveA#836");
  test__teardown_cycle();
  ASSERT_EQ_INT(test__boot_cycle(&stCfg, acRoot, pcEnvName, pcKekHex, &stBoot2), 0);
  ASSERT_EQ_INT((int)stBoot2.u32DeletingResumed, 0);
  ASSERT_EQ_STR(stBoot2.acActiveAccountID, acAcctA);
  ASSERT_EQ_INT(bf_acct_reg_load(acRoot, &stSnap), DM_OK);
  ASSERT_EQ_INT((int)stSnap.u32PendingCleanupCount, 1);
  ASSERT_EQ_STR(stSnap.aacPendingCleanupIDs[0], stEntB.acAccountID);
  ASSERT_EQ_INT(bf_acct_reg_ack_cleanup(acRoot, stEntB.acAccountID), DM_OK);

  /* 8b-1: Active C with explicit fallback=A post-commit crash */
  ASSERT_EQ_INT(bf_acct_reg_create(acRoot, "ActiveC", "cccc", DM_TRUE, &stEntC), DM_OK);
  ASSERT_EQ_INT(bf_acct_reg_resolve_account_dir(acRoot, stEntC.acAccountID, acDirC, sizeof(acDirC)),
                DM_OK);
  ASSERT_EQ_INT(gate_acct_vault_add(stEntC.acAccountID, au8Grp, NULL, NULL), DM_OK);
  ASSERT_EQ_INT(bf_acct_reg_prepare_switch(acRoot, stEntC.acAccountID, NULL, 0u), DM_OK);
  ASSERT_EQ_INT(bf_acct_reg_commit_switch(acRoot), DM_OK);
  ASSERT_EQ_INT(gate_acct_vault_begin_remove(stEntC.acAccountID), DM_OK);
  ASSERT_EQ_INT(bf_acct_reg_mark_deleting_ex(acRoot, stEntC.acAccountID, "ActiveC", acAcctA),
                DM_OK);
  test__teardown_cycle();
  ASSERT_EQ_INT(test__boot_cycle(&stCfg, acRoot, pcEnvName, pcKekHex, &stBoot), 0);
  ASSERT_EQ_INT((int)stBoot.u32DeletingResumed, 1);
  ASSERT_EQ_STR(stBoot.acActiveAccountID, acAcctA);
  ASSERT_TRUE(DM_FALSE == test__path_exists(acDirC));
  ASSERT_EQ_INT(bf_acct_reg_load(acRoot, &stSnap), DM_OK);
  ASSERT_EQ_INT((int)stSnap.u32PendingCleanupCount, 1);
  ASSERT_EQ_STR(stSnap.aacPendingCleanupIDs[0], stEntC.acAccountID);
  ASSERT_EQ_INT(bf_acct_reg_ack_cleanup(acRoot, stEntC.acAccountID), DM_OK);

  /* 8b-2: Active D WITHOUT explicit fallback post-commit crash -> falls back to surviving A */
  ASSERT_EQ_INT(bf_acct_reg_create(acRoot, "ActiveD", "dddd", DM_TRUE, &stEntD), DM_OK);
  ASSERT_EQ_INT(bf_acct_reg_resolve_account_dir(acRoot, stEntD.acAccountID, acDirD, sizeof(acDirD)),
                DM_OK);
  ASSERT_EQ_INT(gate_acct_vault_add(stEntD.acAccountID, au8Grp, NULL, NULL), DM_OK);
  ASSERT_EQ_INT(bf_acct_reg_prepare_switch(acRoot, stEntD.acAccountID, NULL, 0u), DM_OK);
  ASSERT_EQ_INT(bf_acct_reg_commit_switch(acRoot), DM_OK);
  ASSERT_EQ_INT(gate_acct_vault_begin_remove(stEntD.acAccountID), DM_OK);
  ASSERT_EQ_INT(bf_acct_reg_mark_deleting(acRoot, stEntD.acAccountID, "ActiveD"), DM_OK);
  test__teardown_cycle();
  ASSERT_EQ_INT(test__boot_cycle(&stCfg, acRoot, pcEnvName, pcKekHex, &stBoot), 0);
  ASSERT_EQ_INT((int)stBoot.u32DeletingResumed, 1);
  ASSERT_EQ_STR(stBoot.acActiveAccountID, acAcctA);
  ASSERT_TRUE(DM_FALSE == test__path_exists(acDirD));
  ASSERT_EQ_INT(gate_vault_fetch_for_fill(acRefA, acPlain, sizeof(acPlain), &uPlainLen), DM_OK);
  ASSERT_EQ_STR(acPlain, "SurviveA#836");
  ASSERT_EQ_INT(bf_acct_reg_ack_cleanup(acRoot, stEntD.acAccountID), DM_OK);

  /* 8c: Last-account A post-commit crash -> brand-new default ID != A, 2nd restart idempotent */
  ASSERT_EQ_INT(gate_acct_vault_begin_remove(acAcctA), DM_OK);
  ASSERT_EQ_INT(bf_acct_reg_mark_deleting(acRoot, acAcctA, "default"), DM_OK);
  test__teardown_cycle();
  ASSERT_EQ_INT(test__boot_cycle(&stCfg, acRoot, pcEnvName, pcKekHex, &stBoot), 0);
  ASSERT_EQ_INT((int)stBoot.u32DeletingResumed, 1);
  ASSERT_TRUE(0 != strcmp(stBoot.acActiveAccountID, acAcctA));
  ASSERT_TRUE(DM_FALSE == test__path_exists(acDirA));
  ASSERT_EQ_INT(gate_acct_vault_activate(acAcctA, acDirA, NULL, NULL, 0u), DM_NOT_FOUND);
  bf_str_copy(acFreshID, sizeof(acFreshID), stBoot.acActiveAccountID);
  ASSERT_EQ_INT(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_LIST, "{}", 2u, &stResp),
                DM_OK);
  ASSERT_TRUE(NULL == strstr(stResp.pcJson, "Proj_A_Survive"));
  bf_api_local_rpc_resp_free(&stResp);

  /* 2nd restart after last-account cleanup: idempotent, same fresh ID, Shell handoff intact */
  test__teardown_cycle();
  ASSERT_EQ_INT(test__boot_cycle(&stCfg, acRoot, pcEnvName, pcKekHex, &stBoot2), 0);
  ASSERT_EQ_INT((int)stBoot2.u32DeletingResumed, 0);
  ASSERT_EQ_STR(stBoot2.acActiveAccountID, acFreshID);
  ASSERT_EQ_INT(bf_acct_reg_load(acRoot, &stSnap), DM_OK);
  ASSERT_EQ_INT((int)stSnap.u32PendingCleanupCount, 1);
  ASSERT_EQ_STR(stSnap.aacPendingCleanupIDs[0], acAcctA);
  (void)snprintf(acReq, sizeof(acReq), "{\"action\":\"ack_cleanup\",\"account_id\":\"%s\"}",
                 acAcctA);
  ASSERT_EQ_INT(bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                          BF_RPC_DEV_ACCOUNT_REMOVE, acReq, strlen(acReq), &stResp),
                DM_OK);
  ASSERT_TRUE(NULL != strstr(stResp.pcJson, "\"pending_cleanup_account_ids\":[]"));
  bf_api_local_rpc_resp_free(&stResp);

  test__teardown_cycle();
  (void)dm_fs_rm_rf(acRoot);
  return 0;
}

static int test__case9_boot_unavailable_registry_preserves_and_recovers(void)
{
  char acRoot[384], acReg[512], acAcctA[BF_ACCT_ID_CAP] = {0}, acVaultA[576], acRef[65] = {0};
  char acPlain[256] = {0};
  char *pcSavedReg = NULL;
  size_t uSavedRegLen = 0u, uPlainLen = 0u;
  uint8 au8Pay[128];
  bf_main_cfg_st stCfg;
  bf_acct_boot_res_st stBoot1, stBoot2;
  bf_api_rpc_resp_st stResp;
  const char *pcEnvName = "BF836_TEST_BOOT_UNAVAIL_KEK";
  const char *pcKekHex = "4455667788990011aabbccddeeff22334455667788990011aabbccddeeff2233";
  const char *pcSecA = "{\"secret\":\"BootUnavailKeep#836\",\"scope\":\"r2d.boot.unavail\"}";

  test__make_tmp_dir("bootunavail", acRoot, sizeof(acRoot));
  (void)snprintf(acReg, sizeof(acReg), "%s/accounts_registry.json", acRoot);
  dm_set_loop_thread();
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.pcBindHost = "127.0.0.1";
  stCfg.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stCfg.pcRootDataDir = acRoot;
  stCfg.pcDataDir = acRoot;
  stCfg.pcVaultKekEnv = pcEnvName;
  ASSERT_EQ_INT(test__boot_cycle(&stCfg, acRoot, pcEnvName, pcKekHex, &stBoot1), 0);
  bf_str_copy(acAcctA, sizeof(acAcctA), stBoot1.acActiveAccountID);
  (void)snprintf(acVaultA, sizeof(acVaultA), "%s/vault.bfvs", stBoot1.acAccountDataDir);
  {
    static const char s_acProj[] = "{\"name\":\"Proj_Boot_Unavail_Keep\"}";
    ASSERT_EQ_INT(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_CREATE, s_acProj,
                                            strlen(s_acProj), &stResp),
                  DM_OK);
    bf_api_local_rpc_resp_free(&stResp);
  }
  memcpy(au8Pay, pcSecA, strlen(pcSecA));
  ASSERT_EQ_INT(
      gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, au8Pay, strlen(pcSecA), acRef, sizeof(acRef)),
      DM_OK);
  ASSERT_TRUE(DM_TRUE == test__path_exists(acVaultA));

  /* Pre-commit DELETING persisted in keyring; registry still ACTIVE */
  ASSERT_EQ_INT(gate_acct_vault_begin_remove(acAcctA), DM_OK);
  ASSERT_EQ_INT(dm_fs_read_file(acReg, 0u, &pcSavedReg, &uSavedRegLen), DM_OK);
  test__teardown_cycle();

  /* Boot #1 with corrupt registry: retryable error, vault closed, original vault.bfvs intact */
  ASSERT_EQ_INT(dm_fs_write_atomic(acReg, "{corrupt_boot_registry", 22u, 0600), DM_OK);
  ASSERT_EQ_INT(dm_os_setenv(pcEnvName, pcKekHex), 0);
  ASSERT_TRUE(DM_OK != bf_main_vault_kek_boot_init(&stCfg));
  ASSERT_TRUE(DM_FALSE == gate_acct_vault_is_unlocked());
  ASSERT_TRUE(DM_TRUE == test__path_exists(acVaultA));

  /* Boot #2 with missing registry: retryable error, vault closed, original vault.bfvs intact */
  ASSERT_EQ_INT(dm_fs_rm_rf(acReg), DM_OK);
  ASSERT_EQ_INT(dm_os_setenv(pcEnvName, pcKekHex), 0);
  ASSERT_TRUE(DM_OK != bf_main_vault_kek_boot_init(&stCfg));
  ASSERT_TRUE(DM_FALSE == gate_acct_vault_is_unlocked());
  ASSERT_TRUE(DM_TRUE == test__path_exists(acVaultA));

  /* Restore readable registry -> next boot recovers original identity, project & secret */
  ASSERT_EQ_INT(dm_fs_write_atomic(acReg, pcSavedReg, uSavedRegLen, 0600), DM_OK);
  dm_free(pcSavedReg);
  ASSERT_EQ_INT(test__boot_cycle(&stCfg, acRoot, pcEnvName, pcKekHex, &stBoot2), 0);
  ASSERT_EQ_STR(stBoot2.acActiveAccountID, acAcctA);
  ASSERT_EQ_INT((int)stBoot2.u32DeletingResumed, 0);
  ASSERT_TRUE(DM_TRUE == test__path_exists(acVaultA));
  ASSERT_EQ_INT(gate_vault_fetch_for_fill(acRef, acPlain, sizeof(acPlain), &uPlainLen), DM_OK);
  ASSERT_EQ_STR(acPlain, "BootUnavailKeep#836");
  ASSERT_EQ_INT(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_LIST, "{}", 2u, &stResp),
                DM_OK);
  ASSERT_TRUE(NULL != strstr(stResp.pcJson, "Proj_Boot_Unavail_Keep"));
  bf_api_local_rpc_resp_free(&stResp);

  test__teardown_cycle();
  (void)dm_fs_rm_rf(acRoot);
  return 0;
}

int main(void)
{
  char acFakeHome[384], acOldHome[384] = {0}, acOldProf[384] = {0}, acOldData[384] = {0};
  size_t uL1 = sizeof(acOldHome), uL2 = sizeof(acOldProf), uL3 = sizeof(acOldData);
  bool_t bHadHome = (0 == dm_os_getenv("HOME", acOldHome, &uL1)) ? DM_TRUE : DM_FALSE;
  bool_t bHadProf = (0 == dm_os_getenv("USERPROFILE", acOldProf, &uL2)) ? DM_TRUE : DM_FALSE;
  bool_t bHadData = (0 == dm_os_getenv("BOTFLOW_DATA_DIR", acOldData, &uL3)) ? DM_TRUE : DM_FALSE;
  int iFail = 0;

  dm_mem_tag_init();
  bf_mem_tags_init();

  /* Zero host pollution: redirect HOME, USERPROFILE & BOTFLOW_DATA_DIR to isolated temp dir */
  test__make_tmp_dir("home", acFakeHome, sizeof(acFakeHome));
  (void)dm_os_setenv("HOME", acFakeHome);
  (void)dm_os_setenv("USERPROFILE", acFakeHome);
  (void)dm_os_setenv("BOTFLOW_DATA_DIR", acFakeHome);

  if (0 != test__case1_vault_kek_env_scrub_and_modes())
    iFail++;
  if (0 != test__case2_legacy_v310_migration_boot())
    iFail++;
  if (0 != test__case3_corrupt_b_rollback_a_preserves_a())
    iFail++;
  if (0 != test__case4_deleting_tombstone_and_switch_commit_and_exit42())
    iFail++;
  if (0 != test__case5_same_pid_rebind_3x_and_corrupt_vault_rollback())
    iFail++;
  if (0 != test__case6_last_account_removal_fresh_default_profile())
    iFail++;
  if (0 != test__case7_pre_commit_crash_boot_reconcile_restores_usable_account())
    iFail++;
  if (0 != test__case8_post_commit_restart_all_topologies_idempotent())
    iFail++;
  if (0 != test__case9_boot_unavailable_registry_preserves_and_recovers())
    iFail++;

  (void)dm_loop_close(dm_default_loop());
  dm_library_shutdown();

  (void)dm_os_setenv("HOME", (DM_TRUE == bHadHome) ? acOldHome : "");
  (void)dm_os_setenv("USERPROFILE", (DM_TRUE == bHadProf) ? acOldProf : "");
  (void)dm_os_setenv("BOTFLOW_DATA_DIR", (DM_TRUE == bHadData) ? acOldData : "");
  (void)dm_fs_rm_rf(acFakeHome);

  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak detected: %llu bytes\n",
            (unsigned long long)dm_mem_leaked_bytes());
    iFail++;
  }
  if (0 == iFail)
    printf("[PASS] test_bf836_boot_rollback (9/9 cases, 0B leak)\n");
  return (0 == iFail) ? 0 : 1;
}
