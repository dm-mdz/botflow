/**
 ******************************************************************************
 * @file    bf_dfx_log.c
 * @brief   BF-477/BF-658 VRP / Comware 风格单行结构化 DFX 运维日志与线程安全
 *          60s 窗口限频实现。
 *          - 零堆分配（纯栈上格式化，零裸 malloc/free，零 OS 宏）；
 *          - dm_once_t + dm_mutex_t 串行化限频桶更新，出锁后格式化与落盘；
 *          - 单行安全清洗与全词表凭据防泄密脱敏，绝不打印密钥或 Token。
 ******************************************************************************
 */

#define DM_LOG_MOD "common.dfx"

#include "common/bf_dfx_log.h"
#include "common/bf_common_util.h"

#include <dm.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

typedef void (*bf_dfx_log_sink_fn)(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                   dm_io void *pvUser);

static dm_once_t g_stDfxRlOnce = DM_ONCE_INIT;
static dm_mutex_t g_stDfxRlMtx;
static uint64 g_u64DfxOverrideMonoMs = 0u;
static bf_dfx_log_sink_fn g_pfDfxSink = NULL;
static void *g_pvDfxSinkUser = NULL;

/* 测试可控时钟与输出观测钩子（不暴露于公开头文件，严守 BF-ARCH-16） */
void bf_dfx_log_set_mono_ms(dm_in uint64 u64NowMonoMs);
void bf_dfx_log_set_sink(dm_in bf_dfx_log_sink_fn pfSink, dm_io void *pvUser);

static void bf__dfx_rl_lock_init(void)
{
  (void)dm_mutex_init(&g_stDfxRlMtx);
}

static void bf__dfx_rl_lock(void)
{
  dm_once(&g_stDfxRlOnce, bf__dfx_rl_lock_init);
  dm_mutex_lock(&g_stDfxRlMtx);
}

static void bf__dfx_rl_unlock(void)
{
  dm_mutex_unlock(&g_stDfxRlMtx);
}

void bf_dfx_log_set_mono_ms(dm_in uint64 u64NowMonoMs)
{
  bf__dfx_rl_lock();
  g_u64DfxOverrideMonoMs = u64NowMonoMs;
  bf__dfx_rl_unlock();
}

void bf_dfx_log_set_sink(dm_in bf_dfx_log_sink_fn pfSink, dm_io void *pvUser)
{
  bf__dfx_rl_lock();
  g_pfDfxSink = pfSink;
  g_pvDfxSinkUser = pvUser;
  bf__dfx_rl_unlock();
}

static uint64 bf__dfx_now_mono_ms_locked(void)
{
  if (0u != g_u64DfxOverrideMonoMs)
  {
    return g_u64DfxOverrideMonoMs;
  }
  return (uint64)bf_now_mono_ms();
}

static int bf__dfx_vrp_severity(dm_in dm_log_level_et eLevel)
{
  switch (eLevel)
  {
  case DM_LOG_LEVEL_ERROR:
    return 3;
  case DM_LOG_LEVEL_WARN:
    return 4;
  case DM_LOG_LEVEL_INFO:
    return 6;
  case DM_LOG_LEVEL_DEBUG:
    return 7;
  default:
    return 6;
  }
}

static char bf__dfx_ascii_upper(dm_in char cCh)
{
  if ((cCh >= 'a') && (cCh <= 'z'))
  {
    return (char)(cCh - ('a' - 'A'));
  }
  return cCh;
}

static char bf__dfx_ascii_lower(dm_in char cCh)
{
  if ((cCh >= 'A') && (cCh <= 'Z'))
  {
    return (char)(cCh + ('a' - 'A'));
  }
  return cCh;
}

static bool_t bf__dfx_ascii_is_alpha(dm_in char cCh)
{
  return (((cCh >= 'a') && (cCh <= 'z')) || ((cCh >= 'A') && (cCh <= 'Z'))) ? DM_TRUE : DM_FALSE;
}

static bool_t bf__dfx_is_val_delim(dm_in char cCh)
{
  return (('\0' == cCh) || (' ' == cCh) || ('\t' == cCh) || ('\r' == cCh) || ('\n' == cCh) ||
          (',' == cCh) || (';' == cCh) || ('"' == cCh) || ('\'' == cCh))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf__dfx_is_tok_boundary(dm_in const char *pcBuf, dm_in size_t uPos)
{
  char cPrev = '\0';
  if (0u == uPos)
  {
    return DM_TRUE;
  }
  cPrev = pcBuf[uPos - 1u];
  return ((DM_TRUE == bf__dfx_is_val_delim(cPrev)) || ('=' == cPrev) || (':' == cPrev) ||
          ('(' == cPrev) || ('[' == cPrev) || ('{' == cPrev))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf__dfx_ci_prefix(dm_in const char *pcStr, dm_in const char *pcPref)
{
  size_t uI = 0u;
  for (uI = 0u; '\0' != pcPref[uI]; uI++)
  {
    if (('\0' == pcStr[uI]) || (bf__dfx_ascii_lower(pcStr[uI]) != bf__dfx_ascii_lower(pcPref[uI])))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static void bf__dfx_norm_mod(dm_in const char *pcMod, dm_out char *pcOut, dm_in size_t uCap)
{
  const char *pcSrc = NULL;
  size_t uOut = 0u;

  if ((NULL == pcOut) || (uCap < 2u))
  {
    return;
  }
  if ((NULL == pcMod) || ('\0' == pcMod[0]))
  {
    (void)snprintf(pcOut, uCap, "CORE");
    return;
  }
  if (NULL != strstr(pcMod, "mcp"))
  {
    (void)snprintf(pcOut, uCap, "MCP");
    return;
  }
  if (NULL != strstr(pcMod, "acp"))
  {
    (void)snprintf(pcOut, uCap, "ACP");
    return;
  }
  if (NULL != strstr(pcMod, "chat"))
  {
    (void)snprintf(pcOut, uCap, "CHAT");
    return;
  }
  if (NULL != strstr(pcMod, "push"))
  {
    (void)snprintf(pcOut, uCap, "PUSH");
    return;
  }
  if (NULL != strstr(pcMod, "voice"))
  {
    (void)snprintf(pcOut, uCap, "VOICE");
    return;
  }
  if (NULL != strstr(pcMod, "cluster"))
  {
    (void)snprintf(pcOut, uCap, "CLUSTER");
    return;
  }
  if (NULL != strstr(pcMod, "sec"))
  {
    (void)snprintf(pcOut, uCap, "SEC");
    return;
  }
  if (NULL != strstr(pcMod, "sync"))
  {
    (void)snprintf(pcOut, uCap, "SYNC");
    return;
  }
  if (NULL != strstr(pcMod, "workspace"))
  {
    (void)snprintf(pcOut, uCap, "WS");
    return;
  }
  if (NULL != strstr(pcMod, "task"))
  {
    (void)snprintf(pcOut, uCap, "TASK");
    return;
  }
  if ((NULL != strstr(pcMod, "rpc")) || (NULL != strstr(pcMod, "cuabr")))
  {
    (void)snprintf(pcOut, uCap, "RPC");
    return;
  }

  pcSrc = strrchr(pcMod, '.');
  pcSrc = (NULL != pcSrc) ? (pcSrc + 1) : pcMod;
  while (('\0' != *pcSrc) && ((uOut + 1u) < uCap))
  {
    char cCh = bf__dfx_ascii_upper(*pcSrc++);
    if (((cCh >= 'A') && (cCh <= 'Z')) || ((cCh >= '0') && (cCh <= '9')) || ('_' == cCh))
    {
      pcOut[uOut++] = cCh;
    }
  }
  if (0u == uOut)
  {
    (void)snprintf(pcOut, uCap, "CORE");
    return;
  }
  pcOut[uOut] = '\0';
}

static void bf__dfx_norm_op(dm_in const char *pcOp, dm_out char *pcOut, dm_in size_t uCap)
{
  size_t uOut = 0u;

  if ((NULL == pcOut) || (uCap < 2u))
  {
    return;
  }
  if ((NULL == pcOp) || ('\0' == pcOp[0]))
  {
    (void)snprintf(pcOut, uCap, "EVENT");
    return;
  }
  while (('\0' != *pcOp) && ((uOut + 1u) < uCap))
  {
    char cCh = *pcOp++;
    if (('.' == cCh) || ('-' == cCh) || ('/' == cCh) || (' ' == cCh))
    {
      pcOut[uOut++] = '_';
    }
    else
    {
      cCh = bf__dfx_ascii_upper(cCh);
      if (((cCh >= 'A') && (cCh <= 'Z')) || ((cCh >= '0') && (cCh <= '9')) || ('_' == cCh))
      {
        pcOut[uOut++] = cCh;
      }
    }
  }
  if (0u == uOut)
  {
    (void)snprintf(pcOut, uCap, "EVENT");
    return;
  }
  pcOut[uOut] = '\0';
}

static size_t bf__dfx_redact_bare_auth(dm_io char *pcBuf, dm_in size_t uLen, dm_in size_t uVal)
{
  size_t uSeg1End = uVal;
  bool_t bAllAlpha = DM_TRUE;

  while ((uSeg1End < uLen) && (DM_FALSE == bf__dfx_is_val_delim(pcBuf[uSeg1End])))
  {
    if (DM_FALSE == bf__dfx_ascii_is_alpha(pcBuf[uSeg1End]))
    {
      bAllAlpha = DM_FALSE;
    }
    uSeg1End++;
  }
  if ((DM_TRUE == bAllAlpha) && (uSeg1End > uVal) && (uSeg1End < uLen) && (' ' == pcBuf[uSeg1End]))
  {
    size_t uNext = uSeg1End;
    size_t uNextEnd = 0u;
    bool_t bIsKv = DM_FALSE;
    while ((uNext < uLen) && (' ' == pcBuf[uNext]))
    {
      uNext++;
    }
    uNextEnd = uNext;
    while ((uNextEnd < uLen) && (DM_FALSE == bf__dfx_is_val_delim(pcBuf[uNextEnd])))
    {
      if (('=' == pcBuf[uNextEnd]) || (':' == pcBuf[uNextEnd]))
      {
        bIsKv = DM_TRUE;
      }
      uNextEnd++;
    }
    if ((uNextEnd > uNext) && (DM_FALSE == bIsKv))
    {
      size_t uP = uNext;
      while (uP < uNextEnd)
      {
        pcBuf[uP++] = '*';
      }
      return uNextEnd;
    }
  }
  while (uVal < uSeg1End)
  {
    pcBuf[uVal++] = '*';
  }
  return uSeg1End;
}

static size_t bf__dfx_match_secret_key(dm_in const char *pcBuf, dm_in size_t uPos,
                                       dm_out bool_t *pbBareAuth)
{
  /* 复合认证方案前缀严格排在裸 authorization=/authorization: 之前（BF-658 P0-1） */
  static const char *const s_apcKeys[] = {
      "authorization=bearer ",
      "authorization:bearer ",
      "authorization: bearer ",
      "authorization=basic ",
      "authorization:basic ",
      "authorization: basic ",
      "authorization=",
      "authorization:",
      "bearer ",
      "x-botflow-token=",
      "x-botflow-token:",
      "x-api-key=",
      "x-api-key:",
      "cookie=",
      "cookie:",
      "session_token=",
      "access_token=",
      "refresh_token=",
      "private_key=",
      "token=",
      "api_key=",
      "apikey=",
      "secret=",
      "password=",
      "github_pat_",
      "ghp_",
      "gho_",
      "sk-",
  };
  uint32 u32K = 0u;

  *pbBareAuth = DM_FALSE;
  for (u32K = 0u; u32K < (uint32)(sizeof(s_apcKeys) / sizeof(s_apcKeys[0])); u32K++)
  {
    const char *pcKey = s_apcKeys[u32K];
    if (DM_FALSE == bf__dfx_ci_prefix(pcBuf + uPos, pcKey))
    {
      continue;
    }
    if (((0 == strcmp(pcKey, "sk-")) || (0 == strcmp(pcKey, "ghp_")) ||
         (0 == strcmp(pcKey, "gho_")) || (0 == strcmp(pcKey, "github_pat_"))) &&
        (DM_FALSE == bf__dfx_is_tok_boundary(pcBuf, uPos)))
    {
      continue;
    }
    if ((0 == strcmp(pcKey, "authorization=")) || (0 == strcmp(pcKey, "authorization:")))
    {
      *pbBareAuth = DM_TRUE;
    }
    return strlen(pcKey);
  }
  return 0u;
}

static uint32 bf__dfx_redact_pem_blocks(dm_io char *pcBuf)
{
  static const char s_acBegin[] = "-----BEGIN ";
  static const char s_acPrivTail[] = "PRIVATE KEY-----";
  static const char s_acEnd[] = "-----END ";
  static const char s_acRepl[] = "[REDACTED_PRIVATE_KEY]";
  const size_t uReplLen = sizeof(s_acRepl) - 1u;
  uint32 u32Cnt = 0u;
  size_t uPos = 0u;

  while ('\0' != pcBuf[uPos])
  {
    char *pcStart = strstr(pcBuf + uPos, s_acBegin);
    char *pcHdrEnd = NULL;
    char *pcNl = NULL;
    char *pcEnd = NULL;
    size_t uSpan = 0u;
    size_t uTailLen = 0u;

    if (NULL == pcStart)
    {
      break;
    }
    pcHdrEnd = strstr(pcStart + (sizeof(s_acBegin) - 1u), s_acPrivTail);
    pcNl = strchr(pcStart, '\n');
    if ((NULL == pcHdrEnd) || ((NULL != pcNl) && (pcHdrEnd > pcNl)) ||
        ((size_t)(pcHdrEnd - pcStart) > 64u))
    {
      uPos = (size_t)(pcStart - pcBuf) + (sizeof(s_acBegin) - 1u);
      continue;
    }
    pcEnd = strstr(pcHdrEnd + (sizeof(s_acPrivTail) - 1u), s_acEnd);
    if (NULL != pcEnd)
    {
      char *pcEndTail = strstr(pcEnd + (sizeof(s_acEnd) - 1u), s_acPrivTail);
      if ((NULL != pcEndTail) && ((size_t)(pcEndTail - pcEnd) <= 64u))
      {
        pcEnd = pcEndTail + (sizeof(s_acPrivTail) - 1u);
      }
      else
      {
        pcEnd = pcBuf + strlen(pcBuf);
      }
    }
    else
    {
      pcEnd = pcBuf + strlen(pcBuf);
    }
    uSpan = (size_t)(pcEnd - pcStart);
    if (uSpan >= uReplLen)
    {
      uTailLen = strlen(pcEnd);
      memcpy(pcStart, s_acRepl, uReplLen);
      memmove(pcStart + uReplLen, pcEnd, uTailLen + 1u);
      u32Cnt++;
      uPos = (size_t)(pcStart - pcBuf) + uReplLen;
    }
    else
    {
      memset(pcStart, '*', uSpan);
      u32Cnt++;
      uPos = (size_t)(pcEnd - pcBuf);
    }
  }
  return u32Cnt;
}

static bool_t bf__dfx_match_fixed_tok(dm_in const char *pcBuf, dm_in size_t uLen, dm_in size_t uPos,
                                      dm_out size_t *puEndOut)
{
  if (DM_FALSE == bf__dfx_is_tok_boundary(pcBuf, uPos))
  {
    return DM_FALSE;
  }
  if (((uPos + 35u) <= uLen) && (0 == strncmp(pcBuf + uPos, "AIza", 4u)))
  {
    size_t uE = uPos + 4u;
    while ((uE < uLen) &&
           (((pcBuf[uE] >= 'A') && (pcBuf[uE] <= 'Z')) ||
            ((pcBuf[uE] >= 'a') && (pcBuf[uE] <= 'z')) ||
            ((pcBuf[uE] >= '0') && (pcBuf[uE] <= '9')) || ('_' == pcBuf[uE]) || ('-' == pcBuf[uE])))
    {
      uE++;
    }
    if ((uE - uPos) >= 35u)
    {
      *puEndOut = uE;
      return DM_TRUE;
    }
  }
  if (((uPos + 20u) <= uLen) && (0 == strncmp(pcBuf + uPos, "AKIA", 4u)))
  {
    size_t uK = 4u;
    for (uK = 4u; uK < 20u; uK++)
    {
      char cC = pcBuf[uPos + uK];
      if (!(((cC >= 'A') && (cC <= 'Z')) || ((cC >= '0') && (cC <= '9'))))
      {
        return DM_FALSE;
      }
    }
    *puEndOut = uPos + 20u;
    return DM_TRUE;
  }
  return DM_FALSE;
}

static uint32 bf__dfx_redact_secrets(dm_io char *pcBuf)
{
  size_t uLen = strlen(pcBuf);
  size_t uPos = 0u;
  uint32 u32Cnt = 0u;

  while (uPos < uLen)
  {
    bool_t bBareAuth = DM_FALSE;
    size_t uMatchLen = 0u;
    size_t uVal = 0u;
    size_t uFixedEnd = 0u;

    if (DM_TRUE == bf__dfx_match_fixed_tok(pcBuf, uLen, uPos, &uFixedEnd))
    {
      size_t uP = uPos + 4u;
      while (uP < uFixedEnd)
      {
        pcBuf[uP++] = '*';
      }
      u32Cnt++;
      uPos = uFixedEnd;
      continue;
    }
    uMatchLen = bf__dfx_match_secret_key(pcBuf, uPos, &bBareAuth);
    if (0u == uMatchLen)
    {
      uPos++;
      continue;
    }
    uVal = uPos + uMatchLen;
    /* P2-3: 统一跳过紧跟在键后的可选空格与起始引号（覆盖 x-api-key: raw / cookie: sid=... /
     * token="abc"） */
    while ((uVal < uLen) && ((' ' == pcBuf[uVal]) || ('"' == pcBuf[uVal])))
    {
      uVal++;
    }
    if (DM_TRUE == bBareAuth)
    {
      size_t uNextPos = bf__dfx_redact_bare_auth(pcBuf, uLen, uVal);
      if (uNextPos > uVal)
      {
        u32Cnt++;
      }
      uPos = uNextPos;
      continue;
    }
    if ((uVal < uLen) && (DM_FALSE == bf__dfx_is_val_delim(pcBuf[uVal])))
    {
      u32Cnt++;
      while ((uVal < uLen) && (DM_FALSE == bf__dfx_is_val_delim(pcBuf[uVal])))
      {
        pcBuf[uVal++] = '*';
      }
    }
    uPos = uVal;
  }
  return u32Cnt;
}

uint32 bf_dfx_redact_text_inplace(dm_io char *pcBuf)
{
  uint32 u32Cnt = 0u;

  if ((NULL == pcBuf) || ('\0' == pcBuf[0]))
  {
    return 0u;
  }
  u32Cnt += bf__dfx_redact_pem_blocks(pcBuf);
  u32Cnt += bf__dfx_redact_secrets(pcBuf);
  return u32Cnt;
}

static void bf__dfx_sanitize_extra(dm_io char *pcBuf)
{
  size_t uI = 0u;

  if (NULL == pcBuf)
  {
    return;
  }
  for (uI = 0u; '\0' != pcBuf[uI]; uI++)
  {
    unsigned char uc = (unsigned char)pcBuf[uI];
    if ((uc < 0x20u) || (0x7Fu == uc))
    {
      pcBuf[uI] = ' ';
    }
  }
  bf__dfx_redact_secrets(pcBuf);
}

static void bf__dfx_emit_v(dm_in dm_log_level_et eLevel, dm_in const char *pcMod,
                           dm_in const char *pcFile, dm_in int iLine,
                           dm_in const bf_dfx_ctx_st *pstCtx, dm_in uint32 u32Suppressed,
                           dm_in const char *pcExtraFmt, dm_in va_list stAp)
{
  static const bf_dfx_ctx_st s_stZeroCtx = {0};
  const bf_dfx_ctx_st *pstC = (NULL != pstCtx) ? pstCtx : &s_stZeroCtx;
  dm_log_loc_st stLoc;
  bf_dfx_log_sink_fn pfSink = NULL;
  void *pvSinkUser = NULL;
  char acMod[16];
  char acOp[48];
  char acExtra[256];
  char acLine[640];
  int iHeadLen = 0;

  bf__dfx_norm_mod(pcMod, acMod, sizeof(acMod));
  bf__dfx_norm_op(pstC->pcOp, acOp, sizeof(acOp));
  acExtra[0] = '\0';
  if ((NULL != pcExtraFmt) && ('\0' != pcExtraFmt[0]))
  {
    (void)vsnprintf(acExtra, sizeof(acExtra), pcExtraFmt, stAp);
    bf__dfx_sanitize_extra(acExtra);
  }

  iHeadLen = snprintf(acLine, sizeof(acLine),
                      "%%%%01%s/%d/%s(l): conv=%lld bot=%lld turn=%lld slot=%u rc=%d ms=%lld",
                      acMod, bf__dfx_vrp_severity(eLevel), acOp, (long long)pstC->i64ConvID,
                      (long long)pstC->i64BotID, (long long)pstC->i64TurnID,
                      (unsigned)pstC->u32SlotID, (int)pstC->i32Rc, (long long)pstC->i64Ms);
  if ((iHeadLen > 0) && ((size_t)iHeadLen < sizeof(acLine)))
  {
    size_t uPos = (size_t)iHeadLen;
    if ((u32Suppressed > 0u) && (uPos < (sizeof(acLine) - 1u)))
    {
      int iN =
          snprintf(acLine + uPos, sizeof(acLine) - uPos, " suppressed=%u", (unsigned)u32Suppressed);
      if (iN > 0)
      {
        uPos += ((size_t)iN < (sizeof(acLine) - uPos)) ? (size_t)iN : (sizeof(acLine) - uPos - 1u);
      }
    }
    if (('\0' != acExtra[0]) && (uPos < (sizeof(acLine) - 1u)))
    {
      (void)snprintf(acLine + uPos, sizeof(acLine) - uPos, " %s", acExtra);
    }
  }

  bf__dfx_rl_lock();
  pfSink = g_pfDfxSink;
  pvSinkUser = g_pvDfxSinkUser;
  bf__dfx_rl_unlock();

  if (NULL != pfSink)
  {
    pfSink(eLevel, acLine, pvSinkUser);
  }
  stLoc.eLevel = eLevel;
  stLoc.pcMod = (NULL != pcMod) ? pcMod : DM_LOG_MOD;
  stLoc.pcFile = (NULL != pcFile) ? pcFile : __FILE__;
  stLoc.iLine = iLine;
  dm_log_write(&stLoc, "%s", acLine);
}

void bf_dfx_log_emit(dm_in dm_log_level_et eLevel, dm_in const char *pcMod,
                     dm_in const char *pcFile, dm_in int iLine, dm_in const bf_dfx_ctx_st *pstCtx,
                     dm_in const char *pcExtraFmt, ...)
{
  va_list stAp;

  if (!BF_DFX_LEVEL_ENABLED(eLevel))
  {
    return;
  }
  va_start(stAp, pcExtraFmt);
  bf__dfx_emit_v(eLevel, pcMod, pcFile, iLine, pstCtx, 0u, pcExtraFmt, stAp);
  va_end(stAp);
}

void bf_dfx_log_emit_rl(dm_in dm_log_level_et eLevel, dm_in const char *pcMod,
                        dm_in const char *pcFile, dm_in int iLine,
                        dm_io bf_dfx_rl_bucket_st *pstBucket, dm_in uint32 u32WindowMs,
                        dm_in uint32 u32Burst, dm_in const bf_dfx_ctx_st *pstCtx,
                        dm_in const char *pcExtraFmt, ...)
{
  uint32 u32Win = (u32WindowMs > 0u) ? u32WindowMs : BF_DFX_RL_DEFAULT_WIN_MS;
  uint32 u32Max = (u32Burst > 0u) ? u32Burst : 1u;
  uint32 u32PrevSup = 0u;
  bool_t bAllow = DM_TRUE;
  va_list stAp;

  if (!BF_DFX_LEVEL_ENABLED(eLevel))
  {
    return;
  }

  if (NULL != pstBucket)
  {
    uint64 u64Now = 0u;
    bf__dfx_rl_lock();
    u64Now = bf__dfx_now_mono_ms_locked();
    if ((0u == pstBucket->u64WindowStartMs) || (u64Now < pstBucket->u64WindowStartMs) ||
        ((u64Now - pstBucket->u64WindowStartMs) >= (uint64)u32Win))
    {
      u32PrevSup = pstBucket->u32Suppressed;
      pstBucket->u64WindowStartMs = u64Now;
      pstBucket->u32EmittedInWin = 1u;
      pstBucket->u32Suppressed = 0u;
      bAllow = DM_TRUE;
    }
    else if (pstBucket->u32EmittedInWin < u32Max)
    {
      pstBucket->u32EmittedInWin++;
      bAllow = DM_TRUE;
    }
    else
    {
      pstBucket->u32Suppressed++;
      bAllow = DM_FALSE;
    }
    bf__dfx_rl_unlock();
    if (DM_FALSE == bAllow)
    {
      return;
    }
  }

  va_start(stAp, pcExtraFmt);
  bf__dfx_emit_v(eLevel, pcMod, pcFile, iLine, pstCtx, u32PrevSup, pcExtraFmt, stAp);
  va_end(stAp);
}
