/**
 ******************************************************************************
 * @file    bf_svc_gate_vault_grant.c
 * @brief   BF-660 密码箱细粒度授权表（sec_vault_grant）CRUD、O(1) 内存缓存、
 *          单次消费撤销与跨设备零明文双路径（本地直执 / 0x04 敏感票据）决策引擎。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.vault.grant"

#include "bf_mem_tags.h"
#include "bf_svc_sec_priv.h"
#include "common/bf_dfx_log.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/mem.h>

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define BF_VAULT_GRANT_MAX 256u

typedef struct bf_vault_grant_slot
{
  bool_t bUsed;
  bf_sec_vault_grant_st stGrant;
} bf_vault_grant_slot_st;

typedef struct bf_vault_grant_mgr
{
  bool_t bLockReady;
  dm_mutex_t stLock;
  bf_vault_grant_slot_st astSlots[BF_VAULT_GRANT_MAX];
} bf_vault_grant_mgr_st;

typedef struct bf_vault_grant_db_job
{
  bool_t bRevokeOnly;
  bf_sec_vault_grant_st stGrant;
} bf_vault_grant_db_job_st;

static bf_vault_grant_mgr_st g_stVaultGrantMgr;

static bool_t vault_grant__valid_usage(dm_in const char *pcUsage)
{
  return ((NULL != pcUsage) &&
          ((0 == strcmp(pcUsage, "*")) || (0 == strcmp(pcUsage, "browser_autofill")) ||
           (0 == strcmp(pcUsage, "term_secret")) || (0 == strcmp(pcUsage, "vault_run")) ||
           (0 == strcmp(pcUsage, "mcp_mount"))))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t vault_grant__valid_mode(dm_in const char *pcMode)
{
  return ((NULL != pcMode) && ((0 == strcmp(pcMode, "lease")) || (0 == strcmp(pcMode, "once")) ||
                               (0 == strcmp(pcMode, "always"))))
             ? DM_TRUE
             : DM_FALSE;
}

static int64 vault_grant__effective_expires(dm_in int64 i64BaseMs, dm_in int64 i64RawExpiresMs)
{
  int64 i64Cap = 0;

  if (i64BaseMs <= 0)
    return 0;
  i64Cap = i64BaseMs + BF_VAULT_LEASE_TTL_MS;
  if ((i64RawExpiresMs <= 0) || (i64RawExpiresMs > i64Cap))
    return i64Cap;
  return i64RawExpiresMs;
}

static bool_t vault_grant__usage_match(dm_in const char *pcGrantUsage, dm_in const char *pcReqUsage)
{
  if ((NULL == pcGrantUsage) || (0 == strcmp(pcGrantUsage, "*")))
    return DM_TRUE;
  if ((NULL == pcReqUsage) || (0 == strcmp(pcReqUsage, "*")))
    return DM_FALSE;
  return (0 == strcmp(pcGrantUsage, pcReqUsage)) ? DM_TRUE : DM_FALSE;
}

static bool_t vault_grant__dev_match(dm_in const char *pcPattern, dm_in const char *pcActual)
{
  if ((NULL == pcPattern) || ('\0' == pcPattern[0]) || (0 == strcmp(pcPattern, "*")))
    return DM_TRUE;
  if ((NULL == pcActual) || ('\0' == pcActual[0]))
    return DM_FALSE;
  return (0 == strcmp(pcPattern, pcActual)) ? DM_TRUE : DM_FALSE;
}

static bool_t vault_grant__is_ip_literal(dm_in const char *pcHost)
{
  size_t uI = 0u;
  bool_t bAllDigitDot = DM_TRUE;

  if ((NULL == pcHost) || ('\0' == pcHost[0]))
    return DM_FALSE;
  if ('[' == pcHost[0])
    return DM_TRUE;
  for (uI = 0u; '\0' != pcHost[uI]; uI++)
  {
    unsigned char uc = (unsigned char)pcHost[uI];
    if ((0 == isdigit(uc)) && ('.' != uc))
    {
      bAllDigitDot = DM_FALSE;
      break;
    }
  }
  return bAllDigitDot;
}

static bool_t vault_grant__parse_port(dm_in const char *pcPort, dm_in size_t uLen,
                                      dm_out uint16 *pu16Port)
{
  uint32 u32V = 0u;
  size_t uI = 0u;

  if ((NULL == pcPort) || (0u == uLen) || (uLen > 5u) || (NULL == pu16Port))
    return DM_FALSE;
  for (uI = 0u; uI < uLen; uI++)
  {
    if (0 == isdigit((unsigned char)pcPort[uI]))
      return DM_FALSE;
    u32V = (u32V * 10u) + (uint32)(pcPort[uI] - '0');
  }
  if ((0u == u32V) || (u32V > 65535u))
    return DM_FALSE;
  *pu16Port = (uint16)u32V;
  return DM_TRUE;
}

static bool_t vault_grant__split_host_port(dm_in const char *pcAuth, dm_in size_t uAuthLen,
                                           dm_in bool_t bAllowWildcard, dm_out char *pcHostOut,
                                           dm_in size_t uHostCap, dm_out bool_t *pbHasPort,
                                           dm_out uint16 *pu16Port)
{
  size_t uHostLen = uAuthLen;
  size_t uI = 0u;

  *pbHasPort = DM_FALSE;
  *pu16Port = 0u;
  pcHostOut[0] = '\0';
  if ((0u == uAuthLen) || (uAuthLen >= uHostCap))
    return DM_FALSE;
  if ('[' == pcAuth[0])
  {
    const char *pcRb = (const char *)memchr(pcAuth, ']', uAuthLen);
    if ((NULL == pcRb) || (pcRb == pcAuth + 1))
      return DM_FALSE;
    uHostLen = (size_t)((pcRb - pcAuth) + 1);
    if (uHostLen < uAuthLen)
    {
      if ((':' != pcAuth[uHostLen]) ||
          (DM_FALSE ==
           vault_grant__parse_port(pcAuth + uHostLen + 1u, uAuthLen - uHostLen - 1u, pu16Port)))
        return DM_FALSE;
      *pbHasPort = DM_TRUE;
    }
  }
  else
  {
    const char *pcColon = (const char *)memchr(pcAuth, ':', uAuthLen);
    if (NULL != pcColon)
    {
      uHostLen = (size_t)(pcColon - pcAuth);
      if (DM_FALSE == vault_grant__parse_port(pcColon + 1u, uAuthLen - uHostLen - 1u, pu16Port))
        return DM_FALSE;
      *pbHasPort = DM_TRUE;
    }
  }
  if ((0u == uHostLen) || (uHostLen >= uHostCap) || ('.' == pcAuth[0]) ||
      ('.' == pcAuth[uHostLen - 1u]))
    return DM_FALSE;
  for (uI = 0u; uI < uHostLen; uI++)
  {
    unsigned char uc = (unsigned char)pcAuth[uI];
    if ((uc <= 0x20u) || ('@' == uc) || ('/' == uc) || ('?' == uc) || ('#' == uc))
      return DM_FALSE;
    if ('*' == uc)
    {
      if ((DM_FALSE == bAllowWildcard) || (0u != uI) || (uHostLen < 3u) || ('.' != pcAuth[1]))
        return DM_FALSE;
    }
    pcHostOut[uI] = (char)tolower(uc);
  }
  pcHostOut[uHostLen] = '\0';
  return DM_TRUE;
}

static bool_t vault_grant__parse_origin(dm_in const char *pcUrl, dm_out char acScheme[16],
                                        dm_out char acHost[256], dm_out uint16 *pu16Port)
{
  const char *pcSep = NULL;
  const char *pcAuth = NULL;
  const char *pcEnd = NULL;
  size_t uSchemeLen = 0u;
  size_t uI = 0u;
  bool_t bHasPort = DM_FALSE;
  uint16 u16Port = 0u;

  acScheme[0] = '\0';
  acHost[0] = '\0';
  *pu16Port = 0u;
  if ((NULL == pcUrl) || ('\0' == pcUrl[0]))
    return DM_FALSE;
  pcSep = strstr(pcUrl, "://");
  if ((NULL == pcSep) || (pcSep == pcUrl))
    return DM_FALSE;
  uSchemeLen = (size_t)(pcSep - pcUrl);
  if ((0u == uSchemeLen) || (uSchemeLen >= 16u))
    return DM_FALSE;
  for (uI = 0u; uI < uSchemeLen; uI++)
    acScheme[uI] = (char)tolower((unsigned char)pcUrl[uI]);
  acScheme[uSchemeLen] = '\0';
  if ((0 != strcmp(acScheme, "https")) && (0 != strcmp(acScheme, "http")))
    return DM_FALSE;
  pcAuth = pcSep + 3u;
  pcEnd = pcAuth;
  while (('\0' != *pcEnd) && ('/' != *pcEnd) && ('?' != *pcEnd) && ('#' != *pcEnd))
  {
    if (('@' == *pcEnd) || ((unsigned char)*pcEnd <= 0x20u))
      return DM_FALSE;
    pcEnd++;
  }
  if (DM_FALSE == vault_grant__split_host_port(pcAuth, (size_t)(pcEnd - pcAuth), DM_FALSE, acHost,
                                               256u, &bHasPort, &u16Port))
    return DM_FALSE;
  *pu16Port = (DM_TRUE == bHasPort) ? u16Port : ((0 == strcmp(acScheme, "https")) ? 443u : 80u);
  return DM_TRUE;
}

static bool_t vault_grant__parse_scope_token(dm_in const char *pcTok, dm_out bool_t *pbHasScheme,
                                             dm_out char acScheme[16], dm_out bool_t *pbWildcard,
                                             dm_out char acHost[256], dm_out bool_t *pbHasPort,
                                             dm_out uint16 *pu16Port)
{
  const char *pcSep = NULL;
  const char *pcAuth = pcTok;
  const char *pcEnd = NULL;
  size_t uAuthLen = 0u;

  *pbHasScheme = DM_FALSE;
  *pbWildcard = DM_FALSE;
  *pbHasPort = DM_FALSE;
  *pu16Port = 0u;
  acScheme[0] = '\0';
  acHost[0] = '\0';
  if ((NULL == pcTok) || ('\0' == pcTok[0]) || (0 == strcmp(pcTok, "*")))
    return DM_FALSE;
  pcSep = strstr(pcTok, "://");
  if (NULL != pcSep)
  {
    size_t uSLen = (size_t)(pcSep - pcTok);
    size_t uI = 0u;
    if ((0u == uSLen) || (uSLen >= 16u))
      return DM_FALSE;
    for (uI = 0u; uI < uSLen; uI++)
      acScheme[uI] = (char)tolower((unsigned char)pcTok[uI]);
    acScheme[uSLen] = '\0';
    if ((0 != strcmp(acScheme, "https")) && (0 != strcmp(acScheme, "http")))
      return DM_FALSE;
    *pbHasScheme = DM_TRUE;
    pcAuth = pcSep + 3u;
  }
  pcEnd = pcAuth;
  while (('\0' != *pcEnd) && ('/' != *pcEnd) && ('?' != *pcEnd) && ('#' != *pcEnd))
  {
    if (('@' == *pcEnd) || ((unsigned char)*pcEnd <= 0x20u))
      return DM_FALSE;
    pcEnd++;
  }
  uAuthLen = (size_t)(pcEnd - pcAuth);
  if (DM_FALSE ==
      vault_grant__split_host_port(pcAuth, uAuthLen, DM_TRUE, acHost, 256u, pbHasPort, pu16Port))
    return DM_FALSE;
  if (('*' == acHost[0]) && ('.' == acHost[1]))
  {
    const char *pcBase = acHost + 2u;
    if ((NULL == strchr(pcBase, '.')) || (DM_TRUE == vault_grant__is_ip_literal(pcBase)))
      return DM_FALSE;
    *pbWildcard = DM_TRUE;
  }
  else if ((0 != strcmp(acHost, "localhost")) && (NULL == strchr(acHost, '.')))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t vault_grant__token_matches_origin(dm_in const char *pcTok,
                                                dm_in const char *pcTgtScheme,
                                                dm_in const char *pcTgtHost,
                                                dm_in uint16 u16TgtPort)
{
  bool_t bHasScheme = DM_FALSE;
  bool_t bWildcard = DM_FALSE;
  bool_t bHasPort = DM_FALSE;
  char acScheme[16];
  char acHost[256];
  uint16 u16Port = 0u;
  uint16 u16ExpPort = 0u;

  if (DM_FALSE == vault_grant__parse_scope_token(pcTok, &bHasScheme, acScheme, &bWildcard, acHost,
                                                 &bHasPort, &u16Port))
    return DM_FALSE;
  if (DM_TRUE == bHasScheme)
  {
    if (0 != strcmp(acScheme, pcTgtScheme))
      return DM_FALSE;
    u16ExpPort = (DM_TRUE == bHasPort) ? u16Port : ((0 == strcmp(acScheme, "https")) ? 443u : 80u);
  }
  else
  {
    bool_t bLoopback = ((0 == strcmp(acHost, "localhost")) || (0 == strcmp(acHost, "127.0.0.1")))
                           ? DM_TRUE
                           : DM_FALSE;
    if ((DM_FALSE == bLoopback) && (0 != strcmp(pcTgtScheme, "https")))
      return DM_FALSE;
    u16ExpPort =
        (DM_TRUE == bHasPort) ? u16Port : ((0 == strcmp(pcTgtScheme, "https")) ? 443u : 80u);
  }
  if (u16ExpPort != u16TgtPort)
    return DM_FALSE;
  if (DM_TRUE == bWildcard)
  {
    const char *pcSuffix = acHost + 1u; /* ".example.com" */
    size_t uSufLen = strlen(pcSuffix);
    size_t uTgtLen = strlen(pcTgtHost);
    if ((DM_TRUE == vault_grant__is_ip_literal(pcTgtHost)) || (uTgtLen <= uSufLen))
      return DM_FALSE;
    return (0 == strcmp(pcTgtHost + (uTgtLen - uSufLen), pcSuffix)) ? DM_TRUE : DM_FALSE;
  }
  return (0 == strcmp(acHost, pcTgtHost)) ? DM_TRUE : DM_FALSE;
}

static bool_t vault_grant__is_concrete_origin_scope(dm_in const char *pcScope)
{
  const char *pcP = pcScope;
  bool_t bAny = DM_FALSE;

  if ((NULL == pcScope) || ('\0' == pcScope[0]))
    return DM_FALSE;
  while ('\0' != *pcP)
  {
    char acTok[256];
    size_t uLen = 0u;
    bool_t bHasS = DM_FALSE, bWild = DM_FALSE, bHasP = DM_FALSE;
    char acS[16], acH[256];
    uint16 u16P = 0u;
    while ((' ' == *pcP) || ('\t' == *pcP) || (',' == *pcP))
      pcP++;
    if ('\0' == *pcP)
      break;
    while (('\0' != *pcP) && (',' != *pcP) && (uLen + 1u < sizeof(acTok)))
      acTok[uLen++] = *pcP++;
    while ((uLen > 0u) && ((' ' == acTok[uLen - 1u]) || ('\t' == acTok[uLen - 1u])))
      uLen--;
    acTok[uLen] = '\0';
    if (DM_FALSE == vault_grant__parse_scope_token(acTok, &bHasS, acS, &bWild, acH, &bHasP, &u16P))
      return DM_FALSE;
    bAny = DM_TRUE;
  }
  return bAny;
}

bool_t gate_vault_scope_matches_origin(dm_in const char *pcItemScope,
                                       dm_in const char *pcTargetOrigin)
{
  char acTgtScheme[16];
  char acTgtHost[256];
  uint16 u16TgtPort = 0u;
  const char *pcP = pcItemScope;

  if ((NULL == pcItemScope) || ('\0' == pcItemScope[0]) || (NULL == pcTargetOrigin) ||
      ('\0' == pcTargetOrigin[0]))
    return DM_FALSE;
  if (DM_FALSE == vault_grant__parse_origin(pcTargetOrigin, acTgtScheme, acTgtHost, &u16TgtPort))
    return DM_FALSE;
  while ('\0' != *pcP)
  {
    char acTok[256];
    size_t uLen = 0u;
    while ((' ' == *pcP) || ('\t' == *pcP) || (',' == *pcP))
      pcP++;
    if ('\0' == *pcP)
      break;
    while (('\0' != *pcP) && (',' != *pcP) && (uLen + 1u < sizeof(acTok)))
      acTok[uLen++] = *pcP++;
    while ((uLen > 0u) && ((' ' == acTok[uLen - 1u]) || ('\t' == acTok[uLen - 1u])))
      uLen--;
    acTok[uLen] = '\0';
    if (DM_TRUE == vault_grant__token_matches_origin(acTok, acTgtScheme, acTgtHost, u16TgtPort))
      return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t vault_grant__scope_match(dm_in const char *pcPattern, dm_in const char *pcActual)
{
  size_t uPatLen = 0u;

  if ((NULL == pcPattern) || ('\0' == pcPattern[0]) || (0 == strcmp(pcPattern, "*")))
    return DM_TRUE;
  if ((NULL == pcActual) || ('\0' == pcActual[0]))
    return DM_FALSE;
  if (0 == strcmp(pcPattern, pcActual))
    return DM_TRUE;
  uPatLen = strlen(pcPattern);
  if ((uPatLen > 1u) && ('*' == pcPattern[uPatLen - 1u]))
    return (0 == strncmp(pcPattern, pcActual, uPatLen - 1u)) ? DM_TRUE : DM_FALSE;
  return DM_FALSE;
}

static int vault_grant__db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_vault_grant_db_job_st *pstJ = (bf_vault_grant_db_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstJ))
    return DM_INVALID;
  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
    return iRc;
  if (DM_TRUE == pstJ->bRevokeOnly)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE sec_vault_grant SET revoked_ms=?1 "
                     "WHERE grant_id=?2 AND revoked_ms=0;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->stGrant.i64RevokedMs);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->stGrant.acGrantID, -1);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "INSERT INTO sec_vault_grant("
                     "grant_id, ref_id, bot_id, caller_device_id, target_device_id, usage_kind, "
                     "scope_pattern, mode, expires_ms, created_ms, revoked_ms) "
                     "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11) "
                     "ON CONFLICT(grant_id) DO UPDATE SET "
                     "scope_pattern=excluded.scope_pattern, mode=excluded.mode, "
                     "expires_ms=excluded.expires_ms, revoked_ms=excluded.revoked_ms;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->stGrant.acGrantID, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->stGrant.acRefID, -1);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->stGrant.i64BotID);
      (void)dm_db_bind_text(pstStmt, 4, pstJ->stGrant.acCallerDeviceID, -1);
      (void)dm_db_bind_text(pstStmt, 5, pstJ->stGrant.acTargetDeviceID, -1);
      (void)dm_db_bind_text(pstStmt, 6, pstJ->stGrant.acUsageKind, -1);
      (void)dm_db_bind_text(pstStmt, 7, pstJ->stGrant.acScopePattern, -1);
      (void)dm_db_bind_text(pstStmt, 8, pstJ->stGrant.acMode, -1);
      (void)dm_db_bind_int64(pstStmt, 9, pstJ->stGrant.i64ExpiresMs);
      (void)dm_db_bind_int64(pstStmt, 10, pstJ->stGrant.i64CreatedMs);
      (void)dm_db_bind_int64(pstStmt, 11, pstJ->stGrant.i64RevokedMs);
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

static void vault_grant__db_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_vault_grant_db_job_st *pstJ = (bf_vault_grant_db_job_st *)pvUser;

  if ((DM_OK != iRc) && (NULL != pstJ))
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "VAULT_GRANT_DB_FAIL", .i32Rc = iRc}), "grant=%s",
                pstJ->stGrant.acGrantID);
  }
  dm_free_tag(pstJ);
}

static void vault_grant__submit_db(dm_in const bf_sec_vault_grant_st *pstGrant,
                                   dm_in bool_t bRevokeOnly)
{
  bf_vault_grant_db_job_st *pstJ =
      (bf_vault_grant_db_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);

  if (NULL == pstJ)
    return;
  pstJ->bRevokeOnly = bRevokeOnly;
  pstJ->stGrant = *pstGrant;
  if (DM_OK != dm_db_submit(vault_grant__db_job, vault_grant__db_done, pstJ))
    dm_free_tag(pstJ);
}

int sec__vault_grant_init(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Idx = 0u;
  int64 i64Now = 0;
  int64 i64MinCreated = 0;

  memset(&g_stVaultGrantMgr, 0, sizeof(g_stVaultGrantMgr));
  if (DM_OK != dm_mutex_init(&g_stVaultGrantMgr.stLock))
    return DM_IO;
  g_stVaultGrantMgr.bLockReady = DM_TRUE;
  if (NULL == pstDb)
    return DM_OK;
  i64Now = bf_now_utc_ms();
  i64MinCreated = (i64Now > BF_VAULT_LEASE_TTL_MS) ? (i64Now - BF_VAULT_LEASE_TTL_MS) : 0;
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT grant_id, ref_id, bot_id, caller_device_id, target_device_id, "
                          "usage_kind, scope_pattern, mode, expires_ms, created_ms, revoked_ms "
                          "FROM sec_vault_grant "
                          "WHERE revoked_ms = 0 AND created_ms > ?2 "
                          "AND (expires_ms = 0 OR expires_ms > ?1) "
                          "ORDER BY created_ms DESC LIMIT 256;",
                          &pstStmt))
  {
    return DM_OK;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64Now);
  (void)dm_db_bind_int64(pstStmt, 2, i64MinCreated);
  dm_mutex_lock(&g_stVaultGrantMgr.stLock);
  while ((u32Idx < BF_VAULT_GRANT_MAX) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    int64 i64RawExp = dm_db_col_int64(pstStmt, 8);
    int64 i64Created = dm_db_col_int64(pstStmt, 9);
    int64 i64EffExp = vault_grant__effective_expires(i64Created, i64RawExp);
    const char *pcRawMode = dm_db_col_text(pstStmt, 7);
    bf_vault_grant_slot_st *pstS = NULL;

    if ((i64EffExp <= 0) || (i64Now >= i64EffExp))
      continue;
    pstS = &g_stVaultGrantMgr.astSlots[u32Idx++];
    pstS->bUsed = DM_TRUE;
    bf_str_copy(pstS->stGrant.acGrantID, sizeof(pstS->stGrant.acGrantID),
                dm_db_col_text(pstStmt, 0));
    bf_str_copy(pstS->stGrant.acRefID, sizeof(pstS->stGrant.acRefID), dm_db_col_text(pstStmt, 1));
    pstS->stGrant.i64BotID = dm_db_col_int64(pstStmt, 2);
    bf_str_copy(pstS->stGrant.acCallerDeviceID, sizeof(pstS->stGrant.acCallerDeviceID),
                dm_db_col_text(pstStmt, 3));
    bf_str_copy(pstS->stGrant.acTargetDeviceID, sizeof(pstS->stGrant.acTargetDeviceID),
                dm_db_col_text(pstStmt, 4));
    bf_str_copy(pstS->stGrant.acUsageKind, sizeof(pstS->stGrant.acUsageKind),
                dm_db_col_text(pstStmt, 5));
    bf_str_copy(pstS->stGrant.acScopePattern, sizeof(pstS->stGrant.acScopePattern),
                dm_db_col_text(pstStmt, 6));
    bf_str_copy(pstS->stGrant.acMode, sizeof(pstS->stGrant.acMode),
                ((NULL != pcRawMode) && (0 == strcmp(pcRawMode, "once"))) ? "once" : "lease");
    pstS->stGrant.i64ExpiresMs = i64EffExp;
    pstS->stGrant.i64CreatedMs = i64Created;
    pstS->stGrant.i64RevokedMs = dm_db_col_int64(pstStmt, 10);
  }
  dm_mutex_unlock(&g_stVaultGrantMgr.stLock);
  dm_db_finalize(pstStmt);
  return DM_OK;
}

void sec__vault_grant_fini(void)
{
  if (DM_TRUE == g_stVaultGrantMgr.bLockReady)
  {
    dm_mutex_lock(&g_stVaultGrantMgr.stLock);
    memset(g_stVaultGrantMgr.astSlots, 0, sizeof(g_stVaultGrantMgr.astSlots));
    dm_mutex_unlock(&g_stVaultGrantMgr.stLock);
    dm_mutex_destroy(&g_stVaultGrantMgr.stLock);
  }
  memset(&g_stVaultGrantMgr, 0, sizeof(g_stVaultGrantMgr));
}

int gate_vault_grant_set(dm_in const bf_sec_vault_grant_req_st *pstReq, dm_out char *pcGrantIDOut,
                         dm_in size_t uCap)
{
  uint8 au8Rand[8];
  char acHex[17];
  bf_sec_vault_grant_st stNew;
  uint32 u32I = 0u;
  int32 i32Slot = -1;
  const char *pcMode = NULL;
  const char *pcUsage = NULL;
  int64 i64Now = 0;

  if (DM_FALSE == g_stVaultGrantMgr.bLockReady)
    return DM_LINK_ERR_STATE;
  if ((NULL == pstReq) || (NULL == pstReq->pcRefID) || ('\0' == pstReq->pcRefID[0]) ||
      (pstReq->i64BotID <= 0))
  {
    return DM_INVALID;
  }
  pcUsage = ((NULL != pstReq->pcUsageKind) && ('\0' != pstReq->pcUsageKind[0]))
                ? pstReq->pcUsageKind
                : "*";
  if (DM_FALSE == vault_grant__valid_usage(pcUsage))
    return DM_INVALID;
  pcMode = ((NULL != pstReq->pcMode) && ('\0' != pstReq->pcMode[0])) ? pstReq->pcMode : "lease";
  if (DM_FALSE == vault_grant__valid_mode(pcMode))
    return DM_INVALID;
  if (0 == strcmp(pcUsage, "browser_autofill"))
  {
    bf_sec_vault_meta_st stMeta;
    const char *pcPat = (NULL != pstReq->pcScopePattern) ? pstReq->pcScopePattern : "";
    if (DM_FALSE == vault_grant__is_concrete_origin_scope(pcPat))
      return DM_INVALID;
    memset(&stMeta, 0, sizeof(stMeta));
    if ((DM_OK == gate_vault_fetch_meta(pstReq->pcRefID, &stMeta)) &&
        (NULL != strstr(pcPat, "://")) && (NULL == strchr(pcPat, '*')) &&
        (DM_FALSE == gate_vault_scope_matches_origin(stMeta.acScope, pcPat)))
      return DM_PERM;
  }

  i64Now = bf_now_utc_ms();
  memset(&stNew, 0, sizeof(stNew));
  memset(au8Rand, 0, sizeof(au8Rand));
  (void)dm_crypto_random(au8Rand, sizeof(au8Rand));
  sec__bytes_to_hex(au8Rand, sizeof(au8Rand), acHex);
  (void)snprintf(stNew.acGrantID, sizeof(stNew.acGrantID), "vg_%s", acHex);
  bf_str_copy(stNew.acRefID, sizeof(stNew.acRefID), pstReq->pcRefID);
  stNew.i64BotID = pstReq->i64BotID;
  bf_str_copy(stNew.acCallerDeviceID, sizeof(stNew.acCallerDeviceID),
              ((NULL != pstReq->pcCallerDeviceID) && ('\0' != pstReq->pcCallerDeviceID[0]))
                  ? pstReq->pcCallerDeviceID
                  : "*");
  bf_str_copy(stNew.acTargetDeviceID, sizeof(stNew.acTargetDeviceID),
              ((NULL != pstReq->pcTargetDeviceID) && ('\0' != pstReq->pcTargetDeviceID[0]))
                  ? pstReq->pcTargetDeviceID
                  : sec__local_device_id());
  bf_str_copy(stNew.acUsageKind, sizeof(stNew.acUsageKind), pcUsage);
  bf_str_copy(stNew.acScopePattern, sizeof(stNew.acScopePattern),
              (NULL != pstReq->pcScopePattern) ? pstReq->pcScopePattern : "");
  /* S1226-200321: 所有授权（含 lease 与待消费 once）均受原始批准起 30 分钟硬上限约束 */
  if (0 == strcmp(pcMode, "once"))
    bf_str_copy(stNew.acMode, sizeof(stNew.acMode), "once");
  else
    bf_str_copy(stNew.acMode, sizeof(stNew.acMode), "lease");
  stNew.i64CreatedMs = i64Now;
  stNew.i64ExpiresMs = vault_grant__effective_expires(i64Now, pstReq->i64ExpiresMs);

  dm_mutex_lock(&g_stVaultGrantMgr.stLock);
  for (u32I = 0u; u32I < BF_VAULT_GRANT_MAX; u32I++)
  {
    const bf_sec_vault_grant_st *pstCur = &g_stVaultGrantMgr.astSlots[u32I].stGrant;
    int64 i64CurEff = 0;
    if (DM_FALSE == g_stVaultGrantMgr.astSlots[u32I].bUsed)
    {
      i32Slot = (int32)u32I;
      break;
    }
    i64CurEff = vault_grant__effective_expires(pstCur->i64CreatedMs, pstCur->i64ExpiresMs);
    if ((i32Slot < 0) && ((pstCur->i64RevokedMs > 0) || (i64CurEff <= 0) || (i64Now >= i64CurEff)))
      i32Slot = (int32)u32I;
  }
  if (i32Slot < 0)
  {
    dm_mutex_unlock(&g_stVaultGrantMgr.stLock);
    return DM_BUSY;
  }
  g_stVaultGrantMgr.astSlots[i32Slot].bUsed = DM_TRUE;
  g_stVaultGrantMgr.astSlots[i32Slot].stGrant = stNew;
  dm_mutex_unlock(&g_stVaultGrantMgr.stLock);

  vault_grant__submit_db(&stNew, DM_FALSE);
  if ((NULL != pcGrantIDOut) && (uCap > 0u))
    bf_str_copy(pcGrantIDOut, uCap, stNew.acGrantID);
  return DM_OK;
}

int gate_vault_grant_list(dm_in const char *pcRefIDOpt, dm_in int64 i64BotIDOpt,
                          dm_in bool_t bIncludeRevoked, dm_out bf_sec_vault_grant_st *pastOut,
                          dm_in uint32 u32Cap, dm_out uint32 *pu32CountOut)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;

  if (NULL != pu32CountOut)
    *pu32CountOut = 0u;
  if ((NULL == pastOut) || (0u == u32Cap) || (NULL == pu32CountOut))
    return DM_INVALID;
  if (DM_FALSE == g_stVaultGrantMgr.bLockReady)
    return DM_OK;

  dm_mutex_lock(&g_stVaultGrantMgr.stLock);
  for (u32I = 0u; (u32I < BF_VAULT_GRANT_MAX) && (u32Cnt < u32Cap); u32I++)
  {
    const bf_vault_grant_slot_st *pstS = &g_stVaultGrantMgr.astSlots[u32I];
    if ((DM_FALSE == pstS->bUsed) ||
        ((DM_FALSE == bIncludeRevoked) && (pstS->stGrant.i64RevokedMs > 0)))
      continue;
    if ((NULL != pcRefIDOpt) && ('\0' != pcRefIDOpt[0]) &&
        (0 != strcmp(pstS->stGrant.acRefID, pcRefIDOpt)))
      continue;
    if ((i64BotIDOpt > 0) && (pstS->stGrant.i64BotID != i64BotIDOpt))
      continue;
    pastOut[u32Cnt] = pstS->stGrant;
    pastOut[u32Cnt].i64ExpiresMs =
        vault_grant__effective_expires(pstS->stGrant.i64CreatedMs, pstS->stGrant.i64ExpiresMs);
    u32Cnt++;
  }
  dm_mutex_unlock(&g_stVaultGrantMgr.stLock);
  *pu32CountOut = u32Cnt;
  return DM_OK;
}

int gate_vault_grant_revoke(dm_in const char *pcGrantID)
{
  uint32 u32I = 0u;
  bool_t bFound = DM_FALSE;
  bf_sec_vault_grant_st stSnap;

  if (DM_FALSE == g_stVaultGrantMgr.bLockReady)
    return DM_LINK_ERR_STATE;
  if ((NULL == pcGrantID) || ('\0' == pcGrantID[0]))
    return DM_INVALID;
  memset(&stSnap, 0, sizeof(stSnap));
  dm_mutex_lock(&g_stVaultGrantMgr.stLock);
  for (u32I = 0u; u32I < BF_VAULT_GRANT_MAX; u32I++)
  {
    bf_vault_grant_slot_st *pstS = &g_stVaultGrantMgr.astSlots[u32I];
    if ((DM_TRUE == pstS->bUsed) && (0 == strcmp(pstS->stGrant.acGrantID, pcGrantID)))
    {
      if (0 == pstS->stGrant.i64RevokedMs)
        pstS->stGrant.i64RevokedMs = bf_now_utc_ms();
      stSnap = pstS->stGrant;
      bFound = DM_TRUE;
      break;
    }
  }
  dm_mutex_unlock(&g_stVaultGrantMgr.stLock);
  if (DM_TRUE == bFound)
  {
    vault_grant__submit_db(&stSnap, DM_TRUE);
    return DM_OK;
  }
  return DM_NOT_FOUND;
}

bool_t gate_vault_grant_check_consume(dm_in const char *pcRefID, dm_in int64 i64BotID,
                                      dm_in const char *pcCallerDev, dm_in const char *pcTargetDev,
                                      dm_in const char *pcUsageKind, dm_in const char *pcScope,
                                      dm_in int64 i64NowMs, dm_out char *pcGrantIDOut,
                                      dm_in size_t uGrantCap)
{
  uint32 u32I = 0u;
  int64 i64Now = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();
  const char *pcEffCaller =
      ((NULL != pcCallerDev) && ('\0' != pcCallerDev[0])) ? pcCallerDev : sec__local_device_id();
  const char *pcEffTarget =
      ((NULL != pcTargetDev) && ('\0' != pcTargetDev[0])) ? pcTargetDev : sec__local_device_id();
  bool_t bMatched = DM_FALSE;
  bool_t bConsumedOnce = DM_FALSE;
  bool_t bIsBrowser = DM_FALSE;
  bf_sec_vault_grant_st stSnap;

  if ((NULL != pcGrantIDOut) && (uGrantCap > 0u))
    pcGrantIDOut[0] = '\0';
  if ((DM_FALSE == g_stVaultGrantMgr.bLockReady) || (NULL == pcRefID) || ('\0' == pcRefID[0]) ||
      (i64BotID <= 0) || (DM_FALSE == vault_grant__valid_usage(pcUsageKind)))
    return DM_FALSE;
  bIsBrowser = (0 == strcmp(pcUsageKind, "browser_autofill")) ? DM_TRUE : DM_FALSE;
  if (DM_TRUE == bIsBrowser)
  {
    bf_sec_vault_meta_st stMeta;
    memset(&stMeta, 0, sizeof(stMeta));
    if ((DM_OK != gate_vault_fetch_meta(pcRefID, &stMeta)) ||
        (DM_FALSE == gate_vault_scope_matches_origin(stMeta.acScope, pcScope)))
      return DM_FALSE;
  }

  memset(&stSnap, 0, sizeof(stSnap));
  dm_mutex_lock(&g_stVaultGrantMgr.stLock);
  for (u32I = 0u; u32I < BF_VAULT_GRANT_MAX; u32I++)
  {
    bf_vault_grant_slot_st *pstS = &g_stVaultGrantMgr.astSlots[u32I];
    const bf_sec_vault_grant_st *pstG = &pstS->stGrant;
    int64 i64EffExp = 0;
    bool_t bScopeOk = DM_FALSE;
    if ((DM_FALSE == pstS->bUsed) || (pstG->i64RevokedMs > 0))
      continue;
    i64EffExp = vault_grant__effective_expires(pstG->i64CreatedMs, pstG->i64ExpiresMs);
    if ((i64EffExp <= 0) || (i64Now >= i64EffExp))
      continue;
    if ((pstG->i64BotID != i64BotID) || (0 != strcmp(pstG->acRefID, pcRefID)) ||
        (DM_FALSE == vault_grant__usage_match(pstG->acUsageKind, pcUsageKind)))
      continue;
    bScopeOk = (DM_TRUE == bIsBrowser)
                   ? gate_vault_scope_matches_origin(pstG->acScopePattern, pcScope)
                   : vault_grant__scope_match(pstG->acScopePattern, pcScope);
    if ((DM_FALSE == vault_grant__dev_match(pstG->acCallerDeviceID, pcEffCaller)) ||
        (DM_FALSE == vault_grant__dev_match(pstG->acTargetDeviceID, pcEffTarget)) ||
        (DM_FALSE == bScopeOk))
      continue;
    bMatched = DM_TRUE;
    if (0 == strcmp(pstG->acMode, "once"))
    {
      pstS->stGrant.i64RevokedMs = i64Now;
      bConsumedOnce = DM_TRUE;
    }
    stSnap = pstS->stGrant;
    break;
  }
  dm_mutex_unlock(&g_stVaultGrantMgr.stLock);

  if (DM_TRUE == bConsumedOnce)
    vault_grant__submit_db(&stSnap, DM_TRUE);
  if ((DM_TRUE == bMatched) && (NULL != pcGrantIDOut) && (uGrantCap > 0u))
    bf_str_copy(pcGrantIDOut, uGrantCap, stSnap.acGrantID);
  return bMatched;
}

bool_t gate_vault_grant_peek_lease(dm_in const char *pcRefID, dm_in int64 i64BotID,
                                   dm_in const char *pcCallerDev, dm_in const char *pcTargetDev,
                                   dm_in const char *pcUsageKind, dm_in const char *pcScope,
                                   dm_in int64 i64NowMs, dm_out bf_sec_vault_grant_st *pstOut)
{
  uint32 u32I = 0u;
  int64 i64Now = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();
  const char *pcEffCaller =
      ((NULL != pcCallerDev) && ('\0' != pcCallerDev[0])) ? pcCallerDev : sec__local_device_id();
  const char *pcEffTarget =
      ((NULL != pcTargetDev) && ('\0' != pcTargetDev[0])) ? pcTargetDev : sec__local_device_id();
  const char *pcUsage = ((NULL != pcUsageKind) && ('\0' != pcUsageKind[0])) ? pcUsageKind : "*";
  bool_t bFound = DM_FALSE;
  bool_t bIsBrowser = DM_FALSE;

  if (NULL != pstOut)
    memset(pstOut, 0, sizeof(*pstOut));
  if ((DM_FALSE == g_stVaultGrantMgr.bLockReady) || (NULL == pcRefID) || ('\0' == pcRefID[0]) ||
      (i64BotID <= 0) || (DM_FALSE == vault_grant__valid_usage(pcUsage)))
    return DM_FALSE;
  bIsBrowser = (0 == strcmp(pcUsage, "browser_autofill")) ? DM_TRUE : DM_FALSE;
  if (DM_TRUE == bIsBrowser)
  {
    bf_sec_vault_meta_st stMeta;
    memset(&stMeta, 0, sizeof(stMeta));
    if ((DM_OK != gate_vault_fetch_meta(pcRefID, &stMeta)) ||
        (DM_FALSE == gate_vault_scope_matches_origin(stMeta.acScope, pcScope)))
      return DM_FALSE;
  }

  dm_mutex_lock(&g_stVaultGrantMgr.stLock);
  for (u32I = 0u; u32I < BF_VAULT_GRANT_MAX; u32I++)
  {
    const bf_vault_grant_slot_st *pstS = &g_stVaultGrantMgr.astSlots[u32I];
    const bf_sec_vault_grant_st *pstG = &pstS->stGrant;
    int64 i64EffExp = 0;
    bool_t bScopeOk = DM_FALSE;
    if ((DM_FALSE == pstS->bUsed) || (pstG->i64RevokedMs > 0) ||
        (0 == strcmp(pstG->acMode, "once")))
      continue;
    i64EffExp = vault_grant__effective_expires(pstG->i64CreatedMs, pstG->i64ExpiresMs);
    if ((i64EffExp <= 0) || (i64Now >= i64EffExp))
      continue;
    if ((pstG->i64BotID != i64BotID) || (0 != strcmp(pstG->acRefID, pcRefID)) ||
        (DM_FALSE == vault_grant__usage_match(pstG->acUsageKind, pcUsage)))
      continue;
    bScopeOk = (DM_TRUE == bIsBrowser)
                   ? gate_vault_scope_matches_origin(pstG->acScopePattern, pcScope)
                   : vault_grant__scope_match(pstG->acScopePattern, pcScope);
    if ((DM_FALSE == vault_grant__dev_match(pstG->acCallerDeviceID, pcEffCaller)) ||
        (DM_FALSE == vault_grant__dev_match(pstG->acTargetDeviceID, pcEffTarget)) ||
        (DM_FALSE == bScopeOk))
      continue;
    if (NULL != pstOut)
    {
      *pstOut = *pstG;
      pstOut->i64ExpiresMs = i64EffExp;
    }
    bFound = DM_TRUE;
    break;
  }
  dm_mutex_unlock(&g_stVaultGrantMgr.stLock);
  return bFound;
}

bf_sec_vault_route_et gate_vault_grant_decide_route(
    dm_in const char *pcRefID, dm_in int64 i64BotID, dm_in const char *pcCallerDev,
    dm_in const char *pcTargetDev, dm_in const char *pcUsageKind, dm_in const char *pcScope,
    dm_in int64 i64NowMs, dm_out char *pcOwnerDevOut, dm_in size_t uOwnerCap)
{
  bf_sec_vault_meta_st stMeta;
  const char *pcCaller =
      ((NULL != pcCallerDev) && ('\0' != pcCallerDev[0])) ? pcCallerDev : sec__local_device_id();
  const char *pcTarget =
      ((NULL != pcTargetDev) && ('\0' != pcTargetDev[0])) ? pcTargetDev : pcCaller;
  const char *pcOwner = NULL;

  if ((NULL != pcOwnerDevOut) && (uOwnerCap > 0u))
    pcOwnerDevOut[0] = '\0';
  memset(&stMeta, 0, sizeof(stMeta));
  if (DM_OK != gate_vault_fetch_meta(pcRefID, &stMeta))
    return BF_VAULT_ROUTE_DENIED;
  pcOwner = ('\0' != stMeta.acOwnerDeviceID[0]) ? stMeta.acOwnerDeviceID : sec__local_device_id();
  if ((NULL != pcOwnerDevOut) && (uOwnerCap > 0u))
    bf_str_copy(pcOwnerDevOut, uOwnerCap, pcOwner);
  if (DM_FALSE == gate_vault_grant_check_consume(pcRefID, i64BotID, pcCaller, pcTarget, pcUsageKind,
                                                 pcScope, i64NowMs, NULL, 0u))
    return BF_VAULT_ROUTE_DENIED;
  if ((0 == strcmp(pcOwner, pcCaller)) && (0 == strcmp(pcOwner, pcTarget)))
    return BF_VAULT_ROUTE_LOCAL;
  if (0 == strcmp(pcTarget, pcOwner))
    return BF_VAULT_ROUTE_PEER_EXEC;
  return BF_VAULT_ROUTE_SENSITIVE_TICKET;
}

typedef struct bf_vault_grant_revoke_all_job
{
  int64 i64NowMs;
} bf_vault_grant_revoke_all_job_st;

static int vault_grant__revoke_all_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_vault_grant_revoke_all_job_st *pstJ = (bf_vault_grant_revoke_all_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstJ))
    return DM_INVALID;
  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
    return iRc;
  iRc = dm_db_prep(pstDb, "UPDATE sec_vault_grant SET revoked_ms=?1 WHERE revoked_ms=0;", &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64NowMs);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  if (DM_OK == iRc)
    iRc = dm_db_commit(pstDb);
  else
    dm_db_rollback(pstDb);
  return iRc;
}

static void vault_grant__revoke_all_db_done(dm_in int iRc, dm_io void *pvUser)
{
  (void)iRc;
  dm_free_tag(pvUser);
}

uint32 gate_vault_grant_revoke_all(dm_in const char *pcReason)
{
  uint32 u32I = 0u;
  uint32 u32Revoked = 0u;
  int64 i64Now = bf_now_utc_ms();
  bf_vault_grant_revoke_all_job_st *pstJ = NULL;

  (void)pcReason;
  if (DM_FALSE == g_stVaultGrantMgr.bLockReady)
    return 0u;

  dm_mutex_lock(&g_stVaultGrantMgr.stLock);
  for (u32I = 0u; u32I < BF_VAULT_GRANT_MAX; u32I++)
  {
    bf_vault_grant_slot_st *pstS = &g_stVaultGrantMgr.astSlots[u32I];
    if ((DM_TRUE == pstS->bUsed) && (0 == pstS->stGrant.i64RevokedMs))
    {
      pstS->stGrant.i64RevokedMs = i64Now;
      u32Revoked++;
    }
  }
  dm_crypto_zero(g_stVaultGrantMgr.astSlots, sizeof(g_stVaultGrantMgr.astSlots));
  dm_mutex_unlock(&g_stVaultGrantMgr.stLock);

  pstJ = (bf_vault_grant_revoke_all_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL != pstJ)
  {
    pstJ->i64NowMs = i64Now;
    if (DM_OK !=
        dm_db_submit(vault_grant__revoke_all_db_job, vault_grant__revoke_all_db_done, pstJ))
      dm_free_tag(pstJ);
  }
  return u32Revoked;
}
