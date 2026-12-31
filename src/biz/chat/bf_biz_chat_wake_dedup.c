/**
 ******************************************************************************
 * @file    bf_biz_chat_wake_dedup.c
 * @brief   BF-649 (原 BF-685 / #369801) 多 Bot 高上下文无效唤醒引擎级精准去重实现：
 *          - 3 组定长 64 槽静态环形缓冲（0 堆分配、0 OS 宏、严格叶子锁 s_stDedupMu）；
 *          - R2 跨路径 task_{create,submit}+chat_send 精确边界与长度差守卫；
 *          - R3-A 整消息单围栏拆包与纯结构化 k=v no_reply_needed=true 判定；
 *          - R3-B 两阶段 FNV-1a 裁剪净载幂等（Phase-1 只读、Phase-2 提交后写）；
 *          - BF-658 60s 限频 0-PII DFX 埋点（严格在解锁 s_stDedupMu 后输出）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.dedup"

#include "bf_biz_chat_wake_dedup.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"

#include <dm.h>

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#define BF_DEDUP_SLOTS 64u
#define BF_DEDUP_UID_CAP 64u

typedef struct bf_dedup_task_ent
{
  bool_t bUsed;
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64SenderBotID;
  int64 i64TargetBotID;
  int64 i64TaskID;
  char acTaskUID[BF_DEDUP_UID_CAP];
  uint32 u32TaskBodyLen;
  int64 i64StampMs;
} bf_dedup_task_ent_st;

typedef struct bf_dedup_payload_ent
{
  bool_t bUsed;
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64SenderBotID;
  int64 i64TargetBotID;
  uint64 u64Fnv1a;
  uint32 u32TrimLen;
  int64 i64StampMs;
} bf_dedup_payload_ent_st;

typedef struct bf_dedup_reason_ent
{
  bool_t bUsed;
  int64 i64MsgID;
  char acReason[BF_CHAT_DEDUP_REASON_CAP];
  uint32 u32Seq;
} bf_dedup_reason_ent_st;

typedef struct bf_dedup_task_status_ent
{
  bool_t bUsed;
  int64 i64ProjID;
  int64 i64TaskID;
  int64 i64TargetBotID;
  char acStatus[24];
  int64 i64StampMs;
} bf_dedup_task_status_ent_st;

static dm_mutex_t s_stDedupMu;
static bool_t s_bDedupMuInited = DM_FALSE;
static bf_dedup_task_ent_st s_astTaskRing[BF_DEDUP_SLOTS];
static bf_dedup_payload_ent_st s_astPayloadRing[BF_DEDUP_SLOTS];
static bf_dedup_reason_ent_st s_astReasonRing[BF_DEDUP_SLOTS];
static bf_dedup_task_status_ent_st s_astTaskStatusRing[BF_DEDUP_SLOTS];
static uint32 s_u32ReasonSeq = 0u;
static bf_dfx_rl_bucket_st s_stWakeDedupRl;

static void dedup__lock(void)
{
  if (DM_TRUE == s_bDedupMuInited)
  {
    dm_mutex_lock(&s_stDedupMu);
  }
}

static void dedup__unlock(void)
{
  if (DM_TRUE == s_bDedupMuInited)
  {
    dm_mutex_unlock(&s_stDedupMu);
  }
}

static bool_t dedup__is_ascii_space(dm_in unsigned char ucCh)
{
  return ((' ' == ucCh) || ('\t' == ucCh) || ('\r' == ucCh) || ('\n' == ucCh)) ? DM_TRUE : DM_FALSE;
}

static bool_t dedup__is_line_ws(dm_in unsigned char ucCh)
{
  return ((' ' == ucCh) || ('\t' == ucCh) || ('\r' == ucCh)) ? DM_TRUE : DM_FALSE;
}

static bool_t dedup__is_word_char(dm_in unsigned char ucCh)
{
  return (isalnum((int)ucCh) || ('_' == ucCh)) ? DM_TRUE : DM_FALSE;
}

static bool_t dedup__ascii_ieq_n(dm_in const char *pcA, dm_in const char *pcB, dm_in size_t uLen)
{
  size_t uI = 0u;
  for (uI = 0u; uI < uLen; uI++)
  {
    if (tolower((int)(unsigned char)pcA[uI]) != tolower((int)(unsigned char)pcB[uI]))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static bool_t dedup__contains_icase(dm_in const char *pcHay, dm_in size_t uHayLen,
                                    dm_in const char *pcNeedle, dm_in bool_t bWordBoundary)
{
  size_t uNLen = strlen(pcNeedle);
  size_t uI = 0u;

  if ((0u == uNLen) || (uHayLen < uNLen))
  {
    return DM_FALSE;
  }
  for (uI = 0u; (uI + uNLen) <= uHayLen; uI++)
  {
    if (!dedup__ascii_ieq_n(pcHay + uI, pcNeedle, uNLen))
    {
      continue;
    }
    if (DM_FALSE == bWordBoundary)
    {
      return DM_TRUE;
    }
    if ((uI > 0u) && dedup__is_word_char((unsigned char)pcHay[uI - 1u]))
    {
      continue;
    }
    if (((uI + uNLen) < uHayLen) && dedup__is_word_char((unsigned char)pcHay[uI + uNLen]))
    {
      continue;
    }
    return DM_TRUE;
  }
  return DM_FALSE;
}

static size_t dedup__trimmed_span(dm_in const char *pcText, dm_out const char **ppcStartOut)
{
  size_t uLen = 0u;
  size_t uL = 0u;
  size_t uR = 0u;

  if (NULL != ppcStartOut)
  {
    *ppcStartOut = pcText;
  }
  if ((NULL == pcText) || ('\0' == pcText[0]))
  {
    return 0u;
  }
  uLen = strlen(pcText);
  uR = uLen;
  while ((uL < uR) && dedup__is_ascii_space((unsigned char)pcText[uL]))
  {
    uL++;
  }
  while ((uR > uL) && dedup__is_ascii_space((unsigned char)pcText[uR - 1u]))
  {
    uR--;
  }
  if (NULL != ppcStartOut)
  {
    *ppcStartOut = pcText + uL;
  }
  return uR - uL;
}

static uint64 dedup__fnv1a(dm_in const char *pcData, dm_in size_t uLen)
{
  uint64 u64H = 14695981039346656037ULL;
  size_t uI = 0u;
  for (uI = 0u; uI < uLen; uI++)
  {
    u64H ^= (uint64)(unsigned char)pcData[uI];
    u64H *= 1099511628211ULL;
  }
  return u64H;
}

static bool_t dedup__line_trim(dm_in const char *pcText, dm_in size_t uStart, dm_in size_t uEnd,
                               dm_out size_t *puLOut, dm_out size_t *puROut)
{
  size_t uL = uStart;
  size_t uR = uEnd;
  while ((uL < uR) && dedup__is_line_ws((unsigned char)pcText[uL]))
  {
    uL++;
  }
  while ((uR > uL) && dedup__is_line_ws((unsigned char)pcText[uR - 1u]))
  {
    uR--;
  }
  *puLOut = uL;
  *puROut = uR;
  return (uR > uL) ? DM_TRUE : DM_FALSE;
}

static bool_t dedup__find_first_last_lines(dm_in const char *pcText, dm_in size_t uBegin,
                                           dm_in size_t uEnd, dm_out size_t *puFirstS,
                                           dm_out size_t *puFirstE, dm_out size_t *puLastS,
                                           dm_out size_t *puLastE)
{
  size_t uPos = uBegin;
  bool_t bFound = DM_FALSE;

  *puFirstS = 0u;
  *puFirstE = 0u;
  *puLastS = 0u;
  *puLastE = 0u;
  while (uPos < uEnd)
  {
    const char *pcNl = (const char *)memchr(pcText + uPos, '\n', uEnd - uPos);
    size_t uLineE = (NULL != pcNl) ? (size_t)(pcNl - pcText) : uEnd;
    size_t uTL = 0u;
    size_t uTR = 0u;
    if (dedup__line_trim(pcText, uPos, uLineE, &uTL, &uTR))
    {
      if (DM_FALSE == bFound)
      {
        *puFirstS = uPos;
        *puFirstE = uLineE;
        bFound = DM_TRUE;
      }
      *puLastS = uPos;
      *puLastE = uLineE;
    }
    if (NULL == pcNl)
    {
      break;
    }
    uPos = uLineE + 1u;
  }
  return bFound;
}

static bool_t dedup__has_inner_fence(dm_in const char *pcText, dm_in size_t uBegin,
                                     dm_in size_t uEnd)
{
  size_t uPos = uBegin;
  while (uPos < uEnd)
  {
    const char *pcNl = (const char *)memchr(pcText + uPos, '\n', uEnd - uPos);
    size_t uLineE = (NULL != pcNl) ? (size_t)(pcNl - pcText) : uEnd;
    size_t uTL = 0u;
    size_t uTR = 0u;
    if (dedup__line_trim(pcText, uPos, uLineE, &uTL, &uTR) && ((uTR - uTL) >= 3u) &&
        (0 == memcmp(pcText + uTL, "```", 3u)))
    {
      return DM_TRUE;
    }
    if (NULL == pcNl)
    {
      break;
    }
    uPos = uLineE + 1u;
  }
  return DM_FALSE;
}

static bool_t dedup__line_is_std_nowake(dm_in const char *pcLine, dm_in size_t uLen)
{
  const char *const apcBracket[] = {
      "[no-wake]", "[no_wake]", "[nowake]", "[noreply]", "[no-reply]", "[no_reply]",
  };
  const char *const apcBare[] = {
      "no_reply", "no-reply", "noreply", "no_wake", "no-wake",
  };
  size_t uI = 0u;

  for (uI = 0u; uI < (sizeof(apcBracket) / sizeof(apcBracket[0])); uI++)
  {
    size_t uTokLen = strlen(apcBracket[uI]);
    if ((uLen >= uTokLen) && dedup__ascii_ieq_n(pcLine, apcBracket[uI], uTokLen) &&
        ((uLen == uTokLen) || (' ' == pcLine[uTokLen]) || ('\t' == pcLine[uTokLen])))
    {
      return DM_TRUE;
    }
  }
  for (uI = 0u; uI < (sizeof(apcBare) / sizeof(apcBare[0])); uI++)
  {
    size_t uTokLen = strlen(apcBare[uI]);
    if ((uLen == uTokLen) && dedup__ascii_ieq_n(pcLine, apcBare[uI], uTokLen))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t dedup__kv_key_valid(dm_in const char *pcKey, dm_in size_t uLen)
{
  size_t uI = 0u;
  if ((0u == uLen) || (!isalpha((int)(unsigned char)pcKey[0])))
  {
    return DM_FALSE;
  }
  for (uI = 1u; uI < uLen; uI++)
  {
    unsigned char ucCh = (unsigned char)pcKey[uI];
    if ((!isalnum((int)ucCh)) && ('_' != ucCh) && ('-' != ucCh) && ('.' != ucCh))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static bool_t dedup__line_is_no_reply_kv(dm_in const char *pcLine, dm_in size_t uLen)
{
  size_t uPos = 0u;
  uint32 u32TokCnt = 0u;
  bool_t bSawTrue = DM_FALSE;
  bool_t bSawOther = DM_FALSE;

  if ((0u == uLen) || ('>' == pcLine[0]))
  {
    return DM_FALSE;
  }
  while (uPos < uLen)
  {
    size_t uTokS = 0u;
    size_t uTokE = 0u;
    const char *pcEq = NULL;
    size_t uKLen = 0u;
    size_t uVLen = 0u;
    while ((uPos < uLen) &&
           (dedup__is_line_ws((unsigned char)pcLine[uPos]) || (';' == pcLine[uPos])))
    {
      uPos++;
    }
    if (uPos >= uLen)
    {
      break;
    }
    uTokS = uPos;
    while ((uPos < uLen) && (!dedup__is_line_ws((unsigned char)pcLine[uPos])) &&
           (';' != pcLine[uPos]))
    {
      uPos++;
    }
    uTokE = uPos;
    pcEq = (const char *)memchr(pcLine + uTokS, '=', uTokE - uTokS);
    if (NULL == pcEq)
    {
      return DM_FALSE;
    }
    uKLen = (size_t)(pcEq - (pcLine + uTokS));
    uVLen = (uTokE - uTokS) - uKLen - 1u;
    if ((!dedup__kv_key_valid(pcLine + uTokS, uKLen)) || (0u == uVLen))
    {
      return DM_FALSE;
    }
    u32TokCnt++;
    if ((15u == uKLen) && dedup__ascii_ieq_n(pcLine + uTokS, "no_reply_needed", 15u))
    {
      if ((4u == uVLen) && dedup__ascii_ieq_n(pcEq + 1, "true", 4u))
      {
        bSawTrue = DM_TRUE;
      }
      else
      {
        bSawOther = DM_TRUE;
      }
    }
  }
  return ((u32TokCnt > 0u) && (DM_TRUE == bSawTrue) && (DM_FALSE == bSawOther)) ? DM_TRUE
                                                                                : DM_FALSE;
}

static bool_t dedup__check_extra_line(dm_in const char *pcText, dm_in size_t uStart,
                                      dm_in size_t uEnd, dm_in bool_t bUnwrapped)
{
  size_t uTL = 0u;
  size_t uTR = 0u;
  const char *pcLine = NULL;
  size_t uLen = 0u;

  if (!dedup__line_trim(pcText, uStart, uEnd, &uTL, &uTR))
  {
    return DM_FALSE;
  }
  pcLine = pcText + uTL;
  uLen = uTR - uTL;
  if ('>' == pcLine[0])
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == bUnwrapped) && dedup__line_is_std_nowake(pcLine, uLen))
  {
    return DM_TRUE;
  }
  return dedup__line_is_no_reply_kv(pcLine, uLen);
}

static bool_t dedup__body_has_task_ref(dm_in const char *pcBody, dm_in int64 i64TaskID,
                                       dm_in const char *pcTaskUID)
{
  char acIdTok[32];
  size_t uIdLen = 0u;
  size_t uBodyLen = strlen(pcBody);
  const char *pcCur = pcBody;

  (void)snprintf(acIdTok, sizeof(acIdTok), "#%lld", (long long)i64TaskID);
  uIdLen = strlen(acIdTok);
  while (NULL != (pcCur = strstr(pcCur, acIdTok)))
  {
    size_t uOff = (size_t)(pcCur - pcBody);
    bool_t bPreOk =
        ((0u == uOff) || (!isalnum((int)(unsigned char)pcBody[uOff - 1u]))) ? DM_TRUE : DM_FALSE;
    bool_t bPostOk =
        (((uOff + uIdLen) >= uBodyLen) || (!isdigit((int)(unsigned char)pcBody[uOff + uIdLen])))
            ? DM_TRUE
            : DM_FALSE;
    if ((DM_TRUE == bPreOk) && (DM_TRUE == bPostOk))
    {
      return DM_TRUE;
    }
    pcCur++;
  }
  if ((NULL != pcTaskUID) && ('\0' != pcTaskUID[0]))
  {
    size_t uUidLen = strlen(pcTaskUID);
    pcCur = pcBody;
    while (NULL != (pcCur = strstr(pcCur, pcTaskUID)))
    {
      size_t uOff = (size_t)(pcCur - pcBody);
      bool_t bPreOk = ((0u == uOff) || (!dedup__is_word_char((unsigned char)pcBody[uOff - 1u])))
                          ? DM_TRUE
                          : DM_FALSE;
      bool_t bPostOk = (((uOff + uUidLen) >= uBodyLen) ||
                        (!dedup__is_word_char((unsigned char)pcBody[uOff + uUidLen])))
                           ? DM_TRUE
                           : DM_FALSE;
      if ((DM_TRUE == bPreOk) && (DM_TRUE == bPostOk))
      {
        return DM_TRUE;
      }
      pcCur++;
    }
  }
  return DM_FALSE;
}

/* ======================== 公开接口实现 ======================== */

void bf_chat_wake_dedup_init(void)
{
  if (DM_TRUE == s_bDedupMuInited)
  {
    dm_mutex_destroy(&s_stDedupMu);
    s_bDedupMuInited = DM_FALSE;
  }
  memset(s_astTaskRing, 0, sizeof(s_astTaskRing));
  memset(s_astPayloadRing, 0, sizeof(s_astPayloadRing));
  memset(s_astReasonRing, 0, sizeof(s_astReasonRing));
  memset(s_astTaskStatusRing, 0, sizeof(s_astTaskStatusRing));
  memset(&s_stWakeDedupRl, 0, sizeof(s_stWakeDedupRl));
  s_u32ReasonSeq = 0u;
  if (0 == dm_mutex_init(&s_stDedupMu))
  {
    s_bDedupMuInited = DM_TRUE;
  }
}

void bf_chat_wake_dedup_fini(void)
{
  dedup__lock();
  memset(s_astTaskRing, 0, sizeof(s_astTaskRing));
  memset(s_astPayloadRing, 0, sizeof(s_astPayloadRing));
  memset(s_astReasonRing, 0, sizeof(s_astReasonRing));
  memset(s_astTaskStatusRing, 0, sizeof(s_astTaskStatusRing));
  memset(&s_stWakeDedupRl, 0, sizeof(s_stWakeDedupRl));
  s_u32ReasonSeq = 0u;
  dedup__unlock();
  if (DM_TRUE == s_bDedupMuInited)
  {
    dm_mutex_destroy(&s_stDedupMu);
    s_bDedupMuInited = DM_FALSE;
  }
}

bool_t bf_chat_wake_dedup_is_urgent(dm_in const char *pcText)
{
  const char *const apcPrefixes[] = {
      "[TURN_FAULT ", "[BOOT_ORPHAN_TASKS ", "[P0", "[URGENT", "[STOP", "[ABORT", "[BLOCKED",
      "[REJECT",
  };
  const char *const apcTokens[] = {
      "P0a",
      "P0b",
      "P0c",
      "status=BLOCKED",
      "status=FAIL",
      "status=FAILED",
      "status=REJECT",
      "status=REJECTED",
      "verdict=FAIL",
      "verdict=FAILED",
      "verdict=REJECT",
      "verdict=REJECTED",
  };
  size_t uLen = 0u;
  size_t uI = 0u;

  if ((NULL == pcText) || ('\0' == pcText[0]))
  {
    return DM_FALSE;
  }
  uLen = strlen(pcText);
  for (uI = 0u; uI < (sizeof(apcPrefixes) / sizeof(apcPrefixes[0])); uI++)
  {
    if (dedup__contains_icase(pcText, uLen, apcPrefixes[uI], DM_FALSE))
    {
      return DM_TRUE;
    }
  }
  for (uI = 0u; uI < (sizeof(apcTokens) / sizeof(apcTokens[0])); uI++)
  {
    if (dedup__contains_icase(pcText, uLen, apcTokens[uI], DM_TRUE))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bool_t bf_chat_wake_dedup_has_extra_nowake(dm_in const char *pcText)
{
  size_t uLen = 0u;
  size_t uFirstS = 0u;
  size_t uFirstE = 0u;
  size_t uLastS = 0u;
  size_t uLastE = 0u;
  size_t uFirstTL = 0u;
  size_t uFirstTR = 0u;
  size_t uLastTL = 0u;
  size_t uLastTR = 0u;
  bool_t bUnwrapped = DM_FALSE;

  if ((NULL == pcText) || ('\0' == pcText[0]) || bf_chat_wake_dedup_is_urgent(pcText))
  {
    return DM_FALSE;
  }
  uLen = strlen(pcText);
  if (!dedup__find_first_last_lines(pcText, 0u, uLen, &uFirstS, &uFirstE, &uLastS, &uLastE))
  {
    return DM_FALSE;
  }
  if ((uFirstS != uLastS) && dedup__line_trim(pcText, uFirstS, uFirstE, &uFirstTL, &uFirstTR) &&
      dedup__line_trim(pcText, uLastS, uLastE, &uLastTL, &uLastTR) &&
      ((uFirstTR - uFirstTL) >= 3u) && (0 == memcmp(pcText + uFirstTL, "```", 3u)) &&
      ((uLastTR - uLastTL) == 3u) && (0 == memcmp(pcText + uLastTL, "```", 3u)) &&
      ((uFirstE + 1u) < uLastS) && (!dedup__has_inner_fence(pcText, uFirstE + 1u, uLastS)))
  {
    bUnwrapped = DM_TRUE;
    if (!dedup__find_first_last_lines(pcText, uFirstE + 1u, uLastS, &uFirstS, &uFirstE, &uLastS,
                                      &uLastE))
    {
      return DM_FALSE;
    }
  }
  if (dedup__check_extra_line(pcText, uFirstS, uFirstE, bUnwrapped))
  {
    return DM_TRUE;
  }
  if (uLastS != uFirstS)
  {
    return dedup__check_extra_line(pcText, uLastS, uLastE, bUnwrapped);
  }
  return DM_FALSE;
}

void bf_chat_wake_dedup_record_task_wake(dm_in int64 i64ProjID, dm_in int64 i64ConvID,
                                         dm_in int64 i64SenderBotID, dm_in int64 i64TargetBotID,
                                         dm_in int64 i64TaskID, dm_in const char *pcTaskUID,
                                         dm_in uint32 u32TaskBodyLen, dm_in int64 i64NowMs)
{
  int64 i64Ts = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();
  int32 i32Slot = -1;
  uint32 u32Victim = 0u;
  int64 i64Oldest = INT64_MAX;
  uint32 u32I = 0u;
  bf_dedup_task_ent_st *pstDst = NULL;

  if ((i64ConvID <= 0) || (i64SenderBotID <= 0) || (i64TargetBotID <= 0) || (i64TaskID <= 0) ||
      (0u == u32TaskBodyLen))
  {
    return;
  }
  dedup__lock();
  for (u32I = 0u; u32I < BF_DEDUP_SLOTS; u32I++)
  {
    bf_dedup_task_ent_st *pstE = &s_astTaskRing[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64ConvID == i64ConvID) &&
        (pstE->i64SenderBotID == i64SenderBotID) && (pstE->i64TargetBotID == i64TargetBotID) &&
        (pstE->i64TaskID == i64TaskID))
    {
      i32Slot = (int32)u32I;
      break;
    }
    if ((DM_FALSE == pstE->bUsed) && (i32Slot < 0))
    {
      i32Slot = (int32)u32I;
    }
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64StampMs < i64Oldest))
    {
      i64Oldest = pstE->i64StampMs;
      u32Victim = u32I;
    }
  }
  pstDst = &s_astTaskRing[(i32Slot >= 0) ? (uint32)i32Slot : u32Victim];
  memset(pstDst, 0, sizeof(*pstDst));
  pstDst->bUsed = DM_TRUE;
  pstDst->i64ProjID = i64ProjID;
  pstDst->i64ConvID = i64ConvID;
  pstDst->i64SenderBotID = i64SenderBotID;
  pstDst->i64TargetBotID = i64TargetBotID;
  pstDst->i64TaskID = i64TaskID;
  if (NULL != pcTaskUID)
  {
    bf_str_copy(pstDst->acTaskUID, sizeof(pstDst->acTaskUID), pcTaskUID);
  }
  pstDst->u32TaskBodyLen = u32TaskBodyLen;
  pstDst->i64StampMs = i64Ts;
  dedup__unlock();
}

void bf_chat_wake_dedup_clear_task(dm_in int64 i64ProjID, dm_in int64 i64TaskID)
{
  uint32 u32I = 0u;
  if (i64TaskID <= 0)
  {
    return;
  }
  dedup__lock();
  for (u32I = 0u; u32I < BF_DEDUP_SLOTS; u32I++)
  {
    if ((DM_TRUE == s_astTaskRing[u32I].bUsed) && (s_astTaskRing[u32I].i64TaskID == i64TaskID) &&
        ((i64ProjID <= 0) || (s_astTaskRing[u32I].i64ProjID == i64ProjID)))
    {
      memset(&s_astTaskRing[u32I], 0, sizeof(s_astTaskRing[u32I]));
    }
  }
  dedup__unlock();
}

bool_t bf_chat_wake_dedup_match_task_chat(dm_in int64 i64ConvID, dm_in int64 i64SenderBotID,
                                          dm_in int64 i64TargetBotID, dm_in const char *pcBodyText,
                                          dm_in int64 i64NowMs, dm_out int64 *pi64MatchedTaskIDOut)
{
  const char *pcTrim = NULL;
  size_t uTrimLen = 0u;
  int64 i64Now = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();
  int64 i64HitTask = 0;
  bool_t bHit = DM_FALSE;
  uint32 u32I = 0u;

  if (NULL != pi64MatchedTaskIDOut)
  {
    *pi64MatchedTaskIDOut = 0;
  }
  if ((i64ConvID <= 0) || (i64SenderBotID <= 0) || (i64TargetBotID <= 0) || (NULL == pcBodyText))
  {
    return DM_FALSE;
  }
  uTrimLen = dedup__trimmed_span(pcBodyText, &pcTrim);
  if (0u == uTrimLen)
  {
    return DM_FALSE;
  }
  dedup__lock();
  for (u32I = 0u; u32I < BF_DEDUP_SLOTS; u32I++)
  {
    bf_dedup_task_ent_st *pstE = &s_astTaskRing[u32I];
    int64 i64Elapsed = 0;
    if ((DM_FALSE == pstE->bUsed) || (pstE->i64ConvID != i64ConvID) ||
        (pstE->i64SenderBotID != i64SenderBotID) || (pstE->i64TargetBotID != i64TargetBotID) ||
        (0u == pstE->u32TaskBodyLen))
    {
      continue;
    }
    i64Elapsed = i64Now - pstE->i64StampMs;
    if ((i64Elapsed >= BF_CHAT_TASK_CHAT_COALESCE_TTL_MS) ||
        (i64Elapsed <= -BF_CHAT_TASK_CHAT_COALESCE_TTL_MS))
    {
      memset(pstE, 0, sizeof(*pstE));
      continue;
    }
    if ((i64Elapsed < 0) ||
        (uTrimLen > ((size_t)pstE->u32TaskBodyLen + (size_t)BF_CHAT_TASK_CHAT_EXTRA_LEN_MAX)))
    {
      continue;
    }
    if (dedup__body_has_task_ref(pcBodyText, pstE->i64TaskID, pstE->acTaskUID))
    {
      i64HitTask = pstE->i64TaskID;
      bHit = DM_TRUE;
      break;
    }
  }
  dedup__unlock();
  if ((DM_TRUE == bHit) && (NULL != pi64MatchedTaskIDOut))
  {
    *pi64MatchedTaskIDOut = i64HitTask;
  }
  return bHit;
}

bool_t bf_chat_wake_dedup_is_dup_payload(dm_in int64 i64ConvID, dm_in int64 i64SenderBotID,
                                         dm_in int64 i64TargetBotID, dm_in const char *pcBodyText,
                                         dm_in int64 i64NowMs)
{
  const char *pcTrim = NULL;
  size_t uTrimLen = 0u;
  uint64 u64Hash = 0u;
  int64 i64Now = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();
  bool_t bHit = DM_FALSE;
  uint32 u32I = 0u;

  if ((i64ConvID <= 0) || (i64SenderBotID <= 0) || (i64TargetBotID <= 0) || (NULL == pcBodyText))
  {
    return DM_FALSE;
  }
  uTrimLen = dedup__trimmed_span(pcBodyText, &pcTrim);
  if (0u == uTrimLen)
  {
    return DM_FALSE;
  }
  u64Hash = dedup__fnv1a(pcTrim, uTrimLen);
  dedup__lock();
  for (u32I = 0u; u32I < BF_DEDUP_SLOTS; u32I++)
  {
    const bf_dedup_payload_ent_st *pstE = &s_astPayloadRing[u32I];
    int64 i64Elapsed = 0;
    if ((DM_FALSE == pstE->bUsed) || (pstE->i64ConvID != i64ConvID) ||
        (pstE->i64SenderBotID != i64SenderBotID) || (pstE->i64TargetBotID != i64TargetBotID) ||
        (pstE->u64Fnv1a != u64Hash) || (pstE->u32TrimLen != (uint32)uTrimLen))
    {
      continue;
    }
    i64Elapsed = i64Now - pstE->i64StampMs;
    if ((i64Elapsed >= 0) && (i64Elapsed < BF_CHAT_PAYLOAD_DEDUP_TTL_MS))
    {
      bHit = DM_TRUE;
      break;
    }
  }
  dedup__unlock();
  return bHit;
}

void bf_chat_wake_dedup_record_payload(dm_in int64 i64ProjID, dm_in int64 i64ConvID,
                                       dm_in int64 i64SenderBotID, dm_in int64 i64TargetBotID,
                                       dm_in const char *pcBodyText, dm_in int64 i64NowMs)
{
  const char *pcTrim = NULL;
  size_t uTrimLen = 0u;
  uint64 u64Hash = 0u;
  int64 i64Now = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();
  int32 i32Slot = -1;
  uint32 u32Victim = 0u;
  int64 i64Oldest = INT64_MAX;
  uint32 u32I = 0u;
  bf_dedup_payload_ent_st *pstDst = NULL;

  if ((i64ConvID <= 0) || (i64SenderBotID <= 0) || (i64TargetBotID <= 0) || (NULL == pcBodyText))
  {
    return;
  }
  uTrimLen = dedup__trimmed_span(pcBodyText, &pcTrim);
  if (0u == uTrimLen)
  {
    return;
  }
  u64Hash = dedup__fnv1a(pcTrim, uTrimLen);
  dedup__lock();
  for (u32I = 0u; u32I < BF_DEDUP_SLOTS; u32I++)
  {
    bf_dedup_payload_ent_st *pstE = &s_astPayloadRing[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64ConvID == i64ConvID) &&
        (pstE->i64SenderBotID == i64SenderBotID) && (pstE->i64TargetBotID == i64TargetBotID) &&
        (pstE->u64Fnv1a == u64Hash) && (pstE->u32TrimLen == (uint32)uTrimLen))
    {
      i32Slot = (int32)u32I;
      break;
    }
    if ((DM_FALSE == pstE->bUsed) && (i32Slot < 0))
    {
      i32Slot = (int32)u32I;
    }
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64StampMs < i64Oldest))
    {
      i64Oldest = pstE->i64StampMs;
      u32Victim = u32I;
    }
  }
  pstDst = &s_astPayloadRing[(i32Slot >= 0) ? (uint32)i32Slot : u32Victim];
  pstDst->bUsed = DM_TRUE;
  pstDst->i64ProjID = i64ProjID;
  pstDst->i64ConvID = i64ConvID;
  pstDst->i64SenderBotID = i64SenderBotID;
  pstDst->i64TargetBotID = i64TargetBotID;
  pstDst->u64Fnv1a = u64Hash;
  pstDst->u32TrimLen = (uint32)uTrimLen;
  pstDst->i64StampMs = i64Now;
  dedup__unlock();
}

void bf_chat_wake_dedup_record_reason(dm_in int64 i64MsgID, dm_in const char *pcReason,
                                      dm_in int64 i64ConvID, dm_in int64 i64SenderBotID,
                                      dm_in int64 i64TargetBotID, dm_in int64 i64TaskID)
{
  int32 i32Slot = -1;
  uint32 u32Victim = 0u;
  uint32 u32Oldest = UINT32_MAX;
  uint32 u32I = 0u;
  bf_dedup_reason_ent_st *pstDst = NULL;

  if ((i64MsgID <= 0) || (NULL == pcReason) || ('\0' == pcReason[0]))
  {
    return;
  }
  dedup__lock();
  for (u32I = 0u; u32I < BF_DEDUP_SLOTS; u32I++)
  {
    bf_dedup_reason_ent_st *pstE = &s_astReasonRing[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64MsgID == i64MsgID))
    {
      i32Slot = (int32)u32I;
      break;
    }
    if ((DM_FALSE == pstE->bUsed) && (i32Slot < 0))
    {
      i32Slot = (int32)u32I;
    }
    if ((DM_TRUE == pstE->bUsed) && (pstE->u32Seq < u32Oldest))
    {
      u32Oldest = pstE->u32Seq;
      u32Victim = u32I;
    }
  }
  pstDst = &s_astReasonRing[(i32Slot >= 0) ? (uint32)i32Slot : u32Victim];
  pstDst->bUsed = DM_TRUE;
  pstDst->i64MsgID = i64MsgID;
  bf_str_copy(pstDst->acReason, sizeof(pstDst->acReason), pcReason);
  pstDst->u32Seq = ++s_u32ReasonSeq;
  dedup__unlock();

  BF_DFX_INFO_RL(
      &s_stWakeDedupRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u,
      (&(bf_dfx_ctx_st){
          .pcOp = "WAKE_DEDUP_COALESCED", .i64ConvID = i64ConvID, .i64BotID = i64TargetBotID}),
      "rule=%s conv=%lld sender=%lld target=%lld task=%lld", pcReason, (long long)i64ConvID,
      (long long)i64SenderBotID, (long long)i64TargetBotID, (long long)i64TaskID);
}

bool_t bf_chat_wake_dedup_consume_reason(dm_in int64 i64MsgID, dm_out char *pcReasonOut,
                                         dm_in size_t uReasonCap)
{
  uint32 u32I = 0u;
  bool_t bHit = DM_FALSE;

  if ((NULL != pcReasonOut) && (uReasonCap > 0u))
  {
    pcReasonOut[0] = '\0';
  }
  if (i64MsgID <= 0)
  {
    return DM_FALSE;
  }
  dedup__lock();
  for (u32I = 0u; u32I < BF_DEDUP_SLOTS; u32I++)
  {
    if ((DM_TRUE == s_astReasonRing[u32I].bUsed) && (s_astReasonRing[u32I].i64MsgID == i64MsgID))
    {
      if ((NULL != pcReasonOut) && (uReasonCap > 0u))
      {
        bf_str_copy(pcReasonOut, uReasonCap, s_astReasonRing[u32I].acReason);
      }
      memset(&s_astReasonRing[u32I], 0, sizeof(s_astReasonRing[u32I]));
      bHit = DM_TRUE;
      break;
    }
  }
  dedup__unlock();
  return bHit;
}

void bf_chat_wake_dedup_reset_proj(dm_in int64 i64ProjID, dm_in bool_t bClearTaskRing)
{
  uint32 u32I = 0u;
  dedup__lock();
  for (u32I = 0u; u32I < BF_DEDUP_SLOTS; u32I++)
  {
    if ((DM_TRUE == s_astPayloadRing[u32I].bUsed) &&
        ((i64ProjID <= 0) || (s_astPayloadRing[u32I].i64ProjID == i64ProjID)))
    {
      memset(&s_astPayloadRing[u32I], 0, sizeof(s_astPayloadRing[u32I]));
    }
  }
  if (DM_TRUE == bClearTaskRing)
  {
    for (u32I = 0u; u32I < BF_DEDUP_SLOTS; u32I++)
    {
      if ((DM_TRUE == s_astTaskRing[u32I].bUsed) &&
          ((i64ProjID <= 0) || (s_astTaskRing[u32I].i64ProjID == i64ProjID)))
      {
        memset(&s_astTaskRing[u32I], 0, sizeof(s_astTaskRing[u32I]));
      }
      if ((DM_TRUE == s_astTaskStatusRing[u32I].bUsed) &&
          ((i64ProjID <= 0) || (s_astTaskStatusRing[u32I].i64ProjID == i64ProjID)))
      {
        memset(&s_astTaskStatusRing[u32I], 0, sizeof(s_astTaskStatusRing[u32I]));
      }
    }
  }
  dedup__unlock();
}

bool_t bf_chat_wake_dedup_check_mark_task_status(dm_in int64 i64ProjID, dm_in int64 i64TaskID,
                                                 dm_in const char *pcStatus,
                                                 dm_in int64 i64TargetBotID, dm_in int64 i64NowMs)
{
  char acNorm[24];
  size_t uLen = 0u;
  size_t uI = 0u;
  const char *pcTrim = NULL;
  int64 i64Now = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();
  int32 i32Slot = -1;
  uint32 u32Victim = 0u;
  int64 i64Oldest = INT64_MAX;
  uint32 u32I = 0u;
  bf_dedup_task_status_ent_st *pstDst = NULL;

  if ((i64TaskID <= 0) || (i64TargetBotID <= 0) || (NULL == pcStatus) || ('\0' == pcStatus[0]))
  {
    return DM_FALSE;
  }
  uLen = dedup__trimmed_span(pcStatus, &pcTrim);
  if ((0u == uLen) || (uLen >= sizeof(acNorm)))
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < uLen; uI++)
  {
    acNorm[uI] = (char)toupper((int)(unsigned char)pcTrim[uI]);
  }
  acNorm[uLen] = '\0';

  dedup__lock();
  for (u32I = 0u; u32I < BF_DEDUP_SLOTS; u32I++)
  {
    bf_dedup_task_status_ent_st *pstE = &s_astTaskStatusRing[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64TaskID == i64TaskID) &&
        (pstE->i64TargetBotID == i64TargetBotID) && (0 == strcmp(pstE->acStatus, acNorm)))
    {
      int64 i64Elapsed = i64Now - pstE->i64StampMs;
      if ((i64Elapsed >= 0) && (i64Elapsed < BF_CHAT_TASK_STATUS_DEDUP_TTL_MS))
      {
        dedup__unlock();
        return DM_TRUE;
      }
      i32Slot = (int32)u32I;
      break;
    }
    if ((DM_FALSE == pstE->bUsed) && (i32Slot < 0))
    {
      i32Slot = (int32)u32I;
    }
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64StampMs < i64Oldest))
    {
      i64Oldest = pstE->i64StampMs;
      u32Victim = u32I;
    }
  }
  pstDst = &s_astTaskStatusRing[(i32Slot >= 0) ? (uint32)i32Slot : u32Victim];
  memset(pstDst, 0, sizeof(*pstDst));
  pstDst->bUsed = DM_TRUE;
  pstDst->i64ProjID = i64ProjID;
  pstDst->i64TaskID = i64TaskID;
  pstDst->i64TargetBotID = i64TargetBotID;
  bf_str_copy(pstDst->acStatus, sizeof(pstDst->acStatus), acNorm);
  pstDst->i64StampMs = i64Now;
  dedup__unlock();
  return DM_FALSE;
}

void bf_chat_wake_dedup_clear_task_status(dm_in int64 i64ProjID, dm_in int64 i64TaskID)
{
  uint32 u32I = 0u;
  if (i64TaskID <= 0)
  {
    return;
  }
  dedup__lock();
  for (u32I = 0u; u32I < BF_DEDUP_SLOTS; u32I++)
  {
    if ((DM_TRUE == s_astTaskStatusRing[u32I].bUsed) &&
        (s_astTaskStatusRing[u32I].i64TaskID == i64TaskID) &&
        ((i64ProjID <= 0) || (s_astTaskStatusRing[u32I].i64ProjID == i64ProjID)))
    {
      memset(&s_astTaskStatusRing[u32I], 0, sizeof(s_astTaskStatusRing[u32I]));
    }
  }
  dedup__unlock();
}
