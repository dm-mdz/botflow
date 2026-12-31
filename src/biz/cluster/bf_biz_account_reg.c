/**
 ******************************************************************************
 * @file    bf_biz_account_reg.c
 * @brief   BF-836 Multi-Account Registry (<root>/accounts_registry.json),
 *          v3.1.0 zero-data-loss WAL-truncate migration, atomic switch/rollback
 *          state machine, and crash-safe DELETING tombstone zero-wipe cleanup.
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.acct.reg"

#include "bf_biz_account_reg.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"
#include "common/bf_jbuf.h"

#include <dm.h>
#include <dm/codec.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <string.h>

#define BF__ACCT_REG_FILE "accounts_registry.json"
#define BF__ACCT_MIG_FILE "accounts_registry.migrating.json"
#define BF__ACCT_JSON_MAX (256u * 1024u)
#define BF__ACCT_WIPE_CHUNK 4096u
#define BF__ACCT_SQLITE_MAGIC "SQLite format 3"
#define BF__ACCT_MIG_ITEMS_MAX 64u

static struct
{
  bool_t bHasActiveRoot;
  char acRootDir[BF_ACCT_PATH_CAP];
} g_stAcctReg;

bool_t bf_acct_id_valid(dm_in const char *pcAccountID)
{
  size_t uI = 0u;
  if ((NULL == pcAccountID) || (BF_ACCT_ID_LEN != strlen(pcAccountID)) ||
      (0 != strncmp(pcAccountID, "acct_", 5u)))
    return DM_FALSE;
  for (uI = 5u; uI < BF_ACCT_ID_LEN; uI++)
  {
    char c = pcAccountID[uI];
    if (!(((c >= '0') && (c <= '9')) || ((c >= 'a') && (c <= 'f'))))
      return DM_FALSE;
  }
  return DM_TRUE;
}

int bf_acct_id_generate(dm_out char *pcOut, dm_in size_t uCap)
{
  uint8 au8Rand[8];
  int iN = 0;
  if ((NULL == pcOut) || (uCap <= BF_ACCT_ID_LEN))
    return DM_INVALID;
  memset(au8Rand, 0, sizeof(au8Rand));
  if (DM_OK != dm_crypto_random(au8Rand, sizeof(au8Rand)))
    return DM_FAILD;
  iN = snprintf(pcOut, uCap, "acct_%02x%02x%02x%02x%02x%02x%02x%02x", (unsigned)au8Rand[0],
                (unsigned)au8Rand[1], (unsigned)au8Rand[2], (unsigned)au8Rand[3],
                (unsigned)au8Rand[4], (unsigned)au8Rand[5], (unsigned)au8Rand[6],
                (unsigned)au8Rand[7]);
  dm_crypto_zero(au8Rand, sizeof(au8Rand));
  if ((iN != (int)BF_ACCT_ID_LEN) || ((size_t)iN >= uCap))
  {
    pcOut[0] = '\0';
    return DM_OVERFLOW;
  }
  return DM_OK;
}

static bool_t bf__acct_path_exists(dm_in const char *pcPath, dm_out bool_t *pbIsDirOpt)
{
  dm_fs_st stFs;
  if (NULL != pbIsDirOpt)
    *pbIsDirOpt = DM_FALSE;
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return DM_FALSE;
  memset(&stFs, 0, sizeof(stFs));
  if (0 == dm_fs_stat(NULL, &stFs, pcPath, NULL))
  {
    if (NULL != pbIsDirOpt)
      *pbIsDirOpt = (S_IFDIR == (stFs.statbuf.st_mode & S_IFMT)) ? DM_TRUE : DM_FALSE;
    dm_fs_req_cleanup(&stFs);
    return DM_TRUE;
  }
  dm_fs_req_cleanup(&stFs);
  return DM_FALSE;
}

static void bf__acct_unlink_quiet(dm_in const char *pcPath)
{
  dm_fs_st stFs;
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return;
  memset(&stFs, 0, sizeof(stFs));
  (void)dm_fs_unlink(NULL, &stFs, pcPath, NULL);
  dm_fs_req_cleanup(&stFs);
}

static int bf__acct_join_path(dm_in const char *pcBase, dm_in const char *pcRel, dm_out char *pcOut,
                              dm_in size_t uCap)
{
  int iN = 0;
  size_t uBLen = 0u;
  char cLast = '\0';
  if ((NULL == pcBase) || ('\0' == pcBase[0]) || (NULL == pcRel) || ('\0' == pcRel[0]) ||
      (NULL == pcOut) || (0u == uCap))
    return DM_INVALID;
  uBLen = strlen(pcBase);
  cLast = pcBase[uBLen - 1u];
  iN = (('/' == cLast) || ('\\' == cLast)) ? snprintf(pcOut, uCap, "%s%s", pcBase, pcRel)
                                           : snprintf(pcOut, uCap, "%s/%s", pcBase, pcRel);
  return ((iN > 0) && ((size_t)iN < uCap)) ? DM_OK : DM_OVERFLOW;
}

int bf_acct_reg_resolve_account_dir(dm_in const char *pcRootDir, dm_in const char *pcAccountID,
                                    dm_out char *pcDirOut, dm_in size_t uCap)
{
  char acAccountsRoot[BF_ACCT_PATH_CAP];
  int iRc = DM_OK;
  if ((NULL == pcRootDir) || ('\0' == pcRootDir[0]) || (DM_FALSE == bf_acct_id_valid(pcAccountID)))
    return DM_INVALID;
  if (DM_OK !=
      (iRc = bf__acct_join_path(pcRootDir, "accounts", acAccountsRoot, sizeof(acAccountsRoot))))
    return iRc;
  return bf__acct_join_path(acAccountsRoot, pcAccountID, pcDirOut, uCap);
}

static const char *bf__acct_state_str(dm_in bf_acct_state_et eSt)
{
  if (BF_ACCT_ST_MIGRATING == eSt)
    return "migrating";
  if (BF_ACCT_ST_DELETING == eSt)
    return "DELETING";
  return "active";
}

static bf_acct_state_et bf__acct_state_parse(dm_in const char *pcStr)
{
  if ((NULL != pcStr) && (0 == strcmp(pcStr, "migrating")))
    return BF_ACCT_ST_MIGRATING;
  if ((NULL != pcStr) && ((0 == strcmp(pcStr, "DELETING")) || (0 == strcmp(pcStr, "removing"))))
    return BF_ACCT_ST_DELETING;
  return BF_ACCT_ST_ACTIVE;
}

static const char *bf__acct_txn_str(dm_in bf_acct_switch_txn_et eTxn)
{
  if (BF_ACCT_TXN_SWITCHING == eTxn)
    return "switching";
  if (BF_ACCT_TXN_ROLLED_BACK == eTxn)
    return "rolled_back";
  return "committed";
}

static bf_acct_switch_txn_et bf__acct_txn_parse(dm_in const char *pcStr)
{
  if ((NULL != pcStr) && (0 == strcmp(pcStr, "switching")))
    return BF_ACCT_TXN_SWITCHING;
  if ((NULL != pcStr) && (0 == strcmp(pcStr, "rolled_back")))
    return BF_ACCT_TXN_ROLLED_BACK;
  return BF_ACCT_TXN_COMMITTED;
}

static bf_acct_reg_entry_st *bf__acct_find_entry(dm_io bf_acct_reg_snapshot_st *pstSnap,
                                                 dm_in const char *pcAccountID)
{
  uint32 u32I = 0u;
  if ((NULL == pstSnap) || (NULL == pcAccountID) || ('\0' == pcAccountID[0]))
    return NULL;
  for (u32I = 0u; u32I < pstSnap->u32AccountCount; u32I++)
  {
    if (0 == strcmp(pstSnap->astAccounts[u32I].acAccountID, pcAccountID))
      return &pstSnap->astAccounts[u32I];
  }
  return NULL;
}

static void bf__acct_add_pending_cleanup(dm_io bf_acct_reg_snapshot_st *pstSnap,
                                         dm_in const char *pcAccountID)
{
  uint32 u32I = 0u;
  if ((NULL == pstSnap) || (DM_FALSE == bf_acct_id_valid(pcAccountID)))
    return;
  for (u32I = 0u; u32I < pstSnap->u32PendingCleanupCount; u32I++)
  {
    if (0 == strcmp(pstSnap->aacPendingCleanupIDs[u32I], pcAccountID))
      return;
  }
  if (pstSnap->u32PendingCleanupCount < BF_ACCT_REG_MAX)
  {
    bf_str_copy(pstSnap->aacPendingCleanupIDs[pstSnap->u32PendingCleanupCount], BF_ACCT_ID_CAP,
                pcAccountID);
    pstSnap->u32PendingCleanupCount++;
  }
}

static int bf__acct_parse_registry_json(dm_in const char *pcRaw, dm_in size_t uLen,
                                        dm_out bf_acct_reg_snapshot_st *pstOut)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcErrTarget = NULL;
  const char *pcErrStage = NULL;
  int iErr = DM_OK;
  uint32 u32I = 0u;

  memset(pstOut, 0, sizeof(*pstOut));
  pstDoc = dm_json_read(pcRaw, uLen, BF__ACCT_JSON_MAX, &iErr);
  if (NULL == pstDoc)
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  pstRoot = dm_json_doc_root(pstDoc);
  pstOut->u32SchemaVersion =
      (uint32)dm_json_u64(pstRoot, "/schema_version", BF_ACCT_REG_SCHEMA_VER);
  bf_str_copy(pstOut->acActiveAccountID, sizeof(pstOut->acActiveAccountID),
              dm_json_str(pstRoot, "/active_account_id", ""));
  bf_str_copy(pstOut->acPreviousAccountID, sizeof(pstOut->acPreviousAccountID),
              dm_json_str(pstRoot, "/previous_account_id", ""));
  pstOut->eSwitchTxnState = bf__acct_txn_parse(dm_json_str(pstRoot, "/switch_txn_state", ""));

  pcErrTarget = dm_json_str(pstRoot, "/last_switch_error/target_account_id", "");
  pcErrStage = dm_json_str(pstRoot, "/last_switch_error/stage", "");
  if (('\0' != pcErrTarget[0]) || ('\0' != pcErrStage[0]))
  {
    pstOut->stLastSwitchErr.bHasError = DM_TRUE;
    bf_str_copy(pstOut->stLastSwitchErr.acTargetAccountID,
                sizeof(pstOut->stLastSwitchErr.acTargetAccountID), pcErrTarget);
    pstOut->stLastSwitchErr.i32ErrCode = (int32)dm_json_int(pstRoot, "/last_switch_error/code", 0);
    bf_str_copy(pstOut->stLastSwitchErr.acStage, sizeof(pstOut->stLastSwitchErr.acStage),
                pcErrStage);
    bf_str_copy(pstOut->stLastSwitchErr.acDetail, sizeof(pstOut->stLastSwitchErr.acDetail),
                dm_json_str(pstRoot, "/last_switch_error/detail", ""));
    pstOut->stLastSwitchErr.i64TsMs = dm_json_int(pstRoot, "/last_switch_error/ts_ms", 0);
  }

  for (u32I = 0u; (u32I < BF_ACCT_REG_MAX) && (pstOut->u32AccountCount < BF_ACCT_REG_MAX); u32I++)
  {
    char acPtr[64];
    const char *pcId = NULL;
    bf_acct_reg_entry_st *pstE = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/accounts/%u/account_id", (unsigned)u32I);
    pcId = dm_json_str(pstRoot, acPtr, "");
    if ('\0' == pcId[0])
      break;
    if (DM_FALSE == bf_acct_id_valid(pcId))
      continue;
    pstE = &pstOut->astAccounts[pstOut->u32AccountCount++];
    bf_str_copy(pstE->acAccountID, sizeof(pstE->acAccountID), pcId);
    (void)snprintf(acPtr, sizeof(acPtr), "/accounts/%u/account_name", (unsigned)u32I);
    bf_str_copy(pstE->acAccountName, sizeof(pstE->acAccountName), dm_json_str(pstRoot, acPtr, ""));
    (void)snprintf(acPtr, sizeof(acPtr), "/accounts/%u/group_tag_prefix", (unsigned)u32I);
    bf_str_copy(pstE->acGroupTagPrefix, sizeof(pstE->acGroupTagPrefix),
                dm_json_str(pstRoot, acPtr, ""));
    (void)snprintf(acPtr, sizeof(acPtr), "/accounts/%u/avatar_summary", (unsigned)u32I);
    bf_str_copy(pstE->acAvatarSummary, sizeof(pstE->acAvatarSummary),
                dm_json_str(pstRoot, acPtr, ""));
    (void)snprintf(acPtr, sizeof(acPtr), "/accounts/%u/enrolled", (unsigned)u32I);
    pstE->bEnrolled = dm_json_bool(pstRoot, acPtr, DM_FALSE);
    (void)snprintf(acPtr, sizeof(acPtr), "/accounts/%u/is_local_default", (unsigned)u32I);
    pstE->bIsLocalDefault = dm_json_bool(pstRoot, acPtr, DM_FALSE);
    (void)snprintf(acPtr, sizeof(acPtr), "/accounts/%u/state", (unsigned)u32I);
    pstE->eState = bf__acct_state_parse(dm_json_str(pstRoot, acPtr, "active"));
    (void)snprintf(acPtr, sizeof(acPtr), "/accounts/%u/created_ms", (unsigned)u32I);
    pstE->i64CreatedMs = dm_json_int(pstRoot, acPtr, 0);
    (void)snprintf(acPtr, sizeof(acPtr), "/accounts/%u/last_active_ms", (unsigned)u32I);
    pstE->i64LastActiveMs = dm_json_int(pstRoot, acPtr, 0);
  }

  for (u32I = 0u; u32I < BF_ACCT_REG_MAX; u32I++)
  {
    char acPtr[64];
    const char *pcCleanId = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/pending_cleanup_account_ids/%u", (unsigned)u32I);
    pcCleanId = dm_json_str(pstRoot, acPtr, "");
    if ('\0' == pcCleanId[0])
      break;
    bf__acct_add_pending_cleanup(pstOut, pcCleanId);
  }
  dm_json_doc_free(pstDoc);
  return DM_OK;
}

int bf_acct_reg_load(dm_in const char *pcRootDir, dm_out bf_acct_reg_snapshot_st *pstOut)
{
  char acPath[BF_ACCT_PATH_CAP];
  char *pcRaw = NULL;
  size_t uLen = 0u;
  int iRc = DM_OK;

  if ((NULL == pcRootDir) || ('\0' == pcRootDir[0]) || (NULL == pstOut))
    return DM_INVALID;
  if (DM_OK != (iRc = bf__acct_join_path(pcRootDir, BF__ACCT_REG_FILE, acPath, sizeof(acPath))))
    return iRc;
  if (DM_OK != (iRc = dm_fs_read_file(acPath, BF__ACCT_JSON_MAX, &pcRaw, &uLen)))
    return iRc;
  iRc = bf__acct_parse_registry_json(pcRaw, uLen, pstOut);
  dm_free(pcRaw);
  return iRc;
}

int bf_acct_reg_save(dm_in const char *pcRootDir, dm_in const bf_acct_reg_snapshot_st *pstSnap)
{
  char acPath[BF_ACCT_PATH_CAP];
  bf_jbuf_st stJb;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((NULL == pcRootDir) || ('\0' == pcRootDir[0]) || (NULL == pstSnap))
    return DM_INVALID;
  if ((DM_OK != (iRc = dm_fs_mkdir_p(pcRootDir, 0700))) ||
      (DM_OK != (iRc = bf__acct_join_path(pcRootDir, BF__ACCT_REG_FILE, acPath, sizeof(acPath)))))
    return iRc;
  if (DM_OK != (iRc = bf_jbuf_init(&stJb, 1024u, DM_MEM_TAG_SCENARIO)))
    return iRc;

  (void)bf_jbuf_append_s(&stJb, "{\"schema_version\":");
  (void)bf_jbuf_append_u64(&stJb, (0u != pstSnap->u32SchemaVersion) ? pstSnap->u32SchemaVersion
                                                                    : BF_ACCT_REG_SCHEMA_VER);
  (void)bf_jbuf_append_s(&stJb, ",\"active_account_id\":");
  (void)bf_jbuf_append_json_str(&stJb, pstSnap->acActiveAccountID);
  (void)bf_jbuf_append_s(&stJb, ",\"previous_account_id\":");
  (void)bf_jbuf_append_json_str(&stJb, pstSnap->acPreviousAccountID);
  (void)bf_jbuf_append_s(&stJb, ",\"switch_txn_state\":");
  (void)bf_jbuf_append_json_str(&stJb, bf__acct_txn_str(pstSnap->eSwitchTxnState));

  if (DM_TRUE == pstSnap->stLastSwitchErr.bHasError)
  {
    (void)bf_jbuf_append_s(&stJb, ",\"last_switch_error\":{\"target_account_id\":");
    (void)bf_jbuf_append_json_str(&stJb, pstSnap->stLastSwitchErr.acTargetAccountID);
    (void)bf_jbuf_append_s(&stJb, ",\"code\":");
    (void)bf_jbuf_append_i64(&stJb, (int64)pstSnap->stLastSwitchErr.i32ErrCode);
    (void)bf_jbuf_append_s(&stJb, ",\"stage\":");
    (void)bf_jbuf_append_json_str(&stJb, pstSnap->stLastSwitchErr.acStage);
    (void)bf_jbuf_append_s(&stJb, ",\"detail\":");
    (void)bf_jbuf_append_json_str(&stJb, pstSnap->stLastSwitchErr.acDetail);
    (void)bf_jbuf_append_s(&stJb, ",\"ts_ms\":");
    (void)bf_jbuf_append_i64(&stJb, pstSnap->stLastSwitchErr.i64TsMs);
    (void)bf_jbuf_append_c(&stJb, '}');
  }
  else
  {
    (void)bf_jbuf_append_s(&stJb, ",\"last_switch_error\":null");
  }

  (void)bf_jbuf_append_s(&stJb, ",\"accounts\":[");
  for (u32I = 0u; u32I < pstSnap->u32AccountCount; u32I++)
  {
    const bf_acct_reg_entry_st *pstE = &pstSnap->astAccounts[u32I];
    if (u32I > 0u)
      (void)bf_jbuf_append_c(&stJb, ',');
    (void)bf_jbuf_append_s(&stJb, "{\"account_id\":");
    (void)bf_jbuf_append_json_str(&stJb, pstE->acAccountID);
    (void)bf_jbuf_append_s(&stJb, ",\"account_name\":");
    (void)bf_jbuf_append_json_str(&stJb, pstE->acAccountName);
    (void)bf_jbuf_append_s(&stJb, ",\"group_tag_prefix\":");
    (void)bf_jbuf_append_json_str(&stJb, pstE->acGroupTagPrefix);
    (void)bf_jbuf_append_s(&stJb, ",\"avatar_summary\":");
    (void)bf_jbuf_append_json_str(&stJb, pstE->acAvatarSummary);
    (void)bf_jbuf_append_s(&stJb, (DM_TRUE == pstE->bEnrolled) ? ",\"enrolled\":true"
                                                               : ",\"enrolled\":false");
    (void)bf_jbuf_append_s(&stJb, (DM_TRUE == pstE->bIsLocalDefault)
                                      ? ",\"is_local_default\":true"
                                      : ",\"is_local_default\":false");
    (void)bf_jbuf_append_s(&stJb, ",\"state\":");
    (void)bf_jbuf_append_json_str(&stJb, bf__acct_state_str(pstE->eState));
    (void)bf_jbuf_append_s(&stJb, ",\"created_ms\":");
    (void)bf_jbuf_append_i64(&stJb, pstE->i64CreatedMs);
    (void)bf_jbuf_append_s(&stJb, ",\"last_active_ms\":");
    (void)bf_jbuf_append_i64(&stJb, pstE->i64LastActiveMs);
    (void)bf_jbuf_append_c(&stJb, '}');
  }
  (void)bf_jbuf_append_s(&stJb, "],\"pending_cleanup_account_ids\":[");
  for (u32I = 0u; u32I < pstSnap->u32PendingCleanupCount; u32I++)
  {
    if (u32I > 0u)
      (void)bf_jbuf_append_c(&stJb, ',');
    (void)bf_jbuf_append_json_str(&stJb, pstSnap->aacPendingCleanupIDs[u32I]);
  }
  (void)bf_jbuf_append_s(&stJb, "]}");

  if (DM_TRUE == stJb.bOom)
  {
    bf_jbuf_fini(&stJb);
    return DM_ALLOC;
  }
  iRc = dm_fs_write_atomic(acPath, stJb.pcBuf, stJb.uLen, 0600);
  bf_jbuf_fini(&stJb);
  return iRc;
}

static void bf__acct_secure_wipe_file(dm_in const char *pcPath)
{
  dm_fs_st stStat;
  dm_fs_st stReq;
  uint64 u64Size = 0u;
  uint64 u64Off = 0u;
  int iFd = -1;
  uint8 au8Zeros[BF__ACCT_WIPE_CHUNK];

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return;
  memset(&stStat, 0, sizeof(stStat));
  if (0 != dm_fs_stat(NULL, &stStat, pcPath, NULL))
  {
    dm_fs_req_cleanup(&stStat);
    return;
  }
  if (S_IFREG != (stStat.statbuf.st_mode & S_IFMT))
  {
    dm_fs_req_cleanup(&stStat);
    return;
  }
  u64Size = (uint64)stStat.statbuf.st_size;
  dm_fs_req_cleanup(&stStat);

  if (u64Size > 0u)
  {
    memset(&stReq, 0, sizeof(stReq));
    iFd = dm_fs_open(NULL, &stReq, pcPath, UV_FS_O_RDWR, 0600, NULL);
    dm_fs_req_cleanup(&stReq);
    if (iFd >= 0)
    {
      memset(au8Zeros, 0, sizeof(au8Zeros));
      while (u64Off < u64Size)
      {
        uint32 u32Chunk = ((u64Size - u64Off) > (uint64)sizeof(au8Zeros))
                              ? (uint32)sizeof(au8Zeros)
                              : (uint32)(u64Size - u64Off);
        dm_buf_st stBuf = dm_buf_init((char *)au8Zeros, u32Chunk);
        memset(&stReq, 0, sizeof(stReq));
        (void)dm_fs_write(NULL, &stReq, (dm_file)iFd, &stBuf, 1u, (int64)u64Off, NULL);
        dm_fs_req_cleanup(&stReq);
        u64Off += (uint64)u32Chunk;
      }
      memset(&stReq, 0, sizeof(stReq));
      (void)dm_fs_fsync(NULL, &stReq, (dm_file)iFd, NULL);
      dm_fs_req_cleanup(&stReq);
      memset(&stReq, 0, sizeof(stReq));
      (void)dm_fs_close(NULL, &stReq, (dm_file)iFd, NULL);
      dm_fs_req_cleanup(&stReq);
    }
  }
  bf__acct_unlink_quiet(pcPath);
}

static int bf__acct_probe_target_db_header(dm_in const char *pcAcctDir)
{
  char acDbPath[BF_ACCT_PATH_CAP];
  dm_fs_st stStat;
  dm_fs_st stReq;
  int iFd = -1;
  char acHdr[16];
  dm_buf_st stBuf;
  int iRead = 0;

  if (DM_OK != bf__acct_join_path(pcAcctDir, "botflow.db", acDbPath, sizeof(acDbPath)))
    return DM_OVERFLOW;
  memset(&stStat, 0, sizeof(stStat));
  if (0 != dm_fs_stat(NULL, &stStat, acDbPath, NULL))
  {
    dm_fs_req_cleanup(&stStat);
    return DM_OK;
  }
  if ((S_IFREG != (stStat.statbuf.st_mode & S_IFMT)) || (stStat.statbuf.st_size < 100))
  {
    dm_fs_req_cleanup(&stStat);
    return DM_INVALID;
  }
  dm_fs_req_cleanup(&stStat);

  memset(&stReq, 0, sizeof(stReq));
  iFd = dm_fs_open(NULL, &stReq, acDbPath, UV_FS_O_RDONLY, 0, NULL);
  dm_fs_req_cleanup(&stReq);
  if (iFd < 0)
    return DM_IO;
  memset(acHdr, 0, sizeof(acHdr));
  stBuf = dm_buf_init(acHdr, (unsigned int)sizeof(acHdr));
  memset(&stReq, 0, sizeof(stReq));
  iRead = dm_fs_read(NULL, &stReq, (dm_file)iFd, &stBuf, 1u, 0, NULL);
  dm_fs_req_cleanup(&stReq);
  memset(&stReq, 0, sizeof(stReq));
  (void)dm_fs_close(NULL, &stReq, (dm_file)iFd, NULL);
  dm_fs_req_cleanup(&stReq);
  return ((iRead >= 16) && (0 == memcmp(acHdr, BF__ACCT_SQLITE_MAGIC, 16u))) ? DM_OK : DM_INVALID;
}

static void bf__acct_derive_tag_prefix(dm_in const char *pcGroupKeyRef, dm_out char *pcPrefixOut,
                                       dm_in size_t uCap)
{
  dm_crypto_hkdf_opt_st stHkdf;
  uint8 au8Tag[16];

  if ((NULL == pcPrefixOut) || (uCap < 9u))
    return;
  pcPrefixOut[0] = '\0';
  if ((NULL == pcGroupKeyRef) || ('\0' == pcGroupKeyRef[0]))
    return;
  memset(&stHkdf, 0, sizeof(stHkdf));
  stHkdf.pu8Ikm = (const uint8 *)pcGroupKeyRef;
  stHkdf.uIkmLen = strlen(pcGroupKeyRef);
  stHkdf.pu8Salt = (const uint8 *)"bf_lan_v3";
  stHkdf.uSaltLen = 9u;
  stHkdf.pu8Info = (const uint8 *)"group_tag";
  stHkdf.uInfoLen = 9u;
  memset(au8Tag, 0, sizeof(au8Tag));
  if (DM_OK == dm_crypto_hkdf_sha256(&stHkdf, au8Tag, sizeof(au8Tag)))
  {
    (void)dm_hex_encode(au8Tag, 4u, pcPrefixOut, uCap, DM_HEX_FLAG_LOWER);
  }
  dm_crypto_zero(au8Tag, sizeof(au8Tag));
}

static int bf__acct_probe_legacy_db_init(dm_in const char *pcLegacyDbPath,
                                         dm_out bf_acct_reg_entry_st *pstEntry)
{
  dm_db_st *pstDb = NULL;
  dm_stmt_st *pstS = NULL;
  bool_t bWasInit = dm_in_init();
  int iRc = DM_OK;

  dm_set_init_phase(DM_TRUE);
  if (DM_OK != (iRc = dm_db_open(pcLegacyDbPath)))
  {
    dm_set_init_phase(bWasInit);
    return iRc;
  }
  pstDb = dm_db_init_handle();
  if (NULL == pstDb)
  {
    dm_db_close();
    dm_set_init_phase(bWasInit);
    return DM_IO;
  }
  if (DM_OK == dm_db_prep(pstDb, "PRAGMA quick_check(1);", &pstS))
  {
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcRes = dm_db_col_text(pstS, 0);
      if ((NULL == pcRes) || (0 != strcmp(pcRes, "ok")))
        iRc = DM_IO;
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK == iRc)
  {
    bool_t bHasAcct = DM_FALSE;
    if (DM_OK == dm_db_prep(pstDb,
                            "SELECT 1 FROM sqlite_master WHERE type='table' "
                            "AND name='dev_account_state';",
                            &pstS))
    {
      bHasAcct = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
      dm_db_finalize(pstS);
      pstS = NULL;
    }
    if (DM_TRUE == bHasAcct)
    {
      if (DM_OK == dm_db_prep(pstDb,
                              "SELECT account_name, group_key_ref, enrolled, enrolled_ms "
                              "FROM dev_account_state WHERE id=1;",
                              &pstS))
      {
        if (DM_DB_ROW == dm_db_step(pstS))
        {
          const char *pcName = dm_db_col_text(pstS, 0);
          const char *pcRef = dm_db_col_text(pstS, 1);
          int64 i64EnrMs = dm_db_col_int64(pstS, 3);
          if ((NULL != pcName) && ('\0' != pcName[0]))
            bf_str_copy(pstEntry->acAccountName, sizeof(pstEntry->acAccountName), pcName);
          pstEntry->bEnrolled = (0 != dm_db_col_int(pstS, 2)) ? DM_TRUE : DM_FALSE;
          pstEntry->bIsLocalDefault = (DM_TRUE == pstEntry->bEnrolled) ? DM_FALSE : DM_TRUE;
          if (i64EnrMs > 0)
            pstEntry->i64CreatedMs = i64EnrMs;
          bf__acct_derive_tag_prefix(pcRef, pstEntry->acGroupTagPrefix,
                                     sizeof(pstEntry->acGroupTagPrefix));
        }
        dm_db_finalize(pstS);
        pstS = NULL;
      }
    }
  }
  dm_db_close();
  dm_set_init_phase(bWasInit);
  return iRc;
}

static int bf__acct_rewrite_db_after_migrate_init(dm_in const char *pcNewDbPath,
                                                  dm_in const char *pcOldRoot,
                                                  dm_in const char *pcNewAcctDir)
{
  dm_db_st *pstDb = NULL;
  bool_t bWasInit = dm_in_init();
  int iRc = DM_OK;

  if (DM_FALSE == bf__acct_path_exists(pcNewDbPath, NULL))
    return DM_OK;
  dm_set_init_phase(DM_TRUE);
  if (DM_OK != (iRc = dm_db_open(pcNewDbPath)))
  {
    dm_set_init_phase(bWasInit);
    return iRc;
  }
  pstDb = dm_db_init_handle();
  if (NULL != pstDb)
    iRc = bf_ws_rewrite_migrated_paths_db(pstDb, pcOldRoot, pcNewAcctDir);
  dm_db_close();
  dm_set_init_phase(bWasInit);
  return iRc;
}

static int bf__acct_write_mig_journal(dm_in const char *pcRootDir,
                                      dm_in const bf_acct_reg_entry_st *pstEntry)
{
  char acPath[BF_ACCT_PATH_CAP];
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstRoot = NULL;
  char *pcRaw = NULL;
  size_t uLen = 0u;
  int iRc = DM_OK;

  if (DM_OK != (iRc = bf__acct_join_path(pcRootDir, BF__ACCT_MIG_FILE, acPath, sizeof(acPath))))
    return iRc;
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
    return DM_ALLOC;
  pstRoot = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstRoot);
  (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "target_account_id", pstEntry->acAccountID);
  (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "account_name", pstEntry->acAccountName);
  (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "group_tag_prefix", pstEntry->acGroupTagPrefix);
  (void)dm_json_mut_obj_add_bool(pstDoc, pstRoot, "enrolled", pstEntry->bEnrolled);
  (void)dm_json_mut_obj_add_bool(pstDoc, pstRoot, "is_local_default", pstEntry->bIsLocalDefault);
  (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "created_ms", pstEntry->i64CreatedMs);
  pcRaw = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcRaw)
    return DM_ALLOC;
  iRc = dm_fs_write_atomic(acPath, pcRaw, uLen, 0600);
  dm_json_free(pcRaw);
  return iRc;
}

static int bf__acct_read_mig_journal(dm_in const char *pcRootDir,
                                     dm_out bf_acct_reg_entry_st *pstEntry)
{
  char acPath[BF_ACCT_PATH_CAP];
  char *pcRaw = NULL;
  size_t uLen = 0u;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iErr = DM_OK;
  int iRc = DM_OK;

  memset(pstEntry, 0, sizeof(*pstEntry));
  if (DM_OK != (iRc = bf__acct_join_path(pcRootDir, BF__ACCT_MIG_FILE, acPath, sizeof(acPath))))
    return iRc;
  if (DM_OK != (iRc = dm_fs_read_file(acPath, 32768u, &pcRaw, &uLen)))
    return iRc;
  pstDoc = dm_json_read(pcRaw, uLen, 32768u, &iErr);
  dm_free(pcRaw);
  if (NULL == pstDoc)
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  pstRoot = dm_json_doc_root(pstDoc);
  bf_str_copy(pstEntry->acAccountID, sizeof(pstEntry->acAccountID),
              dm_json_str(pstRoot, "/target_account_id", ""));
  bf_str_copy(pstEntry->acAccountName, sizeof(pstEntry->acAccountName),
              dm_json_str(pstRoot, "/account_name", ""));
  bf_str_copy(pstEntry->acGroupTagPrefix, sizeof(pstEntry->acGroupTagPrefix),
              dm_json_str(pstRoot, "/group_tag_prefix", ""));
  pstEntry->bEnrolled = dm_json_bool(pstRoot, "/enrolled", DM_FALSE);
  pstEntry->bIsLocalDefault = dm_json_bool(pstRoot, "/is_local_default", DM_TRUE);
  pstEntry->i64CreatedMs = dm_json_int(pstRoot, "/created_ms", bf_now_utc_ms());
  pstEntry->i64LastActiveMs = bf_now_utc_ms();
  pstEntry->eState = BF_ACCT_ST_ACTIVE;
  dm_json_doc_free(pstDoc);
  return bf_acct_id_valid(pstEntry->acAccountID) ? DM_OK : DM_INVALID;
}

static uint32 bf__acct_collect_legacy_items(dm_in const char *pcRootDir,
                                            dm_out char aacNames[][128], dm_in uint32 u32Cap)
{
  static const char *const s_apcFixed[] = {"botflow.db",
                                           "botflow.db-wal",
                                           "botflow.db-shm",
                                           "isolated_secrets",
                                           "vault_secrets.enc",
                                           ".vault_master.key",
                                           "vault.bfvs",
                                           "voice_asr.json",
                                           "quota_cache.json",
                                           "plugin-config.json",
                                           "plugins",
                                           "harness_updater_state.json",
                                           "files",
                                           "attachments",
                                           "mcp_profiles",
                                           "workspaces",
                                           "exports"};
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  dm_fs_st stScan;
  dm_dirent_st stEnt;

  for (u32I = 0u; (u32I < (uint32)ARRAY_SIZE(s_apcFixed)) && (u32Cnt < u32Cap); u32I++)
  {
    char acCand[BF_ACCT_PATH_CAP];
    if ((DM_OK == bf__acct_join_path(pcRootDir, s_apcFixed[u32I], acCand, sizeof(acCand))) &&
        (DM_TRUE == bf__acct_path_exists(acCand, NULL)))
      bf_str_copy(aacNames[u32Cnt++], 128u, s_apcFixed[u32I]);
  }
  memset(&stScan, 0, sizeof(stScan));
  if (dm_fs_scandir(NULL, &stScan, pcRootDir, 0, NULL) >= 0)
  {
    while ((u32Cnt < u32Cap) && (0 == dm_fs_scandir_next(&stScan, &stEnt)))
    {
      if ((NULL != stEnt.name) && (0 == strncmp(stEnt.name, "bf_import_", 10u)))
        bf_str_copy(aacNames[u32Cnt++], 128u, stEnt.name);
    }
  }
  dm_fs_req_cleanup(&stScan);
  return u32Cnt;
}

static int bf__acct_move_legacy_items(dm_in const char *pcRootDir, dm_in const char *pcAcctDir,
                                      dm_in bool_t bIsCrashResume)
{
  char aacItems[BF__ACCT_MIG_ITEMS_MAX][128];
  char aacMoved[BF__ACCT_MIG_ITEMS_MAX][128];
  uint32 u32Cnt = 0u;
  uint32 u32Moved = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  u32Cnt = bf__acct_collect_legacy_items(pcRootDir, aacItems, BF__ACCT_MIG_ITEMS_MAX);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    char acSrc[BF_ACCT_PATH_CAP];
    char acDst[BF_ACCT_PATH_CAP];
    dm_fs_st stRen;
    if ((DM_OK != bf__acct_join_path(pcRootDir, aacItems[u32I], acSrc, sizeof(acSrc))) ||
        (DM_OK != bf__acct_join_path(pcAcctDir, aacItems[u32I], acDst, sizeof(acDst))))
    {
      iRc = DM_OVERFLOW;
      break;
    }
    if ((DM_TRUE == bIsCrashResume) && (DM_TRUE == bf__acct_path_exists(acDst, NULL)))
      continue;
    memset(&stRen, 0, sizeof(stRen));
    if (0 != dm_fs_rename(NULL, &stRen, acSrc, acDst, NULL))
    {
      dm_fs_req_cleanup(&stRen);
      iRc = DM_IO;
      break;
    }
    dm_fs_req_cleanup(&stRen);
    bf_str_copy(aacMoved[u32Moved++], 128u, aacItems[u32I]);
  }
  if ((DM_OK != iRc) && (DM_FALSE == bIsCrashResume))
  {
    for (u32I = u32Moved; u32I > 0u; u32I--)
    {
      char acSrc[BF_ACCT_PATH_CAP];
      char acDst[BF_ACCT_PATH_CAP];
      dm_fs_st stRev;
      if ((DM_OK == bf__acct_join_path(pcAcctDir, aacMoved[u32I - 1u], acSrc, sizeof(acSrc))) &&
          (DM_OK == bf__acct_join_path(pcRootDir, aacMoved[u32I - 1u], acDst, sizeof(acDst))))
      {
        memset(&stRev, 0, sizeof(stRev));
        (void)dm_fs_rename(NULL, &stRev, acSrc, acDst, NULL);
        dm_fs_req_cleanup(&stRev);
      }
    }
  }
  return iRc;
}

static int bf__acct_migrate_legacy_root_init(dm_in const char *pcRootDir, dm_in bool_t bResume,
                                             dm_out bf_acct_reg_snapshot_st *pstSnapOut)
{
  bf_acct_reg_entry_st stEnt;
  char acAcctDir[BF_ACCT_PATH_CAP];
  char acLegacyDb[BF_ACCT_PATH_CAP];
  char acNewDb[BF_ACCT_PATH_CAP];
  char acMigPath[BF_ACCT_PATH_CAP];
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  memset(&stEnt, 0, sizeof(stEnt));
  stEnt.bIsLocalDefault = DM_TRUE;
  stEnt.eState = BF_ACCT_ST_ACTIVE;
  stEnt.i64CreatedMs = i64Now;
  stEnt.i64LastActiveMs = i64Now;

  if (DM_TRUE == bResume)
  {
    if (DM_OK != (iRc = bf__acct_read_mig_journal(pcRootDir, &stEnt)))
      return iRc;
  }
  else
  {
    if ((DM_OK !=
         (iRc = bf__acct_join_path(pcRootDir, "botflow.db", acLegacyDb, sizeof(acLegacyDb)))) ||
        (DM_OK != (iRc = bf__acct_probe_legacy_db_init(acLegacyDb, &stEnt))) ||
        (DM_OK != (iRc = bf_acct_id_generate(stEnt.acAccountID, sizeof(stEnt.acAccountID)))))
      return iRc;
    if ('\0' == stEnt.acAccountName[0])
      bf_str_copy(stEnt.acAccountName, sizeof(stEnt.acAccountName), "default");
    if (DM_OK != (iRc = bf__acct_write_mig_journal(pcRootDir, &stEnt)))
      return iRc;
  }

  if ((DM_OK != (iRc = bf_acct_reg_resolve_account_dir(pcRootDir, stEnt.acAccountID, acAcctDir,
                                                       sizeof(acAcctDir)))) ||
      (DM_OK != (iRc = dm_fs_mkdir_p(acAcctDir, 0700))) ||
      (DM_OK != (iRc = bf__acct_move_legacy_items(pcRootDir, acAcctDir, bResume))))
  {
    if (DM_FALSE == bResume)
    {
      (void)dm_fs_rm_rf(acAcctDir);
      if (DM_OK == bf__acct_join_path(pcRootDir, BF__ACCT_MIG_FILE, acMigPath, sizeof(acMigPath)))
        bf__acct_unlink_quiet(acMigPath);
    }
    return iRc;
  }

  if (DM_OK == bf__acct_join_path(acAcctDir, "botflow.db", acNewDb, sizeof(acNewDb)))
    (void)bf__acct_rewrite_db_after_migrate_init(acNewDb, pcRootDir, acAcctDir);

  memset(pstSnapOut, 0, sizeof(*pstSnapOut));
  pstSnapOut->u32SchemaVersion = BF_ACCT_REG_SCHEMA_VER;
  bf_str_copy(pstSnapOut->acActiveAccountID, sizeof(pstSnapOut->acActiveAccountID),
              stEnt.acAccountID);
  pstSnapOut->eSwitchTxnState = BF_ACCT_TXN_COMMITTED;
  pstSnapOut->astAccounts[0] = stEnt;
  pstSnapOut->u32AccountCount = 1u;
  iRc = bf_acct_reg_save(pcRootDir, pstSnapOut);
  if ((DM_OK == iRc) &&
      (DM_OK == bf__acct_join_path(pcRootDir, BF__ACCT_MIG_FILE, acMigPath, sizeof(acMigPath))))
    bf__acct_unlink_quiet(acMigPath);
  return iRc;
}

static int bf__acct_wipe_account_dir(dm_in const char *pcRootDir, dm_in const char *pcAccountID)
{
  static const char *const s_apcSens[] = {".vault_master.key", "vault_secrets.enc",
                                          "vault.bfvs",        "botflow.db",
                                          "botflow.db-wal",    "botflow.db-shm"};
  char acAcctDir[BF_ACCT_PATH_CAP];
  char acSecDir[BF_ACCT_PATH_CAP];
  dm_fs_st stScan;
  dm_dirent_st stEnt;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if (DM_OK !=
      (iRc = bf_acct_reg_resolve_account_dir(pcRootDir, pcAccountID, acAcctDir, sizeof(acAcctDir))))
    return iRc;
  if (DM_OK == bf__acct_join_path(acAcctDir, "isolated_secrets", acSecDir, sizeof(acSecDir)))
  {
    memset(&stScan, 0, sizeof(stScan));
    if (dm_fs_scandir(NULL, &stScan, acSecDir, 0, NULL) >= 0)
    {
      while (0 == dm_fs_scandir_next(&stScan, &stEnt))
      {
        char acSub[BF_ACCT_PATH_CAP];
        if ((NULL != stEnt.name) &&
            (DM_OK == bf__acct_join_path(acSecDir, stEnt.name, acSub, sizeof(acSub))))
          bf__acct_secure_wipe_file(acSub);
      }
    }
    dm_fs_req_cleanup(&stScan);
  }
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcSens); u32I++)
  {
    char acF[BF_ACCT_PATH_CAP];
    if (DM_OK == bf__acct_join_path(acAcctDir, s_apcSens[u32I], acF, sizeof(acF)))
      bf__acct_secure_wipe_file(acF);
  }
  return dm_fs_rm_rf(acAcctDir);
}

static void bf__acct_prune_entry(dm_io bf_acct_reg_snapshot_st *pstSnap,
                                 dm_in const char *pcAccountID)
{
  uint32 u32I = 0u;
  uint32 u32Out = 0u;
  for (u32I = 0u; u32I < pstSnap->u32AccountCount; u32I++)
  {
    if (0 != strcmp(pstSnap->astAccounts[u32I].acAccountID, pcAccountID))
    {
      if (u32Out != u32I)
        pstSnap->astAccounts[u32Out] = pstSnap->astAccounts[u32I];
      u32Out++;
    }
  }
  if (u32Out < pstSnap->u32AccountCount)
  {
    memset(&pstSnap->astAccounts[u32Out], 0,
           (size_t)(pstSnap->u32AccountCount - u32Out) * sizeof(pstSnap->astAccounts[0]));
    pstSnap->u32AccountCount = u32Out;
  }
}

static int bf__acct_ensure_fallback_default(dm_in const char *pcRootDir,
                                            dm_io bf_acct_reg_snapshot_st *pstSnap)
{
  bf_acct_reg_entry_st stDef;
  char acDir[BF_ACCT_PATH_CAP];
  int64 i64Now = bf_now_utc_ms();
  uint32 u32I = 0u;
  int iRc = DM_OK;

  for (u32I = 0u; u32I < pstSnap->u32AccountCount; u32I++)
  {
    if (BF_ACCT_ST_ACTIVE == pstSnap->astAccounts[u32I].eState)
    {
      bf_str_copy(pstSnap->acActiveAccountID, sizeof(pstSnap->acActiveAccountID),
                  pstSnap->astAccounts[u32I].acAccountID);
      return DM_OK;
    }
  }
  memset(&stDef, 0, sizeof(stDef));
  if (DM_OK != (iRc = bf_acct_id_generate(stDef.acAccountID, sizeof(stDef.acAccountID))))
    return iRc;
  bf_str_copy(stDef.acAccountName, sizeof(stDef.acAccountName), "default");
  stDef.bEnrolled = DM_FALSE;
  stDef.bIsLocalDefault = DM_TRUE;
  stDef.eState = BF_ACCT_ST_ACTIVE;
  stDef.i64CreatedMs = i64Now;
  stDef.i64LastActiveMs = i64Now;
  if ((DM_OK != (iRc = bf_acct_reg_resolve_account_dir(pcRootDir, stDef.acAccountID, acDir,
                                                       sizeof(acDir)))) ||
      (DM_OK != (iRc = dm_fs_mkdir_p(acDir, 0700))))
    return iRc;
  pstSnap->astAccounts[pstSnap->u32AccountCount++] = stDef;
  bf_str_copy(pstSnap->acActiveAccountID, sizeof(pstSnap->acActiveAccountID), stDef.acAccountID);
  return DM_OK;
}

static uint32 bf__acct_resume_deleting_tombstones(dm_in const char *pcRootDir,
                                                  dm_io bf_acct_reg_snapshot_st *pstSnap)
{
  char aacDel[BF_ACCT_REG_MAX][BF_ACCT_ID_CAP];
  uint32 u32DelCnt = 0u;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < pstSnap->u32AccountCount; u32I++)
  {
    if (BF_ACCT_ST_DELETING == pstSnap->astAccounts[u32I].eState)
      bf_str_copy(aacDel[u32DelCnt++], BF_ACCT_ID_CAP, pstSnap->astAccounts[u32I].acAccountID);
  }
  for (u32I = 0u; u32I < u32DelCnt; u32I++)
  {
    (void)bf__acct_wipe_account_dir(pcRootDir, aacDel[u32I]);
    bf__acct_add_pending_cleanup(pstSnap, aacDel[u32I]);
    bf__acct_prune_entry(pstSnap, aacDel[u32I]);
    if (0 == strcmp(pstSnap->acActiveAccountID, aacDel[u32I]))
      pstSnap->acActiveAccountID[0] = '\0';
    if (0 == strcmp(pstSnap->acPreviousAccountID, aacDel[u32I]))
      pstSnap->acPreviousAccountID[0] = '\0';
  }
  if ((u32DelCnt > 0u) && ('\0' == pstSnap->acActiveAccountID[0]))
  {
    bf_acct_reg_entry_st *pstFb = bf__acct_find_entry(pstSnap, pstSnap->acPreviousAccountID);
    if ((NULL != pstFb) && (BF_ACCT_ST_ACTIVE == pstFb->eState))
      bf_str_copy(pstSnap->acActiveAccountID, sizeof(pstSnap->acActiveAccountID),
                  pstFb->acAccountID);
    else
      (void)bf__acct_ensure_fallback_default(pcRootDir, pstSnap);
    pstSnap->acPreviousAccountID[0] = '\0';
  }
  return u32DelCnt;
}

int bf_acct_reg_boot_resolve(dm_in const char *pcRootDir, dm_out bf_acct_boot_res_st *pstOut)
{
  char acRegPath[BF_ACCT_PATH_CAP];
  char acMigPath[BF_ACCT_PATH_CAP];
  char acLegacyDb[BF_ACCT_PATH_CAP];
  char acAcctsDir[BF_ACCT_PATH_CAP];
  bf_acct_reg_snapshot_st stSnap;
  bool_t bHasReg = DM_FALSE;
  bool_t bHasMig = DM_FALSE;
  bool_t bHasLegacyDb = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pcRootDir) || ('\0' == pcRootDir[0]) || (NULL == pstOut))
    return DM_INVALID;
  memset(pstOut, 0, sizeof(*pstOut));
  memset(&stSnap, 0, sizeof(stSnap));
  bf_str_copy(pstOut->acRootDataDir, sizeof(pstOut->acRootDataDir), pcRootDir);

  if ((DM_OK != (iRc = dm_fs_mkdir_p(pcRootDir, 0700))) ||
      (DM_OK !=
       (iRc = bf__acct_join_path(pcRootDir, "accounts", acAcctsDir, sizeof(acAcctsDir)))) ||
      (DM_OK != (iRc = dm_fs_mkdir_p(acAcctsDir, 0700))) ||
      (DM_OK !=
       (iRc = bf__acct_join_path(pcRootDir, BF__ACCT_REG_FILE, acRegPath, sizeof(acRegPath)))) ||
      (DM_OK !=
       (iRc = bf__acct_join_path(pcRootDir, BF__ACCT_MIG_FILE, acMigPath, sizeof(acMigPath)))) ||
      (DM_OK !=
       (iRc = bf__acct_join_path(pcRootDir, "botflow.db", acLegacyDb, sizeof(acLegacyDb)))))
    return iRc;

  bHasReg = bf__acct_path_exists(acRegPath, NULL);
  bHasMig = bf__acct_path_exists(acMigPath, NULL);
  bHasLegacyDb = bf__acct_path_exists(acLegacyDb, NULL);

  if (DM_TRUE == bHasMig)
  {
    if (DM_OK != (iRc = bf__acct_migrate_legacy_root_init(pcRootDir, DM_TRUE, &stSnap)))
      return iRc;
    pstOut->bMigratedFromLegacy = DM_TRUE;
    pstOut->bRecoveredCrash = DM_TRUE;
  }
  else if ((DM_FALSE == bHasReg) && (DM_TRUE == bHasLegacyDb))
  {
    if (DM_OK != (iRc = bf__acct_migrate_legacy_root_init(pcRootDir, DM_FALSE, &stSnap)))
      return iRc;
    pstOut->bMigratedFromLegacy = DM_TRUE;
  }
  else if (DM_FALSE == bHasReg)
  {
    stSnap.u32SchemaVersion = BF_ACCT_REG_SCHEMA_VER;
    stSnap.eSwitchTxnState = BF_ACCT_TXN_COMMITTED;
    if ((DM_OK != (iRc = bf__acct_ensure_fallback_default(pcRootDir, &stSnap))) ||
        (DM_OK != (iRc = bf_acct_reg_save(pcRootDir, &stSnap))))
      return iRc;
  }
  else if (DM_OK != (iRc = bf_acct_reg_load(pcRootDir, &stSnap)))
  {
    return iRc;
  }

  pstOut->u32DeletingResumed = bf__acct_resume_deleting_tombstones(pcRootDir, &stSnap);
  if ((pstOut->u32DeletingResumed > 0u) ||
      (NULL == bf__acct_find_entry(&stSnap, stSnap.acActiveAccountID)))
  {
    if ((NULL == bf__acct_find_entry(&stSnap, stSnap.acActiveAccountID)) &&
        (DM_OK != (iRc = bf__acct_ensure_fallback_default(pcRootDir, &stSnap))))
      return iRc;
    if (DM_OK != (iRc = bf_acct_reg_save(pcRootDir, &stSnap)))
      return iRc;
  }
  if ((DM_OK != (iRc = bf_acct_reg_resolve_account_dir(pcRootDir, stSnap.acActiveAccountID,
                                                       pstOut->acAccountDataDir,
                                                       sizeof(pstOut->acAccountDataDir)))) ||
      (DM_OK != (iRc = dm_fs_mkdir_p(pstOut->acAccountDataDir, 0700))))
    return iRc;

  bf_str_copy(pstOut->acActiveAccountID, sizeof(pstOut->acActiveAccountID),
              stSnap.acActiveAccountID);
  pstOut->bSwitchPendingCommit =
      (BF_ACCT_TXN_SWITCHING == stSnap.eSwitchTxnState) ? DM_TRUE : DM_FALSE;
  g_stAcctReg.bHasActiveRoot = DM_TRUE;
  bf_str_copy(g_stAcctReg.acRootDir, sizeof(g_stAcctReg.acRootDir), pcRootDir);
  return DM_OK;
}

int bf_acct_reg_create(dm_in const char *pcRootDir, dm_in const char *pcAccountName,
                       dm_in const char *pcGroupTagPrefixOpt, dm_in bool_t bEnrolled,
                       dm_out bf_acct_reg_entry_st *pstEntryOut)
{
  bf_acct_reg_snapshot_st stSnap;
  bf_acct_reg_entry_st stEnt;
  char acDir[BF_ACCT_PATH_CAP];
  int64 i64Now = bf_now_utc_ms();
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((NULL == pcRootDir) || ('\0' == pcRootDir[0]) || (NULL == pcAccountName) ||
      ('\0' == pcAccountName[0]))
    return DM_INVALID;
  if (DM_OK != (iRc = bf_acct_reg_load(pcRootDir, &stSnap)))
    return iRc;
  if (stSnap.u32AccountCount >= BF_ACCT_REG_MAX)
    return DM_BUSY;
  for (u32I = 0u; u32I < stSnap.u32AccountCount; u32I++)
  {
    if ((BF_ACCT_ST_ACTIVE == stSnap.astAccounts[u32I].eState) &&
        (0 == strcmp(stSnap.astAccounts[u32I].acAccountName, pcAccountName)))
      return DM_EXISTS;
  }

  memset(&stEnt, 0, sizeof(stEnt));
  if (DM_OK != (iRc = bf_acct_id_generate(stEnt.acAccountID, sizeof(stEnt.acAccountID))))
    return iRc;
  bf_str_copy(stEnt.acAccountName, sizeof(stEnt.acAccountName), pcAccountName);
  if (NULL != pcGroupTagPrefixOpt)
    bf_str_copy(stEnt.acGroupTagPrefix, sizeof(stEnt.acGroupTagPrefix), pcGroupTagPrefixOpt);
  stEnt.bEnrolled = bEnrolled;
  stEnt.bIsLocalDefault = DM_FALSE;
  stEnt.eState = BF_ACCT_ST_ACTIVE;
  stEnt.i64CreatedMs = i64Now;
  stEnt.i64LastActiveMs = i64Now;
  if ((DM_OK != (iRc = bf_acct_reg_resolve_account_dir(pcRootDir, stEnt.acAccountID, acDir,
                                                       sizeof(acDir)))) ||
      (DM_OK != (iRc = dm_fs_mkdir_p(acDir, 0700))))
    return iRc;
  stSnap.astAccounts[stSnap.u32AccountCount++] = stEnt;
  iRc = bf_acct_reg_save(pcRootDir, &stSnap);
  if ((DM_OK == iRc) && (NULL != pstEntryOut))
    *pstEntryOut = stEnt;
  return iRc;
}

int bf_acct_reg_update_active_meta(dm_in const char *pcRootDir, dm_in const char *pcAccountID,
                                   dm_in const char *pcAccountNameOpt,
                                   dm_in const char *pcGroupTagPrefixOpt, dm_in int iEnrolledOpt,
                                   dm_in const char *pcAvatarSummaryOpt)
{
  bf_acct_reg_snapshot_st stSnap;
  bf_acct_reg_entry_st *pstE = NULL;
  const char *pcUseRoot = pcRootDir;
  const char *pcUseAcct = pcAccountID;
  int iRc = DM_OK;

  if ((NULL == pcUseRoot) || ('\0' == pcUseRoot[0]))
  {
    if ((DM_TRUE != g_stAcctReg.bHasActiveRoot) || ('\0' == g_stAcctReg.acRootDir[0]))
      return DM_INVALID;
    pcUseRoot = g_stAcctReg.acRootDir;
  }
  if (DM_OK != (iRc = bf_acct_reg_load(pcUseRoot, &stSnap)))
    return iRc;
  if ((NULL == pcUseAcct) || ('\0' == pcUseAcct[0]))
    pcUseAcct = stSnap.acActiveAccountID;
  if (DM_FALSE == bf_acct_id_valid(pcUseAcct))
    return DM_INVALID;
  pstE = bf__acct_find_entry(&stSnap, pcUseAcct);
  if (NULL == pstE)
    return DM_NOT_FOUND;
  if ((NULL != pcAccountNameOpt) && ('\0' != pcAccountNameOpt[0]))
    bf_str_copy(pstE->acAccountName, sizeof(pstE->acAccountName), pcAccountNameOpt);
  if (NULL != pcGroupTagPrefixOpt)
    bf_str_copy(pstE->acGroupTagPrefix, sizeof(pstE->acGroupTagPrefix), pcGroupTagPrefixOpt);
  if (iEnrolledOpt >= 0)
  {
    pstE->bEnrolled = (0 != iEnrolledOpt) ? DM_TRUE : DM_FALSE;
    if (DM_TRUE == pstE->bEnrolled)
      pstE->bIsLocalDefault = DM_FALSE;
  }
  if (NULL != pcAvatarSummaryOpt)
    bf_str_copy(pstE->acAvatarSummary, sizeof(pstE->acAvatarSummary), pcAvatarSummaryOpt);
  pstE->i64LastActiveMs = bf_now_utc_ms();
  return bf_acct_reg_save(pcUseRoot, &stSnap);
}

int bf_acct_reg_prepare_switch(dm_in const char *pcRootDir, dm_in const char *pcTargetAccountID,
                               dm_out char *pcFromAcctOut, dm_in size_t uFromCap)
{
  bf_acct_reg_snapshot_st stSnap;
  bf_acct_reg_entry_st *pstTarget = NULL;
  char acTargetDir[BF_ACCT_PATH_CAP];
  bool_t bIsDir = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL != pcFromAcctOut) && (uFromCap > 0u))
    pcFromAcctOut[0] = '\0';
  if ((NULL == pcRootDir) || (DM_FALSE == bf_acct_id_valid(pcTargetAccountID)))
    return DM_INVALID;
  if (DM_OK != (iRc = bf_acct_reg_load(pcRootDir, &stSnap)))
    return iRc;
  pstTarget = bf__acct_find_entry(&stSnap, pcTargetAccountID);
  if ((NULL == pstTarget) || (BF_ACCT_ST_ACTIVE != pstTarget->eState))
    return DM_NOT_FOUND;
  if (DM_OK != (iRc = bf_acct_reg_resolve_account_dir(pcRootDir, pcTargetAccountID, acTargetDir,
                                                      sizeof(acTargetDir))))
    return iRc;
  if ((DM_FALSE == bf__acct_path_exists(acTargetDir, &bIsDir)) || (DM_FALSE == bIsDir))
    return DM_NOT_FOUND;
  if (DM_OK != (iRc = bf__acct_probe_target_db_header(acTargetDir)))
    return iRc;

  if ((NULL != pcFromAcctOut) && (uFromCap > 0u))
    bf_str_copy(pcFromAcctOut, uFromCap, stSnap.acActiveAccountID);
  bf_str_copy(stSnap.acPreviousAccountID, sizeof(stSnap.acPreviousAccountID),
              stSnap.acActiveAccountID);
  bf_str_copy(stSnap.acActiveAccountID, sizeof(stSnap.acActiveAccountID), pcTargetAccountID);
  stSnap.eSwitchTxnState = BF_ACCT_TXN_SWITCHING;
  memset(&stSnap.stLastSwitchErr, 0, sizeof(stSnap.stLastSwitchErr));
  return bf_acct_reg_save(pcRootDir, &stSnap);
}

int bf_acct_reg_commit_switch(dm_in const char *pcRootDir)
{
  bf_acct_reg_snapshot_st stSnap;
  bf_acct_reg_entry_st *pstActive = NULL;
  int iRc = DM_OK;

  if ((NULL == pcRootDir) || ('\0' == pcRootDir[0]))
    return DM_INVALID;
  if (DM_OK != (iRc = bf_acct_reg_load(pcRootDir, &stSnap)))
    return iRc;
  stSnap.eSwitchTxnState = BF_ACCT_TXN_COMMITTED;
  stSnap.acPreviousAccountID[0] = '\0';
  pstActive = bf__acct_find_entry(&stSnap, stSnap.acActiveAccountID);
  if (NULL != pstActive)
    pstActive->i64LastActiveMs = bf_now_utc_ms();
  return bf_acct_reg_save(pcRootDir, &stSnap);
}

int bf_acct_reg_rollback_switch(dm_in const char *pcRootDir, dm_in int32 i32ErrCode,
                                dm_in const char *pcStage, dm_in const char *pcDetailOpt,
                                dm_out char *pcRestoredAcctOut, dm_in size_t uCap)
{
  bf_acct_reg_snapshot_st stSnap;
  char acFailedTarget[BF_ACCT_ID_CAP];
  int iRc = DM_OK;

  if ((NULL != pcRestoredAcctOut) && (uCap > 0u))
    pcRestoredAcctOut[0] = '\0';
  if ((NULL == pcRootDir) || ('\0' == pcRootDir[0]))
    return DM_INVALID;
  if (DM_OK != (iRc = bf_acct_reg_load(pcRootDir, &stSnap)))
    return iRc;
  if ((BF_ACCT_TXN_SWITCHING != stSnap.eSwitchTxnState) ||
      (DM_FALSE == bf_acct_id_valid(stSnap.acPreviousAccountID)) ||
      (NULL == bf__acct_find_entry(&stSnap, stSnap.acPreviousAccountID)))
    return DM_LINK_ERR_STATE;

  bf_str_copy(acFailedTarget, sizeof(acFailedTarget), stSnap.acActiveAccountID);
  bf_str_copy(stSnap.acActiveAccountID, sizeof(stSnap.acActiveAccountID),
              stSnap.acPreviousAccountID);
  stSnap.acPreviousAccountID[0] = '\0';
  stSnap.eSwitchTxnState = BF_ACCT_TXN_ROLLED_BACK;
  stSnap.stLastSwitchErr.bHasError = DM_TRUE;
  bf_str_copy(stSnap.stLastSwitchErr.acTargetAccountID,
              sizeof(stSnap.stLastSwitchErr.acTargetAccountID), acFailedTarget);
  stSnap.stLastSwitchErr.i32ErrCode = i32ErrCode;
  bf_str_copy(stSnap.stLastSwitchErr.acStage, sizeof(stSnap.stLastSwitchErr.acStage),
              (NULL != pcStage) ? pcStage : "open_target");
  bf_str_copy(stSnap.stLastSwitchErr.acDetail, sizeof(stSnap.stLastSwitchErr.acDetail),
              (NULL != pcDetailOpt) ? pcDetailOpt : "target account open failed");
  stSnap.stLastSwitchErr.i64TsMs = bf_now_utc_ms();

  iRc = bf_acct_reg_save(pcRootDir, &stSnap);
  if ((DM_OK == iRc) && (NULL != pcRestoredAcctOut) && (uCap > 0u))
    bf_str_copy(pcRestoredAcctOut, uCap, stSnap.acActiveAccountID);
  return iRc;
}

int bf_acct_reg_mark_deleting_ex(dm_in const char *pcRootDir, dm_in const char *pcAccountID,
                                 dm_in const char *pcConfirmName,
                                 dm_in const char *pcFallbackAcctOpt)
{
  bf_acct_reg_snapshot_st stSnap;
  bf_acct_reg_entry_st *pstE = NULL;
  int iRc = DM_OK;

  if ((NULL == pcRootDir) || (DM_FALSE == bf_acct_id_valid(pcAccountID)))
    return DM_INVALID;
  if (DM_OK != (iRc = bf_acct_reg_load(pcRootDir, &stSnap)))
    return iRc;
  pstE = bf__acct_find_entry(&stSnap, pcAccountID);
  if (NULL == pstE)
    return DM_NOT_FOUND;
  if (('\0' != pstE->acAccountName[0]) &&
      ((NULL == pcConfirmName) || (0 != strcmp(pstE->acAccountName, pcConfirmName))))
    return DM_PERM;
  if ((NULL != pcFallbackAcctOpt) && ('\0' != pcFallbackAcctOpt[0]))
  {
    bf_acct_reg_entry_st *pstFb = NULL;
    if ((DM_FALSE == bf_acct_id_valid(pcFallbackAcctOpt)) ||
        (0 == strcmp(pcFallbackAcctOpt, pcAccountID)))
      return DM_INVALID;
    pstFb = bf__acct_find_entry(&stSnap, pcFallbackAcctOpt);
    if ((NULL == pstFb) || (BF_ACCT_ST_ACTIVE != pstFb->eState))
      return DM_NOT_FOUND;
    if (0 == strcmp(stSnap.acActiveAccountID, pcAccountID))
      bf_str_copy(stSnap.acPreviousAccountID, sizeof(stSnap.acPreviousAccountID),
                  pcFallbackAcctOpt);
  }
  else if (0 == strcmp(stSnap.acActiveAccountID, pcAccountID))
    stSnap.acPreviousAccountID[0] = '\0';
  pstE->eState = BF_ACCT_ST_DELETING;
  return bf_acct_reg_save(pcRootDir, &stSnap);
}

int bf_acct_reg_mark_deleting(dm_in const char *pcRootDir, dm_in const char *pcAccountID,
                              dm_in const char *pcConfirmName)
{
  return bf_acct_reg_mark_deleting_ex(pcRootDir, pcAccountID, pcConfirmName, NULL);
}

int bf_acct_reg_execute_deleting_wipe(dm_in const char *pcRootDir, dm_in const char *pcAccountID)
{
  bf_acct_reg_snapshot_st stSnap;
  bf_acct_reg_entry_st *pstE = NULL;
  int iRc = DM_OK;

  if ((NULL == pcRootDir) || (DM_FALSE == bf_acct_id_valid(pcAccountID)))
    return DM_INVALID;
  if (DM_OK != (iRc = bf_acct_reg_load(pcRootDir, &stSnap)))
    return iRc;
  pstE = bf__acct_find_entry(&stSnap, pcAccountID);
  if ((NULL == pstE) || (BF_ACCT_ST_DELETING != pstE->eState))
    return DM_LINK_ERR_STATE;
  if (DM_OK != (iRc = bf__acct_wipe_account_dir(pcRootDir, pcAccountID)))
    return iRc;
  bf__acct_add_pending_cleanup(&stSnap, pcAccountID);
  bf__acct_prune_entry(&stSnap, pcAccountID);
  if (0 == strcmp(stSnap.acActiveAccountID, pcAccountID))
  {
    bf_acct_reg_entry_st *pstFb = bf__acct_find_entry(&stSnap, stSnap.acPreviousAccountID);
    stSnap.acActiveAccountID[0] = '\0';
    stSnap.acPreviousAccountID[0] = '\0';
    if ((NULL != pstFb) && (BF_ACCT_ST_ACTIVE == pstFb->eState))
      bf_str_copy(stSnap.acActiveAccountID, sizeof(stSnap.acActiveAccountID), pstFb->acAccountID);
    else if (DM_OK != (iRc = bf__acct_ensure_fallback_default(pcRootDir, &stSnap)))
      return iRc;
  }
  return bf_acct_reg_save(pcRootDir, &stSnap);
}

uint32 bf_acct_reg_sweep_deleting(dm_in const char *pcRootDir)
{
  bf_acct_reg_snapshot_st stSnap;
  char aacDel[BF_ACCT_REG_MAX][BF_ACCT_ID_CAP];
  uint32 u32Cnt = 0u, u32Wiped = 0u, u32I = 0u;
  if ((NULL == pcRootDir) || ('\0' == pcRootDir[0]) ||
      (DM_OK != bf_acct_reg_load(pcRootDir, &stSnap)))
    return 0u;
  for (u32I = 0u; u32I < stSnap.u32AccountCount; u32I++)
    if (BF_ACCT_ST_DELETING == stSnap.astAccounts[u32I].eState)
      bf_str_copy(aacDel[u32Cnt++], BF_ACCT_ID_CAP, stSnap.astAccounts[u32I].acAccountID);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
    if (DM_OK == bf_acct_reg_execute_deleting_wipe(pcRootDir, aacDel[u32I]))
      u32Wiped++;
  return u32Wiped;
}

int bf_acct_reg_ack_cleanup(dm_in const char *pcRootDir, dm_in const char *pcAccountID)
{
  bf_acct_reg_snapshot_st stSnap;
  uint32 u32I = 0u;
  uint32 u32Out = 0u;
  int iRc = DM_OK;

  if ((NULL == pcRootDir) || (DM_FALSE == bf_acct_id_valid(pcAccountID)))
    return DM_INVALID;
  if (DM_OK != (iRc = bf_acct_reg_load(pcRootDir, &stSnap)))
    return iRc;
  for (u32I = 0u; u32I < stSnap.u32PendingCleanupCount; u32I++)
  {
    if (0 != strcmp(stSnap.aacPendingCleanupIDs[u32I], pcAccountID))
    {
      if (u32Out != u32I)
        bf_str_copy(stSnap.aacPendingCleanupIDs[u32Out], BF_ACCT_ID_CAP,
                    stSnap.aacPendingCleanupIDs[u32I]);
      u32Out++;
    }
  }
  if (u32Out == stSnap.u32PendingCleanupCount)
    return DM_OK;
  stSnap.u32PendingCleanupCount = u32Out;
  return bf_acct_reg_save(pcRootDir, &stSnap);
}

int bf_acct_reg_vault_keep_cb(dm_in const char *pcAcctID, dm_io void *pvRootDir)
{
  const char *pcRoot = (const char *)pvRootDir;
  bf_acct_reg_snapshot_st stSnap;
  const bf_acct_reg_entry_st *pstE = NULL;
  int iRc = DM_OK;
  if ((NULL == pcAcctID) || ('\0' == pcAcctID[0]) || (NULL == pcRoot) || ('\0' == pcRoot[0]))
    return DM_INVALID;
  iRc = bf_acct_reg_load(pcRoot, &stSnap);
  if (DM_OK != iRc)
    return (iRc < 0) ? iRc : DM_IO;
  if (0u == stSnap.u32AccountCount)
    return DM_IO;
  pstE = bf__acct_find_entry(&stSnap, pcAcctID);
  return ((NULL != pstE) && (BF_ACCT_ST_ACTIVE == pstE->eState)) ? 1 : 0;
}

bool_t bf_acct_reg_has_active_root(void)
{
  return g_stAcctReg.bHasActiveRoot;
}
