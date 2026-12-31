/**
 ******************************************************************************
 * @file    bf_api_acp_handoff_retire.c
 * @brief   BF-533/BF-532 被动红区 45s 静默退场状态机（Mode B -> Mode C 兜底）
 *          与重启持久化 [SESSION_HANDOFF] 前导加载、注入及 send_prompt 成功后清零。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.handoff"

#include "bf_api_acp_priv.h"
#include "common/bf_dfx_log.h"
#include "svc/sched/bf_svc_sched.h"

#include <stdio.h>
#include <string.h>

static bf_dfx_rl_bucket_st g_stHandoffFbRlBkt;

static void bf_acp__handoff_log_fallback(dm_in const bf_acp_slot_st *pstSlot, dm_in int64 i64ConvID,
                                         dm_in const char *pcCause, dm_in const char *pcReason)
{
  bf_dfx_ctx_st stDfx;

  memset(&stDfx, 0, sizeof(stDfx));
  stDfx.pcOp = "HANDOFF_FALLBACK";
  stDfx.i64ConvID = i64ConvID;
  stDfx.i64BotID = (NULL != pstSlot) ? pstSlot->i64BotID : 0;
  stDfx.u32SlotID = (NULL != pstSlot) ? pstSlot->u32SlotID : 0u;
  BF_DFX_WARN_RL(&g_stHandoffFbRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx, "cause=%s reason=%s",
                 (NULL != pcCause) ? pcCause : "unknown",
                 ((NULL != pcReason) && ('\0' != pcReason[0])) ? pcReason : "compact_red");
}

static const char g_acSilentRetirePromptGeneric[] =
    "[SYSTEM_SILENT_HANDOFF_RETIRE] Context reached watermark. Output ONLY a telegraphic "
    "<=1200 Chinese-char (<=3600 UTF-8 bytes) 5-element handoff brief: "
    "(1) 方向与红线变化 (only new boss/director decisions), "
    "(2) 已否决路线 (never retry), "
    "(3) 未闭环断点 (1-2-3 in-flight items & blockers), "
    "(4) 产物路径指针 (paths + short SHA only; zero pasted diffs/logs), "
    "(5) 下一步第一动作 (immediate next action). "
    "NEVER copy <botflow_bot_memory>, <botflow_global_memory>, diffs, full logs, or completed "
    "history. Do not call tools.";

static const char g_acSilentRetirePromptManager[] =
    "[SYSTEM_SILENT_HANDOFF_RETIRE] Role=Manager/Director. Context reached watermark. Output ONLY "
    "a "
    "telegraphic <=1200 Chinese-char (<=3600 UTF-8 bytes) 5-element handoff brief: "
    "(1) 方向与红线变化 (new boss decisions), (2) 已否决路线 (never retry), "
    "(3) 未闭环断点 (1-2-3 active items & blockers), (4) 产物路径指针 (paths + short SHA), "
    "(5) 下一步第一动作. Mandatory line: Pending User Question: <exact question or none>. "
    "NEVER copy <botflow_bot_memory>, <botflow_global_memory>, diffs, full logs, or completed "
    "history. Do not call tools.";

static const char g_acSilentRetirePromptArchitect[] =
    "[SYSTEM_SILENT_HANDOFF_RETIRE] Role=Architect. Context reached watermark. Output ONLY a "
    "telegraphic <=1200 Chinese-char (<=3600 UTF-8 bytes) 5-element handoff brief: "
    "(1) 方向与红线变化 (locked invariants/contracts), (2) 已否决路线 (rejected alternatives), "
    "(3) 未闭环断点 (1-2-3 open reviews/blockers), (4) 产物路径指针 (LLD paths + short SHA), "
    "(5) 下一步第一动作. Mandatory line: Active Pipeline Queue: <wave/task queue or empty>. "
    "NEVER copy <botflow_bot_memory>, <botflow_global_memory>, diffs, full logs, or completed "
    "history. Do not call tools.";

static const char g_acSilentRetirePromptDev[] =
    "[SYSTEM_SILENT_HANDOFF_RETIRE] Role=Developer. Context reached watermark. Output ONLY a "
    "telegraphic <=1200 Chinese-char (<=3600 UTF-8 bytes) 5-element handoff brief: "
    "(1) 方向与红线变化 (locked LLD/file boundary), (2) 已否决路线 (pitfalls not to retry), "
    "(3) 未闭环断点 (1-2-3 unfinished items & gate status), (4) 产物路径指针 (paths + short SHA), "
    "(5) 下一步第一动作. Mandatory line: Workspace Checkpoint: <worktree/branch/HEAD SHA>. "
    "NEVER copy <botflow_bot_memory>, <botflow_global_memory>, diffs, full logs, or completed "
    "history. Do not call tools.";

static const char g_acSilentRetirePromptQC[] =
    "[SYSTEM_SILENT_HANDOFF_RETIRE] Role=QC/QA. Context reached watermark. Output ONLY a "
    "telegraphic <=1200 Chinese-char (<=3600 UTF-8 bytes) 5-element handoff brief: "
    "(1) 方向与红线变化 (audit/test criteria), (2) 已否决路线 (known regression traps), "
    "(3) 未闭环断点 (1-2-3 pending checks/failures), (4) 产物路径指针 (report/evidence paths), "
    "(5) 下一步第一动作. Mandatory line: Target Under Test: <branch/SHA/env params>. "
    "NEVER copy <botflow_bot_memory>, <botflow_global_memory>, diffs, full logs, or completed "
    "history. Do not call tools.";

static bool_t bf_acp__role_text_matches_any(dm_in const char *pcTxt,
                                            dm_in const char *const *ppcKeys, dm_in uint32 u32Cnt)
{
  uint32 u32I = 0u;
  if ((NULL == pcTxt) || ('\0' == pcTxt[0]))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (DM_TRUE == bf_contains_ci(pcTxt, ppcKeys[u32I]))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bf_acp_retire_role_et bf_acp__retire_classify_role(dm_in const bf_acp_slot_st *pstSlot)
{
  static const char *const s_apcQa[] = {"质检", "冷盲", "审计", "QA", "Audit"};
  static const char *const s_apcQc[] = {"测试", "QC", "验收", "Test"};
  static const char *const s_apcMgr[] = {"总监", "管理", "主控", "Manager"};
  static const char *const s_apcArch[] = {"架构", "设计", "LLD", "Architect"};
  static const char *const s_apcDev[] = {"研发", "核心C", "前端", "壳层",
                                         "便携", "开发",  "施工", "Dev"};
  const char *pcSrc = NULL;

  if (NULL == pstSlot)
  {
    return BF_ACP_RETIRE_ROLE_GENERIC;
  }
  if (DM_TRUE == pstSlot->bIsManager)
  {
    return BF_ACP_RETIRE_ROLE_MANAGER;
  }
  pcSrc = ('\0' != pstSlot->acRoleName[0]) ? pstSlot->acRoleName : pstSlot->acRolePrompt;
  if (DM_TRUE == bf_acp__role_text_matches_any(pcSrc, s_apcQa, (uint32)ARRAY_SIZE(s_apcQa)))
  {
    return BF_ACP_RETIRE_ROLE_QA;
  }
  if (DM_TRUE == bf_acp__role_text_matches_any(pcSrc, s_apcQc, (uint32)ARRAY_SIZE(s_apcQc)))
  {
    return BF_ACP_RETIRE_ROLE_QC;
  }
  if (DM_TRUE == bf_acp__role_text_matches_any(pcSrc, s_apcMgr, (uint32)ARRAY_SIZE(s_apcMgr)))
  {
    return BF_ACP_RETIRE_ROLE_MANAGER;
  }
  if (DM_TRUE == bf_acp__role_text_matches_any(pcSrc, s_apcArch, (uint32)ARRAY_SIZE(s_apcArch)))
  {
    return BF_ACP_RETIRE_ROLE_ARCHITECT;
  }
  if (DM_TRUE == bf_acp__role_text_matches_any(pcSrc, s_apcDev, (uint32)ARRAY_SIZE(s_apcDev)))
  {
    return BF_ACP_RETIRE_ROLE_DEV;
  }
  return BF_ACP_RETIRE_ROLE_GENERIC;
}

const char *bf_acp__retire_pick_prompt(dm_in bf_acp_retire_role_et eRole)
{
  if (BF_ACP_RETIRE_ROLE_MANAGER == eRole)
  {
    return g_acSilentRetirePromptManager;
  }
  if (BF_ACP_RETIRE_ROLE_ARCHITECT == eRole)
  {
    return g_acSilentRetirePromptArchitect;
  }
  if (BF_ACP_RETIRE_ROLE_DEV == eRole)
  {
    return g_acSilentRetirePromptDev;
  }
  if (BF_ACP_RETIRE_ROLE_QC == eRole)
  {
    return g_acSilentRetirePromptQC;
  }
  return g_acSilentRetirePromptGeneric;
}

typedef struct bf_acp_persisted_pre
{
  bool_t bUsed;
  int64 i64BotID;
  int64 i64ConvID;
  char *pcPreamble;
  size_t uLen;
  bool_t bSentInFlight;
} bf_acp_persisted_pre_st;

static bf_acp_persisted_pre_st g_astAcpPersistedPre[BF_ACP_SLOT_MAX];

static bf_acp_persisted_pre_st *bf_acp__pre_find(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                                 dm_in bool_t bAlloc)
{
  uint32 u32I = 0u;
  int iFree = -1;

  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_persisted_pre_st *pstP = &g_astAcpPersistedPre[u32I];
    if (pstP->bUsed && (pstP->i64BotID == i64BotID))
    {
      return pstP;
    }
    if ((!pstP->bUsed) && (iFree < 0))
    {
      iFree = (int)u32I;
    }
  }
  if (!bAlloc)
  {
    return NULL;
  }
  if (iFree < 0)
  {
    iFree = 0;
    if (NULL != g_astAcpPersistedPre[0].pcPreamble)
    {
      dm_free_tag(g_astAcpPersistedPre[0].pcPreamble);
    }
  }
  memset(&g_astAcpPersistedPre[iFree], 0, sizeof(g_astAcpPersistedPre[iFree]));
  g_astAcpPersistedPre[iFree].bUsed = DM_TRUE;
  g_astAcpPersistedPre[iFree].i64BotID = i64BotID;
  g_astAcpPersistedPre[iFree].i64ConvID = i64ConvID;
  return &g_astAcpPersistedPre[iFree];
}

static void bf_acp__pre_clear_entry(dm_io bf_acp_persisted_pre_st *pstP)
{
  if (NULL == pstP)
  {
    return;
  }
  if (NULL != pstP->pcPreamble)
  {
    dm_free_tag(pstP->pcPreamble);
  }
  memset(pstP, 0, sizeof(*pstP));
}

static void bf_acp__handoff_slot_reset(dm_io bf_acp_slot_st *pstSlot)
{
  bf_chat_handoff_trigger_cb pfPendingDone = NULL;
  void *pvPendingUser = NULL;

  if (NULL == pstSlot)
  {
    return;
  }
  if ((DM_TRUE == pstSlot->bRetireTimerArmed) && (pstSlot->u32RetireJobID > 0u))
  {
    (void)sched_cancel(pstSlot->u32RetireJobID);
  }
  pstSlot->bRetireTimerArmed = DM_FALSE;
  pstSlot->u32RetireJobID = 0u;
  pstSlot->bSilentRetireTurn = DM_FALSE;
  pstSlot->acRetireReason[0] = '\0';
  pstSlot->acRetireActionId[0] = '\0';
  pstSlot->bManualRetire = DM_FALSE;
  pstSlot->i64RetireConvID = 0;
  pstSlot->acRetireStateFile[0] = '\0';
  if (NULL != pstSlot->pcRetireMustReadJson)
  {
    dm_free_tag(pstSlot->pcRetireMustReadJson);
    pstSlot->pcRetireMustReadJson = NULL;
  }
  pfPendingDone = pstSlot->pfRetireDone;
  pvPendingUser = pstSlot->pvRetireDoneUser;
  pstSlot->pfRetireDone = NULL;
  pstSlot->pvRetireDoneUser = NULL;
  if (NULL != pstSlot->pcRetireBuf)
  {
    dm_free_tag(pstSlot->pcRetireBuf);
    pstSlot->pcRetireBuf = NULL;
  }
  pstSlot->uRetireLen = 0u;
  pstSlot->uRetireCap = 0u;
  if (NULL != pfPendingDone)
  {
    pfPendingDone(DM_CANCELLED, NULL, pvPendingUser);
  }
}

void bf_acp_handoff_slot_cleanup(dm_io bf_acp_slot_st *pstSlot)
{
  bool_t bWasRetiring = DM_FALSE;
  int64 i64Bot = 0;
  int64 i64Conv = 0;

  if (NULL == pstSlot)
  {
    return;
  }
  bWasRetiring = pstSlot->bSilentRetireTurn;
  i64Bot = pstSlot->i64BotID;
  i64Conv = (pstSlot->i64RetireConvID > 0) ? pstSlot->i64RetireConvID : pstSlot->i64ConvID;
  bf_acp__handoff_slot_reset(pstSlot);
  if ((DM_TRUE == bWasRetiring) && (i64Bot > 0) && (DM_TRUE == g_stAcpMgr.bInited))
  {
    bf_chat_notify_retire_aborted(i64Conv, i64Bot);
  }
}

void bf_acp_handoff_invalidate_cached_pre(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                          dm_io void *pvUser)
{
  bf_acp_persisted_pre_st *pstP = NULL;

  (void)pvUser;
  if (i64BotID <= 0)
  {
    return;
  }
  pstP = bf_acp__pre_find(i64BotID, i64ConvID, DM_FALSE);
  if (NULL != pstP)
  {
    bf_acp__pre_clear_entry(pstP);
  }
}

void bf_acp_handoff_reset_all(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp__pre_clear_entry(&g_astAcpPersistedPre[u32I]);
    bf_acp__handoff_slot_reset(&g_stAcpMgr.astSlots[u32I]);
  }
  bf_chat_handoff_set_manual_retire_hook(
      (DM_TRUE == g_stAcpMgr.bInited) ? bf_acp_handoff_manual_retire : NULL);
}

/* ======================== 1. 重启持久化前导异步预取、消费与送达清零 ======================== */

typedef struct bf_acp_prefetch_ctx
{
  uint32 u32MgrEpoch;
  int64 i64BotID;
  int64 i64ConvID;
  bf_chat_rc_cb pfDone;
  void *pvUser;
} bf_acp_prefetch_ctx_st;

static void bf_acp__on_persisted_peek_cb(dm_in int iRc, dm_in bool_t bPending,
                                         dm_in const char *pcPreamble, dm_in size_t uLen,
                                         dm_io void *pvUser)
{
  bf_acp_prefetch_ctx_st *pstC = (bf_acp_prefetch_ctx_st *)pvUser;
  int iNotifyRc = DM_NOT_FOUND;

  if (NULL == pstC)
  {
    return;
  }
  if ((DM_TRUE == g_stAcpMgr.bInited) && (pstC->u32MgrEpoch == g_stAcpMgr.u32MgrEpoch) &&
      (DM_OK == iRc) && (DM_TRUE == bPending) && (NULL != pcPreamble) && (uLen > 0u))
  {
    bf_acp_persisted_pre_st *pstP = bf_acp__pre_find(pstC->i64BotID, pstC->i64ConvID, DM_TRUE);
    if (NULL != pstP)
    {
      if (NULL != pstP->pcPreamble)
      {
        dm_free_tag(pstP->pcPreamble);
        pstP->pcPreamble = NULL;
        pstP->uLen = 0u;
      }
      pstP->pcPreamble = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
      if (NULL != pstP->pcPreamble)
      {
        memcpy(pstP->pcPreamble, pcPreamble, uLen);
        pstP->pcPreamble[uLen] = '\0';
        pstP->uLen = uLen;
        pstP->bSentInFlight = DM_FALSE;
        iNotifyRc = DM_OK;
      }
    }
  }
  if (NULL != pstC->pfDone)
  {
    pstC->pfDone(iNotifyRc, pstC->pvUser);
  }
  dm_free_tag(pstC);
}

int bf_acp_handoff_prefetch_for_runner(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                       dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser)
{
  bf_acp_prefetch_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  if (i64BotID <= 0)
  {
    return DM_INVALID;
  }
  pstC = (bf_acp_prefetch_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    return DM_ALLOC;
  }
  pstC->u32MgrEpoch = g_stAcpMgr.u32MgrEpoch;
  pstC->i64BotID = i64BotID;
  pstC->i64ConvID = i64ConvID;
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;
  iRc = bf_chat_handoff_peek_persisted(i64BotID, i64ConvID, bf_acp__on_persisted_peek_cb, pstC);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstC);
  }
  return iRc;
}

int bf_acp_handoff_take_preamble(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_out char *pcOut,
                                 dm_in size_t uCap, dm_out size_t *puOutLen)
{
  int iRc = DM_OK;
  bf_acp_persisted_pre_st *pstP = NULL;

  if (NULL == puOutLen)
  {
    return DM_INVALID;
  }
  *puOutLen = 0u;
  if ((NULL != pcOut) && (uCap > 0u))
  {
    pcOut[0] = '\0';
  }
  if (i64BotID <= 0)
  {
    return DM_OK;
  }
  iRc = bf_chat_take_postcompact_preamble(i64BotID, i64ConvID, pcOut, uCap, puOutLen);
  if ((DM_OK == iRc) && (*puOutLen > 0u))
  {
    pstP = bf_acp__pre_find(i64BotID, i64ConvID, DM_TRUE);
    if (NULL != pstP)
    {
      if (NULL != pstP->pcPreamble)
      {
        dm_free_tag(pstP->pcPreamble);
        pstP->pcPreamble = NULL;
        pstP->uLen = 0u;
      }
      pstP->bSentInFlight = DM_TRUE;
    }
    return DM_OK;
  }
  pstP = bf_acp__pre_find(i64BotID, i64ConvID, DM_FALSE);
  if ((NULL == pstP) || (NULL == pstP->pcPreamble) || (0u == pstP->uLen))
  {
    return DM_OK;
  }
  if ((NULL == pcOut) || (uCap <= pstP->uLen))
  {
    *puOutLen = pstP->uLen;
    return DM_OVERFLOW;
  }
  memcpy(pcOut, pstP->pcPreamble, pstP->uLen);
  pcOut[pstP->uLen] = '\0';
  *puOutLen = pstP->uLen;
  pstP->bSentInFlight = DM_TRUE;
  return DM_OK;
}

void bf_acp_handoff_on_prompt_result(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in int iRc)
{
  bf_acp_persisted_pre_st *pstP = NULL;

  if (i64BotID <= 0)
  {
    return;
  }
  pstP = bf_acp__pre_find(i64BotID, i64ConvID, DM_FALSE);
  if ((NULL == pstP) || (DM_TRUE != pstP->bSentInFlight))
  {
    return;
  }
  if (DM_OK == iRc)
  {
    bf_acp__pre_clear_entry(pstP);
    (void)bf_chat_handoff_mark_injected(i64BotID, i64ConvID, NULL, NULL);
  }
  else
  {
    pstP->bSentInFlight = DM_FALSE;
  }
}

/* ======================== 2. 被动红区 Mode B 45s 静默退场 + Mode C 兜底 ========================
 */

typedef struct bf_acp_retire_ctx
{
  bool_t bManual;
  int64 i64ConvID;
  char acReason[48];
  char acActionId[96];
  char acStateFile[BF_CHAT_PATH_CAP];
  char *pcMustReadJson;
  bf_chat_handoff_trigger_cb pfDone;
  void *pvDoneUser;
} bf_acp_retire_ctx_st;

static void bf_acp__retire_take_ctx(dm_io bf_acp_slot_st *pstSlot,
                                    dm_out bf_acp_retire_ctx_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  if (NULL == pstSlot)
  {
    return;
  }
  pstOut->bManual = pstSlot->bManualRetire;
  pstOut->i64ConvID =
      (pstSlot->i64RetireConvID > 0) ? pstSlot->i64RetireConvID : pstSlot->i64ConvID;
  bf_acp__copy_str(pstOut->acReason, sizeof(pstOut->acReason), pstSlot->acRetireReason);
  bf_acp__copy_str(pstOut->acActionId, sizeof(pstOut->acActionId), pstSlot->acRetireActionId);
  pstSlot->acRetireActionId[0] = '\0';
  bf_acp__copy_str(pstOut->acStateFile, sizeof(pstOut->acStateFile), pstSlot->acRetireStateFile);
  pstOut->pcMustReadJson = pstSlot->pcRetireMustReadJson;
  pstOut->pfDone = pstSlot->pfRetireDone;
  pstOut->pvDoneUser = pstSlot->pvRetireDoneUser;
  pstSlot->pcRetireMustReadJson = NULL;
  pstSlot->pfRetireDone = NULL;
  pstSlot->pvRetireDoneUser = NULL;
}

static void bf_acp__handoff_fire_trigger_ex(dm_io bf_acp_slot_st *pstSlot,
                                            dm_in const bf_acp_retire_ctx_st *pstCtxOpt,
                                            dm_in const char *pcMode, dm_in const char *pcReason,
                                            dm_in const char *pcSummaryOpt,
                                            dm_in bool_t bForceFallback, dm_in bool_t bSkipSummary)
{
  bf_chat_handoff_trigger_in_st stIn;
  bf_chat_handoff_trigger_cb pfDone = (NULL != pstCtxOpt) ? pstCtxOpt->pfDone : NULL;
  void *pvDoneUser = (NULL != pstCtxOpt) ? pstCtxOpt->pvDoneUser : NULL;
  int iRc = DM_OK;

  if ((NULL == pstSlot) || (pstSlot->i64BotID <= 0))
  {
    if (NULL != pfDone)
    {
      pfDone(DM_INVALID, NULL, pvDoneUser);
    }
    return;
  }
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64BotID = pstSlot->i64BotID;
  stIn.i64ConvID = ((NULL != pstCtxOpt) && (pstCtxOpt->i64ConvID > 0)) ? pstCtxOpt->i64ConvID
                                                                       : pstSlot->i64ConvID;
  stIn.pcReasonOpt = ((NULL != pcReason) && ('\0' != pcReason[0])) ? pcReason : "compact_red";
  stIn.pcModeOpt = pcMode;
  stIn.pcSelfSummaryOpt = pcSummaryOpt;
  stIn.pcOldSessOpt = pstSlot->acNativeSessID;
  stIn.u64BeforeTokens =
      (pstSlot->u64LastUsedTokens > 0u) ? pstSlot->u64LastUsedTokens : pstSlot->u64CumTokens;
  stIn.u64ContextWindow = pstSlot->u64LastContextWindow;
  stIn.bManual = (NULL != pstCtxOpt) ? pstCtxOpt->bManual : DM_FALSE;
  stIn.bForceFallback = bForceFallback;
  stIn.bDeferAfterTurn = DM_FALSE;
  stIn.bSkipSummary = bSkipSummary;
  if ((NULL != pstCtxOpt) && ('\0' != pstCtxOpt->acActionId[0]))
  {
    stIn.pcActionIdOpt = pstCtxOpt->acActionId;
  }
  if ((NULL != pstCtxOpt) && ('\0' != pstCtxOpt->acStateFile[0]))
  {
    stIn.pcStateFileOpt = pstCtxOpt->acStateFile;
  }
  if ((NULL != pstCtxOpt) && (NULL != pstCtxOpt->pcMustReadJson) &&
      ('\0' != pstCtxOpt->pcMustReadJson[0]))
  {
    stIn.pcMustReadJsonOpt = pstCtxOpt->pcMustReadJson;
  }
  iRc = bf_chat_handoff_trigger(&stIn, pfDone, pvDoneUser);
  if ((DM_OK != iRc) && (NULL != pfDone))
  {
    pfDone(iRc, NULL, pvDoneUser);
  }
  if (('\0' != pstSlot->acNativeSessID[0]) &&
      (DM_FALSE == bf_acp__has_other_slot_with_sess(pstSlot)))
  {
    bf_acp__sess_token_revoke_by_sess(pstSlot->i64ProjID, pstSlot->i64BotID,
                                      pstSlot->acNativeSessID);
  }
  bf_acp__slot_revoke_mcp_token(pstSlot);
  bf_acp__mcp_bind_on_retire(pstSlot);
  pstSlot->eState = BF_ACP_ST_DRAINING;
  bf_acp__watermark_reset_slot(pstSlot);
  bf_acp__telemetry_on_compaction_done(pstSlot, 0u);
}

static void bf_acp__handoff_fire_trigger(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcMode,
                                         dm_in const char *pcReason, dm_in const char *pcSummaryOpt,
                                         dm_in bool_t bForceFallback, dm_in bool_t bSkipSummary)
{
  bf_acp__handoff_fire_trigger_ex(pstSlot, NULL, pcMode, pcReason, pcSummaryOpt, bForceFallback,
                                  bSkipSummary);
}

static void bf_acp__retire_timeout_cb(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  uint32 u32SlotID = 0u;
  uint32 u32Gen = 0u;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_retire_ctx_st stRetCtx;

  (void)pvUser;
  if ((NULL == pstCtx) || (DM_TRUE != g_stAcpMgr.bInited))
  {
    return;
  }
  u32SlotID = (uint32)(pstCtx->u64Tag & 0xFFFFFFFFULL);
  u32Gen = (uint32)((pstCtx->u64Tag >> 32) & 0xFFFFFFFFULL);
  pstSlot = bf_acp__slot_by_id(u32SlotID);
  if ((NULL == pstSlot) || (pstSlot->u32Gen != u32Gen) || (DM_TRUE != pstSlot->bSilentRetireTurn))
  {
    return;
  }
  bf_acp__retire_take_ctx(pstSlot, &stRetCtx);
  pstSlot->bRetireTimerArmed = DM_FALSE;
  pstSlot->u32RetireJobID = 0u;
  bf_acp__handoff_slot_reset(pstSlot);
  BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "SILENT_RETIRE_TIMEOUT",
                                .i64ConvID = stRetCtx.i64ConvID,
                                .i64BotID = pstSlot->i64BotID,
                                .u32SlotID = u32SlotID}),
              "fallback=mode_c");
  bf_acp__handoff_log_fallback(pstSlot, stRetCtx.i64ConvID, "retire_timeout", stRetCtx.acReason);
  (void)bf_acp_cancel_turn(u32SlotID, 0);
  bf_acp__handoff_fire_trigger_ex(pstSlot, &stRetCtx, "kernel_fallback", stRetCtx.acReason, NULL,
                                  DM_TRUE, DM_FALSE);
  if (NULL != stRetCtx.pcMustReadJson)
  {
    dm_free_tag(stRetCtx.pcMustReadJson);
  }
}

bool_t bf_acp_handoff_try_retire_or_fallback(dm_io bf_acp_slot_st *pstSlot,
                                             dm_in const char *pcReason, dm_in uint32 u32TimeoutMs)
{
  bf_chat_handoff_eval_in_st stEvIn;
  bf_chat_handoff_eval_out_st stEvOut;
  bf_acp_prompt_req_st stReq;
  bf_sched_job_req_st stJob;
  bf_acp_retire_role_et eRole = BF_ACP_RETIRE_ROLE_GENERIC;
  char acKey[64];
  uint32 u32JobID = 0u;
  int iRc = DM_OK;

  if ((NULL == pstSlot) || (pstSlot->i64BotID <= 0))
  {
    return DM_FALSE;
  }
  if (DM_TRUE == pstSlot->bSilentRetireTurn)
  {
    return DM_TRUE;
  }
  memset(&stEvIn, 0, sizeof(stEvIn));
  stEvIn.i64BotID = pstSlot->i64BotID;
  stEvIn.i64ConvID = pstSlot->i64ConvID;
  stEvIn.bIsManager = pstSlot->bIsManager;
  stEvIn.u32ContextPct = pstSlot->u32WatermarkPct;
  stEvIn.u32CompactCount = pstSlot->u32CompactCount;
  stEvIn.u64UsedTokens =
      (pstSlot->u64LastUsedTokens > 0u) ? pstSlot->u64LastUsedTokens : pstSlot->u64CumTokens;
  stEvIn.u64ContextWindow = pstSlot->u64LastContextWindow;
  stEvIn.bIsIdleBoundary = DM_TRUE;
  memset(&stEvOut, 0, sizeof(stEvOut));
  if (DM_OK != bf_chat_handoff_evaluate(&stEvIn, &stEvOut))
  {
    return DM_FALSE;
  }
  if ((pstSlot->u32RedPctStreak >= 2u) &&
      (BF_HANDOFF_ACT_PRE_COMPACT_SYNC_ADVISED == stEvOut.eAction))
  {
    (void)bf_chat_handoff_evaluate(&stEvIn, &stEvOut);
  }
  if (BF_HANDOFF_ACT_AUTO_HANDOFF != stEvOut.eAction)
  {
    return DM_FALSE;
  }

  pstSlot->bHandoffPendingIdle = DM_FALSE;
  pstSlot->bWatermarkHandoffPending = DM_FALSE;
  pstSlot->acRetireActionId[0] = '\0';
  bf_acp__copy_str(pstSlot->acRetireReason, sizeof(pstSlot->acRetireReason),
                   ((NULL != pcReason) && ('\0' != pcReason[0])) ? pcReason : stEvOut.acReason);

  /* W7.5 增补1: 独立冷盲质检岗（QA）跳过历史摘要、不发静默总结 Prompt，直接 0 压缩纯冷盲重置 */
  eRole = bf_acp__retire_classify_role(pstSlot);
  if (BF_ACP_RETIRE_ROLE_QA == eRole)
  {
    bf_acp__handoff_fire_trigger(pstSlot, "cold_blind", pstSlot->acRetireReason, NULL, DM_FALSE,
                                 DM_TRUE);
    return DM_TRUE;
  }

  if ((BF_ACP_ST_READY != pstSlot->eState) || (pstSlot->u32ActiveTurns > 0u) ||
      (DM_TRUE == pstSlot->bCancellingTurn) || (BF_PROC_H_INVALID == pstSlot->hProc))
  {
    bf_acp__handoff_fire_trigger(pstSlot, "kernel_fallback", pstSlot->acRetireReason, NULL, DM_TRUE,
                                 DM_FALSE);
    return DM_TRUE;
  }

  pstSlot->bSilentRetireTurn = DM_TRUE;
  if (NULL != pstSlot->pcRetireBuf)
  {
    dm_free_tag(pstSlot->pcRetireBuf);
    pstSlot->pcRetireBuf = NULL;
  }
  pstSlot->uRetireLen = 0u;
  pstSlot->uRetireCap = 0u;

  /* BF-665: 保持原思考档直接发静默总结 Prompt，严禁调 set_config_option("low") 破坏 200K+ 前缀缓存
   */
  memset(&stReq, 0, sizeof(stReq));
  stReq.u32SlotID = pstSlot->u32SlotID;
  stReq.i64ProjID = pstSlot->i64ProjID;
  stReq.i64ConvID = pstSlot->i64ConvID;
  stReq.i64BotID = pstSlot->i64BotID;
  stReq.i64TurnID = 0;
  stReq.pcText = bf_acp__retire_pick_prompt(eRole);
  iRc = bf_acp_send_prompt(&stReq, NULL);
  if (DM_OK != iRc)
  {
    char acReason[48];
    bf_acp__copy_str(acReason, sizeof(acReason), pstSlot->acRetireReason);
    bf_acp__handoff_slot_reset(pstSlot);
    bf_acp__handoff_fire_trigger(pstSlot, "kernel_fallback", acReason, NULL, DM_TRUE, DM_FALSE);
    return DM_TRUE;
  }

  (void)snprintf(acKey, sizeof(acKey), "acp.retire.%u.%u", (unsigned)pstSlot->u32SlotID,
                 (unsigned)pstSlot->u32Gen);
  memset(&stJob, 0, sizeof(stJob));
  stJob.pcKey = acKey;
  stJob.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stJob.u32DelayMs = (u32TimeoutMs > 0u) ? u32TimeoutMs : BF_ACP_RETIRE_TIMEOUT_MS;
  stJob.u32RepeatMs = 0u;
  stJob.u64Tag = ((uint64)pstSlot->u32Gen << 32) | (uint64)pstSlot->u32SlotID;
  stJob.pfCb = bf_acp__retire_timeout_cb;
  if (DM_OK == sched_schedule(&stJob, &u32JobID))
  {
    pstSlot->bRetireTimerArmed = DM_TRUE;
    pstSlot->u32RetireJobID = u32JobID;
  }
  return DM_TRUE;
}

int bf_acp_handoff_try_manual_retire_slot(dm_io bf_acp_slot_st *pstSlot,
                                          dm_in const bf_chat_handoff_trigger_in_st *pstIn,
                                          dm_in uint32 u32TimeoutMs,
                                          dm_in bf_chat_handoff_trigger_cb pfDone,
                                          dm_io void *pvUser)
{
  bf_acp_prompt_req_st stReq;
  bf_sched_job_req_st stJob;
  bf_acp_retire_role_et eRole = BF_ACP_RETIRE_ROLE_GENERIC;
  char acKey[64];
  uint32 u32JobID = 0u;
  int iRc = DM_OK;

  if ((NULL == pstSlot) || (NULL == pstIn) || (pstSlot->i64BotID <= 0))
  {
    return DM_NOT_FOUND;
  }
  if (DM_TRUE == pstSlot->bSilentRetireTurn)
  {
    return DM_BUSY;
  }
  if ((BF_ACP_ST_READY != pstSlot->eState) || (pstSlot->u32ActiveTurns > 0u) ||
      (DM_TRUE == pstSlot->bCancellingTurn) || (BF_PROC_H_INVALID == pstSlot->hProc))
  {
    return DM_NOT_FOUND;
  }

  pstSlot->bHandoffPendingIdle = DM_FALSE;
  pstSlot->bWatermarkHandoffPending = DM_FALSE;
  pstSlot->bManualRetire = DM_TRUE;
  pstSlot->i64RetireConvID = (pstIn->i64ConvID > 0) ? pstIn->i64ConvID : pstSlot->i64ConvID;
  bf_acp__copy_str(pstSlot->acRetireReason, sizeof(pstSlot->acRetireReason),
                   ((NULL != pstIn->pcReasonOpt) && ('\0' != pstIn->pcReasonOpt[0]))
                       ? pstIn->pcReasonOpt
                       : "manual");
  bf_acp__copy_str(pstSlot->acRetireActionId, sizeof(pstSlot->acRetireActionId),
                   ((NULL != pstIn->pcActionIdOpt) && ('\0' != pstIn->pcActionIdOpt[0]))
                       ? pstIn->pcActionIdOpt
                       : "");
  bf_acp__copy_str(pstSlot->acRetireStateFile, sizeof(pstSlot->acRetireStateFile),
                   (NULL != pstIn->pcStateFileOpt) ? pstIn->pcStateFileOpt : "");
  if (NULL != pstSlot->pcRetireMustReadJson)
  {
    dm_free_tag(pstSlot->pcRetireMustReadJson);
    pstSlot->pcRetireMustReadJson = NULL;
  }
  if ((NULL != pstIn->pcMustReadJsonOpt) && ('\0' != pstIn->pcMustReadJsonOpt[0]))
  {
    size_t uMLen = strlen(pstIn->pcMustReadJsonOpt);
    pstSlot->pcRetireMustReadJson = (char *)dm_malloc_tag(uMLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL != pstSlot->pcRetireMustReadJson)
    {
      memcpy(pstSlot->pcRetireMustReadJson, pstIn->pcMustReadJsonOpt, uMLen + 1u);
    }
  }
  pstSlot->pfRetireDone = pfDone;
  pstSlot->pvRetireDoneUser = pvUser;
  pstSlot->bSilentRetireTurn = DM_TRUE;
  if (NULL != pstSlot->pcRetireBuf)
  {
    dm_free_tag(pstSlot->pcRetireBuf);
    pstSlot->pcRetireBuf = NULL;
  }
  pstSlot->uRetireLen = 0u;
  pstSlot->uRetireCap = 0u;

  /* 专用手动摘要入口：绕过自动水位阈值与 QA cold_blind 直跳，保持前缀缓存发静默总结 Prompt */
  eRole = bf_acp__retire_classify_role(pstSlot);
  memset(&stReq, 0, sizeof(stReq));
  stReq.u32SlotID = pstSlot->u32SlotID;
  stReq.i64ProjID = pstSlot->i64ProjID;
  stReq.i64ConvID = pstSlot->i64RetireConvID;
  stReq.i64BotID = pstSlot->i64BotID;
  stReq.i64TurnID = 0;
  stReq.pcText = bf_acp__retire_pick_prompt(eRole);
  iRc = bf_acp_send_prompt(&stReq, NULL);
  if (DM_OK != iRc)
  {
    pstSlot->pfRetireDone = NULL;
    pstSlot->pvRetireDoneUser = NULL;
    bf_acp__handoff_slot_reset(pstSlot);
    return DM_NOT_FOUND;
  }

  (void)snprintf(acKey, sizeof(acKey), "acp.retire.%u.%u", (unsigned)pstSlot->u32SlotID,
                 (unsigned)pstSlot->u32Gen);
  memset(&stJob, 0, sizeof(stJob));
  stJob.pcKey = acKey;
  stJob.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stJob.u32DelayMs = (u32TimeoutMs > 0u) ? u32TimeoutMs : BF_ACP_RETIRE_TIMEOUT_MS;
  stJob.u32RepeatMs = 0u;
  stJob.u64Tag = ((uint64)pstSlot->u32Gen << 32) | (uint64)pstSlot->u32SlotID;
  stJob.pfCb = bf_acp__retire_timeout_cb;
  if (DM_OK == sched_schedule(&stJob, &u32JobID))
  {
    pstSlot->bRetireTimerArmed = DM_TRUE;
    pstSlot->u32RetireJobID = u32JobID;
  }
  return DM_OK;
}

int bf_acp_handoff_manual_retire(dm_in const bf_chat_handoff_trigger_in_st *pstIn,
                                 dm_in bf_chat_handoff_trigger_cb pfDone, dm_io void *pvUser)
{
  uint32 u32I = 0u;
  bf_acp_slot_st *pstReady = NULL;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pstIn) || (pstIn->i64BotID <= 0))
  {
    return DM_NOT_FOUND;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE != pstS->bUsed) || (pstS->i64BotID != pstIn->i64BotID))
    {
      continue;
    }
    if (DM_TRUE == pstS->bSilentRetireTurn)
    {
      return DM_BUSY;
    }
    if ((NULL == pstReady) && (BF_ACP_ST_READY == pstS->eState) && (0u == pstS->u32ActiveTurns) &&
        (DM_FALSE == pstS->bCancellingTurn) && (BF_PROC_H_INVALID != pstS->hProc))
    {
      pstReady = pstS;
    }
  }
  if (NULL == pstReady)
  {
    return DM_NOT_FOUND;
  }
  return bf_acp_handoff_try_manual_retire_slot(pstReady, pstIn, BF_ACP_RETIRE_TIMEOUT_MS, pfDone,
                                               pvUser);
}

void bf_acp_handoff_on_retire_chunk(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcText)
{
  size_t uCapMax = BF_CHAT_HANDOFF_SUMMARY_MAX + 512u;
  size_t uAdd = 0u;
  size_t uRemain = 0u;

  if ((NULL == pstSlot) || (DM_TRUE != pstSlot->bSilentRetireTurn) || (NULL == pcText) ||
      ('\0' == pcText[0]) || (pstSlot->uRetireLen >= uCapMax))
  {
    return;
  }
  uAdd = strlen(pcText);
  uRemain = uCapMax - pstSlot->uRetireLen;
  if (uAdd > uRemain)
  {
    uAdd = uRemain;
  }
  (void)bf_acp__sb_append(&pstSlot->pcRetireBuf, &pstSlot->uRetireLen, &pstSlot->uRetireCap, pcText,
                          uAdd);
}

void bf_acp_handoff_on_retire_done(dm_io bf_acp_slot_st *pstSlot, dm_in bool_t bIsError)
{
  bf_acp_retire_ctx_st stRetCtx;
  char *pcSum = NULL;

  if ((NULL == pstSlot) || (DM_TRUE != pstSlot->bSilentRetireTurn))
  {
    return;
  }
  bf_acp__retire_take_ctx(pstSlot, &stRetCtx);
  if ((DM_FALSE == bIsError) && (NULL != pstSlot->pcRetireBuf) && (pstSlot->uRetireLen > 0u))
  {
    pcSum = pstSlot->pcRetireBuf;
    pstSlot->pcRetireBuf = NULL;
    pstSlot->uRetireLen = 0u;
    pstSlot->uRetireCap = 0u;
  }
  bf_acp__handoff_slot_reset(pstSlot);
  if (NULL != pcSum)
  {
    const char *pcMode = (DM_TRUE == stRetCtx.bManual) ? "handoff" : "passive_retire";
    bf_acp__handoff_fire_trigger_ex(pstSlot, &stRetCtx, pcMode, stRetCtx.acReason, pcSum, DM_FALSE,
                                    DM_FALSE);
    dm_free_tag(pcSum);
  }
  else
  {
    bf_acp__handoff_log_fallback(pstSlot, stRetCtx.i64ConvID,
                                 (DM_TRUE == bIsError) ? "retire_err" : "retire_empty",
                                 stRetCtx.acReason);
    bf_acp__handoff_fire_trigger_ex(pstSlot, &stRetCtx, "kernel_fallback", stRetCtx.acReason, NULL,
                                    DM_TRUE, DM_FALSE);
  }
  if (NULL != stRetCtx.pcMustReadJson)
  {
    dm_free_tag(stRetCtx.pcMustReadJson);
  }
}

bool_t bf_acp_bot_is_retiring(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (i64BotID <= 0))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE == pstS->bUsed) && (pstS->i64BotID == i64BotID) &&
        (DM_TRUE == pstS->bSilentRetireTurn))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

uint32 bf_acp_list_retiring_bots(dm_out int64 *pai64Out, dm_in uint32 u32Cap)
{
  uint32 u32I = 0u;
  uint32 u32J = 0u;
  uint32 u32Cnt = 0u;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pai64Out) || (0u == u32Cap))
  {
    return 0u;
  }
  for (u32I = 0u; (u32I < BF_ACP_SLOT_MAX) && (u32Cnt < u32Cap); u32I++)
  {
    const bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    bool_t bDup = DM_FALSE;
    if ((DM_TRUE != pstS->bUsed) || (DM_TRUE != pstS->bSilentRetireTurn) || (pstS->i64BotID <= 0))
    {
      continue;
    }
    for (u32J = 0u; u32J < u32Cnt; u32J++)
    {
      if (pai64Out[u32J] == pstS->i64BotID)
      {
        bDup = DM_TRUE;
        break;
      }
    }
    if (DM_FALSE == bDup)
    {
      pai64Out[u32Cnt++] = pstS->i64BotID;
    }
  }
  return u32Cnt;
}

void bf_acp_handoff_on_runner_start(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                    dm_in const char *pcConvKind)
{
  uint32 u32I = 0u;
  const char *pcCause = ((NULL != pcConvKind) && (0 == strcmp(pcConvKind, "dm_human")))
                            ? "human_interrupt"
                            : "nonhuman_race_fallback";

  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    bf_acp_retire_ctx_st stRetCtx;
    if ((DM_TRUE != pstS->bUsed) || (DM_TRUE != pstS->bSilentRetireTurn) ||
        (pstS->i64BotID != i64BotID))
    {
      continue;
    }
    bf_acp__retire_take_ctx(pstS, &stRetCtx);
    bf_acp__handoff_log_fallback(pstS, (i64ConvID > 0) ? i64ConvID : stRetCtx.i64ConvID, pcCause,
                                 stRetCtx.acReason);
    bf_acp__handoff_slot_reset(pstS);
    (void)bf_acp_cancel_turn(pstS->u32SlotID, 0);
    bf_acp__handoff_fire_trigger_ex(pstS, &stRetCtx, "kernel_fallback", stRetCtx.acReason, NULL,
                                    DM_TRUE, DM_FALSE);
    if (NULL != stRetCtx.pcMustReadJson)
    {
      dm_free_tag(stRetCtx.pcMustReadJson);
    }
  }
}

bool_t bf_acp_probe_native_compact(dm_in uint32 u32SlotID)
{
  bf_acp_slot_st *pstSlot = bf_acp__slot_by_id(u32SlotID);
  if (NULL == pstSlot)
  {
    return DM_FALSE;
  }
  return pstSlot->stCaps.bCapNativeCompact;
}

int bf_acp_exec_compact(dm_in uint32 u32SlotID, dm_in int64 i64TurnID, dm_out char *pcModeOut,
                        dm_in size_t uModeCap)
{
  bf_acp_slot_st *pstSlot = bf_acp__slot_by_id(u32SlotID);
  bf_acp_prompt_req_st stPrompt;
  int iRc = DM_OK;

  if (NULL == pstSlot)
  {
    return DM_NOT_FOUND;
  }
  if (DM_TRUE != bf_acp_probe_native_compact(u32SlotID))
  {
    if ((NULL != pcModeOut) && (uModeCap > 0u))
    {
      bf_acp__copy_str(pcModeOut, uModeCap, "handoff_fallback");
    }
    return DM_UNSUPPORTED;
  }
  memset(&stPrompt, 0, sizeof(stPrompt));
  stPrompt.u32SlotID = u32SlotID;
  stPrompt.i64ProjID = pstSlot->i64ProjID;
  stPrompt.i64ConvID = pstSlot->i64ConvID;
  stPrompt.i64BotID = pstSlot->i64BotID;
  stPrompt.i64TurnID = i64TurnID;
  stPrompt.pcText = "/compact";
  iRc = bf_acp_send_prompt(&stPrompt, NULL);
  if ((DM_OK == iRc) && (NULL != pcModeOut) && (uModeCap > 0u))
  {
    bf_acp__copy_str(pcModeOut, uModeCap, "native");
  }
  return iRc;
}
