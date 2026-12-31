/**
 ******************************************************************************
 * @file    bf_biz_cluster_token.c
 * @brief   BF-384 便携端持久化可吊销设备会话令牌（32B CSPRNG，库内仅存 SHA-256，
 *          常量时间比对，支持按 device_id / token 吊销，并接入 M3 集群同步）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.cluster.tok"

#include "bf_biz_cluster_priv.h"

#include <stdio.h>
#include <string.h>

#define BF__CL_TOK_RAW_BYTES 32u
#define BF__CL_TOK_HEX_LEN 64u
#define BF__CL_TOK_HEX_CAP 65u

static void bf__cl_tok_hash_hex(dm_in const char *pcToken,
                                dm_out char acHashHex[DM_SHA256_HEX_SIZE])
{
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];

  memset(acHashHex, 0, DM_SHA256_HEX_SIZE);
  if ((NULL == pcToken) || ('\0' == pcToken[0]))
  {
    return;
  }
  memset(au8Dig, 0, sizeof(au8Dig));
  (void)dm_sha256_buf(pcToken, strlen(pcToken), au8Dig);
  (void)dm_sha256_to_hex(au8Dig, acHashHex, DM_SHA256_HEX_SIZE);
  dm_crypto_zero(au8Dig, sizeof(au8Dig));
}

static bf__cluster_allow_slot_st *bf__cl_tok_alloc_slot(dm_in const char *pcDeviceID)
{
  bf__cluster_allow_slot_st *pstSlot = bf__cluster_find_allow(pcDeviceID);
  bf__cluster_allow_slot_st *pstEvict = NULL;
  uint32 u32I = 0u;

  if (NULL != pstSlot)
  {
    return pstSlot;
  }
  for (u32I = 0u; u32I < BF_CLUSTER_ALLOW_MAX; u32I++)
  {
    if (DM_FALSE == g_stCluster.astAllow[u32I].bUsed)
    {
      pstSlot = &g_stCluster.astAllow[u32I];
      memset(pstSlot, 0, sizeof(*pstSlot));
      pstSlot->bUsed = DM_TRUE;
      return pstSlot;
    }
    if ((BF_ALLOW_ST_REVOKED == g_stCluster.astAllow[u32I].stEnt.iRevoked) &&
        ((NULL == pstEvict) ||
         (g_stCluster.astAllow[u32I].stEnt.i64UpdatedMs < pstEvict->stEnt.i64UpdatedMs)))
    {
      pstEvict = &g_stCluster.astAllow[u32I];
    }
  }
  if (NULL != pstEvict)
  {
    memset(pstEvict, 0, sizeof(*pstEvict));
    pstEvict->bUsed = DM_TRUE;
    return pstEvict;
  }
  return NULL;
}

bool_t bf__cluster_copy_allow(dm_in const char *pcDeviceID, dm_out bf_cluster_allow_ent_st *pstOut)
{
  bf__cluster_allow_slot_st *pstSlot = NULL;
  bool_t bFound = DM_FALSE;

  if (NULL != pstOut)
  {
    memset(pstOut, 0, sizeof(*pstOut));
  }
  if ((DM_TRUE != g_stCluster.bInited) || (DM_TRUE != g_stCluster.bAllowLockInit) ||
      (NULL == pcDeviceID) || ('\0' == pcDeviceID[0]) || (NULL == pstOut))
  {
    return DM_FALSE;
  }
  dm_mutex_lock(&g_stCluster.stAllowLock);
  pstSlot = bf__cluster_find_allow(pcDeviceID);
  if (NULL != pstSlot)
  {
    *pstOut = pstSlot->stEnt;
    dm_crypto_zero(pstOut->acSessionTokenHash, sizeof(pstOut->acSessionTokenHash));
    bFound = DM_TRUE;
  }
  dm_mutex_unlock(&g_stCluster.stAllowLock);
  return bFound;
}

int bf_cluster_allowlist_add(dm_in const bf_cluster_allow_ent_st *pstEnt)
{
  bf__cluster_allow_slot_st *pstSlot = NULL;
  bf_cluster_allow_ent_st stCopy;
  char acKeepHash[sizeof(pstEnt->acSessionTokenHash)];
  bool_t bExisted = DM_FALSE;
  uint8 au8Tmp[32];
  uint32 u32I = 0u;
  int64 i64Now = bf__cluster_now_wall_ms();

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pstEnt) || ('\0' == pstEnt->acDeviceID[0]))
  {
    return DM_INVALID;
  }
  if (DM_OK != bf__cluster_hex_decode(pstEnt->acEd25519PubHex, au8Tmp, sizeof(au8Tmp)))
  {
    return DM_INVALID;
  }
  if (('\0' != pstEnt->acX25519PubHex[0]) &&
      (DM_OK != bf__cluster_hex_decode(pstEnt->acX25519PubHex, au8Tmp, sizeof(au8Tmp))))
  {
    return DM_INVALID;
  }

  memset(&stCopy, 0, sizeof(stCopy));
  memset(acKeepHash, 0, sizeof(acKeepHash));
  dm_mutex_lock(&g_stCluster.stAllowLock);
  pstSlot = bf__cluster_find_allow(pstEnt->acDeviceID);
  if (NULL != pstSlot)
  {
    bExisted = DM_TRUE;
    if (('\0' == pstEnt->acSessionTokenHash[0]) && ('\0' != pstSlot->stEnt.acSessionTokenHash[0]))
    {
      bf_str_copy(acKeepHash, sizeof(acKeepHash), pstSlot->stEnt.acSessionTokenHash);
    }
  }
  else
  {
    for (u32I = 0u; u32I < BF_CLUSTER_ALLOW_MAX; u32I++)
    {
      if (DM_FALSE == g_stCluster.astAllow[u32I].bUsed)
      {
        pstSlot = &g_stCluster.astAllow[u32I];
        pstSlot->bUsed = DM_TRUE;
        break;
      }
    }
  }
  if (NULL == pstSlot)
  {
    dm_mutex_unlock(&g_stCluster.stAllowLock);
    return DM_BUSY;
  }
  pstSlot->stEnt = *pstEnt;
  if ((DM_TRUE == bExisted) && ('\0' != acKeepHash[0]))
  {
    bf_str_copy(pstSlot->stEnt.acSessionTokenHash, sizeof(pstSlot->stEnt.acSessionTokenHash),
                acKeepHash);
    dm_crypto_zero(acKeepHash, sizeof(acKeepHash));
  }
  if (0 == pstSlot->stEnt.i64EnrolledMs)
  {
    pstSlot->stEnt.i64EnrolledMs = i64Now;
  }
  pstSlot->stEnt.i64UpdatedMs = i64Now;
  stCopy = pstSlot->stEnt;
  dm_mutex_unlock(&g_stCluster.stAllowLock);

  (void)bf__cluster_submit_save_allow(&stCopy);
  (void)sync_notify_change("allowlist", stCopy.acDeviceID, NULL);
  dm_crypto_zero(&stCopy, sizeof(stCopy));
  return DM_OK;
}

int bf_cluster_allowlist_revoke(dm_in const char *pcDeviceID)
{
  bf__cluster_allow_slot_st *pstSlot = NULL;
  bf_cluster_allow_ent_st stCopy;
  dm_json_mut_doc_t *pstDoc = NULL;

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pcDeviceID) || ('\0' == pcDeviceID[0]))
  {
    return DM_INVALID;
  }
  memset(&stCopy, 0, sizeof(stCopy));
  dm_mutex_lock(&g_stCluster.stAllowLock);
  pstSlot = bf__cluster_find_allow(pcDeviceID);
  if (NULL == pstSlot)
  {
    dm_mutex_unlock(&g_stCluster.stAllowLock);
    return DM_NOT_FOUND;
  }
  pstSlot->stEnt.iRevoked = BF_ALLOW_ST_REVOKED;
  pstSlot->u32ActiveConns = 0u;
  dm_crypto_zero(pstSlot->stEnt.acSessionTokenHash, sizeof(pstSlot->stEnt.acSessionTokenHash));
  pstSlot->stEnt.i64UpdatedMs = bf__cluster_now_wall_ms();
  stCopy = pstSlot->stEnt;
  dm_mutex_unlock(&g_stCluster.stAllowLock);

  (void)bf__cluster_submit_save_allow(&stCopy);
  (void)sync_notify_change("allowlist", pcDeviceID, NULL);
  dm_crypto_zero(&stCopy, sizeof(stCopy));

  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL != pstDoc)
  {
    dm_json_mut_val_t *pstObj = dm_json_mut_obj(pstDoc);
    dm_json_mut_set_root(pstDoc, pstObj);
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "device_id", pcDeviceID);
    (void)dm_json_mut_obj_add_bool(pstDoc, pstObj, "revoked", DM_TRUE);
    bf__cluster_emit_mut_doc(BF_CLUSTER_TOPIC_DEV, "allowlist_revoked", pstDoc);
  }
  return DM_OK;
}

int bf_cluster_allowlist_list(dm_out bf_cluster_allow_ent_st *pastOut, dm_in uint32 u32MaxOut,
                              dm_out uint32 *pu32OutCount)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pu32OutCount))
  {
    return DM_INVALID;
  }
  dm_mutex_lock(&g_stCluster.stAllowLock);
  for (u32I = 0u; u32I < BF_CLUSTER_ALLOW_MAX; u32I++)
  {
    if (DM_TRUE != g_stCluster.astAllow[u32I].bUsed)
    {
      continue;
    }
    if ((NULL != pastOut) && (u32Cnt < u32MaxOut))
    {
      pastOut[u32Cnt] = g_stCluster.astAllow[u32I].stEnt;
    }
    u32Cnt++;
  }
  dm_mutex_unlock(&g_stCluster.stAllowLock);
  *pu32OutCount = u32Cnt;
  return DM_OK;
}

int bf_cluster_session_token_issue(dm_in const char *pcDeviceIDOpt,
                                   dm_in const char *pcDeviceNameOpt, dm_in uint32 u32RoleTier,
                                   dm_out char *pcTokenOut, dm_in size_t uTokenCap,
                                   dm_out char *pcDevIdOutOpt, dm_in size_t uDevIdCap)
{
  uint8 au8Rand[BF__CL_TOK_RAW_BYTES];
  char acTokHex[BF__CL_TOK_HEX_CAP];
  char acHashHex[DM_SHA256_HEX_SIZE];
  char acDevID[BF_CLUSTER_DEV_ID_CAP];
  bf__cluster_allow_slot_st *pstSlot = NULL;
  bf_cluster_allow_ent_st stCopy;
  int64 i64Now = bf__cluster_now_wall_ms();
  int iRc = DM_OK;

  if ((NULL != pcTokenOut) && (uTokenCap > 0u))
  {
    pcTokenOut[0] = '\0';
  }
  if ((NULL != pcDevIdOutOpt) && (uDevIdCap > 0u))
  {
    pcDevIdOutOpt[0] = '\0';
  }
  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pcTokenOut) || (uTokenCap < BF__CL_TOK_HEX_CAP))
  {
    return DM_INVALID;
  }

  memset(au8Rand, 0, sizeof(au8Rand));
  memset(acTokHex, 0, sizeof(acTokHex));
  memset(acHashHex, 0, sizeof(acHashHex));
  memset(acDevID, 0, sizeof(acDevID));
  memset(&stCopy, 0, sizeof(stCopy));

  if ((NULL != pcDeviceIDOpt) && ('\0' != pcDeviceIDOpt[0]))
  {
    bf_str_copy(acDevID, sizeof(acDevID), pcDeviceIDOpt);
  }
  else
  {
    uint8 au8IdRand[8];
    char acIdHex[17];
    memset(au8IdRand, 0, sizeof(au8IdRand));
    memset(acIdHex, 0, sizeof(acIdHex));
    iRc = dm_crypto_random(au8IdRand, sizeof(au8IdRand));
    if (DM_OK != iRc)
    {
      return iRc;
    }
    bf__cluster_hex_encode(au8IdRand, sizeof(au8IdRand), acIdHex);
    (void)snprintf(acDevID, sizeof(acDevID), "mobile_%s", acIdHex);
    dm_crypto_zero(au8IdRand, sizeof(au8IdRand));
  }

  iRc = dm_crypto_random(au8Rand, sizeof(au8Rand));
  if (DM_OK != iRc)
  {
    return iRc;
  }
  bf__cluster_hex_encode(au8Rand, sizeof(au8Rand), acTokHex);
  bf__cl_tok_hash_hex(acTokHex, acHashHex);

  dm_mutex_lock(&g_stCluster.stAllowLock);
  pstSlot = bf__cl_tok_alloc_slot(acDevID);
  if (NULL == pstSlot)
  {
    dm_mutex_unlock(&g_stCluster.stAllowLock);
    dm_crypto_zero(au8Rand, sizeof(au8Rand));
    dm_crypto_zero(acTokHex, sizeof(acTokHex));
    dm_crypto_zero(acHashHex, sizeof(acHashHex));
    return DM_BUSY;
  }

  bf_str_copy(pstSlot->stEnt.acDeviceID, sizeof(pstSlot->stEnt.acDeviceID), acDevID);
  if ((NULL != pcDeviceNameOpt) && ('\0' != pcDeviceNameOpt[0]))
  {
    bf_str_copy(pstSlot->stEnt.acDeviceName, sizeof(pstSlot->stEnt.acDeviceName), pcDeviceNameOpt);
  }
  else if ('\0' == pstSlot->stEnt.acDeviceName[0])
  {
    bf_str_copy(pstSlot->stEnt.acDeviceName, sizeof(pstSlot->stEnt.acDeviceName),
                "Portable Device");
  }
  pstSlot->stEnt.u32RoleTier = (u32RoleTier > 0u) ? u32RoleTier : BF_ROLE_TIER_CONTROL_ONLY;
  pstSlot->stEnt.iRevoked = BF_ALLOW_ST_ACTIVE;
  bf_str_copy(pstSlot->stEnt.acSessionTokenHash, sizeof(pstSlot->stEnt.acSessionTokenHash),
              acHashHex);
  if (0 == pstSlot->stEnt.i64EnrolledMs)
  {
    pstSlot->stEnt.i64EnrolledMs = i64Now;
  }
  pstSlot->stEnt.i64UpdatedMs = i64Now;
  stCopy = pstSlot->stEnt;
  dm_mutex_unlock(&g_stCluster.stAllowLock);

  (void)bf__cluster_submit_save_allow(&stCopy);
  (void)sync_notify_change("allowlist", stCopy.acDeviceID, NULL);

  bf_str_copy(pcTokenOut, uTokenCap, acTokHex);
  if ((NULL != pcDevIdOutOpt) && (uDevIdCap > 0u))
  {
    bf_str_copy(pcDevIdOutOpt, uDevIdCap, acDevID);
  }
  dm_crypto_zero(&stCopy, sizeof(stCopy));
  dm_crypto_zero(au8Rand, sizeof(au8Rand));
  dm_crypto_zero(acTokHex, sizeof(acTokHex));
  dm_crypto_zero(acHashHex, sizeof(acHashHex));
  return DM_OK;
}

bool_t bf_cluster_session_token_verify_dev(dm_in const char *pcToken, dm_out char *pcDevIdOutOpt,
                                           dm_in size_t uDevIdCap)
{
  char acCandHex[DM_SHA256_HEX_SIZE];
  uint32 u32I = 0u;
  bool_t bMatched = DM_FALSE;

  if ((NULL != pcDevIdOutOpt) && (uDevIdCap > 0u))
  {
    pcDevIdOutOpt[0] = '\0';
  }
  if ((DM_TRUE != g_stCluster.bInited) || (DM_TRUE != g_stCluster.bAllowLockInit) ||
      (NULL == pcToken) || ('\0' == pcToken[0]))
  {
    return DM_FALSE;
  }
  bf__cl_tok_hash_hex(pcToken, acCandHex);
  dm_mutex_lock(&g_stCluster.stAllowLock);
  for (u32I = 0u; u32I < BF_CLUSTER_ALLOW_MAX; u32I++)
  {
    const bf_cluster_allow_ent_st *pstE = &g_stCluster.astAllow[u32I].stEnt;
    if ((DM_TRUE != g_stCluster.astAllow[u32I].bUsed) || (BF_ALLOW_ST_ACTIVE != pstE->iRevoked) ||
        (BF__CL_TOK_HEX_LEN != strlen(pstE->acSessionTokenHash)))
    {
      continue;
    }
    if (DM_TRUE == dm_crypto_const_eq(pstE->acSessionTokenHash, acCandHex, BF__CL_TOK_HEX_LEN))
    {
      bMatched = DM_TRUE;
      if ((NULL != pcDevIdOutOpt) && (uDevIdCap > 0u))
      {
        bf_str_copy(pcDevIdOutOpt, uDevIdCap, pstE->acDeviceID);
      }
    }
  }
  dm_mutex_unlock(&g_stCluster.stAllowLock);
  dm_crypto_zero(acCandHex, sizeof(acCandHex));
  return bMatched;
}

bool_t bf_cluster_session_token_verify(dm_in const char *pcToken)
{
  return bf_cluster_session_token_verify_dev(pcToken, NULL, 0u);
}

void bf_cluster_mobile_session_set(dm_in const char *pcDeviceID, dm_in bool_t bConnected)
{
  bf__cluster_allow_slot_st *pstSlot = NULL;
  int64 i64Now = 0;

  if ((DM_TRUE != g_stCluster.bInited) || (DM_TRUE != g_stCluster.bAllowLockInit) ||
      (NULL == pcDeviceID) || ('\0' == pcDeviceID[0]))
  {
    return;
  }
  i64Now = bf__cluster_now_wall_ms();
  dm_mutex_lock(&g_stCluster.stAllowLock);
  pstSlot = bf__cluster_find_allow(pcDeviceID);
  if (NULL != pstSlot)
  {
    if (DM_TRUE == bConnected)
    {
      pstSlot->u32ActiveConns++;
    }
    else if (pstSlot->u32ActiveConns > 0u)
    {
      pstSlot->u32ActiveConns--;
    }
    pstSlot->i64LastActiveMs = i64Now;
  }
  dm_mutex_unlock(&g_stCluster.stAllowLock);
}

static bool_t cl_tok__str_has_ci(dm_in const char *pcHay, dm_in const char *pcNeedle)
{
  size_t uH = 0u;
  size_t uN = 0u;
  size_t uI = 0u;

  if ((NULL == pcHay) || (NULL == pcNeedle) || ('\0' == pcNeedle[0]))
  {
    return DM_FALSE;
  }
  uH = strlen(pcHay);
  uN = strlen(pcNeedle);
  if (uN > uH)
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI <= (uH - uN); uI++)
  {
    size_t uJ = 0u;
    bool_t bMatch = DM_TRUE;
    for (uJ = 0u; uJ < uN; uJ++)
    {
      char cA = pcHay[uI + uJ];
      char cB = pcNeedle[uJ];
      if ((cA >= 'A') && (cA <= 'Z'))
      {
        cA = (char)(cA + ('a' - 'A'));
      }
      if ((cB >= 'A') && (cB <= 'Z'))
      {
        cB = (char)(cB + ('a' - 'A'));
      }
      if (cA != cB)
      {
        bMatch = DM_FALSE;
        break;
      }
    }
    if (DM_TRUE == bMatch)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void cl_tok__infer_os_ff(dm_in const char *pcDevID, dm_in const char *pcName,
                                dm_out char *pcOsOut, dm_in size_t uOsCap, dm_out char *pcFfOut,
                                dm_in size_t uFfCap)
{
  const char *pcOs = "mobile";
  const char *pcFf = "phone";

  if ((DM_TRUE == cl_tok__str_has_ci(pcDevID, "ipad")) ||
      (DM_TRUE == cl_tok__str_has_ci(pcName, "ipad")))
  {
    pcOs = "ios";
    pcFf = "tablet";
  }
  else if ((DM_TRUE == cl_tok__str_has_ci(pcDevID, "iphone")) ||
           (DM_TRUE == cl_tok__str_has_ci(pcName, "iphone")) ||
           (DM_TRUE == cl_tok__str_has_ci(pcDevID, "ios")))
  {
    pcOs = "ios";
    pcFf = "phone";
  }
  else if ((DM_TRUE == cl_tok__str_has_ci(pcDevID, "android")) ||
           (DM_TRUE == cl_tok__str_has_ci(pcName, "android")))
  {
    pcOs = "android";
    pcFf = (DM_TRUE == cl_tok__str_has_ci(pcName, "pad") ||
            DM_TRUE == cl_tok__str_has_ci(pcDevID, "tablet"))
               ? "tablet"
               : "phone";
  }
  else if ((DM_TRUE == cl_tok__str_has_ci(pcDevID, "harmony")) ||
           (DM_TRUE == cl_tok__str_has_ci(pcDevID, "ohos")))
  {
    pcOs = "harmonyos";
    pcFf = "phone";
  }
  bf_str_copy(pcOsOut, uOsCap, pcOs);
  bf_str_copy(pcFfOut, uFfCap, pcFf);
}

void bf__cluster_append_allow_controls_view(dm_out bf_bot_managed_dev_view_st *pastOut,
                                            dm_in uint32 u32MaxOut, dm_io uint32 *pu32Cnt,
                                            dm_io uint32 *pu32Filled)
{
  uint32 u32I = 0u;

  if ((DM_TRUE != g_stCluster.bInited) || (DM_TRUE != g_stCluster.bAllowLockInit) ||
      (NULL == pu32Cnt) || (NULL == pu32Filled))
  {
    return;
  }
  dm_mutex_lock(&g_stCluster.stAllowLock);
  for (u32I = 0u; u32I < BF_CLUSTER_ALLOW_MAX; u32I++)
  {
    const bf__cluster_allow_slot_st *pstSlot = &g_stCluster.astAllow[u32I];
    const bf_cluster_allow_ent_st *pstE = &pstSlot->stEnt;
    if ((DM_TRUE != pstSlot->bUsed) || (BF_ALLOW_ST_ACTIVE != pstE->iRevoked) ||
        (BF_ROLE_TIER_CONTROL_ONLY != pstE->u32RoleTier) || ('\0' == pstE->acDeviceID[0]))
    {
      continue;
    }
    if (NULL != bf__cluster_find_node(pstE->acDeviceID))
    {
      continue;
    }
    if ((NULL != pastOut) && (*pu32Cnt < u32MaxOut))
    {
      bf_bot_managed_dev_view_st *pstV = &pastOut[*pu32Cnt];
      memset(pstV, 0, sizeof(*pstV));
      bf_str_copy(pstV->acDeviceID, sizeof(pstV->acDeviceID), pstE->acDeviceID);
      bf_str_copy(pstV->acName, sizeof(pstV->acName),
                  ('\0' != pstE->acDeviceName[0]) ? pstE->acDeviceName : pstE->acDeviceID);
      cl_tok__infer_os_ff(pstE->acDeviceID, pstE->acDeviceName, pstV->acOs, sizeof(pstV->acOs),
                          pstV->acFormFactor, sizeof(pstV->acFormFactor));
      pstV->u32RoleTier = BF_ROLE_TIER_CONTROL_ONLY;
      pstV->bOnline = (pstSlot->u32ActiveConns > 0u) ? DM_TRUE : DM_FALSE;
      pstV->bCanRunBot = DM_FALSE;
      pstV->bVendorReady = DM_FALSE;
      pstV->bIsLocal = DM_FALSE;
      pstV->bIsPrimary = DM_FALSE;
      pstV->eBotCap = BF_BOT_DEV_CONTROL_ONLY;
      (*pu32Filled)++;
    }
    (*pu32Cnt)++;
  }
  dm_mutex_unlock(&g_stCluster.stAllowLock);
}

int bf_cluster_session_token_revoke_by_token(dm_in const char *pcToken)
{
  char acCandHex[DM_SHA256_HEX_SIZE];
  bf_cluster_allow_ent_st stCopy;
  uint32 u32I = 0u;
  int iRc = DM_NOT_FOUND;

  if ((DM_TRUE != g_stCluster.bInited) || (DM_TRUE != g_stCluster.bAllowLockInit) ||
      (NULL == pcToken) || ('\0' == pcToken[0]))
  {
    return DM_INVALID;
  }
  memset(&stCopy, 0, sizeof(stCopy));
  bf__cl_tok_hash_hex(pcToken, acCandHex);
  dm_mutex_lock(&g_stCluster.stAllowLock);
  for (u32I = 0u; u32I < BF_CLUSTER_ALLOW_MAX; u32I++)
  {
    bf_cluster_allow_ent_st *pstE = &g_stCluster.astAllow[u32I].stEnt;
    if ((DM_TRUE != g_stCluster.astAllow[u32I].bUsed) ||
        (BF__CL_TOK_HEX_LEN != strlen(pstE->acSessionTokenHash)))
    {
      continue;
    }
    if (DM_TRUE == dm_crypto_const_eq(pstE->acSessionTokenHash, acCandHex, BF__CL_TOK_HEX_LEN))
    {
      pstE->iRevoked = BF_ALLOW_ST_REVOKED;
      g_stCluster.astAllow[u32I].u32ActiveConns = 0u;
      dm_crypto_zero(pstE->acSessionTokenHash, sizeof(pstE->acSessionTokenHash));
      pstE->i64UpdatedMs = bf__cluster_now_wall_ms();
      stCopy = *pstE;
      iRc = DM_OK;
      break;
    }
  }
  dm_mutex_unlock(&g_stCluster.stAllowLock);
  if (DM_OK == iRc)
  {
    (void)bf__cluster_submit_save_allow(&stCopy);
    (void)sync_notify_change("allowlist", stCopy.acDeviceID, NULL);
    dm_crypto_zero(&stCopy, sizeof(stCopy));
  }
  dm_crypto_zero(acCandHex, sizeof(acCandHex));
  return iRc;
}

void bf__cluster_token_revoke_all(void)
{
  bf_cluster_allow_ent_st astRevoked[BF_CLUSTER_ALLOW_MAX];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  int64 i64Now = bf__cluster_now_wall_ms();

  if ((DM_TRUE != g_stCluster.bInited) || (DM_TRUE != g_stCluster.bAllowLockInit))
  {
    return;
  }
  memset(astRevoked, 0, sizeof(astRevoked));
  dm_mutex_lock(&g_stCluster.stAllowLock);
  for (u32I = 0u; u32I < BF_CLUSTER_ALLOW_MAX; u32I++)
  {
    bf_cluster_allow_ent_st *pstE = &g_stCluster.astAllow[u32I].stEnt;
    if ((DM_TRUE != g_stCluster.astAllow[u32I].bUsed) || ('\0' == pstE->acSessionTokenHash[0]))
    {
      continue;
    }
    pstE->iRevoked = BF_ALLOW_ST_REVOKED;
    g_stCluster.astAllow[u32I].u32ActiveConns = 0u;
    dm_crypto_zero(pstE->acSessionTokenHash, sizeof(pstE->acSessionTokenHash));
    pstE->i64UpdatedMs = i64Now;
    astRevoked[u32Cnt++] = *pstE;
  }
  dm_mutex_unlock(&g_stCluster.stAllowLock);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    (void)bf__cluster_submit_save_allow(&astRevoked[u32I]);
    (void)sync_notify_change("allowlist", astRevoked[u32I].acDeviceID, NULL);
  }
  dm_crypto_zero(astRevoked, sizeof(astRevoked));
}

/* ========================================================================== */
/* M3 集群同步实体：allowlist（同步哈希与吊销态，严禁同步明文 token）         */
/* ========================================================================== */

static int cl_tok__write_mut(dm_io dm_json_mut_doc_t *pstDoc, dm_out char **ppcOut)
{
  char *pcRaw = dm_json_write(pstDoc, NULL);
  dm_json_mut_free(pstDoc);
  if (NULL == pcRaw)
  {
    return DM_ALLOC;
  }
  *ppcOut = pcRaw;
  return DM_OK;
}

static int cl_tok__allow_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                dm_out char **ppcOut, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  int iRc = DM_OK;

  (void)pvCtx;
  iRc = dm_db_prep(pstDb,
                   "SELECT device_id, device_name, role_tier, ed25519_pub_hex, x25519_pub_hex, "
                   "revoked, session_token_hash, enrolled_ms, updated_ms "
                   "FROM dev_cluster_allowlist WHERE device_id=?1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    dm_db_finalize(pstS);
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "device_id", dm_db_col_text(pstS, 0));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "device_name", dm_db_col_text(pstS, 1));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "role_tier", dm_db_col_int(pstS, 2));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "ed25519_pub_hex", dm_db_col_text(pstS, 3));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "x25519_pub_hex", dm_db_col_text(pstS, 4));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "revoked", dm_db_col_int(pstS, 5));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "session_token_hash", dm_db_col_text(pstS, 6));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "enrolled_ms", dm_db_col_int64(pstS, 7));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", dm_db_col_int64(pstS, 8));
  dm_db_finalize(pstS);
  return cl_tok__write_mut(pstDoc, ppcOut);
}

static void cl_tok__merge_allow_mem(dm_in const bf_cluster_allow_ent_st *pstIn)
{
  bf__cluster_allow_slot_st *pstSlot = NULL;

  if ((DM_TRUE != g_stCluster.bAllowLockInit) || (NULL == pstIn) || ('\0' == pstIn->acDeviceID[0]))
  {
    return;
  }
  dm_mutex_lock(&g_stCluster.stAllowLock);
  if (DM_TRUE == g_stCluster.bInited)
  {
    pstSlot = bf__cl_tok_alloc_slot(pstIn->acDeviceID);
    if ((NULL != pstSlot) && (pstIn->i64UpdatedMs >= pstSlot->stEnt.i64UpdatedMs))
    {
      pstSlot->stEnt = *pstIn;
    }
  }
  dm_mutex_unlock(&g_stCluster.stAllowLock);
}

static int cl_tok__allow_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                  dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 8192u, &iErr);
  const dm_json_val_t *pstR = NULL;
  dm_stmt_st *pstS = NULL;
  bf_cluster_allow_ent_st stE;
  int iRc = DM_OK;

  (void)pvCtx;
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  memset(&stE, 0, sizeof(stE));
  bf_str_copy(stE.acDeviceID, sizeof(stE.acDeviceID), dm_json_str(pstR, "/device_id", pcUid));
  if ('\0' == stE.acDeviceID[0])
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  bf_str_copy(stE.acDeviceName, sizeof(stE.acDeviceName), dm_json_str(pstR, "/device_name", ""));
  stE.u32RoleTier = (uint32)dm_json_u64(pstR, "/role_tier", BF_ROLE_TIER_CONTROL_ONLY);
  bf_str_copy(stE.acEd25519PubHex, sizeof(stE.acEd25519PubHex),
              dm_json_str(pstR, "/ed25519_pub_hex", ""));
  bf_str_copy(stE.acX25519PubHex, sizeof(stE.acX25519PubHex),
              dm_json_str(pstR, "/x25519_pub_hex", ""));
  stE.iRevoked = (int)dm_json_int(pstR, "/revoked", BF_ALLOW_ST_ACTIVE);
  bf_str_copy(stE.acSessionTokenHash, sizeof(stE.acSessionTokenHash),
              dm_json_str(pstR, "/session_token_hash", ""));
  stE.i64EnrolledMs = dm_json_int(pstR, "/enrolled_ms", bf__cluster_now_wall_ms());
  stE.i64UpdatedMs = dm_json_int(pstR, "/updated_ms", stE.i64EnrolledMs);
  dm_json_doc_free(pstDoc);

  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO dev_cluster_allowlist(device_id, device_name, role_tier, ed25519_pub_hex, "
      "x25519_pub_hex, revoked, session_token_hash, enrolled_ms, updated_ms) "
      "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9) "
      "ON CONFLICT(device_id) DO UPDATE SET device_name=excluded.device_name, "
      "role_tier=excluded.role_tier, ed25519_pub_hex=excluded.ed25519_pub_hex, "
      "x25519_pub_hex=excluded.x25519_pub_hex, revoked=excluded.revoked, "
      "session_token_hash=excluded.session_token_hash, updated_ms=excluded.updated_ms "
      "WHERE excluded.updated_ms >= dev_cluster_allowlist.updated_ms AND ("
      "dev_cluster_allowlist.device_name!=excluded.device_name OR "
      "dev_cluster_allowlist.role_tier!=excluded.role_tier OR "
      "dev_cluster_allowlist.revoked!=excluded.revoked OR "
      "dev_cluster_allowlist.session_token_hash!=excluded.session_token_hash OR "
      "excluded.updated_ms>dev_cluster_allowlist.updated_ms);",
      &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, stE.acDeviceID, -1);
    (void)dm_db_bind_text(pstS, 2, stE.acDeviceName, -1);
    (void)dm_db_bind_int(pstS, 3, (int)stE.u32RoleTier);
    (void)dm_db_bind_text(pstS, 4, stE.acEd25519PubHex, -1);
    (void)dm_db_bind_text(pstS, 5, stE.acX25519PubHex, -1);
    (void)dm_db_bind_int(pstS, 6, stE.iRevoked);
    (void)dm_db_bind_text(pstS, 7, stE.acSessionTokenHash, -1);
    (void)dm_db_bind_int64(pstS, 8, stE.i64EnrolledMs);
    (void)dm_db_bind_int64(pstS, 9, stE.i64UpdatedMs);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if ((DM_OK == iRc) && (dm_db_changes(pstDb) > 0))
  {
    cl_tok__merge_allow_mem(&stE);
  }
  return iRc;
}

static int cl_tok__allow_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                dm_io void *pvCtx)
{
  (void)pvCtx;
  return bf__cluster_digest_sql_db(
      pstDb, "allowlist", "SELECT device_id FROM dev_cluster_allowlist ORDER BY 1;", pstOut);
}

void bf__cluster_load_allowlist_init(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Idx = 0u;

  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT device_id, device_name, role_tier, ed25519_pub_hex,"
                          " x25519_pub_hex, revoked, session_token_hash, enrolled_ms, updated_ms "
                          "FROM dev_cluster_allowlist;",
                          &pstStmt))
  {
    return;
  }
  dm_mutex_lock(&g_stCluster.stAllowLock);
  while ((u32Idx < BF_CLUSTER_ALLOW_MAX) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    bf_cluster_allow_ent_st *pstA = &g_stCluster.astAllow[u32Idx].stEnt;
    g_stCluster.astAllow[u32Idx].bUsed = DM_TRUE;
    bf_str_copy(pstA->acDeviceID, sizeof(pstA->acDeviceID), dm_db_col_text(pstStmt, 0));
    bf_str_copy(pstA->acDeviceName, sizeof(pstA->acDeviceName), dm_db_col_text(pstStmt, 1));
    pstA->u32RoleTier = (uint32)dm_db_col_int(pstStmt, 2);
    bf_str_copy(pstA->acEd25519PubHex, sizeof(pstA->acEd25519PubHex), dm_db_col_text(pstStmt, 3));
    bf_str_copy(pstA->acX25519PubHex, sizeof(pstA->acX25519PubHex), dm_db_col_text(pstStmt, 4));
    pstA->iRevoked = dm_db_col_int(pstStmt, 5);
    bf_str_copy(pstA->acSessionTokenHash, sizeof(pstA->acSessionTokenHash),
                dm_db_col_text(pstStmt, 6));
    pstA->i64EnrolledMs = dm_db_col_int64(pstStmt, 7);
    pstA->i64UpdatedMs = dm_db_col_int64(pstStmt, 8);
    u32Idx++;
  }
  dm_mutex_unlock(&g_stCluster.stAllowLock);
  dm_db_finalize(pstStmt);
}

void bf__cluster_token_sync_register(void)
{
  bf_sync_entity_reg_st stReg;

  memset(&stReg, 0, sizeof(stReg));
  stReg.pcEntityType = "allowlist";
  stReg.u32SchemaVer = 1u;
  stReg.pfSerialize = cl_tok__allow_ser_db;
  stReg.pfApply = cl_tok__allow_apply_db;
  stReg.pfDigest = cl_tok__allow_dig_db;
  stReg.bProjectScoped = DM_FALSE;
  (void)sync_register_entity(&stReg);
}
