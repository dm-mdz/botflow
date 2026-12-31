/**
 ******************************************************************************
 * @file    bf_svc_gate_vault.c
 * @brief   M4 密码保险箱与跨设备 X25519 凭据信封引擎（0x04 敏感帧强制门禁、
 *          5 分钟一次性票据、AES-256-GCM 48KB 多行 PEM/.p8 密文库与非敏元数据落库）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.vault"

#include "bf_mem_tags.h"
#include "bf_svc_sec_priv.h"
#include "common/bf_dfx_log.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

#define BF_VAULT_TICKET_MAX 64u
#define BF_VAULT_ITEM_MAX 128u
#define BF_VAULT_REF_CAP 65u
#define BF_VAULT_META_CAP 128u
#define BF_VAULT_FILE_MAGIC "BFV2"
#define BF_VAULT_INNER_MAGIC 0x42465631u /* "BFV1" */
#define BF_VAULT_FILE_HDR_LEN (4u + 32u + DM_CRYPTO_GCM_NONCE_LEN + DM_CRYPTO_GCM_TAG_LEN)
#define BF_VAULT_HKDF_INFO "botflow-vault-v1"

extern int gate_acct_vault_get_active_dek(dm_out char *pcAcctIDOut, dm_in size_t uAcctCap,
                                          dm_out uint8 au8DekOut[DM_CRYPTO_AES256_KEY_LEN]);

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
  char acOwnerDeviceID[64];
  char acSecretKind[32];
  char acMetaJson[512];
  int64 i64UpdatedMs;
  char *pcSecret; /* dm_malloc_tag(BF_MEM_TAG_CRYPTO)，销毁前必 dm_crypto_zero */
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
  char acAccountID[40];
  uint8 au8AcctDek[DM_CRYPTO_AES256_KEY_LEN];
  bool_t bHasAcctDek;
  bf_vault_ticket_slot_st astTickets[BF_VAULT_TICKET_MAX];
  bf_vault_secret_slot_st astSecrets[BF_VAULT_ITEM_MAX];
} bf_vault_mgr_st;

static bf_vault_mgr_st g_stVaultMgr;

static void vault__slot_zero_secret(dm_io bf_vault_secret_slot_st *pstS)
{
  if ((NULL != pstS) && (NULL != pstS->pcSecret))
  {
    dm_crypto_zero(pstS->pcSecret, pstS->uSecretLen + 1u);
    dm_free_tag(pstS->pcSecret);
    pstS->pcSecret = NULL;
    pstS->uSecretLen = 0u;
  }
}

static const char *vault__norm_secret_kind(dm_in const char *pcKind)
{
  if ((NULL == pcKind) || ('\0' == pcKind[0]))
  {
    return "credential";
  }
  if ((0 == strcmp(pcKind, "credential")) || (0 == strcmp(pcKind, "password")) ||
      (0 == strcmp(pcKind, "api_token")) || (0 == strcmp(pcKind, "pem_key")) ||
      (0 == strcmp(pcKind, "ssh_key")) || (0 == strcmp(pcKind, "multiline")))
  {
    return pcKind;
  }
  return "credential";
}

/* ======================== BFVS v2 每账号 AES-256-GCM 密文库（零路径密钥 / 零明文主密钥文件）
 * ======================== */

static size_t vault__build_aad_locked(dm_out char *pcOut, dm_in size_t uCap)
{
  int iN = snprintf(pcOut, uCap, "BFVS2|%s", g_stVaultMgr.acAccountID);
  return ((iN > 0) && ((size_t)iN < uCap)) ? (size_t)iN : 0u;
}

static int vault__derive_store_key_locked(dm_in const uint8 au8Salt[32],
                                          dm_out uint8 au8Key[DM_CRYPTO_AES256_KEY_LEN])
{
  char acInfo[96];
  int iN = 0;
  dm_crypto_hkdf_opt_st stOpt = {0};

  /* BF-836: 废除生产 acDataDir 路径密钥与明文 .vault_master.key；未挂载 DEK 一律拒写 */
  if ((DM_FALSE == g_stVaultMgr.bHasAcctDek) || ('\0' == g_stVaultMgr.acAccountID[0]))
    return BF_SEC_E_VAULT_LOCKED;
  iN = snprintf(acInfo, sizeof(acInfo), "bf-acct-vault-v2|%s", g_stVaultMgr.acAccountID);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acInfo)))
    return DM_INVALID;
  stOpt.pu8Ikm = g_stVaultMgr.au8AcctDek;
  stOpt.uIkmLen = sizeof(g_stVaultMgr.au8AcctDek);
  stOpt.pu8Salt = au8Salt;
  stOpt.uSaltLen = 32u;
  stOpt.pu8Info = (const uint8 *)acInfo;
  stOpt.uInfoLen = (size_t)iN;
  return dm_crypto_hkdf_sha256(&stOpt, au8Key, DM_CRYPTO_AES256_KEY_LEN);
}

static int vault__decode_store_entries_locked(dm_in const uint8 *pu8Plain, dm_in size_t uCipherLen)
{
  size_t uOff = 8u;
  uint32 u32Magic = dm_frame_rd32(pu8Plain);
  uint32 u32Count = dm_frame_rd32(pu8Plain + 4u);
  uint32 u32I = 0u;

  if ((BF_VAULT_INNER_MAGIC != u32Magic) || (u32Count > BF_VAULT_ITEM_MAX))
  {
    return DM_DB_CORRUPT;
  }
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    uint uiRefLen = 0u;
    uint uiSecLen = 0u;
    bf_vault_secret_slot_st *pstS = &g_stVaultMgr.astSecrets[u32I];

    if (uOff + 4u > uCipherLen)
    {
      return DM_DB_CORRUPT;
    }
    uiRefLen = dm_frame_rd16(pu8Plain + uOff);
    uOff += 2u;
    if ((0u == uiRefLen) || (uiRefLen >= BF_VAULT_REF_CAP) || (uOff + uiRefLen + 2u > uCipherLen))
    {
      return DM_DB_CORRUPT;
    }
    memcpy(pstS->acRefID, pu8Plain + uOff, uiRefLen);
    pstS->acRefID[uiRefLen] = '\0';
    uOff += uiRefLen;

    uiSecLen = dm_frame_rd16(pu8Plain + uOff);
    uOff += 2u;
    if ((0u == uiSecLen) || (uiSecLen > BF_SEC_SECRET_LARGE_MAX) || (uOff + uiSecLen > uCipherLen))
    {
      return DM_DB_CORRUPT;
    }
    pstS->pcSecret = (char *)dm_malloc_tag(uiSecLen + 1u, BF_MEM_TAG_CRYPTO);
    if (NULL == pstS->pcSecret)
    {
      return DM_ALLOC;
    }
    memcpy(pstS->pcSecret, pu8Plain + uOff, uiSecLen);
    pstS->pcSecret[uiSecLen] = '\0';
    pstS->uSecretLen = uiSecLen;
    pstS->bUsed = DM_TRUE;
    pstS->bHasLocalSecret = DM_TRUE;
    uOff += uiSecLen;
  }
  return DM_OK;
}

static int vault__load_store_locked(void)
{
  char *pcFile = NULL;
  size_t uFileLen = 0u;
  uint8 au8Key[DM_CRYPTO_AES256_KEY_LEN];
  uint8 *pu8Plain = NULL;
  size_t uCipherLen = 0u;
  dm_crypto_gcm_opt_st stGcm;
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

  char acAad[64];
  size_t uAadLen = vault__build_aad_locked(acAad, sizeof(acAad));
  memset(&stGcm, 0, sizeof(stGcm));
  stGcm.pu8Key = au8Key;
  stGcm.pu8Nonce = (const uint8 *)(pcFile + 36u);
  stGcm.pu8Aad = (const uint8 *)acAad;
  stGcm.uAadLen = uAadLen;
  stGcm.pu8Input = (const uint8 *)(pcFile + BF_VAULT_FILE_HDR_LEN);
  stGcm.uInputLen = uCipherLen;

  iRc = dm_crypto_aes256_gcm_open(&stGcm, (const uint8 *)(pcFile + 36u + DM_CRYPTO_GCM_NONCE_LEN),
                                  pu8Plain);
  dm_crypto_zero(au8Key, sizeof(au8Key));
  dm_free(pcFile);
  if (DM_OK == iRc)
  {
    iRc = vault__decode_store_entries_locked(pu8Plain, uCipherLen);
  }
  if (DM_OK != iRc)
  {
    for (u32I = 0u; u32I < BF_VAULT_ITEM_MAX; u32I++)
    {
      vault__slot_zero_secret(&g_stVaultMgr.astSecrets[u32I]);
    }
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
    if ((DM_TRUE == pstS->bUsed) && (DM_TRUE == pstS->bHasLocalSecret) && (NULL != pstS->pcSecret))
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
    if ((DM_TRUE == pstS->bUsed) && (DM_TRUE == pstS->bHasLocalSecret) && (NULL != pstS->pcSecret))
    {
      size_t uRLen = strlen(pstS->acRefID);
      dm_frame_wr16(pu8Plain + uOff, (uint)uRLen);
      uOff += 2u;
      memcpy(pu8Plain + uOff, pstS->acRefID, uRLen);
      uOff += uRLen;
      dm_frame_wr16(pu8Plain + uOff, (uint)pstS->uSecretLen);
      uOff += 2u;
      memcpy(pu8Plain + uOff, pstS->pcSecret, pstS->uSecretLen);
      uOff += pstS->uSecretLen;
    }
  }

  memset(au8Salt, 0, sizeof(au8Salt));
  memset(au8Nonce, 0, sizeof(au8Nonce));
  memset(au8Key, 0, sizeof(au8Key));
  memset(au8Tag, 0, sizeof(au8Tag));

  iRc = dm_crypto_random(au8Salt, sizeof(au8Salt));
  if (DM_OK == iRc)
    iRc = dm_crypto_random(au8Nonce, sizeof(au8Nonce));
  if (DM_OK == iRc)
    iRc = vault__derive_store_key_locked(au8Salt, au8Key);
  if (DM_OK == iRc)
  {
    pu8Blob = (uint8 *)dm_malloc_tag(BF_VAULT_FILE_HDR_LEN + uPlainLen, BF_MEM_TAG_CRYPTO);
    if (NULL == pu8Blob)
      iRc = DM_ALLOC;
  }
  if (DM_OK == iRc)
  {
    char acAad[64];
    size_t uAadLen = vault__build_aad_locked(acAad, sizeof(acAad));
    memset(&stGcm, 0, sizeof(stGcm));
    stGcm.pu8Key = au8Key;
    stGcm.pu8Nonce = au8Nonce;
    stGcm.pu8Aad = (const uint8 *)acAad;
    stGcm.uAadLen = uAadLen;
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
  dm_free_tag(pu8Blob);
  return iRc;
}

static int vault__store_secret(dm_in const char *pcRefID, dm_in const char *pcSecret,
                               dm_in size_t uSecretLen)
{
  uint32 u32I = 0u;
  int32 i32Slot = -1;
  char *pcCopy = NULL;
  int iRc = DM_OK;

  if (DM_FALSE == g_stVaultMgr.bLockReady)
    return DM_LINK_ERR_STATE;
  if ((NULL == pcRefID) || ('\0' == pcRefID[0]) || (NULL == pcSecret) || (0u == uSecretLen) ||
      (uSecretLen > BF_SEC_SECRET_LARGE_MAX))
  {
    return DM_INVALID;
  }
  pcCopy = (char *)dm_malloc_tag(uSecretLen + 1u, BF_MEM_TAG_CRYPTO);
  if (NULL == pcCopy)
    return DM_ALLOC;
  memcpy(pcCopy, pcSecret, uSecretLen);
  pcCopy[uSecretLen] = '\0';

  dm_mutex_lock(&g_stVaultMgr.stLock);
  if (('\0' != g_stVaultMgr.acStorePath[0]) && (DM_FALSE == g_stVaultMgr.bHasAcctDek))
  {
    dm_mutex_unlock(&g_stVaultMgr.stLock);
    dm_crypto_zero(pcCopy, uSecretLen + 1u);
    dm_free_tag(pcCopy);
    return BF_SEC_E_VAULT_LOCKED;
  }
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
    dm_crypto_zero(pcCopy, uSecretLen + 1u);
    dm_free_tag(pcCopy);
    return DM_BUSY;
  }

  {
    bf_vault_secret_slot_st *pstS = &g_stVaultMgr.astSecrets[i32Slot];
    vault__slot_zero_secret(pstS);
    pstS->bUsed = DM_TRUE;
    pstS->bHasLocalSecret = DM_TRUE;
    bf_str_copy(pstS->acRefID, sizeof(pstS->acRefID), pcRefID);
    pstS->pcSecret = pcCopy;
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
  char acOwnerDev[64];
  char acSecretKind[32];
  char acMetaJson[512];
  int64 i64NowMs;
} vault_meta_job_st;

static int sec__vault_meta_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  vault_meta_job_st *pstJ = (vault_meta_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
    return iRc;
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
                     "INSERT INTO sec_vault_item(ref_id, scope, username, note, owner_device_id, "
                     "secret_kind, meta_json, updated_ms) "
                     "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8) "
                     "ON CONFLICT(ref_id) DO UPDATE SET "
                     "scope=excluded.scope, username=excluded.username, note=excluded.note, "
                     "owner_device_id=excluded.owner_device_id, secret_kind=excluded.secret_kind, "
                     "meta_json=excluded.meta_json, updated_ms=excluded.updated_ms;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acRefID, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->acScope, -1);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->acUsername, -1);
      (void)dm_db_bind_text(pstStmt, 4, pstJ->acNote, -1);
      (void)dm_db_bind_text(pstStmt, 5, pstJ->acOwnerDev, -1);
      (void)dm_db_bind_text(pstStmt, 6, pstJ->acSecretKind, -1);
      (void)dm_db_bind_text(pstStmt, 7, pstJ->acMetaJson, -1);
      (void)dm_db_bind_int64(pstStmt, 8, pstJ->i64NowMs);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  if (DM_OK == iRc)
    iRc = dm_db_commit(pstDb);
  else
    dm_db_rollback(pstDb);
  return iRc;
}

static void vault__upsert_meta_locked(dm_in const bf_sec_vault_meta_st *pstM,
                                      dm_in bool_t bAllocIfMissing, dm_in bool_t bCheckLww)
{
  uint32 u32I = 0u;
  int32 i32Slot = -1;

  if ((NULL == pstM) || ('\0' == pstM->acRefID[0]))
    return;
  for (u32I = 0u; u32I < BF_VAULT_ITEM_MAX; u32I++)
  {
    bf_vault_secret_slot_st *pstS = &g_stVaultMgr.astSecrets[u32I];
    if ((DM_TRUE == pstS->bUsed) && (0 == strcmp(pstS->acRefID, pstM->acRefID)))
    {
      if ((DM_TRUE == bCheckLww) && (pstS->i64UpdatedMs > pstM->i64UpdatedMs))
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
      bf_str_copy(pstS->acRefID, sizeof(pstS->acRefID), pstM->acRefID);
    }
    bf_str_copy(pstS->acScope, sizeof(pstS->acScope), pstM->acScope);
    bf_str_copy(pstS->acUsername, sizeof(pstS->acUsername), pstM->acUsername);
    bf_str_copy(pstS->acNote, sizeof(pstS->acNote), pstM->acNote);
    bf_str_copy(pstS->acOwnerDeviceID, sizeof(pstS->acOwnerDeviceID),
                ('\0' != pstM->acOwnerDeviceID[0]) ? pstM->acOwnerDeviceID
                                                   : sec__local_device_id());
    bf_str_copy(pstS->acSecretKind, sizeof(pstS->acSecretKind),
                vault__norm_secret_kind(pstM->acSecretKind));
    bf_str_copy(pstS->acMetaJson, sizeof(pstS->acMetaJson),
                ('\0' != pstM->acMetaJson[0]) ? pstM->acMetaJson : "{}");
    pstS->i64UpdatedMs = pstM->i64UpdatedMs;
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
      vault__slot_zero_secret(pstS);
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

static void vault__submit_meta_upsert(dm_in const bf_sec_vault_meta_st *pstMeta)
{
  bf_sec_vault_meta_st stM = *pstMeta;
  vault_meta_job_st *pstJ = NULL;

  stM.i64UpdatedMs = bf_now_utc_ms();
  if ('\0' == stM.acOwnerDeviceID[0])
    bf_str_copy(stM.acOwnerDeviceID, sizeof(stM.acOwnerDeviceID), sec__local_device_id());
  bf_str_copy(stM.acSecretKind, sizeof(stM.acSecretKind),
              vault__norm_secret_kind(stM.acSecretKind));
  if ('\0' == stM.acMetaJson[0])
    bf_str_copy(stM.acMetaJson, sizeof(stM.acMetaJson), "{}");

  if (DM_TRUE == g_stVaultMgr.bLockReady)
  {
    dm_mutex_lock(&g_stVaultMgr.stLock);
    vault__upsert_meta_locked(&stM, DM_FALSE, DM_FALSE);
    dm_mutex_unlock(&g_stVaultMgr.stLock);
  }

  pstJ = (vault_meta_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return;
  pstJ->bDelete = DM_FALSE;
  bf_str_copy(pstJ->acRefID, sizeof(pstJ->acRefID), stM.acRefID);
  bf_str_copy(pstJ->acScope, sizeof(pstJ->acScope), stM.acScope);
  bf_str_copy(pstJ->acUsername, sizeof(pstJ->acUsername), stM.acUsername);
  bf_str_copy(pstJ->acNote, sizeof(pstJ->acNote), stM.acNote);
  bf_str_copy(pstJ->acOwnerDev, sizeof(pstJ->acOwnerDev), stM.acOwnerDeviceID);
  bf_str_copy(pstJ->acSecretKind, sizeof(pstJ->acSecretKind), stM.acSecretKind);
  bf_str_copy(pstJ->acMetaJson, sizeof(pstJ->acMetaJson), stM.acMetaJson);
  pstJ->i64NowMs = stM.i64UpdatedMs;

  if (DM_OK != dm_db_submit(sec__vault_meta_db_job, sec__vault_meta_db_done, pstJ))
    dm_free_tag(pstJ);
}

void sec__vault_sync_meta_upsert_mem(dm_in const char *pcRefID, dm_in const char *pcScope,
                                     dm_in const char *pcUsername, dm_in const char *pcNote,
                                     dm_in const char *pcOwnerDev, dm_in const char *pcSecretKind,
                                     dm_in const char *pcMetaJson, dm_in int64 i64UpdatedMs)
{
  bf_sec_vault_meta_st stM;

  if (DM_FALSE == g_stVaultMgr.bLockReady)
    return;
  memset(&stM, 0, sizeof(stM));
  bf_str_copy(stM.acRefID, sizeof(stM.acRefID), pcRefID);
  bf_str_copy(stM.acScope, sizeof(stM.acScope), pcScope);
  bf_str_copy(stM.acUsername, sizeof(stM.acUsername), pcUsername);
  bf_str_copy(stM.acNote, sizeof(stM.acNote), pcNote);
  bf_str_copy(stM.acOwnerDeviceID, sizeof(stM.acOwnerDeviceID), pcOwnerDev);
  bf_str_copy(stM.acSecretKind, sizeof(stM.acSecretKind), pcSecretKind);
  bf_str_copy(stM.acMetaJson, sizeof(stM.acMetaJson), pcMetaJson);
  stM.i64UpdatedMs = i64UpdatedMs;

  dm_mutex_lock(&g_stVaultMgr.stLock);
  vault__upsert_meta_locked(&stM, DM_TRUE, DM_TRUE);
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

const char *sec__vault_data_dir(void)
{
  return g_stVaultMgr.acDataDir;
}

/* ======================== 生命周期 ======================== */

static void vault__load_meta_db_locked(void)
{
  dm_stmt_st *pstStmt = NULL;

  if (NULL == dm_db_init_handle())
    return;
  if (DM_OK != dm_db_prep(dm_db_init_handle(),
                          "SELECT ref_id, scope, username, note, owner_device_id, secret_kind, "
                          "meta_json, updated_ms FROM sec_vault_item;",
                          &pstStmt))
    return;
  while (DM_DB_ROW == dm_db_step(pstStmt))
  {
    bf_sec_vault_meta_st stM;
    memset(&stM, 0, sizeof(stM));
    bf_str_copy(stM.acRefID, sizeof(stM.acRefID), dm_db_col_text(pstStmt, 0));
    bf_str_copy(stM.acScope, sizeof(stM.acScope), dm_db_col_text(pstStmt, 1));
    bf_str_copy(stM.acUsername, sizeof(stM.acUsername), dm_db_col_text(pstStmt, 2));
    bf_str_copy(stM.acNote, sizeof(stM.acNote), dm_db_col_text(pstStmt, 3));
    bf_str_copy(stM.acOwnerDeviceID, sizeof(stM.acOwnerDeviceID), dm_db_col_text(pstStmt, 4));
    bf_str_copy(stM.acSecretKind, sizeof(stM.acSecretKind), dm_db_col_text(pstStmt, 5));
    bf_str_copy(stM.acMetaJson, sizeof(stM.acMetaJson), dm_db_col_text(pstStmt, 6));
    stM.i64UpdatedMs = dm_db_col_int64(pstStmt, 7);
    vault__upsert_meta_locked(&stM, DM_TRUE, DM_FALSE);
  }
  dm_db_finalize(pstStmt);
}

static void vault__clear_mem_locked(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_VAULT_ITEM_MAX; u32I++)
    vault__slot_zero_secret(&g_stVaultMgr.astSecrets[u32I]);
  dm_crypto_zero(g_stVaultMgr.astTickets, sizeof(g_stVaultMgr.astTickets));
  dm_crypto_zero(g_stVaultMgr.astSecrets, sizeof(g_stVaultMgr.astSecrets));
  dm_crypto_zero(g_stVaultMgr.au8AcctDek, sizeof(g_stVaultMgr.au8AcctDek));
  g_stVaultMgr.bHasAcctDek = DM_FALSE;
  g_stVaultMgr.acAccountID[0] = '\0';
}

int gate_vault_mount_account(dm_in const char *pcAccountID, dm_in const char *pcAcctDir,
                             dm_in const uint8 au8AcctDek[DM_CRYPTO_AES256_KEY_LEN])
{
  int iRc = DM_OK;
  if ((DM_FALSE == g_stVaultMgr.bLockReady) || (NULL == pcAccountID) || ('\0' == pcAccountID[0]) ||
      (NULL == pcAcctDir) || ('\0' == pcAcctDir[0]) || (NULL == au8AcctDek))
    return DM_INVALID;

  dm_mutex_lock(&g_stVaultMgr.stLock);
  vault__clear_mem_locked();
  bf_str_copy(g_stVaultMgr.acAccountID, sizeof(g_stVaultMgr.acAccountID), pcAccountID);
  bf_str_copy(g_stVaultMgr.acDataDir, sizeof(g_stVaultMgr.acDataDir), pcAcctDir);
  (void)snprintf(g_stVaultMgr.acStorePath, sizeof(g_stVaultMgr.acStorePath), "%s/vault.bfvs",
                 g_stVaultMgr.acDataDir);
  memcpy(g_stVaultMgr.au8AcctDek, au8AcctDek, DM_CRYPTO_AES256_KEY_LEN);
  g_stVaultMgr.bHasAcctDek = DM_TRUE;
  iRc = vault__load_store_locked();
  if (DM_OK == iRc)
    vault__load_meta_db_locked();
  else
    vault__clear_mem_locked();
  dm_mutex_unlock(&g_stVaultMgr.stLock);
  return iRc;
}

int sec__vault_init(dm_in const char *pcDataDir, dm_in bool_t bIsolated)
{
  char acAcctID[40] = {0};
  uint8 au8Dek[DM_CRYPTO_AES256_KEY_LEN] = {0};
  int iRc = DM_OK;

  memset(&g_stVaultMgr, 0, sizeof(g_stVaultMgr));
  if (DM_OK != dm_mutex_init(&g_stVaultMgr.stLock))
    return DM_IO;
  g_stVaultMgr.bLockReady = DM_TRUE;
  g_stVaultMgr.eBackend =
      (DM_TRUE == bIsolated) ? BF_SEC_VAULT_BACKEND_ISOLATED : BF_SEC_VAULT_BACKEND_HOST;
  if ((NULL != pcDataDir) && ('\0' != pcDataDir[0]))
  {
    bf_str_copy(g_stVaultMgr.acDataDir, sizeof(g_stVaultMgr.acDataDir), pcDataDir);
    (void)snprintf(g_stVaultMgr.acStorePath, sizeof(g_stVaultMgr.acStorePath), "%s/vault.bfvs",
                   g_stVaultMgr.acDataDir);
  }
  if ((DM_OK == gate_acct_vault_get_active_dek(acAcctID, sizeof(acAcctID), au8Dek)) &&
      ('\0' != g_stVaultMgr.acDataDir[0]))
    iRc = gate_vault_mount_account(acAcctID, g_stVaultMgr.acDataDir, au8Dek);
  else
  {
    dm_mutex_lock(&g_stVaultMgr.stLock);
    vault__load_meta_db_locked();
    dm_mutex_unlock(&g_stVaultMgr.stLock);
  }
  dm_crypto_zero(au8Dek, sizeof(au8Dek));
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

void gate_vault_unmount_account(void)
{
  if (DM_FALSE == g_stVaultMgr.bLockReady)
    return;
  dm_mutex_lock(&g_stVaultMgr.stLock);
  vault__clear_mem_locked();
  dm_mutex_unlock(&g_stVaultMgr.stLock);
}

uint32 gate_vault_tickets_purge_all(void)
{
  uint32 u32I = 0u, u32Purged = 0u;
  if (DM_FALSE == g_stVaultMgr.bLockReady)
    return 0u;
  dm_mutex_lock(&g_stVaultMgr.stLock);
  for (u32I = 0u; u32I < BF_VAULT_TICKET_MAX; u32I++)
  {
    if ((DM_TRUE == g_stVaultMgr.astTickets[u32I].bUsed) &&
        (DM_FALSE == g_stVaultMgr.astTickets[u32I].bConsumed))
      u32Purged++;
  }
  dm_crypto_zero(g_stVaultMgr.astTickets, sizeof(g_stVaultMgr.astTickets));
  dm_mutex_unlock(&g_stVaultMgr.stLock);
  return u32Purged;
}

void sec__vault_fini(void)
{
  if (DM_TRUE == g_stVaultMgr.bLockReady)
  {
    dm_mutex_lock(&g_stVaultMgr.stLock);
    vault__clear_mem_locked();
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
    return DM_INVALID;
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
    return DM_LINK_ERR_STATE;
  if (NULL == pstOut)
    return DM_INVALID;
  if (i64NowMs <= 0)
    i64NowMs = bf_now_utc_ms();
  memset(pstOut, 0, sizeof(*pstOut));

  dm_mutex_lock(&g_stVaultMgr.stLock);
  for (u32I = 0u; u32I < BF_VAULT_TICKET_MAX; u32I++)
  {
    bf_vault_ticket_slot_st *pstT = &g_stVaultMgr.astTickets[u32I];
    if ((DM_FALSE == pstT->bUsed) || (DM_TRUE == pstT->bConsumed) || (i64NowMs > pstT->i64ExpireMs))
    {
      if ((DM_TRUE == pstT->bUsed) && (i64NowMs > pstT->i64ExpireMs))
        dm_crypto_zero(pstT->au8Priv, sizeof(pstT->au8Priv));
      if (i32Slot < 0)
        i32Slot = (int32)u32I;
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
      iRc = dm_crypto_x25519_keygen(pstT->au8Priv, pstT->au8Pub);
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
      (NULL == pcSecretJson) || (0u == uSecretLen) || (uSecretLen > BF_SEC_SECRET_LARGE_MAX) ||
      (NULL == pcEnvJsonOut) || (0u == uEnvCap))
    return DM_INVALID;
  if (DM_FALSE == sec__hex_to_bytes(pcTargetPubHex, au8TargetPub, sizeof(au8TargetPub)))
    return DM_INVALID;

  memset(au8EphPriv, 0, sizeof(au8EphPriv));
  memset(au8EphPub, 0, sizeof(au8EphPub));
  memset(au8Shared, 0, sizeof(au8Shared));
  memset(au8Derived, 0, sizeof(au8Derived));
  memset(au8Tag, 0, sizeof(au8Tag));

  iRc = dm_crypto_x25519_keygen(au8EphPriv, au8EphPub);
  if (DM_OK == iRc)
    iRc = dm_crypto_x25519_shared(au8EphPriv, au8TargetPub, au8Shared);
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
      iRc = DM_ALLOC;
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
    pstRoot = (NULL != pstDoc) ? dm_json_mut_obj(pstDoc) : NULL;
    if ((NULL == pstDoc) || (NULL == pstRoot))
      iRc = DM_ALLOC;
    else
    {
      dm_json_mut_set_root(pstDoc, pstRoot);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "ticket_id", pcTicketID);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "eph_pub_hex", acEphPubHex);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "cipher_hex", pcCipherHex);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "tag_hex", acTagHex);
      pcOut = dm_json_write(pstDoc, &uOutLen);
      if (NULL == pcOut)
        iRc = DM_ALLOC;
      else if (uOutLen + 1u > uEnvCap)
        iRc = DM_OVERFLOW;
      else
        memcpy(pcEnvJsonOut, pcOut, uOutLen + 1u);
    }
  }

  dm_crypto_zero(au8EphPriv, sizeof(au8EphPriv));
  dm_crypto_zero(au8Shared, sizeof(au8Shared));
  dm_crypto_zero(au8Derived, sizeof(au8Derived));
  if (NULL != pcOut)
    dm_json_free(pcOut);
  if (NULL != pstDoc)
    dm_json_mut_free(pstDoc);
  dm_free_tag(pcCipherHex);
  dm_free_tag(pu8Cipher);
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
      continue;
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

static int vault__open_envelope_raw(dm_in uint8 u8FrameFlag, dm_io uint8 *pu8Payload,
                                    dm_in size_t uPayloadLen, dm_in int64 i64NowMs,
                                    dm_out uint8 **ppu8PlainOut, dm_out size_t *puPlainLenOut,
                                    dm_out char *pcScopeOut, dm_in size_t uScopeCap)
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
  if ((NULL != pcScopeOut) && (uScopeCap > 0u))
    pcScopeOut[0] = '\0';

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

  iRc = vault__consume_ticket(pcTicketID, i64NowMs, au8Priv, pcScopeOut, uScopeCap);
  if (DM_OK == iRc)
  {
    size_t uHexLen = strlen(pcCipherHex);
    if ((0u == uHexLen) || (0u != (uHexLen % 2u)) || ((uHexLen / 2u) > BF_SEC_SECRET_LARGE_MAX))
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

  dm_crypto_zero(au8Shared, sizeof(au8Shared));
  dm_crypto_zero(au8Derived, sizeof(au8Derived));
  dm_free_tag(pu8Cipher);
  dm_json_doc_free(pstEnvDoc);
  if (DM_OK != iRc)
  {
    if (NULL != pu8Plain)
    {
      dm_crypto_zero(pu8Plain, uCipherLen + 1u);
      dm_free_tag(pu8Plain);
    }
    return iRc;
  }
  pu8Plain[uCipherLen] = '\0';
  *ppu8PlainOut = pu8Plain;
  *puPlainLenOut = uCipherLen;
  return DM_OK;
}

static int vault__prepare_meta_only_update(dm_in const dm_json_val_t *pstR,
                                           dm_in const char *pcReqRef,
                                           dm_in const char *pcDefaultScope,
                                           dm_out bf_sec_vault_meta_st *pstMetaOut)
{
  const char *pcReqScope = dm_json_str(pstR, "/scope", NULL);
  const char *pcReqKind = dm_json_str(pstR, "/secret_kind", NULL);
  const char *pcReqMeta = dm_json_str(pstR, "/meta_json", NULL);
  uint32 u32I = 0u;
  int iRc = DM_NOT_FOUND;

  if (DM_FALSE == g_stVaultMgr.bLockReady)
    return DM_LINK_ERR_STATE;
  memset(pstMetaOut, 0, sizeof(*pstMetaOut));

  dm_mutex_lock(&g_stVaultMgr.stLock);
  if (('\0' != g_stVaultMgr.acStorePath[0]) && (DM_FALSE == g_stVaultMgr.bHasAcctDek))
  {
    dm_mutex_unlock(&g_stVaultMgr.stLock);
    return BF_SEC_E_VAULT_LOCKED;
  }
  for (u32I = 0u; u32I < BF_VAULT_ITEM_MAX; u32I++)
  {
    const bf_vault_secret_slot_st *pstS = &g_stVaultMgr.astSecrets[u32I];
    const char *pcScopeEff = NULL;
    if ((DM_FALSE == pstS->bUsed) || (0 != strcmp(pstS->acRefID, pcReqRef)))
      continue;
    if ((DM_FALSE == pstS->bHasLocalSecret) || (NULL == pstS->pcSecret) || (0u == pstS->uSecretLen))
      break;
    pcScopeEff = ((NULL != pcReqScope) && ('\0' != pcReqScope[0]))
                     ? pcReqScope
                     : (((NULL != pcDefaultScope) && ('\0' != pcDefaultScope[0])) ? pcDefaultScope
                                                                                  : pstS->acScope);
    bf_str_copy(pstMetaOut->acRefID, sizeof(pstMetaOut->acRefID), pcReqRef);
    bf_str_copy(pstMetaOut->acScope, sizeof(pstMetaOut->acScope), pcScopeEff);
    bf_str_copy(pstMetaOut->acUsername, sizeof(pstMetaOut->acUsername),
                dm_json_str(pstR, "/username", ""));
    bf_str_copy(pstMetaOut->acNote, sizeof(pstMetaOut->acNote), dm_json_str(pstR, "/note", ""));
    bf_str_copy(pstMetaOut->acSecretKind, sizeof(pstMetaOut->acSecretKind),
                ((NULL != pcReqKind) && ('\0' != pcReqKind[0])) ? pcReqKind : pstS->acSecretKind);
    /* BF-660 R-3: ignore client-supplied /owner_device_id; bind strictly to stored/local owner */
    bf_str_copy(pstMetaOut->acOwnerDeviceID, sizeof(pstMetaOut->acOwnerDeviceID),
                ('\0' != pstS->acOwnerDeviceID[0]) ? pstS->acOwnerDeviceID
                                                   : sec__local_device_id());
    bf_str_copy(pstMetaOut->acMetaJson, sizeof(pstMetaOut->acMetaJson),
                ((NULL != pcReqMeta) && ('\0' != pcReqMeta[0])) ? pcReqMeta : pstS->acMetaJson);
    iRc = DM_OK;
    break;
  }
  dm_mutex_unlock(&g_stVaultMgr.stLock);
  return iRc;
}

static int vault__parse_and_store_secret(dm_in const uint8 *pu8Plain, dm_in size_t uPlainLen,
                                         dm_in const char *pcDefaultScope, dm_out char *pcRefIDOut,
                                         dm_in size_t uRefCap)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  const char *pcSecret = NULL;
  const char *pcReqRef = NULL;
  bf_sec_vault_meta_st stM;
  int iJsonErr = DM_OK;
  int iRc = DM_OK;

  pstDoc = dm_json_read_sensitive((const char *)pu8Plain, uPlainLen, 0u, &iJsonErr);
  if (NULL == pstDoc)
    return (DM_OK != iJsonErr) ? iJsonErr : DM_JSON_SYNTAX;
  pstR = dm_json_doc_root(pstDoc);
  pcReqRef = dm_json_str(pstR, "/ref_id", NULL);
  pcSecret = dm_json_str(pstR, "/secret", NULL);
  if (NULL == pcSecret)
    pcSecret = dm_json_str(pstR, "/password", NULL);
  if ((NULL == pcSecret) || ('\0' == pcSecret[0]))
  {
    if ((NULL == pcReqRef) || ('\0' == pcReqRef[0]))
    {
      dm_json_doc_free(pstDoc);
      return DM_INVALID;
    }
    iRc = vault__prepare_meta_only_update(pstR, pcReqRef, pcDefaultScope, &stM);
    if (DM_OK == iRc)
    {
      vault__submit_meta_upsert(&stM);
      if ((NULL != pcRefIDOut) && (uRefCap > 0u))
        bf_str_copy(pcRefIDOut, uRefCap, stM.acRefID);
    }
    dm_json_doc_free(pstDoc);
    return iRc;
  }

  memset(&stM, 0, sizeof(stM));
  if ((NULL != pcReqRef) && ('\0' != pcReqRef[0]))
    bf_str_copy(stM.acRefID, sizeof(stM.acRefID), pcReqRef);
  else
    vault__gen_ref_id(stM.acRefID, sizeof(stM.acRefID));
  bf_str_copy(stM.acScope, sizeof(stM.acScope),
              dm_json_str(pstR, "/scope", (NULL != pcDefaultScope) ? pcDefaultScope : ""));
  bf_str_copy(stM.acUsername, sizeof(stM.acUsername), dm_json_str(pstR, "/username", ""));
  bf_str_copy(stM.acNote, sizeof(stM.acNote), dm_json_str(pstR, "/note", ""));
  bf_str_copy(stM.acOwnerDeviceID, sizeof(stM.acOwnerDeviceID), sec__local_device_id());
  bf_str_copy(stM.acSecretKind, sizeof(stM.acSecretKind),
              dm_json_str(pstR, "/secret_kind",
                          (NULL != strchr(pcSecret, '\n')) ? "multiline" : "credential"));
  bf_str_copy(stM.acMetaJson, sizeof(stM.acMetaJson), dm_json_str(pstR, "/meta_json", "{}"));

  iRc = vault__store_secret(stM.acRefID, pcSecret, strlen(pcSecret));
  if (DM_OK == iRc)
  {
    vault__submit_meta_upsert(&stM);
    if ((NULL != pcRefIDOut) && (uRefCap > 0u))
      bf_str_copy(pcRefIDOut, uRefCap, stM.acRefID);
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

int gate_vault_submit_frame(dm_in uint8 u8FrameFlag, dm_io uint8 *pu8Payload,
                            dm_in size_t uPayloadLen, dm_in int64 i64NowMs, dm_out char *pcRefIDOut,
                            dm_in size_t uRefCap)
{
  uint8 *pu8Plain = NULL;
  size_t uPlainLen = 0u;
  char acScope[BF_VAULT_META_CAP];
  int iRc = vault__open_envelope_raw(u8FrameFlag, pu8Payload, uPayloadLen, i64NowMs, &pu8Plain,
                                     &uPlainLen, acScope, sizeof(acScope));
  if (DM_OK != iRc)
    return iRc;
  iRc = vault__parse_and_store_secret(pu8Plain, uPlainLen, acScope, pcRefIDOut, uRefCap);
  dm_crypto_zero(pu8Plain, uPlainLen + 1u);
  dm_free_tag(pu8Plain);
  return iRc;
}

int gate_vault_open_ephemeral_ticket(dm_in uint8 u8FrameFlag, dm_io uint8 *pu8EnvPayload,
                                     dm_in size_t uPayloadLen, dm_in int64 i64NowMs,
                                     dm_out char *pcSecretOut, dm_in size_t uSecretCap,
                                     dm_out size_t *puSecretLenOut)
{
  uint8 *pu8Plain = NULL;
  size_t uPlainLen = 0u;
  char acScope[BF_VAULT_META_CAP];
  int iRc = DM_OK;

  if ((NULL == pcSecretOut) || (0u == uSecretCap))
    return DM_INVALID;
  if (NULL != puSecretLenOut)
    *puSecretLenOut = 0u;
  iRc = vault__open_envelope_raw(u8FrameFlag, pu8EnvPayload, uPayloadLen, i64NowMs, &pu8Plain,
                                 &uPlainLen, acScope, sizeof(acScope));
  if (DM_OK != iRc)
    return iRc;
  /* BF-660 Path-2: 解封进内存缓冲后不落盘到本机钥匙串/SQLite，由调用方 <=100ms 注入并擦零 */
  if (uPlainLen + 1u > uSecretCap)
    iRc = DM_OVERFLOW;
  else
  {
    memcpy(pcSecretOut, pu8Plain, uPlainLen + 1u);
    if (NULL != puSecretLenOut)
      *puSecretLenOut = uPlainLen;
  }
  dm_crypto_zero(pu8Plain, uPlainLen + 1u);
  dm_free_tag(pu8Plain);
  return iRc;
}

int gate_vault_upsert_frame(dm_in uint8 u8FrameFlag, dm_io uint8 *pu8Payload,
                            dm_in size_t uPayloadLen, dm_out char *pcRefIDOut, dm_in size_t uRefCap)
{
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

  iRc = vault__parse_and_store_secret(pu8Payload, uPayloadLen, "", pcRefIDOut, uRefCap);
  dm_crypto_zero(pu8Payload, uPayloadLen);
  return iRc;
}

static int vault__fetch_for_fill_impl(dm_in const char *pcRefID, dm_in const char *pcOriginOpt,
                                      dm_out char *pcSecret, dm_in size_t uCap,
                                      dm_out size_t *puLen)
{
  uint32 u32I = 0u;
  int iRc = DM_NOT_FOUND;

  if ((NULL == pcRefID) || ('\0' == pcRefID[0]) || (NULL == pcSecret) || (0u == uCap))
    return DM_INVALID;
  if (NULL != puLen)
    *puLen = 0u;
  if (DM_FALSE == g_stVaultMgr.bLockReady)
    return DM_LINK_ERR_STATE;

  dm_mutex_lock(&g_stVaultMgr.stLock);
  if (('\0' != g_stVaultMgr.acStorePath[0]) && (DM_FALSE == g_stVaultMgr.bHasAcctDek))
  {
    dm_mutex_unlock(&g_stVaultMgr.stLock);
    return BF_SEC_E_VAULT_LOCKED;
  }
  for (u32I = 0u; u32I < BF_VAULT_ITEM_MAX; u32I++)
  {
    const bf_vault_secret_slot_st *pstS = &g_stVaultMgr.astSecrets[u32I];
    if ((DM_FALSE == pstS->bUsed) || (0 != strcmp(pstS->acRefID, pcRefID)))
      continue;
    if ((NULL != pcOriginOpt) &&
        (DM_FALSE == gate_vault_scope_matches_origin(pstS->acScope, pcOriginOpt)))
    {
      iRc = DM_PERM;
      break;
    }
    if ((DM_FALSE == pstS->bHasLocalSecret) || (NULL == pstS->pcSecret) || (0u == pstS->uSecretLen))
      break;
    if (pstS->uSecretLen + 1u > uCap)
      iRc = DM_OVERFLOW;
    else
    {
      memcpy(pcSecret, pstS->pcSecret, pstS->uSecretLen + 1u);
      if (NULL != puLen)
        *puLen = pstS->uSecretLen;
      iRc = DM_OK;
    }
    break;
  }
  dm_mutex_unlock(&g_stVaultMgr.stLock);
  return iRc;
}

int gate_vault_fetch_for_fill(dm_in const char *pcRefID, dm_out char *pcSecret, dm_in size_t uCap,
                              dm_out size_t *puLen)
{
  return vault__fetch_for_fill_impl(pcRefID, NULL, pcSecret, uCap, puLen);
}

int gate_vault_fetch_for_origin(dm_in const char *pcRefID, dm_in const char *pcOrigin,
                                dm_out char *pcSecret, dm_in size_t uCap, dm_out size_t *puLen)
{
  if ((NULL == pcOrigin) || ('\0' == pcOrigin[0]))
    return DM_INVALID;
  return vault__fetch_for_fill_impl(pcRefID, pcOrigin, pcSecret, uCap, puLen);
}

static void vault__copy_meta_locked(dm_in const bf_vault_secret_slot_st *pstS,
                                    dm_out bf_sec_vault_meta_st *pstM)
{
  memset(pstM, 0, sizeof(*pstM));
  bf_str_copy(pstM->acRefID, sizeof(pstM->acRefID), pstS->acRefID);
  bf_str_copy(pstM->acScope, sizeof(pstM->acScope), pstS->acScope);
  bf_str_copy(pstM->acUsername, sizeof(pstM->acUsername), pstS->acUsername);
  bf_str_copy(pstM->acNote, sizeof(pstM->acNote), pstS->acNote);
  bf_str_copy(pstM->acOwnerDeviceID, sizeof(pstM->acOwnerDeviceID), pstS->acOwnerDeviceID);
  bf_str_copy(pstM->acSecretKind, sizeof(pstM->acSecretKind), pstS->acSecretKind);
  bf_str_copy(pstM->acMetaJson, sizeof(pstM->acMetaJson), pstS->acMetaJson);
  pstM->bHasLocalSecret = pstS->bHasLocalSecret;
  pstM->i64UpdatedMs = pstS->i64UpdatedMs;
}

int gate_vault_fetch_meta(dm_in const char *pcRefID, dm_out bf_sec_vault_meta_st *pstOut)
{
  uint32 u32I = 0u;
  int iRc = DM_NOT_FOUND;
  if ((NULL == pcRefID) || ('\0' == pcRefID[0]) || (NULL == pstOut))
    return DM_INVALID;
  memset(pstOut, 0, sizeof(*pstOut));
  if (DM_FALSE == g_stVaultMgr.bLockReady)
    return DM_LINK_ERR_STATE;
  dm_mutex_lock(&g_stVaultMgr.stLock);
  if (('\0' != g_stVaultMgr.acStorePath[0]) && (DM_FALSE == g_stVaultMgr.bHasAcctDek))
  {
    dm_mutex_unlock(&g_stVaultMgr.stLock);
    return BF_SEC_E_VAULT_LOCKED;
  }
  for (u32I = 0u; u32I < BF_VAULT_ITEM_MAX; u32I++)
  {
    if ((DM_TRUE == g_stVaultMgr.astSecrets[u32I].bUsed) &&
        (0 == strcmp(g_stVaultMgr.astSecrets[u32I].acRefID, pcRefID)))
    {
      vault__copy_meta_locked(&g_stVaultMgr.astSecrets[u32I], pstOut);
      iRc = DM_OK;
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
    return DM_LINK_ERR_STATE;
  if ((NULL == pcRefID) || ('\0' == pcRefID[0]))
    return DM_INVALID;
  dm_mutex_lock(&g_stVaultMgr.stLock);
  bFound = vault__delete_slot_locked(pcRefID);
  dm_mutex_unlock(&g_stVaultMgr.stLock);
  pstJ = (vault_meta_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL != pstJ)
  {
    pstJ->bDelete = DM_TRUE;
    bf_str_copy(pstJ->acRefID, sizeof(pstJ->acRefID), pcRefID);
    if (DM_OK != dm_db_submit(sec__vault_meta_db_job, sec__vault_meta_db_done, pstJ))
      dm_free_tag(pstJ);
  }
  return (DM_TRUE == bFound) ? DM_OK : DM_NOT_FOUND;
}

int gate_vault_list_meta(dm_in const char *pcScopeOpt, dm_out bf_sec_vault_meta_st *pastOut,
                         dm_in uint32 u32Cap, dm_out uint32 *pu32CountOut)
{
  uint32 u32I = 0u, u32Cnt = 0u;
  if (NULL != pu32CountOut)
    *pu32CountOut = 0u;
  if ((NULL == pastOut) || (0u == u32Cap) || (NULL == pu32CountOut))
    return DM_INVALID;
  if (DM_FALSE == g_stVaultMgr.bLockReady)
    return DM_OK;
  dm_mutex_lock(&g_stVaultMgr.stLock);
  for (u32I = 0u; (u32I < BF_VAULT_ITEM_MAX) && (u32Cnt < u32Cap); u32I++)
  {
    const bf_vault_secret_slot_st *pstS = &g_stVaultMgr.astSecrets[u32I];
    if (DM_FALSE == pstS->bUsed)
      continue;
    if ((NULL != pcScopeOpt) && ('\0' != pcScopeOpt[0]) && (0 != strcmp(pstS->acScope, pcScopeOpt)))
      continue;
    vault__copy_meta_locked(pstS, &pastOut[u32Cnt++]);
  }
  dm_mutex_unlock(&g_stVaultMgr.stLock);
  *pu32CountOut = u32Cnt;
  return DM_OK;
}
