/**
 ******************************************************************************
 * @file    bf_biz_tool_cua_sm.c
 * @brief   BF-761 CUA 前台/后台控制模式、人工抢占暂停、递增退避重试（3s->6s->12s）
 *          与超 3 次自动退出状态机，以及 BF_TOPIC_TOOL_STATE 描边事件广播。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.tool.cuasm"

#include "bf_biz_tool_priv.h"
#include "common/bf_jbuf.h"
#include "svc/push/bf_svc_push.h"

#include <stdio.h>
#include <string.h>

#define BF_CUA_SM_TOPIC_TOOL_STATE 11u

const char *bf__tool_cua_sm_norm_mode(dm_in const char *pcMode)
{
  if ((NULL != pcMode) && (0 == strcmp(pcMode, "background")))
  {
    return "background";
  }
  return "foreground";
}

void bf__tool_cua_sm_init_defaults(dm_io bf_cua_lease_st *pstLease)
{
  if (NULL == pstLease)
  {
    return;
  }
  if ('\0' == pstLease->acControlMode[0])
  {
    bf_str_copy(pstLease->acControlMode, sizeof(pstLease->acControlMode), "foreground");
  }
  if ('\0' == pstLease->acBorderState[0])
  {
    bf_str_copy(pstLease->acBorderState, sizeof(pstLease->acBorderState), "none");
  }
  if (0u == pstLease->u32RetryBaseSec)
  {
    pstLease->u32RetryBaseSec = BF_CUA_RETRY_BASE_SEC_DEFAULT;
  }
}

void bf__tool_cua_sm_emit_border(dm_in const bf_cua_lease_st *pstSnap, dm_in uint64 u64DelayMs,
                                 dm_in const char *pcReason)
{
  bf_jbuf_st stB;
  const char *pcBorder =
      ((NULL != pstSnap) && ('\0' != pstSnap->acBorderState[0])) ? pstSnap->acBorderState : "none";
  const char *pcMode = ((NULL != pstSnap) && ('\0' != pstSnap->acControlMode[0]))
                           ? pstSnap->acControlMode
                           : "foreground";

  if ((NULL == pstSnap) || (DM_OK != bf_jbuf_init(&stB, 320u, DM_MEM_TAG_SCENARIO)))
  {
    return;
  }
  (void)bf_jbuf_append_s(&stB, "{\"kind\":\"cua_border_state\",\"cua_border_state\":");
  (void)bf_jbuf_append_json_str(&stB, pcBorder);
  (void)bf_jbuf_append_s(&stB, ",\"control_mode\":");
  (void)bf_jbuf_append_json_str(&stB, pcMode);
  (void)bf_jbuf_append_s(&stB, ",\"proj_id\":");
  (void)bf_jbuf_append_i64(&stB, pstSnap->i64ProjID);
  (void)bf_jbuf_append_s(&stB, ",\"bot_id\":");
  (void)bf_jbuf_append_i64(&stB, pstSnap->i64BotID);
  (void)bf_jbuf_append_s(&stB, ",\"preempt_count\":");
  (void)bf_jbuf_append_u64(&stB, (uint64)pstSnap->u32PreemptCount);
  (void)bf_jbuf_append_s(&stB, ",\"retry_base_sec\":");
  (void)bf_jbuf_append_u64(&stB, (uint64)pstSnap->u32RetryBaseSec);
  (void)bf_jbuf_append_s(&stB, ",\"retry_delay_ms\":");
  (void)bf_jbuf_append_u64(&stB, u64DelayMs);
  (void)bf_jbuf_append_s(&stB, ",\"next_retry_at_ms\":");
  (void)bf_jbuf_append_i64(&stB, pstSnap->i64NextRetryAtMs);
  (void)bf_jbuf_append_s(&stB, ",\"auto_exited\":");
  (void)bf_jbuf_append_s(&stB, (DM_TRUE == pstSnap->bAutoExited) ? "true" : "false");
  (void)bf_jbuf_append_s(&stB, ",\"reason\":");
  (void)bf_jbuf_append_json_str(&stB, (NULL != pcReason) ? pcReason : "");
  (void)bf_jbuf_append_s(&stB, "}");
  (void)push_emit(BF_CUA_SM_TOPIC_TOOL_STATE, "cua_border_state",
                  (NULL != stB.pcBuf) ? stB.pcBuf : "{}", (uint32)stB.uLen);
  bf_jbuf_fini(&stB);
}

int bf__tool_cua_sm_on_preempt_locked(dm_io bf_cua_lease_st *pstLease, dm_in int64 i64NowMs,
                                      dm_in const char *pcReason, dm_out bool_t *pbEmitOut,
                                      dm_out uint64 *pu64DelayMsOut)
{
  uint32 u32Base = BF_CUA_RETRY_BASE_SEC_DEFAULT;

  (void)pcReason;
  *pbEmitOut = DM_FALSE;
  *pu64DelayMsOut = 0u;
  bf__tool_cua_sm_init_defaults(pstLease);
  if (0 == strcmp(pstLease->acControlMode, "background"))
  {
    bf_str_copy(pstLease->acBorderState, sizeof(pstLease->acBorderState), "none");
    return BF_TOOL_E_TAKEOVER_ACTIVE;
  }

  /* 仍在当前退避窗口期内：保持 paused_human 不重复叠加计数 */
  if ((0 == strcmp(pstLease->acBorderState, "paused_human")) && (pstLease->i64NextRetryAtMs > 0) &&
      (i64NowMs < pstLease->i64NextRetryAtMs))
  {
    *pu64DelayMsOut = (uint64)(pstLease->i64NextRetryAtMs - i64NowMs);
    return BF_TOOL_E_TAKEOVER_ACTIVE;
  }

  pstLease->u32PreemptCount++;
  if (pstLease->u32PreemptCount > BF_CUA_MAX_PREEMPT_RETRIES)
  {
    pstLease->bHeld = DM_FALSE;
    pstLease->i64ProjID = 0;
    pstLease->i64BotID = 0;
    pstLease->i64TurnID = 0;
    pstLease->acHolderDev[0] = '\0';
    pstLease->i64ExpireMs = 0;
    pstLease->i64NextRetryAtMs = 0;
    pstLease->bAutoExited = DM_TRUE;
    bf_str_copy(pstLease->acBorderState, sizeof(pstLease->acBorderState), "none");
    *pbEmitOut = DM_TRUE;
    return BF_TOOL_E_HUMAN_PREEMPTED_EXIT;
  }

  u32Base =
      (pstLease->u32RetryBaseSec > 0u) ? pstLease->u32RetryBaseSec : BF_CUA_RETRY_BASE_SEC_DEFAULT;
  *pu64DelayMsOut = (uint64)u32Base * 1000ULL * (1ULL << (pstLease->u32PreemptCount - 1u));
  pstLease->i64NextRetryAtMs = i64NowMs + (int64)(*pu64DelayMsOut);
  if ((DM_TRUE == pstLease->bHeld) &&
      (pstLease->i64ExpireMs < (pstLease->i64NextRetryAtMs + BF_CUA_LEASE_TTL_MS)))
  {
    pstLease->i64ExpireMs = pstLease->i64NextRetryAtMs + BF_CUA_LEASE_TTL_MS;
  }
  pstLease->bAutoExited = DM_FALSE;
  bf_str_copy(pstLease->acBorderState, sizeof(pstLease->acBorderState), "paused_human");
  *pbEmitOut = DM_TRUE;
  return BF_TOOL_E_TAKEOVER_ACTIVE;
}

void bf__tool_cua_sm_on_active_locked(dm_io bf_cua_lease_st *pstLease, dm_in const char *pcMode,
                                      dm_out bool_t *pbEmitOut)
{
  const char *pcNorm = bf__tool_cua_sm_norm_mode(pcMode);
  const char *pcWantBorder = (0 == strcmp(pcNorm, "background")) ? "none" : "active";

  *pbEmitOut = DM_FALSE;
  bf__tool_cua_sm_init_defaults(pstLease);
  if ((0 == strcmp(pstLease->acBorderState, "none")) || (DM_TRUE == pstLease->bAutoExited))
  {
    pstLease->u32PreemptCount = 0u;
  }
  if ((0 != strcmp(pstLease->acBorderState, pcWantBorder)) ||
      (0 != strcmp(pstLease->acControlMode, pcNorm)))
  {
    *pbEmitOut = DM_TRUE;
  }
  bf_str_copy(pstLease->acControlMode, sizeof(pstLease->acControlMode), pcNorm);
  bf_str_copy(pstLease->acBorderState, sizeof(pstLease->acBorderState), pcWantBorder);
  pstLease->i64NextRetryAtMs = 0;
  pstLease->bAutoExited = DM_FALSE;
}

void bf__tool_cua_sm_on_clear_locked(dm_io bf_cua_lease_st *pstLease, dm_in bool_t bKeepPaused,
                                     dm_out bool_t *pbEmitOut)
{
  uint32 u32Base =
      (pstLease->u32RetryBaseSec > 0u) ? pstLease->u32RetryBaseSec : BF_CUA_RETRY_BASE_SEC_DEFAULT;
  bool_t bWasPaused = pstLease->bTakeoverPaused;
  bool_t bWasVisible = (0 != strcmp(pstLease->acBorderState, "none")) ? DM_TRUE : DM_FALSE;

  *pbEmitOut = bWasVisible;
  memset(pstLease, 0, sizeof(*pstLease));
  pstLease->u32RetryBaseSec = u32Base;
  pstLease->bTakeoverPaused = (DM_TRUE == bKeepPaused) ? bWasPaused : DM_FALSE;
  bf_str_copy(pstLease->acControlMode, sizeof(pstLease->acControlMode), "foreground");
  bf_str_copy(pstLease->acBorderState, sizeof(pstLease->acBorderState), "none");
}

void bf_biz_tool_cua_set_retry_base_sec(dm_in uint32 u32BaseSec)
{
  uint32 u32Eff = u32BaseSec;

  if (DM_FALSE == g_stBizTool.bInited)
  {
    return;
  }
  if (0u == u32Eff)
  {
    u32Eff = BF_CUA_RETRY_BASE_SEC_DEFAULT;
  }
  else if (u32Eff > 30u)
  {
    u32Eff = 30u;
  }
  dm_mutex_lock(&g_stBizTool.stLock);
  bf__tool_cua_sm_init_defaults(&g_stBizTool.stCuaLease);
  g_stBizTool.stCuaLease.u32RetryBaseSec = u32Eff;
  dm_mutex_unlock(&g_stBizTool.stLock);
}

int bf_biz_tool_cua_on_human_input(dm_in int64 i64NowMs, dm_in const char *pcReason)
{
  int64 i64Now = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();
  bf_cua_lease_st stSnap;
  bool_t bEmit = DM_FALSE;
  uint64 u64DelayMs = 0u;
  int iRc = DM_OK;

  if (DM_FALSE == g_stBizTool.bInited)
  {
    return DM_INVALID;
  }
  memset(&stSnap, 0, sizeof(stSnap));
  dm_mutex_lock(&g_stBizTool.stLock);
  bf__tool_cua_sm_init_defaults(&g_stBizTool.stCuaLease);
  if ((DM_TRUE == g_stBizTool.stCuaLease.bHeld) &&
      (0 == strcmp(g_stBizTool.stCuaLease.acControlMode, "foreground")))
  {
    iRc = bf__tool_cua_sm_on_preempt_locked(&g_stBizTool.stCuaLease, i64Now, pcReason, &bEmit,
                                            &u64DelayMs);
    stSnap = g_stBizTool.stCuaLease;
  }
  dm_mutex_unlock(&g_stBizTool.stLock);
  if (DM_TRUE == bEmit)
  {
    const char *pcTag = (BF_TOOL_E_HUMAN_PREEMPTED_EXIT == iRc) ? "HUMAN_PREEMPTED_EXIT" : pcReason;
    bf__tool_cua_sm_emit_border(&stSnap, u64DelayMs, pcTag);
  }
  return iRc;
}
