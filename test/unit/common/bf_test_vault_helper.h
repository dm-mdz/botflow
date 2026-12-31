/**
 ******************************************************************************
 * @file    bf_test_vault_helper.h
 * @brief   Test-only BFVA v2 ephemeral Root KEK + active account vault mount
 *          helper for legacy M4 vault unit tests (uses real production APIs,
 *          zero weakening of fail-closed BF_SEC_E_VAULT_LOCKED).
 ******************************************************************************
 */
#ifndef BF_TEST_VAULT_HELPER_H
#define BF_TEST_VAULT_HELPER_H

#include <dm.h>
#include <dm/crypto.h>
#include <stddef.h>

extern int gate_acct_vault_init(dm_in const char *pcRootDataDir);
extern void gate_acct_vault_fini(void);
extern int gate_acct_vault_unlock_kek(dm_in const uint8 au8Kek[DM_CRYPTO_AES256_KEY_LEN],
                                      dm_in uint16 u16Mode);
extern int gate_acct_vault_add(dm_in const char *pcAccountID, dm_in const uint8 au8GroupKey[32],
                               dm_in const char *pcRefreshKeyOpt,
                               dm_in const char *pcPassphraseOpt);
extern int gate_acct_vault_activate(dm_in const char *pcAccountID, dm_in const char *pcAcctDirOpt,
                                    dm_out uint8 au8GroupKeyOut[32], dm_out char *pcRefreshOut,
                                    dm_in size_t uRefreshCap);

#define BF_TEST_VAULT_ACCT_ID "acct_0000000000000001"

static inline int bf_test_vault_unlock(dm_in const char *pcDir)
{
  uint8 au8Kek[DM_CRYPTO_AES256_KEY_LEN];
  uint8 au8Grp[32];
  int iRc = DM_OK;

  if ((NULL == pcDir) || ('\0' == pcDir[0]))
    return DM_INVALID;
  iRc = dm_crypto_random(au8Kek, sizeof(au8Kek));
  if (DM_OK == iRc)
    iRc = dm_crypto_random(au8Grp, sizeof(au8Grp));
  if (DM_OK == iRc)
    iRc = gate_acct_vault_init(pcDir);
  if (DM_OK == iRc)
    iRc = gate_acct_vault_unlock_kek(au8Kek, 1u);
  if (DM_OK == iRc)
    iRc = gate_acct_vault_add(BF_TEST_VAULT_ACCT_ID, au8Grp, NULL, NULL);
  if (DM_OK == iRc)
    iRc = gate_acct_vault_activate(BF_TEST_VAULT_ACCT_ID, pcDir, NULL, NULL, 0u);
  dm_crypto_zero(au8Kek, sizeof(au8Kek));
  dm_crypto_zero(au8Grp, sizeof(au8Grp));
  return iRc;
}

static inline void bf_test_vault_fini(void)
{
  gate_acct_vault_fini();
}

#endif /* BF_TEST_VAULT_HELPER_H */
