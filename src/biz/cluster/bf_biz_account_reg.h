/**
 ******************************************************************************
 * @file    bf_biz_account_reg.h
 * @brief   BF-836 Multi-Account Registry (<root>/accounts_registry.json),
 *          v3.1.0 zero-data-loss WAL-truncate migration, atomic switch/rollback
 *          state machine, DELETING tombstone resume, and R1 isolation hooks.
 ******************************************************************************
 */
#ifndef BF_BIZ_ACCOUNT_REG_H
#define BF_BIZ_ACCOUNT_REG_H

#include <dm/db.h>
#include <dm/errno.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_ACCT_REG_SCHEMA_VER 1u
#define BF_ACCT_REG_MAX 16u
#define BF_ACCT_ID_LEN 21u /* "acct_" (5) + 16 lowercase hex */
#define BF_ACCT_ID_CAP 32u
#define BF_ACCT_NAME_CAP 128u
#define BF_ACCT_TAG_PREFIX_CAP 16u
#define BF_ACCT_AVATAR_SUMMARY_CAP 128u
#define BF_ACCT_PATH_CAP 512u
#define BF_ACCT_STAGE_CAP 32u
#define BF_ACCT_ERR_DETAIL_CAP 160u
#define BF_CLI_EXIT_ACCOUNT_SWITCH 42

typedef enum bf_acct_state
{
  BF_ACCT_ST_ACTIVE = 0,
  BF_ACCT_ST_MIGRATING = 1,
  BF_ACCT_ST_DELETING = 2
} bf_acct_state_et;

typedef enum bf_acct_switch_txn
{
  BF_ACCT_TXN_COMMITTED = 0,
  BF_ACCT_TXN_SWITCHING = 1,
  BF_ACCT_TXN_ROLLED_BACK = 2
} bf_acct_switch_txn_et;

typedef struct bf_acct_reg_entry
{
  char acAccountID[BF_ACCT_ID_CAP];
  char acAccountName[BF_ACCT_NAME_CAP];
  char acGroupTagPrefix[BF_ACCT_TAG_PREFIX_CAP];
  char acAvatarSummary[BF_ACCT_AVATAR_SUMMARY_CAP];
  bool_t bEnrolled;
  bool_t bIsLocalDefault;
  bf_acct_state_et eState;
  int64 i64CreatedMs;
  int64 i64LastActiveMs;
} bf_acct_reg_entry_st;

typedef struct bf_acct_switch_err
{
  bool_t bHasError;
  char acTargetAccountID[BF_ACCT_ID_CAP];
  int32 i32ErrCode;
  char acStage[BF_ACCT_STAGE_CAP];
  char acDetail[BF_ACCT_ERR_DETAIL_CAP];
  int64 i64TsMs;
} bf_acct_switch_err_st;

typedef struct bf_acct_reg_snapshot
{
  uint32 u32SchemaVersion;
  char acActiveAccountID[BF_ACCT_ID_CAP];
  char acPreviousAccountID[BF_ACCT_ID_CAP];
  bf_acct_switch_txn_et eSwitchTxnState;
  bf_acct_switch_err_st stLastSwitchErr;
  bf_acct_reg_entry_st astAccounts[BF_ACCT_REG_MAX];
  uint32 u32AccountCount;
  char aacPendingCleanupIDs[BF_ACCT_REG_MAX][BF_ACCT_ID_CAP];
  uint32 u32PendingCleanupCount;
} bf_acct_reg_snapshot_st;

typedef struct bf_acct_boot_res
{
  char acRootDataDir[BF_ACCT_PATH_CAP];
  char acActiveAccountID[BF_ACCT_ID_CAP];
  char acAccountDataDir[BF_ACCT_PATH_CAP];
  bool_t bMigratedFromLegacy;
  bool_t bRecoveredCrash;
  bool_t bSwitchPendingCommit;
  uint32 u32DeletingResumed;
} bf_acct_boot_res_st;

/* Strict ^acct_[0-9a-f]{16}$ validation and CSPRNG generator */
bool_t bf_acct_id_valid(dm_in const char *pcAccountID);
int bf_acct_id_generate(dm_out char *pcOut, dm_in size_t uCap);
int bf_acct_reg_resolve_account_dir(dm_in const char *pcRootDir, dm_in const char *pcAccountID,
                                    dm_out char *pcDirOut, dm_in size_t uCap);

/* Boot resolver: legacy v3.1.0 WAL-truncate migration, crash resume & DELETING cleanup */
int bf_acct_reg_boot_resolve(dm_in const char *pcRootDir, dm_out bf_acct_boot_res_st *pstOut);

/* Atomic registry load/save & CRUD */
int bf_acct_reg_load(dm_in const char *pcRootDir, dm_out bf_acct_reg_snapshot_st *pstOut);
int bf_acct_reg_save(dm_in const char *pcRootDir, dm_in const bf_acct_reg_snapshot_st *pstSnap);
int bf_acct_reg_create(dm_in const char *pcRootDir, dm_in const char *pcAccountName,
                       dm_in const char *pcGroupTagPrefixOpt, dm_in bool_t bEnrolled,
                       dm_out bf_acct_reg_entry_st *pstEntryOut);
int bf_acct_reg_update_active_meta(dm_in const char *pcRootDir, dm_in const char *pcAccountID,
                                   dm_in const char *pcAccountNameOpt,
                                   dm_in const char *pcGroupTagPrefixOpt, dm_in int iEnrolledOpt,
                                   dm_in const char *pcAvatarSummaryOpt);

/* Switch state machine: prepare -> commit / exact rollback */
int bf_acct_reg_prepare_switch(dm_in const char *pcRootDir, dm_in const char *pcTargetAccountID,
                               dm_out char *pcFromAcctOut, dm_in size_t uFromCap);
int bf_acct_reg_commit_switch(dm_in const char *pcRootDir);
int bf_acct_reg_rollback_switch(dm_in const char *pcRootDir, dm_in int32 i32ErrCode,
                                dm_in const char *pcStage, dm_in const char *pcDetailOpt,
                                dm_out char *pcRestoredAcctOut, dm_in size_t uCap);

/* Crash-safe removal: DELETING tombstone -> zero-wipe + rm_rf + pending_cleanup_account_ids */
int bf_acct_reg_mark_deleting(dm_in const char *pcRootDir, dm_in const char *pcAccountID,
                              dm_in const char *pcConfirmName);
int bf_acct_reg_mark_deleting_ex(dm_in const char *pcRootDir, dm_in const char *pcAccountID,
                                 dm_in const char *pcConfirmName,
                                 dm_in const char *pcFallbackAcctOpt);
int bf_acct_reg_execute_deleting_wipe(dm_in const char *pcRootDir, dm_in const char *pcAccountID);
uint32 bf_acct_reg_sweep_deleting(dm_in const char *pcRootDir);
int bf_acct_reg_ack_cleanup(dm_in const char *pcRootDir, dm_in const char *pcAccountID);
/* 3-state vault reconciliation callback: >0 KEEP, 0 CONFIRMED_DELETE, <0 UNAVAILABLE_ERROR */
int bf_acct_reg_vault_keep_cb(dm_in const char *pcAcctID, dm_io void *pvRootDir);

/* Runtime root marker (used by sync/cluster unenrolled fail-closed gate) */
bool_t bf_acct_reg_has_active_root(void);

/* Cross-module R1 isolation & migration helpers */
void bf_cluster_sync_quiesce_for_switch(void);
void blob_peer_reset_all(void);
int bf_ws_rewrite_migrated_paths_db(dm_in dm_db_st *pstDb, dm_in const char *pcOldRoot,
                                    dm_in const char *pcNewAcctDir);

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_ACCOUNT_REG_H */
