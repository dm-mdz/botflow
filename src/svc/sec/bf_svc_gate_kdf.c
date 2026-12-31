/**
 ******************************************************************************
 * @file    bf_svc_gate_kdf.c
 * @brief   BF-836 纯 C11 HMAC-SHA256 与 PBKDF2-HMAC-SHA256 (RFC 8018, >=600k 轮)
 *          密钥派生引擎（严格复用 libdm dm_sha256 / dm_crypto，0 OS 宏/头文件）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.vault.kdf"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/sha256.h>

#include <string.h>

#define BF_GATE_HMAC_BLOCK_LEN 64u
#define BF_GATE_PBKDF2_MIN_ITERS 600000u

static void kdf__hmac_prepare_pads(dm_in const uint8 *pu8Key, dm_in size_t uKeyLen,
                                   dm_out dm_sha256_ctx_t *pstIpad, dm_out dm_sha256_ctx_t *pstOpad)
{
  uint8 au8KeyBlock[BF_GATE_HMAC_BLOCK_LEN];
  uint8 au8Ipad[BF_GATE_HMAC_BLOCK_LEN];
  uint8 au8Opad[BF_GATE_HMAC_BLOCK_LEN];
  size_t uI = 0u;

  memset(au8KeyBlock, 0, sizeof(au8KeyBlock));
  if (uKeyLen > BF_GATE_HMAC_BLOCK_LEN)
    (void)dm_sha256_buf(pu8Key, uKeyLen, au8KeyBlock);
  else if (uKeyLen > 0u)
    memcpy(au8KeyBlock, pu8Key, uKeyLen);
  for (uI = 0u; uI < BF_GATE_HMAC_BLOCK_LEN; uI++)
  {
    au8Ipad[uI] = (uint8)(au8KeyBlock[uI] ^ 0x36u);
    au8Opad[uI] = (uint8)(au8KeyBlock[uI] ^ 0x5Cu);
  }
  dm_sha256_init(pstIpad);
  (void)dm_sha256_update(pstIpad, au8Ipad, sizeof(au8Ipad));
  dm_sha256_init(pstOpad);
  (void)dm_sha256_update(pstOpad, au8Opad, sizeof(au8Opad));
  dm_crypto_zero(au8KeyBlock, sizeof(au8KeyBlock));
  dm_crypto_zero(au8Ipad, sizeof(au8Ipad));
  dm_crypto_zero(au8Opad, sizeof(au8Opad));
}

static void kdf__hmac_with_pads(dm_in const dm_sha256_ctx_t *pstIpad,
                                dm_in const dm_sha256_ctx_t *pstOpad, dm_in const uint8 *pu8Msg,
                                dm_in size_t uMsgLen, dm_in const uint8 *pu8TailOpt,
                                dm_in size_t uTailLen, dm_out uint8 au8Out[DM_SHA256_DIGEST_SIZE])
{
  dm_sha256_ctx_t stIn = *pstIpad;
  dm_sha256_ctx_t stOut = *pstOpad;
  uint8 au8Inner[DM_SHA256_DIGEST_SIZE];

  if ((NULL != pu8Msg) && (uMsgLen > 0u))
    (void)dm_sha256_update(&stIn, pu8Msg, uMsgLen);
  if ((NULL != pu8TailOpt) && (uTailLen > 0u))
    (void)dm_sha256_update(&stIn, pu8TailOpt, uTailLen);
  (void)dm_sha256_final(&stIn, au8Inner);
  (void)dm_sha256_update(&stOut, au8Inner, sizeof(au8Inner));
  (void)dm_sha256_final(&stOut, au8Out);
  dm_crypto_zero(au8Inner, sizeof(au8Inner));
  dm_crypto_zero(&stIn, sizeof(stIn));
  dm_crypto_zero(&stOut, sizeof(stOut));
}

int gate_kdf_hmac_sha256(dm_in const uint8 *pu8Key, dm_in size_t uKeyLen, dm_in const uint8 *pu8Msg,
                         dm_in size_t uMsgLen, dm_out uint8 au8Out[DM_SHA256_DIGEST_SIZE])
{
  dm_sha256_ctx_t stIpad;
  dm_sha256_ctx_t stOpad;

  if ((NULL == au8Out) || ((NULL == pu8Key) && (uKeyLen > 0u)) ||
      ((NULL == pu8Msg) && (uMsgLen > 0u)))
    return DM_INVALID;
  kdf__hmac_prepare_pads(pu8Key, uKeyLen, &stIpad, &stOpad);
  kdf__hmac_with_pads(&stIpad, &stOpad, pu8Msg, uMsgLen, NULL, 0u, au8Out);
  dm_crypto_zero(&stIpad, sizeof(stIpad));
  dm_crypto_zero(&stOpad, sizeof(stOpad));
  return DM_OK;
}

int gate_kdf_pbkdf2_sha256(dm_in const uint8 *pu8Pass, dm_in size_t uPassLen,
                           dm_in const uint8 *pu8Salt, dm_in size_t uSaltLen, dm_in uint32 u32Iters,
                           dm_out uint8 *pu8Out, dm_in size_t uOutLen)
{
  dm_sha256_ctx_t stIpad;
  dm_sha256_ctx_t stOpad;
  uint8 au8U[DM_SHA256_DIGEST_SIZE];
  uint8 au8T[DM_SHA256_DIGEST_SIZE];
  uint8 au8BeIdx[4];
  size_t uWritten = 0u;
  uint32 u32Block = 1u;

  if ((NULL == pu8Out) || (0u == uOutLen) || (0u == u32Iters) ||
      ((NULL == pu8Pass) && (uPassLen > 0u)) || ((NULL == pu8Salt) && (uSaltLen > 0u)))
    return DM_INVALID;
  kdf__hmac_prepare_pads(pu8Pass, uPassLen, &stIpad, &stOpad);
  while (uWritten < uOutLen)
  {
    uint32 u32Iter = 1u;
    size_t uTake = uOutLen - uWritten;

    au8BeIdx[0] = (uint8)((u32Block >> 24u) & 0xFFu);
    au8BeIdx[1] = (uint8)((u32Block >> 16u) & 0xFFu);
    au8BeIdx[2] = (uint8)((u32Block >> 8u) & 0xFFu);
    au8BeIdx[3] = (uint8)(u32Block & 0xFFu);
    kdf__hmac_with_pads(&stIpad, &stOpad, pu8Salt, uSaltLen, au8BeIdx, sizeof(au8BeIdx), au8U);
    memcpy(au8T, au8U, sizeof(au8T));
    for (u32Iter = 1u; u32Iter < u32Iters; u32Iter++)
    {
      uint32 u32J = 0u;
      kdf__hmac_with_pads(&stIpad, &stOpad, au8U, sizeof(au8U), NULL, 0u, au8U);
      for (u32J = 0u; u32J < DM_SHA256_DIGEST_SIZE; u32J++)
        au8T[u32J] ^= au8U[u32J];
    }
    uTake = (uTake > DM_SHA256_DIGEST_SIZE) ? DM_SHA256_DIGEST_SIZE : uTake;
    memcpy(pu8Out + uWritten, au8T, uTake);
    uWritten += uTake;
    u32Block++;
  }
  dm_crypto_zero(au8U, sizeof(au8U));
  dm_crypto_zero(au8T, sizeof(au8T));
  dm_crypto_zero(&stIpad, sizeof(stIpad));
  dm_crypto_zero(&stOpad, sizeof(stOpad));
  return DM_OK;
}

int gate_kdf_derive_root_kek(dm_in const char *pcPassphrase, dm_in const uint8 au8Salt[32],
                             dm_in uint32 u32Iters,
                             dm_out uint8 au8KekOut[DM_CRYPTO_AES256_KEY_LEN])
{
  uint32 u32EffIters = (0u == u32Iters) ? BF_GATE_PBKDF2_MIN_ITERS : u32Iters;

  if ((NULL == pcPassphrase) || ('\0' == pcPassphrase[0]) || (NULL == au8Salt) ||
      (NULL == au8KekOut) || (u32EffIters < BF_GATE_PBKDF2_MIN_ITERS))
    return DM_INVALID;
  return gate_kdf_pbkdf2_sha256((const uint8 *)pcPassphrase, strlen(pcPassphrase), au8Salt, 32u,
                                u32EffIters, au8KekOut, DM_CRYPTO_AES256_KEY_LEN);
}

bool_t gate_kdf_verify_passphrase(dm_in const char *pcPassphrase, dm_in const uint8 au8Salt[16],
                                  dm_in uint32 u32Iters,
                                  dm_in const uint8 au8Expected[DM_SHA256_DIGEST_SIZE])
{
  uint8 au8Derived[DM_SHA256_DIGEST_SIZE];
  bool_t bOk = DM_FALSE;

  if ((NULL == pcPassphrase) || ('\0' == pcPassphrase[0]) || (NULL == au8Salt) ||
      (NULL == au8Expected) || (0u == u32Iters))
    return DM_FALSE;
  memset(au8Derived, 0, sizeof(au8Derived));
  if (DM_OK == gate_kdf_pbkdf2_sha256((const uint8 *)pcPassphrase, strlen(pcPassphrase), au8Salt,
                                      16u, u32Iters, au8Derived, sizeof(au8Derived)))
    bOk = dm_crypto_const_eq(au8Derived, au8Expected, sizeof(au8Derived));
  dm_crypto_zero(au8Derived, sizeof(au8Derived));
  return bOk;
}
