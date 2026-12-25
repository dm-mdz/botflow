/**
 ******************************************************************************
 * @file    bf_svc_usage_sync.c
 * @brief   M6 账号资产（acct_asset）、用量账本（acct_usage）与预算策略（acct_budget）
 *          M3 跨设备同步 DB 回调实现（零 svc/sync 头依赖，由 biz/cluster 桥接注册，严守
 * BF-ARCH-01/02）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.usage.sync"

#include "bf_svc_usage_priv.h"

#include <dm/json.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_USAGE_MS_PER_DAY 86400000LL

/* 纯整数 UTC 周期起始毫秒（daily=当日 00:00 UTC，monthly=当月 1 日 00:00 UTC，0 OS 依赖） */
int64 usage__period_start_ms(dm_in const char *pcPeriod, dm_in int64 i64NowMs)
{
  int64 i64Days = 0;
  int64 i64Z = 0;
  int64 i64Era = 0;
  int64 i64Doe = 0;
  int64 i64Yoe = 0;
  int64 i64Doy = 0;
  int64 i64Mp = 0;
  int64 i64Day = 1;

  if (i64NowMs <= 0)
  {
    return 0;
  }
  i64Days = i64NowMs / BF_USAGE_MS_PER_DAY;
  if ((NULL != pcPeriod) && (0 == strcmp(pcPeriod, "daily")))
  {
    return i64Days * BF_USAGE_MS_PER_DAY;
  }

  /* Howard Hinnant civil-from-days 算法求当月第几天（1..31） */
  i64Z = i64Days + 719468LL;
  i64Era = ((i64Z >= 0) ? i64Z : (i64Z - 146096LL)) / 146097LL;
  i64Doe = i64Z - (i64Era * 146097LL);
  i64Yoe = (i64Doe - (i64Doe / 1460LL) + (i64Doe / 36524LL) - (i64Doe / 146096LL)) / 365LL;
  i64Doy = i64Doe - ((365LL * i64Yoe) + (i64Yoe / 4LL) - (i64Yoe / 100LL));
  i64Mp = ((5LL * i64Doy) + 2LL) / 153LL;
  i64Day = i64Doy - (((153LL * i64Mp) + 2LL) / 5LL) + 1LL;
  return (i64Days - (i64Day - 1LL)) * BF_USAGE_MS_PER_DAY;
}

int usage__query_period_spend_db(dm_in dm_db_st *pstDb, dm_in const char *pcScopeType,
                                 dm_in int64 i64ScopeID, dm_in const char *pcPeriod,
                                 dm_in int64 i64NowMs, dm_out double *pdUsdOut,
                                 dm_out int64 *pi64TokOut)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64SinceMs = usage__period_start_ms(pcPeriod, i64NowMs);
  int iRc = DM_OK;

  *pdUsdOut = 0.0;
  *pi64TokOut = 0;

  if (0 == strcmp(pcScopeType, "global"))
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT COALESCE(SUM(cost_usd), 0.0), "
                     "COALESCE(SUM(input_tokens + output_tokens + cache_creation_tokens), 0) "
                     "FROM acct_usage WHERE created_ms >= ?1;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64SinceMs);
    }
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT COALESCE(SUM(cost_usd), 0.0), "
                     "COALESCE(SUM(input_tokens + output_tokens + cache_creation_tokens), 0) "
                     "FROM acct_usage WHERE proj_id=?1 AND created_ms >= ?2;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64ScopeID);
      (void)dm_db_bind_int64(pstStmt, 2, i64SinceMs);
    }
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    *pdUsdOut = usage__clamp_usd(dm_db_col_double(pstStmt, 0));
    *pi64TokOut = usage__clamp_nonneg(dm_db_col_int64(pstStmt, 1));
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static bool_t usage_sync__split_uid(dm_in const char *pcUid, dm_out char *pcKind,
                                    dm_in size_t uKindCap, dm_out char *pcName,
                                    dm_in size_t uNameCap)
{
  const char *pcColon = (NULL != pcUid) ? strchr(pcUid, ':') : NULL;
  size_t uKL = 0u;
  if ((NULL == pcColon) || (pcColon == pcUid) || ('\0' == pcColon[1]))
  {
    return DM_FALSE;
  }
  uKL = (size_t)(pcColon - pcUid);
  if (uKL >= uKindCap)
  {
    return DM_FALSE;
  }
  memcpy(pcKind, pcUid, uKL);
  pcKind[uKL] = '\0';
  bf_str_copy(pcName, uNameCap, pcColon + 1);
  return DM_TRUE;
}

static int usage_sync__write_mut(dm_io dm_json_mut_doc_t *pstDoc, dm_out char **ppcOut)
{
  size_t uLen = 0u;
  char *pcRaw = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcRaw)
  {
    return DM_ALLOC;
  }
  *ppcOut = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == *ppcOut)
  {
    dm_json_free(pcRaw);
    return DM_ALLOC;
  }
  memcpy(*ppcOut, pcRaw, uLen);
  (*ppcOut)[uLen] = '\0';
  dm_json_free(pcRaw);
  return DM_OK;
}

int usage_sync_asset_serialize_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                  dm_out char **ppcJsonOut)
{
  char acKind[32];
  char acName[128];
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pcUid) || (NULL == ppcJsonOut) ||
      !usage_sync__split_uid(pcUid, acKind, sizeof(acKind), acName, sizeof(acName)))
  {
    return DM_NOT_FOUND;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT source, spec_json, updated_ms FROM acct_asset "
                   "WHERE kind=?1 AND name=?2;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, acKind, -1);
  (void)dm_db_bind_text(pstS, 2, acName, -1);
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    dm_db_finalize(pstS);
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "kind", acKind);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "name", acName);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "source", dm_db_col_text(pstS, 0));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "spec_json", dm_db_col_text(pstS, 1));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", dm_db_col_int64(pstS, 2));
  dm_db_finalize(pstS);
  return usage_sync__write_mut(pstDoc, ppcJsonOut);
}

int usage_sync_asset_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                              dm_in const char *pcJson)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  dm_stmt_st *pstS = NULL;
  const char *pcKind = NULL;
  const char *pcName = NULL;
  int iRc = DM_OK;

  (void)pcUid;
  if ((NULL == pstDb) || (NULL == pcJson))
  {
    return DM_INVALID;
  }
  pstDoc = dm_json_read(pcJson, strlen(pcJson), 131072u, &iErr);
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  pcKind = dm_json_str(pstR, "/kind", "");
  pcName = dm_json_str(pstR, "/name", "");
  if (('\0' == pcKind[0]) || ('\0' == pcName[0]) || (0 == strcmp(pcKind, "cli_override")))
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO acct_asset(kind, name, source, spec_json, updated_ms) "
                   "VALUES(?1,?2,?3,?4,?5) "
                   "ON CONFLICT(kind, name) DO UPDATE SET source=excluded.source, "
                   "spec_json=excluded.spec_json, updated_ms=excluded.updated_ms;",
                   &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcKind, -1);
    (void)dm_db_bind_text(pstS, 2, pcName, -1);
    (void)dm_db_bind_text(pstS, 3, dm_json_str(pstR, "/source", "custom"), -1);
    (void)dm_db_bind_text(pstS, 4, dm_json_str(pstR, "/spec_json", "{}"), -1);
    (void)dm_db_bind_int64(pstS, 5, dm_json_int(pstR, "/updated_ms", bf_now_utc_ms()));
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

int usage_sync_asset_delete_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid)
{
  char acKind[32];
  char acName[128];
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) ||
      !usage_sync__split_uid(pcUid, acKind, sizeof(acKind), acName, sizeof(acName)))
  {
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb, "DELETE FROM acct_asset WHERE kind=?1 AND name=?2;", &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, acKind, -1);
    (void)dm_db_bind_text(pstS, 2, acName, -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  return iRc;
}

static bool_t usage_sync__arr_append_str(dm_io char **ppcBuf, dm_io size_t *puLen,
                                         dm_io size_t *puCap, dm_in const char *pcStr,
                                         dm_in bool_t bComma)
{
  size_t uSL = (NULL != pcStr) ? strlen(pcStr) : 0u;
  size_t uNeed = (uSL * 6u) + 8u;
  size_t uI = 0u;
  if ((*puLen + uNeed) > *puCap)
  {
    size_t uNC = (*puCap == 0u) ? 256u : (*puCap * 2u);
    char *pcN = NULL;
    while (uNC < (*puLen + uNeed))
    {
      uNC *= 2u;
    }
    pcN = (NULL == *ppcBuf) ? (char *)dm_malloc_tag(uNC, DM_MEM_TAG_SCENARIO)
                            : (char *)dm_realloc_tag(*ppcBuf, uNC);
    if (NULL == pcN)
    {
      return DM_FALSE;
    }
    *ppcBuf = pcN;
    *puCap = uNC;
  }
  if (DM_TRUE == bComma)
  {
    (*ppcBuf)[(*puLen)++] = ',';
  }
  (*ppcBuf)[(*puLen)++] = '"';
  for (uI = 0u; uI < uSL; uI++)
  {
    unsigned char u8Ch = (unsigned char)pcStr[uI];
    if (('"' == u8Ch) || ('\\' == u8Ch))
    {
      (*ppcBuf)[(*puLen)++] = '\\';
      (*ppcBuf)[(*puLen)++] = (char)u8Ch;
    }
    else if (u8Ch < 0x20u)
    {
      int iN = snprintf(*ppcBuf + *puLen, 7u, "\\u%04x", (unsigned)u8Ch);
      if (iN > 0)
      {
        *puLen += (size_t)iN;
      }
    }
    else
    {
      (*ppcBuf)[(*puLen)++] = (char)u8Ch;
    }
  }
  (*ppcBuf)[(*puLen)++] = '"';
  (*ppcBuf)[*puLen] = '\0';
  return DM_TRUE;
}

static int usage_sync__digest_sql_db(dm_in dm_db_st *pstDb, dm_in const char *pcSql,
                                     dm_in uint32 u32UidCap, dm_out char acShaHex[65],
                                     dm_out uint32 *pu32LiveCount, dm_out char **ppcLiveUidsJson)
{
  dm_stmt_st *pstS = NULL;
  char *pcBuf = NULL;
  size_t uLen = 1u;
  size_t uCap = 256u;
  dm_sha256_ctx_t stSha;
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  uint32 u32Cnt = 0u;
  bool_t bCapExceeded = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pcSql) || (NULL == acShaHex) || (NULL == pu32LiveCount) ||
      (NULL == ppcLiveUidsJson))
  {
    return DM_INVALID;
  }
  *pu32LiveCount = 0u;
  *ppcLiveUidsJson = NULL;
  pcBuf = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pcBuf)
  {
    return DM_ALLOC;
  }
  pcBuf[0] = '[';
  pcBuf[1] = '\0';
  dm_sha256_init(&stSha);

  iRc = dm_db_prep(pstDb, pcSql, &pstS);
  if (DM_OK != iRc)
  {
    dm_free_tag(pcBuf);
    return iRc;
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    const char *pcU = dm_db_col_text(pstS, 0);
    if ((NULL == pcU) || ('\0' == pcU[0]))
    {
      continue;
    }
    (void)dm_sha256_update(&stSha, pcU, strlen(pcU));
    (void)dm_sha256_update(&stSha, "\n", 1u);
    if (DM_FALSE == bCapExceeded)
    {
      if ((u32UidCap > 0u) && (u32Cnt >= u32UidCap))
      {
        char *pcTiny = (char *)dm_malloc_tag(3u, DM_MEM_TAG_SCENARIO);
        if (NULL == pcTiny)
        {
          dm_db_finalize(pstS);
          dm_free_tag(pcBuf);
          return DM_ALLOC;
        }
        dm_free_tag(pcBuf);
        pcBuf = pcTiny;
        pcBuf[0] = '[';
        pcBuf[1] = '\0';
        uLen = 1u;
        uCap = 3u;
        bCapExceeded = DM_TRUE;
      }
      else if (!usage_sync__arr_append_str(&pcBuf, &uLen, &uCap, pcU,
                                           (u32Cnt > 0u) ? DM_TRUE : DM_FALSE))
      {
        dm_db_finalize(pstS);
        dm_free_tag(pcBuf);
        return DM_ALLOC;
      }
    }
    u32Cnt++;
  }
  dm_db_finalize(pstS);
  if (DM_OK != iRc)
  {
    dm_free_tag(pcBuf);
    return iRc;
  }
  if ((uLen + 2u) > uCap)
  {
    char *pcN = (char *)dm_realloc_tag(pcBuf, uLen + 2u);
    if (NULL == pcN)
    {
      dm_free_tag(pcBuf);
      return DM_ALLOC;
    }
    pcBuf = pcN;
  }
  pcBuf[uLen++] = ']';
  pcBuf[uLen] = '\0';
  dm_sha256_final(&stSha, au8Dig);
  (void)dm_sha256_to_hex(au8Dig, acShaHex, 65u);
  *pu32LiveCount = u32Cnt;
  *ppcLiveUidsJson = pcBuf;
  return DM_OK;
}

int usage_sync_asset_digest_db(dm_in dm_db_st *pstDb, dm_out char acShaHex[65],
                               dm_out uint32 *pu32LiveCount, dm_out char **ppcLiveUidsJson)
{
  return usage_sync__digest_sql_db(pstDb,
                                   "SELECT kind || ':' || name FROM acct_asset "
                                   "WHERE kind != 'cli_override' ORDER BY kind, name;",
                                   0u, acShaHex, pu32LiveCount, ppcLiveUidsJson);
}

/* ======================== BF-380: acct_usage / acct_budget 同步 ======================== */

static bool_t usage_sync__sb_append(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                    dm_in const char *pcData, dm_in size_t uDataLen)
{
  if ((*puLen + uDataLen + 1u) > *puCap)
  {
    size_t uNC = (*puCap == 0u) ? 512u : (*puCap * 2u);
    char *pcN = NULL;
    while (uNC < (*puLen + uDataLen + 1u))
    {
      uNC *= 2u;
    }
    pcN = (NULL == *ppcBuf) ? (char *)dm_malloc_tag(uNC, DM_MEM_TAG_SCENARIO)
                            : (char *)dm_realloc_tag(*ppcBuf, uNC);
    if (NULL == pcN)
    {
      return DM_FALSE;
    }
    *ppcBuf = pcN;
    *puCap = uNC;
  }
  if (uDataLen > 0u)
  {
    memcpy(*ppcBuf + *puLen, pcData, uDataLen);
    *puLen += uDataLen;
  }
  (*ppcBuf)[*puLen] = '\0';
  return DM_TRUE;
}

static bool_t usage_sync__sb_kv_str(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                    dm_in bool_t bComma, dm_in const char *pcKey,
                                    dm_in const char *pcVal)
{
  if ((DM_TRUE == bComma) && !usage_sync__sb_append(ppcBuf, puLen, puCap, ",", 1u))
  {
    return DM_FALSE;
  }
  if (!usage_sync__arr_append_str(ppcBuf, puLen, puCap, pcKey, DM_FALSE) ||
      !usage_sync__sb_append(ppcBuf, puLen, puCap, ":", 1u) ||
      !usage_sync__arr_append_str(ppcBuf, puLen, puCap, (NULL != pcVal) ? pcVal : "", DM_FALSE))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t usage_sync__sb_kv_i64(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                    dm_in bool_t bComma, dm_in const char *pcKey,
                                    dm_in int64 i64Val)
{
  char acNum[48];
  int iN = snprintf(acNum, sizeof(acNum), "%lld", (long long)i64Val);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acNum)))
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == bComma) && !usage_sync__sb_append(ppcBuf, puLen, puCap, ",", 1u))
  {
    return DM_FALSE;
  }
  return (usage_sync__arr_append_str(ppcBuf, puLen, puCap, pcKey, DM_FALSE) &&
          usage_sync__sb_append(ppcBuf, puLen, puCap, ":", 1u) &&
          usage_sync__sb_append(ppcBuf, puLen, puCap, acNum, (size_t)iN))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t usage_sync__sb_kv_f64(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                    dm_in bool_t bComma, dm_in const char *pcKey, dm_in double dVal)
{
  char acNum[64];
  double dSafe = usage__clamp_usd(dVal);
  int iN = snprintf(acNum, sizeof(acNum), "%.8f", dSafe);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acNum)))
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == bComma) && !usage_sync__sb_append(ppcBuf, puLen, puCap, ",", 1u))
  {
    return DM_FALSE;
  }
  return (usage_sync__arr_append_str(ppcBuf, puLen, puCap, pcKey, DM_FALSE) &&
          usage_sync__sb_append(ppcBuf, puLen, puCap, ":", 1u) &&
          usage_sync__sb_append(ppcBuf, puLen, puCap, acNum, (size_t)iN))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t usage_sync__table_exists_db(dm_in dm_db_st *pstDb, dm_in const char *pcTable)
{
  dm_stmt_st *pstS = NULL;
  bool_t bExists = DM_FALSE;

  if ((NULL == pstDb) || (NULL == pcTable) || ('\0' == pcTable[0]))
  {
    return DM_FALSE;
  }
  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1;", &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcTable, -1);
    bExists = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
  }
  return bExists;
}

static bool_t usage_sync__uid_by_id_db(dm_in dm_db_st *pstDb, dm_in const char *pcSql,
                                       dm_in int64 i64ID, dm_out char *pcOut, dm_in size_t uCap)
{
  dm_stmt_st *pstS = NULL;
  bool_t bFound = DM_FALSE;

  if ((NULL == pstDb) || (NULL == pcSql) || (i64ID <= 0) || (NULL == pcOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcOut[0] = '\0';
  if (DM_OK == dm_db_prep(pstDb, pcSql, &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64ID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcU = dm_db_col_text(pstS, 0);
      if ((NULL != pcU) && ('\0' != pcU[0]))
      {
        bf_str_copy(pcOut, uCap, pcU);
        bFound = DM_TRUE;
      }
    }
    dm_db_finalize(pstS);
  }
  return bFound;
}

static int64 usage_sync__remap_fk_db(dm_in dm_db_st *pstDb, dm_in const char *pcTable,
                                     dm_in const char *pcSelSql, dm_in const char *pcUid,
                                     dm_in int64 i64RawID, dm_out bool_t *pbMappedOut)
{
  if (NULL != pbMappedOut)
  {
    *pbMappedOut = DM_TRUE;
  }
  if ((NULL != pcUid) && ('\0' != pcUid[0]))
  {
    dm_stmt_st *pstS = NULL;
    int64 i64Local = 0;
    if (DM_OK == dm_db_prep(pstDb, pcSelSql, &pstS))
    {
      (void)dm_db_bind_text(pstS, 1, pcUid, -1);
      if (DM_DB_ROW == dm_db_step(pstS))
      {
        i64Local = dm_db_col_int64(pstS, 0);
      }
      dm_db_finalize(pstS);
    }
    if ((i64Local <= 0) && (NULL != pbMappedOut))
    {
      *pbMappedOut = DM_FALSE;
    }
    return (i64Local > 0) ? i64Local : 0;
  }
  if (i64RawID <= 0)
  {
    return 0;
  }
  if (DM_TRUE == usage_sync__table_exists_db(pstDb, pcTable))
  {
    if (NULL != pbMappedOut)
    {
      *pbMappedOut = DM_FALSE;
    }
    return 0;
  }
  return i64RawID;
}

int usage_sync_usage_serialize_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                  dm_out char **ppcJsonOut)
{
  dm_stmt_st *pstS = NULL;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 512u;
  char acProjUid[96] = "";
  char acConvUid[96] = "";
  char acBotUid[96] = "";
  char acTaskUid[96] = "";
  bool_t bOk = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pcUid) || ('\0' == pcUid[0]) || (NULL == ppcJsonOut))
  {
    return DM_NOT_FOUND;
  }
  *ppcJsonOut = NULL;
  iRc = dm_db_prep(
      pstDb,
      "SELECT turn_id, turn_uid, proj_id, conv_id, bot_id, task_id, device_id, vendor, model, "
      "provider_id, input_tokens, output_tokens, cache_read_tokens, cache_creation_tokens, "
      "reasoning_tokens, cost_usd, ttft_ms, gen_ms, tps, data_source, created_ms "
      "FROM acct_usage WHERE turn_uid=?1;",
      &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  (void)usage_sync__uid_by_id_db(pstDb, "SELECT proj_uid FROM chat_proj WHERE id=?1;",
                                 dm_db_col_int64(pstS, 2), acProjUid, sizeof(acProjUid));
  (void)usage_sync__uid_by_id_db(pstDb, "SELECT conv_uid FROM chat_conv WHERE id=?1;",
                                 dm_db_col_int64(pstS, 3), acConvUid, sizeof(acConvUid));
  (void)usage_sync__uid_by_id_db(pstDb, "SELECT bot_uid FROM chat_bot WHERE id=?1;",
                                 dm_db_col_int64(pstS, 4), acBotUid, sizeof(acBotUid));
  (void)usage_sync__uid_by_id_db(pstDb, "SELECT task_uid FROM task_item WHERE id=?1;",
                                 dm_db_col_int64(pstS, 5), acTaskUid, sizeof(acTaskUid));
  pcBuf = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pcBuf)
  {
    dm_db_finalize(pstS);
    return DM_ALLOC;
  }
  pcBuf[0] = '\0';
  bOk =
      (usage_sync__sb_append(&pcBuf, &uLen, &uCap, "{", 1u) &&
       usage_sync__sb_kv_i64(&pcBuf, &uLen, &uCap, DM_FALSE, "turn_id", dm_db_col_int64(pstS, 0)) &&
       usage_sync__sb_kv_str(&pcBuf, &uLen, &uCap, DM_TRUE, "turn_uid", dm_db_col_text(pstS, 1)) &&
       usage_sync__sb_kv_i64(&pcBuf, &uLen, &uCap, DM_TRUE, "proj_id", dm_db_col_int64(pstS, 2)) &&
       usage_sync__sb_kv_str(&pcBuf, &uLen, &uCap, DM_TRUE, "proj_uid", acProjUid) &&
       usage_sync__sb_kv_i64(&pcBuf, &uLen, &uCap, DM_TRUE, "conv_id", dm_db_col_int64(pstS, 3)) &&
       usage_sync__sb_kv_str(&pcBuf, &uLen, &uCap, DM_TRUE, "conv_uid", acConvUid) &&
       usage_sync__sb_kv_i64(&pcBuf, &uLen, &uCap, DM_TRUE, "bot_id", dm_db_col_int64(pstS, 4)) &&
       usage_sync__sb_kv_str(&pcBuf, &uLen, &uCap, DM_TRUE, "bot_uid", acBotUid) &&
       usage_sync__sb_kv_i64(&pcBuf, &uLen, &uCap, DM_TRUE, "task_id", dm_db_col_int64(pstS, 5)) &&
       usage_sync__sb_kv_str(&pcBuf, &uLen, &uCap, DM_TRUE, "task_uid", acTaskUid) &&
       usage_sync__sb_kv_str(&pcBuf, &uLen, &uCap, DM_TRUE, "device_id", dm_db_col_text(pstS, 6)) &&
       usage_sync__sb_kv_str(&pcBuf, &uLen, &uCap, DM_TRUE, "vendor", dm_db_col_text(pstS, 7)) &&
       usage_sync__sb_kv_str(&pcBuf, &uLen, &uCap, DM_TRUE, "model", dm_db_col_text(pstS, 8)) &&
       usage_sync__sb_kv_i64(&pcBuf, &uLen, &uCap, DM_TRUE, "provider_id",
                             dm_db_col_int64(pstS, 9)) &&
       usage_sync__sb_kv_i64(&pcBuf, &uLen, &uCap, DM_TRUE, "input_tokens",
                             dm_db_col_int64(pstS, 10)) &&
       usage_sync__sb_kv_i64(&pcBuf, &uLen, &uCap, DM_TRUE, "output_tokens",
                             dm_db_col_int64(pstS, 11)) &&
       usage_sync__sb_kv_i64(&pcBuf, &uLen, &uCap, DM_TRUE, "cache_read_tokens",
                             dm_db_col_int64(pstS, 12)) &&
       usage_sync__sb_kv_i64(&pcBuf, &uLen, &uCap, DM_TRUE, "cache_creation_tokens",
                             dm_db_col_int64(pstS, 13)) &&
       usage_sync__sb_kv_i64(&pcBuf, &uLen, &uCap, DM_TRUE, "reasoning_tokens",
                             dm_db_col_int64(pstS, 14)) &&
       usage_sync__sb_kv_f64(&pcBuf, &uLen, &uCap, DM_TRUE, "cost_usd",
                             dm_db_col_double(pstS, 15)) &&
       usage_sync__sb_kv_i64(&pcBuf, &uLen, &uCap, DM_TRUE, "ttft_ms", dm_db_col_int64(pstS, 16)) &&
       usage_sync__sb_kv_i64(&pcBuf, &uLen, &uCap, DM_TRUE, "gen_ms", dm_db_col_int64(pstS, 17)) &&
       usage_sync__sb_kv_f64(&pcBuf, &uLen, &uCap, DM_TRUE, "tps", dm_db_col_double(pstS, 18)) &&
       usage_sync__sb_kv_str(&pcBuf, &uLen, &uCap, DM_TRUE, "data_source",
                             dm_db_col_text(pstS, 19)) &&
       usage_sync__sb_kv_i64(&pcBuf, &uLen, &uCap, DM_TRUE, "created_ms",
                             dm_db_col_int64(pstS, 20)) &&
       usage_sync__sb_append(&pcBuf, &uLen, &uCap, "}", 1u))
          ? DM_TRUE
          : DM_FALSE;
  dm_db_finalize(pstS);
  if (DM_FALSE == bOk)
  {
    dm_free_tag(pcBuf);
    return DM_ALLOC;
  }
  *ppcJsonOut = pcBuf;
  return DM_OK;
}

int usage_sync_usage_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                              dm_in const char *pcJson)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  const char *pcTurnUid = NULL;
  const char *pcDev = NULL;
  const char *pcDataSrc = NULL;
  int64 i64CreatedMs = 0;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pcJson))
  {
    return DM_INVALID;
  }
  pstDoc = dm_json_read(pcJson, strlen(pcJson), 65536u, &iErr);
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  pcTurnUid = dm_json_str(pstR, "/turn_uid", "");
  if (('\0' == pcTurnUid[0]) && (NULL != pcUid))
  {
    pcTurnUid = pcUid;
  }
  if ('\0' == pcTurnUid[0])
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  pcDev = dm_json_str(pstR, "/device_id", "local");
  pcDataSrc = dm_json_str(pstR, "/data_source", "acp");
  i64CreatedMs = dm_json_int(pstR, "/created_ms", 0);
  if (i64CreatedMs <= 0)
  {
    i64CreatedMs = bf_now_utc_ms();
  }
  /* 只追加幂等入库（ON CONFLICT(turn_uid) DO NOTHING）：严防重复累加与同步回声环 */
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO acct_usage("
      "turn_id, turn_uid, proj_id, conv_id, bot_id, task_id, device_id, vendor, model, "
      "provider_id, input_tokens, output_tokens, cache_read_tokens, cache_creation_tokens, "
      "reasoning_tokens, cost_usd, ttft_ms, gen_ms, tps, data_source, created_ms) "
      "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19,?20,?21) "
      "ON CONFLICT(turn_uid) DO NOTHING;",
      &pstS);
  if (DM_OK == iRc)
  {
    int64 i64ProjID =
        usage_sync__remap_fk_db(pstDb, "chat_proj", "SELECT id FROM chat_proj WHERE proj_uid=?1;",
                                dm_json_str(pstR, "/proj_uid", ""),
                                usage__clamp_nonneg(dm_json_int(pstR, "/proj_id", 0)), NULL);
    int64 i64ConvID =
        usage_sync__remap_fk_db(pstDb, "chat_conv", "SELECT id FROM chat_conv WHERE conv_uid=?1;",
                                dm_json_str(pstR, "/conv_uid", ""),
                                usage__clamp_nonneg(dm_json_int(pstR, "/conv_id", 0)), NULL);
    int64 i64BotID =
        usage_sync__remap_fk_db(pstDb, "chat_bot", "SELECT id FROM chat_bot WHERE bot_uid=?1;",
                                dm_json_str(pstR, "/bot_uid", ""),
                                usage__clamp_nonneg(dm_json_int(pstR, "/bot_id", 0)), NULL);
    int64 i64TaskID =
        usage_sync__remap_fk_db(pstDb, "task_item", "SELECT id FROM task_item WHERE task_uid=?1;",
                                dm_json_str(pstR, "/task_uid", ""),
                                usage__clamp_nonneg(dm_json_int(pstR, "/task_id", 0)), NULL);
    (void)dm_db_bind_int64(pstS, 1, usage__clamp_nonneg(dm_json_int(pstR, "/turn_id", 0)));
    (void)dm_db_bind_text(pstS, 2, pcTurnUid, -1);
    (void)dm_db_bind_int64(pstS, 3, i64ProjID);
    (void)dm_db_bind_int64(pstS, 4, i64ConvID);
    (void)dm_db_bind_int64(pstS, 5, i64BotID);
    (void)dm_db_bind_int64(pstS, 6, i64TaskID);
    (void)dm_db_bind_text(pstS, 7, ('\0' != pcDev[0]) ? pcDev : "local", -1);
    (void)dm_db_bind_text(pstS, 8, dm_json_str(pstR, "/vendor", ""), -1);
    (void)dm_db_bind_text(pstS, 9, dm_json_str(pstR, "/model", ""), -1);
    (void)dm_db_bind_int64(pstS, 10, usage__clamp_nonneg(dm_json_int(pstR, "/provider_id", 0)));
    (void)dm_db_bind_int64(pstS, 11, usage__clamp_nonneg(dm_json_int(pstR, "/input_tokens", 0)));
    (void)dm_db_bind_int64(pstS, 12, usage__clamp_nonneg(dm_json_int(pstR, "/output_tokens", 0)));
    (void)dm_db_bind_int64(pstS, 13,
                           usage__clamp_nonneg(dm_json_int(pstR, "/cache_read_tokens", 0)));
    (void)dm_db_bind_int64(pstS, 14,
                           usage__clamp_nonneg(dm_json_int(pstR, "/cache_creation_tokens", 0)));
    (void)dm_db_bind_int64(pstS, 15,
                           usage__clamp_nonneg(dm_json_int(pstR, "/reasoning_tokens", 0)));
    (void)dm_db_bind_double(pstS, 16, usage__clamp_usd(dm_json_double(pstR, "/cost_usd", 0.0)));
    (void)dm_db_bind_int64(pstS, 17, usage__clamp_nonneg(dm_json_int(pstR, "/ttft_ms", 0)));
    (void)dm_db_bind_int64(pstS, 18, usage__clamp_nonneg(dm_json_int(pstR, "/gen_ms", 0)));
    (void)dm_db_bind_double(pstS, 19, usage__clamp_usd(dm_json_double(pstR, "/tps", 0.0)));
    (void)dm_db_bind_text(pstS, 20, ('\0' != pcDataSrc[0]) ? pcDataSrc : "acp", -1);
    (void)dm_db_bind_int64(pstS, 21, i64CreatedMs);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

int usage_sync_usage_digest_db(dm_in dm_db_st *pstDb, dm_out char acShaHex[65],
                               dm_out uint32 *pu32LiveCount, dm_out char **ppcLiveUidsJson)
{
  /* BF-695: 全表计算 SHA-256 与 live_count；前 500 条写入 UID 列表，>500 条置 "[]" 守 M3<=512 */
  return usage_sync__digest_sql_db(pstDb, "SELECT turn_uid FROM acct_usage ORDER BY turn_uid ASC;",
                                   BF_USAGE_SYNC_DIGEST_UID_CAP, acShaHex, pu32LiveCount,
                                   ppcLiveUidsJson);
}

int usage_sync_usage_list_page_db(dm_in dm_db_st *pstDb,
                                  dm_in const bf_usage_sync_page_cursor_st *pstAfterOpt,
                                  dm_in uint32 u32Limit, dm_out char **ppcUidsJsonOut,
                                  dm_out uint32 *pu32CountOut,
                                  dm_out bf_usage_sync_page_cursor_st *pstNextOut,
                                  dm_out bool_t *pbHasMoreOut)
{
  dm_stmt_st *pstS = NULL;
  char *pcBuf = NULL;
  size_t uLen = 1u;
  size_t uCap = 256u;
  uint32 u32Lim = (0u == u32Limit) ? BF_USAGE_SYNC_PAGE_LIMIT : u32Limit;
  uint32 u32Cnt = 0u;
  int64 i64AfterMs = (NULL != pstAfterOpt) ? pstAfterOpt->i64AfterCreatedMs : 0;
  const char *pcAfterUid = (NULL != pstAfterOpt) ? pstAfterOpt->acAfterTurnUid : "";
  bool_t bHasMore = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == ppcUidsJsonOut) || (NULL == pu32CountOut) ||
      (NULL == pstNextOut) || (NULL == pbHasMoreOut))
  {
    return DM_INVALID;
  }
  if (u32Lim > BF_USAGE_SYNC_PAGE_LIMIT)
  {
    u32Lim = BF_USAGE_SYNC_PAGE_LIMIT;
  }
  *ppcUidsJsonOut = NULL;
  *pu32CountOut = 0u;
  memset(pstNextOut, 0, sizeof(*pstNextOut));
  *pbHasMoreOut = DM_FALSE;

  pcBuf = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pcBuf)
  {
    return DM_ALLOC;
  }
  pcBuf[0] = '[';
  pcBuf[1] = '\0';

  iRc = dm_db_prep(pstDb,
                   "SELECT turn_uid, created_ms FROM acct_usage "
                   "WHERE (?1 <= 0 AND ?2 = '') "
                   "   OR (created_ms > ?1) "
                   "   OR (created_ms = ?1 AND turn_uid > ?2) "
                   "ORDER BY created_ms ASC, turn_uid ASC LIMIT ?3;",
                   &pstS);
  if (DM_OK != iRc)
  {
    dm_free_tag(pcBuf);
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, i64AfterMs);
  (void)dm_db_bind_text(pstS, 2, pcAfterUid, -1);
  (void)dm_db_bind_int64(pstS, 3, (int64)(u32Lim + 1u));
  while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    const char *pcU = dm_db_col_text(pstS, 0);
    int64 i64Ms = dm_db_col_int64(pstS, 1);
    if (u32Cnt >= u32Lim)
    {
      bHasMore = DM_TRUE;
      iRc = DM_OK;
      break;
    }
    if ((NULL == pcU) || ('\0' == pcU[0]))
    {
      continue;
    }
    if (!usage_sync__arr_append_str(&pcBuf, &uLen, &uCap, pcU, (u32Cnt > 0u) ? DM_TRUE : DM_FALSE))
    {
      dm_db_finalize(pstS);
      dm_free_tag(pcBuf);
      return DM_ALLOC;
    }
    pstNextOut->i64AfterCreatedMs = i64Ms;
    bf_str_copy(pstNextOut->acAfterTurnUid, sizeof(pstNextOut->acAfterTurnUid), pcU);
    u32Cnt++;
  }
  dm_db_finalize(pstS);
  if (DM_OK != iRc)
  {
    dm_free_tag(pcBuf);
    return iRc;
  }
  if ((uLen + 2u) > uCap)
  {
    char *pcN = (char *)dm_realloc_tag(pcBuf, uLen + 2u);
    if (NULL == pcN)
    {
      dm_free_tag(pcBuf);
      return DM_ALLOC;
    }
    pcBuf = pcN;
  }
  pcBuf[uLen++] = ']';
  pcBuf[uLen] = '\0';
  *ppcUidsJsonOut = pcBuf;
  *pu32CountOut = u32Cnt;
  *pbHasMoreOut = bHasMore;
  return DM_OK;
}

static bool_t usage_sync__split_budget_uid(dm_in const char *pcUid, dm_out char *pcScope,
                                           dm_in size_t uScopeCap, dm_out int64 *pi64ScopeID,
                                           dm_out char *pcPeriod, dm_in size_t uPeriodCap)
{
  const char *pcC1 = (NULL != pcUid) ? strchr(pcUid, ':') : NULL;
  const char *pcC2 = (NULL != pcC1) ? strchr(pcC1 + 1, ':') : NULL;
  char *pcEnd = NULL;
  long long llSid = 0;
  size_t uSL = 0u;

  if ((NULL == pcC1) || (NULL == pcC2) || (pcC1 == pcUid) || (pcC2 == (pcC1 + 1)) ||
      ('\0' == pcC2[1]))
  {
    return DM_FALSE;
  }
  uSL = (size_t)(pcC1 - pcUid);
  if (uSL >= uScopeCap)
  {
    return DM_FALSE;
  }
  llSid = strtoll(pcC1 + 1, &pcEnd, 10);
  if ((pcEnd != pcC2) || (llSid < 0))
  {
    return DM_FALSE;
  }
  memcpy(pcScope, pcUid, uSL);
  pcScope[uSL] = '\0';
  *pi64ScopeID = (int64)llSid;
  bf_str_copy(pcPeriod, uPeriodCap, pcC2 + 1);
  return DM_TRUE;
}

int usage_sync_budget_serialize_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                   dm_out char **ppcJsonOut)
{
  char acScope[16];
  char acPeriod[16];
  int64 i64Sid = 0;
  dm_stmt_st *pstS = NULL;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 256u;
  bool_t bOk = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == ppcJsonOut) ||
      !usage_sync__split_budget_uid(pcUid, acScope, sizeof(acScope), &i64Sid, acPeriod,
                                    sizeof(acPeriod)))
  {
    return DM_NOT_FOUND;
  }
  *ppcJsonOut = NULL;
  iRc = dm_db_prep(pstDb,
                   "SELECT warn_usd, block_usd, warn_tokens, enabled, updated_ms FROM acct_budget "
                   "WHERE scope_type=?1 AND scope_id=?2 AND period=?3;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, acScope, -1);
  (void)dm_db_bind_int64(pstS, 2, i64Sid);
  (void)dm_db_bind_text(pstS, 3, acPeriod, -1);
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  pcBuf = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pcBuf)
  {
    dm_db_finalize(pstS);
    return DM_ALLOC;
  }
  {
    char acProjUid[96] = "";
    if ((0 == strcmp(acScope, "project")) && (i64Sid > 0))
    {
      (void)usage_sync__uid_by_id_db(pstDb, "SELECT proj_uid FROM chat_proj WHERE id=?1;", i64Sid,
                                     acProjUid, sizeof(acProjUid));
    }
    pcBuf[0] = '\0';
    bOk = (usage_sync__sb_append(&pcBuf, &uLen, &uCap, "{", 1u) &&
           usage_sync__sb_kv_str(&pcBuf, &uLen, &uCap, DM_FALSE, "scope_type", acScope) &&
           usage_sync__sb_kv_i64(&pcBuf, &uLen, &uCap, DM_TRUE, "scope_id", i64Sid) &&
           usage_sync__sb_kv_str(&pcBuf, &uLen, &uCap, DM_TRUE, "proj_uid", acProjUid) &&
           usage_sync__sb_kv_str(&pcBuf, &uLen, &uCap, DM_TRUE, "period", acPeriod) &&
           usage_sync__sb_kv_f64(&pcBuf, &uLen, &uCap, DM_TRUE, "warn_usd",
                                 dm_db_col_double(pstS, 0)) &&
           usage_sync__sb_kv_f64(&pcBuf, &uLen, &uCap, DM_TRUE, "block_usd",
                                 dm_db_col_double(pstS, 1)) &&
           usage_sync__sb_kv_i64(&pcBuf, &uLen, &uCap, DM_TRUE, "warn_tokens",
                                 dm_db_col_int64(pstS, 2)) &&
           usage_sync__sb_kv_i64(&pcBuf, &uLen, &uCap, DM_TRUE, "enabled",
                                 (0 != dm_db_col_int(pstS, 3)) ? 1 : 0) &&
           usage_sync__sb_kv_i64(&pcBuf, &uLen, &uCap, DM_TRUE, "updated_ms",
                                 dm_db_col_int64(pstS, 4)) &&
           usage_sync__sb_append(&pcBuf, &uLen, &uCap, "}", 1u))
              ? DM_TRUE
              : DM_FALSE;
  }
  dm_db_finalize(pstS);
  if (DM_FALSE == bOk)
  {
    dm_free_tag(pcBuf);
    return DM_ALLOC;
  }
  *ppcJsonOut = pcBuf;
  return DM_OK;
}

int usage_sync_budget_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                               dm_in const char *pcJson)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  const char *pcScope = NULL;
  const char *pcPeriod = NULL;
  int64 i64Sid = 0;
  int64 i64UpdMs = 0;
  int iEnabled = 1;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  (void)pcUid;
  if ((NULL == pstDb) || (NULL == pcJson))
  {
    return DM_INVALID;
  }
  pstDoc = dm_json_read(pcJson, strlen(pcJson), 16384u, &iErr);
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  pcScope = dm_json_str(pstR, "/scope_type", "");
  pcPeriod = dm_json_str(pstR, "/period", "monthly");
  if (((0 != strcmp(pcScope, "global")) && (0 != strcmp(pcScope, "project"))) ||
      ((0 != strcmp(pcPeriod, "daily")) && (0 != strcmp(pcPeriod, "monthly"))))
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  if (0 == strcmp(pcScope, "global"))
  {
    i64Sid = 0;
  }
  else
  {
    bool_t bMapped = DM_TRUE;
    i64Sid =
        usage_sync__remap_fk_db(pstDb, "chat_proj", "SELECT id FROM chat_proj WHERE proj_uid=?1;",
                                dm_json_str(pstR, "/proj_uid", ""),
                                usage__clamp_nonneg(dm_json_int(pstR, "/scope_id", 0)), &bMapped);
    if ((DM_FALSE == bMapped) || (i64Sid <= 0))
    {
      dm_json_doc_free(pstDoc);
      return DM_OK;
    }
  }
  iEnabled =
      (0 != dm_json_int(pstR, "/enabled", dm_json_bool(pstR, "/enabled", DM_TRUE) ? 1 : 0)) ? 1 : 0;
  i64UpdMs = dm_json_int(pstR, "/updated_ms", bf_now_utc_ms());
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO acct_budget("
      "scope_type, scope_id, period, warn_usd, block_usd, warn_tokens, enabled, updated_ms) "
      "VALUES(?1,?2,?3,?4,?5,?6,?7,?8) "
      "ON CONFLICT(scope_type, scope_id, period) DO UPDATE SET "
      "warn_usd=excluded.warn_usd, block_usd=excluded.block_usd, "
      "warn_tokens=excluded.warn_tokens, enabled=excluded.enabled, updated_ms=excluded.updated_ms "
      "WHERE excluded.updated_ms >= acct_budget.updated_ms AND ("
      "acct_budget.warn_usd != excluded.warn_usd OR acct_budget.block_usd != excluded.block_usd OR "
      "acct_budget.warn_tokens != excluded.warn_tokens OR acct_budget.enabled != excluded.enabled "
      "OR excluded.updated_ms > acct_budget.updated_ms);",
      &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcScope, -1);
    (void)dm_db_bind_int64(pstS, 2, i64Sid);
    (void)dm_db_bind_text(pstS, 3, pcPeriod, -1);
    (void)dm_db_bind_double(pstS, 4, usage__clamp_usd(dm_json_double(pstR, "/warn_usd", 0.0)));
    (void)dm_db_bind_double(pstS, 5, usage__clamp_usd(dm_json_double(pstR, "/block_usd", 0.0)));
    (void)dm_db_bind_int64(pstS, 6, usage__clamp_nonneg(dm_json_int(pstR, "/warn_tokens", 0)));
    (void)dm_db_bind_int(pstS, 7, iEnabled);
    (void)dm_db_bind_int64(pstS, 8, i64UpdMs);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

int usage_sync_budget_digest_db(dm_in dm_db_st *pstDb, dm_out char acShaHex[65],
                                dm_out uint32 *pu32LiveCount, dm_out char **ppcLiveUidsJson)
{
  return usage_sync__digest_sql_db(
      pstDb,
      "SELECT scope_type || ':' || scope_id || ':' || period FROM acct_budget "
      "ORDER BY scope_type, scope_id, period;",
      0u, acShaHex, pu32LiveCount, ppcLiveUidsJson);
}

void usage_sync__notify_budget(dm_in const char *pcScopeType, dm_in int64 i64ScopeID,
                               dm_in const char *pcPeriod)
{
  const bf_svc_usage_hooks_st *pstHooks = usage__hooks_get();
  char acUid[64];

  if ((NULL == pstHooks) || (NULL == pstHooks->pfSyncNotify) || (NULL == pcScopeType) ||
      ('\0' == pcScopeType[0]) || (NULL == pcPeriod) || ('\0' == pcPeriod[0]))
  {
    return;
  }
  (void)snprintf(acUid, sizeof(acUid), "%s:%lld:%s", pcScopeType, (long long)i64ScopeID, pcPeriod);
  (void)pstHooks->pfSyncNotify("acct_budget", acUid, NULL, pstHooks->pvUser);
}

typedef struct usage_budget_reload_job
{
  int64 i64NowMs;
  uint32 u32Count;
  bf_usage_budget_slot_st astSlots[BF_USAGE_BUDGET_MAX];
} usage_budget_reload_job_st;

static int usage_sync__reload_budgets_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  usage_budget_reload_job_st *pstJ = (usage_budget_reload_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  iRc = dm_db_prep(pstDb,
                   "SELECT scope_type, scope_id, period, warn_usd, block_usd, warn_tokens, enabled "
                   "FROM acct_budget ORDER BY id ASC LIMIT 64;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while ((pstJ->u32Count < BF_USAGE_BUDGET_MAX) && (DM_DB_ROW == dm_db_step(pstS)))
  {
    bf_usage_budget_slot_st *pstB = &pstJ->astSlots[pstJ->u32Count++];
    memset(pstB, 0, sizeof(*pstB));
    pstB->bUsed = DM_TRUE;
    bf_str_copy(pstB->acScopeType, sizeof(pstB->acScopeType), dm_db_col_text(pstS, 0));
    pstB->i64ScopeID = dm_db_col_int64(pstS, 1);
    bf_str_copy(pstB->acPeriod, sizeof(pstB->acPeriod), dm_db_col_text(pstS, 2));
    pstB->dWarnUsd = usage__clamp_usd(dm_db_col_double(pstS, 3));
    pstB->dBlockUsd = usage__clamp_usd(dm_db_col_double(pstS, 4));
    pstB->i64WarnTokens = usage__clamp_nonneg(dm_db_col_int64(pstS, 5));
    pstB->bEnabled = (0 != dm_db_col_int(pstS, 6)) ? DM_TRUE : DM_FALSE;
  }
  dm_db_finalize(pstS);

  for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
  {
    bf_usage_budget_slot_st *pstB = &pstJ->astSlots[u32I];
    (void)usage__query_period_spend_db(pstDb, pstB->acScopeType, pstB->i64ScopeID, pstB->acPeriod,
                                       pstJ->i64NowMs, &pstB->dSpentUsd, &pstB->i64SpentTokens);
  }
  return DM_OK;
}

static void usage_sync__reload_budgets_done(dm_in int iRc, dm_io void *pvUser)
{
  usage_budget_reload_job_st *pstJ = (usage_budget_reload_job_st *)pvUser;

  if ((DM_OK == iRc) && (DM_TRUE == usage__is_inited()))
  {
    usage__budgets_replace_mem(pstJ->astSlots, pstJ->u32Count);
  }
  dm_free_tag(pstJ);
}

void usage_sync_refresh_budgets_async(void)
{
  usage_budget_reload_job_st *pstJ = NULL;

  if (DM_FALSE == usage__is_inited())
  {
    return;
  }
  pstJ = (usage_budget_reload_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return;
  }
  pstJ->i64NowMs = bf_now_utc_ms();
  if (DM_OK != dm_db_submit(usage_sync__reload_budgets_job, usage_sync__reload_budgets_done, pstJ))
  {
    dm_free_tag(pstJ);
  }
}

void usage_sync__asset_uid_by_id_db(dm_in dm_db_st *pstDb, dm_in int64 i64ID, dm_out char *pcOut,
                                    dm_in size_t uCap)
{
  dm_stmt_st *pstS = NULL;
  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  pcOut[0] = '\0';
  if ((NULL != pstDb) && (i64ID > 0) &&
      (DM_OK ==
       dm_db_prep(pstDb, "SELECT kind || ':' || name FROM acct_asset WHERE id=?1;", &pstS)))
  {
    (void)dm_db_bind_int64(pstS, 1, i64ID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      bf_str_copy(pcOut, uCap, dm_db_col_text(pstS, 0));
    }
    dm_db_finalize(pstS);
  }
}
