/**
 * @file    bf_api_acp_mcp_bind.c
 * @brief   T4-ISS-07 声明式角色 MCP 绑定、fail-closed 白名单、Vault JIT 无落盘
 *          密钥注入（dm_crypto_zero）、指纹计算与角色切换/退场卸载审计。
 */
#define DM_LOG_MOD "api.acp.mcp_bind"
#include "bf_api_acp_priv.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/usage/bf_svc_usage_ext.h"
#include <dm/crypto.h>
#include <dm/json.h>
#include <dm/sha256.h>
#include <stdio.h>
#include <string.h>

#define BF_ACP_MCP_BIND_MAX 16u
#define BF_ACP_MCP_SREF_MAX 8u

static bool_t bf_acp__bind_valid_name(dm_in const char *pcN)
{
  size_t uL = (NULL != pcN) ? strlen(pcN) : 0u, uI = 0u;
  if ((0u == uL) || (uL > 64u) || (0 == strcmp(pcN, "botflow")) ||
      !((pcN[0] >= 'a' && pcN[0] <= 'z') || (pcN[0] >= '0' && pcN[0] <= '9')))
    return DM_FALSE;
  for (uI = 1u; uI < uL; uI++)
  {
    char c = pcN[uI];
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || ('_' == c) || ('-' == c)))
      return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t bf_acp__bind_obj_bad(dm_in const dm_json_val_t *pstObj)
{
  dm_json_obj_iter_st stIt;
  const char *pcK = NULL;
  size_t uKL = 0u;
  const dm_json_val_t *pstV = NULL;
  if ((NULL == pstObj) || (DM_JSON_OBJ != dm_json_val_type(pstObj)))
    return DM_TRUE;
  dm_json_obj_iter_init(pstObj, &stIt);
  while (DM_TRUE == dm_json_obj_iter_next(&stIt, &pcK, &uKL, &pstV))
    if ((0 == strcmp(pcK, "value")) || (0 == strcmp(pcK, "token")) ||
        (0 == strcmp(pcK, "secret")) || (0 == strcmp(pcK, "headers")) || (0 == strcmp(pcK, "env")))
      return ((void)uKL, (void)pstV, DM_TRUE);
  return DM_FALSE;
}

static void bf_acp__bind_audit(dm_in const bf_acp_slot_st *pstS, dm_in const char *pcAct,
                               dm_in const char *pcAsset, dm_in const char *pcWhy)
{
  char acSum[192];
  if (NULL == pstS)
    return;
  (void)snprintf(acSum, sizeof(acSum), "role=%lld asset=%s", (long long)pstS->i64RoleID,
                 ((NULL != pcAsset) && ('\0' != pcAsset[0])) ? pcAsset : "*");
  (void)gate_audit_record_ex(pstS->i64ProjID, pstS->i64BotID, pstS->i64ActiveTurnID, "mcp_mount",
                             pcAct, "system", "acp", acSum, (NULL != pcWhy) ? pcWhy : "");
}

static void bf_acp__bind_fp(dm_in int64 i64RoleID, dm_in int64 i64RoleMs, dm_in const char *pcJ,
                            dm_out char acOut[32])
{
  dm_sha256_ctx_st stSha;
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  char acHex[DM_SHA256_HEX_SIZE], acHdr[96];
  int iN = 0;
  memset(acOut, 0, 32u);
  if ((NULL == pcJ) || ('\0' == pcJ[0]) || (0 == strcmp(pcJ, "[]")))
    return;
  dm_sha256_init(&stSha);
  if ((iN = snprintf(acHdr, sizeof(acHdr), "r=%lld|t=%lld|", (long long)i64RoleID,
                     (long long)i64RoleMs)) > 0)
    dm_sha256_update(&stSha, (const uint8 *)acHdr, (size_t)iN);
  dm_sha256_update(&stSha, (const uint8 *)pcJ, strlen(pcJ));
  dm_sha256_final(&stSha, au8Dig);
  (void)dm_sha256_to_hex(au8Dig, acHex, sizeof(acHex));
  memcpy(acOut, acHex, 31u);
}

void bf_acp__mcp_bind_init_slot(dm_io bf_acp_slot_st *pstS, dm_in const bf_acp_spawn_req_st *pstR)
{
  const char *pcJ =
      ((NULL != pstR) && (NULL != pstR->pcMcpBindingsJson)) ? pstR->pcMcpBindingsJson : "";
  if ((NULL == pstS) || (NULL == pstR))
    return;
  pstS->i64RoleID = pstR->i64RoleID;
  pstS->bForceReopenAfterTurn = DM_FALSE;
  bf_acp__copy_str(pstS->acMcpBindingsJson, sizeof(pstS->acMcpBindingsJson), pcJ);
  bf_acp__bind_fp(pstS->i64RoleID, pstR->i64RoleUpdatedMs, pstS->acMcpBindingsJson,
                  pstS->acMcpBindFp);
}

bool_t bf_acp__mcp_bind_slot_stale(dm_in const bf_acp_slot_st *pstS,
                                   dm_in const bf_acp_spawn_req_st *pstR)
{
  char acFp[32];
  const char *pcJ =
      ((NULL != pstR) && (NULL != pstR->pcMcpBindingsJson)) ? pstR->pcMcpBindingsJson : "";
  if ((NULL == pstS) || (NULL == pstR))
    return DM_FALSE;
  bf_acp__bind_fp(pstR->i64RoleID, pstR->i64RoleUpdatedMs, pcJ, acFp);
  return ((pstS->i64RoleID != pstR->i64RoleID) || (0 != strcmp(pstS->acMcpBindingsJson, pcJ)) ||
          (0 != strcmp(pstS->acMcpBindFp, acFp)))
             ? DM_TRUE
             : DM_FALSE;
}

bool_t bf_acp__mcp_bind_has_declarative(dm_in const bf_acp_slot_st *pstS)
{
  const char *pcP = (NULL != pstS) ? pstS->acMcpBindingsJson : NULL;
  if ((NULL == pcP) || ('\0' == pcP[0]))
    return DM_FALSE;
  while ((' ' == *pcP) || ('\t' == *pcP) || ('\r' == *pcP) || ('\n' == *pcP))
    pcP++;
  return (('\0' != *pcP) && (0 != strcmp(pcP, "[]"))) ? DM_TRUE : DM_FALSE;
}

bool_t bf_acp__mcp_bind_allows_name(dm_in const bf_acp_slot_st *pstS, dm_in const char *pcName)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  size_t uI = 0u, uCnt = 0u;
  int iErr = DM_OK;
  bool_t bHit = DM_FALSE;
  if ((NULL == pstS) || (NULL == pcName) || ('\0' == pcName[0]))
    return DM_FALSE;
  if (0 == strcmp(pcName, "botflow"))
    return DM_TRUE;
  if (DM_FALSE == bf_acp__mcp_bind_has_declarative(pstS))
    return DM_FALSE;
  pstDoc = dm_json_read(pstS->acMcpBindingsJson, strlen(pstS->acMcpBindingsJson), 0u, &iErr);
  pstR = (NULL != pstDoc) ? dm_json_doc_root(pstDoc) : NULL;
  uCnt = (NULL != pstR) ? dm_json_arr_size(pstR) : 0u;
  for (uI = 0u; (DM_FALSE == bHit) && (uI < uCnt) && (uI < BF_ACP_MCP_BIND_MAX); uI++)
  {
    const char *pcN =
        dm_json_val_str(dm_json_obj_get(dm_json_arr_get(pstR, uI), "asset_name"), NULL);
    bHit = ((NULL != pcN) && (0 == strcmp(pcN, pcName))) ? DM_TRUE : DM_FALSE;
  }
  if (NULL != pstDoc)
    dm_json_doc_free(pstDoc);
  return bHit;
}

static void bf_acp__bind_upsert_kv(dm_io bf_acp_ext_mcp_kv_st *pastKvs, dm_io uint32 *pu32Cnt,
                                   dm_in const char *pcKey, dm_in const char *pcVal)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < *pu32Cnt; u32I++)
    if (0 == strcmp(pastKvs[u32I].acKey, pcKey))
    {
      bf_acp__copy_str(pastKvs[u32I].acVal, sizeof(pastKvs[0].acVal), pcVal);
      return;
    }
  if (*pu32Cnt < BF_ACP_EXT_MCP_ARR_MAX)
    (bf_acp__copy_str(pastKvs[*pu32Cnt].acKey, sizeof(pastKvs[0].acKey), pcKey),
     bf_acp__copy_str(pastKvs[(*pu32Cnt)++].acVal, sizeof(pastKvs[0].acVal), pcVal));
}

static int bf_acp__bind_inject_secrets(dm_in const bf_acp_slot_st *pstS, dm_in const char *pcAsset,
                                       dm_in const dm_json_val_t *pstEl,
                                       dm_io bf_acp_ext_mcp_spec_st *pstSp)
{
  const dm_json_val_t *pstArr = dm_json_obj_get(pstEl, "secret_refs");
  size_t uCnt = 0u, uJ = 0u;
  char acScope[96], acSec[BF_SEC_SECRET_MAX];
  int64 i64Now = bf_now_utc_ms();

  if (NULL == pstArr)
    return DM_OK;
  if ((DM_JSON_ARR != dm_json_val_type(pstArr)) ||
      ((uCnt = dm_json_arr_size(pstArr)) > BF_ACP_MCP_SREF_MAX))
  {
    bf_acp__bind_audit(pstS, "mount_denied", pcAsset, "malformed_secret_refs");
    return DM_INVALID;
  }
  (void)snprintf(acScope, sizeof(acScope), "mcp:%s", pcAsset);
  for (uJ = 0u; uJ < uCnt; uJ++)
  {
    const dm_json_val_t *pstSr = dm_json_arr_get(pstArr, uJ);
    const char *pcK = dm_json_val_str(dm_json_obj_get(pstSr, "key"), NULL);
    const char *pcR = dm_json_val_str(dm_json_obj_get(pstSr, "vault_ref_id"), NULL);
    const char *pcT = dm_json_val_str(dm_json_obj_get(pstSr, "target"), NULL);
    size_t uLen = 0u;
    bool_t bOk = DM_FALSE;
    pcT = (NULL != pcT) ? pcT : "env";
    if ((DM_TRUE == bf_acp__bind_obj_bad(pstSr)) || (NULL == pcK) || ('\0' == pcK[0]) ||
        (NULL == pcR) || ('\0' == pcR[0]) ||
        ((0 != strcmp(pcT, "env")) && (0 != strcmp(pcT, "header"))))
    {
      bf_acp__bind_audit(pstS, "mount_denied", pcAsset, "malformed_secret_ref");
      return DM_INVALID;
    }
    bOk = gate_vault_grant_peek_lease(pcR, pstS->i64BotID, NULL, NULL, "mcp_mount", acScope, i64Now,
                                      NULL);
    if (DM_FALSE == bOk)
      bOk = gate_vault_grant_check_consume(pcR, pstS->i64BotID, NULL, NULL, "mcp_mount", acScope,
                                           i64Now, NULL, 0u);
    if (DM_FALSE == bOk)
      return (bf_acp__bind_audit(pstS, "mount_denied", pcAsset, "vault_grant_denied"), DM_PERM);
    memset(acSec, 0, sizeof(acSec));
    if ((DM_OK != gate_vault_fetch_for_fill(pcR, acSec, sizeof(acSec), &uLen)) || (0u == uLen))
      return (dm_crypto_zero(acSec, sizeof(acSec)),
              bf_acp__bind_audit(pstS, "mount_denied", pcAsset, "vault_fetch_failed"), DM_PERM);
    if (0 == strcmp(pcT, "header"))
      bf_acp__bind_upsert_kv(pstSp->astHeaders, &pstSp->u32HeaderCount, pcK, acSec);
    else
      bf_acp__bind_upsert_kv(pstSp->astEnv, &pstSp->u32EnvCount, pcK, acSec);
    dm_crypto_zero(acSec, sizeof(acSec));
  }
  return DM_OK;
}

static int bf_acp__bind_resolve_one(dm_in const bf_acp_slot_st *pstS,
                                    dm_in const dm_json_val_t *pstEl,
                                    dm_out bf_acp_ext_mcp_spec_st *pstSpOut,
                                    dm_out bool_t *pbEmitOut)
{
  const char *pcName = dm_json_val_str(dm_json_obj_get(pstEl, "asset_name"), NULL);
  bool_t bReq = DM_FALSE, bPt = DM_FALSE;
  bf_acct_asset_item_st stA;
  int iRc = DM_OK;

  *pbEmitOut = DM_FALSE;
  (void)dm_json_val_bool(dm_json_obj_get(pstEl, "required"), &bReq);
  if ((DM_TRUE == bf_acp__bind_obj_bad(pstEl)) || (DM_FALSE == bf_acp__bind_valid_name(pcName)))
  {
    bf_acp__bind_audit(pstS, "mount_denied", pcName, "malformed_bindings");
    return DM_INVALID;
  }
  memset(&stA, 0, sizeof(stA));
  if (DM_FALSE == catalog_mcp_asset_find_by_name(pcName, &stA))
  {
    bf_acp__bind_audit(pstS, "mount_denied", pcName, "asset_not_found");
    return (DM_TRUE == bReq) ? BF_ACCT_E_ASSET_NOT_FOUND : DM_OK;
  }
  bPt = bf_mcp_spec_has_plaintext_secret(stA.acSpecJson);
  if ((DM_TRUE == bPt) || (DM_FALSE == bf_acp__parse_ext_mcp_spec(&stA, pstSpOut)))
  {
    bf_acp__bind_audit(pstS, "mount_denied", pcName,
                       (DM_TRUE == bPt) ? "plaintext_secret" : "asset_disabled");
    iRc = (DM_TRUE == bReq) ? ((DM_TRUE == bPt) ? DM_INVALID : BF_ACCT_E_ASSET_NOT_FOUND) : DM_OK;
  }
  else if (DM_OK != (iRc = bf_acp__bind_inject_secrets(pstS, pcName, pstEl, pstSpOut)))
    iRc = (DM_TRUE == bReq) ? iRc : DM_OK;
  else
  {
    *pbEmitOut = DM_TRUE;
    bf_acp__bind_audit(pstS, "mount_ok", pcName, "mounted");
  }
  dm_crypto_zero(&stA, sizeof(stA));
  return iRc;
}

int bf_acp__mcp_bind_resolve_ext_specs(dm_in const bf_acp_slot_st *pstS,
                                       dm_out bf_acp_ext_mcp_spec_st *pastOut, dm_in uint32 u32Cap,
                                       dm_out uint32 *pu32CntOut)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  size_t uCnt = 0u, uI = 0u;
  int iErr = DM_OK, iRc = DM_OK;

  if ((NULL == pstS) || (NULL == pastOut) || (NULL == pu32CntOut))
    return DM_INVALID;
  *pu32CntOut = 0u;
  pstDoc = dm_json_read(pstS->acMcpBindingsJson, strlen(pstS->acMcpBindingsJson), 0u, &iErr);
  pstR = (NULL != pstDoc) ? dm_json_doc_root(pstDoc) : NULL;
  if ((NULL == pstR) || (DM_JSON_ARR != dm_json_val_type(pstR)) ||
      ((uCnt = dm_json_arr_size(pstR)) > BF_ACP_MCP_BIND_MAX))
  {
    if (NULL != pstDoc)
      dm_json_doc_free(pstDoc);
    bf_acp__bind_audit(pstS, "mount_denied", "*", "malformed_bindings");
    return DM_INVALID;
  }
  for (uI = 0u; (DM_OK == iRc) && (uI < uCnt) && (*pu32CntOut < u32Cap); uI++)
  {
    bf_acp_ext_mcp_spec_st stSp;
    bool_t bEmit = DM_FALSE;
    memset(&stSp, 0, sizeof(stSp));
    iRc = bf_acp__bind_resolve_one(pstS, dm_json_arr_get(pstR, uI), &stSp, &bEmit);
    if ((DM_OK == iRc) && (DM_TRUE == bEmit))
      pastOut[(*pu32CntOut)++] = stSp;
    dm_crypto_zero(&stSp, sizeof(stSp));
  }
  dm_json_doc_free(pstDoc);
  if (DM_OK != iRc)
  {
    dm_crypto_zero(pastOut, u32Cap * sizeof(*pastOut));
    *pu32CntOut = 0u;
  }
  return iRc;
}

void bf_acp__mcp_bind_on_retire(dm_io bf_acp_slot_st *pstS)
{
  if (NULL == pstS)
    return;
  if (('\0' != pstS->acMcpBindFp[0]) || ('\0' != pstS->acMcpBindingsJson[0]))
    bf_acp__bind_audit(pstS, "unmount_retire", "*", "worker_retire");
  dm_crypto_zero(pstS->acMcpBindFp, sizeof(pstS->acMcpBindFp));
  dm_crypto_zero(pstS->acMcpBindingsJson, sizeof(pstS->acMcpBindingsJson));
  pstS->bForceReopenAfterTurn = DM_FALSE;
}

void bf_acp_invalidate_role_mcp(dm_in int64 i64ProjID, dm_in int64 i64BotIDOpt,
                                dm_in int64 i64RoleIDOpt, dm_in const char *pcReason)
{
  uint32 u32I = 0u;
  const char *pcWhy = ((NULL != pcReason) && ('\0' != pcReason[0])) ? pcReason : "role_mcp_change";
  if (DM_TRUE != g_stAcpMgr.bInited)
    return;
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE != pstS->bUsed) || ((i64ProjID > 0) && (pstS->i64ProjID != i64ProjID)) ||
        ((i64BotIDOpt > 0) && (pstS->i64BotID != i64BotIDOpt)) ||
        ((i64RoleIDOpt > 0) && (pstS->i64RoleID != i64RoleIDOpt)))
      continue;
    bf_acp__slot_revoke_mcp_token(pstS);
    dm_crypto_zero(pstS->acMcpBindFp, sizeof(pstS->acMcpBindFp));
    bf_acp__bind_audit(pstS, "unmount_role_switch", "*", pcWhy);
    if (DM_TRUE == bf_acp__shard_slot_can_drain_now(pstS))
      bf_acp__shard_drain_migrating_slot(pstS);
    else
      pstS->bForceReopenAfterTurn = DM_TRUE;
  }
}
