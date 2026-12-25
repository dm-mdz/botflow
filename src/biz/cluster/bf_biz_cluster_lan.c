/**
 ******************************************************************************
 * @file    bf_biz_cluster_lan.c
 * @brief   B5 局域网 dm_udp 信标自动发现（P0-16）：
 *          事件驱动收包 + 10s 低频定时广播 + 单播应答探针，严格 0 空转 CPU、
 *          0 OS 条件宏/头文件，优雅关闭自动停定时器并释放 UDP 句柄。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.cluster.lan"

#include "bf_biz_cluster_priv.h"

#include <dm/screen.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_CLUSTER_LAN_BEACON_PORT_DEFAULT 45889u
#define BF_CLUSTER_LAN_INTERVAL_MS 10000u
#define BF_CLUSTER_LAN_RX_BUF_CAP 2048u
#define BF_CLUSTER_LAN_TAG_HEX_LEN 32u

typedef struct bf__cluster_lan_state
{
  bool_t bRunning;
  bool_t bLoopbackOnly;
  bool_t bTimerArmed;
  bool_t bSchedHeld;
  uint16 u16Port;
  dm_udp_st *pstUdp;
  char acRxScratch[BF_CLUSTER_LAN_RX_BUF_CAP];
} bf__cluster_lan_state_st;

static bf__cluster_lan_state_st g_stLan;
static uint32 g_u32LanClosing = 0u;
static uint16 g_u16LanHttpPort = 0u;
static uint16 g_u16LanSyncPort = 0u;

static bool_t bf__lan_env_eq(dm_in const char *pcName, dm_in const char *pcExpect)
{
  char acVal[64];
  size_t uSz = sizeof(acVal);

  if ((0 == dm_os_getenv(pcName, acVal, &uSz)) && (0 == strcmp(acVal, pcExpect)))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf__lan_is_loopback_only(void)
{
  if ((DM_TRUE == bf__lan_env_eq("BOTFLOW_BIND_LOOPBACK", "1")) ||
      (DM_TRUE == bf__lan_env_eq("BOTFLOW_LAN_BIND_HOST", "127.0.0.1")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static void bf__lan_on_handle_closed(dm_io dm_handle_st *pstH)
{
  if (g_u32LanClosing > 0u)
  {
    g_u32LanClosing--;
  }
  if (NULL != pstH)
  {
    dm_free_tag(pstH);
  }
}

static bool_t bf__lan_parse_ipv4(dm_in const char *pcIp, dm_out uint32 au32Oct[4])
{
  const char *pcP = pcIp;
  uint32 u32I = 0u;

  if ((NULL == pcIp) || ('\0' == pcIp[0]))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < 4u; u32I++)
  {
    uint32 u32Val = 0u;
    uint32 u32Digits = 0u;
    while ((*pcP >= '0') && (*pcP <= '9'))
    {
      u32Val = (u32Val * 10u) + (uint32)(*pcP - '0');
      if (u32Val > 255u)
      {
        return DM_FALSE;
      }
      u32Digits++;
      pcP++;
    }
    if (0u == u32Digits)
    {
      return DM_FALSE;
    }
    au32Oct[u32I] = u32Val;
    if (u32I < 3u)
    {
      if ('.' != *pcP)
      {
        return DM_FALSE;
      }
      pcP++;
    }
  }
  return (('\0' == *pcP) || (':' == *pcP)) ? DM_TRUE : DM_FALSE;
}

uint32 bf__cluster_lan_ip_rank(dm_in const char *pcIp)
{
  uint32 au32O[4];

  memset(au32O, 0, sizeof(au32O));
  if (DM_FALSE == bf__lan_parse_ipv4(pcIp, au32O))
  {
    return 0u;
  }
  if ((0u == au32O[0]) || (au32O[0] >= 224u))
  {
    return 0u;
  }
  if (127u == au32O[0])
  {
    if ((DM_TRUE == bf__lan_env_eq("BOTFLOW_LAN_LOOPBACK", "1")) ||
        (DM_TRUE == bf__lan_is_loopback_only()))
    {
      return 2u;
    }
    return 0u;
  }
  if ((169u == au32O[0]) && (254u == au32O[1]))
  {
    return 0u;
  }
  if ((198u == au32O[0]) && ((18u == au32O[1]) || (19u == au32O[1])))
  {
    return 0u;
  }
  if ((100u == au32O[0]) && (au32O[1] >= 64u) && (au32O[1] <= 127u))
  {
    return 0u;
  }
  if ((172u == au32O[0]) && (au32O[1] >= 16u) && (au32O[1] <= 31u))
  {
    return 1u;
  }
  return 2u;
}

void bf_cluster_lan_set_http_port(dm_in uint16 u16HttpPort)
{
  g_u16LanHttpPort = u16HttpPort;
}

void bf_cluster_lan_set_sync_port(dm_in uint16 u16SyncPort)
{
  g_u16LanSyncPort = u16SyncPort;
}

int bf_cluster_lan_group_tag_get(dm_out char *pcTagOut, dm_in size_t uCap)
{
  dm_crypto_hkdf_opt_st stHkdf;
  uint8 au8Tag[16];
  int iRc = DM_OK;

  if ((NULL == pcTagOut) || (uCap <= BF_CLUSTER_LAN_TAG_HEX_LEN))
  {
    return DM_INVALID;
  }
  pcTagOut[0] = '\0';
  if ((DM_TRUE != g_stCluster.bInited) || (DM_TRUE != g_stCluster.stAccount.bEnrolled) ||
      ('\0' == g_stCluster.stAccount.acGroupKeyRef[0]))
  {
    return DM_NOT_FOUND;
  }
  memset(&stHkdf, 0, sizeof(stHkdf));
  stHkdf.pu8Ikm = (const uint8 *)g_stCluster.stAccount.acGroupKeyRef;
  stHkdf.uIkmLen = strlen(g_stCluster.stAccount.acGroupKeyRef);
  stHkdf.pu8Salt = (const uint8 *)"bf_lan_v3";
  stHkdf.uSaltLen = 9u;
  stHkdf.pu8Info = (const uint8 *)"group_tag";
  stHkdf.uInfoLen = 9u;
  memset(au8Tag, 0, sizeof(au8Tag));
  iRc = dm_crypto_hkdf_sha256(&stHkdf, au8Tag, sizeof(au8Tag));
  if (DM_OK == iRc)
  {
    bf__cluster_hex_encode(au8Tag, sizeof(au8Tag), pcTagOut);
  }
  dm_crypto_zero(au8Tag, sizeof(au8Tag));
  return iRc;
}

static void bf__lan_alloc_cb(dm_io dm_handle_st *pstHandle, dm_in size_t uSuggested,
                             dm_out dm_buf_st *pstBuf)
{
  (void)pstHandle;
  (void)uSuggested;
  pstBuf->base = g_stLan.acRxScratch;
  pstBuf->len = sizeof(g_stLan.acRxScratch) - 1u;
}

static int bf__lan_build_beacon_json(dm_in const char *pcKind, dm_in const char *pcNonceOpt,
                                     dm_out char *pcOut, dm_in size_t uCap)
{
  dm_json_mut_doc_t *pstMut = dm_json_mut_new(DM_FALSE);
  dm_json_mut_val_t *pstObj = (NULL != pstMut) ? dm_json_mut_obj(pstMut) : NULL;
  char *pcRaw = NULL;
  size_t uLen = 0u;
  bf__cluster_node_slot_st *pstLocal = NULL;
  char acGroupTag[40];
  char acPubHex[DM_CRYPTO_ED25519_PUB_LEN * 2u + 1u];

  /* D3 硬红线：未登录账号绝不广播 LAN 信标，严禁携带明文账号名 */
  memset(acGroupTag, 0, sizeof(acGroupTag));
  if (DM_OK != bf_cluster_lan_group_tag_get(acGroupTag, sizeof(acGroupTag)))
  {
    if (NULL != pstMut)
    {
      dm_json_mut_free(pstMut);
    }
    return DM_NOT_FOUND;
  }

  if ((NULL == pstMut) || (NULL == pstObj))
  {
    if (NULL != pstMut)
      dm_json_mut_free(pstMut);
    return DM_ALLOC;
  }
  dm_json_mut_set_root(pstMut, pstObj);
  pstLocal = bf__cluster_find_node(g_stCluster.stStatus.acLocalDeviceID);

  (void)dm_json_mut_obj_add_str(pstMut, pstObj, "kind",
                                (NULL != pcKind) ? pcKind : "bf_lan_beacon");
  (void)dm_json_mut_obj_add_int(pstMut, pstObj, "v", 3);
  (void)dm_json_mut_obj_add_str(pstMut, pstObj, "group_tag", acGroupTag);
  (void)dm_json_mut_obj_add_str(pstMut, pstObj, "device_id", g_stCluster.stStatus.acLocalDeviceID);
  (void)dm_json_mut_obj_add_str(pstMut, pstObj, "name",
                                (NULL != pstLocal) ? pstLocal->stNode.acName
                                                   : g_stCluster.stStatus.acLocalDeviceID);
  (void)dm_json_mut_obj_add_str(pstMut, pstObj, "os",
                                ((NULL != pstLocal) && ('\0' != pstLocal->stNode.acOs[0]))
                                    ? pstLocal->stNode.acOs
                                    : dm_os_platform_tag());
  (void)dm_json_mut_obj_add_str(pstMut, pstObj, "form_factor",
                                (NULL != pstLocal) ? pstLocal->stNode.acFormFactor : "desktop");
  (void)dm_json_mut_obj_add_int(pstMut, pstObj, "role_tier",
                                (NULL != pstLocal) ? (int64)pstLocal->stNode.u32RoleTier
                                                   : (int64)BF_ROLE_TIER_DESKTOP);
  (void)dm_json_mut_obj_add_int(pstMut, pstObj, "cluster_epoch",
                                (int64)g_stCluster.stStatus.u64ClusterEpoch);
  (void)dm_json_mut_obj_add_str(pstMut, pstObj, "role",
                                (BF_CROLE_PRIMARY == g_stCluster.stStatus.eRole) ? "primary"
                                                                                 : "follower");
  (void)dm_json_mut_obj_add_str(pstMut, pstObj, "primary_device_id",
                                g_stCluster.stStatus.acPrimaryDeviceID);
  if (DM_TRUE == g_stCluster.bHasLocalKey)
  {
    memset(acPubHex, 0, sizeof(acPubHex));
    bf__cluster_hex_encode(g_stCluster.au8LocalEdPub, sizeof(g_stCluster.au8LocalEdPub), acPubHex);
    (void)dm_json_mut_obj_add_str(pstMut, pstObj, "ed25519_pub", acPubHex);
  }
  if (g_u16LanHttpPort > 0u)
  {
    (void)dm_json_mut_obj_add_int(pstMut, pstObj, "port", (int64)g_u16LanHttpPort);
  }
  if (g_u16LanSyncPort > 0u)
  {
    (void)dm_json_mut_obj_add_int(pstMut, pstObj, "sync_port", (int64)g_u16LanSyncPort);
  }
  if ((NULL != pcNonceOpt) && ('\0' != pcNonceOpt[0]))
  {
    (void)dm_json_mut_obj_add_str(pstMut, pstObj, "nonce", pcNonceOpt);
  }

  pcRaw = dm_json_write(pstMut, &uLen);
  dm_json_mut_free(pstMut);
  if (NULL == pcRaw)
    return DM_ALLOC;
  if ((uLen + 1u) > uCap)
  {
    dm_json_free(pcRaw);
    return DM_OVERFLOW;
  }
  memcpy(pcOut, pcRaw, uLen);
  pcOut[uLen] = '\0';
  dm_json_free(pcRaw);
  return DM_OK;
}

static void bf__lan_merge_beacon_fields(dm_in const dm_json_val_t *pstRoot,
                                        dm_in const char *pcDevID,
                                        dm_io bf_cluster_node_st *pstNode)
{
  const char *pcName = dm_json_str(pstRoot, "/name", "");
  const char *pcOs = dm_json_str(pstRoot, "/os", "");
  const char *pcForm = dm_json_str(pstRoot, "/form_factor", "");
  uint32 u32Tier = (uint32)dm_json_u64(pstRoot, "/role_tier", 0u);

  bf_str_copy(pstNode->acDeviceID, sizeof(pstNode->acDeviceID), pcDevID);
  if ('\0' != pcName[0])
  {
    bf_str_copy(pstNode->acName, sizeof(pstNode->acName), pcName);
  }
  else if ('\0' == pstNode->acName[0])
  {
    bf_str_copy(pstNode->acName, sizeof(pstNode->acName), pcDevID);
  }
  if (('\0' != pcOs[0]) && (0 != strcmp(pcOs, "unknown")))
  {
    bf_str_copy(pstNode->acOs, sizeof(pstNode->acOs), pcOs);
  }
  else if ('\0' == pstNode->acOs[0])
  {
    bf_str_copy(pstNode->acOs, sizeof(pstNode->acOs), "unknown");
  }
  if (('\0' != pcForm[0]) && (0 != strcmp(pcForm, "unknown")))
  {
    bf_str_copy(pstNode->acFormFactor, sizeof(pstNode->acFormFactor), pcForm);
  }
  else if ('\0' == pstNode->acFormFactor[0])
  {
    bf_str_copy(pstNode->acFormFactor, sizeof(pstNode->acFormFactor), "desktop");
  }
  if (0u != u32Tier)
  {
    pstNode->u32RoleTier = u32Tier;
  }
  else if (0u == pstNode->u32RoleTier)
  {
    pstNode->u32RoleTier = BF_ROLE_TIER_DESKTOP;
  }
}

static void bf__lan_maybe_add_allow(dm_in const bf_cluster_node_st *pstNode,
                                    dm_in const char *pcPubHex)
{
  bf_cluster_allow_ent_st stOld;
  bf_cluster_allow_ent_st stAllow;

  if ((NULL == pcPubHex) || (64u != strlen(pcPubHex)))
  {
    return;
  }
  memset(&stOld, 0, sizeof(stOld));
  if ((DM_TRUE == bf__cluster_copy_allow(pstNode->acDeviceID, &stOld)) &&
      (0 == strcmp(stOld.acEd25519PubHex, pcPubHex)) &&
      (0 == strcmp(stOld.acDeviceName, pstNode->acName)) &&
      (stOld.u32RoleTier == pstNode->u32RoleTier))
  {
    return;
  }
  memset(&stAllow, 0, sizeof(stAllow));
  bf_str_copy(stAllow.acDeviceID, sizeof(stAllow.acDeviceID), pstNode->acDeviceID);
  bf_str_copy(stAllow.acDeviceName, sizeof(stAllow.acDeviceName), pstNode->acName);
  stAllow.u32RoleTier = pstNode->u32RoleTier;
  bf_str_copy(stAllow.acEd25519PubHex, sizeof(stAllow.acEd25519PubHex), pcPubHex);
  bf_str_copy(stAllow.acX25519PubHex, sizeof(stAllow.acX25519PubHex), pcPubHex);
  (void)bf_cluster_allowlist_add(&stAllow);
}

static int bf__lan_apply_peer_beacon(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcDevID,
                                     dm_in const char *pcSrcIp, dm_in uint32 u32NewRank)
{
  bf_cluster_node_st stNode;
  bf__cluster_node_slot_st *pstOld = NULL;
  uint16 u16PeerPort = (uint16)dm_json_u64(pstRoot, "/port", 0u);
  uint16 u16PeerSyncPort = (uint16)dm_json_u64(pstRoot, "/sync_port", 0u);
  bool_t bHasSrcIp = ((NULL != pcSrcIp) && ('\0' != pcSrcIp[0])) ? DM_TRUE : DM_FALSE;
  bool_t bIsDirect = bf_svc_sync_is_direct_peer(pcDevID);
  bool_t bKeepOldLan = DM_FALSE;
  int iUpRc = DM_OK;

  memset(&stNode, 0, sizeof(stNode));
  pstOld = bf__cluster_find_node(pcDevID);
  if (NULL != pstOld)
  {
    stNode = pstOld->stNode;
  }
  bf__lan_merge_beacon_fields(pstRoot, pcDevID, &stNode);
  stNode.bOnline = DM_TRUE;
  stNode.i64LastSeenMs = bf__cluster_now_wall_ms();
  if (NULL == pstOld)
  {
    stNode.i64UpdatedMs = 0;
  }

  /* BF-446: 已直连对端收到 LAN 信标不覆写 addr_lan、不调 ensure_peer、无业务变更不写盘 */
  if ((DM_TRUE == bIsDirect) && (NULL != pstOld))
  {
    if (DM_FALSE == bf__cluster_node_meta_changed(&pstOld->stNode, &stNode))
    {
      pstOld->stNode.i64LastSeenMs = stNode.i64LastSeenMs;
      return DM_OK;
    }
    bKeepOldLan = DM_TRUE;
  }
  else if ((NULL != pstOld) && (DM_TRUE == pstOld->stNode.bOnline) &&
           (2u == bf__cluster_lan_ip_rank(pstOld->stNode.acAddrLan)) && (1u == u32NewRank))
  {
    /* BF-446: 旧物理 LAN 地址（rank=2）在线时禁止被 WSL/虚拟网卡地址（rank=1）覆盖 */
    bKeepOldLan = DM_TRUE;
  }

  if ((DM_TRUE == bHasSrcIp) && (DM_FALSE == bKeepOldLan))
  {
    if (u16PeerPort > 0u)
    {
      (void)snprintf(stNode.acAddrLan, sizeof(stNode.acAddrLan), "%s:%u", pcSrcIp,
                     (unsigned)u16PeerPort);
    }
    else
    {
      bf_str_copy(stNode.acAddrLan, sizeof(stNode.acAddrLan), pcSrcIp);
    }
  }
  bf__lan_maybe_add_allow(&stNode, dm_json_str(pstRoot, "/ed25519_pub", ""));

  iUpRc = bf_cluster_node_upsert(&stNode);
  if (DM_OK == iUpRc)
  {
    (void)bf_cluster_reconcile_role();
    if ((DM_FALSE == bIsDirect) && (DM_FALSE == bKeepOldLan) && (DM_TRUE == bHasSrcIp) &&
        ((u16PeerSyncPort > 0u) || (u16PeerPort > 0u)))
    {
      bf__cluster_notify_peer_discovered(stNode.acDeviceID, pcSrcIp, u16PeerSyncPort, u16PeerPort);
    }
  }
  return iUpRc;
}

int bf_cluster_lan_handle_beacon_json(dm_in const char *pcJson, dm_in size_t uLen,
                                      dm_in const char *pcSrcIp, dm_out bool_t *pbWantReply,
                                      dm_out char *pcNonceOut, dm_in size_t uNonceCap)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcKind = NULL;
  const char *pcDevID = NULL;
  const char *pcTag = NULL;
  char acLocalTag[40];
  uint32 u32NewRank = 0u;
  int iErr = DM_OK;
  int iRc = DM_OK;

  if (NULL != pbWantReply)
    *pbWantReply = DM_FALSE;
  if ((NULL != pcNonceOut) && (uNonceCap > 0u))
    pcNonceOut[0] = '\0';
  if ((DM_FALSE == g_stCluster.bInited) || (NULL == pcJson) || (0u == uLen) ||
      (uLen >= BF_CLUSTER_LAN_RX_BUF_CAP))
  {
    return DM_INVALID;
  }

  /* D3 账号隔离：未登录本机直接丢弃全部 LAN 信标，严禁写 dev_node */
  memset(acLocalTag, 0, sizeof(acLocalTag));
  if (DM_OK != bf_cluster_lan_group_tag_get(acLocalTag, sizeof(acLocalTag)))
  {
    return DM_PERM;
  }

  pstDoc = dm_json_read(pcJson, uLen, BF_CLUSTER_LAN_RX_BUF_CAP, &iErr);
  if (NULL == pstDoc)
    return DM_JSON_SYNTAX;
  pstRoot = dm_json_doc_root(pstDoc);
  pcKind = dm_json_str(pstRoot, "/kind", "");
  if ((0 != strcmp(pcKind, "bf_lan_beacon")) && (0 != strcmp(pcKind, "bf_lan_probe")) &&
      (0 != strcmp(pcKind, "bf_lan_reply")))
  {
    dm_json_doc_free(pstDoc);
    return DM_NOT_FOUND;
  }

  /* D3 常时间比对 HKDF group_tag，不匹配或缺失立即丢弃 */
  pcTag = dm_json_str(pstRoot, "/group_tag", "");
  if ((BF_CLUSTER_LAN_TAG_HEX_LEN != strlen(pcTag)) ||
      (DM_TRUE != dm_crypto_const_eq(pcTag, acLocalTag, BF_CLUSTER_LAN_TAG_HEX_LEN)))
  {
    dm_json_doc_free(pstDoc);
    return DM_PERM;
  }

  if (0 == strcmp(pcKind, "bf_lan_probe"))
  {
    if (NULL != pbWantReply)
      *pbWantReply = DM_TRUE;
    if ((NULL != pcNonceOut) && (uNonceCap > 0u))
    {
      bf_str_copy(pcNonceOut, uNonceCap, dm_json_str(pstRoot, "/nonce", ""));
    }
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }

  pcDevID = dm_json_str(pstRoot, "/device_id", "");
  if (('\0' == pcDevID[0]) || (0 == strcmp(pcDevID, g_stCluster.stStatus.acLocalDeviceID)))
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }

  if ((NULL != pcSrcIp) && ('\0' != pcSrcIp[0]))
  {
    u32NewRank = bf__cluster_lan_ip_rank(pcSrcIp);
    if (0u == u32NewRank)
    {
      dm_json_doc_free(pstDoc);
      return DM_OK;
    }
  }

  if ((0 == strcmp(pcKind, "bf_lan_beacon")) && (NULL != pbWantReply))
  {
    /* BF-336: 收到合法同群信标后立即单播回发 bf_lan_reply，打通防火墙单向可见场景 */
    *pbWantReply = DM_TRUE;
  }
  iRc = bf__lan_apply_peer_beacon(pstRoot, pcDevID, pcSrcIp, u32NewRank);
  dm_json_doc_free(pstDoc);
  return iRc;
}

static void bf__lan_on_udp_recv(dm_io dm_udp_st *pstHandle, dm_in ssize_t nRead,
                                dm_in const dm_buf_st *pstBuf, dm_in const struct sockaddr *pstAddr,
                                dm_in unsigned uFlags)
{
  char acSrcIp[64];
  char acNonce[64];
  bool_t bWantReply = DM_FALSE;

  (void)uFlags;
  if ((DM_FALSE == g_stLan.bRunning) || (pstHandle != g_stLan.pstUdp) || (nRead <= 0) ||
      (NULL == pstBuf) || (NULL == pstBuf->base) || (NULL == pstAddr))
    return;

  memset(acSrcIp, 0, sizeof(acSrcIp));
  (void)dm_ip4_name((const struct sockaddr_in *)pstAddr, acSrcIp, sizeof(acSrcIp));
  memset(acNonce, 0, sizeof(acNonce));
  if ((DM_OK == bf_cluster_lan_handle_beacon_json(pstBuf->base, (size_t)nRead, acSrcIp, &bWantReply,
                                                  acNonce, sizeof(acNonce))) &&
      (DM_TRUE == bWantReply))
  {
    char acReply[512];
    if (DM_OK == bf__lan_build_beacon_json("bf_lan_reply", acNonce, acReply, sizeof(acReply)))
    {
      dm_buf_st stSend = dm_buf_init(acReply, (unsigned int)strlen(acReply));
      (void)dm_udp_try_send(pstHandle, &stSend, 1u, pstAddr);
    }
  }
}

static void bf__lan_send_to_ip(dm_in const char *pcIp, dm_in uint16 u16Port,
                               dm_in const char *pcPayload, dm_in size_t uLen)
{
  struct sockaddr_in stDst;
  dm_buf_st stBuf;

  if (NULL == g_stLan.pstUdp)
  {
    return;
  }
  memset(&stDst, 0, sizeof(stDst));
  if (0 == dm_ip4_addr(pcIp, (int)u16Port, &stDst))
  {
    stBuf = dm_buf_init((char *)(uintptr_t)pcPayload, (unsigned int)uLen);
    (void)dm_udp_try_send(g_stLan.pstUdp, &stBuf, 1u, (const struct sockaddr *)&stDst);
  }
}

static void bf__lan_send_seed_unicasts(dm_in const char *pcPayload, dm_in size_t uLen)
{
  const char *pcSeeds = getenv("BOTFLOW_SYNC_SEEDS");
  const char *pcCur = pcSeeds;

  while ((NULL != pcCur) && ('\0' != *pcCur))
  {
    const char *pcEnd = NULL;
    char acHost[64];
    size_t uTokLen = 0u;
    const char *pcColon = NULL;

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
    uTokLen = (size_t)(pcEnd - pcCur);
    pcColon = (const char *)memchr(pcCur, ':', uTokLen);
    if (NULL != pcColon)
    {
      uTokLen = (size_t)(pcColon - pcCur);
    }
    if ((uTokLen > 0u) && (uTokLen < sizeof(acHost)))
    {
      memcpy(acHost, pcCur, uTokLen);
      acHost[uTokLen] = '\0';
      bf__lan_send_to_ip(acHost, g_stLan.u16Port, pcPayload, uLen);
    }
    pcCur = pcEnd;
  }
}

static bool_t bf__lan_ipv4_bcast_exists(dm_in char aacAddrs[][16], dm_in uint32 u32Cnt,
                                        dm_in const char *pcCand)
{
  for (uint32 u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(aacAddrs[u32I], pcCand))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static uint32 bf__lan_ipv4_broadcast_addrs(dm_out char aacAddrs[][16], dm_in uint32 u32Cap)
{
  dm_interface_address_st *pstIfs = NULL;
  int iCount = 0;
  uint32 u32Out = 0u;

  if ((NULL == aacAddrs) || (0u == u32Cap) || (0 != dm_interface_addresses(&pstIfs, &iCount)) ||
      (NULL == pstIfs) || (iCount <= 0))
  {
    return 0u;
  }
  for (int iIdx = 0; (iIdx < iCount) && (u32Out < u32Cap); iIdx++)
  {
    const uint8 *pu8Ip = NULL;
    const uint8 *pu8Mask = NULL;
    uint8 au8Bc[4];
    char acIp[16];

    if ((0 != pstIfs[iIdx].is_internal) || (AF_INET != pstIfs[iIdx].address.address4.sin_family))
    {
      continue;
    }
    pu8Ip = (const uint8 *)&pstIfs[iIdx].address.address4.sin_addr;
    pu8Mask = (const uint8 *)&pstIfs[iIdx].netmask.netmask4.sin_addr;
    if ((0u == pu8Ip[0]) || (127u == pu8Ip[0]) || ((169u == pu8Ip[0]) && (254u == pu8Ip[1])) ||
        ((198u == pu8Ip[0]) && (18u == (pu8Ip[1] & 0xFEu))))
    {
      continue;
    }
    if (((0u == pu8Mask[0]) && (0u == pu8Mask[1]) && (0u == pu8Mask[2]) && (0u == pu8Mask[3])) ||
        ((255u == pu8Mask[0]) && (255u == pu8Mask[1]) && (255u == pu8Mask[2]) &&
         (255u == pu8Mask[3])))
    {
      continue;
    }
    au8Bc[0] = (uint8)((pu8Ip[0] & pu8Mask[0]) | (~pu8Mask[0] & 0xFFu));
    au8Bc[1] = (uint8)((pu8Ip[1] & pu8Mask[1]) | (~pu8Mask[1] & 0xFFu));
    au8Bc[2] = (uint8)((pu8Ip[2] & pu8Mask[2]) | (~pu8Mask[2] & 0xFFu));
    au8Bc[3] = (uint8)((pu8Ip[3] & pu8Mask[3]) | (~pu8Mask[3] & 0xFFu));
    if ((255u == au8Bc[0]) && (255u == au8Bc[1]) && (255u == au8Bc[2]) && (255u == au8Bc[3]))
    {
      continue;
    }
    (void)snprintf(acIp, sizeof(acIp), "%u.%u.%u.%u", (unsigned)au8Bc[0], (unsigned)au8Bc[1],
                   (unsigned)au8Bc[2], (unsigned)au8Bc[3]);
    if (DM_FALSE == bf__lan_ipv4_bcast_exists(aacAddrs, u32Out, acIp))
    {
      memcpy(aacAddrs[u32Out], acIp, sizeof(acIp));
      u32Out++;
    }
  }
  dm_free_interface_addresses(pstIfs, iCount);
  return u32Out;
}

static void bf__lan_broadcast_once(void)
{
  char acPayload[512];
  char aacBcast[16][16];
  uint32 u32NB = 0u;
  uint32 u32I = 0u;
  size_t uLen = 0u;
  const char *pcIncVirt = NULL;
  bool_t bHasRank2 = DM_FALSE;
  bool_t bIncludeVirt = DM_FALSE;

  if ((DM_FALSE == g_stLan.bRunning) || (NULL == g_stLan.pstUdp) ||
      (DM_FALSE == g_stCluster.bInited))
  {
    return;
  }
  if (DM_OK != bf__lan_build_beacon_json("bf_lan_beacon", NULL, acPayload, sizeof(acPayload)))
  {
    return;
  }
  uLen = strlen(acPayload);

  if (DM_TRUE == g_stLan.bLoopbackOnly)
  {
    bf__lan_send_seed_unicasts(acPayload, uLen);
    bf__lan_send_to_ip("127.0.0.1", g_stLan.u16Port, acPayload, uLen);
    return;
  }

  /* BF-336 / BF-446: 分级过滤广播网卡（禁 rank=0；有物理 LAN rank=2 时跳过 WSL/虚拟网卡 rank=1） */
  u32NB = bf__lan_ipv4_broadcast_addrs(aacBcast, 16u);
  pcIncVirt = getenv("BOTFLOW_LAN_INCLUDE_VIRTUAL");
  bIncludeVirt = ((NULL != pcIncVirt) && (0 == strcmp(pcIncVirt, "1"))) ? DM_TRUE : DM_FALSE;
  for (u32I = 0u; u32I < u32NB; u32I++)
  {
    if (2u == bf__cluster_lan_ip_rank(aacBcast[u32I]))
    {
      bHasRank2 = DM_TRUE;
      break;
    }
  }
  for (u32I = 0u; u32I < u32NB; u32I++)
  {
    uint32 u32Rank = bf__cluster_lan_ip_rank(aacBcast[u32I]);
    if (0u == u32Rank)
    {
      continue;
    }
    if ((1u == u32Rank) && (DM_TRUE == bHasRank2) && (DM_FALSE == bIncludeVirt))
    {
      continue;
    }
    bf__lan_send_to_ip(aacBcast[u32I], g_stLan.u16Port, acPayload, uLen);
  }
  bf__lan_send_to_ip("255.255.255.255", g_stLan.u16Port, acPayload, uLen);
  bf__lan_send_seed_unicasts(acPayload, uLen);

  if (DM_TRUE == bf__lan_env_eq("BOTFLOW_LAN_LOOPBACK", "1"))
  {
    bf__lan_send_to_ip("127.0.0.1", g_stLan.u16Port, acPayload, uLen);
  }
}

void bf_cluster_lan_beacon_poke(void)
{
  bf__lan_broadcast_once();
}

static void bf__lan_on_timer(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  (void)pstCtx;
  (void)pvUser;
  if (DM_FALSE == g_stLan.bRunning)
  {
    return;
  }
  bf__lan_broadcast_once();
}

int bf_cluster_lan_beacon_start(dm_in uint16 u16Port)
{
  struct sockaddr_in stBind;
  dm_udp_st *pstUdp = NULL;
  bf_sched_job_req_st stReq;
  uint16 u16EffPort = (0u != u16Port) ? u16Port : (uint16)BF_CLUSTER_LAN_BEACON_PORT_DEFAULT;
  const char *pcEnvPort = getenv("BOTFLOW_LAN_PORT");
  const char *pcBind = "0.0.0.0";

  if (DM_FALSE == g_stCluster.bInited)
    return DM_LINK_ERR_STATE;
  if (DM_TRUE == g_stLan.bRunning)
    return DM_OK;

  if ((0u == u16Port) && (NULL != pcEnvPort) && ('\0' != pcEnvPort[0]))
  {
    if ((0 == strcmp(pcEnvPort, "0")) || (0 == strcmp(pcEnvPort, "off")) ||
        (0 == strcmp(pcEnvPort, "disabled")))
    {
      BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "LAN_BEACON_DISABLED"}), "env_port=%s", pcEnvPort);
      return DM_OK;
    }
    {
      long lParsed = strtol(pcEnvPort, NULL, 10);
      if ((lParsed > 0L) && (lParsed <= 65535L))
      {
        u16EffPort = (uint16)lParsed;
      }
    }
  }

  g_stLan.bLoopbackOnly = bf__lan_is_loopback_only();
  pcBind = (DM_TRUE == g_stLan.bLoopbackOnly) ? "127.0.0.1" : "0.0.0.0";
  g_stLan.u16Port = u16EffPort;
  g_stLan.pstUdp = NULL;
  g_stLan.bTimerArmed = DM_FALSE;

  pstUdp = (dm_udp_st *)dm_calloc_tag(1u, sizeof(*pstUdp), DM_MEM_TAG_SCENARIO);
  if (NULL == pstUdp)
  {
    return DM_ALLOC;
  }
  if (0 != dm_udp_init(dm_default_loop(), pstUdp))
  {
    dm_free_tag(pstUdp);
    return DM_IO;
  }
  g_stLan.pstUdp = pstUdp;

  memset(&stBind, 0, sizeof(stBind));
  (void)dm_ip4_addr(pcBind, (int)u16EffPort, &stBind);
  if (0 != dm_udp_bind(g_stLan.pstUdp, (const struct sockaddr *)&stBind, DM_UDP_REUSEADDR))
  {
    (void)dm_ip4_addr(pcBind, 0, &stBind);
    if (0 != dm_udp_bind(g_stLan.pstUdp, (const struct sockaddr *)&stBind, 0u))
    {
      bf_cluster_lan_beacon_stop();
      return DM_IO;
    }
  }
  if (DM_FALSE == g_stLan.bLoopbackOnly)
  {
    (void)dm_udp_set_broadcast(g_stLan.pstUdp, 1);
  }
  (void)dm_udp_recv_start(g_stLan.pstUdp, bf__lan_alloc_cb, bf__lan_on_udp_recv);
  dm_unref((dm_handle_st *)g_stLan.pstUdp);

  if (DM_FALSE == g_stLan.bSchedHeld)
  {
    if (DM_OK == bf_svc_sched_ensure_local())
    {
      g_stLan.bSchedHeld = DM_TRUE;
    }
  }
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = "cluster.lan.beacon";
  stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stReq.u32DelayMs = BF_CLUSTER_LAN_INTERVAL_MS;
  stReq.u32RepeatMs = BF_CLUSTER_LAN_INTERVAL_MS;
  stReq.bUnrefAllowed = DM_TRUE;
  stReq.pfCb = bf__lan_on_timer;
  if (DM_OK == sched_schedule(&stReq, NULL))
  {
    g_stLan.bTimerArmed = DM_TRUE;
  }

  g_stLan.bRunning = DM_TRUE;
  bf__lan_broadcast_once();
  BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "LAN_BEACON_STARTED", .i64Ms = BF_CLUSTER_LAN_INTERVAL_MS}),
              "port=%u bind=%s", (unsigned)u16EffPort, pcBind);
  return DM_OK;
}

void bf_cluster_lan_beacon_stop(void)
{
  dm_udp_st *pstUdp = g_stLan.pstUdp;
  uint32 u32Drain = 0u;

  g_stLan.bRunning = DM_FALSE;
  g_stLan.bLoopbackOnly = DM_FALSE;
  g_stLan.pstUdp = NULL;

  if (DM_TRUE == g_stLan.bTimerArmed)
  {
    g_stLan.bTimerArmed = DM_FALSE;
    (void)sched_cancel_key("cluster.lan.beacon");
  }
  if (DM_TRUE == g_stLan.bSchedHeld)
  {
    g_stLan.bSchedHeld = DM_FALSE;
    bf_svc_sched_release_local();
  }
  if (NULL != pstUdp)
  {
    (void)dm_udp_recv_stop(pstUdp);
    if (!dm_is_closing((dm_handle_st *)pstUdp))
    {
      g_u32LanClosing++;
      dm_close((dm_handle_st *)pstUdp, bf__lan_on_handle_closed);
    }
  }
  while ((g_u32LanClosing > 0u) && (u32Drain < 256u))
  {
    u32Drain++;
    if (0 == dm_run(dm_default_loop(), DM_RUN_NOWAIT))
    {
      break;
    }
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

void bf__cluster_emit_node_offline(dm_in const char *pcDeviceID)
{
  dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
  char *pcJson = NULL;
  size_t uJsonLen = 0u;

  if (NULL == pstDoc)
  {
    return;
  }
  {
    dm_json_mut_val_t *pstObj = dm_json_mut_obj(pstDoc);
    dm_json_mut_set_root(pstDoc, pstObj);
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "device_id",
                                  (NULL != pcDeviceID) ? pcDeviceID : "");
    (void)dm_json_mut_obj_add_bool(pstDoc, pstObj, "online", DM_FALSE);
    (void)dm_json_mut_obj_add_bool(pstDoc, pstObj, "exec_device_offline", DM_TRUE);
    pcJson = dm_json_write(pstDoc, &uJsonLen);
  }
  dm_json_mut_free(pstDoc);
  if (NULL != pcJson)
  {
    bf__cluster_emit_event(BF_CLUSTER_TOPIC_DEV, "node_offline", pcJson);
    bf__cluster_emit_event(BF_CLUSTER_TOPIC_BOT, "exec_device_offline", pcJson);
    dm_json_free(pcJson);
  }
}
