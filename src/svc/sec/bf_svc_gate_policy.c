/**
 ******************************************************************************
 * @file    bf_svc_gate_policy.c
 * @brief   M4 策略与内存令牌子模块（23 项高危命令防绕过词法归一化黑名单、
 *          词边界授权匹配缓存、代审批规则与 Bot 内存令牌常时间校验）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.sec.policy"

#include "bf_svc_sec_priv.h"
#include "common/bf_common_util.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

#define BF_SEC_GRANT_MAX 512u
#define BF_SEC_DELEGATE_MAX 256u
#define BF_SEC_TOKEN_MAX 512u
#define BF_SEC_BASE_CAP 128u

typedef struct bf_sec_grant_slot
{
  bool_t bUsed;
  int64 i64ProjID;
  int64 i64BotID;
  char acTool[128];
  char acPattern[128];
} bf_sec_grant_slot_st;

typedef struct bf_sec_delegate_slot
{
  bool_t bUsed;
  int64 i64ProjID;
  int64 i64BotID;
  uint32 u32ScopeMask;
  bool_t bEnabled;
} bf_sec_delegate_slot_st;

typedef struct bf_sec_token_slot
{
  bool_t bUsed;
  char acToken[BF_SEC_TOKEN_LEN + 1u];
  bf_sec_token_info_st stInfo;
  uint64 u64RevokeDeadlineMs;
} bf_sec_token_slot_st;

typedef struct bf_sec_policy_mgr
{
  bf_sec_grant_slot_st astGrants[BF_SEC_GRANT_MAX];
  bf_sec_delegate_slot_st astDelegates[BF_SEC_DELEGATE_MAX];
  bf_sec_token_slot_st astTokens[BF_SEC_TOKEN_MAX];
  int64 i64TokenClockOffsetMs;
} bf_sec_policy_mgr_st;

static bf_sec_policy_mgr_st g_stPolicyMgr;

/* 23 项高危命令黑名单（03 册 §1.4） */
static const char *const g_apcDangerousCmds[23] = {
    "rm",      "rmdir",    "del",    "erase",    "sudo",     "su",          "chmod",     "chown",
    "dd",      "mkfs",     "format", "diskpart", "shutdown", "reboot",      "poweroff",  "kill",
    "killall", "taskkill", "reg",    "netsh",    "bcdedit",  "remove-item", "clear-disk"};

void sec__policy_init(void)
{
  memset(&g_stPolicyMgr, 0, sizeof(g_stPolicyMgr));
}

void sec__policy_fini(void)
{
  dm_crypto_zero(g_stPolicyMgr.astTokens, sizeof(g_stPolicyMgr.astTokens));
  memset(&g_stPolicyMgr, 0, sizeof(g_stPolicyMgr));
}

static bool_t pol__ascii_ieq_n(dm_in const char *pcA, dm_in const char *pcB, dm_in size_t uLen)
{
  size_t uI = 0u;

  for (uI = 0u; uI < uLen; uI++)
  {
    if (bf_ascii_lower(pcA[uI]) != bf_ascii_lower(pcB[uI]))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

/* ======================== 授权与代审批内存缓存 ======================== */

void sec__grant_cache_upsert(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in const char *pcTool,
                             dm_in const char *pcPattern)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;

  for (u32I = 0u; u32I < BF_SEC_GRANT_MAX; u32I++)
  {
    bf_sec_grant_slot_st *pstG = &g_stPolicyMgr.astGrants[u32I];
    if (DM_TRUE == pstG->bUsed)
    {
      if ((pstG->i64ProjID == i64ProjID) && (pstG->i64BotID == i64BotID) &&
          (0 == strcmp(pstG->acTool, pcTool)) && (0 == strcmp(pstG->acPattern, pcPattern)))
      {
        return;
      }
    }
    else if (i32Free < 0)
    {
      i32Free = (int32)u32I;
    }
  }
  if (i32Free >= 0)
  {
    bf_sec_grant_slot_st *pstG = &g_stPolicyMgr.astGrants[i32Free];
    pstG->bUsed = DM_TRUE;
    pstG->i64ProjID = i64ProjID;
    pstG->i64BotID = i64BotID;
    bf_str_copy(pstG->acTool, sizeof(pstG->acTool), pcTool);
    bf_str_copy(pstG->acPattern, sizeof(pstG->acPattern), pcPattern);
  }
}

void sec__delegate_cache_upsert(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                dm_in uint32 u32ScopeMask, dm_in bool_t bEnabled)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;

  for (u32I = 0u; u32I < BF_SEC_DELEGATE_MAX; u32I++)
  {
    bf_sec_delegate_slot_st *pstD = &g_stPolicyMgr.astDelegates[u32I];
    if (DM_TRUE == pstD->bUsed)
    {
      if ((pstD->i64ProjID == i64ProjID) && (pstD->i64BotID == i64BotID))
      {
        pstD->u32ScopeMask = u32ScopeMask;
        pstD->bEnabled = bEnabled;
        return;
      }
    }
    else if (i32Free < 0)
    {
      i32Free = (int32)u32I;
    }
  }
  if (i32Free >= 0)
  {
    bf_sec_delegate_slot_st *pstD = &g_stPolicyMgr.astDelegates[i32Free];
    pstD->bUsed = DM_TRUE;
    pstD->i64ProjID = i64ProjID;
    pstD->i64BotID = i64BotID;
    pstD->u32ScopeMask = u32ScopeMask;
    pstD->bEnabled = bEnabled;
  }
}

bool_t sec__delegate_check_mask(dm_in uint32 u32ScopeMask, dm_in bool_t bEnabled,
                                dm_in bf_sec_todo_kind_et eKind, dm_in bool_t bIsAlways,
                                dm_out int *piErrOut)
{
  if (DM_FALSE == bEnabled)
  {
    *piErrOut = DM_PERM;
    return DM_FALSE;
  }
  if ((BF_SEC_TODO_ACP_PERM == eKind) && (0u == (u32ScopeMask & BF_SEC_DELEGATE_ACP)))
  {
    *piErrOut = DM_PERM;
    return DM_FALSE;
  }
  if ((BF_SEC_TODO_MCP_TOOL == eKind) && (0u == (u32ScopeMask & BF_SEC_DELEGATE_MCP)))
  {
    *piErrOut = DM_PERM;
    return DM_FALSE;
  }
  if ((DM_TRUE == bIsAlways) && (0u != (u32ScopeMask & BF_SEC_DELEGATE_NO_ALWAYS)))
  {
    *piErrOut = BF_SEC_E_DANGEROUS_ALWAYS;
    return DM_FALSE;
  }
  *piErrOut = DM_OK;
  return DM_TRUE;
}

bool_t sec__delegate_check(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                           dm_in bf_sec_todo_kind_et eKind, dm_in bool_t bIsAlways,
                           dm_out int *piErrOut)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_SEC_DELEGATE_MAX; u32I++)
  {
    const bf_sec_delegate_slot_st *pstD = &g_stPolicyMgr.astDelegates[u32I];
    if ((DM_TRUE == pstD->bUsed) && (pstD->i64ProjID == i64ProjID) && (pstD->i64BotID == i64BotID))
    {
      return sec__delegate_check_mask(pstD->u32ScopeMask, pstD->bEnabled, eKind, bIsAlways,
                                      piErrOut);
    }
  }
  *piErrOut = DM_PERM;
  return DM_FALSE;
}

/* ======================== 23 项高危命令防绕过词法归一化 ======================== */

/* 扫描完整未截断原串：拦截 | ; ` > < \n \r & $( ${ */
static bool_t pol__has_shell_meta(dm_in const char *pcStr)
{
  size_t uI = 0u;

  for (uI = 0u; '\0' != pcStr[uI]; uI++)
  {
    char c = pcStr[uI];
    char cNxt = pcStr[uI + 1u];
    if (('|' == c) || (';' == c) || ('`' == c) || ('>' == c) || ('<' == c) || ('\n' == c) ||
        ('\r' == c) || ('&' == c))
    {
      return DM_TRUE;
    }
    if (('$' == c) && (('(' == cNxt) || ('{' == cNxt)))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t pol__is_safe_subcmd(dm_in const char *pcTok)
{
  size_t uI = 0u;

  if ((NULL == pcTok) || ('\0' == pcTok[0]) || ('-' == pcTok[0]) || ('/' == pcTok[0]))
  {
    return DM_FALSE;
  }
  for (uI = 0u; '\0' != pcTok[uI]; uI++)
  {
    char c = pcTok[uI];
    bool_t bOk = ((c >= 'A') && (c <= 'Z')) || ((c >= 'a') && (c <= 'z')) ||
                 ((c >= '0') && (c <= '9')) || ('.' == c) || ('_' == c) || (':' == c) || ('-' == c);
    if (DM_FALSE == bOk)
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

typedef struct pol_word
{
  char acWord[BF_SEC_BASE_CAP];
  char acBase[BF_SEC_BASE_CAP];
  bool_t bHasToken;
  bool_t bAnomaly;   /* 引号未闭合 / 孤立转义 / 词截断 -> fail-closed */
  bool_t bEnvAssign; /* 前置 KEY=VAL 环境变量赋值 */
  bool_t bHasSep;
} pol_word_st;

static bool_t pol__looks_like_env_assign(dm_in const char *pcWord)
{
  size_t uI = 0u;
  char c0 = '\0';

  if (NULL == pcWord)
  {
    return DM_FALSE;
  }
  c0 = pcWord[0];
  if (!(((c0 >= 'A') && (c0 <= 'Z')) || ((c0 >= 'a') && (c0 <= 'z')) || ('_' == c0)))
  {
    return DM_FALSE;
  }
  for (uI = 1u; '\0' != pcWord[uI]; uI++)
  {
    char c = pcWord[uI];
    if ('=' == c)
    {
      return DM_TRUE;
    }
    if (!(((c >= 'A') && (c <= 'Z')) || ((c >= 'a') && (c <= 'z')) || ((c >= '0') && (c <= '9')) ||
          ('_' == c)))
    {
      return DM_FALSE;
    }
  }
  return DM_FALSE;
}

/*
 * 完整词法解析一个 Shell 词（不截断原串）：
 * - 支持引号内空格、去除全部词内单/双引号与反斜杠转义（如 r""m、'r''m'、r\m -> rm）；
 * - 实时追踪最后一个 '/' 或 '\' 之后的完整基名（支持任意长度路径如 /a/b/.../rm）；
 * - 若发现未闭合引号、尾部孤立 '\' 或基名超长，置 bAnomaly=DM_TRUE 触发 fail-closed。
 */
static void pol__parse_word(dm_in const char *pcSrc, dm_io size_t *puPos,
                            dm_out pol_word_st *pstOut)
{
  size_t uPos = *puPos;
  size_t uWLen = 0u;
  size_t uBLen = 0u;
  bool_t bInSingle = DM_FALSE;
  bool_t bInDouble = DM_FALSE;
  bool_t bBaseOverflow = DM_FALSE;

  memset(pstOut, 0, sizeof(*pstOut));
  while ((' ' == pcSrc[uPos]) || ('\t' == pcSrc[uPos]))
  {
    uPos++;
  }
  if ('\0' == pcSrc[uPos])
  {
    *puPos = uPos;
    return;
  }
  pstOut->bHasToken = DM_TRUE;

  while ('\0' != pcSrc[uPos])
  {
    char c = pcSrc[uPos];
    bool_t bEmit = DM_FALSE;
    char cOut = '\0';

    if ((DM_FALSE == bInSingle) && (DM_FALSE == bInDouble) && ((' ' == c) || ('\t' == c)))
    {
      break;
    }
    if ((DM_FALSE == bInDouble) && ('\'' == c))
    {
      bInSingle = (DM_TRUE == bInSingle) ? DM_FALSE : DM_TRUE;
      uPos++;
      continue;
    }
    if ((DM_FALSE == bInSingle) && ('"' == c))
    {
      bInDouble = (DM_TRUE == bInDouble) ? DM_FALSE : DM_TRUE;
      uPos++;
      continue;
    }
    if ((DM_FALSE == bInSingle) && ('\\' == c))
    {
      char cNxt = pcSrc[uPos + 1u];
      if ('\0' == cNxt)
      {
        pstOut->bAnomaly = DM_TRUE;
        uPos++;
        break;
      }
      /* 仅当紧跟路径分隔或明显 Windows 路径段（驱动器/目录）外，处理 Shell 反斜杠转义 */
      if ((DM_TRUE == bInDouble) && ('"' != cNxt) && ('\\' != cNxt) && ('$' != cNxt) &&
          ('`' != cNxt))
      {
        bEmit = DM_TRUE;
        cOut = c;
        uPos++;
      }
      else if ((DM_FALSE == bInDouble) && (uWLen >= 2u) && (':' == pstOut->acWord[1]) &&
               (('\\' == c) && (('/' != cNxt) && ('\\' != cNxt))))
      {
        /* 保留 Windows 路径分隔符 C:\Windows\System32\taskkill.exe */
        bEmit = DM_TRUE;
        cOut = '\\';
        uPos++;
      }
      else if ((DM_FALSE == bInDouble) && (DM_TRUE == pstOut->bHasSep) && (uWLen >= 2u) &&
               (':' == pstOut->acWord[1]))
      {
        bEmit = DM_TRUE;
        cOut = '\\';
        uPos++;
      }
      else
      {
        /* POSIX 反斜杠转义（如 r\m -> rm、\rm -> rm） */
        bEmit = DM_TRUE;
        cOut = cNxt;
        uPos += 2u;
      }
    }
    else
    {
      bEmit = DM_TRUE;
      cOut = c;
      uPos++;
    }

    if (DM_TRUE == bEmit)
    {
      if (uWLen + 1u < sizeof(pstOut->acWord))
      {
        pstOut->acWord[uWLen++] = cOut;
      }
      if (('/' == cOut) || ('\\' == cOut))
      {
        pstOut->bHasSep = DM_TRUE;
        uBLen = 0u;
        bBaseOverflow = DM_FALSE;
        pstOut->acBase[0] = '\0';
      }
      else if (uBLen + 1u < sizeof(pstOut->acBase))
      {
        pstOut->acBase[uBLen++] = cOut;
      }
      else
      {
        bBaseOverflow = DM_TRUE;
      }
    }
  }

  pstOut->acWord[uWLen] = '\0';
  pstOut->acBase[uBLen] = '\0';
  if ((DM_TRUE == bInSingle) || (DM_TRUE == bInDouble) || (DM_TRUE == bBaseOverflow))
  {
    pstOut->bAnomaly = DM_TRUE;
  }
  pstOut->bEnvAssign = pol__looks_like_env_assign(pstOut->acWord);
  *puPos = uPos;
}

static bool_t pol__match_admin_op(dm_in const char *pcCur, dm_out bf_sec_scope_norm_st *pstOut)
{
  if ((strlen(pcCur) >= 9u) && (DM_TRUE == pol__ascii_ieq_n(pcCur, "admin_op:", 9u)))
  {
    bf_str_copy(pstOut->acTool, sizeof(pstOut->acTool), "admin_op");
    bf_str_copy(pstOut->acPattern, sizeof(pstOut->acPattern), pcCur);
    pstOut->bDangerous = DM_TRUE;
    return DM_TRUE;
  }
  return DM_FALSE;
}

static void pol__set_norm_pattern(dm_out char *pcOut, dm_in size_t uCap, dm_in const char *pcBase,
                                  dm_in const char *pcSubcmd)
{
  size_t uPos = 0u;
  size_t uLen = 0u;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  bf_str_copy(pcOut, uCap, pcBase);
  uPos = strlen(pcOut);
  if ((uPos + 1u) < uCap)
  {
    pcOut[uPos++] = ' ';
  }
  if ((NULL != pcSubcmd) && ('\0' != pcSubcmd[0]))
  {
    uLen = strlen(pcSubcmd);
    if (uLen >= (uCap - uPos))
    {
      uLen = (uCap - 1u) - uPos;
    }
    if (uLen > 0u)
    {
      memcpy(pcOut + uPos, pcSubcmd, uLen);
      uPos += uLen;
    }
  }
  if ((uPos + 1u) < uCap)
  {
    pcOut[uPos++] = '*';
  }
  pcOut[uPos] = '\0';
}

static const char *pol__strip_display_prefixes(dm_in const char *pcRaw)
{
  static const char *const s_apcPrefixes[] = {
      "Run command:", "Execute:", "Terminal:", "Command:", "Shell:", "Bash:", "Run:"};
  const char *pcCur = pcRaw;
  bool_t bStripped = DM_TRUE;

  while ((' ' == *pcCur) || ('\t' == *pcCur))
  {
    pcCur++;
  }
  while (DM_TRUE == bStripped)
  {
    size_t uI = 0u;
    bStripped = DM_FALSE;
    for (uI = 0u; uI < ARRAY_SIZE(s_apcPrefixes); uI++)
    {
      size_t uPLen = strlen(s_apcPrefixes[uI]);
      if ((strlen(pcCur) >= uPLen) &&
          (DM_TRUE == pol__ascii_ieq_n(pcCur, s_apcPrefixes[uI], uPLen)))
      {
        pcCur += uPLen;
        while ((' ' == *pcCur) || ('\t' == *pcCur))
        {
          pcCur++;
        }
        bStripped = DM_TRUE;
        break;
      }
    }
  }
  return pcCur;
}

bool_t gate_scope_normalize(dm_in const char *pcRaw, dm_out bf_sec_scope_norm_st *pstOut)
{
  const char *pcCur = NULL;
  size_t uPos = 0u;
  size_t uI = 0u;
  pol_word_st stTok1;
  pol_word_st stTok2;
  char acBase[BF_SEC_BASE_CAP];
  size_t uBLen = 0u;
  bool_t bDangerous = DM_FALSE;

  if ((NULL == pcRaw) || (NULL == pstOut))
  {
    return DM_FALSE;
  }
  memset(pstOut, 0, sizeof(*pstOut));

  /* 先扫完整未截断原串（含 \n / \r / > / < / & / | / ; / ` / $( / ${） */
  if (DM_TRUE == pol__has_shell_meta(pcRaw))
  {
    bDangerous = DM_TRUE;
  }

  /* Step 1: 剥离前导水平空白与多层展示前缀（while 循环防 Run: Run: sudo ...） */
  pcCur = pol__strip_display_prefixes(pcRaw);
  if ('\0' == *pcCur)
    return DM_FALSE;
  if (DM_TRUE == pol__match_admin_op(pcCur, pstOut))
    return DM_TRUE;

  /* Step 2: 词法切分首词（跳过前置 KEY=VAL 赋值词并 fail-closed 标记高危） */
  memset(&stTok1, 0, sizeof(stTok1));
  memset(&stTok2, 0, sizeof(stTok2));
  for (;;)
  {
    pol__parse_word(pcCur, &uPos, &stTok1);
    if (DM_TRUE == stTok1.bAnomaly)
    {
      bDangerous = DM_TRUE;
    }
    if (DM_FALSE == stTok1.bHasToken)
    {
      break;
    }
    if (DM_TRUE == stTok1.bEnvAssign)
    {
      bDangerous = DM_TRUE;
      continue;
    }
    break;
  }
  if (DM_FALSE == stTok1.bHasToken)
  {
    if (DM_FALSE == bDangerous)
    {
      return DM_FALSE;
    }
    bf_str_copy(pstOut->acTool, sizeof(pstOut->acTool), "env");
  }
  else
  {
    pol__parse_word(pcCur, &uPos, &stTok2);
    if (DM_TRUE == stTok2.bAnomaly)
    {
      bDangerous = DM_TRUE;
    }
  }

  /* Step 3: 对完整首词末尾基名做 ASCII 小写化与 .exe/.cmd/.bat 剥离 */
  memset(acBase, 0, sizeof(acBase));
  uBLen = strlen(stTok1.acBase);
  for (uI = 0u; uI < uBLen; uI++)
  {
    acBase[uI] = bf_ascii_lower(stTok1.acBase[uI]);
  }
  acBase[uBLen] = '\0';
  if ((uBLen > 4u) &&
      ((0 == strcmp(acBase + uBLen - 4u, ".exe")) || (0 == strcmp(acBase + uBLen - 4u, ".cmd")) ||
       (0 == strcmp(acBase + uBLen - 4u, ".bat"))))
  {
    acBase[uBLen - 4u] = '\0';
  }
  if (('\0' == acBase[0]) && (DM_FALSE == bDangerous))
  {
    return DM_FALSE;
  }

  /* Step 4: 23 项高危黑名单精确比对 */
  for (uI = 0u; (DM_FALSE == bDangerous) && (uI < ARRAY_SIZE(g_apcDangerousCmds)); uI++)
  {
    if (0 == strcmp(acBase, g_apcDangerousCmds[uI]))
    {
      bDangerous = DM_TRUE;
    }
  }

  bf_str_copy(pstOut->acTool, sizeof(pstOut->acTool), ('\0' != acBase[0]) ? acBase : "invalid");
  pstOut->bDangerous = bDangerous;

  if (DM_TRUE == bDangerous)
  {
    /* 高危命令锁死截断原文，绝不生成通配符 '*'，且剥离末尾水平空白 */
    size_t uOutI = 0u;
    for (uI = 0u; ('\0' != pcCur[uI]) && (uOutI + 1u < sizeof(pstOut->acPattern)); uI++)
    {
      if ('*' != pcCur[uI])
      {
        pstOut->acPattern[uOutI++] = pcCur[uI];
      }
    }
    while ((uOutI > 0u) &&
           ((' ' == pstOut->acPattern[uOutI - 1u]) || ('\t' == pstOut->acPattern[uOutI - 1u])))
    {
      uOutI--;
    }
    pstOut->acPattern[uOutI] = '\0';
    return DM_TRUE;
  }

  /* Step 5: 非高危命令归一化模式 */
  if ((DM_FALSE == stTok2.bHasToken) || ('\0' == stTok2.acWord[0]))
  {
    bf_str_copy(pstOut->acPattern, sizeof(pstOut->acPattern), "*");
  }
  else if (DM_TRUE == pol__is_safe_subcmd(stTok2.acWord))
  {
    pol__set_norm_pattern(pstOut->acPattern, sizeof(pstOut->acPattern), acBase, stTok2.acWord);
  }
  else
  {
    pol__set_norm_pattern(pstOut->acPattern, sizeof(pstOut->acPattern), acBase, NULL);
  }
  return DM_TRUE;
}

bool_t gate_grant_match(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in const char *pcRawCmd)
{
  bf_sec_scope_norm_st stNorm;
  uint32 u32I = 0u;

  if ((NULL == pcRawCmd) || (DM_FALSE == gate_scope_normalize(pcRawCmd, &stNorm)))
  {
    return DM_FALSE;
  }
  if (DM_TRUE == stNorm.bDangerous)
  {
    return DM_FALSE;
  }

  for (u32I = 0u; u32I < BF_SEC_GRANT_MAX; u32I++)
  {
    const bf_sec_grant_slot_st *pstG = &g_stPolicyMgr.astGrants[u32I];
    if ((DM_FALSE == pstG->bUsed) || (pstG->i64ProjID != i64ProjID))
    {
      continue;
    }
    if ((0 != pstG->i64BotID) && (pstG->i64BotID != i64BotID))
    {
      continue;
    }
    if (0 != strcmp(pstG->acTool, stNorm.acTool))
    {
      continue;
    }
    if ((0 == strcmp(pstG->acPattern, "*")) || (0 == strcmp(pstG->acPattern, stNorm.acPattern)))
    {
      return DM_TRUE;
    }
    {
      size_t uPLen = strlen(pstG->acPattern);
      size_t uPrefix = 0u;
      char cNext = '\0';

      if ((uPLen <= 1u) || ('*' != pstG->acPattern[uPLen - 1u]))
      {
        continue;
      }
      uPrefix = uPLen - 1u;
      if (0 != strncmp(stNorm.acPattern, pstG->acPattern, uPrefix))
      {
        continue;
      }
      /* P2-1: 词边界校验（git log* 绝不误放 git login*） */
      cNext = stNorm.acPattern[uPrefix];
      if ((' ' == pstG->acPattern[uPrefix - 1u]) || ('\0' == cNext) || ('*' == cNext) ||
          (' ' == cNext) || ('\t' == cNext))
      {
        return DM_TRUE;
      }
    }
  }
  return DM_FALSE;
}

/* ======================== 代审批与授权 DB 持久化 ======================== */

typedef struct sec_delegate_job
{
  int64 i64ProjID;
  int64 i64BotID;
  uint32 u32ScopeMask;
  bool_t bEnabled;
  int64 i64NowMs;
  bf_sec_op_done_cb pfDone;
  void *pvUser;
} sec_delegate_job_st;

static int sec__delegate_set_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sec_delegate_job_st *pstJ = (sec_delegate_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO sec_delegate_rule(proj_id, bot_id, scope_mask, enabled, updated_ms) "
      "VALUES(?1, ?2, ?3, ?4, ?5) "
      "ON CONFLICT(proj_id, bot_id) DO UPDATE SET "
      "scope_mask=excluded.scope_mask, enabled=excluded.enabled, updated_ms=excluded.updated_ms;",
      &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64BotID);
    (void)dm_db_bind_int(pstStmt, 3, (int)pstJ->u32ScopeMask);
    (void)dm_db_bind_int(pstStmt, 4, (DM_TRUE == pstJ->bEnabled) ? 1 : 0);
    (void)dm_db_bind_int64(pstStmt, 5, pstJ->i64NowMs);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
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

static void sec__delegate_set_done(dm_in int iRc, dm_io void *pvUser)
{
  sec_delegate_job_st *pstJ = (sec_delegate_job_st *)pvUser;

  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int gate_delegate_set(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in uint32 u32ScopeMask,
                      dm_in bool_t bEnabled, dm_in bf_sec_op_done_cb pfDone, dm_io void *pvUser)
{
  sec_delegate_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64ProjID <= 0) || (i64BotID <= 0))
  {
    return DM_INVALID;
  }
  sec__delegate_cache_upsert(i64ProjID, i64BotID, u32ScopeMask, bEnabled);

  pstJ = (sec_delegate_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  pstJ->i64BotID = i64BotID;
  pstJ->u32ScopeMask = u32ScopeMask;
  pstJ->bEnabled = bEnabled;
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(sec__delegate_set_job, sec__delegate_set_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    if (DM_LINK_ERR_STATE == iRc)
    {
      if (NULL != pfDone)
      {
        pfDone(DM_OK, pvUser);
      }
      return DM_OK;
    }
    return iRc;
  }
  return DM_OK;
}

typedef struct sec_grant_revoke_job
{
  int64 i64ProjID;
  int64 i64BotID;
  char acTool[128];
  char acPattern[128];
  bf_sec_op_done_cb pfDone;
  void *pvUser;
} sec_grant_revoke_job_st;

static int sec__grant_revoke_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sec_grant_revoke_job_st *pstJ = (sec_grant_revoke_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(
      pstDb,
      "DELETE FROM sec_grant WHERE proj_id=?1 AND bot_id=?2 AND tool_or_cmd=?3 AND pattern=?4;",
      &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64BotID);
    (void)dm_db_bind_text(pstStmt, 3, pstJ->acTool, -1);
    (void)dm_db_bind_text(pstStmt, 4, pstJ->acPattern, -1);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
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

static void sec__grant_revoke_done(dm_in int iRc, dm_io void *pvUser)
{
  sec_grant_revoke_job_st *pstJ = (sec_grant_revoke_job_st *)pvUser;

  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int gate_grant_revoke(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in const char *pcTool,
                      dm_in const char *pcPattern, dm_in bf_sec_op_done_cb pfDone,
                      dm_io void *pvUser)
{
  uint32 u32I = 0u;
  sec_grant_revoke_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pcTool) || (NULL == pcPattern))
  {
    return DM_INVALID;
  }
  for (u32I = 0u; u32I < BF_SEC_GRANT_MAX; u32I++)
  {
    bf_sec_grant_slot_st *pstG = &g_stPolicyMgr.astGrants[u32I];
    if ((DM_TRUE == pstG->bUsed) && (pstG->i64ProjID == i64ProjID) &&
        (pstG->i64BotID == i64BotID) && (0 == strcmp(pstG->acTool, pcTool)) &&
        (0 == strcmp(pstG->acPattern, pcPattern)))
    {
      memset(pstG, 0, sizeof(*pstG));
    }
  }

  pstJ = (sec_grant_revoke_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  pstJ->i64BotID = i64BotID;
  bf_str_copy(pstJ->acTool, sizeof(pstJ->acTool), pcTool);
  bf_str_copy(pstJ->acPattern, sizeof(pstJ->acPattern), pcPattern);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(sec__grant_revoke_job, sec__grant_revoke_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    if (DM_LINK_ERR_STATE == iRc)
    {
      if (NULL != pfDone)
      {
        pfDone(DM_OK, pvUser);
      }
      return DM_OK;
    }
    return iRc;
  }
  return DM_OK;
}

typedef struct sec_grant_revoke_id_job
{
  int64 i64GrantID;
  int64 i64ProjID;
  int64 i64BotID;
  char acTool[64];
  char acPattern[256];
  bool_t bFound;
  bf_sec_op_done_cb pfDone;
  void *pvUser;
} sec_grant_revoke_id_job_st;

static int sec__grant_revoke_id_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sec_grant_revoke_id_job_st *pstJ = (sec_grant_revoke_id_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
    return iRc;

  iRc = dm_db_prep(
      pstDb, "SELECT proj_id, bot_id, tool_or_cmd, pattern FROM sec_grant WHERE id=?1;", &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64GrantID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      pstJ->bFound = DM_TRUE;
      pstJ->i64ProjID = dm_db_col_int64(pstStmt, 0);
      pstJ->i64BotID = dm_db_col_int64(pstStmt, 1);
      bf_str_copy(pstJ->acTool, sizeof(pstJ->acTool), dm_db_col_text(pstStmt, 2));
      bf_str_copy(pstJ->acPattern, sizeof(pstJ->acPattern), dm_db_col_text(pstStmt, 3));
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb, "DELETE FROM sec_grant WHERE id=?1;", &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64GrantID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  if (DM_OK == iRc)
    iRc = dm_db_commit(pstDb);
  else
    dm_db_rollback(pstDb);
  return iRc;
}

static void sec__grant_revoke_id_done(dm_in int iRc, dm_io void *pvUser)
{
  sec_grant_revoke_id_job_st *pstJ = (sec_grant_revoke_id_job_st *)pvUser;
  if ((DM_OK == iRc) && (DM_TRUE == pstJ->bFound))
  {
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < BF_SEC_GRANT_MAX; u32I++)
    {
      bf_sec_grant_slot_st *pstG = &g_stPolicyMgr.astGrants[u32I];
      if ((DM_TRUE == pstG->bUsed) && (pstG->i64ProjID == pstJ->i64ProjID) &&
          (pstG->i64BotID == pstJ->i64BotID) && (0 == strcmp(pstG->acTool, pstJ->acTool)) &&
          (0 == strcmp(pstG->acPattern, pstJ->acPattern)))
      {
        memset(pstG, 0, sizeof(*pstG));
      }
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int gate_grant_revoke_by_id(dm_in int64 i64GrantID, dm_in bf_sec_op_done_cb pfDone,
                            dm_io void *pvUser)
{
  sec_grant_revoke_id_job_st *pstJ = NULL;
  int iRc = DM_OK;
  if (i64GrantID <= 0)
  {
    return DM_INVALID;
  }
  pstJ = (sec_grant_revoke_id_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64GrantID = i64GrantID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(sec__grant_revoke_id_job, sec__grant_revoke_id_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    if (DM_LINK_ERR_STATE == iRc)
    {
      if (NULL != pfDone)
        pfDone(DM_OK, pvUser);
      return DM_OK;
    }
    return iRc;
  }
  return DM_OK;
}

/* ======================== Bot 内存令牌（60s 宽限期） ======================== */

/* 时钟偏移注入（不暴露于公开头文件，严守 BF-ARCH-16） */
void gate_token_set_clock_offset_ms(dm_in int64 i64OffsetMs);

void gate_token_set_clock_offset_ms(dm_in int64 i64OffsetMs)
{
  g_stPolicyMgr.i64TokenClockOffsetMs = i64OffsetMs;
}

static uint64 pol__token_now_ms(void)
{
  int64 i64Now = bf_now_utc_ms() + g_stPolicyMgr.i64TokenClockOffsetMs;
  return (i64Now > 0) ? (uint64)i64Now : 0u;
}

int gate_token_issue(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_out char *pcTok,
                     dm_in size_t uCap)
{
  uint8 au8Raw[32];
  uint32 u32I = 0u;
  int32 i32Slot = -1;
  int32 i32GraceEvict = -1;
  uint64 u64EarliestDeadline = 0u;
  uint64 u64Now = pol__token_now_ms();
  int iRc = DM_OK;

  if ((NULL == pcTok) || (uCap < (BF_SEC_TOKEN_LEN + 1u)))
  {
    return DM_INVALID;
  }
  for (u32I = 0u; u32I < BF_SEC_TOKEN_MAX; u32I++)
  {
    bf_sec_token_slot_st *pstS = &g_stPolicyMgr.astTokens[u32I];
    if ((DM_TRUE == pstS->bUsed) && (pstS->u64RevokeDeadlineMs > 0u) &&
        (u64Now > pstS->u64RevokeDeadlineMs))
    {
      dm_crypto_zero(pstS, sizeof(*pstS));
    }
    if (DM_FALSE == pstS->bUsed)
    {
      if (i32Slot < 0)
      {
        i32Slot = (int32)u32I;
      }
    }
    else if ((pstS->u64RevokeDeadlineMs > 0u) &&
             ((i32GraceEvict < 0) || (pstS->u64RevokeDeadlineMs < u64EarliestDeadline)))
    {
      i32GraceEvict = (int32)u32I;
      u64EarliestDeadline = pstS->u64RevokeDeadlineMs;
    }
  }
  if ((i32Slot < 0) && (i32GraceEvict >= 0))
  {
    dm_crypto_zero(&g_stPolicyMgr.astTokens[i32GraceEvict], sizeof(bf_sec_token_slot_st));
    i32Slot = i32GraceEvict;
  }
  if (i32Slot < 0)
  {
    return DM_BUSY;
  }

  memset(au8Raw, 0, sizeof(au8Raw));
  iRc = dm_crypto_random(au8Raw, sizeof(au8Raw));
  if (DM_OK != iRc)
  {
    dm_crypto_zero(au8Raw, sizeof(au8Raw));
    return iRc;
  }

  {
    bf_sec_token_slot_st *pstS = &g_stPolicyMgr.astTokens[i32Slot];
    sec__bytes_to_hex(au8Raw, sizeof(au8Raw), pstS->acToken);
    dm_crypto_zero(au8Raw, sizeof(au8Raw));
    pstS->bUsed = DM_TRUE;
    pstS->stInfo.i64ProjID = i64ProjID;
    pstS->stInfo.i64BotID = i64BotID;
    pstS->stInfo.u64IssuedMs = u64Now;
    pstS->u64RevokeDeadlineMs = 0u;
    memcpy(pcTok, pstS->acToken, BF_SEC_TOKEN_LEN + 1u);
  }
  return DM_OK;
}

int gate_token_verify(dm_in const char *pcTok, dm_out bf_sec_token_info_st *pstOut)
{
  uint32 u32I = 0u;
  uint64 u64Now = pol__token_now_ms();

  if ((NULL == pcTok) || (BF_SEC_TOKEN_LEN != strlen(pcTok)))
  {
    return BF_SEC_E_BAD_TOKEN;
  }
  for (u32I = 0u; u32I < BF_SEC_TOKEN_MAX; u32I++)
  {
    bf_sec_token_slot_st *pstS = &g_stPolicyMgr.astTokens[u32I];
    if ((DM_TRUE == pstS->bUsed) &&
        (DM_TRUE == dm_crypto_const_eq(pstS->acToken, pcTok, BF_SEC_TOKEN_LEN)))
    {
      if ((0u != pstS->u64RevokeDeadlineMs) && (u64Now > pstS->u64RevokeDeadlineMs))
      {
        dm_crypto_zero(pstS, sizeof(*pstS));
        return BF_SEC_E_BAD_TOKEN;
      }
      if (NULL != pstOut)
      {
        *pstOut = pstS->stInfo;
      }
      return DM_OK;
    }
  }
  return BF_SEC_E_BAD_TOKEN;
}

int gate_token_revoke(dm_in const char *pcTok)
{
  uint32 u32I = 0u;
  uint64 u64Now = pol__token_now_ms();

  if ((NULL == pcTok) || (BF_SEC_TOKEN_LEN != strlen(pcTok)))
  {
    return BF_SEC_E_BAD_TOKEN;
  }
  for (u32I = 0u; u32I < BF_SEC_TOKEN_MAX; u32I++)
  {
    bf_sec_token_slot_st *pstS = &g_stPolicyMgr.astTokens[u32I];
    if ((DM_TRUE == pstS->bUsed) &&
        (DM_TRUE == dm_crypto_const_eq(pstS->acToken, pcTok, BF_SEC_TOKEN_LEN)))
    {
      if (0u == pstS->u64RevokeDeadlineMs)
      {
        pstS->u64RevokeDeadlineMs = u64Now + BF_SEC_TOKEN_GRACE_MS;
      }
      return DM_OK;
    }
  }
  return BF_SEC_E_BAD_TOKEN;
}

uint32 gate_token_revoke_by_bot(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  uint32 u32Revoked = 0u;

  if (i64BotID <= 0)
  {
    return 0u;
  }
  for (u32I = 0u; u32I < BF_SEC_TOKEN_MAX; u32I++)
  {
    bf_sec_token_slot_st *pstS = &g_stPolicyMgr.astTokens[u32I];
    if ((DM_TRUE == pstS->bUsed) && (pstS->stInfo.i64BotID == i64BotID))
    {
      dm_crypto_zero(pstS, sizeof(*pstS));
      u32Revoked++;
    }
  }
  return u32Revoked;
}

uint32 gate_token_revoke_all_immediate(void)
{
  uint32 u32I = 0u;
  uint32 u32Revoked = 0u;

  for (u32I = 0u; u32I < BF_SEC_TOKEN_MAX; u32I++)
  {
    if (DM_TRUE == g_stPolicyMgr.astTokens[u32I].bUsed)
    {
      u32Revoked++;
    }
  }
  dm_crypto_zero(g_stPolicyMgr.astTokens, sizeof(g_stPolicyMgr.astTokens));
  return u32Revoked;
}

bool_t gate_token_is_active(dm_in const char *pcTok, dm_in int64 i64ProjID, dm_in int64 i64BotID)
{
  uint32 u32I = 0u;

  if ((NULL == pcTok) || (BF_SEC_TOKEN_LEN != strlen(pcTok)))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_SEC_TOKEN_MAX; u32I++)
  {
    const bf_sec_token_slot_st *pstS = &g_stPolicyMgr.astTokens[u32I];
    if ((DM_TRUE == pstS->bUsed) &&
        (DM_TRUE == dm_crypto_const_eq(pstS->acToken, pcTok, BF_SEC_TOKEN_LEN)))
    {
      if ((0u == pstS->u64RevokeDeadlineMs) && (pstS->stInfo.i64ProjID == i64ProjID) &&
          (pstS->stInfo.i64BotID == i64BotID))
      {
        return DM_TRUE;
      }
      return DM_FALSE;
    }
  }
  return DM_FALSE;
}

int gate_grant_list(dm_in int64 i64ProjIDOpt, dm_in int64 i64BotIDOpt,
                    dm_out bf_sec_grant_item_st *pastOut, dm_in uint32 u32Cap,
                    dm_out uint32 *pu32CountOut)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;

  if (NULL != pu32CountOut)
  {
    *pu32CountOut = 0u;
  }
  if ((NULL == pastOut) || (0u == u32Cap) || (NULL == pu32CountOut))
  {
    return DM_INVALID;
  }
  for (u32I = 0u; (u32I < BF_SEC_GRANT_MAX) && (u32Cnt < u32Cap); u32I++)
  {
    const bf_sec_grant_slot_st *pstG = &g_stPolicyMgr.astGrants[u32I];
    bf_sec_grant_item_st *pstO = NULL;
    if (DM_FALSE == pstG->bUsed)
    {
      continue;
    }
    if ((i64ProjIDOpt > 0) && (pstG->i64ProjID != i64ProjIDOpt))
    {
      continue;
    }
    if ((i64BotIDOpt > 0) && (pstG->i64BotID != i64BotIDOpt))
    {
      continue;
    }
    pstO = &pastOut[u32Cnt++];
    memset(pstO, 0, sizeof(*pstO));
    pstO->i64ProjID = pstG->i64ProjID;
    pstO->i64BotID = pstG->i64BotID;
    bf_str_copy(pstO->acTool, sizeof(pstO->acTool), pstG->acTool);
    bf_str_copy(pstO->acPattern, sizeof(pstO->acPattern), pstG->acPattern);
  }
  *pu32CountOut = u32Cnt;
  return DM_OK;
}
