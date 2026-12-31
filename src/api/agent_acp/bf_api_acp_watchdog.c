/**
 ******************************************************************************
 * @file    bf_api_acp_watchdog.c
 * @brief   BF-620 R3 单热槽静默看门狗、配额/限流/鉴权快败分类器、错误码归类与
 *          纯 C reset_at_ms / retry_after 解析。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.watchdog"

#include "bf_api_acp_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "svc/push/bf_svc_push.h"

#include "common/bf_dfx_log.h"

#include <stdio.h>
#include <string.h>

#define BF_ACP_WATCHDOG_DEF_SILENCE_MS 600000u

/* ======================== 纯 C ISO-8601 / retry_after 时间解析 ======================== */

static bool_t bf_acp__wd_is_digit(dm_in char cCh)
{
  return ((cCh >= '0') && (cCh <= '9')) ? DM_TRUE : DM_FALSE;
}

static bool_t bf_acp__wd_parse_digits(dm_in const char *pcS, dm_in uint32 u32Cnt, dm_out int *piOut)
{
  int iVal = 0;
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (DM_FALSE == bf_acp__wd_is_digit(pcS[u32I]))
    {
      return DM_FALSE;
    }
    iVal = iVal * 10 + (int)(pcS[u32I] - '0');
  }
  *piOut = iVal;
  return DM_TRUE;
}

static bool_t bf_acp__wd_parse_iso8601_utc(dm_in const char *pcStr, dm_out int64 *pi64UtcMsOut)
{
  const char *pcP = pcStr;
  if ((NULL == pcStr) || (NULL == pi64UtcMsOut))
  {
    return DM_FALSE;
  }
  while ('\0' != *pcP)
  {
    int iY = 0, iMon = 0, iD = 0, iH = 0, iMin = 0, iS = 0;
    if ((DM_TRUE == bf_acp__wd_parse_digits(pcP, 4u, &iY)) && ('-' == pcP[4]) &&
        (DM_TRUE == bf_acp__wd_parse_digits(pcP + 5, 2u, &iMon)) && ('-' == pcP[7]) &&
        (DM_TRUE == bf_acp__wd_parse_digits(pcP + 8, 2u, &iD)) &&
        (('T' == pcP[10]) || ('t' == pcP[10]) || (' ' == pcP[10])) &&
        (DM_TRUE == bf_acp__wd_parse_digits(pcP + 11, 2u, &iH)) && (':' == pcP[13]) &&
        (DM_TRUE == bf_acp__wd_parse_digits(pcP + 14, 2u, &iMin)) && (':' == pcP[16]) &&
        (DM_TRUE == bf_acp__wd_parse_digits(pcP + 17, 2u, &iS)))
    {
      if ((iY >= 1970) && (iMon >= 1) && (iMon <= 12) && (iD >= 1) && (iD <= 31) && (iH >= 0) &&
          (iH <= 23) && (iMin >= 0) && (iMin <= 59) && (iS >= 0) && (iS <= 60))
      {
        int64 i64Y = (int64)iY - ((iMon <= 2) ? 1 : 0);
        int64 i64Era = (i64Y >= 0 ? i64Y : i64Y - 399) / 400;
        uint64 u64Yoe = (uint64)(i64Y - i64Era * 400);
        uint64 u64Doy =
            (153ull * (uint64)(iMon + ((iMon > 2) ? -3 : 9)) + 2ull) / 5ull + (uint64)iD - 1ull;
        uint64 u64Doe = u64Yoe * 365ull + u64Yoe / 4ull - u64Yoe / 100ull + u64Doy;
        int64 i64Days = i64Era * 146097LL + (int64)u64Doe - 719468LL;
        int64 i64Sec = i64Days * 86400LL + (int64)iH * 3600LL + (int64)iMin * 60LL + (int64)iS;
        *pi64UtcMsOut = i64Sec * 1000LL;
        return DM_TRUE;
      }
    }
    pcP++;
  }
  return DM_FALSE;
}

static bool_t bf_acp__wd_parse_u64_after(dm_in const char *pcPos, dm_out uint64 *pu64Out,
                                         dm_out const char **ppcEndOpt)
{
  const char *pcP = pcPos;
  uint64 u64V = 0u;
  uint32 u32Digits = 0u;

  while (('\0' != *pcP) && (DM_FALSE == bf_acp__wd_is_digit(*pcP)) && ((size_t)(pcP - pcPos) < 24u))
  {
    pcP++;
  }
  while ((DM_TRUE == bf_acp__wd_is_digit(*pcP)) && (u32Digits < 18u))
  {
    u64V = u64V * 10ull + (uint64)(*pcP - '0');
    pcP++;
    u32Digits++;
  }
  if (0u == u32Digits)
  {
    return DM_FALSE;
  }
  *pu64Out = u64V;
  if (NULL != ppcEndOpt)
  {
    *ppcEndOpt = pcP;
  }
  return DM_TRUE;
}

static uint32 bf_acp__wd_clamp_sec(dm_in uint64 u64Sec, dm_in uint32 u32MinSec,
                                   dm_in uint32 u32MaxSec)
{
  if (u64Sec < (uint64)u32MinSec)
  {
    return u32MinSec;
  }
  if (u64Sec > (uint64)u32MaxSec)
  {
    return u32MaxSec;
  }
  return (uint32)u64Sec;
}

static bool_t bf_acp__wd_try_retry_after(dm_in const char *pcErrMsg, dm_in uint32 u32MinSec,
                                         dm_in uint32 u32MaxSec, dm_in int64 i64NowUtcMs,
                                         dm_io bf_acp_fatal_err_st *pstOut)
{
  static const char *const s_apcRelKeys[] = {"retry after", "retry-after", "retry_after",
                                             "try again in", "reset in"};
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcRelKeys); u32I++)
  {
    const char *pcPos = bf_find_ci(pcErrMsg, s_apcRelKeys[u32I]);
    uint64 u64N = 0u;
    uint64 u64Sec = 0u;
    const char *pcEnd = NULL;
    if (NULL == pcPos)
    {
      continue;
    }
    if (DM_TRUE != bf_acp__wd_parse_u64_after(pcPos + strlen(s_apcRelKeys[u32I]), &u64N, &pcEnd))
    {
      continue;
    }
    u64Sec = u64N;
    while (' ' == *pcEnd)
    {
      pcEnd++;
    }
    if ('h' == bf_ascii_lower(*pcEnd))
    {
      uint64 u64M = 0u;
      u64Sec = u64N * 3600ull;
      if ((DM_TRUE == bf_acp__wd_parse_u64_after(pcEnd + 1, &u64M, NULL)) && (u64M < 60ull))
      {
        u64Sec += u64M * 60ull;
      }
    }
    else if ('m' == bf_ascii_lower(*pcEnd))
    {
      u64Sec = u64N * 60ull;
    }
    pstOut->u32CooldownSec = bf_acp__wd_clamp_sec(u64Sec, u32MinSec, u32MaxSec);
    pstOut->i64ResetAtUtcMs = i64NowUtcMs + (int64)pstOut->u32CooldownSec * 1000LL;
    bf_acp__copy_str(pstOut->acTtlSource, sizeof(pstOut->acTtlSource), "retry_after");
    return DM_TRUE;
  }
  return DM_FALSE;
}

static void bf_acp__wd_resolve_ttl(dm_in const char *pcErrMsg, dm_in int64 i64NowUtcMs,
                                   dm_io bf_acp_fatal_err_st *pstOut)
{
  bf_cluster_cooldown_cfg_st stCfg;
  uint32 u32MinSec = 10u;
  uint32 u32MaxSec = 86400u;
  uint32 u32DefSec = 1800u;
  const char *pcPos = NULL;
  int64 i64ResetMs = 0;

  memset(&stCfg, 0, sizeof(stCfg));
  bf_cluster_cooldown_get_cfg(&stCfg);
  if (stCfg.u32MaxTtlSec > 0u)
  {
    u32MaxSec = stCfg.u32MaxTtlSec;
  }
  if (stCfg.u32MinTtlMs > 0u)
  {
    u32MinSec = (stCfg.u32MinTtlMs + 999u) / 1000u;
    if (0u == u32MinSec)
    {
      u32MinSec = 1u;
    }
  }
  if (0 == strcmp(pstOut->acErrCode, "RATE_LIMIT_HARD"))
  {
    u32DefSec = (stCfg.u32RateLimitTtlSec > 0u) ? stCfg.u32RateLimitTtlSec : 300u;
  }
  else if (0 == strcmp(pstOut->acErrCode, "AUTH_REQUIRED"))
  {
    u32DefSec = (stCfg.u32AuthTtlSec > 0u) ? stCfg.u32AuthTtlSec : 1800u;
  }
  else
  {
    u32DefSec = (stCfg.u32QuotaTtlSec > 0u) ? stCfg.u32QuotaTtlSec : 1800u;
  }
  if (i64NowUtcMs <= 0)
  {
    i64NowUtcMs = bf_now_utc_ms();
  }

  /* 优先级 1：reset_at_ms / x-ratelimit-reset / ISO-8601 resets at */
  if (NULL != (pcPos = bf_find_ci(pcErrMsg, "reset_at_ms")))
  {
    uint64 u64Val = 0u;
    if ((DM_TRUE == bf_acp__wd_parse_u64_after(pcPos + 11, &u64Val, NULL)) &&
        ((int64)u64Val > i64NowUtcMs))
    {
      i64ResetMs = (int64)u64Val;
    }
  }
  else if (NULL != (pcPos = bf_find_ci(pcErrMsg, "x-ratelimit-reset")))
  {
    uint64 u64Val = 0u;
    if (DM_TRUE == bf_acp__wd_parse_u64_after(pcPos + 17, &u64Val, NULL))
    {
      int64 i64Cand = (u64Val < 100000000000ull) ? ((int64)u64Val * 1000LL) : (int64)u64Val;
      if (i64Cand > i64NowUtcMs)
      {
        i64ResetMs = i64Cand;
      }
    }
  }
  else
  {
    static const char *const s_apcResetKeys[] = {"resets at", "reset_at", "quotaresettime",
                                                 "resets_at"};
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcResetKeys); u32I++)
    {
      pcPos = bf_find_ci(pcErrMsg, s_apcResetKeys[u32I]);
      if ((NULL != pcPos) && (DM_TRUE == bf_acp__wd_parse_iso8601_utc(pcPos, &i64ResetMs)) &&
          (i64ResetMs > i64NowUtcMs))
      {
        break;
      }
      i64ResetMs = 0;
    }
  }
  if (i64ResetMs > i64NowUtcMs)
  {
    uint64 u64Sec = (uint64)((i64ResetMs - i64NowUtcMs + 5000LL) / 1000LL);
    pstOut->u32CooldownSec = bf_acp__wd_clamp_sec(u64Sec, u32MinSec, u32MaxSec);
    pstOut->i64ResetAtUtcMs = i64ResetMs;
    bf_acp__copy_str(pstOut->acTtlSource, sizeof(pstOut->acTtlSource), "reset_at");
    return;
  }

  /* 优先级 2：retry_after / try again in / reset in */
  if (DM_TRUE == bf_acp__wd_try_retry_after(pcErrMsg, u32MinSec, u32MaxSec, i64NowUtcMs, pstOut))
  {
    return;
  }

  /* 优先级 3：配置默认有限 TTL */
  pstOut->u32CooldownSec = bf_acp__wd_clamp_sec((uint64)u32DefSec, u32MinSec, u32MaxSec);
  pstOut->i64ResetAtUtcMs = i64NowUtcMs + (int64)pstOut->u32CooldownSec * 1000LL;
  bf_acp__copy_str(pstOut->acTtlSource, sizeof(pstOut->acTtlSource), "default_ttl");
}

bool_t bf_acp__watchdog_classify_fatal(dm_in const char *pcErrMsg, dm_in int64 i64NowUtcMs,
                                       dm_out bf_acp_fatal_err_st *pstOut)
{
  static const char *const s_apcQuota[] = {
      "resource_exhausted", "insufficient_quota",
      "quota exceeded",     "quota_exceeded",
      "out of quota",       "usage_limit",
      "usage limit",        "credit balance",
      "out of credits",     "exceeded your current quota",
      "billing hard limit", "plan limit reached",
  };
  static const char *const s_apcRate[] = {
      "429",
      "too many requests",
      "rate_limit_exceeded",
      "rate limit exceeded",
      "overloaded_error",
      "capacity exhausted",
  };
  static const char *const s_apcAuth[] = {
      "401",
      "unauthenticated",
      "invalid_api_key",
      "invalid api key",
      "authentication_error",
      "token expired",
      "login required",
      "not logged in",
      "unauthorized",
  };
  size_t uLen = 0u;
  uint32 u32I = 0u;

  if (NULL != pstOut)
  {
    memset(pstOut, 0, sizeof(*pstOut));
  }
  if ((NULL == pcErrMsg) || ('\0' == pcErrMsg[0]) || (NULL == pstOut))
  {
    return DM_FALSE;
  }
  uLen = strlen(pcErrMsg);

  if (DM_TRUE == bf_mem_contains_ci(pcErrMsg, uLen, "turn_silence_timeout"))
  {
    pstOut->bFatal = DM_TRUE;
    pstOut->bMarkCooldown = DM_FALSE;
    bf_acp__copy_str(pstOut->acErrCode, sizeof(pstOut->acErrCode), "TURN_SILENCE_TIMEOUT");
    return DM_TRUE;
  }
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcQuota); u32I++)
  {
    if (DM_TRUE == bf_mem_contains_ci(pcErrMsg, uLen, s_apcQuota[u32I]))
    {
      pstOut->bFatal = DM_TRUE;
      pstOut->bMarkCooldown = DM_TRUE;
      bf_acp__copy_str(pstOut->acErrCode, sizeof(pstOut->acErrCode), "QUOTA_EXHAUSTED");
      bf_acp__wd_resolve_ttl(pcErrMsg, i64NowUtcMs, pstOut);
      return DM_TRUE;
    }
  }
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcRate); u32I++)
  {
    if (DM_TRUE == bf_mem_contains_ci(pcErrMsg, uLen, s_apcRate[u32I]))
    {
      pstOut->bFatal = DM_TRUE;
      pstOut->bMarkCooldown = DM_TRUE;
      bf_acp__copy_str(pstOut->acErrCode, sizeof(pstOut->acErrCode), "RATE_LIMIT_HARD");
      bf_acp__wd_resolve_ttl(pcErrMsg, i64NowUtcMs, pstOut);
      return DM_TRUE;
    }
  }
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcAuth); u32I++)
  {
    if (DM_TRUE == bf_mem_contains_ci(pcErrMsg, uLen, s_apcAuth[u32I]))
    {
      pstOut->bFatal = DM_TRUE;
      pstOut->bMarkCooldown = DM_TRUE;
      bf_acp__copy_str(pstOut->acErrCode, sizeof(pstOut->acErrCode), "AUTH_REQUIRED");
      bf_acp__wd_resolve_ttl(pcErrMsg, i64NowUtcMs, pstOut);
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

const char *bf_acp__classify_err_code(dm_in const char *pcErrMsg)
{
  bf_acp_fatal_err_st stFat;

  if ((NULL == pcErrMsg) || ('\0' == pcErrMsg[0]))
  {
    return "ACP_TURN_ERROR";
  }
  if (DM_TRUE == bf_contains_ci(pcErrMsg, "BF_ACCT_E_BUDGET_BLOCKED"))
  {
    return "BF_ACCT_E_BUDGET_BLOCKED";
  }
  if ((DM_TRUE == bf_contains_ci(pcErrMsg, "executable not found")) ||
      (DM_TRUE == bf_contains_ci(pcErrMsg, "BIN_MISSING")))
  {
    return "CLI_NOT_FOUND";
  }
  if (DM_TRUE == bf_acp__watchdog_classify_fatal(pcErrMsg, 0, &stFat))
  {
    if (0 == strcmp(stFat.acErrCode, "TURN_SILENCE_TIMEOUT"))
    {
      return "TURN_SILENCE_TIMEOUT";
    }
    if (0 == strcmp(stFat.acErrCode, "QUOTA_EXHAUSTED"))
    {
      return "QUOTA_EXHAUSTED";
    }
    if (0 == strcmp(stFat.acErrCode, "RATE_LIMIT_HARD"))
    {
      return "RATE_LIMIT_HARD";
    }
    return "AUTH_REQUIRED";
  }
  if ((DM_TRUE == bf_contains_ci(pcErrMsg, "auth")) ||
      (DM_TRUE == bf_contains_ci(pcErrMsg, "login")) ||
      (DM_TRUE == bf_contains_ci(pcErrMsg, "401")))
  {
    return "AUTH_REQUIRED";
  }
  if ((DM_TRUE == bf_contains_ci(pcErrMsg, "exited")) ||
      (DM_TRUE == bf_contains_ci(pcErrMsg, "disconnect")) ||
      (DM_TRUE == bf_contains_ci(pcErrMsg, "pipe")) ||
      (DM_TRUE == bf_contains_ci(pcErrMsg, "closed")))
  {
    return "DISCONNECTED";
  }
  return "ACP_TURN_ERROR";
}

/* ======================== 单热槽看门狗与快败终结 ======================== */

static void bf_acp__wd_reset_slot_routes_and_async(dm_io bf_acp_slot_st *pstSlot)
{
  if (NULL == pstSlot)
  {
    return;
  }
  pstSlot->u32PromptRouteCount = 0u;
  memset(pstSlot->astPromptRoutes, 0, sizeof(pstSlot->astPromptRoutes));
  pstSlot->u64HeldAsyncPromptReqID = 0u;
  bf_acp__async_reset_slot(pstSlot);
}

bool_t bf_acp__watchdog_tick_runner(dm_io bf_acp_turn_runner_st *pstRun, dm_in uint64 u64NowMonoMs)
{
  uint32 u32TimeoutMs = 0u;
  uint64 u64LastAct = 0u;
  uint64 u64SilentMs = 0u;
  uint32 u32SlotID = 0u;
  int64 i64BotID = 0;
  int64 i64TurnID = 0;
  bf_acp_slot_st *pstSlot = NULL;
  char acErr[256];

  if ((NULL == pstRun) || (DM_TRUE != pstRun->bUsed) || (DM_TRUE == pstRun->bFinished) ||
      (DM_TRUE == pstRun->bWatchdogTripped))
  {
    return DM_FALSE;
  }
  /* R3-2 免误杀守卫：跨窗抢话栅栏 & 4D 更新在途挂起均由各自专用超时兜底 */
  if ((DM_TRUE == pstRun->bWaitCancelSettle) || (DM_TRUE == pstRun->bWaitUpdaterSettle))
  {
    return DM_FALSE;
  }

  u32TimeoutMs = (g_stAcpMgr.stCfg.u32TurnSilenceTimeoutMs > 0u)
                     ? g_stAcpMgr.stCfg.u32TurnSilenceTimeoutMs
                     : BF_ACP_WATCHDOG_DEF_SILENCE_MS;
  u64LastAct = pstRun->u64LastProgressMonoMs;
  if (pstRun->u32SlotID > 0u)
  {
    pstSlot = bf_acp__slot_by_id(pstRun->u32SlotID);
    if ((NULL != pstSlot) && (pstSlot->u64LastRxMonoMs > u64LastAct))
    {
      u64LastAct = pstSlot->u64LastRxMonoMs;
    }
  }
  if ((0u == u64LastAct) || (u64NowMonoMs <= u64LastAct))
  {
    return DM_FALSE;
  }
  u64SilentMs = u64NowMonoMs - u64LastAct;
  if (u64SilentMs < (uint64)u32TimeoutMs)
  {
    return DM_FALSE;
  }

  pstRun->bWatchdogTripped = DM_TRUE;
  u32SlotID = pstRun->u32SlotID;
  i64BotID = pstRun->i64BotID;
  i64TurnID = pstRun->i64TurnID;
  (void)snprintf(acErr, sizeof(acErr),
                 "[TURN_SILENCE_TIMEOUT] no stream/tool activity for %us in phase=%s "
                 "(vendor=%s, dev=%s)",
                 (unsigned)(u64SilentMs / 1000ull),
                 ('\0' != pstRun->acCurPhase[0]) ? pstRun->acCurPhase : "starting",
                 ('\0' != pstRun->acVendor[0]) ? pstRun->acVendor : "agy",
                 ('\0' != pstRun->acDeviceID[0]) ? pstRun->acDeviceID : "local");
  BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "SILENCE_WATCHDOG_TRIP",
                                .i64BotID = i64BotID,
                                .i64TurnID = i64TurnID,
                                .u32SlotID = u32SlotID,
                                .i64Ms = (int64)u64SilentMs}),
              NULL);

  /* R3-2: 禁止抢话续跑；清空单槽 FIFO 与 held req，保留 native_sess_id */
  bf_acp_clear_preempt_resume(i64BotID);
  if (NULL != pstSlot)
  {
    bf_acp__wd_reset_slot_routes_and_async(pstSlot);
  }
  bf_acp__runner_finish_ex(pstRun, DM_TRUE, DM_FALSE, acErr, "{}");
  if (u32SlotID > 0u)
  {
    (void)bf_acp_cancel_turn(u32SlotID, i64TurnID);
  }
  return DM_TRUE;
}

void bf_acp__watchdog_emit_remote_finish(dm_in const char *pcOriginDev, dm_in int64 i64OriginTurnID,
                                         dm_in int64 i64OriginConvID, dm_in int64 i64OriginBotID,
                                         dm_in const char *pcExecDev, dm_in const char *pcVendor,
                                         dm_in const char *pcStatus, dm_in const char *pcReply,
                                         dm_in const char *pcThinking, dm_in int64 i64ThinkingMs,
                                         dm_in const char *pcUsageJson,
                                         dm_in const char *pcErrMsgOpt)
{
  bf_cluster_rturn_finish_in_st stRf;
  bf_acp_fatal_err_st stFat;
  bool_t bErr = ((NULL != pcStatus) && (0 == strcmp(pcStatus, "error"))) ? DM_TRUE : DM_FALSE;
  bool_t bDone = ((NULL != pcStatus) && (0 == strcmp(pcStatus, "done"))) ? DM_TRUE : DM_FALSE;

  memset(&stRf, 0, sizeof(stRf));
  memset(&stFat, 0, sizeof(stFat));
  stRf.pcOriginDeviceID = pcOriginDev;
  stRf.i64OriginTurnID = i64OriginTurnID;
  stRf.i64OriginConvID = i64OriginConvID;
  stRf.i64OriginBotID = i64OriginBotID;
  stRf.pcStatus = pcStatus;
  stRf.pcReplyText = (NULL != pcReply) ? pcReply : "";
  stRf.pcThinkingText = (NULL != pcThinking) ? pcThinking : "";
  stRf.i64ThinkingMs = i64ThinkingMs;
  stRf.pcUsageJson = (NULL != pcUsageJson) ? pcUsageJson : "{}";
  stRf.pcExecDeviceID = pcExecDev;
  stRf.pcVendor = pcVendor;

  if ((DM_TRUE == bDone) && (NULL != pcExecDev) && ('\0' != pcExecDev[0]) && (NULL != pcVendor) &&
      ('\0' != pcVendor[0]))
  {
    (void)bf_cluster_cooldown_clear(pcExecDev, pcVendor);
  }
  else if ((DM_TRUE == bErr) &&
           (DM_TRUE == bf_acp__watchdog_classify_fatal(pcErrMsgOpt, bf_now_utc_ms(), &stFat)))
  {
    stRf.pcErrCode = stFat.acErrCode;
    if (DM_TRUE == stFat.bMarkCooldown)
    {
      stRf.u32CooldownSec = stFat.u32CooldownSec;
      stRf.i64CooldownResetAtMs = stFat.i64ResetAtUtcMs;
      stRf.pcTtlSource = stFat.acTtlSource;
      if ((NULL != pcExecDev) && ('\0' != pcExecDev[0]) && (NULL != pcVendor) &&
          ('\0' != pcVendor[0]))
      {
        bf_cluster_cooldown_mark(pcExecDev, pcVendor, stFat.acErrCode, pcErrMsgOpt,
                                 stFat.u32CooldownSec * 1000u, stFat.i64ResetAtUtcMs,
                                 stFat.acTtlSource);
      }
    }
  }
  else if ((DM_TRUE == bErr) && (NULL != pcErrMsgOpt) &&
           (DM_TRUE == bf_contains_ci(pcErrMsgOpt, "BF_ACCT_E_BUDGET_BLOCKED")))
  {
    stRf.pcErrCode = "BF_ACCT_E_BUDGET_BLOCKED";
  }
  if (NULL != g_stAcpMgr.stHooks.pfRemoteFinish)
  {
    g_stAcpMgr.stHooks.pfRemoteFinish(&stRf, g_stAcpMgr.stHooks.pvUser);
  }
}

void bf_acp__watchdog_on_turn_finished(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                       dm_in int64 i64TurnID, dm_in const char *pcExecDev,
                                       dm_in const char *pcVendor, dm_in bool_t bIsError,
                                       dm_in bool_t bIsCancelled, dm_in const char *pcErrMsgOpt)
{
  bf_acp_fatal_err_st stFat;

  if ((DM_FALSE == bIsError) && (DM_FALSE == bIsCancelled))
  {
    if ((NULL != pcExecDev) && ('\0' != pcExecDev[0]) && (NULL != pcVendor) &&
        ('\0' != pcVendor[0]))
    {
      (void)bf_cluster_cooldown_clear(pcExecDev, pcVendor);
    }
    return;
  }
  if (DM_TRUE != bIsError)
  {
    return;
  }
  if (DM_TRUE == bf_acp__watchdog_classify_fatal(pcErrMsgOpt, bf_now_utc_ms(), &stFat))
  {
    if ((DM_TRUE == stFat.bMarkCooldown) && (NULL != pcExecDev) && ('\0' != pcExecDev[0]) &&
        (NULL != pcVendor) && ('\0' != pcVendor[0]))
    {
      bf_cluster_cooldown_mark(pcExecDev, pcVendor, stFat.acErrCode, pcErrMsgOpt,
                               stFat.u32CooldownSec * 1000u, stFat.i64ResetAtUtcMs,
                               stFat.acTtlSource);
    }
    (void)bf_task_on_bot_turn_failed(i64ProjID, i64BotID, i64TurnID, stFat.acErrCode,
                                     (NULL != pcErrMsgOpt) ? pcErrMsgOpt : stFat.acErrCode);
  }
}

static void bf_acp__wd_fast_fail_slot(dm_io bf_acp_slot_st *pstSlot,
                                      dm_in const bf_acp_fatal_err_st *pstFat,
                                      dm_in const char *pcDetail)
{
  bf_acp_turn_runner_st *pstRun = NULL;
  uint32 u32SlotID = 0u;
  int64 i64TurnID = 0;
  char acErr[320];

  if ((NULL == pstSlot) || (NULL == pstFat) || (DM_TRUE != pstFat->bFatal))
  {
    return;
  }
  pstRun = bf_acp__runner_find_by_slot(pstSlot->u32SlotID);
  if ((NULL == pstRun) || (DM_TRUE == pstRun->bFinished))
  {
    return;
  }
  u32SlotID = pstSlot->u32SlotID;
  i64TurnID = pstRun->i64TurnID;
  (void)snprintf(acErr, sizeof(acErr), "[%s] %s", pstFat->acErrCode,
                 (NULL != pcDetail) ? pcDetail : pstFat->acErrCode);
  bf_acp_clear_preempt_resume(pstRun->i64BotID);
  bf_acp__wd_reset_slot_routes_and_async(pstSlot);
  bf_acp__runner_finish_ex(pstRun, DM_TRUE, DM_FALSE, acErr, "{}");
  (void)bf_acp_cancel_turn(u32SlotID, i64TurnID);
}

void bf_acp__watchdog_on_slot_notice(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcCode,
                                     dm_in const char *pcText)
{
  bf_acp_fatal_err_st stFat;
  char acCombined[384];

  if (NULL == pstSlot)
  {
    return;
  }
  (void)snprintf(acCombined, sizeof(acCombined), "%s %s", (NULL != pcCode) ? pcCode : "",
                 (NULL != pcText) ? pcText : "");
  if (DM_TRUE == bf_acp__watchdog_classify_fatal(acCombined, bf_now_utc_ms(), &stFat))
  {
    bf_acp__wd_fast_fail_slot(pstSlot, &stFat, acCombined);
  }
}

void bf_acp__watchdog_on_proc_non_json(dm_io bf_acp_proc_st *pstProc, dm_in const char *pcLine)
{
  bf_acp_fatal_err_st stFat;
  bf_acp_slot_st *pstTarget = NULL;
  uint32 u32ActiveCnt = 0u;
  uint32 u32I = 0u;

  if ((NULL == pstProc) || (NULL == pcLine) || ('\0' == pcLine[0]))
  {
    return;
  }
  if (DM_FALSE == bf_acp__watchdog_classify_fatal(pcLine, bf_now_utc_ms(), &stFat))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE == pstS->bUsed) && (pstS->u32ProcID == pstProc->u32ProcID) &&
        (pstS->u32ProcGen == pstProc->u32Gen) && (pstS->u32ActiveTurns > 0u))
    {
      pstTarget = pstS;
      u32ActiveCnt++;
    }
  }
  if ((NULL != pstTarget) && ((DM_FALSE == pstProc->bSharedMux) || (1u == u32ActiveCnt)))
  {
    bf_acp__wd_fast_fail_slot(pstTarget, &stFat, pcLine);
  }
}

/* ======================== BF-646 Layer 3: 共享进程多槽群体静默熔断 ======================== */

static bool_t bf_acp__wd_shared_proc_is_stalled(dm_in const bf_acp_proc_st *pstProc,
                                                dm_in uint64 u64NowMonoMs, dm_in uint32 u32StallMs,
                                                dm_out uint32 *pu32RunnersOut)
{
  uint64 u64ProcRef = 0u;
  uint32 u32Runners = 0u;
  uint32 u32I = 0u;

  *pu32RunnersOut = 0u;
  if ((NULL == pstProc) || (DM_TRUE != pstProc->bUsed) || (DM_TRUE != pstProc->bSharedMux) ||
      (BF_ACP_ST_READY != pstProc->eState))
  {
    return DM_FALSE;
  }
  u64ProcRef =
      (pstProc->u64LastRxMonoMs > 0u) ? pstProc->u64LastRxMonoMs : pstProc->u64LastActiveMonoMs;
  if ((0u == u64ProcRef) || (u64NowMonoMs < u64ProcRef) ||
      ((u64NowMonoMs - u64ProcRef) < (uint64)u32StallMs))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_turn_runner_st *pstRun = &g_astAcpRunners[u32I];
    const bf_acp_slot_st *pstSlot = NULL;
    uint64 u64LastAct = 0u;
    if ((DM_TRUE != pstRun->bUsed) || (DM_TRUE == pstRun->bFinished) || (0u == pstRun->u32SlotID) ||
        (DM_TRUE == pstRun->bWaitCancelSettle) || (DM_TRUE == pstRun->bWaitUpdaterSettle))
    {
      continue;
    }
    pstSlot = bf_acp__slot_by_id(pstRun->u32SlotID);
    if ((NULL == pstSlot) || (pstSlot->u32ProcID != pstProc->u32ProcID) ||
        (pstSlot->u32ProcGen != pstProc->u32Gen))
    {
      continue;
    }
    if (DM_TRUE == bf_acp__perm_waits_has_slot(pstSlot->u32SlotID))
    {
      return DM_FALSE;
    }
    {
      bf_push_presence_st stPres;
      memset(&stPres, 0, sizeof(stPres));
      if ((DM_OK == push_presence_get(pstRun->i64BotID, &stPres)) &&
          (BF_BOT_ST_WAITING_USER == stPres.eState))
      {
        return DM_FALSE;
      }
    }
    u32Runners++;
    u64LastAct = pstRun->u64LastProgressMonoMs;
    if (pstSlot->u64LastRxMonoMs > u64LastAct)
    {
      u64LastAct = pstSlot->u64LastRxMonoMs;
    }
    if ((0u == u64LastAct) || (u64NowMonoMs < u64LastAct) ||
        ((u64NowMonoMs - u64LastAct) < (uint64)u32StallMs))
    {
      return DM_FALSE;
    }
    if (DM_TRUE == bf_acp__probe_transcript_progress(pstSlot, &pstRun->u64LastTranscriptSize,
                                                     &pstRun->i64LastTranscriptMtimeMs))
    {
      pstRun->u64LastProgressMonoMs = u64NowMonoMs;
      return DM_FALSE;
    }
  }
  *pu32RunnersOut = u32Runners;
  return (u32Runners >= 2u) ? DM_TRUE : DM_FALSE;
}

void bf_acp__watchdog_tick_shared_procs(dm_in uint64 u64NowMonoMs)
{
  uint32 u32StallMs = (g_stAcpMgr.stCfg.u32SharedProcStallMs > 0u)
                          ? g_stAcpMgr.stCfg.u32SharedProcStallMs
                          : BF_ACP_DEFAULT_SHARED_STALL_MS;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    bf_acp_proc_st *pstProc = &g_stAcpMgr.astProcs[u32I];
    uint32 u32Runners = 0u;
    if (DM_TRUE !=
        bf_acp__wd_shared_proc_is_stalled(pstProc, u64NowMonoMs, u32StallMs, &u32Runners))
    {
      continue;
    }
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "SHARED_PROC_STALL", .i64Ms = (int64)u32StallMs}),
                "proc=%u vendor=%s runners=%u", (unsigned)pstProc->u32ProcID, pstProc->acVendor,
                (unsigned)u32Runners);
    if ((DM_TRUE == pstProc->bRealProc) && (BF_PROC_H_INVALID != pstProc->hProc))
    {
      (void)proc_kill(pstProc->hProc);
    }
    bf_acp__proc_teardown_and_notify(pstProc, -1, 0, DM_TRUE, 0u,
                                     "ACP shared process collective stall");
  }
}
