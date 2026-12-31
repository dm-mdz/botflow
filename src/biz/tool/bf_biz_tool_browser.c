/**
 ******************************************************************************
 * @file    bf_biz_tool_browser.c
 * @brief   B4 内置浏览器安全实现：URL 黑白名单 ACL（单项目 128 上限）、
 *          BF-242 独立双锁解耦、CDP 白名单/超时与 DOM 密码框强脱敏 + DoS 防护。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.tool.browser"

#include "bf_biz_tool_priv.h"

#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <string.h>

/* ============================ 内置浏览器 URL ACL ============================ */

/* 迭代式大小写无关通配符匹配（支持 '*' 与 '?'，O(N*M) 最坏、无递归栈溢出） */
static bool_t bf__tool_glob_imatch(dm_in const char *pcPat, dm_in const char *pcStr)
{
  const char *pcP = pcPat;
  const char *pcS = pcStr;
  const char *pcStar = NULL;
  const char *pcMatch = NULL;

  while ('\0' != *pcS)
  {
    if (('*' == *pcP))
    {
      pcStar = pcP++;
      pcMatch = pcS;
    }
    else if (('?' == *pcP) || (bf__tool_ascii_lower(*pcP) == bf__tool_ascii_lower(*pcS)))
    {
      pcP++;
      pcS++;
    }
    else if (NULL != pcStar)
    {
      pcP = pcStar + 1;
      pcS = ++pcMatch;
    }
    else
    {
      return DM_FALSE;
    }
  }
  while ('*' == *pcP)
  {
    pcP++;
  }
  return ('\0' == *pcP) ? DM_TRUE : DM_FALSE;
}

/* 校验 URL 合法性并剥离 userinfo@、port 与 [IPv6] 提取权威 host（P0-2 防绕过） */
static bool_t bf__tool_parse_url_authority(dm_in const char *pcUrl, dm_out char *pcHost,
                                           dm_in size_t uHostCap, dm_out char *pcCleanUrl,
                                           dm_in size_t uCleanCap)
{
  const char *pcScheme = NULL;
  const char *pcAuthStart = pcUrl;
  const char *pcAuthEnd = NULL;
  const char *pcAt = NULL;
  const char *pcHostStart = NULL;
  const char *pcHostEnd = NULL;
  const char *pcP = NULL;
  size_t uHostLen = 0u;

  pcHost[0] = '\0';
  if ((NULL != pcCleanUrl) && (uCleanCap > 0u))
  {
    pcCleanUrl[0] = '\0';
  }
  if ((NULL == pcUrl) || ('\0' == pcUrl[0]))
  {
    return DM_FALSE;
  }

  /* 拒绝含反斜杠或控制字符的畸形/走私 URL */
  for (pcP = pcUrl; '\0' != *pcP; pcP++)
  {
    unsigned char u8Ch = (unsigned char)*pcP;
    if ((u8Ch < 0x20u) || (0x7Fu == u8Ch) || ('\\' == *pcP))
    {
      return DM_FALSE;
    }
  }

  pcScheme = strstr(pcUrl, "://");
  if (NULL != pcScheme)
  {
    pcAuthStart = pcScheme + 3;
  }
  pcAuthEnd = pcAuthStart;
  while (('\0' != *pcAuthEnd) && ('/' != *pcAuthEnd) && ('?' != *pcAuthEnd) && ('#' != *pcAuthEnd))
  {
    pcAuthEnd++;
  }
  if (pcAuthEnd == pcAuthStart)
  {
    return DM_FALSE;
  }

  /* 从 authority 内最后一个 '@' 之后提取真实 host（剥离 user:pass@ 前缀） */
  for (pcP = pcAuthEnd; pcP > pcAuthStart; pcP--)
  {
    if ('@' == *(pcP - 1))
    {
      pcAt = pcP - 1;
      break;
    }
  }
  pcHostStart = (NULL != pcAt) ? (pcAt + 1) : pcAuthStart;
  if (pcHostStart >= pcAuthEnd)
  {
    return DM_FALSE;
  }

  if ('[' == *pcHostStart)
  {
    /* 兼容 [IPv6] 与可选 :port */
    const char *pcRBracket =
        (const char *)memchr(pcHostStart, ']', (size_t)(pcAuthEnd - pcHostStart));
    if ((NULL == pcRBracket) || (pcRBracket <= (pcHostStart + 1)))
    {
      return DM_FALSE;
    }
    if (((pcRBracket + 1) < pcAuthEnd) && (':' != pcRBracket[1]))
    {
      return DM_FALSE;
    }
    pcHostEnd = pcRBracket + 1;
  }
  else
  {
    const char *pcColon = (const char *)memchr(pcHostStart, ':', (size_t)(pcAuthEnd - pcHostStart));
    pcHostEnd = (NULL != pcColon) ? pcColon : pcAuthEnd;
    if ((NULL != pcColon) && ((pcColon + 1) < pcAuthEnd))
    {
      /* 端口部分仅允许 ASCII 数字 */
      for (pcP = pcColon + 1; pcP < pcAuthEnd; pcP++)
      {
        if ((*pcP < '0') || (*pcP > '9'))
        {
          return DM_FALSE;
        }
      }
    }
  }

  uHostLen = (size_t)(pcHostEnd - pcHostStart);
  if ((0u == uHostLen) || (uHostLen >= uHostCap))
  {
    return DM_FALSE;
  }
  memcpy(pcHost, pcHostStart, uHostLen);
  pcHost[uHostLen] = '\0';

  /* 构造已剥离 userinfo@ 的干净 URL，供含 "://" 或 "/" 的完整路径规则匹配 */
  if ((NULL != pcCleanUrl) && (uCleanCap > 0u))
  {
    size_t uPrefixLen = (size_t)(pcAuthStart - pcUrl);
    size_t uRestLen = strlen(pcHostStart);
    if ((uPrefixLen + uRestLen + 1u) <= uCleanCap)
    {
      if (uPrefixLen > 0u)
      {
        memcpy(pcCleanUrl, pcUrl, uPrefixLen);
      }
      memcpy(pcCleanUrl + uPrefixLen, pcHostStart, uRestLen);
      pcCleanUrl[uPrefixLen + uRestLen] = '\0';
    }
    else
    {
      bf_str_copy(pcCleanUrl, uCleanCap, pcHostStart);
    }
  }
  return DM_TRUE;
}

int bf_biz_tool_browser_acl_set_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                   dm_in const char *pcMode, dm_in const char *pcPattern,
                                   dm_in bool_t bEnabled, dm_out int64 *pi64IdOut)
{
  size_t uPatLen = 0u;
  bool_t bIsWhitelist = DM_FALSE;
  dm_stmt_st *pstStmt = NULL;
  int64 i64ExistingID = 0;
  int64 i64TotalCnt = 0;
  int64 i64Now = bf_now_utc_ms();
  int64 i64OutID = 0;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (i64ProjID <= 0) || (NULL == pcMode) || (NULL == pcPattern))
  {
    return DM_INVALID;
  }
  if (0 == strcmp(pcMode, "whitelist"))
  {
    bIsWhitelist = DM_TRUE;
  }
  else if (0 == strcmp(pcMode, "blacklist"))
  {
    bIsWhitelist = DM_FALSE;
  }
  else
  {
    return DM_INVALID;
  }

  uPatLen = strlen(pcPattern);
  if ((0u == uPatLen) || (uPatLen > BF_BROWSER_PATTERN_MAX))
  {
    return DM_INVALID;
  }

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  /* 检查是否已存在同 (proj_id, mode, pattern) 规则 */
  iRc = dm_db_prep(pstDb,
                   "SELECT id FROM tool_browser_acl WHERE proj_id=?1 AND mode=?2 AND pattern=?3;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
    (void)dm_db_bind_text(pstStmt, 2, pcMode, -1);
    (void)dm_db_bind_text(pstStmt, 3, pcPattern, -1);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      i64ExistingID = dm_db_col_int64(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  if ((DM_OK == iRc) && (0 == i64ExistingID))
  {
    iRc = dm_db_prep(pstDb, "SELECT COUNT(*) FROM tool_browser_acl WHERE proj_id=?1;", &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        i64TotalCnt = dm_db_col_int64(pstStmt, 0);
      }
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
    if ((DM_OK == iRc) && (i64TotalCnt >= (int64)BF_BROWSER_ACL_MAX))
    {
      dm_db_rollback(pstDb);
      return DM_RANGE;
    }
  }

  if (DM_OK == iRc)
  {
    if (i64ExistingID > 0)
    {
      iRc = dm_db_prep(pstDb, "UPDATE tool_browser_acl SET enabled=?1, updated_ms=?2 WHERE id=?3;",
                       &pstStmt);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_int(pstStmt, 1, (DM_TRUE == bEnabled) ? 1 : 0);
        (void)dm_db_bind_int64(pstStmt, 2, i64Now);
        (void)dm_db_bind_int64(pstStmt, 3, i64ExistingID);
        iRc = dm_db_step(pstStmt);
        dm_db_finalize(pstStmt);
        pstStmt = NULL;
      }
      i64OutID = i64ExistingID;
    }
    else
    {
      iRc = dm_db_prep(pstDb,
                       "INSERT INTO tool_browser_acl(proj_id, mode, pattern, enabled, created_ms, "
                       "updated_ms) VALUES(?1, ?2, ?3, ?4, ?5, ?5);",
                       &pstStmt);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
        (void)dm_db_bind_text(pstStmt, 2, pcMode, -1);
        (void)dm_db_bind_text(pstStmt, 3, pcPattern, -1);
        (void)dm_db_bind_int(pstStmt, 4, (DM_TRUE == bEnabled) ? 1 : 0);
        (void)dm_db_bind_int64(pstStmt, 5, i64Now);
        iRc = dm_db_step(pstStmt);
        dm_db_finalize(pstStmt);
        pstStmt = NULL;
      }
      if (DM_OK == iRc)
      {
        i64OutID = dm_db_last_rowid(pstDb);
      }
    }
  }

  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }

  if (DM_TRUE == g_stBizTool.bInited)
  {
    bf__tool_acl_cache_upsert(i64OutID, i64ProjID, bIsWhitelist, pcPattern, bEnabled);
  }
  if (NULL != pi64IdOut)
  {
    *pi64IdOut = i64OutID;
  }
  return DM_OK;
}

int bf_biz_tool_browser_acl_update_db(dm_in dm_db_st *pstDb, dm_in int64 i64ID,
                                      dm_in int64 i64ProjID, dm_in const char *pcMode,
                                      dm_in const char *pcPattern, dm_in bool_t bEnabled)
{
  size_t uPatLen = 0u;
  bool_t bIsWhitelist = DM_FALSE;
  dm_stmt_st *pstStmt = NULL;
  int64 i64RowProj = 0;
  int64 i64DupID = 0;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  if ((NULL == pstDb) || (i64ID <= 0) || (NULL == pcMode) || (NULL == pcPattern))
  {
    return DM_INVALID;
  }
  if (0 == strcmp(pcMode, "whitelist"))
  {
    bIsWhitelist = DM_TRUE;
  }
  else if (0 != strcmp(pcMode, "blacklist"))
  {
    return DM_INVALID;
  }
  uPatLen = strlen(pcPattern);
  if ((0u == uPatLen) || (uPatLen > BF_BROWSER_PATTERN_MAX))
  {
    return DM_INVALID;
  }

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb, "SELECT proj_id FROM tool_browser_acl WHERE id=?1;", &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      i64RowProj = dm_db_col_int64(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if ((DM_OK == iRc) && ((i64RowProj <= 0) || ((i64ProjID > 0) && (i64RowProj != i64ProjID))))
  {
    dm_db_rollback(pstDb);
    return DM_NOT_FOUND;
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT id FROM tool_browser_acl WHERE proj_id=?1 AND mode=?2 "
                     "AND pattern=?3 AND id<>?4;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64RowProj);
      (void)dm_db_bind_text(pstStmt, 2, pcMode, -1);
      (void)dm_db_bind_text(pstStmt, 3, pcPattern, -1);
      (void)dm_db_bind_int64(pstStmt, 4, i64ID);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        i64DupID = dm_db_col_int64(pstStmt, 0);
      }
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }
  if ((DM_OK == iRc) && (i64DupID > 0))
  {
    dm_db_rollback(pstDb);
    return DM_EXISTS;
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE tool_browser_acl SET mode=?1, pattern=?2, enabled=?3, "
                     "updated_ms=?4 WHERE id=?5;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pcMode, -1);
      (void)dm_db_bind_text(pstStmt, 2, pcPattern, -1);
      (void)dm_db_bind_int(pstStmt, 3, (DM_TRUE == bEnabled) ? 1 : 0);
      (void)dm_db_bind_int64(pstStmt, 4, i64Now);
      (void)dm_db_bind_int64(pstStmt, 5, i64ID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }
  iRc = (DM_OK == iRc) ? dm_db_commit(pstDb) : (dm_db_rollback(pstDb), iRc);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_TRUE == g_stBizTool.bInited)
  {
    bf__tool_acl_cache_upsert(i64ID, i64RowProj, bIsWhitelist, pcPattern, bEnabled);
  }
  return DM_OK;
}

int bf_biz_tool_browser_acl_delete_db(dm_in dm_db_st *pstDb, dm_in int64 i64ID,
                                      dm_in int64 i64ProjID)
{
  dm_stmt_st *pstStmt = NULL;
  int iChanged = 0;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (i64ID <= 0))
  {
    return DM_INVALID;
  }
  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (i64ProjID > 0)
  {
    iRc = dm_db_prep(pstDb, "DELETE FROM tool_browser_acl WHERE id=?1 AND proj_id=?2;", &pstStmt);
  }
  else
  {
    iRc = dm_db_prep(pstDb, "DELETE FROM tool_browser_acl WHERE id=?1;", &pstStmt);
  }
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ID);
    if (i64ProjID > 0)
    {
      (void)dm_db_bind_int64(pstStmt, 2, i64ProjID);
    }
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (DM_OK == iRc)
  {
    iChanged = dm_db_changes(pstDb);
  }
  if ((DM_OK == iRc) && (0 == iChanged))
  {
    dm_db_rollback(pstDb);
    return DM_NOT_FOUND;
  }
  iRc = (DM_OK == iRc) ? dm_db_commit(pstDb) : (dm_db_rollback(pstDb), iRc);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_TRUE == g_stBizTool.bInited)
  {
    bf__tool_acl_cache_remove(i64ID);
  }
  return DM_OK;
}

int bf_biz_tool_browser_acl_list_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                    dm_out bf_tool_acl_rule_st *pastOut, dm_in uint32 u32Cap,
                                    dm_out uint32 *pu32Count)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (i64ProjID <= 0) || (NULL == pu32Count))
  {
    return DM_INVALID;
  }
  *pu32Count = 0u;

  iRc = dm_db_prep(pstDb,
                   "SELECT id, proj_id, mode, pattern, enabled, created_ms, updated_ms "
                   "FROM tool_browser_acl WHERE proj_id=?1 ORDER BY id ASC;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
  while (DM_DB_ROW == dm_db_step(pstStmt))
  {
    if ((NULL != pastOut) && (u32Cnt < u32Cap))
    {
      bf_tool_acl_rule_st *pstR = &pastOut[u32Cnt];
      memset(pstR, 0, sizeof(*pstR));
      pstR->i64ID = dm_db_col_int64(pstStmt, 0);
      pstR->i64ProjID = dm_db_col_int64(pstStmt, 1);
      bf_str_copy(pstR->acMode, sizeof(pstR->acMode), dm_db_col_text(pstStmt, 2));
      bf_str_copy(pstR->acPattern, sizeof(pstR->acPattern), dm_db_col_text(pstStmt, 3));
      pstR->bEnabled = (0 != dm_db_col_int(pstStmt, 4)) ? DM_TRUE : DM_FALSE;
      pstR->i64CreatedMs = dm_db_col_int64(pstStmt, 5);
      pstR->i64UpdatedMs = dm_db_col_int64(pstStmt, 6);
    }
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  *pu32Count = (NULL != pastOut && u32Cnt > u32Cap) ? u32Cap : u32Cnt;
  return DM_OK;
}

int bf_biz_tool_browser_acl_check(dm_in int64 i64ProjID, dm_in const char *pcUrl)
{
  char acHost[256];
  char acCleanUrl[1024];
  uint32 u32I = 0u;
  bool_t bHasWhitelist = DM_FALSE;
  bool_t bWhitelistMatched = DM_FALSE;

  if ((i64ProjID <= 0) || (NULL == pcUrl) || ('\0' == pcUrl[0]))
  {
    return DM_INVALID;
  }
  if (DM_FALSE ==
      bf__tool_parse_url_authority(pcUrl, acHost, sizeof(acHost), acCleanUrl, sizeof(acCleanUrl)))
  {
    return DM_INVALID;
  }
  if (DM_FALSE == g_stBizTool.bInited)
  {
    return DM_OK;
  }

  dm_mutex_lock(&g_stBizTool.stLock);
  for (u32I = 0u; u32I < BF_TOOL_ACL_CACHE_MAX; u32I++)
  {
    const bf__tool_acl_entry_st *pstE = &g_stBizTool.astAclCache[u32I];
    bool_t bFullUrlPat = DM_FALSE;
    bool_t bHit = DM_FALSE;

    if ((DM_FALSE == pstE->bUsed) || (DM_FALSE == pstE->bEnabled) || (pstE->i64ProjID != i64ProjID))
    {
      continue;
    }
    /* 不含 "://" 与 "/" 的域名规则仅匹配剥离 userinfo@ 后的真实 host（P0-2） */
    bFullUrlPat =
        ((NULL != strstr(pstE->acPattern, "://")) || (NULL != strchr(pstE->acPattern, '/')))
            ? DM_TRUE
            : DM_FALSE;
    if (DM_TRUE == bFullUrlPat)
    {
      bHit = bf__tool_glob_imatch(pstE->acPattern, acCleanUrl);
    }
    else
    {
      bHit = bf__tool_glob_imatch(pstE->acPattern, acHost);
    }

    if (DM_FALSE == pstE->bIsWhitelist)
    {
      if (DM_TRUE == bHit)
      {
        dm_mutex_unlock(&g_stBizTool.stLock);
        return BF_TOOL_E_ACL_DENIED;
      }
    }
    else
    {
      bHasWhitelist = DM_TRUE;
      if (DM_TRUE == bHit)
      {
        bWhitelistMatched = DM_TRUE;
      }
    }
  }
  dm_mutex_unlock(&g_stBizTool.stLock);

  if ((DM_TRUE == bHasWhitelist) && (DM_FALSE == bWhitelistMatched))
  {
    return BF_TOOL_E_ACL_DENIED;
  }
  return DM_OK;
}

/* ============================ BF-242 浏览器独立双锁 ============================ */

static bf_browser_lock_state_st *bf__tool_browser_lock_slot(dm_in int64 i64ProjID,
                                                            dm_in bool_t bCreate)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;

  for (u32I = 0u; u32I < BF_TOOL_BROWSER_PROJ_MAX; u32I++)
  {
    if (DM_TRUE == g_stBizTool.abBrowserLockUsed[u32I])
    {
      if (g_stBizTool.astBrowserLocks[u32I].i64ProjID == i64ProjID)
      {
        return &g_stBizTool.astBrowserLocks[u32I];
      }
    }
    else if (i32Free < 0)
    {
      i32Free = (int32)u32I;
    }
  }
  if ((DM_TRUE == bCreate) && (i32Free >= 0))
  {
    memset(&g_stBizTool.astBrowserLocks[i32Free], 0, sizeof(g_stBizTool.astBrowserLocks[i32Free]));
    g_stBizTool.abBrowserLockUsed[i32Free] = DM_TRUE;
    g_stBizTool.astBrowserLocks[i32Free].i64ProjID = i64ProjID;
    return &g_stBizTool.astBrowserLocks[i32Free];
  }
  return NULL;
}

int bf_biz_tool_browser_lock(dm_in int64 i64ProjID, dm_in bf_tool_lock_kind_et eKind,
                             dm_in bool_t bActive, dm_in const char *pcOrigin,
                             dm_out bf_browser_lock_state_st *pstOut)
{
  bf_browser_lock_state_st *pstL = NULL;

  if ((DM_FALSE == g_stBizTool.bInited) || (i64ProjID <= 0))
  {
    return DM_INVALID;
  }
  if ((BF_TOOL_LOCK_AUTOFILL != eKind) && (BF_TOOL_LOCK_TAKEOVER != eKind))
  {
    return DM_INVALID;
  }

  dm_mutex_lock(&g_stBizTool.stLock);
  pstL = bf__tool_browser_lock_slot(i64ProjID, DM_TRUE);
  if (NULL == pstL)
  {
    dm_mutex_unlock(&g_stBizTool.stLock);
    return DM_BUSY;
  }

  /* BF-242 严格物理分离：autofill 与 takeover 互不覆盖清零 */
  if (BF_TOOL_LOCK_AUTOFILL == eKind)
  {
    pstL->bAutofillLocked = bActive;
    if ((DM_TRUE == bActive) && (NULL != pcOrigin))
    {
      bf_str_copy(pstL->acLockedOrigin, sizeof(pstL->acLockedOrigin), pcOrigin);
    }
    else if (DM_FALSE == bActive)
    {
      pstL->acLockedOrigin[0] = '\0';
    }
  }
  else
  {
    if (DM_TRUE == bActive)
    {
      if (pstL->u32TakeoverCount < 1000u)
      {
        pstL->u32TakeoverCount++;
      }
    }
    else if (pstL->u32TakeoverCount > 0u)
    {
      pstL->u32TakeoverCount--;
    }
  }

  if (NULL != pstOut)
  {
    *pstOut = *pstL;
  }
  dm_mutex_unlock(&g_stBizTool.stLock);
  return DM_OK;
}

int bf_biz_tool_browser_lock_get(dm_in int64 i64ProjID, dm_out bf_browser_lock_state_st *pstOut)
{
  bf_browser_lock_state_st *pstL = NULL;

  if ((i64ProjID <= 0) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->i64ProjID = i64ProjID;
  if (DM_FALSE == g_stBizTool.bInited)
  {
    return DM_OK;
  }

  dm_mutex_lock(&g_stBizTool.stLock);
  pstL = bf__tool_browser_lock_slot(i64ProjID, DM_FALSE);
  if (NULL != pstL)
  {
    *pstOut = *pstL;
  }
  dm_mutex_unlock(&g_stBizTool.stLock);
  return DM_OK;
}

int bf_biz_tool_browser_check_ai_access(dm_in int64 i64ProjID, dm_in bf_tool_browser_op_et eOp)
{
  bf_browser_lock_state_st stLock;
  int iRc = DM_OK;

  (void)eOp;
  iRc = bf_biz_tool_browser_lock_get(i64ProjID, &stLock);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  /* 保管库代填锁优先隐藏视图并阻断截图/提取；其次人工接管锁阻断 AI 读写 */
  if (DM_TRUE == stLock.bAutofillLocked)
  {
    return BF_TOOL_E_BROWSER_LOCKED;
  }
  if (stLock.u32TakeoverCount > 0u)
  {
    return BF_TOOL_E_TAKEOVER_ACTIVE;
  }
  return DM_OK;
}

int bf_biz_tool_browser_cdp_check(dm_in int64 i64ProjID, dm_in const char *pcMethod,
                                  dm_in const char *pcUrlOpt, dm_in uint32 u32ElapsedMs,
                                  dm_in uint32 u32TimeoutMs)
{
  static const char *const s_apcAllowedCdp[] = {
      "Page.navigate",           "Page.reload",          "Page.captureScreenshot",
      "Page.getLayoutMetrics",   "Page.startScreencast", "Page.stopScreencast",
      "Page.screencastFrameAck", "DOM.getDocument",      "DOM.querySelector",
      "DOM.getOuterHTML",        "Runtime.evaluate",     "Input.dispatchMouseEvent",
      "Input.dispatchKeyEvent",  "Input.insertText",     "Emulation.setDeviceMetricsOverride"};
  uint32 u32I = 0u;
  bool_t bAllowed = DM_FALSE;
  int iRc = DM_OK;

  if ((i64ProjID <= 0) || (NULL == pcMethod) || ('\0' == pcMethod[0]))
  {
    return DM_INVALID;
  }
  iRc = bf_biz_tool_browser_check_ai_access(i64ProjID, BF_TOOL_BOP_CDP);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  for (u32I = 0u; u32I < ARRAY_SIZE(s_apcAllowedCdp); u32I++)
  {
    if (0 == strcmp(pcMethod, s_apcAllowedCdp[u32I]))
    {
      bAllowed = DM_TRUE;
      break;
    }
  }
  if (DM_FALSE == bAllowed)
  {
    return DM_PERM;
  }

  if ((NULL != pcUrlOpt) && ('\0' != pcUrlOpt[0]))
  {
    iRc = bf_biz_tool_browser_acl_check(i64ProjID, pcUrlOpt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }

  if ((u32TimeoutMs > 0u) && (u32ElapsedMs >= u32TimeoutMs))
  {
    return BF_TOOL_E_SCRIPT_TIMEOUT;
  }
  return DM_OK;
}

/* ============================ DOM 密码框强脱敏 + DoS 预算防护 ============================ */

static int bf__tool_parse_one_attr(dm_in const char *pcTag, dm_in size_t uTagLen,
                                   dm_io size_t *puPos, dm_io uint64 *pu64Steps,
                                   dm_in uint64 u64Budget, dm_out bf__tool_tag_attr_st *pstA)
{
  size_t uPos = *puPos;

  memset(pstA, 0, sizeof(*pstA));
  pstA->uNameOff = uPos;
  while ((uPos < uTagLen) && (DM_FALSE == bf__tool_is_ws(pcTag[uPos])) && ('=' != pcTag[uPos]) &&
         ('>' != pcTag[uPos]) && ('/' != pcTag[uPos]))
  {
    uPos++;
    if (++(*pu64Steps) > u64Budget)
    {
      return DM_OVERFLOW;
    }
  }
  pstA->uNameLen = uPos - pstA->uNameOff;
  while ((uPos < uTagLen) && (DM_TRUE == bf__tool_is_ws(pcTag[uPos])))
  {
    uPos++;
    if (++(*pu64Steps) > u64Budget)
    {
      return DM_OVERFLOW;
    }
  }
  if ((uPos >= uTagLen) || ('=' != pcTag[uPos]))
  {
    *puPos = uPos;
    return DM_OK;
  }
  uPos++;
  while ((uPos < uTagLen) && (DM_TRUE == bf__tool_is_ws(pcTag[uPos])))
  {
    uPos++;
    if (++(*pu64Steps) > u64Budget)
    {
      return DM_OVERFLOW;
    }
  }
  pstA->bHasVal = DM_TRUE;
  pstA->uRawValStart = uPos;
  if ((uPos < uTagLen) && (('"' == pcTag[uPos]) || ('\'' == pcTag[uPos])))
  {
    char cQ = pcTag[uPos++];
    pstA->uValOff = uPos;
    while ((uPos < uTagLen) && (cQ != pcTag[uPos]))
    {
      uPos++;
      if (++(*pu64Steps) > u64Budget)
      {
        return DM_OVERFLOW;
      }
    }
    pstA->uValLen = uPos - pstA->uValOff;
    if ((uPos >= uTagLen) || (cQ != pcTag[uPos]))
    {
      return DM_INVALID;
    }
    uPos++;
    pstA->uRawValEnd = uPos;
  }
  else
  {
    pstA->uValOff = uPos;
    while ((uPos < uTagLen) && (DM_FALSE == bf__tool_is_ws(pcTag[uPos])) && ('>' != pcTag[uPos]) &&
           !(('/' == pcTag[uPos]) && ((uPos + 1u) < uTagLen) && ('>' == pcTag[uPos + 1u])))
    {
      uPos++;
      if (++(*pu64Steps) > u64Budget)
      {
        return DM_OVERFLOW;
      }
    }
    pstA->uValLen = uPos - pstA->uValOff;
    pstA->uRawValEnd = uPos;
  }
  *puPos = uPos;
  return DM_OK;
}

static bool_t bf__tool_attr_is_sensitive(dm_in const char *pcTag,
                                         dm_in const bf__tool_tag_attr_st *pstA,
                                         dm_in bool_t bIsInput)
{
  if (DM_FALSE == pstA->bHasVal)
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == bIsInput) &&
      (DM_TRUE == bf__tool_ieq_n(pcTag + pstA->uNameOff, pstA->uNameLen, "type")))
  {
    const char *pcV = pcTag + pstA->uValOff;
    size_t uVL = pstA->uValLen;
    while ((uVL > 0u) && (DM_TRUE == bf__tool_is_ws(*pcV)))
    {
      pcV++;
      uVL--;
    }
    while ((uVL > 0u) && (DM_TRUE == bf__tool_is_ws(pcV[uVL - 1u])))
    {
      uVL--;
    }
    if (DM_TRUE == bf__tool_ieq_n(pcV, uVL, "password"))
    {
      return DM_TRUE;
    }
  }
  if ((DM_TRUE == bf__tool_ieq_n(pcTag + pstA->uNameOff, pstA->uNameLen, "autocomplete")) &&
      (DM_TRUE == bf__tool_icontains_n(pcTag + pstA->uValOff, pstA->uValLen, "password")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

/* 扫描单个标签属性，检查是否为密码敏感字段并改写 value="[REDACTED]" */
static int bf__tool_redact_tag(dm_in const char *pcTag, dm_in size_t uTagLen,
                               dm_io uint64 *pu64Steps, dm_in uint64 u64Budget,
                               dm_out bool_t *pbIsPwdTextarea, dm_io bf__tool_buf_st *pstOut)
{
  bf__tool_tag_attr_st astAttrs[64];
  uint32 u32AttrCnt = 0u;
  size_t uPos = 1u;
  size_t uNameStart = 1u;
  size_t uNameLen = 0u;
  bool_t bIsInput = DM_FALSE;
  bool_t bIsTextarea = DM_FALSE;
  bool_t bSensitive = DM_FALSE;

  *pbIsPwdTextarea = DM_FALSE;
  while ((uPos < uTagLen) && (DM_FALSE == bf__tool_is_ws(pcTag[uPos])) && ('/' != pcTag[uPos]) &&
         ('>' != pcTag[uPos]))
  {
    uPos++;
    if (++(*pu64Steps) > u64Budget)
    {
      return DM_OVERFLOW;
    }
  }
  uNameLen = uPos - uNameStart;
  bIsInput = bf__tool_ieq_n(pcTag + uNameStart, uNameLen, "input");
  bIsTextarea = bf__tool_ieq_n(pcTag + uNameStart, uNameLen, "textarea");
  if ((DM_FALSE == bIsInput) && (DM_FALSE == bIsTextarea))
  {
    return bf__tool_buf_append(pstOut, pcTag, uTagLen);
  }

  /* 第一阶段：解析全部属性，确保 value 在 type/autocomplete 之前也能被捕获 */
  while ((uPos < uTagLen) && ('>' != pcTag[uPos]))
  {
    bf__tool_tag_attr_st stA;
    int iAttrRc = DM_OK;

    while ((uPos < uTagLen) && ((DM_TRUE == bf__tool_is_ws(pcTag[uPos])) || ('/' == pcTag[uPos])))
    {
      uPos++;
      if (++(*pu64Steps) > u64Budget)
      {
        return DM_OVERFLOW;
      }
    }
    if ((uPos >= uTagLen) || ('>' == pcTag[uPos]))
    {
      break;
    }
    iAttrRc = bf__tool_parse_one_attr(pcTag, uTagLen, &uPos, pu64Steps, u64Budget, &stA);
    if (DM_OK != iAttrRc)
    {
      return iAttrRc;
    }
    if (DM_TRUE == bf__tool_attr_is_sensitive(pcTag, &stA, bIsInput))
    {
      bSensitive = DM_TRUE;
    }
    if (u32AttrCnt >= ARRAY_SIZE(astAttrs))
    {
      return DM_OVERFLOW;
    }
    astAttrs[u32AttrCnt++] = stA;
  }

  if (DM_FALSE == bSensitive)
  {
    return bf__tool_buf_append(pstOut, pcTag, uTagLen);
  }
  if (DM_TRUE == bIsTextarea)
  {
    *pbIsPwdTextarea = DM_TRUE;
  }
  /* 第二阶段：将所有 value 属性原位替换为 "[REDACTED]" */
  return bf__tool_emit_redacted_values(pcTag, uTagLen, astAttrs, u32AttrCnt, pstOut);
}

static int bf__tool_step_pwd_textarea(dm_in const char *pcHtml, dm_in size_t uHtmlLen,
                                      dm_io size_t *puPos, dm_io uint64 *pu64Steps,
                                      dm_in uint64 u64Budget, dm_io uint32 *pu32Depth,
                                      dm_io bool_t *pbInPwdTextarea, dm_io bf__tool_buf_st *pstOut)
{
  size_t uPos = *puPos;
  size_t uScan = 0u;
  size_t uAfter = 0u;
  size_t uCloseEnd = 0u;
  int iRc = DM_OK;

  if (('<' != pcHtml[uPos]) || ((uPos + 10u) >= uHtmlLen) || ('/' != pcHtml[uPos + 1u]))
  {
    *puPos = uPos + 1u;
    return DM_OK;
  }
  uScan = uPos + 2u;
  while ((uScan < uHtmlLen) && (DM_TRUE == bf__tool_is_ws(pcHtml[uScan])))
  {
    uScan++;
    if (++(*pu64Steps) > u64Budget)
    {
      return DM_OVERFLOW;
    }
  }
  if (((uScan + 8u) >= uHtmlLen) || (DM_FALSE == bf__tool_ieq_n(pcHtml + uScan, 8u, "textarea")))
  {
    *puPos = uPos + 1u;
    return DM_OK;
  }
  uAfter = uScan + 8u;
  while ((uAfter < uHtmlLen) && (DM_TRUE == bf__tool_is_ws(pcHtml[uAfter])))
  {
    uAfter++;
    if (++(*pu64Steps) > u64Budget)
    {
      return DM_OVERFLOW;
    }
  }
  if ((uAfter >= uHtmlLen) || ('>' != pcHtml[uAfter]))
  {
    *puPos = uPos + 1u;
    return DM_OK;
  }
  uCloseEnd = uAfter + 1u;
  iRc = bf__tool_buf_append(pstOut, "[REDACTED]", 10u);
  if (DM_OK == iRc)
  {
    iRc = bf__tool_buf_append(pstOut, pcHtml + uPos, uCloseEnd - uPos);
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (*pu32Depth > 0u)
  {
    (*pu32Depth)--;
  }
  *pbInPwdTextarea = DM_FALSE;
  *puPos = uCloseEnd;
  return DM_OK;
}

static int bf__tool_scan_html_comment(dm_in const char *pcHtml, dm_in size_t uHtmlLen,
                                      dm_io size_t *puPos, dm_io uint64 *pu64Steps,
                                      dm_in uint64 u64Budget, dm_io bf__tool_buf_st *pstOut)
{
  size_t uPos = *puPos;
  size_t uCmtEnd = uPos + 4u;
  bool_t bCmtClosed = DM_FALSE;
  int iRc = DM_OK;

  while ((uCmtEnd + 2u) < uHtmlLen)
  {
    if (++(*pu64Steps) > u64Budget)
    {
      return DM_OVERFLOW;
    }
    if (('-' == pcHtml[uCmtEnd]) && ('-' == pcHtml[uCmtEnd + 1u]) && ('>' == pcHtml[uCmtEnd + 2u]))
    {
      uCmtEnd += 3u;
      bCmtClosed = DM_TRUE;
      break;
    }
    uCmtEnd++;
  }
  if (DM_FALSE == bCmtClosed)
  {
    return DM_INVALID;
  }
  iRc = bf__tool_buf_append(pstOut, pcHtml + uPos, uCmtEnd - uPos);
  if (DM_OK == iRc)
  {
    *puPos = uCmtEnd;
  }
  return iRc;
}

static int bf__tool_find_tag_end(dm_in const char *pcHtml, dm_in size_t uHtmlLen,
                                 dm_in size_t uTagStart, dm_io uint64 *pu64Steps,
                                 dm_in uint64 u64Budget, dm_out size_t *puTagEndOut)
{
  size_t uTagEnd = uTagStart + 1u;
  char cQuote = '\0';
  bool_t bExpectValQuote = DM_FALSE;

  while (uTagEnd < uHtmlLen)
  {
    char cCh = pcHtml[uTagEnd];
    if (++(*pu64Steps) > u64Budget)
    {
      return DM_OVERFLOW;
    }
    if ('\0' != cQuote)
    {
      if (cCh == cQuote)
      {
        cQuote = '\0';
        bExpectValQuote = DM_FALSE;
      }
      uTagEnd++;
      continue;
    }
    if ('>' == cCh)
    {
      *puTagEndOut = uTagEnd + 1u;
      return DM_OK;
    }
    if ('<' == cCh)
    {
      return DM_INVALID;
    }
    if ('=' == cCh)
    {
      bExpectValQuote = DM_TRUE;
    }
    else if (('"' == cCh) || ('\'' == cCh))
    {
      if (DM_FALSE == bExpectValQuote)
      {
        return DM_INVALID;
      }
      cQuote = cCh;
      bExpectValQuote = DM_FALSE;
    }
    else if (DM_FALSE == bf__tool_is_ws(cCh))
    {
      bExpectValQuote = DM_FALSE;
    }
    uTagEnd++;
  }
  return DM_INVALID;
}

static int bf__tool_process_html_tag(dm_in const char *pcHtml, dm_in size_t uHtmlLen,
                                     dm_io size_t *puPos, dm_io uint64 *pu64Steps,
                                     dm_in uint64 u64Budget, dm_io uint32 *pu32Depth,
                                     dm_io bool_t *pbInPwdTextarea, dm_io bf__tool_buf_st *pstOut)
{
  size_t uTagStart = *puPos;
  size_t uTagEnd = 0u;
  size_t uTagLen = 0u;
  bool_t bClosing = DM_FALSE;
  bool_t bSpecial = DM_FALSE;
  bool_t bSelfClose = DM_FALSE;
  size_t uNameIdx = 0u;
  size_t uNameEnd = 0u;
  int iRc = bf__tool_find_tag_end(pcHtml, uHtmlLen, uTagStart, pu64Steps, u64Budget, &uTagEnd);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  uTagLen = uTagEnd - uTagStart;
  bClosing = ((uTagLen >= 2u) && ('/' == pcHtml[uTagStart + 1u])) ? DM_TRUE : DM_FALSE;
  bSpecial =
      ((uTagLen >= 2u) && (('!' == pcHtml[uTagStart + 1u]) || ('?' == pcHtml[uTagStart + 1u])))
          ? DM_TRUE
          : DM_FALSE;
  bSelfClose = ((uTagLen >= 3u) && ('/' == pcHtml[uTagEnd - 2u])) ? DM_TRUE : DM_FALSE;
  uNameIdx = uTagStart + ((DM_TRUE == bClosing) ? 2u : 1u);
  uNameEnd = uNameIdx;
  while ((uNameEnd < uTagEnd) && (DM_FALSE == bf__tool_is_ws(pcHtml[uNameEnd])) &&
         ('/' != pcHtml[uNameEnd]) && ('>' != pcHtml[uNameEnd]))
  {
    uNameEnd++;
  }

  if ((DM_FALSE == bSpecial) && (uNameEnd > uNameIdx))
  {
    size_t uNameLen = uNameEnd - uNameIdx;
    if (DM_TRUE == bClosing)
    {
      if (*pu32Depth > 0u)
      {
        (*pu32Depth)--;
      }
    }
    else if ((DM_FALSE == bSelfClose) &&
             (DM_FALSE == bf__tool_is_void_tag(pcHtml + uNameIdx, uNameLen)))
    {
      if (++(*pu32Depth) > BF_BROWSER_DOM_MAX_DEPTH)
      {
        return DM_OVERFLOW;
      }
    }
  }

  if ((DM_FALSE == bClosing) && (DM_FALSE == bSpecial))
  {
    bool_t bStartPwdTa = DM_FALSE;
    iRc = bf__tool_redact_tag(pcHtml + uTagStart, uTagLen, pu64Steps, u64Budget, &bStartPwdTa,
                              pstOut);
    if (DM_TRUE == bStartPwdTa)
    {
      *pbInPwdTextarea = DM_TRUE;
    }
  }
  else
  {
    iRc = bf__tool_buf_append(pstOut, pcHtml + uTagStart, uTagLen);
  }
  if (DM_OK == iRc)
  {
    *puPos = uTagEnd;
  }
  return iRc;
}

int bf_biz_tool_browser_redact_html(dm_in const char *pcHtml, dm_in size_t uHtmlLen,
                                    dm_out char **ppcOut, dm_out size_t *puOutLen)
{
  bf__tool_buf_st stOut;
  uint64 u64Budget = 0u;
  uint64 u64Steps = 0u;
  uint32 u32Depth = 0u;
  size_t uPos = 0u;
  bool_t bInPwdTextarea = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pcHtml) || (NULL == ppcOut))
  {
    return DM_INVALID;
  }
  *ppcOut = NULL;
  if (NULL != puOutLen)
  {
    *puOutLen = 0u;
  }
  if (uHtmlLen > BF_BROWSER_DOM_MAX_BYTES)
  {
    return DM_OVERFLOW;
  }

  memset(&stOut, 0, sizeof(stOut));
  u64Budget = 8ULL * (uint64)uHtmlLen + 65536ULL;

  while ((DM_OK == iRc) && (uPos < uHtmlLen))
  {
    if (++u64Steps > u64Budget)
    {
      iRc = DM_OVERFLOW;
      break;
    }
    if (DM_TRUE == bInPwdTextarea)
    {
      iRc = bf__tool_step_pwd_textarea(pcHtml, uHtmlLen, &uPos, &u64Steps, u64Budget, &u32Depth,
                                       &bInPwdTextarea, &stOut);
      continue;
    }
    if ('<' != pcHtml[uPos])
    {
      iRc = bf__tool_buf_append(&stOut, pcHtml + uPos, 1u);
      uPos++;
      continue;
    }
    if (((uPos + 4u) <= uHtmlLen) && (0 == memcmp(pcHtml + uPos, "<!--", 4u)))
    {
      iRc = bf__tool_scan_html_comment(pcHtml, uHtmlLen, &uPos, &u64Steps, u64Budget, &stOut);
      continue;
    }
    iRc = bf__tool_process_html_tag(pcHtml, uHtmlLen, &uPos, &u64Steps, u64Budget, &u32Depth,
                                    &bInPwdTextarea, &stOut);
  }

  /* 密码 <textarea> 直至 EOF 未闭合：安全失败擦零返回 */
  if ((DM_OK == iRc) && (DM_TRUE == bInPwdTextarea))
  {
    iRc = DM_INVALID;
  }

  /* 安全失败原则：任何错误均擦零并释放缓冲，绝不放行原文 */
  if (DM_OK != iRc)
  {
    if (NULL != stOut.pcData)
    {
      dm_crypto_zero(stOut.pcData, stOut.uCap);
      dm_free_tag(stOut.pcData);
    }
    return iRc;
  }

  if (NULL == stOut.pcData)
  {
    stOut.pcData = (char *)dm_calloc_tag(1u, 1u, DM_MEM_TAG_SCENARIO);
    if (NULL == stOut.pcData)
    {
      return DM_ALLOC;
    }
  }
  *ppcOut = stOut.pcData;
  if (NULL != puOutLen)
  {
    *puOutLen = stOut.uLen;
  }
  return DM_OK;
}

int bf_biz_tool_browser_extract(dm_in int64 i64ProjID, dm_in const char *pcRawHtml,
                                dm_in size_t uRawLen, dm_out char **ppcOut, dm_out size_t *puOutLen)
{
  int iRc = bf_biz_tool_browser_check_ai_access(i64ProjID, BF_TOOL_BOP_READ_DOM);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  return bf_biz_tool_browser_redact_html(pcRawHtml, uRawLen, ppcOut, puOutLen);
}
