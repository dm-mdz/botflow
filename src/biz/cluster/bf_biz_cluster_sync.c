/**
 ******************************************************************************
 * @file    bf_biz_cluster_sync.c
 * @brief   B5 集群多机选主收敛、Ed25519 HELLO 签名、对端发现回调与
 *          account_avatar / sync_policy / cluster_settings M3 同步实体注册。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.cluster.sync"

#include "bf_biz_cluster_priv.h"
#include "common/bf_common_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bf_cluster_peer_disc_fn g_pfPeerDisc = NULL;
static void *g_pvPeerDiscUser = NULL;
static bf_dfx_rl_bucket_st g_stGhostDedupRlBkt;
static bf_dfx_rl_bucket_st g_stGhostPrunedRlBkt;

void bf_cluster_set_peer_discovered_cb(dm_in bf_cluster_peer_disc_fn pfCb, dm_io void *pvUser)
{
  g_pfPeerDisc = pfCb;
  g_pvPeerDiscUser = pvUser;
}

void bf__cluster_notify_peer_discovered(dm_in const char *pcPeerID, dm_in const char *pcHost,
                                        dm_in uint16 u16SyncPort, dm_in uint16 u16HttpPort)
{
  if ((NULL == g_pfPeerDisc) || (NULL == pcPeerID) || ('\0' == pcPeerID[0]) || (NULL == pcHost) ||
      ('\0' == pcHost[0]))
  {
    return;
  }
  if (0 == strcmp(pcPeerID, g_stCluster.stStatus.acLocalDeviceID))
  {
    return;
  }
  g_pfPeerDisc(pcPeerID, pcHost, u16SyncPort, u16HttpPort, g_pvPeerDiscUser);
}

static bool_t bf__cluster_split_host_port(dm_in const char *pcAddr, dm_out char *pcHost,
                                          dm_in size_t uHostCap, dm_out uint16 *pu16Port)
{
  const char *pcColon = NULL;
  size_t uHL = 0u;

  *pu16Port = 0u;
  if ((NULL == pcAddr) || ('\0' == pcAddr[0]))
  {
    return DM_FALSE;
  }
  pcColon = strrchr(pcAddr, ':');
  if (NULL == pcColon)
  {
    bf_str_copy(pcHost, uHostCap, pcAddr);
    return DM_TRUE;
  }
  uHL = (size_t)(pcColon - pcAddr);
  if ((0u == uHL) || (uHL >= uHostCap))
  {
    return DM_FALSE;
  }
  memcpy(pcHost, pcAddr, uHL);
  pcHost[uHL] = '\0';
  {
    long lP = strtol(pcColon + 1, NULL, 10);
    if ((lP > 0L) && (lP <= 65535L))
    {
      *pu16Port = (uint16)lP;
    }
  }
  return DM_TRUE;
}

bf__cluster_node_slot_st *bf__cluster_alloc_or_find_node(dm_in const char *pcDeviceID)
{
  bf__cluster_node_slot_st *pstSlot = bf__cluster_find_node(pcDeviceID);
  uint32 u32K = 0u;

  if (NULL != pstSlot)
  {
    return pstSlot;
  }
  for (u32K = 0u; u32K < BF_CLUSTER_NODE_MAX; u32K++)
  {
    if (DM_FALSE == g_stCluster.astNodes[u32K].bUsed)
    {
      g_stCluster.astNodes[u32K].bUsed = DM_TRUE;
      return &g_stCluster.astNodes[u32K];
    }
  }
  return NULL;
}

static void bf__cluster_scan_seed_peers(void)
{
  char acSeeds[512];
  const char *pcCur = acSeeds;
  uint32 u32Idx = 0u;

  if (DM_TRUE != bf_env_get("BOTFLOW_SYNC_SEEDS", acSeeds, sizeof(acSeeds)))
  {
    return;
  }
  while ((NULL != pcCur) && ('\0' != *pcCur) && (u32Idx < 8u))
  {
    const char *pcEnd = NULL;
    char acTok[96];
    char acHost[64];
    char acSeedID[32];
    uint16 u16Port = 0u;
    size_t uLen = 0u;

    while ((' ' == *pcCur) || (',' == *pcCur) || (';' == *pcCur))
    {
      pcCur++;
    }
    if ('\0' == *pcCur)
    {
      break;
    }
    if (0 == strncmp(pcCur, "http://", 7u))
    {
      pcCur += 7u;
    }
    else if (0 == strncmp(pcCur, "https://", 8u))
    {
      pcCur += 8u;
    }
    pcEnd = pcCur;
    while (('\0' != *pcEnd) && (',' != *pcEnd) && (';' != *pcEnd) && (' ' != *pcEnd))
    {
      pcEnd++;
    }
    uLen = (size_t)(pcEnd - pcCur);
    if ((uLen > 0u) && (uLen < sizeof(acTok)))
    {
      memcpy(acTok, pcCur, uLen);
      acTok[uLen] = '\0';
      if (bf__cluster_split_host_port(acTok, acHost, sizeof(acHost), &u16Port) && (u16Port > 0u))
      {
        (void)snprintf(acSeedID, sizeof(acSeedID), "seed_%u", (unsigned)u32Idx);
        bf__cluster_notify_peer_discovered(acSeedID, acHost, 0u, u16Port);
        u32Idx++;
      }
    }
    pcCur = pcEnd;
  }
}

void bf_cluster_scan_known_peers(void)
{
  uint32 u32I = 0u;
  if (DM_TRUE != g_stCluster.bInited)
  {
    return;
  }
  /* BF-336 / BF-446 / BF-550: 无论 online=0/1 均纳入退避重拨（直连 LAN/OS VPN 地址） */
  for (u32I = 0u; u32I < BF_CLUSTER_NODE_MAX; u32I++)
  {
    const bf_cluster_node_st *pstN = &g_stCluster.astNodes[u32I].stNode;
    char acLanHost[64];
    uint16 u16LanPort = 0u;

    if ((DM_TRUE != g_stCluster.astNodes[u32I].bUsed) ||
        (0 == strcmp(pstN->acDeviceID, g_stCluster.stStatus.acLocalDeviceID)))
    {
      continue;
    }
    if (('\0' != pstN->acAddrLan[0]) &&
        bf__cluster_split_host_port(pstN->acAddrLan, acLanHost, sizeof(acLanHost), &u16LanPort) &&
        (u16LanPort > 0u))
    {
      bf__cluster_notify_peer_discovered(pstN->acDeviceID, acLanHost, 0u, u16LanPort);
    }
  }
  bf__cluster_scan_seed_peers();
}

int bf_cluster_sign_ed25519(dm_in const uint8 *pu8Msg, dm_in size_t uMsgLen,
                            dm_out uint8 au8SigOut[DM_CRYPTO_ED25519_SIG_LEN])
{
  if ((DM_TRUE != g_stCluster.bInited) || (DM_TRUE != g_stCluster.bHasLocalKey) ||
      (NULL == pu8Msg) || (0u == uMsgLen) || (NULL == au8SigOut))
  {
    return DM_LINK_ERR_STATE;
  }
  return dm_crypto_ed25519_sign(g_stCluster.au8LocalEdPriv, pu8Msg, uMsgLen, au8SigOut);
}

static void bf__cluster_apply_reconcile_role(dm_in bool_t bAsPrimary, dm_in const char *pcPrimary,
                                             dm_in const char *pcTag)
{
  bf_cluster_role_et eWant = bAsPrimary ? BF_CROLE_PRIMARY : BF_CROLE_FOLLOWER_SYNCED;
  bool_t bWasPrimary = (BF_CROLE_PRIMARY == g_stCluster.stStatus.eRole) ? DM_TRUE : DM_FALSE;
  if ((eWant == g_stCluster.stStatus.eRole) &&
      (0 == strcmp(g_stCluster.stStatus.acPrimaryDeviceID, pcPrimary)))
  {
    return;
  }
  g_stCluster.stStatus.eRole = eWant;
  g_stCluster.stStatus.bWriteFrozen = DM_FALSE;
  bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
              sizeof(g_stCluster.stStatus.acPrimaryDeviceID), pcPrimary);
  sched_set_primary(bAsPrimary, g_stCluster.stStatus.u64ClusterEpoch);
  bf_svc_sync_set_epoch(g_stCluster.stStatus.u64ClusterEpoch, bAsPrimary);
  bf_svc_sync_set_primary(g_stCluster.stStatus.acPrimaryDeviceID);
  (void)bf__cluster_submit_save_state();
  if (DM_FALSE == bAsPrimary)
    bf_cluster_force_push_local_node("reconcile_follower", DM_TRUE);
  BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = pcTag}), "role=%s primary=%s epoch=%llu",
              bAsPrimary ? "PRIMARY" : "FOLLOWER_SYNCED", pcPrimary,
              (unsigned long long)g_stCluster.stStatus.u64ClusterEpoch);
  if ((DM_TRUE == bAsPrimary) && (DM_FALSE == bWasPrimary) &&
      (NULL != g_stCluster.stOpt.pfOnPrimaryPromoted))
  {
    g_stCluster.stOpt.pfOnPrimaryPromoted(g_stCluster.stStatus.u64ClusterEpoch,
                                          g_stCluster.stOpt.pvUser);
  }
}

int bf_cluster_reconcile_role(void)
{
  char acWinner[BF_CLUSTER_DEV_ID_CAP];
  bool_t bHasRemoteOnline = DM_FALSE;
  uint32 u32I = 0u;

  if (DM_TRUE != g_stCluster.bInited)
  {
    return DM_LINK_ERR_STATE;
  }
  if ((BF_CROLE_HANDOVER_FREEZING == g_stCluster.stStatus.eRole) ||
      (BF_CROLE_PREVOTE == g_stCluster.stStatus.eRole))
  {
    return DM_OK;
  }
  if ((g_stCluster.stStatus.u64ClusterEpoch > 1u) &&
      ('\0' != g_stCluster.stStatus.acPrimaryDeviceID[0]))
  {
    if (0 == strcmp(g_stCluster.stStatus.acPrimaryDeviceID, g_stCluster.stStatus.acLocalDeviceID))
    {
      bf__cluster_apply_reconcile_role(DM_TRUE, g_stCluster.stStatus.acLocalDeviceID,
                                       "CLUSTER_RECONCILE_KEEP_PRIMARY");
    }
    else
    {
      bf__cluster_node_slot_st *pstCur =
          bf__cluster_find_node(g_stCluster.stStatus.acPrimaryDeviceID);
      if ((NULL != pstCur) && (DM_TRUE == pstCur->stNode.bOnline) &&
          (DM_TRUE == bf_cluster_node_is_compute(&pstCur->stNode)))
      {
        bf__cluster_apply_reconcile_role(DM_FALSE, g_stCluster.stStatus.acPrimaryDeviceID,
                                         "CLUSTER_RECONCILE_KEEP_FOLLOWER");
      }
    }
    return DM_OK;
  }
  if ((0 == strcmp(g_stCluster.stStatus.acPolicyMode, "manual_only")) &&
      ('\0' != g_stCluster.stStatus.acPrimaryDeviceID[0]))
  {
    bool_t bLocal =
        (0 == strcmp(g_stCluster.stStatus.acPrimaryDeviceID, g_stCluster.stStatus.acLocalDeviceID))
            ? DM_TRUE
            : DM_FALSE;
    bf__cluster_apply_reconcile_role(bLocal, g_stCluster.stStatus.acPrimaryDeviceID,
                                     "CLUSTER_RECONCILE_MANUAL");
    return DM_OK;
  }
  for (u32I = 0u; u32I < BF_CLUSTER_NODE_MAX; u32I++)
  {
    const bf_cluster_node_st *pstN = &g_stCluster.astNodes[u32I].stNode;
    if ((DM_TRUE == g_stCluster.astNodes[u32I].bUsed) && (DM_TRUE == pstN->bOnline) &&
        (DM_TRUE == bf_cluster_node_is_compute(pstN)) &&
        (0 != strcmp(pstN->acDeviceID, g_stCluster.stStatus.acLocalDeviceID)))
    {
      bHasRemoteOnline = DM_TRUE;
      break;
    }
  }
  if (DM_FALSE == bHasRemoteOnline)
  {
    return DM_OK;
  }
  memset(acWinner, 0, sizeof(acWinner));
  if (DM_OK != bf_cluster_elect_winner(acWinner, sizeof(acWinner)))
  {
    return DM_OK;
  }
  bf__cluster_apply_reconcile_role(
      (0 == strcmp(acWinner, g_stCluster.stStatus.acLocalDeviceID)) ? DM_TRUE : DM_FALSE, acWinner,
      "CLUSTER_RECONCILE_BOOTSTRAP");
  return DM_OK;
}

/* ======================== DB 同步轮询外部插入节点（支持手动直连 dev_node）
 * ======================== */

int bf__cluster_sync_load_online_db(dm_in dm_db_st *pstDb, dm_in const char *pcLocalDev,
                                    dm_out bf_cluster_node_st *pastOut, dm_in uint32 u32Cap,
                                    dm_out uint32 *pu32Cnt)
{
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  *pu32Cnt = 0u;
  iRc = dm_db_prep(pstDb,
                   "SELECT device_id, name, os, device_form_factor, role_tier, is_metered, "
                   "online, rtt_ms, addr_lan, harnesses_json, last_sync_seq, "
                   "last_seen_ms, updated_ms FROM dev_node "
                   "WHERE device_id != ?1 AND addr_lan != '';",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcLocalDev, -1);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstS))) && (*pu32Cnt < u32Cap))
  {
    bf_cluster_node_st *pstN = &pastOut[(*pu32Cnt)++];
    memset(pstN, 0, sizeof(*pstN));
    bf_str_copy(pstN->acDeviceID, sizeof(pstN->acDeviceID), dm_db_col_text(pstS, 0));
    bf_str_copy(pstN->acName, sizeof(pstN->acName), dm_db_col_text(pstS, 1));
    bf_str_copy(pstN->acOs, sizeof(pstN->acOs), dm_db_col_text(pstS, 2));
    bf_str_copy(pstN->acFormFactor, sizeof(pstN->acFormFactor), dm_db_col_text(pstS, 3));
    pstN->u32RoleTier = (uint32)dm_db_col_int(pstS, 4);
    pstN->bIsMetered = (0 != dm_db_col_int(pstS, 5)) ? DM_TRUE : DM_FALSE;
    pstN->bOnline = (0 != dm_db_col_int(pstS, 6)) ? DM_TRUE : DM_FALSE;
    pstN->u32RttMs = (uint32)dm_db_col_int(pstS, 7);
    bf_str_copy(pstN->acAddrLan, sizeof(pstN->acAddrLan), dm_db_col_text(pstS, 8));
    bf_str_copy(pstN->acHarnessesJson, sizeof(pstN->acHarnessesJson), dm_db_col_text(pstS, 9));
    pstN->u64LastSyncSeq = (uint64)dm_db_col_int64(pstS, 10);
    pstN->i64LastSeenMs = dm_db_col_int64(pstS, 11);
    pstN->i64UpdatedMs = dm_db_col_int64(pstS, 12);
  }
  dm_db_finalize(pstS);
  return (DM_DB_ROW == iRc) ? DM_OK : iRc;
}

/* ======================== M3 同步实体：account_avatar / sync_policy / cluster_settings
 * ======================== */

static int cl_sync__write_mut(dm_io dm_json_mut_doc_t *pstDoc, dm_out char **ppcOut)
{
  size_t uLen = 0u;
  char *pcRaw = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcRaw)
  {
    return DM_ALLOC;
  }
  *ppcOut = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == *ppcOut)
  {
    dm_json_free(pcRaw);
    return DM_ALLOC;
  }
  memcpy(*ppcOut, pcRaw, uLen);
  (*ppcOut)[uLen] = '\0';
  dm_json_free(pcRaw);
  return DM_OK;
}

static bool_t cl_sync__arr_append_str(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                      dm_in const char *pcStr, dm_in bool_t bComma)
{
  size_t uSL = (NULL != pcStr) ? strlen(pcStr) : 0u;
  size_t uNeed = (uSL * 6u) + 8u;
  size_t uI = 0u;
  if ((*puLen + uNeed) > *puCap)
  {
    size_t uNC = (*puCap == 0u) ? 256u : (*puCap * 2u);
    char *pcN = NULL;
    while (uNC < (*puLen + uNeed))
    {
      uNC *= 2u;
    }
    pcN = (NULL == *ppcBuf) ? (char *)dm_malloc_tag(uNC, DM_MEM_TAG_SCENARIO)
                            : (char *)dm_realloc_tag(*ppcBuf, uNC);
    if (NULL == pcN)
    {
      return DM_FALSE;
    }
    *ppcBuf = pcN;
    *puCap = uNC;
  }
  if (DM_TRUE == bComma)
  {
    (*ppcBuf)[(*puLen)++] = ',';
  }
  (*ppcBuf)[(*puLen)++] = '"';
  for (uI = 0u; uI < uSL; uI++)
  {
    unsigned char u8Ch = (unsigned char)pcStr[uI];
    if (('"' == u8Ch) || ('\\' == u8Ch))
    {
      (*ppcBuf)[(*puLen)++] = '\\';
      (*ppcBuf)[(*puLen)++] = (char)u8Ch;
    }
    else if (u8Ch < 0x20u)
    {
      int iN = snprintf(*ppcBuf + *puLen, 7u, "\\u%04x", (unsigned)u8Ch);
      if (iN > 0)
      {
        *puLen += (size_t)iN;
      }
    }
    else
    {
      (*ppcBuf)[(*puLen)++] = (char)u8Ch;
    }
  }
  (*ppcBuf)[(*puLen)++] = '"';
  (*ppcBuf)[*puLen] = '\0';
  return DM_TRUE;
}

int bf__cluster_digest_sql_db(dm_in dm_db_st *pstDb, dm_in const char *pcType,
                              dm_in const char *pcSql, dm_out bf_sync_digest_st *pstOut)
{
  dm_stmt_st *pstS = NULL;
  char *pcBuf = (char *)dm_malloc_tag(256u, DM_MEM_TAG_SCENARIO);
  size_t uLen = 1u;
  size_t uCap = 256u;
  dm_sha256_ctx_t stSha;
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  int iRc = DM_OK;

  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acEntityType, sizeof(pstOut->acEntityType), pcType);
  if (NULL == pcBuf)
  {
    return DM_ALLOC;
  }
  pcBuf[0] = '[';
  pcBuf[1] = '\0';
  dm_sha256_init(&stSha);
  iRc = dm_db_prep(pstDb, pcSql, &pstS);
  if (DM_OK != iRc)
  {
    dm_free_tag(pcBuf);
    return iRc;
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    const char *pcU = dm_db_col_text(pstS, 0);
    if ((NULL != pcU) && ('\0' != pcU[0]))
    {
      (void)dm_sha256_update(&stSha, pcU, strlen(pcU));
      (void)dm_sha256_update(&stSha, "\n", 1u);
      if (!cl_sync__arr_append_str(&pcBuf, &uLen, &uCap, pcU,
                                   (pstOut->u32LiveCount > 0u) ? DM_TRUE : DM_FALSE))
      {
        dm_db_finalize(pstS);
        dm_free_tag(pcBuf);
        return DM_ALLOC;
      }
      pstOut->u32LiveCount++;
    }
  }
  dm_db_finalize(pstS);
  if (DM_OK != iRc)
  {
    dm_free_tag(pcBuf);
    return iRc;
  }
  if ((uLen + 2u) > uCap)
  {
    char *pcN = (char *)dm_realloc_tag(pcBuf, uLen + 2u);
    if (NULL == pcN)
    {
      dm_free_tag(pcBuf);
      return DM_ALLOC;
    }
    pcBuf = pcN;
  }
  pcBuf[uLen++] = ']';
  pcBuf[uLen] = '\0';
  dm_sha256_final(&stSha, au8Dig);
  (void)dm_sha256_to_hex(au8Dig, pstOut->acSha256Hex, sizeof(pstOut->acSha256Hex));
  pstOut->pcLiveUidsJson = pcBuf;
  return DM_OK;
}

static int cl_sync__avatar_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                  dm_out char **ppcOut, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  int iRc = DM_OK;
  (void)pcUid;
  (void)pvCtx;
  iRc =
      dm_db_prep(pstDb, "SELECT avatar_json, updated_ms FROM dev_account_state WHERE id=1;", &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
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
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "avatar_json", dm_db_col_text(pstS, 0));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", dm_db_col_int64(pstS, 1));
  dm_db_finalize(pstS);
  return cl_sync__write_mut(pstDoc, ppcOut);
}

static int cl_sync__avatar_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                    dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc =
      dm_json_read(pcJson, strlen(pcJson), BF_CLUSTER_AVATAR_JSON_MAX + 512u, &iErr);
  const dm_json_val_t *pstR = NULL;
  const char *pcAv = NULL;
  dm_stmt_st *pstS = NULL;
  int64 i64Upd = 0;
  int iRc = DM_OK;
  (void)pcUid;
  (void)pvCtx;
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  pcAv = dm_json_str(pstR, "/avatar_json", "{}");
  i64Upd = dm_json_int(pstR, "/updated_ms", bf__cluster_now_wall_ms());
  if (strlen(pcAv) > BF_CLUSTER_AVATAR_JSON_MAX)
  {
    dm_json_doc_free(pstDoc);
    return DM_OVERFLOW;
  }
  iRc = dm_db_prep(pstDb, "UPDATE dev_account_state SET avatar_json=?1, updated_ms=?2 WHERE id=1;",
                   &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcAv, -1);
    (void)dm_db_bind_int64(pstS, 2, i64Upd);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if ((DM_OK == iRc) && (DM_TRUE == g_stCluster.bInited))
  {
    size_t uLen = strlen(pcAv);
    char *pcCopy = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL != pcCopy)
    {
      memcpy(pcCopy, pcAv, uLen + 1u);
      if (NULL != g_stCluster.pcAvatarJson)
      {
        dm_free_tag(g_stCluster.pcAvatarJson);
      }
      g_stCluster.pcAvatarJson = pcCopy;
      g_stCluster.stAccount.u32AvatarJsonLen = (uint32)uLen;
      g_stCluster.stAccount.i64UpdatedMs = i64Upd;
    }
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

static int cl_sync__avatar_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                  dm_io void *pvCtx)
{
  (void)pvCtx;
  return bf__cluster_digest_sql_db(
      pstDb, "account_avatar",
      "SELECT 'account_avatar' FROM dev_account_state WHERE id=1 AND avatar_json != '{}';", pstOut);
}

static int cl_sync__pol_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_out char **ppcOut,
                               dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  int iRc = DM_OK;
  (void)pvCtx;
  iRc = dm_db_prep(
      pstDb, "SELECT sync_enabled, updated_ms FROM dev_proj_sync_policy WHERE proj_uid=?1;", &pstS);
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
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "proj_uid", pcUid);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "sync_enabled", dm_db_col_int(pstS, 0));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", dm_db_col_int64(pstS, 1));
  dm_db_finalize(pstS);
  return cl_sync__write_mut(pstDoc, ppcOut);
}

static int cl_sync__pol_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                 dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 8192u, &iErr);
  const dm_json_val_t *pstR = NULL;
  dm_stmt_st *pstS = NULL;
  bool_t bEn = DM_TRUE;
  int64 i64Upd = 0;
  int iRc = DM_OK;
  (void)pvCtx;
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  bEn = (0 != dm_json_int(pstR, "/sync_enabled", 1)) ? DM_TRUE : DM_FALSE;
  i64Upd = dm_json_int(pstR, "/updated_ms", bf__cluster_now_wall_ms());
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO dev_proj_sync_policy(proj_uid, sync_enabled, updated_ms) "
                   "VALUES(?1,?2,?3) ON CONFLICT(proj_uid) DO UPDATE SET "
                   "sync_enabled=excluded.sync_enabled, updated_ms=excluded.updated_ms "
                   "WHERE excluded.updated_ms >= dev_proj_sync_policy.updated_ms;",
                   &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    (void)dm_db_bind_int(pstS, 2, (DM_TRUE == bEn) ? 1 : 0);
    (void)dm_db_bind_int64(pstS, 3, i64Upd);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if ((DM_OK == iRc) && (dm_db_changes(pstDb) > 0) && (DM_TRUE == g_stCluster.bInited))
  {
    uint32 u32I = 0u;
    bf__cluster_sync_pol_slot_st *pstSlot = NULL;
    for (u32I = 0u; u32I < BF_CLUSTER_SYNC_POLICY_MAX; u32I++)
    {
      if ((DM_TRUE == g_stCluster.astSyncPols[u32I].bUsed) &&
          (0 == strcmp(g_stCluster.astSyncPols[u32I].stPol.acProjUID, pcUid)))
      {
        pstSlot = &g_stCluster.astSyncPols[u32I];
        break;
      }
      if ((NULL == pstSlot) && (DM_FALSE == g_stCluster.astSyncPols[u32I].bUsed))
      {
        pstSlot = &g_stCluster.astSyncPols[u32I];
      }
    }
    if (NULL != pstSlot)
    {
      pstSlot->bUsed = DM_TRUE;
      bf_str_copy(pstSlot->stPol.acProjUID, sizeof(pstSlot->stPol.acProjUID), pcUid);
      pstSlot->stPol.bSyncEnabled = bEn;
      pstSlot->stPol.i64UpdatedMs = i64Upd;
    }
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

static int cl_sync__pol_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                               dm_io void *pvCtx)
{
  (void)pvCtx;
  return bf__cluster_digest_sql_db(
      pstDb, "sync_policy", "SELECT proj_uid FROM dev_proj_sync_policy ORDER BY proj_uid;", pstOut);
}

static int cl_sync__set_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_out char **ppcOut,
                               dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  int iRc = DM_OK;
  (void)pcUid;
  (void)pvCtx;
  iRc = dm_db_prep(pstDb,
                   "SELECT policy_mode, preferred_primary_id, outage_timeout_sec, "
                   "relay_bw_limit_kbps, updated_ms FROM dev_cluster_state WHERE id=1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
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
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "policy_mode", dm_db_col_text(pstS, 0));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "preferred_primary_id", dm_db_col_text(pstS, 1));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "outage_timeout_sec", dm_db_col_int(pstS, 2));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "relay_bw_limit_kbps", dm_db_col_int(pstS, 3));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", dm_db_col_int64(pstS, 4));
  dm_db_finalize(pstS);
  return cl_sync__write_mut(pstDoc, ppcOut);
}

static int cl_sync__set_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                 dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 8192u, &iErr);
  const dm_json_val_t *pstR = NULL;
  dm_stmt_st *pstS = NULL;
  const char *pcMode = NULL;
  const char *pcPref = NULL;
  uint32 u32Out = BF_CLUSTER_DEFAULT_OUTAGE_S;
  uint32 u32Bw = 0u;
  int64 i64Upd = 0;
  int iRc = DM_OK;
  (void)pcUid;
  (void)pvCtx;
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  pcMode = dm_json_str(pstR, "/policy_mode", "auto_priority");
  pcPref = dm_json_str(pstR, "/preferred_primary_id", "");
  u32Out = (uint32)dm_json_u64(pstR, "/outage_timeout_sec", BF_CLUSTER_DEFAULT_OUTAGE_S);
  u32Bw = (uint32)dm_json_u64(pstR, "/relay_bw_limit_kbps", 0u);
  i64Upd = dm_json_int(pstR, "/updated_ms", bf__cluster_now_wall_ms());
  iRc = dm_db_prep(pstDb,
                   "UPDATE dev_cluster_state SET policy_mode=?1, preferred_primary_id=?2, "
                   "outage_timeout_sec=?3, relay_bw_limit_kbps=?4, updated_ms=?5 "
                   "WHERE id=1 AND ?5 >= updated_ms;",
                   &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcMode, -1);
    (void)dm_db_bind_text(pstS, 2, pcPref, -1);
    (void)dm_db_bind_int(pstS, 3, (int)u32Out);
    (void)dm_db_bind_int(pstS, 4, (int)u32Bw);
    (void)dm_db_bind_int64(pstS, 5, i64Upd);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if ((DM_OK == iRc) && (dm_db_changes(pstDb) > 0) && (DM_TRUE == g_stCluster.bInited))
  {
    bf_str_copy(g_stCluster.stStatus.acPolicyMode, sizeof(g_stCluster.stStatus.acPolicyMode),
                pcMode);
    bf_str_copy(g_stCluster.stStatus.acPreferredPrimaryID,
                sizeof(g_stCluster.stStatus.acPreferredPrimaryID), pcPref);
    g_stCluster.stStatus.u32OutageTimeoutSec = u32Out;
    g_stCluster.stStatus.u32RelayBwLimitKbps = u32Bw;
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

static int cl_sync__set_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                               dm_io void *pvCtx)
{
  (void)pvCtx;
  return bf__cluster_digest_sql_db(pstDb, "cluster_settings",
                                   "SELECT 'settings' FROM dev_cluster_state WHERE id=1;", pstOut);
}

bool_t bf__cluster_node_meta_changed(dm_in const bf_cluster_node_st *pstA,
                                     dm_in const bf_cluster_node_st *pstB)
{
  const char *pcHarnA = ('\0' != pstA->acHarnessesJson[0]) ? pstA->acHarnessesJson : "[]";
  const char *pcHarnB = ('\0' != pstB->acHarnessesJson[0]) ? pstB->acHarnessesJson : "[]";

  if ((pstA->bOnline != pstB->bOnline) || (pstA->u32RoleTier != pstB->u32RoleTier) ||
      (pstA->bIsMetered != pstB->bIsMetered))
  {
    return DM_TRUE;
  }
  if ((0 != strcmp(pstA->acName, pstB->acName)) || (0 != strcmp(pstA->acOs, pstB->acOs)) ||
      (0 != strcmp(pstA->acFormFactor, pstB->acFormFactor)) || (0 != strcmp(pcHarnA, pcHarnB)))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

int bf_cluster_node_mark_offline(dm_in const char *pcDeviceID)
{
  bf__cluster_node_slot_st *pstSlot = NULL;

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pcDeviceID) || ('\0' == pcDeviceID[0]))
  {
    return DM_INVALID;
  }
  if (0 == strcmp(pcDeviceID, g_stCluster.stStatus.acLocalDeviceID))
  {
    return DM_OK;
  }
  pstSlot = bf__cluster_find_node(pcDeviceID);
  if ((NULL != pstSlot) && (DM_TRUE == pstSlot->stNode.bOnline))
  {
    pstSlot->stNode.bOnline = DM_FALSE;
    pstSlot->stNode.i64UpdatedMs = bf__cluster_now_wall_ms();
    pstSlot->i64LastSavedMs = pstSlot->stNode.i64UpdatedMs;
    (void)bf__cluster_submit_save_node(&pstSlot->stNode);
    bf__cluster_emit_node_offline(pstSlot->stNode.acDeviceID);
  }
  (void)bf_cluster_reconcile_role();
  return DM_OK;
}

static int cl_sync__node_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                dm_out char **ppcOut, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  int iRc = DM_OK;
  (void)pvCtx;
  iRc = dm_db_prep(pstDb,
                   "SELECT device_id, name, os, device_form_factor, role_tier, is_metered, "
                   "online, harnesses_json, last_sync_seq, "
                   "updated_ms FROM dev_node WHERE device_id=?1;",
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
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "name", dm_db_col_text(pstS, 1));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "os", dm_db_col_text(pstS, 2));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "device_form_factor", dm_db_col_text(pstS, 3));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "role_tier", dm_db_col_int(pstS, 4));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "is_metered", dm_db_col_int(pstS, 5));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "online", dm_db_col_int(pstS, 6));
  /* BF-382: addr_lan 强依赖观测视角（LAN/WSL 桥/环回），严禁跨节点同步以免 3 节点乒乓震荡 */
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "harnesses_json", dm_db_col_text(pstS, 7));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "last_sync_seq", dm_db_col_int64(pstS, 8));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", dm_db_col_int64(pstS, 9));
  dm_db_finalize(pstS);
  return cl_sync__write_mut(pstDoc, ppcOut);
}

static int bf__cluster_exec_del_dev_db(dm_in dm_db_st *pstDb, dm_in const char *pcDevID,
                                       dm_in bool_t bRecordTombstone);
static int cl_sync__node_del_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_io void *pvCtx);

static int cl_sync__node_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                  dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 8192u, &iErr);
  const dm_json_val_t *pstR = NULL;
  dm_stmt_st *pstS = NULL;
  bf_cluster_node_st stN;
  int iRc = DM_OK;

  (void)pvCtx;
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  memset(&stN, 0, sizeof(stN));
  bf_str_copy(stN.acDeviceID, sizeof(stN.acDeviceID), dm_json_str(pstR, "/device_id", pcUid));
  if (('\0' == stN.acDeviceID[0]) ||
      ((DM_TRUE == g_stCluster.bInited) &&
       (0 == strcmp(stN.acDeviceID, g_stCluster.stStatus.acLocalDeviceID))))
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  if (DM_TRUE == dm_json_bool(pstR, "/deleted", DM_FALSE))
  {
    dm_json_doc_free(pstDoc);
    (void)sync_record_delete_tombstone_db(pstDb, "dev_node", stN.acDeviceID);
    return cl_sync__node_del_db(pstDb, stN.acDeviceID, pvCtx);
  }
  bf_str_copy(stN.acName, sizeof(stN.acName), dm_json_str(pstR, "/name", stN.acDeviceID));
  bf_str_copy(stN.acOs, sizeof(stN.acOs), dm_json_str(pstR, "/os", "unknown"));
  bf_str_copy(stN.acFormFactor, sizeof(stN.acFormFactor),
              dm_json_str(pstR, "/device_form_factor", "desktop"));
  stN.u32RoleTier = (uint32)dm_json_u64(pstR, "/role_tier", BF_ROLE_TIER_DESKTOP);
  stN.bIsMetered = (0 != dm_json_int(pstR, "/is_metered", 0)) ? DM_TRUE : DM_FALSE;
  stN.bOnline = (0 != dm_json_int(pstR, "/online", 0)) ? DM_TRUE : DM_FALSE;
  stN.u32RttMs = (uint32)dm_json_u64(pstR, "/rtt_ms", 0u);
  /* BF-382 / BF-550: 忽略远端同步的 addr_lan 与旧节点可能携带的 /addr_tsnet */
  stN.acAddrLan[0] = '\0';
  bf_str_copy(stN.acHarnessesJson, sizeof(stN.acHarnessesJson),
              dm_json_str(pstR, "/harnesses_json", "[]"));
  stN.u64LastSyncSeq = (uint64)dm_json_int(pstR, "/last_sync_seq", 0);
  stN.i64LastSeenMs =
      (DM_TRUE == stN.bOnline) ? bf__cluster_now_wall_ms() : dm_json_int(pstR, "/last_seen_ms", 0);
  stN.i64UpdatedMs = dm_json_int(pstR, "/updated_ms", stN.i64LastSeenMs);
  dm_json_doc_free(pstDoc);

  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO dev_node(device_id, name, os, device_form_factor, role_tier, is_metered, "
      "online, rtt_ms, addr_lan, harnesses_json, last_sync_seq, last_seen_ms, "
      "updated_ms) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13) "
      "ON CONFLICT(device_id) DO UPDATE SET name=excluded.name, os=excluded.os, "
      "device_form_factor=excluded.device_form_factor, role_tier=excluded.role_tier, "
      "is_metered=excluded.is_metered, "
      "online=CASE WHEN dev_node.online=1 THEN 1 "
      "WHEN excluded.online=1 AND excluded.updated_ms>dev_node.updated_ms THEN 1 ELSE 0 END, "
      "harnesses_json=CASE WHEN excluded.harnesses_json NOT IN ('','[]') "
      "THEN excluded.harnesses_json ELSE dev_node.harnesses_json END, "
      "last_sync_seq=MAX(dev_node.last_sync_seq, excluded.last_sync_seq), "
      "last_seen_ms=CASE WHEN excluded.online=1 AND excluded.updated_ms>dev_node.updated_ms "
      "AND (dev_node.online=0 OR excluded.last_seen_ms>=dev_node.last_seen_ms+15000) "
      "THEN MAX(dev_node.last_seen_ms,excluded.last_seen_ms) ELSE dev_node.last_seen_ms END, "
      "updated_ms=MAX(dev_node.updated_ms, excluded.updated_ms) "
      "WHERE (excluded.updated_ms >= dev_node.updated_ms AND "
      "(dev_node.name!=excluded.name OR dev_node.os!=excluded.os OR "
      "dev_node.device_form_factor!=excluded.device_form_factor OR "
      "dev_node.role_tier!=excluded.role_tier OR dev_node.is_metered!=excluded.is_metered OR "
      "(excluded.harnesses_json NOT IN ('','[]') AND "
      "dev_node.harnesses_json!=excluded.harnesses_json) OR "
      "excluded.last_sync_seq>dev_node.last_sync_seq)) OR "
      "(excluded.online=1 AND excluded.updated_ms>dev_node.updated_ms AND "
      "(dev_node.online=0 OR excluded.last_seen_ms>=dev_node.last_seen_ms+15000)) OR "
      "(dev_node.harnesses_json IN ('','[]') AND excluded.harnesses_json NOT IN ('','[]'));",
      &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, stN.acDeviceID, -1);
    (void)dm_db_bind_text(pstS, 2, stN.acName, -1);
    (void)dm_db_bind_text(pstS, 3, stN.acOs, -1);
    (void)dm_db_bind_text(pstS, 4, stN.acFormFactor, -1);
    (void)dm_db_bind_int(pstS, 5, (int)stN.u32RoleTier);
    (void)dm_db_bind_int(pstS, 6, (DM_TRUE == stN.bIsMetered) ? 1 : 0);
    (void)dm_db_bind_int(pstS, 7, (DM_TRUE == stN.bOnline) ? 1 : 0);
    (void)dm_db_bind_int(pstS, 8, (int)stN.u32RttMs);
    (void)dm_db_bind_text(pstS, 9, stN.acAddrLan, -1);
    (void)dm_db_bind_text(pstS, 10, stN.acHarnessesJson, -1);
    (void)dm_db_bind_int64(pstS, 11, (int64)stN.u64LastSyncSeq);
    (void)dm_db_bind_int64(pstS, 12, stN.i64LastSeenMs);
    (void)dm_db_bind_int64(pstS, 13, stN.i64UpdatedMs);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if (DM_OK == iRc)
  {
    bf__cluster_queue_node_mem_op(DM_FALSE, &stN);
  }
  return iRc;
}

static int cl_sync__node_del_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_io void *pvCtx)
{
  bf_cluster_node_st stN;
  int iRc = DM_OK;

  (void)pvCtx;
  if ((NULL == pstDb) || (NULL == pcUid) || ('\0' == pcUid[0]) ||
      ((DM_TRUE == g_stCluster.bInited) &&
       (0 == strcmp(pcUid, g_stCluster.stStatus.acLocalDeviceID))))
  {
    return DM_OK;
  }
  iRc = bf__cluster_exec_del_dev_db(pstDb, pcUid, DM_FALSE);
  if (DM_OK == iRc)
  {
    memset(&stN, 0, sizeof(stN));
    bf_str_copy(stN.acDeviceID, sizeof(stN.acDeviceID), pcUid);
    bf__cluster_queue_node_mem_op(DM_TRUE, &stN);
    bf__cluster_queue_transport_remove_peer(pcUid);
  }
  return iRc;
}

static int cl_sync__node_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                dm_io void *pvCtx)
{
  (void)pvCtx;
  return bf__cluster_digest_sql_db(pstDb, "dev_node", "SELECT device_id FROM dev_node ORDER BY 1;",
                                   pstOut);
}

static void cl_sync__node_after_commit(dm_in uint32 u32AppliedCount, dm_io void *pvCtx)
{
  (void)u32AppliedCount;
  (void)pvCtx;
  bf__cluster_drain_node_mem_ops();
  bf__cluster_drain_transport_remove_peers();
}

void bf__cluster_sync_register(void)
{
  bf_sync_entity_reg_st astRegs[4];
  uint32 u32I = 0u;

  memset(astRegs, 0, sizeof(astRegs));
  astRegs[0].pcEntityType = "account_avatar";
  astRegs[0].u32SchemaVer = 1u;
  astRegs[0].pfSerialize = cl_sync__avatar_ser_db;
  astRegs[0].pfApply = cl_sync__avatar_apply_db;
  astRegs[0].pfDigest = cl_sync__avatar_dig_db;
  astRegs[0].bProjectScoped = DM_FALSE;

  astRegs[1].pcEntityType = "sync_policy";
  astRegs[1].u32SchemaVer = 1u;
  astRegs[1].pfSerialize = cl_sync__pol_ser_db;
  astRegs[1].pfApply = cl_sync__pol_apply_db;
  astRegs[1].pfDigest = cl_sync__pol_dig_db;
  astRegs[1].bProjectScoped = DM_FALSE;

  astRegs[2].pcEntityType = "cluster_settings";
  astRegs[2].u32SchemaVer = 1u;
  astRegs[2].pfSerialize = cl_sync__set_ser_db;
  astRegs[2].pfApply = cl_sync__set_apply_db;
  astRegs[2].pfDigest = cl_sync__set_dig_db;
  astRegs[2].bProjectScoped = DM_FALSE;

  astRegs[3].pcEntityType = "dev_node";
  astRegs[3].u32SchemaVer = 1u;
  astRegs[3].pfSerialize = cl_sync__node_ser_db;
  astRegs[3].pfApply = cl_sync__node_apply_db;
  astRegs[3].pfDelete = cl_sync__node_del_db;
  astRegs[3].pfDigest = cl_sync__node_dig_db;
  astRegs[3].pfAfterCommit = cl_sync__node_after_commit;
  astRegs[3].bProjectScoped = DM_FALSE;

  for (u32I = 0u; u32I < 4u; u32I++)
  {
    (void)sync_register_entity(&astRegs[u32I]);
  }
  bf__cluster_token_sync_register();
}

const char *bf_cluster_avatar_get(void)
{
  if ((DM_TRUE != g_stCluster.bInited) || (NULL == g_stCluster.pcAvatarJson))
  {
    return "";
  }
  return g_stCluster.pcAvatarJson;
}

int bf_cluster_sync_policy_get(dm_in const char *pcProjUID, dm_out bool_t *pbSyncEnabled)
{
  uint32 u32I = 0u;

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pcProjUID) || (NULL == pbSyncEnabled))
  {
    return DM_INVALID;
  }
  for (u32I = 0u; u32I < BF_CLUSTER_SYNC_POLICY_MAX; u32I++)
  {
    if ((DM_TRUE == g_stCluster.astSyncPols[u32I].bUsed) &&
        (0 == strcmp(g_stCluster.astSyncPols[u32I].stPol.acProjUID, pcProjUID)))
    {
      *pbSyncEnabled = g_stCluster.astSyncPols[u32I].stPol.bSyncEnabled;
      return DM_OK;
    }
  }
  *pbSyncEnabled = DM_TRUE;
  return DM_OK;
}

int bf_cluster_sync_policy_list(dm_out bf_proj_sync_policy_st *pastOut, dm_in uint32 u32MaxOut,
                                dm_out uint32 *pu32OutCount)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pu32OutCount))
  {
    return DM_INVALID;
  }
  for (u32I = 0u; u32I < BF_CLUSTER_SYNC_POLICY_MAX; u32I++)
  {
    if (DM_TRUE != g_stCluster.astSyncPols[u32I].bUsed)
    {
      continue;
    }
    if ((NULL != pastOut) && (u32Cnt < u32MaxOut))
    {
      pastOut[u32Cnt] = g_stCluster.astSyncPols[u32I].stPol;
    }
    u32Cnt++;
  }
  *pu32OutCount = u32Cnt;
  return DM_OK;
}

/* ========================================================================== */
/* BF-354: 物理主机去重、24h 离线幽灵节点清理与手动移除离线节点                  */
/* ========================================================================== */

typedef struct bf__cluster_del_node_job
{
  char acDeviceID[BF_CLUSTER_DEV_ID_CAP];
  bool_t bSkipIfBotBound;
  bool_t bDeleted;
  bool_t bEmitSync;
} bf__cluster_del_node_job_st;

static bool_t bf__cluster_is_loopback_host(dm_in const char *pcHost)
{
  if ((NULL == pcHost) || ('\0' == pcHost[0]))
  {
    return DM_TRUE;
  }
  return ((0 == strcmp(pcHost, "127.0.0.1")) || (0 == strcmp(pcHost, "localhost")) ||
          (0 == strcmp(pcHost, "::1")) || (0 == strcmp(pcHost, "0.0.0.0")))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf__cluster_os_compatible(dm_in const char *pcA, dm_in const char *pcB)
{
  if ((NULL == pcA) || ('\0' == pcA[0]) || (0 == strcmp(pcA, "unknown")) || (NULL == pcB) ||
      ('\0' == pcB[0]) || (0 == strcmp(pcB, "unknown")))
  {
    return DM_TRUE;
  }
  return (0 == strcmp(pcA, pcB)) ? DM_TRUE : DM_FALSE;
}

static int bf__cluster_exec_del_dev_db(dm_in dm_db_st *pstDb, dm_in const char *pcDevID,
                                       dm_in bool_t bRecordTombstone)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, "DELETE FROM dev_node WHERE device_id=?1;", &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcDevID, -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if ((DM_OK == iRc) &&
      (DM_OK ==
       dm_db_prep(pstDb, "DELETE FROM bot_managed_device WHERE target_device_id=?1;", &pstS)))
  {
    (void)dm_db_bind_text(pstS, 1, pcDevID, -1);
    (void)dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if ((DM_OK == iRc) && (DM_TRUE == bRecordTombstone))
    iRc = sync_record_delete_tombstone_db(pstDb, "dev_node", pcDevID);
  return iRc;
}

static int bf__cluster_del_batch_tx_db(dm_in dm_db_st *pstDb,
                                       dm_in const char (*paacDevs)[BF_CLUSTER_DEV_ID_CAP],
                                       dm_in uint32 u32Cnt)
{
  int iRc = dm_db_begin(pstDb);
  uint32 u32I = 0u;
  if (DM_OK != iRc)
    return iRc;
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Cnt); u32I++)
    iRc = bf__cluster_exec_del_dev_db(pstDb, paacDevs[u32I], DM_TRUE);
  if (DM_OK == iRc)
    return dm_db_commit(pstDb);
  dm_db_rollback(pstDb);
  return iRc;
}

static int bf__cluster_del_node_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__cluster_del_node_job_st *pstJ = (bf__cluster_del_node_job_st *)pvUser;
  char aacOne[1][BF_CLUSTER_DEV_ID_CAP];
  int iRc = DM_OK;
  if ((NULL == pstDb) || (NULL == pstJ) || ('\0' == pstJ->acDeviceID[0]))
    return DM_INVALID;
  if (DM_TRUE == pstJ->bSkipIfBotBound)
  {
    dm_stmt_st *pstChk = NULL;
    bool_t bBound = DM_FALSE;
    if (DM_OK ==
        dm_db_prep(pstDb, "SELECT 1 FROM chat_bot WHERE exec_device_id=?1 LIMIT 1;", &pstChk))
    {
      (void)dm_db_bind_text(pstChk, 1, pstJ->acDeviceID, -1);
      bBound = (DM_DB_ROW == dm_db_step(pstChk)) ? DM_TRUE : DM_FALSE;
      dm_db_finalize(pstChk);
    }
    if (DM_TRUE == bBound)
    {
      pstJ->bDeleted = DM_FALSE;
      return DM_OK;
    }
  }
  bf_str_copy(aacOne[0], sizeof(aacOne[0]), pstJ->acDeviceID);
  iRc = bf__cluster_del_batch_tx_db(pstDb, (const char (*)[BF_CLUSTER_DEV_ID_CAP])aacOne, 1u);
  pstJ->bDeleted = (DM_OK == iRc) ? DM_TRUE : DM_FALSE;
  return iRc;
}

static void bf__cluster_evict_one_mem(dm_in const char *pcDevID, dm_in bool_t bEmitSync)
{
  bf__cluster_node_slot_st *pstSlot = bf__cluster_find_node(pcDevID);
  char acEv[160];
  if (NULL != pstSlot)
    memset(pstSlot, 0, sizeof(*pstSlot));
  bf_svc_sync_transport_remove_peer(pcDevID);
  if (DM_TRUE == bEmitSync)
  {
    (void)sync_notify_delete("dev_node", pcDevID);
    (void)snprintf(acEv, sizeof(acEv), "{\"device_id\":\"%s\"}", pcDevID);
    bf__cluster_emit_event(BF_CLUSTER_TOPIC_DEV, "dev.node.removed", acEv);
  }
}

static void bf__cluster_del_node_db_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__cluster_del_node_job_st *pstJ = (bf__cluster_del_node_job_st *)pvUser;
  if (NULL == pstJ)
    return;
  if ((DM_OK == iRc) && (DM_TRUE == pstJ->bDeleted) && (DM_TRUE == g_stCluster.bInited))
    bf__cluster_evict_one_mem(pstJ->acDeviceID, pstJ->bEmitSync);
  dm_free_tag(pstJ);
}

static void bf__cluster_submit_del_node(dm_in const char *pcDevID, dm_in bool_t bSkipIfBotBound,
                                        dm_in bool_t bEmitSyncOnDone)
{
  dm_db_st *pstInitDb = dm_db_init_handle();
  bf__cluster_del_node_job_st *pstJ = NULL;
  if ((NULL == pcDevID) || ('\0' == pcDevID[0]))
    return;
  pstJ = (bf__cluster_del_node_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return;
  bf_str_copy(pstJ->acDeviceID, sizeof(pstJ->acDeviceID), pcDevID);
  pstJ->bSkipIfBotBound = bSkipIfBotBound;
  pstJ->bEmitSync = bEmitSyncOnDone;
  if (NULL != pstInitDb)
  {
    (void)bf__cluster_del_node_db_job(pstInitDb, pstJ);
    if (DM_TRUE == pstJ->bDeleted)
      bf__cluster_evict_one_mem(pstJ->acDeviceID, pstJ->bEmitSync);
    dm_free_tag(pstJ);
    return;
  }
  if (DM_OK != dm_db_submit(bf__cluster_del_node_db_job, bf__cluster_del_node_db_done, pstJ))
    dm_free_tag(pstJ);
}

void bf__cluster_dedup_host_nodes(dm_in const bf_cluster_node_st *pstOnlineNode)
{
  char acLanHost[64];
  uint16 u16P = 0u;
  uint32 u32I = 0u;

  if ((NULL == pstOnlineNode) || (DM_TRUE != pstOnlineNode->bOnline) ||
      (0 == strcmp(pstOnlineNode->acDeviceID, g_stCluster.stStatus.acLocalDeviceID)))
    return;
  memset(acLanHost, 0, sizeof(acLanHost));
  if ((DM_FALSE == bf__cluster_split_host_port(pstOnlineNode->acAddrLan, acLanHost,
                                               sizeof(acLanHost), &u16P)) ||
      (DM_TRUE == bf__cluster_is_loopback_host(acLanHost)))
    return;

  for (u32I = 0u; u32I < BF_CLUSTER_NODE_MAX; u32I++)
  {
    const bf_cluster_node_st *pstC = &g_stCluster.astNodes[u32I].stNode;
    char acCandHost[64];
    if ((DM_TRUE != g_stCluster.astNodes[u32I].bUsed) || (DM_TRUE == pstC->bOnline) ||
        (0 == strcmp(pstC->acDeviceID, pstOnlineNode->acDeviceID)) ||
        (0 == strcmp(pstC->acDeviceID, g_stCluster.stStatus.acLocalDeviceID)) ||
        (DM_FALSE == bf__cluster_os_compatible(pstOnlineNode->acOs, pstC->acOs)))
      continue;
    if ((DM_TRUE ==
         bf__cluster_split_host_port(pstC->acAddrLan, acCandHost, sizeof(acCandHost), &u16P)) &&
        (0 == strcmp(acCandHost, acLanHost)))
    {
      BF_DFX_INFO_RL(&g_stGhostDedupRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                     (&(bf_dfx_ctx_st){.pcOp = "CLUSTER_GHOST_DEDUP"}),
                     "ghost=%s online=%s host=%s", pstC->acDeviceID, pstOnlineNode->acDeviceID,
                     acLanHost);
      bf__cluster_submit_del_node(pstC->acDeviceID, DM_TRUE, DM_TRUE);
    }
  }
}

int bf__cluster_prune_ghosts_db(dm_in dm_db_st *pstDb, dm_in const char *pcLocalDev,
                                dm_in int64 i64CutoffMs,
                                dm_out char (*paacPruned)[BF_CLUSTER_DEV_ID_CAP],
                                dm_in uint32 u32Cap, dm_out uint32 *pu32Cnt)
{
  dm_stmt_st *pstSel = NULL;
  if (NULL != pu32Cnt)
    *pu32Cnt = 0u;
  if ((NULL == pstDb) || (NULL == pcLocalDev) || (i64CutoffMs <= 0) || (NULL == paacPruned) ||
      (0u == u32Cap) || (NULL == pu32Cnt))
    return DM_OK;
  if (DM_OK !=
      dm_db_prep(
          pstDb,
          "SELECT device_id FROM dev_node "
          "WHERE device_id != ?1 AND online = 0 AND last_seen_ms > 0 AND last_seen_ms < ?2 "
          "AND NOT EXISTS (SELECT 1 FROM chat_bot WHERE exec_device_id = dev_node.device_id);",
          &pstSel))
    return DM_OK;
  (void)dm_db_bind_text(pstSel, 1, pcLocalDev, -1);
  (void)dm_db_bind_int64(pstSel, 2, i64CutoffMs);
  while ((DM_DB_ROW == dm_db_step(pstSel)) && (*pu32Cnt < u32Cap))
  {
    const char *pcId = dm_db_col_text(pstSel, 0);
    if ((NULL != pcId) && ('\0' != pcId[0]))
      bf_str_copy(paacPruned[(*pu32Cnt)++], BF_CLUSTER_DEV_ID_CAP, pcId);
  }
  dm_db_finalize(pstSel);
  if ((*pu32Cnt > 0u) &&
      (DM_OK != bf__cluster_del_batch_tx_db(
                    pstDb, (const char (*)[BF_CLUSTER_DEV_ID_CAP])paacPruned, *pu32Cnt)))
    *pu32Cnt = 0u;
  return DM_OK;
}

void bf__cluster_evict_pruned_mem(dm_in const char (*paacPruned)[BF_CLUSTER_DEV_ID_CAP],
                                  dm_in uint32 u32Cnt)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    BF_DFX_INFO_RL(&g_stGhostPrunedRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "CLUSTER_GHOST_PRUNED"}), "dev_node=%s",
                   paacPruned[u32I]);
    bf__cluster_evict_one_mem(paacPruned[u32I], DM_TRUE);
  }
}

int bf_cluster_node_remove(dm_in const char *pcDeviceID)
{
  bf__cluster_node_slot_st *pstSlot = NULL;
  char acCopy[BF_CLUSTER_DEV_ID_CAP];
  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pcDeviceID) || ('\0' == pcDeviceID[0]))
    return DM_INVALID;
  if (0 == strcmp(pcDeviceID, g_stCluster.stStatus.acLocalDeviceID))
    return DM_PERM;
  pstSlot = bf__cluster_find_node(pcDeviceID);
  if (NULL == pstSlot)
    return DM_NOT_FOUND;
  if (DM_TRUE == pstSlot->stNode.bOnline)
    return DM_BUSY;
  bf_str_copy(acCopy, sizeof(acCopy), pcDeviceID);
  bf__cluster_evict_one_mem(acCopy, DM_FALSE);
  bf__cluster_submit_del_node(acCopy, DM_FALSE, DM_TRUE);
  return DM_OK;
}

int bf_cluster_node_prune_offline(dm_in int64 i64NowWallMs, dm_in int64 i64MaxAgeMs,
                                  dm_out uint32 *pu32RemovedOut)
{
  uint32 u32I = 0u;
  uint32 u32Submitted = 0u;
  if (NULL != pu32RemovedOut)
    *pu32RemovedOut = 0u;
  if (DM_TRUE != g_stCluster.bInited)
    return DM_LINK_ERR_STATE;
  for (u32I = 0u; u32I < BF_CLUSTER_NODE_MAX; u32I++)
  {
    const bf_cluster_node_st *pstN = &g_stCluster.astNodes[u32I].stNode;
    if ((DM_TRUE != g_stCluster.astNodes[u32I].bUsed) || (DM_TRUE == pstN->bOnline) ||
        (0 == strcmp(pstN->acDeviceID, g_stCluster.stStatus.acLocalDeviceID)))
      continue;
    if ((i64MaxAgeMs <= 0) || ((i64NowWallMs > pstN->i64LastSeenMs) &&
                               ((i64NowWallMs - pstN->i64LastSeenMs) > i64MaxAgeMs)))
    {
      bf__cluster_submit_del_node(pstN->acDeviceID, DM_TRUE, DM_TRUE);
      u32Submitted++;
    }
  }
  if (NULL != pu32RemovedOut)
    *pu32RemovedOut = u32Submitted;
  return DM_OK;
}
