/**
 ******************************************************************************
 * @file    bf_biz_chat_global_rules.c
 * @brief   BF-650 全局统一 AGENTS.md（Migration #12、DM_LANE_DB 异步读写、
 *          expected_rev CAS、纯 C11 敏感凭据扫描与提交安全快照缓存）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.rules"

#include "bf_biz_chat_global_rules.h"
#include "bf_biz_chat_priv.h"
#include "common/bf_dfx_log.h"

#include <dm.h>
#include <dm/mem.h>

#include <ctype.h>
#include <stdio.h>
#include <string.h>

typedef struct bf_rules_snap
{
  char *pcContent;
  size_t uLen;
  int64 i64Rev;
  int64 i64UpdatedMs;
  char acUpdatedBy[BF_GLOBAL_RULES_UPDATED_BY_CAP];
} bf_rules_snap_st;

typedef struct bf_rules_db_job
{
  bool_t bIsWrite;
  char *pcContentIn;
  size_t uLenIn;
  int64 i64ExpectedRev;
  char acUpdatedByIn[BF_GLOBAL_RULES_UPDATED_BY_CAP];
  bf_chat_global_rules_st stOut;
  bf_chat_global_rules_cb pfDone;
  void *pvUser;
} bf_rules_db_job_st;

static dm_mutex_t g_stRulesMu;
static bool_t g_bRulesMuInit = DM_FALSE;
static bf_rules_snap_st g_stRulesActive;
static bf_rules_snap_st g_stRulesStaged;
static bool_t g_bRulesHasStaged = DM_FALSE;
static bf_chat_rules_on_changed_fn g_pfRulesOnChanged = NULL;
static bf_chat_rules_mount_status_fn g_pfRulesMountStatus = NULL;
static void *g_pvRulesHookUser = NULL;
static uint32 g_u32RulesHookEpoch = 0u;
static bf_dfx_rl_bucket_st g_stRulesSecretRl;

/* ======================== 内部工具与互斥锁 ======================== */

static void bf_rules__mu_ensure(void)
{
  if (DM_FALSE == g_bRulesMuInit)
  {
    (void)dm_mutex_init(&g_stRulesMu);
    g_bRulesMuInit = DM_TRUE;
  }
}

static char *bf_rules__strndup(dm_in const char *pcSrc, dm_in size_t uLen)
{
  char *pcBuf = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcBuf)
  {
    return NULL;
  }
  if ((uLen > 0u) && (NULL != pcSrc))
  {
    memcpy(pcBuf, pcSrc, uLen);
  }
  pcBuf[uLen] = '\0';
  return pcBuf;
}

static void bf_rules__snap_clear(dm_io bf_rules_snap_st *pstS)
{
  if (NULL == pstS)
  {
    return;
  }
  if (NULL != pstS->pcContent)
  {
    dm_free_tag(pstS->pcContent);
  }
  memset(pstS, 0, sizeof(*pstS));
}

static void bf_rules__snap_set(dm_io bf_rules_snap_st *pstDst, dm_in const char *pcContent,
                               dm_in size_t uLen, dm_in int64 i64Rev, dm_in int64 i64UpdatedMs,
                               dm_in const char *pcUpdatedBy)
{
  char *pcCopy = bf_rules__strndup((NULL != pcContent) ? pcContent : "", uLen);
  if (NULL == pcCopy)
  {
    return;
  }
  bf_rules__snap_clear(pstDst);
  pstDst->pcContent = pcCopy;
  pstDst->uLen = uLen;
  pstDst->i64Rev = i64Rev;
  pstDst->i64UpdatedMs = i64UpdatedMs;
  bf_chat__copy_str(pstDst->acUpdatedBy, sizeof(pstDst->acUpdatedBy),
                    (NULL != pcUpdatedBy) ? pcUpdatedBy : "");
}

/* ======================== UTF-8 与敏感凭据扫描 ======================== */

static bool_t bf_rules__is_valid_utf8_and_ctrl(dm_in const char *pcS, dm_in size_t uLen)
{
  size_t uI = 0u;
  while (uI < uLen)
  {
    uint8 u8C = (uint8)pcS[uI];
    if (0u == u8C)
    {
      return DM_FALSE;
    }
    if (u8C < 0x20u)
    {
      if (('\t' != u8C) && ('\n' != u8C) && ('\r' != u8C))
      {
        return DM_FALSE;
      }
      uI++;
      continue;
    }
    if (u8C < 0x80u)
    {
      uI++;
      continue;
    }
    if ((u8C >= 0xC2u) && (u8C <= 0xDFu))
    {
      if (((uI + 1u) >= uLen) || (0x80u != (((uint8)pcS[uI + 1u]) & 0xC0u)))
      {
        return DM_FALSE;
      }
      uI += 2u;
    }
    else if ((u8C >= 0xE0u) && (u8C <= 0xEFu))
    {
      uint8 u8B1 = 0u;
      if ((uI + 2u) >= uLen)
      {
        return DM_FALSE;
      }
      u8B1 = (uint8)pcS[uI + 1u];
      if ((0x80u != (u8B1 & 0xC0u)) || (0x80u != (((uint8)pcS[uI + 2u]) & 0xC0u)) ||
          ((0xE0u == u8C) && (u8B1 < 0xA0u)) || ((0xEDu == u8C) && (u8B1 >= 0xA0u)))
      {
        return DM_FALSE;
      }
      uI += 3u;
    }
    else if ((u8C >= 0xF0u) && (u8C <= 0xF4u))
    {
      uint8 u8B1 = 0u;
      if ((uI + 3u) >= uLen)
      {
        return DM_FALSE;
      }
      u8B1 = (uint8)pcS[uI + 1u];
      if ((0x80u != (u8B1 & 0xC0u)) || (0x80u != (((uint8)pcS[uI + 2u]) & 0xC0u)) ||
          (0x80u != (((uint8)pcS[uI + 3u]) & 0xC0u)) || ((0xF0u == u8C) && (u8B1 < 0x90u)) ||
          ((0xF4u == u8C) && (u8B1 > 0x8Fu)))
      {
        return DM_FALSE;
      }
      uI += 4u;
    }
    else
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static bool_t bf_rules__starts_ci(dm_in const char *pcS, dm_in size_t uRem, dm_in const char *pcPre)
{
  size_t uP = strlen(pcPre);
  size_t uI = 0u;
  if (uRem < uP)
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < uP; uI++)
  {
    if (tolower((unsigned char)pcS[uI]) != tolower((unsigned char)pcPre[uI]))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static bool_t bf_rules__is_placeholder(dm_in const char *pcVal, dm_in size_t uLen)
{
  static const char *const s_apcAllow[] = {"redacted", "your_",  "example", "placeholder",
                                           "changeme", "dummy",  "xxxx",    "sample_",
                                           "fake_",    "secret_"};
  uint32 u32I = 0u;

  if (0u == uLen)
  {
    return DM_TRUE;
  }
  if (('<' == pcVal[0]) || ('$' == pcVal[0]) ||
      ((uLen >= 2u) && ('{' == pcVal[0]) && ('{' == pcVal[1])))
  {
    return DM_TRUE;
  }
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcAllow); u32I++)
  {
    if (DM_TRUE == bf_rules__starts_ci(pcVal, uLen, s_apcAllow[u32I]))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf_rules__is_tok_char(dm_in char c, dm_in bool_t bAllowDash, dm_in bool_t bUpperOnly)
{
  if (DM_TRUE == bUpperOnly)
  {
    return (((c >= 'A') && (c <= 'Z')) || ((c >= '0') && (c <= '9'))) ? DM_TRUE : DM_FALSE;
  }
  if (0 != isalnum((unsigned char)c))
  {
    return DM_TRUE;
  }
  if (('_' == c) || ((DM_TRUE == bAllowDash) && ('-' == c)))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf_rules__scan_pem(dm_in const char *pcS, dm_in size_t uLen)
{
  size_t uI = 0u;
  while (uI < uLen)
  {
    size_t uLineEnd = uI;
    while ((uLineEnd < uLen) && ('\n' != pcS[uLineEnd]))
    {
      uLineEnd++;
    }
    if ((uLineEnd - uI) >= 27u)
    {
      const char *pcBegin = strstr(pcS + uI, "-----BEGIN ");
      if ((NULL != pcBegin) && ((size_t)(pcBegin - pcS) < uLineEnd))
      {
        const char *pcEnd = strstr(pcBegin + 11u, "PRIVATE KEY-----");
        if ((NULL != pcEnd) && ((size_t)(pcEnd - pcS) < uLineEnd))
        {
          return DM_TRUE;
        }
      }
    }
    uI = (uLineEnd < uLen) ? (uLineEnd + 1u) : uLen;
  }
  return DM_FALSE;
}

static const char *bf_rules__scan_prefixes(dm_in const char *pcS, dm_in size_t uLen)
{
  static const struct
  {
    const char *pcPre;
    const char *pcTag;
    size_t uMinTail;
    bool_t bDisallowDashLeft;
    bool_t bAllowDashTail;
    bool_t bUpperOnly;
    bool_t bRequireRightBound;
  } s_astRules[] = {{"sk-ant-", "anthropic_key", 16u, DM_TRUE, DM_TRUE, DM_FALSE, DM_FALSE},
                    {"sk-proj-", "openai_key", 16u, DM_TRUE, DM_TRUE, DM_FALSE, DM_FALSE},
                    {"sk-live-", "api_secret_key", 16u, DM_TRUE, DM_TRUE, DM_FALSE, DM_FALSE},
                    {"ghp_", "github_pat", 20u, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE},
                    {"gho_", "github_oauth", 20u, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE},
                    {"github_pat_", "github_pat", 20u, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE},
                    {"glpat-", "gitlab_pat", 16u, DM_FALSE, DM_TRUE, DM_FALSE, DM_FALSE},
                    {"AIzaSy", "google_api_key", 20u, DM_FALSE, DM_TRUE, DM_FALSE, DM_FALSE},
                    {"xoxb-", "slack_token", 16u, DM_FALSE, DM_TRUE, DM_FALSE, DM_FALSE},
                    {"xoxp-", "slack_token", 16u, DM_FALSE, DM_TRUE, DM_FALSE, DM_FALSE},
                    {"tskey-auth-", "tailscale_key", 16u, DM_FALSE, DM_TRUE, DM_FALSE, DM_FALSE},
                    {"AKIA", "aws_access_key", 16u, DM_FALSE, DM_FALSE, DM_TRUE, DM_TRUE},
                    {"sk-", "generic_sk_key", 24u, DM_TRUE, DM_TRUE, DM_FALSE, DM_FALSE}};
  size_t uI = 0u;

  for (uI = 0u; uI < uLen; uI++)
  {
    uint32 u32R = 0u;
    if (uI > 0u)
    {
      char cPrev = pcS[uI - 1u];
      if ((0 != isalnum((unsigned char)cPrev)) || ('_' == cPrev))
      {
        continue;
      }
    }
    for (u32R = 0u; u32R < (uint32)ARRAY_SIZE(s_astRules); u32R++)
    {
      size_t uPLen = strlen(s_astRules[u32R].pcPre);
      size_t uJ = 0u;
      if ((DM_TRUE == s_astRules[u32R].bDisallowDashLeft) && (uI > 0u) && ('-' == pcS[uI - 1u]))
      {
        continue;
      }
      if (((uLen - uI) < (uPLen + s_astRules[u32R].uMinTail)) ||
          (0 != memcmp(pcS + uI, s_astRules[u32R].pcPre, uPLen)))
      {
        continue;
      }
      while (
          ((uI + uPLen + uJ) < uLen) &&
          (DM_TRUE == bf_rules__is_tok_char(pcS[uI + uPLen + uJ], s_astRules[u32R].bAllowDashTail,
                                            s_astRules[u32R].bUpperOnly)))
      {
        uJ++;
      }
      if (uJ < s_astRules[u32R].uMinTail)
      {
        continue;
      }
      if ((DM_TRUE == s_astRules[u32R].bRequireRightBound) && ((uI + uPLen + uJ) < uLen) &&
          (0 != isalnum((unsigned char)pcS[uI + uPLen + uJ])))
      {
        continue;
      }
      return s_astRules[u32R].pcTag;
    }
  }
  return NULL;
}

static bool_t bf_rules__scan_bearer(dm_in const char *pcS, dm_in size_t uLen)
{
  size_t uI = 0u;
  for (uI = 0u; uI < uLen; uI++)
  {
    size_t uV = 0u;
    size_t uVEnd = 0u;
    if ((uI > 0u) && ((0 != isalnum((unsigned char)pcS[uI - 1u])) || ('_' == pcS[uI - 1u])))
    {
      continue;
    }
    if (DM_FALSE == bf_rules__starts_ci(pcS + uI, uLen - uI, "bearer "))
    {
      continue;
    }
    uV = uI + 7u;
    while ((uV < uLen) && ((' ' == pcS[uV]) || ('\t' == pcS[uV])))
    {
      uV++;
    }
    uVEnd = uV;
    while ((uVEnd < uLen) && (' ' != pcS[uVEnd]) && ('\t' != pcS[uVEnd]) && ('\r' != pcS[uVEnd]) &&
           ('\n' != pcS[uVEnd]) && ('"' != pcS[uVEnd]) && ('\'' != pcS[uVEnd]) &&
           (',' != pcS[uVEnd]) && (';' != pcS[uVEnd]))
    {
      uVEnd++;
    }
    if (((uVEnd - uV) >= 24u) && (DM_FALSE == bf_rules__is_placeholder(pcS + uV, uVEnd - uV)))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf_rules__match_inline_at(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos,
                                        dm_in size_t uKeyLen)
{
  size_t uP = uPos + uKeyLen;
  char cQuote = '\0';
  size_t uVStart = 0u;
  size_t uVEnd = 0u;

  if ((uP < uLen) && (('"' == pcS[uP]) || ('\'' == pcS[uP])))
  {
    uP++;
  }
  while ((uP < uLen) && ((' ' == pcS[uP]) || ('\t' == pcS[uP])))
  {
    uP++;
  }
  if ((uP >= uLen) || (('=' != pcS[uP]) && (':' != pcS[uP])))
  {
    return DM_FALSE;
  }
  uP++;
  while ((uP < uLen) && ((' ' == pcS[uP]) || ('\t' == pcS[uP])))
  {
    uP++;
  }
  if ((uP < uLen) && (('"' == pcS[uP]) || ('\'' == pcS[uP])))
  {
    cQuote = pcS[uP++];
  }
  uVStart = uP;
  while (uP < uLen)
  {
    char c = pcS[uP];
    if ('\0' != cQuote)
    {
      if ((c == cQuote) || ('\r' == c) || ('\n' == c))
      {
        break;
      }
    }
    else if ((' ' == c) || ('\t' == c) || ('\r' == c) || ('\n' == c) || (',' == c) || (';' == c))
    {
      break;
    }
    uP++;
  }
  uVEnd = uP;
  return (((uVEnd - uVStart) >= 16u) &&
          (DM_FALSE == bf_rules__is_placeholder(pcS + uVStart, uVEnd - uVStart)))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf_rules__scan_inline_kv(dm_in const char *pcS, dm_in size_t uLen)
{
  static const char *const s_apcKeys[] = {"api_key", "secret_key", "access_token", "password",
                                          "client_secret"};
  size_t uI = 0u;
  for (uI = 0u; uI < uLen; uI++)
  {
    uint32 u32K = 0u;
    if ((uI > 0u) && ((0 != isalnum((unsigned char)pcS[uI - 1u])) || ('_' == pcS[uI - 1u])))
    {
      continue;
    }
    for (u32K = 0u; u32K < (uint32)ARRAY_SIZE(s_apcKeys); u32K++)
    {
      size_t uKLen = strlen(s_apcKeys[u32K]);
      if ((DM_TRUE == bf_rules__starts_ci(pcS + uI, uLen - uI, s_apcKeys[u32K])) &&
          (DM_TRUE == bf_rules__match_inline_at(pcS, uLen, uI, uKLen)))
      {
        return DM_TRUE;
      }
    }
  }
  return DM_FALSE;
}

int bf_chat_global_rules_validate_and_scan(dm_in const char *pcContent, dm_in size_t uLen,
                                           dm_out char *pcTagOut, dm_in size_t uTagCap)
{
  const char *pcTag = NULL;

  if ((NULL != pcTagOut) && (uTagCap > 0u))
  {
    pcTagOut[0] = '\0';
  }
  if (uLen > BF_GLOBAL_RULES_MAX_BYTES)
  {
    return DM_OVERFLOW;
  }
  if ((0u == uLen) || (NULL == pcContent))
  {
    return DM_OK;
  }
  if (DM_FALSE == bf_rules__is_valid_utf8_and_ctrl(pcContent, uLen))
  {
    return DM_INVALID;
  }
  if ((NULL != strstr(pcContent, "<!-- botflow:agents:begin")) ||
      (NULL != strstr(pcContent, "<!-- botflow:agents:end")))
  {
    return DM_INVALID;
  }
  if (DM_TRUE == bf_rules__scan_pem(pcContent, uLen))
  {
    pcTag = "pem_private_key";
  }
  if (NULL == pcTag)
  {
    pcTag = bf_rules__scan_prefixes(pcContent, uLen);
  }
  if ((NULL == pcTag) && (DM_TRUE == bf_rules__scan_bearer(pcContent, uLen)))
  {
    pcTag = "bearer_token";
  }
  if ((NULL == pcTag) && (DM_TRUE == bf_rules__scan_inline_kv(pcContent, uLen)))
  {
    pcTag = "inline_secret";
  }
  if (NULL != pcTag)
  {
    bf_dfx_ctx_st stDfx;
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "RULES_SECRET_BLOCKED";
    stDfx.i32Rc = DM_PERM;
    BF_DFX_WARN_RL(&g_stRulesSecretRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx, "category=%s", pcTag);
    if ((NULL != pcTagOut) && (uTagCap > 0u))
    {
      bf_chat__copy_str(pcTagOut, uTagCap, pcTag);
    }
    return DM_PERM;
  }
  return DM_OK;
}

/* ======================== Migration #12 & 生命周期 ======================== */

int bf_chat_global_rules_migrate_v12_init(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstS = NULL;
  bool_t bHasTable = DM_FALSE;
  bool_t bHasMd = DM_FALSE;
  bool_t bHasRev = DM_FALSE;
  bool_t bHasMs = DM_FALSE;
  bool_t bHasBy = DM_FALSE;
  int iRc = DM_OK;

  bf_rules__mu_ensure();
  if (NULL == pstDb)
  {
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb, "PRAGMA table_info(chat_mem_global);", &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcCol = dm_db_col_text(pstS, 1);
    bHasTable = DM_TRUE;
    if (NULL == pcCol)
    {
      continue;
    }
    if (0 == strcmp(pcCol, "agents_md"))
      bHasMd = DM_TRUE;
    else if (0 == strcmp(pcCol, "agents_md_rev"))
      bHasRev = DM_TRUE;
    else if (0 == strcmp(pcCol, "agents_md_updated_ms"))
      bHasMs = DM_TRUE;
    else if (0 == strcmp(pcCol, "agents_md_updated_by"))
      bHasBy = DM_TRUE;
  }
  dm_db_finalize(pstS);
  if (DM_FALSE == bHasTable)
  {
    return DM_OK;
  }
  if ((DM_OK == iRc) && (DM_FALSE == bHasMd))
  {
    iRc = dm_db_exec(pstDb, "ALTER TABLE chat_mem_global ADD COLUMN agents_md TEXT NOT NULL "
                            "DEFAULT '';");
  }
  if ((DM_OK == iRc) && (DM_FALSE == bHasRev))
  {
    iRc = dm_db_exec(pstDb, "ALTER TABLE chat_mem_global ADD COLUMN agents_md_rev INTEGER NOT "
                            "NULL DEFAULT 0;");
  }
  if ((DM_OK == iRc) && (DM_FALSE == bHasMs))
  {
    iRc = dm_db_exec(pstDb, "ALTER TABLE chat_mem_global ADD COLUMN agents_md_updated_ms INTEGER "
                            "NOT NULL DEFAULT 0;");
  }
  if ((DM_OK == iRc) && (DM_FALSE == bHasBy))
  {
    iRc = dm_db_exec(pstDb, "ALTER TABLE chat_mem_global ADD COLUMN agents_md_updated_by TEXT NOT "
                            "NULL DEFAULT '';");
  }
  return iRc;
}

void bf_chat_global_rules_fini(void)
{
  if (DM_TRUE == g_bRulesMuInit)
  {
    dm_mutex_lock(&g_stRulesMu);
    bf_rules__snap_clear(&g_stRulesActive);
    bf_rules__snap_clear(&g_stRulesStaged);
    g_bRulesHasStaged = DM_FALSE;
    g_pfRulesOnChanged = NULL;
    g_pfRulesMountStatus = NULL;
    g_pvRulesHookUser = NULL;
    g_u32RulesHookEpoch++;
    dm_mutex_unlock(&g_stRulesMu);
    dm_mutex_destroy(&g_stRulesMu);
    g_bRulesMuInit = DM_FALSE;
  }
  memset(&g_stRulesSecretRl, 0, sizeof(g_stRulesSecretRl));
}

void bf_chat_global_rules_free(dm_io bf_chat_global_rules_st *pstRules)
{
  if (NULL == pstRules)
  {
    return;
  }
  if (NULL != pstRules->pcContent)
  {
    dm_free_tag(pstRules->pcContent);
  }
  memset(pstRules, 0, sizeof(*pstRules));
}

void bf_chat_global_rules_stage_sync_snapshot(dm_in const char *pcContent, dm_in size_t uLen,
                                              dm_in int64 i64Rev, dm_in int64 i64UpdatedMs,
                                              dm_in const char *pcUpdatedBy)
{
  bf_rules__mu_ensure();
  dm_mutex_lock(&g_stRulesMu);
  bf_rules__snap_set(&g_stRulesStaged, pcContent, uLen, i64Rev, i64UpdatedMs, pcUpdatedBy);
  g_bRulesHasStaged = DM_TRUE;
  dm_mutex_unlock(&g_stRulesMu);
}

void bf_chat_global_rules_commit_staged_sync(void)
{
  bf_rules__mu_ensure();
  dm_mutex_lock(&g_stRulesMu);
  if (DM_TRUE == g_bRulesHasStaged)
  {
    bf_rules__snap_clear(&g_stRulesActive);
    g_stRulesActive = g_stRulesStaged;
    memset(&g_stRulesStaged, 0, sizeof(g_stRulesStaged));
    g_bRulesHasStaged = DM_FALSE;
  }
  dm_mutex_unlock(&g_stRulesMu);
}

void bf_chat_global_rules_notify_changed(void)
{
  bf_chat_rules_on_changed_fn pfCb = NULL;
  void *pvUser = NULL;
  char *pcCopy = NULL;
  size_t uLen = 0u;
  int64 i64Rev = 0;

  if (DM_FALSE == g_bRulesMuInit)
  {
    return;
  }
  dm_mutex_lock(&g_stRulesMu);
  pfCb = g_pfRulesOnChanged;
  pvUser = g_pvRulesHookUser;
  if (NULL != pfCb)
  {
    uLen = g_stRulesActive.uLen;
    i64Rev = g_stRulesActive.i64Rev;
    pcCopy = bf_rules__strndup((NULL != g_stRulesActive.pcContent) ? g_stRulesActive.pcContent : "",
                               uLen);
  }
  dm_mutex_unlock(&g_stRulesMu);

  if ((NULL != pfCb) && (NULL != pcCopy))
  {
    pfCb(pcCopy, uLen, i64Rev, pvUser);
  }
  if (NULL != pcCopy)
  {
    dm_free_tag(pcCopy);
  }
}

uint32 bf_chat_global_rules_get_mount_status(dm_out bf_chat_rules_mount_stat_st *pastOut,
                                             dm_in uint32 u32Cap)
{
  static const char *const s_apcVendors[3] = {"claude", "codex", "agy"};
  bf_chat_rules_mount_status_fn pfStatus = NULL;
  void *pvUser = NULL;
  uint32 u32I = 0u;
  uint32 u32N = 0u;

  if ((NULL == pastOut) || (0u == u32Cap))
  {
    return 0u;
  }
  if (DM_TRUE == g_bRulesMuInit)
  {
    dm_mutex_lock(&g_stRulesMu);
    pfStatus = g_pfRulesMountStatus;
    pvUser = g_pvRulesHookUser;
    dm_mutex_unlock(&g_stRulesMu);
  }
  if (NULL != pfStatus)
  {
    return pfStatus(pastOut, u32Cap, pvUser);
  }
  u32N = (u32Cap < 3u) ? u32Cap : 3u;
  for (u32I = 0u; u32I < u32N; u32I++)
  {
    memset(&pastOut[u32I], 0, sizeof(pastOut[u32I]));
    bf_chat__copy_str(pastOut[u32I].acVendor, sizeof(pastOut[u32I].acVendor), s_apcVendors[u32I]);
    bf_chat__copy_str(pastOut[u32I].acStatus, sizeof(pastOut[u32I].acStatus), "uninitialized");
  }
  return u32N;
}

/* ======================== DM_LANE_DB 异步读写作业 ======================== */

static int bf_rules__read_row_db(dm_in dm_db_st *pstDb, dm_out bf_chat_global_rules_st *pstOut)
{
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  memset(pstOut, 0, sizeof(*pstOut));
  iRc = dm_db_prep(pstDb,
                   "SELECT agents_md, agents_md_rev, agents_md_updated_ms, agents_md_updated_by "
                   "FROM chat_mem_global WHERE id=1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcMd = dm_db_col_text(pstS, 0);
    const char *pcBy = dm_db_col_text(pstS, 3);
    size_t uLen = (NULL != pcMd) ? strlen(pcMd) : 0u;
    pstOut->pcContent = bf_rules__strndup((NULL != pcMd) ? pcMd : "", uLen);
    pstOut->uLen = (NULL != pstOut->pcContent) ? uLen : 0u;
    pstOut->i64Rev = dm_db_col_int64(pstS, 1);
    pstOut->i64UpdatedMs = dm_db_col_int64(pstS, 2);
    bf_chat__copy_str(pstOut->acUpdatedBy, sizeof(pstOut->acUpdatedBy), (NULL != pcBy) ? pcBy : "");
  }
  else
  {
    pstOut->pcContent = bf_rules__strndup("", 0u);
    pstOut->uLen = 0u;
  }
  dm_db_finalize(pstS);
  return (NULL != pstOut->pcContent) ? DM_OK : DM_ALLOC;
}

static int bf_rules__set_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_rules_db_job_st *pstJ = (bf_rules_db_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int64 i64Now = bf_now_utc_ms();
  int64 i64CurRev = 0;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT OR IGNORE INTO chat_mem_global(id, content, updated_ms) "
                   "VALUES(1, '', ?1);",
                   &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstS, 1, i64Now);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb, "SELECT agents_md_rev FROM chat_mem_global WHERE id=1;", &pstS);
    if (DM_OK == iRc)
    {
      if (DM_DB_ROW == dm_db_step(pstS))
      {
        i64CurRev = dm_db_col_int64(pstS, 0);
      }
      dm_db_finalize(pstS);
    }
  }
  if ((DM_OK == iRc) && (pstJ->i64ExpectedRev >= 0) && (pstJ->i64ExpectedRev != i64CurRev))
  {
    dm_db_rollback(pstDb);
    pstJ->stOut.i64Rev = i64CurRev;
    return BF_CHAT_E_RULES_CONFLICT;
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_mem_global SET agents_md=?1, agents_md_rev=agents_md_rev+1, "
                     "agents_md_updated_ms=?2, agents_md_updated_by=?3 WHERE id=1;",
                     &pstS);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstS, 1, (NULL != pstJ->pcContentIn) ? pstJ->pcContentIn : "",
                            (int)pstJ->uLenIn);
      (void)dm_db_bind_int64(pstS, 2, i64Now);
      (void)dm_db_bind_text(pstS, 3, pstJ->acUpdatedByIn, -1);
      iRc = dm_db_step(pstS);
      dm_db_finalize(pstS);
    }
  }
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  iRc = dm_db_commit(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  pstJ->stOut.pcContent = bf_rules__strndup(pstJ->pcContentIn, pstJ->uLenIn);
  pstJ->stOut.uLen = (NULL != pstJ->stOut.pcContent) ? pstJ->uLenIn : 0u;
  pstJ->stOut.i64Rev = i64CurRev + 1;
  pstJ->stOut.i64UpdatedMs = i64Now;
  bf_chat__copy_str(pstJ->stOut.acUpdatedBy, sizeof(pstJ->stOut.acUpdatedBy), pstJ->acUpdatedByIn);
  return (NULL != pstJ->stOut.pcContent) ? DM_OK : DM_ALLOC;
}

static int bf_rules__get_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_rules_db_job_st *pstJ = (bf_rules_db_job_st *)pvUser;
  return bf_rules__read_row_db(pstDb, &pstJ->stOut);
}

static void bf_rules__io_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_rules_db_job_st *pstJ = (bf_rules_db_job_st *)pvUser;
  if (NULL == pstJ)
  {
    return;
  }
  if ((DM_OK == iRc) && (DM_TRUE == pstJ->bIsWrite))
  {
    bf_rules__mu_ensure();
    dm_mutex_lock(&g_stRulesMu);
    bf_rules__snap_set(&g_stRulesActive, pstJ->stOut.pcContent, pstJ->stOut.uLen,
                       pstJ->stOut.i64Rev, pstJ->stOut.i64UpdatedMs, pstJ->stOut.acUpdatedBy);
    dm_mutex_unlock(&g_stRulesMu);
    bf_chat__notify_sync_change("global_rules", "agents_md", NULL);
    bf_chat_global_rules_notify_changed();
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  }
  if (NULL != pstJ->pcContentIn)
  {
    dm_free_tag(pstJ->pcContentIn);
  }
  bf_chat_global_rules_free(&pstJ->stOut);
  dm_free_tag(pstJ);
}

int bf_chat_global_rules_get_async(dm_in bf_chat_global_rules_cb pfDone, dm_io void *pvUser)
{
  bf_rules_db_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (NULL == pfDone)
  {
    return DM_INVALID;
  }
  pstJ = (bf_rules_db_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->bIsWrite = DM_FALSE;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_rules__get_db_job, bf_rules__io_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat_global_rules_set_async(dm_in const char *pcContent, dm_in size_t uLen,
                                   dm_in int64 i64ExpectedRev, dm_in const char *pcUpdatedBy,
                                   dm_in bf_chat_global_rules_cb pfDone, dm_io void *pvUser)
{
  bf_rules_db_job_st *pstJ = NULL;
  char acTag[32];
  int iRc = DM_OK;

  if ((NULL == pcContent) || (NULL == pfDone))
  {
    return DM_INVALID;
  }
  iRc = bf_chat_global_rules_validate_and_scan(pcContent, uLen, acTag, sizeof(acTag));
  if (DM_OK != iRc)
  {
    return iRc;
  }
  pstJ = (bf_rules_db_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->bIsWrite = DM_TRUE;
  pstJ->pcContentIn = bf_rules__strndup(pcContent, uLen);
  if (NULL == pstJ->pcContentIn)
  {
    dm_free_tag(pstJ);
    return DM_ALLOC;
  }
  pstJ->uLenIn = uLen;
  pstJ->i64ExpectedRev = i64ExpectedRev;
  bf_chat__copy_str(pstJ->acUpdatedByIn, sizeof(pstJ->acUpdatedByIn),
                    ((NULL != pcUpdatedBy) && ('\0' != pcUpdatedBy[0])) ? pcUpdatedBy : "local");
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_rules__set_db_job, bf_rules__io_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ->pcContentIn);
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== Slice B: L4 钩子与启动异步对账 ======================== */

typedef struct bf_rules_boot_job
{
  uint32 u32HookEpoch;
  bf_chat_global_rules_st stOut;
} bf_rules_boot_job_st;

void bf_chat_global_rules_set_hooks(dm_in bf_chat_rules_on_changed_fn pfOnChanged,
                                    dm_in bf_chat_rules_mount_status_fn pfMountStatus,
                                    dm_io void *pvUser)
{
  bf_rules__mu_ensure();
  dm_mutex_lock(&g_stRulesMu);
  g_pfRulesOnChanged = pfOnChanged;
  g_pfRulesMountStatus = pfMountStatus;
  g_pvRulesHookUser = pvUser;
  g_u32RulesHookEpoch++;
  dm_mutex_unlock(&g_stRulesMu);
}

static int bf_rules__boot_reconcile_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_rules_boot_job_st *pstJ = (bf_rules_boot_job_st *)pvUser;
  return bf_rules__read_row_db(pstDb, &pstJ->stOut);
}

static void bf_rules__boot_reconcile_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_rules_boot_job_st *pstJ = (bf_rules_boot_job_st *)pvUser;
  bool_t bShouldNotify = DM_FALSE;

  if (NULL == pstJ)
  {
    return;
  }
  if ((DM_OK == iRc) && (DM_TRUE == g_bRulesMuInit) &&
      ((pstJ->stOut.i64Rev > 0) || (pstJ->stOut.uLen > 0u)))
  {
    dm_mutex_lock(&g_stRulesMu);
    if ((pstJ->u32HookEpoch == g_u32RulesHookEpoch) && (NULL != g_pfRulesOnChanged))
    {
      bf_rules__snap_set(&g_stRulesActive, pstJ->stOut.pcContent, pstJ->stOut.uLen,
                         pstJ->stOut.i64Rev, pstJ->stOut.i64UpdatedMs, pstJ->stOut.acUpdatedBy);
      bShouldNotify = DM_TRUE;
    }
    dm_mutex_unlock(&g_stRulesMu);
  }
  if (DM_TRUE == bShouldNotify)
  {
    bf_chat_global_rules_notify_changed();
  }
  bf_chat_global_rules_free(&pstJ->stOut);
  dm_free_tag(pstJ);
}

int bf_chat_global_rules_boot_reconcile(void)
{
  bf_rules_boot_job_st *pstJ = NULL;
  uint32 u32Epoch = 0u;
  int iRc = DM_OK;

  if (DM_FALSE == g_bRulesMuInit)
  {
    return DM_OK;
  }
  dm_mutex_lock(&g_stRulesMu);
  if (NULL == g_pfRulesOnChanged)
  {
    dm_mutex_unlock(&g_stRulesMu);
    return DM_OK;
  }
  u32Epoch = g_u32RulesHookEpoch;
  dm_mutex_unlock(&g_stRulesMu);

  pstJ = (bf_rules_boot_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->u32HookEpoch = u32Epoch;
  iRc = dm_db_submit(bf_rules__boot_reconcile_db_job, bf_rules__boot_reconcile_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}
