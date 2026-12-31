/**
 ******************************************************************************
 * @file    bf_biz_cluster_account.c
 * @brief   B5 账号入组（6421 敏感帧）、配对二维码、头像限额校验、白名单撤销、
 *          远控总开关与项目同步策略实现。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.cluster.account"

#include "bf_biz_account_reg.h"
#include "bf_biz_cluster_priv.h"
#include "biz/tool/bf_biz_tool.h"
#include "svc/remote/bf_svc_remote.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <stdio.h>
#include <string.h>

extern bool_t gate_acct_vault_is_unlocked(void);
extern int gate_acct_vault_set_active_group_ref(const char *pcGroupRef);
extern int gate_acct_vault_get_active_group_ref(char *pcOut, size_t uCap);
extern void gate_acct_vault_revoke_all_on_switch(const char *pcReason);

/* BF-836: Never persist plaintext group_key_ref into SQLite dev_account_state */
static int bf__cluster_submit_save_account_no_secret(void)
{
  char acKeepRef[sizeof(g_stCluster.stAccount.acGroupKeyRef)];
  int iRc = DM_OK;

  bf_str_copy(acKeepRef, sizeof(acKeepRef), g_stCluster.stAccount.acGroupKeyRef);
  dm_crypto_zero(g_stCluster.stAccount.acGroupKeyRef, sizeof(g_stCluster.stAccount.acGroupKeyRef));
  iRc = bf__cluster_submit_save_account();
  bf_str_copy(g_stCluster.stAccount.acGroupKeyRef, sizeof(g_stCluster.stAccount.acGroupKeyRef),
              acKeepRef);
  dm_crypto_zero(acKeepRef, sizeof(acKeepRef));
  return iRc;
}

/* ========================================================================== */
/* 账号入组（6421 敏感帧）、二维码配对、头像校验、白名单、远控与同步策略       */
/* ========================================================================== */

int bf_cluster_issue_qr(dm_out bf_cluster_qr_st *pstOut)
{
  uint8 au8Tok[16];
  char acTokHex[33];
  char acAcctEnc[384];
  char acUnsigned[640];
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
  char acSigHex[129];
  int64 i64Now = bf__cluster_now_wall_ms();
  int64 i64Exp = i64Now + BF_CLUSTER_QR_TTL_MS;
  int iN = 0;
  int iRc = DM_OK;

  memset(au8Tok, 0, sizeof(au8Tok));
  memset(acTokHex, 0, sizeof(acTokHex));
  memset(acAcctEnc, 0, sizeof(acAcctEnc));
  memset(acUnsigned, 0, sizeof(acUnsigned));
  memset(au8Sig, 0, sizeof(au8Sig));
  memset(acSigHex, 0, sizeof(acSigHex));

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  if ((DM_TRUE != g_stCluster.stAccount.bEnrolled) || (DM_TRUE != g_stCluster.bHasLocalKey))
  {
    return DM_LINK_ERR_STATE;
  }
  iRc = bf__cluster_url_encode(g_stCluster.stAccount.acAccountName, acAcctEnc, sizeof(acAcctEnc));
  if (DM_OK != iRc)
  {
    goto cleanup;
  }
  if (DM_OK != dm_crypto_random(au8Tok, sizeof(au8Tok)))
  {
    iRc = DM_FAILD;
    goto cleanup;
  }
  bf__cluster_hex_encode(au8Tok, sizeof(au8Tok), acTokHex);
  iN = snprintf(acUnsigned, sizeof(acUnsigned),
                "botflow://account-pair?account=%s&group=%s&token=%s&exp=%lld", acAcctEnc,
                g_stCluster.stAccount.acGroupKeyRef, acTokHex, (long long)i64Exp);
  if ((iN < 0) || ((size_t)iN >= sizeof(acUnsigned)))
  {
    iRc = DM_OVERFLOW;
    goto cleanup;
  }
  if (DM_OK != dm_crypto_ed25519_sign(g_stCluster.au8LocalEdPriv, (const uint8 *)acUnsigned,
                                      (size_t)iN, au8Sig))
  {
    iRc = DM_FAILD;
    goto cleanup;
  }
  bf__cluster_hex_encode(au8Sig, sizeof(au8Sig), acSigHex);

  memset(pstOut, 0, sizeof(*pstOut));
  iN = snprintf(pstOut->acQrUri, sizeof(pstOut->acQrUri), "%s&sig=%s", acUnsigned, acSigHex);
  if ((iN < 0) || ((size_t)iN >= sizeof(pstOut->acQrUri)))
  {
    iRc = DM_OVERFLOW;
    goto cleanup;
  }
  bf_str_copy(pstOut->acTokenHex, sizeof(pstOut->acTokenHex), acTokHex);
  pstOut->i64IssuedMs = i64Now;
  pstOut->i64ExpiresMs = i64Exp;
  iRc = DM_OK;

cleanup:
  dm_crypto_zero(au8Tok, sizeof(au8Tok));
  dm_crypto_zero(acTokHex, sizeof(acTokHex));
  dm_crypto_zero(acUnsigned, sizeof(acUnsigned));
  dm_crypto_zero(au8Sig, sizeof(au8Sig));
  dm_crypto_zero(acSigHex, sizeof(acSigHex));
  return iRc;
}

int bf_cluster_verify_qr(dm_in const char *pcQrUri, dm_in int64 i64NowMs)
{
  static const char s_acPrefix[] = "botflow://account-pair?";
  const char *pcSigParam = NULL;
  const char *pcExpParam = NULL;
  const char *pcEnd = NULL;
  int64 i64Exp = 0;
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
  size_t uUnsignedLen = 0u;

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pcQrUri) ||
      (DM_TRUE != g_stCluster.bHasLocalKey))
  {
    return DM_INVALID;
  }
  if (0 != strncmp(pcQrUri, s_acPrefix, sizeof(s_acPrefix) - 1u))
  {
    return DM_INVALID;
  }
  pcSigParam = strstr(pcQrUri, "&sig=");
  pcExpParam = strstr(pcQrUri, "&exp=");
  if ((NULL == pcSigParam) || (NULL == pcExpParam) || (pcExpParam > pcSigParam))
  {
    return DM_INVALID;
  }
  uUnsignedLen = (size_t)(pcSigParam - pcQrUri);
  if (DM_OK != bf__cluster_hex_decode(pcSigParam + 5, au8Sig, sizeof(au8Sig)))
  {
    return DM_CRYPTO_AUTH;
  }
  if (DM_OK != dm_crypto_ed25519_verify(g_stCluster.au8LocalEdPub, (const uint8 *)pcQrUri,
                                        uUnsignedLen, au8Sig))
  {
    return DM_CRYPTO_AUTH;
  }
  pcEnd = pcExpParam + 5;
  while ((*pcEnd >= '0') && (*pcEnd <= '9'))
  {
    i64Exp = (i64Exp * 10LL) + (int64)(*pcEnd - '0');
    pcEnd++;
  }
  if ((i64Exp <= 0) || (i64NowMs > i64Exp))
  {
    return DM_TIMEOUT;
  }
  return DM_OK;
}

int bf_cluster_get_local_ed25519_pub_hex(dm_out char *pcHexOut, dm_in size_t uCap)
{
  if ((NULL == pcHexOut) || (uCap < (DM_CRYPTO_ED25519_PUB_LEN * 2u + 1u)))
    return DM_INVALID;
  pcHexOut[0] = '\0';
  if ((DM_TRUE != g_stCluster.bInited) || (DM_TRUE != g_stCluster.bHasLocalKey))
    return DM_LINK_ERR_STATE;
  bf__cluster_hex_encode(g_stCluster.au8LocalEdPub, sizeof(g_stCluster.au8LocalEdPub), pcHexOut);
  return DM_OK;
}

static bool_t bf__cluster_ct_str_eq(dm_in const char *pcA, dm_in const char *pcB)
{
  size_t uLa = (NULL != pcA) ? strlen(pcA) : 0u;
  size_t uLb = (NULL != pcB) ? strlen(pcB) : 0u;
  uint8 u8Diff = (uLa == uLb) ? 0u : 1u;
  for (size_t uI = 0u; (uI < uLa) && (uI < uLb); uI++)
    u8Diff |= (uint8)(pcA[uI] ^ pcB[uI]);
  return (0u == u8Diff) ? DM_TRUE : DM_FALSE;
}

static int bf__cluster_consume_qr_join(dm_in const char *pcQrUri)
{
  const char *pcTok = NULL, *pcEnd = NULL;
  char acTok[64];
  size_t uTokLen = 0u;
  int iRc = DM_OK;

  if ((NULL == pcQrUri) || ('\0' == pcQrUri[0]))
    return DM_INVALID;
  if (DM_OK != (iRc = bf_cluster_verify_qr(pcQrUri, bf__cluster_now_wall_ms())))
    return iRc;
  pcTok = strstr(pcQrUri, "&token=");
  if (NULL == pcTok)
    pcTok = strstr(pcQrUri, "?token=");
  if (NULL == pcTok)
    return DM_INVALID;
  pcTok += 7;
  pcEnd = strchr(pcTok, '&');
  uTokLen = (NULL != pcEnd) ? (size_t)(pcEnd - pcTok) : strlen(pcTok);
  if ((0u == uTokLen) || (uTokLen >= sizeof(acTok)))
    return DM_INVALID;
  memcpy(acTok, pcTok, uTokLen);
  acTok[uTokLen] = '\0';
  for (uint32 u32I = 0u; u32I < BF__CLUSTER_NONCE_RING_MAX; u32I++)
  {
    if ((DM_TRUE == g_stCluster.astNonceRing[u32I].bUsed) &&
        (0 == strcmp(g_stCluster.astNonceRing[u32I].acOriginDeviceID, "__qr_tok__")) &&
        (0 == strcmp(g_stCluster.astNonceRing[u32I].acNonce, acTok)))
    {
      dm_crypto_zero(acTok, sizeof(acTok));
      return DM_PERM;
    }
  }
  uint32 u32Pos = g_stCluster.u32NonceRingHead % BF__CLUSTER_NONCE_RING_MAX;
  g_stCluster.astNonceRing[u32Pos].bUsed = DM_TRUE;
  bf_str_copy(g_stCluster.astNonceRing[u32Pos].acOriginDeviceID,
              sizeof(g_stCluster.astNonceRing[u32Pos].acOriginDeviceID), "__qr_tok__");
  bf_str_copy(g_stCluster.astNonceRing[u32Pos].acNonce,
              sizeof(g_stCluster.astNonceRing[u32Pos].acNonce), acTok);
  g_stCluster.u32NonceRingHead = (u32Pos + 1u) % BF__CLUSTER_NONCE_RING_MAX;
  dm_crypto_zero(acTok, sizeof(acTok));
  return DM_OK;
}

int bf_cluster_enroll_verify_client(dm_in uint8 u8FrameFlags, dm_io char *pcReqJson,
                                    dm_in size_t uLen, dm_out char *pcAccountOut,
                                    dm_in size_t uAcctCap, dm_out char *pcPubHexOut,
                                    dm_in size_t uPubCap)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcAction = NULL;
  int iErr = DM_OK, iRc = DM_PERM;

  if ((NULL != pcAccountOut) && (uAcctCap > 0u))
    pcAccountOut[0] = '\0';
  if ((NULL != pcPubHexOut) && (uPubCap > 0u))
    pcPubHexOut[0] = '\0';
  if (DM_TRUE != g_stCluster.bInited)
  {
    iRc = DM_LINK_ERR_STATE;
    goto cleanup;
  }
  if (0u == (u8FrameFlags & DM_FRAME_F_SENSITIVE))
  {
    iRc = BF_SEC_E_SENSITIVE_REQUIRED;
    goto cleanup;
  }
  if ((NULL == pcReqJson) || (0u == uLen))
  {
    iRc = DM_INVALID;
    goto cleanup;
  }
  pstDoc = dm_json_read_sensitive(pcReqJson, uLen, 16384u, &iErr);
  if (NULL == pstDoc)
  {
    iRc = (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
    goto cleanup;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcAction = dm_json_str(pstRoot, "/action", "");

  if (0 == strcmp(pcAction, "login"))
  {
    const char *pcAcct = dm_json_str(pstRoot, "/account_name", "");
    const char *pcPass = dm_json_str(pstRoot, "/passphrase", "");
    uint8 au8Digest[DM_SHA256_DIGEST_SIZE];
    char acHashHex[DM_SHA256_HEX_SIZE], acCandRef[sizeof(g_stCluster.stAccount.acGroupKeyRef)];
    dm_crypto_hkdf_opt_st stHkdf;
    memset(au8Digest, 0, sizeof(au8Digest));
    memset(acHashHex, 0, sizeof(acHashHex));
    memset(acCandRef, 0, sizeof(acCandRef));
    memset(&stHkdf, 0, sizeof(stHkdf));
    if (DM_TRUE != g_stCluster.stAccount.bEnrolled)
    {
      iRc = DM_NOT_FOUND;
    }
    else if (('\0' == pcAcct[0]) || ('\0' == pcPass[0]))
    {
      iRc = DM_INVALID;
    }
    else if (DM_FALSE == bf__cluster_ct_str_eq(pcAcct, g_stCluster.stAccount.acAccountName))
    {
      iRc = DM_PERM;
    }
    else
    {
      stHkdf.pu8Ikm = (const uint8 *)pcPass;
      stHkdf.uIkmLen = strlen(pcPass);
      stHkdf.pu8Salt = (const uint8 *)pcAcct;
      stHkdf.uSaltLen = strlen(pcAcct);
      stHkdf.pu8Info = (const uint8 *)BF__CLUSTER_QR_SIGN_INFO;
      stHkdf.uInfoLen = strlen(BF__CLUSTER_QR_SIGN_INFO);
      if (DM_OK == (iRc = dm_crypto_hkdf_sha256(&stHkdf, au8Digest, sizeof(au8Digest))))
      {
        (void)dm_sha256_to_hex(au8Digest, acHashHex, sizeof(acHashHex));
        (void)snprintf(acCandRef, sizeof(acCandRef), "grp_%.24s", acHashHex);
        iRc = (DM_TRUE == bf__cluster_ct_str_eq(acCandRef, g_stCluster.stAccount.acGroupKeyRef))
                  ? DM_OK
                  : BF_SEC_E_BAD_TOKEN;
      }
    }
    dm_crypto_zero(au8Digest, sizeof(au8Digest));
    dm_crypto_zero(acHashHex, sizeof(acHashHex));
    dm_crypto_zero(acCandRef, sizeof(acCandRef));
  }
  else if (0 == strcmp(pcAction, "join_qr"))
    iRc = bf__cluster_consume_qr_join(dm_json_str(pstRoot, "/qr_uri", ""));
  else
    iRc = DM_PERM;

  if (DM_OK == iRc)
  {
    if ((NULL != pcAccountOut) && (uAcctCap > 0u))
      bf_str_copy(pcAccountOut, uAcctCap, g_stCluster.stAccount.acAccountName);
    if ((NULL != pcPubHexOut) && (uPubCap > 0u))
      (void)bf_cluster_get_local_ed25519_pub_hex(pcPubHexOut, uPubCap);
  }
cleanup:
  if (NULL != pstDoc)
    dm_json_doc_free(pstDoc);
  if ((NULL != pcReqJson) && (uLen > 0u))
    dm_crypto_zero(pcReqJson, uLen);
  return iRc;
}

static void bf__cluster_sync_reg_meta(dm_in bool_t bEnrolled)
{
  char acTag[40];
  char acPrefix[BF_ACCT_TAG_PREFIX_CAP];

  if (DM_TRUE != bf_acct_reg_has_active_root())
  {
    return;
  }
  memset(acTag, 0, sizeof(acTag));
  memset(acPrefix, 0, sizeof(acPrefix));
  if ((DM_TRUE == bEnrolled) && (DM_OK == bf_cluster_lan_group_tag_get(acTag, sizeof(acTag))))
  {
    (void)snprintf(acPrefix, sizeof(acPrefix), "%.8s", acTag);
  }
  (void)bf_acct_reg_update_active_meta(
      NULL, NULL, (DM_TRUE == bEnrolled) ? g_stCluster.stAccount.acAccountName : NULL, acPrefix,
      (DM_TRUE == bEnrolled) ? 1 : 0, NULL);
}

int bf_cluster_account_vault_sync_on_unlock(void)
{
  char acVaultRef[sizeof(g_stCluster.stAccount.acGroupKeyRef)];
  int iRc = DM_OK;

  if (DM_TRUE != g_stCluster.bInited)
  {
    return DM_LINK_ERR_STATE;
  }
  if (DM_FALSE == gate_acct_vault_is_unlocked())
  {
    return BF_SEC_E_VAULT_LOCKED;
  }
  if ('\0' != g_stCluster.stAccount.acGroupKeyRef[0])
  {
    iRc = gate_acct_vault_set_active_group_ref(g_stCluster.stAccount.acGroupKeyRef);
    if (DM_OK == iRc)
    {
      (void)bf__cluster_submit_save_account_no_secret();
      bf__cluster_sync_reg_meta(g_stCluster.stAccount.bEnrolled);
    }
    return iRc;
  }
  if (DM_TRUE == g_stCluster.stAccount.bEnrolled)
  {
    memset(acVaultRef, 0, sizeof(acVaultRef));
    iRc = gate_acct_vault_get_active_group_ref(acVaultRef, sizeof(acVaultRef));
    if (DM_OK == iRc)
    {
      bf_str_copy(g_stCluster.stAccount.acGroupKeyRef, sizeof(g_stCluster.stAccount.acGroupKeyRef),
                  acVaultRef);
      bf__cluster_sync_reg_meta(DM_TRUE);
      bf_cluster_lan_beacon_poke();
      bf_cluster_scan_known_peers();
    }
    dm_crypto_zero(acVaultRef, sizeof(acVaultRef));
    return iRc;
  }
  return DM_OK;
}

static int bf__cluster_enroll_login(dm_in const dm_json_val_t *pstRoot)
{
  const char *pcAcct = dm_json_str(pstRoot, "/account_name", "");
  const char *pcPass = dm_json_str(pstRoot, "/passphrase", "");
  uint8 au8Digest[DM_SHA256_DIGEST_SIZE];
  char acHashHex[DM_SHA256_HEX_SIZE];
  dm_crypto_hkdf_opt_st stHkdf;
  int64 i64Now = bf__cluster_now_wall_ms();
  int iRc = DM_OK;

  memset(au8Digest, 0, sizeof(au8Digest));
  memset(acHashHex, 0, sizeof(acHashHex));
  if (('\0' == pcAcct[0]) || ('\0' == pcPass[0]))
  {
    iRc = DM_INVALID;
  }
  else if ((DM_TRUE == g_stCluster.stAccount.bEnrolled) &&
           ('\0' != g_stCluster.stAccount.acAccountName[0]) &&
           (0 != strcmp(g_stCluster.stAccount.acAccountName, pcAcct)))
  {
    /* BF-836: Prevent in-place login overwrite across distinct accounts */
    iRc = DM_EXISTS;
  }
  else
  {
    memset(&stHkdf, 0, sizeof(stHkdf));
    stHkdf.pu8Ikm = (const uint8 *)pcPass;
    stHkdf.uIkmLen = strlen(pcPass);
    stHkdf.pu8Salt = (const uint8 *)pcAcct;
    stHkdf.uSaltLen = strlen(pcAcct);
    stHkdf.pu8Info = (const uint8 *)BF__CLUSTER_QR_SIGN_INFO;
    stHkdf.uInfoLen = strlen(BF__CLUSTER_QR_SIGN_INFO);

    iRc = dm_crypto_hkdf_sha256(&stHkdf, au8Digest, sizeof(au8Digest));
    if (DM_OK == iRc)
    {
      (void)dm_sha256_to_hex(au8Digest, acHashHex, sizeof(acHashHex));
      bf_str_copy(g_stCluster.stAccount.acAccountName, sizeof(g_stCluster.stAccount.acAccountName),
                  pcAcct);
      (void)snprintf(g_stCluster.stAccount.acGroupKeyRef,
                     sizeof(g_stCluster.stAccount.acGroupKeyRef), "grp_%.24s", acHashHex);
      g_stCluster.stAccount.bEnrolled = DM_TRUE;
      g_stCluster.stAccount.i64EnrolledMs = i64Now;
      g_stCluster.stAccount.i64UpdatedMs = i64Now;
      if (DM_TRUE == gate_acct_vault_is_unlocked())
      {
        (void)gate_acct_vault_set_active_group_ref(g_stCluster.stAccount.acGroupKeyRef);
      }
      (void)bf__cluster_submit_save_account_no_secret();
      bf__cluster_sync_reg_meta(DM_TRUE);
      bf_cluster_lan_beacon_poke();
    }
  }
  dm_crypto_zero(au8Digest, sizeof(au8Digest));
  dm_crypto_zero(acHashHex, sizeof(acHashHex));
  return iRc;
}

static int bf__cluster_enroll_logout(dm_in const dm_json_val_t *pstRoot)
{
  const char *pcDev = dm_json_str(pstRoot, "/device_id", "");
  const char *pcTok = dm_json_str(pstRoot, "/session_token", "");

  if ('\0' != pcDev[0])
    return bf_cluster_allowlist_revoke(pcDev);
  if ('\0' != pcTok[0])
    return bf_cluster_session_token_revoke_by_token(pcTok);

  g_stCluster.stAccount.bEnrolled = DM_FALSE;
  dm_crypto_zero(g_stCluster.stAccount.acGroupKeyRef, sizeof(g_stCluster.stAccount.acGroupKeyRef));
  g_stCluster.stAccount.i64UpdatedMs = bf__cluster_now_wall_ms();
  if (DM_TRUE == gate_acct_vault_is_unlocked())
  {
    (void)gate_acct_vault_set_active_group_ref("");
  }
  (void)bf__cluster_submit_save_account_no_secret();
  bf__cluster_sync_reg_meta(DM_FALSE);
  bf__cluster_token_revoke_all();
  gate_acct_vault_revoke_all_on_switch("account_logout");
  (void)bf_svc_remote_disconnect_all("account_logout");
  bf_cluster_sync_quiesce_for_switch();
  bf__cluster_emit_event(BF_CLUSTER_TOPIC_DEV, "account_logged_out",
                         "{\"event\":\"account_logged_out\",\"enrolled\":false}");
  return DM_OK;
}

int bf_cluster_enroll_rpc(dm_in uint8 u8FrameFlags, dm_io char *pcReqJson, dm_in size_t uLen,
                          dm_out bf_cluster_qr_st *pstQrOut)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcAction = NULL;
  int iErr = DM_OK;
  int iRc = DM_OK;

  if (DM_TRUE != g_stCluster.bInited)
  {
    iRc = DM_LINK_ERR_STATE;
    goto cleanup;
  }
  /* BF-ARCH-06 & P0-3: "dev.cluster.enroll" 缺 0x04 敏感帧先擦零入参明文再拒收 */
  if (0u == (u8FrameFlags & DM_FRAME_F_SENSITIVE))
  {
    iRc = BF_SEC_E_SENSITIVE_REQUIRED;
    goto cleanup;
  }
  if ((NULL == pcReqJson) || (0u == uLen))
  {
    iRc = DM_INVALID;
    goto cleanup;
  }
  pstDoc = dm_json_read_sensitive(pcReqJson, uLen, 16384u, &iErr);
  if (NULL == pstDoc)
  {
    iRc = (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
    goto cleanup;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcAction = dm_json_str(pstRoot, "/action", "");

  if (0 == strcmp(pcAction, "login"))
    iRc = bf__cluster_enroll_login(pstRoot);
  else if (0 == strcmp(pcAction, "logout"))
    iRc = bf__cluster_enroll_logout(pstRoot);
  else if (0 == strcmp(pcAction, "issue_qr"))
    iRc = bf_cluster_issue_qr(pstQrOut);
  else if (0 == strcmp(pcAction, "join_qr"))
  {
    const char *pcQrUri = dm_json_str(pstRoot, "/qr_uri", "");
    iRc = bf__cluster_consume_qr_join(pcQrUri);
    if ((DM_OK == iRc) && ('\0' != g_stCluster.stAccount.acGroupKeyRef[0]))
    {
      if (DM_TRUE == gate_acct_vault_is_unlocked())
      {
        (void)gate_acct_vault_set_active_group_ref(g_stCluster.stAccount.acGroupKeyRef);
      }
      (void)bf__cluster_submit_save_account_no_secret();
    }
  }
  else if (0 == strcmp(pcAction, "revoke"))
    iRc = bf_cluster_allowlist_revoke(dm_json_str(pstRoot, "/device_id", ""));
  else if (0 == strcmp(pcAction, "remove_node"))
    iRc = bf_cluster_node_remove(dm_json_str(pstRoot, "/device_id", ""));
  else
    iRc = DM_INVALID;

cleanup:
  if (NULL != pstDoc)
  {
    dm_json_doc_free(pstDoc);
  }
  if ((NULL != pcReqJson) && (uLen > 0u))
  {
    dm_crypto_zero(pcReqJson, uLen);
  }
  return iRc;
}

int bf_cluster_account_get(dm_out bf_cluster_account_st *pstOut)
{
  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  *pstOut = g_stCluster.stAccount;
  return DM_OK;
}

int bf_cluster_avatar_set(dm_in const char *pcAvatarJson, dm_in size_t uLen)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcB64 = NULL;
  const char *pcPlush = NULL;
  char *pcCopy = NULL;
  int iErr = DM_OK;

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pcAvatarJson) || (0u == uLen))
  {
    return DM_INVALID;
  }
  if (uLen > BF_CLUSTER_AVATAR_JSON_MAX)
  {
    return DM_OVERFLOW;
  }
  pstDoc = dm_json_read(pcAvatarJson, uLen, BF_CLUSTER_AVATAR_JSON_MAX, &iErr);
  if (NULL == pstDoc)
  {
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcB64 = dm_json_str(pstRoot, "/base64", NULL);
  if (NULL == pcB64)
  {
    pcB64 = dm_json_str(pstRoot, "/data", NULL);
  }
  if ((NULL != pcB64) && (strlen(pcB64) > BF_CLUSTER_AVATAR_B64_MAX))
  {
    dm_json_doc_free(pstDoc);
    return DM_OVERFLOW;
  }
  pcPlush = dm_json_str(pstRoot, "/plush", NULL);
  if ((NULL != pcPlush) && (strlen(pcPlush) > BF_CLUSTER_AVATAR_PLUSH_MAX))
  {
    dm_json_doc_free(pstDoc);
    return DM_OVERFLOW;
  }
  {
    size_t uPlushSpan = 0u;
    if ((DM_TRUE == bf__cluster_json_top_val_len(pcAvatarJson, uLen, "plush", &uPlushSpan)) &&
        (uPlushSpan > BF_CLUSTER_AVATAR_PLUSH_MAX))
    {
      dm_json_doc_free(pstDoc);
      return DM_OVERFLOW;
    }
  }
  dm_json_doc_free(pstDoc);

  pcCopy = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcCopy)
  {
    return DM_ALLOC;
  }
  memcpy(pcCopy, pcAvatarJson, uLen);
  pcCopy[uLen] = '\0';
  if (NULL != g_stCluster.pcAvatarJson)
  {
    dm_free_tag(g_stCluster.pcAvatarJson);
  }
  g_stCluster.pcAvatarJson = pcCopy;
  g_stCluster.stAccount.u32AvatarJsonLen = (uint32)uLen;
  g_stCluster.stAccount.i64UpdatedMs = bf__cluster_now_wall_ms();
  (void)bf__cluster_submit_save_account_no_secret();
  (void)sync_notify_change("account_avatar", "account_avatar", NULL);
  return DM_OK;
}

static bool_t bf__cl_remote_is_takeover_allowed(void)
{
  return (DM_TRUE == g_stCluster.bInited) ? g_stCluster.stStatus.bAllowDesktopTakeover : DM_FALSE;
}

static void bf__cl_remote_on_cua_human_input(dm_in int64 i64NowMs, dm_in const char *pcReason)
{
  (void)bf_biz_tool_cua_on_human_input(i64NowMs, (NULL != pcReason) ? pcReason : "afar_remote");
}

static void bf__cl_remote_get_cua_status(dm_out bool_t *pbLeaseHeld,
                                         dm_out bool_t *pbTakeoverPaused,
                                         dm_out char *pcBorderState, dm_in size_t uBorderCap,
                                         dm_out uint32 *pu32PreemptCount)
{
  bf_cua_lease_st stLease;

  memset(&stLease, 0, sizeof(stLease));
  (void)bf_biz_tool_cua_lease_status(bf_now_utc_ms(), &stLease);
  if (NULL != pbLeaseHeld)
    *pbLeaseHeld = stLease.bHeld;
  if (NULL != pbTakeoverPaused)
    *pbTakeoverPaused = stLease.bTakeoverPaused;
  if ((NULL != pcBorderState) && (uBorderCap > 0u))
    bf_str_copy(pcBorderState, uBorderCap,
                ('\0' != stLease.acBorderState[0]) ? stLease.acBorderState : "none");
  if (NULL != pu32PreemptCount)
    *pu32PreemptCount = stLease.u32PreemptCount;
}

extern void bf_svc_sync_stream_set_afar_relay_cb(dm_in bf_sync_stream_rx_fn pfOnRx,
                                                 dm_io void *pvUser);

static bool_t bf__cl_strip_bare_ip(dm_in const char *pcAddr, dm_out char *pcOut, dm_in size_t uCap)
{
  const char *pcColon = NULL;
  size_t uLen = 0u;

  if ((NULL == pcAddr) || ('\0' == pcAddr[0]) || (NULL == pcOut) || (uCap < 2u))
    return DM_FALSE;
  pcOut[0] = '\0';
  if ('[' == pcAddr[0])
  {
    const char *pcEnd = strchr(pcAddr + 1, ']');
    if (NULL == pcEnd)
      return DM_FALSE;
    uLen = (size_t)(pcEnd - (pcAddr + 1));
    if ((0u == uLen) || (uLen >= uCap))
      return DM_FALSE;
    memcpy(pcOut, pcAddr + 1, uLen);
    pcOut[uLen] = '\0';
    return DM_TRUE;
  }
  pcColon = strrchr(pcAddr, ':');
  if ((NULL != pcColon) && (strchr(pcAddr, ':') == pcColon))
  {
    uLen = (size_t)(pcColon - pcAddr);
    if ((0u == uLen) || (uLen >= uCap))
      return DM_FALSE;
    memcpy(pcOut, pcAddr, uLen);
    pcOut[uLen] = '\0';
    return DM_TRUE;
  }
  bf_str_copy(pcOut, uCap, pcAddr);
  return DM_TRUE;
}

static bool_t bf__cl_is_tsnet_ipv4(dm_in const char *pcIp)
{
  unsigned uA = 0u;
  unsigned uB = 0u;
  unsigned uC = 0u;
  unsigned uD = 0u;
  char cTail = '\0';

  if (4 != sscanf(pcIp, "%u.%u.%u.%u%c", &uA, &uB, &uC, &uD, &cTail))
    return DM_FALSE;
  return ((100u == uA) && (uB >= 64u) && (uB <= 127u) && (uC <= 255u) && (uD <= 255u)) ? DM_TRUE
                                                                                       : DM_FALSE;
}

static bool_t bf__cl_is_loopback_or_linklocal(dm_in const char *pcIp)
{
  if ((NULL == pcIp) || ('\0' == pcIp[0]))
    return DM_TRUE;
  if ((0 == strcmp(pcIp, "localhost")) || (0 == strcmp(pcIp, "::1")) ||
      (0 == strcmp(pcIp, "0.0.0.0")) || (0 == strncmp(pcIp, "127.", 4u)) ||
      (0 == strncmp(pcIp, "169.254.", 8u)))
    return DM_TRUE;
  return DM_FALSE;
}

static uint32 bf__cl_remote_ip_rank(dm_in const char *pcIp, dm_in bool_t bPrimaryLan)
{
  uint32 u32Base = 0u;

  if (DM_TRUE == bf__cl_is_loopback_or_linklocal(pcIp))
    return 0u;
  if (DM_TRUE == bf__cl_is_tsnet_ipv4(pcIp))
    return (DM_TRUE == bPrimaryLan) ? 2u : 1u;
  u32Base = bf__cluster_lan_ip_rank(pcIp);
  if (u32Base >= 2u)
    return (DM_TRUE == bPrimaryLan) ? 4u : 3u;
  if (1u == u32Base)
    return (DM_TRUE == bPrimaryLan) ? 3u : 2u;
  return 0u;
}

static void bf__cl_remote_addr_insert(dm_io char aacAddrs[BF_REMOTE_HOST_ADDR_MAX][64],
                                      dm_io uint32 au32Ranks[BF_REMOTE_HOST_ADDR_MAX],
                                      dm_io uint32 *pu32Cnt, dm_in const char *pcIp,
                                      dm_in uint32 u32Rank)
{
  uint32 u32I = 0u;
  uint32 u32Pos = 0u;

  if ((0u == u32Rank) || (NULL == pcIp) || ('\0' == pcIp[0]))
    return;
  for (u32I = 0u; u32I < *pu32Cnt; u32I++)
  {
    if (0 == strcmp(aacAddrs[u32I], pcIp))
    {
      if (u32Rank > au32Ranks[u32I])
        au32Ranks[u32I] = u32Rank;
      return;
    }
  }
  u32Pos = *pu32Cnt;
  while ((u32Pos > 0u) && (au32Ranks[u32Pos - 1u] < u32Rank))
  {
    if (u32Pos < BF_REMOTE_HOST_ADDR_MAX)
    {
      bf_str_copy(aacAddrs[u32Pos], 64u, aacAddrs[u32Pos - 1u]);
      au32Ranks[u32Pos] = au32Ranks[u32Pos - 1u];
    }
    u32Pos--;
  }
  if (u32Pos < BF_REMOTE_HOST_ADDR_MAX)
  {
    bf_str_copy(aacAddrs[u32Pos], 64u, pcIp);
    au32Ranks[u32Pos] = u32Rank;
    if (*pu32Cnt < BF_REMOTE_HOST_ADDR_MAX)
      (*pu32Cnt)++;
  }
}

static void bf__cl_remote_get_host_meta(dm_out char *pcDevID, dm_in size_t uDevCap,
                                        dm_out char *pcHostOs, dm_in size_t uOsCap,
                                        dm_out char aacAddrs[BF_REMOTE_HOST_ADDR_MAX][64],
                                        dm_out uint32 *pu32AddrCount)
{
  const bf__cluster_node_slot_st *pstLocal = NULL;
  uint32 au32Ranks[BF_REMOTE_HOST_ADDR_MAX];
  uint32 u32Cnt = 0u;
  char acBare[64];

  memset(au32Ranks, 0, sizeof(au32Ranks));
  if ((NULL != pcDevID) && (uDevCap > 0u))
    bf_str_copy(pcDevID, uDevCap, g_stCluster.stStatus.acLocalDeviceID);
  if ((NULL != pcHostOs) && (uOsCap > 0u))
    pcHostOs[0] = '\0';
  pstLocal = bf__cluster_find_node(g_stCluster.stStatus.acLocalDeviceID);
  if (NULL != pstLocal)
  {
    if ((NULL != pcHostOs) && (uOsCap > 0u))
      bf_str_copy(pcHostOs, uOsCap, pstLocal->stNode.acOs);
    if ((NULL != aacAddrs) &&
        (DM_TRUE == bf__cl_strip_bare_ip(pstLocal->stNode.acAddrLan, acBare, sizeof(acBare))))
    {
      uint32 u32Rank = bf__cl_remote_ip_rank(acBare, DM_TRUE);
      bf__cl_remote_addr_insert(aacAddrs, au32Ranks, &u32Cnt, acBare, u32Rank);
    }
  }
  if (NULL != aacAddrs)
  {
    dm_interface_address_st *pstIfs = NULL;
    int iCount = 0;
    if ((0 == dm_interface_addresses(&pstIfs, &iCount)) && (NULL != pstIfs) && (iCount > 0))
    {
      for (int iIdx = 0; iIdx < iCount; iIdx++)
      {
        const uint8 *pu8Ip = NULL;
        if ((0 != pstIfs[iIdx].is_internal) ||
            (AF_INET != pstIfs[iIdx].address.address4.sin_family))
          continue;
        pu8Ip = (const uint8 *)&pstIfs[iIdx].address.address4.sin_addr;
        (void)snprintf(acBare, sizeof(acBare), "%u.%u.%u.%u", (unsigned)pu8Ip[0],
                       (unsigned)pu8Ip[1], (unsigned)pu8Ip[2], (unsigned)pu8Ip[3]);
        bf__cl_remote_addr_insert(aacAddrs, au32Ranks, &u32Cnt, acBare,
                                  bf__cl_remote_ip_rank(acBare, DM_FALSE));
      }
      dm_free_interface_addresses(pstIfs, iCount);
    }
  }
  if (NULL != pu32AddrCount)
    *pu32AddrCount = u32Cnt;
}

static int bf__cl_remote_send_relay_frame(dm_in const char *pcPeerID, dm_in const uint8 *pu8Payload,
                                          dm_in uint32 u32Len)
{
  return bf_svc_sync_stream_push_media(pcPeerID, BF_BLOB_SUB_AFAR_RELAY, pu8Payload, u32Len);
}

static bool_t bf__cl_remote_has_sync_peer(dm_in const char *pcPeerIDOpt)
{
  if ((NULL != pcPeerIDOpt) && ('\0' != pcPeerIDOpt[0]))
    return bf_svc_sync_is_direct_peer(pcPeerIDOpt);
  return bf_svc_sync_has_authed_peer(NULL);
}

static void bf__cl_remote_on_chan4_relay(dm_in const char *pcSrcPeerID, dm_in uint8 u8ChanID,
                                         dm_in uint16 u16SubOp, dm_in const uint8 *pu8Data,
                                         dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)u8ChanID;
  (void)pvUser;
  if (BF_BLOB_SUB_AFAR_RELAY == u16SubOp)
    (void)bf_svc_remote_relay_on_chan4_frame(pcSrcPeerID, pu8Data, u32Len);
}

void bf__cl_remote_bind_hooks(void)
{
  bf_remote_biz_hooks_st stRemHooks;

  memset(&stRemHooks, 0, sizeof(stRemHooks));
  stRemHooks.pfIsTakeoverAllowed = bf__cl_remote_is_takeover_allowed;
  stRemHooks.pfOnCuaHumanInput = bf__cl_remote_on_cua_human_input;
  stRemHooks.pfSetCuaTakeoverPaused = bf_biz_tool_cua_set_takeover_paused;
  stRemHooks.pfGetCuaStatus = bf__cl_remote_get_cua_status;
  stRemHooks.pfGetHostMeta = bf__cl_remote_get_host_meta;
  stRemHooks.pfSendRelayFrame = bf__cl_remote_send_relay_frame;
  stRemHooks.pfHasSyncPeer = bf__cl_remote_has_sync_peer;
  (void)bf_svc_remote_init();
  bf_svc_remote_set_hooks(&stRemHooks);
  bf_svc_sync_stream_set_afar_relay_cb(bf__cl_remote_on_chan4_relay, NULL);
}

int bf_cluster_remote_control_policy(dm_in uint32 u32CallerRole, dm_in const char *pcAction,
                                     dm_in bool_t bAllowDesktopTakeover,
                                     dm_out bf_cluster_remote_ctrl_resp_st *pstOut)
{
  uint32 u32Disc = 0u;

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pcAction))
  {
    return DM_INVALID;
  }
  if (NULL != pstOut)
  {
    memset(pstOut, 0, sizeof(*pstOut));
  }

  if (0 == strcmp(pcAction, "set"))
  {
    /* 安全红线：MOBILE 角色严禁远程修改本机远控总开关 */
    if (0u != (u32CallerRole & BF_CLUSTER_ROLE_MOBILE))
    {
      return DM_PERM;
    }
    g_stCluster.stStatus.bAllowDesktopTakeover = bAllowDesktopTakeover;
    g_stCluster.bAllowDesktopTakeoverExplicit = DM_TRUE;
    if (DM_FALSE == bAllowDesktopTakeover)
    {
      u32Disc += (uint32)bf_svc_remote_disconnect_all("policy_disabled");
    }
    (void)bf__cluster_submit_save_state();
  }
  else if (0 == strcmp(pcAction, "disconnect_all"))
  {
    if (NULL != g_stCluster.stOpt.pfDisconnectRemoteCtrl)
    {
      u32Disc = g_stCluster.stOpt.pfDisconnectRemoteCtrl(g_stCluster.stOpt.pvUser);
    }
    else
    {
      u32Disc = g_stCluster.u32ActiveRemoteSessions;
    }
    u32Disc += (uint32)bf_svc_remote_disconnect_all("policy_disconnect_all");
    g_stCluster.u32ActiveRemoteSessions = 0u;
  }
  else if (0 != strcmp(pcAction, "get"))
  {
    return DM_INVALID;
  }

  if (NULL != pstOut)
  {
    pstOut->bAllowDesktopTakeover = g_stCluster.stStatus.bAllowDesktopTakeover;
    pstOut->u32ActiveSessions = g_stCluster.u32ActiveRemoteSessions;
    pstOut->u32Disconnected = u32Disc;
  }
  return DM_OK;
}

int bf_cluster_sync_policy_set(dm_in const char *pcProjUID, dm_in bool_t bSyncEnabled)
{
  bf__cluster_sync_pol_slot_st *pstSlot = NULL;
  uint32 u32I = 0u;

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pcProjUID) || ('\0' == pcProjUID[0]))
  {
    return DM_INVALID;
  }
  for (u32I = 0u; u32I < BF_CLUSTER_SYNC_POLICY_MAX; u32I++)
  {
    if ((DM_TRUE == g_stCluster.astSyncPols[u32I].bUsed) &&
        (0 == strcmp(g_stCluster.astSyncPols[u32I].stPol.acProjUID, pcProjUID)))
    {
      pstSlot = &g_stCluster.astSyncPols[u32I];
      break;
    }
  }
  {
    bool_t bPrevEnabled = (NULL != pstSlot) ? pstSlot->stPol.bSyncEnabled : DM_TRUE;
    if (NULL == pstSlot)
    {
      for (u32I = 0u; u32I < BF_CLUSTER_SYNC_POLICY_MAX; u32I++)
      {
        if (DM_FALSE == g_stCluster.astSyncPols[u32I].bUsed)
        {
          pstSlot = &g_stCluster.astSyncPols[u32I];
          pstSlot->bUsed = DM_TRUE;
          bf_str_copy(pstSlot->stPol.acProjUID, sizeof(pstSlot->stPol.acProjUID), pcProjUID);
          bPrevEnabled = DM_TRUE;
          break;
        }
      }
    }
    if (NULL == pstSlot)
    {
      return DM_BUSY;
    }
    pstSlot->stPol.bSyncEnabled = bSyncEnabled;
    pstSlot->stPol.i64UpdatedMs = bf__cluster_now_wall_ms();
    (void)bf__cluster_submit_save_sync_pol(&pstSlot->stPol);
    (void)sync_notify_change("sync_policy", pcProjUID, NULL);
    bf__cluster_on_sync_policy_changed(pcProjUID, bPrevEnabled, bSyncEnabled);
  }
  return DM_OK;
}
