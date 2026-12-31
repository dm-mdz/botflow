/**
 ******************************************************************************
 * @file    bf_svc_sync_wire.c
 * @brief   M3 线协议通道层、16B DM 帧严检、Ed25519 dm_hello 鉴权、
 *          RFC 8259 转义感知本机路径剥离（BF-243）与 3 张独占表 SQLite 存取。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.sync"

#include "bf_svc_sync_priv.h"
#include "common/bf_dfx_log.h"

#include <dm/codec.h>

#include <stdio.h>
#include <string.h>

/* ========================================================================== */
/* 基础工具                                                                   */
/* ========================================================================== */

int64 sync__now_ms(void)
{
  return bf_now_utc_ms() + g_stSync.i64ClockOffsetMs;
}

char *sync__dup_str(dm_in const char *pcSrc)
{
  size_t uLen = 0u;
  char *pcOut = NULL;
  if (NULL == pcSrc)
  {
    return NULL;
  }
  uLen = strlen(pcSrc);
  pcOut = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcOut)
  {
    return NULL;
  }
  memcpy(pcOut, pcSrc, uLen + 1u);
  return pcOut;
}

uint32 sync__chan_max_bytes(dm_in uint8 u8ChanID)
{
  switch (u8ChanID)
  {
  case BF_CHAN_ID_CTRL:
    return BF_CHAN_MAX_FRAME_CTRL;
  case BF_CHAN_ID_RPC:
    return BF_CHAN_MAX_FRAME_RPC;
  case BF_CHAN_ID_SYNC:
    return BF_CHAN_MAX_FRAME_SYNC;
  case BF_CHAN_ID_BLOB_MEDIA:
    return BF_CHAN_MAX_FRAME_BLOB_MEDIA;
  default:
    return 0u;
  }
}

bool_t sync__hex_decode(dm_in const char *pcHex, dm_out uint8 *pu8Out, dm_in size_t uOutLen)
{
  size_t uHexLen = 0u;
  size_t uDecLen = uOutLen;

  if ((NULL == pcHex) || (NULL == pu8Out))
  {
    return DM_FALSE;
  }
  uHexLen = strlen(pcHex);
  if (uHexLen != (uOutLen * 2u))
  {
    return DM_FALSE;
  }
  return (DM_OK == dm_hex_decode(pcHex, uHexLen, pu8Out, &uDecLen)) ? DM_TRUE : DM_FALSE;
}

bf__sync_entity_st *sync__find_entity(dm_in const char *pcType)
{
  uint32 u32I = 0u;
  if ((NULL == pcType) || ('\0' == pcType[0]))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_SYNC_ENTITY_MAX; u32I++)
  {
    if ((DM_TRUE == g_stSync.astEntities[u32I].bUsed) &&
        (0 == strcmp(g_stSync.astEntities[u32I].acType, pcType)))
    {
      return &g_stSync.astEntities[u32I];
    }
  }
  return NULL;
}

bf__sync_peer_st *sync__find_peer(dm_in const char *pcPeerID)
{
  uint32 u32I = 0u;
  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
  {
    if ((DM_TRUE == g_stSync.astPeers[u32I].bUsed) &&
        (0 == strcmp(g_stSync.astPeers[u32I].acPeerID, pcPeerID)))
    {
      return &g_stSync.astPeers[u32I];
    }
  }
  return NULL;
}

/* ========================================================================== */
/* JSON 词法扫描、全控制字符安全转义与 RFC 8259 解码剥离（BF-243 防绕过）     */
/* ========================================================================== */

size_t sync__skip_ws(dm_in const char *pcS, dm_in size_t uPos, dm_in size_t uLen)
{
  while ((uPos < uLen) &&
         ((' ' == pcS[uPos]) || ('\t' == pcS[uPos]) || ('\r' == pcS[uPos]) || ('\n' == pcS[uPos])))
  {
    uPos++;
  }
  return uPos;
}

bool_t sync__scan_json_str(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uStart,
                           dm_out size_t *puEnd)
{
  size_t uP = uStart;
  if ((uP >= uLen) || ('"' != pcS[uP]))
  {
    return DM_FALSE;
  }
  uP++;
  while (uP < uLen)
  {
    if ('\\' == pcS[uP])
    {
      uP += 2u;
      if (uP > uLen)
      {
        return DM_FALSE;
      }
      continue;
    }
    if ('"' == pcS[uP])
    {
      *puEnd = uP + 1u;
      return DM_TRUE;
    }
    uP++;
  }
  return DM_FALSE;
}

bool_t sync__scan_json_val(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uStart,
                           dm_out size_t *puEnd)
{
  size_t uP = sync__skip_ws(pcS, uStart, uLen);
  int iDepth = 0;

  if (uP >= uLen)
  {
    return DM_FALSE;
  }
  if ('"' == pcS[uP])
  {
    return sync__scan_json_str(pcS, uLen, uP, puEnd);
  }
  if (('{' == pcS[uP]) || ('[' == pcS[uP]))
  {
    while (uP < uLen)
    {
      if ('"' == pcS[uP])
      {
        if (!sync__scan_json_str(pcS, uLen, uP, &uP))
        {
          return DM_FALSE;
        }
        continue;
      }
      if (('{' == pcS[uP]) || ('[' == pcS[uP]))
      {
        iDepth++;
      }
      else if (('}' == pcS[uP]) || (']' == pcS[uP]))
      {
        iDepth--;
        if (0 == iDepth)
        {
          *puEnd = uP + 1u;
          return DM_TRUE;
        }
      }
      uP++;
    }
    return DM_FALSE;
  }
  while ((uP < uLen) && (',' != pcS[uP]) && ('}' != pcS[uP]) && (']' != pcS[uP]) &&
         (' ' != pcS[uP]) && ('\t' != pcS[uP]) && ('\r' != pcS[uP]) && ('\n' != pcS[uP]))
  {
    uP++;
  }
  *puEnd = uP;
  return (uP > uStart) ? DM_TRUE : DM_FALSE;
}

bool_t sync__buf_append(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                        dm_in const char *pcSrc, dm_in size_t uSrcLen)
{
  if ((*puLen + uSrcLen + 1u) > *puCap)
  {
    size_t uNewCap = (*puCap == 0u) ? 256u : (*puCap * 2u);
    char *pcNew = NULL;
    while (uNewCap < (*puLen + uSrcLen + 1u))
    {
      uNewCap *= 2u;
    }
    pcNew = (char *)dm_realloc_tag(*ppcBuf, uNewCap);
    if (NULL == pcNew)
    {
      return DM_FALSE;
    }
    *ppcBuf = pcNew;
    *puCap = uNewCap;
  }
  if (uSrcLen > 0u)
  {
    memcpy(*ppcBuf + *puLen, pcSrc, uSrcLen);
    *puLen += uSrcLen;
  }
  (*ppcBuf)[*puLen] = '\0';
  return DM_TRUE;
}

bool_t sync__append_json_escaped(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                 dm_in const char *pcStr)
{
  const unsigned char *puP = (const unsigned char *)((NULL != pcStr) ? pcStr : "");
  if (!sync__buf_append(ppcBuf, puLen, puCap, "\"", 1u))
  {
    return DM_FALSE;
  }
  while (0u != *puP)
  {
    unsigned char uC = *puP;
    if ('"' == uC)
    {
      if (!sync__buf_append(ppcBuf, puLen, puCap, "\\\"", 2u))
      {
        return DM_FALSE;
      }
    }
    else if ('\\' == uC)
    {
      if (!sync__buf_append(ppcBuf, puLen, puCap, "\\\\", 2u))
      {
        return DM_FALSE;
      }
    }
    else if ('\b' == uC)
    {
      if (!sync__buf_append(ppcBuf, puLen, puCap, "\\b", 2u))
      {
        return DM_FALSE;
      }
    }
    else if ('\f' == uC)
    {
      if (!sync__buf_append(ppcBuf, puLen, puCap, "\\f", 2u))
      {
        return DM_FALSE;
      }
    }
    else if ('\n' == uC)
    {
      if (!sync__buf_append(ppcBuf, puLen, puCap, "\\n", 2u))
      {
        return DM_FALSE;
      }
    }
    else if ('\r' == uC)
    {
      if (!sync__buf_append(ppcBuf, puLen, puCap, "\\r", 2u))
      {
        return DM_FALSE;
      }
    }
    else if ('\t' == uC)
    {
      if (!sync__buf_append(ppcBuf, puLen, puCap, "\\t", 2u))
      {
        return DM_FALSE;
      }
    }
    else if (uC < 0x20u)
    {
      char acEsc[8];
      (void)snprintf(acEsc, sizeof(acEsc), "\\u%04x", (unsigned)uC);
      if (!sync__buf_append(ppcBuf, puLen, puCap, acEsc, 6u))
      {
        return DM_FALSE;
      }
    }
    else if (!sync__buf_append(ppcBuf, puLen, puCap, (const char *)puP, 1u))
    {
      return DM_FALSE;
    }
    puP++;
  }
  return sync__buf_append(ppcBuf, puLen, puCap, "\"", 1u);
}

/* 解析 JSON 键内 4 位十六进制 \uXXXX */
static bool_t sync__parse_hex4(dm_in const char *pcS, dm_out uint32 *pu32Code)
{
  uint8 au8Bytes[2];
  size_t uDecLen = sizeof(au8Bytes);

  if ((NULL == pcS) || (NULL == pu32Code) ||
      (DM_OK != dm_hex_decode(pcS, 4u, au8Bytes, &uDecLen)) || (2u != uDecLen))
  {
    return DM_FALSE;
  }
  *pu32Code = ((uint32)au8Bytes[0] << 8u) | (uint32)au8Bytes[1];
  return DM_TRUE;
}

static bool_t sync__decode_json_u_escape(dm_in const char *pcRaw, dm_in size_t uRawLen,
                                         dm_io size_t *puIdx, dm_out char *pcOutCh)
{
  size_t uI = *puIdx;
  uint32 u32Cp = 0u;

  if (((uI + 4u) > uRawLen) || !sync__parse_hex4(pcRaw + uI, &u32Cp))
  {
    return DM_FALSE;
  }
  uI += 4u;
  if ((u32Cp >= 0xD800u) && (u32Cp <= 0xDBFFu) && ((uI + 6u) <= uRawLen) && ('\\' == pcRaw[uI]) &&
      ('u' == pcRaw[uI + 1u]))
  {
    uint32 u32Lo = 0u;
    if (sync__parse_hex4(pcRaw + uI + 2u, &u32Lo) && (u32Lo >= 0xDC00u) && (u32Lo <= 0xDFFFu))
    {
      u32Cp = 0x10000u + (((u32Cp - 0xD800u) << 10u) | (u32Lo - 0xDC00u));
      uI += 6u;
    }
  }
  *puIdx = uI;
  /* 非 ASCII 码点不可能是 ASCII 本地路径键，写入占位符保持长度准确 */
  *pcOutCh = (u32Cp < 0x80u) ? (char)u32Cp : (char)0xFFu;
  return DM_TRUE;
}

/* 将 RFC 8259 JSON 键名（含 \uXXXX 转义）解码为规范字符串，彻底堵住 "\u0077ork_dir" 绕过 */
static bool_t sync__decode_json_key(dm_in const char *pcRaw, dm_in size_t uRawLen,
                                    dm_out char *pcOut, dm_in size_t uCap, dm_out size_t *puOutLen)
{
  size_t uI = 0u;
  size_t uO = 0u;

  while (uI < uRawLen)
  {
    char cCh = pcRaw[uI++];
    char cDec = cCh;

    if ((uO + 1u) >= uCap)
    {
      return DM_FALSE;
    }
    if ('\\' != cCh)
    {
      pcOut[uO++] = cCh;
      continue;
    }
    if (uI >= uRawLen)
    {
      return DM_FALSE;
    }
    cCh = pcRaw[uI++];
    if ('u' == cCh)
    {
      if (!sync__decode_json_u_escape(pcRaw, uRawLen, &uI, &cDec))
      {
        return DM_FALSE;
      }
      pcOut[uO++] = cDec;
      continue;
    }
    cDec = cCh;
    if ('b' == cCh)
      cDec = '\b';
    else if ('f' == cCh)
      cDec = '\f';
    else if ('n' == cCh)
      cDec = '\n';
    else if ('r' == cCh)
      cDec = '\r';
    else if ('t' == cCh)
      cDec = '\t';
    pcOut[uO++] = cDec;
  }
  pcOut[uO] = '\0';
  *puOutLen = uO;
  return DM_TRUE;
}

static bool_t sync__is_local_path_key_raw(dm_in const char *pcRawKey, dm_in size_t uRawLen)
{
  char acDec[64];
  size_t uDecLen = 0u;

  if (!sync__decode_json_key(pcRawKey, uRawLen, acDec, sizeof(acDec), &uDecLen))
  {
    return DM_FALSE;
  }
  return (((8u == uDecLen) && (0 == memcmp(acDec, "work_dir", 8u))) ||
          ((17u == uDecLen) && (0 == memcmp(acDec, "local_cached_path", 17u))) ||
          ((12u == uDecLen) && (0 == memcmp(acDec, "cli_abs_path", 12u))))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t sync__strip_val_rec(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uStart,
                                  dm_out size_t *puEnd, dm_io char **ppcOut, dm_io size_t *puOut,
                                  dm_io size_t *puCap);

static bool_t sync__strip_obj_rec(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uStart,
                                  dm_out size_t *puEnd, dm_io char **ppcOut, dm_io size_t *puOut,
                                  dm_io size_t *puCap)
{
  size_t uP = uStart + 1u;
  bool_t bFirst = DM_TRUE;

  if (!sync__buf_append(ppcOut, puOut, puCap, "{", 1u))
  {
    return DM_FALSE;
  }
  uP = sync__skip_ws(pcS, uP, uLen);
  if ((uP < uLen) && ('}' == pcS[uP]))
  {
    *puEnd = uP + 1u;
    return sync__buf_append(ppcOut, puOut, puCap, "}", 1u);
  }
  while (uP < uLen)
  {
    size_t uKE = 0u;
    size_t uColon = 0u;
    size_t uVE = 0u;
    bool_t bDrop = DM_FALSE;

    uP = sync__skip_ws(pcS, uP, uLen);
    if (!sync__scan_json_str(pcS, uLen, uP, &uKE))
    {
      return DM_FALSE;
    }
    uColon = sync__skip_ws(pcS, uKE, uLen);
    if ((uColon >= uLen) || (':' != pcS[uColon]))
    {
      return DM_FALSE;
    }
    bDrop = sync__is_local_path_key_raw(pcS + uP + 1u, (uKE - uP) - 2u);
    if (DM_TRUE == bDrop)
    {
      if (!sync__scan_json_val(pcS, uLen, uColon + 1u, &uVE))
      {
        return DM_FALSE;
      }
    }
    else
    {
      if (((DM_FALSE == bFirst) && !sync__buf_append(ppcOut, puOut, puCap, ",", 1u)) ||
          !sync__buf_append(ppcOut, puOut, puCap, pcS + uP, uKE - uP) ||
          !sync__buf_append(ppcOut, puOut, puCap, ":", 1u) ||
          !sync__strip_val_rec(pcS, uLen, uColon + 1u, &uVE, ppcOut, puOut, puCap))
      {
        return DM_FALSE;
      }
      bFirst = DM_FALSE;
    }
    uP = sync__skip_ws(pcS, uVE, uLen);
    if ((uP < uLen) && (',' == pcS[uP]))
    {
      uP++;
      continue;
    }
    if ((uP < uLen) && ('}' == pcS[uP]))
    {
      *puEnd = uP + 1u;
      return sync__buf_append(ppcOut, puOut, puCap, "}", 1u);
    }
    return DM_FALSE;
  }
  return DM_FALSE;
}

static bool_t sync__strip_val_rec(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uStart,
                                  dm_out size_t *puEnd, dm_io char **ppcOut, dm_io size_t *puOut,
                                  dm_io size_t *puCap)
{
  size_t uP = sync__skip_ws(pcS, uStart, uLen);
  if (uP >= uLen)
  {
    return DM_FALSE;
  }
  if ('{' == pcS[uP])
  {
    return sync__strip_obj_rec(pcS, uLen, uP, puEnd, ppcOut, puOut, puCap);
  }
  if ('[' == pcS[uP])
  {
    bool_t bFirst = DM_TRUE;
    uP++;
    if (!sync__buf_append(ppcOut, puOut, puCap, "[", 1u))
    {
      return DM_FALSE;
    }
    uP = sync__skip_ws(pcS, uP, uLen);
    if ((uP < uLen) && (']' == pcS[uP]))
    {
      *puEnd = uP + 1u;
      return sync__buf_append(ppcOut, puOut, puCap, "]", 1u);
    }
    while (uP < uLen)
    {
      size_t uEE = 0u;
      if (((DM_FALSE == bFirst) && !sync__buf_append(ppcOut, puOut, puCap, ",", 1u)) ||
          !sync__strip_val_rec(pcS, uLen, uP, &uEE, ppcOut, puOut, puCap))
      {
        return DM_FALSE;
      }
      bFirst = DM_FALSE;
      uP = sync__skip_ws(pcS, uEE, uLen);
      if ((uP < uLen) && (',' == pcS[uP]))
      {
        uP++;
        continue;
      }
      if ((uP < uLen) && (']' == pcS[uP]))
      {
        *puEnd = uP + 1u;
        return sync__buf_append(ppcOut, puOut, puCap, "]", 1u);
      }
      return DM_FALSE;
    }
    return DM_FALSE;
  }
  {
    size_t uVE = 0u;
    if (!sync__scan_json_val(pcS, uLen, uP, &uVE))
    {
      return DM_FALSE;
    }
    *puEnd = uVE;
    return sync__buf_append(ppcOut, puOut, puCap, pcS + uP, uVE - uP);
  }
}

int sync_strip_local_paths_json(dm_in const char *pcJsonIn, dm_out char **ppcJsonOut)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  dm_json_doc_t *pstVerify = NULL;
  size_t uInLen = 0u;
  size_t uEnd = 0u;
  char *pcOut = NULL;
  size_t uOutLen = 0u;
  size_t uOutCap = 256u;

  if ((NULL == pcJsonIn) || (NULL == ppcJsonOut))
  {
    return DM_INVALID;
  }
  *ppcJsonOut = NULL;
  uInLen = strlen(pcJsonIn);
  pstDoc = dm_json_read(pcJsonIn, uInLen, BF_SYNC_FRAME_MAX, &iErr);
  if (NULL == pstDoc)
  {
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  dm_json_doc_free(pstDoc);

  pcOut = (char *)dm_malloc_tag(uOutCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pcOut)
  {
    return DM_ALLOC;
  }
  pcOut[0] = '\0';
  if (!sync__strip_val_rec(pcJsonIn, uInLen, 0u, &uEnd, &pcOut, &uOutLen, &uOutCap))
  {
    dm_free_tag(pcOut);
    return DM_JSON_SYNTAX;
  }

  /* 二次 AST 严格复核：确认输出 JSON 合法且顶层绝不含本机路径字段 */
  pstVerify = dm_json_read(pcOut, uOutLen, BF_SYNC_FRAME_MAX, &iErr);
  if (NULL == pstVerify)
  {
    dm_free_tag(pcOut);
    return DM_JSON_SYNTAX;
  }
  {
    const dm_json_val_t *pstVRoot = dm_json_doc_root(pstVerify);
    if ((NULL != dm_json_str(pstVRoot, "/work_dir", NULL)) ||
        (NULL != dm_json_str(pstVRoot, "/local_cached_path", NULL)) ||
        (NULL != dm_json_str(pstVRoot, "/cli_abs_path", NULL)))
    {
      dm_json_doc_free(pstVerify);
      dm_free_tag(pcOut);
      return DM_PERM;
    }
  }
  dm_json_doc_free(pstVerify);

  *ppcJsonOut = pcOut;
  return DM_OK;
}

/* ========================================================================== */
/* M3 独占 3 张表（sync_tombstone / sync_peer_cursor / sync_entity_hash）读写 */
/* ========================================================================== */

typedef struct sync__hash_mig_row
{
  char acType[BF_SYNC_TYPE_CAP];
  char acUid[BF_SYNC_UID_CAP];
  char acShaHex[DM_SHA256_HEX_SIZE];
  int64 i64UpdatedMs;
} sync__hash_mig_row_st;

static int sync__hash_load_all_db(dm_in dm_db_st *pstDb, dm_out sync__hash_mig_row_st **ppastOut,
                                  dm_out uint32 *pu32CntOut)
{
  dm_stmt_st *pstStmt = NULL;
  sync__hash_mig_row_st *pastRows = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32Cap = 0u;
  int iRc = DM_OK;

  *ppastOut = NULL;
  *pu32CntOut = 0u;
  iRc = dm_db_prep(pstDb,
                   "SELECT entity_type, entity_uid, payload_sha256, updated_ms "
                   "FROM sync_entity_hash;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstStmt)))
  {
    const char *pcT = dm_db_col_text(pstStmt, 0);
    const char *pcU = dm_db_col_text(pstStmt, 1);
    const char *pcH = dm_db_col_text(pstStmt, 2);
    if (u32Cnt >= u32Cap)
    {
      uint32 u32NewCap = (u32Cap > 0u) ? (u32Cap * 2u) : 32u;
      sync__hash_mig_row_st *pastNew =
          (NULL == pastRows)
              ? (sync__hash_mig_row_st *)dm_malloc_tag((size_t)u32NewCap * sizeof(*pastNew),
                                                       DM_MEM_TAG_SCENARIO)
              : (sync__hash_mig_row_st *)dm_realloc_tag(pastRows,
                                                        (size_t)u32NewCap * sizeof(*pastNew));
      if (NULL == pastNew)
      {
        dm_db_finalize(pstStmt);
        if (NULL != pastRows)
        {
          dm_free_tag(pastRows);
        }
        return DM_ALLOC;
      }
      pastRows = pastNew;
      u32Cap = u32NewCap;
    }
    memset(&pastRows[u32Cnt], 0, sizeof(pastRows[u32Cnt]));
    bf_str_copy(pastRows[u32Cnt].acType, sizeof(pastRows[u32Cnt].acType), (NULL != pcT) ? pcT : "");
    bf_str_copy(pastRows[u32Cnt].acUid, sizeof(pastRows[u32Cnt].acUid), (NULL != pcU) ? pcU : "");
    bf_str_copy(pastRows[u32Cnt].acShaHex, sizeof(pastRows[u32Cnt].acShaHex),
                (NULL != pcH) ? pcH : "");
    pastRows[u32Cnt].i64UpdatedMs = dm_db_col_int64(pstStmt, 3);
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  if (DM_OK != iRc)
  {
    if (NULL != pastRows)
    {
      dm_free_tag(pastRows);
    }
    return iRc;
  }
  *ppastOut = pastRows;
  *pu32CntOut = u32Cnt;
  return DM_OK;
}

static int sync__hash_ensure_composite_pk_db(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstS = NULL;
  sync__hash_mig_row_st *pastRows = NULL;
  uint32 u32PkCols = 0u;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  int iRc = dm_db_prep(pstDb, "PRAGMA table_info(sync_entity_hash);", &pstS);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    if (dm_db_col_int(pstS, 5) > 0)
    {
      u32PkCols++;
    }
  }
  dm_db_finalize(pstS);
  if (u32PkCols >= 2u)
  {
    return DM_OK;
  }

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = sync__hash_load_all_db(pstDb, &pastRows, &u32Cnt);
  if (DM_OK == iRc)
  {
    iRc = dm_db_exec(pstDb, "DROP TABLE sync_entity_hash;"
                            "CREATE TABLE sync_entity_hash ("
                            "  entity_type    TEXT    NOT NULL,"
                            "  entity_uid     TEXT    NOT NULL,"
                            "  payload_sha256 TEXT    NOT NULL,"
                            "  updated_ms     INTEGER NOT NULL,"
                            "  PRIMARY KEY (entity_type, entity_uid)"
                            ");"
                            "CREATE INDEX IF NOT EXISTS idx_sync_entity_hash_type"
                            "  ON sync_entity_hash (entity_type);");
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Cnt); u32I++)
  {
    iRc = sync__hash_upsert_db(pstDb, pastRows[u32I].acType, pastRows[u32I].acUid,
                               pastRows[u32I].acShaHex, pastRows[u32I].i64UpdatedMs);
  }
  if (NULL != pastRows)
  {
    dm_free_tag(pastRows);
  }
  if (DM_OK == iRc)
  {
    return dm_db_commit(pstDb);
  }
  dm_db_rollback(pstDb);
  return iRc;
}

int sync__schema_migrate(dm_in dm_db_st *pstDb)
{
  static const char *const s_apcSqls[] = {
      "CREATE TABLE IF NOT EXISTS sync_tombstone ("
      "  entity_type  TEXT    NOT NULL,"
      "  entity_uid   TEXT    NOT NULL,"
      "  deleted_ms   INTEGER NOT NULL,"
      "  epoch        INTEGER NOT NULL DEFAULT 0,"
      "  PRIMARY KEY (entity_type, entity_uid)"
      ");"
      "CREATE INDEX IF NOT EXISTS idx_sync_tombstone_deleted_ms"
      "  ON sync_tombstone (deleted_ms ASC);"
      "CREATE TABLE IF NOT EXISTS sync_peer_cursor ("
      "  peer_device_id    TEXT    PRIMARY KEY,"
      "  last_seq          INTEGER NOT NULL DEFAULT 0,"
      "  last_reconcile_ms INTEGER NOT NULL DEFAULT 0,"
      "  updated_ms        INTEGER NOT NULL"
      ");"
      "CREATE TABLE IF NOT EXISTS sync_entity_hash ("
      "  entity_uid     TEXT    PRIMARY KEY,"
      "  entity_type    TEXT    NOT NULL,"
      "  payload_sha256 TEXT    NOT NULL,"
      "  updated_ms     INTEGER NOT NULL"
      ");"
      "CREATE INDEX IF NOT EXISTS idx_sync_entity_hash_type"
      "  ON sync_entity_hash (entity_type);",
      /* Migration v2: 标记 sync_entity_hash 升级为联合主键 (entity_type, entity_uid) */
      "CREATE INDEX IF NOT EXISTS idx_sync_entity_hash_type"
      "  ON sync_entity_hash (entity_type);",
  };
  int iRc = dm_db_migrate(pstDb, "svc_sync", s_apcSqls, (uint32)ARRAY_SIZE(s_apcSqls));
  if (DM_OK != iRc)
  {
    return iRc;
  }
  return sync__hash_ensure_composite_pk_db(pstDb);
}

int sync__hash_get_db(dm_in dm_db_st *pstDb, dm_in const char *pcType, dm_in const char *pcUid,
                      dm_out char acShaHex[DM_SHA256_HEX_SIZE], dm_out bool_t *pbFound)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  *pbFound = DM_FALSE;
  acShaHex[0] = '\0';
  iRc = dm_db_prep(
      pstDb,
      "SELECT payload_sha256 FROM sync_entity_hash WHERE entity_type = ?1 AND entity_uid = ?2;",
      &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pcType, -1);
  (void)dm_db_bind_text(pstStmt, 2, pcUid, -1);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    const char *pcHex = dm_db_col_text(pstStmt, 0);
    if (NULL != pcHex)
    {
      bf_str_copy(acShaHex, DM_SHA256_HEX_SIZE, pcHex);
      *pbFound = DM_TRUE;
    }
    iRc = DM_OK;
  }
  dm_db_finalize(pstStmt);
  return iRc;
}

int sync__hash_upsert_db(dm_in dm_db_st *pstDb, dm_in const char *pcType, dm_in const char *pcUid,
                         dm_in const char *pcShaHex, dm_in int64 i64NowMs)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(pstDb,
                       "INSERT INTO sync_entity_hash (entity_type, entity_uid, payload_sha256, "
                       "updated_ms) VALUES (?1, ?2, ?3, ?4) "
                       "ON CONFLICT(entity_type, entity_uid) DO UPDATE SET "
                       "payload_sha256 = excluded.payload_sha256, "
                       "updated_ms = excluded.updated_ms;",
                       &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pcType, -1);
  (void)dm_db_bind_text(pstStmt, 2, pcUid, -1);
  (void)dm_db_bind_text(pstStmt, 3, pcShaHex, -1);
  (void)dm_db_bind_int64(pstStmt, 4, i64NowMs);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return iRc;
}

int sync__hash_delete_db(dm_in dm_db_st *pstDb, dm_in const char *pcType, dm_in const char *pcUid)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL != pcType) && ('\0' != pcType[0]))
  {
    iRc = dm_db_prep(pstDb,
                     "DELETE FROM sync_entity_hash WHERE entity_type = ?1 AND entity_uid = ?2;",
                     &pstStmt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_text(pstStmt, 1, pcType, -1);
    (void)dm_db_bind_text(pstStmt, 2, pcUid, -1);
  }
  else
  {
    iRc = dm_db_prep(pstDb, "DELETE FROM sync_entity_hash WHERE entity_uid = ?1;", &pstStmt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_text(pstStmt, 1, pcUid, -1);
  }
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return iRc;
}

int sync__tombstone_upsert_db(dm_in dm_db_st *pstDb, dm_in const char *pcType,
                              dm_in const char *pcUid, dm_in int64 i64DeletedMs,
                              dm_in uint64 u64Epoch)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(pstDb,
                       "INSERT INTO sync_tombstone (entity_type, entity_uid, deleted_ms, epoch) "
                       "VALUES (?1, ?2, ?3, ?4) "
                       "ON CONFLICT(entity_type, entity_uid) DO UPDATE SET "
                       "deleted_ms = excluded.deleted_ms, epoch = excluded.epoch;",
                       &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pcType, -1);
  (void)dm_db_bind_text(pstStmt, 2, pcUid, -1);
  (void)dm_db_bind_int64(pstStmt, 3, i64DeletedMs);
  (void)dm_db_bind_int64(pstStmt, 4, (int64)u64Epoch);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return iRc;
}

int sync__tombstone_exists_db(dm_in dm_db_st *pstDb, dm_in const char *pcType,
                              dm_in const char *pcUid, dm_out bool_t *pbExists)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  *pbExists = DM_FALSE;
  iRc = dm_db_prep(
      pstDb, "SELECT 1 FROM sync_tombstone WHERE entity_type = ?1 AND entity_uid = ?2;", &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pcType, -1);
  (void)dm_db_bind_text(pstStmt, 2, pcUid, -1);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    *pbExists = DM_TRUE;
    iRc = DM_OK;
  }
  dm_db_finalize(pstStmt);
  return iRc;
}

int sync__cursor_upsert_db(dm_in dm_db_st *pstDb, dm_in const char *pcPeerID, dm_in uint64 u64Seq,
                           dm_in int64 i64ReconcileMs, dm_in int64 i64NowMs)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(
      pstDb,
      "INSERT INTO sync_peer_cursor (peer_device_id, last_seq, last_reconcile_ms, updated_ms) "
      "VALUES (?1, ?2, ?3, ?4) "
      "ON CONFLICT(peer_device_id) DO UPDATE SET last_seq = MAX(last_seq, excluded.last_seq), "
      "last_reconcile_ms = CASE WHEN excluded.last_reconcile_ms > 0 THEN "
      "excluded.last_reconcile_ms ELSE last_reconcile_ms END, updated_ms = excluded.updated_ms;",
      &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pcPeerID, -1);
  (void)dm_db_bind_int64(pstStmt, 2, (int64)u64Seq);
  (void)dm_db_bind_int64(pstStmt, 3, i64ReconcileMs);
  (void)dm_db_bind_int64(pstStmt, 4, i64NowMs);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return iRc;
}

int sync__cursor_get_db(dm_in dm_db_st *pstDb, dm_in const char *pcPeerID,
                        dm_out int64 *pi64LastReconcileMsOut, dm_out int64 *pi64UpdatedMsOut)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if (NULL != pi64LastReconcileMsOut)
  {
    *pi64LastReconcileMsOut = 0;
  }
  if (NULL != pi64UpdatedMsOut)
  {
    *pi64UpdatedMsOut = 0;
  }
  if ((NULL == pstDb) || (NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT last_reconcile_ms, updated_ms FROM sync_peer_cursor "
                   "WHERE peer_device_id = ?1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pcPeerID, -1);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    if (NULL != pi64LastReconcileMsOut)
    {
      *pi64LastReconcileMsOut = dm_db_col_int64(pstStmt, 0);
    }
    if (NULL != pi64UpdatedMsOut)
    {
      *pi64UpdatedMsOut = dm_db_col_int64(pstStmt, 1);
    }
    iRc = DM_OK;
  }
  dm_db_finalize(pstStmt);
  return iRc;
}

int64 sync__cursor_since_ms(dm_in int64 i64CursorMs, dm_in int64 i64NowMs)
{
  if (i64CursorMs <= 0)
  {
    return 0;
  }
  if ((i64NowMs > i64CursorMs) && ((i64NowMs - i64CursorMs) >= BF_SYNC_TOMBSTONE_KEEP_MS))
  {
    return 0;
  }
  return (i64CursorMs > BF_SYNC_CURSOR_SKEW_MS) ? (i64CursorMs - BF_SYNC_CURSOR_SKEW_MS) : 1;
}

/* ========================================================================== */
/* 4 通道隔离发帧（主线程唯一调用）、Ed25519 鉴权与 16B DM 帧头严检           */
/* ========================================================================== */

int sync__send_framed_chan3(dm_in const char *pcTargetPeerID, dm_in uint16 u16OpID,
                            dm_in uint32 u32Seq, dm_in const char *pcPayload, dm_in uint32 u32Len)
{
  uint8 *pu8Frame = NULL;
  dm_frame_head_st stHead;
  uint32 u32I = 0u;
  int iLastRc = DM_OK;

  if ((NULL == pcPayload) || (u32Len > BF_CHAN_MAX_FRAME_SYNC))
  {
    return DM_OVERFLOW;
  }
  pu8Frame = (uint8 *)dm_malloc_tag(DM_FRAME_HEAD + u32Len, DM_MEM_TAG_LINK_FRAME);
  if (NULL == pu8Frame)
  {
    return DM_ALLOC;
  }
  memset(&stHead, 0, sizeof(stHead));
  stHead.u16Magic = DM_FRAME_MAGIC;
  stHead.u8Ver = DM_FRAME_VER;
  stHead.u8Hlen = DM_FRAME_HLEN_MIN;
  stHead.u8Type = DM_FRAME_T_NOTIFY;
  stHead.u8Flag = 0u;
  stHead.u.stNotify.u16TopicID = u16OpID;
  stHead.u.stNotify.u32Seq = u32Seq;
  stHead.u32Len = u32Len;
  (void)dm_frame_put(pu8Frame, &stHead);
  memcpy(pu8Frame + DM_FRAME_HEAD, pcPayload, u32Len);

  if ((NULL != pcTargetPeerID) && ('\0' != pcTargetPeerID[0]))
  {
    iLastRc = peer_send_chan(pcTargetPeerID, BF_CHAN_ID_SYNC, pu8Frame, DM_FRAME_HEAD + u32Len);
  }
  else
  {
    for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
    {
      if ((DM_TRUE == g_stSync.astPeers[u32I].bUsed) &&
          (DM_TRUE == g_stSync.astPeers[u32I].bAuthed) &&
          (DM_TRUE == g_stSync.astPeers[u32I].bConnected))
      {
        int iRc = peer_send_chan(g_stSync.astPeers[u32I].acPeerID, BF_CHAN_ID_SYNC, pu8Frame,
                                 DM_FRAME_HEAD + u32Len);
        if (DM_OK != iRc)
        {
          iLastRc = iRc;
        }
      }
    }
  }
  dm_free_tag(pu8Frame);
  return iLastRc;
}

int sync_peer_register(dm_in const char *pcPeerID, dm_in const uint8 *pu8Ed25519Pub,
                       dm_in bool_t bAllowlisted, dm_in bf_sync_peer_tx_fn pfTx,
                       dm_io void *pvTxUser)
{
  bf__sync_peer_st *pstPeer = NULL;
  uint32 u32I = 0u;

  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return DM_INVALID;
  }
  pstPeer = sync__find_peer(pcPeerID);
  if (NULL == pstPeer)
  {
    for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
    {
      if (DM_FALSE == g_stSync.astPeers[u32I].bUsed)
      {
        pstPeer = &g_stSync.astPeers[u32I];
        memset(pstPeer, 0, sizeof(*pstPeer));
        pstPeer->bUsed = DM_TRUE;
        bf_str_copy(pstPeer->acPeerID, BF_SYNC_DEV_CAP, pcPeerID);
        break;
      }
    }
  }
  if (NULL == pstPeer)
  {
    return DM_BUSY;
  }
  pstPeer->bAllowlisted = bAllowlisted;
  pstPeer->bConnected = DM_TRUE;
  pstPeer->pfTx = pfTx;
  pstPeer->pvTxUser = pvTxUser;
  if (NULL != pu8Ed25519Pub)
  {
    memcpy(pstPeer->au8Ed25519Pub, pu8Ed25519Pub, DM_CRYPTO_ED25519_PUB_LEN);
    pstPeer->bHasPub = DM_TRUE;
  }
  return DM_OK;
}

void sync_peer_set_authed(dm_in const char *pcPeerID, dm_in bool_t bAuthed)
{
  bf__sync_peer_st *pstPeer = sync__find_peer(pcPeerID);
  if (NULL != pstPeer)
  {
    pstPeer->bAuthed = bAuthed;
  }
}

void sync_peer_disconnect(dm_in const char *pcPeerID)
{
  bf__sync_peer_st *pstPeer = sync__find_peer(pcPeerID);
  if (NULL != pstPeer)
  {
    pstPeer->bConnected = DM_FALSE;
    pstPeer->bAuthed = DM_FALSE;
  }
}

bool_t sync_peer_is_connected(dm_in const char *pcPeerID)
{
  bf__sync_peer_st *pstPeer = sync__find_peer(pcPeerID);
  return (NULL != pstPeer) ? pstPeer->bConnected : DM_FALSE;
}

bool_t sync_peer_is_authed(dm_in const char *pcPeerID)
{
  bf__sync_peer_st *pstPeer = sync__find_peer(pcPeerID);
  return (NULL != pstPeer) ? pstPeer->bAuthed : DM_FALSE;
}

void sync_peer_remove(dm_in const char *pcPeerID)
{
  bf__sync_peer_st *pstPeer = sync__find_peer(pcPeerID);
  if (NULL != pstPeer)
  {
    memset(pstPeer, 0, sizeof(*pstPeer));
  }
}

int sync_peer_preverify_hello(dm_in const char *pcPeerID, dm_in const uint8 *pu8PubOpt,
                              dm_in const char *pcHelloJson, dm_in size_t uJsonLen)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  uint64 u64Proto = 0u;
  const char *pcRole = NULL;
  const char *pcForm = NULL;
  int64 i64Tier = 0;
  int iErr = DM_OK;
  int iRet = DM_OK;

  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]) || (NULL == pcHelloJson) || (0u == uJsonLen))
  {
    return DM_INVALID;
  }
  pstDoc = dm_json_read(pcHelloJson, uJsonLen, 65536u, &iErr);
  if (NULL == pstDoc)
  {
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  u64Proto = dm_json_u64(pstRoot, "/proto_ver", 0u);
  pcRole = dm_json_str(pstRoot, "/role", "");
  pcForm = dm_json_str(pstRoot, "/device_form_factor", "");
  i64Tier = dm_json_int(pstRoot, "/role_tier", 0);

  if ((u64Proto < BF_WIRE_MIN_PROTO_VER) || (u64Proto > BF_WIRE_CURRENT_PROTO_VER))
  {
    iRet = DM_INVALID;
  }
  else if ((0 == strcmp(pcForm, "tablet")) || (0 == strcmp(pcForm, "phone")) ||
           (0 == strcmp(pcRole, "mobile")))
  {
    if (BF_ROLE_TIER_PORTABLE_CTRL != i64Tier)
    {
      iRet = DM_INVALID;
    }
  }
  else if (0 == strcmp(pcForm, "desktop"))
  {
    if ((BF_ROLE_TIER_LAPTOP != i64Tier) && (BF_ROLE_TIER_WORKSTATION != i64Tier) &&
        (BF_ROLE_TIER_ALWAYS_ON_SERVER != i64Tier))
    {
      iRet = DM_INVALID;
    }
  }
  else
  {
    iRet = DM_INVALID;
  }

  if ((DM_OK == iRet) && (NULL != pu8PubOpt))
  {
    uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
    char acMsg[192];
    int iMsgLen = 0;
    const char *pcNonce = dm_json_str(pstRoot, "/nonce", "");
    const char *pcSigHex = dm_json_str(pstRoot, "/sig_hex", "");

    if (('\0' == pcNonce[0]) || !sync__hex_decode(pcSigHex, au8Sig, sizeof(au8Sig)))
    {
      iRet = DM_CRYPTO_AUTH;
    }
    else
    {
      iMsgLen = snprintf(acMsg, sizeof(acMsg), "%s:%s", pcPeerID, pcNonce);
      if ((iMsgLen <= 0) || ((size_t)iMsgLen >= sizeof(acMsg)) ||
          (DM_OK !=
           dm_crypto_ed25519_verify(pu8PubOpt, (const uint8 *)acMsg, (size_t)iMsgLen, au8Sig)))
      {
        iRet = DM_CRYPTO_AUTH;
      }
    }
  }

  dm_json_doc_free(pstDoc);
  return iRet;
}

int sync_peer_verify_hello(dm_in const char *pcPeerID, dm_in const char *pcHelloJson,
                           dm_in size_t uJsonLen)
{
  bf__sync_peer_st *pstPeer = NULL;
  const uint8 *pu8Pub = NULL;
  int iRet = DM_OK;

  if ((NULL == pcPeerID) || (NULL == pcHelloJson) || (0u == uJsonLen))
  {
    return DM_INVALID;
  }
  pstPeer = sync__find_peer(pcPeerID);
  if ((NULL == pstPeer) || (DM_TRUE != pstPeer->bAllowlisted))
  {
    if (NULL != pstPeer)
    {
      pstPeer->bConnected = DM_FALSE;
      pstPeer->bAuthed = DM_FALSE;
    }
    return DM_PERM;
  }

  pu8Pub = (DM_TRUE == pstPeer->bHasPub) ? pstPeer->au8Ed25519Pub : NULL;
  iRet = sync_peer_preverify_hello(pcPeerID, pu8Pub, pcHelloJson, uJsonLen);
  if (DM_OK != iRet)
  {
    pstPeer->bConnected = DM_FALSE;
    pstPeer->bAuthed = DM_FALSE;
    return iRet;
  }
  pstPeer->bConnected = DM_TRUE;
  pstPeer->bAuthed = DM_TRUE;
  return DM_OK;
}

int peer_send_chan(dm_in const char *pcPeerID, dm_in uint8 u8ChanID, dm_in const void *pvData,
                   dm_in uint32 u32Len)
{
  bf__sync_peer_st *pstPeer = NULL;
  uint32 u32Max = 0u;
  uint32 u32ChanIdx = 0u;
  int iRc = DM_OK;

  if ((NULL == pcPeerID) || (NULL == pvData) || (0u == u32Len))
  {
    return DM_INVALID;
  }
  u32Max = sync__chan_max_bytes(u8ChanID);
  if (0u == u32Max)
  {
    return DM_INVALID;
  }
  if (u32Len > (u32Max + DM_FRAME_HEAD))
  {
    return DM_OVERFLOW;
  }
  pstPeer = sync__find_peer(pcPeerID);
  if ((NULL == pstPeer) || (DM_TRUE != pstPeer->bAllowlisted) || (DM_TRUE != pstPeer->bAuthed))
  {
    return DM_PERM;
  }
  if (DM_TRUE != pstPeer->bConnected)
  {
    return DM_LINK_ERR_STATE;
  }

  u32ChanIdx = (uint32)(u8ChanID - 1u);
  if (NULL != pstPeer->pfTx)
  {
    iRc = pstPeer->pfTx(pcPeerID, u8ChanID, (const uint8 *)pvData, u32Len, pstPeer->pvTxUser);
  }
  if (DM_OK == iRc)
  {
    pstPeer->astChans[u32ChanIdx].u64TxBytes += (uint64)u32Len;
    pstPeer->astChans[u32ChanIdx].u64TxFrames++;
    g_stSync.stStats.astChans[u32ChanIdx].u64TxBytes += (uint64)u32Len;
    g_stSync.stStats.astChans[u32ChanIdx].u64TxFrames++;
  }
  return iRc;
}

int sync_peer_on_frame_bytes(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                             dm_in const uint8 *pu8Raw, dm_in uint32 u32RawLen,
                             dm_out dm_frame_head_st *pstHeadOut)
{
  bf__sync_peer_st *pstPeer = NULL;
  dm_frame_head_st stHead;
  uint32 u32Max = 0u;
  uint32 u32HeadBytes = 0u;
  uint32 u32ChanIdx = 0u;

  if ((NULL == pcPeerID) || (NULL == pu8Raw) || (u32RawLen < DM_FRAME_HEAD))
  {
    return DM_LINK_ERR_WIRE;
  }
  u32Max = sync__chan_max_bytes(u8ChanID);
  if (0u == u32Max)
  {
    return DM_INVALID;
  }
  pstPeer = sync__find_peer(pcPeerID);
  if ((NULL == pstPeer) || (DM_TRUE != pstPeer->bAllowlisted) || (DM_TRUE != pstPeer->bAuthed))
  {
    return DM_PERM;
  }

  memset(&stHead, 0, sizeof(stHead));
  if (0 != dm_frame_get(pu8Raw, &stHead))
  {
    uint8 u8BadFlag = (uint8)(pu8Raw[3] & 0x1Fu);
    static bf_dfx_rl_bucket_st s_stBadFlagRl;
    BF_DFX_WARN_RL(&s_stBadFlagRl, 60000u, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "SYNC_WIRE_BAD_FLAG", .i32Rc = DM_LINK_ERR_WIRE}),
                   "peer=%s chan=%u flag=0x%02x", pcPeerID, (unsigned)u8ChanID,
                   (unsigned)u8BadFlag);
    g_stSync.stStats.u64BadFlagRejected++;
    pstPeer->bConnected = DM_FALSE;
    pstPeer->bAuthed = DM_FALSE;
    return DM_LINK_ERR_WIRE;
  }

  u32HeadBytes = dm_frame_head_bytes(&stHead);
  if ((stHead.u32Len > u32Max) || (u32HeadBytes > u32RawLen) ||
      ((u32RawLen - u32HeadBytes) != stHead.u32Len))
  {
    static bf_dfx_rl_bucket_st s_stBadLenRl;
    BF_DFX_WARN_RL(&s_stBadLenRl, 60000u, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "SYNC_WIRE_BAD_LEN", .i32Rc = DM_LINK_ERR_WIRE}),
                   "peer=%s chan=%u len=%u", pcPeerID, (unsigned)u8ChanID, (unsigned)stHead.u32Len);
    pstPeer->bConnected = DM_FALSE;
    pstPeer->bAuthed = DM_FALSE;
    return DM_LINK_ERR_WIRE;
  }

  u32ChanIdx = (uint32)(u8ChanID - 1u);
  pstPeer->astChans[u32ChanIdx].u64RxBytes += (uint64)u32RawLen;
  pstPeer->astChans[u32ChanIdx].u64RxFrames++;
  g_stSync.stStats.astChans[u32ChanIdx].u64RxBytes += (uint64)u32RawLen;
  g_stSync.stStats.astChans[u32ChanIdx].u64RxFrames++;
  if (NULL != pstHeadOut)
  {
    *pstHeadOut = stHead;
  }
  return DM_OK;
}

int sync__db_total_changes(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstStmt = NULL;
  int iTotal = 0;

  if (NULL == pstDb)
  {
    return 0;
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT total_changes();", &pstStmt))
  {
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      iTotal = dm_db_col_int(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
  }
  return iTotal;
}
