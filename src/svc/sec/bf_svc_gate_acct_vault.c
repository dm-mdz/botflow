/* BF-836 BFVA v2 零明文两级信封多账号密钥环（<=16 账号、单活 DEK、密码学擦除 + fsync 覆写） */

#define DM_LOG_MOD "svc.vault.acct"

#include "bf_mem_tags.h"
#include "bf_svc_sec_priv.h"

#include <dm.h>
#include <dm/codec.h>
#include <dm/crypto.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

#define BF_ACCT_VAULT_MAX 16u
#define BF_ACCT_VAULT_MAGIC "BFVA"
#define BF_ACCT_VAULT_VER 2u
#define BF_ACCT_VAULT_HDR_LEN 96u
#define BF_ACCT_ID_REC_LEN 36u
#define BF_ACCT_REC_FIXED_LEN 148u
#define BF_ACCT_CRED_MAX_LEN 1024u
#define BF_ACCT_REFRESH_MAX 512u
#define BF_ACCT_KEK_CHECK_AAD "BFVA-KEK-CHECK-V2"
#define BF_ACCT_KEK_MODE_PBKDF2 2u
#define BF_ACCT_REC_ACTIVE 0u
#define BF_ACCT_REC_DELETING 1u

#define ACCT_CP(bEnc, pW, pM, uN)                                                                  \
  memcpy((DM_TRUE == (bEnc)) ? (void *)(pW) : (void *)(pM),                                        \
         (DM_TRUE == (bEnc)) ? (const void *)(pM) : (const void *)(pW), (uN))

extern int gate_kdf_derive_root_kek(const char *pcPass, const uint8 au8Salt[32], uint32 u32Iters,
                                    uint8 au8KekOut[32]);
extern int gate_kdf_pbkdf2_sha256(const uint8 *pu8Pass, size_t uPLen, const uint8 *pu8Salt,
                                  size_t uSLen, uint32 u32Iters, uint8 *pu8Out, size_t uOLen);
extern int gate_vault_mount_account(const char *pcAcct, const char *pcDir, const uint8 au8Dek[32]);
extern void gate_vault_unmount_account(void);
extern uint32 gate_vault_tickets_purge_all(void);
extern uint32 gate_vault_grant_revoke_all(const char *pcReason);
extern uint32 gate_token_revoke_all_immediate(void);
extern uint32 gate_todo_cancel_all(const char *pcNote);

typedef int (*gate_acct_vault_keep_fn)(const char *pcAcctID, void *pvUser);

typedef struct bf_acct_keyring_rec
{
  bool_t bUsed;
  uint8 u8State;
  char acAccountID[BF_ACCT_ID_REC_LEN];
  uint8 au8KdfSalt[16], au8DekNonce[12], au8DekCt[32], au8DekTag[16];
  uint8 au8CredNonce[12], au8CredTag[16], au8CredCt[BF_ACCT_CRED_MAX_LEN];
  uint32 u32CredCtLen;
} bf_acct_keyring_rec_st;

typedef struct bf_acct_vault_mgr
{
  bool_t bLockReady, bHasDiskHdr, bHasFileSalt, bUnlocked, bHasActiveDek;
  dm_mutex_t stLock;
  char acAccountsDir[544], acKeyringPath[576], acActiveAcctID[BF_ACCT_ID_REC_LEN];
  uint16 u16KdfMode;
  uint32 u32KdfIters;
  uint8 au8FileSalt[32], au8CheckNonce[12], au8CheckTag[16], au8RootKek[32], au8ActiveDek[32];
  bf_acct_keyring_rec_st astRecs[BF_ACCT_VAULT_MAX];
} bf_acct_vault_mgr_st;

static bf_acct_vault_mgr_st g_stAcctVault;

static int acct__gcm_op(bool_t bSeal, const uint8 *pu8Key, const uint8 *pu8Nonce,
                        const uint8 *pu8Aad, size_t uALen, const uint8 *pu8In, size_t uILen,
                        uint8 *pu8Out, uint8 au8Tag[16])
{
  dm_crypto_gcm_opt_st stG = {.pu8Key = pu8Key,
                              .pu8Nonce = pu8Nonce,
                              .pu8Aad = pu8Aad,
                              .uAadLen = uALen,
                              .pu8Input = pu8In,
                              .uInputLen = uILen};
  return (DM_TRUE == bSeal) ? dm_crypto_aes256_gcm_seal(&stG, pu8Out, au8Tag)
                            : dm_crypto_aes256_gcm_open(&stG, au8Tag, pu8Out);
}

static int acct__aad_gcm(bool_t bSeal, const char *pcPfx, const char *pcAcct, const uint8 *pu8Key,
                         const uint8 *pu8Nonce, const uint8 *pu8In, size_t uILen, uint8 *pu8Out,
                         uint8 au8Tag[16])
{
  uint8 au8Aad[80];
  size_t uP = strlen(pcPfx), uA = strlen(pcAcct);
  if ((uP + uA + 4u) > sizeof(au8Aad))
    return DM_INVALID;
  memcpy(au8Aad, pcPfx, uP);
  memcpy(au8Aad + uP, pcAcct, uA);
  dm_frame_wr32(au8Aad + uP + uA, BF_ACCT_VAULT_VER);
  return acct__gcm_op(bSeal, pu8Key, pu8Nonce, au8Aad, uP + uA + 4u, pu8In, uILen, pu8Out, au8Tag);
}

static int acct__derive_cred_key(const uint8 au8Dek[32], const char *pcAcct, uint8 au8Out[32])
{
  char acInfo[96];
  int iN = snprintf(acInfo, sizeof(acInfo), "bf-acct-cred-v2|%s", pcAcct);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acInfo)))
    return DM_INVALID;
  dm_crypto_hkdf_opt_st stO = {.pu8Ikm = au8Dek,
                               .uIkmLen = 32u,
                               .pu8Salt = g_stAcctVault.au8FileSalt,
                               .uSaltLen = 32u,
                               .pu8Info = (const uint8 *)acInfo,
                               .uInfoLen = (size_t)iN};
  return dm_crypto_hkdf_sha256(&stO, au8Out, 32u);
}

static int acct__ensure_file_salt_locked(void)
{
  int iRc = DM_OK;
  if (DM_FALSE == g_stAcctVault.bHasFileSalt)
  {
    iRc = dm_crypto_random(g_stAcctVault.au8FileSalt, 32u);
    if (DM_OK == iRc)
      g_stAcctVault.bHasFileSalt = DM_TRUE;
  }
  return iRc;
}

static void acct__resolve_dir(const char *pcAcct, const char *pcOpt, char *pcOut, size_t uCap)
{
  if ((NULL != pcOpt) && ('\0' != pcOpt[0]))
    bf_str_copy(pcOut, uCap, pcOpt);
  else
    (void)snprintf(pcOut, uCap, "%.543s/%.35s", g_stAcctVault.acAccountsDir, pcAcct);
}

static void acct__rec_codec(bool_t bEnc, bf_acct_keyring_rec_st *pstR, uint8 *pu8P)
{
  ACCT_CP(bEnc, pu8P, pstR->acAccountID, BF_ACCT_ID_REC_LEN);
  pstR->acAccountID[BF_ACCT_ID_REC_LEN - 1u] = '\0';
  if (DM_TRUE == bEnc)
    pu8P[36] = pstR->u8State;
  else
    pstR->u8State = pu8P[36];
  ACCT_CP(bEnc, pu8P + 40, pstR->au8KdfSalt, 16u);
  ACCT_CP(bEnc, pu8P + 56, pstR->au8DekNonce, 12u);
  ACCT_CP(bEnc, pu8P + 68, pstR->au8DekCt, 32u);
  ACCT_CP(bEnc, pu8P + 100, pstR->au8DekTag, 16u);
  ACCT_CP(bEnc, pu8P + 116, pstR->au8CredNonce, 12u);
  if (DM_TRUE == bEnc)
    dm_frame_wr32(pu8P + 128, pstR->u32CredCtLen);
  else
    pstR->u32CredCtLen = dm_frame_rd32(pu8P + 128);
  ACCT_CP(bEnc, pu8P + 132, pstR->au8CredTag, 16u);
}

static void acct__hdr_codec(bool_t bEnc, uint8 *pu8H, uint32 *pu32Cnt)
{
  if (DM_TRUE == bEnc)
  {
    memcpy(pu8H, BF_ACCT_VAULT_MAGIC, 4u);
    dm_frame_wr16(pu8H + 4u, BF_ACCT_VAULT_VER);
    dm_frame_wr16(pu8H + 6u, g_stAcctVault.u16KdfMode);
    dm_frame_wr32(pu8H + 8u, g_stAcctVault.u32KdfIters);
    dm_frame_wr16(pu8H + 76u, (uint)(*pu32Cnt));
  }
  else
  {
    g_stAcctVault.u16KdfMode = (uint16)dm_frame_rd16(pu8H + 6u);
    g_stAcctVault.u32KdfIters = dm_frame_rd32(pu8H + 8u);
    *pu32Cnt = dm_frame_rd16(pu8H + 76u);
  }
  ACCT_CP(bEnc, pu8H + 16u, g_stAcctVault.au8FileSalt, 32u);
  ACCT_CP(bEnc, pu8H + 48u, g_stAcctVault.au8CheckNonce, 12u);
  ACCT_CP(bEnc, pu8H + 60u, g_stAcctVault.au8CheckTag, 16u);
}

static int acct__load_keyring_disk_locked(void)
{
  char *pcBuf = NULL;
  size_t uLen = 0u, uOff = BF_ACCT_VAULT_HDR_LEN;
  uint32 u32Cnt = 0u, u32I = 0u;
  int iRc = DM_OK;
  if ('\0' == g_stAcctVault.acKeyringPath[0])
    return DM_OK;
  iRc = dm_fs_read_file(g_stAcctVault.acKeyringPath, 0u, &pcBuf, &uLen);
  if (DM_OK != iRc)
    return (DM_NOT_FOUND == iRc) ? DM_OK : iRc;
  if ((uLen < BF_ACCT_VAULT_HDR_LEN) || (0 != memcmp(pcBuf, BF_ACCT_VAULT_MAGIC, 4u)) ||
      (BF_ACCT_VAULT_VER != dm_frame_rd16((const uint8 *)pcBuf + 4u)))
    goto corrupt;
  acct__hdr_codec(DM_FALSE, (uint8 *)pcBuf, &u32Cnt);
  if (u32Cnt > BF_ACCT_VAULT_MAX)
    goto corrupt;
  dm_crypto_zero(g_stAcctVault.astRecs, sizeof(g_stAcctVault.astRecs));
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    bf_acct_keyring_rec_st *pstR = &g_stAcctVault.astRecs[u32I];
    if ((uOff + BF_ACCT_REC_FIXED_LEN) > uLen)
      goto corrupt;
    acct__rec_codec(DM_FALSE, pstR, (uint8 *)pcBuf + uOff);
    uOff += BF_ACCT_REC_FIXED_LEN;
    if ((pstR->u32CredCtLen > BF_ACCT_CRED_MAX_LEN) || ((uOff + pstR->u32CredCtLen) > uLen))
      goto corrupt;
    if (pstR->u32CredCtLen > 0u)
      memcpy(pstR->au8CredCt, pcBuf + uOff, pstR->u32CredCtLen);
    uOff += pstR->u32CredCtLen;
    pstR->bUsed = DM_TRUE;
  }
  dm_free(pcBuf);
  g_stAcctVault.bHasDiskHdr = g_stAcctVault.bHasFileSalt = DM_TRUE;
  return DM_OK;
corrupt:
  dm_free(pcBuf);
  return DM_DB_CORRUPT;
}

static int acct__persist_keyring_locked(void)
{
  size_t uTotal = BF_ACCT_VAULT_HDR_LEN, uOff = BF_ACCT_VAULT_HDR_LEN;
  uint32 u32Cnt = 0u, u32I = 0u;
  uint8 *pu8Blob = NULL, u8Dummy = 0u;
  int iRc = DM_OK;
  if ('\0' == g_stAcctVault.acKeyringPath[0])
    return DM_OK;
  iRc = acct__ensure_file_salt_locked();
  if (DM_OK == iRc)
    iRc = dm_crypto_random(g_stAcctVault.au8CheckNonce, 12u);
  if (DM_OK == iRc)
    iRc = acct__gcm_op(DM_TRUE, g_stAcctVault.au8RootKek, g_stAcctVault.au8CheckNonce,
                       (const uint8 *)BF_ACCT_KEK_CHECK_AAD, strlen(BF_ACCT_KEK_CHECK_AAD), NULL,
                       0u, &u8Dummy, g_stAcctVault.au8CheckTag);
  if (DM_OK != iRc)
    return iRc;
  for (u32I = 0u; u32I < BF_ACCT_VAULT_MAX; u32I++)
    if (DM_TRUE == g_stAcctVault.astRecs[u32I].bUsed)
    {
      uTotal += BF_ACCT_REC_FIXED_LEN + g_stAcctVault.astRecs[u32I].u32CredCtLen;
      u32Cnt++;
    }
  pu8Blob = (uint8 *)dm_calloc_tag(1u, uTotal, BF_MEM_TAG_CRYPTO);
  if (NULL == pu8Blob)
    return DM_ALLOC;
  acct__hdr_codec(DM_TRUE, pu8Blob, &u32Cnt);
  for (u32I = 0u; u32I < BF_ACCT_VAULT_MAX; u32I++)
  {
    bf_acct_keyring_rec_st *pstR = &g_stAcctVault.astRecs[u32I];
    if (DM_FALSE == pstR->bUsed)
      continue;
    acct__rec_codec(DM_TRUE, pstR, pu8Blob + uOff);
    uOff += BF_ACCT_REC_FIXED_LEN;
    if (pstR->u32CredCtLen > 0u)
      memcpy(pu8Blob + uOff, pstR->au8CredCt, pstR->u32CredCtLen);
    uOff += pstR->u32CredCtLen;
  }
  (void)dm_fs_mkdir_p(g_stAcctVault.acAccountsDir, 0700);
  iRc = dm_fs_write_atomic(g_stAcctVault.acKeyringPath, pu8Blob, uTotal, 0600);
  if (DM_OK == iRc)
    g_stAcctVault.bHasDiskHdr = DM_TRUE;
  dm_crypto_zero(pu8Blob, uTotal);
  dm_free_tag(pu8Blob);
  return iRc;
}

static bf_acct_keyring_rec_st *acct__find_rec_locked(const char *pcAcct)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_ACCT_VAULT_MAX; u32I++)
    if ((DM_TRUE == g_stAcctVault.astRecs[u32I].bUsed) &&
        (0 == strcmp(g_stAcctVault.astRecs[u32I].acAccountID, pcAcct)))
      return &g_stAcctVault.astRecs[u32I];
  return NULL;
}

static void acct__zero_active_locked(void)
{
  dm_crypto_zero(g_stAcctVault.au8ActiveDek, sizeof(g_stAcctVault.au8ActiveDek));
  dm_crypto_zero(g_stAcctVault.acActiveAcctID, sizeof(g_stAcctVault.acActiveAcctID));
  g_stAcctVault.bHasActiveDek = DM_FALSE;
}

static void acct__wipe_acct_files(const char *pcAcct, const char *pcOpt)
{
  char acDir[600], acFile[640];
  acct__resolve_dir(pcAcct, pcOpt, acDir, sizeof(acDir));
  (void)snprintf(acFile, sizeof(acFile), "%s/vault.bfvs", acDir);
  sec__vault_run_secure_wipe_file(acFile, 0u);
  (void)gate_vault_run_sweep_orphan_tmp(acDir);
}

void gate_acct_vault_lock(void)
{
  gate_vault_unmount_account();
  if (DM_FALSE == g_stAcctVault.bLockReady)
    return;
  dm_mutex_lock(&g_stAcctVault.stLock);
  acct__zero_active_locked();
  dm_crypto_zero(g_stAcctVault.au8RootKek, sizeof(g_stAcctVault.au8RootKek));
  g_stAcctVault.bUnlocked = DM_FALSE;
  dm_mutex_unlock(&g_stAcctVault.stLock);
}

void gate_acct_vault_fini(void)
{
  gate_acct_vault_lock();
  if (DM_TRUE == g_stAcctVault.bLockReady)
  {
    dm_mutex_lock(&g_stAcctVault.stLock);
    dm_crypto_zero(g_stAcctVault.astRecs, sizeof(g_stAcctVault.astRecs));
    dm_mutex_unlock(&g_stAcctVault.stLock);
    dm_mutex_destroy(&g_stAcctVault.stLock);
  }
  dm_crypto_zero(&g_stAcctVault, sizeof(g_stAcctVault));
}

int gate_acct_vault_init(const char *pcRootDir)
{
  int iRc = DM_OK;
  dm_crypto_zero(&g_stAcctVault, sizeof(g_stAcctVault));
  if (DM_OK != dm_mutex_init(&g_stAcctVault.stLock))
    return DM_IO;
  g_stAcctVault.bLockReady = DM_TRUE;
  if ((NULL != pcRootDir) && ('\0' != pcRootDir[0]))
  {
    (void)snprintf(g_stAcctVault.acAccountsDir, sizeof(g_stAcctVault.acAccountsDir), "%s/accounts",
                   pcRootDir);
    (void)snprintf(g_stAcctVault.acKeyringPath, sizeof(g_stAcctVault.acKeyringPath),
                   "%s/keyring.bfva", g_stAcctVault.acAccountsDir);
  }
  dm_mutex_lock(&g_stAcctVault.stLock);
  iRc = acct__load_keyring_disk_locked();
  dm_mutex_unlock(&g_stAcctVault.stLock);
  if (DM_OK != iRc)
    gate_acct_vault_fini();
  return iRc;
}

int gate_acct_vault_unlock_kek(const uint8 au8Kek[32], uint16 u16Mode)
{
  uint8 u8Dummy = 0u;
  int iRc = DM_OK;
  if ((DM_FALSE == g_stAcctVault.bLockReady) || (NULL == au8Kek) || (0u == u16Mode))
    return DM_INVALID;
  dm_mutex_lock(&g_stAcctVault.stLock);
  if (DM_TRUE == g_stAcctVault.bHasDiskHdr)
  {
    iRc = acct__gcm_op(DM_FALSE, au8Kek, g_stAcctVault.au8CheckNonce,
                       (const uint8 *)BF_ACCT_KEK_CHECK_AAD, strlen(BF_ACCT_KEK_CHECK_AAD), NULL,
                       0u, &u8Dummy, g_stAcctVault.au8CheckTag);
    iRc = (DM_OK == iRc) ? DM_OK : BF_SEC_E_VAULT_LOCKED;
  }
  if (DM_OK == iRc)
  {
    memcpy(g_stAcctVault.au8RootKek, au8Kek, 32u);
    g_stAcctVault.bUnlocked = DM_TRUE;
    if (DM_FALSE == g_stAcctVault.bHasDiskHdr)
    {
      g_stAcctVault.u16KdfMode = u16Mode;
      g_stAcctVault.u32KdfIters = 0u;
    }
  }
  dm_mutex_unlock(&g_stAcctVault.stLock);
  return iRc;
}

static bool_t acct__b64_to_32(const char *pcB64, uint8 au8Out[32])
{
  size_t uOutLen = 32u;

  if ((NULL == pcB64) || (NULL == au8Out) || (44u != strlen(pcB64)))
  {
    return DM_FALSE;
  }
  if ((DM_OK != dm_base64_decode(pcB64, 44u, au8Out, &uOutLen, DM_BASE64_FLAG_STANDARD)) ||
      (32u != uOutLen))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

int gate_acct_vault_unlock_kek_encoded(const char *pcEncoded, uint16 u16Mode)
{
  uint8 au8Kek[32];
  size_t uLen = 0u;
  bool_t bOk = DM_FALSE;
  int iRc = DM_INVALID;

  if ((NULL == pcEncoded) || (0u == u16Mode))
    return DM_INVALID;
  memset(au8Kek, 0, sizeof(au8Kek));
  uLen = strlen(pcEncoded);
  if (64u == uLen)
    bOk = sec__hex_to_bytes(pcEncoded, au8Kek, sizeof(au8Kek));
  else if (44u == uLen)
    bOk = acct__b64_to_32(pcEncoded, au8Kek);
  if (DM_TRUE == bOk)
    iRc = gate_acct_vault_unlock_kek(au8Kek, u16Mode);
  dm_crypto_zero(au8Kek, sizeof(au8Kek));
  return iRc;
}

int gate_acct_vault_unlock_passphrase(const char *pcPass, uint32 u32Iters)
{
  uint8 au8Kek[32], au8Salt[32];
  uint32 u32Eff = 0u;
  int iRc = DM_OK;
  if ((DM_FALSE == g_stAcctVault.bLockReady) || (NULL == pcPass) || ('\0' == pcPass[0]))
    return DM_INVALID;
  dm_mutex_lock(&g_stAcctVault.stLock);
  if (DM_FALSE == g_stAcctVault.bHasDiskHdr)
  {
    iRc = acct__ensure_file_salt_locked();
    u32Eff = (u32Iters > 0u) ? u32Iters : 600000u;
    g_stAcctVault.u16KdfMode = BF_ACCT_KEK_MODE_PBKDF2;
    g_stAcctVault.u32KdfIters = u32Eff;
  }
  else
    u32Eff = (g_stAcctVault.u32KdfIters > 0u) ? g_stAcctVault.u32KdfIters : u32Iters;
  memcpy(au8Salt, g_stAcctVault.au8FileSalt, 32u);
  dm_mutex_unlock(&g_stAcctVault.stLock);
  if (DM_OK == iRc)
  {
    iRc = gate_kdf_derive_root_kek(pcPass, au8Salt, u32Eff, au8Kek);
    if (DM_OK == iRc)
      iRc = gate_acct_vault_unlock_kek(au8Kek, BF_ACCT_KEK_MODE_PBKDF2);
    dm_crypto_zero(au8Kek, sizeof(au8Kek));
  }
  dm_crypto_zero(au8Salt, sizeof(au8Salt));
  return iRc;
}

bool_t gate_acct_vault_is_unlocked(void)
{
  return g_stAcctVault.bUnlocked;
}

int gate_acct_vault_add(const char *pcAcct, const uint8 au8Grp[32], const char *pcRefOpt,
                        const char *pcPassOpt)
{
  uint8 au8Rnd[72], au8CredKey[32], au8Plain[BF_ACCT_CRED_MAX_LEN];
  size_t uRefLen = (NULL != pcRefOpt) ? strlen(pcRefOpt) : 0u, uPLen = 130u + uRefLen;
  bf_acct_keyring_rec_st *pstR = NULL;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((DM_FALSE == g_stAcctVault.bLockReady) || (NULL == pcAcct) || ('\0' == pcAcct[0]) ||
      (strlen(pcAcct) >= BF_ACCT_ID_REC_LEN) || (NULL == au8Grp) || (uRefLen > BF_ACCT_REFRESH_MAX))
    return DM_INVALID;
  dm_mutex_lock(&g_stAcctVault.stLock);
  if (DM_FALSE == g_stAcctVault.bUnlocked)
    iRc = BF_SEC_E_VAULT_LOCKED;
  else if (NULL != acct__find_rec_locked(pcAcct))
    iRc = DM_EXISTS;
  for (u32I = 0u; (DM_OK == iRc) && (u32I < BF_ACCT_VAULT_MAX) && (NULL == pstR); u32I++)
    if (DM_FALSE == g_stAcctVault.astRecs[u32I].bUsed)
      pstR = &g_stAcctVault.astRecs[u32I];
  if ((DM_OK == iRc) && (NULL == pstR))
    iRc = DM_BUSY;
  if (DM_OK != iRc)
  {
    dm_mutex_unlock(&g_stAcctVault.stLock);
    return iRc;
  }
  iRc = acct__ensure_file_salt_locked();
  memset(au8Plain, 0, sizeof(au8Plain));
  dm_crypto_zero(pstR, sizeof(*pstR));
  bf_str_copy(pstR->acAccountID, sizeof(pstR->acAccountID), pcAcct);
  pstR->u8State = BF_ACCT_REC_ACTIVE;
  if (DM_OK == iRc)
    iRc = dm_crypto_random(au8Rnd, sizeof(au8Rnd));
  if (DM_OK == iRc)
  {
    memcpy(pstR->au8KdfSalt, au8Rnd + 32, 16u);
    memcpy(pstR->au8DekNonce, au8Rnd + 48, 12u);
    memcpy(pstR->au8CredNonce, au8Rnd + 60, 12u);
    memcpy(au8Plain, au8Grp, 32u);
    iRc = dm_crypto_random(au8Plain + 32u, 64u);
    if ((DM_OK == iRc) && (NULL != pcPassOpt) && ('\0' != pcPassOpt[0]))
      iRc = gate_kdf_pbkdf2_sha256((const uint8 *)pcPassOpt, strlen(pcPassOpt), pstR->au8KdfSalt,
                                   16u, 10000u, au8Plain + 96u, 32u);
    dm_frame_wr16(au8Plain + 128u, (uint)uRefLen);
    if (uRefLen > 0u)
      memcpy(au8Plain + 130u, pcRefOpt, uRefLen);
  }
  if (DM_OK == iRc)
    iRc = acct__aad_gcm(DM_TRUE, "BFVA2-DEK|", pcAcct, g_stAcctVault.au8RootKek, pstR->au8DekNonce,
                        au8Rnd, 32u, pstR->au8DekCt, pstR->au8DekTag);
  if (DM_OK == iRc)
    iRc = acct__derive_cred_key(au8Rnd, pcAcct, au8CredKey);
  if (DM_OK == iRc)
    iRc = acct__aad_gcm(DM_TRUE, "BFVA2-CRED|", pcAcct, au8CredKey, pstR->au8CredNonce, au8Plain,
                        uPLen, pstR->au8CredCt, pstR->au8CredTag);
  if (DM_OK == iRc)
  {
    pstR->u32CredCtLen = (uint32)uPLen;
    pstR->bUsed = DM_TRUE;
    iRc = acct__persist_keyring_locked();
  }
  if (DM_OK != iRc)
    dm_crypto_zero(pstR, sizeof(*pstR));
  dm_crypto_zero(au8Rnd, sizeof(au8Rnd));
  dm_crypto_zero(au8CredKey, sizeof(au8CredKey));
  dm_crypto_zero(au8Plain, sizeof(au8Plain));
  dm_mutex_unlock(&g_stAcctVault.stLock);
  return iRc;
}

int gate_acct_vault_activate(const char *pcAcct, const char *pcDirOpt, uint8 au8GrpOut[32],
                             char *pcRefOut, size_t uCap)
{
  uint8 au8Dek[32], au8CredKey[32], au8Plain[BF_ACCT_CRED_MAX_LEN];
  char acDir[600];
  bf_acct_keyring_rec_st *pstR = NULL;
  int iRc = DM_OK;

  if ((DM_FALSE == g_stAcctVault.bLockReady) || (NULL == pcAcct) || ('\0' == pcAcct[0]))
    return DM_INVALID;
  if ((NULL != pcRefOut) && (uCap > 0u))
    pcRefOut[0] = '\0';
  gate_vault_unmount_account();
  dm_mutex_lock(&g_stAcctVault.stLock);
  acct__zero_active_locked();
  pstR = (DM_TRUE == g_stAcctVault.bUnlocked) ? acct__find_rec_locked(pcAcct) : NULL;
  if (DM_FALSE == g_stAcctVault.bUnlocked)
    iRc = BF_SEC_E_VAULT_LOCKED;
  else if ((NULL == pstR) || (BF_ACCT_REC_DELETING == pstR->u8State))
    iRc = DM_NOT_FOUND;
  if (DM_OK != iRc)
  {
    dm_mutex_unlock(&g_stAcctVault.stLock);
    return iRc;
  }
  memset(au8Plain, 0, sizeof(au8Plain));
  iRc = acct__aad_gcm(DM_FALSE, "BFVA2-DEK|", pcAcct, g_stAcctVault.au8RootKek, pstR->au8DekNonce,
                      pstR->au8DekCt, 32u, au8Dek, pstR->au8DekTag);
  if (DM_OK == iRc)
    iRc = acct__derive_cred_key(au8Dek, pcAcct, au8CredKey);
  if (DM_OK == iRc)
    iRc = acct__aad_gcm(DM_FALSE, "BFVA2-CRED|", pcAcct, au8CredKey, pstR->au8CredNonce,
                        pstR->au8CredCt, pstR->u32CredCtLen, au8Plain, pstR->au8CredTag);
  if ((DM_OK == iRc) && (pstR->u32CredCtLen >= 130u))
  {
    uint uiRef = dm_frame_rd16(au8Plain + 128u);
    if (NULL != au8GrpOut)
      memcpy(au8GrpOut, au8Plain, 32u);
    if ((NULL != pcRefOut) && (uCap > 0u) && ((130u + uiRef) <= pstR->u32CredCtLen))
    {
      size_t uCopy = ((size_t)uiRef < (uCap - 1u)) ? (size_t)uiRef : (uCap - 1u);
      memcpy(pcRefOut, au8Plain + 130u, uCopy);
      pcRefOut[uCopy] = '\0';
    }
    memcpy(g_stAcctVault.au8ActiveDek, au8Dek, 32u);
    bf_str_copy(g_stAcctVault.acActiveAcctID, sizeof(g_stAcctVault.acActiveAcctID), pcAcct);
    g_stAcctVault.bHasActiveDek = DM_TRUE;
  }
  acct__resolve_dir(pcAcct, pcDirOpt, acDir, sizeof(acDir));
  dm_mutex_unlock(&g_stAcctVault.stLock);
  if (DM_OK == iRc)
  {
    iRc = gate_vault_mount_account(pcAcct, acDir, au8Dek);
    if (DM_OK != iRc)
    {
      dm_mutex_lock(&g_stAcctVault.stLock);
      acct__zero_active_locked();
      dm_mutex_unlock(&g_stAcctVault.stLock);
    }
  }
  dm_crypto_zero(au8Dek, sizeof(au8Dek));
  dm_crypto_zero(au8CredKey, sizeof(au8CredKey));
  dm_crypto_zero(au8Plain, sizeof(au8Plain));
  return iRc;
}

int gate_acct_vault_activate_or_provision(const char *pcAcct, const char *pcDirOpt)
{
  int iRc = DM_OK;
  bool_t bDeleting = DM_FALSE;
  if ((DM_FALSE == g_stAcctVault.bLockReady) || (NULL == pcAcct) || ('\0' == pcAcct[0]))
    return DM_INVALID;
  dm_mutex_lock(&g_stAcctVault.stLock);
  if (DM_TRUE == g_stAcctVault.bUnlocked)
  {
    bf_acct_keyring_rec_st *pstR = acct__find_rec_locked(pcAcct);
    if ((NULL != pstR) && (BF_ACCT_REC_DELETING == pstR->u8State))
      bDeleting = DM_TRUE;
  }
  dm_mutex_unlock(&g_stAcctVault.stLock);
  if (DM_TRUE == bDeleting)
    return DM_BUSY;
  iRc = gate_acct_vault_activate(pcAcct, pcDirOpt, NULL, NULL, 0u);
  if (DM_NOT_FOUND == iRc)
  {
    uint8 au8G[32];
    iRc = (DM_OK == dm_crypto_random(au8G, sizeof(au8G)))
              ? gate_acct_vault_add(pcAcct, au8G, NULL, NULL)
              : DM_IO;
    dm_crypto_zero(au8G, sizeof(au8G));
    if (DM_OK == iRc)
      iRc = gate_acct_vault_activate(pcAcct, pcDirOpt, NULL, NULL, 0u);
  }
  return iRc;
}

int gate_acct_vault_begin_remove(const char *pcAcct)
{
  bf_acct_keyring_rec_st *pstR = NULL;
  bf_acct_keyring_rec_st stBackup;
  int iRc = DM_OK;
  if ((DM_FALSE == g_stAcctVault.bLockReady) || (NULL == pcAcct) || ('\0' == pcAcct[0]))
    return DM_INVALID;
  memset(&stBackup, 0, sizeof(stBackup));
  dm_mutex_lock(&g_stAcctVault.stLock);
  if (DM_FALSE == g_stAcctVault.bUnlocked)
    iRc = BF_SEC_E_VAULT_LOCKED;
  else if (NULL == (pstR = acct__find_rec_locked(pcAcct)))
    iRc = DM_NOT_FOUND;
  else if (BF_ACCT_REC_DELETING != pstR->u8State)
  {
    stBackup = *pstR;
    pstR->u8State = BF_ACCT_REC_DELETING;
    iRc = acct__persist_keyring_locked();
    if (DM_OK != iRc)
      *pstR = stBackup;
  }
  dm_crypto_zero(&stBackup, sizeof(stBackup));
  dm_mutex_unlock(&g_stAcctVault.stLock);
  return iRc;
}

int gate_acct_vault_abort_remove(const char *pcAcct)
{
  bf_acct_keyring_rec_st *pstR = NULL;
  bf_acct_keyring_rec_st stBackup;
  int iRc = DM_OK;
  if ((DM_FALSE == g_stAcctVault.bLockReady) || (NULL == pcAcct) || ('\0' == pcAcct[0]))
    return DM_INVALID;
  memset(&stBackup, 0, sizeof(stBackup));
  dm_mutex_lock(&g_stAcctVault.stLock);
  if (DM_FALSE == g_stAcctVault.bUnlocked)
    iRc = BF_SEC_E_VAULT_LOCKED;
  else if (NULL == (pstR = acct__find_rec_locked(pcAcct)))
    iRc = DM_NOT_FOUND;
  else if (BF_ACCT_REC_DELETING == pstR->u8State)
  {
    stBackup = *pstR;
    pstR->u8State = BF_ACCT_REC_ACTIVE;
    iRc = acct__persist_keyring_locked();
    if (DM_OK != iRc)
      *pstR = stBackup;
  }
  dm_crypto_zero(&stBackup, sizeof(stBackup));
  dm_mutex_unlock(&g_stAcctVault.stLock);
  return iRc;
}

int gate_acct_vault_finalize_remove(const char *pcAcct, const char *pcDirOpt)
{
  bf_acct_keyring_rec_st *pstR = NULL;
  bf_acct_keyring_rec_st stBackup;
  bool_t bWasActive = DM_FALSE;
  int iRc = DM_OK;
  if ((DM_FALSE == g_stAcctVault.bLockReady) || (NULL == pcAcct) || ('\0' == pcAcct[0]))
    return DM_INVALID;
  memset(&stBackup, 0, sizeof(stBackup));
  dm_mutex_lock(&g_stAcctVault.stLock);
  if (DM_FALSE == g_stAcctVault.bUnlocked)
    iRc = BF_SEC_E_VAULT_LOCKED;
  else if (NULL == (pstR = acct__find_rec_locked(pcAcct)))
    iRc = DM_NOT_FOUND;
  else if (BF_ACCT_REC_DELETING != pstR->u8State)
    iRc = DM_LINK_ERR_STATE;
  else
  {
    stBackup = *pstR;
    dm_crypto_zero(pstR, sizeof(*pstR));
    iRc = acct__persist_keyring_locked();
    if (DM_OK != iRc)
    {
      *pstR = stBackup;
      pstR->u8State = BF_ACCT_REC_DELETING;
    }
    else if ((DM_TRUE == g_stAcctVault.bHasActiveDek) &&
             (0 == strcmp(g_stAcctVault.acActiveAcctID, pcAcct)))
    {
      acct__zero_active_locked();
      bWasActive = DM_TRUE;
    }
  }
  dm_crypto_zero(&stBackup, sizeof(stBackup));
  dm_mutex_unlock(&g_stAcctVault.stLock);
  if (DM_TRUE == bWasActive)
    gate_vault_unmount_account();
  if (DM_OK == iRc)
    acct__wipe_acct_files(pcAcct, pcDirOpt);
  return iRc;
}

int gate_acct_vault_remove(const char *pcAcct, const char *pcDirOpt)
{
  int iRc = gate_acct_vault_begin_remove(pcAcct);
  if (DM_OK != iRc)
    return iRc;
  return gate_acct_vault_finalize_remove(pcAcct, pcDirOpt);
}

static int acct__reconcile_one(const char *pcAcct, int iDecision, bool_t *pbFinalizedOut)
{
  bf_acct_keyring_rec_st *pstR = NULL;
  bf_acct_keyring_rec_st stBackup;
  bool_t bWasActive = DM_FALSE;
  bool_t bFinalized = DM_FALSE;
  int iRc = DM_OK;
  if (NULL != pbFinalizedOut)
    *pbFinalizedOut = DM_FALSE;
  if (iDecision < 0)
    return iDecision;
  memset(&stBackup, 0, sizeof(stBackup));
  dm_mutex_lock(&g_stAcctVault.stLock);
  pstR = (DM_TRUE == g_stAcctVault.bUnlocked) ? acct__find_rec_locked(pcAcct) : NULL;
  if ((NULL == pstR) || (BF_ACCT_REC_DELETING != pstR->u8State))
  {
    dm_mutex_unlock(&g_stAcctVault.stLock);
    return DM_OK;
  }
  stBackup = *pstR;
  if (iDecision > 0)
  {
    pstR->u8State = BF_ACCT_REC_ACTIVE;
    iRc = acct__persist_keyring_locked();
    if (DM_OK != iRc)
      *pstR = stBackup;
  }
  else
  {
    dm_crypto_zero(pstR, sizeof(*pstR));
    iRc = acct__persist_keyring_locked();
    if (DM_OK != iRc)
      *pstR = stBackup;
    else
    {
      bFinalized = DM_TRUE;
      if ((DM_TRUE == g_stAcctVault.bHasActiveDek) &&
          (0 == strcmp(g_stAcctVault.acActiveAcctID, pcAcct)))
      {
        acct__zero_active_locked();
        bWasActive = DM_TRUE;
      }
    }
  }
  dm_crypto_zero(&stBackup, sizeof(stBackup));
  dm_mutex_unlock(&g_stAcctVault.stLock);
  if (DM_TRUE == bWasActive)
    gate_vault_unmount_account();
  if (DM_TRUE == bFinalized)
    acct__wipe_acct_files(pcAcct, NULL);
  if (NULL != pbFinalizedOut)
    *pbFinalizedOut = bFinalized;
  return iRc;
}

int gate_acct_vault_reconcile_deleting_ex(gate_acct_vault_keep_fn pfShouldKeep, void *pvUser,
                                          uint32 *pu32DoneOpt)
{
  char aacPend[BF_ACCT_VAULT_MAX][BF_ACCT_ID_REC_LEN];
  int aiDec[BF_ACCT_VAULT_MAX];
  uint32 u32Cnt = 0u, u32Done = 0u, u32I = 0u;
  int iFirstErr = DM_OK;
  if (NULL != pu32DoneOpt)
    *pu32DoneOpt = 0u;
  if ((DM_FALSE == g_stAcctVault.bLockReady) || (DM_FALSE == g_stAcctVault.bUnlocked))
    return BF_SEC_E_VAULT_LOCKED;
  memset(aacPend, 0, sizeof(aacPend));
  memset(aiDec, 0, sizeof(aiDec));
  dm_mutex_lock(&g_stAcctVault.stLock);
  for (u32I = 0u; u32I < BF_ACCT_VAULT_MAX; u32I++)
    if ((DM_TRUE == g_stAcctVault.astRecs[u32I].bUsed) &&
        (BF_ACCT_REC_DELETING == g_stAcctVault.astRecs[u32I].u8State))
      bf_str_copy(aacPend[u32Cnt++], BF_ACCT_ID_REC_LEN, g_stAcctVault.astRecs[u32I].acAccountID);
  dm_mutex_unlock(&g_stAcctVault.stLock);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
    aiDec[u32I] = (NULL != pfShouldKeep) ? pfShouldKeep(aacPend[u32I], pvUser) : 0;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    bool_t bFin = DM_FALSE;
    int iOneRc = acct__reconcile_one(aacPend[u32I], aiDec[u32I], &bFin);
    if ((DM_OK != iOneRc) && (DM_OK == iFirstErr))
      iFirstErr = iOneRc;
    if (DM_TRUE == bFin)
      u32Done++;
  }
  if (NULL != pu32DoneOpt)
    *pu32DoneOpt = u32Done;
  return iFirstErr;
}

uint32 gate_acct_vault_reconcile_deleting(gate_acct_vault_keep_fn pfShouldKeep, void *pvUser)
{
  uint32 u32Done = 0u;
  (void)gate_acct_vault_reconcile_deleting_ex(pfShouldKeep, pvUser, &u32Done);
  return u32Done;
}

uint32 gate_acct_vault_sweep_deleting(void)
{
  return gate_acct_vault_reconcile_deleting(NULL, NULL);
}

int gate_acct_vault_get_active_dek(char *pcOut, size_t uCap, uint8 au8Dek[32])
{
  int iRc = BF_SEC_E_VAULT_LOCKED;
  if (DM_FALSE == g_stAcctVault.bLockReady)
    return BF_SEC_E_VAULT_LOCKED;
  dm_mutex_lock(&g_stAcctVault.stLock);
  if ((DM_TRUE == g_stAcctVault.bUnlocked) && (DM_TRUE == g_stAcctVault.bHasActiveDek))
  {
    if ((NULL != pcOut) && (uCap > 0u))
      bf_str_copy(pcOut, uCap, g_stAcctVault.acActiveAcctID);
    if (NULL != au8Dek)
      memcpy(au8Dek, g_stAcctVault.au8ActiveDek, 32u);
    iRc = DM_OK;
  }
  dm_mutex_unlock(&g_stAcctVault.stLock);
  return iRc;
}

int gate_acct_vault_set_active_group_ref(const char *pcGroupRef)
{
  uint8 au8CredKey[32], au8NewNonce[12], au8Plain[BF_ACCT_CRED_MAX_LEN];
  size_t uRefLen = (NULL != pcGroupRef) ? strlen(pcGroupRef) : 0u;
  size_t uPLen = 130u + uRefLen;
  bf_acct_keyring_rec_st *pstR = NULL;
  bf_acct_keyring_rec_st stBackup;
  int iRc = DM_OK;

  if (uRefLen > BF_ACCT_REFRESH_MAX)
    return DM_INVALID;
  if (DM_FALSE == g_stAcctVault.bLockReady)
    return BF_SEC_E_VAULT_LOCKED;
  memset(au8CredKey, 0, sizeof(au8CredKey));
  memset(au8NewNonce, 0, sizeof(au8NewNonce));
  memset(au8Plain, 0, sizeof(au8Plain));
  memset(&stBackup, 0, sizeof(stBackup));

  dm_mutex_lock(&g_stAcctVault.stLock);
  if ((DM_FALSE == g_stAcctVault.bUnlocked) || (DM_FALSE == g_stAcctVault.bHasActiveDek) ||
      ('\0' == g_stAcctVault.acActiveAcctID[0]))
    iRc = BF_SEC_E_VAULT_LOCKED;
  else if ((NULL == (pstR = acct__find_rec_locked(g_stAcctVault.acActiveAcctID))) ||
           (BF_ACCT_REC_DELETING == pstR->u8State))
    iRc = DM_NOT_FOUND;
  else if ((pstR->u32CredCtLen < 130u) || (pstR->u32CredCtLen > BF_ACCT_CRED_MAX_LEN))
    iRc = DM_DB_CORRUPT;

  if (DM_OK == iRc)
  {
    stBackup = *pstR;
    iRc = acct__derive_cred_key(g_stAcctVault.au8ActiveDek, pstR->acAccountID, au8CredKey);
    if (DM_OK == iRc)
      iRc =
          acct__aad_gcm(DM_FALSE, "BFVA2-CRED|", pstR->acAccountID, au8CredKey, pstR->au8CredNonce,
                        pstR->au8CredCt, pstR->u32CredCtLen, au8Plain, pstR->au8CredTag);
    if (DM_OK == iRc)
    {
      dm_crypto_zero(au8Plain + 128u, sizeof(au8Plain) - 128u);
      dm_frame_wr16(au8Plain + 128u, (uint)uRefLen);
      if (uRefLen > 0u)
        memcpy(au8Plain + 130u, pcGroupRef, uRefLen);
      iRc = dm_crypto_random(au8NewNonce, sizeof(au8NewNonce));
    }
    if (DM_OK == iRc)
    {
      memcpy(pstR->au8CredNonce, au8NewNonce, sizeof(au8NewNonce));
      dm_crypto_zero(pstR->au8CredCt, sizeof(pstR->au8CredCt));
      iRc = acct__aad_gcm(DM_TRUE, "BFVA2-CRED|", pstR->acAccountID, au8CredKey, pstR->au8CredNonce,
                          au8Plain, uPLen, pstR->au8CredCt, pstR->au8CredTag);
    }
    if (DM_OK == iRc)
    {
      pstR->u32CredCtLen = (uint32)uPLen;
      iRc = acct__persist_keyring_locked();
    }
    if (DM_OK != iRc)
      *pstR = stBackup;
  }

  dm_crypto_zero(au8CredKey, sizeof(au8CredKey));
  dm_crypto_zero(au8NewNonce, sizeof(au8NewNonce));
  dm_crypto_zero(au8Plain, sizeof(au8Plain));
  dm_crypto_zero(&stBackup, sizeof(stBackup));
  dm_mutex_unlock(&g_stAcctVault.stLock);
  return iRc;
}

int gate_acct_vault_get_active_group_ref(char *pcOut, size_t uCap)
{
  uint8 au8CredKey[32], au8Plain[BF_ACCT_CRED_MAX_LEN];
  bf_acct_keyring_rec_st *pstR = NULL;
  int iRc = DM_OK;

  if ((NULL == pcOut) || (0u == uCap))
    return DM_INVALID;
  pcOut[0] = '\0';
  if (DM_FALSE == g_stAcctVault.bLockReady)
    return BF_SEC_E_VAULT_LOCKED;
  memset(au8CredKey, 0, sizeof(au8CredKey));
  memset(au8Plain, 0, sizeof(au8Plain));

  dm_mutex_lock(&g_stAcctVault.stLock);
  if ((DM_FALSE == g_stAcctVault.bUnlocked) || (DM_FALSE == g_stAcctVault.bHasActiveDek) ||
      ('\0' == g_stAcctVault.acActiveAcctID[0]))
    iRc = BF_SEC_E_VAULT_LOCKED;
  else if ((NULL == (pstR = acct__find_rec_locked(g_stAcctVault.acActiveAcctID))) ||
           (BF_ACCT_REC_DELETING == pstR->u8State))
    iRc = DM_NOT_FOUND;
  else if ((pstR->u32CredCtLen < 130u) || (pstR->u32CredCtLen > BF_ACCT_CRED_MAX_LEN))
    iRc = DM_DB_CORRUPT;

  if (DM_OK == iRc)
    iRc = acct__derive_cred_key(g_stAcctVault.au8ActiveDek, pstR->acAccountID, au8CredKey);
  if (DM_OK == iRc)
    iRc = acct__aad_gcm(DM_FALSE, "BFVA2-CRED|", pstR->acAccountID, au8CredKey, pstR->au8CredNonce,
                        pstR->au8CredCt, pstR->u32CredCtLen, au8Plain, pstR->au8CredTag);
  if (DM_OK == iRc)
  {
    uint uiRef = dm_frame_rd16(au8Plain + 128u);
    if ((130u + uiRef) > pstR->u32CredCtLen)
      iRc = DM_DB_CORRUPT;
    else if (0u == uiRef)
      iRc = DM_NOT_FOUND;
    else if ((size_t)uiRef >= uCap)
      iRc = DM_OVERFLOW;
    else
    {
      memcpy(pcOut, au8Plain + 130u, (size_t)uiRef);
      pcOut[uiRef] = '\0';
      iRc = DM_OK;
    }
  }

  dm_crypto_zero(au8CredKey, sizeof(au8CredKey));
  dm_crypto_zero(au8Plain, sizeof(au8Plain));
  dm_mutex_unlock(&g_stAcctVault.stLock);
  return iRc;
}

uint32 gate_acct_vault_count(void)
{
  uint32 u32I = 0u, u32Cnt = 0u;
  if (DM_FALSE == g_stAcctVault.bLockReady)
    return 0u;
  dm_mutex_lock(&g_stAcctVault.stLock);
  for (u32I = 0u; u32I < BF_ACCT_VAULT_MAX; u32I++)
    if (DM_TRUE == g_stAcctVault.astRecs[u32I].bUsed)
      u32Cnt++;
  dm_mutex_unlock(&g_stAcctVault.stLock);
  return u32Cnt;
}

void gate_acct_vault_revoke_all_on_switch(const char *pcReason)
{
  const char *pcWhy = ((NULL != pcReason) && ('\0' != pcReason[0])) ? pcReason : "account_switch";
  gate_vault_card_cancel_all();
  (void)gate_todo_cancel_all(pcWhy);
  (void)gate_vault_grant_revoke_all(pcWhy);
  (void)gate_vault_tickets_purge_all();
  (void)gate_token_revoke_all_immediate();
  gate_vault_unmount_account();
  if (DM_TRUE == g_stAcctVault.bLockReady)
  {
    dm_mutex_lock(&g_stAcctVault.stLock);
    acct__zero_active_locked();
    dm_mutex_unlock(&g_stAcctVault.stLock);
  }
}
