/**
 ******************************************************************************
 * @file    bf_biz_chat.c
 * @brief   B2 对话编排核心入口：14 张独占表幂等迁移、公共工具、Role/Group/Bot CRUD、
 *          BF-268 掩码写绑定防回退与 exec_device_id/bind_epoch 原子切机。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat"

#include "bf_biz_chat_priv.h"
#include "bf_biz_chat_global_rules.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "svc/usage/bf_catalog_gen.h"
#include "svc/push/bf_svc_push.h"

#include <dm.h>
#include <dm/utf8.h>
#include <dm/uuid.h>
#include "common/bf_dfx_log.h"

#include <stdio.h>
#include <string.h>

bf_chat_mgr_st g_stBfChatMgr;

/* ======================== 14 张独占表幂等迁移 DDL（拆入独立头文件） ======================== */

#include "bf_biz_chat_ddl_inc.h"

/* ======================== 通用工具与内存辅助 ======================== */

void bf_chat__copy_str(dm_out char *pcDst, dm_in size_t uCap, dm_in const char *pcSrc)
{
  size_t uLen = 0u;

  if ((NULL == pcDst) || (0u == uCap))
  {
    return;
  }
  if (NULL == pcSrc)
  {
    pcDst[0] = '\0';
    return;
  }
  uLen = strlen(pcSrc);
  if (uLen >= uCap)
  {
    uLen = bf_chat__utf8_safe_len(pcSrc, uLen, uCap - 1u);
  }
  if (uLen > 0u)
  {
    memmove(pcDst, pcSrc, uLen);
  }
  pcDst[uLen] = '\0';
}

char *bf_chat__strdup(dm_in const char *pcSrc)
{
  size_t uLen = 0u;
  char *pcOut = NULL;
  if (NULL == pcSrc)
  {
    pcSrc = "";
  }
  uLen = strlen(pcSrc);
  pcOut = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcOut)
  {
    return NULL;
  }
  memcpy(pcOut, pcSrc, uLen + 1u);
  return pcOut;
}

void bf_chat__gen_uuid(dm_out char *pcOut, dm_in size_t uCap)
{
  (void)dm_uuid_v4(pcOut, uCap);
}

bool_t bf_chat__str_blank(dm_in const char *pcStr)
{
  const unsigned char *pu = (const unsigned char *)pcStr;
  if (NULL == pu)
  {
    return DM_TRUE;
  }
  while ('\0' != *pu)
  {
    if ((*pu != ' ') && (*pu != '\t') && (*pu != '\r') && (*pu != '\n'))
    {
      return DM_FALSE;
    }
    pu++;
  }
  return DM_TRUE;
}

const char *bf_chat__qstate_str(dm_in bf_queue_state_en eState)
{
  switch (eState)
  {
  case BF_QSTATE_QUEUED:
    return "QUEUED";
  case BF_QSTATE_DISPATCHED:
    return "DISPATCHED";
  case BF_QSTATE_WITHDRAWN:
    return "WITHDRAWN";
  case BF_QSTATE_SENT:
  default:
    return "SENT";
  }
}

bf_queue_state_en bf_chat__qstate_parse(dm_in const char *pcStr)
{
  if (NULL == pcStr)
  {
    return BF_QSTATE_SENT;
  }
  if (0 == strcmp(pcStr, "QUEUED"))
  {
    return BF_QSTATE_QUEUED;
  }
  if (0 == strcmp(pcStr, "DISPATCHED"))
  {
    return BF_QSTATE_DISPATCHED;
  }
  if (0 == strcmp(pcStr, "WITHDRAWN"))
  {
    return BF_QSTATE_WITHDRAWN;
  }
  return BF_QSTATE_SENT;
}

/* 严格 RFC 3629 UTF-8 码点统计（显式拒绝 \0、过长编码与代理对） */
int bf_chat_utf8_count_runes(dm_in const char *pcStr, dm_in size_t uByteLen,
                             dm_out uint32 *pu32Runes)
{
  size_t uCount = 0u;
  int iRc = DM_OK;

  if (NULL == pu32Runes)
  {
    return DM_INVALID;
  }
  *pu32Runes = 0u;
  if ((NULL == pcStr) && (uByteLen > 0u))
  {
    return DM_INVALID;
  }
  if (0u == uByteLen)
  {
    return DM_OK;
  }
  if (NULL != memchr(pcStr, '\0', uByteLen))
  {
    return DM_INVALID;
  }
  iRc = dm_utf8_count_codepoints(pcStr, uByteLen, &uCount);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (uCount > (size_t)0xFFFFFFFFu)
  {
    return DM_OVERFLOW;
  }
  *pu32Runes = (uint32)uCount;
  return DM_OK;
}

void bf_chat__sb_init(dm_out bf_chat_strbuf_st *pstSb)
{
  (void)bf_jbuf_init(pstSb, 0u, DM_MEM_TAG_SCENARIO);
}

void bf_chat__sb_free(dm_io bf_chat_strbuf_st *pstSb)
{
  bf_jbuf_fini(pstSb);
}

int bf_chat__sb_append(dm_io bf_chat_strbuf_st *pstSb, dm_in const char *pcStr, dm_in size_t uLen)
{
  if (NULL == pstSb)
  {
    return DM_INVALID;
  }
  if ((0u == uLen) || (NULL == pcStr))
  {
    if (NULL == pstSb->pcBuf)
    {
      return bf_jbuf_reserve(pstSb, 0u);
    }
    return DM_OK;
  }
  return bf_jbuf_append_n(pstSb, pcStr, uLen);
}

int bf_chat__sb_append_cstr(dm_io bf_chat_strbuf_st *pstSb, dm_in const char *pcStr)
{
  if (NULL == pcStr)
  {
    return bf_chat__sb_append(pstSb, "", 0u);
  }
  return bf_chat__sb_append(pstSb, pcStr, strlen(pcStr));
}

int bf_chat__sb_append_json_escaped(dm_io bf_chat_strbuf_st *pstSb, dm_in const char *pcStr)
{
  return bf_jbuf_append_json_escaped(pstSb, pcStr);
}

void bf_chat_msg_free_fields(dm_io bf_chat_msg_st *pstMsg)
{
  if (NULL == pstMsg)
  {
    return;
  }
  if (NULL != pstMsg->pcBodyText)
  {
    dm_free_tag(pstMsg->pcBodyText);
    pstMsg->pcBodyText = NULL;
  }
  if (NULL != pstMsg->pcCardJson)
  {
    dm_free_tag(pstMsg->pcCardJson);
    pstMsg->pcCardJson = NULL;
  }
  if (NULL != pstMsg->pcAttachmentsJson)
  {
    dm_free_tag(pstMsg->pcAttachmentsJson);
    pstMsg->pcAttachmentsJson = NULL;
  }
  if (NULL != pstMsg->pcThinkingText)
  {
    dm_free_tag(pstMsg->pcThinkingText);
    pstMsg->pcThinkingText = NULL;
  }
  if (NULL != pstMsg->pcBlocksJson)
  {
    dm_free_tag(pstMsg->pcBlocksJson);
    pstMsg->pcBlocksJson = NULL;
  }
}

void bf_chat_withdraw_out_free(dm_io bf_chat_withdraw_out_st *pstOut)
{
  if (NULL == pstOut)
  {
    return;
  }
  if (NULL != pstOut->pcBodyText)
  {
    dm_free_tag(pstOut->pcBodyText);
    pstOut->pcBodyText = NULL;
  }
  if (NULL != pstOut->pcAttachmentsJson)
  {
    dm_free_tag(pstOut->pcAttachmentsJson);
    pstOut->pcAttachmentsJson = NULL;
  }
}

void bf_chat_dispatch_out_free(dm_io bf_chat_dispatch_out_st *pstOut)
{
  if (NULL == pstOut)
  {
    return;
  }
  if (NULL != pstOut->pcFedMsgIdsJson)
  {
    dm_free_tag(pstOut->pcFedMsgIdsJson);
    pstOut->pcFedMsgIdsJson = NULL;
  }
  if (NULL != pstOut->pcMergedPrompt)
  {
    dm_free_tag(pstOut->pcMergedPrompt);
    pstOut->pcMergedPrompt = NULL;
  }
  if (NULL != pstOut->pcDedupAttachJson)
  {
    dm_free_tag(pstOut->pcDedupAttachJson);
    pstOut->pcDedupAttachJson = NULL;
  }
}

void bf_chat_mem_free(dm_io bf_chat_mem_st *pstMem)
{
  if ((NULL != pstMem) && (NULL != pstMem->pcContent))
  {
    dm_free_tag(pstMem->pcContent);
    pstMem->pcContent = NULL;
  }
}

/* ======================== 目录与配置校验（BF-268） ======================== */

static bool_t bf_chat__effort_valid(dm_in const char *pcEffort)
{
  if ((NULL == pcEffort) || ('\0' == pcEffort[0]))
  {
    return DM_TRUE;
  }
  return (0 == strcmp(pcEffort, "default")) || (0 == strcmp(pcEffort, "minimal")) ||
         (0 == strcmp(pcEffort, "low")) || (0 == strcmp(pcEffort, "medium")) ||
         (0 == strcmp(pcEffort, "high")) || (0 == strcmp(pcEffort, "xhigh")) ||
         (0 == strcmp(pcEffort, "max"));
}

static bool_t bf_chat__service_tier_valid(dm_in const char *pcVendor, dm_in const char *pcTier)
{
  if ((NULL == pcTier) || ('\0' == pcTier[0]))
  {
    return DM_TRUE;
  }
  if ((NULL == pcVendor) || (0 != strcmp(pcVendor, "codex")))
  {
    return DM_FALSE;
  }
  return (0 == strcmp(pcTier, "default")) || (0 == strcmp(pcTier, "fast")) ||
         (0 == strcmp(pcTier, "flex"));
}

int bf_chat__validate_vendor_cfg(dm_in const char *pcVendor, dm_in const char *pcEffortOpt,
                                 dm_in const char *pcPermModeOpt,
                                 dm_in const char *pcServiceTierOpt, dm_out bool_t *pbSkipPerms)
{
  const bf_cat_vendor_st *pstVen = NULL;
  const bf_cat_perm_mode_st *pstMode = NULL;
  const char *pcMode = NULL;

  if (NULL != pbSkipPerms)
  {
    *pbSkipPerms = DM_FALSE;
  }
  pstVen = bf_cat_vendor_by_id(pcVendor);
  if (NULL == pstVen)
  {
    return DM_INVALID;
  }
  if (!bf_chat__effort_valid(pcEffortOpt))
  {
    return DM_INVALID;
  }
  if (!bf_chat__service_tier_valid(pcVendor, pcServiceTierOpt))
  {
    return DM_INVALID;
  }
  pcMode = ((NULL != pcPermModeOpt) && ('\0' != pcPermModeOpt[0])) ? pcPermModeOpt
                                                                   : pstVen->pcDefaultPermMode;
  pstMode = bf_cat_perm_mode_find(pcVendor, pcMode);
  if (NULL == pstMode)
  {
    return DM_INVALID;
  }
  if (NULL != pbSkipPerms)
  {
    *pbSkipPerms = pstMode->bSkipPerms;
  }
  return DM_OK;
}

/* ======================== 钩子与缓存封装 ======================== */

bool_t bf_chat__is_device_online(dm_in const char *pcDeviceID)
{
  if ((NULL == pcDeviceID) || ('\0' == pcDeviceID[0]))
  {
    return DM_TRUE;
  }
  if (NULL != g_stBfChatMgr.stHooks.pfIsDeviceOnline)
  {
    return g_stBfChatMgr.stHooks.pfIsDeviceOnline(pcDeviceID, g_stBfChatMgr.stHooks.pvUser);
  }
  return DM_TRUE;
}

bool_t bf_chat__is_bot_paused(dm_in int64 i64BotID)
{
  char acReason[128];
  if (NULL != g_stBfChatMgr.stHooks.pfIsBotPaused)
  {
    acReason[0] = '\0';
    return g_stBfChatMgr.stHooks.pfIsBotPaused(i64BotID, acReason, sizeof(acReason),
                                               g_stBfChatMgr.stHooks.pvUser);
  }
  return DM_FALSE;
}

bool_t bf_chat__is_manager_bot(dm_in int64 i64ProjID, dm_in int64 i64BotID)
{
  if (NULL != g_stBfChatMgr.stHooks.pfIsManagerBot)
  {
    return g_stBfChatMgr.stHooks.pfIsManagerBot(i64ProjID, i64BotID, g_stBfChatMgr.stHooks.pvUser);
  }
  return DM_FALSE;
}

void bf_chat__emit_push(dm_in uint16 u16TopicID, dm_in const char *pcKey, dm_in const char *pcJson)
{
  uint32 u32Len = (NULL != pcJson) ? (uint32)strlen(pcJson) : 0u;
  if (NULL != g_stBfChatMgr.stHooks.pfPushEmit)
  {
    (void)g_stBfChatMgr.stHooks.pfPushEmit(u16TopicID, pcKey, pcJson, u32Len,
                                           g_stBfChatMgr.stHooks.pvUser);
    return;
  }
  (void)push_emit(u16TopicID, pcKey, pcJson, u32Len);
}

void bf_chat__notify_sync_change(dm_in const char *pcEntityType, dm_in const char *pcUid,
                                 dm_in const char *pcJsonOpt)
{
  if (NULL != g_stBfChatMgr.stHooks.pfSyncChange)
    (void)g_stBfChatMgr.stHooks.pfSyncChange(pcEntityType, pcUid, pcJsonOpt,
                                             g_stBfChatMgr.stHooks.pvUser);
  else
    bf_chat__sync_fallback_notify(pcEntityType, pcUid, pcJsonOpt, DM_FALSE);
}

void bf_chat__notify_sync_delete(dm_in const char *pcEntityType, dm_in const char *pcUid)
{
  if (NULL != g_stBfChatMgr.stHooks.pfSyncDelete)
    (void)g_stBfChatMgr.stHooks.pfSyncDelete(pcEntityType, pcUid, g_stBfChatMgr.stHooks.pvUser);
  else
    bf_chat__sync_fallback_notify(pcEntityType, pcUid, NULL, DM_TRUE);
}

void bf_chat__cache_upsert(dm_in int64 i64BotID, dm_in const char *pcBotUid, dm_in int64 i64ProjID,
                           dm_in const char *pcExecDev, dm_in int64 i64BindEpoch,
                           dm_in const char *pcVendor)
{
  uint32 u32I = 0u;
  int iFree = -1;
  if ((i64BotID > 0) && (NULL != pcBotUid) && ('\0' != pcBotUid[0]))
  {
    bf_chat__bot_uid_cache_upsert(i64BotID, pcBotUid);
  }
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    if (g_stBfChatMgr.astExecCache[u32I].bUsed &&
        (g_stBfChatMgr.astExecCache[u32I].i64BotID == i64BotID))
    {
      bf_chat_bot_exec_cache_st *pstC = &g_stBfChatMgr.astExecCache[u32I];
      if ((NULL != pcBotUid) && ('\0' != pcBotUid[0]))
      {
        bf_chat__copy_str(pstC->acBotUID, sizeof(pstC->acBotUID), pcBotUid);
      }
      if (i64ProjID > 0)
      {
        pstC->i64ProjID = i64ProjID;
      }
      if (NULL != pcExecDev)
      {
        bf_chat__copy_str(pstC->acExecDeviceID, sizeof(pstC->acExecDeviceID), pcExecDev);
      }
      if (i64BindEpoch > 0)
      {
        pstC->i64BindEpoch = i64BindEpoch;
      }
      if ((NULL != pcVendor) && ('\0' != pcVendor[0]))
      {
        bf_chat__copy_str(pstC->acVendor, sizeof(pstC->acVendor), pcVendor);
      }
      return;
    }
    if ((!g_stBfChatMgr.astExecCache[u32I].bUsed) && (iFree < 0))
    {
      iFree = (int)u32I;
    }
  }
  if (iFree >= 0)
  {
    bf_chat_bot_exec_cache_st *pstC = &g_stBfChatMgr.astExecCache[iFree];
    memset(pstC, 0, sizeof(*pstC));
    pstC->bUsed = DM_TRUE;
    pstC->i64BotID = i64BotID;
    if ((NULL != pcBotUid) && ('\0' != pcBotUid[0]))
    {
      bf_chat__copy_str(pstC->acBotUID, sizeof(pstC->acBotUID), pcBotUid);
    }
    pstC->i64ProjID = i64ProjID;
    bf_chat__copy_str(pstC->acExecDeviceID, sizeof(pstC->acExecDeviceID),
                      (NULL != pcExecDev) ? pcExecDev : g_stBfChatMgr.acLocalDeviceID);
    pstC->i64BindEpoch = (i64BindEpoch > 0) ? i64BindEpoch : 1;
    bf_chat__copy_str(pstC->acVendor, sizeof(pstC->acVendor),
                      (NULL != pcVendor) ? pcVendor : "agy");
    bf_chat__copy_str(pstC->acOrgRole, sizeof(pstC->acOrgRole), BF_CHAT_ORG_ROLE_WORKER);
  }
}

void bf_chat__cache_set_org_role(dm_in int64 i64BotID, dm_in const char *pcOrgRole)
{
  uint32 u32I = 0u;
  const char *pcNorm = bf_chat__normalize_org_role(pcOrgRole);

  if (i64BotID <= 0)
  {
    return;
  }
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    if (g_stBfChatMgr.astExecCache[u32I].bUsed &&
        (g_stBfChatMgr.astExecCache[u32I].i64BotID == i64BotID))
    {
      bf_chat__copy_str(g_stBfChatMgr.astExecCache[u32I].acOrgRole,
                        sizeof(g_stBfChatMgr.astExecCache[u32I].acOrgRole), pcNorm);
      return;
    }
  }
}

void bf_chat__cache_set_vault_fill_mask(dm_in int64 i64BotID, dm_in uint32 u32Mask)
{
  uint32 u32I = 0u;

  if (i64BotID <= 0)
  {
    return;
  }
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    if (g_stBfChatMgr.astExecCache[u32I].bUsed &&
        (g_stBfChatMgr.astExecCache[u32I].i64BotID == i64BotID))
    {
      g_stBfChatMgr.astExecCache[u32I].u32VaultFillMask = u32Mask & BF_VAULT_FILL_ALL;
      return;
    }
  }
}

uint32 bf_chat_bot_get_vault_mask_cached(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;

  if ((DM_FALSE == g_stBfChatMgr.bInited) || (i64BotID <= 0))
  {
    return BF_VAULT_FILL_NONE;
  }
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    const bf_chat_bot_exec_cache_st *pstC = &g_stBfChatMgr.astExecCache[u32I];
    if (pstC->bUsed && (pstC->i64BotID == i64BotID))
    {
      return pstC->u32VaultFillMask & BF_VAULT_FILL_ALL;
    }
  }
  return BF_VAULT_FILL_NONE;
}

void bf_chat__cache_set_active_turn(dm_in int64 i64BotID, dm_in int64 i64TurnID,
                                    dm_in int64 i64ConvID)
{
  uint32 u32I = 0u;
  if (i64TurnID <= 0)
  {
    bf_chat_mailbox_mark_idle(i64BotID, 0);
  }
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    if (g_stBfChatMgr.astExecCache[u32I].bUsed &&
        (g_stBfChatMgr.astExecCache[u32I].i64BotID == i64BotID))
    {
      g_stBfChatMgr.astExecCache[u32I].i64ActiveTurnID = i64TurnID;
      g_stBfChatMgr.astExecCache[u32I].i64ActiveConvID = i64ConvID;
      return;
    }
  }
}

bool_t bf_chat__cache_bot_has_active_turn(dm_in int64 i64BotID, dm_out int64 *pi64ConvIDOut)
{
  uint32 u32I = 0u;
  if (NULL != pi64ConvIDOut)
  {
    *pi64ConvIDOut = 0;
  }
  for (u32I = 0u; (i64BotID > 0) && (u32I < BF_CHAT_BOT_CACHE_MAX); u32I++)
  {
    const bf_chat_bot_exec_cache_st *pstC = &g_stBfChatMgr.astExecCache[u32I];
    if (pstC->bUsed && (pstC->i64BotID == i64BotID) && (pstC->i64ActiveTurnID > 0))
    {
      if (NULL != pi64ConvIDOut)
      {
        *pi64ConvIDOut = pstC->i64ActiveConvID;
      }
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

void bf_chat__cache_remove(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    if (g_stBfChatMgr.astExecCache[u32I].bUsed &&
        (g_stBfChatMgr.astExecCache[u32I].i64BotID == i64BotID))
    {
      memset(&g_stBfChatMgr.astExecCache[u32I], 0, sizeof(g_stBfChatMgr.astExecCache[u32I]));
      return;
    }
  }
}

static uint32 bf_chat__clamp_queue_limit(dm_in uint32 u32Limit)
{
  if (0u == u32Limit)
  {
    return BF_CHAT_DEFAULT_QUEUE_MAX;
  }
  if (u32Limit > BF_CHAT_QUEUE_LIMIT_HARD_MAX)
  {
    return BF_CHAT_QUEUE_LIMIT_HARD_MAX;
  }
  return u32Limit;
}

void bf_chat__snap_capture(dm_out bf_chat_rt_snap_st *pstSnap, dm_in int64 i64ExtraBotID)
{
  uint32 u32I = 0u;
  uint32 u32J = 0u;

  if (NULL == pstSnap)
  {
    return;
  }
  memset(pstSnap, 0, sizeof(*pstSnap));
  bf_chat__copy_str(pstSnap->acLocalDeviceID, sizeof(pstSnap->acLocalDeviceID),
                    g_stBfChatMgr.acLocalDeviceID);
  pstSnap->bLocalDevOnline = bf_chat__is_device_online(pstSnap->acLocalDeviceID);
  pstSnap->u32QueueMaxPerConv = bf_chat__clamp_queue_limit(g_stBfChatMgr.u32QueueMaxPerConv);
  if (NULL != g_stBfChatMgr.stHooks.pfListLiveTurns)
  {
    uint32 u32Cap = (uint32)ARRAY_SIZE(pstSnap->ai64LiveTurnIDs);
    uint32 u32Cnt = g_stBfChatMgr.stHooks.pfListLiveTurns(pstSnap->ai64LiveTurnIDs, u32Cap,
                                                          g_stBfChatMgr.stHooks.pvUser);
    pstSnap->bHasLiveTurnSnap = DM_TRUE;
    pstSnap->u32LiveTurnCount = (u32Cnt <= u32Cap) ? u32Cnt : u32Cap;
  }
  if (NULL != g_stBfChatMgr.stHooks.pfListRemoteLiveTurns)
  {
    uint32 u32Cap = (uint32)ARRAY_SIZE(pstSnap->ai64RemoteLiveTurnIDs);
    uint32 u32Cnt = g_stBfChatMgr.stHooks.pfListRemoteLiveTurns(
        pstSnap->ai64RemoteLiveTurnIDs, u32Cap, g_stBfChatMgr.stHooks.pvUser);
    pstSnap->bHasRemoteLiveSnap = DM_TRUE;
    pstSnap->bRemoteLiveSnapTruncated = (u32Cnt > u32Cap) ? DM_TRUE : DM_FALSE;
    pstSnap->u32RemoteLiveTurnCount = (u32Cnt <= u32Cap) ? u32Cnt : u32Cap;
  }
  /* BF-725 Priority 1: extra target + mailbox + M2(512) + retiring(256) + handoff(64) + devs(64) */
  bf_chat_mailbox_fill_snap(pstSnap, i64ExtraBotID);
  for (u32I = 0u; (u32I < BF_CHAT_BOT_CACHE_MAX) && (pstSnap->u32BotCount < BF_CHAT_BOT_CACHE_MAX);
       u32I++)
  {
    const bf_chat_bot_exec_cache_st *pstC = &g_stBfChatMgr.astExecCache[u32I];
    bool_t bDup = DM_FALSE;
    if (!pstC->bUsed)
      continue;
    for (u32J = 0u; u32J < pstSnap->u32BotCount; u32J++)
    {
      if (pstSnap->astBots[u32J].i64BotID == pstC->i64BotID)
      {
        bDup = DM_TRUE;
        break;
      }
    }
    if (DM_FALSE == bDup)
    {
      bf_chat_bot_snap_ent_st *pstE = &pstSnap->astBots[pstSnap->u32BotCount++];
      pstE->i64BotID = pstC->i64BotID;
      pstE->i64ProjID = pstC->i64ProjID;
      pstE->bPaused = bf_chat__is_bot_paused(pstC->i64BotID);
      pstE->bIsManager = bf_chat__is_manager_bot(pstC->i64ProjID, pstC->i64BotID);
      pstE->bMailboxBusy = bf_chat_mailbox_is_bot_busy(pstC->i64BotID, &pstE->i64MailboxTurnID,
                                                       &pstE->i64MailboxConvID);
      pstE->i64MailboxPreemptConvID = bf_chat_mailbox_preempt_conv(pstC->i64BotID);
      pstE->bBotRetiring = bf_chat__is_bot_retiring_or_handoff(pstC->i64BotID);
    }
  }
}

bool_t bf_chat__snap_bot_paused(dm_in const bf_chat_rt_snap_st *pstSnap, dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  if ((NULL == pstSnap) || (i64BotID <= 0))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < pstSnap->u32BotCount; u32I++)
  {
    if (pstSnap->astBots[u32I].i64BotID == i64BotID)
    {
      return pstSnap->astBots[u32I].bPaused;
    }
  }
  return DM_FALSE;
}

bool_t bf_chat__snap_dev_online_ex(dm_in const bf_chat_rt_snap_st *pstSnap,
                                   dm_in const char *pcDeviceID, dm_out bool_t *pbFoundOut)
{
  bool_t bFound = DM_FALSE;
  bool_t bOnline = DM_TRUE;
  uint32 u32I = 0u;

  if ((NULL == pstSnap) || (NULL == pcDeviceID) || ('\0' == pcDeviceID[0]))
  {
    bFound = DM_TRUE;
  }
  else if ((0 == strcmp(pcDeviceID, "local")) ||
           (0 == strcmp(pstSnap->acLocalDeviceID, pcDeviceID)))
  {
    bFound = DM_TRUE;
    bOnline = pstSnap->bLocalDevOnline;
  }
  else
  {
    for (u32I = 0u; (!bFound) && (u32I < pstSnap->u32DevCount); u32I++)
    {
      if (0 == strcmp(pstSnap->astDevs[u32I].acDeviceID, pcDeviceID))
      {
        bFound = DM_TRUE;
        bOnline = pstSnap->astDevs[u32I].bOnline;
      }
    }
  }
  if (NULL != pbFoundOut)
    *pbFoundOut = bFound;
  return bOnline;
}

bool_t bf_chat__snap_dev_online(dm_in const bf_chat_rt_snap_st *pstSnap,
                                dm_in const char *pcDeviceID)
{
  bool_t bFound = DM_FALSE;
  bool_t bOnline = bf_chat__snap_dev_online_ex(pstSnap, pcDeviceID, &bFound);
  if ((DM_FALSE == bFound) && (NULL != pstSnap) && (DM_TRUE == pstSnap->bDevSnapTruncated))
    return DM_FALSE;
  return bOnline;
}

bool_t bf_chat__snap_is_manager(dm_in const bf_chat_rt_snap_st *pstSnap, dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  if ((NULL == pstSnap) || (i64BotID <= 0))
    return DM_FALSE;
  for (u32I = 0u; u32I < pstSnap->u32BotCount; u32I++)
  {
    if (pstSnap->astBots[u32I].i64BotID == i64BotID)
      return pstSnap->astBots[u32I].bIsManager;
  }
  return DM_FALSE;
}

/* ======================== 生命周期与迁移 ======================== */

static int bf_chat__migrate_msg_timeline_idx_v14_init(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstS = NULL;
  bool_t bHasTbl = DM_FALSE;
  int iRc = dm_db_prep(
      pstDb, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='chat_msg' LIMIT 1;", &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
    bHasTbl = DM_TRUE;
  dm_db_finalize(pstS);
  if (DM_FALSE == bHasTbl)
    return DM_OK;
  return dm_db_exec(pstDb, "CREATE INDEX IF NOT EXISTS idx_chat_msg_conv_ts_id "
                           "ON chat_msg (conv_id, created_ms DESC, id DESC);");
}

static int bf_chat__migrate_role_mcp_v15_init(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstS = NULL;
  bool_t bHasTbl = DM_FALSE;
  bool_t bHasCol = DM_FALSE;
  int iRc = dm_db_prep(
      pstDb, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='chat_role' LIMIT 1;", &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
    bHasTbl = DM_TRUE;
  dm_db_finalize(pstS);
  pstS = NULL;
  if (DM_FALSE == bHasTbl)
    return DM_OK;
  iRc = dm_db_prep(pstDb, "PRAGMA table_info(chat_role);", &pstS);
  if (DM_OK != iRc)
    return iRc;
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcCol = dm_db_col_text(pstS, 1);
    if ((NULL != pcCol) && (0 == strcmp(pcCol, "mcp_bindings_json")))
      bHasCol = DM_TRUE;
  }
  dm_db_finalize(pstS);
  if (DM_TRUE == bHasCol)
    return DM_OK;
  return dm_db_exec(
      pstDb, "ALTER TABLE chat_role ADD COLUMN mcp_bindings_json TEXT NOT NULL DEFAULT '[]';");
}

static void bf_chat__load_cache_init(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstStmt = NULL;
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT b.id, b.bot_uid, b.proj_id, b.exec_device_id, b.bind_epoch, "
                          "COALESCE(d.vendor, 'agy'), COALESCE(b.org_role, 'worker'), "
                          "COALESCE(b.vault_fill_mask, 0) "
                          "FROM chat_bot b "
                          "LEFT JOIN chat_bot_device_binding d "
                          "  ON d.bot_id = b.id AND d.device_id = b.exec_device_id "
                          "WHERE NOT (b.ephemeral = 1 AND b.retired_ms > 0);",
                          &pstStmt))
    return;
  while (DM_DB_ROW == dm_db_step(pstStmt))
  {
    int64 i64ID = dm_db_col_int64(pstStmt, 0);
    bf_chat__cache_upsert(i64ID, dm_db_col_text(pstStmt, 1), dm_db_col_int64(pstStmt, 2),
                          dm_db_col_text(pstStmt, 3), dm_db_col_int64(pstStmt, 4),
                          dm_db_col_text(pstStmt, 5));
    bf_chat__cache_set_org_role(i64ID, dm_db_col_text(pstStmt, 6));
    bf_chat__cache_set_vault_fill_mask(i64ID, (uint32)dm_db_col_int(pstStmt, 7));
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT id, conv_uid FROM chat_conv WHERE conv_uid != '' "
                          "ORDER BY dissolved ASC, last_msg_ms DESC, id DESC LIMIT 4096;",
                          &pstStmt))
  {
    while (DM_DB_ROW == dm_db_step(pstStmt))
      bf_chat__conv_cache_upsert(dm_db_col_int64(pstStmt, 0), dm_db_col_text(pstStmt, 1));
    dm_db_finalize(pstStmt);
  }
}

int bf_biz_chat_init(dm_in const bf_biz_chat_hooks_st *pstHooks)
{
  dm_db_st *pstDb = NULL;
  bf_chat_avatar_backfill_uid_st *pastBackfillUids = NULL;
  uint32 u32BackfillCnt = 0u;
  int iRc = DM_OK;

  memset(&g_stBfChatMgr, 0, sizeof(g_stBfChatMgr));
  if (DM_OK == dm_mutex_init(&g_stBfChatMgr.stConvCacheMu))
    g_stBfChatMgr.bConvCacheMuInited = DM_TRUE;
  bf_chat__copy_str(g_stBfChatMgr.acLocalDeviceID, sizeof(g_stBfChatMgr.acLocalDeviceID), "local");
  g_stBfChatMgr.u32QueueMaxPerConv = BF_CHAT_DEFAULT_QUEUE_MAX;
  g_stBfChatMgr.stCompactCfg.u32PreCompactPct = BF_CHAT_PRECOMPACT_DEFAULT_PCT;

  if (NULL != pstHooks)
  {
    g_stBfChatMgr.stHooks = *pstHooks;
    if ((NULL != pstHooks->pcLocalDeviceID) && ('\0' != pstHooks->pcLocalDeviceID[0]))
      bf_chat__copy_str(g_stBfChatMgr.acLocalDeviceID, sizeof(g_stBfChatMgr.acLocalDeviceID),
                        pstHooks->pcLocalDeviceID);
    if (pstHooks->u32QueueMaxPerConv > 0u)
      g_stBfChatMgr.u32QueueMaxPerConv = bf_chat__clamp_queue_limit(pstHooks->u32QueueMaxPerConv);
  }

  pstDb = dm_db_init_handle();
  if (NULL != pstDb)
  {
    iRc = dm_db_migrate(pstDb, "biz_chat", g_apcChatMigSqls, (uint32)ARRAY_SIZE(g_apcChatMigSqls));
    if (DM_OK != iRc)
    {
      BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "CHAT_MIGRATE_FAIL", .i32Rc = iRc}), NULL);
      return iRc;
    }
    iRc = bf_chat__migrate_session_ref_v9_init(pstDb);
    if (DM_OK != iRc)
    {
      BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "CHAT_MIGRATE_V9_FAIL", .i32Rc = iRc}), NULL);
      return iRc;
    }
    iRc = bf_chat__migrate_msg_turn_uid_v11_init(pstDb);
    if (DM_OK != iRc)
    {
      BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "CHAT_MIGRATE_V11_FAIL", .i32Rc = iRc}), NULL);
      return iRc;
    }
    iRc = bf_chat_global_rules_migrate_v12_init(pstDb);
    if (DM_OK != iRc)
    {
      BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "CHAT_MIGRATE_V12_FAIL", .i32Rc = iRc}), NULL);
      return iRc;
    }
    iRc = bf_chat__migrate_vault_fill_v13_init(pstDb);
    if (DM_OK != iRc)
    {
      BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "CHAT_MIGRATE_V13_FAIL", .i32Rc = iRc}), NULL);
      return iRc;
    }
    iRc = bf_chat__migrate_msg_timeline_idx_v14_init(pstDb);
    if (DM_OK != iRc)
    {
      BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "CHAT_MIGRATE_V14_FAIL", .i32Rc = iRc}), NULL);
      return iRc;
    }
    iRc = bf_chat__migrate_role_mcp_v15_init(pstDb);
    if (DM_OK != iRc)
    {
      BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "CHAT_MIGRATE_V15_FAIL", .i32Rc = iRc}), NULL);
      return iRc;
    }
    if (DM_OK != (iRc = bf_chat__repair_inverted_conv_seq_init(pstDb)))
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "CHAT_SEQ_REPAIR_SKIP", .i32Rc = iRc}), NULL);
    if (DM_OK !=
        (iRc = bf_chat__backfill_default_avatar_init(pstDb, &pastBackfillUids, &u32BackfillCnt)))
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "CHAT_AVATAR_BACKFILL_SKIP", .i32Rc = iRc}), NULL);
    bf_chat__recover_zombies_init(pstDb, g_stBfChatMgr.acLocalDeviceID);
    bf_chat__load_cache_init(pstDb);
  }

  bf_chat__collab_init_state();
  bf_chat__sync_bot_init_state();
  bf_chat__sync_register();
  bf_chat_mailbox_reset();
  g_stBfChatMgr.bInited = DM_TRUE;

  if (NULL != pastBackfillUids)
  {
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < u32BackfillCnt; u32I++)
    {
      if ('\0' != pastBackfillUids[u32I].acBotUID[0])
      {
        bf_chat__notify_sync_change("bot", pastBackfillUids[u32I].acBotUID, NULL);
      }
    }
    dm_free_tag(pastBackfillUids);
  }
  return DM_OK;
}

void bf_biz_chat_fini(void)
{
  bf_chat_boot_resume_cancel();
  bf_chat__adv_reset_state();
  bf_chat__handoff_reset_state();
  bf_chat__collab_reset_state();
  bf_chat__sync_bot_reset_state();
  bf_chat_util_reset_state();
  bf_chat_global_rules_fini();
  if (DM_TRUE == g_stBfChatMgr.bConvCacheMuInited)
  {
    dm_mutex_destroy(&g_stBfChatMgr.stConvCacheMu);
    g_stBfChatMgr.bConvCacheMuInited = DM_FALSE;
  }
  bf_chat_mailbox_reset();
  memset(&g_stBfChatMgr, 0, sizeof(g_stBfChatMgr));
}

void bf_biz_chat_set_queue_limit(dm_in uint32 u32MaxPerConv)
{
  g_stBfChatMgr.u32QueueMaxPerConv = bf_chat__clamp_queue_limit(u32MaxPerConv);
}

bool_t bf_chat__hook_is_device_online(dm_in const char *pcDeviceID, dm_io void *pvUser)
{
  bf_cluster_status_st stCl;
  bf_cluster_node_st stNode;

  (void)pvUser;
  if ((NULL == pcDeviceID) || ('\0' == pcDeviceID[0]) || (0 == strcmp(pcDeviceID, "local")) ||
      (('\0' != g_stBfChatMgr.acLocalDeviceID[0]) &&
       (0 == strcmp(pcDeviceID, g_stBfChatMgr.acLocalDeviceID))))
  {
    return DM_TRUE;
  }
  memset(&stCl, 0, sizeof(stCl));
  if (DM_OK != bf_cluster_status_get(&stCl))
  {
    return DM_TRUE;
  }
  if (('\0' != stCl.acLocalDeviceID[0]) && (0 == strcmp(pcDeviceID, stCl.acLocalDeviceID)))
  {
    return DM_TRUE;
  }
  memset(&stNode, 0, sizeof(stNode));
  if (DM_OK == bf_cluster_node_get(pcDeviceID, &stNode))
  {
    return stNode.bOnline;
  }
  return DM_FALSE;
}

/* ======================== 公共 DB 线程助手（函数名均含 _db_） ======================== */

int bf_chat__db_upsert_bind_masked(dm_in dm_db_st *pstDb,
                                   dm_in const bf_bot_bind_patch_st *pstPatch, dm_in int64 i64NowMs)
{
  dm_stmt_st *pstStmt = NULL;
  char acVendor[BF_CHAT_SHORT_CAP] = "agy";
  char acModel[BF_CHAT_MODEL_CAP] = "";
  char acEffort[BF_CHAT_SHORT_CAP] = "medium";
  char acPermMode[BF_CHAT_SHORT_CAP] = "default";
  char acServiceTier[BF_CHAT_SHORT_CAP] = "";
  int iEnabled = 1;
  bool_t bExisted = DM_FALSE;
  bool_t bVendorChanged = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstPatch) || (pstPatch->i64BotID <= 0) ||
      ('\0' == pstPatch->acDeviceID[0]))
  {
    return DM_INVALID;
  }

  iRc = dm_db_prep(pstDb,
                   "SELECT vendor, model, effort, perm_mode, service_tier, enabled "
                   "FROM chat_bot_device_binding WHERE bot_id=?1 AND device_id=?2;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstPatch->i64BotID);
  (void)dm_db_bind_text(pstStmt, 2, pstPatch->acDeviceID, -1);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    bExisted = DM_TRUE;
    bf_chat__copy_str(acVendor, sizeof(acVendor), dm_db_col_text(pstStmt, 0));
    bf_chat__copy_str(acModel, sizeof(acModel), dm_db_col_text(pstStmt, 1));
    bf_chat__copy_str(acEffort, sizeof(acEffort), dm_db_col_text(pstStmt, 2));
    bf_chat__copy_str(acPermMode, sizeof(acPermMode), dm_db_col_text(pstStmt, 3));
    bf_chat__copy_str(acServiceTier, sizeof(acServiceTier), dm_db_col_text(pstStmt, 4));
    iEnabled = dm_db_col_int(pstStmt, 5);
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  /* 仅合并 u32Mask 置位的列，未传入字段严格保持原值（BF-268） */
  if (0u != (pstPatch->u32Mask & BF_BIND_MASK_VENDOR))
  {
    if (0 != strcmp(acVendor, pstPatch->acVendor))
    {
      bVendorChanged = DM_TRUE;
    }
    bf_chat__copy_str(acVendor, sizeof(acVendor), pstPatch->acVendor);
  }
  if (0u != (pstPatch->u32Mask & BF_BIND_MASK_MODEL))
  {
    bf_chat__copy_str(acModel, sizeof(acModel), pstPatch->acModel);
  }
  if (0u != (pstPatch->u32Mask & BF_BIND_MASK_EFFORT))
  {
    bf_chat__copy_str(acEffort, sizeof(acEffort), pstPatch->acEffort);
  }
  if (0u != (pstPatch->u32Mask & BF_BIND_MASK_PERM_MODE))
  {
    bf_chat__copy_str(acPermMode, sizeof(acPermMode), pstPatch->acPermMode);
  }
  else if (bVendorChanged && (NULL == bf_cat_perm_mode_find(acVendor, acPermMode)))
  {
    const bf_cat_vendor_st *pstV = bf_cat_vendor_by_id(acVendor);
    if (NULL != pstV)
    {
      bf_chat__copy_str(acPermMode, sizeof(acPermMode), pstV->pcDefaultPermMode);
    }
  }
  if (0u != (pstPatch->u32Mask & BF_BIND_MASK_SERVICE_TIER))
  {
    bf_chat__copy_str(acServiceTier, sizeof(acServiceTier), pstPatch->acServiceTier);
  }
  else if (bVendorChanged && (0 != strcmp(acVendor, "codex")))
  {
    acServiceTier[0] = '\0';
  }
  if (0u != (pstPatch->u32Mask & BF_BIND_MASK_ENABLED))
  {
    iEnabled = pstPatch->bEnabled ? 1 : 0;
  }

  /* 校验合并后厂商 / 推理强度 / 权限档位 / service_tier 合法性 */
  iRc = bf_chat__validate_vendor_cfg(acVendor, acEffort, acPermMode, acServiceTier, NULL);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  if (bExisted)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_bot_device_binding "
                     "SET vendor=?1, model=?2, effort=?3, perm_mode=?4, "
                     "    service_tier=?5, enabled=?6, updated_ms=?7 "
                     "WHERE bot_id=?8 AND device_id=?9;",
                     &pstStmt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_text(pstStmt, 1, acVendor, -1);
    (void)dm_db_bind_text(pstStmt, 2, acModel, -1);
    (void)dm_db_bind_text(pstStmt, 3, acEffort, -1);
    (void)dm_db_bind_text(pstStmt, 4, acPermMode, -1);
    (void)dm_db_bind_text(pstStmt, 5, acServiceTier, -1);
    (void)dm_db_bind_int(pstStmt, 6, iEnabled);
    (void)dm_db_bind_int64(pstStmt, 7, i64NowMs);
    (void)dm_db_bind_int64(pstStmt, 8, pstPatch->i64BotID);
    (void)dm_db_bind_text(pstStmt, 9, pstPatch->acDeviceID, -1);
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "INSERT INTO chat_bot_device_binding "
                     "(bot_id, device_id, vendor, model, effort, perm_mode, "
                     " service_tier, enabled, extra_json, updated_ms) "
                     "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, '{}', ?9);",
                     &pstStmt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_int64(pstStmt, 1, pstPatch->i64BotID);
    (void)dm_db_bind_text(pstStmt, 2, pstPatch->acDeviceID, -1);
    (void)dm_db_bind_text(pstStmt, 3, acVendor, -1);
    (void)dm_db_bind_text(pstStmt, 4, acModel, -1);
    (void)dm_db_bind_text(pstStmt, 5, acEffort, -1);
    (void)dm_db_bind_text(pstStmt, 6, acPermMode, -1);
    (void)dm_db_bind_text(pstStmt, 7, acServiceTier, -1);
    (void)dm_db_bind_int(pstStmt, 8, iEnabled);
    (void)dm_db_bind_int64(pstStmt, 9, i64NowMs);
  }

  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return (DM_OK == iRc) ? DM_OK : iRc;
}

int bf_chat__db_load_bot(dm_in dm_db_st *pstDb, dm_in int64 i64BotID, dm_out bf_chat_bot_st *pstOut)
{
  dm_stmt_st *pstStmt = NULL;
  const bf_cat_perm_mode_st *pstPm = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstOut) || (i64BotID <= 0))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));

  iRc = dm_db_prep(pstDb,
                   "SELECT b.id, b.bot_uid, b.proj_id, b.role_id, b.group_id, b.name, "
                   "       b.avatar_json, b.pinned, b.hidden, b.sort_order, b.handoff_summary, "
                   "       b.exec_device_id, b.bind_epoch, b.created_ms, b.updated_ms, "
                   "       COALESCE(d.vendor, 'agy'), COALESCE(d.model, ''), "
                   "       COALESCE(d.effort, 'medium'), COALESCE(d.perm_mode, 'default'), "
                   "       COALESCE(d.service_tier, ''), "
                   "       COALESCE((SELECT c.id FROM chat_conv c JOIN chat_conv_member m "
                   "                 ON m.conv_id = c.id WHERE m.bot_id = b.id "
                   "                 AND c.kind = 'dm_human' AND c.dissolved = 0 "
                   "                 ORDER BY c.id ASC LIMIT 1), 0), "
                   "       b.role_name, COALESCE(r.role_prompt, ''), "
                   "       COALESCE(r.updated_ms, 0), "
                   "       (SELECT COUNT(*) FROM chat_bot b2 "
                   "        WHERE b2.proj_id = b.proj_id AND b2.hidden = 0 "
                   "          AND NOT (b2.ephemeral = 1 AND b2.retired_ms > 0)), "
                   "       COALESCE((SELECT MAX(t.finished_ms) FROM chat_turn t "
                   "                 WHERE t.bot_id = b.id AND t.status = 'done' "
                   "                 AND t.finished_ms > 0), 0), "
                   "       b.parent_bot_uid, b.ephemeral, b.retired_ms, COALESCE(p.id, 0), "
                   "       COALESCE(b.org_role, 'worker'), COALESCE(b.vault_fill_mask, 0), "
                   "       COALESCE(r.mcp_bindings_json, '[]') "
                   "FROM chat_bot b "
                   "LEFT JOIN chat_bot_device_binding d "
                   "  ON d.bot_id = b.id AND d.device_id = b.exec_device_id "
                   "LEFT JOIN chat_role r "
                   "  ON r.id = b.role_id "
                   "LEFT JOIN chat_bot p "
                   "  ON b.parent_bot_uid != '' AND p.bot_uid = b.parent_bot_uid "
                   "WHERE b.id = ?1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64BotID);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW != iRc)
  {
    dm_db_finalize(pstStmt);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }

  pstOut->i64ID = dm_db_col_int64(pstStmt, 0);
  bf_chat__copy_str(pstOut->acBotUID, sizeof(pstOut->acBotUID), dm_db_col_text(pstStmt, 1));
  pstOut->i64ProjID = dm_db_col_int64(pstStmt, 2);
  pstOut->i64RoleID = dm_db_col_int64(pstStmt, 3);
  pstOut->i64GroupID = dm_db_col_int64(pstStmt, 4);
  bf_chat__copy_str(pstOut->acName, sizeof(pstOut->acName), dm_db_col_text(pstStmt, 5));
  bf_chat__copy_str(pstOut->acAvatarJson, sizeof(pstOut->acAvatarJson), dm_db_col_text(pstStmt, 6));
  pstOut->bPinned = (0 != dm_db_col_int(pstStmt, 7)) ? DM_TRUE : DM_FALSE;
  pstOut->bHidden = (0 != dm_db_col_int(pstStmt, 8)) ? DM_TRUE : DM_FALSE;
  pstOut->i32SortOrder = (int32)dm_db_col_int(pstStmt, 9);
  pstOut->bHandoffSummary = (0 != dm_db_col_int(pstStmt, 10)) ? DM_TRUE : DM_FALSE;
  bf_chat__copy_str(pstOut->acExecDeviceID, sizeof(pstOut->acExecDeviceID),
                    dm_db_col_text(pstStmt, 11));
  pstOut->i64BindEpoch = dm_db_col_int64(pstStmt, 12);
  pstOut->i64CreatedMs = dm_db_col_int64(pstStmt, 13);
  pstOut->i64UpdatedMs = dm_db_col_int64(pstStmt, 14);
  bf_chat__copy_str(pstOut->acVendor, sizeof(pstOut->acVendor), dm_db_col_text(pstStmt, 15));
  bf_chat__copy_str(pstOut->acModel, sizeof(pstOut->acModel), dm_db_col_text(pstStmt, 16));
  bf_chat__copy_str(pstOut->acEffort, sizeof(pstOut->acEffort), dm_db_col_text(pstStmt, 17));
  bf_chat__copy_str(pstOut->acPermMode, sizeof(pstOut->acPermMode), dm_db_col_text(pstStmt, 18));
  bf_chat__copy_str(pstOut->acServiceTier, sizeof(pstOut->acServiceTier),
                    dm_db_col_text(pstStmt, 19));
  pstOut->i64DmConvID = dm_db_col_int64(pstStmt, 20);
  bf_chat__copy_str(pstOut->acRole, sizeof(pstOut->acRole), dm_db_col_text(pstStmt, 21));
  bf_chat__copy_str(pstOut->acRolePrompt, sizeof(pstOut->acRolePrompt),
                    dm_db_col_text(pstStmt, 22));
  pstOut->i64RoleUpdatedMs = dm_db_col_int64(pstStmt, 23);
  pstOut->u32ProjActiveBotCount = (uint32)dm_db_col_int(pstStmt, 24);
  pstOut->i64LastCompletedAtMs = dm_db_col_int64(pstStmt, 25);
  bf_chat__copy_str(pstOut->acParentBotUID, sizeof(pstOut->acParentBotUID),
                    dm_db_col_text(pstStmt, 26));
  pstOut->bEphemeral = (0 != dm_db_col_int(pstStmt, 27)) ? DM_TRUE : DM_FALSE;
  pstOut->i64RetiredMs = dm_db_col_int64(pstStmt, 28);
  pstOut->i64ParentBotID = dm_db_col_int64(pstStmt, 29);
  bf_chat__copy_str(pstOut->acOrgRole, sizeof(pstOut->acOrgRole),
                    bf_chat__normalize_org_role(dm_db_col_text(pstStmt, 30)));
  pstOut->u32VaultFillMask = (uint32)dm_db_col_int(pstStmt, 31) & BF_VAULT_FILL_ALL;
  bf_chat__copy_str(pstOut->acMcpBindingsJson, sizeof(pstOut->acMcpBindingsJson),
                    dm_db_col_text(pstStmt, 32));
  if ('\0' == pstOut->acMcpBindingsJson[0])
    bf_chat__copy_str(pstOut->acMcpBindingsJson, sizeof(pstOut->acMcpBindingsJson), "[]");
  dm_db_finalize(pstStmt);

  pstPm = bf_cat_perm_mode_find(pstOut->acVendor, pstOut->acPermMode);
  pstOut->bSkipPerms = (NULL != pstPm) ? pstPm->bSkipPerms : DM_FALSE;
  /* bPaused 仅在主线程 done 回调采样填充，严禁在后台 DB 线程直调主线程无锁钩子 */
  pstOut->bPaused = DM_FALSE;
  return DM_OK;
}

int bf_chat__db_is_conv_dissolved(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                  dm_out bool_t *pbDissolved, dm_out int64 *pi64ProjID,
                                  dm_out char *pcKind, dm_in size_t uKindCap)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  iRc = dm_db_prep(pstDb,
                   "SELECT dissolved, proj_id, kind, COALESCE(conv_uid,'') "
                   "FROM chat_conv WHERE id=?1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW != iRc)
  {
    dm_db_finalize(pstStmt);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  if (NULL != pbDissolved)
  {
    *pbDissolved = (0 != dm_db_col_int(pstStmt, 0)) ? DM_TRUE : DM_FALSE;
  }
  if (NULL != pi64ProjID)
  {
    *pi64ProjID = dm_db_col_int64(pstStmt, 1);
  }
  if ((NULL != pcKind) && (uKindCap > 0u))
  {
    bf_chat__copy_str(pcKind, uKindCap, dm_db_col_text(pstStmt, 2));
  }
  bf_chat__conv_cache_upsert(i64ConvID, dm_db_col_text(pstStmt, 3));
  dm_db_finalize(pstStmt);
  return DM_OK;
}

int bf_chat__db_find_dm_member(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                               dm_out int64 *pi64BotID)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  *pi64BotID = 0;
  iRc = dm_db_prep(pstDb,
                   "SELECT bot_id FROM chat_conv_member WHERE conv_id=?1 ORDER BY bot_id ASC "
                   "LIMIT 1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    *pi64BotID = dm_db_col_int64(pstStmt, 0);
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

int bf_chat__db_insert_system_msg_ex(dm_in dm_db_st *pstDb,
                                     dm_in const bf_chat_sys_msg_in_st *pstIn,
                                     dm_out bf_chat_sys_msg_out_st *pstOut)
{
  dm_stmt_st *pstStmt = NULL;
  char acUid[BF_CHAT_UID_CAP];
  const char *pcClientID = NULL;
  const char *pcSenderType = NULL;
  int64 i64Seq = 0;
  int64 i64Now = 0;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstIn) || (pstIn->i64ConvID <= 0))
  {
    return DM_INVALID;
  }
  if (NULL != pstOut)
  {
    memset(pstOut, 0, sizeof(*pstOut));
  }
  pcClientID = (NULL != pstIn->pcClientMsgID) ? pstIn->pcClientMsgID : "";
  if ('\0' != pcClientID[0])
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT id, conv_seq, msg_uid FROM chat_msg "
                     "WHERE conv_id=?1 AND client_msg_id=?2 LIMIT 1;",
                     &pstStmt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_int64(pstStmt, 1, pstIn->i64ConvID);
    (void)dm_db_bind_text(pstStmt, 2, pcClientID, -1);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      if (NULL != pstOut)
      {
        pstOut->i64MsgID = dm_db_col_int64(pstStmt, 0);
        pstOut->i64ConvSeq = dm_db_col_int64(pstStmt, 1);
        bf_chat__copy_str(pstOut->acMsgUID, sizeof(pstOut->acMsgUID), dm_db_col_text(pstStmt, 2));
        pstOut->bDedupHit = DM_TRUE;
      }
      dm_db_finalize(pstStmt);
      return DM_OK;
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  iRc = bf_chat__db_alloc_conv_seq(pstDb, pstIn->i64ConvID, &i64Seq);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  bf_chat__gen_uuid(acUid, sizeof(acUid));
  i64Now = (pstIn->i64NowMs > 0) ? pstIn->i64NowMs : bf_now_utc_ms();
  pcSenderType = "system";

  {
    const char *pcStatus =
        ((NULL != pstIn->pcStatus) && ('\0' != pstIn->pcStatus[0])) ? pstIn->pcStatus : "done";
    int64 i64FinMs = (0 == strcmp(pcStatus, "done")) ? i64Now : 0;
    iRc = dm_db_prep(pstDb,
                     "INSERT INTO chat_msg "
                     "(msg_uid, conv_id, conv_seq, client_msg_id, sender_type, sender_bot_id, "
                     " msg_kind, body_text, card_json, attachments_json, queue_state, "
                     " reply_to_msg_id, fed_turn_id, turn_id, status, origin_device_id, "
                     " created_ms, updated_ms, blocks_json, finished_at_ms) "
                     "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, '[]', 'SENT', 0, 0, ?10, "
                     " ?11, ?12, ?13, ?13, '[]', ?14);",
                     &pstStmt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_text(pstStmt, 1, acUid, -1);
    (void)dm_db_bind_int64(pstStmt, 2, pstIn->i64ConvID);
    (void)dm_db_bind_int64(pstStmt, 3, i64Seq);
    (void)dm_db_bind_text(pstStmt, 4, pcClientID, -1);
    (void)dm_db_bind_text(pstStmt, 5, pcSenderType, -1);
    (void)dm_db_bind_int64(pstStmt, 6, pstIn->i64SenderBotID);
    (void)dm_db_bind_text(
        pstStmt, 7,
        ((NULL != pstIn->pcMsgKind) && ('\0' != pstIn->pcMsgKind[0])) ? pstIn->pcMsgKind : "system",
        -1);
    (void)dm_db_bind_text(pstStmt, 8, (NULL != pstIn->pcBodyText) ? pstIn->pcBodyText : "", -1);
    (void)dm_db_bind_text(
        pstStmt, 9,
        ((NULL != pstIn->pcCardJson) && ('\0' != pstIn->pcCardJson[0])) ? pstIn->pcCardJson : "{}",
        -1);
    (void)dm_db_bind_int64(pstStmt, 10, pstIn->i64TurnID);
    (void)dm_db_bind_text(pstStmt, 11, pcStatus, -1);
    (void)dm_db_bind_text(
        pstStmt, 12,
        ((NULL != pstIn->pcOriginDeviceID) && ('\0' != pstIn->pcOriginDeviceID[0]))
            ? pstIn->pcOriginDeviceID
            : "local",
        -1);
    (void)dm_db_bind_int64(pstStmt, 13, i64Now);
    (void)dm_db_bind_int64(pstStmt, 14, i64FinMs);
  }
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (NULL != pstOut)
  {
    pstOut->i64MsgID = dm_db_last_rowid(pstDb);
    pstOut->i64ConvSeq = i64Seq;
    bf_chat__copy_str(pstOut->acMsgUID, sizeof(pstOut->acMsgUID), acUid);
    pstOut->bDedupHit = DM_FALSE;
  }

  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_conv SET last_seq=?1, last_msg_ms=?2, updated_ms=?2 WHERE id=?3;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64Seq);
  (void)dm_db_bind_int64(pstStmt, 2, i64Now);
  (void)dm_db_bind_int64(pstStmt, 3, pstIn->i64ConvID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return (DM_OK == iRc) ? DM_OK : iRc;
}

int bf_chat_bot_get_rturn_meta_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                  dm_out int64 *pi64ProjIDOut, dm_out char *pcUidOut,
                                  dm_in size_t uUidCap, dm_out char *pcVendorOut,
                                  dm_in size_t uVendorCap)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if (NULL != pi64ProjIDOut)
  {
    *pi64ProjIDOut = 0;
  }
  if ((NULL != pcUidOut) && (uUidCap > 0u))
  {
    pcUidOut[0] = '\0';
  }
  if ((NULL != pcVendorOut) && (uVendorCap > 0u))
  {
    pcVendorOut[0] = '\0';
  }
  if ((NULL == pstDb) || (i64BotID <= 0))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT b.proj_id, b.bot_uid, COALESCE(d.vendor, 'agy') "
                   "FROM chat_bot b "
                   "LEFT JOIN chat_bot_device_binding d "
                   "  ON d.bot_id = b.id AND d.device_id = b.exec_device_id "
                   "WHERE b.id = ?1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64BotID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    if (NULL != pi64ProjIDOut)
    {
      *pi64ProjIDOut = dm_db_col_int64(pstStmt, 0);
    }
    if ((NULL != pcUidOut) && (uUidCap > 0u))
    {
      bf_str_copy(pcUidOut, uUidCap, dm_db_col_text(pstStmt, 1));
    }
    if ((NULL != pcVendorOut) && (uVendorCap > 0u))
    {
      const char *pcV = dm_db_col_text(pstStmt, 2);
      bf_str_copy(pcVendorOut, uVendorCap, ((NULL != pcV) && ('\0' != pcV[0])) ? pcV : "agy");
    }
    dm_db_finalize(pstStmt);
    return DM_OK;
  }
  dm_db_finalize(pstStmt);
  return DM_NOT_FOUND;
}
