/**
 ******************************************************************************
 * @file    bf_biz_task_wake_guard.c
 * @brief   BF-1105 过期/重复任务唤醒抑制、僵尸未提审提醒过滤与精简派单头去重：
 *          - 终态/评审态判定（REVIEW/DONE/ACCEPTED/CANCELLED）与 DB 实时态复核；
 *          - (task_id, status, target_bot_id) 60s 唤醒信封去重（绝不抑制人类/REJECT/P0）；
 *          - WORKER_IDLE_UNSUBMITTED 24h 过期僵尸 TODO 过滤与去重表；
 *          - 派发正文内重复 Slot #1 原话与冗余样板头压缩（严保字节级无损老板原话）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.task.wake_guard"

#include "bf_biz_task_priv.h"
#include "biz/chat/bf_biz_chat_wake_dedup.h"
#include "common/bf_dfx_log.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_WG_IDLE_DEDUP_MAX 64u
#define BF_WG_IDLE_PAIR_CD_MS 60000LL
#define BF_WG_HANDOFF_RES_MAX 64u
#define BF_WG_HANDOFF_RES_CD_MS 30000LL
#define BF_WG_HANDOFF_RES_WIN_MS (30LL * 60LL * 1000LL)
#define BF_WG_HANDOFF_RES_CAP 3u
#define BF_WG_MAX_REF_FILES 16u
#define BF_WG_MIN_VERBATIM_MATCH_BYTES 12u

typedef struct bf__wg_handoff_res_limit
{
  bool_t bUsed;
  int64 i64BotID;
  int64 i64LastSentMs;
  uint32 u32WinCount;
  int64 ai64WinStamps[BF_WG_HANDOFF_RES_CAP];
} bf__wg_handoff_res_limit_st;

typedef struct bf__wg_idle_dedup_ent
{
  bool_t bUsed;
  int64 i64TaskID;
  int32 i32RejectCnt;
  int64 i64UpdatedMs;
  char acStatus[16];
  int64 i64MarkedMs;
} bf__wg_idle_dedup_ent_st;

typedef struct bf__wg_idle_pair_cd
{
  bool_t bUsed;
  int64 i64WorkerBotID;
  int64 i64CreatorBotID;
  int64 i64LastSentMs;
} bf__wg_idle_pair_cd_st;

static bf__wg_idle_dedup_ent_st s_astIdleRemindDedup[BF_WG_IDLE_DEDUP_MAX];
static bf__wg_idle_pair_cd_st s_astIdlePairCd[BF_WG_IDLE_DEDUP_MAX];
static bf__wg_handoff_res_limit_st s_astHandoffResLimit[BF_WG_HANDOFF_RES_MAX];
static bf_dfx_rl_bucket_st s_stDupWakeRl;

static bool_t wg__is_space(dm_in unsigned char ucCh)
{
  return ((' ' == ucCh) || ('\t' == ucCh) || ('\r' == ucCh) || ('\n' == ucCh)) ? DM_TRUE : DM_FALSE;
}

static bool_t wg__is_line_ws(dm_in unsigned char ucCh)
{
  return ((' ' == ucCh) || ('\t' == ucCh) || ('\r' == ucCh)) ? DM_TRUE : DM_FALSE;
}

static bool_t wg__ascii_ieq_n(dm_in const char *pcA, dm_in const char *pcB, dm_in size_t uLen)
{
  size_t uI = 0u;
  for (uI = 0u; uI < uLen; uI++)
  {
    if (tolower((int)(unsigned char)pcA[uI]) != tolower((int)(unsigned char)pcB[uI]))
      return DM_FALSE;
  }
  return DM_TRUE;
}

static size_t wg__trim_span(dm_in const char *pcStr, dm_in size_t uLen,
                            dm_out const char **ppcStartOut)
{
  size_t uL = 0u;
  size_t uR = uLen;
  while ((uL < uR) && wg__is_space((unsigned char)pcStr[uL]))
    uL++;
  while ((uR > uL) && wg__is_space((unsigned char)pcStr[uR - 1u]))
    uR--;
  if (NULL != ppcStartOut)
    *ppcStartOut = pcStr + uL;
  return uR - uL;
}

static size_t wg__trim_line(dm_in const char *pcLine, dm_in size_t uLen,
                            dm_out const char **ppcStartOut)
{
  size_t uL = 0u;
  size_t uR = uLen;
  while ((uL < uR) && wg__is_line_ws((unsigned char)pcLine[uL]))
    uL++;
  while ((uR > uL) && wg__is_line_ws((unsigned char)pcLine[uR - 1u]))
    uR--;
  if (NULL != ppcStartOut)
    *ppcStartOut = pcLine + uL;
  return uR - uL;
}

/* ======================== 终态/免抑制判定与 DB 复核 ======================== */

bool_t bf_task__wake_is_stale_status(dm_in const char *pcStatus)
{
  const char *pcTrim = NULL;
  size_t uLen = 0u;
  if ((NULL == pcStatus) || ('\0' == pcStatus[0]))
    return DM_FALSE;
  uLen = wg__trim_span(pcStatus, strlen(pcStatus), &pcTrim);
  if ((6u == uLen) && wg__ascii_ieq_n(pcTrim, "REVIEW", 6u))
    return DM_TRUE;
  if ((4u == uLen) && wg__ascii_ieq_n(pcTrim, "DONE", 4u))
    return DM_TRUE;
  if ((8u == uLen) && wg__ascii_ieq_n(pcTrim, "ACCEPTED", 8u))
    return DM_TRUE;
  if ((9u == uLen) && wg__ascii_ieq_n(pcTrim, "CANCELLED", 9u))
    return DM_TRUE;
  return DM_FALSE;
}

bool_t bf_task__wake_is_stale_for_prompt(dm_in const char *pcStatus, dm_in const char *pcPrompt)
{
  const char *pcTrim = NULL;
  size_t uLen = 0u;
  if ((NULL == pcStatus) || ('\0' == pcStatus[0]))
    return DM_FALSE;
  uLen = wg__trim_span(pcStatus, strlen(pcStatus), &pcTrim);
  if ((6u == uLen) && wg__ascii_ieq_n(pcTrim, "REVIEW", 6u) && (NULL != pcPrompt) &&
      (NULL != strstr(pcPrompt, "[任务提审 #")))
  {
    return DM_FALSE;
  }
  return bf_task__wake_is_stale_status(pcStatus);
}

bool_t bf_task__wake_is_exempt_prompt(dm_in const char *pcPrompt)
{
  if ((NULL == pcPrompt) || ('\0' == pcPrompt[0]))
    return DM_FALSE;
  if (DM_TRUE == bf_chat_wake_dedup_is_urgent(pcPrompt))
    return DM_TRUE;
  if (NULL != strstr(pcPrompt, "[任务驳回"))
    return DM_TRUE;
  return DM_FALSE;
}

int64 bf_task__wake_extract_task_id(dm_in const char *pcPrompt)
{
  const char *const apcTags[] = {
      "[任务派发 #",
      "[任务提审 #",
      "[任务未提审落IDLE提醒 #",
      "[任务驳回 #",
  };
  size_t uI = 0u;

  if ((NULL == pcPrompt) || ('\0' == pcPrompt[0]))
    return 0;
  for (uI = 0u; uI < (sizeof(apcTags) / sizeof(apcTags[0])); uI++)
  {
    const char *pcHit = strstr(pcPrompt, apcTags[uI]);
    if (NULL != pcHit)
    {
      const char *pcNum = pcHit + strlen(apcTags[uI]);
      char *pcEnd = NULL;
      long long llVal = strtoll(pcNum, &pcEnd, 10);
      if ((pcEnd != pcNum) && (llVal > 0))
        return (int64)llVal;
    }
  }
  return 0;
}

bool_t bf_task__wake_should_dedup_envelope(dm_in int64 i64ProjID, dm_in int64 i64TaskID,
                                           dm_in const char *pcStatus, dm_in int64 i64TargetBotID,
                                           dm_in const char *pcPrompt, dm_in int64 i64NowMs)
{
  if ((i64TaskID <= 0) || (i64TargetBotID <= 0) || (NULL == pcStatus) || ('\0' == pcStatus[0]))
    return DM_FALSE;
  if (DM_TRUE == bf_task__wake_is_exempt_prompt(pcPrompt))
    return DM_FALSE;
  if (DM_TRUE == bf_chat_wake_dedup_check_mark_task_status(i64ProjID, i64TaskID, pcStatus,
                                                           i64TargetBotID, i64NowMs))
  {
    BF_DFX_INFO_RL(
        &s_stDupWakeRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u,
        (&(bf_dfx_ctx_st){.pcOp = "TASK_WAKE_SUPPRESSED_DUP", .i64BotID = i64TargetBotID}),
        "task_id=%lld status=%s target=%lld", (long long)i64TaskID, pcStatus,
        (long long)i64TargetBotID);
    return DM_TRUE;
  }
  return DM_FALSE;
}

int bf_task__wake_check_live_stale_db(dm_in dm_db_st *pstDb, dm_in int64 i64TaskID,
                                      dm_in const char *pcPromptOpt, dm_out bool_t *pbStaleOut,
                                      dm_out char *pcStatusOut, dm_in size_t uStatusCap)
{
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  if (NULL != pbStaleOut)
    *pbStaleOut = DM_FALSE;
  if ((NULL != pcStatusOut) && (uStatusCap > 0u))
    pcStatusOut[0] = '\0';
  if ((NULL == pstDb) || (i64TaskID <= 0))
    return DM_INVALID;

  iRc = dm_db_prep(pstDb, "SELECT status FROM task_item WHERE id = ?1;", &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, i64TaskID);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcSt = dm_db_col_text(pstS, 0);
    if ((NULL != pcStatusOut) && (uStatusCap > 0u))
      task__copy_str(pcStatusOut, uStatusCap, (NULL != pcSt) ? pcSt : "");
    if (NULL != pbStaleOut)
      *pbStaleOut = bf_task__wake_is_stale_for_prompt(pcSt, pcPromptOpt);
  }
  else
  {
    if ((NULL != pcStatusOut) && (uStatusCap > 0u))
      task__copy_str(pcStatusOut, uStatusCap, "DELETED");
    if (NULL != pbStaleOut)
      *pbStaleOut = DM_TRUE;
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

/* ======================== WORKER_IDLE_UNSUBMITTED 僵尸过滤与去重表 ======================== */

bool_t bf_task__idle_row_is_suppressed(dm_in const char *pcStatus, dm_in int64 i64UpdatedMs,
                                       dm_in int64 i64NowMs, dm_in bool_t bHasNewerProjTask)
{
  const char *pcTrim = NULL;
  size_t uLen = 0u;

  if (DM_TRUE == bf_task__wake_is_stale_status(pcStatus))
    return DM_TRUE;
  if ((NULL == pcStatus) || ('\0' == pcStatus[0]))
    return DM_TRUE;
  uLen = wg__trim_span(pcStatus, strlen(pcStatus), &pcTrim);
  if ((4u == uLen) && wg__ascii_ieq_n(pcTrim, "TODO", 4u) && (DM_TRUE == bHasNewerProjTask) &&
      (i64UpdatedMs > 0) && (i64NowMs > i64UpdatedMs) &&
      ((i64NowMs - i64UpdatedMs) >= BF_TASK_IDLE_ZOMBIE_AGE_MS))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

bool_t bf_task__idle_dedup_hit(dm_in int64 i64TaskID, dm_in int32 i32RejectCnt,
                               dm_in int64 i64UpdatedMs, dm_in const char *pcStatus)
{
  uint32 u32I = 0u;
  if (NULL == pcStatus)
    return DM_FALSE;
  for (u32I = 0u; u32I < BF_WG_IDLE_DEDUP_MAX; u32I++)
  {
    const bf__wg_idle_dedup_ent_st *pstE = &s_astIdleRemindDedup[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64TaskID == i64TaskID) &&
        (pstE->i32RejectCnt == i32RejectCnt) && (pstE->i64UpdatedMs == i64UpdatedMs) &&
        (0 == strcmp(pstE->acStatus, pcStatus)))
      return DM_TRUE;
  }
  return DM_FALSE;
}

void bf_task__idle_dedup_mark(dm_in int64 i64TaskID, dm_in int32 i32RejectCnt,
                              dm_in int64 i64UpdatedMs, dm_in const char *pcStatus,
                              dm_in int64 i64NowMs)
{
  uint32 u32I = 0u;
  uint32 u32Slot = 0u;
  int64 i64Oldest = 0;

  for (u32I = 0u; u32I < BF_WG_IDLE_DEDUP_MAX; u32I++)
  {
    if ((DM_TRUE == s_astIdleRemindDedup[u32I].bUsed) &&
        (s_astIdleRemindDedup[u32I].i64TaskID == i64TaskID))
    {
      u32Slot = u32I;
      break;
    }
    if (DM_FALSE == s_astIdleRemindDedup[u32I].bUsed)
    {
      u32Slot = u32I;
      break;
    }
    if ((0u == u32I) || (s_astIdleRemindDedup[u32I].i64MarkedMs < i64Oldest))
    {
      i64Oldest = s_astIdleRemindDedup[u32I].i64MarkedMs;
      u32Slot = u32I;
    }
  }
  s_astIdleRemindDedup[u32Slot].bUsed = DM_TRUE;
  s_astIdleRemindDedup[u32Slot].i64TaskID = i64TaskID;
  s_astIdleRemindDedup[u32Slot].i32RejectCnt = i32RejectCnt;
  s_astIdleRemindDedup[u32Slot].i64UpdatedMs = i64UpdatedMs;
  task__copy_str(s_astIdleRemindDedup[u32Slot].acStatus,
                 sizeof(s_astIdleRemindDedup[u32Slot].acStatus),
                 (NULL != pcStatus) ? pcStatus : "");
  s_astIdleRemindDedup[u32Slot].i64MarkedMs = i64NowMs;
}

bool_t bf_task__idle_pair_cd_check_mark(dm_in int64 i64Worker, dm_in int64 i64Creator,
                                        dm_in int64 i64NowMs)
{
  uint32 u32I = 0u;
  uint32 u32Slot = 0u;
  int64 i64Oldest = 0;

  for (u32I = 0u; u32I < BF_WG_IDLE_DEDUP_MAX; u32I++)
  {
    if ((DM_TRUE == s_astIdlePairCd[u32I].bUsed) &&
        (s_astIdlePairCd[u32I].i64WorkerBotID == i64Worker) &&
        (s_astIdlePairCd[u32I].i64CreatorBotID == i64Creator))
    {
      if ((i64NowMs - s_astIdlePairCd[u32I].i64LastSentMs) < BF_WG_IDLE_PAIR_CD_MS)
        return DM_TRUE;
      s_astIdlePairCd[u32I].i64LastSentMs = i64NowMs;
      return DM_FALSE;
    }
    if (DM_FALSE == s_astIdlePairCd[u32I].bUsed)
    {
      u32Slot = u32I;
      break;
    }
    if ((0u == u32I) || (s_astIdlePairCd[u32I].i64LastSentMs < i64Oldest))
    {
      i64Oldest = s_astIdlePairCd[u32I].i64LastSentMs;
      u32Slot = u32I;
    }
  }
  s_astIdlePairCd[u32Slot].bUsed = DM_TRUE;
  s_astIdlePairCd[u32Slot].i64WorkerBotID = i64Worker;
  s_astIdlePairCd[u32Slot].i64CreatorBotID = i64Creator;
  s_astIdlePairCd[u32Slot].i64LastSentMs = i64NowMs;
  return DM_FALSE;
}

bool_t bf_task__handoff_resume_rate_check_mark(dm_in int64 i64BotID, dm_in int64 i64NowMs,
                                               dm_out bool_t *pbCapHit)
{
  uint32 u32I = 0u;
  uint32 u32Slot = 0u;
  int64 i64Oldest = 0;
  bf__wg_handoff_res_limit_st *pstL = NULL;
  uint32 u32Keep = 0u;

  if (NULL != pbCapHit)
    *pbCapHit = DM_FALSE;
  for (u32I = 0u; u32I < BF_WG_HANDOFF_RES_MAX; u32I++)
  {
    if ((DM_TRUE == s_astHandoffResLimit[u32I].bUsed) &&
        (s_astHandoffResLimit[u32I].i64BotID == i64BotID))
    {
      u32Slot = u32I;
      break;
    }
    if (DM_FALSE == s_astHandoffResLimit[u32I].bUsed)
    {
      u32Slot = u32I;
      break;
    }
    if ((0u == u32I) || (s_astHandoffResLimit[u32I].i64LastSentMs < i64Oldest))
    {
      i64Oldest = s_astHandoffResLimit[u32I].i64LastSentMs;
      u32Slot = u32I;
    }
  }
  pstL = &s_astHandoffResLimit[u32Slot];
  if ((DM_FALSE == pstL->bUsed) || (pstL->i64BotID != i64BotID))
  {
    memset(pstL, 0, sizeof(*pstL));
    pstL->bUsed = DM_TRUE;
    pstL->i64BotID = i64BotID;
  }
  if ((pstL->i64LastSentMs > 0) && ((i64NowMs - pstL->i64LastSentMs) < BF_WG_HANDOFF_RES_CD_MS))
    return DM_TRUE;
  for (u32I = 0u; u32I < pstL->u32WinCount; u32I++)
  {
    if ((i64NowMs - pstL->ai64WinStamps[u32I]) < BF_WG_HANDOFF_RES_WIN_MS)
      pstL->ai64WinStamps[u32Keep++] = pstL->ai64WinStamps[u32I];
  }
  pstL->u32WinCount = u32Keep;
  if (pstL->u32WinCount >= BF_WG_HANDOFF_RES_CAP)
  {
    if (NULL != pbCapHit)
      *pbCapHit = DM_TRUE;
    return DM_TRUE;
  }
  pstL->ai64WinStamps[pstL->u32WinCount++] = i64NowMs;
  pstL->i64LastSentMs = i64NowMs;
  return DM_FALSE;
}

void bf_task__wake_guard_reset(void)
{
  memset(s_astIdleRemindDedup, 0, sizeof(s_astIdleRemindDedup));
  memset(s_astIdlePairCd, 0, sizeof(s_astIdlePairCd));
  memset(s_astHandoffResLimit, 0, sizeof(s_astHandoffResLimit));
  memset(&s_stDupWakeRl, 0, sizeof(s_stDupWakeRl));
}

/* ======================== 精简派单头去重（严格 0 损老板原话） ======================== */

static bool_t wg__is_sep_line(dm_in const char *pcLine, dm_in size_t uLen)
{
  size_t uI = 0u;
  char cFirst = '\0';
  if (uLen < 4u)
    return DM_FALSE;
  cFirst = pcLine[0];
  if (('=' != cFirst) && ('-' != cFirst))
    return DM_FALSE;
  for (uI = 1u; uI < uLen; uI++)
  {
    if (pcLine[uI] != cFirst)
      return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t wg__is_slot1_banner(dm_in const char *pcLine, dm_in size_t uLen)
{
  const char *const apcMarks[] = {
      "SLOT #1",
      "BOSS VERBATIM",
      "UPSTREAM_VERBATIM_INTENT",
  };
  size_t uI = 0u;
  for (uI = 0u; uI < (sizeof(apcMarks) / sizeof(apcMarks[0])); uI++)
  {
    size_t uMLen = strlen(apcMarks[uI]);
    size_t uJ = 0u;
    if (uLen < uMLen)
      continue;
    for (uJ = 0u; (uJ + uMLen) <= uLen; uJ++)
    {
      if (wg__ascii_ieq_n(pcLine + uJ, apcMarks[uI], uMLen))
        return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t wg__intent_has_exact_line(dm_in const char *pcIntent, dm_in const char *pcTrimLine,
                                        dm_in size_t uTrimLen)
{
  const char *pcCur = pcIntent;
  if ((NULL == pcIntent) || (uTrimLen < BF_WG_MIN_VERBATIM_MATCH_BYTES))
    return DM_FALSE;
  while ('\0' != *pcCur)
  {
    const char *pcNl = strchr(pcCur, '\n');
    size_t uSegLen = (NULL != pcNl) ? (size_t)(pcNl - pcCur) : strlen(pcCur);
    const char *pcITrim = NULL;
    size_t uITrimLen = wg__trim_line(pcCur, uSegLen, &pcITrim);
    if ((uITrimLen == uTrimLen) && (0 == memcmp(pcITrim, pcTrimLine, uTrimLen)))
      return DM_TRUE;
    if (NULL == pcNl)
      break;
    pcCur = pcNl + 1;
  }
  return DM_FALSE;
}

static bool_t wg__ref_list_contains(dm_in const char *const *papcRefs, dm_in size_t uRefCnt,
                                    dm_in const char *pcTrimLine, dm_in size_t uTrimLen)
{
  const char *pcItem = pcTrimLine;
  size_t uItemLen = uTrimLen;
  size_t uI = 0u;
  if ((0u == uRefCnt) || (uTrimLen < 3u) || ('-' != pcTrimLine[0]) || (' ' != pcTrimLine[1]))
    return DM_FALSE;
  pcItem += 2;
  uItemLen -= 2u;
  uItemLen = wg__trim_line(pcItem, uItemLen, &pcItem);
  for (uI = 0u; uI < uRefCnt; uI++)
  {
    size_t uRLen = strlen(papcRefs[uI]);
    if ((uRLen == uItemLen) && (0 == memcmp(papcRefs[uI], pcItem, uItemLen)))
      return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t wg__embedded_block_all_dup(dm_in const char *pcInner, dm_in const char *pcClose,
                                         dm_in const char *pcIntent, dm_in const char *pcITrim,
                                         dm_in size_t uITrimLen, dm_in const char *const *papcRefs,
                                         dm_in size_t uRefCnt)
{
  size_t uInnerLen = (size_t)(pcClose - pcInner);
  const char *pcInnerTrim = NULL;
  size_t uInnerTrimLen = wg__trim_span(pcInner, uInnerLen, &pcInnerTrim);
  const char *pcL = pcInner;

  if (0u == uInnerTrimLen)
    return DM_FALSE;
  if ((uInnerTrimLen == uITrimLen) && (0 == memcmp(pcInnerTrim, pcITrim, uITrimLen)))
    return DM_TRUE;

  while (pcL < pcClose)
  {
    const char *pcNl = (const char *)memchr(pcL, '\n', (size_t)(pcClose - pcL));
    size_t uLLen = (NULL != pcNl) ? (size_t)(pcNl - pcL) : (size_t)(pcClose - pcL);
    const char *pcLT = NULL;
    size_t uLTLen = wg__trim_line(pcL, uLLen, &pcLT);
    if (uLTLen > 0u)
    {
      bool_t bCovered = (((11u == uLTLen) && (0 == memcmp(pcLT, "[REF_FILES]", 11u))) ||
                         wg__intent_has_exact_line(pcIntent, pcLT, uLTLen) ||
                         wg__ref_list_contains(papcRefs, uRefCnt, pcLT, uLTLen))
                            ? DM_TRUE
                            : DM_FALSE;
      if (DM_FALSE == bCovered)
        return DM_FALSE;
    }
    if (NULL == pcNl)
      break;
    pcL = pcNl + 1;
  }
  return DM_TRUE;
}

static char *wg__strip_embedded_verbatim_blocks(dm_in const char *pcDesc,
                                                dm_in const char *pcIntent,
                                                dm_in const char *const *papcRefs,
                                                dm_in size_t uRefCnt)
{
  const char *pcOpenTag = "[UPSTREAM_VERBATIM_INTENT";
  const char *pcCloseTag = "[/UPSTREAM_VERBATIM_INTENT]";
  size_t uDescLen = strlen(pcDesc);
  size_t uCloseLen = strlen(pcCloseTag);
  const char *pcITrim = NULL;
  size_t uITrimLen = 0u;
  char *pcOut = (char *)dm_malloc_tag(uDescLen + 1u, DM_MEM_TAG_SCENARIO);
  size_t uPos = 0u;
  const char *pcCur = pcDesc;

  if (NULL == pcOut)
    return NULL;
  if ((NULL != pcIntent) && ('\0' != pcIntent[0]))
    uITrimLen = wg__trim_span(pcIntent, strlen(pcIntent), &pcITrim);

  while ('\0' != *pcCur)
  {
    const char *pcOpen = (uITrimLen > 0u) ? strstr(pcCur, pcOpenTag) : NULL;
    const char *pcHdrEnd = NULL;
    const char *pcClose = NULL;
    bool_t bAllDup = DM_FALSE;
    if (NULL == pcOpen)
    {
      size_t uTail = strlen(pcCur);
      memcpy(pcOut + uPos, pcCur, uTail);
      uPos += uTail;
      break;
    }
    pcHdrEnd = strchr(pcOpen, '\n');
    pcClose = (NULL != pcHdrEnd) ? strstr(pcHdrEnd + 1, pcCloseTag) : NULL;
    if ((NULL != pcHdrEnd) && (NULL != pcClose))
    {
      bAllDup = wg__embedded_block_all_dup(pcHdrEnd + 1, pcClose, pcIntent, pcITrim, uITrimLen,
                                           papcRefs, uRefCnt);
    }
    if (DM_TRUE == bAllDup)
    {
      size_t uPre = (size_t)(pcOpen - pcCur);
      if (uPre > 0u)
      {
        memcpy(pcOut + uPos, pcCur, uPre);
        uPos += uPre;
      }
      pcCur = pcClose + uCloseLen;
      if ('\r' == *pcCur)
        pcCur++;
      if ('\n' == *pcCur)
        pcCur++;
      continue;
    }
    {
      size_t uAdv = (size_t)(pcOpen - pcCur) + strlen(pcOpenTag);
      memcpy(pcOut + uPos, pcCur, uAdv);
      uPos += uAdv;
      pcCur += uAdv;
    }
  }
  pcOut[uPos] = '\0';
  return pcOut;
}

static void wg__append_bytes(dm_io char *pcOut, dm_io size_t *puPos, dm_in size_t uCap,
                             dm_in const char *pcSrc, dm_in size_t uLen)
{
  size_t uAvail = (*puPos < uCap) ? (uCap - *puPos - 1u) : 0u;
  size_t uCopy = (uLen < uAvail) ? uLen : uAvail;
  if (uCopy > 0u)
  {
    memcpy(pcOut + *puPos, pcSrc, uCopy);
    *puPos += uCopy;
  }
}

typedef struct wg__lean_state
{
  const char *pcIntent;
  const char *const *papcRefs;
  size_t uRefCnt;
  char *pcOut;
  size_t uCap;
  size_t uPos;
  const char *pcPendBanner;
  size_t uPendBannerLen;
  bool_t bBannerHadDup;
  bool_t bInRefSec;
  bool_t bPendRefHdr;
  bool_t bPrevWasSep;
  uint32 u32BlankRun;
  char acFirstRouteHint[256];
} wg__lean_state_st;

static size_t wg__parse_ref_files(dm_in const char *pcRefFilesJson,
                                  dm_out dm_json_doc_t **ppstDocOut,
                                  dm_out const char **papcRefsOut, dm_in size_t uMaxRefs)
{
  const dm_json_val_t *pstRoot = NULL;
  size_t uN = 0u;
  size_t uI = 0u;
  size_t uCnt = 0u;

  *ppstDocOut = NULL;
  if ((NULL == pcRefFilesJson) || ('\0' == pcRefFilesJson[0]) ||
      (0 == strcmp(pcRefFilesJson, "[]")))
    return 0u;
  *ppstDocOut =
      dm_json_read(pcRefFilesJson, strlen(pcRefFilesJson), BF_TASK_REF_FILES_JSON_MAX, NULL);
  if (NULL == *ppstDocOut)
    return 0u;
  pstRoot = dm_json_doc_root(*ppstDocOut);
  if (DM_JSON_ARR != dm_json_val_type(pstRoot))
    return 0u;
  uN = dm_json_arr_size(pstRoot);
  for (uI = 0u; (uI < uN) && (uCnt < uMaxRefs); uI++)
  {
    const char *pcP = dm_json_val_str(dm_json_arr_get(pstRoot, uI), NULL);
    if ((NULL != pcP) && ('\0' != pcP[0]))
      papcRefsOut[uCnt++] = pcP;
  }
  return uCnt;
}

static bool_t wg__lean_should_skip_route(dm_io wg__lean_state_st *pstS, dm_in const char *pcT,
                                         dm_in size_t uTLen)
{
  if ((uTLen < 12u) || (0 != memcmp(pcT, "[ROUTE_HINT:", 12u)))
    return DM_FALSE;
  if (('\0' != pstS->acFirstRouteHint[0]) && (strlen(pstS->acFirstRouteHint) == uTLen) &&
      (0 == memcmp(pstS->acFirstRouteHint, pcT, uTLen)))
    return DM_TRUE;
  if ('\0' == pstS->acFirstRouteHint[0])
  {
    size_t uCopy = (uTLen < (sizeof(pstS->acFirstRouteHint) - 1u))
                       ? uTLen
                       : (sizeof(pstS->acFirstRouteHint) - 1u);
    memcpy(pstS->acFirstRouteHint, pcT, uCopy);
    pstS->acFirstRouteHint[uCopy] = '\0';
  }
  return DM_FALSE;
}

static void wg__lean_process_line(dm_io wg__lean_state_st *pstS, dm_in const char *pcLine,
                                  dm_in size_t uRawLen, dm_in bool_t bHasNl)
{
  const char *pcT = NULL;
  size_t uTLen = wg__trim_line(pcLine, uRawLen, &pcT);
  bool_t bHasIntent =
      ((NULL != pstS->pcIntent) && ('\0' != pstS->pcIntent[0])) ? DM_TRUE : DM_FALSE;

  if (0u == uTLen)
  {
    if ((NULL != pstS->pcPendBanner) && (DM_FALSE == pstS->bBannerHadDup))
    {
      wg__append_bytes(pstS->pcOut, &pstS->uPos, pstS->uCap, pstS->pcPendBanner,
                       pstS->uPendBannerLen);
      wg__append_bytes(pstS->pcOut, &pstS->uPos, pstS->uCap, "\n", 1u);
    }
    pstS->pcPendBanner = NULL;
    pstS->uPendBannerLen = 0u;
    pstS->bBannerHadDup = DM_FALSE;
    pstS->bInRefSec = DM_FALSE;
    pstS->bPendRefHdr = DM_FALSE;
    if ((pstS->uPos > 0u) && (pstS->u32BlankRun < 1u))
    {
      wg__append_bytes(pstS->pcOut, &pstS->uPos, pstS->uCap, "\n", 1u);
      pstS->u32BlankRun++;
    }
    return;
  }
  if ((pstS->uRefCnt > 0u) && (11u == uTLen) && (0 == memcmp(pcT, "[REF_FILES]", 11u)))
  {
    pstS->bInRefSec = DM_TRUE;
    pstS->bPendRefHdr = DM_TRUE;
    return;
  }
  if ((DM_TRUE == pstS->bInRefSec) &&
      wg__ref_list_contains(pstS->papcRefs, pstS->uRefCnt, pcT, uTLen))
    return;
  if ((DM_TRUE == bHasIntent) && wg__is_slot1_banner(pcT, uTLen))
  {
    pstS->pcPendBanner = pcLine;
    pstS->uPendBannerLen = uRawLen;
    pstS->bBannerHadDup = DM_FALSE;
    return;
  }
  if ((DM_TRUE == bHasIntent) && wg__intent_has_exact_line(pstS->pcIntent, pcT, uTLen))
  {
    pstS->bBannerHadDup = DM_TRUE;
    return;
  }
  if (wg__is_sep_line(pcT, uTLen))
  {
    if (DM_TRUE == pstS->bBannerHadDup)
    {
      pstS->pcPendBanner = NULL;
      pstS->uPendBannerLen = 0u;
      pstS->bBannerHadDup = DM_FALSE;
      return;
    }
    if ((0u == pstS->uPos) || (DM_TRUE == pstS->bPrevWasSep))
      return;
    pstS->bPrevWasSep = DM_TRUE;
  }
  else
  {
    pstS->bPrevWasSep = DM_FALSE;
  }
  if (DM_TRUE == wg__lean_should_skip_route(pstS, pcT, uTLen))
    return;
  if (NULL != pstS->pcPendBanner)
  {
    wg__append_bytes(pstS->pcOut, &pstS->uPos, pstS->uCap, pstS->pcPendBanner,
                     pstS->uPendBannerLen);
    wg__append_bytes(pstS->pcOut, &pstS->uPos, pstS->uCap, "\n", 1u);
    pstS->pcPendBanner = NULL;
    pstS->uPendBannerLen = 0u;
    pstS->bBannerHadDup = DM_FALSE;
  }
  if (DM_TRUE == pstS->bPendRefHdr)
  {
    wg__append_bytes(pstS->pcOut, &pstS->uPos, pstS->uCap, "[REF_FILES]\n", 12u);
    pstS->bPendRefHdr = DM_FALSE;
  }
  wg__append_bytes(pstS->pcOut, &pstS->uPos, pstS->uCap, pcLine, uRawLen);
  if (DM_TRUE == bHasNl)
    wg__append_bytes(pstS->pcOut, &pstS->uPos, pstS->uCap, "\n", 1u);
  pstS->u32BlankRun = 0u;
}

char *bf_task__lean_dedupe_dispatch_desc(dm_in const char *pcDesc,
                                         dm_in const char *pcVerbatimIntent,
                                         dm_in const char *pcRefFilesJson)
{
  dm_json_doc_t *pstRefDoc = NULL;
  const char *apcRefs[BF_WG_MAX_REF_FILES];
  size_t uRefCnt = 0u;
  char *pcStage1 = NULL;
  wg__lean_state_st stS;
  const char *pcCur = NULL;

  if ((NULL == pcDesc) || ('\0' == pcDesc[0]))
    return NULL;
  uRefCnt = wg__parse_ref_files(pcRefFilesJson, &pstRefDoc, apcRefs, BF_WG_MAX_REF_FILES);
  pcStage1 = wg__strip_embedded_verbatim_blocks(pcDesc, pcVerbatimIntent, apcRefs, uRefCnt);
  if (NULL == pcStage1)
  {
    if (NULL != pstRefDoc)
      dm_json_doc_free(pstRefDoc);
    return NULL;
  }
  memset(&stS, 0, sizeof(stS));
  stS.pcIntent = pcVerbatimIntent;
  stS.papcRefs = apcRefs;
  stS.uRefCnt = uRefCnt;
  stS.uCap = strlen(pcStage1) + 2u;
  stS.pcOut = (char *)dm_malloc_tag(stS.uCap, DM_MEM_TAG_SCENARIO);
  if (NULL == stS.pcOut)
  {
    dm_free_tag(pcStage1);
    if (NULL != pstRefDoc)
      dm_json_doc_free(pstRefDoc);
    return NULL;
  }
  pcCur = pcStage1;
  while ('\0' != *pcCur)
  {
    const char *pcNl = strchr(pcCur, '\n');
    size_t uRawLen = (NULL != pcNl) ? (size_t)(pcNl - pcCur) : strlen(pcCur);
    wg__lean_process_line(&stS, pcCur, uRawLen, (NULL != pcNl) ? DM_TRUE : DM_FALSE);
    pcCur = (NULL != pcNl) ? (pcNl + 1) : (pcCur + uRawLen);
  }
  if ((NULL != stS.pcPendBanner) && (DM_FALSE == stS.bBannerHadDup))
    wg__append_bytes(stS.pcOut, &stS.uPos, stS.uCap, stS.pcPendBanner, stS.uPendBannerLen);
  while ((stS.uPos > 0u) &&
         (('\n' == stS.pcOut[stS.uPos - 1u]) || ('\r' == stS.pcOut[stS.uPos - 1u])))
    stS.uPos--;
  stS.pcOut[stS.uPos] = '\0';

  dm_free_tag(pcStage1);
  if (NULL != pstRefDoc)
    dm_json_doc_free(pstRefDoc);
  return stS.pcOut;
}
