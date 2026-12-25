/**
 ******************************************************************************
 * @file    bf_svc_gate_vault.c
 * @brief   M4 密码保险箱与跨设备 X25519 凭据信封引擎（0x04 敏感帧强制门禁、
 *          5 分钟一次性票据、AES-256-GCM 密文库重启加载防清库与元数据写 sec_vault_item）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.vault"

#include "../sec/bf_svc_sec_priv.h"
#include "bf_mem_tags.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include "common/bf_dfx_log.h"
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

#define BF_VAULT_TICKET_MAX 64u
#define BF_VAULT_ITEM_MAX 128u
#define BF_VAULT_REF_CAP 65u
#define BF_VAULT_META_CAP 128u
#define BF_VAULT_FILE_MAGIC "BFVS"
#define BF_VAULT_INNER_MAGIC 0x42465631u /* "BFV1" */
#define BF_VAULT_FILE_HDR_LEN (4u + 32u + DM_CRYPTO_GCM_NONCE_LEN + DM_CRYPTO_GCM_TAG_LEN)
#define BF_VAULT_HKDF_INFO "botflow-vault-v1"
#define BF_VAULT_ISO_INFO "bf-isolated-secrets-v1"
#define BF_VAULT_HOST_INFO "bf-host-secrets-v1"

typedef struct bf_vault_ticket_slot
{
  bool_t bUsed;
  bool_t bConsumed;
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ExpireMs;
  char acTicketID[65];
  char acScope[BF_VAULT_META_CAP];
  uint8 au8Priv[DM_CRYPTO_X25519_KEY_LEN];
  uint8 au8Pub[DM_CRYPTO_X25519_KEY_LEN];
} bf_vault_ticket_slot_st;

typedef struct bf_vault_secret_slot
{
  bool_t bUsed;
  bool_t bHasLocalSecret;
  char acRefID[BF_VAULT_REF_CAP];
  char acScope[BF_VAULT_META_CAP];
  char acUsername[BF_VAULT_META_CAP];
  char acNote[256];
  int64 i64UpdatedMs;
  char acSecret[BF_SEC_SECRET_MAX];
  size_t uSecretLen;
} bf_vault_secret_slot_st;

typedef struct bf_vault_mgr
{
  bool_t bInited;
  bool_t bLockReady;
  dm_mutex_t stLock;
  bf_sec_vault_backend_et eBackend;
  char acDataDir[512];
  char acStorePath[560];
  char acKeyPath[560];
  uint8 au8HostMaster[32];
  bool_t bHasHostMaster;
  bf_vault_ticket_slot_st astTickets[BF_VAULT_TICKET_MAX];
  bf_vault_secret_slot_st astSecrets[BF_VAULT_ITEM_MAX];
} bf_vault_mgr_st;

static bf_vault_mgr_st g_stVaultMgr;

/* ======================== AES-256-GCM 密文库持久化与重启恢复（P0-5） ======================== */

static int vault__ensure_host_master_locked(void)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  int iRc = DM_OK;

  if (DM_TRUE == g_stVaultMgr.bHasHostMaster)
  {
    return DM_OK;
  }
  if ('\0' == g_stVaultMgr.acKeyPath[0])
  {
    iRc = dm_crypto_random(g_stVaultMgr.au8HostMaster, sizeof(g_stVaultMgr.au8HostMaster));
    if (DM_OK == iRc)
    {
      g_stVaultMgr.bHasHostMaster = DM_TRUE;
    }
    return iRc;
  }

  iRc = dm_fs_read_file(g_stVaultMgr.acKeyPath, 64u, &pcBuf, &uLen);
  if (DM_OK == iRc)
  {
    if (sizeof(g_stVaultMgr.au8HostMaster) != uLen)
    {
      dm_crypto_zero(pcBuf, uLen);
      dm_free(pcBuf);
      return DM_DB_CORRUPT;
    }
    memcpy(g_stVaultMgr.au8HostMaster, pcBuf, sizeof(g_stVaultMgr.au8HostMaster));
    dm_crypto_zero(pcBuf, uLen);
    dm_free(pcBuf);
    g_stVaultMgr.bHasHostMaster = DM_TRUE;
    return DM_OK;
  }
  if (DM_NOT_FOUND != iRc)
  {
    return iRc;
  }

  (void)dm_fs_mkdir_p(g_stVaultMgr.acDataDir, 0700);
  iRc = dm_crypto_random(g_stVaultMgr.au8HostMaster, sizeof(g_stVaultMgr.au8HostMaster));
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_fs_write_atomic(g_stVaultMgr.acKeyPath, g_stVaultMgr.au8HostMaster,
                           sizeof(g_stVaultMgr.au8HostMaster), 0600);
  if (DM_OK == iRc)
  {
    g_stVaultMgr.bHasHostMaster = DM_TRUE;
  }
  return iRc;
}

static int vault__derive_store_key_locked(dm_in const uint8 au8Salt[32],
                                          dm_out uint8 au8Key[DM_CRYPTO_AES256_KEY_LEN])
{
  dm_crypto_hkdf_opt_st stOpt;
  int iRc = DM_OK;

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pu8Salt = au8Salt;
  stOpt.uSaltLen = 32u;

  if (BF_SEC_VAULT_BACKEND_ISOLATED == g_stVaultMgr.eBackend)
  {
    const char *pcIkm = ('\0' != g_stVaultMgr.acDataDir[0]) ? g_stVaultMgr.acDataDir : "bf-mem-iso";
    stOpt.pu8Ikm = (const uint8 *)pcIkm;
    stOpt.uIkmLen = strlen(pcIkm);
    stOpt.pu8Info = (const uint8 *)BF_VAULT_ISO_INFO;
    stOpt.uInfoLen = strlen(BF_VAULT_ISO_INFO);
  }
  else
  {
    iRc = vault__ensure_host_master_locked();
    if (DM_OK != iRc)
    {
      return iRc;
    }
    stOpt.pu8Ikm = g_stVaultMgr.au8HostMaster;
    stOpt.uIkmLen = sizeof(g_stVaultMgr.au8HostMaster);
    stOpt.pu8Info = (const uint8 *)BF_VAULT_HOST_INFO;
    stOpt.uInfoLen = strlen(BF_VAULT_HOST_INFO);
  }
  return dm_crypto_hkdf_sha256(&stOpt, au8Key, DM_CRYPTO_AES256_KEY_LEN);
}

static int vault__load_store_locked(void)
{
  char *pcFile = NULL;
  size_t uFileLen = 0u;
  uint8 au8Key[DM_CRYPTO_AES256_KEY_LEN];
  uint8 *pu8Plain = NULL;
  size_t uCipherLen = 0u;
  dm_crypto_gcm_opt_st stGcm;
  size_t uOff = 0u;
  uint32 u32Magic = 0u;
  uint32 u32Count = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ('\0' == g_stVaultMgr.acStorePath[0])
  {
    return DM_OK;
  }
  iRc = dm_fs_read_file(g_stVaultMgr.acStorePath, 0u, &pcFile, &uFileLen);
  if (DM_NOT_FOUND == iRc)
  {
    return DM_OK;
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }

  /* 既有文件魔数/长度/认证失败一律报错拒绝覆盖，严禁清空历史密文 */
  if ((uFileLen < BF_VAULT_FILE_HDR_LEN + 8u) || (0 != memcmp(pcFile, BF_VAULT_FILE_MAGIC, 4u)))
  {
    dm_free(pcFile);
    return DM_DB_CORRUPT;
  }

  memset(au8Key, 0, sizeof(au8Key));
  iRc = vault__derive_store_key_locked((const uint8 *)(pcFile + 4u), au8Key);
  if (DM_OK != iRc)
  {
    dm_crypto_zero(au8Key, sizeof(au8Key));
    dm_free(pcFile);
    return iRc;
  }

  uCipherLen = uFileLen - BF_VAULT_FILE_HDR_LEN;
  pu8Plain = (uint8 *)dm_malloc_tag(uCipherLen, BF_MEM_TAG_CRYPTO);
  if (NULL == pu8Plain)
  {
    dm_crypto_zero(au8Key, sizeof(au8Key));
    dm_free(pcFile);
    return DM_ALLOC;
  }

  memset(&stGcm, 0, sizeof(stGcm));
  stGcm.pu8Key = au8Key;
  stGcm.pu8Nonce = (const uint8 *)(pcFile + 36u);
  stGcm.pu8Aad = (const uint8 *)BF_VAULT_FILE_MAGIC;
  stGcm.uAadLen = 4u;
  stGcm.pu8Input = (const uint8 *)(pcFile + BF_VAULT_FILE_HDR_LEN);
  stGcm.uInputLen = uCipherLen;

  iRc = dm_crypto_aes256_gcm_open(&stGcm, (const uint8 *)(pcFile + 36u + DM_CRYPTO_GCM_NONCE_LEN),
                                  pu8Plain);
  dm_crypto_zero(au8Key, sizeof(au8Key));
  dm_free(pcFile);
  if (DM_OK != iRc)
  {
    dm_crypto_zero(pu8Plain, uCipherLen);
    dm_free_tag(pu8Plain);
    return iRc;
  }

  u32Magic = dm_frame_rd32(pu8Plain);
  u32Count = dm_frame_rd32(pu8Plain + 4u);
  uOff = 8u;
  if ((BF_VAULT_INNER_MAGIC != u32Magic) || (u32Count > BF_VAULT_ITEM_MAX))
  {
    dm_crypto_zero(pu8Plain, uCipherLen);
    dm_free_tag(pu8Plain);
    return DM_DB_CORRUPT;
  }

  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    uint uiRefLen = 0u;
    uint uiSecLen = 0u;
    bf_vault_secret_slot_st *pstS = &g_stVaultMgr.astSecrets[u32I];

    if (uOff + 4u > uCipherLen)
    {
      iRc = DM_DB_CORRUPT;
      break;
    }
    uiRefLen = dm_frame_rd16(pu8Plain + uOff);
    uOff += 2u;
    if ((0u == uiRefLen) || (uiRefLen >= BF_VAULT_REF_CAP) || (uOff + uiRefLen + 2u > uCipherLen))
    {
      iRc = DM_DB_CORRUPT;
      break;
    }
    memcpy(pstS->acRefID, pu8Plain + uOff, uiRefLen);
    pstS->acRefID[uiRefLen] = '\0';
    uOff += uiRefLen;

    uiSecLen = dm_frame_rd16(pu8Plain + uOff);
    uOff += 2u;
    if ((0u == uiSecLen) || (uiSecLen >= BF_SEC_SECRET_MAX) || (uOff + uiSecLen > uCipherLen))
    {
      iRc = DM_DB_CORRUPT;
      break;
    }
    memcpy(pstS->acSecret, pu8Plain + uOff, uiSecLen);
    pstS->acSecret[uiSecLen] = '\0';
    pstS->uSecretLen = uiSecLen;
    pstS->bUsed = DM_TRUE;
    pstS->bHasLocalSecret = DM_TRUE;
    uOff += uiSecLen;
  }

  if (DM_OK != iRc)
  {
    dm_crypto_zero(g_stVaultMgr.astSecrets, sizeof(g_stVaultMgr.astSecrets));
  }
  dm_crypto_zero(pu8Plain, uCipherLen);
  dm_free_tag(pu8Plain);
  return iRc;
}

static int vault__persist_store_locked(void)
{
  uint8 au8Salt[32];
  uint8 au8Nonce[DM_CRYPTO_GCM_NONCE_LEN];
  uint8 au8Key[DM_CRYPTO_AES256_KEY_LEN];
  uint8 au8Tag[DM_CRYPTO_GCM_TAG_LEN];
  uint8 *pu8Plain = NULL;
  uint8 *pu8Blob = NULL;
  size_t uPlainLen = 8u;
  size_t uOff = 8u;
  uint32 u32Count = 0u;
  uint32 u32I = 0u;
  dm_crypto_gcm_opt_st stGcm;
  int iRc = DM_OK;

  if ('\0' == g_stVaultMgr.acStorePath[0])
  {
    return DM_OK;
  }
  (void)dm_fs_mkdir_p(g_stVaultMgr.acDataDir, 0700);

  for (u32I = 0u; u32I < BF_VAULT_ITEM_MAX; u32I++)
  {
    const bf_vault_secret_slot_st *pstS = &g_stVaultMgr.astSecrets[u32I];
    if ((DM_TRUE == pstS->bUsed) && (DM_TRUE == pstS->bHasLocalSecret))
    {
      uPlainLen += 2u + strlen(pstS->acRefID) + 2u + pstS->uSecretLen;
      u32Count++;
    }
  }

  pu8Plain = (uint8 *)dm_malloc_tag(uPlainLen, BF_MEM_TAG_CRYPTO);
  if (NULL == pu8Plain)
  {
    return DM_ALLOC;
  }
  dm_frame_wr32(pu8Plain, BF_VAULT_INNER_MAGIC);
  dm_frame_wr32(pu8Plain + 4u, u32Count);

  for (u32I = 0u; u32I < BF_VAULT_ITEM_MAX; u32I++)
  {
    const bf_vault_secret_slot_st *pstS = &g_stVaultMgr.astSecrets[u32I];
    if ((DM_TRUE == pstS->bUsed) && (DM_TRUE == pstS->bHasLocalSecret))
    {
      size_t uRLen = strlen(pstS->acRefID);
      dm_frame_wr16(pu8Plain + uOff, (uint)uRLen);
      uOff += 2u;
      memcpy(pu8Plain + uOff, pstS->acRefID, uRLen);
      uOff += uRLen;
      dm_frame_wr16(pu8Plain + uOff, (uint)pstS->uSecretLen);
      uOff += 2u;
      memcpy(pu8Plain + uOff, pstS->acSecret, pstS->uSecretLen);
      uOff += pstS->uSecretLen;
    }
  }

  memset(au8Salt, 0, sizeof(au8Salt));
  memset(au8Nonce, 0, sizeof(au8Nonce));
  memset(au8Key, 0, sizeof(au8Key));
  memset(au8Tag, 0, sizeof(au8Tag));

  iRc = dm_crypto_random(au8Salt, sizeof(au8Salt));
  if (DM_OK == iRc)
  {
    iRc = dm_crypto_random(au8Nonce, sizeof(au8Nonce));
  }
  if (DM_OK == iRc)
  {
    iRc = vault__derive_store_key_locked(au8Salt, au8Key);
  }
  if (DM_OK == iRc)
  {
    pu8Blob = (uint8 *)dm_malloc_tag(BF_VAULT_FILE_HDR_LEN + uPlainLen, BF_MEM_TAG_CRYPTO);
    if (NULL == pu8Blob)
    {
      iRc = DM_ALLOC;
    }
  }
  if (DM_OK == iRc)
  {
    memset(&stGcm, 0, sizeof(stGcm));
    stGcm.pu8Key = au8Key;
    stGcm.pu8Nonce = au8Nonce;
    stGcm.pu8Aad = (const uint8 *)BF_VAULT_FILE_MAGIC;
    stGcm.uAadLen = 4u;
    stGcm.pu8Input = pu8Plain;
    stGcm.uInputLen = uPlainLen;

    iRc = dm_crypto_aes256_gcm_seal(&stGcm, pu8Blob + BF_VAULT_FILE_HDR_LEN, au8Tag);
    if (DM_OK == iRc)
    {
      memcpy(pu8Blob, BF_VAULT_FILE_MAGIC, 4u);
      memcpy(pu8Blob + 4u, au8Salt, 32u);
      memcpy(pu8Blob + 36u, au8Nonce, DM_CRYPTO_GCM_NONCE_LEN);
      memcpy(pu8Blob + 36u + DM_CRYPTO_GCM_NONCE_LEN, au8Tag, DM_CRYPTO_GCM_TAG_LEN);
      iRc = dm_fs_write_atomic(g_stVaultMgr.acStorePath, pu8Blob, BF_VAULT_FILE_HDR_LEN + uPlainLen,
                               0600);
    }
  }

  dm_crypto_zero(au8Key, sizeof(au8Key));
  dm_crypto_zero(au8Salt, sizeof(au8Salt));
  dm_crypto_zero(au8Nonce, sizeof(au8Nonce));
  dm_crypto_zero(au8Tag, sizeof(au8Tag));
  dm_crypto_zero(pu8Plain, uPlainLen);
  dm_free_tag(pu8Plain);
  if (NULL != pu8Blob)
  {
    dm_free_tag(pu8Blob);
  }
  return iRc;
}

static int vault__store_secret(dm_in const char *pcRefID, dm_in const char *pcSecret,
                               dm_in size_t uSecretLen)
{
  uint32 u32I = 0u;
  int32 i32Slot = -1;
  int iRc = DM_OK;

  if (DM_FALSE == g_stVaultMgr.bLockReady)
  {
    return DM_LINK_ERR_STATE;
  }
  if ((NULL == pcRefID) || ('\0' == pcRefID[0]) || (NULL == pcSecret) || (0u == uSecretLen) ||
      (uSecretLen >= BF_SEC_SECRET_MAX))
  {
    return DM_INVALID;
  }

  dm_mutex_lock(&g_stVaultMgr.stLock);
  for (u32I = 0u; u32I < BF_VAULT_ITEM_MAX; u32I++)
  {
    bf_vault_secret_slot_st *pstS = &g_stVaultMgr.astSecrets[u32I];
    if ((DM_TRUE == pstS->bUsed) && (0 == strcmp(pstS->acRefID, pcRefID)))
    {
      i32Slot = (int32)u32I;
      break;
    }
    if ((DM_FALSE == pstS->bUsed) && (i32Slot < 0))
    {
      i32Slot = (int32)u32I;
    }
  }
  if (i32Slot < 0)
  {
    dm_mutex_unlock(&g_stVaultMgr.stLock);
    return DM_BUSY;
  }

  {
    bf_vault_secret_slot_st *pstS = &g_stVaultMgr.astSecrets[i32Slot];
    dm_crypto_zero(pstS->acSecret, sizeof(pstS->acSecret));
    pstS->bUsed = DM_TRUE;
    pstS->bHasLocalSecret = DM_TRUE;
    bf_str_copy(pstS->acRefID, sizeof(pstS->acRefID), pcRefID);
    memcpy(pstS->acSecret, pcSecret, uSecretLen);
    pstS->acSecret[uSecretLen] = '\0';
    pstS->uSecretLen = uSecretLen;
  }

  iRc = vault__persist_store_locked();
  dm_mutex_unlock(&g_stVaultMgr.stLock);
  return iRc;
}

/* ======================== sec_vault_item 元数据 DB 落库（严禁明文） ======================== */

typedef struct vault_meta_job
{
  bool_t bDelete;
  char acRefID[BF_VAULT_REF_CAP];
  char acScope[BF_VAULT_META_CAP];
  char acUsername[BF_VAULT_META_CAP];
  char acNote[256];
  int64 i64NowMs;
} vault_meta_job_st;

static int sec__vault_meta_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  vault_meta_job_st *pstJ = (vault_meta_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_TRUE == pstJ->bDelete)
  {
    iRc = dm_db_prep(pstDb, "DELETE FROM sec_vault_item WHERE ref_id=?1;", &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acRefID, -1);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "INSERT INTO sec_vault_item(ref_id, scope, username, note, updated_ms) "
                     "VALUES(?1, ?2, ?3, ?4, ?5) "
                     "ON CONFLICT(ref_id) DO UPDATE SET "
                     "scope=excluded.scope, username=excluded.username, note=excluded.note, "
                     "updated_ms=excluded.updated_ms;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acRefID, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->acScope, -1);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->acUsername, -1);
      (void)dm_db_bind_text(pstStmt, 4, pstJ->acNote, -1);
      (void)dm_db_bind_int64(pstStmt, 5, pstJ->i64NowMs);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

static void vault__upsert_meta_locked(dm_in const char *pcRefID, dm_in const char *pcScope,
                                      dm_in const char *pcUsername, dm_in const char *pcNote,
                                      dm_in int64 i64UpdatedMs, dm_in bool_t bAllocIfMissing,
                                      dm_in bool_t bCheckLww)
{
  uint32 u32I = 0u;
  int32 i32Slot = -1;

  if ((NULL == pcRefID) || ('\0' == pcRefID[0]))
    return;
  for (u32I = 0u; u32I < BF_VAULT_ITEM_MAX; u32I++)
  {
    bf_vault_secret_slot_st *pstS = &g_stVaultMgr.astSecrets[u32I];
    if ((DM_TRUE == pstS->bUsed) && (0 == strcmp(pstS->acRefID, pcRefID)))
    {
      if ((DM_TRUE == bCheckLww) && (pstS->i64UpdatedMs > i64UpdatedMs))
        return;
      i32Slot = (int32)u32I;
      break;
    }
    if ((DM_FALSE == pstS->bUsed) && (i32Slot < 0))
      i32Slot = (int32)u32I;
  }
  if (i32Slot < 0)
    return;
  {
    bf_vault_secret_slot_st *pstS = &g_stVaultMgr.astSecrets[i32Slot];
    if (DM_FALSE == pstS->bUsed)
    {
      if (DM_FALSE == bAllocIfMissing)
        return;
      memset(pstS, 0, sizeof(*pstS));
      pstS->bUsed = DM_TRUE;
      pstS->bHasLocalSecret = DM_FALSE;
      bf_str_copy(pstS->acRefID, sizeof(pstS->acRefID), pcRefID);
    }
    bf_str_copy(pstS->acScope, sizeof(pstS->acScope), pcScope);
    bf_str_copy(pstS->acUsername, sizeof(pstS->acUsername), pcUsername);
    bf_str_copy(pstS->acNote, sizeof(pstS->acNote), pcNote);
    pstS->i64UpdatedMs = i64UpdatedMs;
  }
}

static bool_t vault__delete_slot_locked(dm_in const char *pcRefID)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_VAULT_ITEM_MAX; u32I++)
  {
    bf_vault_secret_slot_st *pstS = &g_stVaultMgr.astSecrets[u32I];
    if ((DM_TRUE == pstS->bUsed) && (0 == strcmp(pstS->acRefID, pcRefID)))
    {
      bool_t bHadSecret = pstS->bHasLocalSecret;
      dm_crypto_zero(pstS, sizeof(*pstS));
      if (DM_TRUE == bHadSecret)
        (void)vault__persist_store_locked();
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void sec__vault_meta_db_done(dm_in int iRc, dm_io void *pvUser)
{
  vault_meta_job_st *pstJ = (vault_meta_job_st *)pvUser;

  if (DM_OK == iRc)
    sec__vault_sync_notify(pstJ->acRefID, pstJ->bDelete);
  else
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "VAULT_META_WRITE_FAIL", .i32Rc = iRc}), "ref=%s",
                pstJ->acRefID);
  dm_free_tag(pstJ);
}

static void vault__submit_meta_upsert(dm_in const char *pcRefID, dm_in const char *pcScope,
                                      dm_in const char *pcUsername, dm_in const char *pcNote)
{
  int64 i64Now = bf_now_utc_ms();
  vault_meta_job_st *pstJ = NULL;

  if (DM_TRUE == g_stVaultMgr.bLockReady)
  {
    dm_mutex_lock(&g_stVaultMgr.stLock);
    vault__upsert_meta_locked(pcRefID, pcScope, pcUsername, pcNote, i64Now, DM_FALSE, DM_FALSE);
    dm_mutex_unlock(&g_stVaultMgr.stLock);
  }

  pstJ = (vault_meta_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return;
  pstJ->bDelete = DM_FALSE;
  bf_str_copy(pstJ->acRefID, sizeof(pstJ->acRefID), pcRefID);
  bf_str_copy(pstJ->acScope, sizeof(pstJ->acScope), pcScope);
  bf_str_copy(pstJ->acUsername, sizeof(pstJ->acUsername), pcUsername);
  bf_str_copy(pstJ->acNote, sizeof(pstJ->acNote), pcNote);
  pstJ->i64NowMs = i64Now;

  if (DM_OK != dm_db_submit(sec__vault_meta_db_job, sec__vault_meta_db_done, pstJ))
    dm_free_tag(pstJ);
}

void sec__vault_sync_meta_upsert_mem(dm_in const char *pcRefID, dm_in const char *pcScope,
                                     dm_in const char *pcUsername, dm_in const char *pcNote,
                                     dm_in int64 i64UpdatedMs)
{
  if (DM_FALSE == g_stVaultMgr.bLockReady)
    return;
  dm_mutex_lock(&g_stVaultMgr.stLock);
  vault__upsert_meta_locked(pcRefID, pcScope, pcUsername, pcNote, i64UpdatedMs, DM_TRUE, DM_TRUE);
  dm_mutex_unlock(&g_stVaultMgr.stLock);
}

void sec__vault_sync_meta_delete_mem(dm_in const char *pcRefID)
{
  if ((DM_FALSE == g_stVaultMgr.bLockReady) || (NULL == pcRefID) || ('\0' == pcRefID[0]))
    return;
  dm_mutex_lock(&g_stVaultMgr.stLock);
  (void)vault__delete_slot_locked(pcRefID);
  dm_mutex_unlock(&g_stVaultMgr.stLock);
}

/* ======================== 生命周期 ======================== */

static void vault__load_meta_db_locked(void)
{
  dm_stmt_st *pstStmt = NULL;

  if (NULL == dm_db_init_handle())
    return;
  if (DM_OK != dm_db_prep(dm_db_init_handle(),
                          "SELECT ref_id, scope, username, note, updated_ms FROM sec_vault_item;",
                          &pstStmt))
    return;
  while (DM_DB_ROW == dm_db_step(pstStmt))
  {
    vault__upsert_meta_locked(dm_db_col_text(pstStmt, 0), dm_db_col_text(pstStmt, 1),
                              dm_db_col_text(pstStmt, 2), dm_db_col_text(pstStmt, 3),
                              dm_db_col_int64(pstStmt, 4), DM_TRUE, DM_FALSE);
  }
  dm_db_finalize(pstStmt);
}

int sec__vault_init(dm_in const char *pcDataDir, dm_in bool_t bIsolated)
{
  int iRc = DM_OK;

  memset(&g_stVaultMgr, 0, sizeof(g_stVaultMgr));
  if (DM_OK != dm_mutex_init(&g_stVaultMgr.stLock))
  {
    return DM_IO;
  }
  g_stVaultMgr.bLockReady = DM_TRUE;
  g_stVaultMgr.eBackend =
      (DM_TRUE == bIsolated) ? BF_SEC_VAULT_BACKEND_ISOLATED : BF_SEC_VAULT_BACKEND_HOST;
  if ((NULL != pcDataDir) && ('\0' != pcDataDir[0]))
  {
    bf_str_copy(g_stVaultMgr.acDataDir, sizeof(g_stVaultMgr.acDataDir), pcDataDir);
    if (DM_TRUE == bIsolated)
    {
      (void)snprintf(g_stVaultMgr.acStorePath, sizeof(g_stVaultMgr.acStorePath),
                     "%s/isolated_secrets", g_stVaultMgr.acDataDir);
    }
    else
    {
      (void)snprintf(g_stVaultMgr.acStorePath, sizeof(g_stVaultMgr.acStorePath),
                     "%s/vault_secrets.enc", g_stVaultMgr.acDataDir);
      (void)snprintf(g_stVaultMgr.acKeyPath, sizeof(g_stVaultMgr.acKeyPath), "%s/.vault_master.key",
                     g_stVaultMgr.acDataDir);
    }
  }

  dm_mutex_lock(&g_stVaultMgr.stLock);
  iRc = vault__load_store_locked();
  if (DM_OK == iRc)
  {
    vault__load_meta_db_locked();
  }
  dm_mutex_unlock(&g_stVaultMgr.stLock);
  if (DM_OK != iRc)
  {
    BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "VAULT_LOAD_FAIL", .i32Rc = iRc}),
                 "action=refuse_overwrite");
    sec__vault_fini();
    return iRc;
  }

  g_stVaultMgr.bInited = DM_TRUE;
  return DM_OK;
}

void sec__vault_fini(void)
{
  if (DM_TRUE == g_stVaultMgr.bLockReady)
  {
    dm_mutex_lock(&g_stVaultMgr.stLock);
    dm_crypto_zero(g_stVaultMgr.astTickets, sizeof(g_stVaultMgr.astTickets));
    dm_crypto_zero(g_stVaultMgr.astSecrets, sizeof(g_stVaultMgr.astSecrets));
    dm_crypto_zero(g_stVaultMgr.au8HostMaster, sizeof(g_stVaultMgr.au8HostMaster));
    dm_mutex_unlock(&g_stVaultMgr.stLock);
    dm_mutex_destroy(&g_stVaultMgr.stLock);
  }
  dm_crypto_zero(&g_stVaultMgr, sizeof(g_stVaultMgr));
}

bf_sec_vault_backend_et gate_vault_backend_mode(void)
{
  return g_stVaultMgr.eBackend;
}

int gate_vault_isolated_path(dm_out char *pcOut, dm_in size_t uCap)
{
  if ((NULL == pcOut) || (0u == uCap))
  {
    return DM_INVALID;
  }
  if ('\0' == g_stVaultMgr.acStorePath[0])
  {
    pcOut[0] = '\0';
    return DM_NOT_FOUND;
  }
  bf_str_copy(pcOut, uCap, g_stVaultMgr.acStorePath);
  return DM_OK;
}

/* ======================== 一次性凭据票据与 X25519 信封 ======================== */

int gate_ticket_issue(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in const char *pcScope,
                      dm_in int64 i64NowMs, dm_out bf_sec_ticket_out_st *pstOut)
{
  uint8 au8Rand[16];
  char acRandHex[33];
  uint32 u32I = 0u;
  int32 i32Slot = -1;
  int iRc = DM_OK;

  if (DM_FALSE == g_stVaultMgr.bLockReady)
  {
    return DM_LINK_ERR_STATE;
  }
  if (NULL == pstOut)
  {
    return DM_INVALID;
  }
  if (i64NowMs <= 0)
  {
    i64NowMs = bf_now_utc_ms();
  }
  memset(pstOut, 0, sizeof(*pstOut));

  dm_mutex_lock(&g_stVaultMgr.stLock);
  for (u32I = 0u; u32I < BF_VAULT_TICKET_MAX; u32I++)
  {
    bf_vault_ticket_slot_st *pstT = &g_stVaultMgr.astTickets[u32I];
    if ((DM_FALSE == pstT->bUsed) || (DM_TRUE == pstT->bConsumed) || (i64NowMs > pstT->i64ExpireMs))
    {
      if ((DM_TRUE == pstT->bUsed) && (i64NowMs > pstT->i64ExpireMs))
      {
        dm_crypto_zero(pstT->au8Priv, sizeof(pstT->au8Priv));
      }
      if (i32Slot < 0)
      {
        i32Slot = (int32)u32I;
      }
    }
  }
  if (i32Slot < 0)
  {
    dm_mutex_unlock(&g_stVaultMgr.stLock);
    return DM_BUSY;
  }

  {
    bf_vault_ticket_slot_st *pstT = &g_stVaultMgr.astTickets[i32Slot];
    dm_crypto_zero(pstT, sizeof(*pstT));
    iRc = dm_crypto_random(au8Rand, sizeof(au8Rand));
    if (DM_OK == iRc)
    {
      iRc = dm_crypto_x25519_keygen(pstT->au8Priv, pstT->au8Pub);
    }
    if (DM_OK != iRc)
    {
      dm_crypto_zero(pstT, sizeof(*pstT));
      dm_crypto_zero(au8Rand, sizeof(au8Rand));
      dm_mutex_unlock(&g_stVaultMgr.stLock);
      return iRc;
    }

    sec__bytes_to_hex(au8Rand, sizeof(au8Rand), acRandHex);
    dm_crypto_zero(au8Rand, sizeof(au8Rand));

    pstT->bUsed = DM_TRUE;
    pstT->bConsumed = DM_FALSE;
    pstT->i64ProjID = i64ProjID;
    pstT->i64BotID = i64BotID;
    pstT->i64ExpireMs = i64NowMs + BF_SEC_TICKET_TTL_MS;
    (void)snprintf(pstT->acTicketID, sizeof(pstT->acTicketID), "tkt_%s", acRandHex);
    bf_str_copy(pstT->acScope, sizeof(pstT->acScope), pcScope);

    bf_str_copy(pstOut->acTicketID, sizeof(pstOut->acTicketID), pstT->acTicketID);
    sec__bytes_to_hex(pstT->au8Pub, sizeof(pstT->au8Pub), pstOut->acTargetPubHex);
    pstOut->i64ExpireMs = pstT->i64ExpireMs;
  }
  dm_mutex_unlock(&g_stVaultMgr.stLock);
  return DM_OK;
}

int gate_vault_seal_envelope(dm_in const char *pcTicketID, dm_in const char *pcTargetPubHex,
                             dm_in const char *pcSecretJson, dm_in size_t uSecretLen,
                             dm_out char *pcEnvJsonOut, dm_in size_t uEnvCap)
{
  uint8 au8TargetPub[DM_CRYPTO_X25519_KEY_LEN];
  uint8 au8EphPriv[DM_CRYPTO_X25519_KEY_LEN];
  uint8 au8EphPub[DM_CRYPTO_X25519_KEY_LEN];
  uint8 au8Shared[DM_CRYPTO_X25519_KEY_LEN];
  uint8 au8Derived[DM_CRYPTO_AES256_KEY_LEN + DM_CRYPTO_GCM_NONCE_LEN];
  uint8 au8Tag[DM_CRYPTO_GCM_TAG_LEN];
  uint8 *pu8Cipher = NULL;
  char *pcCipherHex = NULL;
  char acEphPubHex[65];
  char acTagHex[33];
  dm_crypto_hkdf_opt_st stHkdf;
  dm_crypto_gcm_opt_st stGcm;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstRoot = NULL;
  char *pcOut = NULL;
  size_t uOutLen = 0u;
  int iRc = DM_OK;

  if ((NULL == pcTicketID) || ('\0' == pcTicketID[0]) || (NULL == pcTargetPubHex) ||
      (NULL == pcSecretJson) || (0u == uSecretLen) || (uSecretLen >= BF_SEC_SECRET_MAX) ||
      (NULL == pcEnvJsonOut) || (0u == uEnvCap))
  {
    return DM_INVALID;
  }
  if (DM_FALSE == sec__hex_to_bytes(pcTargetPubHex, au8TargetPub, sizeof(au8TargetPub)))
  {
    return DM_INVALID;
  }

  memset(au8EphPriv, 0, sizeof(au8EphPriv));
  memset(au8EphPub, 0, sizeof(au8EphPub));
  memset(au8Shared, 0, sizeof(au8Shared));
  memset(au8Derived, 0, sizeof(au8Derived));
  memset(au8Tag, 0, sizeof(au8Tag));

  iRc = dm_crypto_x25519_keygen(au8EphPriv, au8EphPub);
  if (DM_OK == iRc)
  {
    iRc = dm_crypto_x25519_shared(au8EphPriv, au8TargetPub, au8Shared);
  }
  if (DM_OK == iRc)
  {
    memset(&stHkdf, 0, sizeof(stHkdf));
    stHkdf.pu8Ikm = au8Shared;
    stHkdf.uIkmLen = sizeof(au8Shared);
    stHkdf.pu8Salt = (const uint8 *)pcTicketID;
    stHkdf.uSaltLen = strlen(pcTicketID);
    stHkdf.pu8Info = (const uint8 *)BF_VAULT_HKDF_INFO;
    stHkdf.uInfoLen = strlen(BF_VAULT_HKDF_INFO);
    iRc = dm_crypto_hkdf_sha256(&stHkdf, au8Derived, sizeof(au8Derived));
  }
  if (DM_OK == iRc)
  {
    pu8Cipher = (uint8 *)dm_malloc_tag(uSecretLen, BF_MEM_TAG_CRYPTO);
    pcCipherHex = (char *)dm_malloc_tag((uSecretLen * 2u) + 1u, BF_MEM_TAG_CRYPTO);
    if ((NULL == pu8Cipher) || (NULL == pcCipherHex))
    {
      iRc = DM_ALLOC;
    }
  }
  if (DM_OK == iRc)
  {
    memset(&stGcm, 0, sizeof(stGcm));
    stGcm.pu8Key = au8Derived;
    stGcm.pu8Nonce = au8Derived + DM_CRYPTO_AES256_KEY_LEN;
    stGcm.pu8Aad = (const uint8 *)pcTicketID;
    stGcm.uAadLen = strlen(pcTicketID);
    stGcm.pu8Input = (const uint8 *)pcSecretJson;
    stGcm.uInputLen = uSecretLen;
    iRc = dm_crypto_aes256_gcm_seal(&stGcm, pu8Cipher, au8Tag);
  }
  if (DM_OK == iRc)
  {
    sec__bytes_to_hex(au8EphPub, sizeof(au8EphPub), acEphPubHex);
    sec__bytes_to_hex(pu8Cipher, uSecretLen, pcCipherHex);
    sec__bytes_to_hex(au8Tag, sizeof(au8Tag), acTagHex);

    pstDoc = dm_json_mut_new(DM_FALSE);
    if (NULL == pstDoc)
    {
      iRc = DM_ALLOC;
    }
    else
    {
      pstRoot = dm_json_mut_obj(pstDoc);
      if (NULL == pstRoot)
      {
        iRc = DM_ALLOC;
      }
      else
      {
        dm_json_mut_set_root(pstDoc, pstRoot);
        (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "ticket_id", pcTicketID);
        (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "eph_pub_hex", acEphPubHex);
        (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "cipher_hex", pcCipherHex);
        (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "tag_hex", acTagHex);
        pcOut = dm_json_write(pstDoc, &uOutLen);
        if (NULL == pcOut)
        {
          iRc = DM_ALLOC;
        }
        else if (uOutLen + 1u > uEnvCap)
        {
          iRc = DM_OVERFLOW;
        }
        else
        {
          memcpy(pcEnvJsonOut, pcOut, uOutLen + 1u);
        }
      }
    }
  }

  dm_crypto_zero(au8EphPriv, sizeof(au8EphPriv));
  dm_crypto_zero(au8Shared, sizeof(au8Shared));
  dm_crypto_zero(au8Derived, sizeof(au8Derived));
  if (NULL != pcOut)
  {
    dm_json_free(pcOut);
  }
  if (NULL != pstDoc)
  {
    dm_json_mut_free(pstDoc);
  }
  if (NULL != pcCipherHex)
  {
    dm_free_tag(pcCipherHex);
  }
  if (NULL != pu8Cipher)
  {
    dm_free_tag(pu8Cipher);
  }
  return iRc;
}

static void vault__gen_ref_id(dm_out char *pcRefID, dm_in size_t uCap)
{
  uint8 au8Rand[8];
  char acHex[17];

  memset(au8Rand, 0, sizeof(au8Rand));
  (void)dm_crypto_random(au8Rand, sizeof(au8Rand));
  sec__bytes_to_hex(au8Rand, sizeof(au8Rand), acHex);
  (void)snprintf(pcRefID, uCap, "vault_%s", acHex);
}

static int vault__consume_ticket(dm_in const char *pcTicketID, dm_in int64 i64NowMs,
                                 dm_out uint8 au8Priv[DM_CRYPTO_X25519_KEY_LEN],
                                 dm_out char *pcScopeOut, dm_in size_t uScopeCap)
{
  uint32 u32I = 0u;
  bool_t bFoundTicket = DM_FALSE;
  int iRc = DM_OK;

  dm_mutex_lock(&g_stVaultMgr.stLock);
  for (u32I = 0u; u32I < BF_VAULT_TICKET_MAX; u32I++)
  {
    bf_vault_ticket_slot_st *pstT = &g_stVaultMgr.astTickets[u32I];
    if ((DM_TRUE != pstT->bUsed) || (0 != strcmp(pstT->acTicketID, pcTicketID)))
    {
      continue;
    }
    bFoundTicket = DM_TRUE;
    if ((DM_TRUE == pstT->bConsumed) || (i64NowMs > pstT->i64ExpireMs))
    {
      pstT->bConsumed = DM_TRUE;
      dm_crypto_zero(pstT->au8Priv, sizeof(pstT->au8Priv));
      iRc = BF_SEC_E_TICKET_USED;
    }
    else
    {
      pstT->bConsumed = DM_TRUE;
      memcpy(au8Priv, pstT->au8Priv, DM_CRYPTO_X25519_KEY_LEN);
      dm_crypto_zero(pstT->au8Priv, sizeof(pstT->au8Priv));
      bf_str_copy(pcScopeOut, uScopeCap, pstT->acScope);
    }
    break;
  }
  dm_mutex_unlock(&g_stVaultMgr.stLock);
  return (DM_TRUE == bFoundTicket) ? iRc : BF_SEC_E_TICKET_USED;
}

static int vault__parse_and_store_secret(dm_in const uint8 *pu8Plain, dm_in size_t uPlainLen,
                                         dm_in const char *pcTicketScope, dm_out char *pcRefIDOut,
                                         dm_in size_t uRefCap)
{
  dm_json_doc_t *pstInnerDoc = NULL;
  const dm_json_val_t *pstInnerRoot = NULL;
  const char *pcSecret = NULL;
  const char *pcScope = NULL;
  const char *pcUser = NULL;
  const char *pcNote = NULL;
  const char *pcReqRef = NULL;
  char acRefID[BF_VAULT_REF_CAP];
  int iJsonErr = DM_OK;
  int iRc = DM_OK;

  memset(acRefID, 0, sizeof(acRefID));
  pstInnerDoc = dm_json_read_sensitive((const char *)pu8Plain, uPlainLen, 0u, &iJsonErr);
  if (NULL == pstInnerDoc)
  {
    return (DM_OK != iJsonErr) ? iJsonErr : DM_JSON_SYNTAX;
  }

  pstInnerRoot = dm_json_doc_root(pstInnerDoc);
  pcSecret = dm_json_str(pstInnerRoot, "/secret", NULL);
  if (NULL == pcSecret)
  {
    pcSecret = dm_json_str(pstInnerRoot, "/password", NULL);
  }
  pcScope = dm_json_str(pstInnerRoot, "/scope", pcTicketScope);
  pcUser = dm_json_str(pstInnerRoot, "/username", "");
  pcNote = dm_json_str(pstInnerRoot, "/note", "");
  pcReqRef = dm_json_str(pstInnerRoot, "/ref_id", NULL);

  if ((NULL == pcSecret) || ('\0' == pcSecret[0]))
  {
    dm_json_doc_free(pstInnerDoc);
    return DM_INVALID;
  }
  if ((NULL != pcReqRef) && ('\0' != pcReqRef[0]))
  {
    bf_str_copy(acRefID, sizeof(acRefID), pcReqRef);
  }
  else
  {
    vault__gen_ref_id(acRefID, sizeof(acRefID));
  }
  iRc = vault__store_secret(acRefID, pcSecret, strlen(pcSecret));
  if (DM_OK == iRc)
  {
    vault__submit_meta_upsert(acRefID, pcScope, pcUser, pcNote);
    if ((NULL != pcRefIDOut) && (uRefCap > 0u))
    {
      bf_str_copy(pcRefIDOut, uRefCap, acRefID);
    }
  }
  dm_json_doc_free(pstInnerDoc);
  return iRc;
}

int gate_vault_submit_frame(dm_in uint8 u8FrameFlag, dm_io uint8 *pu8Payload,
                            dm_in size_t uPayloadLen, dm_in int64 i64NowMs, dm_out char *pcRefIDOut,
                            dm_in size_t uRefCap)
{
  dm_json_doc_t *pstEnvDoc = NULL;
  const dm_json_val_t *pstEnvRoot = NULL;
  const char *pcTicketID = NULL;
  const char *pcEphPubHex = NULL;
  const char *pcCipherHex = NULL;
  const char *pcTagHex = NULL;
  uint8 au8Priv[DM_CRYPTO_X25519_KEY_LEN];
  uint8 au8PeerPub[DM_CRYPTO_X25519_KEY_LEN];
  uint8 au8Shared[DM_CRYPTO_X25519_KEY_LEN];
  uint8 au8Derived[DM_CRYPTO_AES256_KEY_LEN + DM_CRYPTO_GCM_NONCE_LEN];
  uint8 au8Tag[DM_CRYPTO_GCM_TAG_LEN];
  uint8 *pu8Cipher = NULL;
  uint8 *pu8Plain = NULL;
  size_t uCipherLen = 0u;
  char acTicketScope[BF_VAULT_META_CAP];
  dm_crypto_hkdf_opt_st stHkdf;
  dm_crypto_gcm_opt_st stGcm;
  int iJsonErr = DM_OK;
  int iRc = DM_OK;

  if (0u == (u8FrameFlag & DM_FRAME_F_SENSITIVE))
  {
    if ((NULL != pu8Payload) && (uPayloadLen > 0u))
      dm_crypto_zero(pu8Payload, uPayloadLen);
    return BF_SEC_E_SENSITIVE_REQUIRED;
  }
  if (DM_FALSE == g_stVaultMgr.bLockReady)
  {
    if ((NULL != pu8Payload) && (uPayloadLen > 0u))
      dm_crypto_zero(pu8Payload, uPayloadLen);
    return DM_LINK_ERR_STATE;
  }
  if ((NULL == pu8Payload) || (0u == uPayloadLen))
    return DM_INVALID;
  if (i64NowMs <= 0)
    i64NowMs = bf_now_utc_ms();

  memset(au8Priv, 0, sizeof(au8Priv));
  memset(au8PeerPub, 0, sizeof(au8PeerPub));
  memset(au8Shared, 0, sizeof(au8Shared));
  memset(au8Derived, 0, sizeof(au8Derived));
  memset(au8Tag, 0, sizeof(au8Tag));
  memset(acTicketScope, 0, sizeof(acTicketScope));

  pstEnvDoc = dm_json_read_sensitive((const char *)pu8Payload, uPayloadLen, 0u, &iJsonErr);
  dm_crypto_zero(pu8Payload, uPayloadLen);
  if (NULL == pstEnvDoc)
    return (DM_OK != iJsonErr) ? iJsonErr : DM_JSON_SYNTAX;
  pstEnvRoot = dm_json_doc_root(pstEnvDoc);
  pcTicketID = dm_json_str(pstEnvRoot, "/ticket_id", NULL);
  pcEphPubHex = dm_json_str(pstEnvRoot, "/eph_pub_hex", NULL);
  pcCipherHex = dm_json_str(pstEnvRoot, "/cipher_hex", NULL);
  pcTagHex = dm_json_str(pstEnvRoot, "/tag_hex", NULL);
  if ((NULL == pcTicketID) || ('\0' == pcTicketID[0]) || (NULL == pcEphPubHex) ||
      (NULL == pcCipherHex) || (NULL == pcTagHex))
  {
    dm_json_doc_free(pstEnvDoc);
    return DM_INVALID;
  }

  iRc = vault__consume_ticket(pcTicketID, i64NowMs, au8Priv, acTicketScope, sizeof(acTicketScope));
  if (DM_OK != iRc)
  {
    dm_crypto_zero(au8Priv, sizeof(au8Priv));
    dm_json_doc_free(pstEnvDoc);
    return iRc;
  }

  {
    size_t uHexLen = strlen(pcCipherHex);
    if ((0u == uHexLen) || (0u != (uHexLen % 2u)) || ((uHexLen / 2u) >= BF_SEC_SECRET_MAX))
      iRc = DM_INVALID;
    else
    {
      uCipherLen = uHexLen / 2u;
      pu8Cipher = (uint8 *)dm_malloc_tag(uCipherLen, BF_MEM_TAG_CRYPTO);
      pu8Plain = (uint8 *)dm_malloc_tag(uCipherLen + 1u, BF_MEM_TAG_CRYPTO);
      if ((NULL == pu8Cipher) || (NULL == pu8Plain))
        iRc = DM_ALLOC;
    }
  }

  if ((DM_OK == iRc) &&
      ((DM_FALSE == sec__hex_to_bytes(pcEphPubHex, au8PeerPub, sizeof(au8PeerPub))) ||
       (DM_FALSE == sec__hex_to_bytes(pcTagHex, au8Tag, sizeof(au8Tag))) ||
       (DM_FALSE == sec__hex_to_bytes(pcCipherHex, pu8Cipher, uCipherLen))))
    iRc = DM_INVALID;
  if (DM_OK == iRc)
    iRc = dm_crypto_x25519_shared(au8Priv, au8PeerPub, au8Shared);
  dm_crypto_zero(au8Priv, sizeof(au8Priv));

  if (DM_OK == iRc)
  {
    memset(&stHkdf, 0, sizeof(stHkdf));
    stHkdf.pu8Ikm = au8Shared;
    stHkdf.uIkmLen = sizeof(au8Shared);
    stHkdf.pu8Salt = (const uint8 *)pcTicketID;
    stHkdf.uSaltLen = strlen(pcTicketID);
    stHkdf.pu8Info = (const uint8 *)BF_VAULT_HKDF_INFO;
    stHkdf.uInfoLen = strlen(BF_VAULT_HKDF_INFO);
    iRc = dm_crypto_hkdf_sha256(&stHkdf, au8Derived, sizeof(au8Derived));
  }
  if (DM_OK == iRc)
  {
    memset(&stGcm, 0, sizeof(stGcm));
    stGcm.pu8Key = au8Derived;
    stGcm.pu8Nonce = au8Derived + DM_CRYPTO_AES256_KEY_LEN;
    stGcm.pu8Aad = (const uint8 *)pcTicketID;
    stGcm.uAadLen = strlen(pcTicketID);
    stGcm.pu8Input = pu8Cipher;
    stGcm.uInputLen = uCipherLen;
    iRc = dm_crypto_aes256_gcm_open(&stGcm, au8Tag, pu8Plain);
  }
  if (DM_OK == iRc)
  {
    pu8Plain[uCipherLen] = '\0';
    iRc = vault__parse_and_store_secret(pu8Plain, uCipherLen, acTicketScope, pcRefIDOut, uRefCap);
  }

  dm_crypto_zero(au8Shared, sizeof(au8Shared));
  dm_crypto_zero(au8Derived, sizeof(au8Derived));
  if (NULL != pu8Plain)
  {
    dm_crypto_zero(pu8Plain, uCipherLen + 1u);
    dm_free_tag(pu8Plain);
  }
  if (NULL != pu8Cipher)
    dm_free_tag(pu8Cipher);
  dm_json_doc_free(pstEnvDoc);
  return iRc;
}

int gate_vault_upsert_frame(dm_in uint8 u8FrameFlag, dm_io uint8 *pu8Payload,
                            dm_in size_t uPayloadLen, dm_out char *pcRefIDOut, dm_in size_t uRefCap)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcSecret = NULL;
  const char *pcScope = NULL;
  const char *pcUser = NULL;
  const char *pcNote = NULL;
  const char *pcReqRef = NULL;
  char acRefID[BF_VAULT_REF_CAP];
  int iJsonErr = DM_OK;
  int iRc = DM_OK;

  if (0u == (u8FrameFlag & DM_FRAME_F_SENSITIVE))
  {
    if ((NULL != pu8Payload) && (uPayloadLen > 0u))
    {
      dm_crypto_zero(pu8Payload, uPayloadLen);
    }
    return BF_SEC_E_SENSITIVE_REQUIRED;
  }
  if (DM_FALSE == g_stVaultMgr.bLockReady)
  {
    if ((NULL != pu8Payload) && (uPayloadLen > 0u))
    {
      dm_crypto_zero(pu8Payload, uPayloadLen);
    }
    return DM_LINK_ERR_STATE;
  }
  if ((NULL == pu8Payload) || (0u == uPayloadLen))
  {
    return DM_INVALID;
  }

  pstDoc = dm_json_read_sensitive((const char *)pu8Payload, uPayloadLen, 0u, &iJsonErr);
  dm_crypto_zero(pu8Payload, uPayloadLen);
  if (NULL == pstDoc)
  {
    return (DM_OK != iJsonErr) ? iJsonErr : DM_JSON_SYNTAX;
  }

  pstRoot = dm_json_doc_root(pstDoc);
  pcSecret = dm_json_str(pstRoot, "/secret", NULL);
  if (NULL == pcSecret)
  {
    pcSecret = dm_json_str(pstRoot, "/password", NULL);
  }
  pcScope = dm_json_str(pstRoot, "/scope", "");
  pcUser = dm_json_str(pstRoot, "/username", "");
  pcNote = dm_json_str(pstRoot, "/note", "");
  pcReqRef = dm_json_str(pstRoot, "/ref_id", NULL);

  if ((NULL == pcSecret) || ('\0' == pcSecret[0]))
  {
    dm_json_doc_free(pstDoc);
    return DM_INVALID;
  }

  memset(acRefID, 0, sizeof(acRefID));
  if ((NULL != pcReqRef) && ('\0' != pcReqRef[0]))
  {
    bf_str_copy(acRefID, sizeof(acRefID), pcReqRef);
  }
  else
  {
    vault__gen_ref_id(acRefID, sizeof(acRefID));
  }

  iRc = vault__store_secret(acRefID, pcSecret, strlen(pcSecret));
  if (DM_OK == iRc)
  {
    vault__submit_meta_upsert(acRefID, pcScope, pcUser, pcNote);
    if ((NULL != pcRefIDOut) && (uRefCap > 0u))
    {
      bf_str_copy(pcRefIDOut, uRefCap, acRefID);
    }
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

int gate_vault_fetch_for_fill(dm_in const char *pcRefID, dm_out char *pcSecret, dm_in size_t uCap,
                              dm_out size_t *puLen)
{
  uint32 u32I = 0u;
  int iRc = DM_NOT_FOUND;

  if ((NULL == pcRefID) || ('\0' == pcRefID[0]) || (NULL == pcSecret) || (0u == uCap))
  {
    return DM_INVALID;
  }
  if (NULL != puLen)
  {
    *puLen = 0u;
  }
  if (DM_FALSE == g_stVaultMgr.bLockReady)
  {
    return DM_LINK_ERR_STATE;
  }

  dm_mutex_lock(&g_stVaultMgr.stLock);
  for (u32I = 0u; u32I < BF_VAULT_ITEM_MAX; u32I++)
  {
    const bf_vault_secret_slot_st *pstS = &g_stVaultMgr.astSecrets[u32I];
    if ((DM_TRUE == pstS->bUsed) && (0 == strcmp(pstS->acRefID, pcRefID)))
    {
      if ((DM_FALSE == pstS->bHasLocalSecret) || (0u == pstS->uSecretLen))
      {
        break;
      }
      if (pstS->uSecretLen + 1u > uCap)
      {
        iRc = DM_OVERFLOW;
      }
      else
      {
        memcpy(pcSecret, pstS->acSecret, pstS->uSecretLen + 1u);
        if (NULL != puLen)
        {
          *puLen = pstS->uSecretLen;
        }
        iRc = DM_OK;
      }
      break;
    }
  }
  dm_mutex_unlock(&g_stVaultMgr.stLock);
  return iRc;
}

int gate_vault_delete(dm_in const char *pcRefID)
{
  bool_t bFound = DM_FALSE;
  vault_meta_job_st *pstJ = NULL;

  if (DM_FALSE == g_stVaultMgr.bLockReady)
  {
    return DM_LINK_ERR_STATE;
  }
  if ((NULL == pcRefID) || ('\0' == pcRefID[0]))
  {
    return DM_INVALID;
  }

  dm_mutex_lock(&g_stVaultMgr.stLock);
  bFound = vault__delete_slot_locked(pcRefID);
  dm_mutex_unlock(&g_stVaultMgr.stLock);

  pstJ = (vault_meta_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL != pstJ)
  {
    pstJ->bDelete = DM_TRUE;
    bf_str_copy(pstJ->acRefID, sizeof(pstJ->acRefID), pcRefID);
    if (DM_OK != dm_db_submit(sec__vault_meta_db_job, sec__vault_meta_db_done, pstJ))
    {
      dm_free_tag(pstJ);
    }
  }
  return (DM_TRUE == bFound) ? DM_OK : DM_NOT_FOUND;
}

int gate_vault_list_meta(dm_in const char *pcScopeOpt, dm_out bf_sec_vault_meta_st *pastOut,
                         dm_in uint32 u32Cap, dm_out uint32 *pu32CountOut)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;

  if (NULL != pu32CountOut)
  {
    *pu32CountOut = 0u;
  }
  if ((NULL == pastOut) || (0u == u32Cap) || (NULL == pu32CountOut))
  {
    return DM_INVALID;
  }
  if (DM_FALSE == g_stVaultMgr.bLockReady)
  {
    return DM_OK;
  }
  dm_mutex_lock(&g_stVaultMgr.stLock);
  for (u32I = 0u; (u32I < BF_VAULT_ITEM_MAX) && (u32Cnt < u32Cap); u32I++)
  {
    const bf_vault_secret_slot_st *pstS = &g_stVaultMgr.astSecrets[u32I];
    bf_sec_vault_meta_st *pstM = NULL;
    if (DM_FALSE == pstS->bUsed)
    {
      continue;
    }
    if ((NULL != pcScopeOpt) && ('\0' != pcScopeOpt[0]) && (0 != strcmp(pstS->acScope, pcScopeOpt)))
    {
      continue;
    }
    pstM = &pastOut[u32Cnt++];
    memset(pstM, 0, sizeof(*pstM));
    bf_str_copy(pstM->acRefID, sizeof(pstM->acRefID), pstS->acRefID);
    bf_str_copy(pstM->acScope, sizeof(pstM->acScope), pstS->acScope);
    bf_str_copy(pstM->acUsername, sizeof(pstM->acUsername), pstS->acUsername);
    bf_str_copy(pstM->acNote, sizeof(pstM->acNote), pstS->acNote);
    pstM->i64UpdatedMs = pstS->i64UpdatedMs;
  }
  dm_mutex_unlock(&g_stVaultMgr.stLock);
  *pu32CountOut = u32Cnt;
  return DM_OK;
}
