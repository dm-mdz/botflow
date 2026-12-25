/**
 ******************************************************************************
 * @file    bf_biz_chat_wake_policy.c
 * @brief   B2 对话唤醒策略、分级防乒乓抑制、@mention 解析与 [NO_REPLY] 过滤实现。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.wake"

#include "bf_biz_chat_priv.h"
#include "bf_biz_chat_wake_dedup.h"
#include "biz/task/bf_biz_task.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"

#include <ctype.h>
#include <string.h>

/* ======================== BF-538: 分级防乒乓状态与提审抑制标记 ======================== */

#define BF_CHAT_PAIR_SLOTS 64u
#define BF_CHAT_CHAIN_PROJ_SLOTS 32u
#define BF_CHAT_SUBMIT_MARK_SLOTS 128u
#define BF_CHAT_TASK_STORM_WINDOW_MS 600000LL /* 10 分钟窗口 */
#define BF_CHAT_TASK_STORM_MAX 64u            /* 无人类介入 10 分钟内最多 64 次系统任务自动唤醒 */
#define BF_CHAT_TASK_BURST_WINDOW_MS 60000LL  /* 60 秒突发窗口 */
#define BF_CHAT_TASK_BURST_MAX 24u            /* 无人类介入 60 秒内最多 24 次系统任务自动唤醒 */

static bf_dfx_rl_bucket_st s_stTaskChainLimitRlBkt;

/* ======================== [no-wake] / [NO_REPLY] 与 @mention 文本匹配 ======================== */

static bool_t bf_chat__ascii_ieq_n(dm_in const char *pcStr, dm_in const char *pcLowerLit,
                                   dm_in size_t uLen)
{
  size_t uI = 0u;
  for (uI = 0u; uI < uLen; uI++)
  {
    if ((unsigned char)bf_ascii_lower(pcStr[uI]) != (unsigned char)pcLowerLit[uI])
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static bool_t bf_chat__line_is_blank(dm_in const char *pcStart, dm_in size_t uLen)
{
  size_t uI = 0u;
  for (uI = 0u; uI < uLen; uI++)
  {
    if ((' ' != pcStart[uI]) && ('\t' != pcStart[uI]) && ('\r' != pcStart[uI]))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static bool_t bf_chat__line_is_nowake(dm_in const char *pcStart, dm_in size_t uLen)
{
  const char *const apcBracket[] = {
      "[no-wake]", "[no_wake]", "[nowake]", "[noreply]", "[no-reply]", "[no_reply]",
  };
  const char *const apcBare[] = {
      "no_reply", "no-reply", "noreply", "no_wake", "no-wake",
  };
  size_t uL = 0u;
  size_t uR = uLen;
  size_t uTrim = 0u;
  size_t uI = 0u;
  const char *pcLine = NULL;

  while ((uL < uR) && ((' ' == pcStart[uL]) || ('\t' == pcStart[uL]) || ('\r' == pcStart[uL])))
  {
    uL++;
  }
  while ((uR > uL) &&
         ((' ' == pcStart[uR - 1u]) || ('\t' == pcStart[uR - 1u]) || ('\r' == pcStart[uR - 1u])))
  {
    uR--;
  }
  uTrim = uR - uL;
  if (0u == uTrim)
  {
    return DM_FALSE;
  }
  pcLine = pcStart + uL;

  for (uI = 0u; uI < (sizeof(apcBracket) / sizeof(apcBracket[0])); uI++)
  {
    size_t uTokLen = strlen(apcBracket[uI]);
    if ((uTrim >= uTokLen) && bf_chat__ascii_ieq_n(pcLine, apcBracket[uI], uTokLen) &&
        ((uTrim == uTokLen) || (' ' == pcLine[uTokLen]) || ('\t' == pcLine[uTokLen])))
    {
      return DM_TRUE;
    }
  }
  for (uI = 0u; uI < (sizeof(apcBare) / sizeof(apcBare[0])); uI++)
  {
    size_t uTokLen = strlen(apcBare[uI]);
    if ((uTrim == uTokLen) && bf_chat__ascii_ieq_n(pcLine, apcBare[uI], uTokLen))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bool_t bf_chat_has_nowake_marker(dm_in const char *pcText)
{
  size_t uLen = 0u;
  size_t uPos = 0u;
  size_t uFirstStart = 0u;
  bool_t bFoundFirst = DM_FALSE;
  size_t uScanEnd = 0u;

  if ((NULL == pcText) || ('\0' == pcText[0]))
  {
    return DM_FALSE;
  }
  uLen = strlen(pcText);

  while (uPos < uLen)
  {
    const char *pcNl = (const char *)memchr(pcText + uPos, '\n', uLen - uPos);
    size_t uLineEnd = (NULL != pcNl) ? (size_t)(pcNl - pcText) : uLen;
    size_t uLineLen = uLineEnd - uPos;
    if (!bf_chat__line_is_blank(pcText + uPos, uLineLen))
    {
      if (bf_chat__line_is_nowake(pcText + uPos, uLineLen))
      {
        return DM_TRUE;
      }
      uFirstStart = uPos;
      bFoundFirst = DM_TRUE;
      break;
    }
    if (NULL == pcNl)
    {
      break;
    }
    uPos = uLineEnd + 1u;
  }
  if (!bFoundFirst)
  {
    return DM_FALSE;
  }

  uScanEnd = uLen;
  while (uScanEnd > uFirstStart)
  {
    size_t uLineStart = uScanEnd;
    while ((uLineStart > uFirstStart) && ('\n' != pcText[uLineStart - 1u]))
    {
      uLineStart--;
    }
    if (!bf_chat__line_is_blank(pcText + uLineStart, uScanEnd - uLineStart))
    {
      if (uLineStart == uFirstStart)
      {
        return bf_chat_wake_dedup_has_extra_nowake(pcText);
      }
      return bf_chat__line_is_nowake(pcText + uLineStart, uScanEnd - uLineStart)
                 ? DM_TRUE
                 : bf_chat_wake_dedup_has_extra_nowake(pcText);
    }
    if (uLineStart == uFirstStart)
    {
      break;
    }
    uScanEnd = uLineStart - 1u;
  }
  return bf_chat_wake_dedup_has_extra_nowake(pcText);
}

static bool_t bf_chat__is_mention_boundary(dm_in unsigned char c)
{
  if (('\0' == c) || (' ' == c) || ('\t' == c) || ('\r' == c) || ('\n' == c) || (',' == c) ||
      ('.' == c) || (':' == c) || (';' == c) || ('!' == c) || ('?' == c) || (')' == c) ||
      (']' == c))
  {
    return DM_TRUE;
  }
  if (c >= 0x80u)
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

bool_t bf_chat__text_mentions_bot(dm_in const char *pcText, dm_in const char *pcBotName)
{
  size_t uNameLen = 0u;
  const char *pcCur = pcText;

  if ((NULL == pcText) || (NULL == pcBotName) || ('\0' == pcBotName[0]))
  {
    return DM_FALSE;
  }
  uNameLen = strlen(pcBotName);

  while (NULL != (pcCur = strchr(pcCur, '@')))
  {
    const char *pcAfter = pcCur + 1;
    bool_t bPrefixOk = DM_TRUE;
    if (pcCur > pcText)
    {
      unsigned char ucPrev = (unsigned char)*(pcCur - 1);
      if (isalnum((int)ucPrev) || ('_' == ucPrev) || ('.' == ucPrev))
      {
        bPrefixOk = DM_FALSE;
      }
    }
    if (bPrefixOk && (0 == strncmp(pcAfter, pcBotName, uNameLen)) &&
        bf_chat__is_mention_boundary((unsigned char)pcAfter[uNameLen]))
    {
      if (('.' == pcAfter[uNameLen]) && isalnum((int)(unsigned char)pcAfter[uNameLen + 1u]))
      {
        pcCur++;
        continue;
      }
      return DM_TRUE;
    }
    pcCur++;
  }
  return DM_FALSE;
}

typedef struct bf_chat_pair_ent
{
  bool_t bUsed;
  int64 i64ProjID;
  int64 i64BotLo;
  int64 i64BotHi;
  uint32 u32Rounds;
  int64 i64UpdatedMs;
} bf_chat_pair_ent_st;

typedef struct bf_chat_proj_chain_ent
{
  bool_t bUsed;
  int64 i64ProjID;
  uint32 u32Depth;
  uint32 u32Count;
  int64 i64StormWinStartMs;
  uint32 u32StormCount;
  int64 i64BurstWinStartMs;
  uint32 u32BurstCount;
} bf_chat_proj_chain_ent_st;

typedef struct bf_chat_sent_mark
{
  int64 i64BotID;
  int64 i64ConvID;
} bf_chat_sent_mark_st;

static dm_mutex_t g_stCollabMu;
static bool_t g_bCollabMuInited = DM_FALSE;
static bf_chat_pair_ent_st g_astPairState[BF_CHAT_PAIR_SLOTS];
static bf_chat_proj_chain_ent_st g_astProjChain[BF_CHAT_CHAIN_PROJ_SLOTS];
static int64 g_ai64SubmittedBots[BF_CHAT_SUBMIT_MARK_SLOTS];
static bf_chat_sent_mark_st g_astSentMarks[BF_CHAT_SUBMIT_MARK_SLOTS];

void bf_chat__collab_init_state(void)
{
  if (DM_TRUE == g_bCollabMuInited)
  {
    dm_mutex_destroy(&g_stCollabMu);
    g_bCollabMuInited = DM_FALSE;
  }
  memset(g_astPairState, 0, sizeof(g_astPairState));
  memset(g_astProjChain, 0, sizeof(g_astProjChain));
  memset(g_ai64SubmittedBots, 0, sizeof(g_ai64SubmittedBots));
  memset(g_astSentMarks, 0, sizeof(g_astSentMarks));
  if (0 == dm_mutex_init(&g_stCollabMu))
  {
    g_bCollabMuInited = DM_TRUE;
  }
  bf_chat_wake_dedup_init();
}

void bf_chat__collab_reset_state(void)
{
  if (DM_TRUE == g_bCollabMuInited)
  {
    dm_mutex_lock(&g_stCollabMu);
  }
  memset(g_astPairState, 0, sizeof(g_astPairState));
  memset(g_astProjChain, 0, sizeof(g_astProjChain));
  memset(g_ai64SubmittedBots, 0, sizeof(g_ai64SubmittedBots));
  memset(g_astSentMarks, 0, sizeof(g_astSentMarks));
  if (DM_TRUE == g_bCollabMuInited)
  {
    dm_mutex_unlock(&g_stCollabMu);
    dm_mutex_destroy(&g_stCollabMu);
    g_bCollabMuInited = DM_FALSE;
  }
  bf_chat_wake_dedup_fini();
}

bool_t bf_chat__is_task_chain_msg(dm_in const char *pcSenderType, dm_in const char *pcBodyText)
{
  if ((NULL == pcSenderType) || (0 != strcmp(pcSenderType, "system")) || (NULL == pcBodyText))
  {
    return DM_FALSE;
  }
  return ((0 == strncmp(pcBodyText, "[任务派发 #", strlen("[任务派发 #"))) ||
          (0 == strncmp(pcBodyText, "[任务提审 #", strlen("[任务提审 #"))) ||
          (0 == strncmp(pcBodyText, "[任务驳回 #", strlen("[任务驳回 #"))) ||
          (0 == strncmp(pcBodyText, "[批次提审汇总 #", strlen("[批次提审汇总 #"))) ||
          (0 == strncmp(pcBodyText, "[批次完成 #", strlen("[批次完成 #"))) ||
          (0 == strncmp(pcBodyText, "[并行批次 #", strlen("[并行批次 #"))) ||
          (0 == strncmp(pcBodyText, "[决策 #", strlen("[决策 #"))) ||
          (0 == strncmp(pcBodyText, "[任务完成 #", strlen("[任务完成 #"))))
             ? DM_TRUE
             : DM_FALSE;
}

int bf_chat__collab_step_task_chain(dm_in int64 i64ProjID, dm_in int64 i64NowMs,
                                    dm_out uint32 *pu32DepthOut, dm_out uint32 *pu32CountOut)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;
  bf_chat_proj_chain_ent_st *pstEnt = NULL;
  int64 i64Now = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();
  uint32 u32LogDepth = 0u;
  uint32 u32LogCount = 0u;
  uint32 u32LogStorm = 0u;
  uint32 u32LogBurst = 0u;
  int iRc = DM_OK;

  if (i64ProjID <= 0)
  {
    return DM_OK;
  }
  if (DM_TRUE == g_bCollabMuInited)
  {
    dm_mutex_lock(&g_stCollabMu);
  }
  for (u32I = 0u; u32I < BF_CHAT_CHAIN_PROJ_SLOTS; u32I++)
  {
    if ((DM_TRUE == g_astProjChain[u32I].bUsed) && (g_astProjChain[u32I].i64ProjID == i64ProjID))
    {
      pstEnt = &g_astProjChain[u32I];
      break;
    }
    if ((DM_FALSE == g_astProjChain[u32I].bUsed) && (i32Free < 0))
    {
      i32Free = (int32)u32I;
    }
  }
  if ((NULL == pstEnt) && (i32Free >= 0))
  {
    pstEnt = &g_astProjChain[i32Free];
    memset(pstEnt, 0, sizeof(*pstEnt));
    pstEnt->bUsed = DM_TRUE;
    pstEnt->i64ProjID = i64ProjID;
    pstEnt->i64StormWinStartMs = i64Now;
    pstEnt->i64BurstWinStartMs = i64Now;
  }
  if (NULL != pstEnt)
  {
    if ((0 == pstEnt->i64StormWinStartMs) ||
        ((i64Now - pstEnt->i64StormWinStartMs) >= BF_CHAT_TASK_STORM_WINDOW_MS))
    {
      pstEnt->i64StormWinStartMs = i64Now;
      pstEnt->u32StormCount = 0u;
    }
    if ((0 == pstEnt->i64BurstWinStartMs) ||
        ((i64Now - pstEnt->i64BurstWinStartMs) >= BF_CHAT_TASK_BURST_WINDOW_MS))
    {
      pstEnt->i64BurstWinStartMs = i64Now;
      pstEnt->u32BurstCount = 0u;
    }
    if (((pstEnt->u32Depth + 1u) > BF_CHAT_TASK_CHAIN_DEPTH_MAX) ||
        ((pstEnt->u32Count + 1u) > BF_CHAT_TASK_CHAIN_COUNT_MAX) ||
        ((pstEnt->u32StormCount + 1u) > BF_CHAT_TASK_STORM_MAX) ||
        ((pstEnt->u32BurstCount + 1u) > BF_CHAT_TASK_BURST_MAX))
    {
      u32LogDepth = pstEnt->u32Depth;
      u32LogCount = pstEnt->u32Count;
      u32LogStorm = pstEnt->u32StormCount;
      u32LogBurst = pstEnt->u32BurstCount;
      iRc = BF_CHAT_E_PINGPONG_LIMIT;
    }
    else
    {
      pstEnt->u32Depth++;
      pstEnt->u32Count++;
      pstEnt->u32StormCount++;
      pstEnt->u32BurstCount++;
      if (NULL != pu32DepthOut)
      {
        *pu32DepthOut = pstEnt->u32Depth;
      }
      if (NULL != pu32CountOut)
      {
        *pu32CountOut = pstEnt->u32Count;
      }
    }
  }
  if (DM_TRUE == g_bCollabMuInited)
  {
    dm_mutex_unlock(&g_stCollabMu);
  }
  if (BF_CHAT_E_PINGPONG_LIMIT == iRc)
  {
    bf_dfx_ctx_st stDfx = {.pcOp = "TASK_CHAIN_LIMIT", .i32Rc = iRc};
    BF_DFX_WARN_RL(
        &s_stTaskChainLimitRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
        "proj=%lld depth=%u/%u count=%u/%u storm10m=%u/%u burst60s=%u/%u", (long long)i64ProjID,
        (unsigned)u32LogDepth, (unsigned)BF_CHAT_TASK_CHAIN_DEPTH_MAX, (unsigned)u32LogCount,
        (unsigned)BF_CHAT_TASK_CHAIN_COUNT_MAX, (unsigned)u32LogStorm,
        (unsigned)BF_CHAT_TASK_STORM_MAX, (unsigned)u32LogBurst, (unsigned)BF_CHAT_TASK_BURST_MAX);
  }
  return iRc;
}

bool_t bf_chat__collab_pair_exceeded_at(dm_in int64 i64ProjID, dm_in int64 i64BotA,
                                        dm_in int64 i64BotB, dm_in int64 i64NowMs)
{
  int64 i64Lo = (i64BotA < i64BotB) ? i64BotA : i64BotB;
  int64 i64Hi = (i64BotA < i64BotB) ? i64BotB : i64BotA;
  uint32 u32I = 0u;
  bool_t bHit = DM_FALSE;

  if ((i64Lo <= 0) || (i64Hi <= 0) || (i64Lo == i64Hi))
    return DM_FALSE;
  if (DM_TRUE == g_bCollabMuInited)
    dm_mutex_lock(&g_stCollabMu);
  for (u32I = 0u; u32I < BF_CHAT_PAIR_SLOTS; u32I++)
  {
    bf_chat_pair_ent_st *pstE = &g_astPairState[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64ProjID == i64ProjID) && (pstE->i64BotLo == i64Lo) &&
        (pstE->i64BotHi == i64Hi))
    {
      int64 i64Elapsed = i64NowMs - pstE->i64UpdatedMs;
      if ((pstE->i64UpdatedMs > 0) && (i64Elapsed >= BF_CHAT_PAIR_PINGPONG_TTL_MS))
      {
        memset(pstE, 0, sizeof(*pstE));
        break;
      }
      if ((pstE->i64UpdatedMs > 0) && (i64Elapsed <= -BF_CHAT_PAIR_PINGPONG_TTL_MS))
        pstE->i64UpdatedMs = i64NowMs;
      if ((pstE->u32Rounds + 1u) >= BF_CHAT_PAIR_PINGPONG_MAX)
        bHit = DM_TRUE;
      break;
    }
  }
  if (DM_TRUE == g_bCollabMuInited)
    dm_mutex_unlock(&g_stCollabMu);
  return bHit;
}

bool_t bf_chat__collab_pair_exceeded(dm_in int64 i64ProjID, dm_in int64 i64BotA,
                                     dm_in int64 i64BotB)
{
  return bf_chat__collab_pair_exceeded_at(i64ProjID, i64BotA, i64BotB, bf_now_utc_ms());
}

void bf_chat__collab_pair_bump(dm_in int64 i64ProjID, dm_in int64 i64BotA, dm_in int64 i64BotB,
                               dm_in int64 i64NowMs)
{
  int64 i64Lo = (i64BotA < i64BotB) ? i64BotA : i64BotB;
  int64 i64Hi = (i64BotA < i64BotB) ? i64BotB : i64BotA;
  uint32 u32I = 0u;
  uint32 u32Victim = 0u;
  int64 i64Oldest = INT64_MAX;
  int32 i32Slot = -1;

  if ((i64Lo <= 0) || (i64Hi <= 0) || (i64Lo == i64Hi))
  {
    return;
  }
  if (DM_TRUE == g_bCollabMuInited)
  {
    dm_mutex_lock(&g_stCollabMu);
  }
  for (u32I = 0u; u32I < BF_CHAT_PAIR_SLOTS; u32I++)
  {
    bf_chat_pair_ent_st *pstE = &g_astPairState[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64ProjID == i64ProjID) && (pstE->i64BotLo == i64Lo) &&
        (pstE->i64BotHi == i64Hi))
    {
      if ((pstE->i64UpdatedMs > 0) &&
          ((i64NowMs - pstE->i64UpdatedMs) >= BF_CHAT_PAIR_PINGPONG_TTL_MS))
        pstE->u32Rounds = 1u;
      else
        pstE->u32Rounds++;
      pstE->i64UpdatedMs = i64NowMs;
      i32Slot = (int32)u32I;
      break;
    }
    if ((DM_FALSE == pstE->bUsed) && (i32Slot < 0))
    {
      i32Slot = (int32)u32I;
    }
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64UpdatedMs < i64Oldest))
    {
      i64Oldest = pstE->i64UpdatedMs;
      u32Victim = u32I;
    }
  }
  if ((i32Slot >= 0) && (DM_FALSE == g_astPairState[i32Slot].bUsed))
  {
    bf_chat_pair_ent_st *pstE = &g_astPairState[i32Slot];
    pstE->bUsed = DM_TRUE;
    pstE->i64ProjID = i64ProjID;
    pstE->i64BotLo = i64Lo;
    pstE->i64BotHi = i64Hi;
    pstE->u32Rounds = 1u;
    pstE->i64UpdatedMs = i64NowMs;
  }
  else if (i32Slot < 0)
  {
    bf_chat_pair_ent_st *pstE = &g_astPairState[u32Victim];
    pstE->bUsed = DM_TRUE;
    pstE->i64ProjID = i64ProjID;
    pstE->i64BotLo = i64Lo;
    pstE->i64BotHi = i64Hi;
    pstE->u32Rounds = 1u;
    pstE->i64UpdatedMs = i64NowMs;
  }
  if (DM_TRUE == g_bCollabMuInited)
  {
    dm_mutex_unlock(&g_stCollabMu);
  }
}

void bf_chat_reset_proj_pingpong(dm_in int64 i64ProjID, dm_in bool_t bResetChain)
{
  uint32 u32I = 0u;

  if (DM_TRUE == g_bCollabMuInited)
  {
    dm_mutex_lock(&g_stCollabMu);
  }
  for (u32I = 0u; u32I < BF_CHAT_PAIR_SLOTS; u32I++)
  {
    if ((DM_TRUE == g_astPairState[u32I].bUsed) &&
        ((i64ProjID <= 0) || (g_astPairState[u32I].i64ProjID == i64ProjID)))
    {
      memset(&g_astPairState[u32I], 0, sizeof(g_astPairState[u32I]));
    }
  }
  if (DM_TRUE == bResetChain)
  {
    for (u32I = 0u; u32I < BF_CHAT_CHAIN_PROJ_SLOTS; u32I++)
    {
      if (DM_FALSE == g_astProjChain[u32I].bUsed)
      {
        continue;
      }
      if (i64ProjID <= 0)
      {
        memset(&g_astProjChain[u32I], 0, sizeof(g_astProjChain[u32I]));
      }
      else if (g_astProjChain[u32I].i64ProjID == i64ProjID)
      {
        /* BF-592: 任务推进仅清零单链深度与计数，保留无人工介入 Storm/Burst 滑动窗口防爆计数 */
        g_astProjChain[u32I].u32Depth = 0u;
        g_astProjChain[u32I].u32Count = 0u;
      }
    }
  }
  if (DM_TRUE == g_bCollabMuInited)
  {
    dm_mutex_unlock(&g_stCollabMu);
  }
  bf_chat_wake_dedup_reset_proj(i64ProjID, bResetChain);
}

void bf_chat__collab_on_human_activity(dm_in int64 i64ProjID)
{
  uint32 u32I = 0u;

  if (DM_TRUE == g_bCollabMuInited)
  {
    dm_mutex_lock(&g_stCollabMu);
  }
  for (u32I = 0u; u32I < BF_CHAT_PAIR_SLOTS; u32I++)
  {
    if ((DM_TRUE == g_astPairState[u32I].bUsed) &&
        ((i64ProjID <= 0) || (g_astPairState[u32I].i64ProjID == i64ProjID)))
    {
      memset(&g_astPairState[u32I], 0, sizeof(g_astPairState[u32I]));
    }
  }
  for (u32I = 0u; u32I < BF_CHAT_CHAIN_PROJ_SLOTS; u32I++)
  {
    if ((DM_TRUE == g_astProjChain[u32I].bUsed) &&
        ((i64ProjID <= 0) || (g_astProjChain[u32I].i64ProjID == i64ProjID)))
    {
      memset(&g_astProjChain[u32I], 0, sizeof(g_astProjChain[u32I]));
    }
  }
  if (DM_TRUE == g_bCollabMuInited)
  {
    dm_mutex_unlock(&g_stCollabMu);
  }
  bf_chat_wake_dedup_reset_proj(i64ProjID, DM_TRUE);
}

void bf_chat_mark_bot_task_submitted(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;

  if (i64BotID <= 0)
  {
    return;
  }
  if (DM_TRUE == g_bCollabMuInited)
  {
    dm_mutex_lock(&g_stCollabMu);
  }
  for (u32I = 0u; u32I < BF_CHAT_SUBMIT_MARK_SLOTS; u32I++)
  {
    if (g_ai64SubmittedBots[u32I] == i64BotID)
    {
      i32Free = -2;
      break;
    }
    if ((0 == g_ai64SubmittedBots[u32I]) && (i32Free < 0))
    {
      i32Free = (int32)u32I;
    }
  }
  if (i32Free >= 0)
  {
    g_ai64SubmittedBots[i32Free] = i64BotID;
  }
  if (DM_TRUE == g_bCollabMuInited)
  {
    dm_mutex_unlock(&g_stCollabMu);
  }
}

void bf_chat__clear_bot_task_submitted(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;

  if (i64BotID <= 0)
  {
    return;
  }
  if (DM_TRUE == g_bCollabMuInited)
  {
    dm_mutex_lock(&g_stCollabMu);
  }
  for (u32I = 0u; u32I < BF_CHAT_SUBMIT_MARK_SLOTS; u32I++)
  {
    if (g_ai64SubmittedBots[u32I] == i64BotID)
    {
      g_ai64SubmittedBots[u32I] = 0;
    }
  }
  if (DM_TRUE == g_bCollabMuInited)
  {
    dm_mutex_unlock(&g_stCollabMu);
  }
}

bool_t bf_chat__consume_bot_task_submitted(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  bool_t bHit = DM_FALSE;

  if (i64BotID <= 0)
  {
    return DM_FALSE;
  }
  if (DM_TRUE == g_bCollabMuInited)
  {
    dm_mutex_lock(&g_stCollabMu);
  }
  for (u32I = 0u; u32I < BF_CHAT_SUBMIT_MARK_SLOTS; u32I++)
  {
    if (g_ai64SubmittedBots[u32I] == i64BotID)
    {
      g_ai64SubmittedBots[u32I] = 0;
      bHit = DM_TRUE;
      break;
    }
  }
  if (DM_TRUE == g_bCollabMuInited)
  {
    dm_mutex_unlock(&g_stCollabMu);
  }
  return bHit;
}

void bf_chat__mark_bot_conv_sent(dm_in int64 i64BotID, dm_in int64 i64ConvID)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;
  if ((i64BotID <= 0) || (i64ConvID <= 0))
    return;
  if (DM_TRUE == g_bCollabMuInited)
    dm_mutex_lock(&g_stCollabMu);
  for (u32I = 0u; u32I < BF_CHAT_SUBMIT_MARK_SLOTS; u32I++)
  {
    if ((g_astSentMarks[u32I].i64BotID == i64BotID) &&
        (g_astSentMarks[u32I].i64ConvID == i64ConvID))
    {
      i32Free = -2;
      break;
    }
    if ((0 == g_astSentMarks[u32I].i64BotID) && (i32Free < 0))
      i32Free = (int32)u32I;
  }
  if (i32Free >= 0)
  {
    g_astSentMarks[i32Free].i64BotID = i64BotID;
    g_astSentMarks[i32Free].i64ConvID = i64ConvID;
  }
  if (DM_TRUE == g_bCollabMuInited)
    dm_mutex_unlock(&g_stCollabMu);
}

void bf_chat__clear_bot_conv_sent(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  if (i64BotID <= 0)
    return;
  if (DM_TRUE == g_bCollabMuInited)
    dm_mutex_lock(&g_stCollabMu);
  for (u32I = 0u; u32I < BF_CHAT_SUBMIT_MARK_SLOTS; u32I++)
  {
    if (g_astSentMarks[u32I].i64BotID == i64BotID)
    {
      g_astSentMarks[u32I].i64BotID = 0;
      g_astSentMarks[u32I].i64ConvID = 0;
    }
  }
  if (DM_TRUE == g_bCollabMuInited)
    dm_mutex_unlock(&g_stCollabMu);
}

bool_t bf_chat__consume_bot_conv_sent(dm_in int64 i64BotID, dm_in int64 i64ConvID)
{
  uint32 u32I = 0u;
  bool_t bHit = DM_FALSE;
  if (i64BotID <= 0)
    return DM_FALSE;
  if (DM_TRUE == g_bCollabMuInited)
    dm_mutex_lock(&g_stCollabMu);
  for (u32I = 0u; u32I < BF_CHAT_SUBMIT_MARK_SLOTS; u32I++)
  {
    if ((g_astSentMarks[u32I].i64BotID == i64BotID) &&
        ((i64ConvID <= 0) || (g_astSentMarks[u32I].i64ConvID == i64ConvID)))
    {
      g_astSentMarks[u32I].i64BotID = 0;
      g_astSentMarks[u32I].i64ConvID = 0;
      bHit = DM_TRUE;
      if (i64ConvID > 0)
        break;
    }
  }
  if (DM_TRUE == g_bCollabMuInited)
    dm_mutex_unlock(&g_stCollabMu);
  return bHit;
}

int64 bf_chat__db_find_post_cancel_unread_conv(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                               dm_in int64 i64PriorFinMs, dm_in int64 i64StartedMs)
{
  dm_stmt_st *pstS = NULL;
  int64 i64ConvID = 0;
  if ((NULL == pstDb) || (i64BotID <= 0))
    return 0;
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT u.conv_id FROM chat_unread_pending u "
                          "JOIN chat_conv c ON c.id = u.conv_id "
                          "WHERE u.bot_id=?1 AND u.consumed_turn_id=0 AND u.want_wake>0 "
                          "  AND c.dissolved=0 "
                          "  AND ((?2 > 0 AND u.created_ms > ?2) "
                          "       OR (?2 <= 0 AND u.created_ms >= ?3)) "
                          "ORDER BY u.id ASC LIMIT 1;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64BotID);
    (void)dm_db_bind_int64(pstS, 2, i64PriorFinMs);
    (void)dm_db_bind_int64(pstS, 3, i64StartedMs);
    if (DM_DB_ROW == dm_db_step(pstS))
      i64ConvID = dm_db_col_int64(pstS, 0);
    dm_db_finalize(pstS);
  }
  return i64ConvID;
}
