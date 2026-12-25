/**
 ******************************************************************************
 * @file    bf_biz_cluster.c
 * @brief   B5 多设备集群核心状态机：生命周期、设备节点管理、休眠冻结 LEASE_SUSPECT、
 *          选主硬排序（30>20>10 禁 tier=1）与 BF-187 平滑切主（10s 回滚）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.cluster"

#include "bf_biz_cluster_priv.h"
#include "bf_biz_cluster_rturn_priv.h"

#include <stdio.h>
#include <string.h>

#define BF__CLUSTER_NODE_SAVE_THROTTLE_MS 30000LL
#define BF__CLUSTER_WD_DB_INTERVAL_MS 10000ull

bf__cluster_ctx_st g_stCluster;

/* ========================================================================== */
/* 基础工具函数（零裸 malloc/free，零 unsafe 字符串 API）                      */
/* ========================================================================== */

uint64 bf__cluster_now_mono_ms(void)
{
  if (NULL != g_stCluster.stOpt.pfNowMonoMs)
  {
    return g_stCluster.stOpt.pfNowMonoMs(g_stCluster.stOpt.pvUser);
  }
  return (uint64)bf_now_mono_ms();
}

int64 bf__cluster_now_wall_ms(void)
{
  if (NULL != g_stCluster.stOpt.pfNowWallMs)
  {
    return g_stCluster.stOpt.pfNowWallMs(g_stCluster.stOpt.pvUser);
  }
  return bf_now_utc_ms();
}

void bf__cluster_hex_encode(dm_in const uint8 *pu8In, dm_in size_t uLen, dm_out char *pcHexOut)
{
  static const char s_acHex[] = "0123456789abcdef";
  size_t uI = 0u;

  for (uI = 0u; uI < uLen; uI++)
  {
    pcHexOut[uI * 2u] = s_acHex[(pu8In[uI] >> 4u) & 0x0Fu];
    pcHexOut[uI * 2u + 1u] = s_acHex[pu8In[uI] & 0x0Fu];
  }
  pcHexOut[uLen * 2u] = '\0';
}

static int bf__cluster_hex_nibble(dm_in char cCh)
{
  if ((cCh >= '0') && (cCh <= '9'))
  {
    return (int)(cCh - '0');
  }
  if ((cCh >= 'a') && (cCh <= 'f'))
  {
    return (int)(cCh - 'a') + 10;
  }
  if ((cCh >= 'A') && (cCh <= 'F'))
  {
    return (int)(cCh - 'A') + 10;
  }
  return -1;
}

int bf__cluster_hex_decode(dm_in const char *pcHex, dm_out uint8 *pu8Out, dm_in size_t uOutLen)
{
  size_t uI = 0u;

  if ((NULL == pcHex) || (NULL == pu8Out) || (strlen(pcHex) != (uOutLen * 2u)))
  {
    return DM_INVALID;
  }
  for (uI = 0u; uI < uOutLen; uI++)
  {
    int iHi = bf__cluster_hex_nibble(pcHex[uI * 2u]);
    int iLo = bf__cluster_hex_nibble(pcHex[uI * 2u + 1u]);
    if ((iHi < 0) || (iLo < 0))
    {
      return DM_INVALID;
    }
    pu8Out[uI] = (uint8)(((uint32)iHi << 4u) | (uint32)iLo);
  }
  return DM_OK;
}

void bf__cluster_emit_event(dm_in uint16 u16TopicID, dm_in const char *pcEvent,
                            dm_in const char *pcPayloadJson)
{
  const char *pcBody = (NULL != pcPayloadJson) ? pcPayloadJson : "{}";

  (void)push_emit(u16TopicID, pcEvent, pcBody, (uint32)strlen(pcBody));
  if (NULL != g_stCluster.stOpt.pfOnEvent)
  {
    g_stCluster.stOpt.pfOnEvent(pcEvent, pcBody, g_stCluster.stOpt.pvUser);
  }
}

void bf__cluster_emit_mut_doc(dm_in uint16 u16TopicID, dm_in const char *pcEvent,
                              dm_io dm_json_mut_doc_t *pstDoc)
{
  char *pcJson = NULL;
  size_t uLen = 0u;

  if (NULL == pstDoc)
  {
    return;
  }
  pcJson = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL != pcJson)
  {
    bf__cluster_emit_event(u16TopicID, pcEvent, pcJson);
    dm_json_free(pcJson);
  }
}

int bf__cluster_url_encode(dm_in const char *pcSrc, dm_out char *pcDst, dm_in size_t uCap)
{
  static const char s_acHex[] = "0123456789ABCDEF";
  size_t uPos = 0u;
  size_t uI = 0u;

  if ((NULL == pcSrc) || (NULL == pcDst) || (0u == uCap))
  {
    return DM_INVALID;
  }
  for (uI = 0u; '\0' != pcSrc[uI]; uI++)
  {
    unsigned char ucCh = (unsigned char)pcSrc[uI];
    bool_t bUnreserved = (((ucCh >= 'A') && (ucCh <= 'Z')) || ((ucCh >= 'a') && (ucCh <= 'z')) ||
                          ((ucCh >= '0') && (ucCh <= '9')) || ('-' == ucCh) || ('_' == ucCh) ||
                          ('.' == ucCh) || ('~' == ucCh))
                             ? DM_TRUE
                             : DM_FALSE;
    if (DM_TRUE == bUnreserved)
    {
      if ((uPos + 1u) >= uCap)
      {
        return DM_OVERFLOW;
      }
      pcDst[uPos++] = (char)ucCh;
    }
    else
    {
      if ((uPos + 3u) >= uCap)
      {
        return DM_OVERFLOW;
      }
      pcDst[uPos++] = '%';
      pcDst[uPos++] = s_acHex[(ucCh >> 4u) & 0x0Fu];
      pcDst[uPos++] = s_acHex[ucCh & 0x0Fu];
    }
  }
  pcDst[uPos] = '\0';
  return DM_OK;
}

static size_t bf__cluster_json_skip_ws(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos)
{
  while ((uPos < uLen) &&
         ((' ' == pcS[uPos]) || ('\t' == pcS[uPos]) || ('\r' == pcS[uPos]) || ('\n' == pcS[uPos])))
  {
    uPos++;
  }
  return uPos;
}

static size_t bf__cluster_json_skip_val(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos)
{
  if (uPos >= uLen)
  {
    return uLen;
  }
  if ('"' == pcS[uPos])
  {
    uPos++;
    while (uPos < uLen)
    {
      if ('\\' == pcS[uPos])
      {
        uPos += ((uPos + 1u) < uLen) ? 2u : 1u;
        continue;
      }
      if ('"' == pcS[uPos])
      {
        return uPos + 1u;
      }
      uPos++;
    }
    return uLen;
  }
  if (('{' == pcS[uPos]) || ('[' == pcS[uPos]))
  {
    uint32 u32Depth = 0u;
    bool_t bInStr = DM_FALSE;
    while (uPos < uLen)
    {
      char cCh = pcS[uPos];
      if (DM_TRUE == bInStr)
      {
        if ('\\' == cCh)
        {
          uPos += ((uPos + 1u) < uLen) ? 2u : 1u;
          continue;
        }
        if ('"' == cCh)
        {
          bInStr = DM_FALSE;
        }
      }
      else if ('"' == cCh)
      {
        bInStr = DM_TRUE;
      }
      else if (('{' == cCh) || ('[' == cCh))
      {
        u32Depth++;
      }
      else if (('}' == cCh) || (']' == cCh))
      {
        if (u32Depth > 0u)
        {
          u32Depth--;
        }
        if (0u == u32Depth)
        {
          return uPos + 1u;
        }
      }
      uPos++;
    }
    return uLen;
  }
  while ((uPos < uLen) && (',' != pcS[uPos]) && ('}' != pcS[uPos]) && (']' != pcS[uPos]) &&
         (' ' != pcS[uPos]) && ('\t' != pcS[uPos]) && ('\r' != pcS[uPos]) && ('\n' != pcS[uPos]))
  {
    uPos++;
  }
  return uPos;
}

bool_t bf__cluster_json_top_val_len(dm_in const char *pcJson, dm_in size_t uLen,
                                    dm_in const char *pcKey, dm_out size_t *puValLen)
{
  size_t uKeyLen = strlen(pcKey);
  size_t uPos = bf__cluster_json_skip_ws(pcJson, uLen, 0u);

  if ((uPos >= uLen) || ('{' != pcJson[uPos]))
  {
    return DM_FALSE;
  }
  uPos = bf__cluster_json_skip_ws(pcJson, uLen, uPos + 1u);
  while ((uPos < uLen) && ('}' != pcJson[uPos]))
  {
    size_t uKeyStart = 0u;
    size_t uKeyEnd = 0u;
    size_t uValStart = 0u;
    size_t uValEnd = 0u;
    bool_t bMatch = DM_FALSE;

    if ('"' != pcJson[uPos])
    {
      return DM_FALSE;
    }
    uKeyStart = uPos + 1u;
    uPos = bf__cluster_json_skip_val(pcJson, uLen, uPos);
    uKeyEnd = (uPos > 0u) ? (uPos - 1u) : uKeyStart;
    if ((uKeyEnd >= uKeyStart) && ((uKeyEnd - uKeyStart) == uKeyLen) &&
        (0 == memcmp(pcJson + uKeyStart, pcKey, uKeyLen)))
    {
      bMatch = DM_TRUE;
    }
    uPos = bf__cluster_json_skip_ws(pcJson, uLen, uPos);
    if ((uPos >= uLen) || (':' != pcJson[uPos]))
    {
      return DM_FALSE;
    }
    uValStart = bf__cluster_json_skip_ws(pcJson, uLen, uPos + 1u);
    uValEnd = bf__cluster_json_skip_val(pcJson, uLen, uValStart);
    if (DM_TRUE == bMatch)
    {
      *puValLen = (uValEnd >= uValStart) ? (uValEnd - uValStart) : 0u;
      return DM_TRUE;
    }
    uPos = bf__cluster_json_skip_ws(pcJson, uLen, uValEnd);
    if ((uPos < uLen) && (',' == pcJson[uPos]))
    {
      uPos = bf__cluster_json_skip_ws(pcJson, uLen, uPos + 1u);
    }
  }
  return DM_FALSE;
}

bf__cluster_node_slot_st *bf__cluster_find_node(dm_in const char *pcDeviceID)
{
  uint32 u32I = 0u;

  if ((NULL == pcDeviceID) || ('\0' == pcDeviceID[0]))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_CLUSTER_NODE_MAX; u32I++)
  {
    if ((DM_TRUE == g_stCluster.astNodes[u32I].bUsed) &&
        (0 == strcmp(g_stCluster.astNodes[u32I].stNode.acDeviceID, pcDeviceID)))
    {
      return &g_stCluster.astNodes[u32I];
    }
  }
  return NULL;
}

bf__cluster_allow_slot_st *bf__cluster_find_allow(dm_in const char *pcDeviceID)
{
  uint32 u32I = 0u;

  if ((NULL == pcDeviceID) || ('\0' == pcDeviceID[0]))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_CLUSTER_ALLOW_MAX; u32I++)
  {
    if ((DM_TRUE == g_stCluster.astAllow[u32I].bUsed) &&
        (0 == strcmp(g_stCluster.astAllow[u32I].stEnt.acDeviceID, pcDeviceID)))
    {
      return &g_stCluster.astAllow[u32I];
    }
  }
  return NULL;
}

bool_t bf__cluster_is_write_allowed(void)
{
  if (DM_TRUE == g_stCluster.stStatus.bWriteFrozen)
  {
    return DM_FALSE;
  }
  if ((BF_CROLE_LEASE_SUSPECT == g_stCluster.stStatus.eRole) ||
      (BF_CROLE_HANDOVER_FREEZING == g_stCluster.stStatus.eRole) ||
      (BF_CROLE_FOLLOWER_SYNCED == g_stCluster.stStatus.eRole) ||
      (BF_CROLE_PREVOTE == g_stCluster.stStatus.eRole) ||
      (BF_CROLE_CANDIDATE == g_stCluster.stStatus.eRole))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

/* ========================================================================== */
/* 生命周期：初始化与销毁                                                      */
/* ========================================================================== */

static void bf__cluster_on_watchdog_fire(dm_in const bf_sched_fire_ctx_st *pstCtx,
                                         dm_io void *pvUser);

int bf_biz_cluster_init(dm_in const bf_biz_cluster_opt_st *pstOpt)
{
  dm_db_st *pstInitDb = dm_db_init_handle();
  int iRc = DM_OK;
  bf_cluster_node_st stLocal;

  if (NULL == pstOpt)
  {
    return DM_INVALID;
  }
  if (DM_TRUE == g_stCluster.bInited)
  {
    bf_biz_cluster_fini();
  }
  memset(&g_stCluster, 0, sizeof(g_stCluster));
  if (DM_OK != dm_mutex_init(&g_stCluster.stAllowLock))
  {
    return DM_IO;
  }
  g_stCluster.bAllowLockInit = DM_TRUE;
  g_stCluster.stOpt = *pstOpt;

  g_stCluster.stStatus.eRole = pstOpt->eInitialRole;
  g_stCluster.stStatus.u64ClusterEpoch = 1u;
  bf_str_copy(g_stCluster.stStatus.acLocalDeviceID, sizeof(g_stCluster.stStatus.acLocalDeviceID),
              (NULL != pstOpt->pcLocalDeviceID) ? pstOpt->pcLocalDeviceID : "dev_local");
  bf_str_copy(g_stCluster.stStatus.acPolicyMode, sizeof(g_stCluster.stStatus.acPolicyMode),
              "auto_priority");
  g_stCluster.stStatus.u32OutageTimeoutSec = BF_CLUSTER_DEFAULT_OUTAGE_S;
  bf_str_copy(g_stCluster.stStatus.acHandoverState, sizeof(g_stCluster.stStatus.acHandoverState),
              "idle");
  g_stCluster.stStatus.bAllowDesktopTakeover = DM_TRUE;
  g_stCluster.bAllowDesktopTakeoverExplicit = DM_FALSE;

  if (DM_OK == dm_crypto_ed25519_keygen(g_stCluster.au8LocalEdPriv, g_stCluster.au8LocalEdPub))
  {
    g_stCluster.bHasLocalKey = DM_TRUE;
  }

  if (NULL != pstInitDb)
  {
    iRc = bf__cluster_migrate_and_load_init(pstInitDb);
    if (DM_OK != iRc)
    {
      dm_crypto_zero(g_stCluster.au8LocalEdPriv, sizeof(g_stCluster.au8LocalEdPriv));
      dm_mutex_destroy(&g_stCluster.stAllowLock);
      g_stCluster.bAllowLockInit = DM_FALSE;
      return iRc;
    }
  }

  if (('\0' != g_stCluster.stStatus.acPrimaryDeviceID[0]) &&
      (0 != strcmp(g_stCluster.stStatus.acPrimaryDeviceID, g_stCluster.stStatus.acLocalDeviceID)) &&
      (g_stCluster.stStatus.u64ClusterEpoch > 1u))
  {
    g_stCluster.stStatus.eRole = BF_CROLE_FOLLOWER_SYNCED;
  }

  if (('\0' == g_stCluster.stStatus.acPrimaryDeviceID[0]) &&
      ((BF_CROLE_PRIMARY == g_stCluster.stStatus.eRole) ||
       (BF_CROLE_STANDALONE == g_stCluster.stStatus.eRole)))
  {
    bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
                sizeof(g_stCluster.stStatus.acPrimaryDeviceID),
                g_stCluster.stStatus.acLocalDeviceID);
  }

  g_stCluster.bInited = DM_TRUE;

  memset(&stLocal, 0, sizeof(stLocal));
  bf_str_copy(stLocal.acDeviceID, sizeof(stLocal.acDeviceID), g_stCluster.stStatus.acLocalDeviceID);
  bf_str_copy(stLocal.acName, sizeof(stLocal.acName),
              (NULL != pstOpt->pcLocalName) ? pstOpt->pcLocalName : "LocalNode");
  bf_str_copy(stLocal.acOs, sizeof(stLocal.acOs),
              (NULL != pstOpt->pcLocalOs) ? pstOpt->pcLocalOs : "linux");
  bf_str_copy(stLocal.acFormFactor, sizeof(stLocal.acFormFactor),
              (NULL != pstOpt->pcLocalFormFactor) ? pstOpt->pcLocalFormFactor : "desktop");
  stLocal.u32RoleTier =
      (0u != pstOpt->u32LocalRoleTier) ? pstOpt->u32LocalRoleTier : BF_ROLE_TIER_LAPTOP;
  stLocal.bOnline = DM_TRUE;
  {
    const char *pcInitH =
        ((NULL != pstOpt->pcLocalHarnessesJson) && ('\0' != pstOpt->pcLocalHarnessesJson[0]))
            ? pstOpt->pcLocalHarnessesJson
            : "[]";
    bf__cluster_node_slot_st *pstPrev = bf__cluster_find_node(stLocal.acDeviceID);
    if ((0 == strcmp(pcInitH, "[]")) && (NULL != pstPrev) &&
        ('\0' != pstPrev->stNode.acHarnessesJson[0]) &&
        (0 != strcmp(pstPrev->stNode.acHarnessesJson, "[]")))
    {
      pcInitH = pstPrev->stNode.acHarnessesJson;
    }
    bf_str_copy(stLocal.acHarnessesJson, sizeof(stLocal.acHarnessesJson), pcInitH);
  }
  stLocal.i64LastSeenMs = bf__cluster_now_wall_ms();
  stLocal.i64UpdatedMs = stLocal.i64LastSeenMs;

  (void)bf_cluster_node_upsert(&stLocal);
  /* BF-300: 启动时即刻清理超 45s 历史幽灵在线节点 */
  {
    int64 i64BootNow = bf__cluster_now_wall_ms();
    uint32 u32NI = 0u;
    for (u32NI = 0u; u32NI < BF_CLUSTER_NODE_MAX; u32NI++)
    {
      bf__cluster_node_slot_st *pstS = &g_stCluster.astNodes[u32NI];
      if ((DM_TRUE != pstS->bUsed) || (DM_TRUE != pstS->stNode.bOnline) ||
          (0 == strcmp(pstS->stNode.acDeviceID, g_stCluster.stStatus.acLocalDeviceID)))
      {
        continue;
      }
      if ((pstS->stNode.i64LastSeenMs <= 0) ||
          ((i64BootNow - pstS->stNode.i64LastSeenMs) > (int64)BF_CLUSTER_OFFLINE_MS))
      {
        pstS->stNode.bOnline = DM_FALSE;
        pstS->stNode.i64UpdatedMs = i64BootNow;
        pstS->i64LastSavedMs = i64BootNow;
        (void)bf__cluster_submit_save_node(&pstS->stNode);
      }
    }
  }
  bf__cluster_sync_register();
  {
    bool_t bInitPrimary = (BF_CROLE_PRIMARY == g_stCluster.stStatus.eRole) ? DM_TRUE : DM_FALSE;
    bf_svc_sync_set_epoch(g_stCluster.stStatus.u64ClusterEpoch, bInitPrimary);
    sched_set_primary(bInitPrimary, g_stCluster.stStatus.u64ClusterEpoch);
  }
  bf_svc_sync_set_primary(g_stCluster.stStatus.acPrimaryDeviceID);
  (void)bf__cluster_submit_save_state();
  if (NULL == pstOpt->pfNowMonoMs)
  {
    (void)bf_cluster_lan_beacon_start(0u);
  }
  {
    bf_sched_job_req_st stWdReq;
    memset(&stWdReq, 0, sizeof(stWdReq));
    stWdReq.pcKey = "cluster.watchdog";
    stWdReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
    stWdReq.u32DelayMs = 1000u;
    stWdReq.u32RepeatMs = 1000u;
    stWdReq.pfCb = bf__cluster_on_watchdog_fire;
    (void)sched_schedule(&stWdReq, &g_stCluster.u32WatchdogJobID);
  }

  return DM_OK;
}

void bf_biz_cluster_fini(void)
{
  bf_cluster_cooldown_reset_all();
  if (0u != g_stCluster.u32WatchdogJobID)
  {
    (void)sched_cancel(g_stCluster.u32WatchdogJobID);
    g_stCluster.u32WatchdogJobID = 0u;
  }
  bf_cluster_lan_beacon_stop();
  bf__cl_rturn_fini();
  if (NULL != g_stCluster.pcAvatarJson)
  {
    dm_free_tag(g_stCluster.pcAvatarJson);
    g_stCluster.pcAvatarJson = NULL;
  }
  dm_crypto_zero(g_stCluster.au8LocalEdPriv, sizeof(g_stCluster.au8LocalEdPriv));
  if (DM_TRUE == g_stCluster.bAllowLockInit)
  {
    dm_mutex_destroy(&g_stCluster.stAllowLock);
    g_stCluster.bAllowLockInit = DM_FALSE;
  }
  memset(&g_stCluster, 0, sizeof(g_stCluster));
}

/* ========================================================================== */
/* 写入 epoch 围栏与设备节点管理                                               */
/* ========================================================================== */

int bf_cluster_check_write_epoch(dm_in uint64 u64ReqEpoch)
{
  if (DM_TRUE != g_stCluster.bInited)
  {
    return DM_LINK_ERR_STATE;
  }
  if (!bf__cluster_is_write_allowed())
  {
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  if ((0u != u64ReqEpoch) && (u64ReqEpoch < g_stCluster.stStatus.u64ClusterEpoch))
  {
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  return DM_OK;
}

static bool_t bf__cluster_ascii_ieq(dm_in const char *pcA, dm_in const char *pcB)
{
  size_t uI = 0u;

  if ((NULL == pcA) || (NULL == pcB))
  {
    return DM_FALSE;
  }
  while (('\0' != pcA[uI]) && ('\0' != pcB[uI]))
  {
    char cA = pcA[uI];
    char cB = pcB[uI];
    if ((cA >= 'A') && (cA <= 'Z'))
    {
      cA = (char)(cA - 'A' + 'a');
    }
    if ((cB >= 'A') && (cB <= 'Z'))
    {
      cB = (char)(cB - 'A' + 'a');
    }
    if (cA != cB)
    {
      return DM_FALSE;
    }
    uI++;
  }
  return (pcA[uI] == pcB[uI]) ? DM_TRUE : DM_FALSE;
}

static bool_t bf__cluster_is_portable_form(dm_in const char *pcForm)
{
  if (NULL == pcForm)
  {
    return DM_FALSE;
  }
  return ((DM_TRUE == bf__cluster_ascii_ieq(pcForm, "phone")) ||
          (DM_TRUE == bf__cluster_ascii_ieq(pcForm, "tablet")))
             ? DM_TRUE
             : DM_FALSE;
}

bool_t bf_cluster_node_is_compute(dm_in const bf_cluster_node_st *pstNode)
{
  if (NULL == pstNode)
  {
    return DM_FALSE;
  }
  if (pstNode->u32RoleTier < BF_ROLE_TIER_LAPTOP)
  {
    return DM_FALSE;
  }
  if (DM_TRUE == bf__cluster_is_portable_form(pstNode->acFormFactor))
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == bf__cluster_ascii_ieq(pstNode->acOs, "ios")) ||
      (DM_TRUE == bf__cluster_ascii_ieq(pstNode->acOs, "ipados")) ||
      (DM_TRUE == bf__cluster_ascii_ieq(pstNode->acOs, "android")))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

int bf_cluster_node_upsert(dm_in const bf_cluster_node_st *pstNode)
{
  bf__cluster_node_slot_st *pstSlot = NULL;
  bool_t bIsNew = DM_FALSE;
  bool_t bIsLocal = DM_FALSE;
  bool_t bSync = DM_TRUE;
  bool_t bLanChanged = DM_FALSE;
  int64 i64PrevUpd = 0;
  char acPrevH[BF_CLUSTER_HARNESS_CAP];
  int64 i64Now = bf__cluster_now_wall_ms();

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pstNode) || ('\0' == pstNode->acDeviceID[0]))
  {
    return DM_INVALID;
  }
  if ((DM_TRUE == bf__cluster_is_portable_form(pstNode->acFormFactor)) &&
      (pstNode->u32RoleTier > BF_ROLE_TIER_CONTROL_ONLY))
  {
    return BF_CLUSTER_E_CAP_UNSUPPORTED;
  }
  bIsLocal =
      (0 == strcmp(pstNode->acDeviceID, g_stCluster.stStatus.acLocalDeviceID)) ? DM_TRUE : DM_FALSE;
  acPrevH[0] = '\0';
  pstSlot = bf__cluster_find_node(pstNode->acDeviceID);
  if (NULL != pstSlot)
  {
    bSync = bf__cluster_node_meta_changed(&pstSlot->stNode, pstNode);
    bLanChanged = (0 != strcmp(pstSlot->stNode.acAddrLan, pstNode->acAddrLan)) ? DM_TRUE : DM_FALSE;
    i64PrevUpd = pstSlot->stNode.i64UpdatedMs;
    bf_str_copy(acPrevH, sizeof(acPrevH), pstSlot->stNode.acHarnessesJson);
  }
  else
  {
    bIsNew = DM_TRUE;
    pstSlot = bf__cluster_alloc_or_find_node(pstNode->acDeviceID);
  }
  if (NULL == pstSlot)
  {
    return DM_BUSY;
  }
  pstSlot->stNode = *pstNode;
  if ((DM_TRUE == pstSlot->stNode.bOnline) && (pstSlot->stNode.i64LastSeenMs <= 0))
  {
    pstSlot->stNode.i64LastSeenMs = i64Now;
  }
  if ((('\0' == pstSlot->stNode.acHarnessesJson[0]) ||
       (0 == strcmp(pstSlot->stNode.acHarnessesJson, "[]"))) &&
      ('\0' != acPrevH[0]) && (0 != strcmp(acPrevH, "[]")))
  {
    bf_str_copy(pstSlot->stNode.acHarnessesJson, sizeof(pstSlot->stNode.acHarnessesJson), acPrevH);
  }
  else if ('\0' == pstSlot->stNode.acHarnessesJson[0])
  {
    bf_str_copy(pstSlot->stNode.acHarnessesJson, sizeof(pstSlot->stNode.acHarnessesJson), "[]");
  }
  if ((DM_TRUE == bIsLocal) && (DM_TRUE == bSync))
  {
    pstSlot->stNode.i64UpdatedMs = i64Now;
  }
  else if (i64PrevUpd > 0)
  {
    pstSlot->stNode.i64UpdatedMs = i64PrevUpd;
  }
  else if (DM_FALSE == bIsLocal)
  {
    pstSlot->stNode.i64UpdatedMs = (pstNode->i64UpdatedMs > 0) ? pstNode->i64UpdatedMs : 0;
  }
  if ((DM_TRUE == bIsNew) || (DM_TRUE == bSync) || (DM_TRUE == bLanChanged) ||
      (pstSlot->i64LastSavedMs <= 0) || (i64Now < pstSlot->i64LastSavedMs) ||
      ((i64Now - pstSlot->i64LastSavedMs) >= BF__CLUSTER_NODE_SAVE_THROTTLE_MS))
  {
    pstSlot->i64LastSavedMs = i64Now;
    (void)bf__cluster_submit_save_node(&pstSlot->stNode);
  }
  if ((DM_TRUE == bIsLocal) && (DM_TRUE == bSync))
  {
    (void)sync_notify_change("dev_node", pstSlot->stNode.acDeviceID, NULL);
  }
  bf__cluster_dedup_host_nodes(&pstSlot->stNode);
  return DM_OK;
}

int bf_cluster_node_heartbeat(dm_in const char *pcDeviceID, dm_in uint32 u32RttMs,
                              dm_in uint64 u64LastSyncSeq)
{
  bf__cluster_node_slot_st *pstSlot = bf__cluster_find_node(pcDeviceID);
  int64 i64Now = bf__cluster_now_wall_ms();
  bool_t bWasOnline = DM_FALSE;

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pcDeviceID))
  {
    return DM_INVALID;
  }
  if (NULL == pstSlot)
  {
    return DM_NOT_FOUND;
  }
  bWasOnline = pstSlot->stNode.bOnline;
  pstSlot->stNode.bOnline = DM_TRUE;
  pstSlot->stNode.u32RttMs = u32RttMs;
  if (u64LastSyncSeq > pstSlot->stNode.u64LastSyncSeq)
  {
    pstSlot->stNode.u64LastSyncSeq = u64LastSyncSeq;
  }
  pstSlot->stNode.i64LastSeenMs = i64Now;
  if (DM_FALSE == bWasOnline)
  {
    pstSlot->stNode.i64UpdatedMs = i64Now;
  }

  if (0 == strcmp(pcDeviceID, g_stCluster.stStatus.acPrimaryDeviceID))
  {
    g_stCluster.u64PrimaryLostSinceMonoMs = 0u;
    g_stCluster.bOutageBannerEmitted = DM_FALSE;
  }
  if ((DM_FALSE == bWasOnline) || (pstSlot->i64LastSavedMs <= 0) ||
      (i64Now < pstSlot->i64LastSavedMs) ||
      ((i64Now - pstSlot->i64LastSavedMs) >= BF__CLUSTER_NODE_SAVE_THROTTLE_MS))
  {
    pstSlot->i64LastSavedMs = i64Now;
    (void)bf__cluster_submit_save_node(&pstSlot->stNode);
  }
  if ((DM_FALSE == bWasOnline) &&
      (0 == strcmp(pstSlot->stNode.acDeviceID, g_stCluster.stStatus.acLocalDeviceID)))
  {
    (void)sync_notify_change("dev_node", pstSlot->stNode.acDeviceID, NULL);
  }
  bf__cluster_dedup_host_nodes(&pstSlot->stNode);
  return DM_OK;
}

int bf_cluster_node_update(dm_in const char *pcDeviceID, dm_in const char *pcNameOpt,
                           dm_in uint32 u32RoleTierOpt, dm_in int iIsMeteredOpt)
{
  bf__cluster_node_slot_st *pstSlot = bf__cluster_find_node(pcDeviceID);

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pcDeviceID))
  {
    return DM_INVALID;
  }
  if (NULL == pstSlot)
  {
    return DM_NOT_FOUND;
  }
  if (0u != u32RoleTierOpt)
  {
    if ((BF_ROLE_TIER_CONTROL_ONLY == pstSlot->stNode.u32RoleTier) ||
        (DM_TRUE == bf__cluster_is_portable_form(pstSlot->stNode.acFormFactor)))
    {
      if (u32RoleTierOpt >= BF_ROLE_TIER_LAPTOP)
      {
        return BF_CLUSTER_E_CAP_UNSUPPORTED;
      }
    }
    if ((u32RoleTierOpt != BF_ROLE_TIER_CONTROL_ONLY) && (u32RoleTierOpt != BF_ROLE_TIER_LAPTOP) &&
        (u32RoleTierOpt != BF_ROLE_TIER_DESKTOP) && (u32RoleTierOpt != BF_ROLE_TIER_SERVER))
    {
      return DM_INVALID;
    }
    pstSlot->stNode.u32RoleTier = u32RoleTierOpt;
  }
  if ((NULL != pcNameOpt) && ('\0' != pcNameOpt[0]))
  {
    bf_str_copy(pstSlot->stNode.acName, sizeof(pstSlot->stNode.acName), pcNameOpt);
  }
  if (iIsMeteredOpt >= 0)
  {
    pstSlot->stNode.bIsMetered = (0 != iIsMeteredOpt) ? DM_TRUE : DM_FALSE;
  }
  pstSlot->stNode.i64UpdatedMs = bf__cluster_now_wall_ms();
  pstSlot->i64LastSavedMs = pstSlot->stNode.i64UpdatedMs;
  (void)bf__cluster_submit_save_node(&pstSlot->stNode);
  (void)sync_notify_change("dev_node", pstSlot->stNode.acDeviceID, NULL);
  bf__cluster_dedup_host_nodes(&pstSlot->stNode);
  return DM_OK;
}

int bf_cluster_local_harnesses_update(dm_in const char *pcHarnessesJson)
{
  bf__cluster_node_slot_st *pstSlot = NULL;
  const char *pcJson =
      ((NULL != pcHarnessesJson) && ('\0' != pcHarnessesJson[0])) ? pcHarnessesJson : "[]";

  if (DM_TRUE != g_stCluster.bInited)
  {
    return DM_INVALID;
  }
  pstSlot = bf__cluster_find_node(g_stCluster.stStatus.acLocalDeviceID);
  if (NULL == pstSlot)
  {
    return DM_NOT_FOUND;
  }
  if (0 == strcmp(pstSlot->stNode.acHarnessesJson, pcJson))
  {
    return DM_OK;
  }
  bf_str_copy(pstSlot->stNode.acHarnessesJson, sizeof(pstSlot->stNode.acHarnessesJson), pcJson);
  pstSlot->stNode.i64UpdatedMs = bf__cluster_now_wall_ms();
  pstSlot->i64LastSavedMs = pstSlot->stNode.i64UpdatedMs;
  (void)bf__cluster_submit_save_node(&pstSlot->stNode);
  (void)sync_notify_change("dev_node", pstSlot->stNode.acDeviceID, NULL);
  bf__cluster_emit_event(BF_CLUSTER_TOPIC_DEV, "dev.node.updated",
                         "{\"scope\":\"local_harnesses\"}");
  return DM_OK;
}

int bf_cluster_node_get(dm_in const char *pcDeviceID, dm_out bf_cluster_node_st *pstOut)
{
  bf__cluster_node_slot_st *pstSlot = bf__cluster_find_node(pcDeviceID);

  if ((NULL == pcDeviceID) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  if (NULL == pstSlot)
  {
    return DM_NOT_FOUND;
  }
  *pstOut = pstSlot->stNode;
  return DM_OK;
}

/* ========================================================================== */
/* 集群状态、策略、选主硬排序、休眠冻结与 BF-187 平滑切主                      */
/* ========================================================================== */

int bf_cluster_status_get(dm_out bf_cluster_status_st *pstOut)
{
  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  *pstOut = g_stCluster.stStatus;
  return DM_OK;
}

int bf_cluster_policy_set(dm_in const bf_cluster_policy_st *pstPolicy)
{
  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pstPolicy))
  {
    return DM_INVALID;
  }
  if ((0 != strcmp(pstPolicy->acPolicyMode, "auto_priority")) &&
      (0 != strcmp(pstPolicy->acPolicyMode, "preferred_primary")) &&
      (0 != strcmp(pstPolicy->acPolicyMode, "manual_only")))
  {
    return DM_INVALID;
  }
  if ((pstPolicy->u32OutageTimeoutSec < BF_CLUSTER_MIN_OUTAGE_S) ||
      (pstPolicy->u32OutageTimeoutSec > BF_CLUSTER_MAX_OUTAGE_S))
  {
    return DM_RANGE;
  }
  if ('\0' != pstPolicy->acPreferredPrimaryID[0])
  {
    bf__cluster_node_slot_st *pstPref = bf__cluster_find_node(pstPolicy->acPreferredPrimaryID);
    if ((NULL != pstPref) && (DM_FALSE == bf_cluster_node_is_compute(&pstPref->stNode)))
    {
      return BF_CLUSTER_E_CAP_UNSUPPORTED;
    }
  }
  bf_str_copy(g_stCluster.stStatus.acPolicyMode, sizeof(g_stCluster.stStatus.acPolicyMode),
              pstPolicy->acPolicyMode);
  bf_str_copy(g_stCluster.stStatus.acPreferredPrimaryID,
              sizeof(g_stCluster.stStatus.acPreferredPrimaryID), pstPolicy->acPreferredPrimaryID);
  g_stCluster.stStatus.u32OutageTimeoutSec = pstPolicy->u32OutageTimeoutSec;
  g_stCluster.stStatus.u32RelayBwLimitKbps = pstPolicy->u32RelayBwLimitKbps;
  (void)bf__cluster_submit_save_state();
  (void)sync_notify_change("cluster_settings", "settings", NULL);
  return DM_OK;
}

static bool_t bf__cluster_node_beats(dm_in const bf_cluster_node_st *pstCand,
                                     dm_in const bf_cluster_node_st *pstBest)
{
  bool_t bUsePref = ((0 == strcmp(g_stCluster.stStatus.acPolicyMode, "preferred_primary")) &&
                     ('\0' != g_stCluster.stStatus.acPreferredPrimaryID[0]))
                        ? DM_TRUE
                        : DM_FALSE;

  if (DM_TRUE == bUsePref)
  {
    bool_t bCandPref = (0 == strcmp(pstCand->acDeviceID, g_stCluster.stStatus.acPreferredPrimaryID))
                           ? DM_TRUE
                           : DM_FALSE;
    bool_t bBestPref = (0 == strcmp(pstBest->acDeviceID, g_stCluster.stStatus.acPreferredPrimaryID))
                           ? DM_TRUE
                           : DM_FALSE;
    if (bCandPref != bBestPref)
    {
      return bCandPref;
    }
  }
  if (pstCand->u32RoleTier != pstBest->u32RoleTier)
  {
    return (pstCand->u32RoleTier > pstBest->u32RoleTier) ? DM_TRUE : DM_FALSE;
  }
  if (pstCand->bIsMetered != pstBest->bIsMetered)
  {
    return (DM_FALSE == pstCand->bIsMetered) ? DM_TRUE : DM_FALSE;
  }
  if (pstCand->u64LastSyncSeq != pstBest->u64LastSyncSeq)
  {
    return (pstCand->u64LastSyncSeq > pstBest->u64LastSyncSeq) ? DM_TRUE : DM_FALSE;
  }
  return (strcmp(pstCand->acDeviceID, pstBest->acDeviceID) < 0) ? DM_TRUE : DM_FALSE;
}

int bf_cluster_elect_winner(dm_out char *pcWinnerDevID, dm_in size_t uCap)
{
  const bf_cluster_node_st *pstBest = NULL;
  uint32 u32I = 0u;

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pcWinnerDevID) || (0u == uCap))
  {
    return DM_INVALID;
  }
  for (u32I = 0u; u32I < BF_CLUSTER_NODE_MAX; u32I++)
  {
    const bf_cluster_node_st *pstN = &g_stCluster.astNodes[u32I].stNode;
    if ((DM_TRUE != g_stCluster.astNodes[u32I].bUsed) || (DM_TRUE != pstN->bOnline))
    {
      continue;
    }
    /* 严禁纯控制端（role_tier=1 或 phone/tablet/iOS/Android）参与选主 */
    if (DM_FALSE == bf_cluster_node_is_compute(pstN))
    {
      continue;
    }
    if ((NULL == pstBest) || (DM_TRUE == bf__cluster_node_beats(pstN, pstBest)))
    {
      pstBest = pstN;
    }
  }
  if (NULL == pstBest)
  {
    return BF_CLUSTER_E_CAP_UNSUPPORTED;
  }
  bf_str_copy(pcWinnerDevID, uCap, pstBest->acDeviceID);
  return DM_OK;
}

int bf__cluster_compare_two_nodes(dm_in const char *pcDevA, dm_in const char *pcDevB)
{
  bf__cluster_node_slot_st *pstA = NULL;
  bf__cluster_node_slot_st *pstB = NULL;
  bool_t bCompA = DM_FALSE;
  bool_t bCompB = DM_FALSE;

  if ((NULL == pcDevA) || (NULL == pcDevB))
  {
    return (NULL != pcDevA) ? 1 : ((NULL != pcDevB) ? -1 : 0);
  }
  if (0 == strcmp(pcDevA, pcDevB))
  {
    return 0;
  }
  pstA = bf__cluster_find_node(pcDevA);
  pstB = bf__cluster_find_node(pcDevB);
  bCompA = ((NULL != pstA) && (DM_TRUE == bf_cluster_node_is_compute(&pstA->stNode))) ? DM_TRUE
                                                                                      : DM_FALSE;
  bCompB = ((NULL != pstB) && (DM_TRUE == bf_cluster_node_is_compute(&pstB->stNode))) ? DM_TRUE
                                                                                      : DM_FALSE;
  if ((DM_TRUE == bCompA) && (DM_TRUE == bCompB))
  {
    return (DM_TRUE == bf__cluster_node_beats(&pstA->stNode, &pstB->stNode)) ? 1 : -1;
  }
  if (DM_TRUE == bCompA)
  {
    return 1;
  }
  if (DM_TRUE == bCompB)
  {
    return -1;
  }
  return (strcmp(pcDevA, pcDevB) < 0) ? 1 : -1;
}

static int bf__cluster_begin_handover_freeze(dm_in const char *pcTargetDevID)
{
  g_stCluster.stStatus.eRole = BF_CROLE_HANDOVER_FREEZING;
  g_stCluster.stStatus.bWriteFrozen = DM_TRUE;
  bf_str_copy(g_stCluster.stStatus.acHandoverState, sizeof(g_stCluster.stStatus.acHandoverState),
              "freezing");
  bf_str_copy(g_stCluster.stStatus.acHandoverTarget, sizeof(g_stCluster.stStatus.acHandoverTarget),
              pcTargetDevID);
  g_stCluster.u64HandoverStartMonoMs = bf__cluster_now_mono_ms();
  g_stCluster.bHandoverPendingIdle = DM_FALSE;
  g_stCluster.u64HandoverGen++;

  if (NULL != g_stCluster.stOpt.pfFlushSync)
  {
    return g_stCluster.stOpt.pfFlushSync(pcTargetDevID, g_stCluster.stOpt.pvUser);
  }
  return bf__cluster_default_flush_sync(pcTargetDevID, NULL);
}

int bf_cluster_primary_promote(dm_in const char *pcTargetDevID, dm_in bool_t bForce,
                               dm_out uint64 *pu64NewEpoch)
{
  bf__cluster_node_slot_st *pstTarget = bf__cluster_find_node(pcTargetDevID);
  uint64 u64NewEpoch = 0u;
  bool_t bTargetIsLocal = DM_FALSE;
  int iRc = DM_OK;

  (void)bForce;
  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pcTargetDevID) || ('\0' == pcTargetDevID[0]))
  {
    return DM_INVALID;
  }
  if (NULL == pstTarget)
  {
    return DM_NOT_FOUND;
  }
  if (DM_FALSE == bf_cluster_node_is_compute(&pstTarget->stNode))
  {
    bf__cluster_dfx_handover(DM_FALSE, BF_CLUSTER_E_CAP_UNSUPPORTED, "promote", pcTargetDevID,
                             g_stCluster.stStatus.u64ClusterEpoch, "control_only");
    return BF_CLUSTER_E_CAP_UNSUPPORTED;
  }
  if (DM_TRUE != pstTarget->stNode.bOnline)
  {
    bf__cluster_dfx_handover(DM_FALSE, BF_CLUSTER_E_DEVICE_OFFLINE, "promote", pcTargetDevID,
                             g_stCluster.stStatus.u64ClusterEpoch, "target_offline");
    return BF_CLUSTER_E_DEVICE_OFFLINE;
  }

  bTargetIsLocal =
      (0 == strcmp(pcTargetDevID, g_stCluster.stStatus.acLocalDeviceID)) ? DM_TRUE : DM_FALSE;
  iRc = bf_cluster_primary_promote_at(pcTargetDevID, g_stCluster.stStatus.u64ClusterEpoch + 1u,
                                      &u64NewEpoch);
  if (DM_OK != iRc)
  {
    bf__cluster_dfx_handover(DM_FALSE, iRc, "promote", pcTargetDevID,
                             g_stCluster.stStatus.u64ClusterEpoch, "promote_failed");
    return iRc;
  }
  if (DM_TRUE == bTargetIsLocal)
  {
    bf__cluster_dfx_handover(DM_TRUE, DM_OK, "promote", pcTargetDevID, u64NewEpoch, "ok");
  }
  if (NULL != pu64NewEpoch)
  {
    *pu64NewEpoch = u64NewEpoch;
  }
  return DM_OK;
}

int bf_cluster_primary_handover(dm_in const char *pcTargetDevID, dm_in bool_t bWaitIdle,
                                dm_out bf_cluster_handover_resp_st *pstResp)
{
  bf__cluster_node_slot_st *pstTarget = bf__cluster_find_node(pcTargetDevID);
  bool_t bBusy = DM_FALSE;

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pcTargetDevID) || ('\0' == pcTargetDevID[0]))
  {
    return DM_INVALID;
  }
  if (NULL != pstResp)
  {
    memset(pstResp, 0, sizeof(*pstResp));
  }
  if (NULL == pstTarget)
  {
    return DM_NOT_FOUND;
  }
  if (DM_FALSE == bf_cluster_node_is_compute(&pstTarget->stNode))
  {
    bf__cluster_dfx_handover(DM_FALSE, BF_CLUSTER_E_CAP_UNSUPPORTED, "handover", pcTargetDevID,
                             g_stCluster.stStatus.u64ClusterEpoch, "control_only");
    return BF_CLUSTER_E_CAP_UNSUPPORTED;
  }
  if (DM_TRUE != pstTarget->stNode.bOnline)
  {
    bf__cluster_dfx_handover(DM_FALSE, BF_CLUSTER_E_DEVICE_OFFLINE, "handover", pcTargetDevID,
                             g_stCluster.stStatus.u64ClusterEpoch, "target_offline");
    return BF_CLUSTER_E_DEVICE_OFFLINE;
  }

  /* BF-187: 从机发起时透传至当前主设备执行 */
  if (BF_CROLE_FOLLOWER_SYNCED == g_stCluster.stStatus.eRole)
  {
    if (NULL == g_stCluster.stOpt.pfForwardHandover)
    {
      return BF_CLUSTER_E_STALE_EPOCH;
    }
    int iFwdRc = g_stCluster.stOpt.pfForwardHandover(
        g_stCluster.stStatus.acPrimaryDeviceID, pcTargetDevID, bWaitIdle, g_stCluster.stOpt.pvUser);
    if ((DM_OK == iFwdRc) && (NULL != pstResp))
    {
      pstResp->bOk = DM_TRUE;
      bf_str_copy(pstResp->acState, sizeof(pstResp->acState), "forwarded");
      pstResp->u64ClusterEpoch = g_stCluster.stStatus.u64ClusterEpoch;
    }
    return iFwdRc;
  }

  if (DM_OK != bf_cluster_check_write_epoch(0u))
  {
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  if (0 == strcmp(pcTargetDevID, g_stCluster.stStatus.acLocalDeviceID))
  {
    if (NULL != pstResp)
    {
      pstResp->bOk = DM_TRUE;
      bf_str_copy(pstResp->acState, sizeof(pstResp->acState), "committed");
      pstResp->u64ClusterEpoch = g_stCluster.stStatus.u64ClusterEpoch;
    }
    return DM_OK;
  }
  if ((bf_svc_sync_transport_port() > 0u) &&
      ((NULL == g_stCluster.stOpt.pfFlushSync) ||
       (bf__cluster_default_flush_sync == g_stCluster.stOpt.pfFlushSync)) &&
      (DM_FALSE == bf_svc_sync_has_authed_peer(pcTargetDevID)))
  {
    bf__cluster_dfx_handover(DM_FALSE, BF_CLUSTER_E_DEVICE_OFFLINE, "handover", pcTargetDevID,
                             g_stCluster.stStatus.u64ClusterEpoch, "target_peer_offline");
    return BF_CLUSTER_E_DEVICE_OFFLINE;
  }

  if (NULL != g_stCluster.stOpt.pfHasAnyActiveTurn)
  {
    bBusy = g_stCluster.stOpt.pfHasAnyActiveTurn(g_stCluster.stOpt.pvUser);
  }
  if (DM_TRUE == bBusy)
  {
    if (DM_TRUE != bWaitIdle)
    {
      return BF_CLUSTER_E_BOT_BUSY;
    }
    g_stCluster.bHandoverPendingIdle = DM_TRUE;
    bf_str_copy(g_stCluster.acPendingHandoverTarget, sizeof(g_stCluster.acPendingHandoverTarget),
                pcTargetDevID);
    bf_str_copy(g_stCluster.stStatus.acHandoverState, sizeof(g_stCluster.stStatus.acHandoverState),
                "pending");
    bf_str_copy(g_stCluster.stStatus.acHandoverTarget,
                sizeof(g_stCluster.stStatus.acHandoverTarget), pcTargetDevID);
    if (NULL != pstResp)
    {
      pstResp->bOk = DM_TRUE;
      bf_str_copy(pstResp->acState, sizeof(pstResp->acState), "pending");
      pstResp->u64ClusterEpoch = g_stCluster.stStatus.u64ClusterEpoch;
    }
    return DM_OK;
  }

  {
    int iFreezeRc = bf__cluster_begin_handover_freeze(pcTargetDevID);
    if (DM_OK != iFreezeRc)
    {
      return iFreezeRc;
    }
  }
  if (NULL != pstResp)
  {
    pstResp->bOk = DM_TRUE;
    bf_str_copy(pstResp->acState, sizeof(pstResp->acState), "freezing");
    pstResp->u64ClusterEpoch = g_stCluster.stStatus.u64ClusterEpoch;
  }
  return DM_OK;
}

int bf_cluster_on_all_turns_idle(void)
{
  char acTarget[BF_CLUSTER_DEV_ID_CAP];
  bf__cluster_node_slot_st *pstTarget = NULL;

  if (DM_TRUE != g_stCluster.bInited)
  {
    return DM_LINK_ERR_STATE;
  }
  if (DM_TRUE != g_stCluster.bHandoverPendingIdle)
  {
    return DM_OK;
  }
  /* P1-4: 复核当前仍为 PRIMARY 且非冻结态 */
  if ((DM_TRUE == g_stCluster.stStatus.bWriteFrozen) ||
      ((BF_CROLE_PRIMARY != g_stCluster.stStatus.eRole) &&
       (BF_CROLE_STANDALONE != g_stCluster.stStatus.eRole)))
  {
    g_stCluster.bHandoverPendingIdle = DM_FALSE;
    bf_str_copy(g_stCluster.stStatus.acHandoverState, sizeof(g_stCluster.stStatus.acHandoverState),
                "idle");
    g_stCluster.stStatus.acHandoverTarget[0] = '\0';
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  /* P1-4: 复核确实已无活跃轮次 */
  if ((NULL != g_stCluster.stOpt.pfHasAnyActiveTurn) &&
      (DM_TRUE == g_stCluster.stOpt.pfHasAnyActiveTurn(g_stCluster.stOpt.pvUser)))
  {
    return BF_CLUSTER_E_BOT_BUSY;
  }
  /* P1-4: 复核目标节点仍在线且具备主设备资格 */
  bf_str_copy(acTarget, sizeof(acTarget), g_stCluster.acPendingHandoverTarget);
  pstTarget = bf__cluster_find_node(acTarget);
  if ((NULL == pstTarget) || (DM_TRUE != pstTarget->stNode.bOnline))
  {
    g_stCluster.bHandoverPendingIdle = DM_FALSE;
    bf_str_copy(g_stCluster.stStatus.acHandoverState, sizeof(g_stCluster.stStatus.acHandoverState),
                "idle");
    g_stCluster.stStatus.acHandoverTarget[0] = '\0';
    return BF_CLUSTER_E_DEVICE_OFFLINE;
  }
  if (DM_FALSE == bf_cluster_node_is_compute(&pstTarget->stNode))
  {
    g_stCluster.bHandoverPendingIdle = DM_FALSE;
    bf_str_copy(g_stCluster.stStatus.acHandoverState, sizeof(g_stCluster.stStatus.acHandoverState),
                "idle");
    g_stCluster.stStatus.acHandoverTarget[0] = '\0';
    return BF_CLUSTER_E_CAP_UNSUPPORTED;
  }
  return bf__cluster_begin_handover_freeze(acTarget);
}

int bf_cluster_handover_ack(dm_in const char *pcTargetDevID, dm_in uint64 u64NewEpoch)
{
  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pcTargetDevID))
  {
    return DM_INVALID;
  }
  if (BF_CROLE_HANDOVER_FREEZING != g_stCluster.stStatus.eRole)
  {
    return DM_LINK_ERR_STATE;
  }
  if (0 != strcmp(g_stCluster.stStatus.acHandoverTarget, pcTargetDevID))
  {
    return DM_INVALID;
  }
  if (u64NewEpoch <= g_stCluster.stStatus.u64ClusterEpoch)
  {
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  /* 切主完成：旧主降备并停全部主定时，绝不触碰任何 Bot 的 exec_device_id */
  bf__cluster_demote_to_follower(u64NewEpoch, pcTargetDevID, "handover_commit");
  bf__cluster_dfx_handover(DM_TRUE, DM_OK, "handover_commit", pcTargetDevID, u64NewEpoch, "ok");
  return DM_OK;
}

typedef struct cluster_wd_db_job
{
  char acLocalDev[BF_CLUSTER_DEV_ID_CAP];
  int64 i64NowWallMs;
  uint32 u32Count;
  bf_cluster_node_st astExpired[BF_CLUSTER_NODE_MAX];
  uint32 u32OnlineCount;
  bf_cluster_node_st astOnline[BF_CLUSTER_NODE_MAX];
  uint32 u32PrunedCount;
  char aacPruned[BF_CLUSTER_NODE_MAX][BF_CLUSTER_DEV_ID_CAP];
} cluster_wd_db_job_st;

static int bf__cluster_wd_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  cluster_wd_db_job_st *pstJ = (cluster_wd_db_job_st *)pvUser;
  dm_stmt_st *pstSel = NULL;
  int64 i64Cutoff = pstJ->i64NowWallMs - (int64)BF_CLUSTER_OFFLINE_MS;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  iRc = dm_db_prep(pstDb,
                   "SELECT device_id, name, os, device_form_factor, role_tier, is_metered, "
                   "rtt_ms, addr_lan, harnesses_json, last_sync_seq, last_seen_ms "
                   "FROM dev_node WHERE device_id != ?1 AND online = 1 AND last_seen_ms < ?2;",
                   &pstSel);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstSel, 1, pstJ->acLocalDev, -1);
  (void)dm_db_bind_int64(pstSel, 2, i64Cutoff);
  while ((DM_DB_ROW == dm_db_step(pstSel)) && (pstJ->u32Count < BF_CLUSTER_NODE_MAX))
  {
    bf_cluster_node_st *pstN = &pstJ->astExpired[pstJ->u32Count++];
    memset(pstN, 0, sizeof(*pstN));
    bf_str_copy(pstN->acDeviceID, sizeof(pstN->acDeviceID), dm_db_col_text(pstSel, 0));
    bf_str_copy(pstN->acName, sizeof(pstN->acName), dm_db_col_text(pstSel, 1));
    bf_str_copy(pstN->acOs, sizeof(pstN->acOs), dm_db_col_text(pstSel, 2));
    bf_str_copy(pstN->acFormFactor, sizeof(pstN->acFormFactor), dm_db_col_text(pstSel, 3));
    pstN->u32RoleTier = (uint32)dm_db_col_int(pstSel, 4);
    pstN->bIsMetered = (0 != dm_db_col_int(pstSel, 5)) ? DM_TRUE : DM_FALSE;
    pstN->bOnline = DM_FALSE;
    pstN->u32RttMs = (uint32)dm_db_col_int(pstSel, 6);
    bf_str_copy(pstN->acAddrLan, sizeof(pstN->acAddrLan), dm_db_col_text(pstSel, 7));
    bf_str_copy(pstN->acHarnessesJson, sizeof(pstN->acHarnessesJson), dm_db_col_text(pstSel, 8));
    pstN->u64LastSyncSeq = (uint64)dm_db_col_int64(pstSel, 9);
    pstN->i64LastSeenMs = dm_db_col_int64(pstSel, 10);
    pstN->i64UpdatedMs = pstJ->i64NowWallMs;
  }
  dm_db_finalize(pstSel);
  (void)bf__cluster_sync_load_online_db(pstDb, pstJ->acLocalDev, pstJ->astOnline,
                                        BF_CLUSTER_NODE_MAX, &pstJ->u32OnlineCount);
  (void)bf__cluster_prune_ghosts_db(pstDb, pstJ->acLocalDev,
                                    pstJ->i64NowWallMs - BF_CLUSTER_GHOST_PRUNE_MS, pstJ->aacPruned,
                                    BF_CLUSTER_NODE_MAX, &pstJ->u32PrunedCount);
  if (0u == pstJ->u32Count)
  {
    return DM_OK;
  }
  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < pstJ->u32Count); u32I++)
  {
    dm_stmt_st *pstUpd = NULL;
    iRc = dm_db_prep(pstDb,
                     "UPDATE dev_node SET online=0, updated_ms=?1 "
                     "WHERE device_id=?2 AND online=1;",
                     &pstUpd);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstUpd, 1, pstJ->i64NowWallMs);
      (void)dm_db_bind_text(pstUpd, 2, pstJ->astExpired[u32I].acDeviceID, -1);
      iRc = dm_db_step(pstUpd);
      dm_db_finalize(pstUpd);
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

static void bf__cluster_wd_db_done(dm_in int iRc, dm_io void *pvUser)
{
  cluster_wd_db_job_st *pstJ = (cluster_wd_db_job_st *)pvUser;
  uint32 u32I = 0u;

  g_stCluster.bWatchdogDbBusy = DM_FALSE;
  if ((DM_OK != iRc) || (DM_TRUE != g_stCluster.bInited) || (NULL == pstJ))
  {
    dm_free_tag(pstJ);
    return;
  }
  for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
  {
    const bf_cluster_node_st *pstSrc = &pstJ->astExpired[u32I];
    bf__cluster_node_slot_st *pstSlot = bf__cluster_alloc_or_find_node(pstSrc->acDeviceID);
    if (NULL != pstSlot)
    {
      pstSlot->stNode = *pstSrc;
      pstSlot->stNode.bOnline = DM_FALSE;
    }
    bf__cluster_emit_node_offline(pstSrc->acDeviceID);
    (void)sync_notify_change("dev_node", pstSrc->acDeviceID, NULL);
  }
  for (u32I = 0u; u32I < pstJ->u32OnlineCount; u32I++)
  {
    const bf_cluster_node_st *pstOn = &pstJ->astOnline[u32I];
    bf__cluster_node_slot_st *pstSlot = bf__cluster_find_node(pstOn->acDeviceID);
    if (NULL == pstSlot)
    {
      pstSlot = bf__cluster_alloc_or_find_node(pstOn->acDeviceID);
      if (NULL != pstSlot)
      {
        pstSlot->stNode = *pstOn;
      }
    }
  }
  if (pstJ->u32OnlineCount > 0u)
  {
    (void)bf_cluster_reconcile_role();
  }
  bf__cluster_evict_pruned_mem(pstJ->aacPruned, pstJ->u32PrunedCount);
  bf_cluster_scan_known_peers();
  dm_free_tag(pstJ);
}

static void bf__cluster_submit_watchdog_db_sync(dm_in int64 i64NowWallMs, dm_in uint64 u64NowMonoMs)
{
  cluster_wd_db_job_st *pstJ = NULL;

  if ((DM_TRUE != g_stCluster.bInited) || (DM_TRUE == g_stCluster.bWatchdogDbBusy))
  {
    return;
  }
  if ((0u != g_stCluster.u64LastWdDbMonoMs) && (u64NowMonoMs >= g_stCluster.u64LastWdDbMonoMs) &&
      ((u64NowMonoMs - g_stCluster.u64LastWdDbMonoMs) < BF__CLUSTER_WD_DB_INTERVAL_MS))
  {
    return;
  }
  pstJ = (cluster_wd_db_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return;
  }
  g_stCluster.u64LastWdDbMonoMs = u64NowMonoMs;
  bf_str_copy(pstJ->acLocalDev, sizeof(pstJ->acLocalDev), g_stCluster.stStatus.acLocalDeviceID);
  pstJ->i64NowWallMs = i64NowWallMs;
  g_stCluster.bWatchdogDbBusy = DM_TRUE;
  if (DM_OK != dm_db_submit(bf__cluster_wd_db_job, bf__cluster_wd_db_done, pstJ))
  {
    g_stCluster.bWatchdogDbBusy = DM_FALSE;
    dm_free_tag(pstJ);
  }
}

static void bf__cluster_on_watchdog_fire(dm_in const bf_sched_fire_ctx_st *pstCtx,
                                         dm_io void *pvUser)
{
  (void)pstCtx;
  (void)pvUser;
  if (DM_TRUE == g_stCluster.bInited)
  {
    (void)bf_cluster_watchdog_tick(bf__cluster_now_wall_ms(), bf__cluster_now_mono_ms());
  }
}

int bf_cluster_watchdog_tick(dm_in int64 i64NowWallMs, dm_in uint64 u64NowMonoMs)
{
  if (DM_TRUE != g_stCluster.bInited)
  {
    return DM_LINK_ERR_STATE;
  }

  /* 1. 休眠冻结检测：仅正向跳变 > 5000ms 触发，NTP 回拨 gap<0 绝不误触发 */
  if (DM_TRUE == g_stCluster.bClockInit)
  {
    int64 i64WallJump = i64NowWallMs - g_stCluster.i64LastWallMs;
    uint64 u64MonoJump = (u64NowMonoMs >= g_stCluster.u64LastMonoMs)
                             ? (u64NowMonoMs - g_stCluster.u64LastMonoMs)
                             : 0u;

    if ((BF_CROLE_PRIMARY == g_stCluster.stStatus.eRole) &&
        ((i64WallJump > (int64)BF_CLUSTER_SLEEP_JUMP_MS) ||
         (u64MonoJump > (uint64)BF_CLUSTER_SLEEP_JUMP_MS)))
    {
      bf__cluster_on_sleep_jump(u64NowMonoMs);
    }
  }
  bf__cluster_check_lease_unfreeze(u64NowMonoMs);
  g_stCluster.bClockInit = DM_TRUE;
  g_stCluster.i64LastWallMs = i64NowWallMs;
  g_stCluster.u64LastMonoMs = u64NowMonoMs;

  /* 2. 心跳超时巡检 + 后台 DB 对账 */
  bf__cluster_wd_sweep_heartbeats(i64NowWallMs);
  bf__cluster_submit_watchdog_db_sync(i64NowWallMs, u64NowMonoMs);

  /* 3. BF-187 切主冲刷 10 秒超时自动回滚 */
  bf__cluster_wd_check_handover_timeout(u64NowMonoMs);

  /* 4. 从设备监测主设备失联：30s 推黄条倒计时，满 outage_timeout_sec 自动选主（禁 tier=1） */
  bf__cluster_wd_check_primary_outage(u64NowMonoMs);
  return DM_OK;
}
