/**
 ******************************************************************************
 * @file    bf_biz_cluster_bot.c
 * @brief   B5 按 Bot 切换唯一主运行电脑（6427）、按 Bot 纳管电脑清单（6428/6429）
 *          与跨电脑受控执行 dev.tool.exec（6417）4 道安全关流水线。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.cluster.bot"

#include "bf_biz_cluster_priv.h"
#include "svc/usage/bf_catalog_gen.h"

#include <stdio.h>
#include <string.h>

#define BF__CLUSTER_HARNESS_SCAN_MAX 32u

/* ========================================================================== */
/* Harness 绿标/蓝灰标判定与内部查询辅助                                       */
/* ========================================================================== */

static char bf__cluster_ascii_lower(dm_in char cCh)
{
  if ((cCh >= 'A') && (cCh <= 'Z'))
  {
    return (char)(cCh + ('a' - 'A'));
  }
  return cCh;
}

static bool_t bf__cluster_str_ieq(dm_in const char *pcA, dm_in const char *pcB)
{
  size_t uI = 0u;

  if ((NULL == pcA) || (NULL == pcB))
  {
    return DM_FALSE;
  }
  while (('\0' != pcA[uI]) && ('\0' != pcB[uI]))
  {
    if (bf__cluster_ascii_lower(pcA[uI]) != bf__cluster_ascii_lower(pcB[uI]))
    {
      return DM_FALSE;
    }
    uI++;
  }
  return (pcA[uI] == pcB[uI]) ? DM_TRUE : DM_FALSE;
}

static bool_t bf__cluster_vendor_no_cli_required(dm_in const char *pcVendor)
{
  uint32 u32I = 0u;

  if ((NULL == pcVendor) || ('\0' == pcVendor[0]))
  {
    return DM_FALSE;
  }
  if (DM_TRUE == bf__cluster_str_ieq(pcVendor, "deepseek"))
  {
    return DM_TRUE;
  }
  for (u32I = 0u; u32I < BF_VENDOR_COUNT; u32I++)
  {
    if (DM_TRUE == bf__cluster_str_ieq(g_astBfVendors[u32I].pcID, pcVendor))
    {
      return (0u == g_astBfVendors[u32I].u32ProbeBinCount) ? DM_TRUE : DM_FALSE;
    }
  }
  return DM_FALSE;
}

bool_t bf_cluster_node_has_harness(dm_in const bf_cluster_node_st *pstNode,
                                   dm_in const char *pcVendor)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  uint32 u32Idx = 0u;
  int iErr = DM_OK;
  bool_t bReady = DM_FALSE;

  if ((NULL == pstNode) || (NULL == pcVendor) || ('\0' == pcVendor[0]))
  {
    return DM_FALSE;
  }
  if ((BF_ROLE_TIER_CONTROL_ONLY != pstNode->u32RoleTier) &&
      (DM_TRUE == bf__cluster_vendor_no_cli_required(pcVendor)))
  {
    return DM_TRUE;
  }
  if (('\0' == pstNode->acHarnessesJson[0]) || (0 == strcmp(pstNode->acHarnessesJson, "[]")))
  {
    return DM_FALSE;
  }
  pstDoc = dm_json_read(pstNode->acHarnessesJson, strlen(pstNode->acHarnessesJson),
                        BF_CLUSTER_HARNESS_CAP, &iErr);
  if (NULL == pstDoc)
  {
    return DM_FALSE;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  for (u32Idx = 0u; u32Idx < BF__CLUSTER_HARNESS_SCAN_MAX; u32Idx++)
  {
    char acPtrVendor[48];
    char acPtrEnabled[48];
    char acPtrStatus[48];
    const char *pcItemVendor = NULL;
    const char *pcItemStatus = NULL;
    bool_t bEnabled = DM_FALSE;

    (void)snprintf(acPtrVendor, sizeof(acPtrVendor), "/%u/vendor", u32Idx);
    pcItemVendor = dm_json_str(pstRoot, acPtrVendor, NULL);
    if (NULL == pcItemVendor)
    {
      break;
    }
    if (DM_TRUE != bf__cluster_str_ieq(pcItemVendor, pcVendor))
    {
      continue;
    }
    (void)snprintf(acPtrEnabled, sizeof(acPtrEnabled), "/%u/enabled", u32Idx);
    (void)snprintf(acPtrStatus, sizeof(acPtrStatus), "/%u/status", u32Idx);
    bEnabled = dm_json_bool(pstRoot, acPtrEnabled, DM_FALSE);
    pcItemStatus = dm_json_str(pstRoot, acPtrStatus, "");
    if ((DM_TRUE == bEnabled) && (0 == strcmp(pcItemStatus, "ok")))
    {
      bReady = DM_TRUE;
      break;
    }
  }

  dm_json_doc_free(pstDoc);
  return bReady;
}

static bool_t bf__cluster_node_has_any_cli_harness(dm_in const bf_cluster_node_st *pstNode)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  uint32 u32Idx = 0u;
  int iErr = DM_OK;
  bool_t bReady = DM_FALSE;

  if ((NULL == pstNode) || ('\0' == pstNode->acHarnessesJson[0]) ||
      (0 == strcmp(pstNode->acHarnessesJson, "[]")))
  {
    return DM_FALSE;
  }
  pstDoc = dm_json_read(pstNode->acHarnessesJson, strlen(pstNode->acHarnessesJson),
                        BF_CLUSTER_HARNESS_CAP, &iErr);
  if (NULL == pstDoc)
  {
    return DM_FALSE;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  for (u32Idx = 0u; u32Idx < BF__CLUSTER_HARNESS_SCAN_MAX; u32Idx++)
  {
    char acPtrVendor[48];
    char acPtrEnabled[48];
    char acPtrStatus[48];
    char acPtrBin[48];
    const char *pcItemVendor = NULL;
    const char *pcItemStatus = NULL;
    const char *pcItemBin = NULL;
    bool_t bEnabled = DM_FALSE;

    (void)snprintf(acPtrVendor, sizeof(acPtrVendor), "/%u/vendor", u32Idx);
    pcItemVendor = dm_json_str(pstRoot, acPtrVendor, NULL);
    if (NULL == pcItemVendor)
    {
      break;
    }
    (void)snprintf(acPtrEnabled, sizeof(acPtrEnabled), "/%u/enabled", u32Idx);
    (void)snprintf(acPtrStatus, sizeof(acPtrStatus), "/%u/status", u32Idx);
    (void)snprintf(acPtrBin, sizeof(acPtrBin), "/%u/bin", u32Idx);
    bEnabled = dm_json_bool(pstRoot, acPtrEnabled, DM_FALSE);
    pcItemStatus = dm_json_str(pstRoot, acPtrStatus, "");
    pcItemBin = dm_json_str(pstRoot, acPtrBin, "");
    if ((DM_TRUE == bEnabled) && (0 == strcmp(pcItemStatus, "ok")) && (NULL != pcItemBin) &&
        ('\0' != pcItemBin[0]))
    {
      bReady = DM_TRUE;
      break;
    }
  }

  dm_json_doc_free(pstDoc);
  return bReady;
}

bf_bot_dev_cap_et bf_cluster_eval_bot_dev_cap(dm_in const bf_cluster_node_st *pstNode,
                                              dm_in const char *pcBotVendor)
{
  if ((NULL == pstNode) || (pstNode->u32RoleTier < BF_ROLE_TIER_LAPTOP))
  {
    return BF_BOT_DEV_CONTROL_ONLY;
  }
  if ((NULL != pcBotVendor) && ('\0' != pcBotVendor[0]))
  {
    return (DM_TRUE == bf_cluster_node_has_harness(pstNode, pcBotVendor)) ? BF_BOT_DEV_HARNESS_READY
                                                                          : BF_BOT_DEV_MANAGED_ONLY;
  }
  return (DM_TRUE == bf__cluster_node_has_any_cli_harness(pstNode)) ? BF_BOT_DEV_HARNESS_READY
                                                                    : BF_BOT_DEV_MANAGED_ONLY;
}

static bf__cluster_managed_slot_st *bf__cluster_find_managed(dm_in int64 i64BotID,
                                                             dm_in const char *pcTargetDevID)
{
  uint32 u32I = 0u;

  if ((i64BotID <= 0) || (NULL == pcTargetDevID) || ('\0' == pcTargetDevID[0]))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_CLUSTER_MANAGED_MAX; u32I++)
  {
    if ((DM_TRUE == g_stCluster.astManaged[u32I].bUsed) &&
        (g_stCluster.astManaged[u32I].i64BotID == i64BotID) &&
        (0 == strcmp(g_stCluster.astManaged[u32I].acTargetDeviceID, pcTargetDevID)))
    {
      return &g_stCluster.astManaged[u32I];
    }
  }
  return NULL;
}

static bf__cluster_pending_sw_slot_st *bf__cluster_find_pending_sw(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_CLUSTER_PENDING_SW_MAX; u32I++)
  {
    if ((DM_TRUE == g_stCluster.astPendingSw[u32I].bUsed) &&
        (g_stCluster.astPendingSw[u32I].stReq.i64BotID == i64BotID))
    {
      return &g_stCluster.astPendingSw[u32I];
    }
  }
  return NULL;
}

static void bf__cluster_clear_pending_sw(dm_in int64 i64BotID)
{
  bf__cluster_pending_sw_slot_st *pstSlot = bf__cluster_find_pending_sw(i64BotID);
  if (NULL != pstSlot)
  {
    memset(pstSlot, 0, sizeof(*pstSlot));
  }
}

static bool_t bf__cluster_nonce_seen(dm_in const char *pcOriginDevID, dm_in const char *pcNonce)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF__CLUSTER_NONCE_RING_MAX; u32I++)
  {
    if ((DM_TRUE == g_stCluster.astNonceRing[u32I].bUsed) &&
        (0 == strcmp(g_stCluster.astNonceRing[u32I].acOriginDeviceID, pcOriginDevID)) &&
        (0 == strcmp(g_stCluster.astNonceRing[u32I].acNonce, pcNonce)))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void bf__cluster_nonce_record(dm_in const char *pcOriginDevID, dm_in const char *pcNonce)
{
  uint32 u32Pos = g_stCluster.u32NonceRingHead % BF__CLUSTER_NONCE_RING_MAX;
  bf__cluster_nonce_ent_st *pstEnt = &g_stCluster.astNonceRing[u32Pos];

  pstEnt->bUsed = DM_TRUE;
  bf_str_copy(pstEnt->acOriginDeviceID, sizeof(pstEnt->acOriginDeviceID), pcOriginDevID);
  bf_str_copy(pstEnt->acNonce, sizeof(pstEnt->acNonce), pcNonce);
  g_stCluster.u32NonceRingHead = (u32Pos + 1u) % BF__CLUSTER_NONCE_RING_MAX;
}

/* ========================================================================== */
/* 6401 dev.node.list 与 6428 bot.managed_devices.list                        */
/* ========================================================================== */

static bool_t bf__cluster_dev_view_before(dm_in const bf_bot_managed_dev_view_st *pstA,
                                          dm_in const bf_bot_managed_dev_view_st *pstB)
{
  if (pstA->bCanRunBot != pstB->bCanRunBot)
  {
    return (DM_TRUE == pstA->bCanRunBot) ? DM_TRUE : DM_FALSE;
  }
  if (pstA->bIsPrimary != pstB->bIsPrimary)
  {
    return (DM_TRUE == pstA->bIsPrimary) ? DM_TRUE : DM_FALSE;
  }
  if (pstA->bIsLocal != pstB->bIsLocal)
  {
    return (DM_TRUE == pstA->bIsLocal) ? DM_TRUE : DM_FALSE;
  }
  if (pstA->u32RoleTier != pstB->u32RoleTier)
  {
    return (pstA->u32RoleTier > pstB->u32RoleTier) ? DM_TRUE : DM_FALSE;
  }
  return (strcmp(pstA->acDeviceID, pstB->acDeviceID) < 0) ? DM_TRUE : DM_FALSE;
}

static void bf__cluster_dev_view_sort(dm_io bf_bot_managed_dev_view_st *pastViews,
                                      dm_in uint32 u32Count)
{
  uint32 u32I = 0u;
  for (u32I = 1u; u32I < u32Count; u32I++)
  {
    bf_bot_managed_dev_view_st stKey = pastViews[u32I];
    uint32 u32J = u32I;
    while ((u32J > 0u) && (DM_TRUE == bf__cluster_dev_view_before(&stKey, &pastViews[u32J - 1u])))
    {
      pastViews[u32J] = pastViews[u32J - 1u];
      u32J--;
    }
    pastViews[u32J] = stKey;
  }
}

int bf_cluster_node_list(dm_in int64 i64BotIDOpt, dm_out bf_bot_managed_dev_view_st *pastOut,
                         dm_in uint32 u32MaxOut, dm_out uint32 *pu32OutCount)
{
  bf_cluster_bot_info_st stBot;
  bool_t bHasBot = DM_FALSE;
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;
  uint32 u32Filled = 0u;

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pu32OutCount))
  {
    return DM_INVALID;
  }
  memset(&stBot, 0, sizeof(stBot));
  if ((i64BotIDOpt > 0) && (NULL != g_stCluster.stOpt.pfBotGetInfo))
  {
    if (DM_OK == g_stCluster.stOpt.pfBotGetInfo(i64BotIDOpt, &stBot, g_stCluster.stOpt.pvUser))
    {
      bHasBot = DM_TRUE;
    }
  }

  for (u32I = 0u; u32I < BF_CLUSTER_NODE_MAX; u32I++)
  {
    const bf_cluster_node_st *pstN = &g_stCluster.astNodes[u32I].stNode;
    if (DM_TRUE != g_stCluster.astNodes[u32I].bUsed)
    {
      continue;
    }
    if ((NULL != pastOut) && (u32Cnt < u32MaxOut))
    {
      bf_bot_managed_dev_view_st *pstV = &pastOut[u32Cnt];
      memset(pstV, 0, sizeof(*pstV));
      bf_str_copy(pstV->acDeviceID, sizeof(pstV->acDeviceID), pstN->acDeviceID);
      bf_str_copy(pstV->acName, sizeof(pstV->acName), pstN->acName);
      bf_str_copy(pstV->acOs, sizeof(pstV->acOs), pstN->acOs);
      bf_str_copy(pstV->acFormFactor, sizeof(pstV->acFormFactor), pstN->acFormFactor);
      pstV->u32RoleTier = pstN->u32RoleTier;
      pstV->bOnline = pstN->bOnline;
      pstV->bIsMetered = pstN->bIsMetered;
      pstV->u32RttMs = pstN->u32RttMs;
      pstV->bCanRunBot = ((DM_TRUE == bf_cluster_node_is_compute(pstN)) &&
                          (DM_TRUE == bf__cluster_node_has_any_cli_harness(pstN)))
                             ? DM_TRUE
                             : DM_FALSE;
      pstV->bVendorReady = (DM_TRUE == bHasBot) ? bf_cluster_node_has_harness(pstN, stBot.acVendor)
                                                : pstV->bCanRunBot;
      pstV->bIsLocal = (0 == strcmp(pstN->acDeviceID, g_stCluster.stStatus.acLocalDeviceID))
                           ? DM_TRUE
                           : DM_FALSE;
      pstV->bIsPrimary = (0 == strcmp(pstN->acDeviceID, g_stCluster.stStatus.acPrimaryDeviceID))
                             ? DM_TRUE
                             : DM_FALSE;
      pstV->eBotCap =
          bf_cluster_eval_bot_dev_cap(pstN, (DM_TRUE == bHasBot) ? stBot.acVendor : NULL);
      if (DM_TRUE == bHasBot)
      {
        pstV->bIsExecDevice =
            (0 == strcmp(stBot.acExecDeviceID, pstN->acDeviceID)) ? DM_TRUE : DM_FALSE;
      }
      if (i64BotIDOpt > 0)
      {
        bf__cluster_managed_slot_st *pstM = bf__cluster_find_managed(i64BotIDOpt, pstN->acDeviceID);
        if (NULL != pstM)
        {
          pstV->bManagedEnabled = pstM->bEnabled;
          pstV->u32ScopeMask = pstM->u32ScopeMask;
        }
      }
      u32Filled++;
    }
    u32Cnt++;
  }
  if (0 == i64BotIDOpt)
  {
    bf__cluster_append_allow_controls_view(pastOut, u32MaxOut, &u32Cnt, &u32Filled);
  }
  if ((NULL != pastOut) && (u32Filled > 1u))
  {
    bf__cluster_dev_view_sort(pastOut, u32Filled);
  }
  *pu32OutCount = u32Cnt;
  return DM_OK;
}

int bf_cluster_bot_managed_devices_list(dm_in int64 i64BotID, dm_out char *pcExecDevOut,
                                        dm_in size_t uExecDevCap,
                                        dm_out bf_bot_managed_dev_view_st *pastOut,
                                        dm_in uint32 u32MaxOut, dm_out uint32 *pu32OutCount)
{
  bf_cluster_bot_info_st stBot;

  if ((DM_TRUE != g_stCluster.bInited) || (i64BotID <= 0) || (NULL == pu32OutCount))
  {
    return DM_INVALID;
  }
  memset(&stBot, 0, sizeof(stBot));
  if ((NULL != pcExecDevOut) && (uExecDevCap > 0u))
  {
    pcExecDevOut[0] = '\0';
    if ((NULL != g_stCluster.stOpt.pfBotGetInfo) &&
        (DM_OK == g_stCluster.stOpt.pfBotGetInfo(i64BotID, &stBot, g_stCluster.stOpt.pvUser)))
    {
      bf_str_copy(pcExecDevOut, uExecDevCap, stBot.acExecDeviceID);
    }
  }
  return bf_cluster_node_list(i64BotID, pastOut, u32MaxOut, pu32OutCount);
}

/* ========================================================================== */
/* 6427 bot.exec_device.switch：按 Bot 切换唯一主运行电脑                      */
/* ========================================================================== */

static int bf__cluster_validate_switch_target(dm_in const bf_cluster_bot_info_st *pstBot,
                                              dm_in const bf_bot_exec_switch_req_st *pstReq)
{
  bf__cluster_node_slot_st *pstTarget = bf__cluster_find_node(pstReq->acTargetDeviceID);
  int64 i64Now = bf__cluster_now_wall_ms();

  if (NULL == pstTarget)
  {
    return DM_NOT_FOUND;
  }
  /* 校验 ①：必须 role_tier >= 10（手机/平板严禁跑 Bot） */
  if (pstTarget->stNode.u32RoleTier < BF_ROLE_TIER_LAPTOP)
  {
    return BF_CLUSTER_E_CAP_UNSUPPORTED;
  }
  /* 校验 ②：必须在线（>45s 无心跳判离线） */
  if ((DM_TRUE != pstTarget->stNode.bOnline) ||
      ((0 != strcmp(pstTarget->stNode.acDeviceID, g_stCluster.stStatus.acLocalDeviceID)) &&
       (i64Now > pstTarget->stNode.i64LastSeenMs) &&
       ((i64Now - pstTarget->stNode.i64LastSeenMs) > (int64)BF_CLUSTER_OFFLINE_MS)))
  {
    return BF_CLUSTER_E_DEVICE_OFFLINE;
  }
  /* 校验 ③：目标电脑必须已安装并启用该 Bot 对应厂商的 AI harness（绿标） */
  if (DM_TRUE != bf_cluster_node_has_harness(&pstTarget->stNode, pstBot->acVendor))
  {
    return BF_CLUSTER_E_HARNESS_NOT_ENABLED;
  }
  /* 校验 ④：若传入 expected_bind_epoch 且不匹配当前 bind_epoch，返 STALE_EPOCH */
  if ((DM_TRUE == pstReq->bHasExpectedBindEpoch) &&
      (pstReq->i64ExpectedBindEpoch != pstBot->i64BindEpoch))
  {
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  return DM_OK;
}

#define BF__CL_SW_FLUSH_TMO_MS 2000u

static bool_t bf__cluster_bot_allow_direct_wake(dm_in int64 i64BotID)
{
  bf_push_presence_st stPres;
  memset(&stPres, 0, sizeof(stPres));
  if ((DM_OK == push_presence_get(i64BotID, &stPres)) && (BF_BOT_ST_ERROR == stPres.eState))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

static void bf__cluster_commit_step_d(dm_in const bf_cluster_bot_info_st *pstBot,
                                      dm_in const bf_bot_exec_switch_req_st *pstReq,
                                      dm_in int64 i64NewEpoch, dm_in bool_t bFromWaitIdle,
                                      dm_in bool_t bAllowAutoDispatch,
                                      dm_out bf_bot_exec_switch_resp_st *pstRespOpt,
                                      dm_out bool_t *pbWokeOut)
{
  uint32 u32Dispatched = 0u;
  bool_t bWoke = DM_FALSE;
  dm_json_mut_doc_t *pstDoc = NULL;

  /* P1-4: 任意切绑提交成功后立即清除该 Bot 的任何旧 wait_idle 挂起槽防竞态覆写 */
  bf__cluster_clear_pending_sw(pstReq->i64BotID);

  /* 通知旧机按新 bind_epoch 废弃旧槽，防止延迟旧流式帧回灌 */
  if (('\0' != pstBot->acExecDeviceID[0]) &&
      (0 != strcmp(pstBot->acExecDeviceID, pstReq->acTargetDeviceID)))
  {
    if (0 != strcmp(pstBot->acExecDeviceID, g_stCluster.stStatus.acLocalDeviceID))
    {
      int64 i64OldTurn =
          bf_cluster_rturn_out_turn_for_bot(pstReq->i64BotID, pstBot->acExecDeviceID);
      if (i64OldTurn > 0)
      {
        (void)bf_cluster_rturn_cancel(i64OldTurn, pstReq->i64BotID, NULL);
      }
    }
    if (NULL != g_stCluster.stOpt.pfDiscardSlot)
    {
      g_stCluster.stOpt.pfDiscardSlot(pstReq->i64BotID, pstBot->acExecDeviceID, i64NewEpoch,
                                      g_stCluster.stOpt.pvUser);
    }
  }

  /* F2 Step D Gate: error 停机/禁止自动派发时绝不调用 pfBotWakeQueued */
  if ((DM_TRUE == bAllowAutoDispatch) && (NULL != g_stCluster.stOpt.pfBotWakeQueued) &&
      ((DM_TRUE == bFromWaitIdle) || (pstBot->u32QueuedCount > 0u)))
  {
    if (DM_OK == g_stCluster.stOpt.pfBotWakeQueued(pstReq->i64BotID, &u32Dispatched,
                                                   g_stCluster.stOpt.pvUser))
    {
      bWoke = DM_TRUE;
    }
  }

  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL != pstDoc)
  {
    dm_json_mut_val_t *pstObj = dm_json_mut_obj(pstDoc);
    dm_json_mut_set_root(pstDoc, pstObj);
    (void)dm_json_mut_obj_add_int(pstDoc, pstObj, "bot_id", pstReq->i64BotID);
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "exec_device_id", pstReq->acTargetDeviceID);
    (void)dm_json_mut_obj_add_int(pstDoc, pstObj, "bind_epoch", i64NewEpoch);
    (void)dm_json_mut_obj_add_u64(pstDoc, pstObj, "dispatched_queued", (uint64)u32Dispatched);
    bf__cluster_emit_mut_doc(BF_CLUSTER_TOPIC_BOT, "bot_exec_switched", pstDoc);
  }

  if (NULL != pstRespOpt)
  {
    memset(pstRespOpt, 0, sizeof(*pstRespOpt));
    pstRespOpt->bOk = DM_TRUE;
    pstRespOpt->i64BotID = pstReq->i64BotID;
    bf_str_copy(pstRespOpt->acExecDeviceID, sizeof(pstRespOpt->acExecDeviceID),
                pstReq->acTargetDeviceID);
    pstRespOpt->i64BindEpoch = i64NewEpoch;
    bf_str_copy(pstRespOpt->acState, sizeof(pstRespOpt->acState), "committed");
    pstRespOpt->u32DispatchedQueued = u32Dispatched;
  }
  if (NULL != pbWokeOut)
  {
    *pbWokeOut = bWoke;
  }
}

static int bf__cluster_commit_bot_switch(dm_in const bf_cluster_bot_info_st *pstBot,
                                         dm_in const bf_bot_exec_switch_req_st *pstReq,
                                         dm_out bf_bot_exec_switch_resp_st *pstResp)
{
  int64 i64NewEpoch = pstBot->i64BindEpoch + 1;
  int iRc = DM_OK;

  if (NULL == g_stCluster.stOpt.pfBotCommitSwitch)
  {
    return DM_UNSUPPORTED;
  }
  iRc = g_stCluster.stOpt.pfBotCommitSwitch(
      pstReq->i64BotID, pstReq->acTargetDeviceID, pstReq->bHasExpectedBindEpoch,
      pstReq->i64ExpectedBindEpoch, &i64NewEpoch, g_stCluster.stOpt.pvUser);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  bf__cluster_commit_step_d(pstBot, pstReq, i64NewEpoch, DM_FALSE,
                            bf__cluster_bot_allow_direct_wake(pstReq->i64BotID), pstResp, NULL);
  return DM_OK;
}

typedef struct bf__cl_bot_sw_ctx
{
  bf_cluster_bot_info_st stBot;
  bf_bot_exec_switch_req_st stReq;
  int64 i64NewEpoch;
  bool_t bFromWaitIdle;
  bool_t bAllowAutoDispatch;
  bool_t bStepDDone;
  uint32 u32Refs;
  uint32 u32FlushTmoJobID;
  bf_cluster_bot_exec_switch_done_cb pfSwitchDone;
  bf_cluster_bot_idle_done_fn pfIdleDone;
  void *pvUser;
} bf__cl_bot_sw_ctx_st;

static void bf__cl_bot_sw_release(dm_io bf__cl_bot_sw_ctx_st *pstC)
{
  if ((NULL == pstC) || (0u == pstC->u32Refs))
    return;
  pstC->u32Refs--;
  if (0u == pstC->u32Refs)
    dm_free_tag(pstC);
}

static void bf__cl_bot_sw_finish_step_d(dm_io bf__cl_bot_sw_ctx_st *pstC)
{
  bf_bot_exec_switch_resp_st stResp;
  bool_t bWoke = DM_FALSE;

  if ((NULL == pstC) || (DM_TRUE == pstC->bStepDDone))
    return;
  pstC->bStepDDone = DM_TRUE;
  if (0u != pstC->u32FlushTmoJobID)
  {
    uint32 u32Job = pstC->u32FlushTmoJobID;
    pstC->u32FlushTmoJobID = 0u;
    if (DM_OK == sched_cancel(u32Job))
      bf__cl_bot_sw_release(pstC);
  }
  memset(&stResp, 0, sizeof(stResp));
  bf__cluster_commit_step_d(&pstC->stBot, &pstC->stReq, pstC->i64NewEpoch, pstC->bFromWaitIdle,
                            pstC->bAllowAutoDispatch, &stResp, &bWoke);
  if (NULL != pstC->pfSwitchDone)
    pstC->pfSwitchDone(DM_OK, &stResp, pstC->pvUser);
  if (NULL != pstC->pfIdleDone)
    pstC->pfIdleDone(DM_OK, bWoke, pstC->pvUser);
}

static void bf__cl_bot_sw_on_flush_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__cl_bot_sw_ctx_st *pstC = (bf__cl_bot_sw_ctx_st *)pvUser;
  (void)iRc;
  bf__cl_bot_sw_finish_step_d(pstC);
  bf__cl_bot_sw_release(pstC);
}

static void bf__cl_bot_sw_on_flush_tmo(dm_in const bf_sched_fire_ctx_st *pstFire,
                                       dm_io void *pvUser)
{
  bf__cl_bot_sw_ctx_st *pstC = (bf__cl_bot_sw_ctx_st *)pvUser;
  (void)pstFire;
  if (NULL == pstC)
    return;
  pstC->u32FlushTmoJobID = 0u;
  bf__cl_bot_sw_finish_step_d(pstC);
  bf__cl_bot_sw_release(pstC);
}

static void bf__cl_bot_sw_on_db_done(dm_in int iRc, dm_in int64 i64NewEpoch, dm_io void *pvUser)
{
  bf__cl_bot_sw_ctx_st *pstC = (bf__cl_bot_sw_ctx_st *)pvUser;

  if (NULL == pstC)
    return;
  if (DM_OK != iRc)
  {
    if (NULL != pstC->pfSwitchDone)
      pstC->pfSwitchDone(iRc, NULL, pstC->pvUser);
    if (NULL != pstC->pfIdleDone)
      pstC->pfIdleDone(iRc, DM_FALSE, pstC->pvUser);
    bf__cl_bot_sw_release(pstC);
    return;
  }
  pstC->i64NewEpoch = i64NewEpoch;
  if (NULL != g_stCluster.stOpt.pfFlushSyncAll)
  {
    bf_sched_job_req_st stTmo;
    memset(&stTmo, 0, sizeof(stTmo));
    stTmo.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
    stTmo.u32DelayMs = BF__CL_SW_FLUSH_TMO_MS;
    stTmo.pfCb = bf__cl_bot_sw_on_flush_tmo;
    stTmo.pvUser = pstC;
    pstC->u32Refs++;
    if (DM_OK == sched_schedule(&stTmo, &pstC->u32FlushTmoJobID))
      pstC->u32Refs++;
    if (DM_OK == g_stCluster.stOpt.pfFlushSyncAll(bf__cl_bot_sw_on_flush_done, pstC,
                                                  g_stCluster.stOpt.pvUser))
    {
      bf__cl_bot_sw_release(pstC);
      return;
    }
    bf__cl_bot_sw_release(pstC);
  }
  bf__cl_bot_sw_finish_step_d(pstC);
  bf__cl_bot_sw_release(pstC);
}

static int bf__cl_bot_sw_start_async(dm_in const bf_cluster_bot_info_st *pstBot,
                                     dm_in const bf_bot_exec_switch_req_st *pstReq,
                                     dm_in bool_t bFromWaitIdle, dm_in bool_t bAllowAutoDispatch,
                                     dm_in bf_cluster_bot_exec_switch_done_cb pfSwitchDone,
                                     dm_in bf_cluster_bot_idle_done_fn pfIdleDone,
                                     dm_io void *pvUser)
{
  bf__cl_bot_sw_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  if ((NULL == g_stCluster.stOpt.pfBotCommitSwitchAsync) &&
      (NULL == g_stCluster.stOpt.pfBotCommitSwitch))
  {
    return DM_UNSUPPORTED;
  }
  pstC = (bf__cl_bot_sw_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    return DM_ALLOC;
  }
  pstC->stBot = *pstBot;
  pstC->stReq = *pstReq;
  pstC->u32Refs = 1u;
  pstC->bFromWaitIdle = bFromWaitIdle;
  pstC->bAllowAutoDispatch = bAllowAutoDispatch;
  pstC->pfSwitchDone = pfSwitchDone;
  pstC->pfIdleDone = pfIdleDone;
  pstC->pvUser = pvUser;

  if (NULL != g_stCluster.stOpt.pfBotCommitSwitchAsync)
  {
    iRc = g_stCluster.stOpt.pfBotCommitSwitchAsync(
        pstReq->i64BotID, pstReq->acTargetDeviceID, pstReq->bHasExpectedBindEpoch,
        pstReq->i64ExpectedBindEpoch, bf__cl_bot_sw_on_db_done, pstC, g_stCluster.stOpt.pvUser);
    if (DM_OK != iRc)
    {
      dm_free_tag(pstC);
    }
    return iRc;
  }
  {
    int64 i64NewEpoch = pstBot->i64BindEpoch + 1;
    iRc = g_stCluster.stOpt.pfBotCommitSwitch(
        pstReq->i64BotID, pstReq->acTargetDeviceID, pstReq->bHasExpectedBindEpoch,
        pstReq->i64ExpectedBindEpoch, &i64NewEpoch, g_stCluster.stOpt.pvUser);
    bf__cl_bot_sw_on_db_done(iRc, i64NewEpoch, pstC);
    return DM_OK;
  }
}

static int bf__cluster_queue_pending_switch(dm_in const bf_bot_exec_switch_req_st *pstReq,
                                            dm_in const bf_cluster_bot_info_st *pstBot,
                                            dm_out bf_bot_exec_switch_resp_st *pstResp)
{
  bf__cluster_pending_sw_slot_st *pstSlot = bf__cluster_find_pending_sw(pstReq->i64BotID);
  uint32 u32I = 0u;

  if (NULL == pstSlot)
  {
    for (u32I = 0u; u32I < BF_CLUSTER_PENDING_SW_MAX; u32I++)
    {
      if (DM_FALSE == g_stCluster.astPendingSw[u32I].bUsed)
      {
        pstSlot = &g_stCluster.astPendingSw[u32I];
        pstSlot->bUsed = DM_TRUE;
        break;
      }
    }
  }
  if (NULL == pstSlot)
  {
    return DM_BUSY;
  }
  pstSlot->stReq = *pstReq;
  /* P1-4: 未显式传 expected_bind_epoch 时自动快照当前 bind_epoch，防期间并发切主后被旧挂起覆写 */
  if (DM_FALSE == pstSlot->stReq.bHasExpectedBindEpoch)
  {
    pstSlot->stReq.bHasExpectedBindEpoch = DM_TRUE;
    pstSlot->stReq.i64ExpectedBindEpoch = pstBot->i64BindEpoch;
  }
  if (NULL != pstResp)
  {
    memset(pstResp, 0, sizeof(*pstResp));
    pstResp->bOk = DM_TRUE;
    pstResp->i64BotID = pstReq->i64BotID;
    bf_str_copy(pstResp->acExecDeviceID, sizeof(pstResp->acExecDeviceID), pstBot->acExecDeviceID);
    pstResp->i64BindEpoch = pstBot->i64BindEpoch;
    bf_str_copy(pstResp->acState, sizeof(pstResp->acState), "pending");
  }
  return DM_OK;
}

static int bf__cluster_prepare_exec_switch(dm_in const bf_bot_exec_switch_req_st *pstReq,
                                           dm_out bf_cluster_bot_info_st *pstBotOut,
                                           dm_out bf_bot_exec_switch_resp_st *pstPendRespOpt,
                                           dm_out bool_t *pbQueuedPending)
{
  int iRc = DM_OK;

  *pbQueuedPending = DM_FALSE;
  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pstReq) || (pstReq->i64BotID <= 0) ||
      ('\0' == pstReq->acTargetDeviceID[0]))
  {
    return DM_INVALID;
  }
  if (!bf__cluster_is_write_allowed())
  {
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  if (NULL == g_stCluster.stOpt.pfBotGetInfo)
  {
    return DM_UNSUPPORTED;
  }
  memset(pstBotOut, 0, sizeof(*pstBotOut));
  iRc = g_stCluster.stOpt.pfBotGetInfo(pstReq->i64BotID, pstBotOut, g_stCluster.stOpt.pvUser);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = bf__cluster_validate_switch_target(pstBotOut, pstReq);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_TRUE == pstBotOut->bTurnRunning)
  {
    if (BF_SWITCH_MODE_REJECT == pstReq->eMode)
    {
      return BF_CLUSTER_E_BOT_BUSY;
    }
    if (BF_SWITCH_MODE_WAIT_IDLE == pstReq->eMode)
    {
      iRc = bf__cluster_queue_pending_switch(pstReq, pstBotOut, pstPendRespOpt);
      if (DM_OK == iRc)
      {
        *pbQueuedPending = DM_TRUE;
      }
      return iRc;
    }
    if (BF_SWITCH_MODE_STOP_NOW != pstReq->eMode)
    {
      return DM_INVALID;
    }
    if (NULL == g_stCluster.stOpt.pfTurnCancel)
    {
      return DM_UNSUPPORTED;
    }
    iRc = g_stCluster.stOpt.pfTurnCancel(pstReq->i64BotID, pstBotOut->acExecDeviceID,
                                         g_stCluster.stOpt.pvUser);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  return DM_OK;
}

int bf_cluster_bot_exec_device_switch(dm_in const bf_bot_exec_switch_req_st *pstReq,
                                      dm_out bf_bot_exec_switch_resp_st *pstResp)
{
  bf_cluster_bot_info_st stBot;
  bool_t bPending = DM_FALSE;
  int iRc = bf__cluster_prepare_exec_switch(pstReq, &stBot, pstResp, &bPending);
  if ((DM_OK != iRc) || (DM_TRUE == bPending))
  {
    return iRc;
  }
  return bf__cluster_commit_bot_switch(&stBot, pstReq, pstResp);
}

int bf_cluster_bot_exec_device_switch_async(dm_in const bf_bot_exec_switch_req_st *pstReq,
                                            dm_in bf_cluster_bot_exec_switch_done_cb pfDone,
                                            dm_io void *pvUser)
{
  bf_cluster_bot_info_st stBot;
  bf_bot_exec_switch_resp_st stPendResp;
  bool_t bPending = DM_FALSE;
  int iRc = DM_OK;

  if (NULL == g_stCluster.stOpt.pfBotCommitSwitchAsync)
  {
    memset(&stPendResp, 0, sizeof(stPendResp));
    iRc = bf_cluster_bot_exec_device_switch(pstReq, &stPendResp);
    if ((DM_OK == iRc) && (NULL != pfDone))
    {
      pfDone(DM_OK, &stPendResp, pvUser);
    }
    return iRc;
  }
  memset(&stPendResp, 0, sizeof(stPendResp));
  iRc = bf__cluster_prepare_exec_switch(pstReq, &stBot, &stPendResp, &bPending);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_TRUE == bPending)
  {
    if (NULL != pfDone)
    {
      pfDone(DM_OK, &stPendResp, pvUser);
    }
    return DM_OK;
  }
  return bf__cl_bot_sw_start_async(&stBot, pstReq, DM_FALSE,
                                   bf__cluster_bot_allow_direct_wake(pstReq->i64BotID), pfDone,
                                   NULL, pvUser);
}

int bf_cluster_on_bot_turn_idle(dm_in int64 i64BotID, dm_out bf_bot_exec_switch_resp_st *pstRespOpt)
{
  bf__cluster_pending_sw_slot_st *pstSlot = bf__cluster_find_pending_sw(i64BotID);
  bf_bot_exec_switch_req_st stReq;
  bf_cluster_bot_info_st stBot;
  int iRc = DM_OK;

  if ((DM_TRUE != g_stCluster.bInited) || (i64BotID <= 0))
  {
    return DM_INVALID;
  }
  if (NULL == pstSlot)
  {
    return DM_OK;
  }
  if (!bf__cluster_is_write_allowed())
  {
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  if (NULL == g_stCluster.stOpt.pfBotGetInfo)
  {
    return DM_UNSUPPORTED;
  }
  memset(&stBot, 0, sizeof(stBot));
  iRc = g_stCluster.stOpt.pfBotGetInfo(i64BotID, &stBot, g_stCluster.stOpt.pvUser);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  /* P1-4: 必须复核 !stBot.bTurnRunning 后才允许消费挂起槽切绑 */
  if (DM_TRUE == stBot.bTurnRunning)
  {
    return BF_CLUSTER_E_BOT_BUSY;
  }
  stReq = pstSlot->stReq;
  pstSlot->bUsed = DM_FALSE;

  iRc = bf__cluster_validate_switch_target(&stBot, &stReq);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  return bf__cluster_commit_bot_switch(&stBot, &stReq, pstRespOpt);
}

int bf_cluster_on_bot_turn_idle_async(dm_in int64 i64BotID, dm_in bool_t bAllowAutoDispatch,
                                      dm_in bf_cluster_bot_idle_done_fn pfDone, dm_io void *pvUser)
{
  bf__cluster_pending_sw_slot_st *pstSlot = NULL;
  bf_bot_exec_switch_req_st stReq;
  bf_cluster_bot_info_st stBot;
  int iRc = DM_OK;

  if ((DM_TRUE != g_stCluster.bInited) || (i64BotID <= 0))
  {
    return DM_INVALID;
  }
  pstSlot = bf__cluster_find_pending_sw(i64BotID);
  if (NULL == pstSlot)
  {
    if (NULL != pfDone)
    {
      pfDone(DM_OK, DM_FALSE, pvUser);
    }
    return DM_OK;
  }
  if (!bf__cluster_is_write_allowed())
  {
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  if (NULL == g_stCluster.stOpt.pfBotGetInfo)
  {
    return DM_UNSUPPORTED;
  }
  memset(&stBot, 0, sizeof(stBot));
  iRc = g_stCluster.stOpt.pfBotGetInfo(i64BotID, &stBot, g_stCluster.stOpt.pvUser);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_TRUE == stBot.bTurnRunning)
  {
    return BF_CLUSTER_E_BOT_BUSY;
  }
  stReq = pstSlot->stReq;
  pstSlot->bUsed = DM_FALSE;

  iRc = bf__cluster_validate_switch_target(&stBot, &stReq);
  if (DM_OK != iRc)
  {
    if (NULL != pfDone)
    {
      pfDone(iRc, DM_FALSE, pvUser);
    }
    return DM_OK;
  }
  return bf__cl_bot_sw_start_async(&stBot, &stReq, DM_TRUE, bAllowAutoDispatch, NULL, pfDone,
                                   pvUser);
}

int bf_cluster_bot_apply_remote_commit(dm_in int64 i64BotID, dm_in const char *pcExecDeviceID,
                                       dm_in int64 i64BindEpoch,
                                       dm_in bf_cluster_bot_commit_done_fn pfDone,
                                       dm_io void *pvUser)
{
  if ((DM_TRUE != g_stCluster.bInited) || (i64BotID <= 0) || (NULL == pcExecDeviceID) ||
      ('\0' == pcExecDeviceID[0]) || (i64BindEpoch <= 0))
  {
    return DM_INVALID;
  }
  if (NULL == g_stCluster.stOpt.pfBotMirrorCommit)
  {
    return DM_UNSUPPORTED;
  }
  return g_stCluster.stOpt.pfBotMirrorCommit(i64BotID, pcExecDeviceID, i64BindEpoch, pfDone, pvUser,
                                             g_stCluster.stOpt.pvUser);
}

int bf_cluster_verify_bot_bind_epoch(dm_in int64 i64BotID, dm_in int64 i64FrameBindEpoch)
{
  bf_cluster_bot_info_st stBot;
  int iRc = DM_OK;

  if ((DM_TRUE != g_stCluster.bInited) || (i64BotID <= 0))
  {
    return DM_INVALID;
  }
  if (NULL == g_stCluster.stOpt.pfBotGetInfo)
  {
    return DM_UNSUPPORTED;
  }
  memset(&stBot, 0, sizeof(stBot));
  iRc = g_stCluster.stOpt.pfBotGetInfo(i64BotID, &stBot, g_stCluster.stOpt.pvUser);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (i64FrameBindEpoch < stBot.i64BindEpoch)
  {
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  return DM_OK;
}

/* ========================================================================== */
/* 6429 bot.managed_devices.set：兼容无 harness 电脑，严禁 tier=1 手机/平板   */
/* ========================================================================== */

int bf_cluster_bot_managed_devices_set(dm_in int64 i64BotID,
                                       dm_in const bf_bot_managed_item_st *pastItems,
                                       dm_in uint32 u32Count, dm_out uint32 *pu32ManagedCount)
{
  uint32 u32I = 0u;
  int64 i64Now = bf__cluster_now_wall_ms();
  uint32 u32TotalEnabled = 0u;

  if ((DM_TRUE != g_stCluster.bInited) || (i64BotID <= 0) ||
      ((u32Count > 0u) && (NULL == pastItems)))
  {
    return DM_INVALID;
  }
  if (!bf__cluster_is_write_allowed())
  {
    return BF_CLUSTER_E_STALE_EPOCH;
  }

  /* 全量预校验：不留半成品写入 */
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    const bf_bot_managed_item_st *pstIt = &pastItems[u32I];
    bf__cluster_node_slot_st *pstNode = bf__cluster_find_node(pstIt->acTargetDeviceID);

    if ('\0' == pstIt->acTargetDeviceID[0])
    {
      return DM_INVALID;
    }
    if (NULL == pstNode)
    {
      return DM_NOT_FOUND;
    }
    /* 严禁 role_tier=1 手机/平板加入纳管清单；允许无/未启 harness 的任意电脑（role_tier>=10） */
    if (pstNode->stNode.u32RoleTier < BF_ROLE_TIER_LAPTOP)
    {
      return BF_CLUSTER_E_CAP_UNSUPPORTED;
    }
    if (0u != (pstIt->u32ScopeMask & (~BF_MANAGED_SCOPE_ALL)))
    {
      return DM_INVALID;
    }
  }

  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    const bf_bot_managed_item_st *pstIt = &pastItems[u32I];
    bf__cluster_managed_slot_st *pstSlot =
        bf__cluster_find_managed(i64BotID, pstIt->acTargetDeviceID);
    uint32 u32Scope = (0u != pstIt->u32ScopeMask) ? pstIt->u32ScopeMask : BF_MANAGED_SCOPE_ALL;

    if (NULL == pstSlot)
    {
      uint32 u32K = 0u;
      for (u32K = 0u; u32K < BF_CLUSTER_MANAGED_MAX; u32K++)
      {
        if (DM_FALSE == g_stCluster.astManaged[u32K].bUsed)
        {
          pstSlot = &g_stCluster.astManaged[u32K];
          pstSlot->bUsed = DM_TRUE;
          pstSlot->i64BotID = i64BotID;
          bf_str_copy(pstSlot->acTargetDeviceID, sizeof(pstSlot->acTargetDeviceID),
                      pstIt->acTargetDeviceID);
          break;
        }
      }
    }
    if (NULL == pstSlot)
    {
      return DM_BUSY;
    }
    pstSlot->u32ScopeMask = u32Scope;
    pstSlot->bEnabled = pstIt->bEnabled;
    pstSlot->i64UpdatedMs = i64Now;
    (void)bf__cluster_submit_save_managed(i64BotID, pstSlot->acTargetDeviceID,
                                          pstSlot->u32ScopeMask, pstSlot->bEnabled, i64Now);
  }

  for (u32I = 0u; u32I < BF_CLUSTER_MANAGED_MAX; u32I++)
  {
    if ((DM_TRUE == g_stCluster.astManaged[u32I].bUsed) &&
        (g_stCluster.astManaged[u32I].i64BotID == i64BotID) &&
        (DM_TRUE == g_stCluster.astManaged[u32I].bEnabled))
    {
      u32TotalEnabled++;
    }
  }
  if (NULL != pu32ManagedCount)
  {
    *pu32ManagedCount = u32TotalEnabled;
  }
  return DM_OK;
}

/* ========================================================================== */
/* 6417 dev.tool.exec：跨电脑操控 4 道安全关流水线                             */
/* ========================================================================== */

static uint32 bf__cluster_op_required_scope(dm_in const char *pcOp)
{
  if ((NULL == pcOp) || ('\0' == pcOp[0]))
  {
    return 0u;
  }
  if ((0 == strcmp(pcOp, "file.read")) || (0 == strcmp(pcOp, "git.status")) ||
      (0 == strcmp(pcOp, "git.diff")) || (0 == strcmp(pcOp, "git.log")))
  {
    return BF_MANAGED_SCOPE_READ;
  }
  if ((0 == strcmp(pcOp, "file.write")) || (0 == strcmp(pcOp, "cmd.run")) ||
      (0 == strcmp(pcOp, "git.op")) || (0 == strcmp(pcOp, "git.stage_hunk")))
  {
    return BF_MANAGED_SCOPE_WRITE_CMD;
  }
  if ((0 == strcmp(pcOp, "cua.action")) || (0 == strcmp(pcOp, "browser.cdp")) ||
      (0 == strcmp(pcOp, "desktop.cua")))
  {
    return BF_MANAGED_SCOPE_DESKTOP_BROWSER;
  }
  return 0u;
}

static int bf__cluster_build_exec_sign_msg(dm_in const bf_tool_exec_req_st *pstReq,
                                           dm_out char *pcMsg, dm_in size_t uCap,
                                           dm_out size_t *puLen)
{
  int iN = 0;

  /* P0-4: 强制 payload_sha256 与 nonce 非空，并将 origin_device_id 与 target_path 纳入签名串 */
  if (('\0' == pstReq->acOriginDeviceID[0]) || ('\0' == pstReq->acTargetDeviceID[0]) ||
      ('\0' == pstReq->acOp[0]) || ('\0' == pstReq->acPayloadSha256[0]) ||
      ('\0' == pstReq->acNonce[0]))
  {
    return DM_INVALID;
  }
  iN = snprintf(pcMsg, uCap, "%llu|%lld|%lld|%s|%s|%s|%s|%s|%s",
                (unsigned long long)pstReq->u64ClusterEpoch, (long long)pstReq->i64BotID,
                (long long)pstReq->i64BindEpoch, pstReq->acOriginDeviceID, pstReq->acTargetDeviceID,
                pstReq->acOp, pstReq->acTargetPath, pstReq->acPayloadSha256, pstReq->acNonce);
  if ((iN < 0) || ((size_t)iN >= uCap))
  {
    return DM_OVERFLOW;
  }
  *puLen = (size_t)iN;
  return DM_OK;
}

static bool_t bf__cluster_path_has_escape(dm_in const char *pcPath)
{
  const char *pcCur = pcPath;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_TRUE;
  }
  while ('\0' != *pcCur)
  {
    /* 检测 .. 路径穿越片段 */
    if (('.' == pcCur[0]) && ('.' == pcCur[1]))
    {
      bool_t bPrevSep = (pcCur == pcPath) || ('/' == pcCur[-1]) || ('\\' == pcCur[-1]);
      bool_t bNextSep = ('\0' == pcCur[2]) || ('/' == pcCur[2]) || ('\\' == pcCur[2]);
      if ((DM_TRUE == bPrevSep) && (DM_TRUE == bNextSep))
      {
        return DM_TRUE;
      }
    }
    /* 检测 URL 编码 %2e / %2E 绕过 */
    if (('%' == pcCur[0]) && ('2' == pcCur[1]) && (('e' == pcCur[2]) || ('E' == pcCur[2])))
    {
      return DM_TRUE;
    }
    pcCur++;
  }
  return DM_FALSE;
}

static int bf__cluster_verify_exec_gates(dm_in const bf_tool_exec_req_st *pstReq,
                                         dm_in uint32 u32ReqScope)
{
  bf__cluster_node_slot_st *pstTargetNode = bf__cluster_find_node(pstReq->acTargetDeviceID);
  bf__cluster_managed_slot_st *pstManaged = NULL;
  bf_cluster_allow_ent_st stOriginAllow;
  bf_cluster_bot_info_st stBot;
  uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
  char acSignMsg[1536];
  size_t uSignMsgLen = 0u;
  int iRc = DM_OK;

  /* 第 1 关：目标在线 + 纳管授权清单 + scope_mask */
  if ((NULL == pstTargetNode) || (DM_TRUE != pstTargetNode->stNode.bOnline))
  {
    return BF_CLUSTER_E_DEVICE_OFFLINE;
  }
  if (pstTargetNode->stNode.u32RoleTier < BF_ROLE_TIER_LAPTOP)
  {
    return BF_CLUSTER_E_CAP_UNSUPPORTED;
  }
  pstManaged = bf__cluster_find_managed(pstReq->i64BotID, pstReq->acTargetDeviceID);
  if ((NULL == pstManaged) || (DM_TRUE != pstManaged->bEnabled) ||
      (0u == (pstManaged->u32ScopeMask & u32ReqScope)))
  {
    return BF_CLUSTER_E_NOT_MANAGED;
  }

  /* 第 2 关：白名单 + epoch/bind_epoch + Nonce 防重放 + Ed25519 */
  if (DM_FALSE == bf__cluster_copy_allow(pstReq->acOriginDeviceID, &stOriginAllow))
  {
    return BF_CLUSTER_E_REMOTE_EXEC_DENIED;
  }
  if (BF_ALLOW_ST_REVOKE_PENDING == stOriginAllow.iRevoked)
  {
    return BF_CLUSTER_E_REVOKE_PENDING;
  }
  if (BF_ALLOW_ST_REVOKED == stOriginAllow.iRevoked)
  {
    return BF_CLUSTER_E_REMOTE_EXEC_DENIED;
  }
  if (pstReq->u64ClusterEpoch < g_stCluster.stStatus.u64ClusterEpoch)
  {
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  if (NULL == g_stCluster.stOpt.pfBotGetInfo)
  {
    return BF_CLUSTER_E_REMOTE_EXEC_DENIED;
  }
  memset(&stBot, 0, sizeof(stBot));
  iRc = g_stCluster.stOpt.pfBotGetInfo(pstReq->i64BotID, &stBot, g_stCluster.stOpt.pvUser);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if ((0 != strcmp(pstReq->acOriginDeviceID, stBot.acExecDeviceID)) ||
      (pstReq->i64BindEpoch < stBot.i64BindEpoch))
  {
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  if (('\0' == pstReq->acNonce[0]) || ('\0' == pstReq->acPayloadSha256[0]) ||
      (DM_TRUE != pstReq->bHasSig))
  {
    return BF_CLUSTER_E_REMOTE_EXEC_DENIED;
  }
  if (DM_OK != bf__cluster_hex_decode(stOriginAllow.acEd25519PubHex, au8Pub, sizeof(au8Pub)))
  {
    return BF_CLUSTER_E_REMOTE_EXEC_DENIED;
  }
  iRc = bf__cluster_build_exec_sign_msg(pstReq, acSignMsg, sizeof(acSignMsg), &uSignMsgLen);
  if (DM_OK != iRc)
  {
    return BF_CLUSTER_E_REMOTE_EXEC_DENIED;
  }
  if (DM_OK !=
      dm_crypto_ed25519_verify(au8Pub, (const uint8 *)acSignMsg, uSignMsgLen, pstReq->au8Sig))
  {
    return BF_CLUSTER_E_REMOTE_EXEC_DENIED;
  }
  if (DM_TRUE == bf__cluster_nonce_seen(pstReq->acOriginDeviceID, pstReq->acNonce))
  {
    return BF_CLUSTER_E_REMOTE_EXEC_DENIED;
  }
  bf__cluster_nonce_record(pstReq->acOriginDeviceID, pstReq->acNonce);
  return DM_OK;
}

static void bf__cluster_record_tool_exec_audit(dm_in const bf_tool_exec_req_st *pstReq,
                                               dm_in const char *pcStatus, dm_in int iErrCode,
                                               dm_in const char *pcTodoID)
{
  bf_exec_audit_item_st stAud;

  if (NULL == pstReq)
  {
    return;
  }
  memset(&stAud, 0, sizeof(stAud));
  stAud.i64BotID = pstReq->i64BotID;
  stAud.i64ProjID = pstReq->i64ProjID;
  bf_str_copy(stAud.acCallerDeviceID, sizeof(stAud.acCallerDeviceID), pstReq->acOriginDeviceID);
  bf_str_copy(stAud.acTargetDeviceID, sizeof(stAud.acTargetDeviceID), pstReq->acTargetDeviceID);
  bf_str_copy(stAud.acOp, sizeof(stAud.acOp), pstReq->acOp);
  bf_str_copy(stAud.acCmdSummary, sizeof(stAud.acCmdSummary), pstReq->acTargetPath);
  bf_str_copy(stAud.acStatus, sizeof(stAud.acStatus), pcStatus);
  stAud.i32ErrorCode = iErrCode;
  if (NULL != pcTodoID)
  {
    bf_str_copy(stAud.acTodoID, sizeof(stAud.acTodoID), pcTodoID);
  }
  (void)bf_cluster_exec_audit_record(&stAud);
}

int bf_cluster_dev_tool_exec(dm_in const bf_tool_exec_req_st *pstReq,
                             dm_out bf_tool_exec_resp_st *pstResp)
{
  uint32 u32ReqScope = 0u;
  int iRc = DM_OK;

  if ((DM_TRUE != g_stCluster.bInited) || (NULL == pstReq) || (NULL == pstResp))
  {
    return DM_INVALID;
  }
  memset(pstResp, 0, sizeof(*pstResp));

  u32ReqScope = bf__cluster_op_required_scope(pstReq->acOp);
  if ((pstReq->i64BotID <= 0) || (0u == u32ReqScope) || ('\0' == pstReq->acTargetDeviceID[0]) ||
      ('\0' == pstReq->acOriginDeviceID[0]))
  {
    return DM_INVALID;
  }

  iRc = bf__cluster_verify_exec_gates(pstReq, u32ReqScope);
  if (DM_OK != iRc)
  {
    bf__cluster_record_tool_exec_audit(pstReq, "denied", iRc, "");
    return iRc;
  }

  /* 第 3 关：工作区路径边界校验（严格 fail-closed） */
  if ((BF_MANAGED_SCOPE_DESKTOP_BROWSER != u32ReqScope) || ('\0' != pstReq->acTargetPath[0]))
  {
    if ((DM_TRUE == bf__cluster_path_has_escape(pstReq->acTargetPath)) ||
        (NULL == g_stCluster.stOpt.pfCheckWorkspacePath))
    {
      bf__cluster_record_tool_exec_audit(pstReq, "denied", BF_TOOL_E_PATH_ESCAPE, "");
      return BF_TOOL_E_PATH_ESCAPE;
    }
    iRc = g_stCluster.stOpt.pfCheckWorkspacePath(pstReq->i64ProjID, pstReq->acProjUID,
                                                 pstReq->i64BotID, pstReq->acTargetDeviceID,
                                                 pstReq->acTargetPath, g_stCluster.stOpt.pvUser);
    if (DM_OK != iRc)
    {
      bf__cluster_record_tool_exec_audit(pstReq, "denied", BF_TOOL_E_PATH_ESCAPE, "");
      return BF_TOOL_E_PATH_ESCAPE;
    }
  }

  /* 第 4 关：远控开关 + 2000ms 人工礼让 + M4 审批 */
  if (BF_MANAGED_SCOPE_DESKTOP_BROWSER == u32ReqScope)
  {
    if (DM_TRUE != g_stCluster.stStatus.bAllowDesktopTakeover)
    {
      bf__cluster_record_tool_exec_audit(pstReq, "denied", DM_PERM, "");
      return DM_PERM;
    }
    if ((NULL != g_stCluster.stOpt.pfIsLocalUserActive) &&
        (DM_TRUE == g_stCluster.stOpt.pfIsLocalUserActive(g_stCluster.stOpt.pvUser)))
    {
      bf__cluster_record_tool_exec_audit(pstReq, "denied", BF_TOOL_E_TAKEOVER_ACTIVE, "");
      return BF_TOOL_E_TAKEOVER_ACTIVE;
    }
  }

  if ((BF_MANAGED_SCOPE_WRITE_CMD == u32ReqScope) ||
      (BF_MANAGED_SCOPE_DESKTOP_BROWSER == u32ReqScope))
  {
    char acScopeCmd[1088];
    int iCmdN =
        snprintf(acScopeCmd, sizeof(acScopeCmd), "%s %s", pstReq->acOp, pstReq->acTargetPath);
    if ((iCmdN < 0) || ((size_t)iCmdN >= sizeof(acScopeCmd)))
    {
      return DM_OVERFLOW;
    }
    if (DM_TRUE != gate_grant_match(pstReq->i64ProjID, pstReq->i64BotID, acScopeCmd))
    {
      bf_sec_todo_req_st stTodo;
      memset(&stTodo, 0, sizeof(stTodo));
      stTodo.eKind = (BF_MANAGED_SCOPE_DESKTOP_BROWSER == u32ReqScope) ? BF_SEC_TODO_TAKEOVER
                                                                       : BF_SEC_TODO_MCP_TOOL;
      stTodo.i64ProjID = pstReq->i64ProjID;
      stTodo.i64BotID = pstReq->i64BotID;
      stTodo.pcTitle = pstReq->acOp;
      stTodo.pcScopePattern = acScopeCmd;
      stTodo.pcOriginDeviceID = pstReq->acOriginDeviceID;

      iRc = gate_todo_open(&stTodo, pstResp->acTodoID, sizeof(pstResp->acTodoID));
      if (DM_OK != iRc)
      {
        bf__cluster_record_tool_exec_audit(pstReq, "error", iRc, "");
        return iRc;
      }
      pstResp->bAllowed = DM_FALSE;
      pstResp->bPendingApproval = DM_TRUE;
      bf__cluster_record_tool_exec_audit(pstReq, "pending_approval", DM_BUSY, pstResp->acTodoID);
      return DM_BUSY;
    }
  }

  pstResp->bAllowed = DM_TRUE;
  pstResp->bPendingApproval = DM_FALSE;
  bf__cluster_record_tool_exec_audit(pstReq, "allowed", DM_OK, "");
  return DM_OK;
}
